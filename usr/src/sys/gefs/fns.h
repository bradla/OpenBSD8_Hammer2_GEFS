extern const struct vops gefs_vops;

#define	UNPACK8(p)	(((uchar*)(p))[0])
#define	UNPACK16(p)	((((uchar*)(p))[0]<<8)|(((uchar*)(p))[1]))
#define	UNPACK32(p)	((((uchar*)(p))[0]<<24)|(((uchar*)(p))[1]<<16)|\
				(((uchar*)(p))[2]<<8)|(((uchar*)(p))[3]))
#define	UNPACK64(p)	(((u64int)(((uchar*)(p))[0])<<56)|((u64int)(((uchar*)(p))[1])<<48)|\
			((u64int)(((uchar*)(p))[2])<<40)|((u64int)(((uchar*)(p))[3])<<32)|\
			((u64int)(((uchar*)(p))[4])<<24)|((u64int)(((uchar*)(p))[5])<<16)|\
			((u64int)(((uchar*)(p))[6])<<8)|((u64int)(((uchar*)(p))[7])))

#define	PACK8(p,v)	do{(p)[0]=(v);}while(0)
#define	PACK16(p,v)	do{(p)[0]=(v)>>8;(p)[1]=(v);}while(0)
#define	PACK32(p,v)	do{(p)[0]=(v)>>24;(p)[1]=(v)>>16;(p)[2]=(v)>>8;(p)[3]=(v);}while(0)
#define	PACK64(p,v)	do{(p)[0]=(v)>>56;(p)[1]=(v)>>48;(p)[2]=(v)>>40;(p)[3]=(v)>>32;\
			   (p)[4]=(v)>>24;(p)[5]=(v)>>16;(p)[6]=(v)>>8;(p)[7]=(v);}while(0)

#define	emalloc(sz, zero)	malloc((sz), M_TEMP, M_WAITOK | ((zero) ? M_ZERO : 0))

Blk*	gefs_newdblk(Gefs*, Tree*, vlong, int);
int	gefs_inmem(Gefs*, vlong);
int	gefs_moveblk(Gefs*, Tree*, Blk*, vlong, int);
Blk*	gefs_newblk(Gefs*, Tree*, int);
Blk*	gefs_dupblk(Gefs*, Tree*, Blk*);
Blk*	gefs_getroot(Gefs*, Tree*, int*, int*);
Blk*	gefs_getblk(Gefs*, Bptr, int, int*);
Blk*	gefs_getblkra(Gefs*, Bptr, int, Rahead*, int*);
int	gefs_prefetch(Gefs*, vlong);
void	gefs_ramiss(Gefs*, Rahead*);
Blk*	gefs_holdblk(Blk*);
void	gefs_dropblk(Gefs*, Blk*);
int	gefs_rawio(Gefs*, Blk*, int);

void	lrutop(Blk*);
void	lrubot(Blk*);

void	qinit(Syncq*);
void	gefs_qput(Syncq*, Qent);

Arena*	getarena(vlong);
void	gefs_syncblk(Gefs*, Blk*);
void	gefs_startblk(Gefs*, Blk*);
void	gefs_waitblk(Blk*);
void	gefs_enqueue(Gefs*, Blk*);
int	gefs_wbflushall(Gefs*, int);
int	gefs_wbmax(void);
void	gefs_wbdrop(Gefs*, Dent*);
void	gefs_wbabandon(Gefs*, Mount*);
void	gefs_epochstart(Gefs*);
void	gefs_epochend(Gefs*);
void	gefs_epochsleep(Gefs*, int, const char*, uint64_t);
int	gefs_bcmax(void);
void	gefs_bcrele(Gefs*, Blk*);
void	gefs_bcput(Gefs*, Dent*, vlong, Blk*);
Blk*	gefs_bcget(Dent*, vlong);
void	gefs_bcdrop1(Dent*, vlong);
void	gefs_bcdrop(Dent*);
int	gefs_epochclean(Gefs*);
void	gefs_epochdrain(Gefs*);
void	gefs_limbo(Gefs*, int op, Limbo*);
void	gefs_freeblk(Gefs*, Tree*, Blk*);
void	gefs_freebp(Gefs*, Tree*, Bptr);
int	gefs_logbarrier(Gefs*, Arena *, vlong);
int	gefs_killblk(Gefs*, Tree*, Bptr);
ushort	gefs_blkfill(Blk*);
uvlong	gefs_blkhash(Blk*);
uvlong	gefs_bufhash(void*, size_t);
u32int	gefs_ihash(uvlong);
void	gefs_finalize(Blk*);
int	gefs_sync(struct mount *, int, int, struct ucred *, struct proc *);
Mount*	gefs_getmount(Gefs*, char*);
int	gefs_clunkmount(Mount*);
Dent*	gefs_getdent(Mount*, vlong, Xdir*);
Dent*	gefs_finddent(Mount*, uvlong);
void	gefs_clunkdent(Mount*, Dent*);
void	gefs_touch(Dent*, Msg*, char*);
int	gefs_vget(struct mount*, ino_t, struct vnode**);
int	gefs_ioctl(void*);

