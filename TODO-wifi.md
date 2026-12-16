# WiFi 任务档案（2026-12-15 收尾）

> 状态：**WPA2 全通**（tag `v0.2.0`：4-way 握手 + DHCP + IP）。
> 下一步：MQTT（跨网段问题未决，见文末）。

## WiFi 里程碑时间线

| tag | 成果 |
|---|---|
| v0.1.32 | IP 层全通（开放网络 DHCP 拿地址；netif/api 链修复） |
| v0.2.0 | **WPA2 reason 15 根因实锤 + 修复**：4-way 全过 + DHCP IP |

## reason 15 根因（2026-12-15，一天半剥离完）

**现象**：WPA2 连接后 ~1.9s 报 `reason is 15`
（`WM_WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT`，AP 侧握手超时取消关联）。

**根因**：预编译 blob（libwpa_supplicant.a）的 `wpa_ssid->psk` 配置管道坏——
`wpa_config_update_psk → wpa_supplicant_set_suites → wpa_sm_set_pmk`
注入 SM 的是恒定垃圾 PMK。PMK 错 ⇒ msg2 的 MIC 错 ⇒ AP 丢弃 msg2 ⇒
重传到超时 ⇒ reason 15。**射频/关联/EAPOL 收发/HMAC-SHA1/PBKDF2 全部正常。**

**实锤链**（每步都是"对拍主机"的判定性实验，非反复观测）：

1. v147 `--wrap` 钩子观测 EAPOL 全链（注册点/wpas收包/SM收/SM发/驱动RX）：
   msg1 收、msg2 发、`tls_wl_if_send_eapol ret=0` —— 链路层无问题
2. v148 `hmactest`（RFC2202/长key/100B/多段 vec2·vec3 用例）：
   HMAC-SHA1 与主机 Python 逐字节一致
3. v149 wrap `wpa_config_update_psk` 打 PBKDF2 三入参：
   口令/SSID/长度输入全对，但结果每次随机
4. v151/v153 sha1 调用方+线程+NESTED 跟踪：
   唯一调用方 `sha1_vector`、唯一线程 `wpa_supplicant` —— 无并发、无栈scribble
5. v152/v154 SHA1 状态池/单飞：存储层洗清，仍随机 ⇒ 与状态存储无关
6. v156 `pmktest`（blob pbkdf2 vs 手搓版）：**blob 的 pbkdf2_sha1 本身正确**
7. v158/v159 wrap `wpa_sm_set_pmk` 强制注入预算 PMK：
   **握手立刻全通**（msg1→2→3→4→connected→DHCP IP）

**修复（生产态 v161）**：
- `phase2/eapol_hook.c`：`--wrap wpa_sm_set_pmk` 强制注入正确 PMK
- `phase2/smoke_entry.c`：smoke_entry 入口存凭据 + **连接前预算一次** PMK
  （v158 教训：绝不能放进 set_pmk 热点跑 PBKDF2，2s CPU 必被 WDT 咬死）
- `SConstruct`：只保留 `wpa_sm_set_pmk` 一个功能性 wrap

**遗留**：更正统的修法是找到 blob 管道为何注入垃圾
（嫌疑：`upd_psk` 写的 wpa_ssid 实例与 `set_suites` 读的不是同一个）。

## 可复用经验

- **预编译 blob 不可改时，`--wrap` 是最强非侵入手段**：先旁路打印观测
  （不改执行路径），定位后可直接改参数做修复（本次 PMK 注入）。
- **判定性对拍实验 > 反复观测**：每个版本先设计"一锤定音"的判据。
- **观测代码自身也是负载**：握手期打印洪水/WDT 会伪装成"随机故障"。
- 接线层 bug 会层层伪装：栈scribble（G-33/35）、并发互踩（G-36）、
  状态池泄漏（v152）都表现为"输入不变输出随机"——逐层剥离法最有效。

## 待办

