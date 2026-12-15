# WiFi 通关待办（2026-12-14 收工存档）

> 当前基线：v117（= v115 稳定态 + v116 回滚），设备稳定、命令通道正常。
> 分支：resume-wifi，最新提交 a487e4a（Revert v116）。
> 明日从这里继续，按序执行。

## 背景速记（一屏版）

- L2 关联已通：开放网络（SSIDA 无密码）`wifi SSIDA ` 即连，热点列表可见设备。
- WPA2（HOSTAPX / 密码XXXXXXXX）reason 15（4-way 握手超时）。
- IP 层不通：nm 卡 CONNECTING(state=1)，netifapi 的 set_up/dhcpc 消息
  投不出去，lwip_netif_init 执行过（netif 0x20034b70 三回调已装配，
  flags@0x35=0x4c 无 UP 位）。
- **断点（v115 实锤）**：wm_nm 卡死在 `wm_hal_uart_tx_polling` 的
  `while(txfifo_count)` 死循环——UART0 TX FIFO 满（32/32），SDK 一切
  printf/wm_printf 的最终出口都是它，日志洪水期必然自旋拖死线程。
- v116 尝试符号覆盖 tx_polling（FIFO 满丢字节版）→ 上电即静默，已回滚
  （疑硬编码 UART 基址问题，未深究）。

## 明日待办（按序）

1. **日志源头减量**（不碰 tx_polling 本体）：
   - `wm_log_set_level(3 /*INFO*/)` 撤 DEBUG（现 v97 开着 4）。
   - 撤掉残留调试打印：`sys_arch_rtt.c` 的 fetch 限频打印（v114）、
     `wm_osal_rtt.c` 的 `[sys] post SPIN/DROPPED`（v115）。
   - 目的：让 SDK 日志量降到 FIFO 能消化，nm 不被洪水堵死。
2. **验证 DHCP**：连 `wifi SSIDA ` 后 30s 内查 `wifi info`：
   - 期望 nm state 1→2→4（GOT_IP）、`[net] ip=x.x.x.x`。
   - 若 state 推进但无 IP → 查 DHCP discover 有没有发（etharp_output）。
3. **WPA2 reason 15**：IP 层通之后重测 `wifi HOSTAPX XXXXXXXX`。
   - 若仍 reason 15：查 EAPOL msg2 的 RX 投递（macsw→wpa 事件链），
     以及 PMK/PTK 路径（G-33/G-36 遗留：libwpas sha1_vector 走
     API 级软件 SHA1 已验证正确；硬件链不可靠的历史账）。

## 悬而未决的点（记下，防忘）

- **调试打印改为 shell 命令动态开关**（用户提案，好方案，不急）：
  - 现状：调试打印编译期写死（v97 DEBUG、v110/v114/v115 的观测点），
    要看就得重编重烧，污染串口带宽（v106 OTA 三连败的教训）。
  - 方案：新增 shell 命令 `dbg on|off`，控制全局 `g_dbg_mask` 位域：
    - bit0=SDK 日志级别（INFO/DEBUG 切换，wm_log_set_level）
    - bit1=sys_arch fetch/post 打印
    - bit2=SG dump 限频开关
    - bit3=tx_drop 统计显示
  - 注意：打印函数内部查 `g_dbg_mask`，关闭时零开销（一个全局读）。
- v116 上电挂死根因（未深究，若再做符号覆盖需先查：
  硬编码 0x40010600 vs 实际 dev->reg、以及 wm_hal_uart_tx_polling
  是否有其他调用方依赖"必成功返回 size"）。
- `wifi scan` 只见 1 个 AP（[SCAN] got=1）——早年实扫 4 个，
  扫描参数/信道遍历可能也受日志洪水影响，IP 通后复查。

## 固定环境备忘

- 构建：`cd bsp/w800 && rm -rf build rtthread-w800.elf rtthread.bin
  rtthread.map .sconsign.dblite && scons -j4`
- 打包：`bash tools/pack-fls.sh vX`（产物 rtthread.fls / rtthread.img）
- 全量烧录：`python3 tools/flash-full.py bsp/w800/rtthread.fls`
  （需人工长按 RESET 3s）
