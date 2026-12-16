#include <sys/param.h>
#include <sys/systm.h>
#include <sys/atomic.h>
#include <sys/errno.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/kernel.h>
#include <sys/vnode.h>
#include <sys/specdev.h>
#include <sys/lock.h>
#include <sys/mount.h>
#include <sys/buf.h>
#include <sys/fcntl.h>
#include <sys/disklabel.h>
#include <sys/ioctl.h>
#include <sys/malloc.h>
#include <sys/dirent.h>
#include <sys/disk.h>
#include <sys/dkio.h>
#include <sys/stdint.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

vlong	gefs_blkalloc_lk(Arena*, int);
vlong	gefs_blkalloc(int, uint, int);
int	gefs_blkdealloc_lk(Arena*, vlong);
Blk*	gefs_initblk(Blk*, vlong, vlong, int);
int	gefs_readblk(Blk*, struct buf*, Bptr, int);

enum {
	Emask,
	Ectr,
};

Blk*
gefs_cget(uvlong addr)
{
	uint32_t h;
	Blk *p;

	h = gefs_ihash(addr) % nelem(fs->bpin);
	rw_enter(&fs->bpinlk, RW_READ);
	for(p = fs->bpin[h]; p != NULL; p = p->cnext)
		if(p->bp.addr == addr){
			atomic_add_int_nv(&p->ref, 1);
			break;
		}
	rw_exit(&fs->bpinlk);
	return p;
}

void
gefs_pin(Blk *b)
{
	uint32_t h;

	if(gefs_checkflag(b, Bpin, 0))
		return;
	gefs_setflag(b, Bpin, 0);
	h = gefs_ihash(b->bp.addr) % nelem(fs->bpin);
	rw_enter(&fs->bpinlk, RW_WRITE);
	b->cnext = fs->bpin[h];
	fs->bpin[h] = b;
	rw_exit(&fs->bpinlk);
}

void
gefs_unpin(Blk *b)
{
	uint32_t h;
	Blk **pp;

	assert(gefs_checkflag(b, Bpin, 0));
	h = gefs_ihash(b->bp.addr) % nelem(fs->bpin);
	rw_enter(&fs->bpinlk, RW_WRITE);
	for(pp = &fs->bpin[h]; *pp != NULL; pp = &(*pp)->cnext)
		if((*pp)->bp.addr == b->bp.addr)
			break;
	*pp = (*pp)->cnext;
	rw_exit(&fs->bpinlk);
}

int
gefs_checkflag(Blk *b, int set, int clr)
{
	long v;

	v = atomic_load_int(&b->flag);
	return (v & (set|clr)) == set;
}

void
gefs_setflag(Blk *b, int set, int clr)
{
	long ov, nv;

	while(1){
		ov = atomic_load_int(&b->flag);
		nv = (ov & ~clr) | set;
		if(acasl(&b->flag, ov, nv))
			break;
	}
}

void
gefs_syncblk(Blk *b)
{
	bassert(b, gefs_checkflag(b, Bfinal, 0));
	bassert(b, b->bp.addr >= 0);
	tracex("syncblk", b->bp, b->type, -1);
	if(gefs_rawio(b, B_WRITE) != 0)
		panic("%s: write @%llx", Eio, b->bp.addr);
	gefs_setflag(b, 0, Bdirty);
}


