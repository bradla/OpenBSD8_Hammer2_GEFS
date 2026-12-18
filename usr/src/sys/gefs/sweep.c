#include <sys/param.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/kernel.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <sys/specdev.h> /* XXX */	/* defines v_rdev */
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
#include <sys/kthread.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

void
gefs_wrbarrier(Gefs *fs)
{
	tracev("barrier", agetv(&fs->qgen));
	fs->qgen++;
}

/*
 * Release a header or superblock. If it was not written because of
 * an error it must not be written later either: the old one is
 * what fits the rest of the disk.
 */
static void
putheader(Gefs *fs, Blk *b)
{
	if(b == NULL)
		return;
	gefs_setflag(b, 0, Bdirty);
	gefs_unraw(b);
	gefs_dropblk(fs, b);
}

/*
 * The last sync may have left the second superblock and the second headers
 * on their way to the disk: wait for that. They must be there before the
 * first ones are written again. Caller holds synclk.
 */
static void
gefs_tailwait(Gefs *fs)
{
	int i;

	if(fs->tail == NULL)
		return;
	for(i = 0; i < fs->ntail; i++){
		gefs_waitblk(fs->tail[i]);
		putheader(fs, fs->tail[i]);
	}
	free(fs->tail, M_TEMP, (fs->narena + 1) * sizeof(Blk*));
	fs->tail = NULL;
	fs->ntail = 0;
}

static int
copyheader(Gefs *fs, Bptr from, Bptr to)
{
	Blk *b, *c;
	int err;

	if((b = gefs_getblk(fs, from, GBnochk, &err)) == NULL)
		return err;
	if((c = gefs_getblk(fs, to, GBnochk, &err)) == NULL){
		putheader(fs, b);
		return err;
	}
	c->type = b->type;
	memcpy(c->b->b_data, b->b->b_data, Blksz);
	gefs_finalize(c);
	gefs_syncblk(fs, c);
	putheader(fs, b);
	putheader(fs, c);
	return 0;
}

/*
 * If the system went down before all second copies were written, there is
 * only one good one. Make the other, before the good one is written again.
 */
static int
gefs_fixcopies(Gefs *fs)
{
	Arena *a;
	int i, err;

	for(i = 0; i < fs->narena; i++){
		a = &fs->arenas[i];
		if(!a->fixh1)
			continue;
		if((err = copyheader(fs, a->h0, a->h1)) != 0)
			return err;
		a->fixh1 = 0;
	}
	if(fs->fixsb1){
		if((err = copyheader(fs, fs->sb0, fs->sb1)) != 0)
			return err;
		fs->fixsb1 = 0;
	}
	return 0;
}

/*
 * Write out a consistent state of the file system.
 *
 * The order on the disk is what makes this safe: first everything the
 * new superblock refers to, then the superblock, and only after that
 * may blocks that the old one referred to be used again.
 *
 * Within the first part the order doesn't matter. Until there is a new
 * superblock, the old one counts, and has all it needs: the tree is never
 * written in place, the log is read up to the old LogSync only, and the
 * headers have their second copies.
 */
