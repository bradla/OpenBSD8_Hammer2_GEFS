/*	$OpenBSD$	*/
/*
 *  All rights reserved.
 *
 *  Redistribution and use in source and binary forms, with or without
 *  modification, are permitted provided that the following conditions
 *  are met:
 *  1. Redistributions of source code must retain the above copyright
 *     notice, this list of conditions and the following disclaimer.
 *  2. Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *  3. The name of the author may not be used to endorse or promote products
 *     derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR `AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT,
 * INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
 * STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */
/*
 * Standalone (bootloader) read-only gefs support for libsa.
 *
 * Enough of gefs for boot(8) and efiboot to load a kernel from a gefs
 * root partition: superblock, snapshot label -> tree, path lookup
 * (including hard links, symlinks, "." and ".."), file data, stat and
 * readdir.  Nothing is ever written.
 *
 * FORMAT SUMMARY
 * --------------
 *   - 16 KiB blocks; block addresses are byte offsets into the partition.
 *   - Every tree and data block is checked against the MetroHash64
 *     (seed 0x6765) stored in the pointer to it.
 *   - Trees are B-epsilon trees: pivot nodes keep a buffer of pending
 *     messages not yet pushed down to the leaves.  A lookup takes the
 *     leaf value for the key, then applies that key's messages from the
 *     lowest pivot up to the root.
 *   - Superblock -> snapshot tree; Klabel "main" -> snapshot id;
 *     Ksnap id -> root of the file system tree.
 *   - File system tree: Kent (parent qid, name) -> directory entry;
 *     Kdat (qid, offset) -> data block pointer; Kup qid -> parent;
 *     Kino qid -> metadata of a hard-linked file.
 *
 * Written to work in the 32-bit BIOS boot as well as efiboot: no 64-bit
 * division, small stack use, and a small block cache.
 */

#ifndef GEFS_HOSTTEST
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/dirent.h>
#include <lib/libsa/stand.h>
#include <lib/libsa/gefs.h>
#endif

/* Source: sys/gefs/dat.h (Lgblk, Blksz, Pivhdsz, Leafhdsz, Bufspc, ...) */
#define G_BLKSZ		16384
#define G_VERSION	"gefs9.00"
#define G_HASHSEED	0x6765
#define G_PIVHDSZ	10
#define G_LEAFHDSZ	6
#define G_BUFSPC	((G_BLKSZ - G_PIVHDSZ) / 2)
#define G_PIVSPC	(G_BLKSZ - G_PIVHDSZ - G_BUFSPC)
#define G_KVMAX		(256 + 512)	/* Kvmax = Keymax + Inlmax */
#define G_MAXNAME	(256 - 1 - 9 - 1)	/* Maxname */
#define G_TREESZ	72		/* Treesz */

/* local limits (not format) */
#define G_MAXHT		16		/* sanity bound on tree height */
/*
 * Cached tree blocks.  BIOS /boot has about 277KB of heap for everything,
 * alloc() never joins freed blocks, and the hammer2 reader needs 128KB to
 * read a file, so keep this small.  Lookups work with any size >= 1.
 */
#define G_NCACHE	4
#define G_MAXLINK	8		/* symlinks followed per open */

/* Source: sys/gefs/load.c, gefs_rootsnap */
#define G_ROOTSNAP	"main"

/* Source: sys/gefs/dat.h, block types (enum Tdat, Tpivot, Tleaf) */
enum { T_DAT, T_PIVOT, T_LEAF };

/* Source: sys/gefs/dat.h, key types (enum Kdat ... Kino) */
enum { K_DAT, K_ENT, K_UP, K_LABEL, K_SNAP, K_DLIST, K_CONF, K_HREF, K_INO };

/* Source: sys/gefs/dat.h, message ops (enum Onop ... Oincref) */
enum { O_NOP, O_INSERT, O_DELETE, O_CLEARB, O_CLOBBER, O_WSTAT,
	O_RELINK, O_REPREV, O_INCREF };

/* Source: sys/gefs/dat.h, wstat bits (Owsize ... Owmuid), in data order */
#define OW_SIZE		0x01
#define OW_MODE		0x02
#define OW_MTIME	0x04
#define OW_ATIME	0x08
#define OW_UID		0x10
#define OW_GID		0x20
#define OW_MUID		0x40

/* Source: sys/gefs/dat.h, GEFS_FSYMLINK, GEFS_FREFCNT, GEFS_DMDIR, ... */
#define F_SYMLINK	0x1
#define F_REFCNT	0x2
#define DM_DIR		0x80000000U
#define QT_DIR		0x80

/*
 * Byte offsets inside a packed directory entry value.
 * Source: sys/gefs/pack.c, packdval(): flag[8] qid.path[8] qid.vers[4]
 * qid.type[1] mode[4] atime[8] mtime[8] length[8] uid[4] gid[4]
 * muid[4], then devt[4] rdev[4] for device nodes.
 */
#define DV_FLAG		0
#define DV_PATH		8
#define DV_TYPE		20
#define DV_MODE		21
#define DV_ATIME	25
#define DV_MTIME	33
#define DV_LENGTH	41
#define DV_UID		49
#define DV_GID		53
#define DV_MUID		57
#define DV_MIN		61

/* Source: sys/gefs/fns.h, UNPACK16/32/64 and PACK16/32/64 (big-endian) */
#define BE16(p)	((uint16_t)(((const uint8_t *)(p))[0] << 8 | \
		    ((const uint8_t *)(p))[1]))
#define BE32(p)	((uint32_t)BE16(p) << 16 | BE16((const uint8_t *)(p) + 2))
#define BE64(p)	((uint64_t)BE32(p) << 32 | BE32((const uint8_t *)(p) + 4))

static void
pbe16(char *p, uint16_t v)
{
	p[0] = v >> 8;
	p[1] = v;
}

static void
pbe32(char *p, uint32_t v)
{
	pbe16(p, v >> 16);
	pbe16(p + 2, v);
}

