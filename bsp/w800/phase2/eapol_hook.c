/* eapol_hook.c —— PMK 强制注入（wpa_sm_set_pmk wrap）
 *
 * 【reason 15 根因实锤链】（2026-12-15 深夜，v147~v159 逐层剥离）：
 *   WPA2 4-way 超时的根因是【blob 把错误的 PMK 注进了 wpa_sm】：
 *   1. EAPOL 收/发全链正常（v147c 钩子实锤：msg1 收、msg2 发、
 *      tls_wl_if_send_eapol ret=0——链路层毫无问题）；
 *   2. HMAC-SHA1 算法本体逐字节正确（v148：RFC2202/长 key/100B data/
 *      多段 vec2·vec3 用例与主机 Python 逐字节一致）；
 *   3. blob 的 pbkdf2_sha1 单跑也正确（v156 pmktest：与主机逐字节一致）；
 *   4. 但 wpa_config_update_psk → wpa_supplicant_set_suites →
 *      wpa_sm_set_pmk 这条配置链，实际注入 SM 的是垃圾常量
 *      （多 boot 恒定 36 8e c6 47...，既非正确 PMK 4f935cb8...，
 *      也非任何常见口令的 PBKDF2；且同函数内算出的 psk 每次随机）
 *      ⇒ 预编译 blob（libwpa_supplicant.a）的 wpa_ssid->psk 管道坏。
 *
 * 【修复】：本 wrap 在 wpa_sm_set_pmk 入口，用固件自带的（已验证正确的）
 *   pbkdf2_sha1 按 shell 传入凭据（smoke_entry 的 g_conn_ssid/g_conn_pwd）
 *   预算好的 PMK 强制替换进去。
 *   预算时机 = smoke_entry 连接前一次算完（v158 教训：绝不能放进 set_pmk
 *   热点——PBKDF2 单次约 2 秒 CPU，连接风暴期每轮都跑必被 WDT 咬死）。
 *
 * 【实测】（v159/v160）：msg1→msg2→msg3→msg4 全过，
 *   "wm_nm_core: SSIDA is connected" + DHCP 192.168.210.51 —— WiFi 全通。
 */
#include <string.h>

/* 实验/功能开关：smoke_entry 预算成功后置 1；0 = 原样透传（不干预） */
int g_force_pmk = 0;
unsigned char g_forced_pmk[32];

void __real_wpa_sm_set_pmk(void *sm, const unsigned char *pmk, unsigned int pmk_len);

void __wrap_wpa_sm_set_pmk(void *sm, const unsigned char *pmk, unsigned int pmk_len)
{
    if (g_force_pmk) {
        /* 零成本替换：直接改指针，不动原缓冲（PBKDF2 已连接前预算完） */
        pmk = g_forced_pmk;
        pmk_len = 32;
    }
    __real_wpa_sm_set_pmk(sm, pmk, pmk_len);
}