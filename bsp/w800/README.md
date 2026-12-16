# W800 BSP + Demo（RT-Thread full kernel, CK804EF）

WinnerMicro W800（HH-SLNPT10x / CK804EF 核）的 RT-Thread BSP，含一个可直接烧录运行的 demo。

## 目录结构

| 路径 | 内容 |
| ---- | ---- |
| `applications/demo.c` | demo 入口（`main()`）：PB8 LED 闪烁、心跳打印、msh 命令 |
| `applications/legacy/main.c` | 迁出时的旧 main.c（Phase1 led/ota 探针版，没跑通），仅留档、不编译 |
| `libraries/` | 板级代码：启动、中断、CORET tick、UART0 驱动、裸 UART 打点、flash |
| `phase2/` | 联调期沉淀的 WiFi/lwIP 胶水层（osal shim、pthread shim 等），**不进 demo 构建**，需要时用 `bash phase2/build_phase2.sh` 单独编译 |
| `rtconfig.py` | CPU/toolchain/链接参数（`ck804ef`，csky-elfabiv2-gcc） |
| `gcc_csky.ld` | 链接脚本：XIP 在 app 区（0x0800f400），SRAM 0x20000000 起 288KB |
| `.config` / `rtconfig.h` | Kconfig 配置及其生成结果，均已入库 |

## 硬件

- LED：PB8（GPIOB bit8），低电平点亮
- console：UART0 @ 115200 8N1（波特率沿用 bootloader 配置）
- 主堆：`__bss_end__` ~ 0x20028000；`0x20028000` 以上留给 SDK 侧 wm_heap

## 编译

工具链默认走 `~/homelab/tmp/csky-tools/bin`（`rtconfig.py` 内计算），换机器用
`RTT_EXEC_PATH` 覆盖：

```shell
cd bsp/w800
scons -j4                     # RTT_ROOT 已由 SConstruct 自动指向 ../../vendor/rt-thread
```

产物：

- `rtthread-w800.elf`（XIP ~40KB / SRAM ~9KB，total < 50KB）
- `rtthread.bin`（objcopy 出的裸二进制，喂给打包脚本）

对官方源码的局部修改见仓库根 `patches/`，`vendor/rt-thread` 需由
`scripts/bootstrap-vendor.sh` 重建（官方源码本身不入本仓库）。

## 烧录

分区沿用 temp_rtt 的三段式：`bootloader.img` + <app>.img + `partition_table.img`，
app 链接在 0x0800f400（bootloader 只认 app 区）。打包：

```shell
python3 <sdk>/tools/wm/bin2img.py \
  -i rtthread.bin -o rtthread.img -c 0 -I 1 \
  -r 0800f400 -H 0800f000 -u 08131000 -V "w800-demo" -B 3
cat bootloader.img rtthread.img partition_table.img > rtthread.fls
```

再按老办法用串口烧录（ESC 弹幕 + BootROM xmodem，参考 neptune-temp-node 的
`rtt-full/tools/neptune-flash-rtt.py`）。上电后串口应看到：

```
 \ | /
- RT -     Thread Nano Operating System
 / | \     ...
=== W800 RT-Thread demo ===
[w800-demo] uptime ...
```

## 串口命令（msh）

| 命令 | 作用 |
| ---- | ---- |
| `demo_ver` | 打印 demo/内核版本 + 当前 LED 电平（读 GPIOB_DATA bit8） |
| `led_on` / `led_off` / `led_toggle` | 手动控制 PB8（闪烁线程暂停），回显实际电平 |

msh 命令名 = `MSH_CMD_EXPORT` 的符号名，所以导出函数叫什么，shell 里就得敲什么。

## BSP 踩过的坑（改动前先读）

1. **串口设备注册必须带 `RT_DEVICE_FLAG_INT_RX`**
   (`libraries/drv_uart.c`)。finsh 用 `RDWR|INT_RX|STREAM` 打开 console，
   `rt_serial_open` 会拿 oflag 和 `dev->flag` 对，缺这个位直接 `-RT_EIO`，
   症状是「串口有输出、敲命令毫无反应」且**不报任何错**。
2. **线程不能建在 `rt_hw_board_init` 里**
   `rtthread_startup()` 的顺序是 board_init → …→ `rt_system_scheduler_init()`，
   板级阶段建线程会插进还没初始化的 `rt_thread_priority_table`（全零链表），
   线程静默丢失。RX 轮询线程因此改用 `INIT_APP_EXPORT`，和 `demo_init` /
   `finsh_system_init` 同在 main 线程的 `rt_components_init()` 里跑。
