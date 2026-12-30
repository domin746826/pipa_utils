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
#include "usb_cdc.h"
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
#define TIMEOUT_BAR_W 600
#define TIMEOUT_BAR_H 16

static int ui_land;
static int teto_x, teto_y;
static int div_top_y, label_y, menu_y;
static int card_x, card_w, card_h, card_gap;
static int status_y, log_x, log_y;
static int footer_div, footer_y, version_y, credit_y, cfg_y;
static int timeout_bar_y;
static int pane_x, pane_w;
static int pwr_x, pwr_y, pwr_w, pwr_h;

static struct android_boot_parts aboot;
static struct vol cfg_vol;
static struct boot_cfg cfg;
static int ufs_ok;
static int linux_ok;
static int android_ok;
static char cfg_msg[128];
static int fb_orient = -1;
static struct boot_entry serial_entry;
static int serial_boot_mode; /* 0 none, 1 custom, 2 entry */
static int serial_boot_entry_idx = -1;

static int serial_boot_target(void);
static void serial_line_handler(const char *line);

#define MENU_SLOTS_MIN 5
#define MENU_LOG_GAP   96

static void ui_place_logs(int n)
{
	int slots = n < MENU_SLOTS_MIN ? MENU_SLOTS_MIN : n;
	int menu_bottom = menu_y + slots * card_h + (slots - 1) * card_gap;
	int gap = ui_land ? MENU_LOG_GAP : 48;

	status_y = menu_bottom + gap;
	timeout_bar_y = status_y + 130;
	log_y = timeout_bar_y + 36;
}

static void ui_console_clip(void)
{
	int w = ui_land ? pane_w : fb_ui_width() - log_x - 40;
	int h = footer_div - log_y - 8;

	if (w < 80)
		w = 80;
	if (h < FONT_H)
		h = FONT_H;
	fb_print_set_clip(log_x, log_y, w, h);
}

static void ui_apply_layout(void)
{
	int uw = fb_ui_width();
	int uh = fb_ui_height();
	int n = (int)cfg.n;

	ui_land = fb_ui_width() > fb_ui_height();
	if (n < 1)
		n = 1;

	if (!ui_land) {
		pane_x = 0;
		pane_w = uw;
		teto_x = (uw - TETO_IMG_W * TETO_SCALE) / 2;
		teto_y = 140;
		div_top_y = 1240;
		label_y = 1280;
		menu_y = 1350;
		card_x = 320;
		card_w = 1160;
		card_h = 150;
		card_gap = 24;
		log_x = 80;
		footer_div = 2610;
		footer_y = 2660;
		version_y = 2720;
		credit_y = 2764;
		cfg_y = 2808;
		pwr_w = 220;
		pwr_h = 68;
		pwr_x = uw - pwr_w - 36;
		pwr_y = 28;
		ui_place_logs(n);
		return;
	}

	pane_x = uw / 2 + 40;
	pane_w = uw - pane_x - 60;
	teto_x = (uw / 2 - TETO_IMG_W * TETO_SCALE) / 2;
	teto_y = (uh - TETO_IMG_H * TETO_SCALE) / 2 - 80;
	if (teto_y < 24)
		teto_y = 24;
	card_x = pane_x;
	card_w = pane_w;
	card_h = 120;
	card_gap = 16;
	label_y = 104;
	div_top_y = 88;
	menu_y = 168;
	log_x = pane_x;
	footer_div = uh - 200;
	ui_place_logs(n);
	footer_y = uh - 170;
	version_y = uh - 120;
	credit_y = uh - 84;
	cfg_y = uh - 48;
	pwr_w = 200;
	pwr_h = 60;
	pwr_x = pane_x + pane_w - pwr_w;
	pwr_y = 14;
}

void exc_report(uint64_t esr, uint64_t far, uint64_t elr)
{
	static int in_report;

	if (in_report)
		return;
	in_report = 1;
	ui_console_clip();
	fb_print_goto(log_x, log_y);
	fb_print_set_color(COL_WARN, COL_BG);
	fb_printf("\nEXCEPTION esr=%lx far=%lx elr=%lx\n",
		  (unsigned long)esr, (unsigned long)far, (unsigned long)elr);
}

static void draw_centered_in(int x0, int width, int y, int scale,
			     const char *s, uint32_t fg, uint32_t bg)
{
	int w = fb_text_width(s, scale);
	int x = x0 + (width - w) / 2;

	if (x < x0)
		x = x0;
	fb_puts(x, y, scale, s, fg, bg);
}

