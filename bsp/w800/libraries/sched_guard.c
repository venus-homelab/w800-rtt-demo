/*
 * sched_guard.c —— 调度数据不变式检查（W800 X 风暴根因定位用，v42）
 *
 * 背景（v35 实锤）：X 风暴的机制是就绪表/current_thread 里出现野指针
 * （实测 "to 线程" = 0x20009fd8 = SDK 的 hal_irq_priv 数据区内），
 * CPU 据垃圾 sp 恢复上下文 → EPC=0 → 嵌套异常风暴。野指针的写入者一直
 * 抓不到——因为腐化发生后要过几个指令才炸，现场已被嵌套异常冲掉。
 *
 * 演进：
 *  v36~v40：tick ISR 里检查（1ms 粒度）→ 违规全 dump + for(;;) 停机。
 *           停机锁死了"腐化后"现场，但看不到腐化前谁在跑、凶手写入路径。
 *  v41    ：抓到 p0（timer 槽）head->next 被写成 NULL/0x30。
 *           偏移分析：若某调用方把 thread+20/24 的指针当线程传进
 *           rt_sched_remove/insert 等（其 RT_THREAD_LIST_NODE=t+80
 *           → 落在 t+100=init_tick / t+104=remaining_tick），链表操作
 *           就会把这些小整数写进 head->next —— 与 0x30/NULL 现场吻合。
 *  v42    ：停机改为 **记录 + 修复 + 继续**：
 *             - 首次违规：全 dump（原有内容 + tick/中断嵌套/最近 8 次
 *               线程切换/最近 4 个 tick 的 current_thread）+ 最后一次写入值
 *             - 修复：把非法 head 复位成自环（timer 线程自身节点未坏的
 *               情况下，它被 sem 唤醒时会重新正规入队，修复不丢线程）
 *             - 之后只计数不再打印（v20~v27 教训：ISR 里周期性打印会
 *               放大风暴；bt_putc 的 psrclr/psrset 切中断在 1000Hz 下有毒）
 *           目的：让系统活着走完连接流程 → 拿到 th/wifi info 输出 +
 *           腐化时刻的并发现场（切换环 + tick 历史），反推写入者。
 *
 * 用法：正常编译即生效；不需要时把 sched_guard_init 的 INIT_APP_EXPORT
 * 注释掉，或把 SCHED_GUARD_ON 改成 0 重编。
 */
#include <rtthread.h>
#include <rthw.h>

#ifndef SCHED_GUARD_ON
#define SCHED_GUARD_ON    1
#endif

/* W800 SRAM 区间（与链接脚本一致：288KB @0x20000000） */
#define SRAM_LO       0x20000000u
#define SRAM_HI       0x20048000u
#define PTR_OK(p)     (((rt_uintptr_t)(p) >= SRAM_LO) && ((rt_uintptr_t)(p) < SRAM_HI))

extern rt_list_t rt_thread_priority_table[RT_THREAD_PRIORITY_MAX];
extern rt_uint32_t rt_thread_ready_priority_group;

/* ---------- v42 取证增强 ---------- */
#define SG_SW_RING   8      /* 线程上下文切换环（rt_scheduler_sethook） */
#define SG_HIST      4      /* tick 采样的 current_thread 历史 */

static struct { void *from; void *to; } sg_sw[SG_SW_RING];
static volatile int sg_sw_idx;
static void  *sg_hist[SG_HIST];
static volatile int sg_hist_idx;
static volatile unsigned sg_violation;   /* 违规计数（只首次全 dump） */
static volatile unsigned sg_repaired;    /* 修复过的 head 数（累计） */
static volatile unsigned sg_tick;

static void sg_switch_hook(struct rt_thread *from, struct rt_thread *to)
{
    sg_sw[sg_sw_idx].from = (void *)from;
    sg_sw[sg_sw_idx].to   = (void *)to;
    sg_sw_idx = (sg_sw_idx + 1) % SG_SW_RING;
}

