/*
 * overlay - the panel + opens over the browser.
 *
 * Drawn by the processor, with the console's system font (FreeType), into a
 * picture the size of the screen: the page dimmed, and a panel in the middle
 * with what can be done. glwin.c lays that picture over the windows each time
 * it draws the screen, and the page is made to draw itself at every frame
 * while the panel is open (cdp_repaint()), or a page that does not change
 * would never show it.
 *
 * Everything here but overlay_picture() runs on the thread that reads the pad
 * (wl.c's). The picture is drawn into one of two buffers and then handed
 * over, so that the thread that draws the screen does not take one half
 * drawn.
 */
#include <switch.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include "overlay.h"
#include "keys.h"
#include "wl.h"
#include "paths.h"

/* The screen as the page has it, in the window's units: landscape or
 * portrait (wl.h). Everything is laid out in those units and drawn at the
 * screen's own size, wl_scale pixels to the unit (1920 x 1080 on a TV and
 * on the Switch 2): the shapes and the text at that size, sharp, rather than
 * a picture of 1280 x 720 made larger. The buffers hold the largest. */
#define W wl_width
#define H wl_height
#define MAX_SCALE 1.5f
#define PIXELS ((int)(WL_SCREEN_WIDTH * MAX_SCALE) * (int)(WL_SCREEN_HEIGHT * MAX_SCALE))

/* RGBA in memory, R first; colours multiplied by their opacity. */
#define RGB(r, g, b) (0xFF000000u | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))

static const uint32_t SURFACE = RGB(0x24, 0x28, 0x33), SURFACE_HI = RGB(0x2E, 0x33, 0x40);
/* A button not chosen: seen on a row, chosen (SURFACE_HI) or not. */
static const uint32_t BUTTON = RGB(0x40, 0x46, 0x56);
static const uint32_t TEXT = RGB(0xE8, 0xEA, 0xF0), TEXT_DIM = RGB(0x9A, 0xA0, 0xAE);
static const uint32_t ACCENT = RGB(0x8A, 0xB4, 0xF8), ACCENT_DARK = RGB(0x1F, 0x3B, 0x63);

static uint32_t *buffers[2], *pixels;
static int buffer_w[2], buffer_h[2];   /* each one's picture, in pixels */
static uint32_t *shown;            /* what overlay_picture() hands out; NULL when closed */
static unsigned serial;

/* The picture being drawn: pixels to the unit, and its size in pixels. */
static float scale = 1;
static int pw, ph;

/* ---------- drawing ---------- */

/* Starts a picture in the buffer not shown, at the screen's scale, the page
 * under it dimmed: black at 60%. */
static void begin_picture(void)
{
	int b = shown == buffers[0];

	scale = wl_scale < 1 ? 1 : wl_scale > MAX_SCALE ? MAX_SCALE : wl_scale;
	pw = (int)(W * scale + 0.5f);
	ph = (int)(H * scale + 0.5f);
	pixels = buffers[b];
	buffer_w[b] = pw;
	buffer_h[b] = ph;
	for (int i = 0; i < pw * ph; i++)
		pixels[i] = 0x99000000u;
}

/* A pixel of the picture. */
static inline void blend_px(int x, int y, uint32_t c, int a)
{
	uint32_t d, out = 0;

	if (x < 0 || y < 0 || x >= pw || y >= ph || a <= 0)
		return;
	if (a >= 255) {
		pixels[y * pw + x] = c;
		return;
	}
	d = pixels[y * pw + x];
	for (int s = 0; s < 32; s += 8)
		out |= ((((c >> s) & 0xFF) * a + ((d >> s) & 0xFF) * (255 - a)) / 255) << s;
	pixels[y * pw + x] = out;
}

/* In pixels, a length in units. */
static inline int px(int v)
{
	return (int)(v * scale + 0.5f);
}

static void rrect(int x, int y, int w, int h, int r, uint32_t c)
{
	/* In units; the pixels it covers, its corners as much larger. */
	w = px(x + w) - px(x);
	h = px(y + h) - px(y);
	x = px(x);
	y = px(y);
	r = px(r);
	if (r * 2 > h)
		r = h / 2;
	if (r * 2 > w)
		r = w / 2;
	for (int j = 0; j < h; j++)
		for (int i = 0; i < w; i++) {
			int dx = i < r ? r - i : i >= w - r ? i - (w - r - 1) : 0;
			int dy = j < r ? r - j : j >= h - r ? j - (h - r - 1) : 0;
			int a = 255;

			if (dx && dy) {
				float d = sqrtf((dx - 0.5f) * (dx - 0.5f) + (dy - 0.5f) * (dy - 0.5f));

				if (d > r)
					continue;
				if (d > r - 1)
					a = (int)((r - d) * 255);
			}
			blend_px(x + i, y + j, c, a);
		}
}

/* In units; drawn in pixels. */
static void circle(float cx, float cy, float r, uint32_t c)
{
	cx *= scale;
	cy *= scale;
	r *= scale;
	for (int y = (int)(cy - r - 1); y <= (int)(cy + r + 1); y++)
		for (int x = (int)(cx - r - 1); x <= (int)(cx + r + 1); x++) {
			float d = sqrtf((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy));

			if (d < r + 0.5f)
				blend_px(x, y, c, d < r - 0.5f ? 255 : (int)((r + 0.5f - d) * 255));
		}
}

static void switch_widget(int x, int y, int on)
{
	rrect(x, y, 64, 36, 18, on ? ACCENT : SURFACE_HI);
	if (!on)
		rrect(x + 2, y + 2, 60, 32, 16, RGB(0x3A, 0x3F, 0x4C));
	circle(on ? x + 46 : x + 18, y + 18, on ? 13 : 10, on ? ACCENT_DARK : TEXT_DIM);
}

/* ---------- text ---------- */

