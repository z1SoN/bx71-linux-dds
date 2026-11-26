#!/bin/sh
# Target Zynq Linux bring-up script for BX71-7020 Linux + HDMI + Streaming xfft + 50MHz DDS + WebHID.
# Usage:
#   sudo ./setup_board.sh [--bit /lib/firmware/bx71_linux.bit.bin] [--sock /run/bx71/engine.sock] [--live-hdmi] [--hidg /dev/hidg0]
set -eu

BIT_BIN=""
SOCK_PATH="/run/bx71/engine.sock"
LIVE_HDMI=0
HIDG_DEV=""
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DAEMON_BIN="${BX71_DAEMON:-/opt/bx71/bin/bx71_daemon}"
LIB_DIR="${BX71_LIB_DIR:-/opt/bx71/lib}"

while [ $# -gt 0 ]; do
    case "$1" in
        --bit) BIT_BIN="$2"; shift 2 ;;
        --sock) SOCK_PATH="$2"; shift 2 ;;
        --live-hdmi) LIVE_HDMI=1; shift ;;
        --hidg) HIDG_DEV="${2:-/dev/hidg0}"; shift 2 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done

# 1. Optional runtime bitstream reload via Linux FPGA Manager
if [ -n "$BIT_BIN" ]; then
    echo "Loading PL bitstream: $BIT_BIN"
    echo 0 > /sys/class/fpga_manager/fpga0/flags
    echo "$(basename "$BIT_BIN")" > /sys/class/fpga_manager/fpga0/firmware
fi

# 2. Load UIO and u-dma-buf kernel modules if built as modules
modprobe uio_pdrv_genirq of_id=generic-uio 2>/dev/null || true
if [ ! -e /dev/udmabuf0 ]; then
    modprobe u-dma-buf udmabuf0=4194304 2>/dev/null || true
fi

# 3. Ensure runtime socket directory exists
mkdir -p "$(dirname "$SOCK_PATH")"
export LD_LIBRARY_PATH="${LIB_DIR}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# 4. Probe PL capabilities & optionally hand HDMI over from colorbar to Linux DRM framebuffer
echo "Probing BX71 PL & engine capabilities..."
"$DAEMON_BIN" --mode auto --caps

if [ "$LIVE_HDMI" -eq 1 ]; then
    echo "Switching HDMI mux from colorbar test pattern to Linux DRM VDMA framebuffer..."
    printf 'hdmi_control\n{"TestPattern":false}' > /tmp/bx71_hdmi.req
    "$DAEMON_BIN" --mode auto --once /tmp/bx71_hdmi.req /tmp/bx71_hdmi.out
    cat /tmp/bx71_hdmi.out; echo ""
    rm -f /tmp/bx71_hdmi.req /tmp/bx71_hdmi.out
fi

# 5. Start resident measurement daemon on USB 512B WebHID (/dev/hidg0) or Unix Domain Socket
if [ -n "$HIDG_DEV" ]; then
    if [ ! -e "$HIDG_DEV" ] && [ -x "$SCRIPT_DIR/setup_usb_hid.sh" ]; then
        echo "Configuring official Linux ConfigFS f_hid 512B USB Gadget..."
        "$SCRIPT_DIR/setup_usb_hid.sh" start
    fi
    echo "Starting bx71_daemon (--trace) on WebHID 512B gadget $HIDG_DEV"
    exec "$DAEMON_BIN" --mode auto --trace --hidg "$HIDG_DEV"
else
    echo "Starting bx71_daemon (--trace) on unix://$SOCK_PATH"
    exec "$DAEMON_BIN" --mode auto --trace --unix "$SOCK_PATH"
fi
