/*
 * W800 (HH-SLNPT100 / CK804EF) 启动文件 —— RT-Thread full BSP
 *
 * 依据 2026-12-09 Nano 版实测结论：
 *  - 向量表布局：0-31 核心（22=tspend），32-63 外设 IRQ（CORET=IRQ25→向量57）
 *  - VBR 指向 RAM 向量表副本（.vdata），bss 清零不覆盖
 *  - cpu_init: __set_VBR / __set_Int_SP / VIC->TSPR=0xFF
 *  - PSR 初始 0x80000200（S+MM）；线程 PSR 0x80000340（含 MM，FreeRTOS 对齐值）
 */

#undef  VIC_TSPR
#define VIC_TSPR                    0xE000EC10

#ifndef CONFIG_SEPARATE_IRQ_SP
#define CONFIG_SEPARATE_IRQ_SP      1
#endif

#ifndef CONFIG_ARCH_INTERRUPTSTACK
 /* v246：4096→8192 区分实验——L426/L1661 参数寄存器随机坏成小值（如 6），
 * 怀疑 IRQ 栈(4KB)在深层 ISR 链(WiFi MAC/SEC/DMA + tick 嵌套)溢出：
 * 中断保存/恢复的线程寄存器现场被 ISR 自己的帧覆盖 → 恢复后线程语境
 * 寄存器坏 → lwIP 传参坏。热点(中断少)稳、路由器(流量大)崩亦吻合。
 * 另：g_intstackalloc 后紧贴 idle_thread(0x20006e90)/rt_interrupt_nest/
 * rt_log_buf 等关键全局，溢出直接踩内核。 */
#define CONFIG_ARCH_INTERRUPTSTACK  8192
#endif

    .section .vectors
    .align 10
    .globl  __Vectors
    .type   __Vectors, @object
__Vectors:
    .long   Reset_Handler         /* 0 */

    .rept   21
    .long   Default_Handler       /* 1-21 */
    .endr

    .long   tspend_handler        /* 22: task switch pending */

    .rept   9
    .long   Default_Handler       /* 23-31 */
    .endr

    /* 外设 IRQ0-31（VIC）→ 向量 32-63 */
    .rept   16
    .long   Default_Handler       /* IRQ0-15（含 UART0=16→向量48） */
    .endr

    .rept   9
    .long   Default_Handler       /* IRQ16-24 */
    .endr

    .long   SysTick_Wrapper       /* IRQ25 = CORET → 向量 57（rte 跳板，直指 C 会 rts 毒死 IE） */

    .rept   6
    .long   Default_Handler       /* IRQ26-31 */
    .endr

    .size   __Vectors, . - __Vectors

    .text
    .align  2
    .globl  Reset_Handler
    .type   Reset_Handler, %function
Reset_Handler:
    /* PSR = S + MM，中断/异常关（rtthread_startup 里再管理） */
    lrw     r0, 0x80000200
    mtcr    r0, psr

    /* 独立 IRQ 栈 */
    lrw     r0, g_top_irqstack
    mov     sp, r0

    /* 裸打点：reset 入口（boot_trace.c 无静态状态，bss 清零前可安全调） */
    lrw     r0, 82          /* 'R' */
    jbsr    bt_mark

    /* __Vectors 拷到 RAM（irq_vectors，VBR 目标） */
    lrw     r1, __Vectors
    lrw     r2, __vdata_start__
    lrw     r3, __vdata_end__
    subu    r3, r2
    cmpnei  r3, 0
    bf      .L_vdone
.L_vcopy:
    ldw     r0, (r1, 0)
    stw     r0, (r2, 0)
    addi    r1, 4
    addi    r2, 4
    subi    r3, 4
    cmpnei  r3, 0
    bt      .L_vcopy
.L_vdone:
    lrw     r0, 118         /* 'v' 向量表拷完 */
    jbsr    bt_mark

    /* data 拷贝（LMA 跟在 rodata 后，XIP → SRAM） */
    lrw     r1, __erodata
    lrw     r2, __data_start__
    lrw     r3, __data_end__
    subu    r3, r2
    cmpnei  r3, 0
    bf      .L_ddone
.L_dcopy:
    ldw     r0, (r1, 0)
    stw     r0, (r2, 0)
    addi    r1, 4
    addi    r2, 4
    subi    r3, 4
    cmpnei  r3, 0
    bt      .L_dcopy
.L_ddone:
    lrw     r0, 100         /* 'd' data 拷完 */
    jbsr    bt_mark

    /* bss 清零 */
    lrw     r1, __bss_start__
    lrw     r2, __bss_end__
    movi    r0, 0
    subu    r2, r1
    cmpnei  r2, 0
    bf      .L_bdone
.L_bcopy:
    stw     r0, (r1, 0)
    addi    r1, 4
    subi    r2, 4
    cmpnei  r2, 0
    bt      .L_bcopy
