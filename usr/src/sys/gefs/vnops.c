#include <sys/param.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/kernel.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <sys/rwlock.h>
#include <sys/mount.h>
#include <sys/malloc.h>
#include <sys/pool.h>
#include <sys/specdev.h>
#include <sys/stat.h>
#include <sys/fcntl.h>
#include <sys/lockf.h>
#include <sys/dirent.h>
#include <miscfs/fifofs/fifo.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_vnode.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

const char zeroblock[Blksz];

const struct vops gefs_vops;
const struct vops gefs_devops;
#ifdef FIFO
const struct vops gefs_fifoops;
#endif
int gefs_read1(struct vnode *vp, struct uio *uio);

/*
 * The tree of mnt, to change it; caller holds fs->mutlk. A tree that another
 * snapshot also names (gefs snap) or that a fork came from must not change
 * any more: move to a new generation first. Also when nothing was written
 * since the last sync: gefs_updatesnap() keeps a clean tree, and a mount of
 * the snapshot shares it in memory (gefs_opentree()), so it would see what we
 * write now, and still have it after we moved on.
 */
static Tree*
gefs_mutroot(Mount *mnt)
{
	Tree *r;

	r = agetp(&mnt->root);
	if(r->nlbl != 1 || r->nref != 0) {
		r->dirty = 1;
		r = gefs_updatesnap(mnt->fs, r, mnt->name, mnt->flag);
		atomic_swap_ptr(&mnt->root, r);
	}
	return r;
}

int
gefs_upsert(Mount *mnt, Msg *m, int nm)
{
	Tree *r;

	if(!(mnt->flag & Lmut))
		return EROFS;
	r = gefs_mutroot(mnt);
	return gefs_btupsert(mnt->fs, r, m, nm);
}

int
gefs_push(Mount *mnt, Key *cur, char *kbuf, int *err)
{
	Tree *r;

	*err = EROFS;
	if(!(mnt->flag & Lmut) || atomic_load_int(&mnt->fs->rdonly))
		return 0;
	r = gefs_mutroot(mnt);
	return gefs_btpush(mnt->fs, r, cur, kbuf, err);
}

/*
 * Called before an operation changes anything, without locks. Returns
 * ENOSPC if the file system is too full for it. What adds to the file
 * system (grow) has to leave the reserve alone; the rest, above all
 * deleting, may use most of it.
 *
 * Blocks are only free again after a sync, so before giving up, wait
 * for the deletes that are under way, and for a sync.
 */
static int
gefs_admit(Gefs *fs, int grow, vlong need)
{
	int num, den;

	num = 1;
	den = grow ? 1 : 2;
	if(!gefs_lowspace(fs, need, num, den) || atomic_load_int(&fs->rdonly))
		return 0;
	if(gefs_syncwait(fs) != 0)
		return EROFS;
	/* need was a guess; the allocator knows if there is room */
	if(!grow)
		den = 4;
	return gefs_lowspace(fs, 0, num, den) ? ENOSPC : 0;
}

//
//static int
//mode2bits(int req)
//{
//	int m;
//
//	m = 0;
//	switch(req&0xf){
//	case UIO_READ:	m = 04;	break;
//	case UIO_WRITE:	m = 02;	break;
//	case UIO_RDWR:	m = 06;	break;
//	case UIO_EXEC:	m = 05;	break;
//	}
//	if(req&UIO_TRUNC)
//		m |= 02;
//	return m;
//}
//

int
groupleader(int u, int g)
{
	return 1;
}
int
ingroup(int u, int g)
{
	return 1;
}

int
gefs_permok(struct vnode *vn, ulong fmode, int fuid, int fgid, int m)
{
	return 0;
#ifdef NOTYET
	/* uid none gets only other permissions */
	if(f->permit)
		return 0;
	if(f->uid != noneid){
		if(f->uid == fuid)
			if((m & (fmode>>6)) == m)
				return 0;
		if(ingroup(f->uid, fgid))
			if((m & (fmode>>3)) == m)
				return 0;
	}
	if((m & fmode) == m){
		if((fmode & DMDIR) && (m == DMEXEC))
			return 0;
		if(!ingroup(f->uid, nogroupid))
			return 0;
	}
	return -1;
#endif
}

Dent*
gefs_getdent(Mount *mnt, vlong pqid, Xdir *d)
{
	Dent *de;
	char *e;
	u32int h;

	h = gefs_ihash(d->qid.path) % Ndtab;
	rw_enter(&mnt->dtablk, RW_WRITE);
	for(de = mnt->dtab[h]; de != nil; de = de->next){
		if(de->d.qid.path == d->qid.path){
			atomic_inc_int(&de->ref);
			goto Out;
		}
	}
	de = malloc(sizeof(Dent), M_TEMP, M_NOWAIT | M_ZERO);
	if(de == nil){
		rw_exit(&mnt->dtablk);
		return nil;
	}
	de->d = *d;
	de->fs = mnt->fs;
	de->ref = 1;
	de->up = pqid;
	e = packdkey(de->buf, sizeof(de->buf), pqid, d->name, strlen(d->name));
	de->k.k = de->buf;
	de->k.nk = e - de->buf;
	de->mk = de->k;		/* not linked: metadata lives in the name entry */
	de->nlink = 1;
	de->d.name = de->buf + 11;
	de->next = mnt->dtab[h];
	rw_init(&de->lk, IPL_NONE);
	rw_init(&de->vlk, "gefsvp");
	mtx_init(&de->maplk, IPL_NONE);
	mtx_init(&de->sublk, IPL_NONE);
	mtx_init(&de->uiolk, IPL_NONE);
	RBT_INIT(Wbtree, &de->wblk);
	mnt->dtab[h] = de;
Out:
	rw_exit(&mnt->dtablk);
	return de;
}

/* The Dent of that file with a new reference, if there is one. */
Dent*
gefs_finddent(Mount *mnt, uvlong qid)
{
	Dent *de;
	u32int h;

	h = gefs_ihash(qid) % Ndtab;
	rw_enter(&mnt->dtablk, RW_WRITE);
	for(de = mnt->dtab[h]; de != nil; de = de->next){
		if(de->d.qid.path == qid){
			atomic_inc_int(&de->ref);
			break;
		}
	}
	rw_exit(&mnt->dtablk);
	return de;
}

/*
 * The name cache of the VFS. File systems that lock their vnodes can look a
 * name up and then cache it; here it may be gone or new before that. So:
 *
 *	change a name: change the tree, nname++, drop it from the cache
 *	look it up: read nname, read the tree, cache it, read nname again,
 *	    and drop it if nname has changed
 *
 * If both do it at once, then either the lookup sees the new nname, or it
 * has cached the name before the other one drops it.
 *
 * gefs_namechg() is for the one who changed it, with fs->mutlk held.
 */
static void
gefs_uncache(struct vnode *dvp, char *name, long len)
{
	struct componentname cn;
	struct vnode *vp;

	/* without MAKEENTRY this deletes the entry, and finds nothing */
	memset(&cn, 0, sizeof(cn));
	cn.cn_nameiop = LOOKUP;
	cn.cn_nameptr = name;
	cn.cn_namelen = len;
	cache_lookup(dvp, &vp, &cn);
}

/*
 * The same, or with name NULL cache_purge(), in each mount of the snapshot:
 * each has its own vnode of the directory, and its own entries. These do not
 * sleep, so vlk can be held for them.
 */
static void
gefs_uncacheall(Dent *dde, char *name, long len)
{
	Dvp *dv;

	rw_enter(&dde->vlk, RW_READ);
	for(dv = dde->vps; dv != NULL; dv = dv->next){
		if(name == NULL)
			cache_purge(dv->vp);
		else
			gefs_uncache(dv->vp, name, len);
	}
	rw_exit(&dde->vlk);
}

static void
gefs_namechg(Mount *mnt, struct vnode *dvp, struct componentname *cnp)
{
	membar_producer();
	atomic_add_int_nv(&mnt->nname, 1);
	gefs_uncacheall(dvp->v_data, cnp->cn_nameptr, cnp->cn_namelen);
}

/* vp NULL: there is no such name. nname is from before the tree was read. */
static void
gefs_cachename(Mount *mnt, int nname, struct vnode *dvp, struct vnode *vp,
    struct componentname *cnp)
{
	if(atomic_load_int(&mnt->nname) != nname)
		return;
	cache_enter(dvp, vp, cnp);		/* may sleep */
	membar_consumer();
	if(atomic_load_int(&mnt->nname) != nname)
		gefs_uncache(dvp, cnp->cn_nameptr, cnp->cn_namelen);
}

void
gefs_clunkdent(Mount *mnt, Dent *de)
{
	Dent *e, **pe;
	u32int h;

	if(de == nil)
		return;
	h = gefs_ihash(de->d.qid.path) % Ndtab;
	rw_enter(&mnt->dtablk, RW_WRITE);
	if(atomic_dec_int_nv(&de->ref) != 0){
		rw_exit(&mnt->dtablk);
		return;
	}
	pe = &mnt->dtab[h];
	for(e = mnt->dtab[h]; e != nil; e = e->next){
		if(e == de){
			*pe = e->next;
			break;
		}
		pe = &e->next;
	}
	if(de->used)
		atomic_add_int_nv(&mnt->nforget, 1);
	rw_exit(&mnt->dtablk);
	KASSERT(!de->wqueued && RBT_EMPTY(Wbtree, &de->wblk));
	lf_purgelocks(&de->lockf);
	free(de->dcur, M_TEMP, Ndcur*sizeof(Dcur));
	gefs_bcdrop(de);
	free(de->map, M_TEMP, de->nmap * sizeof(Dmap));
	free(de, M_TEMP, sizeof(Dent));
}

/*
 * st_dev of the files of a snapshot. main has the disk's, as on ffs:
 * installboot finds the disk by it. Every other snapshot needs one of
 * its own: its files have the same inode numbers as in main, and with
 * the same st_dev too, cp(1) refuses to copy an old file back from a
 * snapshot ("identical") and diff(1) and others take two versions for
 * one file. Mounts of one snapshot share the number: they do have the
 * same files. The others get a number no disk has: a major past the
 * block devices, as vfs_getnewfsid() gives, and a minor made from the
 * disk and the name, so that it is the same at the next mount.
 * Called with fs->mountlk held, or before fs is in use.
 */
dev_t
gefs_snapdev(Gefs *fs, char *name)
{
	struct vfsconf *vfc;
	uint32_t h;
	fsid_t fsid;
	Mount *m;
	dev_t d;
	int i, used;

	if(strcmp(name, "main") == 0)
		return fs->dev->v_rdev;
	vfc = vfs_byname(MOUNT_GEFS);
	h = 2166136261U;
	for(i = 0; i < sizeof(dev_t); i++)
		h = (h ^ ((fs->dev->v_rdev >> (8*i)) & 0xff)) * 16777619U;
	for(i = 0; name[i] != 0; i++)
		h = (h ^ (uchar)name[i]) * 16777619U;
	h ^= h >> 24;
	for(i = 0; ; i++, h++){
		/* 23 bits: dev_t is signed, and -1 is NODEV */
		d = makedev(nblkdev + (vfc != NULL ? vfc->vfc_typenum : 0),
		    h & 0x7fffff);
		used = (fs->snapmnt != NULL && fs->snapmnt->dev == d);
		for(m = agetp(&fs->mounts); m != nil; m = m->next)
			if(m->dev == d)
				used = 1;
		fsid.val[0] = d;
		fsid.val[1] = vfc != NULL ? vfc->vfc_typenum : 0;
		if(vfs_getvfs(&fsid) != NULL)
			used = 1;
		if(!used || i == 1000)
			return d;
	}
}

Mount*
gefs_getmount(Gefs *fs, char *name)
{
	Mount *mnt, *hd;
	Tree *t;
	int flg;

	if(strcmp(name, "dump") == 0){
		atomic_add_int_nv(&fs->snapmnt->ref, 1);
		return fs->snapmnt;
	}

	rw_enter(&fs->mountlk, RW_WRITE);
	hd = agetp(&fs->mounts);
	for(mnt = hd; mnt != nil; mnt = mnt->next){
		if(strcmp(name, mnt->name) == 0){
			atomic_add_int_nv(&mnt->ref, 1);
			rw_exit(&fs->mountlk);
			return mnt;
		}
	}
	if((mnt = malloc(sizeof(*mnt), M_TEMP, M_WAITOK|M_ZERO)) == NULL){
		rw_exit(&fs->mountlk);
		return NULL;
	}
	rw_init(&mnt->lk, IPL_NONE);
	rw_init(&mnt->dtablk, IPL_NONE);
	atomic_swap_uint(&mnt->ref, 1);
	snprintf(mnt->name, sizeof(mnt->name), "%s", name);
	gefs_epochstart(fs);
	t = gefs_opensnap(fs, name, &flg);
	gefs_epochend(fs);
	if(t == nil){
		rw_exit(&fs->mountlk);
		free(mnt, M_TEMP, sizeof(*mnt));
		return NULL;
	}
	atomic_add_int(&fs->ref, 1);
	atomic_swap_ptr(&mnt->root, t);
	mnt->flag = flg;
	mnt->next = hd;
	mnt->fs = fs;
	mnt->dev = gefs_snapdev(fs, name);
	
//	loadautos(mnt);

	atomic_swap_ptr(&fs->mounts, mnt);
	rw_exit(&fs->mountlk);
	return mnt;
}

int
gefs_clunkmount(Mount *mnt)
{
	Mount *p, **pp;
	int lastmnt;
	Gefs *fs;

	if(mnt == nil)
		return 0;
	lastmnt = 0;
	fs = mnt->fs;
	rw_enter(&fs->mountlk, RW_WRITE);
	if(atomic_add_int_nv(&mnt->ref, -1) == 0){
		if (atomic_add_int_nv(&fs->ref, -1) == 0)
			lastmnt = 1;
		pp = nil;
		for(p = agetp(&fs->mounts); p != nil; p = p->next){
			if(p == mnt)
				break;
			pp = &p->next;
		}
		assert(p != nil);
		if(pp == nil)
			atomic_swap_ptr(&fs->mounts, p->next);
		else
			*pp = p->next;
		gefs_limbo(fs, DFmnt, (Limbo*)p);
	}
	rw_exit(&fs->mountlk);
	return lastmnt;
}

void
dkey(Key *k, vlong up, char *name, int nname, char *buf, int nbuf)
{
	char *p;

	p = packdkey(buf, nbuf, up, name, nname);
	k->k = buf;
	k->nk = p - buf;
}

int
gefs_findparent(Gefs *fs, Tree *t, vlong up, vlong *qpath, char **name, char *buf, int nbuf)
{
	char *p, kbuf[Keymax];
	Kvp kv;
	Key k;

	p = packsuper(kbuf, sizeof(kbuf), up);
	k.k = kbuf;
	k.nk = p - kbuf;
	if(gefs_btlookup(fs, t, &k, &kv, buf, nbuf) != 0)
		return ENOENT;
	*name = unpackdkey(kv.v.v, kv.v.nv, qpath);
	return 0;
}

/*
 * If de names a hard-linked file, load the shared metadata (Kino)
 * and the link count (Khref) into it. Caller holds de->lk for writing.
 */
int
gefs_loadino(Gefs *fs, Tree *t, Dent *de)
{
	char *p, kbuf[9], vbuf[Kvmax];
	Kvp kv;
	Key k;

	if(!(de->d.flag & GEFS_FREFCNT))
		return 0;			/* not linked: nothing to do */

	/* metadata key: this is the snippet you asked about */
	p = packino(de->mkbuf, sizeof(de->mkbuf), de->d.qid.path);
	de->mk.k = de->mkbuf;
	de->mk.nk = p - de->mkbuf;

	/* it was in use, and what we have is newer than the tree */
	if(de->wstat)
		return 0;

	if(gefs_btlookup(fs, t, &de->mk, &kv, vbuf, sizeof(vbuf)) != 0)
		return EIO;			/* flag set but no Kino: corrupt */
	unpackdval(kv.v.v, kv.v.nv, &de->d);	/* Kino key has no name */
	de->d.name = de->buf + 11;

	/* link count */
	kbuf[0] = Khref;
	PACK64(kbuf+1, de->d.qid.path);
	k.k = kbuf;
	k.nk = 9;
	if(gefs_btlookup(fs, t, &k, &kv, vbuf, sizeof(vbuf)) != 0)
		return EIO;
	de->nlink = UNPACK64(kv.v.v);
	return 0;
}

int
gefs_vget(struct mount *mp, ino_t ino, struct vnode **vpp)
{
	/*
	 * Not supported: gefs finds files by name, not by number, and
	 * a vnode with no Dent behind it would crash its first user.
	 * Internally, vnodes come from gefs_dent2vp().
	 */
	*vpp = NULL;
	return EOPNOTSUPP;
}

/*
 * Return de's vnode in mp, referenced and locked, creating it on first
 * use.  Each file must have exactly one vnode at a time in a mount:
 * unveil, the name cache, UVM and rename all compare vnode pointers.
 * A snapshot mounted in two places has two vnodes for each file, like a
 * file seen through mount_null: each must say which mount it is in, or
 * umount and vflush would take the wrong one.  gefs_eachvp() reaches
 * all of them.
 *
 * Consumes the caller's reference on de, whatever the outcome:
 * a vnode holds exactly one, which gefs_reclaim() drops.
 * (Same scheme as tmpfs_vnode_get.)
 */
