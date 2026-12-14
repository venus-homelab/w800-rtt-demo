/*
 * boot_trace.c — W800 启动链裸 UART0 打点（temp_rtt 静默排查用）
 *
 * 特点：
 *  - 无全局/静态状态：可在 reset_handler 里（bss 清零前）安全调用
 *  - 直接写 UART0 寄存器（bootloader 已配好 115200 8N1）
 *  - TX FIFO 满时带超时防死等（UART 死了也只丢字符不挂死）
 *
 * 打点表：
 *  R=reset入口(sp就绪) v=向量表拷贝完 d=data拷贝完 b=bss清完
 *  c=cpu_init完  S=soc_init完
 *  W=wm_start入口 1=hal_irq后 2=clock后 3=soc_basic后 4=sys_init(os+CORET)后
 *  5=libc后 T=task_create后 G=调度器启动前 g=调度器返回(正常不可达)
 *  M=wm_start_task入口(首个FreeRTOS任务在跑!) U=uart驱动后 F=flash后
 *  P=分区表后 N=nvs后 D=设备树auto后 C=组件init后 m=即将进main
 *  Z=temp_rtt main() 第一行
 */
#include <stdint.h>

/* 启动链打点开关：默认关闭，demo 串口输出保持干净。
 * 需要定位“上电就静默”时改成 1 重编，串口会吐出 R/v/d/b/c/t/k 等单字符。
 * 注意：Default_Handler 的异常现场（'X'）不受此开关影响，永远打印。 */
#ifndef BT_TRACE_BOOT
#define BT_TRACE_BOOT    0
#endif

#define BT_UART0_BASE    0x40010600u
#define BT_FIFO_STATUS   (*(volatile uint32_t *)(BT_UART0_BASE + 0x1Cu))
#define BT_TX_WINDOW     (*(volatile uint32_t *)(BT_UART0_BASE + 0x20u))
#define BT_RX_WINDOW     (*(volatile uint32_t *)(BT_UART0_BASE + 0x30u))

/* RCC 时钟使能寄存器（0x40000E00），bit1 = UART0 门控。
 * wm_soc_basic_init 会把 UART0 时钟关掉（mask 含 UART0_GATE_EN），
 * 裸打点必须自己把钟开回来，否则写入无效。 */
#define BT_RCC_CLK_EN    (*(volatile uint32_t *)0x40000E00u)
#define BT_RCC_UART0_GATE (1u << 1)

void bt_putc(char c)
{
    uint32_t guard = 2000000u;

    BT_RCC_CLK_EN |= BT_RCC_UART0_GATE;   /* 幂等开钟，每次都保 */

    /* fifo_status[5:0] = txfifo_count，等有空位(<32)，超时则放弃该字符 */
    while (((BT_FIFO_STATUS & 0x3Fu) >= 32u) && --guard) {
    }
    BT_TX_WINDOW = (uint8_t)c;
}

void bt_mark(char c)
{
#if !BT_TRACE_BOOT
    if (c != 'X')
        return;
#endif

    bt_putc('\r');
    bt_putc('\n');
    bt_putc(c);
    /* G-53 r18：Default_Handler 异常现场单值直出——S 桩打 X 后逐寄存器
     * hex（风暴时打不全），这里在 'X' 时直接读 CR3(EPC) 一值短打，
     * 风暴每轮 X 都带 EPC。bt_hex 太长，手打 8 hex 字符。 */
    if (c == 'X') {
        unsigned int epc, cr4;
        __asm__ volatile("mfcr %0, cr<3, 0>" : "=r"(epc));
        __asm__ volatile("mfcr %0, cr<4, 0>" : "=r"(cr4));
        {
            const char *hx = "0123456789abcdef";
            int k;
            bt_putc(' ');
            for (k = 28; k >= 0; k -= 4) bt_putc(hx[(epc >> k) & 0xFu]);
            bt_putc('/');
            for (k = 28; k >= 0; k -= 4) bt_putc(hx[(cr4 >> k) & 0xFu]);
        }
        /* 2026-12-13 resume-wifi：中断风暴定位。异常现场顺带打 VIC 三态：
         * ISER=已使能 / ISPR=挂起中 / IABR=活动中。风暴形态=某 IRQ 使能了但
         * 没有 handler 应答（或 handler 不清源）→ 电平触发反复进异常，看位图
         * 对照 wm_irq.h 的 WM_IRQ_* 编号即知是谁。基址见 irq_bridge_init：
         * ISER=0xE000E100 / ISPR=0xE000E200 / IABR=0xE000E300。 */
        /* ⚠️ 这里不能用 bt_str——非 'X' 场景下 bt_str 被 BT_TRACE_BOOT 开关静音，
         * 会一个字都不输出；用 bt_putc 逐字符打标签。 */
        /* ispr/iabr 用 tick ISR 采样的全局值（风暴中现读寄存器会被打断打不完，
         * 全局值一次内存读即可完成） */
        extern volatile unsigned int g_tick_ispr, g_tick_iabr;
        /* 2026-12-14：奇偶轮交替！单轮里四行（X/p/e/a）总长 ~50 字符，风暴中
         * 只有前 ~35 字符能出去（e/a 从未打出）。改成：奇数轮只打 X+p（挂起位），
         * 偶数轮只打 e+a（使能/活动位）——每轮 ≤20 字符，两轮拿全。 */
        {
            static unsigned int xpar = 0;
            extern volatile unsigned int g_tick_ispr, g_tick_iabr;

            xpar++;
            if (xpar & 1) {
                bt_putc('\r'); bt_putc('\n');
                bt_putc('p'); bt_putc('=');
                bt_hex(g_tick_ispr);          /* 挂起 */
            } else {
                bt_putc('\r'); bt_putc('\n');
                bt_putc('e'); bt_putc('=');
                bt_hex(*(volatile unsigned int *)0xE000E100u);   /* 使能 */
                bt_putc(' '); bt_putc('a'); bt_putc('=');
                bt_hex(g_tick_iabr);          /* 活动 */
            }
            bt_putc('\r'); bt_putc('\n');
        }
    }
}

