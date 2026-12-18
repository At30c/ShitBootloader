// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * ShitBootloader: boot slots and kexec.
 *
 * Slot A is the boot partition (the one S-Boot loads); slot B is the prism partition (Samsung
 * CSC content, unused by HyperOS) holding a second boot.img. The state lives in the AOSP
 * bootloader_control structure (libboot_control layout) at offset 2048 of misc, so a future
 * AOSP boot HAL reads and writes the same bytes.
 *
 * The chosen slot is started with kexec_load: the boot.img v2 kernel (raw arm64 Image) and
 * ramdisk, the device tree the bootloader gave this kernel (/sys/firmware/fdt) with /chosen
 * rewritten (command line and initrd), and a 40-byte purgatory that puts the DTB address in x0
 * and jumps to the kernel. The new command line adds "sbl.kexec=1" (the SBL of the next kernel
 * then goes straight to Android) and "androidboot.sbl.slot=_a|_b" (ro.boot.sbl.slot).
 *
 * Own code. Formats: AOSP bootloader_control (bootloader_message.h, Apache-2.0), Android
 * boot.img header v2, Devicetree Specification (flattened tree), Linux arm64 boot protocol.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "slots.h"

void klog(const char *fmt, ...);

#define BOOTCTRL_OFFSET 2048
#define BOOTCTRL_MAGIC 0x42414342 /* "BCAB" */
#define BOOT_MAGIC "ANDROID!"
#define PAGE 4096UL

/*
 * Physical layout (first RAM bank of the SM-G986B/G985F, from /proc/iomem). The first two
 * tests put the new Image over the running kernel (0x80080000, then at the running kernel's own
 * "Kernel code" address, which S-Boot varies between boots) and the device reset right after
 * "Bye!" with no output from the new kernel. Hypothesis: the Samsung EL2 hypervisor (uh/harx)
 * keeps the running kernel protected at stage 2. The new Image now goes to a free 2 MiB aligned
 * base above the end of the running kernel ("Kernel data"), at base + text_offset and below
 * 0x88000000; the DTB, the purgatory and the ramdisk go to the free range from 0x99400000
 * (within 512 MiB of the kernel).
 */
/* When this file exists on CACHE, the purgatory loops forever instead of jumping (diagnosis). */
#define PURGATORY_HANG "/sbl_cache/shitbootloader/purgatory_hang"
/* When this file exists, the purgatory asks the firmware for an immediate reset (diagnosis). */
#define PURGATORY_RESET "/sbl_cache/shitbootloader/purgatory_reset"
/* Stage (1..6) for the diagnostic checkpoints of the HyOS990 kernel (patch 0016), passed in x1. */
#define KEXEC_DIAG "/sbl_cache/shitbootloader/kexec_diag"
#define KERNEL_LIMIT 0x88000000UL
#define AUX_BASE 0x99400000UL
#define AUX_LIMIT 0xba000000UL
#define MB2 0x200000UL

static const char *const slot_part[SLOT_COUNT] = { "boot", "prism" };

/*
 * Loader mode (01/12/2026): the boot partition holds the HyOS990 loader kernel (no secure world,
 * HyOS990 configs/kernel/lineage/loader.config) and /sbl/loader in the ramdisk. The secure world
 * (TEEGRIS, secure camera, SRPMB) accepts its setup once per physical boot, so the real kernel must
 * be the first one that touches it: the loader always kexecs, and the slots are boot.img files (the
 * real kernel with the SBL ramdisk) instead of partitions. The slot follows the system slot of the
 * AOSP bootloader_control, so kernel _a goes with system_a and kernel _b with system_b.
 *
 * The files live on the prism partition, the ext4 "hyos_rescue" that HyOS990 mounts on /mnt/rescue
 * (its rescue module formats it once): /hyos990-boot/boot_a.img and boot_b.img, written by the ROM
 * ZIP and by the A/B OTA postinstall. The recovery never wipes prism. CACHE
 * (/cache/shitbootloader/boot_<x>.img, the first tests) is still read when prism has no image.
 */
#define LOADER_MARK "/sbl/loader"
#define PRISM_MNT "/sbl_prism"
static const char *const slot_file[SLOT_COUNT][2] = {
	{ PRISM_MNT "/hyos990-boot/boot_a.img", "/sbl_cache/shitbootloader/boot_a.img" },
	{ PRISM_MNT "/hyos990-boot/boot_b.img", "/sbl_cache/shitbootloader/boot_b.img" },
};
static int prism_mounted;

int find_partition(const char *name, char *node, size_t size);

/* Mounts prism read-only (once); the files are only read. */
static void mount_prism(void)
{
	char node[80];

	if (prism_mounted)
		return;
	if (find_partition("prism", node, sizeof(node))) {
		klog("prism partition not found\n");
		prism_mounted = -1;
		return;
	}
	mkdir(PRISM_MNT, 0700);
	if (mount(node, PRISM_MNT, "ext4", MS_RDONLY | MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL)) {
		klog("prism: not mounted as ext4 (%d)\n", errno);
		rmdir(PRISM_MNT);
		prism_mounted = -1;
		return;
	}
	prism_mounted = 1;
}

