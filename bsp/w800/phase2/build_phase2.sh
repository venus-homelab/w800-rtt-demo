#!/bin/bash
# Phase2（WiFi / lwIP / SDK 胶水层）独立编译脚本
#
# 这些文件不进 scons 构建（demo 不需要 WiFi），等要接 WiFi 时用本脚本
# 单独编出 .o，再由链接脚本/SConscript 挂进去。
#
# 用法：
#   bash build_phase2.sh
# 可用环境变量覆盖默认路径：
#   RTT_ROOT      默认 <repo>/vendor/rt-thread
#   RTT_EXEC_PATH 默认 ~/homelab/tmp/csky-tools/bin
#   WM_IOT_SDK    默认 ~/homelab/tmp/wm_iot_sdk
set -e

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
BSP=$(cd "$SCRIPT_DIR/.." && pwd)
RTT=${RTT_ROOT:-$BSP/../../vendor/rt-thread}
SDK=${WM_IOT_SDK:-$HOME/homelab/tmp/wm_iot_sdk}
TOOLCHAIN=${RTT_EXEC_PATH:-$HOME/homelab/tmp/csky-tools/bin}
CC=$TOOLCHAIN/csky-elfabiv2-gcc

if [ ! -x "$CC" ]; then
    echo "找不到工具链: $CC（用 RTT_EXEC_PATH 指定 csky-tools/bin）" >&2
    exit 1
fi
if [ ! -d "$SDK/components" ]; then
    echo "找不到 WM IoT SDK: $SDK（用 WM_IOT_SDK 指定）" >&2
    exit 1
fi

cd "$SCRIPT_DIR"

CFLAGS="-c -mcpu=ck804ef -mhard-float -O2 -gdwarf-2"
INCS="-I. \
 -I$SDK/examples/network/mqtt/temp_node/build/config \
 -I$SDK/components/wm_system/include \
 -I$SDK/components/wm_common/include \
 -I$SDK/components/wm_event/include \
 -I$SDK/components/freertos/include \
 -I$SDK/components/freertos/port/w80x/include \
 -I$SDK/components/xt804/include \
 -I$SDK/components/xt804/include/csi_core \
 -I$SDK/components/lwip/src/include \
 -I$SDK/components/lwip/port \
 -I$BSP -I$BSP/libraries \
 -I$RTT/include -I$RTT/components/finsh \
 -I$RTT/components/libc/compilers/newlib"

set -x
$CC $CFLAGS $INCS wm_osal_rtt.c  -o wm_osal_rtt.o
$CC $CFLAGS $INCS sys_arch_rtt.c -o sys_arch_rtt.o
