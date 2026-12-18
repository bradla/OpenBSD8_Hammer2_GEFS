/*	$OpenBSD$	*/
/*
 * Regression tests for gefs(4).  Nothing in here is specific to gefs:
 * every test describes behaviour that ffs has too, so "make FS=ffs" is
 * the way to find out if a failure is the file system or the test.
 *
 * usage: gefstest [-v] [-n count] [-s seed] [-t timeout] test directory
 *
 * Each test runs in a child process in an empty directory of its own.
 * The parent reports a test that is stuck, even if the child is asleep
 * in the kernel and cannot be killed.
 *
 * "tree" leaves its files behind.  "treecheck" with the same -n and -s
 * works out what they should be and compares, so that it can be used
 * after a remount, or on a copy of the disk.
 */
#include <sys/param.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BLK	16384		/* gefs block size */

static int	verbose, nfail;
static int	count = -1;
static uint32_t	seed = 1, rngstate;

/* ---- helpers ---- */

static void
ok(int cond, const char *fmt, ...)
{
	int save = errno;
	va_list ap;

	if (cond && !verbose)
		return;
	printf("%s: ", cond ? "ok" : "FAIL");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
	if (!cond)
		nfail++;
	errno = save;
}

/* the call must fail with the given errno */
static void
fails(int r, int want, const char *what)
{
	int e = errno;

	if (r != -1)
		ok(0, "%s: succeeded, expected \"%s\"", what, strerror(want));
	else {
		char got[NL_TEXTMAX];	/* strerror() has one buffer */

		strlcpy(got, strerror(e), sizeof(got));
		ok(e == want, "%s: got \"%s\", expected \"%s\"", what,
		    got, strerror(want));
	}
}

/* the call must work; there is no point in going on if it does not */
static int
must(int r, const char *what)
{
	if (r == -1)
		err(1, "FAIL: %s", what);
	return r;
}

static uint32_t
rnd(uint32_t n)
{
	rngstate ^= rngstate << 13;
	rngstate ^= rngstate >> 17;
	rngstate ^= rngstate << 5;
	return rngstate % n;
}

static void
srnd(uint32_t s)
{
	rngstate = s * 2654435761U + 1;
	if (rngstate == 0)
		rngstate = 1;
}

/* file contents: depends on the seed and on the offset */
static void
pattern(char *buf, size_t n, off_t off, uint32_t s)
{
	size_t i;

	for (i = 0; i < n; i++)
		buf[i] = ((off + i) * 31 + ((off + i) >> 8) * 7 + s * 13) & 0xff;
}

static void
xwrite(int fd, const void *buf, size_t n, off_t off)
{
	ssize_t r;

	if ((r = pwrite(fd, buf, n, off)) == -1)
		err(1, "FAIL: pwrite %zu at %lld", n, (long long)off);
	if ((size_t)r != n)
		errx(1, "FAIL: short pwrite %zd of %zu", r, n);
}

static void
mkfile(const char *name, size_t n, uint32_t s)
{
	char *buf;
	int fd;

	if ((buf = malloc(n + 1)) == NULL)
		err(1, "malloc");
	pattern(buf, n, 0, s);
	fd = must(open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644), name);
	if (n > 0)
		xwrite(fd, buf, n, 0);
	must(close(fd), "close");
	free(buf);
}

/* 1 if the file has exactly these contents */
static int
isfile(const char *name, size_t n, uint32_t s)
{
	char *want, *have;
	struct stat st;
	int fd, r;

	if ((fd = open(name, O_RDONLY)) == -1 || fstat(fd, &st) == -1) {
		warn("%s", name);
		if (fd != -1)
			close(fd);
		return 0;
	}
	if ((want = malloc(n + 1)) == NULL || (have = malloc(n + 1)) == NULL)
		err(1, "malloc");
	pattern(want, n, 0, s);
	r = (size_t)st.st_size == n && read(fd, have, n + 1) == (ssize_t)n &&
	    memcmp(want, have, n) == 0;
	free(want);
	free(have);
	close(fd);
	return r;
}

static int
exists(const char *name)
{
	struct stat st;

	return lstat(name, &st) == 0;
}

static int
countdir(const char *name)
{
	struct dirent *de;
	DIR *d;
	int n = 0;

	if ((d = opendir(name)) == NULL)
		err(1, "FAIL: opendir %s", name);
	errno = 0;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			n++;
		errno = 0;
	}
	if (errno != 0) {
		warn("readdir %s", name);
		n = -1;
	}
	closedir(d);
	return n;
}

static int
iszero(const char *p, size_t n)
{
	while (n-- > 0)
		if (*p++ != 0)
			return 0;
	return 1;
}

/* ---- names ---- */

static void
t_rmdir(void)
{
	char name[64];
	int i, n = count > 0 ? count : 2000;

	must(mkdir("d", 0755), "mkdir d");
	mkfile("d/f", 100, 1);
	fails(rmdir("d"), ENOTEMPTY, "rmdir of a directory with a file");
	ok(exists("d/f") && isfile("d/f", 100, 1), "file is still there");
	must(unlink("d/f"), "unlink d/f");

	must(mkdir("d/s", 0755), "mkdir d/s");
	fails(rmdir("d"), ENOTEMPTY, "rmdir of a directory with a directory");
	must(rmdir("d/s"), "rmdir d/s");

	must(symlink("nowhere", "d/l"), "symlink");
	fails(rmdir("d"), ENOTEMPTY, "rmdir of a directory with a symlink");
	must(unlink("d/l"), "unlink d/l");

	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "d/file%d", i);
		mkfile(name, 0, 0);
	}
	fails(rmdir("d"), ENOTEMPTY, "rmdir of a big directory");
	ok(countdir("d") == n, "big directory is complete");
	for (i = 0; i < n - 1; i++) {
		snprintf(name, sizeof(name), "d/file%d", i);
		must(unlink(name), name);
	}
	fails(rmdir("d"), ENOTEMPTY, "rmdir with one file left");
	snprintf(name, sizeof(name), "d/file%d", n - 1);
	must(unlink(name), name);
	ok(rmdir("d") == 0, "rmdir once it is empty");
	ok(!exists("d"), "directory is gone");
	fails(rmdir("d"), ENOENT, "rmdir of a missing directory");
	mkfile("f", 1, 1);
	fails(rmdir("f"), ENOTDIR, "rmdir of a file");
}

static void
t_rename(void)
{
	struct stat a, b;

	mkfile("f1", 5000, 1);
	mkfile("f2", 70000, 2);
	ok(rename("f1", "f2") == 0, "rename file over file");
	ok(!exists("f1") && isfile("f2", 5000, 1), "new name has the data");

	must(mkdir("d1", 0755), "mkdir");
	must(mkdir("d2", 0755), "mkdir");
	must(mkdir("d3", 0755), "mkdir");
	mkfile("d1/f", 10, 3);
	mkfile("d2/f", 10, 4);
	fails(rename("d1", "d2"), ENOTEMPTY, "rename dir over non-empty dir");
	ok(isfile("d1/f", 10, 3) && isfile("d2/f", 10, 4), "both unharmed");
	ok(rename("d1", "d3") == 0, "rename dir over empty dir");
	ok(!exists("d1") && isfile("d3/f", 10, 3), "new name has the files");

	fails(rename("f2", "d2"), EISDIR, "rename file over dir");
	fails(rename("d2", "f2"), ENOTDIR, "rename dir over file");
	fails(rename("nope", "f3"), ENOENT, "rename of a missing file");

	/* .. must follow a directory that moves */
	must(mkdir("p", 0755), "mkdir p");
	must(rename("d3", "p/d3"), "rename d3 p/d3");
	must(stat("p", &a), "stat p");
	must(stat("p/d3/..", &b), "stat p/d3/..");
	ok(a.st_ino == b.st_ino, ".. of a moved directory");
	ok(isfile("p/d3/f", 10, 3), "file below a moved directory");

	/* same file under two names: rename does nothing */
	must(link("f2", "f3"), "link");
	ok(rename("f2", "f3") == 0, "rename between links of one file");
	ok(exists("f2") && exists("f3"), "both links remain");
}

/* separate, because getting it wrong loses the whole directory */
static void
t_renameloop(void)
{
	must(mkdir("a", 0755), "mkdir");
	must(mkdir("a/b", 0755), "mkdir");
	must(mkdir("a/b/c", 0755), "mkdir");
	mkfile("a/f", 10, 1);
	fails(rename("a", "a/x"), EINVAL, "rename dir into itself");
	ok(exists("a/f"), "directory still reachable");
	if (exists("a/b/c"))
		fails(rename("a", "a/b/c/x"), EINVAL,
		    "rename dir into its own subdirectory");
	ok(exists("a/f"), "directory still reachable (2)");
	fails(rename("a", "a/b/c"), EINVAL,
	    "rename dir over an empty directory below it");
	ok(exists("a/b/c"), "directory still reachable (3)");

	/* these are fine */
	must(mkdir("d", 0755), "mkdir");
	must(rename("a/b/c", "c"), "rename up");
	must(rename("a/b", "d/b"), "rename to another directory");
	must(rename("a", "d/b/a"), "rename to another directory");
	ok(exists("d/b/a/f"), "file is there after the moves");
	must(rename("d/b/a", "c"), "rename over an empty directory");
	ok(exists("c/f") && !exists("d/b/a"), "file is there (2)");
	must(rename("c", "a"), "rename in place");
	fails(rename("d", "d/b/x"), EINVAL, "still refused after the moves");
}

/*
 * Two directories that move into each other at the same time: one has
 * to lose, or both are out of reach.
 */
static void
t_loopraceone(int me, int n)
{
	static const char *from[] = { "a", "b", "c" };
	char to[16], back[16];
	int i;

	for (i = 0; i < n; i++) {
		snprintf(to, sizeof(to), "%s/%s/x", from[(me + 1) % 3],
		    i % 2 ? "s" : ".");
		snprintf(back, sizeof(back), "%s", from[me]);
		if (rename(from[me], to) == 0)
			must(rename(to, back) == 0 || errno == ENOENT ||
			    errno == ENOTDIR ? 0 : -1, "rename back");
		else if (errno != EINVAL && errno != ENOENT)
			err(1, "FAIL: rename %s %s", from[me], to);
	}
}

static void
t_looprace(void)
{
	static const char *d[] = { "a", "b", "c" };
	char *argv[] = { ".", NULL };
	FTS *fts;
	FTSENT *e;
	int i, st, marks, round, n = count > 0 ? count : 300;

	for (round = 0; round < 20; round++) {
		char name[16], s[16], m[16];

		snprintf(name, sizeof(name), "r%d", round);
		must(mkdir(name, 0755), "mkdir");
		must(chdir(name), "chdir");
		for (i = 0; i < 3; i++) {
			must(mkdir(d[i], 0755), "mkdir");
			snprintf(s, sizeof(s), "%s/s", d[i]);
			must(mkdir(s, 0755), "mkdir");
			snprintf(m, sizeof(m), "%s/mark", d[i]);
			mkfile(m, 1, 1);
		}
		for (i = 0; i < 3; i++) {
			switch (fork()) {
			case -1:
				err(1, "fork");
			case 0:
				t_loopraceone(i, n);
				_exit(0);
			}
		}
		for (i = 0; i < 3; i++)
			if (wait(&st) == -1 || st != 0)
				ok(0, "a process failed");
		marks = 0;
		if ((fts = fts_open(argv, FTS_PHYSICAL | FTS_NOCHDIR, NULL)) ==
		    NULL)
			err(1, "fts_open");
		while ((e = fts_read(fts)) != NULL)
			marks += strcmp(e->fts_name, "mark") == 0;
		fts_close(fts);
		ok(marks == 3, "round %d: %d of 3 directories reachable",
		    round, marks);
		must(chdir(".."), "chdir");
	}
}

/* The inode number of a name, 0 if there is none. */
static ino_t
inum(const char *name)
{
	struct stat sb;

	if (stat(name, &sb) == 0)
		return sb.st_ino;
	if (errno != ENOENT)
		err(1, "FAIL: stat %s", name);
	return 0;
}

static ino_t
newfile(const char *name)
{
	struct stat sb;
	int fd;

	fd = must(open(name, O_WRONLY | O_CREAT | O_EXCL, 0644), name);
	must(fstat(fd, &sb), "fstat");
	must(close(fd), "close");
	return sb.st_ino;
}

/* Twice: the first one may put a wrong answer in the name cache. */
static void
isino(const char *name, ino_t want, const char *what)
{
	ino_t a = inum(name), b = inum(name);

	if (a != want || b != want)
		errx(1, "FAIL: after %s: %s is %llu, then %llu, expected %llu",
		    what, name, (unsigned long long)a, (unsigned long long)b,
		    (unsigned long long)want);
}

/*
 * Every way to change a name, each after the old state was looked up, in
 * the directory p. With others looking up the same names all the time.
 */