static FT_Library ft;
static FT_Face face;
static int have_font = -1;   /* not tried yet */

struct glyph {
	int size;
	uint32_t cp;
	int w, h, left, top, adv;
	unsigned char *bits;
};
#define GLYPHS 512
static struct glyph glyphs[GLYPHS];

static int font(void)
{
	PlFontData data;

	if (have_font < 0)
		have_font = R_SUCCEEDED(plInitialize(PlServiceType_User)) &&
			    R_SUCCEEDED(plGetSharedFontByType(&data, PlSharedFontType_Standard)) &&
			    !FT_Init_FreeType(&ft) && !FT_New_Memory_Face(ft, data.address, data.size, 0, &face);
	return have_font;
}

static struct glyph *glyph(uint32_t cp, int size)
{
	unsigned h = (cp * 31 + size * 131) % GLYPHS;

	if (!font())
		return NULL;
	for (int i = 0; i < GLYPHS; i++, h = (h + 1) % GLYPHS) {
		struct glyph *g = &glyphs[h];

		if (g->size == size && g->cp == cp)
			return g;
		if (!g->size) {
			FT_Set_Pixel_Sizes(face, 0, size);
			if (FT_Load_Char(face, cp, FT_LOAD_RENDER))
				return NULL;
			g->bits = malloc(face->glyph->bitmap.width * face->glyph->bitmap.rows + 1);
			if (!g->bits)
				return NULL;
			g->size = size;
			g->cp = cp;
			g->w = face->glyph->bitmap.width;
			g->h = face->glyph->bitmap.rows;
			g->left = face->glyph->bitmap_left;
			g->top = face->glyph->bitmap_top;
			g->adv = face->glyph->advance.x >> 6;
			for (int y = 0; y < g->h; y++)
				memcpy(g->bits + y * g->w, face->glyph->bitmap.buffer + y * face->glyph->bitmap.pitch,
				       g->w);
			return g;
		}
	}
	return NULL;
}

