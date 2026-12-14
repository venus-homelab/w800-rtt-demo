# WiFi 分支（resume-wifi）的外部依赖路径解析
#
#  phase2 胶水层要编译、最终链接要挂 SDK 静态库，这些第三方产物一律不进 git：
#   - WM IoT SDK          : ~/homelab/tmp/wm_iot_sdk（可用 WM_IOT_SDK 覆盖）
#   - 示例工程构建产物     : <sdk>/examples/network/mqtt/temp_node/build/components
#                            （可用 WM_SDK_EXAMPLE 覆盖）
#   - lwip 的 RT-Thread 版 : liblwip_rtt.a，当年手搓构建、无配方留存，
#                            暂按遗留二进制引用（可用 WM_LWIP_RTT 覆盖）
#                            【技术债】哪天要把 WiFi 链完全重建，得补这个库的构建配方
#
# 本模块被 bsp/w800/SConstruct 与 phase2/SConscript 共用。
import os


class SdkNotFound(Exception):
    pass


def _must_dir(path, what):
    if not os.path.isdir(path):
        raise SdkNotFound('%s 不存在：%s\n（用环境变量覆盖，见本文件头注释）' % (what, path))
    return path


def sdk_root():
    p = os.environ.get('WM_IOT_SDK') or os.path.join(
        os.path.expanduser('~'), 'homelab', 'tmp', 'wm_iot_sdk')
    return _must_dir(p, 'WM IoT SDK')


def example_build():
    """temp_node 示例的构建产物目录（静态库都在其 components/ 下）。"""
    default = os.path.join(sdk_root(), 'examples', 'network', 'mqtt', 'temp_node', 'build')
    return _must_dir(os.environ.get('WM_SDK_EXAMPLE') or default, 'SDK 示例工程构建目录')


def ex_libs_dir():
    return _must_dir(os.path.join(example_build(), 'components'), 'SDK 组件静态库目录')


def blob_lib_dir():
    """macsw/wpas/controller/rf 四个 whole-archive 大库。"""
    return _must_dir(os.path.join(sdk_root(), 'components', 'wm_soc', 'w80x', 'lib'),
                     'SDK 二进制大库目录')


def lwip_rtt_lib():
    """lwip 的 RT-Thread 版（遗留产物，2026-12-13 起随仓库分发）。

    该库是 2026-12-11 手搓构建的二进制（SDK lwip 源码 + 我们的 sys_arch_rtt.c
    RT-Thread 移植层），没有留存构建配方=技术债。rtt-master 被外部清理后，
    已把该库复制进仓库 bsp/w800/phase2/prebuilt/（用户 2026-12-13 批准：
    "如果要用的话还是复制进仓库"），默认优先用它。
    搜索顺序：环境变量 → 仓库 prebuilt → homelab 备份 → 历史路径。
    """
    home = os.path.expanduser('~')
    bsp_dir = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__))))
    candidates = [
        os.environ.get('WM_LWIP_RTT', ''),
        os.path.join(bsp_dir, 'phase2', 'prebuilt', 'liblwip_rtt.a'),
        os.path.join(home, 'homelab', 'backup', 'rtt-full-phase2', 'phase2',
                     'liblwip_rtt.a'),
        os.path.join(home, 'homelab', 'tmp', 'rtt-master', 'bsp', 'w800', 'phase2',
                     'liblwip_rtt.a'),
    ]
    for p in candidates:
        if p and os.path.isfile(p):
            return p
    raise SdkNotFound('liblwip_rtt.a 不存在（找过：%s）\n'
                      '用 WM_LWIP_RTT 指定；该库是当年手搓构建的遗留产物，'
                      '没有构建配方，属于技术债' % ' / '.join(candidates))


def dt_hw_c():
    """wm_dt_hw.c：设备表生成的板级硬件描述，编译进 phase2。"""
    p = os.path.join(example_build(), 'device_table', 'wm_dt_hw.c')
    if not os.path.isfile(p):
        raise SdkNotFound('wm_dt_hw.c 不存在：%s' % p)
    return p


# ---------------- 编译用 include 路径 ----------------