static void draw_centered(int y, int scale, const char *s, uint32_t fg, uint32_t bg)
{
	draw_centered_in(pane_x, pane_w, y, scale, s, fg, bg);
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
	int y = menu_y + idx * (card_h + card_gap);
	const struct boot_entry *e = &cfg.e[idx];
	const char *sub;
	uint32_t bg = selected ? COL_SEL_BG : COL_CARD_BG;
	uint32_t title_fg = selected ? COL_TEXT_HI : COL_TEXT_DIM;
	uint32_t sub_fg = selected ? COL_ACCENT_SOFT : COL_SUB_DIM;

	if (e->type == BOOT_ANDROID && !android_ok)
		sub = "boot_a not found";
	else if (e->type == BOOT_LINUX && !linux_ok)
		sub = "linux files unavailable";
	else
		sub = e->description;

	fb_fill_rect(card_x, y, card_w, card_h, bg);
	if (selected) {
		fb_draw_rect(card_x, y, card_w, card_h, 3, COL_ACCENT_HI);
		fb_fill_rect(card_x, y, 14, card_h, COL_ACCENT_HI);
		fb_puts(card_x + 46, y + 28, 2, ">", COL_ACCENT_HI, bg);
	} else {
		fb_draw_rect(card_x, y, card_w, card_h, 2, COL_CARD_BORDER);
	}

	fb_puts(card_x + 104, y + 22, 2, e->title, title_fg, bg);
	fb_puts(card_x + 104, y + card_h - 44, 1, sub, sub_fg, bg);
}

static void draw_power_chip(int selected)
{
	uint32_t bg = selected ? COL_SEL_BG : COL_CARD_BG;
	uint32_t fg = selected ? COL_TEXT_HI : COL_TEXT_DIM;
	int tx = pwr_x + (pwr_w - fb_text_width("Power", 1)) / 2;
	int ty = pwr_y + (pwr_h - FONT_H) / 2;

	fb_fill_rect(pwr_x, pwr_y, pwr_w, pwr_h, bg);
	if (selected)
		fb_draw_rect(pwr_x, pwr_y, pwr_w, pwr_h, 3, COL_ACCENT_HI);
	else
		fb_draw_rect(pwr_x, pwr_y, pwr_w, pwr_h, 2, COL_CARD_BORDER);
	fb_puts(tx, ty, 1, "Power", fg, bg);
}

#define POWER_ITEMS 5

static const char *power_title(int idx)
{
	static const char *titles[POWER_ITEMS] = {
		"Power off", "Reboot", "Recovery", "Fastboot", "Back"
	};

	if (idx < 0 || idx >= POWER_ITEMS)
		return "";
	return titles[idx];
}

static const char *power_sub(int idx)
{
	static const char *subs[POWER_ITEMS] = {
		"shut down", "restart", "slot A", "bootloader", "system menu"
	};

	if (idx < 0 || idx >= POWER_ITEMS)
		return "";
	return subs[idx];
}

static void draw_power_card(int idx, int selected)
{
	int y = menu_y + idx * (card_h + card_gap);
	uint32_t bg = selected ? COL_SEL_BG : COL_CARD_BG;
	uint32_t title_fg = selected ? COL_TEXT_HI : COL_TEXT_DIM;
	uint32_t sub_fg = selected ? COL_ACCENT_SOFT : COL_SUB_DIM;
	const char *sub = power_sub(idx);

	if (idx == 2 && !android_ok)
		sub = "slot A not found";

	fb_fill_rect(card_x, y, card_w, card_h, bg);
	if (selected) {
		fb_draw_rect(card_x, y, card_w, card_h, 3, COL_ACCENT_HI);
		fb_fill_rect(card_x, y, 14, card_h, COL_ACCENT_HI);
		fb_puts(card_x + 46, y + 28, 2, ">", COL_ACCENT_HI, bg);
	} else {
		fb_draw_rect(card_x, y, card_w, card_h, 2, COL_CARD_BORDER);
	}
	fb_puts(card_x + 104, y + 22, 2, power_title(idx), title_fg, bg);
	fb_puts(card_x + 104, y + card_h - 44, 1, sub, sub_fg, bg);
}

/*
 * ABL leaves the Android splash on the framebuffer. The green robot sits on
 * a different edge for each panel rotation. Sample that before clearing.
 *
 * Returns 0 top, 1 right, 2 bottom, 3 left, or -1 if the logo was not found.
 */
