# tools/ —— W800 固件打包 / 烧录 / OTA / 巡检

全部脚本路径都用环境变量可覆盖，默认指向 homelab 本机布局：

| 变量 | 默认 | 用途 |
| ---- | ---- | ---- |
| `WM_IOT_SDK` | `~/homelab/tmp/wm_iot_sdk` | SDK（flash.py 传输实现、bin2img、bootloader/分区表镜像源） |
| `WM_SDK_EXAMPLE` | `<sdk>/examples/network/mqtt/temp_node/build` | 示例工程构建产物（bootloader.img / partition_table.img） |
| `PORT` | `/dev/ttyUSB0` | CH340 串口 |
| `WAIT` | `30` | wait-boot-quiet 的静默秒数 |

## 脚本一览

| 脚本 | 用途 | 关键点 |
| ---- | ---- | ---- |
| `pack-fls.sh [ver]` | `rtthread.bin → rtthread.img → rtthread.fls`，内置镜像头预检 | app 区 0x0800f400；产物即烧录输入 |
| `flash-full.py <fls>` | 全片烧录（**ESC 弹幕自适应同步版**，默认首选） | 读超时才发弹幕的自适应模式；同步后按一次 RESET 即逮进 BootROM C 态；传输切 1Mbaud |
| `flash-blind.py <fls> [--erase]` | 完全无检测的盲烧版 | 固定时序：45s 弹幕→0.5s 稳定→(可选 40s 全擦)→xmodem→reboot；`flash-full.py` 同步反复失败时用它，需长按 RESET 保持再起脚本 |
| `ota-xmodem-send.py <img> <img全长>` | 串口 OTA（设备侧 `upd:<size>` 通道） | 第二参数 = **img 文件全字节数（含 64B 头）**，2026-12-11 少发 64B 头导致 BootROM 拒载的事故实锤 |
| `ota-img-check.py <img>` | 镜像头本地预检（对齐设备侧 check_header 全条件） | ALL PASS 才允许发；`pack-fls.sh` 已内置调用 |
| `wait-boot-quiet.sh` | RESET 后静默 N 秒再读串口 banner | 防起跑窗口干扰判读 |

## 典型流程

```shell
cd bsp/w800 && scons -j4                 # 编出 rtthread.bin
cd ../.. && bash tools/pack-fls.sh        # 打包 + 预检
python3 tools/flash-full.py bsp/w800/rtthread.fls   # 起脚本 → 按一次 RESET → 等完成
bash tools/wait-boot-quiet.sh             # 看启动 banner
```

## 从 neptune-temp-node 迁入的说明

这批脚本从 `neptune-temp-node/rtt-full/tools/` 迁入并改造：

- 硬编码的 `~/homelab/tmp/rtt-master`、`~/homelab/neptune-temp-node` 路径全部改成
  **脚本自身相对路径 + 环境变量**，在新仓库任何位置clone都能跑
- `neptune-flash-rtt.py` → `flash-full.py`、`neptune-flash-blind.py` → `flash-blind.py`、
  `neptune-xmodem-send.py` → `ota-xmodem-send.py`
- `build-f-plan.sh` 的打包/预检部分独立成 `pack-fls.sh`（它当年的"融合链接"部分现在由
  scons 的 `phase2/SConscript` + `SConstruct` 承担，不再需要）
- 未迁：`neptune-patrol.sh` / `neptune-resume-all.sh` / `neptune-ota-safe.sh` ——
  它们依赖 rtt-master 仓库的弹药 md5 交接值和 `neptune-raw-ota.py`（不在 tools 目录、
  无配方），WiFi 调试固化流程后再按需重建