int
gefs_readblk(Blk *b, struct buf *buf, Bptr bp, int flg)
{
	vlong xh, ck;
	char *p;

	b->cnext = nil;
	b->cprev = nil;
	b->hnext = nil;

	b->bp.addr = bp.addr;
	b->bp.hash = -1;
	b->bp.gen = -1;

	b->nval = 0;
	b->valsz = 0;
	b->nbuf = 0;
	b->bufsz = 0;
	b->logsz = 0;

	p = b->b->b_data + 2;
	b->type = (flg&GBraw) ? Tdat : UNPACK16(b->b->b_data+0);
	switch(b->type){
	default:
		gefs_broke("invalid block type %d @%llx", b->type, bp.addr);
		break;
	case Tdat:
	case Tsuper:
		b->data = b->b->b_data;
		break;
	case Tarena:
		b->data = p;
		break;
	case Tdlist:
	case Tlog:
		b->logsz = UNPACK16(p);		p += 2;
		b->logh = UNPACK64(p);		p += 8;
		b->logp = unpackbp(p, Ptrsz);	p += Ptrsz;
		bassert(b, p - b->b->b_data == Loghdsz);
		b->data = p;
		break;
	case Tpivot:
		b->nval = UNPACK16(p);		p += 2;
		b->valsz = UNPACK16(p);		p += 2;
		b->nbuf = UNPACK16(p);		p += 2;
		b->bufsz = UNPACK16(p);		p += 2;
		bassert(b, p - b->b->b_data == Pivhdsz);
		b->data = p;
		break;
	case Tleaf:
		b->nval = UNPACK16(p);		p += 2;
		b->valsz = UNPACK16(p);		p += 2;
		bassert(b, p - b->b->b_data == Leafhdsz);
		b->data = p;
		break;
	}
	if(b->type == Tlog || b->type == Tdlist){
		xh = b->logh;
		ck = gefs_bufhash(b->data, b->logsz);
	}else{
		xh = bp.hash;
		ck = gefs_blkhash(b);
	}
	if((flg&GBnochk) == 0 && ck != xh){
		printf("invalid block hash: %llx %llx != %llx", bp.addr, xh, ck);
		return EIO;
	}
	return 0;
}

/*
 * the log runs inside the allocator, so it must never
 * block allocating anything from the cache.
 * HACK HACK HACK
 */
int
gefs_rawio(Blk *b, int rw)
{
	struct buf *bp;
	int s;

	bp = b->b;
	bp->b_dev = fs->dev->v_rdev;
	bp->b_blkno = b->bp.addr / DEV_BSIZE;
	bp->b_bcount = Blksz;
	bp->b_resid = Blksz;
	if(rw == B_WRITE && bp->b_vp != NULL){
		s = splbio();
		bp->b_vp->v_numoutput++;
		splx(s);
	}
	CLR(bp->b_flags, B_READ | B_WRITE | B_DONE | B_ERROR | B_EINTR);
	SET(bp->b_flags, B_BUSY | B_RAW | rw);
	VOP_STRATEGY(fs->dev, bp);
	return biowait(bp);
}

Arena*
gefs_pickarena(uint ty, uint hint, int tries)
{
	uint n, r;

	r = atomic_add_int_nv(&fs->roundrobin, 1)/2048;
	if(ty == Tdat)
		n = hint % (fs->narena - 1) + r + 1;
	else
		n = r;
	return &fs->arenas[(n + tries) % fs->narena];
}

Arena*
gefs_getarena(vlong b)
{
	int hi, lo, mid;
	vlong alo, ahi;
	Arena *a;

	lo = 0;
	hi = fs->narena;
	if(b == fs->sb0.addr)
		return &fs->arenas[0];
	if(b == fs->sb1.addr)
		return &fs->arenas[hi-1];
	while(1){
		mid = (hi + lo)/2;
		a = &fs->arenas[mid];
		alo = a->h0.addr;
		ahi = alo + a->size + 2*Blksz;
		if(b < alo)
			hi = mid-1;
		else if(b > ahi)
			lo = mid+1;
		else
			return a;
	}
}


void
gefs_freerange(Avltree *t, vlong off, vlong len)
{
	Arange *r, *s;

	assert(len % Blksz == 0);
	r = malloc(sizeof(Arange), M_TEMP, M_WAITOK | M_ZERO);
	r->off = off;
	r->len = len;
	assert(avllookup(t, &r->avl, 0) == nil);
	avlinsert(t, &r->avl);

Again:
	s = (Arange*)avlprev(&r->avl);
	if(s != nil){
		if(s->off+s->len == r->off){
			avldelete(t, &r->avl);
			s->len = s->len + r->len;
			free(r, M_TEMP, sizeof(Arange));
			r = s;
			goto Again;
		}
		assert(s->off+s->len < r->off);
	}
	s = (Arange*)avlnext(&r->avl);
	if(s != nil){
		if(r->off+r->len == s->off){
			avldelete(t, &r->avl);
			s->off = r->off;
			s->len = s->len + r->len;
			free(r, M_TEMP, sizeof(Arange));
			r = s;
			goto Again;
		}
		assert(r->off+r->len < s->off);
	}
}

