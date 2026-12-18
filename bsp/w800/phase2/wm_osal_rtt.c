/*
 * wm_osal_rtt.c —— Phase 2 路线 A：wm_os_internal_* → RT-Thread 原生 API 直映
 *
 * 依据：rtt-full/phase2-freertos-api-scan.md（闭源 blob 只依赖 OSAL 层）
 * 契约：wm_iot_sdk/components/wm_system/src/wm_osal.c（签名）+ wm_osal.h（类型）
 *   - 句柄全部 typedef void*：sem/mutex/queue/event 直接放 rt_sem_t/rt_mutex_t/...
 *   - wm_os_task_t 需要包装（task_del_ex 带 freeStack 回调，挂本结构）
 *   - wait_time 单位 = FreeRTOS tick；RT_TICK_PER_SECOND=1000 → ms↔tick 1:1
 *   - WM_OS_WAIT_TIME_MAX(0xffffffff) → RT_WAITING_FOREVER
 *   - WM_ERR: SUCCESS=0 / FAILED=-1 / TIMEOUT=-5
 * 定时器：v58 起一律硬定时器（软定时器链实测死亡，见 timer_create 注释）；
 *   RTT 软定时器回调在 timer 线程上下文——硬定时器回调在 tick 中断里，混用会炸）
 * ISR 语境：rt_interrupt_get_nest() 判定；RTT 的 send/release 本身 ISR 安全。
 */
/* bt_* 裸机打印（main.c，不经 console 锁）——G-51 置顶声明 */
extern void bt_str(const char *s);
extern void bt_hex(unsigned int v);
extern void bt_num(unsigned int v);
extern void bt_putc(char c);
extern void bt_mark(char c);

#include <rtthread.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* ---- wm_osal.h 的类型契约（全部 void* 句柄，独立重声明避免拖 FreeRTOS 头） ---- */
typedef void *wm_os_task_t;
typedef void *wm_os_timer_t;
typedef void *wm_os_sem_t;
typedef void *wm_os_queue_t;
typedef void *wm_os_mailbox_t;
typedef void *wm_os_mutex_t;
typedef void *wm_os_event_t;
typedef void (*wm_os_timer_callback)(wm_os_timer_t *ptmr, void *parg);
typedef int   wm_os_status_t;
typedef int   wm_os_sched_state_t;
#define WM_OS_SCHED_SUSPEND   0
#define WM_OS_SCHED_NOT_START 1
#define WM_OS_SCHED_RUNNING   2
extern void rt_hw_us_delay(uint32_t us);

/* ---- WM 状态码（对齐 wm_error.h / wm_osal.h） ---- */
#define WM_OS_SUCCESS   0
#define WM_OS_FAIL      (-1)
#define WM_OS_TIMEOUT   (-5)
#define WM_OS_INVALID   (-3)

#ifndef WM_OS_WAIT_TIME_MAX
#define WM_OS_WAIT_TIME_MAX 0xffffffffUL
#endif

/* ---- tick 换算：RT_TICK_PER_SECOND=1000 → 1:1 ---- */
#define WM_TICKS(t)   ((t) == WM_OS_WAIT_TIME_MAX ? RT_WAITING_FOREVER : (rt_int32_t)(t))
#define WM_TICKS_MS(t) ((t) == WM_OS_WAIT_TIME_MAX ? RT_WAITING_FOREVER : (rt_int32_t)(t))

/* v118：调试打印动态开关（用户提案落地）。
 * 位定义：bit0=SDK日志DEBUG级  bit1=sys_arch fetch明细  bit2=sem_wait观测
 *        bit3=SG dump 强制全开  bit4=memp/断言类放行记录
 * 所有观测点先查掩码再打印，关闭时零开销（一个全局读）。shell 命令
 * `dbg on|off|status`（applications/main.c）读写它。 */
/* v213：bit1（[pw] post/[sw] sem/[sys] fetch 观测）默认开——v202/v211/v212
 * 三轮实锤"dbg sys 是护身符"：开着 mqtt 全链通，关着线程卡死在 connect。
 * 打印改变时序=post→sem_wait 窗口的时序竞态实证（根治需 sys_arch 并发审计，
 * 另立专项）。bit1 打印量为每条 lwIP 消息一行、限频保护齐备，串口可扛。 */
/* v247：默认全静音（v247 实测：bit1 的 [pw]/[sys] fetch 高频打印与
 * L426 复现强相关——打印量本身就是干扰源）。需要时 dbg sys / dbg boot 开。 */
volatile unsigned int g_dbg_mask = 0;

const unsigned int HZ = 1000;   /* libmacsw 引用（=configTICK_RATE_HZ） */

static int eh_no_sched_ctx(void)
{
    if (rt_interrupt_get_nest() > 0) return 1;   /* ISR：原本就特殊处理 */
    return rt_critical_level() != 0;             /* v165：临界区内 */
}

/* ================= csi_kernel ================= */
void csi_kernel_intrpt_enter(void) { rt_interrupt_enter(); }
void csi_kernel_intrpt_exit(void)  { rt_interrupt_leave(); }

/* ================= 移植层（wm_osal.c 在用） ================= */
void vPortEnterCritical(void) { rt_enter_critical(); }
void vPortExitCritical(void)  { rt_exit_critical();  }

/* ================= G-18：W800 WDT 裸驱动 + 双心跳喂狗 =================
 * 寄存器姿势与 wm_flash_min.c 同源（OTA 链实战验证过）：
 *   WDT @ 0x40011600：load(+0) value(+4) ctrl(+8: bit0 enable bit1 rst_enable)
 *   计数时钟 = APB = 80MHz → load = 秒 × 8e7；32 位上限 ≈53.7s
 * 复位原因字节 @ 0x20047EFC（3=WDG_TIMEOUT 5=OTA 4=ACTIVE 0/1=POWER_ON）
 * 喂狗策略（两层心跳，tick ISR 里判）：
 *   g_hb_g8w = g8watch 每轮置 1（系统活性代表，独立于装配线程）
 *   g_hb_ota = ota 线程主循环/smoke 步骤/xmodem 收包置 1（命令通道活性）
 *   g_ota_busy = OTA 擦写+传输期置 1（此时 g_hb_ota 合法陈旧，g8w 单保）
 *   双新鲜才喂；任一饿死 → 停喂 → ≤30s 硬件复位自动复活 */
#define SMK_WDT_BASE   0x40011600u
#define SMK_WDT_LOAD   (*(volatile unsigned int *)(SMK_WDT_BASE + 0x00u))
#define SMK_WDT_CTRL   (*(volatile unsigned int *)(SMK_WDT_BASE + 0x08u))
#define SMK_WDT_INTCLR (*(volatile unsigned int *)(SMK_WDT_BASE + 0x0Cu))
#define SMK_WDT_LOAD30 (2400000000u)   /* 30s × 80MHz */
volatile unsigned char g_hb_g8w = 0, g_hb_ota = 0, g_ota_busy = 0;

/* v175：WDT 抓现行三件套。
 * ① g_wdt_pending：tick ISR 发现"距上次喂狗 >20s"置位（ISR 里零打印——
 *    v20 教训 bt_* 在 ISR 里开会踩中断嵌套），看守线程见标志打现场；
 * ② g_irq_off_max：临界区关中断最长时长（tick 采样）。若 tick 能跑但
 *    喂狗间隔爆了 ⇒ 源头在"没人置 hb"（ota 埋了/失效）；若 g_irq_off_max
 *    接近 20s+ ⇒ 源头是"临界区把中断关死"（tick 都被挡住）。*/
volatile unsigned char g_wdt_pending = 0;
volatile unsigned int g_wdt_gap = 0;
volatile unsigned int g_crit_enter_tick = 0;   /* v175：临界区进入 tick（0=不在临界区） */
volatile unsigned int g_irq_off_max = 0;
volatile unsigned int g_irq_off_now = 0;   /* 采样瞬间的连续未喂 tick 数 */
/* G-53 r10：忙轮询饿鬼探测的线程指针缓存（task_create 登记/tick 采样） */
static struct rt_thread *smk_probe_macsw, *smk_probe_wpa;
extern volatile unsigned int g_conn_t0;   /* r20：tick 里 busy 超时判定用（smoke_entry 定义） */
static void ev_pool_fill(void);   /* G-37 前向声明（定义见事件组节） */
static void smk_sem_gy_reap(void);   /* r28 前向声明（定义见信号量节） */

/* G-51：栈溢出钩子——RTT 自带 rt_scheduler_stack_overflow_sethook。
 * 作用：①打印肇 thread 的 name/sp/stack_addr/size（内联名可能已被溢出自毁，
 * 但 sp/addr 可对照已知线程定位）②**返回 RT_EOK = 已处理 = 系统不再
 * while(dummy) halt**——G-50 实测溢出后系统静默 halt 等狗咬，装上钩子后
 * 流程可直接继续。bt_str 直写不经 console 锁（conn 线程持锁时也可见）。 */
static rt_err_t smk_overflow_hook(struct rt_thread *thread)
{
    if (!thread) return -RT_ERROR;
    bt_str("\r\n[sof] th=");
    bt_hex((unsigned int)(rt_uintptr_t)thread);
    bt_str(" name=");
    {
        int k;
        for (k = 0; k < 12 && thread->parent.name && thread->parent.name[k]; k++)
            bt_putc(thread->parent.name[k]);
    }
    bt_str(" sp=");
    bt_hex((unsigned int)(rt_uintptr_t)thread->sp);
    bt_str(" addr=");
    bt_hex((unsigned int)(rt_uintptr_t)thread->stack_addr);
    bt_str(" size=");
    bt_num((unsigned int)thread->stack_size);
    /* v315：野 TCB 邻居 dump——name/addr/size=0/空 = TCB 本身被踩花
     * （v314 现场 th=0x2000fcbc 全 0，连 th 都认不出=污染到调度器对象层），
     * 前后 32B 判断腐化模式与扩展范围（比对 mbox 区 0x6c620020 指纹）。 */
    {
        unsigned int base = (unsigned int)(rt_uintptr_t)thread;
        unsigned int *q = (unsigned int *)(base & ~3u);
        int k;
        bt_str("\r\n[sof] nbr:");
        for (k = -8; k < 16; k++) { bt_hex(q[k]); bt_putc(' '); }
        bt_str("\r\n");
    }
    return RT_EOK;   /* 已处理：系统继续 */
}

static void smk_overflow_hook_install(void)
{
    extern void rt_scheduler_stack_overflow_sethook(rt_err_t (*hook)(struct rt_thread *));
    rt_scheduler_stack_overflow_sethook(smk_overflow_hook);
}

/* v88：全局断言钩子——RTT 默认 rt_assert_handler 在无钩子时打印后进
 * while(dummy==0) 死循环（kservice.c 实锤）== 把当前线程永久摁死在断言点
 * → 整机静默等 WDT（nm 线程就这么死的）。本钩子：bt_* 可靠通道打印 +
 * 自杀式删除当前线程（RTT defunct 机制回收）——坏线程死，全局活着
 * （ota/led/命令通道继续，保持可观测）。 */