void umount_prism(void)
{
	if (prism_mounted == 1 && !umount2(PRISM_MNT, MNT_DETACH))
		rmdir(PRISM_MNT);
	prism_mounted = 0;
}

int sbl_loader(void)
{
	return !access(LOADER_MARK, F_OK);
}

/* The slot boot.img: a file in loader mode, the slot partition otherwise. */
static int open_slot(int slot)
{
	char node[80];

	if (sbl_loader()) {
		mount_prism();
		for (int i = 0; i < 2; i++) {
			int fd = open(slot_file[slot][i], O_RDONLY | O_CLOEXEC);

			if (fd >= 0)
				return fd;
		}
		return -1;
	}
	if (find_partition(slot_part[slot], node, sizeof(node)))
		return -1;
	return open(node, O_RDONLY | O_CLOEXEC);
}
static const char *const slot_suffix[SLOT_COUNT] = { "_a", "_b" };

/* --- Partitions ---------------------------------------------------------------------------- */

int find_partition(const char *name, char *node, size_t size)
{
	DIR *d = opendir("/sys/class/block");
	struct dirent *e;
	char path[300], line[128], dev[64];
	int found = 0;

	if (!d)
		return -errno;
	while (!found && (e = readdir(d))) {
		FILE *f;

		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", e->d_name);
		f = fopen(path, "re");
		if (!f)
			continue;
		dev[0] = 0;
		while (fgets(line, sizeof(line), f)) {
			line[strcspn(line, "\n")] = 0;
			if (!strncmp(line, "DEVNAME=", 8))
				snprintf(dev, sizeof(dev), "%s", line + 8);
			else if (!strncmp(line, "PARTNAME=", 9) && !strcasecmp(line + 9, name))
				found = 1;
		}
		fclose(f);
		if (found && dev[0])
			snprintf(node, size, "/dev/%s", dev);
		else
			found = 0;
	}
	closedir(d);
	return found ? 0 : -ENOENT;
}

