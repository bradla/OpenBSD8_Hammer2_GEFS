/*
 * Copyright (c) 2026 Ori Bernstein
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/dkio.h>
#include <sys/param.h>
#include <sys/disklabel.h>
#include <sys/mount.h>
#include <sys/stat.h>

#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <paths.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <util.h>

#include "newfs.h"

int	 fd;
int64_t	 nextgen;
int64_t  firstblk;
int	 nalloc;
int	 narena;
Arena	 arenas[32];
Bptr	 arenabp[32];
char	*disktype = NULL;

#define rotate_right(v, k)\
	(((v) >> (k)) | ((v) << (64 - (k))))
#define read_u64(ptr) \
	(*(uint64_t*)ptr)
#define read_u32(ptr) \
	(*(uint32_t*)ptr)
#define read_u16(ptr) \
	(*(uint16_t*)ptr)
#define read_u8(ptr) \
	(*(uint8_t*)ptr)

struct disklabel *getdisklabel(const char *, int);
struct partition *getpartition(int, const char *, char *[],
    struct disklabel **);

void
syncblk(Blk *b)
{
printf("pwrite (%llx,%llx,%llx)\n", b->bp.addr, b->bp.hash, b->bp.gen);
	if((pwrite(fd, b->buf, Blksz, b->bp.addr)) != Blksz)
		err(1, "write:");		
}

uint64_t
metrohash64_1(void * key, uint64_t len, uint32_t seed)
{
	enum {
		k0 = 0xC83A91E1ULL,
		k1 = 0x8648DBDBULL,
		k2 = 0x7BDEC03BULL,
		k3 = 0x2F5870A5ULL,
	};

	const uint8_t *ptr = key;
	const uint8_t *end = ptr + len;
	uint64_t v0, v1, v2, v3, t;
	
	uint64_t hash = ((((uint64_t) seed) + k2) * k0) + len;
	
	if(len >= 32){
		v0 = hash;
		v1 = hash;
		v2 = hash;
		v3 = hash;
		
		do{
			v0 += read_u64(ptr) * k0; v0 = rotate_right(v0, 29) + v2; ptr += 8;
			v1 += read_u64(ptr) * k1; v1 = rotate_right(v1, 29) + v3; ptr += 8;
			v2 += read_u64(ptr) * k2; v2 = rotate_right(v2, 29) + v0; ptr += 8;
			v3 += read_u64(ptr) * k3; v3 = rotate_right(v3, 29) + v1; ptr += 8;
		}while(ptr <= (end - 32));

		t = ((v0 + v3) * k0) + v1; v2 ^= rotate_right(t, 33) * k1;
		t = ((v1 + v2) * k1) + v0; v3 ^= rotate_right(t, 33) * k0;
		t = ((v0 + v2) * k0) + v3; v0 ^= rotate_right(t, 33) * k1;
		t = ((v1 + v3) * k1) + v2; v1 ^= rotate_right(t, 33) * k0;
		hash += v0 ^ v1;
	}
	
	if((end - ptr) >= 16){
		v0 = hash + (read_u64(ptr) * k0); ptr += 8; v0 = rotate_right(v0, 33) * k1;
		v1 = hash + (read_u64(ptr) * k1); ptr += 8; v1 = rotate_right(v1, 33) * k2;
		t = v0 * k0; v0 ^= rotate_right(t, 35) + v1;
		t = v1 * k3; v1 ^= rotate_right(t, 35) + v0;
		hash += v1;
	}
	
	if((end - ptr) >= 8){
		hash += read_u64(ptr) * k3; ptr += 8;
		hash ^= rotate_right(hash, 33) * k1;
		
	}
	
	if((end - ptr) >= 4){
		hash += read_u32(ptr) * k3; ptr += 4;
		hash ^= rotate_right(hash, 15) * k1;
	}
	
	if((end - ptr) >= 2){
		hash += read_u16(ptr) * k3; ptr += 2;
		hash ^= rotate_right(hash, 13) * k1;
	}
	
	if((end - ptr) >= 1){
		hash += read_u8 (ptr) * k3;
		hash ^= rotate_right(hash, 25) * k1;
	}
	
	hash ^= rotate_right(hash, 33);
	hash *= k0;
	hash ^= rotate_right(hash, 33);

	return hash;
}

uint64_t
bufhash(void *src, size_t len)
{
	return metrohash64_1(src, len, 0x6765);
}

uint64_t
blkhash(Blk *b)
{
	return metrohash64_1(b->buf, Blksz, 0x6765);
}

static int64_t
blkalloc(void)
{
	nalloc++;
	return firstblk + nalloc*Blksz;
}

static Blk*
cachepluck(void)
{
	Blk *b;

	if((b = calloc(1, sizeof(Blk))) == NULL)
		err(1, "calloc");
	return b;
}

static Blk*
initblk(Blk *b, int64_t bp, int64_t gen, int ty)
{
	b->type = ty;
	b->bp.addr = bp;
	b->bp.hash = -1;
	b->bp.gen = gen;
	switch(ty){
	case Tdat:
		b->data = b->buf;
		break;
	case Tarena:
		b->data = b->buf+2;
		break;
	case Tdlist:
	case Tlog:
		b->logsz = 0;
		b->logp = (Bptr){-1, -1, -1};
		b->data = b->buf + Loghdsz;
		break;
	case Tpivot:
		b->data = b->buf + Pivhdsz;
		break;
	case Tleaf:
		b->data = b->buf + Leafhdsz;
		break;
	}
	b->nval = 0;
	b->valsz = 0;
	b->nbuf = 0;
	b->bufsz = 0;
	b->logsz = 0;
	return b;
}

static Blk*
newblk(int ty)
{
	int64_t bp;
	Blk *b;

	bp = blkalloc();
	b = cachepluck();
	initblk(b, bp, -1, ty);
	return b;
}

void
finalize(Blk *b)
{
	if(b->type != Tdat)
		PACK16(b->buf, b->type);

	switch(b->type){
	default:
		abort();
		break;
	case Tpivot:
		PACK16(b->buf+2, b->nval);
		PACK16(b->buf+4, b->valsz);
		PACK16(b->buf+6, b->nbuf);
		PACK16(b->buf+8, b->bufsz);
		break;
	case Tleaf:
		PACK16(b->buf+2, b->nval);
		PACK16(b->buf+4, b->valsz);
		break;
	case Tdlist:
	case Tlog:
		b->logh = bufhash(b->data, b->logsz);
		PACK16(b->buf+2, b->logsz);
		PACK64(b->buf+4, b->logh);
		packbp(b->buf+12, Ptrsz, &b->logp);
		break;
	case Tdat:
	case Tarena:
	case Tsuper:
		break;
	}

	b->bp.hash = blkhash(b);
}

static void
initadm(Blk *r, Blk *u, int nu)
{
	char *p, kbuf[Keymax], vbuf[Inlmax];
	Kvp kv;
	Xdir d;

	/* nb: values must be inserted in key order */
	kv.k.k = kbuf;
	kv.k.nk = Offksz;
	kv.v.v = vbuf;
	kv.v.nv = Ptrsz;
	kbuf[0] = Kdat;
	PACK64(kbuf+1, (uint64_t)Qadmuser);
	PACK64(kbuf+9, 0ULL);
	packbp(kv.v.v, kv.v.nv, &u->bp);
	setval(r, &kv);

	/* stupid quirk, we sort by length and then alphabet.. */
	fillxdir(&d, Qctl, "ctl", GEFS_QTFILE, 0664, 0);
	dir2kv(Qadmroot, &d, &kv, vbuf, sizeof(vbuf));
	setval(r, &kv);

	fillxdir(&d, Qadmuser, "users", GEFS_QTFILE, 0664, nu);
	dir2kv(Qadmroot, &d, &kv, vbuf, sizeof(vbuf));
	setval(r, &kv);

	fillxdir(&d, Qstatus, "status", GEFS_QTFILE, 0664, 0);
	dir2kv(Qadmroot, &d, &kv, vbuf, sizeof(vbuf));
	setval(r, &kv);

	fillxdir(&d, Qadmroot, "", GEFS_QTDIR, GEFS_DMDIR|0775, 0);
	dir2kv(-1, &d, &kv, vbuf, sizeof(vbuf));
	setval(r, &kv);

	p = packsuper(kbuf, sizeof(kbuf), Qadmroot);
	kv.k.k = kbuf;
	kv.k.nk = p - kbuf;
	p = packdkey(vbuf, sizeof(vbuf), -1, "", 0);
	kv.v.v = vbuf;
	kv.v.nv = p - vbuf;
	setval(r, &kv);
}

