/*
 * Copyright (c) 2026
 *	Ori Bernstein.  All rights reserved.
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
 *
 */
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
#include <sys/gefs.h>
#include <miscfs/fifofs/fifo.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

#ifdef NOTYET
static void
fmtdf(Fmt *fmt)
{
	char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB", nil};
	vlong size, used;
	double hsize, hused;
	Arena *a;
	int i, us, uu;

	size = 0;
	used = 0;
	for(i = 0; i < fs->narena; i++){
		a = &fs->arenas[i];
		qlock(a);
		size += a->size;
		used += a->used;
		qunlock(a);
	}
	hsize = size;
	hused = used;
	for(us = 0; us < nelem(units)-1 && hsize >= 500 ; us++)
		hsize /= 1024;
	for(uu = 0; uu < nelem(units)-1 && hused >= 500 ; uu++)
		hused /= 1024;
	fmtprint(fmt, "usage \t%.2f%%\t%.2f%s\t%.2f%s\n",
		100.0*used/size,
		hused, units[uu],
		hsize, units[us]);
}

static void
showconf(Fmt *fmt, Tree *t, char *name)
{
	char pfx[1];
	int shown;
	Scan s;

	shown = 0;
	pfx[0] = Kconf;
	btnewscan(&s, pfx, 1);
	btenter(t, &s);
	while(1){
		if(!btnext(&s, &s.kv))
			break;
		fmtprint(fmt, "conf %q %.*q %.*q\n",
			name, (int)s.kv.nk-1, s.kv.k+1, (int)s.kv.nv, s.kv.v);
		shown = 1;
	}
	btexit(&s);
	if(name[0] == 0 && !shown)
		fmtprint(fmt, "conf retain '' '60@m 24@h @d'\n");
}

static void
iterconf(Fmt *fmt, int flg, char *name)
{
	Mount *mnt;
	Tree *t;

	if((flg & Lmut) && !waserror()){
		mnt = getmount(name);
		t = agetp(&mnt->root);
		showconf(fmt, t, name);
		clunkmount(mnt);
		poperror();
	}
}

static void
showsnap(Fmt *fmt, int flg, char *name)
{
	if(flg & Lmut)
		fmtprint(fmt, "fork %q\n", name);
	else
		fmtprint(fmt, "snap %q\n", name);
}

static void
itersnaps(Fmt *fmt, void(*show)(Fmt*, int, char*))
{
	char pfx[Snapsz], name[Keymax];
	Scan s;
	uint flg;
	int sz;

	pfx[0] = Klabel;
	sz = 1;
	btnewscan(&s, pfx, sz);
	btenter(&fs->snap, &s);
	while(1){
		if(!btnext(&s, &s.kv))
			break;
		flg = UNPACK32(s.kv.v+1+8);
		memcpy(name, s.kv.k+1, s.kv.nk-1);
		name[s.kv.nk-1] = 0;
		show(fmt, flg, name);
	}
	btexit(&s);
}

void
readstatus(Fmsg *m, Fid *f, Fcall *r)
{
	Fmt fmt;
	int n;

	if(f->aux == nil || m->offset == 0){
		free(f->aux);
		f->aux = nil;
		if((fmtstrinit(&fmt)) == -1)
			error("%r");
		if(waserror()){
			free(fmtstrflush(&fmt));
			nexterror();
		}
		fmtprint(&fmt, "gefs p9\n");
		fmtdf(&fmt);
		showconf(&fmt, &fs->snap, "");
		itersnaps(&fmt, iterconf);
		itersnaps(&fmt, showsnap);
		f->aux = fmtstrflush(&fmt);
		poperror();
	}
	if(f->aux == nil)
		error(Efs);

	n = strlen(f->aux);
	if(m->offset >= n)
		r->count = 0;
	else if(m->offset + m->count > n)
		r->count = n - m->offset;
	else
		r->count = m->count;
	memcpy(r->data, (char*)f->aux+m->offset, r->count);
}
#endif

void
gefs_asend(Gefs *fs, int op, void *rz)
{
	Amsg *a;

	a = emalloc(sizeof(Amsg), 1);
	a->op = op;
	a->rz = rz;
	gefs_chsend(fs->admchan, a);
	if (rz != NULL) {
	}
}

int
gefs_setretain(Gefs *fs, char *snap, char *spec)
{
	Amsg *a;

	a = emalloc(sizeof(Amsg), 1);
	a->rz = &fs->ioctlrz;
	if(strlcpy(a->key, "retain", sizeof(a->key)) >= sizeof(a->key))
		panic("wtf");
	if(strcmp(snap, "-") != 0)
		if(strlcpy(a->snap, snap, sizeof(a->snap)))
			goto error;
	if(strcmp(spec, "default") == 0){
		a->op = AOclrcfg;
		a->val[0] = 0;
	}else{
		a->op = AOsetcfg;
		if(strlcpy(a->val, spec, sizeof(a->val)) >= sizeof(a->val))
			goto error;
	}
	gefs_chsend(fs->admchan, a);
	return 0;
error:
	free(a, M_TEMP, sizeof(Amsg));
	return EINVAL;
}

