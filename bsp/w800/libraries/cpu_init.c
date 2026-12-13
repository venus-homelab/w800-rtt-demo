/*
 * CPU 初始化（Reset_Handler 在 bss 清零后调用）：
 * VBR 指向 RAM 向量表、独立 IRQ 栈、CHR.ISE、TSPR 全开
 * —— 全部来自 Nano 版 cpu_init.c 的验证参数（csi_gcc.h 的汇编原样内联，
 *    避免 BSP 与 RT-Thread 自带 c-sky 头的宏冲突）。
 * 另含 RT-Thread 的 VIC 中断管理接口（Phase 3 WiFi 驱动用）。
 */
#include <rtthread.h>
#include <rthw.h>

extern uint32_t irq_vectors[];      /* .vdata 区，startup 已拷入 */
extern uint32_t g_top_irqstack[];

/* VIC_BASE = TCIP(0xE000E000)+0x100 = 0xE000E100（CSI core_804.h 实锤）*/
#define VIC_ISER       (*(volatile uint32_t *)0xE000E100u)
#define VIC_ICER       (*(volatile uint32_t *)0xE000E104u)
#define VIC_ICPR       (*(volatile uint32_t *)0xE000E180u)
#define VIC_IABR       (*(volatile uint32_t *)0xE000E200u)
#define VIC_TSPR       (*(volatile uint32_t *)0xE000EC10u)

#define CHR_IAE        (1u << 4)      /* CHR 全局中断允许（官方必设，full 原缺！）*/
#define CHR_ISE        (1u << 14)     /* 独立中断栈 */

void rt_hw_cpu_init(void)
{
    uint32_t chr;

    __asm volatile("mtcr %0, vbr" : : "r"(irq_vectors));          /* VBR = RAM 向量表 */
    __asm volatile("mtcr %0, cr<15, 1>" : : "r"(g_top_irqstack)); /* Int_SP */
    /* CHR = cr<31,0>（官方 csi_gcc.h __set_CHR 实锤；原写 cr<17,0> 是错的，
     * 读回 0 = IAE 从未置位 → 全局中断锁死 → TSPEND/tick 全不响）*/
    __asm volatile("mfcr %0, cr<31, 0>" : "=r"(chr));
    chr |= CHR_ISE;                 /* A/B：只 ISE */
    __asm volatile("mtcr %0, cr<31, 0>" : : "r"(chr));

    VIC_TSPR = 0xFFu;    /* A/B 2026-12-10：IAE/ICPR/IABR/ISER 全摘除（0816 老版
                          * 只 ISE 即过 heap init——查这些新增谁是死因） */
}

/* ===== VIC 中断管理（RT-Thread 接口，Phase 3 WiFi 驱动用）===== */

static struct rt_irq_desc irq_desc[32];

rt_isr_handler_t rt_hw_interrupt_install(int vector, rt_isr_handler_t handler,
                                         void *param, const char *name)
{
    rt_isr_handler_t old = RT_NULL;

    if (vector >= 0 && vector < 32) {
        old = irq_desc[vector].handler;
        if (handler != RT_NULL) {
            irq_desc[vector].handler = handler;
            irq_desc[vector].param   = param;
        }
    }
    return old;
}

void rt_hw_interrupt_mask(int vector)
{
    if (vector >= 0 && vector < 32) {
        VIC_ICER = (1u << vector);
    }
}

void rt_hw_interrupt_umask(int vector)
{
    if (vector >= 0 && vector < 32) {
        VIC_ISER = (1u << vector);
    }
}

/* IRQ 公共入口（startup 向量表的外设项接这里） */
void rt_hw_irq_dispatch(int irq)
{
    rt_interrupt_enter();
    if (irq >= 0 && irq < 32 && irq_desc[irq].handler) {
        irq_desc[irq].handler(irq, irq_desc[irq].param);
    }
    rt_interrupt_leave();
}