static int detect_fb_orient(void)
{
	volatile uint32_t *fb = (volatile uint32_t *)FB_ADDR;
	unsigned x, y;
	unsigned long sum_x = 0, sum_y = 0;
	unsigned n = 0;
	unsigned cx, cy;
	unsigned dl, dr, dt, db, best;
	int orient = 0;

	for (y = 0; y < FB_HEIGHT; y++) {
		for (x = 0; x < FB_WIDTH; x++) {
			uint32_t px = fb[y * FB_STRIDE + x];
			unsigned r = (px >> 16) & 0xffu;
			unsigned g = (px >> 8) & 0xffu;
			unsigned b = px & 0xffu;

			if (g < 90 || g < r + 40 || g < b + 20)
				continue;
			sum_x += x;
			sum_y += y;
			n++;
		}
	}

	if (n < 40)
		return -1;

	cx = (unsigned)(sum_x / n);
	cy = (unsigned)(sum_y / n);
	dl = cx;
	dr = (FB_WIDTH - 1) - cx;
	dt = cy;
	db = (FB_HEIGHT - 1) - cy;
	best = dt;
	orient = 0;
	if (dr < best) {
		best = dr;
		orient = 1;
	}
	if (db < best) {
		best = db;
		orient = 2;
	}
	if (dl < best)
		orient = 3;
	return orient;
}

static void draw_status_idle(void)
{
	fb_fill_rect(pane_x, status_y - 10, pane_w, 70, COL_BG);
	if (!ufs_ok)
		draw_centered(status_y, 1,
			      "Xiaomi Pad 6 (pipa)  |  UFS init failed",
			      COL_MUTED, COL_BG);
	else
		draw_centered(status_y, 1, "Xiaomi Pad 6 (pipa)", COL_MUTED, COL_BG);
}

static void draw_ui(int selected)
{
	unsigned i;

	ui_apply_layout();
	fb_fill_rows(0, FB_HEIGHT, COL_BG);

	fb_draw_rle565(teto_x, teto_y, TETO_IMG_W, TETO_IMG_H,
		       TETO_SCALE, teto_rle, TETO_RLE_PAIRS);

	fb_fill_rect(card_x, div_top_y, card_w, 4, COL_ACCENT);
	draw_centered(label_y, 1, "SELECT OPERATING SYSTEM", COL_ACCENT_SOFT, COL_BG);

	for (i = 0; i < cfg.n; i++)
		draw_card((int)i, (int)i == selected);
	draw_power_chip(selected == (int)cfg.n);

	draw_status_idle();

	if (ui_land) {
		fb_fill_rect(240, footer_div, fb_ui_width() - 480, 2, COL_DIVIDER);
		draw_centered_in(0, fb_ui_width(), footer_y, 1,
				 "VOL Select   PWR OK",
				 COL_MUTED, COL_BG);
		draw_centered_in(0, fb_ui_width(), version_y, 1, "v0.3.0",
				 COL_SUB_DIM, COL_BG);
		draw_centered_in(0, fb_ui_width(), credit_y, 1,
				 "~domin746826   github.com/domin746826/pipa_utils",
				 COL_SUB_DIM, COL_BG);
		draw_centered_in(0, fb_ui_width(), cfg_y, 1, cfg_msg,
				 linux_ok ? COL_MUTED : COL_ERR, COL_BG);
	} else {
		fb_fill_rect(pane_x + 40, footer_div, pane_w - 80, 2, COL_DIVIDER);
		draw_centered(footer_y, 1, "VOL Select   PWR OK",
			      COL_MUTED, COL_BG);
		draw_centered(version_y, 1, "v0.3.0", COL_SUB_DIM, COL_BG);
		draw_centered(credit_y, 1,
			      "~domin746826   github.com/domin746826/pipa_utils",
			      COL_SUB_DIM, COL_BG);
		draw_centered(cfg_y, 1, cfg_msg, linux_ok ? COL_MUTED : COL_ERR, COL_BG);
	}
}

static int timeout_bar_drawn;
static int timeout_bar_fill;
static unsigned timeout_bar_sec = ~0u;

static void draw_timeout_label(unsigned sec)
{
	char label[40];
	char digits[12];
	unsigned o = 0, n = 0;
	const char *pfx = "Booting in ";

	while (*pfx && o + 1 < sizeof(label))
		label[o++] = *pfx++;
	if (sec == 0)
		digits[n++] = '0';
	while (sec && n < sizeof(digits)) {
		digits[n++] = (char)('0' + sec % 10);
		sec /= 10;
	}
	while (n && o + 1 < sizeof(label))
		label[o++] = digits[--n];
	if (o + 1 < sizeof(label))
		label[o++] = 's';
	label[o] = 0;
	fb_fill_rect(pane_x, timeout_bar_y - 36, pane_w, 33, COL_BG);
	draw_centered(timeout_bar_y - 36, 1, label, COL_ACCENT_SOFT, COL_BG);
}

