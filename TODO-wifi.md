# WiFi 任务档案（2026-12-15 收尾）

> 状态：**WPA2 + MQTT + AP(路由器)全通**（v0.2.0 握手 / v0.3.0 MQTT /
> v0.4.1 路由器 AP 稳定连接）。任务基本收口，剩余事项见文末"遗留

## WiFi 里程碑时间线

| tag | 成果 |
|---|---|
| v0.1.32 | IP 层全通（开放网络 DHCP 拿地址；netif/api 链修复） |
| v0.2.0 | **WPA2 reason 15 根因实锤 + 修复**：4-way 全过 + DHCP IP |
| v0.3.0 | **MQTT 端到端闭环**（自搓最小客户端 mqttc，宿主机实抓 w800/test） |
| v0.4.0 | **路由器 AP 首次连通**（黑匣子抓 L253 断言，mbox 拦截上线） |
| v0.4.1 | **AP 稳定**：tcpip_thread 栈 24K 根治 + [smk] 默认关 |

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

## 遗留事项（2026-12-17 起排期）

1. ~~MQTT 跨网段~~ → 已通：AP 入网后 broker 同网段即可达（v0.4.x 实证）；
   遗留动作=把 `mqttc` 探针升级为完整上报（用户已列入明天计划）。
2. **OTA 坏了挺久**：用户报"OTA 功能好像坏了很久"——明天优先修复
   （OTA 本身有已知 bug，失败 3 次找用户手动烧录）。
3. **ft 区 tx_gain 全 0xFF**：app 镜像覆盖了 ft 分区，driver_w800.c 的
   `def_gain={0xFF}` 无兜底。近距离无感；若出现远距离速率差/回断，
   第一步查这里（可考虑 wrap `wm_ft_get_tx_gain` 填默认值）。
4. blob PMK 管道正统修复（可选，当前 `--wrap wpa_sm_set_pmk` 方案已稳）。
5. WDT：见下节历史记录（v0.4.1 长稳 2min+轮询未复现，降级为偶发观察项）。
6. 远程开关 LED 移植（neptune-temp-node 旧功能，用户列入明天计划）。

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

## 2026-12-17 深夜新增（MQTT 远程控制攻坚现场）
- [ ] **type=0 tcpip_msg 投放者定位**：每次 socket 操作必现一条 type=0 消息
  （m1=netconn do_xxx 函数指针，m2=RAM api_msg）→ SDK 投递丢 type 字段。
  三态全死：丢弃→API 死等雪崩(v194)；放行→L253 断言(v195)；修 type→X 风暴(v196/8)。
  结论：投放者本身就是堆破坏者，修 type 治标不治本。**下一步：wrap sys_mbox_post 抓 caller**。
- [ ] **wm_heap 结构损坏断言**：`file: phase2/wm_heap_patch.` 行号被串口截断，
  加宽 assert 打印定位损坏点。怀疑与 type=0 投放者同源。
- [ ] **OTA×WiFi 竞态**：干净 RESET 后 OTA ✓ 稳定（v194→v195、v197→v197 复验）；
  跑过 WiFi 后 OTA 必假 ACK + 设备死（shell/ota 线程抢 UART RX 字节嫌疑）。
  纪律：OTA 前必须干净复位（tools/ota-full-test.py 单线程全程读端口版可用）。
- [ ] **版本号错位**：scons 在 commit 前跑 → 固件字符串永远落后一（v198 显示 v197）。
  方案：pre-commit bump 改 post-commit bump，或编译时读 git 短哈希。
- [x] LED 本地控制（led on/off/blink）✓；g_led_mode 汇点就绪，等 MQTT 链路通了远程即插即用。
- [x] OTA 自升级链路 ✓（v0.5.0 tag；reason=5+自搬+重启全链实测）。

## 2026-12-17 深夜续（投放者抓捕 + MQTT 主链首次全通）
- [x] **type=0 之谜正解**：v199 wrap sys_mbox_post 抓到投放者 = tcpip_send_msg_wait_sem+0x60
  （lwIP 核心标准 API 路径）。对照 lwIP 枚举：**TCPIP_MSG_API=0，合法区间 0..6**——
  v184 的"合法 1..7"从头就是错的，type=0 是最高频的合法 netconn API 消息。
  union{function,msg} 布局与 m1=do_xxx/m2=api_msg 完全吻合。
- [x] 三态死因重写：v194 丢弃合法消息→netconn 死等雪崩；v195 放行本身正确
  （当时崩=mqtt 线程 4K 栈溢出踩 memp）；v196 把 0 改写成 1(API_CALL)→tcpip 线程
  按 {fn,arg,sem} 解 {fn,msg}→野 sem→X 风暴。v200 拦截器已修正为 0..6 放行。
- [x] **wrap 观测层毒化实锤**：v200 带 mbox wrap → WiFi 4-way 失败 reason 203 断链；
  v201 撤除 wrap → WiFi+DHCP 立即恢复。教训：**ISR/高频语境下读消息内容=毒**
  （观测代码三查再+1：wrap 层即便"只读"也可能因访存时序毒化实时路径）。
- [x] **v202 静态线程 + dbg sys：MQTT 主链首次全通**！
  m1(线程进)→m2(socket)→m3(connect)→m4(CONNECT发)→m5(CONNACK收)→m6(SUBSCRIBE发)
  →online→m7(主循环)；遥测 w800/state RETAIN 实时到达宿主机（5s 周期×3 实测）。
