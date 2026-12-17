#include <sys/param.h>
#include <sys/systm.h>
#include <sys/atomic.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/malloc.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

int gefs_nleak;

int
gefs_dlflush(Gefs *fs, Dlist *dl)
{
	char kvbuf[512];
	Msg m;

	if(!dl->dirty)
		return 0;
	traceb("dlflush", dl->ins->bp);
	if(dl->tl.addr == dl->hd.addr)
		dl->tl = dl->hd;
// we rely on buffer cache, since we can't hold ins
//	gefs_enqueue(dl->ins);
//	gefs_dropblk(dl->ins);
	dl->dirty = 0;
	/* special case: the snap dlist has gen -1, skip it */
	if(dl->gen != -1){
		m.op = Oinsert;
		dlist2kv(dl, &m.p, kvbuf, sizeof(kvbuf));
		return gefs_btupsert(fs, &fs->snap, &m, 1);
	}
	return 0;
}

void
gefs_dlcachedel(Gefs *fs, Dlist *dl, int hdel)
{
	uint h;
	Dlist *d, **p;

	h = gefs_ihash(dl->gen) ^ gefs_ihash(dl->bgen);
	if(hdel){
		p = &fs->dlcache[h % fs->dlcmax];
		for(d = *p; d != NULL; d = d->chain){
			if(d->gen == dl->gen && d->bgen == dl->bgen)
				break;
			p = &d->chain;
		}
		if(d != NULL)
			*p  = d->chain;
	}
	if(dl == fs->dlhead)
		fs->dlhead = dl->cnext;
	if(dl == fs->dltail)
		fs->dltail = dl->cprev;
	if(dl->cnext != NULL)
		dl->cnext->cprev = dl->cprev;
	if(dl->cprev != NULL)
		dl->cprev->cnext = dl->cnext;
	dl->cnext = NULL;
	dl->cprev = NULL;
}

Dlist*
gefs_dlcacheget(Gefs *fs, vlong gen, vlong bgen)
{
	Dlist *dl;
	uint h;

	h = gefs_ihash(gen) ^ gefs_ihash(bgen);
	for(dl = fs->dlcache[h % fs->dlcmax]; dl != NULL; dl = dl->chain)
		if(dl->gen == gen && dl->bgen == bgen)
			break;
	if(dl != NULL)
		gefs_dlcachedel(fs, dl, 0);
	return dl;
}


Dlist*
gefs_getdl(Gefs *fs, vlong gen, vlong bgen)
{
	char kbuf[Dlksz], kvbuf[Dlkvpsz];
	Dlist *dl, **p;
	uint h;
	Msg m;
	Kvp kv;
	Key k;

	if((dl = gefs_dlcacheget(fs, gen, bgen)) != NULL)
		return dl;
	dl = emalloc(sizeof(Dlist), 1);
	fs->dlcount++;
	kbuf[0] = Kdlist;
	PACK64(kbuf+1, gen);
	PACK64(kbuf+9, bgen);
	k.k = kbuf;
	k.nk = sizeof(kbuf);

	/* load up existing dlist */
	if(gefs_btlookup(fs, &fs->snap, &k, &kv, kvbuf, sizeof(kvbuf)) == 0){
		kv2dlist(&kv, dl);
		goto Found;
	}

	/* create a new one if it didn't exist */
	dl->gen = gen;
	dl->bgen = bgen;
	dl->hd = Zb;
	dl->tl = Zb;
	dl->dirty = 0;
//	dl->ins = NULL;

	m.op = Oinsert;
	dlist2kv(dl, &m.p, kvbuf, sizeof(kvbuf));
	gefs_btupsert(fs, &fs->snap, &m, 1);
Found:
	h = gefs_ihash(gen) ^ gefs_ihash(bgen);
	p = &fs->dlcache[h % fs->dlcmax];
	dl->chain = *p;
	*p = dl;
	return dl;
}

