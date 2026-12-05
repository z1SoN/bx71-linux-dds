#!/usr/bin/env bash
# =============================================================================
# build_firstparty_ubuntu_sd.sh
#
# 在 GitHub Actions Ubuntu 22.04 或原生 Linux 主机上，100% 使用第一方上游开源源码
# 构建 BX71-7020 V3 可直接烧录的 SD 卡镜像 (bx71_ubuntu.img)：
#   1. AMD/Xilinx 官方 linux-xlnx  (内核，内置 f_hid 512B / USB 全家桶 / YT8531 / UIO / CMA / FPGA Manager)
#   2. AMD/Xilinx 官方 u-boot-xlnx（用 linux/boot/ps7_init 中的初始化源码编译 SPL BOOT.BIN + u-boot.img）
#      -> bx71_linux.bit 独立放在 FAT32 分区，PL 地址或中断变化时同步更新设备树。
#   3. Canonical 官方 ubuntu-base-22.04.5-base-armhf.tar.gz (第一方 Ubuntu ARMv7 根文件系统)
#   4. 开源标准 u-dma-buf 内核模块 (提供 /dev/udmabuf0 连续物理内存给 FPGA AXI DMA)
#   5. 自动交叉编译并预装 bx71_linux.bit / .bit.bin + libbx71_hw.so + bx71_daemon + 开机自启 WebHID 服务
# =============================================================================
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
WORK_DIR="${WORK_DIR:-$REPO_ROOT/build/sd_image}"
PL_RELEASE_DIR="${PL_RELEASE_DIR:-$REPO_ROOT/dist/bx71-7020-linux}"
XLNX_TAG="${XLNX_TAG:-xilinx-v2024.2}"
UBUNTU_TAR_URL="${UBUNTU_TAR_URL:-https://cdimage.ubuntu.com/ubuntu-base/releases/22.04/release/ubuntu-base-22.04.5-base-armhf.tar.gz}"
IMG_PATH="$WORK_DIR/bx71_ubuntu.img"
JOBS="${JOBS:-$(nproc)}"

export ARCH=arm
export CROSS_COMPILE=arm-linux-gnueabihf-

# 设备树与两个 FPGA 文件应来自同一版 PL 交付包。
for pl_file in bx71-linux-pl.dtsi bx71_linux.bit bx71_linux.bit.bin; do
    if [ ! -s "$PL_RELEASE_DIR/$pl_file" ]; then
        echo "缺少 PL 交付文件: $PL_RELEASE_DIR/$pl_file" >&2
        exit 1
    fi
done

echo "=== [0/7] 检查 Linux 构建依赖 ==="
for cmd in git make arm-linux-gnueabihf-gcc mkimage dtc parted mkfs.vfat mkfs.ext4 curl qemu-arm-static cmake; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "缺少依赖: $cmd"
        exit 1
    fi
done

mkdir -p "$WORK_DIR/src" "$WORK_DIR/out"

echo "=== [1/7] 获取并编译 AMD/Xilinx 官方 linux-xlnx ($XLNX_TAG) + BX71 设备树 ==="
if [ ! -d "$WORK_DIR/src/linux-xlnx" ]; then
    git clone --depth 1 --branch "$XLNX_TAG" https://github.com/Xilinx/linux-xlnx.git "$WORK_DIR/src/linux-xlnx"
fi
KDIR="$WORK_DIR/src/linux-xlnx"
make -C "$KDIR" xilinx_zynq_defconfig

