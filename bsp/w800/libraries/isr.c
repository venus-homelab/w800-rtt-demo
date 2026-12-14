/*
 * W800 中断入口桩：CORET（VIC IRQ25）= RT-Thread tick；
 * 外设 IRQ 走 rt_hw_irq_dispatch 派发（动态安装的 handler）。
 */
#include <rtthread.h>
#include <rthw.h>

/* 2026-12-13 resume-wifi：tick ISR 采样 VIC ISPR/IABR 到全局。
 * 用途：X 风暴（190 次/秒）中 bt_mark 的现场打印会被自己打断（iser 打得出来、
 * ispr/iabr 打不完），而 tick ISR 每 1ms 必跑一次，由它采样、X 现场改读全局
 * （一次内存读，瞬间完成）→ 风暴中也能稳定指出"哪个 IRQ 挂起/活动"。
 * 基址：ISPR=0xE000E200（挂起） / IABR=0xE000E300（活动）。 */
volatile unsigned int g_tick_ispr = 0;
static unsigned int g_irq_dump_cnt = 0;
volatile unsigned int g_tick_iabr = 0;

/* CORET tick（VIC IRQ25 → 向量 57）：清标志 + tick + 时间片切换 */
void SysTick_Handler(void)
{
    rt_interrupt_enter();

    { volatile uint32_t flag = *(volatile uint32_t *)0xE000E010u; RT_UNUSED(flag); }
    g_tick_ispr = *(volatile uint32_t *)0xE000E200u;
    g_tick_iabr = *(volatile uint32_t *)0xE000E300u;
    /* 2026-12-14 恢复喂狗：第一晚清理 isr.c 时误删了 wdt_tick_feed 调用，
     * 而 ota_init 一开机就上膛 30s WDT → 删除后无人喂 → 设备每 30s 重启
     * （boot reason 反复出现、命令通道刚起来就被咬掉，v28 实测 30s 循环）。
     * wdt_tick_feed 定义在 phase2/wm_osal_rtt.c（双心跳判定 + 完整重装序列）。 */
    {
        extern void wdt_tick_feed(void);
        wdt_tick_feed();
    }
    /* 2026-12-14 v36：调度数据不变式检查（tick 里零开销，违规才打印+停机） */
    extern void sched_guard_tick(void);
    sched_guard_tick();

    /* 2026-12-14 重大修正：tick ISR 里【只采样、不打印】！
     * ⚠️ 昨夜~今晨的 X 风暴（EPC=0 + 野指针进就绪表，25 轮未解）是我们自己
     * 造成的：bt_str/bt_hex → bt_putc 里的 `psrclr ee,ie`/`psrset ee,ie` 会在
     * ISR 内部反复开关中断 → RT-Thread 的中断嵌套计数与
     * rt_interrupt_from/to_thread 全部错乱 → 野指针（正是那两个 .bss 变量
     * 自身的地址：0x20009ff8=rt_interrupt_to_thread）进就绪表 → EPC=0 风暴。
     * v20 加入 tick 打印后风暴才成为每轮必现，时间线实锤。
     * 打印改到 idle hook（线程上下文，无 psr 切换风险）。 */
    /* 2026-12-14 resume-wifi（修正）：每毫秒重屏蔽 WiFi 用不到的中断。
     * ⚠️ 昨夜重大笔误：之前写的是 0xE000E104——那是 ISER1（第二组 SET-ENABLE），
     * 不是 ICER！屏蔽完全没生效（v14~v19 的"无风暴"是形态轮换的巧合）。
     * 正确地址按 cpu_init.c 实锤的 VIC 寄存器偏移：ISER=+0x000(0xE000E100)、
     * ICER=+0x080(0xE000E180)、ISPR=+0x100(0xE000E200)、ICPR=+0x180、
     * IABR=+0x200(0xE000E300)。
     * 本轮新增：CRYPTION(27) 纳入屏蔽试验——它自 dt_auto_init 起一直
     * iser 使能 + ispr 挂起（0x08200000 里的 bit27），若是无主中断在空转吃
     * CPU，屏蔽后 scan/associate 应能推进。MD5 验证过 crypto 引擎可轮询工作，
     * 故屏蔽其中断应安全；若连接反而变坏，回退本条即可。 */
    *(volatile uint32_t *)0xE000E180u = (1u << 10) | (1u << 11) | (1u << 14) |
                                        (1u << 15) | (1u << 23) | (1u << 18) |
                                        (1u << 22) | (1u << 27);
    rt_tick_increase();
    rt_interrupt_leave();
}

/* 2026-12-14 教训归档：周期性的 VIC/CORET 打印【两个位置都闯过祸】——
 * ①tick ISR 里打印：bt_putc 的 psrclr/psrset 在 ISR 内切中断 → RTT 嵌套
 *   计数与 from/to_thread 错乱 → EPC=0 风暴（v20~v27 每轮必现）；
 * ②idle hook 里打印：v28 挪过去后系统改成开机 ~7s 必冻（冻在打印中途）。
 * 结论：诊断只留 X 异常现场的瞬时 dump（tick 采样的全局值 + 多行短输出），
 * 不做任何周期性打印。 */


/* 外设 IRQ 公共入口（Phase 3 WiFi/后续设备接） */
void IRQ_Handler(void)
{
    extern void rt_hw_irq_dispatch(int irq);
    /* VIC IRQ 状态寄存器给出当前编号，暂不解析（Phase 1 无外设中断） */
    rt_interrupt_enter();
    rt_interrupt_leave();
}
