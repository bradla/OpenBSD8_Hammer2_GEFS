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

Gefs	*fs;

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
	return gefs_syncfs();
}

int
gefs_loadarena(Arena *a, Bptr hd)
{
	Blk *h0, *h1, *b;
	int err;
	Bptr bp;

	/*
	 * try to load block pointers with consistency check;
	 * errors are deliberately ignored, and we try again
	 * later.
	 */
	bp = hd;
	h0 = gefs_getblk(bp, 0, &err);
	bp.addr += Blksz;
	h1 = gefs_getblk(bp, 0, &err);

	/* if neither head nor tail is consistent, we're hosed */
	b = (h0 != nil) ? h0 : h1;
	if(b == nil)
		return -1;

	/* otherwise, we could have crashed mid-pass, just load the blocks */
	bp = hd;
	if(h0 == nil)
		if ((h0 = gefs_getblk(bp, GBnochk, &err)) == NULL)
			return err;
	bp.addr += Blksz;
	if(h1 == nil)
		if ((h1 = gefs_getblk(bp, GBnochk, &err)) == NULL)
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
	gefs_dropblk(h0);
	gefs_dropblk(h1);
	a->used = a->size;
	return 0;
}

int
gefs_attach(struct mount *mp, char *aname, struct vnode **vpp)
{
	char dbuf[Kvmax], kvbuf[Kvmax];
	struct vnode *vp;
	Mount *mnt;
	Dent *de;
	Tree *t;
	char *p;
	int e;
	Xdir d;
	Kvp kv;
	Key dk;

	if((e = getnewvnode(VT_GEFS, mp, &gefs_vops, &vp)) != 0){
		return e;
}

	if((mnt = gefs_getmount(aname)) == nil){
		vput(vp);
		return ENOENT;
	}
//	if(strcmp(aname, "dump") == 0){
//		if(uid == noneid)
//			error(Eperm);
//		memset(&d, 0, sizeof(d));
//		filldumpdir(&d);
//	}else{
	{
		if((t = gefs_opensnap(aname, nil)) == nil){
			vput(vp);
			return ENOENT;
		}
		p = packdkey(dbuf, sizeof(dbuf), -1ULL, "", 0);
		dk.k = dbuf;
		dk.nk = p - dbuf;
		if((e = btlookup(t, &dk, &kv, kvbuf, sizeof(kvbuf))) != 0){
			gefs_closesnap(t);
			vput(vp);
			return e;
		}
		kv2dir(&kv, &d);
		gefs_closesnap(t);
	}

	de = gefs_getdent(mnt, -1, &d);
	if(de == nil){
		vput(vp);
		return ENOMEM;
	}
//
//	f = malloc(sizeof(*f), M_TEMP, M_WAITOK | M_ZERO);
//	f->fid = ~0U;
//	f->mnt = mnt;
//	f->qpath = d.qid.path;
//	f->pqpath = d.qid.path;
//	f->mode = -1;
//	f->iounit = Blksz;
//	f->dent = de;
//	f->dir = de;
//	f->uid = 0;
//	f->duid = d.uid;
//	f->dgid = d.gid;
//	f->dmode = d.mode;
//	rw_init(&f->lk, "gefs");

	vp->v_type = VDIR;
	vp->v_flag |= VROOT;
	vp->v_data = de;
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	mp->mnt_data = mnt;
	*vpp = vp;
	return 0;
}

int
gefs_root(struct mount *mp, struct vnode **vpp)
{
	return gefs_attach(mp, "main", vpp);
}

int
gefs_mount(struct mount *mp, const char *path, void *data,
    struct nameidata *ndp, struct proc *p)
{
	struct gefs_args *args = data;
	struct vnode *devvp;
	char fspec[MNAMELEN];
	char fname[MNAMELEN];
	struct partinfo pi;
	Blk *sb0, *sb1;
	int err;
	Mount *dump;
	Arena *a;
	int i, e;
	vlong eb;

	dump = NULL;
	printf("mounting %s\n", path);
	if (mp->mnt_flag & MNT_UPDATE) {
		printf("no updates allowed\n");
		return ENODEV;
	}
	if(fs != nil){
		printf("FIXME: only one gefs at a time");
		return ENODEV;
	}

	if((fs = emalloc(sizeof(Gefs), 1)) == nil)
		return ENOMEM;

