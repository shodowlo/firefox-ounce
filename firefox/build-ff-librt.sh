#!/bin/bash
# librt.so.1 for the guest: empty (glibc has had what was in it since 2.34).
# Run in cnx-pc2.
set -e
echo 'int gx_librt_is_empty;' | ${CC:-aarch64-linux-gnu-gcc} -O2 -shared -fPIC -nostdlib -Wl,-soname,librt.so.1 -Wl,-z,max-page-size=65536 -x c - -o "${OUT:-/tmp/librt.so.1}"
ls -l "${OUT:-/tmp/librt.so.1}"