int
gefs_dent2vp(struct mount *mp, Mount *mnt, Dent *de, struct vnode **vpp)
{
	struct vnode *vp, *nvp;
	Dvp *dv, *ndv;
	int err;

	*vpp = NULL;
	nvp = NULL;
	ndv = NULL;
	rw_enter(&de->vlk, RW_WRITE);
	for(;;){
		for(dv = de->vps; dv != NULL; dv = dv->next)
			if(dv->vp->v_mount == mp)
				break;
		if(dv != NULL){
			vp = dv->vp;
			rw_exit(&de->vlk);
			err = vget(vp, LK_EXCLUSIVE);
			if(err == 0 && vp->v_data == de){
				gefs_clunkdent(mnt, de);	/* vp already holds one */
				*vpp = vp;
				goto Done;
			}
			if(err == 0)
				vput(vp);	/* recycled for another file meanwhile */
			else if(err != ENOENT){
				gefs_clunkdent(mnt, de);
				goto Done;
			}
			/* being reclaimed: gefs_reclaim() takes it off; look again */
			rw_enter(&de->vlk, RW_WRITE);
			continue;
		}
		if(nvp != NULL)
			break;
		/*
		 * Not with vlk held: getnewvnode() may recycle the vnode of de
		 * in another mount, and gefs_reclaim() of that one takes vlk.
		 * Someone else may make ours meanwhile, so look again after.
		 */
		rw_exit(&de->vlk);
		if((err = getnewvnode(VT_GEFS, mp, &gefs_vops, &nvp)) != 0){
			nvp = NULL;
			gefs_clunkdent(mnt, de);
			goto Done;
		}
		ndv = malloc(sizeof(Dvp), M_TEMP, M_WAITOK|M_ZERO);
		rw_enter(&de->vlk, RW_WRITE);
	}

	vp = nvp;
	nvp = NULL;
	vp->v_data = de;
	if(de->d.qid.type & GEFS_QTDIR)
		vp->v_type = VDIR;
	else if(de->d.flag & GEFS_FSYMLINK)
		vp->v_type = VLNK;
	else if(de->d.flag & GEFS_FDEVNOD)
		gefs_devinit(&vp, de);	/* may switch to an existing alias */
	else
		vp->v_type = VREG;
	if(de->up == -1)
		vp->v_flag |= VROOT;
	ndv->vp = vp;
	ndv->next = de->vps;
	de->vps = ndv;
	ndv = NULL;
	membar_producer();	/* see gefs_eachvp() */
	de->nvp++;
	de->used = 1;
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	rw_exit(&de->vlk);
	*vpp = vp;
	err = 0;
Done:
	if(nvp != NULL){
		/* not needed after all; gefs_inactive/gefs_reclaim see no Dent */
		nvp->v_type = VBAD;
		vrele(nvp);
	}
	free(ndv, M_TEMP, sizeof(Dvp));
	return err;
}

/*
 * Call fn on each vnode of de (one per mount the file is used in). vp is
 * one of them that the caller holds, or NULL. fn may sleep and come back
 * here (uvm writes changed pages), so no lock is held while it runs: each
 * vnode is referenced instead. Vnodes being cleaned out are skipped.
 */
void
gefs_eachvp(Dent *de, struct vnode *vp, void (*fn)(struct vnode*, void*),
    void *arg)
{
	struct vnode **v;
	Dvp *dv;
	int i, n, max;

	/*
	 * Nearly always the only one. A vnode made later does not count:
	 * nvp goes up before it is used, so it sees what we changed.
	 */
	if(vp != NULL && atomic_load_int(&de->nvp) <= 1){
		membar_consumer();
		fn(vp, arg);
		return;
	}
	rw_enter(&de->vlk, RW_READ);
	max = de->nvp;
	n = 0;
	v = NULL;
	if(max > 0){
		v = mallocarray(max, sizeof(*v), M_TEMP, M_WAITOK);
		/* vlk keeps them from gefs_reclaim(); the vget()s, after */
		for(dv = de->vps; dv != NULL && n < max; dv = dv->next)
			if(vget(dv->vp, LK_NOWAIT) == 0)
				v[n++] = dv->vp;
	}
	rw_exit(&de->vlk);
	for(i = 0; i < n; i++)
		fn(v[i], arg);
	for(i = 0; i < n; i++)
		vrele(v[i]);
	free(v, M_TEMP, max * sizeof(*v));
}

void
gefs_devinit(struct vnode **vpp, Dent *de)
{
	struct vnode *vp, *nvp;

	vp = *vpp;
	vp->v_type = gefs_d2v(de->d.devt);
	switch(vp->v_type){
	case VCHR:
	case VBLK:
		if ((nvp = checkalias(vp, de->d.rdev, vp->v_mount)) != NULL) {
			/*
			 * Discard unneeded vnode, but save its inode.
			 * Note that the lock is carried over in the inode
			 * to the replacement vnode.
			 */
			nvp->v_data = vp->v_data;
			vp->v_data = NULL;
			vp->v_op = &spec_vops;
#ifdef VFSLCKDEBUG
			vp->v_flag &= ~VLOCKSWORK;
#endif
			vrele(vp);
			vgone(vp);
			/*
			 * Reinitialize aliased inode.
			 */
			vp = nvp;
		}
		vp->v_op = &gefs_devops;
		break;
	case VFIFO:
#ifdef FIFO
		vp->v_op = &gefs_fifoops;
#endif
		/* without FIFO (ramdisk kernels) it can only be stat'ed or removed */
		break;
	default:
		break;
	}
	*vpp = vp;
}


int
gefs_lookup(void *v)
{
	char kbuf[Maxent], kvbuf[Kvmax], *name;
	struct vop_lookup_args *ap = v;
	ulong dmode;
	int duid, nremove, nforget, nchange, docache;
	struct vnode *dvp = ap->a_dvp;
	struct vnode **vpp = ap->a_vpp;
	struct componentname *cnp = ap->a_cnp;
	int nname, err;
	vlong qpath, up;
	Dent *dent;
	Gefs *fs;
	Mount *mnt;
	Tree *t;
	Xdir d;
	Kvp kv;
	Key k;
	Pstart(t0);

	*vpp = NULL;
	docache = 0;
	nchange = 0;
	mnt = dvp->v_mount->mnt_data;
	fs = mnt->fs;
	if(cnp->cn_namelen > Maxname)
		return ENAMETOOLONG;
	/* need search permission on the directory (as ufs_lookup) */
	if((err = VOP_ACCESS(dvp, VEXEC, cnp->cn_cred, curproc)) != 0)
		return err;
	/* not in an epoch: it may drop a vnode, and that wait for the sweeper */
	if((err = cache_lookup(dvp, vpp, cnp)) != -1){
		Pnote(PFnchit);
		Pend(PFlookup, t0);
		return err;
	}
	gefs_epochstart(fs);
Again:
	docache = 0;
	nchange = atomic_load_int(&mnt->nname);
	nremove = atomic_load_int(&mnt->nremove);
	nforget = atomic_load_int(&mnt->nforget);
	membar_consumer();
	t = agetp(&mnt->root);
	dent = dvp->v_data;
	rw_enter(&dent->lk, RW_READ);
	up = dent->up;
	qpath = dent->d.qid.path;
	d = dent->d;
	rw_exit(&dent->lk);
	dmode = d.mode;
	duid = d.uid;
	name = cnp->cn_nameptr;
	nname = cnp->cn_namelen;

//	if(fsaccess(o, d.mode, d.uid, d.gid, DMEXEC) != 0)
//		break;
	if(d.qid.path == Qdump){
//		if((mnt = gefs_getmount(name)) == NULL)
//			goto Out;
//		name = "";
//		qpath = -1ULL;
//		t = agetp(&mnt->root);
		err = EOPNOTSUPP;
		goto Out;
	}else if(nname == 1 && name[0] == '.'){
		*ap->a_vpp = ap->a_dvp;
		vref(ap->a_dvp);
		err = 0;
		goto Out;
	}
	if(cnp->cn_flags & ISDOTDOT){
//		if(up == -1 && o->fromdump){
//			mnt = fs->snapmnt;
//			filldumpdir(&d);
//			prev = -1ULL;
//			up = -1ULL;
//			r.wqid[i] = d.qid;
//			continue;
//		}
		err = gefs_findparent(fs, t, up, &qpath, &name, kbuf, sizeof(kbuf));
		if (err != 0)
			goto Out;
		dkey(&k, qpath, name, strlen(name), kbuf, sizeof(kbuf));
	}else{
		dkey(&k, qpath, name, nname, kbuf, sizeof(kbuf));
	}
	if((err = gefs_btlookup(fs, t, &k, &kv, kvbuf, sizeof(kvbuf))) != 0){
		if(err == ENOENT &&
		    (cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME) &&
		    (cnp->cn_flags & ISLASTCN)){
			if((err = VOP_ACCESS(dvp, VWRITE, cnp->cn_cred, curproc)) != 0)
				goto Out;
			cnp->cn_flags |= SAVENAME;
			err = EJUSTRETURN;
		}else if(err == ENOENT && !(cnp->cn_flags & ISDOTDOT))
			docache = 1;
		goto Out;
	}
	kv2dir(&kv, &d);
	/*
	 * Removing or renaming over an existing entry needs write
	 * permission on the directory; in a sticky directory (/tmp)
	 * only the file's owner, the directory's owner or root may.
	 * Rename's source is looked up as DELETE, its target as RENAME.
	 */
	if((cnp->cn_nameiop == DELETE || cnp->cn_nameiop == RENAME) &&
	    (cnp->cn_flags & ISLASTCN)){
		if((err = VOP_ACCESS(dvp, VWRITE, cnp->cn_cred, curproc)) != 0)
			goto Out;
		if((dmode & S_ISTXT) && cnp->cn_cred->cr_uid != 0 &&
		    cnp->cn_cred->cr_uid != duid &&
		    cnp->cn_cred->cr_uid != d.uid){
			err = EPERM;
			goto Out;
		}
	}
	if((dent = gefs_getdent(mnt, qpath, &d)) == NULL) {
		err = ENOENT;
		goto Out;
	}
//	f = gefs_dupfid(o);
//	rw_enter(&f->lk, RW_READ);
//	gefs_clunkdent(f->mnt, f->dent);
//	gefs_clunkdent(f->mnt, f->dir);
	/*
	 * If a file was deleted or renamed since we read the entry, the Dent
	 * may be a new one for a file that is no more. From here on, the
	 * one who deletes it has the same Dent as we, and sets gone. Look
	 * again then: another file may have taken the name.
	 *
	 * And if the Dent is new, but there was one before that is freed
	 * since, the file may have changed after we read the entry.
	 */
	if(atomic_load_int(&mnt->nremove) != nremove ||
	    (atomic_load_int(&dent->ref) == 1 &&
	    atomic_load_int(&mnt->nforget) != nforget)){
		gefs_clunkdent(mnt, dent);
		goto Again;
	}
	rw_enter(&dent->lk, RW_WRITE);
	if(dent->gone){
		rw_exit(&dent->lk);
		gefs_clunkdent(mnt, dent);
		goto Again;
	}
	err = gefs_loadino(fs, agetp(&mnt->root), dent);
	rw_exit(&dent->lk);
	if(err != 0){
		gefs_clunkdent(mnt, dent);
		goto Out;
	}
	if((err = gefs_dent2vp(dvp->v_mount, mnt, dent, vpp)) != 0)
		goto Out;	/* dent2vp dropped our reference */
	if(dent->gone){
		/* not in the epoch: this may have to wait for the sweeper */
		gefs_epochend(fs);
		vput(*vpp);
		*vpp = NULL;
		gefs_epochstart(fs);
		goto Again;
	}
	if(!(cnp->cn_flags&LOCKPARENT)||!(cnp->cn_flags&ISLASTCN))
		VOP_UNLOCK(dvp);
	/*
	 * remove/rmdir build the name key from cn_nameptr (links share
	 * the Dent, so dent->k may be another name). Without SAVENAME,
	 * namei frees the pathname buffer before VOP_REMOVE runs.
	 * gefs_remove/gefs_rmdir free it. Same as tmpfs_lookup.
	 */
	if(cnp->cn_nameiop == DELETE && (cnp->cn_flags & ISLASTCN))
		cnp->cn_flags |= SAVENAME;
	err = 0;
	docache = 1;
Out:
	gefs_epochend(fs);
	if(docache && (cnp->cn_flags & MAKEENTRY))
		gefs_cachename(mnt, nchange, dvp, *vpp, cnp);
	Pend(PFlookup, t0);
//	rw_exit(&o->lk);
	return err;
}

int
gefs_open(void *v)
{
	struct vop_open_args *ap = v;
	Dent *de = ap->a_vp->v_data;
	u_int fl;
#ifdef NOTYET
	char *p, *e, buf[Kvmax];
	int mbits;
	Tree *t;
	Fcall r;
	Xdir d;
	Kvp kv;
	Msg mb;

	mbits = mode2bits(m->mode);
	if((f = getfid(m->conn, m->fid)) == nil)
		error(Enofid);
	if(waserror()){
		putfid(f);
		nexterror();
	}
	if(m->mode & OTRUNC)
		truncwait(f->dent, id);
	t = agetp(&f->mnt->root);
	if((f->qpath & Qdump) != 0){
		filldumpdir(&d);
	}else{
		if(btlookup(t, &f->dent->k, &kv, buf, sizeof(buf)) != 0)
			error(Esrch);
		kv2dir(&kv, &d);
	}
	wlock(f->dent);
	if(waserror()){
		wunlock(f->dent);
		nexterror();
	}
	if(f->dent->gone)
		error(Ephase);
	if((f->dent->qid.type & QTEXCL) && u(&f->dent->ref) != 1)
		error(Elocked);
	if((f->dent->qid.type & QTDIR) && (mbits & 0222) != 0)
		error(Eperm);
	if(m->mode & ORCLOSE){
		if(fsaccess(f, f->dmode, f->duid, f->dgid, DMWRITE) == -1)
			error(Eperm);
		if((e = candelete(f)) != nil)
			error(e);
	}
	if(fsaccess(f, d.mode, d.uid, d.gid, mbits) == -1)
		error(Eperm);
	f->dent->length = d.length;
	wunlock(f->dent);
	poperror();

	wlock(f);
	if(waserror()){
		wunlock(f);
		nexterror();
	}
	if(f->mode != -1)
		error(Einuse);
	if(m->mode & ORCLOSE){
		f->rclose = emalloc(sizeof(Amsg), 1);
		if(waserror()){
			free(f->rclose);
			f->rclose = nil;
			nexterror();
		}
	}
	if((m->mode & OTRUNC) && !(f->dent->mode & DMAPPEND)){
		wlock(f->dent);
		if(waserror()){
			wunlock(f->dent);
			freeamsg(*ao);
			*ao = nil;
			nexterror();
		}
		*ao = emalloc(sizeof(Amsg), 1);
		f->dent->trunc = 1;
		atomic_add_int_nv(&f->dent->ref, 1);
		atomic_add_int_nv(&f->mnt->ref, 1);
		(*ao)->op = AOclear;
		(*ao)->mnt = f->mnt;
		(*ao)->qpath = f->qpath;
		(*ao)->off = 0;
		(*ao)->end = f->dent->length;
		(*ao)->dent = f->dent;

		f->dent->muid = f->uid;
		f->dent->qid.vers++;
		f->dent->length = 0;

		mb.op = Owstat;
		p = buf;
		p[0] = Owsize|Owmuid;	p += 1;
		PACK64(p, 0);		p += 8;
		PACK32(p, f->uid);	p += 4;
		mb.k = f->dent->k;
		mb.nk = f->dent->nk;
		mb.v = buf;
		mb.nv = p - buf;

		upsert(f->mnt, &mb, 1);
		wunlock(f->dent);
		poperror();
	}
	f->mode = mbits;
	if(m->mode & ORCLOSE)
		poperror();	/* free(f->rclose) */

	r.type = Ropen;
	r.qid = d.qid;
	r.iounit = f->iounit;

	wunlock(f);
	poperror();
	putfid(f);
	poperror();

	respond(m, &r);
#endif
	/* as ufs_open: an append-only file is opened for writing only to append */
	rw_enter(&de->lk, RW_READ);
	fl = gefs_vaflags(&de->d);
	rw_exit(&de->lk);
	if((fl & APPEND) && (ap->a_mode & (FWRITE|O_APPEND)) == FWRITE)
		return EPERM;
	return 0;
}

void
gefs_touch(Dent *de, Msg *msg, char *buf)
{
	struct timespec now;
	vlong t;

	/* a name was made or removed in de: its mtime changes, as on ffs */
	nanotime(&now);
	t = SEC_TO_NSEC(now.tv_sec) + now.tv_nsec;
	rw_enter(&de->lk, RW_WRITE);
	de->d.qid.vers++;
	de->d.mtime = t;
	buf[0] = Owmtime;
	PACK64(buf + 1, t);
	msg->op = Owstat;
	msg->p.k = de->k;
	msg->p.v.v = buf;
	msg->p.v.nv = Touchsz;
	rw_exit(&de->lk);
}

/*
 * gefs does not lock vnodes, so after namei() looked up a name, another
 * one may delete, rename or make a file of that name. To be called with
 * fs->mutlk, before changing it: returns 0 if the name still is that of
 * the file qid, or with qid -1, if there is none; otherwise ERESTART.
 * unlink can return that, to start again with a new lookup. rename and
 * open can't: for them it is not an error, or another one.
 */
static int
gefs_samename(Gefs *fs, Mount *mnt, Key *k, vlong qid)
{
	char *buf;
	vlong cur;
	Kvp kv;
	int err;

	cur = -1;
	buf = malloc(Kvmax, M_TEMP, M_WAITOK);
	if((err = gefs_btlookup(fs, agetp(&mnt->root), k, &kv, buf, Kvmax)) == 0)
		cur = UNPACK64(kv.v.v + 8);	/* after flag[8] */
	free(buf, M_TEMP, Kvmax);
	if(err != 0 && err != ENOENT)
		return err;
	return cur == qid ? 0 : ERESTART;
}

static void	subbegin(Dent*);
static void	gefs_uioenter(Dent*, struct uio*, Uioproc*);
static void	gefs_uioleave(Dent*, Uioproc*);
static void	subend(Dent*, int);

