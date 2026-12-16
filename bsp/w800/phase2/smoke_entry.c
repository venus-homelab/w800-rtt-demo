/*
 * smoke_entry.c —— Phase2 融合链接的活链逼出 + 真机装配冒烟（2026-12-11）
 *
 * 官方启动序列（wm_system.c wm_start + wm_start_task 精读复刻）：
 *   wm_hal_irq_init → wm_drv_clock_init("rcc") → wm_soc_basic_init(rcc)
 *   → [wm_sys_init: wm_os_internal_init + SysTick(rt 自有，跳过)]
 *   → [wm_libc_init: srand(rng)]
 *   → wm_drv_flash_init("iflash") → wm_partition_table_init
 *   → wm_ft_param_init → wm_rf_check → wm_nvs_init("nvs")
 *   → wm_dt_auto_init_device → wm_components_init(=组件 init 段遍历)
 *   → main
 * 组件 init 段遍历我们不拉 wm_system.a（FreeRTOS 调用方），手动调
 * wm_event_init + wm_nm_core_init（官方 map 三个 phase 表里的必要项；
 * ota_http 用不上——OTA 走我们自己的 upd 通道）。
 * 每步 rt_kprintf 打点，真机串口逐步定位卡点。
 */
#include <rtthread.h>
#include <string.h>
#include "wm_wifi.h"          /* E 计划：wm_wifi_config_t / WM_WIFI_IF_STA（2026-12-13 补：
                              * 以前用 {char*,char*} 指针对充配置结构，set_config 必失败） */
#include <stdlib.h>   /* srand（原缺声明） */

/* v166：bt_* 裸 UART 通道（boot_trace.c）——探针打印走它（不经 console 锁） */
extern void bt_str(const char *s);
extern void bt_putc(char c);
extern void bt_mark(char c);
extern void bt_hex(unsigned int v);
extern void bt_num(unsigned int v);

/* 定义在 wm_osal_rtt.c（G-53 sem 释放者登记取证表），此处只是前向声明 */
extern unsigned smk_sem_tab_relcnt(int i, void **rel_caller);

/* ---- 手写 extern（已核对 SDK 头文件签名） ---- */
extern void        wm_hal_irq_init(void);
extern void       *wm_drv_clock_init(char *dev_name);
extern void        wm_soc_basic_init(void *rcc_dev);
extern int         wm_os_internal_init(void *arg);
extern void       *wm_drv_uart_init(const char *name, unsigned int rx, unsigned int tx);
extern void        wm_log_port_init(void);
extern void        soc_init(void);
extern void       *wm_drv_dma_init(char *dev_name);
extern void       *wm_drv_gpio_init(char *dev_name);
extern void       *wm_drv_pmu_init(char *dev_name);   /* R3: 射频上电/校准前提 */
extern int         wm_net_stack_init(void);           /* D计划: 显式建 lwIP netif(scan接收端) */
extern int         wm_hal_clock_disable(void *hal_dev, unsigned int gates);  /* B计划: 官方门控修正 */
extern unsigned int wm_drv_rcc_get_config_clock(void *dev, int type);        /* 调试用 */

/* wm_soc_memory 覆写用（前 3 字段与 wm_heap.h 的 wm_memory_layout_t 一致：
 * const char* + uint32_t + size_t，后续 caps/heap 字段不触碰） */
extern struct wm_soc_mem_stub {
    const char *mem_name;
    unsigned int start_address;
    unsigned int size_in_bytes;
} wm_soc_memory[];
extern void       *wm_drv_flash_init(char *dev_name);
extern int         wm_partition_table_init(void);
extern int         wm_ft_param_init(void);
extern int         wm_rf_check(void);
extern int         wm_nvs_init(const char *partition_name);
extern int         wm_dt_auto_init_device(void);
extern int         wm_event_init(void);
extern int         wm_nm_get_wifi_station_state(void);
/* G-3：垫片路径建探针（复现 wpa 的传参路径） */
typedef void *wm_os_task_t;
extern int wm_os_internal_task_create(wm_os_task_t *task, const char *name,
                                      void (*entry)(void *param), void *param,
                                      unsigned int stk, unsigned int prio, unsigned int flag);

/* B 路线的 scan 直驱（2026-12-11 深夜）：绕过 nm 状态机的 sync 等待，
 * 直接扫射频层。AP record 结构按 wm_wifi_types.h 手工对齐（bssid[6] 起）。 */
/* 2026-12-14：删掉这里的 smk_ap_record/smk_scan_cfg 手工结构体——
 * 与 SDK 真实结构逐字段错位（ssid 差 2 字节、channel/rssi 差更多），
 * wm_wifi_scan_start 收到的 bssid/freq 是栈垃圾（实测 SCAN 命令
 * bssid=9C:4F:00:00:00:00 freq=6000 result=-2 被拒）。
 * 现在直接用 wm_wifi.h 的 wm_wifi_scan_config_t / wm_wifi_ap_record_t。 */

/* 参数闭环探针前向声明（定义在文件尾） */
static void param_probe_entry(void *p);

/* ---- 组件 init 段遍历（官方 wm_component.h 机制的等价实现） ----
 * 锚点段名 _0/_5 保证 SORT 排序后位于组件表项（_1.._4）两端；
 * wm_nm_core_init 是 static，唯一入口就是它自己 .c 里的
 * .wm_component_init_3 段表项——必须走段遍历，不能直接 extern。 */
__attribute__((used, aligned(4), section(".wm_component_init_0")))
static char __smk_cinit_start[0];
__attribute__((used, aligned(4), section(".wm_component_init_5")))
static char __smk_cinit_end[0];

static void components_init_walk(void)
{
    typedef int (*cinit_fn_t)(void);
    extern char __smk_cinit_start[];
    extern char __smk_cinit_end[];
    char *p = __smk_cinit_start;
    while (p < __smk_cinit_end) {
        cinit_fn_t fn = *(cinit_fn_t *)(void *)p;
        rt_kprintf("[smk] cinit fn@%p\n", (void *)fn);
        fn();
        p += 4;
    }
}

/* G-8/G-9 异步取证+唤醒线程（2026-12-11 20:00，instructions 级定位后破局）：
 * tls_wl_init 尾段 tls_wl_hw_sleep@0x801de34 入口 sem_acquire(ctx+0xd30,-1)
 * 死等（MAC 中断链不来 → sem 永不来 → tls_wl_init 永不返回 → 13.5 打不出）。
 * 本线程独立跑：3s 后从垫片 name→param 表拿 macsw ctx，手工 release
 * ctx+0xd30 sem 放行（单变量实验）；之后每 2s 打 MAC/IABR/ISPR 铁证。 */
/* G-46：一次性连接线程——nm_start_wifi_station 同步阻塞调用在此跑，
 * ota 主流程不再被埋。 */
/* G-53（2026-12-13）：RF 周期唤醒 kicker——替代 g8watch 外挂唤醒（G-52 判决
 * 真凶=RF 睡眠，摘探针必在 ctrl 序列中途睡死）。由 conn 线程 spawn，单实例
 * 门闩防重发 wifi 累积：
 *   - 每 500ms tls_wl_power_save_awake(0, macsw_ctx)
 *   - ctx=smk_task_find_param("macsw")，判空重试（拿不到也活着等）
 *   - tick>8000 门控（G-47 教训：装配期 RF 未就绪打 wake 序列直接炸）
 *   - 内联 G-20 兜底：每 2s 查 g_ota_busy&&g_conn_t0 超 120s → busy=0
 * rev2（同日）：rev1 双轮零输出判定 → ①弃 bt_str 改 rt_kprintf（console
 * 路径两轮实证可见，bt 路径恰逢 ctrl/semcreate 弹幕区有吞字前科）；
 * ②prio 25→9（configMAX_PRIORITIES=16 语义反转实锤：wpa=13/tcpip=11/
 * event=10 全在 RTT 语义高位，25 有连接期饿死嫌疑）；③常驻不退出
 * （rev1 的 30s grace 恰在 43.5s nm 重连前出界=唤醒断供）。
 * rev3（同日）：psa 周期 500ms→2s + 首拍 P/p 夹逼 → 判决：psa 首发 4ms
 * 正常返回（无罪），第 2 发起死等 → 周期 psa 证伪（rev1 不发 psa 撑更久
 * =天然对照）。
 * rev4（同日，大哥拍板取证轮）：判决铁证 `[rf53] f=1 c=DEAD t=255 s=0`：
 * ①t=255(0xFF)=ctx+0xd30 野句柄实锤（SRAM 外，G-50 判决复活——垫片
 * sem_acquire 对它一直是防呆空转，psa 的"互斥"从未真正生效）；②f=1=
 * MAC 睡标志=1，**驱动在 boot 后自己睡过**（无人调 psa）；③纯读轮照样死在
 * SET_NETWORK 批次 → rev2/3 死因翻案：psa#2 是 no-op（标志已被 #1 清 0），
 * 真死因=连接流程在睡着的 MAC 上卡死，psa#1 的唤醒序列救不回。
 * rev5：kicker 提前到装配完成即起（不等 wifi 命令）——抓"谁在 t=X 调
 * sleep"（f 0→1 的时刻=睡眠触发实锤，对照官方 PM 定时器 10s 假设），
 * 并打 d30 野句柄原始值（sa，bt_hex）看它到底是什么。 */
/* 2026-12-13 resume-wifi：LED 里程碑。串口被堆取证/spam 灌满时 bt_putc 的
 * guard 会丢字符（实测 E25 三行全丢），LED 是唯一不被淹没的信道。
 * PB8 低电平亮；times=N 快闪 N 组（100ms/组）。 */
/* PB8 三寄存器实况读报（bt_str 裸通道）：af_sel/dir/data_en/data。
 * 用于确认 SDK 在连接过程中有没有改掉 PB8 的复用/方向（LED 无故不闪时抓现场）。 */
static void smk_led_gpio_report(const char *tag)
{
    volatile unsigned int *data    = (volatile unsigned int *)0x40011400u;
    volatile unsigned int *data_en = (volatile unsigned int *)0x40011404u;
    volatile unsigned int *dir     = (volatile unsigned int *)0x40011408u;
    volatile unsigned int *af      = (volatile unsigned int *)0x40011410u;
    bt_str("\r\n[ledgpio] ");
    bt_str(tag);
    bt_str(" af=");   bt_hex(*af & 0x100u);
    bt_str(" dir=");  bt_hex(*dir & 0x100u);
    bt_str(" den=");  bt_hex(*data_en & 0x100u);
    bt_str(" dat=");  bt_hex(*data & 0x100u);
    bt_str("\r\n");
}