int
gefs_putdl(Gefs *fs, Dlist *dl)
{
	Dlist *dt;
	int err;

	/*
	 * gen==-1 indicates snapdl: cant' compare address
	 * because the dlist struct may live on the stack.
	 */
	if(dl->gen == -1)
		return 0;
	gefs_dlcachedel(fs, dl, 0);
	while(fs->dlcount >= fs->dlcmax && (dt = fs->dltail) != NULL){
		fs->dlcount--;
		gefs_dlcachedel(fs, dt, 1);
		if ((err = gefs_dlflush(fs, dt)) != 0) {
			/* never write a tree that lacks this list */
			printf("gefs: deadlist: error %d\n", err);
			atomic_add_int_nv(&fs->rdonly, 1);
		}
		free(dt, M_TEMP, sizeof(Dlist));
	}

	dl->cprev = NULL;
	dl->cnext = fs->dlhead;
	if(fs->dltail == NULL)
		fs->dltail = dl;
	if(fs->dlhead != NULL)
		fs->dlhead->cprev = dl;
	fs->dlhead = dl;
	return 0;
}

/*
 * Use the blocks of a deadlist: those that are listed in it are freed
 * with dofree, and the list itself will be, after the next sync.
 */
static void
gefs_usedl(Gefs *fs, Dlist *dl, int dofree)
{
	Bptr bp, next;
	Blk *b;
	char *p;
	int done, err;

	bp = dl->hd;
	done = 0;
	while(bp.addr != -1 && !done){
		if((b = gefs_getblk(fs, bp, 0, &err)) == NULL){
			/* that space is lost, but nothing is damaged */
			printf("gefs: deadlist @%llx: error %d\n", bp.addr, err);
			return;
		}
		if(dofree){
			for(p = b->data; p != b->data+b->logsz; p += 8)
				gefs_blkdealloc(fs, UNPACK64(p));
		}
		done = (bp.addr == dl->tl.addr);
		next = b->logp;
		gefs_dropblk(fs, b);
		if(dofree)
			rw_enter(&fs->mutlk, RW_WRITE);
		gefs_killblk(fs, &fs->snap, bp);
		if(dofree)
			rw_exit(&fs->mutlk);
		bp = next;
	}
}

/*
 * Free what the last sync left to be freed, if no reader can be
 * looking at it. The caller holds synclk: the next superblock must
 * find all of it in the log, or none.
 */
void
gefs_freewait(Gefs *fs)
{
	Dlist dl;

	if(!fs->waitok || fs->waitdl.hd.addr == -1)
		return;
	dl = fs->waitdl;
	fs->waitdl.hd = Zb;
	fs->waitdl.tl = Zb;
	gefs_usedl(fs, &dl, 1);
}

void
gefs_splicedl(Gefs *fs, Dlist *d, Dlist *m)
{
	Blk *b;
	int err;

	/*
	 * If the dest dlist didn't exist,
	 * just move the merge dlist over
	 * and be done with it, otherwise
	 * chain onto the existing dlist
	 * tail.
	 */
	assert(d != m);
	if(m->hd.addr == -1)
		return;
	if(d->hd.addr == -1){
		assert(!d->dirty);
		d->hd = m->hd;
		d->tl = m->tl;
	}else{
//		if(m->dirty){
//			gefs_enqueue(m->ins);
//			dropblk(m->ins);
//			m->ins = nil;
//		}
		if ((b = gefs_getblk(fs, d->tl, 0, &err)) == NULL)
			panic("splice dlist");
		b->logp = m->hd;
		gefs_finalize(b);	/* stores logp, and makes it dirty */
		d->tl = m->tl;
		assert(d->hd.addr != m->hd.addr);
		/* dlflush writes the tail, so we shouldn't */
//		if(b->bp.addr != dl->hd.addr){
//			gefs_finalize(b);
//			gefs_syncblk(b);
//		}
		gefs_dropblk(fs, b);
	}
}