static void
nameround(const char *p)
{
	char f[32], g[32], d[32], df[32], e[32], ef[32], up[32], dup[32];
	char cwd[PATH_MAX];
	ino_t i, j, k;

	snprintf(f, sizeof(f), "%s/f", p);
	snprintf(g, sizeof(g), "%s/g", p);
	snprintf(d, sizeof(d), "%s/d", p);
	snprintf(df, sizeof(df), "%s/d/f", p);
	snprintf(dup, sizeof(dup), "%s/d/..", p);
	snprintf(e, sizeof(e), "%s/e", p);
	snprintf(ef, sizeof(ef), "%s/e/d", p);
	snprintf(up, sizeof(up), "%s/e/d/..", p);

	isino(f, 0, "the last round");
	i = newfile(f);
	isino(f, i, "create");
	isino(g, 0, "the last round");
	must(link(f, g), "link");
	isino(g, i, "link");
	must(unlink(f), "unlink");
	isino(f, 0, "unlink of a link");
	isino(g, i, "unlink of the other link");
	must(rename(g, f), "rename");
	isino(g, 0, "rename");
	isino(f, i, "rename");
	j = newfile(g);
	isino(g, j, "create");
	must(rename(g, f), "rename over");
	isino(f, j, "rename over");
	isino(g, 0, "rename over");
	must(unlink(f), "unlink");
	isino(f, 0, "unlink");
	must(symlink("nothing", f), "symlink");
	isino(f, 0, "symlink to nothing");
	must(unlink(f), "unlink");

	isino(df, 0, "the last round");
	must(mkdir(d, 0755), "mkdir");
	isino(df, 0, "mkdir");
	i = newfile(df);
	isino(df, i, "create in a new directory");
	isino(dup, inum(p), "mkdir");
	must(mkdir(e, 0755), "mkdir");
	isino(ef, 0, "mkdir");
	k = inum(d);
	must(rename(d, ef), "rename a directory");
	isino(d, 0, "rename a directory");
	isino(df, 0, "rename of the directory above");
	isino(ef, k, "rename a directory");
	isino(up, inum(e), "rename a directory, its ..");
	must(chdir(ef), "chdir");
	if (getcwd(cwd, sizeof(cwd)) == NULL ||
	    strlen(cwd) < strlen(ef) ||
	    strcmp(cwd + strlen(cwd) - strlen(ef), ef) != 0)
		errx(1, "FAIL: getcwd in %s: %s", ef, cwd);
	isino("f", i, "chdir");
	must(unlink("f"), "unlink");
	isino("f", 0, "unlink");
	must(chdir("../../.."), "chdir");
	isino(ef, k, "chdir back");
	must(rmdir(ef), "rmdir");
	isino(ef, 0, "rmdir");
	/* the same name again must not bring back what was in it */
	must(mkdir(d, 0755), "mkdir");
	isino(df, 0, "rmdir and mkdir");
	must(rename(d, e), "rename over a directory");
	isino(d, 0, "rename over a directory");
	must(rmdir(e), "rmdir");
	isino(e, 0, "rmdir");
}

static void
t_namecache(void)
{
	static const char *names[] = { "f", "g", "d", "e", "d/f", "e/d",
	    "e/d/f", "d/..", "e/d/.." };
	char name[32], p[8];
	struct stat sb;
	pid_t look[6];
	int c, i, st, n = count > 0 ? count : 1500;

	must(mkdir("p", 0755), "mkdir");
	nameround("p");			/* alone */
	nameround("p");

	for (c = 0; c < 3; c++) {
		snprintf(p, sizeof(p), "p%d", c);
		must(mkdir(p, 0755), "mkdir");
	}
	for (c = 0; c < 6; c++) {
		switch (look[c] = fork()) {
		case -1:
			err(1, "fork");
		case 0:
			srnd(seed * 100 + c);
			for (;;) {
				snprintf(name, sizeof(name), "p%d/%s", c % 3,
				    names[rnd(sizeof(names) / sizeof(names[0]))]);
				if (stat(name, &sb) == -1 && errno != ENOENT)
					err(1, "FAIL: stat %s", name);
			}
		}
	}
	for (c = 0; c < 3; c++) {
		switch (fork()) {
		case -1:
			err(1, "fork");
		case 0:
			snprintf(p, sizeof(p), "p%d", c);
			for (i = 0; i < n; i++)
				nameround(p);
			_exit(0);
		}
	}
	for (c = 0; c < 3; c++)
		if (wait(&st) == -1 || st != 0)
			ok(0, "a process failed");
	for (c = 0; c < 6; c++) {
		kill(look[c], SIGKILL);
		waitpid(look[c], NULL, 0);
	}
}

static void
t_link(void)
{
	struct stat a, b;
	char name[64];
	int i, n = 50;

	mkfile("f", 40000, 1);
	must(link("f", "g"), "link f g");
	must(stat("f", &a), "stat");
	must(stat("g", &b), "stat");
	ok(a.st_ino == b.st_ino && a.st_nlink == 2 && b.st_nlink == 2,
	    "two links, one file");
	fails(link("f", "g"), EEXIST, "link over an existing name");
	must(chmod("g", 0600), "chmod");
	must(truncate("g", 2 * BLK), "truncate");
	must(stat("f", &a), "stat");
	ok((a.st_mode & 07777) == 0600 && a.st_size == 2 * BLK,
	    "change made through one name shows in the other");
	must(unlink("f"), "unlink the first name");
	ok(isfile("g", 2 * BLK, 1), "data is still there");
	must(stat("g", &a), "stat");
	ok(a.st_nlink == 1, "link count back to 1");

	must(mkdir("d", 0755), "mkdir");
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "d/l%d", i);
		must(link("g", name), name);
	}
	must(unlink("g"), "unlink");
	for (i = 0; i < n - 1; i++) {
		snprintf(name, sizeof(name), "d/l%d", i);
		must(unlink(name), name);
	}
	snprintf(name, sizeof(name), "d/l%d", n - 1);
	ok(isfile(name, 2 * BLK, 1), "last link still has the data");
	fails(link("d", "e"), EPERM, "link of a directory");
}

static void
t_names(void)
{
	char longname[NAME_MAX + 2], target[PATH_MAX], buf[PATH_MAX];
	static const int len[] = { 1, 1023, 4096, 0 };
	ssize_t r;
	int i, fd;

	memset(longname, 'n', sizeof(longname));
	longname[NAME_MAX] = '\0';
	fd = open(longname, O_WRONLY | O_CREAT, 0644);
	ok(fd != -1, "name of %d bytes: %s", NAME_MAX,
	    fd == -1 ? strerror(errno) : "");
	if (fd != -1)
		close(fd);
	longname[NAME_MAX] = 'n';
	longname[NAME_MAX + 1] = '\0';
	fails(open(longname, O_WRONLY | O_CREAT, 0644), ENAMETOOLONG,
	    "name that is too long");
	errno = 0;
	ok(pathconf(".", _PC_NAME_MAX) > 0, "pathconf(_PC_NAME_MAX): %s",
	    strerror(errno));

	for (i = 0; len[i] != 0; i++) {
		if (len[i] >= PATH_MAX)
			continue;
		memset(target, 't', len[i]);
		target[len[i]] = '\0';
		unlink("l");
		must(symlink(target, "l"), "symlink");
		r = readlink("l", buf, sizeof(buf));
		ok(r == len[i] && memcmp(buf, target, r) == 0,
		    "symlink to a name of %d bytes", len[i]);
	}
	must(mkfifo("fifo", 0644), "mkfifo");
	ok(exists("fifo"), "fifo");
}

/* ---- directories ---- */

static void
t_readdir(void)
{
	struct dirent *de;
	char name[64], *seen;
	DIR *d;
	int i, x, n = count > 0 ? count : 5000, bad = 0;

	if ((seen = calloc(n, 1)) == NULL)
		err(1, "calloc");
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "a_fairly_long_name.%d", i);
		mkfile(name, 0, 0);
	}
	if ((d = opendir(".")) == NULL)
		err(1, "FAIL: opendir");
	while ((de = readdir(d)) != NULL) {
		if (sscanf(de->d_name, "a_fairly_long_name.%d", &x) != 1)
			continue;
		if (x < 0 || x >= n || seen[x]++)
			bad++;
	}
	for (i = 0; i < n; i++)
		if (!seen[i])
			bad++;
	ok(bad == 0, "every entry once: %d missing or repeated", bad);

	rewinddir(d);
	for (i = 0; (de = readdir(d)) != NULL; i++)
		;
	ok(i >= n, "rewinddir: %d entries of %d", i, n);

	/* what rm -r does: delete while reading */
	rewinddir(d);
	while ((de = readdir(d)) != NULL)
		if (strncmp(de->d_name, "a_f", 3) == 0)
			must(unlink(de->d_name), de->d_name);
	closedir(d);
	ok(countdir(".") == 0, "unlink while reading: %d left", countdir("."));
	free(seen);
}

/* two programs reading one directory at the same time */
static void
t_readdir2(void)
{
	char name[64];
	DIR *a, *b;
	int i, na = 0, nb = 0, ea, eb, n = 10000;

	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "a_fairly_long_name.%d", i);
		mkfile(name, 0, 0);
	}
	if ((a = opendir(".")) == NULL)
		err(1, "FAIL: opendir");
	for (i = 0; i < 10 && readdir(a) != NULL; i++)
		na++;
	if ((b = opendir(".")) == NULL)
		err(1, "FAIL: opendir");
	errno = 0;
	while (readdir(b) != NULL)
		nb++;
	eb = errno;
	errno = 0;
	while (readdir(a) != NULL)
		na++;
	ea = errno;
	ok(nb >= n, "second reader: %d of %d entries: %s", nb, n, strerror(eb));
	ok(na >= n, "first reader: %d of %d entries: %s", na, n, strerror(ea));
	closedir(a);
	closedir(b);
}

/*
 * telldir() and seekdir(); more readers of one directory than gefs keeps
 * places for; names made while reading; "." and ".."; d_type and
 * d_fileno against lstat().
 */
static void
t_seekdir(void)
{
	struct mark { long pos; char name[64]; } mark[64];
	struct dirent *de;
	struct stat st, sd;
	char name[64], *seen;
	DIR *d, *r[10];
	int i, j, x, n = 3000, nmark = 0, bad = 0, dots = 0, left, half;
	long pos;

	if ((seen = calloc(10 * n, 1)) == NULL)
		err(1, "calloc");
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "a_fairly_long_name.%d", i);
		mkfile(name, 0, 0);
	}
	must(mkdir("sub", 0755), "mkdir");
	must(symlink("nowhere", "link"), "symlink");
	must(mkfifo("fifo", 0644), "mkfifo");
	must(stat(".", &sd), "stat .");

	if ((d = opendir(".")) == NULL)
		err(1, "FAIL: opendir");
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, "..") == 0) {
			dots++;
			if (de->d_type != DT_DIR || de->d_fileno == 0)
				bad++;
			continue;
		}
		if (strcmp(de->d_name, ".") == 0)
			dots++;
		if (lstat(de->d_name, &st) == -1 ||
		    de->d_fileno != st.st_ino ||
		    de->d_type != IFTODT(st.st_mode)) {
			if (verbose)
				printf("%s: d_fileno %llu d_type %d\n",
				    de->d_name, (unsigned long long)de->d_fileno,
				    de->d_type);
			bad++;
		}
	}
	ok(dots == 2, "\".\" and \"..\": %d of them", dots);
	ok(bad == 0, "d_fileno and d_type: %d wrong", bad);
	ok(sd.st_ino != 0, "inode number of the directory: %llu",
	    (unsigned long long)sd.st_ino);

	/* telldir and seekdir */
	rewinddir(d);
	for (i = 0; ; i++) {
		pos = telldir(d);
		if ((de = readdir(d)) == NULL)
			break;
		if (i % 47 == 0 && nmark < 64) {
			mark[nmark].pos = pos;
			strlcpy(mark[nmark].name, de->d_name,
			    sizeof(mark[nmark].name));
			nmark++;
		}
	}
	for (bad = j = 0; j < 300; j++) {
		x = rnd(nmark);
		seekdir(d, mark[x].pos);
		if ((de = readdir(d)) == NULL ||
		    strcmp(de->d_name, mark[x].name) != 0)
			bad++;
	}
	ok(bad == 0, "seekdir: %d of 300 wrong", bad);
	closedir(d);

	/* ten readers, one entry at a time each */
	for (j = 0; j < 10; j++)
		if ((r[j] = opendir(".")) == NULL)
			err(1, "FAIL: opendir");
	for (left = 10; left > 0; )
		for (j = 0; j < 10; j++) {
			if (r[j] == NULL)
				continue;
			if ((de = readdir(r[j])) == NULL) {
				closedir(r[j]);
				r[j] = NULL;
				left--;
			} else if (sscanf(de->d_name, "a_fairly_long_name.%d",
			    &x) == 1 && x >= 0 && x < n)
				seen[j * n + x]++;
		}
	for (bad = i = 0; i < 10 * n; i++)
		if (seen[i] != 1)
			bad++;
	ok(bad == 0, "ten readers: %d entries missing or repeated", bad);

	/* new names while reading: the old ones still come once */
	memset(seen, 0, n);
	if ((d = opendir(".")) == NULL)
		err(1, "FAIL: opendir");
	for (half = 0; half < n / 2 && (de = readdir(d)) != NULL; )
		if (sscanf(de->d_name, "a_fairly_long_name.%d", &x) == 1 &&
		    x >= 0 && x < n) {
			seen[x]++;
			half++;
		}
	for (i = 0; i < 500; i++) {
		snprintf(name, sizeof(name), "new.%d", i);
		mkfile(name, 0, 0);
	}
	while ((de = readdir(d)) != NULL)
		if (sscanf(de->d_name, "a_fairly_long_name.%d", &x) == 1 &&
		    x >= 0 && x < n)
			seen[x]++;
	closedir(d);
	for (bad = i = 0; i < n; i++)
		if (seen[i] != 1)
			bad++;
	ok(bad == 0, "names made while reading: %d old ones missing or "
	    "repeated", bad);
	free(seen);
}

