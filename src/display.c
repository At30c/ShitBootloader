// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * ShitBootloader display through the framebuffer (fbdev, /dev/fb0 of the Exynos DPU30).
 *
 * Draws a menu in the style of Xiaomi's recovery (MIUI Recovery 5.0): black background,
 * centered title, wide stacked buttons with a thin outline and the selected option in blue. Only
 * the framebuffer and a TrueType font are needed, no Android graphics stack: the text is Roboto
 * (/sbl/Roboto-Regular.ttf in the ramdisk, Apache-2.0) rendered with stb_truetype (Sean Barrett,
 * public domain; header pinned in scripts/dependencies.sh).
 *
 * Every frame is drawn in memory and copied to the page that is not on screen, then shown with
 * FBIOPAN_DISPLAY, so the countdown and the progress bar do not tear.
 *
 * Note (13/12/2026): this file was rebuilt from the session log of the original work; the parts
 * that the log did not hold were rewritten (see RECOVERY.md).
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "display.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"
#pragma clang diagnostic pop

#define FONT_PATH "/sbl/Roboto-Regular.ttf"
/* How long the child of display_keep holds /dev/fb0 (Android's boot animation takes over). */
#define KEEP_SECONDS 60

struct rgb {
	uint8_t r, g, b;
};

/*
 * Colors of the reference photo of MIUI Recovery 5.0: black background, white title, gray
 * subtitle and outlines, blue selection.
 */

static const struct rgb BACKGROUND = { 0, 0, 0 };
static const struct rgb TEXT = { 255, 255, 255 };
static const struct rgb SUBTITLE = { 200, 200, 200 };
static const struct rgb OUTLINE = { 170, 170, 170 };
static const struct rgb BLUE = { 24, 170, 245 };
static const struct rgb HINT = { 140, 140, 140 };

static int fb = -1, page;
static int full_update;
static uint8_t *mem;
static size_t mem_size;
static struct fb_var_screeninfo var;
static struct fb_fix_screeninfo fix;

/* Frame drawn in memory (width x height, framebuffer pixel format). */
static uint32_t *frame;
static int width, height;

static unsigned char *font_data;
static stbtt_fontinfo font;

/* --- Drawing ------------------------------------------------------------------------------- */

static uint32_t pack(struct rgb c)
{
	uint32_t v = (uint32_t)c.r >> (8 - var.red.length) << var.red.offset |
		     (uint32_t)c.g >> (8 - var.green.length) << var.green.offset |
		     (uint32_t)c.b >> (8 - var.blue.length) << var.blue.offset;

	if (var.transp.length)
		v |= ((1u << var.transp.length) - 1) << var.transp.offset;
	return v;
}

/* One color channel of a framebuffer pixel, scaled to 8 bits. */
static uint8_t channel(uint32_t v, const struct fb_bitfield *f)
{
	return (uint8_t)(((v >> f->offset) & ((1u << f->length) - 1)) << (8 - f->length));
}

/* Mixes color c over the pixel with coverage a (0 to 255, from the glyph bitmap). */
static void blend(uint32_t *p, struct rgb c, unsigned a)
{
	struct rgb o;

	if (!a)
		return;
	if (a >= 255) {
		*p = pack(c);
		return;
	}
	o.r = (uint8_t)((c.r * a + channel(*p, &var.red) * (255 - a)) / 255);
	o.g = (uint8_t)((c.g * a + channel(*p, &var.green) * (255 - a)) / 255);
	o.b = (uint8_t)((c.b * a + channel(*p, &var.blue) * (255 - a)) / 255);
	*p = pack(o);
}

static void fill_rect(int x, int y, int w, int h, struct rgb c)
{
	uint32_t v = pack(c);
	int i, j;

	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > width)
		w = width - x;
	if (y + h > height)
		h = height - y;
	for (j = 0; j < h; j++)
		for (i = 0; i < w; i++)
			frame[(size_t)(y + j) * width + x + i] = v;
}

static void outline_rect(int x, int y, int w, int h, int t, struct rgb c)
{
	fill_rect(x, y, w, t, c);
	fill_rect(x, y + h - t, w, t, c);
	fill_rect(x, y, t, h, c);
	fill_rect(x + w - t, y, t, h, c);
}

