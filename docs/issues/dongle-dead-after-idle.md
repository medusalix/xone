# Dongle listed but dead after idle or system sleep

Reported 2026-12-15, Fedora PC (openSU issue 298): after the PC slept, the dongle was still listed but no
controller worked until it was replugged. It could not be made to happen reliably.

Causes, from the PC's journal. Two cases end with a dongle that only a replug brings back:

- Idle autosuspend (boot -4): the radio suspended at 20:09 (`xone_mt76_suspend_radio: suspended`), and the next
  dongle event is the replug at 21:17, with no `xone_mt76_resume_radio: resumed` before it. This fork, then based on
  medusalix/xone, suspended the radio 60 s after the last controller left and counted on wake-on-wireless to resume
  it; the wake never came, so `xone_dongle_resume` never ran.
- System sleep (boot -2 to -1): PM suspend began on 2026-12-12 at 01:56:52, and the next dongle event is the replug at
  11:38. This is the player's case, traced on 2026-12-16 in `dongle-gone-after-system-sleep.md`.

Fix: this fork moves onto dlundqvist/xone, the maintained xone (now `master`), which:
- turns USB autosuspend off for the dongle (b165dbc "Disable autosuspend of the dongle", 295a992), which removes the
  idle case by never suspending, not by a resume that now works;
- restores normal traffic routing after wake-on-wireless (#185) and reinitialises in a `reset_resume` handler (#184),
  for the same "solid light, dead until replug" after system sleep on the same dongle (`045e:02e6`, its issues #156,
  #162). This did not cure the sleep case: on 2026-12-16 the dongle never enumerated again after S3, so no driver
  callback ran (`dongle-gone-after-system-sleep.md`);
- stops a firmware load that a suspend interrupts (#244).

Dropped: an uncommitted change of 2026-12-10 in `transport/dongle.c` that queued a USB reset when
`xone_dongle_resume` failed to resubmit its URBs or resume the radio. No log shows that resume ever failed; in the
failures resume never ran, and the maintained resume and `reset_resume` paths replace the code it changed.

The maintained driver asks for its firmware as `xone_dongle_<product>.bin` (this fork used
`xow_dongle_<product>.bin`), so installing it also runs `install/firmware.sh` (which now takes `cabextract` where `bsdtar` is missing, as on
the PC).

Not yet shown on the PC: installing needs root. Steps for the player:

1. `ssh -t <pc> 'sudo /home/bhamil/repo/xone/setup.sh install'` (the checkout is on `maintained-rebase`); no
   restart needed.
2. Turn a paired controller on (hold the Xbox button): it connects, and
   `cat /sys/bus/usb/drivers/xone-dongle/*/active_clients` shows one `*`.
3. Turn it off (hold the Xbox button about 6 s), leave the PC alone for at least 5 minutes, turn it on again: it
   connects without a replug.
4. Pairing without root: the Xbox Pairing shortcut makes the dongle's light blink; holding the controller's pair
   button pairs it.
5. Disconnecting one controller without root: `echo 1 > /sys/bus/usb/drivers/xone-dongle/*/gip*/power_off` turns
   that controller off.

Shown on the PC 2026-12-15 after `setup.sh install` (0.5.8-45-gdc21c34) and a replug: 3-2:1.0 bound
to `xone-dongle`, a controller connected (`gip0`), and `echo 1 > gip0/power_off` as the user
turned it off (`active_clients` 0), so the udev rule works. The dongle's `power/control` is `on`
and its `runtime_status` `active`: the maintained driver sets `.supports_autosuspend = false`
(`transport/dongle.c`), so the runtime suspend that left the dongle dead never runs. The failure
is avoided by not suspending, not by a resume that now works; a dongle under the old driver's
autosuspend would still fail the same way.

Still open on the PC: pairing from the Xbox Pairing shortcut (the dongle's LED blinking, a
controller paired by its pair button) and a controller reconnecting after the PC has been idle
for 5 minutes.
