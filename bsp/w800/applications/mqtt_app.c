/* mqtt_app.c —— MQTT 探针(mqttc) + 常驻订阅/遥测线程(mqttctl) + 启动自连
 * v253 自 main.c 拆出（main.c 只留命令分发/LED/WDT 看守）。
 * 依赖：boot_trace(bt_str/bt_num)、led_set_mode(g_led_mode, main.c)、
 * smoke_entry(autostart 连接)、g_hb_seq(wm_osal)。 */
#include <rtthread.h>
#include "build_version.h"   /* RTT_VER_STR（v214 版本上报） */

/* v254-fix：WIFI_CFG_PRESENT 探测——v254 拆分时 autostart 段搬来本文件，
 * 但定义在 main.c 顶部的 __has_include 块没跟过来 → 独立编译单元里
 * 未定义=0，autostart 整段被预处理器剔除（OTA 后 WiFi 不自连的根因）。 */
#if defined(__has_include)
#  if __has_include("wifi_config.h")
#    include "wifi_config.h"
#    define WIFI_CFG_PRESENT 1
#  endif
#endif

extern void bt_str(const char *s);
extern void bt_num(unsigned int v);
extern volatile unsigned int g_hb_seq;
extern volatile unsigned char g_ota_busy;   /* main.c：OTA 传输期置 1，遥测静默 */
extern volatile unsigned char g_hb_ota;     /* wm_osal：喂狗心跳之一 */
extern void led_set_mode(unsigned int m);
extern volatile unsigned int g_led_mode;
extern void smoke_entry(const char *ssid, const char *pwd);
extern int wm_nm_get_wifi_station_state(void);

char g_mqttc_ip[24];
int  g_mqttc_port = 1883;
static volatile unsigned char g_mqttc_busy = 0;

