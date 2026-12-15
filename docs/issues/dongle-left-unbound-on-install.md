# A dongle plugged in during `setup.sh install` is left without a driver

Seen 2026-12-15 on Fedora (kernel 7.3.8-300.fc45): `setup.sh install` installed 0.5.8-45-gdc21c34
and ended with "(no dongle plugged in)" while the 045e:02e6 dongle was plugged in at 3-2.

From the kernel log:

- 20:46:28 the install's `uninstall.sh --no-firmware` unloads the old xone; `uninstall.sh` also
  deletes `/etc/modprobe.d/xone-blacklist.conf`.
- 20:52:43, while DKMS was still building, a uevent for the now driverless dongle made udev load
  every module whose alias matches it. mt76x2u's own ID table lists 045e:02e6 and 045e:02fe, and
  with no blacklist it loaded first and took 3-2:1.0 (`MCU resp evt:9` errors, `wlp13s0f3u2`);
  the new `xone-dongle` registered two seconds later and found the interface taken. The dongle did
  not re-enumerate: there was only a reset from mt76x2u's probe and the device number stayed 2.
  The journal does not show what sent the uevent; no command ran through sudo then.
- 21:03:52 `install.sh` put the blacklist back and unloaded mt76x2u, which left 3-2:1.0
  unbound; `modprobe xone_dongle` did nothing, since the module was already loaded, so nothing
  probed the dongle again until it was replugged.

The old fork did have the mt76x2u blacklist (`install/modprobe.conf`, the same file); the gap
was the reinstall deleting it for the length of the DKMS build.

Fix:

- `install.sh` writes the blacklist before the DKMS build, right after removing the old version,
  so mt76x2u cannot be autoloaded for the dongle in between.
- `setup.sh`, after loading the driver, gives every USB interface whose modalias resolves to
  `xone_dongle` and is unbound or held by another driver to `xone-dongle`, and lists each dongle
  it ends up with (vendor:product, interface, its `pairing` and `poweroff` files).

Checked on the same machine as the user, without root: the selection picks 3-2:1.0 alone and the
listing prints `dongle 045e:02e6 at 3-2:1.0` with both files at 0666. The unbind and bind writes
run the next time `setup.sh install` runs with root.
