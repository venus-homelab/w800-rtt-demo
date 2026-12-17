# WiFi 专项待办（2026-12-18 整理）

> 已解决的历史（WPA2 reason15 / AP 崩溃 / MQTT / OTA 链路 / HA 集成等）
> 见 `WIFI.md`（功能交付文档）与 `bsp/w800/README.md`（BSP 踩坑档案）、git log。
> 本文件只保留**未解决的专项**。

---

## 专项一：连 AP 跟踪（用户确认后续跟踪）

**现状**：家庭路由器（SSID 已脱敏 `router_xxx`）被 12-17/18 的测试搞进异常态
（20+ 次反复连断）。症状：4-way reason 203、DHCP 偶发失败、lwIP 断言族
（L253/L365/L426/L190，全在 tcpip_thread）随机引爆。手机热点下同样代码
一次通过 → **路由器侧实锤**。

**下一步**：
1. 路由器断电重启。
2. 限频重测（一次连接、失败不重试）：连 AP → DHCP → 静置 → MQTT。
3. 若断言族仍随机出现（热点干净 + 路由器重启后），才怀疑固件侧踩踏者。

## 专项二：OTA×WiFi 竞态（与 OTA 专项一起调试）

**现状**：干净 RESET 后 OTA 全链稳定可用（v0.5.0）；但设备跑过 WiFi 后
OTA 必假 ACK + 设备死（upd→erase→READY→ACK 弹幕→无 got）。

**候选修法**（按成本排序）：
1. OTA 前挂起 WiFi 栈（wm_nm stop / netif down）——SDK rx 路径还原。
2. OTA 接收器直读 UART 硬件寄存器，绕开 SDK 的 uart0_rx 分发。
3. 定位真凶：复现时抓 uart0_rx 线程状态与 RX 字节流向。

**纪律（修复前一直有效）**：OTA 前必须干净复位（长按 RESET 3s 后
flash-full；或 RESET 后不碰 WiFi 直接跑 tools/ota-full-test.py）。

## 专项三：lwIP 断言族根源踩踏者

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

## 专项四：杂项遗留（低优先级）

1. **ft 区 tx_gain 全 0xFF**：app 镜像覆盖 ft 分区（0x70000），近距离无感；
   远距离/功率敏感场景第一站查这里（可 wrap `wm_ft_get_tx_gain` 填默认值）。
2. **blob PMK 管道正统修复**（可选）：`--wrap wpa_sm_set_pmk` 已稳，正统修法
   是查 blob 内 upd_psk 写的 wpa_ssid 实例与 set_suites 读的是否同一个。
3. **HA 残留实体**：v25 时代的 "Neptune OTA update" 按钮（neptune/cmd/ota）
   在新固件无后端，建议用户在 HA 里删除/禁用。
4. **mqtt stop 后立即 init 静态结构 = 调度链覆盖**（rt_thread_delete L618
   断言风暴）：stop 路径需等线程死透再允许 start（或重启）。目前规避：
   mqtt stop 后不要立即重新 start。
