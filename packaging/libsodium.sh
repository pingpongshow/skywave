#!/usr/bin/env bash
# Builds libsodium for the release downloads: libsodium.sh <prefix> [sudo]
# With Clang: libsodium compiles its AES-GCM for ARM with nothing else, and
# GCC misaligns AVX variables on Windows. Without -mxsave it cannot tell on
# Windows whether AVX is usable, and then does without AES-GCM too.
set -euo pipefail
prefix=$1 sudo=${2:-}
version=1.0.20
sha=ebb65ef6ca439333c2bb41a0c1990587288da07f6c7fd07cb3a18cc18d30ce19
work=$(mktemp -d)
cd "$work"
curl -fsSLO "https://download.libsodium.org/libsodium/releases/libsodium-$version.tar.gz"
echo "$sha  libsodium-$version.tar.gz" | sha256sum -c
tar xzf "libsodium-$version.tar.gz"
cd "libsodium-$version"
flags=-O2
[ -n "${MSYSTEM:-}" ] && flags="-O2 -mxsave"
./configure --prefix="$prefix" --disable-static CC=clang CFLAGS="$flags" > configure.txt
grep -iE "AESNI|AVX instr|ARM crypto|xgetbv" configure.txt || true
make -j4 > /dev/null
# libsodium's own tests of what Skywave uses.
make -C test/default check -j4 TESTS="aead_aes256gcm aead_aes256gcm2 auth2 auth3 kdf_hkdf scalarmult scalarmult2 scalarmult7 randombytes" > check.txt 2>&1 ||
  { tail -40 check.txt; exit 1; }
grep -E "^# (PASS|FAIL|SKIP)" check.txt
$sudo make install > /dev/null
[ -n "${MSYSTEM:-}" ] || $sudo ldconfig
[ -z "${GITHUB_ENV:-}" ] || echo "SODIUM_LICENSE=$PWD/LICENSE" >> "$GITHUB_ENV"