/* The next character of UTF-8 (file names have any). */
static uint32_t next_cp(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	uint32_t cp = *p++;

	if (cp >= 0xF0 && p[0] && p[1] && p[2]) {
		cp = ((cp & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63);
		p += 3;
	} else if (cp >= 0xE0 && p[0] && p[1]) {
		cp = ((cp & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63);
		p += 2;
	} else if (cp >= 0xC0 && p[0]) {
		cp = ((cp & 31) << 6) | (p[0] & 63);
		p++;
	}
	*s = (const char *)p;
	return cp;
}

/* In pixels, the text made at size in units. */
static int text_width_px(const char *s, int size)
{
	int w = 0;

	size = px(size);
	while (*s) {
		struct glyph *g = glyph(next_cp(&s), size);

		if (g)
			w += g->adv;
	}
	return w;
}

/* In units. */
static int text_width(const char *s, int size)
{
	return (int)(text_width_px(s, size) / scale + 0.99f);
}

enum { LEFT, CENTER, RIGHT };

/* y is the baseline; in units, the text made in pixels at its size. */
static void text(int x, int y, int size, uint32_t c, int align, const char *s)
{
	int w = align != LEFT ? text_width_px(s, size) : 0;

	x = px(x);
	y = px(y);
	size = px(size);
	if (align != LEFT)
		x -= align == CENTER ? w / 2 : w;
	while (*s) {
		struct glyph *g = glyph(next_cp(&s), size);

		if (!g)
			continue;
		for (int j = 0; j < g->h; j++)
			for (int i = 0; i < g->w; i++)
				blend_px(x + g->left + i, y - g->top + j, c, g->bits[j * g->w + i]);
		x += g->adv;
	}
}

/* ---------- the panel ---------- */

enum { R_FULL_SCREEN, R_SCREEN, R_CONTROLS, R_SETTINGS, R_KEYBOARD, R_CLIPBOARD, R_QUIT, ROWS };

#define PANEL_W (W < 900 ? W - 40 : 1000)
#define TITLE_H 80
#define ROW_H 60   /* seven rows and the keys' help in 720 */
#define HELP_COLUMNS (W < 900 ? 2 : 4)
#define HELP_LINE 21
#define FOOT_H 60

static int open_now, focus, full_screen, mode;
static int clip_focus;   /* the Clipboard row's button: 0 Copy, 1 Paste */
static int quit_focus = 1;   /* the last row's: 0 the launcher, 1 Quit */
/* Both buttons: on the Switch 2 the program goes back to the Homebrew loader,
 * which starts the launcher or hbmenu (host_nx.c, loader_return()). */
#define FIRST_QUIT_BUTTON 0
static int bindings[GX_INPUTS];

static const char *const controller_help[] = {
	"Pages see the pad as a game controller, Xbox style:",
	"B, A, Y and X are its A, B, X and Y.",
	"Hold + to open this menu (a short press is Start).",
};
#define CONTROLLER_LINES 3

/* The key and mouse help: the right stick first, then what can be bound. */
#define HELP_ITEMS (GX_INPUTS + 1)

static int help_h(void)
{
	if (mode == OVERLAY_KEYBOARD_MOUSE)
		return 50 + (HELP_ITEMS + HELP_COLUMNS - 1) / HELP_COLUMNS * HELP_LINE;
	if (mode == OVERLAY_CONTROLLER)
		return 50 + CONTROLLER_LINES * HELP_LINE;
	return 0;
}

static int panel_h(void)
{
	return TITLE_H + ROWS * ROW_H + help_h() + FOOT_H;
}

static int panel_x(void)
{
	return (W - PANEL_W) / 2;
}

static int panel_y(void)
{
	return (H - panel_h()) / 2;
}

static int row_y(int i)
{
	return panel_y() + TITLE_H + i * ROW_H;
}

static void row(int i, const char *title, const char *sub)
{
	int x = panel_x(), y = row_y(i);

	if (focus == i)
		rrect(x + 16, y, PANEL_W - 32, ROW_H - 6, 18, SURFACE_HI);
	text(x + 44, y + 27, 24, TEXT, LEFT, title);
	text(x + 44, y + 48, 17, TEXT_DIM, LEFT, sub);
}

static void draw(void);

/* ---------- the Settings page ---------- */

/*
 * The panel's second page: speeds, the keyboard's layout, the microphone,
 * the sound, the page's zoom. Left and right (or A) change a row; B goes
 * back to the first page. What changes is written to overlay.cfg at once
 * and said to the host (OVERLAY_SETTINGS), which takes it up.
 */
enum { S_MOUSE, S_JOYCON, S_STICK, S_SCROLL, S_REVERSE, S_POINTER, S_LAYOUT, S_MIC, S_MIC_VOLUME,
       S_VOLUME, S_ZOOM, S_INFO, SROWS };
#define S_TITLE_H 64
#define S_ROW_H 46
#define S_FOOT_H 46

static struct overlay_settings set = { 100, 100, 100, 100, 0, 1, 0, 1, 100, 100 };

/* The USB keyboard's layouts: their key maps were made with the guest's root
 * (firefox/build-firefox.sh). */
static const struct {
	const char *code, *name;
} layouts[] = {
	{ "us", "English (US)" },
	{ "us-intl", "English (US, international)" },
	{ "gb", "English (UK)" },
	{ "fr", "French (AZERTY)" },
	{ "be", "Belgian (AZERTY)" },
	{ "ch", "Swiss French (QWERTZ)" },
	{ "ca", "Canadian French" },
	{ "de", "German (QWERTZ)" },
	{ "es", "Spanish" },
	{ "latam", "Latin American" },
	{ "it", "Italian" },
	{ "pt", "Portuguese" },
	{ "br", "Brazilian (ABNT2)" },
	{ "nl", "Dutch" },
	{ "se", "Swedish" },
	{ "no", "Norwegian" },
	{ "dk", "Danish" },
	{ "fi", "Finnish" },
	{ "pl", "Polish" },
	{ "ru", "Russian" },
	{ "jp", "Japanese" },
};
#define LAYOUTS (int)(sizeof(layouts) / sizeof(layouts[0]))

const char *overlay_layout_code(int layout)
{
	return layouts[layout >= 0 && layout < LAYOUTS ? layout : 0].code;
}
static int set_loaded, page, sfocus, zoom_focus = 2;
static char info_line[160];

static const struct {
	const char *key;
	int *value;
	int low, high, step;
} set_fields[] = {
	{ "mouse_speed", &set.mouse_speed, 25, 300, 25 },
	{ "joycon_speed", &set.joycon_speed, 25, 300, 25 },
	{ "stick_speed", &set.stick_speed, 25, 300, 25 },
	{ "scroll_speed", &set.scroll_speed, 25, 300, 25 },
	{ "reverse_scroll", &set.reverse_scroll, 0, 1, 1 },
	{ "pointer_size", &set.pointer_size, 0, 3, 1 },
	{ "keyboard", &set.layout, 0, LAYOUTS - 1, 1 },
	{ "microphone", &set.microphone, 0, 1, 1 },
	{ "mic_volume", &set.mic_volume, 25, 400, 25 },
	{ "volume", &set.volume, 0, 100, 10 },
};
#define SET_FIELDS (int)(sizeof(set_fields) / sizeof(set_fields[0]))

static void settings_load(void)
{
	FILE *f;
	char line[128];

	set_loaded = 1;
	f = fopen(gx_app_path("overlay.cfg"), "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *eq = strchr(line, '=');

		if (!eq)
			continue;
		*eq = 0;
		if (!strcmp(line, "azerty") && atoi(eq + 1) == 1)
			set.layout = 3;   /* from before the layouts: French */
		for (int i = 0; i < SET_FIELDS; i++)
			if (!strcmp(line, set_fields[i].key)) {
				int v = atoi(eq + 1);

				if (v >= set_fields[i].low && v <= set_fields[i].high)
					*set_fields[i].value = v;
			}
	}
	fclose(f);
}

static void settings_save(void)
{
	FILE *f = fopen(gx_app_path("overlay.cfg"), "w");

	if (!f)
		return;
	for (int i = 0; i < SET_FIELDS; i++)
		fprintf(f, "%s=%d\n", set_fields[i].key, *set_fields[i].value);
	fclose(f);
}

const struct overlay_settings *overlay_settings(void)
{
	if (!set_loaded)
		settings_load();
	return &set;
}

void overlay_info(const char *line)
{
	snprintf(info_line, sizeof(info_line), "%s", line);
}

static int srow_y(int i)
{
	return (H - (S_TITLE_H + SROWS * S_ROW_H + S_FOOT_H)) / 2 + S_TITLE_H + i * S_ROW_H;
}

/* A row's value, said on its right; a switch for one of two. */
static void settings_row(int i, const char *title, const char *value, int is_switch, int on)
{
	int x = panel_x(), y = srow_y(i);

	if (sfocus == i)
		rrect(x + 16, y, PANEL_W - 32, S_ROW_H - 4, 16, SURFACE_HI);
	text(x + 44, y + 29, 22, i == S_INFO ? TEXT_DIM : TEXT, LEFT, title);
	if (is_switch)
		switch_widget(x + PANEL_W - 44 - 64, y + 5, on);
	else if (value)
		text(x + PANEL_W - 44, y + 29, 21, ACCENT, RIGHT, value);
}

static void draw_settings(void)
{
	static const char *const sizes[] = { "< Small >", "< Normal >", "< Large >", "< Larger >" };
	int x = panel_x(), top = srow_y(0) - S_TITLE_H, h = S_TITLE_H + SROWS * S_ROW_H + S_FOOT_H;
	char v[64];

	begin_picture();
	rrect(x, top, PANEL_W, h, 28, SURFACE);
	text(x + 44, top + 46, 28, TEXT, LEFT, "Settings");
#define PERCENT(row, title, field) \
	snprintf(v, sizeof(v), "< %d%% >", set.field); \
	settings_row(row, title, v, 0, 0)
	PERCENT(S_MOUSE, "USB mouse speed", mouse_speed);
	PERCENT(S_JOYCON, "Joy-Con mouse speed", joycon_speed);
	PERCENT(S_STICK, "Stick pointer speed", stick_speed);
	PERCENT(S_SCROLL, "Scroll speed (sticks)", scroll_speed);
	settings_row(S_REVERSE, "Reverse scrolling", NULL, 1, set.reverse_scroll);
	settings_row(S_POINTER, "Pointer size", sizes[set.pointer_size], 0, 0);
	snprintf(v, sizeof(v), "< %s >", layouts[set.layout].name);
	settings_row(S_LAYOUT, "USB keyboard layout", v, 0, 0);
	settings_row(S_MIC, "Microphone", NULL, 1, set.microphone);
	PERCENT(S_MIC_VOLUME, "Microphone volume", mic_volume);
	PERCENT(S_VOLUME, "Sound volume", volume);
#undef PERCENT
	settings_row(S_ZOOM, "Page zoom", NULL, 0, 0);
	for (int i = 0; i < 3; i++) {
		static const char *const names[] = { "-", "Reset", "+" };
		int bw = i == 1 ? 96 : 56, bx = x + PANEL_W - 44 - (i == 0 ? 56 + 8 + 96 + 8 + 56 : i == 1 ? 96 + 8 + 56 : 56);
		int by = srow_y(S_ZOOM) + 6, on = sfocus == S_ZOOM && zoom_focus == i;

		rrect(bx, by, bw, 32, 16, on ? ACCENT : BUTTON);
		text(bx + bw / 2, by + 23, 20, on ? ACCENT_DARK : TEXT, CENTER, names[i]);
	}
	settings_row(S_INFO, info_line[0] ? info_line : "-", NULL, 0, 0);
	text(x + PANEL_W / 2, top + h - 17, 18, TEXT_DIM, CENTER, "Left / right  Change        B  Back        +  Close");
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
}

/* A row turned one step (-1 or 1); its field's index, or -1 if none. wrap:
 * past the top, round to the bottom (A); else it stays there. */
static int settings_step(int i, int step, int wrap)
{
	int f = i <= S_VOLUME ? i : -1;

	if (f < 0)
		return -1;
	{
		int *p = set_fields[f].value, lo = set_fields[f].low, hi = set_fields[f].high, st = set_fields[f].step;

		if (hi - lo == st)   /* one of two: either way turns it */
			*p = *p == lo ? hi : lo;
		else if (*p + step * st > hi)
			*p = wrap && *p == hi ? lo : hi;   /* A past the top: round again */
		else if (*p + step * st < lo)
			*p = lo;
		else
			*p += step * st;
	}
	settings_save();
	return f;
}

static int settings_zoom(void)
{
	return zoom_focus == 0 ? OVERLAY_ZOOM_OUT : zoom_focus == 1 ? OVERLAY_ZOOM_RESET : OVERLAY_ZOOM_IN;
}

static int settings_pad(uint64_t down)
{
	if (down & HidNpadButton_Plus)
		return OVERLAY_CLOSE;
	if (down & HidNpadButton_B) {
		page = 0;
		draw();
		return OVERLAY_NONE;
	}
	if (down & (HidNpadButton_AnyUp | HidNpadButton_StickRUp)) {
		sfocus = (sfocus + S_INFO - 1) % S_INFO;   /* the last row, the information, is not chosen */
	} else if (down & (HidNpadButton_AnyDown | HidNpadButton_StickRDown)) {
		sfocus = (sfocus + 1) % S_INFO;
	} else if (sfocus == S_ZOOM && (down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight))) {
		zoom_focus += (down & HidNpadButton_AnyLeft) ? -1 : 1;
		zoom_focus = zoom_focus < 0 ? 0 : zoom_focus > 2 ? 2 : zoom_focus;
	} else if (sfocus == S_ZOOM && (down & HidNpadButton_A)) {
		return settings_zoom();
	} else if (down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight | HidNpadButton_A)) {
		if (settings_step(sfocus, (down & HidNpadButton_AnyLeft) ? -1 : 1, !!(down & HidNpadButton_A)) < 0)
			return OVERLAY_NONE;
		draw_settings();
		return OVERLAY_SETTINGS;
	} else {
		return OVERLAY_NONE;
	}
	draw_settings();
	return OVERLAY_NONE;
}