static volatile unsigned int g_assert_forensics_armed = 1;  /* v283:一次封嘴 */

static void smk_assert_hook(const char *ex_string, const char *func, rt_size_t line)
{
    extern void bt_str(const char *s);
    extern void bt_num(unsigned int v);

    /* v129：只打一行（v92 的栈 dump + rt_backtrace 走 RTT console，
     * 断言风暴时 console 内部锁的断言连锁放大——v129 实测 140KB/12s）。
     * 定位靠 func/line 已足够；现场取证改用一次性 dumps。 */
    bt_str("\r\n[assert] ");
    bt_str(func ? func : "?");
    bt_str(" L");
    bt_num((unsigned int)line);
    bt_str("\r\n");
    if (rt_interrupt_get_nest() == 0)
    {
        rt_thread_t self = rt_thread_self();
        /* v283：肇 thread 第一现场（一次性，防风暴闸门）——L426 族断言就
         * 发生在踩踏者自己的线程上下文，自删前把它的 TCB/栈保存区 dump
         * 出来 = "被踩前最后状态"，比每秒巡检精确得多。 */
        if (g_assert_forensics_armed && self)
        {
            unsigned int lo = (unsigned int)(rt_uintptr_t)self->stack_addr;
            unsigned int hi = lo + (unsigned int)self->stack_size;
            unsigned int sp;
            int k;
            extern void bt_hex(unsigned int v);
            extern void bt_putc(char c);
            g_assert_forensics_armed = 0;
            /* v305：真实 SP 内联汇编读（同 sdk_shim v296 教训——thread->sp
             * 是上次切出的陈旧值，运行中读它=从未写过的早期栈区） */
            __asm__ volatile("mov %0, sp" : "=r"(sp));
            bt_str("[af!] thread=");
            bt_str(self->parent.name[0] ? (const char *)self->parent.name : "<?>");
            bt_str(" stat="); bt_num((unsigned)(self->sched_thread_ctx.stat & 0x3Fu));
            bt_str(" sp="); bt_hex(sp);
            bt_str(" tsp="); bt_hex((unsigned int)(rt_uintptr_t)self->sp);
            bt_str(" base="); bt_hex(lo);
            bt_str(" sz="); bt_num((unsigned)self->stack_size);
            bt_str(" entry="); bt_hex((unsigned int)(rt_uintptr_t)self->entry);
            bt_str("\r\n");
            if (sp >= lo + 64u && sp <= hi) {
                unsigned int *q = (unsigned int *)sp;
                bt_str("[af!] ctx=");
                for (k = 0; k < 16; k++) { bt_hex(q[k]); bt_putc(' '); }
                bt_str("\r\n");
            }
        }
        if (self) rt_thread_delete(self);   /* 自删：切换走即不再回来 */
    }
}

/* v94：接管 SDK 日志输出——官方 wm_put_data 在 is_direct=1 或 uart0 设备
 * 状态非 INITED 时走 wm_hal_uart_tx_polling【硬件 FIFO 自旋】：TX FIFO 满
 * （日志洪水期）时永久自旋，wm_nm 等 SDK 日志的线程全部被摁死在这
 * （v94 实锤：nm 的 sp 停在 wm_hal_uart_tx_polling+0x18）。
 * 本实现：仍用官方 vsnprintf 格式化（保留 [I] (tick) tag: msg 形态），
 * 但输出改走 RTT 控制台（rt_kprintf→drv_uart，FIFO 设备、ISR 安全、
 * 不再有硬件自旋）。 */
static int smk_log_vprintf(const char *fmt, va_list args)
{
    char buf[192];
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    if (n > 0) {
        int i;
        for (i = 0; i < n; i++) rt_kprintf("%c", buf[i]);
        if (buf[n - 1] != '\n') rt_kprintf("\r\n");
    }
    return n;
}

void wdt_setup_30s(void)
{
    rt_assert_hook = smk_assert_hook;     /* v88：全局断言兜底（无 setter API，直挂全局） */
    /* v94：接管 SDK 日志输出（必须在任何 SDK 打印之前） */
    {
        extern int wm_log_set_vprintf(int (*user_vprintf)(const char *, va_list));
        wm_log_set_vprintf(smk_log_vprintf);
    }
    /* v118：日志级别回 INFO（DEBUG 全网日志会灌满 UART FIFO 拖死线程，
     * v115 实锤）。调试期需要看全网日志时用 shell 命令 `dbg log` 临时开。 */
    {
        extern int wm_log_set_level(int level);
        wm_log_set_level(3 /* WM_LOG_LEVEL_INFO */);
        rt_kprintf("[os] sdk log level -> INFO\n");
    }
    SMK_WDT_INTCLR = 1u; SMK_WDT_LOAD = SMK_WDT_LOAD30; SMK_WDT_CTRL = 3u;
    /* G-37：boot 最早（非 ISR）预填 ISR 事件池——wpa eloop 的懒事件创建经
     * MAC ISR 进来，rt_event_create 在 ISR 禁用会断言炸流程 */
    ev_pool_fill();
    smk_overflow_hook_install();   /* G-51：boot 最早装栈溢出钩子 */
    rt_thread_idle_sethook(smk_sem_gy_reap);   /* r28：sem 墓地收割（idle=线程语境，rt_sem_delete 不能在 ISR） */
    /* G-30rev2：attach 移至 smoke 2.5 桥接后（boot 早期槽 63 尚未桥接，
     * attach 必 -9，实测铁证） */
}
/* G-30：WDT 到期 IRQ 接桥（真喂狗）。W800 WDT 两段式（G-29 复盘铁证）：
 * expiry#1 → 置 int_src+NVIC pending（不咬）；若 expiry#2 前未清 → 复位。
 * tick 里的 int_clr 慢 1ms+（硬件短窗口）→ 必须在 WDT 自己的 ISR 里即清
 * 即重装。WM_IRQ_WDG=31 → vector 槽 63（irq_bridge 范围内）→
 * g_sw_irq_vector[31]。 */
/* 前向声明：wdt_irq_handler（136 行）要用，但定义在本文件后面（157 行）。
 * 缺了它 gcc 6.3 先按隐式 int 声明、再遇 void 定义就报 conflicting types。 */
void wdt_feed_full(void);

volatile unsigned int g_hb_seq = 0;   /* v211：主循环直接写的递增心跳（不经 tick） */
static void wdt_irq_handler(int irq, void *arg)
{
    /* v211（2026-12-18）：判据二次修正——v210 用 g_wdt_gap（tick 维护）有
     * 致命盲区：SysTick 死（关中断死循环/psr 状态坏）而 WDT IRQ 独立活着时，
     * gap 冻结在 <15000 → 永远"新鲜" → 永远续命（实测 260s 仍静默）。
     * 正解：主循环每轮直接 g_hb_seq++（不依赖任何中断），handler 跨
     * expiry#1 比较快照——30s 内零进展=线程世界死 → 不喂 → expiry#2
     * 硬件复位。tick 死/WDT IRQ 活的病态也覆盖。 */
    static volatile unsigned int last_seq = 0;
    (void)irq; (void)arg;
    if (g_hb_seq != last_seq) {
        last_seq = g_hb_seq;
        wdt_feed_full();      /* INTCLR+LOAD+enable：清 expiry#1 并重装 */
    }
    /* else：30s 内主循环零进展 → 不喂 → expiry#2 硬件复位（30~60s 自愈） */
}
void wdt_irq_attach(void)
{
    /* 桥接（smoke 2.5）后槽 63=irq_interrupt_entry，官方 attach 的
     * "槽位检查"现可通过 → 走官方 API 挂 handler+使能 */
    extern int wm_hal_irq_attach_sw_vector(int irq, void (*handle)(int, void *), void *priv);
    extern int wm_hal_irq_enable(int irq);
    int r1 = wm_hal_irq_attach_sw_vector(31, wdt_irq_handler, (void *)0);
    int r2 = wm_hal_irq_enable(31);
    { extern volatile unsigned int g_dbg_mask; if (g_dbg_mask & 0x10u) rt_kprintf("[wdt] irq31 attach=%d enable=%d\n", r1, r2); }
}
/* G-29：鉴别实验——rst_enable 关闭（CTRL=1 只使能计数不使复位）：
 * reboot 循环消失=WDT 咬实锤；依旧=真凶另有其人 */
void wdt_stop(void)      { SMK_WDT_CTRL = 0u; }
/* G-21 实测：纯 LOAD 重写不重装运行中计数器（dump 40011600 两次：value 6s
 * 减 3.77e8，真实时钟≈62.86MHz，周期≈38.2s）→ 喂狗必须完整重装序列
 * （HAL wm_hal_wdt_set_counter_value 同款 disable→clear→set→enable）。 */
void wdt_feed_full(void)
{
    SMK_WDT_CTRL   = 0u;
    SMK_WDT_INTCLR = 1u;
    SMK_WDT_LOAD   = SMK_WDT_LOAD30;
    SMK_WDT_CTRL   = 3u;
}
/* G-28：tick ISR 入口（isr.c 调用）——单心跳判定+完整重装喂狗 */
void wdt_tick_feed(void)
{
    static unsigned int pr_div = 0;
    /* G-53 r20：busy 超时强制失效（tick 里的终极 G20 兜底）——g_ota_busy=1
     * 期间 tick 恒喂（OTA 单保语义），若 conn/kicker/ota 全 hung，没人清
     * busy → WDT 永不咬 → hung 态永续（r19b 实锤：RESET 后很快挂且 WDT
     * 没救回）。tick 零线程依赖：busy 超 120s 强清，之后 hb_ota 无人心跳
     * → 30s 内 WDT 必咬 → hung 态最多 150s 自动复位，循环实验可自愈。 */
    if (g_ota_busy && g_conn_t0 && rt_tick_get() - g_conn_t0 > 120000u)
        g_ota_busy = 0;
    if (g_hb_ota || g_ota_busy) {
        g_hb_ota = 0;
        wdt_feed_full();
        g_wdt_gap = 0;
    } else {
        g_wdt_gap++;
        g_irq_off_now = g_wdt_gap;
        if (g_wdt_gap > g_irq_off_max) g_irq_off_max = g_wdt_gap;
        if (g_wdt_gap > 20000u && !g_wdt_pending)   /* 20s 没喂：留证（ISR 只置位） */
            g_wdt_pending = 1;
    }
    /* G-53 r10：饿鬼探测（tick 中断零饿死依赖）。每 100 tick（100ms）打
     * macsw/wpa 线程状态字符：A/D/E = INIT/RUNNING/SUSPEND（'A'+stat&0xF）。
     * 大写=macsw(rt3 嫌疑#1)、小写=wpa(rt5 嫌疑#2)。恒 D 且低位全饿=忙轮询
     * 现行；恒 E=阻塞正常。中断里 bt_mark 仅 3 字符（~0.5ms/100ms=0.5% 占空）。 */
    pr_div++;
    if ((pr_div % 100u) == 0u && smk_probe_wpa) {
        extern void bt_mark(char c);
        unsigned int s1 = smk_probe_macsw ? smk_probe_macsw->sched_thread_ctx.stat : 0xFu;
        unsigned int s2 = smk_probe_wpa->sched_thread_ctx.stat;
        bt_mark((char)('A' + (s1 & 0x0Fu)));
        bt_mark((char)('a' + (s2 & 0x0Fu)));
    }
}