1. **MQTT**：设备在手机热点网段（192.168.210.x），broker 需同网段可达；
   broker 位置由用户定（本机 mosquitto 在 192.168.31.x，跨网段不通）。
2. blob PMK 管道的正统修复（可选，当前 wrap 方案已稳）。
3. X 风暴残余毒源（历史问题，连接现已稳定，暂不影响使用）。

---

## WDT 复位隐患记录（2026-12-15，暂缓深究）

### 现象与已知事实
- 连接成功后 ~30s 常发 WDT 复位（boot reason=66），表现为：连上→拿到
  IP→约 30s 后设备重启→nm 报 reason 3（AUTH_LEAVE）。
- 时序与 `wdt_setup_30s`（30s）+ conn 窗口 30s 高度吻合。
- WDT 喂狗条件（wm_osal_rtt.c `wdt_tick_feed`）：`g_hb_ota || g_ota_busy`
  才喂；busy 超 120s 强清（防 hung 态永续）。
- 当前连接流程：conn 窗口置 `g_ota_busy=1`（G-18 语义：busy 期 tick 恒喂），
  ota 线程主循环继续置 `g_hb_ota=1`。两条喂狗路理论上都活着，但仍复位。

### 待查方向（下次动手按序查）
1. **ota 线程是否被阻塞 >30s**：连接后 `wifi info`/`mqtt` 等 shell 命令都走
   ota 线程；若某条 SDK 调用同步阻塞（sem/mq receive），心跳断流→WDT 咬。
   验证：ota 循环里加"距上次喂狗间隔"打印；或把 heartbeat 改到 tidle 钩子。
2. **conn 窗口 30s 与 WDT 30s 重叠**：窗口关闭时 busy 清零，若此刻 ota 线程
   恰好阻塞在某个 SDK 调用里，`g_hb_ota` 也停止——双保险同时失效。
   验证：缩短观测窗（如 10s）复测是否还复位。
3. **g8w 单保路径失效**（G-18 设计：busy 期由 g8w 喂）——g8w 是什么线程/
   是否真的在跑，需查 wm_osal_rtt.c 的 g8w 定义处。
4. WDT 复位是否踩栈：复位后 `[SG]` dump 的栈帧与 X 风暴现场对比。

### 临时规避（已生效）
- 连接流程幂等闸门（v163）已免"重复 wifi 命令必败"的问题，但不解决 WDT。
- 实测：v161b 正式版（无诊断打印）单轮连接 + DHCP 稳定。

---

## SDK 依赖精简方案（2026-12-16 记录，MQTT 通后执行）

### 用户指示（原则）
- **除 WiFi/蓝牙这类绕不开的用 SDK，其他组件一律不用 SDK**（用户明确要求）。
- SDK 占空间，能排除的尽量排除。

### 现状（v170）
- `bsp/w800/wifi_sdk.py`：BLOB_LIBS（whole-archive）= libmacsw/libwpas/libcontroller/librf
  （WiFi 核心，必需）；EX_LIBS 20 个，其中 **`mqtt/libmqtt.a` 明确要砍**
  （用户指示 + blob 客户端无超时死等 CONNACK/错误码黑盒 -25 的实测）。
- 体积占比（rtthread.map 段数）：mbedtls 5235 段 > macsw 2542 > controller 3200 >
  libmqtt 1641 > wpas 428 > rf 297。**libmqtt/mbedtls 是两块可砍的大头**
  （mbedtls 待验证：wpas 可能引用它，砍完看 undefined 符号再定）。
- EX_LIBS 里没被引用的库链接器本就会丢弃（非 whole-archive），真正的大头是
  4 个 whole-archive blob 库 + 被引用的组件。

### 执行步骤（MQTT 通后）
1. 从 `EX_LIBS` 删 `mqtt/libmqtt.a`；`mbedtls` 试删，undefined 则加回。
2. 删 `phase2/smoke_entry.c` 里基于 blob 的 `mqtt_probe（）`（v170 起 MQTT
   改走 main.c 的 `mqttc <ip> <port>` 最小客户端 / 或 RT-Thread 官方 MQTT 包）。
