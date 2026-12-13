# vendor/rt-thread 的官方基线

`vendor/rt-thread` 是 RT-Thread 官方仓库的副本，外加 `patches/` 里的本地修改
（CK804EF 移植层 + gcc 6.3 编译选项修正）。**官方源码本身不进本仓库**，在工作区
用 `scripts/bootstrap-vendor.sh` 重建。

- upstream: https://github.com/RT-Thread/rt-thread.git
- pinned commit: `2900deb4fe7fff6bbb4b795cdbb71021a4c7835b`
  （"[.github][ALL_BSP_COMPILE] Disable Nuvoton boards compiling temporarily. (#12138)"，
  Wayne, 2026-12-09）
- 该 pinned commit 是 neptune/rtt-master 本地仓库的 shallow boundary，即我们
  所有 W800 工作的官方起点。

## patches/

| 文件 | 内容 |
| ---- | ---- |
| `0001-csky-ck804ef-port.patch` | 新增 `libcpu/c-sky/ck804ef/`（SConscript + context_x804.S + cpuport.c） |
| `0002-src-sconscript-drop-gcc6-unsupported-warnings.patch` | 去掉 gcc 6.3 不认识的 `-Wimplicit-fallthrough` / `-Wduplicated-*` |

这两处之外，官方源码未做改动（`src/components.c` 历史上的 bt_mark 调试打点已回退，
串口启动信息保持干净）。