static void mqttc_thread_entry(void *arg)
{
    extern int socket(int, int, int);
    extern int connect(int, const void *, unsigned int);
    extern long send(int, const void *, unsigned long, int);
    extern long recv(int, void *, unsigned long, int);
    extern int close(int);
    unsigned char seg[4]; int si = 0; unsigned cur = 0;
    unsigned int ipaddr;
    unsigned char sa[16];
    unsigned char conn[20] = {0x10, 0x10, 0, 4, 'M','Q','T','T', 4, 2, 0, 0x3C,
                              0, 4, 'w','8','0','0'};
    /* v172：PUBLISH 带 RETAIN（固定头 0x31=QoS0|RETAIN）——broker 留存最后
     * 一条，宿主机随时 mosquitto_sub 都能查到（设备不稳也不怕错过）。 */
    unsigned char pub[20] = {0x31, 0, 0, 9, 'w','8','0','0','/','t','e','s','t'};
    unsigned char rx[32];
    int fd, spin, r;
    long got;

    for (const char *q = g_mqttc_ip; ; q++) {
        if (*q >= '0' && *q <= '9') cur = cur*10 + (*q - '0');
        if (*q == '.' || *q == 0) { seg[si++] = (unsigned char)cur; cur = 0; if (si == 4 || *q == 0) break; }
    }
    ipaddr = ((unsigned)seg[0]) | ((unsigned)seg[1] << 8) | ((unsigned)seg[2] << 16) | ((unsigned)seg[3] << 24);

    bt_mark('M');
    fd = socket(2, 1, 0);
    if (fd < 0) { bt_str("[mqttc] socket FAIL\r\n"); g_mqttc_busy = 0; bt_mark('Z'); return; }
    rt_memset(sa, 0, sizeof(sa));
    sa[1] = 2;
    sa[2] = (unsigned char)(g_mqttc_port >> 8); sa[3] = (unsigned char)(g_mqttc_port & 0xFF);
    sa[4] = (unsigned char)(ipaddr & 0xFF); sa[5] = (unsigned char)((ipaddr >> 8) & 0xFF);
    sa[6] = (unsigned char)((ipaddr >> 16) & 0xFF); sa[7] = (unsigned char)((ipaddr >> 24) & 0xFF);
    r = connect(fd, sa, 16);
    bt_str("[mqttc] connect r="); bt_num((unsigned)((r == 0) ? 0 : -r)); bt_str("\r\n");
    if (r != 0) { bt_str("[mqttc] connect FAIL\r\n"); close(fd); g_mqttc_busy = 0; bt_mark('Z'); return; }

    /* 小包 send（18B CONNECT / 2+16B PUBLISH）不会阻塞；recv 带 ~2s 轮询上限 */
    send(fd, conn, 18, 0);
    bt_str("[mqttc] CONNECT sent\r\n");
    got = -1;
    for (spin = 0; spin < 200; spin++) {           /* 200×10ms = 2s */
        got = recv(fd, rx, sizeof(rx), 1 /*MSG_DONTWAIT*/);
        if (got >= 0) break;
        rt_thread_mdelay(10);
    }
    if (got < 4) { bt_str("[mqttc] no CONNACK\r\n"); }
    else {
        bt_str("[mqttc] CONNACK type="); bt_hex(rx[0] & 0xFF);
        bt_str(" rc="); bt_num(rx[3]); bt_str("\r\n");
        if (rx[0] == 0x20 && rx[3] == 0) {
            pub[13] = 'h'; pub[14] = 'e'; pub[15] = 'l'; pub[16] = 'l'; pub[17] = 'o';
            pub[1] = 16;                              /* rem len: 2+9+5 */
            send(fd, pub, 18, 0);
            bt_str("[mqttc] PUBLISH sent (w800/test = hello)\r\n");
            for (spin = 0; spin < 50; spin++) {        /* 0.5s 看回包 */
                got = recv(fd, rx, sizeof(rx), 1);
                if (got >= 0) { bt_str("[mqttc] rx "); bt_num((unsigned)got);
                                bt_str("B type="); bt_hex(rx[0] & 0xFF); bt_str("\r\n"); break; }
                rt_thread_mdelay(10);
            }
        }
    }
    { unsigned char disc[2] = {0xE0, 0x00}; send(fd, disc, 2, 0); }
    bt_str("[mqttc] done\r\n");
    close(fd);
    g_mqttc_busy = 0;
    bt_mark('Z');
}

void mqttc_start(void)   /* main.c mqttc 命令调用 */
{
    if (g_mqttc_busy) { bt_str("[mqttc] already running\r\n"); return; }
    g_mqttc_busy = 1;
    rt_thread_t tid = rt_thread_create("mqttc", mqttc_thread_entry, RT_NULL, 4096, 13, 10);
    if (tid) { rt_thread_startup(tid); }
    else { g_mqttc_busy = 0; bt_str("[mqttc] thread create FAIL\r\n"); }
}

extern long send(int, const void *, unsigned long, int);   /* v193：文件级声明（pub 辅助函数要用） */
/* ================= v193：mqtt 常驻控制+遥测线程 =================
 * 与 v171/v172 的一次性探针 mqttc 并存、互不改动：
 *   mqttc <ip> <port>  一次性探针（发完即断，验证链路用）
 *   mqtt   <ip> <port>  常驻：SUBSCRIBE w800/cmd 收 on/off/blink 控灯，
 *                       w800/state QoS0+RETAIN 每 5s 遥测，PINGREQ 20s 保活。
 * 收包解析只认固定小包（SUBACK/PINGRESP/短消息 PUBLISH），rx 缓冲 96B。
 * 关停走 g_mqtt_run=0：线程内发 DISCONNECT 自退，不依赖外部杀线程。 */
