// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * ShitBootloader (SM) 0.3.3: first process (/init) of the boot.img ramdisk.
 *
 * Samsung's S-Boot loads boot.img as usual; the kernel runs this program instead of Android's
 * init. It:
 *   1. serves pending firmware requests from copies in the ramdisk (/lib/firmware, vibrator);
 *   2. shows the menu on screen and vibrates once (3 s window for the keys or a tap on a button,
 *      through the touchscreen);
 *   3. acts on the keys held (or the button tapped) during the window:
 *        Volume +        reboot to recovery (TWRP)
 *        Volume -        reboot to Download mode
 *        none or both    boot Android from the active slot
 *   4. copies the previous boot's logs (pstore and /proc/last_kmsg) to
 *      /cache/shitbootloader/logs/<n>/ and appends its own log to /cache/shitbootloader/sbl.log;
 *   5. boots Android on this kernel; only with /cache/shitbootloader/kexec_enable (off by default
 *      since 28/11/2026: the kexec'd Samsung kernel does not come up) it picks the slot from the AOSP
 *      bootloader_control in misc (A = boot, B = prism; see slots.c) and starts its boot.img with kexec; the SBL of that kernel sees sbl.kexec=1 and
 *      goes straight to Android's init;
 *   6. before rebooting or kexec, cancels pending firmware requests (without Android's ueventd
 *      they would stall the shutdown for 60 s);
 *   7. if kexec fails, continues on the same kernel (safe mode): leaves the message on screen,
 *      undoes its mounts and executes /init.android (the original init) as PID 1.
 *   8. counts failed boots: each boot handed to Android leaves its boot_id in boot_pending; the
 *      next start finds that boot in the HyOS990 kernel log slots on CACHE (kernel patch 0019:
 *      boot=confirmed|waiting|timeout, copied every 30 s until Android confirms the boot) and, with
 *      a kernel without 0019, in /proc/last_kmsg. From the 2nd unconfirmed boot in a row it asks
 *      on screen, with the reason (panic from pstore, timeout, reboot or freeze), ("Boot problem": Recovery, try again or
 *      Download, by touch or the volume keys) and goes to recovery without an answer in 15 s
 *      (see count_failures and bootloop_prompt).
 *
 * Does not need the Power button. The display is optional: without it, everything else works
 * the same.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/reboot.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "display.h"
#include "slots.h"

#define VERSION "0.3.6"
#define INIT_ANDROID "/init.android"
#define FIRMWARE_RAMDISK "/lib/firmware"
#define FIRMWARE_SYSFS "/sys/class/firmware"
#define CACHE_MNT "/sbl_cache"
#define PSTORE_MNT "/sbl_pstore"
#define SBL_DIR CACHE_MNT "/shitbootloader"
#define LOG_DIR SBL_DIR "/logs"
#define SBL_LOG SBL_DIR "/sbl.log"
#define KEXEC_PENDING SBL_DIR "/kexec_pending"
#define KEXEC_REACHED SBL_DIR "/kexec_reached"
#define BOOT_PENDING SBL_DIR "/boot_pending"
#define BOOT_FAILURES SBL_DIR "/boot_failures"
/* kexec to the chosen slot only when this file exists (off by default since 28/11/2026). */
#define KEXEC_ENABLE SBL_DIR "/kexec_enable"
/*
 * Rollback state of the loader kernel (02/12/2026):
 *   last_slot     the slot the loader started last ("_a"/"_b"), written before kexec;
 *   kernel_trial  written by whoever put a new kernel on a slot that is already confirmed (the
 *                 HyOS990 loader install): "slot=_x" and "restore=<file in prism /hyos990-boot>",
 *                 the boot partition to go back to; removed after a confirmed boot of that slot;
 *   rollback      what the loader rolled back and why, for the system to log (HyOS990 reads it).
 */
#define LAST_SLOT SBL_DIR "/last_slot"
#define KERNEL_TRIAL SBL_DIR "/kernel_trial"
#define ROLLBACK_NOTE SBL_DIR "/rollback"
/* Test hook: the next N boots of kernels started by the loader fail on purpose (test_fail_boot). */
#define TEST_FAIL_BOOTS SBL_DIR "/test_fail_boots"
/*
 * One-shot test kernel (17/12/2026, the HyAndSSM 6.18 work): a boot.img v2 with its own device
 * tree. The loader renames it to test_boot.img.used before the kexec, so it runs once; the next
 * start is a normal one. No slot state, failure counter or kernel trial is touched.
 */
#define TEST_BOOT SBL_DIR "/test_boot.img"
#define TEST_BOOT_USED SBL_DIR "/test_boot.img.used"
/*
 * From the 2nd failed boot in a row: the loader rolls back when it can (unconfirmed slot with a
 * bootable other slot, or a kernel trial with a backup); otherwise the SBL asks (Boot problem).
 */
#define MAX_FAILURES 2
/* Kernel message of the HyOS990 boot timer (patch 0009) when Android confirms the boot. */
#define BOOT_CONFIRMED_MSG "HyOS990 boot timer: boot confirmado"
#define SBL_LOG_MAX (64 * 1024)
#define LOG_SLOTS 4
#define LOG_MAX (4 * 1024 * 1024)
#define WINDOW_MS 3000
/* With a touchscreen: a longer first window, and any touch pauses the countdown for PAUSE_MS. */
#define TOUCH_WINDOW_MS 5000
#define PAUSE_MS 30000
#define HOLD_MS 400
#define MAX_EVENTS 32

enum action { ANDROID, RECOVERY, DOWNLOAD };

static int kmsg = -1;
static char log_buf[16384];
static size_t log_len;
static int cache_mounted;
/* Reason of the previous boot's failure, shown on the "Boot problem" screen ("" when unknown). */
static char prev_reason[96];
/* count_failures judged the previous boot as confirmed (not just "nothing pending"). */
static int prev_confirmed;

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_BOOTTIME, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

/* Writes to the kernel log (/dev/kmsg) and keeps a timed copy for sbl.log (write_sbl_log). */
void klog(const char *fmt, ...)
{
	char msg[256], line[300];
	long t = now_ms();
	va_list ap;
	int n;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (kmsg >= 0)
		dprintf(kmsg, "<6>SBL: %s", msg);
	/* The copy for sbl.log carries the time since the kernel started. */
	n = snprintf(line, sizeof(line), "[%5ld.%03ld] %s", t / 1000, t % 1000, msg);
	if (n > 0 && n < (int)sizeof(line) && log_len + n <= sizeof(log_buf)) {
		memcpy(log_buf + log_len, line, n);
		log_len += n;
	}
}

static void sleep_ms(long ms)
{
	struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&t, &t) && errno == EINTR)
		;
}

