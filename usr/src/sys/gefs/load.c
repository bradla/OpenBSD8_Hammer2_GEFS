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
#include <sys/rwlock.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

struct rwlock loadlk = RWLOCK_INITIALIZER("gefs_load");
Gefs *loaded;

int	gefs_statfs(struct mount *, struct statfs *, struct proc *);

int
gefs_rangecmp(Avl *a, Avl *b)
{
	if(((Arange*)a)->off < ((Arange*)b)->off)
		return -1;
	if(((Arange*)a)->off > ((Arange*)b)->off)
		return 1;
	return 0;
}

int
gefs_sync(struct mount *mp, int wait, int stall, struct ucred *cred, struct proc *p)
{
	Mount *mnt;

	mnt = mp->mnt_data;
	/* read-only after an error: that must not prevent an unmount */
	if(atomic_load_int(&mnt->fs->rdonly))
		return 0;
	return gefs_dosync(mnt->fs);
}

int
gefs_loadarena(Gefs *fs, Arena *a, Bptr hd)
{
	Blk *h0, *h1, *b;
	int err, fixh1;
	Bptr bp;

	/*
	 * try to load block pointers with consistency check;
	 * errors are deliberately ignored, and we try again
	 * later.
	 */
	bp = hd;
	h0 = gefs_getblk(fs, bp, 0, &err);
	bp.addr += Blksz;
	h1 = gefs_getblk(fs, bp, 0, &err);

	/* if neither head nor tail is consistent, we're hosed */
	b = (h0 != nil) ? h0 : h1;
	if(b == nil)
		return -1;
	fixh1 = (h1 == nil);

	/* otherwise, we could have crashed mid-pass, just load the blocks */
	bp = hd;
	if(h0 == nil)
		if ((h0 = gefs_getblk(fs, bp, GBnochk, &err)) == NULL)
			return err;
	bp.addr += Blksz;
	if(h1 == nil)
		if ((h1 = gefs_getblk(fs, bp, GBnochk, &err)) == NULL)
			return err;

	unpackarena(a, b->data, Arenasz);
	rw_init(&a->lk, IPL_NONE);
	if((a->free = avlcreate(gefs_rangecmp)) == nil)
		return -1;

	/* allocate in-memory log working buffers */
	if((a->logbuf[0] = malloc(sizeof(Blk), M_TEMP, M_WAITOK|M_ZERO)) == NULL)
		return -1;
	if((a->logbuf[1] = malloc(sizeof(Blk), M_TEMP, M_WAITOK|M_ZERO)) == NULL)
		return -1;
	a->logbuf[0]->b = geteblk(Blksz);
	a->logbuf[1]->b = geteblk(Blksz);
	if(a->logbuf[0]->b == nil || a->logbuf[1]->b == nil)
		return -1;
	a->logbuf[0]->data = a->logbuf[0]->b->b_data;
	a->logbuf[1]->data = a->logbuf[1]->b->b_data;
	a->logbuf[0]->bp = (Bptr){-1, -1, -1};
	a->logbuf[1]->bp = (Bptr){-1, -1, -1};
	a->logbuf[0]->ref = 1;
	a->logbuf[1]->ref = 1;
	gefs_setflag(a->logbuf[0], Bstatic, 0);
	gefs_setflag(a->logbuf[1], Bstatic, 0);
	a->h0 = h0->bp;
	a->h1 = h1->bp;
	a->fixh1 = fixh1;
	gefs_dropblk(fs, h0);
	gefs_dropblk(fs, h1);
	a->used = a->size;
	return 0;
}

