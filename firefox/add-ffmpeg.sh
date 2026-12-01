#!/bin/bash
# FFmpeg's libavcodec/libavutil (Debian's arm64, 5.1) and every library they
# need that Firefox's root does not have yet: Firefox's H.264/AAC (MP4) video.
# Run in cnx-gx (arm64 libs installed as a foreign architecture).
set -eu
ROOT=${ROOT:-/work/firefox-out/firefox-root}
DIRS="/usr/lib/aarch64-linux-gnu /lib/aarch64-linux-gnu"
todo="libavcodec.so.59 libavutil.so.57"
seen=" "
added=0
find_lib() { for d in $DIRS; do [ -e "$d/$1" ] && { echo "$d/$1"; return; }; done; }
while [ -n "$todo" ]; do
	set -- $todo; lib=$1; shift; todo="$*"
	case "$seen" in *" $lib "*) continue;; esac
	seen="$seen$lib "
	have=""
	for d in /usr/lib/aarch64-linux-gnu /lib/aarch64-linux-gnu /lib /usr/lib; do
		[ -e "$ROOT$d/$lib" ] && have=1
	done
	src=$(find_lib "$lib")
	[ -n "$src" ] || { echo "missing: $lib"; continue; }
	if [ -z "$have" ]; then
		cp -L "$src" "$ROOT/usr/lib/aarch64-linux-gnu/$lib"
		added=$((added + 1))
	fi
	todo="$todo $(aarch64-linux-gnu-readelf -d "$src" | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p' | tr '\n' ' ')"
done
echo "ffmpeg: $added libraries added"
