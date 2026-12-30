#include "font_ter232n.h"
#include "minilibc.h"
#include "usb_cdc.h"

static int ui_orient;

void fb_set_orient(int orient)
{
	if (orient < 0 || orient > 3)
		orient = 2;
	ui_orient = orient;
}

int fb_ui_width(void)
{
	return (ui_orient == 1 || ui_orient == 3) ? FB_HEIGHT : FB_WIDTH;
}

int fb_ui_height(void)
{
	return (ui_orient == 1 || ui_orient == 3) ? FB_WIDTH : FB_HEIGHT;
}

static void fb_map(int lx, int ly, int *px, int *py)
{
	switch (ui_orient) {
	case 0:
		/* Logo at the top: the panel is held upside down relative to the UI. */
		*px = (FB_WIDTH - 1) - lx;
		*py = (FB_HEIGHT - 1) - ly;
		break;
	case 1:
		*px = ly;
		*py = (FB_HEIGHT - 1) - lx;
		break;
	case 3:
		*px = (FB_WIDTH - 1) - ly;
		*py = lx;
		break;
	default:
		/* 2: logo at the bottom, portrait upright. */
		*px = lx;
		*py = ly;
		break;
	}
}

static void fb_plot(int lx, int ly, uint32_t color)
{
	volatile uint32_t *fb = (volatile uint32_t *)FB_ADDR;
	int px, py;

	if ((unsigned)lx >= (unsigned)fb_ui_width() ||
	    (unsigned)ly >= (unsigned)fb_ui_height())
		return;
	fb_map(lx, ly, &px, &py);
	if ((unsigned)px >= FB_WIDTH || (unsigned)py >= FB_HEIGHT)
		return;
	fb[(unsigned)py * FB_STRIDE + (unsigned)px] = color;
}

static int glyph_for(uint32_t cp)
{
	if (cp < 256)
		return font_page00[cp] == 0xFF ? -1 : font_page00[cp];

	unsigned lo = 0;
	unsigned hi = font_map_len;
	while (lo < hi) {
		unsigned mid = (lo + hi) / 2;
		if (font_map[mid].cp < cp)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < font_map_len && font_map[lo].cp == cp)
		return font_map[lo].glyph;
	return -1;
}

static int utf8_next(const char *s, uint32_t *cp)
{
	const uint8_t *p = (const uint8_t *)s;

	if (p[0] < 0x80) {
		*cp = p[0];
		return 1;
	}
	if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
		return 2;
	}
	if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x0F) << 12) |
		      ((uint32_t)(p[1] & 0x3F) << 6) |
		      (p[2] & 0x3F);
		return 3;
	}
	if ((p[0] & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 &&
	    (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x07) << 18) |
		      ((uint32_t)(p[1] & 0x3F) << 12) |
		      ((uint32_t)(p[2] & 0x3F) << 6) |
		      (p[3] & 0x3F);
		return 4;
	}
	*cp = '?';
	return 1;
}

