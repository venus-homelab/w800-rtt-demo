#!/usr/bin/env python3
"""
W800 全片 fls 烧录（ESC 弹幕自适应同步版）：复用 WM_IoT_SDK flash.py 的传输实现，
只把 ESC 同步换成高密度发送（BootROM 检测窗口窄，flash.py 的 1 秒间隔太疏）。
用法：先按住 RESET，启动本脚本后松开 RESET。
"""
import os, sys, time

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
SDK = os.environ.get('WM_IOT_SDK', os.path.expanduser('~/homelab/tmp/wm_iot_sdk'))
sys.path.insert(0, os.path.join(SDK, 'tools', 'wm'))
import flash as F
from xmodem import XMODEM1k

PORT = os.environ.get('PORT', '/dev/ttyUSB0')
# 默认打本仓库 bsp/w800/rtthread.fls（tools/pack-fls.sh 的产物）
IMAGE = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    SCRIPT_DIR, '..', 'bsp', 'w800', 'rtthread.fls')
SYNC_WINDOW = 600          # 2026-12-11: 拉长到10分钟，配合通知滞后
ESC_BURST = b'\x1b' * 8   # 每轮发 8 个 ESC

print(f"[1] 打开串口 {PORT} @115200 ...", flush=True)
dl = F.xdownload(port=PORT)
print("    串口已打开", flush=True)
# 2026-12-10 深夜 v3：恢复 12-07 语义——弹幕从 t=0 常驻。
# 机制（反汇编实锤）：bootloader ESC 窗口数到 3 个 ESC 即进 ROM 命令模式（C 态）。
# 弹幕常驻 => 任何一次复位都被当场逮进 C 态 => 免按键/免时机。
# 下午的 sleep-10 拆掉了这层常驻逮捕 = "经常未进入C模式"的根因。
print("[1.5] ESC 弹幕常驻开火（大哥：不用按！若 app 在跑，长按3秒松手一次即可）...", flush=True)
time.sleep(0.2)

print(f"[2] 高密度 ESC 同步（窗口 {SYNC_WINDOW}s，弹幕常驻逮捕每次复位）...", flush=True)
synced = False
cnt = 0
win = b''          # 滑动窗口(最近 16 字节)
t0 = time.time()
last_drain = t0
# 【正式修复 2026-12-12】此前三版热修复的病根：单线程 putc/getc 交错 +
# default_timeout=1ms 常超时 + 弹幕不停时 ROM 的 ESC 回显混进 C 流把
# "elif c is not None: cnt=0" 频频清零 → 5 连 C 永不可达。
# 正法=官方 flash.py sync_device 的自适应模式：**读超时才发弹幕**——
# C 态数据流一来 read 立刻有货、自动停发弹幕，回显无从插队；空闲（app 态/
# 未复位）才弹幕。另每 2s 排空 RX（app 回显 ~25KB/s 会灌爆 CH340 缓冲
# 导致 TX 流控饿死弹幕）。
while time.time() - t0 < SYNC_WINDOW:
    try:
        c = dl.getc(1)
        if c is None:
            dl.putc(ESC_BURST)
            if time.time() - last_drain > 2.0:
                last_drain = time.time()
                while dl.getc(1) is not None:
                    pass
        else:
            # 滑动窗口判定：最近 16 字节里 ≥8 个 C 即啮合——
            # 连击计数(5 连续)怕偶发插队(ROM 回显/app 噪声一次清零)，
            # 窗口计数对稀疏噪声免疫，同时仍要求真实的 C 流(占半)。
            win += c
            if len(win) > 16:
                win = win[-16:]
            cnt = win.count(b'C')
            if cnt >= 8 and len(win) >= 8:
                print(f"    C 流确认: 最近 {len(win)} 字节含 {cnt} 个 C", flush=True)
                synced = True
                break
            if cnt % 20 == 0 and cnt > 0:
                print(f"    收到 {cnt} 个 'C'(窗口) ...", flush=True)
    except Exception as e:
        # 2026-12-10：CH340 假连接（SerialException）——关端口重开继续，不弃局
        print(f"    [serial 异常 {e.__class__.__name__}] 重开端口续sync...", flush=True)
        try: dl.close()
        except Exception: pass
        time.sleep(2)
        try:
            dl = F.xdownload(port=PORT)
        except Exception:
            time.sleep(3)
            continue
        t0 = time.time()
        continue
print(f"    循环结束 synced={synced} cnt={cnt} 耗时 {time.time()-t0:.1f}s", flush=True)

if not synced:
    print("!!! 同步失败：未进入 BootROM 下载模式", flush=True)
    dl.close()
    sys.exit(2)

if '--erase' in sys.argv:
    print("[2.5] 全片擦除（⚠️ opt-in：会毁掉 0x0-0x2000 BootROM 参数/RF 校准区——2026-12-09 深夜实锤，默认绝不执行）...", flush=True)
    F.erase_flash(dl)
else:
    print("[2.5] 跳过擦除（默认；v25/fls 同结构重烧不需擦；需要时加 --erase）", flush=True)

print("[3] serial sync success，切换 1Mbaud（2026-12-09 大哥实证：1M 才正常，2M 不稳）...", flush=True)
# 2026-12-10：先延时+清残留（极速同步时 ESC 残字节会污染切速命令→设备不切→全 0x00）
time.sleep(0.2)
try:
    while dl.getc(1) is not None:
        pass
except Exception:
    pass
# 自定义波特率流程：115200 下发切换命令 → 设备切 1M → PC 跟切 1M
dl.set_port_baudrate(115200)
dl.putc(F.baudrate_list[1][1])   # 1M 切换命令
time.sleep(0.05)
dl.set_port_baudrate(1000000)
time.sleep(0.3)                  # 2026-12-10：settle 300ms——慢同步后设备 RX 需要稳定期
# 清掉 115200 残留字节/半截 C，防 xmodem 首块握手错位
try:
    while dl.getc(1) is not None:
        pass
except Exception:
    pass
time.sleep(0.05)

print(f"[4] xmodem-1k 传输 {IMAGE.rsplit('/',1)[-1]} ...", flush=True)
dl.set_image(IMAGE)
dl.set_timeout(3)   # 设备边收边写 flash，块 ACK 有延迟，1s 太紧（今日实证）
with open(IMAGE, 'rb+') as stream:
    modem = XMODEM1k(dl.getc, dl.putc_bar)
    ok = modem.send(stream)

if ok:
    print("[5] 传输完成，发送重启命令...", flush=True)
    dl.set_timeout(F.default_timeout)
    dl.putc(F.reboot_cmd)
    print("=== flash device complete ===", flush=True)
    dl.close()
    sys.exit(0)
else:
    print("!!! xmodem 传输失败", flush=True)
    dl.close()
    sys.exit(3)
