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
#include <miscfs/fifofs/fifo.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

const char zeroblock[Blksz];

const struct vops gefs_vops;
const struct vops gefs_devops;
const struct vops gefs_fifoops;
int gefs_read1(struct vnode *vp, struct uio *uio);

int
gefs_upsert(Mount *mnt, Msg *m, int nm)
{
	Tree *r;

	if(!(mnt->flag & Lmut))
		return EROFS;
	r = agetp(&mnt->root);
	if(r->nlbl != 1 || r->nref != 0) {
		r = gefs_updatesnap(r, mnt->name, mnt->flag);
		atomic_swap_ptr(&mnt->root, r);
	}
	return gefs_btupsert(r, m, nm);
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
	de->ref = 1;
	de->up = pqid;
	e = packdkey(de->buf, sizeof(de->buf), pqid, d->name, strlen(d->name));
	de->k.k = de->buf;
	de->k.nk = e - de->buf;
	de->d.name = de->buf + 11;
	de->next = mnt->dtab[h];
	rw_init(&de->lk, IPL_NONE);
	mnt->dtab[h] = de;
Out:
	rw_exit(&mnt->dtablk);
	return de;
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
	rw_exit(&mnt->dtablk);
	free(de->scan, M_TEMP, sizeof(Scan));
	free(de, M_TEMP, sizeof(Dent));
}

Mount*
gefs_getmount(char *name)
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
	if((t = gefs_opensnap(name, &flg)) == nil){
		rw_exit(&fs->mountlk);
		free(mnt, M_TEMP, sizeof(*mnt));
		return NULL;
	}
	mnt->flag = flg;
	atomic_swap_ptr(&mnt->root, t);
	mnt->next = hd;
//	loadautos(mnt);

	atomic_swap_ptr(&fs->mounts, mnt);
	rw_exit(&fs->mountlk);
	return mnt;
}

void
gefs_clunkmount(Mount *mnt)
{
	Mount *p, **pp;

	if(mnt == nil)
		return;
	rw_enter(&fs->mountlk, RW_WRITE);
	if(atomic_add_int_nv(&mnt->ref, -1) == 0){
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
		gefs_limbo(DFmnt, (Limbo*)p);
	}
	rw_exit(&fs->mountlk);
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
gefs_findparent(Tree *t, vlong up, vlong *qpath, char **name, char *buf, int nbuf)
{
	char *p, kbuf[Keymax];
	Kvp kv;
	Key k;

	p = packsuper(kbuf, sizeof(kbuf), up);
	k.k = kbuf;
	k.nk = p - kbuf;
	if(btlookup(t, &k, &kv, buf, nbuf) != 0)
		return ENOENT;
	*name = unpackdkey(kv.v.v, kv.v.nv, qpath);
	return 0;
}

int
gefs_vget(struct mount *mp, ino_t ino, struct vnode **vpp)
{
	int e;

	if ((e = getnewvnode(VT_GEFS, mp, &gefs_vops, vpp)) != 0) 
		*vpp = NULL;
	return e;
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
		break;
#else
		return (EOPNOTSUPP);
#endif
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
	struct vnode *dvp = ap->a_dvp;
	struct vnode **vpp = ap->a_vpp;
	struct componentname *cnp = ap->a_cnp;
	int nname, err;
	vlong qpath, up;
	Dent *dent;
	Mount *mnt;
	Tree *t;
	Xdir d;
	Kvp kv;
	Key k;

	err = ENOENT;
	*vpp = NULL;
//	o = dvp->v_data;
	gefs_epochstart();
//	rw_enter(&o->lk, RW_READ);
	mnt = dvp->v_mount->mnt_data;
	t = agetp(&mnt->root);
	dent = dvp->v_data;
	rw_enter(&dent->lk, RW_READ);
	up = dent->up;
	qpath = dent->d.qid.path;
	d = dent->d;
	rw_exit(&dent->lk);
	name = cnp->cn_nameptr;
	nname = cnp->cn_namelen;
	if(nname > Maxname){
		err = ENAMETOOLONG;
		goto Out;
	}
	if((err = cache_lookup(dvp, vpp, cnp)) != -1)
		goto Out;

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
		err = gefs_findparent(t, up, &qpath, &name, kbuf, sizeof(kbuf));
		if (err != 0)
			goto Out;
		dkey(&k, qpath, name, strlen(name), kbuf, sizeof(kbuf));
	}else{
		dkey(&k, qpath, name, nname, kbuf, sizeof(kbuf));
	}
	if((err = btlookup(t, &k, &kv, kvbuf, sizeof(kvbuf))) != 0){
		if(err == ENOENT &&
		    (cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME) &&
		    (cnp->cn_flags & ISLASTCN)){
			if((err = VOP_ACCESS(dvp, VWRITE, cnp->cn_cred, curproc)) != 0)
				goto Out;
			cnp->cn_flags |= SAVENAME;
			err = EJUSTRETURN;
		}
		goto Out;
	}
	kv2dir(&kv, &d);
	if((dent = gefs_getdent(mnt, qpath, &d)) == NULL) {
		err = ENOENT;
		goto Out;
	}
//	f = gefs_dupfid(o);
//	rw_enter(&f->lk, RW_READ);
//	gefs_clunkdent(f->mnt, f->dent);
//	gefs_clunkdent(f->mnt, f->dir);
	if((err = VFS_VGET(dvp->v_mount, d.qid.path, vpp)) != 0){
		gefs_clunkdent(mnt, dent);
		*vpp = nil;
		goto Out;
	}
	(*vpp)->v_data = dent;
	if(dent->d.qid.type & GEFS_QTDIR)
		(*vpp)->v_type = VDIR;
	else if(dent->d.flag & GEFS_FSYMLINK)
		(*vpp)->v_type = VLNK;
	else if(dent->d.flag & GEFS_FDEVNOD)
		gefs_devinit(vpp, dent);
	else
		(*vpp)->v_type = VREG;
	if(!(cnp->cn_flags&LOCKPARENT)||!(cnp->cn_flags&ISLASTCN))
		VOP_UNLOCK(dvp);
	err = 0;
Out:
	gefs_epochend();
//	rw_exit(&o->lk);
	return err;
}

