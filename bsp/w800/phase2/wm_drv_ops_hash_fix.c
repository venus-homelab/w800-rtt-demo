/* wm_drv_ops_hash_fix.c —— G-33：wm_drv_ops_hash.c 的 patch 版（符号获胜替换 libdriver.a 成员）
 *
 * 背景（2026-12-12 connect 卡死终局战）：G-31 修好扫描定时器后，connect 一路推到
 * 关联阶段，AP 回 deauth reason=2，日志铁证：
 *   [E] drv_hash: wm_w800_drv_sha1_update@366
 * 静态解剖链：
 *   1. libwpas.a 的 sha1_vector 反汇编 = 传【未初始化栈 ctx】（subi r14,100 后无 memset），
 *      start 断言只查 dev->drv（353 行），update/final 断言才查 ctx->alg==SHA1（366/375 行）；
 *   2. 官方 FreeRTOS 构建里同一栈位的垃圾恰好是 1（此前同深度 wm_hal_hash_start 写过），
 *      我们的 RTT 线程栈历史不同 → alg 垃圾 ≠1 → PMK 派生失败 → 4-way 必败；
 *   3. 另一可能：dev->drv 在 start 与 update 之间被清（UAF/复用）—— forensic print 一次定案。
 * 修法（行为对齐官方意图，header 明示 "ctx must be allocated externally"，官方假定了
 * 调用方初始化 alg——按官方语义在 start 里补初始化是最稳的修法）：
 *   A. sha1_start/md5_start：先 memset(ctx)+alg，再做原断言（治未初始化栈 ctx）
 *   B. update/final 断言失败时打印完整现场（device/drv/state/ctx/alg/原始字）
 * 其余与官方逐行一致。 */
#include <string.h>
/* v247：装配期日志统一门控（dbg boot 切换 bit4）——默认静音 */
extern volatile unsigned int g_dbg_mask;
#define BOOTLOG(...)  do { if (g_dbg_mask & 0x10u) rt_kprintf(__VA_ARGS__); } while (0)
#include "wmsdk_config.h"
#include "wm_types.h"
#include "wm_error.h"
#include "wm_osal.h"
#include "wm_drv_rcc.h"
#include "wm_drv_hash.h"        /* 官方构建里本文件被 wm_drv_hash.c #include，typedef 由此来 */
#include "wm_dt_hw.h"           /* wm_dt_hw_hash_t（官方由 dt 配置头提供） */
#include "wm_list.h"            /* struct dl_list（dt 链表节点类型） */

#include "wm_hal_hash.h"

#define LOG_TAG "drv_hash"
#include <rtthread.h>
#include "wm_log.h"

/* v153：start 调用方跟踪开关（shell `dbg sha1` 打开）。
 * v151/v152 证明：无论状态放调用方 ctx（栈scribble）、静态单例（并发互踩）、
 * 还是 .bss 池（LRU 抢占），PBKDF2 结果都仍随机 ⇒ 干扰不在状态存储层，
 * 而在【调用路径】——必须抓 start 的调用方，看 PBKDF2 期间除
 * sha1_vector(0x802aa4c) 外还有没有别的路径（如 os_random/SNonce 兜底）。 */
int g_eh_trace;
static int eh_trace_cnt;
void eh_trace_reset(void) { eh_trace_cnt = 0; }

/* v152：SHA1 状态池。两个历史方案都栽过：
 *   【G-36 静态单上下文】多个线程/多次哈希交错调用互相冲掉 → PBKDF2 每次
 *     算出不同 PMK（v149 实锤 f2651848/7960702f/e8f57788…输入恒定输出随机）；
 *   【G-150 状态搬进调用方 ctx】ctx 本身是 libwpas sha1_vector 的【栈上局部】，
 *     G-33/G-35 早已实锤该栈帧在长计算途中被中断/调度现场写坏 → 照样随机。
 * 正解：状态放 .bss 池（既不被栈scribble踩，也不共享），按调用方 ctx 指针
 * 归属——start/update/final 三次调用用同一指针找回自己的槽。 */
struct eh_slot_tag {
    void *ctx;                       /* 归属的调用方 ctx（sha1_vector 栈帧） */
    int   in_use;
    uint32_t age;                    /* LRU：越大越久没用 */
    uint32_t state[5];
    uint32_t lengthHi, lengthLo, curlen;
    uint8_t  buf[64];
};
#define EH_SLOTS 4
static struct eh_slot_tag eh_pool[EH_SLOTS];
static volatile uint32_t eh_age_gen;
volatile unsigned int eh_abandon;   /* v154：单飞作废的在飞槽计数（eapol_hook 观测用） */

static void *eh_slot_get(void *ctx, int create)
{
    int i;
    for (i = 0; i < EH_SLOTS; i++) {
        if (eh_pool[i].in_use && eh_pool[i].ctx == ctx)
            return &eh_pool[i];
    }
    if (!create) return (void *)0;
    for (i = 0; i < EH_SLOTS; i++) {
        if (!eh_pool[i].in_use) {
            eh_pool[i].in_use = 1;
            eh_pool[i].ctx = ctx;
            return &eh_pool[i];
        }
    }
    return (void *)0;   /* 池满：并发哈希超过 4 路（不应发生） */
}
static const char *eh_thread_name(void)
{
    rt_thread_t t = rt_thread_self();
    return t ? t->parent.name : "?";
}

