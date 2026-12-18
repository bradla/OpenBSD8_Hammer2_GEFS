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

#include <uvm/uvm.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

vlong	gefs_blkalloc_lk(Gefs*, Arena*, int, int);
vlong	gefs_blkalloc(Gefs*, int, uint, int);
int	gefs_blkdealloc_lk(Gefs*, Arena*, vlong);
static void gefs_invalbuf(Gefs*, vlong, int);
static void rawstart(Gefs*, Blk*, int);
Blk*	gefs_initblk(Blk*, vlong, vlong, int);
int	gefs_readblk(Gefs*, Blk*, struct buf*, Bptr, int);

int gefs_nfreeb, gefs_nkillb;

enum {
	Emask,
	Ectr,
};

/*
 * Who may use the last blocks of an arena. File data stops at the
 * reserve, so that there is room for what it takes to delete files
 * and to sync: without that, a full file system could never be made
 * less full. The allocation log comes last of all, because blocks
 * can't even be freed without it.
 */
enum {
	Rdat,
	Rmeta,
	Rlog,

	Logresv	= 8*Blksz,	/* left for the log, in each arena */
};

/*
 * Every use of a block needs a Blk for a moment: keep a few at hand. The
 * kernel lock protects them, as it does the buffer cache.
 */
static Blk *blkfree;
static int nblkfree;

static Blk*
gefs_allocblk(void)
{
	Blk *b;

	KERNEL_ASSERT_LOCKED();
	if((b = blkfree) == NULL)
		return malloc(sizeof(Blk), M_TEMP, M_WAITOK|M_ZERO);
	blkfree = b->cnext;
	nblkfree--;
	memset(b, 0, sizeof(Blk));
	return b;
}

static void
gefs_relblk(Blk *b)
{
	KERNEL_ASSERT_LOCKED();
	if(nblkfree >= 64){
		free(b, M_TEMP, sizeof(Blk));
		return;
	}
	b->cnext = blkfree;
	blkfree = b;
	nblkfree++;
}

Blk*
gefs_cget(Gefs *fs, uvlong addr)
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
gefs_pin(Gefs *fs, Blk *b)
{
	uint32_t h;
	int s;

	if(gefs_checkflag(b, Bpin, 0))
		return;
	gefs_setflag(b, Bpin, 0);
	h = gefs_ihash(b->bp.addr) % nelem(fs->bpin);
	rw_enter(&fs->bpinlk, RW_WRITE);
	b->cnext = fs->bpin[h];
	fs->bpin[h] = b;
	rw_exit(&fs->bpinlk);

	/* gefs_bread() can share it now */
	s = splbio();
	if(ISSET(b->b->b_flags, B_WANTED)){
		CLR(b->b->b_flags, B_WANTED);
		wakeup(b->b);
	}
	splx(s);
}

void
gefs_unpin(Gefs *fs, Blk *b)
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

/*
 * Start to write a block, and wait for that. In between, the block must
 * not be changed or given back.
 */
void
gefs_startblk(Gefs *fs, Blk *b)
{
	bassert(b, gefs_checkflag(b, Bfinal, 0));
	bassert(b, b->bp.addr >= 0);
	tracex("syncblk", b->bp, b->type, -1);
	rawstart(fs, b, B_WRITE);
}

void
gefs_waitblk(Blk *b)
{
	if(biowait(b->b) != 0)
		panic("%s: write @%llx", Eio, b->bp.addr);
	gefs_setflag(b, 0, Bdirty);
}

void
gefs_syncblk(Gefs *fs, Blk *b)
{
	gefs_startblk(fs, b);
	gefs_waitblk(b);
}

/*
 * A Blk goes when its last user drops it, but the buffer stays in the
 * buffer cache. To checksum it again each time it is used costs more than
 * everything else, so remember in the buffer what its checksum is. These
 * fields are for nfs, and nobody else looks at them in a buffer of a disk.
 *
 * Only for blocks of data and of the tree: they don't change once they have
 * a checksum. A buffer starts with 0, "not known", and is freed with the
 * block; gefs_bread() clears it when it reads from the disk.
 */
static void
gefs_setsum(struct buf *buf, uvlong h)
{
	buf->b_validoff = (int)(h & 0xffffffff);
	buf->b_validend = (int)(h >> 32);
}

static uvlong
gefs_getsum(struct buf *buf)
{
	return (uvlong)(uint)buf->b_validend << 32 | (uint)buf->b_validoff;
}

