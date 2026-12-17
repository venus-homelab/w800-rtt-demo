/*
 * W800 RT-Thread —— WiFi/OTA 线入口（resume-wifi 分支）
 *
 * 来历：本文件即 BSP 从 rtt-master 迁出时的 applications/main.c 原版
 *（Phase 1 led/ota 活性探针 + Phase2 smoke_entry 装配入口），WiFi 一直
 * 没做完的那份。demo 分支（`git checkout -` 可回）把入口换成了
 * applications/reference/demo.c（LED + msh，已跑通）；本分支把它换回来，
 * 目标是把 phase2/ 的 WiFi/lwIP 装配链真正跑通。
 *
 * 串口命令（裸 bt_str 轮询通道，115200）：
 *   ver             打印版本
 *   upd:<size>      串口自升级：xmodem-1k 收 ota 镜像写 app_ota 区并自搬重启
 *   dbg [status|log|sys|echo|sha1|pmk|smk]   pmk=切PMK注入; smk=切[smk]日志(默认关)
 *   led [on|off|blink]                      LED模式(0灭1亮2闪)，与mqtt远程共用
 *   mqtt <ip> [port]|stop                   常驻MQTT：w800/cmd控灯+w800/state遥测
 *   wifi scan       只装配不连，跑扫描探针
 *   wifi info       网络信息探针（IP/MAC/中断分层诊断）
 *   wifi mqtt       直连 broker 发 discovery + 温度
 *   wifi <ssid> <pwd>   真连指定 AP
 *   dump <hex>      裸读任意地址
 *
 * ⚠️ RX 归属：本文件的 ota 线程用 bt_getc_timeout 裸读 UART0，而 finsh
 *    （tshell 线程）也开在同一個 uart0 上——两边都会从 RX FIFO 抢字节。
 *    要做 WiFi 调试建议先 `scons --menuconfig` 关掉 RT_USING_FINSH，
 *    或至少知道命令可能被 tshell 吃掉一半。
 *
 * 依赖（链接侧）：phase2/SConscript 提供 smoke_entry/scan_probe/
 * netinfo_probe/mqtt_probe/wdt_setup_30s/g_hb_*，SDK 静态库由
 * SConstruct 追加（wifi_sdk.py）。
 */
/*
 * 原始批注（2026-12-09，Phase 1 排查记录，保留备查）：
 *
 * 排查 PHASE1.md 未解问题：ota 线程死活 / RX 命令通道死。
 *  - 读法 = bt_getc_timeout（判 count 后才读 RX window，规避上轮
 *    bt_getc_raw 空 FIFO 读 RX window 挂总线/异常的嫌疑）
 *  - 轮询间 rt_thread_mdelay(10) 让出 CPU（full 版有 led(20)/finsh(20)/
 *    idle(31) 同驻，prio 4 无让出死循环会饿死它们；Nano 版无 finsh 且
 *    led prio 更高故未暴露）
 *  - 第一圈打点判读表：
 *      O 无           = ota 线程没被调度（创建/startup 问题）
 *      O t m 出 d 缺  = tick 死（mdelay 卡死），线程本身活着
 *      d S 出         = tick + 线程上下文 console TX 都活
 *      R 每秒出现     = 轮询心跳正常（FIFO 快照随行）
 *      r + hex        = RX 收到字节（PC 发数据验证 FIFO 进数）
 * 刻意不动 drv_uart.c（finsh INT_RX 未使能是独立疑点，A/B 单变量）。
 */
/* v253：启动自动连接 + MQTT 自启配置（凭据不入库）
 * wifi_config.h 由使用者从 wifi_config.h.example 复制填写（已 gitignore）。
 * 文件不存在时本段为空，固件照常编译，走 wifi <ssid> <pwd> 命令连接。 */
#if defined(__has_include)
#  if __has_include("wifi_config.h")
#    include "wifi_config.h"
#    define WIFI_CFG_PRESENT 1
#  endif
#endif

#include <rtthread.h>
#include "build_version.h"   /* v194：SConstruct 从仓库根 VERSION 生成 */
#include <stdint.h>
#include <string.h>
/* sha1test：WPA2 PMK 派生的 SHA1 自测（手工 extern——applications 组不继承
 * phase2 的 SDK include 路径。签名对齐 SDK 的 wm_drv_hash.h：ctx 由驱动内部
 * memset+填状态，调用方只需给足缓冲区） */
extern void *wm_drv_hash_init(const char *dev_name);
extern int  wm_drv_sha1_start(void *dev, void *ctx);
extern int  wm_drv_sha1_update(void *dev, void *ctx, const unsigned char *buf, unsigned int len);
extern int  wm_drv_sha1_final(void *dev, void *ctx, unsigned char *out);

#define PB8_DATAEN  (*(volatile uint32_t *)0x40011404u)
#define PB8_DATA    (*(volatile uint32_t *)0x40011400u)
#define PB8_BIT     (1u << 8)

/* 裸 UART0 打点（boot_trace.c，无 RT 依赖，带 FIFO 满超时防挂死） */
extern void bt_mark(char c);
extern void bt_str(const char *s);
extern volatile unsigned int g_dbg_mask;   /* wm_osal_rtt.c 定义：dbg 位域 */

extern void bt_putc(char c);
extern void bt_hex(unsigned int v);
extern void bt_num(unsigned int v);
extern int  bt_getc_timeout(uint8_t *c, uint32_t loops);

/* G-18：双心跳标志（定义在 wm_osal_rtt.c） */
extern volatile unsigned char g_hb_ota, g_hb_g8w, g_ota_busy;

#define UART0_FIFO  (*(volatile uint32_t *)0x4001061Cu)

static void fifo_snapshot(void)
{
    bt_str(" fifo=0x");
    bt_hex(UART0_FIFO);
}

/* ===== led 线程（原样保留 + v192 远程控制模式） ===== */
static struct rt_thread led_thread;
static char led_stack[512];
/* v192：0=灭 1=亮 2=闪。volatile——线程 + shell + MQTT 控制线程都写。 */
static volatile unsigned int g_led_mode = 0;
static void led_set_mode(unsigned int m)
{
    g_led_mode = (m > 2) ? 0 : m;
    if (g_led_mode == 1) PB8_DATA &= ~PB8_BIT;   /* 立即生效，少等一拍 */
}

static void led_entry(void *param)
{
    /* 2026-12-13 resume-wifi：改为开机自检 3 闪（各 300ms），之后不再周期闪烁。
     * 两个原因：① 用户要求"启动后先闪一次"——先证明 LED 本身是好的，否则诊断
     * 闪光无法解读；② 周期闪烁会把 phase2 的 LED 里程碑闪光（400ms）完全掩盖，
     * 且定时器死亡后本线程冻在半路，状态不可控。PB8 此后专供诊断信道。 */
    int i;
    /* 2026-12-13：补齐 GPIOB 三件套（对齐主分支 demo 验证过能点灯的 led_gpio_init）：
     * 旧代码只写 data_en，引脚既没方向也没脱离复用——data 锁存能写能读（读回
     * 验证全“通过”），物理脚不驱动，灯永远不闪。
     * GPIOB: data=+0x00 / data_en=+0x04 / dir=+0x08 / af_sel=+0x10 */
    *(volatile unsigned int *)0x40011410u &= ~PB8_BIT;  /* af_sel：关复用功能 */
    *(volatile unsigned int *)0x40011408u |= PB8_BIT;   /* dir：输出 */
    PB8_DATAEN |= PB8_BIT;                              /* data_en：数据窗口 */
    for (i = 0; i < 3; i++) {
        PB8_DATA &= ~PB8_BIT;      /* 亮 */
        rt_thread_mdelay(300);
        PB8_DATA |= PB8_BIT;       /* 灭 */
        rt_thread_mdelay(300);
    }
    /* v192（2026-12-17）：自检后进入模式循环。全局 g_led_mode 是本地 shell
     * 命令 led 和 MQTT 远程控制的共同汇点——谁写都是同一条数据通路。 */
    for (;;) {
        switch (g_led_mode) {
        case 1: PB8_DATA &= ~PB8_BIT; break;                       /* 常亮 */
        case 2: PB8_DATA &= ~PB8_BIT; rt_thread_mdelay(250);       /* 闪 250ms */
                PB8_DATA |= PB8_BIT;  rt_thread_mdelay(250); break;
        default: PB8_DATA |= PB8_BIT; break;                       /* 常灭 */
        }
        if (g_led_mode != 2) rt_thread_mdelay(100);
    }
}

/* v53/v61：软/硬定时器测试回调——【只累加计数，绝不在回调里打印】。
 * 教训（v60 实锤）：硬定时器回调跑在 tick ISR 里，bt_mark/bt_putc 的
 * psrclr/psrset 切中断会把 ISR 钉死（整条 tick 链瘫痪，表现为"定时器
 * 不触发"的假象）。打印由 tmr 命令在线程上下文做。 */
static volatile unsigned int t53_cnt, t53h_cnt;
static rt_timer_t t53;
static void t53_cb(void *arg) { (void)arg; t53_cnt++; }
static void t53h_cb(void *arg) { (void)arg; t53h_cnt++; }

static int led_init(void)
{
    rt_thread_init(&led_thread, "led", led_entry, RT_NULL,
                   led_stack, sizeof(led_stack), 20, 10);
    rt_thread_startup(&led_thread);
    return 0;
}
INIT_APP_EXPORT(led_init);

/* ===== ota 线程：RX 轮询探针 ===== */
static struct rt_thread ota_thread;
/* G-16（2026-12-12）：1024→8192。铁证：[E/kernel.sched] thread:ota stack
 * overflow（G-15 实测）——Phase2 装配全链（wm_wifi_init→wpa_supplicant_init
 * →add_iface→tls_wl_init）跑在本线程上下文，1KB 在链最深处（wpa task 创建
 * 后）必爆，装配线程当场死 → wifi_init 永不返回 → 全链假象（G-8/G-9 时代
 * 的"hw_sleep 死等"实为线程已死）。8KB 对齐官方 wpa task 6KB 量级。 */
static char ota_stack[8192];

/* v168：命令行缓冲 32→128。原 32B 连 "wifi mqtt mqtt://x.x.x.x:1883"（35B）
 * 都装不下，溢出分支还 cmd_pos=0 清零 ⇒ 前半截被吃、尾巴残字节变幽灵命令
 * （[cmd] ? 83 实锤）。128B 够任何 URI/参数组合。 */
static char cmd_line[128];

/* v174：WDT 咬人前的现场取证。ota 主循环每轮刷 g_ota_loop_tick；看守线程
 * （线程上下文，绝不在 ISR 里打印——v20 教训：bt_putc 的 psrclr 在 ISR 内
 * 切中断会腐化 RTT 嵌套计数）每秒检查：连续 25s 无心跳且 WDT 在岗 ⇒ 打
 * ota 线程 stat/sp + 线程表快照。一次性（打完后需复位重来）。 */