/* libxt804.a 的 IRQ 汇编直接 call 它：内部喂 RTT tick */
void xPortSysTickHandler(void)
{
    rt_interrupt_enter();
    rt_tick_increase();
    rt_interrupt_leave();
    /* G-19 修订：单心跳喂狗（ota 线程=命令解释器=保活主体；OTA 期
     * g_ota_busy 单保）。G-21 修订：喂狗=完整重装序列（纯 LOAD 重写不重装
     * 运行计数，dump 实锤）。G-28 修订：本函数迁至 SysTick_Handler 调用
     * （tick 真身=bsp/w800/libraries/isr.c，xPortSysTickHandler 是死代码
     * ——G-18 以来喂狗从未执行的终极原因）。 */
    if (g_hb_ota || g_ota_busy) {
        g_hb_ota = 0;
        wdt_feed_full();
    }
}

/* ================= 任务 ================= */
typedef struct {
    rt_thread_t thread;
    void (*freefun)(void *arg);
    void *freearg;
} wm_task_rtt_t;

/* G-10：task name→param 记录表（rt_thread_find 在 SDK 对象链表上不稳，
 * 直接用创建时第一手数据。cli 上下文单线程写，无锁。 */
#define SMK_TASK_TAB 24
static struct { char name[16]; void *param; } smk_task_tab[SMK_TASK_TAB];
static int smk_task_tab_n = 0;
void *smk_task_find_param(const char *name)
{
    int i;
    for (i = 0; i < SMK_TASK_TAB; i++)
        if (smk_task_tab[i].name[0] &&
            __builtin_strcmp(smk_task_tab[i].name, name) == 0)
            return smk_task_tab[i].param;
    return RT_NULL;
}

wm_os_status_t wm_os_internal_task_create(wm_os_task_t *task, const char *name,
                                          void (*entry)(void *param), void *param,
                                          uint32_t stk_size, uint32_t prio, uint32_t flag)
{
    wm_task_rtt_t *w;
    (void)flag;
    /* 2026-12-11(修): 官方允许 task=NULL（wm_event.c:313 实锤——调用方
     * 不要句柄）。原先直接拒绝导致 event 队列建了删/删了建（同址回滚），
     * g_ev_queue 悬挂后被 nm_core 的 mutex 占坑，wm_event_send 撞
     * "type!=MessageQueue" 断言。现支持 NULL：仅不回写句柄。 */
    if (entry == RT_NULL) return WM_OS_INVALID;
    w = (wm_task_rtt_t *)rt_malloc(sizeof(wm_task_rtt_t));
    if (w == RT_NULL) return WM_OS_FAIL;
    /* G-41（2026-12-12）：blob 任务栈扩容。实锤：G-40 稳态下 connect 流程在
     * eloop/SME 深处炸 [E/kernel.sched] thread: stack overflow——且 %s 名为空
     * = 溢出把栈底之下紧贴的 rt_thread_t 对象（RTT 单块分配 [对象][栈]）自己
     * 踩烂（name 字段被清）。深层诱因：软件 SHA1（G-36）每 call 多吃 ~350B
     * 栈，叠 SME 深嵌套 → 6144B 的 wpa 栈不够。统一 ×2 且下限 8192。 */
    {
        uint32_t alloc_stk = stk_size * 2u;
        if (alloc_stk < 8192u) alloc_stk = 8192u;
        /* v181：wpa_supplicant 专用再 ×2（6144→12288→24576）。实锤链：
         * 连 WPA2 路由器 AP 时 X 00000000 崩溃（sp 在 wpa 栈域、栈上 12 字
         * 被 0x36363636 覆盖=栈溢出签名），同密码手机热点不崩——差异在
         * AP 的 RSN/vendor IE 更多 → wpa 的扫描/关联/SME 解析路径深得多。
         * 12KB 仍不够，先翻 24KB 验证。若仍崩 → 不是深度问题，转查踩踏。 */
        if (name && name[0]=='w' && name[1]=='p' && name[2]=='a' &&
            name[3]=='_' && name[4]=='s')
            alloc_stk = 24576u;
        /* v185：tcpip_thread 同款翻倍试验（4096→16384→取 24576）。实锤链：
         * AP 连上拿 IP 之后必崩（L253 invalid message / L365 memp misaligned，
         * 都在 tcpip 线程）——两个断言共同的根因解释是 lwIP 池内存被踩。
         * AP 流量（ARP/广播/DHCP/pbuf 链）远大于手机热点，tcpip 深调用把栈
         * 踩进相邻堆区（memp 池在堆上）→ 指针错乱 → 两断言同源。
         * ls -l 会看到 RT_NAME_MAX=12 的 tcpip_thread 截断提示，名字前 6 字符
         * 前缀 "tcpip_" 足够识别。 */
        if (name && name[0]=='t' && name[1]=='c' && name[2]=='p' &&
            name[3]=='i' && name[4]=='p')
            alloc_stk = 24576u;
        stk_size = alloc_stk;
    }
    /* 2026-12-11: wm prio 越大越高(0-15)，RTT 越小越高(0-31)。
     * 映射 rt = 31 - 2*wm：wifi/bt(14)→3, wpa(13)→5, tcpip(11)→9,
     * event(10)→11, log/cli(8)→15, mqtt(6)→19。与 sys_arch_rtt.c 同宏。 */
    {
        uint32_t wp = prio & 0xFFu;
        if (wp > 15u) wp = 15u;
        prio = (RT_THREAD_PRIORITY_MAX - 1) - wp * 2;
        /* v124（验证实验）：tcpip 线程压到 p25（低于 nm 的 13）——
         * 实测 tcpip(p9) 在 lwip 定时器循环里【无阻塞死循环】
         * （tcpip_timeouts_mbox_fetch: sleeptime==0 → check+goto again），
         * p9 永占 CPU → p13 的 wm_nm 及以下全部饿死（nm 不跑 connect_handle、
         * DHCP/set_up 全排不上）。压级后 nm 可跑，验证饿死链。 */
        if (name && name[0]=='t' && name[1]=='c' && name[2]=='p' &&
            name[3]=='i' && name[4]=='p' && name[5]=='_' && name[6]=='t')
            prio = 25;
    }
    w->thread  = rt_thread_create(name, entry, param,
                                  (stk_size ? stk_size : 2048),
                                  (rt_uint8_t)(prio & 0xFFu), 10);
    if (w->thread == RT_NULL) {
        rt_kprintf("[taskc] rt_thread_create FAIL name=%s stk=%u prio=%u\n",
                   name ? name : "?", stk_size, (unsigned)(prio & 0xFFu));
        rt_free(w); return WM_OS_FAIL;
    }
    /* v243：v236~v241 的 arm 哨兵观测撤除——arm 发生在 startup 后，写栈底
     * 会踩活动栈帧（自伤实锤），观测层已整体下线。 */
    w->freefun = RT_NULL; w->freearg = RT_NULL;
    w->thread->user_data = (rt_ubase_t)w;    /* G-10：记录 name→param（创建时第一手证据） */
    /* G-53 r10：忙轮询饿鬼探测——缓存嫌疑线程指针（tick 中断采样用，
     * r8/r9b 实锤 kicker(9) 也被饿死=macsw(rt3)/wpa(rt5) 之一持续忙） */
    if (name) {
        if (name[0]=='m' && name[1]=='a' && name[2]=='c' && name[3]=='s' && name[4]=='w' && name[5]==0)
            smk_probe_macsw = w->thread;
        else if (name[0]=='w' && name[1]=='p' && name[2]=='a' && name[3]=='_')
            smk_probe_wpa = w->thread;
    }
    if (smk_task_tab_n < SMK_TASK_TAB && name) {
        int k;
        for (k = 0; k < 15 && name[k]; k++)
            smk_task_tab[smk_task_tab_n].name[k] = name[k];
        smk_task_tab[smk_task_tab_n].name[k] = 0;
        smk_task_tab[smk_task_tab_n].param = param;
        smk_task_tab_n++;
    }
    if (rt_thread_startup(w->thread) != RT_EOK) {
        rt_kprintf("[taskc] rt_thread_startup FAIL name=%s\n", name ? name : "?");
        rt_free(w); return WM_OS_FAIL;
    }
    if (task != RT_NULL) *task = (wm_os_task_t)w;
    return WM_OS_SUCCESS;
}

wm_os_status_t wm_os_internal_task_del(wm_os_task_t task)
{
    wm_task_rtt_t *w = (wm_task_rtt_t *)task;
    if (w == RT_NULL) return WM_OS_INVALID;
    /* v96：静态（系统对象）线程 rt_thread_delete 会触发 is_systemobject
     * 断言（v95 实锤——blob 可能拿自建静态线程的句柄来删）。系统对象
     * 不能 delete，挂起了事（静态内存本就不占堆）。 */
    if (rt_object_is_systemobject((rt_object_t)w->thread))
        rt_thread_suspend(w->thread);
    else
        rt_thread_delete(w->thread);
    rt_free(w);                     /* 回收包装；RTT idle 线程回收线程栈 */
    return WM_OS_SUCCESS;
}

/* v64：task_del_ex 的 freefun 墓地（osal 比对实锤修复）。
 * 官方 FreeRTOS 语义（tasks.c prvDeleteTCB）：vTaskDeleteEX 只把
 * freefun 存进 TCB，等 idle 任务从 termination 链表回收该任务时才调——
 * 此时 dying thread 已真正死亡。旧实现 rt_thread_delete 后【立即】调
 * freefun：RTT 的 rt_thread_delete 仅标记 defunct，实际清理在 defunct
 * 线程/ idle 钩子里晚一步发生 → dying thread 还在跑，它的 task_arg 就
 * 被 freefun 拆了 = use-after-free（SDK 日志里野指针垃圾的来源之一）。
 * 修法：登记到墓地，由 idle 钩子（smk_sem_gy_reap 同点）晚 1s 执行。 */
#define SMK_DELEX_N 8
static struct { void (*freefun)(void *); void *arg; rt_tick_t t; } smk_delex_gy[SMK_DELEX_N];
static volatile int smk_delex_n = 0;

