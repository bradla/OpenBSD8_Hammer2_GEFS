/*	$OpenBSD$	*/
/*
 * Standalone read-only gefs support.  Same entry points as the other
 * libsa file systems (cf. ufs2.h, hammer2.h); see gefs.c.
 */
int	gefs_open(char *, struct open_file *);
int	gefs_close(struct open_file *);
int	gefs_read(struct open_file *, void *, size_t, size_t *);
int	gefs_write(struct open_file *, void *, size_t, size_t *);
off_t	gefs_seek(struct open_file *, off_t, int);
int	gefs_stat(struct open_file *, struct stat *);
int	gefs_readdir(struct open_file *, char *);
int	gefs_fchmod(struct open_file *, mode_t);
