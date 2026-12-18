#include <sys/queue.h>
#include <sys/tree.h>

typedef struct Amsg	Amsg;
typedef struct Arange	Arange;
typedef struct Arena	Arena;
typedef struct Bfree	Bfree;
typedef struct Blk	Blk;
typedef struct Bptr	Bptr;
typedef struct Bucket	Bucket;
typedef struct Chan	Chan;
typedef struct Conn	Conn;
typedef struct Cron	Cron;
typedef struct Dent	Dent;
typedef struct Dcur	Dcur;
typedef struct Uioproc	Uioproc;
typedef struct Dmap	Dmap;
typedef struct Dvp	Dvp;
typedef struct Wblk	Wblk;
typedef struct Dlist	Dlist;
typedef struct Errctx	Errctx;
typedef struct Gefs	Gefs;
typedef struct Key	Key;
typedef struct Kvp	Kvp;
typedef struct Limbo	Limbo;
typedef struct Mount	Mount;
typedef struct Msg	Msg;
typedef struct Qent	Qent;
typedef struct Scan	Scan;
typedef struct Scanp	Scanp;
typedef struct Syncq	Syncq;
typedef struct Trace	Trace;
typedef struct Tree	Tree;
typedef struct Qid	Qid;
typedef struct Rahead	Rahead;
typedef struct Val	Val;
typedef struct Xdir	Xdir;

enum {
	KiB	= 1024ULL,
	MiB	= 1024ULL*KiB,
	GiB	= 1024ULL*MiB,
	TiB	= 1024ULL*GiB,

	Lgblk	= 14,
	Blksz	= (1ULL<<Lgblk),

	Nrefbuf	= 1024,			/* number of ref incs before syncing */
	Nfidtab	= 1024,			/* number of fit hash entries */
	Nflushtab = 1024,		/* flush table size */
	Nmapmax	= 1024,			/* most blocks a Dent remembers */
	Nkeepbuf = 1024,		/* freed blocks whose buffer we keep */
	Nstale	= 64,			/* see gefs_dropstale() */
	Nlimbo	= 256,			/* see gefs_epochclean() */
	Nmapfill = 64,			/* most to look up at once */
	Ndcur	= 4,			/* places to go on reading a dir */
	Nscanra	= 32,			/* leaves to read ahead in a scan */
	Nramin	= 4,			/* blocks to read ahead at first */
	Nramax	= 64,			/* and at most */
	Nwbmin	= 256,			/* blocks that may wait for a sync, */
	Nwbmax	= 4096,			/* depending on memory: gefs_wbmax() */
	Nwbatch	= 32,			/* put into the tree at once */
	Ndtab	= 1024,			/* number of dir tab entries */
	Max9p	= 32*KiB,		/* biggest message size we're willing to negotiate */
	Nsec	= 1000LL*1000*1000,	/* nanoseconds to the second */
	Maxent	= 256,			/* maximum size of ent key, with terminator */
	Maxname	= Maxent-1-9-1,		/* maximum size of a name element */
	Maxuname= 64,			/* maximum length of a username */
	Maxtag	= 1<<16,		/* maximum tag in 9p */

	/*
	 * Kpmax must be no more than 1/4 of pivspc, or
	 * there is no way to get a valid split of a
	 * maximally filled tree.
	 */
	Keymax	= Maxent,		/* key data limit */
	Inlmax	= 512,			/* inline data limit */
	Ptrsz	= 24,			/* off, hash, gen */
	Pptrsz	= 26,			/* off, hash, gen, fill */
	Fillsz	= 2,			/* block fill count */
	Offksz	= 17,			/* type, qid, off */
	Snapsz	= 9,			/* tag, snapid */
	Dpfxsz	= 9,			/* directory prefix */
	Upksz	= 9,			/* directory prefix */
	Dlksz	= 1+8+8,		/* tag, death, birth */
	Dlvsz	= Ptrsz+Ptrsz,		/* hd,tl of deadlist */
	Dlkvpsz	= Dlksz+Dlvsz,		/* full size of dlist kvp */
	Treesz	= 4+4+4+4		/* ref, ht, flg, gen, pred, succ, base, root */
		  +8+8+8+8+Ptrsz,
	Kvmax	= Keymax + Inlmax,	/* Key and value */
	Kpmax	= Keymax + Ptrsz,	/* Key and pointer */
	Wstatmax = 4+8+8+8,		/* mode, size, atime, mtime */
	Arenasz	= 8+8+8+8,		/* loghd, loghash, size, used */
	