/* G-33 取证打印（直出，不受 log 级别门控） */
extern int wm_printf_direct(const char *fmt, ...);

/* G-33v2 forensic：失败瞬间的现场存档（g8watch/事后可再打印） */
volatile void *g_hfix_dev;
volatile void *g_hfix_drv;
volatile int   g_hfix_state;
volatile void *g_hfix_ctx;
volatile int   g_hfix_alg;
volatile unsigned int g_hfix_devraw[6];
volatile unsigned int g_hfix_in, g_hfix_len;
volatile unsigned int g_hfix_cnt;

/* 官方这些宏定义在 wm_drv_hash.c（本文件在官方构建里被它 #include）——独立编译需自带 */
#define WM_DRV_HASH_TRACE_FAIL()   wm_log_error("%s@%d", __func__, __LINE__)
#define WM_DRV_LOG_WARN()          wm_log_warn("%s@%d", __func__, __LINE__)
#define WM_DRV_HASH_ASSERT_PARAM(p) \
    if (!(p)) {                     \
        WM_DRV_HASH_TRACE_FAIL();   \
        return WM_ERR_INVALID_PARAM;\
    }
#define WM_DRV_HASH_ASSERT_PARAM_RET(p, r) \
    if (!(p)) {                            \
        WM_DRV_HASH_TRACE_FAIL();          \
        return (r);                        \
    }

typedef struct {
    int (*init)(wm_device_t *dev);
    int (*deinit)(wm_device_t *dev);
    int (*md5_start)(wm_device_t *dev, wm_drv_hash_cfg_t *ctx);
    int (*md5_update)(wm_device_t *dev, wm_drv_hash_cfg_t *ctx, const unsigned char *in, uint32_t len);
    int (*md5_final)(wm_device_t *dev, wm_drv_hash_cfg_t *ctx, unsigned char *out);
    int (*sha1_start)(wm_device_t *dev, wm_drv_hash_cfg_t *ctx);
    int (*sha1_update)(wm_device_t *dev, wm_drv_hash_cfg_t *ctx, const unsigned char *in, uint32_t len);
    int (*sha1_final)(wm_device_t *dev, wm_drv_hash_cfg_t *ctx, unsigned char *out);
} wm_drv_hash_ops_t;

typedef struct {
    wm_hal_hash_dev_t hal_dev;
    wm_os_mutex_t *mutex;
    wm_device_t *clock_dev;
} wm_drv_hash_data_t;

typedef struct {
    char *name;
    wm_dt_hw_hash_t *hw;
    wm_drv_hash_ops_t *ops;
    wm_drv_hash_data_t *drv;
    wm_device_status_t state;
    void *priv;
} wm_dt_hash_dev_t;

/* 失败瞬间：当前 SP + 失败调用链栈帧（sha1_vector 的 saved r4-r9/r15+返回地址在内）
 * + 落档。注意：mutex 调用不能进临界区（G-34 教训：_rt_mutex_take 断言炸现场），
 * 故只包裸打印。 */
static void hfix_forensic(wm_device_t *device, wm_drv_hash_cfg_t *ctx,
                          const unsigned char *in, uint32_t len)
{
    volatile uint32_t *p = (volatile uint32_t *)device;
    unsigned int sp = (unsigned int)(uintptr_t)&p;   /* 局部变量地址 ≈ 当前 SP */
    volatile unsigned int *q = (volatile unsigned int *)sp;
    int i;

    g_hfix_dev    = device;
    g_hfix_drv    = device->drv;
    g_hfix_state  = (int)((wm_dt_hash_dev_t *)device)->state;
    g_hfix_ctx    = ctx;
    g_hfix_alg    = ctx ? ctx->alg : -1;
    for (i = 0; i < 6; i++) g_hfix_devraw[i] = p[i];
    g_hfix_in     = (unsigned int)(uintptr_t)in;
    g_hfix_len    = len;
    g_hfix_cnt++;

    wm_os_internal_set_critical();
    wm_printf_direct("[hfix!] cnt=%u dev=%p drv=%p state=%d ctx=%p alg=%d in=%p len=%u\r\n",
                     g_hfix_cnt, device, device->drv, g_hfix_state,
                     ctx, g_hfix_alg, in, len);
    wm_printf_direct("[hfix!] devraw %08x %08x %08x %08x %08x %08x\r\n",
                     p[0], p[1], p[2], p[3], p[4], p[5]);
    /* 当前 SP + 向上 32 字：失败调用链的保存寄存器/返回地址 */
    wm_printf_direct("[hfix!] sp=%p\r\n", sp);
    for (i = 0; i < 32; i += 4) {
        wm_printf_direct("[hfix!] s+%02x: %08x %08x %08x %08x\r\n", i * 4,
                         q[i], q[i + 1], q[i + 2], q[i + 3]);
    }
    wm_os_internal_release_critical();
}


