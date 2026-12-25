#include "android_boot.h"
#include "blk.h"
#include "boot_cfg.h"
#include "font_ter232n.h"
#include "fs.h"
#include "gpt.h"
#include "keys.h"
#include "linux_boot.h"
#include "minilibc.h"
#include "pipa.h"
#include "teto_img.h"
#include "ufs.h"
#include "vol.h"

extern int mmu_init(void);

/* Palette (Teto crimson on pure black) */
#define COL_BG          0xFF000000u
#define COL_ACCENT      0xFFE03C5Cu
#define COL_ACCENT_HI   0xFFF24B6Au
#define COL_ACCENT_SOFT 0xFFE8A0B0u
#define COL_SEL_BG      0xFF2A0C15u
#define COL_CARD_BG     0xFF111116u
#define COL_CARD_BORDER 0xFF282834u
#define COL_TEXT_HI     0xFFFFFFFFu
#define COL_TEXT_DIM    0xFFA8A8B8u
#define COL_SUB_DIM     0xFF646476u
#define COL_MUTED       0xFF7A7A8Cu
#define COL_DIVIDER     0xFF262630u
#define COL_ERR         0xFFFF4060u
#define COL_WARN        0xFFFFCC44u

#define TETO_SCALE  2
#define TETO_Y      140
#define DIV_TOP_Y   1240
#define LABEL_Y     1280
#define MENU_Y      1350
#define CARD_X      320
#define CARD_W      1160
#define CARD_H      150
#define CARD_GAP    24
#define STATUS_Y    2140
#define LOG_Y       2220
#define FOOTER_DIV  2610
#define FOOTER_Y    2660
#define VERSION_Y   2720
#define CREDIT_Y    2764

static struct android_boot_parts aboot;
static struct vol cfg_vol;
static struct boot_cfg cfg;
static int ufs_ok;
static int linux_ok;
static int android_ok;

void exc_report(uint64_t esr, uint64_t far, uint64_t elr)
{
	static int in_report;

	if (in_report)
		return;
	in_report = 1;
	fb_print_goto(64, LOG_Y);
	fb_print_set_color(COL_WARN, COL_BG);
	fb_printf("\nEXCEPTION esr=%lx far=%lx elr=%lx\n",
		  (unsigned long)esr, (unsigned long)far, (unsigned long)elr);
}

static void draw_centered(int y, int scale, const char *s, uint32_t fg, uint32_t bg)
{
	int w = fb_text_width(s, scale);
	int x = (FB_WIDTH - w) / 2;

	if (x < 0)
		x = 0;
	fb_puts(x, y, scale, s, fg, bg);
}

static int entry_ready(const struct boot_entry *e)
{
	if (e->type == BOOT_ANDROID)
		return android_ok;
	if (e->type == BOOT_LINUX)
		return linux_ok;
	return 0;
}

static void draw_card(int idx, int selected)
{
	int y = MENU_Y + idx * (CARD_H + CARD_GAP);
	const struct boot_entry *e = &cfg.e[idx];
	const char *sub;
	uint32_t bg = selected ? COL_SEL_BG : COL_CARD_BG;
	uint32_t title_fg = selected ? COL_TEXT_HI : COL_TEXT_DIM;
	uint32_t sub_fg = selected ? COL_ACCENT_SOFT : COL_SUB_DIM;

	if (e->type == BOOT_ANDROID)
		sub = android_ok ? "LineageOS  |  slot A" : "boot_a not found";
	else
		sub = linux_ok ? e->kernel : "linux files unavailable";

	fb_fill_rect(CARD_X, y, CARD_W, CARD_H, bg);
	if (selected) {
		fb_draw_rect(CARD_X, y, CARD_W, CARD_H, 3, COL_ACCENT_HI);
		fb_fill_rect(CARD_X, y, 14, CARD_H, COL_ACCENT_HI);
		fb_puts(CARD_X + 46, y + 28, 2, ">", COL_ACCENT_HI, bg);
	} else {
		fb_draw_rect(CARD_X, y, CARD_W, CARD_H, 2, COL_CARD_BORDER);
	}

	fb_puts(CARD_X + 104, y + 28, 2, e->title, title_fg, bg);
	fb_puts(CARD_X + 104, y + 96, 1, sub, sub_fg, bg);
}