static void draw_timeout_bar(uint64_t remain, uint64_t total)
{
	int bar_x = pane_x + (pane_w - TIMEOUT_BAR_W) / 2;
	int fill = 0;
	unsigned sec;

	if (!total)
		return;
	if (remain > total)
		remain = total;
	fill = (int)(((total - remain) * (uint64_t)TIMEOUT_BAR_W) / total);
	if (fill > TIMEOUT_BAR_W)
		fill = TIMEOUT_BAR_W;
	sec = (unsigned)((remain + keys_tick_hz() - 1) / keys_tick_hz());

	if (!timeout_bar_drawn) {
		fb_fill_rect(bar_x, timeout_bar_y, TIMEOUT_BAR_W, TIMEOUT_BAR_H, COL_BG);
		fb_draw_rect(bar_x - 3, timeout_bar_y - 3,
			     TIMEOUT_BAR_W + 6, TIMEOUT_BAR_H + 6, 2, COL_ACCENT);
		timeout_bar_drawn = 1;
		timeout_bar_fill = 0;
		timeout_bar_sec = ~0u;
	}
	if (sec != timeout_bar_sec) {
		draw_timeout_label(sec);
		timeout_bar_sec = sec;
	}
	if (fill > timeout_bar_fill) {
		fb_fill_rect(bar_x + timeout_bar_fill, timeout_bar_y,
			     fill - timeout_bar_fill, TIMEOUT_BAR_H, COL_ACCENT_HI);
		timeout_bar_fill = fill;
	}
}

static void clear_timeout_bar(void)
{
	fb_fill_rect(pane_x, timeout_bar_y - 36, pane_w, 36 + TIMEOUT_BAR_H + 8, COL_BG);
	timeout_bar_drawn = 0;
	timeout_bar_fill = 0;
	timeout_bar_sec = ~0u;
}

static void boot_selected(int selected)
{
	int rc;
	const struct boot_entry *e = &cfg.e[selected];

	int boot_log_y = status_y + 64;
	int w = ui_land ? pane_w : fb_ui_width() - log_x - 40;
	int h = footer_div - boot_log_y - 8;

	clear_timeout_bar();
	fb_fill_rect(pane_x, status_y - 10, pane_w, footer_div - status_y, COL_BG);
	draw_centered(status_y, 1,
		      e->type == BOOT_ANDROID ? "Booting Android..." : "Booting Linux...",
		      COL_TEXT_HI, COL_BG);

	if (w < 80)
		w = 80;
	if (h < FONT_H)
		h = FONT_H;
	fb_print_set_clip(log_x, boot_log_y, w, h);
	fb_print_goto(log_x, boot_log_y);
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
	rc = linux_boot_entry(e, fb_orient, cfg.pass_fbcon_rotate);
	fb_print_set_color(COL_ERR, COL_BG);
	fb_printf("Linux boot failed (rc=%d)\n", rc);
}

static void draw_footer(void)
{
	if (ui_land) {
		fb_fill_rect(240, footer_div, fb_ui_width() - 480, 2, COL_DIVIDER);
		draw_centered_in(0, fb_ui_width(), footer_y, 1,
				 "VOL Select   PWR OK",
				 COL_MUTED, COL_BG);
		draw_centered_in(0, fb_ui_width(), version_y, 1, "v0.3.0",
				 COL_SUB_DIM, COL_BG);
		draw_centered_in(0, fb_ui_width(), credit_y, 1,
				 "~domin746826   github.com/domin746826/pipa_utils",
				 COL_SUB_DIM, COL_BG);
		draw_centered_in(0, fb_ui_width(), cfg_y, 1, cfg_msg,
				 linux_ok ? COL_MUTED : COL_ERR, COL_BG);
	} else {
		fb_fill_rect(pane_x + 40, footer_div, pane_w - 80, 2, COL_DIVIDER);
		draw_centered(footer_y, 1, "VOL Select   PWR OK",
			      COL_MUTED, COL_BG);
		draw_centered(version_y, 1, "v0.3.0", COL_SUB_DIM, COL_BG);
		draw_centered(credit_y, 1,
			      "~domin746826   github.com/domin746826/pipa_utils",
			      COL_SUB_DIM, COL_BG);
		draw_centered(cfg_y, 1, cfg_msg, linux_ok ? COL_MUTED : COL_ERR, COL_BG);
	}
}

static void draw_power_menu(int selected)
{
	int i;

	ui_apply_layout();
	fb_fill_rows(0, FB_HEIGHT, COL_BG);
	fb_draw_rle565(teto_x, teto_y, TETO_IMG_W, TETO_IMG_H,
		       TETO_SCALE, teto_rle, TETO_RLE_PAIRS);
	fb_fill_rect(card_x, div_top_y, card_w, 4, COL_ACCENT);
	draw_centered(label_y, 1, "POWER", COL_ACCENT_SOFT, COL_BG);
	for (i = 0; i < POWER_ITEMS; i++)
		draw_power_card(i, i == selected);
	draw_status_idle();
	draw_footer();
}