.L_bdone:
    lrw     r0, 98          /* 'b' bss 清完 */
    jbsr    bt_mark

    jbsr    rt_hw_cpu_init      /* VBR/IntSP/TSPR（drivers/cpu_init.c） */

    lrw     r0, 99          /* 'c' cpu_init 完 */
    jbsr    bt_mark

    lrw     r0, 116         /* 't' 即将进 rtthread_startup */
    jbsr    bt_mark

    lrw     r0, 107         /* 'k' jsr 前一刻（t~k 间死=mark 链问题；k 出 h 缺=跳转本身） */
    jbsr    bt_mark

    /* 2026-12-09 22:20：jsr r0（间接跳转）实测在 full startup 尾段死
     * （t/k 出 h 缺，无栈现场=静默死）——换 jbsr 相对分支绕开（同 XIP
     * 区间 0xD78 < 1MB）。若 h 仍缺 = 函数入口真死，与跳转指令无关。 */
    jbsr    rtthread_startup

.L_hang:
    br      .L_hang
    .size   Reset_Handler, . - Reset_Handler

    .section .bss
    .align  2
    .globl  g_intstackalloc
    .global g_intstackbase
    .global g_top_irqstack
g_intstackalloc:
g_intstackbase:
    .space  CONFIG_ARCH_INTERRUPTSTACK
g_top_irqstack:

    /* 默认处理桩（未接线的中断/异常都停这里）
     * ⚠️ 2026-12-09 实锤毒点：原文件 .section .bss 之后未切回 .text，
     * Default_Handler 被链接进 .bss（0x200018ec，与 g_top_irqstack 同址），
     * bss 清零后桩变全零数据——任何未接线中断跳进去=异常风暴死机。
     * 修复：显式切回 .text 段再定义。 */
    .section .text
    .align  2
    .globl  Default_Handler
    .type   Default_Handler, %function
Default_Handler:
    /* 2026-12-14：完整现场 dump + 单次停机。
     * v31 曾把 dump 全部删掉（那些 jbsr 在故障栈上再异常→反复重入→X 风暴）。
     * 但现在末尾是 br 停机而不是 rte 返回——**第一次进来的栈是好的**，所有
     * jbsr 都能打完；打完直接停机，不会重入，风暴放大链永远不会启动。
     * dump 顺序：PSR EPSR EPC CR4 | from_thread | to_thread | switch_flag | sp
     *  —— from/to/sp 用来定位“是哪个线程、哪条代码路径”触发的 NULL 调用。 */
    movi    r0, 88            /* 'X' 辨识头 */
    jbsr    bt_mark
1:  br      1b
    .size   Default_Handler, . - Default_Handler
#if 0 /* v34 完整 dump 备查：实测 bt_mark 之后的每个 jbsr 在故障栈上都会再
        * 异常 → 嵌套重入 → X 风暴（v34 实测 543KB 弹幕，完整 dump 一个字符
        * 都没打出）。v35 起全部信息改到 bt_mark('X') 里内联完成。 */
    mfcr    r0, CR<0,0>       /* PSR */
    jbsr    bt_hex
    movi    r0, 32            /* ' ' 分隔 */
    jbsr    bt_mark
    mfcr    r0, CR<2,0>       /* EPSR */
    jbsr    bt_hex
    movi    r0, 32
    jbsr    bt_mark
    mfcr    r0, CR<3,0>       /* EPC（= 出错的返回地址；NULL 调用时为 0） */
    jbsr    bt_hex
    movi    r0, 32
    jbsr    bt_mark
    mfcr    r0, CR<4,0>       /* CR4 */
    jbsr    bt_hex
    movi    r0, 32
    jbsr    bt_mark
    /* 切换三态：from/to/switch_flag */
    lrw     r1, rt_interrupt_from_thread
    ld.w    r0, (r1, 0)
    jbsr    bt_hex
    movi    r0, 32
    jbsr    bt_mark
    lrw     r1, rt_interrupt_to_thread
    ld.w    r0, (r1, 0)
    jbsr    bt_hex
    movi    r0, 32
    jbsr    bt_mark
    lrw     r1, rt_thread_switch_interrupt_flag
    ld.w    r0, (r1, 0)
    jbsr    bt_hex
    movi    r0, 32
    jbsr    bt_mark
    mov     r0, sp
    jbsr    bt_hex
    movi    r0, 13
    jbsr    bt_mark
    movi    r0, 10
    jbsr    bt_mark
1:  br      1b
    .size   Default_Handler, . - Default_Handler
#endif

    /* RAM 向量表副本区（VBR 目标，Reset_Handler 拷 __Vectors 过来） */
    .section .vdata
    .align 10
    .globl  irq_vectors
    .type   irq_vectors, @object
irq_vectors:
    .space  256
    .size   irq_vectors, . - irq_vectors
