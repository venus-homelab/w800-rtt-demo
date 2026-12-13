#!/usr/bin/env python3
# ota-xmodem-send.py —— W800 OTA 分块直写内联 xmodem-1k 发送器
# 2026-12-11 固化（raw-ota.py READY timing bug 的替代；昨晚实战验证）
# 用法: python3 tools/ota-xmodem-send.py <img> <img全长=64+len(payload)> [/dev/ttyUSB0]
# （第二参数 = bin2img 产物字节数，含 64B 头！2026-12-11 事故实锤）
# 设备侧需先在跑 upd 命令固件（applications/main.c 的 upd:<size>）。
import os, serial, sys, time

SDK = os.environ.get('WM_IOT_SDK', os.path.expanduser('~/homelab/tmp/wm_iot_sdk'))
if SDK not in sys.path:
    sys.path.insert(0, os.path.join(SDK, 'tools', 'wm'))

def crc16_xmodem(data):
    c = 0
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) if (c & 0x8000) else (c << 1)
            c &= 0xFFFF
    return c

def main():
    img_path, size = sys.argv[1], int(sys.argv[2])
    port = sys.argv[3] if len(sys.argv) > 3 else os.environ.get('PORT', '/dev/ttyUSB0')
    d = open(img_path, 'rb').read()
    # 2026-12-11 实锤：size = img 全长（含 64B 头），xmodem 发整个 img。
    # 设备侧自搬读 src[0..64) 当头写 app 区——只发 payload = 假头 → BootROM 拒载 → 全 C。
    payload = d
    assert len(payload) == size, f'img {len(payload)} != {size}'
    nblocks = (size + 1023) // 1024
    print(f'[tx] img={img_path} size={size} blocks={nblocks} port={port}')
    s = serial.Serial(port, 115200, timeout=0.05)
    # G-27：清行预热——boot 期噪声字节会污染 cmd_line（'? <垃圾>upd:...' 拒收
    # 三连实证）。发数个回车冲掉残行 + 停顿让设备消费 + 清 RX 再发正式命令。
    for _ in range(4):
        s.write(b'\r\n'); s.flush(); time.sleep(0.15)
    s.reset_input_buffer()
    s.write(f'upd:{size}\r\n'.encode())
    t0 = time.time(); buf = b''
    while time.time() - t0 < 60:
        buf += s.read(4096)
        if b'READY' in buf:
            print(f'[tx] READY after {time.time()-t0:.1f}s')
            break
    else:
        print(f'[tx][FAIL] 60s no READY, tail={buf[-200:]!r}'); sys.exit(1)
    seq, off, retry = 1, 0, 0
    while off < size:
        chunk = payload[off:off+1024]
        chunk = chunk + b'\xff' * (1024 - len(chunk))
        blk = bytes([0x02, seq & 0xFF, (0xFF - seq) & 0xFF]) + chunk + crc16_xmodem(chunk).to_bytes(2, 'big')
        s.write(blk)
        t1 = time.time(); ack = None
        while time.time() - t1 < 15:
            c = s.read(1)
            if c == b'\x06': ack = True; break
            if c == b'\x15': ack = False; break
        if ack is None:
            retry += 1
            if retry > 8:
                print(f'[tx][FAIL] blk{seq} no ACK'); sys.exit(2)
            continue
        if not ack:
            retry += 1
            if retry > 8:
                print(f'[tx][FAIL] blk{seq} NAK loop'); sys.exit(2)
            continue
        retry = 0
        off += 1024; seq += 1
        if seq % 100 == 0:
            print(f'[tx] blk {seq}/{nblocks} {100*seq//nblocks}%')
        # 收尾判定：设备打完收尾打印后停 tick 静默
        if seq % 20 == 0:
            d2 = s.read(4096)
            if d2 and b'byte' in d2:
                print(f'[tx] device: {d2[-80:]!r}')
    t2 = time.time()
    while time.time() - t2 < 25:
        d2 = s.read(4096)
        if d2 and (b'byte' in d2 or b'self' in d2 or b'halt' in d2):
            print(f'[tx] done: {d2[-100:]!r}'); break
    print('[tx] transfer complete — 等设备自搬+复位（60s 后 ver 应为 phase2-F）')

if __name__ == '__main__':
    main()
