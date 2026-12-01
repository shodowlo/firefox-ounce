#!/bin/bash
# Runs firefox-full.ext4 under gx on the PC (cnx-pc2), Switch-2-like (no
# shared memory). Frames go to $O/frames. Usage: run-pc.sh <secs> <log> [extra gx flags...]
O=/work/firefox-out
secs=$1; log=$2; shift 2
cp $O/profile-ff.ext4 $O/profile-ff-pc.ext4; rm -rf $O/frames; mkdir -p $O/frames
export GX_NO_SHARED=1 GX_FRAMES=$O/frames GX_FRAME=$O/frames/gl-last.ppm
timeout -s KILL $secs qemu-aarch64-static /work/gx-out-ff/gx "$@" -n -w -p $O/profile-ff-pc.ext4 \
 -e XDG_RUNTIME_DIR=/run -e WAYLAND_DISPLAY=wayland-0 \
 -e MOZ_CRASHREPORTER_DISABLE=1 -e MOZ_DISABLE_CONTENT_SANDBOX=1 -e MOZ_DISABLE_RDD_SANDBOX=1 \
 -e MOZ_DISABLE_SOCKET_PROCESS_SANDBOX=1 -e MOZ_DISABLE_GMP_SANDBOX=1 -e MOZ_DISABLE_UTILITY_SANDBOX=1 \
 -e MOZ_ENABLE_WAYLAND=1 ${FFENV:-} \
 $O/firefox-full.ext4 /usr/lib/firefox-esr/firefox-esr --profile /root/ffprofile --no-remote ${URL:-about:blank} > $O/$log 2>&1
for p in /proc/[0-9]*; do case "$(tr '\0' ' ' < $p/cmdline 2>/dev/null)" in qemu-aarch64-static*) kill -9 ${p#/proc/};; esac; done
echo "frames: $(ls $O/frames | wc -l)"
