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

extern void bt_str(const char *s);
extern void bt_hex(unsigned int v);
extern void bt_mark(char c);
extern int  rt_interrupt_get_nest(void);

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
static void ng_bad(const char *where, struct netif *nif)
{
    int idx = ng_find(nif);
    volatile unsigned int *w = (volatile unsigned int *)nif;
    unsigned int v0, v1, hl;

    if (rt_interrupt_get_nest()) { g_ng_bad_isr++; return; }

    g_ng_bad++;
    bt_str("\r\n[ng] BAD in ");
    bt_str(where);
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
    /* 前 64 字节抓现行犯（0x0c=input 0x10=linkoutput 0x34=hwaddr_len） */
    v0 = w[0]; v1 = w[1];
    ng_hx4("  +00:", v0); ng_hx4(" +04:", v1);
    bt_str("\r\n  +08:");
    { int q; for (q = 2; q < 16; q++) { bt_hex(w[q]); bt_str(" "); } }
    bt_str("\r\n");
    bt_mark('X');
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
        bt_hex(((unsigned)b[0x28] << 8) | b[0x29]);
        bt_hex(((unsigned)b[0x2a] << 24) | ((unsigned)b[0x2b] << 16) |
               ((unsigned)b[0x2c] << 8) | (unsigned)b[0x2d]);
        bt_str(" r=");
        bt_hex((unsigned int)r);
        bt_str("\r\n");
    }
    if (netif) {
        slot = ng_alloc(netif);
        ng_tab[slot].hwaddr_len = b[0x34u];
        { int q; for (q = 0; q < 6; q++) ng_tab[slot].hwaddr[q] = b[0x28u + q]; }
    }
    return r;
}

/* ============ wm_netif_delif_lwip：生命周期另一半 ============ */
int __real_wm_netif_delif_lwip(void *netif);
int __wrap_wm_netif_delif_lwip(void *netif)
{
    /* wm_netif_t* 的 netif 成员在第一字段（各实现相同布局，实锤：
     * wm_netif_lwip.c wm_netif_set_input_lwip 直接解 netif->netif） */
    struct netif *nif = (struct netif *)(*(void **)netif);
    int idx = ng_find(nif);
    int r = __real_wm_netif_delif_lwip(netif);

    if (rt_interrupt_get_nest() == 0) {
        bt_str("[ng] del nif=");
        bt_hex((unsigned int)(unsigned long)nif);
        bt_str(" slot=");
        bt_hex((unsigned int)idx);
        bt_str("\r\n");
    }
    if (idx >= 0) { ng_tab[idx].magic = 0; ng_tab[idx].nif = RT_NULL; }
    return r;
}

/* ============ tcpip 线程入口路径校验 ============ */
static void ng_check(const char *where, struct netif *nif)
{
    int idx;
    volatile unsigned char *b = (volatile unsigned char *)nif;

    g_ng_check++;
    if (!nif) return;
    idx = ng_find(nif);
    if (idx < 0 || b[0x34u] != 6u) ng_bad(where, nif);
}

void __real_etharp_input(struct pbuf *p, struct netif *netif);
void __wrap_etharp_input(struct pbuf *p, struct netif *netif)
{
    ng_check("etharp_input", netif);
    __real_etharp_input(p, netif);
}

err_t __real_ethernet_input(struct pbuf *p, struct netif *netif);
err_t __wrap_ethernet_input(struct pbuf *p, struct netif *netif)
{
    ng_check("ethernet_input", netif);
    return __real_ethernet_input(p, netif);
}

struct etharp_entry;
err_t __real_etharp_query(struct netif *netif, const ip4_addr_t *ipaddr, u8_t q);
err_t __wrap_etharp_query(struct netif *netif, const ip4_addr_t *ipaddr, u8_t q)
{
    ng_check("etharp_query", netif);
    return __real_etharp_query(netif, ipaddr, q);
}

err_t __real_etharp_output(struct netif *netif, struct pbuf *q, const ip4_addr_t *ipaddr);
err_t __wrap_etharp_output(struct netif *netif, struct pbuf *q, const ip4_addr_t *ipaddr)
{
    ng_check("etharp_output", netif);
    return __real_etharp_output(netif, q, ipaddr);
}