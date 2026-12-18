/* netif_guard.c —— v231（2026-12-17）：struct netif 生命线守卫
 *
 * 背景：sta got ip 之后必崩
 *   [ASSERT] L426 in etharp_update_arp_entry() expr:0
 * 实锤 L426 不是 ARP 表断言，而是
 *   LWIP_ASSERT("netif->hwaddr_len == ETH_HWADDR_LEN", ...)
 * （etharp.c:426，字节比较 (nif+0x34) != 6）——
 * ⇒ tcpip 线程手里的 netif* 已坏/已野（hwaddr_len 被改掉）。
 *
 * 候选链（本守卫逐条取证）：
 *   A) delif 竞态：WM_EVENT_WIFI_STA_DISCONNECTED → wm_netif_delif_lwip
 *      → netifapi_netif_remove 走 tcpip mbox【异步】，而 netif 本体
 *      wm_os_internal_free 紧随其后释放；迟到还排在 mbox 里的 INPKT 消息
 *      （etharp_input 用它）在 tcpip 线程醒来时拿到已释放指针 → 中招。
 *      INPKT 消息不收 hwaddr_len 校验，只有 etharp_update_arp_entry 断言兜底。
 *   B) wm_heap 踩踏：struct netif 与 lwIP memp/pbuf 共建 wm_heap
 *      （lwipopts: MEM_LIBC_MALLOC/MEMP_MEM_MALLOC + mem_clib_malloc=
 *      wm_os_internal_malloc）。任何人写坏 wm_heap 块都会殃及 netif。
 *   C) tcpip 线程栈溢出踩相邻 wm_heap（v185 已 4096→24576）。
 *
 * 观测设计（零路径改变，全走 --wrap）：
 *   netif_add          —— 完整 trace 包装（ELF 里唯一 sink），登记 netif
 *                         （盖章 magic）并打 nif/ip/mac/hwaddr_len
 *   wm_netif_delif_lwip —— delif 前后快照 + 注销（打印 netif ptr 生命周期）
 *   etharp_input       —— tcpip 线程每包入口：校验 magic+hwaddr_len
 *   ethernet_input     —— 同上（非 ARP 帧也走这，覆盖 IP 输入路径）
 *   etharp_query/etharp_output —— ARP 出口路径同验
 * 校验失败 = 立即打印 [ng] block + bt_mark('X') 现场 dump（线程语境）。
 * ISR 语境只计数不打印（G-46/G-60 铁律：ISR 里 bt_* 钉死 tick 链）。
 */
#include "arch/sys_arch.h"      /* 必须第一：guard 屏蔽官方 FreeRTOS 版 arch 头 */
#include "lwip/opt.h"
#include "lwip/sys.h"
#include "lwip/netif.h"
#include "lwip/etharp.h"
#include "lwip/ip.h"
#include "netif/ethernet.h"
#include <rtdef.h>          /* v304：rt_uintptr_t */

extern void bt_str(const char *s);
extern void bt_hex(unsigned int v);
extern void bt_mark(char c);
extern int  rt_interrupt_get_nest(void);
static void ng_msg_ring_dump(void);   /* v234 前向声明（ng_bad 先用） */

#ifndef RT_NULL
#define RT_NULL ((void *)0)
#endif

#define NG_MAGIC      0xA5A5C3C3u
#define NG_MAX_NETIF  8

typedef struct {
    unsigned int magic;
    struct netif *nif;
    unsigned char hwaddr_len;
    unsigned char hwaddr[6];
} ng_ent_t;

static ng_ent_t ng_tab[NG_MAX_NETIF];

volatile unsigned int g_ng_check = 0;      /* 已校验次数 */
volatile unsigned int g_ng_msg_bad = 0;    /* INPKT 消息级破坏计数（v233） */
volatile unsigned int g_ng_bad   = 0;      /* 校验失败次数 */
volatile unsigned int g_ng_bad_isr = 0;    /* ISR 语境失败（只计数） */

/* 槽位查找（按指针），找不到返回 -1 */
static int ng_find(struct netif *nif)
{
    int k;
    if (!nif) return -1;
    for (k = 0; k < NG_MAX_NETIF; k++)
        if (ng_tab[k].nif == nif) return k;
    return -1;
}