int
gefs_create1(struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp, struct vattr *vap,
    int qtype, uvlong flag, vlong len, int devt, dev_t rdev)
{
	char *p, buf[Kvmax], upkbuf[Keymax], upvbuf[Maxent], name[Keymax];
	char tbuf[Touchsz];
	struct timespec now;
	int nm, dgid, perm, err;
	Mount *mnt;
	Gefs *fs;
	Dent *de, *pde;
	Msg mb[3];
	Xdir d;
	Key k;

	perm = gefs_va2mode(vap->va_mode);
	if(vap->va_type == VDIR || (qtype & GEFS_QTDIR))
		perm |= GEFS_DMDIR;

	pde = dvp->v_data;
	mnt = dvp->v_mount->mnt_data;
	fs = mnt->fs;
//	rw_enter(&f->lk, RW_WRITE);
//	de = f->dent;
	rw_enter(&pde->lk, RW_READ);
	if(fs->nextqid >= Qdump){
		err = ENOSPC;
		goto error;
	}
	if(pde->gone){
		err = ENOENT;
		goto error;
	}
	if((pde->d.mode & GEFS_DMDIR) == 0){
		err = ENOTDIR;
		goto error;
	}
	dgid = pde->d.gid;
	rw_exit(&pde->lk);
	dkey(&k, pde->d.qid.path, cnp->cn_nameptr, cnp->cn_namelen,
	    upkbuf, sizeof(upkbuf));
	if((err = gefs_samename(fs, mnt, &k, -1)) != 0){
		if(err == ERESTART)
			err = EEXIST;
		goto ecreate;
	}

	nm = 0;
	d.qid.type = 0;
	d.flag = flag;
	if(perm & GEFS_DMDIR)
		d.qid.type |= GEFS_QTDIR;
	if(perm & GEFS_DMAPPEND)
		d.qid.type |= GEFS_QTAPPEND;
	if(perm & GEFS_DMEXCL)
		d.qid.type |= GEFS_QTEXCL;
	if(perm & GEFS_DMTMP)
		d.qid.type |= GEFS_QTTMP;
	nanotime(&now);
	d.qid.path = fs->nextqid++;
	d.qid.vers = 0;
	d.mode = perm;
	snprintf(name, sizeof(name), "%.*s", (int)cnp->cn_namelen, cnp->cn_nameptr);
	d.name = name;
	d.atime = SEC_TO_NSEC(now.tv_sec) + now.tv_nsec;
	d.mtime = d.atime;
	d.length = len;
	d.uid = cnp->cn_cred->cr_uid;
	d.gid = dgid;
	if((d.mode & S_ISGID) && !groupmember(d.gid, cnp->cn_cred) &&
	    suser_ucred(cnp->cn_cred) != 0)
		d.mode &= ~S_ISGID;
	d.muid = d.uid;
	d.devt = devt;
	d.rdev = rdev;

	mb[nm].op = Oinsert;
	dir2kv(pde->d.qid.path, &d, &mb[nm].p, buf, sizeof(buf));
	nm++;

	if(perm & GEFS_DMDIR){
		mb[nm].op = Oinsert;
		p = packsuper(upkbuf, sizeof(upkbuf), d.qid.path);
		mb[nm].p.k.k = upkbuf;
		mb[nm].p.k.nk = p - upkbuf;
		p = packdkey(upvbuf, sizeof(upvbuf), pde->d.qid.path, d.name, cnp->cn_namelen);
		mb[nm].p.v.v = upvbuf;
		mb[nm].p.v.nv = p - upvbuf;
		nm++;
	}
	gefs_touch(pde, &mb[nm++], tbuf);
	assert(nm <= nelem(mb));
	if(perm & GEFS_DMDIR)
		subbegin(pde);
	err = gefs_upsert(mnt, mb, nm);
	if(perm & GEFS_DMDIR)
		subend(pde, err == 0);
	if(err != 0)
		goto ecreate;
	gefs_namechg(mnt, dvp, cnp);

	*vpp = NULL;
	if ((de = gefs_getdent(mnt, pde->d.qid.path, &d)) == NULL) {
		err = ENOENT;
		goto ecreate;
	}
	if((err = gefs_dent2vp(dvp->v_mount, mnt, de, vpp)) != 0)
		goto ecreate;
//	n = gefs_dupfid(f);
//	n->pqpath = f->qpath;
//	n->qpath = d.qid.path;
//	n->dent = de;
//	n->duid = duid;
//	n->dgid = dgid;
//	n->dmode = dmode;

	if((cnp->cn_flags & SAVESTART) == 0)
		pool_put(&namei_pool, cnp->cn_pnbuf);
//	rw_exit(&f->lk);
	return 0;

error:
	rw_exit(&pde->lk);
ecreate:
//	rw_exit(&f->lk);
	/* our callers hold mutlk, and call gefs_epochclean() after that */
	return err;
}

int
gefs_writestr(struct vnode *vp, char *str, size_t len)
{
	char kbuf[Offksz], vbuf[Ptrsz];
	Blk *b;
	Tree *r;
	Msg m;
	Dent *dent;
	Mount *mnt;
	Gefs *fs;

	mnt = vp->v_mount->mnt_data;
	fs = mnt->fs;
	dent = vp->v_data;
	if(len+1 >= Blksz)
		return EINVAL;
	r = agetp(&mnt->root);
	if ((b = gefs_newdblk(mnt->fs, r, dent->d.qid.path, 0)) == NULL)
		return ENOSPC;
	m.op = Oinsert;
	m.p.k.k = kbuf;
	m.p.k.nk = Offksz;
	m.p.v.v = vbuf;
	m.p.v.nv = Ptrsz;
	m.p.k.k[0] = Kdat;
	PACK64(m.p.k.k+1, dent->d.qid.path);
	PACK64(m.p.k.k+9, 0ULL);
	memset(b->b->b_data, 0, Blksz);
	memcpy(b->b->b_data, str, len+1);
	gefs_enqueue(fs, b);
//	poperror();

	packbp(m.p.v.v, m.p.v.nv, &b->bp);
	gefs_dropblk(fs, b);
	return gefs_upsert(mnt, &m, 1);
}

/* The Dent of what has that name now. Caller holds fs->mutlk. */
static int
gefs_namedent(struct vnode *dvp, struct componentname *cnp, Dent **de)
{
	char *buf, kbuf[Maxent];
	Mount *mnt;
	Dent *pde;
	Gefs *fs;
	Xdir d;
	Kvp kv;
	Key k;
	int err;

	mnt = dvp->v_mount->mnt_data;
	fs = mnt->fs;
	pde = dvp->v_data;
	dkey(&k, pde->d.qid.path, cnp->cn_nameptr, cnp->cn_namelen,
	    kbuf, sizeof(kbuf));
	buf = malloc(Kvmax, M_TEMP, M_WAITOK);
	if((err = gefs_btlookup(fs, agetp(&mnt->root), &k, &kv, buf, Kvmax)) == 0){
		kv2dir(&kv, &d);
		if((*de = gefs_getdent(mnt, pde->d.qid.path, &d)) == NULL)
			err = ENOMEM;
		else{
			rw_enter(&(*de)->lk, RW_WRITE);
			err = gefs_loadino(fs, agetp(&mnt->root), *de);
			rw_exit(&(*de)->lk);
			if(err != 0){
				gefs_clunkdent(mnt, *de);
				*de = NULL;
			}
		}
	}
	free(buf, M_TEMP, Kvmax);
	return err;
}

int
gefs_create(void *v)
{
	struct vop_create_args *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct vnode **vpp = ap->a_vpp;
	struct componentname *cnp = ap->a_cnp;
	struct vattr *vap = ap->a_vap;
	Mount *mnt;
	Dent *de;
	Gefs *fs;
	int err;

	mnt = dvp->v_mount->mnt_data;
	fs = mnt->fs;
	if((err = gefs_admit(fs, 1, 0)) != 0){
		VOP_ABORTOP(dvp, cnp);
		return err;
	}
Again:
	de = NULL;
	rw_enter(&fs->mutlk, RW_WRITE);
	err = gefs_create1(dvp, vpp, cnp, vap, GEFS_QTFILE, 0, 0, 0, VNOVAL);
	/* another one made it since we looked, and that may be fine */
	if(err == EEXIST && !(vap->va_vaflags & VA_EXCLUSIVE))
		err = gefs_namedent(dvp, cnp, &de);
	rw_exit(&fs->mutlk);
	gefs_epochclean(fs);
	if(de != NULL){
		if((err = gefs_dent2vp(dvp->v_mount, mnt, de, vpp)) == 0){
			if(((Dent*)(*vpp)->v_data)->gone){
				vput(*vpp);
				*vpp = NULL;
				goto Again;
			}
			/* open() skips these checks for files it made */
			if((*vpp)->v_type == VDIR)
				err = EISDIR;
			else if((*vpp)->v_type != VREG)
				err = EEXIST;
			else
				err = VOP_ACCESS(*vpp, VREAD|VWRITE,
				    cnp->cn_cred, curproc);
			if(err != 0){
				vput(*vpp);
				*vpp = NULL;
			}
		}
		VOP_ABORTOP(dvp, cnp);
	}else if(err != 0)
		VOP_ABORTOP(dvp, cnp);
	return err;
}

int
gefs_mkdir(void *v)
{
	struct vop_mkdir_args *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct vnode **vpp = ap->a_vpp;
	struct componentname *cnp = ap->a_cnp;
	struct vattr *vap = ap->a_vap;
	Mount *mnt;
	Gefs *fs;
	int err;

	mnt = dvp->v_mount->mnt_data;
	fs = mnt->fs;
	if((err = gefs_admit(fs, 1, 0)) != 0){
		VOP_ABORTOP(dvp, cnp);
		vput(dvp);
		return err;
	}
	rw_enter(&fs->mutlk, RW_WRITE);
	err = gefs_create1(dvp, vpp, cnp, vap, GEFS_QTDIR, 0, 0, 0, VNOVAL);
	rw_exit(&fs->mutlk);
	if(err != 0)
		VOP_ABORTOP(dvp, cnp);
	gefs_epochclean(fs);
	vput(dvp);				/* new: VOP_MKDIR releases dvp */
	return err;
}

int
gefs_symlink(void *v)
{
	struct vop_symlink_args *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct vnode **vpp = ap->a_vpp;
	struct componentname *cnp = ap->a_cnp;
	struct vattr *vap = ap->a_vap;
	Mount *mnt;
	Gefs *fs;
	size_t len;
	int err;

	mnt = dvp->v_mount->mnt_data;
	fs = mnt->fs;
	len = strlen(ap->a_target);
	if((err = gefs_admit(fs, 1, Blksz)) != 0){
		VOP_ABORTOP(dvp, cnp);
		vput(dvp);
		return err;
	}
	rw_enter(&fs->mutlk, RW_WRITE);
	if((err = gefs_create1(dvp, vpp, cnp, vap, GEFS_QTFILE, GEFS_FSYMLINK, len, 0, VNOVAL)) == 0)
		err = gefs_writestr(*vpp, ap->a_target, len);
	else
		VOP_ABORTOP(dvp, cnp);
	rw_exit(&fs->mutlk);
	gefs_epochclean(fs);
	if(*vpp != NULL)
		vput(*vpp);
	vput(dvp);				/* new: VOP_SYMLINK releases dvp */
	return err;
}

int
gefs_mknod(void *v)
{
	struct vop_mknod_args *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct vattr *vap = ap->a_vap;
	struct vnode **vpp = ap->a_vpp;
	struct componentname *cnp = ap->a_cnp;
	Mount *mnt;
	Gefs *fs;
	int err;

	mnt = dvp->v_mount->mnt_data;
	fs = mnt->fs;
	if((err = gefs_admit(fs, 1, 0)) != 0){
		VOP_ABORTOP(dvp, cnp);
		return err;
	}
	rw_enter(&fs->mutlk, RW_WRITE);
	err = gefs_create1(dvp, vpp, cnp, vap, GEFS_QTFILE, GEFS_FDEVNOD, 0,
	    gefs_v2d(vap->va_type), vap->va_rdev);
	rw_exit(&fs->mutlk);
	if(err != 0)
		VOP_ABORTOP(dvp, cnp);
	gefs_epochclean(fs);
	if(*vpp != NULL)
		vput(*vpp);
	return err;
}

int
gefs_readlink(void *v)
{
	struct vop_readlink_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;

	return gefs_read1(vp, uio);
}

/*
 * Return 0 if the directory de has no entries, ENOTEMPTY if it has.
 * Caller holds fs->mutlk, so nothing can be added after the check.
 */
int
gefs_dirempty(Gefs *fs, Mount *mnt, Dent *de)
{
	char pfx[Dpfxsz];
	Scan *s;
	int n, err;

	s = malloc(sizeof(Scan), M_TEMP, M_WAITOK | M_ZERO);
	packdkey(pfx, sizeof(pfx), de->d.qid.path, nil, 0);
	gefs_btnewscan(s, pfx, sizeof(pfx));
	if((err = gefs_btenter(fs, agetp(&mnt->root), s)) == 0){
		n = gefs_btnext(fs, s, &s->kv, &err);
		gefs_btexit(fs, s);
		if(n != 0)
			err = ENOTEMPTY;
	}
	free(s, M_TEMP, sizeof(Scan));
	return err;
}

/* remember on disk that the data of qid still has to be freed */
static void
gefs_orphmsg(Msg *m, vlong qid, char *kbuf)
{
	m->op = Oinsert;
	gefs_orphkey(&m->p.k, qid, kbuf);
	m->p.v.v = "\1";
	m->p.v.nv = 1;
}

/*
 * The link count of a directory is 2 and one for each subdirectory, as
 * on ffs. gefs does not keep it on the disk: it is counted from the
 * names the first time it is asked for, and then kept while the Dent
 * is there. mkdir, rmdir and rename change it, and tell with subbegin()
 * before they change the tree and subend() after it. A count is kept
 * only when none of them started or ended meanwhile; that needs no
 * fs->mutlk here, which getattr could not take: it holds the vnode.
 * The count must be right. fts(3) stops looking for directories when
 * it has seen as many as it says (rm -r, find), so a low one would
 * keep them from some directories.
 */
static void
subbegin(Dent *de)
{
	mtx_enter(&de->sublk);
	de->nsubgen++;
	mtx_leave(&de->sublk);
}

static void
subend(Dent *de, int n)
{
	mtx_enter(&de->sublk);
	if(de->nsubok)
		de->nsub += n;
	de->nsubgen++;
	mtx_leave(&de->sublk);
}

static vlong
gefs_nsub(Gefs *fs, Mount *mnt, Dent *de)
{
	char pfx[Dpfxsz];
	vlong n;
	Scan *s;
	int gen, err;

	mtx_enter(&de->sublk);
	if(de->nsubok){
		n = de->nsub;
		mtx_leave(&de->sublk);
		return n;
	}
	gen = de->nsubgen;
	mtx_leave(&de->sublk);

	n = 0;
	s = malloc(sizeof(Scan), M_TEMP, M_WAITOK);
	packdkey(pfx, sizeof(pfx), de->d.qid.path, nil, 0);
	gefs_btnewscan(s, pfx, sizeof(pfx));
	s->ra = 1;
	err = gefs_btenter(fs, agetp(&mnt->root), s);
	while(err == 0 && gefs_btnext(fs, s, &s->kv, &err) != 0)
		if(UNPACK32(s->kv.v.v + 21) & GEFS_DMDIR)	/* mode */
			n++;
	if(s->path != nil)
		gefs_btexit(fs, s);
	free(s, M_TEMP, sizeof(Scan));
	if(err != 0)
		return 0;	/* 1 in all: "not known" */

	mtx_enter(&de->sublk);
	if(!de->nsubok && de->nsubgen == gen && (gen & 1) == 0){
		de->nsub = n;
		de->nsubok = 1;
	}
	mtx_leave(&de->sublk);
	return n;
}

/* The last name of de is deleted. Caller holds fs->mutlk and de->lk. */
static void
gefs_gone(Mount *mnt, Dent *de, int orphan)
{
	de->gone = 1;
	de->nlink = 0;
	de->orphan = orphan;
	membar_producer();
	atomic_add_int_nv(&mnt->nremove, 1);
}

/*
 * Tell uvm how long the file is now. This may sleep, and another one
 * change the length meanwhile: the last one to tell must be right.
 * Called without locks, uvm may need them to get its pages.
 */
static void
gefs_setsize1(struct vnode *vp, void *arg)
{
	Dent *de = arg;
	vlong n;

	if(vp->v_type != VREG)
		return;
	do{
		n = de->d.length;
		uvm_vnp_setsize(vp, n);
	}while(n != de->d.length);
}

/* in every mount that has a vnode of the file */
static void
gefs_setsize(struct vnode *vp, Dent *de)
{
	gefs_eachvp(de, vp, gefs_setsize1, de);
}

static void
gefs_uncache1(struct vnode *vp, void *arg)
{
	uvm_vnp_uncache(vp);
}

static void
gefs_vnpuncache(struct vnode *vp)
{
	gefs_eachvp(vp->v_data, vp, gefs_uncache1, NULL);
}

static void
gefs_shrink1(struct vnode *vp, void *arg)
{
	uvm_vnp_setsize(vp, *(vlong*)arg);
}