/* ---------- 现场打印 ---------- */
extern volatile unsigned int g_dbg_mask;

static void sg_dump_line(const char *why, void *bad)
{
    extern void bt_str(const char *s);
    extern void bt_hex(unsigned int v);
    extern void bt_num(unsigned int v);
    int prio;

    /* v281：dump 默认静音（g_dbg_mask bit5=0x20，dbg sg 打开）——修复逻辑
     * 不受影响（routine 仍在 rt_interrupt_leave 里跑），只是开机那轮
     * irq-repaired 全量 dump 太吵。 */
    if (!(g_dbg_mask & 0x20u)) return;

    bt_str("\r\n[SG] ");
    bt_str(why);
    bt_str(" bad=");
    bt_hex((unsigned int)(rt_uintptr_t)bad);
    bt_str(" cur=");
    bt_hex((unsigned int)(rt_uintptr_t)rt_cpu_self()->current_thread);
    bt_str(" group=");
    bt_hex(rt_thread_ready_priority_group);
    bt_str(" tick=");
    bt_num(sg_tick);
    bt_str(" nest=");
    bt_num((unsigned)rt_interrupt_get_nest());

    /* 当前线程的名字/优先级/sp */
    if (PTR_OK(rt_cpu_self()->current_thread))
    {
        rt_thread_t ct = rt_cpu_self()->current_thread;
        const char *nm = ct->parent.name ? ct->parent.name : "?";
        int ci;

        bt_str(" curname=");
        for (ci = 0; ci < RT_NAME_MAX && nm[ci]; ci++) bt_putc(nm[ci]);
        bt_str(" curprio=");
        bt_num(ct->sched_thread_ctx.sched_thread_priv.current_priority);
    }

    /* v46 取证 C：timer 线程（p0 槽主）自身节点字段——区分两种腐化形状：
     *   node.next=0 且 node.prev=&p0.next  → 节点被单字清零后又被合法 remove
     *   node.next/prev 合法但 p0.next=0    → 表头被直接写 0
     * 另：线程基址解名（A/B/C 到底是谁）。 */
    {
        /* _timer_thread 在 timer.c 是 static——改走公开 API：遍历线程对象
         * 容器链表找名字为 "timer" 的线程（rt_thread_find 同款路径）。 */
        extern struct rt_object_information *rt_object_get_information(enum rt_object_class_type type);
        struct rt_object_information *oi = rt_object_get_information(RT_Object_Class_Thread);
        rt_thread_t tt = RT_NULL;
        if (oi)
        {
            struct rt_list_node *n;
            for (n = oi->object_list.next; n != &oi->object_list; n = n->next)
            {
                struct rt_object *o = rt_list_entry(n, struct rt_object, list);
                if (o->name && o->name[0]=='t' && o->name[1]=='i' && o->name[2]=='m'
                    && o->name[3]=='e' && o->name[4]=='r' && o->name[5]==0)
                { tt = (rt_thread_t)o; break; }
            }
        }
        if (tt)
        {
            rt_list_t *tn = &RT_THREAD_LIST_NODE(tt);
            bt_str(" tnodebase=");
            bt_hex((unsigned int)(rt_uintptr_t)tt);
            bt_str(" tnode=");
            bt_hex((unsigned int)(rt_uintptr_t)tn->next);
            bt_str("/");
            bt_hex((unsigned int)(rt_uintptr_t)tn->prev);
            bt_str(" tstat=");
            bt_num(tt->sched_thread_ctx.stat & 0x0Fu);
        }
        bt_num(tt->sched_thread_ctx.stat & 0x0Fu);
    }

    /* v42 取证 A：腐化前最近 4 个 tick 的 current_thread（凶手就在其中） */
    for (prio = 0; prio < SG_HIST; prio++)
    {
        int i = (sg_hist_idx + prio) % SG_HIST;
        rt_thread_t t = (rt_thread_t)sg_hist[i];

        bt_str(" h");
        bt_num(prio);
        bt_str("=");
        bt_hex((unsigned int)(rt_uintptr_t)t);
        if (PTR_OK(t) && ((rt_thread_t)t)->parent.name)
        {
            const char *nm = ((rt_thread_t)t)->parent.name;
            int ci;
            bt_str("(");
            for (ci = 0; ci < RT_NAME_MAX && nm[ci]; ci++) bt_putc(nm[ci]);
            bt_str(")");
        }
    }

    /* v42 取证 B：最近 8 次线程切换（线程上下文；from/to 成对） */
    for (prio = 0; prio < SG_SW_RING; prio++)
    {
        int i = (sg_sw_idx + prio) % SG_SW_RING;
        rt_thread_t f = (rt_thread_t)sg_sw[i].from;
        rt_thread_t t = (rt_thread_t)sg_sw[i].to;

        bt_str(" s");
        bt_num(prio);
        bt_str("=");
        bt_hex((unsigned int)(rt_uintptr_t)f);
        bt_str(">");
        bt_hex((unsigned int)(rt_uintptr_t)t);
        if (PTR_OK(f) && f->parent.name)
        {
            const char *nm = f->parent.name;
            int ci;
            bt_str("(");
            for (ci = 0; ci < RT_NAME_MAX && nm[ci]; ci++) bt_putc(nm[ci]);
            bt_str(")");
        }
        bt_str("->");
        if (PTR_OK(t) && t->parent.name)
        {
            const char *nm = t->parent.name;
            int ci;
            bt_str("(");
            for (ci = 0; ci < RT_NAME_MAX && nm[ci]; ci++) bt_putc(nm[ci]);
            bt_str(")");
        }
    }

    /* 就绪表每级链表头/尾：野节点进哪条链一目了然（0x30/NULL 写进哪一级） */
    for (prio = 0; prio < RT_THREAD_PRIORITY_MAX; prio++)
    {
        rt_list_t *l = &rt_thread_priority_table[prio];

        bt_str("\r\n[SG] p");
        bt_num(prio);
        bt_str(" h=");
        bt_hex((unsigned int)(rt_uintptr_t)l->next);
        bt_str(" t=");
        bt_hex((unsigned int)(rt_uintptr_t)l->prev);

        if (PTR_OK(l->next) && l->next != l)
        {
            rt_thread_t t = rt_container_of(
                rt_list_entry(l->next, struct rt_sched_thread_ctx, thread_list_node),
                struct rt_thread, sched_thread_ctx);
            const char *nm = t->parent.name ? t->parent.name : "?";
            int ci;

            bt_str(" first=");
            for (ci = 0; ci < RT_NAME_MAX && nm[ci]; ci++) bt_putc(nm[ci]);
            bt_str(" sp=");
            bt_hex((unsigned int)(rt_uintptr_t)t->sp);
            bt_str(" prio=");
            bt_num(t->sched_thread_ctx.sched_thread_priv.current_priority);
        }
    }
}

