/*	$OpenBSD$	*/
/*
 * Check the space accounting of an unmounted gefs.
 *
 * usage: gefscheck [-ov] [-l lost] image-or-partition
 *
 * Replays the allocation log to see which blocks are in use, then finds
 * every block that something points at, and compares:
 *
 *	lost	in use, but nothing points at it: space that is leaked
 *	BAD	pointed at, but free: it will be overwritten
 *
 * With -o, also finds file data that belongs to no file: the file was
 * deleted, or its name overwritten, and nothing will free the data.  And
 * directories out of reach: moved into themselves, or their parent gone.
 *
 * The hash of every block that is reached is checked too.  Only reads.
 * Exits with 1 if something is BAD, if more than -l blocks are lost, or
 * if there is data without a file or a directory that is out of reach.
 */
#include <sys/types.h>

#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BLK	16384
#define PIVHD	10
#define LEAFHD	6
#define LOGHD	36
#define BUFSPC	((BLK - PIVHD) / 2)
#define PIVSPC	(BLK - PIVHD - BUFSPC)
#define PTRSZ	24

enum { Tdat, Tpivot, Tleaf, Tlog, Tdlist, Tarena };
enum { Kdat, Kent, Kup, Klabel, Ksnap, Kdlist, Kconf, Khref, Kino, Korph };
enum { Onop, Oinsert, Odelete, Oclearb, Oclobber };
enum { LogNop, LogAlloc1, LogFree1, LogSync, LogAlloc, LogFree };

/* what is known about a block */
#define USED	0x01		/* allocated, says the log */
#define TREE	0x02		/* part of a tree */
#define DATA	0x04		/* file contents */
#define LOG	0x08		/* allocation log */
#define DLIST	0x10		/* holds a deadlist */
#define DEAD	0x20		/* listed in a deadlist: freed later */

struct ptr {
	uint64_t addr, hash, gen;
};

struct kv {
	struct kv	*next;
	int		 nk, nv;
	uint8_t		 k[256], v[512];
};

static int	 fd, verbose, bad;
static uint8_t	*state;
static uint64_t	 nblk, npend;
static struct kv *snaps;

static uint64_t
get(const uint8_t *p, int n)
{
	uint64_t v = 0;

	while (n-- > 0)
		v = v << 8 | *p++;
	return v;
}

static struct ptr
getp(const uint8_t *p)
{
	struct ptr b = { get(p, 8), get(p + 8, 8), get(p + 16, 8) };

	return b;
}

static uint64_t
ror(uint64_t v, int k)
{
	return v >> k | v << (64 - k);
}

static uint64_t
rd(const uint8_t *p, int n)
{
	uint64_t v = 0;

	while (n-- > 0)
		v = v << 8 | p[n];
	return v;
}

/* metrohash64_1 with the seed that gefs uses */
static uint64_t
hash(const uint8_t *p, uint64_t len)
{
	const uint64_t k0 = 0xC83A91E1ULL, k1 = 0x8648DBDBULL,
	    k2 = 0x7BDEC03BULL, k3 = 0x2F5870A5ULL;
	const uint8_t *e = p + len;
	uint64_t v0, v1, v2, v3, t, h = (0x6765 + k2) * k0 + len;

	if (len >= 32) {
		v0 = v1 = v2 = v3 = h;
		do {
			v0 += rd(p, 8) * k0; v0 = ror(v0, 29) + v2; p += 8;
			v1 += rd(p, 8) * k1; v1 = ror(v1, 29) + v3; p += 8;
			v2 += rd(p, 8) * k2; v2 = ror(v2, 29) + v0; p += 8;
			v3 += rd(p, 8) * k3; v3 = ror(v3, 29) + v1; p += 8;
		} while (p <= e - 32);
		t = (v0 + v3) * k0 + v1; v2 ^= ror(t, 33) * k1;
		t = (v1 + v2) * k1 + v0; v3 ^= ror(t, 33) * k0;
		t = (v0 + v2) * k0 + v3; v0 ^= ror(t, 33) * k1;
		t = (v1 + v3) * k1 + v2; v1 ^= ror(t, 33) * k0;
		h += v0 ^ v1;
	}
	if (e - p >= 16) {
		v0 = h + rd(p, 8) * k0; p += 8; v0 = ror(v0, 33) * k1;
		v1 = h + rd(p, 8) * k1; p += 8; v1 = ror(v1, 33) * k2;
		t = v0 * k0; v0 ^= ror(t, 35) + v1;
		t = v1 * k3; v1 ^= ror(t, 35) + v0;
		h += v1;
	}
	if (e - p >= 8) {
		h += rd(p, 8) * k3; p += 8;
		h ^= ror(h, 33) * k1;
	}
	if (e - p >= 4) {
		h += rd(p, 4) * k3; p += 4;
		h ^= ror(h, 15) * k1;
	}
	if (e - p >= 2) {
		h += rd(p, 2) * k3; p += 2;
		h ^= ror(h, 13) * k1;
	}
	if (e - p >= 1) {
		h += rd(p, 1) * k3;
		h ^= ror(h, 25) * k1;
	}
	h ^= ror(h, 33);
	h *= k0;
	h ^= ror(h, 33);
	return h;
}

