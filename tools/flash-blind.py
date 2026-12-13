#!/usr/bin/env python3
"""
flash-blind.py — 无 C 检测盲烧版（2026-12-12 大哥指示重写）
# 用法: python3 tools/flash-blind.py <fls> [--erase]
# 配合规程: 大哥长按 RESET 保持 → 起本脚本 → 大哥松手 → 脚本固定流程直烧
#
# 与 flash-full.py 的区别: 【完全去掉 C 模式检测】
#   旧版: sync 循环读 'C' 连击计数——default_timeout=1ms 常超时 +
#         ROM 的 ESC 回显混进 C 流把计数频频清零 → 永远 synced=False。
#   本版: 不检测任何东西, 全部固定时序:
#     1) 固定 3s ESC 弹幕(5ms 密度)——覆盖松手后的 bootrom 窗口
#     2) 固定 0.5s 稳定 + 排空 RX(不判定)
#     3) --erase: 发擦除命令 + 固定 40s 等待(2MB 全擦实测 20-40s)
#     4) xmodem-1k 传输(协议自身握手, 非检测; 115200 约 60-90s)
#     5) reboot 命令
#   失败形态: xmodem 传不完会自己返回 False → 重跑本脚本即可
#   (OTA 通道也活着时可先用 tools/ota-xmodem-send.py 试 OTA)
"""
import os, sys, time

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
SDK = os.environ.get('WM_IOT_SDK', os.path.expanduser('~/homelab/tmp/wm_iot_sdk'))
sys.path.insert(0, os.path.join(SDK, 'tools', 'wm'))
import flash as F
from xmodem import XMODEM1k

PORT      = os.environ.get('PORT', '/dev/ttyUSB0')
IMAGE     = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    SCRIPT_DIR, '..', 'bsp', 'w800', 'rtthread.fls')
ERASE     = '--erase' in sys.argv
BARRAGE_S = 45.0     # ESC 弹幕时长——覆盖"人工按 RESET"的响应延迟: 大哥按满 3 秒多
# 自动松手, 但从他按下到 agent 脚本起弹幕有 5-30s 人事延迟(此前 3s/10s 弹幕
# 都在松手前就打完了→miss bootrom 窗口→设备直接 boot app→xmodem 收到 app
# 回显 r0x.. 报 expected NAK/CRC/EOT/CAN 实锤)。45s 内任意时刻松手都被覆盖。
SETTLE_S  = 0.5      # 弹幕后 ROM 稳定等待
ERASE_S   = 40.0     # 全片擦固定等待(实测 20-40s, 留余量)

print(f"[blind] 打开串口 {PORT} @115200 ...", flush=True)
dl = F.xdownload(port=PORT)
dl.set_timeout(0.001)

print(f"[blind] 1/5 ESC 弹幕 {BARRAGE_S}s（5ms 密度，覆盖 RESET 松手窗口）...", flush=True)
t0 = time.time()
while time.time() - t0 < BARRAGE_S:
    dl.putc(b'\x1b' * 8)
    time.sleep(0.005)

print(f"[blind] 2/5 稳定 {SETTLE_S}s + 排空 RX（不判定）...", flush=True)
time.sleep(SETTLE_S)
try:
    while dl.getc(1) is not None:
        pass
except Exception:
    pass

if ERASE:
    print(f"[blind] 3/5 全片擦除命令 + 固定等 {ERASE_S:.0f}s ...", flush=True)
    dl.putc(F.erase_cmd)
    time.sleep(ERASE_S)
else:
    print("[blind] 3/5 跳过擦除（未给 --erase）...", flush=True)

print("[blind] 4/5 xmodem-1k 传输（协议自带握手，115200）...", flush=True)
stream = open(IMAGE, 'rb')
dl.set_timeout(1)
dl.set_image(IMAGE)
modem = XMODEM1k(dl.getc, dl.putc_bar)
ok = modem.send(stream)
stream.close()
print("[blind] 4/5 传输" + ("成功" if ok else "【失败】——直接重跑本脚本即可"), flush=True)
if not ok:
    dl.close()
    sys.exit(1)

print("[blind] 5/5 reboot 命令 ...", flush=True)
dl.putc(F.reboot_cmd)
time.sleep(0.3)
dl.close()
print("=== flash device complete ===", flush=True)