static void draw_status_idle(void)
{
	const char *msg;

	fb_fill_rect(0, STATUS_Y - 10, FB_WIDTH, 160, COL_BG);
	if (!ufs_ok)
		msg = "Xiaomi Pad 6 (pipa)  |  UFS init failed";
	else if (linux_ok && android_ok)
		msg = "Xiaomi Pad 6 (pipa)  |  UFS OK  |  linux OK";
	else if (android_ok)
		msg = "Xiaomi Pad 6 (pipa)  |  UFS OK  |  no teto.cfg";
	else
		msg = "Xiaomi Pad 6 (pipa)  |  UFS OK";

	draw_centered(STATUS_Y, 1, msg, COL_MUTED, COL_BG);
}

static void draw_ui(int selected)
{
	int teto_x = (FB_WIDTH - TETO_IMG_W * TETO_SCALE) / 2;
	unsigned i;

	fb_fill_rows(0, FB_HEIGHT, COL_BG);

	fb_draw_rle565(teto_x, TETO_Y, TETO_IMG_W, TETO_IMG_H,
		       TETO_SCALE, teto_rle, TETO_RLE_PAIRS);

	fb_fill_rect(CARD_X, DIV_TOP_Y, CARD_W, 4, COL_ACCENT);
	draw_centered(LABEL_Y, 1, "SELECT OPERATING SYSTEM", COL_ACCENT_SOFT, COL_BG);

	for (i = 0; i < cfg.n; i++)
		draw_card((int)i, (int)i == selected);

	draw_status_idle();

	fb_fill_rect(240, FOOTER_DIV, FB_WIDTH - 480, 2, COL_DIVIDER);
	draw_centered(FOOTER_Y, 1,
		      "VOL+/VOL-  Select    PWR  Boot    Hold PWR 1.5s  Fastboot",
		      COL_MUTED, COL_BG);
	draw_centered(VERSION_Y, 1, "v0.2.1", COL_SUB_DIM, COL_BG);
	draw_centered(CREDIT_Y, 1,
		      "~domin746826   github.com/domin746826/pipa_utils",
		      COL_SUB_DIM, COL_BG);
}

static void boot_selected(int selected)
{
	int rc;
	const struct boot_entry *e = &cfg.e[selected];

	fb_fill_rect(0, STATUS_Y - 10, FB_WIDTH, FOOTER_DIV - STATUS_Y, COL_BG);
	draw_centered(STATUS_Y, 1,
		      e->type == BOOT_ANDROID ? "Booting Android..." : "Booting Linux...",
		      COL_TEXT_HI, COL_BG);

	fb_print_goto(80, LOG_Y);
	fb_print_set_color(COL_MUTED, COL_BG);

	if (e->type == BOOT_ANDROID) {
		if (!android_ok) {
			fb_print_set_color(COL_ERR, COL_BG);
			fb_printf("Android boot failed: slot A not found\n");
			return;
		}
		{
			int sync_rc = android_sync_boot_os_from_slot_a();

			if (sync_rc == 1) {
				fb_print_set_color(COL_WARN, COL_BG);
				fb_printf("boot_b header updated, rebooting\n");
				keys_reboot();
				for (;;)
					asm volatile("wfe");
			}
			if (sync_rc != 0) {
				fb_print_set_color(COL_ERR, COL_BG);
				fb_printf("Android blocked: boot_b os_version != boot_a\n");
				return;
			}
		}
		rc = android_boot_go(ANDROID_SLOT);
		fb_print_set_color(COL_ERR, COL_BG);
		fb_printf("Android boot failed (rc=%d)\n", rc);
		return;
	}

	if (!linux_ok) {
		fb_print_set_color(COL_ERR, COL_BG);
		fb_printf("Linux boot failed: no boot volume\n");
		return;
	}
	if (!entry_ready(e)) {
		fb_print_set_color(COL_ERR, COL_BG);
		fb_printf("entry not ready\n");
		return;
	}
	rc = linux_boot_entry(e);
	fb_print_set_color(COL_ERR, COL_BG);
	fb_printf("Linux boot failed (rc=%d)\n", rc);
}

