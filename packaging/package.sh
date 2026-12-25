#!/usr/bin/env bash
# Packs a finished build with the libraries it needs into dist/.
#   packaging/package.sh <linux-x86_64|linux-arm64|macos-arm64|windows-x64> <build dir> <ON|OFF encryption>
# Made for the "Release builds" workflow; docs/RELEASE.md says how to use it.
set -euo pipefail
platform=$1 build=$2 crypto=$3
root=$(cd "$(dirname "$0")/.." && pwd)
version=$(sed -n 's/^project(skywave VERSION \([0-9.]*\).*/\1/p' "$root/CMakeLists.txt")
name=skywave-$version-$platform
[ "$crypto" = ON ] && name=$name-encryption
mkdir -p dist
out=$PWD/dist/$name
rm -rf "$out" "$out.zip" "$out.tar.gz"
mkdir -p "$out/licenses"
cp "$root/LICENSE" "$root/README.md" "$root/THIRD_PARTY.md" "$out/"
cp "$root/third_party/imgui/LICENSE.txt" "$out/licenses/imgui.txt"

case $platform in
linux-*)
  mkdir "$out/lib"
  cp "$build/skywave" "$out/"
  strip "$out/skywave"
  # Only what differs between distributions; sound and window libraries must
  # be the system's own.
  ldd "$build/skywave" | awk '/libcodec2|libsodium/ {print $1, $3}' |
  while read -r so path; do
    cp -L "$path" "$out/lib/$so"
    chmod u+w "$out/lib/$so"
    strip --strip-unneeded "$out/lib/$so"
    if [[ $so == libsodium* && -n ${SODIUM_LICENSE:-} ]]; then
      cp "$SODIUM_LICENSE" "$out/licenses/libsodium.txt"
      continue
    fi
    pkg=$(dpkg -S "$(readlink -f "$path")" | cut -d: -f1)
    { echo "$pkg $(dpkg-query -W -f '${source:Package} ${Version}' "$pkg") (Ubuntu)"; echo
      cat "/usr/share/doc/$pkg/copyright"; } > "$out/licenses/$pkg.txt"
  done
  cp /usr/share/common-licenses/LGPL-2.1 "$out/licenses/LGPL-2.1.txt"
  patchelf --set-rpath '$ORIGIN/lib' "$out/skywave"
  start='1. Install the sound and window libraries:
   Debian, Ubuntu, Raspberry Pi OS:  sudo apt install libportaudio2 libsdl2-2.0-0
   Fedora:                           sudo dnf install portaudio SDL2
2. ./skywave --list-audio
   ./skywave --gui --callsign YOURCALL
3. To key a radio through a serial port, your user needs access to it:
   sudo usermod -aG dialout $USER    (then log out and in again)

Keep the "lib" folder next to "skywave".'
  needs='64-bit, glibc 2.35 or later (Ubuntu 22.04, Debian 12)'
  codec=lib/libcodec2.so ;;
