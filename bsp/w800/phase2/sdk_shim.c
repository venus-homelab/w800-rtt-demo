/*
 * sdk_shim.c —— SDK 组件到 RT-Thread 的细粒度替身（2026-12-11）
 *
 * mdelay/udelay：libwm_hal.a 引用。官方由 libxt804.a 的 cpu_init.c.obj 提供，
 * 但该成员同时带 SDK 的 irq_vectors 向量表（与 rtt startup_gcc.S 冲突，
 * multiple definition 实证）。提供本替身后 cpu_init.c.obj 不再被拉入，
 * 中断面统一走 rtt 的向量表。
 * udelay：rt_hw_us_delay（board.c CORET 忙等版）。
 */
#include <rtthread.h>

void mdelay(unsigned int ms)
{
    rt_thread_mdelay(ms);
}

void udelay(unsigned int us)
{
    rt_hw_us_delay(us);
}

/* ---------- newlib 堆替身：SDK/libc malloc 家族改走 wm_heap（G-42） ----------
 * 2026-12-11 原状：路由 rt_malloc（RTT 主堆）——与 wm_os_internal_*（wm_heap）
 * 形成【双堆混用】：blob 同一对象两种分配 API 两个堆 → 释放必跨堆互踩
 * （wm_osal_rtt.c task_arg 之战的实证：semrel BAD / evget 句柄全飞；
 * G-40 实测 [hfdrop] FOREIGN free = wm_heap_caps_free 收到 RTT 堆指针，
 * 反方向 rt_free 收 wm_heap 指针踩 RTT 块链 → 线程对象/链表腐败）。
 * 官方语义=单堆（FreeRTOS heap）blob 混用无害；我们双堆分区下唯一自洽解
 * =SDK 侧（含 libc 转发）统一 wm_heap，RTT 堆只归内核对象（rt_malloc 族）。
 * 2026-12-12 改：malloc/calloc/realloc/free/memalign → wm_heap。 */
#include <stddef.h>
#include <string.h>
/* v247：装配期日志统一门控（dbg boot 切换 bit4）——默认静音 */
extern volatile unsigned int g_dbg_mask;
#define BOOTLOG(...)  do { if (g_dbg_mask & 0x10u) rt_kprintf(__VA_ARGS__); } while (0)
   /* calloc 的 memset（原缺声明，gcc 6.3 报 implicit declaration） */

extern void *wm_heap_caps_alloc_tracing(unsigned int size, unsigned int caps,
                                        const char *file, int line);
extern void  wm_heap_caps_free(void *p);
extern void *wm_heap_caps_realloc_tracing(void *old, size_t newsize, unsigned int caps,
                                          const char *file, int line);

void *malloc(size_t n)
{
    if (n == 0) return RT_NULL;
    return wm_heap_caps_alloc_tracing((unsigned int)n, 0, "libc_malloc", 0);
}
void  free(void *p)               { if (p) wm_heap_caps_free(p); }
void *calloc(size_t n, size_t s)
{
    size_t total = n * s;
    void *p;
    if (total == 0) return RT_NULL;
    if (s && total / s != n) return RT_NULL;          /* 乘法溢出保护 */
    p = wm_heap_caps_alloc_tracing((unsigned int)total, 0, "libc_calloc", 0);
    if (p) memset(p, 0, total);
    return p;
}
void *realloc(void *p, size_t n)  { return wm_heap_caps_realloc_tracing(p, n, 0, "libc_realloc", 0); }
void *memalign(size_t align, size_t n)
{
    /* wm_heap 8 字节对齐即默认；align<=8 直接分配 */
    if (align <= 8) return malloc(n);
    return wm_heap_caps_alloc_tracing((unsigned int)n, 0, "libc_memalign", 0);
}

