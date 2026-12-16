# $OpenBSD$

TESTS=		chflags chmod chown link mkdir mkfifo open rename rmdir \
		symlink truncate unlink
CLEANFILES=	diskimage

.PHONY: disk mount umount unconfig clean

disk: unconfig
	dd if=/dev/zero of=diskimage bs=1m count=0 seek=256
	vnconfig vnd0 diskimage
	newfs_gefs vnd0c

REGRESS_SETUP_ONCE+=	mount
mount: disk
	mkdir -p /mnt/regress-gefs
	mount_gefs /dev/vnd0c /mnt/regress-gefs

REGRESS_CLEANUP+=	umount
umount:
	umount /mnt/regress-gefs

REGRESS_CLEANUP+=	unconfig
unconfig:
	-umount -f /dev/vnd0c 2>/dev/null || true
	-rmdir /mnt/regress-gefs 2>/dev/null || true
	-vnconfig -u vnd0 2>/dev/null || true
	rm -f stamp-mount

REGRESS_SETUP+=		${.OBJDIR}/../fstest
${.OBJDIR}/../fstest:
	${.MAKE} -C ${.CURDIR}/.. fstest

.for t in ${TESTS}
REGRESS_TARGETS+=	run-$t
run-$t:
	cd /mnt/regress-gefs && env FSTEST=${.OBJDIR}/../fstest \
	    CHFLAGS=no \
	    /bin/sh ${.CURDIR}/../run ${.CURDIR}/../tests/$t/*.t
.endfor

.include <bsd.regress.mk>