static int ng_alloc(struct netif *nif)
{
    int k;
    for (k = 0; k < NG_MAX_NETIF; k++) {
        if (ng_tab[k].nif == nif) return k;
        if (ng_tab[k].nif == RT_NULL || ng_tab[k].magic != NG_MAGIC) {
            ng_tab[k].magic = NG_MAGIC;
            ng_tab[k].nif = nif;
            return k;
        }
    }
    return -1;
}

static void ng_hx4(const char *tag, unsigned int v)
{
    bt_str(tag);
    bt_hex(v);
}

/* 失败现场：线程语境才打印（ISR 里 bt_* 会钉死 tick） */
static void ng_bad(const char *where, struct netif *nif, void *caller)
{
    int idx = nif ? ng_find(nif) : -1;
    volatile unsigned int *w = (volatile unsigned int *)nif;
    unsigned int v0, v1, hl;

    if (rt_interrupt_get_nest()) { g_ng_bad_isr++; return; }

    /* v307：野 nif 防护——nif 可能是 0x6 这类野值（现场实锤），任何
     * *nif 解引都会总线异常 → X0000（v303 拦住了进 lwIP，但 ng_bad
     * 打印路径自己 Deref 野 nif+0x34 把系统搞崩 = 拦了还崩的真相）。
     * 域外只打 name/caller/bad# 三要素，不解引、不 dump。 */
    if ((unsigned int)(rt_uintptr_t)nif < 0x20000000u ||
        (unsigned int)(rt_uintptr_t)nif >= 0x20080000u) {
        g_ng_bad++;
        bt_str("\r\n[ng] BAD-WILD in ");
        bt_str(where);
        bt_str(" nif=");
        bt_hex((unsigned int)(rt_uintptr_t)nif);
        bt_str(" caller=");
        bt_hex((unsigned int)(rt_uintptr_t)caller);
        bt_str(" bad#=");
        bt_hex(g_ng_bad);
        bt_str("\r\n");
        bt_mark('W');        /* W=wild */
        return;
    }

    g_ng_bad++;
    bt_str("\r\n[ng] BAD in ");
    bt_str(where);
    bt_str(" caller=");
    bt_hex((unsigned int)(unsigned long)caller);
    bt_str(" msgbad=");
    bt_hex(g_ng_msg_bad);
    bt_str(" nif=");
    bt_hex((unsigned int)(unsigned long)nif);
    bt_str(" slot=");
    bt_hex((unsigned int)idx);
    bt_str(" bad#=");
    bt_hex(g_ng_bad);
    bt_str("\r\n");
    hl = *((volatile unsigned char *)nif + 0x34u);
    ng_hx4("  hwaddr_len=", hl);
    ng_hx4("  magic=", (idx >= 0) ? ng_tab[idx].magic : 0u);
    bt_str("\r\n");
    /* v234：tcpip 栈哨兵 + sp 余量 + msg 环对账（前 64B dump 在 nif 是
     * 野值时会读到别名区垃圾，价值有限且拖长打印窗口，删） */
    {
        unsigned int sp;
        __asm__ volatile("mov %0, sp" : "=r"(sp));
        ng_stk_check(sp);
        ng_stk_report();
    }
    bt_str("\r\n");
    ng_msg_ring_dump();
    bt_mark('X');
    (void)v0; (void)w;
}

/* ============ netif_add：唯一 sink，兼登记 ============ */
err_t __real_netif_add(struct netif *netif, const ip4_addr_t *ipaddr,
                       const ip4_addr_t *netmask, const ip4_addr_t *gw,
                       void *state, netif_init_fn init, netif_input_fn input);
err_t __wrap_netif_add(struct netif *netif, const ip4_addr_t *ipaddr,
                       const ip4_addr_t *netmask, const ip4_addr_t *gw,
                       void *state, netif_init_fn init, netif_input_fn input)
{
    err_t r = __real_netif_add(netif, ipaddr, netmask, gw, state, init, input);
    int slot;
    volatile unsigned char *b = (volatile unsigned char *)netif;

    if (rt_interrupt_get_nest() == 0) {
        bt_str("[ng] add nif=");
        bt_hex((unsigned int)(unsigned long)netif);
        bt_str(" hwlen=");
        bt_hex(b[0x34u]);
        bt_str(" mac=");
        bt_hex(((unsigned)b[0x2e] << 8) | b[0x2f]);
        bt_hex(((unsigned)b[0x30] << 24) | ((unsigned)b[0x31] << 16) |
               ((unsigned)b[0x32] << 8) | (unsigned)b[0x33]);
        bt_str(" r=");
        bt_hex((unsigned int)r);
        bt_str("\r\n");
    }
    if (netif) {
        slot = ng_alloc(netif);
        ng_tab[slot].hwaddr_len = b[0x34u];
        { int q; for (q = 0; q < 6; q++) ng_tab[slot].hwaddr[q] = b[0x2eu + q]; }
    }
    return r;
}