	if((e = copyinstr(args->fspec, fspec, sizeof(fspec), NULL)) != 0)
		goto error;
	printf("gefs_mount: fspec=%s, path=%s\n", fspec, path);
	if (disk_map(fspec, fname, sizeof(fname), DM_OPENBLCK) == -1)
		bcopy(fspec, fname, sizeof(fname));
	NDINIT(ndp, LOOKUP, FOLLOW, UIO_SYSSPACE, fname, p);
	if ((e = namei(ndp)) != 0){
		goto error;
	}
	devvp = ndp->ni_vp;
	if (devvp->v_type != VBLK) {
		e = ENOTBLK;
		goto error;
	}
	if (major(devvp->v_rdev) >= nblkdev) {
		e = ENXIO;
		goto error;
	}
	if((e = VOP_OPEN(devvp, FREAD|FWRITE, FSCRED, p)) != 0)
		goto error;
  	if((e = VOP_IOCTL(devvp, DIOCGPART, (caddr_t)&pi, FREAD, NOCRED, curproc)) != 0){
		goto error1;
	}
	eb = DL_GETPSIZE(pi.part) * pi.disklab->d_secsize;
	eb = eb - (eb%Blksz) - Blksz;

	if((dump = malloc(sizeof(Mount), M_TEMP, M_WAITOK|M_ZERO)) == NULL)
		return ENOMEM;
	rw_init(&dump->lk, IPL_NONE);
	rw_init(&dump->dtablk, IPL_NONE);

	fs->dev = devvp;

	rw_init(&fs->bpinlk, IPL_NONE);
	rw_init(&fs->synclk, IPL_NONE);
	rw_init(&fs->mountlk, IPL_NONE);
	rw_init(&fs->mutlk, IPL_NONE);
	rw_init(&fs->bfreelk, IPL_NONE);
	rw_init(&fs->quitlk, IPL_NONE);

	fs->snapmnt = dump;
	fs->narena = 1;
	fs->dropdl.hd = Zb;
	fs->dropdl.tl = Zb;
	fs->sb0 = (Bptr){Blksz, -1, -1};
	fs->sb1 = (Bptr){eb, -1, -1};
	sb0 = gefs_getblk(fs->sb0, GBnochk, &err);
	sb1 = gefs_getblk(fs->sb1, GBnochk, &err);
	if(sb0 == NULL || sb1 == NULL){
		e = EINVAL;
		goto error2;
	}
	/*
	 * To reserve room for dislabels, GEFS on OpenBSD
	 * starts on block 1. GEFS on 9front doesn't need
	 * to reserve this space, so it starts on block 0.
	 * Try both so we can mount disks from both.
	 */
	if(memcmp(sb0->data, Version, 8) != 0){
		gefs_dropblk(sb0);
		fs->sb0.addr -= Blksz;
		sb0 = gefs_getblk(fs->sb0, GBnochk, &err);
		if(sb0 == NULL){
			e = EINVAL;
			goto error2;
		}
 	}
	if(memcmp(sb0->data, Version, 8) != 0 ||
	    memcmp(sb1->data, Version, 8) != 0){
		printf("unknown file system version %.8s %.8s", sb0->data, sb1->data);
		e = EINVAL;
		goto error2;
	}
	if(gefs_unpacksb(fs, sb0->data, Blksz) == -1 &&
	    gefs_unpacksb(fs, sb1->data, Blksz) == -1){
		printf("both superblocks failed to load\n");
		e = EINVAL;
		goto error2;
	}

	snprintf(dump->name, sizeof(dump->name), "dump");
	dump->ref = 1;
	dump->gen = -1;
	dump->root = &fs->snap;

