/*
 * DSOFS: núcleo del sistema de ficheros (sin dependencias de FUSE).
 * Todas las operaciones públicas toman un mutex global: FUSE puede llamar
 * desde varios hilos y así el estado en disco siempre es consistente.
 */
#define _GNU_SOURCE
#include "dsofs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BS     DSOFS_BS
#define PTRS   DSOFS_PTRS
#define NDIR   DSOFS_NDIRECT
#define DESZ   DSOFS_DIRENT_SIZE

/* ------------------------------------------------------------------ E/S */

static int rd(struct dsofs *fs, uint64_t off, void *buf, size_t n)
{
	ssize_t r = pread(fs->fd, buf, n, (off_t)off);
	if (r < 0)
		return -errno;
	return (size_t)r == n ? 0 : -EIO;
}

static int wr(struct dsofs *fs, uint64_t off, const void *buf, size_t n)
{
	ssize_t r = pwrite(fs->fd, buf, n, (off_t)off);
	if (r < 0)
		return -errno;
	return (size_t)r == n ? 0 : -EIO;
}

static int rdblk(struct dsofs *fs, uint32_t b, void *buf)
{
	if (b >= fs->sb.total_blocks)
		return -EIO;
	return rd(fs, (uint64_t)b * BS, buf, BS);
}

static int wrblk(struct dsofs *fs, uint32_t b, const void *buf)
{
	if (b >= fs->sb.total_blocks)
		return -EIO;
	return wr(fs, (uint64_t)b * BS, buf, BS);
}

static int sync_sb(struct dsofs *fs)
{
	return wr(fs, 0, &fs->sb, sizeof(fs->sb));
}

static uint64_t now(void)
{
	return (uint64_t)time(NULL);
}

/* -------------------------------------------------------------- bitmaps */

static int bm_get(const uint8_t *bm, uint32_t i)
{
	return (bm[i >> 3] >> (i & 7)) & 1;
}

/* Cambia un bit y escribe solo el byte afectado en disco. */
static int bm_set(struct dsofs *fs, uint8_t *bm, uint32_t start_blk, uint32_t i, int v)
{
	uint32_t byte = i >> 3;

	if (v)
		bm[byte] |= (uint8_t)(1u << (i & 7));
	else
		bm[byte] &= (uint8_t)~(1u << (i & 7));
	return wr(fs, (uint64_t)start_blk * BS + byte, &bm[byte], 1);
}

static int ialloc(struct dsofs *fs, uint32_t *ino)
{
	uint32_t i;
	int r;

	if (!fs->sb.free_inodes)
		return -ENOSPC;
	for (i = 1; i < fs->sb.total_inodes; i++) {
		if (bm_get(fs->ibmap, i))
			continue;
		r = bm_set(fs, fs->ibmap, fs->sb.ibmap_start, i, 1);
		if (r)
			return r;
		fs->sb.free_inodes--;
		*ino = i;
		return sync_sb(fs);
	}
	return -ENOSPC;
}

static int ifree(struct dsofs *fs, uint32_t ino)
{
	int r = bm_set(fs, fs->ibmap, fs->sb.ibmap_start, ino, 0);

	if (r)
		return r;
	fs->sb.free_inodes++;
	return sync_sb(fs);
}

/* Reserva un bloque de datos y lo deja a cero. */
static int balloc(struct dsofs *fs, uint32_t *blk)
{
	static const uint8_t zero[BS];
	uint32_t b;
	int r;

	if (!fs->sb.free_blocks)
		return -ENOSPC;
	for (b = fs->sb.data_start; b < fs->sb.total_blocks; b++) {
		if (bm_get(fs->bbmap, b))
			continue;
		r = wrblk(fs, b, zero);
		if (r)
			return r;
		r = bm_set(fs, fs->bbmap, fs->sb.bbmap_start, b, 1);
		if (r)
			return r;
		fs->sb.free_blocks--;
		*blk = b;
		return sync_sb(fs);
	}
	return -ENOSPC;
}

static int bfree(struct dsofs *fs, uint32_t b)
{
	int r;

	if (b < fs->sb.data_start || b >= fs->sb.total_blocks)
		return -EIO;
	r = bm_set(fs, fs->bbmap, fs->sb.bbmap_start, b, 0);
	if (r)
		return r;
	fs->sb.free_blocks++;
	return sync_sb(fs);
}

/* --------------------------------------------------------------- inodos */

static int iget(struct dsofs *fs, uint32_t ino, struct dsofs_inode *in)
{
	if (ino == 0 || ino >= fs->sb.total_inodes)
		return -EIO;
	return rd(fs, (uint64_t)fs->sb.itable_start * BS + (uint64_t)ino * DSOFS_INODE_SIZE,
		  in, DSOFS_INODE_SIZE);
}

static int iput(struct dsofs *fs, uint32_t ino, const struct dsofs_inode *in)
{
	if (ino == 0 || ino >= fs->sb.total_inodes)
		return -EIO;
	return wr(fs, (uint64_t)fs->sb.itable_start * BS + (uint64_t)ino * DSOFS_INODE_SIZE,
		  in, DSOFS_INODE_SIZE);
}

/* ---------------------------------------------- bloques de un fichero */

/* Si *p es 0 y alloc, reserva un bloque. */
static int ensure(struct dsofs *fs, uint32_t *p, int alloc)
{
	if (*p || !alloc)
		return 0;
	return balloc(fs, p);
}

/* Lee la entrada idx del bloque de punteros blk (reservándola si alloc). */
static int slot(struct dsofs *fs, uint32_t blk, uint32_t idx, int alloc, uint32_t *out)
{
	uint32_t p[PTRS], nb;
	int r = rdblk(fs, blk, p);

	if (r)
		return r;
	if (!p[idx] && alloc) {
		r = balloc(fs, &nb);
		if (r)
			return r;
		p[idx] = nb;
		r = wrblk(fs, blk, p);
		if (r)
			return r;
	}
	*out = p[idx];
	return 0;
}

