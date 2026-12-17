// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2021 Severin von Wnuck-Lipinski <severinvonw@outlook.de>
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/bitfield.h>
#include <linux/version.h>
#include <linux/usb.h>
#include <linux/sysfs.h>
#include <linux/ieee80211.h>
#include <linux/firmware.h>
#include <linux/kernel.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>

#include "mt76.h"
#include "../bus/bus.h"

ushort fw_override_pid = 0;
MODULE_PARM_DESC(fw_override, "Use firmware for the provided product ID instead of the one detected automatically");
module_param_named(fw_override, fw_override_pid, ushort, 0600);

#define XONE_DONGLE_NUM_IN_URBS 12
#define XONE_DONGLE_NUM_OUT_URBS 12

#define XONE_DONGLE_LEN_CMD_PKT 0x0654
#define XONE_DONGLE_LEN_WLAN_PKT 0x8400

#define XONE_DONGLE_MAX_CLIENTS 16

/* autosuspend delay in ms */
//GK: Reduced to 6s instead of 60s
#define XONE_DONGLE_SUSPEND_DELAY 6000

#define XONE_DONGLE_PAIRING_TIMEOUT 60 // seconds
/* a client that hasn't sent any GIP data by now is considered dead */
#define XONE_DONGLE_HANDSHAKE_TIMEOUT msecs_to_jiffies(30000)
/* how long a slot freed behind the chip's back is preferably not reused */
#define XONE_DONGLE_REAP_QUARANTINE msecs_to_jiffies(1000)
/* an association repeated sooner than this may just be a retransmission */
#define XONE_DONGLE_REASSOC_MIN_AGE msecs_to_jiffies(1000)
#define XONE_DONGLE_PAIR_SCAN_INTERVAL msecs_to_jiffies(2000)
#define XONE_DONGLE_PWR_OFF_TIMEOUT msecs_to_jiffies(5000)
#define XONE_DONGLE_FW_REQ_TIMEOUT_MS 3000
#define XONE_DONGLE_FW_REQ_RETRIES 11 // 30 seconds
#define XONE_DONGLE_FW_LOAD_RETRIES 3

/* system_wq is deprecated in favor of its explicit per-CPU name */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 17, 0)
#define system_percpu_wq system_wq
#endif

enum xone_dongle_queue {
	XONE_DONGLE_QUEUE_DATA = 0x00,
	XONE_DONGLE_QUEUE_AUDIO = 0x02,
};

enum xone_dongle_fw_state {
	XONE_DONGLE_FW_STATE_PENDING,
	XONE_DONGLE_FW_STATE_STOP_LOADING,
	XONE_DONGLE_FW_STATE_ERROR,
	XONE_DONGLE_FW_STATE_READY,
};

struct xone_dongle_skb_cb {
	struct xone_dongle *dongle;
	struct urb *urb;
};

struct xone_dongle_client {
	struct xone_dongle *dongle;
	u8 wcid;
	u8 address[ETH_ALEN];
	bool encryption_enabled;
	unsigned long associated_at;
	/* the GIP parser created state, i.e. the handshake has started */
	bool gip_started;
	/* tells this association apart from later ones in the same slot */
	u32 assoc_id;

	struct gip_adapter *adapter;
};

enum xone_dongle_event_type {
	XONE_DONGLE_EVT_ADD_CLIENT,
	XONE_DONGLE_EVT_REMOVE_CLIENT,
	XONE_DONGLE_EVT_PAIR_CLIENT,
	XONE_DONGLE_EVT_ENABLE_PAIRING,
	XONE_DONGLE_EVT_ENABLE_ENCRYPTION,
};

struct xone_dongle_event {
	enum xone_dongle_event_type type;

	struct xone_dongle *dongle;
	u8 address[ETH_ALEN];
	u8 wcid;
	/* client the event was queued for, 0 if none */
	u32 assoc_id;

	struct work_struct work;
};

struct xone_dongle {
	struct xone_mt76 mt;

	struct usb_anchor urbs_in_idle;
	struct usb_anchor urbs_in_busy;
	struct usb_anchor urbs_out_idle;
	struct usb_anchor urbs_out_busy;

	/* serializes pairing changes */
	struct mutex pairing_lock;
	struct delayed_work pairing_work;
	struct delayed_work pairing_scan_work;
	struct delayed_work handshake_work;
	bool pairing;
	unsigned long last_wlan_rx;
	u8 pairing_scan_idx;

	/* serializes access to clients array */
	spinlock_t clients_lock;
	struct xone_dongle_client *clients[XONE_DONGLE_MAX_CLIENTS];
	atomic_t client_count;
	u32 last_assoc_id;
	/* slots freed behind the chip's back, see xone_dongle_slot_reaped() */
	DECLARE_BITMAP(reaped, XONE_DONGLE_MAX_CLIENTS);
	unsigned long reaped_at[XONE_DONGLE_MAX_CLIENTS];
	wait_queue_head_t disconnect_wait;

	struct workqueue_struct *event_wq;
	struct work_struct load_fw_work;

	enum xone_dongle_fw_state fw_state;
	u16 vendor;
	u16 product;
};

static int xone_dongle_power_off_client(struct xone_dongle *dongle, int index, bool silent);
static int xone_dongle_power_off_clients(struct xone_dongle *dongle);

static u8 xone_dongle_find_channel_idx(struct xone_dongle *dongle)
{
	if (!dongle->mt.channel)
		return 0;

	for (int i = 0; i < XONE_MT_NUM_CHANNELS; i++) {
		if (dongle->mt.channels[i].index == dongle->mt.channel->index)
			return i;
	}

	return 0;
}

static void xone_dongle_prep_packet(struct xone_dongle_client *client,
				    struct sk_buff *skb,
				    enum xone_dongle_queue queue)
{
	struct ieee80211_qos_hdr hdr = {};
	struct mt76_txwi txwi = {};
	u8 data[] = {
		0x00, 0x00, queue, client->wcid - 1, 0x00, 0x00, 0x00, 0x00,
	};

	/* frame is sent from AP (DS) */
	/* duration is the time required to transmit (in μs) */
	hdr.frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA |
					IEEE80211_STYPE_QOS_DATA |
					IEEE80211_FCTL_FROMDS);

	/* encrypt frame on transmission */
	if (client->encryption_enabled)
		hdr.frame_control |= cpu_to_le16(IEEE80211_FCTL_PROTECTED);

	hdr.duration_id = cpu_to_le16(144);
	memcpy(hdr.addr1, client->address, ETH_ALEN);
	memcpy(hdr.addr2, client->dongle->mt.address, ETH_ALEN);
	memcpy(hdr.addr3, client->dongle->mt.address, ETH_ALEN);

	/* wait for acknowledgment */
	txwi.flags = cpu_to_le16(FIELD_PREP(MT_TXWI_FLAGS_MPDU_DENSITY,
					    IEEE80211_HT_MPDU_DENSITY_4));
	txwi.rate = cpu_to_le16(FIELD_PREP(MT_RXWI_RATE_PHY, MT_PHY_TYPE_OFDM));
	txwi.ack_ctl = MT_TXWI_ACK_CTL_REQ;
	txwi.wcid = client->wcid - 1;
	txwi.len_ctl = cpu_to_le16(sizeof(hdr) + skb->len);

	memset(skb_push(skb, 2), 0, 2);
	memcpy(skb_push(skb, sizeof(hdr)), &hdr, sizeof(hdr));
	memcpy(skb_push(skb, sizeof(txwi)), &txwi, sizeof(txwi));
	memcpy(skb_push(skb, sizeof(data)), data, sizeof(data));

	xone_mt76_prep_command(skb, 0);
}

static int xone_dongle_get_buffer(struct gip_adapter *adap,
				  struct gip_adapter_buffer *buf)
{
	struct xone_dongle_client *client = dev_get_drvdata(&adap->dev);
	struct xone_dongle_skb_cb *cb;
	struct urb *urb;
	struct sk_buff *skb;

	urb = usb_get_from_anchor(&client->dongle->urbs_out_idle);
	if (!urb)
		return -ENOSPC;

	skb = xone_mt76_alloc_message(XONE_DONGLE_LEN_CMD_PKT, GFP_ATOMIC);
	if (!skb) {
		/* give the URB back, or it is lost for good */
		usb_anchor_urb(urb, &client->dongle->urbs_out_idle);
		usb_free_urb(urb);
		return -ENOMEM;
	}

	/* command header + WCID data + TXWI + QoS header + padding */
	/* see xone_dongle_prep_packet and xone_mt76_prep_message */
	skb_reserve(skb, MT_CMD_HDR_LEN + 8 + sizeof(struct mt76_txwi) +
		    sizeof(struct ieee80211_qos_hdr) + 2 + MT_CMD_HDR_LEN);