int
gefs_root(struct mount *mp, struct vnode **vpp)
{
	char dbuf[Keymax], *kvbuf, *p;
	struct vnode *vp;
	Mount *mnt;
	Gefs *fs;
	Dent *de;
	int e, nforget;
	Xdir d;
	Kvp kv;
	Key dk;

	mnt = mp->mnt_data;
	fs = mnt->fs;
//	if(strcmp(aname, "dump") == 0){
//		if(uid == noneid)
//			error(Eperm);
//		memset(&d, 0, sizeof(d));
//		filldumpdir(&d);
//	}else{
	/*
	 * Every path that crosses the mount point comes here. As long as the
	 * root directory is in use, its Dent has all there is to know.
	 */
	while(!mnt->hasroot || (de = gefs_finddent(mnt, mnt->rootqid)) == nil){
		p = packdkey(dbuf, sizeof(dbuf), -1ULL, "", 0);
		dk.k = dbuf;
		dk.nk = p - dbuf;
		kvbuf = malloc(Kvmax, M_TEMP, M_WAITOK);
		gefs_epochstart(fs);
		nforget = atomic_load_int(&mnt->nforget);
		membar_consumer();
		e = gefs_btlookup(fs, agetp(&mnt->root), &dk, &kv, kvbuf, Kvmax);
		if(e == 0){
			kv2dir(&kv, &d);
			if((de = gefs_getdent(mnt, -1, &d)) == nil)
				e = ENOMEM;
		}
		gefs_epochend(fs);
		free(kvbuf, M_TEMP, Kvmax);
		if(e != 0)
			return e;
		/* as in gefs_lookup(): what we read may be old by now */
		if(atomic_load_int(&de->ref) != 1 ||
		    atomic_load_int(&mnt->nforget) == nforget){
			mnt->rootqid = d.qid.path;	/* always the same */
			membar_producer();
			mnt->hasroot = 1;
			break;
		}
		gefs_clunkdent(mnt, de);
	}
	/* the same vnode every time, like any other file */
	if((e = gefs_dent2vp(mp, mnt, de, &vp)) != 0)
		return e;
	vp->v_flag |= VROOT;
	*vpp = vp;
	return 0;
}

/*
 * Snapshot mounted as / when gefs is the root file system.
 */
char gefs_rootsnap[64] = "main";

/*
 * Would mp go over the root directory of snapshot aname of fs, that is
 * on top of a mount of the same snapshot?  It would only hide it, and
 * once (when all mounts of a snapshot shared their vnodes) it hung the
 * kernel at the next lookup.  ffs refuses a second mount of a disk with
 * EBUSY; gefs allows the same snapshot in other places, just not there.
 */
static int
gefs_coversroot(struct mount *mp, Gefs *fs, const char *aname)
{
	struct vnode *vp = mp->mnt_vnodecovered;
	Mount *mnt;

	if(vp == NULL || vp->v_op != &gefs_vops || !(vp->v_flag & VROOT))
		return 0;
	/* sys_mount() keeps that mount busy and vp locked */
	mnt = vp->v_mount->mnt_data;
	return mnt->fs == fs && strcmp(mnt->name, aname) == 0;
}

/*
 * Attach snapshot aname of the file system on devvp to mp, loading
 * the file system first if no other mount has done so.
 *
 * On success the caller's reference to devvp is consumed: it either
 * becomes fs->dev, or is released because the file system was
 * already loaded through another mount.  On failure the caller
 * still owns the reference.
 */