static int write_text(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, text, strlen(text));
	close(fd);
	return n < 0 ? -errno : 0;
}

static void vibrate(int ms)
{
	char v[16];

	snprintf(v, sizeof(v), "%d", ms);
	if (write_text("/sys/class/timed_output/vibrator/enable", v))
		klog("vibrator unavailable\n");
	sleep_ms(ms);
}

/* --- Firmware ------------------------------------------------------------------------------ */

/*
 * Copies /lib/firmware/<name> of the ramdisk into the pending kernel request
 * /sys/class/firmware/<name> (the kernel loads these at boot, before any ueventd).
 */
static void serve_firmware(const char *name)
{
	char path[160], loading[160];
	static char buf[65536];
	long total = 0;
	ssize_t n;
	int in, out, ok = 1;

	snprintf(path, sizeof(path), FIRMWARE_RAMDISK "/%s", name);
	in = open(path, O_RDONLY | O_CLOEXEC);
	if (in < 0)
		return;
	snprintf(loading, sizeof(loading), FIRMWARE_SYSFS "/%s/loading", name);
	snprintf(path, sizeof(path), FIRMWARE_SYSFS "/%s/data", name);
	/* The kernel firmware loader: loading 1, the data, then loading 0 (or -1 to fail it). */
	write_text(loading, "1");
	out = open(path, O_WRONLY | O_CLOEXEC);
	while (out >= 0 && (n = read(in, buf, sizeof(buf))) > 0) {
		if (write(out, buf, n) != n) {
			ok = 0;
			break;
		}
		total += n;
	}
	if (out < 0)
		ok = 0;
	else
		close(out);
	close(in);
	write_text(loading, ok ? "0" : "-1");
	klog("firmware %s: %s (%ld bytes)\n", name, ok ? "served" : "failed", total);
}

/*
 * Pending requests in /sys/class/firmware: served from the ramdisk copies (serve), or cancelled.
 */
static void firmware_requests(int serve, int quiet)
{
	char path[160];
	struct dirent *e;
	DIR *d = opendir(FIRMWARE_SYSFS);

	if (!d)
		return;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.' || !strcmp(e->d_name, "timeout"))
			continue;
		snprintf(path, sizeof(path), FIRMWARE_RAMDISK "/%s", e->d_name);
		if (serve && !access(path, R_OK))
			serve_firmware(e->d_name);
		else if (serve && !quiet)
			klog("pending firmware without a ramdisk copy: %s\n", e->d_name);
		else if (!serve) {
			snprintf(path, sizeof(path), FIRMWARE_SYSFS "/%s/loading", e->d_name);
			if (!write_text(path, "-1"))
				klog("firmware cancelled: %s\n", e->d_name);
		}
	}
	closedir(d);
}

static void watch_firmware(void)
{
	/*
	 * Cancels the pending firmware requests before a reboot or a kexec: without Android's ueventd
	 * nobody answers them (the audio DSP files, for example), and the shutdown or the kexec would
	 * wait for the firmware timeout (60 s). The requests the ramdisk could serve were served at
	 * start by firmware_requests(1, ...).
	 */
	firmware_requests(0, 0);
}

/* --- Keys ---------------------------------------------------------------------------------- */

#define BITS_PER_LONG (8 * sizeof(long))
#define BIT_SET(bit, array) ((array[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1)

static int keys[MAX_EVENTS];
static int n_keys;

static void open_keys(void)
{
	unsigned long bits[KEY_CNT / BITS_PER_LONG + 1];
	char path[32];
	int i, fd;

	for (i = 0; i < MAX_EVENTS; i++) {
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
		if (fd < 0)
			continue;
		memset(bits, 0, sizeof(bits));
		if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) >= 0 &&
		    (BIT_SET(KEY_VOLUMEUP, bits) || BIT_SET(KEY_VOLUMEDOWN, bits))) {
			keys[n_keys++] = fd;
			klog("volume keys at %s\n", path);
		} else {
			close(fd);
		}
	}
}

/* Bit 0: Volume + held; bit 1: Volume - held. */
static int keys_held(void)
{
	unsigned long state[KEY_CNT / BITS_PER_LONG + 1];
	int i, r = 0;

	for (i = 0; i < n_keys; i++) {
		memset(state, 0, sizeof(state));
		if (ioctl(keys[i], EVIOCGKEY(sizeof(state)), state) < 0)
			continue;
		if (BIT_SET(KEY_VOLUMEUP, state))
			r |= 1;
		if (BIT_SET(KEY_VOLUMEDOWN, state))
			r |= 2;
	}
	return r;
}

/* --- Touchscreen ---------------------------------------------------------------------------- */

/*
 * The first multitouch device (ABS_MT_POSITION_X/Y), e.g. the Samsung sec_ts. Opening its evdev
 * node powers the controller on (input open callback); closing it before Android's init hands it
 * back. A tap (finger down, then up) on a button selects that button. Only the first contact
 * (slot 0) counts. Coordinates are scaled from the device range to the screen.
 */
static int touch_fd = -1;
static int touch_max_x, touch_max_y;
static int touch_x = -1, touch_y = -1, touch_down, touch_slot;
static long touch_scan_at;

static void open_touch(void)
{
	unsigned long bits[ABS_CNT / BITS_PER_LONG + 1];
	struct input_absinfo ax, ay;
	char path[32];
	int i, fd;

	if (touch_fd >= 0 || now_ms() < touch_scan_at)
		return;
	touch_scan_at = now_ms() + 500; /* the touch driver may register after the SBL starts */
	for (i = 0; i < MAX_EVENTS; i++) {
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
		if (fd < 0)
			continue;
		memset(bits, 0, sizeof(bits));
		if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(bits)), bits) >= 0 &&
		    BIT_SET(ABS_MT_POSITION_X, bits) && BIT_SET(ABS_MT_POSITION_Y, bits) &&
		    !ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) &&
		    !ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) && ax.maximum > 0 && ay.maximum > 0) {
			touch_fd = fd;
			touch_max_x = ax.maximum;
			touch_max_y = ay.maximum;
			klog("touchscreen at %s (%d x %d)\n", path, ax.maximum + 1, ay.maximum + 1);
			return;
		}
		close(fd);
	}
}

static void close_touch(void)
{
	if (touch_fd >= 0)
		close(touch_fd);
	touch_fd = -1;
	touch_down = 0;
}