	Pivhdsz		= 10,
	Leafhdsz	= 6,
	Loghdsz		= 2+2+8+Ptrsz,			/* type, len, hash, chain */
	Rootsz		= 4+Ptrsz,			/* root pointer */
	Pivsz		= Blksz - Pivhdsz,
	Bufspc		= (Blksz - Pivhdsz)/2,		/* pivot room */
	Pivspc		= Blksz - Pivhdsz - Bufspc,
	Logspc		= Blksz - Loghdsz,
	Logslop		= 16+16+8,			/* val, nextb, chain */
	Leafspc 	= Blksz - Leafhdsz,
	Msgmax  	= 1 + (Kvmax > Kpmax ? Kvmax : Kpmax),
	Estacksz	= 64,
	Maxprocs	= 128,
};

enum {
	/*
	 * dent: pqid[8] qid[8] a directory entry key.
	 * ptr:  off[8] hash[8] gen[8] a key for an Dir block.
	 * dir:  serialized Xdir
	 */

	/* fs keys */
	Kdat,	/* qid[8] off[8] => ptr:		pointer to data page */
	Kent,	/* pqid[8] name[n] => dir[n]:		serialized Dir */
	Kup,	/* qid[8] => Kent:			parent dir */

	/* snapshot keys */
	Klabel,	/* name[] => snapid[]:			snapshot label */
	Ksnap,	/* sid[8] => ref[8], tree[52]:		snapshot root */
	Kdlist,	/* snap[8] gen[8] => hd[ptr],tl[ptr]	deadlist  */

	/* configuration */
	Kconf,	/* name[] => value[] */

	Khref,	/* qid[8] => refs[8] 			hardlink refs */
	Kino, /* add hardlink stuff */

	Korph,	/* qid[8] => 1[1]	deleted, but its data is not freed yet */
};

enum {
	Bdirty	= 1 << 0,
	Bfinal	= 1 << 1,
	Bfreed	= 1 << 2,
	Bpin	= 1 << 3,
	Bqueued	= 1 << 4,
	Blimbo	= 1 << 5,
	Bstatic	= 1 << 6,
};

enum {
	Lmut	= 1 << 0,	/* can we modify snaps via this label */
	_Lauto	= 1 << 1,	/* deprecated: was auto snap */
	_Ltsnap	= 1 << 2,	/* deprecated: was skipping timed snaps */
};

enum {
	Qmagic	= 1ULL << 63,
	Qrootino = Qmagic - 1,	/* inode number of qid 0: 0 means "no file" */
	Qdump	= Qmagic,
	Qctl,
	Qstatus,
	Qdev,
};

#define Zb	(Bptr){-1, -1, -1}
#define Tmfmt	"YYYY.MM.DD[_]hh:mm:ss"
#define Version	"gefs9.00"

/* internal errors */
//#define Efs	(abort(), "fs broke")
extern char Efs[];
extern char Ecorrupt[];
extern char Efsvers[];
extern char Eimpl[];
extern char Ebotch[];
extern char Eio[];
extern char Enofid[];
extern char Efid[];
extern char Etype[];
extern char Edscan[];
extern char Esrch[];
extern char Eexist[];
extern char Emode[];
extern char Efull[];
extern char Estuffed[];
extern char Eauth[];
extern char Elength[];
extern char Eperm[];
extern char Einuse[];
extern char Ebadf[];
extern char Ename[];
extern char Enomem[];
extern char Eattach[];
extern char Enosnap[];
extern char Esnap[];
extern char Esnapr[];
extern char Edir[];
extern char Esyntax[];
extern char Enouser[];
extern char Enogrp[];
extern char Efsize[];
extern char Ebadu[];
extern char Erdonly[];
extern char Elocked[];
extern char Eauthp[];
extern char Eauthd[];
extern char Eauthph[];
extern char Ephase[];
extern char Enone[];
extern char Enoauth[];

extern char Ewstatb[];
extern char Ewstatd[];
extern char Ewstatg[];
extern char Ewstatl[];
extern char Ewstatm[];
extern char Ewstato[];
extern char Ewstatp[];
extern char Ewstatq[];
extern char Ewstatu[];
extern char Ewstatv[];
extern char Enempty[];