static int
gefs_mountfs(struct mount *mp, struct vnode *devvp, const char *fspec,
    const char *path, char *aname, struct proc *p)
{
	struct partinfo pi;
	int i, err;
	Blk *sb0, *sb1;
	Gefs *fs;
	Mount *mnt, *dump;
	Arena *a;
	vlong eb;

	sb0 = sb1 = NULL;
	dump = NULL;
	rw_enter(&loadlk, RW_WRITE);
	for(fs = loaded; fs != NULL; fs = fs->next)
		if(fs->dev == devvp)
			break;

	if(fs != NULL){
		/* already loaded by another mount: just attach the snapshot */
		rw_exit(&loadlk);
		if(gefs_coversroot(mp, fs, aname))
			return EBUSY;
		if((mnt = gefs_getmount(fs, aname)) == nil)
			return ENOENT;
		vrele(devvp);
		goto attach;
	}

	fs = emalloc(sizeof(Gefs), 1);
	if((err = VOP_OPEN(devvp, FREAD|FWRITE, FSCRED, p)) != 0){
		free(fs, M_TEMP, sizeof(Gefs));
		rw_exit(&loadlk);
		return err;
	}
	if((err = VOP_IOCTL(devvp, DIOCGPART, (caddr_t)&pi, FREAD, NOCRED, p)) != 0){
		free(fs, M_TEMP, sizeof(Gefs));
		goto error1;
	}
	eb = DL_GETPSIZE(pi.part) * pi.disklab->d_secsize;
	eb = eb - (eb%Blksz) - Blksz;

	dump = malloc(sizeof(Mount), M_TEMP, M_WAITOK|M_ZERO);
	rw_init(&dump->lk, IPL_NONE);
	rw_init(&dump->dtablk, IPL_NONE);

	fs->dev = devvp;

	rw_init(&fs->bpinlk, IPL_NONE);
	rw_init(&fs->synclk, IPL_NONE);
	rw_init(&fs->mountlk, IPL_NONE);
	rw_init(&fs->mutlk, IPL_NONE);
	TAILQ_INIT(&fs->wbq);
	rw_init(&fs->bfreelk, IPL_NONE);
	rw_init(&fs->quitlk, IPL_NONE);

	fs->snapmnt = dump;
	dump->dev = gefs_snapdev(fs, "dump");
	fs->narena = 1;
	fs->waitdl.hd = Zb;
	fs->waitdl.tl = Zb;
	fs->sb0 = (Bptr){Blksz, -1, -1};
	fs->sb1 = (Bptr){eb, -1, -1};
	sb0 = gefs_getblk(fs, fs->sb0, GBnochk, &err);
	sb1 = gefs_getblk(fs, fs->sb1, GBnochk, &err);
	if(sb0 == NULL || sb1 == NULL){
		err = EINVAL;
		goto error2;
	}
	/*
	 * To reserve room for dislabels, GEFS on OpenBSD
	 * starts on block 1. GEFS on 9front doesn't need
	 * to reserve this space, so it starts on block 0.
	 * Try both so we can mount disks from both.
	 */
	if(memcmp(sb0->data, Version, 8) != 0){
		gefs_dropblk(fs, sb0);
		fs->sb0.addr -= Blksz;
		sb0 = gefs_getblk(fs, fs->sb0, GBnochk, &err);
		if(sb0 == NULL){
			err = EINVAL;
			goto error2;
		}
	}
	if(memcmp(sb0->data, Version, 8) != 0 ||
	    memcmp(sb1->data, Version, 8) != 0){
		printf("gefs: unknown file system version %.8s %.8s\n",
		    sb0->data, sb1->data);
		err = EINVAL;
		goto error2;
	}
	if(gefs_unpacksb(fs, sb0->data, Blksz) != -1)
		fs->fixsb1 = memcmp(sb0->data, sb1->data, Blksz) != 0;
	else if(gefs_unpacksb(fs, sb1->data, Blksz) == -1){
		printf("gefs: both superblocks failed to load\n");
		err = EINVAL;
		goto error2;
	}

	snprintf(dump->name, sizeof(dump->name), "dump");
	dump->ref = 1;
	dump->gen = -1;
	dump->root = &fs->snap;

	fs->arenas = emalloc(fs->narena * sizeof(Arena), 1);
	for(i = 0; i < fs->narena; i++){
		a = &fs->arenas[i];
		if(gefs_loadarena(fs, a, fs->arenabp[i]) != 0){
			err = EIO;
			goto error2;
		}
		a->reserve = a->size / 1024;
		if(a->reserve < 512*KiB)
			a->reserve = 512*KiB;
		if(a->reserve > 8*MiB)
			a->reserve = 8*MiB;
	}
	for(i = 0; i < fs->narena; i++){
		a = &fs->arenas[i];
		gefs_loadlog(fs, a, a->loghd);
		/*
		 * The log on the disk may go on behind the last sync. What
		 * was not loaded must go away with the next one, or it would
		 * count then: write all of them once.
		 */
		a->needgen = agetv(&fs->qgen);
		a->logdirty = 1;
	}
	fs->dlcmax = 128;
	fs->dlcache = malloc(fs->dlcmax*sizeof(Dlist*), M_TEMP, M_WAITOK|M_ZERO);
	fs->admchan = gefs_mkchan(32);

	/*
	 * Look up the snapshot before starting the sweeper and
	 * publishing fs, so a bad name can still be fully unwound.
	 */
	if((mnt = gefs_getmount(fs, aname)) == nil){
		printf("gefs: no snapshot named %s\n", aname);
		err = ENOENT;
		goto error2;
	}

	kthread_create(gefs_sweep, fs, NULL, "gefs-sweep");
	gefs_dropblk(fs, sb0);
	gefs_dropblk(fs, sb1);
	fs->next = loaded;
	loaded = fs;
	rw_exit(&loadlk);

attach:
	mp->mnt_data = mnt;
	mp->mnt_flag |= MNT_LOCAL;
	mp->mnt_stat.f_iosize = Blksz;
	/* as ffs: the st_dev of its files, and the type */
	mp->mnt_stat.f_fsid.val[0] = mnt->dev;
	mp->mnt_stat.f_fsid.val[1] = mp->mnt_vfc->vfc_typenum;
	strlcpy(mp->mnt_stat.f_mntonname, path, sizeof(mp->mnt_stat.f_mntonname));
	strlcpy(mp->mnt_stat.f_mntfromname, fspec, sizeof(mp->mnt_stat.f_mntfromname));
	if(!(mp->mnt_flag & MNT_RDONLY))
		gefs_orphans(mnt);
	return 0;

error2:
	gefs_dropblk(fs, sb0);
	gefs_dropblk(fs, sb1);
	free(fs->dlcache, M_TEMP, fs->dlcmax*sizeof(Dlist*));
	free(fs->arenas, M_TEMP, fs->narena*sizeof(Arena));
	free(dump, M_TEMP, sizeof(Mount));
	free(fs, M_TEMP, sizeof(Gefs));
error1:
	VOP_CLOSE(devvp, FREAD|FWRITE, NOCRED, p);
	rw_exit(&loadlk);
	return err;
}