Tree*	gefs_updatesnap(Gefs*, Tree*, char*, int);
int	gefs_tagsnap(Gefs*, Tree*, char*, int);
int	gefs_delsnap(Gefs*, Tree*, vlong, char*, int*);
void	gefs_freewait(Gefs*);
void	gefs_splicedl(Gefs*, Dlist*, Dlist*);
Tree*	gefs_opentree(Gefs*, vlong);
Tree*	gefs_opensnap(Gefs*, char*, int*);
void	gefs_closesnap(Gefs*, Tree*);
void	gefs_loadlog(Gefs*, Arena*, Bptr);
void	gefs_flushlog(Gefs*, Arena*);
int	gefs_compresslog(Gefs*, Arena*);
int	gefs_dlsync(Gefs*);
void	gefs_blkdealloc(Gefs*, vlong);
int	gefs_lowspace(Gefs*, vlong, int, int);
void	gefs_flushdev(Gefs*);
void	gefs_unraw(Blk*);
void	gefs_dropstale(Gefs*);
void	gefs_setval(Blk*, Kvp*);

Conn*	newconn(int, int, int);
void	putconn(Conn*);
int	gefs_upsert(Mount*, Msg*, int);
int	gefs_btupsert(Gefs*, Tree*, Msg*, int);
int	gefs_btpush(Gefs*, Tree*, Key*, char*, int*);
int	gefs_push(Mount*, Key*, char*, int*);
int	gefs_btlookup(Gefs*, Tree*, Key*, Kvp*, char*, int);
void	gefs_btnewscan(Scan*, char*, int);
int	gefs_btenter(Gefs*, Tree*, Scan*);
int	gefs_btnext(Gefs*, Scan*, Kvp*, int*);
void	gefs_btexit(Gefs*, Scan*);

int	gefs_checkflag(Blk *b, int, int);
void	gefs_setflag(Blk *b, int, int);

char*	estrdup(char*);

int	gefs_keycmp(Key *, Key *);
dev_t	gefs_snapdev(Gefs*, char*);
#define gefs_ino(qpath)	((qpath) == 0 ? Qrootino : (uvlong)(qpath))
#define gefs_vaflags(d)	((u_int)((d)->flag >> GEFS_FVASHIFT))
void	gefs_cpkey(Key*, Key*, char*, int);
void	gefs_cpkvp(Kvp*, Kvp*, char*, int);

/* for dumping */
void	getval(Blk*, int, Kvp*);
void	getmsg(Blk*, int, Msg*);
Bptr	getptr(Kvp*, int*);

void	initshow(void);
void	gefs_dump_bptr(Bptr);
void	gefs_dump_msg(Msg*, int);
void	gefs_dump_kvp(Kvp*, int);
void	gefs_dump_key(Key*);
void	gefs_dump_arange(Arange*);
void	gefs_dump_qid(Qid);
void	gefs_dump_blk(Gefs*, Blk*, char*, int);
void	gefs_dump_bp(Gefs*, Bptr, int);
void	gefs_dump_treeroot(Tree*);
int	checkfs(int);


#define dprint(...) \
//		if(debug) printf(__VA_ARGS__)

#define fatal(...) \
	do { printf(__VA_ARGS__); panic("gefs fatal"); } while(0)

#define tracex(msg, bp, v0, v1)	do {} while(0)
#define traceb(msg, bp)		do {} while(0)
#define tracev(msg, v0)		do {} while(0)
#define tracem(msg)		do {} while(0)

#define bassert(b, cond)	assert(cond)

//label_t*	_waserror(void);
//_Noreturn void	error(char*, ...);
//#define error(...)	panic("%s", __VA_ARGS__)
_Noreturn void	gefs_broke(char*, ...);
void	writetrace(void*, vlong);
void	_trace(char*, Bptr, vlong, vlong);
char*	packstr(char*, char*, char*, int);

void	dir2kv(vlong, Xdir*, Kvp*, char*, int);
void	dir2statbuf(Xdir*, struct vattr*);
void	dlist2kv(Dlist*, Kvp*, char*, int);
void	lbl2kv(char*, vlong, uint, Kvp*, char*, int);
void	link2kv(vlong, vlong, Kvp*, char*, int);
char*	retag2kv(vlong, vlong, int, int, Kvp*, char*, int);
void	tree2kv(Tree*, Kvp*, char*, int);

