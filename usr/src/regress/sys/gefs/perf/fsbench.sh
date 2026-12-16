#!/bin/ksh
#	$OpenBSD$
#
# Compare file systems, or one file system with itself before a change.
#
# usage: fsbench.sh [-b baseline] [-d partition] [-f "gefs ffs hammer2"]
#	    [-m megabytes] [-n files] [-o output] [-r runs] [-t percent]
#
# -d	scratch partition such as sd2a, ERASED.  Without it a vnd on a file
#	in the current directory is used; that also measures the file system
#	the file is on, so use a partition for numbers that matter.
# -b	earlier output to compare with.  Exits with 1 if a workload is more
#	than -t percent (default 25) slower than it was.
# -r	runs, each on a new file system; the median is kept (default 3).
#
# The file system is unmounted and mounted again before the workloads that
# read, so that they start with nothing cached.

FSBENCH=${FSBENCH:-$PWD/fsbench}
MNT=/mnt/fsbench
IMG=$PWD/benchimage
base= part= fslist="gefs ffs hammer2" mb=512 files=20000 runs=3 pct=25
out=$PWD/fsbench.out
vnd=

while getopts b:d:f:m:n:o:r:t: c; do
	case $c in
	b) base=$OPTARG ;;	d) part=$OPTARG ;;
	f) fslist=$OPTARG ;;	m) mb=$OPTARG ;;
	n) files=$OPTARG ;;	o) out=$OPTARG ;;
	r) runs=$OPTARG ;;	t) pct=$OPTARG ;;
	*) echo "see the top of $0" >&2; exit 2 ;;
	esac
done
[ -n "$base" ] && [ ! -r "$base" ] && { echo "no $base" >&2; exit 2; }
mount | grep -q " on $MNT " && { echo "$MNT is in use" >&2; exit 2; }
mount | grep -q "^/dev/${part:-none} " && { echo "$part is mounted" >&2; exit 2; }

cleanup() {
	cd /
	umount $MNT 2>/dev/null || umount -f $MNT 2>/dev/null
	[ -n "$vnd" ] && vnconfig -u $vnd
	rm -f $IMG $tmp
	rmdir $MNT 2>/dev/null
}
die() { echo "$*" >&2; exit 1; }

domount() {
	case $1 in
	gefs)	mount_gefs /dev/$dev $MNT ;;
	ffs)	mount -t ffs /dev/$dev $MNT ;;
	hammer2) mount_hammer2 /dev/$dev@DATA $MNT ;;
	*)	false ;;
	esac || die "cannot mount $1 on $dev"
}

mkdir -p $MNT || exit 1
tmp=$(mktemp /tmp/fsbench.XXXXXXXX) || exit 1
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
if [ -n "$part" ]; then
	dev=$part
else
	# really write it: the blocks must exist before anything is timed
	dd if=/dev/zero of=$IMG bs=1m count=$((mb * 6 + 1024)) 2>/dev/null ||
	    die "no room for $IMG"
	vnd=$(vnconfig $IMG) || die "vnconfig"
	dev=${vnd}c
fi

for fs in $fslist; do
	i=0
	while [ $((i += 1)) -le $runs ]; do
		echo "$fs: run $i of $runs" >&2
		case $fs in
		gefs)	newfs_gefs $dev ;;
		ffs)	newfs -i 8192 $dev ;;
		hammer2) newfs_hammer2 -L DATA /dev/r$dev ;;
		*)	die "unknown file system $fs" ;;
		esac >/dev/null 2>&1 || die "newfs for $fs failed"
		domount $fs
		for w in $($FSBENCH -l); do
			case $w in
			*read|readsmall|stat|list)
				umount $MNT || die "umount"
				domount $fs ;;
			esac
			echo "$fs $($FSBENCH -m $mb -n $files $w $MNT)" >>$tmp
			tail -1 $tmp | grep -q '/s$' || die "$fs: $w failed"
		done
		umount $MNT || die "umount"
	done
done

{
	echo "# $(sysctl -n kern.version | head -1)"
	echo "# $(date -u +%Y-%m-%dT%H:%MZ) ${part:-vnd} mb=$mb files=$files runs=$runs"
	sort -k1,1 -k2,2 -k3,3n $tmp | awk '
	    { k = $1 " " $2; if (k != last) { put(); last = k; n = 0 }
	      v[++n] = $3; u = $4 }
	    function put() { if (n) print last, v[int((n + 1) / 2)], u,
		"min=" v[1], "max=" v[n] }
	    END { put() }'
} >$out.new && mv $out.new $out

# table in the order of fsbench -l, one column for each file system
awk -v order="$($FSBENCH -l | tr '\n' ' ')" -v fslist="$fslist" '
    !/^#/ { val[$1, $2] = $3; unit[$2] = $4 }
    END {
	nw = split(order, w, " "); nf = split(fslist, f, " ")
	printf "%-11s %5s", "", ""
	for (j = 1; j <= nf; j++) printf " %12s", f[j]
	if (nf > 1) for (j = 2; j <= nf; j++) printf "  %8s", f[1] "/" f[j]
	print ""
	for (i = 1; i <= nw; i++) {
		printf "%-11s %5s", w[i], unit[w[i]]
		for (j = 1; j <= nf; j++) printf " %12.0f", val[f[j], w[i]]
		for (j = 2; j <= nf; j++) {
			n = length(f[1] "/" f[j])
			if (n < 8) n = 8
			printf "  %" n ".2f", val[f[1], w[i]] / val[f[j], w[i]]
		}
		print ""
	}
    }' $out
echo "saved in $out" >&2

[ -z "$base" ] && exit 0
b1=$(grep '^# .* mb=' $base | sed 's/.*Z //')
b2=$(grep '^# .* mb=' $out | sed 's/.*Z //')
[ "$b1" = "$b2" ] || echo "warning: settings differ: \"$b1\" and \"$b2\"" >&2
echo; echo "compared with $base:"
awk -v pct=$pct '
    /^#/ { next }
    NR == FNR { old[$1, $2] = $3; next }
    ($1, $2) in old {
	c = ($3 / old[$1, $2] - 1) * 100
	s = c < -pct ? "SLOWER" : c > pct ? "faster" : ""
	if (s == "SLOWER") bad++
	printf "%-8s %-11s %12.0f -> %12.0f %+6.0f%% %s\n",
	    $1, $2, old[$1, $2], $3, c, s
    }
    END { if (bad) { print bad " workloads are slower"; exit 1 } }' $base $out