void
gefs_grabrange(Avltree *t, vlong off, vlong len)
{
	Arange *r, *s, q;
	vlong l;

	assert(len % Blksz == 0);
	q.off = off;
	q.len = len;
	r = (Arange*)avllookup(t, &q.avl, -1);
	if(r == nil || off + len > r->off + r->len)
		panic("bad lookup");

	if(off == r->off){
		r->off += len;
		r->len -= len;
	}else if(off + len == r->off + r->len){
		r->len -= len;
	}else if(off > r->off && off+len < r->off + r->len){
		s = malloc(sizeof(Arange), M_TEMP, M_WAITOK | M_ZERO);
		l = r->len;
		s->off = off + len;
		r->len = off - r->off;
		s->len = l - r->len - len;
		avlinsert(t, &s->avl);
	}else
		panic("bad range");

	if(r->len == 0){
		avldelete(t, &r->avl);
		free(r, M_TEMP, sizeof(Arange));
	}
}

Blk*
gefs_mklogblk(Arena *a, vlong o)
{
	Blk *lb;

	lb = a->logbuf[0];
	if(lb == a->logtl)
		lb = a->logbuf[1];
	bassert(lb, atomic_load_int(&lb->ref) == 1);
	atomic_swap_uint(&lb->flag, Bstatic);
	gefs_initblk(lb, o, -1, Tlog);
	traceb("logblk" , lb->bp);
	lb->lasthold0 = lb->lasthold;
	lb = gefs_holdblk(lb);
	return lb;
}

/*
 * Logs an allocation. Must be called
 * with arena lock held. Duplicates some
 * of the work in allocblk to prevent
 * recursion.
 */
int
gefs_logappend(Arena *a, vlong off, vlong len, int op)
{
	vlong o, start, end;
	Blk *lb;
	char *p;

	assert((off & 0xff) == 0);
	assert(op == LogAlloc || op == LogFree || op == LogSync);
	if(op != LogSync){
		start = a->h0.addr;
		end = start + a->size + 2*Blksz;
		assert(off >= start);
		assert(off < end);
	}
	lb = a->logtl;
	bassert(lb, atomic_load_int(&lb->ref) > 0);
	bassert(lb, lb->type == Tlog);
	bassert(lb, lb->logsz >= 0);

	if(gefs_checkflag(lb, 0, Bdirty))
		gefs_setflag(lb, Bdirty, Bfinal);

	/*
	 * move to the next block when we have
	 * too little room in the log:
	 * We're appending up to 16 bytes as
	 * part of the operation, followed by
	 * 16 bytes of new log entry allocation
	 * and chaining.
	 */
	if(lb->logsz >= Logspc - Logslop){
		o = gefs_blkalloc_lk(a, 0);
		if(o == -1)
			return ENOSPC;
		p = lb->data + lb->logsz;
		PACK64(p, o|LogAlloc1);
		lb->logsz += 8;
		lb->logp = (Bptr){o, -1, -1};
		lb = gefs_mklogblk(a, o);
	}
	if(len == Blksz){
		if(op == LogAlloc)
			op = LogAlloc1;
		else if(op == LogFree)
			op = LogFree1;
	}
	off |= op;
	p = lb->data + lb->logsz;
	PACK64(p, off);
	lb->logsz += 8;
	if(op >= Log2wide){
		PACK64(p+8, len);
		lb->logsz += 8;
	}
	if(lb != a->logtl){
		gefs_finalize(lb);
		gefs_syncblk(lb);
		gefs_finalize(a->logtl);
		gefs_syncblk(a->logtl);
		gefs_dropblk(a->logtl);
		a->logtl = lb;
		a->nlog++;
	}
	return 0;
}