int
gefs_syncfs(Gefs *fs)
{
	Mount *mnt;
	Blk **h0, **h1, *sb0, *sb1;
	Arena *a;
	Tree *r;
	vlong gen;
	uint req;
	int i, err;

	/*
	 * If there is much, get most of it out of the way without stopping
	 * writers. If not, that only makes us wait for blocks that are then
	 * changed and written again.
	 */
	if(fs->nwb > Nwbatch || bcstats.numdirtypages > atop(4*MiB)){
		/* not all at once, and no more rounds than it needs now */
		for(i = fs->nwb / (4*Nwbatch); i > 0; i--){
			rw_enter(&fs->mutlk, RW_WRITE);
			if(fs->nwb > 4*Nwbatch)
				gefs_wbflushall(fs, fs->nwb - 4*Nwbatch);
			rw_exit(&fs->mutlk);
			gefs_epochclean(fs);
		}
		rw_enter(&fs->mutlk, RW_WRITE);
		gefs_wbflushall(fs, 0);
		rw_exit(&fs->mutlk);
		/* what that replaced is free now; it takes three of these */
		for(i = 0; i < 3; i++)
			gefs_epochclean(fs);
		vflushbuf(fs->dev, 0);
	}

	sb0 = sb1 = NULL;
	h0 = emalloc(fs->narena * sizeof(Blk*), 1);
	h1 = emalloc(fs->narena * sizeof(Blk*), 1);
	rw_enter(&fs->synclk, RW_WRITE);
	gefs_tailwait(fs);
	gefs_freewait(fs);
	gefs_wrbarrier(fs);

	/*
	 * pass 0: Update all open snapshots, and pack the blocks
	 * we want to sync, with writers locked out.
	 */
	rw_enter(&fs->mutlk, RW_WRITE);
	if(atomic_load_int(&fs->rdonly)){
		err = EROFS;
		goto Error;
	}
	if((err = gefs_fixcopies(fs)) != 0)
		goto Error;
	/* what those wrote who asked until now will be in it */
	req = fs->syncreq;
	/* from here on, the tree has everything that was written */
	if((err = gefs_wbflushall(fs, 0)) != 0)
		goto Error;
	tracem("packb");
	for(mnt = agetp(&fs->mounts); mnt != NULL; mnt = mnt->next){
		r = agetp(&mnt->root);
		r = gefs_updatesnap(fs, r, mnt->name, mnt->flag);
		atomic_swap_ptr(&mnt->root, r);
	}

	/*
	 * Now that we've updated the snaps, we can sync the
	 * dlist; the snap tree will not change from here.
	 */
	if((err = gefs_dlsync(fs)) != 0)
		goto Error;
	/* updatesnap has no other way to say that it failed */
	if(atomic_load_int(&fs->rdonly)){
		err = EIO;
		goto Error;
	}
	/* readers kept these from being freed: pass them on */
	gefs_splicedl(fs, &fs->snapdl, &fs->waitdl);
	fs->waitdl.hd = Zb;
	fs->waitdl.tl = Zb;

	gefs_epochdrain(fs);
	/* what is freed from now on may be too late for this one */
	atomic_swap_uint(&fs->nfreed, 0);
	gefs_dropstale(fs);

	/*
	 * pass 1: the tree, and the logs and first headers of the arenas
	 * where something happened. If we crash here, the second headers
	 * are consistent with the old superblock, and we can use them.
	 * Nothing has to wait for anything else, so start all of it.
	 */
	vflushbuf(fs->dev, 0);
	gen = agetv(&fs->qgen);
	for(i = 0; i < fs->narena; i++){
		a = &fs->arenas[i];
		rw_enter(&a->lk, RW_WRITE);
		if(!a->logdirty){
			a->needgen = gen;
			rw_exit(&a->lk);
			continue;
		}
		/*
		 * Don't check what is in the headers: if the power failed
		 * between the two, one does not fit.
		 */
		if((h0[i] = gefs_getblk(fs, a->h0, GBnochk, &err)) == NULL ||
		    (h1[i] = gefs_getblk(fs, a->h1, GBnochk, &err)) == NULL ||
		    (err = gefs_logbarrier(fs, a, gen)) != 0){
			rw_exit(&a->lk);
			putheader(fs, h0[i]);
			putheader(fs, h1[i]);
			h0[i] = h1[i] = NULL;
			break;
		}
		a->logdirty = 0;
		a->needgen = -1;
		packarena(h0[i]->data, Blksz, a);
		packarena(h1[i]->data, Blksz, a);
		gefs_finalize(h0[i]);
		gefs_finalize(h1[i]);
		/* we write them, not gefs_flushdev() */
		gefs_setflag(h0[i], 0, Bdirty);
		gefs_setflag(h1[i], 0, Bdirty);
		a->h0 = h0[i]->bp;
		a->h1 = h1[i]->bp;
		fs->arenabp[i] = h0[i]->bp;

		gefs_finalize(a->logtl);
		gefs_startblk(fs, a->logtl);
		gefs_startblk(fs, h0[i]);
	}
	/* a log block stays the same until it is written: keep the lock */
	for(i = 0; i < fs->narena; i++){
		if(h0[i] == NULL)
			continue;
		a = &fs->arenas[i];
		gefs_waitblk(a->logtl);
		rw_exit(&a->lk);
		gefs_waitblk(h0[i]);
	}
	if(err != 0)
		goto Error;
	gefs_flushdev(fs);

	if((sb0 = gefs_getblk(fs, fs->sb0, GBnochk, &err)) == NULL ||
	    (sb1 = gefs_getblk(fs, fs->sb1, GBnochk, &err)) == NULL)
		goto Error;
	packsb(sb0->data, Blksz, fs);
	packsb(sb1->data, Blksz, fs);
	/*
	 * The blocks in snapdl are free once this superblock counts.
	 * It has the list too: that they are free gets into the log
	 * too late for this sync, and if the next one never comes,
	 * the list is loaded at mount, and they are freed then.
	 */
	fs->waitdl = fs->snapdl;
	fs->waitok = 0;
	fs->snapdl.hd = Zb;
	fs->snapdl.tl = Zb;
	fs->snapdl.logsz = 0;
	fs->snapdl.dirty = 0;
	gefs_finalize(sb0);
	gefs_finalize(sb1);
	gefs_setflag(sb0, 0, Bdirty);
	gefs_setflag(sb1, 0, Bdirty);
	fs->snap.dirty = 0;
	rw_exit(&fs->mutlk);

	/*
	 * pass 2: the superblock. From here on, the new state is the
	 * one that counts.
	 */
	gefs_wrbarrier(fs);
	gefs_syncblk(fs, sb0);
	if((int)(req - fs->syncdone) > 0)
		fs->syncdone = req;
	wakeup(&fs->syncdone);

	/*
	 * pass 3: its copy, and the second headers, for the next time
	 * around. Nobody has to wait for that now: gefs_tailwait().
	 */
	gefs_wrbarrier(fs);
	fs->tail = emalloc((fs->narena + 1) * sizeof(Blk*), 1);
	gefs_startblk(fs, sb1);
	fs->tail[fs->ntail++] = sb1;
	sb1 = NULL;
	for(i = 0; i < fs->narena; i++){
		if(h1[i] == NULL)
			continue;
		gefs_startblk(fs, h1[i]);
		fs->tail[fs->ntail++] = h1[i];
		h1[i] = NULL;
	}
	err = 0;
	goto Out;

Error:
	/* stay with the state on disk: it is complete */
	atomic_add_int_nv(&fs->rdonly, 1);
	rw_exit(&fs->mutlk);
	wakeup(&fs->syncdone);
Out:
	for(i = 0; i < fs->narena; i++){
		putheader(fs, h0[i]);
		putheader(fs, h1[i]);
	}
	putheader(fs, sb0);
	putheader(fs, sb1);
	rw_exit(&fs->synclk);
	free(h0, M_TEMP, fs->narena * sizeof(Blk*));
	free(h1, M_TEMP, fs->narena * sizeof(Blk*));
	return err;
}