int
gefs_mergedl(Gefs *fs, vlong merge, vlong gen, vlong bgen)
{
	Dlist *d, *m;
	Msg msg[2];
	char *buf;
	int err;

	buf = malloc(2*Kvmax, M_TEMP, M_WAITOK|M_ZERO);
	d = gefs_getdl(fs, merge, bgen);
	m = gefs_getdl(fs, gen, bgen);
	gefs_splicedl(fs, d, m);
	msg[0].op = Odelete;
	dlist2kv(m, &msg[0].p, buf, Kvmax);
	msg[1].op = Oinsert;
	dlist2kv(d, &msg[1].p, buf+Kvmax, Kvmax);
	err = gefs_btupsert(fs, &fs->snap, msg, 2);
	free(buf, M_TEMP, 2*Kvmax);
	if (gefs_putdl(fs, m) != 0)
		panic("putdl");
	if (gefs_putdl(fs, d) != 0)
		panic("putdl");
	return err;
}

/*
 * Reclaims a deadlist after the next superblock
 * commit.
 */
int
gefs_dropdl(Gefs *fs, vlong gen, vlong bgen, vlong succ)
{
	char *buf;
	int err;
	Dlist *d;
	Msg m;

	buf = malloc(Kvmax, M_TEMP, M_WAITOK|M_ZERO);
	d = gefs_getdl(fs, gen, bgen);
	m.op = Odelete;
	dlist2kv(d, &m.p, buf, Kvmax);
	err = gefs_btupsert(fs, &fs->snap, &m, 1);
	free(buf, M_TEMP, Kvmax);
	assert(!d->dirty);
	gefs_dlcachedel(fs, d, 1);
	fs->dlcount--;
	/*
	 * if we have no successor, it's the
	 * job of sweeptree to free the block
	 * contents, we just need to free the
	 * deadlist blocks; these blocks are
	 * not part of the tree, and observing
	 * them is protected by mutlk.
	 */
	if(succ == -1)
		gefs_usedl(fs, d, 0);
	else
		gefs_splicedl(fs, &fs->snapdl, d);
	free(d, M_TEMP, sizeof(Dlist));
	return err;
}


int
gefs_reclaimblocks(Gefs *fs, vlong gen, vlong succ, vlong prev)
{
	char pfx[9];
	Dlist dl;
	Scan s;
	int err;

	err = 0;
	pfx[0] = Kdlist;
	PACK64(pfx+1, gen);
	gefs_btnewscan(&s, pfx, sizeof(pfx));
	gefs_btenter(fs, &fs->snap, &s);
	while(1){
		if(!gefs_btnext(fs, &s, &s.kv, &err))
			break;
		kv2dlist(&s.kv, &dl);
		if(succ != -1 && dl.bgen <= prev) {
			if((err = gefs_mergedl(fs, succ, dl.gen, dl.bgen)) != 0)
				goto error;
		} else {
			if ((err = gefs_dropdl(fs, dl.gen, dl.bgen, succ)) != 0)
				goto error;
		}
	}
error:
	gefs_btexit(fs, &s);
	if(err == 0 && succ != -1){
		pfx[0] = Kdlist;
		PACK64(pfx+1, succ);
		gefs_btnewscan(&s, pfx, sizeof(pfx));
		gefs_btenter(fs, &fs->snap, &s);
		while(1){
			if(!gefs_btnext(fs, &s, &s.kv, &err)) {
				gefs_btexit(fs, &s);
				break;
			}
			kv2dlist(&s.kv, &dl);
			if(dl.bgen <= prev)
				continue;
			if((err = gefs_dropdl(fs, dl.gen, dl.bgen, succ)) != 0){
				gefs_btexit(fs, &s);
				return err;
			}
		}
		gefs_btexit(fs, &s);
	}
	return err;
}

/*
 * Removes a label from a snapshot, allowing
 * it to be reclaimed if it is not a direct
 * predecessor of more than one other snapshot.
 *
 * If it has one successor and no label, then
 * it will be merged with that successor.
 *
 * Must be called with mntlock held for r
 */