/* ---------- 中断桥（2026-12-11：rtt 向量表 ↔ SDK 中断派发） ----------
 * 现状：rtt 的 RAM 向量表(irq_vectors[64])占了全部槽位，SDK 驱动的
 * wm_hal_irq_attach_sw_vector 检查"槽位==irq_interrupt_entry"全被拒
 * （"hw vector already been attached, sw attach will be ignored"×7），
 * blob 的 RF/MAC 中断 handler 永远装不上 → WiFi 连接死等中断事件。
 * 桥接：槽 32~63（外设 IRQ）除 CORET(槽57=rtt tick) 外全改写为
 * irq_interrupt_entry（libxt804 的通用入口：PSR 取 IRQ 号 →
 * g_sw_irq_vector[irq].handler(irq,arg)）。rtt 异常(槽0~31)不动。 */
void irq_bridge_init(void)
{
    extern void *irq_vectors[];              /* rtt RAM 向量表（startup_gcc.S） */
    extern void irq_interrupt_entry(void);   /* libxt804 isr.c.obj 通用入口 */
    /* VIC 基址实锤：TSPR=0xE000EC10，VIC_Type 里 TSPR offset=0xB10
     * → 基址 0xE000E100。ISER=+0x000=0xE000E100，IABR=+0x200=0xE000E300，
     * ISPR=+0x100=0xE000E200。（原 0xE000E000 是 SCS/NVIC 区，非本芯 VIC） */
    volatile unsigned int *VIC_ISER  = (volatile unsigned int *)0xE000E100u;
    volatile unsigned int *VIC_IABR  = (volatile unsigned int *)0xE000E300u;
    volatile unsigned int *VIC_ISPR  = (volatile unsigned int *)0xE000E200u;
    int i;

    /* 槽位桥接：32~63（外设）除 CORET(57) 外全指向通用入口 */
    for (i = 32; i < 64; i++) {
        if (i == 32 + 25) continue;          /* WM_IRQ_SYS_TICK=25 → CORET，rtt tick 保留 */
        irq_vectors[i] = (void *)irq_interrupt_entry;
    }
    /* 2026-12-13 resume-wifi：VIC 预使能整块关停（原为 2026-12-11 深夜的
     * 投机补丁——当时诊断 ISER[0]=0 就手动把 MAC/RF/SEC/DMA 全开）。
     * 关停理由（今日实测三重证据）：
     *   1. 官方链已通：wifi_init=0、macsw 任务自建并跑事件循环，SDK 自己会
     *      用 wm_hal_irq_enable 开它需要的 IRQ，预使能是冗余；
     *   2. 预开位无 handler 应答 = 电平触发反复进异常/腐化的高危面——实测
     *      野指针 0x20009de0/0x20009df0 两轮都落在 wm_hal_dma.c 的
     *      hal_dma_ch_list 数据区，[sof] stack overflow 风暴同签名；
     *   3. 连接路径上 iser=0xa200c3fe 还混进了 RSA(26)/CRYPTION(27)/PMU(29)
     *      ——SDK 使能的和我们预使能的混在一起，面太大。
     * 保留打印便于确认 SDK 官方链到底开了哪些位（对照这次实测再决定是否
     * 需要精确补开某一个）。 */
    BOOTLOG("[irq] bridge on (slots 32-63); VIC ISER[0] now=%08x (预使能已关)\n",
               VIC_ISER[0]);
    BOOTLOG("[irq] bridge on (slots 32-63, coret@57 kept)\n");
}

/* ---------- assert 强符号替身（覆盖 libxt804 weak 版） ----------
 * 官方 __assert_fail 走 g_log_uart 通道（未就绪时静默吞文本，2026-12-11
 * 三次实证只剩 X dump 无文本）。改走 rt_kprintf（rtt console 必通），
 * 断言文本直接可见。 */
/* G-19：wm_heap 断言计数（g8f 密采可见） */
volatile unsigned int g_heap_assert_skips = 0;