void fb_putc(int x, int y, int scale, uint32_t cp, uint32_t fg, uint32_t bg)
{
	if (scale < 1)
		scale = 1;

	int gi = glyph_for(cp);
	if (gi < 0)
		gi = glyph_for('?');
	if (gi < 0)
		return;

	const uint8_t *g = font_ter232n[gi];
	uint32_t *fb = (uint32_t *)FB_ADDR;
	int uw = fb_ui_width();
	int uh = fb_ui_height();

	/* Scale 1 on a fully visible cell: write contiguous physical spans. */
	if (scale == 1 && x >= 0 && y >= 0 &&
	    x + FONT_W <= uw && y + FONT_H <= uh) {
		if (ui_orient == 1) {
			for (int col = 0; col < FONT_W; col++) {
				uint32_t *dst = fb +
					(unsigned)(FB_HEIGHT - 1 - (x + col)) * FB_STRIDE +
					(unsigned)y;

				for (int row = 0; row < FONT_H; row++) {
					unsigned bits = ((unsigned)g[row * 2] << 8) | g[row * 2 + 1];

					dst[row] = (bits & (0x8000u >> col)) ? fg : bg;
				}
			}
			return;
		}
		if (ui_orient == 3) {
			for (int col = 0; col < FONT_W; col++) {
				uint32_t *dst = fb + (unsigned)(x + col) * FB_STRIDE;

				for (int row = 0; row < FONT_H; row++) {
					unsigned bits = ((unsigned)g[row * 2] << 8) | g[row * 2 + 1];

					dst[FB_WIDTH - 1 - (y + row)] =
						(bits & (0x8000u >> col)) ? fg : bg;
				}
			}
			return;
		}
		if (ui_orient == 0) {
			for (int row = 0; row < FONT_H; row++) {
				unsigned bits = ((unsigned)g[row * 2] << 8) | g[row * 2 + 1];
				uint32_t *dst = fb +
					(unsigned)(FB_HEIGHT - 1 - (y + row)) * FB_STRIDE;

				for (int col = 0; col < FONT_W; col++)
					dst[FB_WIDTH - 1 - (x + col)] =
						(bits & (0x8000u >> col)) ? fg : bg;
			}
			return;
		}
	}

	for (int row = 0; row < FONT_H; row++) {
		unsigned bits = ((unsigned)g[row * 2] << 8) | g[row * 2 + 1];
		for (int col = 0; col < FONT_W; col++) {
			uint32_t color = (bits & (0x8000u >> col)) ? fg : bg;
			int x0 = x + col * scale;
			int y0 = y + row * scale;

			for (int dy = 0; dy < scale; dy++) {
				int ly = y0 + dy;

				if ((unsigned)ly >= (unsigned)uh)
					continue;
				for (int dx = 0; dx < scale; dx++) {
					int lx = x0 + dx;
					int px, py;

					if ((unsigned)lx >= (unsigned)uw)
						continue;
					if (ui_orient == 2) {
						fb[(unsigned)ly * FB_STRIDE + (unsigned)lx] = color;
						continue;
					}
					fb_map(lx, ly, &px, &py);
					fb[(unsigned)py * FB_STRIDE + (unsigned)px] = color;
				}
			}
		}
	}
}

void fb_puts(int x, int y, int scale, const char *utf8, uint32_t fg, uint32_t bg)
{
	if (scale < 1)
		scale = 1;

	int x0 = x;
	const char *s = utf8;
	while (*s) {
		if (*s == '\n') {
			x = x0;
			y += FONT_H * scale;
			s++;
			continue;
		}
		uint32_t cp;
		s += utf8_next(s, &cp);
		fb_putc(x, y, scale, cp, fg, bg);
		x += FONT_W * scale;
	}
}

/* ---- console cursor ---- */

static int print_x;
static int print_y;
static int print_top;
static int print_left;
static int print_right;
static int print_bottom;
static uint32_t print_fg = FB_COLOR_RED;
static uint32_t print_bg = FB_COLOR_BLACK;
static const int print_scale = 1;
static const int cell_w = FONT_W; /* scale 1 */
static const int cell_h = FONT_H;

/* 32-byte stores: FB is Normal-NC, so a pixel loop is the slow path. */
static void fb_fill_pixels(uint32_t *dst, unsigned n, uint32_t color)
{
	uint64_t pair = ((uint64_t)color << 32) | color;
	uint64_t *d64;

	while (n && ((uintptr_t)dst & 7u)) {
		*dst++ = color;
		n--;
	}
	d64 = (uint64_t *)dst;
	while (n >= 8) {
		d64[0] = pair;
		d64[1] = pair;
		d64[2] = pair;
		d64[3] = pair;
		d64 += 4;
		n -= 8;
	}
	dst = (uint32_t *)d64;
	while (n--)
		*dst++ = color;
}

