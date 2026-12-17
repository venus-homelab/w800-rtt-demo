# WiFi 功能交付文档（W800 + RT-Thread）

> 更新：2026-12-18。固件基线：v216（git main）。
> 相关：`TODO-wifi.md`（未解决专项）、`bsp/w800/README.md`（BSP 踩坑档案）。

## 1. 功能总览

| 能力 | 状态 | 说明 |
|---|---|---|
| WiFi 扫描/连接（WPA2） | ✅ 稳定 | shell 命令触发；路由器/热点均验证 |
| DHCP | ✅ 稳定 | ~2.7s 拿地址 |
| MQTT 遥测/命令（自研客户端） | ✅ 稳定 | 标准lwIP socket，无 SDK 依赖 |
| Home Assistant 集成 | ✅ 稳定 | MQTT Discovery，v25 官方固件同款实体直接复用 |
| LED 本地/远程控制 | ✅ 稳定 | shell + HA 面板双通道 |
| OTA 自升级 | ⚠️ 有限制 | 干净复位后全链可用；跑过 WiFi 后有竞态（见 §6） |
| OTA 后自恢复 | ✅ | 看门狗心跳判据（线程级挂死 30-60s 硬件自愈） |

## 2. 快速上手

### 2.1 编译
```bash
cd bsp/w800
rm -rf build rtthread-w800.elf rtthread.bin rtthread.map .sconsign.dblite
scons -j4
```
依赖环境变量：`WM_IOT_SDK` / `WM_SDK_EXAMPLE` / `WM_LWIP_RTT` / `RTT_EXEC_PATH`
（第三方预编译库不入库，路径解析见 `wifi_sdk.py`）。

### 2.2 打包与烧录
```bash
bash tools/pack-fls.sh vNNN     # 产出 rtthread.fls / rtthread.img
python3 tools/flash-full.py bsp/w800/rtthread.fls
```
烧录规程：脚本起 ESC 同步弹幕后**长按 RESET 3 秒**，1Mbaud 传输。
**串口 RTS/DTR 复位无效**，复位只能手动按键。

### 2.3 OTA 自升级（推荐常规更新方式）
```bash
bash tools/pack-fls.sh vNNN
python3 tools/ota-full-test.py bsp/w800/rtthread.img /dev/ttyUSB0
```
- 流程：shell 发 `upd:<size>` → xmodem-1k 收到 app_ota 区(0x131000) →
  停 tick → RAM 自搬(flm_selfcopy_flash) → WDT 复位 → boot reason=5 → 新固件。
- **限制**：必须干净复位后的设备（见 §6 竞态）。
- 镜像尺寸随版本变化，以 `stat -c%s rtthread.img` 为准（脚本自动取）。

### 2.4 连 WiFi 与 MQTT
```
wifi <ssid> <password>        # 一次连接，失败不重试（防路由器异常）
mqtt <broker_ip> [port]       # 起常驻 MQTT（默认 1883）
mqtt                          # 查状态（run/broker/led mode）
mqtt stop                     # 停（注意：不要 stop 后立即 start，见 §6）
mqttc <ip> <port>             # 一次性探针（验证链路用）
```
重启后 nm 不自动重连，需手动 `wifi` 命令。

## 3. MQTT 接口规范

设备 client id：`w800`。两个通道并存：**HA 兼容通道**（对接 Home Assistant）
与**调试通道**（人工排障）。

### 3.1 Home Assistant 通道（v25 官方固件同款，实体直接复用）

| 方向 | topic | payload |
|---|---|---|
| 设备→HA（发现） | `homeassistant/switch/w800_neptune_led/config` | discovery JSON（RETAIN，连接时发一次） |
| HA→设备（命令） | `neptune/cmd/led` | `on` / `off`（blink 也接受，见下） |
| 设备→HA（状态） | `neptune/switch/led/state` | `ON` / `OFF`（RETAIN，变化即发+初始发） |

- LED 三态：`on`=常亮，`off`=灭，`blink`=闪烁（HA 面板 on/off 两态下
  blink 以 ON 显示）。
- unique_id `w800_neptune_led` 与 v25 官方固件一致——**HA 侧老实体直接恢复，
  无需改 HA 配置**。
- discovery JSON 内容（v25 同款）：name/unique_id/command_topic/state_topic/
  payload_on/off、state_on/off、icon、device(identifiers=w800_neptune)。

### 3.2 调试/上报通道

| 方向 | topic | payload |
|---|---|---|
| 设备→（遥测） | `w800/state` | `led=<0|1|2> up=<秒> ip=<hex小端> hf=<堆剩余字节>`（RETAIN，5s 周期） |
| 设备→（版本） | `w800/ver` | `v<NNN>`（RETAIN，连接时发一次） |
| →设备（命令） | `w800/cmd` | `on` / `off` / `blink`（裸文本） |

- `ip` 为网络序 hex，如 `061fa8c0` 反读 = 192.168.31.6。实时查询设备自身 IP。
- `hf`：wm_heap 剩余字节数（健康度指标，正常 ≥ 70KB 级）。
- `w800/test`：保留的 v172 时代探针主题（mqttc 发 `hello`，RETAIN）。

### 3.3 验收自测（宿主机）
```bash
mosquitto_sub -t 'w800/#' -v                     # 看全部上报
mosquitto_pub  -t 'w800/cmd' -m 'blink'          # 远程闪灯
mosquitto_pub  -t 'neptune/cmd/led' -m 'on'      # HA 同款命令
mosquitto_sub -t 'homeassistant/switch/w800_neptune_led/config' -C 1 -v
```

## 4. shell 命令参考（串口 115200，`\r\n` 结尾）

