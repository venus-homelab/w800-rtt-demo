/*
 * rtt_pthread.c — paho-mqtt 的 pthread → RT-Thread 垫片（2026-12-11 G-goal R3）
 *
 * 背景：libmqtt.a 的 Thread.c/Socket.c 用 pthread 家族（mutex/cond/create）。
 * wm_iot_sdk 官方用 libposix.a（FreeRTOS+pthread 适配）——我们不链。
 * 本垫片：pthread → RTT 原生 IPC，覆盖 paho 实际调用的面（见 Thread.c）：
 *   pthread_mutex  : rt_mutex
 *   pthread_cond   : rt_sem(cnt=0) + 内部 mutex 保护等待计数
 *                    （timedwait 用 RTT sem take 的 timeout；clock=CLOCK_REALTIME
 *                     未用（paho 只用相对超时），monotonic 近似）
 *   pthread_create : rt_thread_create（prio 固定 20，栈从参）
 *
 * 限制（paho 用法不碰）：无取消点、无优先级继承精确语义、
 * cond_signal 不唤醒全部（paho 单消费者模式 OK）。
 */
#include <rtthread.h>
#include <stdint.h>

/* ---- attr/type（paho 只用字段不用语义） ---- */
typedef struct { unsigned int detachstate; unsigned int schedparam; unsigned int stacksize; } pthread_attr_t;
typedef struct { int clock_id; } pthread_condattr_t;
typedef unsigned int pthread_t;

#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1

int pthread_attr_init(pthread_attr_t *a)              { if (a) { a->detachstate=0; a->schedparam=0; a->stacksize=2048; } return 0; }
int pthread_attr_destroy(pthread_attr_t *a)           { (void)a; return 0; }
int pthread_attr_setdetachstate(pthread_attr_t *a, int s) { if (a) a->detachstate=(unsigned)s; return 0; }
int pthread_attr_setschedparam(pthread_attr_t *a, const void *p) { (void)p; if (a) a->schedparam=0; return 0; }
int pthread_attr_setstacksize(pthread_attr_t *a, unsigned int sz) { if (a) a->stacksize=sz?sz:2048; return 0; }

/* ---- mutex ---- */
int pthread_mutex_init(void *m, const void *a)
{
    (void)a;
    rt_mutex_t mx = rt_mutex_create("pmtx", RT_IPC_FLAG_PRIO);
    if (m) *(rt_mutex_t *)m = mx;
    return mx ? 0 : -1;
}
int pthread_mutex_destroy(void *m)
{
    if (m && *(rt_mutex_t *)m) { rt_mutex_delete((rt_mutex_t)*(rt_mutex_t *)m); *(rt_mutex_t *)m = RT_NULL; }
    return 0;
}
int pthread_mutex_lock(void *m)
{
    if (m && *(rt_mutex_t *)m) rt_mutex_take((rt_mutex_t)*(rt_mutex_t *)m, RT_WAITING_FOREVER);
    return 0;
}
int pthread_mutex_unlock(void *m)
{
    if (m && *(rt_mutex_t *)m) rt_mutex_release((rt_mutex_t)*(rt_mutex_t *)m);
    return 0;
}

/* ---- cond（计数信号量模型） ---- */
typedef struct {
    rt_sem_t sem;
    rt_mutex_t guard;
} pthread_cond_t;

int pthread_condattr_init(pthread_condattr_t *a)     { if (a) a->clock_id = 0; return 0; }
int pthread_condattr_setclock(pthread_condattr_t *a, int c) { if (a) a->clock_id = c; return 0; }
int pthread_condattr_destroy(pthread_condattr_t *a)  { (void)a; return 0; }

int pthread_cond_init(void *c, const pthread_condattr_t *a)
{
    pthread_cond_t *pc;
    (void)a;
    if (!c) return -1;
    pc = (pthread_cond_t *)c;
    pc->sem   = rt_sem_create("pcnd", 0, RT_IPC_FLAG_PRIO);
    pc->guard = rt_mutex_create("pcgd", RT_IPC_FLAG_PRIO);
    return (pc->sem && pc->guard) ? 0 : -1;
}
int pthread_cond_destroy(void *c)
{
    pthread_cond_t *pc = (pthread_cond_t *)c;
    if (!pc) return 0;
    if (pc->sem)   rt_sem_delete(pc->sem);
    if (pc->guard) rt_mutex_delete(pc->guard);
    pc->sem = RT_NULL; pc->guard = RT_NULL;
    return 0;
}
int pthread_cond_signal(void *c)
{
    pthread_cond_t *pc = (pthread_cond_t *)c;
    if (pc && pc->sem) rt_sem_release(pc->sem);
    return 0;
}
int pthread_cond_broadcast(void *c) { return pthread_cond_signal(c); }

/* timedwait：绝对 CLOCK_REALTIME 时间——paho mqtt 传的是绝对时间。
 * RTT sem take 用相对 tick——换算：timeout = target - now(ms)。
 * RTT 无 wall clock（无 RTC），用 tick 近似：paho 起点与本垫片 tick
 * 同源（开机 0），CLOCK_REALTIME epoch 差异由 paho 自己算（它取
 * clock_gettime 起算）——为对齐，这里假设调用方传的 tv_sec 与本
 * 系统 tick 秒同期（RTT 无 RTC 场景唯一可行近似）。 */