static void boot_recovery(void)
{
	int rc;
	int boot_log_y = status_y + 64;
	int w = ui_land ? pane_w : fb_ui_width() - log_x - 40;
	int h = footer_div - boot_log_y - 8;

	fb_fill_rect(pane_x, status_y - 10, pane_w, footer_div - status_y, COL_BG);
	draw_centered(status_y, 1, "Booting Recovery...", COL_TEXT_HI, COL_BG);
	if (w < 80)
		w = 80;
	if (h < FONT_H)
		h = FONT_H;
	fb_print_set_clip(log_x, boot_log_y, w, h);
	fb_print_goto(log_x, boot_log_y);
	fb_print_set_color(COL_MUTED, COL_BG);

	if (!android_ok) {
		fb_print_set_color(COL_ERR, COL_BG);
		fb_printf("Recovery boot failed: slot A not found\n");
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
			fb_printf("Recovery blocked: boot_b os_version != boot_a\n");
			return;
		}
	}
	rc = android_recovery_go();
	fb_print_set_color(COL_ERR, COL_BG);
	fb_printf("Recovery boot failed (rc=%d)\n", rc);
}

/* Returns 1 to leave the power menu. */
static int power_activate(int sel)
{
	if (sel == 0) {
		draw_centered(status_y, 1, "Powering off...", COL_WARN, COL_BG);
		keys_poweroff();
		return 0;
	}
	if (sel == 1) {
		draw_centered(status_y, 1, "Rebooting...", COL_WARN, COL_BG);
		keys_reboot();
		return 0;
	}
	if (sel == 2) {
		boot_recovery();
		return 0;
	}
	if (sel == 3) {
		draw_centered(status_y, 1, "Rebooting to Fastboot...", COL_WARN, COL_BG);
		keys_reboot_bootloader();
		return 0;
	}
	return 1;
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

static void menu_move(int *sel, int nsel, int dir, int power_menu)
{
	int prev = *sel;

	*sel = (*sel + nsel + dir) % nsel;
	if (power_menu) {
		draw_power_card(prev, 0);
		draw_power_card(*sel, 1);
		return;
	}
	if (prev < (int)cfg.n)
		draw_card(prev, 0);
	else
		draw_power_chip(0);
	if (*sel < (int)cfg.n)
		draw_card(*sel, 1);
	else
		draw_power_chip(1);
}

static void power_menu_loop(void)
{
	int sel = 0;
	int vol_up_prev = 0;
	int vol_dn_prev = 0;
	int power_prev = 0;
	int pwr_armed = 0;

	draw_power_menu(sel);

	for (;;) {
		int power = 0, vol_down = 0, vol_up = 0;

		usb_cdc_poll();
		if (serial_boot_mode) {
			int mode = serial_boot_mode;
			int idx = serial_boot_entry_idx;

			serial_boot_mode = 0;
			serial_boot_entry_idx = -1;
			if (mode == 1)
				(void)serial_boot_target();
			else if (mode == 2 && idx >= 0 && (unsigned)idx < cfg.n)
				boot_selected(idx);
			return;
		}
		if (keys_read(&power, &vol_down, &vol_up) != 0) {
			keys_pause();
			continue;
		}
		if (!pwr_armed) {
			if (!power)
				pwr_armed = 1;
			vol_up_prev = vol_up;
			vol_dn_prev = vol_down;
			power_prev = power;
			keys_pause();
			continue;
		}

		if (!vol_up && vol_up_prev)
			menu_move(&sel, POWER_ITEMS, -1, 1);
		else if (!vol_down && vol_dn_prev)
			menu_move(&sel, POWER_ITEMS, 1, 1);
		else if (!power && power_prev) {
			if (power_activate(sel))
				return;
			pwr_armed = 0;
			if (sel == 2)
				draw_power_menu(sel);
		}

		vol_up_prev = vol_up;
		vol_dn_prev = vol_down;
		power_prev = power;
		keys_pause();
	}
}

static void menu_loop(int initial_sel)
{
	int sel = initial_sel;
	int vol_up_prev = 0;
	int vol_dn_prev = 0;
	int power_prev = 0;
	int pwr_armed = 0;
	int timeout_armed = cfg.timeout_s > 0;
	int timeout_bar_on = 0;
	uint64_t timeout_at = 0;
	uint64_t timeout_total = 0;
	uint64_t hz = keys_tick_hz();
	int n = (int)cfg.n;
	int nsel;

	if (n < 1)
		n = 1;
	nsel = n + 1;

	if (keys_init() != 0) {
		ui_console_clip();
		fb_print_goto(log_x, log_y);
		fb_print_set_color(COL_ERR, COL_BG);
		fb_printf("keys_init failed\n");
		for (;;)
			asm volatile("wfe");
	}

	timeout_total = (uint64_t)cfg.timeout_s * hz;
	timeout_at = keys_ticks() + timeout_total;
	if (timeout_armed) {
		draw_timeout_bar(timeout_total, timeout_total);
		timeout_bar_on = 1;
	}

	for (;;) {
		int power = 0, vol_down = 0, vol_up = 0;

		usb_cdc_poll();
		if (serial_boot_mode) {
			int mode = serial_boot_mode;
			int idx = serial_boot_entry_idx;

			serial_boot_mode = 0;
			serial_boot_entry_idx = -1;
			if (mode == 1)
				(void)serial_boot_target();
			else if (mode == 2 && idx >= 0 && (unsigned)idx < cfg.n)
				boot_selected(idx);
			pwr_armed = 0;
			continue;
		}
		if (usb_cdc_host_ready() && timeout_armed) {
			clear_timeout_bar();
			timeout_armed = 0;
			timeout_bar_on = 0;
		}
		if (keys_read(&power, &vol_down, &vol_up) != 0) {
			keys_pause();
			continue;
		}

		if (!pwr_armed) {
			if (!power)
				pwr_armed = 1;
			vol_up_prev = vol_up;
			vol_dn_prev = vol_down;
			power_prev = power;
			keys_pause();
			continue;
		}

		if (vol_up || vol_down || power) {
			if (timeout_armed && timeout_bar_on) {
				clear_timeout_bar();
				timeout_bar_on = 0;
			}
			timeout_armed = 0;
		}

		if (timeout_armed) {
			uint64_t now = keys_ticks();

			if (now >= timeout_at) {
				clear_timeout_bar();
				if (sel < n)
					boot_selected(sel);
				timeout_armed = 0;
				timeout_bar_on = 0;
				pwr_armed = 0;
			} else {
				draw_timeout_bar(timeout_at - now, timeout_total);
				timeout_bar_on = 1;
			}
		}

		if (!vol_up && vol_up_prev)
			menu_move(&sel, nsel, -1, 0);
		else if (!vol_down && vol_dn_prev)
			menu_move(&sel, nsel, 1, 0);
		else if (!power && power_prev) {
			if (sel >= n) {
				power_menu_loop();
				draw_ui(sel);
				ui_console_clip();
				fb_print_goto(log_x, log_y);
			} else {
				boot_selected(sel);
			}
			pwr_armed = 0;
		}

		vol_up_prev = vol_up;
		vol_dn_prev = vol_down;
		power_prev = power;
		keys_pause();
	}
}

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
		if (i == 1 && parts[2][0] && o + 1 < sizeof(cfg_msg))
			cfg_msg[o++] = ' ';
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
	if (try_config("LABEL=arch_rootfs", "/linux/boot/teto/teto.cfg") == 0)
		return;
	if (try_config("LABEL=arch_rootfs", "/linux/boot/teto.cfg") == 0)
		return;
	if (try_config("PARTLABEL=cust", "/boot/teto/teto.cfg") == 0)
		return;
	if (try_config("PARTLABEL=cust", "/teto/teto.cfg") == 0)
		return;

	boot_cfg_fallback(&cfg);
}


