/*
 * W800 中断入口桩：CORET（VIC IRQ25）= RT-Thread tick；
 * 外设 IRQ 走 rt_hw_irq_dispatch 派发（动态安装的 handler）。
 */
#include <rtthread.h>
#include <rthw.h>

/* CORET tick（VIC IRQ25 → 向量 57）：清标志 + tick + 时间片切换 */
void SysTick_Handler(void)
{
    rt_interrupt_enter();

    { volatile uint32_t flag = *(volatile uint32_t *)0xE000E010u; RT_UNUSED(flag); }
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
