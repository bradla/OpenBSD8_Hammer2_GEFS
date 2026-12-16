#include <sys/param.h>
#include <sys/malloc.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/systm.h>
#include <sys/atomic.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/dirent.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

/* Terminated so we can use them directly in C */
char*
unpackstr(char *p, char *e, char **s)
{
	int n;

	assert(e - p >= 3);
	n = UNPACK16(p);
	if(e - p < n + 3 || p[n+2] != 0)
		panic("broken string");
	*s = p+2;
	return p+3+n;
}

/* Terminated so we can use them directly in C */
char*
packstr(char *p, char *e, char *s, int n)
{
	assert(e - p >= n+3);
	PACK16(p, n);		p += 2;
	memmove(p, s, n);	p += n;
	*p = 0;			p += 1;
	return p;
}
		
void
dir2kv(vlong up, Xdir *d, Kvp *kv, char *buf, int nbuf)
{
	char *ek, *ev, *eb;

	ek = packdkey(buf, nbuf, up, d->name, strlen(d->name));
	kv->k.k = buf;
	kv->k.nk = ek - buf;
	eb = buf + nbuf;
	ev = packdval(ek, eb - ek, d);
	kv->v.v = ek;
	kv->v.nv = ev - ek;
}

char*
packdkey(char *p, int sz, vlong up, char *name, int nname)
{
	char *ep;

	ep = p + sz;
	PACK8(p, Kent);	p += 1;
	PACK64(p, up);	p += 8;
	if(name != nil)
		p = packstr(p, ep, name, nname);
	return p;
}

char*
unpackdkey(char *p, int sz, vlong *up)
{
	char key, *ep, *name;

	ep = p + sz;
	assert(sz > 9);
	key = UNPACK8(p);	p += 1;
	*up = UNPACK64(p);	p += 8;
	assert(key == Kent);
	p = unpackstr(p, ep, &name);
	assert(p <= ep);
	return name;
}

char*
packino(char *p, int sz, vlong qid)
{
	char *ep;

	ep = p+sz;
	PACK8(p, Kino);	p += 1;
	PACK64(p, qid);	p += 8;
	assert(p <= ep);
	return p;
}

char*
packsuper(char *p, int sz, vlong up)
{
	char *ep;

	ep = p+sz;
	PACK8(p, Kup);	p += 1;
	PACK64(p, up);	p += 8;
	assert(p <= ep);
	return p;
}

char*
packdval(char *p, int sz, Xdir *d)
{
	char *e;

	e = p + sz;
	PACK64(p, d->flag);	p += 8;
	PACK64(p, d->qid.path);	p += 8;
	PACK32(p, d->qid.vers);	p += 4;
	PACK8(p, d->qid.type);	p += 1;
	PACK32(p, d->mode);	p += 4;
	PACK64(p, d->atime);	p += 8;
	PACK64(p, d->mtime);	p += 8;
	PACK64(p, d->length);	p += 8;
	PACK32(p, d->uid);	p += 4;
	PACK32(p, d->gid);	p += 4;
	PACK32(p, d->muid);	p += 4;
	if (d->flag & GEFS_FDEVNOD) {
		PACK32(p, d->devt);	p += 4;
		PACK32(p, d->rdev);	p += 4;
	}
	assert(p <= e);
	return p;
}

/*
 * Decode just the value half of a dir entry (the packdval layout).
 * Kent values and Kino values share this layout; only Kent keys
 * carry a name, so callers that may see a Kino use this, not kv2dir.
 * d->name is left untouched.
 */
void
unpackdval(char *v, int nv, Xdir *d)
{
	char *ev;

	ev = v + nv;
	d->flag 	= UNPACK64(v);	v += 8;
	d->qid.path	= UNPACK64(v);	v += 8;
	d->qid.vers	= UNPACK32(v);	v += 4;
	d->qid.type	= UNPACK8(v);	v += 1;
	d->mode		= UNPACK32(v);	v += 4;
	d->atime	= UNPACK64(v);	v += 8;
	d->mtime	= UNPACK64(v);	v += 8;
	d->length	= UNPACK64(v);	v += 8;
	d->uid		= UNPACK32(v);	v += 4;
	d->gid		= UNPACK32(v);	v += 4;
	d->muid		= UNPACK32(v);	v += 4;
	if (d->flag & GEFS_FDEVNOD) {
		d->devt = UNPACK32(v);	v += 4;
		d->rdev = UNPACK32(v);	v += 4;
	}else{
		d->devt = 0;
		d->rdev = 0;
	}
	if(v != ev)
		panic("broken dir value");
}

