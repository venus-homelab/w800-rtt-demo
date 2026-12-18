/*
 * sys_arch_rtt.c —— lwip sys_arch 的 RT-Thread 实现（路线A，2026-12-11）
 *
 * 背景：liblwip.a 的 sys_arch.c.obj 是 FreeRTOS 版（8 个 xQueue、xSemaphore 符号），
 * 已从 liblwip_rtt.a 剔除（ar d）；本文件提供同名接口，映射 RT-Thread。
 * 接口语义逐条对照官方 port/sys_arch.c（2026-12-11 精读）：
 *   - sys_arch_sem_wait/fetch: timeout=0 → 永久；超时 → SYS_ARCH_TIMEOUT；
 *     成功返回等待 ms（官方直接 return 0，lwip 内部计时用 sys_now，跟随）
 *   - sys_sem_new: binary + count==1 时初始 give —— RTT 用计数信号量直接给初值
 *   - sys_mbox_post: 官方阻塞版 —— RTT rt_mq_send 非阻塞，循环+mdelay 兜底
 *   - sys_arch_protect: 官方用全局信号量锁（非关中断），同款
 *   - netconn per-thread sem（LWIP_NETCONN_SEM_PER_THREAD=1，lwipopts.h:148）:
 *     官方靠 FreeRTOS pvTaskSemGet/vTaskSemSet 槽；RTT 无 per-task 槽，
 *     自建 8 项 {tid,sem} 线性表，rt_enter_critical 保护
 * 优先级映射与 wm_osal_rtt.c 同宏：rt = 31 - 2*wm。
 */
#include "arch/sys_arch.h"      /* 必须第一：guard 屏蔽官方 FreeRTOS 版 arch 头 */
#include "lwip/opt.h"
#include "lwip/sys.h"
#include "lwip/debug.h"
#include "arch/sys_arch.h"
#include <rtthread.h>
#include <string.h>

/* 2026-12-11: mq 断言排查打点（定位后删） */
#define SMK_DEBUG 1
#if SMK_DEBUG
#include <rthw.h>
/* v247：默认静音（dbg boot=bit4 或 dbg sys=bit1 开启） */
extern volatile unsigned int g_dbg_mask;
#define SMK_LOG(fmt, ...)   do { if (g_dbg_mask & 0x10u) rt_kprintf("[sys] " fmt "\n", ##__VA_ARGS__); } while (0)
#else
#define SMK_LOG(fmt, ...)
#endif

/* ---------- per-thread sem 表（netconn API 用） ---------- */
#define NCONN_SEM_SLOTS 8
static struct { rt_thread_t tid; sys_sem_t sem; } g_nconn_sem[NCONN_SEM_SLOTS];

/* ---------- protect 锁（官方同款：信号量，非关中断） ---------- */
static sys_sem_t g_protect_lock = SYS_SEM_NULL;

/* ---------- 时间 ---------- */
u32_t sys_now(void)
{
    return (u32_t)rt_tick_get_millisecond();
}

u32_t sys_jiffies(void)
{
    return (u32_t)rt_tick_get();
}

/* ---------- init ---------- */
void sys_init(void)
{
    rt_memset(g_nconn_sem, 0, sizeof(g_nconn_sem));
    g_protect_lock = (sys_sem_t)rt_sem_create("lwprot", 1, RT_IPC_FLAG_PRIO);
}

void sys_deinit(void)
{
    if (g_protect_lock != SYS_SEM_NULL) {
        rt_sem_delete((rt_sem_t)g_protect_lock);
        g_protect_lock = SYS_SEM_NULL;
    }
}

/* ---------- 信号量 ---------- */
err_t sys_sem_new(sys_sem_t *sem, u8_t count)
{
    rt_sem_t s;
    if (sem == RT_NULL) return ERR_MEM;
    s = rt_sem_create("lwsem", count, RT_IPC_FLAG_PRIO);
    *sem = (sys_sem_t)s;
    return (s != RT_NULL) ? ERR_OK : ERR_MEM;
}

