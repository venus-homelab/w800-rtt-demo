/* ota_app.c —— OTA 串口升级（upd xmodem 分块直写 + 自搬）+ 命令解释器主循环
 * v266 自 main.c 拆出（main.c 只留 LED/WDT 看守/命令分发入口/main）。
 * 依赖：boot_trace（bt 系列 + bt_getc_timeout）、wm_flash_min(flm 系列)、
 * g_hb_seq/g_hb_ota/g_ota_rx_lock(wm_osal/drv_uart)、th_dump_all/fifo_snapshot
 * /line_is/cmd_line/cmd_pos（main.c，非 static 共享）。 */
#include <rtthread.h>
#include <stdint.h>
#include <string.h>

extern void bt_str(const char *s);
extern void bt_hex(unsigned int v);
extern void bt_num(unsigned int v);
extern void bt_putc(char c);
extern int  bt_getc_timeout(unsigned char *c, unsigned int loops);
extern void bt_mark(char c);
extern volatile unsigned int g_hb_seq;
extern volatile unsigned char g_hb_ota;
extern volatile unsigned char g_ota_rx_lock;
extern volatile unsigned int g_dbg_mask;
extern volatile unsigned char g_ota_busy;
extern unsigned int g_conn_t0;
extern int  line_is(const char *line, const char *cmd);
extern void fifo_snapshot(void);
extern void th_dump_all(void);
extern char cmd_line[];
extern unsigned int cmd_pos;
extern void led_set_mode(unsigned int m);
extern volatile unsigned int g_led_mode;
#define PB8_DATA    (*(volatile uint32_t *)0x40011400u)
#define PB8_BIT     (1u << 8)
extern volatile unsigned char g_mqtt_run;
extern char g_mqttc_ip[24];
extern int  g_mqttc_port;
extern void mqttc_start(void);
extern void mqtt_ctrl_start(const char *ip, int port);
extern int  wm_nm_get_wifi_station_state(void);
extern void wifi_cmd_wifi(const char *line);

#define OTA_BASE   0x131000u
#define XSOH  0x01
#define XSTX  0x02
#define XEOT  0x04
#define XACK  0x06
#define XNAK  0x15
#define XC    0x43
#define XBLK  1024

extern int  flm_write(uint32_t addr, const uint8_t *buf, uint32_t len);
extern int  flm_erase_region(uint32_t addr, uint32_t len);
extern void flm_reboot_ota(void);
extern void flm_selfcopy_flash(uint32_t src_flash, unsigned int total);