/* v98：就绪组位图修复（腐化盲点补全）。实锤：tcpip stat=READY 却不运行
 * ——链表在、但 rt_thread_ready_priority_group 对应位被清（group@0x2000bc5c
 * 与 table@0x2000bc60 紧邻、同一只腐败手）。位图与链表不一致 = 就绪线程
 * 对调度器隐形。以链表为准双向对齐。 */
static void sg_repair_group(void)
{
    rt_ubase_t g = rt_thread_ready_priority_group;
    int prio;

    for (prio = 0; prio < RT_THREAD_PRIORITY_MAX; prio++)
    {
        rt_list_t *l = &rt_thread_priority_table[prio];
        int has = (l->next != l);
        int bit = (int)((g >> prio) & 1u);

        if (has && !bit)      g |= (1u << prio);
        else if (!has && bit) g &= ~(1u << prio);
    }
    rt_thread_ready_priority_group = g;
}

/* 非法 head 复位自环。只动 head，不动线程自身节点——
 * 被（疑似）挤出的线程若正阻塞在 IPC 上，其节点在挂起链里是好的，
 * 下次 rt_sched_insert_thread 会重新正规入队。 */
static void sg_repair_heads(int prio)
{
    rt_list_t *l = &rt_thread_priority_table[prio];

    if (!PTR_OK(l->next) || !PTR_OK(l->prev))
    {
        l->next = l;
        l->prev = l;
        sg_repaired++;
    }
}