static void smk_led_blink(int times)
{
    volatile unsigned int *data_en = (volatile unsigned int *)0x40011404u;
    volatile unsigned int *data    = (volatile unsigned int *)0x40011400u;
    int i;
    volatile unsigned int *dir = (volatile unsigned int *)0x40011408u;
    volatile unsigned int *af  = (volatile unsigned int *)0x40011410u;
    *af  &= ~(1u << 8);                /* af_sel：关复用（对齐 demo 验证过的三件套初始化） */
    *dir |= (1u << 8);                 /* dir=输出：只写 data_en 的话引脚停在输入模式，
                                        * data 锁存可读写但物理脚不驱动（灯不亮） */
    *data_en |= (1u << 8);
    for (i = 0; i < times; i++) {
        *data &= ~(1u << 8);              /* 亮 */
        /* 2026-12-13：忙等不用 mdelay——实测 nm_start 之后定时器系统死亡，
         * mdelay 永不返回（LED 冻住不闪、命令通道失联的根因）。
         * rt_hw_us_delay 走 CORET 忙等，不依赖调度器/定时器。 */
        rt_hw_us_delay(800000);           /* 亮 800ms（加大：不再可能看漏） */
        *data |= (1u << 8);               /* 灭 */
        rt_hw_us_delay(400000);           /* 灭 400ms：组内分隔 */
        rt_hw_us_delay(1500000);          /* 组间再停 1.5s：不同步骤的闪组不会混 */
    }
}

static void conn_thread_entry(void *param)
{
    struct conn_cfg_ { char ssid[33]; char pwd[65]; };
    struct conn_cfg_ *c = (struct conn_cfg_ *)param;
    /* v85：空密码 → NULL。官方 wm_nm_wifi_param_is_valid 对空串直接判负
     * （len < PWD_MIN），开放网络必须传 NULL（wm_nm_def.h 原话：
     * "if authenticate mode is open, password = NULL"）。 */
    struct { const char *ssid; const char *pwd; } cfg =
        { c->ssid, (c->pwd[0] ? c->pwd : RT_NULL) };
    /* 2026-12-13 resume-wifi（深夜关键修正）：nm_start 返回后【立即】E 计划，
     * 不再等 15s。实测：wm_nm_start_wifi_station 占用 nm 期间定时器系统死亡
     * ——LED 冻住不闪、ota 命令通道失联（bt_getc 之后的 mdelay(10) 永不返回）、
 * conn 线程自己的 mdelay(1000) 也永不返回。那 15 秒等待永远等不完，
     * E 计划在 v5~v8 里一次都没跑到（AP 侧从无关联）。
     * 每步 smk_led_blink 打 PB8 标记（CORET 忙等，不依赖定时器）：
     *   1 闪=conn 线程起动  2 闪=nm_start 返回  3 闪=进入 E 计划
     *   set_config 返回再 1 闪  connect 返回再 2 闪 */
    /* 2026-12-13 resume-wifi：v15~v18 用 E 计划（直连 wifi 层）验证了配置链
     * 已修好（set_config ret=0、wpa ctrl 三条命令 result=0），但 AP 侧无关联
     * ——E 计划绕过了 nm，而 nm 内部才包办 scan→associate→DHCP 全流程
     * （官方例程就是单次 wm_nm_start_wifi_station 然后轮询 state）。
     * v13/v14 nm_start 挂住不返回，怀疑正是当年断掉的 NVS/分区表链所致；
     * 该链已修（v18），改回官方路径重测。
     * LED：1=conn 起动，2=nm_start 返回，3=30s 观测窗结束。 */
    smk_led_blink(1);
    /* v46：官方保活——WM_WIFI_PS_NONE（射频不睡）。关联期 RF 沉睡是
     * "nm 长期 CONNECTING 最终 reason 1 断开"的根因候选；这是官方 API
     * （wm_wifi.h:330），替代 v43/v45 的 blob 黑魔法探针（那两条都炸）。 */
    {
        int psr = wm_wifi_set_ps(WM_WIFI_PS_NONE);
        rt_kprintf("[conn] set_ps(NONE) ret=%d\n", psr);
    }
    {
        int ret = wm_nm_start_wifi_station(&cfg);
        smk_led_blink(2);
        rt_kprintf("[conn] nm start ret=%d\n", ret);
    }
    {
        int i;
        /* 观测窗 30s：不查 state（r6 铁证——连接期 nm 忙，查询死等），
         * 窗后查一次（此时 nm 应已空闲）。
         * v138：窗内顺路采集 wpa ctrl STATUS（SDK 上下文安全，外部探测
         * 会挂死——v137 现场教训）。结果存全局缓冲，th/ver 命令读取。 */
        /* v141c：观测窗内【每秒查 state，一旦 DISCONNECTED(3) 立即 stop】——
         * reason 15 → state=3 → nm 的 disconnect_handle 会走 deinit 链
         * （free 毒源已清但 X 仍现）→ 立即 stop 阻止重连+减少暴露。 */
        /* v145：每秒查 state + 发 wpa PING（踢 eloop，G-53/r23-r24：
         * MAC ISR 事件无法唤醒 select 中的 eloop → auth 事件积压）。
         * DISCONNECTED(3) 时立即 stop 阻止重连。 */
        for (i = 0; i < 30; i++) {
            int st_now = wm_nm_get_wifi_station_state();
            if (st_now == 3) {
                extern int wm_nm_stop_wifi_station(void);
                int dr = wm_nm_stop_wifi_station();
                rt_kprintf("[conn] DISCONNECTED detected t=%ds, stop ret=%d\n", i, dr);
                break;
            }
            extern int send_to_wpa_supplicant_ctrl_iface(int type, const char *cmd, void *extra);
            int wr = send_to_wpa_supplicant_ctrl_iface(1, "PING", RT_NULL);
            if (i % 10 == 0)
                rt_kprintf("[conn] t=%ds state=%d PING=%d\n", i, st_now, wr);
            rt_thread_mdelay(1000);
        }
        {
            int st = wm_nm_get_wifi_station_state();
            rt_kprintf("[conn] state after 30s = %d (0=init 2=CONNECTED 4=GOT_IP)\n", st);
            /* v140：未 GOT_IP 则断开+堆快照（隔离重试泄漏实验）。
             * 断开后由外部 shell 重发 wifi 命令控制重试次数。 */
            if (st != 4) {
                extern int wm_nm_stop_wifi_station(void);
                int dr = wm_nm_stop_wifi_station();
                rt_thread_mdelay(500);   /* 等 free 完成 */
                unsigned int *h = (unsigned int *)0x20009698;   /* wm_heaps */
                rt_kprintf("[conn] stop ret=%d wm_heap: free=%u allocs=%u frees=%u\n",
                           dr, h[1], h[3], h[4]);
            }
        }
        smk_led_blink(3);
    }
    if (0)
    {
        /* v66/v141f：E 计划直连实验【关闭】——v141 实测 X 风暴毒源：
         * stop_wifi_station 之后还发 wm_wifi_connect，状态机错乱 →
         * E25 connect ret=0 → reason 15 → X 风暴（EPC=0）。 */
        /* E 计划：绕开 nm ctrl 路径直连 wifi 层
         * 2026-12-13 修正：以前传 {char*,char*} 指针对充 wm_wifi_config_t
         *（SDK 是 union+定长数组），set_config 必然 -20003；现引 wm_wifi.h
         * 用真实类型 memcpy 进数组（v18 根因修复后实测 ret=0）。 */
        int r2;
        smk_led_gpio_report("pre-E-plan");
        smk_led_blink(3);
        rt_kprintf("[conn] E 计划直连 wifi 层（nm_start 后立即，不等 15s）\n");
        {
            wm_wifi_config_t wcfg;
            rt_memset(&wcfg, 0, sizeof(wcfg));
            {
                unsigned i;
                for (i = 0; i + 1 < sizeof(wcfg.sta.ssid) && c->ssid[i]; i++)
                    wcfg.sta.ssid[i] = (uint8_t)c->ssid[i];
                for (i = 0; i + 1 < sizeof(wcfg.sta.password) && c->pwd[i]; i++)
                    wcfg.sta.password[i] = (uint8_t)c->pwd[i];
            }
            r2 = wm_wifi_set_config(WM_WIFI_IF_STA, &wcfg);
        }
        smk_led_blink(1);
        rt_kprintf("[conn]    E25 set_config ret=%d\n", r2);
        r2 = wm_wifi_connect();
        smk_led_blink(2);
        rt_kprintf("[conn]    E25 wm_wifi_connect ret=%d\n", r2);
    }
    /* 连接窗口收尾（G-20 兜底已内联进 rf53 kicker；rev2 kicker 常驻不退出） */
    {
        extern volatile unsigned char g_ota_busy;
        g_ota_busy = 0;
        rt_kprintf("[conn] done, conn window close (busy=0)\n");
    }
    /* 线程到此自行退出（RTT 中线程返回=删除） */
}

/* G-53 r8：conn 线程改静态栈（rt_thread_init，零 heap 依赖）——r7 铁证
 * ota 埋死在 conn_thread_spawn 内部（C 后无 c），r6/r7 环境漂移下 heap
 * 竞争是头号嫌疑（rfk 2048 先占+装配消耗后 conn 要 8192）。三点 bt_mark
 * 定位（1=init 后 2=startup 后 3=返回前；F=create/init 失败）。 */
static struct rt_thread conn_th;
static unsigned char conn_stack[8192];
int conn_thread_spawn(void *cfg)
{
    extern void bt_mark(char c);
    rt_err_t e = rt_thread_init(&conn_th, "conn", conn_thread_entry, cfg,
                                conn_stack, sizeof(conn_stack), 15, 10);
    bt_mark('1');
    if (e != RT_EOK) { bt_mark('F'); return -1; }
    bt_mark('2');
    rt_thread_startup(&conn_th);
    bt_mark('3');
    return 0;
}