	cb = (struct xone_dongle_skb_cb *)skb->cb;
	cb->dongle = client->dongle;
	cb->urb = urb;

	buf->context = skb;
	buf->data = skb->data;
	buf->length = skb_tailroom(skb);

	return 0;
}

static int xone_dongle_submit_buffer(struct gip_adapter *adap,
				     struct gip_adapter_buffer *buf)
{
	struct xone_dongle_client *client = dev_get_drvdata(&adap->dev);
	struct sk_buff *skb = buf->context;
	/* the skb (and its cb) may be freed below, so keep the URB pointer */
	struct urb *urb = ((struct xone_dongle_skb_cb *)skb->cb)->urb;
	int err;

	skb_put(skb, buf->length);

	if (buf->type == GIP_BUF_DATA) {
		xone_dongle_prep_packet(client, skb, XONE_DONGLE_QUEUE_DATA);
	} else if (buf->type == GIP_BUF_AUDIO) {
		xone_dongle_prep_packet(client, skb, XONE_DONGLE_QUEUE_AUDIO);
	} else {
		err = -EINVAL;
		goto err_release;
	}

	urb->context = skb;
	urb->transfer_buffer = skb->data;
	urb->transfer_buffer_length = skb->len;
	usb_anchor_urb(urb, &client->dongle->urbs_out_busy);

	err = usb_submit_urb(urb, GFP_ATOMIC);
	if (!err)
		goto out;

	usb_unanchor_urb(urb);

err_release:
	usb_anchor_urb(urb, &client->dongle->urbs_out_idle);
	dev_kfree_skb_any(skb);

out:
	usb_free_urb(urb);

	return err;
}

static int xone_dongle_set_encryption_key(struct gip_adapter *adap,
					  u8 *key, int len)
{
	struct xone_dongle_client *client = dev_get_drvdata(&adap->dev);

	return xone_mt76_set_client_key(&client->dongle->mt, client->wcid,
					key, len);
}

static struct gip_adapter_ops xone_dongle_adapter_ops = {
	.get_buffer = xone_dongle_get_buffer,
	.submit_buffer = xone_dongle_submit_buffer,
	.set_encryption_key = xone_dongle_set_encryption_key,
};

static int xone_dongle_pairing_handler(struct xone_dongle *dongle, bool enable,
				       u8 timeout_secs)
{
	enum xone_mt76_led_mode led;
	int err = 0;

	/*
	 * Wake the adapter before talking to the chip. Not under pairing_lock:
	 * suspend takes it to disable pairing, and this can wait for a suspend
	 * in progress.
	 */
	if (enable) {
		err = usb_autopm_get_interface(to_usb_interface(dongle->mt.dev));
		if (err)
			return err;
	}

	mutex_lock(&dongle->pairing_lock);

	/* pairing is already enabled/disabled */
	if (dongle->pairing == enable)
		goto err_put;

	err = xone_mt76_set_pairing(&dongle->mt, enable);
	if (err)
		goto err_put;

	if (enable)
		led = XONE_MT_LED_BLINK;
	else if (atomic_read(&dongle->client_count))
		led = XONE_MT_LED_ON;
	else
		led = XONE_MT_LED_OFF;

	err = xone_mt76_set_led_mode(&dongle->mt, led);
	if (err)
		goto err_unlock;

	dev_dbg(dongle->mt.dev, "%s: enabled=%d\n", __func__, enable);
	dongle->pairing = enable;

	//GK: Disable/Enable auto suspension when pairing to avoid timeout
	if (enable) {
		dongle->last_wlan_rx = jiffies;
		dongle->pairing_scan_idx = xone_dongle_find_channel_idx(dongle);
		mod_delayed_work(system_percpu_wq, &dongle->pairing_work,
				 msecs_to_jiffies(timeout_secs * 1000));
		mod_delayed_work(system_percpu_wq, &dongle->pairing_scan_work,
				 XONE_DONGLE_PAIR_SCAN_INTERVAL);
	} else {
		cancel_delayed_work(&dongle->pairing_scan_work);
		usb_autopm_get_interface(to_usb_interface(dongle->mt.dev));
	}

	mutex_unlock(&dongle->pairing_lock);

	return 0;
err_put:
	if (enable)
		usb_autopm_put_interface(to_usb_interface(dongle->mt.dev));
 	mutex_unlock(&dongle->pairing_lock);
 
 	return err;
}

static int xone_dongle_toggle_pairing(struct xone_dongle *dongle, bool enable)
{
	return xone_dongle_pairing_handler(dongle, enable,
					   XONE_DONGLE_PAIRING_TIMEOUT);
}

static void xone_dongle_pairing_timeout(struct work_struct *work)
{
	struct xone_dongle *dongle = container_of(to_delayed_work(work),
						  typeof(*dongle),
						  pairing_work);
	int err;

	if (!dongle)
		return;

	err = xone_dongle_toggle_pairing(dongle, false);
	if (err)
		dev_err(dongle->mt.dev, "%s: disable pairing failed: %d\n",
			__func__, err);
}

static void xone_dongle_pairing_scan(struct work_struct *work)
{
	struct xone_dongle *dongle = container_of(to_delayed_work(work),
						  typeof(*dongle),
						  pairing_scan_work);
	struct xone_mt76_channel *chan;
	u8 next_idx;
	u8 prev_chan = 0;
	u8 next_chan = 0;
	int err;

	mutex_lock(&dongle->pairing_lock);

	if (!dongle->pairing)
		goto out_unlock;

	/*
	 * Once a controller has sent an association request the dongle and
	 * controller are both on the same channel. Switching channels while
	 * a client is connecting or actively communicating breaks the GIP
	 * handshake: the controller keeps transmitting on the old channel
	 * while the dongle is listening on the new one. Keep the channel
	 * stable for as long as any client slot is occupied.
	 */
	if (atomic_read(&dongle->client_count) > 0)
		goto out_resched;

	if (time_before(jiffies, dongle->last_wlan_rx +
				 XONE_DONGLE_PAIR_SCAN_INTERVAL))
		goto out_resched;

	next_idx = (dongle->pairing_scan_idx + 1) % XONE_MT_NUM_CHANNELS;
	chan = &dongle->mt.channels[next_idx];

	if (dongle->mt.channel)
		prev_chan = dongle->mt.channel->index;

	next_chan = chan->index;

	err = xone_mt76_switch_channel(&dongle->mt, chan);

	if (err) {
		dev_dbg(dongle->mt.dev, "%s: switch failed: %d\n",
			__func__, err);
	} else {
		dongle->mt.channel = chan;

		dev_dbg(dongle->mt.dev,
			"%s: channel switch %u -> %u\n",
			__func__, prev_chan, next_chan);
	}

	dongle->pairing_scan_idx = next_idx;
	dongle->last_wlan_rx = jiffies;

out_resched:
	mod_delayed_work(system_percpu_wq, &dongle->pairing_scan_work,
			 XONE_DONGLE_PAIR_SCAN_INTERVAL);
out_unlock:
	mutex_unlock(&dongle->pairing_lock);
}

static ssize_t pairing_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct usb_interface *intf = to_usb_interface(dev);
	struct xone_dongle *dongle = usb_get_intfdata(intf);

	return sysfs_emit(buf, "%d\n", dongle->pairing);
}

static ssize_t pairing_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct usb_interface *intf = to_usb_interface(dev);
	struct xone_dongle *dongle = usb_get_intfdata(intf);
	bool enable;
	int err;

	err = kstrtobool(buf, &enable);
	if (err)
		return err;

	err = xone_dongle_toggle_pairing(dongle, enable);
	if (err)
		return err;

	return count;
}

static ssize_t active_clients_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct usb_interface *intf = to_usb_interface(dev);
	struct xone_dongle *dongle = usb_get_intfdata(intf);
	int half = XONE_DONGLE_MAX_CLIENTS / 2;
	char local_buf[150] = {};
	char temp_buf[10] = {};

	sprintf(local_buf, "Active clients: %u\n", atomic_read(&dongle->client_count));
	for (int i = 0; i < half; ++i) {
		bool active1 = dongle->clients[i] != NULL;
		bool active2 = dongle->clients[i + half] != NULL;

		sprintf(temp_buf, "[%.2d]%s\t", i, active1 ? "*" : "");
		strcat(local_buf, temp_buf);

		sprintf(temp_buf, "[%.2d]%s\n", i + half, active2 ? "*" : "");
		strcat(local_buf, temp_buf);
	}

	return sysfs_emit(buf, local_buf);
}

static ssize_t poweroff_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	return sysfs_emit(buf, "%s\n%s\n%s\n",
			  "To power off clients please write:",
			  "0-15 -> client with given index",
			  "-1   -> all clients");
}