/*
 * Bloque físico del bloque lógico lbn del inodo (0 = hueco si !alloc).
 * Puede modificar *in (punteros nuevos): el llamador debe hacer iput.
 */
static int bmap(struct dsofs *fs, struct dsofs_inode *in, uint32_t lbn, int alloc, uint32_t *out)
{
	uint32_t ind;
	int r;

	*out = 0;
	if (lbn < NDIR) {
		r = ensure(fs, &in->direct[lbn], alloc);
		if (r)
			return r;
		*out = in->direct[lbn];
		return 0;
	}
	lbn -= NDIR;
	if (lbn < PTRS) {
		r = ensure(fs, &in->indirect, alloc);
		if (r || !in->indirect)
			return r;
		return slot(fs, in->indirect, lbn, alloc, out);
	}
	lbn -= PTRS;
	if (lbn < PTRS * PTRS) {
		r = ensure(fs, &in->dindirect, alloc);
		if (r || !in->dindirect)
			return r;
		r = slot(fs, in->dindirect, lbn / PTRS, alloc, &ind);
		if (r || !ind)
			return r;
		return slot(fs, ind, lbn % PTRS, alloc, out);
	}
	return -EFBIG;
}

/*
 * Libera las hojas a partir de la hoja número `from` (relativa al árbol) del
 * árbol de punteros con raíz *p. lvl 1: las entradas son bloques de datos;
 * lvl 2: las entradas son bloques de punteros de nivel 1.
 * Si from == 0 libera también el bloque raíz y pone *p a 0.
 */
static int free_tree(struct dsofs *fs, uint32_t *p, int lvl, uint32_t from)
{
	uint32_t ptrs[PTRS], span = lvl == 1 ? 1 : PTRS, i, first;
	int r;

	if (!*p)
		return 0;
	r = rdblk(fs, *p, ptrs);
	if (r)
		return r;
	for (i = 0; i < PTRS; i++) {
		if (!ptrs[i])
			continue;
		first = i * span;
		if (first + span <= from)
			continue;                      /* entrada que se conserva */
		if (lvl == 1) {
			r = bfree(fs, ptrs[i]);
			ptrs[i] = 0;
		} else {
			r = free_tree(fs, &ptrs[i], 1, first >= from ? 0 : from - first);
		}
		if (r)
			return r;
	}
	if (from == 0) {
		r = bfree(fs, *p);
		*p = 0;
		return r;
	}
	return wrblk(fs, *p, ptrs);
}

/* ------------------------------------------------- lectura y escritura */

static ssize_t iread(struct dsofs *fs, struct dsofs_inode *in, void *buf, size_t size, uint64_t off)
{
	size_t done = 0, n;
	uint32_t pb;
	int r;

	if (off >= in->size)
		return 0;
	if (size > in->size - off)
		size = (size_t)(in->size - off);
	while (done < size) {
		uint64_t pos = off + done;
		uint32_t bo = pos % BS;

		n = BS - bo;
		if (n > size - done)
			n = size - done;
		r = bmap(fs, in, (uint32_t)(pos / BS), 0, &pb);
		if (r)
			return r;
		if (pb) {
			r = rd(fs, (uint64_t)pb * BS + bo, (char *)buf + done, n);
			if (r)
				return r;
		} else {
			memset((char *)buf + done, 0, n);   /* hueco: ceros */
		}
		done += n;
	}
	return (ssize_t)done;
}

static ssize_t iwrite(struct dsofs *fs, uint32_t ino, struct dsofs_inode *in,
		      const void *buf, size_t size, uint64_t off)
{
	size_t done = 0, n;
	uint32_t pb;
	int r = 0;

	if (off + size > DSOFS_MAX_FILE)
		return -EFBIG;
	while (done < size) {
		uint64_t pos = off + done;
		uint32_t bo = pos % BS;

		n = BS - bo;
		if (n > size - done)
			n = size - done;
		r = bmap(fs, in, (uint32_t)(pos / BS), 1, &pb);
		if (!r)
			r = wr(fs, (uint64_t)pb * BS + bo, (const char *)buf + done, n);
		if (r)
			break;
		done += n;
	}
	if (off + done > in->size)
		in->size = off + done;
	if (done)
		in->mtime = in->ctime = now();
	{
		int r2 = iput(fs, ino, in);
		if (r2 && !r)
			r = r2;
	}
	if (r && !done)
		return r;
	return (ssize_t)done;
}

/* Cambia el tamaño de un fichero (libera bloques si se encoge). */
static int itrunc(struct dsofs *fs, uint32_t ino, struct dsofs_inode *in, uint64_t newsize)
{
	int r = 0;

	if (newsize > DSOFS_MAX_FILE)
		return -EFBIG;
	if (newsize < in->size) {
		uint32_t keep = (uint32_t)((newsize + BS - 1) / BS), i, pb;

		for (i = keep; i < NDIR; i++) {
			if (in->direct[i]) {
				r = bfree(fs, in->direct[i]);
				in->direct[i] = 0;
				if (r)
					goto out;
			}
		}
		r = free_tree(fs, &in->indirect, 1, keep > NDIR ? keep - NDIR : 0);
		if (r)
			goto out;
		r = free_tree(fs, &in->dindirect, 2, keep > NDIR + PTRS ? keep - NDIR - PTRS : 0);
		if (r)
			goto out;
		/* Pone a cero el final del último bloque para que crecer luego lea ceros. */
		if (newsize % BS) {
			r = bmap(fs, in, (uint32_t)(newsize / BS), 0, &pb);
			if (r)
				goto out;
			if (pb) {
				uint8_t tail[BS];

				memset(tail, 0, sizeof(tail));
				r = wr(fs, (uint64_t)pb * BS + newsize % BS, tail, BS - newsize % BS);
				if (r)
					goto out;
			}
		}
	}
	in->size = newsize;
	in->mtime = in->ctime = now();
out:
	{
		int r2 = iput(fs, ino, in);
		return r ? r : r2;
	}
}