/*
 * Free what the last sync left to be freed. If that has to wait for
 * readers, the next sync will do, unless the space is needed now.
 * With tail, the disk has nothing left to do for us after that.
 */
static void
gefs_reuse(Gefs *fs, int tail)
{
	int i;

	gefs_epochclean(fs);
	for(i = 0; i < 200 && gefs_lowspace(fs, 0, 2, 1); i++){
		if(fs->waitok)
			break;
		tsleep_nsec(&fs->epoch, PWAIT, "gefsreuse", MSEC_TO_NSEC(1));
		gefs_epochclean(fs);
	}
	rw_enter(&fs->synclk, RW_WRITE);
	if(tail)
		gefs_tailwait(fs);
	gefs_freewait(fs);
	rw_exit(&fs->synclk);
}

/*
 * Sync, if there is anything to write, with what belongs to it:
 * rewrite allocation logs that have grown long, and give back the
 * blocks that became free. Must be called without any lock held.
 */
static int
gefs_dosync1(Gefs *fs, int tail)
{
	Bptr bp, nb, *oldhd;
	int i, err, dirty;
	Mount *mnt;
	Tree *t;
	Arena *a;
	Blk *b;
	uint req;

	if(atomic_load_int(&fs->rdonly))
		return EROFS;
	req = fs->syncreq;
	/*
	 * Blocks that were freed after the last sync are in use on the disk
	 * until there is another one.
	 */
	dirty = fs->snap.dirty || !TAILQ_EMPTY(&fs->wbq) ||
	    atomic_load_int(&fs->nfreed) != 0;
	for(mnt = agetp(&fs->mounts); mnt != NULL; mnt = mnt->next){
		t = agetp(&mnt->root);
		dirty |= t->dirty;
	}
	if(!dirty){
		/* this also waits for a sync that is under way */
		gefs_reuse(fs, tail);
		if(atomic_load_int(&fs->rdonly))
			return EROFS;
		if((int)(req - fs->syncdone) > 0)
			fs->syncdone = req;
		return 0;
	}

	oldhd = malloc(fs->narena*sizeof(Bptr), M_TEMP, M_WAITOK);
	/*
	 * No other sync may store the new logs before the old ones are on
	 * the list of what to free.
	 */
	rw_enter(&fs->synclk, RW_WRITE);
	for(i = 0; i < fs->narena; i++){
		a = &fs->arenas[i];
		oldhd[i] = Zb;
		rw_enter(&a->lk, RW_WRITE);
		/*
		 * arbitrary heuristic -- try compressing
		 * when the log doubles in size, but not
		 * every time when it is tiny.
		 */
		if(a->nlog >= 2*a->lastlogsz + 4){
			bp = a->loghd;
			err = gefs_compresslog(fs, a);
			if(err == 0)
				oldhd[i] = bp;
			else if(err != ENOSPC){
				/* out of space: the long log will do */
				rw_exit(&a->lk);
				printf("gefs: log: error %d\n", err);
				atomic_add_int_nv(&fs->rdonly, 1);
				rw_exit(&fs->synclk);
				goto Out;
			}
		}
		rw_exit(&a->lk);
	}

	/* the next superblock has the new logs, and the old ones to free */
	rw_enter(&fs->mutlk, RW_WRITE);
	for(i = 0; i < fs->narena; i++){
		for(bp = oldhd[i]; bp.addr != -1; bp = nb){
			if((b = gefs_getblk(fs, bp, 0, &err)) == NULL)
				break;
			nb = b->logp;
			gefs_dropblk(fs, b);
			gefs_killblk(fs, &fs->snap, bp);
		}
	}
	rw_exit(&fs->mutlk);
	rw_exit(&fs->synclk);

	if((err = gefs_syncfs(fs)) != 0){
		printf("gefs: sync: error %d\n", err);
		goto Out;
	}
	gefs_reuse(fs, tail);
Out:
	free(oldhd, M_TEMP, fs->narena*sizeof(Bptr));
	return err;
}