/*
 * mount -u: the VFS layer has already set MNT_RDONLY (rw -> ro) or
 * MNT_WANTRDWR (ro -> rw) and enforces read-only on the syscall
 * side; we only need to flush before going read-only, and refuse
 * read-write if gefs has dropped to read-only after an error.
 */
static int
gefs_update(struct mount *mp, struct proc *p)
{
	Mount *mnt = mp->mnt_data;
	Gefs *fs = mnt->fs;

	if(mp->mnt_flag & MNT_RELOAD)
		return EOPNOTSUPP;
	if(mp->mnt_flag & MNT_WANTRDWR){
		if(atomic_load_int(&fs->rdonly))
			return EROFS;
		gefs_orphans(mnt);
		return 0;
	}
	if(mp->mnt_flag & MNT_RDONLY)
		return gefs_dosync(fs);
	return 0;
}

int
gefs_mount(struct mount *mp, const char *path, void *data,
    struct nameidata *ndp, struct proc *p)
{
	struct gefs_args *args = data;
	struct vnode *devvp;
	char fspec[MNAMELEN];
	char fname[MNAMELEN];
	char aname[MNAMELEN];
	int err;

	if(mp->mnt_flag & MNT_UPDATE)
		return gefs_update(mp, p);

	if((err = copyinstr(args->fspec, fspec, sizeof(fspec), NULL)) != 0)
		return err;
	if((err = copyinstr(args->aname, aname, sizeof(aname), NULL)) != 0)
		return err;
	if(disk_map(fspec, fname, sizeof(fname), DM_OPENBLCK) == -1)
		strlcpy(fname, fspec, sizeof(fname));
	NDINIT(ndp, LOOKUP, FOLLOW, UIO_SYSSPACE, fname, p);
	if((err = namei(ndp)) != 0)
		return err;
	devvp = ndp->ni_vp;
	if(devvp->v_type != VBLK)
		err = ENOTBLK;
	else if(major(devvp->v_rdev) >= nblkdev)
		err = ENXIO;
	else
		err = gefs_mountfs(mp, devvp, fspec, path, aname, p);
	if(err != 0)
		vrele(devvp);
	return err;
}

/*
 * Mount the root file system; called from dk_mountroot() when the
 * root partition's disklabel type is FS_GEFS.
 */
int
gefs_mountroot(void)
{
	struct proc *p = curproc;
	struct mount *mp;
	struct vnode *rvp;
	struct vattr va;
	time_t base = 0;
	int err;

	swapdev_vp = NULL;
	if((err = bdevvp(swapdev, &swapdev_vp)) ||
	    (err = bdevvp(rootdev, &rootvp))){
		printf("gefs_mountroot: can't setup bdevvp's\n");
		if(swapdev_vp)
			vrele(swapdev_vp);
		return err;
	}
	if((err = vfs_rootmountalloc(MOUNT_GEFS, "root_device", &mp)) != 0){
		vrele(swapdev_vp);
		vrele(rootvp);
		return err;
	}
	if((err = gefs_mountfs(mp, rootvp, "root_device", "/",
	    gefs_rootsnap, p)) != 0){
		printf("gefs_mountroot: can't mount snapshot %s: error %d\n",
		    gefs_rootsnap, err);
		vfs_unbusy(mp);
		vfs_mount_free(mp);
		vrele(swapdev_vp);
		vrele(rootvp);
		return err;
	}

	TAILQ_INSERT_TAIL(&mountlist, mp, mnt_list);
	(void)gefs_statfs(mp, &mp->mnt_stat, p);
	/*
	 * gefs keeps no last-mount time; give inittodr the root
	 * directory's mtime as a sanity base for the RTC (0 makes
	 * it print "preposterous time in file system").
	 */
	if(VFS_ROOT(mp, &rvp) == 0){
		if(VOP_GETATTR(rvp, &va, p->p_ucred, p) == 0)
			base = va.va_mtime.tv_sec;
		vput(rvp);
	}
	vfs_unbusy(mp);
	inittodr(base);
	return 0;
}