/* ------------------------------------------------------------ directorios */

static int dir_find(struct dsofs *fs, struct dsofs_inode *d, const char *name, uint32_t *ino)
{
	struct dsofs_dirent e;
	uint64_t off;
	ssize_t r;

	for (off = 0; off < d->size; off += DESZ) {
		r = iread(fs, d, &e, sizeof(e), off);
		if (r < 0)
			return (int)r;
		if (e.ino && !strncmp(e.name, name, sizeof(e.name))) {
			*ino = e.ino;
			return 0;
		}
	}
	return -ENOENT;
}

static int dir_add(struct dsofs *fs, uint32_t dino, struct dsofs_inode *d,
		   const char *name, uint32_t ino)
{
	struct dsofs_dirent e;
	size_t len = strlen(name);
	uint64_t off;
	ssize_t r;

	if (!len)
		return -ENOENT;
	if (len > DSOFS_NAME_MAX)
		return -ENAMETOOLONG;
	for (off = 0; off < d->size; off += DESZ) {      /* primer hueco libre */
		r = iread(fs, d, &e, sizeof(e), off);
		if (r < 0)
			return (int)r;
		if (!e.ino)
			break;
	}
	memset(&e, 0, sizeof(e));
	e.ino = ino;
	memcpy(e.name, name, len);
	r = iwrite(fs, dino, d, &e, sizeof(e), off);
	if (r < 0)
		return (int)r;
	return r == (ssize_t)sizeof(e) ? 0 : -EIO;
}

static int dir_del(struct dsofs *fs, uint32_t dino, struct dsofs_inode *d, const char *name)
{
	struct dsofs_dirent e;
	uint64_t off;
	ssize_t r;

	for (off = 0; off < d->size; off += DESZ) {
		r = iread(fs, d, &e, sizeof(e), off);
		if (r < 0)
			return (int)r;
		if (e.ino && !strncmp(e.name, name, sizeof(e.name))) {
			memset(&e, 0, sizeof(e));
			r = iwrite(fs, dino, d, &e, sizeof(e), off);
			return r < 0 ? (int)r : 0;
		}
	}
	return -ENOENT;
}

/* Cambia a dónde apunta una entrada existente (usado para "..") */
static int dir_retarget(struct dsofs *fs, uint32_t dino, struct dsofs_inode *d,
			const char *name, uint32_t ino)
{
	struct dsofs_dirent e;
	uint64_t off;
	ssize_t r;

	for (off = 0; off < d->size; off += DESZ) {
		r = iread(fs, d, &e, sizeof(e), off);
		if (r < 0)
			return (int)r;
		if (e.ino && !strncmp(e.name, name, sizeof(e.name))) {
			e.ino = ino;
			r = iwrite(fs, dino, d, &e, sizeof(e), off);
			return r < 0 ? (int)r : 0;
		}
	}
	return -ENOENT;
}

static int dir_is_empty(struct dsofs *fs, struct dsofs_inode *d)
{
	struct dsofs_dirent e;
	uint64_t off;
	ssize_t r;

	for (off = 0; off < d->size; off += DESZ) {
		r = iread(fs, d, &e, sizeof(e), off);
		if (r < 0)
			return (int)r;
		if (e.ino && strcmp(e.name, ".") && strcmp(e.name, ".."))
			return 0;
	}
	return 1;
}

/* ------------------------------------------------------- resolver rutas */

static int resolve(struct dsofs *fs, const char *path, uint32_t *out)
{
	uint32_t cur = DSOFS_ROOT_INO, next;
	struct dsofs_inode in;
	char name[DSOFS_NAME_MAX + 2];
	const char *p = path;
	int r;

	if (!path || path[0] != '/')
		return -EINVAL;
	for (;;) {
		size_t len;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		len = strcspn(p, "/");
		if (len > DSOFS_NAME_MAX)
			return -ENAMETOOLONG;
		memcpy(name, p, len);
		name[len] = 0;
		p += len;
		r = iget(fs, cur, &in);
		if (r)
			return r;
		if (!S_ISDIR(in.mode))
			return -ENOTDIR;
		r = dir_find(fs, &in, name, &next);
		if (r)
			return r;
		cur = next;
	}
	*out = cur;
	return 0;
}

/* Separa path en (inodo del directorio padre, último componente). */
static int resolve_parent(struct dsofs *fs, const char *path, uint32_t *parent, char *name)
{
	char buf[4096];
	size_t len;
	char *slash;
	int r;
	struct dsofs_inode in;

	if (!path || path[0] != '/' || strlen(path) >= sizeof(buf))
		return -EINVAL;
	strcpy(buf, path);
	len = strlen(buf);
	while (len > 1 && buf[len - 1] == '/')
		buf[--len] = 0;
	if (!strcmp(buf, "/"))
		return -EINVAL;
	slash = strrchr(buf, '/');
	if (strlen(slash + 1) > DSOFS_NAME_MAX)
		return -ENAMETOOLONG;
	strcpy(name, slash + 1);
	if (slash == buf)
		slash[1] = 0;
	else
		*slash = 0;
	r = resolve(fs, buf, parent);
	if (r)
		return r;
	r = iget(fs, *parent, &in);
	if (r)
		return r;
	return S_ISDIR(in.mode) ? 0 : -ENOTDIR;
}

