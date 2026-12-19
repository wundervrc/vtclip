/* SPDX-License-Identifier: MIT */
#include "text.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Decode one UTF-8 sequence from s[0..len). Returns the number of bytes
 * consumed (>= 1). *cp is set to the codepoint, or to UINT32_MAX when the
 * bytes are invalid (in which case 1 byte is consumed so the caller resyncs).
 */
static size_t utf8_decode(const unsigned char *s, size_t len, uint32_t *cp)
{
	unsigned char c = s[0];
	size_t n, i;
	uint32_t v, min;

	if (c < 0x80) {
		*cp = c;
		return 1;
	}
	if (c >= 0xc2 && c <= 0xdf) {
		n = 2;
		v = c & 0x1f;
		min = 0x80;
	} else if (c >= 0xe0 && c <= 0xef) {
		n = 3;
		v = c & 0x0f;
		min = 0x800;
	} else if (c >= 0xf0 && c <= 0xf4) {
		n = 4;
		v = c & 0x07;
		min = 0x10000;
	} else {
		*cp = UINT32_MAX;
		return 1;
	}
	if (len < n) {
		*cp = UINT32_MAX;
		return 1;
	}
	for (i = 1; i < n; i++) {
		if ((s[i] & 0xc0) != 0x80) {
			*cp = UINT32_MAX;
			return 1;
		}
		v = (v << 6) | (s[i] & 0x3f);
	}
	if (v < min || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff)) {
		*cp = UINT32_MAX;
		return 1;
	}
	*cp = v;
	return n;
}

static size_t utf8_encode(uint32_t cp, char *out)
{
	if (cp < 0x80) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (char)(0xc0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3f));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = (char)(0xe0 | (cp >> 12));
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
		out[2] = (char)(0x80 | (cp & 0x3f));
		return 3;
	}
	out[0] = (char)(0xf0 | (cp >> 18));
	out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
	out[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
	out[3] = (char)(0x80 | (cp & 0x3f));
	return 4;
}

static int is_bidi_control(uint32_t cp)
{
	return (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069) ||
	       cp == 0x200e || cp == 0x200f || cp == 0x061c;
}

struct outbuf {
	char *p;
	size_t len;
	size_t cap;
	size_t line_start; /* offset of the first byte of the current line */
	size_t lines;      /* completed lines ('\n' emitted) */
	size_t max_lines;
	size_t max_bytes;
	int full;
};

/* Trim trailing spaces of the current (unterminated) line. */
static void trim_line(struct outbuf *o)
{
	while (o->len > o->line_start && o->p[o->len - 1] == ' ')
		o->len--;
}

static void emit_newline(struct outbuf *o)
{
	trim_line(o);
	if (o->full)
		return;
	if (o->lines + 1 >= o->max_lines) {
		/* The next line would exceed max_lines: stop here. */
		o->lines++;
		o->full = 1;
		return;
	}
	if (o->len + 1 > o->max_bytes) {
		o->full = 1;
		return;
	}
	o->p[o->len++] = '\n';
	o->lines++;
	o->line_start = o->len;
}

static void emit_cp(struct outbuf *o, uint32_t cp)
{
	char tmp[4];
	size_t n;

	if (o->full)
		return;
	n = utf8_encode(cp, tmp);
	if (o->len + n > o->max_bytes) {
		o->full = 1;
		return;
	}
	memcpy(o->p + o->len, tmp, n);
	o->len += n;
}

char *vtclip_sanitize(const char *in, size_t in_len, size_t max_lines,
		      size_t max_bytes, size_t *out_len)
{
	const unsigned char *s = (const unsigned char *)in;
	struct outbuf o;
	size_t i = 0, col = 0;
	size_t cap;

	*out_len = 0;
	/* Worst case growth: each input byte becomes at most 8 spaces (tab).
	 * Output is capped at max_bytes anyway, so allocate min of both. */
	cap = max_bytes;
	if (in_len <= (SIZE_MAX - 1) / 8 && in_len * 8 < cap)
		cap = in_len * 8;
	o.p = malloc(cap + 1);
	if (!o.p)
		return NULL;
	o.len = 0;
	o.cap = cap;
	o.line_start = 0;
	o.lines = 0;
	o.max_lines = max_lines;
	o.max_bytes = cap;
	o.full = (max_lines == 0 || max_bytes == 0);

	while (i < in_len && !o.full) {
		uint32_t cp;

		i += utf8_decode(s + i, in_len - i, &cp);
		if (cp == UINT32_MAX)
			continue;
		if (cp == '\r') {
			if (i < in_len && s[i] == '\n')
				i++;
			cp = '\n';
		}
		if (cp == '\n' || cp == 0x2028 || cp == 0x2029) {
			emit_newline(&o);
			col = 0;
			continue;
		}
		if (cp == '\t') {
			size_t next = (col / 8 + 1) * 8;

			while (col < next && !o.full) {
				emit_cp(&o, ' ');
				col++;
			}
			continue;
		}
		if (cp < 0x20 || cp == 0x7f || (cp >= 0x80 && cp <= 0x9f))
			continue;
		if (is_bidi_control(cp))
			continue;
		emit_cp(&o, cp);
		col++;
	}
	trim_line(&o);
	o.p[o.len] = '\0';
	*out_len = o.len;
	return o.p;
}

