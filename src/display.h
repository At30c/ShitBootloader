// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef SBL_DISPLAY_H
#define SBL_DISPLAY_H

/* SBL log (kmsg and sbl.log), defined in sbl.c. */
void klog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define DISPLAY_MAX_OPTIONS 4
#define DISPLAY_MAX_HINTS 3

/*
 * Menu in the style of Xiaomi's recovery: title, subtitle, stacked outlined buttons with the
 * selected option filled in blue (0 to 1000, left to right), and up to three hint lines below
 * the buttons.
 */
struct display_menu {
	const char *title, *subtitle;
	const char *options[DISPLAY_MAX_OPTIONS];
	int n_options;
	int selected;
	int progress;
	const char *hint[DISPLAY_MAX_HINTS];
	int n_hint;
};

/* Opens and unblanks the framebuffer and loads the font. 0 = display ready. */
int display_open(void);
/* Draws the menu into an in-memory frame and shows it without tearing (page flip). */
void display_draw(const struct display_menu *m);
/* Screen size in pixels (0), or -1 when the display is not open. */
int display_size(int *w, int *h);
/* Option of m under the screen point (x, y), or -1 (same layout as display_draw). */
int display_hit(const struct display_menu *m, int x, int y);
/* Keeps the display on with the last frame until Android takes over (safe mode path). */
void display_keep(void);
/* Closes; the last frame stays on screen until the next owner of the display (S-Boot on reboot). */
void display_close(void);

#endif