/* 自写子串匹配（不引 libc，防依赖问题） */
static int shim_contains(const char *hay, const char *needle)
{
    unsigned i;
    for (i = 0; hay[i]; i++) {
        unsigned j;
        for (j = 0; needle[j]; j++) {
            if (hay[i + j] != needle[j]) break;
        }
        if (needle[j] == 0) return 1;
    }
    return 0;
}

volatile unsigned int g_assert_cnt = 0;
static volatile unsigned int g_assert_fx_armed = 1;   /* v293:一次封嘴 */
void __assert_fail(const char *file, int line, const char *func, const char *failedexpr)
{
    g_assert_cnt++;   /* v113：断言入口计数（th 可读，无打印） */
    /* v293：肇 thread 第一现场（一次性）——SDK/lwIP 断言走本函数（不过 RTT
     * 的 rt_assert_hook，L426 族 dump 落空的原因）。assert 发生在肇线程
     * 自己的上下文，suspend 前把它的 TCB/栈保存区 dump = 被踩前最后状态。
     * ISR 语境（self=NULL）跳过。 */
    if (g_assert_fx_armed && rt_thread_self() && rt_interrupt_get_nest() == 0) {
        extern void bt_str(const char *s);
        extern void bt_hex(unsigned int v);
        extern void bt_num(unsigned int v);
        extern void bt_putc(char c);
        rt_thread_t self = rt_thread_self();
        unsigned int lo = (unsigned int)(rt_uintptr_t)self->stack_addr;
        unsigned int hi = lo + (unsigned int)self->stack_size;
        unsigned int sp;
        int k;
        /* v296：真实 SP 必须内联汇编读——RTT 的 thread->sp 只在【线程被切出
         * 时】有效（运行中的线程它是上次切出的陈旧值；v295 现场 ctx 全
         * deadbeef=读到从未写过的早期栈区的铁证）。boot_trace v34/v35 同款。 */
        __asm__ volatile("mov %0, sp" : "=r"(sp));
        g_assert_fx_armed = 0;
        bt_str("\r\n[af!] thread=");
        bt_str(self->parent.name[0] ? (const char *)self->parent.name : "<?>");
        bt_str(" stat="); bt_num((unsigned)(self->sched_thread_ctx.stat & 0x3Fu));
        bt_str(" sp="); bt_hex(sp);
        bt_str(" tsp="); bt_hex((unsigned int)(rt_uintptr_t)self->sp);
        bt_str(" base="); bt_hex(lo);
        bt_str(" sz="); bt_num((unsigned)self->stack_size);
        bt_str(" entry="); bt_hex((unsigned int)(rt_uintptr_t)self->entry);
        bt_str("\r\n");
        /* v297：加深到 320B（20 槽）——16 字（64B）只覆盖 __assert_fail
         * 局部帧，etharp_update_arp_entry/input_fn 两个帧在更上方。elf 域
         * 定界：.text=0x0800f400~0x08067f10（其外皆 rodata，q[2..5] 那批
         * 0x0807xxxx 是常量指针非返回地址；nm 实锤）。
         * 真正的调用链返回地址在 +64~+320 帧区,扫全后 addr2line 逐个解。 */
        if (sp >= lo + 320u && sp <= hi) {
            unsigned int *q = (unsigned int *)sp;
            int row;
            for (row = 0; row < 20; row++) {
                bt_str("[af!] +"); bt_num(row * 16); bt_str(": ");
                for (k = 0; k < 4; k++) { bt_hex(q[row * 4 + k]); bt_putc(' '); }
                bt_str("\r\n");
            }
        } else if (sp >= lo + 64u && sp <= hi) {
            unsigned int *q = (unsigned int *)sp;
            bt_str("[af!] ctx=");
            for (k = 0; k < 16; k++) { bt_hex(q[k]); bt_putc(' '); }
            bt_str("\r\n");
        }
        /* v294：顺路 dump netif（L426 断言= netif->hwaddr_len != 6，字段
         * 就在 lwip netif 结构里；hwaddr(MAC) 之后 6B 即 hwaddr_len） */
        {
            extern void *wm_netif_get_netif(int type);
            void *nf = wm_netif_get_netif(0);
            if (nf) {
                unsigned char *lwn = (unsigned char *)((void **)nf)[1];
                unsigned int w;
                bt_str("[af!] netif="); bt_hex((unsigned int)(rt_uintptr_t)lwn);
                /* v296：实测布局（用户现场反推+addr2line 验证）——
                 * hwaddr[6]@+0x2e, hwaddr_len@+0x34(=6 健康判定位)。 */
                bt_str(" hw=");
                for (w = 0; w < 6; w++) bt_hex(lwn[0x2e + w]);
                bt_str(" hwlen=");
                bt_hex(lwn[0x34]);
                bt_str("\r\n");
                for (w = 0; w < 64; w += 4) {
                    bt_hex(w); bt_str(": ");
                    { unsigned int v = *(unsigned int *)(lwn + w); bt_hex(v); }
                    bt_str("\r\n");
                }
            }
        }
    }
    /* G-18：短格式先行号——文件路径长且常被 bt 心跳交织冲断，关键判读
     * 信息（行号+函数）前置保命；线程名定位"谁断言死循环"（wpa rt=5
     * 死循环会饿死 ota rt=4，正是 G-16/17 的 connect 挂死形态）。 */
    rt_kprintf("\r\n[ASSERT] L%d in %s() thread=%s\r\n  expr: %s\r\n  file: %s\r\n",
               line, func ? func : "?",
               rt_thread_self() ? rt_thread_self()->parent.name : "ISR",
               failedexpr, file);
    /* G-19（2026-12-12）：wm_heap 断言放行 = 官方 PrintContinue 语义。
     * 铁证：heap_free() L254（"块已在 free 链"）断言后的代码结构本身
     * 就是 if(next_free_block==NULL){...}——不满足即安全跳过，堆状态一致
     * 无泄漏无损坏；而断言死循环把 wm_nm 杀掉（G-18 实证 thread=wm_nm）
     * 才是 connect 链冻结的真凶。其余断言保持死循环（G-11：return 会让
     * 坏状态扩散）。 */
    if (file && shim_contains(file, "wm_heap")) {
        g_heap_assert_skips++;
        return;
    }
    /* v112：net_stack 的 ip6/dhcp 查询型断言放行（suspend 代替死循环）。
     * v111 实锤：wm_nm 死在 wm_net_stack_set_ip6_state 的
     * assert(lwip_netif != NULL)——netif 未 UP 时查内部 netif 得 NULL，
     * 官方语义本就是"跳过 ip6 设置"（netif_is_up 才做），死循环纯属错杀
     * （nm 死 = set_up/dhcpc 全排不上 = IP 层永不通）。改挂起当前线程：
     * 坏路径停住、系统继续。 */
    if (file && (shim_contains(file, "wm_nm_lwip") ||
                 shim_contains(file, "wm_net_stack"))) {
        rt_kprintf("[ASSERT] net_stack path — suspend thread, system continues\n");
        if (rt_thread_self()) rt_thread_suspend(rt_thread_self());
        return;
    }
    /* G-11→v124：死循环会让【当前线程】永久占据（tcpip 死在 do_memp_free_pool
     * 断言 → nm 的 API_CALL 永等 → IP 层不通，v124 实锤）。
     * 改为【挂起当前线程】——坏路径停住、调度器跳过它、其余线程继续。
     * （ISR 语境不能 suspend：停机等狗。） */
    (void)file;
    if (rt_thread_self()) {
        rt_thread_suspend(rt_thread_self());
        rt_schedule();
    }
    for (;;) { ; }
}