void sys_sem_free(sys_sem_t *sem)
{
    if (sem && *sem) {
        /* v121：谁在删 sem（dbg bit3）——API_CALL sem 被删案 */
        {
            extern volatile unsigned int g_dbg_mask;
            if (g_dbg_mask & 0x8)
                rt_kprintf("[semfree] sem=%p caller=%p\n",
                           (void *)*sem, __builtin_return_address(0));
        }
        rt_sem_delete((rt_sem_t)*sem);
        *sem = SYS_SEM_NULL;
    }
}

void sys_sem_signal(sys_sem_t *sem)
{
    if (sem && *sem)
        rt_sem_release((rt_sem_t)*sem);
}

u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout)
{
    rt_err_t ret;
    rt_int32_t to;

    if ((sem == RT_NULL) || (*sem == SYS_SEM_NULL)) return 0;
    to = (timeout == 0) ? RT_WAITING_FOREVER : (rt_int32_t)timeout; /* 1ms=1tick */

    /* v127：入口观测改 bt_* 裸通道（rt_kprintf 在 console 缓冲满时不可靠） */
    {
        extern volatile unsigned int g_dbg_mask;
        extern void bt_str(const char *s);
        extern void bt_hex(unsigned int v);
        if (g_dbg_mask & 0x4) {
            bt_str("[sw] in sem=");
            bt_hex((unsigned int)(uintptr_t)(sem ? *sem : RT_NULL));
            bt_str(" to=");
            bt_hex((unsigned int)to);
            bt_str("\r\n");
        }
    }
    ret = rt_sem_take((rt_sem_t)*sem, to);
    {
        extern volatile unsigned int g_dbg_mask;
        extern void bt_str(const char *s);
        extern void bt_hex(unsigned int v);
        if (g_dbg_mask & 0x4) {
            bt_str("[sw] out ret=");
            bt_hex((unsigned int)ret);
            bt_str("\r\n");
        }
    }
    return (ret == RT_EOK) ? 0 : SYS_ARCH_TIMEOUT;
}

int sys_sem_valid(sys_sem_t *sem)
{
    return ((sem != RT_NULL) && (*sem != SYS_SEM_NULL)) ? 1 : 0;
}

void sys_sem_set_invalid(sys_sem_t *sem)
{
    if (sem != RT_NULL) *sem = SYS_SEM_NULL;
}

#define SMK_MBOX_Q_OK(q) \
    ((q) != RT_NULL && ((struct rt_object *)(q))->type == 6 /* RT_Object_Class_MessageQueue */)

/* ---------- 邮箱 ---------- */
static int smk_mbox_new_cnt = 0;
/* v184：mbox 非法消息计数（dbg status 可查） */
volatile unsigned int g_bad_mbox_msg = 0;
volatile unsigned int g_bad_mbox_drop = 0;

/* v248：退役 netif 登记——delif 后 mbox 里残留的旧 INPKT（netif 已 free、
 * pbuf 引用悬空）被 tcpip 处理 = L753 pbuf double-free / L426 野 netif。
 * wrap wm_netif_delif_lwip 记录退役指针，fetch 端丢弃指向它的 INPKT。 */
volatile void *g_netif_retired = 0;
volatile unsigned int g_retire_drop = 0;
int __real_wm_netif_delif_lwip(void *netif);
int __wrap_wm_netif_delif_lwip(void *netif)
{
    struct netif *nif = (struct netif *)(*(void **)netif);  /* wm_netif_t{type,netif} */
    int r = __real_wm_netif_delif_lwip(netif);
    g_netif_retired = (void *)nif;
    { extern void ng_delif_observe(void *netif); ng_delif_observe(netif); }  /* v298：ng 观测接线 */
    return r;
}

err_t sys_mbox_new(sys_mbox_t *mbox, int size)
{
    rt_mq_t q;
    if (mbox == RT_NULL) return ERR_MEM;
    /* v104：tcpip_init 被调了两次（v103 caller 实锤 0x08076020 两遍）——
     * 第二次 mbox_new 覆盖同一 mbox 槽，第一个队列从此无人消费（netifapi
     * 投进死信箱）。第二次以后直接复用既有队列（幂等）。 */
    if (*mbox != SYS_MBOX_NULL && SMK_MBOX_Q_OK(*mbox)) {
        SMK_LOG("mbox_new dup guard: reuse mbox=%p q=%p (cnt=%d)", (void *)mbox, *mbox, smk_mbox_new_cnt);
        smk_mbox_new_cnt++;
        return ERR_OK;
    }
    q = rt_mq_create("lwmq", sizeof(void *), (rt_uint16_t)size, RT_IPC_FLAG_PRIO);
    SMK_LOG("mbox_new mbox=%p q=%p size=%d caller=%p", (void *)mbox, (void *)q, size,
            __builtin_return_address(0));   /* v103：揪第二个创建者 */
    *mbox = (sys_mbox_t)q;
    return (q != RT_NULL) ? ERR_OK : ERR_MEM;
}

