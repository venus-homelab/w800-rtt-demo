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
volatile unsigned int g_tick_iabr = 0;

/* CORET tick（VIC IRQ25 → 向量 57）：清标志 + tick + 时间片切换 */
void SysTick_Handler(void)
{
    rt_interrupt_enter();

    { volatile uint32_t flag = *(volatile uint32_t *)0xE000E010u; RT_UNUSED(flag); }
    g_tick_ispr = *(volatile uint32_t *)0xE000E200u;
    g_tick_iabr = *(volatile uint32_t *)0xE000E300u;
    /* 2026-12-13 resume-wifi：每毫秒重屏蔽 WiFi 用不到的中断。
     * dt_auto_init 之后 SDK 才会开 I2C/ADC（单次 ICER 会被后续覆盖，必须持续压），
     * 这些无主中断一旦挂起就是电平触发无限重入（实测 X 风暴 190 次/秒、内存腐化）。
     * 位：I2C=10 ADC=11 GPIOA=14 GPIOB=15 I2S=23 TOUCH=18 PWM=22。
     * ICER 写 1 清使能，写 0 不动——只压这些位，WiFi 需要的 MAC/SEC/DMA/
     * CRYPTION/RSA/PMU/CORET/WDT 一律不碰。 */
    *(volatile uint32_t *)0xE000E104u = (1u << 10) | (1u << 11) | (1u << 14) |
                                        (1u << 15) | (1u << 23) | (1u << 18) | (1u << 22);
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
