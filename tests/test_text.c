/* SPDX-License-Identifier: MIT */
#include "text.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                          \
	do {                                                                 \
		if (!(cond)) {                                               \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, \
				__LINE__, #cond);                            \
			failures++;                                          \
		}                                                            \
	} while (0)

static void san_eq(int line, const char *in, size_t in_len, size_t max_lines,
		   size_t max_bytes, const char *want)
{
	size_t n;
	char *out = vtclip_sanitize(in, in_len, max_lines, max_bytes, &n);

	if (!out || n != strlen(want) || memcmp(out, want, n) != 0 ||
	    out[n] != '\0') {
		fprintf(stderr, "%s:%d: sanitize mismatch\n  want: \"%s\"\n  got:  \"%s\"\n",
			__FILE__, line, want, out ? out : "(null)");
		failures++;
	}
	free(out);
}

#define SAN(in, want) san_eq(__LINE__, in, sizeof(in) - 1, 1000, 1 << 20, want)
#define SANL(in, ml, mb, want) san_eq(__LINE__, in, sizeof(in) - 1, ml, mb, want)

/* Returns 1 if s[0..n) is valid UTF-8 containing no control characters
 * except '\n', no DEL and no C1 controls. */
static int is_clean(const char *s, size_t n)
{
	const unsigned char *p = (const unsigned char *)s;
	size_t i = 0;

	while (i < n) {
		unsigned char c = p[i];
		uint32_t cp;
		size_t k, len;

		if (c < 0x80) {
			if ((c < 0x20 && c != '\n') || c == 0x7f)
				return 0;
			i++;
			continue;
		}
		if (c >= 0xc2 && c <= 0xdf) {
			len = 2;
			cp = c & 0x1f;
		} else if (c >= 0xe0 && c <= 0xef) {
			len = 3;
			cp = c & 0x0f;
		} else if (c >= 0xf0 && c <= 0xf4) {
			len = 4;
			cp = c & 0x07;
		} else {
			return 0;
		}
		if (i + len > n)
			return 0;
		for (k = 1; k < len; k++) {
			if ((p[i + k] & 0xc0) != 0x80)
				return 0;
			cp = (cp << 6) | (p[i + k] & 0x3f);
		}
		if ((len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
		    cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) ||
		    (cp >= 0x80 && cp <= 0x9f) || cp == 0x202e)
			return 0;
		i += len;
	}
	return 1;
}

static void test_sanitize(void)
{
	SAN("hello", "hello");
	SAN("", "");
	SAN("a\r\nb\rc\n", "a\nb\nc\n");
	SAN("x\x1b[2Jy", "x[2Jy");
	SAN("x\x1b]0;pwn\x07y", "x]0;pwny");
	SAN("a\xc2\x9b" "31mb", "a31mb");      /* C1 CSI U+009B */
	SAN("a\x9b" "b", "ab");                /* raw 0x9b byte (invalid UTF-8) */
	SAN("a\xc0\xaf" "b", "ab");            /* overlong '/' */
	SAN("a\xe0\x80\xaf" "b", "ab");        /* overlong 3 byte */
	SAN("a\xed\xa0\x80" "b", "ab");        /* surrogate */
	SAN("a\xf4\x90\x80\x80" "b", "ab");    /* > U+10FFFF */
	SAN("a\xe6\x97" "b", "ab");            /* truncated */
	SAN("a\x7f" "b", "ab");
	SAN("tab\there", "tab     here");
	SAN("\tx", "        x");
	SAN("12345678\tx", "12345678        x");
	SAN("trail   \nx\t\n", "trail\nx\n");
	SAN("l1\xe2\x80\xa8l2\xe2\x80\xa9l3", "l1\nl2\nl3");
	SAN("evil\xe2\x80\xae" "txt.exe", "eviltxt.exe");
	SAN("\xe2\x81\xa6x\xe2\x81\xa9", "x");
	SAN("日本語 🎉 ünï", "日本語 🎉 ünï");
	{
		const char in[] = "a\0b";

		san_eq(__LINE__, in, 3, 10, 100, "ab");
	}
	/* truncation */
	SANL("a\nb\nc\nd", 2, 100, "a\nb");
	SANL("a\nb\n", 5, 100, "a\nb\n");
	SANL("abcdef", 10, 3, "abc");
	SANL("日本", 10, 4, "日");      /* never split a sequence */
	SANL("日本", 10, 2, "");
	SANL("abc", 0, 100, "");
	SANL("abc", 5, 0, "");
}

static void test_fuzz(void)
{
	size_t n = 1 << 20, i, out_n;
	char *buf = malloc(n);
	char *out;
	uint32_t x = 12345;

	CHECK(buf != NULL);
	if (!buf)
		return;
	for (int round = 0; round < 8; round++) {
		for (i = 0; i < n; i++) {
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			buf[i] = (char)(x & 0xff);
		}
		out = vtclip_sanitize(buf, n, 70, 64 * 1024, &out_n);
		CHECK(out != NULL);
		if (!out)
			break;
		CHECK(out_n <= 64 * 1024);
		CHECK(strlen(out) == out_n);
		CHECK(is_clean(out, out_n));
		CHECK(vtclip_estimate_rows(out, out_n, 1) >= 1 || out_n == 0);
		out_n = vtclip_fit_rows(out, out_n, 80, 25);
		CHECK(vtclip_estimate_rows(out, out_n, 80) <= 25);
		CHECK(is_clean(out, out_n));
		free(out);
	}
	free(buf);
}