3. 复查 `wm_debug/wm_ft_param/wm_nvs/wm_netif_mgr` 等是否真的被引用，
   无引用则从 EX_LIBS 摘掉（链接器本来就丢，但摘掉清爽）。
4. 记录前后 size 对比（text/data/bss）。

### RT-Thread 官方 MQTT 包接入条件（已评估）
- 本 BSP 的 lwIP 是 SDK 的 liblwip_rtt.a（`# CONFIG_RT_USING_LWIP is not set`，
  不走 RT-Thread 内置 net 组件），但 socket 接口标准且实测可用
  （`tcp` CONNECTED / v170 mqttc 同路径）→ RT-Thread MQTT 包可用。
- 需要 env/menuconfig 拉包，或手动把包源码放 `bsp/w800/packages/` 走自定义
  SConscript（与 vendor/ 同思路：第三方源码不入库或单独目录+引导脚本）。

---

## 🏆 2026-12-16：MQTT 全通（v171）

### 结果（实测日志）
```
[mqttc] connect r=0
[mqttc] CONNECT sent
[mqttc] CONNACK type=0x20 rc=0       ← broker 接受
[mqttc] PUBLISH sent (w800/test = hello)
[mqttc] done                          ← 命令通道仍活
```

### 关键认知（推翻两个此前的误判）
1. **网络回程通**：早先"broker 回复到不了 210.x 网段"的猜测被证伪——
   CONNACK 正常收到。SDK blob 客户端（wm_mqtt_client）失败是它自己的 bug：
   connect 无超时死等 CONNACK（v166 实测）、错误码黑盒 -25（SDK 头文件枚举
   只到 -17，-25 不在表内）。
2. **命令静默的终极真凶不是 MQTT 而是 cmd_line[32]**（v168）：35 字节的
   `wifi mqtt mqtt://x.x.x.x:1883` 超容量→溢出分支清零→尾巴变幽灵命令
   （`[cmd] ? 83` 实锤）。用户的"缓冲队列大小"判断一针定睛。

### MQTT 方案（按用户指示：除 WiFi/蓝牙外不用 SDK 组件）
- `mqttc <ip> <port>`：自己手搓的最小 MQTT 客户端（标准 lwIP socket，
  与 `tcp` 命令同一条已验证路径），CONNECT→CONNACK→PUBLISH→DISCONNECT。
- v170 阻塞版在 ota 线程里吃 WDT → v171 改独立线程 + 非阻塞 + 全轮询超时
  （G-46 同款架构，命令即时返回）。
- 后续接 RT-Thread 官方 MQTT 包（paho 移植版）条件已评估：只要 BSD socket，
  本 BSP 的 liblwip_rtt.a 即提供（RT_USING_LWIP 虽关但 socket 接口实测可用）。

### 当日战果清单（用户实测确认）
- v165 断言风暴根治、v166 MQTT 独立线程、v167 系列 RX FIFO/心跳/WDT 修复、
  v168 命令行缓冲扩容（长命令 usable）、v171 MQTT 全通。

---

## SDK 瘦身战报（2026-12-16，v173 系列）

### 已砍（1 刀成功）
| 库 | 结果 | 备注 |
|---|---|---|
| **libmqtt.a**（SDK MQTT 客户端） | ✅ **砍掉 -175KB**（676K→501K） | 自搓 `mqttc` 替代；smoke_entry 142 行 blob 代码清光；WiFi 实测通过 |

