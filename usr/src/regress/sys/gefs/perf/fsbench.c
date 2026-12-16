/*	$OpenBSD$	*/
/*
 * File system benchmark.  One workload per run, in the given directory;
 * prints "workload value unit", where unit is MB/s or op/s, so that more
 * is better.  fsbench.sh makes the file systems and calls this.
 *
 * usage: fsbench [-m megabytes] [-n files] workload directory
 *
 * Writing is timed up to and including fsync or sync: otherwise it would
 * measure how much a file system keeps in memory.
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <err.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define IOSZ	65536
#define SMALL	4096		/* size of a small file */
#define PERDIR	500		/* small files in a directory */
#define NPROC	4

static size_t	mb = 512;
static int	nfiles = 20000;
static char	buf[IOSZ];
static uint32_t	rngstate = 12345;

static uint32_t
rnd(uint32_t n)
{
	rngstate ^= rngstate << 13;
	rngstate ^= rngstate >> 17;
	rngstate ^= rngstate << 5;
	return rngstate % n;
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/*
 * Make every 4K block different from all before it: hammer2 stores equal
 * blocks once.
 */
static void
stamp(size_t len)
{
	static uint64_t n;
	size_t i;

	if (n == 0)
		n = (uint64_t)getpid() << 40;
	for (i = 0; i < len; i += 4096) {
		n++;
		memcpy(buf + i, &n, sizeof(n));
	}
}

static int
xopen(const char *name, int flags)
{
	int fd;

	if ((fd = open(name, flags, 0644)) == -1)
		err(1, "%s", name);
	return fd;
}

static void
xsync(int fd)
{
	if (fsync(fd) == -1)
		err(1, "fsync");
}

static void
fname(char *name, size_t n, const char *top, int i)
{
	snprintf(name, n, "%s/d%d/file%d", top, i / PERDIR, i);
}

static void
makefiles(const char *top, int n)
{
	char name[PATH_MAX];
	int fd, i;

	if (mkdir(top, 0755) == -1)
		err(1, "mkdir %s", top);
	for (i = 0; i < n; i++) {
		if (i % PERDIR == 0) {
			snprintf(name, sizeof(name), "%s/d%d", top, i / PERDIR);
			if (mkdir(name, 0755) == -1)
				err(1, "mkdir %s", name);
		}
		fname(name, sizeof(name), top, i);
		fd = xopen(name, O_WRONLY | O_CREAT | O_EXCL);
		stamp(SMALL);
		if (write(fd, buf, SMALL) != SMALL)
			err(1, "write %s", name);
		close(fd);
	}
}

/* every workload returns how much it did: megabytes or operations */

static double
w_seqwrite(void)
{
	size_t i;
	int fd = xopen("big", O_WRONLY | O_CREAT | O_TRUNC);

	for (i = 0; i < mb * 1048576 / IOSZ; i++) {
		stamp(IOSZ);
		if (write(fd, buf, IOSZ) != IOSZ)
			err(1, "write");
	}
	xsync(fd);
	close(fd);
	return mb;
}

static double
w_seqread(void)
{
	ssize_t r;
	size_t total = 0;
	int fd = xopen("big", O_RDONLY);

	while ((r = read(fd, buf, IOSZ)) > 0)
		total += r;
	if (r == -1 || total != mb * 1048576)
		err(1, "read");
	close(fd);
	return mb;
}

static double
w_randread(void)
{
	int i, n = 20000, fd = xopen("big", O_RDONLY);

	for (i = 0; i < n; i++)
		if (pread(fd, buf, 4096, (off_t)rnd(mb * 256) * 4096) != 4096)
			err(1, "pread");
	close(fd);
	return n;
}

static double
w_randwrite(void)
{
	int i, n = 20000, fd = xopen("big", O_WRONLY);

	for (i = 0; i < n; i++) {
		stamp(4096);
		if (pwrite(fd, buf, 4096, (off_t)rnd(mb * 256) * 4096) != 4096)
			err(1, "pwrite");
	}
	xsync(fd);
	close(fd);
	return n;
}

/* a database or a mail server: every small write has to be on the disk */
static double
w_fsync(void)
{
	int i, n = 500, fd = xopen("log", O_WRONLY | O_CREAT | O_TRUNC);

	for (i = 0; i < n; i++) {
		if (write(fd, buf, 512) != 512)
			err(1, "write");
		xsync(fd);
	}
	close(fd);
	return n;
}

static double
w_create(void)
{
	makefiles("small", nfiles);
	sync();
	return nfiles;
}

static double
w_stat(void)
{
	char name[PATH_MAX];
	struct stat st;
	int i;

	for (i = 0; i < nfiles; i++) {
		fname(name, sizeof(name), "small", rnd(nfiles));
		if (stat(name, &st) == -1)
			err(1, "stat %s", name);
	}
	return nfiles;
}

static double
w_list(void)
{
	char name[PATH_MAX];
	DIR *d;
	int i, round, n = 0;

	for (round = 0; round < 10; round++)
		for (i = 0; i < nfiles; i += PERDIR) {
			snprintf(name, sizeof(name), "small/d%d", i / PERDIR);
			if ((d = opendir(name)) == NULL)
				err(1, "opendir %s", name);
			while (readdir(d) != NULL)
				n++;
			closedir(d);
		}
	return n;
}

static double
w_readsmall(void)
{
	char name[PATH_MAX];
	int i, fd;

	for (i = 0; i < nfiles; i++) {
		fname(name, sizeof(name), "small", i);
		fd = xopen(name, O_RDONLY);
		if (read(fd, buf, IOSZ) != SMALL)
			err(1, "read %s", name);
		close(fd);
	}
	return nfiles;
}

static double
w_rename(void)
{
	char a[PATH_MAX], b[PATH_MAX + 8];
	int i;

	for (i = 0; i < nfiles; i++) {
		fname(a, sizeof(a), "small", i);
		snprintf(b, sizeof(b), "%s.new", a);
		if (rename(a, b) == -1 || rename(b, a) == -1)
			err(1, "rename %s", a);
	}
	sync();
	return 2 * nfiles;
}

static double
w_delete(void)
{
	char name[PATH_MAX];
	int i;

	for (i = 0; i < nfiles; i++) {
		fname(name, sizeof(name), "small", i);
		if (unlink(name) == -1)
			err(1, "unlink %s", name);
	}
	sync();
	return nfiles;
}

static double
w_parcreate(void)
{
	char top[32];
	int p, st;

	for (p = 0; p < NPROC; p++)
		switch (fork()) {
		case -1:
			err(1, "fork");
		case 0:
			snprintf(top, sizeof(top), "par%d", p);
			makefiles(top, nfiles / NPROC);
			_exit(0);
		}
	for (p = 0; p < NPROC; p++)
		if (wait(&st) == -1 || st != 0)
			errx(1, "child failed");
	sync();
	return nfiles / NPROC * NPROC;
}

static double
w_parread(void)
{
	size_t i;
	int p, st, fd, n = 10000;

	for (p = 0; p < NPROC; p++)
		switch (fork()) {
		case -1:
			err(1, "fork");
		case 0:
			rngstate += p * 7919;
			fd = xopen("big", O_RDONLY);
			for (i = 0; i < (size_t)n; i++)
				if (pread(fd, buf, 4096,
				    (off_t)rnd(mb * 256) * 4096) != 4096)
					err(1, "pread");
			_exit(0);
		}
	for (p = 0; p < NPROC; p++)
		if (wait(&st) == -1 || st != 0)
			errx(1, "child failed");
	return NPROC * n;
}

static const struct {
	const char	*name, *unit;
	double		(*fn)(void);
} work[] = {
	{ "seqwrite", "MB/s", w_seqwrite },
	{ "seqread", "MB/s", w_seqread },
	{ "randread", "op/s", w_randread },
	{ "parread", "op/s", w_parread },
	{ "randwrite", "op/s", w_randwrite },
	{ "fsync", "op/s", w_fsync },
	{ "create", "op/s", w_create },
	{ "readsmall", "op/s", w_readsmall },
	{ "stat", "op/s", w_stat },
	{ "list", "op/s", w_list },
	{ "rename", "op/s", w_rename },
	{ "delete", "op/s", w_delete },
	{ "parcreate", "op/s", w_parcreate },
};
#define NWORK	(sizeof(work) / sizeof(work[0]))

static void
usage(void)
{
	fprintf(stderr, "usage: fsbench [-m megabytes] [-n files] "
	    "workload directory\n       fsbench -l\n");
	exit(2);
}

int
main(int argc, char *argv[])
{
	const char *e;
	double t, n;
	size_t i;
	int ch;

	while ((ch = getopt(argc, argv, "lm:n:")) != -1) {
		e = NULL;
		switch (ch) {
		case 'l':
			for (i = 0; i < NWORK; i++)
				printf("%s\n", work[i].name);
			return 0;
		case 'm':
			mb = strtonum(optarg, 1, 1000000, &e);
			break;
		case 'n':
			nfiles = strtonum(optarg, NPROC, 10000000, &e);
			break;
		default:
			usage();
		}
		if (e != NULL)
			errx(2, "%s: %s", optarg, e);
	}
	argc -= optind;
	argv += optind;
	if (argc != 2)
		usage();
	for (i = 0; i < NWORK; i++)
		if (strcmp(work[i].name, argv[0]) == 0)
			break;
	if (i == NWORK)
		usage();
	if (chdir(argv[1]) == -1)
		err(1, "%s", argv[1]);
	for (ch = 0; ch < IOSZ; ch++)
		buf[ch] = rnd(256);
	sync();
	t = now();
	n = work[i].fn();
	t = now() - t;
	printf("%s %.1f %s\n", work[i].name, n / t, work[i].unit);
	return 0;
}