/* ---- link counts of directories ---- */

/* subdirectories, from readdir() */
static int
nsubdir(const char *name)
{
	struct dirent *de;
	DIR *d;
	int n = 0;

	if ((d = opendir(name)) == NULL)
		err(1, "FAIL: opendir %s", name);
	while ((de = readdir(d)) != NULL)
		if (de->d_type == DT_DIR && strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			n++;
	closedir(d);
	return n;
}

/* the link count of a directory is 2 and one for each subdirectory */
static void
nlinkok(const char *name, int want, const char *what)
{
	struct stat st;

	must(stat(name, &st), name);
	if (want < 0)
		want = 2 + nsubdir(name);
	ok(st.st_nlink == (nlink_t)want, "%s: %s has %u links, "
	    "not %d", what, name, (unsigned)st.st_nlink, want);
}

static void
t_nlink(void)
{
	struct stat st;
	char name[64];
	pid_t pid;
	int i, fd;

	must(mkdir("a", 0755), "mkdir a");
	must(mkdir("b", 0755), "mkdir b");
	nlinkok("a", 2, "new");
	for (i = 0; i < 20; i++) {
		snprintf(name, sizeof(name), "a/d%d", i);
		must(mkdir(name, 0755), name);
	}
	mkfile("a/f", 0, 0);
	nlinkok("a", 22, "20 subdirectories");
	nlinkok(".", 4, "a and b");
	nlinkok("a/d5", 2, "empty");
	/* to another directory, a new name, over an empty one */
	must(rename("a/d0", "b/d0"), "rename a/d0 b/d0");
	nlinkok("a", 21, "one moved out");
	nlinkok("b", 3, "one moved in");
	must(rename("a/d1", "a/e1"), "rename a/d1 a/e1");
	nlinkok("a", 21, "renamed in place");
	must(mkdir("b/empty", 0755), "mkdir b/empty");
	must(rename("a/d2", "b/empty"), "rename a/d2 b/empty");
	nlinkok("a", 20, "moved over an empty one");
	nlinkok("b", 4, "an empty one replaced");
	must(mkdir("a/d4/x", 0755), "mkdir a/d4/x");
	must(rename("a/d3", "a/d4/x"), "rename a/d3 a/d4/x");
	nlinkok("a", 19, "over an empty one, below");
	nlinkok("a/d4", 3, "replaced below");
	must(rmdir("a/d5"), "rmdir a/d5");
	nlinkok("a", 18, "rmdir");
	/* files do not count, failures change nothing */
	must(rename("a/f", "b/f"), "rename a/f b/f");
	ok(mkdir("a/d6", 0755) == -1 && errno == EEXIST, "mkdir of a name "
	    "there");
	ok(rmdir("a/d4") == -1, "rmdir of a full directory");
	ok(rename("b/f", "a/d6") == -1, "rename of a file over a directory");
	nlinkok("a", 18, "after failures");
	nlinkok("b", 4, "after failures");
	nlinkok("a", -1, "as readdir() has it");
	nlinkok("b", -1, "as readdir() has it");
	/* a directory that is gone */
	must(mkdir("g", 0755), "mkdir g");
	fd = must(open("g", O_RDONLY), "open g");
	must(rmdir("g"), "rmdir g");
	must(fstat(fd, &st), "fstat g");
	ok(st.st_nlink == 0, "removed directory has %u links",
	    (unsigned)st.st_nlink);
	close(fd);
	nlinkok(".", 4, "g removed");

	/* stat() while another makes and removes directories */
	must(mkdir("c", 0755), "mkdir c");
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		for (i = 0; i < 3000; i++) {
			snprintf(name, sizeof(name), "c/x%d", i % 50);
			if (mkdir(name, 0755) == -1)
				rmdir(name);
		}
		_exit(0);
	}
	while (waitpid(pid, NULL, WNOHANG) == 0)
		must(stat("c", &st), "stat c");
	nlinkok("c", -1, "after a race");
}

/* after a remount the counts come from the disk, the same */
static void
t_nlinkcheck(void)
{
	nlinkok("a", 18, "after remount");
	nlinkok("b", 4, "after remount");
	nlinkok("c", -1, "after remount");
	nlinkok("a/d4", 3, "after remount");
	nlinkok(".", 5, "after remount");
}

/* ---- file contents ---- */

static void
t_truncate(void)
{
	static const off_t sizes[] = { 0, 1, 100, BLK - 1, BLK, BLK + 1,
	    3 * BLK, 3 * BLK + 77, 20 * BLK };
	char *buf;
	struct stat st;
	size_t i;
	int fd;

	if ((buf = malloc(64 * BLK)) == NULL)
		err(1, "malloc");
	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		mkfile("f", 10 * BLK + 123, 1);
		must(truncate("f", sizes[i]), "truncate");
		must(stat("f", &st), "stat");
		ok(st.st_size == sizes[i], "truncate to %lld",
		    (long long)sizes[i]);
		if (sizes[i] <= 10 * BLK + 123)
			ok(isfile("f", sizes[i], 1), "data after truncate to "
			    "%lld", (long long)sizes[i]);
	}
	/* open with O_TRUNC, then write right away, many times */
	for (i = 0; i < 200; i++) {
		mkfile("t", 5 * BLK + i, i);
		if (!isfile("t", 5 * BLK + i, i)) {
			ok(0, "O_TRUNC and rewrite, round %zu", i);
			break;
		}
	}
	/* a hole made by growing a file reads as zeros */
	mkfile("g", BLK, 1);
	must(truncate("g", 30 * BLK), "truncate");
	fd = must(open("g", O_RDONLY), "open");
	ok(pread(fd, buf, 29 * BLK, BLK) == 29 * BLK && iszero(buf, 29 * BLK),
	    "grown part is zero");
	close(fd);
	free(buf);
}

/* old data must not come back when a file is cut short and then grows */
static void
t_staletail(void)
{
	char buf[BLK];
	int fd;

	mkfile("f", BLK, 1);
	must(truncate("f", 100), "truncate");
	must(truncate("f", BLK), "truncate");
	fd = must(open("f", O_RDWR), "open");
	must(pread(fd, buf, BLK, 0), "pread");
	ok(iszero(buf + 100, BLK - 100), "cut to 100 bytes, then grown: "
	    "new part is zero");
	close(fd);

	mkfile("f", BLK, 1);
	fd = must(open("f", O_RDWR), "open");
	must(ftruncate(fd, 100), "ftruncate");
	xwrite(fd, "x", 1, 5000);
	must(pread(fd, buf, 5000, 0), "pread");
	ok(iszero(buf + 100, 4900), "cut to 100 bytes, then written at 5000: "
	    "gap is zero");
	close(fd);

	/* the new end is in another block, and the old one in a later one */
	mkfile("f", 3 * BLK, 1);
	fd = must(open("f", O_RDWR), "open");
	must(ftruncate(fd, BLK + 100), "ftruncate");
	xwrite(fd, "x", 1, 5 * BLK);
	must(pread(fd, buf, BLK, BLK), "pread");
	ok(iszero(buf + 100, BLK - 100), "cut, then written 4 blocks on: "
	    "gap is zero");
	must(pread(fd, buf, BLK, 2 * BLK), "pread");
	ok(iszero(buf, BLK), "cut, then written 4 blocks on: "
	    "block that was cut off is zero");
	close(fd);
}

static void
t_sparse(void)
{
	static const off_t off[] = { 0, 5 * BLK + 17, 1LL << 30,
	    (1LL << 32) + 5 };
	char buf[300], in[300], z[BLK];
	struct stat st;
	size_t i, n = sizeof(off) / sizeof(off[0]);
	int fd;

	fd = must(open("f", O_RDWR | O_CREAT, 0644), "open");
	for (i = 0; i < n; i++) {
		pattern(buf, sizeof(buf), off[i], 5);
		xwrite(fd, buf, sizeof(buf), off[i]);
	}
	for (i = 0; i < n; i++) {
		pattern(buf, sizeof(buf), off[i], 5);
		ok(pread(fd, in, sizeof(in), off[i]) == sizeof(in) &&
		    memcmp(in, buf, sizeof(in)) == 0, "data at %lld",
		    (long long)off[i]);
	}
	ok(pread(fd, z, BLK, 1LL << 31) == BLK && iszero(z, BLK),
	    "hole reads as zeros");
	must(fstat(fd, &st), "fstat");
	ok(st.st_size == off[n - 1] + (off_t)sizeof(buf), "size");
	must(ftruncate(fd, 1LL << 30), "ftruncate");
	close(fd);
	must(unlink("f"), "unlink");
	mkfile("g", 10, 1);
	must(truncate("g", 0), "truncate after the unlink");
}

/* temporary files: open, unlink, keep using it */
static void
t_unlinked(void)
{
	char buf[2 * BLK], in[2 * BLK], *p;
	struct stat st;
	int fd, i;

	mkfile("f", 2 * BLK, 1);
	fd = must(open("f", O_RDWR), "open");
	must(unlink("f"), "unlink");
	sync();
	usleep(500000);			/* let the blocks be freed */
	pattern(buf, sizeof(buf), 0, 1);
	memset(in, 0, sizeof(in));
	ok(pread(fd, in, sizeof(in), 0) == sizeof(in) &&
	    memcmp(buf, in, sizeof(in)) == 0, "read after unlink");
	errno = 0;
	ok(pwrite(fd, buf, 100, 0) == 100, "write after unlink: %s",
	    strerror(errno));
	errno = 0;
	ok(ftruncate(fd, 10) == 0, "ftruncate after unlink: %s",
	    strerror(errno));
	ok(fstat(fd, &st) == 0 && st.st_nlink == 0, "link count is 0");
	close(fd);

	/* the same for a file that loses its name to a rename */
	mkfile("a", 2 * BLK, 1);
	mkfile("b", 10, 2);
	fd = must(open("a", O_RDONLY), "open");
	must(rename("b", "a"), "rename");
	sync();
	usleep(500000);
	memset(in, 0, sizeof(in));
	ok(pread(fd, in, sizeof(in), 0) == sizeof(in) &&
	    memcmp(buf, in, sizeof(in)) == 0, "read after being replaced");
	close(fd);

	/* one that grows after it is deleted, like a temporary file */
	fd = must(open("c", O_RDWR | O_CREAT, 0644), "open");
	must(unlink("c"), "unlink");
	for (i = 0; i < 200; i++) {
		pattern(buf, BLK, i * BLK, 3);
		xwrite(fd, buf, BLK, i * BLK);
	}
	sync();
	for (i = 0; i < 200; i++) {
		pattern(buf, BLK, i * BLK, 3);
		if (pread(fd, in, BLK, i * BLK) != BLK ||
		    memcmp(buf, in, BLK) != 0)
			break;
	}
	ok(i == 200, "grown after unlink: block %d", i);
	ok(fstat(fd, &st) == 0 && st.st_size == 200 * BLK, "its size");
	close(fd);

	/* a mapping keeps it too */
	mkfile("m", 2 * BLK, 4);
	fd = must(open("m", O_RDONLY), "open");
	if ((p = mmap(NULL, 2 * BLK, PROT_READ, MAP_SHARED, fd, 0)) ==
	    MAP_FAILED)
		err(1, "FAIL: mmap");
	close(fd);
	must(unlink("m"), "unlink");
	sync();
	usleep(500000);
	pattern(buf, sizeof(buf), 0, 4);
	ok(memcmp(p, buf, sizeof(buf)) == 0, "mapping of a deleted file");
	munmap(p, 2 * BLK);

	/* with two names, only the last one counts */
	mkfile("h1", 2 * BLK, 5);
	must(link("h1", "h2"), "link");
	fd = must(open("h1", O_RDWR), "open");
	must(unlink("h1"), "unlink");
	ok(fstat(fd, &st) == 0 && st.st_nlink == 1, "link count is 1");
	must(unlink("h2"), "unlink");
	ok(fstat(fd, &st) == 0 && st.st_nlink == 0, "link count is 0");
	sync();
	pattern(buf, sizeof(buf), 0, 5);
	ok(pread(fd, in, sizeof(in), 0) == sizeof(in) &&
	    memcmp(buf, in, sizeof(in)) == 0, "read, both names deleted");
	ok(fchmod(fd, 0600) == 0, "fchmod after unlink");
	close(fd);
}

/*
 * Some make, replace and delete files while others open and read them.
 * A file that can be opened must be complete.
 */