### 砍不动（逐一实测 undefined reference，依赖关系如下）
| 库 | 砍失败的引用方 |
|---|---|
| libmbedtls | wpa_supplicant/port/crypto_freertos.c（mbedtls_mpi_*） |
| libcontroller | 能链过但只省 528B——whole-archive 大头不在这，**不值当冒 WiFi 核心风险，主动回退** |
| libwm_debug | wm_set_reboot_reason（WDT 复位原因链） |
| libwm_ft_param | wm_ft_get_tx_gain / wm_ft_param_init（wm_wifi_init 调，射频 tx_gain） |
| libwm_nvs | wm_nvs_init |
| libwm_netif_mgr | wm_netif_get_netif（netinfo_probe 用） |
| libwm_soc | soc_init / wm_log_port_init / wm_soc_memory |
| libwm_dt | wm_dt_auto_init_device |
| libwm_event | wm_dt_auto_init_device（wm_dt 的依赖） |
| libpartition_table | wm_partition_table_init |

### 结论
- **EX_LIBS 里除 libmqtt 外全部是 WiFi 必需**（链接器用 undefined reference 投票）。
- 瘦身主线已到头；下一步空间优化方向：flash 分区（LittleFS/下载盘）或代码段 GC，
  不是 SDK 库了。

---

## WDT 抓取失败复盘（2026-12-16  stress2 轮，v174 看守失效）

### 事实
- 用户亲眼看到 WDT 复位；v174 看守（判据=ota 循环 25s 无节拍）**没打出 [wdt!]**。
- 同一轮 `wifi info`/`th` 全部 0 回显 → 命令通道当时也死了。
- 之后 `ver` 探测 10 次才活（设备死透后自愈中）。

### 推论
- ota 线程不是"被埋 25s"（否则 v174 会打）——**是心跳/tick 机制整体停摆**：
  ① tick ISR 被长关中断临界区/ISR 风暴挡在门外（v165 修过断言风暴但关中断
     路径可能仍在）；或 ② 喂狗函数 wdt_feed_full 自身卡住。
- 看守线程和 ota 同源受害，判据失效。

### v175 方案（下次动手）
1. 判据改**独立于 sick 系统的时钟**：在 tick ISR 里统计"距上次
   wdt_feed_full 的 tick 数"，>20s 只置 `g_wdt_pending` 标志（ISR 里零打印
   ——v20 教训），看守线程见标志立刻打现场 + sp 快照。
2. 若连 tick ISR 都不跑（临界区关死），pending 也不会置——那就只能
   WDT 复位后从启动早期 dump 里找（boot_trace 已有 [SG] 栈帧，与 X 风暴
   现场对比，TODO 方向4）。
3. 兜底：把 wdt_feed_full 的调用点在 ISR 里做得极小（已是），并给
   wm_osal_rtt.c 的 set_critical 路径加"关中断最长时长"计数（tick ISR
   采样，超 1s 报警）——直接量化"临界区关死"假设。

---

## 🏆 2026-12-16 夜：稳定性回归真凶找到并修复（v176 系列）

### 根因（用户记忆启发："改过堆大小" → 方向正确，机制更绕）
**我自己昨天加的 PMK 预算（v159）放错了位置**——放在 smoke_entry 最顶部，
跑在 `wm_heap_init` 之前：

```
PMK 预算(v159)
  → pbkdf2_sha1 → hash_init
  → hfix_dt_get 第一行调 SDK 的 wm_dt_get_device_by_name("hash")
  → ★该函数是【惰性注册】：链表未命中就 dt_add_device(table_entry,true)
    （malloc×2：wm_dt_device_t + wm_device_t）
  → 此刻 wm_heap_init 未跑 → layout[0]/[1] heap.end 全 NULL
  → 断言风暴(heap.end!=NULL)×4 + "dt: mem not enough"×2
  → DT 子系统半坏 → 后续 WDT 复位 / SDK 线程集体消失 / "连一次就半死"
```

### 证据链（实证非猜）
1. 启动日志断言刷屏 ×4 + dt mem not enough ×2（v175 trace 抓到）
2. v176b 加 `[heap!]` caller 定位打印（rt_kprintf——wm_printf_direct 早期
   通道未初始化不输出，踩过一次）直接点名 **caller=dt_add_device+0x14**