void
gefs_loadlog(Arena *a, Bptr bp)
{
	vlong ent, off, len, gen;
	int op, i, n;
	char *d;
	Blk *b;


	dprint("loadlog %llx\n", bp.addr);
	traceb("loadlog", bp);
	b = a->logbuf[0];
	while(1){
		bassert(b, gefs_checkflag(b, Bstatic, Bpin));
		gefs_holdblk(b);
		b->bp.addr = bp.addr;
		if(gefs_rawio(b, B_READ) != 0)
			gefs_broke("%s: log @%llx", Eio, bp.addr);
		gefs_readblk(b, nil, bp, 0);
		dprint("\tload %llx chain %llx\n", bp.addr, b->logp.addr);
		a->nlog++;
		for(i = 0; i < b->logsz; i += n){
			d = b->data + i;
			ent = UNPACK64(d);
			op = ent & 0xff;
			off = ent & ~0xff;
			n = (op >= Log2wide) ? 16 : 8;
			switch(op){
			case LogSync:
				gen = ent >> 8;
				dprint("\tlog@%x: sync %lld\n", i, gen);
				if(gen >= agetv(&fs->qgen)){
					if(a->logtl == nil){
						b->logp = Zb;
						b->logsz = i;
						a->logtl = b;
						gefs_setflag(b, Bdirty, 0);
						return;
					}
					gefs_dropblk(b);
					return;
				}
				break;
	
			case LogAlloc:
			case LogAlloc1:
				len = (op >= Log2wide) ? UNPACK64(d+8) : Blksz;
				dprint("\tlog@%x alloc: %llx+%llx\n", i, off, len);
				gefs_grabrange(a->free, off & ~0xff, len);
				a->used += len;
				break;
			case LogFree:
			case LogFree1:
				len = (op >= Log2wide) ? UNPACK64(d+8) : Blksz;
				dprint("\tlog@%x free: %llx+%llx\n", i, off, len);
				gefs_freerange(a->free, off & ~0xff, len);
				a->used -= len;
				break;
			default:
				dprint("\tlog@%x: log op %d\n", i, op);
				gefs_broke("%s: log op %d", Ecorrupt, op);
				break;
			}
		}
		if(b->logp.addr == -1){
			a->logtl = b;
			return;
		}
		bp = b->logp;
		gefs_dropblk(b);
	}
}

void
gefs_flushlog(Arena *a)
{
	if(gefs_checkflag(a->logtl, 0, Bdirty|Bstatic))
		return;
	gefs_finalize(a->logtl);
	gefs_syncblk(a->logtl);
}