static const char *serial_skip_ws(const char *p)
{
	while (*p == ' ' || *p == '\t')
		p++;
	return p;
}

static size_t serial_token_len(const char *p)
{
	size_t n = 0;

	while (p[n] && p[n] != ' ' && p[n] != '\t')
		n++;
	return n;
}

static int serial_tok_eq(const char *p, size_t n, const char *s)
{
	size_t i;

	for (i = 0; i < n; i++) {
		if (p[i] != s[i])
			return 0;
	}
	return s[n] == '\0';
}

static void serial_copy_trim(char *dst, size_t cap, const char *src)
{
	const char *start = serial_skip_ws(src);
	const char *end = start + strlen(start);
	size_t len;

	while (end > start && (end[-1] == ' ' || end[-1] == '\t' ||
			       end[-1] == '\r' || end[-1] == '\n'))
		end--;
	len = (size_t)(end - start);
	if (len >= cap)
		len = cap ? cap - 1 : 0;
	if (len)
		memcpy(dst, start, len);
	if (cap)
		dst[len] = '\0';
}

static int serial_spec_ok(const char *s)
{
	return !strncmp(s, "LABEL=", 6) || !strncmp(s, "PARTLABEL=", 10);
}

static int serial_find_entry(const char *id)
{
	unsigned i;

	for (i = 0; i < cfg.n; i++) {
		if (!strcmp(cfg.e[i].id, id))
			return (int)i;
	}
	return -1;
}

static void serial_list_entries(void)
{
	unsigned i;

	for (i = 0; i < cfg.n; i++) {
		const struct boot_entry *e = &cfg.e[i];

		usb_cdc_printf("%s: %s [%s]\r\n", e->id, e->title,
			       e->type == BOOT_ANDROID ? "android" : "linux");
	}
}