static ssize_t poweroff_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct usb_interface *intf = to_usb_interface(dev);
	struct xone_dongle *dongle = usb_get_intfdata(intf);
	int err, val;

	if (count > 3)
		return -E2BIG;

	if (dongle->fw_state != XONE_DONGLE_FW_STATE_READY)
		return -ENODEV;

	err = kstrtoint(buf, 10, &val);
	if (err)
		return err;

	if (val == -1)
		err = xone_dongle_power_off_clients(dongle);
	else
		err = xone_dongle_power_off_client(dongle, val, false);

	return err ? err : count;
}

DEVICE_ATTR_RW(pairing);
DEVICE_ATTR_RO(active_clients);
DEVICE_ATTR_RW(poweroff);

static struct attribute *xone_dongle_attrs[] = {
	&dev_attr_pairing.attr,
	&dev_attr_active_clients.attr,
	&dev_attr_poweroff.attr,
	NULL,
};
ATTRIBUTE_GROUPS(xone_dongle);

/*
 * A slot that was freed without the chip reporting the client gone (by the
 * handshake check, or after a failed association) isn't reused for a short
 * while if another slot is free. The chip only learns about the removal from
 * a command that isn't acknowledged, so it may still report a loss of the old
 * client. Such an event carries only the WCID: if the slot had been reused in
 * the meantime, it would be taken for a loss of the new client. This narrows
 * that window, assuming the chip reports any such loss soon after the
 * removal; the IN URBs are always submitted, so it then arrives promptly.
 * Called from event_wq only, like everything that sets the bits.
 */
static bool xone_dongle_slot_reaped(struct xone_dongle *dongle, int i)
{
	unsigned long reaped_at = dongle->reaped_at[i];

	if (!test_bit(i, dongle->reaped))
		return false;

	if (time_in_range(jiffies, reaped_at,
			  reaped_at + XONE_DONGLE_REAP_QUARANTINE))
		return true;

	__clear_bit(i, dongle->reaped);
	return false;
}

static void xone_dongle_mark_reaped(struct xone_dongle *dongle, int i)
{
	/* from when the chip may have seen the removal */
	dongle->reaped_at[i] = jiffies;
	__set_bit(i, dongle->reaped);
}

static struct xone_dongle_client *
xone_dongle_create_client(struct xone_dongle *dongle, u8 *addr)
{
	struct xone_dongle_client *client;
	int i, err;

	/* find free WCID, preferably one that wasn't freed just now */
	for (i = 0; i < XONE_DONGLE_MAX_CLIENTS; i++)
		if (!dongle->clients[i] && !xone_dongle_slot_reaped(dongle, i))
			break;

	if (i == XONE_DONGLE_MAX_CLIENTS)
		for (i = 0; i < XONE_DONGLE_MAX_CLIENTS; i++)
			if (!dongle->clients[i])
				break;

	if (i == XONE_DONGLE_MAX_CLIENTS)
		return ERR_PTR(-ENOSPC);

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return ERR_PTR(-ENOMEM);

	client->dongle = dongle;
	client->wcid = i + 1;
	memcpy(client->address, addr, ETH_ALEN);

	client->adapter = gip_create_adapter(dongle->mt.dev,
					     &xone_dongle_adapter_ops, 1);
	if (IS_ERR(client->adapter)) {
		err = PTR_ERR(client->adapter);
		kfree(client);
		return ERR_PTR(err);
	}

	dev_set_drvdata(&client->adapter->dev, client);

	return client;
}

/* tear down a client that has already been taken out of the clients array */
static int xone_dongle_free_client(struct xone_dongle *dongle,
				   struct xone_dongle_client *client)
{
	u8 wcid = client->wcid;
	int err;

	gip_destroy_adapter(client->adapter);
	kfree(client);

	err = xone_mt76_remove_client(&dongle->mt, wcid);
	if (err)
		dev_err(dongle->mt.dev, "%s: remove failed: %d\n", __func__,
			err);

	/* turn off LED if all clients have disconnected */
	if (atomic_dec_and_test(&dongle->client_count)) {
		if (!dongle->pairing)
			err = xone_mt76_set_led_mode(&dongle->mt, XONE_MT_LED_OFF);
		usb_autopm_put_interface(to_usb_interface(dongle->mt.dev));
	}
	wake_up(&dongle->disconnect_wait);
	return err;
}

/*
 * A controller can associate and then never start the GIP handshake (e.g.
 * the channel changed under it, or the dongle dropped its frames). Nothing
 * ever removes such a half-open client: its slot stays occupied, which also
 * freezes the pairing channel scan, so the controller can neither reconnect
 * nor re-pair until the dongle is replugged. Drop clients for which the GIP
 * parser hasn't created any state within the timeout; the controller then
 * associates again from scratch.
 *
 * Only clients without any GIP state are dropped: encryption is not a usable
 * completion signal (some devices skip authentication on purpose), and a
 * client whose handshake has started is evidently alive, so it is left to
 * the normal disconnect path. The check and the removal from the clients
 * array happen under clients_lock, the same lock the RX path holds while it
 * hands data to the client, so no data can reach a client after it has been
 * picked for removal.
 *
 * This runs on the ordered event_wq, so it is serialized with the events
 * that add and remove clients. Events queued for a client before it was
 * dropped carry its assoc_id and are ignored once its slot is reused. Loss
 * events the chip reports after the client was dropped can't be told apart
 * that way, so the slot isn't reused right away if it can be helped
 * (xone_dongle_slot_reaped()).
 *
 * Every path that stops the dongle must stop the producers of events (IN
 * URBs, load_fw_work), flush event_wq and only then cancel this work, so
 * that nothing can arm it again afterwards.
 */
static void xone_dongle_handshake_check(struct work_struct *work)
{
	struct xone_dongle *dongle = container_of(
		to_delayed_work(work), typeof(*dongle), handshake_work);
	struct xone_dongle_client *client;
	unsigned long deadline, flags, next = 0, now = jiffies;
	bool has_next = false;
	int i;

	if (dongle->fw_state != XONE_DONGLE_FW_STATE_READY)
		return;

	for (i = 0; i < XONE_DONGLE_MAX_CLIENTS; i++) {
		spin_lock_irqsave(&dongle->clients_lock, flags);

		client = dongle->clients[i];
		if (!client || client->gip_started) {
			spin_unlock_irqrestore(&dongle->clients_lock, flags);
			continue;
		}

		deadline =
			client->associated_at + XONE_DONGLE_HANDSHAKE_TIMEOUT;
		if (time_before(now, deadline)) {
			spin_unlock_irqrestore(&dongle->clients_lock, flags);
			if (!has_next || time_before(deadline, next)) {
				next = deadline;
				has_next = true;
			}
			continue;
		}

		dongle->clients[i] = NULL;
		spin_unlock_irqrestore(&dongle->clients_lock, flags);

		dev_warn(
			dongle->mt.dev,
			"%s: wcid=%d never started the handshake, dropping it\n",
			__func__, client->wcid);
		xone_dongle_free_client(dongle, client);
		xone_dongle_mark_reaped(dongle, i);
	}

	if (!has_next)
		return;

	/* removing clients can sleep, so look at the clock again */
	now = jiffies;
	queue_delayed_work(dongle->event_wq, &dongle->handshake_work,
			   time_after(next, now) ? next - now : 0);
}

/* look at the clients again once the dongle is running after a stop */
static void xone_dongle_restart_handshake_check(struct xone_dongle *dongle)
{
	if (atomic_read(&dongle->client_count) > 0)
		mod_delayed_work(dongle->event_wq, &dongle->handshake_work, 0);
}

/*
 * A controller that associates again while it has a slot has given up on
 * that association. If it never started the handshake on it, the slot is of
 * no use, and the controller keeps associating until the handshake check
 * drops the client. Drop it right away instead, like the check would, so
 * that the new association gets a fresh slot.
 */
static bool xone_dongle_drop_abandoned_client(struct xone_dongle *dongle,
					      int i)
{
	struct xone_dongle_client *client;
	unsigned long flags;

	spin_lock_irqsave(&dongle->clients_lock, flags);

	client = dongle->clients[i];
	if (client->gip_started ||
	    time_before(jiffies,
			client->associated_at + XONE_DONGLE_REASSOC_MIN_AGE)) {
		spin_unlock_irqrestore(&dongle->clients_lock, flags);
		return false;
	}

	dongle->clients[i] = NULL;
	spin_unlock_irqrestore(&dongle->clients_lock, flags);

	dev_warn(dongle->mt.dev,
		 "%s: wcid=%d associated again before starting the handshake, dropping it\n",
		 __func__, client->wcid);
	xone_dongle_free_client(dongle, client);
	xone_dongle_mark_reaped(dongle, i);

	return true;
}