static int settings_touch(int x, int y)
{
	int right = panel_x() + PANEL_W - 44, top = srow_y(0) - S_TITLE_H;

	if (x < panel_x() || x >= panel_x() + PANEL_W || y < top || y >= srow_y(SROWS) + S_FOOT_H)
		return OVERLAY_CLOSE;
	for (int i = 0; i < S_INFO; i++)
		if (y >= srow_y(i) && y < srow_y(i) + S_ROW_H) {
			sfocus = i;
			if (i == S_ZOOM) {
				if (x < right - 56 - 8 - 96 - 8 - 56) {
					draw_settings();
					return OVERLAY_NONE;
				}
				zoom_focus = x >= right - 56 ? 2 : x >= right - 56 - 8 - 96 ? 1 : 0;
				draw_settings();
				return settings_zoom();
			}
			/* The value's right half turns it up, the rest of the row's
			 * right part down; a switch, either. */
			if (x < right - 320) {
				draw_settings();
				return OVERLAY_NONE;
			}
			settings_step(i, x >= right - 60 ? 1 : -1, 0);
			draw_settings();
			return OVERLAY_SETTINGS;
		}
	return OVERLAY_NONE;
}

/* ---------- the microphone's badge ---------- */

#define BADGE 40   /* units */
static int badge_on;
static unsigned badge_serial;