3. **`IDLE_THREAD_STACK_SIZE` 至少 512**
   ck804ef 移植层的 `stack_frame` 49 个字（含 fr0~fr15）≈196 字节，
   `rt_hw_stack_init` 直接减掉整个 frame；每次切换还要再压一个 frame。
   256 字节只剩 ~60 字节余量，切出帧落点距栈底 <32 字节，触发
   `rt_scheduler_stack_check()` 的 "stack is close to end" 告警刷屏
   （每次切回 idle 报一次）。

## WiFi 进展（resume-wifi 分支）

### 2026-12-13 第一轮实测（v1：原样迁移）

跑通的部分：

- phase2 装配链 `smk 0→13` 全过：irq bridge（VIC slots 32-63）、clock、pmu/dma/gpio、
  os_internal_init、flash、partition_table、ft_param、rf_check（`loleakage cal: in use`）、
  nvs、dt_auto_init、event_init、nm_core_init、tcpip_thread、wm_nm
- MAC 兜底生效：ft 区读出全 ff → `[mac] ft invalid -> fallback` → 填 02:42:57:38:30:30
- `wifi info` 探针：`MAC+0x30=00000007`（hw_init 完成）、`MAC+0x44=10050030`（芯片 ID）

发现的两个干扰源（已在 v2 修掉）：

1. **macsw blob 日志刷屏**：官方 driver init 的 `drv_cfg.show_info=1` 打开
   `g_wifi_log_enable`（libmacsw bss，`tls_wl_mlme.c` 引用），SDK printf 走
   CONFIG_LOG_PRINT_UART_DEVICE="uart0" 裸通道，实测 **81KB 二进制/几秒**，
   把装配链输出全部淹没（看起来像"卡死不动"，其实输出被冲掉了）。
   v2 在 `wm_wifi_init()` 返回后立刻 `g_wifi_log_enable = 0`。
2. **rf53k kicker 每拍寄存器快照**：bt_* 快照密集写 FIFO 丢字，v2 只保留
   psa+PING 语义与 30s 存活标记。

v2 新增取证手段：

- `[sewa]/[sewd]`：sem 垫片对**无限等待**（`WM_OS_WAIT_TIME_MAX`）进出各打一条
  （线程名+sem 句柄）——锁定"哪个线程死在哪个 sem」
- `th [name]` 命令（ota shell）：线程表（stat/sp/栈用量/优先级），走 bt_* 裸通道，
  finsh 被抢 RX 或 console 锁时也能看现场

### v4 新证据（2026-12-13 深夜，比 v1/v2 更进一步）

装配链**完整走通**：`wifi_init=0`、`net_stack_init=0`，`th` 命令可见 macsw /
wpa_supplicant / tcpip_thread / wm_nm 全部创建且栈用量健康（ota 360/8192）。

但装配后约 1 分钟内系统腐化，现场（`th` 命令输出到 wpa_supplicant 时）：

```
wpa_supplicant: stat=7 sp=0x2001a…(ota 线程 EPC=0 异常，打印中断)
[E/kernel.sched] thread:xS\x01 stack overflow
[sof] th=0x20009de0 name=xS\x01 sp=0x00000000 addr=0x00000000 size=0
X 00000000/00000010 iser=0xa200c3fe      ← 随后 X 风暴，系统死
```

**定位**：`0x20009de0` 落在 `wm_hal_dma.c` 的 `hal_dma_ch_list` 数据区
（bss 0x20009d1c-0x20009dd8，见 rtthread.map）——**指向 DMA 数据区的野指针
被当成线程指针进了调度路径**，与当年 neptune G-53 r28「垃圾 TCB 入就绪表→
rt_current=0x20009818」同一签名。r28 的 sem 墓地（延迟 5s 删除）已在我们的
wm_osal_rtt.c 里，但同类腐败仍会出现。

参考：当年 26 轮的完整排查档案在 `~/homelab/backup/PHASE2.md` / `ROADMAP.md`
（结论：wpa/macsw 深水区的系统性脆弱，外围补丁 ROI 已尽；建议方向=系统性
OSAL 语义逐项对照官方，或 git bisect 退化提交——但 rtt-master 仓库已被外部
清理，二分历史没了）。

### v2/v3 已修的干扰源

- macsw blob 日志（`g_wifi_log_enable`，实测装配后本来就是 0，v2 的关闭代码
  留着无害）
- rf53k kicker 每拍寄存器快照（已关，保留 psa+PING 与 30s 存活标记）
- sem 垫片 `[sewa]/[sewd]` 无限等待追踪（保留，macsw 事件循环每拍两条）
- `th [name]` 线程表命令（ota shell，bt_* 裸通道）

### v15 关键突破：set_config -20003 的根因链（2026-12-13 深夜）