int
gefs_dosync(Gefs *fs)
{
	return gefs_dosync1(fs, 1);
}

/*
 * For fsync: return when everything that was written before the call is safe.
 * One of those who wait at the same time does the work for all of them.
 */
int
gefs_commit(Gefs *fs)
{
	uint req;
	int err;

	KERNEL_ASSERT_LOCKED();
	req = ++fs->syncreq;
	while((int)(fs->syncdone - req) < 0){
		if(atomic_load_int(&fs->rdonly))
			return EROFS;
		if(fs->syncbusy){
			tsleep_nsec(&fs->syncdone, PRIBIO, "gefsfsync", INFSLP);
			continue;
		}
		fs->syncbusy = 1;
		err = gefs_dosync1(fs, 0);
		fs->syncbusy = 0;
		wakeup(&fs->syncdone);
		if(err != 0)
			return err;
	}
	return 0;
}

/*
 * Before the file system goes away: free all that can be freed, and
 * store that too. What is still listed as in use then is in use.
 */
void
gefs_drain(Gefs *fs)
{
	int i;

	for(i = 0; i < 3; i++)
		while(!gefs_epochclean(fs))
			tsleep_nsec(&fs->epoch, PWAIT, "gefsdrain",
			    MSEC_TO_NSEC(1));
}

/*
 * Have the sweeper sync, after it did all the work that is queued
 * now, like freeing the contents of deleted files; wait for it.
 */
int
gefs_syncwait(Gefs *fs)
{
	Amsg *am;
	int rz;

	am = emalloc(sizeof(Amsg), 1);
	am->op = AOsync;
	am->done = &rz;
	rz = -1;
	gefs_chsend(fs->admchan, am);
	while(rz == -1)
		tsleep_nsec(&rz, PRIBIO, "gefssync", INFSLP);
	return rz;
}

void
gefs_freeamsg(Amsg *a)
{
	if(a == NULL)
		return;
	switch(a->op){
	case AOclear:
		gefs_clunkdent(a->mnt, a->dent);
		gefs_clunkmount(a->mnt);
		break;
	}
	free(a, M_TEMP, sizeof(Amsg));
}

/*
 * Adds or removes a labelled snapshot; if the tree
 * needs to be cleaned up outside of the epoch, it
 * is returned, otherwise snapfs returns NULL.
 */