volatile unsigned char g_mqtt_run = 0;   /* main.c mqtt stop/状态 命令读写 */
unsigned int g_mqtt_ip_hex = 0;          /* v214：connect 时的网络序 IP（遥测上报） */
/* v202：mqttctl 改静态线程（对齐 led 线程模式）——v201 实测 create+8K 栈
 * 分配的线程在 socket() 内静默消失（无 FAIL 打印/无断言=PC 跑飞），
 * 先排除 rt_thread_create 堆栈分配因素。 */
static struct rt_thread mqttctl_thread;
static char mqttctl_stack[8192] __attribute__((aligned(8)));  /* v306：v305 的 16K 回滚——实锤 wpa_supplicant 24K 分配失败（v261 教训复现：16K 挤爆装配期堆）。减肥改静态化路线（mqttctl 单线程专属缓冲）。 */

static void mqtt_pub_topic(int fd, const char *topic, const char *payload, int retained)
{
    static unsigned char buf[80];   /* v306：static（同上） */
    unsigned int tlen = 0, plen = 0, rem, i = 0, k;
    while (topic[tlen]) tlen++;
    while (payload[plen]) plen++;
    rem = 2u + tlen + plen;
    if (rem + 2 > sizeof(buf)) return;                 /* 小报文铁律 */
    buf[i++] = retained ? 0x31u : 0x30u;               /* QoS0|(RETAIN) */
    buf[i++] = (unsigned char)rem;
    buf[i++] = (unsigned char)(tlen >> 8); buf[i++] = (unsigned char)(tlen & 0xFF);
    for (k = 0; k < tlen; k++) buf[i++] = (unsigned char)topic[k];
    for (k = 0; k < plen; k++) buf[i++] = (unsigned char)payload[k];
    send(fd, buf, i, 0);
}

static int mqtt_topic_is(const char *pkt, long len, const char *topic)
{
    /* 报文 layout: 0x3x remlen [topiclen_hi topiclen_lo] topic... payload...
     * 返回 1=pkt 的 topic 匹配给定字符串（remlen 限 2 字节，小报文铁律） */
    unsigned int tlen;
    if (len < 5) return 0;
    if ((pkt[0] & 0xF0) != 0x30) return 0;
    tlen = ((unsigned char)pkt[2] << 8) | (unsigned char)pkt[3];
    if (3 + 2 + tlen > (unsigned int)len) return 0;
    for (unsigned int i = 0; i < tlen; i++) if ((unsigned char)pkt[4 + i] != (unsigned char)topic[i]) return 0;
    return 1;
}

/* ---------- v215：Home Assistant 兼容层（v25 官方固件接口对齐） ----------
 * HA 面板的实体是 MQTT Discovery 注册的：
 *   discovery: homeassistant/switch/w800_neptune_led/config (RETAIN)
 *   命令:      neptune/cmd/led   payload "on"/"off"
 *   状态:      neptune/switch/led/state  payload "ON"/"OFF" (RETAIN)
 * 与调试接口 w800/cmd、w800/state 并存，互不影响。 */
static void mqtt_pub_raw(int fd, const char *topic, const char *payload, unsigned int plen, int retained)
{
    static unsigned char hdr[32];   /* v306：static（同上，mqttctl 独占） */
    unsigned int tlen = 0, i = 0, k;
    while (topic[tlen]) tlen++;
    hdr[i++] = retained ? 0x31u : 0x30u;
    { unsigned int rem = 2u + tlen + plen;
      while (rem > 127u) { hdr[i++] = (unsigned char)((rem & 0x7Fu) | 0x80u); rem >>= 7; }
      hdr[i++] = (unsigned char)rem; }
    hdr[i++] = (unsigned char)(tlen >> 8); hdr[i++] = (unsigned char)(tlen & 0xFF);
    send(fd, hdr, i, 0);
    send(fd, topic, tlen, 0);
    if (plen) send(fd, payload, plen, 0);
}