反汇编 `libmacsw.a` 的 `wm_wifi_set_cfg` 确认：它第一件事就是 `wm_nvs_open`
（把配置持久化到 NVS），NVS 一失败就直接返回该错误 → **-20003 = NVS 打开失败**。

而 NVS 挂在分区表上，启动日志从 v1 第一天起就有：

```
[E] ptb: partition table md5 checksum error      ← 分区表 MD5 校验失败
[E] nvs_pt: read pt nvs fail                     ← NVS 分区读不到
[mac] ft invalid ... -> fallback                 ← ft 分区也读全零（同一根因）
```

分区表自己声明在 `0x0800E000`（`partition_table.bin` 里条目：bootloader@0x2000 /
partition_table@0xE000 / app@0xF000(0x122000) / ft@0x70000…），而我们的 fls 是
`bootloader.img + app.img + partition_table.img` 三段拼接、app 有 631KB——
**分区表的实际落点从未被验证过**。

**下一步（下一轮第一件事，5 分钟）**：设备健康时用 ota shell 的
`dump e000` / `dump f000` 读回 XIP 内存：
- `0x0800E000` 应出现 `9ff3f2a1`（分区表 magic）→ 表在，MD5 问题是另一回事
- `0x0800F000` 应出现 `9fffffa0`（app 镜像头 magic）
- 若表不在 0x0800E000 → `pack-fls.sh` 的拼接布局就是根因，需改为按各镜像头地址
  写（或补 padding 让表落到 0x0800E000）

### v14~v15 已根治/已定位的问题

- **rt_hw_us_delay 是 weak 空桩**（kservice.c），ck804ef BSP 从 Nano 迁移时漏实现
  → LED 里程碑闪全变快闪、SDK udelay 全失效。board.c 已补 CORET 忙等实现
- **LED 不亮**：旧 main.c 只写 data_en，缺 af_sel(清复用)/dir(输出)两件套
  （主分支 demo 的 led_gpio_init 三件套是验证过能点灯的）。已补齐
- **conn 线程死等**：15s 循环里的 state 查询 + nm_start 挂住不返回（v13/v14 实证）
  → v15 起跳过 nm_start，nm_start 一回来就直接 E 计划
- **X 风暴**：tick ISR 每毫秒重屏蔽无用中断（I2C/ADC/GPIO/I2S/TOUCH/PWM），
  v14/v15 未再出现 X 风暴与内存腐化（待多轮确认）

### v16 分区表落点验证（2026-12-13，逐字节验证后的定论）

用 ota shell 的 `dump <全地址>` 读回 XIP flash（⚠️ 注意：dump 吃裸地址，
`dump e000` 读的是 0x0000E000 低地址映射区，必须写全 `dump 800e000`）：

| 地址 | 读到 | 结论 |
| ---- | ---- | ---- |
| 0x0800E000 | `9f f3 f2 a1` + 完整条目 | **分区表落点正确**，与构建版 partition_table.bin 逐字节一致（magic/各条目/MD5 字段全对） |
| 0x0800F000 | `9f ff ff a0` + "bacfb84-wifi-v15" | app 镜像头落点正确 |

分区表完整解析（表在 0x0800E000，条目区 0x00-0xdf）：

```
ft             @ 0x002000  size 0x00c000
bootloader     @ 0x002000  size 0x00c000
partition_table@ 0x00e000  size 0x001000     ← 表自己在这
app            @ 0x00f000  size 0x122000     ← 我们的 app 区（1.13MB）
app_ota        @ 0x131000  size 0x0af000
user           @ 0x1e0000? size 0x002000
nvs            @ 0x1f0000  size 0x008000     ← NVS 在 0x081F0000，远离 app 区
MD5 字段 @0xd0 = c31718ce5b9065398dddcfcae1d7d4d6
```

**MD5 覆盖范围已本地验证**：`md5(partition_table.bin[0:208])` 精确命中表中字段
→ SDK 只校验条目区（0x00-0xcf），**表之后的数据不影响 MD5**。

**污染发现（但不解释 md5 error）**：0x0800E140 处嵌着一个 app 镜像头
（`9fffffa0 ... bacfb84-wifi-v15`，构建版该处是全 FF）——早前某次烧录的残留，
NOR flash 只能 1→0 写、擦不掉。它在 0x140 > MD5 覆盖区 0xd0，**所以不是 md5
校验失败的原因**（上一轮"落点错"的假设由此排除）。

**因此 `[E] ptb: partition table md5 checksum error` 的真原因仍未明**，下一轮
方向（按可能性排序）：
1. SDK 读表的地址不是 0x0800E000（比如从 bootloader 传下来的指针/Img 头里的
   字段）——在 `wm_partition_table_init` 附近加打印确认它读的基址