static void
initroot(Blk *r)
{
	char *p, kbuf[Keymax], vbuf[Inlmax];
	Kvp kv;
	Xdir d;

	/* nb: values must be inserted in key order */
	fillxdir(&d, Qmainroot, "", GEFS_QTDIR, GEFS_DMDIR|0775, 0);
	dir2kv(-1, &d, &kv, vbuf, sizeof(vbuf));
	setval(r, &kv);

	p = packsuper(kbuf, sizeof(kbuf), Qmainroot);
	kv.k.k = kbuf;
	kv.k.nk = p - kbuf;
	p = packdkey(vbuf, sizeof(vbuf), -1, "", 0);
	kv.v.v = vbuf;
	kv.v.nv = p - vbuf;
	setval(r, &kv);
}

static void
initsnap(Blk *s, Blk *r, Blk *a)
{
	char *p, *e, buf[Kvmax];
	Tree t;
	Kvp kv;

	lbl2kv("adm", 1, Lmut, &kv, buf, sizeof(buf));
	setval(s, &kv);
	lbl2kv("empty", 0, 0, &kv, buf, sizeof(buf));
	setval(s, &kv);
	lbl2kv("main", 2, Lmut, &kv, buf, sizeof(buf));
	setval(s, &kv);

	p = buf;
	e = p + sizeof(buf);

	/* empty */
	kv.k.k = p;
	p = packsnap(buf, e - p, 0);
	kv.k.nk = p - kv.k.k;
	kv.v.v = p;
	memset(&t, 0, sizeof(Tree));
	t.flag = 0;
	t.nref = 2;
	t.nlbl = 1;
	t.ht = 1;
	t.gen = nextgen++;
	t.base = -1;
	t.pred = -1;
	t.succ = -1;
	t.bp = r->bp;
	p = packtree(p, e - p, &t);
	kv.v.nv = p - kv.v.v;
	setval(s, &kv);

	p = buf;
	e = p + sizeof(buf);

	/* adm */
	kv.k.k = p;
	p = packsnap(p, e - p, 1);
	kv.k.nk = p - kv.k.k;
	kv.v.v = p;
	memset(&t, 0, sizeof(Tree));
	t.nref = 0;
	t.nlbl = 1;
	t.ht = 1;
	t.gen = nextgen++;
	t.base = 0;
	t.pred = -1;
	t.succ = -1;
	t.bp = a->bp;
	p = packtree(p, e - p, &t);
	kv.v.nv = p - kv.v.v;
	setval(s, &kv);

	p = buf;
	e = p + sizeof(buf);

	/* main */
	kv.k.k = p;
	p = packsnap(buf, e - p, 2);
	kv.k.nk = p - kv.k.k;
	kv.v.v = p;
	memset(&t, 0, sizeof(Tree));
	t.nref = 0;
	t.nlbl = 1;
	t.ht = 1;
	t.gen = nextgen++;
	t.base = 0;
	t.pred = -1;
	t.succ = -1;
	t.bp = r->bp;
	p = packtree(p, e - p, &t);
	kv.v.nv = p - kv.v.v;
	setval(s, &kv);
}