static void
pbe64(char *p, uint64_t v)
{
	pbe32(p, v >> 32);
	pbe32(p + 4, v);
}

/* Source: sys/gefs/dat.h, struct Bptr (the gen field is not needed) */
struct gbp {
	uint64_t	addr;
	uint64_t	hash;
};

/* Source: sys/gefs/dat.h, struct Tree (only what a reader needs) */
struct gtree {
	struct gbp	root;
	int		ht;
};

/* Source: sys/gefs/dat.h, struct Xdir (only what a reader needs) */
struct gdir {
	uint64_t	flag;
	uint64_t	qid;
	uint64_t	length;
	uint64_t	mtime;		/* nsec */
	uint32_t	mode;
	uint32_t	uid;
	uint32_t	gid;
	uint8_t		qtype;
};

/* Source: sys/gefs/dat.h, struct Kvp */
struct gkv {
	const char	*k;
	int		nk;
	const char	*v;
	int		nv;
};

struct gefs_file {
	struct gtree	tree;		/* the mounted snapshot */
	uint64_t	rootqid;
	struct gdir	d;
	off_t		seek;		/* byte offset, or readdir index */
	char		*dbuf;		/* one data block */
	uint64_t	dboff;		/* file offset of dbuf, or -1 */
	char		*names;		/* readdir: NUL-separated names */
	size_t		namescap;
	int		nnames;
};

/* ------------------------------------------------------------------ */
/* checksum                                                            */
/* ------------------------------------------------------------------ */
/*
 * Source: sys/gefs/hash.c, gefs_metrohash64_1().  The kernel reads
 * words with native (little-endian on amd64) loads; le64() spells that
 * out so the result doesn't depend on alignment.
 */
#define ROTR(v, k)	(((v) >> (k)) | ((v) << (64 - (k))))

