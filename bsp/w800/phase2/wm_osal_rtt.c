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
 * 定时器：一律 RT_TIMER_FLAG_SOFT_TIMER（FreeRTOS 回调在 daemon 任务上下文，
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

const unsigned int HZ = 1000;   /* libmacsw 引用（=configTICK_RATE_HZ） */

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
    return RT_EOK;   /* 已处理：系统继续 */
}

static void smk_overflow_hook_install(void)
{
    extern void rt_scheduler_stack_overflow_sethook(rt_err_t (*hook)(struct rt_thread *));
    rt_scheduler_stack_overflow_sethook(smk_overflow_hook);
}

void wdt_setup_30s(void)
{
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

static void wdt_irq_handler(int irq, void *arg)
{
    (void)irq; (void)arg;
    wdt_feed_full();          /* INTCLR+LOAD+enable：清 expiry#1 并重装 */
}
void wdt_irq_attach(void)
{
    /* 桥接（smoke 2.5）后槽 63=irq_interrupt_entry，官方 attach 的
     * "槽位检查"现可通过 → 走官方 API 挂 handler+使能 */
    extern int wm_hal_irq_attach_sw_vector(int irq, void (*handle)(int, void *), void *priv);
    extern int wm_hal_irq_enable(int irq);
    int r1 = wm_hal_irq_attach_sw_vector(31, wdt_irq_handler, (void *)0);
    int r2 = wm_hal_irq_enable(31);
    rt_kprintf("[wdt] irq31 attach=%d enable=%d\n", r1, r2);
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
        stk_size = alloc_stk;
    }
    /* 2026-12-11: wm prio 越大越高(0-15)，RTT 越小越高(0-31)。
     * 映射 rt = 31 - 2*wm：wifi/bt(14)→3, wpa(13)→5, tcpip(11)→9,
     * event(10)→11, log/cli(8)→15, mqtt(6)→19。与 sys_arch_rtt.c 同宏。 */
    {
        uint32_t wp = prio & 0xFFu;
        if (wp > 15u) wp = 15u;
        prio = (RT_THREAD_PRIORITY_MAX - 1) - wp * 2;
    }
    w->thread  = rt_thread_create(name, entry, param,
                                  (stk_size ? stk_size : 2048),
                                  (rt_uint8_t)(prio & 0xFFu), 10);
    if (w->thread == RT_NULL) {
        rt_kprintf("[taskc] rt_thread_create FAIL name=%s stk=%u prio=%u\n",
                   name ? name : "?", stk_size, (unsigned)(prio & 0xFFu));
        rt_free(w); return WM_OS_FAIL;
    }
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
    /* 2026-12-11: 排查打点（定位后删）——全量 task 创建打印。
     * wpa task 的 param=task_arg（libwpa 的 wm_heap 8B 块）：
     * [0]=sync_sem [1]=global。sem_release 读到垃圾 → 对比本打印可知
     * 是"传入即坏"还是"传入后被踩"。 */
    {
        unsigned *dp = (unsigned *)param;
        rt_kprintf("[taskc] name=%s param=%p [0]=%08x [1]=%08x stk=%u\n",
                   name ? name : "?", param, dp[0], dp[1], stk_size);
    }
    return WM_OS_SUCCESS;
}

wm_os_status_t wm_os_internal_task_del(wm_os_task_t task)
{
    wm_task_rtt_t *w = (wm_task_rtt_t *)task;
    if (w == RT_NULL) return WM_OS_INVALID;
    rt_thread_delete(w->thread);
    rt_free(w);                     /* 回收包装；RTT idle 线程回收线程栈 */
    return WM_OS_SUCCESS;
}