static void
t_openrace(void)
{
	char name[16], tmp[16], *buf, *want;
	int p, i, fd, st, op, n = count > 0 ? count : 4000;
	size_t len = 3 * BLK;

	mkfile("always", len, 1);
	for (p = 0; p < 6; p++) {
		switch (fork()) {
		case -1:
			err(1, "fork");
		case 0:
			break;
		default:
			continue;
		}
		srnd(seed * 100 + p);
		if ((buf = malloc(len)) == NULL || (want = malloc(len)) == NULL)
			err(1, "malloc");
		snprintf(tmp, sizeof(tmp), "tmp%d", p);
		for (i = 0; i < n; i++) {
			snprintf(name, sizeof(name), "f%u", rnd(4));
			op = p < 3 ? rnd(3) : 3;
			if (op == 0)
				strlcpy(name, "always", sizeof(name));
			if (op < 2) {
				mkfile(tmp, len, rnd(200));
				if (rename(tmp, name) == -1)
					err(1, "FAIL: rename");
			} else if (op == 2) {
				if (unlink(name) == -1 && errno != ENOENT)
					err(1, "FAIL: unlink");
			} else {
				/* "always" is replaced, but never deleted */
				if (rnd(3) == 0)
					strlcpy(name, "always", sizeof(name));
				if ((fd = open(name, O_RDONLY)) == -1) {
					if (errno == ENOENT && name[0] == 'f')
						continue;
					err(1, "FAIL: open");
				}
				if (rnd(4) == 0)
					usleep(rnd(20000));
				if (read(fd, buf, len) != (ssize_t)len)
					errx(1, "FAIL: short read");
				/* the seed follows from the first byte */
				for (st = 0; st < 256; st++)
					if ((char)(st * 13) == buf[0])
						break;
				pattern(want, len, 0, st);
				if (memcmp(buf, want, len) != 0)
					errx(1, "FAIL: wrong data");
				close(fd);
			}
		}
		_exit(0);
	}
	for (p = 0; p < 6; p++)
		if (wait(&st) == -1 || st != 0)
			ok(0, "a process failed");
}

static void
t_append(void)
{
	char rec[64], *seen;
	int fd, i, p, np = 4, n = 500, st, bad = 0;
	struct stat sb;

	for (p = 0; p < np; p++) {
		switch (fork()) {
		case -1:
			err(1, "fork");
		case 0:
			fd = must(open("log", O_WRONLY | O_CREAT | O_APPEND,
			    0644), "open");
			for (i = 0; i < n; i++) {
				memset(rec, '.', sizeof(rec));
				snprintf(rec, sizeof(rec), "%d", p * n + i);
				if (write(fd, rec, sizeof(rec)) != sizeof(rec))
					err(1, "FAIL: write");
			}
			_exit(0);
		}
	}
	for (p = 0; p < np; p++)
		if (wait(&st) == -1 || st != 0)
			ok(0, "writer failed");
	must(stat("log", &sb), "stat");
	ok(sb.st_size == (off_t)(np * n * sizeof(rec)),
	    "size %lld after %d appends", (long long)sb.st_size, np * n);
	if ((seen = calloc(np * n, 1)) == NULL)
		err(1, "calloc");
	fd = must(open("log", O_RDONLY), "open");
	while (read(fd, rec, sizeof(rec)) == sizeof(rec)) {
		i = atoi(rec);
		if (i < 0 || i >= np * n || seen[i]++)
			bad++;
	}
	ok(bad == 0, "every record once");
	close(fd);
	free(seen);
}

/* a file that was mapped, is rewritten, and is then mapped again */
/*
 * read and write between a file and a mapping of itself: as on ffs
 * the copy fails with EFAULT when the page has to be read in, as that
 * would need the file's lock again; it must not hang, nor panic, also
 * with a writer waiting for that lock.
 */
#define MSLEN	(40 * BLK)
static void
t_mmapself(void)
{
	char *m;
	pid_t pid[5];
	int fd, i, p, n, r, bad = 0, st;

	mkfile("f", MSLEN, 7);
	fd = must(open("f", O_RDWR), "open f");
	for (i = 0; i < 20; i++) {
		m = mmap(NULL, MSLEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		    0);
		if (m == MAP_FAILED)
			err(1, "FAIL: mmap");
		r = pread(fd, m + (i % 10) * BLK, 5 * BLK, (i + 13) % 30 * BLK);
		if (r != 5 * BLK && !(r == -1 && errno == EFAULT))
			bad++;
		r = pwrite(fd, m + (i + 5) % 30 * BLK, 2 * BLK, i % 20 * BLK);
		if (r != 2 * BLK && !(r == -1 && errno == EFAULT))
			bad++;
		must(munmap(m, MSLEN), "munmap");
	}
	ok(bad == 0, "alone: %d answers neither done nor EFAULT", bad);

	/* three read into their mapping, two write, one from its mapping */
	for (p = 0; p < 5; p++) {
		if ((pid[p] = fork()) == -1)
			err(1, "fork");
		if (pid[p] != 0)
			continue;
		srnd(seed * 7919 + p);
		for (i = 0; i < 1500; i++) {
			if (p == 4) {
				if (pwrite(fd, "xyz", 3, rnd(MSLEN)) != 3)
					_exit(1);
				continue;
			}
			m = mmap(NULL, MSLEN, PROT_READ | PROT_WRITE,
			    MAP_SHARED, fd, 0);
			if (m == MAP_FAILED)
				_exit(1);
			if (p < 3)
				r = pread(fd, m + rnd(30) * BLK, 5 * BLK,
				    rnd(30) * BLK);
			else
				r = pwrite(fd, m + rnd(30) * BLK, BLK,
				    rnd(30) * BLK);
			if (r == -1 && errno != EFAULT)
				_exit(1);
			munmap(m, MSLEN);
		}
		_exit(0);
	}
	for (n = 0, i = 0; i < 600 && n < 5; i++) {
		for (p = 0; p < 5; p++)
			if (pid[p] != 0 && waitpid(pid[p], &st, WNOHANG) ==
			    pid[p]) {
				if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
					bad++;
				pid[p] = 0;
				n++;
			}
		if (n < 5)
			usleep(100000);
	}
	ok(n == 5, "readers and writers: %d of 5 still running after 60 s",
	    5 - n);
	ok(bad == 0, "readers and writers: %d failed", bad);
	for (p = 0; p < 5; p++)
		if (pid[p] != 0)
			kill(pid[p], SIGKILL);
	close(fd);
}

static void
t_mmap(void)
{
	char *p, *buf;
	int fd, i;
	size_t len = 4 * BLK;

	if ((buf = malloc(2 * len)) == NULL)
		err(1, "malloc");
	fd = must(open("f", O_RDWR | O_CREAT, 0644), "open");
	for (i = 0; i < 4; i++) {
		pattern(buf, len, 0, i);
		xwrite(fd, buf, len, 0);
		if ((p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0)) ==
		    MAP_FAILED)
			err(1, "FAIL: mmap");
		ok(memcmp(p, buf, len) == 0, "mapping shows write number %d",
		    i + 1);
		munmap(p, len);
	}
	/* now a longer file: the new part must be there too */
	pattern(buf, 2 * len, 0, 9);
	xwrite(fd, buf, 2 * len, 0);
	if ((p = mmap(NULL, 2 * len, PROT_READ, MAP_SHARED, fd, 0)) ==
	    MAP_FAILED)
		err(1, "FAIL: mmap");
	ok(memcmp(p, buf, len) == 0, "mapping of a longer file, old part");
	switch (fork()) {		/* this may be a SIGBUS */
	case -1:
		err(1, "fork");
	case 0:
		_exit(memcmp(p + len, buf + len, len) != 0);
	}
	must(wait(&i), "wait");
	ok(i == 0, "mapping of a longer file, new part: %s",
	    WIFSIGNALED(i) ? strsignal(WTERMSIG(i)) : "contents");
	munmap(p, 2 * len);

	/* store through a mapping, read with read */
	if ((p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) ==
	    MAP_FAILED)
		err(1, "FAIL: mmap");
	pattern(p, len, 0, 77);
	must(msync(p, len, MS_SYNC), "msync");
	must(munmap(p, len), "munmap");
	must(pread(fd, buf, len, 0), "pread");
	if ((p = malloc(len)) == NULL)
		err(1, "malloc");
	pattern(p, len, 0, 77);
	ok(memcmp(p, buf, len) == 0, "read shows a store through a mapping");
	close(fd);
}

/* replace a program, then run it */
static void
t_exec(void)
{
	char out[64];
	FILE *f;
	int i;

	must(system("cp /usr/bin/true prog && ./prog"), "system");
	for (i = 0; i < 3; i++) {
		ok(system("cat /usr/bin/true >prog && ./prog") == 0,
		    "run true");
		ok(system("cat /bin/echo >prog") == 0, "cat");
		if ((f = popen("./prog hello 2>&1", "r")) == NULL)
			err(1, "popen");
		out[0] = '\0';
		fgets(out, sizeof(out), f);
		pclose(f);
		ok(strcmp(out, "hello\n") == 0, "run echo: \"%.*s\"",
		    (int)strcspn(out, "\n"), out);
	}

	/* deleted while it runs: the rest of it is still read from the file */
	ok(system("cp /usr/bin/perl big && "
	    "{ ./big -e 'sleep 2; require POSIX; print sin(1) > 0 ? "
	    "\"fine\\n\" : \"\"' >out & } && sleep 1 && rm big && sync && "
	    "wait $! && grep -q fine out") == 0, "program deleted while it runs");

	/* and nobody may write to it then */
	ok(system("cp /bin/sleep s && { ./s 2 & } && sleep 1 && "
	    "! (echo x >s) 2>/dev/null; r=$?; wait; exit $r") == 0,
	    "write to a running program is refused");
}

/* set an old mtime on dir, do something in it: the mtime is new */
#define mtimechg(dir, what, op) do {					\
	struct timespec ts_[2] = { { 1000000000, 0 }, { 2000000000, 0 } };	\
	struct stat st_;						\
									\
	must(utimensat(AT_FDCWD, dir, ts_, 0), "utimensat");		\
	must(op, what);							\
	must(stat(dir, &st_), "stat");					\
	ok(st_.st_mtim.tv_sec != 2000000000, "%s changes the "		\
	    "directory's mtime", what);					\
} while (0)

static void
t_attr(void)
{
	struct timespec ts[2] = { { 1000000000, 123456789 }, { 2000000000, 5 } };
	struct stat a, b;

	mkfile("f", 10, 1);
	must(utimensat(AT_FDCWD, "f", ts, 0), "utimensat");
	must(stat("f", &a), "stat");
	ok(a.st_atim.tv_sec == ts[0].tv_sec && a.st_mtim.tv_sec ==
	    ts[1].tv_sec, "times are kept");
	must(chmod("f", 04751), "chmod");
	must(stat("f", &a), "stat");
	ok((a.st_mode & 07777) == 04751, "mode is kept");
	must(mkdir("d", 0755), "mkdir");
	must(utimensat(AT_FDCWD, "d", ts, 0), "utimensat");
	mkfile("d/f", 1, 1);
	must(stat("d", &a), "stat");
	ok(a.st_mtim.tv_sec != ts[1].tv_sec,
	    "making a file changes the directory's mtime");
	must(utimensat(AT_FDCWD, "d", ts, 0), "utimensat");
	must(unlink("d/f"), "unlink");
	must(stat("d", &a), "stat");
	ok(a.st_mtim.tv_sec != ts[1].tv_sec,
	    "removing a file changes the directory's mtime");
	must(mkdir("e", 0755), "mkdir");
	mkfile("d/f", 1, 1);
	mtimechg("d", "mkdir", mkdir("d/s", 0755));
	mtimechg("d", "rmdir", rmdir("d/s"));
	mtimechg("d", "rename in it", rename("d/f", "d/f2"));
	mtimechg("d", "link", link("d/f2", "d/f3"));
	must(utimensat(AT_FDCWD, "e", ts, 0), "utimensat");
	mtimechg("d", "rename to another", rename("d/f2", "e/f2"));
	must(stat("e", &a), "stat");
	ok(a.st_mtim.tv_sec != ts[1].tv_sec, "rename to another directory "
	    "changes its mtime");
	mkfile("g", 1, 1);
	must(stat("f", &a), "stat");
	must(stat("g", &b), "stat");
	ok(a.st_ino != b.st_ino, "inode numbers differ");
	must(stat(".", &b), "stat");
	ok(a.st_dev == b.st_dev, "device numbers agree");
}