int
gefs_compresslog(Arena *a)
{
	int i, nr, nblks, nlog;
	vlong sz, *blks;
	Blk *b;
	Arange *r;
	char *p;

	gefs_flushlog(a);
	/*
	 * Prepare what we're writing back.
	 * Arenas must be sized so that we can
	 * keep the merged log in memory for
	 * a rewrite.
	 */
	sz = 0;
	nr = 0;
	nlog = 0;
	for(r = (Arange*)avlmin(a->free); r != nil; r = (Arange*)avlnext((Avl*)r)){
		sz += 16;
		nr++;
	}

	/*
	 * Make a pessimistic estimate of the number of blocks
	 * needed to store the ranges, as well as the blocks
	 * used to store the range allocations.
	 *
	 * This does modify the tree, but it's safe because
	 * we can only be removing entries from the tree, not
	 * splitting or inserting new ones.
	 */
	nblks = (sz+Logspc)/(Logspc - Logslop) + 16*nr/(Logspc-Logslop) + 1;
	if((blks = malloc(nblks*sizeof(vlong), M_TEMP, M_ZERO)) == nil)
		return ENOMEM;
	for(i = 0; i < nblks; i++){
		blks[i] = gefs_blkalloc_lk(a, 1);
		if(blks[i] == -1){
			free(blks, M_TEMP, nblks*sizeof(vlong));
			return ENOSPC;
		}
	}

	/* fill up the log with the ranges from the tree */
	i = 0;
	b = gefs_mklogblk(a, blks[i++]);
	for(r = (Arange*)avlmin(a->free); r != nil; r = (Arange*)avlnext((Avl*)r)){
		if(b->logsz >= Logspc - Logslop){
			b->logp = (Bptr){blks[i], -1, -1};
			gefs_finalize(b);
			gefs_syncblk(b);
			gefs_dropblk(b);
			nlog++;
			b = gefs_mklogblk(a, blks[i++]);
		}
		p = b->data + b->logsz;
		PACK64(p+0, r->off|LogFree);
		PACK64(p+8, r->len);
		b->logsz += 16;
	}
	gefs_finalize(b);
	gefs_syncblk(b);	/* panic on failure */

	/*
	 * now we have a valid freelist, and we can start
	 * appending stuff to it. Clean up the eagerly
	 * allocated extra blocks.
	 *
	 * Note that we need to drop the reference to the
	 * old logtl before we free the old blocks, because
	 * deallocating a block may require another block.
	 */
	gefs_dropblk(a->logtl);
	a->loghd = (Bptr){blks[0], -1, -1};
	a->logtl = b;	/* written back by sync() later */
	a->nlog = nlog;
	a->lastlogsz = nlog;

	/* May add blocks to new log */
	for(; i < nblks; i++)
		gefs_blkdealloc_lk(a, blks[i]);
	free(blks, M_TEMP, nblks*sizeof(vlong));
	return 0;
}

int
gefs_logbarrier(Arena *a, vlong gen)
{
	return gefs_logappend(a, gen<<8, 0, LogSync);
}

/*
 * Allocate from an arena, with lock
 * held. May be called multiple times
 * per operation, to alloc space for
 * the alloc log.
 */
vlong
gefs_blkalloc_lk(Arena *a, int seq)
{
	Arange *r;
	vlong b;

	if(seq)
		r = (Arange*)avlmin(a->free);
	else
		r = (Arange*)avlmax(a->free);
	if(r == nil)
		return -1;
	if(!fs->usereserve && a->size - a->used <= a->reserve)
		return -1;

	/*
	 * A bit of sleight of hand here:
	 * while we're changing the sorting
	 * key, but we know it won't change
	 * the sort order because the tree
	 * covers disjoint ranges
	 */
	if(seq){
		b = r->off;
		r->len -= Blksz;
		r->off += Blksz;
	}else{
		r->len -= Blksz;
		b = r->off + r->len;
	}
	if(r->len == 0){
		avldelete(a->free, &r->avl);
		free(r, M_TEMP, sizeof(Arange));
	}
	a->used += Blksz;
	tracex("blkalloc" , Zb, b, getcallerpc(&a));
//	printf("blkalloc %llx seq %d caller %p\n", b, seq, (void*)getcallerpc(&a));
	return b;
}

int
gefs_blkdealloc_lk(Arena *a, vlong ba)
{
	struct buf *b;
	int err;

	if(incore(fs->dev, ba/DEV_BSIZE) != NULL){
		b = getblk(fs->dev, ba/DEV_BSIZE, Blksz, 0, INFSLP);
		SET(b->b_flags, B_INVAL);
		brelse(b);
	}
	if((err = gefs_logappend(a, ba, Blksz, LogFree)) != 0)
		return err;
	gefs_freerange(a->free, ba, Blksz);
	a->used -= Blksz;
	return 0;
}

vlong
gefs_blkalloc(int ty, uint hint, int seq)
{
	Arena *a;
	vlong b;
	int tries;

	tries = 0;
Again:
	a = gefs_pickarena(ty, hint, tries);
	/*
	 * Loop through the arena up to 2 times.
	 * The first pass tries to find an arena
	 * that has space and is not in use, the
	 * second waits until an arena is free.
	 */
	if(tries == 2*fs->narena)
		return -1;
	tries++;
	if(tries < fs->narena){
		if(rw_enter(&a->lk, RW_WRITE | RW_NOSLEEP) != 0)
			goto Again;
	}else
		rw_enter(&a->lk, RW_WRITE);
	b = gefs_blkalloc_lk(a, seq);
	if(b == -1){
		rw_exit(&a->lk);
		goto Again;
	}
	if(gefs_logappend(a, b, Blksz, LogAlloc) != 0){
		rw_exit(&a->lk);
		return -1;
	}
	rw_exit(&a->lk);
	return b;
}

