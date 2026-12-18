/* pbuf_guard.c —— v316（2026-12-19）：pbuf header 健康校验（free 时抓现行）
 *
 * 背景定界（用户实测链）：
 *   - MQTT 从未开启，污染照样发生 ⇒ 与 MQTT 路径无关（v316 排除）
 *   - RX 入口 priv 始终健康（[ng] rx# 铁证）⇒ 野 netif 是【进 mbox 之后】
 *     被写；污染在 wifi/RX/SDK 路径的 pbuf/堆层
 *   - [mb!] 指纹：mbox 块内 0x10 步进 3 模式 + 0xe/0x6 计数 = pbuf/分片
 *     结构特征；hff 报堆块头不健康
 *   - mqttctl 8K 栈溢出已修（v306）但污染照旧 ⇒ 另有写者
 *
 * 方案：--wrap pbuf_free 在释放前对 header 做合法性体检（type/flags/
 * len<=tot_len/ref>0/next 有限）——被踩的 pbuf 在 free 时当场现形：
 * 打块址+字段值+caller+最近 alloc 记录。零路径改变（只读+打印）。
 * ISR 语境只计数不打印（G-46/G-60 铁律）。 */
#include "arch/sys_arch.h"      /* 必须第一：guard 屏蔽官方 FreeRTOS 版 arch 头 */
#include "lwip/opt.h"
#include "lwip/pbuf.h"
#include <rtdef.h>

extern void bt_str(const char *s);
extern void bt_hex(unsigned int v);
extern void bt_num(unsigned int v);
extern void bt_putc(char c);
extern int  rt_interrupt_get_nest(void);

#define PG_MAGIC_OK   1
volatile unsigned int g_pg_frees = 0;
volatile unsigned int g_pg_bad   = 0;
static unsigned int g_pg_armed = 1;
static unsigned char g_pg_scan_done = 0;   /* 首轮只登记不报（warmup） */

/* alloc 登记环（判断 free 的块是否我们见过 = 野块/双重释放） */
#define PG_RING 16
static volatile unsigned int pg_ring[PG_RING];
static volatile unsigned int pg_ring_n = 0;

void pg_note_alloc(unsigned int p)
{
    unsigned int k = pg_ring_n % PG_RING;
    pg_ring[k] = p;
    pg_ring_n++;
}

static int pg_known(unsigned int p)
{
    unsigned int i, n = pg_ring_n;
    if (n == 0) return 0;
    for (i = n > PG_RING ? n - PG_RING : 0; i < n; i++)
        if (pg_ring[i % PG_RING] == p) return 1;
    return 0;
}

/* header 合法性：lwip 2.x pbuf —— next(4) payload(4) tot_len(2) len(2)
 * type(1) flags(1) ref(2)。PBUF 类型合法值 PBUF_RAM/PBUF_ROM/PBUF_REF/
 * PBUF_POOL(0/1..)。ref 无 PBUF_REF 计数的池/RAM 用法可为 0？RAM/Pool
 * 走 pbuf_alloc 时 ref=1，保守判 >0；ROM/REF 特殊，此处只查 RAM/Pool。 */
static int pg_hdr_ok(struct pbuf *p)
{
    /* v316：pbuf 2.x 布局 —— next(4) payload(4) tot_len(2) len(2)
     * type_internal(1,位域) flags(1) ref(LWIP_PBUF_REF_T) if_idx(1)。
     * type_internal 单值判据太脆，改用四条结构铁律。 */
    if (!p) return 0;
    if (p->ref == 0) return 0;                       /* alloc 后应 >=1 */
    if (p->len > p->tot_len) return 0;               /* 长度不变量 */
    if (p->next &&
        ((unsigned int)(rt_uintptr_t)p->next < 0x20000000u ||
         (unsigned int)(rt_uintptr_t)p->next >= 0x20080000u)) return 0;
    if (p->payload &&
        ((unsigned int)(rt_uintptr_t)p->payload < 0x20000000u ||
         (unsigned int)(rt_uintptr_t)p->payload >= 0x20080000u)) return 0;
    return 1;
}

static void pg_report(struct pbuf *p, void *caller)
{
    int k;
    bt_str("\r\n[pg!] BAD pbuf=");
    bt_hex((unsigned int)(rt_uintptr_t)p);
    bt_str(" caller=");
    bt_hex((unsigned int)(rt_uintptr_t)caller);
    bt_str(" known=");
    bt_num(pg_known((unsigned int)(rt_uintptr_t)p));
    bt_str("\r\n");
    bt_str("  flds:");
    {
        /* next/payload/tot_len/len/type/flags/ref 顺序打 */
        bt_hex((unsigned int)(rt_uintptr_t)p->next); bt_putc(' ');
        bt_hex((unsigned int)(rt_uintptr_t)p->payload); bt_putc(' ');
        bt_hex((unsigned int)p->tot_len); bt_putc(' ');
        bt_hex((unsigned int)p->len); bt_putc(' ');
        bt_hex((unsigned int)p->type_internal); bt_putc(' ');
        bt_hex((unsigned int)p->flags); bt_putc(' ');
        bt_hex((unsigned int)p->ref);
    }
    bt_str("\r\n");
}

struct pbuf *__real_pbuf_alloc(pbuf_layer l, u16_t length, pbuf_type type);
struct pbuf *__wrap_pbuf_alloc(pbuf_layer l, u16_t length, pbuf_type type)
{
    struct pbuf *p = __real_pbuf_alloc(l, length, type);
    if (p) pg_note_alloc((unsigned int)(rt_uintptr_t)p);
    return p;
}

void __real_pbuf_free(struct pbuf *p);
void __wrap_pbuf_free(struct pbuf *p)
{
    g_pg_frees++;
    if (g_pg_armed && !g_pg_scan_done && rt_interrupt_get_nest() == 0) {
        g_pg_scan_done = 1;    /* 首轮 warmup（boot 期 pbuf 半初始化噪声） */
    } else if (g_pg_armed && p && !pg_hdr_ok(p) && rt_interrupt_get_nest() == 0) {
        g_pg_bad++;
        pg_report(p, __builtin_return_address(0));
        if (g_pg_bad >= 8) g_pg_armed = 0;    /* 8 次封嘴 */
    }
    __real_pbuf_free(p);
}