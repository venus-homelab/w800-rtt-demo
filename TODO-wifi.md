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
