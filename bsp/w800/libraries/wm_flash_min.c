/*
 * wm_flash_min.c — W800 内部 flash 最小裸寄存器驱动（OTA 写升级区用）
 *
 * 2026-12-10：从 WM_IoT_SDK wm_hal_flash.c + wm_ll_flash.h +
 * wm_flash_reg_struct.h 逐条对拍提取（去掉设备模型/osal/log 依赖）。
 *
 * 寄存器图（对拍源：wm_flash_reg_struct.h + device_table.toml iflash reg_base）：
 *   flash 控制器 @ 0x40002000
 *     +0x00 cmd_info: cmd[7:0] is_se[11] is_pp[12] has_data[15]
 *                     data_size[25:16](=len-1) has_address[31]
 *     +0x04 cmd_start: start[8]——写 1 启动，硬件完成后自清（含 flash 忙等待，
 *                     SDK 全栈无 WIP 轮询即实证，hal erase/write 直接连发）
 *     +0x10 addr
 *   数据 FIFO @ 0x40000000（WM_RSA_BASE_ADDR，write_data_to_fifo 同源）
 *   WDT @ 0x40011600: load(+0) value(+4) ctrl(+8: enable[0] rst_enable[1])
 *                     int_clr(+0xC)
 *   复位原因字节 @ 0x20047EFC（WM_REBOOT_PARA_ADDRESS，OTA=5）
 *
 * 芯片参数（wm_hal_iflash_chips.h wm_iflash_chip_p25q）：page 256B /
 * sector 4KB / WREN 0x06 / PP 0x02 / SE 0x20。
 *
 * 读 = XIP 直接 memcpy（0x08000000 映射），无需命令。
 */
#include <stdint.h>
#include <string.h>

#define FLC_BASE     0x40002000u
#define FLC_CMDINFO  (*(volatile uint32_t *)(FLC_BASE + 0x00u))
#define FLC_START    (*(volatile uint32_t *)(FLC_BASE + 0x04u))
#define FLC_ADDR     (*(volatile uint32_t *)(FLC_BASE + 0x10u))
#define FL_FIFO(idx) (*(volatile uint32_t *)(0x40000000u + (idx) * 4u))

#define WDT_BASE     0x40011600u
#define WDT_LOAD     (*(volatile uint32_t *)(WDT_BASE + 0x00u))
#define WDT_CTRL     (*(volatile uint32_t *)(WDT_BASE + 0x08u))
#define WDT_INTCLR   (*(volatile uint32_t *)(WDT_BASE + 0x0Cu))

#define REBOOT_PARA  (*(volatile uint32_t *)0x20047EFCu)

/* 2026-12-11: ramcode 卡点哨兵（OTA 分块直写排查，定位后删）。
 * 放 .bss（RAM 常驻），ramcode 执行时可写、停摆在 dump 命令可读。 */
/* 进度字借用 REBOOT_PARA 高字节（0x20047EFC 官方尾字：boot 必读、
 * recovery 不清零、分块直写 OTA 排查专用，最终写回纯 5=OTA） */
#define SC_PROG_PH(v)  (REBOOT_PARA = (REBOOT_PARA & 0xFFu) | ((uint32_t)(v) << 8) | 5u)

#define FL_PAGE       256u
#define FL_SECTOR     4096u
#define FL_ADDR_MASK  0x1FFFFFFu

/* CI 位段组装（照 wm_ll_flash_set_cmd_info_* 的位定义） */
#define CI_CMD(c)     ((uint32_t)(c) & 0xFFu)
#define CI_SE         (1u << 11)
#define CI_PP         (1u << 12)
#define CI_HASDATA    (1u << 15)
#define CI_DATASZ(n)  (((uint32_t)(n) & 0x3FFu) << 16)
#define CI_HASADDR    (1u << 31)