static void mqtt_ha_discovery(int fd)
{
    /* v25 官方固件同款 JSON（unique_id 不变 → HA 原实体直接复用）
     * v306：static——mqttctl 单线程独占调用链（mqttc 探针手写自己的 pub），
     * 384B 出栈（8K 栈溢出的减肥路线，替代 v305 已被实锤否决的 16K）。 */
    static char cfg[384];
    int n = snprintf(cfg, sizeof(cfg),
        "{\"name\":\"Neptune LED\",\"unique_id\":\"w800_neptune_led\","
        "\"command_topic\":\"neptune/cmd/led\","
        "\"state_topic\":\"neptune/switch/led/state\","
        "\"payload_on\":\"on\",\"payload_off\":\"off\","
        "\"state_on\":\"ON\",\"state_off\":\"OFF\",\"icon\":\"mdi:led-on\","
        "\"device\":{\"identifiers\":[\"w800_neptune\"],\"name\":\"Neptune W800\","
        "\"model\":\"HH-SLNPT10x\",\"manufacturer\":\"HOPERUN/WinnerMicro\"}}");
    if (n > 0 && n < (int)sizeof(cfg)) {
        mqtt_pub_raw(fd, "homeassistant/switch/w800_neptune_led/config", cfg, (unsigned int)n, 1);
        bt_str("[ha] discovery sent\r\n");
    }
}

static void mqtt_ha_led_state(int fd)
{
    /* LED 状态回发（v25 语义：state_on/state_off="ON"/"OFF"，RETAIN） */
    if (g_led_mode != 0u) mqtt_pub_raw(fd, "neptune/switch/led/state", "ON", 2, 1);
    else                  mqtt_pub_raw(fd, "neptune/switch/led/state", "OFF", 3, 1);
}

static void mqtt_ctrl_apply(const char *pkt, long len)
{
    /* 收到 w800/cmd 的 PUBLISH：payload = on/off/blink → 与本地 shell
     * 同一个 led_set_mode 汇点。topic 长度 8（含前 4 字节头+2 长度）。 */
    const char *pl;
    unsigned int tlen = ((unsigned char)pkt[2] << 8) | (unsigned char)pkt[3];
    if (len < 4 + tlen) return;
    pl = pkt + 4 + tlen;
    if ((unsigned int)(len - 4 - tlen) >= 2 && pl[0] == 'o' && pl[1] == 'n')  led_set_mode(1);
    else if ((unsigned int)(len - 4 - tlen) >= 3 && pl[0] == 'o' && pl[1] == 'f') led_set_mode(0);
    else if ((unsigned int)(len - 4 - tlen) >= 5 && pl[0] == 'b') led_set_mode(2);
}