/* ============ wm_netif_delif_lwip：生命周期另一半 ============ */
/* v298：原 __wrap_wm_netif_delif_lwip 与 sys_arch_rtt.c 同名 wrap 双重
 * 定义（v248 退役登记版已在链、行为不变）。改为被该 wrap 调用的观测函数。 */
void ng_delif_observe(void *netif)
{
    /* wm_netif_t* 的 netif 成员在第一字段（各实现相同布局，实锤：
     * wm_netif_lwip.c wm_netif_set_input_lwip 直接解 netif->netif） */
    struct netif *nif = (struct netif *)(*(void **)netif);
    int idx = ng_find(nif);

    if (rt_interrupt_get_nest() == 0) {
        bt_str("[ng] del nif=");
        bt_hex((unsigned int)(unsigned long)nif);
        bt_str(" slot=");
        bt_hex((unsigned int)idx);
        bt_str("\r\n");
    }
    if (idx >= 0) { ng_tab[idx].magic = 0; ng_tab[idx].nif = RT_NULL; }
}

/* ============ v304：mbox 队列哨兵（污染窗口抓现形） ============
 * 污染链实锤（v302 现场）：RX priv 健康 → 消息进 mbox 后被越界写花
 * （[mb!] drop msg=0x10540000 + blk 0x2020200a 模式）→ fetch 到坏消息
 * （ethernet_input netif=0x6）→ L426。抓污染须在【进队列后、fetch 前】
 * 的窗口：本哨兵每秒扫 tcpip mbox 的 entry 条在队消息，INPKT 校验
 * {netif 域合法 + hwaddr_len==6（不查 ng_tab——表本身可能已被踩）}。
 * 读撕裂防护：第一遍坏 → 150ms 后重读同槽仍坏才 dump（tcpip 可能
 * 正在并发消费）。零路径改变（纯读+打印）。 */
volatile void *g_mbox_cache = 0;         /* tcpip mbox 句柄（fetch 侧缓存） */
volatile unsigned int g_mbox_hits = 0;
static unsigned int g_mbox_armed = 1;

static int mbox_msg_ok(unsigned int *mw)
{
    struct netif *nf;
    if (mw[0] > 6u) return 0;                          /* type 越界 */
    if (mw[0] != 2u) return 1;                         /* 只管 INPKT */
    nf = (struct netif *)mw[2];
    if ((unsigned int)(rt_uintptr_t)nf < 0x20000000u) return 0;
    if (*((volatile unsigned char *)nf + 0x34u) != 6u) return 0;
    return 1;
}

void mbox_sentinel_scan(void)
{
    unsigned int *pool, msg_size, max_msgs, i, bad_i = 0xFFFFFFFFu;
    void *mq = (void *)g_mbox_cache;
    if (!g_mbox_armed || !mq) return;
    pool = (unsigned int *)((void **)mq)[2];
    msg_size = ((unsigned short *)mq)[6];
    max_msgs = ((unsigned short *)mq)[7];
    if (!pool || !msg_size || !max_msgs || max_msgs > 256) return;
    for (i = 0; i < max_msgs; i++) {
        unsigned int *mw = (unsigned int *)((char *)pool + i * msg_size);
        if (!mbox_msg_ok(mw)) { bad_i = i; break; }
    }
    if (bad_i == 0xFFFFFFFFu) return;
    rt_thread_mdelay(150);                              /* 二次确认（读撕裂防护） */
    {
        unsigned int *mw = (unsigned int *)((char *)pool + bad_i * msg_size);
        if (mbox_msg_ok(mw)) return;                   /* 已恢复=撕裂误报 */
    }
    g_mbox_hits++;
    bt_str("\r\n[mbox!] CORRUPT hit=");
    bt_num(g_mbox_hits);
    bt_str(" slot=");
    bt_num(bad_i);
    bt_str(" tick=");
    bt_num(rt_tick_get());
    bt_str("\r\n");
    {
        unsigned int *mw = (unsigned int *)((char *)pool + bad_i * msg_size);
        unsigned int k;
        bt_str("  blk:");
        for (k = 0; k < 4; k++) { bt_hex(mw[k]); bt_putc(' '); }
        bt_str("\r\n  nbr:");
        for (k = 8; k < 40; k += 4) {
            bt_hex(*(unsigned int *)((char *)mw + k - 16)); bt_putc(' ');
        }
        bt_str("\r\n");
    }
    g_mbox_armed = 0;                                   /* 一次封嘴 */
}