/* Walks text simulating console autowrap, returning the byte offset at which
 * the row budget would be exceeded (or len if it fits). *rows_out receives
 * the rows used by the accepted prefix.
 *
 * Model: `row` is the 1-based row the cursor is on, `x` the number of cells
 * used on it. A glyph of width w that does not fit in the remaining cells
 * wraps to the next row first (the console does the same for wide glyphs).
 * A trailing '\n' does not start a new row. */
static size_t walk_rows(const char *text, size_t len, size_t cols,
			size_t max_rows, size_t *rows_out)
{
	const unsigned char *s = (const unsigned char *)text;
	size_t i = 0, row = 1, x = 0;

	if (cols == 0)
		cols = 1;
	if (max_rows == 0) {
		*rows_out = 0;
		return 0;
	}
	while (i < len) {
		uint32_t cp;
		size_t n = utf8_decode(s + i, len - i, &cp);
		size_t w;

		if (cp == '\n') {
			if (i + n < len && row + 1 > max_rows)
				break;
			if (i + n < len) {
				row++;
				x = 0;
			}
			i += n;
			continue;
		}
		w = (cp != UINT32_MAX && cp >= 0x1100) ? 2 : 1;
		if (w > cols)
			w = cols;
		if (x + w > cols) {
			if (row + 1 > max_rows)
				break;
			row++;
			x = 0;
		}
		x += w;
		i += n;
	}
	*rows_out = row;
	return i;
}

size_t vtclip_estimate_rows(const char *text, size_t len, size_t cols)
{
	size_t rows;

	walk_rows(text, len, cols, SIZE_MAX / 2, &rows);
	return rows;
}

size_t vtclip_fit_rows(char *text, size_t len, size_t cols, size_t rows)
{
	size_t used;
	size_t cut;

	if (rows == 0) {
		if (len)
			text[0] = '\0';
		return 0;
	}
	cut = walk_rows(text, len, cols, rows, &used);
	if (cut < len) {
		/* Content was cut: drop newlines left dangling at the cut. */
		while (cut > 0 && text[cut - 1] == '\n')
			cut--;
		text[cut] = '\0';
		len = cut;
	}
	return len;
}

size_t vtclip_normalize_kernel(char *buf, size_t len)
{
	const unsigned char *s = (const unsigned char *)buf;
	size_t i = 0, o = 0;
	uint32_t prev = 0;

	while (i < len) {
		uint32_t cp;
		size_t n = utf8_decode(s + i, len - i, &cp);

		if (cp == 0x200b && prev >= 0x1100) {
			i += n;
			prev = 0; /* only one ZWSP per wide glyph */
			continue;
		}
		if (cp == '\r') {
			buf[o++] = '\n';
			i += n;
			prev = '\n';
			continue;
		}
		memmove(buf + o, buf + i, n);
		o += n;
		i += n;
		prev = cp == UINT32_MAX ? 0 : cp;
	}
	if (o < len)
		buf[o] = '\0';
	return o;
}

char *vtclip_text_repair(const char *in, size_t len, size_t *out_len)
{
	const unsigned char *s = (const unsigned char *)in;
	char *o;
	size_t k = 0;

	if (len > (SIZE_MAX - 1) / 3)
		return NULL;
	o = malloc(len * 3 + 1);
	if (!o)
		return NULL;
	for (size_t i = 0; i < len;) {
		uint32_t cp;
		size_t n = utf8_decode(s + i, len - i, &cp);

		if (cp == UINT32_MAX) {
			k += utf8_encode(0xfffd, o + k);
		} else if (cp != 0) {
			memcpy(o + k, s + i, n);
			k += n;
		}
		i += n;
	}
	o[k] = '\0';
	*out_len = k;
	return o;
}

bool vtclip_utf8_valid(const char *in, size_t len)
{
	const unsigned char *s = (const unsigned char *)in;

	for (size_t i = 0; i < len;) {
		uint32_t cp;

		i += utf8_decode(s + i, len - i, &cp);
		if (cp == UINT32_MAX)
			return false;
	}
	return true;
}

char *vtclip_latin1_to_utf8(const char *in, size_t len, size_t *out_len)
{
	const unsigned char *s = (const unsigned char *)in;
	char *o;
	size_t k = 0;

	if (len > (SIZE_MAX - 1) / 2)
		return NULL;
	o = malloc(len * 2 + 1);
	if (!o)
		return NULL;
	for (size_t i = 0; i < len; i++)
		k += utf8_encode(s[i], o + k);
	o[k] = '\0';
	*out_len = k;
	return o;
}