static int read_at(const char *part, off_t off, void *buf, size_t len)
{
	char node[80];
	int fd, ok;

	if (find_partition(part, node, sizeof(node)))
		return -ENOENT;
	fd = open(node, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ok = pread(fd, buf, len, off) == (ssize_t)len;
	close(fd);
	return ok ? 0 : -EIO;
}

static int write_at(const char *part, off_t off, const void *buf, size_t len)
{
	char node[80];
	int fd, ok;

	if (find_partition(part, node, sizeof(node)))
		return -ENOENT;
	fd = open(node, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ok = pwrite(fd, buf, len, off) == (ssize_t)len && !fsync(fd);
	close(fd);
	return ok ? 0 : -EIO;
}

/* --- bootloader_control -------------------------------------------------------------------- */

static uint32_t crc32_le(const uint8_t *p, size_t n)
{
	uint32_t crc = 0xffffffff;

	while (n--) {
		crc ^= *p++;
		for (int i = 0; i < 8; i++)
			crc = (crc >> 1) ^ (0xedb88320 & -(crc & 1));
	}
	return ~crc;
}

static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

/*
 * struct bootloader_control (32 bytes): slot_suffix[4], magic, version, nb_slot:3 +
 * recovery_tries_remaining:3, merge_status:3, reserved0, slot_metadata[4] (priority:4,
 * tries_remaining:3, successful_boot:1 | verity_corrupted:1, reserved:7), reserved1[8], crc32_le.
 */
int bootctrl_read(struct bootctrl *c)
{
	uint8_t raw[32];

	if (read_at("misc", BOOTCTRL_OFFSET, raw, sizeof(raw)))
		return -EIO;
	if (get32(raw + 4) != BOOTCTRL_MAGIC || get32(raw + 28) != crc32_le(raw, 28))
		return -EINVAL;
	for (int s = 0; s < SLOT_COUNT; s++) {
		c->slot[s].priority = raw[12 + 2 * s] & 0x0f;
		c->slot[s].tries = raw[12 + 2 * s] >> 4 & 0x07;
		c->slot[s].successful = raw[12 + 2 * s] >> 7;
	}
	return 0;
}

int bootctrl_write(const struct bootctrl *c, int active)
{
	uint8_t raw[32] = { 0 };

	memcpy(raw, slot_suffix[active], 2);
	put32(raw + 4, BOOTCTRL_MAGIC);
	raw[8] = 1;               /* version */
	raw[9] = SLOT_COUNT | 7 << 3; /* nb_slot, recovery_tries_remaining */
	for (int s = 0; s < SLOT_COUNT; s++)
		raw[12 + 2 * s] = (c->slot[s].priority & 0x0f) | (c->slot[s].tries & 7) << 4 |
				  (c->slot[s].successful ? 0x80 : 0);
	put32(raw + 28, crc32_le(raw, 28));
	return write_at("misc", BOOTCTRL_OFFSET, raw, sizeof(raw));
}

int slot_has_boot(int slot)
{
	char magic[8];
	int fd = open_slot(slot), ok;

	if (fd < 0)
		return 0;
	ok = pread(fd, magic, sizeof(magic), 0) == sizeof(magic) && !memcmp(magic, BOOT_MAGIC, 8);
	close(fd);
	return ok;
}

/*
 * AOSP bootloader rule: the bootable slot (successful or with tries left) with the highest
 * priority; an unconfirmed slot spends one try. Without a valid structure: slot A only.
 * Returns the slot, or -1 when no slot can boot.
 */
int choose_slot(void)
{
	struct bootctrl c;
	int best = -1;

	if (bootctrl_read(&c)) {
		klog("misc: no valid bootloader_control; slot A only\n");
		memset(&c, 0, sizeof(c));
		c.slot[0].priority = 15;
		c.slot[0].successful = 1;
		if (bootctrl_write(&c, 0))
			klog("misc: failed to write bootloader_control\n");
	}
	for (int s = 0; s < SLOT_COUNT; s++) {
		klog("slot %s: priority %d, tries %d, successful %d, boot image %s\n", slot_suffix[s],
		     c.slot[s].priority, c.slot[s].tries, c.slot[s].successful,
		     slot_has_boot(s) ? "present" : "missing");
		if (!c.slot[s].priority || (!c.slot[s].successful && !c.slot[s].tries) || !slot_has_boot(s))
			continue;
		if (best < 0 || c.slot[s].priority > c.slot[best].priority)
			best = s;
	}
	if (best >= 0 && !c.slot[best].successful) {
		c.slot[best].tries--;
		klog("slot %s not confirmed: %d tries left\n", slot_suffix[best], c.slot[best].tries);
		bootctrl_write(&c, best);
	}
	return best;
}

const char *slot_name(int slot) { return slot_suffix[slot]; }

int slot_index(const char *suffix)
{
	for (int s = 0; s < SLOT_COUNT; s++)
		if (!strcmp(suffix, slot_suffix[s]))
			return s;
	return -1;
}

/*
 * Rollback (02/12/2026): marks the slot unbootable the AOSP way (no tries, not successful) and
 * makes the other one active, when the other one can boot (priority, confirmed or with tries,
 * image present). Returns the other slot, or -1 when there is nowhere to roll back to.
 */
int slot_roll_back(int slot)
{
	struct bootctrl c;
	int other = !slot;

	if (bootctrl_read(&c))
		return -1;
	if (c.slot[slot].successful) {
		klog("rollback: slot %s is confirmed; nothing to roll back\n", slot_suffix[slot]);
		return -1;
	}
	if (!c.slot[other].priority || (!c.slot[other].successful && !c.slot[other].tries) ||
	    !slot_has_boot(other)) {
		klog("rollback: slot %s cannot boot either\n", slot_suffix[other]);
		return -1;
	}
	c.slot[slot].tries = 0;
	c.slot[slot].successful = 0;
	if (bootctrl_write(&c, other)) {
		klog("rollback: failed to write bootloader_control\n");
		return -1;
	}
	return other;
}

/*
 * Kernel trial rollback (02/12/2026): writes /hyos990-boot/<name> from prism over the boot
 * partition, then reads the partition back and compares. name is a plain file name. Returns 0
 * when the partition holds the image; on a failed compare the partition may be half written,
 * and the caller must not reboot into it (Recovery can still flash a boot image).
 */
int restore_boot_from_prism(const char *name)
{
	char path[160], node[80];
	static uint8_t a[1 << 20], b[1 << 20];
	struct stat st;
	off_t size, done;
	int src, dst, ok = 0;

	for (const char *p = name; *p; p++)
		if (!isalnum((unsigned char)*p) && !strchr("._-", *p))
			return -EINVAL;
	if (!name[0] || name[0] == '.')
		return -EINVAL;
	mount_prism();
	snprintf(path, sizeof(path), PRISM_MNT "/hyos990-boot/%s", name);
	src = open(path, O_RDONLY | O_CLOEXEC);
	if (src < 0) {
		klog("restore: %s missing (%d)\n", path, errno);
		return -ENOENT;
	}
	if (fstat(src, &st) || st.st_size < (off_t)PAGE || pread(src, a, 8, 0) != 8 ||
	    memcmp(a, BOOT_MAGIC, 8)) {
		klog("restore: %s is not a boot image\n", path);
		close(src);
		return -EINVAL;
	}
	size = st.st_size;
	if (find_partition("boot", node, sizeof(node)) || (dst = open(node, O_RDWR | O_CLOEXEC)) < 0) {
		close(src);
		return -ENOENT;
	}
	if (lseek(dst, 0, SEEK_END) < size) {
		klog("restore: %s is larger than the boot partition\n", path);
		goto out;
	}
	for (done = 0; done < size;) {
		size_t n = size - done > (off_t)sizeof(a) ? sizeof(a) : (size_t)(size - done);

		if (pread(src, a, n, done) != (ssize_t)n || pwrite(dst, a, n, done) != (ssize_t)n) {
			klog("restore: copy failed at %lld (%d)\n", (long long)done, errno);
			goto out;
		}
		done += n;
	}
	if (fsync(dst)) {
		klog("restore: fsync failed (%d)\n", errno);
		goto out;
	}
	/* Read back through a new descriptor and compare every byte. */
	close(dst);
	dst = open(node, O_RDONLY | O_CLOEXEC);
	if (dst < 0)
		goto out;
	for (done = 0; done < size;) {
		size_t n = size - done > (off_t)sizeof(a) ? sizeof(a) : (size_t)(size - done);

		if (pread(src, a, n, done) != (ssize_t)n || pread(dst, b, n, done) != (ssize_t)n ||
		    memcmp(a, b, n)) {
			klog("restore: compare failed at %lld\n", (long long)done);
			goto out;
		}
		done += n;
	}
	ok = 1;
	klog("restore: %s written to boot (%lld bytes) and checked\n", path, (long long)size);
out:
	if (dst >= 0)
		close(dst);
	close(src);
	return ok ? 0 : -EIO;
}

/* --- Files --------------------------------------------------------------------------------- */

static void *read_file(const char *path, size_t *len)
{
	size_t cap = 1 << 20, n = 0;
	char *buf = malloc(cap);
	ssize_t r;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0 || !buf) {
		free(buf);
		if (fd >= 0)
			close(fd);
		return NULL;
	}
	while ((r = read(fd, buf + n, cap - n)) > 0) {
		n += r;
		if (n == cap) {
			char *more = realloc(buf, cap *= 2);

			if (!more) {
				free(buf);
				close(fd);
				return NULL;
			}
			buf = more;
		}
	}
	close(fd);
	*len = n;
	return buf;
}

/* --- Flattened device tree ----------------------------------------------------------------- */

static uint32_t be32(const void *p)
{
	const uint8_t *b = p;

	return (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
}

static void put_be32(uint8_t **o, uint32_t v)
{
	(*o)[0] = v >> 24;
	(*o)[1] = v >> 16;
	(*o)[2] = v >> 8;
	(*o)[3] = v;
	*o += 4;
}

static void put_prop(uint8_t **o, uint32_t nameoff, const void *val, uint32_t len)
{
	put_be32(o, 3);
	put_be32(o, len);
	put_be32(o, nameoff);
	memcpy(*o, val, len);
	memset(*o + len, 0, (4 - len % 4) % 4);
	*o += (len + 3) & ~3u;
}

static void put_u64_prop(uint8_t **o, uint32_t nameoff, uint64_t v)
{
	uint8_t b[8];

	for (int i = 0; i < 8; i++)
		b[i] = v >> (56 - 8 * i);
	put_prop(o, nameoff, b, 8);
}

/*
 * Copies the tree, replacing bootargs, linux,initrd-start and linux,initrd-end of /chosen
 * (created when missing). The new properties go right after the /chosen BEGIN_NODE: in a
 * flattened tree the properties of a node come before its subnodes, and Linux ignores a property
 * after one. The Samsung /chosen has no subnode; a mainline one has (a simple-framebuffer), and
 * written at its end the initrd and command line were lost (HyAndSSM 6.18, 17/12/2026). It
 * also adds [rsv_base, rsv_base + rsv_size) to the memory reservation map (/memreserve/) when
 * rsv_size is not 0. Returns the new blob (malloc) or NULL.
 */
static uint8_t *fdt_with_chosen(const uint8_t *fdt, size_t fdt_len, const char *bootargs,
				uint64_t initrd_start, uint64_t initrd_end, uint64_t rsv_base,
				uint64_t rsv_size, size_t *out_len)
{
	uint32_t off_struct, off_strings, off_rsv, size_strings, size_struct;
	size_t args_len = strlen(bootargs) + 1, cap;
	const char *names = "bootargs\0linux,initrd-start\0linux,initrd-end\0";
	const size_t names_len = 9 + 19 + 17;
	uint8_t *out, *o, *start;
	const uint8_t *p, *end, *r;
	uint32_t n_args, n_start, n_end;
	int depth = 0, in_chosen = 0, chosen_seen = 0;
	int emit_chosen = 0;

	if (fdt_len < 40 || be32(fdt) != 0xd00dfeed || be32(fdt + 4) > fdt_len)
		return NULL;
	off_struct = be32(fdt + 8);
	off_strings = be32(fdt + 12);
	off_rsv = be32(fdt + 16);
	size_strings = be32(fdt + 32);
	size_struct = be32(fdt + 36);
	if (off_rsv < 40 || off_struct < off_rsv || off_struct + size_struct > fdt_len ||
	    off_strings + size_strings > fdt_len)
		return NULL;

	cap = 40 + (off_struct - off_rsv) + 16 + size_struct + 64 + args_len + 64 + size_strings + names_len + 16;
	out = calloc(1, cap);
	if (!out)
		return NULL;
	/* Memory reservation map: the existing entries, the new one, then the (0, 0) terminator. */
	o = out + 40;
	for (r = fdt + off_rsv; r + 16 <= fdt + off_struct; r += 16) {
		if (!be32(r) && !be32(r + 4) && !be32(r + 8) && !be32(r + 12))
			break;
		memcpy(o, r, 16);
		o += 16;
	}
	if (rsv_size) {
		for (int i = 0; i < 8; i++) {
			o[i] = rsv_base >> (56 - 8 * i);
			o[8 + i] = rsv_size >> (56 - 8 * i);
		}
		o += 16;
	}
	memset(o, 0, 16);
	o += 16;
	start = o;
	n_args = size_strings;
	n_start = n_args + 9;
	n_end = n_start + 19;

	p = fdt + off_struct;
	end = p + size_struct;
	while (p + 4 <= end) {
		uint32_t tok = be32(p);
		const uint8_t *next;

		if (tok == 1) { /* BEGIN_NODE */
			const char *name = (const char *)p + 4;
			size_t nl = strnlen(name, end - p - 4) + 1;

			next = p + 4 + ((nl + 3) & ~3u);
			depth++;
			if (depth == 2 && (!strcmp(name, "chosen") || !strncmp(name, "chosen@", 7))) {
				in_chosen = 1;
				chosen_seen = 1;
				emit_chosen = 1;
			}
		} else if (tok == 2) { /* END_NODE */
			next = p + 4;
			if (in_chosen && depth == 2)
				in_chosen = 0;
			if (depth == 1 && !chosen_seen) {
				put_be32(&o, 1);
				memcpy(o, "chosen\0\0", 8);
				o += 8;
				put_prop(&o, n_args, bootargs, args_len);
				put_u64_prop(&o, n_start, initrd_start);
				put_u64_prop(&o, n_end, initrd_end);
				put_be32(&o, 2);
				chosen_seen = 1;
			}
			depth--;
		} else if (tok == 3) { /* PROP */
			uint32_t len = be32(p + 4), nameoff = be32(p + 8);
			const char *pname = nameoff < size_strings ? (const char *)fdt + off_strings + nameoff : "";

			next = p + 12 + ((len + 3) & ~3u);
			if (in_chosen && depth == 2 &&
			    (!strcmp(pname, "bootargs") || !strcmp(pname, "linux,initrd-start") ||
			     !strcmp(pname, "linux,initrd-end"))) {
				p = next;
				continue;
			}
		} else if (tok == 4) { /* NOP */
			next = p + 4;
		} else if (tok == 9) { /* END */
			put_be32(&o, 9);
			break;
		} else {
			free(out);
			return NULL;
		}
		if (next > end) {
			free(out);
			return NULL;
		}
		memcpy(o, p, next - p);
		o += next - p;
		p = next;
		if (emit_chosen) {
			put_prop(&o, n_args, bootargs, args_len);
			put_u64_prop(&o, n_start, initrd_start);
			put_u64_prop(&o, n_end, initrd_end);
			emit_chosen = 0;
		}
	}

	{
		uint32_t new_struct = o - start, new_strings = size_strings + names_len;
		uint32_t total;

		memcpy(o, fdt + off_strings, size_strings);
		memcpy(o + size_strings, names, names_len);
		o += new_strings;
		total = o - out;
		o = out;
		put_be32(&o, 0xd00dfeed);
		put_be32(&o, total);
		put_be32(&o, start - out);                 /* off_dt_struct */
		put_be32(&o, start - out + new_struct);    /* off_dt_strings */
		put_be32(&o, 40);                          /* off_mem_rsvmap */
		put_be32(&o, 17);                          /* version */
		put_be32(&o, 16);                          /* last_comp_version */
		put_be32(&o, be32(fdt + 28));              /* boot_cpuid_phys */
		put_be32(&o, new_strings);
		put_be32(&o, new_struct);
		*out_len = total;
	}
	return out;
}

/* --- Command line -------------------------------------------------------------------------- */

static void build_cmdline(char *out, size_t size, int slot)
{
	char cur[4096] = "", word[512];
	const char *p;
	size_t n = 0;
	int fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);

	if (fd >= 0) {
		ssize_t r = read(fd, cur, sizeof(cur) - 1);

		cur[r > 0 ? r : 0] = 0;
		close(fd);
	}
	out[0] = 0;
	for (p = cur; *p;) {
		size_t len;

		while (isspace((unsigned char)*p))
			p++;
		len = strcspn(p, " \t\n");
		if (!len)
			break;
		snprintf(word, sizeof(word), "%.*s", (int)(len < sizeof(word) ? len : sizeof(word) - 1), p);
		p += len;
		if (!strncmp(word, "sbl.", 4) || !strncmp(word, "androidboot.sbl.", 16) ||
		    !strncmp(word, "androidboot.slot_suffix=", 24))
			continue;
		n += snprintf(out + n, size > n ? size - n : 0, "%s%s", n ? " " : "", word);
	}
	snprintf(out + n, size > n ? size - n : 0, " sbl.kexec=1 androidboot.sbl.slot=%s%s%s", slot_suffix[slot],
		 sbl_loader() ? " androidboot.slot_suffix=" : "", sbl_loader() ? slot_suffix[slot] : "");
}

/* --- kexec --------------------------------------------------------------------------------- */

/* Diagnostic stage requested in /cache/shitbootloader/kexec_diag (0 when missing). */
int kexec_diag_value(void)
{
	char text[8] = "";
	int fd = open(KEXEC_DIAG, O_RDONLY | O_CLOEXEC), stage;

	if (fd < 0)
		return 0;
	if (read(fd, text, sizeof(text) - 1) < 0)
		text[0] = 0;
	close(fd);
	stage = atoi(text);
	return stage >= 1 && stage <= 255 ? stage : 0;
}

/* Diagnostic stage for the HyOS990 kernel checkpoints (0 when the file is missing). */
static uint64_t kexec_diag_stage(void)
{
	int stage = kexec_diag_value();

	return stage ? 0x48594f5300000000ULL | (unsigned)stage : 0;
}

/* Physical range [start, end] of a running-kernel resource ("Kernel code", "Kernel data") in /proc/iomem. */
static int running_kernel_range(const char *name, uint64_t *start, uint64_t *end)
{
	char line[160], tag[48];
	unsigned long long s, e;
	int found = 0;
	FILE *f = fopen("/proc/iomem", "re");

	if (!f)
		return 0;
	snprintf(tag, sizeof(tag), ": %s", name);
	while (!found && fgets(line, sizeof(line), f))
		if (strstr(line, tag) && sscanf(line, " %llx-%llx", &s, &e) == 2 && e > s) {
			*start = s;
			*end = e;
			found = 1;
		}
	fclose(f);
	return found;
}

/* Physical end of the running kernel ("Kernel data" in /proc/iomem). */
static uint64_t running_kernel_end(void)
{
	uint64_t start, end;

	return running_kernel_range("Kernel data", &start, &end) ? end : 0;
}

struct kexec_segment_raw {
	const void *buf;
	size_t bufsz;
	const void *mem;
	size_t memsz;
};

static size_t page_up(size_t v) { return (v + PAGE - 1) & ~(PAGE - 1); }

/*
 * The device tree of a boot.img header v2 (dtb section), for kernels that do not run on the
 * Samsung tree (the HyAndSSM 6.18 test kernel). The sections follow the header, each one rounded
 * up to the page size: kernel, ramdisk, second, recovery_dtbo, dtb. NULL when there is none.
 */
static uint8_t *image_dtb(int fd, const uint8_t *hdr, uint32_t page, size_t *len)
{
	uint32_t version = get32(hdr + 40), dtb_size;
	uint64_t off = page;
	uint8_t *dtb;

	if (version < 2)
		return NULL;
	dtb_size = get32(hdr + 1648);
	if (dtb_size < 40 || dtb_size > MB2)
		return NULL;
	off += (uint64_t)(get32(hdr + 8) + page - 1) / page * page;    /* kernel */
	off += (uint64_t)(get32(hdr + 16) + page - 1) / page * page;   /* ramdisk */
	off += (uint64_t)(get32(hdr + 24) + page - 1) / page * page;   /* second */
	off += (uint64_t)(get32(hdr + 1632) + page - 1) / page * page; /* recovery_dtbo */
	dtb = malloc(dtb_size);
	if (!dtb || pread(fd, dtb, dtb_size, off) != (ssize_t)dtb_size || be32(dtb) != 0xd00dfeed) {
		free(dtb);
		return NULL;
	}
	*len = dtb_size;
	return dtb;
}

/*
 * Loads the boot.img open on fd for kexec. label names it in the log; slot goes into the command
 * line (androidboot.sbl.slot). With test set, the image is the one-shot test kernel: its own
 * device tree (required) replaces the Samsung one, and the command line gets sbl.test=1.
 * Closes fd.
 */
static int kexec_fd(int fd, int slot, const char *label, int test)
{
	uint8_t hdr[2048], *img = NULL, *ramdisk = NULL, *fdt = NULL, *newfdt = NULL;
	uint32_t kernel_size, ramdisk_size, page, purgatory[14];
	uint64_t diag;
	uint64_t text_offset, image_size, kernel_addr, dtb_addr, purgatory_addr, initrd_addr;
	uint64_t text_start, text_end;
	size_t fdt_len = 0, newfdt_len = 0;
	char cmdline[4096];
	struct kexec_segment_raw seg[4];
	int ret = -EINVAL;

	if (pread(fd, hdr, sizeof(hdr), 0) != sizeof(hdr) || memcmp(hdr, BOOT_MAGIC, 8))
		goto out;
	kernel_size = get32(hdr + 8);
	ramdisk_size = get32(hdr + 16);
	page = get32(hdr + 36);
	if (page < 2048 || page > 16384 || !kernel_size || kernel_size > 96 << 20 || ramdisk_size > 64 << 20)
		goto out;
	img = malloc(kernel_size);
	ramdisk = malloc(ramdisk_size ? ramdisk_size : 1);
	if (!img || !ramdisk || pread(fd, img, kernel_size, page) != (ssize_t)kernel_size ||
	    pread(fd, ramdisk, ramdisk_size, page + (off_t)(kernel_size + page - 1) / page * page) !=
		    (ssize_t)ramdisk_size)
		goto out;
	/* arm64 Image header: text_offset at 8, image_size at 16, magic "ARMd" at 56. */
	if (kernel_size < 64 || memcmp(img + 56, "ARM\x64", 4)) {
		klog("kexec: %s kernel is not a raw arm64 Image\n", label);
		goto out;
	}
	text_offset = get32(img + 8) | (uint64_t)get32(img + 12) << 32;
	image_size = get32(img + 16) | (uint64_t)get32(img + 20) << 32;
	if (!image_size)
		image_size = kernel_size;
	kernel_addr = running_kernel_end();
	if (!kernel_addr) {
		klog("kexec: running kernel not found in /proc/iomem\n");
		goto out;
	}
	kernel_addr = ((kernel_addr + MB2) & ~(MB2 - 1)) + text_offset;
	dtb_addr = AUX_BASE;
	purgatory_addr = dtb_addr + MB2;
	initrd_addr = purgatory_addr + MB2;
	if (kernel_addr + image_size > KERNEL_LIMIT || initrd_addr + page_up(ramdisk_size) > AUX_LIMIT) {
		klog("kexec: layout does not fit (kernel 0x%lx + 0x%lx)\n", (unsigned long)kernel_addr,
		     (unsigned long)image_size);
		goto out;
	}

	/*
	 * The running kernel asked the EL3 monitor (exynos_protect_kernel_text,
	 * CONFIG_EXYNOS_KERNEL_PROTECTION) to make its text [_text, _etext] read-only. That protection
	 * survives the kexec, and the monitor refuses a second request ("Already initialized"). The new
	 * kernel saw that range as free RAM: the first write to it was a synchronous external abort
	 * (ESR 0x96000010) and die() then spun on die_lock until the watchdog (27/11/2026, LineageOS
	 * kernel: CPU0 in queued_spin_lock_slowpath with x0 = die_lock, current = init_task). The old
	 * "Kernel code" range (it contains [_text, _etext]) goes to /memreserve/, so the new kernel
	 * never allocates it.
	 */
	if (!running_kernel_range("Kernel code", &text_start, &text_end)) {
		klog("kexec: running kernel code not found in /proc/iomem\n");
		goto out;
	}
	text_start &= ~(PAGE - 1);
	text_end = page_up(text_end + 1);
	klog("kexec: reserving the old kernel text 0x%lx-0x%lx (EL3 read-only)\n", (unsigned long)text_start,
	     (unsigned long)text_end);
	if (test) {
		fdt = image_dtb(fd, hdr, page, &fdt_len);
		if (!fdt) {
			klog("kexec: %s image has no device tree (boot.img v2 dtb section)\n", label);
			goto out;
		}
		klog("kexec: %s image device tree, %zu bytes\n", label, fdt_len);
	} else {
		fdt = read_file("/sys/firmware/fdt", &fdt_len);
	}
	build_cmdline(cmdline, sizeof(cmdline), slot);
	if (test)
		snprintf(cmdline + strlen(cmdline), sizeof(cmdline) - strlen(cmdline), " sbl.test=1");
	newfdt = fdt ? fdt_with_chosen(fdt, fdt_len, cmdline, initrd_addr, initrd_addr + ramdisk_size,
				       text_start, text_end - text_start, &newfdt_len) : NULL;
	if (!newfdt || newfdt_len > MB2) {
		klog("kexec: device tree could not be prepared\n");
		goto out;
	}

	/*
	 * Purgatory: ldr x0, dtb; ldr x1, diag; ldr x4, kernel; x2-x3 = 0; br x4. x1 is 0 unless
	 * /cache/shitbootloader/kexec_diag holds a stage (1..6): then x1 = 0x48594f53000000NN and the
	 * HyOS990 kernel (patch 0016) asks for a software reset at that stage.
	 */
	purgatory[0] = 0x58000100; /* ldr x0, [pc, #32] */
	purgatory[1] = 0x58000121; /* ldr x1, [pc, #36] */
	purgatory[2] = 0x58000144; /* ldr x4, [pc, #40] */
	purgatory[3] = 0xaa1f03e2; /* mov x2, xzr */
	purgatory[4] = 0xaa1f03e3; /* mov x3, xzr */
	purgatory[5] = 0xd61f0080; /* br x4 */
	purgatory[6] = 0xd503201f; /* nop */
	purgatory[7] = 0xd503201f; /* nop */
	diag = kexec_diag_stage();
	if (diag)
		klog("kexec: diagnostic stage %u requested (x1 = 0x%llx)\n", (unsigned)(diag & 0xff),
		     (unsigned long long)diag);
	if (!access(PURGATORY_HANG, F_OK)) {
		/* Diagnosis: "b ." instead of the first instruction; the watchdog resets in ~30 s. */
		purgatory[0] = 0x14000000;
		klog("kexec: diagnostic purgatory (endless loop, no jump)\n");
	} else if (!access(PURGATORY_RESET, F_OK)) {
		/* Diagnosis: PSCI SYSTEM_RESET (0x84000009) through hvc, the PSCI method of this device. */
		purgatory[0] = 0x52800120; /* movz w0, #0x9 */
		purgatory[1] = 0x72b08000; /* movk w0, #0x8400, lsl #16 */
		purgatory[2] = 0xd4000002; /* hvc #0 */
		purgatory[3] = 0x14000000; /* b . */
		klog("kexec: diagnostic purgatory (PSCI SYSTEM_RESET, no jump)\n");
	}
	memcpy(&purgatory[8], &dtb_addr, 8);
	memcpy(&purgatory[10], &diag, 8);
	memcpy(&purgatory[12], &kernel_addr, 8);

	seg[0] = (struct kexec_segment_raw){ img, kernel_size, (void *)kernel_addr, page_up(image_size) };
	seg[1] = (struct kexec_segment_raw){ newfdt, newfdt_len, (void *)dtb_addr, page_up(newfdt_len) };
	seg[2] = (struct kexec_segment_raw){ purgatory, sizeof(purgatory), (void *)purgatory_addr, PAGE };
	seg[3] = (struct kexec_segment_raw){ ramdisk, ramdisk_size, (void *)initrd_addr, page_up(ramdisk_size) };
	klog("kexec: dtb at 0x%lx, purgatory at 0x%lx, ramdisk at 0x%lx\n", (unsigned long)dtb_addr,
	     (unsigned long)purgatory_addr, (unsigned long)initrd_addr);
	klog("kexec: %s, Image %u bytes at 0x%lx, ramdisk %u bytes, dtb %zu bytes, cmdline %zu bytes\n",
	     label, kernel_size, (unsigned long)kernel_addr, ramdisk_size, newfdt_len,
	     strlen(cmdline));
	if (syscall(__NR_kexec_load, purgatory_addr, ramdisk_size ? 4 : 3, seg, 0)) {
		ret = -errno;
		klog("kexec_load failed: %d\n", errno);
		goto out;
	}
	ret = 0;
out:
	if (ret == -EINVAL)
		klog("kexec: invalid boot image (%s)\n", label);
	if (fd >= 0)
		close(fd);
	free(img);
	free(ramdisk);
	free(fdt);
	free(newfdt);
	return ret;
}

int kexec_slot(int slot)
{
	int fd = open_slot(slot);

	if (fd < 0) {
		klog("kexec: slot %s image not found (%s)\n", slot_suffix[slot],
		     sbl_loader() ? slot_file[slot][0] : slot_part[slot]);
		return -ENOENT;
	}
	return kexec_fd(fd, slot, slot_suffix[slot], 0);
}

/*
 * Before a test kernel the loader kernel (HyOS990 lineage patch 0029) stops the DECON without its
 * software reset when decon.kexec_keep_config is set, so a kernel that only restarts the scan-out
 * finds the display output, the DSIM interface and DSC set up (HyAndSSM 6.18, 17/12/2026).
 */
#define DECON_KEEP_CONFIG "/sys/module/decon/parameters/kexec_keep_config"

int kexec_test_image(const char *path, int slot)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC), ret;

	if (fd < 0) {
		klog("kexec: test image %s not readable: %d\n", path, errno);
		return -ENOENT;
	}
	ret = kexec_fd(fd, slot, "test", 1);
	if (!ret) {
		fd = open(DECON_KEEP_CONFIG, O_WRONLY | O_CLOEXEC);
		if (fd < 0 || write(fd, "Y", 1) != 1)
			klog("kexec: %s not set: %d\n", DECON_KEEP_CONFIG, errno);
		else
			klog("kexec: DECON configuration kept for the test kernel\n");
		if (fd >= 0)
			close(fd);
	}
	return ret;
}

void kexec_now(void)
{
	int fd;

	sync();
	/*
	 * Console log level 1 (KERN_EMERG only) for the rest of this kernel. On the LineageOS kernel
	 * (27/11/2026) the old kernel spun in queued_spin_lock_slowpath right after printing "Bye!"
	 * in machine_kexec, before the purgatory (its PSCI-reset diagnosis never ran): the suspect is
	 * a console driver taking a lock while the secondary CPUs are already off. With level 1,
	 * "Bye!" (KERN_INFO) is still stored in the log buffer but not handed to the consoles.
	 */
	fd = open("/proc/sys/kernel/printk", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (write(fd, "1", 1) != 1)
			klog("kexec: console log level not lowered: %d\n", errno);
		close(fd);
	}
	syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_KEXEC, NULL);
	klog("kexec reboot failed: %d\n", errno);
}

int in_kexec_kernel(void)
{
	char buf[4096];
	ssize_t r;
	int fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return 0;
	r = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	buf[r > 0 ? r : 0] = 0;
	return strstr(buf, "sbl.kexec=1") != NULL;
}