volatile unsigned int g_ota_loop_tick = 0;
static rt_thread_t g_ota_tcb = RT_NULL;
static unsigned char g_wdt_reported = 0;

static void th_dump_all(void);

static void wdt_watch_entry(void *arg)
{
    extern volatile unsigned char g_ota_busy;
    extern volatile unsigned char g_wdt_pending;
    extern volatile unsigned int g_irq_off_max;
    extern volatile unsigned int g_crit_enter_tick;
    (void)arg;
    while (1) {
        rt_thread_mdelay(1000);
        if (g_wdt_reported) continue;
        /* v175：判据换成 ISR 置的 pending（距上次喂狗 >20s）——独立于
         * ota 线程活性（v174 教训：ota 和看守同源受害时判据失效）。 */
        /* v177：双判据——ISR pending（tick 活着时）OR ota 循环停滞 25s
         * （tick 死了/ota 埋了时；v175 单判据漏抓的教训）。 */
        if (!g_wdt_pending && (rt_tick_get() - g_ota_loop_tick) < 25000u)
            continue;
        g_wdt_reported = 1;
        bt_str("\r\n[wdt!] WDT 20s 未喂 - 抓现场\r\n");
        bt_str("[wdt!] irq_off_max=");
        bt_num(g_irq_off_max);
        bt_str("ms 临界区进入tick=");
        bt_num(g_crit_enter_tick);
        bt_str(" now=");
        bt_num(rt_tick_get());
        bt_str("\r\n");
        if (rt_tick_get() - g_ota_loop_tick < 25000u) {
            bt_str("[wdt!] ota loop 仍活（gap=");
            bt_num(rt_tick_get() - g_ota_loop_tick);
            bt_str("ms）⇒ ota 没埋，查 set_critical 关中断路径\r\n");
        } else {
            bt_str("[wdt!] ota loop stalled ");
            bt_num(rt_tick_get() - g_ota_loop_tick);
            bt_str("ms - ota 线程被埋\r\n");
        }
        if (g_ota_tcb) {
            bt_str("[wdt!] ota stat=");
            bt_num((unsigned)g_ota_tcb->sched_thread_ctx.stat);
            bt_str(" sp=");
            bt_hex((unsigned int)(rt_uintptr_t)g_ota_tcb->sp);
            bt_str("\r\n");
            {
                unsigned int *q = (unsigned int *)g_ota_tcb->sp;
                int i;
                for (i = 0; i < 8; i++) {
                    bt_str("[wdt!] sp+");
                    bt_hex(i * 4);
                    bt_str(": ");
                    bt_hex(q[i]);
                    bt_str("\r\n");
                }
            }
        }
        /* 线程表快照（复用 th 的实现） */
        th_dump_all();
    }
}
static unsigned int cmd_pos = 0;

/* 不赌 csky minilibc 的 strcmp：3 行自写 */
static int line_is(const char *line, const char *cmd)
{
    while (*cmd) {
        if (*line++ != *cmd++) return 0;
    }
    return 1;   /* 2026-12-11: 前缀匹配（原 *line==0 精确匹配不吃 "wifi scan" 子命令） */
}

/* ===== 串口自升级（2026-12-10 从 temp_rtt 移植，ops 层换 flm_ 直写）=====
 * 流程：upd:<size> → 擦 ota 区(0x131000, 4KB 对齐) → READY → xmodem-1k 收
 * full_ota.img(64B 头+payload, -r 0800f400 -H 08131000 -u 08131000) →
 * 每块写 0x131000+file_pos 并 XIP 读回校验 → 完成后写复位原因(OTA=5)+WDT 复位
 * → bootloader 校验 ota 区头 → 拷 app 区 → 新固件起。 */
#define OTA_BASE   0x131000u
#define XSOH  0x01
#define XSTX  0x02
#define XEOT  0x04
#define XACK  0x06
#define XNAK  0x15
#define XC    0x43
#define XBLK  1024

extern int  flm_write(uint32_t addr, const uint8_t *buf, uint32_t len);
extern int  flm_erase_region(uint32_t addr, uint32_t len);
extern void flm_reboot_ota(void);
extern void flm_selfcopy_flash(uint32_t src_flash, unsigned int total);