/* file flags must either work or be refused, not be ignored */
static void
t_chflags(void)
{
	struct stat st;
	struct timeval tv[2] = { { 1, 0 }, { 1, 0 } };
	int mib[2] = { CTL_KERN, KERN_SECURELVL }, level, fd, status;
	size_t len = sizeof(level);
	pid_t pid;
	char buf[100];

	mkfile("f", 10, 1);
	if (chflags("f", UF_NODUMP) == -1) {
		ok(errno == EOPNOTSUPP, "chflags: %s", strerror(errno));
		return;
	}
	must(stat("f", &st), "stat");
	ok(st.st_flags == UF_NODUMP, "chflags works but the flag is not set");
	must(chflags("f", 0), "chflags");
	must(stat("f", &st), "stat");
	ok(st.st_flags == 0, "flags not cleared: %#x", st.st_flags);

	/* immutable: no writing, no names, no attributes */
	must(chflags("f", UF_IMMUTABLE), "chflags uchg");
	fails(open("f", O_WRONLY), EPERM, "open immutable for writing");
	fails(open("f", O_RDWR | O_APPEND), EPERM, "open immutable to append");
	fails(truncate("f", 0), EPERM, "truncate immutable");
	fails(unlink("f"), EPERM, "unlink immutable");
	fails(rename("f", "g"), EPERM, "rename immutable");
	fails(link("f", "g"), EPERM, "link immutable");
	fails(chmod("f", 0600), EPERM, "chmod immutable");
	fails(chown("f", 1, 1), EPERM, "chown immutable");
	fails(utimes("f", tv), EPERM, "utimes immutable");
	ok(access("g", F_OK) == -1, "g was made");
	ok(isfile("f", 10, 1), "immutable file changed");
	must(chflags("f", 0), "chflags nouchg");
	must(chmod("f", 0600), "chmod after nouchg");
	must(unlink("f"), "unlink after nouchg");

	/* append-only: written only at the end, and kept */
	mkfile("a", 10, 2);
	must(chflags("a", UF_APPEND), "chflags uappnd");
	fails(open("a", O_WRONLY), EPERM, "open append-only without O_APPEND");
	fails(open("a", O_RDWR | O_TRUNC | O_APPEND), EPERM,
	    "open append-only with O_TRUNC");
	fails(truncate("a", 5), EPERM, "truncate append-only");
	fails(unlink("a"), EPERM, "unlink append-only");
	fails(rename("a", "b"), EPERM, "rename append-only");
	fails(link("a", "b"), EPERM, "link append-only");
	fails(chmod("a", 0600), EPERM, "chmod append-only");
	fd = must(open("a", O_WRONLY | O_APPEND), "open append-only O_APPEND");
	must(write(fd, "0123456789", 10), "append");
	/* pwrite(2) has an offset of its own: IO_APPEND is not set */
	fails(pwrite(fd, "abc", 3, 0), EPERM, "pwrite inside append-only");
	must(pwrite(fd, "abc", 3, 20), "pwrite at the end of append-only");
	must(close(fd), "close");
	must(stat("a", &st), "stat");
	ok(st.st_size == 23, "append-only file size %lld, expected 23",
	    (long long)st.st_size);
	fd = must(open("a", O_RDONLY), "open");
	ok(pread(fd, buf, 13, 10) == 13 && memcmp(buf, "0123456789abc", 13) == 0,
	    "appended data");
	must(close(fd), "close");
	must(chflags("a", 0), "chflags nouappnd");
	must(unlink("a"), "unlink after nouappnd");

	/* immutable directory: no new or removed names */
	must(mkdir("d", 0755), "mkdir");
	mkfile("d/y", 1, 3);
	must(chflags("d", UF_IMMUTABLE), "chflags uchg d");
	fails(open("d/x", O_WRONLY | O_CREAT, 0644), EPERM, "create in immutable");
	fails(mkdir("d/x", 0755), EPERM, "mkdir in immutable");
	fails(unlink("d/y"), EPERM, "unlink in immutable");
	fails(rename("d/y", "y"), EPERM, "rename out of immutable");
	must(chflags("d", 0), "chflags nouchg d");
	must(unlink("d/y"), "unlink");
	must(rmdir("d"), "rmdir");
	must(mkdir("d", 0755), "mkdir");
	must(chflags("d", UF_IMMUTABLE), "chflags uchg d");
	fails(rmdir("d"), EPERM, "rmdir immutable");
	must(chflags("d", 0), "chflags nouchg d");
	must(rmdir("d"), "rmdir");

	/* append-only directory: new names only */
	must(mkdir("e", 0755), "mkdir");
	must(chflags("e", UF_APPEND), "chflags uappnd e");
	mkfile("e/x", 1, 4);
	mkfile("y", 1, 5);
	fails(unlink("e/x"), EPERM, "unlink in append-only");
	fails(rename("e/x", "e/z"), EPERM, "rename in append-only");
	fails(rename("y", "e/x"), EPERM, "rename over a name in append-only");
	must(rename("y", "e/y"), "rename into append-only");
	must(chflags("e", 0), "chflags nouappnd e");
	must(unlink("e/x"), "unlink");
	must(unlink("e/y"), "unlink");
	must(rmdir("e"), "rmdir");

	/* hard links share the flags */
	mkfile("h", 10, 6);
	must(link("h", "h2"), "link");
	must(chflags("h", UF_IMMUTABLE | UF_NODUMP), "chflags linked");
	must(stat("h2", &st), "stat");
	ok(st.st_flags == (UF_IMMUTABLE | UF_NODUMP),
	    "other name of a linked file has flags %#x", st.st_flags);
	fails(unlink("h2"), EPERM, "unlink other name of immutable");

	/* the owner may change only the user flags */
	mkfile("u", 10, 7);
	must(chown("u", 32767, 32767), "chown");
	must(chflags("u", SF_ARCHIVED), "chflags arch");
	mkfile("r", 10, 8);
	if ((pid = must(fork(), "fork")) == 0) {
		if (setgid(32767) == -1 || setuid(32767) == -1)
			_exit(2);
		if (chflags("u", UF_NODUMP) == -1 ||
		    chflags("u", UF_NODUMP | SF_ARCHIVED | SF_IMMUTABLE) != -1 ||
		    errno != EPERM ||
		    chflags("r", UF_NODUMP) != -1 || errno != EPERM)
			_exit(1);
		_exit(0);
	}
	must(waitpid(pid, &status, 0), "waitpid");
	ok(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "owner flag changes wrong (%#x)", status);
	must(stat("u", &st), "stat");
	ok(st.st_flags == (SF_ARCHIVED | UF_NODUMP),
	    "owner's chflags gave %#x", st.st_flags);
	must(chflags("u", UF_IMMUTABLE), "chflags");	/* root: replaces all */
	must(stat("u", &st), "stat");
	ok(st.st_flags == UF_IMMUTABLE, "root's chflags gave %#x", st.st_flags);
	must(chflags("u", 0), "chflags");

	/* system flags: root may clear them only at securelevel <= 0 */
	if (sysctl(mib, 2, &level, &len, NULL, 0) == 0 && level <= 0) {
		must(chflags("r", SF_IMMUTABLE), "chflags schg");
		fails(unlink("r"), EPERM, "unlink schg");
		fails(open("r", O_WRONLY), EPERM, "open schg for writing");
		must(chflags("r", 0), "chflags noschg");
	}
	must(unlink("r"), "unlink");

	/* kept on disk: see t_chflagscheck */
	mkfile("p1", 10, 9);
	must(chflags("p1", UF_IMMUTABLE | UF_NODUMP | SF_ARCHIVED), "chflags");
	mkfile("p2", 10, 10);
	must(chflags("p2", UF_APPEND), "chflags");
	/* written and changed at once: the length must not be lost */
	mkfile("p3", 100000, 11);
	must(chflags("p3", UF_NODUMP), "chflags");
	must(chflags("h", UF_NODUMP | UF_APPEND), "chflags linked");
}

static void
t_chflagscheck(void)
{
	struct stat st;

	must(stat("p1", &st), "stat p1");
	ok(st.st_flags == (UF_IMMUTABLE | UF_NODUMP | SF_ARCHIVED),
	    "p1 flags %#x after remount", st.st_flags);
	must(stat("p2", &st), "stat p2");
	ok(st.st_flags == UF_APPEND, "p2 flags %#x after remount", st.st_flags);
	must(stat("p3", &st), "stat p3");
	ok(st.st_flags == UF_NODUMP, "p3 flags %#x after remount", st.st_flags);
	ok(isfile("p3", 100000, 11), "p3 contents after remount");
	must(stat("h2", &st), "stat h2");
	ok(st.st_flags == (UF_NODUMP | UF_APPEND),
	    "h2 flags %#x after remount", st.st_flags);
	fails(unlink("p1"), EPERM, "unlink immutable after remount");
	fails(open("p2", O_WRONLY), EPERM, "open append-only after remount");
	must(chflags("p1", 0), "chflags");
	must(chflags("p2", 0), "chflags");
	must(chflags("h", 0), "chflags");
}

/*
 * Blocks that were read stay held by the file (gefs_bcput() in the
 * kernel), once a sync made them clean; every change must still be
 * seen, through another descriptor and another name of the file too.
 */
#define BCSZ	(48 * BLK)
static void
bcread(int fd, const char *mem, size_t size, const char *what, int r)
{
	static char buf[BCSZ];
	ssize_t n;

	n = pread(fd, buf, BCSZ, 0);
	ok(n == (ssize_t)size && memcmp(buf, mem, size) == 0,
	    "round %d, after %s: read %zd of %zu, %s", r, what, n, size,
	    n == (ssize_t)size ? "different data" : "wrong size");
}

static void
t_bcache(void)
{
	static char mem[BCSZ], blk[BLK];
	size_t size = BCSZ, off, len;
	const char *what;
	int fd, rd, ln, r, i;
	char *p;

	srnd(seed);
	pattern(mem, BCSZ, 0, 1);
	mkfile("f", BCSZ, 1);
	must(link("f", "g"), "link");
	fd = must(open("f", O_RDWR), "open");
	rd = must(open("f", O_RDONLY), "open");
	ln = must(open("g", O_RDONLY), "open");
	for (r = 0; r < (count > 0 ? count : 60); r++) {
		sync();			/* clean blocks are the ones held */
		for (i = 0; i < 2; i++) {
			bcread(rd, mem, size, "sync", r);
			bcread(ln, mem, size, "sync, other name", r);
		}
		off = size > 0 ? rnd(size) : 0;
		switch (r % 5) {
		case 0:
			what = "a small write";
			len = MIN(1 + rnd(3000), BCSZ - off);
			pattern(blk, len, off, r + 7);
			xwrite(fd, blk, len, off);
			memcpy(mem + off, blk, len);
			if (off + len > size)
				size = off + len;
			break;
		case 1:
			what = "whole blocks";
			off &= ~(off_t)(BLK - 1);
			for (i = 0; i < 3 && off + BLK <= BCSZ; i++, off += BLK) {
				pattern(blk, BLK, off, r + 11);
				xwrite(fd, blk, BLK, off);
				memcpy(mem + off, blk, BLK);
				if (off + BLK > size)
					size = off + BLK;
			}
			break;
		case 2:
			what = "a cut";
			must(ftruncate(fd, off), "ftruncate");
			size = off;
			break;
		case 3:
			what = "growing";
			must(ftruncate(fd, BCSZ), "ftruncate");
			memset(mem + size, 0, BCSZ - size);
			size = BCSZ;
			break;
		default:
			what = "mmap";
			if (size == 0)
				continue;
			off = rnd(size);
			len = MIN(1 + rnd(2 * BLK), size - off);
			p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
			    fd, 0);
			if (p == MAP_FAILED)
				err(1, "FAIL: mmap");
			pattern(p + off, len, off, r + 13);
			pattern(mem + off, len, off, r + 13);
			must(msync(p, size, MS_SYNC), "msync");
			munmap(p, size);
			break;
		}
		bcread(rd, mem, size, what, r);
		bcread(ln, mem, size, what, r);
		bcread(fd, mem, size, what, r);
	}
	close(fd);
	close(rd);
	close(ln);
}

/*
 * Random operations on one file, compared with a copy in memory.
 * With "tail" the file may be cut in the middle of a block and then
 * grow again, see staletail.
 */
static void
dofsx(int tail)
{
	size_t max = 40 * BLK, size = 0, off, len, cut;
	char *mem, *buf;
	int fd, i, op = 0, n = count > 0 ? count : 20000;

	srnd(seed);
	if ((mem = calloc(max, 1)) == NULL || (buf = malloc(max)) == NULL)
		err(1, "malloc");
	fd = must(open("f", O_RDWR | O_CREAT, 0644), "open");
	for (i = 0; i < n; i++) {
		off = rnd(max);
		len = rnd(4) == 0 ? rnd(8 * BLK) + 1 : rnd(5000) + 1;
		if (off + len > max)
			len = max - off;
		switch (op = rnd(10)) {
		case 0: case 1: case 2: case 3:
			pattern(mem + off, len, off, i);
			xwrite(fd, mem + off, len, off);
			if (off + len > size)
				size = off + len;
			break;
		case 4:
			cut = rnd(max);
			if (!tail && cut < size)
				cut -= cut % BLK;
			if (cut < size)
				memset(mem + cut, 0, size - cut);
			must(ftruncate(fd, cut), "ftruncate");
			size = cut;
			break;
		case 5:
			if (rnd(10) == 0)
				must(fsync(fd), "fsync");
			close(fd);
			fd = must(open("f", O_RDWR), "open");
			break;
		default:
			if (off >= size)
				break;
			if (off + len > size)
				len = size - off;
			if (pread(fd, buf, len, off) != (ssize_t)len)
				err(1, "FAIL: op %d: pread %zu at %zu of %zu",
				    i, len, off, size);
			if (memcmp(buf, mem + off, len) == 0)
				break;
			while (*buf == mem[off])
				buf++, off++;
			errx(1, "FAIL: op %d (seed %u): wrong data at %zu, "
			    "size %zu", i, seed, off, size);
		}
	}
	if (pread(fd, buf, max, 0) != (ssize_t)size ||
	    memcmp(buf, mem, size) != 0)
		ok(0, "final contents");
	close(fd);
	free(mem);
	free(buf);
}

static void
t_fsx(void)
{
	dofsx(0);
}

static void
t_fsxtail(void)
{
	dofsx(1);
}

/*
 * Random operations on a tree of files.  The same calls are made on a
 * model in memory; with doit == 0 only on that.
 */
#define NDIR	60
#define NFIL	600

static struct tdir {
	int	used, up, gen;
} tdir[NDIR];
static struct tfil {
	int	used, dir, gen, ino;
} tfil[NFIL];
static struct tino {
	int	nlink, len, seed;
} *tino;
static int	nino, gen;

