#	$OpenBSD$
#
# GENERIC.MP with timers in gefs, see regress/sys/gefs/perf/gefsperf.c.
# For measuring only: the timers cost some time themselves.

include "arch/amd64/conf/GENERIC.MP"

option	GEFSPERF