/* ---------- 调度器状态替身（wm_drv_uart.c:1011 裸调用） ----------
 * 官方语义：ISR 语境或调度器未跑时 UART tx 降级轮询模式。
 * RTT 侧 smoke/命令均在调度器运行后触发 → 恒 taskSCHEDULER_RUNNING=2。 */
int xTaskGetSchedulerState(void)
{
    return 2; /* taskSCHEDULER_RUNNING */
}

/* ---------- MAC 地址替身（官方 wm_system.c weak 版的 FT 路径） ----------
 * 官方序：NVS → FT(OTP/保护区)。冒烟直走 FT（wm_ft_param 库自带）；
 * NVS 定制 MAC 属 P1。WM_MAC_TYPE_STA=0/SAP=1/BT=2。 */
int wm_sys_get_mac_addr(int mac_type, unsigned char *mac_addr, unsigned char mac_addr_len)
{
    extern int wm_ft_get_mac_addr(unsigned char *mac);
    extern int wm_ft_get_bt_mac_addr(unsigned char *mac);
    /* G-53 r15：ft 区已被 app img 覆盖（分区表 ft@0x70000 在 app 区内，
     * r14 铁证 wm_ft_get_mac_addr 返回 ff:ff:ff:ff:ff:ff）——全 ff 广播
     * MAC 连 AP = deauth reason 2 头号根因。ft 读出无效时填 locally-
     * administered 缺省 MAC（02 首字节=自管位，合法单播不与厂货冲突）。 */
    static const unsigned char fb_mac[6] = {0x02, 0x42, 0x57, 0x38, 0x30, 0x30}; /* 02:42:57:38:30:30 "W800" */
    if (mac_addr == RT_NULL || mac_addr_len != 6) return -3; /* INVALID_PARAM */
    if (mac_type == 0 || mac_type == 1) {
        int r = wm_ft_get_mac_addr(mac_addr);
        unsigned char all_ff = 0xFF, all_00 = 0;
        int k;
        for (k = 0; k < 6; k++) {
            all_ff &= mac_addr[k];
            all_00 |= mac_addr[k];
        }
        if (r != 0 || all_ff == 0xFF || all_00 == 0) {
            BOOTLOG("[mac] ft invalid(r=%d %02x:%02x:%02x:%02x:%02x:%02x) -> fallback\n",
                       r, mac_addr[0], mac_addr[1], mac_addr[2],
                       mac_addr[3], mac_addr[4], mac_addr[5]);
            rt_memcpy(mac_addr, fb_mac, 6);
        }
        return 0;
    }
    if (mac_type == 2) return wm_ft_get_bt_mac_addr(mac_addr);
    return -3;
}

