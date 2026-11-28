#!/bin/sh
# Installs Messer on Linux or macOS from source, for the current user (no sudo).
#
#   curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh
#
# Needs a C compiler (gcc or clang), make, curl and tar. Installs to ~/.local
# (messer in ~/.local/bin, the standard library in ~/.local/share/messer/lib);
# set PREFIX to choose another place. Remove with: make uninstall PREFIX=...
set -eu
REPO="BroJustLeaveMeAlone/messer"
PREFIX="${PREFIX:-$HOME/.local}"

need() { command -v "$1" >/dev/null 2>&1 || { echo "messer: please install $2 first" >&2; exit 1; }; }
need curl curl
need tar tar
need make make
command -v cc >/dev/null 2>&1 || command -v gcc >/dev/null 2>&1 || command -v clang >/dev/null 2>&1 || {
    echo "messer: please install a C compiler first" >&2
    echo "  Debian/Ubuntu: sudo apt install build-essential" >&2
    echo "  Fedora:        sudo dnf install gcc make" >&2
    echo "  macOS:         xcode-select --install" >&2
    exit 1
}
CC_BIN=$(command -v gcc || command -v cc || command -v clang)

# releases/latest redirects to .../tag/<tag> (no GitHub API, so no API rate limit)
TAG=$(curl -fsS -o /dev/null -w '%{redirect_url}' "https://github.com/$REPO/releases/latest" | sed -n 's#.*/tag/##p')
[ -n "$TAG" ] || { echo "messer: couldn't find the latest release" >&2; exit 1; }
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
echo "Downloading Messer $TAG..."
curl -fsSL "https://github.com/$REPO/archive/refs/tags/$TAG.tar.gz" | tar -xz -C "$TMP"
cd "$TMP"/messer-*
echo "Building..."
make CC="$CC_BIN" >/dev/null
make install PREFIX="$PREFIX" >/dev/null
printf 'print("Messer works!")\n' > "$TMP/hello.msr"
"$PREFIX/bin/messer" run "$TMP/hello.msr"

case ":$PATH:" in
    *":$PREFIX/bin:"*) ;;
    *)
        echo
        echo "Add Messer to your PATH (then open a new terminal):"
        echo "  echo 'export PATH=\"$PREFIX/bin:\$PATH\"' >> ~/.profile"
        ;;
esac
echo "Installed Messer $TAG to $PREFIX. Try: messer run hello.msr"