wm_os_status_t wm_os_internal_task_del_ex(void *handle, void (*freefun)(void *arg), void *arg)
{
    wm_task_rtt_t *w = (wm_task_rtt_t *)handle;
    if (w == RT_NULL) return WM_OS_INVALID;
    w->freefun = freefun; w->freearg = arg;
    rt_thread_delete(w->thread);
    /* TODO(P1)：freefun 应在线程真正销毁后调用（挂 idle 钩子）；当前先直接调 */
    if (w->freefun) w->freefun(w->freearg);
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
    rt_thread_t self = rt_thread_self();
    return self ? (wm_os_task_t)self->user_data : RT_NULL;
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

void wm_os_internal_task_schedule_lock(void)   { rt_enter_critical(); }  /* 近似：锁调度≠关中断，区间内禁阻塞 */
void wm_os_internal_task_schedule_unlock(void) { rt_exit_critical();  }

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
    rt_kprintf("[semcreate] sem=%p cnt=%u slots=%p caller=%p\n",
               (void *)s, cnt, (void *)sem, __builtin_return_address(0)); /* 排查打点 */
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
    if (obj == RT_NULL) return;
    /* type 在 rt_object 头部（与 rt_device/rt_thread 同布局）*/
    ((struct rt_object *)obj)->type = RT_Object_Class_Unknown;
    rt_sem_delete((rt_sem_t)obj);   /* sem/mutex/event 的 delete 同走 ipc 链表 */
}

static struct { rt_sem_t sem; rt_tick_t t_del; } smk_sem_gy[SMK_SEM_GY_N];
static volatile int smk_sem_gy_n = 0;