/* Returns 1 and the screen point of a finished tap; 0 when there is none yet. */
static int touch_tap(int *x, int *y)
{
	struct input_event ev[64];
	ssize_t n;
	int i, sw, sh, up = 0;

	open_touch();
	if (touch_fd < 0 || display_size(&sw, &sh))
		return 0;
	while ((n = read(touch_fd, ev, sizeof(ev))) > 0) {
		for (i = 0; i < n / (ssize_t)sizeof(ev[0]); i++) {
			if (ev[i].type == EV_ABS && ev[i].code == ABS_MT_SLOT) {
				touch_slot = ev[i].value;
			} else if (ev[i].type == EV_ABS && touch_slot == 0) {
				if (ev[i].code == ABS_MT_POSITION_X)
					touch_x = ev[i].value;
				else if (ev[i].code == ABS_MT_POSITION_Y)
					touch_y = ev[i].value;
				else if (ev[i].code == ABS_MT_TRACKING_ID) {
					if (ev[i].value >= 0)
						touch_down = 1;
					else if (touch_down)
						up = 1;
				}
			} else if (ev[i].type == EV_KEY && ev[i].code == BTN_TOUCH) {
				if (ev[i].value)
					touch_down = 1;
				else if (touch_down)
					up = 1;
			}
		}
	}
	if (!up || touch_x < 0 || touch_y < 0)
		return 0;
	touch_down = 0;
	*x = (int)((long)touch_x * sw / (touch_max_x + 1));
	*y = (int)((long)touch_y * sh / (touch_max_y + 1));
	return 1;
}

/* --- On-screen menu ------------------------------------------------------------------------ */

static int display_ok;
static char countdown[64];
static struct display_menu menu = {
	.title = "Main Menu",
	.subtitle = "ShitBootloader " VERSION,
	.options = { "Boot system", "Recovery (TWRP)", "Download mode" },
	.n_options = 3,
	.progress = 1000,
	.hint = { "Hold Volume + for Recovery", "or Volume - for Download", countdown },
	.n_hint = 3,
};

/* Option 0: system; 1: recovery; 2: Download. progress: blue fill (0..1000). */
static void show(int sel, int progress, const char *h0, const char *h1, const char *h2)
{
	if (!display_ok)
		return;
	menu.selected = sel;
	menu.progress = progress;
	menu.hint[0] = h0;
	menu.hint[1] = h1;
	menu.hint[2] = h2;
	display_draw(&menu);
}

/*
 * During the window, a key combination counts once held unchanged for HOLD_MS. Holding a key
 * since before the window also counts. On screen, the option of the held key fills with blue
 * until it counts, and the last line counts down the remaining seconds.
 */
static const enum action option_action[] = { ANDROID, RECOVERY, DOWNLOAD };

static enum action choose(void)
{
	long start = now_ms(), end = start + WINDOW_MS, since = start, t;
	int cur, prev = -1, i, sel, prog, secs, frame = -1, f, tx, ty, hit, tapped, paused = 0;

	open_keys();
	if (!n_keys && !display_ok) {
		klog("no volume keys found; safe mode\n");
		return ANDROID;
	}
	open_touch();
	if (touch_fd >= 0 && display_ok)
		end = start + TOUCH_WINDOW_MS;
	while ((t = now_ms()) < end) {
		tapped = touch_tap(&tx, &ty);
		if (tapped || touch_down) {
			if (!paused)
				klog("touch: countdown paused\n");
			paused = 1;
			end = t + PAUSE_MS;
		}
		if (tapped && (hit = display_hit(&menu, tx, ty)) >= 0 && hit < 3) {
			klog("touch: option %d (%d, %d)\n", hit, tx, ty);
			show(hit, 1000, "Selected by touch", NULL, NULL);
			for (i = 0; i < n_keys; i++)
				close(keys[i]);
			n_keys = 0;
			return option_action[hit];
		}
		cur = keys_held();
		if (cur != prev) {
			prev = cur;
			since = t;
		} else if (cur && t - since >= HOLD_MS) {
			break;
		}
		sel = cur == 1 ? 1 : cur == 2 ? 2 : 0;
		prog = sel ? (int)((t - since) * 1000 / HOLD_MS) : 1000;
		secs = (int)((end - t + 999) / 1000);
		f = paused * 1000000 + sel * 100000 + (prog / 100) * 100 + secs;
		if (f != frame) {
			frame = f;
			if (paused)
				snprintf(countdown, sizeof(countdown), "Paused: tap an option");
			else
				snprintf(countdown, sizeof(countdown), "Booting system in %d s", secs);
			show(sel, prog, touch_fd >= 0 ? "Tap an option, or hold Volume + for Recovery" :
			     "Hold Volume + for Recovery", "or Volume - for Download", countdown);
		}
		sleep_ms(20);
	}
	for (i = 0; i < n_keys; i++)
		close(keys[i]);
	n_keys = 0;
	if (prev > 0 && now_ms() - since < HOLD_MS)
		prev = 0;
	switch (prev) {
	case 1: return RECOVERY;
	case 2: return DOWNLOAD;
	default: return ANDROID;
	}
}

/*
 * Possible bootloop: the system did not confirm its boot failures times in a row. Instead of going
 * to recovery on its own, ask: tap a button, or hold Volume + (Recovery) or Volume - (try booting
 * the system again). Without an answer, Recovery after BOOTLOOP_MS, as before.
 */
#define BOOTLOOP_MS 15000
static char bootloop_sub[64], bootloop_count[64];
static struct display_menu bootloop_menu = {
	.title = "Boot problem",
	.subtitle = bootloop_sub,
	.options = { "Recovery (TWRP)", "Try booting again", "Download mode" },
	.n_options = 3,
	.progress = 1000,
	.hint = { "Tap an option, or hold Volume + for Recovery", "or Volume - to try again",
		  bootloop_count },
	.n_hint = 3,
};
static const enum action bootloop_action[] = { RECOVERY, ANDROID, DOWNLOAD };

static enum action bootloop_prompt(int failures)
{
	long end = now_ms() + BOOTLOOP_MS, since = now_ms(), t;
	int cur, prev = -1, i, sel, prog, secs, frame = -1, f, tx, ty, hit;
	enum action a = RECOVERY;