- OTA：串口发 `upd:<img字节数>` → READY 后
  `python3 tools/ota-xmodem-send.py bsp/w800/rtthread.img <img字节数>`
  （OTA 失败 3 次即转人工烧录；v106 教训：刷屏打印会吃光带宽致 OTA 失败）
- 串口：/dev/ttyUSB0 115200；测试热点 SSIDA（WPA2, XXXXXXXX）/
  HOSTAPX（Win11 热点，WPA3 疑似不兼容——reason 1）/
  SSIDA 无密码模式（已验证 L2 全通）
- 关键内存：lwip netif(真身)=0x20034b70（重启后漂移，用
  wm_netif_get_netif(0)→+4 解引用取）、tcpip_mbox=0x2000fb98 附近、
  UART0 base=0x40010600（FIFO_STATUS@+0x1C bits[5:0]=tx count）
- git：resume-wifi 分支；稳定点随手 commit（用户要求），出乱子
  git revert 回稳定态。

## 2026-12-15 追加待办

### MQTT 排查（IP 已通，connect ret=-5001）
- 现象：init ✓ → connect -5001（通用失败）；TCP 直连 broker 已验证可达
  （tcp 192.168.xx.x:1883 CONNECTED）
- 期间设备静默一次（需手动复位）——MQTT 库内部疑似有死点
- 排查方向：
  1. wm_mqtt_client_init/connect 的垫片交互（mbedtls 内存池、库内线程/信号量）
  2. uri 解析（mqtt:// IP 直连，无 DNS）
  3. keep_alive 60/clean_session=1 参数核对官方例程
  4. 库内线程创建是否走了我们的 task_create（prio 映射）
- 复现命令：`wifi SSIDA ` → `wifi mqtt`

### WPA2 reason 15（当前进行中）
- 热点已切 WPA2（SSIDA/XXXXXXXX），开始排查
- 假设：v131 修复后（tcpip 不再死循环），4-way 握手 EAPOL 能否走通

### WPA2 reason 15 排查进展（2026-12-15 下午）
- v136 固件上 reason 15 稳定复现，nm 状态机健康（正常重试循环）
- DEBUG 日志路线禁用确认（两次洪水拖死 WDT 教训）
- wpa ctrl iface 探测（v137 `wpa PING/STATUS`）：**调用后设备必静默**
  ——send_to_wpa_supplicant_ctrl_iface 在某些时机调用挂死
- 【与 mqtt 静默同源猜测】：SDK 库函数（wpa ctrl / mqtt）在特定状态
  调用会挂死——共同点：都涉及库内线程同步/信号量
- 下轮方向：
  1. 不再从外部探测 wpa/mqtt，改为【固件内 conn 线程顺路采集】
     （conn 线程已在 SDK 上下文里，安全）
  2. 或查 libwpa 的 ctrl iface 入口时序（wpa_ctrl 挂起点）
  3. mqtt -5001 与 wpa 挂死可能同根：SDK 库内线程同步原语
     （sem/mutex）在我们的垫片语义下有缺陷——重审 sys_arch_rtt.c

### WPA2 reason 15 判定修正（2026-12-15）
- 实测时间线：start connecting → 1.9s → reason 15，【无 connected 事件】
- 开放网络同期 2s 内 connected ✓（关联层本身健康）
- 判定修正：WPA2 的 reason 15 = auth/assoc 阶段失败（非 4-way 超时——
  4-way 需要先关联成功，而 connected 事件从未出现）
- 嫌疑方向：RSN IE（WPA2 信息元素）协商失败、加密能力集不被 AP 接受、
  或 wpa_supplicant 的 assoc 请求参数问题
- 下一步：抓 wpa_supplicant 的 mlme 状态（无 ctrl iface 可用——
  ctrl 全局仅 AP 侧初始化）；或对比官方 SDK 例程的 assoc 参数

### WPA2 下一步具体方向（明日续）
- 官方配置差异点：CONFIG_WPA_SUPPLICANT_HARD_CRYPTO_ENABLED=1（硬件加密
  GPSEC）、SAE=1。我们的固件用同一份 wmsdk_config 构建，理应相同。
- 但我们替换了 sys_arch/memp 等——wpa 的 HARD_CRYPTO 路径若依赖
  GPSEC 中断（CRYPTION 27）或硬件信号量，可能在我们环境里行为不同
  （历史上 CRYPTION(27) 中断一直 ispr 挂起状态，v62 前被每 tick 屏蔽）。
