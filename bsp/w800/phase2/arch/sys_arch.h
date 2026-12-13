/*
 * arch/sys_arch.h —— lwip 端口层 RT-Thread 版（路线A）
 * 官方版(components/lwip/port/arch/sys_arch.h)直接 include freertos 头；
 * 我们不链 FreeRTOS，类型定义为 void*（与 wm_osal_rtt.c 垫片同构）。
 * 编译时 -Iphase2 必须排在官方 port/arch 之前，保证本文件被选中。
 */
/* guard 与官方 port/arch/sys_arch.h 同名：编译单元先含本文件后，
 * 官方版（typedef=FreeRTOS 句柄，非 void*，类型冲突）整个被跳过。
 * 纪律：凡 lwip 相关 .c 必须把本文件放在第一个 include。 */
#ifndef __ARCH_SYS_ARCH_H__
#define __ARCH_SYS_ARCH_H__

#define SYS_MBOX_NULL   (void *)0
#define SYS_SEM_NULL    (void *)0

typedef void *sys_sem_t;        /* rt_sem_t */
typedef void *sys_mbox_t;       /* rt_mq_t  */
typedef void *sys_thread_t;     /* rt_thread_t(经垫片包装) */
typedef unsigned int sys_prot_t;

#define sys_arch_mbox_tryfetch(mbox, msg)   sys_arch_mbox_fetch(mbox, msg, 1)

#endif /* __ARCH_SYS_ARCH_H__ */
