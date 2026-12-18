# WiFi 专项待办（2026-12-18 清理：已修复项删除，只留未决）

> 已解决的历史见 git log（OTA×WiFi 竞态=v252、PMK wrap、WPA2 reason15 等）
> 及 `WIFI.md` / `bsp/w800/README.md`。
> 本文件只保留**未解决的专项 + 仍生效的硬结论**。

**当前基线**（v284 在跑）：autostart 已关（本地 wifi_config.h
WIFI_CFG_AUTOSTART=0，gitignored）；设备需手动 `wifi connect` 才联网；
`wifi stop` 已禁用（断开链=死机，见专项一）；MQTT 手动 `mqtt <ip> <port>`。

---

## 专项一：lwIP 断言族 + 连接后延迟死（未决，唯一主线）

**现象**：L253(tcpip_handle_msg)/L365(memp_free 对齐)/L426(etharp 表)/
L190(sys_timeout 链)/L753(pbuf_free ref==0) 全部在 tcpip_thread，
lwIP 内部结构被踩。路由器下频发，热点下零复现。连上后 ~14s 延迟死
（X 风暴）多次现形。用户实测 "测试几次没复现，不知道什么条件复现"。

### 已排除（v231~v251，勿重查）
- RX 驱动 priv（wif+0x94）被改；INPKT 消息在队列中被改；IPC 下毒竞态；
  IRQ 栈 4K 溢出（扩 8K 照旧）；watchdog/OTA 无关；IPv6 RA（根本没开）。
- heap 块哨兵宏（改 wm_heap_block_t 布局）→ 与 libwm_heap.a 布局混编
  → dt/nvs 全挂，**堆库混编下块哨兵不可行**（v250）。
- **ft 区射频参数丢失是阻塞项**（v280 证伪，见专项三）。

### ✅ 实锤的破坏窗口
tcpip 线程「sys_arch_mbox_fetch 返回 → tcpip_thread_handle_msg 间接调用
input_fn」微秒级路径，参数寄存器/消息字段被改成小值（疑似 ARP hlen）。
RX 流量越大越易发。破坏形态 = **野数据覆盖 TCB/临界区栈**：
- 死后现场所有线程 stat=4/7（非法组合，RT 合法只有 1/2/4/8/16）+ sp 指向
  全 0xdeadbeef 未写区（RTT 栈填充值）= sp 字段是野值，TCB 全被同一
  野数据覆盖；ota/led 栈 used=82/28 = 空栈、g_hb_seq 20s 无进展。
- 0x0800f516 = `rt_hw_interrupt_enable` 的 `jmp r15`（函数仅 2 指令，
  反汇编实锤）——所有线程 ctx[0] 同此值 = 统一硬异常帧，非各自挂起现场。

### 延迟死的死法链（2026-12-18 深夜 wdt_watch 首个完整现场）
ota 永挂 20.2s 不喂心跳 → tick 仍在跑（非关中断）→ 全线程 TCB 被野数据
覆盖 → idle/tshell/rfk 被误删 → `rt_thread_delete L619` 断言风暴 →
**崩到硬件层**：X 风暴 sp=0xfff 后时钟/总线/WDT 计数器同停，expiry#2
不复位，60s+ 完全死寂 → **人工 RESET 是唯一救活手段**。
恢复后自动连接/MQTT 全正常，直到下次发作（时间不定，几分钟~几小时）。

### 排查口诀（用户向）
HA/MQTT 无反应 → `mosquitto_sub -h 127.0.0.1 -t w800/state -v` 看
`up=` 值是否刷新 → 不涨 = 设备延迟死中 → 按 RESET。

### 断开链 = 触发器（v276 已禁 wifi stop）
任何断开（stop/disconnect/deinit）都不安全：stop 后重建 connect 卡
CONNECTING 2min 不自愈 / 静置直接 X 风暴 / wpa 退出链卡死（L257 nm
queue=NULL）。**保持连接或整机重启是唯一姿势。**

### 2026-12-18 晚·确定性复现开关（用户提供）
**开 MQTT autostart → 过一会 → L426 断言 → 设备挂**（用户实测稳定复现）。
本轮实验目标：v279 taunt 巡检器（v284 固件已在位，此前根本没上线过）
每秒抓第一个坏 TCB；v249 的 [mb!] drop 带 msg 指针+块内容 dump 同时留证。
**烧录纪律（血泪）：本地改 wifi_config.h AUTOSTART=1 → scons → pack-fls.sh
→ OTA。scons 只产 bin，不 pack 就是刷旧 img，v279~v282 四轮假失败皆因此。**

### 2026-12-18 夜·autostart 架构坏味（用户指出，待重构）
WiFi autostart 现在塞在 ota_entry 主循环里**同步调 smoke_entry（阻塞 2-3s）**：
① OTA xmodem 传输期撞上 = ota 线程被占 → RX FIFO 溢出丢字节（正是
   专项二 v252 修过的竞态，从同线程内部又被撕开）；
