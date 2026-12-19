/* SPDX-License-Identifier: MIT */
/* Pure text helpers used by vtclipd. No I/O, fully unit tested. */
#ifndef VTCLIP_TEXT_H
#define VTCLIP_TEXT_H

#include <stdbool.h>
#include <stddef.h>

/* Sanitize untrusted clipboard text before it is drawn on the stage VT.
 *
 * Output is newly malloc'd, NUL-terminated UTF-8 (*out_len excludes NUL):
 *  - invalid / overlong / surrogate / > U+10FFFF UTF-8 sequences -> dropped
 *  - "\r\n" and lone "\r" -> "\n"
 *  - '\t' -> spaces up to the next multiple of 8 columns (column counted in
 *    codepoints since the last '\n'; good enough, the kernel does the same)
 *  - every other C0 control (U+0000..U+001F), DEL (U+007F) and C1 controls
 *    (U+0080..U+009F) -> dropped. This is the security boundary: nothing
 *    reaching the console can form an escape sequence.
 *  - U+2028 / U+2029 -> "\n"
 *  - bidi controls U+202A..U+202E, U+2066..U+2069 -> dropped
 *  - trailing spaces on every line -> dropped (the kernel strips them anyway)
 *  - result truncated to at most max_lines lines (lines separated by '\n';
 *    a trailing '\n' does not start a new counted line) and at most
 *    max_bytes bytes, never splitting a UTF-8 sequence.
 * Returns NULL on allocation failure. */
char *vtclip_sanitize(const char *in, size_t in_len, size_t max_lines,
		      size_t max_bytes, size_t *out_len);

/* Estimate how many screen rows `text` (already sanitized) occupies on a
 * console `cols` wide with autowrap. Conservative: every codepoint
 * >= U+1100 counts as 2 columns, everything else 1. An empty line is 1 row.
 * A trailing '\n' does not add a row. */
size_t vtclip_estimate_rows(const char *text, size_t len, size_t cols);

/* Truncate sanitized `text` in place so that vtclip_estimate_rows() <= rows.
 * Returns the new length. Never splits a UTF-8 sequence. */
size_t vtclip_fit_rows(char *text, size_t len, size_t cols, size_t rows);

/* Normalize a raw kernel selection buffer (what TIOCL_PASTESEL produced)
 * in place: "\r" -> "\n", and remove U+200B ZERO WIDTH SPACE when it
 * directly follows a codepoint >= U+1100 (the kernel stores a ZWSP in the
 * right half cell of double width glyphs). Returns new length. */
size_t vtclip_normalize_kernel(char *buf, size_t len);

/* Returns a malloc'd, NUL terminated copy of in[0..len) that is valid UTF-8:
 * NUL bytes dropped, invalid sequences replaced by U+FFFD, everything else
 * (including control characters) kept. NULL on allocation failure. */
char *vtclip_text_repair(const char *in, size_t len, size_t *out_len);

/* True if in[0..len) is entirely valid UTF-8. */
bool vtclip_utf8_valid(const char *in, size_t len);

/* Returns a malloc'd, NUL terminated UTF-8 copy of Latin-1 text. The kernel
 * stores the console selection one byte per cell when the foreground
 * keyboard is not in K_UNICODE mode. NULL on allocation failure. */
char *vtclip_latin1_to_utf8(const char *in, size_t len, size_t *out_len);

#endif