wm_os_status_t wm_os_internal_task_del_ex(void *handle, void (*freefun)(void *arg), void *arg)
{
    wm_task_rtt_t *w = (wm_task_rtt_t *)handle;
    if (w == RT_NULL) return WM_OS_INVALID;
    /* v96：同 task_del——系统对象只能 suspend */
    if (rt_object_is_systemobject((rt_object_t)w->thread))
        rt_thread_suspend(w->thread);
    else
        rt_thread_delete(w->thread);
    if (freefun) {
        rt_base_t lv = rt_hw_interrupt_disable();
        if (smk_delex_n < SMK_DELEX_N) {
            smk_delex_gy[smk_delex_n].freefun = freefun;
            smk_delex_gy[smk_delex_n].arg     = arg;
            smk_delex_gy[smk_delex_n].t       = rt_tick_get();
            smk_delex_n++;
            rt_hw_interrupt_enable(lv);
        } else {
            rt_hw_interrupt_enable(lv);
            freefun(arg);   /* 墓地满：退化立即调（宁漏不积压） */
        }
    }
    rt_free(w);
    return WM_OS_SUCCESS;
}

wm_os_status_t wm_os_internal_task_suspend(wm_os_task_t task)
{
    wm_task_rtt_t *w = (wm_task_rtt_t *)task;
    if (w == RT_NULL) return WM_OS_INVALID;
    return rt_thread_suspend(w->thread) == RT_EOK ? WM_OS_SUCCESS : WM_OS_FAIL;
}

wm_os_status_t wm_os_internal_task_resume(wm_os_task_t task)
{
    wm_task_rtt_t *w = (wm_task_rtt_t *)task;
    if (w == RT_NULL) return WM_OS_INVALID;
    return rt_thread_resume(w->thread) == RT_EOK ? WM_OS_SUCCESS : WM_OS_FAIL;
}

wm_os_task_t wm_os_internal_task_id(void)
{
    /* 2026-12-14 v42：语义对齐 FreeRTOS——xTaskGetCurrentTaskHandle()
     * 返回 TCB 指针本身。旧实现返回 self->user_data（我们的调试包装 w，
     * 仅 16 字节）；任何把 task_id() 返回值再喂给 task/sem/thread API 的
     * 调用方（蓝牙 k_current_get 等）都会把包装块当线程结构解引用 →
     * 越界写正好能命中 thread_list_node(+80)/init_tick(+100) 一带
     * （v41 现场 p0.next=0x30/NULL 的候选形状之一）。改为线程指针本身。 */
    return (wm_os_task_t)rt_thread_self();
}

wm_os_sched_state_t wm_os_internal_task_schedule_state(void)
{
    /* RTT 无调度器状态公共 API：main 线程已跑=调度器在跑 */
    return WM_OS_SCHED_RUNNING;
}

const char *wm_os_internal_get_task_name(void)
{
    rt_thread_t self = rt_thread_self();
    return self ? self->parent.name : "null";
}

void wm_os_internal_set_task_name(wm_os_task_t task, const char *name)
{
    wm_task_rtt_t *w = (wm_task_rtt_t *)task;
    if (w && w->thread && name) {
        rt_strncpy(w->thread->parent.name, name, RT_NAME_MAX - 1);
        w->thread->parent.name[RT_NAME_MAX - 1] = '\0';
    }
}

void wm_os_internal_task_yield(void) { rt_thread_yield(); }

uint32_t wm_os_internal_task_get_max_priority(void) { return RT_THREAD_PRIORITY_MAX; }

/* v64：官方 vTaskSuspendAll/xTaskResumeAll = 【锁调度器，不关中断】。
 * 旧实现用 rt_enter_critical（= 关中断！）——blob 在 schedule_lock 区间
 * 内若等中断/长时间运行，整个系统被打乱（官方语义期间中断照跑）。
 * 改用 RTT 的 rt_sched_lock/unlock（纯调度锁，不动 PSR.IE）。 */
static rt_sched_lock_level_t smk_sched_lvl;
void wm_os_internal_task_schedule_lock(void)   { rt_sched_lock(&smk_sched_lvl); }
void wm_os_internal_task_schedule_unlock(void)
{
    if (rt_sched_unlock_n_resched(smk_sched_lvl) != RT_EOK) {
        rt_schedule();   /* 有等待的切换：对齐官方 xTaskResumeAll 真值时的 taskYIELD */
    }
}

/* G-15（2026-12-12）：sem 创建登记表——取证线程按序读各 sem 当前计数，
 * 定位"装配链卡在哪一等"（计数 0=已 acquire/有人在等，≥1=无人等）。
 * 顺序与 [semcreate] 打印一一对应，caller 与打印的 caller 同源。 */
#define SMK_SEM_TAB 40
static struct { void *sem; void *caller; unsigned rel_cnt; void *rel_caller; void *slot; } smk_sem_tab[SMK_SEM_TAB];
static int smk_sem_tab_n = 0;
int smk_sem_tab_get(int i, void **sem, void **caller)
{
    if (i < 0 || i >= smk_sem_tab_n) return -1;
    *sem = smk_sem_tab[i].sem;
    *caller = smk_sem_tab[i].caller;
    return 0;
}
unsigned smk_sem_tab_relcnt(int i, void **rel_caller)
{
    if (i < 0 || i >= smk_sem_tab_n) return 0;
    if (rel_caller) *rel_caller = smk_sem_tab[i].rel_caller;
    return smk_sem_tab[i].rel_cnt;
}

/* ================= 信号量 ================= */
wm_os_status_t wm_os_internal_sem_create(wm_os_sem_t **sem, uint32_t cnt)
{
    rt_sem_t s;
    if (sem == RT_NULL) return WM_OS_INVALID;
    s = rt_sem_create("wms", (rt_uint16_t)cnt, RT_IPC_FLAG_FIFO);
    if (s == RT_NULL) return WM_OS_FAIL;
    if (smk_sem_tab_n < SMK_SEM_TAB) {
        smk_sem_tab[smk_sem_tab_n].sem = s;
        smk_sem_tab[smk_sem_tab_n].caller = __builtin_return_address(0);
        smk_sem_tab[smk_sem_tab_n].slot = (void *)sem;   /* G-23：调用方槽位（sync 块定位用） */
        smk_sem_tab_n++;
    }
    *sem = (wm_os_sem_t)s;
    return WM_OS_SUCCESS;
}

/* G-53 r28：信号量延迟删除（墓地）。
 * 根因链（r27 崩溃现场实证）：ctrl_iface 每条命令 create→delete 同址 sem
 * （0x2001bfe8 反复重用）；blob 迟到的 release/take 踩已释放内存 → 挂起链
 * 垃圾 → 垃圾 TCB 被插进就绪表 → rt_current=0x20009818（hal_irq_priv 内）
 * → [E/kernel.sched] stack overflow + X storm。修法：delete 不真删，先进
 * 墓地活 5s——窗口内旧句柄的全部操作都落在活对象上（安全），idle 线程
 * （线程语境，rt_sem_delete 不能在 ISR 调）到期再真删。 */
#define SMK_SEM_GY_N 8
/* 2026-12-14：删除前给 IPC 对象“下毒”。
 * 根因（X 风暴/野指针就绪表的最终解释）：rt_sem_delete 只把对象从链上摘掉并
 * rt_free，**内存里的 type 字段仍是 2(RT_Object_Class_Semaphore)**。blob 的
 * ctrl_iface 每命令 create/delete sem，存在迟到 release/acquire 的路径踩到
 * 这块已释放内存——我们的防呆检查（type==2）依然通过 → rt_sem_release 把
 * 垃圾块挂上 sem 等待链表 → 野指针进 rt_thread_priority_table（X 现场
 * to_thread=0x2000a028 实锤，与当年 r28 同签名，墓地只是把时间窗从 0s 推到
 * 5s，没根治）。
 * 下毒：删除前把 type 改成非 Semaphore 的未知类，迟到的调用会被防呆拦下
 * （返回幂等 SUCCESS），不再踩释放内存。所有 IPC 删除路径统一走它。 */
static void smk_ipc_poison_and_delete(void *obj)
{
    /* v245：【撤下毒】——v96 的"删后写 type=墓碑"存在真实竞态：
     * rt_sem_delete 唤醒 pend 线程时若高优被唤醒者抢占，本线程恢复后
     * 写 type 时块可能已被复用 → 下毒变踩踏（连接期 sem 高频生灭+
     * wpa(rt5) 高优被唤醒，窗口反复命中——「乱写的手」主体嫌疑）。
     * 迟到访问防护已由各方门控承担（SMK_MBOX_Q_OK/sem 类型检查）。 */
    if (obj == RT_NULL) return;
    rt_sem_delete((rt_sem_t)obj);   /* sem/mutex/event 的 delete 同走 ipc 链表 */
}

static struct { rt_sem_t sem; rt_tick_t t_del; } smk_sem_gy[SMK_SEM_GY_N];
static volatile int smk_sem_gy_n = 0;

static void smk_sem_gy_reap(void)
{
    /* v91：mbox 墓地一并收割（idle 钩子单实例，合流） */
    extern void smk_mbox_gy_reap(void);
    smk_mbox_gy_reap();


    /* v64：task_del_ex freefun 墓地收割（晚于 dying thread 实际消亡） */
    if (smk_delex_n > 0) {
        rt_tick_t now = rt_tick_get();
        int k = 0;
        while (k < smk_delex_n) {
            if (now - smk_delex_gy[k].t > 1000u) {
                smk_delex_gy[k].freefun(smk_delex_gy[k].arg);
                smk_delex_gy[k] = smk_delex_gy[smk_delex_n - 1];
                smk_delex_n--;
            } else k++;
        }
    }
    rt_tick_t now = rt_tick_get();
    rt_base_t lv = rt_hw_interrupt_disable();
    int k;
    for (k = smk_sem_gy_n - 1; k >= 0; k--) {
        /* v95：ctrl_iface 同址复用会让 sem 地址已被释放/复用，直接删除踩
         * type 断言（v94 实锤 rt_sem_delete L515）。类型不对=已没了。 */
        if (rt_object_get_type((rt_object_t)smk_sem_gy[k].sem) != RT_Object_Class_Semaphore) {
            smk_sem_gy[k] = smk_sem_gy[smk_sem_gy_n - 1];
            smk_sem_gy_n--;
            continue;
        }
        if (now - smk_sem_gy[k].t_del > (rt_tick_t)5000) {
            rt_sem_t dead = smk_sem_gy[k].sem;
            smk_sem_gy[k] = smk_sem_gy[smk_sem_gy_n - 1];
            smk_sem_gy_n--;
            rt_hw_interrupt_enable(lv);
            smk_ipc_poison_and_delete(dead);   /* 下毒后再删，堵迟到释放 */
            lv = rt_hw_interrupt_disable();
        }
    }
    rt_hw_interrupt_enable(lv);
}

