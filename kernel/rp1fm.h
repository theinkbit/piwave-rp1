/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef RP1FM_H
#define RP1FM_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define RP1FM_CLOCK_HZ	50000000

struct rp1fm_config {
	__u32 cycles;
	__u32 div_int;
	__u32 idle_frac;
	__u32 carrier;
};

#define RP1FM_CONFIGURE	_IOW('F', 1, struct rp1fm_config)
#define RP1FM_UNDERRUNS	_IOR('F', 2, __u32)

#endif
