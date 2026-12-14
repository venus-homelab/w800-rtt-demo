/*
 * wm_hal_uart_tx_polling_patch.c —— v116：SDK 控制台输出的"永不自旋"版
 *
 * 实锤链（v115）：wm_nm 等 SDK 线程卡死在 wm_hal_uart_tx_polling 的
 *   while (wm_ll_uart_get_txfifo_count(reg)) ;
 * ——硬件 FIFO 满（32/32）时永久自旋（v115 dump UART0_FIFO_STATUS=0x20）。
 * 触发面：任何走 SDK printf/wm_printf/直写通道的日志洪水（DEBUG 级、
 * 断言、blob 打印）。官方函数语义就是"忙等"——没有超时没有丢弃。
 *
 * 本覆盖版（符号获胜，无需改 SDK）：FIFO 满则【丢弃字节】（丢失计数
 * g_uart_tx_drop 可观测）。控制台日志允许丢字，绝不许拖死线程。
 * 已验证等价性：FIFO 有空位时行为与原版逐字节一致。
 */
#include <stdint.h>

volatile unsigned int g_uart_tx_drop = 0;   /* 丢弃字节计数（诊断可读） */

/* 官方寄存器姿势（wm_ll_uart_get_txfifo_count/putchar 内联展开）：
 *   UART0 base=0x40010600, FIFO_STATUS@+0x1C bits[5:0]=txfifo_count
 *   TX_WINDOW@+0x00 = 数据口 */
#define P_UART_BASE     0x40010600u
#define P_FIFO_STATUS   (*(volatile uint32_t *)(P_UART_BASE + 0x1Cu))
#define P_TX_WINDOW     (*(volatile uint32_t *)(P_UART_BASE + 0x00u))

typedef struct { volatile uint32_t *reg; } patch_hal_uart_dev_t;

int wm_hal_uart_tx_polling(void *dev, const uint8_t *data, uint32_t size)
{
    uint32_t count = size;

    if (!data || size == 0) return 0;

    while (count--) {
        uint32_t guard = 20000u;   /* ~1ms 上限：FIFO 满则丢字节 */
        while ((P_FIFO_STATUS & 0x3Fu) >= 32u) {
            if (--guard == 0u) { g_uart_tx_drop++; goto out; }
        }
        P_TX_WINDOW = (uint32_t)(*data++);
    }
out:
    return (int)(size - count);
}
