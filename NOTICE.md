# NOTICE

## 代码来源

| 范围 | 来源 |
| ---- | ---- |
| `bsp/w800/`（除 `libraries/common/`、`applications/legacy/`） | 本项目自研/自改 |
| `bsp/w800/libraries/common/`（`dw_*` / `ck_*` 外设驱动） | 随 W800 BSP 迁移而来的 C-SKY DesignWare/CK 系列驱动，版权归 C-SKY Microsystems |
| `patches/` | 本项目对 RT-Thread 官方源码的本地修改（CK804EF 移植层等） |
| `applications/legacy/main.c` | W800 BSP 迁出时的历史版本，仅留档 |

## License

本仓库代码沿用 **Apache License 2.0**（与 RT-Thread 及其 BSP 一致）。

RT-Thread 官方源码不在本仓库内：`vendor/rt-thread` 需按
`scripts/bootstrap-vendor.sh` 从上游 pinned commit + `patches/` 重建，
其许可证见上游 <https://github.com/RT-Thread/rt-thread>（`LICENSE`，
Apache-2.0）。上游 pinned commit 见 `patches/UPSTREAM.md`。

C-SKY 提供的驱动文件（`bsp/w800/libraries/common/`）版权归
杭州中天微系统有限公司（C-SKY Microsystems），同样以 Apache-2.0 分发。