/* Next code point of a UTF-8 string (U+FFFD on a bad sequence); advances *p. */
static int utf8(const unsigned char **p, const unsigned char *end)
{
	const unsigned char *s = *p;
	int cp, n, i;

	if (s[0] < 0x80) {
		*p = s + 1;
		return s[0];
	}
	if ((s[0] & 0xe0) == 0xc0) {
		cp = s[0] & 0x1f;
		n = 1;
	} else if ((s[0] & 0xf0) == 0xe0) {
		cp = s[0] & 0x0f;
		n = 2;
	} else if ((s[0] & 0xf8) == 0xf0) {
		cp = s[0] & 0x07;
		n = 3;
	} else {
		*p = s + 1;
		return 0xfffd;
	}
	if (end - s <= n) {
		*p = end;
		return 0xfffd;
	}
	for (i = 1; i <= n; i++) {
		if ((s[i] & 0xc0) != 0x80) {
			*p = s + i;
			return 0xfffd;
		}
		cp = cp << 6 | (s[i] & 0x3f);
	}
	*p = s + n + 1;
	return cp;
}

/* Text width in pixels for font height px. */
static int text_width(const char *s, float px)
{
	const unsigned char *p = (const unsigned char *)s, *end = p + strlen(s);
	float scale = stbtt_ScaleForPixelHeight(&font, px), x = 0;
	int cp, prev = 0, advance, lsb;

	while (p < end) {
		cp = utf8(&p, end);
		if (prev)
			x += scale * stbtt_GetCodepointKernAdvance(&font, prev, cp);
		stbtt_GetCodepointHMetrics(&font, cp, &advance, &lsb);
		x += scale * advance;
		prev = cp;
	}
	return (int)(x + 0.5f);
}

/* Draws s centered on cx with its baseline at baseline (font height px). */
static void draw_text(int cx, int baseline, const char *s, float px, struct rgb c)
{
	const unsigned char *p = (const unsigned char *)s, *end = p + strlen(s);
	float scale = stbtt_ScaleForPixelHeight(&font, px), x = (float)(cx - text_width(s, px) / 2);
	int cp, prev = 0, advance, lsb, x0, y0, x1, y1, w, h, i, j, gx, gy;
	unsigned char *bits;

	while (p < end) {
		cp = utf8(&p, end);
		if (prev)
			x += scale * stbtt_GetCodepointKernAdvance(&font, prev, cp);
		stbtt_GetCodepointHMetrics(&font, cp, &advance, &lsb);
		stbtt_GetCodepointBitmapBoxSubpixel(&font, cp, scale, scale, x - floorf(x), 0,
						    &x0, &y0, &x1, &y1);
		w = x1 - x0;
		h = y1 - y0;
		if (w > 0 && h > 0 && (bits = malloc((size_t)w * h))) {
			stbtt_MakeCodepointBitmapSubpixel(&font, bits, w, h, w, scale, scale,
							  x - floorf(x), 0, cp);
			for (j = 0; j < h; j++) {
				gy = baseline + y0 + j;
				if (gy < 0 || gy >= height)
					continue;
				for (i = 0; i < w; i++) {
					gx = (int)floorf(x) + x0 + i;
					if (gx >= 0 && gx < width)
						blend(&frame[(size_t)gy * width + gx], c, bits[j * w + i]);
				}
			}
			free(bits);
		}
		x += scale * advance;
		prev = cp;
	}
}

/* Reads the ramdisk font into memory. 0 = ready. */
static int load_font(void)
{
	struct stat st;
	ssize_t n;
	size_t got = 0;
	int fd = open(FONT_PATH, O_RDONLY | O_CLOEXEC), r = 0;

	if (fd < 0 || fstat(fd, &st) || st.st_size <= 0) {
		r = fd < 0 ? -errno : -EINVAL;
		goto out;
	}
	font_data = malloc(st.st_size);
	if (!font_data) {
		r = -ENOMEM;
		goto out;
	}
	while (got < (size_t)st.st_size && (n = read(fd, font_data + got, st.st_size - got)) > 0)
		got += n;
	if (got != (size_t)st.st_size ||
	    !stbtt_InitFont(&font, font_data, stbtt_GetFontOffsetForIndex(font_data, 0)))
		r = -EINVAL;
out:
	if (fd >= 0)
		close(fd);
	if (r) {
		klog("display: font %s invalid or missing: %d\n", FONT_PATH, -r);
		free(font_data);
		font_data = NULL;
	}
	return r;
}