static void fb_scroll(int rows, uint32_t bg)
{
	uint32_t *fb = (uint32_t *)FB_ADDR;
	int top = print_top;
	int bot = print_bottom;
	int left = print_left;
	int right = print_right;
	int ly, py, n, move;

	if (top < 0)
		top = 0;
	if (bot > fb_ui_height())
		bot = fb_ui_height();
	if (bot <= top || rows <= 0 || rows >= bot - top)
		return;
	if (left < 0)
		left = 0;
	if (right > fb_ui_width())
		right = fb_ui_width();
	if (right <= left)
		return;
	n = right - left;
	move = bot - top - rows;

	if (ui_orient == 2) {
		for (ly = top; ly < top + move; ly++)
			memmove(fb + (unsigned)ly * FB_STRIDE + (unsigned)left,
				fb + (unsigned)(ly + rows) * FB_STRIDE + (unsigned)left,
				(unsigned)n * 4u);
		for (ly = top + move; ly < bot; ly++)
			fb_fill_pixels(fb + (unsigned)ly * FB_STRIDE + (unsigned)left,
				       (unsigned)n, bg);
	} else if (ui_orient == 0) {
		int px = FB_WIDTH - right;

		/* Logical rows are separate physical rows, so a direct copy is safe. */
		for (ly = top; ly < top + move; ly++) {
			int src_py = (FB_HEIGHT - 1) - (ly + rows);
			int dst_py = (FB_HEIGHT - 1) - ly;

			memcpy(fb + (unsigned)dst_py * FB_STRIDE + (unsigned)px,
			       fb + (unsigned)src_py * FB_STRIDE + (unsigned)px,
			       (unsigned)n * 4u);
		}
		for (ly = top + move; ly < bot; ly++) {
			int dst_py = (FB_HEIGHT - 1) - ly;

			fb_fill_pixels(fb + (unsigned)dst_py * FB_STRIDE + (unsigned)px,
				       (unsigned)n, bg);
		}
	} else if (ui_orient == 1) {
		/*
		 * Logical y is physical x, so a console scroll is a horizontal
		 * shift of each physical row covered by the clip.
		 */
		for (py = FB_HEIGHT - right; py < FB_HEIGHT - left; py++) {
			uint32_t *row = fb + (unsigned)py * FB_STRIDE;

			memmove(row + top, row + top + rows, (unsigned)move * 4u);
			fb_fill_pixels(row + top + move, (unsigned)rows, bg);
		}
	} else {
		for (py = left; py < right; py++) {
			uint32_t *row = fb + (unsigned)py * FB_STRIDE;

			memmove(row + (FB_WIDTH - (bot - rows)),
				row + (FB_WIDTH - bot), (unsigned)move * 4u);
			fb_fill_pixels(row + (FB_WIDTH - bot), (unsigned)rows, bg);
		}
	}
	asm volatile("dsb sy" ::: "memory");
}

void fb_fill_rows(int y0, int y1, uint32_t color)
{
	uint32_t *fb = (uint32_t *)FB_ADDR;

	if (y0 < 0)
		y0 = 0;
	if (y1 > FB_HEIGHT)
		y1 = FB_HEIGHT;
	if (y0 >= y1)
		return;
	fb_fill_pixels(fb + (unsigned)y0 * FB_STRIDE,
		       (unsigned)(y1 - y0) * FB_STRIDE, color);
	asm volatile("dsb sy" ::: "memory");
}

int fb_text_width(const char *utf8, int scale)
{
	int count = 0;

	if (scale < 1)
		scale = 1;
	while (*utf8 && *utf8 != '\n') {
		uint32_t cp;
		utf8 += utf8_next(utf8, &cp);
		count++;
	}
	return count * FONT_W * scale;
}

void fb_fill_rect(int x, int y, int w, int h, uint32_t color)
{
	uint32_t *fb = (uint32_t *)FB_ADDR;
	int x0 = x < 0 ? 0 : x;
	int y0 = y < 0 ? 0 : y;
	int x1 = x + w > fb_ui_width() ? fb_ui_width() : x + w;
	int y1 = y + h > fb_ui_height() ? fb_ui_height() : y + h;

	if (x0 >= x1 || y0 >= y1)
		return;

	if (ui_orient == 2) {
		for (int py = y0; py < y1; py++)
			fb_fill_pixels(fb + (unsigned)py * FB_STRIDE + (unsigned)x0,
				       (unsigned)(x1 - x0), color);
	} else if (ui_orient == 0) {
		int px = FB_WIDTH - x1;
		int pw = x1 - x0;

		for (int ly = y0; ly < y1; ly++) {
			int py = (FB_HEIGHT - 1) - ly;

			fb_fill_pixels(fb + (unsigned)py * FB_STRIDE + (unsigned)px,
				       (unsigned)pw, color);
		}
	} else if (ui_orient == 1) {
		for (int py = FB_HEIGHT - x1; py < FB_HEIGHT - x0; py++)
			fb_fill_pixels(fb + (unsigned)py * FB_STRIDE + (unsigned)y0,
				       (unsigned)(y1 - y0), color);
	} else {
		for (int py = x0; py < x1; py++)
			fb_fill_pixels(fb + (unsigned)py * FB_STRIDE +
					       (unsigned)(FB_WIDTH - y1),
				       (unsigned)(y1 - y0), color);
	}
	asm volatile("dsb sy" ::: "memory");
}

