/*
 * W800 board 初始化
 *
 * - 时钟：沿用 bootloader 配置（PLL 240MHz，UART0 115200 8N1）
 * - 堆  ：__bss_end__ ~ 0x20028000（SRAM 低区，bss 之后）
 *         0x20028000 以上留给 SDK 侧 wm_heap（后续接 WiFi 时用），两套
 *         分配器分区不重叠；0x20047000~0x20048000 为主栈 4KB
 * - CORET：1ms tick。这里只置时钟源，ENABLE/TICKINT 留到 main() 打开
 */
#include <rtthread.h>
#include <rthw.h>
#include <rtdevice.h>

extern unsigned char __bss_end__[];

#define CORET_CSR      (*(volatile uint32_t *)0xE000E010u)
#define CORET_RELOAD   (*(volatile uint32_t *)0xE000E014u)
#define CORET_VAL      (*(volatile uint32_t *)0xE000E018u)
#define CPU_CLK_HZ     240000000u   /* bootloader 默认 PLL 240MHz */

#define VIC_ISER       (*(volatile uint32_t *)0xE000E100u)
#define IRQ_SYS_TICK   25           /* WM_IRQ_SYS_TICK -> CORET */

void rt_hw_board_init(void)
{
#ifdef RT_USING_HEAP
    rt_system_heap_init((void *)__bss_end__, (void *)0x20028000u);
#endif

    /* CORET 三步：先 LOAD，再 VAL=0 清计数器（漏这步会继承 bootloader
     * 遗留的计数值，跨过 RVR 边界后卡死），最后开时钟源 */
    CORET_RELOAD = (CPU_CLK_HZ / 1000u) - 1u;
    CORET_VAL    = 0u;
    CORET_CSR    = 0x4u;                          /* 仅 CLKSOURCE */

    VIC_ISER |= (1u << IRQ_SYS_TICK);              /* 使能 CORET 中断线 */

#ifdef RT_USING_COMPONENTS_INIT
    rt_components_board_init();
#endif

#ifdef RT_USING_CONSOLE
    extern int rt_hw_uart_init(void);
    rt_hw_uart_init();
    rt_console_set_device(RT_CONSOLE_DEVICE_NAME);
#endif
}