int
gefs_readblk(Gefs *fs, Blk *b, struct buf *buf, Bptr bp, int flg)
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
		if(flg & GBnochk){
			/* probing (at mount): not a gefs block, fail softly */
			printf("gefs: block @%llx has unknown type %d, not gefs?\n",
			    bp.addr, b->type);
			return EINVAL;
		}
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
	}else if(bp.hash != 0 && gefs_getsum(buf) == bp.hash){
		/* still in memory since it was checked or made */
		return 0;
	}else{
		Pstart(t0);
		xh = bp.hash;
		ck = gefs_blkhash(b);
		Pend(PFhash, t0);
	}
	if((flg&GBnochk) == 0 && ck != xh){
		printf("gefs: invalid block hash: %llx %llx != %llx\n", bp.addr, xh, ck);
		return EIO;
	}
	if(b->type == Tdat || b->type == Tpivot || b->type == Tleaf)
		gefs_setsum(buf, ck);
	return 0;
}

/*
 * the log runs inside the allocator, so it must never
 * block allocating anything from the cache.
 * HACK HACK HACK
 */
static void
rawstart(Gefs *fs, Blk *b, int rw)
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
}

int
gefs_rawio(Gefs *fs, Blk *b, int rw)
{
	rawstart(fs, b, rw);
	return biowait(b->b);
}

/*
 * gefs_rawio() marks the buffer as raw. That is right for the log
 * buffers, but others go back to the buffer cache.
 */
void
gefs_unraw(Blk *b)
{
	CLR(b->b->b_flags, B_RAW);
}

/*
 * Write one block that is held by somebody, and so can't be written
 * by the buffer cache.
 */
static void
gefs_flushheld(Gefs *fs, Blk *b)
{
	int s;

	s = splbio();
	buf_undirty(b->b);
	splx(s);
	if(gefs_rawio(fs, b, B_WRITE) != 0)
		panic("%s: write @%llx", Eio, b->bp.addr);
	gefs_unraw(b);
	gefs_setflag(b, 0, Bdirty);
}

/*
 * Wait until everything that was written so far is on the disk.
 * The caller holds mutlk, so that no new blocks are made, and none
 * is half filled in. A reader may hold any block at any time; its
 * buffer is busy then, and has to be written from here.
 */
void
gefs_flushdev(Gefs *fs)
{
	int i, s, dirty;
	Blk *b;

	do{
		dirty = 0;
		for(i = 0; i < nelem(fs->bpin); i++){
		Again:
			rw_enter(&fs->bpinlk, RW_READ);
			for(b = fs->bpin[i]; b != NULL; b = b->cnext)
				if(gefs_checkflag(b, Bdirty, 0) ||
				    ISSET(b->b->b_flags, B_DELWRI))
					break;
			if(b != NULL)
				gefs_holdblk(b);
			rw_exit(&fs->bpinlk);
			if(b != NULL){
				gefs_flushheld(fs, b);
				gefs_dropblk(fs, b);
				dirty = 1;
				goto Again;
			}
		}
		vflushbuf(fs->dev, 0);
		s = splbio();
		vwaitforio(fs->dev, 0, "gefsflush", INFSLP);
		if(!LIST_EMPTY(&fs->dev->v_dirtyblkhd)){
			/* somebody is just reading it in */
			dirty = 1;
			tsleep_nsec(&fs->dev, PRIBIO, "gefsdirty",
			    MSEC_TO_NSEC(1));
		}
		splx(s);
	}while(dirty);
}

Arena*
gefs_pickarena(Gefs *fs, uint ty, uint hint, int tries)
{
	uint n, r;

	/*
	 * Stay in one arena for a while: the blocks we free there are the
	 * next we use, and their buffers are still in memory.
	 */
	r = (uint)atomic_add_int_nv(&fs->roundrobin, 1)/16384;
	if(ty == Tdat)
		n = hint % (fs->narena - 1) + r + 1;
	else
		n = r;
	return &fs->arenas[(n + tries) % fs->narena];
}