# 开启 BX71 DDS 1MHz 回环 + 512B WebHID + USB 全家桶 + YT8531 网卡 + UIO + CMA + FPGA Manager
"$KDIR/scripts/config" --file "$KDIR/.config" \
    --enable CONFIG_CONFIGFS_FS \
    --enable CONFIG_USB \
    --enable CONFIG_USB_SUPPORT \
    --enable CONFIG_USB_EHCI_HCD \
    --enable CONFIG_USB_PHY \
    --enable CONFIG_NOP_USB_XCEIV \
    --enable CONFIG_USB_ULPI \
    --enable CONFIG_USB_ULPI_BUS \
    --enable CONFIG_USB_GADGET \
    --enable CONFIG_USB_LIBCOMPOSITE \
    --enable CONFIG_USB_CHIPIDEA \
    --enable CONFIG_USB_CHIPIDEA_UDC \
    --enable CONFIG_USB_CHIPIDEA_HOST \
    --enable CONFIG_USB_CONFIGFS \
    --enable CONFIG_USB_CONFIGFS_F_HID \
    --enable CONFIG_USB_CONFIGFS_ACM \
    --enable CONFIG_USB_CONFIGFS_ECM \
    --enable CONFIG_USB_CONFIGFS_RNDIS \
    --enable CONFIG_USB_CONFIGFS_MASS_STORAGE \
    --enable CONFIG_USB_HID \
    --enable CONFIG_USB_ACM \
    --enable CONFIG_USB_STORAGE \
    --enable CONFIG_USB_USBNET \
    --enable CONFIG_USB_NET_CDCETHER \
    --enable CONFIG_USB_RTL8152 \
    --enable CONFIG_MOTORCOMM_PHY \
    --enable CONFIG_XILINX_GMII2RGMII \
    --enable CONFIG_UIO \
    --enable CONFIG_UIO_PDRV_GENIRQ \
    --enable CONFIG_DMA_CMA \
    --enable CONFIG_CMA \
    --enable CONFIG_FPGA \
    --enable CONFIG_FPGA_MGR_ZYNQ_FPGA \
    --enable CONFIG_DRM_XILINX \
    --enable CONFIG_XILINX_DMA
make -C "$KDIR" olddefconfig
make -C "$KDIR" -j"$JOBS" zImage modules

# 当前 linux-xlnx 源码将 Zynq 设备树放在 xilinx 子目录。
DTS_DIR="$KDIR/arch/arm/boot/dts/xilinx"
DTB_TARGET="xilinx/bx71-7020.dtb"
cp "$REPO_ROOT/linux/dts/bx71-7020.dts" "$DTS_DIR/"
cp "$PL_RELEASE_DIR/bx71-linux-pl.dtsi" "$DTS_DIR/"
make -C "$KDIR" "$DTB_TARGET"
cp "$KDIR/arch/arm/boot/zImage" "$WORK_DIR/out/zImage"
cp "$KDIR/arch/arm/boot/dts/$DTB_TARGET" "$WORK_DIR/out/devicetree.dtb"

echo "=== [2/7] 编译 AMD/Xilinx 官方 u-boot-xlnx SPL (BOOT.BIN + u-boot.img) ==="
if [ ! -d "$WORK_DIR/src/u-boot-xlnx" ]; then
    git clone --depth 1 --branch "$XLNX_TAG" https://github.com/Xilinx/u-boot-xlnx.git "$WORK_DIR/src/u-boot-xlnx"
fi
UBDIR="$WORK_DIR/src/u-boot-xlnx"
mkdir -p "$UBDIR/board/xilinx/zynq/custom_hw_platform"
cp "$REPO_ROOT/linux/boot/ps7_init/ps7_init_gpl.c" "$UBDIR/board/xilinx/zynq/custom_hw_platform/"
cp "$REPO_ROOT/linux/boot/ps7_init/ps7_init_gpl.h" "$UBDIR/board/xilinx/zynq/custom_hw_platform/"
make -C "$UBDIR" xilinx_zynq_virt_defconfig
make -C "$UBDIR" -j"$JOBS" EXT_DTB="$WORK_DIR/out/devicetree.dtb"
cp "$UBDIR/spl/boot.bin" "$WORK_DIR/out/BOOT.BIN"
[ -f "$UBDIR/u-boot.img" ] && cp "$UBDIR/u-boot.img" "$WORK_DIR/out/u-boot.img"
[ -f "$UBDIR/u-boot.itb" ] && cp "$UBDIR/u-boot.itb" "$WORK_DIR/out/u-boot.itb"
ls -lh "$WORK_DIR/out/BOOT.BIN" "$WORK_DIR/out"/u-boot.*

echo "=== [3/7] 编译 u-dma-buf 内核模块 (/dev/udmabuf0) ==="
if [ ! -d "$WORK_DIR/src/u-dma-buf" ]; then
    git clone --depth 1 https://github.com/ikwzm/udmabuf.git "$WORK_DIR/src/u-dma-buf"
fi
make -C "$KDIR" M="$WORK_DIR/src/u-dma-buf" modules

