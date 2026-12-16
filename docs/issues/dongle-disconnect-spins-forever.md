---
id: 5
title: Unplugging the dongle during firmware load spins the USB hub worker forever
status: fixed
symptom: after a replug the usb_hub_wq kworker spins at ~80% CPU in usb_kill_anchored_urbs under xone_dongle_disconnect, and the port's sysfs reads block until reboot
state_items: []
tags: [dongle, disconnect, urb]
created: 2026-12-16
updated: 2026-12-16
---

# Unplugging the dongle during firmware load spins the USB hub worker forever

Seen 2026-12-16 on the Fedora PC (openSU issue 298), driver 0.5.8-51-g5e63462, kernel 7.3.8. The dongle
(`045e:02e6`) was replugged at 19:44:29, enumerated as device 11 on port 3-2 and disconnected in the same second.
From then on the `usb_hub_wq` kworker ran at about 80% of a core; perf put 71% of it in
`usb_kill_anchored_urbs` ← `xone_dongle_destroy` ← `xone_dongle_disconnect` ← `usb_disconnect` ← `hub_event`.
The worker holds the port's device lock, so every read of its sysfs attributes blocks (SDL gamepad scans hang),
the port is never re-enumerated, and only a reboot clears it.

## Cause

`transport/dongle.c:xone_dongle_init_urbs_in` anchored each IN URB on `urbs_in_busy` before allocating its buffer
and submitting it, and returned on failure with the URB still on the busy anchor. In the USB core (7.3.8,
`drivers/usb/core/urb.c`) only `__usb_hcd_giveback_urb` unanchors a URB; `usb_kill_urb` returns at once for a URB
that was never submitted (`urb->ep` is only set by a submit that gets past the device-state check), so
`usb_kill_anchored_urbs` loops on it forever. When the chip drops off the bus during the firmware load, the
submit fails with `-ENODEV`, and `xone_dongle_destroy`'s second kill, after `cancel_work_sync(&load_fw_work)`,
never returns. The journal has no driver line for this run, so which submit failed on the PC is inferred; the
stack and the loop are not.

`xone_dongle_resume` had the same pattern (idle → busy, then submit, returning on failure), which would hang the
next disconnect or reset after a failed resume. `xone_dongle_complete_in` submitted first and anchored after, so a
URB completing on another CPU in that window could be anchored twice. The OUT path
(`xone_dongle_submit_buffer`) already unanchored on failure.

## Fix

`xone_dongle_submit_urb_in` is the one place an IN URB goes onto `urbs_in_busy`: it anchors, submits, and on
failure moves the URB back to `urbs_in_idle`, where teardown frees it and its buffer. `init_urbs_in`, `resume` and
`complete_in` all use it, so the busy anchor only ever holds submitted URBs and every kill of it ends.
`init_urbs_in` also frees a URB whose buffer allocation failed instead of leaving it anchored without one.

## Proof

A test-only build of HEAD and of the fix (the chip's firmware load replaced by success, never installed) ran in a
QEMU guest booting the PC's own 7.3.8 kernel, with `dummy_hcd` and a configfs gadget posing as `045e:02e6`. The
gadget has no endpoints 4 and 5 IN, so `init_urbs_in` fails its submit (`-ENOENT`), the same unsubmitted-URB state
as the field's `-ENODEV`. Then the gadget is unplugged:

- HEAD: `usb 1-1` is still present 10 s after the disconnect; the NMI backtrace shows the `usb_hub_wq` kworker
  in `usb_kill_anchored_urbs` ← `xone_dongle_destroy` ← `xone_dongle_disconnect` ← `hub_event`, the PC's stack.
  The guest then cannot power off (shutdown waits for the device lock).
- Fix: the disconnect completes at once and the guest powers off.

The resume and completion paths are fixed by the same helper and checked by reading, not by a run.
