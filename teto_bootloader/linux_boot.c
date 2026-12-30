/*
 * Mainline Linux boot from files on LABEL=/PARTLABEL= volumes.
 *
 * Memory map (usable Bank 0: 0x80000000..0xbbb00000):
 *   selector a0080000..a02b0000 (untouched)
 *   Image    a4000000 + text_offset (2MB aligned, in-place — no memcpy)
 *   tramp    a7f00000 + mmu_table copy a7f01000
 *   DTB      a8000000 (2 MB)
 *   ramoops  b0000000..b0400000 (untouched)
 *   initrd   b0800000..bbb00000 (179 MB)
 */
#include "linux_boot.h"
#include "boot_cfg.h"
#include "boot_state.h"
#include "font_ter232n.h"
#include "fs.h"
#include "libfdt.h"
#include "minilibc.h"
#include "usb_cdc.h"
#include "vol.h"

#define LOAD_KERNEL_BASE   0xa4000000ULL
#define TRAMPOLINE_ADDR    0xa7f00000ULL
#define TRAMP_MMU_ADDR     0xa7f01000ULL
#define LOAD_DTB_ADDR      0xa8000000ULL
#define LOAD_RAMDISK_ADDR  0xb0800000ULL
#define LOAD_END_LIMIT     0xbbb00000ULL
#define KERNEL_MAX_SIZE    (TRAMPOLINE_ADDR - LOAD_KERNEL_BASE)
#define DTB_CAP            (2u * 1024u * 1024u)
#define CMDLINE_MAX        2048u
#define ARM64_IMAGE_MAGIC  0x644d5241u


extern void trampoline_code_start(void);
extern void trampoline_code_end(void);
extern uint8_t mmu_table[4096];
extern void mmu_switch_table(uint64_t new_pa);

static uint32_t rd32_le(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64_le(const uint8_t *p)
{
	return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32);
}

static void cmdline_sanitize(char *cmd, unsigned cap, const uint8_t *src,
			     uint32_t n)
{
	unsigned o = 0, i;

	for (i = 0; i < n && o + 1 < cap; i++) {
		unsigned char c = src[i];

		if (c == '\0')
			break;
		if (c == '\r')
			continue;
		if (c == '\n' || c == '\t')
			c = ' ';
		if (c < 32 || c >= 127)
			continue;
		if (c == ' ' && (o == 0 || cmd[o - 1] == ' '))
			continue;
		cmd[o++] = (char)c;
	}
	while (o && cmd[o - 1] == ' ')
		o--;
	cmd[o] = 0;
}

static void cmdline_append(char *cmd, unsigned cap, const char *add);

/* Replace `fbcon=rotate:N` or append it. */
static void cmdline_set_fbcon_rotate(char *cmd, unsigned cap, int orient)
{
	char add[16];
	char *p = cmd;
	const char *key = "fbcon=rotate:";
	unsigned klen = 13;

	if (orient < 0 || orient > 9)
		return;
	add[0] = 'f';
	add[1] = 'b';
	add[2] = 'c';
	add[3] = 'o';
	add[4] = 'n';
	add[5] = '=';
	add[6] = 'r';
	add[7] = 'o';
	add[8] = 't';
	add[9] = 'a';
	add[10] = 't';
	add[11] = 'e';
	add[12] = ':';
	add[13] = (char)('0' + orient);
	add[14] = 0;

	while (*p) {
		if ((p == cmd || p[-1] == ' ') && !strncmp(p, key, klen)) {
			char *d = p + klen;

			if (*d >= '0' && *d <= '9')
				*d = (char)('0' + orient);
			return;
		}
		p++;
	}
	cmdline_append(cmd, cap, add);
}

static void cmdline_append(char *cmd, unsigned cap, const char *add)
{
	unsigned n, a;

	if (!add || !add[0])
		return;
	n = (unsigned)strlen(cmd);
	a = (unsigned)strlen(add);
	if (!n) {
		if (a + 1 > cap)
			return;
		memcpy(cmd, add, a + 1);
		return;
	}
	if (n + 1 + a + 1 > cap)
		return;
	cmd[n++] = ' ';
	memcpy(cmd + n, add, a + 1);
}

static struct vol boot_vol;

