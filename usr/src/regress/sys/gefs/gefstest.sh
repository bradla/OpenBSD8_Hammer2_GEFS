#!/bin/ksh
#	$OpenBSD$
#
# Run one gefs test on a file system made for it.
#
# usage: gefstest.sh test
#
# FS=gefs|ffs|hammer2	what to test (default gefs)
# DEV=sd2a		scratch partition, ERASED by every test; the default
#			is a file in the current directory, attached to a vnd
# SEED, COUNT		passed to gefstest for the random tests
# GEFSTEST, GEFSCHECK	the programs

FS=${FS:-gefs}
GEFSTEST=${GEFSTEST:-$PWD/gefstest}
GEFSCHECK=${GEFSCHECK:-$PWD/gefscheck}
SEED=${SEED:-1}
MNT=/mnt/regress-$FS
IMG=$PWD/diskimage
opts="-s $SEED ${COUNT:+-n $COUNT}"
vnds=

fail() { echo "FAIL: $*"; exit 1; }

attach() {		# image: sets $dev
	typeset v
	v=$(vnconfig "$1") || fail "vnconfig $1"
	vnds="$vnds $v"
	dev=${v}c
}

mkdisk() {		# megabytes: sets $dev
	if [ -n "$DEV" ]; then
		dev=$DEV
		return
	fi
	rm -f $IMG
	dd if=/dev/zero of=$IMG bs=1m count=0 seek=$1 2>/dev/null ||
	    fail "cannot make $IMG"
	attach $IMG
}

makefs() {
	case $FS in
	gefs)	newfs_gefs $dev ;;
	ffs)	newfs $dev ;;
	hammer2) newfs_hammer2 -L DATA /dev/r$dev ;;
	esac >newfs.log 2>&1 || { cat newfs.log; fail "newfs $dev"; }
}

domount() {		# [gefs snapshot name]
	case $FS in
	gefs)	mount_gefs /dev/$dev $MNT ${1:-main} ;;
	ffs)	mount -t ffs /dev/$dev $MNT ;;
	hammer2) mount_hammer2 /dev/$dev@DATA $MNT ;;
	esac || fail "mount $dev"
}

doumount() { umount $MNT || fail "umount $MNT"; }

cleanup() {
	cd /
	umount $MNT.snap 2>/dev/null && rmdir $MNT.snap
	umount $MNT.snap2 2>/dev/null && rmdir $MNT.snap2
	umount $MNT 2>/dev/null || umount -f $MNT 2>/dev/null
	for v in $vnds; do vnconfig -u $v; done
	rm -f $IMG $IMG.copy check.out
	rmdir $MNT 2>/dev/null
}

setup() {		# megabytes
	mount | grep -q " on $MNT " && fail "$MNT is in use"
	mkdir -p $MNT || exit 1
	trap cleanup EXIT
	trap 'exit 1' HUP INT TERM
	mkdisk $1
	makefs
	domount
}

# unmount, and compare the blocks in use with the blocks that are needed
check() {
	doumount
	[ $FS = gefs ] || return 0
	$GEFSCHECK -o -v -v /dev/r$dev >check.out ||
	    { cat check.out; fail "gefscheck"; }
	tail -2 check.out
}

t() { $GEFSTEST $opts "$@" $MNT; }

usedk() { df -k $MNT | awk 'NR == 2 { print $3 }'; }

case $1 in
remount)
	# what was written is there after an unmount, several times over
	setup 512
	t tree || exit 1
	for i in 1 2 3; do
		doumount; domount
		t treecheck || fail "after remount $i"
	done
	;;
readahead)
	# files that are read in order when nothing is in memory
	setup 512
	t readahead || exit 1
	for i in 1 2 3 4 5; do
		doumount; domount
		$GEFSTEST -s $((SEED * 10 + i)) readaheadcheck $MNT ||
		    fail "after remount $i"
	done
	;;