/* ⚠️ 2026-12-13 resume-wifi 重要教训：bt_str/bt_num【不能】静音。
 * 曾为净化启动链给它们加 BT_TRACE_BOOT 开关，结果所有探针（netinfo 的
 * [F]/[NET]、th 线程表、kicker 的 [rf53]、g8f dump）的文本标签全消失，
 * 只剩 bt_hex 裸数值在串口刷——像"二进制垃圾刷屏"，白查半天全是自己人。
 * 启动链净化由 bt_mark 的 X-only 开关负责，这两个函数必须始终可用。 */
void bt_str(const char *s)
{
    while (*s) {
        bt_putc(*s++);
    }
}

void bt_num(unsigned int v)
{
    char buf[11];
    int n = 0;

    if (v == 0) {
        buf[n++] = '0';
    }
    while (v) {
        buf[n++] = (char)('0' + v % 10u);
        v /= 10u;
    }
    while (n) {
        bt_putc(buf[--n]);
    }
}

void bt_hex(unsigned int v)
{
    static const char digits[] = "0123456789abcdef";
    int i;


    bt_putc('0');
    bt_putc('x');
    for (i = 28; i >= 0; i -= 4) {
        bt_putc(digits[(v >> i) & 0xFu]);
    }
}

/* ===== 诊断 flag（线程上下文串口黑洞的替代观测手段）=====
 * 汇编里用纯 st.w 直写（禁调 C 函数——jbsr 会毒死 rte），
 * tick ISR 上下文（已证明能打印）定期 dump。 */
volatile unsigned int bt_f_restore;  /* 1=sp已加载 2=epc/epsr 3=r4-11 4=r15-31 5=fr 6=ipop前 */
volatile unsigned int bt_f_save;     /* 1=进入 2=fr已存 3=r15-31已存 4=sp已写回 */
volatile unsigned int bt_f_led;      /* 1=led进入 2=mdelay前 */

/* 裸 UART RX：fifo_status[11:6]=rxfifo_count。带轮询上限的读一个字节，
 * 读到返回 1，超时返回 0。RX 引脚/波特率由 bootloader 配好。 */
int bt_getc_timeout(uint8_t *c, uint32_t loops)
{
    while (loops--) {
        if (((BT_FIFO_STATUS >> 6) & 0x3Fu) > 0) {
            *c = (uint8_t)(BT_RX_WINDOW & 0xFFu);
            return 1;
        }
    }
    return 0;
}

void bt_dump_flags(void)
{
    unsigned int epc, psr;

    /* tick ISR 上下文：EPC = 被中断的主流程 PC（主流程卡在哪一目了然） */
    __asm volatile("mfcr %0, epc" : "=r"(epc));
    __asm volatile("mfcr %0, psr" : "=r"(psr));

    bt_str("\r\n[flg] rst=");
    bt_num(bt_f_restore);
    bt_str(" save=");
    bt_num(bt_f_save);
    bt_str(" led=");
    bt_num(bt_f_led);
    bt_str(" pc=");
    bt_hex(epc);
    bt_str(" psr=");
    bt_hex(psr);
}