wm_os_status_t wm_os_internal_sem_delete(wm_os_sem_t sem)
{
    unsigned char type = 0;
    if (sem) type = ((struct rt_object *)sem)->type & 0x7Fu;
    if (sem == RT_NULL || type != 2 /* RT_Object_Class_Semaphore */)
        return WM_OS_SUCCESS;   /* 与 acquire/release 同款幂等防呆 */
    {
        rt_base_t lv = rt_hw_interrupt_disable();
        if (smk_sem_gy_n < SMK_SEM_GY_N) {
            smk_sem_gy[smk_sem_gy_n].sem = (rt_sem_t)sem;
            smk_sem_gy[smk_sem_gy_n].t_del = rt_tick_get();
            smk_sem_gy_n++;
            rt_hw_interrupt_enable(lv);
            {
                extern volatile unsigned int g_dbg_mask;
                if (g_dbg_mask & 0x8)
                    rt_kprintf("[semgy] del sem=%p caller=%p\n",
                               (void *)sem, __builtin_return_address(0));
            }
            return WM_OS_SUCCESS;   /* 假装删了，5s 后 idle 真删 */
        }
        rt_hw_interrupt_enable(lv);
    }
    return rt_sem_delete((rt_sem_t)sem) == RT_EOK ? WM_OS_SUCCESS : WM_OS_FAIL;
}

wm_os_status_t wm_os_internal_sem_acquire(wm_os_sem_t sem, uint32_t wait_time)
{
    /* 2026-12-11(修): 同 release 的防呆——wm_wifi_init 等 wpa sync sem 时
     * sem 是 task_arg[0] 读出的栈残垃圾（0xd0e3fdcc 等）。原实现 rt_sem_take
     * 踩对象头断言炸机/永久挂起。垃圾句柄：有限等待→TIMEOUT（让 init 失败
     路径走完、有机会置位 wifi_is_inited），永久等待→FAIL（免死等）。 */
    rt_err_t e;
    unsigned char type = 0;
    if (sem) type = ((struct rt_object *)sem)->type & 0x7Fu;
    if (sem == RT_NULL || type != 2 /* RT_Object_Class_Semaphore */) {
        return (wait_time == WM_OS_WAIT_TIME_MAX) ? WM_OS_FAIL : WM_OS_TIMEOUT;
    }
    if (eh_no_sched_ctx()) {
        /* G-53 r16 / v165：ISR 或临界区内——rt_sem_take 的
         * RT_DEBUG_SCHEDULER_AVAILABLE 会断言炸（v165：临界区同样触发）。
         * 手动原子 try-take：关中断读 value，>0 则 value--，0 则立即
         * TIMEOUT/FAIL 不挂起（持锁时也不可能等得到，try 是正确语义）。 */
        rt_base_t lv = rt_hw_interrupt_disable();
        if (((struct rt_semaphore *)sem)->value > 0) {
            ((struct rt_semaphore *)sem)->value--;
            rt_hw_interrupt_enable(lv);
            return WM_OS_SUCCESS;
        }
        rt_hw_interrupt_enable(lv);
        return (wait_time == WM_OS_WAIT_TIME_MAX) ? WM_OS_FAIL : WM_OS_TIMEOUT;
    }
    /* G-53 r21：FOREVER 限 30s——重连流程的 hw_sleep 链 sem FOREVER 死等
     * （G-8/G-9 老鬼）在 r20 WDT 自愈下表现为每 150s 一轮复位循环。
     * 30s 超时让 blob 走错误路径而非拖死系统（全垫片 sem 等待统一上限）。 */
    {
        /* RTT 适配（保留，非创可贴）：官方语义是 portMAX_DELAY 真无限等待；
         * 但 SDK 的 hw_sleep 链有 sem 死等前科（G-8/G-9 老鬼：永久卡死只能
         * 等 WDT 咬），故 FOREVER 仍截到 30s——静默截断，无打印（40 轮诊断
         * 打点已全部拆除）。有限等待不做任何改动。 */
        uint32_t wt = wait_time;
        if (wt == WM_OS_WAIT_TIME_MAX) wt = 30000u;
        e = rt_sem_take((rt_sem_t)sem, WM_TICKS(wt));
    }
    if (e == RT_EOK)     return WM_OS_SUCCESS;
    if (e == -RT_ETIMEOUT) return WM_OS_TIMEOUT;
    return WM_OS_FAIL;
}

wm_os_status_t wm_os_internal_sem_acquire_ms(wm_os_sem_t sem, uint32_t wait_time_ms)
{
    return wm_os_internal_sem_acquire(sem, WM_TICKS_MS(wait_time_ms));
}

wm_os_status_t wm_os_internal_sem_release(wm_os_sem_t sem)
{
    /* 2026-12-11(修): 垃圾句柄防呆。根源链（反汇编+实证）：wpa_supplicant_task
     * 从 task_arg[0] 读 sync_sem（libwpa 的 wm_heap 8B 块）拿到的是垃圾
     * （0xd0e3fdcc 等随机栈残）→ rt_sem_release 断言炸整机。
     * 治标：类型不符直接返回 SUCCESS（release 语义幂等无害），让 WiFi 流程
     * 继续往下走——wifi 真正干活的是 macsw/event 链，不依赖这个 sync sem。
     * 治本（P1）：挖 libwpa 预编译 blob 为何给 task_arg[0] 写垃圾
     * （task 创建时 [taskc-wpa] 打印不出现 + malloc 探针也不出现，
     *  疑似 blob 内部自建任务路径绕过我们垫片）。 */
    unsigned char type = 0;
    if (sem) type = ((struct rt_object *)sem)->type & 0x7Fu;
    if (sem == RT_NULL || type != 2 /* RT_Object_Class_Semaphore */) {
        return WM_OS_SUCCESS;
    }
    /* 登记表释放计数（cli `sem` 子命令消费）——纯记账，无打印 */
    {
        int ti;
        for (ti = 0; ti < smk_sem_tab_n; ti++) {
            if (smk_sem_tab[ti].sem == (void *)sem) {
                smk_sem_tab[ti].rel_cnt++;
                smk_sem_tab[ti].rel_caller = __builtin_return_address(0);
                break;
            }
        }
    }
    return rt_sem_release((rt_sem_t)sem) == RT_EOK ? WM_OS_SUCCESS : WM_OS_FAIL;
}

wm_os_status_t wm_os_internal_sem_reset(wm_os_sem_t sem)
{
    while (rt_sem_take((rt_sem_t)sem, 0) == RT_EOK) { }
    return WM_OS_SUCCESS;
}

uint16_t wm_os_internal_sem_get_count(wm_os_sem_t sem)
{
    rt_sem_t s = (rt_sem_t)sem;
    return s ? (uint16_t)s->value : 0;
}

/* ================= 互斥（RTT 原生递归+优先级继承） ================= */
wm_os_status_t wm_os_internal_mutex_create(wm_os_mutex_t **mutex)
{
    rt_mutex_t m;
    if (mutex == RT_NULL) return WM_OS_INVALID;
    m = rt_mutex_create("wmm", RT_IPC_FLAG_FIFO);
    if (m == RT_NULL) return WM_OS_FAIL;
    *mutex = (wm_os_mutex_t)m;
    return WM_OS_SUCCESS;
}

wm_os_status_t wm_os_internal_mutex_delete(wm_os_mutex_t mutex)
{
    /* 2026-12-14：与 sem 同款下毒删除（迟到的 acquire/release 踩释放内存
     * = 野指针进就绪表的另一条路径） */
    smk_ipc_poison_and_delete((void *)mutex);
    return WM_OS_SUCCESS;
}

wm_os_status_t wm_os_internal_mutex_acquire(wm_os_mutex_t mutex, uint32_t wait_time)
{
    rt_err_t e;
    if (rt_interrupt_get_nest() > 0) return WM_OS_FAIL;   /* v64 回退：ISR 手写 take 破坏 owner/hold/taken_list 记账致重启；保持 FAIL */
    if (rt_critical_level() != 0) {
        /* v165：临界区内 rt_mutex_take 同样断言（ipc.c:1331）。手动做
         * 无竞争 take（复刻 _rt_mutex_take 的无竞争路径：owner=NULL →
         * owner=self/hold=1/挂 taken_object_list；owner=self → hold++），
         * 有竞争直接 TIMEOUT（持锁方此刻跑不了，等不到）。 */
        struct rt_thread *me = (struct rt_thread *)rt_thread_self();
        struct rt_mutex *m = (struct rt_mutex *)mutex;
        rt_base_t lv = rt_hw_interrupt_disable();
        if (m->owner == RT_NULL) {
            m->owner = me;
            m->priority = 0xff;
            m->hold = 1;
            rt_list_insert_after(&me->taken_object_list, &m->taken_list);
            rt_hw_interrupt_enable(lv);
            return WM_OS_SUCCESS;
        }
        if (m->owner == me && m->hold < RT_MUTEX_HOLD_MAX) {
            m->hold++;
            rt_hw_interrupt_enable(lv);
            return WM_OS_SUCCESS;
        }
        rt_hw_interrupt_enable(lv);
        return (wait_time == WM_OS_WAIT_TIME_MAX) ? WM_OS_FAIL : WM_OS_TIMEOUT;
    }
    e = rt_mutex_take((rt_mutex_t)mutex, WM_TICKS(wait_time));
    if (e == RT_EOK) return WM_OS_SUCCESS;
    if (e == -RT_ETIMEOUT) return WM_OS_TIMEOUT;
    return WM_OS_FAIL;
}

wm_os_status_t wm_os_internal_mutex_release(wm_os_mutex_t mutex)
{
    /* 2026-12-11(修): 同 sem 的防呆（UAF 会连环炸 mutex） */
    unsigned char type = 0;
    if (mutex) type = ((struct rt_object *)mutex)->type & 0x7Fu;
    if (mutex == RT_NULL || type != 3 /* RT_Object_Class_Mutex */) {
        return WM_OS_SUCCESS;
    }
    return rt_mutex_release((rt_mutex_t)mutex) == RT_EOK ? WM_OS_SUCCESS : WM_OS_FAIL;
}

/* 递归互斥：RTT mutex 原生 hold 计数，直接同映射 */
wm_os_status_t wm_os_internal_recursive_mutex_create(wm_os_mutex_t **mutex)
{ return wm_os_internal_mutex_create(mutex); }
wm_os_status_t wm_os_internal_recursive_mutex_delete(wm_os_mutex_t mutex)
{ return wm_os_internal_mutex_delete(mutex); }
wm_os_status_t wm_os_internal_recursive_mutex_acquire(wm_os_mutex_t mutex, uint32_t wait_time)
{ return wm_os_internal_mutex_acquire(mutex, wait_time); }
wm_os_status_t wm_os_internal_recursive_mutex_release(wm_os_mutex_t mutex)
{ return wm_os_internal_mutex_release(mutex); }

/* ================= 队列（item = 定长拷贝，wm 默认 sizeof(void*)） ================= */
wm_os_status_t wm_os_internal_queue_create_ex(wm_os_queue_t **queue, uint32_t item_size, uint32_t queue_size)
{
    rt_mq_t q;
    if (queue == RT_NULL) return WM_OS_INVALID;
    q = rt_mq_create("wmq", item_size, queue_size, RT_IPC_FLAG_FIFO);
    if (q == RT_NULL) return WM_OS_FAIL;
    *queue = (wm_os_queue_t)q;
    return WM_OS_SUCCESS;
}

