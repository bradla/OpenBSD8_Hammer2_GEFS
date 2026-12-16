/*	$OpenBSD$	*/

/*
 * Copyright (c) 2026 Ori Bernstein <ori@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/types.h>
#include <sys/mount.h>
#include <sys/gefs.h>
#include <sys/ioctl.h>

#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <fcntl.h>

void
usage(void)
{
	fprintf(stderr, "usage: gefs [-f fs] debug [0|1]\n");
	fprintf(stderr, "       gefs [-f fs] snap old new\n");
	fprintf(stderr, "       gefs [-f fs] fork old new\n");
	fprintf(stderr, "       gefs [-f fs] retain fork timespec\n");
	fprintf(stderr, "       gefs [-f fs] usereserve\n");
	exit(1);
}

int
main(int argc, char *argv[])
{
	struct gefs_snap gs;
	struct gefs_retain gr;
	int r, v, ch, fd;
	const char *e;

	fd = -1;
	while ((ch = getopt(argc, argv, "o:")) != -1) {
		switch (ch) {
		case 'f':
			if ((fd = open(optarg, O_RDONLY)) == -1)
				err(1, "open %s:", optarg);
			break;
		default:
			usage();
		}
	}

	if (fd == -1) {
		if ((fd = open(".", O_RDONLY)) == -1)
			err(1, "open .:");
	}
	argc -= optind;
	argv += optind;

	if (argc == 0)
		usage();

	if (strcmp(argv[0], "debug") == 0) {
		if (argc != 2) 
			usage();
		v = strtonum(argv[1], 0, 1, &e);
		if (e != NULL) {
			fprintf(stderr, "debug: invalid argument: %s", e);
			exit(1);
		}
		r = ioctl(fd, GEFS_DEBUG, &v);
	} else if (strcmp(argv[0], "usereserve") == 0) {
		if (argc != 3)
			usage();
		v = strtonum(argv[1], 0, 1, &e);
		if (e != NULL) {
			fprintf(stderr, "debug: invalid argument: %s", e);
			exit(1);
		}
		r = ioctl(fd, GEFS_BALLAST, &v);
	} else if (strcmp(argv[0], "retain") == 0) {
		if (argc != 2)
			usage();
		if (strlcpy(gr.gr_snap, argv[1], sizeof(gr.gr_snap)) >= sizeof(gr.gr_snap))
			errx(1, "overlong snap name");
		if (strlcpy(gr.gr_sched, argv[2], sizeof(gr.gr_sched)) >= sizeof(gr.gr_sched))
			errx(1, "overlong schedule");
		r = ioctl(fd, GEFS_RETAIN, &gr);
	} else if (strcmp(argv[0], "snap") == 0) {
		if (argc != 3)
			usage();
		if (strlcpy(gs.gs_old, argv[1], sizeof(gs.gs_old)) >= sizeof(gs.gs_old))
			errx(1, "overlong old snap name");
		if (strlcpy(gs.gs_new, argv[2], sizeof(gs.gs_new)) >= sizeof(gs.gs_new))
			errx(1, "overlong new snap name");
		r = ioctl(fd, GEFS_SNAP, &gs);
	} else if (strcmp(argv[0], "fork") == 0) {
		if (argc != 3)
			usage();
		if (strlcpy(gs.gs_old, argv[1], sizeof(gs.gs_old)) >= sizeof(gs.gs_old))
			errx(1, "overlong old snap name");
		if (strlcpy(gs.gs_new, argv[2], sizeof(gs.gs_new)) >= sizeof(gs.gs_new))
			errx(1, "overlong new snap name");
		r = ioctl(fd, GEFS_FORK, &gs);
	} else if (strcmp(argv[0], "delsnap") == 0) {
		if (argc != 2)
			usage();
		if (strlcpy(gs.gs_old, argv[1], sizeof(gs.gs_old)) >= sizeof(gs.gs_old))
			errx(1, "overlong old snap name");
		gs.gs_new[0] = 0;
		r = ioctl(fd, GEFS_DEL, &gs);
	
	}
	if (r == -1)
		err(1, "ioctl %s:", argv[0]);
	return 0;
}
