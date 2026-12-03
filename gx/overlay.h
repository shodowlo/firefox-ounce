/*
 * overlay - the panel + opens over the browser: full screen, the way the
 * pad is used, the keyboard, quitting. See overlay.c.
 */
#ifndef GX_OVERLAY_H
#define GX_OVERLAY_H

#include <stdint.h>

/* What the user chose. */
enum {
	OVERLAY_NONE,
	OVERLAY_CLOSE,         /* the panel goes away, nothing else */
	OVERLAY_FULL_SCREEN,   /* full screen on or off */
	OVERLAY_ORIENTATION,   /* landscape or portrait, the other way */
	OVERLAY_KEYBOARD,      /* text to type into the page */
	OVERLAY_COPY,          /* what is selected, to the clipboard (Ctrl+C) */
	OVERLAY_PASTE,         /* the clipboard, where the text cursor is (Ctrl+V) */
	OVERLAY_QUIT,
	OVERLAY_LAUNCHER,      /* quit, and the launcher again */
	OVERLAY_PICKED,       /* a file was chosen in the file picker: overlay_picked() */
	OVERLAY_ZOOM_IN,       /* the page larger (Ctrl and the wheel) */
	OVERLAY_ZOOM_OUT,
	OVERLAY_ZOOM_RESET,    /* Ctrl+0 */
	OVERLAY_SETTINGS,      /* overlay_settings() changed: the host takes them up */
};

/* The file picker, for a page that asks for a file: the SD card's folders
 * and files. Open, overlay_is_open() is 1 and overlay_pad() and
 * overlay_touch() are its; the file chosen is a path of the card
 * ("sdmc:/..."). */
void overlay_picker_open(void);
const char *overlay_picked(void);

/* Called from the thread that reads the pad. full_screen: whether the window
 * fills the screen now. */
void overlay_open(int full_screen);
void overlay_close(void);
int overlay_is_open(void);
/* Buttons just pressed (libnx's HidNpadButton_*), or a finger put down at
 * (x, y): what they chose. */
int overlay_pad(uint64_t down);
int overlay_touch(int x, int y);
/* The window filled the screen or stopped: drawn again if it changed. */
void overlay_full_screen(int full_screen);
/* What the pad is for the page, chosen in the panel. */
enum {
	OVERLAY_BROWSER,      /* touch, and the pad to move between links */
	OVERLAY_KEYBOARD_MOUSE, /* a keyboard and a mouse, by the bindings */
	OVERLAY_CONTROLLER,   /* a game controller (the Gamepad API) */
};
int overlay_mode(void);
void overlay_set_mode(int mode);
/* The keyboard and mouse mode's bindings, to show them: a key per input of
 * keys.h (GX_INPUTS of them). */
void overlay_bindings(const int *keys);

/* The settings of the panel's Settings page, kept in overlay.cfg by the app
 * (read at the first call). Speeds and volumes in percent. */
struct overlay_settings {
	int mouse_speed;        /* a USB mouse */
	int joycon_speed;       /* a Joy-Con slid as a mouse */
	int stick_speed;        /* the pointer the left stick moves */
	int scroll_speed;       /* the right stick and the Joy-Con's stick */
	int reverse_scroll;     /* 1: the page goes the way the stick is pushed */
	int pointer_size;       /* 0 small, 1 normal, 2 large, 3 larger */
	int layout;             /* a USB keyboard's layout: overlay_layout_code() */
	int microphone;         /* 0: pages are told there is none */
	int mic_volume;
	int volume;             /* what Firefox plays */
};
const struct overlay_settings *overlay_settings(void);
/* A layout's name in xkb's terms, as the guest's key maps are named
 * (/usr/share/gx/keymap-<code>.xkb; "us", keymap.xkb). */
const char *overlay_layout_code(int layout);
/* What the host shows of itself on the Settings page (memory). */
void overlay_info(const char *line);
/* A badge in the screen's top right corner while a page listens (the
 * microphone), for glwin.c; NULL when there is none. */
const uint32_t *overlay_badge(int *x, int *y, int *width, int *height, unsigned *serial);
void overlay_badge_on(int on);

/* The mouse pointer's picture (an arrow, its tip at the top left corner). */
const uint32_t *overlay_cursor(int *width, int *height);

/* For glwin.c (struct glwin_host): the picture, while the panel is open. */
const uint32_t *overlay_picture(int *x, int *y, int *width, int *height, unsigned *serial);

#endif
