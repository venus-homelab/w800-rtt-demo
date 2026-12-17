/* mbox_post_hook.c —— v199（2026-12-17）：--wrap sys_mbox_post/trypost 抓
 * type=0 tcpip_msg 的【投放者 caller】。
 *
 * 背景实锤（v194-v198）：
 *   每次 socket 操作，tcpip mbox 里必现一条 type=0 消息
 *   （m1=netconn do_xxx flash 函数指针、m2=RAM api_msg 指针）。
 *   丢弃→API 死等雪崩；放行→lwIP L253 断言；修 type 放行→X 风暴。
 *   ⇒ 投放者本身就是堆破坏者。本钩子不改消息、不改路径，只观测：
 *     - 线程语境：type=0 才打印 caller（限频 1/8，防 v107 式刷屏）
 *     - ISR 语境：只计数不打印（G-46/G-60：ISR 里 bt_* 会钉死 tick 链）
 *   转调 __real_ 原函数，执行路径/次数/副作用零改变。
 */
#include "arch/sys_arch.h"      /* 必须第一：guard 屏蔽官方 FreeRTOS 版 arch 头 */
#include "lwip/opt.h"
#include "lwip/sys.h"
#include "arch/sys_arch.h"

extern void bt_str(const char *s);
extern void bt_hex(unsigned int v);
extern int rt_interrupt_get_nest(void);

volatile unsigned int g_post0_cnt = 0;      /* type=0 投放计数 */
volatile unsigned int g_post_isr_cnt = 0;   /* ISR 语境投放计数 */

static void ph_report(void *caller, unsigned int *mw)
{
    unsigned int n = ++g_post0_cnt;
    if ((n & 0x7u) != 1u)
        return;
    bt_str("[ph] post0 caller=");
    bt_hex((unsigned int)(unsigned long)caller);
    bt_str(" m1=");
    bt_hex(mw[1]);
    bt_str(" m2=");
    bt_hex(mw[2]);
    bt_str(" n=");
    bt_hex(n);
    bt_str("\r\n");
}

void __real_sys_mbox_post(void *mbox, void *msg);
void __wrap_sys_mbox_post(void *mbox, void *msg)
{
    unsigned int *mw = (unsigned int *)msg;
    if (mw && mw[0] == 0u && rt_interrupt_get_nest() == 0) {
        ph_report(__builtin_return_address(0), mw);
    } else if (mw && mw[0] == 0u) {
        g_post0_cnt++;
        g_post_isr_cnt++;
    }
    __real_sys_mbox_post(mbox, msg);
}

err_t __real_sys_mbox_trypost(void *mbox, void *msg);
err_t __wrap_sys_mbox_trypost(void *mbox, void *msg)
{
    unsigned int *mw = (unsigned int *)msg;
    if (mw && mw[0] == 0u && rt_interrupt_get_nest() == 0) {
        ph_report(__builtin_return_address(0), mw);
    } else if (mw && mw[0] == 0u) {
        g_post0_cnt++;
        g_post_isr_cnt++;
    }
    return __real_sys_mbox_trypost(mbox, msg);
}

/* ISR 语境专用：只计数绝不打印（G-46 铁律） */
err_t __real_sys_mbox_trypost_fromisr(void *mbox, void *msg);
err_t __wrap_sys_mbox_trypost_fromisr(void *mbox, void *msg)
{
    unsigned int *mw = (unsigned int *)msg;
    if (mw && mw[0] == 0u) {
        g_post0_cnt++;
        g_post_isr_cnt++;
    }
    return __real_sys_mbox_trypost_fromisr(mbox, msg);
}
