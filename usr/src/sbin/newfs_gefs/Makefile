#	$OpenBSD: Makefile,v 1.3 2000/02/06 22:52:13 imp Exp $
# $FreeBSD: src/sbin/newfs_msdos/Makefile,v 1.2 1999/08/28 00:13:52 peter Exp $

PROG=	newfs_gefs
SRCS=	newfs_gefs.c pack.c newfs.h
MAN=	newfs_gefs.8

.PATH:	${.CURDIR}/../../sys/gefs
DPADD=	${LIBUTIL}
LDADD=	-lutil

.include <bsd.prog.mk>
