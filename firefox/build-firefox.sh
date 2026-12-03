#!/bin/bash
# Makes a root fs image for Firefox-ESR (arm64) to run under gx, kept entirely
# separate from the Chromium build (output in /work/firefox-out). First attempt
# at a Firefox launch under gx (SpiderMonkey flips W^X by mprotect, which gx
# intercepts -> JIT possible on the Switch 2, unlike V8). Run in cnx-gx:
#   docker exec cnx-gx bash /project/firefox/build-firefox.sh
set -u
OUT=/work/firefox-out
ROOT=$OUT/firefox-root
IMAGE=$OUT/firefox-full.ext4
QEMU=qemu-aarch64-static
ARM=/usr/lib/aarch64-linux-gnu
LD=$ARM/ld-linux-aarch64.so.1
FF=/usr/lib/firefox-esr/firefox-esr

[ -x "$FF" ] || { echo "no arm64 firefox-esr here (apt-get install firefox-esr:arm64)"; exit 1; }
mkdir -p "$OUT"
rm -rf "$ROOT"
mkdir -p "$ROOT"/{proc,sys,dev,tmp,run,root,lib,etc/ssl/certs,usr/lib,usr/share/gx}

echo "== firefox tree"
cp -a /usr/lib/firefox-esr "$ROOT/usr/lib/" || exit 1

