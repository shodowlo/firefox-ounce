/*
 * paths - where the program is on the SD card, and its files next to it.
 */
#ifndef GX_PATHS_H
#define GX_PATHS_H

/* The names it is given out under. The program may have another one, and the
 * folder be elsewhere (paths.c); the image's and the profile's are these. */
#define GX_DEFAULT_DIR "sdmc:/switch/firefox-ounce"
#define GX_PROGRAM "firefox-ounce.nro"
#define GX_IMAGE "firefox-full.ext4"
#define GX_PROFILE "profile.ext4"
#define GX_LOG "firefox-ounce.log"

/* This program's own file: sdmc:/... */
const char *gx_self(void);
/* The folder of its files: sdmc:/..., no / at the end. */
const char *gx_app_dir(void);
/* A file of that folder, as sdmc:/... or as the card's own /... (for fs).
 * In a buffer used again after some calls: not to be kept. */
const char *gx_app_path(const char *name);
const char *gx_sd_path(const char *name);

#endif
