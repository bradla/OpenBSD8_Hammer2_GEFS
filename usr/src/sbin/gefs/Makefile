#	$OpenBSD: Makefile,v 1.4 2001/01/10 20:02:29 deraadt Exp $

PROG=	gefs
SRCS=	gefs.c
MAN=	gefs.8

MOUNT=	${.CURDIR}/../mount
CFLAGS+= -I${MOUNT}
.PATH:	${MOUNT}

.include <bsd.prog.mk>
