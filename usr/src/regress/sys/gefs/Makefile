# $OpenBSD$
#
# Every target makes a new file system, on a vnd unless DEV is set.
#
#	make				all tests on gefs
#	make run-rename			one of them
#	make FS=ffs			the same on ffs, to check the tests
#	make DEV=sd2a			use this partition; IT IS ERASED
#	make REGRESS_FAIL_EARLY=no	go on after a failure
#	make SEED=7 COUNT=50000 run-tree

PROGS=		gefstest gefscheck
NOMAN=		yes
CFLAGS+=	-Wall -Wextra
WARNINGS=	Yes

FS?=		gefs
DEV?=
SEED?=		1
COUNT?=

TESTS=		rmdir rename renameloop looprace link namecache names readdir \
		readdir2 truncate \
		staletail sparse blockmap readahead small randwrite \
		unlinked openrace orphan append mmap exec \
		attr chflags fsx fsxtail tree parallel fsync remount crash \
		header damaged extract space enospc \
		readonly rootdir snapshot

.for t in ${TESTS}
REGRESS_TARGETS+=	run-$t
run-$t: ${PROGS}
	env FS=${FS} DEV=${DEV} SEED=${SEED} COUNT=${COUNT} \
	    GEFSTEST=${.OBJDIR}/gefstest \
	    GEFSCHECK=${.OBJDIR}/gefscheck ksh ${.CURDIR}/gefstest.sh $t
.endfor

REGRESS_ROOT_TARGETS=	${REGRESS_TARGETS}

# Known bugs in gefs.  Take a test off this list when it reports
# UNEXPECTED_PASS.
#
# readdir2	two readers of one directory: the first gets EINVAL
# attr		the mtime of a directory does not change
# chflags	reports success, but sets nothing
# names		names of 255 bytes are refused, and there is no pathconf
.if ${FS} == "gefs"
REGRESS_EXPECTED_FAILURES= run-readdir2 run-attr run-names \
		run-chflags
.endif

# ffs does lose directories in this one
.if ${FS} == "ffs"
REGRESS_SKIP_TARGETS=	run-looprace
.endif

.if ${FS} == "gefs" && !exists(/sbin/newfs_gefs)
REGRESS_SKIP_TARGETS=	${REGRESS_TARGETS}
.endif

CLEANFILES+=	diskimage diskimage.copy newfs.log

.include <bsd.regress.mk>
