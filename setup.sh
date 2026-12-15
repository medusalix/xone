#!/usr/bin/env bash
# Builds and installs this xone checkout on this machine in one step, without prompts.

set -eu

usage() {
    cat <<EOF
Usage: sudo $0 install
       $0 --help

install   Build the modules as the user who ran sudo (a compile error stops here, before anything
          installed is touched), then install them with DKMS (removing any older xone), the dongle
          firmware, the udev rule that lets the signed-in user pair and power off controllers, the
          Xbox Pairing shortcut, and load the driver. Works over 'ssh -t'.
--help    Show this text and exit.
EOF
}

case "${1:-}" in
    -h|--help)
        usage
        exit 0
        ;;
    install)
        ;;
    *)
        usage >&2
        exit 2
        ;;
esac

if [ "$(id -u)" -ne 0 ] || [ -z "${SUDO_USER:-}" ]; then
    echo "Run it through sudo from your own account: sudo $0 install" >&2
    exit 1
fi

repo=$(dirname "$(readlink -f "$0")")
kernel_build="/lib/modules/$(uname -r)/build"

echo "Building as $SUDO_USER..."
sudo -u "$SUDO_USER" make -C "$kernel_build" M="$repo" modules
sudo -u "$SUDO_USER" make -C "$kernel_build" M="$repo" clean

cd "$repo"
./install.sh

work=$(mktemp -d)
(cd "$work" && "$repo/install/firmware.sh" --skip-disclaimer)
rmdir "$work"

(cd pairing && ./setup-pairing-tool.sh)

modprobe xone_dongle
udevadm settle

# A dongle plugged in before the install sits unbound, or with mt76x2u, whose ID table lists it too.
for interface in /sys/bus/usb/devices/*:*; do
    if ! modprobe --resolve-alias "$(cat "$interface/modalias")" | grep -qx xone_dongle; then
        continue
    fi
    name=${interface##*/}
    if [ -e "$interface/driver" ]; then
        [ "$(basename "$(readlink -f "$interface/driver")")" = xone-dongle ] && continue
        echo "$name" > "$interface/driver/unbind"
    fi
    echo "$name" > /sys/bus/usb/drivers/xone-dongle/bind
done

echo
echo "xone is installed and loaded."
dongles=0
for interface in /sys/bus/usb/drivers/xone-dongle/*:*; do
    [ -e "$interface" ] || continue
    device=$(readlink -f "$interface/..")
    echo "  dongle $(cat "$device/idVendor"):$(cat "$device/idProduct") at ${interface##*/}"
    ls -l "$interface/pairing" "$interface/poweroff" | sed 's/^/    /'
    dongles=$((dongles + 1))
done
[ "$dongles" -gt 0 ] || echo "  (no dongle plugged in)"