void
kv2dir(Kvp *kv, Xdir *d)
{
	char *k, *ek, *v, *ev;

	memset(d, 0, sizeof(Xdir));
	k = kv->k.k + 9;
	ek = kv->k.k + kv->k.nk;
	assert(k <= ek);
	k = unpackstr(k, ek, &d->name);

	v = kv->v.v;
	ev = v + kv->v.nv;
	d->flag 	= UNPACK64(v);	v += 8;
	d->qid.path	= UNPACK64(v);	v += 8;
	d->qid.vers	= UNPACK32(v);	v += 4;
	d->qid.type	= UNPACK8(v);	v += 1;
	d->mode		= UNPACK32(v);	v += 4;
	d->atime	= UNPACK64(v);	v += 8;
	d->mtime	= UNPACK64(v);	v += 8;
	d->length	= UNPACK64(v);	v += 8;
	d->uid		= UNPACK32(v);	v += 4;
	d->gid		= UNPACK32(v);	v += 4;
	d->muid		= UNPACK32(v);	v += 4;
	if (d->flag & GEFS_FDEVNOD) {
		d->devt = UNPACK32(v);	v += 4;
		d->rdev = UNPACK32(v);	v += 4;
	}else{
		d->devt = 0;
		d->rdev = 0;
	}
	assert(v <= ev);
	if(k != ek)
		panic("broken dir");
	if(v != ev)
		panic("broken dir");
}

void
dir2statbuf(Xdir *d, struct vattr *va)
{
	va->va_rdev = 0;
	if (d->flag & GEFS_FSYMLINK){
		va->va_type = VLNK;
		va->va_mode = S_IFLNK | (d->mode & ALLPERMS);
	}else if (d->flag & GEFS_FDEVNOD) {
		va->va_type = gefs_d2v(d->devt);
		va->va_rdev = d->rdev;
		va->va_mode = gefs_d2m(d->devt) | (d->mode & ALLPERMS);
	}else if (d->qid.type & GEFS_QTDIR){
		va->va_type = VDIR;
		va->va_mode = S_IFDIR | (d->mode & ALLPERMS);
	}else{
		va->va_type = VREG;
		va->va_mode = (d->mode & ALLPERMS);
	}
	va->va_uid = d->uid;
	va->va_gid = d->gid;
	va->va_nlink = 1;
	va->va_uid = d->uid;
	va->va_gid = d->gid;
	va->va_fsid = 42; 	// TODO
	va->va_fileid = d->qid.path;
	va->va_size = d->length;
	va->va_blocksize = Blksz;
	va->va_atime.tv_sec = d->atime/Nsec;
	va->va_atime.tv_nsec = d->atime%Nsec;
	va->va_mtime.tv_sec = d->mtime/Nsec;
	va->va_mtime.tv_nsec = d->mtime%Nsec;
	va->va_ctime.tv_sec = d->mtime/Nsec;
	va->va_ctime.tv_nsec = d->mtime%Nsec;
	va->va_gen = d->qid.vers;
	va->va_flags = 0;	// TODO
	va->va_bytes = d->length;
	va->va_filerev = d->qid.vers;
	va->va_vaflags = 0;
	va->va_spare = 0;
}

void
kv2statbuf(Kvp *kv, struct vattr *va)
{
	Xdir d;

	kv2dir(kv, &d);
	dir2statbuf(&d, va);
}

void
kv2qid(Kvp *kv, Qid *q)
{
	char *v, *e;

	v = kv->v.v;
	e = v + kv->v.nv;
	q->path = UNPACK64(v);	v += 8;
	q->vers = UNPACK64(v);	v += 8;
	assert(v <= e);
}