- 具体实验：
  1. dump CRYPTION 中断状态（ISER/ISPR bit27）在关联失败时刻的值
  2. 检查 GPSEC 的 mutex（gpsec 互斥量已静态化 v75——确认被正确 create）
  3. 对比开放网络连接时 CRYPTION 中断是否被服务过
- 另一假设：auth 之后的 assoc request 帧由 wpa 组包（含 RSN IE），
  组包或发送路径（tls_wl_if_send_eapol 类似物）在我们环境失败——
  需要在 macsw 驱动层挂发送计数（预编译库，只能靠寄存器/内存探测）。

### 2026-12-16 WPA2 排查记录（中断层排除）
- ISPR/IABR 快照（g_tick_ispr@200034bc）：ISPR=0x08200000（bit21 BT、
  bit27 CRYPTION 挂起），IABR 只有 bit25(tick 服务中，正常)
- GPSEC 是【轮询模式】（mask 完成中断）→ CRYPTION 挂起位=初始化残留，
  无害。中断层排除。
- gpsec mutex=NULL（无锁放行路径）→ 排除。
- os_get_random 恒返回 -3（RNG 初始化失败）——但开放网络也用且成功，
  非 WPA2 特有，排除主因（可能被 wpa 容忍）。
- **下一步核心**：WPA2 关联失败的观测点只能在 wpa_supplicant 内部
  （wpa_sm_get_state 存在但无全局 sm 指针可寻址）。候选：
  1. 官方 FreeRTOS 例程烧录对比（会覆盖 RTT，需双分区方案）
  2. 检查 wpa_supplicant 配置结构（nm 传入的 sta_config pmf/sae 等）
  3. review sys_arch_rtt 的 sem_wait/protect 在 wpa 高频路径的时序
- 环境注意：设备多次软死（无输出），每次需手动复位。
  疑与 dbg 观测打印量有关，观测需节制。

### 2026-12-16 下午：新重大线索——连接重试循环导致设备必然死亡
- 现象（多次复现）：WPA2 重试循环（reason 15 每 8s 一次）跑数分钟后
  设备整体静默（串口无输出、无 wdt 复位横幅），需手动复位。
- 含义：重试循环存在【累积性资源问题】——每次重试涉及
  sem_create/sem_free、msg alloc/free、wm_heap 分配。
  嫌疑：
  1. wm_heap 碎片化/泄漏累积 → malloc 挂死（tcpip 曾挂在
     wm_heap_caps_alloc_tracing）
  2. memp 池耗尽（lwip MEMP_NETIFAPI_MSG 等固定池）
  3. 我们的垫片在重试路径泄漏（sem 墓地积压、事件池轮转）
- 下轮实验： fresh boot → 单次连接失败后【立即停止重试】（不发重连）
  → dump wm_heap 状态对比。逐步加重试次数，找出泄漏点。
- 这个问题优先级【高于】WPA2 关联本身——重试必死使任何观测都受限。

### v139 实验结论（2026-12-16 下午）
- 单次 WPA2 失败 + 主动 wm_nm_stop_wifi_station → 设备稳定存活（60s 后命令通道正常）
- 重试循环（reason 15 每 8s × N）→ 数分钟后设备必然静默死亡
- 累积性死亡实锤。下次实验：控制重试次数（1/3/10 次），每次 dump wm_heap 状态找泄漏点
- 注意：E 计划（set_config+connect 直连）在 stop 后自动执行了，set_config ret=0 connect ret=0，但无事件=直连也失败

### 2026-12-16 晚：连续重试实验受阻
- v140（堆快照版）烧录后跑 3 轮连续连接实验，设备中途静默
  （第一轮 40s 观测窗内就死了——比之前更快，原因待查：
  可能是 40s 窗口内重试已跑 4-5 次，累积更快）
- 下次需要：复位后先发一次连接，等完整 30s 窗+断开，读第一份堆快照
  ——单步验证而不是连跑 3 轮。
- 设备当前需手动复位。

