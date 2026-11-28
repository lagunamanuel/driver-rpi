/*
 * DSOFS: sistema de ficheros persistente sobre un fichero imagen.
 * Núcleo independiente de FUSE (la capa FUSE está en fuse_dsofs.c).
 *
 * Formato en disco (little-endian, bloques de 1024 bytes):
 *   bloque 0            superbloque
 *   ibmap_blocks        bitmap de inodos   (bit i = inodo i en uso)
 *   bbmap_blocks        bitmap de bloques  (bit b = bloque b en uso)
 *   itable_blocks       tabla de inodos    (128 bytes por inodo)
 *   resto               bloques de datos
 * Ver FORMATO.md para la especificación completa.
 */
#ifndef DSOFS_H
#define DSOFS_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <pthread.h>

#define DSOFS_MAGIC       "DSOFS001"
#define DSOFS_BS          1024u
#define DSOFS_INODE_SIZE  128u
#define DSOFS_NDIRECT     10u
#define DSOFS_PTRS        (DSOFS_BS / 4u)          /* 256 punteros por bloque */
#define DSOFS_DIRENT_SIZE 64u
#define DSOFS_NAME_MAX    59u
#define DSOFS_ROOT_INO    1u
#define DSOFS_MAX_FILE    ((uint64_t)(DSOFS_NDIRECT + DSOFS_PTRS + DSOFS_PTRS * DSOFS_PTRS) * DSOFS_BS)

struct dsofs_super {
	char     magic[8];
	uint32_t block_size;
	uint32_t total_blocks;
	uint32_t total_inodes;
	uint32_t free_blocks;
	uint32_t free_inodes;
	uint32_t root_inode;
	uint32_t ibmap_start, ibmap_blocks;
	uint32_t bbmap_start, bbmap_blocks;
	uint32_t itable_start, itable_blocks;
	uint32_t data_start;
};

struct dsofs_inode {
	uint32_t mode;                 /* tipo + permisos (como st_mode) */
	uint32_t uid, gid;
	uint32_t nlink;
	uint64_t size;
	uint64_t atime, mtime, ctime;  /* segundos desde 1970 */
	uint32_t direct[DSOFS_NDIRECT];
	uint32_t indirect;
	uint32_t dindirect;
	uint8_t  pad[32];
};

struct dsofs_dirent {
	uint32_t ino;                  /* 0 = entrada libre */
	char     name[60];             /* terminado en NUL, máx. 59 caracteres */
};

_Static_assert(sizeof(struct dsofs_super) == 60, "superbloque != 60 bytes");
_Static_assert(sizeof(struct dsofs_inode) == DSOFS_INODE_SIZE, "inodo != 128 bytes");
_Static_assert(sizeof(struct dsofs_dirent) == DSOFS_DIRENT_SIZE, "dirent != 64 bytes");

struct dsofs {
	int fd;
	struct dsofs_super sb;
	uint8_t *ibmap, *bbmap;
	pthread_mutex_t lock;
};

/* Crea e inicializa una imagen. ninodes = 0 -> uno por cada 4 bloques. */
int  dsofs_mkfs(const char *image, uint64_t size_bytes, uint32_t ninodes);
int  dsofs_open(struct dsofs *fs, const char *image);
void dsofs_close(struct dsofs *fs);
int  dsofs_sync(struct dsofs *fs);

/* Todas devuelven 0 (o un número de bytes) si van bien, o -errno. */
int     dsofs_getattr(struct dsofs *fs, const char *path, struct stat *st);
int     dsofs_readdir(struct dsofs *fs, const char *path,
		      int (*fill)(void *ctx, const char *name), void *ctx);
int     dsofs_create(struct dsofs *fs, const char *path, mode_t mode, uid_t uid, gid_t gid);
int     dsofs_mkdir(struct dsofs *fs, const char *path, mode_t mode, uid_t uid, gid_t gid);
int     dsofs_unlink(struct dsofs *fs, const char *path);
int     dsofs_rmdir(struct dsofs *fs, const char *path);
int     dsofs_rename(struct dsofs *fs, const char *from, const char *to);
int     dsofs_link(struct dsofs *fs, const char *from, const char *to);
int     dsofs_symlink(struct dsofs *fs, const char *target, const char *path, uid_t uid, gid_t gid);
int     dsofs_readlink(struct dsofs *fs, const char *path, char *buf, size_t size);
ssize_t dsofs_read(struct dsofs *fs, const char *path, char *buf, size_t size, off_t off);
ssize_t dsofs_write(struct dsofs *fs, const char *path, const char *buf, size_t size, off_t off);
int     dsofs_truncate(struct dsofs *fs, const char *path, off_t size);
int     dsofs_chmod(struct dsofs *fs, const char *path, mode_t mode);
int     dsofs_chown(struct dsofs *fs, const char *path, uid_t uid, gid_t gid);
int     dsofs_utimens(struct dsofs *fs, const char *path, time_t atime, time_t mtime);
int     dsofs_statfs(struct dsofs *fs, struct statvfs *sv);

/* Comprobación de consistencia (usada por los tests): 0 si todo cuadra. */
int     dsofs_check(struct dsofs *fs);

#endif