② 职责耦合：传输器/解释器 vs 连接装配互相绑架；
③ 实锤关联：RESET→boot→autost 8s 后置请求→ota 线程 smoke 阻塞→连上
   →L426 发作，与 OTA 传输窗口（~22s）正好重叠 = OTA 两次卡 ~100KB。
正解：autost 只置请求标志，**连接执行下沉到 conn 专属线程**
（v270 conn_thread_spawn 现成通道），ota 线程回归纯命令/OTA。

### 2026-12-18 夜·v282 固件 OTA 切换失败（待查）
v282 crit_hold_scan 之后的 bin（464796B）**OTA/ flash-full 都切不过去**：
OTA 传完+自搬+复位后仍跑旧 app（ver=v287）；flash-full 同样假成功。
v281 的 bin（464368B）OTA 是成功的。嫌疑：①v282 boot 即挂→BootROM
回退；②img 体积/头新阈值。下次实验：减法（crit_hold_scan 摘掉调用单独
编）验证是否运行时副作用；**注意全程用 OTA 通道+RESET 后等 60s 再传**。

### 2026-12-18 深夜·双死法实锤（v293~v295，本轮最高价值）

**v293 破案**：SDK/lwIP 的 assert 走 `__assert_fail`（sdk_shim.c 自实现），
**不过 RTT 的 rt_assert_hook**——v283 把 af! 加在 wm_osal_rtt 的 hook 里，
lwIP 族断言根本不过它，三次落空。af! 移至 __assert_fail（suspend 前）。

**L426 断言语义实锤**（SDK 源码 etharp.c）：
`LWIP_ASSERT("netif->hwaddr_len == ETH_HWADDR_LEN", netif->hwaddr_len == ETH_HWADDR_LEN)`
= **netif 结构体的 hwaddr_len 字段被踩成非 6**（非 lwIP bug，是内存踩踏）。

**af! 第一现场（v293 抓到一次）**：thread=tcpip stat=3(RUNNING)
sp=0x20193d0（栈内合法）、ctx q[4]=0x6 与"hwaddr_len 应为 6"对照。

**第二条死法（v295 抓到）**：X 0000 硬异常，PC=0x08200000（flash 空区）
= 野函数指针跳飞（某结构函数指针字段被踩）。同发生在 got ip 后
1~2 分钟内。**两条死法（L426 suspend / X 0000 野跳）同源：连接成功后
rx 路径把 netif/堆/函数指针写花**。

**netifdump 现场**：`wm_netif_get_netif(0)` 多次返回 NULL —— netif 结构
已毁 or 该 API 路径在本移植不稳；netif 哨兵（v295）因 NULL 直接失明，
**哨兵需改"内存扫描找 02:42:57 MAC 模式"路线**（下一轮）。

**烧录链路已全通（重要）**：fuser -k /dev/ttyUSB0 清端口（野采集器）+
flash-full 全片连续可靠（v292/v294/v295 三连）；**"device disconnected"
SerialException 的真面目=目标死机→CH343 USB 重连**（不是端口被占，
过去 5 次误判）。OTA 仍需 RESET 后静置窗（半假活态传必断）。

### 2026-12-19·v302 旧固件第二现场（v305 复现后对照用）
**mqttctl stack overflow 实锤**（[E/kernel.sched]）= 分断言族总根源判据
（m8+遥测JSON 深路径踩堆）→ v305 修（8K→16K）。
**L1661 dhcp_parse_reply 新路径**（旧固件 v302 现场）：
ethernet_input→ip4_frag→ip4_input→udp_input→dhcp_parse_reply，
LWIP_ASSERT("check decode_idx" dhcp.c:1661) = dhcp 结构 option 索引越界；
同场 netif IP 字段全 0（连接协商态 or 被清）+ mbox 野值 **msg=0x10540000
第二次同值**（固定野常量，二进制内搜不到=不是代码常量）+[ng] netif=6。
**判别（v305 刷后）**：16K 修完 L1661/dhcp 也消失 ⇒ 全族同根（堆踩）；
仍现 ⇒ 第二踩踏源（DHCP/UDP 路径）需单独挖。

### 2026-12-18 深夜·调用链实锤 + L426 机制定案（v297 af! 深 dump）

**320B 深 dump 首次拿到完整调用链**（addr2line 全解，栈新→旧）：
```
tcpip_thread(entry=0x08058fbc)
→ ethernet_input(ethernet.c:207)
  → etharp_input(etharp.c:699)                    ← ARP 分支
    → etharp_update_arp_entry(etharp.c:432)        ← L426 断点(hwaddr_len!=6)
```
**域定界（nm/readelf 实锤）**：.text=0x0800f400~0x08067f10，其外皆
rodata（ctx 前 16 字里的 0x0807xxxx 全是常量指针，不是返回地址；
v296 修：真实 SP 必须内联汇编，thread->sp 是上次切出的陈旧值）。