void overlay_badge_on(int on)
{
	if (badge_on != !!on) {
		badge_on = !!on;
		badge_serial++;
	}
}

/* A red disc and a microphone in white, at the screen's scale (at most
 * 1.5, as the pointer: glwin.c makes it larger past that). */
const uint32_t *overlay_badge(int *x, int *y, int *width, int *height, unsigned *serial_out)
{
	static uint32_t pic[(BADGE * 3 / 2 + 1) * (BADGE * 3 / 2 + 1)];   /* MAX_SCALE: 1.5 */
	static float made;
	static int n;
	float s = wl_scale > MAX_SCALE ? MAX_SCALE : wl_scale < 1 ? 1 : wl_scale;

	if (!badge_on)
		return NULL;
	if (made != s) {
		n = (int)(BADGE * s);
		for (int j = 0; j < n; j++)
			for (int i = 0; i < n; i++) {
				float u = (i + 0.5f) / s, v = (j + 0.5f) / s;   /* in units, 0 to BADGE */
				float d = hypotf(u - BADGE / 2.0f, v - BADGE / 2.0f);
				float a = d < BADGE / 2.0f - 1 ? 1 : d < BADGE / 2.0f ? BADGE / 2.0f - d : 0;
				int white = 0;

				/* The capsule (x 15 to 25, y 8 to 24), the cup under it
				 * and the stand. */
				if (u >= 16 && u <= 24 && v >= 8 && v <= 24 && hypotf(u - 20, v < 12 ? v - 12 : v > 20 ? v - 20 : 0) <= 4)
					white = 1;
				if (fabsf(hypotf(u - 20, v - 20) - 7) < 1.2f && v >= 20)
					white = 1;
				if (u >= 19 && u <= 21 && v >= 27 && v <= 31)
					white = 1;
				if (u >= 15 && u <= 25 && v >= 30.5f && v <= 32)
					white = 1;
				uint32_t c = white ? 0xFFFFFFFFu : RGB(0xD9, 0x30, 0x25);
				uint32_t al = (uint32_t)(a * 230);

				/* Colours multiplied by their opacity. */
				pic[j * n + i] = al << 24 | (((c >> 16 & 0xFF) * al / 255) << 16) |
						 (((c >> 8 & 0xFF) * al / 255) << 8) | ((c & 0xFF) * al / 255);
			}
		made = s;
		badge_serial++;
	}
	*x = W - BADGE - 16;
	*y = 16;
	*width = *height = n;
	*serial_out = badge_serial;
	return pic;
}

static void draw(void)
{
	int x = panel_x(), y = panel_y(), h = panel_h();

	if (page) {
		draw_settings();
		return;
	}
	begin_picture();
	rrect(x, y, PANEL_W, h, 28, SURFACE);
	text(x + 44, y + 54, 30, TEXT, LEFT, "Firefox Ounce");

	row(R_FULL_SCREEN, "Full screen", full_screen ? "The page fills the screen" : "With the address bar");
	switch_widget(x + PANEL_W - 44 - 64, row_y(R_FULL_SCREEN) + 9, full_screen);
	row(R_SCREEN, "Screen", wl_portrait() ? "Hold the console turned, its left side up" : "As the console is held");
	text(x + PANEL_W - 44, row_y(R_SCREEN) + 36, 22, ACCENT, RIGHT, wl_portrait() ? "< Portrait >" : "< Landscape >");
	static const char *const mode_text[][2] = {
		{ "Touch, and the pad for links", "< Browser >" },
		{ "The pad is a keyboard and a mouse", "< Keyboard & mouse >" },
		{ "The pad is a game controller for the page", "< Controller >" },
	};

	row(R_CONTROLS, "Controls", mode_text[mode][0]);
	text(x + PANEL_W - 44, row_y(R_CONTROLS) + 36, 22, ACCENT, RIGHT, mode_text[mode][1]);
	row(R_SETTINGS, "Settings", "Pointer and scroll speeds, keyboard, microphone, sound");
	text(x + PANEL_W - 44, row_y(R_SETTINGS) + 36, 22, ACCENT, RIGHT, ">");
	row(R_KEYBOARD, "Keyboard", "Type text into the page");
	/* Shorter when the panel is narrow (portrait): its buttons take room. */
	row(R_CLIPBOARD, "Clipboard",
	    W < 900 ? "Copy, or paste at the cursor" : "Copy what is selected, paste where the text cursor is");
	for (int i = 0; i < 2; i++) {
		int bx = x + PANEL_W - 44 - (2 - i) * 120 + 10, by = row_y(R_CLIPBOARD) + 10;
		int on = focus == R_CLIPBOARD && clip_focus == i;

		rrect(bx, by, 110, 36, 18, on ? ACCENT : BUTTON);
		text(bx + 55, by + 25, 20, on ? ACCENT_DARK : TEXT, CENTER, i ? "Paste" : "Copy");
	}
	row(R_QUIT, "Leave", FIRST_QUIT_BUTTON ? "Close Firefox Ounce" :
			     W < 900 ? "To the launcher, or close" : "Back to the launcher, or close Firefox Ounce");
	for (int i = FIRST_QUIT_BUTTON; i < 2; i++) {
		int bx = x + PANEL_W - 44 - (2 - i) * 120 + 10, by = row_y(R_QUIT) + 10;
		int on = focus == R_QUIT && quit_focus == i;

		rrect(bx, by, 110, 36, 18, on ? ACCENT : BUTTON);
		text(bx + 55, by + 25, 20, on ? ACCENT_DARK : TEXT, CENTER, i ? "Quit" : "Launcher");
	}

	if (mode == OVERLAY_KEYBOARD_MOUSE) {
		int gy = row_y(ROWS) + 24;

		text(x + 44, gy, 20, ACCENT, LEFT, W < 900 ? "Keyboard & mouse (launcher's settings)" :
						 "Keyboard & mouse (change them in the launcher's settings)");
		for (int i = 0; i < HELP_ITEMS; i++) {
			int cx = x + 40 + i % HELP_COLUMNS * (W < 900 ? 300 : 236);
			int cy = gy + 34 + i / HELP_COLUMNS * HELP_LINE;

			text(cx, cy, 16, TEXT_DIM, LEFT, i ? gx_inputs[i - 1].name : "R stick");
			text(cx + 110, cy, 16, TEXT, LEFT, i ? gx_key_name(bindings[i - 1]) : "Mouse");
		}
	} else if (mode == OVERLAY_CONTROLLER) {
		int gy = row_y(ROWS) + 24;

		text(x + 44, gy, 20, ACCENT, LEFT, "Controller");
		for (int i = 0; i < CONTROLLER_LINES; i++)
			text(x + 44, gy + 34 + i * HELP_LINE, 18, TEXT_DIM, LEFT, controller_help[i]);
	}
	text(x + PANEL_W / 2, y + h - 24, 18, TEXT_DIM, CENTER, "A  Select        B / +  Close");

	/* Handed over: the other buffer is the next to draw in. */
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
}

