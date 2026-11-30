#!/bin/bash
# build.sh: FLOPPY.386 (Open Watcom v2 + NASM, Git Bash on Windows)
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
WAT=$(cygpath -u "${WATCOM_DIR:-/c/WATCOM}")
export WATCOM=$(cygpath -w "$WAT")
export PATH=$WAT/binnt64:$WAT/binnt:$(cygpath -u "${NASM_DIR:-/c/NASM}"):$PATH
O=${OBJ:-$HERE/obj}
mkdir -p "$O"
cd "$HERE"
wcc386 -q -bt=windows -mf -s -zl -ox -wx -zp4 -ei -nt=_LTEXT -nc=CODE -fo="$(cygpath -w "$O")/floppy.obj" floppy.c
nasm -f obj -o "$O/flopent.obj" flopent.asm
OW=$(cygpath -w "$O")
cat > "$O/floppy.lnk" <<LNK
format windows vxd
name $OW\FLOPPY.386
option nodefaultlibs, quiet, offset=0, map=$OW\floppy.map
option description 'Floppy disk driver for Windows for Workgroups 3.11'
segment _LTEXT preload nondiscardable
segment _LDATA preload nondiscardable
export FLOPPY_DDB.1
file $OW\flopent.obj
file $OW\floppy.obj
LNK
wlink @"$OW\floppy.lnk"
python "$HERE/fixle.py" "$O/FLOPPY.386"
cp "$O/FLOPPY.386" "$HERE/FLOPPY.386"
echo built FLOPPY.386
