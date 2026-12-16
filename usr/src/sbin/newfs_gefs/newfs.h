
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
typedef struct Dlist	Dlist;
typedef struct Errctx	Errctx;
typedef struct Fmsg	Fmsg;
typedef struct Gefs	Gefs;
typedef struct Key	Key;
typedef struct Kvp	Kvp;
typedef struct Limbo	Limbo;
typedef struct Msg	Msg;
typedef struct Qent	Qent;
typedef struct Scan	Scan;
typedef struct Scanp	Scanp;
typedef struct Syncq	Syncq;
typedef struct Trace	Trace;
typedef struct Tree	Tree;
typedef struct Qid	Qid;
typedef struct Val	Val;
typedef struct Xdir	Xdir;

#define	UNPACK8(p)	(((uint8_t*)(p))[0])
#define	UNPACK16(p)	((((uint8_t*)(p))[0]<<8)|(((uint8_t*)(p))[1]))
#define	UNPACK32(p)	((((uint8_t*)(p))[0]<<24)|(((uint8_t*)(p))[1]<<16)|\
				(((uint8_t*)(p))[2]<<8)|(((uint8_t*)(p))[3]))
#define	UNPACK64(p)	(((uint64_t)(((uint8_t*)(p))[0])<<56)|((uint64_t)(((uint8_t*)(p))[1])<<48)|\
			((uint64_t)(((uint8_t*)(p))[2])<<40)|((uint64_t)(((uint8_t*)(p))[3])<<32)|\
			((uint64_t)(((uint8_t*)(p))[4])<<24)|((uint64_t)(((uint8_t*)(p))[5])<<16)|\
			((uint64_t)(((uint8_t*)(p))[6])<<8)|((uint64_t)(((uint8_t*)(p))[7])))

#define	PACK8(p,v)	do{(p)[0]=(v);}while(0)
#define	PACK16(p,v)	do{(p)[0]=(v)>>8;(p)[1]=((uint8_t)v);}while(0)
#define	PACK32(p,v)	do{(p)[0]=(v)>>24;(p)[1]=(v)>>16;(p)[2]=(v)>>8;(p)[3]=((uint8_t)v);}while(0)
#define	PACK64(p,v)	do{(p)[0]=(v)>>56;(p)[1]=(v)>>48;(p)[2]=(v)>>40;(p)[3]=(v)>>32;\
			   (p)[4]=(v)>>24;(p)[5]=(v)>>16;(p)[6]=(v)>>8;(p)[7]=((uint8_t)v)>>0;}while(0)

/* bits in Qid.type */
#define GEFS_QTDIR	0x80		/* type bit for directories */
#define GEFS_QTAPPEND	0x40		/* type bit for append only files */
#define GEFS_QTEXCL	0x20		/* type bit for exclusive use files */
#define GEFS_QTMOUNT	0x10		/* type bit for mounted channel */
#define GEFS_QTAUTH	0x08		/* type bit for authentication file */
#define GEFS_QTTMP	0x04		/* type bit for not-backed-up file */
#define GEFS_QTFILE	0x00		/* plain file */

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

enum {
	KiB	= 1024ULL,
	MiB	= 1024ULL*KiB,
	GiB	= 1024ULL*MiB,
	TiB	= 1024ULL*GiB,

	Lgblk	= 14,
	Blksz	= (1ULL<<Lgblk),

	/*
	 * Left unused between the superblock (block 1) and the first
	 * arena, from byte 2*Blksz on: installboot(8) puts the BIOS
	 * second stage /boot there.  Nothing in gefs reads or writes it;
	 * the arena addresses are in the superblock.
	 */
	Bootrsv	= 1*MiB,

	Nrefbuf	= 1024,			/* number of ref incs before syncing */
	Nfidtab	= 1024,			/* number of fit hash entries */
	Nflushtab = 1024,		/* flush table size */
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
	Qmainroot,
	Qadmroot,
	Qadmuser,
	Nreamqid,
};

enum {
	Qmagic	= 1ULL << 63,
	Qdump	= Qmagic,
	Qctl,
	Qstatus,
};

enum {
	Lmut	= 1 << 0,	/* can we modify snaps via this label */
	_Lauto	= 1 << 1,	/* deprecated: was auto snap */
	_Ltsnap	= 1 << 2,	/* deprecated: was skipping timed snaps */
};

enum {
	Tdat,
	Tpivot,
	Tleaf,
	Tlog,
	Tdlist,
	Tarena,
	Tsuper = 0x6765,	/* 'ge' bigendian */
};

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

struct Qid {
	uint64_t	path;
	uint32_t	vers;
	uint8_t		type;
};

struct Bptr {
	int64_t	addr;
	uint64_t	hash;
	int64_t	gen;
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
	Kino,
};