/* v91：mbox 墓地延迟删除（实锤：liblwip_rtt.a 直接调 rt_mq_send_wait，绕过
 * 本 shim 的门控；sys_mbox_free 立即 rt_mq_delete 后，lwip 迟到的 post 踩
 * 已释放队列 → RT_ASSERT(type != MessageQueue)（v88 断言钩子实锤
 * _rt_mq_send_wait L3448）→ 发送线程被杀 → nm 事件消息丢失 →
 * nm 卡 CONNECTING 永不推进（IP 层不通的根因链）。
 * 同 sem 墓地模式：逻辑立即置空，物理删除延后 ~1s 由 idle 钩子执行，
 * 让窗口内的迟到 post 落在仍存活的队列对象上（消息丢失但不断链）。 */
#define SMK_MBOX_GY_N 8
static rt_mq_t smk_mbox_gy_q[SMK_MBOX_GY_N];
static rt_tick_t smk_mbox_gy_t[SMK_MBOX_GY_N];
static int smk_mbox_gy_n = 0;
void smk_mbox_gy_reap(void)
{
    rt_tick_t now = rt_tick_get();
    int k = 0;
    while (k < smk_mbox_gy_n) {
        if (now - smk_mbox_gy_t[k] > 1000u) {
            /* v239：对齐 sem 墓地（v95/v96）——类型校验+下毒后删。
             * 裸 rt_mq_delete 对已复用垃圾块 = RT_ASSERT 钩子放行后
             * 继续摘假 pend 链 → 任意写（乱写手头号嫌疑）。 */
            rt_mq_t dead = smk_mbox_gy_q[k];
            if (((struct rt_object *)dead)->type != 6u /* MessageQueue */) {
                /* 块已被复用/不是 mq：只出墓地，绝不删 */
                smk_mbox_gy_q[k] = smk_mbox_gy_q[smk_mbox_gy_n - 1];
                smk_mbox_gy_t[k] = smk_mbox_gy_t[smk_mbox_gy_n - 1];
                smk_mbox_gy_n--;
                continue;
            }
            rt_mq_delete(dead);
            /* v245：撤下毒——同 sem 墓地竞态（删后写=踩复用块）。
             * 迟到 post 由 SMK_MBOX_Q_OK 门控拦。 */
            smk_mbox_gy_q[k] = smk_mbox_gy_q[smk_mbox_gy_n - 1];
            smk_mbox_gy_t[k] = smk_mbox_gy_t[smk_mbox_gy_n - 1];
            smk_mbox_gy_n--;
        } else k++;
    }
}

void sys_mbox_free(sys_mbox_t *mbox)
{
    if (mbox && *mbox) {
        rt_mq_t q = (rt_mq_t)*mbox;
        *mbox = SYS_MBOX_NULL;               /* 逻辑立即释放（语义不变） */
        if (smk_mbox_gy_n < SMK_MBOX_GY_N) {  /* 物理延后 ~1s（v91 墓地） */
            smk_mbox_gy_q[smk_mbox_gy_n] = q;
            smk_mbox_gy_t[smk_mbox_gy_n] = rt_tick_get();
            smk_mbox_gy_n++;
        } else {
            rt_mq_delete(q);                 /* 墓地满：退化为立即删 */
        }
    }
}

/* v89：mbox 句柄门控（同 wm_osal_rtt.c 的 WM_Q_TYPE_OK）——lwip 的
 * netconn/tcpip 投递若拿到已释放复用的队列句柄，rt_mq_send/recv 的
 * RT_ASSERT(type != MessageQueue) 会把线程摁死（v88 断言钩子实锤的
 * _rt_mq_send_wait L3448 很可能就是这条 lwip 通道）。 */