Blk*
gefs_initblk(Blk *b, vlong bp, vlong gen, int ty)
{
	char *d;

	d = b->b->b_data;
	b->type = ty;
	b->bp.addr = bp;
	b->bp.hash = -1;
	b->bp.gen = gen;
	switch(ty){
	case Tdat:
		b->data = d;
		break;
	case Tarena:
		b->data = d+2;
		break;
	case Tdlist:
	case Tlog:
		b->logsz = 0;
		b->logp = (Bptr){-1, -1, -1};
		b->data = d + Loghdsz;
		break;
	case Tpivot:
		b->data = d + Pivhdsz;
		break;
	case Tleaf:
		b->data = d + Leafhdsz;
		break;
	}
	gefs_setflag(b, Bdirty, 0);
	b->nval = 0;
	b->valsz = 0;
	b->nbuf = 0;
	b->bufsz = 0;
	b->logsz = 0;
	b->alloced = getcallerpc(&b);

	return b;
}

Blk*
gefs_newdblk(Tree *t, vlong hint, int seq)
{
	vlong bp;
	Blk *b;

	if((bp = gefs_blkalloc(Tdat, hint, seq)) == -1)
		return NULL;
	b = malloc(sizeof(Blk), M_TEMP, M_WAITOK|M_ZERO);
	b->ref = 1;
	b->b = getblk(fs->dev, bp/DEV_BSIZE, Blksz, 0, INFSLP);
	gefs_initblk(b, bp, t->memgen, Tdat);
	gefs_pin(b);
	return b;
}

Blk*
gefs_newblk(Tree *t, int ty)
{
	vlong bp;
	Blk *b;

	if((bp = gefs_blkalloc(ty, 0, 0)) == -1)
		return NULL;
	b = malloc(sizeof(Blk), M_TEMP, M_WAITOK|M_ZERO);
	b->ref = 1;
	b->b = getblk(fs->dev, bp/DEV_BSIZE, Blksz, 0, INFSLP);
	gefs_initblk(b, bp, t->memgen, ty);
	gefs_pin(b);
	return b;
}

Blk*
gefs_dupblk(Tree *t, Blk *b)
{
	Blk *r;

	if((r = gefs_newblk(t, b->type)) == nil)
		return nil;

	tracex("dup" , b->bp, b->type, t->gen);
	r->bp.hash = -1;
	r->nval = b->nval;
	r->valsz = b->valsz;
	r->nbuf = b->nbuf;
	r->bufsz = b->bufsz;
	r->logsz = b->logsz;
	r->alloced = getcallerpc(&t);
	memcpy(r->b->b_data, b->b->b_data, Blksz);
	gefs_pin(r);
	return r;
}

void
gefs_finalize(Blk *b)
{
	char *d;

	d = b->b->b_data;
	if(b->type != Tdat)
		PACK16(d, b->type);

	switch(b->type){
	default:
		panic("finalize: bad block type %d", b->type);
		break;
	case Tpivot:
		PACK16(d+2, b->nval);
		PACK16(d+4, b->valsz);
		PACK16(d+6, b->nbuf);
		PACK16(d+8, b->bufsz);
		break;
	case Tleaf:
		PACK16(d+2, b->nval);
		PACK16(d+4, b->valsz);
		break;
	case Tdlist:
	case Tlog:
		b->logh = gefs_bufhash(b->data, b->logsz);
		PACK16(d+2, b->logsz);
		PACK64(d+4, b->logh);
		packbp(d+12, Ptrsz, &b->logp);
		break;
	case Tdat:
	case Tarena:
	case Tsuper:
		break;
	}

	b->bp.hash = gefs_blkhash(b);
	gefs_setflag(b, Bdirty|Bfinal, 0);
}