static void test_rows(void)
{
	CHECK(vtclip_estimate_rows("", 0, 80) == 1);
	CHECK(vtclip_estimate_rows("a", 1, 80) == 1);
	CHECK(vtclip_estimate_rows("a\n", 2, 80) == 1);
	CHECK(vtclip_estimate_rows("a\n\nb", 4, 80) == 3);
	CHECK(vtclip_estimate_rows("abcd", 4, 4) == 1);
	CHECK(vtclip_estimate_rows("abcde", 5, 4) == 2);
	CHECK(vtclip_estimate_rows("日本", 6, 4) == 1);
	CHECK(vtclip_estimate_rows("日本x", 7, 4) == 2);
	CHECK(vtclip_estimate_rows("abc", 3, 0) == 3);

	{
		char t[] = "aaaa\nbbbb\ncccc";
		size_t n = vtclip_fit_rows(t, strlen(t), 4, 2);

		CHECK(n == 9);
		CHECK(strcmp(t, "aaaa\nbbbb") == 0);
	}
	{
		char t[] = "abcdefghij";
		size_t n = vtclip_fit_rows(t, strlen(t), 4, 2);

		CHECK(n == 8);
		CHECK(strcmp(t, "abcdefgh") == 0);
	}
	{
		/* 3 columns: each wide glyph wraps early, one per row */
		char t[] = "日本語";
		size_t n = vtclip_fit_rows(t, strlen(t), 3, 2);

		CHECK(n == 6);
		CHECK(strcmp(t, "日本") == 0);
		CHECK(vtclip_estimate_rows("日本語", 9, 3) == 3);
	}
	{
		char t[] = "a\n\n\n\nb";
		size_t n = vtclip_fit_rows(t, strlen(t), 80, 3);

		CHECK(vtclip_estimate_rows(t, n, 80) <= 3);
		CHECK(strcmp(t, "a") == 0); /* dangling newlines dropped at cut */
	}
	{
		char t[] = "fits";
		CHECK(vtclip_fit_rows(t, 4, 80, 1) == 4);
		CHECK(vtclip_fit_rows(t, 4, 80, 0) == 0);
	}
}

static void norm_eq(int line, const char *in, const char *want)
{
	char buf[256];
	size_t n = strlen(in);

	memcpy(buf, in, n + 1);
	n = vtclip_normalize_kernel(buf, n);
	if (n != strlen(want) || memcmp(buf, want, n) != 0) {
		fprintf(stderr, "%s:%d: normalize mismatch want \"%s\" got \"%.*s\"\n",
			__FILE__, line, want, (int)n, buf);
		failures++;
	}
}

static void test_normalize(void)
{
	norm_eq(__LINE__, "日\xe2\x80\x8b本\xe2\x80\x8b", "日本");
	norm_eq(__LINE__, "a\xe2\x80\x8b" "b", "a\xe2\x80\x8b" "b");
	norm_eq(__LINE__, "x\ry\r", "x\ny\n");
	norm_eq(__LINE__, "🎉\xe2\x80\x8b end", "🎉 end");
	norm_eq(__LINE__, "日\xe2\x80\x8b\xe2\x80\x8b", "日\xe2\x80\x8b");
	norm_eq(__LINE__, "", "");
}

static void repair_eq(int line, const char *in, size_t len, const char *want)
{
	size_t n;
	char *out = vtclip_text_repair(in, len, &n);

	if (!out || n != strlen(want) || memcmp(out, want, n) != 0 ||
	    out[n] != '\0') {
		fprintf(stderr, "%s:%d: repair mismatch\n", __FILE__, line);
		failures++;
	}
	free(out);
}

#define REP(in, want) repair_eq(__LINE__, in, sizeof(in) - 1, want)

static void test_repair(void)
{
	REP("plain", "plain");
	REP("a\0b", "ab");
	REP("tab\tesc\x1b[1m\r\n", "tab\tesc\x1b[1m\r\n");
	REP("x\xff\xfey", "x\xef\xbf\xbd\xef\xbf\xbdy");
	REP("\xed\xa0\x80", "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd");
	REP("日本\xe6", "日本\xef\xbf\xbd");
	REP("", "");
}

static void test_latin1(void)
{
	size_t n;
	char *u;

	CHECK(vtclip_utf8_valid("caf\xc3\xa9 \xe6\x97\xa5", 9));
	CHECK(!vtclip_utf8_valid("caf\xe9", 4));
	CHECK(!vtclip_utf8_valid("\xc3", 1));
	u = vtclip_latin1_to_utf8("caf\xe9 \xff!", 7, &n);
	CHECK(u && n == 9 && memcmp(u, "caf\xc3\xa9 \xc3\xbf!", 9) == 0);
	free(u);
}

int main(void)
{
	test_repair();
	test_latin1();
	test_sanitize();
	test_rows();
	test_normalize();
	test_fuzz();
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	puts("test_text: all tests passed");
	return 0;
}
