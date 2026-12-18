# WiFi 专项待办（2026-12-18 整理）

> 已解决的历史（WPA2 reason15 / AP 崩溃 / MQTT / OTA 链路 / HA 集成等）
> 见 `WIFI.md`（功能交付文档）与 `bsp/w800/README.md`（BSP 踩坑档案）、git log。
> 本文件只保留**未解决的专项**。

---

## 专项一：lwIP 断言族根源踩踏者

**现状**：L253(tcpip_handle_msg)/L365(memp_free 对齐)/L426(etharp_arp表)/
L190(sys_timeout 链)/L753(pbuf_free ref==0) 全部在 tcpip_thread，
指向 lwIP 内部结构被踩。热点下零复现，路由器下频发。

**v231~v248 十八轮取证结论（2026-12-17 深夜，下轮勿重查）**：
- ✅已排除：RX 驱动 priv（wif+0x94）被改（蹦床全程 priv 正确）；
  INPKT 消息在队列中被改（fetch 净检全过）；IPC 下毒竞态（撤毒后照旧）；
  IRQ 栈 4K 溢出（扩 8K 照旧）；watchdog/OTA 无关。
- ✅实锤：破坏窗口在 tcpip 线程「sys_arch_mbox_fetch 返回 →
  tcpip_thread_handle_msg 间接调用 input_fn」的微秒级路径，
  参数寄存器/消息字段被改成小值（如 6，疑似 ARP hlen 字段值）。
  RX 流量越大越易发（路由器广播 ARP 多）。
- ⚠️观测层教训（自伤三次，不再重犯）：
  ① arm 哨兵写栈底=踩活动栈帧（线程已 startup）；
  ② idle(512B 栈) 里 rt_kprintf 长格式=栈溢出，格式串内容写进 .bss
     （被踩内容里的 "[ng]"/"[sys]" 是诊断自己的栈残留，非真凶）；
  ③ IPC 删后写 type 墓碑=free 后竞态写复用块。
- ✅已保留的净改善（v247/v248）：打印量全静音后 stop/重连/二次 got ip
  曾全通（时序敏感，打印本身是干扰源之一）；退役 netif 的残留 INPKT
  在 fetch 端拦截（g_retire_drop，针对 L753/L426 的 stop 场景）；
  bb_put 下标钳制；mbox 墓地类型校验；IRQ 栈 8192。
- ⚠️未解：首连后路由器 ARP 流量下的 L426 仍可复现（概率性）。

**连 AP 稳定性前提（用户判断 2026-12-18）：ft 区射频参数找回。
app 镜像覆盖 ft 分区（专项三·ft tx_gain 全 0xFF 同源），射频参数缺失
导致连接链路不稳（连上 14s 后掉线/X 风暴）。找回前所有连接稳定性
调优都是徒劳——专项二暂缓，优先级让位给 ft 参数。**

**2026-12-18 断开链实锤（专项二的开关找到了）**：wifi stop 触发的断开
事件链（wm_netif_delif + dhcpc stop + LOST_IP post + wm_wifi_disconnect）
实测两种死法：①断开后重建 connect 卡 CONNECTING 2min 不自愈；②静置期
直接 X 风暴死机（sp=0xfff64da0 野栈指针）。wm_wifi_deinit 更毒：wpa 退出
链卡死（task-delete 毒链）→ s_nm_wifi.queue=NULL → L257 断言风暴+复位
循环。**断开事件链就是专项二死链的触发器，保持连接=安全，断开=赌命**。
另：连接成功后 ~14s 延迟死（X 风暴 sp=0xfff…）多次现形——专项二主线。

**2026-12-18 深夜 wdt_watch 首个完整现场（v174 看守立功）**：
ota 永挂（stat=4 SUSPEND）20.2s 不喂心跳 → wdt 取证：tick 仍在跑（非关中
断），irq_off_max=20219ms=喂狗间隙；全线程栈顶返回地址同为 0x0800f516
（rt_hw_interrupt_enable+4 附近，公共卡点待查）；idle/tshell/rfk 消失 →
rt_thread_delete L619 断言风暴（idle cleanup 删野对象）。**延迟死形态：
ota 永挂 → 20s → 调度核心坏**。同场实锤：MQTT 全链路代码自证清白——
boot 后 116s 内 autostart→mqtt_ctrl_start→mqttctl→遥测(w800/state led=0
up=116)全通，延迟死把 tcpip 拖半死后 mqttctl 卡死（假活 run=1）。th 命令
known 列表旧名 mqttp/mqttc 已修为 mqttctl/conn（(none) 纯误导）。