/*
 * All metadata blocks share a common header:
 * 
 *	type[2]
 *
 * The None type is reserved for file data blocks
 * and refcount blocks.
 *
 * The superblock has this layout:
 *	version[8]	always "gefsNNNNN"
 *	blksz[4]	block size in bytes
 *	bufsz[4]	portion of leaf nodes
 *			allocated to buffers,
 *			in bytes
 *	height[4]	tree height of root node
 *	rootb[8]	address of root in last
 *			snapshot.
 *	rooth[8]	hash of root node
 *	narena[4]	number of arenas in tree
 *	flag[8]	feature flag
 *	gen[8]		The flush generation
 *
 * The arena zone blocks have this layout, and
 * are overwritten in place:
 *
 *	log[8]		The head of the alloc log
 *	logh[8]		The hash of the alloc log
 *
 * The log blocks have this layout, and are one of
 * two types of blocks that get overwritten in place:
 *
 *	hash[8]		The hash of the previous log block
 *
 *	The remainder of the block is filled with log
 *	entries. Each log entry has at least 8 bytes
 *	of entry. Some are longer. The opcode is or'ed
 *	into the low order bits of the first vlong.
 *	These ops take the following form:
 *
 *	Alloc, Free:
 *		off[8] len[8]
 *	Alloc1, Free1:
 *		off[8]
 *	Ref:
 *		off[8]
 *	Flush:	
 *		gen[8]
 *
 * Pivots have the following layout:
 *
 *	nval[2]
 *	valsz[2]
 *	nbuf[2]
 *	bufsz[2]
 *
 * Leaves have the following layout:
 *
 *	nval[2]
 *	valsz[2]
 *	pad[4]sure, 
 *
 * Within these nodes, pointers have the following
 * layout:
 *
 *	off[8] hash[8] fill[2]
 */
enum {
	Tdat,
	Tpivot,
	Tleaf,
	Tlog,
	Tdlist,
	Tarena,
	Tsuper = 0x6765,	/* 'ge' bigendian */
};

enum {
	Vinl,	/* Inline value */
	Vref,	/* Block pointer */
};

enum {
	GBraw	= 1<<0,
	GBwrite	= 1<<1,
	GBnochk	= 1<<2,
};

enum {
	Onop,		/* nothing */
	Oinsert,	/* new kvp */
	Odelete,	/* delete kvp */
	Oclearb,	/* free block ptr if exists */
	Oclobber,	/* remove file if it exists */
	Owstat,		/* update kvp dirent */
	Orelink,	/* rechain forwards */
	Oreprev,	/* rechain backwards */
	Oincref,	/* adjust refs on snap */
	Nmsgtype,	/* maximum message type */
};

enum {
	Magic = 0x979b929e98969c8c,
};

/*
 * Wstat ops come with associated data, in the order
 * of the bit flag.
 */
enum{
	/* wstat flag */
	Owsize	= 1<<0,	/* [8]fsize: update file size */
	Owmode	= 1<<1,	/* [4]mode: update file mode */
	Owmtime	= 1<<2, /* [8]mtime: update mtime, in nsec */
	Owatime	= 1<<3, /* [8]atime: update atime, in nsec */
	Owuid	= 1<<4,	/* [4]uid: set uid */
	Owgid	= 1<<5,	/* [4]uid: set gid */
	Owmuid	= 1<<6,	/* [4]uid: set muid */
	Touchsz	= 1+8,	/* Owmtime and the time: gefs_touch() */
};

/* bits in Qid.type */
#define GEFS_QTDIR	0x80		/* type bit for directories */
#define GEFS_QTAPPEND	0x40		/* type bit for append only files */
#define GEFS_QTEXCL	0x20		/* type bit for exclusive use files */
#define GEFS_QTMOUNT	0x10		/* type bit for mounted channel */
#define GEFS_QTAUTH	0x08		/* type bit for authentication file */
#define GEFS_QTTMP	0x04		/* type bit for not-backed-up file */
#define GEFS_QTFILE	0x00		/* plain file */

#define GEFS_DEVBLK	1
#define GEFS_DEVCHR	2
#define GEFS_DEVSOCK	3
#define GEFS_DEVFIFO	4

