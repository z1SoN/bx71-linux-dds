#!/bin/bash
# BX71-7020 J3 数字回环试运行。只在 /run 下切换服务，重新上电仍由原始 SD 配置启动。
# 同目录需包含 bx71_daemon、libbx71_hw.so、lvgl_simulator、bx71_linux.bit.bin 及 SHA256SUMS。
set -euo pipefail
unit=bx71-webhid.service
panel=/opt/bx71/panel
boot=/lib/firmware/bx71_j3.bit.bin
script=try_board.sh
runtime=/run/bx71-v520
# systemd 在 /etc 与 /run 之间按文件名统一排序。必须排在现有 j3.conf 之后。
drop=/run/systemd/system/$unit.d/zz-bx71-v520.conf
manager=/sys/class/fpga_manager/fpga0
test "$(id -u)" = 0
test "$(hostname)" = bx71-7020
grep -qw mem=480M /proc/cmdline
test -s "$boot" && test -x "$panel/lvgl_simulator" && test -f "$panel/start-j3.sh"

restore() {
    if test -f "$drop"; then
        grep -Fxq "ExecStart=/bin/bash $runtime/$script run" "$drop" || return 1
        systemctl stop "$unit"
        unlink "$drop"
        systemctl daemon-reload
    fi
    systemctl start "$unit"
    sleep 3
    systemctl is-active "$unit"
    test -S /run/bx71/j3.sock
    pidof bx71_daemon lvgl_simulator
}

case "${1:-}" in
restore) restore; exit ;;
run)
    cd "$runtime"
    sha256sum -c SHA256SUMS
    name=$(cat image-name)
    cmp bx71_linux.bit.bin "/lib/firmware/$name"
    # 只有原面板服务已经释放硬件时才允许复用 FPGA Manager。
    test -e /dev/hidg0
    echo 0 > "$manager/flags"
    echo "$name" > "$manager/firmware"
    test "$(cat "$manager/state")" = operating
    export LD_LIBRARY_PATH="$runtime"
    caps=$(./bx71_daemon --mode hw --caps)
    for field in '"PlVersion":"5.2.0"' '"EngineVersion":"5.2.0"' '"ProtocolVersion":3' '"BoardMeters":true' '"Tpdf32":true' '"SimulatedHardware":false'; do
        grep -Fq "$field" <<<"$caps"
    done
    ./bx71_daemon --mode hw --hidg /dev/hidg0 --panel-socket /run/bx71/j3.sock &
    engine=$!
    display=
    stop() {
        kill "$engine" $display 2>/dev/null || true
        wait || true
    }
    trap stop EXIT
    trap 'exit 0' INT TERM
    cd "$panel"
    LD_LIBRARY_PATH="$runtime:$panel" "$runtime/lvgl_simulator" --bx71-unix /run/bx71/j3.sock &
    display=$!
    wait -n
    exit 1 ;;
start)
    cd "$(dirname "$0")"
    test ! -e "$drop"
    test ! -L "$runtime"
    systemctl is-active "$unit"
    test -S /run/bx71/j3.sock
    sha256sum -c SHA256SUMS
    name=bx71lab_$(sha256sum bx71_linux.bit.bin | cut -c1-12).bit.bin
    if test -e "/lib/firmware/$name"; then
        cmp bx71_linux.bit.bin "/lib/firmware/$name"
    else
        install -m600 bx71_linux.bit.bin "/lib/firmware/$name"
    fi
    install -d -m700 "$runtime"
    install -m700 bx71_daemon libbx71_hw.so lvgl_simulator "$script" "$runtime/"
    install -m600 bx71_linux.bit.bin SHA256SUMS "$runtime/"
    echo "$name" > "$runtime/image-name"
    install -d "$(dirname "$drop")"
    trap 'restore' ERR
    systemctl stop "$unit"
    printf '[Service]\nExecStart=\nExecStart=/bin/bash %s/%s run\n' "$runtime" "$script" > "$drop"
    systemctl daemon-reload
    systemctl show -p ExecStart "$unit" | grep -F "$runtime/$script run"
    systemctl start "$unit"
    sleep 5
    systemctl is-active "$unit"
    test -S /run/bx71/j3.sock
    test "$(readlink /proc/$(pidof bx71_daemon)/exe)" = "$runtime/bx71_daemon"
    test "$(readlink /proc/$(pidof lvgl_simulator)/exe)" = "$runtime/lvgl_simulator"
    test "$(cat "$manager/state")" = operating
    trap - ERR
    echo 'BX71_RUNTIME_ACTIVE' ;;
*) echo "Usage: bash $script start | restore" >&2; exit 2 ;;
esac
