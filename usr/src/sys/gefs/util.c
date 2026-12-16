#include <sys/param.h>
#include <sys/systm.h>
#include <sys/atomic.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/kernel.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <sys/malloc.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

Errctx **errctx;

Chan*
gefs_mkchan(int size)
{
	Chan *c;

	c = malloc(sizeof(Chan) + (size-1)*sizeof(void*), M_TEMP, M_WAITOK|M_ZERO);
	c->size = size;
	return c;
}

void
gefs_chsend(Chan *c, void *a)
{
	int i, n;

	rw_enter(&c->lk, RW_WRITE);
	while((n = c->count) >= c->size)
		rwsleep(&c->full, &c->lk, IPL_NONE, "send", 0);
	i = c->loc + n;
	if(i >= c->size)
		i -= c->size;
	c->args[i] = a;
	c->count = n+1;
	wakeup(&c->empty);			/* no longer empty */
	rw_exit(&c->lk);
}

void*
gefs_chrecv(Chan *c)
{
	void *a;
	int i, n;

	rw_enter(&c->lk, RW_WRITE);
	while((n = c->count) <= 0)
		rwsleep(&c->empty, &c->lk, IPL_NONE, "recv", 0);
	i = c->loc;
	a = c->args[i];
	i++;
	if(i >= c->size)
		i = 0;
	c->loc = i;
	c->count = n-1;
	wakeup(&c->full);			/* no longer full */
	rw_exit(&c->lk);
	return a;
}

_Noreturn void
gefs_broke(char *fmt, ...)
{
	char buf[256];
	va_list ap;

	/* for now: a corrupt/failed block is fatal. later: go read-only. */
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	panic("gefs: %s", buf);
}

void
gefs_atomic_load_vlong(vlong *v)
{
}

#ifdef GEFSPERF
#include <sys/ioccom.h>
#include <sys/gefs.h>
#ifdef __amd64__
#include <machine/cpufunc.h>
extern u_int64_t tsc_frequency;
#endif

static const char *perfname[PFmax] = {
	"lookup", "lookup-cached", "read", "write", "search", "level",
	"getblk", "getblk-shared", "buffer", "disk", "checksum", "dropblk",
	"copyio", "cowcopy", "finalize", "upsert", "epochclean",
};
static struct {
	uint64_t	count;
	uint64_t	ticks;
} __aligned(64) perf[PFmax];

uvlong
gefs_perfnow(void)
{
#ifdef __amd64__
	if(tsc_frequency != 0)
		return rdtsc_lfence();
#endif
	return nsecuptime();
}

void
gefs_perfadd(int id, uvlong t)
{
	atomic_inc_long((unsigned long*)&perf[id].count);
	if(t != 0)
		atomic_add_long((unsigned long*)&perf[id].ticks, t);
}

void
gefs_perfclr(void)
{
	int i;

	for(i = 0; i < PFmax; i++)
		perf[i].count = perf[i].ticks = 0;
}

void
gefs_perfget(struct gefs_perf *gp)
{
	int i;

	CTASSERT(PFmax <= GEFSPERF_MAX);
	memset(gp, 0, sizeof(*gp));
	gp->gp_hz = 1000000000ULL;
#ifdef __amd64__
	if(tsc_frequency != 0)
		gp->gp_hz = tsc_frequency;
#endif
	gp->gp_n = PFmax;
	for(i = 0; i < PFmax; i++){
		strlcpy(gp->gp_ent[i].name, perfname[i], sizeof(gp->gp_ent[i].name));
		gp->gp_ent[i].count = perf[i].count;
		gp->gp_ent[i].ticks = perf[i].ticks;
	}
}
#endif
