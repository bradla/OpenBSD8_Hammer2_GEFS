/*	$OpenBSD$	*/
/*
 * Microbenchmarks of single calls on a file that is in memory, and where
 * gefs spends the time.
 *
 * usage: gefsperf [-n calls] [-r runs] directory [workload ...]
 *
 * Works on every file system. On gefs, in a kernel with "option GEFSPERF"
 * (conf/GEFSPERF.MP) and as root, it also prints what went on below each
 * call: how often a part ran, and how long it took. Parts are inside one
 * another as the indentation shows; "rest" is what no timer covers.
 * The counters are those of all of gefs, so leave it alone meanwhile.
 *
 * Makes a directory gefsperf.XXXXXXXXXX in the one given and leaves it there.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/gefs.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FILESZ	(10 * 1024 * 1024)

static char	dir[PATH_MAX], file[PATH_MAX], deep[PATH_MAX], none[PATH_MAX];
static char	buf[128 * 1024];
static int	fd;

static void
w_null(int i)
{
	(void)i;
	if (getppid() == -1)
		err(1, "getppid");
}

static void
w_fstat(int i)
{
	struct stat sb;

	(void)i;
	if (fstat(fd, &sb) == -1)
		err(1, "fstat");
}

static void
w_stat(int i)
{
	struct stat sb;

	(void)i;
	if (stat(file, &sb) == -1)
		err(1, "%s", file);
}

static void
w_statrel(int i)
{
	struct stat sb;

	(void)i;
	if (stat("data", &sb) == -1)
		err(1, "data");
}

static void
w_statdeep(int i)
{
	struct stat sb;

	(void)i;
	if (stat(deep, &sb) == -1)
		err(1, "%s", deep);
}

static void
w_statnone(int i)
{
	struct stat sb;

	(void)i;
	if (stat(none, &sb) != -1 || errno != ENOENT)
		errx(1, "%s exists", none);
}

static void
w_open(int i)
{
	int f;

	(void)i;
	if ((f = open(file, O_RDONLY)) == -1)
		err(1, "%s", file);
	close(f);
}

static void
rd(int i, size_t len, int step)
{
	off_t off = ((off_t)i * step) % (FILESZ - (off_t)sizeof(buf));

	if (pread(fd, buf, len, off) != (ssize_t)len)
		err(1, "pread");
}

static void w_read1k(int i)	{ rd(i, 1024, 1024); }
static void w_read16k(int i)	{ rd(i, 16384, 16384); }
static void w_read100k(int i)	{ rd(i, 102400, 16384); }

/* as libMicro's mmap: map 128k and unmap it, touching nothing */
static void
mm(int flags)
{
	void *p;

	if ((p = mmap(NULL, 128 * 1024, PROT_READ | PROT_WRITE, flags, fd,
	    0)) == MAP_FAILED)
		err(1, "mmap");
	munmap(p, 128 * 1024);
}

static void w_mmapsh(int i)	{ (void)i; mm(MAP_SHARED); }
static void w_mmappriv(int i)	{ (void)i; mm(MAP_PRIVATE); }

static void
w_write1k(int i)
{
	if (pwrite(fd, buf, 1024, (i % 1024) * 1024) != 1024)
		err(1, "pwrite");
}

static void
w_write16k(int i)
{
	if (pwrite(fd, buf, 16384, (i % 512) * 16384) != 16384)
		err(1, "pwrite");
}

static const struct {
	const char	*name;
	void		(*func)(int);
	int		div;		/* calls: -n divided by this */
} work[] = {
	{ "null",	w_null,		1 },
	{ "fstat",	w_fstat,	1 },
	{ "stat",	w_stat,		1 },
	{ "stat-rel",	w_statrel,	1 },	/* one name */
	{ "stat-deep",	w_statdeep,	1 },	/* eight more names */
	{ "stat-none",	w_statnone,	1 },
	{ "open-close",	w_open,		1 },
	{ "read-1k",	w_read1k,	1 },
	{ "read-16k",	w_read16k,	1 },
	{ "read-100k",	w_read100k,	4 },
	{ "mmap-shared", w_mmapsh,	1 },	/* 128k */
	{ "mmap-priv",	w_mmappriv,	1 },
	{ "write-1k",	w_write1k,	10 },
	{ "write-16k",	w_write16k,	10 },
};
#define NWORK	(sizeof(work) / sizeof(work[0]))

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static int
cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y;
}

static struct gefs_perf gp;

static double
get(const char *name, int n, double *cnt)
{
	uint32_t i;

	for (i = 0; i < gp.gp_n && i < GEFSPERF_MAX; i++)
		if (strcmp(gp.gp_ent[i].name, name) == 0) {
			if (cnt != NULL)
				*cnt = (double)gp.gp_ent[i].count / n;
			return gp.gp_ent[i].ticks * 1e6 / gp.gp_hz / n;
		}
	if (cnt != NULL)
		*cnt = 0;
	return 0;
}