Tree*
gefs_snapfs(Gefs *fs, Amsg *a, int *err)
{
	Tree *t, *s, *r;
	Mount *mnt;
	int sweep;

	t = NULL;
	r = NULL;
	for(mnt = agetp(&fs->mounts); mnt != NULL; mnt = mnt->next){
		if(strcmp(a->old, mnt->name) != 0)
			continue;
		t = agetp(&mnt->root);
		if(mnt->flag & Lmut){
			t = gefs_updatesnap(fs, t, mnt->name, mnt->flag);
			atomic_swap_ptr(&mnt->root, t);
		}
		atomic_add_int_nv(&t->memref, 1);
		break;
	}
	if(t == NULL && (t = gefs_opensnap(fs, a->old, NULL)) == NULL){
		*err = EEXIST;
		return NULL;
	}
	if(a->delete){
		if(mnt != NULL)
			return NULL;
		*err = gefs_delsnap(fs, t, t->succ, a->old, &sweep);
		if (*err == 0 && sweep)
			r = t;
	}else{
		if((s = gefs_opensnap(fs, a->new, NULL)) != NULL){
			gefs_closesnap(fs, s);
			return NULL;
		}
		*err = gefs_tagsnap(fs, t, a->new, a->flag);
	}
	gefs_closesnap(fs, t);
	return r;
}

int
gefs_freetree(Gefs *fs, Bptr rb, vlong pred)
{
	int i, err;
	Bptr bp;
	Blk *b;
	Kvp kv;

	if ((b = gefs_getblk(fs, rb, 0, &err)) == NULL)
		return err;
	if(b->type == Tpivot){
		for(i = 0; i < b->nval; i++){
			getval(b, i, &kv);
			bp = unpackbp(kv.v.v, kv.v.nv);
			if ((err = gefs_freetree(fs, bp, pred)) != 0)
				return err;	/* leak b on error() */
			gefs_epochclean(fs);
		}
	}
	if(rb.gen > pred)
		gefs_freeblk(fs, nil, b);
	gefs_dropblk(fs, b);
	return 0;
}

/*
 * Here, we clean epochs frequently, but we run outside of
 * an epoch; this is because the caller of this function
 * has already waited for an epoch to tick over, there's
 * nobody that can be accessing the tree other than us,
 * and we just need to keep the limbo list short.
 *
 * Because this is the last reference to the tree, we don't
 * need to hold the mutlk, other than when we free or kill
 * blocks via gefs_epochclean.
 */
Tree*
gefs_sweeptree(Gefs *fs, Tree *t)
{
	char pfx[1];
	vlong gen;
	int err;
	Scan s;
	Bptr bp;

	pfx[0] = Kdat;
	gefs_btnewscan(&s, pfx, 1);
	gen = (t->pred != -1) ? t->pred : t->base;
	err = 0;
	gefs_btenter(fs, t, &s);
	while(1){
		if(!gefs_btnext(fs, &s, &s.kv, &err))
			break;
		bp = unpackbp(s.kv.v.v, s.kv.v.nv);
		if(bp.gen > gen)
			gefs_freebp(fs, nil, bp);
		gefs_epochclean(fs);
	}
	if (err != 0)
		panic("sweeptree");
	gefs_btexit(fs, &s);
	if (gefs_freetree(fs, t->bp, gen) != 0)
		panic("freetree");

	if(gen == -1)
		return NULL;
	gefs_epochstart(fs);
	t = gefs_opentree(fs, gen);
	gefs_epochend(fs);
	if(t != NULL){
		if(t->nlbl == 0 && t->nref == 0)
			return t;
		gefs_closesnap(fs, t);
	}
	return NULL;
}

void
gefs_setconf(Gefs *fs, int op, char *snap, char *key, char *val)
{
#ifdef NOTYET
	char kbuf[128], xbuf[Kvmax];
	Mount *mnt;
	Tree *t;
	Msg m;
	Kvp x;

	mnt = NULL;
	t = &fs->snap;
	if(waserror()){
		fprint(2, "error setting config: %s\n", errmsg());
		return;
	}
	if(snap[0] != 0){
		mnt = getmount(snap);
		t = agetp(&mnt->root);
		if((mnt->flag & Lmut) == 0)
			error(Eperm);
	}
	kbuf[0] = Kconf;
	strecpy(kbuf+1, kbuf+sizeof(kbuf), key);
	m.op = op;
	m.k = kbuf;
	m.nk = strlen(key)+1;
	m.v = val;
	m.nv = strlen(val);
	rw_enter(&fs->mutlk, RW_WRITE);
	if(!waserror()){
		if(op == Oinsert || btlookup(t, &m, &x, xbuf, sizeof(xbuf)))
			btupsert(t, &m, 1);
		else
			fprint(2, "%s: no key %s\n", (op == Oinsert) ? "set" : "clr", key);
		poperror();
	}else
		fprint(2, "error setting config: %s\n", errmsg());
	rw_exit(&fs->mutlk);
	sync();
	if(mnt != NULL)
		clunkmount(mnt);
	poperror();
#endif
}