static void g8_watch_entry(void *p)
{
    int i;
    unsigned int *mctx = RT_NULL;   /* G-15：macsw ctx 留给取证段用 */
    int wpa_released = 0;           /* G-15：G-14 与稀疏段共用，防重复 release */
    int awake_tried = 0;            /* G-17：RF 唤醒单发门闩（密采+稀疏共用） */
    rt_thread_mdelay(3000);
    for (i = 0; i < 3; i++) {
        extern volatile unsigned char g_hb_g8w;
        extern void *smk_task_find_param(const char *name);
        g_hb_g8w = 1;                   /* G-18：系统活性心跳（每轮续） */
        unsigned int *ctx = (unsigned int *)smk_task_find_param("macsw");
        if (ctx) {
            unsigned int semv = *(unsigned int *)((char *)ctx + 0xd30);
            extern int wm_os_internal_sem_release(void *sem);
            /* G-49：G9 段打印全改 bt_str 直写——G-48 实测: conn 线程在
             * nm_start 里阻塞时【持有 console 锁不放】→ ota/g8watch 的
             * rt_kprintf 全冻住(连 [G9]/spawn-ret 都打不出=静默死亡假象)。
             * bt_* 直写不依赖 console 锁(密集循环本就是 bt_*，冻结态仍可见) */
            {
                extern void bt_str(const char *s);
                extern void bt_hex(unsigned int v);
                bt_str("\r\n[G9] macsw ctx=");
                bt_hex((unsigned int)(rt_uintptr_t)ctx);
                bt_str(" hw_sleep_sem=");
                bt_hex((unsigned int)(rt_uintptr_t)semv);
            }
            mctx = ctx;
            /* G-48(修): 正规 wake 的时机门控——G-47 实测教训: 无门控的 psa 在
             * 装配期(t+3s, RF 未就绪)跑 wake 序列(PMU/MAC 寄存器+RF 重init)
             * 直接炸, 死得比 G-43/46 更早(g8watch 一条未打出)。G-17 当年设
             * tick>8000 门闩正为此。装配前只Release, wake 等 tick>8000。 */
            if (rt_tick_get() > 8000u) {
                extern int tls_wl_power_save_awake(int a, void *ctx);
                int pw = tls_wl_power_save_awake(0, (void *)ctx);
                {
                    extern void bt_str(const char *s);
                    extern void bt_num(unsigned int v);
                    bt_str("\r\n[G9] psa(0,ctx) ret=");
                    bt_num((unsigned)pw);
                }
            }
            /* G-39：安全门控——ctx+0xd30 可能读到瞬时垃圾（0x900 等），
             * release 垃圾句柄会钻进 shim 的 [G2]/[G1] 诊断 dump 路径把系统
             * 搞死；只 release 合法 RAM 指针且对象类型是 semaphore(2) 的句柄。 */
            if (semv >= 0x20000000u && semv < 0x20050000u &&
                (((struct rt_object *)semv)->type & 0x7Fu) == 2u) {
                int rr = wm_os_internal_sem_release((void *)semv);
                {
                    extern void bt_str(const char *s);
                    extern void bt_num(unsigned int v);
                    bt_str("\r\n[G9] release ret=");
                    bt_num((unsigned)rr);
                    bt_str(" -> hw_sleep wake");
                }
            } else {
                {
                    extern void bt_str(const char *s);
                    extern void bt_hex(unsigned int v);
                    bt_str("\r\n[G9] BAD sem=");
                    bt_hex(semv);
                    bt_str(" skip release (G-39 safe)");
                }
            }
            break;
        }
        rt_thread_mdelay(500);
    }
    /* G-12（2026-12-11 21:00）：wpa_supplicant task 已建（stack_frame 修复后
     * param 正常）但 wifi_init 没返回 = wpa task 的 sync_sem release 未发生
     * （task 建了未跑/跑不到 release）。代它完成：从表拿 wpa task_arg，
     * release task_arg[0]（sync_sem）→ wifi_init 的 sem_acquire 应醒。
     * 若 wifi_init 醒 = 先过河看 WPA2；wpa task 不跑的根因另案记录。 */
    /* G-48：G-14 整块注释掉（大哥指示）。理由：①G-45 实测连接成功时 G-14 的
     * release 就是被跳过的（sync=垃圾）——wifi_init 现在自己能走完
     * ([smk] 13.5 wifi_init=0 实锤)，G-14 是 G-12 时代的死脚手架；
     * ②它的 [G14] 打印还经常与别的输出交错吞字。留 1.5s 延时保持节拍。
     * 需要复活时取消注释即可。 */
#if 0
    for (i = 0; i < 30; i++) {
        extern void *smk_task_find_param(const char *name);
        unsigned int *wpa = (unsigned int *)smk_task_find_param("wpa_supplicant");
        if (wpa && wpa[0]) {
            unsigned int sv = wpa[0];
            rt_kprintf("[G14] wpa task 现 @t+%ds task_arg=%p sync=%p\n",
                       i + 4, (void *)wpa, (void *)sv);
            if (sv >= 0x20000000u && sv < 0x20050000u &&
                (((struct rt_object *)sv)->type & 0x7Fu) == 2u) {
                rt_thread_mdelay(2000);
                {
                    extern int wm_os_internal_sem_release(void *sem);
                    int r14 = wm_os_internal_sem_release((void *)sv);
                    rt_kprintf("[G14] release ret=%d -> wifi_init acquire 应醒\n", r14);
                    wpa_released = 1;
                }
            } else {
                rt_kprintf("[G14] BAD sync=%08x — skip (G-39 safe)\n", sv);
            }
            break;
        }
        rt_thread_mdelay(1000);
    }
#endif
    rt_thread_mdelay(1500);   /* G-48：原 G-14 之前的 1.5s 节拍保留 */
    /* G-15（2026-12-12）取证 v2：G-14 复跑判决 = wpa task 30s 未现、
     * wifi_init 无返回、[g8] rt_kprintf dump 8 条后停（疑 console 锁被卡死
     * 线程持有或 tick 死）。本版改 bt_* 裸机打印（无 console 锁依赖，系统
     * 冻结形态也可见）+ sem 计数表（垫片登记，配合 get_count 读当前值）+
     * ctx 标志位（0xd48=hw_sleep 已睡 / 0x8c=tls_wl_init 已返回）+
     * tick/CSR 活性——一发区分"单线程阻塞 vs 系统冻结"。
     * F 段教训：硬编码 data 地址随 link 漂移——本版只用 ctx 偏移（blob 同源
     * 稳定）与 CPU 核寄存器（0xE000E0xx 稳定），零 link 敏感地址。 */
    {
        extern void bt_str(const char *s);
        extern void bt_hex(unsigned int v);
        extern void bt_num(unsigned int v);
        extern int smk_sem_tab_get(int i, void **sem, void **caller);
        extern unsigned short wm_os_internal_sem_get_count(void *sem);
        for (i = 0; i < 40; i++) {
            extern volatile unsigned char g_hb_g8w;
            void *sv, *cv; int k;
            g_hb_g8w = 1;               /* G-18：系统活性心跳 */
            bt_str("\r\n[g8f] t="); bt_num(rt_tick_get());
            bt_str(" CSR="); bt_hex(*(volatile unsigned int *)0xE000E010);
            bt_str(" ISER="); bt_hex(*(volatile unsigned int *)0xE000E100);
            bt_str(" ISPR="); bt_hex(*(volatile unsigned int *)0xE000E200);
            bt_str(" IABR="); bt_hex(*(volatile unsigned int *)0xE000E300);
            bt_str(" ICSR="); bt_hex(*(volatile unsigned int *)0xE000ED04);
            if (mctx) {
                void *hs = *(void **)((char *)mctx + 0xd30);
                extern void wm_heap_block_info(void *p);
                bt_str("\r\n[g8f] ctx="); bt_hex((unsigned int)(rt_uintptr_t)mctx);
                bt_str(" d48="); bt_hex(*(unsigned char *)((char *)mctx + 0xd48));
                bt_str(" 8c="); bt_hex(*(unsigned char *)((char *)mctx + 0x8c));
                bt_str(" hwslp="); bt_hex((unsigned int)(rt_uintptr_t)hs);
                bt_str(" c="); bt_num(wm_os_internal_sem_get_count(hs));
                /* G-44：ctx 块履历——owner 是 macsw(还活着)还是 lwip(已释放复用) */
                wm_heap_block_info(mctx);
                /* G-50：ctx+0xd00~0xd4f 全邻域 dump——tls_wl_hw_init 写的是
                 * +0xd38 而全 blob 无 +0xd30 的写(calloc 块该处应恒 0 却读出
                 * 0x900)：一发定位真 sem 字段 offset(0xd28?/0xd38?)。 */
                {
                    extern void bt_hex(unsigned int v);
                    volatile unsigned int *cp = (volatile unsigned int *)((char *)mctx + 0xd00);
                    int q;
                    bt_str("\r\n[g8f] ctxn:");
                    for (q = 0; q < 20; q++) {
                        bt_str(" "); bt_hex(cp[q]);
                    }
                }
            } else {
                bt_str("\r\n[g8f] no macsw ctx");
            }
            /* G-20：ota 线程态（被 wpa rt=5 饿死=常驻 2/3；阻塞=1；已死=4/NONE）
             * G-32：补 sp+栈回溯——G-31 实战教训：ota 卡死在 smoke 深处时它自己
             * 就是命令通道（dump/wifi 全失联），只有 g8watch 能替它取证卡点 */
            {
                rt_thread_t ot = rt_thread_find("ota");
                if (ot) {
                    unsigned int *sp = (unsigned int *)ot->sp;
                    int k;
                    bt_str("\r\n[g8f] ota th=");
                    bt_hex((unsigned int)(rt_uintptr_t)ot);
                    bt_str(" stat=");
                    bt_num(ot->sched_thread_ctx.stat);
                    bt_str(" sp=");
                    bt_hex((unsigned int)(rt_uintptr_t)sp);
                    if (sp > (unsigned int *)0x20000000u && sp < (unsigned int *)0x20047000u) {
                        for (k = 0; k < 40; k++) {
                            unsigned int v = sp[k];
                            if ((v >> 24) == 0x08 && (v & 1u) == 0) {   /* 粗筛返回地址 */
                                bt_str(" ");
                                bt_hex(v);
                            }
                        }
                    }
                } else {
                    bt_str("\r\n[g8f] ota NONE");
                }
            }
            /* G-18：wpa 线程态取证 + G-24 穷人版栈回溯（sp 起前 10 字=返回
             * 地址链，0x08xxxxxx 对照 nm 符号即卡死点）+ G-19 堆断言计数 */
            {
                extern volatile unsigned int g_heap_assert_skips;
                rt_thread_t wt = rt_thread_find("wpa_supplicant");
                if (wt) {
                    unsigned int *sp = (unsigned int *)wt->sp;
                    int k;
                    bt_str("\r\n[g8f] wpa th=");
                    bt_hex((unsigned int)(rt_uintptr_t)wt);
                    bt_str(" stat=");
                    bt_num(wt->sched_thread_ctx.stat);
                    bt_str(" sp=");
                    bt_hex((unsigned int)(rt_uintptr_t)sp);
                    if (sp > (unsigned int *)0x20000000u && sp < (unsigned int *)0x20047000u) {
                        for (k = 0; k < 40; k++) {
                            unsigned int v = sp[k];
                            if ((v >> 24) == 0x08 && (v & 1u) == 0) {   /* 粗筛返回地址 */
                                bt_str(" ");
                                bt_hex(v);
                            }
                        }
                    }
                } else {
                    bt_str("\r\n[g8f] wpa NONE");
                }
                bt_str(" hskip=");
                bt_num(g_heap_assert_skips);
            }
            bt_str("\r\n[g8f] sems:");
            for (k = 0; smk_sem_tab_get(k, &sv, &cv) == 0; k++) {
                void *rc; unsigned rn;
                bt_str(" #"); bt_num(k);
                bt_hex((unsigned int)(rt_uintptr_t)sv);
                bt_str("/"); bt_num(wm_os_internal_sem_get_count(sv));
                rn = smk_sem_tab_relcnt(k, &rc);
                bt_str(" r"); bt_num(rn);
                bt_str("@"); bt_hex((unsigned int)(rt_uintptr_t)rc);
            }
            /* G-22：macsw 事件位实况（rt_event: ipc parent 32B + set@+32）——
             * connect 是否置过 mlme 位(1)/ps 位(256)；evt 句柄=*(ctx+0xd18) */
            if (mctx) {
                void *ev = *(void **)((char *)mctx + 0xd18);
                if (ev) {
                    bt_str("\r\n[g8f] evt=");
                    bt_hex((unsigned int)(rt_uintptr_t)ev);
                    bt_str(" set=");
                    bt_hex(*(volatile unsigned int *)((char *)ev + 32));
                } else {
                    bt_str("\r\n[g8f] evt NONE");
                }
            }
            /* G-47：RF 唤醒改为每轮都打（官方 API 幂等自平衡）——G-46 实测
             * hwslp=0x900(瞬时垃圾)时连接 t+32s 死亡，疑 MAC 卡睡眠态；
             * 一次性唤醒(G-17)踩不上点，改每 2s 一发保 RF 醒着。 */
            if (mctx && rt_tick_get() > 8000u) {
                extern int tls_wl_power_save_awake(int a, void *ctx);
                int r17;
                r17 = tls_wl_power_save_awake(0, (void *)mctx);
                bt_str("\r\n[G17] psa ret="); bt_num(r17);
                bt_str(" hwslp_c=");
                bt_num(wm_os_internal_sem_get_count(*(void **)((char *)mctx + 0xd30)));
            }
            /* G-20：connect 窗口 120s 上限——超时解除 g_ota_busy 恢复喂狗，
             * 防"合法握手被饿死的 ota 心跳连坐"变"永久免检挂死" */
            {
                extern volatile unsigned char g_ota_busy;
                extern unsigned int g_conn_t0;
                if (g_ota_busy && g_conn_t0 && rt_tick_get() - g_conn_t0 > 120000u) {
                    g_ota_busy = 0;
                    bt_str("\r\n[G20] conn window 120s cap -> busy=0");
                }
            }
            rt_thread_mdelay(2000);
        }
        /* 稀疏期（每 10s 一行，常驻）：tick 活性哨兵 + wpa task 迟到检测
         * （出现 → 等 2s（wifi_init 应已阻塞在 acquire）→ release sync_sem）
         * + G-17 兜底（密采期没触发时在此补发，共用 awake_tried 门闩）。 */
        {
            for (;;) {
                extern volatile unsigned char g_hb_g8w;
                extern void *smk_task_find_param(const char *name);
                unsigned int *wp2;
                g_hb_g8w = 1;           /* G-18：系统活性心跳（10s 节拍，30s 窗口充裕） */
                {
                    extern volatile unsigned char g_ota_busy;
                    extern unsigned int g_conn_t0;
                    if (g_ota_busy && g_conn_t0 && rt_tick_get() - g_conn_t0 > 120000u) {
                        g_ota_busy = 0;
                        bt_str("\r\n[G20] s: conn window 120s cap -> busy=0");
                    }
                }
                rt_thread_mdelay(10000);
                bt_str("\r\n[g8f] s t="); bt_num(rt_tick_get());
                if (mctx) {
                    bt_str(" d48="); bt_hex(*(unsigned char *)((char *)mctx + 0xd48));
                    bt_str(" 8c="); bt_hex(*(unsigned char *)((char *)mctx + 0x8c));
                }
                /* G-17（2026-12-12）：G-16 实测 200s 内 hwslp 计数恒 2 =
                 * power_save_awake 从未跑（官方 power_save 定时器 10*HZ=10s，
                 * 但 init 尾未 start，依赖后续驱动启动；RF 睡死 → MAC 中断
                 * 永不来 → connect 永不完成）。装配后 ~20s 手动补一发唤醒，
                 * 观察 hwslp+1 / ISPR/IABR 启动 / connect 完成链。 */
                if (mctx && !awake_tried && rt_tick_get() > 8000u) {
                    extern int tls_wl_power_save_awake(int a, void *ctx);
                    int r17;
                    awake_tried = 1;
                    bt_str(" [G17] psa(0,ctx)...");
                    r17 = tls_wl_power_save_awake(0, (void *)mctx);
                    bt_str(" ret="); bt_num(r17);
                    bt_str(" hwslp_c=");
                    {
                        extern unsigned short wm_os_internal_sem_get_count(void *sem);
                        bt_num(wm_os_internal_sem_get_count(*(void **)((char *)mctx + 0xd30)));
                    }
                }
                wp2 = (unsigned int *)smk_task_find_param("wpa_supplicant");
                if (wp2 && wp2[0] && !wpa_released) {
                    extern int wm_os_internal_sem_release(void *sem);
                    int r14;
                    bt_str(" [G14b] wpa_arg="); bt_hex((unsigned int)(rt_uintptr_t)wp2);
                    rt_thread_mdelay(2000);
                    r14 = wm_os_internal_sem_release((void *)wp2[0]);
                    bt_str(" rel="); bt_num(r14);
                    wpa_released = 1;
                }
            }
        }
    }
}