static void mqtt_thread_entry(void *arg)
{
    extern int socket(int, int, int);
    extern int connect(int, const void *, unsigned int);
    extern long send(int, const void *, unsigned long, int);
    extern long recv(int, void *, unsigned long, int);
    extern int close(int);
    unsigned char seg[4]; int si = 0; unsigned cur = 0;
    unsigned int ipaddr;
    unsigned char sa[16];
    unsigned char conn[20] = {0x10, 0x10, 0, 4, 'M','Q','T','T', 4, 2, 0, 0x3C,
                              0, 4, 'w','8','0','0'};
    /* SUBSCRIBE w800/cmd QoS0：2(固定)+13 */
    unsigned char sub[15] = {0x82, 0x0D, 0, 1, 0, 8,
                             'w','8','0','0','/','c','m','d', 0x00};
    unsigned char ping[2] = {0xC0, 0x00};
    static unsigned char rx[96];   /* v306：static 出栈（mqttctl 独占） */
    static char tbuf[64];                         /* v306：static 出栈（mqttctl 独占） */
    extern unsigned int wm_heap_free_bytes(void);
    int fd, spin, r;
    long got;
    unsigned int tick_last_pub = 0, tick_last_ping = 0, now;
    unsigned int reconnect = 0;                       /* v212：recv 连续失败计数 */

    for (const char *q = g_mqttc_ip; ; q++) {
        if (*q >= '0' && *q <= '9') cur = cur*10 + (*q - '0');
        if (*q == '.' || *q == 0) { seg[si++] = (unsigned char)cur; cur = 0; if (si == 4 || *q == 0) break; }
    }
    ipaddr = ((unsigned)seg[0]) | ((unsigned)seg[1] << 8) | ((unsigned)seg[2] << 16) | ((unsigned)seg[3] << 24);

    bt_str("[m1]");                               /* v198：线程进入标记 */
    fd = socket(2, 1, 0);
    if (fd < 0) { bt_str("[mqtt] socket FAIL\r\n"); g_mqtt_run = 0; return; }
    bt_str("[m2]");                               /* v198：socket OK */
    rt_memset(sa, 0, sizeof(sa));
    sa[1] = 2;
    sa[2] = (unsigned char)(g_mqttc_port >> 8); sa[3] = (unsigned char)(g_mqttc_port & 0xFF);
    sa[4] = (unsigned char)(ipaddr & 0xFF); sa[5] = (unsigned char)((ipaddr >> 8) & 0xFF);
    sa[6] = (unsigned char)((ipaddr >> 16) & 0xFF); sa[7] = (unsigned char)((ipaddr >> 24) & 0xFF);
    r = connect(fd, sa, 16);
    bt_str("[m3]");                               /* v198：connect 返回 */
    if (r != 0) { bt_str("[mqtt] connect FAIL r="); bt_num((unsigned)(-r)); bt_str("\r\n");
                  close(fd); g_mqtt_run = 0; return; }
    g_mqtt_ip_hex = ipaddr;                       /* v214：遥测上报用 */
    send(fd, conn, 18, 0);
    bt_str("[m4]");                               /* v198：CONNECT 已发 */
    /* v213b：SO_RCVTIMEO 提前到 m5 之前——m5 的 MSG_DONTWAIT 循环同款
     * pbuf 未消费 bug（v211 实锤），hotspot 实测主循环首条 recv 把
     * CONNACK+SUBACK 拼成 9B 重读。阻塞+超时让 m5 也走标准消费路径。 */
    {
        extern int setsockopt(int, int, int, const void *, unsigned int);
        int tv = 100;
        setsockopt(fd, 0xFFFF /*SOL_SOCKET*/, 0x1006 /*SO_RCVTIMEO*/, &tv, sizeof(tv));
    }
    for (spin = 0; spin < 200; spin++) {               /* 2s 等 CONNACK */
        got = recv(fd, rx, sizeof(rx), 0);
        if (got >= 0) break;
        rt_thread_mdelay(10);
    }
    bt_str("[m5]");                               /* v198：CONNACK 等待结束 */
    if (got < 4 || rx[0] != 0x20 || rx[3] != 0) {
        bt_str("[mqtt] CONNACK FAIL\r\n"); close(fd); g_mqtt_run = 0; return;
    }
    send(fd, sub, sizeof(sub), 0);
    { /* v215：HA 面板命令通道（第二条 SUBSCRIBE） */
        unsigned char sub2[22] = {0x82, 0x14, 0, 2, 0, 15,
                                  'n','e','p','t','u','n','e','/','c','m','d','/','l','e','d', 0x00};
        send(fd, sub2, sizeof(sub2), 0);
    }
    mqtt_ha_discovery(fd);                                       /* v215：HA 发现 */
    mqtt_ha_led_state(fd);                                       /* v215：初始状态 */
    mqtt_pub_topic(fd, "w800/ver", RTT_VER_STR, 1 /*RETAIN*/);  /* v214：版本上报 */
    bt_str("[m6]\r\n");                           /* v198：SUBSCRIBE 已发 */
    bt_str("[mqtt] online (sub w800/cmd, telemetry w800/state)\r\n");
    bt_str("[m7]\r\n");                           /* v198：进入主循环 */
    /* v212：SO_RCVTIMEO 阻塞 recv 替代 MSG_DONTWAIT 轮询（MSG_DONTWAIT
     * 路径重复返回同一条报文：broker 51B vs 设备 recv 18KB 实锤）。
     * v213b：setsockopt 已提前到 m5 之前（超时 100ms，主循环在此改写）。 */
    {
        extern int setsockopt(int, int, int, const void *, unsigned int);
        int tv = 1000;                                    /* ms：主循环读周期 */
        setsockopt(fd, 0xFFFF /*SOL_SOCKET*/, 0x1006 /*SO_RCVTIMEO*/, &tv, sizeof(tv));
    }
    while (g_mqtt_run) {
        got = recv(fd, rx, sizeof(rx), 0);
        if (got > 0) {
            /* v203/v212：recv 观测——报文类型（SUBACK=0x90/PUBLISH=0x30/
             * PINGRESP=0xD0），验证订阅与命令到达 */
            { extern void bt_str(const char *s); extern void bt_hex(unsigned int v);
              extern void bt_num(unsigned int v);
              bt_str("[m8] t="); bt_hex(rx[0] & 0xFF);
              bt_str(" len="); bt_num((unsigned)got); bt_str("\r\n"); }
            if (mqtt_topic_is((const char *)rx, got, "w800/cmd") ||
                mqtt_topic_is((const char *)rx, got, "neptune/cmd/led")) {   /* v215：HA 面板同款 */
                mqtt_ctrl_apply((const char *)rx, got);
                bt_str("[mqtt] cmd applied, mode="); bt_num(g_led_mode); bt_str("\r\n");
                mqtt_ha_led_state(fd);                                    /* v215：状态回发 */
            }
        } else if (got < 0) {
            /* v212：负返回=超时(继续循环)/错误——错误连续计数由外层处理 */
            reconnect++;
            if (reconnect > 60) break;                    /* ~60s 无数据：连接判死，重连 */
            continue;
        } else {
            break;                                        /* got==0：对端关闭 */
        }
        reconnect = 0;                                    /* 成功收到数据：清判死计数 */
        now = rt_tick_get();
        if (now - tick_last_pub >= 5000u) {
            tick_last_pub = now;
            tbuf[0] = 0;
            /* v214：完整上报 led/up(s)/ip(hex)/heap free —— 手写拼装。
             * 样例: led=1 up=123 ip=a61fa8c0 hf=234567 */
            {
                unsigned int v;
                char *o = tbuf;
                o[0]='l';o[1]='e';o[2]='d';o[3]='=';o+=4;
                v = g_led_mode; o[0]=(char)('0'+v); o += 1;
                o[0]=' ';o[1]='u';o[2]='p';o[3]='=';o+=4;
                v = now / 100u;                       /* tick→秒 */
                { char tmp[10]; int n=0;
                  while (v) { tmp[n++]=(char)('0'+v%10); v/=10; }
                  while (n) *o++ = tmp[--n]; }
                o[0]=' ';o[1]='i';o[2]='p';o[3]='=';o+=4;
                /* v216：实时查【设备自身】IP（v214 误存了 broker 目标地址）。
                 * netif 链同 netinfo_probe：wm_netif_get_netif(0)+wrap[1] */
                {
                    extern void *wm_netif_get_netif(int type);
                    extern int wm_net_stack_get_ip(void *netif, void *ip, void *mask, void *gw);
                    void *nf = wm_netif_get_netif(0);
                    unsigned int ipq = 0;
                    if (nf) {
                        void *lwn = ((void **)nf)[1];
                        if (lwn) wm_net_stack_get_ip(lwn, &ipq, &v, &v);
                    }
                    if (ipq == 0) ipq = g_mqtt_ip_hex;   /* 查不到退 broker 地址占位 */
                    v = ipq;
                }
                { static const char hx[] = "0123456789abcdef";
                  int i4;
                  for (i4 = 0; i4 < 4; i4++) {        /* 网络序按字节打 */
                      unsigned char b = (unsigned char)(v >> ((3-i4)*8));
                      o[0]=hx[b>>4]; o[1]=hx[b&0xF]; o+=2;
                  }
                }
                o[0]=' ';o[1]='h';o[2]='f';o[3]='=';o+=4;
                v = wm_heap_free_bytes();
                { char tmp[10]; int n=0;
                  while (v) { tmp[n++]=(char)('0'+v%10); v/=10; }
                  while (n) *o++ = tmp[--n]; }
                *o = 0;
            }
            mqtt_pub_topic(fd, "w800/state", tbuf, 1 /*RETAIN*/);
        }
        if (now - tick_last_ping >= 20000u) {
            tick_last_ping = now;
            send(fd, ping, sizeof(ping), 0);
        }
    }
    { unsigned char disc[2] = {0xE0, 0x00}; send(fd, disc, 2, 0); }
    /* v302：L315("recv_tcp: recv for wrong pcb!" api_msg.c:315) 修复——
     * 机制定案：close 后 pcb 走 TIME_WAIT 仍留 tcp 链表，迟到 TCP 数据
     * （broker in-flight/重传）匹配上它 → 调 recv_tcp(arg=conn旧指针)，
     * conn 块此时已被复用 → conn->pcb.tcp != pcb → 断言死。
     * 修法：SO_LINGER on/0 = RST 风格立即关闭（pcb 即刻释放不进
     * TIME_WAIT）+ 200ms drain 让已排队 in-flight 消费完（v301 调用链
     * 实锤：netif/priv 全健康，坏的在 pcb/conn 生命周期）。 */
    {
        extern int setsockopt(int, int, int, const void *, unsigned int);
        struct { int l_onoff; int l_linger; } lg;
        lg.l_onoff = 1; lg.l_linger = 0;         /* RST，无 TIME_WAIT */
        setsockopt(fd, 0xFFFF /*SOL_SOCKET*/, 0x0080 /*SO_LINGER*/, &lg, sizeof(lg));
        rt_thread_mdelay(200);                    /* 排空 in-flight */
    }
    close(fd);
    g_mqtt_run = 0;
    bt_str("[mqtt] offline\r\n");
}

