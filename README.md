# w800-rtt-demo

> **项目状态（2026-12-19）**：功能主线（WiFi 连接/MQTT/HA 集成/OTA/固件烧录
> 全链路）已完成并稳定可用；W800 SDK blob 内部堆腐化问题（详见 `TODO-wifi.md`
> 专项一结案归档）已做影响隔离（系统丢包不死机 + WDT 30s 自复位，可日常使用），根治需 SDK
> 源码级配合。19 轮排查全过程与每轮判据见 git log。

WinnerMicro W800（HH-SLNPT10x）上的 RT-Thread demo 工程。从 neptune-temp-node 的
rtt-master BSP 拆分迁移而来：BSP 只留通用板级代码，官方内核/组件不动。

```
w800-rtt-demo/
├── bsp/w800/            我们的 BSP + demo（进入 git）
│   ├── applications/    main.c = demo（LED 闪烁/心跳/msh 命令）
│   ├── libraries/       startup/cpu_init/board/isr/drv_uart/boot_trace/wm_flash_min
│   ├── phase2/          WiFi/lwIP 胶水层（未接入构建，需要时按 phase2/build_phase2.sh 单独编）
│   └── rtconfig.py gcc_csky.ld .config rtconfig.h
├── vendor/rt-thread/    RT-Thread 官方源码 + patches/（不进 git，bootstrap 生成）
├── patches/             对官方源码的局部修改 + pinned upstream commit 说明
└── scripts/             bootstrap-vendor.sh：重建 vendor/rt-thread
```

## 为什么 vendor 不入库

官方的 `include/ src/ components/ libcpu/ tools/ ...` 整棵树不属于本项目。仓库里
只保存两样东西：pinned upstream commit（见 `patches/UPSTREAM.md`）和我们的补丁
（`patches/*.patch`，即 CK804EF 移植层 + gcc 6.3 编译选项修正）。换机器时执行一次
`bash scripts/bootstrap-vendor.sh` 即可还原出可构建的 `vendor/rt-thread`。

## 编译

```shell
cd bsp/w800
scons -j4
```

工具链默认 `~/homelab/tmp/csky-tools/bin`（csky-elfabiv2-gcc 6.3.0），用
`RTT_EXEC_PATH` 可覆盖。`RTT_ROOT` 由 SConstruct 自动指向
`../../vendor/rt-thread`，无需环境变量。产物 `rtthread-w800.elf` /
`rtthread.bin`（XIP ~40KB，SRAM ~9KB）。

## 运行

PB8（低电平点亮）500ms 闪烁；UART0（115200 8N1）每 2s 打一行 uptime。
msh 命令：`demo_ver`、`led_on`、`led_off`、`led_toggle`。

烧录/分区说明见 `bsp/w800/README.md`（app 区 0x0800f400，三段式 fls）。

## 后续接 WiFi

`bsp/w800/phase2/` 保留了联调期的 SDK 胶水层（osal shim、pthread shim、
sdk_shim、heap patch 等）。要跑通 WiFi 需要：

1. `bash bsp/w800/phase2/build_phase2.sh` 单独编译这些文件
2. 按 neptune-temp-node/rtt-full/tools/build-f-plan.sh 的做法融合链接 SDK 静态库
3. 先把 `uwb_thread`…（见该脚本头注释的库清单）