static int load_spec(const char *spec, void *dst,
		     uint32_t cap, uint32_t *sz, const char *tag)
{
	char part[BOOT_PART_MAX];
	char path[BOOT_PATH_MAX];
	int rc;

	if (boot_split_spec(spec, part, sizeof(part), path, sizeof(path))) {
		fb_printf("load %s FAIL need LABEL= or PARTLABEL= (%s)\n",
			  tag, spec ? spec : "");
		return -1;
	}
	fb_printf("load %-7s %s:%s ", tag, part, path);
	rc = vol_mount(&boot_vol, part);
	if (rc) {
		fb_printf("\nload %s FAIL mount %s rc=%d\n", tag, part, rc);
		return rc;
	}
	fb_printf("[%s] ", fs_kind_name(boot_vol.fs.kind));
	rc = vol_read_file(&boot_vol, path, dst, cap, sz);
	if (rc) {
		fb_printf("\nload %s FAIL rc=%d (%s)\n", tag, rc, path);
		return rc;
	}
	fb_printf("%u B ok\n", *sz);
	return 0;
}

/*
 * Mainline sm8250-xiaomi-pipa.dtb has memory@80000000 reg = <0 0x80000000 0 0>
 * (0 bytes!) — ABL normally fills it before jumping to the kernel.
 * Copy /memory reg from ABL's FDT (g_boot_state.x0_dtb), fallback to pipa 8 GiB.
 */
static int find_memory_node(const void *fdt)
{
	int m = fdt_node_offset_by_prop_value(fdt, -1, "device_type",
					      "memory", 7);
	if (m < 0)
		m = fdt_path_offset(fdt, "/memory@80000000");
	if (m < 0)
		m = fdt_path_offset(fdt, "/memory");
	return m;
}

static int mem_reg_has_nonzero_size(const uint8_t *reg, int len)
{
	int off;

	if (!reg || len < 16 || (len & 15))
		return 0;
	for (off = 0; off < len; off += 16) {
		int i;
		for (i = 8; i < 16; i++) {
			if (reg[off + i] != 0)
				return 1;
		}
	}
	return 0;
}

static void snapshot_abl_memory(uint8_t *out, unsigned cap, int *out_len)
{
	const void *abl = (const void *)(uintptr_t)g_boot_state.x0_dtb;
	int src_m, len = 0;
	const uint8_t *reg;

	*out_len = 0;
	if (!abl || fdt_check_header(abl) != 0)
		return;
	src_m = find_memory_node(abl);
	if (src_m < 0)
		return;
	reg = fdt_getprop(abl, src_m, "reg", &len);
	if (!mem_reg_has_nonzero_size(reg, len) || (unsigned)len > cap)
		return;
	memcpy(out, reg, (unsigned)len);
	*out_len = len;
}

static void patch_memory_mainline(void *dtb, const uint8_t *abl_reg, int abl_len)
{
	int dst_m = find_memory_node(dtb);
	int rc;

	if (dst_m < 0) {
		fb_printf("WARN: no memory node in mainline dtb\n");
		return;
	}

	if (abl_reg && abl_len >= 16) {
		rc = fdt_setprop(dtb, dst_m, "reg", abl_reg, abl_len);
		fb_printf("memory: %d B from ABL FDT rc=%d\n", abl_len, rc);
		return;
	}

	/* Fallback: pipa 8 GiB (Bank 0: 0x80000000+0x3bb00000, Bank 1: 0xc0000000+7G) */
	{
		uint32_t reg[8];

		reg[0] = cpu_to_fdt32(0);
		reg[1] = cpu_to_fdt32(0x80000000u);
		reg[2] = cpu_to_fdt32(0);
		reg[3] = cpu_to_fdt32(0x3bb00000u);
		reg[4] = cpu_to_fdt32(0);
		reg[5] = cpu_to_fdt32(0xc0000000u);
		reg[6] = cpu_to_fdt32(1);
		reg[7] = cpu_to_fdt32(0xc0000000u);
		rc = fdt_setprop(dtb, dst_m, "reg", reg, sizeof(reg));
		fb_printf("memory: fallback pipa 8G rc=%d\n", rc);
	}
}

