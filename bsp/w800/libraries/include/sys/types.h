/*
 * csky minilibc 工具链的 sys/types.h 不完整（缺 uid_t/gid_t/ssize_t 等），
 * RT-Thread libc 组件需要 —— BSP 补最小标准类型集。
 * BSD 风格 guard 与 newlib 互斥（谁先 include 谁生效）。
 */
#ifndef _SYS_TYPES_H
#define _SYS_TYPES_H

#include <stddef.h>
#include <stdint.h>
#include <sys/cdefs.h>   /* 工具链已有（_PID_T_DECLARED 等 guard） */

#ifndef _PID_T_DECLARED
typedef int  pid_t;
#define _PID_T_DECLARED
#endif
typedef int      uid_t;
typedef int      gid_t;
typedef unsigned int mode_t;
typedef long     ssize_t;
typedef long     off_t;      /* 32 位 long，匹配 ck804 */
typedef unsigned long ino_t;
typedef unsigned long dev_t;
/* clock_t/time_t 由工具链 time.h 提供 */

typedef unsigned long useconds_t;
typedef int      socklen_t;
typedef long     suseconds_t;
typedef long     key_t;
typedef unsigned long u_int32_t;
typedef int      daddr_t;
typedef unsigned long caddr_t_;
typedef unsigned int nlink_t;
typedef long     blksize_t;
typedef long     blkcnt_t;
typedef unsigned long u_long;
typedef unsigned int  u_int;
typedef unsigned short u_short;
typedef unsigned char  u_char;

#endif /* _SYS_TYPES_H */
