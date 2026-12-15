/* eapol_hook.c —— WPA2 4-way 卡死观测（2026-12-18）
 *
 * 背景：reason 15（WM_WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT）——关联成功、
 * 握手没完成。EAPOL 全链在预编译 blob（libmacsw/libwpa_supplicant）里，
 * 源码不可改、也无法插打印。用链接器 --wrap 做无侵入观测：
 * 所有对该符号的引用改指 __wrap_，__wrap_ 打一行日志后转调 __real_，
 * 不改变执行路径/次数/副作用（纯旁路观测）。
 *
 * 钩取的 4 个点（按消息流向）：
 *   1. wm_wifi_drv_sta_eapol_event_cb_register —— l2_packet_init 注册
 *      STA EAPOL 收包回调的时刻（cb/arg 实参）
 *   2. wpa_supplicant_rx_eapol  —— 驱动把 EAPOL 帧递给 wpas 层
 *   3. wpa_sm_rx_eapol          —— wpas 把 EAPOL-Key 递给 wpa SM
 *   4. wpa_eapol_key_send       —— wpa SM 发 EAPOL-Key（msg2/msg4 出口）
 *
 * 观测打印统一走 rt_kprintf（低频，每轮连接仅几帧，无洪水风险）。
 */
#include <string.h>

extern int rt_kprintf(const char *fmt, ...);

/* ============ 1. 注册点 ============ */
extern void __real_wm_wifi_drv_sta_eapol_event_cb_register(void *cb, void *arg);
void __wrap_wm_wifi_drv_sta_eapol_event_cb_register(void *cb, void *arg)
{
    rt_kprintf("[eh] eapol_cb_register cb=%p arg=%p\r\n", cb, arg);
    __real_wm_wifi_drv_sta_eapol_event_cb_register(cb, arg);
}

/* ============ 2. wpas 收包 ============ */
extern void __real_wpa_supplicant_rx_eapol(void *ctx, const unsigned char *src_addr,
                                          const unsigned char *buf, unsigned int len);
void __wrap_wpa_supplicant_rx_eapol(void *ctx, const unsigned char *src_addr,
                                   const unsigned char *buf, unsigned int len)
{
    rt_kprintf("[eh] wpas_rx_eapol ctx=%p len=%u type=%02x\r\n",
               ctx, (unsigned)len, (len > 5) ? buf[5] : 0);
    __real_wpa_supplicant_rx_eapol(ctx, src_addr, buf, len);
}

/* ============ 3. wpa SM 收包 ============ */
extern int __real_wpa_sm_rx_eapol(void *sm, const unsigned char *src_addr,
                                  const unsigned char *buf, unsigned int len);
int __wrap_wpa_sm_rx_eapol(void *sm, const unsigned char *src_addr,
                          const unsigned char *buf, unsigned int len)
{
    int r;
    rt_kprintf("[eh] sm_rx_eapol sm=%p len=%u type=%02x replay=%02x%02x%02x%02x\r\n",
               sm, (unsigned)len, (len > 5) ? buf[5] : 0,
               (len > 13) ? buf[9] : 0, (len > 14) ? buf[10] : 0,
               (len > 15) ? buf[11] : 0, (len > 16) ? buf[12] : 0);
    r = __real_wpa_sm_rx_eapol(sm, src_addr, buf, len);
    rt_kprintf("[eh] sm_rx_eapol ret=%d\r\n", r);
    return r;
}

/* ============ 4. wpa SM 发包 ============ */
extern int __real_wpa_eapol_key_send(void *sm, void *ptk, int ver,
                                     const unsigned char *dest, unsigned short proto,
                                     unsigned char *msg, unsigned int msg_len,
                                     unsigned char *key_mic);
int __wrap_wpa_eapol_key_send(void *sm, void *ptk, int ver,
                             const unsigned char *dest, unsigned short proto,
                             unsigned char *msg, unsigned int msg_len,
                             unsigned char *key_mic)
{
    int r;
    rt_kprintf("[eh] sm_send sm=%p ver=%d type=%02x len=%u\r\n",
               sm, ver, (msg_len > 5) ? msg[5] : 0, (unsigned)msg_len);
    r = __real_wpa_eapol_key_send(sm, ptk, ver, dest, proto, msg, msg_len, key_mic);
    rt_kprintf("[eh] sm_send ret=%d\r\n", r);
    return r;
}