static uint64_t
le64(const uint8_t *p)
{
	return (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 |
	    (uint64_t)p[3] << 24 | (uint64_t)p[4] << 32 |
	    (uint64_t)p[5] << 40 | (uint64_t)p[6] << 48 | (uint64_t)p[7] << 56;
}

static uint64_t
metrohash64(const void *key, uint64_t len, uint32_t seed)
{
	const uint64_t k0 = 0xC83A91E1ULL, k1 = 0x8648DBDBULL;
	const uint64_t k2 = 0x7BDEC03BULL, k3 = 0x2F5870A5ULL;
	const uint8_t *ptr = key, *end = ptr + len;
	uint64_t v0, v1, v2, v3, t;
	uint64_t hash = (((uint64_t)seed + k2) * k0) + len;

	if (len >= 32) {
		v0 = v1 = v2 = v3 = hash;
		do {
			v0 += le64(ptr) * k0; v0 = ROTR(v0, 29) + v2; ptr += 8;
			v1 += le64(ptr) * k1; v1 = ROTR(v1, 29) + v3; ptr += 8;
			v2 += le64(ptr) * k2; v2 = ROTR(v2, 29) + v0; ptr += 8;
			v3 += le64(ptr) * k3; v3 = ROTR(v3, 29) + v1; ptr += 8;
		} while (ptr <= end - 32);
		t = ((v0 + v3) * k0) + v1; v2 ^= ROTR(t, 33) * k1;
		t = ((v1 + v2) * k1) + v0; v3 ^= ROTR(t, 33) * k0;
		t = ((v0 + v2) * k0) + v3; v0 ^= ROTR(t, 33) * k1;
		t = ((v1 + v3) * k1) + v2; v1 ^= ROTR(t, 33) * k0;
		hash += v0 ^ v1;
	}
	if (end - ptr >= 16) {
		v0 = hash + le64(ptr) * k0; ptr += 8; v0 = ROTR(v0, 33) * k1;
		v1 = hash + le64(ptr) * k1; ptr += 8; v1 = ROTR(v1, 33) * k2;
		t = v0 * k0; v0 ^= ROTR(t, 35) + v1;
		t = v1 * k3; v1 ^= ROTR(t, 35) + v0;
		hash += v1;
	}
	if (end - ptr >= 8) {
		hash += le64(ptr) * k3; ptr += 8;
		hash ^= ROTR(hash, 33) * k1;
	}
	if (end - ptr >= 4) {
		hash += ((uint64_t)ptr[0] | (uint64_t)ptr[1] << 8 |
		    (uint64_t)ptr[2] << 16 | (uint64_t)ptr[3] << 24) * k3;
		ptr += 4;
		hash ^= ROTR(hash, 15) * k1;
	}
	if (end - ptr >= 2) {
		hash += ((uint64_t)ptr[0] | (uint64_t)ptr[1] << 8) * k3;
		ptr += 2;
		hash ^= ROTR(hash, 13) * k1;
	}
	if (end - ptr >= 1) {
		hash += (uint64_t)ptr[0] * k3;
		hash ^= ROTR(hash, 25) * k1;
	}
	hash ^= ROTR(hash, 33);
	hash *= k0;
	hash ^= ROTR(hash, 33);
	return hash;
}

/* ------------------------------------------------------------------ */
/* media I/O                                                           */
/* ------------------------------------------------------------------ */
/*
 * Read `bytes` at partition byte offset `off`; both are multiples of
 * 512.  dv_strategy adds the partition offset.  Small chunks because
 * BIOS INT13 transfers can't cross 64 KiB and may be capped.
 * Source: sys/lib/libsa/hammer2.c, h2_pread().
 */
static int
g_pread(struct open_file *f, void *buf, uint64_t off, size_t bytes)
{
	char *p = buf;
	uint64_t sec = off >> 9;
	size_t chunk, rsize;
	int rc;

	while (bytes) {
		chunk = bytes > 8192 ? 8192 : bytes;
		rc = (f->f_dev->dv_strategy)(f->f_devdata, F_READ,
		    (daddr_t)sec, chunk, p, &rsize);
		if (rc)
			return rc;
		if (rsize != chunk)
			return EIO;
		p += chunk;
		bytes -= chunk;
		sec += chunk >> 9;
	}
	return 0;
}

/*
 * Read the block bp points at into buf and check its hash.
 * Source: sys/gefs/blk.c, gefs_getblk() and gefs_readblk(): the hash
 * in the pointer covers the whole block (gefs_blkhash()).
 */
static int
g_readblk(struct open_file *f, struct gbp *bp, char *buf)
{
	int rc;

	if (bp->addr & (G_BLKSZ - 1))
		return EIO;
	if ((rc = g_pread(f, buf, bp->addr, G_BLKSZ)) != 0)
		return rc;
	if (metrohash64(buf, G_BLKSZ, G_HASHSEED) != bp->hash)
		return EIO;
	return 0;
}

/*
 * Tree block cache, least recently used out (local design, not from
 * the kernel).  An entry matches only when both address and hash match,
 * so a block from another disk or an older tree is never returned for
 * the one asked for.  A pointer it returns is valid until a later
 * g_getblk() misses; callers keep block pointers (struct gbp) rather
 * than block contents across calls.
 */
static struct {
	struct gbp	bp;
	uint32_t	age;
	int		valid;
	char		*buf;
} gcache[G_NCACHE];
static uint32_t gage;

static int
g_getblk(struct open_file *f, struct gbp *bp, char **out)
{
	int i, victim, rc;

	victim = 0;
	for (i = 0; i < G_NCACHE; i++) {
		if (gcache[i].valid && gcache[i].bp.addr == bp->addr &&
		    gcache[i].bp.hash == bp->hash) {
			gcache[i].age = ++gage;
			*out = gcache[i].buf;
			return 0;
		}
		if (!gcache[i].valid ||
		    (gcache[victim].valid && gcache[i].age < gcache[victim].age))
			victim = i;
	}
	if (gcache[victim].buf == NULL &&
	    (gcache[victim].buf = alloc(G_BLKSZ)) == NULL)
		return ENOMEM;
	gcache[victim].valid = 0;
	if ((rc = g_readblk(f, bp, gcache[victim].buf)) != 0)
		return rc;
	gcache[victim].bp = *bp;
	gcache[victim].age = ++gage;
	gcache[victim].valid = 1;
	*out = gcache[victim].buf;
	return 0;
}

/* ------------------------------------------------------------------ */
/* tree nodes                                                          */
/* ------------------------------------------------------------------ */
/*
 * Node headers.  Source: sys/gefs/blk.c, gefs_readblk(): after the
 * 2-byte type, a pivot has nval[2] valsz[2] nbuf[2] bufsz[2] and a leaf
 * has nval[2] valsz[2]; the data area follows the header.
 */
static int
g_nval(const char *b)
{
	return BE16(b + 2);
}

static int
g_nbuf(const char *b)
{
	return BE16(b + 6);
}

/*
 * Value i of a pivot or leaf: a 2-byte offset table at the start of
 * the data area, each entry pointing at klen[2] key vlen[2] value.
 * Returns -1 if the entry runs past the block (corruption guard, not
 * in the kernel).
 * Source: sys/gefs/tree.c, getval().
 */
static int
g_getval(const char *b, int i, struct gkv *kv)
{
	const char *data, *p, *e = b + G_BLKSZ;

	data = b + (BE16(b) == T_PIVOT ? G_PIVHDSZ : G_LEAFHDSZ);
	p = data + 2 * i;
	if (p + 2 > e)
		return -1;
	p = data + BE16(p);
	if (p + 2 > e)
		return -1;
	kv->nk = BE16(p);
	kv->k = p + 2;
	if (kv->k + kv->nk + 2 > e)
		return -1;
	kv->nv = BE16(kv->k + kv->nk);
	kv->v = kv->k + kv->nk + 2;
	if (kv->v + kv->nv > e)
		return -1;
	return 0;
}

/*
 * Buffered message i of a pivot: same shape as a value, plus an op
 * byte in front, stored in the second half of the data area (from
 * Pivspc on).
 * Source: sys/gefs/tree.c, getmsg().
 */
static int
g_getmsg(const char *b, int i, int *op, struct gkv *kv)
{
	const char *data = b + G_PIVHDSZ, *p, *e = b + G_BLKSZ;

	p = data + G_PIVSPC + 2 * i;
	if (p + 2 > e)
		return -1;
	p = data + G_PIVSPC + BE16(p);
	if (p + 3 > e)
		return -1;
	*op = (uint8_t)*p;
	kv->nk = BE16(p + 1);
	kv->k = p + 3;
	if (kv->k + kv->nk + 2 > e)
		return -1;
	kv->nv = BE16(kv->k + kv->nk);
	kv->v = kv->k + kv->nk + 2;
	if (kv->v + kv->nv > e)
		return -1;
	return 0;
}

/* Source: sys/gefs/tree.c, gefs_keycmp(): bytewise, shorter first */
static int
g_keycmp(const char *a, int na, const char *b, int nb)
{
	int c;

	c = memcmp(a, b, na < nb ? na : nb);
	if (c != 0)
		return c < 0 ? -1 : 1;
	return na < nb ? -1 : na > nb ? 1 : 0;
}

/*
 * Index of the last value <= key (-1 if none), with *same set when it
 * is equal; -2 on a malformed node.
 * Source: sys/gefs/tree.c, blksearch().
 */
static int
g_blksearch(const char *b, const char *k, int nk, struct gkv *kv, int *same)
{
	int lo = 0, hi = g_nval(b) - 1, ri = -1, mid, r;
	struct gkv c;

	while (lo <= hi) {
		mid = (lo + hi) / 2;
		if (g_getval(b, mid, &c) == -1)
			return -2;
		r = g_keycmp(k, nk, c.k, c.nk);
		if (r < 0)
			hi = mid - 1;
		else if (r > 0)
			lo = mid + 1;
		else {
			ri = mid;
			hi = mid - 1;
		}
	}
	*same = (ri != -1);
	if (ri == -1)
		ri = lo - 1;
	if (ri >= 0 && g_getval(b, ri, kv) == -1)
		return -2;
	return ri;
}

/*
 * Index of the first message with exactly this key, -1 if there is
 * none, -2 on a malformed node.  (The kernel's version also returns
 * the nearest lower index; gefs_btlookup() only uses exact matches.)
 * Source: sys/gefs/tree.c, bufsearch().
 */
static int
g_bufsearch(const char *b, const char *k, int nk)
{
	int lo = 0, hi = g_nbuf(b) - 1, ri = -1, mid, r, op;
	struct gkv c;

	while (lo <= hi) {
		mid = (lo + hi) / 2;
		if (g_getmsg(b, mid, &op, &c) == -1)
			return -2;
		r = g_keycmp(k, nk, c.k, c.nk);
		if (r < 0)
			hi = mid - 1;
		else if (r > 0)
			lo = mid + 1;
		else {
			ri = mid;
			hi = mid - 1;
		}
	}
	return ri;
}

/*
 * Apply an Owstat message to a packed directory entry, in place: the
 * message is op[1] followed by the fields whose bits are set, in bit
 * order.  Setting the mode also sets qid.type to mode>>24.
 * Source: sys/gefs/tree.c, statupdate(); field order from
 * sys/gefs/vnops.c, gefs_setattr() and gefs_write().
 */
static int
g_statupdate(char *val, int nv, const struct gkv *m)
{
	const char *p = m->v, *e = m->v + m->nv;
	int op;

	if (nv < DV_MIN || m->nv < 1)
		return -1;
	op = (uint8_t)*p++;
#define TAKE(n, off) do {					\
		if (p + (n) > e)				\
			return -1;				\
		memcpy(val + (off), p, (n));			\
		p += (n);					\
	} while (0)
	if (op & OW_SIZE)
		TAKE(8, DV_LENGTH);
	if (op & OW_MODE) {
		TAKE(4, DV_MODE);
		val[DV_TYPE] = val[DV_MODE];	/* top byte of the mode */
	}
	if (op & OW_MTIME)
		TAKE(8, DV_MTIME);
	if (op & OW_ATIME)
		TAKE(8, DV_ATIME);
	if (op & OW_UID)
		TAKE(4, DV_UID);
	if (op & OW_GID)
		TAKE(4, DV_GID);
	if (op & OW_MUID)
		TAKE(4, DV_MUID);
#undef TAKE
	return p == e ? 0 : -1;
}