2. 分区表 img 的 64 字节头（含 checksum）去了哪：flash 里 0x0800E000 直接就是
   表 magic，说明 ROM 剥头写 payload；若 SDK 校验的是 img 头的 checksum，
   而头不在 flash 里就会失败
3. 用 `dump` 扫 0x0800C000-0x0800F000 看还有没有别的残留/头

**已知排除项**（别再查了）：app 镜像不压 NVS/ft（nvs@0x1F0000、ft@0x2000 都在
app 区 0xF000-0x121000 之外）；分区表内容与落点都正确。

### v18~v19 总根因修复 + 历史最远推进（2026-12-13 深夜，务必先读）

**-20003 总根因（已修复；offsetof + ELF 反汇编 + 运行时指针三重验证）**：

SDK 模板版 `wm_dt_hw.h`（components/wm_dt/config）与 example 构建生成版
**字段顺序不同**：模板版 `rcc_device_name@+6`，生成版 `@+8`（irq_cfg 与
rcc_name 前后互换）。libdriver.a 与我们的设备表数据都是生成版布局；phase2
其他源文件经 -I 落到模板版 → **读错 2 字节**：

```
dev->hw->rcc_device_name 读出 0x65af0000 垃圾（运行时指针实锤）
→ wm_w800_drv_hash_init 失败 → wm_drv_md5 失败
→ [E] ptb: partition table md5 checksum error
→ [E] nvs_pt: read pt nvs fail  → NVS 打不开
→ set_config 返回 -20003 → 连接永不发生
```

修复：`wifi_sdk.py` 的 include 路径把 temp_node 生成设备表目录提到 SDK 模板
目录之前。**修复后三条陈年老错（ptb md5 / nvs read / ft not found）全消失**。

**v18 实测**：`set_config ret=0`、wpa ctrl 三条命令 result=0（配置链全通），
但 AP 无关联——E 计划绕过了 nm。

**v19 实测（历史最远）**：改回官方 `wm_nm_start_wifi_station` 单调用：

```
[conn] nm start ret=0
[ctrl] REMOVE_NETWORK all / ADD_NETWORK / SET_NETWORK 0 / sae_pwe=3 /
      STA_AUTOCONNECT 0 / SCAN_INTERVAL 1     ← 全部 result=0，无 X 风暴无断言
```

**随后静默 → 约 90s 后 WDT 咬复位 → AP 始终无记录**。即：nm 配置链全通，
但 scan→associate→DHCP 没走完（闭源 macsw 内部），与当年 26 轮 hunt 撞的是
同一面墙（"asso_event_callback 没触发"）。

### 2026-12-14 v35：根因链闭合（EPC=0 X 风暴的完整机制）

v35（X 现场全内联：sp 内联汇编 + from/to/switch + p/e/a）拿到：

```
X 00000000/00000002        ← EPC=0（NULL 调用）
sp=0xfff9abf0              ← SP 是 0xfff9xxxx（非 SRAM！垃圾指针）
sp=0xfff9abd4              ← 每层嵌套 -0x1c(28B)，栈往 IO 区反向长
```

**机制链**（对照 context_x804.S 的 `st.w r1, rt_interrupt_to_thread` 实锤）：
1. RTT 的 `rt_hw_context_switch(&from->sp, &to->sp)` —— **from/to 全局量里
   存的是 `&线程->sp` 字段的地址**（不是线程对象指针）
2. 实测 `rt_interrupt_to_thread = 0x20009ff8` = **rt_interrupt_to_thread 这个
   全局变量自身的地址**（map 实锤）→ 调度器把一个 `.bss 全局变量`当成了线程
3. 从该地址取出的 sp = 0xfff9abf0（非 RAM）→ CPU 据此恢复上下文 → 跳 NULL
   → EPC=0 异常 → 每层嵌套再压 28 字节 → X 风暴

**结论**：**就绪表/current_thread 里被塞了野指针**（历次 [sof] 的
th=0x20009de0/0x20009ff8/0x2000a010 全部落在内核 .bss：hal_dma_ch_list、
rt_interrupt_* hook、rt_thread_priority_table 一带）。这不是某个回调 NULL，
而是**调度数据被写坏**。

下一轮候选举措（二选一）：
1. **Shell 侧取证**：连接卡住但系统还没崩的窗口里，用 finsh 的 `list_thread`
   直接 dump 就绪表（RTT 内置命令，零改动）——看野指针在哪一刻出现
2. **改走 RTT 标准 IPC**：phase2 里 OSAL 的自建 sem 墓地/事件池若是写入源，
   可对照 OpenHarmony 版 wm_osal_liteos.c 的语义逐项替换