int
gefs_delsnap(Gefs *fs, Tree *t, vlong succ, char *name, int *dosweep)
{
	char *p, *e, *buf;
	int nm, del, err;
	Mount *mnt;
	Tree *r;
	Msg m[4];

	*dosweep = 0;
	nm = 0;
	del = 0;
	buf = malloc(4*Kvmax, M_TEMP, M_WAITOK|M_ZERO);
	p = buf;
	e = buf + 4*Kvmax;
	if(name != NULL){
		if(strcmp(name, "dump") == 0
		|| strcmp(name, "empty") == 0
		|| strcmp(name, "adm") == 0)
			return EPERM;

		m[nm].op = Odelete;
		m[nm].p.k.k = p;
		p = packlbl(p, e - p, name);
		m[nm].p.k.nk = p - m[nm].p.k.k;
		m[nm].p.v.v = NULL;
		m[nm].p.v.nv = 0;
		t->nlbl--;
		nm++;
	}
 
	if(t->nlbl == 0 && t->nref == 0){
		del = 1;
		if(t->pred != -1){
			m[nm].op = Orelink;
			p = retag2kv(t->pred, succ, 0, 0, &m[nm].p, p, e - p);
			nm++;
		}
		if(t->succ != -1){
			m[nm].op = Oreprev;
			p = retag2kv(t->succ, t->pred, 0, 0, &m[nm].p, p, e - p);
			nm++;
		}
		if(t->pred == -1 && succ == -1){
			m[nm].op = Oincref;
			p = retag2kv(t->base, -1, 0, -1, &m[nm].p, p, e - p);
			nm++;
		}
		m[nm].op = Odelete;
		m[nm].p.k.k = p;
		p = packsnap(p, e - p, t->gen);
		m[nm].p.k.nk = p - m[nm].p.k.k;
		m[nm].p.v.v = NULL;
		m[nm].p.v.nv = 0;
		nm++;
	}else{
		assert(name != NULL);
		m[nm].op = Orelink;
		p = retag2kv(t->gen, t->succ, -1, 0, &m[nm].p, p, e - p);
		nm++;
	}
	assert(nm <= nelem(m));
	if((err = gefs_dlsync(fs)) == 0)
		err = gefs_btupsert(fs, &fs->snap, m, nm);
	free(buf, M_TEMP, 4*Kvmax);
	if(err != 0)
		return err;
	if(del){
		if ((err = gefs_reclaimblocks(fs, t->gen, succ, t->pred)) != 0)
			return err;
		for(mnt = agetp(&fs->mounts); mnt != NULL; mnt = mnt->next){
			r = agetp(&mnt->root);
			if(r->gen == t->succ)
				r->pred = t->pred;
			if(r->gen == t->pred)
				r->succ = succ;
		}
	}
	*dosweep = del && succ == -1;
	return 0;
}

/*
 * Attaches a label to a tree, incrementing
 * its reference count. This labelled snapshot
 * will show up in the dump.
 */
int
gefs_tagsnap(Gefs *fs, Tree *t, char *name, int flg)
{
	char *p, buf[3][Keymax]; // FIXME: size
	Tree n, c;
	Msg m[3];
	Kvp kv;
	Key k;
	int i;

	if(strcmp(name, "dump") == 0
	|| strcmp(name, "empty") == 0
	|| strcmp(name, "adm") == 0)
		return EPERM;

	i = 0;
	if(flg & Lmut){
		p = packsnap(buf[0], sizeof(buf[0]), t->gen);
		k.k = buf[0];
		k.nk = p - buf[0];
		if(gefs_btlookup(fs, &fs->snap, &k, &kv, buf[0], sizeof(buf[0])) != 0)
			panic("snap missing kvp");
		unpacktree(&c, kv.v.v, kv.v.nv);

		atomic_swap_uint(&n.memref, 1);
		n.dirty = 0;
		n.nlbl = 1;
		n.nref = 0;
		n.ht = c.ht;
		n.bp = c.bp;
		n.succ = -1;
		n.pred = -1;
		n.base = t->gen;
		n.gen = fs->nextgen++;
		n.memgen = fs->nextgen++;

		t->nref++;
		m[i].op = Oincref;
		retag2kv(t->gen, -1, 0, 1, &m[i].p, buf[i], sizeof(buf[i]));
		i++;
		m[i].op = Oinsert;
		lbl2kv(name, n.gen, flg, &m[i].p, buf[i], sizeof(buf[i]));
		i++;
		m[i].op = Oinsert;
		tree2kv(&n, &m[i].p, buf[i], sizeof(buf[i]));
		i++;
	}else{
		t->nlbl++;

		m[i].op = Orelink;
		retag2kv(t->gen, t->succ, 1, 0, &m[i].p, buf[i], sizeof(buf[i]));
		i++;

		m[i].op = Oinsert;
		lbl2kv(name, t->gen, flg, &m[i].p, buf[i], sizeof(buf[i]));
		i++;
	}
	return gefs_btupsert(fs, &fs->snap, m, i);
}