/* ============ tcpip 线程入口路径校验 ============ */
static void ng_check(const char *where, struct netif *nif, void *caller)
{
    int idx;
    volatile unsigned char *b = (volatile unsigned char *)nif;

    g_ng_check++;
    if (!nif) return;
    idx = ng_find(nif);
    if (idx < 0 || b[0x34u] != 6u) ng_bad(where, nif, caller);
}

/* ============ INPKT 消息全量净检（v233/v234）============
 * sys_arch_rtt.c fetch 路径对 type=2 逐条调本函数（不打印不刷屏）。
 * 合法 INPKT：m1=pbuf非空 m2=netif在登记表 m3=__wrap_ethernet_input。
 * 失败=消息在 mbox 里被改写（区分 A 队列改写 / B 运行时参数破坏）。
 * v234：另存 8 项环 {msg,m1,m2}，BAD 时对账 fetch 侧看到的值。 */
#define NG_MSGN 8
static volatile unsigned int ng_msg_ring[NG_MSGN][3];
static volatile unsigned int ng_msg_idx = 0;
void ng_msg_check(void *msg)
{
    /* 前向引用（本文件下方定义的 __wrap_ethernet_input，链接期同址） */
    extern err_t __wrap_ethernet_input(struct pbuf *p, struct netif *netif);
    unsigned int *mw = (unsigned int *)msg;
    unsigned int k;
    if (!mw || mw[0] != 2u) return;             /* 只管 INPKT */
    k = ng_msg_idx % NG_MSGN;
    ng_msg_ring[k][0] = (unsigned int)(unsigned long)mw;
    ng_msg_ring[k][1] = mw[1];
    ng_msg_ring[k][2] = mw[2];
    ng_msg_idx++;
    if (!mw[1] || !mw[2] || mw[3] != (unsigned int)(unsigned long)&__wrap_ethernet_input ||
        ng_find((struct netif *)mw[2]) < 0) {
        g_ng_msg_bad++;
        if ((g_ng_msg_bad & 0x3u) == 1u && rt_interrupt_get_nest() == 0) {
            bt_str("[ng] MSG-BAD m=");
            bt_hex((unsigned int)(unsigned long)mw);
            bt_str(" m1="); bt_hex(mw[1]);
            bt_str(" m2="); bt_hex(mw[2]);
            bt_str(" m3="); bt_hex(mw[3]);
            bt_str(" #="); bt_hex(g_ng_msg_bad);
            bt_str("\r\n");
        }
    }
}

/* BAD 时对账：fetch 侧最近 8 条 INPKT 的 {msg,m1,m2} */
static void ng_msg_ring_dump(void)
{
    unsigned int n = ng_msg_idx, k, i;
    if (n == 0) return;
    if (n > NG_MSGN) k = n - NG_MSGN; else k = 0;
    for (i = 0; k < n && i < NG_MSGN; k++, i++) {
        unsigned int s = k % NG_MSGN;
        bt_str("  ring"); bt_hex(i);
        bt_str(": m="); bt_hex(ng_msg_ring[s][0]);
        bt_str(" m1="); bt_hex(ng_msg_ring[s][1]);
        bt_str(" m2="); bt_hex(ng_msg_ring[s][2]);
        bt_str("\r\n");
    }
}

/* ============ tcpip 线程栈哨兵对接（实现于 sys_arch_rtt.c）============
 * 哨兵 32B 放栈底；wrap 入口 ng_stk_check(sp) 检查+采样 sp 最小余量。
 * 被冲 = tcpip 栈溢出实锤（B 路线）。 */