static int xone_dongle_add_client(struct xone_dongle *dongle, u8 *addr)
{
	struct xone_dongle_client *client;
	int i, err;
	unsigned long flags;

	/* reject duplicate: controller already has a WCID slot */
	for (i = 0; i < XONE_DONGLE_MAX_CLIENTS; i++) {
		if (!dongle->clients[i] ||
		    !ether_addr_equal(dongle->clients[i]->address, addr))
			continue;

		if (!xone_dongle_drop_abandoned_client(dongle, i))
			return 0;

		break;
	}

	client = xone_dongle_create_client(dongle, addr);
	if (IS_ERR(client))
		return PTR_ERR(client);

	client->associated_at = jiffies;

	/* 0 means no client */
	if (!++dongle->last_assoc_id)
		dongle->last_assoc_id = 1;
	client->assoc_id = dongle->last_assoc_id;

	/*
	 * Publish the client before the chip learns its WCID: from then on
	 * the chip can report a disassociation or loss for it, and the RX
	 * path drops events for empty slots.
	 */
	spin_lock_irqsave(&dongle->clients_lock, flags);
	dongle->clients[client->wcid - 1] = client;
	spin_unlock_irqrestore(&dongle->clients_lock, flags);

	/* keep the adapter awake while any client is connected */
	if (!atomic_read(&dongle->client_count)) {
		err = usb_autopm_get_interface(to_usb_interface(dongle->mt.dev));
		if (err)
			goto err_free_client;
	}

	err = xone_mt76_associate_client(&dongle->mt, client->wcid, addr);
	if (err)
		goto err_put;

	atomic_inc(&dongle->client_count);

	/* not fatal, the client is associated already */
	if (!dongle->pairing &&
	    xone_mt76_set_led_mode(&dongle->mt, XONE_MT_LED_ON))
		dev_err(dongle->mt.dev, "%s: failed to turn on LED\n",
			__func__);

	dev_dbg(dongle->mt.dev, "%s: wcid=%d, address=%pM\n",
		__func__, client->wcid, addr);

	/*
	 * Don't move a check that is already pending: it belongs to an older
	 * client with an earlier deadline, and it reschedules itself for the
	 * later ones.
	 */
	queue_delayed_work(dongle->event_wq, &dongle->handshake_work,
			   XONE_DONGLE_HANDSHAKE_TIMEOUT);
	return 0;

err_put:
	if (!atomic_read(&dongle->client_count))
		usb_autopm_put_interface(to_usb_interface(dongle->mt.dev));
err_free_client:
	spin_lock_irqsave(&dongle->clients_lock, flags);
	dongle->clients[client->wcid - 1] = NULL;
	spin_unlock_irqrestore(&dongle->clients_lock, flags);

	/* the chip may have learned the WCID before the failure */
	xone_dongle_mark_reaped(dongle, client->wcid - 1);
	gip_destroy_adapter(client->adapter);
	kfree(client);

	return err;
}

static int xone_dongle_remove_client(struct xone_dongle *dongle, u8 wcid,
				     u32 assoc_id)
{
	struct xone_dongle_client *client;
	unsigned long flags;

	/* the slot may have been freed and reused since the event was queued */
	client = dongle->clients[wcid - 1];
	if (!client || client->assoc_id != assoc_id)
		return 0;

	dev_dbg(dongle->mt.dev, "%s: wcid=%d, address=%pM\n",
		__func__, wcid, client->address);

	spin_lock_irqsave(&dongle->clients_lock, flags);
	dongle->clients[wcid - 1] = NULL;
	spin_unlock_irqrestore(&dongle->clients_lock, flags);

	return xone_dongle_free_client(dongle, client);
}

static int xone_dongle_pair_client(struct xone_dongle *dongle, u8 *addr)
{
	int err;

	dev_dbg(dongle->mt.dev, "%s: address=%pM\n", __func__, addr);

	err = xone_mt76_pair_client(&dongle->mt, addr);
	if (err)
		return err;

	return xone_dongle_toggle_pairing(dongle, false);
}

static int xone_dongle_enable_client_encryption(struct xone_dongle *dongle,
						u8 wcid, u32 assoc_id)
{
	struct xone_dongle_client *client;
	u8 data[] = { 0x00, 0x00 };
	int err;

	/* the slot may have been freed and reused since the event was queued */
	client = dongle->clients[wcid - 1];
	if (!client || client->assoc_id != assoc_id)
		return 0;

	dev_dbg(dongle->mt.dev, "%s: wcid=%d, address=%pM\n",
		__func__, wcid, client->address);

	err = xone_mt76_send_client_command(&dongle->mt, wcid, client->address,
					    XONE_MT_CLIENT_ENABLE_ENCRYPTION,
					    data, sizeof(data));
	if (err)
		return err;

	client->encryption_enabled = true;

	return 0;
}

static void xone_dongle_handle_event(struct work_struct *work)
{
	struct xone_dongle_event *evt = container_of(work, typeof(*evt), work);
	int err = 0;

	/* Do not process events when firmware is not ready */
	if (evt->dongle->fw_state < XONE_DONGLE_FW_STATE_READY) {
		pr_debug("%s: firmware not loaded yet", __func__);
		goto handle_event_free;
	}

	switch (evt->type) {
	case XONE_DONGLE_EVT_ADD_CLIENT:
		pr_debug("%s: XONE_DONGLE_EVT_ADD_CLIENT", __func__);
		err = xone_dongle_add_client(evt->dongle, evt->address);
		break;
	case XONE_DONGLE_EVT_REMOVE_CLIENT:
		pr_debug("%s: XONE_DONGLE_EVT_REMOVE_CLIENT", __func__);
		err = xone_dongle_remove_client(evt->dongle, evt->wcid,
						evt->assoc_id);
		break;
	case XONE_DONGLE_EVT_PAIR_CLIENT:
		pr_debug("%s: XONE_DONGLE_EVT_PAIR_CLIENT", __func__);
		err = xone_dongle_pair_client(evt->dongle, evt->address);
		break;
	case XONE_DONGLE_EVT_ENABLE_PAIRING:
		pr_debug("%s: XONE_DONGLE_EVT_ENABLE_PAIRING", __func__);
		err = xone_dongle_toggle_pairing(evt->dongle, true);
		break;
	case XONE_DONGLE_EVT_ENABLE_ENCRYPTION:
		pr_debug("%s: XONE_DONGLE_EVT_ENABLE_ENCRYPTION", __func__);
		err = xone_dongle_enable_client_encryption(
			evt->dongle, evt->wcid, evt->assoc_id);
		break;
	}

	if (err)
		dev_err(evt->dongle->mt.dev, "%s: handle event failed: %d\n",
			__func__, err);

handle_event_free:
	kfree(evt);
}

static struct xone_dongle_event *
xone_dongle_alloc_event(struct xone_dongle *dongle,
			enum xone_dongle_event_type type)
{
	struct xone_dongle_event *evt;

	evt = kzalloc(sizeof(*evt), GFP_ATOMIC);
	if (!evt)
		return NULL;

	evt->type = type;
	evt->dongle = dongle;
	INIT_WORK(&evt->work, xone_dongle_handle_event);

	return evt;
}

/*
 * Events that act on a client by WCID carry the identity of the client that
 * held the slot when they were queued. The handshake check frees slots from
 * the event workqueue, so by the time such an event runs, the slot may hold a
 * newer client that the event must not touch. An event for an empty slot
 * belongs to a client that is gone already: add_client() publishes a client
 * before the chip learns its WCID. A frame from another sender than the
 * client in the slot is stale as well.
 */
static u32 xone_dongle_get_assoc_id(struct xone_dongle *dongle, u8 wcid,
				    u8 *addr)
{
	struct xone_dongle_client *client;
	unsigned long flags;
	u32 assoc_id = 0;

	spin_lock_irqsave(&dongle->clients_lock, flags);
	client = dongle->clients[wcid - 1];
	/* frames name their sender, chip events (addr == NULL) don't */
	if (client && (!addr || ether_addr_equal(client->address, addr)))
		assoc_id = client->assoc_id;
	spin_unlock_irqrestore(&dongle->clients_lock, flags);

	return assoc_id;
}

/* the parser creates a gip_client only for a packet whose header decodes */
static bool xone_dongle_has_gip_state(struct gip_adapter *adap)
{
	int i;

	for (i = 0; i < GIP_MAX_CLIENTS; i++)
		if (adap->clients[i])
			return true;

	return false;
}

static int xone_dongle_handle_qos_data(struct xone_dongle *dongle,
				       struct sk_buff *skb, u8 wcid, u8 *addr)
{
	struct xone_dongle_client *client;
	int err = 0;
	unsigned long flags;

	if (!wcid || wcid > XONE_DONGLE_MAX_CLIENTS)
		return 0;

