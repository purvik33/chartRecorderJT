#!/bin/bash
# setup-kiosk.sh - one-time setup for silent "instrument style" boot.
# Run on the Pi as: sudo bash scripts/setup-kiosk.sh
# Result: power on -> JETPACE splash (white, red logo) -> recorder UI.
# No text, no platform logos, no login prompt on the display. SSH stays
# fully available.
set -e

BOOTDIR=/boot/firmware
[ -d "$BOOTDIR" ] || BOOTDIR=/boot   # older Raspberry Pi OS
CONFIG=$BOOTDIR/config.txt
CMDLINE=$BOOTDIR/cmdline.txt
APPDIR=$(cd "$(dirname "$0")/.." && pwd)

echo "== 1. config.txt: no rainbow splash, no boot delay"
grep -q "^disable_splash=1" $CONFIG || echo "disable_splash=1" >> $CONFIG
grep -q "^boot_delay=0"     $CONFIG || echo "boot_delay=0"     >> $CONFIG

echo "== 1b. config.txt: RECORDER_PI4_BASE board (RTC + two RS-485 ports)"
# RTC DS3231 on I2C1 (0x68). RS485-1 card link = UART3 (TX GPIO4, RX GPIO5,
# driver enable RTS3 GPIO7) -> /dev/ttyAMA3. RS485-2 Modbus out = UART5
# (TX GPIO12, RX GPIO13) -> /dev/ttyAMA5; its enable line GPIO15 is held low
# until the application uses that port. UART0 must be off: it would claim
# GPIO14 / GPIO15.
if ! grep -q "^dtoverlay=uart3,ctsrts" $CONFIG; then
    sed -i -e "s/^enable_uart=1/enable_uart=0/" -e "/^dtoverlay=uart0/d" $CONFIG
    cat >> $CONFIG <<'CFG'

# RECORDER_PI4_BASE base board
dtoverlay=
dtparam=uart0=off
dtparam=i2c_arm=on
dtoverlay=i2c-rtc,ds3231
dtoverlay=uart3,ctsrts
dtoverlay=uart5
gpio=15=op,dl
CFG
fi

echo "== 2. cmdline.txt: silence kernel output on the display"
for opt in "quiet" "loglevel=3" "logo.nologo" "vt.global_cursor_default=0" "consoleblank=0"; do
    grep -q "$opt" $CMDLINE || sed -i "s/$/ $opt/" $CMDLINE
done
# send any remaining console output to invisible tty3
grep -q "console=tty3" $CMDLINE || sed -i "s/console=tty1/console=tty3/" $CMDLINE

echo "== 2b. boot splash: JETPACE logo on white until the recorder starts"
# console=tty3 makes Plymouth think it is on a serial console and fall
# back to boot TEXT on the display; plymouth.ignore-serial-consoles stops
# that. Never leave Plymouth enabled without it.
if [ -x /usr/sbin/plymouth-set-default-theme ]; then
    mkdir -p /usr/share/plymouth/themes/jetpace
    cp "$APPDIR"/scripts/plymouth/jetpace/* /usr/share/plymouth/themes/jetpace/
    chmod 644 /usr/share/plymouth/themes/jetpace/*
    sed -i "s/ plymouth.enable=0//" $CMDLINE
    for opt in "splash" "plymouth.ignore-serial-consoles"; do
        grep -q "$opt" $CMDLINE || sed -i "s/$/ $opt/" $CMDLINE
    done
    plymouth-set-default-theme -R jetpace     # also rebuilds the initramfs
    # The display controller is announced a few ms before its panel is
    # usable; Plymouth, opening it at once, then shows three boxes instead
    # of the logo (about 1 start in 5). Hold the event until the panel is up.
    install -m 755 "$APPDIR"/scripts/plymouth/jp-display-ready /usr/local/sbin/jp-display-ready
    install -m 644 "$APPDIR"/scripts/plymouth/61-jp-display-ready.rules /etc/udev/rules.d/61-jp-display-ready.rules
    udevadm control --reload
else
    echo "   NOTE: plymouth is not installed - the screen stays black until"
    echo "   the recorder starts (apt install plymouth plymouth-themes)."
    grep -q "plymouth.enable=0" $CMDLINE || sed -i "s/$/ plymouth.enable=0/" $CMDLINE
fi

echo "== 3. disable the login prompt on the display (SSH unaffected)"
systemctl disable getty@tty1.service

echo "== 4. install the recorder app + autostart service"
mkdir -p /opt/recorder
if [ -f "$APPDIR/build/recorder_ui" ]; then
    cp "$APPDIR/build/recorder_ui" /opt/recorder/
else
    echo "   NOTE: build/recorder_ui not found - build first, then re-run,"
    echo "   or copy the binary to /opt/recorder/recorder_ui manually."
fi
cp "$APPDIR/scripts/recorder.service" /etc/systemd/system/
install -m 755 "$APPDIR/scripts/recorder-rollback.sh" /usr/local/sbin/recorder-rollback
systemctl daemon-reload
systemctl enable recorder.service

echo ""
echo "Done. Reboot to test:  sudo reboot"
echo "Stop the UI for development:   sudo systemctl stop recorder"
echo "Disable autostart temporarily: sudo systemctl disable recorder"