struct Blk {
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
			uint64_t	logh;	/* @4 for log body hash */
			Bptr	logp;	/* @12 next deadlist chain */
		};
	};

	Bptr	bp;
	int	ref;
	int32_t	flag;
	char	*data;
	char	buf[Blksz];
};

struct Xdir {
	/* file data */
	uint64_t	flag;	/* storage flag */
	Qid	qid;	/* unique id from server */
	uint32_t	mode;	/* permissions */
	int64_t	atime;	/* last read time: nsec */
	int64_t	mtime;	/* last write time: nsec */
	uint64_t	length;	/* file length */
	int	uid;	/* owner name */
	int	gid;	/* group name */
	int	muid;	/* last modifier name */
	char	*name;	/* last element of path */
	int	devt;	/* device type (if flag set) */
	dev_t	rdev;	/* device (if flag set) */
};
/*
 * Copyright (c) 2026 Ori Bernstein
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
 */

struct Arena {
	struct rwlock	lk;
	Blk	**queue;
	int	nqueue;
	Blk	*logbuf[2];	/* preallocated log pages */
	Blk*	h0;		/* arena header */
	Blk*	h1;		/* arena footer */
	Blk	**q;		/* write queue */
	int64_t	nq;
	int64_t	size;
	int64_t	used;
	int64_t	reserve;
	/* allocation log */
	int64_t	lastlogsz;	/* size after last compression */
	int64_t	nlog;		/* number of blocks in log */
	Bptr	loghd;		/* allocation log */
	Blk	*logtl;		/* end of the log, open for writing */
	Syncq	*sync;
};

struct Tree {
	/* in-memory */
	struct rwlock	lk;
	int	memref;	/* number of in-memory references to this */
	int64_t	memgen;	/* wip next generation */
	int	dirty;

	/* on-disk */
	int	nref;	/* number of forks */
	int	nlbl;	/* number of labels */
	int	ht;	/* height of the tree */
	uint	flag;	/* flag set */
	Bptr	bp;	/* block pointer of root */
	int64_t	gen;	/* generation */
	int64_t	pred;	/* previous snapshot */
	int64_t	succ;	/* next snapshot */
	int64_t	base;	/* base snapshot */
};

struct Dlist {
	Dlist	*cnext;	/* cache next entry */
	Dlist	*cprev;	/* cache prev entry */
	Dlist	*chain;	/* hash table chain */
	int	dirty;	/* need tree update */
//	Blk	*ins;	/* loaded head */

	int64_t	gen;	/* deadlist gen */
	int64_t	bgen;	/* birth gen */
	Bptr	hd;	/* deadlist head */
	Bptr	tl;	/* deadlist tail */
	int	logsz;	/* used space in hd */
};

/*
 * Overall state of the file sytem.
 * Shadows the superblock contents.
 */
struct Gefs {
	int	blksz;
	int	bufspc;
	Tree	snap;
	Dlist	snapdl;
	int	narena;
	int64_t	flag;
	int64_t	nextqid;	/* protected by mutlk */
	int64_t	nextgen;	/* protected by mutlk */
	int64_t	qgen;
	Bptr	*arenabp;

	/* superblocks */
	Bptr	sb0;	/* primary */
	Bptr	sb1;	/* backup */

	/* arena allocation */
	Arena	*arenas;
	long	syncing;
	long	nsyncers;
	long	nreaders;

};

char*	packarena(char*, int, Arena*);
char*	packbp(char*, int, Bptr*);
char*	packdkey(char*, int, int64_t, char*, int);
char*	packdval(char*, int, Xdir*);
char*	packlbl(char*, int, char*);
char*	packsnap(char*, int, int64_t);
char*	packsuper(char*, int, int64_t);
char*	packtree(char*, int, Tree*);
char*	packsb(char*, int, Gefs*);
void	setval(Blk*, Kvp*);
void	fillxdir(Xdir*, int64_t, char*, int, int, int64_t);

char*	unpackarena(Arena*, char*, int);
Bptr	unpackbp(char*, int);
char*	unpackdkey(char*, int, int64_t*);
Tree*	unpacktree(Tree*, char*, int);
int	unpacksb(Gefs*, char*, int);
char*	unpackstr(char*, char*, char**);

void	dir2kv(int64_t, Xdir*, Kvp*, char*, int);
void	dlist2kv(Dlist*, Kvp*, char*, int);
void	lbl2kv(char*, int64_t, uint, Kvp*, char*, int);
void	link2kv(int64_t, int64_t, Kvp*, char*, int);
char*	retag2kv(int64_t, int64_t, int, int, Kvp*, char*, int);
void	tree2kv(Tree*, Kvp*, char*, int);
void	finalize(Blk*);
void	syncblk(Blk*);

uint64_t	bufhash(void*, size_t);
uint64_t	blkhash(Blk*);