echo "=== [4/7] 交叉编译 BX71 Linux 软件栈 (libbx71_hw.so + bx71_daemon) ==="
cmake -S "$REPO_ROOT/linux" -B "$WORK_DIR/build_arm" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_SYSTEM_PROCESSOR=arm \
    -DCMAKE_C_COMPILER=arm-linux-gnueabihf-gcc \
    -DCMAKE_CXX_COMPILER=arm-linux-gnueabihf-g++
cmake --build "$WORK_DIR/build_arm" -j"$JOBS"

echo "=== [5/7] 生成 U-Boot 启动脚本 boot.scr (自动加载 bx71_linux.bit + zImage + devicetree.dtb) ==="
cat > "$WORK_DIR/out/boot.cmd" << 'EOF'
setenv bootargs "console=ttyPS0,115200 root=/dev/mmcblk0p2 rw rootwait earlycon uio_pdrv_genirq.of_id=generic-uio mem=480M cma=64M"
if fatload mmc 0 0x01000000 bx71_linux.bit; then
    fpga loadb 0 0x01000000 ${filesize}
fi
fatload mmc 0 0x03000000 zImage
fatload mmc 0 0x02A00000 devicetree.dtb
bootz 0x03000000 - 0x02A00000
EOF
mkimage -c none -A arm -T script -d "$WORK_DIR/out/boot.cmd" "$WORK_DIR/out/boot.scr"

echo "=== [6/7] 获取 Canonical 官方 ubuntu-base-armhf 并装配 2 GiB SD 卡镜像 ==="
UBUNTU_TAR="$WORK_DIR/src/ubuntu-base-22.04-armhf.tar.gz"
if [ ! -f "$UBUNTU_TAR" ]; then
    curl -fL "$UBUNTU_TAR_URL" -o "$UBUNTU_TAR"
fi

truncate -s 2048M "$IMG_PATH"
parted -s "$IMG_PATH" mklabel msdos
parted -s "$IMG_PATH" mkpart primary fat32 4MiB 132MiB
parted -s "$IMG_PATH" set 1 boot on
parted -s "$IMG_PATH" mkpart primary ext4 132MiB 100%

LOOPDEV="$(losetup --find --show --partscan "$IMG_PATH")"
cleanup() {
    sync
    for mp in "$WORK_DIR/mnt/root/sys" "$WORK_DIR/mnt/root/proc" "$WORK_DIR/mnt/root/dev" \
              "$WORK_DIR/mnt/root" "$WORK_DIR/mnt/boot"; do
        if mountpoint -q "$mp" 2>/dev/null; then
            umount "$mp" || umount -l "$mp" || true
        fi
    done
    if [ -n "${LOOPDEV:-}" ]; then
        losetup -d "$LOOPDEV" 2>/dev/null || true
        LOOPDEV=""
    fi
}
trap cleanup EXIT

mkfs.vfat -F 32 -n BX71_BOOT "${LOOPDEV}p1"
mkfs.ext4 -F -L BX71_UBUNTU "${LOOPDEV}p2"

mkdir -p "$WORK_DIR/mnt/boot" "$WORK_DIR/mnt/root"
mount "${LOOPDEV}p1" "$WORK_DIR/mnt/boot"
mount "${LOOPDEV}p2" "$WORK_DIR/mnt/root"

# 写入 FAT32 启动分区（SPL BOOT.BIN + u-boot.img/itb + bx71_linux.bit + zImage + devicetree.dtb + boot.scr）
cp "$WORK_DIR/out/BOOT.BIN" \
   "$PL_RELEASE_DIR/bx71_linux.bit" \
   "$WORK_DIR/out/zImage" "$WORK_DIR/out/devicetree.dtb" "$WORK_DIR/out/boot.scr" \
   "$WORK_DIR/mnt/boot/"
[ -f "$WORK_DIR/out/u-boot.img" ] && cp "$WORK_DIR/out/u-boot.img" "$WORK_DIR/mnt/boot/"
[ -f "$WORK_DIR/out/u-boot.itb" ] && cp "$WORK_DIR/out/u-boot.itb" "$WORK_DIR/mnt/boot/"