/* buf needs 9 bytes */
void
gefs_orphkey(Key *k, vlong qid, char *buf)
{
	buf[0] = Korph;
	PACK64(buf+1, qid);
	k->k = buf;
	k->nk = 9;
}

/*
 * The data of a deleted file stays until the last one who has it open
 * is done with it, and a Korph record says so. If the system went down
 * before that, nobody can: do it now, before anything can be deleted
 * from this mount. Until then it was not writable, so a record
 * that is here is not from a file that is in use.
 */
void
gefs_orphans(Mount *mnt)
{
	char pfx[9];
	vlong *qid, *nq, end;
	int i, n, max, err;
	Gefs *fs;
	Amsg *am;
	Scan *s;
	Kvp kv;

	fs = mnt->fs;
	if(!(mnt->flag & Lmut) || mnt->orphdone || atomic_load_int(&fs->rdonly))
		return;
	mnt->orphdone = 1;

	s = malloc(sizeof(Scan), M_TEMP, M_WAITOK);
	max = 64;
	qid = mallocarray(max, sizeof(vlong), M_TEMP, M_WAITOK);
	n = 0;
	err = 0;
	gefs_epochstart(fs);
	pfx[0] = Korph;
	gefs_btnewscan(s, pfx, 1);
	if((err = gefs_btenter(fs, agetp(&mnt->root), s)) == 0){
		while(gefs_btnext(fs, s, &kv, &err)){
			if(n == max){
				nq = mallocarray(2*max, sizeof(vlong),
				    M_TEMP, M_WAITOK);
				memcpy(nq, qid, max*sizeof(vlong));
				free(qid, M_TEMP, max*sizeof(vlong));
				qid = nq;
				max *= 2;
			}
			qid[n++] = UNPACK64(kv.k.k+1);
		}
		gefs_btexit(fs, s);
	}
	gefs_epochend(fs);

	for(i = 0; i < n && err == 0; i++){
		/* where does it end? the name that knew is gone */
		end = 0;
		pfx[0] = Kdat;
		PACK64(pfx+1, qid[i]);
		gefs_epochstart(fs);
		gefs_btnewscan(s, pfx, sizeof(pfx));
		if((err = gefs_btenter(fs, agetp(&mnt->root), s)) == 0){
			while(gefs_btnext(fs, s, &kv, &err))
				end = UNPACK64(kv.k.k+9) + Blksz;
			gefs_btexit(fs, s);
		}
		gefs_epochend(fs);
		if(err != 0)
			break;
		am = emalloc(sizeof(Amsg), 1);
		atomic_add_int_nv(&mnt->ref, 1);
		am->op = AOclear;
		am->mnt = mnt;
		am->qpath = qid[i];
		am->end = end;
		am->orphan = 1;
		gefs_chsend(fs->admchan, am);
	}
	if(n > 0)
		printf("gefs: freeing %d deleted file%s\n", n, n == 1 ? "" : "s");
	if(err != 0)
		printf("gefs: deleted files: error %d\n", err);
	free(qid, M_TEMP, max*sizeof(vlong));
	free(s, M_TEMP, sizeof(Scan));
}

/*
 * After a file was deleted: see to it that the deletes which did not
 * reach the leaves yet don't hold more than a small part of the space.
 * That takes a walk through the tree, so it has to be worth it.
 */
static void
gefs_pushdel(Gefs *fs, Mount *mnt)
{
	char *kbuf;
	vlong lim, used;
	int i, n, more, err;
	Key cur;

	used = 0;
	for(i = 0; i < fs->narena; i++)
		used += fs->arenas[i].used;
	lim = used / Blksz / 64;
	if(lim < 256 || gefs_lowspace(fs, 0, 2, 1))
		lim = 256;
	if(mnt->nclear < lim)
		return;
	mnt->nclear = 0;

	kbuf = malloc(Keymax, M_TEMP, M_WAITOK);
	kbuf[0] = Kdat;
	cur.k = kbuf;
	cur.nk = 1;
	n = 0;
	do{
		/* this frees space, but takes some first */
		if(gefs_lowspace(fs, 0, 1, 2) && n++ % 16 == 0){
			gefs_dosync(fs);
			if(gefs_lowspace(fs, 0, 1, 4))
				break;
		}
		rw_enter(&fs->mutlk, RW_WRITE);
		more = gefs_push(mnt, &cur, kbuf, &err);
		rw_exit(&fs->mutlk);
		if(err != 0)
			printf("gefs: push deletes: error %d\n", err);
		gefs_epochclean(fs);
		sched_pause(yield);
	}while(more && kbuf[0] == Kdat);
	free(kbuf, M_TEMP, Keymax);
}