static void
initarena(Arena *a, uint64_t hdaddr, int64_t asz)
{
	Blk *b, *h0, *h1;
	uint64_t addr;
	char *p;

	b = cachepluck();

	addr = hdaddr+2*Blksz;	/* leave room for arena hdr */

	a->loghd.addr = -1;
	a->loghd.hash = -1;
	a->loghd.gen = -1;

	memset(b->buf, 0, sizeof(b->buf));
	b->type = Tlog;
	b->bp.addr = addr;
	b->logsz = 0;
	b->logp = (Bptr){-1, -1, -1};
	b->data = b->buf + Loghdsz;

	p = b->buf + Loghdsz;
	b->logp = (Bptr){-1, -1, -1};
	PACK64(p, addr|LogFree);	p += 8;	/* addr */
	PACK64(p, asz-2*Blksz);		p += 8;	/* len */
	PACK64(p, b->bp.addr|LogAlloc);	p += 8;	/* addr */
	PACK64(p, Blksz);		p += 8;	/* len */
	PACK64(p, (uint64_t)LogSync);	p += 8;	/* barrier */
	b->logsz = p - b->data;
	finalize(b);
	syncblk(b);
	a->logtl = b;

	a->loghd = b->bp;
	a->loghd.gen = -1;
	a->size = asz;
	a->used = Blksz;

	h0 = cachepluck();
	h1 = cachepluck();

	memset(h0->buf, 0, sizeof(h0->buf));
	h0->type = Tarena;
	h0->bp.addr = hdaddr;
	h0->data = h0->buf+2;
	packarena(h0->data, Arenasz, a);
	finalize(h0);
	syncblk(h0);
	a->h0 = h0;

	memset(h1->buf, 0, sizeof(h1->buf));
	h1->type = Tarena;
	h1->bp.addr = hdaddr+Blksz;
	h1->data = h1->buf+2;
	packarena(h1->data, Arenasz, a);
	finalize(h1);
	syncblk(h1);
	a->h1 = h1;
}