	spin_lock_irqsave(&dongle->clients_lock, flags);

	client = dongle->clients[wcid - 1];
	/* data left over from a previous client in this slot isn't ours */
	if (client && ether_addr_equal(client->address, addr)) {
		/*
		 * Active data traffic is the strongest signal that we are on
		 * the right channel. Refresh last_wlan_rx so the pairing scan
		 * does not rotate away while a controller is mid-handshake,
		 * complementing the client_count guard in pairing_scan.
		 */
		if (dongle->pairing)
			dongle->last_wlan_rx = jiffies;
		err = gip_process_buffer(client->adapter, skb->data, skb->len);
		/* even if a later packet in the buffer failed to parse */
		if (!client->gip_started)
			client->gip_started =
				xone_dongle_has_gip_state(client->adapter);
	}

	spin_unlock_irqrestore(&dongle->clients_lock, flags);

	return err;
}

static int xone_dongle_handle_association(struct xone_dongle *dongle, u8 *addr)
{
	struct xone_dongle_event *evt;

	if (dongle->pairing)
		dongle->last_wlan_rx = jiffies;

	evt = xone_dongle_alloc_event(dongle, XONE_DONGLE_EVT_ADD_CLIENT);
	if (!evt)
		return -ENOMEM;

	memcpy(evt->address, addr, ETH_ALEN);

	queue_work(dongle->event_wq, &evt->work);

	return 0;
}

static int xone_dongle_handle_disassociation(struct xone_dongle *dongle,
					     u8 wcid, u8 *addr)
{
	struct xone_dongle_event *evt;
	u32 assoc_id;

	if (!wcid || wcid > XONE_DONGLE_MAX_CLIENTS)
		return 0;

	assoc_id = xone_dongle_get_assoc_id(dongle, wcid, addr);
	if (!assoc_id)
		return 0;

	evt = xone_dongle_alloc_event(dongle, XONE_DONGLE_EVT_REMOVE_CLIENT);
	if (!evt)
		return -ENOMEM;

	evt->wcid = wcid;
	evt->assoc_id = assoc_id;

	queue_work(dongle->event_wq, &evt->work);

	return 0;
}

static int xone_dongle_handle_client_command(struct xone_dongle *dongle,
					     struct sk_buff *skb,
					     u8 wcid, u8 *addr)
{
	struct xone_dongle_event *evt;
	enum xone_dongle_event_type evt_type;
	u32 assoc_id = 0;

	if (skb->len < 2 || skb->data[0] != XONE_MT_WLAN_RESERVED)
		return -EINVAL;

	switch (skb->data[1]) {
	case XONE_MT_CLIENT_PAIR_REQ:
		if (dongle->pairing)
			dongle->last_wlan_rx = jiffies;

		evt_type = XONE_DONGLE_EVT_PAIR_CLIENT;
		break;
	case XONE_MT_CLIENT_ENABLE_ENCRYPTION:
		if (!wcid || wcid > XONE_DONGLE_MAX_CLIENTS)
			return -EINVAL;

		assoc_id = xone_dongle_get_assoc_id(dongle, wcid, addr);
		if (!assoc_id)
			return 0;

		evt_type = XONE_DONGLE_EVT_ENABLE_ENCRYPTION;
		break;
	default:
		return 0;
	}

	evt = xone_dongle_alloc_event(dongle, evt_type);
	if (!evt)
		return -ENOMEM;

	evt->wcid = wcid;
	evt->assoc_id = assoc_id;
	memcpy(evt->address, addr, ETH_ALEN);

	queue_work(dongle->event_wq, &evt->work);

	return 0;
}

static int xone_dongle_handle_button(struct xone_dongle *dongle)
{
	struct xone_dongle_event *evt;

	/*
	 * Refresh last_wlan_rx immediately on a physical button press so the
	 * pairing scan does not rotate to a different channel in the narrow
	 * window between this event being queued and toggle_pairing() being
	 * called by the event handler.
	 */
	if (dongle->pairing)
		dongle->last_wlan_rx = jiffies;

	evt = xone_dongle_alloc_event(dongle, XONE_DONGLE_EVT_ENABLE_PAIRING);
	if (!evt)
		return -ENOMEM;

	queue_work(dongle->event_wq, &evt->work);

	return 0;
}

static int xone_dongle_handle_loss(struct xone_dongle *dongle,
				   struct sk_buff *skb)
{
	u8 wcid;

	if (skb->len < sizeof(wcid))
		return -EINVAL;

	wcid = skb->data[0];
	if (!wcid || wcid > XONE_DONGLE_MAX_CLIENTS)
		return 0;

	dev_dbg(dongle->mt.dev, "%s: wcid=%d\n", __func__, wcid);

	return xone_dongle_handle_disassociation(dongle, wcid, NULL);
}

static int xone_dongle_process_frame(struct xone_dongle *dongle,
				     struct sk_buff *skb,
				     unsigned int hdr_len, u8 wcid)
{
	struct ieee80211_hdr_3addr *hdr =
		(struct ieee80211_hdr_3addr *)skb->data;
	u16 type;

	/* ignore invalid frames */
	if (skb->len < hdr_len || hdr_len < sizeof(*hdr))
		return 0;

	skb_pull(skb, hdr_len);
	type = le16_to_cpu(hdr->frame_control);

	switch (type & (IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE)) {
	case IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_DATA:
		return xone_dongle_handle_qos_data(dongle, skb, wcid,
						   hdr->addr2);
	case IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ASSOC_REQ:
		/*
		 * The channel scan can trigger spurious association frames
		 * carrying multicast or all-zero source addresses (addr2).
		 * A real controller always uses a valid unicast address.
		 * Accepting invalid addresses exhausts the client table.
		 */
		if (!is_valid_ether_addr(hdr->addr2))
			return 0;

		/*
		 * Controllers address their association requests to the
		 * adapter. Requests for another adapter nearby would
		 * otherwise take one of our client slots.
		 */
		if (!ether_addr_equal(hdr->addr1, dongle->mt.address))
			return 0;

		return xone_dongle_handle_association(dongle, hdr->addr2);
	case IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_DISASSOC:
		return xone_dongle_handle_disassociation(dongle, wcid,
							 hdr->addr2);
	case IEEE80211_FTYPE_MGMT | XONE_MT_WLAN_RESERVED:
		return xone_dongle_handle_client_command(dongle, skb, wcid,
							 hdr->addr2);
	}

	return 0;
}

static int xone_dongle_process_wlan(struct xone_dongle *dongle,
				    struct sk_buff *skb)
{
	struct mt76_rxwi *rxwi = (struct mt76_rxwi *)skb->data;
	unsigned int hdr_len;
	u32 ctl;

	if (skb->len < sizeof(*rxwi))
		return -EINVAL;

	skb_pull(skb, sizeof(*rxwi));
	hdr_len = ieee80211_get_hdrlen_from_skb(skb);

	/* 2 bytes of padding after 802.11 header */
	if (rxwi->rxinfo & cpu_to_le32(MT_RXINFO_L2PAD)) {
		if (skb->len < hdr_len + 2)
			return -EINVAL;

		memmove(skb->data + 2, skb->data, hdr_len);
		skb_pull(skb, 2);
	}

	ctl = le32_to_cpu(rxwi->ctl);

	/* drop frames where RXWI claims more data than the USB transfer
	 * actually delivered — commonly the chip's own beacon loopback */
	if (FIELD_GET(MT_RXWI_CTL_MPDU_LEN, ctl) > skb->len)
		return 0;

	skb_trim(skb, FIELD_GET(MT_RXWI_CTL_MPDU_LEN, ctl));

	return xone_dongle_process_frame(dongle, skb, hdr_len,
					 FIELD_GET(MT_RXWI_CTL_WCID, ctl));
}

static int xone_dongle_process_message(struct xone_dongle *dongle,
				       struct sk_buff *skb)
{
	enum mt76_dma_msg_port port;
	u32 info;
	u8 seq, evt;

	/* command header + trailer */
	if (skb->len < MT_CMD_HDR_LEN * 2)
		return -EINVAL;

	info = get_unaligned_le32(skb->data);
	port = FIELD_GET(MT_RX_FCE_INFO_D_PORT, info);

	seq = FIELD_GET(MT_RX_FCE_INFO_CMD_SEQ, info);
	evt = FIELD_GET(MT_RX_FCE_INFO_EVT_TYPE, info);

	/* response to a command sent with a sequence number */
	if (port == MT_CPU_RX_PORT && seq && evt <= XONE_MT_EVT_CMD_RETRY) {
		if (evt != XONE_MT_EVT_CMD_DONE)
			dev_dbg(dongle->mt.dev, "%s: response %u: event %u\n",
				__func__, seq, evt);

		xone_mt76_handle_response(&dongle->mt, seq);
		return 0;
	}