Arena*
gefs_getarena(Gefs *fs, vlong b)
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
gefs_mklogblk(Gefs *fs, Arena *a, vlong o)
{
	Blk *lb;

	lb = a->logbuf[0];
	if(lb == a->logtl)
		lb = a->logbuf[1];
	bassert(lb, atomic_load_int(&lb->ref) == 1);
	atomic_swap_uint(&lb->flag, Bstatic);
	/* this one is written without the buffer cache */
	gefs_invalbuf(fs, o, 0);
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
 *
 * When the log is loaded, it counts up to the LogSync of the sync that the
 * superblock is from. A sync doesn't touch the logs where nothing happened,
 * so what comes next must not look as if it was before that sync: a->needgen
 * is the LogSync that has to go in front of it.
 */
int
gefs_logappend(Gefs *fs, Arena *a, vlong off, vlong len, int op)
{
	vlong o, start, end, gen;
	int err;
	Blk *lb;
	char *p;

	assert((off & 0xff) == 0);
	assert(op == LogAlloc || op == LogFree || op == LogSync);
	if(op != LogSync){
		start = a->h0.addr;
		end = start + a->size + 2*Blksz;
		assert(off >= start);
		assert(off < end);
		if((gen = a->needgen) != -1){
			a->needgen = -1;
			if((err = gefs_logbarrier(fs, a, gen)) != 0){
				a->needgen = gen;
				return err;
			}
		}
		a->logdirty = 1;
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
		o = gefs_blkalloc_lk(fs, a, 0, Rlog);
		if(o == -1)
			return ENOSPC;
		p = lb->data + lb->logsz;
		PACK64(p, o|LogAlloc1);
		lb->logsz += 8;
		lb->logp = (Bptr){o, -1, -1};
		lb = gefs_mklogblk(fs, a, o);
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
		gefs_syncblk(fs, lb);
		gefs_finalize(a->logtl);
		gefs_syncblk(fs, a->logtl);
		gefs_dropblk(fs, a->logtl);
		a->logtl = lb;
		a->nlog++;
	}
	return 0;
}

void
gefs_loadlog(Gefs *fs, Arena *a, Bptr bp)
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
		if(gefs_rawio(fs, b, B_READ) != 0)
			gefs_broke("%s: log @%llx", Eio, bp.addr);
		gefs_readblk(fs, b, nil, bp, 0);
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
					gefs_dropblk(fs, b);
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
		gefs_dropblk(fs, b);
	}
}

void
gefs_flushlog(Gefs *fs, Arena *a)
{
	if(gefs_checkflag(a->logtl, 0, Bdirty|Bstatic))
		return;
	gefs_finalize(a->logtl);
	gefs_syncblk(fs, a->logtl);
}

int
gefs_compresslog(Gefs *fs, Arena *a)
{
	int i, nr, nblks, nlog;
	vlong sz, *blks;
	Blk *b;
	Arange *r;
	char *p;

	gefs_flushlog(fs, a);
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
	if((blks = malloc(nblks*sizeof(vlong), M_TEMP, M_WAITOK|M_ZERO)) == nil)
		return ENOMEM;
	for(i = 0; i < nblks; i++){
		blks[i] = gefs_blkalloc_lk(fs, a, 1, Rmeta);
		if(blks[i] == -1){
			/* not logged yet: just put them back */
			while(--i >= 0){
				gefs_freerange(a->free, blks[i], Blksz);
				a->used -= Blksz;
			}
			free(blks, M_TEMP, nblks*sizeof(vlong));
			return ENOSPC;
		}
	}

	/* fill up the log with the ranges from the tree */
	i = 0;
	b = gefs_mklogblk(fs, a, blks[i++]);
	for(r = (Arange*)avlmin(a->free); r != nil; r = (Arange*)avlnext((Avl*)r)){
		if(b->logsz >= Logspc - Logslop){
			b->logp = (Bptr){blks[i], -1, -1};
			gefs_finalize(b);
			gefs_syncblk(fs, b);
			gefs_dropblk(fs, b);
			nlog++;
			b = gefs_mklogblk(fs, a, blks[i++]);
		}
		p = b->data + b->logsz;
		PACK64(p+0, r->off|LogFree);
		PACK64(p+8, r->len);
		b->logsz += 16;
	}
	gefs_finalize(b);
	gefs_syncblk(fs, b);	/* panic on failure */

	/*
	 * now we have a valid freelist, and we can start
	 * appending stuff to it. Clean up the eagerly
	 * allocated extra blocks.
	 *
	 * Note that we need to drop the reference to the
	 * old logtl before we free the old blocks, because
	 * deallocating a block may require another block.
	 */
	gefs_dropblk(fs, a->logtl);
	a->loghd = (Bptr){blks[0], -1, -1};
	a->logtl = b;	/* written back by sync() later */
	a->nlog = nlog;
	a->lastlogsz = nlog;
	/* the old log ends where it did; nothing in this one counts yet */
	a->logdirty = 1;
	a->needgen = -1;

	/* May add blocks to new log */
	for(; i < nblks; i++)
		gefs_blkdealloc_lk(fs, a, blks[i]);
	free(blks, M_TEMP, nblks*sizeof(vlong));
	return 0;
}