static int default_index(void)
{
	unsigned i;

	for (i = 0; i < cfg.n; i++) {
		if (!strcmp(cfg.e[i].id, cfg.default_id))
			return (int)i;
	}
	return 0;
}

static void menu_loop(int initial_sel)
{
	int sel = initial_sel;
	int vol_up_prev = 0;
	int vol_dn_prev = 0;
	int pwr_armed = 0;
	int pwr_holding = 0;
	int bar_shown = 0;
	int timeout_armed = cfg.timeout_s > 0;
	uint64_t pwr_down_at = 0;
	uint64_t timeout_at = 0;
	uint64_t hz = keys_tick_hz();
	uint64_t fb_hold_ticks = hz + hz / 2;
	uint64_t bar_delay_ticks = hz / 3;
	int n = (int)cfg.n;

	if (n < 1)
		n = 1;

	if (keys_init() != 0) {
		fb_print_goto(80, LOG_Y);
		fb_print_set_color(COL_ERR, COL_BG);
		fb_printf("keys_init failed\n");
		for (;;)
			asm volatile("wfe");
	}

	timeout_at = keys_ticks() + (uint64_t)cfg.timeout_s * hz;

	for (;;) {
		int power = 0, vol_down = 0, vol_up = 0;

		if (keys_read(&power, &vol_down, &vol_up) != 0) {
			keys_pause();
			continue;
		}

		if (!pwr_armed) {
			if (!power)
				pwr_armed = 1;
			vol_up_prev = vol_up;
			vol_dn_prev = vol_down;
			keys_pause();
			continue;
		}

		if (vol_up || vol_down || power)
			timeout_armed = 0;

		if (timeout_armed && keys_ticks() >= timeout_at) {
			boot_selected(sel);
			timeout_armed = 0;
			pwr_armed = 0;
		}

		if (vol_up && !vol_up_prev) {
			int prev = sel;
			sel = (sel + n - 1) % n;
			draw_card(prev, 0);
			draw_card(sel, 1);
		}
		vol_up_prev = vol_up;

		if (vol_down && !vol_dn_prev) {
			int prev = sel;
			sel = (sel + 1) % n;
			draw_card(prev, 0);
			draw_card(sel, 1);
		}
		vol_dn_prev = vol_down;

		if (power) {
			uint64_t now = keys_ticks();

			if (!pwr_holding) {
				pwr_holding = 1;
				pwr_down_at = now;
				bar_shown = 0;
			} else {
				uint64_t elapsed = now - pwr_down_at;

				if (elapsed >= fb_hold_ticks) {
					fb_fill_rect(0, STATUS_Y - 10, FB_WIDTH, 160, COL_BG);
					draw_centered(STATUS_Y, 1,
						      "Rebooting to Fastboot...",
						      COL_WARN, COL_BG);
					keys_reboot_bootloader();
					pwr_holding = 0;
					pwr_armed = 0;
					draw_status_idle();
				} else if (elapsed >= bar_delay_ticks) {
					int bar_w = 600;
					int bar_x = (FB_WIDTH - bar_w) / 2;
					int bar_y = STATUS_Y + 60;
					int fill = (int)((elapsed * (uint64_t)bar_w) / fb_hold_ticks);

					if (!bar_shown) {
						fb_fill_rect(0, STATUS_Y - 10, FB_WIDTH, 160, COL_BG);
						draw_centered(STATUS_Y, 1,
							      "Hold Power for Fastboot...",
							      COL_WARN, COL_BG);
						fb_draw_rect(bar_x - 3, bar_y - 3,
							     bar_w + 6, 22, 2, COL_ACCENT);
						bar_shown = 1;
					}
					if (fill > bar_w)
						fill = bar_w;
					if (fill > 0)
						fb_fill_rect(bar_x, bar_y, fill, 16, COL_ACCENT_HI);
				}
			}
		} else if (pwr_holding) {
			pwr_holding = 0;
			if (bar_shown) {
				bar_shown = 0;
				draw_status_idle();
			}
			boot_selected(sel);
			pwr_armed = 0;
		}

		keys_pause();
	}
}