void
kv2dlist(Kvp *kv, Dlist *dl)
{
	char *p, *e;

	p = kv->k.k;
	e = p + kv->k.nk;
	p++;
	dl->gen = UNPACK64(p);	p += 8;
	dl->bgen = UNPACK64(p);	p += 8;
	assert(p <= e);
	
	p = kv->v.v;
	e = p + kv->v.nv;
	dl->hd = unpackbp(p, e-p);	p += Ptrsz;
	dl->tl = unpackbp(p, e-p);	p += Ptrsz;
	assert(p <= e);
}

void
dlist2kv(Dlist *dl, Kvp *kv, char *buf, int nbuf)
{
	char *p, *e;

	assert(nbuf >= Dlkvpsz);
	p = buf;
	e = buf+nbuf;

	kv->k.k = p;
	*p++ = Kdlist;
	PACK64(p, dl->gen);	p += 8;
	PACK64(p, dl->bgen);	p += 8;
	kv->k.nk = (p - kv->k.k);
	
	kv->v.v = p;
	p = packbp(p, e-p, &dl->hd);
	p = packbp(p, e-p, &dl->tl);
	kv->v.nv = (p - kv->v.v);
}

void
tree2kv(Tree *t, Kvp *kv, char *buf, int nbuf)
{
	char *p, *e;

	p = buf;
	e = buf+nbuf;

	kv->k.k = p;
	if((p = packsnap(p, e-p, t->gen)) == nil)
		panic("packsnap");
	kv->k.nk = p - kv->k.k;

	kv->v.v = p;
	if((p = packtree(p, e-p, t)) == nil)
		panic("packtree");
	kv->v.nv = p - kv->v.v;
}

char*
retag2kv(vlong gen, vlong link, int dlbl, int dref, Kvp *kv, char *buf, int nbuf)
{
	char *p;

	assert(gen != -1);
	assert(nbuf >= 8+1+1);
	kv->k.k = buf;
	if((p = packsnap(buf, nbuf, gen)) == nil)
		panic("packsnap");
	kv->k.nk = p - buf;

	kv->v.v = p;
	PACK64(p, link);	p += 8;
	*p = dlbl;		p += 1;
	*p = dref;		p += 1;
	kv->v.nv = p - kv->v.v;
	return p;
}

void
lbl2kv(char *lbl, vlong gen, uint flg, Kvp *kv, char *buf, int nbuf)
{
	char *p;
	int n;

	n = strlen(lbl);
	assert(nbuf >= 1+n + 1+8+4);

	p = buf;
	kv->k.k = p;
	p[0] = Klabel;		p += 1;
	memcpy(p, lbl, n);	p += n;
	kv->k.nk = p - kv->k.k;

	kv->v.v = p;
	p[0] = Ksnap;		p += 1;
	PACK64(p, gen);		p += 8;
	PACK32(p, flg);		p += 4;
	kv->v.nv = p - kv->v.v;
}

char*
packlbl(char *p, int sz, char *name)
{
	int n;

	n = strlen(name);
	assert(sz >= n+1);
	p[0] = Klabel;		p += 1;
	memcpy(p, name, n);	p += n;
	return p;
}

char*
packsnap(char *p, int sz, vlong id)
{
	assert(sz >= Snapsz);
	p[0] = Ksnap;		p += 1;
	PACK64(p, id);		p += 8;
	return p;
}

char*
packbp(char *p, int sz, Bptr *bp)
{
	assert(sz >= Ptrsz);
	PACK64(p, bp->addr);	p += 8;
	PACK64(p, bp->hash);	p += 8;
	PACK64(p, bp->gen);	p += 8;
	return p;
}

Bptr
unpackbp(char *p, int sz)
{
	Bptr bp;

	assert(sz >= Ptrsz);
	bp.addr = UNPACK64(p);	p += 8;
	bp.hash = UNPACK64(p);	p += 8;
	bp.gen = UNPACK64(p);
	return bp;
}

