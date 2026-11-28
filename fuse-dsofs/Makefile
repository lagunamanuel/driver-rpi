# DSOFS: sistema de ficheros persistente con FUSE (DSO 2026-27)
# Dependencia (Debian/Ubuntu/Kubuntu):  sudo apt install build-essential libfuse-dev
#
#   make            compila fuse_dsofs, mkfs_dsofs y test_core
#   make test       pruebas del núcleo (no necesitan FUSE)
#   make image      crea disco.img de 16 MB vacío
#   make mount      monta disco.img en mnt/   (make debug: primer plano con trazas)
#   make umount     desmonta
#   make clean

CFLAGS  = -Wall -Wextra -O2 -g -D_FILE_OFFSET_BITS=64
FUSE_FLAGS = $(shell pkg-config --cflags --libs fuse 2>/dev/null || echo -D_FILE_OFFSET_BITS=64 -lfuse)
IMG = disco.img
MNT = mnt
SIZE_MB = 16

.PHONY: all test image mount debug umount clean

all: fuse_dsofs mkfs_dsofs test_core

dsofs.o: dsofs.c dsofs.h
	$(CC) $(CFLAGS) -c -o $@ $<

fuse_dsofs: fuse_dsofs.c dsofs.o dsofs.h
	$(CC) $(CFLAGS) -o $@ fuse_dsofs.c dsofs.o $(FUSE_FLAGS) -pthread

mkfs_dsofs: mkfs_dsofs.c dsofs.o dsofs.h
	$(CC) $(CFLAGS) -o $@ mkfs_dsofs.c dsofs.o -pthread

test_core: test_core.c dsofs.o dsofs.h
	$(CC) $(CFLAGS) -o $@ test_core.c dsofs.o -pthread

test: test_core
	./test_core

image: mkfs_dsofs
	./mkfs_dsofs $(IMG) $(SIZE_MB)

mount: fuse_dsofs
	mkdir -p $(MNT)
	./fuse_dsofs -o default_permissions $(IMG) $(MNT)

debug: fuse_dsofs
	mkdir -p $(MNT)
	./fuse_dsofs -d -f -o default_permissions $(IMG) $(MNT)

umount:
	fusermount -u $(MNT)

clean:
	rm -f fuse_dsofs mkfs_dsofs test_core *.o
