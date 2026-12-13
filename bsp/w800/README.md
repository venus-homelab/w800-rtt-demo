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

### 下一步选项（按 ROI 排序，待大哥定）

1. **`wifi <ssid> <pwd>` 真连**：装配链已通，连接路径（conn 线程→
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