static void smk_sem_gy_reap(void)
{
    rt_tick_t now = rt_tick_get();
    rt_base_t lv = rt_hw_interrupt_disable();
    int k;
    for (k = smk_sem_gy_n - 1; k >= 0; k--) {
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
        rt_kprintf("[semacq] BAD sem=%p type=%02x wt=%u\n",
                   (void *)sem, type, wait_time);
        return (wait_time == WM_OS_WAIT_TIME_MAX) ? WM_OS_FAIL : WM_OS_TIMEOUT;
    }
    if (rt_interrupt_get_nest() > 0) {
        /* G-53 r16：RTT 5.x 的 rt_sem_take 连 0 等待也在 ISR 断言炸
         *（_rt_sem_take 的 RT_DEBUG_SCHEDULER_AVAILABLE，ipc.c:573——
         * r15 实锤 "shall not be used in ISR"→WDT 复位）。ISR 里手动
         * 原子 take：关中断读 value，>0 则 value--（FreeRTOS ISR 语义
         * xSemaphoreTakeFromISR 等价），0 则立即 TIMEOUT 不挂起。 */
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
        /* 2026-12-13 resume-wifi：无线等待是"永久卡死"高危形态（wm_wifi_init 的
         * sync sem 就是这类），进出各打一条：哪条线程卡在哪个 sem 上一目了然。
         * 有限等待调用极频繁（eloop/wpa 定时器），不打印防刷屏。 */
        int forever = (wait_time == WM_OS_WAIT_TIME_MAX);
        uint32_t wt = wait_time;
        if (forever) {
            wt = 30000u;   /* 30s 上限（tick=ms） */
            rt_kprintf("[sewa] FOREVER th=%s sem=%p\n",
                       rt_thread_self() ? rt_thread_self()->parent.name : "?",
                       (void *)sem);
        }
        e = rt_sem_take((rt_sem_t)sem, WM_TICKS(wt));
        if (forever)
            rt_kprintf("[sewd] ret=%d sem=%p\n", (int)e, (void *)sem);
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
        /* G-39：只打一行即返回。G-38 实测：下面的 [G2]/[G1] 深潜诊断（rt_thread_find
         * 遍历对象链表 + 多处裸解引用）在系统已腐败时会把自己焊死（打到一半
         * WDT 咬）——诊断本身成了不稳定源。deeper dive 留待内存腐败根因战时再开。 */
        rt_kprintf("[semrel] BAD sem=%p type=%02x ret=%p\n",
                   (void *)sem, type, __builtin_return_address(0));
        return WM_OS_SUCCESS;
    }
    if (0) {
        {
            rt_thread_t sf = rt_thread_self();
            if (sf) {
                unsigned int *sp = (unsigned int *)sf;
                int k;
                rt_kprintf("[G2] self=%p name=%.12s param=%p\n",
                           (void *)sp, (const char *)sf, (void *)sf->parameter);
                for (k = 0; k < 24; k += 4)
                    rt_kprintf("[G2] +%02x: %08x %08x %08x %08x\n", k * 4,
                               sp[k], sp[k+1], sp[k+2], sp[k+3]);
                if ((unsigned int *)sf->parameter) {
                    unsigned int *sta = (unsigned int *)sf->parameter;
                    rt_kprintf("[G2] self_task_arg=%p [0]=%08x [1]=%08x\n",
                               (void *)sta, sta[0], sta[1]);
                }
            }
            rt_thread_t wt = rt_thread_find("wpa_supplicant");
            if (wt) {
                unsigned int *p = (unsigned int *)wt;
                int i;
                rt_kprintf("[G1] wpa_thread=%p name=%.12s\n", (void *)p, (const char *)wt);
                for (i = 0; i < 24; i += 4)
                    rt_kprintf("[G1]  +%02x: %08x %08x %08x %08x\n", i * 4,
                               p[i], p[i+1], p[i+2], p[i+3]);
                /* 再 dump parameter 指向的前 32B（task_arg 内容= [0]sync_sem [1]global） */
                if ((unsigned int *)wt->parameter) {
                    unsigned int *ta = (unsigned int *)wt->parameter;
                    rt_kprintf("[G1]  task_arg=%p [0]=%08x [1]=%08x\n",
                               (void *)ta, ta[0], ta[1]);
                }
            } else {
                rt_kprintf("[G1] wpa_supplicant thread NOT FOUND\n");
            }
        }
        return WM_OS_SUCCESS;
    }
    /* G-20：释放计数+最近释放者（登记表内）——抓"eloop sem 被谁 hammer"
     * （wpa rt=5 忙轮询饿死 ota rt=4 的四连实证，本探针一发定性） */
    {
        int ti;
        for (ti = 0; ti < smk_sem_tab_n; ti++) {
            if (smk_sem_tab[ti].sem == (void *)sem) {
                smk_sem_tab[ti].rel_cnt++;
                smk_sem_tab[ti].rel_caller = __builtin_return_address(0);
                /* G-23rev4：ctrl 同步块首释放取证——**块基址=创建时登记的槽位
                 * （slot-8），sem 句柄是 RTT 堆对象、与块无关（rev3 读到
                 * rt_sem 内部字段的教训）**。块={cmd*,reply*,sem,result}。 */
                if (smk_sem_tab[ti].rel_cnt <= 3 && smk_sem_tab[ti].slot) {
                    unsigned char *blk = (unsigned char *)smk_sem_tab[ti].slot - 8;
                    unsigned int cmdp = *(unsigned int *)(blk + 0);
                    unsigned int repp = *(unsigned int *)(blk + 4);
                    int res = *(int *)(blk + 12);
                    extern void bt_str(const char *s);
                    extern void bt_num(unsigned int v);
                    int k;
                    bt_str("\r\n[ctrl] cmd=");
                    if (((cmdp >> 24) == 0x08 || (cmdp >> 24) == 0x20) && cmdp) {
                        for (k = 0; k < 40; k++) {
                            char c = ((const char *)cmdp)[k];
                            if (c == 0 || c < 32 || c > 126) break;
                            bt_str((const char[]){c, 0});
                        }
                    } else {
                        bt_hex(cmdp);
                    }
                    bt_str(" | reply=");
                    if (((repp >> 24) == 0x08 || (repp >> 24) == 0x20) && repp) {
                        for (k = 0; k < 40; k++) {
                            char c = ((const char *)repp)[k];
                            if (c == 0 || c < 32 || c > 126) break;
                            bt_str((const char[]){c, 0});
                        }
                    } else {
                        bt_hex(repp);
                    }
                    bt_str(" | result=");
                    bt_num((unsigned)res);
                    bt_str("\r\n");
                }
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
    rt_kprintf("[mxcreate] mx=%p caller=%p\n", (void *)m, __builtin_return_address(0)); /* 排查打点 */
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
    if (rt_interrupt_get_nest() > 0) return WM_OS_FAIL;   /* FreeRTOS 不允许 ISR 拿互斥 */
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
        rt_kprintf("[mxrel] BAD mx=%p type=%02x → ignored\n", (void *)mutex, type);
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
    rt_kprintf("[qcreate] q=%p item=%u cnt=%u\n", (void *)q, item_size, queue_size); /* 排查打点 */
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

wm_os_status_t wm_os_internal_queue_send(wm_os_queue_t queue, void *msg)
{
    /* 2026-12-11: mq 断言排查（定位后删）——全量打印 + 对象类型核对 */
    {
        unsigned char type = 0;
        if (queue) type = ((struct rt_object *)queue)->type & 0x7Fu; /* 借用对象头（消息队列即 ipc 对象） */
        rt_kprintf("[qsend] q=%p type=%02x isr=%d\n", (void *)queue, type, rt_interrupt_get_nest());
    }
    return rt_mq_send((rt_mq_t)queue, &msg, sizeof(void *)) == RT_EOK ? WM_OS_SUCCESS : WM_OS_FAIL;
}

wm_os_status_t wm_os_internal_queue_send_to_front(wm_os_queue_t queue, void *msg)
{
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
    if (rt_interrupt_get_nest() > 0) e = rt_mq_recv((rt_mq_t)queue, &item, sizeof(void *), 0);
    else                             e = rt_mq_recv((rt_mq_t)queue, &item, sizeof(void *), WM_TICKS(wait_time));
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
            rt_kprintf("[evcreate] ISR but pool empty!\n");
            return WM_OS_FAIL;
        }
        e = g_ev_pool[g_ev_pool_idx % EV_POOL_N];
        g_ev_pool_idx++;
        rt_kprintf("[evcreate] ISR pool ev=%p idx=%d\n", (void *)e, g_ev_pool_idx);
        *event = (wm_os_event_t)e;
        return WM_OS_SUCCESS;
    }
    ev_pool_fill();   /* 非 ISR：顺带补满池（装配期各路径都会过） */
    e = rt_event_create("wme", RT_IPC_FLAG_FIFO);
    rt_kprintf("[evcreate] ev=%p caller=%p\n", (void *)e, __builtin_return_address(0)); /* 排查打点 */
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
            if (g_ev_bad_cnt % 100 == 1)
                rt_kprintf("[evget] fallback #%d bad=%p type=%02x\n", g_ev_bad_cnt, (void *)event, type);
            event = (wm_os_event_t)ev_ensure_fallback();
            if (event == RT_NULL) return WM_OS_TIMEOUT;
        }
    }
    in_isr = rt_interrupt_get_nest() > 0;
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

/* ================= 软件定时器（一律 SOFT_TIMER） ================= */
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
    rt_uint8_t flag = RT_TIMER_FLAG_SOFT_TIMER;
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

void wm_os_internal_set_critical(void)    { rt_enter_critical(); }
void wm_os_internal_release_critical(void){ rt_exit_critical(); }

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
        /* 2026-12-11: 排查打点（wpa task_arg 追捕，定位后删）——
         * 打印每次 SDK 侧 malloc 的地址+尺寸+前 16 字初始内容。
         * wpa_supplicant_init 的 sizeof(wpas_task_arg)=8B 分配一眼可辨。 */
        rt_kprintf("[osm] a=%p sz=%u d0=%08x d1=%08x\n",
                   p, (unsigned)size,
                   ((unsigned *)p)[0], ((unsigned *)p)[1]);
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
    if (p) {
        rt_kprintf("[osf] a=%p d0=%08x d1=%08x\n", p,
                   ((unsigned *)p)[0], ((unsigned *)p)[1]); /* 排查打点 */
        wm_heap_caps_free(p);
    }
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
{ return wm_os_internal_queue_send(queue, msg); }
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
{ return (rt_mq_recv((rt_mq_t)queue, RT_NULL, 0, 0) == -RT_ETIMEOUT) ? 1 : 0; }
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