/* v75：互斥量只创建一次并持久化——避免每次 hash 调用都踩堆（实测堆在
 * WiFi 装配后不可靠）。创建失败保持 NULL，acquire/release 走无锁放行
 * （本驱动全局单线程使用：wpa 的 PMK 派生串行，无锁不丢正确性）。 */
wm_os_mutex_t *mutex_for_gpsec = NULL;
wm_os_status_t wm_drv_creat_gpsec_mutex(void)
{
    if (mutex_for_gpsec == NULL) {
        wm_os_status_t r = wm_os_internal_mutex_create(&mutex_for_gpsec);
        BOOTLOG("[hfix] gpsec mutex create -> %p (ret=%d)\n",
                   (void *)mutex_for_gpsec, (int)r);
        return r;
    }
    return WM_OS_STATUS_SUCCESS;
}
wm_os_status_t wm_drv_acquire_gpsec_mutex(uint32_t wait_time)
{
    if (mutex_for_gpsec == NULL) {
        return WM_OS_STATUS_SUCCESS;
    }
    return wm_os_internal_mutex_acquire(mutex_for_gpsec, wait_time);
}

wm_os_status_t wm_drv_release_gpsec_mutex(void)
{
    if (mutex_for_gpsec == NULL) {
        return WM_OS_STATUS_SUCCESS;
    }
    return wm_os_internal_mutex_release(mutex_for_gpsec);
}

static wm_device_t *hfix_dt_get(const char *want);   /* v77 前向声明（定义见 API 层前） */