/*
 * Updates a snapshot; keeps the generation the same if possible,
 * otherwise moves to a new generation. A snapshot may only stay
 * at the same generation as long as it is at the tip of a snapshot
 * list; once it's observable by a derived snapshot it must be
 * immutable.
 */
Tree*
gefs_updatesnap(Gefs *fs, Tree *o, char *lbl, int flg)
{
	char buf[4][Keymax]; // FIXME: size
	Msg m[4];
	Tree *t;
	int i, err, sweep;

	if(!o->dirty)
		return o;

	tracex("updatesnap", o->bp, o->memgen, getcallerpc(&o));
	t = malloc(sizeof(Tree), M_TEMP, M_WAITOK|M_ZERO);
	atomic_swap_uint(&t->memref, 1);
	t->dirty = 0;

	t->nlbl = 1;
	t->nref = 0;
	t->ht = o->ht;
	t->bp = o->bp;
	t->succ = -1;
	t->base = o->base;
	t->gen = o->memgen;
	t->memgen = fs->nextgen++;

	i = 0;
	o->nlbl--;
	if(o->nlbl == 0 && o->nref == 0){
		t->pred = o->pred;
		if(t->pred != -1){
			m[i].op = Orelink;
			retag2kv(t->pred, t->gen, 0, 0, &m[i].p, buf[i], sizeof(buf[i]));
			i++;
		}
	}else{
		t->pred = o->gen;
		m[i].op = Orelink;
		retag2kv(t->pred, t->gen, -1, 0, &m[i].p, buf[i], sizeof(buf[i]));
		i++;
	}

	m[i].op = Oinsert;
	tree2kv(t, &m[i].p, buf[i], sizeof(buf[i]));
	i++;
	m[i].op = Oinsert;
	lbl2kv(lbl, t->gen, flg, &m[i].p, buf[i], sizeof(buf[i]));
	i++;
	if((err = gefs_btupsert(fs, &fs->snap, m, i)) != 0){
		printf("gefs: snapshot: error %d\n", err);
		atomic_add_int_nv(&fs->rdonly, 1);
	}

	/* only update the dirty status after we sync */
	o->dirty = 0;

	/* this was the last ref to the snap */
	if (o->nlbl == 0 && o->nref == 0) {
		if((err = gefs_delsnap(fs, o, t->gen, NULL, &sweep)) != 0){
			printf("gefs: delete snapshot: error %d\n", err);
			atomic_add_int_nv(&fs->rdonly, 1);
		}
		assert(sweep == 0);
	}
	gefs_limbo(fs, DFclose, &o->limbo);
	return t;
}


Tree*
gefs_opentree(Gefs *fs, vlong gen)
{
	char *p, buf[Kvmax]; // FIXME: size
	Mount *mnt;
	Tree *t;
	Kvp kv;
	Key k;

	for(mnt = agetp(&fs->mounts); mnt != NULL; mnt = mnt->next){
		t = agetp(&mnt->root);
		if(t->gen == gen){
			atomic_add_int_nv(&t->memref, 1);
			return t;
		}
	}

	t = malloc(sizeof(Tree), M_TEMP, M_WAITOK|M_ZERO);
	p = packsnap(buf, sizeof(buf), gen);
	k.k = buf;
	k.nk = p - buf;
	if(gefs_btlookup(fs, &fs->snap, &k, &kv, buf, sizeof(buf)) != 0) {
		free(t, M_TEMP, sizeof(Tree));
		return NULL;
	}
	unpacktree(t, kv.v.v, kv.v.nv);
	atomic_swap_uint(&t->memref, 1);
	t->memgen = fs->nextgen++;
	return t;
}