**netif 来源链（SDK 源码实锤）**：
`wm_netif_set_input_lwip` → `set_sta_rx_data_callback(wm_lwip_input,
netif->netif)`（RX priv = lwip netif*）→ RX → `netif->input(p,netif)`
→ tcpip_input。**⇒ L426 断言的 netif 就是 RX 注册时的 priv**。

**机制定案**：delif/free 旧 netif 与 RX 回调 priv 的生命周期竞态——旧
priv 成野指针进 etharp_update → hwaddr_len 野。wm_nm_core 的
disconnect_handle【每次断线都 delif+reconnect(1s)】（连接成功后
link 抖动/deauth/DHCP 续约都会触发）= "保持连接也死"的真根因。
ng_rx_trampoline（v232，RX-PRIV BAD 前哨）与 ng_check（[ng] BAD in
ethernet_input/etharp_input，判定同为 hwaddr_len!=6）就是抓它的哨。

**下一轮复现关键看点**：`[ng] RX-PRIV BAD`（RX 时刻 priv 野实证）/
`[ng] BAD in ethernet_input`（etharp_update 前一刻 netif 已坏）。
若 ng 全静默而 L426 照旧 ⇒ netif 来自 INPKT mbox 路径非 RX。

### 2026-12-18 夜·v281 复现实锤（推进一级）

autostart 复现路径实锤（MQTT broker=本机 1883 在跑）：
连接成功 → got ip → mqtt start [m1]~[m5] 全过 → **mqtt run=1 假活**
（遥测 up 冻结不涨 = mqttctl 卡死不 pub）+ `th tcpip_thread` 实锤：
**tcpip stat=7(RUNNING|SUSPEND) sp in 栈内，ctx[0]=0x0800f516**
（=rt_hw_interrupt_enable 的 jmp r15）= **tcpip 阻塞在临界区里**。

⇒ taunt 盲区实锤：tcpip 的 TCB 外壳全合法（stat/sp/name），坏的是
**临界区内的堆/链表结构**（mbox/memp 块）。"谁先坏"要从 TCB 层
深入到**临界区持有者**层。

### 下一步实验（按优先级）

0. **临界区持有者取证（新增，最高优）**：g_crit_enter_tick（v175 已在
   wm_osal_rtt.c 维护=进 critical 的 tick）非零且**持续 >100 tick 不
   清零** ⇒ 有线程进了 critical 没出来（全局关中断）。tick ISR 或
   wdt_watch 里检测：非零超 1s 即打【当前线程名 + sp + ctx[0..7] +
   已停留 tick 数】——持锁人现形即凶手现形。vm 判断：tcpip 阻塞点
   的 0x0800f516 与 v190/L365/L753 断言族（memp/mbox/timeout 全带
   临界区）同源，锁定 heap critical 后盯 wm_heap_patch 的 4 处
   set_critical（malloc/free 路径）的环。
1. "谁先坏"检测器 v279 已修白名单误报（v281: 新版 stat=INIT0/CLOSE1/
   READY2/RUNNING3/SUSPEND4，v280 用老语义误报锁死过）。
1. **"谁先坏"检测器（v279 已编未上线）**：wdt_watch 每秒
   rt_object_get_pointers 遍历全部线程，校验 stat 白名单 / sp∈栈区 /
   name 可打印，命中即封嘴报 name+现场。比 WDT 20s 快 20 倍，抢在死前
   抓第一个坏 TCB。**注意：v279 的 OTA 实际没刷进去（当时 scons 完直接
   刷旧 img，v283 commit 后没跑 pack-fls.sh），30min 观察期无效，需重刷。**
2. tcpip_thread_handle_msg 间接调用点前后，同一 msg 指针连续两次读
   m2 对拍（无打印，存全局，坏时 X 带出）——定性「队列指针被改 vs
   块内容被写花」。v249 的 [mb!] drop 已带 msg 指针+块内容 dump，
   复现时发日志即可。
3. 硬异常入口取证：抓异常类型+肇事 pc（bt_mark 极简，勿长格式）。
4. 网络侧抓包：复现时路由器侧是否在发异常 ARP/DHCP。

---

## 烧录通道真相（v280 新增，血泪）

- **scons 只产 rtthread.bin；OTA 用的 rtthread.img 必须 pack-fls.sh 现打**。
  v279~v282 四轮 OTA 假失败全因"scons 完直接刷旧 img"，设备一直跑旧
  固件（v278），现象伪装成"固件没生效/taunt 没抓到"。**commit 后必须
  先 pack-fls.sh 再 OTA**；`?` 的 cmds 列表是硬编码字符串，未同步时会
  误导"命令没进去"，以实际发命令回显为准。