int linux_boot_entry(const struct boot_entry *entry, int fb_orient,
		     int pass_fbcon_rotate)
{
	static uint8_t cmdbuf[CMDLINE_MAX] __attribute__((aligned(4096)));
	static char cmdline[CMDLINE_MAX];
	uint8_t abl_mem_reg[64];
	int abl_mem_len = 0;
	uint8_t *kbuf = (uint8_t *)(uintptr_t)LOAD_KERNEL_BASE;
	void *dtb = (void *)(uintptr_t)LOAD_DTB_ADDR;
	uint32_t kern_sz = 0, rd_sz = 0, dtb_sz = 0, cmd_sz = 0;
	uint64_t text_off, image_size, kernel_addr;
	const uint8_t *khdr;
	int chosen, rc;
	uintptr_t tsz;

	fb_print_set_color(FB_COLOR_CYAN, FB_COLOR_BLACK);
	fb_printf("\n>>> BOOT LINUX (%s)\n", entry && entry->id[0] ? entry->id : "?");
	fb_print_set_color(FB_COLOR_WHITE, FB_COLOR_BLACK);

	if (!entry) {
		fb_printf("no linux entry\n");
		return -1;
	}

	/* Snapshot ABL /memory before LOAD_DTB_ADDR overwrites g_boot_state.x0_dtb */
	snapshot_abl_memory(abl_mem_reg, sizeof(abl_mem_reg), &abl_mem_len);

	if (!strncmp(entry->cmdline, "LABEL=", 6) ||
	    !strncmp(entry->cmdline, "PARTLABEL=", 10)) {
		if (load_spec(entry->cmdline, cmdbuf, sizeof(cmdbuf) - 1,
			      &cmd_sz, "cmdline"))
			return -2;
		cmdline_sanitize(cmdline, sizeof(cmdline), cmdbuf, cmd_sz);
	} else {
		cmdline_sanitize(cmdline, sizeof(cmdline),
				 (const uint8_t *)entry->cmdline,
				 (uint32_t)strlen(entry->cmdline));
	}
	if (!cmdline[0]) {
		fb_printf("empty cmdline\n");
		return -3;
	}
	cmdline_append(cmdline, sizeof(cmdline), "bootloader=teto");
	if (pass_fbcon_rotate && fb_orient >= 0) {
		/*
		 * Logo edge 0/1/2/3 is 180 degrees from fbcon rotate, so the
		 * console would otherwise come up upside down in every hold.
		 */
		cmdline_set_fbcon_rotate(cmdline, sizeof(cmdline),
					 (fb_orient + 2) & 3);
	}
	fb_printf("cmdline: %s\n", cmdline);

	if (load_spec(entry->dtb, (void *)(uintptr_t)(LOAD_DTB_ADDR + DTB_CAP),
		      DTB_CAP, &dtb_sz, "dtb"))
		return -4;
	rc = fdt_open_into((void *)(uintptr_t)(LOAD_DTB_ADDR + DTB_CAP), dtb,
			   (int)DTB_CAP);
	if (rc) {
		fb_printf("fdt_open_into %d (%s)\n", rc, fdt_strerror(rc));
		return -5;
	}

	if (LOAD_RAMDISK_ADDR >= LOAD_END_LIMIT) {
		fb_printf("bad ramdisk addr\n");
		return -6;
	}
	{
		uint32_t rd_cap = (uint32_t)(LOAD_END_LIMIT - LOAD_RAMDISK_ADDR);

		if (load_spec(entry->initrd,
			      (void *)(uintptr_t)LOAD_RAMDISK_ADDR, rd_cap,
			      &rd_sz, "initrd"))
			return -7;
	}

	if (load_spec(entry->kernel, kbuf, (uint32_t)KERNEL_MAX_SIZE,
		      &kern_sz, "Image")) {
		char part[BOOT_PART_MAX];
		char path[BOOT_PATH_MAX];
		char dir[BOOT_PATH_MAX];
		unsigned i, last = 0;

		boot_split_spec(entry->kernel, part, sizeof(part),
				path, sizeof(path));
		for (i = 0; path[i]; i++) {
			if (path[i] == '/')
				last = i;
		}
		if (last == 0) {
			dir[0] = '/';
			dir[1] = 0;
		} else {
			for (i = 0; i < last && i + 1 < sizeof(dir); i++)
				dir[i] = path[i];
			dir[i] = 0;
		}
		if (vol_mount(&boot_vol, part) == 0)
			fs_ls(&boot_vol.fs, dir);
		return -8;
	}
	khdr = kbuf;
	if (kern_sz < 64 || rd32_le(khdr + 56) != ARM64_IMAGE_MAGIC) {
		fb_printf("not arm64 Image magic=%x\n",
			  kern_sz >= 64 ? rd32_le(khdr + 56) : 0u);
		return -9;
	}
	text_off = rd64_le(khdr + 8);
	if (text_off >= 0x200000ULL)
		text_off = 0;
	kernel_addr = LOAD_KERNEL_BASE + text_off;
	image_size = rd64_le(khdr + 16);
	if (!image_size || image_size < kern_sz)
		image_size = kern_sz;
	if (kernel_addr + image_size > TRAMPOLINE_ADDR) {
		fb_printf("Image overlaps tramp (%lx+%lu > %lx)\n",
			  (unsigned long)kernel_addr,
			  (unsigned long)image_size,
			  (unsigned long)TRAMPOLINE_ADDR);
		return -10;
	}
	if (text_off != 0)
		memmove((void *)(uintptr_t)kernel_addr, kbuf, kern_sz);

	patch_memory_mainline(dtb, abl_mem_reg, abl_mem_len);

	chosen = fdt_path_offset(dtb, "/chosen");
	if (chosen < 0) {
		rc = fdt_add_subnode(dtb, 0, "chosen");
		if (rc < 0) {
			fb_printf("no /chosen (%d)\n", rc);
			return -11;
		}
		chosen = rc;
	}
	rc = fdt_setprop_string(dtb, chosen, "bootargs", cmdline);
	if (rc) {
		fb_printf("bootargs %d\n", rc);
		return -12;
	}
	rc = fdt_setprop_u64(dtb, chosen, "linux,initrd-start", LOAD_RAMDISK_ADDR);
	if (!rc)
		rc = fdt_setprop_u64(dtb, chosen, "linux,initrd-end",
				     LOAD_RAMDISK_ADDR + rd_sz);
	if (rc) {
		fb_printf("initrd props %d\n", rc);
		return -13;
	}
	rc = fdt_pack(dtb);
	if (rc)
		fb_printf("fdt_pack %d (cont)\n", rc);
	dtb_sz = (uint32_t)fdt_totalsize(dtb);

	tsz = (uintptr_t)trampoline_code_end - (uintptr_t)trampoline_code_start;
	if (tsz == 0 || tsz > 4096u) {
		fb_printf("bad trampoline\n");
		return -14;
	}
	memcpy((void *)(uintptr_t)TRAMPOLINE_ADDR,
	       (const void *)trampoline_code_start, tsz);
	memcpy((void *)(uintptr_t)TRAMP_MMU_ADDR, mmu_table, 4096u);
	mmu_switch_table(TRAMP_MMU_ADDR);
	asm volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");

	fb_printf("jump EL%u Image %lx (%lu KB) dtb %u KB initrd %lx-%lx\n",
		  g_boot_state.el, (unsigned long)kernel_addr,
		  (unsigned long)(image_size / 1024u), dtb_sz / 1024u,
		  (unsigned long)LOAD_RAMDISK_ADDR,
		  (unsigned long)(LOAD_RAMDISK_ADDR + rd_sz));
	usb_cdc_drain(250);


	{
		typedef void (*tramp_fn)(uint64_t dtb_a, uint64_t entry,
					 uint64_t src, uint64_t dst,
					 uint64_t ksize, uint64_t dtb_bytes,
					 uint64_t rd, uint64_t rd_bytes);
		tramp_fn tramp = (tramp_fn)(uintptr_t)TRAMPOLINE_ADDR;

		/* src == dst: skips memcpy, civac cleans full image_size (.bss too) */
		tramp(LOAD_DTB_ADDR, kernel_addr, kernel_addr, kernel_addr,
		      image_size, dtb_sz, LOAD_RAMDISK_ADDR, rd_sz);
	}

	fb_printf("trampoline returned?!\n");
	return -99;
}