int
gefs_remove1(struct vnode *dvp, struct vnode *vp, struct componentname *cnp)
{
//	char *e;
	char *buf, nkbuf[Maxent], hkbuf[9], hvbuf[8], okbuf[9], tbuf[Touchsz];
	int nm, err, last, orphan;
	Msg mb[5];
	Mount *mnt;
	Gefs *fs;
	Dent *dent;
	Tree *t;
	Kvp kv;
	Key nk;		/* the name being removed (not dent->k: links share the Dent) */

	dent = vp->v_data;
	mnt = vp->v_mount->mnt_data;
	fs = mnt->fs;
	if((err = gefs_admit(fs, 0, 0)) != 0)
		return err;
	nm = 0;
	orphan = 0;
	buf = malloc(Kvmax, M_TEMP, M_WAITOK|M_ZERO);
	dkey(&nk, ((Dent*)dvp->v_data)->d.qid.path,
	    cnp->cn_nameptr, cnp->cn_namelen, nkbuf, sizeof(nkbuf));
	rw_enter(&fs->mutlk, RW_WRITE);
	if(atomic_load_int(&fs->rdonly)) {
		err = EROFS;
		goto Error0;
	}
	while(dent->trunc)
		rwsleep(&dent->truncrz, &fs->mutlk, IPL_NONE, "truncate", 0);
	rw_enter(&dent->lk, RW_WRITE);
	if(dent->d.qid.path & Qmagic){
		err = EPERM;
		goto Error1;
	}
	/*
	 * As ufs_remove and ufs_rmdir: an immutable or append-only file
	 * keeps its names, and an append-only directory its entries.
	 * Flags change only under fs->mutlk, which we hold.
	 */
	if((gefs_vaflags(&dent->d) & (IMMUTABLE|APPEND)) ||
	    (gefs_vaflags(&((Dent*)dvp->v_data)->d) & APPEND)){
		err = EPERM;
		goto Error1;
	}
	if(dent->gone){
		err = ERESTART;		/* see gefs_samename() */
		goto Error1;
	}
	/*
	 * we need a double check that the file is in the tree
	 * here, because the walk to the fid is done in a reader
	 * proc that can look it up in a stale version of the
	 * tree, while we clunk the dent in the mutator proc.
	 *
	 * this means we can theoretically get some deletions
	 * of files that are already gone.
	 */
	t = agetp(&mnt->root);	/* a sync replaces it: look under mutlk */
	if((err = gefs_btlookup(fs, t, &nk, &kv, buf, Kvmax)) != 0)
		goto Error1;
	if(UNPACK64(kv.v.v + 8) != dent->d.qid.path){
		err = ERESTART;		/* another file by now */
		goto Error1;
	}
	/* tar and others rely on rmdir failing for a directory in use */
	if((dent->d.qid.type & GEFS_QTDIR) &&
	    (err = gefs_dirempty(fs, mnt, dent)) != 0)
		goto Error1;
//	if(fsaccess(f, f->dmode, f->duid, f->dgid, DMWRITE) == -1){
//		err = EPERM;
//		goto Error1;
//	}

	/*
	 * Last name of the file? Only then is its data freed, and that
	 * when nobody has it open any more, by gefs_inactive().
	 */
	last = !((dent->d.flag & GEFS_FREFCNT) && dent->nlink > 1);

	mb[nm].op = Odelete;
	mb[nm].p.k = nk;
	mb[nm].p.v.v = nil;
	mb[nm].p.v.nv = 0;
	nm++;
	if(dent->d.qid.type & GEFS_QTDIR){
		packsuper(buf, Kvmax, dent->d.qid.path);
		mb[nm].op = Oclobber;
		mb[nm].p.k.k = buf;
		mb[nm].p.k.nk = Upksz;
		mb[nm].p.v.v = nil;
		mb[nm].p.v.nv = 0;
		nm++;
	}else if(!last){
		/* other names remain: drop one reference, keep the data */
		hkbuf[0] = Khref;
		PACK64(hkbuf+1, dent->d.qid.path);
		PACK64(hvbuf, dent->nlink - 1);
		mb[nm].op = Oinsert;
		mb[nm].p.k.k = hkbuf;
		mb[nm].p.k.nk = sizeof(hkbuf);
		mb[nm].p.v.v = hvbuf;
		mb[nm].p.v.nv = sizeof(hvbuf);
		nm++;
	}else{
		if(dent->d.flag & GEFS_FREFCNT){
			/* last name of a linked file: drop Kino and Khref too */
			mb[nm].op = Odelete;
			mb[nm].p.k = dent->mk;
			mb[nm].p.v.v = nil;
			mb[nm].p.v.nv = 0;
			nm++;
			hkbuf[0] = Khref;
			PACK64(hkbuf+1, dent->d.qid.path);
			mb[nm].op = Odelete;
			mb[nm].p.k.k = hkbuf;
			mb[nm].p.k.nk = sizeof(hkbuf);
			mb[nm].p.v.v = nil;
			mb[nm].p.v.nv = 0;
			nm++;
		}
		/* an empty file can still grow if it is open */
		if(dent->d.length > 0 || vp->v_usecount > 1){
			gefs_orphmsg(&mb[nm++], dent->d.qid.path, okbuf);
			orphan = 1;
		}
	}
	gefs_touch(dvp->v_data, &mb[nm++], tbuf);
	assert(nm <= nelem(mb));
	if(dent->d.qid.type & GEFS_QTDIR)
		subbegin(dvp->v_data);
	err = gefs_upsert(mnt, mb, nm);
	if(dent->d.qid.type & GEFS_QTDIR)
		subend(dvp->v_data, err == 0 ? -1 : 0);
	if(err != 0)
		goto Error1;
	gefs_namechg(mnt, dvp, cnp);
	if(vp->v_type == VDIR)
		gefs_uncacheall(dent, NULL, 0);	/* what we know about names in it */
	if(last)
		gefs_gone(mnt, dent, orphan);
	else
		dent->nlink--;
	rw_exit(&dent->lk);
	rw_exit(&fs->mutlk);
	gefs_epochclean(fs);
	free(buf, M_TEMP, Kvmax);
	return 0;
Error1:
	rw_exit(&dent->lk);
Error0:
	rw_exit(&fs->mutlk);
	gefs_epochclean(fs);
	free(buf, M_TEMP, Kvmax);
	return err;
}

int
gefs_remove(void *v)
{
	struct vop_remove_args *ap = v;
	struct componentname *cnp = ap->a_cnp;
	int err;

	err = gefs_remove1(ap->a_dvp, ap->a_vp, cnp);
	/* kept by SAVENAME in gefs_lookup; ours to free (as tmpfs_remove) */
	if((cnp->cn_flags & (HASBUF|SAVESTART)) == HASBUF)
		pool_put(&namei_pool, cnp->cn_pnbuf);
	return err;
}

int
gefs_rmdir(void *v)
{
	struct vop_rmdir_args *ap = v;
	int err;

	err = gefs_remove1(ap->a_dvp, ap->a_vp, ap->a_cnp);		/* gefs_rmdir */
	/* kept by SAVENAME in gefs_lookup; ours to free (as tmpfs_rmdir) */
	if((ap->a_cnp->cn_flags & (HASBUF|SAVESTART)) == HASBUF)
		pool_put(&namei_pool, ap->a_cnp->cn_pnbuf);
	vput(ap->a_dvp);			/* new: VOP_RMDIR releases both */
	vput(ap->a_vp);
	return err;
}

/*
 * VOP_LINK: add the name cnp in dvp for the file vp.
 * On the first link the file's metadata moves into a shared Kino
 * record and every name entry is flagged GEFS_FREFCNT; Khref holds
 * the link count.
 * Contract (see ufs_link): dvp arrives locked and is vput here.
 */
int
gefs_link(void *v)
{
	struct vop_link_args *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct vnode *vp = ap->a_vp;
	struct componentname *cnp = ap->a_cnp;
	char *buf, *obuf, *nbuf, *ibuf, *p;
	char name[Keymax], hkbuf[9], hvbuf[8], tbuf[Touchsz];
	Dent *de, *pde;
	Mount *mnt;
	Gefs *fs;
	Msg mb[5];
	Xdir n;
	Key k;
	int nm, err, first;

	if(dvp != vp && (err = vn_lock(vp, LK_EXCLUSIVE)) != 0){
		VOP_ABORTOP(dvp, cnp);
		vput(dvp);
		return err;
	}
	de = vp->v_data;
	pde = dvp->v_data;
	mnt = vp->v_mount->mnt_data;
	fs = mnt->fs;
	buf = malloc(3*Kvmax, M_TEMP, M_WAITOK);
	obuf = buf;			/* old name entry, re-flagged */
	nbuf = buf + Kvmax;		/* new name entry */
	ibuf = buf + 2*Kvmax;		/* Kino value */
	snprintf(name, sizeof(name), "%.*s", (int)cnp->cn_namelen, cnp->cn_nameptr);

	err = gefs_admit(fs, 1, 0);
	rw_enter(&fs->mutlk, RW_WRITE);
	if(err != 0)
		goto Error0;
	if(atomic_load_int(&fs->rdonly)){
		err = EROFS;
		goto Error0;
	}
	rw_enter(&de->lk, RW_WRITE);
	if(de->gone){
		err = ENOENT;
		goto Error1;
	}
	if(de->d.qid.type & GEFS_QTDIR){
		err = EPERM;		/* sys_linkat checks too */
		goto Error1;
	}
	if(gefs_vaflags(&de->d) & (IMMUTABLE|APPEND)){
		err = EPERM;		/* as ufs_link */
		goto Error1;
	}
	if(de->nlink >= LINK_MAX){
		err = EMLINK;
		goto Error1;
	}

	if(pde->gone){
		err = ENOENT;
		goto Error1;
	}
	dkey(&k, pde->d.qid.path, name, strlen(name), nbuf, Kvmax);
	if((err = gefs_samename(fs, mnt, &k, -1)) != 0){
		if(err == ERESTART)
			err = EEXIST;
		goto Error1;
	}

	first = !(de->d.flag & GEFS_FREFCNT);
	n = de->d;
	n.flag |= GEFS_FREFCNT;
	nm = 0;

	if(first){
		/* existing name: same entry, now flagged "metadata is in Kino" */
		mb[nm].op = Oinsert;
		dir2kv(de->up, &n, &mb[nm].p, obuf, Kvmax);
		nm++;

		/* Kino: qid -> the file's metadata */
		p = packino(de->mkbuf, sizeof(de->mkbuf), n.qid.path);
		mb[nm].op = Oinsert;
		mb[nm].p.k.k = de->mkbuf;
		mb[nm].p.k.nk = p - de->mkbuf;
		mb[nm].p.v.v = ibuf;
		mb[nm].p.v.nv = packdval(ibuf, Kvmax, &n) - ibuf;
		nm++;
	}

	/* Khref: qid -> link count */
	hkbuf[0] = Khref;
	PACK64(hkbuf+1, n.qid.path);
	PACK64(hvbuf, de->nlink + 1);
	mb[nm].op = Oinsert;
	mb[nm].p.k.k = hkbuf;
	mb[nm].p.k.nk = sizeof(hkbuf);
	mb[nm].p.v.v = hvbuf;
	mb[nm].p.v.nv = sizeof(hvbuf);
	nm++;

	/* the new name */
	n.name = name;
	mb[nm].op = Oinsert;
	dir2kv(pde->d.qid.path, &n, &mb[nm].p, nbuf, Kvmax);
	nm++;

	gefs_touch(pde, &mb[nm++], tbuf);	/* directory changed */
	assert(nm <= nelem(mb));
	if((err = gefs_upsert(mnt, mb, nm)) != 0)
		goto Error1;

	gefs_namechg(mnt, dvp, cnp);

	/* committed: update the in-memory copy to match */
	de->d.flag |= GEFS_FREFCNT;
	if(first){
		de->mk.k = de->mkbuf;
		de->mk.nk = sizeof(de->mkbuf);	/* 9: type + qid */
	}
	de->nlink++;
Error1:
	rw_exit(&de->lk);
Error0:
	rw_exit(&fs->mutlk);
	gefs_epochclean(fs);
	free(buf, M_TEMP, 3*Kvmax);
	if(err == 0){
		VN_KNOTE(vp, NOTE_LINK);
		VN_KNOTE(dvp, NOTE_WRITE);
	}
	pool_put(&namei_pool, cnp->cn_pnbuf);
	if(dvp != vp)
		VOP_UNLOCK(vp);
	vput(dvp);
	return err;
}

int
gefs_close(void *v)
{
	struct vop_read_args *ap = v;
	struct vnode *vp = ap->a_vp;

	if(vp->v_op == &gefs_devops)
		return spec_close(ap);
#ifdef FIFO
	if(vp->v_op == &gefs_fifoops)
		return fifo_close(ap);
#endif
	return 0;
}

/*
 * Standard Unix permission check (see ufs_access).  Writes to
 * regular files, directories and symlinks on a read-only mount
 * fail; device nodes, fifos and sockets are still writable.
 */
int
gefs_access(void *v)
{
	struct vop_access_args *ap = v;
	struct vnode *vp = ap->a_vp;
	Dent *de = vp->v_data;
	mode_t fmode;
	uid_t uid;
	gid_t gid;
	u_int fl;

	if(ap->a_mode & VWRITE){
		switch(vp->v_type){
		case VDIR:
		case VLNK:
		case VREG:
			if(vp->v_mount->mnt_flag & MNT_RDONLY)
				return EROFS;
			break;
		default:
			break;
		}
	}
	rw_enter(&de->lk, RW_READ);
	fl = gefs_vaflags(&de->d);
	fmode = de->d.mode & ALLPERMS;
	uid = de->d.uid;
	gid = de->d.gid;
	rw_exit(&de->lk);
	/* as ufs_access: nobody writes an immutable file, not even root */
	if((ap->a_mode & VWRITE) && (fl & IMMUTABLE))
		return EPERM;
	if(vnoperm(vp))
		return 0;
	return vaccess(vp->v_type, fmode, uid, gid, ap->a_mode, ap->a_cred);
}

int
gefs_advlock(void *v)
{
	struct vop_advlock_args *ap = v;
	Dent *de = ap->a_vp->v_data;

	return lf_advlock(&de->lockf, de->d.length, ap->a_id, ap->a_op,
	    ap->a_fl, ap->a_flags);
}

/*
 * Finding a block of a file takes a search through the whole tree. So the
 * Dent remembers where some of them are. What it has is always what the tree
 * has, and only blocks before the end of the file:
 *
 *	to use or add one: hold de->lk, for reading is enough
 *	to change the tree: hold de->lk for writing until de->map has it too
 *
 * The sweeper clears blocks without de->lk, but only behind the end of the
 * file, and it can't grow before that is done (de->trunc). A deleted file
 * that nobody uses is cleared from the start, see gefs_mapok().
 *
 * A block that is in the tree isn't freed, and one that is replaced not
 * before the epoch of a reader ends.
 */
static int
gefs_mapok(Dent *de)
{
	return !de->gone || de->orphan;
}

static int
gefs_mapget(Dent *de, vlong fb, Bptr *bp)
{
	Dmap *m;
	int ok;

	ok = 0;
	mtx_enter(&de->maplk);
	if(de->map != NULL && gefs_mapok(de)){
		m = &de->map[(fb >> Lgblk) & (de->nmap - 1)];
		if(m->off == fb){
			*bp = m->bp;
			ok = 1;
		}
	}
	mtx_leave(&de->maplk);
	return ok;
}

/* Room for a file of sz bytes, if there is memory. */
static void
gefs_mapgrow(Dent *de, vlong sz)
{
	Dmap *m, *o;
	int i, n, on;

	for(n = 1; n < Nmapmax && (vlong)n * Blksz < sz; n *= 2)
		;
	if(n <= de->nmap)
		return;
	if((m = mallocarray(n, sizeof(Dmap), M_TEMP, M_NOWAIT)) == NULL)
		return;
	for(i = 0; i < n; i++){
		m[i].off = -1;
		m[i].b = NULL;
	}
	mtx_enter(&de->maplk);
	o = m;
	on = n;
	if(n > de->nmap){
		for(i = 0; i < de->nmap; i++)
			if(de->map[i].off != -1)
				m[(de->map[i].off >> Lgblk) & (n - 1)] = de->map[i];
		o = de->map;
		on = de->nmap;
		de->map = m;
		de->nmap = n;
	}
	mtx_leave(&de->maplk);
	free(o, M_TEMP, on * sizeof(Dmap));
}

static void
gefs_mapput(Dent *de, vlong fb, Bptr bp)
{
	Dmap *m;
	Blk *b;

	b = NULL;
	mtx_enter(&de->maplk);
	if(de->map != NULL){
		m = &de->map[(fb >> Lgblk) & (de->nmap - 1)];
		if(m->b != NULL && (m->off != fb || m->bp.addr != bp.addr)){
			b = m->b;
			m->b = NULL;
		}
		m->off = fb;
		m->bp = bp;
	}
	mtx_leave(&de->maplk);
	if(b != NULL)
		gefs_bcrele(de->fs, b);
}

static void
gefs_mapclr(Dent *de)
{
	int i;

	mtx_enter(&de->maplk);
	for(i = 0; i < de->nmap; i++)
		de->map[i].off = -1;
	de->mapnext = 0;
	mtx_leave(&de->maplk);
	gefs_bcdrop(de);
}

/*
 * The block cache: a data block that was read stays held in its Dmap
 * entry (m->b), so that reading it again skips the buffer cache, the
 * Blk and pinning it, which cost more than the copy for most reads.
 * A held block is the file's: every change of where a block of the file
 * is goes through gefs_mapput() or gefs_mapclr(), which let it go, and
 * a freed block is reused only after the epoch. gefs_inactive() lets
 * them go when no vnode of the file is in use, so that only files in use
 * hold any, and gefs_clunkdent() does when the Dent goes. They keep their
 * buffers busy and mapped: so there are at most gefs_bcmax() in all, and
 * only clean blocks are held.
 */
int
gefs_bcmax(void)
{
	return gefs_wbmax() / 2;
}

void
gefs_bcrele(Gefs *fs, Blk *b)
{
	atomic_dec_int(&fs->nbc);
	gefs_dropblk(fs, b);
}

/* hold b, the block at fb, in its Dmap entry, if there is room */
void
gefs_bcput(Gefs *fs, Dent *de, vlong fb, Blk *b)
{
	Dmap *m;

	if(atomic_load_int(&fs->nbc) >= gefs_bcmax() ||
	    !gefs_checkflag(b, Bpin, Bdirty|Bstatic|Blimbo|Bfreed) ||
	    ISSET(b->b->b_flags, B_DELWRI))
		return;
	mtx_enter(&de->maplk);
	if(de->map != NULL && gefs_mapok(de)){
		m = &de->map[(fb >> Lgblk) & (de->nmap - 1)];
		if(m->off == fb && m->bp.addr == b->bp.addr && m->b == NULL){
			m->b = gefs_holdblk(b);
			atomic_inc_int(&fs->nbc);
		}
	}
	mtx_leave(&de->maplk);
}

/* the held block at fb, held once more for the caller, or NULL */
Blk*
gefs_bcget(Dent *de, vlong fb)
{
	Dmap *m;
	Blk *b;

	b = NULL;
	mtx_enter(&de->maplk);
	if(de->map != NULL && gefs_mapok(de)){
		m = &de->map[(fb >> Lgblk) & (de->nmap - 1)];
		if(m->off == fb && m->b != NULL)
			b = gefs_holdblk(m->b);
	}
	mtx_leave(&de->maplk);
	return b;
}

/* let the held block at fb go: gefs_moveblk() can take its buffer then */
void
gefs_bcdrop1(Dent *de, vlong fb)
{
	Dmap *m;
	Blk *b;

	b = NULL;
	mtx_enter(&de->maplk);
	if(de->map != NULL){
		m = &de->map[(fb >> Lgblk) & (de->nmap - 1)];
		if(m->off == fb){
			b = m->b;
			m->b = NULL;
		}
	}
	mtx_leave(&de->maplk);
	if(b != NULL)
		gefs_bcrele(de->fs, b);
}

/* let all held blocks go; nobody else changes the map meanwhile */
void
gefs_bcdrop(Dent *de)
{
	Blk *b;
	int i;

	for(i = 0; i < de->nmap; i++){
		mtx_enter(&de->maplk);
		b = de->map[i].b;
		de->map[i].b = NULL;
		mtx_leave(&de->maplk);
		if(b != NULL)
			gefs_bcrele(de->fs, b);
	}
}

/*
 * Look up the blocks from fb to end with one search, and remember them.
 * Returns 0 with the first in bp, ENOENT if that is a hole.
 */
