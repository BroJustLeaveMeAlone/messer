#!/bin/sh
# Linux / macOS: makes dist/messer-<version>-<platform>.tar.gz (and its .sha256)
# from build/messer.
#
#   sh tools/package.sh linux-x64
#
# Inside (unpacked to ~/.local/share/messer by install.sh):
#   bin/messer (and the native runtime, native_rt*.o, on x86-64 Linux and
#   macOS), lib/ (the standard library), runtime/messer_rt.h, examples/, docs/, editors/*.vsix,
#   install.sh, README.md, LICENSE, CHANGELOG.md
set -eu
PLATFORM="$1"
[ -x build/messer ] || { echo "build messer first (make)" >&2; exit 1; }
VERSION=$(build/messer version | sed 's/[^0-9.]//g')
NAME="messer-$VERSION-$PLATFORM"
OUT="dist/$NAME"

rm -rf "$OUT" "dist/$NAME.tar.gz" "dist/$NAME.tar.gz.sha256"
mkdir -p "$OUT/bin" "$OUT/lib" "$OUT/editors"
cp build/messer "$OUT/bin/messer"
# the runtime for --native programs (x86-64 Linux, and macOS for Intel Macs)
# and the TLS library (programs that use the network)
for o in build/native_rt*.o build/messer_tls.o build/libmesser_mbedtls.a build/sqlite3.o build/messer_sqlite.o; do
    [ -f "$o" ] && cp "$o" "$OUT/bin/"
done
cp lib/*.msr "$OUT/lib/"
mkdir -p "$OUT/runtime"
cp runtime/messer_rt.h runtime/messer_window.c runtime/messer_window_mac.c runtime/native_window.c runtime/messer_wasi.mjs runtime/messer_wasi_net.h "$OUT/runtime/" # the runtime the C backend puts into every program
# crypto and SQLite as WebAssembly (make wasm-libs), for --wasm programs
for d in wasm wasm-mt; do
    if [ -f "build/$d/messer_tls.o" ]; then mkdir -p "$OUT/bin/$d" && cp "build/$d/"*.o "build/$d/"*.a "$OUT/bin/$d/"; fi
done
# only files the repository holds (no local experiments)
git ls-files examples docs | while IFS= read -r f; do
    mkdir -p "$OUT/$(dirname "$f")"
    cp "$f" "$OUT/$f"
done
cp README.md LICENSE CHANGELOG.md "$OUT/"
mkdir -p "$OUT/licenses"
cp runtime/vendor/mbedtls/LICENSE "$OUT/licenses/mbedtls.txt" # inside every program that uses the network
cp runtime/vendor/sqlite/README.md "$OUT/licenses/sqlite.txt"  # SQLite is in the public domain
cp tools/install/install.sh "$OUT/install.sh"
for v in editors/vscode/*.vsix; do
    [ -f "$v" ] && cp "$v" "$OUT/editors/"
done

tar -czf "dist/$NAME.tar.gz" -C dist "$NAME"
cd dist
if command -v sha256sum >/dev/null 2>&1; then sha256sum "$NAME.tar.gz"; else shasum -a 256 "$NAME.tar.gz"; fi > "$NAME.tar.gz.sha256"
echo "built dist/$NAME.tar.gz"
cat "$NAME.tar.gz.sha256"