void overlay_open(int now_full_screen)
{
	if (!buffers[0]) {
		buffers[0] = malloc(PIXELS * 4);
		buffers[1] = malloc(PIXELS * 4);
		if (!buffers[0] || !buffers[1]) {
			free(buffers[0]);
			free(buffers[1]);
			buffers[0] = buffers[1] = NULL;
			return;
		}
	}
	open_now = 1;
	focus = 0;
	page = 0;
	full_screen = now_full_screen;
	draw();
}

static int picker_open;

void overlay_close(void)
{
	open_now = 0;
	picker_open = 0;
	__atomic_store_n(&shown, NULL, __ATOMIC_SEQ_CST);
}

int overlay_is_open(void)
{
	return open_now || picker_open;
}

int overlay_mode(void)
{
	return mode;
}

void overlay_set_mode(int m)
{
	if (m >= OVERLAY_BROWSER && m <= OVERLAY_CONTROLLER)
		mode = m;
}

void overlay_bindings(const int *keys)
{
	memcpy(bindings, keys, sizeof(bindings));
}

void overlay_full_screen(int now)
{
	if (open_now && !!now != full_screen) {
		full_screen = !!now;
		draw();
	}
}

/* step: which way the Controls row turns (left -1, else 1). */
static int choose(int i, int step)
{
	switch (i) {
	case R_FULL_SCREEN:
		return OVERLAY_FULL_SCREEN;
	case R_SCREEN:
		return OVERLAY_ORIENTATION;
	case R_CLIPBOARD:
		return clip_focus ? OVERLAY_PASTE : OVERLAY_COPY;
	case R_CONTROLS:
		mode = (mode + 3 + step) % 3;
		draw();
		return OVERLAY_NONE;
	case R_SETTINGS:
		page = 1;
		sfocus = 0;
		draw_settings();
		return OVERLAY_NONE;
	case R_KEYBOARD:
		return OVERLAY_KEYBOARD;
	case R_QUIT:
		return quit_focus ? OVERLAY_QUIT : OVERLAY_LAUNCHER;
	}
	return OVERLAY_NONE;
}

/* ---------- the file picker ---------- */

#define MAX_ENTRIES 512
#define PICK_ROW 56

static struct entry {
	char name[256];
	int folder;
	long long size;
} entries[MAX_ENTRIES];
static int entry_count, pick_focus, pick_scroll;
static char pick_dir[768], picked[1024];   /* pick_dir: the downloads at first */

static int at_root(void)
{
	return !strcmp(pick_dir, "sdmc:/");
}

static int entry_order(const void *a, const void *b)
{
	const struct entry *x = a, *y = b;

	if (x->folder != y->folder)
		return y->folder - x->folder;
	return strcasecmp(x->name, y->name);
}

/* The folder's entries: ".." first unless at the root, folders, then files. */
static int load_entries(void)
{
	DIR *d = opendir(pick_dir);
	struct dirent *e;

	if (!d)
		return -1;
	entry_count = 0;
	if (!at_root()) {
		strcpy(entries[0].name, "..");
		entries[0].folder = 1;
		entry_count = 1;
	}
	while ((e = readdir(d)) && entry_count < MAX_ENTRIES) {
		char path[1100];
		struct stat st;
		struct entry *n = &entries[entry_count];

		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s%s%s", pick_dir, at_root() ? "" : "/", e->d_name);
		if (stat(path, &st))
			continue;
		snprintf(n->name, sizeof(n->name), "%s", e->d_name);
		n->folder = S_ISDIR(st.st_mode);
		n->size = st.st_size;
		entry_count++;
	}
	closedir(d);
	qsort(entries + !at_root(), entry_count - !at_root(), sizeof(entries[0]), entry_order);
	pick_focus = pick_scroll = 0;
	return 0;
}

static int picker_rows(void)
{
	return (H - 80 - 110 - 70) / PICK_ROW;
}

static const char *fit(const char *s, int size, int width)
{
	static char out[300];
	size_t n = strlen(s);

	snprintf(out, sizeof(out), "%s", s);
	while (n > 1 && text_width(out, size) > width) {
		while (n > 1 && ((unsigned char)s[n - 1] & 0xC0) == 0x80)
			n--;
		n--;
		snprintf(out, sizeof(out), "%.*s...", (int)n, s);
	}
	return out;
}

