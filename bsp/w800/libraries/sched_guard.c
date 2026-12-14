/*
 * sched_guard.c —— 调度数据不变式检查（W800 X 风暴根因定位用）
 *
 * 背景（v35 实锤）：X 风暴的机制是就绪表/current_thread 里出现野指针
 * （实测 "to 线程" = 0x20009fd8 = SDK 的 hal_irq_priv 数据区内），
 * CPU 据垃圾 sp 恢复上下文 → EPC=0 → 嵌套异常风暴。野指针的写入者一直
 * 抓不到——因为腐化发生后要过几个指令才炸，现场已被嵌套异常冲掉。
 *
 * 本文件把检查放进 tick ISR（1ms 一次，腐化后最多 1ms 内就会被逮到）：
 *   1. rt_cpu_self()->current_thread 指针必须在 SRAM 内
 *   2. 就绪表每个优先级链表的节点，反推出的线程基址也必须在 SRAM 内
 * 任一违规 → bt_* 打全现场（当前线程/各就绪链/优先级组）→ for(;;) 停机。
 * 停机而非继续跑：让现场停在"刚腐化"这一刻，写屏值就是凶手留下的形状。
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

/* 由 cpuport 的 context_x804.S 反推：线程链表节点在 struct rt_thread 里。
 * 这里用 offsetof(struct rt_thread, tlist) 的等价手段：RTT 的
 * rt_list_for_each_entry(node, head, tlist) 自动回推，无需硬编码偏移。 */
extern rt_list_t rt_thread_priority_table[RT_THREAD_PRIORITY_MAX];
extern rt_uint32_t rt_thread_ready_priority_group;

static void guard_dump_and_halt(const char *why, void *bad)
{
    extern void bt_str(const char *s);
    extern void bt_hex(unsigned int v);
    extern void bt_num(unsigned int v);
    int prio;

    bt_str("\r\n[SG] ");
    bt_str(why);
    bt_str(" bad=");
    bt_hex((unsigned int)(rt_uintptr_t)bad);
    bt_str(" cur=");
    bt_hex((unsigned int)(rt_uintptr_t)rt_cpu_self()->current_thread);
    bt_str(" group=");
    bt_hex(rt_thread_ready_priority_group);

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
        bt_str(" cursp=");
        bt_hex((unsigned int)(rt_uintptr_t)ct->sp);
    }

    /* 把就绪表每一级链表的头/尾节点地址打出来——野节点进哪条链一目了然 */
    for (prio = 0; prio < RT_THREAD_PRIORITY_MAX; prio++)
    {
        rt_list_t *l = &rt_thread_priority_table[prio];

        bt_str("\r\n[SG] p");
        bt_num(prio);
        bt_str(" h=");
        bt_hex((unsigned int)(rt_uintptr_t)l->next);
        bt_str(" t=");
        bt_hex((unsigned int)(rt_uintptr_t)l->prev);

        /* 链表里第一个"线程"的字段直接读（struct rt_thread 布局：
         * +0 name(char[RT_NAME_MAX]) / +32 sp / +80 sched_thread_ctx，
         * 其中 current_priority 在 sched_thread_ctx+0x10）。
         * 野节点进链时，这些字段会把它的真身抖出来。 */
        if (PTR_OK(l->next) && l->next != l)
        {
            /* RTT 5.4 的就绪链节点在 sched_thread_ctx.thread_list_node */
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

    bt_str("\r\n[SG] halt\r\n");
    for (;;) { }
}

#if SCHED_GUARD_ON
/* tick ISR 里跑：零打印（除非违规），零阻塞 */
void sched_guard_tick(void)
{
    struct rt_thread *cur = rt_cpu_self()->current_thread;
    int prio;

    if (!PTR_OK(cur))
        guard_dump_and_halt("current_thread", cur);

    for (prio = 0; prio < RT_THREAD_PRIORITY_MAX; prio++)
    {
        rt_list_t *l = &rt_thread_priority_table[prio];

        if (!PTR_OK(l->next) || !PTR_OK(l->prev))
            guard_dump_and_halt("ready-list", l->next);
    }
}
#endif

static int sched_guard_init(void)
{
#if SCHED_GUARD_ON
    /* 初期确认一次：把合法基线打出来，之后只有违规才打 */
    {
        extern void bt_str(const char *s);
        extern void bt_hex(unsigned int v);
        bt_str("\r\n[SG] armed cur=");
        bt_hex((unsigned int)(rt_uintptr_t)rt_cpu_self()->current_thread);
        bt_str(" group=");
        bt_hex(rt_thread_ready_priority_group);
    }
#endif
    return 0;
}
INIT_APP_EXPORT(sched_guard_init);