static int bad_name(const char *n)
{
	return !strcmp(n, ".") || !strcmp(n, "..");
}

/* ------------------------------------------------------ crear / borrar */

/* Reserva un inodo nuevo y lo escribe en disco. */
static int new_inode(struct dsofs *fs, mode_t mode, uid_t uid, gid_t gid,
		     uint32_t nlink, uint32_t *ino, struct dsofs_inode *in)
{
	int r = ialloc(fs, ino);

	if (r)
		return r;
	memset(in, 0, sizeof(*in));
	in->mode = mode;
	in->uid = uid;
	in->gid = gid;
	in->nlink = nlink;
	in->atime = in->mtime = in->ctime = now();
	r = iput(fs, *ino, in);
	if (r)
		ifree(fs, *ino);
	return r;
}

static int drop_inode(struct dsofs *fs, uint32_t ino, struct dsofs_inode *in)
{
	int r = itrunc(fs, ino, in, 0);

	if (r)
		return r;
	memset(in, 0, sizeof(*in));
	iput(fs, ino, in);
	return ifree(fs, ino);
}

static int do_unlink(struct dsofs *fs, uint32_t pino, const char *name)
{
	struct dsofs_inode p, n;
	uint32_t ino;
	int r;

	if (bad_name(name))
		return -EINVAL;
	r = iget(fs, pino, &p);
	if (r)
		return r;
	r = dir_find(fs, &p, name, &ino);
	if (r)
		return r;
	r = iget(fs, ino, &n);
	if (r)
		return r;
	if (S_ISDIR(n.mode))
		return -EISDIR;
	r = dir_del(fs, pino, &p, name);
	if (r)
		return r;
	if (n.nlink > 1) {
		n.nlink--;
		n.ctime = now();
		return iput(fs, ino, &n);
	}
	return drop_inode(fs, ino, &n);
}

static int do_rmdir(struct dsofs *fs, uint32_t pino, const char *name)
{
	struct dsofs_inode p, n;
	uint32_t ino;
	int r;

	if (bad_name(name))
		return -EINVAL;
	r = iget(fs, pino, &p);
	if (r)
		return r;
	r = dir_find(fs, &p, name, &ino);
	if (r)
		return r;
	r = iget(fs, ino, &n);
	if (r)
		return r;
	if (!S_ISDIR(n.mode))
		return -ENOTDIR;
	r = dir_is_empty(fs, &n);
	if (r < 0)
		return r;
	if (!r)
		return -ENOTEMPTY;
	r = dir_del(fs, pino, &p, name);
	if (r)
		return r;
	if (p.nlink > 2)
		p.nlink--;
	p.ctime = p.mtime = now();
	r = iput(fs, pino, &p);
	if (r)
		return r;
	return drop_inode(fs, ino, &n);
}

/* Crea un nodo nuevo (fichero o enlace simbólico) en el directorio de path. */
static int make_node(struct dsofs *fs, const char *path, mode_t mode, uid_t uid, gid_t gid,
		     const char *target)
{
	struct dsofs_inode p, n;
	char name[DSOFS_NAME_MAX + 2];
	uint32_t pino, ino, dummy;
	int r;

	r = resolve_parent(fs, path, &pino, name);
	if (r)
		return r;
	if (bad_name(name))
		return -EEXIST;
	r = iget(fs, pino, &p);
	if (r)
		return r;
	if (dir_find(fs, &p, name, &dummy) == 0)
		return -EEXIST;
	r = new_inode(fs, mode, uid, gid, 1, &ino, &n);
	if (r)
		return r;
	if (target) {
		ssize_t w = iwrite(fs, ino, &n, target, strlen(target), 0);

		r = w < 0 ? (int)w : (w == (ssize_t)strlen(target) ? 0 : -ENOSPC);
		if (r)
			goto undo;
	}
	r = dir_add(fs, pino, &p, name, ino);
	if (r)
		goto undo;
	return 0;
undo:
	drop_inode(fs, ino, &n);
	return r;
}

/* --------------------------------------------------- API pública (con lock) */

#define LOCK(fs)   pthread_mutex_lock(&(fs)->lock)
#define UNLOCK(fs) pthread_mutex_unlock(&(fs)->lock)

int dsofs_getattr(struct dsofs *fs, const char *path, struct stat *st)
{
	struct dsofs_inode in;
	uint32_t ino;
	int r;

	LOCK(fs);
	r = resolve(fs, path, &ino);
	if (!r)
		r = iget(fs, ino, &in);
	if (!r) {
		memset(st, 0, sizeof(*st));
		st->st_ino = ino;
		st->st_mode = in.mode;
		st->st_nlink = in.nlink;
		st->st_uid = in.uid;
		st->st_gid = in.gid;
		st->st_size = (off_t)in.size;
		st->st_blksize = BS;
		st->st_blocks = (blkcnt_t)((in.size + BS - 1) / BS) * (BS / 512);
		st->st_atime = (time_t)in.atime;
		st->st_mtime = (time_t)in.mtime;
		st->st_ctime = (time_t)in.ctime;
	}
	UNLOCK(fs);
	return r;
}

int dsofs_readdir(struct dsofs *fs, const char *path,
		  int (*fill)(void *ctx, const char *name), void *ctx)
{
	struct dsofs_inode in;
	struct dsofs_dirent e;
	uint32_t ino;
	uint64_t off;
	ssize_t n;
	int r;

	LOCK(fs);
	r = resolve(fs, path, &ino);
	if (!r)
		r = iget(fs, ino, &in);
	if (!r && !S_ISDIR(in.mode))
		r = -ENOTDIR;
	for (off = 0; !r && off < in.size; off += DESZ) {
		n = iread(fs, &in, &e, sizeof(e), off);
		if (n < 0) {
			r = (int)n;
			break;
		}
		if (e.ino && fill(ctx, e.name))
			break;
	}
	UNLOCK(fs);
	return r;
}

