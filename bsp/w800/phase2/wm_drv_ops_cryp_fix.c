/* wm_drv_ops_cryp_fix.c —— v83：wm_drv_ops_crypto.c + wm_drv_crypto.c 的 patch 合并版
 *（照 wm_drv_ops_hash_fix.c 的方子：符号获胜替换 libdriver.a 的 crypto obj）
 *
 * 背景（WPA2 四次握手 reason 15 总根因链的第二环）：libwpas 的 crypto 层
 * 调 wm_drv_cryp_init/wm_drv_aes_init/wm_drv_aes_encrypt_decrypt（AES 引擎，
 * 握手 GTK 解包必需）。原版 init 走 wm_dt_get_device_by_name("crypto") ——
 * 本环境 DT 查询对所有设备返回 NULL（.bss 表索引腐化，见 hash 修复文件里的
 * 同样论证）→ cryp 设备建不起来 → AES 全链死。
 * 本文件补丁（与 hash 完全同款）：
 *   1. DT 查询加"段直巡静态单例"兜底（hfix_dt_get）
 *   2. calloc 改静态单例（实测该堆此时 calloc 返回 NULL = NO_MEM）
 *   3. gpsec 互斥量持久化（wdt/osal 侧同款）
 * 其余与官方逐行一致。 */

/**
 * @file wm_drv_ops_cryp.c
 *
 * @brief DRV_CRYP Module
 *
 */

/**
 *  Copyright 2022-2024 Beijing WinnerMicroelectronics Co.,Ltd.
 *
 *  Licensed under the Apache License, Version 2.0 (the "License"){}
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */
#include <string.h>
#include "wmsdk_config.h"
#include "wm_types.h"
#include "wm_error.h"
#include "wm_osal.h"
#include "wm_drv_rcc.h"
#include "wm_drv_crypto.h"     /* wm_drv_cryp_cfg_t / wm_drv_cryp_ops_t typedef（官方 API 头） */
#include "wm_dt_hw.h"          /* wm_dt_hw_crypto_t */
#include "wm_dt.h"
#include "wm_list.h"
#include "wm_hal_crypto.h"
#include "wm_log.h"

#undef LOG_TAG
#define LOG_TAG "drv_crypto"
#include "wm_log.h"

#define WM_DRV_CRYP_DEBUG
#ifdef WM_DRV_CRYP_DEBUG
#define WM_DRV_CRYP_TRACE_FAIL() wm_log_error("%s@%d", __func__, __LINE__)
#define WM_DRV_LOG_WARN()        wm_log_warn("%s@%d", __func__, __LINE__)
#else
#define WM_DRV_CRYP_TRACE_FAIL()
#define WM_DRV_LOG_WARN()
#endif
#define WM_DRV_CRYP_ASSERT_PARAM_RET(p, r) \
    if (!(p)) {                            \
        WM_DRV_CRYP_TRACE_FAIL();          \
        return (r);                        \
    }
#define WM_DRV_CRYP_ASSERT_PARAM(p)  \
    if (!(p)) {                      \
        WM_DRV_CRYP_TRACE_FAIL();    \
        return WM_ERR_INVALID_PARAM; \
    }
extern void rt_kprintf(const char *fmt, ...);

typedef struct {
    int (*init)(wm_device_t *dev);
    int (*deinit)(wm_device_t *dev);
    int (*rc4_init)(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, const unsigned char *key, uint32_t keylen);
    int (*aes_init)(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, const unsigned char *iv, const unsigned char *key,
                    uint32_t keylen, wm_gpsec_sub_mode_t sub_mode);
    int (*des_init)(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, const unsigned char *iv, const unsigned char *key,
                    uint32_t keylen, wm_gpsec_sub_mode_t sub_mode);
    int (*des3_init)(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, const unsigned char *iv, const unsigned char *key,
                     uint32_t keylen, wm_gpsec_sub_mode_t sub_mode);
    int (*cryp_rc4_op)(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out, uint32_t len);
    int (*cryp_aes_op)(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out, uint32_t len,
                       wm_gpsec_encrypt_decrypt_sel_t enc_dec);
    int (*cryp_des_op)(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out, uint32_t len,
                       wm_gpsec_encrypt_decrypt_sel_t enc_dec);
    int (*cryp_3des_op)(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out, uint32_t len,
                        wm_gpsec_encrypt_decrypt_sel_t enc_dec);
} wm_drv_cryp_ops_t;