/* v298 补回实现：v242 撤除观测层时只留了 extern 声明，实现丢失导致
 * 链接 undefined。契约最简化——纯采样零路径改变：ng_stk_check 记 sp
 * 最小值，ng_stk_report 在 BAD 现场附带打（栈哨兵原设计”栈底 32B+
 * sp 余量“的前提是持有 tcpip TCB，现由调用方 ng_bad 自带 nif/sp 信息，
 * 这里只做 min 采样，判定留给 [ng] BAD 主线）。 */
volatile unsigned int g_ng_stk_min = 0xFFFFFFFFu;
volatile unsigned int g_ng_stk_hits = 0;
volatile unsigned int g_ng_stk_hit = 0;
int ng_stk_check(unsigned int sp)
{
    if (sp < g_ng_stk_min) g_ng_stk_min = sp;
    return 0;
}
void ng_stk_report(void)
{
    extern void bt_str(const char *s);
    extern void bt_hex(unsigned int v);
    bt_str("  stk_min="); bt_hex(g_ng_stk_min);
    bt_str(" hits="); bt_hex(g_ng_stk_hits);
    bt_str("\r\n");
}

/* v303 变更：ng_check 返回值化——1=健康放行, 0=坏丢包。
 * 背景（v302 现场铁证）：BAD 命中后原样放行 = 野 netif(0x6) 照样进
 * etharp_update → L426 → X 0000 风暴。BAD 时丢包（pbuf 泄漏远优于
 * 整机崩），这是止血不是修根因（mbox/pbuf 堆块被写花的源头另案）。 */
static int ng_check2(const char *where, struct netif *nif, void *caller)
{
    int idx;
    volatile unsigned char *b = (volatile unsigned char *)nif;

    g_ng_check++;
    if (!nif) return 0;
    idx = ng_find(nif);
    if (idx < 0 || b[0x34u] != 6u) { ng_bad(where, nif, caller); return 0; }
    return 1;
}

void __real_etharp_input(struct pbuf *p, struct netif *netif);
void __wrap_etharp_input(struct pbuf *p, struct netif *netif)
{
    if (!ng_check2("etharp_input", netif, __builtin_return_address(0))) return;
    __real_etharp_input(p, netif);
}

err_t __real_ethernet_input(struct pbuf *p, struct netif *netif);
err_t __wrap_ethernet_input(struct pbuf *p, struct netif *netif)
{
    if (!ng_check2("ethernet_input", netif, __builtin_return_address(0))) return ERR_OK;
    return __real_ethernet_input(p, netif);
}

struct etharp_entry;
err_t __real_etharp_query(struct netif *netif, const ip4_addr_t *ipaddr, u8_t q);
err_t __wrap_etharp_query(struct netif *netif, const ip4_addr_t *ipaddr, u8_t q)
{
    ng_check("etharp_query", netif, __builtin_return_address(0));
    return __real_etharp_query(netif, ipaddr, q);
}

err_t __real_etharp_output(struct netif *netif, struct pbuf *q, const ip4_addr_t *ipaddr);
err_t __wrap_etharp_output(struct netif *netif, struct pbuf *q, const ip4_addr_t *ipaddr)
{
    ng_check("etharp_output", netif, __builtin_return_address(0));
    return __real_etharp_output(netif, q, ipaddr);
}

/* ============ v310：etharp_update_arp_entry 收网（L426 断言前） ============
 * nm 实锤全局符号（T），etharp_input/timer(arp 老化)/etharp_raw 三条路径
 * 全部必经此处——L426 断言语义即 netif->hwaddr_len!=6，在它 wrap 入口
 * 用 ng_check2 判决：野 netif(如 0x6)直接丢包不进断言。同时打 caller
 * 分辨路径（输入=0x0806xxxx etharp_input / timer=0x0806xxxx etharp_timer）。 */
err_t __real_etharp_update_arp_entry(struct netif *netif, const ip4_addr_t *ipaddr,
                                     struct eth_addr *ethaddr, u8_t flags);
err_t __wrap_etharp_update_arp_entry(struct netif *netif, const ip4_addr_t *ipaddr,
                                     struct eth_addr *ethaddr, u8_t flags)
{
    if (!ng_check2("etharp_update", netif, __builtin_return_address(0)))
        return ERR_VAL;    /* 野 netif：丢包不进 lwip（原路返回即放弃本 ARP 更新） */
    return __real_etharp_update_arp_entry(netif, ipaddr, ethaddr, flags);
}