def include_paths(bsp_dir, rtt_root):
    sdk = sdk_root()
    ex = example_build()
    paths = [
        os.path.join(bsp_dir, 'phase2'),
        os.path.join(ex, 'config'),
        os.path.join(sdk, 'components', 'wm_system', 'include'),
        os.path.join(sdk, 'components', 'wm_common', 'include'),
        os.path.join(sdk, 'components', 'wm_event', 'include'),
        os.path.join(sdk, 'components', 'freertos', 'include'),
        os.path.join(sdk, 'components', 'freertos', 'port', 'w80x', 'include'),
        os.path.join(sdk, 'components', 'xt804', 'include'),
        os.path.join(sdk, 'components', 'xt804', 'include', 'csi_core'),
        os.path.join(sdk, 'components', 'lwip', 'src', 'include'),
        os.path.join(sdk, 'components', 'lwip', 'port'),
        bsp_dir,
        os.path.join(bsp_dir, 'libraries'),
        os.path.join(rtt_root, 'include'),
        os.path.join(rtt_root, 'components', 'finsh'),
        os.path.join(rtt_root, 'components', 'libc', 'compilers', 'newlib'),
        # wm_heap_patch / wm_drv_ops_hash_fix 需要的一批头
        os.path.join(sdk, 'components', 'driver', 'include'),
        os.path.join(sdk, 'components', 'wm_log', 'include'),
        os.path.join(sdk, 'components', 'driver', 'include'),
        os.path.join(sdk, 'components', 'wm_debug', 'include'),
        os.path.join(sdk, 'components', 'wm_partition_table', 'include'),
        os.path.join(sdk, 'components', 'wm_heap', 'include'),
        os.path.join(sdk, 'components', 'wm_wifi', 'include'),
        os.path.join(sdk, 'components', 'wm_soc', 'w80x', 'include'),
        os.path.join(sdk, 'components', 'wm_dt', 'include'),
        # ⚠️ 2026-12-13 重大坑：SDK 模板 wm_dt_hw.h（components/wm_dt/config）与
        # 各 example 构建生成的 wm_dt_hw.h **字段顺序不同**（模板版 rcc_device_name
        # 在 +6，生成版在 +8——irq_cfg 与 rcc_name 前后互换）！libdriver.a 等库是
        # 按生成版编译的，我们的设备表数据也是生成版布局；phase2 的源文件若落到
        # 模板版就会错位 2 字节（症状：hash_init 的 dev->hw->rcc_device_name 读出
        # 0x65af0000 垃圾 → MD5 校验失败 → NVS 打不开 → set_config -20003）。
        # 所以 temp_node 生成目录必须排在模板目录【之前】。wm_dt_hw.c 自己目录里
        # 就有生成版头（quoted include 优先同目录），不受此顺序影响。
        os.path.join(example_build(), 'device_table'),
        os.path.join(sdk, 'components', 'wm_dt', 'config'),
        os.path.join(sdk, 'components', 'wm_hal', 'include'),
        os.path.join(sdk, 'components', 'wm_hal', 'src', 'w80x', 'wm_ll', 'include'),
        os.path.join(ex, 'device_table'),
    ]
    return [p for p in paths if os.path.isdir(p)]


# ---------------- 链接用库清单 ----------------

#   whole-archive 的四个大库（macsw/wpas/controller/rf）：不整包拉入的话，
#   只被表格/回调引用、没有直接符号引用的目标文件不会被链进去
BLOB_LIBS = ['libmacsw.a', 'libwpas.a', 'libcontroller.a', 'librf.a']

#   普通静态库，放进 --start-group/--end-group 解决互相引用
EX_LIBS = [
    'wm_wifi/libwm_wifi.a', 'wm_nvs/libwm_nvs.a',
    'wm_net_manager/libwm_net_manager.a', 'wm_netif_mgr/libwm_netif_mgr.a',
    'wm_soc/libwm_soc.a', 'mqtt/libmqtt.a',
    'wm_heap/libwm_heap.a', 'wm_hal/libwm_hal.a', 'wm_ft_param/libwm_ft_param.a',
    # v116: wm_hal 的 uart_tx_polling 已 local 化（永不自旋覆盖版在 phase2），用补丁库

    'wm_event/libwm_event.a', 'wm_dt/libwm_dt.a', 'wm_debug/libwm_debug.a',
    'wm_common/libwm_common.a', 'wm_log/libwm_log.a',
    'partition_table/libpartition_table.a',
    'wpa_supplicant/libwpa_supplicant.a', 'xt804/libxt804.a',
    'driver/libdriver.a', 'mbedtls/libmbedtls.a',
]


def link_libs_args():
    """拼出接在 objects 后面的库参数（复刻当年 build-f-plan.sh 的顺序）。"""
    blob_dir = blob_lib_dir()
    ex_dir = ex_libs_dir()

    args = ['-Wl,--start-group']
    args.append('-Wl,--whole-archive')
    for lib in BLOB_LIBS:
        args.append(os.path.join(blob_dir, lib))
    args.append('-Wl,--no-whole-archive')
    # v116: wm_hal 用 phase2/prebuilt 的补丁版（tx_polling 已 local 化）
    this = os.path.dirname(os.path.abspath(__file__))
    for lib in EX_LIBS:
        if 'wm_hal/libwm_hal.a' in lib:
            args.append(os.path.join(this, 'phase2', 'prebuilt', 'libwm_hal_patched.a'))
        else:
            args.append(os.path.join(ex_dir, lib))
    args.append(lwip_rtt_lib())
    args.append('-Wl,--end-group')
    return args