/* bits in Dir.mode */
#define GEFS_DMDIR	0x80000000	/* mode bit for directories */
#define GEFS_DMAPPEND	0x40000000	/* mode bit for append only files */
#define GEFS_DMEXCL	0x20000000	/* mode bit for exclusive use files */
#define GEFS_DMMOUNT	0x10000000	/* mode bit for mounted channel */
#define GEFS_DMAUTH	0x08000000	/* mode bit for authentication file */
#define GEFS_DMTMP	0x04000000	/* mode bit for non-backed-up files */
#define GEFS_DMREAD	0x4		/* mode bit for read permission */
#define GEFS_DMWRITE	0x2		/* mode bit for write permission */
#define GEFS_DMEXEC	0x1		/* mode bit for execute permission */

#define GEFS_FSYMLINK	0x1		/* attribute bit to track symlinks */
#define GEFS_FREFCNT	0x2		/* attribute to indicate refcount */
#define GEFS_FDEVNOD	0x4		/* attribute to indicate refcount */
/* the high 32 bits of Xdir.flag hold the chflags(2) flags: gefs_vaflags() */
#define GEFS_FVASHIFT	32

/*
 * Operations for the allocation log.
 */
enum {
	LogNop,		/* unused */
	/* 1-wide entries */
	LogAlloc1,	/* alloc a block */
	LogFree1,	/* free a block */
	LogSync,	/* sync barrier for replay */

	/* 2-wide entries */
#define	Log2wide	LogAlloc
	LogAlloc,	/* alloc a range */
	LogFree,	/* free a range */
};

enum {
	AOnone,
	AOsnap,
	AOsync,
	AOhalt,
	AOclear,
	AOsetcfg,
	AOclrcfg,
};

enum {
	DFblk,
	DFbp,
	DFmnt,
	DFtree,
	DFclose,
};

struct Qid {
	uvlong	path;
	ulong	vers;
	uchar	type;
};

struct Limbo {
	Limbo	*next;
	int	op;
};

struct Bptr {
	vlong	addr;
	uvlong	hash;
	vlong	gen;
};

struct Key {
	char	*k;
	int	nk;
};

struct Val {
	short	nv;
	char	*v;
};

struct Kvp {
	Key k;
	Val v;
};

struct Msg {
	char	op;
	Kvp p;
};

struct Dlist {
	Limbo	limbo;
	Dlist	*cnext;	/* cache next entry */
	Dlist	*cprev;	/* cache prev entry */
	Dlist	*chain;	/* hash table chain */
	int	dirty;	/* need tree update */
//	Blk	*ins;	/* loaded head */

	vlong	gen;	/* deadlist gen */
	vlong	bgen;	/* birth gen */
	Bptr	hd;	/* deadlist head */
	Bptr	tl;	/* deadlist tail */
	int	logsz;	/* used space in hd */
};

struct Errctx {
	long	tid;
	char	err[128];
	label_t	errlab[Estacksz];
	int	nerrlab;
};

struct Arange {
	Avl avl;
	vlong	off;
	vlong	len;
};

struct Bucket {
	Blk	*b;
};

struct Amsg {
	int	op;
	int	*done;	/* AOsync: result goes here, and wakeup */
	int	fd;
	union {
		/* AOsync, AOhalt: no data */
		struct {	/* AOsnap */
			char	old[128];
			char	new[128];
			int	flag;
			char	delete;
			void	*rz;
		};
		struct { /* AOsetcfg AOclrcfg */
			char	snap[128];
			char	key[32];
			char	val[128];
		};
		struct {	/* AOclear */
			Mount	*mnt;
			Dent	*dent;
			vlong	qpath;
			vlong	off;
			vlong	end;
			char	orphan;	/* then delete its Korph record */
		};
	};
};

struct Tree {
	Limbo	limbo;

	/* in-memory */
	struct rwlock	lk;
	Along	memref;	/* number of in-memory references to this */
	vlong	memgen;	/* wip next generation */
	int	dirty;

	/* on-disk */
	int	nref;	/* number of forks */
	int	nlbl;	/* number of labels */
	int	ht;	/* height of the tree */
	uint	flag;	/* flag set */
	Bptr	bp;	/* block pointer of root */
	vlong	gen;	/* generation */
	vlong	pred;	/* previous snapshot */
	vlong	succ;	/* next snapshot */
	vlong	base;	/* base snapshot */
};