int dsofs_create(struct dsofs *fs, const char *path, mode_t mode, uid_t uid, gid_t gid)
{
	int r;

	LOCK(fs);
	r = make_node(fs, path, S_IFREG | (mode & 07777), uid, gid, NULL);
	UNLOCK(fs);
	return r;
}

int dsofs_symlink(struct dsofs *fs, const char *target, const char *path, uid_t uid, gid_t gid)
{
	int r;

	if (!*target || strlen(target) >= 4096)
		return -EINVAL;
	LOCK(fs);
	r = make_node(fs, path, S_IFLNK | 0777, uid, gid, target);
	UNLOCK(fs);
	return r;
}

int dsofs_mkdir(struct dsofs *fs, const char *path, mode_t mode, uid_t uid, gid_t gid)
{
	struct dsofs_inode p, n;
	char name[DSOFS_NAME_MAX + 2];
	uint32_t pino, ino, dummy;
	int r;

	LOCK(fs);
	r = resolve_parent(fs, path, &pino, name);
	if (r)
		goto out;
	if (bad_name(name)) {
		r = -EEXIST;
		goto out;
	}
	r = iget(fs, pino, &p);
	if (r)
		goto out;
	if (dir_find(fs, &p, name, &dummy) == 0) {
		r = -EEXIST;
		goto out;
	}
	r = new_inode(fs, S_IFDIR | (mode & 07777), uid, gid, 2, &ino, &n);
	if (r)
		goto out;
	r = dir_add(fs, ino, &n, ".", ino);
	if (!r)
		r = dir_add(fs, ino, &n, "..", pino);
	if (!r)
		r = dir_add(fs, pino, &p, name, ino);
	if (r) {
		drop_inode(fs, ino, &n);
		goto out;
	}
	p.nlink++;                       /* el ".." del hijo apunta al padre */
	r = iput(fs, pino, &p);
out:
	UNLOCK(fs);
	return r;
}

int dsofs_unlink(struct dsofs *fs, const char *path)
{
	char name[DSOFS_NAME_MAX + 2];
	uint32_t pino;
	int r;

	LOCK(fs);
	r = resolve_parent(fs, path, &pino, name);
	if (!r)
		r = do_unlink(fs, pino, name);
	UNLOCK(fs);
	return r;
}

int dsofs_rmdir(struct dsofs *fs, const char *path)
{
	char name[DSOFS_NAME_MAX + 2];
	uint32_t pino;
	int r;

	LOCK(fs);
	r = resolve_parent(fs, path, &pino, name);
	if (!r)
		r = do_rmdir(fs, pino, name);
	UNLOCK(fs);
	return r;
}

int dsofs_link(struct dsofs *fs, const char *from, const char *to)
{
	struct dsofs_inode p, x;
	char name[DSOFS_NAME_MAX + 2];
	uint32_t xino, pino, dummy;
	int r;

	LOCK(fs);
	r = resolve(fs, from, &xino);
	if (r)
		goto out;
	r = iget(fs, xino, &x);
	if (r)
		goto out;
	if (S_ISDIR(x.mode)) {
		r = -EPERM;
		goto out;
	}
	r = resolve_parent(fs, to, &pino, name);
	if (r)
		goto out;
	r = iget(fs, pino, &p);
	if (r)
		goto out;
	if (bad_name(name) || dir_find(fs, &p, name, &dummy) == 0) {
		r = -EEXIST;
		goto out;
	}
	r = dir_add(fs, pino, &p, name, xino);
	if (r)
		goto out;
	x.nlink++;
	x.ctime = now();
	r = iput(fs, xino, &x);
out:
	UNLOCK(fs);
	return r;
}

int dsofs_rename(struct dsofs *fs, const char *from, const char *to)
{
	struct dsofs_inode pa, pb_, x, t, *pbp;
	char n1[DSOFS_NAME_MAX + 2], n2[DSOFS_NAME_MAX + 2];
	uint32_t p1, p2, xino, tino, cur;
	int r, isdir, texists;

	LOCK(fs);
	r = resolve_parent(fs, from, &p1, n1);
	if (!r)
		r = resolve_parent(fs, to, &p2, n2);
	if (r)
		goto out;
	if (bad_name(n1) || bad_name(n2)) {
		r = -EINVAL;
		goto out;
	}
	r = iget(fs, p1, &pa);
	if (!r)
		r = dir_find(fs, &pa, n1, &xino);
	if (!r)
		r = iget(fs, xino, &x);
	if (r)
		goto out;
	isdir = S_ISDIR(x.mode);

	r = iget(fs, p2, &pb_);
	if (r)
		goto out;
	texists = dir_find(fs, &pb_, n2, &tino) == 0;
	if (texists) {
		if (tino == xino)
			goto out;                 /* mismo inodo: no hacer nada */
		r = iget(fs, tino, &t);
		if (r)
			goto out;
		if (isdir && !S_ISDIR(t.mode)) {
			r = -ENOTDIR;
			goto out;
		}
		if (!isdir && S_ISDIR(t.mode)) {
			r = -EISDIR;
			goto out;
		}
		if (isdir) {
			r = dir_is_empty(fs, &t);
			if (r < 0)
				goto out;
			if (!r) {
				r = -ENOTEMPTY;
				goto out;
			}
		}
	}
	if (isdir) {                              /* no mover un directorio dentro de sí mismo */
		cur = p2;
		for (;;) {
			struct dsofs_inode c;

			if (cur == xino) {
				r = -EINVAL;
				goto out;
			}
			if (cur == DSOFS_ROOT_INO)
				break;
			r = iget(fs, cur, &c);
			if (!r)
				r = dir_find(fs, &c, "..", &cur);
			if (r)
				goto out;
		}
	}
	if (texists) {
		r = isdir ? do_rmdir(fs, p2, n2) : do_unlink(fs, p2, n2);
		if (r)
			goto out;
	}
	/* Los padres pudieron cambiar al borrar el destino: se vuelven a leer. */
	r = iget(fs, p1, &pa);
	if (r)
		goto out;
	if (p1 == p2) {
		pbp = &pa;
	} else {
		r = iget(fs, p2, &pb_);
		if (r)
			goto out;
		pbp = &pb_;
	}
	r = dir_add(fs, p2, pbp, n2, xino);
	if (!r)
		r = dir_del(fs, p1, &pa, n1);
	if (r)
		goto out;
	if (isdir && p1 != p2) {
		r = iget(fs, xino, &x);
		if (!r)
			r = dir_retarget(fs, xino, &x, "..", p2);
		if (r)
			goto out;
		pa.nlink--;
		pbp->nlink++;
		r = iput(fs, p1, &pa);
		if (!r)
			r = iput(fs, p2, pbp);
		if (r)
			goto out;
	}
	r = iget(fs, xino, &x);
	if (!r) {
		x.ctime = now();
		r = iput(fs, xino, &x);
	}
out:
	UNLOCK(fs);
	return r;
}

