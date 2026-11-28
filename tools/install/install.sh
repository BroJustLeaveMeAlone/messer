#!/bin/sh
# Installs Messer on Linux or macOS for the current user (no sudo).
#
#   curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh
#
# Downloads the ready-made Messer for this computer (Linux x64 / arm64, macOS),
# or builds it from source where there is none. Installs to ~/.local:
#   ~/.local/share/messer   Messer itself (bin/, lib/, examples/, docs/)
#   ~/.local/bin/messer     the command
# Set PREFIX to choose another place than ~/.local.
# Uninstall:  rm -rf ~/.local/share/messer ~/.local/bin/messer
#
# Messer compiles your programs through C, so it needs a C compiler (gcc or
# clang): on macOS  xcode-select --install,  on Debian/Ubuntu  sudo apt install build-essential.
set -eu
REPO="BroJustLeaveMeAlone/messer"
PREFIX="${PREFIX:-$HOME/.local}"
HOME_DIR="$PREFIX/share/messer"

need() { command -v "$1" >/dev/null 2>&1 || { echo "messer: please install $1 first" >&2; exit 1; }; }
have_cc() { command -v cc >/dev/null 2>&1 || command -v gcc >/dev/null 2>&1 || command -v clang >/dev/null 2>&1; }
cc_hint() {
    echo "  macOS:         xcode-select --install" >&2
    echo "  Debian/Ubuntu: sudo apt install build-essential" >&2
    echo "  Fedora:        sudo dnf install gcc make" >&2
    echo "  Arch:          sudo pacman -S gcc make" >&2
}
sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1
    else shasum -a 256 "$1" | cut -d' ' -f1; fi
}
# Everything runs inside main, called on the last line: with "curl ... | sh" the
# script arrives on stdin, so sh must have read all of it before anything runs
# (and the programs it starts get no stdin, so they can't eat the script).
main() {
need curl
need tar

case "$(uname -s)-$(uname -m)" in
    Linux-x86_64 | Linux-amd64)  PLATFORM=linux-x64 ;;
    Linux-aarch64 | Linux-arm64) PLATFORM=linux-arm64 ;;
    Darwin-*)                    PLATFORM=macos ;;   # one download for Apple silicon and Intel
    *)                           PLATFORM= ;;
esac

# releases/latest redirects to .../tag/<tag> (no GitHub API, so no API rate limit)
TAG=$(curl -fsS -o /dev/null -w '%{redirect_url}' "https://github.com/$REPO/releases/latest" | sed -n 's#.*/tag/##p')
[ -n "$TAG" ] || { echo "messer: couldn't find the latest release" >&2; exit 1; }
VERSION="${TAG#v}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

NAME="messer-$VERSION-$PLATFORM"
BASE="https://github.com/$REPO/releases/download/$TAG"
if [ -n "$PLATFORM" ] && curl -fsSL -o "$TMP/$NAME.tar.gz" "$BASE/$NAME.tar.gz" 2>/dev/null; then
    echo "Downloaded Messer $VERSION for $PLATFORM"
    curl -fsSL -o "$TMP/sum" "$BASE/$NAME.tar.gz.sha256"
    WANT=$(cut -d' ' -f1 < "$TMP/sum")
    [ "$WANT" = "$(sha256_of "$TMP/$NAME.tar.gz")" ] || {
        echo "messer: the download is damaged (its SHA-256 doesn't match); nothing was installed" >&2; exit 1; }
    echo "  checksum ok"
    tar -xzf "$TMP/$NAME.tar.gz" -C "$TMP"
    rm -rf "$HOME_DIR"
    mkdir -p "$PREFIX/share" "$PREFIX/bin"
    mv "$TMP/$NAME" "$HOME_DIR"
    rm -f "$PREFIX/bin/messer"
    ln -s "$HOME_DIR/bin/messer" "$PREFIX/bin/messer"
else
    # no ready-made Messer for this computer: build it
    echo "Building Messer $VERSION from source (no ready-made download for $(uname -s) $(uname -m))"
    need make
    have_cc || { echo "messer: please install a C compiler first" >&2; cc_hint; exit 1; }
    CC_BIN=$(command -v gcc || command -v cc || command -v clang)
    curl -fsSL "https://github.com/$REPO/archive/refs/tags/$TAG.tar.gz" | tar -xz -C "$TMP"
    (cd "$TMP"/messer-*/ && make CC="$CC_BIN" </dev/null >/dev/null && make install PREFIX="$PREFIX" </dev/null >/dev/null)
fi
echo "Installed Messer $VERSION to $PREFIX"

# The VS Code extension, when VS Code is there.
VSIX=$(ls "$HOME_DIR"/editors/*.vsix 2>/dev/null | head -n 1 || true)
if [ -n "$VSIX" ] && command -v code >/dev/null 2>&1; then
    if code --install-extension "$VSIX" --force </dev/null >/dev/null 2>&1; then echo "  installed the VS Code extension"; fi
fi

if have_cc; then
    printf 'print("Messer works!")\n' > "$TMP/hello.msr"
    "$PREFIX/bin/messer" run "$TMP/hello.msr" </dev/null
else
    echo
    echo "One more step: Messer needs a C compiler to build your programs."
    cc_hint
fi

# --native (Messer's own code generator) needs NASM, on x86-64 processors
if [ "$(uname -m)" = x86_64 ] && ! command -v nasm >/dev/null 2>&1; then
    echo
    if [ "$(uname -s)" = Darwin ]; then echo "For --native builds, also install NASM:  brew install nasm"
    else echo "For --native builds, also install NASM:  sudo apt install nasm  (or your system's package)"; fi
fi

case ":$PATH:" in
    *":$PREFIX/bin:"*) ;;
    *)
        echo
        echo "Add Messer to your PATH (then open a new terminal):"
        case "${SHELL:-}" in
            */zsh) echo "  echo 'export PATH=\"$PREFIX/bin:\$PATH\"' >> ~/.zshrc" ;;
            *)     echo "  echo 'export PATH=\"$PREFIX/bin:\$PATH\"' >> ~/.profile" ;;
        esac
        ;;
esac
echo "Try: messer run hello.msr"
}

main "$@"