void
gefs_sweep(void *p_)
{
	char *buf, okbuf[9];
	Msg mb[Kvmax/Offksz];
	Tree *t, *n;
	int nm, ok, err;
	vlong off;
	Gefs *fs;
	Amsg *am;
	Dent *de;

	err = 0;
	fs = p_;
	buf = malloc(Kvmax, M_TEMP, M_WAITOK|M_ZERO);
	while(1){
		am = gefs_chrecv(fs->admchan);
		if(0){
Recover:
			err = 0;
// XXX: do we have deferred ops? how do we signal failure?
//			if(am->m != NULL)
//				rerror(am->m, errmsg());
			gefs_freeamsg(am);
			continue;
		}
		switch(am->op){
		case AOsetcfg:
			gefs_setconf(fs, Oinsert, am->snap, am->key, am->val);
			break;
		case AOclrcfg:
			gefs_setconf(fs, Odelete, am->snap, am->key, "");
			break;
		case AOhalt:
			/*
			 * The second sync stores that the blocks
			 * which the first one released are free.
			 */
			if(!atomic_load_int(&fs->rdonly)){
				gefs_drain(fs);
				if(gefs_dosync(fs) == 0){
					gefs_drain(fs);
					gefs_syncfs(fs);
				}
				atomic_add_int_nv(&fs->rdonly, 1);
			}
			rw_enter(&fs->synclk, RW_WRITE);
			gefs_tailwait(fs);
			rw_exit(&fs->synclk);
			printf("gefs: ending\n");
			rw_enter(&fs->quitlk, RW_WRITE);
			fs->quitrz = 0;
			wakeup(&fs->quitrz);
			rw_exit(&fs->quitlk);
			kthread_exit(0);
			break;
		case AOsync:
			tracem("syncreq");
			err = gefs_dosync(fs);
			if(am->done != NULL){
				*am->done = err;
				wakeup(am->done);
			}
			err = 0;
			break;

		case AOsnap:
			tracem("snapreq");
			if(atomic_load_int(&fs->rdonly)){
				printf("snap on read only fs");
				goto Next;
			}
			rw_enter(&fs->mutlk, RW_WRITE);
			t = NULL;
			if((err = gefs_wbflushall(fs, 0)) == 0)
				t = gefs_snapfs(fs, am, &err);
			if (err != 0 && err != EEXIST) {
				atomic_add_int_nv(&fs->rdonly, 1);
				rw_exit(&fs->mutlk);
				goto Recover;
			}
			rw_exit(&fs->mutlk);

			while(t != NULL){
				if ((err = gefs_syncfs(fs)) != 0) {
					atomic_add_int_nv(&fs->rdonly, 1);
					goto Recover;	/* t leaked on error() */
				}
				n = gefs_sweeptree(fs, t);
				gefs_closesnap(fs, t);
				if(n == NULL)
					break;
				t = n;
				ok = 0;
				if(n->nref == 0 && n->nlbl == 0){
					rw_enter(&fs->mutlk, RW_WRITE);
					if((err = gefs_delsnap(fs, n, n->succ, NULL, &ok)) != 0)
						panic("FIXME snap");
					rw_exit(&fs->mutlk);
				}
				if(!ok){
					gefs_closesnap(fs, n);
					break;
				}
			}
			break;

		case AOclear:
			if(atomic_load_int(&fs->rdonly)){
				printf("clear on read only fs\n");
				goto Next;
			}
			tracem("bgclear");
			gefs_nfreeb = gefs_nkillb = gefs_nleak = 0;	/* debug: at start */
			fs->snap.dirty = 1;
			if(am->orphan){
				/* what is not in the tree yet need not get there */
				rw_enter(&fs->mutlk, RW_WRITE);
				de = gefs_finddent(am->mnt, am->qpath);
				if(de != NULL){
					rw_enter(&de->lk, RW_WRITE);
					gefs_wbdrop(fs, de);
					rw_exit(&de->lk);
					gefs_clunkdent(am->mnt, de);
				}
				rw_exit(&fs->mutlk);
			}
			nm = 0;
			for(off = am->off; off < am->end; off += Blksz){
				mb[nm].op = Oclearb;
				mb[nm].p.k.k = buf + Offksz * nm;
				mb[nm].p.k.nk = Offksz;
				mb[nm].p.k.k[0] = Kdat;
				PACK64(mb[nm].p.k.k+1, am->qpath);
				PACK64(mb[nm].p.k.k+9, off);
				mb[nm].p.v.v = NULL;
				mb[nm].p.v.nv = 0;
				if(++nm >= nelem(mb) || off + Blksz >= am->end){
					rw_enter(&fs->mutlk, RW_WRITE);
					err = gefs_upsert(am->mnt, mb, nm);
					rw_exit(&fs->mutlk);
					gefs_epochclean(fs);
					nm = 0;
					if (err != 0) {
						printf("clear file %llx: %d\n", am->qpath, err);
						atomic_add_int_nv(&fs->rdonly, 1);
						goto Recover;
					}
					/*
					 * What this frees can be used
					 * after a sync. Don't wait for
					 * the next one if the reserve
					 * runs low.
					 */
					if(gefs_lowspace(fs, 0, 1, 2))
						gefs_dosync(fs);
				}
			}
			if(am->orphan){
				mb[0].op = Odelete;
				gefs_orphkey(&mb[0].p.k, am->qpath, okbuf);
				mb[0].p.v.v = NULL;
				mb[0].p.v.nv = 0;
				rw_enter(&fs->mutlk, RW_WRITE);
				err = gefs_upsert(am->mnt, mb, 1);
				rw_exit(&fs->mutlk);
				gefs_epochclean(fs);
				if(err != 0){
					printf("clear file %llx: %d\n", am->qpath, err);
					atomic_add_int_nv(&fs->rdonly, 1);
					goto Recover;
				}
			}
			if(am->dent != NULL){
				rw_enter(&fs->mutlk, RW_WRITE);
				am->dent->trunc--;
				wakeup(&am->dent->truncrz);
				rw_exit(&fs->mutlk);
			}
			gefs_nfreeb = gefs_nkillb = gefs_nleak = 0;	/* at start */
			if(am->end > am->off)
				am->mnt->nclear += (am->end - am->off) / Blksz + 1;
			gefs_pushdel(fs, am->mnt);
			break;
		}
Next:
		if(am->rz != NULL){
			rw_enter(&fs->mutlk, RW_WRITE);
			wakeup(am->rz);
			rw_exit(&fs->mutlk);
		}
		gefs_freeamsg(am);
	}
}