	snprintf(bootloop_sub, sizeof(bootloop_sub), "The system did not finish booting %d times", failures);
	if (prev_reason[0]) {
		/* Why the last boot failed (kernel log slot or pstore), above the instructions. */
		bootloop_menu.hint[0] = prev_reason;
		bootloop_menu.hint[1] = "Tap, or hold Vol + (Recovery) / Vol - (try again)";
	}
	open_keys();
	if (!display_ok && !n_keys)
		return RECOVERY;
	vibrate(200);
	while ((t = now_ms()) < end) {
		if (touch_tap(&tx, &ty) && (hit = display_hit(&bootloop_menu, tx, ty)) >= 0 && hit < 3) {
			klog("bootloop prompt: touch on option %d\n", hit);
			a = bootloop_action[hit];
			goto done;
		}
		cur = keys_held();
		if (cur != prev) {
			prev = cur;
			since = t;
		} else if ((cur == 1 || cur == 2) && t - since >= HOLD_MS) {
			klog("bootloop prompt: Volume %s held\n", cur == 1 ? "+" : "-");
			a = cur == 1 ? RECOVERY : ANDROID;
			goto done;
		}
		sel = cur == 2 ? 1 : 0;
		prog = cur == 1 || cur == 2 ? (int)((t - since) * 1000 / HOLD_MS) : 1000;
		secs = (int)((end - t + 999) / 1000);
		f = sel * 100000 + (prog / 100) * 100 + secs;
		if (f != frame && display_ok) {
			frame = f;
			snprintf(bootloop_count, sizeof(bootloop_count), "Recovery in %d s", secs);
			bootloop_menu.selected = sel;
			bootloop_menu.progress = prog;
			display_draw(&bootloop_menu);
		}
		sleep_ms(20);
	}
	klog("bootloop prompt: no answer; recovery\n");
done:
	for (i = 0; i < n_keys; i++)
		close(keys[i]);
	n_keys = 0;
	return a;
}

/* --- CACHE and logs ------------------------------------------------------------------------ */

/* Finds the CACHE partition by its GPT name (PARTNAME) and returns its /dev node. */
static int find_cache(char *node, size_t size)
{
	return find_partition("cache", node, size);
}

static int mount_cache(void)
{
	char node[80];

	if (cache_mounted)
		return 0;
	if (find_cache(node, sizeof(node))) {
		klog("CACHE partition not found\n");
		return -ENOENT;
	}
	mkdir(CACHE_MNT, 0700);
	if (mount(node, CACHE_MNT, "ext4", MS_NOATIME | MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL)) {
		klog("failed to mount %s: %d\n", node, errno);
		rmdir(CACHE_MNT);
		return -EIO;
	}
	mkdir(SBL_DIR, 0700);
	mkdir(LOG_DIR, 0700);
	cache_mounted = 1;
	return 0;
}

static void umount_cache(void)
{
	if (!cache_mounted)
		return;
	sync();
	umount2(CACHE_MNT, MNT_DETACH);
	rmdir(CACHE_MNT);
	cache_mounted = 0;
}

static void copy_file(const char *src, const char *dst)
{
	char buf[65536];
	ssize_t n;
	long total = 0;
	int in = open(src, O_RDONLY | O_CLOEXEC), out;

	if (in < 0)
		return;
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (out < 0) {
		close(in);
		return;
	}
	while (total < LOG_MAX && (n = read(in, buf, sizeof(buf))) > 0) {
		if (write(out, buf, n) != n)
			break;
		total += n;
	}
	fsync(out);
	close(out);
	close(in);
}

/* Takes the panic message ("Kernel panic - not syncing: ...", else "Internal error: ...") from a
 * pstore dmesg record into prev_reason. */
static void panic_reason(const char *path)
{
	static char buf[65536];
	const char *keys[] = { "Kernel panic - not syncing: ", "Internal error: ", "Unable to handle " };
	char *p, *end;
	ssize_t n;
	size_t i;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return;
	buf[n] = 0;
	for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		p = strstr(buf, keys[i]);
		if (!p)
			continue;
		if (i == 0)
			p += strlen(keys[i]);
		end = strchr(p, '\n');
		if (end)
			*end = 0;
		snprintf(prev_reason, sizeof(prev_reason), "%s%.60s", i == 0 ? "Kernel panic: " : "", p);
		klog("previous boot: %s\n", prev_reason);
		return;
	}
	snprintf(prev_reason, sizeof(prev_reason), "Kernel panic");
}

static void save_logs(void)
{
	char dir[160], src[300], dst[400], text[16];
	int slot = 0, fd;
	ssize_t n;
	DIR *d;
	struct dirent *e;

	if (mount_cache())
		return;
	fd = open(LOG_DIR "/next", O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = read(fd, text, sizeof(text) - 1);
		close(fd);
		if (n > 0) {
			text[n] = 0;
			slot = atoi(text) % LOG_SLOTS;
		}
	}
	snprintf(dir, sizeof(dir), LOG_DIR "/%d", slot);
	mkdir(dir, 0700);
	snprintf(dst, sizeof(dst), "%s/last_kmsg", dir);
	copy_file("/proc/last_kmsg", dst);
	mkdir(PSTORE_MNT, 0700);
	if (!mount("pstore", PSTORE_MNT, "pstore", MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL)) {
		d = opendir(PSTORE_MNT);
		while (d && (e = readdir(d))) {
			if (e->d_name[0] == '.')
				continue;
			snprintf(src, sizeof(src), PSTORE_MNT "/%s", e->d_name);
			snprintf(dst, sizeof(dst), "%s/%s", dir, e->d_name);
			copy_file(src, dst);
			if (!strncmp(e->d_name, "dmesg-ramoops", 13)) {
				/*
				 * Panic/oops record of the previous boot. Erased after the copy so the
				 * next one is always fresh (pstore keeps a record until it is deleted;
				 * a 15/11 ExtremeKRNL record was still there on 28/11).
				 */
				panic_reason(src);
				if (unlink(src))
					klog("cannot erase %s: %d\n", src, errno);
			}
		}
		if (d)
			closedir(d);
		umount2(PSTORE_MNT, MNT_DETACH);
	}
	rmdir(PSTORE_MNT);
	fd = open(LOG_DIR "/next", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd >= 0) {
		n = snprintf(text, sizeof(text), "%d\n", (slot + 1) % LOG_SLOTS);
		write(fd, text, n);
		fsync(fd);
		close(fd);
	}
	klog("previous boot logs saved to /cache/shitbootloader/logs/%d\n", slot);
}

/* Appends this boot's log to sbl.log (starting over once it grows past 64 KiB). */
static void write_sbl_log(void)
{
	struct stat st;
	int fd, flags = O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW;

	if (mount_cache())
		return;
	if (!stat(SBL_LOG, &st) && st.st_size > SBL_LOG_MAX)
		flags |= O_TRUNC;
	fd = open(SBL_LOG, flags, 0600);
	if (fd < 0)
		return;
	write(fd, "=== boot ===\n", 13);
	write(fd, log_buf, log_len);
	fsync(fd);
	close(fd);
}