	/* ignore other messages with sequence number 1 */
	if (seq == 0x01)
		return 0;

	/* remove header + trailer */
	skb_pull(skb, MT_CMD_HDR_LEN);
	skb_trim(skb, skb->len - MT_CMD_HDR_LEN);

	if (port == MT_WLAN_PORT)
		return xone_dongle_process_wlan(dongle, skb);

	if (port != MT_CPU_RX_PORT)
		return 0;

	switch (FIELD_GET(MT_RX_FCE_INFO_EVT_TYPE, info)) {
	case XONE_MT_EVT_BUTTON:
		return xone_dongle_handle_button(dongle);
	case XONE_MT_EVT_PACKET_RX:
		return xone_dongle_process_wlan(dongle, skb);
	case XONE_MT_EVT_CLIENT_LOST:
		return xone_dongle_handle_loss(dongle, skb);
	}

	return 0;
}

static int xone_dongle_process_buffer(struct xone_dongle *dongle,
				      void *data, int len)
{
	struct sk_buff *skb;
	int err;

	if (!len)
		return 0;

	skb = dev_alloc_skb(len);
	if (!skb)
		return -ENOMEM;

	skb_put_data(skb, data, len);

	err = xone_dongle_process_message(dongle, skb);
	if (err) {
		dev_err(dongle->mt.dev, "%s: process failed: %d\n",
			__func__, err);
		print_hex_dump_bytes("xone-dongle packet: ", DUMP_PREFIX_NONE,
				     data, len);
	}

	dev_kfree_skb(skb);

	return err;
}

static void xone_dongle_complete_in(struct urb *urb)
{
	struct xone_dongle *dongle = urb->context;
	int err;

	switch (urb->status) {
	case 0:
		break;
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
		usb_anchor_urb(urb, &dongle->urbs_in_idle);
		return;
	default:
		goto resubmit;
	}

	err = xone_dongle_process_buffer(dongle, urb->transfer_buffer,
					 urb->actual_length);
	if (err)
		dev_err(dongle->mt.dev, "%s: process failed: %d\n",
			__func__, err);

resubmit:
	/* can fail during USB device removal */
	err = usb_submit_urb(urb, GFP_ATOMIC);
	if (err) {
		dev_dbg(dongle->mt.dev, "%s: submit failed: %d\n",
			__func__, err);
		usb_anchor_urb(urb, &dongle->urbs_in_idle);
	} else {
		usb_anchor_urb(urb, &dongle->urbs_in_busy);
	}
}

static void xone_dongle_complete_out(struct urb *urb)
{
	struct sk_buff *skb = urb->context;
	struct xone_dongle_skb_cb *cb = (struct xone_dongle_skb_cb *)skb->cb;

	usb_anchor_urb(urb, &cb->dongle->urbs_out_idle);
	dev_consume_skb_any(skb);
}

static int xone_dongle_init_urbs_in(struct xone_dongle *dongle,
				    int ep, int buf_len)
{
	struct xone_mt76 *mt = &dongle->mt;
	struct urb *urb;
	void *buf;
	int i, err;

	for (i = 0; i < XONE_DONGLE_NUM_IN_URBS; i++) {
		urb = usb_alloc_urb(0, GFP_KERNEL);
		if (!urb)
			return -ENOMEM;

		usb_anchor_urb(urb, &dongle->urbs_in_busy);
		usb_free_urb(urb);

		buf = usb_alloc_coherent(mt->udev, buf_len,
					 GFP_KERNEL, &urb->transfer_dma);
		if (!buf)
			return -ENOMEM;

		usb_fill_bulk_urb(urb, mt->udev,
				  usb_rcvbulkpipe(mt->udev, ep), buf, buf_len,
				  xone_dongle_complete_in, dongle);
		urb->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;

		err = usb_submit_urb(urb, GFP_KERNEL);
		if (err)
			return err;
	}

	return 0;
}

static int xone_dongle_init_urbs_out(struct xone_dongle *dongle)
{
	struct xone_mt76 *mt = &dongle->mt;
	struct urb *urb;
	int i;

	for (i = 0; i < XONE_DONGLE_NUM_OUT_URBS; i++) {
		urb = usb_alloc_urb(0, GFP_KERNEL);
		if (!urb)
			return -ENOMEM;

		usb_fill_bulk_urb(urb, mt->udev,
				  usb_sndbulkpipe(mt->udev, XONE_MT_EP_OUT),
				  NULL, 0, xone_dongle_complete_out, NULL);
		usb_anchor_urb(urb, &dongle->urbs_out_idle);
		usb_free_urb(urb);
	}

	return 0;
}

static int xone_dongle_fw_requester(const struct firmware **fw,
				    struct xone_dongle *dongle,
				    const char *fwname)
{
	struct device *dev = dongle->mt.dev;
	int err;

	dev_dbg(dev, "%s: trying to load firmware %s\n", __func__, fwname);
	for (int i = 0; i < XONE_DONGLE_FW_REQ_RETRIES; ++i) {
		if (dongle->fw_state == XONE_DONGLE_FW_STATE_STOP_LOADING) {
			pr_debug("%s: Stopping firmware load on demand", __func__);
			return 1;
		}

		dev_dbg(dev, "%s: attempt: %d\n", __func__, i + 1);
		err = request_firmware(fw, fwname, dev);
		if (!err)
			return 0;

		msleep(XONE_DONGLE_FW_REQ_TIMEOUT_MS);
	}

	return err;
}

static void xone_dongle_fw_load(struct work_struct *work)
{
	struct xone_dongle *dongle =
		container_of(work, struct xone_dongle, load_fw_work);

	struct xone_mt76 *mt = &dongle->mt;
	const struct firmware *fw;
	char fwname[21];
	int err;
	u16 fw_product = dongle->product;

	if (fw_override_pid) {
		dev_info(mt->dev, "Firmware overriden with PID=0x%04x", fw_override_pid);
		fw_product = fw_override_pid;
	}

	sprintf(fwname, "xone_dongle_%04x.bin", fw_product);
	err = xone_dongle_fw_requester(&fw, dongle, fwname);

	/*
	 * Nothing has touched the chip yet. If suspend stopped the load,
	 * stay in STOP_LOADING, so that resume knows it can start it over.
	 * A failure is only published if the load wasn't stopped in the
	 * meantime.
	 */
	if (err) {
		if (cmpxchg(&dongle->fw_state, XONE_DONGLE_FW_STATE_PENDING,
			    XONE_DONGLE_FW_STATE_ERROR) ==
		    XONE_DONGLE_FW_STATE_PENDING)
			dev_err(mt->dev, "%s: request firmware failed: %d\n",
				__func__, err);
		return;
	}

	if (dongle->fw_state == XONE_DONGLE_FW_STATE_STOP_LOADING) {
		release_firmware(fw);
		return;
	}
	dev_dbg(mt->dev, "%s: firmware requested successfully\n", __func__);


	for (int i = 0; i < 5; ++i) {
		err = xone_mt76_load_firmware(mt, fw);
		if (!err)
			break;
		ssleep(1);
	}
	release_firmware(fw);
	if (err) {
		dongle->fw_state = XONE_DONGLE_FW_STATE_ERROR;
		dev_err(mt->dev, "%s: load firmware failed: %d\n",
			__func__, err);
		return;
	}

	err = xone_dongle_init_urbs_out(dongle);
	if (err) {
		dongle->fw_state = XONE_DONGLE_FW_STATE_ERROR;
		return;
	}

	err = xone_dongle_init_urbs_in(dongle, XONE_MT_EP_IN_CMD,
				       XONE_DONGLE_LEN_CMD_PKT);
	if (err) {
		dongle->fw_state = XONE_DONGLE_FW_STATE_ERROR;
		return;
	}

	err = xone_dongle_init_urbs_in(dongle, XONE_MT_EP_IN_WLAN,
				       XONE_DONGLE_LEN_WLAN_PKT);
	if (err) {
		dongle->fw_state = XONE_DONGLE_FW_STATE_ERROR;
		return;
	}

	for (int i = 0; i < 3; i++) {
		err = xone_mt76_init_radio(mt);
		if (err != -ETIMEDOUT)
			break;
		dev_dbg(mt->dev, "%s: init radio timed out, retrying (%d/3)\n",
			__func__, i + 1);
		msleep(500);
	}
	if (err) {
		dongle->fw_state = XONE_DONGLE_FW_STATE_ERROR;
		dev_err(mt->dev, "%s: init radio failed: %d\n", __func__, err);
		return;
	}

	dongle->fw_state = XONE_DONGLE_FW_STATE_READY;

	device_wakeup_enable(&dongle->mt.udev->dev);
	pm_runtime_set_autosuspend_delay(&dongle->mt.udev->dev,
					 XONE_DONGLE_SUSPEND_DELAY);
	usb_enable_autosuspend(dongle->mt.udev);

	/*
	* GK: Unecessary. Proper dongle suspension handles better the strict RX filter 
	* and can allow the reconnection of already paired controllers
	*/
	/*
	 * xone_mt76_init_radio() ends with xone_mt76_set_pairing(false),
	 * which sets the beacon pair flag to 0 and a more restrictive RX
	 * filter. Already-paired controllers can still reconnect in that
	 * state: their association requests are addressed to the adapter,
	 * and the filter lets those through.
	 *
	 * Pairing is enabled here anyway, so that controllers present at
	 * boot or after a replug are picked up without a manual button press.
	 * The channel scan cycles through all 12 channels at 2 s each
	 * (24 s per full cycle), so the timeout must be long enough for
	 * at least two full cycles.  Use the default 60 s timeout.
	 */
	// err = xone_dongle_toggle_pairing(dongle, true);
	// if (err)
	// 	dev_err(mt->dev, "%s: enable pairing failed: %d\n",
	// 		__func__, err);

	xone_dongle_restart_handshake_check(dongle);
}