### 2026-12-14 午后追加（v32/v33：WPA2 认证层取证）

**v32 sha1test 自测**：冷启动直测失败（`heap.end==0`——wm_heap 要装配后才初始化），
但暴漏一个重要事实：**SDK 侧分配在装配前全挂**（ota 线程裸调 `wm_drv_hash_init` 无效）。

**v33 X 现场奇偶轮 + v31 单点停机 = 拿到最干净的一次异常现场**：

```
[ctrl] cmd=SCAN | reply=0x00000000 | result=0      ← scan 命令成功下发
[sewa] th=wpa_supplic sem=…                        ← wpa 任务活着
[sewa] th=macsw sem=…                              ← macsw 处理中
X 00000000/deadbeee                                 ← 单点异常，系统停机
p=0x08200000                                        ← ISPR: I2S(23)+CRYPTION(27) 挂起
```

**解读**：
- SCAN 走的是 wpa ctrl 路径（result=0），wpa_supplicant 任务正常创建（stk=12288，
  来自 osal 的 ×2 扩容）+ 正常参与 sem 交换 → **协议栈骨架是活的**
- 异常：EPC=0（NULL 函数指针调用）+ **CR4=0xdeadbeee ≈ rt_hw_stack_init 的哨兵
  填充 0xdeadbeef** → CPU 恢复的寄存器现场来自一片**从未真正初始化的栈区域**
- ISPR 恒为 0x08200000：I2S(23) 挂起（未使能，无害）+ **CRYPTION(27) 挂起且使能**

**认证链现状**：关联曾成功（reason 3，v31）→ 现在固定死在 SCAN 处理中的 NULL 调用。
下一步 = 找这个 NULL 调用者（对照当年 hunt 的 caller 反汇编法，目标在
wpa scan2/eloop 回调表）。

### 2026-12-14 上午战报（v20~v31：12 轮烧录，三大实证突破）

**① 射频链路全通（FIXED）**
- v21：dt_auto_init 后补开 MAC/RF_CFG/SEC/DMA（bits 1-9）——v6 删旧预使能时
  配置链还没通，从没测到扫描；不补这些位 scan_start 直接挂住
- v22：scan_probe 改用 SDK 真实结构体（wifi_scan_config_t/ap_record_t）——
  原 smk_scan_cfg 手工结构与真实布局错位，wpa 收到垃圾 bssid=9C:4F..freq=6000
  → SCAN result=-2 被拒
- **实测：`[SCAN] records ret=0 got=4`，扫到 xiaomi_103_301/fang/夏/卢守杨 四个真 AP** ✅

**② 关联真的发生了（历史首次）**
- v31：`[W] wm_nm_core: HOSTAPX is disconnect, reason is 3`——
  **设备关联上用户热点后被 AP 断开（reason 3）**，且 `wpa_supplicant` 任务
  （stk=12288）与 tcpip_thread 正常创建。形态与当年 hunt 的 reason 3 轮一致。

**③ X 风暴机制 narrowed（未根除）**
- v24：IPC 删除前下毒（type→Unknown）——堵 delete 后迟到调用的 UAF
- v27：timer delete 修 UAF（解武装+不 free+trampoline 快照）
- v31：Default_Handler 削为单次打点+停机——嵌套放大倍率从"每层一行全寄存器"
  降到"每轮 2 行"，但 EPC=0 仍在（~130 次/秒），WDT 最终咬复位
- **两个 instrumentation 教训（都是自己闯的祸）**：tick ISR 里周期性打印
  （bt_putc 的 psrclr/psrset 在 ISR 内切中断→RTT 嵌套计数错乱→v20~v27 风暴
  每轮必现）；idle hook 里周期性打印（v28/v29 开机 7s 必冻）。现已全部移除，
  诊断只保留 X 现场的瞬时 dump。

**当前总状态**：配置链 ✅ / 射频扫描 ✅ / 关联发生但被踢 ❌（storm 未除）

### 下一轮候选举措（按 ROI 排序）

1. **reason 3 的握手深挖**（当前最近的一步）：AP 接受了关联但踢人——典型
   4-way 握手失败/组密钥超时。对照 OpenHarmony 版 wm_osal_liteos.c 的
   sem/timer 语义差异；重点查 G-33 sha1_start 修复是否真覆盖了 WPA2 的
   PRF 路径（psk → PMK 走 SHA1/AES，CRYPTION(27) 中断一直挂起未清）
2. **X 风暴的 e/a 读出**： X 现场现为 2 行/轮（X+p 能出、e/a 被截断）——
   改成奇偶轮交替（奇数轮打 X+p、偶数轮打 e+a），风暴中拿全 ISER/IABR，
   确认 CRYPTION(27) 在风暴期间是否仍使能/活动
