/*
 * W800 UART0 — rt_serial 设备驱动（console + finsh 输入）
 *
 * 寄存器（裸访问，bootloader 已配好 115200 8N1）：
 *   base = 0x40010600
 *   +0x00 line_ctrl / +0x0C fifo_ctrl / +0x14 int_mask / +0x18 int_src
 *   +0x1C fifo_status（tx[5:0] / rx[11:6]）
 *   +0x20 tx_data_window / +0x30 rx_data_window
 *
 * UART0 的时钟门控会被 bootloader/SDK 初始化流程关掉，所以每次访问都
 * 幂等置位 0x40000E00 bit1，否则写入黑洞。
 *
 * 说明：本 demo 的向量表还没有接 UART0 中断（IRQ16 → 向量 48），
 * 因此 RX 采用 10ms 轮询线程 + rt_hw_serial_isr() 喂环形缓冲区的方案。
 * 这样 finsh（用 INT_RX 方式打开设备）也能正常收到输入；后续接好
 * UART0 中断后，只需在 ISR 里调用 rt_hw_serial_isr() 并把轮询线程去掉。
 */
#include <rtdevice.h>
#include <rthw.h>

#define UART0_BASE      0x40010600u
#define UART_CLK_EN     (*(volatile uint32_t *)0x40000E00u)
#define UART0_FIFO      (*(volatile uint32_t *)(UART0_BASE + 0x1Cu))
#define UART0_TX        (*(volatile uint32_t *)(UART0_BASE + 0x20u))
#define UART0_RX        (*(volatile uint32_t *)(UART0_BASE + 0x30u))
#define TXFIFO_CNT(s)   ((s) & 0x3Fu)
#define RXFIFO_CNT(s)   (((s) >> 6) & 0x3Fu)

/* UART0 时钟门控位 */
#define UART0_GATE      (1u << 1)

static struct rt_serial_device serial0;

static rt_err_t uart_configure(struct rt_serial_device *serial,
                               struct serial_configure *cfg)
{
    RT_UNUSED(serial);
    RT_UNUSED(cfg);

    UART_CLK_EN |= UART0_GATE;
    return RT_EOK;   /* 波特率/格式由 bootloader 配好，不重配 */
}

static rt_err_t uart_control(struct rt_serial_device *serial, int cmd, void *arg)
{
    RT_UNUSED(serial);
    RT_UNUSED(cmd);
    RT_UNUSED(arg);

    /* RX 走轮询线程喂数据，不需要在这里开关中断 */
    return RT_EOK;
}

static int uart_putc(struct rt_serial_device *serial, char c)
{
    uint32_t guard = 2000u;

    RT_UNUSED(serial);

    /* 关中断做短等待：长时间关在临界区里等 FIFO 会踩 X 总线错，
     * guard 耗尽就丢字符，绝不挂死 */
    __asm__ volatile("psrclr ee, ie");
    UART_CLK_EN |= UART0_GATE;
    while ((TXFIFO_CNT(UART0_FIFO) >= 32u) && --guard) { }
    UART0_TX = (uint8_t)c;
    __asm__ volatile("psrset ee, ie");
    return 1;
}

static int uart_getc(struct rt_serial_device *serial)
{
    RT_UNUSED(serial);

    UART_CLK_EN |= UART0_GATE;
    if (RXFIFO_CNT(UART0_FIFO) > 0) {
        return (int)(UART0_RX & 0xFFu);
    }
    return -1;
}

static const struct rt_uart_ops uart_ops =
{
    .configure    = uart_configure,
    .control      = uart_control,
    .putc         = uart_putc,
    .getc         = uart_getc,
    .dma_transmit = RT_NULL,
};

/* ---------------- RX 轮询线程 ---------------- */

static struct rt_thread uart_rx_thread;
static rt_uint8_t uart_rx_stack[768];

static void uart_rx_thread_entry(void *parameter)
{
    RT_UNUSED(parameter);

    while (1)
    {
        UART_CLK_EN |= UART0_GATE;

        /* 有数据就交给 serial 框架：它会用 ops->getc 把 FIFO 读空，
         * 填进 Rx 环形缓冲区并触发 rx_indicate（finsh 的信号量）。 */
        if ((serial0.serial_rx != RT_NULL) && (RXFIFO_CNT(UART0_FIFO) > 0))
        {
            rt_hw_serial_isr(&serial0, RT_SERIAL_EVENT_RX_IND);
        }

        rt_thread_mdelay(10);
    }
}

int rt_hw_uart_init(void)
{
    /* 逐字段赋值（不用 RT_SERIAL_CONFIG_DEFAULT 复合字面量：8 个成员里有位域，
     * 老 gcc 报一串 "excess elements" 噪音，且看不出 bufsz 是否真的赋上） */
    serial0.ops             = &uart_ops;
    serial0.config.baud_rate  = BAUD_RATE_115200;
    serial0.config.data_bits  = DATA_BITS_8;
    serial0.config.stop_bits  = STOP_BITS_1;
    serial0.config.parity     = PARITY_NONE;
    serial0.config.bit_order  = BIT_ORDER_LSB;
    serial0.config.invert     = NRZ_NORMAL;
    serial0.config.bufsz       = RT_SERIAL_RB_BUFSZ;
    serial0.config.flowcontrol = RT_SERIAL_FLOWCONTROL_NONE;
    serial0.config.reserved    = 0;

    rt_hw_serial_register(&serial0, "uart0",
                          RT_DEVICE_FLAG_RDWR | RT_DEVICE_FLAG_STREAM,
                          RT_NULL);

    rt_thread_init(&uart_rx_thread, "uart0_rx", uart_rx_thread_entry, RT_NULL,
                   uart_rx_stack, sizeof(uart_rx_stack), 20, 10);
    rt_thread_startup(&uart_rx_thread);

    return 0;
}