echo "== libraries"
collect() { $QEMU $LD --list "$1" 2>/dev/null | awk '$2=="=>"{print $3}'; }
L=$OUT/libs.txt
: >"$L"
for bin in "$FF" /usr/lib/firefox-esr/libxul.so \
  $ARM/gtk-3.0/*/immodules/*.so $ARM/gdk-pixbuf-2.0/*/loaders/*.so \
  $ARM/gio/modules/*.so $ARM/pulseaudio/*.so; do
  [ -e "$bin" ] || continue
  echo "$bin" >>"$L"; collect "$bin" >>"$L"
done
# libs dlopen'd by name (GTK, NSS, audio, wayland) that are not in NEEDED
for n in libgtk-3.so.0 libgdk-3.so.0 libpango-1.0.so.0 libpangocairo-1.0.so.0 \
  libpangoft2-1.0.so.0 libcairo.so.2 libcairo-gobject.so.2 libgdk_pixbuf-2.0.so.0 \
  libgio-2.0.so.0 libgobject-2.0.so.0 libglib-2.0.so.0 libgmodule-2.0.so.0 \
  libgthread-2.0.so.0 libatk-1.0.so.0 libatk-bridge-2.0.so.0 libharfbuzz.so.0 \
  libfontconfig.so.1 libfreetype.so.6 libfribidi.so.0 libthai.so.0 libdatrie.so.1 \
  libdbus-1.so.3 libdbus-glib-1.so.2 libXss.so.1 libXtst.so.6 libXt.so.6 \
  libwayland-client.so.0 libwayland-egl.so.1 libwayland-cursor.so.0 libxkbcommon.so.0 \
  libsoftokn3.so libfreebl3.so libfreeblpriv3.so libnssckbi.so libnss3.so \
  libnssutil3.so libsmime3.so libssl3.so libplc4.so libplds4.so libnspr4.so \
  libsqlite3.so.0 libpulse.so.0 libpulse-simple.so.0 libasound.so.2 \
  libgcc_s.so.1 libstdc++.so.6 libgio-2.0.so.0; do
  f=$(ls $ARM/$n 2>/dev/null | head -1); [ -n "$f" ] && echo "$f" >>"$L"
done
# transitive closure (read a stable snapshot, merge new deps, stop when stable)
sort -u "$L" >"$L.s"; mv "$L.s" "$L"
for i in 1 2 3 4 5 6; do
  prev=$(wc -l <"$L")
  while read -r l; do [ -e "$l" ] && collect "$l"; done <"$L" >"$L.new"
  cat "$L" "$L.new" | sort -u >"$L.m"; mv "$L.m" "$L"; rm -f "$L.new"
  [ "$(wc -l <"$L")" = "$prev" ] && break
done
echo "closure: $(wc -l <"$L") libs"
# Firefox's own (libxul.so, 161 MB) are in its tree already: not again in /lib.
while read -r l; do
  case "$l" in /usr/lib/firefox-esr/*) continue ;; esac
  [ -e "$l" ] && cp -Lu "$l" "$ROOT/lib/" 2>/dev/null
done <"$L"
cp -L $LD "$ROOT/lib/ld-linux-aarch64.so.1" || exit 1
# gx's own EGL/GLES (so firefox draws through OunceVK on the console)
for g in libEGL.so.1 libGLESv2.so.2; do
  [ -e /work/gx-out/sysroot/lib/$g ] && cp /work/gx-out/sysroot/lib/$g "$ROOT/lib/"
done

echo "== GTK/glib runtime data"
mkdir -p "$ROOT$ARM"
for d in gdk-pixbuf-2.0 gio gtk-3.0; do cp -a $ARM/$d "$ROOT$ARM/" 2>/dev/null; done
mkdir -p "$ROOT/usr/share/glib-2.0/schemas"
if [ -e /usr/share/glib-2.0/schemas/gschemas.compiled ]; then
  cp /usr/share/glib-2.0/schemas/gschemas.compiled "$ROOT/usr/share/glib-2.0/schemas/"
else
  cp /usr/share/glib-2.0/schemas/*.xml "$ROOT/usr/share/glib-2.0/schemas/" 2>/dev/null
  glib-compile-schemas "$ROOT/usr/share/glib-2.0/schemas" 2>/dev/null || true
fi
mkdir -p "$ROOT/usr/share/icons" "$ROOT/usr/share/fonts/truetype"
cp -a /usr/share/icons/hicolor "$ROOT/usr/share/icons/" 2>/dev/null || true
cp -a /usr/share/icons/Adwaita "$ROOT/usr/share/icons/" 2>/dev/null || true
cp -a /usr/share/mime "$ROOT/usr/share/" 2>/dev/null || true
cp -rL /usr/share/fonts/truetype "$ROOT/usr/share/fonts/" 2>/dev/null || true
cp -rL /etc/fonts "$ROOT/etc/" 2>/dev/null || true
# CJK (fonts-droid-fallback) and emoji (fonts-noto-color-emoji) come with the
# fonts above when installed; their cache, so that the first start does not
# scan them all.
mkdir -p "$ROOT/var/cache" && cp -a /var/cache/fontconfig "$ROOT/var/cache/" 2>/dev/null || true
cp -L /etc/ssl/certs/ca-certificates.crt "$ROOT/etc/ssl/certs/" 2>/dev/null || true

# The console's sound: gx's libasound in place of ALSA's (build-ff-asound.sh,
# with the gx sources in /tmp/gxsrc).
[ -d /tmp/gxsrc/guest ] && bash "$(dirname "$0")/build-ff-asound.sh"

# Startup script (autoconfig): SD-card preferences, no sandbox bar.
D="$(dirname "$0")/autoconfig"
if [ -d "$D" ]; then
  mkdir -p "$ROOT/usr/lib/firefox-esr/defaults/pref"
  cp "$D/autoconfig.js" "$ROOT/usr/lib/firefox-esr/defaults/pref/"
  cp "$D/mozilla.cfg" "$ROOT/usr/lib/firefox-esr/"
fi

# FFmpeg (Debian's arm64 libavcodec 59 and what it needs): H.264 and AAC.
bash "$(dirname "$0")/add-ffmpeg.sh"

# Firefox in French (firefox-esr-l10n-fr, installed in cnx-gx): its langpack
# with the application's extensions (prefs: intl.locale.requested).
if [ -e /usr/lib/firefox-esr/browser/extensions/langpack-fr@firefox-esr.mozilla.org.xpi ]; then
  mkdir -p "$ROOT/usr/lib/firefox-esr/browser/extensions"
  cp -L /usr/lib/firefox-esr/browser/extensions/langpack-fr@firefox-esr.mozilla.org.xpi     "$ROOT/usr/lib/firefox-esr/browser/extensions/"
fi

echo "== /etc basics"
echo "root:x:0:0:root:/root:/bin/sh" >"$ROOT/etc/passwd"
echo "root:x:0:" >"$ROOT/etc/group"
echo "127.0.0.1 localhost" >"$ROOT/etc/hosts"
echo "hosts: files dns" >"$ROOT/etc/nsswitch.conf"
echo "nameserver 10.0.2.3" >"$ROOT/etc/resolv.conf"
echo "0123456789abcdef0123456789abcdef" >"$ROOT/etc/machine-id"
if command -v xkbcli >/dev/null; then xkbcli compile-keymap --layout us >"$ROOT/usr/share/gx/keymap.xkb" 2>/dev/null || true; fi
# The overlay's other keyboard layouts (overlay.c's layouts[], wl.c's
# CDP_KEYMAP): keymap-<code>.xkb, the code and xkb's layout and variant.
if command -v xkbcli >/dev/null; then
  for spec in "us-intl us altgr-intl" "gb gb" "fr fr" "be be" "ch ch fr" "ca ca" "de de" "es es" "latam latam" \
              "it it" "pt pt" "br br" "nl nl" "se se" "no no" "dk dk" "fi fi" "pl pl" "ru ru" "jp jp"; do
    set -- $spec
    xkbcli compile-keymap --layout "$2" ${3:+--variant "$3"} >"$ROOT/usr/share/gx/keymap-$1.xkb" 2>/dev/null || true
  done
fi

# Mounted read only (host_nx.c): room for ext4's own tables, not for files.
size=$(( $(du -sm "$ROOT" | cut -f1) * 11 / 10 + 24 ))
rm -f "$IMAGE"
mke2fs -q -t ext4 -O ^has_journal -d "$ROOT" "$IMAGE" "${size}M" || exit 1
echo "$IMAGE: ${size} MB"
ls -la "$IMAGE"
echo "libs copied: $(ls "$ROOT/lib" | wc -l)"