/*
 * open snapshot by label, returning a tree.
 */
Tree*
gefs_opensnap(Gefs *fs, char *label, int *flg)
{
	char *p, buf[Kvmax]; // FIXME: size
	vlong gen;
	Kvp kv;
	Key k;

	/* Klabel{"name"} => Ksnap{id} */
	if((p = packlbl(buf, sizeof(buf), label)) == NULL)
		return NULL;
	k.k = buf;
	k.nk = p - buf;
	if(gefs_btlookup(fs, &fs->snap, &k, &kv, buf, sizeof(buf)) != 0)
		return NULL;
	assert(kv.v.nv == 1+8+4);
	gen = UNPACK64(kv.v.v + 1);
	if(flg != NULL)
		*flg = UNPACK32(kv.v.v + 1+8);

	return gefs_opentree(fs, gen);
}

void
gefs_closesnap(Gefs *fs, Tree *t)
{
	if(t == NULL)
		return;
	if(atomic_dec_int_nv(&t->memref) != 0)
		return;
	gefs_limbo(fs, DFtree, &t->limbo);
}

int
gefs_dlsync(Gefs *fs)
{
	Dlist *dl, *n;
	int err;

	tracem("dlsync");
	if ((err = gefs_dlflush(fs, &fs->snapdl)) != 0)
		goto Error;
	for(dl = fs->dlhead; dl != NULL; dl = n){
		n = dl->cnext;
		if ((err = gefs_dlflush(fs, dl)) != 0)
			goto Error;
	}
	return 0;
Error:
	/* what is on disk is still good, as long as we leave it alone */
	printf("gefs: deadlist sync: error %d\n", err);
	atomic_add_int_nv(&fs->rdonly, 1);
	return err;
}

/*
 * Marks a block as killed by the tree
 * t, which means that it will be free
 * for use after t is reclaimed.
 *
 * t must be an active snapshot with
 * no successors.
 */
int
gefs_killblk(Gefs *fs, Tree *t, Bptr bp)
{
	Blk *b;
	Dlist *dl;
	char *p;
	int err;

	/* 
	 * When we have a forked snap, blocks allocated before the fork
	 * are the responsibility of the other chain; in this chain, we
	 * leak it and let the last reference in the other chain clean up
	 */
	if(t == &fs->snap){
		dl = &fs->snapdl;
		if(fs->nstale < Nstale)
			fs->stale[fs->nstale++] = bp.addr;
	}else if(bp.gen > t->base)
		dl = gefs_getdl(fs, t->memgen, bp.gen);
	else{
		gefs_nleak++;					/* debug */
		return 0;
	}
	//else
	//	return 0;
	if(!dl->dirty || Logspc - dl->logsz < Logslop){
		if((b = gefs_newblk(fs, &fs->snap, Tdlist)) == NULL){
			/* the block is lost, but nothing is damaged */
			gefs_putdl(fs, dl);
			return ENOSPC;
		}
		if(dl->tl.addr == -1)
			dl->tl = b->bp;
		b->logp = dl->hd;
		dl->hd = b->bp;
		dl->dirty = 1;
		dl->logsz = 0;	
//		gefs_cacheins(b);
	}else{
		if ((b = gefs_getblk(fs, dl->hd, 0, &err)) == NULL){
			if (gefs_putdl(fs, dl) != 0)
				panic("putdl");
			return err;
		}
	}
	
	p = b->data + dl->logsz;
	dl->logsz += 8;
	b->logsz = dl->logsz;
	gefs_setflag(b, Bdirty, 0);
	PACK64(p, bp.addr);
	/* hack: we want to cache it, so finalize and toss it in the queue */
	gefs_finalize(b);
	gefs_dropblk(fs, b);
	if(gefs_putdl(fs, dl) != 0)
		panic("putdl");
	return 0;
}