int
gefs_logbarrier(Gefs *fs, Arena *a, vlong gen)
{
	return gefs_logappend(fs, a, gen<<8, 0, LogSync);
}

/*
 * Allocate from an arena, with lock
 * held. May be called multiple times
 * per operation, to alloc space for
 * the alloc log.
 */
vlong
gefs_blkalloc_lk(Gefs *fs, Arena *a, int seq, int resv)
{
	Arange *r;
	vlong b, keep;

	if(seq)
		r = (Arange*)avlmin(a->free);
	else
		r = (Arange*)avlmax(a->free);
	if(r == nil)
		return -1;
	if(resv == Rlog)
		keep = 0;
	else if(resv == Rmeta || fs->usereserve)
		keep = Logresv;
	else
		keep = a->reserve;
	if(a->size - a->used <= keep)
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

/* Throw away the buffer of a block that isn't in use, if there is one. */
static void
gefs_invalbuf(Gefs *fs, vlong ba, int kept)
{
	struct buf *b;

	b = incore(fs->dev, ba/DEV_BSIZE);
	if(b == NULL || (kept && (ISSET(b->b_flags, B_BUSY) || !b->b_dirtyoff)))
		return;
	b = getblk(fs->dev, ba/DEV_BSIZE, Blksz, 0, INFSLP);
	SET(b->b_flags, B_INVAL);
	brelse(b);
}

/*
 * The block at ba is free now. We never write in place, so each change frees
 * a block, and the allocator soon comes back to the same addresses. To throw
 * away the buffer unmaps its memory, which interrupts all other CPUs, and
 * costs more than the rest of a write: keep the buffers of the last Nkeepbuf
 * blocks, marked with b_dirtyoff (which is for nfs, like those of
 * gefs_setsum()). What is in them doesn't matter any more, and they must not
 * be written. gefs_initblk() takes the mark away.
 */
static void
gefs_keepbuf(Gefs *fs, vlong ba)
{
	struct buf *b;
	vlong old;
	int s, i;

	if(incore(fs->dev, ba/DEV_BSIZE) == NULL)
		return;
	b = getblk(fs->dev, ba/DEV_BSIZE, Blksz, 0, INFSLP);
	s = splbio();
	buf_undirty(b);
	splx(s);
	gefs_setsum(b, 0);
	b->b_dirtyoff = 1;
	brelse(b);

	i = fs->nkeep++ % Nkeepbuf;
	old = fs->keep[i];
	fs->keep[i] = ba;
	if(old != 0 && old != ba)
		gefs_invalbuf(fs, old, 1);
}

/*
 * A sync changes the snap tree in several steps, and each one replaces blocks
 * of the one before. Neither the old superblock nor the new one will refer to
 * those, so don't write them. They can't be used again before that sync is
 * done; but somebody who reads the tree as it was may want them, and if they
 * were thrown out of memory, the disk doesn't have them: then do write them.
 */
void
gefs_dropstale(Gefs *fs)
{
	struct buf *b;
	int i, s;

	if((atomic_load_int(&fs->epoch) & ~Emask) == 0){
		for(i = 0; i < fs->nstale; i++){
			s = splbio();
			b = incore(fs->dev, fs->stale[i]/DEV_BSIZE);
			if(b == NULL || (b->b_flags & (B_BUSY|B_DELWRI)) != B_DELWRI){
				splx(s);
				continue;
			}
			bufcache_take(b);
			buf_acquire(b);
			buf_undirty(b);
			splx(s);
			brelse(b);
		}
	}
	fs->nstale = 0;
}

int
gefs_blkdealloc_lk(Gefs *fs, Arena *a, vlong ba)
{
	int err;

	gefs_keepbuf(fs, ba);
	if((err = gefs_logappend(fs, a, ba, Blksz, LogFree)) != 0)
		return err;
	gefs_freerange(a->free, ba, Blksz);
	a->used -= Blksz;
	return 0;
}

/*
 * Give back a block that nothing points to any more, neither in
 * memory nor on disk.
 */
void
gefs_blkdealloc(Gefs *fs, vlong ba)
{
	Arena *a;

	a = gefs_getarena(fs, ba);
	rw_enter(&a->lk, RW_WRITE);
	if(gefs_blkdealloc_lk(fs, a, ba) != 0){
		printf("gefs: dealloc failed\n");
		atomic_add_int_nv(&fs->rdonly, 1);
	}
	rw_exit(&a->lk);
}

/*
 * Is the free space down to num/den of the reserve? Reads the
 * counters without the arena locks: this is an early warning, the
 * allocator has the final say.
 */
int
gefs_lowspace(Gefs *fs, vlong need, int num, int den)
{
	vlong avail, resv;
	Arena *a;
	int i;

	avail = -need;
	resv = 0;
	for(i = 0; i < fs->narena; i++){
		a = &fs->arenas[i];
		avail += a->size - a->used;
		resv += a->reserve;
	}
	return avail <= resv / den * num;
}

vlong
gefs_blkalloc(Gefs *fs, int ty, uint hint, int seq)
{
	Arena *a;
	vlong b;
	int tries;

	tries = 0;
Again:
	a = gefs_pickarena(fs, ty, hint, tries);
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
	b = gefs_blkalloc_lk(fs, a, seq, (ty == Tdat) ? Rdat : Rmeta);
	if(b == -1){
		rw_exit(&a->lk);
		goto Again;
	}
	if(gefs_logappend(fs, a, b, Blksz, LogAlloc) != 0){
		gefs_freerange(a->free, b, Blksz);
		a->used -= Blksz;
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
	gefs_setsum(b->b, 0);
	b->b->b_dirtyoff = 0;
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
gefs_newdblk(Gefs *fs, Tree *t, vlong hint, int seq)
{
	vlong bp;
	Blk *b;

	if((bp = gefs_blkalloc(fs, Tdat, hint, seq)) == -1)
		return NULL;
	b = gefs_allocblk();
	b->ref = 1;
	b->b = getblk(fs->dev, bp/DEV_BSIZE, Blksz, 0, INFSLP);
	gefs_initblk(b, bp, t->memgen, Tdat);
	gefs_pin(fs, b);
	return b;
}

/* Is it in the buffer cache, and free to take? */
int
gefs_inmem(Gefs *fs, vlong addr)
{
	struct buf *buf;

	buf = incore(fs->dev, addr/DEV_BSIZE);
	return buf != NULL && !ISSET(buf->b_flags, B_BUSY);
}

/*
 * May gefs_moveblk() take the buffer of b? Not if somebody else looks at it,
 * and not if it was not written yet. Even if no snapshot has the old block, a
 * leaf may still point to it when the next sync comes, with the change that
 * replaces it on its way there; and all that the tree on the disk points to
 * should be good.
 */
static int
canmove(Blk *b)
{
	return atomic_load_int(&b->ref) == 1 && b->type == Tdat &&
	    gefs_checkflag(b, Bpin, Bdirty|Bstatic|Blimbo|Bfreed) &&
	    !ISSET(b->b->b_flags, B_DELWRI);
}

/*
 * Replace a block of file data, which the caller is about to change: the
 * same as gefs_newdblk() and a copy, but b itself becomes the new block, and
 * keeps its buffer and what is in it. The old block has no buffer after that;
 * who still wants it reads it from the disk. A second buffer would cost more
 * than all the rest, because the kernel has fewer places to map buffers than
 * it has buffers: each one that comes in throws another out, and that
 * interrupts all CPUs.
 *
 * The caller holds the lock of the file for writing, and has to keep the new
 * block in place of the old one, even if the change fails.
 * Returns 0 if that can't be done; b is as it was then.
 */
int
gefs_moveblk(Gefs *fs, Tree *t, Blk *b, vlong hint, int seq)
{
	struct buf *buf;
	uint32_t h;
	Blk **pp;
	vlong bp;
	int s;

	if(!canmove(b))
		return 0;
	if((bp = gefs_blkalloc(fs, Tdat, hint, seq)) == -1)
		return 0;
	/* gefs_keepbuf() may have left one there */
	while(incore(fs->dev, bp/DEV_BSIZE) != NULL)
		gefs_invalbuf(fs, bp, 0);

	/* with this lock, nobody can find it and begin to use it */
	rw_enter(&fs->bpinlk, RW_WRITE);
	if(!canmove(b)){
		rw_exit(&fs->bpinlk);
		gefs_blkdealloc(fs, bp);
		return 0;
	}
	h = gefs_ihash(b->bp.addr) % nelem(fs->bpin);
	for(pp = &fs->bpin[h]; *pp != b; pp = &(*pp)->cnext)
		;
	*pp = b->cnext;
	gefs_setflag(b, 0, Bpin|Bfinal);

	buf = b->b;
	s = splbio();
	RBT_REMOVE(buf_rb_bufs, &fs->dev->v_bufs_tree, buf);
	buf->b_lblkno = buf->b_blkno = bp/DEV_BSIZE;
	if(RBT_INSERT(buf_rb_bufs, &fs->dev->v_bufs_tree, buf) != NULL)
		panic("gefs: two buffers for %llx", bp);
	/* who waits for the old block has to look again */
	if(ISSET(buf->b_flags, B_WANTED)){
		CLR(buf->b_flags, B_WANTED);
		wakeup(buf);
	}
	splx(s);
	gefs_initblk(b, bp, t->memgen, Tdat);
	rw_exit(&fs->bpinlk);
	gefs_pin(fs, b);
	return 1;
}

Blk*
gefs_newblk(Gefs *fs, Tree *t, int ty)
{
	vlong bp;
	Blk *b;

	if((bp = gefs_blkalloc(fs, ty, 0, 0)) == -1)
		return NULL;
	b = gefs_allocblk();
	b->ref = 1;
	b->b = getblk(fs->dev, bp/DEV_BSIZE, Blksz, 0, INFSLP);
	gefs_initblk(b, bp, t->memgen, ty);
	gefs_pin(fs, b);
	return b;
}

Blk*
gefs_dupblk(Gefs *fs, Tree *t, Blk *b)
{
	Blk *r;

	if((r = gefs_newblk(fs, t, b->type)) == nil)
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
	gefs_pin(fs, r);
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
	if(b->type == Tdat || b->type == Tpivot || b->type == Tleaf)
		gefs_setsum(b->b, b->bp.hash);
	gefs_setflag(b, Bdirty|Bfinal, 0);
}

/*
 * Like bread(), but don't insist on getting the buffer: whoever has
 * it may have pinned it meanwhile, and then it is to be shared. It
 * may even be in limbo, where it stays until all readers are gone,
 * including the one that is waiting here.
 * Returns the pinned block, or NULL with either *err or *bufp set.
 *
 * If it has to wait for the disk, ra says what to read ahead meanwhile.
 */
static Blk*
gefs_bread(Gefs *fs, vlong addr, struct buf **bufp, Rahead *ra, int *err)
{
	struct buf *buf, key;
	Blk *b;
	int s;

	*err = 0;
	*bufp = NULL;
	while(1){
		/* a pinned block has its buffer, so look for that first */
		s = splbio();
		key.b_lblkno = addr/DEV_BSIZE;
		buf = RBT_FIND(buf_rb_bufs, &fs->dev->v_bufs_tree, &key);
		if(buf != NULL && !ISSET(buf->b_flags, B_BUSY|B_INVAL)){
			bcstats.cachehits++;
			SET(buf->b_flags, B_CACHE);
			bufcache_take(buf);
			buf_acquire(buf);
			splx(s);
			break;
		}
		splx(s);
		if((b = gefs_cget(fs, addr)) != NULL)
			return b;
		s = splbio();
		buf = incore(fs->dev, addr/DEV_BSIZE);
		if(buf != NULL && ISSET(buf->b_flags, B_BUSY)){
			SET(buf->b_flags, B_WANTED);
			tsleep_nsec(buf, PRIBIO+1, "gefsbuf", MSEC_TO_NSEC(20));
			splx(s);
			continue;
		}
		splx(s);
		buf = getblk(fs->dev, addr/DEV_BSIZE, Blksz, 0, MSEC_TO_NSEC(20));
		if(buf != NULL)
			break;
	}
	if(!ISSET(buf->b_flags, B_DONE|B_DELWRI)){
		Pnote(PFdisk);
		gefs_setsum(buf, 0);
		SET(buf->b_flags, B_READ);
		bcstats.pendingreads++;
		bcstats.numreads++;
		VOP_STRATEGY(fs->dev, buf);
		curproc->p_ru.ru_inblock++;
		if(ra != NULL)
			gefs_ramiss(fs, ra);
		if((*err = biowait(buf)) != 0){
			brelse(buf);
			return NULL;
		}
	}
	*bufp = buf;
	return NULL;
}

/*
 * Start to read a block that will be wanted soon, if it isn't in memory, and
 * don't wait for it. The buffer stays busy until the read is done, so it
 * doesn't matter if the block is freed before that: whoever gets it next
 * waits for the buffer. If the read fails, the buffer goes away, and the one
 * who really wants the block tries again. gefs_readblk() checks the checksum,
 * as for any block that it sees for the first time.
 * Returns 1 if it started a read.
 */
int
gefs_prefetch(Gefs *fs, vlong addr)
{
	struct buf *buf;

	if(incore(fs->dev, addr/DEV_BSIZE) != NULL)
		return 0;
	buf = getblk(fs->dev, addr/DEV_BSIZE, Blksz, 0, MSEC_TO_NSEC(20));
	if(buf == NULL)
		return 0;
	if(ISSET(buf->b_flags, B_DONE|B_DELWRI)){
		brelse(buf);
		return 0;
	}
	gefs_setsum(buf, 0);
	SET(buf->b_flags, B_READ|B_ASYNC);
	bcstats.pendingreads++;
	bcstats.numreads++;
	VOP_STRATEGY(fs->dev, buf);
	curproc->p_ru.ru_inblock++;
	return 1;
}

Blk*
gefs_getblk(Gefs *fs, Bptr bp, int flg, int *err)
{
	return gefs_getblkra(fs, bp, flg, NULL, err);
}

Blk*
gefs_getblkra(Gefs *fs, Bptr bp, int flg, Rahead *ra, int *err)
{
	struct buf *buf;
	Blk *b;
	Pstart(t0);

	/*
	 * this sucks a bit; we keep the pinned, until we drop it;
	 * we're exclusive, but we don't need to be.
	 */
	if((b = gefs_bread(fs, bp.addr, &buf, ra, err)) != NULL){
		Pnote(PFshared);
		Pend(PFgetblk, t0);
		return b;
	}
	Pend(PFbuf, t0);
	if(*err != 0)
		return nil;
	b = gefs_allocblk();
	b->ref = 1;
	b->b = buf;
	if((*err = gefs_readblk(fs, b, buf, bp, flg)) != 0){
		brelse(buf);
		gefs_relblk(b);
		return nil;
	}
	b->bp.hash = bp.hash;
	b->bp.gen = bp.gen;
	b->alloced = getcallerpc(&bp);
	gefs_pin(fs, b);
	Pend(PFgetblk, t0);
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
gefs_dropblk(Gefs *fs, Blk *b)
{
	if(b == nil)
		return;
	if(atomic_add_int_nv(&b->ref, -1) != 0)
		return;
	/* preallocated log buffers are never freed */
	if(gefs_checkflag(b, Bstatic, 0))
		return;
	Pstart(t0);
	gefs_unpin(fs, b);
	if(gefs_checkflag(b, Bdirty, 0))
		bdwrite(b->b);
	else
		brelse(b->b);
	gefs_relblk(b);
	Pend(PFdropblk, t0);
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
gefs_limbo(Gefs *fs, int op, Limbo *l)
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
gefs_freeblk(Gefs *fs, Tree *t, Blk *b)
{
	if(t == &fs->snap || (t != nil && b->bp.gen < t->memgen)){
		tracex("killb", b->bp, getcallerpc(&t), -1);
		gefs_killblk(fs, t, b->bp);
		return;
	}
	tracex("freeb", b->bp, getcallerpc(&t), -1);
	gefs_setflag(b, Blimbo, 0);
	gefs_holdblk(b);
	bassert(b, atomic_load_int(&b->ref) > 1);
	gefs_limbo(fs, DFblk, (Limbo*)b);
}

void
gefs_freebp(Gefs *fs, Tree *t, Bptr bp)
{
	Bfree *f;

	if(t == &fs->snap || (t != nil && bp.gen < t->memgen)){
		gefs_nkillb++;					/* debug */
		tracex("killb", bp, getcallerpc(&t), -1);
		gefs_killblk(fs, t, bp);
		return;
	}
	gefs_nfreeb++;						/* debug */
	tracex("freeb", bp, getcallerpc(&t), -1);
	f = malloc(sizeof(Bfree), M_TEMP, M_WAITOK|M_ZERO);
	f->bp = bp;
	gefs_limbo(fs, DFbp, (Limbo*)f);
}

void
gefs_epochstart(Gefs *fs)
{
	atomic_add_int_nv(&fs->epoch, Ectr);
	membar_enter_after_atomic();	/* the add is a full barrier */
}

void
gefs_epochend(Gefs *fs)
{
	ulong e;

	assert((atomic_load_int(&fs->epoch) & ~Emask) != 0);
	membar_exit();
	e = atomic_add_int_nv(&fs->epoch, -Ectr);
	/* wakeup() takes the scheduler's lock: only if somebody sleeps */
	if((e & ~0x3) == 0 && atomic_load_int(&fs->epochwant) != 0)
		wakeup(&fs->epoch);
}

/*
 * Sleep on &fs->epoch: gefs_epochend() wakes us only if we say so.
 * Who sleeps here wakes up anyway after nsec, so a wakeup that comes
 * before the tsleep is lost only for that long.
 */
void
gefs_epochsleep(Gefs *fs, int pri, const char *wmesg, uint64_t nsec)
{
	atomic_inc_int(&fs->epochwant);
	tsleep_nsec(&fs->epoch, pri, wmesg, nsec);
	atomic_dec_int(&fs->epochwant);
}

/*
 * Free what was replaced, as far as no reader can still be looking at it.
 * Until then a block of the tree keeps its buffer, and the kernel can only map
 * so many: if too much piles up, wait for the readers, or they will find no
 * buffer to finish with. That goes for everybody who makes more of it, also
 * while somebody else is in here. Returns 0 if nothing was done.
 *
 * The caller holds no lock that a reader may need, or says not to wait.
 */
static int
epochclean(Gefs *fs, int wait)
{
	ulong c, e, ge;
	int delay;
	vlong ba;
	Limbo *p, *n;
	Blk *b;
	Bfree *f;

	while(rw_enter(&fs->epochlk, RW_WRITE|RW_NOSLEEP) != 0){
		if(!wait || atomic_load_int(&fs->nlimbo) < Nlimbo)
			return 0;
		gefs_epochsleep(fs, PWAIT, "gefslimbo", MSEC_TO_NSEC(1));
	}
	delay = 0;
Again:
	c = atomic_load_int(&fs->nlimbo);
	e = atomic_load_int(&fs->epoch);
	ge = e & Emask;
	if((e & ~Emask) != 0){
		if(!wait || c < Nlimbo/2){
			rw_exit(&fs->epochlk);
			return 0;
		}
		if(delay++ == 300)
			printf("gefs: stalled epoch %lx\n", e);
		gefs_epochsleep(fs, PWAIT, "gefsepoch", MSEC_TO_NSEC(delay));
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
	fs->waitok = 1;
	rw_exit(&fs->epochlk);

	for(; p != nil; p = n){
		n = p->next;
		switch(p->op){
		case DFclose:
			gefs_closesnap(fs, (Tree*)p);
			break;
		case DFtree:
			free(p, M_TEMP, sizeof(Tree));
			break;
		case DFmnt:
			free(p, M_TEMP, sizeof(Mount));
			break;
		case DFbp:
			f = (Bfree*)p;
			gefs_blkdealloc(fs, f->bp.addr);
			atomic_add_int_nv(&fs->nfreed, 1);
			free(f, M_TEMP, sizeof(Bfree));
			break;
		case DFblk:
			b = (Blk*)p;
			ba = b->bp.addr;
			gefs_setflag(b, Bfreed, Bdirty|Blimbo);
			gefs_dropblk(fs, b);
			gefs_blkdealloc(fs, ba);
			atomic_add_int_nv(&fs->nfreed, 1);
			break;
		default:
			panic("limbo list");
		}
		atomic_add_int_nv(&fs->nlimbo, -1);
	}
	return 1;
}

int
gefs_epochclean(Gefs *fs)
{
	/* a reader may be waiting for the memory that this one makes free */
	return epochclean(fs, curproc != uvm.pagedaemon_proc);
}

/*
 * For a sync that is about to store which blocks are free: free what still
 * waits for that. What is missed stays in use on the disk until the next
 * sync, and for good if the power fails before that. The caller holds mutlk,
 * so nothing is added; but a reader may need mutlk to go on, when it reads
 * into memory mapped from a file, so don't wait for long.
 */
void
gefs_epochdrain(Gefs *fs)
{
	int i, n;

	for(i = 0; i < 4; i++){
		/* to free a snapshot takes more than one round */
		for(n = 0; n < 8 && atomic_load_int(&fs->nlimbo) != 0; n++)
			if((atomic_load_int(&fs->epoch) & ~Emask) != 0 ||
			    !epochclean(fs, 0))
				break;
		if(atomic_load_int(&fs->nlimbo) == 0)
			break;
		/* a reader; this takes a clock tick or two, if none wakes us */
		gefs_epochsleep(fs, PRIBIO, "gefsfree", MSEC_TO_NSEC(1));
	}
}

void
gefs_enqueue(Gefs *fs, Blk *b)
{
	assert(gefs_checkflag(b, Bdirty, Bqueued|Bstatic));
	assert(b->bp.addr >= 0);
	assert(b->ref == 1);
	Pstart(t0);
	gefs_finalize(b);
	Pend(PFfinal, t0);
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
