#!/bin/sh
# The FFmpeg of the image (libavcodec.so.59, libavutil.so.57): FFmpeg 5.1.6 with
# the decoders pages use and no other library, so that each process that decodes
# loads little code. Run from its sources; what it installs replaces Debian's.
set -e
./configure --prefix="${PREFIX:-/work/minff/inst}" --arch=aarch64 --target-os=linux \
	--enable-cross-compile --cross-prefix=aarch64-linux-gnu- \
	--enable-shared --disable-static --disable-autodetect --disable-everything \
	--disable-programs --disable-doc --disable-avdevice --disable-avformat \
	--disable-swscale --disable-swresample --disable-avfilter --disable-postproc \
	--disable-network \
	--enable-decoder='h264,aac,aac_latm,mp3,mp3float,flac,vorbis,opus,vp8,vp9' \
	--enable-parser='h264,aac,aac_latm,mpegaudio,flac,vorbis,opus,vp8,vp9' \
	--enable-bsf='h264_mp4toannexb,aac_adtstoasc,vp9_superframe,vp9_superframe_split' \
	--enable-pic --enable-optimizations --disable-debug
make -j"$(nproc)"
make install
