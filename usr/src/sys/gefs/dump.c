#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/mount.h>

#include "u.h"
#include "avl.h"

#include "dat.h"
#include "fns.h"

char	spc[128];

static void
dumphex(void *buf, int n)
{
	uchar *p = buf;
	int i;

	for(i = 0; i < n; i++)
		printf("%02x", p[i]);
}

static void
dumpkey(Key *k)
{
	/*
	 * dent: pqid[8] qid[8] -- a directory entry key.
	 * ptr:  off[8] hash[8] -- a key for an Dir block.
	 * dir:  fixed statbuf header, user ids
	 */
	if(k->nk == 0){
		printf("\"\"");
		return;
	}
	switch(k->k[0]){
	case Kdat:	/* qid[8] off[8] => ptr[16]:	pointer to data page */
		printf("dat qid:%llx off:%llx",
			UNPACK64(k->k+1), UNPACK64(k->k+9));
		break;
	case Kent:	/* pqid[8] name[n] => dir[n]:	serialized Dir */
		printf("ent dir:%llx, name:\"%.*s\"",
			UNPACK64(k->k+1), k->nk-11, k->k+11);
		break;
	case Klabel:	/* name[n] => tree[24]:	snapshot ref */
		printf("label name:\"%.*s\"", k->nk-1, k->k+1);
		break;
	case Ksnap:	/* name[n] => tree[24]:	snapshot root */
		printf("snap id:%lld", UNPACK64(k->k+1));
		break;
	case Kup:	/* qid[8] => pqid[8]:		parent dir */
		printf("up dir:%llx", UNPACK64(k->k+1));
		break;
	case Kdlist:
		printf("dlist gen:%lld, bgen:%lld",
			UNPACK64(k->k+1), UNPACK64(k->k+9));
		break;
	case Kconf:
		printf("Conf %.*s", k->nk-1, k->k+1);
		break;
	default:
		printf("??? ");
		dumphex(k->k, k->nk);
		break;
	}
}

static void
dumpval(Kvp *kv, int op, int flg)
{
	char *p;
	int ws;
	Tree t;
	Xdir d;
	Bptr bp;

	if(flg){
		assert(kv->v.nv == Ptrsz+2);
		bp = unpackbp(kv->v.v, kv->v.nv);
		printf("(");
		gefs_dump_bptr(bp);
		printf(",%d)", UNPACK16(kv->v.v+Ptrsz));
		return;
	}
	if(op == Odelete || op == Oclearb || op == Oclobber){
		printf("delete");
		return;
	}
	switch(kv->k.k[0]){
	case Kdat:	/* qid[8] off[8] => ptr[16]:	pointer to data page */
		switch(op){
		case Odelete:
		case Oclearb:
			break;
		case Onop:
		case Oinsert:
			if(kv->v.nv == Ptrsz){
				printf("ptr:");
				gefs_dump_bptr(unpackbp(kv->v.v, kv->v.nv));
			}else{
				printf("BROKEN ptr ");
				dumphex(kv->k.k, kv->k.nk);
			}
			break;
		}
		break;
	case Kent:	/* pqid[8] name[n] => dir[n]:	serialized Dir */
		switch(op){
		case Onop:
		case Oinsert:
			kv2dir(kv, &d);
			printf("[qid=(%llx,%lu,%d), p=%lo, f=%llx, t=%lld,%lld, l=%lld, o=%d, g=%d m=%d]",
				d.qid.path, d.qid.vers, d.qid.type, d.mode,
				d.flag, d.atime, d.mtime, d.length,
				d.uid, d.gid, d.muid);
			break;
		case Odelete:
			printf("delete");
			break;
		case Owstat:
			p = kv->v.v;
			ws = *p++;
			if(ws & Owsize){
				printf("size:%llx ", UNPACK64(p));
				p += 8;
			}
			if(ws & Owmode){
				printf("mode:%o ", UNPACK32(p));
				p += 4;
			}
			if(ws & Owmtime){
				printf("mtime:%llx ", UNPACK64(p));
				p += 8;
			}
			if(ws & Owatime){
				printf("mtime:%llx ", UNPACK64(p));
				p += 8;
			}
			if(ws & Owuid){
				printf("uid:%d ", UNPACK32(p));
				p += 4;
			}
			if(ws & Owgid){
				printf("gid:%d ", UNPACK32(p));
				p += 4;
			}
			if(ws & Owmuid){
				printf("muid:%d ", UNPACK32(p));
				p += 4;
			}
			if(p != kv->v.v + kv->v.nv){
				printf("v.nv: %d, sz=%d\n", kv->v.nv, (int)(p - kv->v.v));
				panic("dumpval");
			}
			break;
		}
		break;
	case Ksnap:	/* name[n] => dent[16] ptr[16]:	snapshot root */
		switch(op){
		case Orelink:
		case Oreprev:
		case Oincref:
			printf("gen: %lld, dlbl: %d, dref: %d",
				UNPACK64(kv->v.v), kv->v.v[8], kv->v.v[9]);
			break;
		case Onop:
		case Oinsert:
			if(unpacktree(&t, kv->v.v, kv->v.nv) == nil)
				printf("corrupt tree");
			else{
				printf("<tree ");
				gefs_dump_bptr(t.bp);
				printf(" [pred=%lld, succ=%lld, base=%lld, nref=%d, nlbl=%d]>",
					t.pred, t.succ, t.base, t.nref, t.nlbl);
			}
			break;
		default:
			printf("?? unknown op %d", op);
		}
		break;
	case Klabel:
		printf("snap id:%lld", UNPACK64(kv->v.v+1));
		break;
	case Kup:	/* qid[8] => pqid[8]:		parent dir */
		printf("super dir:%llx, name:\"%.*s\")",
			UNPACK64(kv->v.v+1), kv->v.nv-11, kv->v.v+11);
		break;
	case Kdlist:
		printf("hd:");
		gefs_dump_bptr(unpackbp(kv->v.v, kv->v.nv));
		printf(", tl:");
		gefs_dump_bptr(unpackbp(kv->v.v+Ptrsz, kv->v.nv-Ptrsz));
		break;
	case Kconf:
		printf("%.*s", kv->v.nv, kv->v.v);
		break;
	default:
		printf("??? ");
		dumphex(kv->k.k, kv->k.nk);
		break;
	}
}