int dsofs_readlink(struct dsofs *fs, const char *path, char *buf, size_t size)
{
	struct dsofs_inode in;
	uint32_t ino;
	ssize_t n = 0;
	int r;

	LOCK(fs);
	r = resolve(fs, path, &ino);
	if (!r)
		r = iget(fs, ino, &in);
	if (!r && !S_ISLNK(in.mode))
		r = -EINVAL;
	if (!r && size) {
		n = iread(fs, &in, buf, size - 1, 0);
		if (n < 0)
			r = (int)n;
		else
			buf[n] = 0;
	}
	UNLOCK(fs);
	return r;
}

ssize_t dsofs_read(struct dsofs *fs, const char *path, char *buf, size_t size, off_t off)
{
	struct dsofs_inode in;
	uint32_t ino;
	ssize_t r;

	LOCK(fs);
	r = resolve(fs, path, &ino);
	if (!r)
		r = iget(fs, ino, &in);
	if (!r && S_ISDIR(in.mode))
		r = -EISDIR;
	if (!r && off >= 0)
		r = iread(fs, &in, buf, size, (uint64_t)off);
	else if (!r)
		r = -EINVAL;
	UNLOCK(fs);
	return r;
}

ssize_t dsofs_write(struct dsofs *fs, const char *path, const char *buf, size_t size, off_t off)
{
	struct dsofs_inode in;
	uint32_t ino;
	ssize_t r;

	LOCK(fs);
	r = resolve(fs, path, &ino);
	if (!r)
		r = iget(fs, ino, &in);
	if (!r && S_ISDIR(in.mode))
		r = -EISDIR;
	if (!r && off >= 0)
		r = iwrite(fs, ino, &in, buf, size, (uint64_t)off);
	else if (!r)
		r = -EINVAL;
	UNLOCK(fs);
	return r;
}

int dsofs_truncate(struct dsofs *fs, const char *path, off_t size)
{
	struct dsofs_inode in;
	uint32_t ino;
	int r;

	if (size < 0)
		return -EINVAL;
	LOCK(fs);
	r = resolve(fs, path, &ino);
	if (!r)
		r = iget(fs, ino, &in);
	if (!r && S_ISDIR(in.mode))
		r = -EISDIR;
	if (!r)
		r = itrunc(fs, ino, &in, (uint64_t)size);
	UNLOCK(fs);
	return r;
}

static int modify(struct dsofs *fs, const char *path,
		  void (*fn)(struct dsofs_inode *, uint64_t, uint64_t, uint64_t),
		  uint64_t a, uint64_t b, uint64_t c)
{
	struct dsofs_inode in;
	uint32_t ino;
	int r;

	LOCK(fs);
	r = resolve(fs, path, &ino);
	if (!r)
		r = iget(fs, ino, &in);
	if (!r) {
		fn(&in, a, b, c);
		r = iput(fs, ino, &in);
	}
	UNLOCK(fs);
	return r;
}

static void f_chmod(struct dsofs_inode *in, uint64_t m, uint64_t b, uint64_t c)
{
	(void)b; (void)c;
	in->mode = (in->mode & S_IFMT) | ((uint32_t)m & 07777);
	in->ctime = now();
}

static void f_chown(struct dsofs_inode *in, uint64_t u, uint64_t g, uint64_t c)
{
	(void)c;
	if ((uint32_t)u != (uint32_t)-1)
		in->uid = (uint32_t)u;
	if ((uint32_t)g != (uint32_t)-1)
		in->gid = (uint32_t)g;
	in->ctime = now();
}

static void f_utimens(struct dsofs_inode *in, uint64_t at, uint64_t mt, uint64_t c)
{
	(void)c;
	in->atime = at;
	in->mtime = mt;
	in->ctime = now();
}

int dsofs_chmod(struct dsofs *fs, const char *path, mode_t mode)
{
	return modify(fs, path, f_chmod, mode, 0, 0);
}

int dsofs_chown(struct dsofs *fs, const char *path, uid_t uid, gid_t gid)
{
	return modify(fs, path, f_chown, (uint32_t)uid, (uint32_t)gid, 0);
}

int dsofs_utimens(struct dsofs *fs, const char *path, time_t atime, time_t mtime)
{
	return modify(fs, path, f_utimens, (uint64_t)atime, (uint64_t)mtime, 0);
}