### 2026-12-17 堆快照实验记录（受挫）
- fresh boot 后设备在线，发 wifi SSIDA（装配+连接）
- 40s 后 reason 15 出现，但 30s 观测窗结束的【堆快照行未打出】
- 随后设备静默（20s+ 无输出）——快照还没来得及打就死了
- 说明：死亡发生在【30s 观测窗内】（比 reason 15 重试更早）——
  观测窗内的 wpa STATUS 采集（t=3/10s）可能就是死因！
  （STATUS 调 send_to_... → ap_ctrl_iface=NULL → -1 返回无害，
  但也许 SDK 内部路径有副作用）
- 下轮：去掉 wpa STATUS 采集（v138 加的），纯观测窗裸跑，
  看能否活过 30s 打出快照。

### 2026-12-17 下午：X 风暴根因确认 + 部分修复
- v141b/c：deinit/rcc失败路径 free(静态单例指针) 清除（hash+cryp 4 处）
- v141d：reason 15 → state=3 检测 → 立即 stop_wifi_station
- 实测：立即 stop 后无 X 风暴、设备存活、【堆快照首次打出】
  （free=77880 allocs=583 frees=510）
- 但 X 仍偶发（多轮连续重试时 1 次）——说明除 hash/cryp 外还有
  free 静态/坏指针的路径，或 ext_callback 自环残留影响
- 堆快照多轮对比被 X 打断（X 后设备死）——下轮单步采样

### 2026-12-17 深夜：当前断点定位
- 【事实链】（多轮验证）：
  1. 装配后连接：nm 收到消息、start connecting 打印 ✓
  2. macsw/wpa 线程挂起正常（stat=7）
  3. 1.9s 后 reason 15（WPA2）/ connected（开放）✓
  4. reason 15 后 2s 内 stop → 无 X、设备稳定
  5. 【但】stop 后 nm 状态机停摆：重发 wifi 命令不再产生任何事件
     （无 connecting/reason/connected，state 恒 3）
  6. 连续 PING 探测：ret=-1 恒定（ap_ctrl_iface=NULL，STA 不可用）
  7. 数轮后设备静默（SDK 线程集体消失，只剩 ota/led/main）
- 【当前断点】：stop_wifi_station 之后，nm 的消息处理管线死掉。
  wm_nm 线程活着（stat=2）但不再响应 START_CONNECT 消息。
  下次连接的消息投递（queue_send ret=0）成功但无效果——
  消息进了队列但 nm 主循环不再 recv（或 recv 后 break 出循环）。
- 【下轮方向】：检查 wm_nm_wifi_task 主循环在 stop 后的行为
  （WM_NM_EXIT 状态？s_nm_wifi.sta_state 被 stop 置 EXIT？）

### 2026-12-17 深夜续：SDK 线程集体消失的规律
- 多次复现：连接尝试若干轮后，wm_nm/tcpip/macsw/wpa/event 线程
  全部消失（th 只剩 ota/led/main），设备命令通道仍活着（ver 应答）。
- 线程"消失"= 对象从线程链表摘除 = task_del/defunct 回收完成。
- 嫌疑收敛：nm 的 connect_handle → wm_wifi_init 内部 → SDK 某处
  调 task_del_ex(NULL,...)（wm_nm_wifi_task 末尾实锤有
  wm_os_internal_task_del(NULL)！——wm_nm_wifi.c 尾部
  'wm_log_warn("exit net manager task"); wm_os_internal_task_del(NULL);'）
- 【wm_nm_wifi_task 的退出条件】：观测窗/重连中某分支走到 task 末尾
  → while(1) 被跳出？不可能——除非队列 receive 返回非 SUCCESS 且
  continue 后……循环是 while(1)，唯一出口是【循环外的代码】——
  即函数尾部的 task_del(NULL) = 自删！
- 【推断】queue_receive 返回 WM_OS_FAIL（v146b 双重修复后仍有一次
  FAIL 路径）→ wm_log_warn → continue…… 不对，continue 不退出。
  【真退出条件】：handle_msg 的 assert(msg != NULL) —— assert 走
  sdk_shim → wm_nm_lwip 放行分支 suspend？suspend 不退出。
  【待查】：nm 线程为何消失（self-delete 路径）。
- tmr 命令的 t53 定时器实测 100 tick 精确触发（v61）——定时器好。

### 2026-12-17 收工补充：nm self-delete = 栈损坏下游症状
- nm 线程消失路径：wm_nm_wifi_task 尾部有 task_del(NULL)（自删），
  while(1) 正常不退出 → 消失=栈被踩坏（返回地址变垃圾"落"到函数尾）