/* one line for each part that ran */
static void
part(int depth, const char *name, int n, double total)
{
	double cnt, us;

	us = get(name, n, &cnt);
	if (cnt < 0.005)
		return;
	if (us > 0)
		printf("    %*s%-*s %7.2f x %9.3f us %4.0f%%\n", depth * 2, "",
		    18 - depth * 2, name, cnt, us, us * 100 / total);
	else
		printf("    %*s%-*s %7.2f x\n", depth * 2, "",
		    18 - depth * 2, name, cnt);
}

static void
breakdown(int n, double total)
{
	double top;

	part(0, "lookup", n, total);
	part(1, "lookup-cached", n, total);
	part(0, "read", n, total);
	part(0, "write", n, total);
	part(1, "upsert", n, total);
	part(1, "epochclean", n, total);
	part(1, "copyio", n, total);
	part(1, "cowcopy", n, total);
	part(1, "finalize", n, total);
	part(1, "search", n, total);
	part(2, "level", n, total);
	part(1, "getblk", n, total);
	part(2, "getblk-shared", n, total);
	part(2, "buffer", n, total);
	part(2, "disk", n, total);
	part(2, "checksum", n, total);
	part(1, "dropblk", n, total);
	top = get("lookup", n, NULL) + get("read", n, NULL) +
	    get("write", n, NULL);
	printf("    %-18s %9s %9.3f us %4.0f%%\n", "rest", "", total - top,
	    (total - top) * 100 / total);
}

int
main(int argc, char *argv[])
{
	double t, us[101];
	const char *e;
	size_t w;
	int c, i, j, n = 20000, nn, r, runs = 5, perf;

	while ((c = getopt(argc, argv, "n:r:")) != -1)
		switch (c) {
		case 'n':
			n = strtonum(optarg, 100, 100000000, &e);
			if (e != NULL)
				errx(1, "-n is %s", e);
			break;
		case 'r':
			runs = strtonum(optarg, 1, 101, &e);
			if (e != NULL)
				errx(1, "-r is %s", e);
			break;
		default:
			goto usage;
		}
	argc -= optind;
	argv += optind;
	if (argc < 1) {
usage:
		fprintf(stderr, "usage: gefsperf [-n calls] [-r runs] "
		    "directory [workload ...]\nworkloads:");
		for (w = 0; w < NWORK; w++)
			fprintf(stderr, " %s", work[w].name);
		fprintf(stderr, "\n");
		return 2;
	}
	for (i = 1; i < argc; i++) {
		for (w = 0; w < NWORK; w++)
			if (strcmp(argv[i], work[w].name) == 0)
				break;
		if (w == NWORK)
			goto usage;
	}

	snprintf(dir, sizeof(dir), "%s/gefsperf.XXXXXXXXXX", argv[0]);
	if (mkdtemp(dir) == NULL)
		err(1, "%s", dir);
	if (chdir(dir) == -1)
		err(1, "%s", dir);
	snprintf(file, sizeof(file), "%s/data", dir);
	snprintf(none, sizeof(none), "%s/none", dir);
	strlcpy(deep, dir, sizeof(deep));
	for (i = 0; i < 8; i++) {
		strlcat(deep, "/d", sizeof(deep));
		if (mkdir(deep, 0755) == -1)
			err(1, "%s", deep);
	}
	if ((fd = open(file, O_RDWR | O_CREAT | O_EXCL, 0644)) == -1)
		err(1, "%s", file);
	for (i = 0; i < (int)sizeof(buf); i++)
		buf[i] = arc4random();
	for (i = 0; i < FILESZ; i += sizeof(buf))
		if (write(fd, buf, sizeof(buf)) != sizeof(buf))
			err(1, "write");
	if (fsync(fd) == -1)
		err(1, "fsync");
	perf = ioctl(fd, GEFS_PERFCLR) != -1;
	if (!perf)
		fprintf(stderr, "no breakdown: not gefs, not root, or a kernel "
		    "without option GEFSPERF\n");

	for (w = 0; w < NWORK; w++) {
		for (i = 1; i < argc; i++)
			if (strcmp(argv[i], work[w].name) == 0)
				break;
		if (argc > 1 && i == argc)
			continue;
		nn = n / work[w].div;
		for (j = 0; j < nn / 10; j++)	/* get everything in memory */
			work[w].func(j);
		if (perf)
			ioctl(fd, GEFS_PERFCLR);
		for (r = 0; r < runs; r++) {
			t = now();
			for (j = 0; j < nn; j++)
				work[w].func(j);
			us[r] = (now() - t) / nn;
		}
		if (perf && ioctl(fd, GEFS_PERFGET, &gp) == -1)
			err(1, "GEFS_PERFGET");
		for (t = 0, r = 0; r < runs; r++)
			t += us[r] / runs;
		qsort(us, runs, sizeof(us[0]), cmp);
		printf("%-12s %9.3f us  (min %.3f, max %.3f)\n", work[w].name,
		    us[runs / 2], us[0], us[runs - 1]);
		if (perf)
			breakdown(nn * runs, t);
		fflush(stdout);
	}
	return 0;
}