static void
complain(const char *what, uint64_t addr)
{
	if (++bad <= 20)
		printf("BAD: block %#llx: %s\n", (unsigned long long)addr, what);
}

static uint8_t *
readblk(uint64_t addr)
{
	uint8_t *b;

	if (addr % BLK != 0 || addr / BLK >= nblk)
		errx(1, "pointer to %#llx, outside of the file system",
		    (unsigned long long)addr);
	if ((b = malloc(BLK)) == NULL)
		err(1, "malloc");
	if (pread(fd, b, BLK, addr) != BLK)
		err(1, "read %#llx", (unsigned long long)addr);
	return b;
}

static void
mark(uint64_t addr, int what)
{
	if (addr % BLK != 0 || addr / BLK >= nblk) {
		complain("pointer outside of the file system", addr);
		return;
	}
	if (!(state[addr / BLK] & USED))
		complain(what == DATA ? "file data, but free" :
		    what == TREE ? "part of a tree, but free" :
		    what == DEAD ? "waits to be freed, but is free already" :
		    "needed, but free", addr);
	state[addr / BLK] |= what;
}

static void
setused(uint64_t off, uint64_t len, int used)
{
	for (; len > 0; off += BLK, len -= BLK) {
		if (off / BLK >= nblk)
			errx(1, "log has %#llx", (unsigned long long)off);
		if (!(state[off / BLK] & USED) == !used)
			complain(used ? "allocated twice" : "freed twice", off);
		if (used)
			state[off / BLK] |= USED;
		else
			state[off / BLK] &= ~USED;
	}
}

static void
readlog(uint64_t addr, uint64_t qgen)
{
	uint8_t *b, *p;
	uint64_t ent, len;
	int i, op, n;

	while (addr != (uint64_t)-1) {
		b = readblk(addr);
		n = get(b + 2, 2);
		if (get(b, 2) != Tlog || n > BLK - LOGHD ||
		    get(b + 4, 8) != hash(b + LOGHD, n))
			errx(1, "log block %#llx is damaged",
			    (unsigned long long)addr);
		state[addr / BLK] |= LOG;
		for (i = 0; i < n; i += op >= LogAlloc ? 16 : 8) {
			p = b + LOGHD + i;
			ent = get(p, 8);
			op = ent & 0xff;
			len = op >= LogAlloc ? get(p + 8, 8) : BLK;
			switch (op) {
			case LogSync:
				if (ent >> 8 >= qgen) {
					free(b);
					return;
				}
				break;
			case LogAlloc: case LogAlloc1:
				setused(ent & ~0xffULL, len, 1);
				break;
			case LogFree: case LogFree1:
				setused(ent & ~0xffULL, len, 0);
				break;
			default:
				errx(1, "log op %d", op);
			}
		}
		addr = get(b + 12, 8);
		free(b);
	}
}

/* the snapshot tree is small: keep all of it, with its messages applied */
static void
apply(int op, const uint8_t *k, int nk, const uint8_t *v, int nv)
{
	struct kv **pp, *e;

	for (pp = &snaps; (e = *pp) != NULL; pp = &e->next)
		if (e->nk == nk && memcmp(e->k, k, nk) == 0)
			break;
	if (op == Oinsert) {
		if (nk > (int)sizeof(e->k) || nv > (int)sizeof(e->v))
			errx(1, "oversized key");
		if (e == NULL) {
			if ((e = calloc(1, sizeof(*e))) == NULL)
				err(1, "calloc");
			*pp = e;
		}
		memcpy(e->k, k, e->nk = nk);
		memcpy(e->v, v, e->nv = nv);
	} else if (op == Odelete || op == Oclobber) {
		if (e != NULL) {
			*pp = e->next;
			free(e);
		}
	}
	/* the others change links and counts, not where the tree is */
}