crash)
	# Copy the disk while the file system is mounted and idle after a
	# sync: that is the disk as a power failure would leave it.
	[ -n "$DEV" ] && { echo "needs a vnd, skipped"; exit 0; }
	setup 512
	t tree || exit 1
	# The second one stores what the first one freed when it was done.
	sync; sleep 1; sync; sleep 1
	cp $IMG $IMG.copy || fail "copy"
	doumount
	attach $IMG.copy
	[ $FS = ffs ] && fsck -y /dev/r$dev >/dev/null
	domount
	t treecheck || fail "copy of the live disk"
	t rmdir || fail "copy of the live disk is not usable"
	;;
small)
	# small writes that wait in memory: in a snapshot, which needs no
	# sync, on the disk after a sync, and after an unmount
	[ -n "$DEV" ] && { echo "needs a vnd, skipped"; exit 0; }
	setup 512
	t small || exit 1
	if [ $FS = gefs ]; then
		(cd $MNT && gefs snap main before) || fail "snap"
		for f in $MNT/t_small/f1?.*; do echo newer >>$f; done
		doumount; domount before
		t smallcheck || fail "the snapshot"
		doumount; domount
		(cd $MNT && gefs delsnap before) || fail "delsnap"
		rm -rf $MNT/t_small
		t small || exit 1
	fi
	sync; sleep 1; sync; sleep 1
	cp $IMG $IMG.copy || fail "copy"
	doumount; domount
	t smallcheck || fail "after remount"
	check
	attach $IMG.copy
	[ $FS = ffs ] && fsck -y /dev/r$dev >/dev/null
	domount
	t smallcheck || fail "copy of the live disk"
	;;
orphan)
	# Deleted, but still open when the power fails: the space must
	# come back when the disk is mounted the next time.
	[ -n "$DEV" ] && { echo "needs a vnd, skipped"; exit 0; }
	setup 512
	echo keep >$MNT/keep
	sync; sleep 1; sync
	before=$(usedk)
	for i in 1 2 3; do
		dd if=/dev/zero of=$MNT/f$i bs=1m count=40 2>/dev/null
	done
	sleep 30 <$MNT/f1 & p1=$!
	sleep 30 <$MNT/f2 & p2=$!
	sleep 1
	rm $MNT/f1 $MNT/f2 $MNT/f3
	sync; sleep 1; sync; sleep 1
	[ $(($(usedk) - before)) -gt 80000 ] || fail "open files were freed"
	cp $IMG $IMG.copy || fail "copy"
	kill $p1 $p2; wait
	for i in 1 2 3 4 5 6 7 8 9 10; do
		sync; sleep 1
		[ $(($(usedk) - before)) -lt 6000 ] && break
	done
	[ $(($(usedk) - before)) -lt 6000 ] || fail "not freed after the close"
	check
	attach $IMG.copy
	[ $FS = ffs ] && fsck -y /dev/r$dev >/dev/null
	# read-only first, like the root file system
	case $FS in
	gefs)	mount -t gefs -o ro /dev/$dev $MNT || fail "mount -o ro" ;;
	*)	domount ;;
	esac
	[ "$(ls $MNT | grep -v lost+found)" = keep ] || fail "files: $(ls $MNT)"
	mount -u -o rw $MNT || fail "mount -u -o rw"
	for i in 1 2 3 4 5 6 7 8 9 10; do
		sync; sleep 1
		[ $(($(usedk) - before)) -lt 6000 ] && break
	done
	echo "used: $before KB before, $(usedk) KB after the crash"
	[ $(($(usedk) - before)) -lt 6000 ] || fail "not freed after a crash"
	;;
