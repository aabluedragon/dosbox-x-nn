#!/usr/bin/env bash
# Build the native browser transport library next to dosbox-x.
# --target cross-compiles for another Rust target, for example i686-pc-windows-msvc.
set -euo pipefail
cd "$(dirname "$0")"
usage='Usage: ./build-browsernet.sh [--debug] [--target <Rust target>]'
profile=release target=
while [[ $# != 0 ]]; do
  case $1 in
    --debug) profile=debug; shift ;;
    --target) target=${2:?$usage}; shift 2 ;;
    *) echo "$usage" >&2; exit 2 ;;
  esac
done
: "${CARGO_TARGET_DIR:=$PWD/build-browsernet}"
export CARGO_TARGET_DIR
args=(build --locked --manifest-path src/browsernet/Cargo.toml --lib --bin dosbox-nn-signaling)
if [[ $profile == release ]]; then args+=(--release); fi
built=$CARGO_TARGET_DIR/$profile
if [[ -n $target ]]; then
  if command -v rustup >/dev/null; then rustup target add "$target"; fi
  args+=(--target "$target")
  built=$CARGO_TARGET_DIR/$target/$profile
fi
helper=dosbox-nn-signaling
case ${target:-$(rustc -vV | sed -n 's/^host: //p')} in
  *-darwin) library=libdosbox_nn_browsernet.dylib ;;
  *-windows-*)
    library=dosbox_nn_browsernet.dll helper+=.exe
    # The Visual C++ runtime is linked in: players need not install it. (MinGW targets ignore the flag.)
    export RUSTFLAGS="${RUSTFLAGS:-} -C target-feature=+crt-static" ;;
  *) library=libdosbox_nn_browsernet.so ;;
esac
cargo "${args[@]}"
# Replace the inode atomically: a running emulator may still map the old DLL.
trap 'rm -f -- "src/$library.tmp.$$" "src/$helper.tmp.$$"' EXIT
for file in "$library" "$helper"; do
  cp "$built/$file" "src/$file.tmp.$$"
  mv -f -- "src/$file.tmp.$$" "src/$file"
  echo "Installed src/$file"
done