static void serial_show_entry(void)
{
	usb_cdc_printf("kernel: %s\r\n", serial_entry.kernel[0] ? serial_entry.kernel : "(unset)");
	usb_cdc_printf("initrd: %s\r\n", serial_entry.initrd[0] ? serial_entry.initrd : "(unset)");
	usb_cdc_printf("dtb: %s\r\n", serial_entry.dtb[0] ? serial_entry.dtb : "(unset)");
	usb_cdc_write("cmdline: ");
	usb_cdc_write(serial_entry.cmdline[0] ? serial_entry.cmdline : "(unset)");
	usb_cdc_write("\r\n");
}

static void serial_help(void)
{
	usb_cdc_write("Teto serial shell commands:\r\n"
		      "  help                     show this help\r\n"
		      "  list                     list teto.cfg entries\r\n"
		      "  show                     show serial boot target\r\n"
		      "  set kernel <LABEL=...>   set kernel image spec\r\n"
		      "  set initrd <LABEL=...>   set initramfs spec\r\n"
		      "  set dtb <LABEL=...>      set DTB spec\r\n"
		      "  set cmdline <text|LABEL=...> set kernel cmdline or cmdline file\r\n"
		      "  reset                    clear serial boot target\r\n"
		      "  boot                     boot serial target\r\n"
		      "  boot <id>                boot teto.cfg entry by id\r\n"
		      "  boot <k> <i> <d> <cmd>   boot arbitrary kernel/initrd/dtb/cmdline\r\n"
		      "  reboot | poweroff        reset or power off\r\n");
}

static int serial_boot_target(void)
{
	int rc;

	if (!serial_entry.kernel[0] || !serial_entry.initrd[0] ||
	    !serial_entry.dtb[0] || !serial_entry.cmdline[0]) {
		usb_cdc_write("serial boot failed: kernel/initrd/dtb/cmdline not all set\r\n");
		return -1;
	}
	serial_entry.type = BOOT_LINUX;
	strcpy(serial_entry.id, "serial");
	strcpy(serial_entry.title, "Serial boot");
	ui_console_clip();
	fb_print_goto(log_x, log_y);
	fb_print_set_color(COL_TEXT_HI, COL_BG);
	usb_cdc_drain(200);
	rc = linux_boot_entry(&serial_entry, fb_orient, cfg.pass_fbcon_rotate);
	fb_print_set_color(COL_ERR, COL_BG);
	fb_printf("serial boot failed (rc=%d)\n", rc);
	usb_cdc_printf("serial boot failed (rc=%d)\r\n", rc);
	return rc;
}

static void serial_set_field(const char *field, const char *value)
{
	if (!strcmp(field, "cmdline")) {
		serial_copy_trim(serial_entry.cmdline, sizeof(serial_entry.cmdline), value);
		usb_cdc_printf("cmdline set (%u bytes)\r\n", (unsigned)strlen(serial_entry.cmdline));
		return;
	}
	if (!strcmp(field, "kernel") || !strcmp(field, "initrd") || !strcmp(field, "dtb")) {
		char *dst;
		size_t cap;

		if (!strcmp(field, "kernel")) {
			dst = serial_entry.kernel;
			cap = sizeof(serial_entry.kernel);
		} else if (!strcmp(field, "initrd")) {
			dst = serial_entry.initrd;
			cap = sizeof(serial_entry.initrd);
		} else {
			dst = serial_entry.dtb;
			cap = sizeof(serial_entry.dtb);
		}
		serial_copy_trim(dst, cap, value);
		if (!serial_spec_ok(dst)) {
			dst[0] = '\0';
			usb_cdc_write("error: path must start with LABEL= or PARTLABEL=\r\n");
			return;
		}
		usb_cdc_printf("%s set: %s\r\n", field, dst);
		return;
	}
	usb_cdc_printf("error: unknown field '%s'\r\n", field);
}