- flash-full（fls）会假成功（多次实锤）；**OTA 通道 tools/ota-full-test.py
  可靠**。
- **两段式流程**：改代码 → scons（验证编译）→ commit（post-commit hook
  bump VERSION，commit 时构建的产物 = bump 前编号，固件 ver 以
  build_version.h 为准）→ pack-fls.sh → OTA → 发命令验证新命令存在。
- VERSION 绝不手写；commit 消息零手写版本号；烧录必预告。

## 专项三：杂项遗留（低优先级）

1. **mqtt stop 后立即 init 静态结构 = 调度链覆盖**（rt_thread_delete
   L618 断言风暴）：stop 路径需等线程死透再允许 start（或重启）。
   （ft 区 tx_gain 议题 v280 已证伪关闭：SDK 全 0xFF 是合法缺省态，
   详见 commit 6d91f72；OTA×WiFi 竞态 v252 已修复，细节见 WIFI.md。）


---

## 【2026-12-19 结案归档】专项一最终状态

**结论：腐化扇区定位完成；第一写手指认不了（SDK blob 闭源）。**

### 最终因果链（19 轮实锤闭合）

```
[第一推动，闭源内部] blob（RX/wpa 后台线程）越界写
   ↓ 判据：MQTT 从未开启污染照现（v316 用户实测）；RX 入口 priv 恒健康
     （[ng] rx# 铁证）；mbox buffer 内出现规律模式 0x6c620020/0x10 步进 3/
     0xe(=pbuf ref偏移)/0x1c(=pbuf RAM payload长) = 结构偏移赋值类写
[扇区①] tcpip mbox 消息 buffer（wm_heap 块）被写花
   → [mb!] msg=0x10540000（三次同值）、netif 字段=0x6
[扇区②] tcpip fetch 坏消息 → ethernet_input:252 free_and_return
   → pbuf_free 撞 ref=0（[pg!] BAD pbuf 现行，caller=ethernet_input:252）
   → double-free/野 free → 同一 wm_heap 块 free 链腐化（[hff#] 同址）
[扇区③] 泛化：memp 池/TCB/arp_table/netif IP 全被殃及
   → L426(hwaddr_len)/L365(memp)/L315(conn/pcb)/L1661(dhcp)/野netif=6
   → sof 野 TCB → rt_thread_delete L619 风暴 → X0000
```

### 已闭环修复（本轮项目净产出）

| 版本 | 修复 | 地位 |
|---|---|---|
| v252 | OTA×WiFi 竞态（收包提权 rt2） | ✅ 验证 |
| v276/v277 | 断开链定性：wifi stop 禁用（断开=死机） | ✅ 实锤 |
| v284 | autostart 移出 ota 线程（conn 专属线程承接）+ AUTOSTART 死宏修复 | ✅ |
| v297/v298 | af! 肇现场取证（__assert_fail + 真 SP 内联汇编）+ ng 观测层恢复上线 | ✅ |
| v302/v305 | L315 conn/pcb 竞态修（SO_LINGER RST）+ 16K 栈实验（否决回滚） | ✅ |
| v306 | **mqttctl 8K 栈溢出根治**（静态化出栈 ~650B，overflow 消失实证） | ✅ |
| v303/v307/v308/v309 | 野 netif 五路径拦截（BAD-WILD 丢包，系统不再 X 风暴） | ✅ |
| v310 | etharp_update wrap（L426 断言前收网） | ✅ |
| v316 | **pbuf_guard**（free 时 header 体检，现行抓拍：块址+字段+caller） | ✅ |

### 稳定现状（可日常使用）

- ng 拦截 + [pg!]/[hff!] 保命：系统遇污染**丢包不死机**，WiFi/MQTT/HA 照常
- 极端情况：WDT 30s 自复位 → 自动重连恢复
- MQTT autostart 可选开（本地 wifi_config.h WIFI_CFG_AUTOSTART）

### 根治路径（需外部条件，非本移植层能解）

1. **SDK blob 源码级定位**：拿到 libxt804.a/libmacsw.a 对应源码 or 官方
   mark（写者在其 RX/wpa 后台线程；本移植层所有旁路手段已用尽）
2. **替代 SDK**：换不开源 blob 的 Wi-Fi 方案（工作量大）
3. **隔离性规避**：若日后某功能可裁（如 HA discovery/scan），裁掉可缩小
   腐化面

### 归档说明

本文件至此封存。后续重新开挖时：先看 §专项一 的"下一步实验"与本节最终链；
观测层代码（netif_guard/mbox_post_hook/pbuf_guard/eapol_hook）全部在位，
`git log --oneline` 可追溯每轮改动的动机与判据。