Blk*
gefs_getblk(Bptr bp, int flg, int *err)
{
	struct buf *buf;
	Blk *b;

	if((b = gefs_cget(bp.addr)) != NULL)
		return b;
	/*
	 * this sucks a bit; we keep the pinned, until we drop it;
	 * we're exclusive, but we don't need to be.
	 */
	if((*err = bread(fs->dev, bp.addr/DEV_BSIZE, Blksz, &buf)) != 0)
		return nil;
	b = emalloc(sizeof(Blk), 1);
	b->ref = 1;
	b->b = buf;
	if((*err = gefs_readblk(b, buf, bp, flg)) != 0){
		brelse(buf);
		free(b, M_TEMP, sizeof(Blk));
		return nil;
	}
	b->bp.hash = bp.hash;
	b->bp.gen = bp.gen;
	b->alloced = getcallerpc(&bp);
	gefs_pin(b);
	return b;
}


Blk*
gefs_holdblk(Blk *b)
{
	atomic_add_int_nv(&b->ref, 1);
	b->lasthold = getcallerpc(&b);
	return b;
}

void
gefs_dropblk(Blk *b)
{
	if(b == nil)
		return;
	if(atomic_add_int_nv(&b->ref, -1) != 0)
		return;
	/* preallocated log buffers are never freed */
	if(gefs_checkflag(b, Bstatic, 0))
		return;
	gefs_unpin(b);
	if(gefs_checkflag(b, Bdirty, 0))
		bdwrite(b->b);
	else
		brelse(b->b);
	free(b, M_TEMP, sizeof(Blk));
}

ushort
gefs_blkfill(Blk *b)
{
	switch(b->type){
	case Tpivot:
		return 2*b->nbuf + b->bufsz +  2*b->nval + b->valsz;
	case Tleaf:
		return 2*b->nval + b->valsz;
	default:
		panic("invalid block @%lld\n", b->bp.addr);
	}
}

void
gefs_limbo(int op, Limbo *l)
{
	Limbo *p;
	ulong ge;

	l->op = op;
	while(1){
		ge = atomic_load_int(&fs->epoch) & Emask;
		p = agetp(&fs->limbo[ge]);
		l->next = p;
		if(acasp(&fs->limbo[ge], p, l) == p){
			atomic_add_int_nv(&fs->nlimbo, 1);
			break;
		}
	}
}

void
gefs_freeblk(Tree *t, Blk *b)
{
	if(t == &fs->snap || (t != nil && b->bp.gen < t->memgen)){
		tracex("killb", b->bp, getcallerpc(&t), -1);
		gefs_killblk(t, b->bp);
		return;
	}
	tracex("freeb", b->bp, getcallerpc(&t), -1);
	gefs_setflag(b, Blimbo, 0);
	gefs_holdblk(b);
	bassert(b, atomic_load_int(&b->ref) > 1);
	gefs_limbo(DFblk, (Limbo*)b);
}

void
gefs_freebp(Tree *t, Bptr bp)
{
	Bfree *f;

	if(t == &fs->snap || (t != nil && bp.gen < t->memgen)){
		tracex("killb", bp, getcallerpc(&t), -1);
		gefs_killblk(t, bp);
		return;
	}
	tracex("freeb", bp, getcallerpc(&t), -1);
	f = malloc(sizeof(Bfree), M_TEMP, M_WAITOK|M_ZERO);
	f->bp = bp;
	gefs_limbo(DFbp, (Limbo*)f);
}

void
gefs_epochstart(void)
{
	atomic_add_int_nv(&fs->epoch, Ectr);
	membar_enter();
}

void
gefs_epochend(void)
{
	ulong e;

	assert((atomic_load_int(&fs->epoch) & ~Emask) != 0);
	membar_exit();
	e = atomic_add_int_nv(&fs->epoch, -Ectr);
	if((e & ~0x3) == 0)
		wakeup(&fs->epoch);
}

