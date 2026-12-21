#!/usr/bin/env bash
# Build the WebAssembly target out of tree, so the native build in this same
# checkout keeps its own configuration and object files.
#
#   ./build-wasm.sh            # build into build-wasm/ and deploy into web/
#
# Needs emsdk (tested with 7.0.1) sourced, or EMSDK_DIR pointing at one.
set -e
cd "$(dirname "$0")"
repo=$(pwd)

if [ -z "$EMSDK" ]; then
    : "${EMSDK_DIR:=$HOME/dev/emsdk}"
    # shellcheck disable=SC1091
    source "$EMSDK_DIR/emsdk_env.sh" >/dev/null 2>&1 || {
        echo "Set up emsdk first, or point EMSDK_DIR at it." >&2; exit 1; }
fi
export PATH="${EMSDK}/upstream/emscripten/system/bin:${PATH}"
# keep the host's pkg-config out of the probe or it finds the native SDL2
export PKG_CONFIG_LIBDIR=/nonexistent

# -flto links the cache's lto/ archives, so build those. That includes the
# plain libpng configure's -lpng probe resolves; the link itself takes the
# wasm-exceptions variant USE_LIBPNG selects (see src/Makefile.am).
embuilder build zlib libpng sdl2 sdl2_net --lto >/dev/null

# autotools refuses a VPATH build while the source tree itself is configured
# (the native build lives there), so the wasm target is built from a git
# worktree of this same repository: one repo, one history, separate build
# state. build-wasm/ is ignored.
if [ ! -d build-wasm/tree ]; then
    mkdir -p build-wasm
    git worktree add --force --detach build-wasm/tree HEAD
else
    git -C build-wasm/tree checkout --detach -f "$(git rev-parse HEAD)"
fi
# Overlay the working source without sharing native build products.
python3 - "$repo" <<'PYCODE'
import pathlib,subprocess,sys,shutil
root=pathlib.Path(sys.argv[1]); target=root/'build-wasm/tree'
patch=subprocess.check_output(['git','diff','--binary','HEAD'],cwd=root)
if patch: subprocess.run(['git','apply','--binary','-'],cwd=target,input=patch,check=True)
for name in subprocess.check_output(['git','ls-files','--others','--exclude-standard','-z'],cwd=root).decode().split('\0'):
    if not name: continue
    source=root/name; destination=target/name
    if source.is_file():
        destination.parent.mkdir(parents=True,exist_ok=True); shutil.copy2(source,destination)
PYCODE
cd build-wasm/tree
[ -f configure ] || ./autogen.sh
top="$(pwd)"

FLAGS="-fwasm-exceptions -flto -msimd128 -DEMSCRIPTEN=1 -s USE_ZLIB=1 -s USE_LIBPNG=1 -s USE_SDL=2 -s USE_SDL_NET=2"
LINKFLAGS="-O3 -flto -msimd128 --profiling-funcs -sALLOW_TABLE_GROWTH $FLAGS \
             -s FORCE_FILESYSTEM=1 -s INITIAL_MEMORY=268435456 \
             -s ALLOW_MEMORY_GROWTH=1 -s MAXIMUM_MEMORY=2147483648 -s JSPI \
             -s ERROR_ON_UNDEFINED_SYMBOLS=0"
# Network snapshots can temporarily need more space than ordinary gameplay.
# Include link settings in the fingerprint so heap changes take effect too.
SIGNATURE="$FLAGS|$LINKFLAGS|capture-v1|full-cpu-core-v1"
# The objects are LLVM bitcode (-flto), which only the compiler that wrote it
# can be trusted to link, and configure records paths inside the emsdk. So a
# different emcc means a clean rebuild, not just a relink.
TOOLCHAIN="$(emcc --version | head -n1)|$EMSDK"
if [ -f Makefile ] && [ "$(cat .nn-build-toolchain 2>/dev/null || true)" != "$TOOLCHAIN" ]; then
    make clean >/dev/null 2>&1 || true
    rm -f .nn-build-flags
fi
if [ ! -f Makefile ] || [ "$(cat .nn-build-flags 2>/dev/null || true)" != "$SIGNATURE" ]; then
    CC=emcc CXX=em++ LD=emcc LD_CXX=em++ AR=emar RANLIB=emranlib \
    CFLAGS="$FLAGS" CXXFLAGS="$FLAGS" \
    LDFLAGS="$LINKFLAGS" \
    "${top}/configure" --host=x86_64-linux --enable-dynrec --disable-dynamic-x86 \
        --disable-fpu-x86 --enable-sdl2 \
        --with-sdl-prefix="${EMSDK}/upstream/emscripten/system" --enable-screenshots \
        --disable-opengl --disable-mt32 --enable-emscripten --enable-force-menu-sdldraw \
        --disable-x11 --disable-avcodec --disable-libslirp --disable-libfluidsynth \
        --disable-freetype --disable-gamelink
    printf '%s\n' "$SIGNATURE" > .nn-build-flags
    printf '%s\n' "$TOOLCHAIN" > .nn-build-toolchain
fi

make -j"${BUILD_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc)}"
cp src/dosbox-x "${repo}/web/dosbox-x.js"
cp src/dosbox-x.wasm "${repo}/web/"
echo "Deployed to web/. Serve it with web/serve.sh"
