#pragma once
#include <stdint.h>
#include "gpt.h"

struct android_boot_parts {
	char active_slot;      /* 'a' or 'b' */
	char bcb_command[32];  /* e.g. "boot-recovery" or "" */

	/* LUN 0: boot control (BCB) */
	struct gpt_part misc;

	/* LUN 4: images the bootloader loads into RAM */
	struct gpt_part boot;         /* required: kernel Image (+ generic ramdisk) */
	struct gpt_part vendor_boot;  /* required: vendor ramdisk + bootconfig */
	struct gpt_part dtbo;         /* overlay; index from androidboot.dtbo_idx */
	struct gpt_part vbmeta;       /* informational: AVB is skipped for now */
	struct gpt_part init_boot;    /* optional: GKI generic ramdisk (Android 13+) */

	unsigned missing_required;    /* how many of boot, vendor_boot are missing */
};

int android_boot_probe(struct android_boot_parts *out);

/* Read os_version / os_patch_level from boot_a and boot_b and print them. */
void android_print_slot_os_versions(void);

/*
 * If boot_b's os_version differs from boot_a, RMW the first page of boot_b.
 * 0  = already matching, or boot_a is missing (nothing written)
 * 1  = written and verified; the caller should reset the tablet
 * <0 = error; boot_b was left untouched or restored
 */
int android_sync_boot_os_from_slot_a(void);

/*
 * Boot Android from a slot ('a'/'b'), without a live DTB dump:
 *   DTB     = vendor_boot + dtbo[pipa] (chosen by model/board-id),
 *   /memory + ddr + fstab + cmdline composed here.
 * Does not return on success. AVB is skipped.
 */
int android_boot_go(char slot);

/*
 * Boot Android recovery from slot A. Loads the vendor_boot recovery
 * ramdisk and leaves out the normal generic ramdisk.
 * Does not return on success.
 */
int android_recovery_go(void);
