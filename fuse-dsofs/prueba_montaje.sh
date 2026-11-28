#!/usr/bin/env bash
# Prueba real con FUSE: monta una imagen nueva, usa comandos normales, desmonta,
# vuelve a montar y comprueba que los datos persisten.   uso: ./prueba_montaje.sh
set -u
cd "$(dirname "$0")"
IMG=$(mktemp -u /tmp/dsofs_test_XXXXXX.img); MNT=$(mktemp -d /tmp/dsofs_mnt_XXXXXX)
fail=0
chk() { if eval "$2" >/dev/null 2>&1; then echo "  OK    $1"; else echo "  FALLO $1"; fail=1; fi; }
cleanup() { fusermount -u "$MNT" 2>/dev/null; rm -rf "$MNT" "$IMG"; }
trap cleanup EXIT

make -s fuse_dsofs mkfs_dsofs || { echo "no compila: sudo apt install build-essential libfuse-dev"; exit 1; }
./mkfs_dsofs "$IMG" 16 >/dev/null
./fuse_dsofs -o default_permissions "$IMG" "$MNT" || { echo "no se pudo montar"; exit 1; }
sleep 1

echo "== Operaciones básicas"
chk "crear y escribir fichero"        'echo "hola DSO" > "$MNT/hola.txt" && [ "$(cat "$MNT/hola.txt")" = "hola DSO" ]'
chk "añadir al final (>>)"            'echo "2" >> "$MNT/hola.txt" && [ "$(wc -l < "$MNT/hola.txt")" = 2 ]'
chk "mkdir anidado"                   'mkdir -p "$MNT/a/b/c" && [ -d "$MNT/a/b/c" ]'
chk "copiar fichero grande (3 MB)"    'head -c 3000000 /dev/urandom > /tmp/dsofs_big && cp /tmp/dsofs_big "$MNT/a/grande" && cmp /tmp/dsofs_big "$MNT/a/grande"'
chk "renombrar fichero"               'mv "$MNT/hola.txt" "$MNT/adios.txt" && [ ! -e "$MNT/hola.txt" ] && [ -f "$MNT/adios.txt" ]'
chk "mover fichero a otro dir"        'mv "$MNT/adios.txt" "$MNT/a/b/adios.txt" && [ -f "$MNT/a/b/adios.txt" ]'
chk "renombrar/mover directorio"      'mv "$MNT/a/b" "$MNT/b2" && [ -f "$MNT/b2/adios.txt" ] && [ -d "$MNT/b2/c" ]'
chk "ls -l lista el contenido"        'ls -la "$MNT" | grep -q b2'
chk "borrar fichero"                  'rm "$MNT/a/grande" && [ ! -e "$MNT/a/grande" ]'
chk "rmdir vacío ok / no vacío falla" 'rmdir "$MNT/b2/c" && ! rmdir "$MNT/b2"'
chk "truncate"                        'truncate -s 5 "$MNT/b2/adios.txt" && [ "$(stat -c %s "$MNT/b2/adios.txt")" = 5 ]'
chk "estado del FS (df)"              'df "$MNT" | tail -1 | grep -q .'
echo "== Opcionales"
chk "chmod"                           'chmod 600 "$MNT/b2/adios.txt" && [ "$(stat -c %a "$MNT/b2/adios.txt")" = 600 ]'
chk "enlace duro"                     'ln "$MNT/b2/adios.txt" "$MNT/dura" && [ "$(stat -c %h "$MNT/dura")" = 2 ]'
chk "enlace simbólico"                'ln -s b2/adios.txt "$MNT/sim" && [ "$(readlink "$MNT/sim")" = b2/adios.txt ] && cat "$MNT/sim" >/dev/null'
chk "touch cambia la fecha"           'touch -d "2020-01-01 10:00" "$MNT/dura" && [ "$(stat -c %Y "$MNT/b2/adios.txt")" = "$(date -d "2020-01-01 10:00" +%s)" ]'
echo "== Persistencia"
echo contenido > "$MNT/persistente.txt"
fusermount -u "$MNT" && sleep 1
./fuse_dsofs -o default_permissions "$IMG" "$MNT" && sleep 1
chk "datos tras desmontar y montar"   '[ "$(cat "$MNT/persistente.txt")" = contenido ] && [ -f "$MNT/b2/adios.txt" ] && [ -L "$MNT/sim" ]'
rm -f /tmp/dsofs_big
[ $fail = 0 ] && echo "TODO OK" || echo "HAY FALLOS"
exit $fail
