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

/* ============ v183：console 行级黑匣子（X 崩时 dump 最后 N 行） ============
 * 纯旁路：uart_putc 是 rt_kprintf/console 的最终出口，所有日志经此。
 * 攒成行存 12×100 环形缓冲；bt_mark('X') 崩时逐字 bt_putc 打出
 * （只读静态数组，无新调用、无递归、不改变原输出路径）。
 * 解决“X 崩时栈被覆盖无法回溯”的盲区——直接看崩前最后一轮日志。 */
#define BB_LINES 12
#define BB_LEN   100
/* v244：bb_buf 回到 [12][100]——v243 扩行版 G3 阶段更早 X，嫌疑撤除。
 * 已知事实：bb_buf(+1200B) 后紧贴 bb_col→bb_line→rt_assert_hook→
 * rt_object_*_hook→rt_thread_ready_priority_group→就绪表（历史悬案统一
 * 解释），bb_put 已有下标钳制防放大；第一脚（往 bb 区写日志内容的
 * 野手）仍未落网，见 TODO-wifi.md 专项三。 */
char bb_buf[12][100];
volatile unsigned int bb_line;
volatile unsigned int bb_col;

void bb_put(char c)
{
    /* v238（止血）：bb_line/bb_col 是无锁 volatile 下标，一旦被乱写手踩
     * 成大值，bb_buf[bb_line][bb_col++] 就是任意地址写原语（每个打印
     * 字符都执行！）。入侵即重置+计数，绝不让它放大。 */
    if (bb_line >= BB_LINES || bb_col >= BB_LEN) {
        extern volatile unsigned int g_bb_bad_idx;
        g_bb_bad_idx++;
        bb_line = 0;
        bb_col = 0;
    }
    if (c == '\n' || c == '\r') {
        if (bb_col) {
            bb_buf[bb_line][bb_col] = 0;
            bb_line = (bb_line + 1) % BB_LINES;
            bb_col = 0;
        }
        return;
    }
    if (bb_col < BB_LEN - 1) bb_buf[bb_line][bb_col++] = c;
}
volatile unsigned int g_bb_bad_idx = 0;   /* 下标被踩次数（ng_stk_poll 转报） */

static int uart_putc(struct rt_serial_device *serial, char c)
{
    bb_put(c);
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

volatile unsigned char g_ota_rx_lock = 0;   /* v217：OTA xmodem 接收期=1，
                                             * 轮询线程让出 FIFO（竞态修复） */

static void uart_rx_thread_entry(void *parameter)
{
    RT_UNUSED(parameter);

    while (1)
    {
        UART_CLK_EN |= UART0_GATE;

        /* v217：g_ota_rx_lock=1 期间（upd xmodem 收包中）本线程不吃 FIFO。
         * 竞态实锤：WiFi/SDK 初始化后 serial_rx 被分配（此前 NULL 空转），
         * 本线程每 10ms 抽干 FIFO 填进无人消费的 serial 环形缓冲（finsh 已
         * 关闭），与 xmodem 裸读 FIFO 抢字节 → 1024B 块损 → 假 ACK →
         * OTA 必败且设备死。"跑过 WiFi 后 OTA 必坏"的机制根。 */
        if ((g_ota_rx_lock == 0u) && (serial0.serial_rx != RT_NULL) &&
            (RXFIFO_CNT(UART0_FIFO) > 0))
        {
            rt_hw_serial_isr(&serial0, RT_SERIAL_EVENT_RX_IND);
        }

        rt_thread_mdelay(10);
    }
}

#ifndef RT_USING_FINSH
/* 无 finsh 时不起 RX 轮询线程：ota 线程的 bt_getc_timeout 独占 RX 通道。
 * 2026-12-14 实测教训：uart0_rx 轮询线程和 ota 线程抢 FIFO，命令首字节
 * 常被 finsh 吃掉（症状：命令变成 "ifi xxx"、wifi 触发不了连接）。 */
#define UART_RX_POLL_FINSH_ONLY 1
#endif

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

    /* 注册必须带 RT_DEVICE_FLAG_INT_RX：finsh 用 INT_RX|STREAM 打开 console，
     * rt_serial_open 会校验 oflag 与 dev->flag，缺这个位直接 -RT_EIO 失败，
     * 表现为"串口有输出但敲命令毫无反应" */
    rt_hw_serial_register(&serial0, "uart0",
                          RT_DEVICE_FLAG_RDWR | RT_DEVICE_FLAG_INT_RX |
                          RT_DEVICE_FLAG_STREAM,
                          RT_NULL);

    return 0;
}

/* ---------------- RX 轮询线程（组件初始化阶段启动） ----------------
 *
 * 注意：线程不能建在 rt_hw_uart_init 里。rt_hw_uart_init 由
 * rt_hw_board_init 调用，而 rtthread_startup() 里 board_init 发生在
 * rt_system_scheduler_init() 之前——此时 rt_thread_priority_table 还没
 * 初始化（全零），rt_thread_startup 插进去等于插进空链表，线程静默丢失。
 * 用 INIT_APP_EXPORT 挪到 main 线程的 rt_components_init() 里执行，与
 * demo_init / finsh_system_init 同阶段，安全。
 */
static int uart_rx_poll_init(void)
{
#ifndef UART_RX_POLL_FINSH_ONLY
    rt_thread_init(&uart_rx_thread, "uart0_rx", uart_rx_thread_entry, RT_NULL,
                   uart_rx_stack, sizeof(uart_rx_stack), 20, 10);
    rt_thread_startup(&uart_rx_thread);
#endif

    return 0;
}
INIT_APP_EXPORT(uart_rx_poll_init);