**2026-12-18 终局观察·WDT 自愈失效**：延迟死后设备 60s+ 完全死寂（串口
0 字节、无 boot banner、无复位循环、MQTT 恒 RETAIN 旧消息）——expiry#2
硬件复位没发生，判据链（hb_seq 冻结→不喂→复位）理论上成立但硬件层已崩
（X 风暴 sp=0xfff 后时钟/总线/WDT 计数器同停），**人工复位是唯一救活手段**。
恢复流程：复位 → autostart 自动连接 → MQTT 自动起 → HA 可控（直到下次
延迟死）。**HA 无反应排查入口：先 mosquitto_sub w800/state 看遥测是否
刷新（up 值变化），不刷=设备延迟死中，复位即恢复**。

**2026-12-18 深夜·0x0800f516 解读（下一步实验锚点）**：反汇编实锤
0x0800f516 = rt_hw_interrupt_enable 的 jmp r15（函数共 2 条指令）。
现场所有线程 ctx[0..15] 完全相同（0x0800f516/0x08000340/0x20014448/...
= pc+异常psr位形+调度链表指针）且 stat=7/4 非法组合 ⇒ **不是各自挂起
现场，是同一份硬异常帧+TCB 统一被踩**。因果链：某临界区栈被踩 →
enable 恢复出坏 r15 → jmp r15 跳飞 → 硬异常(pc=0x0800f516) → 调度/
TCB 全坏 → ota 被误删(CLOSE,心跳停) → idle 也被删 → delete 断言风暴。
**头号嫌疑调用点：wm_heap_patch.c 的 4 处 set_critical（heap 临界区，
高频）——rt_exit_critical 正是 enable 的调用者**。
下一步实验：A) 硬异常入口取证（bt_mark 极简，抓异常类型+肇事 pc）；
B) th_dump 加深到 32 字+dump TCB 原始字段；C) heap critical 区间哨兵。

**v280 ft 区体检实锤（2026-12-18 下午，ftdump 命令首发）**：
ftdump 读 flash 实锤（设备分区表=pack-fls 里的 partition_table.img）：
- **ft_0 @0x0 magic=0x00000000（全 0 被覆盖清零）**
- **ft_1 @0x1000 magic=0xFFFFFFFF（全 FF 从未写过的空擦态）**
- ptab @0xE000 magic=0xA1F2F39F 有效（分区表本体没毁）
- ft@0x70000 = app 区固件文本（老注释"ft@0x70000"在现分区表里不成立）
⇒ **ft 区射频参数双副本全毁，本机无源可找回**。
**重大纠偏（driver_w800.c:375 SDK 实锤）**：`u8 def_gain[...]={0xFF};
wm_ft_get_tx_gain(def_gain); drv_cfg.tx_gain=def_gain;` —— SDK 默认就
全 0xFF，ft 无效时保持全 FF 传给 macsw="未校准用默认增益"。**全 FF 是
SDK 合法缺省态而非异常**，"ft 参数找回是专项二阻塞项"的旧判断证伪
（实测全 FF 状态下连接成功多次）。专项二延迟死需另找根因，ft 路线关闭。

**v279 TCB 踩踏实时巡检（"谁先坏"检测器）**（commit 9f3991e）：
动机：死后 th 众生相显示全线程 TCB 被同一野数据覆盖（stat=4/7 非法+
sp 指 deadbeef 未写区），无法定谁先坏。方案：wdt_watch 每秒
rt_object_get_pointers(RT_Object_Class_Thread) 遍历全部线程，校验
①stat 白名单 ②sp∈[stack_addr,stack_addr+size-64] ③name 可打印，
命中即封嘴（armed=0 防风暴）+ 打 name/stat/sp/base/sz/tcb + th_dump_all。
采的坑：vendor 新版 RT-Thread 中 thread name 在 parent 里（t->parent.
name），rt_object_get_pointers 只返回基类 rt_object_t 需强转。
当前状态：已 OTA 刷 v279，30min 观察期（/tmp/w800_taunt_live.log）。