header)
	# Every arena has two headers.  If the power fails after the first
	# was written, the other one is old.  That must not matter, and the
	# file system must be writable too.
	[ $FS = gefs ] || { echo "only for gefs, skipped"; exit 0; }
	[ -n "$DEV" ] && { echo "needs a vnd, skipped"; exit 0; }
	for n in 0 1; do
		setup 512
		doumount
		h=$($GEFSCHECK -v /dev/r$dev | sed -n 's/^arena 0: .* //p')
		dd if=/dev/r$dev of=hdr bs=16k skip=$((h + n)) count=1 2>/dev/null
		domount
		mkdir $MNT/d && cp /bin/* $MNT/d || fail "cp"
		doumount
		dd if=hdr of=/dev/r$dev bs=16k seek=$((h + n)) count=1 2>/dev/null
		rm -f hdr
		domount
		diff -r /bin $MNT/d || fail "header $n: files differ"
		rm -rf $MNT/d || fail "header $n: rm"
		sync; sleep 1
		echo new >$MNT/new || fail "header $n: not writable"
		check
		domount
		[ "$(ls $MNT)" = new ] || fail "header $n: changes are lost"
		doumount
	done
	domount
	;;
damaged)
	# A block that is not what was written must not be used: not when it
	# comes from the disk, and not later, when it is in memory.
	[ $FS = gefs ] || { echo "only for gefs, skipped"; exit 0; }
	setup 256
	perl -e 'print "a marked line\n" x 10000' >$MNT/f
	perl -e 'print "another file\n" x 10000' >$MNT/g
	cksum <$MNT/f >sum.f; cksum <$MNT/g >sum.g
	flip() {	# change one byte of one block of f, or back again
		perl -e '
			open(D, "+<", $ARGV[0]) || die; binmode(D); $n = 0;
			for ($o = 0; sysseek(D, $o, 0), sysread(D, $b, 16384) == 16384;
			    $o += 16384) {
				# all of it: a log block may have some old memory
				next if $b =~ /\0/ || $b !~ /marked line\n.*marked line\n/s;
				substr($b, 9000, 1) ^= "\x10"; $n++;
				sysseek(D, $o, 0); syswrite(D, $b) == 16384 || die;
				last;
			}
			print "$n\n"' /dev/r$dev
	}
	doumount
	n=$(flip); [ "$n" = 1 ] || fail "found no block of the file"
	domount
	# only one is bad: if the second read takes it, nothing else fails
	for i in 1 2 3; do
		cat $MNT/f >/dev/null 2>&1 && fail "read $i of damaged data"
		[ "$(cksum <$MNT/g)" = "$(cat sum.g)" ] || fail "the other file"
	done
	doumount
	flip >/dev/null
	domount
	[ "$(cksum <$MNT/f)" = "$(cat sum.f)" ] || fail "repaired file"
	rm -f sum.f sum.g
	;;
rootdir)
	# the directory that the file system is mounted on
	setup 256
	# a new one belongs to root:wheel, and files made in it do too
	[ "$(stat -f '%p %u %g' $MNT)" = "40755 0 0" ] ||
	    fail "new file system: $(stat -f '%p %u %g' $MNT)"
	touch $MNT/new; mkdir $MNT/newdir
	[ "$(stat -f '%u %g' $MNT/new $MNT/newdir | uniq)" = "0 0" ] ||
	    fail "new files: $(stat -f '%u %g' $MNT/new $MNT/newdir)"
	chmod 711 $MNT; chown 32767:32766 $MNT
	want="40711 32767 32766"
	for i in 1 2 3; do
		[ "$(stat -f '%p %u %g' $MNT)" = "$want" ] ||
		    fail "attributes, $i: $(stat -f '%p %u %g' $MNT)"
		# use other vnodes, so that this one may be taken away
		mkdir $MNT/d$i; (cd $MNT/d$i && jot 3000 | xargs touch)
		find / -xdev >/dev/null 2>&1
		[ $i = 2 ] && { doumount; domount; }
	done
	[ "$(cd $MNT/d1/.. && pwd)" = $MNT ] || fail "pwd"
	[ "$(stat -f %i $MNT/d1/..)" = "$(stat -f %i $MNT)" ] || fail ".."
	[ "$(stat -f %i $MNT)" != 0 ] || fail "inode number 0"
	# readdir() leaves out entries with inode number 0
	[ "$(ls -fa $MNT | grep -c '^\.\.*$')" = 2 ] ||
	    fail "\".\" and \"..\": $(ls -fa $MNT | grep '^\.')"
	;;
extract)
	# An installer or pkg_add extracts archives over directories that
	# exist; tar tries rmdir on them and counts on it to fail.
	setup 512
	mkdir -p src/etc src/usr/lib src/usr/bin src/var/log
	for i in $(jot 200); do
		for d in etc usr/lib usr/bin var/log; do
			echo "$d $i" >src/$d/f$i
		done
	done
	(cd src && tar cf ../a.tar etc usr/lib var)
	(cd src && tar cf ../b.tar ./usr ./usr/bin ./var ./etc/f1)
	(cd $MNT && tar xpf $OLDPWD/a.tar && tar xpf $OLDPWD/b.tar &&
	    tar xpf $OLDPWD/b.tar) || fail "tar"
	diff -r src $MNT/ >extract.diff
	grep -v lost+found extract.diff && fail "files lost by tar"
	rm -rf src a.tar b.tar extract.diff
	;;
space)
	# deleting gives the space back, every time
	setup 512
	mkdir $MNT/d; dd if=/dev/zero of=$MNT/d/f bs=1m count=100 2>/dev/null
	rm -rf $MNT/d; sync; sleep 2; sync
	before=$(usedk)
	for i in 1 2 3 4 5; do
		mkdir $MNT/d
		for j in 1 2 3 4; do
			dd if=/dev/zero of=$MNT/d/f$j bs=1m count=25 2>/dev/null ||
			    fail "write, round $i"
		done
		rm -rf $MNT/d
		for j in 1 2 3 4 5 6 7 8 9 10; do
			sync; sleep 1
			[ $(($(usedk) - before)) -lt 6000 ] && break
		done
	done
	after=$(usedk)
	echo "used: $before KB before, $after KB after 5 rounds of 100 MB"
	[ $((after - before)) -lt 6000 ] || fail "space is not given back"
	;;
enospc)
	setup 256
	t enospc || exit 1
	doumount; domount
	t rmdir || fail "after remount"
	;;
readonly)
	setup 256
	echo data >$MNT/f
	mount -u -o ro $MNT || fail "mount -u -o ro"
	(echo x >$MNT/g) 2>/dev/null && fail "write to a read-only mount"
	[ "$(cat $MNT/f)" = data ] || fail "read"
	mount -u -o rw $MNT || fail "mount -u -o rw"
	echo x >$MNT/g || fail "write after mount -u -o rw"
	;;
randwrite)
	# overwrite parts of a file at random, also while a snapshot that has
	# the old blocks is read; rw N is round N, rwcheck N what it leaves
	rw() { $GEFSTEST -s $SEED -n $1 randwrite $MNT; }
	rwcheck() {
		$GEFSTEST -s $SEED -n $1 randwritecheck ${2:-$MNT} ||
		    fail "round $1, ${3:-live}"
	}
	setup 512
	for i in 1 2 3; do rw $i || exit 1; done
	if [ $FS = gefs ]; then
		(cd $MNT && gefs snap main s3) || fail "snap"
		rw 4 || exit 1
		mkdir -p $MNT.snap
		mount_gefs /dev/$dev $MNT.snap s3 || fail "mount the snapshot"
		# the snapshot is read all the time while round 5 and 6 write
		(while [ -e $MNT.snap/t_randwrite/data -a ! -e $IMG.stop ]; do
			$GEFSTEST -s $SEED -n 3 randwritecheck $MNT.snap ||
			    touch $IMG.bad
		done) &
		rw 5 && rw 6
		st=$?
		touch $IMG.stop; wait; rm -f $IMG.stop
		[ -e $IMG.bad ] && { rm -f $IMG.bad; st=1; }
		[ $st = 0 ] || { umount $MNT.snap; fail "with a snapshot"; }
		rwcheck 3 $MNT.snap "snapshot"
		umount $MNT.snap || fail "umount the snapshot"
		rmdir $MNT.snap
		doumount; domount s3
		rwcheck 3 $MNT "snapshot after remount"
		doumount; domount
		rwcheck 6 $MNT "after remount"
		(cd $MNT && gefs delsnap s3) || fail "delsnap"
	else
		for i in 4 5 6; do rw $i || exit 1; done
	fi
	rw 7 || exit 1
	doumount; domount
	rwcheck 7 $MNT "after the second remount"
	;;
snapshot)
	[ $FS = gefs ] || { echo "only for gefs, skipped"; exit 0; }
	setup 512
	t tree || exit 1
	(cd $MNT && gefs snap main before) || fail "snap"
	(cd $MNT && gefs fork main work) || fail "fork"
	rm -rf $MNT/t_tree || fail "rm"
	echo new >$MNT/new
	doumount
	domount before
	t treecheck || fail "the snapshot changed"
	[ -e $MNT/new ] && fail "the snapshot has a newer file"
	doumount
	domount work
	t treecheck || fail "the fork is not a copy"
	echo fork >$MNT/fork || fail "write to the fork"
	doumount
	domount
	[ "$(ls $MNT)" = new ] || fail "main has: $(ls $MNT)"
	(cd $MNT && gefs delsnap before) || fail "delsnap"
	doumount; domount
	[ "$(cat $MNT/new)" = new ] || fail "main after delsnap"
	doumount
	domount work
	t treecheck || fail "the fork after delsnap"
	[ "$(cat $MNT/fork)" = fork ] || fail "file in the fork"
	;;
mounttwice)
	# a second mount of the same snapshot on top of the first is EBUSY,
	# like ffs; a regression hangs the kernel at the next lookup
	[ $FS = hammer2 ] && { echo "not for hammer2, skipped"; exit 0; }
	setup 512
	echo one >$MNT/one || fail "write"
	case $FS in
	gefs)	mount_gefs /dev/$dev $MNT main ;;
	ffs)	mount -t ffs /dev/$dev $MNT ;;
	esac 2>/dev/null && fail "mounted twice on $MNT"  # cleanup hangs here
	[ "$(cat $MNT/one)" = one ] || fail "after the second mount"
	[ $FS = gefs ] || { check; echo "$1: passed"; exit 0; }
	# the same snapshot elsewhere is fine, but not twice there either
	mkdir -p $MNT.snap || exit 1
	mount_gefs /dev/$dev $MNT.snap main || fail "mount at $MNT.snap"
	[ "$(cat $MNT.snap/one)" = one ] || fail "file at $MNT.snap"
	mount_gefs /dev/$dev $MNT.snap main 2>/dev/null &&
	    fail "mounted twice on $MNT.snap"
	mount_gefs /dev/$dev $MNT main 2>/dev/null &&
	    fail "mounted twice on $MNT, with another mount around"
	doumount
	[ "$(cat $MNT.snap/one)" = one ] || fail "at $MNT.snap after umount"
	umount $MNT.snap || fail "umount $MNT.snap"
	rmdir $MNT.snap
	domount
	[ "$(cat $MNT/one)" = one ] || fail "after remount"
	;;
attr)
	setup 512
	t attr || exit 1
	# and after a remount, as the tree has it
	mkdir $MNT/m && touch -t 200001010000 $MNT/m && touch $MNT/m/f
	doumount; domount
	[ "$(stat -f %Sm -t %Y $MNT/m)" != 2000 ] ||
	    fail "after remount, the directory has the old mtime"
	;;
chflags)
	# file flags are enforced, and kept by a remount
	setup 512
	t chflags || exit 1
	doumount; domount
	t chflagscheck || fail "after remount"
	;;
nlink)
	# link counts of directories, and the same after a remount
	setup 512
	t nlink || exit 1
	doumount; domount
	t nlinkcheck || fail "after remount"
	;;
snapdev)
	# each snapshot has a st_dev of its own, or its files would be the
	# files in main to cp(1) and diff(1): they have the same inode
	# numbers. main has the disk's, as on ffs; two mounts of one
	# snapshot have the same files, so the same st_dev too.
	[ $FS = gefs ] || { echo "only for gefs, skipped"; exit 0; }
	setup 512
	B=$MNT.snap B2=$MNT.snap2
	mkdir -p $B $B2 || exit 1
	echo old >$MNT/f; sync
	(cd $MNT && gefs snap main s1) || fail "snap"
	echo new >$MNT/f
	mount_gefs /dev/$dev $B s1 || fail "mount s1"
	mount_gefs /dev/$dev $B2 s1 || fail "mount s1 again"
	d() { stat -f %d $1; }
	[ "$(d $MNT)" = "$(stat -f %r /dev/$dev)" ] ||
	    fail "main: st_dev $(d $MNT), the disk is $(stat -f %r /dev/$dev)"
	[ "$(d $MNT/f)" = "$(d $MNT)" ] || fail "main: f has $(d $MNT/f)"
	[ "$(d $B)" != "$(d $MNT)" ] || fail "s1 has the st_dev of main"
	[ "$(d $B/f)" = "$(d $B)" ] || fail "s1: f has $(d $B/f)"
	[ "$(d $B2/f)" = "$(d $B/f)" ] || fail "two mounts of s1 differ"
	diff $B/f $MNT/f >/dev/null && fail "diff: old f and new f are the same"
	cp $B/f $MNT/f || fail "cp from the snapshot"
	[ "$(cat $MNT/f)" = old ] || fail "after cp, f is $(cat $MNT/f)"
	s=$(d $B)
	umount $B2; umount $B
	mount_gefs /dev/$dev $B s1 || fail "mount s1, the next time"
	[ "$(d $B)" = $s ] || fail "s1: st_dev $(d $B), before $s"
	umount $B; rmdir $B $B2
	(cd $MNT && gefs delsnap s1) || fail "delsnap"
	;;
snapmounted)
	# a snapshot of a mounted snapshot, mounted right away, keeps what
	# was there when it was taken, also after the next sync
	[ $FS = gefs ] || { echo "only for gefs, skipped"; exit 0; }
	setup 512
	B=$MNT.snap
	mkdir -p $B || exit 1
	echo old >$MNT/a || fail "write"
	sync
	look() {	# what is in it, which one
		[ "$(cat $B/a)" = old ] || fail "$2: a is $(cat $B/a)"
		[ -e $B/b ] && fail "$2: has b"
		[ "$(ls $B | tr '\n' ' ')" = "$1" ] ||
		    fail "$2: has $(ls $B | tr '\n' ' ')"
	}
	(cd $MNT && gefs snap main clean) || fail "snap clean"
	mount_gefs /dev/$dev $B clean || fail "mount clean"
	echo new >$MNT/a; echo b >$MNT/b; echo c >$MNT/c
	look "a " "clean, right away"
	sync; look "a " "clean, after sync"
	umount $B
	rm $MNT/b; echo old >$MNT/a; echo d >$MNT/d	# not synced
	(cd $MNT && gefs snap main dirty) || fail "snap dirty"
	mount_gefs /dev/$dev $B dirty || fail "mount dirty"
	echo newer >$MNT/a; echo b >$MNT/b; rm $MNT/d
	look "a c d " "dirty, right away"
	sync; look "a c d " "dirty, after sync"
	umount $B; mount_gefs /dev/$dev $B clean || fail "mount clean again"
	look "a " "clean, mounted again"
	umount $B
	[ "$(cat $MNT/a)" = newer ] || fail "main has a = $(cat $MNT/a)"
	[ "$(ls $MNT | tr '\n' ' ')" = "a b c " ] || fail "main has $(ls $MNT)"
	(cd $MNT && gefs delsnap clean && gefs delsnap dirty) ||
	    fail "delsnap"
	rmdir $B
	;;
mountboth)
	# the same snapshot in two places: each is a mount of its own
	# (umount, df), and what is done in one shows in the other
	[ $FS = gefs ] || { echo "only for gefs, skipped"; exit 0; }
	setup 512
	B=$MNT.snap
	mkdir -p $B || exit 1
	echo one >$MNT/one || fail "write"
	mount_gefs /dev/$dev $B main || fail "mount at $B"
	on() { df -P "$1" | awk 'NR == 2 { print $6 }'; }
	[ "$(on $B/one)" = $B ] || fail "df $B/one says $(on $B/one)"
	[ "$(on $MNT/one)" = $MNT ] || fail "df $MNT/one says $(on $MNT/one)"
	# names: what one mount had in its name cache must not stay there
	[ "$(cat $B/one)" = one ] || fail "file at $B"
	[ -e $B/new ] && fail "$B/new before"
	echo new >$MNT/new || fail "write new"
	[ "$(cat $B/new 2>&1)" = new ] || fail "$B/new is not there"
	mv $MNT/one $MNT/two || fail "mv"
	[ -e $B/one ] && fail "$B/one after the mv"
	[ "$(cat $B/two 2>&1)" = one ] || fail "$B/two after the mv"
	mkdir $B/d && touch $B/d/f || fail "mkdir in $B"
	ls $MNT/d >/dev/null; rm -r $B/d || fail "rm -r in $B"
	[ -e $MNT/d ] && fail "$MNT/d after rm -r in $B"
	echo more >>$B/two || fail "append at $B"
	[ "$(cat $MNT/two)" = "$(printf 'one\nmore')" ] ||
	    fail "$MNT/two: $(cat $MNT/two)"
	# a file deleted in one place stays whole while open in the other
	dd if=/dev/urandom of=$MNT/big bs=64k count=40 2>/dev/null
	sum=$(cksum <$MNT/big)
	exec 4<$B/big
	rm $MNT/big || fail "rm big"
	cat $MNT/two >/dev/null; sync; sleep 2
	[ "$(cksum <&4)" = "$sum" ] || fail "deleted file open at $B changed"
	exec 4<&-
	# unmount the second one while the first is in use: only it goes
	exec 3<$MNT/two
	umount $B || fail "umount $B, with $MNT in use"
	mount | grep -q " on $B " && fail "$B is still mounted"
	mount | grep -q " on $MNT " || fail "umount $B unmounted $MNT"
	[ "$(cat <&3)" = "$(printf 'one\nmore')" ] || fail "open file at $MNT"
	[ "$(cat $MNT/new)" = new ] || fail "$MNT after umount $B"
	exec 3<&-
	# and the first while the second is in use
	mount_gefs /dev/$dev $B main || fail "mount at $B again"
	ls $MNT $B >/dev/null
	exec 3<$B/new
	doumount
	mount | grep -q " on $MNT " && fail "$MNT is still mounted"
	mount | grep -q " on $B " || fail "umount $MNT unmounted $B"
	[ "$(cat <&3)" = new ] || fail "open file at $B"
	[ "$(cat $B/two)" = "$(printf 'one\nmore')" ] ||
	    fail "$B after umount $MNT"
	echo last >$B/last || fail "write at $B"
	exec 3<&-
	umount $B || fail "umount $B"
	rmdir $B
	domount
	[ "$(cat $MNT/last)" = last ] || fail "$MNT/last"
	[ -e $MNT/big ] && fail "big is back"
	;;
"")
	echo "usage: gefstest.sh test" >&2; exit 2
	;;
*)
	setup 512
	t $1 || exit 1
	doumount		# and it must still mount
	domount
	;;
esac
check
echo "$1: passed"