/*
 * Look key up in tree t; on success copy the value to val (G_KVMAX
 * bytes) and set *nv.
 *
 * Source: sys/gefs/tree.c, gefs_btlookup(), step for step:
 *   1. Walk down from the root: in each pivot take the last child whose
 *      key is <= the key; stop if there is none.  Pivot values are
 *      block pointers (addr[8] hash[8] gen[8], plus fill[2]).
 *   2. If the walk reached a leaf, take the value if the key is there.
 *   3. From the lowest pivot up to the root, apply every buffered
 *      message for exactly this key, in buffer order (apply()):
 *      Oinsert sets the value, Odelete/Oclearb/Oclobber remove it,
 *      Owstat patches it, and Orelink/Oreprev/Oincref (snapshot link
 *      and reference counts) don't change anything a reader uses.
 * Block contents are re-fetched by pointer in step 3 because the cache
 * may have evicted them during step 1.
 */
static int
g_lookup(struct open_file *f, struct gtree *t, const char *k, int nk,
    char *val, int *nv)
{
	struct gbp path[G_MAXHT];
	int have[G_MAXHT];
	struct gkv kv;
	int i, j, h, ok, same, op, rc;
	char *b;

	h = t->ht;
	if (h < 1 || h > G_MAXHT)
		return EIO;
	for (i = 0; i < h; i++)
		have[i] = 0;
	path[0] = t->root;
	have[0] = 1;
	for (i = 1; i < h; i++) {
		if ((rc = g_getblk(f, &path[i - 1], &b)) != 0)
			return rc;
		if (BE16(b) != T_PIVOT)
			return EIO;
		j = g_blksearch(b, k, nk, &kv, &same);
		if (j == -2 || (j >= 0 && kv.nv < 16))
			return EIO;
		if (j < 0)
			break;
		path[i].addr = BE64(kv.v);
		path[i].hash = BE64(kv.v + 8);
		have[i] = 1;
	}

	ok = 0;
	if (have[h - 1]) {
		if ((rc = g_getblk(f, &path[h - 1], &b)) != 0)
			return rc;
		if (BE16(b) != T_LEAF)
			return EIO;
		j = g_blksearch(b, k, nk, &kv, &same);
		if (j == -2)
			return EIO;
		if (j >= 0 && same) {
			if (kv.nv > G_KVMAX)
				return EIO;
			memcpy(val, kv.v, kv.nv);
			*nv = kv.nv;
			ok = 1;
		}
	}

	for (i = h - 2; i >= 0; i--) {
		if (!have[i])
			continue;
		if ((rc = g_getblk(f, &path[i], &b)) != 0)
			return rc;
		if ((j = g_bufsearch(b, k, nk)) == -2)
			return EIO;
		if (j < 0)
			continue;
		for (; j < g_nbuf(b); j++) {
			if (g_getmsg(b, j, &op, &kv) == -1)
				return EIO;
			if (g_keycmp(k, nk, kv.k, kv.nk) != 0)
				break;
			switch (op) {
			case O_INSERT:
				if (kv.nv > G_KVMAX)
					return EIO;
				memcpy(val, kv.v, kv.nv);
				*nv = kv.nv;
				ok = 1;
				break;
			case O_DELETE:
			case O_CLEARB:
			case O_CLOBBER:
				ok = 0;
				break;
			case O_WSTAT:
				if (ok && g_statupdate(val, *nv, &kv) == -1)
					return EIO;
				break;
			case O_RELINK:
			case O_REPREV:
			case O_INCREF:
				break;
			default:
				return EIO;
			}
		}
	}
	return ok ? 0 : ENOENT;
}

