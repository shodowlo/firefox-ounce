#!/bin/bash
# libvulkan.so.1 for Firefox's WebGPU: the host's Vulkan (gx/guest/vulkan.c).
# Run in cnx-pc2; the result goes to the image's /lib (or the card, for tests).
set -e
SRC=${SRC:-/project/gx}
OUT=${OUT:-/work/ff-vulkan}
CC=${CC:-aarch64-linux-gnu-gcc}
mkdir -p "$OUT"
for f in GetInstanceProcAddr GetDeviceProcAddr EnumerateInstanceExtensionProperties \
	EnumerateDeviceExtensionProperties EnumerateInstanceLayerProperties; do
	echo "GX_THUNK(gxvk$f)"
done > "$OUT/vulkan.list"
$CC -O2 -g -Wall -shared -fPIC -Wl,-soname,libvulkan.so.1 -Wl,-Bsymbolic -DGX_LIST="\"$OUT/vulkan.list\"" \
	"$SRC/guest/hostlib.c" "$SRC/guest/vulkan.c" -o "$OUT/libvulkan.so.1"
ls -l "$OUT/libvulkan.so.1"