/* --- Layout -------------------------------------------------------------------------------- */

/*
 * Proportions measured on the reference photo (900x1600), as fractions of the screen width (W)
 * and height (H): title at 10.5% of W with its baseline at 14.5% of H; buttons 71% of W wide,
 * starting at 32% of H, 6.8% of H tall with a pitch of 8.75% of H.
 */
static void draw_frame(const struct display_menu *m)
{
	float t_title = width * 0.105f, t_sub = width * 0.036f, t_button = width * 0.046f;
	float t_hint = width * 0.034f;
	int base = (int)(height * 0.145f), bx = (int)(width * 0.145f), bw = width - 2 * bx;
	int by = (int)(height * 0.32f), bh = (int)(height * 0.068f), pitch = (int)(height * 0.0875f);
	int thick = width / 480 > 2 ? width / 480 : 2, i, filled;

	fill_rect(0, 0, width, height, BACKGROUND);
	if (m->title)
		draw_text(width / 2, base, m->title, t_title, TEXT);
	if (m->subtitle)
		draw_text(width / 2, base + (int)(width * 0.062f), m->subtitle, t_sub, SUBTITLE);
	for (i = 0; i < m->n_options && i < DISPLAY_MAX_OPTIONS; i++, by += pitch) {
		if (i == m->selected) {
			filled = m->progress >= 1000 ? bw : bw * (m->progress < 0 ? 0 : m->progress) / 1000;
			fill_rect(bx, by, filled, bh, BLUE);
			if (filled < bw)
				outline_rect(bx, by, bw, bh, thick, OUTLINE);
		} else {
			outline_rect(bx, by, bw, bh, thick, OUTLINE);
		}
		draw_text(width / 2, by + bh / 2 + (int)(t_button * 0.36f), m->options[i], t_button, TEXT);
	}
	by += (int)(height * 0.03f);
	for (i = 0; i < m->n_hint && i < DISPLAY_MAX_HINTS; i++)
		if (m->hint[i])
			draw_text(width / 2, by + (int)(t_hint * 1.5f) * (i + 1), m->hint[i], t_hint, HINT);
}

int display_size(int *w, int *h)
{
	if (!frame)
		return -1;
	*w = width;
	*h = height;
	return 0;
}

/* Same geometry as draw_frame; the gap between buttons counts as a miss. */
int display_hit(const struct display_menu *m, int x, int y)
{
	int bx = (int)(width * 0.145f), bw = width - 2 * bx;
	int by = (int)(height * 0.32f), bh = (int)(height * 0.068f), pitch = (int)(height * 0.0875f);
	int i;

	if (!frame || x < bx || x >= bx + bw)
		return -1;
	for (i = 0; i < m->n_options && i < DISPLAY_MAX_OPTIONS; i++, by += pitch)
		if (y >= by && y < by + bh)
			return i;
	return -1;
}

/* --- Framebuffer --------------------------------------------------------------------------- */

/*
 * The dpu20 driver of the Exynos 9610/9611 never sets up the DECON window in decon_pan_display (the
 * decon_set_par call is disabled there, unlike dpu30 of the Exynos 990). The DECON hibernates between
 * the unblank and the first frame and loses its registers, so the frames sent with FBIOPAN_DISPLAY did
 * not reach the panel during the menu (Galaxy M21s, 21/12/2026). FBIOPUT_VSCREENINFO goes through
 * decon_set_par and then the same pan.
 *
 * That driver also reports BGRA pixel offsets (red at bit 16) but its pan scans the buffer out as
 * ABGR_8888 (red at bit 0): the blue selection was orange. display_open() swaps the two offsets for
 * the drawing; the driver writes its own values again on each FBIOPUT_VSCREENINFO.
 */
static int is_dpu20(void)
{
	char model[128];
	ssize_t n;
	int f = open("/proc/device-tree/model", O_RDONLY | O_CLOEXEC);

	if (f < 0)
		return 0;
	n = read(f, model, sizeof(model) - 1);
	close(f);
	if (n <= 0)
		return 0;
	model[n] = 0;
	return strstr(model, "Exynos961") != NULL;
}

