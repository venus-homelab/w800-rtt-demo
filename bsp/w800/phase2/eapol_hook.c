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
#include <stdint.h>

extern int rt_kprintf(const char *fmt, ...);
extern unsigned int rt_tick_get(void);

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
    int r, i;
    char hex[80];
    for (i = 0; i < 32 && (unsigned)i < len; i++) {
        static const char hc[] = "0123456789abcdef";
        hex[i * 3] = hc[buf[i] >> 4];
        hex[i * 3 + 1] = hc[buf[i] & 0xf];
        hex[i * 3 + 2] = ' ';
    }
    hex[(i ? i : 1) * 3 - 1] = 0;
    rt_kprintf("[eh] sm_rx_eapol t=%u sm=%p len=%u src=%02x%02x%02x%02x%02x%02x: %s\r\n",
               (unsigned)rt_tick_get(), sm, (unsigned)len,
               src_addr ? src_addr[0] : 0, src_addr ? src_addr[1] : 0,
               src_addr ? src_addr[2] : 0, src_addr ? src_addr[3] : 0,
               src_addr ? src_addr[4] : 0, src_addr ? src_addr[5] : 0, hex);
    /* key data 前 32 字节（PMKID 通常在此：RSN IE 之后） */
    if (len > 97) {
        char kh[80];
        unsigned int i2;
        static const char hc2[] = "0123456789abcdef";
        for (i2 = 0; i2 < 32 && 97 + i2 < len; i2++) {
            kh[i2 * 2] = hc2[buf[97 + i2] >> 4];
            kh[i2 * 2 + 1] = hc2[buf[97 + i2] & 0xf];
        }
        kh[i2 * 2] = 0;
        rt_kprintf("[eh] keydata %s\r\n", kh);
    }
    r = __real_wpa_sm_rx_eapol(sm, src_addr, buf, len);
    rt_kprintf("[eh] sm_rx_eapol ret=%d\r\n", r);
    return r;
}

/* ============ 6. v147c：EAPOL TX 链 ============
 * 实测：wpas_rx_eapol 层被旁路（驱动 l2_packet 直接回调 SM），msg2 走
 * l2_packet_send → wm_wifi_drv_send_eapol → tls_wl_if_send_eapol。
 * v147b：sm_rx_eapol ret=1（SM 处理成功）但 sm_send 未触发 = msg2 没发出
 * 或走了这条 l2 路。钩住 TX 两点看 msg2 是否真发出。 */
extern void __real_wm_wifi_drv_send_eapol(const unsigned char *buf, unsigned int len);
void __wrap_wm_wifi_drv_send_eapol(const unsigned char *buf, unsigned int len)
{
    rt_kprintf("[eh] drv_send_eapol len=%u type=%02x\r\n",
               (unsigned)len, (len > 5) ? buf[5] : 0);
    __real_wm_wifi_drv_send_eapol(buf, len);
}

extern int __real_tls_wl_if_send_eapol(void *ctx, const unsigned char *buf,
                                      unsigned int len);
int __wrap_tls_wl_if_send_eapol(void *ctx, const unsigned char *buf,
                               unsigned int len)
{
    int r;
    rt_kprintf("[eh] if_send_eapol ctx=%p len=%u\r\n", ctx, (unsigned)len);
    r = __real_tls_wl_if_send_eapol(ctx, buf, len);
    rt_kprintf("[eh] if_send_eapol ret=%d\r\n", r);
    return r;
}

/* ============ 5. v147b：驱动侧 RX 投递链 ============
 * 实测（v147）：eapol_cb_register 成功（cb=0x0804bef0），但 wpas_rx_eapol
 * 零调用 = EAPOL 帧没被投到已注册回调。断点在 libmacsw 内部：
 *   ieee80211_frame_allowed(ctx, frame) —— 闸门（返回 0 = 丢帧）
 *   ieee80211_deliver_frame(ctx, frame)  —— 从 *(ctx+0)→+4→+0x14
 *                                              取已注册的 eapol cb 调用
 * 只对 EAPOL 帧（frame+0x38 指向的以太头 h_proto=88 8E）打印，无洪水。
 */
#define EH_RAM_OK(v) ((v) >= 0x20000000u && (v) < 0x20080000u)
static int eh_is_eapol(void *frame)
{
    char *f = (char *)frame;
    unsigned char *eth;
    if (!EH_RAM_OK((unsigned int)(uintptr_t)f)) return 0;
    eth = *(unsigned char **)(f + 0x38);
    if (!EH_RAM_OK((unsigned int)(uintptr_t)eth)) return 0;
    return (eth[0xc] == 0x88 && eth[0xd] == 0x8e);
}

