#ifndef _SYS_GEFS_H_
#define _SYS_GEFS_H_
#include <sys/time.h>
#include <sys/types.h>
#include <sys/ioccom.h>

struct gefs_snap {
	char	gs_old[256];
	char	gs_new[256];
};

struct gefs_retain {
	char	gr_snap[256];
	char	gr_sched[256];
};

#define GEFS_SNAP	_IOW('G', 1, struct gefs_snap)
#define GEFS_FORK	_IOW('G', 2, struct gefs_snap)
#define GEFS_DEL	_IOW('G', 3, struct gefs_snap)
#define GEFS_RETAIN	_IOW('G', 4, struct gefs_retain)
#define GEFS_BALLAST	_IOW('G', 5, int)	/* 0 or 1 for enabling ballast */
#define GEFS_DEBUG	_IOW('G', 6, int)	/* debug level */

/*
 * Where the time goes: kernels with "option GEFSPERF" only, others say
 * ENOTTY. The times are of calls that returned, and include what is below.
 */
#define GEFSPERF_MAX	24
struct gefs_perf {
	uint64_t	gp_hz;			/* ticks in a second */
	uint32_t	gp_n;			/* valid entries */
	uint32_t	gp_pad;
	struct {
		char		name[16];
		uint64_t	count;
		uint64_t	ticks;
	} gp_ent[GEFSPERF_MAX];
};
#define GEFS_PERFGET	_IOR('G', 120, struct gefs_perf)
#define GEFS_PERFCLR	_IO('G', 121)

#endif