void
usage(void)
{
	extern char *__progname;
	fprintf(stderr, "usage: %s [-F] [-T type] special-device\n", __progname);
	exit(1);
}

int
main(int argc, char **argv)
{
	struct disklabel *dl;
	struct partition *pt;
	Blk *sb0, *sb1, *tb, *mb, *ab, *ub;
	int64_t sz, asz, off;
	Gefs fs;
	Arena *a;
	Tree r, snap;
	char *utab, *special;
	struct stat sb;
	int i, ch, Fflag;

	Fflag = 0;
	while ((ch = getopt(argc, argv, "FT:")) != -1){
		switch(ch){
		case 'F':
			Fflag = 1;
			break;
		case 'T':
			disktype = optarg;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;

	if(argc == 0)
		usage();
	if(Fflag) {
		if ((fd = open(argv[0], O_RDWR)) == -1)
			err(1, "open %s:", argv[0]);
		if(fstat(fd, &sb) == -1)
			err(1, "fstat %s:", argv[0]);
		sz = sb.st_size;
	} else {
		if ((fd = opendev(argv[0], O_RDWR, 0, &special)) == -1)
			err(1, "open %s:", argv[0]);
		pt = getpartition(fd, special, argv, &dl);
		sz = DL_GETPSIZE(pt) * dl->d_secsize;
	}

	printf("reaming %s\n", argv[0]);
	if(sz < 128*MiB+Blksz)
		err(1, "ream: disk too small");

	sz = sz - sz%Blksz - 3*Blksz;
	narena = (sz + 4096ULL*GiB - 1) / (4096ULL*GiB);
	if(narena < 8)
		narena = 8;
	if(narena >= nitems(arenas))
		narena = 32;

	/* the arenas start after the boot area (see Bootrsv) */
	off = 2*Blksz + Bootrsv;
	asz = (sz - Bootrsv)/narena;
	asz = asz - (asz % Blksz) - 2*Blksz;

	memset(&fs, 0, sizeof(fs));
	fs.narena = narena;
	fs.arenas = arenas;

	sb0 = cachepluck();
	sb1 = cachepluck();
	sb0->type = Tsuper;
	sb1->type = Tsuper;
	sb0->bp = (Bptr){Blksz, -1, -1};
	sb1->bp = (Bptr){sz+2*Blksz, -1, -1};

	fs.arenabp = arenabp;
	for(i = 0; i < narena; i++){
		a = &arenas[i];
		printf("\tarena %d: %lld blocks at %llx\n", i, asz/Blksz, off);
		initarena(a, off, asz);
		fs.arenabp[i] = a->h0->bp;
		off += asz+2*Blksz;

	}

	firstblk = arenas[0].logtl->bp.addr;
	mb = newblk(Tleaf);
	ab = newblk(Tleaf);
	ub = newblk(Tdat);
	tb = newblk(Tleaf);

	initroot(mb);
	finalize(mb);
	syncblk(mb);

	r.ht = 1;
	r.bp = mb->bp;

	utab =
		"-1:adm::root\n"
		"0:none::\n"
		"1:root:root:\n";
	memcpy(ub->data, utab, strlen(utab));
	finalize(ub);
	syncblk(ub);
	initadm(ab, ub, strlen(utab));
	finalize(ab);
	syncblk(ab);

	r.ht = 1;
	r.bp = ab->bp;

	/*
	 * Now that we have a completely empty fs, give it
	 * a single snap block that the tree will insert
	 * into, and take a snapshot as the initial state.
	 */
	initsnap(tb, mb, ab);
	finalize(tb);
	syncblk(tb);

	fs.snap.bp = tb->bp;
	fs.snap.ht = 1;
	fs.snapdl.hd.addr = -1;
	fs.snapdl.hd.hash = -1;
	fs.snapdl.tl.addr = -1;
	fs.snapdl.tl.hash = -1;

	fs.nextqid = Nreamqid;
	fs.nextgen = nextgen;

	/*
	 * We need to write back all of the arenas
	 * with the updated free lists
	 */
	for(i = 0; i < narena; i++){
		a = &arenas[i];
		if(i == 0){
			PACK64(a->logtl->data+24, (uint64_t)(nalloc+1)*Blksz);
			a->used = (nalloc+1)*Blksz;
		}
		finalize(a->logtl);
		syncblk(a->logtl);
		a->loghd = a->logtl->bp;
		a->loghd.gen = -1;
		packarena(a->h0->data, Blksz, a);
		finalize(a->h0);
		syncblk(a->h0);
		packarena(a->h1->data, Blksz, a);
		finalize(a->h1);
		syncblk(a->h1);
		fs.arenabp[i] = a->h0->bp;
printf("%d: (%llx,%llx,%llx)\n", i, a->h0->bp.addr, a->h0->bp.hash, a->h0->bp.gen);
printf("%d: (%llx,%llx,%llx)\n", i, a->h1->bp.addr, a->h1->bp.hash, a->h1->bp.gen);
	}

	/*
	 * Finally, write back the superblock and backup
	 * superblock.
	 */
	packsb(sb0->buf, Blksz, &fs);
	packsb(sb1->buf, Blksz, &fs);
	finalize(sb0);
	finalize(sb1);
	syncblk(sb0);
	syncblk(sb1);
}

struct disklabel *
getdisklabel(const char *s, int fd)
{
	static struct disklabel lab;

	if (ioctl(fd, DIOCGDINFO, (char *)&lab) == -1) {
		if (disktype != NULL) {
			struct disklabel *lp;

			lp = getdiskbyname(disktype);
			if (lp == NULL)
				errx(EXIT_FAILURE, "%s: unknown disk type",
				    disktype);
			return (lp);
		}
		warn("ioctl (GDINFO)");
		errx(EXIT_FAILURE,
		    "%s: can't read disk label; disk type must be specified",
		    s);
	}
	return (&lab);
}

struct partition *
getpartition(int fd, const char *s, char *argv[], struct disklabel **dl)
{
	struct stat st;
	const char *cp;
	struct disklabel *lp;
	struct partition *pp;

	if (fstat(fd, &st) == -1)
		err(EXIT_FAILURE, "%s", s);
	if (S_ISBLK(st.st_mode))
		errx(EXIT_FAILURE, "%s: block device", s);
	if (!S_ISCHR(st.st_mode))
		warnx("%s: not a character-special device", s);
	if (*argv[0] == '\0')
		errx(EXIT_FAILURE, "empty partition name supplied");
	cp = argv[0] + strlen(argv[0]) - 1;
	if (DL_PARTNAME2NUM(*cp) == -1 && !isdigit((unsigned char)*cp))
		errx(EXIT_FAILURE, "%s: can't figure out file system partition", argv[0]);
	lp = getdisklabel(s, fd);
	if (isdigit((unsigned char)*cp))
		pp = &lp->d_partitions[0];
	else
		pp = &lp->d_partitions[DL_PARTNAME2NUM(*cp)];
	if (DL_GETPSIZE(pp) == 0) 
		errx(EXIT_FAILURE, "%s: `%c' partition is unavailable", argv[0], *cp);
	*dl = lp;
	return pp;
}

