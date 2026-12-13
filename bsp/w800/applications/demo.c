/*
 * demo.c —— W800 RT-Thread demo 的入口（RT_USING_USER_MAIN 的 main()）
 *
 * 硬件：Neptune HH-SLNPT10x（WinnerMicro W800 / CK804EF）
 *   LED      : PB8，低电平点亮
 *   console  : UART0，115200 8N1（bootloader 已配好，libraries/drv_uart.c）
 *
 * 功能：
 *   - led 线程：500ms 翻转 PB8
 *   - heartbeat 线程：每 2s 打印运行时间
 *   - msh 命令：demo_ver / led_on / led_off / led_toggle
 *
 * 历史：迁出前的 applications/main.c 是没跑通的 Phase1 led/ota 探针版
 * （链接缺 phase2 符号），已备份到 legacy/main.c，不参与编译。
 */
#include <rtthread.h>
#include <finsh.h>

/* GPIOB：data=+0x00, data_en=+0x04, dir=+0x08, af_sel=+0x10 */
#define GPIOB_BASE     0x40011400u
#define GPIOB_DATA     (*(volatile rt_uint32_t *)(GPIOB_BASE + 0x00u))
#define GPIOB_DATA_EN  (*(volatile rt_uint32_t *)(GPIOB_BASE + 0x04u))
#define GPIOB_DIR      (*(volatile rt_uint32_t *)(GPIOB_BASE + 0x08u))
#define GPIOB_AF_SEL   (*(volatile rt_uint32_t *)(GPIOB_BASE + 0x10u))
#define LED_BIT        (1u << 8)     /* PB8 */

#define CORET_CSR      (*(volatile rt_uint32_t *)0xE000E010u)

static struct rt_thread led_thread;
static rt_uint8_t led_stack[512];

static struct rt_thread heartbeat_thread;
static rt_uint8_t heartbeat_stack[768];

static volatile rt_bool_t led_blink_enabled = RT_TRUE;

/* 板载 LED 低电平点亮 */
static void led_set(rt_bool_t on)
{
    if (on)
        GPIOB_DATA &= ~LED_BIT;
    else
        GPIOB_DATA |= LED_BIT;
}

static void led_set_mode(rt_bool_t enable, rt_bool_t on)
{
    led_blink_enabled = enable;
    led_set(on);
}

/* 读回 PB8 电平：低=点亮（读 GPIOB_DATA bit8，不依赖任何内部标志） */
static const char *led_state_str(void)
{
    return (GPIOB_DATA & LED_BIT) ? "OFF (level=1)" : "ON (level=0)";
}

static void led_gpio_init(void)
{
    GPIOB_AF_SEL  &= ~LED_BIT;   /* 复用功能关闭 -> 普通 GPIO */
    GPIOB_DIR     |= LED_BIT;    /* 输出 */
    GPIOB_DATA_EN |= LED_BIT;    /* 数据窗口使能 */
    led_set(RT_FALSE);
}

static void led_thread_entry(void *parameter)
{
    rt_bool_t on = RT_FALSE;

    RT_UNUSED(parameter);

    while (1)
    {
        if (led_blink_enabled)
        {
            on = !on;
            led_set(on);
        }

        rt_thread_mdelay(500);
    }
}

static void heartbeat_thread_entry(void *parameter)
{
    RT_UNUSED(parameter);

    while (1)
    {
        rt_uint32_t tick = rt_tick_get();

        rt_kprintf("[w800-demo] uptime %u.%03u s\n",
                   (unsigned int)(tick / RT_TICK_PER_SECOND),
                   (unsigned int)(tick % RT_TICK_PER_SECOND));
        rt_thread_mdelay(2000);
    }
}

static int demo_init(void)
{
    led_gpio_init();

    rt_thread_init(&led_thread, "led", led_thread_entry, RT_NULL,
                   led_stack, sizeof(led_stack), 12, 10);
    rt_thread_startup(&led_thread);

    rt_thread_init(&heartbeat_thread, "heartbeat", heartbeat_thread_entry, RT_NULL,
                   heartbeat_stack, sizeof(heartbeat_stack), 15, 10);
    rt_thread_startup(&heartbeat_thread);

    return RT_EOK;
}
INIT_APP_EXPORT(demo_init);

/* msh 命令名 = 导出符号名，所以函数名直接就是命令名（别带 cmd_ 前缀，
 * 否则 shell 里得敲 cmd_led_on 这种怪名字） */
static int demo_ver(int argc, char **argv)
{
    RT_UNUSED(argc);
    RT_UNUSED(argv);

    rt_kprintf("W800 RT-Thread demo 1.0.0\n");
    rt_kprintf("RT-Thread %d.%d.%d, tick %d Hz\n",
               RT_VERSION_MAJOR, RT_VERSION_MINOR, RT_VERSION_PATCH,
               RT_TICK_PER_SECOND);
    rt_kprintf("LED: %s, blink %s\n", led_state_str(),
               led_blink_enabled ? "on" : "stopped");
    return 0;
}
MSH_CMD_EXPORT(demo_ver, show W800 demo version and LED state);

static int led_on(int argc, char **argv)
{
    RT_UNUSED(argc);
    RT_UNUSED(argv);

    led_set_mode(RT_FALSE, RT_TRUE);
    rt_kprintf("LED %s (blink stopped)\n", led_state_str());
    return 0;
}
MSH_CMD_EXPORT(led_on, turn on the W800 LED);

static int led_off(int argc, char **argv)
{
    RT_UNUSED(argc);
    RT_UNUSED(argv);

    led_set_mode(RT_FALSE, RT_FALSE);
    rt_kprintf("LED %s (blink stopped)\n", led_state_str());
    return 0;
}
MSH_CMD_EXPORT(led_off, turn off the W800 LED);

static int led_toggle(int argc, char **argv)
{
    RT_UNUSED(argc);
    RT_UNUSED(argv);

    led_set_mode(RT_FALSE, (GPIOB_DATA & LED_BIT) ? RT_TRUE : RT_FALSE);
    rt_kprintf("LED %s (blink stopped)\n", led_state_str());
    return 0;
}
MSH_CMD_EXPORT(led_toggle, toggle the W800 LED);

int main(void)
{
    /*
     * board.c 只给 CORET 设了时钟源（0x4），ENABLE/TICKINT 留到这里打开：
     * 必须等调度器起来、main 线程已在跑，tick 才不会在 startup 阶段打断
     * 尚未完成的初始化。
     */
    CORET_CSR = 0x7u;

    rt_kprintf("\n=== W800 RT-Thread demo ===\n");
    rt_kprintf("LED: PB8 (500ms blink), console: UART0 115200 8N1\n");
    rt_kprintf("type 'help' for msh commands\n");

    return 0;
}