static uint16_t xcrc16(const uint8_t *p, unsigned int n)
{
    uint16_t crc = 0;
    while (n--) {
        crc ^= (uint16_t)(*p++) << 8;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static unsigned int xb_report_cnt = 0;
static unsigned int seq_next_report(unsigned int in_blk, unsigned int blk_len, unsigned int fp)
{
    (void)in_blk; (void)blk_len;
    if (fp / XBLK >= xb_report_cnt + 32u) { xb_report_cnt = fp / XBLK; return 1u; }
    return 0u;
}

static void ota_xmodem_recv(unsigned int total_size)
{
    extern volatile unsigned char g_ota_rx_lock;   /* v217：drv_uart.c */
    extern volatile unsigned int g_hb_seq;         /* v220：喂狗心跳计数（wm_osal_rtt.c） */
    g_ota_rx_lock = 1;                             /* 接收期独占 FIFO（修复 WiFi 后 OTA 竞态） */
    /* v252：OTA×WiFi 竞态根治——uart RX FIFO 仅 64B≈5.5ms 容量（115200bps），
     * 靠本线程轮询排空；而 ota(rt17) 低于 macsw(rt3)/wpa(rt5)/tcpip(rt9)，
     * WiFi 活动期持续被抢占 → 轮询间隔>5.5ms → FIFO 溢出丢字节 → xmodem
     * CRC 错/假 ACK → 失败（"开 WiFi 后 OTA 必失败"的机制根）。
     * 收包期临时提权 rt=2（高于 macsw）：macsw/wpa/tcpip 全饿 → WiFi 掉线
     * （竞争源消失，OTA 期掉线合理，重启后自动重连）。看门狗由收块
     * g_hb_seq 喂（块间隔 90ms << 30s）。错误路径必须恢复优先级，
     * 正常路径经 selfcopy→WDT 复位无需恢复。 */
    {
        rt_thread_t self = rt_thread_self();
        rt_uint8_t hi = 2u;
        if (self) rt_thread_control(self, RT_THREAD_CTRL_CHANGE_PRIORITY, &hi);
    }
    static uint8_t blk[3u + XBLK + 2u];
    unsigned int file_pos = 0, wrote = 0;
    uint8_t expect = 1, blk_type = 0;
    unsigned int in_blk = 0, blk_len = 0;
    int phase = 0;
    uint32_t idle = 0;
    uint8_t c;
    extern unsigned char __ramcode_start[];
    extern unsigned char __ramcode_load[];
    extern unsigned char __ramcode_end[];

    /* 2026-12-11 分块直写 OTA：4KB 块流式写 app_ota 区(0x131000 非执行区)，
     * 收满后 .ramcode 自搬代码从 flash 源搬到 app 区。彻底摆脱 RAM 收包
     * 的 200KB 上限（phase2 固件 418KB 的救命通道）。
     * 防误砖闸：<8KB 拒收；上限 700000（app_ota 区 0xAF000=704KB）。 */
    if (total_size < 8192u) { bt_str("[ota] size too small (refuse)\r\n"); g_ota_rx_lock = 0; goto ota_restore_prio; }
    if (total_size > 700000u) { bt_str("[ota] size too big\r\n"); g_ota_rx_lock = 0; goto ota_restore_prio; }
    {
        /* 擦净 ota 区（向上取整 4KB 扇区） */
        unsigned int elen = (total_size + 4095u) & ~4095u;
        bt_str("\r\n[ota] erase app_ota "); bt_num(elen);
        bt_str(" bytes...\r\n");
        if (flm_erase_region(OTA_BASE, elen) != 0) {
            bt_str("[ota] erase param err\r\n"); g_ota_rx_lock = 0; goto ota_restore_prio;
        }
        bt_str("[ota] erased, READY - start xmodem-1k now\r\n");
    }

    unsigned last_c = rt_tick_get();
    int got_first = 0;
    while (1) {
        if (!bt_getc_timeout(&c, 60000)) {          /* ~1.5-10ms 一轮（轮速不定）*/
            /* 2026-12-10 终版：C 用 rt_tick 定时 500ms + 收到首块后停发——
             * 块间转窗口漏 C 会让 PC 误读 ACK 造成字节流错位（块6起CRC全错实锤）*/
            unsigned now = rt_tick_get();
            if (phase == 0 && !got_first && (now - last_c) >= 500u) {
                bt_putc(XC);
                last_c = now;
            }
            if ((now - last_c) >= 60000u) { bt_str("\r\n[ota] timeout 60s\r\n"); g_ota_rx_lock = 0; goto ota_restore_prio; }
            continue;
        }
        idle = 0;
        got_first = 1;
        if (phase == 0) {
            if (c == XSTX || c == XSOH) {
                blk_type = c; blk[0] = c; in_blk = 1;
                blk_len = (blk_type == XSTX) ? (3u + XBLK + 2u) : (3u + 128u + 2u);
                phase = 1;
            }
            continue;
        }
        blk[in_blk++] = c;
        if (in_blk < blk_len) continue;

        /* v218：块级观测（复现 OTA×WiFi 竞态）——每 32 块打 seq/进度 */
        if ((seq_next_report(in_blk, blk_len, file_pos)) != 0u) {
            bt_str("[xb] n="); bt_num(file_pos / XBLK);
            bt_str(" fp="); bt_num(file_pos);
            bt_str("\r\n");
        }

        /* 块收满 */
        unsigned int data_len = (blk_type == XSTX) ? XBLK : 128u;
        uint8_t seq = blk[1], seq_inv = blk[2];
        uint8_t *data = &blk[3];
        uint16_t crc_rx = (uint16_t)((blk[3 + data_len] << 8) | blk[3 + data_len + 1]);

        if (seq_inv != (uint8_t)(0xFFu - seq) || crc_rx != xcrc16(data, data_len)) {
            bt_str("\r\n[n:c] seq="); bt_num(seq);
            bt_str(" calc="); bt_hex(xcrc16(data, data_len));
            bt_str(" rx="); bt_hex(crc_rx);
            bt_putc(XNAK); phase = 0; continue;
        }
        if (seq == (uint8_t)(expect - 1)) { bt_putc(XACK); phase = 0; continue; }
        if (seq != expect) { bt_str("[n:s]"); bt_num(seq); bt_putc(XNAK); phase = 0; continue; }

        /* 有效新块：按 total_size 截断 padding 后直接写 app_ota 区 */
        unsigned int remain = (file_pos < total_size) ? (total_size - file_pos) : 0u;
        unsigned int wr = (data_len > remain) ? remain : data_len;
        if (wr > 0) {
            /* 分块直写：file_pos 每块 +1024 → 地址恒 256B 对齐（xmodem-1k），
             * 末块 wr<1024 时 flm_write 内部拆整页+尾页 */
            if (flm_write(OTA_BASE + file_pos, data, wr) != 0) {
                bt_str("\r\n[ota] flm_write FAIL @"); bt_num(file_pos);
                bt_str(" abort\r\n"); g_ota_rx_lock = 0; goto ota_restore_prio;
            }
            wrote += wr;
        }
        file_pos += data_len;
        expect++;
        bt_putc(XACK);
        g_hb_seq++;        /* v220：收块=主循环活着——防 v211 看门狗把长 OTA
                            * 接收（flm_write 慢，64 块≈30s）误判为挂死复位
                            * （v219 实锤：64 块后被 expiry#2 咬进 bootloader） */
        phase = 0;

        if (file_pos >= total_size) {
            unsigned int k;
            unsigned int rsz;
            extern void wdt_stop(void);
            bt_str("\r\n[ota] got "); bt_num(wrote);
            bt_str(" bytes, stop tick + flash self-copy\r\n");
            wdt_stop();                               /* G-18：自搬期关狗（ramcode 尾自足复位，不依赖外部使能） */
            *(volatile uint32_t *)0xE000E010u = 0u;   /* 停 SysTick：擦写期间 ISR 取指=死 */
            rsz = (unsigned int)(__ramcode_end - __ramcode_start);
            for (k = 0; k < rsz; k++) {
                __ramcode_start[k] = __ramcode_load[k];
            }
            /* v190（2026-12-17）：按【符号】直接调 flm_selfcopy_flash。
             * 历史两次同款事故：函数指针调 __ramcode_start（段首）在地雷上——
             * sc2_* 等副本进段后排在前头，段首就不再是 flm_selfcopy_flash
             * （v189 实锤踩中，跳进非函数入口跑飞永静默）。符号地址恒等于
             * flm_selfcopy_flash 的 RAM VMA，与段内布局无关，永不吃亏。
             * 源=app_ota flash 区，XIP 读+256B RAM 中转，写完内联 WDT 复位。 */
            extern void flm_selfcopy_flash(uint32_t src_flash, unsigned int total);
            bt_str("[ota] sc call src="); bt_hex(OTA_BASE);
            bt_str(" tot="); bt_num(total_size); bt_str("\r\n");
            flm_selfcopy_flash(OTA_BASE, total_size);
            bt_str("[ota] selfcopy returned?! halt\r\n");
            while (1) {
            }
        }
    }
ota_restore_prio:
    /* v252：恢复 ota 线程原优先级（rt17），避免遗留 rt2 饿死系统 */
    {
        rt_thread_t self = rt_thread_self();
        rt_uint8_t back = 17u;
        if (self) rt_thread_control(self, RT_THREAD_CTRL_CHANGE_PRIORITY, &back);
    }
}

static void th_dump_one(const char *name, rt_thread_t t);
static void ota_cmd_sha1test(void);
static void ota_cmd_hmactest(void);

/* ================= v171：mqttc 最小 MQTT 客户端（独立线程） ================= */
char g_mqttc_ip[24];
int  g_mqttc_port = 1883;
static volatile unsigned char g_mqttc_busy = 0;

static void mqttc_thread_entry(void *arg)
{
    extern int socket(int, int, int);
    extern int connect(int, const void *, unsigned int);
    extern long send(int, const void *, unsigned long, int);
    extern long recv(int, void *, unsigned long, int);
    extern int close(int);
    unsigned char seg[4]; int si = 0; unsigned cur = 0;
    unsigned int ipaddr;
    unsigned char sa[16];
    unsigned char conn[20] = {0x10, 0x10, 0, 4, 'M','Q','T','T', 4, 2, 0, 0x3C,
                              0, 4, 'w','8','0','0'};
    /* v172：PUBLISH 带 RETAIN（固定头 0x31=QoS0|RETAIN）——broker 留存最后
     * 一条，宿主机随时 mosquitto_sub 都能查到（设备不稳也不怕错过）。 */
    unsigned char pub[20] = {0x31, 0, 0, 9, 'w','8','0','0','/','t','e','s','t'};
    unsigned char rx[32];
    int fd, spin, r;
    long got;

    for (const char *q = g_mqttc_ip; ; q++) {
        if (*q >= '0' && *q <= '9') cur = cur*10 + (*q - '0');
        if (*q == '.' || *q == 0) { seg[si++] = (unsigned char)cur; cur = 0; if (si == 4 || *q == 0) break; }
    }
    ipaddr = ((unsigned)seg[0]) | ((unsigned)seg[1] << 8) | ((unsigned)seg[2] << 16) | ((unsigned)seg[3] << 24);

    bt_mark('M');
    fd = socket(2, 1, 0);
    if (fd < 0) { bt_str("[mqttc] socket FAIL\r\n"); g_mqttc_busy = 0; bt_mark('Z'); return; }
    rt_memset(sa, 0, sizeof(sa));
    sa[1] = 2;
    sa[2] = (unsigned char)(g_mqttc_port >> 8); sa[3] = (unsigned char)(g_mqttc_port & 0xFF);
    sa[4] = (unsigned char)(ipaddr & 0xFF); sa[5] = (unsigned char)((ipaddr >> 8) & 0xFF);
    sa[6] = (unsigned char)((ipaddr >> 16) & 0xFF); sa[7] = (unsigned char)((ipaddr >> 24) & 0xFF);
    r = connect(fd, sa, 16);
    bt_str("[mqttc] connect r="); bt_num((unsigned)((r == 0) ? 0 : -r)); bt_str("\r\n");
    if (r != 0) { bt_str("[mqttc] connect FAIL\r\n"); close(fd); g_mqttc_busy = 0; bt_mark('Z'); return; }

    /* 小包 send（18B CONNECT / 2+16B PUBLISH）不会阻塞；recv 带 ~2s 轮询上限 */
    send(fd, conn, 18, 0);
    bt_str("[mqttc] CONNECT sent\r\n");
    got = -1;
    for (spin = 0; spin < 200; spin++) {           /* 200×10ms = 2s */
        got = recv(fd, rx, sizeof(rx), 1 /*MSG_DONTWAIT*/);
        if (got >= 0) break;
        rt_thread_mdelay(10);
    }
    if (got < 4) { bt_str("[mqttc] no CONNACK\r\n"); }
    else {
        bt_str("[mqttc] CONNACK type="); bt_hex(rx[0] & 0xFF);
        bt_str(" rc="); bt_num(rx[3]); bt_str("\r\n");
        if (rx[0] == 0x20 && rx[3] == 0) {
            pub[13] = 'h'; pub[14] = 'e'; pub[15] = 'l'; pub[16] = 'l'; pub[17] = 'o';
            pub[1] = 16;                              /* rem len: 2+9+5 */
            send(fd, pub, 18, 0);
            bt_str("[mqttc] PUBLISH sent (w800/test = hello)\r\n");
            for (spin = 0; spin < 50; spin++) {        /* 0.5s 看回包 */
                got = recv(fd, rx, sizeof(rx), 1);
                if (got >= 0) { bt_str("[mqttc] rx "); bt_num((unsigned)got);
                                bt_str("B type="); bt_hex(rx[0] & 0xFF); bt_str("\r\n"); break; }
                rt_thread_mdelay(10);
            }
        }
    }
    { unsigned char disc[2] = {0xE0, 0x00}; send(fd, disc, 2, 0); }
    bt_str("[mqttc] done\r\n");
    close(fd);
    g_mqttc_busy = 0;
    bt_mark('Z');
}

void mqttc_start(void)
{
    if (g_mqttc_busy) { bt_str("[mqttc] already running\r\n"); return; }
    g_mqttc_busy = 1;
    rt_thread_t tid = rt_thread_create("mqttc", mqttc_thread_entry, RT_NULL, 4096, 13, 10);
    if (tid) { rt_thread_startup(tid); }
    else { g_mqttc_busy = 0; bt_str("[mqttc] thread create FAIL\r\n"); }
}

extern long send(int, const void *, unsigned long, int);   /* v193：文件级声明（pub 辅助函数要用） */
/* ================= v193：mqtt 常驻控制+遥测线程 =================
 * 与 v171/v172 的一次性探针 mqttc 并存、互不改动：
 *   mqttc <ip> <port>  一次性探针（发完即断，验证链路用）
 *   mqtt   <ip> <port>  常驻：SUBSCRIBE w800/cmd 收 on/off/blink 控灯，
 *                       w800/state QoS0+RETAIN 每 5s 遥测，PINGREQ 20s 保活。
 * 收包解析只认固定小包（SUBACK/PINGRESP/短消息 PUBLISH），rx 缓冲 96B。
 * 关停走 g_mqtt_run=0：线程内发 DISCONNECT 自退，不依赖外部杀线程。 */
static volatile unsigned char g_mqtt_run = 0;
unsigned int g_mqtt_ip_hex = 0;          /* v214：connect 时的网络序 IP（遥测上报） */
/* v202：mqttctl 改静态线程（对齐 led 线程模式）——v201 实测 create+8K 栈
 * 分配的线程在 socket() 内静默消失（无 FAIL 打印/无断言=PC 跑飞），
 * 先排除 rt_thread_create 堆栈分配因素。 */
static struct rt_thread mqttctl_thread;
static char mqttctl_stack[8192] __attribute__((aligned(8)));

static void mqtt_pub_topic(int fd, const char *topic, const char *payload, int retained)
{
    unsigned char buf[80];
    unsigned int tlen = 0, plen = 0, rem, i = 0, k;
    while (topic[tlen]) tlen++;
    while (payload[plen]) plen++;
    rem = 2u + tlen + plen;
    if (rem + 2 > sizeof(buf)) return;                 /* 小报文铁律 */
    buf[i++] = retained ? 0x31u : 0x30u;               /* QoS0|(RETAIN) */
    buf[i++] = (unsigned char)rem;
    buf[i++] = (unsigned char)(tlen >> 8); buf[i++] = (unsigned char)(tlen & 0xFF);
    for (k = 0; k < tlen; k++) buf[i++] = (unsigned char)topic[k];
    for (k = 0; k < plen; k++) buf[i++] = (unsigned char)payload[k];
    send(fd, buf, i, 0);
}

static int mqtt_topic_is(const char *pkt, long len, const char *topic)
{
    /* 报文 layout: 0x3x remlen [topiclen_hi topiclen_lo] topic... payload...
     * 返回 1=pkt 的 topic 匹配给定字符串（remlen 限 2 字节，小报文铁律） */
    unsigned int tlen;
    if (len < 5) return 0;
    if ((pkt[0] & 0xF0) != 0x30) return 0;
    tlen = ((unsigned char)pkt[2] << 8) | (unsigned char)pkt[3];
    if (3 + 2 + tlen > (unsigned int)len) return 0;
    for (unsigned int i = 0; i < tlen; i++) if ((unsigned char)pkt[4 + i] != (unsigned char)topic[i]) return 0;
    return 1;
}

/* ---------- v215：Home Assistant 兼容层（v25 官方固件接口对齐） ----------
 * HA 面板的实体是 MQTT Discovery 注册的：
 *   discovery: homeassistant/switch/w800_neptune_led/config (RETAIN)
 *   命令:      neptune/cmd/led   payload "on"/"off"
 *   状态:      neptune/switch/led/state  payload "ON"/"OFF" (RETAIN)
 * 与调试接口 w800/cmd、w800/state 并存，互不影响。 */
static void mqtt_pub_raw(int fd, const char *topic, const char *payload, unsigned int plen, int retained)
{
    unsigned char hdr[32];
    unsigned int tlen = 0, i = 0, k;
    while (topic[tlen]) tlen++;
    hdr[i++] = retained ? 0x31u : 0x30u;
    { unsigned int rem = 2u + tlen + plen;
      while (rem > 127u) { hdr[i++] = (unsigned char)((rem & 0x7Fu) | 0x80u); rem >>= 7; }
      hdr[i++] = (unsigned char)rem; }
    hdr[i++] = (unsigned char)(tlen >> 8); hdr[i++] = (unsigned char)(tlen & 0xFF);
    send(fd, hdr, i, 0);
    send(fd, topic, tlen, 0);
    if (plen) send(fd, payload, plen, 0);
}

static void mqtt_ha_discovery(int fd)
{
    /* v25 官方固件同款 JSON（unique_id 不变 → HA 原实体直接复用） */
    char cfg[384];
    int n = snprintf(cfg, sizeof(cfg),
        "{\"name\":\"Neptune LED\",\"unique_id\":\"w800_neptune_led\","
        "\"command_topic\":\"neptune/cmd/led\","
        "\"state_topic\":\"neptune/switch/led/state\","
        "\"payload_on\":\"on\",\"payload_off\":\"off\","
        "\"state_on\":\"ON\",\"state_off\":\"OFF\",\"icon\":\"mdi:led-on\","
        "\"device\":{\"identifiers\":[\"w800_neptune\"],\"name\":\"Neptune W800\","
        "\"model\":\"HH-SLNPT10x\",\"manufacturer\":\"HOPERUN/WinnerMicro\"}}");
    if (n > 0 && n < (int)sizeof(cfg)) {
        mqtt_pub_raw(fd, "homeassistant/switch/w800_neptune_led/config", cfg, (unsigned int)n, 1);
        bt_str("[ha] discovery sent\r\n");
    }
}

static void mqtt_ha_led_state(int fd)
{
    /* LED 状态回发（v25 语义：state_on/state_off="ON"/"OFF"，RETAIN） */
    if (g_led_mode != 0u) mqtt_pub_raw(fd, "neptune/switch/led/state", "ON", 2, 1);
    else                  mqtt_pub_raw(fd, "neptune/switch/led/state", "OFF", 3, 1);
}

static void mqtt_ctrl_apply(const char *pkt, long len)
{
    /* 收到 w800/cmd 的 PUBLISH：payload = on/off/blink → 与本地 shell
     * 同一个 led_set_mode 汇点。topic 长度 8（含前 4 字节头+2 长度）。 */
    const char *pl;
    unsigned int tlen = ((unsigned char)pkt[2] << 8) | (unsigned char)pkt[3];
    if (len < 4 + tlen) return;
    pl = pkt + 4 + tlen;
    if ((unsigned int)(len - 4 - tlen) >= 2 && pl[0] == 'o' && pl[1] == 'n')  led_set_mode(1);
    else if ((unsigned int)(len - 4 - tlen) >= 3 && pl[0] == 'o' && pl[1] == 'f') led_set_mode(0);
    else if ((unsigned int)(len - 4 - tlen) >= 5 && pl[0] == 'b') led_set_mode(2);
}

static void mqtt_thread_entry(void *arg)
{
    extern int socket(int, int, int);
    extern int connect(int, const void *, unsigned int);
    extern long send(int, const void *, unsigned long, int);
    extern long recv(int, void *, unsigned long, int);
    extern int close(int);
    unsigned char seg[4]; int si = 0; unsigned cur = 0;
    unsigned int ipaddr;
    unsigned char sa[16];
    unsigned char conn[20] = {0x10, 0x10, 0, 4, 'M','Q','T','T', 4, 2, 0, 0x3C,
                              0, 4, 'w','8','0','0'};
    /* SUBSCRIBE w800/cmd QoS0：2(固定)+13 */
    unsigned char sub[15] = {0x82, 0x0D, 0, 1, 0, 8,
                             'w','8','0','0','/','c','m','d', 0x00};
    unsigned char ping[2] = {0xC0, 0x00};
    unsigned char rx[96];
    char tbuf[64];                                /* v214：完整上报 payload */
    extern unsigned int wm_heap_free_bytes(void);
    int fd, spin, r;
    long got;
    unsigned int tick_last_pub = 0, tick_last_ping = 0, now;
    unsigned int reconnect = 0;                       /* v212：recv 连续失败计数 */

    for (const char *q = g_mqttc_ip; ; q++) {
        if (*q >= '0' && *q <= '9') cur = cur*10 + (*q - '0');
        if (*q == '.' || *q == 0) { seg[si++] = (unsigned char)cur; cur = 0; if (si == 4 || *q == 0) break; }
    }
    ipaddr = ((unsigned)seg[0]) | ((unsigned)seg[1] << 8) | ((unsigned)seg[2] << 16) | ((unsigned)seg[3] << 24);

    bt_str("[m1]");                               /* v198：线程进入标记 */
    fd = socket(2, 1, 0);
    if (fd < 0) { bt_str("[mqtt] socket FAIL\r\n"); g_mqtt_run = 0; return; }
    bt_str("[m2]");                               /* v198：socket OK */
    rt_memset(sa, 0, sizeof(sa));
    sa[1] = 2;
    sa[2] = (unsigned char)(g_mqttc_port >> 8); sa[3] = (unsigned char)(g_mqttc_port & 0xFF);
    sa[4] = (unsigned char)(ipaddr & 0xFF); sa[5] = (unsigned char)((ipaddr >> 8) & 0xFF);
    sa[6] = (unsigned char)((ipaddr >> 16) & 0xFF); sa[7] = (unsigned char)((ipaddr >> 24) & 0xFF);
    r = connect(fd, sa, 16);
    bt_str("[m3]");                               /* v198：connect 返回 */
    if (r != 0) { bt_str("[mqtt] connect FAIL r="); bt_num((unsigned)(-r)); bt_str("\r\n");
                  close(fd); g_mqtt_run = 0; return; }
    g_mqtt_ip_hex = ipaddr;                       /* v214：遥测上报用 */
    send(fd, conn, 18, 0);
    bt_str("[m4]");                               /* v198：CONNECT 已发 */
    /* v213b：SO_RCVTIMEO 提前到 m5 之前——m5 的 MSG_DONTWAIT 循环同款
     * pbuf 未消费 bug（v211 实锤），hotspot 实测主循环首条 recv 把
     * CONNACK+SUBACK 拼成 9B 重读。阻塞+超时让 m5 也走标准消费路径。 */
    {
        extern int setsockopt(int, int, int, const void *, unsigned int);
        int tv = 100;
        setsockopt(fd, 0xFFFF /*SOL_SOCKET*/, 0x1006 /*SO_RCVTIMEO*/, &tv, sizeof(tv));
    }
    for (spin = 0; spin < 200; spin++) {               /* 2s 等 CONNACK */
        got = recv(fd, rx, sizeof(rx), 0);
        if (got >= 0) break;
        rt_thread_mdelay(10);
    }
    bt_str("[m5]");                               /* v198：CONNACK 等待结束 */
    if (got < 4 || rx[0] != 0x20 || rx[3] != 0) {
        bt_str("[mqtt] CONNACK FAIL\r\n"); close(fd); g_mqtt_run = 0; return;
    }
    send(fd, sub, sizeof(sub), 0);
    { /* v215：HA 面板命令通道（第二条 SUBSCRIBE） */
        unsigned char sub2[22] = {0x82, 0x14, 0, 2, 0, 15,
                                  'n','e','p','t','u','n','e','/','c','m','d','/','l','e','d', 0x00};
        send(fd, sub2, sizeof(sub2), 0);
    }
    mqtt_ha_discovery(fd);                                       /* v215：HA 发现 */
    mqtt_ha_led_state(fd);                                       /* v215：初始状态 */
    mqtt_pub_topic(fd, "w800/ver", RTT_VER_STR, 1 /*RETAIN*/);  /* v214：版本上报 */
    bt_str("[m6]\r\n");                           /* v198：SUBSCRIBE 已发 */
    bt_str("[mqtt] online (sub w800/cmd, telemetry w800/state)\r\n");
    bt_str("[m7]\r\n");                           /* v198：进入主循环 */
    /* v212：SO_RCVTIMEO 阻塞 recv 替代 MSG_DONTWAIT 轮询（MSG_DONTWAIT
     * 路径重复返回同一条报文：broker 51B vs 设备 recv 18KB 实锤）。
     * v213b：setsockopt 已提前到 m5 之前（超时 100ms，主循环在此改写）。 */
    {
        extern int setsockopt(int, int, int, const void *, unsigned int);
        int tv = 1000;                                    /* ms：主循环读周期 */
        setsockopt(fd, 0xFFFF /*SOL_SOCKET*/, 0x1006 /*SO_RCVTIMEO*/, &tv, sizeof(tv));
    }
    while (g_mqtt_run) {
        got = recv(fd, rx, sizeof(rx), 0);
        if (got > 0) {
            /* v203/v212：recv 观测——报文类型（SUBACK=0x90/PUBLISH=0x30/
             * PINGRESP=0xD0），验证订阅与命令到达 */
            { extern void bt_str(const char *s); extern void bt_hex(unsigned int v);
              extern void bt_num(unsigned int v);
              bt_str("[m8] t="); bt_hex(rx[0] & 0xFF);
              bt_str(" len="); bt_num((unsigned)got); bt_str("\r\n"); }
            if (mqtt_topic_is((const char *)rx, got, "w800/cmd") ||
                mqtt_topic_is((const char *)rx, got, "neptune/cmd/led")) {   /* v215：HA 面板同款 */
                mqtt_ctrl_apply((const char *)rx, got);
                bt_str("[mqtt] cmd applied, mode="); bt_num(g_led_mode); bt_str("\r\n");
                mqtt_ha_led_state(fd);                                    /* v215：状态回发 */
            }
        } else if (got < 0) {
            /* v212：负返回=超时(继续循环)/错误——错误连续计数由外层处理 */
            reconnect++;
            if (reconnect > 60) break;                    /* ~60s 无数据：连接判死，重连 */
            continue;
        } else {
            break;                                        /* got==0：对端关闭 */
        }
        reconnect = 0;                                    /* 成功收到数据：清判死计数 */
        now = rt_tick_get();
        if (now - tick_last_pub >= 5000u) {
            tick_last_pub = now;
            tbuf[0] = 0;
            /* v214：完整上报 led/up(s)/ip(hex)/heap free —— 手写拼装。
             * 样例: led=1 up=123 ip=a61fa8c0 hf=234567 */
            {
                unsigned int v;
                char *o = tbuf;
                o[0]='l';o[1]='e';o[2]='d';o[3]='=';o+=4;
                v = g_led_mode; o[0]=(char)('0'+v); o += 1;
                o[0]=' ';o[1]='u';o[2]='p';o[3]='=';o+=4;
                v = now / 100u;                       /* tick→秒 */
                { char tmp[10]; int n=0;
                  while (v) { tmp[n++]=(char)('0'+v%10); v/=10; }
                  while (n) *o++ = tmp[--n]; }
                o[0]=' ';o[1]='i';o[2]='p';o[3]='=';o+=4;
                /* v216：实时查【设备自身】IP（v214 误存了 broker 目标地址）。
                 * netif 链同 netinfo_probe：wm_netif_get_netif(0)+wrap[1] */
                {
                    extern void *wm_netif_get_netif(int type);
                    extern int wm_net_stack_get_ip(void *netif, void *ip, void *mask, void *gw);
                    void *nf = wm_netif_get_netif(0);
                    unsigned int ipq = 0;
                    if (nf) {
                        void *lwn = ((void **)nf)[1];
                        if (lwn) wm_net_stack_get_ip(lwn, &ipq, &v, &v);
                    }
                    if (ipq == 0) ipq = g_mqtt_ip_hex;   /* 查不到退 broker 地址占位 */
                    v = ipq;
                }
                { static const char hx[] = "0123456789abcdef";
                  int i4;
                  for (i4 = 0; i4 < 4; i4++) {        /* 网络序按字节打 */
                      unsigned char b = (unsigned char)(v >> ((3-i4)*8));
                      o[0]=hx[b>>4]; o[1]=hx[b&0xF]; o+=2;
                  }
                }
                o[0]=' ';o[1]='h';o[2]='f';o[3]='=';o+=4;
                v = wm_heap_free_bytes();
                { char tmp[10]; int n=0;
                  while (v) { tmp[n++]=(char)('0'+v%10); v/=10; }
                  while (n) *o++ = tmp[--n]; }
                *o = 0;
            }
            mqtt_pub_topic(fd, "w800/state", tbuf, 1 /*RETAIN*/);
        }
        if (now - tick_last_ping >= 20000u) {
            tick_last_ping = now;
            send(fd, ping, sizeof(ping), 0);
        }
    }
    { unsigned char disc[2] = {0xE0, 0x00}; send(fd, disc, 2, 0); }
    close(fd);
    g_mqtt_run = 0;
    bt_str("[mqtt] offline\r\n");
}

static void mqtt_ctrl_start(const char *ip, int port)
{
    if (g_mqtt_run) { bt_str("[mqtt] already running\r\n"); return; }
    { unsigned int k = 0; while (ip[k] && k < 23) { g_mqttc_ip[k] = ip[k]; k++; } g_mqttc_ip[k] = 0; }
    g_mqttc_port = port;
    g_mqtt_run = 1;
    /* v202：静态 init+startup（替代 create——见上方 v202 注释） */
    {
        rt_err_t r = rt_thread_init(&mqttctl_thread, "mqttctl", mqtt_thread_entry, RT_NULL,
                                    mqttctl_stack, sizeof(mqttctl_stack), 13, 10);
        if (r == RT_EOK) { rt_thread_startup(&mqttctl_thread); }
        else { g_mqtt_run = 0; bt_str("[mqtt] thread init FAIL\r\n"); }
    }
}


#if WIFI_CFG_PRESENT
/* v253：启动自动连接 + MQTT 自启。
 * 流程：8s 等系统稳定 → 未连接则 smoke_entry(配置凭据，与 wifi 命令同流程，
 * 含 conn 线程 30s 观测窗) → 轮询 GOT_IP(最长 60s) → MQTT_EN 则
 * mqtt_ctrl_start(broker)。broker 不可达时 mqtt 线程自退，不影响 WiFi。 */
static volatile unsigned char g_autostart_done = 0;
static void autostart_entry(void *arg)
{
    (void)arg;
    rt_thread_mdelay(8000);
    {
        int st = wm_nm_get_wifi_station_state();
        if (st != 2 && st != 4) {
            extern void smoke_entry(const char *ssid, const char *pwd);
            bt_str("\r\n[auto] connecting ");
            bt_str(WIFI_CFG_SSID);
            bt_str("\r\n");
            smoke_entry(WIFI_CFG_SSID, WIFI_CFG_PWD);
        }
    }
    for (int i = 0; i < 60; i++) {
        if (wm_nm_get_wifi_station_state() == 4) break;
        rt_thread_mdelay(1000);
    }
    if (wm_nm_get_wifi_station_state() == 4) {
#if WIFI_CFG_MQTT_EN
        if (!g_mqtt_run) {
            bt_str("\r\n[auto] mqtt start ");
            bt_str(WIFI_CFG_MQTT_IP);
            bt_str("\r\n");
            mqtt_ctrl_start(WIFI_CFG_MQTT_IP, WIFI_CFG_MQTT_PORT);
        }
#endif
    } else {
        bt_str("\r\n[auto] wifi not got ip, skip mqtt\r\n");
    }
    g_autostart_done = 1;
}
static int autostart_init(void)
{
    rt_thread_t t = rt_thread_create("autost", autostart_entry, RT_NULL, 4096, 18, 10);
    if (t) rt_thread_startup(t);
    else bt_str("[auto] thread create FAIL\r\n");
    return 0;
}
INIT_APP_EXPORT(autostart_init);
#endif /* WIFI_CFG_PRESENT */

static void ota_cmd_exec(const char *line)
{
    if (line[0] == 0) return;
    if (strncmp(line, "upd:", 4) == 0) {
        unsigned int size = 0;
        const char *s = line + 4;
        extern volatile unsigned char g_ota_busy;
        while (*s >= '0' && *s <= '9') { size = size * 10u + (unsigned)(*s - '0'); s++; }
        bt_str("\r\n[ota] upd cmd, size="); bt_num(size); bt_str("\r\n");
        g_ota_busy = 1;                 /* G-18：擦写+传输期 g8w 单保喂狗 */
        if (size) {
            /* v223（2026-12-18）：撤销 v219 的 upd 前置 wifi 挂起——干净态实锤
             * wm_nm_stop_wifi_station() 触发 [ASSERT] L257（nm queue=NULL，
             * 从未连过 WiFi 时未初始化）→ ota 线程死 → WDT 25s 咬。v219 不但
             * 没修竞态还在干净态制造更快崩溃。遗留的"连过再 OTA"问题回到 TODO
             * 专项二，另找修法。 */
            ota_xmodem_recv(size);
        }
        g_ota_busy = 0;
    } else if (strncmp(line, "dump ", 5) == 0) {
        unsigned addr = 0; const char *s = line + 5;
        static const char h[] = "0123456789abcdef";
        volatile unsigned char *p; int i;
        while (*s == ' ') s++;
        while ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f')) {
            addr = addr * 16 + (*s > '9' ? (*s | 32) - 'a' + 10 : *s - '0'); s++;
        }
        p = (volatile unsigned char *)addr;
        bt_str("\r\n[ota] hdr@0x");
        bt_hex(addr); bt_str(":");
        for (i = 0; i < 64; i++) {
            if ((i % 16) == 0) bt_str("\r\n  ");
            bt_putc(h[p[i] >> 4]); bt_putc(h[p[i] & 0xF]); bt_putc(' ');
        }
        bt_str("\r\n");
    } else if (line_is(line, "led")) {
        /* v192：LED 本地/远程共用的模式命令。led / led on / led off / led blink */
        const char *a = line + 3; while (*a == ' ') a++;
        if (*a == 0) { }
        else if (strncmp(a, "on", 2) == 0)       led_set_mode(1);
        else if (strncmp(a, "blink", 5) == 0)    led_set_mode(2);
        else if (strncmp(a, "off", 3) == 0)      led_set_mode(0);
        bt_str("[led] mode="); bt_num(g_led_mode);
        bt_str(" pin="); bt_str((PB8_DATA & PB8_BIT) ? "HIGH(灭)" : "LOW(亮)");
        bt_str("\r\n");
    } else if (line_is(line, "ver")) {
        bt_str("\r\n[cmd] ver=rtt-full " RTT_VER_STR "\r\n");
    } else if (line_is(line, "wifi")) {
        /* 2026-12-11: Phase2 装配+连接冒烟。带参=指定 AP：`wifi <ssid> <pwd>`；
         * `wifi scan` = B 路线直驱扫描（nm sync 死等绕行） */
        extern void smoke_entry(const char *ssid, const char *pwd);
        extern void scan_probe(void);
        if (strncmp(line, "wifi stop", 9) == 0) {
            /* v221：仅断开 station（OTA×WiFi 竞态诊断——断开后静置观察
             * 是否仍延迟死：是=死因在断开后的 SDK 行为，与 OTA 无关） */
            extern int wm_nm_stop_wifi_station(void);
            extern int wm_nm_get_wifi_station_state(void);
            int st = wm_nm_get_wifi_station_state();
            int rs = wm_nm_stop_wifi_station();
            bt_str("[wifi] stop st="); bt_num((unsigned)st);
            bt_str(" ret="); bt_num((unsigned)(rs < 0 ? -rs : rs)); bt_str("\r\n");
            return;
        }
        /* 备份入库时已按仓库规则脱敏：原为家里测试 AP 的 SSID/密码默认值。
        真机调试时用 `wifi <ssid> <pwd>` 现场指定即可。 */
        const char *ssid = "<test-ap-ssid>";
        const char *pwd  = "<test-ap-password>";
        char *p = (char *)line + 4;            /* 跳过 "wifi" */
        while (*p == ' ') p++;
        if (strncmp(p, "scan", 4) == 0) {      /* 先判 scan（p 已跳过空格） */
            bt_str("\r\n[wifi] scan_probe\r\n");
            scan_probe();
            return;
        }
        if (strncmp(p, "info", 4) == 0) {      /* Phase4: 网络信息探测 */
            extern void netinfo_probe(void);
            bt_str("\r\n[wifi] netinfo_probe\r\n");
            netinfo_probe();
            return;
        }
        if (*p) {                              /* 有参数：wifi <ssid> <pwd> */
            char *q = p;
            while (*q && *q != ' ') q++;
            if (*q) { *q = 0; pwd = q + 1; while (*pwd == ' ') pwd++; }
            ssid = p;
        }
        bt_str("\r\n[wifi] entry ssid=");
        bt_str(ssid);
        bt_str("\r\n");
        smoke_entry(ssid, pwd);
    } else if (line_is(line, "sha1test")) {
        ota_cmd_sha1test();
    } else if (line_is(line, "hmactest")) {
        ota_cmd_hmactest();
    } else if (line_is(line, "pmktest")) {
        /* v156：PBKDF2 A/B——固件 blob 版 vs 用已验证的 hmac_sha1_vector
         * 手搓版。若 blob 版错/手搓版对 → blob 的 pbkdf2_sha1 有 bug，
         * 可用符号覆盖换成我们的实现（与 hash ops 同款打法）。 */
        {
            unsigned char out[32];
            unsigned char mine[32];
            unsigned char tmp[20], tmp2[20];
            unsigned char cnt[4] = {0, 0, 0, 1};
            const char *conn_ssid = 0;
            const char *conn_pwd = 0;
            unsigned int pwlen = 0;
            int i, j, k, r;
            static const char *h = "0123456789abcdef";
            const unsigned char *addr[2];
            unsigned int len[2];

            {
                /* 用最近一次 wifi 命令的凭据（运行时全局，不入库） */
                extern char g_conn_ssid[];
                extern char g_conn_pwd[];
                if (!g_conn_ssid[0] || !g_conn_pwd[0]) {
                    bt_str("[pmk] 先用 wifi <ssid> <pwd> 连一次\r\n");
                    return;
                }
                conn_ssid = g_conn_ssid; conn_pwd = g_conn_pwd;
                while (conn_pwd[pwlen]) pwlen++;
            }
            {
                unsigned int sl = 0;
                while (conn_ssid[sl]) sl++;
                r = pbkdf2_sha1(conn_pwd, (const unsigned char *)conn_ssid, sl, 4096, out, 32);
            }
            bt_str("[pmk] blob ret="); bt_num((unsigned)r); bt_str(" ");
            for (i = 0; i < 32; i++) { bt_putc(h[out[i] >> 4]); bt_putc(h[out[i] & 0xF]); }
            bt_str("\r\n");

            /* 手搓 PBKDF2（单块 32B，c=4096，U1=HMAC(P,S||int32BE(1))） */
            {
                unsigned int sl = 0;
                while (conn_ssid[sl]) sl++;
                addr[0] = (const unsigned char *)conn_ssid; len[0] = sl;
            }
            addr[1] = cnt;                     len[1] = 4;
            if (hmac_sha1_vector((const unsigned char *)conn_pwd, pwlen, 2, addr, len, tmp)) {
                bt_str("[pmk] mine FAIL U1\r\n");
            } else {
                os_memcpy(mine, tmp, 20);
                for (k = 1; k < 4096; k++) {
                    const unsigned char *a1 = tmp; unsigned int l1 = 20;
                (void)0;
                    if (hmac_sha1_vector((const unsigned char *)conn_pwd, pwlen, 1, &a1, &l1, tmp2)) {
                        bt_str("[pmk] mine FAIL iter\r\n"); break;
                    }
                    os_memcpy(tmp, tmp2, 20);
                    for (j = 0; j < 20; j++) mine[j] ^= tmp2[j];
                }
                bt_str("[pmk] mine ");
                for (i = 0; i < 32; i++) { bt_putc(h[mine[i] >> 4]); bt_putc(h[mine[i] & 0xF]); }
                bt_str("\r\n");
            }
            bt_str("[pmk] want 4f935cb84d963c742158a925786797056e74954fd7f2d0ac57e43005cb9083f6\r\n");
        }
    } else if (line_is(line, "mqtt")) {
        /* v193：mqtt <ip> <port> 起常驻控制线程 / mqtt stop 停 / mqtt 看状态 */
        const char *a = line + 4; while (*a == ' ') a++;
        if (strncmp(a, "stop", 4) == 0) {
            if (g_mqtt_run) { g_mqtt_run = 0; bt_str("[mqtt] stopping...\r\n"); }
            else bt_str("[mqtt] not running\r\n");
        } else if (*a == 0) {
            bt_str("[mqtt] run="); bt_num(g_mqtt_run);
            bt_str(" broker="); bt_str(g_mqttc_ip); bt_str(":"); bt_num((unsigned)g_mqttc_port);
            bt_str(" led mode="); bt_num(g_led_mode); bt_str("\r\n");
        } else {
            char ipbuf[24]; int k = 0, port = 1883;
            while (*a && *a != ' ' && k < 23) ipbuf[k++] = *a++;
            ipbuf[k] = 0;
            while (*a == ' ') a++;
            if (*a >= '0' && *a <= '9') { port = 0; while (*a >= '0' && *a <= '9') port = port*10 + (*a++ - '0'); }
            mqtt_ctrl_start(ipbuf, port);
        }
    } else if (line_is(line, "mqttc")) {
        /* v171：最小 MQTT 客户端（非阻塞 + 独立线程 + 总超时）。
         * v170 教训：阻塞 socket 调用在 ota 线程里等 CONNACK → WDT 咬死/命令
         * 通道静默（与 blob 客户端同病）。本版：
         *   ① socket 设 O_NONBLOCK，connect 立即返回；轮询等待直到可写
         *      （~5s 总超时，单选一）；之后 send/recv 都带轮询上限；
         *   ② 整个流程跑在 mqttc 独立线程（G-46 同款），命令即时返回；
         *   ③ 所有 lwIP 调用都在长超时的轮询外套 rt_thread_mdelay，
         *      绝不会把任何线程埋进 CD 里。 */
        {
            extern char g_mqttc_ip[24];
            extern int  g_mqttc_port;
            char *a = (char *)line + 5;
            while (*a == ' ') a++;
            int k = 0;
            while (*a && *a != ' ' && k < 23) g_mqttc_ip[k++] = *a++;
            g_mqttc_ip[k] = 0;
            while (*a == ' ') a++;
            g_mqttc_port = 1883;
            if (*a >= '0' && *a <= '9') { g_mqttc_port = 0; while (*a >= '0' && *a <= '9') g_mqttc_port = g_mqttc_port*10 + (*a++ - '0'); }
            bt_str("\r\n[mqttc] ");
            bt_str(g_mqttc_ip); bt_str(":"); bt_num((unsigned)g_mqttc_port);
            bt_str(" (thread)\r\n");
            {
                extern void mqttc_start(void);
                mqttc_start();
            }
        }
    } else if (line_is(line, "tmr")) {    } else if (line_is(line, "tmr")) {
        /* v53：软定时器子系统活性测试。timer 线程实测冻结（stat=7 sp 不变），
         * 需要区分"线程被丢出就绪表"vs"根本没有定时器登记"。本命令建一个
         * 1s 周期软定时器，每次到期 bt_mark('T')——有标记=子系统活着，
         * 无标记=软定时器链死了（ nm 重连定时器同理永不触发 →
         * nm 永远卡 CONNECTING）。 */
        {
            extern void bt_mark(char c);
            static rt_timer_t t53h;
            if (t53 == RT_NULL) {
                t53 = rt_timer_create("t53", t53_cb, RT_NULL, 100, RT_TIMER_FLAG_PERIODIC | RT_TIMER_FLAG_SOFT_TIMER);
                if (t53 == RT_NULL) { bt_str("[tmr] create FAIL\r\n"); }
                else {
                    rt_timer_start(t53);
                    bt_str("[tmr] soft timer started (1s, mark T)\r\n");
                }
            }
            if (t53h == RT_NULL) {
                t53h = rt_timer_create("t53h", t53h_cb, RT_NULL, 100, RT_TIMER_FLAG_PERIODIC);
                if (t53h == RT_NULL) { bt_str("[tmrh] create FAIL\r\n"); }
                else rt_timer_start(t53h);
            }
            /* v58 判决性 dump：定时器对象字段 + rt_tick 现值。
             * timeout_tick 若为垃圾（如 0x23232323）= 定时器对象被腐化；
             * 若正常而 tick 在走但回调从不触发 = tick ISR 到 _timer_check
             * 的路径断了。 */
            {
                extern void bt_hex(unsigned int v);
                struct rt_timer *tm = (struct rt_timer *)t53h;
                bt_str("[tmrh] tmr=");
                bt_hex((unsigned int)(rt_uintptr_t)tm);
                bt_str(" flag=");
                bt_hex(tm->parent.flag);
                bt_str(" init=");
                bt_hex(tm->init_tick);
                bt_str(" timeout=");
                bt_hex(tm->timeout_tick);
                bt_str(" tick=");
                bt_hex((unsigned int)rt_tick_get());
                bt_str(" Tcnt=");
                bt_hex(t53_cnt);
                bt_str(" Hcnt=");
                bt_hex(t53h_cnt);
                bt_str("\r\n");
            }
        }
    } else if (line_is(line, "wpa")) {
        /* v137：wpa ctrl iface 直通（无日志洪水的协议通道）——
         * wpa <CMD> → send_to_wpa_supplicant_ctrl_iface(1, CMD, NULL)
         * 例：wpa STATUS / wpa PING / wpa LOG_LEVEL */
        {
            extern int send_to_wpa_supplicant_ctrl_iface(int type, const char *cmd, void *extra);
            extern void bt_str(const char *s);
            char *a = (char *)line + 3;
            while (*a == ' ') a++;
            if (*a) {
                bt_str("\r\n[wpa] ");
                bt_str(a);
                bt_str(" ->\r\n");
                /* 响应走 SDK 日志通道（wm_log）——INFO 级可见 */
                int r = send_to_wpa_supplicant_ctrl_iface(1, a, RT_NULL);
                bt_str("[wpa] ret=");
                bt_num((unsigned)r);
                bt_str("\r\n");
            } else {
                bt_str("\r\n[wpa] ? (STATUS|PING|...)\r\n");
            }
        }
    } else if (line_is(line, "tcp")) {
        /* v134：TCP 连通性探测（判跨网段路由）——tcp <ip> <port> */
        {
            extern int socket(int, int, int);
            extern int connect(int, const void *, unsigned int);
            extern int close(int);   /* RTT/Newlib: 走 lwip 的 close 别名 */
            char *a = (char *)line + 3;
            while (*a == ' ') a++;
            char ip[24]; int port = 1883, k = 0;
            while (*a && *a != ' ' && k < 23) ip[k++] = *a++;
            ip[k] = 0;
            while (*a == ' ') a++;
            if (*a >= '0' && *a <= '9') { port = 0; while (*a >= '0' && *a <= '9') port = port*10 + (*a++ - '0'); }
            unsigned char seg[4]; int si = 0; unsigned cur = 0;
            for (const char *q = ip; ; q++) {
                if (*q >= '0' && *q <= '9') cur = cur*10 + (*q - '0');
                if (*q == '.' || *q == 0) { seg[si++] = (unsigned char)cur; cur = 0; if (si == 4 || *q == 0) break; }
            }
            unsigned int ipaddr = ((unsigned)seg[0]) | ((unsigned)seg[1] << 8) | ((unsigned)seg[2] << 16) | ((unsigned)seg[3] << 24);
            bt_str("\r\n[tcp] connect ");
            bt_str(ip); bt_str(":"); bt_num((unsigned)port); bt_str(" ...\r\n");
            int fd = socket(2, 1, 0);
            if (fd < 0) { bt_str("[tcp] socket FAIL\r\n"); }
            else {
                unsigned char sa[16]; rt_memset(sa, 0, sizeof(sa));
                sa[1] = 2;
                sa[2] = (unsigned char)(port >> 8); sa[3] = (unsigned char)(port & 0xFF);
                sa[4] = (unsigned char)(ipaddr & 0xFF); sa[5] = (unsigned char)((ipaddr >> 8) & 0xFF);
                sa[6] = (unsigned char)((ipaddr >> 16) & 0xFF); sa[7] = (unsigned char)((ipaddr >> 24) & 0xFF);
                int r = connect(fd, sa, 16);
                if (r == 0) bt_str("[tcp] CONNECTED\r\n");
                else { bt_str("[tcp] connect FAIL r="); bt_num((unsigned)(-r)); bt_str("\r\n"); }
                close(fd);
            }
        }
    } else if (line_is(line, "dbg")) {
        /* v118：调试打印动态开关（不再为看日志重编重烧）。
         * 用法：dbg status / dbg log (SDK日志DEBUG级) / dbg sys (fetch明细+sem观测)
         *      dbg all / dbg off —— 位定义见 wm_osal_rtt.c g_dbg_mask */
        {
            extern volatile unsigned int g_dbg_mask;
            extern void bt_num(unsigned int v);
            char *a = (char *)line + 3;
            while (*a == ' ') a++;
            if (*a == 0 || line_is(a, "status")) {
                bt_str("\r\n[dbg] mask=0x");
                bt_hex(g_dbg_mask);
                bt_str(" (bit0=logDEBUG bit1=sysfetch bit2=semwait bit3=rxecho bit4=boot)\r\n");
            } else if (line_is(a, "on") || line_is(a, "all")) {
                g_dbg_mask = 0x7;
                bt_str("\r\n[dbg] ALL ON (log=DEBUG, sys on)\r\n");
            } else if (line_is(a, "off")) {
                g_dbg_mask = 0;
                bt_str("\r\n[dbg] ALL OFF\r\n");
            } else if (line_is(a, "log")) {
                /* v136：SDK DEBUG 级禁用——两次实锤（v115/v135）日志洪水
                 * 拖死系统触发 WDT 复位。看协议细节走 ctrl_iface（tcp 探测
                 * 同款思路），不走日志洪水。 */
                bt_str("\r\n[dbg] sdk log DEBUG DISABLED (flood risk)\r\n");
                bt_str("[dbg] use ctrl_iface probe instead\r\n");
            } else if (line_is(a, "sys")) {
                g_dbg_mask ^= 0x6;   /* bit1|bit2 一起切 */
                bt_str("\r\n[dbg] sys obs ");
                bt_str((g_dbg_mask & 0x6) ? "ON\r\n" : "OFF\r\n");
            } else if (line_is(a, "smk")) {
                /* v186：smk 日志开关（默认关：[smk] 全量默认静默） */
                extern volatile int g_smk_log_en;
                g_smk_log_en = !g_smk_log_en;
                bt_str("\r\n[smk] log ");
                bt_str(g_smk_log_en ? "ON\r\n" : "OFF\r\n");
            } else if (line_is(a, "pmk")) {
                /* v182：运行时切换 PMK 强制注入（AP 崩溃判定实验） */
                extern int g_force_pmk;
                g_force_pmk = !g_force_pmk;
                bt_str("\r\n[dbg] pmk force ");
                bt_str(g_force_pmk ? "ON\r\n" : "OFF\r\n");
            } else if (line_is(a, "echo")) {
                /* v179：bit3=RX 字节回显（0x76 0x65 0x72… + fifo 计数） */
                g_dbg_mask ^= 0x8;
                bt_str("\r\n[dbg] rx echo ");
                bt_str((g_dbg_mask & 0x8) ? "ON\r\n" : "OFF\r\n");
            } else if (line_is(a, "boot")) {
                /* v247：bit4=装配期日志（[conn]/[irq]/[hfix]/[pmk]/[sys]mbox 等） */
                g_dbg_mask ^= 0x10;
                bt_str("\r\n[dbg] boot log ");
                bt_str((g_dbg_mask & 0x10) ? "ON\r\n" : "OFF\r\n");
            } else if (line_is(a, "sha1")) {
                /* v153：wm_drv_sha1_start 调用方跟踪（定位 PBKDF2 干扰源） */
                extern int g_eh_trace;
                extern void eh_trace_reset(void);
                g_eh_trace = !g_eh_trace;
                eh_trace_reset();
                bt_str("\r\n[dbg] sha1 trace ");
                bt_str(g_eh_trace ? "ON\r\n" : "OFF\r\n");
            } else {
                bt_str("\r\n[dbg] ? (status|on|off|log|sys)\r\n");
            }
        }
    } else if (line_is(line, "th")) {
        /* 2026-12-13 resume-wifi 新增：线程表（finsh 卡住/被抢 RX 时的替代 ps）
         * 为什么不用 finsh 的 ps：finsh RX 走 uart0_rx 轮询线程，和本线程裸读
         * 同一个 FIFO 会抢字节；且 finsh 输出依赖 console 锁，被 SDK 线程持有
         * 时会静默。th 走 bt_* 裸通道，永远打得出来。
         * 用法：th [name]；stat: 0=INIT 1=CLOSE 2=READY 3=RUNNING 4+=SUSPEND */
        char *a = (char *)line + 2;
        int i;
        while (*a == ' ') a++;
        if (*a) {
            rt_thread_t t = rt_thread_find(a);   /* a 是命令行缓冲，非 const */
            if (t == RT_NULL) {
                bt_str("[th] no such thread: ");
                bt_str(a);
                bt_str("\r\n");
            } else {
                th_dump_one(a, t);
            }
            bt_str("\r\n");
            return;
        }
        th_dump_all();
    } else if (0) {

    } else {
        bt_str("\r\n[cmd] ? ");
        bt_str(line);
        bt_str(" (cmds: ver|upd:<size>|dump <hex>|wifi|th|dbg)\r\n");
    }
}

/* 2026-12-13 resume-wifi：线程表 dump（bt_* 裸通道，finsh 卡死时也能看现场）。
 * stat: 0=INIT 1=CLOSE 2=READY 3=RUNNING 4+=SUSPEND；used=stack_top-sp。
 * 注：RT-Thread 5.x 的优先级在 per-CPU scheduler context 里，struct rt_thread
n * 没有该字段，故不打印优先级（要看得上 finsh 的 ps）。 */
/* v174：从 th 命令里拆出的全量线程 dump（看守线程复用） */
static void th_dump_all(void)
{
    static const char *const known[] = {
        "ota", "tshell", "led", "idle", "rfk", "uart0_rx",
        "tcpip_thread", "wm_nm", "event", "macsw",
        "wpa_supplicant", "main", "mqttp", "mqttc", "wdt_watch", RT_NULL
    };
    int i;
    for (i = 0; known[i] != RT_NULL; i++) {
        rt_thread_t t = rt_thread_find((char *)known[i]);
        if (t == RT_NULL) {
            bt_str("  ---- ");
            bt_str(known[i]);
            bt_str(": (none)\r\n");
        } else {
            th_dump_one(known[i], t);
        }
    }
    {
        extern volatile unsigned int g_assert_cnt;
        extern volatile unsigned int g_heap_assert_skips;
        bt_str("  ---- asserts=");
        bt_num(g_assert_cnt);
        bt_str(" heap_skips=");
        bt_num(g_heap_assert_skips);
        bt_str("\r\n  ---- done\r\n");
    }
}


static void th_dump_one(const char *name, rt_thread_t t)
{
    unsigned int top  = (unsigned int)(rt_uintptr_t)t->stack_addr + (unsigned int)t->stack_size;
    unsigned int sp   = (unsigned int)(rt_uintptr_t)t->sp;
    unsigned int base = (unsigned int)(rt_uintptr_t)t->stack_addr;
    unsigned int used = (sp >= base && sp <= top) ? (top - sp) : 0xFFFFFFFFu;

    bt_str("  ");
    bt_str(name);
    bt_str(": stat=");
    bt_num((unsigned)t->sched_thread_ctx.stat & 0x07u);
    bt_str(" sp=");
    bt_hex(sp);
    bt_str(" used=");
    bt_num(used);
    bt_str("/");
    bt_num((unsigned)t->stack_size);
    /* v54：挂起线程的保存现场顶 6 字（rk 反查 = 它 blocking 在哪个函数）。
     * C-SKY 上下文自低地址：r0-r3/r12/r13(ipush) → r15 → r4-r11 → r18-r31。
     * 打印 sp[0..5]，其中 sp[?] 为返回地址——对 rtthread-w800.elf 的
     * .text(0x0801xxxx~0x0808xxxx) 区间即 caller。 */
    {
        unsigned int *q = (unsigned int *)sp;
        int k;
        bt_str(" ctx=");
        for (k = 0; k < 16; k++) { bt_hex(q[k]); bt_str(" "); }
    }
    bt_str("\r\n");
}

/* ===== WPA2 密码学自测 =====
 * 2026-12-14：reason 3（关联后被踢）指向 4-way 握手失败，而握手的第一步是
 * 用 PSK 派生 PMK（PBKDF2-SHA1）。MD5 已被分区表校验证明正确，SHA1 从未
 * 验证过。本命令算 SHA1("abc")，标准值：
 *   a9993e364706816aba3e25717850c26c9cd0d89d
 * 用法：sha1test
 */
static void ota_cmd_sha1test(void)
{
    void *dev;
    unsigned char ctx[64];      /* 驱动内部布局，给足空间 */
    unsigned char out[20];
    int i;
    static const char * const hexd = "0123456789abcdef";

    bt_str("[sha1] test SHA1(\"abc\")...\r\n");

    dev = wm_drv_hash_init("hash");
    bt_str("[sha1] hash_init dev=");
    bt_hex((unsigned int)(rt_uintptr_t)dev);
    bt_str("\r\n");
    if (dev == RT_NULL) {
        bt_str("[sha1] FAIL: wm_drv_hash_init\r\n");
        return;
    }

    if (wm_drv_sha1_start(dev, &ctx) != 0) {
        bt_str("[sha1] FAIL: sha1_start\r\n");
        return;
    }
    if (wm_drv_sha1_update(dev, &ctx, (const unsigned char *)"abc", 3) != 0) {
        bt_str("[sha1] FAIL: sha1_update\r\n");
        return;
    }
    if (wm_drv_sha1_final(dev, &ctx, out) != 0) {
        bt_str("[sha1] FAIL: sha1_final\r\n");
        return;
    }

    bt_str("[sha1] result: ");
    for (i = 0; i < 20; i++) {
        bt_putc(hexd[out[i] >> 4]);
        bt_putc(hexd[out[i] & 0xF]);
    }
    bt_str("\r\n[sha1] expect: a9993e364706816aba3e25717850c26c9cd0d89d\r\n");
}

/* v148：HMAC-SHA1 自测（WPA2 4-way MIC 的算法本体）。
 * 背景：v147c 实锤 msg1 收、msg2 发（TX/RX 全通），AP 仍拒 → 嫌疑 MIC。
 * libwpa_supplicant.a 的 hmac_sha1 / wpa_eapol_key_mic 是全局 T 符号，
 * 直接从 shell 调，结果与主机 openssl/python 对照。 */
extern int hmac_sha1(const unsigned char *key, unsigned int key_len,
                     const unsigned char *data, unsigned int data_len,
                     unsigned char *mac);
extern int pbkdf2_sha1(const char *passphrase, const unsigned char *ssid,
                       unsigned int ssid_len, int iterations,
                       unsigned char *buf, unsigned int buflen);
extern int hmac_sha1_vector(const unsigned char *key, unsigned int key_len,
                            unsigned int num_elem, const unsigned char **addr,
                            const unsigned int *len, unsigned char *mac);
extern int wpa_eapol_key_mic(const unsigned char *key, unsigned int key_len,
                            int akmp, int ver, const unsigned char *buf,
                            unsigned int len, unsigned char *mic);

static void hm_dump(const char *tag, const unsigned char *p, int n)
{
    static const char *h = "0123456789abcdef";
    int i;
    bt_str(tag);
    for (i = 0; i < n; i++) {
        bt_putc(h[p[i] >> 4]);
        bt_putc(h[p[i] & 0xF]);
    }
    bt_str("\r\n");
}

static void ota_cmd_hmactest(void)
{
    unsigned char mac[20];
    unsigned char key80[80];
    unsigned char data100[100];
    int i;

    /* 用例1：RFC 2202 case2（Jefe / "what do ya want for nothing?"） */
    hmac_sha1((const unsigned char *)"Jefe", 4,
              (const unsigned char *)"what do ya want for nothing?", 28, mac);
    hm_dump("[hmac] case2 ", mac, 20);

    /* 用例2：长 key（>64B 走 key 哈希路径）+ 中等 data（G-45 修的长度累加） */
    for (i = 0; i < 80; i++) key80[i] = (unsigned char)(i + 1);
    for (i = 0; i < 54; i++) data100[i] = (unsigned char)(0x11 * i + 3);
    hmac_sha1(key80, 80, data100, 54, mac);
    hm_dump("[hmac] longkey", mac, 20);

    /* 用例3：32B key（KCK 真实尺寸）+ 100B data（跨多个 64B 块） */
    for (i = 0; i < 32; i++) key80[i] = (unsigned char)(0xA5 ^ i);
    for (i = 0; i < 100; i++) data100[i] = (unsigned char)(i * 7 + 1);
    hmac_sha1(key80, 32, data100, 100, mac);
    hm_dump("[hmac] kck100 ", mac, 20);

    /* 用例4（v155）：多段 HMAC（PBKDF2 U1 的形态：salt||count 两段） */
    {
        unsigned char cnt[4];
        int j;
        for (j = 0; j < 32; j++) key80[j] = (unsigned char)(0x5a + j);
        cnt[0] = 0; cnt[1] = 0; cnt[2] = 0; cnt[3] = 1;
        hmac_sha1_vector(key80, 32, 2, (const unsigned char *[]){(unsigned char *)"SSIDA", cnt},
                         (unsigned int[]){5, 4}, mac);
        hm_dump("[hmac] vec2   ", mac, 20);
    }

    /* 用例3b：三段 */
    {
        unsigned char c3[4] = {0, 0, 0, 2};
        hmac_sha1_vector(key80, 32, 3,
                         (const unsigned char *[]){(unsigned char *)"red", (unsigned char *)"mi", c3},
                         (unsigned int[]){3, 2, 4}, mac);
        hm_dump("[hmac] vec3   ", mac, 20);
    }

    /* 用例5：wpa_eapol_key_mic 直调（akmp=2 PSK, ver=2 HMAC-SHA1/AES） */
    {
        unsigned char f[64];
        for (i = 0; i < 64; i++) f[i] = 0;
        f[1] = 3;                       /* type = EAPOL-Key */
        f[4] = 2;                       /* descriptor = RSN */
        f[5] = 0x01; f[6] = 0x08;       /* keyinfo: PAIRWISE|MIC */
        wpa_eapol_key_mic(key80, 32, 2, 2, f, 64, mac);
        hm_dump("[hmac] eapol_mic", mac, 16);
    }
}


static void ota_entry(void *param)
{
    unsigned int beats = 0;
    uint8_t c;

    bt_mark('O');                       /* ota 线程被调度到 */

    g_ota_tcb = rt_thread_self();       /* v174：看守用 */
    while (1) {
        g_ota_loop_tick = rt_tick_get();   /* v174：每轮刷心跳节拍 */
        /* v167c：整循环重写（v167/v167b 踩坑记录）：
         *  ①空闲轮询 10ms → 1ms：W800 RX FIFO 仅 16 字节，10ms 节拍下主机
         *    突发写入在第一次轮询前就溢出丢尾字节（含换行）⇒ 命令不执行；
         *  ②v167 的心跳放外层循环顶 + 空闲路径 continue 进内层 ⇒ 线程困在
         *    内层、g_hb_ota 永不再刷新 ⇒ 30s 后 WDT 咬（用户实测）。
         *  现在：抽干在内层、心跳在【每轮外层】都续，结构无嵌套 continue。 */
        {
            int drained = 0;
            while (drained < 8 && bt_getc_timeout(&c, 20000)) {
                drained++;
                /* v179：RX 字节回显收进 dbg bit3（默认关）——WiFi/MQTT 全通后
                 * 这套 hex+fifo 噪声已无取证价值，反而淹没正常输出（用户反馈）。
                 * 需要字节级排障时 `dbg echo on` 临时打开。 */
                if (g_dbg_mask & 0x8u) {
                    extern void bt_mark(char c);
                    bt_mark('r');
                    bt_hex(c);
                    fifo_snapshot();
                }

                if (c == 0x1b) {                /* ESC=PC 弹幕噪声：清行缓冲 */
                    cmd_pos = 0;
                    continue;
                }
                if (c == '\n' || c == '\r') {
                    cmd_line[cmd_pos] = 0;
                    ota_cmd_exec(cmd_line);
                    cmd_pos = 0;
                    continue;
                }
                if (cmd_pos < sizeof(cmd_line) - 1) {
                    cmd_line[cmd_pos++] = (char)c;
                }
                /* v168：溢出不再清零（那会把已敲大半条的命令吃掉、尾巴变成
                 * 幽灵命令——[cmd] ? 83 实锤）。超长 simply 截断即可。 */
            }
            g_hb_ota = 1;                       /* G-18：命令通道心跳（每轮续） */
            { extern volatile unsigned int g_hb_seq; g_hb_seq++; }  /* v211：喂狗判据（不经 tick） */
            if (drained == 0) {
                beats++;                        /* 空闲拍（原 smoke/boot-reason 打印） */
                if (beats == 1) {
                    bt_mark('t');
                    bt_mark('m');
                    bt_mark('d');
                    rt_kprintf("[ota] smoke ok\n");
                    bt_mark('S');
                    {
                        extern void bt_str(const char *s2);
                        extern void bt_num(unsigned int v);
                        unsigned reason = (*(volatile unsigned int *)0x20047EFCu) & 0xFFu;
                        bt_str("\r\n[wdt] boot reason="); bt_num(reason);
                        bt_str(reason == 3u ? " (WDT BITE!)" : reason == 5u ? " (OTA)" :
                               reason == 4u ? " (ACTIVE)" : " (POWER_ON?)");
                        bt_str("\r\n");
                    }
                }
                rt_thread_mdelay(1);            /* v167b：空闲 1ms 轮询（FIFO 16B） */
            } else if (drained >= 8) {
                rt_thread_mdelay(1);            /* 可能还有数据：快点回来抽 */
            }
        }
    }
}

static int ota_init(void)
{
    /* G-18：WDT 30s 上膛（双心跳喂狗，见 wm_osal_rtt.c）——挂死自动复位 */
    {
        extern void wdt_setup_30s(void);
        wdt_setup_30s();
    }
    /* v178：起 WDT 看守线程（v174~v177 白忙三轮的教训：只写 entry 函数
     * 忘了 rt_thread_create+startup——插桩代码三查第一条：代码≠在跑） */
    {
        static struct rt_thread wdt_watch_tcb;
        static rt_uint8_t wdt_watch_stack[2048];
        rt_err_t we = rt_thread_init(&wdt_watch_tcb, "wdt_watch", wdt_watch_entry, RT_NULL,
                                     wdt_watch_stack, sizeof(wdt_watch_stack), 30, 10);
        if (we == RT_EOK) rt_thread_startup(&wdt_watch_tcb);
        bt_str("[wdt] watcher thread init ret=");
        bt_num((unsigned)we);
        bt_str("\r\n");
    }
    /* G-25：prio 4→15。铁证：直连路径的 ctrl 发送方=本线程(rt=4)>wpa(rt=5)
     * → sem release 唤醒本线程抢先 free 掉 execute 正在收尾的 r5 同步块
     * → eloop 超时链表踩已释放内存 → 后续命令永不 dispatch（wpa 栈采样
     * 恒在 eloop 等待+ota L253 断言 3612 次实锤）。
     * 位次对齐官方 wm_task_config.h（FreeRTOS 越大越高，MAX=16 实锤）：
     * 本线程主角色=命令解释器=官方 CLI(LOG/CLI=8)→rt15（垫片公式
     * rt=31-2*wm）；兼 OTA 收包(OTA_HTTP=7→rt17)。低于 wpa(rt5)/macsw(rt3)
     * 根除 free 竞争；高于 finsh/led(20)/idle(31)。 */
    rt_thread_init(&ota_thread, "ota", ota_entry, RT_NULL,
                   ota_stack, sizeof(ota_stack), 7, 10);
    rt_thread_startup(&ota_thread);
    return 0;
}
INIT_APP_EXPORT(ota_init);

int main(void)
{
    /* v189：fl_exec 已搬进 .ramcode 段（OTA 自搬不再跨段跳 flash），
     * 但 RAM 里那份要有人初始化——启动时先把 .ramcode 镜像搬进 RAM，
     * 此后 flm_write/flm_erase_region（传输期正常路径）与自搬都调 RAM 版。
     * 必须在任何 flm_* 调用前（更早也行：本段不依赖任何内核设施）。 */
    {
        extern unsigned char __ramcode_start[];
        extern unsigned char __ramcode_load[];
        extern unsigned char __ramcode_end[];
        unsigned int rsz = (unsigned int)(__ramcode_end - __ramcode_start);
        unsigned int k;
        for (k = 0; k < rsz; k++) __ramcode_start[k] = __ramcode_load[k];
    }
    *(volatile uint32_t *)0xE000E010u = 0x7u;   /* CORET ENABLE|TICKINT|CLK（tick 起跳点：timer init 已完成） */
    bt_mark('Z');
    while (1) {
        rt_thread_mdelay(500);
    }
}
