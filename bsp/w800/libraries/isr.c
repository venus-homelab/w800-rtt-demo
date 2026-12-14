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

    /* 2026-12-14 resume-wifi：每 1 秒打一次 VIC 三态（iser/ispr/iabr）。
     * 用途：连接静默期（nm_start 之后 scan/associate 无输出）直接看中断子系统
     * 实况——哪个 IRQ 在活动（iabr）/挂起（ispr）。bt_* 裸通道不占 console 锁。 */
    if (++g_irq_dump_cnt >= 1000)
    {
        extern void bt_str(const char *s);
        extern void bt_hex(unsigned int v);
        g_irq_dump_cnt = 0;
        bt_str("\r\n[vic] e=");
        bt_hex(*(volatile uint32_t *)0xE000E100u);
        bt_str(" p=");
        bt_hex(g_tick_ispr);
        bt_str(" a=");
        bt_hex(g_tick_iabr);
        /* 2026-12-14：CORET 实况。v25 实测 kicker 的 mdelay(2000) 只睡
         * ~65ms（快 30 倍）——SDK 在自己的时钟初始化里很可能重配了 CORET
         * （我们按 240MHz/1000Hz 配 RELOAD=239999，SDK 的 DT 语义是
         * CPU=80MHz→159999）。tick 错位会让 SDK 侧所有超时紊乱。 */
        bt_str("\r\nct=");
        bt_hex(*(volatile uint32_t *)0xE000E014u);   /* RELOAD */
        bt_hex(*(volatile uint32_t *)0xE000E018u);   /* VAL */
        bt_hex(*(volatile uint32_t *)0xE000E010u);   /* CSR */
    }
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

/* 外设 IRQ 公共入口（Phase 3 WiFi/后续设备接） */
void IRQ_Handler(void)
{
    extern void rt_hw_irq_dispatch(int irq);
    /* VIC IRQ 状态寄存器给出当前编号，暂不解析（Phase 1 无外设中断） */
    rt_interrupt_enter();
    rt_interrupt_leave();
}
