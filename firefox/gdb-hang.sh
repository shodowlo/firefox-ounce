#!/bin/bash
# Runs firefox under gx on the PC with qemu's gdb stub, interrupts after $1 s
# and prints every thread's backtrace (gx's frames only make sense).
O=/work/firefox-out
cp $O/profile-ff.ext4 $O/profile-ff-pc.ext4
export GX_NO_SHARED=1
qemu-aarch64-static -g 1234 /work/gx-out-ff/gx -n -w -p $O/profile-ff-pc.ext4 \
 -e XDG_RUNTIME_DIR=/run -e WAYLAND_DISPLAY=wayland-0 -e MOZ_CRASHREPORTER_DISABLE=1 \
 -e MOZ_DISABLE_CONTENT_SANDBOX=1 -e MOZ_ENABLE_WAYLAND=1 \
 $O/firefox-full.ext4 /usr/lib/firefox-esr/firefox-esr --profile /root/ffprofile --no-remote about:blank > $O/gdbrun.log 2>&1 &
sleep 2
cat > /tmp/cmds <<'G'
set pagination off
set confirm off
target remote :1234
continue
info threads
thread apply all bt 12
G
timeout -s INT $1 gdb-multiarch -batch -x /tmp/cmds /work/gx-out-ff/gx > $O/gdb.txt 2>&1
sleep 3
for p in /proc/[0-9]*; do case "$(tr '\0' ' ' < $p/cmdline 2>/dev/null)" in qemu-aarch64-static*|gdb-multiarch*) kill -9 ${p#/proc/};; esac; done
grep -c "^Thread\|^\* " $O/gdb.txt