3. 读 SDK 源码确认 `wm_dt_get_device_by_name` 第 4 步 = dt_add_device（惰性）
4. 正常路径：soc_init 期间 auto_init 先把设备建好 → 之后查询直接命中链表、
   零分配。预算挪到 soc_init 后即复此正常路径。

### 修复效果（v176c 实测）
| 指标 | v176b（挪前） | v176c（soc_init 后） |
|---|---|---|
| 堆断言 | 4 条 | **0** |
| dt mem not enough | 2 次 | **0** |
| 连接 | 时好时坏 | 一把连上 |
| 6 轮压测 | 第2轮半死 | 零死亡（幂等闸门正常工作） |

### 其他今日实锤
- **boot reason=98 是 WDT 复位特征**：98 不在 SDK reboot_reason 枚举
  (0/1/2/3/4/5) 里 = WDT 中断未挂无人写原因字节。用户"看到 WDT"一直正确。
- **v174→v177 WDT 看守白忙三轮的根因**：只写 entry 函数忘了
  rt_thread_create+startup（v178 已修，th 可见 wdt_watch stat=4）。
  教训入 AGENTS.md："插桩代码三查"第一条=代码≠在跑。
- 教训：观测/预计算代码【放错启动时序】= 把 latency 变成 correctness bug
  （PBKDF2 早跑 2 秒代价小，但它触发的惰性注册踩未初始化堆代价极大）。

### 待办（下轮）
- 设备复位后跑 5 分钟静置 + 低频轮询（30s 一次的 wifi info 本身就是压力源，
  别边查边杀），确认稳定性回归。
- wdt_watch 已在岗，下次真死时双判据（ISR pending OR ota 停滞 25s）应能
  抓到现场。

---

## v179（2026-12-16 夜）：串口噪声默认关闭

- 用户反馈：RX 字节回显（`0x76 fifo=…` hex 流）淹没正常输出。
- 改法：收进 `g_dbg_mask` bit3，**默认关**；`dbg echo on/off` 可临时开
  （字节级排障用）。diff 审计确认只包门控、字节处理逻辑零改动。
- 烧录实测：ver / dbg status / wifi info 三条命令全部**零噪声**，输出干净。
- 注：设备重启后 nm state=0 不自动重连（正常，手动 `wifi <ssid> <pwd>` 连）；
  `[F] wl_inited=23232323` 是连接前常态毒值签名（TODO 有记），连后转正。

---

## v180（2026-12-16 夜）：X 风暴栈回溯 + AP 连接崩溃新线索

### 复现
复位 → `wifi xiaomi_103_301 <pwd>`（小米路由，确认 WPA2、2.4G only、无 PMF）
→ `nm start ret=0` / `state=1` → **X 00000000 崩溃**（手机热点同流程正常）。

### X 现场（v180 栈回溯）
```
X 00000000/08000000
sp=0x2001b26c frm=0x20016698 to=0x20018778 sw=0x00000000
b1=0x20009bec  ┐
b4=0x20009c18  ├ libwm_hal.a(wm_hal_dma.c.obj) 的 .bss
b6=0x0800f75e  = Default_Handler+6（自身，非调用链）
b9~b11=0x36363636  ★ "6666" 重复 = 栈已被踩烂
```
### 结论
- 崩在 **wpa_supplicant 线程**（sp 在其栈域 0x2001xxxx）；
- 栈返回链被 "6666" 覆盖——腐化签名，反查无效；
- **栈上有 DMA 驱动 bss 指针（hal_dma_ch_list 一带）** → 与 v62 历史毒源
  （野指针 0x20009de0/0x20009df0 同区）呼应。
- 方向：macsw DMA 收发关联/认证帧的路径（AP beacon 更复杂/帧更大 →
  DMA 描述符/链表踩踏 → EPC=0）。