static int
gefs_mapfill(Gefs *fs, Tree *t, Dent *de, vlong fb, vlong end, Bptr *bp)
{
	char pfx[9];
	vlong off;
	Bptr b;
	Scan *s;
	int err, found;

	if((s = malloc(sizeof(Scan), M_TEMP, M_NOWAIT)) == NULL)
		return ENOMEM;
	pfx[0] = Kdat;
	PACK64(pfx+1, de->d.qid.path);
	gefs_btnewscan(s, pfx, sizeof(pfx));
	PACK64(s->kvbuf+9, fb);
	s->kv.k.nk = Offksz;
	s->kv.v.v = s->kvbuf + Offksz;
	found = 0;
	if((err = gefs_btenter(fs, t, s)) == 0){
		while(gefs_btnext(fs, s, &s->kv, &err) == 1){
			off = UNPACK64(s->kv.k.k+9);
			if(off >= end)
				break;
			b = unpackbp(s->kv.v.v, s->kv.v.nv);
			if(off == fb){
				*bp = b;
				found = 1;
			}
			gefs_mapput(de, off, b);
			if(off + Blksz >= end)
				break;
		}
	}
	if(s->path != NULL)
		gefs_btexit(fs, s);
	free(s, M_TEMP, sizeof(Scan));
	if(err == 0 && !found)
		err = ENOENT;
	return err;
}

/*
 * Where is the block of the file at fb? The caller wants the ones up to end
 * next, and holds de->lk. ENOENT if it is a hole.
 */
static int
gefs_findblk(Gefs *fs, Tree *t, Dent *de, vlong fb, vlong end, Bptr *bp)
{
	char buf[Offksz], kvbuf[Offksz+32];
	int err, seq;
	Key k;
	Kvp kv;

	if(gefs_mapget(de, fb, bp))
		return 0;
	if(gefs_mapok(de)){
		gefs_mapgrow(de, de->d.length);
		mtx_enter(&de->maplk);
		seq = (fb == de->mapnext);
		mtx_leave(&de->maplk);
		if(seq || end - fb > Nmapfill*Blksz)
			end = fb + Nmapfill*Blksz;
		if(end > de->d.length)
			end = de->d.length;
		mtx_enter(&de->maplk);
		de->mapnext = roundup(MAX(end, fb + 1), Blksz);
		mtx_leave(&de->maplk);
		if(end - fb > Blksz){
			err = gefs_mapfill(fs, t, de, fb, end, bp);
			if(err == 0 || err == ENOENT)
				return err;
		}
	}
	k.k = buf;
	k.nk = sizeof(buf);
	k.k[0] = Kdat;
	PACK64(k.k+1, de->d.qid.path);
	PACK64(k.k+9, fb);
	if((err = gefs_btlookup(fs, t, &k, &kv, kvbuf, sizeof(kvbuf))) != 0)
		return err;
	*bp = unpackbp(kv.v.v, kv.v.nv);
	if(fb < de->d.length)
		gefs_mapput(de, fb, *bp);
	return 0;
}

/*
 * A small write that went into the tree at once would cost a new block, its
 * checksum, and a change of the tree; and the next one to the same block all
 * of it again, as a block that the tree points to can't be changed. So the
 * new block waits in de->wblk, and can be written to again. The size and the
 * times wait with it (de->wstat).
 *
 * The tree gets all this before it is used for a sync or a snapshot, with
 * mutlk held until that is done: gefs_wbflushall(). So what is on the disk is
 * as complete as ever: what was written before the last sync, and nothing
 * else.
 *
 * Until then, the block in de->wblk is the one that counts, and not what the
 * tree or de->map have. After the end of the file it is zero.
 *
 * To change any of this, hold mutlk and de->lk for writing; for reading,
 * de->lk is enough.
 */
static inline int
gefs_wbcmp(const Wblk *a, const Wblk *b)
{
	return a->off < b->off ? -1 : a->off > b->off;
}
RBT_GENERATE(Wbtree, Wblk, ent, gefs_wbcmp);

static Wblk*
gefs_wbfind(Dent *de, vlong fb)
{
	Wblk k;

	if(RBT_EMPTY(Wbtree, &de->wblk))
		return NULL;
	k.off = fb;
	return RBT_FIND(Wbtree, &de->wblk, &k);
}

static void
gefs_wbqueue(Gefs *fs, Mount *mnt, Dent *de)
{
	if(de->wqueued)
		return;
	atomic_inc_int(&de->ref);
	de->wqueued = 1;
	de->wmnt = mnt;
	TAILQ_INSERT_TAIL(&fs->wbq, de, wbent);
}

/* The caller has to drop the reference, but not while it holds de->lk. */
static void
gefs_wbunqueue(Gefs *fs, Dent *de)
{
	de->wqueued = 0;
	TAILQ_REMOVE(&fs->wbq, de, wbent);
}

/* Give up a block: it is not in the tree, and will not be. */
static void
gefs_wbfree(Gefs *fs, Dent *de, Wblk *w)
{
	Tree *t;

	RBT_REMOVE(Wbtree, &de->wblk, w);
	fs->nwb--;
	if(atomic_load_int(&fs->rdonly)){
		/* nothing may change on the disk, not even this */
		gefs_setflag(w->b, 0, Bdirty);
		SET(w->b->b->b_flags, B_INVAL);
	}else{
		t = agetp(&de->wmnt->root);
		w->b->bp.gen = t->memgen;
		gefs_freeblk(fs, t, w->b);
	}
	gefs_dropblk(fs, w->b);
	free(w, M_TEMP, sizeof(Wblk));
}

/* Everything that waits for de, which is deleted and not in use. */
void
gefs_wbdrop(Gefs *fs, Dent *de)
{
	Wblk *w;

	while((w = RBT_MIN(Wbtree, &de->wblk)) != NULL)
		gefs_wbfree(fs, de, w);
	de->wstat = 0;
	if(de->wqueued){
		gefs_wbunqueue(fs, de);
		gefs_clunkdent(de->wmnt, de);	/* caller has one too */
	}
}

/* A write failed: nothing may be left behind the end of the file. */
static void
gefs_wbtrim(Gefs *fs, Dent *de)
{
	Wblk *w, *n;
	vlong l;

	for(w = RBT_MAX(Wbtree, &de->wblk); w != NULL; w = n){
		n = RBT_PREV(Wbtree, w);
		l = (vlong)de->d.length - w->off;	/* of it are in the file */
		if(l >= (vlong)Blksz)
			break;
		if(l <= 0)
			gefs_wbfree(fs, de, w);
		else
			memset(w->b->b->b_data + l, 0, Blksz - l);
	}
}

/*
 * Put what waits for de into the tree: all, or with max not 0, about that many
 * blocks. Those are neighbours, and the next ones follow the next time: blocks
 * that are in the same leaf of the tree cost little more than one.
 * If that fails, the file system is read-only, and what we have stays readable.
 */
static int
gefs_wbflush(Gefs *fs, Dent *de, int max)
{
	char *kbuf, *vbuf, *p, sbuf[Wstatmax];
	struct {
		Msg	m[Nwbatch+1];
		Wblk	*w[Nwbatch];
		char	k[Nwbatch*Offksz];
		char	v[Nwbatch*Ptrsz];
	} *q;
	int i, n, nm, err, done;
	Mount *mnt;
	Tree *t;
	Wblk *w, k;

	rw_assert_wrlock(&fs->mutlk);
	rw_assert_wrlock(&de->lk);
	if(atomic_load_int(&fs->rdonly))
		return EROFS;
	mnt = de->wmnt;
	gefs_mapgrow(de, de->d.length);
	q = malloc(sizeof(*q), M_TEMP, M_WAITOK);
	err = 0;
	done = 0;
	do{
		t = agetp(&mnt->root);
		n = 0;
		k.off = de->wnext;
		w = NULL;
		if(max > 0)
			w = RBT_NFIND(Wbtree, &de->wblk, &k);
		if(w == NULL)
			w = RBT_MIN(Wbtree, &de->wblk);
		for(; w != NULL && n < Nwbatch;
		    w = RBT_NEXT(Wbtree, w)){
			/* as if it was made now; there may be a snapshot since */
			w->b->bp.gen = t->memgen;
			gefs_enqueue(fs, w->b);
			kbuf = q->k + n*Offksz;
			vbuf = q->v + n*Ptrsz;
			kbuf[0] = Kdat;
			PACK64(kbuf+1, de->d.qid.path);
			PACK64(kbuf+9, w->off);
			packbp(vbuf, Ptrsz, &w->b->bp);
			q->m[n].op = Oinsert;
			q->m[n].p.k.k = kbuf;
			q->m[n].p.k.nk = Offksz;
			q->m[n].p.v.v = vbuf;
			q->m[n].p.v.nv = Ptrsz;
			q->w[n++] = w;
		}
		nm = n;
		de->wnext = w != NULL ? w->off : 0;
		/* a deleted file has no entry to store this in */
		if(max == 0 && w == NULL && de->wstat && !de->gone){
			p = sbuf;
			*p++ = Owsize|Owmode|Owmtime|Owmuid;
			PACK64(p, de->d.length);	p += 8;
			PACK32(p, de->d.mode);		p += 4;
			PACK64(p, de->d.mtime);		p += 8;
			PACK32(p, de->d.muid);		p += 4;
			q->m[nm].op = Owstat;
			q->m[nm].p.k = de->mk;	/* == k unless hard-linked */
			q->m[nm].p.v.v = sbuf;
			q->m[nm].p.v.nv = p - sbuf;
			nm++;
		}
		if(nm > 0 && (err = gefs_upsert(mnt, q->m, nm)) != 0){
			printf("gefs: write back: error %d\n", err);
			atomic_add_int_nv(&fs->rdonly, 1);
			break;
		}
		for(i = 0; i < n; i++){
			gefs_mapput(de, q->w[i]->off, q->w[i]->b->bp);
			RBT_REMOVE(Wbtree, &de->wblk, q->w[i]);
			fs->nwb--;
			gefs_dropblk(fs, q->w[i]->b);
			free(q->w[i], M_TEMP, sizeof(Wblk));
		}
		done += n;
	}while(!RBT_EMPTY(Wbtree, &de->wblk) && (max == 0 || done < max));
	if(err == 0 && max == 0)
		de->wstat = 0;
	free(q, M_TEMP, sizeof(*q));
	return err;
}

/*
 * How many blocks may wait. Each keeps one of the places where the kernel can
 * map a buffer, so this depends on how many there are.
 */
int
gefs_wbmax(void)
{
	return MIN(MAX(bcstats.kvaslots / 8, Nwbmin), Nwbmax);
}

/*
 * The same for all files, oldest first, until no more than max blocks wait;
 * with max 0, until nothing does. Caller holds mutlk and no de->lk.
 */
int
gefs_wbflushall(Gefs *fs, int max)
{
	Mount *mnt;
	Dent *de;
	int err;

	while((de = TAILQ_FIRST(&fs->wbq)) != NULL){
		if(max > 0 && fs->nwb <= max)
			break;
		/*
		 * Don't queue up for it: that would stop new readers, and one
		 * who has it may need it again, if it reads into memory that
		 * is mapped from the same file.
		 */
		while(rw_enter(&de->lk, RW_WRITE|RW_NOSLEEP) != 0)
			tsleep_nsec(&fs->wbq, PRIBIO, "gefswb",
			    MSEC_TO_NSEC(1));
		/* if some can stay, so can the size, for a sync to store */
		err = gefs_wbflush(fs, de, max > 0 && !RBT_EMPTY(Wbtree,
		    &de->wblk) ? fs->nwb - max : 0);
		if(err != 0 || !RBT_EMPTY(Wbtree, &de->wblk)){
			rw_exit(&de->lk);
			if(err != 0)
				return err;
			continue;
		}
		if(de->wstat){
			/* all blocks are done, but not the size */
			if((err = gefs_wbflush(fs, de, 0)) != 0){
				rw_exit(&de->lk);
				return err;
			}
		}
		mnt = de->wmnt;
		gefs_wbunqueue(fs, de);
		rw_exit(&de->lk);
		gefs_clunkdent(mnt, de);
	}
	return 0;
}

/* Unmount after an error: what waits for mnt can't be stored any more. */
void
gefs_wbabandon(Gefs *fs, Mount *mnt)
{
	Dent *de, *n;

	rw_enter(&fs->mutlk, RW_WRITE);
	TAILQ_FOREACH_SAFE(de, &fs->wbq, wbent, n){
		if(de->wmnt != mnt)
			continue;
		atomic_inc_int(&de->ref);
		rw_enter(&de->lk, RW_WRITE);
		gefs_wbdrop(fs, de);
		rw_exit(&de->lk);
		gefs_clunkdent(mnt, de);
	}
	rw_exit(&fs->mutlk);
}

/*
 * Write to a block that waits, or make one if only a part of it is written, or
 * if a small write replaces all of it. Returns how much was written, -1 for an
 * error, and 0 if the block has to go into the tree now: it is one of many
 * whole ones, or new, or there is so little space that we could run out of it
 * later.
 */
static vlong
gefs_wbwrite(Gefs *fs, Mount *mnt, Dent *de, struct uio *uio, vlong o, vlong n,
    int big, int *err)
{
	vlong fb, fo, sz, l;
	Wblk *w;
	Blk *b, *t;
	int seq, moved;
	Tree *r;
	Bptr bp;

	sz = de->d.length;
	fb = o & ~(Blksz-1);
	fo = o & (Blksz-1);
	if(n > Blksz - fo)
		n = Blksz - fo;
	if((w = gefs_wbfind(de, fb)) != NULL){
		*err = uiomove(w->b->b->b_data + fo, n, uio);
		return *err == 0 ? n : -1;
	}
	if((n == Blksz && (big || fb >= sz)) ||
	    gefs_lowspace(fs, (gefs_wbmax() + 1) * Blksz, 2, 1))
		return 0;

	r = agetp(&mnt->root);
	/* at the end of the file there is more to come: keep it in order */
	seq = fo + n == Blksz || o + n >= sz;
	l = 0;
	moved = 0;
	b = t = NULL;
	if(fb < sz){
		l = MIN(sz - fb, Blksz);
		gefs_bcdrop1(de, fb);	/* or gefs_moveblk() can't take it */
		*err = gefs_findblk(fs, r, de, fb, fb + Blksz, &bp);
		/* if all of it is replaced, only its buffer is of use */
		if(*err == 0 && (n < Blksz || gefs_inmem(fs, bp.addr)))
			t = gefs_getblk(fs, bp, GBraw, err);
		if(*err != 0 && *err != ENOENT)
			return -1;
		if(t != NULL && gefs_moveblk(fs, r, t, de->d.qid.path, seq)){
			b = t;
			t = NULL;
			moved = 1;
		}
	}
	if(b == NULL){
		b = gefs_newdblk(fs, r, de->d.qid.path, seq);
		if(b == NULL){
			gefs_dropblk(fs, t);
			*err = ENOSPC;
			return -1;
		}
		if(t != NULL && n < Blksz){
			Pstart(t0);
			memcpy(b->b->b_data, t->b->b_data, l);
			Pend(PFcowcopy, t0);
		}else
			memset(b->b->b_data, 0, l);
		gefs_dropblk(fs, t);
	}
	memset(b->b->b_data + l, 0, Blksz - l);
	w = malloc(sizeof(Wblk), M_TEMP, M_WAITOK|M_ZERO);
	w->off = fb;
	w->b = b;
	RBT_INSERT(Wbtree, &de->wblk, w);
	fs->nwb++;
	gefs_wbqueue(fs, mnt, de);
	Pstart(t1);
	*err = uiomove(b->b->b_data + fo, n, uio);
	Pend(PFcopyio, t1);
	if(*err == 0)
		return n;
	/*
	 * It may have failed half way. The old block still counts, unless
	 * gefs_moveblk() took it: then the new one stays, with what was
	 * written. Our caller cuts off what is behind the end.
	 */
	if(!moved)
		gefs_wbfree(fs, de, w);
	return -1;
}

int
gefs_writeb(Gefs *fs, Mount *mnt, Dent *dent, Msg *m,
   Bptr *ret, struct uio *uio, vlong o, vlong n, vlong sz, int *err)
{
	vlong fb, fo;
	int seq;
	Blk *b, *t;
	Tree *r;
	Bptr bp;

	fb = o & ~(Blksz-1);
	fo = o & (Blksz-1);

	m->p.k.k[0] = Kdat;
	PACK64(m->p.k.k+1, dent->d.qid.path);
	PACK64(m->p.k.k+9, fb);

	if(fo+n >= Blksz)
		seq = 1;
	else
		seq = 0;
	t = nil;
	r = agetp(&mnt->root);
	if ((b = gefs_newdblk(fs, r, dent->d.qid.path, seq)) == NULL) {
		*err = ENOSPC;
		return -1;
	}
	/* the old block only matters if some of it stays */
	if(fb < sz && (fo != 0 || n < Blksz)){
		*err = gefs_findblk(fs, r, dent, fb, fb + Blksz, &bp);
		if(*err == 0)
			t = gefs_getblk(fs, bp, GBraw, err);
		if(t != nil){
			Pstart(t0);
			memcpy(b->b->b_data, t->b->b_data, Blksz);
			Pend(PFcowcopy, t0);
			gefs_dropblk(fs, t);
			/* what was cut off must not come back */
			if(fo > sz-fb)
				memset(b->b->b_data + (sz-fb), 0, fo - (sz-fb));
		}else if(*err != ENOENT){
			gefs_freeblk(fs, r, b);
			gefs_dropblk(fs, b);
			return -1;
		}
	}

	if(fo+n > Blksz)
		n = Blksz-fo;
	Pstart(t1);
	*err = uiomove(b->b->b_data + fo, n, uio);
	Pend(PFcopyio, t1);
	if (*err != 0) {
		gefs_freeblk(fs, r, b);
		gefs_dropblk(fs, b);
		return -1;
	}
	if(t == nil){
		if(fo > 0)
			memset(b->b->b_data, 0, fo);
		if(fo+n < Blksz)
			memset(b->b->b_data+fo+n, 0, Blksz-fo-n);
	}
	gefs_enqueue(fs, b);

	packbp(m->p.v.v, m->p.v.nv, &b->bp);
	*ret = b->bp;
	gefs_dropblk(fs, b);
	return n;
}

/*
 * The file is about to grow. Cutting it short left the rest of its last
 * block as it was; this writes a copy where that is zero. m needs room for
 * a key and a value. Returns 1 if there is something to insert.
 */