/* ============ RX 回调注册拦截（v232）============
 * wm_lwip_input 是 obj 内 static，--wrap 不生效；改拦截跨 obj 的注册函数
 * wm_wifi_drv_set_sta_rx_data_callback(cb, priv)：注册时换成我们的蹦床
 * ng_rx_trampoline，此后驱动每次 RX 都先过蹦床 → priv 在 RX 时刻的取证。
 * blob 里 tls_wl_change_chanel 也写 if_data+0x94（band_2GHz+ch*12）
 * ——字段冲突嫌疑，坏现场顺带盯 wif+0x90/94/98/9c 四槽。 */
extern void *wif;    /* libmacsw.a 全局：驱动上下文指针（符号实锤） */

typedef int (*ng_rx_fn)(void *priv, unsigned char *buf, unsigned int len);
static volatile ng_rx_fn g_ng_rx_cb = 0;
static volatile void *g_ng_rx_priv = 0;

static int ng_rx_trampoline(void *priv, unsigned char *buf, unsigned int len)
{
    static unsigned int rx_cnt = 0;
    unsigned int n = ++rx_cnt;
    ng_rx_fn cb = g_ng_rx_cb;
    void *reg_priv = (void *)g_ng_rx_priv;

    if (!cb || !priv) return 0;
    g_ng_check++;
    if (priv == reg_priv && ng_find((struct netif *)priv) >= 0) {
        /* 正常路径：限频打点（1/512）看 priv 漂移 */
        if ((n & 0x1FFu) == 1u && rt_interrupt_get_nest() == 0) {
            volatile unsigned int *wf = (volatile unsigned int *)wif;
            bt_str("[ng] rx# n=");
            bt_hex(n);
            bt_str(" priv=");
            bt_hex((unsigned int)(unsigned long)priv);
            bt_str(" wif=");
            bt_hex((unsigned int)(unsigned long)wif);
            bt_str(" p94=");
            bt_hex(wf[0x25u]);            /* wif+0x94 priv 槽 */
            bt_str("\r\n");
        }
        return cb(priv, buf, len);
    }
    /* priv 漂移！打印注册值 vs 实际值 + wif 四槽，别放行 */
    {
        volatile unsigned int *wf = (volatile unsigned int *)wif;
        if (rt_interrupt_get_nest() == 0) {
            bt_str("\r\n[ng] RX-PRIV BAD got=");
            bt_hex((unsigned int)(unsigned long)priv);
            bt_str(" reg=");
            bt_hex((unsigned int)(unsigned long)reg_priv);
            bt_str(" wif=");
            bt_hex((unsigned int)(unsigned long)wif);
            bt_str(" c90=");
            bt_hex(wf ? wf[0x24u] : 0u);
            bt_str(" p94=");
            bt_hex(wf ? wf[0x25u] : 0u);
            bt_str(" c98=");
            bt_hex(wf ? wf[0x26u] : 0u);
            bt_str(" p9c=");
            bt_hex(wf ? wf[0x27u] : 0u);
            bt_str(" n=");
            bt_hex(n);
            bt_str("\r\n");
            bt_mark('X');
        } else {
            g_ng_bad_isr++;
        }
    }
    return 0;
}

void __real_wm_wifi_drv_set_sta_rx_data_callback(ng_rx_fn cb, void *priv);
void __wrap_wm_wifi_drv_set_sta_rx_data_callback(ng_rx_fn cb, void *priv)
{
    g_ng_rx_cb = cb;          /* NULL=关闭注册，蹦床里会短路 */
    g_ng_rx_priv = priv;
    __real_wm_wifi_drv_set_sta_rx_data_callback(cb ? ng_rx_trampoline : NULL, priv);
}

void __real_wm_wifi_drv_set_ap_rx_data_callback(ng_rx_fn cb, void *priv);
void __wrap_wm_wifi_drv_set_ap_rx_data_callback(ng_rx_fn cb, void *priv)
{
    /* AP 侧本轮只观测注册（STA-only 场景不走） */
    if (rt_interrupt_get_nest() == 0) {
        bt_str("[ng] ap-reg cb=");
        bt_hex((unsigned int)(unsigned long)cb);
        bt_str(" priv=");
        bt_hex((unsigned int)(unsigned long)priv);
        bt_str("\r\n");
    }
    __real_wm_wifi_drv_set_ap_rx_data_callback(cb, priv);
}