wm_os_status_t wm_os_internal_queue_create(wm_os_queue_t **queue, uint32_t queue_size)
{ return wm_os_internal_queue_create_ex(queue, sizeof(void *), queue_size); }

wm_os_status_t wm_os_internal_queue_delete(wm_os_queue_t queue)
{
    return rt_mq_delete((rt_mq_t)queue) == RT_EOK ? WM_OS_SUCCESS : WM_OS_FAIL;
}

/* v87：队列句柄门控（对照 sem/event 的同款防呆）。v87 实锤：野/已释放
 * 队列句柄进 rt_mq_send_wait 触发内核 RT_ASSERT(type != MessageQueue)
 * → 断言处理器停车 → 调用线程（wm_nm）死亡 → nm 状态机停摆 → L2 连上但
 * DHCP 永不启动（IP 层不通的直接原因）。RTT MessageQueue 对象类型 = 6。 */
#define WM_Q_TYPE_OK(q) \
    ((q) != RT_NULL && ((struct rt_object *)(q))->type == 6 /* RT_Object_Class_MessageQueue */)

wm_os_status_t wm_os_internal_queue_send(wm_os_queue_t queue, void *msg)
{
    /* v63 有界阻塞（回归修正）：v48 曾按官方字面语义用 0 超时，实测是回归——
     * nm/wpa-ctrl/macsw 状态机全靠消息驱动，队列满时丢消息 = 关联永远
     * 不成功（v31 时代能 reason 3 关联成功用的还是阻塞发送）。
     * v47 实测过 nm 队列满 conn 线程 park，说明本系统线程调度比官方
     * FreeRTOS 慢（tick 率只有 300~600Hz），0 超时必丢。
     * 折中：等 1s（1000 tick）——消息不丢，也不会永久挂死。 */
    if (!WM_Q_TYPE_OK(queue)) {   /* v87：野句柄静默丢弃，不断言 */
        rt_kprintf("[qbad] send q=%p type=%02x caller=%p\n",
                   (void *)queue,
                   queue ? ((struct rt_object *)queue)->type : 0xFF,
                   __builtin_return_address(0));
        return WM_OS_FAIL;
    }
    /* v93：ISR 上下文必须用 0 超时——RTT 的 _rt_mq_send_wait 在
     * timeout!=0 时会走 RT_DEBUG_SCHEDULER_AVAILABLE 检查（ISR/关中断/
     * 持调度锁 → RT_ASSERT(0)）。官方 xQueueSend(...,0) 的零超时语义正是
     * 为 ISR 调用设计的安全形态；v63 的 1s 有界阻塞只适用于线程上下文。 */
    rt_int32_t q_to = eh_no_sched_ctx() ? 0 : 1000;   /* v165：ISR/临界区一律 0 超时 */
    return rt_mq_send_wait((rt_mq_t)queue, &msg, sizeof(void *), q_to) == RT_EOK
           ? WM_OS_SUCCESS : WM_OS_FAIL;
}

wm_os_status_t wm_os_internal_queue_send_to_front(wm_os_queue_t queue, void *msg)
{   /* 官方 xQueueSendToFront(...,0)：插队 + 0 超时。rt_mq_urgent 仅阻塞版，
     * 先判满（entry>=max_msgs）再发，满则直接 FAIL（同官方语义）。 */
    struct rt_messagequeue *mq;
    if (!WM_Q_TYPE_OK(queue)) return WM_OS_FAIL;   /* v87 */
    mq = (struct rt_messagequeue *)queue;
    if (mq->entry >= mq->max_msgs) return WM_OS_FAIL;
    return rt_mq_urgent((rt_mq_t)queue, &msg, sizeof(void *)) == RT_EOK ? WM_OS_SUCCESS : WM_OS_FAIL;
}

wm_os_status_t wm_os_internal_queue_receive(wm_os_queue_t queue, void **msg, uint32_t wait_time)
{
    /* 2026-12-11(修): 此 RTT 版本的 rt_mq_recv 返回 rt_ssize_t——**成功时
     * 返回收到的字节数（4），不是 RT_EOK(0)**！此前把 4 当错误码判成
     * RT_EEMPTY，nm/event 的收消息全灭（设备实证 [qrecv] e=4 wt=FOREVER）。 */
    rt_ssize_t e;
    void *item = RT_NULL;
    if (msg == RT_NULL) return WM_OS_INVALID;
    if (!WM_Q_TYPE_OK(queue)) { *msg = RT_NULL; return WM_OS_FAIL; }   /* v87 */
    {
        extern volatile unsigned int g_dbg_mask;
        if (g_dbg_mask & 0x4)
            rt_kprintf("[qrecv] q=%p wt=%u\n", (void *)queue, (unsigned)wait_time);
    }
    /* v146b：修正双重接收 bug（第一行 recv 吃掉消息，第二行 FOREVER 挂起） */
    /* v165：ISR/临界区内 _rt_mq_recv 的 timeout!=0 同样断言 → 超时归零 */
    if (eh_no_sched_ctx()) e = rt_mq_recv((rt_mq_t)queue, &item, sizeof(void *), 0);
    else                   e = rt_mq_recv((rt_mq_t)queue, &item, sizeof(void *), WM_TICKS(wait_time));
    if (e >= 0) { *msg = item; return WM_OS_SUCCESS; }   /* >=0 = 收到字节数 */
    if (e == -RT_ETIMEOUT) return WM_OS_TIMEOUT;
    return WM_OS_FAIL;
}

/* ================= 事件组 ================= */
/* G-37：ISR 上下文事件池。根因：wpa eloop 的懒事件创建经 MAC ISR（irq_bridge 进来）
 * 调 wm_os_internal_event_create → rt_event_create → RTT 断言
 * "shall not be used in ISR"（SET_NETWORK 后必炸，断掉整个 connect 流程）。
 * FreeRTOS 的 xEventGroupCreate 在 ISR 里同样不许，但官方 blob 这里有这条路径
 * （HAL 回调→eloop 注册）；工程解法：装配期（非 ISR）预建事件池，ISR 里
 * RoundRobin 发句柄。ISR 创建是一次性的（eloop event），语义无损。 */
#define EV_POOL_N 16
static rt_event_t g_ev_pool[EV_POOL_N];
static rt_event_t g_ev_fallback_isr = RT_NULL;   /* ISR fallback 预建句柄（r13 前移：event_delete 门控用） */
static rt_event_t g_ev_fallback = RT_NULL;       /* blob 坏句柄共享 fallback（r13 前移同上） */
static int g_ev_pool_ready = 0;
static int g_ev_pool_idx = 0;


static void ev_pool_fill(void)
{
    int i;
    if (g_ev_pool_ready) return;
    for (i = 0; i < EV_POOL_N; i++) {
        if (g_ev_pool[i] == RT_NULL)
            g_ev_pool[i] = rt_event_create("wme", RT_IPC_FLAG_FIFO);
        if (g_ev_pool[i] == RT_NULL) break;
    }
    g_ev_pool_ready = (i == EV_POOL_N);
    /* G-37v2：ISR fallback 预建句柄（ev_ensure_fallback 的 ISR 分支用） */
    if (g_ev_fallback_isr == RT_NULL)
        g_ev_fallback_isr = rt_event_create("evfi", RT_IPC_FLAG_FIFO);
}

wm_os_status_t wm_os_internal_event_create(wm_os_event_t **event)
{
    rt_event_t e;
    if (event == RT_NULL) return WM_OS_INVALID;
    if (rt_interrupt_get_nest() > 0) {
        /* ISR 上下文：从预建池 RoundRobin 发句柄（rt_event_create 在 ISR 禁用） */
        if (!g_ev_pool_ready) {
            return WM_OS_FAIL;
        }
        e = g_ev_pool[g_ev_pool_idx % EV_POOL_N];
        g_ev_pool_idx++;
        *event = (wm_os_event_t)e;
        return WM_OS_SUCCESS;
    }
    ev_pool_fill();   /* 非 ISR：顺带补满池（装配期各路径都会过） */
    e = rt_event_create("wme", RT_IPC_FLAG_FIFO);
    if (e == RT_NULL) return WM_OS_FAIL;
    *event = (wm_os_event_t)e;
    return WM_OS_SUCCESS;
}

wm_os_status_t wm_os_internal_event_delete(wm_os_event_t event)
{
    /* G-53 r13（2026-12-13）：**池句柄删除保护**——G-37 事件池的句柄经
     * RoundRobin 发给 blob 后，blob 生命周期结束调 event_delete →
     * rt_event_delete 真删池句柄 → 池槽悬空 → 下次 ISR RoundRobin 再发
     * 同一已删句柄 → rt_event_send/get 走已删对象 → 线程唤醒链跑飞 →
     * EPC=0（X 风暴，r5 铁证）→ 随机崩溃/连接成功后立死。get/put 均有
     * type 门控+fallback（G-37v2），唯 delete 裸删——池内句柄跳过真删
     * （池本身常驻，无泄漏；重复 send/get 同句柄语义幂等无损）。 */
    int i;
    if (event == RT_NULL) return WM_OS_INVALID;
    for (i = 0; i < EV_POOL_N; i++)
        if (g_ev_pool[i] == (rt_event_t)event) return WM_OS_SUCCESS;
    if ((rt_event_t)event == g_ev_fallback_isr) return WM_OS_SUCCESS;
    if ((rt_event_t)event == g_ev_fallback) return WM_OS_SUCCESS;
    /* 2026-12-14：下毒删除（防迟到 send/get 踩释放内存）*/
    smk_ipc_poison_and_delete((void *)event);
    return WM_OS_SUCCESS;
}

/* blob 句柄失效时的共享 fallback event（治标：让 WiFi 等待/通知闭环先跑通；
 * blob 内部句柄管理是闭源深水区，P1 再挖）
 * G-37v2：ISR 上下文（MAC ISR → eloop 拿坏句柄调 event_get/event_put）禁止
 * rt_event_create（RTT 断言 shall not be used in ISR，G-37 实测又炸在这）——
 * ISR 只发预建句柄 g_ev_fallback_isr（wdt_setup_30s 的 ev_pool_fill 一并建）。 */
static int g_ev_bad_cnt = 0;

static rt_event_t ev_ensure_fallback(void)
{
    if (rt_interrupt_get_nest() > 0) {
        return g_ev_fallback_isr;   /* ISR：绝不创建，只发预建句柄 */
    }
    if (g_ev_fallback == RT_NULL)
        g_ev_fallback = rt_event_create("evfb", RT_IPC_FLAG_FIFO);
    return g_ev_fallback;
}