static int xone_dongle_init(struct xone_dongle *dongle)
{
	init_usb_anchor(&dongle->urbs_out_idle);
	init_usb_anchor(&dongle->urbs_out_busy);
	init_usb_anchor(&dongle->urbs_in_idle);
	init_usb_anchor(&dongle->urbs_in_busy);

	/* the chip starts over, so it can't report anything stale */
	bitmap_zero(dongle->reaped, XONE_DONGLE_MAX_CLIENTS);

	dongle->fw_state = XONE_DONGLE_FW_STATE_PENDING;
	schedule_work(&dongle->load_fw_work);
	return 0;
}

static int xone_dongle_power_off_client(struct xone_dongle *dongle, int index,
					bool silent)
{
	unsigned long flags = 0;
	int err = 0;

	if (index < 0 || index >= XONE_DONGLE_MAX_CLIENTS)
		return -EINVAL;

	spin_lock_irqsave(&dongle->clients_lock, flags);

	if (dongle->clients[index])
		err = gip_power_off_adapter(dongle->clients[index]->adapter);
	else if (!silent)
		err = -ENODEV;

	spin_unlock_irqrestore(&dongle->clients_lock, flags);
	return err;
}

static int xone_dongle_power_off_clients(struct xone_dongle *dongle)
{
	if (dongle->fw_state != XONE_DONGLE_FW_STATE_READY)
		return 0;

	for (int i = 0; i < XONE_DONGLE_MAX_CLIENTS; i++)
		xone_dongle_power_off_client(dongle, i, true);

	/* can time out if new client connects */
	if (!wait_event_timeout(dongle->disconnect_wait,
				!atomic_read(&dongle->client_count),
				XONE_DONGLE_PWR_OFF_TIMEOUT))
		return -ETIMEDOUT;

	return xone_dongle_toggle_pairing(dongle, false);
}

static void xone_dongle_destroy(struct xone_dongle *dongle)
{
	struct xone_dongle_client *client;
	struct urb *urb;
	int i;

	if (dongle->fw_state < XONE_DONGLE_FW_STATE_ERROR) {
		pr_debug("%s: Firmware not loaded, stopping work", __func__);
		dongle->fw_state = XONE_DONGLE_FW_STATE_STOP_LOADING;
	}

	usb_kill_anchored_urbs(&dongle->urbs_in_busy);
	/* cancel fw load before destroying workqueues to avoid use-after-free */
	cancel_work_sync(&dongle->load_fw_work);
	/* fw load may have submitted new IN URBs before it was cancelled */
	usb_kill_anchored_urbs(&dongle->urbs_in_busy);
	/* let pending events (which can arm the check) finish, then cancel it */
	flush_workqueue(dongle->event_wq);
	cancel_delayed_work_sync(&dongle->handshake_work);
	destroy_workqueue(dongle->event_wq);
	cancel_delayed_work_sync(&dongle->pairing_work);
	cancel_delayed_work_sync(&dongle->pairing_scan_work);

	for (i = 0; i < XONE_DONGLE_MAX_CLIENTS; i++) {
		client = dongle->clients[i];
		if (!client)
			continue;

		gip_destroy_adapter(client->adapter);
		kfree(client);
		dongle->clients[i] = NULL;
	}

	usb_kill_anchored_urbs(&dongle->urbs_out_busy);

	while ((urb = usb_get_from_anchor(&dongle->urbs_out_idle)))
		usb_free_urb(urb);

	while ((urb = usb_get_from_anchor(&dongle->urbs_in_idle))) {
		usb_free_coherent(urb->dev, urb->transfer_buffer_length,
				  urb->transfer_buffer, urb->transfer_dma);
		usb_free_urb(urb);
	}

	mutex_destroy(&dongle->pairing_lock);
}

static int xone_dongle_probe(struct usb_interface *intf,
			     const struct usb_device_id *id)
{
	struct xone_dongle *dongle;
	int err;

	dongle = devm_kzalloc(&intf->dev, sizeof(*dongle), GFP_KERNEL);
	if (!dongle)
		return -ENOMEM;

	dongle->mt.dev = &intf->dev;
	dongle->mt.udev = interface_to_usbdev(intf);
	xone_mt76_init(&dongle->mt);

	dongle->vendor = id->idVendor;
	dongle->product = id->idProduct;

	dongle->event_wq = alloc_ordered_workqueue("xone_dongle", 0);
	if (!dongle->event_wq)
		return -ENOMEM;

	mutex_init(&dongle->pairing_lock);
	INIT_DELAYED_WORK(&dongle->pairing_work, xone_dongle_pairing_timeout);
	INIT_DELAYED_WORK(&dongle->pairing_scan_work, xone_dongle_pairing_scan);
	INIT_DELAYED_WORK(&dongle->handshake_work, xone_dongle_handshake_check);
	INIT_WORK(&dongle->load_fw_work, xone_dongle_fw_load);
	spin_lock_init(&dongle->clients_lock);
	init_waitqueue_head(&dongle->disconnect_wait);

	/*
	 * Do not call usb_reset_device() here. On cold boot the MT76 chip
	 * disconnects from USB as a normal part of its firmware startup
	 * sequence (inside xone_mt76_load_ivb). A preceding USB reset leaves
	 * the XHCI port in a state where it cannot cleanly handle that
	 * subsequent disconnect/reconnect cycle, causing the chip to
	 * permanently disappear from the USB bus until a physical replug.
	 *
	 * On warm reboot the firmware survives in RAM, so the chip does not
	 * disconnect at all and the faster xone_mt76_reset_firmware() path
	 * is taken instead — a reset is equally unnecessary there.
	 */
	err = xone_dongle_init(dongle);
	if (err) {
		xone_dongle_destroy(dongle);
		return err;
	}

	usb_set_intfdata(intf, dongle);

	err = device_add_groups(&intf->dev, xone_dongle_groups);
	if (err) {
		xone_dongle_destroy(dongle);
		return err;
	}

	/* enable USB remote wakeup and autosuspend */
	intf->needs_remote_wakeup = true;
	return 0;
}

static void xone_dongle_disconnect(struct usb_interface *intf)
{
	struct xone_dongle *dongle = usb_get_intfdata(intf);
	int err;

	device_remove_groups(&intf->dev, xone_dongle_groups);

	/*
	 * If the dongle was unplugged, the clients can't be told to power off,
	 * and waiting for them to disconnect would block the hub for
	 * XONE_DONGLE_PWR_OFF_TIMEOUT.
	 */
	if (dongle->mt.udev->state != USB_STATE_NOTATTACHED) {
		err = xone_dongle_power_off_clients(dongle);
		if (err)
			dev_dbg(dongle->mt.dev, "%s: power off failed: %d\n",
				__func__, err);
	}

	xone_dongle_destroy(dongle);
	usb_set_intfdata(intf, NULL);
}