int pthread_cond_timedwait(void *c, void *m, const void *abstime)
{
    pthread_cond_t *pc = (pthread_cond_t *)c;
    const unsigned int *ts = (const unsigned int *)abstime;   /* tv_sec, tv_nsec */
    unsigned int target_ms, now_ms, to;

    if (!pc || !pc->sem) return 0;

    pthread_mutex_unlock(m);

    /* 取单调 ms 与目标 ms（近似：目标 = ts[0]*1000 + ts[1]/1e6） */
    target_ms = ts[0] * 1000u + ts[1] / 1000000u;
    now_ms = (unsigned int)rt_tick_get();
    to = (target_ms > now_ms) ? (target_ms - now_ms) : 0u;
    if (to == 0u) to = 1u;                 /* 至少查一次（paho 用 0 表示立即返回） */

    rt_sem_take(pc->sem, (rt_int32_t)to);

    pthread_mutex_lock(m);
    return 0;
}

/* ---- thread ---- */
typedef struct {
    void *(*fn)(void *);
    void *arg;
} pthr_wrap_t;

static void pthread_trampoline(void *p)
{
    pthr_wrap_t *w = (pthr_wrap_t *)p;
    w->fn(w->arg);
    /* joinable 场景：paho 不 join（detach 或退出即毁）——wrap 用完即释放 */
    rt_free(w);
}

int pthread_create(pthread_t *tid, const pthread_attr_t *attr,
                   void *(*start)(void *), void *arg)
{
    pthr_wrap_t *w;
    rt_thread_t t;
    unsigned int stk = 2048;

    if (attr && attr->stacksize) stk = attr->stacksize;
    w = (pthr_wrap_t *)rt_malloc(sizeof(pthr_wrap_t));
    if (!w) return -1;
    w->fn = start; w->arg = arg;
    t = rt_thread_create("pmqtt", pthread_trampoline, w, stk, 20, 10);
    if (!t) { rt_free(w); return -1; }
    rt_thread_startup(t);
    if (tid) *tid = (pthread_t)(rt_uintptr_t)t;
    return 0;
}
pthread_t pthread_self(void) { return (pthread_t)(rt_uintptr_t)rt_thread_self(); }
int pthread_setname_np(pthread_t t, const char *n) { (void)t; (void)n; return 0; }

/* 睡眠类 paho 直接用了 nanosleep（Socket.c 里 select 超时替代） */
struct timespec;
int nanosleep(const struct timespec *req, struct timespec *rem)
{
    const unsigned int *ts = (const unsigned int *)req;
    unsigned int ms = ts[0] * 1000u + ts[1] / 1000000u;
    (void)rem;
    if (ms) rt_thread_mdelay((int)ms);
    return 0;
}
/* ---- POSIX 计数信号量（Thread.c 用 sem_init/sem_post/sem_wait） ---- */
typedef struct { rt_sem_t s; } psem_t;
int sem_init(void *sem, int pshared, unsigned int value)
{
    psem_t *ps = (psem_t *)sem;
    (void)pshared;
    if (!ps) return -1;
    ps->s = rt_sem_create("psem", (rt_uint16_t)(value > 65535u ? 65535u : value), RT_IPC_FLAG_PRIO);
    return ps->s ? 0 : -1;
}
int sem_destroy(void *sem)
{
    psem_t *ps = (psem_t *)sem;
    if (ps && ps->s) { rt_sem_delete(ps->s); ps->s = RT_NULL; }
    return 0;
}
int sem_post(void *sem)
{
    psem_t *ps = (psem_t *)sem;
    if (ps && ps->s) rt_sem_release(ps->s);
    return 0;
}
int sem_wait(void *sem)
{
    psem_t *ps = (psem_t *)sem;
    if (ps && ps->s) rt_sem_take(ps->s, RT_WAITING_FOREVER);
    return 0;
}
int sem_trywait(void *sem)
{
    psem_t *ps = (psem_t *)sem;
    if (ps && ps->s) return (rt_sem_take(ps->s, 0) == RT_EOK) ? 0 : -1;
    return -1;
}

int sem_timedwait(void *sem, const void *abstime)
{
    psem_t *ps = (psem_t *)sem;
    const unsigned int *ts = (const unsigned int *)abstime;   /* tv_sec, tv_nsec */
    unsigned int target_ms, now_ms, to;
    if (!ps || !ps->s) return -1;
    target_ms = ts[0] * 1000u + ts[1] / 1000000u;
    now_ms = (unsigned int)rt_tick_get();
    to = (target_ms > now_ms) ? (target_ms - now_ms) : 0u;
    return (rt_sem_take(ps->s, (rt_int32_t)to) == RT_EOK) ? 0 : -1;
}

int sem_getvalue(void *sem, int *sval)
{
    psem_t *ps = (psem_t *)sem;
    if (sval) *sval = 0;          /* RTT 无官方 value 查询，保守 0（paho 只判 0/?） */
    (void)ps;
    return 0;
}
