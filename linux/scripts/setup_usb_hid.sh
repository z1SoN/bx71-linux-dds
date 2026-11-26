#!/bin/sh
# ==============================================================================
# setup_usb_hid.sh
# 复用 Linux 内核官方 ConfigFS + f_hid 驱动，将 BX71 USB3320 (USB_HOST1)
# 枚举为 512 字节高速 Custom HID 设备（/dev/hidg0），供 Chrome/Edge WebHID 免驱直连。
#
# 参考文档：Linux Kernel Documentation/usb/gadget_hid.rst
# 硬件注意：BX71 V3 板上 SW2 需拨至开路 (OTG_ID 悬空为从机)，单独由 J6 供电时拔掉 P6 跳帽。
# ==============================================================================
set -eu

GADGET=/sys/kernel/config/usb_gadget/bx71_hid
VID="${BX71_VID:-0x1209}"
PID="${BX71_PID:-0x5751}"
SERIAL="${BX71_SERIAL:-BX71DDS0001}"
UDC="${BX71_UDC:-$(ls /sys/class/udc | head -n 1)}"

if [ -z "$UDC" ]; then
    echo "错误：未在 /sys/class/udc 找到 USB 从机控制器，请确认内核开启 ChipIdea UDC 与设备树 dr_mode=peripheral。" >&2
    exit 1
fi

modprobe libcomposite 2>/dev/null || true
mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config

# 若之前已配置，先干净解绑
if [ -d "$GADGET" ]; then
    echo "" > "$GADGET/UDC" 2>/dev/null || true
    rm -f "$GADGET/configs/c.1/hid.usb0" 2>/dev/null || true
    rmdir "$GADGET/configs/c.1/strings/0x409" 2>/dev/null || true
    rmdir "$GADGET/configs/c.1" 2>/dev/null || true
    rmdir "$GADGET/functions/hid.usb0" 2>/dev/null || true
    rmdir "$GADGET/strings/0x409" 2>/dev/null || true
    rmdir "$GADGET" 2>/dev/null || true
fi

mkdir -p "$GADGET"
cd "$GADGET"

echo "$VID" > idVendor
echo "$PID" > idProduct
echo 0x0200 > bcdUSB       # USB 2.0 High-Speed (支持 512 字节中断端点)
echo 0x0100 > bcdDevice

mkdir -p strings/0x409
echo "$SERIAL"          > strings/0x409/serialnumber
echo "BX71 Audio Lab"   > strings/0x409/manufacturer
echo "BX71 DDS & Sweep HID" > strings/0x409/product

mkdir -p configs/c.1/strings/0x409
echo "512B Custom HID"  > configs/c.1/strings/0x409/configuration
echo 250                > configs/c.1/MaxPower

mkdir -p functions/hid.usb0
echo 0   > functions/hid.usb0/protocol
echo 0   > functions/hid.usb0/subclass
echo 512 > functions/hid.usb0/report_length

# 512 字节无 Report ID Custom HID 报告描述符（Usage Page 0xFF00, Usage 0x01）
# 逐字节含义：
#   06 00 FF  : Usage Page (Vendor Defined 0xFF00)
#   09 01     : Usage (0x01)
#   A1 01     : Collection (Application)
#   15 00     :   Logical Minimum (0)
#   26 FF 00  :   Logical Maximum (255)
#   75 08     :   Report Size (8 bits)
#   96 00 02  :   Report Count (0x0200 = 512 bytes)
#   09 01     :   Usage (0x01)
#   81 02     :   Input (Data, Var, Abs)  -> 板卡发往浏览器
#   96 00 02  :   Report Count (512 bytes)
#   09 01     :   Usage (0x01)
#   91 02     :   Output (Data, Var, Abs) -> 浏览器发往板卡
#   C0        : End Collection
# 注意：Ubuntu /bin/sh 为 dash，内置 printf 仅支持八进制 \NNN（不支持 \xHH）！
printf '\006\000\377\011\001\241\001\025\000\046\377\000\165\010\226\000\002\011\001\201\002\226\000\002\011\001\221\002\300' \
    > functions/hid.usb0/report_desc

ln -s functions/hid.usb0 configs/c.1/
echo "$UDC" > UDC

sleep 0.5
chmod 666 /dev/hidg0 2>/dev/null || true
echo "OK: BX71 512B Custom HID Gadget 已绑定到 $UDC -> /dev/hidg0"