static void
dpath(int d, char *buf, size_t n)
{
	char name[32];

	if (d == 0) {
		strlcpy(buf, ".", n);
		return;
	}
	dpath(tdir[d].up, buf, n);
	snprintf(name, sizeof(name), "/d%d.%d", d, tdir[d].gen);
	if (strlcat(buf, name, n) >= n)
		errx(1, "path too long");
}

static void
fpath(int f, char *buf, size_t n)
{
	char name[64];

	dpath(tfil[f].dir, buf, n);
	snprintf(name, sizeof(name), "/file_number_%d.%d", f, tfil[f].gen);
	if (strlcat(buf, name, n) >= n)
		errx(1, "path too long");
}

static int
rnddir(void)
{
	int d;

	do
		d = rnd(NDIR);
	while (!tdir[d].used);
	return d;
}

static int
dempty(int d)
{
	int i;

	for (i = 1; i < NDIR; i++)
		if (tdir[i].used && tdir[i].up == d)
			return 0;
	for (i = 0; i < NFIL; i++)
		if (tfil[i].used && tfil[i].dir == d)
			return 0;
	return 1;
}

static int
ddepth(int d, int below)
{
	int n;

	for (n = 0; d != 0; d = tdir[d].up, n++)
		if (d == below)
			return -1;
	return n;
}

static void
treeop(int doit)
{
	char a[PATH_MAX], b[PATH_MAX], *buf;
	struct tfil *fp;
	struct tino *ip;
	int d, f, g, fd, n, op;

	op = rnd(100);
	f = rnd(NFIL);
	fp = &tfil[f];
	if (op < 45) {			/* create, or write over */
		if (!fp->used) {
			fp->used = 1;
			fp->dir = rnddir();
			fp->gen = gen++;
			fp->ino = nino++;
			tino[fp->ino].nlink = 1;
		}
		ip = &tino[fp->ino];
		ip->seed = rnd(1000);
		ip->len = rnd(8) == 0 ? rnd(6 * BLK) : rnd(3000);
		if (doit) {
			fpath(f, a, sizeof(a));
			mkfile(a, ip->len, ip->seed);
		}
	} else if (op < 55) {		/* append */
		if (!fp->used)
			return;
		ip = &tino[fp->ino];
		n = rnd(5000) + 1;
		if (doit) {
			fpath(f, a, sizeof(a));
			if ((buf = malloc(n)) == NULL)
				err(1, "malloc");
			pattern(buf, n, ip->len, ip->seed);
			fd = must(open(a, O_WRONLY | O_APPEND), a);
			if (write(fd, buf, n) != n)
				err(1, "FAIL: append %s", a);
			close(fd);
			free(buf);
		}
		ip->len += n;
	} else if (op < 68) {		/* unlink */
		if (!fp->used)
			return;
		if (doit) {
			fpath(f, a, sizeof(a));
			must(unlink(a), a);
		}
		fp->used = 0;
		tino[fp->ino].nlink--;
	} else if (op < 78) {		/* rename, maybe over another file */
		if (!fp->used)
			return;
		if (doit)
			fpath(f, a, sizeof(a));
		g = rnd(NFIL);
		if (g != f && tfil[g].used && tfil[g].ino != fp->ino) {
			if (doit) {
				fpath(g, b, sizeof(b));
				must(rename(a, b), a);
			}
			tino[tfil[g].ino].nlink--;
			tfil[g].ino = fp->ino;
			fp->used = 0;
		} else {
			fp->dir = rnddir();
			fp->gen = gen++;
			if (doit) {
				fpath(f, b, sizeof(b));
				must(rename(a, b), a);
			}
		}
	} else if (op < 84) {		/* link */
		g = rnd(NFIL);
		if (!fp->used || tfil[g].used)
			return;
		tfil[g] = *fp;
		tfil[g].dir = rnddir();
		tfil[g].gen = gen++;
		tino[fp->ino].nlink++;
		if (doit) {
			fpath(f, a, sizeof(a));
			fpath(g, b, sizeof(b));
			must(link(a, b), b);
		}
	} else if (op < 91) {		/* mkdir */
		d = rnd(NDIR);
		if (tdir[d].used)
			return;
		do
			n = rnddir();
		while (ddepth(n, -1) > 15);
		tdir[d].used = 1;
		tdir[d].up = n;
		tdir[d].gen = gen++;
		if (doit) {
			dpath(d, a, sizeof(a));
			must(mkdir(a, 0755), a);
		}
	} else if (op < 96) {		/* rmdir: must fail if it is in use */
		d = rnddir();
		if (d == 0)
			return;
		n = dempty(d);
		if (doit) {
			dpath(d, a, sizeof(a));
			if (n)
				must(rmdir(a), a);
			else if (rmdir(a) == 0)
				errx(1, "FAIL: rmdir of non-empty %s", a);
			else if (errno != ENOTEMPTY)
				err(1, "FAIL: rmdir %s", a);
		}
		if (n)
			tdir[d].used = 0;
	} else {			/* move a directory */
		d = rnddir();
		n = rnddir();
		if (d == 0 || ddepth(n, d) == -1 || ddepth(n, -1) > 10)
			return;
		if (doit)
			dpath(d, a, sizeof(a));
		tdir[d].up = n;
		tdir[d].gen = gen++;
		if (doit) {
			dpath(d, b, sizeof(b));
			must(rename(a, b), a);
		}
	}
}

static int
counttree(const char *path)
{
	char sub[PATH_MAX];
	struct dirent *de;
	struct stat st;
	DIR *d;
	int n = 0;

	if ((d = opendir(path)) == NULL)
		err(1, "FAIL: opendir %s", path);
	errno = 0;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		n++;
		snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name);
		must(lstat(sub, &st), sub);
		if (S_ISDIR(st.st_mode))
			n += counttree(sub);
		errno = 0;
	}
	if (errno != 0)
		err(1, "FAIL: readdir %s", path);
	closedir(d);
	return n;
}

static void
treeverify(int at)
{
	char a[PATH_MAX];
	struct tino *ip;
	struct stat st;
	int i, n = 0, have, before = nfail;

	for (i = 1; i < NDIR; i++) {
		if (!tdir[i].used)
			continue;
		n++;
		dpath(i, a, sizeof(a));
		ok(stat(a, &st) == 0 && S_ISDIR(st.st_mode), "directory %s", a);
	}
	for (i = 0; i < NFIL; i++) {
		if (!tfil[i].used)
			continue;
		n++;
		ip = &tino[tfil[i].ino];
		fpath(i, a, sizeof(a));
		if (stat(a, &st) == -1) {
			ok(0, "%s: %s", a, strerror(errno));
			continue;
		}
		ok((int)st.st_nlink == ip->nlink, "%s: %d links, expected %d",
		    a, (int)st.st_nlink, ip->nlink);
		ok(isfile(a, ip->len, ip->seed), "%s: contents, size %lld, "
		    "expected %d", a, (long long)st.st_size, ip->len);
	}
	have = counttree(".");
	ok(have == n, "%d names, expected %d", have, n);
	if (nfail != before)
		errx(1, "FAIL: tree is wrong after %d operations, seed %u",
		    at, seed);
}

static void
dotree(int doit)
{
	int i, n = count > 0 ? count : 10000;

	srnd(seed);
	if ((tino = calloc(n + 1, sizeof(*tino))) == NULL)
		err(1, "calloc");
	tdir[0].used = 1;
	for (i = 1; i <= n; i++) {
		treeop(doit);
		if (doit && i % 2500 == 0)
			treeverify(i);
	}
	treeverify(n);
	if (doit)
		sync();
}

static void
t_tree(void)
{
	dotree(1);
}

static void
t_treecheck(void)
{
	dotree(0);
}

/* ---- several processes at once ---- */

static void
waitall(int n)
{
	int st;

	while (n-- > 0) {
		must(wait(&st), "wait");
		if (WIFSIGNALED(st))
			ok(0, "child killed by %s", strsignal(WTERMSIG(st)));
		else
			ok(st == 0, "child exits with 0");
	}
}

/*
 * gefs remembers where the blocks of an open file are. Use a file that has
 * more than it remembers, with holes, and compare with a copy in memory.
 */
static void
blockmap_one(void)
{
	static const int steps[] = { 1000, BLK, 5 * BLK };
	size_t max = 300 * BLK, len = 0, off, n;
	char *mem, *buf;
	int fd[2], i, j, op, nops = count > 0 ? count : 4000;
	ssize_t r;

	if ((mem = calloc(1, max)) == NULL || (buf = malloc(max)) == NULL)
		err(1, "malloc");
	fd[0] = must(open("f", O_RDWR | O_CREAT | O_TRUNC, 0644), "open");
	fd[1] = must(open("f", O_RDWR), "open");
	for (i = 0; i < nops; i++) {
		op = rnd(100);
		off = rnd(max);
		n = 1 + rnd(rnd(4) == 0 ? 20 * BLK : 2 * BLK);
		if (rnd(3) == 0) {		/* whole blocks */
			off -= off % BLK;
			n += BLK - 1;
			n -= n % BLK;
		}
		if (n > max - off)
			n = max - off;
		if (op < 35) {
			pattern(buf, n, off, i);
			xwrite(fd[i & 1], buf, n, off);
			memcpy(mem + off, buf, n);
			if (off + n > len)
				len = off + n;
		} else if (op < 40) {		/* cut or grow */
			must(ftruncate(fd[i & 1], off), "ftruncate");
			if (off < len)
				memset(mem + off, 0, len - off);
			len = off;
		} else if (op < 41)
			must(fsync(fd[0]), "fsync");
		else if (op < 43) {		/* all of it, in order */
			n = steps[rnd(3)];
			for (off = 0; off < len; off += r) {
				r = must(pread(fd[0], buf, n, off), "pread");
				if (r == 0 || memcmp(buf, mem + off, r) != 0)
					errx(1, "FAIL: op %d: wrong data in "
					    "%zu bytes at %zu", i, n, off);
			}
		} else {
			r = must(pread(fd[i & 1], buf, n, off), "pread");
			j = off >= len ? 0 : n > len - off ? len - off : n;
			if (r != j || memcmp(buf, mem + off, r) != 0)
				errx(1, "FAIL: op %d: %zu bytes at %zu: got "
				    "%zd, expected %d, or wrong data", i, n,
				    off, r, j);
		}
	}
	close(fd[0]);
	close(fd[1]);
	free(mem);
	free(buf);
}

/*
 * Processes read a file while others replace its blocks, cut it and grow it.
 * Each block is full of its own number, or zero; what was freed is used for
 * another file at once, so an old place has something else in it.
 */
static void
blockmap_many(void)
{
	static uint64_t buf[8 * BLK / 8];
	int nb = 200, nw = 2, nr = 4, p, i, j, k, b, n, st, fd, bad = 0;
	pid_t w[3], rd[4];
	ssize_t r;

	for (p = 0; p < nw + nr; p++) {
		pid_t pid = must(fork(), "fork");

		if (pid != 0) {
			if (p < nw)
				w[p] = pid;
			else
				rd[p - nw] = pid;
			continue;
		}
		srnd(seed * 100 + p);
		fd = must(open(p == 1 ? "other" : "g", O_RDWR | O_CREAT, 0644),
		    "open");
		for (i = 0; p >= nw || i < 6000; i++) {
			b = rnd(nb);
			n = 1 + rnd(8);
			if (p < nw) {
				for (j = 0; j < n; j++)
					for (k = 0; k < BLK / 8; k++)
						buf[j * BLK / 8 + k] = p == 1 ?
						    ~0ULL : (uint64_t)b + j + 1;
				xwrite(fd, buf, n * BLK, (off_t)b * BLK);
				if (i % 100 == 0)
					must(ftruncate(fd, (off_t)rnd(nb) *
					    BLK), "ftruncate");
				continue;
			}
			r = must(pread(fd, buf, n * BLK, (off_t)b * BLK),
			    "pread");
			for (j = 0; j < r / 8; j++)
				if (buf[j] != 0 && buf[j] !=
				    (uint64_t)b + j / (BLK / 8) + 1)
					errx(1, "FAIL: block %d has %llx",
					    b + j / (BLK / 8),
					    (unsigned long long)buf[j]);
		}
		_exit(0);
	}
	for (p = 0; p < nw; p++) {
		must(waitpid(w[p], &st, 0), "waitpid");
		bad += st != 0;
	}
	for (p = 0; p < nr; p++) {
		kill(rd[p], SIGKILL);
		must(waitpid(rd[p], &st, 0), "waitpid");
		bad += !WIFSIGNALED(st);
	}
	ok(bad == 0, "%d processes saw wrong data", bad);
}

static void
t_blockmap(void)
{
	srnd(seed);
	blockmap_one();
	blockmap_many();
}

/*
 * Small writes may wait in memory for a while. Do many of them, to more files
 * than may wait, mixed with what else can happen to a file. "smallcheck" works
 * out what the files should be, so it can look at a copy of the disk.
 */
#define SMF	300		/* files */
#define SMMAX	(5 * BLK)

