/* Pruebas del núcleo DSOFS sin FUSE. Uso: ./test_core */
#define _GNU_SOURCE
#include "dsofs.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FALLO línea %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define OK(x) CHECK((x) == 0)
#define ERR(x, e) CHECK((x) == -(e))

static int names(void *ctx, const char *n) { strcat((char *)ctx, n); strcat((char *)ctx, ","); return 0; }

static void pattern(unsigned char *b, size_t n, unsigned seed)
{ for (size_t i = 0; i < n; i++) b[i] = (unsigned char)((i * 31 + seed + (i >> 8)) & 0xff); }

int main(void)
{
	const char *img = "/tmp/test_dsofs.img";
	struct dsofs fs; struct stat st; struct statvfs sv; char list[512];
	uid_t u = getuid(); gid_t g = getgid();

	OK(dsofs_mkfs(img, 8u << 20, 0));
	OK(dsofs_open(&fs, img));
	OK(dsofs_check(&fs));
	dsofs_statfs(&fs, &sv);
	unsigned long free0 = sv.f_bfree, ifree0 = sv.f_ffree;

	/* crear, escribir, leer */
	OK(dsofs_create(&fs, "/hola.txt", 0644, u, g));
	ERR(dsofs_create(&fs, "/hola.txt", 0644, u, g), EEXIST);
	CHECK(dsofs_write(&fs, "/hola.txt", "Hola mundo", 10, 0) == 10);
	char buf[64] = {0};
	CHECK(dsofs_read(&fs, "/hola.txt", buf, 63, 0) == 10 && !strcmp(buf, "Hola mundo"));
	CHECK(dsofs_read(&fs, "/hola.txt", buf, 4, 5) == 4 && !memcmp(buf, "mund", 4));
	CHECK(dsofs_read(&fs, "/hola.txt", buf, 4, 100) == 0);
	OK(dsofs_getattr(&fs, "/hola.txt", &st)); CHECK(st.st_size == 10 && S_ISREG(st.st_mode) && st.st_nlink == 1);
	ERR(dsofs_getattr(&fs, "/nada", &st), ENOENT);
	ERR(dsofs_getattr(&fs, "/hola.txt/x", &st), ENOTDIR);

	/* ficheros grandes: directos, indirecto y doble indirecto */
	size_t sizes[] = { 1023, 1024, 1025, 10 * 1024, 11 * 1024 + 5, 270 * 1024, 300 * 1024 + 7, 2u << 20 };
	for (unsigned k = 0; k < sizeof(sizes) / sizeof(*sizes); k++) {
		char p[32]; sprintf(p, "/big%u", k);
		unsigned char *w = malloc(sizes[k]), *rb = malloc(sizes[k]);
		pattern(w, sizes[k], k);
		OK(dsofs_create(&fs, p, 0600, u, g));
		CHECK(dsofs_write(&fs, p, (char *)w, sizes[k], 0) == (ssize_t)sizes[k]);
		CHECK(dsofs_read(&fs, p, (char *)rb, sizes[k], 0) == (ssize_t)sizes[k]);
		CHECK(!memcmp(w, rb, sizes[k]));
		free(w); free(rb);
	}
	OK(dsofs_check(&fs));

	/* persistencia: cerrar y reabrir */
	dsofs_close(&fs);
	OK(dsofs_open(&fs, img));
	{ size_t n = 2u << 20; unsigned char *w = malloc(n), *rb = malloc(n); pattern(w, n, 7);
	  CHECK(dsofs_read(&fs, "/big7", (char *)rb, n, 0) == (ssize_t)n && !memcmp(w, rb, n)); free(w); free(rb); }
	CHECK(dsofs_read(&fs, "/hola.txt", buf, 63, 0) == 10);
	OK(dsofs_check(&fs));

	/* huecos y truncate */
	OK(dsofs_create(&fs, "/hueco", 0644, u, g));
	CHECK(dsofs_write(&fs, "/hueco", "X", 1, 500000) == 1);
	{ unsigned char z[100]; memset(z, 9, 100); CHECK(dsofs_read(&fs, "/hueco", (char *)z, 100, 1000) == 100);
	  for (int i = 0; i < 100; i++) CHECK(z[i] == 0); }
	OK(dsofs_truncate(&fs, "/hueco", 10));
	OK(dsofs_truncate(&fs, "/hueco", 3000));
	{ unsigned char z[3000]; memset(z, 9, sizeof z); CHECK(dsofs_read(&fs, "/hueco", (char *)z, 3000, 0) == 3000);
	  for (int i = 0; i < 3000; i++) CHECK(z[i] == 0); }
	OK(dsofs_truncate(&fs, "/big7", 5000));
	OK(dsofs_getattr(&fs, "/big7", &st)); CHECK(st.st_size == 5000);
	OK(dsofs_check(&fs));

	/* directorios */
	OK(dsofs_mkdir(&fs, "/a", 0755, u, g));
	OK(dsofs_mkdir(&fs, "/a/b", 0755, u, g));
	ERR(dsofs_mkdir(&fs, "/a", 0755, u, g), EEXIST);
	ERR(dsofs_mkdir(&fs, "/x/y", 0755, u, g), ENOENT);
	OK(dsofs_getattr(&fs, "/a", &st)); CHECK(S_ISDIR(st.st_mode) && st.st_nlink == 3);
	OK(dsofs_create(&fs, "/a/b/f", 0644, u, g));
	CHECK(dsofs_write(&fs, "/a/b/f", "dentro", 6, 0) == 6);
	list[0] = 0; OK(dsofs_readdir(&fs, "/a", names, list)); CHECK(!strcmp(list, ".,..,b,"));
	ERR(dsofs_rmdir(&fs, "/a"), ENOTEMPTY);
	ERR(dsofs_unlink(&fs, "/a"), EISDIR);
	ERR(dsofs_rmdir(&fs, "/hola.txt"), ENOTDIR);
	OK(dsofs_check(&fs));

	/* renombrar */
	OK(dsofs_rename(&fs, "/hola.txt", "/adios.txt"));
	ERR(dsofs_getattr(&fs, "/hola.txt", &st), ENOENT);
	CHECK(dsofs_read(&fs, "/adios.txt", buf, 63, 0) == 10);
	OK(dsofs_rename(&fs, "/adios.txt", "/a/b/mov.txt"));
	OK(dsofs_rename(&fs, "/a/b", "/b2"));                 /* mover directorio */
	CHECK(dsofs_read(&fs, "/b2/f", buf, 63, 0) == 6);
	OK(dsofs_getattr(&fs, "/a", &st)); CHECK(st.st_nlink == 2);
	OK(dsofs_getattr(&fs, "/", &st)); CHECK(st.st_nlink == 4);
	ERR(dsofs_rename(&fs, "/a", "/a/dentro"), EINVAL);
	OK(dsofs_mkdir(&fs, "/a/c", 0755, u, g));
	OK(dsofs_rename(&fs, "/b2", "/a/c/b3"));       /* mover dir a otro padre */
	OK(dsofs_check(&fs));
	/* reemplazo de destino */
	OK(dsofs_create(&fs, "/r1", 0644, u, g)); OK(dsofs_create(&fs, "/r2", 0644, u, g));
	CHECK(dsofs_write(&fs, "/r1", "uno", 3, 0) == 3);
	OK(dsofs_rename(&fs, "/r1", "/r2"));
	CHECK(dsofs_read(&fs, "/r2", buf, 63, 0) == 3 && !memcmp(buf, "uno", 3));
	ERR(dsofs_rename(&fs, "/r2", "/a"), EISDIR);
	ERR(dsofs_rename(&fs, "/a", "/r2"), ENOTDIR);
	OK(dsofs_check(&fs));

	/* enlaces duros y simbólicos */
	OK(dsofs_link(&fs, "/r2", "/r2_link"));
	OK(dsofs_getattr(&fs, "/r2", &st)); CHECK(st.st_nlink == 2);
	OK(dsofs_unlink(&fs, "/r2"));
	CHECK(dsofs_read(&fs, "/r2_link", buf, 63, 0) == 3);
	ERR(dsofs_link(&fs, "/a", "/a_link"), EPERM);
	OK(dsofs_symlink(&fs, "/r2_link", "/sym", u, g));
	OK(dsofs_readlink(&fs, "/sym", buf, sizeof buf)); CHECK(!strcmp(buf, "/r2_link"));
	OK(dsofs_getattr(&fs, "/sym", &st)); CHECK(S_ISLNK(st.st_mode) && st.st_size == 8);
	OK(dsofs_check(&fs));

	/* permisos, propietario, fechas */
	OK(dsofs_chmod(&fs, "/r2_link", 0640));
	OK(dsofs_chown(&fs, "/r2_link", 1234, (gid_t)-1));
	OK(dsofs_utimens(&fs, "/r2_link", 1000, 2000));
	OK(dsofs_getattr(&fs, "/r2_link", &st));
	CHECK((st.st_mode & 07777) == 0640 && S_ISREG(st.st_mode) && st.st_uid == 1234 && st.st_gid == g);
	CHECK(st.st_atime == 1000 && st.st_mtime == 2000);

	/* nombres */
	{ char big[100]; memset(big, 'n', 99); big[99] = 0; char p[110]; sprintf(p, "/%s", big);
	  ERR(dsofs_create(&fs, p, 0644, u, g), ENAMETOOLONG); }
	{ char n59[60]; memset(n59, 'm', 59); n59[59] = 0; char p[80]; sprintf(p, "/%s", n59);
	  OK(dsofs_create(&fs, p, 0644, u, g)); OK(dsofs_unlink(&fs, p)); }

	/* muchas entradas en un directorio */
	OK(dsofs_mkdir(&fs, "/muchos", 0755, u, g));
	for (int i = 0; i < 200; i++) { char p[64]; sprintf(p, "/muchos/f%d", i); OK(dsofs_create(&fs, p, 0644, u, g)); }
	for (int i = 0; i < 200; i += 2) { char p[64]; sprintf(p, "/muchos/f%d", i); OK(dsofs_unlink(&fs, p)); }
	for (int i = 0; i < 100; i++) { char p[64]; sprintf(p, "/muchos/g%d", i); OK(dsofs_create(&fs, p, 0644, u, g)); }
	OK(dsofs_check(&fs));

	/* disco lleno */
	OK(dsofs_create(&fs, "/lleno", 0644, u, g));
	{ char *blk = calloc(1, 65536); off_t off = 0; ssize_t w;
	  while ((w = dsofs_write(&fs, "/lleno", blk, 65536, off)) == 65536) off += 65536;
	  CHECK(w == -ENOSPC || (w >= 0 && w < 65536) || w == -EFBIG);
	  free(blk); }
	OK(dsofs_check(&fs));
	OK(dsofs_truncate(&fs, "/lleno", 0));
	OK(dsofs_check(&fs));

	/* limpiar todo: no debe haber fugas */
	{ char p[64]; for (int i = 1; i < 200; i += 2) { sprintf(p, "/muchos/f%d", i); OK(dsofs_unlink(&fs, p)); }
	  for (int i = 0; i < 100; i++) { sprintf(p, "/muchos/g%d", i); OK(dsofs_unlink(&fs, p)); } }
	OK(dsofs_rmdir(&fs, "/muchos"));
	OK(dsofs_unlink(&fs, "/lleno"));
	OK(dsofs_unlink(&fs, "/hueco")); OK(dsofs_unlink(&fs, "/sym")); OK(dsofs_unlink(&fs, "/r2_link"));
	for (unsigned k = 0; k < 8; k++) { char p[32]; sprintf(p, "/big%u", k); OK(dsofs_unlink(&fs, p)); }
	OK(dsofs_unlink(&fs, "/a/c/b3/f")); OK(dsofs_unlink(&fs, "/a/c/b3/mov.txt"));
	OK(dsofs_rmdir(&fs, "/a/c/b3")); OK(dsofs_rmdir(&fs, "/a/c")); OK(dsofs_rmdir(&fs, "/a"));
	OK(dsofs_check(&fs));
	dsofs_statfs(&fs, &sv);
	CHECK(sv.f_bfree == free0 && sv.f_ffree == ifree0);
	list[0] = 0; OK(dsofs_readdir(&fs, "/", names, list)); CHECK(!strcmp(list, ".,..,"));
	dsofs_close(&fs);
	unlink(img);

	printf(fails ? "RESULTADO: %d fallos\n" : "RESULTADO: todas las pruebas OK\n", fails);
	return fails != 0;
}