static void present(void)
{
	struct fb_var_screeninfo v = var;
	int target = var.yres_virtual >= var.yres * 2 ? !page : page;
	uint8_t *line = mem + (size_t)fix.line_length * var.yres * target + var.xoffset * 4;
	int j;

	for (j = 0; j < height; j++)
		memcpy(line + (size_t)j * fix.line_length, frame + (size_t)j * width, (size_t)width * 4);
	v.yoffset = var.yres * target;
	if (full_update) {
		v.activate = FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE;
		if (!ioctl(fb, FBIOPUT_VSCREENINFO, &v)) {
			page = target;
			return;
		}
		klog("display: FBIOPUT_VSCREENINFO failed: %d; panning only\n", errno);
		full_update = 0;
		v = var;
		v.yoffset = var.yres * target;
	}
	if (ioctl(fb, FBIOPAN_DISPLAY, &v)) {
		klog("display: FBIOPAN_DISPLAY failed: %d\n", errno);
		return;
	}
	page = target;
}

int display_open(void)
{
	int r;

	fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (fb < 0) {
		r = -errno;
		klog("display: /dev/fb0 unavailable: %d\n", -r);
		return r;
	}
	if (ioctl(fb, FBIOGET_VSCREENINFO, &var) || ioctl(fb, FBIOGET_FSCREENINFO, &fix)) {
		r = -errno;
		klog("display: framebuffer query failed: %d\n", -r);
		goto fail;
	}
	mem_size = fix.smem_len;
	full_update = is_dpu20();
	klog("display: %ux%u, %u bpp, line %u, virtual %ux%u, offset %u,%u, memory %u\n",
	     var.xres, var.yres, var.bits_per_pixel, fix.line_length, var.xres_virtual,
	     var.yres_virtual, var.xoffset, var.yoffset, fix.smem_len);
	/* 32-bit pixels only (the DPU30 framebuffer is BGRA/RGBA 8888). */
	if (var.bits_per_pixel != 32 || !mem_size || fix.line_length < var.xres * 4 ||
	    (size_t)fix.line_length * var.yres_virtual > mem_size || var.yres_virtual < var.yres) {
		klog("display: unsupported format\n");
		r = -EINVAL;
		goto fail;
	}
	if (full_update && var.red.offset == 16 && var.blue.offset == 0) {
		var.red.offset = 0;
		var.blue.offset = 16;
	}
	mem = mmap(NULL, mem_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
	if (mem == MAP_FAILED) {
		r = -errno;
		mem = NULL;
		klog("display: mmap failed: %d\n", -r);
		goto fail;
	}
	if (ioctl(fb, FBIOBLANK, FB_BLANK_UNBLANK))
		klog("display: FBIOBLANK failed: %d\n", errno);
	width = var.xres;
	height = var.yres;
	page = var.yoffset >= var.yres ? 1 : 0;
	frame = malloc((size_t)width * height * 4);
	if (!frame) {
		r = -ENOMEM;
		goto fail;
	}
	r = load_font();
	if (r)
		goto fail;
	return 0;
fail:
	free(frame);
	frame = NULL;
	if (mem)
		munmap(mem, mem_size);
	mem = NULL;
	close(fb);
	fb = -1;
	return r;
}

void display_draw(const struct display_menu *m)
{
	if (!frame)
		return;
	draw_frame(m);
	present();
}

/*
 * The decon turns the display off when the /dev/fb0 file is released (decon_release ->
 * blank when the last user closes it), and /dev/fb0 is opened with O_CLOEXEC, so executing
 * Android's init would turn the screen dark until the boot animation. A child process
 * (sbl-display) inherits the descriptor and keeps the last frame on screen for KEEP_SECONDS,
 * enough for Android's graphics to take over.
 */
void display_keep(void)
{
	pid_t pid;

	if (fb < 0)
		return;
	pid = fork();
	if (pid < 0) {
		klog("display: fork failed (%d); the display goes dark until the boot animation\n", errno);
		return;
	}
	if (pid > 0) {
		klog("display: /dev/fb0 kept open by process %d\n", pid);
		return;
	}
	prctl(PR_SET_NAME, "sbl-display", 0, 0, 0);
	sleep(KEEP_SECONDS);
	_exit(0);
}

void display_close(void)
{
	if (fb < 0)
		return;
	free(frame);
	frame = NULL;
	if (mem)
		munmap(mem, mem_size);
	mem = NULL;
	close(fb);
	fb = -1;
}
