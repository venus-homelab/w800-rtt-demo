#!/bin/bash
# pack-fls.sh —— rtthread.bin → rtthread.img → rtthread.fls 一键打包
#
# 用法: bash tools/pack-fls.sh [ver-string]
#   ver-string 默认取 git 短哈希 + 分支名（写进 img 头，设备侧 ver 命令可见）
#
# 三段式 fls（BootROM 烧录用）= bootloader.img + <app>.img + partition_table.img，
# app 链接在 0x0800f400（bootloader 只认 app 区），参数复刻当年 build-f-plan.sh。
# bootloader/分区表来自 SDK 示例工程构建产物（不进 git）。
set -e

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
BSP=$(cd "$SCRIPT_DIR/../bsp/w800" && pwd)
SDK=${WM_IOT_SDK:-$HOME/homelab/tmp/wm_iot_sdk}
EX=${WM_SDK_EXAMPLE:-$SDK/examples/network/mqtt/temp_node/build}

#VER="${1:-$(git -C "$SCRIPT_DIR/.." rev-parse --short HEAD 2>/dev/null || echo dev)-$(git -C "$SCRIPT_DIR/.." branch --show-current 2>/dev/null || echo x)}"
VER=$(cat VERSION)

BOOT="$EX/bootloader/bootloader.img"
PTAB="$EX/partition_table/partition_table.img"

[ -f "$BOOT" ] || { echo "[FATAL] bootloader.img 不存在: $BOOT"; exit 2; }
[ -f "$PTAB" ] || { echo "[FATAL] partition_table.img 不存在: $PTAB"; exit 2; }
[ -f "$BSP/rtthread.bin" ] || { echo "[FATAL] rtthread.bin 不存在，先 cd bsp/w800 && scons -j4"; exit 2; }

echo "[pack] ver=$VER"
python3 "$SDK/tools/wm/bin2img.py" \
    --input-binary "$BSP/rtthread.bin" \
    --output-name "$BSP/rtthread.img" \
    --compress-type 0 --image-type 1 \
    --image-header 0x800F000 --run-address 0x800f400 \
    --update-address 0x8131000 --next-image-header 0 --upd-no 0 \
    --version-string "$VER" --bootloader-config-flags 0x3 > /dev/null

python3 "$SCRIPT_DIR/ota-img-check.py" "$BSP/rtthread.img" | tail -2

cat "$BOOT" "$BSP/rtthread.img" "$PTAB" > "$BSP/rtthread.fls"
ls -la "$BSP/rtthread.img" "$BSP/rtthread.fls"
echo "[pack] OK → $BSP/rtthread.fls"
echo "[pack] 烧录用: python3 tools/flash-full.py $BSP/rtthread.fls "
echo "[pack] OTA用: python3 tools/ota-full-test.py bsp/w800/rtthread.img "