int
gefs_clrsnap(Gefs *fs, char *tag)
{
	Amsg *a;

	a = emalloc(sizeof(Amsg), 1);
	a->op = AOsnap;
	a->delete = 1;
	a->rz = &fs->ioctlrz;
	if(strlcpy(a->old, tag, sizeof(a->old)) >= sizeof(a->old)){
		free(a, M_TEMP, sizeof(Amsg));
		return EINVAL;
	}
	gefs_chsend(fs->admchan, a);
	return 0;
}

int
gefs_takesnap(Gefs *fs, char *old, char *new, int flag)
{
	Amsg *a;

	a = emalloc(sizeof(Amsg), 1);
	a->op = AOsnap;
	a->delete = 0;
	a->flag = flag;
	a->rz = &fs->ioctlrz;
	if(strlcpy(a->old, old, sizeof(a->old)) >= sizeof(a->old))
		goto error;
	if(strlcpy(a->new, new, sizeof(a->new)) >= sizeof(a->new))
		goto error;
	gefs_chsend(fs->admchan, a);
	return 0;
error:
	free(a, M_TEMP, sizeof(Amsg));
	return EINVAL;
}

int
gefs_ioctl(void *p)
{
	struct vop_ioctl_args *ap = p;
	struct vnode *vp = ap->a_vp;
	struct gefs_snap *gs;
	struct gefs_retain *gr;
	int v, err;
	Mount *mnt;
	Gefs *fs;

	switch(ap->a_command){
	case GEFS_SNAP:
	case GEFS_FORK:
	case GEFS_DEL:
	case GEFS_RETAIN:
	case GEFS_BALLAST:
	case GEFS_DEBUG:
#ifdef GEFSPERF
	case GEFS_PERFGET:
	case GEFS_PERFCLR:
#endif
		break;
	default:
		/*
		 * Not ours: isatty() and friends send TIOCGETA etc. to
		 * every file; ENOTTY is the answer they expect.
		 */
		return ENOTTY;
	}
	/* snapshot and tuning commands change the whole file system */
	if((err = suser(curproc)) != 0)
		return err;
#ifdef GEFSPERF
	if(ap->a_command == GEFS_PERFGET){
		gefs_perfget(ap->a_data);
		return 0;
	}
	if(ap->a_command == GEFS_PERFCLR){
		gefs_perfclr();
		return 0;
	}
#endif

	mnt = vp->v_mount->mnt_data;
	fs = mnt->fs;
	err = 0;
	rw_enter(&fs->mutlk, RW_WRITE);
	switch(ap->a_command){
	case GEFS_SNAP:
	case GEFS_FORK:
	case GEFS_DEL:
		gs = ap->a_data;
		if(memchr(gs->gs_old, 0, sizeof(gs->gs_old)) == NULL ||
		    memchr(gs->gs_new, 0, sizeof(gs->gs_new)) == NULL){
			err = EINVAL;
			break;
		}
		switch(ap->a_command){
		case GEFS_SNAP:
			err = gefs_takesnap(fs, gs->gs_old, gs->gs_new, 0);
			break;
		case GEFS_FORK:
			err = gefs_takesnap(fs, gs->gs_old, gs->gs_new, Lmut);
			break;
		case GEFS_DEL:
			err = gefs_clrsnap(fs, gs->gs_old);
			break;
		}
		if(err == 0)
			rwsleep(&fs->ioctlrz, &fs->mutlk, IPL_NONE, "cmdwait", 0);
		break;
	case GEFS_RETAIN:
		gr = ap->a_data;
		if(memchr(gr->gr_snap, 0, sizeof(gr->gr_snap)) == NULL ||
		    memchr(gr->gr_sched, 0, sizeof(gr->gr_sched)) == NULL){
			err = EINVAL;
			break;
		}
		if((err = gefs_setretain(fs, gr->gr_snap, gr->gr_sched)) == 0)
			rwsleep(&fs->ioctlrz, &fs->mutlk, IPL_NONE, "cmdwait", 0);
		break;
	case GEFS_BALLAST:
		v = *(int*)ap->a_data;
		if(v & ~1){
			err = EINVAL;
			break;
		}
		fs->usereserve = v;
		break;
	case GEFS_DEBUG:
		fs->debug =  *(int*)ap->a_data;
		break;
	}
	/* every path leaves through here: never return holding mutlk */
	rw_exit(&fs->mutlk);
	return err;
}