/* ------------------------------------------------------------------ */
/* directory entries                                                   */
/* ------------------------------------------------------------------ */
/* Source: sys/gefs/pack.c, unpackdval() */
static int
g_unpackdir(const char *v, int nv, struct gdir *d)
{
	if (nv < DV_MIN)
		return EIO;
	d->flag = BE64(v + DV_FLAG);
	d->qid = BE64(v + DV_PATH);
	d->qtype = (uint8_t)v[DV_TYPE];
	d->mode = BE32(v + DV_MODE);
	d->mtime = BE64(v + DV_MTIME);
	d->length = BE64(v + DV_LENGTH);
	d->uid = BE32(v + DV_UID);
	d->gid = BE32(v + DV_GID);
	return 0;
}

/* Source: sys/gefs/vnops.c, gefs_lookup() and gefs_create1() */
static int
g_isdir(const struct gdir *d)
{
	return (d->qtype & QT_DIR) || (d->mode & DM_DIR);
}

/*
 * Kent key: type[1] parent-qid[8] then the name as packstr() writes
 * it: length[2] bytes NUL.
 * Source: sys/gefs/pack.c, packdkey() and packstr().
 */
static int
g_entkey(char *k, uint64_t up, const char *name, int n)
{
	k[0] = K_ENT;
	pbe64(k + 1, up);
	pbe16(k + 9, n);
	memcpy(k + 11, name, n);
	k[11 + n] = '\0';
	return 12 + n;
}

/*
 * Look up name in directory dirqid.  A hard-linked file (GEFS_FREFCNT)
 * keeps its real metadata under Kino qid, not in the name entry.
 * Source: sys/gefs/vnops.c, gefs_lookup() and gefs_loadino();
 * sys/gefs/pack.c, packino().
 */