	if((fs->arenas = emalloc(fs->narena * sizeof(Arena), 1)) == nil){
		e = ENOMEM;
		goto error2;
	}
	for(i = 0; i < fs->narena; i++){
		a = &fs->arenas[i];
		if(gefs_loadarena(a, fs->arenabp[i]) != 0){
			e = EIO;
			goto error2;
		}
		a->reserve = a->size / 1024;
		if(a->reserve < 512*KiB)
			a->reserve = 512*KiB;
		if(a->reserve > 8*MiB)
			a->reserve = 8*MiB;
	}
	for(i = 0; i < fs->narena; i++){
		Arange *fmax;

		Arange *fr;

		a = &fs->arenas[i];
		gefs_loadlog(a, a->loghd);
		/* XXX bringup */
		fmax = (Arange*)avlmax(a->free);
		printf("\tarena %d: loghd %llx nlog %lld size %lld used %lld freetop %llx snaproot %llx\n",
		    i, a->loghd.addr, a->nlog, a->size, a->used,
		    fmax ? fmax->off : -1, fs->snap.bp.addr);
		/* XXX bringup: dump the top of the free set so we can see
		 * whether live metadata blocks (7ff..) are wrongly free */
		for(fr = (Arange*)avlmax(a->free); fr != nil; fr = (Arange*)avlprev(&fr->avl))
			printf("\t\tfree %llx+%llx\n", fr->off, fr->len);
	}
	fs->dlcmax = 128;
	fs->dlcache = malloc(fs->dlcmax*sizeof(Dlist*), M_TEMP, M_WAITOK|M_ZERO);
	fs->admchan = gefs_mkchan(32);
	kthread_create(gefs_sweep, fs->admchan, NULL, "gefs-sweep");

	printf("load %s:\n", path);
	printf("\tsnaptree:\t%llx\n", fs->snap.bp.addr);
	printf("\tnarenas:\t%d\n", fs->narena);
	printf("\tfeatures:\t%lld\n", fs->flag);
	printf("\tnextqid:\t%lld\n", fs->nextqid);
	printf("\tlastqgen:\t%lld\n", agetv(&fs->qgen));
	printf("\tnextgen:\t%lld\n", fs->nextgen);
	printf("\tblocksize:\t%lld\n", (vlong)Blksz);

	mp->mnt_data = (void *)fs;
	mp->mnt_flag |= MNT_LOCAL;
	mp->mnt_stat.f_iosize = Blksz;
	strlcpy(mp->mnt_stat.f_mntonname, path,
	    sizeof(mp->mnt_stat.f_mntonname));
	strlcpy(mp->mnt_stat.f_mntfromname, fspec,
	    sizeof(mp->mnt_stat.f_mntfromname));
	gefs_dropblk(sb0);
	gefs_dropblk(sb1);

	return 0;

error2:
	gefs_dropblk(sb0);
	gefs_dropblk(sb1);
	free(fs->dlcache, M_TEMP, fs->dlcmax*sizeof(Dlist*));
	free(fs->arenas, M_TEMP, fs->narena*sizeof(Arena));
	free(dump, M_TEMP, sizeof(Mount));
	free(fs, M_TEMP, sizeof(Gefs));
error1:
	VOP_CLOSE(devvp, FREAD, NOCRED, curproc);
error:
	return e;
}

int
gefs_unmount(struct mount *mp, int mntflags, struct proc *p)
{
	Amsg *am;
	int flags = 0;
	int e;

	printf("gefs_unmount\n");
	if (mntflags & MNT_FORCE)
		flags |= FORCECLOSE;

	am = malloc(sizeof(Amsg), M_TEMP, M_WAITOK|M_ZERO);
	am->op = AOhalt;
	rw_enter(&fs->quitlk, RW_WRITE);
	fs->quitrz = -1;
	gefs_chsend(fs->admchan, am);
	while(fs->quitrz == -1)
		rwsleep(&fs->quitrz, &fs->quitlk, IPL_NONE, "gefsquit", 0);
	rw_exit(&fs->quitlk);
	if ((e = fs->quitrz) != 0)
		return e;
	if ((e = vflush(mp, NULL, flags)) != 0)
		return e;

	VOP_CLOSE(fs->dev, FREAD|FWRITE, NOCRED, p);
	vrele(fs->dev);

	free(fs->arenas, M_TEMP, fs->narena * sizeof(Arena));
	free(fs, M_TEMP, sizeof(Gefs));
	fs = nil;
	mp->mnt_data = NULL;

	return 0;
}

int
gefs_statfs(struct mount *mp, struct statfs *sbp, struct proc *p)
{
	printf("gefs_statfs\n");
	sbp->f_bsize = Blksz;
	sbp->f_iosize = Blksz;
	sbp->f_blocks = 0;
	sbp->f_bfree = 0;
	sbp->f_bavail = 0;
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