void fb_draw_rect(int x, int y, int w, int h, int thickness, uint32_t color)
{
	if (thickness < 1 || w <= 0 || h <= 0)
		return;
	fb_fill_rect(x, y, w, thickness, color);
	fb_fill_rect(x, y + h - thickness, w, thickness, color);
	fb_fill_rect(x, y + thickness, thickness, h - 2 * thickness, color);
	fb_fill_rect(x + w - thickness, y + thickness, thickness, h - 2 * thickness, color);
}

static uint32_t rgb565_to_xrgb8888(uint16_t c)
{
	uint32_t r = (c >> 11) & 0x1fu;
	uint32_t g = (c >> 5) & 0x3fu;
	uint32_t b = c & 0x1fu;

	r = (r << 3) | (r >> 2);
	g = (g << 2) | (g >> 4);
	b = (b << 3) | (b >> 2);
	return 0xFF000000u | (r << 16) | (g << 8) | b;
}

void fb_draw_rle565(int x, int y, int w, int h, int scale,
		    const uint16_t *rle, unsigned pairs)
{
	int sx = 0, sy = 0;

	if (scale < 1)
		scale = 1;

	for (unsigned i = 0; i < pairs && sy < h; i++) {
		unsigned cnt = rle[i * 2u];
		uint16_t raw = rle[i * 2u + 1u];

		if (raw == 0) {
			/* Pure black: skip since screen is already cleared to black. */
			unsigned pos = (unsigned)sy * (unsigned)w + (unsigned)sx + cnt;
			sy = (int)(pos / (unsigned)w);
			sx = (int)(pos % (unsigned)w);
			continue;
		}

		uint32_t argb = rgb565_to_xrgb8888(raw);
		while (cnt-- && sy < h) {
			int dx0 = x + sx * scale;
			int dy0 = y + sy * scale;
			for (int dy = 0; dy < scale; dy++) {
				for (int dx = 0; dx < scale; dx++)
					fb_plot(dx0 + dx, dy0 + dy, argb);
			}
			if (++sx == w) {
				sx = 0;
				sy++;
			}
		}
	}
	asm volatile("dsb sy" ::: "memory");
}

void fb_print_set_clip(int x, int y, int w, int h)
{
	print_left = x;
	print_top = y;
	print_right = x + w;
	print_bottom = y + h;
	if (print_right > fb_ui_width())
		print_right = fb_ui_width();
	if (print_bottom > fb_ui_height())
		print_bottom = fb_ui_height();
}

void fb_print_goto(int x, int y)
{
	print_left = x;
	print_x = x;
	print_y = y;
	print_top = y;
	if (print_right <= print_left)
		print_right = fb_ui_width();
	if (print_bottom <= print_top)
		print_bottom = fb_ui_height();
}

int fb_print_y(void)
{
	return print_y;
}

void fb_print_set_color(uint32_t fg, uint32_t bg)
{
	print_fg = fg;
	print_bg = bg;
}

void fb_print(const char *str)
{
	usb_cdc_log_write(str);
	while (*str) {
		if (*str == '\n') {
			print_y += cell_h;
			print_x = print_left;
			str++;
		} else {
			uint32_t cp;
			int n = utf8_next(str, &cp);
			fb_putc(print_x, print_y, print_scale, cp, print_fg, print_bg);
			print_x += cell_w;
			str += n;

			if (print_x + cell_w > print_right) {
				print_x = print_left;
				print_y += cell_h;
			}
		}

		if (print_y + cell_h > print_bottom) {
			fb_scroll(cell_h, print_bg);
			print_y -= cell_h;
			if (print_y < print_top)
				print_y = print_top;
		}
	}
	asm volatile("dsb sy" ::: "memory");
}

/* Minimal freestanding formatter -> fb_print. Supports %s %c %d %u %x %X %p %%. */
static void append_char(char *buf, unsigned *pos, unsigned cap, char c)
{
	if (*pos + 1 < cap)
		buf[(*pos)++] = c;
}

static void append_str(char *buf, unsigned *pos, unsigned cap, const char *s)
{
	if (!s)
		s = "(null)";
	while (*s)
		append_char(buf, pos, cap, *s++);
}

