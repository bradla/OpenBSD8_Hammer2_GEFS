# $OpenBSD$
#
# Benchmarks; not part of "make regress", because they take minutes and the
# result needs somebody to look at it.
#
#	make bench DEV=sd2a			gefs, ffs and hammer2; ERASES sd2a
#	make bench DEV=sd2a ARGS="-f gefs -b old.out"	compare with old.out
#	make calls DIR=/gefs			time of single calls; erases
#						nothing. On a GEFSPERF.MP kernel
#						also where gefs spends it.

PROGS=		fsbench gefsperf
NOMAN=		yes
CFLAGS+=	-Wall -Wextra
WARNINGS=	Yes
# for sys/gefs.h as new as the kernel
CPPFLAGS+=	-I${.CURDIR}/../../../../sys

DEV?=
DIR?=		/gefs
ARGS?=
REGRESS_TARGETS=

bench: fsbench
	env FSBENCH=${.OBJDIR}/fsbench ksh ${.CURDIR}/fsbench.sh \
	    ${DEV:S/^/-d /} ${ARGS}

calls: gefsperf
	${.OBJDIR}/gefsperf ${ARGS} ${DIR}

CLEANFILES+=	benchimage fsbench.out

.include <bsd.regress.mk>