static int xone_dongle_suspend(struct usb_interface *intf, pm_message_t message)
{
	struct xone_dongle *dongle = usb_get_intfdata(intf);
	int err;

	/*
	 * Don't let a firmware load run on while the device is suspended.
	 * Stop it if it is still requesting the firmware file: nothing has
	 * touched the chip then, and resume starts it over. Past that point
	 * it can't be stopped, so wait for it to finish (it still enables
	 * pairing after setting READY) and suspend the radio as usual.
	 */
	cmpxchg(&dongle->fw_state, XONE_DONGLE_FW_STATE_PENDING,
		XONE_DONGLE_FW_STATE_STOP_LOADING);
	cancel_work_sync(&dongle->load_fw_work);

	if (dongle->fw_state != XONE_DONGLE_FW_STATE_READY){
		pr_debug("%s: Skipping radio suspend", __func__);
		return 0;
	}

	err = xone_dongle_power_off_clients(dongle);
	if (err)
		dev_err(dongle->mt.dev, "%s: power off failed: %d\n",
			__func__, err);

	usb_kill_anchored_urbs(&dongle->urbs_in_busy);
	/* pending events may still need the OUT URBs */
	flush_workqueue(dongle->event_wq);
	cancel_delayed_work_sync(&dongle->handshake_work);
	usb_kill_anchored_urbs(&dongle->urbs_out_busy);
	cancel_delayed_work_sync(&dongle->pairing_work);
	cancel_delayed_work_sync(&dongle->pairing_scan_work);

	return xone_mt76_suspend_radio(&dongle->mt);
}

static int xone_dongle_resume(struct usb_interface *intf)
{
	struct xone_dongle *dongle = usb_get_intfdata(intf);
	struct urb *urb;
	int err;

	/* suspend stopped the firmware load before it touched the chip */
	if (dongle->fw_state == XONE_DONGLE_FW_STATE_STOP_LOADING) {
		pr_debug("%s: Restarting firmware load", __func__);
		dongle->fw_state = XONE_DONGLE_FW_STATE_PENDING;
		schedule_work(&dongle->load_fw_work);
		return 0;
	}

	if (dongle->fw_state != XONE_DONGLE_FW_STATE_READY) {
		pr_debug("%s: Skipping radio resume", __func__);
		return 0;
	}

	msleep(1500);

	while ((urb = usb_get_from_anchor(&dongle->urbs_in_idle))) {
		usb_anchor_urb(urb, &dongle->urbs_in_busy);
		usb_free_urb(urb);

		err = usb_submit_urb(urb, GFP_KERNEL);
		if (err)
			return err;
	}

	msleep(1000);
	err = xone_mt76_resume_radio(&dongle->mt);
	if (err)
		return err;

	xone_dongle_restart_handshake_check(dongle);

	return 0;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 11, 0)
static void xone_dongle_shutdown(struct device *dev)
{
	struct usb_interface *intf = to_usb_interface(dev);
#else
static void xone_dongle_shutdown(struct usb_interface *intf)
{
#endif
	struct xone_dongle *dongle = usb_get_intfdata(intf);
	int err;

	if (dongle->fw_state != XONE_DONGLE_FW_STATE_READY)
		dongle->fw_state = XONE_DONGLE_FW_STATE_STOP_LOADING;

	if (system_state == SYSTEM_RESTART)
		return;

	err = xone_dongle_power_off_clients(dongle);
	if (err)
		dev_err(dongle->mt.dev, "%s: power off failed: %d\n",
			__func__, err);
}

static int xone_dongle_pre_reset(struct usb_interface *intf)
{
	struct xone_dongle *dongle = usb_get_intfdata(intf);
	struct urb *urb;

	pr_debug("%s", __func__);

	/* For reset during probe */
	if (!dongle)
		return 0;

	if (dongle->fw_state != XONE_DONGLE_FW_STATE_READY)
		dongle->fw_state = XONE_DONGLE_FW_STATE_STOP_LOADING;

	/* fw load arms the handshake check and pairing when it finishes */
	cancel_work_sync(&dongle->load_fw_work);
	usb_kill_anchored_urbs(&dongle->urbs_in_busy);
	flush_workqueue(dongle->event_wq);
	cancel_delayed_work_sync(&dongle->handshake_work);
	cancel_delayed_work_sync(&dongle->pairing_work);
	cancel_delayed_work_sync(&dongle->pairing_scan_work);
	usb_kill_anchored_urbs(&dongle->urbs_out_busy);

	while ((urb = usb_get_from_anchor(&dongle->urbs_out_idle)))
		usb_free_urb(urb);

	while ((urb = usb_get_from_anchor(&dongle->urbs_in_idle))) {
		usb_free_coherent(urb->dev, urb->transfer_buffer_length,
				  urb->transfer_buffer, urb->transfer_dma);
		usb_free_urb(urb);
	}

	return 0;
}

static int xone_dongle_post_reset(struct usb_interface *intf)
{
	struct xone_dongle *dongle = usb_get_intfdata(intf);

	pr_debug("%s", __func__);

	/* For reset during probe */
	if (!dongle)
		return 0;

	pr_debug("%s: Re-initializing dongle after reset", __func__);
	return xone_dongle_init(dongle);
}

static int xone_dongle_reset_resume(struct usb_interface *intf)
{
	struct xone_dongle *dongle = usb_get_intfdata(intf);
	struct xone_dongle_client *client;
	struct urb *urb;
	int i;

	pr_debug("%s", __func__);

	/*
	 * The kernel already reset the USB device before calling
	 * reset_resume — a second usb_reset_device() is redundant and
	 * can leave the XHCI port in a bad state (the same class of bug
	 * as the former usb_reset_device() call in probe).
	 *
	 * Instead, clean up all stale state and reinitialize from scratch.
	 * This also ensures old GIP adapters are destroyed so the
	 * reconnecting controller gets a fresh input device.
	 */
	if (dongle->fw_state < XONE_DONGLE_FW_STATE_ERROR)
		dongle->fw_state = XONE_DONGLE_FW_STATE_STOP_LOADING;

	usb_kill_anchored_urbs(&dongle->urbs_in_busy);
	cancel_work_sync(&dongle->load_fw_work);
	/*
	 * If load_fw_work raced past the STOP_LOADING check and created
	 * new URBs before cancel_work_sync returned, kill them now.
	 */
	usb_kill_anchored_urbs(&dongle->urbs_in_busy);
	/*
	 * Cancel the handshake check before draining: its timer can't queue
	 * work on a draining workqueue, and it must not remove a client while
	 * the loop below destroys them.
	 */
	flush_workqueue(dongle->event_wq);
	cancel_delayed_work_sync(&dongle->handshake_work);
	drain_workqueue(dongle->event_wq);
	cancel_delayed_work_sync(&dongle->pairing_work);
	cancel_delayed_work_sync(&dongle->pairing_scan_work);

	for (i = 0; i < XONE_DONGLE_MAX_CLIENTS; i++) {
		client = dongle->clients[i];
		if (!client)
			continue;
		gip_destroy_adapter(client->adapter);
		kfree(client);
		dongle->clients[i] = NULL;
	}
	atomic_set(&dongle->client_count, 0);

	usb_kill_anchored_urbs(&dongle->urbs_out_busy);

	while ((urb = usb_get_from_anchor(&dongle->urbs_out_idle)))
		usb_free_urb(urb);

	while ((urb = usb_get_from_anchor(&dongle->urbs_in_idle))) {
		usb_free_coherent(urb->dev, urb->transfer_buffer_length,
				  urb->transfer_buffer, urb->transfer_dma);
		usb_free_urb(urb);
	}

	dongle->pairing = false;
	dongle->pairing_scan_idx = 0;
	dongle->last_wlan_rx = 0;

	return xone_dongle_init(dongle);
}

static const struct usb_device_id xone_dongle_id_table[] = {
	{ USB_DEVICE(0x045e, 0x02e6) }, /* old dongle */
	{ USB_DEVICE(0x045e, 0x02fe) }, /* new dongle */
	{ USB_DEVICE(0x045e, 0x02f9) }, /* built-in dongle (ASUS, Lenovo) */
	{ USB_DEVICE(0x045e, 0x091e) }, /* built-in dongle (Surface Book 2) */
	{ },
};

static struct usb_driver xone_dongle_driver = {
	.name = "xone-dongle",
	.probe = xone_dongle_probe,
	.disconnect = xone_dongle_disconnect,
	.id_table = xone_dongle_id_table,
	.suspend = xone_dongle_suspend,
	.resume = xone_dongle_resume,
	.reset_resume = xone_dongle_reset_resume,

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
	.drvwrap.driver.shutdown = xone_dongle_shutdown,
#elif LINUX_VERSION_CODE < KERNEL_VERSION(6, 11, 0)
	.driver.shutdown = xone_dongle_shutdown,
#else
	.shutdown = xone_dongle_shutdown,
#endif
	.pre_reset = xone_dongle_pre_reset,
	.post_reset = xone_dongle_post_reset,
	.supports_autosuspend = true,
	.disable_hub_initiated_lpm = true,
	.soft_unbind = true,
};

module_usb_driver(xone_dongle_driver);

MODULE_DEVICE_TABLE(usb, xone_dongle_id_table);
MODULE_AUTHOR("Severin von Wnuck-Lipinski <severinvonw@outlook.de>");
MODULE_DESCRIPTION("xone dongle driver");
MODULE_VERSION("#VERSION#");
MODULE_LICENSE("GPL");