**v249~v251 补充（同夜）**：
- [mb!] drop 实锤：tcpip mbox 里出现 type=0x7f8/2040（合法 0..6）+
  m1=0x735b03d（非堆非代码的数据碎片）= 消息块被写花实锤。
- ❌ COMPREHENSIVE 块哨兵（wm_heap_patch 的 header/tailer magic）：
  宏改变 wm_heap_block_t 布局后 libwm_heap.a 未覆盖函数按旧布局访问
  → dt/nvs 全挂 boot 即死。【堆库混编下块哨兵不可行，已回退】。
- ❌ IPv6 RA 假说：wmsdk.config 里 CONFIG_LWIP_ENABLE_IPV6 本来就没开。
- v251（回退净版）：got ip 5s 正常，首连流量下 L753(pbuf ref==0)
  仍概率复现——pbuf 生命周期/踩踏与 L426 同源。
- ✅ 留存：fetch 的 [mb!] drop 已带 msg 指针+块内容 dump（v249），
  下次复现发日志即可定性「队列指针被改 vs 块内容被写花」。

**下一步**（按优先级）：
1. 精准抓现场：在 tcpip_thread_handle_msg 间接调用点前后，用【同一个】
   msg 指针连续两次读 m2 对拍（无打印，存全局，坏时 X 带出）。
2. 查 RX 帧长度链：驱动 buf_len → pbuf_alloc 尺寸 → memcpy 累进的
   一致性（需 wrap 或补丁驱动，blob 内无源码则用网络侧抓包对照）。
3. 网络侧抓包：复现时路由器侧是否在发异常 ARP/DHCP（如超长帧）。
4. 若要做块哨兵：先彻底隔离 libwm_heap.a（patch 全套符号 + 排除重复
   成员），否则布局混编必炸（v250 教训）。

## 专项二：OTA×WiFi 竞态（✅ v252 已修复，2026-12-18）

**根因**：UART RX FIFO 仅 64B≈5.5ms 容量（115200bps），靠 ota 线程轮询
排空；ota(rt17) 低于 macsw(rt3)/wpa(rt5)/tcpip(rt9)，WiFi 活动期被持续
抢占 → 轮询间隔超 5.5ms → FIFO 溢出丢字节 → xmodem CRC 错/假 ACK。

**修复**（main.c ota_xmodem_recv）：收包期临时提权 rt=2（高于 macsw），
错误路径 goto 统一恢复 rt17，正常路径经 selfcopy→WDT 复位无需恢复。
代价：OTA 的 ~90s 内 WiFi 线程饿死掉线（竞争源消失，重启自动重连）。

**验证**：WiFi 已连 + tcpip 线程已 L365 死循环的最恶劣条件下，
464KB xmodem 零 CRC 错一次过，boot reason=5(OTA) 新固件启动。

**历史坑（勿重蹈）**：
- v217 的 g_ota_rx_lock（uart0_rx 让出 FIFO）只挡了 uart0_rx 这一个
  竞争者，挡不住 macsw/wpa/tcpip 高优线程抢占（真正主力）。
- v219 的 upd 前置 wm_nm_stop_wifi_station 会触发 nm L257 断言杀
  ota 线程（未连过 WiFi 时 nm queue 未初始化），已撤销。
- 正常路径提权后【不恢复】（selfcopy 后复位）；错误路径必须恢复，
  否则 rt2 遗留会饿死整个系统。

## 专项三：杂项遗留（低优先级）

1. **ft 区 tx_gain 全 0xFF**：app 镜像覆盖 ft 分区（0x70000），近距离无感；
   远距离/功率敏感场景第一站查这里（可 wrap `wm_ft_get_tx_gain` 填默认值）。
2. **mqtt stop 后立即 init 静态结构 = 调度链覆盖**（rt_thread_delete L618
   断言风暴）：stop 路径需等线程死透再允许 start（或重启）。目前规避：
   mqtt stop 后不要立即重新 start。
3. **blob PMK 管道正统修复**（可选）：`--wrap wpa_sm_set_pmk` 已稳，正统修法
   是查 blob 内 upd_psk 写的 wpa_ssid 实例与 set_suites 读的是否同一个。