int
gefs_open(void *v)
{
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
	return 0;
}

void
gefs_touch(Dent *de, Msg *msg)
{
	rw_enter(&de->lk, RW_WRITE);
	de->d.qid.vers++;
	msg->op = Owstat;
	msg->p.k = de->k;
	msg->p.v.v = "\0";
	msg->p.v.nv = 1;
	rw_exit(&de->lk);
}

int
gefs_create1(struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp, struct vattr *vap,
    int qtype, uvlong flag, vlong len, int devt, dev_t rdev)
{
	char *p, buf[Kvmax], upkbuf[Keymax], upvbuf[Maxent], name[Keymax];
	struct timespec now;
	int nm, dgid, perm, err;
	Mount *mnt;
	Dent *de, *pde;
	Msg mb[3];
	Xdir d;

	perm = vap->va_mode & 0777;
	if(vap->va_type == VDIR || (qtype & GEFS_QTDIR))
		perm |= GEFS_DMDIR;

	pde = dvp->v_data;
	mnt = dvp->v_mount->mnt_data;
//	rw_enter(&f->lk, RW_WRITE);
//	de = f->dent;
	rw_enter(&pde->lk, RW_READ);
	if(fs->nextqid >= Qdump){
		err = ENOSPC;
		goto error;
	}
	if(pde->gone){
		err = EINVAL;
		goto error;
	}
	if((pde->d.mode & GEFS_DMDIR) == 0){
		err = ENOTDIR;
		goto error;
	}
	dgid = pde->d.gid;
	rw_exit(&pde->lk);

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
	gefs_touch(pde, &mb[nm++]);
	assert(nm <= nelem(mb));
	if ((err = gefs_upsert(mnt, mb, nm)) != 0)
		goto ecreate;

	if((err = VFS_VGET(dvp->v_mount, d.qid.path, vpp)) != 0){
		*vpp = nil;
		goto ecreate;
	}
	if ((de = gefs_getdent(mnt, pde->d.qid.path, &d)) == NULL) {
		err = ENOENT;
		goto ecreate;
	}
//	n = gefs_dupfid(f);
//	n->pqpath = f->qpath;
//	n->qpath = d.qid.path;
//	n->dent = de;
//	n->duid = duid;
//	n->dgid = dgid;
//	n->dmode = dmode;

	if((cnp->cn_flags & SAVESTART) == 0)
		pool_put(&namei_pool, cnp->cn_pnbuf);
	(*vpp)->v_data = de;
	if(de->d.qid.type & GEFS_QTDIR)
		(*vpp)->v_type = VDIR;
	else if(de->d.flag & GEFS_FSYMLINK)
		(*vpp)->v_type = VLNK;
	else if(de->d.flag & GEFS_FDEVNOD)
		(*vpp)->v_type = gefs_d2v(de->d.devt);
	else
		(*vpp)->v_type = VREG;
//	rw_exit(&f->lk);
	return 0;

error:
	rw_exit(&pde->lk);
ecreate:
//	rw_exit(&f->lk);
	gefs_epochclean();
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

	mnt = vp->v_mount->mnt_data;
	dent = vp->v_data;
	if(len+1 >= Blksz)
		return EINVAL;
	r = agetp(&mnt->root);
	if ((b = gefs_newdblk(r, dent->d.qid.path, 0)) == NULL)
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
	gefs_enqueue(b);
//	poperror();

	packbp(m.p.v.v, m.p.v.nv, &b->bp);
	gefs_dropblk(b);
	return gefs_upsert(mnt, &m, 1);
}

