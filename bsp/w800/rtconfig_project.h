#ifndef RT_CONFIG_PROJECT_H__
#define RT_CONFIG_PROJECT_H__

/*
 * Project-level additions to the generated rtconfig.h.
 *
 * rtconfig.h is generated from .config (mk_rtconfig appends an include of this
 * file), so anything that is not expressible as a Kconfig symbol belongs here.
 *
 * errno values are used by components/drivers/ipc (EBUSY, ETIMEDOUT, ...), but
 * RT-Thread Nano keeps no libc errno definitions of its own, so pull in the
 * toolchain header.
 */
#include <errno.h>

#endif