static void
walk(struct ptr bp, int snap)
{
	uint8_t *b, *p, *k, *v, *d;
	struct ptr c;
	int type, i, nval, nbuf, nk, nv, op;

	if (bp.addr / BLK < nblk && (state[bp.addr / BLK] & TREE))
		return;			/* shared between snapshots */
	mark(bp.addr, TREE);
	b = readblk(bp.addr);
	if (hash(b, BLK) != bp.hash) {
		complain("tree block is damaged", bp.addr);
		free(b);
		return;
	}
	type = get(b, 2);
	nval = get(b + 2, 2);
	d = b + (type == Tpivot ? PIVHD : LEAFHD);
	for (i = 0; i < nval; i++) {
		p = d + get(d + 2 * i, 2);
		nk = get(p, 2);
		k = p + 2;
		nv = get(k + nk, 2);
		v = k + nk + 2;
		if (type == Tpivot)
			walk(getp(v), snap);
		else if (snap)
			apply(Oinsert, k, nk, v, nv);
		else if (k[0] == Kdat) {
			c = getp(v);
			mark(c.addr, DATA);
			if (verbose > 1) {
				p = readblk(c.addr);
				if (hash(p, BLK) != c.hash)
					complain("file data is damaged",
					    c.addr);
				free(p);
			}
		}
	}
	if (type == Tpivot) {
		/* newer than everything below */
		nbuf = get(b + 6, 2);
		d += PIVSPC;
		for (i = 0; i < nbuf; i++) {
			p = d + get(d + 2 * i, 2);
			op = *p++;
			nk = get(p, 2);
			k = p + 2;
			nv = get(k + nk, 2);
			v = k + nk + 2;
			if (snap)
				apply(op, k, nk, v, nv);
			else if (op == Oinsert && k[0] == Kdat)
				mark(getp(v).addr, DATA);
			else if (op == Oclearb)
				npend++;
		}
	} else if (type != Tleaf)
		complain("not a tree block", bp.addr);
	free(b);
}

/* -o: all data blocks, names and Korph records of one tree */
struct ent {
	struct ent	*next;
	uint64_t	 qid;		/* GONE: deleted */
	int		 nk;
	uint8_t		 k[];
};
#define GONE	((uint64_t)-1)	/* 0 is the root */
#define NHASH	(1 << 20)
static struct ent **ents;

static void
setent(int op, const uint8_t *k, int nk, const uint8_t *v)
{
	struct ent *e, **pp;

	if (op != Oinsert && op != Odelete && op != Oclearb && op != Oclobber)
		return;
	if (k[0] != Kdat && k[0] != Kent && k[0] != Korph)
		return;
	pp = &ents[hash(k, nk) % NHASH];
	for (e = *pp; e != NULL; e = e->next)
		if (e->nk == nk && memcmp(e->k, k, nk) == 0)
			break;
	if (e == NULL) {
		if (op != Oinsert)
			return;
		if ((e = malloc(sizeof(*e) + nk)) == NULL)
			err(1, "malloc");
		e->nk = nk;
		memcpy(e->k, k, nk);
		e->next = *pp;
		*pp = e;
	}
	e->qid = op != Oinsert ? GONE : get(k[0] == Kent ? v + 8 : k + 1, 8);
}

static void
readents(uint64_t addr)
{
	uint8_t *b, *p, *k, *v, *d;
	int type, i, nval, nbuf, nk;

	b = readblk(addr);
	type = get(b, 2);
	nval = get(b + 2, 2);
	d = b + (type == Tpivot ? PIVHD : LEAFHD);
	for (i = 0; i < nval; i++) {
		p = d + get(d + 2 * i, 2);
		nk = get(p, 2);
		k = p + 2;
		v = k + nk + 2;
		if (type == Tpivot)
			readents(getp(v).addr);
		else
			setent(Oinsert, k, nk, v);
	}
	if (type == Tpivot) {
		/* newer than everything below */
		nbuf = get(b + 6, 2);
		d += PIVSPC;
		for (i = 0; i < nbuf; i++) {
			p = d + get(d + 2 * i, 2);
			nk = get(p + 1, 2);
			k = p + 3;
			setent(p[0], k, nk, k + nk + 2);
		}
	}
	free(b);
}