static int
gefs_zerotail(Gefs *fs, Mount *mnt, Dent *de, Msg *m, Bptr *ret, int *err)
{
	char buf[Kvmax];
	vlong fb, fo;
	Blk *b, *o;
	Bptr bp;
	Tree *t;
	Kvp kv;

	*err = 0;
	fb = de->d.length & ~(Blksz-1);
	fo = de->d.length & (Blksz-1);
	if(fo == 0 || gefs_wbfind(de, fb) != NULL)
		return 0;
	m->op = Oinsert;
	m->p.k.nk = Offksz;
	m->p.v.nv = Ptrsz;
	m->p.k.k[0] = Kdat;
	PACK64(m->p.k.k+1, de->d.qid.path);
	PACK64(m->p.k.k+9, fb);
	t = agetp(&mnt->root);
	if((*err = gefs_btlookup(fs, t, &m->p.k, &kv, buf, sizeof(buf))) != 0){
		if(*err == ENOENT)
			*err = 0;	/* a hole */
		return 0;
	}
	bp = unpackbp(kv.v.v, kv.v.nv);
	if((o = gefs_getblk(fs, bp, GBraw, err)) == NULL)
		return 0;
	if(memcmp(o->b->b_data + fo, zeroblock, Blksz - fo) == 0){
		gefs_dropblk(fs, o);
		return 0;
	}
	if((b = gefs_newdblk(fs, t, de->d.qid.path, 0)) == NULL){
		gefs_dropblk(fs, o);
		*err = ENOSPC;
		return 0;
	}
	memcpy(b->b->b_data, o->b->b_data, fo);
	memset(b->b->b_data + fo, 0, Blksz - fo);
	gefs_dropblk(fs, o);
	gefs_enqueue(fs, b);
	packbp(m->p.v.v, m->p.v.nv, &b->bp);
	*ret = b->bp;
	gefs_dropblk(fs, b);
	return 1;
}

int
gefs_write(void *v)
{
	char *p, *kbuf, *vbuf, sbuf[Wstatmax];
	struct vop_write_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	struct timespec now;
	Dent *de;
	Mount *mnt;
	Gefs *fs;
	int err;

	vlong n, o, c, w, nkv;
	ulong msz;
	int i, j, grown, flushed, big;
	Xdir od;
	Bptr *bp;
	Msg *kv;
	Tree *t;
	Uioproc u;
	Pstart(t0);

	de = vp->v_data;
	if(de->d.flag & GEFS_FDEVNOD)
		return spec_write(ap);
	mnt = vp->v_mount->mnt_data;
	fs = mnt->fs;
	if(atomic_load_int(&fs->rdonly))
		return EROFS;
	/*
	 * uvm keeps the pages of a program after it ran. Drop them, or it
	 * would run as a mix of old and new the next time. This may call
	 * us to write pages that were changed, so no locks yet.
	 */
	grown = 0;
	gefs_vnpuncache(vp);
	if((err = gefs_admit(fs, 1, uio->uio_resid)) != 0)
		return err;
	/* a block more if it starts in the middle of one, the tail, Owstat */
	nkv = howmany(uio->uio_resid, Blksz) + 3;
	msz = nkv*(sizeof(Msg) + sizeof(Bptr) + Offksz + Ptrsz);
	kv = emalloc(msz, 0);
	bp = (Bptr*)(kv + nkv);
	kbuf = (char*)(bp + nkv);
	vbuf = kbuf + nkv*Offksz;
	rw_enter(&fs->mutlk, RW_WRITE);
	while(de->trunc)
		rwsleep(&de->truncrz, &fs->mutlk, IPL_NONE, "truncate", 0);
	flushed = 0;
	if(fs->nwb >= gefs_wbmax()){
		flushed = 1;
		if((err = gefs_wbflushall(fs, gefs_wbmax() - 2*Nwbatch)) != 0){
			rw_exit(&fs->mutlk);
			free(kv, M_TEMP, msz);
			return err;
		}
	}
	rw_enter(&de->lk, RW_WRITE);
	gefs_uioenter(de, uio, &u);
	od = de->d;
	w = 0;
	o = uio->uio_offset;
	c = uio->uio_resid;
	big = c > 4*Blksz;
	if(o < 0 || o >= (1ULL<<63) - c){
		err = ENOSPC;
		goto error;
	}
	if(ap->a_ioflag & IO_APPEND)
		o = de->d.length;
	/* as ffs_write: an append-only file only grows at its end */
	if((gefs_vaflags(&de->d) & APPEND) && o != de->d.length){
		err = EPERM;
		goto error;
	}
	t = agetp(&mnt->root);
	i = 0;
	if(c != 0 && (o & ~(Blksz-1)) > de->d.length){
		kv[0].p.k.k = kbuf;
		kv[0].p.v.v = vbuf;
		i = gefs_zerotail(fs, mnt, de, &kv[0], &bp[0], &err);
		if(err != 0)
			goto error;
	}
	while(c != 0){
		assert(i < nkv);
		assert(w == 0 || o%Blksz == 0);
		if((n = gefs_wbwrite(fs, mnt, de, uio, o, c, big, &err)) == -1)
			goto ewrite;
		if(n > 0){
			w += n;
			o += n;
			c -= n;
			continue;
		}
		kv[i].op = Oinsert;
		kv[i].p.k.k = kbuf + i*Offksz;
		kv[i].p.k.nk = Offksz;
		kv[i].p.v.v = vbuf + i*Ptrsz;
		kv[i].p.v.nv = Ptrsz;
		n = gefs_writeb(fs, mnt, de, &kv[i], &bp[i], uio, o, c, de->d.length, &err);
		if(n == -1)
			goto ewrite;
		i++;
		w += n;
		o += n;
		c -= n;
	}

	p = sbuf;
	kv[i].op = Owstat;
	kv[i].p.k = de->mk;	/* metadata key: == k unless hard-linked */
	*p++ = 0;
	if(o > de->d.length){ 
		sbuf[0] |= Owsize;
		PACK64(p, o);
		p += 8;
		de->d.length = o;
		grown = 1;
	}
	/* a write by anyone but root drops set-id bits (as ufs) */
	if(w > 0 && ap->a_cred != NULL && ap->a_cred->cr_uid != 0 &&
	    (de->d.mode & (S_ISUID|S_ISGID))){
		sbuf[0] |= Owmode;
		de->d.mode &= ~(S_ISUID|S_ISGID);
		PACK32(p, de->d.mode);
		p += 4;
	}
	nanotime(&now);
	sbuf[0] |= Owmtime;
	de->d.mtime = SEC_TO_NSEC(now.tv_sec) + now.tv_nsec;
	PACK64(p, de->d.mtime);
	p += 8;
	sbuf[0] |= Owmuid;
	de->d.muid = de->d.uid;
	PACK32(p, de->d.uid);
	p += 4;

	if(i == 0 && !gefs_lowspace(fs, (gefs_wbmax() + 1) * Blksz, 2, 1)){
		/* nothing for the tree now: let this wait too */
		de->wstat = 1;
		gefs_wbqueue(fs, mnt, de);
		goto done;
	}
	kv[i].p.v.v = sbuf;
	kv[i].p.v.nv = p - sbuf;
	/* a deleted file has no entry to store this in */
	j = de->gone ? i : i+1;
	Pstart(t1);
	if(j > 0 && (err = gefs_upsert(mnt, kv, j)) != 0){
		gefs_mapclr(de);
		goto ewrite;
	}
	Pend(PFupsert, t1);
	/* this sorted kv, so it doesn't match bp any more */
	gefs_mapgrow(de, de->d.length);
	for(i = 0; i < j; i++)
		if(kv[i].op == Oinsert)
			gefs_mapput(de, UNPACK64(kv[i].p.k.k+9),
			    unpackbp(kv[i].p.v.v, kv[i].p.v.nv));
	flushed = 1;
done:
	gefs_uioleave(de, &u);
	rw_exit(&de->lk);
//	rw_exit(&f->lk);
	rw_exit(&fs->mutlk);
	if(flushed){
		Pstart(t2);
		gefs_epochclean(fs);
		Pend(PFclean, t2);
	}
	free(kv, M_TEMP, msz);
	if(grown)
		gefs_setsize(vp, de);
	/* and what was read in while we were busy */
	gefs_vnpuncache(vp);
	Pend(PFwrite, t0);
	return 0;

ewrite:
	de->d = od;
	gefs_wbtrim(fs, de);
	if(!fs->rdonly)
		for(j = 0; j < i; j++)
			gefs_freebp(fs, t, bp[j]);
error:
	gefs_uioleave(de, &u);
	rw_exit(&de->lk);
//	rw_exit(&f->lk);
	rw_exit(&fs->mutlk);
	gefs_epochclean(fs);
	free(kv, M_TEMP, msz);
	return err;
}

int
gefs_getattr(void *v)
{
	struct vop_getattr_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vattr *vap = ap->a_vap;
	Dent *dent = vp->v_data;
	Mount *mnt;
	Gefs *fs;
	vlong nsub;

	mnt = vp->v_mount->mnt_data;
	fs = mnt->fs;
	nsub = -1;
	/* only counting subdirectories looks at the tree: mmap(2) calls this */
	if(vp->v_type == VDIR && !dent->gone){
		gefs_epochstart(fs);
		nsub = gefs_nsub(fs, mnt, dent);
		gefs_epochend(fs);
	}
	rw_enter(&dent->lk, RW_READ);
	vattr_null(vap);
	dir2statbuf(&dent->d, vap);
	vap->va_nlink = dent->nlink;		/* 1 unless linked */
	if(vp->v_type == VDIR)	/* see subbegin() */
		vap->va_nlink = dent->gone ? 0 : nsub < 0 ? 1 : 2 + nsub;
	vap->va_fsid = mnt->dev;	/* see gefs_snapdev() */
	rw_exit(&dent->lk);
	return 0;
}

/* permission bits we store: rwx for all, plus setuid, setgid, sticky */
int
gefs_va2mode(int m)
{
	return m & ALLPERMS;
}

int
gefs_setattr(void *v)
{
	struct vop_setattr_args *ap = v;
	struct vnode *vp = ap->a_vp;
//	struct denode *dep = VTODE(ap->a_vp);
	struct vattr *vap = ap->a_vap;
	struct ucred *cred = ap->a_cred;
	char *opbuf;
	char *p, /* *e,*/ *strs;
	int op, err, mode, fonly;
	u_int fl, nfl;
	uid_t nuid;
	gid_t ngid;
	Mount *mnt;
	Gefs *fs;
	Dent *de;
	char tkbuf[Offksz], tvbuf[Ptrsz];
	Msg mb[2];
	int nm, resize;
	vlong sz;
	Bptr tbp;
	Xdir n;
	Tree *t;
	Amsg *am;

	am = NULL;
	nm = 0;
	tbp = Zb;
//	*ao = nil;
	err = 0;
	de = vp->v_data;
	mnt = vp->v_mount->mnt_data;
	fs = mnt->fs;
	if((err = gefs_admit(fs, 0, 0)) != 0)
		return err;
	/*
	 * An immutable or append-only file can't be truncated: say so
	 * before its pages are cut below. Checked again under the locks.
	 */
	if(vap->va_size != VNOVAL && vap->va_flags == VNOVAL &&
	    (gefs_vaflags(&de->d) & (IMMUTABLE|APPEND)))
		return EPERM;
	/* see gefs_write(); and changed pages past the end must be gone */
	resize = 0;
	if(vap->va_size != VNOVAL && vp->v_type == VREG){
		resize = 1;
		gefs_vnpuncache(vp);
		if(vap->va_size < de->d.length){
			sz = vap->va_size;
			gefs_eachvp(de, vp, gefs_shrink1, &sz);
		}
	}
	opbuf = emalloc(Kvmax, 1);
	strs = emalloc(65536, 1);
	rw_enter(&fs->mutlk, RW_WRITE);
	while(de->trunc)
		rwsleep(&de->truncrz, &fs->mutlk, IPL_NONE, "truncate", 0);
	rw_enter(&de->lk, RW_WRITE);
	if(de->d.qid.path & Qmagic){
		err = EBADF;
		goto Error;
	}
	if(de->d.qid.path & Qmagic){
		err = EPERM;
		goto Error;
	}

	/*
	 * chflags(2), as ufs_setattr: the owner may change the user
	 * flags while no system flag is set; root may change all of
	 * them, but may not clear system immutable or append-only at
	 * securelevel > 0. Once a file is immutable or append-only,
	 * nothing else about it changes.
	 */
	fl = gefs_vaflags(&de->d);
	nfl = fl;
	if(vap->va_flags != VNOVAL){
		if(vp->v_mount->mnt_flag & MNT_RDONLY){
			err = EROFS;
			goto Error;
		}
		if(cred->cr_uid != de->d.uid && !vnoperm(vp) &&
		    (err = suser_ucred(cred)) != 0)
			goto Error;
		if(cred->cr_uid == 0 || vnoperm(vp)){
			if((fl & (SF_IMMUTABLE|SF_APPEND)) && securelevel > 0){
				err = EPERM;
				goto Error;
			}
			nfl = vap->va_flags;
		}else{
			if((fl & (SF_IMMUTABLE|SF_APPEND)) ||
			    (vap->va_flags & UF_SETTABLE) != vap->va_flags){
				err = EPERM;
				goto Error;
			}
			nfl = (fl & SF_SETTABLE) | (vap->va_flags & UF_SETTABLE);
		}
	}
	fonly = 0;
	if(vap->va_flags != VNOVAL && (nfl & (IMMUTABLE|APPEND)))
		fonly = 1;	/* ufs_setattr returns here */
	else if(nfl & (IMMUTABLE|APPEND)){
		err = EPERM;
		goto Error;
	}

	/*
	 * The rest of this only knows what is in the tree. A flags
	 * change writes the whole entry, length included.
	 */
	if(((!fonly && vap->va_size != VNOVAL && vap->va_size != de->d.length) ||
	    nfl != fl) && de->wqueued){
		if((err = gefs_wbflush(fs, de, 0)) != 0)
			goto Error;
		gefs_wbunqueue(fs, de);
		gefs_clunkdent(mnt, de);	/* the vnode has one too */
	}
	t = agetp(&mnt->root);
	n = de->d;
	n.qid.vers++;
	n.flag = (n.flag & ~(~0ULL << GEFS_FVASHIFT)) |
	    ((uvlong)nfl << GEFS_FVASHIFT);
	p = opbuf+1;
	op = 0;
	if(fonly)
		goto Pack;

//	if(d.qid.path != ~0 || d.qid.vers != ~0 || d.qid.type != 0xff || d.type != 0xffff || d.dev != ~0)
//		err(Ewstatq);
	if(vap->va_size != VNOVAL){
		if(vap->va_size < 0 || (de->d.mode & GEFS_DMDIR) != 0){
			err = EPERM;
			goto Error;
		}
		if(vap->va_size != de->d.length){
			if(vap->va_size < de->d.length){
				am = emalloc(sizeof(Amsg), 1);
				atomic_add_int_nv(&de->ref, 1);
				atomic_add_int_nv(&mnt->ref, 1);
				am->op = AOclear;
				am->mnt = mnt;
				am->qpath = de->d.qid.path;
				am->off = roundup(vap->va_size, Blksz);	/* first whole block past new EOF */
				am->end = de->d.length;			/* old length: read before it's overwritten below */
				am->dent = de;
			}else{
				mb[0].p.k.k = tkbuf;
				mb[0].p.v.v = tvbuf;
				nm = gefs_zerotail(fs, mnt, de, &mb[0], &tbp, &err);
				if(err != 0)
					goto Error;
			}
			n.length = vap->va_size;
			op |= Owsize;
			PACK64(p, n.length);
			p += 8;
		}
	}
	/*
	 * Ownership, mode and times follow ufs_setattr: owner or root
	 * may change mode and times, only root may give a file away,
	 * and the owner may only move it to a group they belong to.
	 * New values go into n first; they are packed afterwards in
	 * Owstat bit order (size, mode, mtime, atime, uid, gid, muid).
	 */
	if(vap->va_uid != (uid_t)VNOVAL || vap->va_gid != (gid_t)VNOVAL){
		nuid = (vap->va_uid == (uid_t)VNOVAL) ? de->d.uid : vap->va_uid;
		ngid = (vap->va_gid == (gid_t)VNOVAL) ? de->d.gid : vap->va_gid;
		if((cred->cr_uid != de->d.uid || nuid != de->d.uid ||
		    (ngid != de->d.gid && !groupmember(ngid, cred))) &&
		    !vnoperm(vp) && (err = suser_ucred(cred)) != 0)
			goto Error;
		if(nuid != de->d.uid){
			n.uid = nuid;
			op |= Owuid;
		}
		if(ngid != de->d.gid){
			n.gid = ngid;
			op |= Owgid;
		}
		/* giving a file away drops its set-id bits unless root does it */
		if((op & (Owuid|Owgid)) && cred->cr_uid != 0)
			n.mode &= ~(S_ISUID|S_ISGID);
	}
	if(vap->va_mode != VNOVAL){
		mode = gefs_va2mode(vap->va_mode);
		if(cred->cr_uid != de->d.uid && !vnoperm(vp) &&
		    (err = suser_ucred(cred)) != 0)
			goto Error;
		if(cred->cr_uid != 0 && !vnoperm(vp)){
			if(vp->v_type != VDIR && (mode & S_ISTXT)){
				err = EFTYPE;
				goto Error;
			}
			if((mode & S_ISGID) && !groupmember(n.gid, cred)){
				err = EPERM;
				goto Error;
			}
		}
		/* va_mode has only permission bits: keep DMDIR and friends */
		n.mode = (n.mode & ~ALLPERMS) | mode;
	}
	if(n.mode != de->d.mode)
		op |= Owmode;
	if((vap->va_vaflags & VA_UTIMES_CHANGE) ||
	    vap->va_atime.tv_nsec != VNOVAL ||
	    vap->va_mtime.tv_nsec != VNOVAL){
		/*
		 * Owner or root may set any time; anyone with write
		 * permission may set them to "now" (utimes(path, NULL)).
		 * vaccess() directly: VOP_ACCESS would take de->lk again.
		 */
		if(cred->cr_uid != de->d.uid && !vnoperm(vp) &&
		    (err = suser_ucred(cred)) != 0 &&
		    ((vap->va_vaflags & VA_UTIMES_NULL) == 0 ||
		    (err = vaccess(vp->v_type, de->d.mode & ALLPERMS,
		    de->d.uid, de->d.gid, VWRITE, cred)) != 0))
			goto Error;
		err = 0;
		if(vap->va_mtime.tv_nsec != VNOVAL){
			n.mtime = SEC_TO_NSEC(vap->va_mtime.tv_sec) +
			    vap->va_mtime.tv_nsec;
			if(n.mtime != de->d.mtime)
				op |= Owmtime;
		}
		if(vap->va_atime.tv_nsec != VNOVAL){
			n.atime = SEC_TO_NSEC(vap->va_atime.tv_sec) +
			    vap->va_atime.tv_nsec;
			if(n.atime != de->d.atime)
				op |= Owatime;
		}
	}
Pack:
	if(op & Owmode){
		n.qid.type = n.mode>>24;
		PACK32(p, n.mode);
		p += 4;
	}
	if(op & Owmtime){
		PACK64(p, n.mtime);
		p += 8;
	}
	if(op & Owatime){
		PACK64(p, n.atime);
		p += 8;
	}
	if(op & Owuid){
		PACK32(p, n.uid);
		p += 4;
	}
	if(op & Owgid){
		PACK32(p, n.gid);
		p += 4;
	}
	op |= Owmuid;
	n.muid = cred->cr_uid;
	PACK32(p, n.muid);
	p += 4;

	if(op & Owsize){
		if(gefs_permok(vp, de->d.mode, de->d.uid, de->d.gid, GEFS_DMWRITE) == -1){
			err = EPERM;
			goto Error;
		}
	}
	opbuf[0] = op;
	/* a deleted file has no entry to store this in */
	if(!de->gone && nfl != fl){
		/*
		 * Flags have no Owstat bit: a kernel without this code
		 * would misread one. Write the whole entry instead; its
		 * value is the packdval() layout for Kent and Kino alike.
		 */
		mb[nm].op = Oinsert;
		mb[nm].p.k = de->mk;
		mb[nm].p.v.v = strs;
		mb[nm].p.v.nv = packdval(strs, Kvmax, &n) - strs;
		nm++;
	}else if(!de->gone){
		mb[nm].op = Owstat;
		mb[nm].p.k = de->mk;	/* metadata key: == k unless hard-linked */
		mb[nm].p.v.v = opbuf;
		mb[nm].p.v.nv = p - opbuf;
		nm++;
	}
	err = (nm > 0) ? gefs_upsert(mnt, mb, nm) : 0;
	if(op & Owsize)
		gefs_mapclr(de);
	if(err != 0)
		goto Error;

	de->d = n;
	if(am != NULL)
		de->trunc = 1;		/* sweep clears it and wakes the waiters */
//Noupdate:
	err = 0;
Error:
	if(err != 0 && am != NULL){
		gefs_freeamsg(am);
		am = NULL;
	}
	if(err != 0 && tbp.addr != -1 && !fs->rdonly)
		gefs_freebp(fs, agetp(&mnt->root), tbp);
	free(strs, M_TEMP, 65536);
	free(opbuf, M_TEMP, Kvmax);
	rw_exit(&de->lk);
	rw_exit(&fs->mutlk);
	gefs_epochclean(fs);
	if(am != NULL)
		gefs_chsend(fs->admchan, am);
	if(resize){
		gefs_setsize(vp, de);
		gefs_vnpuncache(vp);
	}
	return err;
}