Tree*
unpacktree(Tree *t, char *p, int sz)
{
	assert(sz >= Treesz);
	memset(t, 0, sizeof(Tree));
	t->nref = UNPACK32(p);		p += 4;
	t->nlbl = UNPACK32(p);		p += 4;
	t->ht = UNPACK32(p);		p += 4;
	t->flag = UNPACK32(p);		p += 4;
	t->gen = UNPACK64(p);		p += 8;
	t->pred = UNPACK64(p);		p += 8;
	t->succ = UNPACK64(p);		p += 8;
	t->base = UNPACK64(p);		p += 8;
	t->bp.addr = UNPACK64(p);	p += 8;
	t->bp.hash = UNPACK64(p);	p += 8;
	t->bp.gen = UNPACK64(p);	//p += 8;

	return t;
}

char*
packtree(char *p, int sz, Tree *t)
{
	assert(sz >= Treesz);
	PACK32(p, t->nref);	p += 4;
	PACK32(p, t->nlbl);	p += 4;
	PACK32(p, t->ht);	p += 4;
	PACK32(p, t->flag);	p += 4;
	PACK64(p, t->gen);	p += 8;
	PACK64(p, t->pred);	p += 8;
	PACK64(p, t->succ);	p += 8;
	PACK64(p, t->base);	p += 8;
	PACK64(p, t->bp.addr);	p += 8;
	PACK64(p, t->bp.hash);	p += 8;
	PACK64(p, t->bp.gen);	p += 8;
	return p;
}

char*
packarena(char *p, int sz, Arena *a)
{
	char *e;

	assert(sz >= Arenasz);
	e = p + Arenasz;
	PACK64(p, a->loghd.addr);	p += 8;	/* freelist addr */
	PACK64(p, a->loghd.hash);	p += 8;	/* freelist hash */
	PACK64(p, a->size);		p += 8;	/* arena size */
	PACK64(p, a->used);		p += 8;	/* arena used */
	assert(p <= e);
	return p;
}

char*
unpackarena(Arena *a, char *p, int sz)
{
	char *e;

	assert(sz >= Arenasz);
	memset(a, 0, sizeof(*a));

	e = p + Arenasz;
	a->loghd.addr = UNPACK64(p);	p += 8;
	a->loghd.hash = UNPACK64(p);	p += 8;
	a->loghd.gen = -1;		p += 0;
	a->size = UNPACK64(p);		p += 8;
	a->used = UNPACK64(p);		p += 8;
	a->logtl = nil;

	assert(p <= e);
	return p;
}

char*
packsb(char *p0, int sz, Gefs *fi)
{
	vlong nextqid, nextgen, qgen;
	uvlong h;
	char *p;
	int i;

	assert(sz == Blksz);
	assert(fi->narena < 512);
	p = p0;
	nextqid = fi->nextqid;
	nextgen = fi->nextgen;
	qgen = agetv(&fi->qgen);
	memcpy(p, "gefs9.00", 8);	p += 8;
	PACK32(p, Blksz);		p += 4;
	PACK32(p, Bufspc);		p += 4;
	PACK32(p, fi->narena);		p += 4;
	PACK32(p, fi->snap.ht);		p += 4;
	PACK64(p, fi->snap.bp.addr);	p += 8;
	PACK64(p, fi->snap.bp.hash);	p += 8;
	PACK64(p, fi->snapdl.hd.addr);	p += 8;
	PACK64(p, fi->snapdl.hd.hash);	p += 8;
	PACK64(p, fi->snapdl.tl.addr);	p += 8;
	PACK64(p, fi->snapdl.tl.hash);	p += 8;
	PACK64(p, fi->flag);		p += 8;
	PACK64(p, nextqid);		p += 8;
	PACK64(p, nextgen);		p += 8;
	PACK64(p, qgen);		p += 8;
	for(i = 0; i < fi->narena; i++){
		PACK64(p, fi->arenabp[i].addr);	p += 8;
		PACK64(p, fi->arenabp[i].hash);	p += 8;
	}
	h = gefs_bufhash(p0, p - p0);
	PACK64(p, h);			p += 8;
	return p;
}