static void append_uint(char *buf, unsigned *pos, unsigned cap,
			uint64_t v, unsigned base, int upper, int width, char pad)
{
	char tmp[32];
	const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	int n = 0;

	if (base < 2 || base > 16)
		base = 10;

	do {
		tmp[n++] = digits[v % base];
		v /= base;
	} while (v && n < (int)sizeof(tmp));

	while (n < width)
		tmp[n++] = pad;

	while (n > 0)
		append_char(buf, pos, cap, tmp[--n]);
}

static void append_int(char *buf, unsigned *pos, unsigned cap, int64_t v,
		       int width, char pad)
{
	if (v < 0) {
		append_char(buf, pos, cap, '-');
		if (width > 0)
			width--;
		append_uint(buf, pos, cap, (uint64_t)(-v), 10, 0, width, pad);
	} else {
		append_uint(buf, pos, cap, (uint64_t)v, 10, 0, width, pad);
	}
}

void vformat(char *buf, unsigned cap, const char *fmt, va_list ap)
{
	unsigned pos = 0;

	while (*fmt && pos + 1 < cap) {
		if (*fmt != '%') {
			append_char(buf, &pos, cap, *fmt++);
			continue;
		}
		fmt++;

		char pad = ' ';
		int left = 0;
		int width = 0;
		int prec = -1;
		if (*fmt == '-') {
			left = 1;
			fmt++;
		}
		if (*fmt == '0') {
			pad = '0';
			fmt++;
		}
		while (*fmt >= '0' && *fmt <= '9') {
			width = width * 10 + (*fmt - '0');
			fmt++;
		}
		if (*fmt == '.') {
			fmt++;
			prec = 0;
			while (*fmt >= '0' && *fmt <= '9') {
				prec = prec * 10 + (*fmt - '0');
				fmt++;
			}
		}

		switch (*fmt++) {
		case '%':
			append_char(buf, &pos, cap, '%');
			break;
		case 'c':
			append_char(buf, &pos, cap, (char)va_arg(ap, int));
			break;
		case 's': {
			const char *s = va_arg(ap, const char *);
			int len = 0;
			if (!s)
				s = "(null)";
			while (s[len] && (prec < 0 || len < prec))
				len++;
			if (!left) {
				while (len < width) {
					append_char(buf, &pos, cap, ' ');
					width--;
				}
			}
			for (int i = 0; i < len; i++)
				append_char(buf, &pos, cap, s[i]);
			if (left) {
				while (len < width) {
					append_char(buf, &pos, cap, ' ');
					width--;
				}
			}
			break;
		}
		case 'd':
		case 'i':
			append_int(buf, &pos, cap, va_arg(ap, int), width, pad);
			break;
		case 'u':
			append_uint(buf, &pos, cap, va_arg(ap, unsigned), 10, 0, width, pad);
			break;
		case 'x':
			append_uint(buf, &pos, cap, va_arg(ap, unsigned), 16, 0, width, pad);
			break;
		case 'X':
			append_uint(buf, &pos, cap, va_arg(ap, unsigned), 16, 1, width, pad);
			break;
		case 'p': {
			uintptr_t p = (uintptr_t)va_arg(ap, void *);
			append_str(buf, &pos, cap, "0x");
			append_uint(buf, &pos, cap, p, 16, 0, width ? width : (int)(sizeof(p) * 2), '0');
			break;
		}
		case 'l': {
			/* %ld / %lu / %lx */
			char n = *fmt++;
			if (n == 'd' || n == 'i')
				append_int(buf, &pos, cap, va_arg(ap, long), width, pad);
			else if (n == 'u')
				append_uint(buf, &pos, cap, va_arg(ap, unsigned long), 10, 0, width, pad);
			else if (n == 'x')
				append_uint(buf, &pos, cap, va_arg(ap, unsigned long), 16, 0, width, pad);
			else if (n == 'X')
				append_uint(buf, &pos, cap, va_arg(ap, unsigned long), 16, 1, width, pad);
			else
				append_char(buf, &pos, cap, '?');
			break;
		}
		case 0:
			fmt--;
			break;
		default:
			append_char(buf, &pos, cap, '?');
			break;
		}
	}
	buf[pos] = 0;
}

void fb_printf(const char *fmt, ...)
{
	char buf[256];
	va_list ap;

	va_start(ap, fmt);
	vformat(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	fb_print(buf);
}