void sys_mbox_post(sys_mbox_t *mbox, void *msg)
{
    if (mbox && *mbox && SMK_MBOX_Q_OK(*mbox)) {
        /* 官方阻塞语义：RTT mq_send 非阻塞，满则让出后重试。
         * v126：post 观测（dbg bit1）——每条 post 打 type/msg，
         * 验证 API_CALL 消息是否真的进了 tcpip mbox。 */
        {
            extern volatile unsigned int g_dbg_mask;
            extern void bt_str(const char *s);
            extern void bt_hex(unsigned int v);
            if (g_dbg_mask & 0x2) {
                bt_str("[pw] post msg=");
                bt_hex((unsigned int)(uintptr_t)msg);
                bt_str("\r\n");
            }
        }
        while (rt_mq_send((rt_mq_t)*mbox, &msg, sizeof(void *)) != RT_EOK)
            rt_thread_mdelay(1);
        return;
    }
    {
        extern volatile unsigned int g_dbg_mask;
        if (g_dbg_mask & 0x2)
            rt_kprintf("[sys] post DROPPED mbox=%p val=%p\n",
                       (void *)mbox, mbox ? (void *)*mbox : RT_NULL);
    }
}

err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg)
{
    if (mbox && *mbox && SMK_MBOX_Q_OK(*mbox)) {
        return (rt_mq_send((rt_mq_t)*mbox, &msg, sizeof(void *)) == RT_EOK)
               ? ERR_OK : ERR_MEM;
    }
    SMK_LOG("trypost BAD mbox=%p", (void *)mbox);
    return ERR_MEM;
}

/* tcpip.c.obj 引用（官方 FreeRTOS 特化路径）；ISR 语境非阻塞投递 */
err_t sys_mbox_trypost_fromisr(sys_mbox_t *mbox, void *msg)
{
    SMK_LOG("fromisr mbox=%p q=%p isr=%d", (void *)mbox, mbox ? *mbox : 0, rt_interrupt_get_nest());
    if (mbox && *mbox && SMK_MBOX_Q_OK(*mbox))
        return (rt_mq_send((rt_mq_t)*mbox, &msg, sizeof(void *)) == RT_EOK)
               ? ERR_OK : ERR_MEM;
    return ERR_MEM;
}