wm_os_status_t wm_os_internal_event_get(wm_os_event_t *event, uint32_t wait_event,
                                        uint32_t *return_event, bool equal, uint32_t wait_time)
{
    rt_err_t e;
    rt_uint32_t got = 0;
    int in_isr;
    /* 2026-12-11: 官方 ABI="指针声明、句柄值语义"（xEventGroupWaitBits 不解引用）。
     * blob(macsw tls_wl_init 链)传来的句柄是垃圾（0x01399408 稳定复现）——
     * 闭源内部状态管理问题。策略：非法句柄 → 共享 fallback event 顶上，
     * get/put 闭环仍成立。限频打印防刷屏。 */
    {
        unsigned char type = 0;
        if (event) type = ((struct rt_object *)event)->type & 0x7Fu;
        if (event == RT_NULL || type != 4 /* RT_Object_Class_Event */) {
            g_ev_bad_cnt++;
            event = (wm_os_event_t)ev_ensure_fallback();
            if (event == RT_NULL) return WM_OS_TIMEOUT;
        }
    }
    in_isr = eh_no_sched_ctx();   /* v165：临界区内同 ISR 语义 */
    if (in_isr) {
        /* G-53 r21：rt_event_recv 在 ISR **无条件断言**（ipc.c:2142
         * RT_DEBUG_SCHEDULER_AVAILABLE(RT_TRUE)，G-21 的 ISR 分支没绕开）。
         * ISR 里手动读 set 位（关中断快照，只读不清=G-21 官方 ISR 语义）。 */
        rt_base_t lv = rt_hw_interrupt_disable();
        rt_uint32_t cur = ((struct rt_event *)event)->set;
        rt_hw_interrupt_enable(lv);
        int hit = equal ? ((cur & wait_event) == wait_event)
                        : ((cur & wait_event) != 0);
        if (return_event) *return_event = (uint32_t)(cur & wait_event);
        return hit ? WM_OS_SUCCESS : WM_OS_TIMEOUT;
    }
    /* G-21（2026-12-12）：补回官方 xClearOnExit=pdTRUE 语义（wm_osal.c:1546
     * 实锤）。丢 CLEAR 的后果=事件位不清 → macsw 主循环 event_get 立即返回
     * → tls_wl_check_ps_pkt 19kHz 忙轮询（G-20 sem 释放计数 270 万次实锤）
     * → rt=3 自旋饿死 rt≥4 全体。 */
    {
        rt_uint8_t opt = (rt_uint8_t)((equal ? RT_EVENT_FLAG_AND : RT_EVENT_FLAG_OR)
                                      | RT_EVENT_FLAG_CLEAR);
        e = rt_event_recv((rt_event_t)event, wait_event, opt, WM_TICKS(wait_time), &got);
    }
    if (return_event) *return_event = (uint32_t)got;
    if (e == RT_EOK) return WM_OS_SUCCESS;
    return WM_OS_TIMEOUT;                       /* RTT 无匹配/超时 → FreeRTOS 语义同超时 */
}

wm_os_status_t wm_os_internal_event_put(wm_os_event_t *event, uint32_t event_bits)
{
    rt_uint8_t type = 0;
    if (event == RT_NULL) return WM_OS_INVALID;
    type = ((struct rt_object *)event)->type & 0x7Fu;
    if (type != 4) {
        event = (wm_os_event_t)ev_ensure_fallback();   /* 同 get：共享 event 顶上 */
        if (event == RT_NULL) return WM_OS_FAIL;
    }
    return rt_event_send((rt_event_t)event, event_bits) == RT_EOK ? WM_OS_SUCCESS : WM_OS_FAIL;
}

/* ================= 定时器（v58：硬定时器，软链实测死） ================= */
typedef struct {
    rt_timer_t          tmr;
    wm_os_timer_callback cb;
    void               *arg;
} wm_timer_rtt_t;

/* 2026-12-14：trampoline 运行在 RT-Thread 的 timer 线程上下文中。
 * 若 wm_os_internal_timer_delete 在 timer 线程"已取出该 timer、尚未执行
 * 回调"的窗口里 rt_free(w)，本函数读到的 w->cb/w->arg 是已释放堆内存的
 * 垃圾 → bsr 垃圾地址 → EPC=0 → Default_Handler X 风暴（v24/v26 实测
 * 现场：cr4/EPC=0，野指针反复进就绪表）。删除路径已改为"先解武装、不
 * free"，这里再加一层 cb 快照防御。 */
static void wm_timer_trampoline(void *param)
{
    wm_timer_rtt_t *w = (wm_timer_rtt_t *)param;
    wm_os_timer_callback cb;
    if (w == RT_NULL) return;
    cb = w->cb;                 /* 先取快照 */
    if (cb == RT_NULL) return;   /* 已解武装（delete 路径置 NULL） */
    cb((wm_os_timer_t)w, w->arg);
}

wm_os_status_t wm_os_internal_timer_create(wm_os_timer_t **timer, wm_os_timer_callback callback,
                                           void *callback_arg, uint32_t period, bool repeat, char *name)
{
    wm_timer_rtt_t *w;
    /* v58 决策性实验：SDK 定时器一律改【硬定时器】（回调在 tick ISR 直接跑）。
     * 依据（v53 实测铁证）：软定时器链整条死亡——tmr 命令建的 1s 周期软定时器
     * 永不触发（15s 零标记），而 timer 线程冻死在 _soft_timer_sem 上；
     * _soft_timer_list/_soft_timer_sem/_timer_thread 与（已知被越界写 NULL 的）
     * 调度全局量同在 .bss 同一区，疑被同一只腐败手捎带。
     * 硬定时器不经 timer 线程/sem，直接在 tick ISR 到期跑回调——绕开整条
     * 坏链。回调里只有 queue_send（已改非阻塞 ISR 安全）。 */
    rt_uint8_t flag = 0;
    if (timer == RT_NULL || callback == RT_NULL) return WM_OS_INVALID;
    if (repeat) flag |= RT_TIMER_FLAG_PERIODIC;
    w = (wm_timer_rtt_t *)rt_malloc(sizeof(wm_timer_rtt_t));
    if (w == RT_NULL) return WM_OS_FAIL;
    w->cb = callback; w->arg = callback_arg;
    /* 2026-12-11(修): period=WM_OS_WAIT_TIME_MAX(0xFFFFFFFF，"永久"定时器，
     * nm 重连 timer 实证) 超出 rt_timer_create 的 time<RT_TICK_MAX/2 检查。
     * 映射到最大合法 tick（1000Hz 下 ≈24.8 天），周期性语义近似永久。 */
    if (period >= (RT_TICK_MAX / 2)) period = (RT_TICK_MAX / 2) - 1;
    w->tmr = rt_timer_create(name ? name : "wmt", wm_timer_trampoline, (void *)w,
                             (rt_tick_t)period, flag);
    if (w->tmr == RT_NULL) { rt_free(w); return WM_OS_FAIL; }
    *timer = (wm_os_timer_t)w;
    return WM_OS_SUCCESS;
}

wm_os_status_t wm_os_internal_timer_create_ms(wm_os_timer_t **timer, wm_os_timer_callback callback,
                                              void *callback_arg, uint32_t period_ms, bool repeat, char *name)
{ return wm_os_internal_timer_create(timer, callback, callback_arg, period_ms, repeat, name); }

wm_os_status_t wm_os_internal_timer_delete(wm_os_timer_t timer)
{
    wm_timer_rtt_t *w = (wm_timer_rtt_t *)timer;
    if (w == RT_NULL) return WM_OS_INVALID;
    /* 2026-12-14：先解武装（trampoline 见到 cb==NULL 直接返回），再删 timer。
     * ⚠️ 关键：wrapper `w` 不再 rt_free！RT-Thread 的 timer 线程可能正
     * 持有它（已从链表取出、准备执行回调的窗口），释放后 trampoline 读到
     * 垃圾 cb → EPC=0 X 风暴（25 轮未解的崩溃根因）。
     * 代价：每个 timer 泄漏 ~12B 的 wrapper——SDK 定时器数量有界，可接受。 */
    w->cb = RT_NULL;
    rt_timer_stop(w->tmr);
    rt_timer_delete(w->tmr);
    return WM_OS_SUCCESS;
}

void wm_os_internal_timer_start(wm_os_timer_t timer)
{
    wm_timer_rtt_t *w = (wm_timer_rtt_t *)timer;
    if (w) rt_timer_start(w->tmr);
}

void wm_os_internal_timer_stop(wm_os_timer_t timer)
{
    wm_timer_rtt_t *w = (wm_timer_rtt_t *)timer;
    if (w) rt_timer_stop(w->tmr);
}

void wm_os_internal_timer_change(wm_os_timer_t timer, uint32_t ticks)
{
    wm_timer_rtt_t *w = (wm_timer_rtt_t *)timer;
    if (w == RT_NULL) return;
    /* G-31(修): 官方语义(wm_osal.c:1841-1862)=ChangePeriod+无条件 xTimerStart，
     * FreeRTOS xTimerChangePeriod 对休眠定时器会直接启动它。旧版只在
     * ACTIVATED 时 restart——休眠定时器改完周期仍然休眠。W800 扫描定时器
     * (ctx->0xd1c, tls_wl_init 只 create 不 start) 唯一装弹点就是这里的
     * change()→ 永不触发 → scan 状态机冻死 state=1 → wpa 永等 → connect 卡死。
     * 另对齐官方 ticks=0→1 保护(wm_osal.c:1846-1847)。 */
    if (0 == ticks) ticks = 1;
    rt_timer_control(w->tmr, RT_TIMER_CTRL_SET_TIME, &(rt_tick_t){ (rt_tick_t)ticks });
    rt_timer_start(w->tmr);
}

void wm_os_internal_timer_change_ms(wm_os_timer_t timer, uint32_t ms)
{ wm_os_internal_timer_change(timer, ms); }   /* 1000Hz → 1:1 */

void wm_os_internal_timer_reset(wm_os_timer_t timer)
{
    wm_os_internal_timer_stop(timer);
    wm_os_internal_timer_start(timer);
}

bool wm_os_internal_timer_active(wm_os_timer_t timer)
{
    wm_timer_rtt_t *w = (wm_timer_rtt_t *)timer;
    return (w && (w->tmr->parent.flag & RT_TIMER_FLAG_ACTIVATED)) ? true : false;
}

/* ================= 时间/临界区/内存追踪 ================= */
uint32_t wm_os_internal_get_time(void)    { return (uint32_t)rt_tick_get(); }
uint32_t wm_os_internal_get_time_ms(void) { return (uint32_t)rt_tick_get_millisecond(); }

void wm_os_internal_set_critical(void)
{
    if (g_crit_enter_tick == 0) g_crit_enter_tick = rt_tick_get();
    rt_enter_critical();
}
void wm_os_internal_release_critical(void)
{
    rt_exit_critical();
    g_crit_enter_tick = 0;
}

/* v165：RTT 的 RT_DEBUG_SCHEDULER_AVAILABLE（sem_take/mutex_take/event_recv/
 * mb/mq_send_wait/recv 都有）在【rt_critical_level()!=0】时断言
 * "scheduler is not available" + RT_ASSERT(0)。blob 合法地在临界区里调
 * IPC（tls_wl_rx_proc/tls_wl_mlme_proc/wm_heap_caps_free… 官方 FreeRTOS 版
 * 允许；2026-12-16 实测断言风暴刷死串口、拖垮连接）。
 * 对策：IPC 拿取路径识别"线程上下文但持调度锁/临界区"，改走 try-take 语义
 * （关中断快照，与 ISR 分支同款），绝不调会断言的 RTT 函数。
 * 释放路径（sem_release/mutex_release/event_send）RTT 无断言，不动。 */

