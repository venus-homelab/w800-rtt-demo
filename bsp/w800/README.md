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

## 已知边界

- RX 走 10ms 轮询（`libraries/drv_uart.c` 的 `uart0_rx` 线程 + `rt_hw_serial_isr`），
  因为启动文件的向量表还没接 UART0 中断。接好 IRQ16（向量 48）后，只需把
  `startup_gcc.S` 中对应项指向 `rt_hw_irq_dispatch` 并删掉轮询线程。
- 温度/ADC 在 phase2 的 SDK 胶水层里，demo 未接入。
- `phase2/smoke_entry.c` 属于 WiFi 联调期取证代码，编译进固件前需先清理。