| 命令 | 说明 |
|---|---|
| `ver` | 版本（`rtt-full vNNN`——编译时读仓库根 `VERSION`） |
| `led [on\|off\|blink]` | LED 本地控制（无参=查状态） |
| `wifi <ssid> <pwd>` / `wifi info` | 连接 / 状态+IP+链路诊断 |
| `mqtt ...` / `mqttc ...` | 见 §2.4 |
| `th [name]` | 线程列表（stat/栈用量/调度链） |
| `dbg [on\|off\|sys\|smk\|echo\|sha1\|pmk\|status]` | 调试开关（见 §7） |
| `upd:<size>` | 进入 OTA xmodem 接收（配合 tools/ota-full-test.py） |
| `dump <hexaddr>` | 内存转储（XIP flash 用 0x80xxxxxx） |
| `tmr` / `sha1test` / `hmactest` / `pmktest` | 定时器/密码学自检 |

## 5. 架构要点

### 5.1 关键决策（踩坑后的固化设计）
- **tcpip 线程栈 24K**（v185）：默认栈在 AP 流量下深调用踩进相邻堆——
  L253/L365 断言与 X 崩溃同源。`wm_os_internal_task_create` 对
  `tcpip*`/`wpa_s*` 前缀强制 24576。
- **PMK 强制注入**（v161）：SDK blob 的 `wpa_ssid->psk` 管道坏（注入恒定
  垃圾 PMK→4-way MIC 错→reason 15）。`--wrap wpa_sm_set_pmk` 用固件自身
  PBKDF2 预算 PMK 强制注入；预算在 `soc_init()` 之后算（v176：放前面会触发
  SDK 惰性设备注册踩未初始化堆）。
- **SDK 瘦身**：libmqtt.a 已砍（-175KB，自研客户端替代）；其余 10 库经
  undefined-reference 投票全为 WiFi 必需。
- **mqtt 常驻线程为静态线程**（8K 栈，v202）：create 分配路径曾现线程静默
  消失；且 **`mqtt stop` 后勿立即重新 init**（调度链覆盖，L618 断言风暴）。
- **喂狗判据在 WDT IRQ**（v211）：主循环直接递增 `g_hb_seq`（不经中断），
  handler 跨 expiry 周期快照比对——tick 死/调度死 30-60s 内硬件复位自愈。

### 5.2 线程一览（`th` 可查）
main(1ms 轮询)/ota(RX 探针+OTA)/led(三态模式)/mqttctl(常驻 MQTT)/
wdt_watch(软看守)/tcpip_thread(24K)/wpa_supplicant(24K)/wdt IRQ(31)。

### 5.3 MQTT 客户端实现要点（applications/main.c）
- 报文全部小包（SUBSCRIBE/PUBLISH ≤ 96B），手写拼包；
- **recv 一律 SO_RCVTIMEO 阻塞模式**——MSG_DONTWAIT 路径有 pbuf 不推进 bug
  （同一报文被重复返回，broker 51B vs 设备 recv 18KB 实锤）；
- 连接判死：recv 连续 ~60s 无数据 → close → 重连；
- 收包观测 `[m8] t=0xNN len=N`（SUBACK=0x90/PUBLISH=0x30/PINGRESP=0xD0）。

## 6. 已知问题与规避（详见 TODO-wifi.md 专项）

| 问题 | 规避 |
|---|---|
| 跑过 WiFi 后 OTA 假 ACK + 挂死 | OTA 前干净复位（长按 RESET 3s） |
| mqtt stop 后立即 start → 调度链覆盖 | stop 后不立即 start（或 RESET） |
| 路由器频繁连断会进入异常态（4-way 203/断言族） | 一次连接不重试；复测前路由器重启 |
| 设备重启后不自动重连 | 手动 `wifi` 命令 |
| ft 区 tx_gain 全 0xFF（app 覆盖 ft 分区） | 近距离无感；远距离异常时第一站查此 |

## 7. 调试工具箱

- **dbg 开关**（`dbg <sub>`）：`sys`=lwIP 消息/信号量观测（**默认开**，
  实证对 mqtt 线程有时序护身作用，关闭前请三思）；`smk`=[smk] 日志；
  `echo`=RX 字节回显；`status`=总览；`on/off`=全开关。
- **boot 黑匣子**：v183 起 console 行级环形缓冲，X 崩溃时 dump 最后 12 行
  （boot_trace.c / drv_uart.c）。
- **[SG] 调度守卫**：tick 内核查线程链表一致性，损坏自动 record+repair。
- **`th`**：线程状态/栈用量——"线程消失"（stat=(none) 但逻辑应活着）
  = 静默死亡的标志性现场。
- **tools/ota-full-test.py**：OTA 端到端测试器（单线程全程持串口读，
  自检版本号）。
- **boot reason 字典**：0 上电/3 WDT/5 OTA/98=WDT 咬但无人写原因字节。

## 8. 版本与提交纪律

- 仓库根 `VERSION` 为整数版本号；**post-commit hook 自动 +1**；
  编译时 SConstruct 生成 `bsp/w800/build_version.h` 注入 `RTT_VER_STR`
  （`ver` 命令显示，与提交一一对应）。
- tag 线：v0.1.32(IP 层)→v0.2.0(WPA2)→v0.3.0(MQTT)→v0.4.0/v0.4.1(AP 稳定)
  →v0.5.0(OTA 自升级)。此后按 vNNN 递增（git log 为准）。
- commit 前必须 `git diff` 审计（AGENTS.md 纪律）；敏感信息不入库
  （凭据经串口输入，历史已 filter-repo 脱敏）。