static void draw_picker(void)
{
	int x = 40, y = 40, w = W - 80, h = H - 80, rows = picker_rows();
	char size[32];

	begin_picture();
	rrect(x, y, w, h, 28, SURFACE);
	text(x + 36, y + 52, 30, TEXT, LEFT, "Choose a file");
	text(x + 36, y + 86, 18, TEXT_DIM, LEFT, fit(pick_dir + 5, 18, w - 72));
	if (pick_focus < pick_scroll)
		pick_scroll = pick_focus;
	if (pick_focus >= pick_scroll + rows)
		pick_scroll = pick_focus - rows + 1;
	if (!entry_count)
		text(x + w / 2, y + 200, 22, TEXT_DIM, CENTER, "This folder is empty");
	for (int i = pick_scroll; i < entry_count && i < pick_scroll + rows; i++) {
		int ry = y + 110 + (i - pick_scroll) * PICK_ROW;
		const struct entry *e = &entries[i];

		if (i == pick_focus)
			rrect(x + 16, ry, w - 32, PICK_ROW - 6, 14, SURFACE_HI);
		/* A folder: a tab and a body; a file: a page. */
		if (e->folder) {
			rrect(x + 36, ry + 15, 14, 8, 3, RGB(0xF2, 0xC9, 0x4C));
			rrect(x + 36, ry + 19, 28, 20, 4, RGB(0xF2, 0xC9, 0x4C));
		} else {
			rrect(x + 40, ry + 12, 20, 28, 3, TEXT_DIM);
		}
		text(x + 80, ry + 34, 22, TEXT, LEFT,
		     fit(strcmp(e->name, "..") ? e->name : "Up a folder", 22, w - (e->folder ? 140 : 260)));
		if (!e->folder) {
			if (e->size < 1024)
				snprintf(size, sizeof(size), "%lld B", e->size);
			else if (e->size < (1LL << 20))
				snprintf(size, sizeof(size), "%.0f KB", e->size / 1024.0);
			else
				snprintf(size, sizeof(size), "%.1f MB", e->size / 1048576.0);
			text(x + w - 40, ry + 34, 18, TEXT_DIM, RIGHT, size);
		}
	}
	text(x + w / 2, y + h - 24, 18, TEXT_DIM, CENTER, "A  Open        B  Up a folder        +  Cancel");
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
}

void overlay_picker_open(void)
{
	if (!buffers[0]) {
		buffers[0] = malloc(PIXELS * 4);
		buffers[1] = malloc(PIXELS * 4);
		if (!buffers[0] || !buffers[1]) {
			free(buffers[0]);
			free(buffers[1]);
			buffers[0] = buffers[1] = NULL;
			return;
		}
	}
	open_now = 0;
	if (!pick_dir[0])
		snprintf(pick_dir, sizeof(pick_dir), "%s", gx_app_path("Downloads"));
	if (load_entries()) {
		strcpy(pick_dir, "sdmc:/");
		load_entries();
	}
	picker_open = 1;
	draw_picker();
}

const char *overlay_picked(void)
{
	return picked;
}

static void picker_up(void)
{
	char *slash = strrchr(pick_dir, '/'), came_from[256];

	if (at_root() || !slash)
		return;
	snprintf(came_from, sizeof(came_from), "%s", slash + 1);
	if (slash - pick_dir <= 5)   /* "sdmc:/x" goes to "sdmc:/" */
		slash[1] = 0;
	else
		*slash = 0;
	load_entries();
	for (int i = 0; i < entry_count; i++)
		if (!strcmp(entries[i].name, came_from))
			pick_focus = i;
}

static int picker_choose(int i)
{
	const struct entry *e;

	if (i < 0 || i >= entry_count)
		return OVERLAY_NONE;
	e = &entries[i];
	if (!strcmp(e->name, "..")) {
		picker_up();
	} else if (e->folder) {
		char was[768];

		snprintf(was, sizeof(was), "%s", pick_dir);
		snprintf(pick_dir + strlen(pick_dir), sizeof(pick_dir) - strlen(pick_dir), "%s%s",
			 at_root() ? "" : "/", e->name);
		if (load_entries()) {
			strcpy(pick_dir, was);
			load_entries();
		}
	} else {
		snprintf(picked, sizeof(picked), "%s%s%s", pick_dir, at_root() ? "" : "/", e->name);
		picker_open = 0;
		__atomic_store_n(&shown, NULL, __ATOMIC_SEQ_CST);
		return OVERLAY_PICKED;
	}
	draw_picker();
	return OVERLAY_NONE;
}

static int picker_pad(uint64_t down)
{
	int rows = picker_rows();

	if (down & HidNpadButton_Plus)
		return OVERLAY_CLOSE;
	if (down & HidNpadButton_A)
		return picker_choose(pick_focus);
	if (down & HidNpadButton_B) {
		if (at_root())
			return OVERLAY_CLOSE;
		picker_up();
	} else if (down & (HidNpadButton_AnyUp | HidNpadButton_StickRUp)) {
		pick_focus = pick_focus > 0 ? pick_focus - 1 : 0;
	} else if (down & (HidNpadButton_AnyDown | HidNpadButton_StickRDown)) {
		pick_focus = pick_focus + 1 < entry_count ? pick_focus + 1 : pick_focus;
	} else if (down & (HidNpadButton_L | HidNpadButton_AnyLeft)) {
		pick_focus = pick_focus > rows ? pick_focus - rows : 0;
	} else if (down & (HidNpadButton_R | HidNpadButton_AnyRight)) {
		pick_focus = pick_focus + rows < entry_count ? pick_focus + rows : (entry_count ? entry_count - 1 : 0);
	} else {
		return OVERLAY_NONE;
	}
	draw_picker();
	return OVERLAY_NONE;
}

static int picker_touch(int x, int y)
{
	int rows = picker_rows(), top = 40 + 110;

	if (y >= top && y < top + rows * PICK_ROW && x >= 40 && x < W - 40) {
		int i = pick_scroll + (y - top) / PICK_ROW;

		if (i < entry_count) {
			pick_focus = i;
			return picker_choose(i);
		}
	}
	return OVERLAY_NONE;
}

