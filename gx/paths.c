/*
 * paths - where the program is on the SD card, and its files next to it.
 *
 * Nothing is at a fixed place: the program may be renamed and its folder moved
 * or renamed. Both the launcher and the browser (the same program, loaded
 * again) are told by the loader where they are: the first word of the
 * arguments. See paths.h.
 */
#include <switch.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "paths.h"

static char self[FS_MAX_PATH], dir[FS_MAX_PATH];

/* The loader's first word, as sdmc:/... ; 0 if it is not a file of the card. */
static int read_self(void)
{
	const char *args = envHasArgv() ? (const char *)envGetArgv() : NULL, *end = NULL;
	size_t n;

	if (!args)
		return 0;
	while (*args == ' ')
		args++;
	if (*args == '"') {
		end = strchr(++args, '"');
	} else {
		/* Not quoted, it may have spaces all the same: to the ".nro"
		 * that ends it. */
		for (const char *p = args; *p && !end; p++)
			if (!strncasecmp(p, ".nro", 4) && (!p[4] || p[4] == ' '))
				end = p + 4;
	}
	if (!end || end - args < 5 || strncasecmp(end - 4, ".nro", 4))
		return 0;
	n = end - args;
	if (n + 6 >= sizeof(self))
		return 0;
	if (!strncmp(args, "sdmc:/", 6))
		snprintf(self, sizeof(self), "%.*s", (int)n, args);
	else if (*args == '/')
		snprintf(self, sizeof(self), "sdmc:%.*s", (int)n, args);
	else
		return 0;
	return 1;
}

static int has_image(const char *where)
{
	char path[FS_MAX_PATH + 32];

	snprintf(path, sizeof(path), "%s/" GX_IMAGE, where);
	return !access(path, F_OK);
}

static void init(void)
{
	static int done;
	char *slash;

	if (done)
		return;
	done = 1;
	if (!read_self()) {
		snprintf(self, sizeof(self), GX_DEFAULT_DIR "/" GX_PROGRAM);
		snprintf(dir, sizeof(dir), GX_DEFAULT_DIR);
		return;
	}
	snprintf(dir, sizeof(dir), "%s", self);
	slash = strrchr(dir, '/');
	*slash = 0;   /* "sdmc:" for the card's root */
	if (has_image(dir))
		return;
	/* Not next to the image: it may have been put in the root or in
	 * /switch, whose own files the program's are not to be mixed with. */
	if (!strcmp(dir, "sdmc:") || !strcasecmp(dir, "sdmc:/switch")) {
		size_t n = strlen(dir);

		snprintf(dir + n, sizeof(dir) - n, "/firefox-ounce");
		if (!has_image(dir))
			snprintf(dir, sizeof(dir), GX_DEFAULT_DIR);
	}
}

const char *gx_self(void)
{
	init();
	return self;
}

const char *gx_app_dir(void)
{
	init();
	return dir;
}

/* Several may be in use at once, on several threads. */
static char *buffer(void)
{
	static char buffers[16][FS_MAX_PATH + 64];
	static unsigned next;

	return buffers[__atomic_fetch_add(&next, 1, __ATOMIC_SEQ_CST) % 16];
}

const char *gx_app_path(const char *name)
{
	char *out = buffer();

	snprintf(out, FS_MAX_PATH + 64, "%s/%s", gx_app_dir(), name);
	return out;
}

const char *gx_sd_path(const char *name)
{
	char *out = buffer();

	snprintf(out, FS_MAX_PATH + 64, "%s/%s", gx_app_dir() + 5 /* sdmc: */, name);
	return out;
}