int
gefs_create(void *v)
{
	struct vop_create_args *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct vnode **vpp = ap->a_vpp;
	struct componentname *cnp = ap->a_cnp;
	struct vattr *vap = ap->a_vap;
	int err;

	rw_enter(&fs->mutlk, RW_WRITE);
	err = gefs_create1(dvp, vpp, cnp, vap, GEFS_QTFILE, 0, 0, 0, VNOVAL);
	rw_exit(&fs->mutlk);
	gefs_epochclean();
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
	int err;

	rw_enter(&fs->mutlk, RW_WRITE);
	err = gefs_create1(dvp, vpp, cnp, vap, GEFS_QTDIR, 0, 0, 0, VNOVAL);
	rw_exit(&fs->mutlk);
	gefs_epochclean();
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
	size_t len;
	int err;

	len = strlen(ap->a_target);
	rw_enter(&fs->mutlk, RW_WRITE);
	if((err = gefs_create1(dvp, vpp, cnp, vap, GEFS_QTFILE, GEFS_FSYMLINK, len, 0, VNOVAL)) == 0)
		err = gefs_writestr(*vpp, ap->a_target, len);
	rw_exit(&fs->mutlk);
	gefs_epochclean();
	if(*vpp != NULL)
		vput(*vpp);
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
	int err;

	rw_enter(&fs->mutlk, RW_WRITE);
	err = gefs_create1(dvp, vpp, cnp, vap, GEFS_QTFILE, GEFS_FDEVNOD, 0,
	    gefs_v2d(vap->va_type), vap->va_rdev);
	rw_exit(&fs->mutlk);
	gefs_epochclean();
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

int
gefs_remove1(struct vnode *dvp, struct vnode *vp)
{
//	char *e;
	char *buf;
	int nm, err;
	Msg mb[3];
	Mount *mnt;
	Amsg *am;
	Dent *dent;
	Tree *t;
	Kvp kv;

	dent = vp->v_data;
	mnt = vp->v_mount->mnt_data;
	t = agetp(&mnt->root);
	nm = 0;
	am = NULL;
	buf = malloc(Kvmax, M_TEMP, M_WAITOK|M_ZERO);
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
	if(dent->gone){
		err = EEXIST;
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
	if((err = btlookup(t, &dent->k, &kv, buf, Kvmax)) != 0)
		goto Error1;
//	if((err = candelete(f)) != nil)
//		goto Error1;
//	if(fsaccess(f, f->dmode, f->duid, f->dgid, DMWRITE) == -1){
//		err = EPERM;
//		goto Error1;
//	}

//	gefs_freeamsg(*ao);
	am = nil;

	mb[nm].op = Odelete;
	mb[nm].p.k = dent->k;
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
	}else{
		am = emalloc(sizeof(Amsg), 1);
		atomic_add_int_nv(&mnt->ref, 1);
		am->op = AOclear;
		am->mnt = mnt;
		am->qpath = dent->d.qid.path;
		am->off = 0;
		am->end = dent->d.length;
		am->dent = nil;
	}
	gefs_touch(dvp->v_data, &mb[nm++]);
	assert(nm <= nelem(mb));
	if ((err = gefs_upsert(mnt, mb, nm)) != 0)
		goto Error1;
	dent->gone = 1;
	rw_exit(&dent->lk);
	rw_exit(&fs->mutlk);
	gefs_epochclean();
	free(buf, M_TEMP, Kvmax);
	if(am != nil)
		gefs_chsend(fs->admchan, am);
	return 0;
Error1:
	rw_exit(&dent->lk);
Error0:
	rw_exit(&fs->mutlk);
	gefs_epochclean();
	gefs_freeamsg(am);
	free(buf, M_TEMP, Kvmax);
	return err;
}

int
gefs_remove(void *v)
{
	struct vop_remove_args *ap = v;
	return gefs_remove1(ap->a_dvp, ap->a_vp);
}

int
gefs_rmdir(void *v)
{
	struct vop_rmdir_args *ap = v;
	return gefs_remove1(ap->a_dvp, ap->a_vp);
}

int
gefs_close(void *v)
{
	struct vop_read_args *ap = v;
	struct vnode *vp = ap->a_vp;

	if(vp->v_op == &gefs_devops)
		return spec_close(ap);
	if(vp->v_op == &gefs_fifoops)
		return fifo_close(ap);
	return 0;
}

int
gefs_access(void *v)
{
	return 0;
}

int
gefs_writeb(Mount *mnt, Dent *dent, Msg *m, Bptr *ret, struct uio *uio, vlong o, vlong n, vlong sz, int *err)
{
	char buf[Kvmax];
	vlong fb, fo;
	int seq;
	Blk *b, *t;
	Tree *r;
	Bptr bp;
	Kvp kv;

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
	if ((b = gefs_newdblk(r, dent->d.qid.path, seq)) == NULL) {
		*err = ENOSPC;
		return -1;
	}
	*err = btlookup(r, &m->p.k, &kv, buf, sizeof(buf));
	if(*err == 0){
		bp = unpackbp(kv.v.v, kv.v.nv);
		if(fb < sz && (fo != 0 || n != Blksz)){
			t = gefs_getblk(bp, GBraw, err);
			if(t == nil && *err != ENOENT){
				gefs_freeblk(r, b);
				gefs_dropblk(b);
				return -1;
			}
			memcpy(b->b->b_data, t->b->b_data, Blksz);
			gefs_dropblk(t);
		}
	} else if (*err != ENOENT) {
		gefs_freeblk(r, b);
		gefs_dropblk(b);
		return -1;
	}

	if(fo+n > Blksz)
		n = Blksz-fo;
	if ((*err = uiomove(b->b->b_data + fo, n, uio)) != 0) {
		gefs_freeblk(r, b);
		gefs_dropblk(b);
		return -1;
	}
	if(t == nil){
		if(fo > 0)
			memset(b->b->b_data, 0, fo);
		if(fo+n < Blksz)
			memset(b->b->b_data+fo+n, 0, Blksz-fo-n);
	}
	gefs_enqueue(b);

	packbp(m->p.v.v, m->p.v.nv, &b->bp);
	*ret = b->bp;
	gefs_dropblk(b);
	return n;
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
	int err;

	vlong n, o, c, w, nkv;
	ulong msz;
	int i, j;
	Bptr *bp;
	Msg *kv;
	Tree *t;

	if(atomic_load_int(&fs->rdonly))
		return EROFS;
	de = vp->v_data;
	if(de->d.flag & GEFS_FDEVNOD)
		return spec_write(ap);
	mnt = vp->v_mount->mnt_data;
	nkv = howmany(uio->uio_resid, Blksz) + 2;
	msz = nkv*(sizeof(Msg) + sizeof(Bptr) + Offksz + Ptrsz);
	kv = emalloc(msz, 0);
	bp = (Bptr*)(kv + nkv);
	kbuf = (char*)(bp + nkv);
	vbuf = kbuf + nkv*Offksz;
	rw_enter(&fs->mutlk, RW_WRITE);
	while(de->trunc)
		rwsleep(&de->truncrz, &fs->mutlk, IPL_NONE, "truncate", 0);
	rw_enter(&de->lk, RW_WRITE);
	if(de->gone){
		err = EINVAL;
		goto error;
	}

	w = 0;
	o = uio->uio_offset;
	c = uio->uio_resid;
	if(o < 0 || o >= (1ULL<<63) - c){
		err = ENOSPC;
		goto error;
	}
	if(ap->a_ioflag & IO_APPEND)
		o = de->d.length;
	t = agetp(&mnt->root);
	for(i = 0; c != 0; i++){
		assert(i < nkv);
		assert(i == 0 || o%Blksz == 0);
		kv[i].op = Oinsert;
		kv[i].p.k.k = kbuf + i*Offksz;
		kv[i].p.k.nk = Offksz;
		kv[i].p.v.v = vbuf + i*Ptrsz;
		kv[i].p.v.nv = Ptrsz;
		n = gefs_writeb(mnt, de, &kv[i], &bp[i], uio, o, c, de->d.length, &err);
		if(n == -1)
			goto ewrite;
		w += n;
		o += n;
		c -= n;
	}

	p = sbuf;
	kv[i].op = Owstat;
	kv[i].p.k = de->k;
	*p++ = 0;
	if(o > de->d.length){ 
		sbuf[0] |= Owsize;
		PACK64(p, o);
		p += 8;
		de->d.length = o;
	}
	nanotime(&now);
	sbuf[0] |= Owmtime;
	de->d.mtime = SEC_TO_NSEC(now.tv_sec) + now.tv_nsec;
	PACK64(p, de->d.mtime);
	p += 8;
	sbuf[0] |= Owmuid;
	PACK32(p, de->d.uid);
	p += 4;

	kv[i].p.v.v = sbuf;
	kv[i].p.v.nv = p - sbuf;
	if((err = gefs_upsert(mnt, kv, i+1)) != 0)
		goto ewrite;

	rw_exit(&de->lk);
//	rw_exit(&f->lk);
	rw_exit(&fs->mutlk);
	gefs_epochclean();
	free(kv, M_TEMP, msz);
	return 0;

ewrite:
	if(!fs->rdonly)
		for(j = 0; j < i; j++)
			gefs_freebp(t, bp[j]);
error:
	rw_exit(&de->lk);
//	rw_exit(&f->lk);
	rw_exit(&fs->mutlk);
	gefs_epochclean();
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

	gefs_epochstart();
	rw_enter(&dent->lk, RW_READ);
	vattr_null(vap);
	dir2statbuf(&dent->d, vap);
	rw_exit(&dent->lk);
	gefs_epochend();
	return 0;
}

int
gefs_va2mode(int m)
{
	return m & 0777;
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
	int op, err, mode;
	Mount *mnt;
	Dent *de;
	Msg m;
	Xdir n;
	Tree *t;

//	*ao = nil;
	err = 0;
	de = vp->v_data;
	mnt = vp->v_mount->mnt_data;
	opbuf = emalloc(Kvmax, 1);
	strs = emalloc(65536, 1);
	rw_enter(&fs->mutlk, RW_WRITE);
	while(de->trunc)
		rwsleep(&de->truncrz, &fs->mutlk, IPL_NONE, "truncate", 0);
	rw_enter(&de->lk, RW_WRITE);
	if(de->gone){
		err = EBADF;
		goto Error;
	}
	if(de->d.qid.path & Qmagic){
		err = EBADF;
		goto Error;
	}
	if(de->d.qid.path & Qmagic){
		err = EPERM;
		goto Error;
	}

	t = agetp(&mnt->root);
	n = de->d;
	n.qid.vers++;
	p = opbuf+1;
	op = 0;

//	if(d.qid.path != ~0 || d.qid.vers != ~0 || d.qid.type != 0xff || d.type != 0xffff || d.dev != ~0)
//		err(Ewstatq);
	if(vap->va_size != VNOVAL){
		if(vap->va_size < 0 || (de->d.mode & GEFS_DMDIR) != 0){
			err = EPERM;
			goto Error;
		}
		if(vap->va_size != de->d.length){
			if(vap->va_size < de->d.length){
// FIXME: need to send the trunc msg
//				*ao = emalloc(sizeof(Amsg), 1);
				de->trunc = 1;
//				atomic_add_int_nv(&de->ref, 1);
//				atomic_add_int_nv(&f->mnt->ref, 1);
//				(*ao)->op = AOclear;
//				(*ao)->mnt = f->mnt;
//				(*ao)->qpath = f->qpath;
//				(*ao)->off = d.length;
//				(*ao)->end = f->dent->length;
//				(*ao)->dent = de;
			}
			de->d.length = vap->va_size;
			n.length = vap->va_size;
			op |= Owsize;
			PACK64(p, n.length);
			p += 8;
		}
	}
	if(vap->va_mode != VNOVAL){
		mode = gefs_va2mode(vap->va_mode);
		if((mode^de->d.mode) & GEFS_DMDIR){
			err = EPERM;
			goto Error;
		}
		if(mode & ~(GEFS_DMDIR|0777)){
			err = EPERM;
			goto Error;
		}
		if(mode != de->d.mode){
			n.mode = mode;
			n.qid.type = mode>>24;
			op |= Owmode;
			PACK32(p, n.mode);
			p += 4;
		}
	}
	if((vap->va_vaflags & VA_UTIMES_CHANGE) ||
	    vap->va_atime.tv_nsec != VNOVAL ||
	    vap->va_mtime.tv_nsec != VNOVAL){
		n.mtime = vap->va_atime.tv_sec + vap->va_atime.tv_nsec*Nsec;
		if(n.mtime != de->d.mtime){
			op |= Owmtime;
			PACK64(p, n.mtime);
			p += 8;
		}
	}
//	if(*d.uid != '\0'){
//		if(strlen(d.uid) > Maxuname)
//			err(Elength);
//		rlock(&fs->userlk);
//		u = name2user(d.uid);
//		if(u == nil){
//			runlock(&fs->userlk);
//			err(Enouser);
//		}
//		n.uid = u->id;
//		runlock(&fs->userlk);
//		if(n.uid != de->uid){
//			op |= Owuid;
//			PACK32(p, n.uid);
//			p += 4;
//		}
//	}
//	if(*d.gid != '\0'){
//		if(strlen(d.gid) > Maxuname)
//			err(Elength);
//		rlock(&fs->userlk);
//		u = name2user(d.gid);
//		if(u == nil){
//			runlock(&fs->userlk);
//			err(Enogrp);
//		}
//		n.gid = u->id;
//		runlock(&fs->userlk);
//		if(n.gid != de->gid){
//			op |= Owgid;
//			PACK32(p, n.gid);
//			p += 4;
//		}
//	}
//	if(*d.muid != '\0')
//		err(Eperm);
//	if(nulldir && rename == 0){
//		*ao = emalloc(sizeof(Amsg), 1);
//		(*ao)->op = AOsync;
//		(*ao)->m = m;
//		goto Noupdate;
//	}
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
	if(op & (Owmode|Owmtime)){
		if(cred->cr_uid != de->d.uid && !groupleader(cred->cr_uid, de->d.gid)){
			err = EPERM;
			goto Error;
		}
	}
	if(op & Owgid){
		if(!(cred->cr_uid == de->d.uid && ingroup(cred->cr_uid, n.gid))
		&& !(groupleader(cred->cr_uid, de->d.gid) && groupleader(cred->cr_uid, n.gid))){
			err = EPERM;
			goto Error;
		}
	}
	opbuf[0] = op;
	m.op = Owstat;
	m.p.k = de->k;
	m.p.v.v = opbuf;
	m.p.v.nv = p - opbuf;
	if ((err = gefs_upsert(mnt, &m, 1)) != 0)
		goto Error;

	de->d = n;

//Noupdate:
	err = 0;
Error:
//	if(err != 0 && *ao != NULL){
//		freemsg(*ao);
//		*ao = NULL;
//	}
	free(strs, M_TEMP, 65536);
	free(opbuf, M_TEMP, Kvmax);
	rw_exit(&de->lk);
	rw_exit(&fs->mutlk);
	gefs_epochclean();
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
//	struct componentname *fn = ap->a_fcnp;
	struct componentname *tn = ap->a_tcnp;
	char *nbuf, *rnbuf, *upbuf;
	int error;
	Amsg *am;
	Dent *de, *tde, *tpde;
	Mount *mnt;
	Xdir n;
	Msg mb[6];
	Key k;
	int nm;

	nm = 0;
	am = NULL;
	de = fvp->v_data;
	tpde = tdvp->v_data;
	mnt = fvp->v_mount->mnt_data;
	if(tvp != NULL){
		tde = tvp->v_data;
		mb[nm].op = Odelete;
		mb[nm].p.k = tde->k;
		mb[nm].p.v.v = nil;
		mb[nm].p.v.nv = 0;
		nm++;

		am = emalloc(sizeof(Amsg), 1);
		atomic_add_int_nv(&mnt->ref, 1);
		atomic_add_int_nv(&tde->ref, 1);
		am->op = AOclear;
		am->mnt = mnt;
		am->qpath = tde->d.qid.path;
		am->off = 0;
		am->end = tde->d.length;
		am->dent = tde;
	}

	rw_enter(&fs->mutlk, RW_WRITE);
	rw_enter(&de->lk, RW_WRITE);

	nbuf = malloc(tn->cn_namelen+1, M_TEMP, M_WAITOK);
	rnbuf = malloc(Kvmax, M_TEMP, M_WAITOK);
	upbuf = malloc(Kvmax, M_TEMP, M_WAITOK);
	strlcpy(nbuf, tn->cn_nameptr, tn->cn_namelen+1);
	n = de->d;
	n.name = nbuf;

	mb[nm].op = Oclobber;
	mb[nm].p.k = de->k;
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
//	gefs_touch(f->dir, &mb[nm++]);
	assert(nm < nelem(mb));
	error = gefs_upsert(mnt, mb, nm);
	if(error == 0){
		gefs_cpkey(&de->k, &k, de->buf, sizeof(de->buf));
		de->d.name = de->buf + 11;
		de->up = tpde->d.qid.path;
	}
	rw_exit(&de->lk);
	rw_exit(&fs->mutlk);
	gefs_epochclean();
	if(am != NULL){
		if(error == 0)
			gefs_chsend(fs->admchan, am);
		else
			gefs_freeamsg(am);
	}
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

Blk*
gefs_readb(Tree *t, Dent *d, vlong o, vlong *fop, int *err)
{
	char buf[Offksz], kvbuf[Offksz+32];
	vlong fb;
	Bptr bp;
	Key k;
	Kvp kv;

	fb = o & ~(Blksz-1);
	*fop = o & (Blksz-1);

	k.k = buf;
	k.nk = sizeof(buf);
	k.k[0] = Kdat;
	PACK64(k.k+1, d->d.qid.path);
	PACK64(k.k+9, fb);

	if((*err = btlookup(t, &k, &kv, kvbuf, sizeof(kvbuf))) != 0)
		return NULL;

	bp = unpackbp(kv.v.v, kv.v.nv);
	return gefs_getblk(bp, GBraw, err);
}

int
gefs_read1(struct vnode *vp, struct uio *uio)
{
	vlong n, c, o, fo;
	Mount *mnt;
	Dent *de;
	Tree *t;
	Blk *b;
	int err;

	gefs_epochstart();
	de = vp->v_data;
	err = 0;
	mnt = vp->v_mount->mnt_data;
	rw_enter(&de->lk, RW_READ);
	if(uio->uio_offset >= de->d.length){
		rw_exit(&de->lk);
		gefs_epochend();
		return 0;
	}
	t = mnt->root;
	c = uio->uio_resid;
	o = uio->uio_offset;
	if(o + c > de->d.length)
		c = de->d.length - o;
	while(c > 0){
		b = gefs_readb(t, de, o, &fo, &err);
		if(b == NULL && err != ENOENT){
			rw_exit(&de->lk);
			gefs_epochend();
			return err;
		}
		n = Blksz - fo;
		if(n > c)
			n = c;
		if(b == nil)
			err = uiomove((char *)zeroblock + fo, n, uio);
		else{
			err = uiomove(b->data + fo, n, uio);
			gefs_dropblk(b);
		}
		if(err)
			break;
		o += n;
		c -= n;
	}
	rw_exit(&de->lk);
	gefs_epochend();
	return err;
}


int
gefs_read(void *v)
{
	struct vop_read_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;

	return gefs_read1(vp, uio);
}

int
gefs_readdir(void *v)
{
	struct vop_readdir_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	char pfx[Dpfxsz];
	char buf[512];
	int ns, nd, err;
	Mount *mnt;
	Dent *dent;
	Tree *t;
	Scan *s;

	gefs_epochstart();
	err = 0;
	mnt = vp->v_mount->mnt_data;
	dent = vp->v_data;
	rw_enter(&dent->lk, RW_WRITE);
	s = dent->scan;
	t = mnt->root;

	if (uio->uio_rw != UIO_READ)
		err = EINVAL;
	if(s == nil && uio->uio_offset != 0)
		err = EINVAL;
	if(s != nil && uio->uio_offset != 0 && uio->uio_offset != s->offset)
		err = EINVAL;
	if(err != 0)
		goto Out;
	if(uio->uio_offset == 0){
		s = malloc(sizeof(Scan), M_TEMP, M_WAITOK | M_ZERO);
		packdkey(pfx, sizeof(pfx), dent->d.qid.path, nil, 0);
		btnewscan(s, pfx, sizeof(pfx));
		free(dent->scan, M_TEMP, sizeof(Scan));
		dent->scan = s;
	}

	if(s->donescan){
		*ap->a_eofflag = 1;
		goto Out;
	}
	if(s->overflow){
		ns = kv2dirent(&s->kv, buf, sizeof(buf));
		if(ns <= 0 || ns > uio->uio_resid)
			goto Out;
		if ((err = uiomove(buf, ns, uio)) != 0)
			goto Out;
		s->overflow = 0;
	}
	if((err = btenter(t, s)) != 0)
		goto Out;
	while(uio->uio_resid > 0){
		if ((ns = btnext(s, &s->kv, &err)) == -1)
			break;
		if(ns == 0){
			*ap->a_eofflag = 1;
			break;
		}
		nd = kv2dirent(&s->kv, buf, sizeof(buf));
		if(nd <= 0 || nd > uio->uio_resid){
			s->overflow = 1;
			break;
		}
		err = uiomove(buf, nd, uio);
		if(err)
			break;
	}
	btexit(s);
	s->offset = uio->uio_offset;
Out:
	rw_exit(&dent->lk);
	gefs_epochend();
	return err;
}

int
gefs_fsync(void *v)
{
	Amsg *am;

	am = malloc(sizeof(Amsg), M_TEMP, M_WAITOK|M_ZERO);
	am->op = AOsync;
	rw_enter(&fs->quitlk, RW_WRITE);
	fs->syncrz = -1;
	gefs_chsend(fs->admchan, am);
	while(fs->syncrz == -1)
		rwsleep(&fs->syncrz, &fs->quitlk, IPL_NONE, "gefsquit", 0);
	rw_exit(&fs->quitlk);
	return fs->syncrz;
}

int
gefs_inactive(void *v)
{
	struct vop_inactive_args *ap = v;
	VOP_UNLOCK(ap->a_vp);
	return 0;
}

int
gefs_reclaim(void *v)
{
	struct vop_reclaim_args *ap = v;
	struct vnode *vp = ap->a_vp;
	Dent *dent = vp->v_data;
	Mount *mnt = vp->v_mount->mnt_data;

	gefs_clunkdent(mnt, dent);
	vp->v_data = NULL;
	if(vp->v_op == &gefs_fifoops)
		return fifo_reclaim(v);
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
	.vop_ioctl	= (void *)eopnotsupp,
	.vop_kqfilter	= (void *)eopnotsupp,
	.vop_revoke	= vop_generic_revoke,
	.vop_fsync	= gefs_fsync,
	.vop_remove	= gefs_remove,
	.vop_link	= (void *)eopnotsupp,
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
	.vop_advlock	= (void *)eopnotsupp,
	.vop_bwrite	= vop_generic_bwrite,
};

const struct vops gefs_devops = {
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
