#include <stddef.h>
#include <stdint.h>

/*
 * Memory in teto is Normal-NC, so byte loops are slow. Copy 32 bytes at a
 * time once the source is aligned; the store may be unaligned because
 * mmu_init clears SCTLR.A.
 * Without -fno-tree-loop-distribute-patterns GCC would turn these loops back
 * into a memcpy call (recursion).
 */
typedef uint64_t __attribute__((may_alias)) u64a;
typedef uint64_t __attribute__((may_alias, aligned(1))) u64u;

void *memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;

	if (n >= 16) {
		while ((uintptr_t)s & 7) {
			*d++ = *s++;
			n--;
		}
		while (n >= 32) {
			uint64_t a = ((const u64a *)s)[0];
			uint64_t b = ((const u64a *)s)[1];
			uint64_t c = ((const u64a *)s)[2];
			uint64_t e = ((const u64a *)s)[3];
			((u64u *)d)[0] = a;
			((u64u *)d)[1] = b;
			((u64u *)d)[2] = c;
			((u64u *)d)[3] = e;
			s += 32;
			d += 32;
			n -= 32;
		}
		while (n >= 8) {
			*(u64u *)d = *(const u64a *)s;
			s += 8;
			d += 8;
			n -= 8;
		}
	}
	while (n--)
		*d++ = *s++;
	return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;

	if (d == s || !n)
		return dst;
	if (d < s || d >= s + n)
		return memcpy(dst, src, n);

	/* d > s, overlap: copy from the end */
	d += n;
	s += n;
	while (n && ((uintptr_t)s & 7)) {
		*--d = *--s;
		n--;
	}
	while (n >= 8) {
		s -= 8;
		d -= 8;
		*(u64u *)d = *(const u64a *)s;
		n -= 8;
	}
	while (n--)
		*--d = *--s;
	return dst;
}

void *memset(void *s, int c, size_t n)
{
	uint8_t *p = s;
	uint64_t v = (uint8_t)c * 0x0101010101010101ULL;

	while (n && ((uintptr_t)p & 7)) {
		*p++ = (uint8_t)c;
		n--;
	}
	while (n >= 8) {
		*(u64a *)p = v;
		p += 8;
		n -= 8;
	}
	while (n--)
		*p++ = (uint8_t)c;
	return s;
}

int memcmp(const void *a, const void *b, size_t n)
{
	const uint8_t *x = a, *y = b;
	while (n--) {
		if (*x != *y)
			return (int)*x - (int)*y;
		x++;
		y++;
	}
	return 0;
}

char *strcpy(char *dst, const char *src)
{
	char *d = dst;

	while ((*d++ = *src++))
		;
	return dst;
}

size_t strlen(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

int strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
	while (n && *a && *a == *b) {
		a++;
		b++;
		n--;
	}
	if (!n)
		return 0;
	return (unsigned char)*a - (unsigned char)*b;
}

size_t strnlen(const char *s, size_t maxlen)
{
	size_t n = 0;
	while (n < maxlen && s[n])
		n++;
	return n;
}

void *memchr(const void *s, int c, size_t n)
{
	const uint8_t *p = s;
	uint8_t ch = (uint8_t)c;
	while (n--) {
		if (*p == ch)
			return (void *)(uintptr_t)p;
		p++;
	}
	return 0;
}

char *strchr(const char *s, int c)
{
	char ch = (char)c;
	while (*s) {
		if (*s == ch)
			return (char *)(uintptr_t)s;
		s++;
	}
	return ch == 0 ? (char *)(uintptr_t)s : 0;
}

char *strrchr(const char *s, int c)
{
	char ch = (char)c;
	const char *last = 0;
	while (*s) {
		if (*s == ch)
			last = s;
		s++;
	}
	if (ch == 0)
		return (char *)(uintptr_t)s;
	return (char *)(uintptr_t)last;
}

unsigned long strtoul(const char *nptr, char **endptr, int base)
{
	unsigned long v = 0;
	const char *p = nptr;

	if (base == 0)
		base = 10;
	while (*p == ' ' || *p == '\t')
		p++;
	while (*p) {
		int d;
		if (*p >= '0' && *p <= '9')
			d = *p - '0';
		else if (*p >= 'a' && *p <= 'z')
			d = *p - 'a' + 10;
		else if (*p >= 'A' && *p <= 'Z')
			d = *p - 'A' + 10;
		else
			break;
		if (d >= base)
			break;
		v = v * (unsigned long)base + (unsigned long)d;
		p++;
	}
	if (endptr)
		*endptr = (char *)(uintptr_t)p;
	return v;
}