/* 启动命令并等硬件完成（硬件自清 start；含 flash 忙等待，与 SDK HAL 同款） */
/* v189（2026-12-17 OTA 修复实锤）：fl_exec 搬进 .ramcode 段。
 * 真凶链：flm_selfcopy_flash（OTA 自搬，跑 RAM）里 bsr→stub→fl_exec
 * （常驻 flash 0x8015404）——自搬期间 flash 控制器正在页编程/扇擦，
 * CPU 从 XIP 取指=总线未就绪读回垃圾 → 跑飞 → WDT/SysTick 已停 →
 * 永静默（"OTA 坏了很久"的根因）。fl_exec 只碰寄存器，进 RAM 安全；
 * 进段后段内调用无跨段 stub，自搬全程零 flash 取指。
 * 注意：flm_write/flm_erase_region（xmodem 传输期正常路径）也调它——
 * 所以 main() 启动时必须先把 .ramcode 搬进 RAM（否则 RAM 里那份是空的）*/
__attribute__((section(".ramcode"), used, noinline))
static void fl_exec(void)
{
    FLC_START = (FLC_START & 0xFFu) | (1u << 8);
    while (FLC_START & (1u << 8)) {
    }
}

/* WREN：cmd_info 只放命令字节（SDK: reset_cmd_info(0) + set cmd） */
static void fl_write_enable(void)
{
    FLC_CMDINFO = CI_CMD(0x06);
    fl_exec();
}

/* 整页编程（addr 必须 256B 对齐）；len <= 256，FIFO 按 4B 字灌入
 * ⚠️ 顺序对拍 SDK wm_hal_flash_write_pages：FIFO 先灌，再 WREN/cmd_info/addr/exec
 * （2026-12-10 实锤：FIFO 后灌 = 控制器 start 永不清 = CPU 卡死自旋） */
static void fl_program_page(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    uint32_t words = (len + 3u) / 4u;
    uint32_t i;

    for (i = 0; i < words; i++) {
        uint32_t v = 0;
        uint32_t j;
        for (j = 0; j < 4u; j++) {          /* 小端打包（SDK: buf[i]|buf[i+1]<<8|..）*/
            if (i * 4u + j < len) {
                v |= (uint32_t)buf[i * 4u + j] << (8u * j);
            }
        }
        FL_FIFO(i) = v;
    }
    fl_write_enable();
    FLC_CMDINFO = CI_CMD(0x02) | CI_PP | CI_HASDATA | CI_DATASZ(len - 1u) | CI_HASADDR;
    FLC_ADDR = addr & FL_ADDR_MASK;
    fl_exec();
}

/* 任意长度写（addr 须 256B 对齐起点；内部拆整页+尾页） */
int flm_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    if (addr % FL_PAGE) {
        return -1;
    }
    while (len) {
        uint32_t n = (len > FL_PAGE) ? FL_PAGE : len;
        fl_program_page(addr, buf, n);
        addr += n;
        buf  += n;
        len  -= n;
    }
    return 0;
}

/* 扇区擦除（addr 须 4KB 对齐；连发 per-sector WREN+SE，与 SDK erase_sectors 同款） */
int flm_erase_region(uint32_t addr, uint32_t len)
{
    uint32_t sectors;

    if ((addr % FL_SECTOR) || (len % FL_SECTOR)) {
        return -1;
    }
    sectors = len / FL_SECTOR;
    while (sectors--) {
        fl_write_enable();
        FLC_CMDINFO = CI_CMD(0x20) | CI_SE | CI_HASADDR;
        FLC_ADDR    = addr & FL_ADDR_MASK;
        fl_exec();
        addr += FL_SECTOR;
    }
    return 0;
}

/* OTA 复位：写原因字节(OTA=5) → WDT 0x100 最小计数 + 复位使能
 * （对拍 wm_ota_ops_reboot + wm_hal_wdt_set_counter_value） */
void flm_reboot_ota(void)
{
    REBOOT_PARA = (REBOOT_PARA & ~0xFFu) | 5u;   /* WM_REBOOT_REASON_OTA */

    WDT_CTRL   = 0u;          /* stop */
    WDT_INTCLR = 1u;          /* clear */
    WDT_LOAD   = 0x100u;      /* 最小计数 → 立刻超时 */
    WDT_CTRL   = 0x3u;        /* enable | rst_enable */
    while (1) {
    }
}

/* 主动复位进 ROM 下载模式（dl 命令用，原因=4 ACTIVE——ROM 窗口交给 PC 弹幕） */
void flm_reboot_active(void)
{
    REBOOT_PARA = (REBOOT_PARA & ~0xFFu) | 4u;   /* WM_REBOOT_REASON_ACTIVE */

    WDT_CTRL   = 0u;
    WDT_INTCLR = 1u;
    WDT_LOAD   = 0x100u;
    WDT_CTRL   = 0x3u;
    while (1) {
    }
}