static int wm_w800_drv_hash_init(wm_device_t *device)
{
    wm_dt_hash_dev_t *dev       = (wm_dt_hash_dev_t *)device;
    wm_drv_hash_data_t *drv_dev = NULL;
    wm_hal_hash_dev_t *hal_dev  = NULL;

    if (dev->state == WM_DEV_ST_INITED) {
        return WM_ERR_ALREADY_INITED;
    }
    if (dev->state == WM_DEV_ST_INITING) {
        WM_DRV_HASH_TRACE_FAIL();
        return WM_ERR_BUSY;
    }
    dev->state = WM_DEV_ST_INITING;

    if (wm_drv_creat_gpsec_mutex() != WM_OS_STATUS_SUCCESS) {
        WM_DRV_HASH_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    drv_dev = (wm_drv_hash_data_t *)dev->drv;
    if (drv_dev == NULL) {
        /* v75：静态单例替换 calloc——实测本环境 SDK 堆在 WiFi 装配后 calloc
         * 返回 NULL（ret=-2 NO_MEM 的总根因），hash 驱动全局唯一，单例无语义损失 */
        static wm_drv_hash_data_t hfix_drv;
        memset(&hfix_drv, 0, sizeof(hfix_drv));
        drv_dev = &hfix_drv;
    }

    if ((drv_dev->clock_dev = hfix_dt_get(dev->hw->rcc_device_name)) == NULL) {
        /* 2026-12-13 resume-wifi 取证：dev/hw/rcc_name 实指打印。
         * 正确值：hw=0x08087134(dt_hw_hash, map 实锤)、rcc_name→"rcc"字符串。
         * 症状：rcc_device_name 读出空串（"not found device  in the dt table"）。 */
        BOOTLOG("[hfix] hash_init: dev=%p hw=%p (want 0x08087134)\n"
                   "        rcc_name=%p '%s' reg_base=%p(0x40000600)\n"
                   "        name=%p '%s' ops=%p state=%d\n",
                   (void *)dev, (void *)dev->hw,
                   (void *)dev->hw->rcc_device_name,
                   dev->hw->rcc_device_name ? dev->hw->rcc_device_name : "(null)",
                   (void *)dev->hw->reg_base,
                   (void *)dev->name, dev->name ? dev->name : "(null)",
                   (void *)dev->ops, (int)dev->state);
        /* v141c：drv_dev 是静态单例——不能 free（rcc 查询失败路径） */
        WM_DRV_HASH_TRACE_FAIL();
        dev->state = WM_DEV_ST_UNINIT;
        return WM_ERR_FAILED;
    }

    hal_dev            = &(drv_dev->hal_dev);
    hal_dev->gpsec_reg = (wm_gpsec_reg_t *)(dev->hw->reg_base);

    dev->drv = drv_dev;
    dev->state = WM_DEV_ST_INITED;

    return WM_ERR_SUCCESS;
}

static int wm_w800_drv_hash_deinit(wm_device_t *device)
{
    /* v141e：完全空操作。理由：
     * 1. v141b 已修 free(静态指针)，但 X 风暴仍现 → deinit 链的其他
     *    副作用（clock_disable、状态重置）也不可信；
     * 2. hash 驱动全局单例，生命周期=系统生命周期，deinit 本无意义；
     * 3. SDK 在 reason 15 断开链路里调它——空操作最安全。
     * 状态保持 INITED，后续 init 返回 ALREADY_INITED 也无害。 */
    (void)device;
    WM_DRV_LOG_WARN();
    return WM_ERR_SUCCESS;
}

static int wm_w800_drv_hash_update(wm_device_t *device, wm_drv_hash_cfg_t *hash_cfg, const unsigned char *buf, uint32_t len)
{
    wm_dt_hash_dev_t *dev      = (wm_dt_hash_dev_t *)(device);
    wm_hal_hash_dev_t *hal_dev = &dev->drv->hal_dev;
    uint32_t n;

    if (wm_drv_acquire_gpsec_mutex(WM_OS_WAIT_TIME_MAX) != WM_OS_STATUS_SUCCESS) {
        WM_DRV_HASH_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    while (len > 0) {
        n = min(len, (WM_HAL_HASH_BLOCK_BYTES - hash_cfg->curlen));
        memcpy(hash_cfg->buf + hash_cfg->curlen, buf, (size_t)n);
        hash_cfg->curlen += n;
        buf += n;
        len -= n;

        if (hash_cfg->curlen == WM_HAL_HASH_BLOCK_BYTES) {
            if (wm_hal_hash_compress(hal_dev, hash_cfg) != WM_ERR_SUCCESS) {
                WM_DRV_HASH_TRACE_FAIL();
                return WM_ERR_TIMEOUT;
            }
#ifdef HAVE_NATIVE_INT64
            hash_cfg->length += 512;
#else
            n = (hash_cfg->lengthLo + 512) & 0xFFFFFFFFL;
            if (n < hash_cfg->lengthLo) {
                hash_cfg->lengthHi++;
            }
            hash_cfg->lengthLo = n;
#endif
            hash_cfg->curlen = 0;
        }
    }

    if (wm_drv_release_gpsec_mutex() != WM_OS_STATUS_SUCCESS) {
        WM_DRV_HASH_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    return WM_ERR_SUCCESS;
}

static int wm_w800_drv_hash_final(wm_device_t *device, wm_drv_hash_cfg_t *hash_cfg, unsigned char *out)
{
    wm_dt_hash_dev_t *dev      = (wm_dt_hash_dev_t *)(device);
    wm_hal_hash_dev_t *hal_dev = &dev->drv->hal_dev;

    int32_t i;
#ifndef HAVE_NATIVE_INT64
    uint32_t n;
#endif
    if (hash_cfg->curlen >= sizeof(hash_cfg->buf) || out == NULL) {
        WM_DRV_HASH_TRACE_FAIL();
        return WM_ERR_INVALID_PARAM;
    }

#ifdef HAVE_NATIVE_INT64
    hash_cfg->length += hash_cfg->curlen << 3;
#else
    n = (hash_cfg->lengthLo + (hash_cfg->curlen << 3)) & 0xFFFFFFFFL;
    if (n < hash_cfg->lengthLo) {
        hash_cfg->lengthHi++;
    }
    hash_cfg->lengthHi += (hash_cfg->curlen >> 29);
    hash_cfg->lengthLo = n;
#endif

    hash_cfg->buf[hash_cfg->curlen++] = (unsigned char)0x80;

    if (wm_drv_acquire_gpsec_mutex(WM_OS_WAIT_TIME_MAX) != WM_OS_STATUS_SUCCESS) {
        WM_DRV_HASH_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    if (hash_cfg->curlen > 56) {
        while (hash_cfg->curlen < 64) {
            hash_cfg->buf[hash_cfg->curlen++] = 0;
        }
        wm_hal_hash_compress(hal_dev, hash_cfg);
        hash_cfg->curlen = 0;
    }

    while (hash_cfg->curlen < 56) {
        hash_cfg->buf[hash_cfg->curlen++] = 0;
    }

#ifdef HAVE_NATIVE_INT64
    if (hash_cfg->alg == WM_HASH_ALG_SHA1) {
        STORE64H(hash_cfg->length, hash_cfg->buf + 56);
    } else {
        STORE64L(hash_cfg->length, hash_cfg->buf + 56);
    }
#else
    if (hash_cfg->alg == WM_HASH_ALG_SHA1) {
        STORE32H(hash_cfg->lengthHi, hash_cfg->buf + 56);
        STORE32H(hash_cfg->lengthLo, hash_cfg->buf + 60);
    } else {
        STORE32L(hash_cfg->lengthLo, hash_cfg->buf + 56);
        STORE32L(hash_cfg->lengthHi, hash_cfg->buf + 60);
    }
#endif
    wm_hal_hash_compress(hal_dev, hash_cfg);

    if (wm_drv_release_gpsec_mutex() != WM_OS_STATUS_SUCCESS) {
        WM_DRV_HASH_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    for (i = 0; i < HASH_DIGEST_LENGTH(hash_cfg->alg); i++) {
        if (hash_cfg->alg == WM_HASH_ALG_SHA1) {
            STORE32H(hash_cfg->state[i], out + (4 * i));
        } else {
            STORE32L(hash_cfg->state[i], out + (4 * i));
        }
    }

    return WM_ERR_SUCCESS;
}

/* ===== G-36：软件 SHA1（API 层直走，绕开硬件 ctx 踩栈问题） =====
 * G-35 实锤：libwpas.a sha1_vector 的 r14 在调用中被踩成 0x6（中断/调度现场
 * 写坏保存寄存器槽），硬件路径拿到野 ctx 必炸。软件路径用自己的每调用静态
 * 上下文，与调用方 ctx 指针无关——PBKDF2/HMAC 的 start→update*→final 全在
 * 单次 sha1_vector 调用内、wpa 单线程，语义正确。 */
#define ROL32(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static void sw_sha1_compress(uint32_t state[5], const uint8_t data[64])
{
    uint32_t a, b, c, d, e, w[80];
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)data[i * 4] << 24) | ((uint32_t)data[i * 4 + 1] << 16) |
               ((uint32_t)data[i * 4 + 2] << 8) | (uint32_t)data[i * 4 + 3];
    for (i = 16; i < 80; i++)
        w[i] = ROL32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    a = state[0]; b = state[1]; c = state[2]; d = state[3]; e = state[4];
    for (i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | ((~b) & d);          k = 0x5A827999UL; }
        else if (i < 40) { f = b ^ c ^ d;                     k = 0x6ED9EBA1UL; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);   k = 0x8F1BBCDCUL; }
        else             { f = b ^ c ^ d;                     k = 0xCA62C1D6UL; }
        uint32_t t = ROL32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = ROL32(b, 30); b = a; a = t;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d; state[4] += e;
}

/* v84：ops 级 sha1 三函数改走软件实现（下方 API 级定义）——libwpas 的
 * sha1_vector 走【ops 表】而非 API 直调（v83 实证：连接期 0 次 cfix、
 * hash 的 ops 链才是 wpa 的实际路径）。硬件 HAL 链在本环境不可靠
 * （G-33 野 ctx/G-35 r14 被踩成 0x6 的历史账），软件路径已被 sha1test
 * 逐字节验证正确。改造后 ops/API 两条路都进软件实现。 */
int wm_drv_sha1_start(wm_device_t *dev, wm_drv_hash_cfg_t *ctx);
int wm_drv_sha1_update(wm_device_t *dev, wm_drv_hash_cfg_t *ctx, const unsigned char *in, uint32_t len);
int wm_drv_sha1_final(wm_device_t *dev, wm_drv_hash_cfg_t *ctx, unsigned char *out);

int wm_w800_drv_md5_start(wm_device_t *device, wm_drv_hash_cfg_t *ctx)
{
    wm_dt_hash_dev_t *dev      = (wm_dt_hash_dev_t *)device;
    wm_hal_hash_dev_t *hal_dev = NULL;

    /* G-33：防御性初始化调用方 ctx（blob 传未初始化栈），再走原断言路径 */
    if (ctx) {
        memset(ctx, 0, sizeof(*ctx));
        ctx->alg = WM_HASH_ALG_MD5;
    }

    WM_DRV_HASH_ASSERT_PARAM(dev->drv);

    wm_drv_clock_enable(dev->drv->clock_dev, WM_RCC_GPSEC_GATE_EN);

    hal_dev = &(dev->drv->hal_dev);
    return wm_hal_hash_start(hal_dev, (wm_hal_hash_cfg_t *)ctx, WM_HASH_ALG_MD5);
}

int wm_w800_drv_md5_update(wm_device_t *device, wm_drv_hash_cfg_t *ctx, const unsigned char *in, uint32_t len)
{
    WM_DRV_HASH_ASSERT_PARAM(device->drv && (ctx->alg == WM_HASH_ALG_MD5));

    return wm_w800_drv_hash_update(device, ctx, in, len);
}

int wm_w800_drv_md5_final(wm_device_t *device, wm_drv_hash_cfg_t *ctx, unsigned char *out)
{
    WM_DRV_HASH_ASSERT_PARAM(device->drv && (ctx->alg == WM_HASH_ALG_MD5));

    return wm_w800_drv_hash_final(device, ctx, out);
}

int wm_w800_drv_sha1_start(wm_device_t *device, wm_drv_hash_cfg_t *ctx)
{
    return wm_drv_sha1_start(device, ctx);   /* v84：软件路径 */
}

int wm_w800_drv_sha1_update(wm_device_t *device, wm_drv_hash_cfg_t *ctx, const unsigned char *in, uint32_t len)
{
    return wm_drv_sha1_update(device, ctx, in, len);
}

int wm_w800_drv_sha1_final(wm_device_t *device, wm_drv_hash_cfg_t *ctx, unsigned char *out)
{
    return wm_drv_sha1_final(device, ctx, out);
}

/* HASH driver operations */
const wm_drv_hash_ops_t wm_drv_hash_ops = {
    .init        = wm_w800_drv_hash_init,
    .deinit      = wm_w800_drv_hash_deinit,
    .md5_start   = wm_w800_drv_md5_start,
    .md5_update  = wm_w800_drv_md5_update,
    .md5_final   = wm_w800_drv_md5_final,
    .sha1_start  = wm_w800_drv_sha1_start,
    .sha1_update = wm_w800_drv_sha1_update,
    .sha1_final  = wm_w800_drv_sha1_final,
};
/* ===== API 层（原 wm_drv_hash.c 逐行搬入，使 libdriver.a 的 wm_drv_hash.c.obj
 * 不再被拉入——它文本 include 了官方版 ops，符号会与本文件冲突） ===== */
/* v77：DT 查询兜底助手。本环境 wm_dt_get_device_by_name 对【所有】设备返回
 * NULL（v70 实证 crypto/rng/rcc/adc 全 0；其 .bss 索引/链表疑被腐化，
 * WiFi 栈靠 dt_auto_init 直巡段才活）。先试官方接口，败则直巡
 * .wm_dt_table 段、按官方 dt_add_device 姿势建【静态单例】设备
 * （不碰堆——v75 实证该堆此时 calloc 返回 NULL）。 */
#define HFIX_DT_SLOTS 4
static wm_device_t hfix_dt_slot[HFIX_DT_SLOTS];
static int hfix_dt_slot_n = 0;
static wm_device_t *hfix_dt_get(const char *want)
{
    extern const unsigned int wm_dt_table_start;
    extern const unsigned int wm_dt_table_end;
    struct dt_ent { char *dev_name; void *hw_addr; void *ops_addr; };
    struct dt_idx { char *table_name; uint32_t entry_count; struct dt_ent *table_addr; };
    struct dt_idx *ti;
    unsigned int n_tab, t, e;
    wm_device_t *d;
    int i;

    if (!want) return NULL;
    d = wm_dt_get_device_by_name(want);
    if (d) return d;
    for (i = 0; i < hfix_dt_slot_n; i++)
        if (hfix_dt_slot[i].name && !strcmp(hfix_dt_slot[i].name, want))
            return &hfix_dt_slot[i];
    ti = (struct dt_idx *)&wm_dt_table_start;
    n_tab = ((unsigned int)(uintptr_t)&wm_dt_table_end - (unsigned int)(uintptr_t)&wm_dt_table_start)
            / sizeof(struct dt_idx);
    for (t = 0; t < n_tab; t++) {
        for (e = 0; e < ti->entry_count; e++) {
            struct dt_ent *en = &ti->table_addr[e];
            if (en->dev_name && en->hw_addr && en->ops_addr && !strcmp(en->dev_name, want)) {
                if (hfix_dt_slot_n >= HFIX_DT_SLOTS) return NULL;
                d = &hfix_dt_slot[hfix_dt_slot_n++];
                memset(d, 0, sizeof(*d));
                d->name = en->dev_name;
                d->hw   = en->hw_addr;
                d->ops  = en->ops_addr;
                return d;
            }
        }
        ti++;
    }
    return NULL;
}

wm_device_t *wm_drv_hash_init(const char *dev_name)
{
    int ret = WM_ERR_SUCCESS;
    wm_device_t *dev;

    /* v77：官方查询 + 段直巡兜底（DT 查询在本环境全灭，见 hfix_dt_get 注释） */
    dev = hfix_dt_get(dev_name);
    if (dev == NULL) {
        rt_kprintf("[hfix] hash_init: dt get '%s' FAIL (even manual)\n",
                   dev_name ? dev_name : "(null)");
        return NULL;
    }
    ret = ((wm_drv_hash_ops_t *)dev->ops)->init(dev);
    BOOTLOG("[hfix] hash_init: ops->init ret=%d caller=%p\n", ret,
               __builtin_return_address(0));
    return (ret == WM_ERR_ALREADY_INITED || ret == WM_ERR_SUCCESS ? dev : NULL);
}

int wm_drv_hash_deinit(wm_device_t *dev)
{
    WM_DRV_HASH_ASSERT_PARAM(dev);
    return ((wm_drv_hash_ops_t *)dev->ops)->deinit(dev);
}

int wm_drv_md5_start(wm_device_t *dev, wm_drv_hash_cfg_t *ctx)
{
    WM_DRV_HASH_ASSERT_PARAM(dev && ctx);
    return ((wm_drv_hash_ops_t *)dev->ops)->md5_start(dev, ctx);
}

int wm_drv_md5_update(wm_device_t *dev, wm_drv_hash_cfg_t *ctx, const unsigned char *in, uint32_t len)
{
    WM_DRV_HASH_ASSERT_PARAM(dev && ctx && in && len > 0);
    return ((wm_drv_hash_ops_t *)dev->ops)->md5_update(dev, ctx, in, len);
}

int wm_drv_md5_final(wm_device_t *dev, wm_drv_hash_cfg_t *ctx, unsigned char *out)
{
    WM_DRV_HASH_ASSERT_PARAM(dev && ctx && out);
    return ((wm_drv_hash_ops_t *)dev->ops)->md5_final(dev, ctx, out);
}

int wm_drv_md5(const void *in_buf, unsigned int in_len, void *md5_hash)
{
    wm_device_t *dev;
    wm_drv_hash_cfg_t ctx;
    int ret = WM_ERR_SUCCESS;

    dev = wm_drv_hash_init("hash");
    if (dev == NULL) {
        WM_DRV_HASH_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    ret = wm_drv_md5_start(dev, &ctx);
    if (ret != WM_ERR_SUCCESS) {
        return ret;
    }
    ret = wm_drv_md5_update(dev, &ctx, in_buf, in_len);
    if (ret != WM_ERR_SUCCESS) {
        return ret;
    }
    ret = wm_drv_md5_final(dev, &ctx, md5_hash);
    if (ret != WM_ERR_SUCCESS) {
        return ret;
    }
    /* disable cryp clock */
    wm_drv_clock_disable(wm_dt_get_device_by_name("rcc"), WM_RCC_GPSEC_GATE_EN);
    return WM_ERR_SUCCESS;
}

/* G-150：SHA1 改用【调用方自己的 ctx】存储中间状态，废弃单一静态 sw_sha1。
 * 【G-36 静态上下文 = reason 15 的最终根因】：
 * v149 实锤 PBKDF2(口令,SSID) 输入全对但在固件里每次算出不同值
 * （f2651848/7960702f/e8f57788…）——输入恒定输出随机 ⇒ 计算途中上下文被
 * 别的线程改写。连接期 SM 生成 SNonce（os_random 兜底路径）与 PBKDF2 并发
 * 调 wm_drv_sha1_*，静态 sw_sha1 被互相冲掉 → PMK 错 → 4-way MIC 错 →
 * AP 拒 msg2 → 重传到超时 → WM_WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT(15)。
 * ctx（wm_drv_hash_cfg_t，恰好 100B：lengthHi/Lo + state[5] + curlen +
 * buf[64] + alg）本来就是官方语义里"调用方分配、承载哈希状态"的结构
 * （wm_drv_hash.h 明示 "ctx must be allocated externally"），改用它即可重入，
 * 且与官方驱动的 ctx 语义一致。 */
int wm_drv_sha1_start(wm_device_t *dev, wm_drv_hash_cfg_t *ctx)
{
    wm_hal_hash_cfg_t *h;
    WM_DRV_HASH_ASSERT_PARAM(dev && ctx);
    {
        unsigned int cv = (unsigned int)(uintptr_t)ctx;
        if (cv < 0x20000000u || cv >= 0x20080000u)
            return WM_ERR_INVALID_PARAM;   /* 野指针——拒绝（防踩飞） */
    }
    /* G-33：防御性初始化调用方 ctx（blob 传未初始化栈），再填 SHA1 初值 */
    memset(ctx, 0, sizeof(*ctx));
    h = (wm_hal_hash_cfg_t *)ctx;
    h->alg = WM_HASH_ALG_SHA1;
    h->state[0] = 0x67452301UL; h->state[1] = 0xEFCDAB89UL;
    h->state[2] = 0x98BADCFEUL; h->state[3] = 0x10325476UL;
    h->state[4] = 0xC3D2E1F0UL;
    h->lengthHi = h->lengthLo = h->curlen = 0;
    if (g_eh_trace && eh_trace_cnt < 64) {
        eh_trace_cnt++;
        BOOTLOG("[sha1] #%d start caller=%p thread=%s ctx=%p\r\n",
                   eh_trace_cnt, __builtin_return_address(0),
                   eh_thread_name(), (void *)ctx);
    }
    /* v152：状态归槽（同一 ctx 重入 start = 新一轮哈希，就地重置） */
    {
        struct eh_slot_tag *sl;
        union { struct eh_slot_tag *s; void *v; } u;
        int i;
        u.v = eh_slot_get((void *)ctx, 1);
        sl = u.s;
        if (!sl) {
            rt_kprintf("[sha1!] POOLFULL ctx=%p thread=%s\r\n",
                       (void *)ctx, eh_thread_name());
        }
        /* v154：单飞。实测（v153）start 的唯一调用方是 sha1_vector、唯一线程是
         * wpa_supplicant，所有哈希严格串行 ⇒ 新 start 出现而槽满（或命中的是
         * 别的 ctx）= 上个序列只 start 没 final（槽泄漏） ⇒ 作废全部在飞槽，
         * 从干净槽开始。宁可（理论上可能的）交错序列算错，也绝不让泄漏槽把
         * 后续每一次 PBKDF2 全部污染成随机值。 */
        for (i = 0; i < EH_SLOTS; i++) {
            if (&eh_pool[i] != sl && eh_pool[i].in_use) eh_abandon++;
            eh_pool[i].in_use = (i == (int)(sl ? (sl - eh_pool) : -1));
            eh_pool[i].ctx    = (&eh_pool[i] == sl) ? (void *)ctx : (void *)0;
        }
        if (!sl) {
            sl = &eh_pool[0];
            sl->in_use = 1;
            sl->ctx = (void *)ctx;
        }
        sl->state[0] = 0x67452301UL; sl->state[1] = 0xEFCDAB89UL;
        sl->state[2] = 0x98BADCFEUL; sl->state[3] = 0x10325476UL;
        sl->state[4] = 0xC3D2E1F0UL;
        sl->lengthHi = sl->lengthLo = sl->curlen = 0;
        sl->age = ++eh_age_gen;      /* LRU 新鲜度 */
    }
    return WM_ERR_SUCCESS;
}

int wm_drv_sha1_update(wm_device_t *dev, wm_drv_hash_cfg_t *ctx, const unsigned char *in, uint32_t len)
{
    wm_hal_hash_cfg_t *h;
    WM_DRV_HASH_ASSERT_PARAM(dev && ctx && in && len > 0);
    {
        unsigned int cv = (unsigned int)(uintptr_t)ctx;
        if (cv < 0x20000000u || cv >= 0x20080000u)
            return WM_ERR_INVALID_PARAM;
    }
    h = (wm_hal_hash_cfg_t *)ctx;
    {
        struct eh_slot_tag *sl;
        union { struct eh_slot_tag *s; void *v; } u;
        u.v = eh_slot_get((void *)ctx, 0);
        sl = u.s;
        if (!sl) return WM_ERR_FAILED;
        sl->age = ++eh_age_gen;
        while (len > 0) {
            uint32_t n = len < (64u - sl->curlen) ? len : (64u - sl->curlen);
            memcpy(sl->buf + sl->curlen, in, n);
            sl->curlen += n;
            in += n;
            len -= n;
            if (sl->curlen == 64u) {
                /* G-45(修): 每压缩一个 64B 块 = 512 比特——官方
                 * wm_w800_drv_hash_update 的 length+=512 语义。G-36 版漏了
                 * 这步 → padding 长度字段错 → digest 全错 → PMK 错 →
                 * AP 4-way MIC 校验败 → reason 15。 */
                uint32_t t = (sl->lengthLo + 512u) & 0xFFFFFFFFUL;
                if (t < sl->lengthLo) sl->lengthHi++;
                sl->lengthLo = t;
                sw_sha1_compress(sl->state, sl->buf);
                sl->curlen = 0;
            }
        }
    }
    return WM_ERR_SUCCESS;
}

int wm_drv_sha1_final(wm_device_t *dev, wm_drv_hash_cfg_t *ctx, unsigned char *out)
{
    uint32_t n;
    int i;
    wm_hal_hash_cfg_t *h;
    WM_DRV_HASH_ASSERT_PARAM(dev && ctx && out);
    {
        unsigned int cv = (unsigned int)(uintptr_t)ctx;
        if (cv < 0x20000000u || cv >= 0x20080000u)
            return WM_ERR_INVALID_PARAM;
    }
    h = (wm_hal_hash_cfg_t *)ctx;
    {
        struct eh_slot_tag *sl;
        union { struct eh_slot_tag *s; void *v; } u;
        u.v = eh_slot_get((void *)ctx, 0);
        sl = u.s;
        if (!sl) return WM_ERR_FAILED;
        sl->age = ++eh_age_gen;
        /*  bit length 累加（对齐官方 final：curlen<<3） */
        n = (sl->lengthLo + (sl->curlen << 3)) & 0xFFFFFFFFUL;
        if (n < sl->lengthLo) sl->lengthHi++;
        sl->lengthHi += (sl->curlen >> 29);
        sl->lengthLo = n;
        /* append 0x80 + zero pad */
        sl->buf[sl->curlen++] = 0x80;
        if (sl->curlen > 56) {
            while (sl->curlen < 64) sl->buf[sl->curlen++] = 0;
            sw_sha1_compress(sl->state, sl->buf);
            sl->curlen = 0;
        }
        while (sl->curlen < 56) sl->buf[sl->curlen++] = 0;
        /* length big-endian at buf+56（SHA1 语义，对齐官方 STORE32H 分支） */
        sl->buf[56] = (uint8_t)(sl->lengthHi >> 24);
        sl->buf[57] = (uint8_t)(sl->lengthHi >> 16);
        sl->buf[58] = (uint8_t)(sl->lengthHi >> 8);
        sl->buf[59] = (uint8_t)(sl->lengthHi);
        sl->buf[60] = (uint8_t)(sl->lengthLo >> 24);
        sl->buf[61] = (uint8_t)(sl->lengthLo >> 16);
        sl->buf[62] = (uint8_t)(sl->lengthLo >> 8);
        sl->buf[63] = (uint8_t)(sl->lengthLo);
        sw_sha1_compress(sl->state, sl->buf);
        /* big-endian 输出 20 字节 */
        for (i = 0; i < 5; i++) {
            out[i * 4]     = (uint8_t)(sl->state[i] >> 24);
            out[i * 4 + 1] = (uint8_t)(sl->state[i] >> 16);
            out[i * 4 + 2] = (uint8_t)(sl->state[i] >> 8);
            out[i * 4 + 3] = (uint8_t)(sl->state[i]);
        }
        sl->in_use = 0; sl->ctx = (void *)0;   /* v152：释放槽位 */
        return WM_ERR_SUCCESS;
    }
}
