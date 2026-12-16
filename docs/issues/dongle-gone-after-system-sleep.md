---
id: 4
title: Dongle no longer enumerates after a long system sleep
status: investigating
symptom: after an S3 sleep of hours the dongle's port logs descriptor read -110 and address -62 until replugged
state_items: []
tags: [suspend, dongle, firmware]
created: 2026-12-16
updated: 2026-12-16
---

# Dongle no longer enumerates after a long system sleep

Seen 2026-12-16 on the Fedora PC (openSU issue 298), driver 0.5.8-45-gdc21c34, dongle `045e:02e6` on port 3-2
(its MAC flagged as a likely clone). It worked from 2026-12-15 21:08 until the S3 sleep that began at 04:45:42.
On waking at 09:11:31 the host reset every port, as it does after this board's S3; port 3-2 answered nothing
(`device descriptor read/64, error -110`, `device not accepting address, error -62`, over 2000 times, resume taking
70 s). No driver callback ran, so `reset_resume` could not help. Only a replug brings it back.

## Cause

`transport/dongle.c:xone_dongle_suspend` stopped the MAC and armed wake-on-wireless
(`transport/mt76.c:xone_mt76_suspend_radio`, which routes received frames to the host) on every system sleep, and
`xone_dongle_fw_load` forced the device's USB remote wakeup on. The dongle keeps its power through S3 here, so
Microsoft's firmware sat in USB suspend for hours ready to signal a wake. On this PC that wake cannot be delivered:
bus 3's root hub has `power/wakeup` disabled. The firmware stopped answering USB, which fits it signalling a remote
wake that the host never answered. That last step is inferred, because the firmware is closed and only one failure
is logged. The same adapter also once failed to come back from wake-on-wireless under the old runtime autosuspend
(`dongle-dead-after-idle.md`, boot -4).

A power cycle from software is not possible on this PC. The xHCI at 0000:0d:00.3 reports hcc params `0x0278ffe5`,
whose PPC bit (3) is clear, so its ports have no power switching. Writing a port's `disable` attribute would only
disable it logically, and VBUS would stay on, so a sleep hook that disables the port would not reset the firmware.

## Fix

- `xone_dongle_suspend` passes the USB core's own decision (`udev->do_remote_wakeup`, set by `choose_wakeup()`
  before the interface suspends) to `xone_mt76_suspend_radio(mt, wake)`. Without remote wakeup the MAC is
  stopped and wake-on-wireless stays off, so the firmware has nothing to signal during sleep. Resume and
  `reset_resume` work unchanged from either state.
- `xone_dongle_fw_load` no longer calls `device_wakeup_enable()`. Waking the PC with a controller is opt-in through
  the dongle's `power/wakeup`, like any USB device. It only works when the hubs above the dongle may wake the system
  too.
- The suspend line is logged at info level (`radio stopped, wake-on-wireless off|on`), so the journal shows which
  state the dongle slept in.

Risk: a controller no longer wakes the PC unless the user enables it. If someone enables the dongle's wakeup
while the root hub's stays off, they bring back the hypothesised hang.

## Still to prove

The dongle has to come back after an S3 sleep of several hours on the PC, with a controller connecting after
resume. If it still fails with wake-on-wireless off, the firmware cannot handle a port reset out of USB suspend
at all. The remaining cures would then be to return the chip to its boot ROM before sleep (no known command for
Microsoft's firmware), or to have the board cut USB power in S3 (an ErP-style BIOS setting, which also stops USB
keyboards waking the PC).