/* ================= B案：RAM 自搬更新器（.ramcode 段） =================
 * 链接脚本：.ramcode VMA=SRAM（紧跟 .data），LMA=flash（.data 镜像之后）。
 * 调用方流程：停 SysTick → memcpy(__ramcode_load → __ramcode_start) →
 * 函数指针调用（jsr 寄存器间接，落 RAM）。
 * 铁律（违反=RAM 重定位后跳飞）：
 *   1. 本函数与 always_inline 助手禁止一切外部函数调用（bsr/jbsr 是
 *      PC 相对偏移，搬进 RAM 后指向错误位置）；
 *   2. 全程零 XIP 读——源数据 = RAM 缓冲（参数传入），XIP 缓存陷阱焊死；
 *   3. 字面池只装数据常数（0x40002000 等），重定位安全。
 * flash 布局与原版逐字节一致：头 64B→0xf000，payload→0xf400，
 * 缝隙 0xf040-0xf3ff 保持擦除态 0xFF（原版 dump 实锤如此）。 */

static inline void sc_exec(void)
{
    FLC_START = (FLC_START & 0xFFu) | (1u << 8);
    while (FLC_START & (1u << 8)) {
    }
}

static inline void sc_wren(void)
{
    FLC_CMDINFO = CI_CMD(0x06);
    sc_exec();
}

/* 整页编程（顺序铁律：FIFO 先灌 → WREN → cmd_info → addr → exec） */
static inline void sc_page(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    uint32_t words = (len + 3u) / 4u;
    uint32_t i;

    for (i = 0; i < words; i++) {
        uint32_t v = 0;
        uint32_t j;
        for (j = 0; j < 4u; j++) {
            if (i * 4u + j < len) {
                v |= (uint32_t)buf[i * 4u + j] << (8u * j);
            }
        }
        FL_FIFO(i) = v;
    }
    sc_wren();
    FLC_CMDINFO = CI_CMD(0x02) | CI_PP | CI_HASDATA | CI_DATASZ(len - 1u) | CI_HASADDR;
    FLC_ADDR = addr & FL_ADDR_MASK;
    sc_exec();
}

/* 2026-12-11: 原 B案 RAM 版 flm_selfcopy_app 已删——分块直写时代无人调用，
 * 且它占着 .ramcode 段入口（__ramcode_start）导致 main.c 函数指针调用进错函数
 * （"selfcopy returned?!" 卡死两轮的真凶：段入口=flm_selfcopy_app，
 *  main.c 传 (OTA_BASE,total) 被 RAM 版 400000 上限挡下直接 return）。 */


/* ================= 分块直写 OTA 的自搬（.ramcode 段，2026-12-11） =================
 * 与 flm_selfcopy_app 同构，差别只在数据源：
 *   B案   : img = RAM 缓冲（整包先在 RAM）
 *   分块版: 数据已在 flash 的 app_ota 区（src_flash 起），XIP 映射
 *           0x08000000+src_flash 直读。**读/写不并发**：每 256B 页先从
 *           XIP 源拷进 static RAM 缓冲，再从缓冲 sc_page 写 app 区——
 *           规避"XIP 读 vs 控制器写同 flash"的时序风险（B案铁律2的保守版）。
 * 调用方流程同 B案：停 SysTick → memcpy(ramcode) → 函数指针调用。 */
/* v189-bis：自搬专用 RAM 副本（与 flash 路径的 sc_exec/sc_wren/sc_page
 * 完全同构）。真凶链（2026-12-17 实锤）：
 *   flm_selfcopy_flash 跑 RAM，但它的 static inline 助手（sc_exec/sc_wren/
 *   sc_page）被 flash 路径 flm_write 共用 → 编译器只在 flash 留一份
 *   （0x801542c/0x801544c）→ ramcode 里 4 处 bsr→stub→flash 函数 →
 *   自搬期间控制器正页编程/扇擦，CPU 从 XIP 取指=垃圾 → 跑飞永挂
 *   （WDT/SysTick 已停，串口全静默 = "OTA 坏了很久"的表面症状）。
 * 修复：只被 ramcode 引用的专用副本 + section(.ramcode) → 段内 PC 相对
 * 调用，零跨段 stub，自搬全程零 flash 取指。
 * 铁律（违反=重蹈覆辙）：这些函数禁止一切外部调用。 */