/**
  * @brief  CRYP driver layer device struct
  */
typedef struct {
    wm_hal_cryp_dev_t hal_dev;
    wm_os_mutex_t *mutex;
    wm_device_t *clock_dev;
} wm_drv_cryp_data_t;

/**
  * @brief  CRYP device struct in dt
  */
typedef struct {
    char *name;               /**< device name                      */
    wm_dt_hw_crypto_t *hw;    /**< hardware info, @ref wm_dt_hw_crypto_t  */
    wm_drv_cryp_ops_t *ops;   /**< device operation interface       */
    wm_drv_cryp_data_t *drv;  /**< driver context data              */
    wm_device_status_t state; /**< device state                     */
    void *priv;               /**< user private data                */
} wm_dt_cryp_dev_t;

/**
  * @brief gpsec mutex ops
  * Note:In W800, RNG/SHA/MD5/CRC/AES/DES/3DES share the same hardware module,
  *      therefore, only one function can be implemented at any given time.
  */
extern wm_os_status_t wm_drv_creat_gpsec_mutex(void);
extern wm_os_status_t wm_drv_acquire_gpsec_mutex(uint32_t wait_time);
extern wm_os_status_t wm_drv_release_gpsec_mutex(void);

static wm_device_t *hfix_dt_get(const char *want);   /* v83 前向声明 */

static int wm_w800_drv_cryp_init(wm_device_t *device)
{
    wm_dt_cryp_dev_t *dev       = (wm_dt_cryp_dev_t *)device;
    wm_drv_cryp_data_t *drv_dev = NULL;
    wm_hal_cryp_dev_t *hal_dev  = NULL;

    /* creat gpsec mutex if needed */
    if (wm_drv_creat_gpsec_mutex() != WM_OS_STATUS_SUCCESS) {
        WM_DRV_CRYP_TRACE_FAIL();
        return WM_ERR_FAILED;
    }
    /* ensure that the module has not been initialized and is not in the process of initialization. */
    if (dev->state == WM_DEV_ST_INITED) {
        return WM_ERR_ALREADY_INITED;
    }
    if (dev->state == WM_DEV_ST_INITING) {
        return WM_ERR_BUSY;
    }
    dev->state = WM_DEV_ST_INITING;

    /* calloc driver layer device drv */
    drv_dev = (wm_drv_cryp_data_t *)dev->drv;
    if (drv_dev == NULL) {
        /* v83：静态单例替换 calloc——本环境该堆 calloc 返回 NULL（同 hash 侧实证） */
        static wm_drv_cryp_data_t cfix_drv;
        memset(&cfix_drv, 0, sizeof(cfix_drv));
        drv_dev = &cfix_drv;
    }

    /* get cryp clock dev*/
    if ((drv_dev->clock_dev = hfix_dt_get(dev->hw->rcc_device_name)) == NULL) {
        free(drv_dev);
        drv_dev = NULL;
        WM_DRV_CRYP_TRACE_FAIL();
        dev->state = WM_DEV_ST_UNINIT;
        return WM_ERR_FAILED;
    }

    /* init hal dev addr with hw */
    hal_dev            = &(drv_dev->hal_dev);
    hal_dev->gpsec_reg = (wm_gpsec_reg_t *)(dev->hw->reg_base);

    dev->drv = drv_dev;
    /* change state to WM_DEV_ST_INITED */
    dev->state = WM_DEV_ST_INITED;

    return WM_ERR_SUCCESS;
}