static void
small(int real)
{
	static char *mem[SMF];
	static size_t len[SMF];
	static int alt[SMF], lnk[SMF], mode[SMF];
	char buf[6000], got[SMMAX], a[32], b[32], l[32];
	int i, j, k, f, fd, op, nops = count > 0 ? count : 12000;
	size_t off, n;
	struct stat sb;
	ssize_t r;

	srnd(seed);
	for (f = 0; f < SMF; f++)
		if ((mem[f] = calloc(1, SMMAX)) == NULL)
			err(1, "malloc");
	for (i = 0; i < nops; i++) {
		f = rnd(4) == 0 ? rnd(8) : rnd(SMF);	/* some more often */
		op = rnd(100);
		off = rnd(2) ? len[f] : rnd(SMMAX);
		n = 1 + rnd(rnd(8) == 0 ? sizeof(buf) : 200);
		k = rnd(3);
		if (n > SMMAX - off)
			n = SMMAX - off;
		snprintf(a, sizeof(a), "f%d.%d", f, alt[f]);
		snprintf(b, sizeof(b), "f%d.%d", f, !alt[f]);
		snprintf(l, sizeof(l), "l%d", f);
		if (op < 4) {			/* delete, maybe while open */
			fd = -1;
			if (real && mode[f] != 0) {
				if (k == 0)
					fd = must(open(a, O_RDWR), a);
				must(unlink(a), a);
				if (lnk[f])
					must(unlink(l), l);
				if (fd != -1) {
					xwrite(fd, "gone", 4, len[f] / 2);
					r = must(pread(fd, got, 4, len[f] / 2),
					    "pread");
					if (r != 4 || memcmp(got, "gone", 4))
						errx(1, "FAIL: deleted file");
					close(fd);
				}
			}
			memset(mem[f], 0, SMMAX);
			len[f] = lnk[f] = mode[f] = 0;
			continue;
		}
		if (real)
			fd = must(open(a, O_RDWR | O_CREAT, 0600), a);
		if (mode[f] == 0)
			mode[f] = 0600;
		if (op < 60) {
			if (n == 0)
				;
			else {
				pattern(buf, n, off, i);
				memcpy(mem[f] + off, buf, n);
				if (off + n > len[f])
					len[f] = off + n;
				if (real)
					xwrite(fd, buf, n, off);
			}
		} else if (op < 66) {
			if (real)
				must(ftruncate(fd, off), "ftruncate");
			if (off < len[f])
				memset(mem[f] + off, 0, len[f] - off);
			len[f] = off;
		} else if (op < 72) {
			if (real)
				must(rename(a, b), a);
			alt[f] = !alt[f];
		} else if (op < 78) {
			if (real)
				must(lnk[f] ? unlink(l) : link(a, l), l);
			lnk[f] = !lnk[f];
		} else if (op < 82) {
			mode[f] = 0600 + k * 011;
			if (real)
				must(fchmod(fd, mode[f]), "fchmod");
		} else if (real) {
			r = must(pread(fd, got, SMMAX, 0), "pread");
			if ((size_t)r != len[f] || memcmp(got, mem[f], r) != 0)
				errx(1, "FAIL: op %d: %s is wrong", i, a);
		}
		if (real) {
			close(fd);
			snprintf(a, sizeof(a), "f%d.%d", f, alt[f]);
			must(stat(lnk[f] ? l : a, &sb), a);
			if ((size_t)sb.st_size != len[f] ||
			    (int)(sb.st_mode & 0777) != mode[f] ||
			    (int)sb.st_nlink != 1 + lnk[f])
				errx(1, "FAIL: op %d: %s: size %lld mode %o "
				    "links %d, expected %zu %o %d", i, a,
				    (long long)sb.st_size, sb.st_mode & 0777,
				    (int)sb.st_nlink, len[f], mode[f],
				    1 + lnk[f]);
		}
	}
	if (real)
		return;
	for (f = j = 0; f < SMF; f++) {
		snprintf(a, sizeof(a), "f%d.%d", f, alt[f]);
		snprintf(b, sizeof(b), "f%d.%d", f, !alt[f]);
		snprintf(l, sizeof(l), "l%d", f);
		ok(!exists(b), "%s exists", b);
		ok(exists(l) == lnk[f], "%s", l);
		if (mode[f] == 0) {
			ok(!exists(a), "%s exists", a);
			continue;
		}
		fd = must(open(lnk[f] ? l : a, O_RDONLY), a);
		r = must(read(fd, got, SMMAX), "read");
		must(fstat(fd, &sb), "fstat");
		ok((size_t)r == len[f] && (size_t)sb.st_size == len[f] &&
		    memcmp(got, mem[f], r) == 0, "%s: contents", a);
		ok((int)(sb.st_mode & 0777) == mode[f], "%s: mode", a);
		close(fd);
		j++;
	}
	ok(j > SMF / 2, "only %d files", j);
}

static void t_small(void)	{ small(1); }
static void t_smallcheck(void)	{ small(0); }

static void
t_parallel(void)
{
	char a[64], b[64];
	int p, i, j, np = 6, n = count > 0 ? count : 400, bad = 0;

	must(mkdir("shared", 0755), "mkdir");
	for (p = 0; p < np; p++) {
		switch (fork()) {
		case -1:
			err(1, "fork");
		case 0:
			for (i = 0; i < n; i++) {
				snprintf(a, sizeof(a), "shared/new.%d.%d", p, i);
				snprintf(b, sizeof(b), "shared/f.%d.%d", p, i);
				mkfile(a, i * 37 % 40000, p * 1000 + i);
				must(rename(a, b), a);
				if (i % 3 == 0)
					must(unlink(b), b);
				else if (!isfile(b, i * 37 % 40000,
				    p * 1000 + i))
					errx(1, "FAIL: %s contents", b);
				/* all processes fight over one name */
				mkfile(a, 10, p);
				must(rename(a, "shared/one"), a);
				if (exists(a))
					errx(1, "FAIL: %s not renamed", a);
			}
			_exit(0);
		}
	}
	waitall(np);
	for (p = j = 0; p < np; p++)
		for (i = 0; i < n; i++) {
			snprintf(b, sizeof(b), "shared/f.%d.%d", p, i);
			if (i % 3 == 0)
				bad += exists(b);
			else {
				j++;
				bad += !isfile(b, i * 37 % 40000, p * 1000 + i);
			}
		}
	ok(bad == 0, "%d files wrong", bad);
	i = countdir("shared");
	ok(i == j + 1, "%d names, expected %d", i, j + 1);
}

/* fsync from several processes: all of them have to come back */
static void
t_fsync(void)
{
	char a[64], buf[3000];
	int fd, p, i, np = 4, n = count > 0 ? count : 200;

	for (p = 0; p < np; p++) {
		switch (fork()) {
		case -1:
			err(1, "fork");
		case 0:
			snprintf(a, sizeof(a), "f%d", p);
			fd = must(open(a, O_RDWR | O_CREAT, 0644), a);
			for (i = 0; i < n; i++) {
				pattern(buf, sizeof(buf), 0, i);
				xwrite(fd, buf, sizeof(buf), i * sizeof(buf));
				must(fsync(fd), "fsync");
			}
			_exit(0);
		}
	}
	waitall(np);
}

/* fill the file system; run this on a small one */
static void
t_enospc(void)
{
	char a[64], *buf;
	size_t len = 64 * BLK;
	int fd, i, j, n, round, e = 0;
	ssize_t r;

	if ((buf = malloc(len)) == NULL)
		err(1, "malloc");
	mkfile("keep", 3 * BLK, 42);
	for (round = 0; round < 3; round++) {
		for (n = 0; ; n++) {
			snprintf(a, sizeof(a), "fill.%d", n);
			if ((fd = open(a, O_WRONLY | O_CREAT, 0644)) == -1) {
				e = errno;
				break;
			}
			pattern(buf, len, 0, n);
			for (j = 0; j < 16; j++)
				if ((r = write(fd, buf, len)) != (ssize_t)len)
					break;
			e = r == -1 ? errno : 0;
			close(fd);
			if (j != 16)
				break;
			if (n > 100000)
				errx(1, "file system does not fill up");
		}
		ok(e == ENOSPC || e == 0, "round %d: full after %d MB: %s",
		    round, n * 16, strerror(e));
		ok(isfile("keep", 3 * BLK, 42), "old file is unharmed");
		for (i = 0; i <= n; i++) {
			snprintf(a, sizeof(a), "fill.%d", i);
			if (exists(a))
				must(unlink(a), "unlink on a full file system");
		}
		/* blocks are freed in the background */
		for (i = 0; i < 30; i++) {
			sync();
			fd = must(open("probe", O_WRONLY | O_CREAT, 0644),
			    "create after making room");
			for (j = 0; j < 32; j++)
				if (write(fd, buf, len) != (ssize_t)len)
					break;
			close(fd);
			must(unlink("probe"), "unlink");
			if (j == 32)
				break;
			sleep(1);
		}
		ok(i < 30, "round %d: room is back after deleting", round);
		if (i == 30)
			break;
	}
}

/*
 * Reading ahead: after a remount nothing is in memory, and files that are read
 * in order have more and more blocks on their way from the disk. Each block is
 * full of its own number and that of its file. r0 was written in order, r1 has
 * holes, r2 was written in a random order. The blocks of g are replaced and
 * cut off while it is read, and used for another file at once.
 */
#define RABLKS	1500
#define RATAIL	1234

static int
rahole(int f, int b)
{
	return f == 1 && (b * 7) % 13 < 3;
}

static void
rafill(uint64_t *buf, int f, int b, int n)
{
	int i;

	for (i = 0; i < n * BLK / 8; i++)
		buf[i] = (uint64_t)(f + 1) << 32 | (b + i / (BLK / 8));
}

static void
t_readahead(void)
{
	static uint64_t buf[BLK / 8];
	char name[8];
	int f, i, b, fd;

	for (f = 0; f < 4; f++) {
		snprintf(name, sizeof(name), f == 3 ? "g" : "r%d", f);
		fd = must(open(name, O_RDWR | O_CREAT, 0644), "open");
		for (i = 0; i < RABLKS; i++) {
			b = f == 2 ? i * 601 % RABLKS : i;
			if (rahole(f, b))
				continue;
			rafill(buf, f, b, 1);
			xwrite(fd, buf, BLK, (off_t)b * BLK);
		}
		rafill(buf, f, RABLKS, 1);
		xwrite(fd, buf, RATAIL, (off_t)RABLKS * BLK);
		close(fd);
	}
}

/* read f from off, n bytes in all, sz at once */
static void
raread(int fd, int f, off_t off, off_t n, size_t sz)
{
	static char buf[64 * BLK];
	off_t end = (off_t)RABLKS * BLK + RATAIL, o;
	uint64_t v;
	ssize_t r, i, want;
	int b;

	if (end > off + n)
		end = off + n;
	for (; off < end; off += r) {
		r = must(pread(fd, buf, sz, off), "pread");
		want = (off_t)RABLKS * BLK + RATAIL - off;
		if (want > (ssize_t)sz)
			want = sz;
		if (f == 3 && r == 0)		/* cut off meanwhile */
			return;
		if (f != 3 && r != want)
			errx(1, "FAIL: r%d: %zd of %zd bytes at %lld", f, r,
			    want, (long long)off);
		for (i = (8 - off % 8) % 8; i + 8 <= r; i += 8) {
			o = off + i;
			b = o / BLK;
			memcpy(&v, buf + i, 8);
			if (v == 0 && (f == 3 || rahole(f, b)))
				continue;
			if (v != ((uint64_t)(f + 1) << 32 | b) || rahole(f, b))
				errx(1, "FAIL: file %d block %d has %llx", f,
				    b, (unsigned long long)v);
		}
	}
}

static void
t_readaheadcheck(void)
{
	static const size_t sizes[] = { 1000, 4096, BLK, 100000, 64 * BLK };
	static uint64_t buf[8 * BLK / 8];
	int nr = 7, p, i, f, b, n, st, fd, ofd, bad = 0;
	pid_t pid[8];
	char name[8];

	srnd(seed);
	i = rnd(100);
	for (p = 0; p <= nr; p++) {
		if ((pid[p] = must(fork(), "fork")) != 0)
			continue;
		srnd(seed * 100 + i * 10 + p);
		if (p == nr) {			/* the writer */
			fd = must(open("g", O_RDWR), "open");
			ofd = must(open("other", O_RDWR | O_CREAT, 0644),
			    "open");
			for (i = 0; i < 1500; i++) {
				b = rnd(RABLKS - 8);
				n = 1 + rnd(8);
				rafill(buf, 3, b, n);
				xwrite(fd, buf, n * BLK, (off_t)b * BLK);
				memset(buf, 0xff, sizeof(buf));
				xwrite(ofd, buf, n * BLK, (off_t)b * BLK);
				if (i % 50 == 0)
					must(ftruncate(fd, (off_t)(RABLKS / 2 +
					    rnd(RABLKS / 2)) * BLK),
					    "ftruncate");
				if (i % 50 == 25)
					must(fsync(fd), "fsync");
			}
			/* as it was, for the next time */
			for (b = 0; b < RABLKS; b++) {
				rafill(buf, 3, b, 1);
				xwrite(fd, buf, BLK, (off_t)b * BLK);
			}
			rafill(buf, 3, RABLKS, 1);
			xwrite(fd, buf, RATAIL, (off_t)RABLKS * BLK);
			_exit(0);
		}
		f = p < 4 ? p : 3;
		snprintf(name, sizeof(name), f == 3 ? "g" : "r%d", f);
		fd = must(open(name, O_RDONLY), "open");
		raread(fd, f, 0, (off_t)(RABLKS + 1) * BLK, sizes[rnd(5)]);
		for (i = 0; i < 20; i++)	/* some of it, from anywhere */
			raread(fd, f, rnd(RABLKS * BLK), rnd(200 * BLK),
			    sizes[rnd(5)]);
		_exit(0);
	}
	for (p = 0; p <= nr; p++) {
		must(waitpid(pid[p], &st, 0), "waitpid");
		bad += st != 0;
	}
	ok(bad == 0, "%d processes failed", bad);
}