static int
cmpqid(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

/* a name: what it is of, and the directory it is in */
struct name {
	uint64_t	 qid, up;	/* qid first, for cmpqid() */
	struct ent	*e;
};

/* directories (and files in them) with no way up to the root */
static uint64_t
unreachable(struct name *nm, size_t n)
{
	struct name *p;
	uint64_t up, nbad = 0;
	size_t i;
	int depth;

	if (n > 0)
		qsort(nm, n, sizeof(*nm), cmpqid);
	for (i = 0; i < n; i++) {
		up = nm[i].up;
		for (depth = 0; up != (uint64_t)-1 && depth < 65536; depth++) {
			p = bsearch(&up, nm, n, sizeof(*nm), cmpqid);
			if (p == NULL)
				break;
			up = p->up;
		}
		if (up != (uint64_t)-1 && ++nbad <= 10)
			printf("out of reach: %.*s, number %llu\n",
			    nm[i].e->nk - 11, nm[i].e->k + 11,
			    (unsigned long long)nm[i].qid);
	}
	return nbad;
}

/* returns the number of data blocks without a file */
static uint64_t
ownerless(uint64_t root, uint64_t *noreach)
{
	struct name *nm = NULL;
	size_t nn = 0, maxn = 0;
	struct ent *e;
	uint64_t *q = NULL, n = 0, max = 0, nbad = 0;
	int i;

	if (ents == NULL && (ents = calloc(NHASH, sizeof(*ents))) == NULL)
		err(1, "calloc");
	readents(root);
	for (i = 0; i < NHASH; i++)
		for (e = ents[i]; e != NULL; e = e->next) {
			if (e->k[0] == Kdat || e->qid == GONE)
				continue;
			if (n == max) {
				max = max * 2 + 1024;
				if ((q = realloc(q, max * sizeof(*q))) == NULL)
					err(1, "realloc");
			}
			q[n++] = e->qid;
			if (e->k[0] != Kent)
				continue;
			if (nn == maxn) {
				maxn = maxn * 2 + 1024;
				if ((nm = realloc(nm, maxn * sizeof(*nm))) ==
				    NULL)
					err(1, "realloc");
			}
			nm[nn].qid = e->qid;
			nm[nn].up = get(e->k + 1, 8);
			nm[nn++].e = e;
		}
	*noreach += unreachable(nm, nn);
	free(nm);
	if (n > 0)
		qsort(q, n, sizeof(*q), cmpqid);
	for (i = 0; i < NHASH; i++)
		while ((e = ents[i]) != NULL) {
			if (e->k[0] == Kdat && e->qid != GONE && (n == 0 ||
			    bsearch(&e->qid, q, n, sizeof(*q), cmpqid) == NULL) &&
			    ++nbad <= 10)
				printf("no file: data of %llu, block %llu\n",
				    (unsigned long long)e->qid,
				    (unsigned long long)get(e->k + 9, 8) / BLK);
			ents[i] = e->next;
			free(e);
		}
	free(q);
	return nbad;
}

static int
deadlist(uint64_t hd, uint64_t tl)
{
	uint8_t *b;
	int i, n, total = 0, last;

	for (; hd != (uint64_t)-1; ) {
		mark(hd, DLIST);
		b = readblk(hd);
		n = get(b + 2, 2);
		if (get(b, 2) != Tdlist || n > BLK - LOGHD ||
		    get(b + 4, 8) != hash(b + LOGHD, n)) {
			complain("deadlist block is damaged", hd);
			free(b);
			break;
		}
		for (i = 0; i < n; i += 8)
			mark(get(b + LOGHD + i, 8), DEAD);
		total += n / 8;
		last = hd == tl;
		hd = get(b + 12, 8);
		free(b);
		if (last)
			break;
		if (hd == (uint64_t)-1)
			complain("deadlist ends before its tail", tl);
	}
	return total;
}

int
main(int argc, char *argv[])
{
	struct {
		const char *name;
		uint64_t n;
	} cnt[] = { { "tree", 0 }, { "data", 0 }, { "log", 0 },
	    { "deadlist", 0 }, { "dead", 0 } };
	uint8_t *sb, *h, *p;
	struct kv *e;
	struct ptr bp;
	uint64_t i, j, qgen, total = 0, used = 0, lost = 0, limit = 0, sz;
	uint64_t dl[2], addr, size;
	uint64_t nofile = 0, noreach = 0;
	int ch, narena, nsnap = 0, orph = 0;

	while ((ch = getopt(argc, argv, "l:ov")) != -1)
		switch (ch) {
		case 'l':
			limit = strtoull(optarg, NULL, 10);
			break;
		case 'o':
			orph = 1;
			break;
		case 'v':
			verbose++;
			break;
		default:
			goto usage;
		}
	if (argc - optind != 1) {
usage:
		fprintf(stderr, "usage: gefscheck [-ov] [-l lost] image\n");
		return 2;
	}
	if ((fd = open(argv[optind], O_RDONLY)) == -1)
		err(1, "%s", argv[optind]);

	nblk = 2;
	sb = readblk(BLK);
	if (memcmp(sb, "gefs9.00", 8) != 0)
		errx(1, "%s: no gefs superblock", argv[optind]);
	narena = get(sb + 16, 4);
	if (narena < 1 || narena > 255)
		errx(1, "%d arenas", narena);
	p = sb + 24 + 16 + 32 + 8 + 8 + 8;
	qgen = get(p, 8);
	p += 8;
	if (hash(sb, p + narena * 16 - sb) != get(p + narena * 16, 8))
		errx(1, "superblock is damaged");

	/* the last arena tells how big it all is */
	nblk = get(p + (narena - 1) * 16, 8) / BLK + 1;
	h = readblk((nblk - 1) * BLK);
	sz = get(h + 2 + 16, 8);
	free(h);
	nblk += sz / BLK + 2;
	if ((state = calloc(nblk, 1)) == NULL)
		err(1, "calloc");

	for (i = 0; i < (uint64_t)narena; i++) {
		addr = get(p + i * 16, 8);
		h = readblk(addr);
		if (hash(h, BLK) != get(p + i * 16 + 8, 8)) {
			free(h);
			h = readblk(addr + BLK);
			if (hash(h, BLK) != get(p + i * 16 + 8, 8))
				errx(1, "arena %d is damaged", (int)i);
		}
		size = get(h + 2 + 16, 8);
		if (verbose)
			printf("arena %d: header in block %llu\n", (int)i,
			    (unsigned long long)addr / BLK);
		total += size / BLK - 2;
		for (j = 2; j < size / BLK; j++)
			state[addr / BLK + j] |= USED;
		readlog(get(h + 2, 8), qgen);
		for (j = 2; j < size / BLK; j++)
			used += state[addr / BLK + j] & USED;
		free(h);
	}

	bp.addr = get(sb + 24, 8);
	bp.hash = get(sb + 32, 8);
	bp.gen = 0;
	walk(bp, 1);
	for (e = snaps; e != NULL; e = e->next) {
		if (e->k[0] == Ksnap) {
			nsnap++;
			walk(getp(e->v + 48), 0);
			if (orph && bad == 0)
				nofile += ownerless(getp(e->v + 48).addr,
				    &noreach);
		} else if (e->k[0] == Kdlist) {
			dl[0] = get(e->v, 8);
			dl[1] = get(e->v + PTRSZ, 8);
			j = deadlist(dl[0], dl[1]);
			if (verbose)
				printf("deadlist %lld.%lld: %d blocks\n",
				    (long long)get(e->k + 1, 8),
				    (long long)get(e->k + 9, 8), (int)j);
		} else if (e->k[0] == Klabel && verbose)
			printf("snapshot %lld: %.*s\n",
			    (long long)get(e->v + 1, 8), e->nk - 1, e->k + 1);
	}
	deadlist(get(sb + 40, 8), get(sb + 56, 8));

	for (i = 0; i < nblk; i++) {
		cnt[0].n += !!(state[i] & TREE);
		cnt[1].n += !!(state[i] & DATA);
		cnt[2].n += !!(state[i] & LOG);
		cnt[3].n += !!(state[i] & DLIST);
		cnt[4].n += !!(state[i] & DEAD);
		/* headers and the gaps between arenas were never USED */
		if (state[i] == USED) {
			if (verbose && lost < 10) {
				p = readblk(i * BLK);
				printf("lost: block %#llx, starts %02x%02x\n",
				    (unsigned long long)i * BLK, p[0], p[1]);
				free(p);
			}
			lost++;
		}
	}
	printf("%llu blocks, %llu used, %llu lost, %d bad, %d trees:",
	    (unsigned long long)total, (unsigned long long)used,
	    (unsigned long long)lost, bad, nsnap);
	for (i = 0; i < sizeof(cnt) / sizeof(cnt[0]); i++)
		printf(" %s %llu", cnt[i].name, (unsigned long long)cnt[i].n);
	printf("\n");
	/* deleted, but the message has not reached the leaf yet */
	if (verbose)
		printf("%llu deletes of data wait in pivot buffers\n",
		    (unsigned long long)npend);
	if (orph)
		printf("%llu blocks of data without a file, "
		    "%llu names out of reach\n", (unsigned long long)nofile,
		    (unsigned long long)noreach);
	return bad != 0 || lost > limit || nofile != 0 || noreach != 0;
}
