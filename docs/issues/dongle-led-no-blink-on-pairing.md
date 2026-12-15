# Dongle LED did not blink when pairing was switched on

Reported 2026-12-04, Fedora (kernel 7.3.6, xone v0.3-62-gfb4e451): the LED now blinks as
expected, but a few hours earlier it did not. The user ran the Xbox Pairing shortcut (`xone-pair`), saw no
blink, replugged the dongle, ran it again, still no blink. At 01:06 the same write to `pair`
blinked and a controller paired.

Kernel log, 2026-12-03:
- 13:30 dongle initialised at boot; 13:31 `xone_mt76_suspend_radio: suspended` (USB autosuspend,
  `power/control=auto`, 60 s delay); 18:59 `resumed`.
- 22:54:30 `xone_dongle_toggle_pairing: enabled=1` (logged only after `xone_mt76_set_led_mode`
  returned 0), no blink; 22:54:41 USB disconnect (the user's replug).
- 22:54:46 firmware sent and radio initialised; 22:54:54 `enabled=1` again, no blink; 22:55:17
  USB disconnect (replug).
- 2026-12-04 01:06:11 `enabled=1`, blinked; controller paired at 01:06:22.

Status: not reproduced. The driver reported the blink command accepted both times it did not blink.
Next: reproduce right after boot and after an autosuspend/resume cycle, and right after a replug,
with the user watching the LED.

2026-12-15: the log above shows the radio had been autosuspended and resumed before the first try. The dongle's
autosuspend is the cause of `dongle-dead-after-idle.md`, and the maintained driver this fork moves onto turns it off.
Check again after installing it.