/*
 * Overwrite parts of a file at random, while others read it. Each sector says
 * which one it is and how often it was written, so that it can be checked
 * without knowing more; what round of the test wrote it last follows from the
 * seed. count is the round: the first makes the file.
 */
#define RWSECT	512
#define RWFILE	(3000 * 32)		/* sectors in the file: 3000 blocks */
#define RWHOT	(40 * 32)		/* half of it happens in these */
#define RWOPS	4000

struct rwsect {
	uint32_t	no, ver, fill[RWSECT / 4 - 3], sum;
};

static uint32_t	rwver[RWFILE];
static struct rwsect rwbuf[256];

static uint32_t
rwsum(const struct rwsect *s)
{
	const uint32_t *p = (const uint32_t *)s;
	uint32_t h = 2166136261U;
	size_t i;

	for (i = 0; i < RWSECT / 4 - 1; i++)
		h = (h ^ p[i]) * 16777619;
	return h;
}

static void
rwmake(struct rwsect *s, uint32_t no, uint32_t ver)
{
	size_t i;

	s->no = no;
	s->ver = ver;
	for (i = 0; i < sizeof(s->fill) / sizeof(s->fill[0]); i++)
		s->fill[i] = (no * 31 + ver) * 2654435761U + i;
	s->sum = rwsum(s);
}

static void
rwgood(const struct rwsect *s, int no, const char *what)
{
	if (s->no != (uint32_t)no || s->sum != rwsum(s))
		errx(1, "FAIL: %s: sector %d: is %u, version %u, sum %s", what,
		    no, s->no, s->ver, s->sum == rwsum(s) ? "good" : "bad");
}

/* until killed */
static void
rwreader(int me)
{
	static struct rwsect b[256];
	int i, at, n, fd = must(open("data", O_RDONLY), "data");
	ssize_t r;

	srnd(seed * 100 + me);
	for (;;) {
		n = rnd(4) == 0 ? 256 : 1 + rnd(40);
		at = rnd((rnd(2) ? RWHOT : RWFILE) - n + 1);
		r = must(pread(fd, b, n * RWSECT, (off_t)at * RWSECT), "pread");
		if (r != n * RWSECT)
			errx(1, "FAIL: reader: %zd at %d", r, at);
		for (i = 0; i < n; i++)
			rwgood(&b[i], at + i, "reader");
	}
}

/* what is in the file has to be version rwver[] */
static void
rwcheck(int fd, int at, int n, const char *what)
{
	static struct rwsect b[256];
	int i;
	ssize_t r;

	r = must(pread(fd, b, n * RWSECT, (off_t)at * RWSECT), "pread");
	if (r != n * RWSECT)
		errx(1, "FAIL: %s: read %zd at %d", what, r, at);
	for (i = 0; i < n; i++) {
		rwgood(&b[i], at + i, what);
		if (b[i].ver != rwver[at + i])
			errx(1, "FAIL: %s: sector %d: version %u, expected %u",
			    what, at + i, b[i].ver, rwver[at + i]);
	}
}

/*
 * A write of which the end can't be read: each sector is old or new. (ffs may
 * leave zeros, so that is not tested.)
 */
static void
rwhalf(int fd, char *edge, int at, uint32_t ver)
{
	static struct rwsect b[64], old[64];
	int i, good = 8 * rnd(4), n = 32;
	struct stat sb;

	if (rnd(2))
		at &= ~31;			/* all of a block */
	if (at > RWFILE - n)
		at = RWFILE - n;
	must(pread(fd, old, sizeof(old[0]) * n, (off_t)at * RWSECT), "pread");
	for (i = 0; i < good; i++)
		rwmake(&b[i], at + i, ver);
	memcpy(edge - good * RWSECT, b, good * RWSECT);
	fails(pwrite(fd, edge - good * RWSECT, n * RWSECT,
	    (off_t)at * RWSECT), EFAULT, "pwrite");
	must(pread(fd, b, sizeof(b[0]) * n, (off_t)at * RWSECT), "pread");
	for (i = 0; i < n; i++) {
		rwgood(&b[i], at + i, "half a write");
		if (b[i].ver != old[i].ver && (i >= good || b[i].ver != ver))
			errx(1, "FAIL: half a write: sector %d: version %u, "
			    "was %u", at + i, b[i].ver, old[i].ver);
		rwver[at + i] = b[i].ver;
	}
	must(fstat(fd, &sb), "fstat");
	if (sb.st_size != (off_t)RWFILE * RWSECT)
		errx(1, "FAIL: half a write: size %lld", (long long)sb.st_size);
}

/* Round r, or only what it leaves behind. */
static void
rwround(int r, int fd, char *edge)
{
	int i, j, n, at, k, size;
	uint32_t ver;

	if (r == 1) {
		for (at = 0; at < RWFILE; at += 64) {
			for (j = 0; j < 64; j++)
				rwmake(&rwbuf[j], at + j, 1);
			if (fd != -1)
				xwrite(fd, rwbuf, 64 * RWSECT,
				    (off_t)at * RWSECT);
		}
		for (j = 0; j < RWFILE; j++)
			rwver[j] = 1;
		return;
	}
	srnd(seed * 1000 + r);
	for (i = 0; i < RWOPS; i++) {
		ver = r * RWOPS + i;
		k = rnd(100);
		size = rnd(2) ? RWHOT : RWFILE;
		if (k < 55)
			n = 8, at = rnd(size / 8) * 8;	/* a page */
		else if (k < 75)
			n = 32, at = rnd(size / 32) * 32;	/* a block */
		else if (k < 80)
			n = 256, at = rnd(size - 255);
		else
			n = 1 + rnd(70), at = rnd(size - 70);
		for (j = 0; j < n; j++)
			rwver[at + j] = ver;
		if (fd == -1)
			continue;
		for (j = 0; j < n; j++)
			rwmake(&rwbuf[j], at + j, ver);
		xwrite(fd, rwbuf, n * RWSECT, (off_t)at * RWSECT);
		if (i % 16 == 0)
			rwcheck(fd, at, n, "just written");
		if (i % 64 == 1) {
			at = (i * 7) % (RWFILE - 256);
			rwcheck(fd, at, 256, "round");
		}
		/* without this, more and more blocks wait for a sync */
		if (r % 2 == 1 && i % 700 == 699)
			must(fsync(fd), "fsync");
		if (edge != NULL && i % 100 == 99) {
			uint32_t save[64], rng = rngstate;
			int o = (i * 13) % ((i % 200 == 99 ? RWHOT : RWFILE) -
			    64) & ~31;

			/* this leaves the file as it was, for the others */
			memcpy(save, &rwver[o], sizeof(save));
			rwhalf(fd, edge, o + i % 32, ver);
			memcpy(&rwver[o], save, sizeof(save));
			for (j = 0; j < 64; j++)
				rwmake(&rwbuf[j], o + j, save[j]);
			xwrite(fd, rwbuf, sizeof(save) / 4 * RWSECT,
			    (off_t)o * RWSECT);
			rngstate = rng;
		}
	}
}

static void
t_randwrite(void)
{
	char *m;
	pid_t pid[3];
	struct statfs sf;
	int i, st, fd, pg = getpagesize();

	if (count < 1)
		count = 1;
	for (i = 1; i < count; i++)
		rwround(i, -1, NULL);
	fd = must(open("data", O_RDWR | (count == 1 ? O_CREAT : 0), 0644),
	    "data");
	if (count == 1) {
		rwround(1, fd, NULL);
		rwcheck(fd, 0, 256, "new file");
		return;
	}
	m = mmap(NULL, 5 * pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (m == MAP_FAILED || mprotect(m + 4 * pg, pg, PROT_NONE) == -1)
		err(1, "mmap");
	for (i = 0; i < 3; i++)
		if ((pid[i] = must(fork(), "fork")) == 0)
			rwreader(i);
	must(fstatfs(fd, &sf), "fstatfs");
	rwround(count, fd, strcmp(sf.f_fstypename, "ffs") ? m + 4 * pg : NULL);
	for (i = 0; i < 3; i++) {
		ok(waitpid(pid[i], &st, WNOHANG) == 0, "a reader failed");
		kill(pid[i], SIGKILL);
		waitpid(pid[i], &st, 0);
	}
	for (i = 0; i < RWFILE; i += 128)
		rwcheck(fd, i, 128, "at the end");
}

static void
t_randwritecheck(void)
{
	int i, fd = must(open("data", O_RDONLY), "data");

	for (i = 1; i <= count; i++)
		rwround(i, -1, NULL);
	for (i = 0; i < RWFILE; i += 128)
		rwcheck(fd, i, 128, "check");
}

/* ---- main ---- */

static const struct test {
	const char	*name;
	void		(*fn)(void);
} tests[] = {
	{ "rmdir", t_rmdir },		{ "rename", t_rename },
	{ "renameloop", t_renameloop },
	{ "looprace", t_looprace },	{ "link", t_link },
	{ "namecache", t_namecache },
	{ "names", t_names },		{ "readdir", t_readdir },
	{ "readdir2", t_readdir2 },	{ "seekdir", t_seekdir },
	{ "nlink", t_nlink },		{ "nlinkcheck", t_nlinkcheck },
	{ "truncate", t_truncate },
	{ "staletail", t_staletail },	{ "sparse", t_sparse },
	{ "unlinked", t_unlinked },	{ "openrace", t_openrace },
	{ "append", t_append },		{ "blockmap", t_blockmap },
	{ "small", t_small },		{ "smallcheck", t_smallcheck },
	{ "mmap", t_mmap },		{ "mmapself", t_mmapself },
	{ "exec", t_exec },
	{ "attr", t_attr },		{ "fsx", t_fsx },
	{ "chflags", t_chflags },	{ "chflagscheck", t_chflagscheck },
	{ "bcache", t_bcache },
	{ "fsxtail", t_fsxtail },	{ "tree", t_tree },
	{ "treecheck", t_treecheck },	{ "parallel", t_parallel },
	{ "fsync", t_fsync },		{ "enospc", t_enospc },
	{ "readahead", t_readahead },	{ "readaheadcheck", t_readaheadcheck },
	{ "randwrite", t_randwrite },	{ "randwritecheck", t_randwritecheck },
	{ NULL, NULL }
};

static void
usage(void)
{
	const struct test *t;

	fprintf(stderr, "usage: gefstest [-v] [-n count] [-s seed] "
	    "[-t timeout] test directory\ntests:");
	for (t = tests; t->name != NULL; t++)
		fprintf(stderr, " %s", t->name);
	fprintf(stderr, "\n");
	exit(2);
}

int
main(int argc, char *argv[])
{
	const struct test *t;
	const char *e;
	char dir[PATH_MAX];
	int ch, i, st, timeout = 300;
	pid_t pid;

	while ((ch = getopt(argc, argv, "n:s:t:v")) != -1) {
		e = NULL;
		switch (ch) {
		case 'n':
			count = strtonum(optarg, 1, INT_MAX, &e);
			break;
		case 's':
			seed = strtonum(optarg, 0, UINT_MAX, &e);
			break;
		case 't':
			timeout = strtonum(optarg, 1, 1000000, &e);
			break;
		case 'v':
			verbose = 1;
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
	for (t = tests; t->name != NULL; t++)
		if (strcmp(t->name, argv[0]) == 0)
			break;
	if (t->name == NULL)
		usage();

	snprintf(dir, sizeof(dir), "%s/t_%s", argv[1],
	    t->fn == t_treecheck ? "tree" :
	    t->fn == t_smallcheck ? "small" :
	    t->fn == t_readaheadcheck ? "readahead" :
	    t->fn == t_nlinkcheck ? "nlink" :
	    t->fn == t_chflagscheck ? "chflags" :
	    t->fn == t_randwritecheck ? "randwrite" : t->name);
	if (t->fn != t_treecheck && t->fn != t_smallcheck &&
	    t->fn != t_readaheadcheck && t->fn != t_randwritecheck &&
	    t->fn != t_nlinkcheck && t->fn != t_chflagscheck &&
	    mkdir(dir, 0755) == -1 && (t->fn != t_randwrite || count < 2))
		err(1, "FAIL: mkdir %s", dir);

	setvbuf(stdout, NULL, _IOLBF, 0);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		setpgid(0, 0);
		if (chdir(dir) == -1)
			err(1, "FAIL: chdir %s", dir);
		umask(022);
		t->fn();
		exit(nfail != 0);
	}
	for (i = 0; i < timeout * 10; i++) {
		switch (waitpid(pid, &st, WNOHANG)) {
		case -1:
			err(1, "waitpid");
		case 0:
			usleep(100000);
			continue;
		}
		if (WIFSIGNALED(st))
			errx(1, "FAIL: %s: %s", t->name,
			    strsignal(WTERMSIG(st)));
		return WEXITSTATUS(st);
	}
	killpg(pid, SIGKILL);
	errx(1, "FAIL: %s: still running after %d seconds", t->name, timeout);
}
