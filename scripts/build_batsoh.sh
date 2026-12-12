#!/bin/sh
# Build with the phone's own release sources, not the image's prepared kernel.
set -eu
root=$(pwd)
rev=5fd39602326ec050bf53ae07528e1fe1ecefb531
base=$(mktemp -d)
src=$base/src
out=$base/build
module=$base/batsoh
mkdir -p "$src" "$out" "$module" "$root/out"
echo "a71de603e8b561ef8e40edf06e4331f58e27ea275c4b873b90f2af1868bc25b0  kconfig" | sha256sum -c -
git init -q "$base/git"
git -C "$base/git" -c http.version=HTTP/1.1 fetch --depth=1 --no-tags \
    https://android.googlesource.com/kernel/common "$rev"
test "$(git -C "$base/git" rev-parse FETCH_HEAD)" = "$rev"
git -C "$base/git" archive "$rev" | tar -xf - -C "$src"
cp kconfig "$out/.config"
cp batsoh.c batsoh_model.h "$module/"
printf 'obj-m += batsoh.o\n' > "$module/Makefile"
clang --version
export ARCH=arm64 LLVM=1 LLVM_IAS=1
export CLANG_PATH="$(command -v clang)"
python3 scripts/batsoh_kmi.py "$src/gki/aarch64/abi.stg" "$KDIR/Module.symvers" "$out/Module.symvers"
make -s -C "$src" O="$out" olddefconfig
make -s -C "$src" O="$out" -j4 modules_prepare
cat "$out/include/config/kernel.release"
"$src/scripts/diffconfig" kconfig "$out/.config" || true
make -C "$src" O="$out" M="$module" -j4 modules
cp "$module/batsoh.ko" "$out/Module.symvers" "$root/out/"
strings out/batsoh.ko | grep '^vermagic='
llvm-readelf -SW out/batsoh.ko | grep -E '__versions|__version_ext|this_module'
python3 scripts/check_batsoh.py out scripts/expected_crc.json
sh -n scripts/sample_batsoh.sh
sh -n scripts/check_batsoh.sh
sh -n scripts/test_device.sh
cp scripts/sample_batsoh.sh scripts/check_batsoh.sh scripts/test_device.sh BATSOH.md "$root/out/"
cd "$root/out"
sha256sum batsoh.ko sample_batsoh.sh check_batsoh.sh test_device.sh > SHA256SUMS
