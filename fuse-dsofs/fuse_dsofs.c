/*
 * FUSE: capa fina que traduce las operaciones de FUSE (API 2.6, como en el
 * laboratorio) a llamadas del núcleo DSOFS (dsofs.c).
 *
 * uso:  fuse_dsofs [opciones FUSE] imagen punto_de_montaje
 *       ./fuse_dsofs disco.img mnt
 *       ./fuse_dsofs -d -f disco.img mnt      (depuración, en primer plano)
 */
#define FUSE_USE_VERSION 26

#include "dsofs.h"

#include <errno.h>
#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FS ((struct dsofs *)fuse_get_context()->private_data)
#define UID (fuse_get_context()->uid)
#define GID (fuse_get_context()->gid)

static int op_getattr(const char *path, struct stat *st)
{
	return dsofs_getattr(FS, path, st);
}

struct fillctx {
	void *buf;
	fuse_fill_dir_t filler;
};

static int fill_one(void *ctx, const char *name)
{
	struct fillctx *c = ctx;

	return c->filler(c->buf, name, NULL, 0);      /* != 0 si el buffer se llenó */
}

static int op_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
		      off_t offset, struct fuse_file_info *fi)
{
	struct fillctx c = { buf, filler };

	(void)offset;
	(void)fi;
	return dsofs_readdir(FS, path, fill_one, &c);
}

static int op_mknod(const char *path, mode_t mode, dev_t dev)
{
	(void)dev;
	if (!S_ISREG(mode))
		return -EPERM;                        /* solo ficheros regulares */
	return dsofs_create(FS, path, mode, UID, GID);
}

static int op_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
	(void)fi;
	return dsofs_create(FS, path, mode, UID, GID);
}

static int op_open(const char *path, struct fuse_file_info *fi)
{
	struct stat st;
	int r = dsofs_getattr(FS, path, &st);

	(void)fi;
	if (r)
		return r;
	return S_ISDIR(st.st_mode) ? -EISDIR : 0;
}

static int op_read(const char *path, char *buf, size_t size, off_t off,
		   struct fuse_file_info *fi)
{
	(void)fi;
	return (int)dsofs_read(FS, path, buf, size, off);
}

static int op_write(const char *path, const char *buf, size_t size, off_t off,
		    struct fuse_file_info *fi)
{
	(void)fi;
	return (int)dsofs_write(FS, path, buf, size, off);
}

static int op_truncate(const char *path, off_t size)
{
	return dsofs_truncate(FS, path, size);
}

static int op_mkdir(const char *path, mode_t mode)
{
	return dsofs_mkdir(FS, path, mode, UID, GID);
}

static int op_unlink(const char *path)
{
	return dsofs_unlink(FS, path);
}

static int op_rmdir(const char *path)
{
	return dsofs_rmdir(FS, path);
}

static int op_rename(const char *from, const char *to)
{
	return dsofs_rename(FS, from, to);
}

static int op_link(const char *from, const char *to)
{
	return dsofs_link(FS, from, to);
}

static int op_symlink(const char *target, const char *path)
{
	return dsofs_symlink(FS, target, path, UID, GID);
}

static int op_readlink(const char *path, char *buf, size_t size)
{
	return dsofs_readlink(FS, path, buf, size);
}

static int op_chmod(const char *path, mode_t mode)
{
	return dsofs_chmod(FS, path, mode);
}

static int op_chown(const char *path, uid_t uid, gid_t gid)
{
	return dsofs_chown(FS, path, uid, gid);
}

static int op_utimens(const char *path, const struct timespec ts[2])
{
	return dsofs_utimens(FS, path, ts[0].tv_sec, ts[1].tv_sec);
}

static int op_statfs(const char *path, struct statvfs *sv)
{
	(void)path;
	return dsofs_statfs(FS, sv);
}

static int op_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
	(void)path;
	(void)datasync;
	(void)fi;
	return dsofs_sync(FS);
}

static void op_destroy(void *private_data)
{
	dsofs_close(private_data);
}

static struct fuse_operations dsofs_oper = {
	.getattr  = op_getattr,
	.readdir  = op_readdir,
	.mknod    = op_mknod,
	.create   = op_create,
	.open     = op_open,
	.read     = op_read,
	.write    = op_write,
	.truncate = op_truncate,
	.mkdir    = op_mkdir,
	.unlink   = op_unlink,
	.rmdir    = op_rmdir,
	.rename   = op_rename,
	.link     = op_link,
	.symlink  = op_symlink,
	.readlink = op_readlink,
	.chmod    = op_chmod,
	.chown    = op_chown,
	.utimens  = op_utimens,
	.statfs   = op_statfs,
	.fsync    = op_fsync,
	.destroy  = op_destroy,
};

static void uso(const char *prog)
{
	fprintf(stderr, "uso: %s [opciones FUSE] imagen punto_de_montaje\n", prog);
	exit(1);
}

int main(int argc, char *argv[])
{
	struct dsofs *fs;
	int r;

	if (argc < 3 || argv[argc - 2][0] == '-' || argv[argc - 1][0] == '-')
		uso(argv[0]);

	fs = malloc(sizeof(*fs));
	if (!fs)
		return 1;
	r = dsofs_open(fs, argv[argc - 2]);
	if (r) {
		fprintf(stderr, "no se pudo abrir la imagen '%s': %s\n"
			"(créala antes con ./mkfs_dsofs imagen tamaño_MB)\n",
			argv[argc - 2], strerror(-r));
		return 1;
	}
	argv[argc - 2] = argv[argc - 1];              /* quita la imagen de los argumentos */
	argv[argc - 1] = NULL;
	argc--;
	return fuse_main(argc, argv, &dsofs_oper, fs);
}