/* v48：中断退出点守卫（rt_interrupt_leave_hook）。
 * 现场（v45~v48 四连复现）：rt_thread_priority_table[0].next 被单字写
 * NULL（.bss 布局：hal_irq_priv@0x2000bbf0 紧贴内核调度全局量，
 * table@0x2000bc60；写者疑似某段越界写，具体点未定位）。
 * 腐化后 1ms 内（下次 tick）才修=窗口内 rt_schedule 会拿 NULL 节点当
 * 线程 → EPC=0 X 风暴。本钩子在每个 ISR 退出点（handler 已跑完、
 * PendSV 换上路之前）全表扫一遍即席修复——把窗口压到 0。
 * 纯内存检查零打印；违规计数交 tick ISR 一次性 dump。 */
static volatile unsigned sg_reported = 0xFFFFFFFFu;

static void sg_irq_leave_hook(void)
{
    int prio;
    for (prio = 0; prio < RT_THREAD_PRIORITY_MAX; prio++)
    {
        rt_list_t *l = &rt_thread_priority_table[prio];
        if (!PTR_OK(l->next) || !PTR_OK(l->prev))
        {
            sg_repair_heads(prio);
            sg_violation++;
        }
    }
    sg_repair_group();   /* v98：位图与链表对齐 */
}

#if SCHED_GUARD_ON
/* tick ISR 里跑：零打印（除非违规），零阻塞 */
void sched_guard_tick(void)
{
    struct rt_thread *cur = rt_cpu_self()->current_thread;
    int prio;

    sg_tick++;
    sg_hist[sg_hist_idx] = (void *)cur;
    sg_hist_idx = (sg_hist_idx + 1) % SG_HIST;

    if (!PTR_OK(cur))
    {
        if (sg_violation++ == 0)
        {
            sg_dump_line("current_thread", cur);
        }
        return;   /* current_thread 坏 = 无从修复，只能等现场；不 halt */
    }

    /* v48/v50：腐化由中断退出钩子即席修复；tick 只负责首次 + 每 100 次
     * dump 一次（v50 实测每次修复都全量 dump = 33 次/分钟，本身成了噪声源）。 */
    if (sg_violation != sg_reported)
    {
        if (sg_reported == 0xFFFFFFFFu || (sg_violation - sg_reported) >= 100u)
        {
            sg_reported = sg_violation;
            sg_dump_line("irq-repaired", (void *)0);
        }
    }
}
#endif

static int sched_guard_init(void)
{
#if SCHED_GUARD_ON
    /* v42：抓线程上下文切换环（rt_scheduler_sethook 全局唯一，无人占用） */
    rt_scheduler_sethook(sg_switch_hook);
    /* v48：中断退出点即席修复（ Every SDK ISR  exit 必经 rt_interrupt_leave） */
    /* v53 诊断：临时摘掉中断退出 heal，验证软定时器是否恢复
    rt_interrupt_leave_sethook(sg_irq_leave_hook); */

    /* 初期确认一次：把合法基线打出来，之后只有违规才打 */
    {
        extern void bt_str(const char *s);
        extern void bt_hex(unsigned int v);
        bt_str("\r\n[SG] armed cur=");
        bt_hex((unsigned int)(rt_uintptr_t)rt_cpu_self()->current_thread);
        bt_str(" group=");
        bt_hex(rt_thread_ready_priority_group);
        bt_str(" v42 record+repair\r\n");
    }
#endif
    return 0;
}
INIT_APP_EXPORT(sched_guard_init);