void
gefs_dump_bptr(Bptr bp)
{
	printf("(%llx,%.16llx,%llx)", bp.addr, bp.hash, bp.gen);
}

void
gefs_dump_msg(Msg *m, int sharp)
{
	char *opname[Nmsgtype] = {
	[Oinsert]	= "Oinsert",
	[Odelete]	= "Odelete",
	[Oclearb]	= "Oclearb",
	[Oclobber]	= "Oclobber",
	[Owstat]	= "Owstat",
	[Orelink]	= "Orelink",
	[Oreprev]	= "Oreprev",
	[Oincref]	= "Oincref",
	};

	if(m == nil){
		printf("Msg{nil}");
		return;
	}
	printf("Msg(%s, ", opname[(int)m->op]);
	dumpkey(&m->p.k);
	printf(") => (");
	dumpval(&m->p, m->op, sharp);
	printf(")");
}

void
gefs_dump_kvp(Kvp *kv, int sharp)
{
	if(kv == nil){
		printf("Kvp{nil}");
		return;
	}
	printf("Kvp(");
	dumpkey(&kv->k);
	printf(") => (");
	dumpval(kv, Onop, sharp);
	printf(")");
}

void
gefs_dump_key(Key *k)
{
	if(k == nil){
		printf("Key{nil}");
		return;
	}
	printf("Key(");
	dumpkey(k);
	printf(")");
}

void
gefs_dump_arange(Arange *r)
{
	if(r == nil)
		printf("<Arange:nil>");
	else
		printf("Arange(%lld+%lld)", r->off, r->len);
}

void
gefs_dump_qid(Qid q)
{
	printf("(%llx %lu %d)", q.path, q.vers, q.type);
}

void
gefs_rshowblk(Gefs *fs, Blk *b, int indent, int recurse)
{
	int i, err;
	Bptr bp;
	Kvp kv;
	Blk *c;
	Msg m;

	if(indent > sizeof(spc)/4)
		indent = sizeof(spc)/4;
	if(b == nil){
		printf("NIL\n");
		return;
	}
	printf("%.*s[BLK]|{", 4*indent, spc);
	gefs_dump_bptr(b->bp);
	printf("}\n");
	switch(b->type){
	case Tpivot:
		for(i = 0; i < b->nbuf; i++){
			getmsg(b, i, &m);
			printf("%.*s[%03d]|", 4*indent, spc, i);
			gefs_dump_msg(&m, 0);
			printf("\n");
		}
		/* wet floor */
	case Tleaf:
		for(i = 0; i < b->nval; i++){
			getval(b, i, &kv);
			if(b->type == Tpivot){
				printf("%.*s[%03d]|", 4*indent, spc, i);
				gefs_dump_kvp(&kv, 1);
				printf("\n");
				bp = unpackbp(kv.v.v, kv.v.nv);
				c = gefs_getblk(fs, bp, 0, &err);
				if(recurse)
					gefs_rshowblk(fs, c, indent + 1, 1);
				gefs_dropblk(fs, c);
			}else{
				printf("%.*s[%03d]|", 4*indent, spc, i);
				gefs_dump_kvp(&kv, 0);
				printf("\n");
			}
		}
		break;
	case Tarena:
		printf("arena -- ");
		goto Show;
	case Tlog:
		printf("log -- ");
		goto Show;
	case Tdlist:
		printf("dlist -- ");
		goto Show;
	case Tdat:
		printf("dat -- ");
	Show:
		for(i = 0; i < 32; i++){
			printf("%x", b->data[i] & 0xff);
			if(i % 4 == 3)
				printf(" ");
		}
		printf("\n");
		break;
	}
}

void
gefs_dump_blk(Gefs *fs, Blk *b, char *m, int recurse)
{
	printf("=== %s\n", m);
	gefs_rshowblk(fs, b, 0, recurse);
}

void
gefs_dump_bp(Gefs *fs, Bptr bp, int recurse)
{
	int err;
	Blk *b;

	b = gefs_getblk(fs, bp, GBnochk, &err);
	gefs_rshowblk(fs, b, 0, recurse);
	gefs_dropblk(fs, b);
}

void
gefs_dump_treeroot(Tree *t)
{
	printf("\tflag\t0x%x\n", t->flag);
	printf("\tgen:\t%lld\n", t->gen);
	printf("\tbase\t%lld\n", t->base);
	printf("\tpred:\t%lld\n", t->pred);
	printf("\tsucc:\t%lld\n", t->succ);
	printf("\tnref:\t%d\n", t->nref);
	printf("\tnlbl:\t%d\n", t->nlbl);
	printf("\tht:\t%d\n", t->ht);
	printf("\tbp:\t");
	gefs_dump_bptr(t->bp);
	printf("\n");
}

void
initshow(void)
{
	int i;

	memset(spc, ' ', sizeof(spc));
	for(i = 0; i < sizeof(spc); i += 4)
		spc[i] = '|';
}
