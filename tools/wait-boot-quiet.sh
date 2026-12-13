#!/bin/bash
# wait-boot-quiet.sh —— RESET 后静默等待（默认 30s 不开串口），再读 banner
# 用法: [WAIT=30] bash tools/wait-boot-quiet.sh
# 串口用 PORT 环境变量覆盖（默认 /dev/ttyUSB0）
sleep ${WAIT:-30}
timeout 60 python3 -c "
import os, serial, time
s = serial.Serial(os.environ.get('PORT', '/dev/ttyUSB0'), 115200, timeout=1)
buf=b''; t0=time.time()
while time.time()-t0 < 55:
    if s.in_waiting: buf += s.read(4096)
    else: time.sleep(0.3)
s.close()
txt = buf.decode('utf-8','replace')
print(txt[-800:] if txt else 'STILL SILENT (可能挂起/需 RESET)')
"