3. **r10 成功形态复现**：当年唯一连接成功轮的共性是"无 X + kicker 的 start
   在 SET_NETWORK 后才打出"——v31 已做到无 X 时段存在，需抓住窗口

## v49~v52：osal 纯洁化 + X 风暴止步（2026-12-14 续，resume-wifi）

### 已定案
1. **乱码风暴 = 我们自己的调试打印**（实锤）：v43 纯洁化后 60s 输出
   360KB→2.8KB。元凶是 [osm]/[osf]（每次 malloc 打印块内容）、[sewa]/[sewd]、
   [semcreate]/[qcreate]/[evcreate]/[qsend]/[ctrl块] 等 26+ 处排查打点。
   osal 纯洁化 = 按官方 FreeRTOS 版 `wm_osal.c`（同接口、同调用方、79 个
   函数）当规格书：拆光打点 + 语义对齐 + 保留 RTT 必需适配（句柄门控、
   ISR 手动 take、sem 墓地、下毒删除、事件池、×2 栈）。
2. **queue_send 语义 bug（真修复）**：官方 `xQueueSend(...,0)` 非阻塞；
   我们用的 `rt_mq_send` 永久阻塞 → nm 队列满时 conn 线程永久 park
   （"nm start ret" 打印从不出现的总根因）。改 `rt_mq_send_wait(...,0)` 后
   v49 实测 `[conn] nm start ret=0` 首次打出。
3. **X 风暴腐化点收口**：`rt_thread_priority_table[0].next` 被单字写 NULL
   （v45~v48 四连复现；.bss 布局 hal_dma_ch_list/hal_irq_priv 紧贴内核
   调度全局量，写者疑为某段越界写，未定位到点）。v48 起把修复点搬到
   **rt_interrupt_leave_hook**（每个 ISR 退出即扫全表即席修复，窗口 1ms→0）。
   v49 实测：无 X、无乱码，macsw↔wm_nm 关联流程活跃。
4. **rf53k 黑魔法探针是 v43 X 风暴的直接根因**（psa 裸调 + 每 2s PING），
   已整体删除；保活改官方 `wm_wifi_set_ps(WM_WIFI_PS_NONE)`。
5. **task_id() 语义对齐**：原返回我们的调试包装 `w`（16B），官方语义是
   TCB 指针本身；已改 `rt_thread_self()`。
6. **优先级映射核对无误**：官方 WM_TASK_*_PRIO = configMAX_PRIORITIES(16)-N
   （8~14），我们 rt=31-2×wm 保序，不用动。
7. **macsw blob 日志开关无效**：`g_wifi_log_enable` 置 1 后 blob 输出是
   二进制流（无可读信息），已 revert。
8. **smart heal 教训**：p0 腐化时若把 timer 线程接回就绪表（v51），
   与其 sem 挂起链双链 → 系统几分钟内彻底静默（挂死，非复位）。只做
   空链 heal。

### 当前状态（v52）
- 无 X 风暴、无乱码；ver/th/wifi info 正常；nm start ret=0；
  关联在 CONNECTING↔DISCONNECTED(reason 1) 重试循环。
- **未解**：运行几分钟后设备彻底静默（ver 无应答、无重启横幅）——
  疑似挂死于某 ISR/死循环。需长 capturing：RESET 后连续抓 5 分钟以上，
  看静默前最后几行输出是什么。

### 下一轮
1. 长抓静默点（见上）——这是当前头号阻塞。
2. reason 1 关联不成功：换手机热点对比测试（隔离 AP 兼容性）；
   或从 macsw 侧二进制日志提取（无文本，价值低）。
3. 若确认静默与 timer 线程反复被丢出就绪表有关（SG 修复计数），
   考虑把软定时器线程优先级临时调开 p0（验证性实验，非修复）。

### 下一轮选项（旧）：装配链已通，连接路径（conn 线程→
   nm_start→E 计划 fallback）还没实测。credential 请在自己串口终端里敲，
   别过聊天/仓库
2. **野指针腐化专攻**（当前头号阻塞）：切入口=给 `wm_os_internal_thread_create`
   加 TCB 地址打印（对照野指针 0x20009de0 是谁家的内存），以及给
   sem_delete 墓地补 TCB 登记（当年 r28 思路的加固版）
3. **系统性 OSAL 对照**：当年 26 轮后的结论性建议——逐项验证
   sem/event/mutex/queue/thread 垫片语义 vs 官方 FreeRTOS 行为

### 环境备注

- 2026-12-13：`~/homelab/tmp/rtt-master` 被外部清理掉了，vendor/rt-thread
  当时为空——从 upstream pinned commit 的 codeload tarball + patches/ 重建
  （GitHub 直连只有 ~20KB/s，2.5MB 的包爬了 6 分钟）