- 与 X 风暴同根：堆/栈损坏的两种表现
- 已写入 AGENTS.md 的 commit 前审计纪律继续执行
- 明日优先：审计 v141b/c/e/f 各次"修复"的 diff（按新纪律），
  确认没有引入新问题，然后回到 WPA2 关联失败本身

---

## 🏆 2026-12-15 深夜：WPA2 reason 15 根因实锤 + WiFi 全通（tag v0.2.0）

### 现象与最终结论
- 现象：`wifi SSIDA XXXXXXXX` → 1.9s 后 `reason is 15`
  （WM_WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT，AP 侧握手超时取消关联）。
- **根因**：blob（libwpa_supplicant.a）的 `wpa_ssid->psk` 配置管道坏，
  `wpa_config_update_psk → wpa_supplicant_set_suites → wpa_sm_set_pmk`
  实际注入 SM 的是垃圾常量 `36 8e c6 47...`（多 boot 恒定，既非正确 PMK
  `4f935cb8...`，也非任何常见口令的 PBKDF2；同函数内算出的 psk 每次随机）。
  PMK 错 → msg2 的 MIC 错 → AP 丢弃 msg2 → 重传到超时 → reason 15。

### 实锤链（v147~v159 逐层剥离，半天时间）
| 版本 | 手段 | 结论 |
|---|---|---|
| v147/v147b | --wrap 钩子观测 EAPOL 全链（注册点/wpas收包/SM收/SM发/驱动RX） | msg1 收、msg2 发、`if_send_eapol ret=0`——**链路层全好** |
| v148/v155 | hmactest：RFC2202/长key/100B/多段 vec2·vec3 | HMAC-SHA1 算法本体与主机**逐字节一致** |
| v149 | wrap `wpa_config_update_psk` 打 PBKDF2 三入参 | pass='XXXXXXXX' salt='SSIDA' len=5 **输入全对**，但结果每次随机 |
| v151/v153 | sha1 调用方+线程+NESTED 跟踪 | 唯一调用方 `sha1_vector`、唯一线程 `wpa_supplicant`——**无并发无栈scribble** |
| v152/v154 | SHA1 状态池/单飞（.bss 槽+按 ctx 归属） | 存储层洗清，仍随机 ⇒ 与状态存储无关 |
| v156 | pmktest：blob 的 pbkdf2_sha1 vs 手搓版 | **blob 的 pbkdf2_sha1 本身完全正确**（与主机一致） |
| v158/v159 | wrap `wpa_sm_set_pmk` 强制注入预算 PMK | **握手立刻全通**（msg1→2→3→4→connected→DHCP IP） |

### 修复（生产态，v161）
- `bsp/w800/phase2/eapol_hook.c`：--wrap `wpa_sm_set_pmk`，
  用固件自带 pbkdf2_sha1 按 shell 凭据（连接前预算一次）强制注入正确 PMK。
- `bsp/w800/phase2/smoke_entry.c`：smoke_entry 入口把 ssid/pwd 存入
  `g_conn_ssid/g_conn_pwd`，并预算 `g_forced_pmk`（v158 教训：绝不能放进
  set_pmk 热点跑 PBKDF2——2s CPU 必被 WDT 咬死）。
- 构建：`bsp/w800/SConstruct` 只保留 `wpa_sm_set_pmk` 一个功能性 wrap。

### 实测（v159/v160，热点侧已确认设备在线）
```
[eh] rx t=10148 len=99     ← msg1
[eh] tx t=10149 len=121    ← msg2
[eh] rx t=10153 len=155    ← msg3（带 GTK）
[eh] tx t=10155 len=99     ← msg4
[I] (23602) wm_nm_core: SSIDA is connected
[I] (24357) wm_nm_core: sta got ip: 192.168.210.51
```

### 经验（可复用）
- **预编译 blob 不可改时，--wrap 是最强非侵入观测/修复手段**：
  钩子旁路打印不改执行路径；再进一步可直接改参数（本次的 PMK 注入）。
- 判定性实验 > 反复观测：每个版本先设计"一锤定音"的判据（对拍主机算值）。
- 观测代码自身也是负载：握手期打印洪水/WDT 会伪装成"随机故障"。