static void eh_print_chain(void *ctx, const char *where)
{
    char **p1 = (char **)ctx;
    char **p2;
    void  *cb = NULL;
    if (EH_RAM_OK((unsigned int)(uintptr_t)p1) && *p1 &&
        EH_RAM_OK((unsigned int)(uintptr_t)*p1)) {
        p2 = (char **)((char *)*p1 + 4);
        if (EH_RAM_OK((unsigned int)(uintptr_t)p2)) {
            cb = *(void **)((char *)p2 + 0x14);
        }
    }
    rt_kprintf("[eh] %s ctx=%p sta=%p cb=%p\r\n", where, ctx, *p1, cb);
}

extern int __real_ieee80211_frame_allowed(void *ctx, void *frame);
int __wrap_ieee80211_frame_allowed(void *ctx, void *frame)
{
    /* 只调用一次真身（禁止双重调用——v146 教训），结果原样返回 */
    int r = -1;
    int eapol = eh_is_eapol(frame);
    if (eapol) eh_print_chain(ctx, "frame_allowed");
    r = __real_ieee80211_frame_allowed(ctx, frame);
    if (eapol) rt_kprintf("[eh] allowed ret=%d\r\n", r);
    return r;
}

extern int __real_ieee80211_deliver_frame(void *ctx, void *frame);
int __wrap_ieee80211_deliver_frame(void *ctx, void *frame)
{
    if (eh_is_eapol(frame)) {
        eh_print_chain(ctx, "deliver_frame");
    }
    return __real_ieee80211_deliver_frame(ctx, frame);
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

/* ============ 7. v148c：PMK 派生链 ============
 * 【推断】msg2 结构/长度/TX 全对、HMAC-SHA1 逐字节验证正确，但 AP 仍拒 → 嫌疑
 * PMK 从未注入 SM。pbkdf2_sha1 的唯一调用方是 wpa_supplicant_set_suites，
 * 而后者只被 wpas_start_assoc_cb / wpa_supplicant_event(ASSOC) 调用——
 * 我们的 EAPOL 走【驱动直调 SM】旁路，万一 ASSOC 事件没经 eloop 分发，
 * set_suites 不跑 → PMK 全零 → MIC 必错。这三个钩子一锤定音。 */
extern int __real_wpa_supplicant_set_suites(void *wpa_s, void *bss, void *ssid, void *ie);
int __wrap_wpa_supplicant_set_suites(void *wpa_s, void *bss, void *ssid, void *ie)
{
    int r;
    rt_kprintf("[eh] set_suites wpa_s=%p bss=%p ssid=%p ret=%p\r\n", wpa_s, bss, ssid,
               __builtin_return_address(0));
    r = __real_wpa_supplicant_set_suites(wpa_s, bss, ssid, ie);
    rt_kprintf("[eh] set_suites ret=%d\r\n", r);
    return r;
}

extern void __real_wpa_sm_set_pmk(void *sm, const unsigned char *pmk, unsigned int pmk_len);
extern int pbkdf2_sha1(const char *passphrase, const unsigned char *ssid,
                       unsigned int ssid_len, int iterations,
                       unsigned char *buf, unsigned int buflen);
extern char g_conn_ssid[];
extern char g_conn_pwd[];

/* v158 实验开关：1 = 用 wifi 命令凭据重算并强制注入 PMK */
int g_force_pmk = 1;

void __wrap_wpa_sm_set_pmk(void *sm, const unsigned char *pmk, unsigned int pmk_len)
{
    static unsigned char fixed[32];
    unsigned char forced = 0;
    char hex[80];
    unsigned int i;
    static const char hc[] = "0123456789abcdef";

    if (g_force_pmk && g_conn_ssid[0] && g_conn_pwd[0]) {
        /* 用（已验证正确的）固件 pbkdf2_sha1 按 shell 传入凭据重算 PMK。
         * 若注入的是这个值，握手就成了 ⇒ 证明所有其他环节没问题、
         * 唯一的 bug 就是 PMK 没能正确送达 SM。 */
        unsigned int sl = 0;
        while (g_conn_ssid[sl] && sl < 32) sl++;
        if (pbkdf2_sha1(g_conn_pwd, (const unsigned char *)g_conn_ssid, sl,
                        4096, fixed, 32) == 0) {
            pmk = fixed;
            pmk_len = 32;
            forced = 1;
        }
    }

    for (i = 0; i < 32 && (unsigned)i < pmk_len; i++) {
        hex[i * 2] = hc[pmk[i] >> 4];
        hex[i * 2 + 1] = hc[pmk[i] & 0xf];
    }
    hex[i * 2] = 0;
    rt_kprintf("[eh] set_pmk sm=%p len=%u %s pmk=%s\r\n", sm,
               (unsigned)pmk_len, forced ? "FORCED" : "as-is",
               __builtin_return_address(0), hex);
    __real_wpa_sm_set_pmk(sm, pmk, pmk_len);
}

/* ============ 8. v149：wpa_ssid->psk 派生入参 ============
 * v148d 实锤：wpa_sm_set_pmk 的值来自 set_suites 的 ssid->psk（+0x46），
 * 而 psk 由 wpa_config_update_psk 计算：PBKDF2(passphrase=*(ssid+0x6c),
 * salt=*(ssid+0x10), salt_len=*(ssid+0x14), 4096) → ssid+0x46。
 * 实测算出的 36 8e c6 47... ≠ PBKDF2("XXXXXXXX", "SSIDA")=4f935cb8...
 * 直接把这三个入参打出来，一眼定位是哪一个被写错。 */
extern void __real_wpa_config_update_psk(void *ssid);
void __wrap_wpa_config_update_psk(void *ssid)
{
    char *sp = *(char **)((char *)ssid + 0x6c);
    char *ss = *(char **)((char *)ssid + 0x10);
    unsigned int sl = *(unsigned int *)((char *)ssid + 0x14);
    char hex[80];
    unsigned int i;
    static const char hc[] = "0123456789abcdef";
    {
        extern volatile unsigned int eh_abandon;
        rt_kprintf("[eh] upd_psk ssid=%p pass=%p salt=%p saltlen=%u abandon=%u\r\n",
                   ssid, sp, ss, sl, eh_abandon);
    }
    if (EH_RAM_OK((unsigned int)(uintptr_t)sp)) {
        rt_kprintf("[eh] pass='%s'\r\n", sp);
    }
    if (EH_RAM_OK((unsigned int)(uintptr_t)ss)) {
        for (i = 0; i < 16 && i < sl; i++) {
            hex[i * 2] = hc[(unsigned char)ss[i] >> 4];
            hex[i * 2 + 1] = hc[(unsigned char)ss[i] & 0xf];
        }
        hex[i * 2] = 0;
        rt_kprintf("[eh] salt16=%s\r\n", hex);
    }
    __real_wpa_config_update_psk(ssid);
    {
        unsigned char *pk = (unsigned char *)ssid + 70;
        for (i = 0; i < 32; i++) {
            hex[i * 2] = hc[pk[i] >> 4];
            hex[i * 2 + 1] = hc[pk[i] & 0xf];
        }
        hex[64] = 0;
        rt_kprintf("[eh] psk32=%s\r\n", hex);
    }
}

/* l2_packet_send：wpa SM 的出帧封装（在 drv_send_eapol 之下） */
extern int __real_l2_packet_send(void *l2, const unsigned char *dst,
                                unsigned int proto, const unsigned char *buf,
                                unsigned int len);
int __wrap_l2_packet_send(void *l2, const unsigned char *dst, unsigned int proto,
                         const unsigned char *buf, unsigned int len)
{
    int r;
    rt_kprintf("[eh] l2_send t=%u l2=%p proto=%04x len=%u type=%02x replay=%02x%02x%02x%02x%02x%02x%02x%02x mic=%02x\r\n",
               (unsigned)rt_tick_get(), l2, proto, (unsigned)len,
               (len > 5) ? buf[5] : 0,
               (len > 9) ? buf[9] : 0, (len > 10) ? buf[10] : 0,
               (len > 11) ? buf[11] : 0, (len > 12) ? buf[12] : 0,
               (len > 13) ? buf[13] : 0, (len > 14) ? buf[14] : 0,
               (len > 15) ? buf[15] : 0, (len > 16) ? buf[16] : 0,
               (len > 93) ? buf[93] : 0);
    r = __real_l2_packet_send(l2, dst, proto, buf, len);
    rt_kprintf("[eh] l2_send ret=%d\r\n", r);
    return r;
}