struct Bfree {
	Limbo	lhd;
	Bptr	bp;
};

struct User {
	int	id;
	int	lead;
	int	*memb;
	int	nmemb;
	char	name[128];
};

enum {
	/* in priority order */
	Qnone,
	Qfence,
	Qwrite,
	Qfree,
};

struct Qent {
	vlong	qgen;
	Bptr	bp;
	Blk	*b;
	int	op;
};

struct Syncq {
	struct rwlock	lk;
	char	fullrz;
	char	emptyrz;
	Qent	*heap;
	int	nheap;
	int	heapsz;
};

struct Trace {
	int	tid;
	int	qgen;
	char	msg[16];
	Bptr	bp;
	vlong	v0;
	vlong	v1;
};

/*
 * Overall state of the file sytem.
 * Shadows the superblock contents.
 */
struct Gefs {
	Gefs	*next;
	int	ref;

	int	blksz;
	int	bufspc;
	Tree	snap;
	/*
	 * when freeing blocks, there are 3 places that
	 * the dirty blocks may come from; we can get them
	 * from freeing blocks when updating the snap tree,
	 * from freeing dlists, or from dropping dlists.
	 * 
	 * we can't reuse the blocks until after the superblock
	 * points at a new tree that doesn't include them, so
	 * this is where we stash the blocks until the sync()
	 * call completes.
	 */
	Dlist	snapdl;		/* on disk */
	/*
	 * What snapdl was at the last sync. The superblock has it, so
	 * the blocks that make up the list have to stay as they are.
	 * Those listed in it can be used again when there has been a
	 * moment without readers (waitok).
	 */
	Dlist	waitdl;		/* protected by synclk */
	int	waitok;
	int	narena;
	vlong	flag;
	vlong	nextqid;	/* protected by mutlk */
	vlong	nextgen;	/* protected by mutlk */
	vlong	qgen;		/* protected by synclk */
	Bptr	*arenabp;

	/* superblocks */
	Bptr	sb0;	/* primary */
	Bptr	sb1;	/* backup */

	/* arena allocation */
	Arena	*arenas;
	Along	roundrobin;
	long	syncing;
	long	nsyncers;
	long	nreaders;
	Along	nprocs;

	struct rwlock	synclk;
	short		syncrz;

	struct rwlock	quitlk;
	short		quitrz;

	short		ioctlrz;

	struct rwlock	mountlk;
	Aptr	mounts;	/* Mount* */
	Mount	*snapmnt;
	Conn	*conns;

	Chan	*wrchan;
	Chan	*admchan;
	Chan	**rdchan;

	struct rwlock	mutlk;

	/* files that are newer than the tree; protected by mutlk */
	TAILQ_HEAD(, Dent) wbq;
	int	nwb;		/* blocks of all of them */
	Along	nbc;		/* blocks held in Dent maps: gefs_bcput() */
	Along	nfreed;		/* blocks freed since the last sync */

	/* see gefs_commit(); the kernel lock protects these */
	uint	syncreq;	/* how many asked for a sync */
	uint	syncdone;	/* those up to this one have it */
	int	syncbusy;	/* one of them is doing it for all */

	/* copies that are still being written, see gefs_tailwait() */
	Blk	**tail;		/* protected by synclk */
	int	ntail;
	int	fixsb1;		/* sb1 on the disk is an old one */

	Along	epoch;	/* reader count << 2 | generation */
	Along	epochwant;	/* sleeping on &epoch: gefs_epochsleep() */
	Aptr	limbo[3]; /* Limbo* */
	Along	nlimbo;
	struct rwlock	epochlk;

	Syncq	syncq[32];

	struct vnode	*dev;
	Along	rdonly;
	int	noauth;
	int	usereserve;
	int	debug;

	/* slow block io */
	struct rwlock	blklk[32];
	
	/* deadlist cache */
	Dlist	**dlcache;
	Dlist	*dlhead;
	Dlist	*dltail;
	int	dlcount;
	int	dlcmax;

	/* dirty is not a lock */
	struct rwlock	bpinlk;
	Blk		*bpin[512];

	/* addresses of freed blocks whose buffers are kept: gefs_keepbuf() */
	vlong		keep[Nkeepbuf];
	uint		nkeep;