macos-*)
  mkdir "$out/lib"
  cp "$build/skywave" "$out/"
  strip -x "$out/skywave"
  brew=$(brew --prefix)
  otool -L "$out/skywave" | awk -v b="$brew" 'index($1, b) {print $1}' |
  while read -r path; do
    cp -L "$path" "$out/lib/"
    install_name_tool -change "$path" "@executable_path/lib/$(basename "$path")" "$out/skywave"
  done
  # SDL2 here is a layer over SDL3, which it opens by name from its own folder.
  if [ -e "$brew/opt/sdl2-compat" ]; then
    cp -L "$brew/opt/sdl3/lib/libSDL3.0.dylib" "$out/lib/libSDL3.dylib"
  fi
  chmod u+w "$out"/lib/*
  for l in "$out"/lib/*; do
    install_name_tool -id "@rpath/$(basename "$l")" "$l"
    if otool -L "$l" | grep -q "$brew"; then
      echo "$l needs more libraries" >&2; otool -L "$l" >&2; exit 1
    fi
  done
  for f in portaudio zstd codec2 libsodium sdl2-compat sdl3 sdl2; do
    [ -e "$brew/opt/$f" ] || continue
    [ "$f" = libsodium ] && [ "$crypto" != ON ] && continue
    for t in LICENSE LICENSE.txt COPYING; do
      if [ -e "$brew/opt/$f/$t" ]; then cp "$brew/opt/$f/$t" "$out/licenses/$f.txt"; break; fi
    done
  done
  codesign -f -s - "$out"/lib/* "$out/skywave"
  start='1. The app is not notarized by Apple, so macOS blocks it when it was
   downloaded with a browser. In Terminal, in this folder:
       xattr -dr com.apple.quarantine .
2. ./skywave --list-audio
   ./skywave --gui --callsign YOURCALL
   macOS asks to let Terminal use the microphone: that is the radio'"'"'s audio.

Keep the "lib" folder next to "skywave".'
  needs='Apple silicon, macOS 15 or later'
  codec=lib/libcodec2.1.2.dylib ;;
windows-*)
  cp "$build/skywave.exe" "$out/"
  strip "$out/skywave.exe"
  # Follow the imports from file to file; Windows' own libraries stay out.
  # SDL2 here may be a layer over SDL3, which it opens by name.
  bin=/ucrt64/bin windir=$(cygpath -u "$SYSTEMROOT")/System32
  todo=("$out/skywave.exe") dlls=
  if pacman -Q mingw-w64-ucrt-x86_64-sdl2-compat >/dev/null 2>&1; then
    todo+=("$bin/SDL3.dll") dlls=$bin/SDL3.dll
  fi
  while [ ${#todo[@]} -gt 0 ]; do
    f=${todo[0]} todo=("${todo[@]:1}")
    for n in $(objdump -p "$f" | awk '/DLL Name:/ {print $3}' | tr -d '\r'); do
      case " $dlls " in *" $bin/$n "*) continue ;; esac
      if [ -e "$bin/$n" ]; then
        dlls="$dlls $bin/$n" todo+=("$bin/$n")
      elif [[ ${n,,} != api-ms-win-* && ! -e $windir/$n ]]; then
        echo "$(basename "$f") needs $n, which was not found" >&2; exit 1
      fi
    done
  done
  echo "libraries: $dlls"
  for d in $dlls; do
    cp -n "$d" "$out/"
    if [[ $d == *libsodium* && -n ${SODIUM_LICENSE:-} ]]; then
      cp "$SODIUM_LICENSE" "$out/licenses/libsodium.txt"
      continue
    fi
    pkg=$(pacman -Qqo "$d")
    lic=/ucrt64/share/licenses/${pkg#mingw-w64-ucrt-x86_64-}
    { pacman -Q "$pkg"; echo; [ -d "$lic" ] && find "$lic" -type f -exec cat {} +; } \
      > "$out/licenses/${pkg#mingw-w64-ucrt-x86_64-}.txt"
  done
  # MSYS2's PortAudio package has no license file.
  cat "$root/packaging/licenses/portaudio.txt" >> "$out/licenses/portaudio.txt"
  start='1. Unzip the whole folder. Keep the .dll files next to skywave.exe.
2. Open a terminal in this folder (right-click > Open in Terminal):
       .\skywave.exe --list-audio
       .\skywave.exe --gui --callsign YOURCALL
   The program is not signed, so Windows may warn the first time:
   More info > Run anyway.
3. Windows > Settings > Privacy > Microphone must allow desktop apps: that is
   the radio'"'"'s audio. A serial port for PTT is written COM3, COM12 and so on.'
  needs='64-bit Windows 10 version 1903 or later'
  codec=libcodec2.dll ;;
*) echo "unknown platform $platform" >&2; exit 2 ;;
esac

for l in "$out"/licenses/*; do
  [ "$(wc -c < "$l")" -gt 500 ] || { echo "no license text in $l" >&2; exit 1; }
done

if [ "$crypto" = ON ]; then
  about='This build has the GUI, voice and ENCRYPTION. Encryption is only used once
you set a key. Many countries forbid encrypted transmissions on amateur
frequencies: use it only where your licence allows it. It needs a processor
with AES instructions (a Raspberry Pi 4 or older has none).'
else
  about='This build has the GUI and voice, and no encryption. A build with
encryption is a separate download.'
fi
cat > "$out/README-FIRST.txt" <<EOF
Skywave $version for $platform
Needs: $needs

$about

NOT YET CONFIRMED ON THE AIR. Try it into a dummy load first, and check that
your radio unkeys when you stop the modem or unplug its sound interface.

To start it
$start

Licenses
Skywave is GPL-3.0-or-later (LICENSE). Its source is at
https://github.com/pingpongshow/skywave, tag v$version.
The bundled libraries are unmodified apart from their load paths; their
licenses are in "licenses". Codec2 is LGPL-2.1: you can replace
$codec with your own build. Its source is at
https://github.com/drowe67/codec2.
EOF
[ "${platform%%-*}" = windows ] && sed -i 's/$/\r/' "$out/README-FIRST.txt"

# It must start with nothing but what is in the folder.
cd dist
if [ "${platform%%-*}" = linux ]; then tar czf "$name.tar.gz" "$name"; else zip -qry "$name.zip" "$name"; fi
try=$(mktemp -d)
cp -R "$name" "$try/a folder"
rm -rf "$name"
cd "$try/a folder"
exe=./skywave
sys=/usr/bin:/bin
if [ "${platform%%-*}" = windows ]; then exe=./skywave.exe; sys=$(cygpath -u "$SYSTEMROOT")/System32; fi
# A library missing on Windows opens an error box: do not wait for a click.
limit=
[ "${platform%%-*}" = windows ] && limit="/usr/bin/timeout -k 5 60"
PATH=$sys $limit "$exe" --version > ver.txt || { echo "did not start: $?" >&2; ls -l >&2; exit 1; }
read -r got < ver.txt
[ "${got%$'\r'}" = "skywave $version" ] || { echo "unexpected: $got" >&2; exit 1; }
echo "packaged and started: $name"
ls -R .