/*
 * After kexec the new kernel's log is not kept in pstore: a child copies /dev/kmsg to
 * /cache/shitbootloader/kexec_kmsg.log for 90 s (fsync every second) while Android starts, so a
 * failure after the SBL leaves the new kernel's log on CACHE.
 */
static void kmsg_logger(void)
{
	char buf[4096];
	long end;
	int in, out;
	ssize_t n;

	if (!cache_mounted || fork() != 0)
		return;
	prctl(PR_SET_NAME, "sbl-kmsg", 0, 0, 0);
	in = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	out = open(SBL_DIR "/kexec_kmsg.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (in < 0 || out < 0)
		_exit(0);
	end = now_ms() + 90000;
	while (now_ms() < end) {
		while ((n = read(in, buf, sizeof(buf))) > 0)
			if (write(out, buf, n) != n)
				_exit(0);
		fsync(out);
		sleep_ms(1000);
	}
	close(out);
	_exit(0);
}

/* --- Failed boots -------------------------------------------------------------------------- */

/*
 * Every Android start handed over by the SBL (kexec or safe mode) leaves boot_pending on CACHE.
 * On the next start, the previous boot counts as confirmed when its log (/proc/last_kmsg) has the
 * message of the HyOS990 boot timer (ExtremeKRNL patch 0009), printed when Android reports
 * sys.boot_completed=1; otherwise it counts as a failure. Starts that were not Android boots by
 * the SBL (recovery, Download) leave no marker and are not judged.
 */
/*
 * Judges the previous boot from /proc/last_kmsg (1 confirmed, 0 failed, -1 not judged). Only the
 * part after the last "Linux version" counts: the Samsung buffer can still hold older boots. The
 * boot is confirmed by the HyOS990 boot timer message, or, because the 2 MiB buffer wraps long
 * before a long session ends (27/11/2026: every safe-mode boot counted as a failure), by an orderly
 * reboot (sec_reboot) without a kernel panic and without a kexec hand-over in that boot.
 */
static int previous_boot_confirmed(void)
{
	const size_t max = 4 << 20;
	char *buf = malloc(max), *start, *p;
	size_t have = 0;
	ssize_t n;
	int fd = open("/proc/last_kmsg", O_RDONLY | O_CLOEXEC), confirmed;

	if (fd < 0 || !buf) {
		if (fd >= 0)
			close(fd);
		free(buf);
		return -1;
	}
	while (have < max - 1 && (n = read(fd, buf + have, max - 1 - have)) > 0)
		have += n;
	close(fd);
	start = buf;
	for (p = buf; (p = memmem(p, have - (p - buf), "Linux version", 13)); p += 13)
		start = p;
	have -= start - buf;
	if (memmem(start, have, BOOT_CONFIRMED_MSG, sizeof(BOOT_CONFIRMED_MSG) - 1))
		confirmed = 1;
	else
		confirmed = memmem(start, have, "sec_reboot (", 12) &&
			    !memmem(start, have, "Kernel panic", 12) &&
			    !memmem(start, have, "Starting new kernel", 19);
	free(buf);
	return confirmed;
}

/* Reads a small text file into buf (NUL-terminated, trailing newline removed). 0 on success. */
static int read_small(const char *path, char *buf, size_t size)
{
	ssize_t n;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	n = read(fd, buf, size - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = 0;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		buf[--n] = 0;
	return 0;
}

/* Value of "key=" in a key=value text (into out), or "" when missing. */
static void text_value(const char *text, const char *key, char *out, size_t size)
{
	size_t len = strlen(key);
	const char *p = text, *end;

	out[0] = 0;
	while ((p = strstr(p, key))) {
		if ((p == text || p[-1] == '\n') && p[len] == '=') {
			p += len + 1;
			end = strchr(p, '\n');
			snprintf(out, size, "%.*s", (int)(end ? (size_t)(end - p) : strlen(p)), p);
			return;
		}
		p += len;
	}
}

#define KERNEL_LOGS CACHE_MNT "/hyos990-logs"

/*
 * Judges the boot that had this boot_id from the HyOS990 kernel log collector on CACHE (kernel
 * patch 0019: a boot_id file and boot=waiting|confirmed|timeout in snapshot.txt of each slot,
 * with a last copy when Android confirms the boot). 1 confirmed, 0 failed (prev_reason says why),
 * -1 when the kernel does not write boot_id (older kernel: judged from /proc/last_kmsg).
 */
static int judge_from_cache(const char *boot_id)
{
	char path[160], text[512], id[64], state[16], reason[64], secs[24];
	int slot, any = 0;

	for (slot = 0; slot < 4; slot++) {
		snprintf(path, sizeof(path), KERNEL_LOGS "/slot-%d/boot_id", slot);
		if (read_small(path, id, sizeof(id)))
			continue;
		any = 1;
		if (strcmp(id, boot_id))
			continue;
		snprintf(path, sizeof(path), KERNEL_LOGS "/slot-%d/snapshot.txt", slot);
		if (read_small(path, text, sizeof(text)))
			text[0] = 0;
		text_value(text, "boot", state, sizeof(state));
		text_value(text, "motivo", reason, sizeof(reason));
		text_value(text, "boot_seconds", secs, sizeof(secs));
		klog("previous boot in kernel log slot %d: boot=%s, last copy %s at %s s\n", slot,
		     state[0] ? state : "?", reason[0] ? reason : "?", secs[0] ? secs : "?");
		if (!strcmp(state, "confirmed"))
			return 1;
		if (prev_reason[0])
			return 0; /* panic message from pstore */
		if (!strcmp(state, "timeout"))
			snprintf(prev_reason, sizeof(prev_reason), "Timed out: not booted after %s s", secs);
		else if (reason[0] && strcmp(reason, "periodico-kernel"))
			snprintf(prev_reason, sizeof(prev_reason), "Rebooted (%.30s) at %s s, before booting",
				 reason, secs);
		else
			snprintf(prev_reason, sizeof(prev_reason), "Stopped at about %s s (freeze or reset)",
				 secs);
		return 0;
	}
	if (!any)
		return -1;
	if (!prev_reason[0])
		snprintf(prev_reason, sizeof(prev_reason), "Stopped early, before the first log copy");
	klog("previous boot: no kernel log slot with its boot_id\n");
	return 0;
}

static int read_failures(void)
{
	char text[16] = "";
	int fd = open(BOOT_FAILURES, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return 0;
	if (read(fd, text, sizeof(text) - 1) < 0)
		text[0] = 0;
	close(fd);
	return atoi(text);
}

static void write_marker(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);

	if (fd < 0) {
		klog("cannot write %s: %d\n", path, errno);
		return;
	}
	if (write(fd, text, strlen(text)) < 0)
		klog("cannot write %s: %d\n", path, errno);
	fsync(fd);
	close(fd);
}

static void write_failures(int count)
{
	char text[16];

	snprintf(text, sizeof(text), "%d\n", count);
	write_marker(BOOT_FAILURES, text);
}

/* Judges the previous start and returns the consecutive failed boots (0 after a confirmed one). */
static int count_failures(void)
{
	int failures, confirmed;
	char pending[64];

	if (mount_cache())
		return 0;
	failures = read_failures();
	if (access(BOOT_PENDING, F_OK))
		return failures;
	if (read_small(BOOT_PENDING, pending, sizeof(pending)))
		pending[0] = 0;
	unlink(BOOT_PENDING);
	/* boot_pending holds the boot_id of that boot since 0.3.0 ("1" before). */
	confirmed = strlen(pending) >= 32 ? judge_from_cache(pending) : -1;
	if (confirmed < 0)
		confirmed = previous_boot_confirmed();
	if (confirmed > 0) {
		prev_reason[0] = 0;
		prev_confirmed = 1;
	}
	if (confirmed < 0) {
		klog("previous boot not judged: no /proc/last_kmsg\n");
		return failures;
	}
	failures = confirmed ? 0 : failures + 1;
	klog("previous boot %s; failed boots in a row: %d\n", confirmed ? "confirmed" : "not confirmed",
	     failures);
	write_failures(failures);
	return failures;
}

/* Called right before handing the boot over to Android (kexec or safe mode). */
static void mark_boot_pending(void)
{
	char id[64], text[72];

	if (mount_cache())
		return;
	/* This boot's id: the next start finds its kernel log slot by it (judge_from_cache). */
	if (read_small("/proc/sys/kernel/random/boot_id", id, sizeof(id)))
		snprintf(id, sizeof(id), "1");
	snprintf(text, sizeof(text), "%s\n", id);
	write_marker(BOOT_PENDING, text);
}

/* --- Exits --------------------------------------------------------------------------------- */

static void reboot_to(const char *reason)
{
	klog("rebooting: %s\n", reason);
	vibrate(80);
	watch_firmware();
	write_sbl_log();
	umount_cache();
	display_close();
	syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART2, reason);
	klog("reboot failed: %d\n", errno);
}

/*
 * The HyOS990 kernel log collector (hyos-cachelog) mounts CACHE on LOG_MOUNTPOINT in the /dev of PID 1
 * and copies its logs there every second until the first copy, then every 30 s. During the menu
 * that mount landed in the SBL /dev, which start_android() drops; by the next copy SELinux was
 * enforcing and refused to mount again (EACCES), so the copy with boot=confirmed was never written and
 * every confirmed boot counted as a failure (Galaxy M21s, 21/12/2026). A plain file at the mount
 * point makes the collector fail (ENOTDIR) and try again each second, until the first stage init of
 * Android puts its own /dev on top.
 */
#define LOG_MOUNTPOINT "/dev/.hyos990-cache-root"
static int hold_log_collector;

static void block_log_mountpoint(void)
{
	int fd = open(LOG_MOUNTPOINT, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);

	if (fd < 0)
		klog("log collector not held: %d\n", errno);
	else
		close(fd);
}

/* Undoes the SBL mounts and executes Android's init in this process (PID 1). */
static void start_android(char **envp)
{
	char *args[] = { "/init", NULL };

	write_sbl_log();
	umount_cache();
	if (kmsg >= 0)
		close(kmsg);
	umount2("/sys", MNT_DETACH);
	umount2("/proc", MNT_DETACH);
	umount2("/dev", MNT_DETACH);
	/* The /dev directory of the ramdisk, visible until init mounts its own. */
	if (hold_log_collector)
		block_log_mountpoint();
	execve(INIT_ANDROID, args, envp);

	/* Without Android's init there is no boot: go back to recovery so the user can repair. */
	mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755");
	mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	klog("execve(%s) failed: %d\n", INIT_ANDROID, errno);
	reboot_to("recovery");
}

/*
 * Rollback test hook (02/12/2026): /cache/shitbootloader/test_fail_boots holds N; each kernel
 * started by the loader takes one off and reboots before Android, so the next N boots fail the
 * way a broken kernel does (unconfirmed), and the hook ends by itself. Returns 1 to fail this boot.
 */
static int test_fail_boot(void)
{
	char text[16], next[16];
	int n;

	if (!cache_mounted || read_small(TEST_FAIL_BOOTS, text, sizeof(text)))
		return 0;
	n = atoi(text);
	if (n <= 0) {
		unlink(TEST_FAIL_BOOTS);
		return 0;
	}
	if (n == 1)
		unlink(TEST_FAIL_BOOTS);
	else {
		snprintf(next, sizeof(next), "%d\n", n - 1);
		write_marker(TEST_FAIL_BOOTS, next);
	}
	return 1;
}

/* "key=value" line of a small text file (into out); returns 0 when found. */
static int file_value(const char *path, const char *key, char *out, size_t size)
{
	char text[256], *line, *save = NULL;
	size_t klen = strlen(key);

	if (read_small(path, text, sizeof(text)))
		return -1;
	for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
		if (!strncmp(line, key, klen) && line[klen] == '=') {
			snprintf(out, size, "%s", line + klen + 1);
			return 0;
		}
	return -1;
}

/* First start of the kernel trial's slot: adds "started=1" (see loader_rollback). */
static void mark_trial_started(int slot)
{
	char trial_slot[8] = "", started[8] = "", text[256];
	int fd;

	if (access(KERNEL_TRIAL, F_OK) || file_value(KERNEL_TRIAL, "slot", trial_slot, sizeof(trial_slot)) ||
	    strcmp(trial_slot, slot_name(slot)) ||
	    (!file_value(KERNEL_TRIAL, "started", started, sizeof(started)) && !strcmp(started, "1")))
		return;
	if (read_small(KERNEL_TRIAL, text, sizeof(text) - 12))
		return;
	if (text[0] && text[strlen(text) - 1] != '\n')
		strcat(text, "\n");
	strcat(text, "started=1\n");
	fd = open(KERNEL_TRIAL, O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return;
	if (write(fd, text, strlen(text)) < 0)
		klog("cannot mark the kernel trial started: %d\n", errno);
	fsync(fd);
	close(fd);
	klog("kernel trial of slot %s started\n", slot_name(slot));
}

static void note_rollback(const char *text)
{
	klog("rollback: %s", text);
	write_marker(ROLLBACK_NOTE, text);
}

/*
 * Loader kernel, before choosing a slot (02/12/2026). After a confirmed boot, a kernel trial of
 * that slot is over (the kernel works). After MAX_FAILURES failed boots in a row of last_slot:
 *   - kernel trial of that slot: write the saved boot image back to the boot partition, check it
 *     and reboot into it (the device is back to the boot it had before the trial);
 *   - unconfirmed slot (an update) with a bootable other slot: mark it unbootable, as an AOSP
 *     bootloader does when the tries run out, so choose_slot starts the other one (previous
 *     system and kernel); update_engine sees the rollback on that boot.
 * Returns 1 when it rolled back to the other slot (failures start over), 0 when there was nothing
 * to roll back. Does not return after restoring the boot partition.
 */
static int loader_rollback(int failures)
{
	char last[8] = "", trial_slot[8] = "", restore[64] = "", started[8] = "", text[160];
	int slot, other;

	if (mount_cache())
		return 0;
	if (!read_small(LAST_SLOT, last, sizeof(last)))
		last[strcspn(last, "\n")] = 0;
	slot = slot_index(last);
	if (!access(KERNEL_TRIAL, F_OK)) {
		file_value(KERNEL_TRIAL, "slot", trial_slot, sizeof(trial_slot));
		file_value(KERNEL_TRIAL, "restore", restore, sizeof(restore));
		file_value(KERNEL_TRIAL, "started", started, sizeof(started));
		/*
		 * The trial is written during a confirmed boot of the old kernel: only a confirmed boot
		 * after the loader started the trial slot (started=1, loader_boot) proves the new kernel.
		 */
		if (prev_confirmed && slot >= 0 && !strcmp(trial_slot, last) && !strcmp(started, "1")) {
			klog("kernel trial of slot %s passed (confirmed boot)\n", last);
			unlink(KERNEL_TRIAL);
		}
	}
	if (failures < MAX_FAILURES || slot < 0)
		return 0;
	if (!access(KERNEL_TRIAL, F_OK) && !strcmp(trial_slot, last) && restore[0]) {
		show(1, 1000, "The new kernel did not boot", "Restoring the previous boot...", NULL);
		if (!restore_boot_from_prism(restore)) {
			snprintf(text, sizeof(text), "kernel trial of slot %s failed %d times; boot restored from %s\n",
				 last, failures, restore);
			note_rollback(text);
			unlink(KERNEL_TRIAL);
			unlink(LAST_SLOT);
			write_failures(0);
			reboot_to("");
			return 0;
		}
		snprintf(text, sizeof(text), "kernel trial of slot %s failed; restoring %s FAILED\n", last, restore);
		note_rollback(text);
		/* The boot partition may be half written: Recovery is the way out (Boot problem). */
		return 0;
	}
	other = slot_roll_back(slot);
	if (other < 0)
		return 0;
	snprintf(text, sizeof(text), "slot %s failed %d times before being confirmed; rolled back to slot %s\n",
		 last, failures, slot_name(other));
	note_rollback(text);
	write_failures(0);
	return 1;
}

/*
 * Loader kernel (slots.c, sbl_loader()): start the chosen slot with kexec; when its image is
 * missing or kexec_load refuses it, the other slot; with neither, Recovery. Never returns on
 * success.
 */
static int loader_boot(void)
{
	static char hint[64];
	int slot, tried[SLOT_COUNT] = { 0 };

	close_touch();
	slot = choose_slot();
	if (!mount_cache() && !access(TEST_BOOT, F_OK)) {
		/* Consumed first: if this kernel never comes back, the next start is a normal one. */
		if (rename(TEST_BOOT, TEST_BOOT_USED)) {
			klog("loader: test image not renamed (%d); ignored\n", errno);
		} else {
			int dfd = open(SBL_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

			if (dfd >= 0) {
				fsync(dfd);
				close(dfd);
			}
			show(0, 1000, "Booting test kernel...", NULL, NULL);
			if (!kexec_test_image(TEST_BOOT_USED, slot < 0 ? 0 : slot)) {
				klog("loader: starting the one-shot test kernel with kexec\n");
				watch_firmware();
				write_sbl_log();
				umount_prism();
				umount_cache();
				kexec_now();
				/* kexec reboot failed: go on with the normal boot. */
				mount_cache();
			}
			klog("loader: test kernel not started; normal boot\n");
		}
	}
	for (int attempt = 0; attempt < SLOT_COUNT; attempt++) {
		if (slot < 0 || tried[slot]) {
			slot = -1;
			for (int s = 0; s < SLOT_COUNT; s++)
				if (!tried[s] && slot_has_boot(s))
					slot = s;
			if (slot < 0)
				break;
			klog("loader: falling back to slot %s\n", slot_name(slot));
		}
		tried[slot] = 1;
		snprintf(hint, sizeof(hint), "Booting system (slot %s)...", slot_name(slot));
		show(0, 1000, hint, NULL, NULL);
		if (kexec_slot(slot))
			continue;
		klog("loader: starting slot %s with kexec\n", slot_name(slot));
		mark_boot_pending();
		if (!mount_cache()) {
			int fd = open(KEXEC_PENDING, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

			if (fd >= 0) {
				fsync(fd);
				close(fd);
			}
			/* The next start rolls back this slot if its boot fails (loader_rollback). */
			snprintf(hint, sizeof(hint), "%s\n", slot_name(slot));
			write_marker(LAST_SLOT, hint);
			mark_trial_started(slot);
		}
		watch_firmware();
		write_sbl_log();
		umount_prism();
		umount_cache();
		/*
		 * /dev/fb0 stays open: releasing it turns the panel off (decon_release -> decon_disable),
		 * and the real kernel only uses a panel it finds on. The loader kernel (HyOS990 patch 0021)
		 * stops the DECON DMA on kexec and leaves the panel showing this message.
		 */
		kexec_now();
		/* kexec reboot failed: nothing else can start a kernel from here. */
		break;
	}
	klog("loader: no slot could be started\n");
	show(1, 1000, "No bootable kernel slot", "Rebooting to Recovery...", NULL);
	write_sbl_log();
	reboot_to("recovery");
	return 1;
}

int main(int argc, char **argv, char **envp)
{
	static char hint[64];
	enum action a;
	int slot, failures;

	(void)argc;
	(void)argv;
	mkdir("/dev", 0755);
	mkdir("/proc", 0555);
	mkdir("/sys", 0555);
	mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755");
	mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);

	if (in_kexec_kernel()) {
		/* Second kernel, started by this SBL: the slot was already chosen. */
		klog("ShitBootloader %s: kernel started by kexec; continuing to Android\n", VERSION);
		/* The UFS partitions appear asynchronously: wait for CACHE (up to 10 s). */
		for (int i = 0; i < 50 && mount_cache(); i++)
			sleep_ms(200);
		if (!cache_mounted)
			klog("kexec: CACHE not mounted in the new kernel\n");
		else if (!rename(KEXEC_PENDING, KEXEC_REACHED))
			klog("kexec confirmed: marker renamed to kexec_reached\n");
		else
			klog("kexec: marker not renamed: %d\n", errno);
		/*
		 * The marker the first kernel left holds its own boot_id, but the CACHE log slots and the
		 * Android confirmation are this kernel's: without this, every kexec boot counted as a
		 * failure and the 7th went to Recovery (01/12/2026).
		 */
		if (cache_mounted)
			mark_boot_pending();
		kmsg_logger();
		write_sbl_log();
		if (test_fail_boot()) {
			/* Test of the rollback (02/12/2026): this boot "fails" before Android. */
			klog("kexec: simulated failed boot (test_fail_boots), rebooting\n");
			reboot_to("");
		}
		if (kexec_diag_value() == 7) {
			/* Diagnosis: the SBL of the new kernel runs; reboot normally from here. */
			klog("kexec: diagnostic stage 7 reached, rebooting\n");
			reboot_to("diag7");
		}
		firmware_requests(1, 1);
		start_android(envp);
		return 1;
	}
	klog("ShitBootloader %s started\n", VERSION);
	hold_log_collector = 1;
	block_log_mountpoint();

	firmware_requests(1, 0);
	display_ok = !display_open();
	vibrate(60);
	a = choose();
	klog("choice: %s\n", a == RECOVERY ? "recovery" : a == DOWNLOAD ? "download" : "android");
	if (a == RECOVERY)
		show(1, 1000, "Rebooting to Recovery...", NULL, NULL);
	else if (a == DOWNLOAD)
		show(2, 1000, "Rebooting to Download mode...", NULL, NULL);
	save_logs();
	failures = count_failures();

	if (a != ANDROID)
		close_touch();
	if (a == RECOVERY)
		reboot_to("recovery");
	else if (a == DOWNLOAD)
		reboot_to("download");

	/* Loader kernel: roll back when it can; Boot problem only when nothing can be rolled back. */
	if (a == ANDROID && sbl_loader() && loader_rollback(failures))
		failures = 0;
	if (failures >= MAX_FAILURES) {
		klog("%d failed boots in a row; asking\n", failures);
		a = bootloop_prompt(failures);
		if (a == RECOVERY || a == DOWNLOAD) {
			/* The counter starts over, so the boot after the repair is tried again. */
			write_failures(0);
			bootloop_menu.selected = a == RECOVERY ? 0 : 2;
			bootloop_menu.hint[0] = a == RECOVERY ? "Rebooting to Recovery..." : "Rebooting to Download mode...";
			bootloop_menu.hint[1] = bootloop_menu.hint[2] = NULL;
			if (display_ok)
				display_draw(&bootloop_menu);
			close_touch();
			reboot_to(a == RECOVERY ? "recovery" : "download");
			return 1;
		}
		/* Try again: the counter stays, so another failure asks again. */
		klog("bootloop prompt: trying the system again\n");
	}
	if (a == ANDROID && !sbl_loader() && access(KEXEC_ENABLE, F_OK)) {
		/* kexec off: Android on this kernel. */
		close_touch();
		klog("booting %s on this kernel (kexec off)\n", INIT_ANDROID);
		mark_boot_pending();
		show(0, 1000, "Booting system...", NULL, NULL);
		display_keep();
		start_android(envp);
		return 1;
	}

	if (sbl_loader()) {
		/*
		 * Loader kernel: no safe mode on this kernel (it has no secure world, so Android would
		 * have no keymaster). A failed slot is handled by its tries in bootloader_control.
		 */
		if (!mount_cache()) {
			unlink(KEXEC_PENDING);
			unlink(KEXEC_REACHED);
		}
		return loader_boot();
	}
	if (!mount_cache() && (!access(KEXEC_PENDING, F_OK) || !access(KEXEC_REACHED, F_OK))) {
		/*
		 * The previous kexec did not end in a confirmed boot: do not loop, boot this kernel.
		 * kexec_reached means the new kernel's SBL ran (its log is in kexec_kmsg.log).
		 */
		klog("previous kexec %s; safe mode this time\n", access(KEXEC_REACHED, F_OK) ?
		     "did not reach the new kernel" : "reached the new kernel's SBL, Android not confirmed");
		unlink(KEXEC_PENDING);
		unlink(KEXEC_REACHED);
		goto safe_mode;
	}
	close_touch();
	slot = choose_slot();
	if (slot < 0) {
		show(1, 1000, "No bootable slot", "Rebooting to Recovery...", NULL);
		reboot_to("recovery");
		return 1;
	}
	snprintf(hint, sizeof(hint), "Booting system (slot %s)...", slot_name(slot));
	show(0, 1000, hint, NULL, NULL);
	if (!kexec_slot(slot)) {
		klog("starting slot %s with kexec\n", slot_name(slot));
		mark_boot_pending();
		if (!mount_cache()) {
			int fd = open(KEXEC_PENDING, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

			if (fd >= 0) {
				fsync(fd);
				close(fd);
			}
		}
		watch_firmware();
		write_sbl_log();
		umount_cache();
		display_close();
		kexec_now();
		display_ok = !display_open();
	}
	if (!mount_cache())
		unlink(KEXEC_PENDING);

safe_mode:

	/*
	 * kexec failed: continue on this kernel (safe mode). The message stays until the boot
	 * animation: releasing /dev/fb0 would turn the display off (decon_release ->
	 * decon_disable), so a child process keeps it open.
	 */
	klog("safe mode: %s on the same kernel\n", INIT_ANDROID);
	mark_boot_pending();
	show(0, 1000, "Booting system (safe mode)...", NULL, NULL);
	display_keep();
	start_android(envp);
	return 1;
}