static uint16_t xcrc16(const uint8_t *p, unsigned int n)
{
    uint16_t crc = 0;
    while (n--) {
        crc ^= (uint16_t)(*p++) << 8;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static unsigned int xb_report_cnt = 0;
static unsigned int seq_next_report(unsigned int in_blk, unsigned int blk_len, unsigned int fp)
{
    (void)in_blk; (void)blk_len;
    if (fp / XBLK >= xb_report_cnt + 32u) { xb_report_cnt = fp / XBLK; return 1u; }
    return 0u;
}

void ota_xmodem_recv(unsigned int total_size)   /* main.c upd 命令调 */
{
    extern volatile unsigned char g_ota_rx_lock;   /* v217：drv_uart.c */
    extern volatile unsigned int g_hb_seq;         /* v220：喂狗心跳计数（wm_osal_rtt.c） */
    g_ota_rx_lock = 1;                             /* 接收期独占 FIFO（修复 WiFi 后 OTA 竞态） */
    /* v252：OTA×WiFi 竞态根治——uart RX FIFO 仅 64B≈5.5ms 容量（115200bps），
     * 靠本线程轮询排空；而 ota(rt17) 低于 macsw(rt3)/wpa(rt5)/tcpip(rt9)，
     * WiFi 活动期持续被抢占 → 轮询间隔>5.5ms → FIFO 溢出丢字节 → xmodem
     * CRC 错/假 ACK → 失败（"开 WiFi 后 OTA 必失败"的机制根）。
     * 收包期临时提权 rt=2（高于 macsw）：macsw/wpa/tcpip 全饿 → WiFi 掉线
     * （竞争源消失，OTA 期掉线合理，重启后自动重连）。看门狗由收块
     * g_hb_seq 喂（块间隔 90ms << 30s）。错误路径必须恢复优先级，
     * 正常路径经 selfcopy→WDT 复位无需恢复。 */
    {
        rt_thread_t self = rt_thread_self();
        rt_uint8_t hi = 2u;
        if (self) rt_thread_control(self, RT_THREAD_CTRL_CHANGE_PRIORITY, &hi);
    }
    static uint8_t blk[3u + XBLK + 2u];
    unsigned int file_pos = 0, wrote = 0;
    uint8_t expect = 1, blk_type = 0;
    unsigned int in_blk = 0, blk_len = 0;
    int phase = 0;
    uint32_t idle = 0;
    uint8_t c;
    extern unsigned char __ramcode_start[];
    extern unsigned char __ramcode_load[];
    extern unsigned char __ramcode_end[];

    /* 2026-12-11 分块直写 OTA：4KB 块流式写 app_ota 区(0x131000 非执行区)，
     * 收满后 .ramcode 自搬代码从 flash 源搬到 app 区。彻底摆脱 RAM 收包
     * 的 200KB 上限（phase2 固件 418KB 的救命通道）。
     * 防误砖闸：<8KB 拒收；上限 700000（app_ota 区 0xAF000=704KB）。 */
    if (total_size < 8192u) { bt_str("[ota] size too small (refuse)\r\n"); g_ota_rx_lock = 0; goto ota_restore_prio; }
    if (total_size > 700000u) { bt_str("[ota] size too big\r\n"); g_ota_rx_lock = 0; goto ota_restore_prio; }
    {
        /* 擦净 ota 区（向上取整 4KB 扇区） */
        unsigned int elen = (total_size + 4095u) & ~4095u;
        bt_str("\r\n[ota] erase app_ota "); bt_num(elen);
        bt_str(" bytes...\r\n");
        if (flm_erase_region(OTA_BASE, elen) != 0) {
            bt_str("[ota] erase param err\r\n"); g_ota_rx_lock = 0; goto ota_restore_prio;
        }
        bt_str("[ota] erased, READY - start xmodem-1k now\r\n");
    }

    unsigned last_c = rt_tick_get();
    int got_first = 0;
    while (1) {
        if (!bt_getc_timeout(&c, 60000)) {          /* ~1.5-10ms 一轮（轮速不定）*/
            /* 2026-12-10 终版：C 用 rt_tick 定时 500ms + 收到首块后停发——
             * 块间转窗口漏 C 会让 PC 误读 ACK 造成字节流错位（块6起CRC全错实锤）*/
            unsigned now = rt_tick_get();
            if (phase == 0 && !got_first && (now - last_c) >= 500u) {
                bt_putc(XC);
                last_c = now;
            }
            if ((now - last_c) >= 60000u) { bt_str("\r\n[ota] timeout 60s\r\n"); g_ota_rx_lock = 0; goto ota_restore_prio; }
            continue;
        }
        idle = 0;
        got_first = 1;
        if (phase == 0) {
            if (c == XSTX || c == XSOH) {
                blk_type = c; blk[0] = c; in_blk = 1;
                blk_len = (blk_type == XSTX) ? (3u + XBLK + 2u) : (3u + 128u + 2u);
                phase = 1;
            }
            continue;
        }
        blk[in_blk++] = c;
        if (in_blk < blk_len) continue;

        /* v218：块级观测（复现 OTA×WiFi 竞态）——每 32 块打 seq/进度 */
        if ((seq_next_report(in_blk, blk_len, file_pos)) != 0u) {
            bt_str("[xb] n="); bt_num(file_pos / XBLK);
            bt_str(" fp="); bt_num(file_pos);
            bt_str("\r\n");
        }

        /* 块收满 */
        unsigned int data_len = (blk_type == XSTX) ? XBLK : 128u;
        uint8_t seq = blk[1], seq_inv = blk[2];
        uint8_t *data = &blk[3];
        uint16_t crc_rx = (uint16_t)((blk[3 + data_len] << 8) | blk[3 + data_len + 1]);

        if (seq_inv != (uint8_t)(0xFFu - seq) || crc_rx != xcrc16(data, data_len)) {
            bt_str("\r\n[n:c] seq="); bt_num(seq);
            bt_str(" calc="); bt_hex(xcrc16(data, data_len));
            bt_str(" rx="); bt_hex(crc_rx);
            bt_putc(XNAK); phase = 0; continue;
        }
        if (seq == (uint8_t)(expect - 1)) { bt_putc(XACK); phase = 0; continue; }
        if (seq != expect) { bt_str("[n:s]"); bt_num(seq); bt_putc(XNAK); phase = 0; continue; }

        /* 有效新块：按 total_size 截断 padding 后直接写 app_ota 区 */
        unsigned int remain = (file_pos < total_size) ? (total_size - file_pos) : 0u;
        unsigned int wr = (data_len > remain) ? remain : data_len;
        if (wr > 0) {
            /* 分块直写：file_pos 每块 +1024 → 地址恒 256B 对齐（xmodem-1k），
             * 末块 wr<1024 时 flm_write 内部拆整页+尾页 */
            if (flm_write(OTA_BASE + file_pos, data, wr) != 0) {
                bt_str("\r\n[ota] flm_write FAIL @"); bt_num(file_pos);
                bt_str(" abort\r\n"); g_ota_rx_lock = 0; goto ota_restore_prio;
            }
            wrote += wr;
        }
        file_pos += data_len;
        expect++;
        bt_putc(XACK);
        g_hb_seq++;        /* v220：收块=主循环活着——防 v211 看门狗把长 OTA
                            * 接收（flm_write 慢，64 块≈30s）误判为挂死复位
                            * （v219 实锤：64 块后被 expiry#2 咬进 bootloader） */
        phase = 0;

        if (file_pos >= total_size) {
            unsigned int k;
            unsigned int rsz;
            extern void wdt_stop(void);
            bt_str("\r\n[ota] got "); bt_num(wrote);
            bt_str(" bytes, stop tick + flash self-copy\r\n");
            wdt_stop();                               /* G-18：自搬期关狗（ramcode 尾自足复位，不依赖外部使能） */
            *(volatile uint32_t *)0xE000E010u = 0u;   /* 停 SysTick：擦写期间 ISR 取指=死 */
            rsz = (unsigned int)(__ramcode_end - __ramcode_start);
            for (k = 0; k < rsz; k++) {
                __ramcode_start[k] = __ramcode_load[k];
            }
            /* v190（2026-12-17）：按【符号】直接调 flm_selfcopy_flash。
             * 历史两次同款事故：函数指针调 __ramcode_start（段首）在地雷上——
             * sc2_* 等副本进段后排在前头，段首就不再是 flm_selfcopy_flash
             * （v189 实锤踩中，跳进非函数入口跑飞永静默）。符号地址恒等于
             * flm_selfcopy_flash 的 RAM VMA，与段内布局无关，永不吃亏。
             * 源=app_ota flash 区，XIP 读+256B RAM 中转，写完内联 WDT 复位。 */
            extern void flm_selfcopy_flash(uint32_t src_flash, unsigned int total);
            bt_str("[ota] sc call src="); bt_hex(OTA_BASE);
            bt_str(" tot="); bt_num(total_size); bt_str("\r\n");
            flm_selfcopy_flash(OTA_BASE, total_size);
            bt_str("[ota] selfcopy returned?! halt\r\n");
            while (1) {
            }
        }
    }
ota_restore_prio:
    /* v252：恢复 ota 线程原优先级（rt17），避免遗留 rt2 饿死系统 */
    {
        rt_thread_t self = rt_thread_self();
        rt_uint8_t back = 17u;
        if (self) rt_thread_control(self, RT_THREAD_CTRL_CHANGE_PRIORITY, &back);
    }
}