u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout)
{
    rt_ssize_t ret;    /* v101：rt_mq_recv 成功返字节数(4)不是 RT_EOK(0)——
                        * 当年 queue_receive 踩过同一坑（[qrecv] e=4 实锤） */
    rt_int32_t to;
    void *dummy;

    /* v304：缓存 tcpip mbox 句柄供哨兵扫（fetch 唯一调用者=tcpip 线程）。
     * v307：句柄变化时打一次偏移体检（msg_pool/msg_size/max_msgs 的偏移
     * 是推断值，哨兵零命中必须先验证它们——盲扫比不扫更危险）。 */
    if (mbox && *mbox) {
        extern volatile void *g_mbox_cache;
        void *mq = (void *)*mbox;
        static void *last_mq = RT_NULL;
        /* v311：周期体检打印摘除（dbg boot 一开=BOOTLOG 洪水=连接风暴期
         * 拖慢路径，用户实测"开 dbg boot 稳定性更差"）。按需改走 mboxinfo
         * 命令（main.c），这里只静默更新 last_mq。 */
        (void)last_mq;
        g_mbox_cache = mq;
    }
    if ((mbox == RT_NULL) || (*mbox == SYS_MBOX_NULL) || !SMK_MBOX_Q_OK(*mbox)) {
        /* v120：门控失败观测（v119 遗留疑案：fetch 明细 0 = 可能全走这里空转）*/
        extern volatile unsigned int g_dbg_mask;
        if (g_dbg_mask & 0x2)
            rt_kprintf("[sys] fetch GATE-FAIL mbox=%p val=%p\n",
                       (void *)mbox, mbox ? (void *)*mbox : RT_NULL);
        return 0;
    }
    if (msg == RT_NULL) msg = &dummy;
    /* v106：fetch/post 打印已定位完毕，关闭——死循环刷屏会吃光串口带宽
     * （实测 27 条/s × 50B = 115200 全带宽），ota/命令通道全灭。 */
    to = (timeout == 0) ? RT_WAITING_FOREVER : (rt_int32_t)timeout;

    ret = rt_mq_recv((rt_mq_t)*mbox, msg, sizeof(void *), to);
    if (ret < 0) {          /* v101：<0 = 超时/错误；>=0 = 收到字节数 = 成功 */
        *msg = RT_NULL;
        return SYS_ARCH_TIMEOUT;
    }
    /* v107：消费方验证——成功取到消息时打计数+最新 msg（限频 1/16 次），
     * 判 tcpip 线程是否真的在消费 netifapi 消息（lwip_netif_init 未执行
     * 的下一环排查）。 */
    /* v184：tcpip mbox 非法消息拦截（AP 连线 L253 断言实锤：tcpip_thread
     * 收到 type 越界消息 → LWIP_ASSERT → 崩）。合法区间 1..7
     * (API/API_CALL/INPKT/TIMEOUT/UNTIMEOUT/CALLBACK/CALLBACK_STATIC)。
     * 非法: dump 4 字(type 值本身就是罪证) + 丢弃本条,让 tcpip 线程
     * 空转下一轮而非撞断言。type 若恒为 8(EXIT 未编译)/随机值,
     * 分别指向"deinit 竞态"和"msg 结构体被踩"。 */
    {
        /* v200（2026-12-17）：拦截器正解——【合法区间是 0..6，不是 1..7】。
         * v199 wrap sys_mbox_post 抓到投放者= tcpip_send_msg_wait_sem+0x60
         * （lwIP 核心标准 API 投递），对照 lwIP 枚举：
         *   TCPIP_MSG_API=0, API_CALL=1, INPKT=2, TIMEOUT=3,
         *   UNTIMEOUT=4, CALLBACK=5, CALLBACK_STATIC=6
         * type=0 就是最普通的 netconn API 消息，union{function,msg} 布局
         * 与 m1=do_xxx/m2=api_msg 指针完全吻合——那条消息从来就健康。
         * 三态死因重写：v194 丢弃合法消息→netconn 死等雪崩；v195 放行
         * 本身正确（当时崩是 mqtt 线程 4K 栈溢出踩 memp）；v196 把 0 改写
         * 成 1(API_CALL)→tcpip 线程按 {fn,arg,sem} 解 {fn,msg}→野 sem→X。
         * 现行策略：0..6 全放行（lwIP 自己处理），>6 真·越界丢弃防崩。 */
        unsigned int *mw = (unsigned int *)*msg;
        unsigned int ty = mw ? mw[0] : 0xFFFFFFFFu;
        g_bad_mbox_msg++;
        /* v248：退役 netif 的残留 INPKT → 丢弃（消息丢一个不崩；
         * 放行则 tcpip 用野 netif + double-free pbuf = L426/L753） */
        if (mw && ty == 2u && mw[2] == (unsigned int)(unsigned long)g_netif_retired &&
            g_netif_retired != 0) {
            g_retire_drop++;
            *msg = RT_NULL;
            return SYS_ARCH_TIMEOUT;
        }
        if (mw && ty > 6u) {
            extern void bt_str(const char *s);
            extern void bt_hex(unsigned int v);
            extern void bt_putc(char c);
            g_bad_mbox_drop++;
            if ((g_bad_mbox_drop & 0x7u) == 1u) {
                /* v249：drop 现场定性——msg 指针本身 + 块内 8 字 dump。
                 * 指针非 0x2003xxxx/非 memp 区 = 队列里的指针值被改；
                 * 指针合法但内容是帧头/日志串 = 消息块被写花。 */
                int q;
                bt_str("[mb!] drop msg=");
                bt_hex((unsigned int)(unsigned long)*msg);
                bt_str(" type="); bt_hex(ty);
                bt_str(" m1="); bt_hex(mw[1]);
                bt_str(" n="); bt_hex(g_bad_mbox_drop);
                bt_str("\r\n  blk:");
                for (q = -4; q < 12; q++) {
                    bt_hex(mw[q]);
                    bt_str(" ");
                }
                /* v312：ASCII 渲染——mbox 块里的文本即"犯罪现场指纹"
                 * （v311 现场实锤：日志/断言格式串片段 "function type..."+
                 * 空格/换行模式 = 相邻 malloc'd 文本缓冲越界淹过来）。 */
                bt_str("\r\n  asc:");
                {
                    unsigned char *cp = (unsigned char *)(mw - 4);
                    int ci;
                    for (ci = 0; ci < 64; ci++) {
                        unsigned char ch = cp[ci];
                        bt_putc((ch >= 0x20 && ch < 0x7F) ? (char)ch : '.');
                    }
                }
                bt_str("\r\n");
            }
            *msg = RT_NULL;
            return SYS_ARCH_TIMEOUT;
        }
    }
    {
        /* v108v2：按 tcpip_msg 真实布局解消息（tcpip.c：type 在首字段，
         * msg 联合体紧随）。type: 0=API 1=API_CALL 2=INPKT 3=TIMEOUT...
         * type=2 时 m2=netif m3=input_fn —— v233 放宽到 1/8 频率。 */
        extern volatile unsigned int g_dbg_mask;
        static unsigned int fc = 0;
        unsigned int *m = (unsigned int *)*msg;
        unsigned int type = m ? m[0] : 0xFFFFFFFFu;
        if ((g_dbg_mask & 0x2) && ((++fc <= 10) || ((fc & 0x7) == 1)))
            rt_kprintf("[sys] fetch #%u type=%u msg=%p m1=%p m2=%p m3=%p caller=%p\n",
                       fc, type, (void *)*msg,
                       (m && type <= 6) ? (void *)m[1] : RT_NULL,
                       (m && type <= 6) ? (void *)m[2] : RT_NULL,
                       (m && type <= 6) ? (void *)m[3] : RT_NULL,
                       __builtin_return_address(0));
    }
    return 0;
}

