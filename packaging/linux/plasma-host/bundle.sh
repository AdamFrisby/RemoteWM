#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
[[ $(uname -m) == x86_64 && $(. /etc/os-release; echo "$ID-$VERSION_ID") == ubuntu-26.04 ]]
out=$PWD/packaging/linux/plasma-host
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cmake -S . -B "$work/build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_SKIP_RPATH=ON -DREMOTEWM_BUILD_TESTS=OFF \
  "-DCMAKE_CXX_FLAGS=-ffile-prefix-map=$PWD=. -ffile-prefix-map=$work=." \
  '-DREMOTEWM_MODULES=libs/base;libs/wol;libs/projection;libs/seamless;apps/companion;hosts'
cmake --build "$work/build" -j 12 --target remotewm-companion remotewm-wayland-agent
stage=$work/payload
mkdir -p "$stage"/{bin,lib,licenses}
install -s "$work"/build/bin/remotewm-{companion,wayland-agent} "$stage/bin"
install -s "$work/build/lib/libremotewm-kwin-protocols.so" "$stage/lib"
cp LICENSE /usr/share/common-licenses/LGPL-2.1 "$stage/licenses"
cp third_party/plasma-wayland-protocols/{README.md,*.xml} "$stage/licenses"
cp apps/companion/packaging/remotewm-companion.service "$stage/"
for file in "$stage"/{bin,lib}/*; do
  if grep -aF -e "$HOME/" -e "$work/" "$file" >/dev/null; then
    echo "Nonportable build path in $file" >&2; exit 1
  fi
  env -u LD_LIBRARY_PATH ldd "$file" | grep -q 'not found' && exit 1
done
tar -C "$stage" --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -czf "$out/ubuntu-26.04-amd64.tar.gz" bin lib licenses remotewm-companion.service
sha256sum "$out/ubuntu-26.04-amd64.tar.gz"
