#!/usr/bin/env bash
# Build the optional native browser transport library next to dosbox-x.
set -euo pipefail
cd "$(dirname "$0")"
profile=release
if [[ ${1:-} == --debug ]]; then profile=debug; shift; fi
if [[ $# != 0 ]]; then echo 'Usage: ./build-browsernet.sh [--debug]' >&2; exit 2; fi
: "${CARGO_TARGET_DIR:=$PWD/build-browsernet}"
export CARGO_TARGET_DIR
args=(build --locked --manifest-path src/browsernet/Cargo.toml --lib --bin dosbox-nn-signaling)
if [[ $profile == release ]]; then args+=(--release); fi
cargo "${args[@]}"
case $(uname -s) in
  Darwin) library=libdosbox_nn_browsernet.dylib ;;
  MINGW*|MSYS*|CYGWIN*) library=dosbox_nn_browsernet.dll ;;
  *) library=libdosbox_nn_browsernet.so ;;
esac
# Replace the inode atomically: a running emulator may still map the old DLL.
staged_library="src/$library.tmp.$$"
trap 'rm -f -- "$staged_library"' EXIT
cp "$CARGO_TARGET_DIR/$profile/$library" "$staged_library"
mv -f -- "$staged_library" "src/$library"
echo "Installed src/$library"

helper=dosbox-nn-signaling
if [[ $library == *.dll ]]; then helper+=.exe; fi
cp "$CARGO_TARGET_DIR/$profile/$helper" "src/$helper.tmp.$$"
mv -f -- "src/$helper.tmp.$$" "src/$helper"
echo "Installed src/$helper"
