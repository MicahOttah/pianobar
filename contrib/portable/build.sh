#!/bin/sh
# Compile pianobar for x86-64 Linux systems in general, not just this one.
#
# usage: contrib/portable/build.sh [output directory]
#
# Requires podman, curl and sha256sum. FFmpeg is included in the program,
# while libao, libcurl, libgcrypt and json-c must be installed to run it. All
# files, including podman's, are kept below the output directory (default:
# .tmp/portable in the source tree).
set -eu

FFMPEG=ffmpeg-9.0.3
FFMPEG_SHA256=ca9648b3add91f598ae8fecdddc18d8e58adc210efff22fd14a3ed39664aa7da

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
OUT=${1:-$ROOT/.tmp/portable}
mkdir -p "$OUT/src" "$OUT/dist" "$OUT/tmp" "$OUT/xdg/data" "$OUT/xdg/cache"
mkdir -p -m 700 "$OUT/xdg/run"
OUT=$(CDPATH= cd -- "$OUT" && pwd)

if [ ! -f "$OUT/src/$FFMPEG.tar.xz" ]; then
	curl -fsSL -o "$OUT/src/$FFMPEG.tar.xz" \
			"https://ffmpeg.org/releases/$FFMPEG.tar.xz"
fi
echo "$FFMPEG_SHA256  $OUT/src/$FFMPEG.tar.xz" | sha256sum -c -

run_podman () {
	# do not leave anything in the home or system directories
	env TMPDIR="$OUT/tmp" XDG_RUNTIME_DIR="$OUT/xdg/run" \
			XDG_DATA_HOME="$OUT/xdg/data" XDG_CACHE_HOME="$OUT/xdg/cache" \
			podman --root "$OUT/storage" --runroot "$OUT/run" \
			--cgroup-manager cgroupfs "$@"
}

run_podman build --network host -t pianobar-portable --build-arg "FFMPEG=$FFMPEG" \
		-f "$ROOT/contrib/portable/Containerfile" "$OUT/src"
run_podman run --rm --network host --security-opt label=disable \
		-v "$ROOT:/source:ro" -v "$OUT/dist:/dist" pianobar-portable sh -euc '
	mkdir /build
	cd /source
	cp -r Makefile src test contrib COPYING /build
	cd /build
	make clean >/dev/null 2>&1
	make -j"$(nproc)" PKG_CONFIG=portable-pkg-config LDFLAGS=-s \
			pianobar test/player_test
	cp pianobar COPYING test/player_test /dist
	cp /opt/ffmpeg/COPYING.LGPLv2.1 /dist/COPYING.ffmpeg
'
echo "Created $OUT/dist/pianobar"