void
gefs_snapmsg(Gefs *fs, char *old, char *new)
{
	Amsg *am;

	am = malloc(sizeof(Amsg), M_TEMP, M_WAITOK|M_ZERO);
	am->op = AOsnap;
	strlcpy(am->old, old, sizeof(am->old));
	if(new == NULL)
		am->delete = 1;
	else
		strlcpy(am->new, new, sizeof(am->new));
	gefs_chsend(fs->admchan, am);
}

static void
gefs_timedsnap(Gefs *fs, char *name, Cron *c, struct timespec *now)
{
	char *p, *e;

	if(c->div == 0 || c->cnt == 0)
		return;
	if(now->tv_sec/c->div == c->last/c->div)
		return;

	if(c->cnt > 0 && c->lbl[c->i][0] != 0)
		gefs_snapmsg(fs, c->lbl[c->i], NULL);
	p = c->lbl[c->i];
	e = p + sizeof(c->lbl[c->i]);
	c->i = (c->cnt > 0) ? (c->i+1) % c->cnt : 0;
	snprintf(c->lbl[c->i], sizeof( c->lbl[c->i]),
		"%s@%s.%lld",
		name, c->tag,
		now->tv_sec);
	gefs_snapmsg(fs, name, p);
	c->last = now->tv_sec;
}

void
gefs_runtasks(void *p)
{
	struct timespec now;
	Mount *mnt;
	Gefs *fs;
	Amsg *am;
	int i;

	fs = p;
	while(1){
		tsleep_nsec(&now, IPL_NONE, "gefs-tasks", SEC_TO_NSEC(5));
		if(atomic_load_int(&fs->rdonly))
			continue;
		nanotime(&now);
		am = malloc(sizeof(Amsg), M_TEMP, M_WAITOK|M_ZERO);
		am->op = AOsync;
		gefs_chsend(fs->admchan, am);

		for(mnt = agetp(&fs->mounts); mnt != NULL; mnt = mnt->next){
			if(!(mnt->flag & Lmut))
				continue;
			for(i = 0; i < nelem(mnt->cron); i++)
				gefs_timedsnap(fs, mnt->name, &mnt->cron[i], &now);
		}
	}
}