# 展开 Canonical 官方 Ubuntu Base 根文件系统
tar -xpf "$UBUNTU_TAR" -C "$WORK_DIR/mnt/root"
make -C "$KDIR" INSTALL_MOD_PATH="$WORK_DIR/mnt/root" modules_install
make -C "$KDIR" M="$WORK_DIR/src/u-dma-buf" INSTALL_MOD_PATH="$WORK_DIR/mnt/root" modules_install

# 预装 BX71 比特流、daemon 与自启脚本
mkdir -p "$WORK_DIR/mnt/root/lib/firmware" "$WORK_DIR/mnt/root/opt/bx71/bin" "$WORK_DIR/mnt/root/opt/bx71/lib" "$WORK_DIR/mnt/root/opt/bx71/scripts"
cp "$PL_RELEASE_DIR/bx71_linux.bit.bin" "$WORK_DIR/mnt/root/lib/firmware/"
cp "$WORK_DIR/build_arm/bx71_daemon" "$WORK_DIR/mnt/root/opt/bx71/bin/"
cp "$WORK_DIR/build_arm/libbx71_hw.so" "$WORK_DIR/mnt/root/opt/bx71/lib/"
cp "$REPO_ROOT/linux/scripts/setup_usb_hid.sh" "$REPO_ROOT/linux/scripts/setup_board.sh" "$WORK_DIR/mnt/root/opt/bx71/scripts/"
chmod +x "$WORK_DIR/mnt/root/opt/bx71/scripts/"*.sh

# 基础系统配置（串口登录 ttyPS0、root 密码 bx71、fstab、systemd 服务）
echo "bx71-7020" > "$WORK_DIR/mnt/root/etc/hostname"
cat > "$WORK_DIR/mnt/root/etc/fstab" << 'EOF'
/dev/mmcblk0p2  /      ext4  defaults,noatime  0 1
/dev/mmcblk0p1  /boot  vfat  defaults          0 2
EOF
cp /usr/bin/qemu-arm-static "$WORK_DIR/mnt/root/usr/bin/"
mount --bind /dev "$WORK_DIR/mnt/root/dev"
mount -t proc proc "$WORK_DIR/mnt/root/proc"
mount -t sysfs sysfs "$WORK_DIR/mnt/root/sys"
update-binfmts --enable qemu-arm 2>/dev/null || true
chroot "$WORK_DIR/mnt/root" /bin/bash -c '
    export DEBIAN_FRONTEND=noninteractive
    echo "nameserver 8.8.8.8" > /etc/resolv.conf
    apt-get update
    apt-get install -y --no-install-recommends systemd systemd-sysv udev kmod iproute2 nano sudo net-tools
    echo "root:bx71" | chpasswd
    systemctl enable serial-getty@ttyPS0.service || true
    depmod -a $(ls /lib/modules | head -n1)
'
umount "$WORK_DIR/mnt/root/sys" "$WORK_DIR/mnt/root/proc" "$WORK_DIR/mnt/root/dev"
rm -f "$WORK_DIR/mnt/root/usr/bin/qemu-arm-static"

cat > "$WORK_DIR/mnt/root/etc/systemd/system/bx71-webhid.service" << 'EOF'
[Unit]
Description=BX71-7020 DDS 1MHz Loopback & 512B WebHID Service
After=local-fs.target

[Service]
Type=simple
ExecStart=/opt/bx71/scripts/setup_board.sh --hidg /dev/hidg0
Restart=on-failure
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF
ln -sf /etc/systemd/system/bx71-webhid.service "$WORK_DIR/mnt/root/etc/systemd/system/multi-user.target.wants/bx71-webhid.service"

# 显式刷盘卸载所有挂载点与 loop 设备，确保镜像文件系统处于完全干净状态
cleanup
if mountpoint -q "$WORK_DIR/mnt/boot" 2>/dev/null || mountpoint -q "$WORK_DIR/mnt/root" 2>/dev/null; then
    echo "[ERROR] 镜像分区未能干净卸载！"
    exit 1
fi
rmdir "$WORK_DIR/mnt/boot" "$WORK_DIR/mnt/root" "$WORK_DIR/mnt" 2>/dev/null || true

echo "=== [7/7] 完成！100% 第一方完整可刷卡镜像已生成并干净卸载：$IMG_PATH ==="