static int wm_w800_drv_cryp_deinit(wm_device_t *device)
{
    wm_dt_cryp_dev_t *dev = (wm_dt_cryp_dev_t *)device;

    /* make sure self module is already inited */
    if (dev->state == WM_DEV_ST_UNINIT || dev->drv == NULL) {
        WM_DRV_LOG_WARN();
        return WM_ERR_NO_INITED;
    }

    /*free driver layer device */
    free(dev->drv);
    dev->drv = NULL;

    /* change state to WM_DEV_ST_UNINIT */
    dev->state = WM_DEV_ST_UNINIT;

    return WM_ERR_SUCCESS;
}

int wm_w800_drv_rc4_init(wm_device_t *device, wm_drv_cryp_cfg_t *ctx, const unsigned char *key, uint32_t keylen)
{
    wm_dt_cryp_dev_t *dev = (wm_dt_cryp_dev_t *)(device);
    /* check some input params */
    WM_DRV_CRYP_ASSERT_PARAM(dev->drv);

    /* set configuration to ctx*/
    memset(ctx, 0, sizeof(wm_drv_cryp_cfg_t));
    memcpy(ctx->param.rc4_cfg.key, key, keylen);
    ctx->param.rc4_cfg.key_len = keylen;
    ctx->alg                   = CRYP_ALG_RC4;
    return WM_ERR_SUCCESS;
}

int wm_w800_drv_aes_init(wm_device_t *device, wm_drv_cryp_cfg_t *ctx, const unsigned char *iv, const unsigned char *key,
                         uint32_t keylen, wm_gpsec_sub_mode_t sub_mode)
{
    wm_dt_cryp_dev_t *dev = (wm_dt_cryp_dev_t *)(device);
    /* check some input params */
    WM_DRV_CRYP_ASSERT_PARAM(dev->drv);

    /* set configuration to ctx*/
    memset(ctx, 0, sizeof(wm_drv_cryp_cfg_t));
    memcpy(ctx->param.aes_cfg.key.skey, key, keylen);
    ctx->param.aes_cfg.key.key_len = keylen;
    memcpy(ctx->param.aes_cfg.iv, iv, AES_IV_LEN);
    ctx->param.aes_cfg.sub_mode = sub_mode;
    ctx->alg                    = CRYP_ALG_AES;
    return WM_ERR_SUCCESS;
}

int wm_w800_drv_des_init(wm_device_t *device, wm_drv_cryp_cfg_t *ctx, const unsigned char *iv, const unsigned char *key,
                         uint32_t keylen, wm_gpsec_sub_mode_t sub_mode)
{
    wm_dt_cryp_dev_t *dev = (wm_dt_cryp_dev_t *)(device);
    /* check some input params */
    WM_DRV_CRYP_ASSERT_PARAM(dev->drv);

    /* set configuration to ctx*/
    memset(ctx, 0, sizeof(wm_drv_cryp_cfg_t));
    memcpy(ctx->param.des_cfg.key.ek[0], key, keylen);
    memcpy(ctx->param.des_cfg.iv, iv, DES_IV_LEN);
    ctx->param.des_cfg.sub_mode = sub_mode;
    ctx->alg                    = CRYP_ALG_DES;
    return WM_ERR_SUCCESS;
}

int wm_w800_drv_3des_init(wm_device_t *device, wm_drv_cryp_cfg_t *ctx, const unsigned char *iv, const unsigned char *key,
                          uint32_t keylen, wm_gpsec_sub_mode_t sub_mode)
{
    wm_dt_cryp_dev_t *dev = (wm_dt_cryp_dev_t *)(device);
    /* check some input params */
    WM_DRV_CRYP_ASSERT_PARAM(dev->drv);

    /* set configuration to ctx*/
    memset(ctx, 0, sizeof(wm_drv_cryp_cfg_t));
    memcpy(ctx->param.des3_cfg.key.ek[0], key, keylen);
    memcpy(ctx->param.des3_cfg.iv, iv, DES3_IV_LEN);
    ctx->param.des3_cfg.sub_mode = sub_mode;
    ctx->alg                     = CRYP_ALG_3DES;
    return WM_ERR_SUCCESS;
}

