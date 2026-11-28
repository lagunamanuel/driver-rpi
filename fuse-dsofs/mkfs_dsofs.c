/* Crea una imagen DSOFS vacía.  uso: mkfs_dsofs imagen tamaño_MB [num_inodos] */
#include "dsofs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char *argv[])
{
	unsigned long mb, inodes = 0;
	char *end;
	int r;

	if (argc < 3 || argc > 4) {
		fprintf(stderr, "uso: %s imagen tamaño_MB [num_inodos]\n", argv[0]);
		return 1;
	}
	mb = strtoul(argv[2], &end, 10);
	if (*end || mb < 1 || mb > 4096) {
		fprintf(stderr, "tamaño no válido (1..4096 MB)\n");
		return 1;
	}
	if (argc == 4)
		inodes = strtoul(argv[3], NULL, 10);
	r = dsofs_mkfs(argv[1], (uint64_t)mb << 20, (uint32_t)inodes);
	if (r) {
		fprintf(stderr, "mkfs falló: %s\n", strerror(-r));
		return 1;
	}
	printf("Imagen %s creada: %lu MB, bloques de %u bytes.\n", argv[1], mb, DSOFS_BS);
	return 0;
}