int
gefs_epochclean(void)
{
	ulong c, e, ge;
	int delay;
	vlong ba;
	Limbo *p, *n;
	Dlist *dl;
	Blk *b;
	Bfree *f;
	Arena *a;

	if(rw_enter(&fs->epochlk, RW_WRITE|RW_NOSLEEP) != 0)
		return 0;
	delay = 0;
	c = atomic_load_int(&fs->nlimbo);
	e = atomic_load_int(&fs->epoch);
	ge = e & Emask;
Again:
	if((e & ~Emask) != 0){
		if(c < 128 /*fs->cmax/4*/){
			rw_exit(&fs->epochlk);
			return 0;
		}
		if(delay++ == 300)
			printf("gefs: stalled epoch %lx\n", e);
		tsleep_nsec(&fs->epoch, PWAIT, "gefsepoch", MSEC_TO_NSEC(delay));
		goto Again;
	}
	/*
	 * limbo[ge+1] was retired two generations back, and no
	 * reader from before this instant remains, so nothing can
	 * reach it.  if a reader arrives between the swap and the
	 * advance, the CAS fails and we skip the advance: the
	 * swapped list is still stale enough to free, and the next
	 * clean will advance the generation.
	 */
	p = atomic_swap_ptr(&fs->limbo[(ge+1)&Emask], nil);
	acasl(&fs->epoch, e, (ge+1)&Emask);
	rw_exit(&fs->epochlk);

	for(; p != nil; p = n){
		n = p->next;
		switch(p->op){
		case DFclose:
			gefs_closesnap((Tree*)p);
			break;
		case DFtree:
			free(p, M_TEMP, sizeof(Tree));
			break;
		case DFmnt:
			free(p, M_TEMP, sizeof(Mount));
			break;
		case DFbp:
			f = (Bfree*)p;
			a = gefs_getarena(f->bp.addr);
			rw_enter(&a->lk, RW_WRITE);
			if(gefs_blkdealloc_lk(a, f->bp.addr) != 0) {
				printf("dealloc failed\n");
				atomic_add_int_nv(&fs->rdonly, 1);
			}
			rw_exit(&a->lk);
			free(f, M_TEMP, sizeof(Bfree));
			break;
		case DFblk:
			b = (Blk*)p;
			ba = b->bp.addr;
			a = gefs_getarena(ba);
			gefs_setflag(b, Bfreed, Bdirty|Blimbo);
			gefs_dropblk(b);
			rw_enter(&a->lk, RW_WRITE);
			if (gefs_blkdealloc_lk(a, ba) != 0) {
				printf("dealloc failed\n");
				atomic_add_int_nv(&fs->rdonly, 1);
			}
			rw_exit(&a->lk);
			break;
		case DFdlist:
			dl = (Dlist*)p;
			gefs_freedl(dl, 1);
			free(dl, M_TEMP, sizeof(Dlist));
			break;
		default:
			panic("limbo list");
		}
		atomic_add_int_nv(&fs->nlimbo, -1);
	}
	return 1;
}

void
gefs_enqueue(Blk *b)
{
	assert(gefs_checkflag(b, Bdirty, Bqueued|Bstatic));
	assert(b->bp.addr >= 0);
	assert(b->ref == 1);
	gefs_finalize(b);
//	bawrite(b->b);
//	printf("enqueue %llx type %d gen %lld\n", b->bp.addr, b->type, b->bp.gen);
//	gefs_syncblk(b);
#ifdef NOTYET
	Arena *a;
	Qent qe;

	finalize(b);
	if(checkflag(b, 0, Bcached)){
		cacheins(b);
		b->cached = getcallerpc(&b);
	}
	holdblk(b);

	b->enqueued = getcallerpc(&b);
	traceb("queueb", b->bp);
	a = getarena(b->bp.addr);
	qe.op = Qwrite;
	qe.bp = b->bp;
	qe.b = b;
	gefs_qput(a->sync, qe);
#endif
}