int
gefs_unmount(struct mount *mp, int mntflags, struct proc *p)
{
	Mount *mnt;
	Gefs *fs, **pfs;
	Amsg *am;
	int flags = 0;
	int err;

	if (mntflags & MNT_FORCE)
		flags |= FORCECLOSE;
	mnt = mp->mnt_data;
	fs = mnt->fs;
	if ((err = vflush(mp, NULL, flags)) != 0)
		return err;
	/*
	 * Files deleted just now may still be on their way to the
	 * sweeper, and each holds a reference to this mount. Let it
	 * finish: otherwise the clunk below is not the last one, and
	 * the device stays open with nobody left to close it.
	 */
	gefs_syncwait(fs);
	gefs_wbabandon(fs, mnt);	/* nothing, unless that failed */
	if(gefs_clunkmount(mnt)){

		am = malloc(sizeof(Amsg), M_TEMP, M_WAITOK|M_ZERO);
		am->op = AOhalt;
		rw_enter(&fs->quitlk, RW_WRITE);
		fs->quitrz = -1;
		gefs_chsend(fs->admchan, am);
		while(fs->quitrz == -1)
			rwsleep(&fs->quitrz, &fs->quitlk, IPL_NONE, "gefsquit", 0);
		rw_exit(&fs->quitlk);
		if ((err = fs->quitrz) != 0)
			panic("quit");
		for(pfs = &loaded; *pfs != NULL; pfs = &(*pfs)->next){
			if(*pfs == fs){
				*pfs = fs->next;
				break;
			}
		}
	
		VOP_CLOSE(fs->dev, FREAD|FWRITE, NOCRED, p);
		vrele(fs->dev);
	
		free(fs->arenas, M_TEMP, fs->narena * sizeof(Arena));
		free(fs, M_TEMP, sizeof(Gefs));
	}
	mp->mnt_data = NULL;

	return 0;
}

int
gefs_statfs(struct mount *mp, struct statfs *sbp, struct proc *p)
{
	Mount *mnt = mp->mnt_data;
	Gefs *fs = mnt->fs;
	Arena *a;
	vlong size, used, resv, avail;
	int i;

	size = used = resv = 0;
	for(i = 0; i < fs->narena; i++){
		a = &fs->arenas[i];
		rw_enter(&a->lk, RW_READ);
		size += a->size;
		used += a->used;
		resv += a->reserve;
		rw_exit(&a->lk);
	}
	if(used > size)
		used = size;
	avail = size - used - resv;
	if(avail < 0)
		avail = 0;

	sbp->f_bsize = Blksz;
	sbp->f_iosize = Blksz;
	sbp->f_blocks = size / Blksz;
	sbp->f_bfree = (size - used) / Blksz;
	sbp->f_bavail = avail / Blksz;	/* what non-reserve writes can use */
	sbp->f_files = 0;
	sbp->f_ffree = 0;
	sbp->f_favail = 0;
	copy_statfs_info(sbp, mp);
	return 0;
}

int
gefs_start(struct mount *mp, int flags, struct proc *p)
{
	return 0;
}

const struct vfsops gefs_vfsops = {
	.vfs_mount	= gefs_mount,
	.vfs_start	= gefs_start,
	.vfs_unmount	= gefs_unmount,
	.vfs_root	= gefs_root,
	.vfs_quotactl	= NULL,
	.vfs_statfs	= gefs_statfs,
	.vfs_sync	= gefs_sync,
	.vfs_vget	= gefs_vget,
	.vfs_fhtovp	= NULL,
	.vfs_vptofh	= NULL,
	.vfs_init	= NULL,
	.vfs_sysctl	= NULL,
	.vfs_checkexp	= NULL,
};