int overlay_pad(uint64_t down)
{
	if (picker_open)
		return picker_pad(down);
	if (!open_now)
		return OVERLAY_NONE;
	if (page)
		return settings_pad(down);
	if (down & (HidNpadButton_B | HidNpadButton_Plus))
		return OVERLAY_CLOSE;
	if (down & HidNpadButton_A)
		return choose(focus, 1);
	if (down & (HidNpadButton_AnyUp | HidNpadButton_StickRUp)) {
		focus = (focus + ROWS - 1) % ROWS;
		draw();
	} else if (down & (HidNpadButton_AnyDown | HidNpadButton_StickRDown)) {
		focus = (focus + 1) % ROWS;
		draw();
	} else if ((down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) && focus == R_CLIPBOARD) {
		clip_focus = !!(down & HidNpadButton_AnyRight);
		draw();
	} else if ((down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) && focus == R_QUIT) {
		quit_focus = FIRST_QUIT_BUTTON || !!(down & HidNpadButton_AnyRight);
		draw();
	} else if ((down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) && focus == R_SCREEN) {
		return OVERLAY_ORIENTATION;
	} else if ((down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) && focus == R_CONTROLS) {
		return choose(R_CONTROLS, (down & HidNpadButton_AnyLeft) ? -1 : 1);
	}
	return OVERLAY_NONE;
}

int overlay_touch(int x, int y)
{
	if (picker_open)
		return picker_touch(x, y);
	if (!open_now)
		return OVERLAY_NONE;
	if (page)
		return settings_touch(x, y);
	if (x < panel_x() || x >= panel_x() + PANEL_W || y < panel_y() || y >= panel_y() + panel_h())
		return OVERLAY_CLOSE;
	for (int i = 0; i < ROWS; i++)
		if (y >= row_y(i) && y < row_y(i) + ROW_H) {
			focus = i;
			if (i == R_CLIPBOARD || i == R_QUIT) {
				/* Their two buttons; the rest of the row does nothing. */
				int first = panel_x() + PANEL_W - 44 - 240 + 10;

				if (x < first) {
					draw();
					return OVERLAY_NONE;
				}
				if (i == R_CLIPBOARD)
					clip_focus = x >= first + 120;
				else
					quit_focus = FIRST_QUIT_BUTTON || x >= first + 120;
			}
			draw();
			return choose(i, 1);
		}
	return OVERLAY_NONE;
}

/* An arrow, white with a black edge, drawn once. */
#define CURSOR_W 20
#define CURSOR_H 30

/* Drawn at the screen's scale (wl_scale pixels to the unit), to be shown
 * pixel for pixel: made at 1280 x 720's size and shown larger, it was
 * blurred. */
const uint32_t *overlay_cursor(int *width, int *height)
{
	/* Room for MAX_SCALE (1.5) at the largest size (2). */
	static uint32_t arrow[(CURSOR_W * 3 + 1) * (CURSOR_H * 3 + 1)];
	static const float sizes[] = { 0.75f, 1, 1.5f, 2 };
	static float made;
	static int w, h;
	static const float pts[][2] = { { 1, 1 }, { 1, 24 }, { 6.5f, 19 }, { 10.5f, 28 }, { 14, 26.5f },
					{ 10, 17.5f }, { 17, 17.5f } };
	const int n = sizeof(pts) / sizeof(pts[0]);
	float s = (wl_scale > MAX_SCALE ? MAX_SCALE : wl_scale < 1 ? 1 : wl_scale) * sizes[overlay_settings()->pointer_size];

	if (made != s) {
		w = (int)(CURSOR_W * s + 0.5f);
		h = (int)(CURSOR_H * s + 0.5f);
		memset(arrow, 0, sizeof(arrow));
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++) {
				/* In the unit's coordinates, distances in pixels. */
				float px = (x + 0.5f) / s, py = (y + 0.5f) / s, d = 1e9f;
				int in = 0;

				for (int i = 0, j = n - 1; i < n; j = i++) {
					float ax = pts[j][0], ay = pts[j][1], bx = pts[i][0], by = pts[i][1];
					float vx = bx - ax, vy = by - ay, len2 = vx * vx + vy * vy;
					float k = fmaxf(0, fminf(1, ((px - ax) * vx + (py - ay) * vy) / len2));
					float dx = px - ax - k * vx, dy = py - ay - k * vy;

					d = fminf(d, sqrtf(dx * dx + dy * dy) * s);
					if ((ay > py) != (by > py) && px < ax + (py - ay) * vx / vy)
						in = !in;
				}
				/* A black edge of 1.3 units, the edge's last pixel
				 * blended into the white (and outside, into the page). */
				if (in) {
					float e = 1.3f * s;
					float k = d >= e ? 1 : d <= e - 1 ? 0 : d - (e - 1);
					uint32_t v = (uint32_t)(k * 255);

					arrow[y * w + x] = 0xFF000000u | v << 16 | v << 8 | v;
				} else if (d < 1.0f) {
					arrow[y * w + x] = (uint32_t)((1.0f - d) * 255) << 24;
				}
			}
		made = s;
	}
	*width = w;
	*height = h;
	return arrow;
}

const uint32_t *overlay_picture(int *x, int *y, int *width, int *height, unsigned *serial_out)
{
	const uint32_t *picture = __atomic_load_n(&shown, __ATOMIC_SEQ_CST);
	int b = picture == buffers[1];

	/* At (0, 0), in pixels already: the size it was drawn at
	 * (begin_picture()), which glwin.c lays as it is. */
	*x = *y = 0;
	*width = buffer_w[b];
	*height = buffer_h[b];
	*serial_out = __atomic_load_n(&serial, __ATOMIC_SEQ_CST);
	return picture;
}