void mqtt_ctrl_start(const char *ip, int port)   /* main.c mqtt 命令 + autostart 调 */
{
    if (g_mqtt_run) { bt_str("[mqtt] already running\r\n"); return; }
    { unsigned int k = 0; while (ip[k] && k < 23) { g_mqttc_ip[k] = ip[k]; k++; } g_mqttc_ip[k] = 0; }
    g_mqttc_port = port;
    g_mqtt_run = 1;
    /* v202：静态 init+startup（替代 create——见上方 v202 注释） */
    {
        rt_err_t r = rt_thread_init(&mqttctl_thread, "mqttctl", mqtt_thread_entry, RT_NULL,
                                    mqttctl_stack, sizeof(mqttctl_stack), 13, 10);
        if (r == RT_EOK) { rt_thread_startup(&mqttctl_thread); }
        else { g_mqtt_run = 0; bt_str("[mqtt] thread init FAIL\r\n"); }
    }
}


#if WIFI_CFG_PRESENT
/* v253：启动自动连接 + MQTT 自启。
 * 流程：8s 等系统稳定 → 未连接则 smoke_entry(配置凭据，与 wifi 命令同流程，
 * 含 conn 线程 30s 观测窗) → 轮询 GOT_IP(最长 60s) → MQTT_EN 则
 * mqtt_ctrl_start(broker)。broker 不可达时 mqtt 线程自退，不影响 WiFi。 */
