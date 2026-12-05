#!/bin/bash
# Run under systemd with the existing bx71-webhid service stopped.
set -eu
cd "$(dirname "$0")"
test "$(hostname)" = bx71-7020
grep -qw mem=480M /proc/cmdline
test -s /lib/firmware/bx71_j3.bit.bin
test -x ./bx71_daemon
test -x ./lvgl_simulator
if [ ! -e /dev/hidg0 ]; then
    /opt/bx71/scripts/setup_usb_hid.sh start
fi
for dev in 43c20000.dma 43c30000.v_tc; do
    driver=/sys/bus/platform/devices/$dev/driver
    if [ -e "$driver" ]; then echo "$dev" > "$driver/unbind"; fi
done
manager=/sys/class/fpga_manager/fpga0
echo 0 > "$manager/flags"
echo bx71_j3.bit.bin > "$manager/firmware"
test "$(cat "$manager/state")" = operating
mkdir -p /run/bx71
export LD_LIBRARY_PATH="$PWD"
./bx71_daemon --mode hw --caps
./bx71_daemon --mode hw --hidg /dev/hidg0 --panel-socket /run/bx71/j3.sock &
engine=$!
panel=
stop() {
    kill "$engine" $panel 2>/dev/null || true
    wait || true
}
trap stop EXIT
trap 'exit 0' TERM INT
./lvgl_simulator --bx71-unix /run/bx71/j3.sock &
panel=$!
wait -n
exit 1
