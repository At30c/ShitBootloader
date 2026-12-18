// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef SBL_SLOTS_H
#define SBL_SLOTS_H

#include <stddef.h>

#define SLOT_COUNT 2

struct bootctrl {
	struct {
		int priority, tries, successful;
	} slot[SLOT_COUNT];
};

int find_partition(const char *name, char *node, size_t size);
int bootctrl_read(struct bootctrl *c);
int bootctrl_write(const struct bootctrl *c, int active);
int slot_has_boot(int slot);
int choose_slot(void);
const char *slot_name(int slot);
int slot_index(const char *suffix);
int slot_roll_back(int slot);
int restore_boot_from_prism(const char *name);
int kexec_slot(int slot);
int kexec_test_image(const char *path, int slot);
void kexec_now(void);
int in_kexec_kernel(void);
int sbl_loader(void);
void umount_prism(void);
int kexec_diag_value(void);

#endif