int dsofs_statfs(struct dsofs *fs, struct statvfs *sv)
{
	LOCK(fs);
	memset(sv, 0, sizeof(*sv));
	sv->f_bsize = sv->f_frsize = BS;
	sv->f_blocks = fs->sb.total_blocks;
	sv->f_bfree = sv->f_bavail = fs->sb.free_blocks;
	sv->f_files = fs->sb.total_inodes - 1;
	sv->f_ffree = sv->f_favail = fs->sb.free_inodes;
	sv->f_namemax = DSOFS_NAME_MAX;
	UNLOCK(fs);
	return 0;
}

int dsofs_sync(struct dsofs *fs)
{
	int r;

	LOCK(fs);
	r = fsync(fs->fd) ? -errno : 0;
	UNLOCK(fs);
	return r;
}

/* ------------------------------------------------- mkfs / open / close */

static uint32_t ceil_div(uint64_t a, uint64_t b)
{
	return (uint32_t)((a + b - 1) / b);
}

int dsofs_mkfs(const char *image, uint64_t size_bytes, uint32_t ninodes)
{
	struct dsofs fs;
	struct dsofs_super *sb = &fs.sb;
	struct dsofs_inode root;
	uint32_t total = (uint32_t)(size_bytes / BS), b, rino;
	uint8_t *ib, *bb;
	int fd, r;

	if (total < 32)
		return -EINVAL;
	if (!ninodes)
		ninodes = total / 4;
	if (ninodes < 16)
		ninodes = 16;

	memset(&fs, 0, sizeof(fs));
	memcpy(sb->magic, DSOFS_MAGIC, 8);
	sb->block_size = BS;
	sb->total_blocks = total;
	sb->total_inodes = ninodes;
	sb->root_inode = DSOFS_ROOT_INO;
	sb->ibmap_start = 1;
	sb->ibmap_blocks = ceil_div(ninodes, BS * 8);
	sb->bbmap_start = sb->ibmap_start + sb->ibmap_blocks;
	sb->bbmap_blocks = ceil_div(total, BS * 8);
	sb->itable_start = sb->bbmap_start + sb->bbmap_blocks;
	sb->itable_blocks = ceil_div((uint64_t)ninodes * DSOFS_INODE_SIZE, BS);
	sb->data_start = sb->itable_start + sb->itable_blocks;
	if (sb->data_start + 2 >= total)
		return -ENOSPC;
	sb->free_blocks = total - sb->data_start;
	sb->free_inodes = ninodes - 1;                  /* el inodo 0 no se usa */

	fd = open(image, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -errno;
	if (ftruncate(fd, (off_t)total * BS)) {
		r = -errno;
		close(fd);
		return r;
	}
	ib = calloc(sb->ibmap_blocks, BS);
	bb = calloc(sb->bbmap_blocks, BS);
	if (!ib || !bb) {
		free(ib);
		free(bb);
		close(fd);
		return -ENOMEM;
	}
	ib[0] |= 1;                                     /* inodo 0 reservado */
	for (b = 0; b < sb->data_start; b++)
		bb[b >> 3] |= (uint8_t)(1u << (b & 7)); /* metadatos en uso */

	fs.fd = fd;
	fs.ibmap = ib;
	fs.bbmap = bb;
	pthread_mutex_init(&fs.lock, NULL);
	r = sync_sb(&fs);
	if (!r)
		r = wr(&fs, (uint64_t)sb->ibmap_start * BS, ib, (size_t)sb->ibmap_blocks * BS);
	if (!r)
		r = wr(&fs, (uint64_t)sb->bbmap_start * BS, bb, (size_t)sb->bbmap_blocks * BS);
	if (!r) {                                       /* directorio raíz */
		r = new_inode(&fs, S_IFDIR | 0755, getuid(), getgid(), 2, &rino, &root);
		if (!r && rino != DSOFS_ROOT_INO)
			r = -EIO;
		if (!r)
			r = dir_add(&fs, rino, &root, ".", rino);
		if (!r)
			r = dir_add(&fs, rino, &root, "..", rino);
	}
	fsync(fd);
	close(fd);
	free(ib);
	free(bb);
	return r;
}

int dsofs_open(struct dsofs *fs, const char *image)
{
	struct dsofs_super *sb = &fs->sb;
	struct stat st;
	int r;

	memset(fs, 0, sizeof(*fs));
	fs->fd = open(image, O_RDWR);
	if (fs->fd < 0)
		return -errno;
	r = rd(fs, 0, sb, sizeof(*sb));
	if (r)
		goto fail;
	if (memcmp(sb->magic, DSOFS_MAGIC, 8) || sb->block_size != BS ||
	    sb->root_inode != DSOFS_ROOT_INO || sb->data_start >= sb->total_blocks ||
	    sb->total_inodes < 2 || fstat(fs->fd, &st) ||
	    (uint64_t)st.st_size < (uint64_t)sb->total_blocks * BS) {
		r = -EINVAL;
		goto fail;
	}
	fs->ibmap = malloc((size_t)sb->ibmap_blocks * BS);
	fs->bbmap = malloc((size_t)sb->bbmap_blocks * BS);
	if (!fs->ibmap || !fs->bbmap) {
		r = -ENOMEM;
		goto fail;
	}
	r = rd(fs, (uint64_t)sb->ibmap_start * BS, fs->ibmap, (size_t)sb->ibmap_blocks * BS);
	if (!r)
		r = rd(fs, (uint64_t)sb->bbmap_start * BS, fs->bbmap, (size_t)sb->bbmap_blocks * BS);
	if (r)
		goto fail;
	pthread_mutex_init(&fs->lock, NULL);
	return 0;
fail:
	free(fs->ibmap);
	free(fs->bbmap);
	close(fs->fd);
	fs->ibmap = fs->bbmap = NULL;
	return r;
}

void dsofs_close(struct dsofs *fs)
{
	if (fs->fd > 0) {
		fsync(fs->fd);
		close(fs->fd);
	}
	free(fs->ibmap);
	free(fs->bbmap);
	pthread_mutex_destroy(&fs->lock);
	memset(fs, 0, sizeof(*fs));
}

/* -------------------------------------------------- comprobación (tests) */

struct chk {
	uint8_t *iseen, *bseen;
	uint32_t *dirsub;
	int errs;
};

static void mark_block(struct dsofs *fs, struct chk *c, uint32_t b)
{
	if (b < fs->sb.data_start || b >= fs->sb.total_blocks || c->bseen[b]++)
		c->errs++;              /* fuera de rango o asignado dos veces */
}

static void walk(struct dsofs *fs, struct chk *c, uint32_t ino)
{
	struct dsofs_inode in;
	struct dsofs_dirent e;
	uint32_t i, j, ind[PTRS];
	uint64_t off;

	if (iget(fs, ino, &in)) {
		c->errs++;
		return;
	}
	if (c->iseen[ino]++)
		return;                 /* ya visitado (enlace duro) */
	for (i = 0; i < NDIR; i++)
		if (in.direct[i])
			mark_block(fs, c, in.direct[i]);
	if (in.indirect) {
		mark_block(fs, c, in.indirect);
		if (rdblk(fs, in.indirect, ind))
			c->errs++;
		else
			for (i = 0; i < PTRS; i++)
				if (ind[i])
					mark_block(fs, c, ind[i]);
	}
	if (in.dindirect) {
		uint32_t top[PTRS];

		mark_block(fs, c, in.dindirect);
		if (rdblk(fs, in.dindirect, top)) {
			c->errs++;
		} else {
			for (i = 0; i < PTRS; i++) {
				if (!top[i])
					continue;
				mark_block(fs, c, top[i]);
				if (rdblk(fs, top[i], ind)) {
					c->errs++;
					continue;
				}
				for (j = 0; j < PTRS; j++)
					if (ind[j])
						mark_block(fs, c, ind[j]);
			}
		}
	}
	if (!S_ISDIR(in.mode))
		return;
	for (off = 0; off < in.size; off += DESZ) {
		if (iread(fs, &in, &e, sizeof(e), off) < 0) {
			c->errs++;
			return;
		}
		if (!e.ino || !strcmp(e.name, ".") || !strcmp(e.name, ".."))
			continue;
		{
			struct dsofs_inode ch;

			if (iget(fs, e.ino, &ch)) {
				c->errs++;
				continue;
			}
			if (S_ISDIR(ch.mode))
				c->dirsub[ino]++;
		}
		walk(fs, c, e.ino);
	}
}

/* Cuenta las referencias de cada inodo no directorio recorriendo todos los dirs. */
static void count_refs(struct dsofs *fs, uint32_t ino, uint32_t *refs, uint8_t *vis)
{
	struct dsofs_inode in;
	struct dsofs_dirent e;
	uint64_t off;

	if (iget(fs, ino, &in) || !S_ISDIR(in.mode) || vis[ino]++)
		return;
	for (off = 0; off < in.size; off += DESZ) {
		struct dsofs_inode ch;

		if (iread(fs, &in, &e, sizeof(e), off) < 0)
			return;
		if (!e.ino || !strcmp(e.name, ".") || !strcmp(e.name, ".."))
			continue;
		if (iget(fs, e.ino, &ch))
			continue;
		refs[e.ino]++;
		if (S_ISDIR(ch.mode))
			count_refs(fs, e.ino, refs, vis);
	}
}

int dsofs_check(struct dsofs *fs)
{
	struct chk c;
	struct dsofs_inode in;
	uint32_t i, used_i = 0, used_b = 0, *refs;
	uint8_t *vis;
	int errs;

	LOCK(fs);
	memset(&c, 0, sizeof(c));
	c.iseen = calloc(fs->sb.total_inodes, 1);
	c.bseen = calloc(fs->sb.total_blocks, 1);
	c.dirsub = calloc(fs->sb.total_inodes, sizeof(uint32_t));
	refs = calloc(fs->sb.total_inodes, sizeof(uint32_t));
	vis = calloc(fs->sb.total_inodes, 1);
	walk(fs, &c, DSOFS_ROOT_INO);
	refs[DSOFS_ROOT_INO] = 1;
	count_refs(fs, DSOFS_ROOT_INO, refs, vis);

	for (i = 0; i < fs->sb.total_inodes; i++) {
		int expected = i == 0 || c.iseen[i];

		if (bm_get(fs->ibmap, i) != expected)
			c.errs++;
		used_i += bm_get(fs->ibmap, i);
		if (i && c.iseen[i]) {
			if (iget(fs, i, &in)) {
				c.errs++;
				continue;
			}
			if (S_ISDIR(in.mode)) {
				if (in.nlink != 2 + c.dirsub[i])
					c.errs++;
			} else if (in.nlink != refs[i]) {
				c.errs++;
			}
		}
	}
	for (i = 0; i < fs->sb.total_blocks; i++) {
		int expected = i < fs->sb.data_start || c.bseen[i];

		if (bm_get(fs->bbmap, i) != expected)
			c.errs++;
		used_b += bm_get(fs->bbmap, i);
	}
	if (fs->sb.free_inodes != fs->sb.total_inodes - used_i ||
	    fs->sb.free_blocks != fs->sb.total_blocks - used_b)
		c.errs++;
	errs = c.errs;
	free(c.iseen);
	free(c.bseen);
	free(c.dirsub);
	free(refs);
	free(vis);
	UNLOCK(fs);
	return errs;
}