static void serial_boot_args(const char *args)
{
	char k[BOOT_PATH_MAX], i[BOOT_PATH_MAX], d[BOOT_PATH_MAX];
	const char *p = serial_skip_ws(args);
	size_t n;

	if (!*p) {
		serial_boot_mode = 1;
		usb_cdc_write("booting serial target\r\n");
		return;
	}
	n = serial_token_len(p);
	if (!*serial_skip_ws(p + n)) {
		char id[24];
		int idx;

		if (n >= sizeof(id))
			n = sizeof(id) - 1;
		memcpy(id, p, n);
		id[n] = '\0';
		idx = serial_find_entry(id);
		if (idx < 0) {
			usb_cdc_printf("error: no entry '%s'\r\n", id);
			return;
		}
		usb_cdc_printf("booting entry %s\r\n", id);
		serial_boot_entry_idx = idx;
		serial_boot_mode = 2;
		return;
	}
	/* boot <kernel-spec> <initrd-spec> <dtb-spec> <cmdline...> */
	{
		const char *t = serial_skip_ws(args);
		size_t l = serial_token_len(t);

		if (!l || l >= sizeof(k)) {
			usb_cdc_write("error: bad kernel spec\r\n");
			return;
		}
		memcpy(k, t, l);
		k[l] = '\0';
		t = serial_skip_ws(t + l);
		l = serial_token_len(t);
		if (!l || l >= sizeof(i)) {
			usb_cdc_write("error: missing initrd spec\r\n");
			return;
		}
		memcpy(i, t, l);
		i[l] = '\0';
		t = serial_skip_ws(t + l);
		l = serial_token_len(t);
		if (!l || l >= sizeof(d)) {
			usb_cdc_write("error: missing dtb spec\r\n");
			return;
		}
		memcpy(d, t, l);
		d[l] = '\0';
		t = serial_skip_ws(t + l);
		if (!*t) {
			usb_cdc_write("error: missing cmdline (use set cmdline, or append after dtb)\r\n");
			return;
		}
		if (!serial_spec_ok(k) || !serial_spec_ok(i) || !serial_spec_ok(d)) {
			usb_cdc_write("error: kernel/initrd/dtb need LABEL= or PARTLABEL=\r\n");
			return;
		}
		serial_copy_trim(serial_entry.kernel, sizeof(serial_entry.kernel), k);
		serial_copy_trim(serial_entry.initrd, sizeof(serial_entry.initrd), i);
		serial_copy_trim(serial_entry.dtb, sizeof(serial_entry.dtb), d);
		serial_copy_trim(serial_entry.cmdline, sizeof(serial_entry.cmdline), t);
		serial_boot_mode = 1;
		usb_cdc_write("booting serial target\r\n");
	}
}

static void serial_line_handler(const char *line)
{
	const char *p = serial_skip_ws(line);
	size_t n = serial_token_len(p);
	const char *args;

	if (!n)
		return;
	args = serial_skip_ws(p + n);

	if (serial_tok_eq(p, n, "help") || serial_tok_eq(p, n, "?")) {
		serial_help();
		return;
	}
	if (serial_tok_eq(p, n, "list") || serial_tok_eq(p, n, "entries")) {
		serial_list_entries();
		return;
	}
	if (serial_tok_eq(p, n, "show")) {
		serial_show_entry();
		return;
	}
	if (serial_tok_eq(p, n, "reset")) {
		memset(&serial_entry, 0, sizeof(serial_entry));
		usb_cdc_write("serial boot target cleared\r\n");
		return;
	}
	if (serial_tok_eq(p, n, "set")) {
		const char *f = args;
		size_t fn = serial_token_len(f);
		const char *v;

		if (!fn) {
			usb_cdc_write("error: set <field> <value>\r\n");
			return;
		}
		v = serial_skip_ws(f + fn);
		{
			char field[16];

			if (fn >= sizeof(field))
				fn = sizeof(field) - 1;
			memcpy(field, f, fn);
			field[fn] = '\0';
			serial_set_field(field, v);
		}
		return;
	}
	if (serial_tok_eq(p, n, "cmdline")) {
		serial_set_field("cmdline", args);
		return;
	}
	if (serial_tok_eq(p, n, "boot")) {
		serial_boot_args(args);
		return;
	}
	if (serial_tok_eq(p, n, "reboot")) {
		keys_reboot();
		for (;;)
			asm volatile("wfe");
	}
	if (serial_tok_eq(p, n, "poweroff")) {
		keys_poweroff();
		for (;;)
			asm volatile("wfe");
	}
	usb_cdc_write("error: unknown command (try help)\r\n");
}

void main(uint64_t dtb_addr)
{
	(void)dtb_addr;
	int rc;

	fb_orient = detect_fb_orient();
	fb_set_orient(fb_orient);
	ui_apply_layout();
	fb_fill_rows(0, FB_HEIGHT, COL_BG);

	rc = mmu_init();
	if (rc <= 0) {
		fb_print_goto(64, 64);
		fb_print_set_color(COL_ERR, COL_BG);
		fb_printf("mmu_init failed (%d)\n", rc);
		for (;;)
			asm volatile("wfe");
	}

	usb_cdc_init();
	usb_cdc_set_line_cb(serial_line_handler);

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
			fb_printf("rebooting... \n");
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
	ui_console_clip();
	fb_print_goto(log_x, log_y);
	if (!linux_ok) {
		fb_print_set_color(COL_ERR, COL_BG);
		fb_printf("%s\n", cfg_msg);
		fb_print_set_color(COL_MUTED, COL_BG);
	}
	if (ufs_ok)
		android_print_slot_os_versions();
	menu_loop(default_index());
}
