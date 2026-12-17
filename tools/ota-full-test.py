#!/usr/bin/env python3
# ota-full-test.py —— OTA 端到端测试器（v191 起）
# 与 ota-xmodem-send.py 的关键差别：**单线程全程持有串口连续读取**。
# 原版发完即退出关端口——设备 UART TX FIFO 只有 32B，端口一关输出全丢，
# "selfcopy 后到底发生了什么"永远观测不到（v190/v191 两次误诊的根源）。
# 用法: python3 tools/ota-full-test.py <img> [port]
import os, serial, sys, time

def crc16_xmodem(data):
    c = 0
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) if (c & 0x8000) else (c << 1)
            c &= 0xFFFF
    return c

def main():
    img_path = sys.argv[1]
    port = sys.argv[2] if len(sys.argv) > 2 else os.environ.get('PORT', '/dev/ttyUSB0')
    d = open(img_path, 'rb').read()
    size = len(d)
    s = serial.Serial(port, 115200, timeout=0.05, write_timeout=2)
    s.reset_input_buffer()
    log = bytearray()
    time.sleep(0.5)
    for _ in range(4):
        s.write(b'\r\n'); s.flush(); time.sleep(0.2)
        if s.in_waiting: log.extend(s.read(s.in_waiting))
    time.sleep(0.3)
    s.write(f'upd:{size}\r\n'.encode())
    t0 = time.time()
    while time.time() - t0 < 60:
        if s.in_waiting: log.extend(s.read(s.in_waiting))
        if b'READY' in bytes(log): break
        time.sleep(0.05)
    print('[tx] READY seen, sending %d B' % size)
    seq, off = 1, 0
    while off < size:
        chunk = d[off:off + 1024]
        chunk = chunk + b'\xff' * (1024 - len(chunk))
        s.write(bytes([0x02, seq & 0xFF, (0xFF - seq) & 0xFF]) +
                chunk + crc16_xmodem(chunk).to_bytes(2, 'big'))
        s.flush()
        t1, ack = time.time(), None
        while time.time() - t1 < 15:
            if s.in_waiting:
                b = s.read(1)
                log.extend(b)
                if b == b'\x06': ack = True; break
                if b == b'\x15': ack = False; break
            else:
                time.sleep(0.002)
        if ack is None:
            print('[FAIL] block %d no ACK/NAK' % seq); break
        off += 1024; seq += 1
    print('[tx] transfer done, 单线程读 100s（观自搬+复位）...')
    t_end = time.time() + 100
    while time.time() < t_end:
        if s.in_waiting:
            log.extend(s.read(s.in_waiting))
        else:
            time.sleep(0.05)
    s.close()
    open('/tmp/ota-full.bin', 'wb').write(bytes(log))   # v195: 全量留档
    o = bytes(log).replace(b'\x00', b'').decode('latin1')
    i = o.find('stop tick')
    print('=== "stop tick" 后的全部输出 ===')
    print(o[i:i + 900] if i >= 0 else o[-400:])
    if 'ver=rtt-full' in o:
        j = o.find('ver=rtt-full')
        print('=== 新固件版本 ===')
        print(o[j:j + 40].splitlines()[0])

main()
