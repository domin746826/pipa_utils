#pragma once
#include "boot_cfg.h"

/*
 * Boot mainline from paths in `entry`. Each file may name its volume
 * with LABEL= or PARTLABEL=. Does not return on success.
 */
int linux_boot_entry(const struct boot_entry *entry, int fb_orient,
		     int pass_fbcon_rotate);