	/* blocks the snap tree lost since the last sync; under mutlk */
	vlong		stale[Nstale];
	int		nstale;

	/* preallocated deferred frees */
	struct rwlock	bfreelk;
	short	bfreerz;
	Bfree	*bfree;

	Trace	*trace;
	Along	traceidx;
	long	ntrace;
};

struct Arena {
	struct rwlock	lk;
	Avltree *free;
	Blk	**queue;
	int	nqueue;
	Blk	*logbuf[2];	/* preallocated log pages */
	Bptr	h0;		/* arena header */
	Bptr	h1;		/* arena footer */
	Blk	**q;		/* write queue */
	vlong	nq;
	vlong	size;
	vlong	used;
	vlong	reserve;
	/* allocation log */
	vlong	lastlogsz;	/* size after last compression */
	vlong	nlog;		/* number of blocks in log */
	Bptr	loghd;		/* allocation log */
	Blk	*logtl;		/* end of the log, open for writing */
	int	logdirty;	/* the log has entries after its last LogSync */
	vlong	needgen;	/* put this LogSync before the next; or -1 */
	int	fixh1;		/* h1 on the disk is an old one */
	Syncq	*sync;
};

struct Xdir {
	/* file data */
	uvlong	flag;	/* storage flag */
	Qid	qid;	/* unique id from server */
	ulong	mode;	/* permissions */
	vlong	atime;	/* last read time: nsec */
	vlong	mtime;	/* last write time: nsec */
	uvlong	length;	/* file length */
	int	uid;	/* owner name */
	int	gid;	/* group name */
	int	muid;	/* last modifier name */
	char	*name;	/* last element of path */
	int	devt;	/* device type (if flag set) */
	dev_t	rdev;	/* device (if flag set) */
};

/* a block that is not in the tree yet, see gefs_wbwrite() */
struct Wblk {
	RBT_ENTRY(Wblk)	ent;
	vlong	off;
	Blk	*b;
};
RBT_HEAD(Wbtree, Wblk);
RBT_PROTOTYPE(Wbtree, Wblk, ent, gefs_wbcmp);

/* where a block of a file is, see gefs_findblk() */
struct Dmap {
	vlong	off;	/* -1: not used */
	Bptr	bp;
	Blk	*b;	/* the block, held: see gefs_bcput() */
};

/*
 * Where a reader of a directory is: the offset readdir() gave it (a
 * cookie made from the name, see dircookie()) and that name.
 */
struct Dcur {
	vlong	cookie;		/* 0: not used */
	int	nname;
	char	name[Maxent];
};

/* A process copying to or from user memory with de->lk held */
struct Uioproc {
	struct proc	*p;
	Uioproc	*next;
};

/* A vnode of a Dent: each mount of a snapshot has its own. */
struct Dvp {
	Dvp	*next;
	struct vnode	*vp;	/* vp->v_mount says which mount */
};

struct Dent {
	struct rwlock lk;
	Gefs	*fs;
	Key	k;
	Key mk;
	Xdir	d;
	Dent	*next;
	char	truncrz;
	vlong	up;
	Along	ref;
	vlong	nlink;		/* from Khref; 1 when not linked */
	char	used;		/* had a vnode: d may be newer than what was read */
	char	gone;		/* deleted; nlink is 0 */
	char	orphan;		/* gone, and has a Korph record */
	char	trunc;
	Dcur	*dcur;	/* where readers of this dir are, see gefs_readdir() */
	struct mutex	uiolk;	/* protects uiop */
	Uioproc	*uiop;		/* see gefs_uioenter() */
	struct mutex	sublk;	/* protects the next three: gefs_nsub() */
	vlong	nsub;		/* subdirectories, if nsubok */
	int	nsubgen;	/* odd while they change */
	char	nsubok;
	int	ndcur;	/* the next one to use */
	char	mkbuf[9];	/* Kino key: 1 type byte + 8-byte qid */
	struct lockf_state *lockf;	/* byte-range locks (fcntl/flock) */
	struct rwlock	vlk;	/* protects vps, nvp and orphan's clearing */
	Dvp	*vps;		/* this file's vnodes, at most one per mount */
	int	nvp;
	struct mutex	maplk;	/* protects the next three */
	Dmap	*map;		/* some of the blocks of the file */
	int	nmap;
	vlong	mapnext;	/* a search for this one: reading in order */