int sys_mbox_valid(sys_mbox_t *mbox)
{
    return ((mbox != RT_NULL) && (*mbox != SYS_MBOX_NULL)) ? 1 : 0;
}

void sys_mbox_set_invalid(sys_mbox_t *mbox)
{
    if (mbox != RT_NULL) *mbox = SYS_MBOX_NULL;
}

/* ---------- 线程 ---------- */
sys_thread_t sys_thread_new(const char *name, lwip_thread_fn thread, void *arg,
                            int stacksize, int prio)
{
    /* 直接复用垫片 task_create（含优先级映射 rt=31-2*wm） */
    extern int wm_os_internal_task_create(void *task, const char *name,
                                          void (*entry)(void *), void *param,
                                          unsigned int stk, unsigned int prio,
                                          unsigned int flag);
    void *task = RT_NULL;
    if (wm_os_internal_task_create(&task, name, (void (*)(void *))thread,
                                   arg, (unsigned int)stacksize,
                                   (unsigned int)prio, 0u) != 0)
        return RT_NULL;
    return (sys_thread_t)task;
}
/* ---------- 临界区 ----------
 * v128（重大）：官方 FreeRTOS 版是【全局信号量锁】——但那是配合 FreeRTOS
 * 的任务删除/优先级语义。在本移植里它构成死锁：
 *   nm: protect(拿锁) → tcpip_api_call → post → sem_wait（挂起，锁未放）
 *   tcpip: do_netif_add → protect(等同一把锁) → 永等
 *   → nm 永等 API_CALL 完成 → IP 层不通（v127 实锤：nm 挂在
 *     rt_sem_take(槽sem)、tcpip 挂在 rt_sem_take(protect 锁)）。
 * RTT 的 sys_arch_protect 语义 = 关中断临界区（最短路径、无死锁）：
 * lwip 用它保护的都是极短的数据结构操作，关中断完全安全且更高效。 */
sys_prot_t sys_arch_protect(void)
{
    return (sys_prot_t)rt_hw_interrupt_disable();
}

void sys_arch_unprotect(sys_prot_t pval)
{
    rt_hw_interrupt_enable((rt_base_t)pval);
}

/* ---------- FreeRTOS 裸调用替身 ----------
 * tcpip.c:130（官方调试残留）在 ISR 语境查 mbox 积压仅用于打印。
 * RTT 无公开的消息计数 API，stub 返回 0（永不打印），语义无害。
 * 若日后真需要计数：在 rt_mq 控制块上自读 entry 数（P1）。 */