static int
g_direntry(struct open_file *f, struct gtree *t, uint64_t dirqid,
    const char *name, int n, struct gdir *d, char *val)
{
	char k[12 + G_MAXNAME];
	int nv, rc;

	if (n > G_MAXNAME)
		return ENOENT;
	if ((rc = g_lookup(f, t, k, g_entkey(k, dirqid, name, n), val,
	    &nv)) != 0)
		return rc;
	if ((rc = g_unpackdir(val, nv, d)) != 0)
		return rc;
	if (d->flag & F_REFCNT) {
		k[0] = K_INO;
		pbe64(k + 1, d->qid);
		if ((rc = g_lookup(f, t, k, 9, val, &nv)) != 0)
			return rc == ENOENT ? EIO : rc;
		if ((rc = g_unpackdir(val, nv, d)) != 0)
			return rc;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* mount                                                               */
/* ------------------------------------------------------------------ */
/*
 * Parse a superblock: version[8] blksz[4] bufspc[4] narena[4] ht[4]
 * snap root addr[8] hash[8], snap deadlist hd/tl (4 x 8), flag[8]
 * nextqid[8] nextgen[8] qgen[8], narena x (addr[8] hash[8]), then a
 * MetroHash64 of everything before it.
 * Source: sys/gefs/pack.c, gefs_unpacksb().
 */
static int
g_sbparse(const char *sb, struct gtree *snap)
{
	const char *p, *e = sb + G_BLKSZ;
	uint32_t narena;

	if (memcmp(sb, G_VERSION, 8) != 0)
		return EINVAL;
	p = sb + 8;
	if (BE32(p) != G_BLKSZ)
		return EINVAL;
	p += 4 + 4;				/* blksz, bufspc */
	narena = BE32(p);	p += 4;
	snap->ht = BE32(p);	p += 4;
	snap->root.addr = BE64(p);	p += 8;
	snap->root.hash = BE64(p);	p += 8;
	p += 4 * 8;				/* snap deadlist hd, tl */
	p += 4 * 8;				/* flag, nextqid, nextgen, qgen */
	if (narena == 0 || narena >= 256)	/* kernel asserts < 256 */
		return EINVAL;
	p += narena * 16;
	if (p + 8 > e)
		return EINVAL;
	if (metrohash64(sb, p - sb, G_HASHSEED) != BE64(p))
		return EINVAL;
	return 0;
}

/*
 * Find the superblock and open the root snapshot's tree.  EINVAL means
 * "not gefs", so that open() goes on to the next file system
 * (sys/lib/libsa/open.c stops at ENOENT or ENOTDIR).
 *
 * Sources: sys/gefs/load.c, gefs_mountfs(): superblock at block 1 on
 * OpenBSD, block 0 on 9front (the copy at the end of the partition
 * isn't read here: libsa doesn't hand us the partition size).
 * sys/gefs/snap.c, gefs_opensnap(): Klabel name (raw, no terminator,
 * packlbl()) -> value [1 byte][snapshot id 8][flags 4];
 * gefs_opentree(): Ksnap id (packsnap()) -> a packed Tree:
 * nref[4] nlbl[4] ht[4] flag[4] gen[8] pred[8] succ[8] base[8]
 * root addr[8] hash[8] gen[8] (unpacktree()).
 * sys/gefs/load.c, gefs_root(): root directory = Kent (-1, "").
 */
static int
g_mount(struct open_file *f, struct gefs_file *fp, char *val)
{
	static const uint64_t sboff[] = { G_BLKSZ, 0 };
	struct gtree snap;
	struct gdir d;
	char k[32], *sb;
	int i, nv, n, rc;

	if ((sb = alloc(G_BLKSZ)) == NULL)
		return ENOMEM;
	rc = EINVAL;
	for (i = 0; i < 2 && rc != 0; i++) {
		if (g_pread(f, sb, sboff[i], G_BLKSZ) != 0)
			continue;
		rc = g_sbparse(sb, &snap);
	}
	free(sb, G_BLKSZ);
	if (rc != 0)
		return EINVAL;

	n = strlen(G_ROOTSNAP);
	k[0] = K_LABEL;
	memcpy(k + 1, G_ROOTSNAP, n);
	if ((rc = g_lookup(f, &snap, k, 1 + n, val, &nv)) != 0)
		return rc == ENOENT ? EIO : rc;
	if (nv != 1 + 8 + 4)
		return EIO;
	k[0] = K_SNAP;
	memcpy(k + 1, val + 1, 8);
	if ((rc = g_lookup(f, &snap, k, 9, val, &nv)) != 0)
		return rc == ENOENT ? EIO : rc;
	if (nv < G_TREESZ)
		return EIO;
	fp->tree.ht = BE32(val + 8);
	fp->tree.root.addr = BE64(val + 48);
	fp->tree.root.hash = BE64(val + 56);

	if ((rc = g_direntry(f, &fp->tree, (uint64_t)-1, "", 0, &d, val)) != 0)
		return rc == ENOENT ? EIO : rc;
	fp->rootqid = d.qid;
	fp->d = d;
	return 0;
}

/* ------------------------------------------------------------------ */
/* file data                                                           */
/* ------------------------------------------------------------------ */
/*
 * Make dbuf hold the data block at file offset fb (block aligned):
 * Kdat qid[8] offset[8] -> block pointer; no key means a hole.
 * Source: sys/gefs/vnops.c, gefs_readb() and gefs_read1() (zeroblock
 * for holes).
 */
static int
g_loaddata(struct open_file *f, struct gefs_file *fp, uint64_t fb)
{
	struct gbp bp;
	char k[17], v[G_KVMAX];
	int nv, rc;

	if (fp->dboff == fb)
		return 0;
	fp->dboff = (uint64_t)-1;
	k[0] = K_DAT;
	pbe64(k + 1, fp->d.qid);
	pbe64(k + 9, fb);
	rc = g_lookup(f, &fp->tree, k, sizeof(k), v, &nv);
	if (rc == ENOENT) {
		memset(fp->dbuf, 0, G_BLKSZ);
	} else if (rc != 0) {
		return rc;
	} else {
		if (nv < 16)
			return EIO;
		bp.addr = BE64(v);
		bp.hash = BE64(v + 8);
		if ((rc = g_readblk(f, &bp, fp->dbuf)) != 0)
			return rc;
	}
	fp->dboff = fb;
	return 0;
}

/*
 * Read up to n bytes of fp at offset off into buf, stopping at the end
 * of the file.  Source: sys/gefs/vnops.c, gefs_read1().
 */
static int
g_readat(struct open_file *f, struct gefs_file *fp, uint64_t off,
    char *buf, size_t n, size_t *got)
{
	uint64_t fb, fo;
	size_t c;
	int rc;

	*got = 0;
	while (n > 0 && off < fp->d.length) {
		fb = off & ~(uint64_t)(G_BLKSZ - 1);
		fo = off & (G_BLKSZ - 1);
		if ((rc = g_loaddata(f, fp, fb)) != 0)
			return rc;
		c = G_BLKSZ - fo;
		if (c > n)
			c = n;
		if (c > fp->d.length - off)
			c = fp->d.length - off;
		memcpy(buf, fp->dbuf + fo, c);
		buf += c;
		off += c;
		n -= c;
		*got += c;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* libsa entry points                                                  */
/* Interface: sys/lib/libsa/stand.h (struct fs_ops); shape modelled on */
/* sys/lib/libsa/hammer2.c and ufs2.c.                                  */
/* ------------------------------------------------------------------ */
static void
g_freefile(struct gefs_file *fp)
{
	if (fp->dbuf)
		free(fp->dbuf, G_BLKSZ);
	if (fp->names)
		free(fp->names, fp->namescap);
	free(fp, sizeof(*fp));
}

/*
 * Replace fp->d (a directory) with its parent's entry.  Every directory
 * but the root has a Kup qid key whose value is the directory's own
 * Kent key, parent qid at offset 1 (written by gefs_create1(), read by
 * gefs_findparent() in sys/gefs/vnops.c; key from packsuper(), value
 * decoded by unpackdkey() in sys/gefs/pack.c).  So: Kup(dir) gives the
 * parent's qid; Kup(parent) gives the parent's own Kent key, which is
 * then looked up like any other entry.  ".." of the root is the root.
 */
static int
g_parent(struct open_file *f, struct gefs_file *fp, char *val)
{
	char k[9], pk[G_KVMAX];
	uint64_t pq;
	int nv, rc;

	if (fp->d.qid == fp->rootqid)
		return 0;
	k[0] = K_UP;
	pbe64(k + 1, fp->d.qid);
	if ((rc = g_lookup(f, &fp->tree, k, 9, val, &nv)) != 0)
		return rc;
	if (nv < 12 || val[0] != K_ENT)
		return EIO;
	pq = BE64(val + 1);
	if (pq == fp->rootqid)
		return g_direntry(f, &fp->tree, (uint64_t)-1, "", 0, &fp->d,
		    val);
	pbe64(k + 1, pq);
	if ((rc = g_lookup(f, &fp->tree, k, 9, pk, &nv)) != 0)
		return rc;
	if (nv < 12 || pk[0] != K_ENT)
		return EIO;
	if ((rc = g_lookup(f, &fp->tree, pk, nv, val, &nv)) != 0)
		return rc;
	return g_unpackdir(val, nv, &fp->d);
}

/*
 * Walk path from the root directory.  "." stays, ".." is g_parent().
 * A symlink's target is its file data (sys/gefs/vnops.c,
 * gefs_writestr()); it is spliced in front of the rest of the path,
 * restarting at the root for an absolute target, as ufs2.c does.
 */
int
gefs_open(char *path, struct open_file *f)
{
	struct gefs_file *fp;
	struct gdir parent;
	char *val, *buf, *rest, *p;
	size_t got, rlen;
	int n, nlinks, rc;

	if ((fp = alloc(sizeof(*fp))) == NULL)
		return ENOMEM;
	memset(fp, 0, sizeof(*fp));
	fp->dboff = (uint64_t)-1;
	val = alloc(G_KVMAX);
	buf = alloc(2 * MAXPATHLEN);
	fp->dbuf = alloc(G_BLKSZ);
	if (val == NULL || buf == NULL || fp->dbuf == NULL) {
		rc = ENOMEM;
		goto out;
	}
	if ((rc = g_mount(f, fp, val)) != 0)
		goto out;

	if (strlen(path) >= MAXPATHLEN) {
		rc = ENOENT;
		goto out;
	}
	strncpy(buf, path, MAXPATHLEN);
	rest = buf;
	nlinks = 0;
	while (*rest) {
		while (*rest == '/')
			rest++;
		if (*rest == '\0')
			break;
		for (n = 0; rest[n] && rest[n] != '/'; n++)
			;
		if (!g_isdir(&fp->d)) {
			rc = ENOTDIR;
			goto out;
		}
		parent = fp->d;
		if (n == 1 && rest[0] == '.') {
			/* stay */
		} else if (n == 2 && rest[0] == '.' && rest[1] == '.') {
			if ((rc = g_parent(f, fp, val)) != 0)
				goto out;
		} else if ((rc = g_direntry(f, &fp->tree, fp->d.qid, rest, n,
		    &fp->d, val)) != 0)
			goto out;
		rest += n;

		if (fp->d.flag & F_SYMLINK) {
			rlen = strlen(rest);
			if (++nlinks > G_MAXLINK) {
				rc = ELOOP;
				goto out;
			}
			if (fp->d.length == 0 ||
			    fp->d.length + rlen >= MAXPATHLEN) {
				rc = ENAMETOOLONG;
				goto out;
			}
			p = buf + MAXPATHLEN;
			fp->dboff = (uint64_t)-1;
			if ((rc = g_readat(f, fp, 0, p, fp->d.length,
			    &got)) != 0)
				goto out;
			if (got != fp->d.length) {
				rc = EIO;
				goto out;
			}
			memcpy(p + got, rest, rlen + 1);
			memcpy(buf, p, got + rlen + 1);
			rest = buf;
			fp->dboff = (uint64_t)-1;
			if (*rest == '/') {
				rc = g_direntry(f, &fp->tree, (uint64_t)-1,
				    "", 0, &fp->d, val);
				if (rc != 0)
					goto out;
			} else
				fp->d = parent;
		}
	}
	fp->seek = 0;
	fp->dboff = (uint64_t)-1;
	f->f_fsdata = fp;
	fp = NULL;
	rc = 0;
out:
	if (val)
		free(val, G_KVMAX);
	if (buf)
		free(buf, 2 * MAXPATHLEN);
	if (fp)
		g_freefile(fp);
	return rc;
}

int
gefs_close(struct open_file *f)
{
	if (f->f_fsdata)
		g_freefile(f->f_fsdata);
	f->f_fsdata = NULL;
	return 0;
}

int
gefs_read(struct open_file *f, void *buf, size_t size, size_t *resid)
{
	struct gefs_file *fp = f->f_fsdata;
	size_t got;
	int rc;

	if (fp->seek < 0)
		return EINVAL;
	rc = g_readat(f, fp, fp->seek, buf, size, &got);
	fp->seek += got;
	if (resid)
		*resid = size - got;
	return rc;
}

int
gefs_write(struct open_file *f, void *buf, size_t size, size_t *resid)
{
	return EROFS;
}

off_t
gefs_seek(struct open_file *f, off_t offset, int where)
{
	struct gefs_file *fp = f->f_fsdata;

	switch (where) {
	case SEEK_SET:
		fp->seek = offset;
		break;
	case SEEK_CUR:
		fp->seek += offset;
		break;
	case SEEK_END:
		fp->seek = fp->d.length - offset;
		break;
	default:
		return -1;
	}
	return fp->seek;
}

/* Source: sys/gefs/pack.c, dir2statbuf() */
int
gefs_stat(struct open_file *f, struct stat *sb)
{
	struct gefs_file *fp = f->f_fsdata;

	memset(sb, 0, sizeof(*sb));
	if (fp->d.flag & F_SYMLINK)
		sb->st_mode = S_IFLNK;
	else if (g_isdir(&fp->d))
		sb->st_mode = S_IFDIR;
	else
		sb->st_mode = S_IFREG;
	sb->st_mode |= fp->d.mode & 07777;
	sb->st_uid = fp->d.uid;
	sb->st_gid = fp->d.gid;
	sb->st_size = fp->d.length;
	return 0;
}

/*
 * readdir (local design).  The kernel scans a directory with a merging
 * iterator over leaves and pivot buffers (sys/gefs/tree.c,
 * gefs_btenter()/gefs_btnext()); a simpler approach is enough here:
 * collect every candidate name under the directory's Kent prefix from
 * leaves and from Oinsert messages, sort and de-duplicate them, then
 * keep only names that a full g_lookup() still finds.  That last step
 * applies deletions and anything else pending, so the result is what
 * gefs_btlookup() would see.
 */
static int
g_addname(struct gefs_file *fp, size_t *used, const char *name, int n)
{
	size_t ncap;
	char *nb;

	if (*used + n + 1 > fp->namescap) {
		ncap = fp->namescap ? fp->namescap * 2 : 4096;
		while (ncap < *used + n + 1)
			ncap *= 2;
		if ((nb = alloc(ncap)) == NULL)
			return ENOMEM;
		if (fp->names) {
			memcpy(nb, fp->names, *used);
			free(fp->names, fp->namescap);
		}
		fp->names = nb;
		fp->namescap = ncap;
	}
	memcpy(fp->names + *used, name, n);
	fp->names[*used + n] = '\0';
	*used += n + 1;
	fp->nnames++;
	return 0;
}

/* if key kv starts with the 9-byte prefix pfx, add the name it holds */
static int
g_maybename(struct gefs_file *fp, size_t *used, const struct gkv *kv,
    const char *pfx)
{
	int n;

	if (kv->nk < 12 || memcmp(kv->k, pfx, 9) != 0)
		return 0;
	n = BE16(kv->k + 9);
	if (n == 0 || 12 + n > kv->nk)
		return 0;
	return g_addname(fp, used, kv->k + 11, n);
}

/*
 * Collect candidate names under pfx from the subtree at bp.  In a
 * pivot, child i holds keys from its own key up to the next child's
 * key, so the children to visit start at the last one whose key is <=
 * pfx and end before the first whose key is past pfx.
 */
static int
g_collect(struct open_file *f, struct gefs_file *fp, struct gbp *bp,
    int depth, const char *pfx, size_t *used)
{
	struct gbp *kids;
	struct gkv kv;
	size_t kidsz;
	int i, j, op, nkids, same, rc;
	char *b;

	if (depth >= fp->tree.ht)
		return EIO;
	if ((rc = g_getblk(f, bp, &b)) != 0)
		return rc;
	if (BE16(b) == T_LEAF) {
		j = g_blksearch(b, pfx, 9, &kv, &same);
		if (j == -2)
			return EIO;
		for (i = j < 0 ? 0 : j; i < g_nval(b); i++) {
			if (g_getval(b, i, &kv) == -1)
				return EIO;
			if (g_keycmp(kv.k, kv.nk < 9 ? kv.nk : 9, pfx, 9) > 0)
				break;
			if ((rc = g_maybename(fp, used, &kv, pfx)) != 0)
				return rc;
		}
		return 0;
	}
	if (BE16(b) != T_PIVOT)
		return EIO;
	for (i = 0; i < g_nbuf(b); i++) {
		if (g_getmsg(b, i, &op, &kv) == -1)
			return EIO;
		if (op == O_INSERT &&
		    (rc = g_maybename(fp, used, &kv, pfx)) != 0)
			return rc;
	}
	j = g_blksearch(b, pfx, 9, &kv, &same);
	if (j == -2)
		return EIO;
	if (j < 0)
		j = 0;
	kidsz = g_nval(b) * sizeof(*kids);
	if (kidsz == 0)
		return 0;
	if ((kids = alloc(kidsz)) == NULL)
		return ENOMEM;
	nkids = 0;
	rc = 0;
	for (i = j; i < g_nval(b); i++) {
		if (g_getval(b, i, &kv) == -1 || kv.nv < 16) {
			rc = EIO;
			break;
		}
		if (i > j && g_keycmp(kv.k, kv.nk < 9 ? kv.nk : 9, pfx, 9) > 0)
			break;
		kids[nkids].addr = BE64(kv.v);
		kids[nkids].hash = BE64(kv.v + 8);
		nkids++;
	}
	/* b may be evicted while recursing; only kids[] is used now */
	for (i = 0; i < nkids && rc == 0; i++)
		rc = g_collect(f, fp, &kids[i], depth + 1, pfx, used);
	free(kids, kidsz);
	return rc;
}

static int
g_strcmp(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return (uint8_t)*a - (uint8_t)*b;
}

static int
g_builddir(struct open_file *f, struct gefs_file *fp)
{
	char pfx[9], *val = NULL, *out = NULL, **v;
	size_t used = 0, oused = 0, vsz;
	struct gdir d;
	int i, j, n, total, rc;

	pfx[0] = K_ENT;
	pbe64(pfx + 1, fp->d.qid);
	fp->nnames = 0;
	if ((rc = g_collect(f, fp, &fp->tree.root, 0, pfx, &used)) != 0)
		return rc;
	total = fp->nnames;
	if (total == 0)
		return 0;

	/* sort (insertion sort: directories read at boot are small) */
	vsz = total * sizeof(*v);
	if ((v = alloc(vsz)) == NULL)
		return ENOMEM;
	for (i = 0, n = 0; i < total; i++) {
		v[i] = fp->names + n;
		n += strlen(v[i]) + 1;
	}
	for (i = 1; i < total; i++)
		for (j = i; j > 0 && g_strcmp(v[j - 1], v[j]) > 0; j--) {
			char *t = v[j];
			v[j] = v[j - 1];
			v[j - 1] = t;
		}

	/* keep each distinct name that a real lookup still finds */
	rc = ENOMEM;
	val = alloc(G_KVMAX);
	out = alloc(used);
	if (val == NULL || out == NULL)
		goto done;
	rc = 0;
	n = 0;
	for (i = 0; i < total; i++) {
		if (i > 0 && g_strcmp(v[i - 1], v[i]) == 0)
			continue;
		j = strlen(v[i]);
		rc = g_direntry(f, &fp->tree, fp->d.qid, v[i], j, &d, val);
		if (rc == ENOENT) {
			rc = 0;
			continue;
		}
		if (rc != 0)
			goto done;
		memcpy(out + oused, v[i], j + 1);
		oused += j + 1;
		n++;
	}
	memcpy(fp->names, out, oused);
	fp->nnames = n;
done:
	if (val)
		free(val, G_KVMAX);
	if (out)
		free(out, used);
	free(v, vsz);
	return rc;
}

/*
 * One name per call; at the end, *name = '\0' and -1.  The readdir
 * index is the seek offset, so opendir()'s lseek(fd, 0) rewinds.
 * Source of the contract: sys/lib/libsa/ufs2.c, ufs2_readdir();
 * sys/lib/libsa/readdir.c; stand/boot/cmd.c, Xls().
 */
int
gefs_readdir(struct open_file *f, char *name)
{
	struct gefs_file *fp = f->f_fsdata;
	const char *p;
	int i, rc;

	if (!g_isdir(&fp->d))
		return ENOTDIR;
	if (fp->names == NULL && (rc = g_builddir(f, fp)) != 0)
		return rc;
	if (fp->seek < 0 || fp->seek >= fp->nnames) {
		*name = '\0';
		return -1;
	}
	p = fp->names;
	for (i = 0; i < fp->seek; i++)
		p += strlen(p) + 1;
	strncpy(name, p, MAXNAMLEN + 1);
	fp->seek++;
	return 0;
}

int
gefs_fchmod(struct open_file *f, mode_t mode)
{
	return EROFS;
}