static volatile unsigned char g_autostart_done = 0;
/* v259：连接请求标志——autost 不再自己调 smoke_entry（v255~v257 实测
 * smoke 装配流在 autost(rt18) 语境下 wifi_init 不推进/栈/并发三连坑），
 * 改置标志由 ota 线程代跑（ota 语境的 smoke 是 v231~v252 全程验证过的）。 */
volatile unsigned char g_wifi_autoreq = 0;
/* v284：conn 线程 cfg（ssid/pwd 定长数组，conn_thread_spawn 契约） */
static struct { char ssid[33]; char pwd[65]; } autost_cfg;
static void autostart_entry(void *arg)
{
    (void)arg;
    /* v276：return 撤除——断开重连已定性（stop 禁用，单次连接保持是
     * 安全姿势），自动连接恢复。WIFI_CFG_AUTOSTART 门控（wifi_config.h）
     * 决定本线程是否被创建（未定义/0 时 autostart_init 不建线程）。
     * v284：连接不再由 ota 线程代跑（架构坏味见 main.c）——autost 只
     * spawn conn 专属线程，装配在 conn 语境跑（v255~v257 的 autost 语境
     * 坑绕开：autost 自己只 spawn 不装配）。 */
    rt_thread_mdelay(8000);
    {
        int st = wm_nm_get_wifi_station_state();
        if (st != 2 && st != 4) {
            unsigned i;
            for (i = 0; i + 1 < sizeof(autost_cfg.ssid) && WIFI_CFG_SSID[i]; i++)
                autost_cfg.ssid[i] = WIFI_CFG_SSID[i];
            autost_cfg.ssid[i] = 0;
            for (i = 0; i + 1 < sizeof(autost_cfg.pwd) && WIFI_CFG_PWD[i]; i++)
                autost_cfg.pwd[i] = WIFI_CFG_PWD[i];
            autost_cfg.pwd[i] = 0;
            {
                extern int conn_thread_spawn(void *cfg);
                int cr = conn_thread_spawn(&autost_cfg);
                bt_str("\r\n[auto] conn spawn ret=");
                bt_num(cr);
                bt_str("\r\n");
            }
        }
    }
    for (int i = 0; i < 60; i++) {
        if (wm_nm_get_wifi_station_state() == 4) break;
        rt_thread_mdelay(1000);
    }
    if (wm_nm_get_wifi_station_state() == 4) {
#if WIFI_CFG_MQTT_EN
        if (!g_mqtt_run) {
            bt_str("\r\n[auto] mqtt start ");
            bt_str(WIFI_CFG_MQTT_IP);
            bt_str("\r\n");
            mqtt_ctrl_start(WIFI_CFG_MQTT_IP, WIFI_CFG_MQTT_PORT);
        }
#endif
    } else {
        bt_str("\r\n[auto] wifi not got ip, skip mqtt\r\n");
    }
    g_autostart_done = 1;
}
static int autostart_init(void)
{
#if !defined(WIFI_CFG_AUTOSTART) || !WIFI_CFG_AUTOSTART
    /* v284：真门控生效——AUTOSTART=0 时线程都不创建（老逻辑只查文件
     * 存在性 PRESENT，AUTOSTART 是死宏，用户改 0 无效的坑就此修复）。 */
    return 0;
#endif
    /* v261：栈 16384→4096——v257 的 16K 是为「autost 自己跑 smoke 装配」
     * 加的；v259 改标志位方案后 autost 只置标志+轮询+mqtt 启动（浅调用），
     * 16K 反而挤爆主堆（tcpip24K+wpa24K+autost16K+4×8K+misc>103KB）→
     * wpa 线程创建失败 → wifi 永远连不上（v260 干净堆实测）。 */
    rt_thread_t t = rt_thread_create("autost", autostart_entry, RT_NULL, 4096, 18, 10);
    if (t) rt_thread_startup(t);
    else bt_str("[auto] thread create FAIL\r\n");
    return 0;
}
INIT_APP_EXPORT(autostart_init);
#endif /* WIFI_CFG_PRESENT */