unsigned int uxQueueMessagesWaitingFromISR(void *queue)
{
    (void)queue;
    return 0;
}

/* ---------- netconn per-thread sem（LWIP_NETCONN_SEM_PER_THREAD=1） ---------- */
sys_sem_t *sys_lwip_netconn_thread_sem_get(void)
{
    rt_thread_t self = rt_thread_self();
    int i, slot = -1;
    rt_base_t level = rt_hw_interrupt_disable();

    for (i = 0; i < NCONN_SEM_SLOTS; i++) {
        if (g_nconn_sem[i].tid == self) { slot = i; break; }
        if (g_nconn_sem[i].tid == RT_NULL && slot < 0) slot = i;
    }
    if (slot < 0) { rt_hw_interrupt_enable(level); return RT_NULL; }

    if (g_nconn_sem[slot].tid != self) {
        /* v121：换线程占槽——先清掉旧 sem（若有），防复用死对象 */
        if (g_nconn_sem[slot].sem != SYS_SEM_NULL) {
            rt_sem_delete((rt_sem_t)g_nconn_sem[slot].sem);
            g_nconn_sem[slot].sem = SYS_SEM_NULL;
        }
        rt_sem_t s = rt_sem_create("lwcs", 0, RT_IPC_FLAG_PRIO);
        if (s == RT_NULL) { rt_hw_interrupt_enable(level); return RT_NULL; }
        g_nconn_sem[slot].tid = self;
        g_nconn_sem[slot].sem = (sys_sem_t)s;
    } else {
        /* v121：同线程复用槽——校验 sem 活性，死了重建（死对象是
         * "nm 永等 API_CALL"的直接原因：signal 打在死对象上被类型门控吞） */
        unsigned char ty = 0;
        if (g_nconn_sem[slot].sem != SYS_SEM_NULL)
            ty = ((struct rt_object *)g_nconn_sem[slot].sem)->type & 0x7Fu;
        if (ty != 2 /* Semaphore */) {
            rt_sem_t s = rt_sem_create("lwcs", 0, RT_IPC_FLAG_PRIO);
            if (s == RT_NULL) { rt_hw_interrupt_enable(level); return RT_NULL; }
            rt_kprintf("[semgy] slot sem dead (type=%02x) -> rebuilt %p\n", ty, (void *)s);
            g_nconn_sem[slot].sem = (sys_sem_t)s;
        }
    }
    rt_hw_interrupt_enable(level);
    return &g_nconn_sem[slot].sem;
}

void sys_lwip_netconn_thread_sem_del(void *tcb)
{
    rt_thread_t t = (rt_thread_t)tcb;
    int i;
    rt_base_t level = rt_hw_interrupt_disable();

    /* 2026-12-14 resume-wifi（重大 bug 修复）：
     * lwip 的 netconn_thread_cleanup() 会以 NULL 调用本函数
     * （lwipopts.h: LWIP_NETCONN_THREAD_SEM_FREE() = sys_lwip_netconn_thread_sem_del(NULL)）。
     * 旧实现把 NULL 当线程 ID 去比对槽位：空闲槽 tid 恰为 NULL → 命中并
     * delete 那个槽的 sem。若该 sem 已被别的线程登记或已删 →
     * rt_sem_delete 在半坏对象上做 rt_list_remove → 把 pending 值（如
     * remaining_tick=0x30）写进 rt_thread_priority_table[0].next
     * → 调度表损坏 → 野线程 → EPC=0 X 风暴（v1~v40 四十轮未解的总根因）。
     * 语义：tcb==NULL 表示"当前线程"（lwip 的约定），不是"通配所有槽"。 */
    if (t == RT_NULL)
        t = rt_thread_self();
    if (t == RT_NULL) {
        rt_hw_interrupt_enable(level);
        return;
    }

    for (i = 0; i < NCONN_SEM_SLOTS; i++) {
        if (g_nconn_sem[i].tid == t) {
            if (g_nconn_sem[i].sem != SYS_SEM_NULL)
                rt_sem_delete((rt_sem_t)g_nconn_sem[i].sem);
            g_nconn_sem[i].tid = RT_NULL;
            g_nconn_sem[i].sem = SYS_SEM_NULL;
        }
    }
    rt_hw_interrupt_enable(level);
}
