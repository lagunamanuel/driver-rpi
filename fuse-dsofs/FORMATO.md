# Formato DSOFS 001

Sistema de ficheros persistente guardado en un fichero imagen. Todos los enteros son little-endian.
Bloque = 1024 bytes. Un inodo = 128 bytes. Una entrada de directorio = 64 bytes.

## Distribución de la imagen

| Zona | Bloque inicial | Tamaño |
|---|---|---|
| Superbloque | 0 | 1 bloque (se usan 60 bytes) |
| Bitmap de inodos | 1 | ceil(inodos / 8192) bloques |
| Bitmap de bloques | tras el anterior | ceil(bloques totales / 8192) bloques |
| Tabla de inodos | tras el anterior | ceil(inodos × 128 / 1024) bloques |
| Datos | `data_start` | resto de la imagen |

Los bitmaps tienen un bit por elemento (bit i = byte i/8, bit i%8). El bitmap de bloques cuenta
desde el bloque 0 de la imagen: los bloques de metadatos figuran siempre como ocupados.
El inodo 0 está reservado (no se usa); el inodo raíz es el 1.

## Superbloque (offset 0)

`magic[8]="DSOFS001"`, y 13 campos u32: `block_size`(1024), `total_blocks`, `total_inodes`,
`free_blocks`, `free_inodes`, `root_inode`(1), `ibmap_start`, `ibmap_blocks`, `bbmap_start`,
`bbmap_blocks`, `itable_start`, `itable_blocks`, `data_start`.

## Inodo (128 bytes)

`mode`(u32, tipo+permisos como st_mode), `uid`, `gid`, `nlink` (u32), `size`(u64),
`atime`, `mtime`, `ctime` (u64, segundos), `direct[10]`, `indirect`, `dindirect` (u32 cada uno,
0 = sin bloque), 32 bytes de relleno.

* 10 bloques directos (10 KB), 1 indirecto (256 bloques, 256 KB) y 1 doble indirecto (65536 bloques, 64 MB).
* Tamaño máximo de fichero: 10 + 256 + 65536 bloques ≈ 64,3 MB.
* Un puntero a 0 es un hueco: se lee como ceros.

## Directorios

Un directorio es un fichero cuyo contenido es un array de entradas de 64 bytes:
`ino`(u32; 0 = libre) + `name[60]` (terminado en NUL, máximo 59 caracteres).
Siempre contienen "." y "..". `nlink` de un directorio = 2 + número de subdirectorios.
Los enlaces simbólicos guardan la ruta destino como contenido del fichero.