/*
 * Before the directory qid moves into the directory up: EINVAL if up is
 * qid itself or somewhere below it, which would cut both off from the
 * root. Caller holds fs->mutlk until the move is done, so that another
 * one can't make it wrong.
 */
static int
gefs_checkpath(Gefs *fs, Mount *mnt, vlong qid, vlong up)
{
	char *buf, *name;
	int i, err;
	Tree *t;

	err = 0;
	t = agetp(&mnt->root);
	buf = malloc(Kvmax, M_TEMP, M_WAITOK);
	for(i = 0; up != -1; i++){
		if(up == qid){
			err = EINVAL;
			break;
		}
		/* in a loop already, made when nothing checked for it */
		if(i == 65536){
			err = ELOOP;
			break;
		}
		if((err = gefs_findparent(fs, t, up, &up, &name, buf, Kvmax)) != 0)
			break;
	}
	free(buf, M_TEMP, Kvmax);
	return err;
}

int
gefs_rename(void *v)
{
	struct vop_rename_args *ap = v;
	struct vnode *fdvp = ap->a_fdvp;
	struct vnode *fvp = ap->a_fvp;
	struct vnode *tdvp = ap->a_tdvp;
	struct vnode *tvp = ap->a_tvp;
	struct componentname *fn = ap->a_fcnp;
	struct componentname *tn = ap->a_tcnp;
	char fkbuf[Maxent], tkbuf[Maxent], hkbuf[9], hvbuf[8], okbuf[9];
	char tbuf[Touchsz], tbuf2[Touchsz];
	Key fk, tk;	/* source and target name keys (not de->k: links share the Dent) */
	char *nbuf, *rnbuf, *upbuf;
	int error, orphan, isdir, ok, replaced;
	Dent *de, *tde, *tpde, *fpde;
	Mount *mnt;
	Gefs *fs;
	Xdir n;
	Msg mb[10];
	Key k;
	int nm;

	nm = 0;
	orphan = 0;
	de = fvp->v_data;
	tpde = tdvp->v_data;
	mnt = fvp->v_mount->mnt_data;
	fs = mnt->fs;
	tde = NULL;

Again:
	/*
	 * Both names are links to the same file: POSIX says rename
	 * does nothing. The VFS's fvp == tvp check misses this because
	 * gefs gives every lookup its own vnode; they share the Dent.
	 */
	if(tvp != NULL && tvp->v_data == fvp->v_data){
		if(tdvp == tvp)
			vrele(tdvp);
		else
			vput(tdvp);
		vput(tvp);
		vrele(fdvp);
		vrele(fvp);
		return 0;
	}
	dkey(&fk, ((Dent*)fdvp->v_data)->d.qid.path,
	    fn->cn_nameptr, fn->cn_namelen, fkbuf, sizeof(fkbuf));
	dkey(&tk, tpde->d.qid.path, tn->cn_nameptr, tn->cn_namelen,
	    tkbuf, sizeof(tkbuf));

	error = gefs_admit(fs, 0, 0);
	/* taken before the target block so tde->nlink is read under the lock */
	rw_enter(&fs->mutlk, RW_WRITE);

	if(error == 0 && tpde->gone)
		error = ENOENT;
	if(error == 0 &&
	    (error = gefs_samename(fs, mnt, &fk, de->d.qid.path)) == ERESTART)
		error = ENOENT;
	if(error == 0 &&
	    (error = gefs_samename(fs, mnt, &tk, tvp == NULL ? -1 :
	    ((Dent*)tvp->v_data)->d.qid.path)) == ERESTART){
		/* the target is another file now, or gone: take that */
		error = gefs_namedent(tdvp, tn, &tde);
		rw_exit(&fs->mutlk);
		if(tvp != NULL){
			if(tdvp == tvp)
				vrele(tvp);
			else
				vput(tvp);
			tvp = NULL;
		}
		if(error == 0 &&
		    (error = gefs_dent2vp(tdvp->v_mount, mnt, tde, &tvp)) == 0){
			tde = tvp->v_data;
			if(fvp->v_type == VDIR && tvp->v_type != VDIR)
				error = ENOTDIR;
			else if(fvp->v_type != VDIR && tvp->v_type == VDIR)
				error = EISDIR;
			/* as in gefs_lookup() */
			else if((tpde->d.mode & S_ISTXT) &&
			    tn->cn_cred->cr_uid != 0 &&
			    tn->cn_cred->cr_uid != tpde->d.uid &&
			    tn->cn_cred->cr_uid != tde->d.uid)
				error = EPERM;
			else
				gefs_vnpuncache(tvp);
		}
		tde = NULL;
		if(error == 0 || error == ENOENT)
			goto Again;
		rw_enter(&fs->mutlk, RW_WRITE);
	}
	if(error == 0 && (de->d.qid.type & GEFS_QTDIR) && fdvp != tdvp)
		error = gefs_checkpath(fs, mnt, de->d.qid.path,
		    tpde->d.qid.path);
	/* a directory may only replace an empty one */
	if(error == 0 && tvp != NULL &&
	    (((Dent*)tvp->v_data)->d.qid.type & GEFS_QTDIR))
		error = gefs_dirempty(fs, mnt, tvp->v_data);
	/* as ufs_rename: immutable and append-only names stay where they are */
	if(error == 0 && ((gefs_vaflags(&de->d) & (IMMUTABLE|APPEND)) ||
	    (gefs_vaflags(&((Dent*)fdvp->v_data)->d) & APPEND)))
		error = EPERM;
	if(error == 0 && tvp != NULL &&
	    ((gefs_vaflags(&((Dent*)tvp->v_data)->d) & (IMMUTABLE|APPEND)) ||
	    (gefs_vaflags(&tpde->d) & APPEND)))
		error = EPERM;
	if(error != 0){
		rw_exit(&fs->mutlk);
		if(tdvp == tvp)
			vrele(tdvp);
		else
			vput(tdvp);
		if(tvp != NULL)
			vput(tvp);
		vrele(fdvp);
		vrele(fvp);
		return error;
	}

	if(tvp != NULL){
		tde = tvp->v_data;
		mb[nm].op = Odelete;
		mb[nm].p.k = tk;
		mb[nm].p.v.v = nil;
		mb[nm].p.v.nv = 0;
		nm++;

		hkbuf[0] = Khref;
		PACK64(hkbuf+1, tde->d.qid.path);
		if((tde->d.flag & GEFS_FREFCNT) && tde->nlink > 1){
			/* target has other names: drop one reference, keep the data */
			PACK64(hvbuf, tde->nlink - 1);
			mb[nm].op = Oinsert;
			mb[nm].p.k.k = hkbuf;
			mb[nm].p.k.nk = sizeof(hkbuf);
			mb[nm].p.v.v = hvbuf;
			mb[nm].p.v.nv = sizeof(hvbuf);
			nm++;
		}else{
			if(tde->d.flag & GEFS_FREFCNT){
				/* target's last name: drop Kino and Khref too */
				mb[nm].op = Odelete;
				mb[nm].p.k = tde->mk;
				mb[nm].p.v.v = nil;
				mb[nm].p.v.nv = 0;
				nm++;
				mb[nm].op = Odelete;
				mb[nm].p.k.k = hkbuf;
				mb[nm].p.k.nk = sizeof(hkbuf);
				mb[nm].p.v.v = nil;
				mb[nm].p.v.nv = 0;
				nm++;
			}
			/* as in gefs_remove1(); gefs_inactive() does the rest */
			if(tde->d.qid.type & GEFS_QTDIR){
				packsuper(okbuf, sizeof(okbuf), tde->d.qid.path);
				mb[nm].op = Oclobber;
				mb[nm].p.k.k = okbuf;
				mb[nm].p.k.nk = Upksz;
				mb[nm].p.v.v = nil;
				mb[nm].p.v.nv = 0;
				nm++;
			}else if(tde->d.length > 0 || tvp->v_usecount > 1){
				gefs_orphmsg(&mb[nm++], tde->d.qid.path, okbuf);
				orphan = 1;
			}
		}
	}

	rw_enter(&de->lk, RW_WRITE);

	nbuf = malloc(tn->cn_namelen+1, M_TEMP, M_WAITOK);
	rnbuf = malloc(Kvmax, M_TEMP, M_WAITOK);
	upbuf = malloc(Kvmax, M_TEMP, M_WAITOK);
	strlcpy(nbuf, tn->cn_nameptr, tn->cn_namelen+1);
	n = de->d;
	n.name = nbuf;

	mb[nm].op = Oclobber;
	mb[nm].p.k = fk;
	mb[nm].p.v.v = nil;
	mb[nm].p.v.nv = 0;
	nm++;

	mb[nm].op = Oinsert;
	dir2kv(tpde->d.qid.path, &n, &mb[nm].p, rnbuf, Kvmax);
	k = mb[nm].p.k;
	nm++;

	if(de->d.qid.type & GEFS_QTDIR){
		packsuper(upbuf, Kvmax, de->d.qid.path);
		mb[nm].op = Oinsert;
		mb[nm].p.k.k = upbuf;
		mb[nm].p.k.nk = Upksz;
		mb[nm].p.v.v = mb[nm-1].p.k.k;
		mb[nm].p.v.nv = mb[nm-1].p.k.nk;
		nm++;
	}

	/* both directories changed */
	gefs_touch(fdvp->v_data, &mb[nm++], tbuf);
	if(tdvp->v_data != fdvp->v_data)
		gefs_touch(tpde, &mb[nm++], tbuf2);
	assert(nm <= nelem(mb));
	/* a directory leaves fdvp for tdvp, and may take an empty one's place */
	isdir = (de->d.qid.type & GEFS_QTDIR) != 0;
	fpde = fdvp->v_data;
	if(isdir){
		subbegin(fpde);
		if(tpde != fpde)
			subbegin(tpde);
	}
	error = gefs_upsert(mnt, mb, nm);
	if(isdir){
		ok = (error == 0);
		replaced = (tvp != NULL && tvp->v_type == VDIR);
		if(tpde != fpde){
			subend(fpde, -ok);
			subend(tpde, ok - (ok && replaced));
		}else
			subend(fpde, -(ok && replaced));
	}
	if(error == 0){
		gefs_cpkey(&de->k, &k, de->buf, sizeof(de->buf));
		de->d.name = de->buf + 11;
		de->up = tpde->d.qid.path;
		if(!(de->d.flag & GEFS_FREFCNT))
			de->mk = de->k;
		membar_producer();
		atomic_add_int_nv(&mnt->nremove, 1);
		gefs_namechg(mnt, fdvp, fn);
		gefs_namechg(mnt, tdvp, tn);
		/* a directory that moved has another ".." */
		if(fvp->v_type == VDIR)
			gefs_uncacheall(de, NULL, 0);
		if(tvp != NULL && tvp->v_type == VDIR)
			gefs_uncacheall(tvp->v_data, NULL, 0);
	}
	rw_exit(&de->lk);
	if(error == 0 && tde != NULL){
		rw_enter(&tde->lk, RW_WRITE);
		if((tde->d.flag & GEFS_FREFCNT) && tde->nlink > 1)
			tde->nlink--;
		else
			gefs_gone(mnt, tde, orphan);
		rw_exit(&tde->lk);
	}
	rw_exit(&fs->mutlk);
	gefs_epochclean(fs);
	free(nbuf, M_TEMP, tn->cn_namelen+1);
	free(rnbuf, M_TEMP, Kvmax);
	free(upbuf, M_TEMP, Kvmax);
	if(tdvp == tvp)
		vrele(tdvp);
	else
		vput(tdvp);
	if(tvp != nil)
		vput(tvp);
	vrele(fdvp);
	vrele(fvp);
	return error;
}

/*
 * Reading ahead. It starts when a read has to wait for the disk, so that
 * files in memory don't pay for it: gefs_ramiss() starts to read the rest of
 * the request too, and some blocks after it if the file is read in order.
 * From then on, de->ramark is where gefs_ramore() starts more, long before
 * the reader gets to the end of what is on its way, and twice as much each
 * time, up to Nramax blocks. It ends when there is nothing left that isn't in
 * memory.
 *
 * The caller holds de->lk, so the blocks are the ones of the file. The fields
 * in the Dent are only hints: two who read the same file confuse them, but
 * all that can happen is that too much or too little is read.
 */
static int
gefs_rastart(Gefs *fs, Tree *t, Dent *de, vlong off, vlong end)
{
	Bptr bp;
	int n;

	n = 0;
	if(end > de->d.length)
		end = de->d.length;
	for(; off < end; off += Blksz){
		if(gefs_wbfind(de, off) != NULL)
			continue;
		/* without t, only what is known: the caller has a buffer */
		if(t == NULL){
			if(!gefs_mapget(de, off, &bp))
				break;
		}else if(gefs_findblk(fs, t, de, off, end, &bp) != 0)
			break;
		n += gefs_prefetch(fs, bp.addr);
	}
	de->raend = off;
	return n;
}

void
gefs_ramiss(Gefs *fs, Rahead *ra)
{
	Dent *de;
	vlong next, end;

	de = ra->de;
	next = ra->off + Blksz;
	end = MIN(ra->end, next + Nramax*Blksz);
	if(ra->seq){
		de->rawin = Nramin;
		end = MAX(end, next + Nramin*Blksz);
	}
	if(end <= next)
		return;
	gefs_rastart(fs, NULL, de, next, end);
	de->ramark = next;
}

static void
gefs_ramore(Gefs *fs, Tree *t, Rahead *ra)
{
	Dent *de;
	vlong next, end;

	de = ra->de;
	next = ra->off + Blksz;
	end = MIN(ra->end, next + Nramax*Blksz);
	if(ra->seq){
		de->rawin = MIN(MAX(2*de->rawin, Nramin), Nramax);
		end = MAX(end, next + de->rawin*Blksz);
	}
	de->ramark = 0;
	if(gefs_rastart(fs, t, de, MAX(next, de->raend), end) != 0)
		de->ramark = next + (de->raend - next)/2;
}

/* The block at o, for a read that goes on to end. */
Blk*
gefs_readb(Gefs *fs, Tree *t, Dent *d, vlong o, vlong end, vlong *fop,
    Rahead *ra, int *err)
{
	Wblk *w;
	Bptr bp;

	Blk *b;

	*err = 0;
	*fop = o & (Blksz-1);
	if((w = gefs_wbfind(d, o - *fop)) != NULL)
		return gefs_holdblk(w->b);
	if((b = gefs_bcget(d, o - *fop)) != NULL)
		return b;
	if((*err = gefs_findblk(fs, t, d, o - *fop, end, &bp)) != 0)
		return NULL;
	if((b = gefs_getblkra(fs, bp, GBraw, ra, err)) != NULL)
		gefs_bcput(fs, d, o - *fop, b);
	return b;
}

/*
 * read and write copy from and to user memory with de->lk held. That
 * memory may be a mapping of the same file, and then the copy faults,
 * and uvm reads the page in with VOP_READ, which wants de->lk again.
 * A second reader would be let in, but not while a writer waits: and
 * the writer waits for us. On ffs vn_read() and vn_write() hold the
 * vnode lock, and uvn_io() locks with LK_RECURSEFAIL: the page-in
 * fails with EDEADLK, and the read or write with EFAULT. gefs vnodes
 * have no lock, so we tell it here: who is copying, for which file.
 */
static void
gefs_uioenter(Dent *de, struct uio *uio, Uioproc *u)
{
	u->p = NULL;
	if(uio->uio_segflg != UIO_USERSPACE)
		return;
	u->p = curproc;
	mtx_enter(&de->uiolk);
	u->next = de->uiop;
	de->uiop = u;
	mtx_leave(&de->uiolk);
}