static char cfg_msg[96];

static void set_cfg_msg(const char *a, const char *b, const char *c)
{
	unsigned o = 0, i;
	const char *parts[3];

	parts[0] = a ? a : "";
	parts[1] = b ? b : "";
	parts[2] = c ? c : "";
	cfg_msg[0] = 0;
	for (i = 0; i < 3; i++) {
		const char *p = parts[i];

		while (*p && o + 1 < sizeof(cfg_msg))
			cfg_msg[o++] = *p++;
	}
	cfg_msg[o] = 0;
}

static int try_config(const char *part, const char *path)
{
	static char text[8192] __attribute__((aligned(4096)));
	uint32_t sz = 0;
	int rc;

	rc = vol_mount(&cfg_vol, part);
	if (rc)
		return rc;
	rc = vol_read_file(&cfg_vol, path, text, sizeof(text) - 1, &sz);
	if (rc)
		return rc;
	text[sz] = 0;
	if (boot_cfg_parse(&cfg, text, sz) != 0) {
		set_cfg_msg("teto.cfg invalid: ", part, path);
		return -10;
	}
	boot_cfg_apply_defaults(&cfg);
	linux_ok = 1;
	set_cfg_msg("config ", part, path);
	return 0;
}

static void load_config(void)
{
	linux_ok = 0;
	set_cfg_msg("no teto.cfg", 0, 0);

	if (try_config("LABEL=arch_rootfs", "/boot/teto/teto.cfg") == 0)
		return;
	if (try_config("PARTLABEL=cust", "/boot/teto/teto.cfg") == 0)
		return;
	if (try_config("PARTLABEL=cust", "/teto/teto.cfg") == 0)
		return;

	boot_cfg_fallback(&cfg);
}

void main(uint64_t dtb_addr)
{
	(void)dtb_addr;
	int rc;

	fb_fill_rows(0, FB_HEIGHT, COL_BG);

	rc = mmu_init();
	if (rc <= 0) {
		fb_print_goto(64, 64);
		fb_print_set_color(COL_ERR, COL_BG);
		fb_printf("mmu_init failed (%d)\n", rc);
		for (;;)
			asm volatile("wfe");
	}

	if (ufs_init() == 0) {
		int sync_rc;

		ufs_ok = 1;
		fb_print_goto(64, 64);
		fb_print_set_color(COL_TEXT_HI, COL_BG);
		android_print_slot_os_versions();
		sync_rc = android_sync_boot_os_from_slot_a();
		if (sync_rc == 1) {
			uint64_t hz = keys_tick_hz();
			uint64_t t0 = keys_ticks();

			fb_print_set_color(COL_WARN, COL_BG);
			fb_printf("rebooting so ABL reloads boot_b header\n");
			while (keys_ticks() - t0 < hz * 2)
				;
			keys_reboot();
			for (;;)
				asm volatile("wfe");
		} else if (sync_rc < 0) {
			fb_print_set_color(COL_ERR, COL_BG);
			fb_printf("os sync failed (%d), Android may not decrypt\n",
				  sync_rc);
		}

		if (android_boot_probe(&aboot) == 0)
			android_ok = 1;
	}

	load_config();
	draw_ui(default_index());
	fb_print_goto(80, LOG_Y);
	if (!linux_ok) {
		fb_print_set_color(COL_ERR, COL_BG);
		fb_printf("%s\n", cfg_msg);
		fb_print_set_color(COL_MUTED, COL_BG);
	}
	if (ufs_ok)
		android_print_slot_os_versions();
	menu_loop(default_index());
}
