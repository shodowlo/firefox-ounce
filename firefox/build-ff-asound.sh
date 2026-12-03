#!/bin/bash
# gx's libasound (guest/asound.c) for Firefox's root, in place of ALSA's: the
# console's sound for Firefox's cubeb. Every snd_ function libxul looks up
# that asound.c has not says there is nothing. Run in cnx-gx with the gx
# sources in $SRC (default /tmp/gxsrc); writes into firefox-root's /lib.
set -eu
SRC=${SRC:-/tmp/gxsrc}
ROOT=/work/firefox-out/firefox-root
A=/work/firefox-out/asound
CC=aarch64-linux-gnu-gcc
mkdir -p "$A"
strings -n 6 /usr/lib/firefox-esr/libxul.so | grep -E '^snd_[a-z_]+$' | sort -u >"$A/imports"
printf '%s\n' 'GX_THUNK(gx_audio_stream_open)' 'GX_THUNK(gx_audio_stream_write)' \
  'GX_THUNK(gx_audio_stream_queued)' 'GX_THUNK(gx_audio_stream_drop)' 'GX_THUNK(gx_audio_stream_close)' \
  'GX_THUNK(gx_audio_capture_open)' 'GX_THUNK(gx_audio_capture_avail)' 'GX_THUNK(gx_audio_capture_read)' \
  'GX_THUNK(gx_audio_capture_close)' >"$A/host.list"
$CC -O2 -g -Wall -fPIC -c "$SRC/guest/asound.c" -o "$A/asound.o"
$CC -O2 -g -Wall -fPIC -DGX_LIST="\"$A/host.list\"" -c "$SRC/guest/hostlib.c" -o "$A/host.o"
aarch64-linux-gnu-nm --defined-only "$A/asound.o" | awk '{ print $3 }' >"$A/have"
grep -vxFf "$A/have" "$A/imports" | awk '
	/_sizeof$/ { print "unsigned long " $0 "(void) { return 64; }"; next }
	/_open$/   { print "long " $0 "(void) { return -2; }"; next }
	           { print "long " $0 "(void) { return -38; }" }' >"$A/rest.c"
{ echo "ALSA_0.9 { global:"; cat "$A/imports" "$A/have" | grep '^snd_' | sort -u | sed 's/$/;/'; echo "local: *; };"; } >"$A/versions"
$CC -shared -Wl,-soname,libasound.so.2 -Wl,--version-script="$A/versions" \
	"$A/asound.o" "$A/host.o" "$A/rest.c" -o "$ROOT/lib/libasound.so.2"
echo "libasound.so.2: $(aarch64-linux-gnu-nm -D --defined-only "$ROOT/lib/libasound.so.2" | grep -c ' snd_') ALSA symbols"