static void
gefs_uioleave(Dent *de, Uioproc *u)
{
	Uioproc **pp;

	if(u->p == NULL)
		return;
	mtx_enter(&de->uiolk);
	for(pp = &de->uiop; *pp != NULL; pp = &(*pp)->next)
		if(*pp == u){
			*pp = u->next;
			break;
		}
	mtx_leave(&de->uiolk);
}

/* a page-in of the file, from a copy of ours to or from it */
static int
gefs_uiomine(Dent *de, struct uio *uio)
{
	Uioproc *u;
	int mine;

	if(uio->uio_segflg != UIO_SYSSPACE || de->uiop == NULL)
		return 0;
	mine = 0;
	mtx_enter(&de->uiolk);
	for(u = de->uiop; u != NULL; u = u->next)
		if(u->p == curproc)
			mine = 1;
	mtx_leave(&de->uiolk);
	return mine;
}

int
gefs_read1(struct vnode *vp, struct uio *uio)
{
	vlong n, c, o, fo;
	Mount *mnt;
	Gefs *fs;
	Dent *de;
	Tree *t;
	Blk *b;
	Rahead ra;
	Uioproc u;
	int err;

	mnt = vp->v_mount->mnt_data;
	fs = mnt->fs;
	de = vp->v_data;
	if(gefs_uiomine(de, uio))
		return EDEADLK;		/* see gefs_uioenter() */
	gefs_epochstart(fs);
	err = 0;
	rw_enter(&de->lk, RW_READ);
	gefs_uioenter(de, uio, &u);
	if(uio->uio_offset >= de->d.length){
		gefs_uioleave(de, &u);
		rw_exit(&de->lk);
		gefs_epochend(fs);
		return 0;
	}
	t = mnt->root;
	c = uio->uio_resid;
	o = uio->uio_offset;
	if(o + c > de->d.length)
		c = de->d.length - o;
	ra.de = de;
	ra.end = o + c;
	/* not for the first bytes of a file: there may be no more reads */
	ra.seq = (o == 0) ? c >= Blksz : o == de->ranext;
	if(!ra.seq || o == 0)
		de->ramark = 0;
	de->ranext = ra.end;
	while(c > 0){
		ra.off = o & ~(vlong)(Blksz-1);
		if(de->ramark != 0 && o >= de->ramark)
			gefs_ramore(fs, t, &ra);
		b = gefs_readb(fs, t, de, o, ra.end, &fo, &ra, &err);
		if(b == NULL && err != ENOENT){
			gefs_uioleave(de, &u);
			rw_exit(&de->lk);
			gefs_epochend(fs);
			return err;
		}
		n = Blksz - fo;
		if(n > c)
			n = c;
		if(b == nil)
			err = uiomove((char *)zeroblock + fo, n, uio);
		else{
			Pstart(t0);
			err = uiomove(b->data + fo, n, uio);
			Pend(PFcopyio, t0);
			gefs_dropblk(fs, b);
		}
		if(err)
			break;
		o += n;
		c -= n;
	}
	gefs_uioleave(de, &u);
	rw_exit(&de->lk);
	gefs_epochend(fs);
	return err;
}


int
gefs_read(void *v)
{
	struct vop_read_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	int err;
	Pstart(t0);

	err = gefs_read1(vp, uio);
	Pend(PFread, t0);
	return err;
}

/*
 * readdir offsets: 0 is the start, 1 is after ".", 2 after "..", and
 * after a name it is this cookie. Names are kept in order of length,
 * then bytes, not by cookie; so a reader is found again by the cookie
 * in de->dcur, which has its name, and only when that is gone by
 * looking for the cookie from the start.
 */
static vlong
dircookie(char *name, int n)
{
	uint64_t h, w;

	h = 0xcbf29ce484222325ULL ^ n;
	for(; n >= 8; n -= 8, name += 8){
		__builtin_memcpy(&w, name, 8);
		h = (h ^ w) * 0x100000001b3ULL;
		h ^= h >> 29;
	}
	for(; n > 0; n--, name++)
		h = (h ^ (uchar)*name) * 0x100000001b3ULL;
	h ^= h >> 32;
	h *= 0x9e3779b97f4a7c15ULL;
	h ^= h >> 29;
	return (h & ((1ULL<<62) - 1)) + 3;
}

static int
dirtype(Kvp *kv)
{
	char *v;

	v = kv->v.v;
	if(UNPACK64(v) & GEFS_FSYMLINK)
		return DT_LNK;
	if((UNPACK64(v) & GEFS_FDEVNOD) && kv->v.nv >= 65)
		switch(UNPACK32(v + 61)){	/* see packdval() */
		case GEFS_DEVBLK:	return DT_BLK;
		case GEFS_DEVCHR:	return DT_CHR;
		case GEFS_DEVSOCK:	return DT_SOCK;
		case GEFS_DEVFIFO:	return DT_FIFO;
		}
	if(UNPACK32(v + 21) & GEFS_DMDIR)
		return DT_DIR;
	return DT_REG;
}

static int
putdirent(char *p, uvlong ino, int type, char *name, int n, vlong off)
{
	struct dirent *dp;
	int reclen;

	dp = (struct dirent *)p;
	reclen = DIRENT_RECSIZE(n);
	dp->d_fileno = ino;
	dp->d_off = off;
	dp->d_reclen = reclen;
	dp->d_type = type;
	dp->d_namlen = n;
	memset(dp->__d_padding, 0, sizeof(dp->__d_padding));
	memcpy(dp->d_name, name, n);
	memset(dp->d_name + n, 0, reclen - offsetof(struct dirent, d_name) - n);
	return reclen;
}

/* remember where a reader is; dc is where it was, if known */
static void
savedcur(Dent *de, Dcur *dc, vlong off, char *name, int n)
{
	if(dc == nil){
		if(de->dcur == nil
		&& (de->dcur = malloc(Ndcur*sizeof(Dcur), M_TEMP,
		    M_NOWAIT | M_ZERO)) == nil)
			return;
		dc = &de->dcur[de->ndcur];
		de->ndcur = (de->ndcur + 1) % Ndcur;
	}
	dc->cookie = off;
	dc->nname = n;
	memcpy(dc->name, name, n);
}

int
gefs_readdir(void *v)
{
	struct vop_readdir_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	char pfx[Dpfxsz], last[Maxent], *buf, *name, *ek, *lastp;
	int i, n, nbuf, nname, nlast, reclen, found, err;
	vlong off, c;
	Mount *mnt;
	Dcur *dc;
	Gefs *fs;
	Dent *de;
	Scan *s;

	if(uio->uio_rw != UIO_READ || uio->uio_offset < 0)
		return EINVAL;
	mnt = vp->v_mount->mnt_data;
	fs = mnt->fs;
	de = vp->v_data;
	off = uio->uio_offset;
	nbuf = MIN(uio->uio_resid, MAXALLOCSAVE);	/* malloc keeps those */
	buf = malloc(nbuf, M_TEMP, M_WAITOK);
	s = malloc(sizeof(Scan), M_TEMP, M_WAITOK);
	n = 0;
	nlast = -1;
	lastp = nil;
	err = 0;
	gefs_epochstart(fs);
	rw_enter(&de->lk, RW_WRITE);

	if(nbuf < 2*DIRENT_RECSIZE(2)){
		err = EINVAL;
		goto Unlock;
	}
	if(off == 0){
		n += putdirent(buf + n, gefs_ino(de->d.qid.path), DT_DIR,
		    ".", 1, 1);
		off = 1;
	}
	if(off == 1){
		n += putdirent(buf + n,
		    gefs_ino(de->up == -1 ? de->d.qid.path : de->up),
		    DT_DIR, "..", 2, 2);
		off = 2;
	}

	packdkey(pfx, sizeof(pfx), de->d.qid.path, nil, 0);
	gefs_btnewscan(s, pfx, sizeof(pfx));
	s->ra = 1;
	dc = nil;
	found = 1;
	if(off > 2){
		for(i = 0; de->dcur != nil && i < Ndcur; i++)
			if(de->dcur[i].cookie == off)
				dc = &de->dcur[i];
		if(dc != nil){
			/* go on after that name, even if it is gone */
			ek = packdkey(s->kvbuf, sizeof(s->kvbuf),
			    de->d.qid.path, dc->name, dc->nname);
			s->kv.k.k = s->kvbuf;
			s->kv.k.nk = ek - s->kvbuf;
			s->first = 0;
		}else
			found = 0;
	}
	err = gefs_btenter(fs, mnt->root, s);
	while(err == 0){
		if(gefs_btnext(fs, s, &s->kv, &err) == 0){
			if(err == 0)
				*ap->a_eofflag = 1;
			break;
		}
		nname = UNPACK16(s->kv.k.k + Dpfxsz);
		name = s->kv.k.k + Dpfxsz + 2;
		c = dircookie(name, nname);
		if(!found){
			found = (c == off);
			continue;
		}
		reclen = DIRENT_RECSIZE(nname);
		if(reclen > uio->uio_resid - n)
			break;
		if(n + reclen > nbuf){
			if(lastp != nil){
				memcpy(last, lastp, nlast);
				lastp = nil;
			}
			if((err = uiomove(buf, n, uio)) != 0)
				break;
			n = 0;
		}
		lastp = ((struct dirent *)(buf + n))->d_name;
		nlast = nname;
		n += putdirent(buf + n, gefs_ino(UNPACK64(s->kv.v.v + 8)),
		    dirtype(&s->kv), name, nname, c);
		off = c;
	}
	if(lastp != nil)
		memcpy(last, lastp, nlast);
	if(s->path != nil)
		gefs_btexit(fs, s);
	if(err == 0 && n > 0)
		err = uiomove(buf, n, uio);
	if(err == 0){
		uio->uio_offset = off;
		if(nlast >= 0)
			savedcur(de, dc, off, last, nlast);
	}
Unlock:
	rw_exit(&de->lk);
	gefs_epochend(fs);
	free(s, M_TEMP, sizeof(Scan));
	free(buf, M_TEMP, nbuf);
	return err;
}

int
gefs_fsync(void *v)
{
	struct vop_fsync_args *ap = v;
	struct vnode *vp = ap->a_vp;
	Mount *mnt;

	mnt = vp->v_mount->mnt_data;
	return gefs_commit(mnt->fs);
}

int
gefs_inactive(void *v)
{
	struct vop_inactive_args *ap = v;
	struct vnode *vp = ap->a_vp;
	Dent *de = vp->v_data;
	Mount *mnt;
	Amsg *am;
	Dvp *dv;
	int last, inuse;

	/*
	 * Deleted, and this was the last user: now its data can go. The
	 * snapshot may be mounted elsewhere too, with a vnode of its own
	 * there still in use; then the last vrele() of that one does it.
	 */
	last = 0;
	if(de != NULL && de->gone && de->orphan){
		rw_enter(&de->vlk, RW_WRITE);
		last = de->orphan;
		for(dv = de->vps; dv != NULL; dv = dv->next)
			if(dv->vp != vp && dv->vp->v_usecount > 0)
				last = 0;
		if(last)
			de->orphan = 0;
		rw_exit(&de->vlk);
	}
	/*
	 * Nobody reads the file or directory now: where readers were in
	 * a directory is no use, and held blocks of a file only take
	 * buffers (gefs_bcput()). A deleted one's are let go before its
	 * data is cleared below.
	 */
	if(de != NULL && (de->dcur != NULL || atomic_load_int(&de->fs->nbc))){
		rw_enter(&de->vlk, RW_READ);
		inuse = 0;
		for(dv = de->vps; dv != NULL; dv = dv->next)
			if(dv->vp != vp && dv->vp->v_usecount > 0)
				inuse = 1;
		rw_exit(&de->vlk);
		if(!inuse || last){
			rw_enter(&de->lk, RW_WRITE);
			free(de->dcur, M_TEMP, Ndcur*sizeof(Dcur));
			de->dcur = NULL;
			de->ndcur = 0;
			gefs_bcdrop(de);
			rw_exit(&de->lk);
		}
	}
	if(last){
		mnt = vp->v_mount->mnt_data;
		am = emalloc(sizeof(Amsg), 1);
		atomic_add_int_nv(&mnt->ref, 1);
		am->op = AOclear;
		am->mnt = mnt;
		am->qpath = de->d.qid.path;
		am->off = 0;
		am->end = de->d.length;
		am->orphan = 1;
		gefs_chsend(mnt->fs->admchan, am);
	}
	VOP_UNLOCK(vp);
	return 0;
}

int
gefs_reclaim(void *v)
{
	struct vop_reclaim_args *ap = v;
	struct vnode *vp = ap->a_vp;
	Dent *dent = vp->v_data;
	Mount *mnt = vp->v_mount->mnt_data;
	Dvp *dv, **pdv;

	/* detach from the Dent so the next lookup makes a new vnode */
	dv = NULL;
	if(dent != NULL){
		rw_enter(&dent->vlk, RW_WRITE);
		for(pdv = &dent->vps; (dv = *pdv) != NULL; pdv = &dv->next){
			if(dv->vp == vp){
				*pdv = dv->next;
				dent->nvp--;
				break;
			}
		}
		rw_exit(&dent->vlk);
		free(dv, M_TEMP, sizeof(Dvp));
	}
	vp->v_data = NULL;
	cache_purge(vp);
	if(dent != NULL)
		gefs_clunkdent(mnt, dent);
#ifdef FIFO
	if(vp->v_op == &gefs_fifoops)
		return fifo_reclaim(v);
#endif
	return 0;
}

const struct vops gefs_vops = {
	.vop_lookup	= gefs_lookup,
	.vop_create	= gefs_create,
	.vop_mknod	= gefs_mknod,
	.vop_open	= gefs_open,
	.vop_close	= gefs_close,
	.vop_access	= gefs_access,
	.vop_getattr	= gefs_getattr,
	.vop_setattr	= gefs_setattr,
	.vop_read	= gefs_read,
	.vop_write	= gefs_write,
	.vop_ioctl	= gefs_ioctl,
	.vop_kqfilter	= (void *)eopnotsupp,
	.vop_revoke	= vop_generic_revoke,
	.vop_fsync	= gefs_fsync,
	.vop_remove	= gefs_remove,
	//.vop_link	= (void *)eopnotsupp,
	.vop_link = gefs_link,
	.vop_rename	= gefs_rename,
	.vop_mkdir	= gefs_mkdir,
	.vop_rmdir	= gefs_rmdir,
	.vop_symlink	= gefs_symlink,
	.vop_readdir	= gefs_readdir,
	.vop_readlink	= gefs_readlink,
	.vop_abortop	= vop_generic_abortop,
	.vop_inactive	= gefs_inactive,
	.vop_reclaim	= gefs_reclaim,
	.vop_lock	= nullop,
	.vop_unlock	= nullop,
	.vop_bmap	= vop_generic_bmap,
	.vop_strategy	= (void *)eopnotsupp,
	.vop_print	= NULL,
	.vop_islocked	= nullop,
	.vop_pathconf	= (void *)eopnotsupp,
	.vop_advlock	= gefs_advlock,
	.vop_bwrite	= vop_generic_bwrite,
};

const struct vops gefs_devops = {
	.vop_close	= gefs_close,
	.vop_access	= gefs_access,
	.vop_getattr	= gefs_getattr,
	.vop_setattr	= gefs_setattr,
	/*
	 * Must be spec_fsync: fsync of a device node flushes the buffers
	 * cached on the device.  Another file system mounted from a node on
	 * gefs (/dev/sd2d on a gefs root) depends on that to order its
	 * writes; gefs_fsync only syncs gefs and left hammer2 writing a
	 * volume header whose metadata never reached the disk.
	 */
	.vop_fsync	= spec_fsync,
	.vop_inactive	= gefs_inactive,
	.vop_reclaim	= gefs_reclaim,
	.vop_lock	= nullop,
	.vop_unlock	= nullop,
	.vop_print	= NULL,
	.vop_islocked	= nullop,

	/* XXX: Keep in sync with spec_vops */
	.vop_lookup	= vop_generic_lookup,
	.vop_create	= vop_generic_badop,
	.vop_mknod	= vop_generic_badop,
	.vop_open	= spec_open,
	.vop_ioctl	= spec_ioctl,
	.vop_read	= spec_read,
	.vop_write	= spec_write,
	.vop_kqfilter	= spec_kqfilter,
	.vop_revoke	= vop_generic_revoke,
	.vop_remove	= vop_generic_badop,
	.vop_link	= vop_generic_badop,
	.vop_rename	= vop_generic_badop,
	.vop_mkdir	= vop_generic_badop,
	.vop_rmdir	= vop_generic_badop,
	.vop_symlink	= vop_generic_badop,
	.vop_readdir	= vop_generic_badop,
	.vop_readlink	= vop_generic_badop,
	.vop_abortop	= vop_generic_badop,
	.vop_bmap	= vop_generic_bmap,
	.vop_strategy	= spec_strategy,
	.vop_pathconf	= spec_pathconf,
	.vop_advlock	= spec_advlock,
	.vop_bwrite	= vop_generic_bwrite,
};

#ifdef FIFO
const struct vops gefs_fifoops = {
	.vop_close	= gefs_close,
	.vop_access	= gefs_access,
	.vop_getattr	= gefs_getattr,
	.vop_setattr	= gefs_setattr,
	.vop_fsync	= gefs_fsync,
	.vop_inactive	= gefs_inactive,
	.vop_reclaim	= gefs_reclaim,
	.vop_lock	= nullop,
	.vop_unlock	= nullop,
	.vop_print	= NULL,
	.vop_islocked	= nullop,

	/* XXX: Keep in sync with fifo_vops */
	.vop_lookup	= vop_generic_lookup,
	.vop_create	= vop_generic_badop,
	.vop_mknod	= vop_generic_badop,
	.vop_read	= fifo_read,
	.vop_write	= fifo_write,
	.vop_open	= fifo_open,
	.vop_ioctl	= fifo_ioctl,
	.vop_kqfilter	= fifo_kqfilter,
	.vop_revoke	= vop_generic_revoke,
	.vop_remove	= vop_generic_badop,
	.vop_link	= vop_generic_badop,
	.vop_rename	= vop_generic_badop,
	.vop_mkdir	= vop_generic_badop,
	.vop_rmdir	= vop_generic_badop,
	.vop_symlink	= vop_generic_badop,
	.vop_readdir	= vop_generic_badop,
	.vop_readlink	= vop_generic_badop,
	.vop_abortop	= vop_generic_badop,
	.vop_bmap	= vop_generic_bmap,
	.vop_strategy	= vop_generic_badop,
	.vop_pathconf	= fifo_pathconf,
	.vop_advlock	= fifo_advlock
};
#endif /* FIFO */