## 已知边界

- RX 走 10ms 轮询（`libraries/drv_uart.c` 的 `uart0_rx` 线程 + `rt_hw_serial_isr`），
  因为启动文件的向量表还没接 UART0 中断。接好 IRQ16（向量 48）后，只需把
  `startup_gcc.S` 中对应项指向 `rt_hw_irq_dispatch` 并删掉轮询线程。
- 温度/ADC 在 phase2 的 SDK 胶水层里，demo 未接入。
- `phase2/smoke_entry.c` 属于 WiFi 联调期取证代码，编译进固件前需先清理。
## v132~v134：IP 层全通 + MQTT 首测（2026-12-15）

### 里程碑
- **DHCP/IP 全通**：开放网络实测 IP=192.168.210.51 mask=255.255.255.0
  gw=192.168.210.29（`dbg status` + `wifi info` 读数，官方 get_ip API）。
- tag：v0.1.32。

### 根因（IP 层不通的完整闭环）
ext_callback 链表自环：nm_core_init 与 smoke 13.5b 各调一次
wm_net_stack_init → netif_add_ext_callback 二次注册 → 链表 next 自环 →
连接时 netif_invoke_ext_callback 遍历死循环 → tcpip 挂死 → addif 的
API_CALL 永不 signal → nm 卡 CONNECTING。
修复：13.5b 永久 SKIP（v131）。

### 连带修复（本轮全部落库）
- v125：__assert_fail 死循环 → 挂起当前线程（tcpip 死于 memp 断言时
  不再拖死全局）
- v124：tcpip 线程降 p25（饿死实验，保留——实测健康）
- v126/v127：mbox 观测点（dbg 位控，打印改 bt_* 裸通道）
- v128：sys_arch_protect 改关中断（官方全局 sem 锁有死锁风险）
- v129：断言钩子精简单行（栈 dump 在风暴中连锁放大 140KB/12s）

### MQTT 首测（v133c/v134）
- `wifi mqtt`：init ✓ → connect ret=-5001（通用失败）
- `tcp <host> <port>`：**CONNECTED** —— 跨网段路由通（手机热点
  210.x → 家里 31.x 可达，手机热点未开隔离）
- 网络 OK 但 MQTT 失败 → 下一步查 wm_mqtt 库内部（可能 DNS？uri 是 IP
  直连不存在；可能 TLS/端口/库初始化）。
- **注意**：mqtt probe 过程中设备曾静默（需手动复位）——mqtt 链路
  有待查的死点，复测时留意。

### 复现命令
- `wifi SSIDA `（开放网络；当前手机热点模式）
- `wifi <ssid> <pwd>`（WPA2 手机热点，凭据串口现场传入）
- `wifi mqtt`（broker 由串口命令指定，勿入库）
- `tcp <ip> <port>`（TCP 连通性探测）
- `dbg status|on|off|log|sys`（调试打印动态开关）

---

## v161（2026-12-15）：WPA2 全通 —— PMK 强制注入修复 blob 配置管道

### 一句话
WPA2 卡在 reason 15（4-way 超时）5 天，根因是**预编译 blob 把错误 PMK 注入
wpa_sm**（`36 8e c6 47...` 恒定垃圾值）；用 `--wrap wpa_sm_set_pmk` 强制注入
按 shell 凭据预算的正确 PMK，握手立刻全通（connected + DHCP 192.168.210.51）。
tag `v0.2.0` = WiFi 里程碑（WPA2 + DHCP + IP 全通）。

### 改动文件
| 文件 | 作用 |
|---|---|
| `phase2/eapol_hook.c` | **新增（生产态）**：wrap `wpa_sm_set_pmk` 强制注入 PMK |
| `phase2/smoke_entry.c` | smoke_entry 入口存凭据 + 连接前预算 PMK（一次） |
| `SConstruct` | `--wrap` 只留 `wpa_sm_set_pmk`（功能性） |
| `applications/main.c` | 诊断 shell：`hmactest`（HMAC-SHA1 对拍）、`pmktest`（PBKDF2 对拍） |
| `phase2/wm_drv_ops_hash_fix.c` | G-152 SHA1 状态池/.bss 槽位（诊断过程产物，保留更稳的实现） |

### 复现/验证命令
```
wifi <ssid> <pwd>           # 连接（自动预算 PMK 并强制注入）
wifi info                  # 看 nm state / IP
hmactest                   # HMAC-SHA1 自拍（应与主机 python 一致）
pmktest                    # PBKDF2 自拍（blob 版 vs 手搓版）
```