int
gefs_unpacksb(Gefs *fi, char *p0, int sz)
{
	vlong qgen;
	uvlong dh, xh;
	char *p;
	int i;

	assert(sz == Blksz);
	p = p0;
	if(memcmp(p, "gefs9.00", 8) != 0){
		printf("unknown fs type\n");
		return -1;
	}
	p += 8;
	fi->blksz = UNPACK32(p);		p += 4;
	fi->bufspc = UNPACK32(p);		p += 4;
	fi->narena = UNPACK32(p);		p += 4;
	fi->snap.ht = UNPACK32(p);		p += 4;
	fi->snap.bp.addr = UNPACK64(p);		p += 8;
	fi->snap.bp.hash = UNPACK64(p);		p += 8;
	fi->snap.bp.gen = -1;			p += 0;
	fi->snapdl.hd.addr = UNPACK64(p);	p += 8;
	fi->snapdl.hd.hash = UNPACK64(p);	p += 8;
	fi->snapdl.hd.gen = -1;			p += 0;
	fi->snapdl.gen = -1;			p += 0;
	fi->snapdl.tl.addr = UNPACK64(p);	p += 8;
	fi->snapdl.tl.hash = UNPACK64(p);	p += 8;
	fi->snapdl.hd.gen = -1;			p += 0;
	fi->snapdl.gen = -1;			p += 0;
	fi->flag = UNPACK64(p);			p += 8;
	fi->nextqid = UNPACK64(p);		p += 8;
	fi->nextgen = UNPACK64(p);		p += 8;
	qgen = UNPACK64(p);			p += 8;
	fi->qgen = qgen;

	fi->arenabp = emalloc(fi->narena * sizeof(Bptr), 0);
	for(i = 0; i < fi->narena; i++){
		fi->arenabp[i].addr = UNPACK64(p);	p += 8;
		fi->arenabp[i].hash = UNPACK64(p);	p += 8;
		fi->arenabp[i].gen = -1;
	}
	xh = gefs_bufhash(p0, p - p0);
	dh = UNPACK64(p);			p += 8;
	if(dh != xh){
		printf("bad superblock hash\n");
		return -1;
	}
	assert(fi->narena < 256);	/* should be more than anyone needs */
	return 0;
}

int
kv2dirent(Kvp *kv, char *buf, int nbuf)
{
	struct dirent *dp = (struct dirent *)buf;
	char *name;
	uvlong qpath;
	ulong mode;
	int namlen, reclen;

	unpackstr(kv->k.k + 9, kv->k.k + kv->k.nk, &name);
	namlen = strlen(name);
	reclen = DIRENT_RECSIZE(namlen);

	if(reclen > nbuf)
		return -1;

	qpath = UNPACK64(kv->v.v + 8);   /* after flag[8] */
	mode = UNPACK32(kv->v.v + 21);   /* after flag[8]+qid.path[8]+vers[4]+type[1] */

	memset(dp, 0, reclen);
	dp->d_fileno = qpath;
	dp->d_off = 0;
	dp->d_reclen = reclen;
	dp->d_type = (mode & GEFS_DMDIR) ? DT_DIR : DT_REG;
	dp->d_namlen = namlen;
	memcpy(dp->d_name, name, namlen + 1);

	return reclen;
}

int
gefs_v2d(int v)
{
	switch(v){
	case VBLK:	return GEFS_DEVBLK;
	case VCHR:	return GEFS_DEVCHR;
	case VSOCK:	return GEFS_DEVSOCK;
	case VFIFO:	return GEFS_DEVFIFO;
	default:	panic("bad device");
	};
}

int
gefs_d2v(int d)
{
	switch(d){
	case GEFS_DEVBLK:	return VBLK;
	case GEFS_DEVCHR:	return VCHR;
	case GEFS_DEVSOCK:	return VSOCK;
	case GEFS_DEVFIFO:	return VFIFO;
	default:	panic("bad device");
	};
}

int
gefs_d2m(int d)
{
	switch(d){
	case GEFS_DEVBLK:	return S_IFBLK;
	case GEFS_DEVCHR:	return S_IFCHR;
	case GEFS_DEVSOCK:	return S_IFSOCK;
	case GEFS_DEVFIFO:	return S_IFIFO;
	default:	panic("bad device");
	};
}