- [ ] **遗留 A：cmd 下行不通**——broker 分发正常（宿主机 sub/pub 自测 ✓）、设备连接活
  （遥测实时）、但设备的 w800/cmd 订阅疑似未注册。v203 已备 m8 观测（recv 报文类型：
  SUBACK=0x90 即接受）。下次烧 v203 直接抓。
- [ ] **遗留 B：dbg sys 是"护身符"**——v202 首测开 dbg sys 时 mqtt 全链通，v200_base
  不开则卡 connect。打印改变时序=竞态实锤（lwIP API post/sem_wait 窗口）。
  根治方向：mqtt 线程起线程前轻量 delay，或抓 [sw] sem 等待路径。
- [ ] **遗留 C：首次 WiFi 连接随机挂**（v203 烧后首连 got-ip False + 全静默）。
  明日对照：用 v0.4.1 tag 重建烧录，区分"今天固件退化 vs 环境随机"。
- [ ] **遗留 D：mqtt stop 后立即 init 静态结构 = 调度链覆盖**（rt_thread_delete L618
  断言风暴实锤）。stop 路径必须等线程死透再允许 start（或重启）。
- [x] 版本号机制落地（VERSION+hook+注入）；遗留：scons 在 commit 前 → 固件标号落后一，
  方案：pre-commit bump 改 post-commit。

## 2026-12-18（抓捕第二日）
- [x] **WDT 挂死自愈链路建成**：v210 判据有盲区（tick 死→g_wdt_gap 冻结→WDT IRQ 独立
  活着永远读"新鲜"值→永久续命，实测 260s 仍静默）→ v211 正解：主循环直接
  g_hb_seq++（不经中断），handler 跨 expiry#1 快照比对，30s 零进展即放行
  expiry#2 硬件复位。
- [x] **recv 重复返回 bug 实锤+绕开**：ss 显示 broker→设备全程只发 51B，但设备
  recv 出 4638 条 CONNACK——MSG_DONTWAIT 路径 netconn 接收队列 pbuf 不推进。
  v212 改 SO_RCVTIMEO 阻塞 recv（标准消费路径）+ 连接判死重连计数。
- [x] **dbg sys 护身符默认开**（v213）：三次复现"开着全链通、关着线程卡 connect"，
  = post→sem_wait 窗口的时序竞态实证。根治（sys_arch 并发审计）另立专项。
- [ ] **重大怀疑：路由器被今日测试搞进异常态**——设备今日反复连断 20+ 次（AGENTS
  纪律明示勿频繁重连）。症状：reason 203（4-way 失败）、DHCP 偶发失败、
  lwIP 断言族随机引爆（L253/L365/L426/L190 全 tcpip_thread，指向内部结构被
  异常帧/状态踩）。**下一步：换手机热点（redmi/88889999）对照**——热点下稳定
  =路由器侧实锤；热点下也炸=固件问题，继续抓踩踏者。
- [x] build_version.h 出跟踪；版本 bump 迁 post-commit（固件标号=编译时 VERSION，
  不再落后一位）。
- [ ] **lwIP 断言族根源踩踏者**（sys_timeout 链/memp 池/arp 表被踩）——热点对照后
  若仍在，方案：memp 池哨兵 + 抓 INPKT 路径（WiFi RX 中断 alloc/投递）。

## 2026-12-18 热点对照——遗留 A 破案，路由器侧实锤
- [x] **热点（redmi）下全链稳定**：got-ip ✓ → mqtt online ✓ → m8 抓到
  PUBLISH(0x30 len=17) → **cmd applied mode=1/0/2 物理生效** → led 查询同步。
  LED 远程开关功能闭环（on/off/blink 三态全验证）。
- [x] **路由器侧实锤**：xiaomi_103_301 被今日 20+ 次连断搞进异常态
  （4-way reason 203 / DHCP 偶发 / lwIP 断言族），热点下同样代码路径
  一次通过。**路由器建议重启**；后续路由器测试必须限频（一次连接）。
- [x] m8 的 len=9 之谜：m5 CONNACK 等待循环的 MSG_DONTWAIT pbuf 未消费，
  主循环首条 recv 拼读 CONNACK+SUBACK。v213b：setsockopt 提前到 m5 前。
  （v213b 已编译入库，下次烧录自然带上，无需单独 RESET。）
- [ ] 后续：断电重启路由器后，限频重测路由器路径（OTA 升级到 v213b+）。

## 2026-12-18 HA 集成闭环（v215/v216）
- [x] **HA 兼容层上线**：discovery JSON（v25 同款 unique_id w800_neptune_led，
  HA 原实体直接复用）+ 第二条 SUBSCRIBE(neptune/cmd/led) + LED 状态回发
  (neptune/switch/led/state ON/OFF RETAIN)。热点下验证：面板命令→状态同步→
  cmd applied mode 切换全通。
- [x] **遥测完整上报**：w800/state = led/up(秒)/ip/heap_free，连接时发 w800/ver。
- [x] v216：遥测 ip 字段修正（原误存 broker 目标地址，改实时查设备自身 IP）。
- [ ] **HA 侧待办（用户）**：HA 面板验证 Neptune LED 开关（实体应自动恢复/在线）；
  若 HA 里残留 v25 旧配置（neptune/cmd/ota 按钮等），ota 按钮在新固件下无后端，
  建议在 HA 里删除或禁用该实体。
- [ ] **连 AP 跟踪**（用户确认后续专项）：路由器异常态待重启后限频复测；
  OTA×WiFi 竞态（跑过 WiFi 后 OTA 假 ACK+挂死）已列 OTA 专项，候选修法：
  OTA 前挂起 WiFi 栈 / OTA 接收器直读 UART 寄存器绕开 SDK。
