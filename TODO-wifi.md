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
L190(sys_timeout 链) 全部在 tcpip_thread，指向 lwIP 内部结构被踩。
dbg sys 打印（bit1）默认开后大幅缓解（v213，时序竞态实证），
热点下零复现，路由器异常态下频发。

**下一步**（路由器重启复测后若仍在）：
1. memp 池边界哨兵 + 损坏时 dump 写入模式。
2. 抓 INPKT 路径（WiFi RX 中断 alloc/投递的时序）。
3. sys_arch 层并发审计（post→sem_wait 竞态窗口）。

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