	/* reading ahead, see gefs_ramiss(); only hints */
	vlong	ranext;		/* a read from here: reading in order */
	vlong	raend;		/* the blocks before this are on their way */
	vlong	ramark;		/* start more when a read gets here; 0: don't */
	int	rawin;		/* how many blocks ahead */

	/* what is newer than the tree, see gefs_wbwrite() */
	struct Wbtree	wblk;	/* blocks; protected by lk */
	char	wstat;		/* size, mode, mtime; protected by lk */
	char	wqueued;	/* on fs->wbq, which holds a reference */
	vlong	wnext;		/* next one for gefs_wbflush() */
	Mount	*wmnt;
	TAILQ_ENTRY(Dent) wbent;

	union {
		char	buf[Maxent];
		void	*auth;
	};
};

/* A read that may have to wait for the disk: what else it could start. */
struct Rahead {
	Dent	*de;
	vlong	off;		/* the block it is at */
	vlong	end;		/* where the read ends */
	int	seq;		/* it goes on where the last one ended */
};

struct Cron {
	int	i;
	int	cnt;
	vlong	div;
	vlong	last;
	char	*tag;
	char	(*lbl)[128];
};

struct Mount {
	Limbo	lhd;
	struct rwlock lk;
	Gefs	*fs;
	Mount	*next;
	Along	ref;
	vlong	gen;
	char	name[64];
	Aptr	root;	/* Tree*, EBR protected */
	int	flag;
	vlong	nclear;	/* blocks cleared since gefs_pushdel() */
	Along	nforget;	/* Dents freed that were in use, same */
	Along	nremove;	/* files deleted or renamed, see gefs_lookup() */
	Along	nname;		/* names that changed, see gefs_namechg() */
	int	orphdone;	/* gefs_orphans() was here */
	int	hasroot;	/* rootqid is valid */
	uvlong	rootqid;	/* file number of the root directory */
	dev_t	dev;		/* st_dev of its files, see gefs_snapdev() */

	/* open directory entries */
	struct rwlock	dtablk;
	Dent	*dtab[Ndtab];

	/* snapshot scheduling */
	Cron	cron[3];
};

struct Conn {
	Conn	*next;

	struct rwlock	wrlk;

	int	rfd;
	int	wfd;
	int	cfd;
	int	iounit;
	int	versioned;
	int	authok;
	int	hangup;

	Along	ref;

};

enum {
	POmod,
	POrot,
	POsplit,
	POmerge,
};

struct Scanp {
	int	bi;
	int	vi;
	Blk	*b;
};

struct Scan {
	vlong	offset;	/* last read offset */
	char	first;
	char	donescan;
	char	ra;	/* read the next leaves ahead */
	char	overflow;
	char	present;
	int	ht;
	Kvp	kv;
	Key	pfx;
	char	kvbuf[Kvmax];
	char	pfxbuf[Keymax];
	Scanp	*path;
};

struct Blk {
	Limbo	lhd;
	/* cache entry */
	Blk	*cnext;
	Blk	*cprev;
	Blk	*hnext;

	/* serialized to disk in header */
	short	type;	/* @0, for all */
	union {
		struct {
			short	nval;	/* @2, for Leaf, Pivot: data[0:2] */
			short	valsz;	/* @4, for Leaf, Pivot: data[2:4] */
			short   nbuf;	/* @6, for Pivot */
			short   bufsz;	/* @8, for Pivot */
		};
		struct {
			int	logsz;	/* @2 for allocation log */
			uvlong	logh;	/* @4 for log body hash */
			Bptr	logp;	/* @12 next deadlist chain */
		};
	};

	/* debug */
	uintptr queued;
	uintptr lasthold;
	uintptr lasthold0;
	uintptr lastdrop;
	uintptr	enqueued;
	uintptr cached;
	uintptr uncached;
	uintptr	alloced;
	uintptr	freed;

	Bptr	bp;
	Along	ref;
	Along	flag;
	char	*data;
	struct buf	*b;
};

struct Chan {
	struct rwlock	lk;			/* to manipulate values */
	char		empty;
	char		full;

	int	size;		/* size of queue */
	int	loc;		/* circular pointer */
	int	count;		/* how many in queue */
	void*	args[1];	/* list of saved pointers, [->size] */
};