### 待办
1. DMA 路径深挖：wm_hal_dma 的 channel list 结构 + macsw 的 rx desc 使用；
   或对比手机热点与 AP 的 scan entry 大小（`wifi scan` 输出加 entry 字节数）。
2. 临时绕过：手机热点可正常连（v0.3.0 实证 MQTT 全通），路由器 AP 作为
   遗留问题。
3. SSID 带 `_` / 密码带字母曾为用户怀疑点——已排除：X 崩在 wpa 线程与
   IE/DMA 路径，与 SSID/密码内容无关（同机同密码换热点即好）。

---

## v181（2026-12-16 夜）：栈翻倍排除 + SHA-1 路径新证据

### 实验与结果
- v181：wpa 栈 12K→24K（task_create 垫片按名拦截）→ **仍 X 崩**，
  且 sp 上移 0x3000 证明扩容生效 ⇒ **排除栈深度假设**。

### 新证据（v180/v181 两轮 X 现场对比）
| 字段 | v180 | v181 |
|---|---|---|
| EPC/CR4 | 00000000/08000000 | **00000000/07fffea6**（野值每次不同）|
| 栈顶 b0 | 0x00000000 | **0x8f1bbcdc = SHA-1 K2 常量** |
| 栈特征 | 0x36363636 覆盖 | 0x850783a9（SHA-1 计算残留）|

### 收敛假设
崩点紧贴 wpa 的 **SHA-1 路径（PBKDF2/PTK 派生）**，EPC=0 = **调用 NULL
函数指针**；野值每次不同 = 跳前栈残留数据。
最可能：AP 的 IE（vendor/11ax/多 AKM）让 wpa 解析走到需要 macsw driver
ops 某入口的分支 → 该入口 NULL（DT 查询全灭史的 ops 未装全后遗症）
→ EPC=0。手机热点 IE 极简 → 路径短 → 碰不到 → 不崩。

### 下一步（两选一）
A. 栈回溯加长到 32 字 → map 反查调用链，确认是不是某 driver op。
B. 直接对 wpa 的 driver ops 初始化做符号覆盖（SDK 源码
   components/wpa_supplicant/port/driver_w800.c 有全量实现，链的是预编译
   库——可用 v75/cryp 同款符号覆盖法换实现）。工作量中等。

---

## v184-v186 决定性突破（2026-12-16 深夜，tag v0.4.0/v0.4.1）

### 根因链（AP 必崩实锤）
之前 wpa 侧堆的假设（栈深度/ops NULL/PMK 注入）全部排除；真凶在 lwIP：
1. v183 console 行级黑匣子（uart_putc 旁路攒 12 行）抓到最后日志：
   `is connected` → `[mac] ft invalid` → `[ASSERT] L253 tcpip_thread_handle_msg`
   （memp 消息 type 越界）。
2. v184 展示另一起 `L365 do_memp_free_pool memp_free: mem properly aligned`。
3. **统一解释= tcpip_thread 栈太小**（lwip 端口 sys_arch 默认栈+G-41 ×2 后仍不够）：
   AP 流量（ARP/DHCP 广播/pbuf 链）深调用把栈踩进相邻堆（memp 池在堆上）
   → 指针错乱 → L253/L365 同源。**手机热点流量轻 → 不崩**（历史所有
   "同密码热点不崩"的终极解释）。
4. v185 wm_os_internal_task_create 对 tcpip* 任务强制 24K 栈 → **AP 连上+
   got ip+ 静置 2min+轮询 5 轮零 X 零断言**。实锤。

### 其它产出
- v186：[smk] 日志默认关（40 处全量 smk_p 门控），`dbg smk` 运行时开。
- boot 只剩 [conn]/[I]/[hfix]/[F] 等关键行，DHCP 全程 2.7s（"慢"也是踩踏病征）。
- ft 区被 app 覆盖 → tx_gain 全 0xFF（driver_w800.c def_gain 初值无兜底）：
  **遗留隐患**（近距离无感，远距离/需要功率时可能是新坑）。
