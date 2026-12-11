#!/bin/sh
# build-host-win.sh - the host test build on Windows WITHOUT WSL: mingw-w64 gcc from w64devkit
# (D:\GITHUB\Ami_Warcraft2\local\w64devkit). Same sources as build-host.sh, no sanitizers (mingw has none),
# Winsock for the network layer. Run from Git Bash:  sh build/build-host-win.sh
# Output: D:/GITHUB/Ami_Warcraft2/local/hostwin/w2.exe
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${W2_HOST_OUT:-/d/GITHUB/Ami_Warcraft2/local/hostwin}"
export PATH="/d/GITHUB/Ami_Warcraft2/local/w64devkit/bin:$PATH"
mkdir -p "$OUT/obj"; rm -f "$OUT"/obj/*.o
CF="-std=gnu99 -O1 -g -Wall ${W2_HOST_CF:-} -DW2_HOST -DW2_HAVE_GAME -include $ROOT/native/host_compat.h -I$ROOT/src -I$ROOT/native"
FAIL=0
for f in host_gfx host_sys host_audio amiga_adpcm cellcmp net_host; do
	gcc $CF -c "$ROOT/native/$f.c" -o "$OUT/obj/$f.o" || FAIL=1
done
for f in "$ROOT"/src/*.c; do
	b=$(basename "$f" .c)
	[ "$b" = setup_amiga ] && continue
	gcc $CF -c "$f" -o "$OUT/obj/$b.o" || FAIL=1
done
[ $FAIL = 0 ] || { echo "build-host-win: compile FAILED" >&2; exit 1; }
W=""; for w in fopen freopen remove unlink rename mkdir rmdir opendir stat access; do W="$W -Wl,--wrap=$w"; done
gcc -o "$OUT/w2.exe" "$OUT"/obj/*.o $W -lws2_32 || { echo "build-host-win: link FAILED" >&2; exit 1; }
echo "build-host-win: OK -> $OUT/w2.exe"