void	kv2dir(Kvp*, Xdir*);
void	unpackdval(char*, int, Xdir*);
void	kv2dlist(Kvp*, Dlist*);
void	kv2link(Kvp*, vlong*, vlong*);
void	kv2qid(Kvp*, Qid*);
void	kv2statbuf(Kvp*, struct vattr*);

char*	packarena(char*, int, Arena*);
char*	packbp(char*, int, Bptr*);
char*	packdkey(char*, int, vlong, char*, int);
char*	packdval(char*, int, Xdir*);
char*   packino(char *, int, vlong);
char*	packlbl(char*, int, char*);
char*	packsnap(char*, int, vlong);
char*	packsuper(char*, int, vlong);
char*	packtree(char*, int, Tree*);
char*	packsb(char*, int, Gefs*);

char*	unpackarena(Arena*, char*, int);
Bptr	unpackbp(char*, int);
char*	unpackdkey(char*, int, vlong*);
Tree*	unpacktree(Tree*, char*, int);
int	gefs_unpacksb(Gefs*, char*, int);
char*	unpackstr(char*, char*, char**);

Chan*	gefs_mkchan(int);
void*	gefs_chrecv(Chan*);
void	gefs_chsend(Chan*, void*);
void	gefs_freeamsg(Amsg*);
void	runfs(int, void*);
void	runmutate(int, void*);
void	runread(int, void*);
void	runcons(int, void*);
void	runtasks(int, void*);
void	runsync(int, void*);
int	gefs_syncfs(Gefs*);
int	gefs_dosync(Gefs*);
int	gefs_commit(Gefs*);
void	gefs_drain(Gefs*);
int	gefs_syncwait(Gefs*);
void	gefs_orphans(Mount*);
void	gefs_orphkey(Key*, vlong, char*);
void	gefs_sweep(void*);
void	runsnap(int, void*);

int	gefs_v2d(int);
int	gefs_d2v(int);
int	gefs_va2mode(int);
int	gefs_dent2vp(struct mount*, Mount*, Dent*, struct vnode**);
void	gefs_devinit(struct vnode**, Dent*);
void	gefs_eachvp(Dent*, struct vnode*, void (*)(struct vnode*, void*), void*);
int	gefs_d2m(int);

/* fuzzing and testing */
void	fzinit(void);
void	fzwrite(int, void*);
void	fzscan(int, void*);

/* debug prints */
void	gefs_rshowblk(Gefs*fs, Blk*, int, int);

/* vnops */
int	gefs_allocvp(struct mount*, struct vnode**, vlong);

/* Plan 9 compatibility */
#define ASSERT_LOCKED(lk)	assert(rw_status(lk) != 0)
#define agetv(p)	((vlong)atomic_load_long((void*)p))
#define agetp(p)	(*(p))
#define acasp(p, o, n)	atomic_cas_ptr(p, o, n)
#define acasl(p, o, n)	atomic_cas_uint(p, o, n)
#define getcallerpc(a)	((uintptr)__builtin_return_address(0))

extern int gefs_nfreeb, gefs_nkillb, gefs_nleak;

/*
 * Timers, see gefs_perfget(). Pnote counts without timing.
 * Keep in the order of perfname[] in util.c.
 */
enum {
	PFlookup,	/* VOP_LOOKUP */
	PFnchit,	/* ... answered by the name cache */
	PFread,		/* VOP_READ */
	PFwrite,	/* VOP_WRITE */
	PFsearch,	/* gefs_btlookup */
	PFlevel,	/* tree levels it went through */
	PFgetblk,	/* gefs_getblk */
	PFshared,	/* ... block was in use, nothing to do */
	PFbuf,		/* ... finding the buffer, or reading the disk */
	PFdisk,		/* ... had to read the disk */
	PFhash,		/* ... checksum of a block that is read */
	PFdropblk,	/* gefs_dropblk, last user */
	PFcopyio,	/* copying to or from the user */
	PFcowcopy,	/* copying the old block for a partial write */
	PFfinal,	/* checksum of a block that is written */
	PFupsert,	/* putting messages into the tree */
	PFclean,	/* gefs_epochclean */
	PFmax,
};
#ifdef GEFSPERF
uvlong	gefs_perfnow(void);
void	gefs_perfadd(int, uvlong);
void	gefs_perfclr(void);
struct gefs_perf;
void	gefs_perfget(struct gefs_perf*);
#define Pstart(v)	uvlong v = gefs_perfnow()
#define Pend(id, v)	gefs_perfadd(id, gefs_perfnow() - (v))
#define Pnote(id)	gefs_perfadd(id, 0)
#else
#define Pstart(v)	do {} while(0)
#define Pend(id, v)	do {} while(0)
#define Pnote(id)	do {} while(0)
#endif
