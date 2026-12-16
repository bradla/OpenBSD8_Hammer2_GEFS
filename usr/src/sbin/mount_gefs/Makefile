#	$OpenBSD: Makefile,v 1.4 2001/01/10 20:02:29 deraadt Exp $

PROG=	mount_gefs
SRCS=	mount_gefs.c getmntopts.c
MAN=	mount_gefs.8

MOUNT=	${.CURDIR}/../mount
CFLAGS+= -I${MOUNT}
.PATH:	${MOUNT}

.include <bsd.prog.mk>