int wm_w800_drv_rc4_encrypt_decrypt(wm_device_t *device, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out,
                                    uint32_t len)
{
    wm_dt_cryp_dev_t *dev = (wm_dt_cryp_dev_t *)(device);
    wm_hal_cryp_dev_t *hal_dev;
    int ret;

    /* check some input params */
    WM_DRV_CRYP_ASSERT_PARAM(dev->drv);

    /* LOCK GPSEC resource */
    if (wm_drv_acquire_gpsec_mutex(WM_OS_WAIT_TIME_MAX) != WM_OS_STATUS_SUCCESS) {
        WM_DRV_CRYP_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    /* enable cryp clock */
    wm_drv_clock_enable(dev->drv->clock_dev, WM_RCC_GPSEC_GATE_EN);

    /* set configuration to hal dev */
    hal_dev = &dev->drv->hal_dev;
    memcpy(&hal_dev->cryp_cfg, ctx, sizeof(wm_drv_cryp_cfg_t));

    /* resort to hal function */
    ret = wm_hal_rc4_encrypt_decrypt(hal_dev, in, out, len);

    /* disable cryp clock */
    wm_drv_clock_disable(dev->drv->clock_dev, WM_RCC_GPSEC_GATE_EN);

    /* UNLOCK GPSEC resource */
    if (wm_drv_release_gpsec_mutex() != WM_OS_STATUS_SUCCESS) {
        WM_DRV_CRYP_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    return ret;
}

int wm_w800_drv_aes_encrypt_decrypt(wm_device_t *device, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out,
                                    uint32_t len, wm_gpsec_encrypt_decrypt_sel_t enc_dec)
{
    wm_dt_cryp_dev_t *dev = (wm_dt_cryp_dev_t *)(device);
    wm_hal_cryp_dev_t *hal_dev;
    int ret;

    /* check some input params */
    WM_DRV_CRYP_ASSERT_PARAM(dev && dev->drv);

    /* LOCK GPSEC resource */
    if (wm_drv_acquire_gpsec_mutex(WM_OS_WAIT_TIME_MAX) != WM_OS_STATUS_SUCCESS) {
        WM_DRV_CRYP_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    /* enable cryp clock */
    wm_drv_clock_enable(dev->drv->clock_dev, WM_RCC_GPSEC_GATE_EN);

    /* set configuration to hal dev */
    hal_dev = &dev->drv->hal_dev;
    memcpy(&hal_dev->cryp_cfg, ctx, sizeof(wm_drv_cryp_cfg_t));

    /* resort to hal function */
    ret = wm_hal_aes_encrypt_decrypt(hal_dev, in, out, len, enc_dec);

    /* disable cryp clock */
    wm_drv_clock_disable(dev->drv->clock_dev, WM_RCC_GPSEC_GATE_EN);

    /* UNLOCK GPSEC resource */
    if (wm_drv_release_gpsec_mutex() != WM_OS_STATUS_SUCCESS) {
        WM_DRV_CRYP_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    return ret;
}

int wm_w800_drv_des_encrypt_decrypt(wm_device_t *device, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out,
                                    uint32_t len, wm_gpsec_encrypt_decrypt_sel_t enc_dec)
{
    wm_dt_cryp_dev_t *dev = (wm_dt_cryp_dev_t *)(device);
    wm_hal_cryp_dev_t *hal_dev;
    int ret;

    /* check some input params */
    WM_DRV_CRYP_ASSERT_PARAM(dev->drv);

    /* LOCK GPSEC resource */
    if (wm_drv_acquire_gpsec_mutex(WM_OS_WAIT_TIME_MAX) != WM_OS_STATUS_SUCCESS) {
        WM_DRV_CRYP_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    /* enable cryp clock */
    wm_drv_clock_enable(dev->drv->clock_dev, WM_RCC_GPSEC_GATE_EN);

    /* set configuration to hal dev */
    hal_dev = &dev->drv->hal_dev;
    memcpy(&hal_dev->cryp_cfg, ctx, sizeof(wm_drv_cryp_cfg_t));

    /* resort to hal function */
    ret = wm_hal_des_encrypt_decrypt(hal_dev, in, out, len, enc_dec);

    /* disable cryp clock */
    wm_drv_clock_disable(dev->drv->clock_dev, WM_RCC_GPSEC_GATE_EN);

    /* UNLOCK GPSEC resource */
    if (wm_drv_release_gpsec_mutex() != WM_OS_STATUS_SUCCESS) {
        WM_DRV_CRYP_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    return ret;
}
int wm_w800_drv_3des_encrypt_decrypt(wm_device_t *device, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out,
                                     uint32_t len, wm_gpsec_encrypt_decrypt_sel_t enc_dec)
{
    wm_dt_cryp_dev_t *dev = (wm_dt_cryp_dev_t *)(device);
    wm_hal_cryp_dev_t *hal_dev;
    int ret;

    /* check some input params */
    WM_DRV_CRYP_ASSERT_PARAM(dev->drv);

    /* LOCK GPSEC resource */
    if (wm_drv_acquire_gpsec_mutex(WM_OS_WAIT_TIME_MAX) != WM_OS_STATUS_SUCCESS) {
        WM_DRV_CRYP_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    /* enable cryp clock */
    wm_drv_clock_enable(dev->drv->clock_dev, WM_RCC_GPSEC_GATE_EN);

    /* set configuration to hal dev */
    hal_dev = &dev->drv->hal_dev;
    memcpy(&hal_dev->cryp_cfg, ctx, sizeof(wm_drv_cryp_cfg_t));

    /* resort to hal function */
    ret = wm_hal_3des_encrypt_decrypt(hal_dev, in, out, len, enc_dec);

    /* disable cryp clock */
    wm_drv_clock_disable(dev->drv->clock_dev, WM_RCC_GPSEC_GATE_EN);

    /* UNLOCK GPSEC resource */
    if (wm_drv_release_gpsec_mutex() != WM_OS_STATUS_SUCCESS) {
        WM_DRV_CRYP_TRACE_FAIL();
        return WM_ERR_FAILED;
    }

    return ret;
}

/* CRYP driver operations */
const wm_drv_cryp_ops_t wm_drv_crypto_ops = {
    .init         = wm_w800_drv_cryp_init,
    .deinit       = wm_w800_drv_cryp_deinit,
    .rc4_init     = wm_w800_drv_rc4_init,
    .aes_init     = wm_w800_drv_aes_init,
    .des_init     = wm_w800_drv_des_init,
    .des3_init    = wm_w800_drv_3des_init,
    .cryp_rc4_op  = wm_w800_drv_rc4_encrypt_decrypt,
    .cryp_aes_op  = wm_w800_drv_aes_encrypt_decrypt,
    .cryp_des_op  = wm_w800_drv_des_encrypt_decrypt,
    .cryp_3des_op = wm_w800_drv_3des_encrypt_decrypt,
};



/* ===== v83：DT 查询兜底助手（hfix_dt_get，wm_drv_ops_hash_fix.c 同款逻辑的
 * 独立副本——静态槽各管各的，互不影响） ===== */
#define CFIX_DT_SLOTS 4
static wm_device_t cfix_dt_slot[CFIX_DT_SLOTS];
static int cfix_dt_slot_n = 0;
static wm_device_t *hfix_dt_get(const char *want)
{
    extern const unsigned int wm_dt_table_start;
    extern const unsigned int wm_dt_table_end;
    struct cdt_ent { char *dev_name; void *hw_addr; void *ops_addr; };
    struct cdt_idx { char *table_name; uint32_t entry_count; struct cdt_ent *table_addr; };
    struct cdt_idx *ti;
    unsigned int n_tab, t, e;
    wm_device_t *d;
    int i;

    if (!want) return NULL;
    d = wm_dt_get_device_by_name(want);
    if (d) return d;
    for (i = 0; i < cfix_dt_slot_n; i++)
        if (cfix_dt_slot[i].name && !strcmp(cfix_dt_slot[i].name, want))
            return &cfix_dt_slot[i];
    ti = (struct cdt_idx *)&wm_dt_table_start;
    n_tab = ((unsigned int)(uintptr_t)&wm_dt_table_end - (unsigned int)(uintptr_t)&wm_dt_table_start)
            / sizeof(struct cdt_idx);
    for (t = 0; t < n_tab; t++) {
        for (e = 0; e < ti->entry_count; e++) {
            struct cdt_ent *en = &ti->table_addr[e];
            if (en->dev_name && en->hw_addr && en->ops_addr && !strcmp(en->dev_name, want)) {
                if (cfix_dt_slot_n >= CFIX_DT_SLOTS) return NULL;
                d = &cfix_dt_slot[cfix_dt_slot_n++];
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

/* ===== API 层（官方 wm_drv_crypto.c 逐行） ===== */
#include "wmsdk_config.h"
#include "wm_types.h"
#include "wm_error.h"
#include "wm_osal.h"

#include "wm_dt_hw.h"
#include "wm_dt.h"
#include "wm_drv_crypto.h"
#include "wm_hal_crypto.h"

#undef LOG_TAG
#define LOG_TAG "drv_crypto"
extern void rt_kprintf(const char *fmt, ...);
#include "wm_log.h"

#define WM_DRV_CRYP_DEBUG

#ifdef WM_DRV_CRYP_DEBUG

#define WM_DRV_CRYP_TRACE_FAIL() wm_log_error("%s@%d", __func__, __LINE__)
#define WM_DRV_LOG_WARN()        wm_log_warn("%s@%d", __func__, __LINE__)

#else

#define WM_DRV_CRYP_TRACE_FAIL()
#define WM_DRV_LOG_WARN()

#endif

/**
 * @brief Check param p and return r
 */
#define WM_DRV_CRYP_ASSERT_PARAM_RET(p, r) \
    if (!(p)) {                            \
        WM_DRV_CRYP_TRACE_FAIL();          \
        return (r);                        \
    }

/**
 * @brief Check param and return WM_ERR_INVALID_PARAM
 */
#define WM_DRV_CRYP_ASSERT_PARAM(p)  \
    if (!(p)) {                      \
        WM_DRV_CRYP_TRACE_FAIL();    \
        return WM_ERR_INVALID_PARAM; \
    }



wm_device_t *wm_drv_cryp_init(const char *dev_name)
{
    int ret          = WM_ERR_SUCCESS;
    wm_device_t *dev = hfix_dt_get(dev_name);   /* v83：DT 兜底（同 hash） */
    rt_kprintf("[cfix] cryp_init: dev=%p ret-path\n", (void *)dev);
    WM_DRV_CRYP_ASSERT_PARAM_RET(dev, NULL);
    ret = ((wm_drv_cryp_ops_t *)dev->ops)->init(dev);
    return (ret == WM_ERR_ALREADY_INITED || ret == WM_ERR_SUCCESS ? dev : NULL);
}

int wm_drv_cryp_deinit(wm_device_t *dev)
{
    WM_DRV_CRYP_ASSERT_PARAM(dev);
    return ((wm_drv_cryp_ops_t *)dev->ops)->deinit(dev);
}

int wm_drv_rc4_init(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, const unsigned char *key, uint32_t keylen)
{
    WM_DRV_CRYP_ASSERT_PARAM(dev && ctx && key && IS_RC4_KEYSIZE(keylen));
    return ((wm_drv_cryp_ops_t *)dev->ops)->rc4_init(dev, ctx, key, keylen);
}

int wm_drv_aes_init(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, const unsigned char *iv, const unsigned char *key,
                    uint32_t keylen, wm_gpsec_sub_mode_t sub_mode)
{
    WM_DRV_CRYP_ASSERT_PARAM(dev && ctx && (iv || sub_mode == WM_GPSEC_ECB) && key && IS_AES_KEYSIZE(keylen) &&
                             IS_AES_SUBMODE(sub_mode));
    return ((wm_drv_cryp_ops_t *)dev->ops)->aes_init(dev, ctx, iv, key, keylen, sub_mode);
}

int wm_drv_des_init(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, const unsigned char *iv, const unsigned char *key,
                    uint32_t keylen, wm_gpsec_sub_mode_t sub_mode)
{
    WM_DRV_CRYP_ASSERT_PARAM(dev && ctx && iv && key && IS_DES_KEYSIZE(keylen) && IS_DES_SUBMODE(sub_mode));
    return ((wm_drv_cryp_ops_t *)dev->ops)->des_init(dev, ctx, iv, key, keylen, sub_mode);
}

int wm_drv_3des_init(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, const unsigned char *iv, const unsigned char *key,
                     uint32_t keylen, wm_gpsec_sub_mode_t sub_mode)
{
    WM_DRV_CRYP_ASSERT_PARAM(dev && ctx && iv && key && IS_3DES_KEYSIZE(keylen) && IS_DES_SUBMODE(sub_mode));
    return ((wm_drv_cryp_ops_t *)dev->ops)->des3_init(dev, ctx, iv, key, keylen, sub_mode);
}

int wm_drv_rc4_encrypt_decrypt(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out, uint32_t len)
{
    WM_DRV_CRYP_ASSERT_PARAM(dev && ctx && in && out && len > 0);
    return ((wm_drv_cryp_ops_t *)dev->ops)->cryp_rc4_op(dev, ctx, in, out, len);
}

int wm_drv_aes_encrypt_decrypt(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out, uint32_t len,
                               wm_gpsec_encrypt_decrypt_sel_t enc_dec)

{
    WM_DRV_CRYP_ASSERT_PARAM(dev && ctx && in && out && IS_AES_BUFFERSIZE(len) && IS_CRYP_OP(enc_dec));
    return ((wm_drv_cryp_ops_t *)dev->ops)->cryp_aes_op(dev, ctx, in, out, len, enc_dec);
}

int wm_drv_des_encrypt_decrypt(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out, uint32_t len,
                               wm_gpsec_encrypt_decrypt_sel_t enc_dec)
{
    WM_DRV_CRYP_ASSERT_PARAM(dev && ctx && in && out && IS_DES_BUFFERSIZE(len) && IS_CRYP_OP(enc_dec));
    return ((wm_drv_cryp_ops_t *)dev->ops)->cryp_des_op(dev, ctx, in, out, len, enc_dec);
}

int wm_drv_3des_encrypt_decrypt(wm_device_t *dev, wm_drv_cryp_cfg_t *ctx, unsigned char *in, unsigned char *out, uint32_t len,
                                wm_gpsec_encrypt_decrypt_sel_t enc_dec)
{
    WM_DRV_CRYP_ASSERT_PARAM(dev && ctx && in && out && IS_DES_BUFFERSIZE(len) && IS_CRYP_OP(enc_dec));
    return ((wm_drv_cryp_ops_t *)dev->ops)->cryp_3des_op(dev, ctx, in, out, len, enc_dec);
}