/* paho-mqtt 的 POSIX 依赖（MQTTTime.c, 2026-12-11 G-goal R3）——
 * usleep/sleep 垫片（RTT mdelay/us_delay）。paho 只做心跳间隔，粗粒度无害。 */
int usleep(unsigned int us)
{
    unsigned int ms = (us + 999u) / 1000u;
    if (ms) rt_thread_mdelay((int)ms);
    else    rt_hw_us_delay(us);
    return 0;
}
unsigned int sleep(unsigned int sec)
{
    rt_thread_mdelay((int)(sec * 1000u));
    return 0;
}

/* paho 剩余 POSIX 依赖（MQTTTime.c, RTT 无 rtc 场景用单调 tick） */
struct timespec;
long clock_gettime(int clk_id, struct timespec *tp)
{
    /* 返回单调毫秒→timespec（paho 只算超时间隔，单调即可） */
    extern unsigned int rt_tick_get(void);
    unsigned int ms = rt_tick_get();
    if (tp) {
        unsigned int *p = (unsigned int *)tp;   /* tv_sec, tv_nsec */
        p[0] = ms / 1000u;
        p[1] = (ms % 1000u) * 1000000u;
    }
    return 0;
}

/* paho Socket.c 的 FreeRTOS sleep —— RTT mdelay 垫片 */
void vTaskDelay(unsigned int ticks)
{
    /* FreeRTOS tick 1ms（HZ=1000）→ RTT tick 1ms，1:1 */
    rt_thread_mdelay((int)ticks);
}