__attribute__((section(".ramcode"), used, noinline))
static void sc2_exec(void)
{
    FLC_START = (FLC_START & 0xFFu) | (1u << 8);
    while (FLC_START & (1u << 8)) {
    }
}

__attribute__((section(".ramcode"), used, noinline))
static void sc2_wren(void)
{
    FLC_CMDINFO = CI_CMD(0x06);
    sc2_exec();
}

__attribute__((section(".ramcode"), used, noinline))
static void sc2_page(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    uint32_t words = (len + 3u) / 4u;
    uint32_t i;

    for (i = 0; i < words; i++) {
        uint32_t v = 0;
        uint32_t j;
        for (j = 0; j < 4u; j++) {
            if (i * 4u + j < len) {
                v |= (uint32_t)buf[i * 4u + j] << (8u * j);
            }
        }
        FL_FIFO(i) = v;
    }
    sc2_wren();
    FLC_CMDINFO = CI_CMD(0x02) | CI_PP | CI_HASDATA | CI_DATASZ(len - 1u) | CI_HASADDR;
    FLC_ADDR = addr & FL_ADDR_MASK;
    sc2_exec();
}

__attribute__((noinline, section(".ramcode"), used))
void flm_selfcopy_flash(uint32_t src_flash, unsigned int total)
{
    static uint8_t sbuf[FL_PAGE];      /* .bss（RAM 常驻），非 ramcode 段无妨 */
    const uint8_t *src;
    uint32_t pa;
    uint32_t erased_up_to = 0u;

    SC_PROG_PH(0xA0);                    /* v191：入口标记 */
    if (total < 65u || total > 700000u) {
        SC_PROG_PH(0xA1);                /* v191：范围检查失败（值本身定罪）*/
        return;                  /* 2026-12-11: 上限对齐 main.c 700000（app_ota 704KB）
                                  * ——原 400000 是 B案 RAM 缓冲时代的余毒，425KB 固件
                                  * 被挡→函数直接 return→"selfcopy returned?!" 卡死 */
    }
    SC_PROG_PH(0xA2);                    /* v191：过检，进入自搬主流程 */
    src = (const uint8_t *)(0x08000000u + src_flash);   /* XIP 映射基址 */
    SC_PROG_PH(0x11);

    /* span_end = 最后一个 payload 字节的下一地址 */
    for (pa = 0xf000u; pa < 0xf400u + (total - 64u); pa += FL_PAGE) {
        uint32_t i;
        SC_PROG_PH(0x22);
        if (pa < 0xf040u) SC_PROG_PH(0x33);
        if (pa >= erased_up_to) {            /* 跨入未擦扇区：先擦 */
            sc2_wren();
            FLC_CMDINFO = CI_CMD(0x20) | CI_SE | CI_HASADDR;
            FLC_ADDR = pa & FL_ADDR_MASK;
            sc2_exec();
            erased_up_to = (pa | (FL_SECTOR - 1u)) + 1u;
        }
        if (pa < 0xf040u) {
            /* 头页：src[0..64) → 0xf000 */
            SC_PROG_PH(0x44);
            for (i = 0; i < 64u; i++) sbuf[i] = src[i];
            SC_PROG_PH(0x44);
            sc2_page(pa, sbuf, 64u);
            SC_PROG_PH(0x55);
        } else if (pa >= 0xf400u) {
            uint32_t off = pa - 0xf400u + 64u;
            uint32_t len;
            if (off >= total) break;         /* 越界防御：先判再算 */
            len = FL_PAGE;
            if (off + len > total) len = total - off;
            for (i = 0; i < len; i++) sbuf[i] = src[off + i];
            sc2_page(pa, sbuf, len);
        }
        /* 0xf040..0xf3ff 缝隙页：跳过（保持擦除态） */
    }

    /* 内联 WDT 复位 */
    REBOOT_PARA = (REBOOT_PARA & ~0xFFu) | 5u;
    WDT_CTRL   = 0u;
    WDT_INTCLR = 1u;
    WDT_LOAD   = 0x100u;
    WDT_CTRL   = 0x3u;
    while (1) {
    }
}