### 遗留
- PMK 强制注入是"绕过 blob 坏管道"的修法；更正统的修法是找到
  `wpa_config_update_psk`/`wpa_supplicant_set_suites` 管道为何注入垃圾
  （wpa_ssid 实例不一致嫌疑：upd_psk 写的 struct 与 set_suites 读的不是同一个）。
- MQTT：手机热点网段（192.168.210.x）与 broker（192.168.31.x）不同网段，
  需用户决策 broker 位置或改用可达 AP。

## v172（2026-12-16）：MQTT 端到端闭环 ✅

### 最终实测证据（v171/v172，宿主机 mosquitto 同机抓包）
```
[mqttc] connect r=0
[mqttc] CONNECT sent
[mqttc] CONNACK type=0x20 rc=0        ← broker 批准连接
[mqttc] PUBLISH sent (w800/test = hello)   ← retain=1
[mqttc] done
```
宿主机 `mosquitto_sub -t 'w800/#' -v` 实抓：**`w800/test hello`**

### 今日全部修复（tag v0.3.0 时累计）
| 版本 | 修复 |
|---|---|
| v165 | IPC take 路径识别临界区改 try-take——根治 `scheduler is not available` 断言风暴 |
| v166 | MQTT 探针搬独立线程（blob  connect 无超时死等 CONNACK 堵死命令通道） |
| v167/167b/167c | RX FIFO 抽干 + 空闲轮询 1ms + 循环重构（修命令字节丢失/心跳停摆 WDT） |
| v168 | **cmd_line 32→128**——长命令（35B `mqttc ip:port`）被吃成幽灵命令的真凶 |
| v169 | MQTT busy 标志 60s 超时自愈 |
| v170/v171 | 自搓最小 MQTT 客户端（绕开 SDK blob），v171 独立线程+非阻塞 |
| v172 | PUBLISH 加 RETAIN——broker 留存，宿主机随时可查 |

### 遗留（TODO-wifi.md）
- WDT 30s 复位（4 条待查方向）
- 连接若干轮后 SDK 线程集体消失（th 只剩 ota/led/main，nm 卡 state=1）
- SDK 依赖精简（MQTT 通后执行：砍 libmqtt/mbedtls 等）

---

## v0.4.x：路由器 AP 崩溃根治（2026-12-16 深夜，tag v0.4.0/v0.4.1）

### 病根（一句话）
**tcpip_thread 栈太小**。AP 流量（ARP/DHCP 广播/pbuf 链）远大于手机
热点，lwip 端口 sys_arch 的 tcpip 线程深调用把栈踩进相邻堆（memp 池
在堆上）→ 指针错乱 → 表现为：
- `[ASSERT] L253 tcpip_thread_handle_msg`（memp 消息 type 越界）
- `[ASSERT] L365 do_memp_free_pool memp_free: mem properly aligned`
- 更早的 `X 00000000` 崩溃（栈被踩后跳 NULL）
**手机热点流量轻 → 同密码全程正常**——历史所有"同密码热点不崩"的
终极解释。v181 试过 wpa 栈翻倍无效；最后 tcpip* 任务强制 24K 栈根治。

### 侦察工具（可复用）
| 版本 | 工具 | 用途 |
|---|---|---|
| v183 | **console 行级黑匣子**（drv_uart.c `bb_put`）| uart_putc 是 rt_kprintf 的最终出口；旁路攒 12 行环形缓冲，X 崩时逐字 dump → **崩前最后日志直接可见**（本次抓 L253 的关键）|
| v184 | **mbox 非法消息拦截**（sys_arch_rtt.c fetch 侧）| 合法 type=1..7，越界即 dump 4 字+丢弃（type 值本身定罪：8=deinit 竞态 / 随机=结构体被踩）|
| v186 | `[smk]` 默认关 + `dbg smk` 开 | boot 只剩 [conn]/[I]/[F] 关键行；DHCP 全程 2.7s（"慢"也原是踩踏病征）|

### 战果
- AP `xiaomi_103_301`（小米路由 WPA2）：**is connected → sta got ip
  (192.168.31.166) → 静置 2min+轮询 5 轮零 X/零断言/零掉线**，
  路由器设备列表可见。
- 全部命令默认无噪声；`dbg pmk`/`dbg smk`/`dbg echo` 保持实验开关。

### 遗留（接 TODO-wifi.md）
- **ft 区 tx_gain 全 0xFF**（app 覆盖 ft 分区）：近距离无感，远距离/
  功率敏感场景需 wrap `wm_ft_get_tx_gain` 填默认值。
- OTA 自升级链路损坏较久（用户明天优先修）。
- 远程开关 LED 移植（neptune-temp-node 旧功能）。