static void g3_probe_entry(void *p)
{
    rt_kprintf("[G3] entry_r0=%p want=0x61c3aa5 %s\n", p,
               (rt_uintptr_t)p == 0x61C3AA5u ? "PASS" : "***FAIL***");
}

int smk_is_assembled(void);
/* rtt main 的 wifi 命令入口：首次=完整装配，之后=只连 WiFi */
/* 文件级：smoke_entry 的装配状态（scan_probe 前置检查用） */
static int assembled = 0;
unsigned int g_conn_t0 = 0;   /* G-20：connect 窗口起点（g8watch 120s 上限巡检用） */
int smk_is_assembled(void) { return assembled; }

/* v158：连接凭据全局化——eapol_hook 的 PMK 强制替换实验要用 */
char g_conn_ssid[33];
char g_conn_pwd[65];

void smoke_entry(const char *ssid, const char *pwd)
{
    void *rcc;

    if (ssid && pwd) {
        unsigned int i;
        for (i = 0; i < 32 && ssid[i]; i++) g_conn_ssid[i] = ssid[i];
        g_conn_ssid[i] = 0;
        for (i = 0; i < 64 && pwd[i]; i++) g_conn_pwd[i] = pwd[i];
        g_conn_pwd[i] = 0;
    }
    /* v159：PMK 在连接前预算一次（绝不能放进 set_pmk 热点——PBKDF2 单次
     * 约 2 秒 CPU，连接风暴期每轮都跑必然咬看门狗，v158 实测 WDT 复位）。
     * 全局供 eapol_hook 的 set_pmk 强制注入用（memcpy 零成本）。 */
    if (g_conn_ssid[0] && g_conn_pwd[0]) {
        extern int pbkdf2_sha1(const char *passphrase, const unsigned char *ssid,
                               unsigned int ssid_len, int iterations,
                               unsigned char *buf, unsigned int buflen);
        extern unsigned char g_forced_pmk[];
        extern int g_force_pmk;
        unsigned int sl = 0;
        unsigned int k;
        char hx[80];
        static const char *hc = "0123456789abcdef";
        while (g_conn_ssid[sl] && sl < 32) sl++;
        if (pbkdf2_sha1(g_conn_pwd, (const unsigned char *)g_conn_ssid, sl,
                        4096, g_forced_pmk, 32) == 0) {
            g_force_pmk = 1;
            for (k = 0; k < 32; k++) {
                hx[k * 2] = hc[g_forced_pmk[k] >> 4];
                hx[k * 2 + 1] = hc[g_forced_pmk[k] & 0xf];
            }
            hx[64] = 0;
            rt_kprintf("[pmk] precomputed ssid=%s pmk=%s\r\n", g_conn_ssid, hx);
        }
    }

    /* G-18：装配链全程跑在本线程——入口续一次心跳；装配 G-16/17 实证
     * 2-3s 完成，30s 窗口充裕。connect 同步等待挂死则由 WDT 30s 救援。 */
    {
        extern volatile unsigned char g_hb_ota;
        g_hb_ota = 1;
    }
    /* G-53 rev6：取证 kicker 提到 smoke 入口——boot 自动装配首调即起
     * （rev5 放 15 步太晚：15 在 wifi 命令处理内，睡眠翻转时刻抓不到）。
     * 门闩 n==0 防重复 spawn。 */

    if (assembled) {
        /* 已装配过：只发连接请求（重复 init 大多防重入，但没必要再走） */
        rt_kprintf("[wifi] already assembled(assembled=%d @%p), connect %s\n",
                   assembled, (void *)&assembled, ssid);
        {
            /* 参数闭环探针（排查 wpa task_arg 读取垃圾） */
            rt_thread_t pt = rt_thread_create("pprobe", param_probe_entry,
                                              (void *)0xDEADBEEFu, 1024, 20, 10);
            if (pt) { rt_thread_startup(pt); rt_thread_mdelay(100); }
            else rt_kprintf("[pprobe] create fail\n");
        }
        {
            /* v111：这里也补 v85 的空密码→NULL 转换（v85 只修了 conn 线程
             * 分支，此分支漏了——"wifi SSIDA " 尾空格 → pwd="" → 官方
             * param_is_valid 拒绝 → ret=-3 config error） */
            struct { const char *ssid; const char *pwd; } cfg =
                { ssid, (pwd[0] ? pwd : RT_NULL) };
            int ret = wm_nm_start_wifi_station(&cfg);
            rt_kprintf("[wifi] start ret=%d state=%d\n", ret, wm_nm_get_wifi_station_state());
        }
        return;
    }

    /* step -1：内存共存地图（在 soc_init→wm_heap_init 之前生效）。
     * RTT 主堆占 __bss_end__~0x20028000（board.c）；wm_heap 只用 DRAM 区
     * 0x20028000~0x20046FF8（124KB，主栈 0x20047000 起 4KB 独立）。
     * [0](SRAM) 伪装成 PSRAM 名 → wm_heap_init 跳过（PSRAM 分支 caps|=INVALID）；
     * [1](DRAM) size 覆写 124KB（wm_heap_init 重算公式不减反准）。
     * 官方语义下 [0]=bss 后全 SRAM，与 RTT 堆撞车（两分配器同区必炸）。 */
    rt_kprintf("[smk] -1 heap coexist map\n");
    wm_soc_memory[0].mem_name = "PSRAM";
    wm_soc_memory[1].size_in_bytes = 0x1F000u - 4u;

    /* step 0：官方 soc_init 等价——wm_heap_init + 组件 init0 段遍历 +
     * wm_log_port_init(g_log_uart，否则 __assert_fail 文本被吞) + cxx + log */
    rt_kprintf("[smk] 0 soc_init\n");
    soc_init();
    rt_kprintf("[smk] 0.5 log_port_init\n");
    wm_log_port_init();

    rt_kprintf("[smk] 1 irq_init\n");
    wm_hal_irq_init();

    rt_kprintf("[smk] 2 clock_init\n");
    rcc = wm_drv_clock_init("rcc");
    rt_kprintf("[smk]   rcc=%p\n", rcc);

    rt_kprintf("[smk] 2.5 irq_bridge\n");
    {
        extern void irq_bridge_init(void);
        irq_bridge_init();               /* 必须在驱动 init 前：让 attach_sw_vector 的槽位检查通过 */
        extern void wdt_irq_attach(void);
        wdt_irq_attach();                /* G-30rev2：桥接后挂 WDT expiry#1 ISR（真喂狗） */
    }

    rt_kprintf("[smk] 3 pmu/dma/gpio init\n");
    /* 官方 soc_basic_init 拆分版：其 clock 门控关闭清单与注释矛盾（可能关掉
     * 在用的 UART0/CORET 门控 → console 死，2026-12-11 实证挂在它尾部），
     * 故只做设备层 init（门控 reset 后默认全开，不关只费电）。
     * R3（2026-12-11 反汇编推断）：pmu 是射频上电/校准链前提——scan 的
     * MAC 中断 0 pending 疑似射频未上电。 */
    {
        void *pmu = wm_drv_pmu_init("pmu");
        rt_kprintf("[smk]   pmu=%p\n", pmu);
    }
    wm_drv_dma_init("dma");
    wm_drv_gpio_init("gpio");

#ifdef FL_B_PLAN_GATE
    /* B 计划（R3 备选）：官方 soc_basic_init 门控清单修正版（真调用）。
     * 官方版注释说 except uart0,uart1 但代码把 UART0/UART1 也 disable
     * （wm_soc_init.c:44，v14 console 死根因）。本修正：官方同样的
     * 省电清单 **去掉 bit1/bit2**，且不动 RF_CFG(b9)/GPIO(b11)/CORET。
     * 位值对齐 wm_soc_cfgs.h（WM_RCC_*_GATE_EN = WM_BIT(n)）。
     * 用法：-DFL_B_PLAN_GATE 重编 wm_flash/smoke 全链。 */
    if (rcc) {
        /* wm_drv_clock_ctx_t 首字段即 hal_dev（rcc_dev->drv 转 ctx） */
        void *hal = *(void **)rcc;         /* drv_ctx = rcc_dev->drv; hal = &drv_ctx->hal_dev */
        unsigned int gates = (1u<<0)|(3u<<3)|(1u<<7)|(1u<<8)|(1u<<10)|
                             (1u<<12)|(1u<<13)|(1u<<14)|(1u<<15)|(1u<<16)|
                             (1u<<17)|(1u<<18)|(1u<<19)|(1u<<20)|(1u<<21);
        int gr = wm_hal_clock_disable(hal, gates);
        rt_kprintf("[smk]   B plan gate disable ret=%d (hal=%p gates=%08x)\n",
                   gr, hal, gates);
    }
#endif

    rt_kprintf("[smk] 4 os_internal_init\n");
    wm_os_internal_init(RT_NULL);

    rt_kprintf("[smk] 5 srand\n");
    srand((unsigned)rt_tick_get());

    rt_kprintf("[smk] 6 flash_init\n");
    wm_drv_flash_init("iflash");

    rt_kprintf("[smk] 7 partition_table_init\n");
    wm_partition_table_init();

    rt_kprintf("[smk] 8 ft_param_init\n");
    wm_ft_param_init();

    rt_kprintf("[smk] 9 rf_check\n");
    wm_rf_check();

    rt_kprintf("[smk] 10 nvs_init\n");
    wm_nvs_init("nvs");

    rt_kprintf("[smk] 11 dt_auto_init\n");
    wm_dt_auto_init_device();
    /* 2026-12-13 resume-wifi：dt_auto_init 会把 I2C/ADC 驱动初始化并开它们的
     * VIC 中断（实测 iser 从 0x02000000 变成含 bit10/bit11），但这两个外设
     * 在 WiFi 链上根本不用，且我们的移植里没有对应 handler——SDK ISR 出口
     * （csi_kernel_intrpt_exit→rt_interrupt_leave）会重开中断，挂起的
     * 无主中断立即嵌套重入→栈被无限嵌套耗尽→EPC=0 X 风暴（实测 190 次/秒）。
     * 精确关掉 I2C(10)/ADC(11)，现场打印 ISER/ISPR/IABR 留证。
     * VIC 基址：ISER=0xE000E100 / ICER=0xE000E104 / ISPR=0xE000E200 /
     * IABR=0xE000E300（与 irq_bridge_init 同款实锤）。 */
    {
        volatile unsigned int *VIC_ISER = (volatile unsigned int *)0xE000E100u;
        volatile unsigned int *VIC_ICER = (volatile unsigned int *)0xE000E180u;
        /* 2026-12-14：补开 WiFi 射频链需要的中断。
         * 实测 v20：dt_auto_init+wifi_init 后 ISER 只剩 a200000a
         * （MAC1/SEC3/CRYPTION27/PMU29），RF_CFG(2)/DMA(4-9) 一直没人开——
         * v6 把旧的预使能删了（当时配置链断，根本没测到扫描）。
         * 后果：wm_wifi_scan_start 挂住不返回、[vic] IABR bit1(MAC) 恒 0。 */
        volatile unsigned int *VIC_ISPR = (volatile unsigned int *)0xE000E200u;
        volatile unsigned int *VIC_IABR = (volatile unsigned int *)0xE000E300u;
        unsigned int iser0 = VIC_ISER[0], ispr0 = VIC_ISPR[0], iabr0 = VIC_IABR[0];
        rt_kprintf("[irq] before: iser=%08x ispr=%08x iabr=%08x\n", iser0, ispr0, iabr0);
        VIC_ICER[0] = (1u << 10) | (1u << 11);   /* I2C + ADC */
        VIC_ISER[0] |= (1u << 1) | (1u << 2) | (1u << 3) |
                       (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) |
                       (1u << 8) | (1u << 9);
        rt_kprintf("[irq] mask I2C/ADC + enable MAC/RF/SEC/DMA: iser=%08x ispr=%08x iabr=%08x\n",
                   VIC_ISER[0], VIC_ISPR[0], VIC_IABR[0]);
    }

    rt_kprintf("[smk] 12 event_init 跳过（组件表里有，避免重复创建/删队列）\n");

    rt_kprintf("[smk] 13 components_init (段遍历: event_init + nm_core_init)\n");
    components_init_walk();


    /* G-3（2026-12-11 18:25）：entry r0 传参最后一跳自检。
     * param_probe（直接 rt_thread_create）早已 PASS；wpa 走垫片 task_create
     * 路径（wm_os_internal_task_create 包 user_data/freefun）却拿到垃圾
     * → 用**同一条垫片路径**建探针复现。r0≠0xG3MAGIC = 传参腐烂实锤。 */
    {
        wm_os_task_t g3t;
        int rc = wm_os_internal_task_create(&g3t, "g3probe", g3_probe_entry,
                                            (void *)0x61C3AA5u, 2048, 20, 0);
        rt_kprintf("[smk] 13.6 g3probe create=%d\n", rc);
    }

    /* F-3（2026-12-11 19:25，接 G-8 实锤）：wm_wifi_init 顶层链会卡在
     * wpa_supplicant_add_iface 中段；G-8 实证 F-3 路径 driver init 真让
     * hw_init 完整跑过（MAC+0x44=芯片ID+MAC+0x30=7）。F-3 = 复刻官方
     * driver_w800.c wm_wifi_driver_init 精简版直起 driver 层（绕 wpa 栈），
     * netif 由 net_stack_init（D 计划）补建。
     * 常量对齐官方：prio=14(WM_TASK_PRIO_MAX-2)、stk=3072、tx=7/rx=3、
     * tx_gain[84](WM_FT_TX_GAIN_LEN=28*3)、mac[6](WM_MAC_TYPE_STA=0)。
     * 13.4 = G-8/G-9 异步取证线程（drv_init 前建，卡死也能看现场）。 */
    {
        /* G-52（收官实验）：g8watch 整链摘除——它 rt=1 最高优先级 + G9/G17
         * 的 psa/release + 密集循环的野句柄读(ctx+0xd30 实为扫描信道表,
         * 读到 0x900 还强行 sem_get_count)，每个"0x900 轮"都在第一拍后死,
         * 每个"有效轮"(G-44/45)活 82s——探针干扰是头号嫌疑。
         * 纯净流程若活过 t+33s 且连上 ⇒ 探针即凶手; 若仍死 ⇒ 流程自身问题。 */
#if 0
        extern void g8_watch_entry(void *p);
        wm_os_task_t g8t;
        int gc = wm_os_internal_task_create(&g8t, "g8watch", g8_watch_entry,
                                            RT_NULL, 2048, 25, 0);
        rt_kprintf("[smk] 13.4 g8watch create=%d\n", gc);
#endif
        rt_kprintf("[smk] 13.4 g8watch DISABLED (G-52 clean run)\n");
    }
    /* H-3（2026-12-11 20:45）：回到官方顶层链。F-3 绕 wpa=connect 无人处理
     * （E 计划实证 ctrl iface 消息需要 wpa_supplicant 线程）；WPA2 握手
     * 主力在 macsw blob（EAPOL rx + CCMP），但协议状态机必须 wpa 线程跑。
     * 顶层 wifi_init 链：wpa_supplicant_init → sync_sem（stack_frame 修复后
     * release 正常）→ sem_acquire 通过 → add_iface → driver init →
     * tls_wl_init → hw_sleep 死等（G-9 唤醒上场）→ wpa task create →
     * wifi_init 完成 → 14 nm_start → connect → WPA2 全协议。 */
    extern int wm_wifi_init(void);
    int wi = wm_wifi_init();
    /* 2026-12-13 resume-wifi：macsw blob 自带日志开关——官方 driver init 的
     * drv_cfg.show_info=1（wpa 日志等级非 ERROR 时置位）会把 blob 的内部打印
     * 打开，走 SDK printf → uart0 裸通道刷屏（81KB 二进制/几秒，淹没所有诊断
     * 输出）。wifi_init 返回后立刻关掉它。 */
    {
        extern unsigned char g_wifi_log_enable;   /* libmacsw bss 符号 */
        rt_kprintf("[smk] macsw log_enable=%u (保活，conn 期开)\n", g_wifi_log_enable);
    }
    rt_kprintf("[smk] 13.5 wifi_init=%d (H-3 官方顶层链)\n", wi);
    /* v130：修 ext_callback 链表自环（v129 实锤：tcpip 死循环在
     * netif_invoke_ext_callback 遍历——lwip_netif_ext_status.next 指向
     * 自身。lwip 的 netif_add_ext_callback 注册后 head.next=&cb、cb.next
     * 应=NULL（单节点），实测被写成 cb.next=cb 自身。次序：注册发生在
     * netifapi 链路激活之前，这里统一把 next 置 NULL（单节点语义）。 */
    {
        extern volatile unsigned int g_dbg_mask;
        /* lwip_netif_ext_status 在 liblwip_rtt.a 内（static）——
         * 通过符号地址修复：nm 查不到，用链接脚本导出？不可行。
         * 改为【运行时探测】：netif_invoke_ext_callback 死循环的根因
         * 是我们注册的 lwip_netif_ext_callback 节点自环。
         * 用 netif_remove_ext_callback 不可行（同样 static）。
         * 最终方案：v130b 在 wm_netif_lwip.c 的注册函数后面直接写
         * （见 sys_arch_rtt.c 的 v130 修复）。 */
    }
    /* G-16：net_stack_init 与 drv_init 解耦（幂等，先建 netif） */
    {
        extern int wm_net_stack_init(void);
        /* v131：幂等防重入门闩——net_stack_init 内部链路（tcpip_init +
         * netif_add_ext_callback）被二次调用时：tcpip_init 的 mbox 重复
         * 已由 v104 门闩挡住，但 netif_add_ext_callback 二次注册会让
         * ext_callback 链表自环（next=自己）→ tcpip 死循环在
         * netif_invoke_ext_callback 遍历 → nm 等 API_CALL 永等 → IP 不通
         * （v129/v130 栈帧实锤）。这里保证整条 init 只跑一次。 */
        /* v131 定论：nm_core_init（components_init 内）已调过
         * wm_net_stack_init（tcpip_init + ext_callback 注册）。这里若再调，
         * netif_add_ext_callback 二次注册会让回调链表自环（next=自己）→
         * tcpip 死循环在 netif_invoke_ext_callback → nm 等 API_CALL 永等
         * → IP 层不通（v129/v130 栈帧实锤）。故 13.5b 永久跳过。 */
        rt_kprintf("[smk] 13.5b net_stack_init SKIP (nm_core 已建链，防自环)\n");
    }
    {
        extern int wm_wifi_drv_init(void *cfg);
        extern int wm_ft_get_tx_gain(void *gain);
        extern int wm_sys_get_mac_addr(int type, void *mac, int len);
        struct smk_drv_cfg {
            unsigned int task_prio;
            unsigned int task_stk_size;
            unsigned char  tx_buf_cnt;
            unsigned char  rx_buf_cnt;
            unsigned char *tx_gain;
            unsigned char *mac_addr;
            unsigned char *ver;
            unsigned char  show_info;
            unsigned char  tempcomp_flag;
            unsigned char  psm_chipsleep_flag;
            void (*disasso_event_callback)(void);
            void (*scan_completed_callback)(void);
            void (*asso_event_callback)(void);
            void (*update_stat_callback)(void);
            void (*external_auth_callback)(void);
            void (*rx_mgmt_callback)(void);
            void (*softap_failed_callback)(void);
            void (*mic_err_callback)(void);
            void (*unknown_sta_callback)(void);
        } cfg;
        static unsigned char gain[84];
        static unsigned char mac[6];
        rt_memset(&cfg, 0, sizeof(cfg));
        wm_ft_get_tx_gain(gain);
        wm_sys_get_mac_addr(0, mac, 6);
        /* r14：MAC 打印——ft 区已毁（历次 --erase），wm_ft_get_mac_addr 读出
         * 值从未暴露。若全零/无效：AP 拒无效 MAC = deauth reason 2 完美解释
         * （且几十轮连接同用该 MAC → AP 侧认证状态混乱/疲劳统一解释）。 */
        rt_kprintf("[smk] mac=%02x:%02x:%02x:%02x:%02x:%02x (ret src=ft)\n",
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        cfg.task_prio     = 14;
        cfg.task_stk_size = 3072;
        cfg.tx_buf_cnt    = 7;
        cfg.rx_buf_cnt    = 3;
        cfg.tx_gain       = gain;
        cfg.mac_addr      = mac;
        /* G-16：H-3 顶层链成功时 driver init 已在 add_iface 内完成（jsr 经
         * driver_ops.init），此处再调会用全 NULL 回调表覆盖 wpa 注册的
         * scan/asso/disasso 回调 → 只在 wifi_init 失败时走 F-3 fallback。 */
        if (wi == 0) {
            rt_kprintf("[smk] 13.5c skip drv_init (H-3 已含, 防 NULL 回调覆盖)\n");
        } else {
            int dr = wm_wifi_drv_init(&cfg);
            rt_kprintf("[smk] 13.5c drv_init=%d (F-3 fallback)\n", dr);
        }
    }


    /* v163：连接幂等闸门。实测（用户观察）：首连成功后再发 wifi 命令必失败
     * ——已 GOT_IP 状态下重走 wm_nm_wifi_station_start 会与 nm 状态机冲突。
     * 策略（用户方案）：
     *   已连接(CONNECTED=2/GOT_IP=4) + 同 SSID → 直接返回（幂等，啥也不干）
     *   已连接 + 不同 SSID → 先 disconnect 等断开再继续下述连接流程
     *   未连接 → 原流程
     * 当前 SSID 读 nm 侧 sta_config（wm_wifi_get_config 官方 API，不摸地址）。 */
    if (ssid) {
        int st_now = wm_nm_get_wifi_station_state();
        if (st_now == 2 || st_now == 4) {
            wm_wifi_config_t cur;   /* 官方 union：sta.ssid[] 读当前配置 */      /* 官方 union：sta.ssid[] 读当前配置 */
            int same = 0;
            rt_memset(&cur, 0, sizeof(cur));
            if (wm_wifi_get_config(WM_WIFI_IF_STA, &cur) == 0) {
                unsigned int i;
                for (i = 0; i < 32; i++) {
                    if (cur.sta.ssid[i] != (unsigned char)ssid[i]) break;
                    if (!ssid[i]) { same = 1; break; }
                }
            }
            if (same) {
                rt_kprintf("[smk] 0 already connected (state=%d) same ssid -> skip\n", st_now);
                {
                    extern volatile unsigned char g_hb_ota;
                    g_hb_ota = 1;   /* 续心跳即可返回 */
                }
                return;
            }
            rt_kprintf("[smk] 0 connected(state=%d) but different ssid -> disconnect first\n", st_now);
            {
                extern int wm_wifi_disconnect(void);
                int w;
                wm_wifi_disconnect();
                for (w = 0; w < 50; w++) {          /* 等断开，最多 5s */
                    if (wm_nm_get_wifi_station_state() != 2 &&
                        wm_nm_get_wifi_station_state() != 4) break;
                    rt_thread_mdelay(100);
                }
                rt_kprintf("[smk] 0 disconnect done, state=%d\n",
                           wm_nm_get_wifi_station_state());
            }
        }
    }

    if (ssid) {
        /* G-46：连接流程搬到一次性线程。G-45 实锤：wm_nm_start_wifi_station 是
         * 同步阻塞调用(等 nm 回复sem)——而连接其实成功了(nm "is connected"、
         * wpa 4-way 过、PMK 修复生效)，阻塞的只是调用方 ota 线程自己! 它永埋
         * 在里面 → 命令通道死 → wifi info/mqtt 全不能用。搬走后 ota 立即返回，
         * 命令通道随时可用，连接在 conn 线程里跑完。 */
        rt_kprintf("[smk] 14 wifi_station_start ssid=%s (spawn conn thread)\n", ssid);
        {
            struct conn_cfg { char ssid[33]; char pwd[65]; };
            static struct conn_cfg cc;   /* 静态：线程存活期内有效 */
            int ci;
            for (ci = 0; ci < 32 && ssid[ci]; ci++) cc.ssid[ci] = ssid[ci];
            cc.ssid[ci] = 0;
            for (ci = 0; ci < 64 && pwd[ci]; ci++) cc.pwd[ci] = pwd[ci];
            cc.pwd[ci] = 0;
            {
                extern volatile unsigned char g_ota_busy;
                extern unsigned int g_conn_t0;
                g_ota_busy = 1;
                g_conn_t0 = rt_tick_get();
                rt_kprintf("[smk]    conn window open (busy=1)\n");
            }
            {
                extern int conn_thread_spawn(void *cfg);
                extern void bt_mark(char c);
                int cr;
                bt_mark('C');   /* G-53 r7：spawn 夹逼（ota 埋点定位） */
                cr = conn_thread_spawn(&cc);
                bt_mark('c');
                rt_kprintf("[smk]    conn thread spawn ret=%d\n", cr);
            }
        }
    } else {
        rt_kprintf("[smk] 14 skip station_start (assembly-only)\n");
        /* D 计划（2026-12-11 16:20 诊断：netif=NULL 是 scan 死等根因）：
         * wpa sync sem 被防呆吞掉 → wm_wifi_init 提前 return → netif 未建。
         * 显式补建 lwIP net stack（幂等，nm 消息路径还会再用）。 */
        {
            int wi = wm_wifi_init();
            int ns = wm_net_stack_init();
            rt_kprintf("[smk] 14.5 wifi_init=%d net_stack_init=%d\n", wi, ns);
        }
    }
    /* G-53 r7：15 步去掉 state 查询（rev6 铁证：此查询死等 nm 回复，nm 正被
     * conn 的 nm_start 占着 → ota 埋死=命令通道死）。state 由 kicker probe
     * 每 2s 持续供给，这里不再与 conn 竞争 nm。 */
    rt_kprintf("[smk] 15 (assembly done)\n");
    {
        extern void bt_mark(char c);
        bt_mark('V');   /* r7：15 步到达标记（bt 抗吞） */
    }
    assembled = 1;
    {
        extern volatile unsigned char g_ota_busy;
        g_ota_busy = 0;   /* G-20：smoke 返回（连接等待结束）恢复常规喂狗 */
        rt_kprintf("[smk]    conn window close (busy=0)\n");
    }
}

/* 2026-12-11: 参数传递闭环探针——验证 rt_thread_create 的 param 到 entry r0
 * 是否保真（wpa_supplicant_task 读到垃圾 sync_sem 的根因排查）。
 * 在 wifi 命令里同步调用：创建后 mdelay 100 让新线程跑完再返回。 */
static void param_probe_entry(void *p)
{
    rt_kprintf("[pprobe] got=%08x want=deadbeef %s\n", (unsigned)(rt_uintptr_t)p,
               ((rt_uintptr_t)p == 0xDEADBEEFu) ? "PASS" : "***FAIL***");
}

/* B 路线：scan 直驱——wifi 命令带 "scan" 参数时跑（nm sync 死等的绕行验证） */
void scan_probe(void)
{
    wm_wifi_scan_config_t cfg;
    unsigned short n = 0;
    int ret, i;

    /* 2026-12-11: scan 依赖装配（wm_heap_init/wifi_init）——未装配则先跑
     * 默认 AP 装配路径（否则 wm_heap 断言 heap.end==NULL）。 */
    {
        if (!smk_is_assembled()) {
            rt_kprintf("[scan] not assembled yet, assembly only (no station)\n");
            smoke_entry(NULL, NULL);   /* NULL ssid = 仅装配不连（v38 避 double-init） */
        }
    }

    rt_memset(&cfg, 0, sizeof(cfg));
    cfg.scan_type = WM_WIFI_SCAN_TYPE_ACTIVE;
    cfg.scan_time.active.min = 100;
    cfg.scan_time.active.max = 200;
    cfg.home_chan_dwell_time = 20;

    /* 2026-12-11: VIC 诊断（B 路线 continued）——MAC IRQ(1) 的使能/激活/挂起位 */
    {
        /* VIC 基址 0xE000E100（TSPR@0xE000EC10 - 0xB10 实锤）：
         * ISER=+0x000 IABR=+0x200 ISPR=+0x100 */
        rt_kprintf("[vic] ISER[0]=%08x bit1(MAC en)=%u\n",
                   *(volatile unsigned int *)0xE000E100u,
                   (*(volatile unsigned int *)0xE000E100u >> 1) & 1u);
        rt_kprintf("[vic] IABR[0]=%08x bit1(MAC act)=%u\n",
                   *(volatile unsigned int *)0xE000E300u,
                   (*(volatile unsigned int *)0xE000E300u >> 1) & 1u);
        rt_kprintf("[vic] ISPR[0]=%08x bit1(MAC pend)=%u\n",
                   *(volatile unsigned int *)0xE000E200u,
                   (*(volatile unsigned int *)0xE000E200u >> 1) & 1u);
    }
    /* 2026-12-11: R2 无人值守安全版——block=0 非阻塞 + 5s 轮询取结果。
     * block=1 曾两次把设备拖死（v40/R1：macsw 内 sem 死等毒连 ota 线程）。
     * 纪律：无人值守期只允许非阻塞+自带超时的形态。 */
    rt_kprintf("\r\n[SCAN] start (block=0 safe)...\n");
    ret = wm_wifi_scan_start(&cfg, 0);
    rt_kprintf("[scan] start ret=%d\n", ret);
    if (ret != 0) return;

    for (i = 0; i < 50; i++) {          /* 最多 5s（100ms×50） */
        n = 0;
        if (wm_wifi_scan_get_ap_num(&n) == 0 && n > 0) break;
        rt_thread_mdelay(100);
        if ((i % 10) == 9)
            rt_kprintf("[SCAN] poll %d ISPR=%08x\n", i,
                       *(volatile unsigned int *)0xE000E200u);
    }
    if (n == 0) { rt_kprintf("\r\n[SCAN] timeout no APs\n"); return; }

    {
        static wm_wifi_ap_record_t aps[16];
        unsigned short cnt = n;
        rt_memset(aps, 0, sizeof(aps));
        ret = wm_wifi_scan_get_ap_records(&cnt, aps);
        rt_kprintf("\r\n[SCAN] records ret=%d got=%u\n", ret, cnt);
        for (i = 0; i < cnt && i < 16; i++) {
            rt_kprintf("[SCAN] AP[%d] ch=%u rssi=%d ssid=%s mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
                       i, aps[i].primary, aps[i].rssi, aps[i].ssid,
                       aps[i].bssid[0], aps[i].bssid[1], aps[i].bssid[2],
                       aps[i].bssid[3], aps[i].bssid[4], aps[i].bssid[5]);
        }
    }
}

/* ================= Phase 5：MQTT 直连冒烟（2026-12-11 G-goal R3 离线备） =================
 * 路线：SDK paho-mqtt 封装层直连（libmqtt.a 全符号已就绪）。
 * 触发：wifi 命令带 "mqtt" 参数 → mqtt_probe()。
 * broker：CONFIG_BROKER_URL（官方同款 <broker-ip>:1883）。 */
extern void *wm_mqtt_client_init(void *config);
extern int   wm_mqtt_client_connect(void *handle);
extern int   wm_mqtt_client_disconnect(void *handle);
extern int   wm_mqtt_client_publish(void *handle, const char *topic,
                                    const char *msg, unsigned short len,
                                    unsigned char qos, unsigned char retain);
extern int   wm_mqtt_client_subscribe(void *handle, const char *topic, unsigned char qos);
extern void *wm_drv_adc_init(char *dev_name);
extern int   wm_drv_thermal_sensor_read_temperature(void *dev, int *temp);

/* v162：串口指定的 broker 地址（`mqtt mqtt://x.x.x.x:1883`）——运行时态，
 * 不写死任何地址/凭据进仓库。 */
char g_broker_uri[128];

/* v166：探针搬到一次性线程（同 G-46 连接架构）——实测 blob 的
 * wm_mqtt_client_connect 在 TCP 建连成功后【无超时死等 CONNACK】
 * （192.168.31.6 broker 回程不通的场），把 ota 线程（命令通道+心跳源）
 * 堵死 → 命令全静默 + WDT 30s 咬。独立线程 + bt_* 裸通道后：
 * 命令立即返回、现场随时可 th 观测、复位不再连坐。 */
static void mqtt_probe_impl(void)
{
    /* uri 首字段对齐 wm_mqtt_client_config_t */
    struct {
        char *uri;
        char *client_id;
        char *username;
        char *password;
        int   auth_mode;
        char *ca, *cert, *key, **alpn;
        char *will_topic, *will_msg;
        unsigned char will_qos, will_retain;
        unsigned short keep_alive;
        unsigned char clean_session;
        unsigned char debug;
    } cfg;

    rt_memset(&cfg, 0, sizeof(cfg));
    /* v133c：broker=本机 .6（与官方 wmsdk_config.h 的 CONFIG_BROKER_URL 同源；
     * 本机局域网地址，非敏感） */
    /* v162：broker URI 运行时由串口命令 `mqtt <uri>` 指定（不入库） */
    cfg.uri          = g_broker_uri[0] ? g_broker_uri : "<mqtt-broker-url>";
    cfg.client_id    = "w800-rtt-node";
    cfg.keep_alive   = 60;
    cfg.clean_session = 1;

    bt_str("\r\n[MQTT] init...\r\n"); bt_mark('D');
    void *h = wm_mqtt_client_init(&cfg);
    { bt_str("\r\n[MQTT] init ret="); bt_hex((unsigned int)(rt_uintptr_t)h); bt_str("\r\n"); }
    if (!h) return;

    bt_str("\r\n[MQTT] connecting (无超时场危险区)...\r\n"); bt_mark('E');
    int r = wm_mqtt_client_connect(h);
    bt_str("\r\n[MQTT] connect ret="); bt_num((unsigned)r); bt_str("\r\n"); bt_mark('F');
    if (r != 0) { bt_str("\r\n[MQTT] *** connect FAIL ***\r\n"); return; }

    /* HA 自动发现（v25 同款体验）：连上即发 discovery config（retain=1）。
     * 温度实体先行，HA 侧自动出现 "Neptune chip temp"。 */
    {
        static const char disc_cfg[] =
            "{\"name\":\"Neptune chip temp\",\"unique_id\":\"w800_neptune_chip_temp\","
            "\"state_topic\":\"neptune/sensor/chip_temp/state\","
            "\"device_class\":\"temperature\",\"unit_of_measurement\":\"\\u00b0C\","
            "\"value_template\":\"{{ value_json.temp_c }}\"}";
        unsigned int dl = 0;
        while (disc_cfg[dl]) dl++;
        r = wm_mqtt_client_publish(h, "homeassistant/sensor/w800_neptune_temp/config",
                                   disc_cfg, (unsigned short)dl, 0, 1);
        { bt_str("\r\n[MQTT] HA discovery ret="); bt_num((unsigned)r); bt_str("\r\n"); }
    }

    /* Phase 5 验收形态：读 W800 片内温度传感器 → JSON 上报 */
    {
        static char payload[48];
        void *adc = wm_drv_adc_init("adc");
        int temp = -999, i;
        { bt_str("\r\n[MQTT] adc dev="); bt_hex((unsigned int)(rt_uintptr_t)adc); bt_str("\r\n"); }
        if (adc && wm_drv_thermal_sensor_read_temperature(adc, &temp) == 0) {
            { bt_str("\r\n[MQTT] temperature="); bt_num((unsigned)temp); bt_str(" (0.1C)\r\n"); }
            /* 手写 JSON（不赌 sprintf）：{"temp":12.3} */
            {
                const char *pfx = "{\"temp_c\":";
                unsigned int pl = 0, tl;
                int ti = temp, frac;
                unsigned int k;
                for (k = 0; pfx[k]; k++) payload[pl++] = pfx[k];
                if (ti < 0) { payload[pl++] = '-'; ti = -ti; }
                frac = ti % 10;
                ti = ti / 10;
                /* 整数部分（2 位内） */
                if (ti >= 10) payload[pl++] = (char)('0' + ti / 10);
                payload[pl++] = (char)('0' + ti % 10);
                payload[pl++] = '.';
                payload[pl++] = (char)('0' + frac);
                payload[pl++] = '}';
                payload[pl] = 0;
            }
            {
                unsigned int pl2 = 0;
                while (payload[pl2]) pl2++;          /* 实长 */
                rt_kprintf("\r\n[MQTT] ★ publish %s (len=%u)\n", payload, pl2);
                r = wm_mqtt_client_publish(h, "neptune/sensor/chip_temp/state",
                                           payload, (unsigned short)pl2, 0, 0);
            }
            { bt_str("\r\n[MQTT] publish ret="); bt_num((unsigned)r); bt_str("\r\n"); }
        } else {
            { bt_str("\r\n[MQTT] temp read FAIL="); bt_num((unsigned)temp); bt_str("\r\n"); }
        }
        (void)i;
    }

    rt_thread_mdelay(500);
    wm_mqtt_client_disconnect(h);
    bt_str("\r\n[MQTT] === probe done ===\r\n"); bt_mark('G');
}

/* ================= Phase 4：网络信息探测（2026-12-11 G-goal R2） =================
 * `wifi info` → dump nm 状态 + netif 的 IP 字段（lwIP netif 结构里找非零
 * ip4_addr——偏移不猜，直接扫 netif 前 64B 的非零 u32）。 */
extern void *wm_netif_get_netif(int iftype);
extern int   wm_nm_get_wifi_station_state(void);

/* v166 入口：一次性线程跑探针（G-46 同款） */
static volatile unsigned char g_mqtt_busy = 0;
static void mqtt_thread_entry(void *arg)
{
    (void)arg;
    extern volatile unsigned char g_hb_ota;
    g_hb_ota = 1;                    /* 线程活性：喂 WDT */
    bt_mark('C');
    mqtt_probe_impl();
    bt_mark('Z');
    g_mqtt_busy = 0;
}

static volatile unsigned int g_mqtt_t0 = 0;

void mqtt_probe(void)
{
    /* v169：busy 超时自愈——blob 的 connect 在 DNS 不可达等场景会永久挂起
     * （实测 test.mosquitto.org 域名字符串卡死），flag 永不清零导致后续命令
     * 全被 "already running" 挡回。60s 超时强制放行再试。 */
    if (g_mqtt_busy && (rt_tick_get() - g_mqtt_t0) > 60000u) {
        bt_str("\r\n[MQTT] prev probe stuck >60s, force release\r\n");
        g_mqtt_busy = 0;
    }
    if (g_mqtt_busy) {
        bt_str("\r\n[MQTT] probe already running\r\n");
        return;
    }
    g_mqtt_busy = 1;
    g_mqtt_t0 = rt_tick_get();
    rt_thread_t tid = rt_thread_create("mqttp", mqtt_thread_entry, RT_NULL, 4096, 12, 10);
    if (tid) { rt_thread_startup(tid); bt_str("\r\n[MQTT] probe thread started\r\n"); }
    else { g_mqtt_busy = 0; bt_str("\r\n[MQTT] probe thread create FAIL\r\n"); }
}

void netinfo_probe(void)
{
    void *netif;
    unsigned int *p;
    int i, found = 0;

    rt_kprintf("\r\n[NET] nm state=%d\n",
               wm_nm_get_wifi_station_state());
    /* ===== F 计划（2026-12-11 17:05）：hw_init 链判决铁证（纯读零风险）=====
     * 链路（反汇编实锤）:
     *   wm_wifi_init@0x805a274  [幂等门 0x20004d98]
     *     → wm_wpa_supplicant_init + sem_acquire(-1) 等 wpa ready
     *     → wm_wifi_load_cfg@0x801b048 (NVS 读配置)
     *   (nm_start 不经此链! 只发 nm_core_send_msg 消息)
     *   wm_wifi_driver_init@0x8066998(组件/设备表指针调)
     *     → wm_wifi_drv_init@0x801b9c8 → tls_wl_init@0x801ca10 [幂等门 0x200030c8]
     *        → tls_wl_hw_init@0x801dbf0
     *           → 0x40000E04 |= 0x38 上电
     *           → tls_wl_bbp_init / tls_wl_rc_init (RF 频点表 → 0x40001408)
     *           → MAC(0x40001480)+0x30=7 / +0x44=0x10050030 芯片ID
     * 判定矩阵:
     *   wl_inited==0        → tls_wl_init 没跑 → hw_init 没执行 → MAC 全裸 → 中断不来(吻合)
     *   MAC+0x44!=0x10050030 → hw_init 前半跑了尾段没到
     *   MAC+0x44==芯片ID     → hw_init 跑完 → 问题在更下层(RF/中断触发)
     */
    {
        volatile unsigned int *wl_inited    = (volatile unsigned int *)0x200030c8u;
        volatile unsigned int *wifi_init_ok = (volatile unsigned int *)0x20004d98u;
        volatile unsigned int *p_drv_ctx    = (volatile unsigned int *)0x20004da8u;
        volatile unsigned int *g_drv_flag   = (volatile unsigned int *)0x20004da4u;
        volatile unsigned int *pmu_gate     = (volatile unsigned int *)0x40000E04u;
        volatile unsigned int *wifi_cfg     = (volatile unsigned int *)0x200055f0u;
        volatile unsigned int *MAC          = (volatile unsigned int *)0x40001480u;
        rt_kprintf("[F] wl_inited@200030c8=%08x wifi_init@20004d98=%08x drv_ctx@20004da8=%08x\n",
                   *wl_inited, *wifi_init_ok, *p_drv_ctx);
        rt_kprintf("[F] g_drv_flag@20004da4=%08x pmu+4@40000E04=%08x\n",
                   *g_drv_flag, *pmu_gate);
        rt_kprintf("[F] MAC+0x30=%08x(hw_init尾写7) MAC+0x44=%08x(应=0x10050030)\n",
                   MAC[0x30/4], MAC[0x44/4]);
        rt_kprintf("[F] wifi_cfg@200055f0[0]=%08x [1]=%08x [2]=%08x\n",
                   wifi_cfg[0], wifi_cfg[1], wifi_cfg[2]);
        if (*wifi_init_ok == 0)
            rt_kprintf("[F] dm: wm_wifi_init 幂等门=0 -> 顶层 wifi_init 从未跑完(wpa sem 死等 or 未调)\n");
        if (*wl_inited == 0)
            rt_kprintf("[F] dm: tls_wl_init 幂等门=0 -> hw_init 从未执行 -> MAC 全未配置 -> 中断不来 (=实测吻合)\n");
        else if (MAC[0x44/4] == 0x10050030u)
            rt_kprintf("[F] dm: hw_init 完整跑过(芯片ID在) -> 焦点下移到 RF 触发/中断 delay 链\n");
        else
            rt_kprintf("[F] dm: hw_init 前半跑过尾段未到 -> bbp/rc/MAC 写入链中断\n");
    }

    /* v86：官方 API 读结构化 IP 信息（替代原“扫内存猜 IP”——.bss 漂移后
     * 偏移不可靠）。wm_ip_addr_t 是 union，IPv4 在 .addr 字段（4 字节）。 */
    {
        extern int wm_nm_get_netif_ip_info(void *netif, void *ip_info);
        struct { struct { unsigned int addr; } ip, mask, gw; } ipi;
        void *nmnetif;
        extern void *wm_nm_get_netif(void);
        memset(&ipi, 0, sizeof(ipi));
        nmnetif = wm_nm_get_netif();
        rt_kprintf("[net] nm_netif=%p\n", (void *)nmnetif);
        if (nmnetif && wm_nm_get_netif_ip_info((void *)nmnetif, &ipi) == 0) {
            rt_kprintf("[net] ip=%u.%u.%u.%u mask=%u.%u.%u.%u gw=%u.%u.%u.%u\n",
                       ipi.ip.addr & 0xFF, (ipi.ip.addr >> 8) & 0xFF,
                       (ipi.ip.addr >> 16) & 0xFF, (ipi.ip.addr >> 24) & 0xFF,
                       ipi.mask.addr & 0xFF, (ipi.mask.addr >> 8) & 0xFF,
                       (ipi.mask.addr >> 16) & 0xFF, (ipi.mask.addr >> 24) & 0xFF,
                       ipi.gw.addr & 0xFF, (ipi.gw.addr >> 8) & 0xFF,
                       (ipi.gw.addr >> 16) & 0xFF, (ipi.gw.addr >> 24) & 0xFF);
        }
    }
    netif = wm_netif_get_netif(0);          /* WM_NETIF_TYPE_WIFI_STA=0 */
    rt_kprintf("[net] netif=%p\n", netif);
    /* v132：官方 wm_net_stack_get_ip 读 IP（netif 从包装 +4 解引用） */
    {
        extern int wm_net_stack_get_ip(void *netif, void *ip, void *mask, void *gw);
        if (netif) {
            void **wrap = (void **)netif;
            void *lwnetif = wrap[1];   /* wm_netif_t{type, netif} */
            unsigned int ip, mask, gw;
            int r = wm_net_stack_get_ip(lwnetif, &ip, &mask, &gw);
            rt_kprintf("[net] get_ip ret=%d ip=%08x mask=%08x gw=%08x\n",
                       r, ip, mask, gw);
            if (r == 0 && ip) {
                rt_kprintf("[net] IP=%u.%u.%u.%u\n",
                           ip & 0xFF, (ip >> 8) & 0xFF, (ip >> 16) & 0xFF, (ip >> 24) & 0xFF);
            }
        }
    }
    /* v105：RX 链路观测（netif 结构前 40 字扫 ethernet_input 指针+计数域）。
     * lwip netif 布局：ip@~0x14 附近、input 函数指针在前 0x30 内。
     * 扫 0x80xxxxxx 形态的指针 = input/output/linkoutput 回调是否挂好。 */
    if (netif) {
        unsigned int *q = (unsigned int *)netif;
        int i;
        rt_kprintf("[net] netif ptrs:");
        for (i = 0; i < 12; i++) {
            unsigned int v = q[i];
            if ((v >> 24) == 0x08 && (v & 1) == 0)
                rt_kprintf(" +%02x=%p", i * 4, (void *)v);
        }
        rt_kprintf("\n");
    }
    if (!netif) return;

    /* lwIP netif: ip_addr 在偏移 ~0x14；扫前 80B 找合理 IPv4 形态 */
    p = (unsigned int *)netif;
    for (i = 0; i < 20; i++) {
        unsigned int v = p[i];
        if (v == 0 || v == 0xffffffffu) continue;
        /* 家用网段形态 192.168.x / 10.x 才报（过滤掉指针/长度字段） */
        if ((v & 0xffff0000u) == 0xa8c00000u || (v & 0xff000000u) == 0x0a000000u) {
            rt_kprintf("[net] netif+%02x = %u.%u.%u.%u  ← 疑似IP\n",
                       (unsigned)(i * 4),
                       (v >> 24) & 0xff, (v >> 16) & 0xff, (v >> 8) & 0xff, v & 0xff);
            found++;
        }
    }
    if (!found) rt_kprintf("[net] 未发现网段IP(DHCP未完成?)\n");

    /* C 计划诊断：g_sw_irq_vector 表（0x20004e3c, 8B/项：handler+arg）。
     * irq_interrupt_entry 从 PSR 取外设号(1=MAC) → 读 [3+1*8]。
     * handler==0 = SDK 的 attach_sw_vector 没挂上（问题在软件层）；
     * 非0 = handler 在（问题在中断触发/RF 层）。 */
    {
        volatile unsigned int *g_sw_irq_vector = (volatile unsigned int *)0x20004e3cu;
        unsigned int mac_h  = g_sw_irq_vector[1 * 2 + 0];
        unsigned int mac_a  = g_sw_irq_vector[1 * 2 + 1];
        unsigned int dma_h  = g_sw_irq_vector[4 * 2 + 0];
        unsigned int uart_h = g_sw_irq_vector[16 * 2 + 0];
        rt_kprintf("[net] g_sw_irq_vector@%p MAC(h=%08x a=%08x) DMA(h=%08x) UART0(h=%08x)\n",
                   (void *)g_sw_irq_vector, mac_h, mac_a, dma_h, uart_h);
        rt_kprintf("[net] ISER=%08x IABR=%08x ISPR=%08x\n",
                   *(volatile unsigned int *)0xE000E100u,
                   *(volatile unsigned int *)0xE000E300u,
                   *(volatile unsigned int *)0xE000E200u);
        if (mac_h == 0)
            rt_kprintf("[NET] MAC handler 未挂 → 软件层\n");
        else
            rt_kprintf("[NET] MAC handler 已挂 → 触发层\n");

        /* R12 预提取：MAC 控制器基址 0x40001480（tls_wl_mac_isr 反汇编：
         * movi r3,5248; bitset r3,30），中断状态/使能 = +0x40/+0x3c。
         * handler 已挂但中断不来时，这两个寄存器就是最后一层的证据。 */
        {
            volatile unsigned int *MAC = (volatile unsigned int *)0x40001480u;
            rt_kprintf("[net] MAC+0x40=%08x +0x3c=%08x +0x10=%08x (基址0x40001480)\n",
                       MAC[0x40/4], MAC[0x3c/4], MAC[0x10/4]);
            rt_kprintf("[net] → +0x40 bit0/中断未清?=ISR积压; =0=MAC没产生中断(RF层)\n");
        }
    }

}