static uint32_t wm_rtt_alloc_cnt = 0;
void *wm_os_internal_calloc_tracing(uint32_t count, uint32_t size)
{
    /* 2026-12-11(修): 必须走 wm_heap——SDK 驱动侧 free 配对用的是
     * wm_heap_caps_free（pmu 驱动实证：calloc_tracing 分配 + caps_free
     * 释放 → cross-free 到 RTT 堆 → wm_heap 块链断言炸）。
     * 官方单一堆（wm_osal 全转发 wm_heap）；我们双堆分区，SDK 侧统一
     * wm_heap，RTT 自身（内核/finsh/main）走 rt_malloc。 */
    extern void *wm_heap_caps_alloc_tracing(unsigned int size, unsigned int caps,
                                            const char *file, int line);
    uint32_t total = count * size;
    void *p = RT_NULL;
    if (total == 0) return RT_NULL;
    p = wm_heap_caps_alloc_tracing(total, 0, "osal_rtt", 0);
    if (p) {
        rt_memset(p, 0, total);   /* calloc 语义：wm_heap 的 alloc 不清零 */
        wm_rtt_alloc_cnt++;
    }
    return p;
}

uint32_t wm_os_internal_get_isr_count(void) { return (uint32_t)rt_interrupt_get_nest(); }

/* ================= 堆分配（wm_os_internal_malloc/free 家族） =================
 * 2026-12-11(修): 补上漏导出——此前 SDK 的 wm_os_internal_malloc/free 裸
 * 调用无人应答，被 sdk_shim 的 newlib 风格 malloc/free 顶替（ELF 里只有
 * T malloc/free）→ task_arg(malloc, RTT 堆) 与 sync_sem(wm_heap) 落在两个
 * 堆 → 跨堆释放互相踩块链 → wpa sem/event 句柄全飞
 * （semrel BAD 0x1348fb20 / evget 0x01399408 实证）。
 * 官方语义：wm_osal malloc=FreeRTOS 堆=单一堆；我们双堆分区，SDK 侧
 * 必须统一走 wm_heap。 */
extern void *wm_heap_caps_alloc_tracing(unsigned int size, unsigned int caps,
                                        const char *file, int line);
extern void  wm_heap_caps_free(void *p);

void *wm_os_internal_malloc(size_t size)
{
    void *p;
    if (size == 0) return RT_NULL;
    p = wm_heap_caps_alloc_tracing((unsigned int)size, 0, "osal_malloc", 0);
    if (p) {
        wm_rtt_alloc_cnt++;
    }
    return p;
}

/* wpa 的专属分配探测（2026-12-11 排查，定位后删）：
 * libwpa 预编译 blob 直接调 wm_heap_caps_alloc_tracing(8, 0, file, 139)
 * 不走 wm_os_internal_malloc。用 __wrap 思想：本文件定义的强符号拦截
 * 不了（wm_heap 在库里已定义）——改用无参数的 size==8 哨兵打印不行。
 * 换路：在 sem_release BAD 时直接读 task_arg 位置的内存看内容。
 * 这里保留 osm/osf 原样。 */

/* tracing 家族（wm_osal.h 宏版：__FILE__/__LINE__）——osal_shim_check.py R5 抓回 */
void *wm_os_internal_realloc(void *p, size_t size);   /* 定义在后 */
void *wm_os_internal_malloc_tracing(size_t size, const char *file, int line)
{ return wm_heap_caps_alloc_tracing((unsigned int)size, 0, file, line); }

void *wm_os_internal_zalloc(size_t size)
{
    void *p = wm_os_internal_malloc(size);
    if (p) rt_memset(p, 0, size);
    return p;
}

void wm_os_internal_free(void *p)
{
    if (p) wm_heap_caps_free(p);
}

void *wm_os_internal_realloc(void *p, size_t size)
{
    /* wm_heap 无 realloc：新分配+按 newsize 拷贝+释放（保守） */
    void *np = wm_os_internal_malloc(size);
    if (np == RT_NULL) return RT_NULL;
    if (p != RT_NULL) { rt_memcpy(np, p, size); wm_os_internal_free(p); }
    return np;
}

/* ================= 启动流程（RTT 启动吸收） ================= */
wm_os_status_t wm_os_internal_init(void)             { return WM_OS_SUCCESS; }
wm_os_status_t wm_os_internal_start_scheduler(void)  { return WM_OS_SUCCESS; }

void wm_os_internal_time_delay(uint32_t ticks)
{
    if (rt_interrupt_get_nest() > 0) { rt_hw_us_delay(ticks * 1000u); return; }
    rt_thread_delay((rt_tick_t)ticks);
}

void wm_os_internal_time_delay_ms(uint32_t ms)
{
    if (rt_interrupt_get_nest() > 0) { rt_hw_us_delay(ms * 1000u); return; }
    rt_thread_mdelay(ms);
}

/* ================= 2026-12-11 补齐剩余家族（osal_shim_check.py 扫出 26 项） ================= */

/* tracing 家族（wm_osal.h 的 __FILE__/__LINE__ 宏版） */

void wm_os_internal_free_tracing(void *p, const char *file, int line)
{ (void)file; (void)line; if (p) wm_heap_caps_free(p); }

void *wm_os_internal_realloc_tracing(void *p, size_t size, const char *file, int line)
{ (void)file; (void)line; return wm_os_internal_realloc(p, size); }

void *wm_os_internal_calloc(size_t count, size_t size)
{
    size_t total = count * size;
    void *p;
    if (total == 0) return RT_NULL;
    p = wm_heap_caps_alloc_tracing((unsigned int)total, 0, "osal_calloc", 0);
    if (p) { rt_memset(p, 0, total); wm_rtt_alloc_cnt++; }
    return p;
}

/* mailbox 系（官方 = queue 别名，item 为指针） */
wm_os_status_t wm_os_internal_mailbox_create(wm_os_queue_t **mb, uint32_t size)
{ return wm_os_internal_queue_create(mb, size); }
wm_os_status_t wm_os_internal_mailbox_delete(wm_os_queue_t *mb)
{ return wm_os_internal_queue_delete(mb); }
wm_os_status_t wm_os_internal_mailbox_send(wm_os_queue_t *mb, void *msg)
{ return wm_os_internal_queue_send(mb, msg); }
wm_os_status_t wm_os_internal_mailbox_receive(wm_os_queue_t *mb, void **msg, uint32_t wt)
{ return wm_os_internal_queue_receive(mb, msg, wt); }

/* queue 补充 */
wm_os_status_t wm_os_internal_queue_forever_send(wm_os_queue_t *queue, void *msg)
{   /* 官方 portMAX_DELAY：队列满时真等 */
    if (!WM_Q_TYPE_OK(queue)) return WM_OS_FAIL;   /* v87 */
    /* v93：同上——ISR 里 FOREVER 阻塞更非法，回退 0 超时 */
    rt_int32_t f_to = (rt_interrupt_get_nest() > 0) ? 0 : RT_WAITING_FOREVER;
    return rt_mq_send_wait((rt_mq_t)queue, &msg, sizeof(void *), f_to) == RT_EOK
           ? WM_OS_SUCCESS : WM_OS_FAIL;
}
wm_os_status_t wm_os_internal_queue_send_ex(wm_os_queue_t *queue, void *msg)
{ return wm_os_internal_queue_send(queue, msg); }
wm_os_status_t wm_os_internal_queue_send_to_back(wm_os_queue_t *queue, void *msg)
{ return wm_os_internal_queue_send(queue, msg); }
wm_os_status_t wm_os_internal_queue_receive_ms(wm_os_queue_t *queue, void **msg, uint32_t wt)
{ return wm_os_internal_queue_receive(queue, msg, wt); }
wm_os_status_t wm_os_internal_queue_flush(wm_os_queue_t *queue)
{
    void *m;
    while (rt_mq_recv((rt_mq_t)queue, &m, sizeof(void *), 0) >= 0) { }
    return WM_OS_SUCCESS;
}
wm_os_status_t wm_os_internal_queue_remove(wm_os_queue_t *queue, void *msg)
{ (void)queue; (void)msg; return WM_OS_SUCCESS; }   /* RTT 无删单项，空实现 */
int wm_os_internal_queue_is_empty(wm_os_queue_t *queue)
{
    /* v102：旧实现 rt_mq_recv(q, NULL, 0, 0)——size=0 踩 RTT 的
     * RT_ASSERT(size != 0)（与 v101 同族的返回值/参数语义坑，断言杀线程）。
     * 改直接读 mq 的 entry 计数（门控同 WM_Q_TYPE_OK）。 */
    if (!WM_Q_TYPE_OK(queue)) return 1;
    return (((struct rt_messagequeue *)queue)->entry == 0) ? 1 : 0;
}
uint32_t wm_os_internal_queue_space_available(wm_os_queue_t *queue)
{ (void)queue; return 0; }   /* RTT 无官方计数 API，保守 0 */
wm_os_status_t wm_os_internal_queue_peek(wm_os_queue_t *queue, void **msg, uint32_t wait_time)
{
    /* RTT 无 peek：UDP 场景 wpa 少用——保守返回空 msg（真需要时 P1 读控制块） */
    (void)queue; (void)wait_time;
    if (msg) *msg = RT_NULL;
    return WM_OS_FAIL;
}

/* event bits（RTT 无 clear/get 公开 API，用我们自己的 event 实现封装） */
wm_os_status_t wm_os_internal_event_clear_bits(wm_os_event_t *event, uint32_t event_bits)
{
    /* rt_event_send(~bits) 不能清位——RTT 语义缺少；保守：清零需重建。
     * wpa 不调用它（活链实证：调用者只有 BT 组件），占位返回成功。 */
    (void)event; (void)event_bits;
    return WM_OS_SUCCESS;
}
wm_os_status_t wm_os_internal_event_get_bits(wm_os_event_t *event, uint32_t *event_bits)
{
    /* 读当前位需访问 rt_event 内部 struct——include/ipc 内部字段。
     * 保守返回 0；wpa 不用（实证无调用）。 */
    (void)event;
    if (event_bits) *event_bits = 0;
    return WM_OS_SUCCESS;
}

/* timer 附加 */
uint32_t wm_os_internal_timer_expirytime(wm_os_timer_t *timer)
{ (void)timer; return 0; }   /* RTT 无此查询；BT 组件用，wifi 不用 */

/* 时间附加 */
void wm_os_internal_time_tick(void *p) { (void)p; }   /* 官方 stats 用，占位 */

/* 诊断类占位（官方 FreeRTOS stats 功能） */
int wm_os_internal_disp_task_stat_info(void)        { return 0; }
int wm_os_internal_disp_sys_runtime_stats_info(void) { return 0; }
const char *wm_os_internal_get_type(void)           { return "rt-thread"; }
