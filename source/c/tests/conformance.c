// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

// Conformance-corpus runner for the C binding. Same corpus every shipped binding
// must pass; column meanings live in project/conformance/README.md. Exit nonzero
// on any miss. Corpus root is argv[1] (default project/conformance, run from the
// repo root as cicd does).

#define _POSIX_C_SOURCE 200809L // strdup, opendir/readdir under -std=c11

// A consumer's own type names must survive the header: its internal typedefs
// are Shcl-prefixed, so these deliberately common names prove no collision
// remains (the public shcl_* surface is separate and unchanged).
typedef int Arena, Node, Value, Element, Str, Parser, Diag, Segment, Selector, Slot;

// The create race rows make a file right after a create-only save's check finds nothing (2026113010332686).
static void after_create_check(const char *path);
#define SHCL_AFTER_CREATE_CHECK(path) after_create_check(path)

#define SHCL_IMPLEMENTATION
#include "shcl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <locale.h>
#include <errno.h>
#include <dirent.h>
#ifdef _WIN32
#include <direct.h>   // _mkdir - windows' mkdir takes no mode argument
#include <sddl.h>     // the DACL fixture compares DACLs as SDDL
#include <sys/utime.h>  // the load fixture pins a file's mtime
#else
#include <sys/stat.h>   // the file-mode fixture stats and chmods for itself
#include <utime.h>      // the load fixture pins a file's mtime
#include <pthread.h>    // the small-stack validate fixture
#include <unistd.h>     // sysconf, for the smallest stack this platform allows
#endif

// Temp root for the file-tier fixture. TMPDIR is the POSIX spelling; windows
// sets TEMP/TMP and has no /tmp to fall back on.
static const char *tmp_root(void) {
	const char *v;
	if ((v = getenv("TMPDIR")) && *v) return v;
	if ((v = getenv("TEMP")) && *v) return v;
	if ((v = getenv("TMP")) && *v) return v;
	return "/tmp";
}

#ifdef _WIN32
/* The fixture's own tree goes past MAX_PATH, and the narrow calls refuse such a
   path the same way the library used to - so its setup and teardown use the
   long-path prefix too. Forward slashes are not allowed after it. */
static wchar_t *long_wide(const char *p) {
	char buf[1200];
	int n = snprintf(buf, sizeof buf, "\\\\?\\%s", p);
	for (int i = 4; i < n; i++) if (buf[i] == '/') buf[i] = '\\';
	return shcl_widen(buf);
}
static void mkdir_long(const char *p) {
	wchar_t *w = long_wide(p);
	if (w) { CreateDirectoryW(w, NULL); free(w); }
}
static void remove_long(const char *p) {
	wchar_t *w = long_wide(p);
	if (w) { DeleteFileW(w); free(w); }
}
static void rmdir_long(const char *p) {
	wchar_t *w = long_wide(p);
	if (w) { RemoveDirectoryW(w); free(w); }
}
#endif

/* The names fixture's own setup, which can't lean on the library's long form: it has to work on the code before that fix too. P is absolute, or already \\?\. */
static void fail(const char *at, const char *msg);
static void pin_mtime(const char *path, int64_t secs);
static void put_file(const char *path, const char *text);
static void nk_mkdir(const char *p) {
#ifdef _WIN32
	mkdir_long(p);
#else
	mkdir(p, 0700);
#endif
}
static void nk_remove(const char *p) {
#ifdef _WIN32
	if (!strncmp(p, "\\\\?\\", 4)) { wchar_t *w = shcl_widen(p); if (w) { DeleteFileW(w); RemoveDirectoryW(w); free(w); } return; }
	remove_long(p);
	rmdir_long(p);
#else
	if (remove(p) != 0) rmdir(p);
#endif
}
static int nk_is_link(const char *p) {
#ifdef _WIN32
	wchar_t *w = long_wide(p);
	DWORD a = w ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
	free(w);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT);
#else
	struct stat st;
	return lstat(p, &st) == 0 && S_ISLNK(st.st_mode);
#endif
}
/* A link at P to the bare name TO beside it; 0 where links can't be made. */
static int nk_link(const char *p, const char *to) {
#ifdef _WIN32
	wchar_t *w = long_wide(p), wt[128];
	int ok = w && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, to, -1, wt, 128) > 0 && CreateSymbolicLinkW(w, wt, 0x2 /* ALLOW_UNPRIVILEGED_CREATE */);
	free(w);
	return ok;
#else
	return symlink(to, p) == 0;
#endif
}
static void nk_put(const char *p, const char *text) {
#ifdef _WIN32
	wchar_t *w = long_wide(p);
	FILE *f = w ? _wfopen(w, L"wb") : NULL;
	free(w);
	if (!f) { fail("nk_put", p); return; }
	fwrite(text, 1, strlen(text), f);
	fclose(f);
#else
	put_file(p, text);
#endif
}
/* P as the library is handed it: with the \\?\ prefix and backslashes for the verbatim kind, else as is. */
static void nk_name(char *out, size_t cap, const char *p, int verbatim) {
	if (!verbatim) { snprintf(out, cap, "%s", p); return; }
	int n = snprintf(out, cap, "\\\\?\\%s", p);
	for (int i = 4; i < n && (size_t)i < cap; i++) if (out[i] == '/') out[i] = '\\';
}

// Every test runs on this clock, set once before the first. A setter's note
// and a backup's name read it, and two of them made a second apart differ. A
// test that needs the real clock calls local_clock.
#define TEST_CLOCK "2026-10-04 00:15:00 -420 PDT"

static int nfail = 0;
static void fail(const char *at, const char *msg) { fprintf(stderr, "FAIL %s: %s\n", at, msg); nfail++; }

/* shcl_to_text_keep_lines: the text, or empty with *kept 0 for a document
   from a newer format, or one whose save refuses over a line an older format
   wrote, whose text call refuses as its save does. Any other answer fails. */
static shcl_str text_kept(shcl_doc *d, int *kept) {
	shcl_str t = {"", 0};
	int k = 0;
	shcl_save_result r = shcl_to_text_keep_lines(d, &t, &k);
	if (r != (shcl_newer_format(d) ? SHCL_SAVE_TOO_NEW : shcl_old_format_line(d) ? SHCL_SAVE_OLD_FORMAT : SHCL_SAVE_OK)) fail("keep_text", "the text call's answer");
	if (r != SHCL_SAVE_OK && (t.n || k)) fail("keep_text", "a refusal gave text");
	if (kept) *kept = k;
	return t;
}

/* One status line per test, with its test ID, for the pipeline's console. A
   fixture is open from its test_id() to the next one or to test_id_end(), and
   failed if anything was charged to nfail while it was open. */
static const char *open_id, *open_name;
static int open_fails, open_skipped;
static void test_line(const char *status, const char *id, const char *name) {
	printf("%-4s %s c %s\n", status, id, name);
	fflush(stdout);
}
static void test_id_end(void) {
	if (open_id) test_line(nfail > open_fails ? "FAIL" : open_skipped ? "SKIP" : "PASS", open_id, open_name);
	open_id = NULL;
}
static void test_id(const char *id, const char *name) {
	test_id_end();
	open_id = id; open_name = name; open_fails = nfail; open_skipped = 0;
}
#ifdef _WIN32
// The open fixture could not run here. Only the windows link fixtures skip.
static void test_skip(void) { open_skipped = 1; }
#endif

/* The setter round-trip fixture works on documents of a few dozen bytes, so
   the canonical text is copied onto the stack rather than left in a read
   arena two documents deep. */
#define SOUP_BUF 128
static void soup_text(shcl_doc *d, char *out, size_t *n) {
	shcl_str c = shcl_to_canonical(d);
	if (c.n > SOUP_BUF) { fail("setters_read_back", "canonical text longer than the fixture buffer"); *n = 0; return; }
	memcpy(out, c.p, c.n); *n = c.n;
}
/* The failing input named as bytes: it is mostly punctuation and blanks.
   A kind below zero is the name half, which has no setter number. */
static void soup_fail(const char *msg, int kind, const char *in, size_t n) {
	fprintf(stderr, "FAIL setters_read_back: %s (", msg);
	if (kind >= 0) fprintf(stderr, "setter %d, ", kind);
	fprintf(stderr, "input");
	for (size_t i = 0; i < n; i++) fprintf(stderr, " %02x", (unsigned char)in[i]);
	fprintf(stderr, ")\n");
	nfail++;
}
/* One setter of the round-trip fixture, by number, so the shared document
   takes exactly what the one-off did. */
static shcl_set_status soup_set(shcl_doc *d, int kind, const char *p, size_t pn, const char *in, size_t inn) {
	switch (kind) {
	case 0: return shcl_set_string(d, p, pn, in, inn);
	case 1: return shcl_set_literal(d, p, pn, in, inn);
	case 2: return shcl_set_comment(d, p, pn, in, inn);
	case 3: return shcl_set_raw(d, p, pn, in, inn, "t", 1);
	case 4: return shcl_set_raw(d, p, pn, "body", 4, in, inn);
	default: { const char *av[2]; size_t al[2]; av[0] = "x"; al[0] = 1; av[1] = in; al[1] = inn; return shcl_set_string_array(d, p, pn, av, al, 2); }
	}
}
/* A format_value fixture failure, its input named as bytes. */
static void fv_fail(const char *msg, const char *in, size_t n) {
	fprintf(stderr, "FAIL format_value: %s (input", msg);
	for (size_t i = 0; i < n; i++) fprintf(stderr, " %02x", (unsigned char)in[i]);
	fprintf(stderr, ")\n");
	nfail++;
}
/* The same for the format_array fixture, its last element named. */
static void fa_fail(const char *msg, const char *in, size_t n) {
	fprintf(stderr, "FAIL format_array: %s (last element", msg);
	for (size_t i = 0; i < n; i++) fprintf(stderr, " %02x", (unsigned char)in[i]);
	fprintf(stderr, ")\n");
	nfail++;
}
/* One input of the format_value fixture: shcl_format_value against what
   shcl_set_string writes into a fresh document, and the text read back. */
static void fv_check(const char *in, size_t inn) {
	shcl_doc *d = shcl_parse("", 0);
	shcl_set_status st = shcl_set_string(d, "k", 1, in, inn);
	size_t n = 0;
	char *v = shcl_format_value(in, inn, &n);
	if (st != SHCL_SET_OK || !v) {
		if (st != SHCL_SET_OK && v) fv_fail("gave text shcl_set_string refused", in, inn);
		if (st == SHCL_SET_OK) fv_fail("gave no text for what shcl_set_string took", in, inn);
		free(v); shcl_free(d); return;
	}
	shcl_str c = shcl_to_canonical(d);
	SHCL_ANALYZER_SKIP if (c.n != n + 4 + sizeof SHCL_STAMP_LINE || memcmp(c.p, "k: ", 3) || memcmp(c.p + 3, v, n) || c.p[n + 3] != '\n' || memcmp(c.p + n + 4, SHCL_STAMP_LINE "\n", sizeof SHCL_STAMP_LINE) || v[n] || strlen(v) != n) // c.n is how long c.p is
		fv_fail("not the canonical text", in, inn);
	char line[SOUP_BUF];
	if (n + 4 > sizeof line) { fv_fail("text longer than the fixture buffer", in, inn); free(v); shcl_free(d); return; }
	memcpy(line, "k: ", 3); memcpy(line + 3, v, n); line[n + 3] = '\n';
	shcl_doc *b = shcl_parse(line, n + 4);
	shcl_read_str r = shcl_read_string(b, "k", 1);
	if (r.status != SHCL_GOOD || r.value.n != inn || (inn && memcmp(r.value.p, in, inn)))
		fv_fail("text did not read back", in, inn);
	shcl_free(b); free(v); shcl_free(d);
}
/* The typed setter's canonical text equals `k: ` plus shcl_format_value of
   its value's text. */
static void fv_typed(shcl_doc *d, const char *text, const char *what) {
	size_t n = 0;
	char *v = shcl_format_value(text, strlen(text), &n);
	shcl_str c = shcl_to_canonical(d);
	SHCL_ANALYZER_SKIP if (!v || c.n != n + 4 + sizeof SHCL_STAMP_LINE || memcmp(c.p, "k: ", 3) || memcmp(c.p + 3, v, n) || c.p[n + 3] != '\n' || memcmp(c.p + n + 4, SHCL_STAMP_LINE "\n", sizeof SHCL_STAMP_LINE)) fail("format_value", what); // c.n is how long c.p is
	free(v); shcl_free(d);
}
/* One array of the format_array fixture: shcl_format_array against what
   shcl_set_string_array writes into a fresh document, and the texts read
   back. */
static void fa_check(const char *const *av, const size_t *al, size_t an) {
	shcl_doc *d = shcl_parse("", 0);
	shcl_set_status st = shcl_set_string_array(d, "k", 1, av, al, an);
	size_t n = 0;
	char *v = shcl_format_array(av, al, an, &n);
	const char *last = an ? av[an - 1] : "";
	size_t lastn = an ? al[an - 1] : 0;
	if (st != SHCL_SET_OK || !v) {
		if (st != SHCL_SET_OK && v) fa_fail("gave text shcl_set_string_array refused", last, lastn);
		if (st == SHCL_SET_OK) fa_fail("gave no text for what shcl_set_string_array took", last, lastn);
		free(v); shcl_free(d); return;
	}
	shcl_str c = shcl_to_canonical(d);
	SHCL_ANALYZER_SKIP if (c.n != n + 4 + sizeof SHCL_STAMP_LINE || memcmp(c.p, "k: ", 3) || memcmp(c.p + 3, v, n) || c.p[n + 3] != '\n' || memcmp(c.p + n + 4, SHCL_STAMP_LINE "\n", sizeof SHCL_STAMP_LINE) || v[n] || strlen(v) != n) // c.n is how long c.p is
		fa_fail("not the canonical text", last, lastn);
	char *line = (char *)malloc(n + 4);
	if (!line) { fail("format_array", "out of memory"); free(v); shcl_free(d); return; }
	SHCL_ANALYZER_SKIP { memcpy(line, "k: ", 3); memcpy(line + 3, v, n); line[n + 3] = '\n'; } // n is a text length, so n + 4 can't wrap to 0
	shcl_doc *b = shcl_parse(line, n + 4);
	shcl_read_str_arr r = shcl_read_string_array(b, "k", 1);
	int same = r.status == SHCL_GOOD && r.n == an;
	for (size_t i = 0; same && i < an; i++) same = r.values[i].n == al[i] && (!al[i] || !memcmp(r.values[i].p, av[i], al[i]));
	if (!same) fa_fail("texts did not read back", last, lastn);
	shcl_free(b); free(line); free(v); shcl_free(d);
}
/* set_stacked's fixture: the canonical text is want plus the stamp (exact),
   or has want in it, or starts with it. */
static int sk_canon(shcl_doc *d, const char *want, int how) {
	shcl_str c = shcl_to_canonical(d);
	size_t wn = strlen(want);
	if (how == 0) return c.n == wn + sizeof SHCL_STAMP_LINE && !memcmp(c.p, want, wn) && !memcmp(c.p + wn, SHCL_STAMP_LINE "\n", sizeof SHCL_STAMP_LINE);
	if (how == 2) return c.n >= wn && !memcmp(c.p, want, wn);
	for (size_t i = 0; i + wn <= c.n; i++) if (!memcmp(c.p + i, want, wn)) return 1;
	return 0;
}
/* The canonical text, reloaded, gives the same canonical text. */
static int sk_fixpoint(shcl_doc *d) {
	shcl_str c = shcl_to_canonical(d);
	char *t = (char *)malloc(c.n ? c.n : 1);
	if (!t) return 0;
	memcpy(t, c.p, c.n);
	size_t tn = c.n;
	shcl_doc *b = shcl_parse(t, tn);
	shcl_str bc = shcl_to_canonical(b);
	int same = bc.n == tn && !memcmp(bc.p, t, tn);
	shcl_free(b); free(t);
	return same;
}
/* The typed array setter's canonical text equals `k: ` plus
   shcl_format_array of its values' texts. */
static void fa_typed(shcl_doc *d, const char *const *texts, size_t n, const char *what) {
	size_t lens[4] = {0}, vn = 0;
	for (size_t i = 0; i < n; i++) lens[i] = strlen(texts[i]);
	char *v = shcl_format_array(texts, lens, n, &vn);
	shcl_str c = shcl_to_canonical(d);
	SHCL_ANALYZER_SKIP if (!v || c.n != vn + 4 + sizeof SHCL_STAMP_LINE || memcmp(c.p, "k: ", 3) || memcmp(c.p + 3, v, vn) || c.p[vn + 3] != '\n' || memcmp(c.p + vn + 4, SHCL_STAMP_LINE "\n", sizeof SHCL_STAMP_LINE)) fail("format_array", what); // c.n is how long c.p is
	free(v); shcl_free(d);
}
/* A capped parse's diagnostics as "LINE:CODE" words, its lost count and its
   canonical text, for the cap fixture. */
static void cap_codes(const char *text, size_t cap, char *got, size_t gn, size_t *lost, char *out, size_t on) {
	shcl_doc *d = shcl_parse_limited(text, strlen(text), SHCL_STANDARD, 0, cap, 0);
	size_t at = 0; got[0] = 0;
	for (size_t k = 0; k < shcl_diag_count(d) && at < gn; k++) {
		int w = snprintf(got + at, gn - at, "%s%zu:%s", k ? " " : "", shcl_diag_line(d, k), shcl_diag_code(d, k));
		if (w < 0) break;
		at += (size_t)w;
	}
	*lost = shcl_lost_count(d);
	shcl_str c = shcl_to_canonical(d);
	size_t cn = c.n < on - 1 ? c.n : on - 1;
	memcpy(out, c.p, cn); out[cn] = 0;
	shcl_free(d);
}
// Substring search over a length-delimited buffer (memmem is GNU-only).
static int contains(const char *p, size_t n, const char *needle) {
	size_t m = strlen(needle);
	if (m > n) return 0;
	for (size_t i = 0; i + m <= n; i++) if (memcmp(p + i, needle, m) == 0) return 1;
	return 0;
}

// text with the first line naming the older major `major` naming this format
// instead, indent and line end kept, when that reads as the file's stamp:
// migrate writes its stamp there (2026100916475300). C's reads have no line,
// so the first line naming that major stands in for the one the read found.
// A malloc'd copy, or NULL.
static char *stamped_in_place(const char *text, size_t n, int64_t major, size_t *out_n) {
	size_t headn = sizeof(SHCL_FORMAT_LINE_HEAD) - 1, linen = sizeof(SHCL_FORMAT_LINE) - 1;
	size_t start = n >= 3 && memcmp(text, "\xEF\xBB\xBF", 3) == 0 ? 3 : 0;
	while (start <= n) {
		size_t end = start;
		while (end < n && text[end] != '\n') end++;
		size_t i = start, b = end;
		while (i < end && (text[i] == ' ' || text[i] == '\t')) i++;
		while (b > i && (text[b - 1] == ' ' || text[b - 1] == '\t' || text[b - 1] == '\r')) b--;
		int64_t v = -1;
		if (b - i > headn && memcmp(text + i, SHCL_FORMAT_LINE_HEAD, headn) == 0) {
			v = 0;
			for (size_t k = i + headn; k < b && v >= 0; k++) v = text[k] >= '0' && text[k] <= '9' && v < 1000000 ? v * 10 + (text[k] - '0') : -1;
		}
		if (v == major) {
			size_t on = i + linen + (n - b);
			char *out = (char *)malloc(on + 1);
			if (!out) abort();
			memcpy(out, text, i);
			memcpy(out + i, SHCL_FORMAT_LINE, linen);
			memcpy(out + i + linen, text + b, n - b);
			out[on] = 0;
			shcl_read_i64 now = shcl_read_format_version(out, on);
			if (now.status == SHCL_GOOD && now.value == SHCL_FORMAT_MAJOR) { *out_n = on; return out; }
			free(out);
		}
		start = end + 1;
	}
	return NULL;
}

// realloc that never returns NULL: on OOM, free the old block and exit 2.
static void *xrealloc(void *p, size_t n) {
	void *q = realloc(p, n);
	if (!q) { free(p); fprintf(stderr, "out of memory\n"); exit(2); }
	return q;
}

// What a load hands back, as one string to compare: whether strict failed,
// each diagnostic as shcl_format_diagnostic gives it, then the canonical text.
// Frees the document. malloc'd, with its length in *n.
static char *lvw_answer(shcl_doc *d, size_t *n) {
	if (!d) { fprintf(stderr, "out of memory\n"); exit(2); }
	char *out = xrealloc(NULL, 16);
	size_t len = (size_t)snprintf(out, 16, "failed: %d\n", shcl_strict_failed(d));
	for (size_t i = 0; i < shcl_diag_count(d); i++) {
		size_t fl;
		char *f = shcl_format_diagnostic(shcl_diag_line(d, i), shcl_diag_severity(d, i), shcl_diag_code(d, i), shcl_diag_message(d, i), &fl);
		if (!f) { fprintf(stderr, "out of memory\n"); exit(2); }
		out = xrealloc(out, len + fl + 2);
		memcpy(out + len, f, fl); len += fl; out[len++] = '\n';
		free(f);
	}
	shcl_str c = shcl_to_canonical(d);
	out = xrealloc(out, len + c.n + 1);
	memcpy(out + len, c.p, c.n); len += c.n;
	shcl_free(d);
	*n = len;
	return out;
}

static int lvw_same(shcl_doc *want_doc, shcl_doc *got_doc) {
	size_t wn, gn;
	char *want = lvw_answer(want_doc, &wn), *got = lvw_answer(got_doc, &gn);
	int same = wn == gn && memcmp(want, got, wn) == 0;
	free(want); free(got);
	return same;
}

static char *read_file(const char *path, size_t *len) {
	FILE *f = fopen(path, "rb");
	if (!f) { *len = 0; return NULL; }
	char *buf = NULL; size_t cap = 0, n = 0, r; char chunk[65536];
	while ((r = fread(chunk, 1, sizeof chunk, f)) > 0) { if (n + r > cap) { cap = (n + r) * 2; buf = xrealloc(buf, cap); } memcpy(buf + n, chunk, r); n += r; if (r < sizeof chunk) break; }
	fclose(f);
	if (!buf) buf = xrealloc(NULL, 1);
	*len = n; return buf;
}

// Bytes the document arena holds, for the retention fixture.
static size_t arena_bytes(const ShclArena *a) {
	size_t n = 0;
	for (const ShclBlock *b = a->head; b; b = b->next) n += b->used;
	return n;
}

// Append s to *out with \n and \t escaped, as the corpus writes raw newlines.
static void tsv_escape(const char *s, size_t n, char **out, size_t *olen, size_t *ocap) {
	for (size_t i = 0; i < n; i++) {
		const char *rep = NULL;
		if (s[i] == '\n') rep = "\\n"; else if (s[i] == '\t') rep = "\\t";
		size_t add = rep ? 2 : 1;
		if (*olen + add + 1 > *ocap) { *ocap = (*olen + add + 1) * 2; *out = xrealloc(*out, *ocap); }
		if (rep) { (*out)[(*olen)++] = rep[0]; (*out)[(*olen)++] = rep[1]; }
		else (*out)[(*olen)++] = s[i];
	}
	(*out)[*olen] = '\0';
}

static shcl_strictness parse_level(const char *s) {
	if (!s || !*s || !strcmp(s, "standard")) return SHCL_STANDARD;
	if (!strcmp(s, "loose")) return SHCL_LOOSE;
	if (!strcmp(s, "strict")) return SHCL_STRICT;
	fprintf(stderr, "unknown level '%s' in reads.tsv\n", s); exit(2);
}

// Renders a scalar/array read into a malloc'd string (caller frees); sets *st,
// and for array kinds the per-slot statuses (arena memory, freed with the doc).
// A |-joined string of shcl_str values, the shape the reads.tsv list kinds
// compare against. Caller frees.
static char *join_pipe(const shcl_str *v, size_t n) {
	size_t jc = 8, jl = 0;
	char *joined = xrealloc(NULL, jc); joined[0] = '\0';
	for (size_t i = 0; i < n; i++) {
		if (i) { if (jl + 2 > jc) { jc = jl + 2; joined = xrealloc(joined, jc); } joined[jl++] = '|'; joined[jl] = '\0'; }
		if (jl + v[i].n + 1 > jc) { jc = jl + v[i].n + 1; joined = xrealloc(joined, jc); }
		memcpy(joined + jl, v[i].p, v[i].n); jl += v[i].n; joined[jl] = '\0';
	}
	return joined;
}

static char *scalar_read(shcl_doc *d, const char *kind, const char *q, size_t qn, shcl_status *st, const shcl_status **slots, size_t *nslots) {
	*slots = NULL; *nslots = 0;
	char *out = xrealloc(NULL, 8); memset(out, 0, 8); size_t olen = 0, ocap = 8; char nb[SHCL_FLOAT_BUF];
	#define AS_STR(P, N) do { if ((N) + 1 > ocap) { ocap = (N) + 1; out = xrealloc(out, ocap); } memcpy(out, (P), (N)); out[(N)] = '\0'; olen = (N); } while (0)
	if (!strcmp(kind, "int")) { shcl_read_i64 r = shcl_read_int(d, q, qn); *st = r.status; int k = snprintf(nb, sizeof nb, "%" PRId64, r.value); AS_STR(nb, (size_t)k); }
	else if (!strcmp(kind, "float")) { shcl_read_f64 r = shcl_read_float(d, q, qn); *st = r.status; size_t k = shcl_format_float(r.value, nb); AS_STR(nb, k); }
	else if (!strcmp(kind, "bool")) { shcl_read_bool r = shcl_read_bool_(d, q, qn); *st = r.status; AS_STR(r.value ? "true" : "false", r.value ? 4u : 5u); }
	else if (!strcmp(kind, "datetime")) { shcl_read_dt r = shcl_read_datetime(d, q, qn); *st = r.status; size_t k = shcl_datetime_str(&r.value, nb); AS_STR(nb, k); }
	else if (!strcmp(kind, "string")) { shcl_read_str r = shcl_read_string(d, q, qn); *st = r.status; tsv_escape(r.value.p, r.value.n, &out, &olen, &ocap); }
	else if (!strcmp(kind, "raw")) { shcl_read_str r = shcl_read_raw(d, q, qn); *st = r.status; tsv_escape(r.value.p, r.value.n, &out, &olen, &ocap); }
	else if (!strcmp(kind, "rawinfo")) { shcl_read_str r = shcl_read_raw_info(d, q, qn); *st = r.status; tsv_escape(r.value.p, r.value.n, &out, &olen, &ocap); }
	else if (!strcmp(kind, "int[]")) { shcl_read_i64_arr r = shcl_read_int_array(d, q, qn); *st = r.status; *slots = r.statuses; *nslots = r.n; for (size_t i = 0; i < r.n; i++) { if (i) tsv_escape("|", 1, &out, &olen, &ocap); int k = snprintf(nb, sizeof nb, "%" PRId64, r.values[i]); tsv_escape(nb, (size_t)k, &out, &olen, &ocap); } }
	else if (!strcmp(kind, "float[]")) { shcl_read_f64_arr r = shcl_read_float_array(d, q, qn); *st = r.status; *slots = r.statuses; *nslots = r.n; for (size_t i = 0; i < r.n; i++) { if (i) tsv_escape("|", 1, &out, &olen, &ocap); size_t k = shcl_format_float(r.values[i], nb); tsv_escape(nb, k, &out, &olen, &ocap); } }
	else if (!strcmp(kind, "bool[]")) { shcl_read_bool_arr r = shcl_read_bool_array(d, q, qn); *st = r.status; *slots = r.statuses; *nslots = r.n; for (size_t i = 0; i < r.n; i++) { if (i) tsv_escape("|", 1, &out, &olen, &ocap); const char *b = r.values[i] ? "true" : "false"; tsv_escape(b, strlen(b), &out, &olen, &ocap); } }
	else if (!strcmp(kind, "datetime[]")) { shcl_read_dt_arr r = shcl_read_datetime_array(d, q, qn); *st = r.status; *slots = r.statuses; *nslots = r.n; for (size_t i = 0; i < r.n; i++) { if (i) tsv_escape("|", 1, &out, &olen, &ocap); size_t k = shcl_datetime_str(&r.values[i], nb); tsv_escape(nb, k, &out, &olen, &ocap); } }
	else if (!strcmp(kind, "string[]")) { shcl_read_str_arr r = shcl_read_string_array(d, q, qn); *st = r.status; *slots = r.statuses; *nslots = r.n; for (size_t i = 0; i < r.n; i++) { if (i) tsv_escape("|", 1, &out, &olen, &ocap); tsv_escape(r.values[i].p, r.values[i].n, &out, &olen, &ocap); } }
	else if (!strncmp(kind, "duration", 8) || !strncmp(kind, "size", 4)) {
		/* duration[@UNIT] or size[@UNIT][+decimal]: the unit a bare number
		   takes, and KB to TB in powers of 1000. */
		size_t kn = strlen(kind);
		int decimal = kn > 8 && !strcmp(kind + kn - 8, "+decimal");
		if (decimal) kn -= 8;
		const char *at = memchr(kind, '@', kn);
		const char *unit = at ? at + 1 : "";
		size_t un = at ? (size_t)(kind + kn - unit) : 0;
		int64_t v;
		if (kind[0] == 'd') { shcl_read_i64 r = shcl_read_duration(d, q, qn, un ? shcl_duration_unit_from_spelling(unit, un) : SHCL_DURATION_NONE); *st = r.status; v = r.value; }
		else { shcl_read_i64 r = shcl_read_size(d, q, qn, un ? shcl_size_unit_from_spelling(unit, un) : SHCL_SIZE_NONE, decimal); *st = r.status; v = r.value; }
		int k = snprintf(nb, sizeof nb, "%" PRId64, v); tsv_escape(nb, (size_t)k, &out, &olen, &ocap);
	}
	else { fprintf(stderr, "unknown type '%s'\n", kind); exit(2); }
	#undef AS_STR
	return out;
}

// An ops value with the file's escapes resolved, by the file's reader; a
// backslash is text (mirrors the CLI's op_text). Returns a malloc'd copy and
// its length, or NULL when the reader refuses it.
static char *cf_op_text(const char *in, size_t n, size_t *outn) {
	static const char mark[] = "\xe2\x97\x89", dq[] = "\xe2\x97\x89" "DOUBLE_QUOTE" "\xe2\x97\x89";
	int marked = 0, has_dq = 0, has_sq = 0;
	for (size_t i = 0; i < n; i++) {
		if (i + 3 <= n && memcmp(in + i, mark, 3) == 0) marked = 1;
		if (in[i] == '"') has_dq = 1;
		if (in[i] == '\'') has_sq = 1;
	}
	char *out;
	if (!marked) {
		out = (char *)xrealloc(NULL, n ? n : 1);
		if (n) memcpy(out, in, n);
		*outn = n;
		return out;
	}
	char q = has_dq && !has_sq ? '\'' : '"';
	char *text = (char *)xrealloc(NULL, n * (sizeof dq - 1) + 8), *w = text;
	memcpy(w, "v: ", 3); w += 3;
	*w++ = q;
	for (size_t i = 0; i < n; i++) {
		if (in[i] == '"' && q == '"') { memcpy(w, dq, sizeof dq - 1); w += sizeof dq - 1; }
		else *w++ = in[i];
	}
	*w++ = q; *w++ = '\n';
	shcl_doc *v = shcl_parse(text, (size_t)(w - text));
	free(text);
	if (!v) { fprintf(stderr, "conformance: out of memory\n"); exit(70); }
	for (size_t i = 0; i < shcl_diag_count(v); i++)
		if (shcl_diag_severity(v, i) == SHCL_SEV_ERROR) { shcl_free(v); return NULL; }
	shcl_str got = shcl_read_string(v, "v", 1).value;
	out = (char *)xrealloc(NULL, got.n ? got.n : 1);
	if (got.n) memcpy(out, got.p, got.n);
	*outn = got.n;
	shcl_free(v);
	return out;
}

// Reference-equivalent op-value gates (same grammar the CLI applies): sign +
// ASCII digits + i64 range for ints; the Rust f64 FromStr grammar for floats
// (overflow yields +-inf, not an error).
static int cf_i64(const char *p, size_t n, int64_t *out) {
	size_t i = 0;
	if (i < n && (p[i] == '+' || p[i] == '-')) i++;
	if (i == n) return 0;
	for (size_t k = i; k < n; k++) if (p[k] < '0' || p[k] > '9') return 0;
	char *b = (char *)xrealloc(NULL, n + 1); memcpy(b, p, n); b[n] = 0;
	errno = 0; char *end; long long v = strtoll(b, &end, 10);
	int ok = *end == 0 && errno != ERANGE;
	free(b);
	if (!ok) return 0;
	*out = (int64_t)v; return 1;
}
static int cf_ci_eq(const char *p, size_t n, const char *kw) {
	size_t kn = strlen(kw);
	if (n != kn) return 0;
	for (size_t i = 0; i < n; i++) { char c = p[i]; if (c >= 'A' && c <= 'Z') c += 32; if (c != kw[i]) return 0; }
	return 1;
}
static int cf_f64(const char *p, size_t n, double *out) {
	size_t i = 0;
	if (i < n && (p[i] == '+' || p[i] == '-')) i++;
	if (!(cf_ci_eq(p + i, n - i, "inf") || cf_ci_eq(p + i, n - i, "infinity") || cf_ci_eq(p + i, n - i, "nan"))) {
		size_t d1 = 0, d2 = 0;
		while (i < n && p[i] >= '0' && p[i] <= '9') { i++; d1++; }
		if (i < n && p[i] == '.') { i++; while (i < n && p[i] >= '0' && p[i] <= '9') { i++; d2++; } }
		if (d1 + d2 == 0) return 0;
		if (i < n && (p[i] == 'e' || p[i] == 'E')) {
			i++;
			if (i < n && (p[i] == '+' || p[i] == '-')) i++;
			size_t d3 = 0;
			while (i < n && p[i] >= '0' && p[i] <= '9') { i++; d3++; }
			if (d3 == 0) return 0;
		}
		if (i != n) return 0;
	}
	/* strtod follows the locale's decimal point, and the gate runs this under a
	   comma-decimal one. An op file writes a float with '.', same as a
	   document, so translate before the call - the library does the same at its
	   own two conversion sites. */
	const char *dp = localeconv()->decimal_point;
	size_t dn = (dp && *dp) ? strlen(dp) : 1;
	if (!dp || !*dp) dp = ".";
	char *b = (char *)xrealloc(NULL, n * dn + 1);
	size_t j = 0;
	for (size_t k = 0; k < n; k++) {
		if (p[k] == '.') { memcpy(b + j, dp, dn); j += dn; }
		else b[j++] = p[k];
	}
	b[j] = 0;
	*out = strtod(b, NULL);
	free(b);
	return isfinite(*out) ? 1 : 0;
}
// Exactly `true` or `false`; anything else is rejected, like a bad int.
static int cf_bool(const char *p, int *out) {
	if (!strcmp(p, "true")) { *out = 1; return 1; }
	if (!strcmp(p, "false")) { *out = 0; return 1; }
	return 0;
}

// The status the last op's setter gave, for a test that names it.
static shcl_set_status op_wrote;

// Apply one write-ops line (NUL-terminated, tab-split in place) via the library
// Writer, with the CLI's value gates. A "-default" suffix means the library's
// default form; values gate first, like the reference. Returns 0 ok, 1 rejected.
static int try_apply_op_c(shcl_doc *d, char *line) {
	size_t cap = 8, nf = 0; char **f = (char **)xrealloc(NULL, cap * sizeof *f);
	// codeql[cpp/stack-address-escape] f is this call's own list of pointers into line, freed before it returns
	f[nf++] = line;
	// codeql[cpp/stack-address-escape] f is this call's own list of pointers into line, freed before it returns
	for (char *p = line; *p; p++) if (*p == '\t') { *p = '\0'; if (nf == cap) { cap *= 2; f = (char **)xrealloc(f, cap * sizeof *f); } f[nf++] = p + 1; }
	char *op = f[0];
	const char *path = nf > 1 ? f[1] : ""; size_t plen = nf > 1 ? strlen(f[1]) : 0;
	const char *v = nf > 2 ? f[2] : ""; size_t vn = nf > 2 ? strlen(f[2]) : 0;
	size_t an = nf > 2 ? nf - 2 : 0;
	size_t oplen = strlen(op);
	int only_absent = 0, rc = 0;
	shcl_set_status wrote = SHCL_SET_OK;
	// The CLI's field count, both ways (2026101407100003), on the op as written.
	static const struct { const char *op; size_t want; int at_least; } counts[] = {
		{ "empty", 2, 0 }, { "remove", 2, 0 }, { "clear-comments", 2, 0 }, { "banner", 2, 0 },
		{ "raw", 4, 0 }, { "raw-default", 4, 0 },
		{ "int", 3, 0 }, { "float", 3, 0 }, { "bool", 3, 0 }, { "string", 3, 0 },
		{ "datetime", 3, 0 }, { "literal", 3, 0 }, { "comment", 3, 0 },
		{ "int-default", 3, 0 }, { "float-default", 3, 0 }, { "bool-default", 3, 0 },
		{ "string-default", 3, 0 }, { "datetime-default", 3, 0 }, { "literal-default", 3, 0 },
		{ "int-array", 2, 1 }, { "float-array", 2, 1 }, { "bool-array", 2, 1 },
		{ "string-array", 2, 1 }, { "datetime-array", 2, 1 },
		{ "int-array-default", 2, 1 }, { "float-array-default", 2, 1 }, { "bool-array-default", 2, 1 },
		{ "string-array-default", 2, 1 }, { "datetime-array-default", 2, 1 },
	};
	for (size_t i = 0; i < sizeof counts / sizeof counts[0]; i++) {
		if (strcmp(counts[i].op, op) != 0) continue;
		if (nf < counts[i].want || (!counts[i].at_least && nf > counts[i].want)) { free(f); return 1; }
		break;
	}
	if (oplen >= 8 && !strcmp(op + oplen - 8, "-default")) {
		only_absent = 1;
		op[oplen - 8] = '\0';
	}
	// A default op is the library's default form, so a path that is already
	// there still has its value and its path judged the way a write would.
	#define SET(fn, ...) (only_absent ? fn##_default(d, path, plen, __VA_ARGS__) : fn(d, path, plen, __VA_ARGS__))
	if (!strcmp(op, "int")) { int64_t x; if (!cf_i64(v, vn, &x)) rc = 1; else wrote = SET(shcl_set_int, x); }
	else if (!strcmp(op, "float")) { double x; if (!cf_f64(v, vn, &x)) rc = 1; else wrote = SET(shcl_set_float, x); }
	else if (!strcmp(op, "bool")) { int x; if (!cf_bool(v, &x)) rc = 1; else wrote = SET(shcl_set_bool, x); }
	else if (!strcmp(op, "literal")) { wrote = SET(shcl_set_literal, v, vn); }
	else if (!strcmp(op, "string")) { size_t m; char *b = cf_op_text(v, vn, &m); if (!b) rc = 1; else { wrote = SET(shcl_set_string, b, m); free(b); } }
	else if (!strcmp(op, "datetime")) { shcl_datetime dt; ShclStr sv; sv.p = v; sv.n = vn; if (!parse_datetime(&d->arena, sv, &dt)) rc = 1; else wrote = SET(shcl_set_datetime, &dt); }
	else if (!strcmp(op, "int-array")) {
		int64_t *a = (int64_t *)xrealloc(NULL, (an ? an : 1) * sizeof *a);
		for (size_t i = 0; i < an && !rc; i++) if (!cf_i64(f[2 + i], strlen(f[2 + i]), &a[i])) rc = 1;
		if (!rc) wrote = SET(shcl_set_int_array, a, an);
		free(a);
	}
	else if (!strcmp(op, "float-array")) {
		double *a = (double *)xrealloc(NULL, (an ? an : 1) * sizeof *a);
		for (size_t i = 0; i < an && !rc; i++) if (!cf_f64(f[2 + i], strlen(f[2 + i]), &a[i])) rc = 1;
		if (!rc) wrote = SET(shcl_set_float_array, a, an);
		free(a);
	}
	else if (!strcmp(op, "bool-array")) {
		int *a = (int *)xrealloc(NULL, (an ? an : 1) * sizeof *a);
		for (size_t i = 0; i < an && !rc; i++) if (!cf_bool(f[2 + i], &a[i])) rc = 1;
		if (!rc) wrote = SET(shcl_set_bool_array, a, an);
		free(a);
	}
	else if (!strcmp(op, "string-array")) {
		char **sv = (char **)xrealloc(NULL, (an ? an : 1) * sizeof *sv); size_t *sl = (size_t *)xrealloc(NULL, (an ? an : 1) * sizeof *sl);
		memset(sv, 0, (an ? an : 1) * sizeof *sv); memset(sl, 0, (an ? an : 1) * sizeof *sl);
		for (size_t i = 0; i < an && !rc; i++) if (!(sv[i] = cf_op_text(f[2 + i], strlen(f[2 + i]), &sl[i]))) rc = 1;
		if (!rc) wrote = SET(shcl_set_string_array, (const char *const *)sv, sl, an);
		for (size_t i = 0; i < an; i++) free(sv[i]);
		free(sv); free(sl);
	}
	else if (!strcmp(op, "datetime-array")) {
		shcl_datetime *a = (shcl_datetime *)xrealloc(NULL, (an ? an : 1) * sizeof *a);
		for (size_t i = 0; i < an && !rc; i++) { ShclStr sv; sv.p = f[2 + i]; sv.n = strlen(f[2 + i]); if (!parse_datetime(&d->arena, sv, &a[i])) rc = 1; }
		if (!rc) wrote = SET(shcl_set_datetime_array, a, an);
		free(a);
	}
	else if (!strcmp(op, "raw")) { const char *cont = nf > 3 ? f[3] : ""; size_t m; char *b = cf_op_text(cont, strlen(cont), &m); if (!b) rc = 1; else { wrote = SET(shcl_set_raw, b, m, v, vn); free(b); } }
	else if (!strcmp(op, "empty") && !only_absent) wrote = shcl_set_empty(d, path, plen);
	else if (!strcmp(op, "comment") && !only_absent) { size_t m; char *b = cf_op_text(v, vn, &m); if (!b) rc = 1; else { wrote = shcl_set_comment(d, path, plen, b, m); free(b); } }
	else if (!strcmp(op, "remove") && !only_absent) shcl_remove(d, path, plen);
	else if (!strcmp(op, "clear-comments") && !only_absent) shcl_clear_comments(d, path, plen);
	else if (!strcmp(op, "banner") && !only_absent) {
		if (!strcmp(path, "on") || !strcmp(path, "off")) shcl_set_banner(d, !strcmp(path, "on"));
		else rc = 1;
	}
	else rc = 2; // no such op here: a misspelled bad-ops row is a fixture bug
	if (rc == 0 && wrote != SHCL_SET_OK) rc = 1;
	op_wrote = wrote;
	#undef SET
	free(f);
	return rc;
}

// A line of blanks is skipped like an empty one, as the CLI does
// (2026101407100005).
static int blank_op(const char *line) {
	while (*line == ' ' || *line == '\t' || *line == '\r') line++;
	return *line == '\0';
}

// Blanks before a `#` still make a comment line, as the CLI reads it
// (2026101419280004).
static int comment_op(const char *line) {
	while (*line == ' ' || *line == '\t' || *line == '\r') line++;
	return *line == '#';
}

// Good-path wrapper: the op must apply.
static void apply_op_c(shcl_doc *d, char *line) {
	if (try_apply_op_c(d, line)) { fprintf(stderr, "write op rejected: %s\n", line); nfail++; }
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

// The load diagnostics of a document at Standard, written the way `check`
// prints them: one line per diagnostic, then the summary. malloc'd; *len gets
// the length.
static char *diag_text(shcl_doc *d, size_t *len) {
	size_t ndiag = shcl_diag_count(d), nerr = 0;
	char *dj = xrealloc(NULL, 64); size_t jl = 0, jc = 64;
	for (size_t i = 0; i < ndiag; i++) {
		if (shcl_diag_severity(d, i) == SHCL_SEV_ERROR) nerr++;
		char ln[128]; int w = snprintf(ln, sizeof ln, "line %zu: %s: %s\n", shcl_diag_line(d, i), shcl_severity_name(shcl_diag_severity(d, i)), shcl_diag_code(d, i));
		if (jl + (size_t)w + 1 > jc) { jc = (jl + (size_t)w + 1) * 2; dj = xrealloc(dj, jc); }
		memcpy(dj + jl, ln, (size_t)w); jl += (size_t)w;
	}
	char sum[96]; int sw;
	if (nerr) sw = snprintf(sum, sizeof sum, "failed: %zu diagnostic(s), %zu error(s)\n", ndiag, nerr);
	else sw = snprintf(sum, sizeof sum, "ok (%zu diagnostic(s))\n", ndiag);
	if (jl + (size_t)sw + 1 > jc) { jc = jl + (size_t)sw + 1; dj = xrealloc(dj, jc); }
	memcpy(dj + jl, sum, (size_t)sw); jl += (size_t)sw;
	*len = jl;
	return dj;
}

// Splits raw TSV/text buffer into an array of NUL-terminated lines (in place).
static size_t split_lines(char *buf, size_t n, char ***out) {
	size_t cap = 16, cnt = 0; char **lines = xrealloc(NULL, cap * sizeof *lines);
	size_t start = 0;
	for (size_t i = 0; i <= n; i++) if (i == n || buf[i] == '\n') {
		if (cnt == cap) { cap *= 2; lines = xrealloc(lines, cap * sizeof *lines); }
		buf[i] = '\0'; lines[cnt++] = buf + start; start = i + 1;
	}
	*out = lines; return cnt;
}

// One section of placement.txt as text: trailing blank lines dropped, so rows
// can be spaced apart, and a newline after each line left. malloc'd.
static char *placement_text(char **lines, size_t from, size_t to, size_t *len) {
	while (to > from && lines[to - 1][0] == '\0') to--;
	size_t n = 0;
	for (size_t i = from; i < to; i++) n += strlen(lines[i]) + 1;
	char *out = xrealloc(NULL, n + 1), *p = out;
	for (size_t i = from; i < to; i++) {
		size_t k = strlen(lines[i]);
		memcpy(p, lines[i], k); p[k] = '\n'; p += k + 1;
	}
	*p = '\0'; *len = n;
	return out;
}

static int placement_marker(const char *line) { return strncmp(line, ":: ", 3) == 0; }

static int stamped_is(shcl_str s, const char *w);
static int only_the_stamp_differs(const char *text, size_t tn, shcl_str saved);
static int tidy_stamp_is(shcl_str got, shcl_str want);

static int same_text(shcl_str got, const char *want, size_t wlen) {
	return got.n == wlen && (wlen == 0 || memcmp(got.p, want, wlen) == 0);
}

static void one_comment(const char *test, const char *what, shcl_doc *d, const char *path, const char *want) {
	shcl_str *cs; size_t n = shcl_comments(d, path, strlen(path), &cs);
	if (n != 1 || !same_text(cs[0], want, strlen(want))) fail(test, what);
}
// A comment on a line that folds into an earlier field is that field's, from a load, a merge and an upgrade, though a blank sits above the field (2026122412513590). Same fixture in every runner.
static void folded_line_keeps_its_comment(void) {
	const char *text = "a: 1\n\nsrv:\n\tport: 80\n# extra\nsrv:\n\ttls: true\n";
	const char *old = "a: 1, 2\n\nsrv:\n\tport: 80\n# extra\nsrv:\n\ttls: true\n";
	const char *below = "a: 1\n\nsrv:\n\tport: 80\n", *layer = "# extra\nsrv:\n\ttls: true\n";
	shcl_doc *d = shcl_parse(text, strlen(text)), *base = shcl_parse(below, strlen(below)), *over = shcl_parse(layer, strlen(layer));
	shcl_upgraded up = shcl_upgrade(old, strlen(old), "2.0", 0);
	// 2 of them in turns, each with a comment (2026122419225984).
	const char *turns = "z: 1, 2\na: 1\nb: 2\na: 1\n# c1\n\n# c2\nb: 2\n";
	shcl_upgraded up2 = shcl_upgrade(turns, strlen(turns), "2.0", 0);
	shcl_doc *fresh = up.text ? shcl_parse(up.text, up.len) : NULL, *fresh2 = up2.text ? shcl_parse(up2.text, up2.len) : NULL;
	if (!d || !base || !over || !fresh || !fresh2) { fprintf(stderr, "out of memory\n"); exit(2); }
	shcl_merge(base, over);
	const char *name = "a_folded_line_keeps_its_comment";
	one_comment(name, "load", d, "srv", "# extra");
	one_comment(name, "merge", base, "srv", "# extra");
	one_comment(name, "upgrade", fresh, "srv", "# extra");
	one_comment(name, "upgrade in turns", fresh2, "b", "# c2");
	shcl_free(d); shcl_free(base); shcl_free(over); shcl_free(fresh); shcl_free(fresh2);
	shcl_upgraded_free(&up); shcl_upgraded_free(&up2);
}

// A comment between a header and its raw block is the field's right after the load, and is written right above the header (2026122420095423). Same fixture in every runner.
static void comment_above_raw_block(void) {
	const char *text = "port: 80\n\nmotd:\n\t# shown\n\t~~~\n\thi\n\t~~~\n", *want = "port: 80\n\n# shown\nmotd:\n";
	const char *name = "a_comment_above_a_raw_block_is_its_fields";
	shcl_doc *d = shcl_parse(text, strlen(text));
	if (!d) { fprintf(stderr, "out of memory\n"); exit(2); }
	one_comment(name, "motd", d, "motd", "# shown");
	shcl_str *cs, got = shcl_to_canonical(d);
	if (shcl_comments(d, "port", 4, &cs)) fail(name, "port has a comment");
	if (got.n < strlen(want) || memcmp(got.p, want, strlen(want))) fail(name, "canonical text");
	shcl_free(d);
}

// A field set under a section's last comment and removed after a save leaves the comment, when a blank sets it off (2026122423582727). The blank that ends a file isn't kept, so the last text's comment goes. Same fixture in every runner.
static void new_field_leaves_set_off_comment(void) {
	static const char *const texts[] = {
		"srv:\n\tport: 80\n\t# tls: true\n\ndb: 1\n",
		"srv:\n\tport: 80\n\n\t# tls: true\ndb: 1\n",
		"srv:\n\t# tls: true\n\ndb: 1\n",
		"srv:\n\tport: 80\n\t# tls: true\n\n",
	};
	for (size_t i = 0; i < 4; i++) for (int note = 0; note < 2; note++) {
		int kept = 0;
		shcl_str saved = {0};
		shcl_doc *d = shcl_parse_keep_lines(texts[i], strlen(texts[i]), SHCL_STANDARD);
		if (!d) { fprintf(stderr, "out of memory\n"); exit(2); }
		if (note) shcl_set_comment(d, "srv.host", 8, "note", 4);
		else shcl_set_string(d, "srv.host", 8, "x", 1);
		if (shcl_to_text_keep_lines(d, &saved, &kept) != SHCL_SAVE_OK || !kept) fail("a_new_field_leaves_a_set_off_comment", "the lines weren't kept");
		shcl_doc *back = shcl_parse_keep_lines(saved.p, saved.n, SHCL_STANDARD);
		if (!back) { fprintf(stderr, "out of memory\n"); exit(2); }
		shcl_remove(back, "srv.host", 8);
		shcl_str got = shcl_to_canonical(back);
		const char *note_line = "# tls: true\n";
		int found = 0; // got isn't NUL-terminated
		for (size_t k = 0; !found && k + strlen(note_line) <= got.n; k++) found = memcmp(got.p + k, note_line, strlen(note_line)) == 0;
		if (found != (i < 3)) fail("a_new_field_leaves_a_set_off_comment", texts[i]);
		shcl_free(back);
		shcl_free(d);
	}
}

// A set in a file straight from init changes that line only, though init writes an optional key as a comment between 2 lines of its block (2026122416312715). Same fixture in every runner.
static void set_in_init_file_keeps_lines(void) {
	const char *schema = "field: srv.host\n\ttype: string\n\trequired: yes\nfield: srv.size\n\ttype: int\nfield: srv.port\n\ttype: int\n\trequired: yes\n";
	const char *was = "srv.port:\n", *now = "srv.port: 80\n";
	int ok = 0, kept = 0;
	shcl_doc *sd = shcl_parse(schema, strlen(schema));
	if (!sd) { fprintf(stderr, "out of memory\n"); exit(2); }
	shcl_str text = shcl_generate(sd, 0, &ok), got = {0};
	shcl_doc *d = shcl_parse_keep_lines(text.p, text.n, SHCL_STANDARD);
	char *want = (char *)malloc(text.n + strlen(now) + 1);
	if (!ok || !d || !want) { fprintf(stderr, "out of memory\n"); exit(2); }
	memcpy(want, text.p, text.n); want[text.n] = 0;
	char *at = strstr(want, was);
	if (!at || !strstr(want, "# srv.size:\n")) fail("a_set_in_an_init_file_keeps_its_lines", want);
	else {
		size_t head = (size_t)(at - want), tail = text.n - head - strlen(was);
		memcpy(at, now, strlen(now));
		memcpy(at + strlen(now), text.p + head + strlen(was), tail);
		shcl_set_int(d, "srv.port", 8, 80);
		if (shcl_to_text_keep_lines(d, &got, &kept) != SHCL_SAVE_OK || !kept || !same_text(got, want, head + strlen(now) + tail)) fail("a_set_in_an_init_file_keeps_its_lines", "the set rewrote other lines");
	}
	free(want);
	shcl_free(d); shcl_free(sd);
}

// Every past case of a comment an edit put in the wrong place, as a fixed
// text (2026110616475903). A row's texts stay until its documents go.
static void placement_table(const char *corpus) {
	char path[4096]; snprintf(path, sizeof path, "%s/placement.txt", corpus);
	size_t flen; char *file = read_file(path, &flen);
	if (!file) { fail("placement.txt", "missing"); return; }
	if (flen && file[flen - 1] == '\n') flen--;
	char **lines; size_t nl = split_lines(file, flen, &lines);
	size_t rows = 0;
	for (size_t r = 0; r < nl; r++) {
		if (strncmp(lines[r], ":: row ", 7) != 0) continue;
		const char *name = lines[r] + 7;
		size_t end = r + 1;
		while (end < nl && strncmp(lines[end], ":: row ", 7) != 0) end++;
		rows++;
		char *before = NULL, *expected = NULL, *keep = NULL;
		size_t blen = 0, elen = 0, klen = 0;
		int merges = 0;
		for (size_t s = r + 1; s < end; s++) {
			if (!placement_marker(lines[s])) continue;
			size_t to = s + 1;
			while (to < end && !placement_marker(lines[to])) to++;
			const char *kind = lines[s] + 3;
			if (!strcmp(kind, "before")) { free(before); before = placement_text(lines, s + 1, to, &blen); }
			else if (!strcmp(kind, "expected")) { free(expected); expected = placement_text(lines, s + 1, to, &elen); }
			else if (!strcmp(kind, "keep")) { free(keep); keep = placement_text(lines, s + 1, to, &klen); }
			else if (!strcmp(kind, "merge")) merges = 1;
			else if (strcmp(kind, "ops") != 0) fail(name, "unknown placement.txt section");
		}
		if (!before) before = placement_text(lines, 0, 0, &blen);
		if (!expected) expected = placement_text(lines, 0, 0, &elen);
		if (keep && merges) fail(name, "a merge row has no keep text");
		shcl_doc *d = shcl_parse(before, blen);
		shcl_doc *kd = shcl_parse_keep_lines(before, blen, SHCL_STANDARD);
		char **layers = NULL; size_t nlayers = 0;
		for (size_t s = r + 1; s < end; s++) {
			if (!placement_marker(lines[s])) continue;
			size_t to = s + 1;
			while (to < end && !placement_marker(lines[to])) to++;
			const char *kind = lines[s] + 3;
			size_t tlen;
			if (!strcmp(kind, "merge")) {
				layers = xrealloc(layers, (nlayers + 1) * sizeof *layers);
				char *text = layers[nlayers++] = placement_text(lines, s + 1, to, &tlen);
				shcl_doc *l = shcl_parse(text, tlen);
				shcl_merge(d, l);
				shcl_free(l);
			} else if (!strcmp(kind, "ops")) {
				char *ops = placement_text(lines, s + 1, to, &tlen);
				char **olines; size_t nol = split_lines(ops, tlen, &olines);
				for (size_t li = 0; li < nol; li++) {
					if (blank_op(olines[li]) || comment_op(olines[li])) continue;
					// The op is split in place, so each document gets its own copy.
					size_t on = strlen(olines[li]);
					char *op2 = xrealloc(NULL, on + 1);
					memcpy(op2, olines[li], on + 1);
					apply_op_c(d, olines[li]);
					apply_op_c(kd, op2);
					free(op2);
				}
				free(olines); free(ops);
			}
		}
		shcl_str got = shcl_to_canonical(d);
		if (!same_text(got, expected, elen)) {
			fail(name, "canonical text");
			fprintf(stderr, "got:\n%.*s", (int)got.n, got.p);
		} else {
			shcl_doc *again = shcl_parse(got.p, got.n);
			if (!same_text(shcl_to_canonical(again), expected, elen)) fail(name, "expected text is not a fmt fixpoint");
			shcl_free(again);
		}
		if (keep && !merges) {
			int kept = 0;
			shcl_str kt = text_kept(kd, &kept);
			if (!same_text(kt, keep, klen)) {
				fail(name, "kept text");
				fprintf(stderr, "got:\n%.*s", (int)kt.n, kt.p);
			}
		}
		shcl_free(kd); shcl_free(d);
		for (size_t i = 0; i < nlayers; i++) free(layers[i]);
		free(layers); free(before); free(expected); free(keep);
	}
	if (!rows) fail("placement.txt", "no rows");
	free(lines); free(file);
}

#ifndef _WIN32
// Runs one validation and reports back through the return value, so a stack
// overflow inside it is a crashed run rather than a quiet pass.
static void *validate_on_small_stack(void *unused) {
	(void)unused;
	const char *doc = "port: 8080\n";
	const char *sch = "field: port\n\ttype: int\n\trequired: yes\n";
	shcl_doc *d = shcl_parse(doc, strlen(doc));
	shcl_doc *s = shcl_parse(sch, strlen(sch));
	shcl_validation *v = shcl_validate(d, s);
	size_t n = shcl_validation_count(v);
	shcl_validation_free(v);
	shcl_free(s);
	shcl_free(d);
	return n == 0 ? (void *)1 : NULL;
}
#endif

// A document at the depth cap, with a comment at each level when asked. It is
// already canonical, so a clean round trip gives the same bytes back.
static char *deep_doc(size_t *len, int comments) {
	size_t levels = SHCL_MAX_DEPTH - 1, cap = (levels + 1) * (levels + 32), n = 0;
	char *t = xrealloc(NULL, cap);
	for (size_t i = 0; i < levels; i++) {
		if (comments) {
			memset(t + n, '\t', i); n += i;
			// codeql[cpp/overflowing-snprintf] cap is levels squared plus 33 a level, more than the tabs and both lines take
			n += (size_t)snprintf(t + n, cap - n, "# c%zu\n", i);
		}
		memset(t + n, '\t', i); n += i;
		// codeql[cpp/overflowing-snprintf] cap is levels squared plus 33 a level, more than the tabs and both lines take
		n += (size_t)snprintf(t + n, cap - n, "k%zu:\n", i);
	}
	memset(t + n, '\t', levels); n += levels;
	n += (size_t)snprintf(t + n, cap - n, "leaf: 1\n");
	*len = n;
	return t;
}

enum { DEEP_FMT, DEEP_MERGE, DEEP_WILDCARD, DEEP_MOUNTS, DEEP_GENERATE };

// Nonzero when the schema validates d with nothing to report.
static int deep_validates(shcl_doc *d, const char *schema) {
	shcl_doc *s = shcl_parse(schema, strlen(schema));
	shcl_validation *v = s ? shcl_validate(d, s) : NULL;
	int ok = v && shcl_validation_count(v) == 0;
	shcl_validation_free(v);
	shcl_free(s);
	return ok;
}

// A wildcard per level, read and validated: one leaf, nothing to report.
static int deep_wildcards(shcl_doc *d) {
	size_t cap = SHCL_MAX_DEPTH * 2 + 16, n = 0;
	char *path = xrealloc(NULL, cap);
	for (size_t i = 0; i < SHCL_MAX_DEPTH; i++) { if (i) path[n++] = '.'; path[n++] = '*'; }
	int ok = shcl_count(d, path, n) == 1;
	char *schema = xrealloc(NULL, n + 16);
	snprintf(schema, n + 16, "field: %.*s\n", (int)n, path);
	ok = ok && deep_validates(d, schema);
	free(schema);
	free(path);
	return ok;
}

// 512 distinct fragments in one chain, since a re-entered name cuts at once
// and only a chain that long reaches the depth cut. The output names each
// field, and the cut fragment in the trailing note.
static int deep_generate(void) {
	size_t cap = (SHCL_MAX_DEPTH + 1) * 64, n = 0;
	char *g = xrealloc(NULL, cap);
	n += (size_t)snprintf(g + n, cap - n, "field: a\n\tinherits: f0\n");
	for (size_t k = 0; k < SHCL_MAX_DEPTH; k++) {
		// codeql[cpp/overflowing-snprintf] cap is 64 a fragment, more than its two or three lines take
		n += (size_t)snprintf(g + n, cap - n, "fragment: f%zu\n\tfield: b\n", k);
		// codeql[cpp/overflowing-snprintf] cap is 64 a fragment, more than its two or three lines take
		if (k + 1 < SHCL_MAX_DEPTH) n += (size_t)snprintf(g + n, cap - n, "\t\tinherits: f%zu\n", k + 1);
	}
	shcl_doc *s = shcl_parse(g, n);
	int ok = s && shcl_diag_count(s) == 0;
	if (ok) {
		int gen_ok = 0;
		shcl_str out = shcl_generate(s, 1, &gen_ok);
		size_t lines = 0;
		for (size_t i = 0; i + 1 < out.n; i++) if (out.p[i] == '\n' && out.p[i + 1] == '#') lines++;
		ok = gen_ok && lines >= SHCL_MAX_DEPTH;
	}
	shcl_free(s);
	free(g);
	return ok;
}

// Parses and formats the document at the depth cap. DEEP_MERGE lays it over
// an empty document instead, which clones it, and the same tree without its
// comments over that, which walks every level and changes nothing. The other
// ops read, validate or generate in between, each through a walk that goes
// one level a step. Nonzero when every step was clean; a stack overflow
// crashes the run instead.
static int deep_round_trip(int op) {
	size_t n, bn;
	char *t = deep_doc(&n, 1);
	shcl_doc *d = op == DEEP_MERGE ? shcl_new() : shcl_parse(t, n);
	int ok = d && shcl_diag_count(d) == 0;
	if (ok && op == DEEP_MERGE) {
		char *bare = deep_doc(&bn, 0);
		shcl_doc *o = shcl_parse(t, n), *b = shcl_parse(bare, bn);
		ok = o && b && shcl_diag_count(o) == 0 && shcl_diag_count(b) == 0;
		if (ok) { shcl_merge(d, o); shcl_merge(d, b); }
		shcl_free(b); shcl_free(o); free(bare);
	}
	if (ok && op == DEEP_WILDCARD) ok = deep_wildcards(d);
	// A fragment that mounts itself under every child, which the
	// unknown-field sweep then follows one mount a level.
	if (ok && op == DEEP_MOUNTS) ok = deep_validates(d, "field: k0\n\tinherits: f\nfragment: f\n\tfield: *\n\t\tinherits: f\n");
	if (ok && op == DEEP_GENERATE) ok = deep_generate();
	if (ok) {
		shcl_str out = shcl_to_canonical(d);
		ok = out.n == n + sizeof SHCL_STAMP_LINE && memcmp(out.p, t, n) == 0 && memcmp(out.p + n, SHCL_STAMP_LINE "\n", sizeof SHCL_STAMP_LINE) == 0;
	}
	shcl_free(d);
	free(t);
	return ok;
}

#ifdef _WIN32
static DWORD WINAPI deep_on_small_stack(LPVOID op) { return deep_round_trip(*(const int *)op) ? 1 : 0; }
#else
static void *deep_on_small_stack(void *op) { return deep_round_trip(*(const int *)op) ? (void *)1 : NULL; }
#endif

// Runs deep_round_trip on a 64 KB thread, or the platform's smallest when that
// is larger. Nonzero when it finished clean.
static int deep_on_64_kb(int op, const char *at) {
	size_t small = 64 * 1024;
	int ok = 0;
#ifdef _WIN32
	HANDLE th = CreateThread(NULL, small, deep_on_small_stack, &op, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
	if (!th) { fail(at, "cannot start a 64 KB thread"); return 0; }
	DWORD res = 0;
	WaitForSingleObject(th, INFINITE);
	ok = GetExitCodeThread(th, &res) && res == 1;
	CloseHandle(th);
#else
	pthread_attr_t at_;
	pthread_t th;
	long floorBytes = sysconf(_SC_THREAD_STACK_MIN);
	if (floorBytes > 0 && (size_t)floorBytes > small) small = (size_t)floorBytes;
	if (pthread_attr_init(&at_) != 0 || pthread_attr_setstacksize(&at_, small) != 0) {
		fail(at, "cannot make a 64 KB thread attribute");
	} else if (pthread_create(&th, &at_, deep_on_small_stack, &op) != 0) {
		fail(at, "cannot start a 64 KB thread");
	} else {
		void *res = NULL;
		pthread_join(th, &res);
		ok = res != NULL;
	}
	pthread_attr_destroy(&at_);
#endif
	return ok;
}

#ifdef _WIN32
static int text_is(const char *path, const char *want) {
	size_t n; char *t = read_file(path, &n);
	int same = t && n == strlen(want) && memcmp(t, want, n) == 0;
	free(t);
	return same;
}

static void seed(const char *path, const char *text) {
	FILE *f = fopen(path, "wb");
	if (!f || fputs(text, f) == EOF || fclose(f) != 0) fail("publish", "seed write failed");
}

static int there(const char *path) { return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES; }

static DWORD WINAPI close_later(LPVOID hold) {
	Sleep(20);
	CloseHandle((HANDLE)hold);
	return 0;
}

// A save always puts its temp file beside the target, so these call the
// publish directly.
static void publish_failures(void) {
	char dir[256], x[272], y[272], target[300], tmp[300], backup[300], cmd[700];
	wchar_t wtarget[320], wtmp[320];
	snprintf(dir, sizeof dir, "%s\\shcl-publish-%ld", tmp_root(), (long)getpid());
	snprintf(x, sizeof x, "%s\\x", dir);
	snprintf(y, sizeof y, "%s\\y", dir);
	if (_mkdir(dir) != 0 || _mkdir(x) != 0 || _mkdir(y) != 0) fail("publish", "mkdir failed");
	// Taking add-file away from the target's folder, with the temp file in
	// another, lets ReplaceFile move the old file out to the backup and then
	// refuses the new one its place: error 1177, with nothing at the target.
	// Neither the move nor putting the old file back can get in either.
	snprintf(target, sizeof target, "%s\\t.shcl", y);
	snprintf(tmp, sizeof tmp, "%s\\.t.shcl.tmp1.0", x);
	snprintf(backup, sizeof backup, "%s\\.t.shcl.bak1.0", x);
	seed(target, "old\n");
	seed(tmp, "new\n");
	MultiByteToWideChar(CP_UTF8, 0, target, -1, wtarget, 320);
	MultiByteToWideChar(CP_UTF8, 0, tmp, -1, wtmp, 320);
	snprintf(cmd, sizeof cmd, "icacls \"%s\" /deny *S-1-1-0:(WD) >nul", y);
	if (system(cmd) != 0) fail("publish", "icacls deny failed");
	// The hosted runner's administrator is let through anyway, and the case
	// cannot be set up there.
	char probe[300], probed[300];
	snprintf(probe, sizeof probe, "%s\\probe", x);
	snprintf(probed, sizeof probed, "%s\\probe", y);
	seed(probe, "");
	int let_in = MoveFileExA(probe, probed, 0) != 0;
	int published = let_in ? 0 : shcl_publish_file(wtmp, wtarget);
	snprintf(cmd, sizeof cmd, "icacls \"%s\" /remove:d *S-1-1-0 >nul", y);
	if (system(cmd) != 0) fail("publish", "icacls remove failed");
	remove(probe); remove(probed);
	if (let_in) printf("conformance: skipping the failed-publish fixture (a move into a denied folder went through)\n");
	else if (published) fail("publish", "the publish went through");
	else if (text_is(target, "old\n")) {
		if (there(tmp)) fail("publish", "the temp file was left");
	} else {
		if (there(target)) fail("publish", "target holds neither text");
		if (!text_is(backup, "old\n")) fail("publish", "the old file is not at the backup name");
		if (!text_is(tmp, "new\n")) fail("publish", "the new text is not in the temp file");
	}
	remove(target); remove(tmp); remove(backup);
	// Anything holding the temp file open without delete sharing fails the
	// replace and the move both, the way a scanner looking at a fresh file
	// does. A hold that ends in a few milliseconds must not fail the save.
	snprintf(target, sizeof target, "%s\\t.shcl", x);
	snprintf(backup, sizeof backup, "%s\\.t.shcl.bak1.0", x);
	seed(target, "old\n");
	seed(tmp, "new\n");
	MultiByteToWideChar(CP_UTF8, 0, target, -1, wtarget, 320);
	HANDLE hold = CreateFileW(wtmp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hold == INVALID_HANDLE_VALUE) fail("publish", "could not hold the temp file open");
	HANDLE freer = CreateThread(NULL, 0, close_later, hold, 0, NULL);
	if (!freer) fail("publish", "thread failed");
	if (!shcl_publish_file(wtmp, wtarget)) fail("publish", "a brief hold failed the publish");
	if (freer) { WaitForSingleObject(freer, INFINITE); CloseHandle(freer); }
	if (!text_is(target, "new\n")) fail("publish", "a brief hold: the target was not replaced");
	if (there(tmp) || there(backup)) fail("publish", "a brief hold: the temp or the backup was left behind");
	remove(target); remove(tmp); remove(backup);
	rmdir(x); rmdir(y); rmdir(dir);
}

// The file's DACL as SDDL into out. 0 when it cannot be read.
static int dacl_sddl(const char *path, char *out, size_t cap) {
	wchar_t *w = shcl_widen(path);
	if (!w) return 0;
	DWORD need = 0;
	GetFileSecurityW(w, DACL_SECURITY_INFORMATION, NULL, 0, &need);
	PSECURITY_DESCRIPTOR sd = need ? malloc(need) : NULL;
	char *s = NULL;
	int ok = sd && GetFileSecurityW(w, DACL_SECURITY_INFORMATION, sd, need, &need)
		&& ConvertSecurityDescriptorToStringSecurityDescriptorA(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &s, NULL)
		&& strlen(s) < cap;
	if (ok) strcpy(out, s);
	if (s) LocalFree(s);
	free(sd);
	free(w);
	return ok;
}

static int under_wine(void) {
	HMODULE m = GetModuleHandleW(L"ntdll.dll");
	return m && GetProcAddress(m, "wine_get_version") != NULL;
}

typedef struct { const char *path; volatile LONG stop; char last[2048]; } DaclPoll;

static DWORD WINAPI dacl_poller(LPVOID arg) {
	DaclPoll *p = (DaclPoll *)arg;
	char got[sizeof p->last];
	while (!InterlockedCompareExchange(&p->stop, 0, 0))
		if (dacl_sddl(p->path, got, sizeof got)) memcpy(p->last, got, sizeof got);
	return 0;
}

// A save over a file whose DACL is narrower than its directory's must not put
// the new text under the directory's. Holding the target without delete
// sharing fails the publish on every try, which keeps the temp file there long
// enough for a poller to read its DACL. Same fixture in every runner.
static void temp_takes_the_targets_dacl(void) {
	if (under_wine()) {
		printf("conformance: skipping the temp-file DACL fixture (wine keeps no ACLs)\n");
		test_skip();
		return;
	}
	char dir[256], target[300], tmp[320], want[2048], got[2048], cmd[800];
	const char *user = getenv("USERNAME");
	snprintf(dir, sizeof dir, "%s\\shcl-dacl-%ld", tmp_root(), (long)getpid());
	if (_mkdir(dir) != 0) fail("dacl", "mkdir failed");
	snprintf(cmd, sizeof cmd, "icacls \"%s\" /grant *S-1-5-32-545:(OI)(CI)(R) >nul", dir);
	if (system(cmd) != 0) fail("dacl", "icacls on the directory failed");
	const char *names[2] = { "a.shcl", "b.shcl" }, *prefixes[2] = { "D:P", "D:AI" };
	char acls[2][300];
	snprintf(acls[0], sizeof acls[0], "/inheritance:r /grant:r \"%s:(F)\"", user ? user : "");
	snprintf(acls[1], sizeof acls[1], "/grant *S-1-5-19:(R)");
	for (int i = 0; i < 2; i++) {
		snprintf(target, sizeof target, "%s\\%s", dir, names[i]);
		snprintf(tmp, sizeof tmp, "%s\\.%s.tmp%ld.0", dir, names[i], (long)getpid());
		seed(target, "a: 1\n");
		// The precision keeps gcc from sizing acls[i] as the whole array.
		snprintf(cmd, sizeof cmd, "icacls \"%s\" %.*s >nul", target, (int)sizeof acls[i] - 1, acls[i]);
		if (system(cmd) != 0) fail("dacl", "icacls on the file failed");
		if (!dacl_sddl(target, want, sizeof want) || strncmp(want, prefixes[i], strlen(prefixes[i])) != 0) {
			fprintf(stderr, "FAIL dacl: %s: the fixture did not take: %s\n", names[i], want);
			nfail++;
			continue;
		}
		wchar_t *wt = shcl_widen(target);
		HANDLE hold = wt ? CreateFileW(wt, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
		free(wt);
		if (hold == INVALID_HANDLE_VALUE) { fail("dacl", "hold failed"); continue; }
		DaclPoll poll = { tmp, 0, "" };
		HANDLE poller = CreateThread(NULL, 0, dacl_poller, &poll, 0, NULL);
		if (!poller) fail("dacl", "thread failed");
		int saved = shcl_write_file_atomic(target, "a: 2\n", 5, NULL);
		InterlockedExchange(&poll.stop, 1);
		if (poller) { WaitForSingleObject(poller, INFINITE); CloseHandle(poller); }
		CloseHandle(hold);
		if (saved) fail("dacl", "a save over a held file went through");
		if (!poll.last[0]) fail("dacl", "the temp file was never seen");
		else if (strcmp(poll.last, want) != 0) {
			fprintf(stderr, "FAIL dacl: %s: the temp file's DACL is %s, want %s\n", names[i], poll.last, want);
			nfail++;
		}
		DIR *dd = opendir(dir); const struct dirent *de;
		while (dd && (de = readdir(dd)))
			if (strstr(de->d_name, ".tmp") || strstr(de->d_name, ".bak")) {
				fprintf(stderr, "FAIL dacl: %s: left behind: %s\n", names[i], de->d_name);
				nfail++;
			}
		if (dd) closedir(dd);
		if (!shcl_write_file_atomic(target, "a: 2\n", 5, NULL)) fail("dacl", "a save over an unheld file failed");
		if (!dacl_sddl(target, got, sizeof got) || strcmp(got, want) != 0) {
			fprintf(stderr, "FAIL dacl: %s: the saved file's DACL is %s, want %s\n", names[i], got, want);
			nfail++;
		}
	}
	char fresh[300], plain[300], b[300];
	snprintf(fresh, sizeof fresh, "%s\\n.shcl", dir);
	snprintf(plain, sizeof plain, "%s\\p.shcl", dir);
	snprintf(b, sizeof b, "%s\\b.shcl", dir);
	if (!shcl_write_file_atomic(fresh, "a: 2\n", 5, NULL)) fail("dacl", "a save to a new file failed");
	seed(plain, "a: 2\n");
	if (!dacl_sddl(plain, want, sizeof want)) fail("dacl", "the plain file's DACL could not be read");
	else if (!dacl_sddl(fresh, got, sizeof got) || strcmp(got, want) != 0) {
		fprintf(stderr, "FAIL dacl: a new file's DACL is %s, want %s\n", got, want);
		nfail++;
	}
	size_t fn = 0, bn = 0;
	char *ft = read_file(fresh, &fn), *bt = read_file(b, &bn);
	if (!ft || !bt || fn != bn || memcmp(ft, bt, fn) != 0) fail("dacl", "an overwrite and a create wrote different bytes");
	free(ft); free(bt);
	// With no DACL to copy, the create still goes through, with the
	// directory's.
	char copied[300], missing[300];
	snprintf(copied, sizeof copied, "%s\\c.shcl", dir);
	snprintf(missing, sizeof missing, "%s\\missing.shcl", dir);
	wchar_t *wc = shcl_widen(copied), *wm = shcl_widen(missing);
	int cfd = wc && wm ? shcl_create_like(wm, wc) : -1;
	free(wc); free(wm);
	if (cfd < 0) fail("dacl", "a create with no DACL to copy failed");
	else close(cfd);
	if (!dacl_sddl(copied, got, sizeof got) || strcmp(got, want) != 0) {
		fprintf(stderr, "FAIL dacl: a temp file with no DACL to copy has %s, want %s\n", got, want);
		nfail++;
	}
	DIR *dd = opendir(dir); const struct dirent *de;
	while (dd && (de = readdir(dd))) if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0) {
		char left[600]; snprintf(left, sizeof left, "%s\\%s", dir, de->d_name); remove(left);
	}
	if (dd) closedir(dd);
	rmdir(dir);
}
#endif

/* The sequence fixture's generator: xorshift64* on a fixed seed, so every
   runner builds the same documents and the same steps. */
static uint64_t seq_s;
static size_t seq_below(size_t n) {
	uint64_t x = seq_s;
	x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
	seq_s = x;
	return (size_t)((x * 0x2545F4914F6CDD1DULL) % n);
}
typedef struct { char *p; size_t n, cap; } SeqBuf;
static void seq_put(SeqBuf *b, const char *s, size_t n) {
	if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = xrealloc(b->p, b->cap); }
	memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0;
}
static void seq_puts(SeqBuf *b, const char *s) { seq_put(b, s, strlen(s)); }
/* What a document has from the system, for a test that bounds it. */
static size_t doc_bytes(const shcl_doc *doc) {
	size_t n = 0;
	for (const ShclBlock *b = doc->arena.head; b; b = b->next) n += b->cap;
	for (const ShclBlock *b = doc->scratch.head; b; b = b->next) n += b->cap;
	return n;
}
static void seq_num(SeqBuf *b, size_t n) { char t[24]; snprintf(t, sizeof t, "%zu", n); seq_puts(b, t); }
static void seq_line(SeqBuf *b, const char *before, size_t n, const char *after) { seq_puts(b, before); seq_num(b, n); seq_puts(b, after); }
static const char *const seq_names[] = {"a", "b", "m"};

/* Lines that have comments and blanks somewhere a later step can move them:
   comments at every depth, empty and reopened blocks, a same-line fence with a
   comment after an empty binding, and misplaced lines kept as written, one of
   them among a list's elements. */
static void seq_doc(SeqBuf *b) {
	b->n = 0; seq_put(b, "", 0);
	size_t depth = 0;
	for (size_t n = 1 + seq_below(10); n > 0; n--) {
		size_t r = seq_below(6);
		if (r == 0) depth = 0;
		else if (r == 1) { if (depth) depth--; }
		else if (r == 2) { if (depth < 3) depth++; }
		char ind[4];
		memset(ind, '\t', depth); ind[depth] = 0;
		const char *name = seq_names[seq_below(3)];
		switch (seq_below(10)) {
		case 0: seq_puts(b, ind); seq_puts(b, "# c"); seq_num(b, seq_below(3)); break;
		case 1: break;
		case 2: seq_puts(b, ind); seq_puts(b, name); seq_puts(b, ":"); break;
		case 3: seq_puts(b, ind); seq_puts(b, name); seq_puts(b, ": "); seq_num(b, seq_below(3)); break;
		case 4:
			seq_puts(b, ind); seq_puts(b, name); seq_puts(b, ": ```x  # t\n");
			seq_puts(b, ind); seq_puts(b, "\tbody\n"); seq_puts(b, ind); seq_puts(b, "\t```");
			break;
		case 5: seq_puts(b, ind); seq_puts(b, name); seq_puts(b, ": "); seq_num(b, seq_below(3)); seq_puts(b, "  # t"); break;
		case 6: seq_puts(b, ind); seq_puts(b, name); seq_puts(b, "."); seq_puts(b, name); seq_puts(b, ": 1"); break;
		case 7: seq_puts(b, ind); seq_puts(b, " "); seq_puts(b, name); seq_puts(b, ": "); seq_num(b, seq_below(3)); break;
		case 8:
			seq_puts(b, ind); seq_puts(b, name); seq_puts(b, ":\n");
			seq_puts(b, ind); seq_puts(b, "\t- 1\n"); seq_puts(b, ind); seq_puts(b, " x: 1\n");
			seq_puts(b, ind); seq_puts(b, "\t- 2");
			break;
		default: seq_puts(b, ind); seq_puts(b, "\t# deep"); break;
		}
		seq_puts(b, "\n");
	}
}

/* A line refused only for where it sits, as one code. An edit around it can
   change which it gets, and it stays kept either way. Removing the field
   before an E008 item under a field with a value leaves it E011. A misplaced
   line is the same, as its own code: it's E018 under a kept E012 line and
   E012 elsewhere, so moving the line above it changes it. */
static const char *placed(const char *code) {
	static const char *const where[] = {"E001", "E003", "E007", "E008", "E011"};
	for (size_t i = 0; i < sizeof where / sizeof where[0]; i++)
		if (strcmp(code, where[i]) == 0) return "placed";
	if (strcmp(code, "E012") == 0 || strcmp(code, "E018") == 0) return "misplaced";
	return code;
}

/* Every error code `d` loads with, `of` loaded with at least as often, with
   placed's codes as one. */
static int no_new_errors(const shcl_doc *d, const shcl_doc *of) {
	for (size_t i = 0; i < shcl_diag_count(d); i++) {
		if (shcl_diag_severity(d, i) != SHCL_SEV_ERROR) continue;
		const char *code = placed(shcl_diag_code(d, i));
		size_t mine = 0, theirs = 0;
		for (size_t j = 0; j < shcl_diag_count(d); j++)
			mine += shcl_diag_severity(d, j) == SHCL_SEV_ERROR && strcmp(placed(shcl_diag_code(d, j)), code) == 0;
		for (size_t j = 0; j < shcl_diag_count(of); j++)
			theirs += shcl_diag_severity(of, j) == SHCL_SEV_ERROR && strcmp(placed(shcl_diag_code(of, j)), code) == 0;
		if (mine > theirs) return 0;
	}
	return 1;
}

/* On a base that loads clean, a new field saved with the lines kept writes
   every line of the base that is not blank, in order. A repeat the load
   folded away comes back too (20260925c item 1). A kept misplaced line is
   left out, since it turns into a comment once a new field above it would
   take it as a child. */
static int keeps_every_line(const char *base, size_t n) {
	shcl_doc *d = shcl_parse_keep_lines(base, n, SHCL_STANDARD);
	int ok = 1, kept = 0, clean = 1;
	for (size_t i = 0; i < shcl_diag_count(d); i++)
		if (shcl_diag_severity(d, i) == SHCL_SEV_ERROR) clean = 0;
	if (clean && shcl_set_int(d, "zz_new", 6, 1) == SHCL_SET_OK) {
		shcl_str t = text_kept(d, &kept);
		size_t at = 0;
		for (size_t p = 0; kept && ok && p < n;) {
			size_t e = p;
			while (e < n && base[e] != '\n') e++;
			size_t q = p;
			while (q < e && (base[q] == ' ' || base[q] == '\t')) q++;
			if (q < e) {
				ok = 0;
				while (!ok && at < t.n) {
					size_t te = at;
					while (te < t.n && t.p[te] != '\n') te++;
					ok = te - at == e - p && memcmp(t.p + at, base + p, e - p) == 0;
					at = te + 1;
				}
			}
			p = e + 1;
		}
	}
	shcl_free(d);
	return ok;
}

static int seq_comment(const char *p, size_t n) {
	size_t k = 0;
	while (k < n && p[k] == '\t') k++;
	return k < n && p[k] == '#';
}

/* The canonical form of the text's lines that are neither blank nor a
   comment, into out. */
static void seq_bare(const char *p, size_t n, SeqBuf *out) {
	out->n = 0; seq_put(out, "", 0);
	for (size_t at = 0; at < n;) {
		size_t e = at;
		while (e < n && p[e] != '\n') e++;
		if (e > at && !seq_comment(p + at, e - at)) { seq_put(out, p + at, e - at); seq_puts(out, "\n"); }
		at = e + 1;
	}
	shcl_doc *d = shcl_parse(out->p, out->n);
	shcl_str c = shcl_to_canonical(d);
	out->n = 0; seq_put(out, c.p, c.n);
	shcl_free(d);
}

/* A kept line the settle turned into a comment is still the user's line, so
   shcl_clear_comments and a remove beside it leave it (design.md, Kept lines
   under edits). The canonical text writes it as a comment, and the reload
   takes it like one, so the two cannot agree (20260926 item 2). True when
   that is all that differs: the reload's comment lines are some of the
   document's, in order, and without comment and blank lines the two load as
   one document. A comment the reload took can also take a blank with it, step
   the comments after it back a level, or leave a kept line heading the block
   below, so the rest is compared as documents. A check of the target's
   comments missed one below the target (2026100506223902). */
static int reload_took_only_comments(const char *lp, size_t ln, const char *bp, size_t bn) {
	size_t li = 0;
	for (size_t bi = 0; bi < bn;) {
		size_t be = bi;
		while (be < bn && bp[be] != '\n') be++;
		if (seq_comment(bp + bi, be - bi)) {
			size_t bt = bi;
			while (bt < be && bp[bt] == '\t') bt++;
			int found = 0;
			while (!found && li < ln) {
				size_t le = li, lt = li;
				while (le < ln && lp[le] != '\n') le++;
				while (lt < le && lp[lt] == '\t') lt++;
				found = seq_comment(lp + li, le - li) && le - lt == be - bt && memcmp(lp + lt, bp + bt, be - bt) == 0;
				li = le + 1;
			}
			if (!found) return 0;
		}
		bi = be + 1;
	}
	SeqBuf x = {0}, y = {0};
	seq_bare(lp, ln, &x);
	seq_bare(bp, bn, &y);
	int same = x.n == y.n && memcmp(x.p, y.p, x.n) == 0;
	free(x.p); free(y.p);
	return same;
}

/* A string read at the path that comes back unquoted and in brackets. A read
   of an array is never quoted, though shcl_quoted gives a one-element array
   its element's flag; an array's element never reads as the array's own
   bracket text, which is how one is told from a quoted "[x]". */
static int reads_bracketed(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_str r = shcl_read_string(d, path, plen);
	if (r.status != SHCL_GOOD || !r.value.n || r.value.p[0] != '[') return 0;
	if (!shcl_quoted(d, path, plen)) return 1;
	shcl_read_str_arr sa = shcl_read_string_array(d, path, plen);
	return sa.status == SHCL_GOOD && (sa.n != 1 || sa.values[0].n != r.value.n || memcmp(sa.values[0].p, r.value.p, r.value.n) != 0);
}

/* A list with a field under it. No load builds one, since that field line
   is kept and binds nothing (E001), and no edit or merge does either. It was
   the shape no text loaded back after an empty binding of its name
   (2026100511210900). */
static int list_with_field(shcl_doc *d) {
	shcl_str *ips; size_t ni = shcl_instance_paths(d, &ips);
	for (size_t i = 0; i < ni; i++) {
		shcl_str p = ips[i];
		shcl_str *kids;
		if (shcl_children(d, p.p, p.n, &kids) && reads_bracketed(d, p.p, p.n) && shcl_read_string_array(d, p.p, p.n).status == SHCL_GOOD) return 1;
	}
	return 0;
}

/* A merge or an edit leaves the document its own saved text reloads as,
   comments included, so the next step comes out the same whether or not the file
   was saved in between. Comments were filed one way by a load and another by a
   merge, a new child or the writer's fold three times in three days, and the
   text fixpoint cannot see it, since both placements are fixpoints. Same
   fixture in every runner. */
static void edits_and_merges_match_a_reload(void) {
	seq_s = 0x5EED0923C0DE0003ULL;
	SeqBuf base = {0}, layer = {0}, log = {0}, path = {0}, a = {0}, b = {0};
	int bad = 0;
	for (int i = 0; i < 3000 && !bad; i++) {
		seq_doc(&base);
		/* The same tree as a plain parse, with the text kept for the save
		   that keeps lines, which is checked after every step too. */
		shcl_doc *live = shcl_parse_keep_lines(base.p, base.n, SHCL_STANDARD);
		log.n = 0; seq_puts(&log, "base:\n"); seq_put(&log, base.p, base.n);
		if (!keeps_every_line(base.p, base.n)) {
			fprintf(stderr, "FAIL edits_and_merges: a new field moved or dropped a line at iteration %d:\n%s", i, log.p);
			nfail++; bad = 1;
		}
		for (size_t steps = 2 + seq_below(3); steps > 0 && !bad; steps--) {
			shcl_str t = shcl_to_canonical(live);
			shcl_doc *back = shcl_parse(t.p, t.n);
			shcl_str *paths; size_t np = shcl_paths(live, &paths);
			path.n = 0; seq_put(&path, "", 0);
			if (np == 0 || seq_below(3) == 0) {
				seq_puts(&path, seq_names[seq_below(3)]); seq_puts(&path, ".");
				seq_puts(&path, seq_names[seq_below(3)]);
			} else {
				shcl_str pick = paths[seq_below(np)];
				seq_put(&path, pick.p, pick.n);
			}
			char v[24]; snprintf(v, sizeof v, "v%zu", seq_below(3)); /* room for any size_t, or -Os warns */
			size_t op = seq_below(11);
			seq_doc(&layer);
			shcl_doc *docs[2] = {live, back};
			int applied = 0;
			for (int k = 0; k < 2; k++) {
				shcl_doc *d = docs[k];
				switch (op) {
				case 0: case 1: { shcl_doc *l = shcl_parse(layer.p, layer.n); shcl_merge(d, l); shcl_free(l); break; }
				case 2: applied += shcl_set_int(d, path.p, path.n, 7) == SHCL_SET_OK; break;
				case 3: applied += shcl_set_string(d, path.p, path.n, v, strlen(v)) == SHCL_SET_OK; break;
				case 4: applied += (int)shcl_remove(d, path.p, path.n); break;
				case 5: applied += shcl_set_comment(d, path.p, path.n, v, strlen(v)) == SHCL_SET_OK; break;
				case 6: applied += shcl_set_empty(d, path.p, path.n) == SHCL_SET_OK; break;
				case 7: applied += shcl_set_raw(d, path.p, path.n, "body", 4, v, strlen(v)) == SHCL_SET_OK; break;
				case 8: applied += shcl_set_int_default(d, path.p, path.n, 1) == SHCL_SET_OK; break;
				case 9: applied += (int)shcl_clear_comments(d, path.p, path.n); break;
				default: applied += (int)shcl_set_banner(d, strcmp(v, "v0") != 0); break;
				}
			}
			(void)applied;
			if (op <= 1) { seq_puts(&log, "merge:\n"); seq_put(&log, layer.p, layer.n); }
			else { seq_puts(&log, "op "); seq_num(&log, op); seq_puts(&log, " at "); seq_put(&log, path.p, path.n); seq_puts(&log, "\n"); }
			if (list_with_field(live)) {
				fprintf(stderr, "FAIL edits_and_merges: a list with a field under it at iteration %d:\n%s", i, log.p);
				nfail++; bad = 1;
				shcl_free(back);
				break;
			}
			t = shcl_to_canonical(live); a.n = 0; seq_put(&a, t.p, t.n);
			t = shcl_to_canonical(back); b.n = 0; seq_put(&b, t.p, t.n);
			if ((a.n != b.n || memcmp(a.p, b.p, a.n) != 0) && !((op == 4 || op == 9) && reload_took_only_comments(a.p, a.n, b.p, b.n))) {
				fprintf(stderr, "FAIL edits_and_merges: a step on the document and on its reload differ at iteration %d:\n%s--- live\n%s--- reload\n%s", i, log.p, a.p, b.p);
				nfail++; bad = 1;
			}
			int kept = 0;
			shcl_str kt = text_kept(live, &kept);
			if (kept) {
				shcl_doc *kd = shcl_parse(kt.p, kt.n);
				shcl_str kc = shcl_to_canonical(kd);
				if (!bad && !tidy_stamp_is(kc, (shcl_str){a.p, a.n})) {
					fprintf(stderr, "FAIL edits_and_merges: kept lines reload as another document at iteration %d:\n%s--- wrote\n%.*s", i, log.p, (int)kt.n, kt.p);
					nfail++; bad = 1;
				}
				shcl_doc *bd = shcl_parse(base.p, base.n);
				if (!bad && !no_new_errors(kd, bd)) {
					fprintf(stderr, "FAIL edits_and_merges: kept lines load with a new error at iteration %d:\n%s--- wrote\n%.*s", i, log.p, (int)kt.n, kt.p);
					nfail++; bad = 1;
				}
				/* Every line the load dropped went out as written (20260926
				   item 1). */
				if (!bad && shcl_lost_count(kd) != shcl_lost_count(bd)) {
					fprintf(stderr, "FAIL edits_and_merges: kept lines lost a dropped line at iteration %d:\n%s--- wrote\n%.*s", i, log.p, (int)kt.n, kt.p);
					nfail++; bad = 1;
				}
				shcl_free(bd);
				shcl_free(kd);
			} else if (!bad && (kt.n != a.n || memcmp(kt.p, a.p, a.n) != 0)) {
				fprintf(stderr, "FAIL edits_and_merges: a save that kept no lines is not canonical at iteration %d:\n%s", i, log.p);
				nfail++; bad = 1;
			}
			shcl_free(back);
		}
		shcl_free(live);
	}
	free(base.p); free(layer.p); free(log.p); free(path.p); free(a.p); free(b.p);
}

/* The bytes of s are exactly w. */
static int str_is(shcl_str s, const char *w) { return s.n == strlen(w) && memcmp(s.p, w, s.n) == 0; }

/* s is w with the stamp a save writes after it, as for a text that names no
   format. */
static int stamped_is(shcl_str s, const char *w) {
	size_t n = strlen(w), sn = sizeof SHCL_STAMP_LINE;
	return s.n == n + sn && memcmp(s.p, w, n) == 0 && memcmp(s.p + n, SHCL_STAMP_LINE "\n", sn) == 0;
}

/* saved is text with the stamp a save writes: the same text, when it names
   this format, a newer one, or ends in a raw block left open, or one stamp
   line rewritten in place, or SHCL_STAMP_LINE added as the last line. */
static int only_the_stamp_differs(const char *text, size_t tn, shcl_str saved) {
	if (saved.n == tn && (tn == 0 || memcmp(saved.p, text, tn) == 0)) return 1;
	const char *eol = "\n";
	for (size_t i = 0; i + 1 < tn; i++) if (text[i] == '\r' && text[i + 1] == '\n') { eol = "\r\n"; break; }
	size_t en = strlen(eol), sn = sizeof SHCL_STAMP_LINE - 1;
	if (saved.n > tn && (tn == 0 || memcmp(saved.p, text, tn) == 0)) {
		const char *tail = saved.p + tn;
		size_t rest = saved.n - tn;
		if (tn && text[tn - 1] != '\n') {
			if (rest < en || memcmp(tail, eol, en) != 0) return 0;
			tail += en; rest -= en;
		}
		return rest == sn + en && memcmp(tail, SHCL_STAMP_LINE, sn) == 0 && memcmp(tail + sn, eol, en) == 0;
	}
	/* One line differs, a Format or stamp line that now names this format. */
	size_t a = 0, b = 0, diffs = 0;
	int ok = 1;
	while (a <= tn && b <= saved.n) {
		size_t ae = a, be = b;
		while (ae < tn && text[ae] != '\n') ae++;
		while (be < saved.n && saved.p[be] != '\n') be++;
		if (ae - a != be - b || memcmp(text + a, saved.p + b, ae - a) != 0) {
			diffs++;
			size_t ai = a, bi = b;
			while (ai < ae && (text[ai] == ' ' || text[ai] == '\t')) ai++;
			while (bi < be && (saved.p[bi] == ' ' || saved.p[bi] == '\t')) bi++;
			int was = (ae - ai >= sizeof SHCL_FORMAT_LINE_HEAD - 1 && memcmp(text + ai, SHCL_FORMAT_LINE_HEAD, sizeof SHCL_FORMAT_LINE_HEAD - 1) == 0)
				|| (ae - ai >= sizeof SHCL_STAMP_HEAD - 1 && memcmp(text + ai, SHCL_STAMP_HEAD, sizeof SHCL_STAMP_HEAD - 1) == 0);
			int now = (be - bi >= sizeof SHCL_FORMAT_LINE - 1 && memcmp(saved.p + bi, SHCL_FORMAT_LINE, sizeof SHCL_FORMAT_LINE - 1) == 0)
				|| (be - bi >= sizeof SHCL_STAMP_LINE - 1 && memcmp(saved.p + bi, SHCL_STAMP_LINE, sizeof SHCL_STAMP_LINE - 1) == 0);
			ok = ok && was && now;
		}
		if (ae == tn || be == saved.n) { if (ae != tn || be != saved.n) ok = 0; break; }
		a = ae + 1; b = be + 1;
	}
	return ok && diffs == 1;
}

/* A blank line a save that keeps lines kept above an added stamp is one the
   canonical form drops, so a canonical text with one before its stamp line
   equals want without it. */
static int tidy_stamp_is(shcl_str got, shcl_str want) {
	static const char blank[] = "\n\n" SHCL_STAMP_LINE "\n";
	size_t bn = sizeof blank - 1;
	if (got.n == want.n && memcmp(got.p, want.p, got.n) == 0) return 1;
	return got.n == want.n + 1 && got.n >= bn && memcmp(got.p + got.n - bn, blank, bn) == 0 && memcmp(got.p, want.p, got.n - bn + 1) == 0;
}

/* Both documents list the same paths in the same order. */
/* A setter's status agrees with shcl_check_set_path over generated
   documents: a path reason is what the path check gives for that path, a
   value reason comes with a path that checks OK, and a refusal writes
   nothing. The reference runs it over its fuzz soup; this runs it over the
   sequence fixture's documents and the setter soup, as the Python runner
   does. */
static void setter_status_agrees_with_the_path_check(void) {
	static const char *const alpha[] = { "\"", "'", "\\", "#", ",", "[", "]", "\r", "\n", " ", "\t", "\xc2\xa0", "a" };
	enum { NALPHA = sizeof alpha / sizeof alpha[0], NSOUP = 1 + NALPHA + NALPHA * NALPHA };
	static char soup[NSOUP][8];
	size_t ns = 0;
	soup[ns++][0] = 0;
	for (size_t x = 0; x < NALPHA; x++) {
		snprintf(soup[ns++], sizeof soup[0], "%s", alpha[x]);
		for (size_t y = 0; y < NALPHA; y++) snprintf(soup[ns++], sizeof soup[0], "%s%s", alpha[x], alpha[y]);
	}
	static const char *const tails[] = { "", "", "", "", ".kid", "(*)", "(7)", "..x" };
	const int64_t two[] = {1, 2}, three[] = {3};
	seq_s = 0x5EED57A71C0000D1ULL;
	SeqBuf text = {0}, path = {0}, before = {0};
	int seen[SHCL_SET_RAW_BLOCK + 1] = {0}, bad = 0;
	for (int i = 0; i < 3000 && !bad; i++) {
		seq_doc(&text);
		shcl_doc *d = shcl_parse(text.p, text.n);
		shcl_str *paths; size_t np = shcl_paths(d, &paths);
		path.n = 0; seq_put(&path, "", 0);
		if (np == 0 || seq_below(4) == 0) { seq_puts(&path, "new"); seq_num(&path, seq_below(3)); seq_puts(&path, ".k"); }
		else { shcl_str pick = paths[seq_below(np)]; seq_put(&path, pick.p, pick.n); }
		seq_puts(&path, tails[seq_below(8)]);
		const char *v = soup[seq_below(NSOUP)];
		size_t vn = strlen(v);
		shcl_set_status checked = shcl_check_set_path(d, path.p, path.n);
		shcl_str bt = shcl_to_canonical(d);
		before.n = 0; seq_put(&before, bt.p, bt.n);
		size_t op = seq_below(10);
		shcl_set_status got;
		switch (op) {
		case 0: got = shcl_set_int(d, path.p, path.n, 7); break;
		case 1: got = shcl_set_string(d, path.p, path.n, v, vn); break;
		case 2: got = shcl_set_literal(d, path.p, path.n, v, vn); break;
		case 3: got = shcl_set_comment(d, path.p, path.n, v, vn); break;
		case 4: { const char *info = soup[seq_below(NSOUP)]; got = shcl_set_raw(d, path.p, path.n, v, vn, info, strlen(info)); break; }
		case 5: got = shcl_set_int_array(d, path.p, path.n, two, 2); break;
		case 6: got = shcl_set_float(d, path.p, path.n, vn % 2 == 0 ? NAN : 1.5); break;
		case 7: got = shcl_set_literal_default(d, path.p, path.n, v, vn); break;
		case 8: got = shcl_set_int_array_default(d, path.p, path.n, three, 1); break;
		default: got = shcl_set_empty(d, path.p, path.n); break;
		}
		if ((size_t)got <= SHCL_SET_RAW_BLOCK) seen[got] = 1;
		shcl_set_status want = got <= SHCL_SET_UNDER_ARRAY ? got : SHCL_SET_OK;
		if (checked != want) {
			fprintf(stderr, "FAIL setter_status: iteration %d: op %zu at %s gave %s, check_set_path %s:\n%s", i, op, path.p, shcl_set_status_name(got), shcl_set_status_name(checked), text.p);
			nfail++; bad = 1;
		}
		shcl_str after = shcl_to_canonical(d);
		if (got != SHCL_SET_OK && (after.n != before.n || memcmp(after.p, before.p, after.n) != 0)) {
			fprintf(stderr, "FAIL setter_status: iteration %d: op %zu at %s gave %s and wrote:\n%s", i, op, path.p, shcl_set_status_name(got), text.p);
			nfail++; bad = 1;
		}
		shcl_free(d);
	}
	/* Guard: the documents still reach path and value reasons both. */
	static const shcl_set_status reach[] = {
		SHCL_SET_OK, SHCL_SET_BAD_PATH, SHCL_SET_WILDCARD, SHCL_SET_NO_SUCH_INDEX, SHCL_SET_MULTIPLE, SHCL_SET_UNDER_ARRAY,
		SHCL_SET_HAS_CHILDREN, SHCL_SET_NOT_FINITE, SHCL_SET_BAD_RAW_INFO, SHCL_SET_BAD_COMMENT, SHCL_SET_NOT_ONE_VALUE,
	};
	for (size_t k = 0; !bad && k < sizeof reach / sizeof reach[0]; k++)
		if (!seen[reach[k]]) { fprintf(stderr, "FAIL setter_status: never saw %s\n", shcl_set_status_name(reach[k])); nfail++; }
	free(text.p); free(path.p); free(before.p);
}

static int same_paths(shcl_doc *x, shcl_doc *y) {
	shcl_str *px, *py;
	size_t nx = shcl_paths(x, &px), ny = shcl_paths(y, &py);
	if (nx != ny) return 0;
	for (size_t i = 0; i < nx; i++) if (px[i].n != py[i].n || memcmp(px[i].p, py[i].p, px[i].n) != 0) return 0;
	return 1;
}

/* A file holding exactly text, and whether it still does. */
static void put_file(const char *path, const char *text) {
	// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
	FILE *f = fopen(path, "wb");
	if (!f) { fail("put_file", path); return; }
	fwrite(text, 1, strlen(text), f);
	fclose(f);
}
static void pin_mtime(const char *path, int64_t secs) {
#ifdef _WIN32
	/* SetFileTime, since msvcrt's _utime goes through local time, and in winter set a summer date an hour late, where the library and Rust read the file's own time (2026112914530390). PATH is absolute. */
	wchar_t *w = long_wide(path);
	HANDLE h = w ? CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL) : INVALID_HANDLE_VALUE;
	free(w);
	uint64_t t = (uint64_t)(secs * 10000000 + INT64_C(116444736000000000));
	FILETIME ft = {(DWORD)t, (DWORD)(t >> 32)};
	if (h == INVALID_HANDLE_VALUE || !SetFileTime(h, NULL, NULL, &ft)) fail("pin_mtime", path);
	if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
#else
	struct utimbuf times = {(time_t)secs, (time_t)secs};
	if (utime(path, &times) != 0) fail("pin_mtime", path);
#endif
}
/* The lines of text that don't start with `#`, so 2 upgrades that read the values alike compare equal whatever their stamp lines say. */
static void values_of(const char *text, size_t n, char *out, size_t cap) {
	size_t o = 0;
	for (size_t i = 0; i < n && o + 1 < cap;) {
		const char *nl = memchr(text + i, '\n', n - i);
		size_t e = nl ? (size_t)(nl - text) + 1 : n;
		if (text[i] != '#')
			for (size_t k = i; k < e && o + 1 < cap; k++) out[o++] = text[k];
		i = e;
	}
	out[o] = 0;
}
/* 2026-09-01, an mtime that leaves 2.0 the newest format. Without it, a text
   with no tells reads as this format, which leaves its errors as typed
   (2026111908444554). */
static const int64_t up_sep1 = 1788220800;
static int file_is(const char *path, const char *text) {
	size_t n = 0; shcl_file_status st;
	char *t = shcl_read_file(path, 0, &n, &st);
	int ok = t && n == strlen(text) && memcmp(t, text, n) == 0;
	free(t);
	return ok;
}

/* A migration's text starts with want. */
static int mig_starts(const shcl_migration *m, const char *want) {
	size_t n = strlen(want);
	return m->len >= n && memcmp(m->text, want, n) == 0;
}
/* A migration's text, loaded; a diagnostic on it fails the fixture at. */
static shcl_doc *mig_load(const shcl_migration *m, const char *at) {
	shcl_doc *d = shcl_parse(m->text, m->len);
	for (size_t i = 0; i < shcl_diag_count(d); i++) {
		shcl_str dm = shcl_diag_message(d, i);
		fprintf(stderr, "  line %zu: %s %.*s\n", shcl_diag_line(d, i), shcl_diag_code(d, i), (int)dm.n, dm.p);
		fail(at, "the migrated text loads with a diagnostic");
	}
	return d;
}

/* The from that was from_v2. */
static const char *v2_from(int v2) { return v2 ? "2.0" : NULL; }
/* An upgrade's text is exactly want. */
static int up_is(const shcl_upgraded *u, const char *want) {
	size_t n = strlen(want);
	return u->text && u->len == n && memcmp(u->text, want, n) == 0;
}
/* How many entries a directory has, and then nothing in it. */
static size_t dir_entries(const char *dir) {
	size_t n = 0;
	DIR *dd = opendir(dir); const struct dirent *de;
	while (dd && (de = readdir(dd))) n += strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0;
	if (dd) closedir(dd);
	return n;
}
static void dir_clear(const char *dir) {
	char p[512];
	DIR *dd = opendir(dir); const struct dirent *de;
	while (dd && (de = readdir(dd))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
#ifdef _WIN32
		if (remove(p) != 0) _rmdir(p);  /* remove takes no folder there */
#else
		remove(p);
#endif
	}
	if (dd) closedir(dd);
#ifdef _WIN32
	_rmdir(dir);
#else
	rmdir(dir);
#endif
}
static void up_dir(char *dir, size_t cap, const char *tag) {
	snprintf(dir, cap, "%s/shcl-upgrade-%s-%ld", tmp_root(), tag, (long)getpid());
	dir_clear(dir);
#ifdef _WIN32
	if (_mkdir(dir) != 0) fail(tag, "mkdir failed");
#else
	if (mkdir(dir, 0700) != 0) fail(tag, "mkdir failed");
#endif
}

/* One upgrade row: text, mtime, from, and the lines named, 0 ending them. */
typedef struct { const char *text; int64_t mtime; const char *from; size_t lines[3]; } UpNamesRow;

/* Each row's text upgraded at its mtime and from names the lines given and writes nothing, and a load with migrate loses a value exactly when a line is named. */
static void up_names(const char *at, const char *tag, const UpNamesRow *rows, size_t n) {
	char fdir[256], f[320];
	up_dir(fdir, sizeof fdir, tag);
	snprintf(f, sizeof f, "%s/f.shcl", fdir);
	for (size_t i = 0; i < n; i++) {
		const char *text = rows[i].text;
		shcl_upgraded up = shcl_upgrade_dated(text, strlen(text), &rows[i].mtime, rows[i].from, 0);
		size_t want = 0;
		while (want < 3 && rows[i].lines[want]) want++;
		int named = up.errors_left_n == want;
		for (size_t k = 0; named && k < want; k++) named = up.errors_left[k] == rows[i].lines[k];
		if (want && (up.current || !up_is(&up, text))) named = 0;
		if (!named) fail(at, text);
		shcl_upgraded_free(&up);
		// codeql[cpp/path-injection] the test's own scratch file, in its own folder under the temp root
		put_file(f, text);
		pin_mtime(f, rows[i].mtime);
		shcl_load_options opts = {0};
		opts.migrate = 1;
		opts.from = rows[i].from;
		shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
		if (!doc || (shcl_lost_count(doc) > 0) != (want > 0)) fail(at, "load lost count");
		shcl_free(doc);
	}
	dir_clear(fdir);
}

/* What after_create_check makes at the path: this text, or with plant_link a link to it. NULL makes nothing. */
static const char *plant_text, *plant_link;
static void after_create_check(const char *path) {
	if (plant_text) put_file(path, plant_text);
#ifndef _WIN32
	if (plant_link && symlink(plant_link, path) != 0) fail("after_create_check", "symlink failed");
#else
	(void)plant_link;
#endif
}

#ifndef _WIN32
/* One of several create-only saves of the same new file at once. */
static pthread_barrier_t create_gate;
static const char *create_path;
static void *create_once(void *arg) {
	char text[16];
	int len = snprintf(text, sizeof text, "n: %d\n", (int)(intptr_t)arg);
	shcl_doc *d = shcl_parse(text, (size_t)len);
	shcl_save_options o = {0};
	o.create = 1;
	pthread_barrier_wait(&create_gate);
	shcl_save_result r = shcl_save_file_with(d, create_path, o, NULL, NULL);
	shcl_free(d);
	return (void *)(intptr_t)r;
}
#endif

#ifdef _WIN32
/* A save that has the file out of its path, as ReplaceFile does, holding its lock as every binding does. */
typedef struct { char target[320], away[320], lock[320]; HANDLE held, thread; int back; } MovedOut;
static DWORD WINAPI put_back(void *arg) {
	MovedOut *m = arg;
	Sleep(100);
	/* Without the replace flag, so a file made meanwhile stays to be seen. */
	m->back = MoveFileExA(m->away, m->target, 0) != 0;
	CloseHandle(m->held);
	return 0;
}
/* Another save's own text, in place of its move. */
static DWORD WINAPI write_other(void *arg) {
	MovedOut *m = arg;
	Sleep(100);
	put_file(m->target, "a: 9\n");
	m->back = 1;
	CloseHandle(m->held);
	return 0;
}
static void take_lock(const char *at, MovedOut *m) {
	m->back = 0;
	m->held = CreateFileA(m->lock, GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
	if (m->held == INVALID_HANDLE_VALUE) fail(at, "could not take the lock");
}
static void move_out(const char *at, MovedOut *m) {
	take_lock(at, m);
	if (!MoveFileExA(m->target, m->away, 0)) fail(at, "setup failed");
	m->thread = CreateThread(NULL, 0, put_back, m, 0, NULL);
	if (!m->thread) fail(at, "CreateThread failed");
}
static void came_back(const char *at, MovedOut *m) {
	WaitForSingleObject(m->thread, INFINITE);
	CloseHandle(m->thread);
	if (!m->back) fail(at, "the file could not go back");
}
#endif

int main(int argc, char **argv) {
	setlocale(LC_ALL, "C");
	/* The library has to format and read floats the same whatever locale the
	   host program has set, and no corpus case can ask for a locale. The gate
	   builds a comma-decimal one and runs the whole corpus under it; only the
	   numeric category moves, so everything else here stays deterministic. */
	if (getenv("SHCL_TEST_LC_NUMERIC")) setlocale(LC_NUMERIC, "");
#ifdef _WIN32
	_putenv_s("SHCL_TEST_CLOCK", TEST_CLOCK);
#else
	setenv("SHCL_TEST_CLOCK", TEST_CLOCK, 1);
#endif
	const char *corpus = argc > 1 ? argv[1] : "project/conformance";

	DIR *dir = opendir(corpus);
	if (!dir) { fprintf(stderr, "no corpus dir: %s\n", corpus); return 2; }
	char **names = NULL; size_t nn = 0, cn = 0; const struct dirent *de;
	while ((de = readdir(dir))) {
		if (de->d_name[0] == '.') continue;
		/* Every subdirectory is a case, so one with no input.shcl reaches the
		   missing-file check below instead of being skipped without a word.
		   opendir is the directory test that needs no extra header on windows. */
		char path[4096]; snprintf(path, sizeof path, "%s/%s", corpus, de->d_name);
		DIR *sub = opendir(path); if (!sub) continue; closedir(sub);
		if (nn == cn) { cn = cn ? cn * 2 : 8; names = xrealloc(names, cn * sizeof *names); }
		names[nn++] = strdup(de->d_name);
	}
	closedir(dir);
	if (nn == 0) { fprintf(stderr, "no corpus cases under %s\n", corpus); return 2; }
	qsort(names, nn, sizeof *names, cmp_str);

	// A fixture compared two notes made on the real clock, and failed when the
	// second came a second later (2026101912125490). Same check in every runner.
	test_id("de5g7", "the_clock_is_pinned_for_every_test");
	{
		const char *pin = getenv("SHCL_TEST_CLOCK");
		shcl_doc *pd = shcl_parse("a: x\n", 5);
		int took = shcl_set_int_default(pd, "a", 1, 1) == SHCL_SET_OK;
		shcl_str out = shcl_to_canonical(pd);
		if (!pin || strcmp(pin, TEST_CLOCK) != 0 || !took || !contains(out.p, out.n, ", 2026-10-04 00:15:00 PDT: not an int\n"))
			fail("pinned_clock", "a note made in a test does not read the pinned clock");
		shcl_free(pd);
	}

	// The bad-ops loop's names-no-op check is only worth something while a
	// misspelled op still comes back told apart from an ordinary refusal.
	test_id("dd5h5", "a_misspelled_op_is_told_apart");
	{
		shcl_doc *pd = shcl_parse("a: 1\n", 5);
		char misspelled[] = "itn\ta\t1", refused[] = "int\ta\tx";
		if (try_apply_op_c(pd, misspelled) != 2) fail("write_bad_ops", "a misspelled op read as a refusal");
		if (try_apply_op_c(pd, refused) != 1) fail("write_bad_ops", "a refusal read as a misspelled op");
		shcl_free(pd);
	}
	test_id_end();

	// A stray continuation byte or a cut-short sequence stepped over the
	// closing quote, so the line was E017 (2026100511212359). Same fixture in
	// the Go tests.
	test_id("ddj0w", "a_bad_utf8_byte_keeps_its_closing_quote");
	{
		static const char *const vals[] = {"a b \x80 c", "\x80", "a\x80 b", "a b \xff c", "x\xe9", "\xf0\x9f\x98", "\xc3", "\xc3\xa9"};
		static const char *const bare[] = {"x\xf0", "x\xe9\x80", "\xdf"};
		char line[64];
		for (size_t vi = 0; vi < sizeof vals / sizeof *vals + sizeof bare / sizeof *bare; vi++) {
			const int is_bare = vi >= sizeof vals / sizeof *vals;
			const char *v = is_bare ? bare[vi - sizeof vals / sizeof *vals] : vals[vi];
			for (int qi = 0; qi < (is_bare ? 1 : 2); qi++) {
				const char *q = is_bare ? "" : qi ? "'" : "\"";
				int ln = snprintf(line, sizeof line, "v: %s%s%s%s", q, v, q, is_bare ? "" : "\n");
				if (ln < 0 || (size_t)ln >= sizeof line) { fail("bad_utf8", "fixture too long"); continue; }
				shcl_doc *bd = shcl_parse(line, (size_t)ln);
				if (shcl_diag_count(bd) != 0) fail("bad_utf8", shcl_diag_code(bd, 0));
				shcl_read_str r = shcl_read_string(bd, "v", 1);
				if (r.status != SHCL_GOOD || r.value.n != strlen(v) || memcmp(r.value.p, v, r.value.n) != 0) fail("bad_utf8", "value not read back with its byte");
				shcl_free(bd);
			}
		}
	}
	test_id_end();

	// Every dimension of a case runs in this one pass, so its line is failed by
	// anything charged while it ran.
	for (size_t ci = 0; ci < nn; ci++) {
		const int case_fails = nfail;
		char path[4096];
		snprintf(path, sizeof path, "%s/%s/input.shcl", corpus, names[ci]); size_t ilen; char *input = read_file(path, &ilen);
		snprintf(path, sizeof path, "%s/%s/expected.shcl", corpus, names[ci]); size_t elen; char *expected = read_file(path, &elen);
		snprintf(path, sizeof path, "%s/%s/reads.tsv", corpus, names[ci]); size_t rlen; char *reads = read_file(path, &rlen);
		/* Required, as the other three runners open them unconditionally. A
		   missing one used to count as a pass with that dimension absent. */
		if (!input) fail(names[ci], "missing input.shcl");
		if (!expected) fail(names[ci], "missing expected.shcl");
		if (!reads) fail(names[ci], "missing reads.tsv");

		// Canonical output must match expected.shcl and be a fixpoint.
		shcl_doc *d = shcl_parse(input, ilen);
		shcl_str got = shcl_to_canonical(d);
		if (got.n != elen || (elen && memcmp(got.p, expected, elen) != 0)) fail(names[ci], "canonical output differs from expected.shcl");
		shcl_doc *d2 = shcl_parse(got.p, got.n);
		shcl_str again = shcl_to_canonical(d2);
		if (again.n != got.n || (got.n && memcmp(again.p, got.p, got.n) != 0)) fail(names[ci], "formatter is not idempotent");
		shcl_free(d2);

		// A document merged onto itself is left as it is (20260918b item 19).
		// The walk read over while it wrote d, so Go doubled a retained line,
		// Python grew without end and C ran out of memory. Same fixture in
		// every runner.
		{
			shcl_doc *sm = shcl_parse(input, ilen);
			shcl_str b = shcl_to_canonical(sm);
			char *bc = (char *)malloc(b.n + 1);
			if (bc) memcpy(bc, b.p, b.n);
			shcl_merge(sm, sm);
			shcl_str a = shcl_to_canonical(sm);
			if (!bc || a.n != b.n || (b.n && memcmp(a.p, bc, b.n) != 0)) fail(names[ci], "merge onto itself changed the document");
			free(bc); shcl_free(sm);
		}

		// Diagnostics: count, line, severity, and stable code must match the golden
		// (the same shape `check` prints to stdout at Standard).
		snprintf(path, sizeof path, "%s/%s/expected-diags.txt", corpus, names[ci]); size_t dlen; char *ediags = read_file(path, &dlen);
		if (!ediags) fail(names[ci], "missing expected-diags.txt");
		else {
			size_t jl; char *dj = diag_text(d, &jl);
			if (jl != dlen || (dlen && memcmp(dj, ediags, dlen) != 0)) fail(names[ci], "diagnostics differ from expected-diags.txt");
			free(dj); free(ediags);
		}
		// Compaction rebuilds the document into fresh arenas: everything a save
		// or a strict gate reads off it has to come through unchanged. Every
		// case, so no shape of trivia or value is left to a hand-picked
		// fixture; mem_bounds.c checks that the old storage goes.
		{
			size_t ndiag = shcl_diag_count(d), nlost = shcl_lost_count(d), nerr = shcl_error_count(d);
			shcl_strictness st = shcl_strictness_of(d);
			char *canon = (char *)xrealloc(NULL, got.n + 1); memcpy(canon, got.p, got.n); size_t canon_n = got.n;
			char *dj = xrealloc(NULL, 64); size_t jl = 0, jc = 64;
			for (size_t i = 0; i < ndiag; i++) {
				shcl_str m = shcl_diag_message(d, i);
				int w = snprintf(NULL, 0, "%zu|%d|%s|", shcl_diag_line(d, i), (int)shcl_diag_severity(d, i), shcl_diag_code(d, i));
				if (jl + (size_t)w + m.n + 2 > jc) { jc = (jl + (size_t)w + m.n + 2) * 2; dj = xrealloc(dj, jc); }
				// codeql[cpp/overflowing-snprintf] dj grows to fit the whole line just above
				jl += (size_t)snprintf(dj + jl, jc - jl, "%zu|%d|%s|", shcl_diag_line(d, i), (int)shcl_diag_severity(d, i), shcl_diag_code(d, i));
				memcpy(dj + jl, m.p, m.n); jl += m.n; dj[jl++] = '\n';
			}
			shcl_compact(d);
			if (shcl_diag_count(d) != ndiag || shcl_lost_count(d) != nlost || shcl_error_count(d) != nerr || shcl_strictness_of(d) != st) fail(names[ci], "compaction changed the load's counts");
			size_t kl = 0;
			for (size_t i = 0; i < shcl_diag_count(d); i++) {
				shcl_str m = shcl_diag_message(d, i);
				char head[128]; int w = snprintf(head, sizeof head, "%zu|%d|%s|", shcl_diag_line(d, i), (int)shcl_diag_severity(d, i), shcl_diag_code(d, i));
				if (kl + (size_t)w + m.n + 1 > jl || memcmp(dj + kl, head, (size_t)w) != 0 || memcmp(dj + kl + w, m.p, m.n) != 0) { fail(names[ci], "compaction changed a diagnostic"); break; }
				kl += (size_t)w + m.n + 1;
			}
			shcl_str after = shcl_to_canonical(d);
			if (after.n != canon_n || (canon_n && memcmp(after.p, canon, canon_n) != 0)) fail(names[ci], "compaction changed the canonical output");
			free(canon); free(dj);
		}
		shcl_free(d);

		if (reads) {
			char **lines; size_t nl = split_lines(reads, rlen, &lines);
			for (size_t li = 0; li < nl; li++) {
				if (li == 0 || lines[li][0] == '\0') continue;
				// split by tab
				char *cols[8]; int nc = 0; char *p = lines[li];
				cols[nc++] = p;
				for (; *p && nc < 8; p++) if (*p == '\t') { *p = '\0'; cols[nc++] = p + 1; }
				if (nc < 4) { fail(names[ci], "reads.tsv line too short"); continue; }
				const char *query = cols[0], *kind = cols[1], *exp = cols[2], *status = cols[3];
				shcl_strictness level = parse_level(nc > 4 ? cols[4] : NULL);
				size_t qn = strlen(query);
				char at[512]; snprintf(at, sizeof at, "%s (%s %s)", names[ci], query, kind);

				if (!strcmp(kind, "load")) {
					shcl_doc *ld = shcl_parse_with(input, ilen, level);
					int ok = !shcl_strict_failed(ld); shcl_free(ld);
					int want = !strcmp(exp, "ok") ? 1 : (!strcmp(exp, "fail") ? 0 : -1);
					if (want < 0) fail(at, "bad load expectation");
					else if (ok != want) fail(at, "load outcome mismatch");
					continue;
				}
				shcl_doc *rd = shcl_parse_with(input, ilen, level);
				if (shcl_strict_failed(rd)) { fail(at, "load failed but reads.tsv has reads there"); shcl_free(rd); continue; }
				if (!strcmp(kind, "schema")) {
					size_t rn = 0; const char *r = shcl_schema_ref(input, ilen, &rn);
					if (!r) { r = "-"; rn = 1; }
					if (rn != strlen(exp) || memcmp(r, exp, rn) != 0) fail(at, "schema mismatch");
					shcl_free(rd); continue;
				}
				if (!strcmp(kind, "lost")) {
					char nb[32]; snprintf(nb, sizeof nb, "%zu", shcl_lost_count(rd));
					if (strcmp(nb, exp)) fail(at, "lost mismatch");
					shcl_free(rd); continue;
				}
				if (!strcmp(kind, "count")) {
					char nb[32]; snprintf(nb, sizeof nb, "%zu", shcl_count(rd, query, qn));
					if (strcmp(nb, exp)) fail(at, "count mismatch");
					// A status other than `-` pins the read_ twin too.
					shcl_read_usize rc = shcl_read_count(rd, query, qn);
					snprintf(nb, sizeof nb, "%zu", rc.value);
					if (strcmp(status, "-") && (strcmp(nb, exp) || strcmp(shcl_status_name(rc.status), status))) fail(at, "read_count mismatch");
					shcl_free(rd); continue;
				}
				if (!strcmp(kind, "instances")) {
					shcl_str *vals; size_t n = shcl_instances(rd, query, qn, &vals);
					char *joined = join_pipe(vals, n);
					if (strcmp(joined, exp)) fail(at, "instances mismatch");
					free(joined);
					shcl_read_str_list ri = shcl_read_instances(rd, query, qn);
					joined = join_pipe(ri.values, ri.n);
					if (strcmp(status, "-") && (strcmp(joined, exp) || strcmp(shcl_status_name(ri.status), status))) fail(at, "read_instances mismatch");
					free(joined); shcl_free(rd); continue;
				}
				if (!strcmp(kind, "children")) {
					shcl_str *kids; size_t n = shcl_children(rd, query, qn, &kids);
					char *joined = join_pipe(kids, n);
					if (strcmp(joined, exp)) fail(at, "children mismatch");
					free(joined);
					shcl_read_str_list rk = shcl_read_children(rd, query, qn);
					joined = join_pipe(rk.values, rk.n);
					if (strcmp(status, "-") && (strcmp(joined, exp) || strcmp(shcl_status_name(rk.status), status))) fail(at, "read_children mismatch");
					free(joined); shcl_free(rd); continue;
				}
				if (!strcmp(kind, "paths")) {
					shcl_str *ps; size_t n = shcl_paths(rd, &ps);
					char *joined = join_pipe(ps, n);
					if (strcmp(joined, exp)) fail(at, "paths mismatch");
					free(joined); shcl_free(rd); continue;
				}
				if (!strcmp(kind, "instance_paths")) {
					shcl_str *ps; size_t n = shcl_instance_paths(rd, &ps);
					char *joined = join_pipe(ps, n);
					if (strcmp(joined, exp)) fail(at, "instance_paths mismatch");
					free(joined); shcl_free(rd); continue;
				}
				if (!strcmp(kind, "comments")) {
					shcl_str *cs; size_t n = shcl_comments(rd, query, qn, &cs);
					char *joined = join_pipe(cs, n);
					if (strcmp(joined, exp)) fail(at, "comments mismatch");
					free(joined);
					// A status other than `-` pins shcl_read_comments too.
					shcl_read_str_list rm = shcl_read_comments(rd, query, qn);
					joined = join_pipe(rm.values, rm.n);
					if (strcmp(status, "-") && (strcmp(joined, exp) || strcmp(shcl_status_name(rm.status), status))) fail(at, "read_comments mismatch");
					free(joined); shcl_free(rd); continue;
				}
				shcl_status st; const shcl_status *slots; size_t nslots;
				char *val = scalar_read(rd, kind, query, qn, &st, &slots, &nslots);
				if (strcmp(shcl_status_name(st), status)) fail(at, "status mismatch");
				if (strcmp(exp, "-") && strcmp(val, exp)) fail(at, "value mismatch");
				// Optional 6th column: per-slot statuses, |-joined (needs col 5 set).
				if (nc > 5) {
					char sj[1024]; size_t sl = 0; sj[0] = '\0';
					for (size_t i = 0; i < nslots && sl + 16 < sizeof sj; i++)
						sl += (size_t)snprintf(sj + sl, sizeof sj - sl, "%s%s", i ? "|" : "", shcl_status_name(slots[i]));
					if (strcmp(sj, cols[5])) fail(at, "slots mismatch");
				}
				free(val); shcl_free(rd);
			}
			free(lines);
		}

		// Loaded to keep its lines and saved with no edits, every input is its
		// own text again, byte for byte.
		{
			shcl_doc *kd = shcl_parse_keep_lines(input, ilen, SHCL_STANDARD);
			int kept = 0;
			shcl_str kt = text_kept(kd, &kept);
			/* A newer format's text call refuses, as its save does. */
			if (shcl_newer_format(kd)) { if (kt.n || kept) fail(names[ci], "a newer format's text call gave text"); }
			else if (!kept || !only_the_stamp_differs(input, ilen, kt)) fail(names[ci], "an unedited save changed more than the stamp");
			shcl_free(kd);
		}

		// Write dimension (optional): apply write.ops and match expected-write.shcl,
		// and the same ops through the save that keeps lines, expected-keep.shcl.
		// The three files come together.
		snprintf(path, sizeof path, "%s/%s/write.ops", corpus, names[ci]); size_t olen; char *ops = read_file(path, &olen);
		snprintf(path, sizeof path, "%s/%s/expected-write.shcl", corpus, names[ci]); size_t wlen; char *ew = read_file(path, &wlen);
		snprintf(path, sizeof path, "%s/%s/expected-keep.shcl", corpus, names[ci]); size_t klen; char *ek = read_file(path, &klen);
		if (!ops != !ew || !ops != !ek) fail(names[ci], "write.ops, expected-write.shcl and expected-keep.shcl come together");
		if (ops && ew && ek) {
			shcl_doc *wd = shcl_parse(input, ilen);
			shcl_doc *kd = shcl_parse_keep_lines(input, ilen, SHCL_STANDARD);
			char **olines; size_t nol = split_lines(ops, olen, &olines);
			for (size_t li = 0; li < nol; li++) {
				if (blank_op(olines[li]) || comment_op(olines[li])) continue;
				// The op is split in place, so each document gets its own copy.
				size_t on = strlen(olines[li]);
				char *op2 = (char *)xrealloc(NULL, on + 1);
				memcpy(op2, olines[li], on + 1);
				apply_op_c(wd, olines[li]);
				apply_op_c(kd, op2);
				free(op2);
			}
			shcl_str wgot = shcl_to_canonical(wd);
			if (wgot.n != wlen || (wlen && memcmp(wgot.p, ew, wlen) != 0)) fail(names[ci], "writer output differs from expected-write.shcl");
			shcl_doc *wd2 = shcl_parse(wgot.p, wgot.n);
			shcl_str wagain = shcl_to_canonical(wd2);
			if (wagain.n != wgot.n || (wgot.n && memcmp(wagain.p, wgot.p, wgot.n) != 0)) fail(names[ci], "written output is not a fmt fixpoint");
			int kept = 0;
			shcl_str kt = text_kept(kd, &kept);
			if (kt.n != klen || (klen && memcmp(kt.p, ek, klen) != 0)) fail(names[ci], "output differs from expected-keep.shcl");
			if (!kept && (kt.n != wgot.n || (wgot.n && memcmp(kt.p, wgot.p, wgot.n) != 0))) fail(names[ci], "a save that kept no lines is not canonical");
			shcl_doc *kd2 = shcl_parse(kt.p, kt.n);
			shcl_str kc = shcl_to_canonical(kd2);
			if (kc.n != wgot.n || (wgot.n && memcmp(kc.p, wgot.p, wgot.n) != 0)) fail(names[ci], "expected-keep.shcl reloads as another document");
			shcl_free(kd2); shcl_free(kd); shcl_free(wd2); shcl_free(wd); free(olines);
		}
		free(ops); free(ew); free(ek);

		// Bad-op dimension (optional): each write-bad.ops line, applied alone,
		// must be rejected and leave the document unchanged.
		snprintf(path, sizeof path, "%s/%s/write-bad.ops", corpus, names[ci]); size_t blen; char *bops = read_file(path, &blen);
		if (bops) {
			char **blines; size_t nbl = split_lines(bops, blen, &blines);
			for (size_t li = 0; li < nbl; li++) {
				if (blank_op(blines[li]) || comment_op(blines[li])) continue;
				shcl_doc *bd = shcl_parse(input, ilen);
				shcl_str before = shcl_to_canonical(bd);
				char *before_copy = (char *)xrealloc(NULL, before.n ? before.n : 1);
				memcpy(before_copy, before.p, before.n); size_t before_n = before.n;
				int brc = try_apply_op_c(bd, blines[li]);
				if (brc == 0) fail(names[ci], "write-bad.ops line was accepted");
				if (brc == 2) fail(names[ci], "write-bad.ops line names no op");
				shcl_str after = shcl_to_canonical(bd);
				if (after.n != before_n || (before_n && memcmp(after.p, before_copy, before_n) != 0)) fail(names[ci], "write-bad.ops line changed the document");
				free(before_copy); shcl_free(bd);
			}
			free(blines); free(bops);
		}

		// Schema dimension (optional): golden = the exact `check --schema` stdout
		// at Standard (doc parse diags, then validation diags, then the summary).
		// A schema that does not load cleanly is a single V099, mirroring the CLI.
		// It comes from shcl_validate itself, and shcl_load_and_validate has to
		// give the same list, so every entry point is held to the one golden.
		snprintf(path, sizeof path, "%s/%s/schema.shcl", corpus, names[ci]); size_t schlen; char *sch = read_file(path, &schlen);
		if (sch) {
			snprintf(path, sizeof path, "%s/%s/expected-validate.txt", corpus, names[ci]); size_t evlen; char *ev = read_file(path, &evlen);
			if (!ev) { fail(names[ci], "schema.shcl without expected-validate.txt"); free(sch); }
			else {
				shcl_doc *vd = shcl_parse(input, ilen);
				shcl_doc *sd = shcl_parse(sch, schlen);
				int sbad = 0;
				for (size_t i = 0; i < shcl_diag_count(sd); i++) if (shcl_diag_severity(sd, i) == SHCL_SEV_ERROR) sbad = 1;
				shcl_validation *vv = shcl_validate(vd, sd);
				if (!vv) { fprintf(stderr, "out of memory\n"); exit(2); }
				if (!sbad) { shcl_suppress_declared_repeats(sd, vd); shcl_suppress_declared_reopens(sd, vd); }
				size_t nd = shcl_diag_count(vd), nv = shcl_validation_count(vv), nerr = 0;
				size_t total = nd + nv;
				char *vj = xrealloc(NULL, 64); size_t jl = 0, jc = 64;
				for (size_t i = 0; i < nd + nv; i++) {
					char ln[128]; int w;
					if (i < nd) {
						if (shcl_diag_severity(vd, i) == SHCL_SEV_ERROR) nerr++;
						w = snprintf(ln, sizeof ln, "line %zu: %s: %s\n", shcl_diag_line(vd, i), shcl_severity_name(shcl_diag_severity(vd, i)), shcl_diag_code(vd, i));
					} else {
						size_t k = i - nd;
						if (shcl_validation_severity(vv, k) == SHCL_SEV_ERROR) nerr++;
						w = snprintf(ln, sizeof ln, "line %zu: %s: %s\n", shcl_validation_line(vv, k), shcl_severity_name(shcl_validation_severity(vv, k)), shcl_validation_code(vv, k));
					}
					if (jl + (size_t)w + 1 > jc) { jc = (jl + (size_t)w + 1) * 2; vj = xrealloc(vj, jc); }
					memcpy(vj + jl, ln, (size_t)w); jl += (size_t)w;
				}
				{
					shcl_doc *lv = shcl_load_and_validate(input, ilen, sch, schlen, SHCL_STANDARD);
					if (!lv) { fprintf(stderr, "out of memory\n"); exit(2); }
					char *lj = xrealloc(NULL, 64); size_t ll = 0, lc = 64;
					for (size_t i = 0; i < shcl_diag_count(lv); i++) {
						char ln[128];
						int w = snprintf(ln, sizeof ln, "line %zu: %s: %s\n", shcl_diag_line(lv, i), shcl_severity_name(shcl_diag_severity(lv, i)), shcl_diag_code(lv, i));
						if (ll + (size_t)w + 1 > lc) { lc = (ll + (size_t)w + 1) * 2; lj = xrealloc(lj, lc); }
						memcpy(lj + ll, ln, (size_t)w); ll += (size_t)w;
					}
					if (ll != jl || (jl && memcmp(lj, vj, jl) != 0)) fail(names[ci], "shcl_load_and_validate disagrees with parse then validate");
					free(lj); shcl_free(lv);
				}
				char sum[96]; int sw;
				if (nerr) sw = snprintf(sum, sizeof sum, "failed: %zu diagnostic(s), %zu error(s)\n", total, nerr);
				else sw = snprintf(sum, sizeof sum, "ok (%zu diagnostic(s))\n", total);
				if (jl + (size_t)sw + 1 > jc) { jc = jl + (size_t)sw + 1; vj = xrealloc(vj, jc); }
				memcpy(vj + jl, sum, (size_t)sw); jl += (size_t)sw;
				if (jl != evlen || (evlen && memcmp(vj, ev, evlen) != 0)) fail(names[ci], "validation output differs from expected-validate.txt");
				free(vj);
				shcl_validation_free(vv); shcl_free(sd); shcl_free(vd); free(sch); free(ev);
			}
		}

		// Layered-load dimension (optional): fold the layer*.shcl files (lowest
		// first) and input.shcl (highest file layer) via the library shcl_merge,
		// apply the merge.sets path=value overrides, match expected-merged.shcl.
		snprintf(path, sizeof path, "%s/%s/expected-merged.shcl", corpus, names[ci]); size_t emlen; char *em = read_file(path, &emlen);
		if (em) {
			// Collect layer file names in the case dir, sorted (filename = priority).
			char layerNames[64][256]; int nlayer = 0;
			snprintf(path, sizeof path, "%s/%s", corpus, names[ci]);
			DIR *cd = opendir(path);
			if (cd) {
				const struct dirent *le;
				while ((le = readdir(cd))) {
					size_t dn = strlen(le->d_name);
					// d_name holds 260 on mingw, more than a row.
					if (dn > 5 && dn < sizeof layerNames[0] && !strncmp(le->d_name, "layer", 5) && !strcmp(le->d_name + dn - 5, ".shcl") && nlayer < 64)
						memcpy(layerNames[nlayer++], le->d_name, dn + 1);
				}
				closedir(cd);
			}
			for (int a = 0; a < nlayer; a++) for (int b = a + 1; b < nlayer; b++) if (strcmp(layerNames[a], layerNames[b]) > 0) { char tmp[256]; memcpy(tmp, layerNames[a], 256); memcpy(layerNames[a], layerNames[b], 256); memcpy(layerNames[b], tmp, 256); }
			// Fold: layer0 (base) then each higher layer, then input.shcl.
			char *ltexts[65]; size_t llens[65]; int nt = 0;
			shcl_doc *md = NULL;
			for (int li = 0; li < nlayer; li++) {
				// The precision is the same 256 the store above enforces: without it the
				// compiler bounds layerNames[li] by the whole array, not by one row.
				snprintf(path, sizeof path, "%s/%s/%.255s", corpus, names[ci], layerNames[li]);
				ltexts[nt] = read_file(path, &llens[nt]);
				shcl_doc *dd = shcl_parse(ltexts[nt], llens[nt]); nt++;
				if (!md) md = dd; else { shcl_merge(md, dd); shcl_free(dd); }
			}
			{
				shcl_doc *dd = shcl_parse(input, ilen);
				if (!md) md = dd; else { shcl_merge(md, dd); shcl_free(dd); }
			}
			// merge.sets: one path=value per line, applied as the top layer.
			snprintf(path, sizeof path, "%s/%s/merge.sets", corpus, names[ci]); size_t mslen; char *ms = read_file(path, &mslen);
			if (ms) {
				char **slines; size_t nsl = split_lines(ms, mslen, &slines);
				for (size_t li = 0; li < nsl; li++) {
					if (slines[li][0] == '\0' || slines[li][0] == '#') continue;
					const char *eq = strchr(slines[li], '=');
					if (!eq) { fail(names[ci], "bad merge.sets line"); continue; }
					if (shcl_set_string(md, slines[li], (size_t)(eq - slines[li]), eq + 1, strlen(eq + 1)) != SHCL_SET_OK) fail(names[ci], "merge.set did not apply");
				}
				free(slines); free(ms);
			}
			shcl_str mgot = shcl_to_canonical(md);
			if (mgot.n != emlen || (emlen && memcmp(mgot.p, em, emlen) != 0)) fail(names[ci], "merged output differs from expected-merged.shcl");
			/* The canonical text lives in md's read arena, so it is copied out
			   before md2 is parsed from it. */
			char *mcopy = (char *)malloc(mgot.n ? mgot.n : 1);
			if (!mcopy) { fail(names[ci], "out of memory"); return 1; }
			memcpy(mcopy, mgot.p, mgot.n);
			shcl_doc *md2 = shcl_parse(mcopy, mgot.n);
			shcl_str magain = shcl_to_canonical(md2);
			if (magain.n != mgot.n || (mgot.n && memcmp(magain.p, mcopy, mgot.n) != 0)) fail(names[ci], "merged output is not a fmt fixpoint");
			/* Reads answered by the merged document itself, not just its text: a
			   merged arena holds dropped nodes, a rebuilt index and cloned child
			   lists, and only a read walks those. shcl_instances is left out
			   because it hands back the source spelling, which canonical output
			   may rewrite. Same fixture in every runner. Results live until
			   shcl_free here, so nothing has to be copied between reads. */
			{
				shcl_str *mp1 = NULL, *mp2 = NULL;
				size_t mn1 = shcl_paths(md, &mp1), mn2 = shcl_paths(md2, &mp2);
				int same = mn1 == mn2;
				for (size_t k = 0; same && k < mn1; k++) same = s_eq(mp1[k], mp2[k]);
				if (!same) fail(names[ci], "merged paths differ from a reparse");
				for (size_t k = 0; same && k < mn1; k++) {
					const char *pp = mp1[k].p; size_t pn = mp1[k].n;
					if (shcl_count(md, pp, pn) != shcl_count(md2, pp, pn)) fail(names[ci], "merged count differs from a reparse");
					shcl_str *k1, *k2;
					size_t kn1 = shcl_children(md, pp, pn, &k1), kn2 = shcl_children(md2, pp, pn, &k2);
					int ksame = kn1 == kn2;
					for (size_t x = 0; ksame && x < kn1; x++) ksame = s_eq(k1[x], k2[x]);
					if (!ksame) fail(names[ci], "merged children differ from a reparse");
					shcl_read_str r1 = shcl_read_string(md, pp, pn), r2 = shcl_read_string(md2, pp, pn);
					if (r1.status != r2.status || !s_eq(r1.value, r2.value)) fail(names[ci], "merged read differs from a reparse");
					shcl_read_str_arr a1 = shcl_read_string_array(md, pp, pn), a2 = shcl_read_string_array(md2, pp, pn);
					int asame = a1.status == a2.status && a1.n == a2.n;
					for (size_t x = 0; asame && x < a1.n; x++) asame = a1.statuses[x] == a2.statuses[x] && s_eq(a1.values[x], a2.values[x]);
					if (!asame) fail(names[ci], "merged array read differs from a reparse");
				}
			}
			shcl_free(md2); shcl_free(md); free(mcopy);
			for (int li = 0; li < nt; li++) free(ltexts[li]);
			free(em);
		}

		// Generation dimension (optional): Generate on the schema must reproduce
		// the golden starter config, and that output must itself load cleanly.
		snprintf(path, sizeof path, "%s/%s/init-schema.shcl", corpus, names[ci]); size_t islen; char *isch = read_file(path, &islen);
		if (isch) {
			snprintf(path, sizeof path, "%s/%s/expected-init.shcl", corpus, names[ci]); size_t eilen; char *ei = read_file(path, &eilen);
			if (!ei) { fail(names[ci], "init-schema.shcl without expected-init.shcl"); free(isch); }
			else {
				shcl_doc *isd = shcl_parse(isch, islen);
				int ok = 0;
				shcl_str it = shcl_generate(isd, 0, &ok);
				if (!ok) fail(names[ci], "init schema has faults");
				else {
					if (it.n != eilen || (eilen && memcmp(it.p, ei, eilen) != 0)) fail(names[ci], "init output differs from expected-init.shcl");
					// The footer is the only difference the flag makes:
					// everything before it is byte-for-byte what the default
					// run produced.
					shcl_str bare = shcl_generate(isd, 1, &ok);
					if (!bare.n || bare.n >= it.n || memcmp(it.p, bare.p, bare.n) != 0)
						fail(names[ci], "--no-banner output is not a prefix of the default");
					else if (!contains(it.p + bare.n, it.n - bare.n, "This config file format is SHCL."))
						fail(names[ci], "default init output is missing the format footer");
					// Valid SHCL, and not so much as a hint: a starter that hints
					// on its own first lines (H002 from a parent re-opened after
					// another field) teaches a reader to ignore them.
					shcl_doc *gd = shcl_parse(it.p, it.n);
					if (shcl_diag_count(gd)) fail(names[ci], "generated starter does not load cleanly");
					// And it must satisfy the very schema that produced it.
					shcl_validation *gv = shcl_validate(gd, isd);
					for (size_t i = 0; i < shcl_validation_count(gv); i++)
						if (shcl_validation_severity(gv, i) == SHCL_SEV_ERROR) { fail(names[ci], "generated starter fails its own schema"); break; }
					shcl_validation_free(gv);
					shcl_free(gd);
				}
				shcl_free(isd); free(isch); free(ei);
			}
		}

		// Migration dimension (optional): migrate on the input must reproduce the
		// golden byte for byte, and the golden's load diagnostics are pinned
		// beside it, so a rewrite that no longer loads cannot pass. A fmt
		// fixpoint is not required, since migrate keeps the author's layout;
		// the migrate fixpoint is checked next.
		snprintf(path, sizeof path, "%s/%s/expected-migrate.shcl", corpus, names[ci]); size_t mglen; char *emig = read_file(path, &mglen);
		snprintf(path, sizeof path, "%s/%s/expected-migrate-diags.txt", corpus, names[ci]); size_t mgdlen; char *emigd = read_file(path, &mgdlen);
		if (!emig != !emigd) fail(names[ci], "expected-migrate.shcl and expected-migrate-diags.txt must come as a pair");
		else if (emig) {
			shcl_migration mm = shcl_migrate(input, ilen, "2.0");
			size_t mn = mm.len; char *mt = mm.text;
			if (mn != mglen || (mglen && memcmp(mt, emig, mglen) != 0)) fail(names[ci], "migrate output differs from expected-migrate.shcl");
			shcl_doc *md = shcl_parse(mt, mn);
			size_t mjl; char *mj = diag_text(md, &mjl);
			if (mjl != mgdlen || (mgdlen && memcmp(mj, emigd, mgdlen) != 0)) fail(names[ci], "migrated text's diagnostics differ from expected-migrate-diags.txt");
			free(mj); shcl_free(md); free(mt);
		}
		free(emig); free(emigd);
		{
			shcl_migration m1 = shcl_migrate(input, ilen, "2.0"), m2 = shcl_migrate(m1.text, m1.len, "2.0");
			size_t on = m1.len, tn = m2.len;
			char *once = m1.text, *twice = m2.text;
			if (tn != on || (on && memcmp(once, twice, on) != 0)) fail(names[ci], "migrate changes its own output");
			free(twice); free(once);
		}
		// Over every input, not only the migrate cases: the stamp is the one
		// difference, and a file is current exactly when its Format line says so.
		for (int from_v2 = 1; from_v2 >= 0; from_v2--) {
			shcl_migration full = shcl_migrate(input, ilen, v2_from(from_v2));
			shcl_migration bare = shcl_migrate_unstamped(input, ilen, v2_from(from_v2));
			if (bare.current != full.current || bare.ambiguous != full.ambiguous || bare.lost != full.lost || bare.unfinished != full.unfinished) fail(names[ci], "counts differ without the stamp");
			if (contains(bare.text, bare.len, SHCL_FORMAT_LINE_HEAD) && !contains(input, ilen, SHCL_FORMAT_LINE_HEAD)) fail(names[ci], "migrate_unstamped wrote a Format line");
			// The stamp's lines end the way most of the input's lines do.
			size_t crlf = 0, lf = 0;
			for (size_t k = 0; k < ilen; k++) {
				if (input[k] != '\n') continue;
				if (k > 0 && input[k - 1] == '\r') crlf++;
				else lf++;
			}
			const char *eol = crlf > lf ? "\r\n" : "\n";
			size_t eol_n = strlen(eol);
			size_t wcap = bare.len + sizeof(SHCL_FORMAT_LINE) + sizeof(SHCL_MIGRATED_LINE) + 8, wn = 0;
			char *want = (char *)malloc(wcap);
			if (!want) abort();
			memcpy(want, bare.text, bare.len); wn = bare.len;
			int same = full.len == bare.len && (bare.len == 0 || memcmp(full.text, bare.text, bare.len) == 0);
			if (!full.current && !same) {
				shcl_read_i64 old = shcl_read_format_version(input, ilen);
				size_t in_n = 0;
				char *in_place = old.status == SHCL_GOOD ? stamped_in_place(bare.text, bare.len, old.value, &in_n) : NULL;
				int add = in_place == NULL;
				if (in_place) {
					free(want);
					wcap = in_n + sizeof(SHCL_MIGRATED_LINE) + 8;
					want = (char *)malloc(wcap);
					if (!want) abort();
					memcpy(want, in_place, in_n); wn = in_n;
					free(in_place);
				}
				int changed = bare.len != ilen || (ilen && memcmp(bare.text, input, ilen) != 0);
				if ((add || changed) && wn && want[wn - 1] != '\n') { memcpy(want + wn, eol, eol_n); wn += eol_n; }
				if (add) {
					memcpy(want + wn, SHCL_FORMAT_LINE, sizeof(SHCL_FORMAT_LINE) - 1); wn += sizeof(SHCL_FORMAT_LINE) - 1;
					memcpy(want + wn, eol, eol_n); wn += eol_n;
				}
				if (changed) {
					memcpy(want + wn, SHCL_MIGRATED_LINE, sizeof(SHCL_MIGRATED_LINE) - 1); wn += sizeof(SHCL_MIGRATED_LINE) - 1;
					memcpy(want + wn, eol, eol_n); wn += eol_n;
				}
			}
			if (full.len != wn || (wn && memcmp(full.text, want, wn) != 0)) fail(names[ci], "the stamp is not the only difference");
			if (full.current != (shcl_format_version(input, ilen) >= SHCL_FORMAT_MAJOR)) fail(names[ci], "current disagrees with format_version");
			free(want); free(full.text); free(bare.text);
		}
		free(input); free(expected); free(reads);
		/* The case's test ID, or dashes: a corpus built for a test of this
		   runner need not have one. */
		char id[16] = "-----";
		snprintf(path, sizeof path, "%s/%s/test-id", corpus, names[ci]); size_t tlen; char *tid = read_file(path, &tlen);
		if (tid) {
			while (tlen && (tid[tlen - 1] == '\n' || tid[tlen - 1] == '\r' || tid[tlen - 1] == ' ')) tlen--;
			if (tlen && tlen < sizeof id) { memcpy(id, tid, tlen); id[tlen] = '\0'; }
			free(tid);
		}
		char cname[4200]; snprintf(cname, sizeof cname, "corpus/%s", names[ci]);
		test_line(nfail > case_fails ? "FAIL" : "PASS", id, cname);
	}
	test_id("df4g4", "placement_table_rows_match");
	placement_table(corpus);
	test_id("dh2mw", "a_folded_line_keeps_its_comment");
	folded_line_keeps_its_comment();
	test_id("dh2ve", "a_comment_above_a_raw_block_is_its_fields");
	comment_above_raw_block();
	test_id("dh5br", "a_new_field_leaves_a_set_off_comment");
	new_field_leaves_set_off_comment();
	test_id("dh2q9", "a_set_in_an_init_file_keeps_its_lines");
	set_in_init_file_keeps_lines();
	// The parsed-schema form gives what the text form gives: the same combined
	// list and the same strict answer, over every corpus schema at every level,
	// with one schema document reused across the loads. Same fixture in every
	// runner.
	test_id("ddyf3", "load_and_validate_with_matches_the_text_form");
	{
		const shcl_strictness levels[3] = {SHCL_LOOSE, SHCL_STANDARD, SHCL_STRICT};
		size_t compared = 0;
		for (size_t ci = 0; ci < nn; ci++) {
			char path[4096];
			snprintf(path, sizeof path, "%s/%s/schema.shcl", corpus, names[ci]); size_t schlen; char *sch = read_file(path, &schlen);
			if (!sch) continue;
			snprintf(path, sizeof path, "%s/%s/input.shcl", corpus, names[ci]); size_t ilen; char *input = read_file(path, &ilen);
			shcl_doc *sd = shcl_parse(sch, schlen);
			if (!input || !sd) { fprintf(stderr, "out of memory\n"); exit(2); }
			for (int lv = 0; lv < 3; lv++) {
				if (!lvw_same(shcl_load_and_validate(input, ilen, sch, schlen, levels[lv]), shcl_load_and_validate_with(input, ilen, sd, levels[lv]))) {
					fail(names[ci], "shcl_load_and_validate_with disagrees with the text form");
					fprintf(stderr, "  at level %d\n", lv);
				}
				compared++;
			}
			shcl_free(sd); free(input); free(sch);
		}
		if (compared <= 30) fail("load_and_validate_with", "only a few corpus schema loads compared");
		// A validation error alone fails both at strict, and a schema that does
		// not load gives both the lone V099.
		const char *is = "field: port\n\ttype: int\n";
		const char *pairs[3][2] = {{"port: x\n", is}, {": nope\nport: x\n", is}, {"port: 1\n", "field: \"port\n"}};
		for (int k = 0; k < 3; k++) {
			for (int lv = 0; lv < 3; lv++) {
				shcl_doc *sd = shcl_parse(pairs[k][1], strlen(pairs[k][1]));
				if (!lvw_same(shcl_load_and_validate(pairs[k][0], strlen(pairs[k][0]), pairs[k][1], strlen(pairs[k][1]), levels[lv]), shcl_load_and_validate_with(pairs[k][0], strlen(pairs[k][0]), sd, levels[lv])))
					fail("load_and_validate_with", pairs[k][0]);
				shcl_free(sd);
			}
		}
		shcl_doc *sd = shcl_parse(is, strlen(is));
		shcl_doc *vd = shcl_load_and_validate_with("port: x\n", 8, sd, SHCL_STRICT);
		if (!vd || !shcl_strict_failed(vd) || shcl_diag_count(vd) != 1 || strcmp(shcl_diag_code(vd, 0), "V003")) fail("load_and_validate_with", "schema finding at strict");
		shcl_free(vd); shcl_free(sd);
		// Only the text form skips an empty schema. An empty schema document
		// declares nothing, so shcl_validate and this call find every field
		// unknown.
		sd = shcl_parse("", 0);
		vd = shcl_load_and_validate_with("a: 1\n", 5, sd, SHCL_STANDARD);
		if (!vd || shcl_diag_count(vd) != 1 || strcmp(shcl_diag_code(vd, 0), "V001")) fail("load_and_validate_with", "empty schema document");
		shcl_free(vd); shcl_free(sd);
	}
	test_id_end();
	for (size_t i = 0; i < nn; i++) free(names[i]);
	free(names);
	// paths(): file order, deduplicated, non-bare segments quoted so every
	// path resolves. Same fixture is pinned in every runner.
	test_id("daqrx", "paths_enumeration_shape");
	{
		const char *pt = "a: 1\na.b: 2\n\"q n\": 3\nx:\n\tb: 4\nx.b: 5\n";
		shcl_doc *pd = shcl_parse(pt, strlen(pt));
		shcl_str *pv; size_t pn = shcl_paths(pd, &pv);
		const char *want[] = { "a", "a.b", "\"q n\"", "x", "x.b" };
		if (pn != 5) fail("paths", "count mismatch");
		else for (size_t i = 0; i < 5; i++) if (pv[i].n != strlen(want[i]) || memcmp(pv[i].p, want[i], pv[i].n) != 0) { fail("paths", "fixture mismatch"); break; }
		for (size_t i = 0; i < pn; i++) if (shcl_count(pd, pv[i].p, pv[i].n) < 1) { fail("paths", "emitted path does not resolve"); break; }
		// quote_segment: same spelling both directions, injection-safe.
		shcl_str qs = shcl_quote_segment(pd, "q n", 3);
		if (qs.n != 5 || memcmp(qs.p, "\"q n\"", 5) != 0) fail("paths", "quote_segment spelling drift");
		shcl_read_i64 qr = shcl_read_int(pd, qs.p, qs.n);
		if (qr.value != 3 || qr.status != SHCL_GOOD) fail("paths", "quoted segment read failed");
		shcl_free(pd);
	}
	test_id("dfz1h", "an_empty_name_with_no_buffer_quotes_as_an_empty_one");
	{
		/* NULL with a length of 0 is an empty name, as C++'s default string_view is. Under UBSan the old code stopped at memchr on NULL (2026112811591806). */
		shcl_doc *qd = shcl_parse("", 0);
		shcl_str none = shcl_quote_segment(qd, NULL, 0);
		shcl_str empty = shcl_quote_segment(qd, "", 0);
		if (!none.p || none.n != 2 || memcmp(none.p, "\"\"", 2) != 0) fail("quote_null", "an empty name with no buffer");
		if (!empty.p || empty.n != none.n || memcmp(empty.p, none.p, none.n) != 0) fail("quote_null", "NULL and \"\" quote apart");
		shcl_free(qd);
	}
	// A raw body is the only content kept untrimmed, so it is the only place a
	// trailing CR survives the load - and one written back becomes CRLF, which
	// reads as neither. The whole trailing run comes off instead; a CR inside a
	// line is content and stays. Same fixture in every runner: a golden would be
	// rewritten by any platform's line-ending translation.
	test_id("dbep3", "raw_block_line_endings_normalize_and_round_trip");
	{
		const char *rt = "r:\n\t~~~\n\tone\r\r\n\ta\rb\n\t~~~\n";
		shcl_doc *rd = shcl_parse(rt, strlen(rt));
		shcl_read_str rr = shcl_read_raw(rd, "r", 1);
		if (rr.value.n != 7 || memcmp(rr.value.p, "one\na\rb", 7) != 0) fail("raw", "trailing CR run not normalized");
		shcl_str rc = shcl_to_canonical(rd);
		shcl_doc *rd2 = shcl_parse(rc.p, rc.n);
		shcl_str rc2 = shcl_to_canonical(rd2);
		if (rc.n != rc2.n || memcmp(rc.p, rc2.p, rc.n) != 0) fail("raw", "raw block with CR is not a formatter fixpoint");
		shcl_free(rd2);
		shcl_free(rd);
	}
	// A bare value shcl_set_literal stores counts as quoted when a save quotes
	// it, as from every other setter, so the flag reads the same after a reload
	// (2026110613470310). Same fixture in every runner.
	test_id("df08p", "set_literal_quoted_flag_survives_a_save");
	{
		static const struct { const char *path, *text; int quoted; } qc[] = {
			{ "a", "10:00", 1 },
			{ "b", "(5)", 1 },
			{ "c", "- 5", 1 },
			{ "d", "1 200", 1 },
			{ "e", "1,2", 1 },
			{ "f", "2026-01-01T10:00", 1 },
			{ "g", "abc", 0 },
			{ "h", "1,200", 0 },
			{ "i", "'x'", 1 },
			{ "j", "[10:00]", 1 },
		};
		size_t nq = sizeof qc / sizeof qc[0];
		shcl_doc *qd = shcl_parse("", 0);
		for (size_t i = 0; i < nq; i++) {
			if (shcl_set_literal(qd, qc[i].path, 1, qc[i].text, strlen(qc[i].text)) != SHCL_SET_OK) fail("set_literal", qc[i].text);
		}
		shcl_str qt = shcl_to_canonical(qd);
		shcl_doc *qb = shcl_parse(qt.p, qt.n);
		for (size_t i = 0; i < nq; i++) {
			if (shcl_quoted(qd, qc[i].path, 1) != qc[i].quoted) fail("set_literal quoted before a save", qc[i].text);
			if (shcl_quoted(qb, qc[i].path, 1) != qc[i].quoted) fail("set_literal quoted after a reload", qc[i].text);
		}
		shcl_free(qb);
		shcl_free(qd);
	}
	// line()/quoted()/children(): read-surface accessors. Same fixture in every
	// runner - the other three have line and quoted on the read result, C
	// keeps its read structs value+status and answers with these instead.
	test_id("daqt1", "read_surface_line_quoted_children");
	{
		const char *lt = "a: @null\nb: \"@null\"\ncode:\n\thook: 1\n\thook: 2\n\tdone: 3\n";
		shcl_doc *ld = shcl_parse(lt, strlen(lt));
		if (shcl_quoted(ld, "a", 1)) fail("quoted", "unquoted read reports quoted");
		if (!shcl_quoted(ld, "b", 1)) fail("quoted", "quoted read not flagged");
		if (shcl_quoted(ld, "code", 4)) fail("quoted", "a block reports quoted");
		if (shcl_quoted(ld, "missing", 7)) fail("quoted", "missing path reports quoted");
		if (shcl_line(ld, "code.done", 9) != 6) fail("line", "code.done not line 6");
		if (shcl_line(ld, "code", 4) != 3) fail("line", "code not line 3");
		if (shcl_line(ld, "missing", 7) != 0) fail("line", "missing path not 0");
		// lines(): the plural - a repeated field cites every instance, wildcard slots keep their index (0 = unresolved), a miss is the empty list.
		if (shcl_line(ld, "code.hook", 9) != 0) fail("line", "code.hook not 0"); // Multiple - the singular's gap
		size_t *lv; size_t lnc = shcl_lines(ld, "code.hook", 9, &lv);
		if (lnc != 2 || lv[0] != 4 || lv[1] != 5) fail("lines", "code.hook not [4, 5]");
		lnc = shcl_lines(ld, "code.done", 9, &lv);
		if (lnc != 1 || lv[0] != 6) fail("lines", "code.done not [6]");
		lnc = shcl_lines(ld, "a", 1, &lv);
		if (lnc != 1 || lv[0] != 1) fail("lines", "a not [1]");
		lnc = shcl_lines(ld, "code(*).done", 12, &lv);
		if (lnc != 1 || lv[0] != 6) fail("lines", "code(*).done not [6]");
		lnc = shcl_lines(ld, "code(*).nope", 12, &lv);
		if (lnc != 1 || lv[0] != 0) fail("lines", "code(*).nope not [0]");
		if (shcl_lines(ld, "missing", 7, &lv) != 0) fail("lines", "missing path not empty");
		{
			// One line per instance: line 4 repeats line 2's value, so it merges into that instance and adds no line (2026120409422346).
			const char *mt = "account: w\n\temail: A\n\temail: B\n\temail: A\n";
			shcl_doc *md = shcl_parse(mt, strlen(mt));
			size_t *mv; size_t mn = shcl_lines(md, "account.email", 13, &mv);
			if (shcl_count(md, "account.email", 13) != 2 || mn != 2 || mv[0] != 2 || mv[1] != 3) fail("lines", "merged leaf not 2 instances at [2, 3]");
			shcl_free(md);
		}
		shcl_str *cv; size_t chn = shcl_children(ld, "code", 4, &cv);
		const char *cw[] = { "hook", "hook", "done" };
		if (chn != 3) fail("children", "code count mismatch");
		else for (size_t i = 0; i < 3; i++) if (cv[i].n != strlen(cw[i]) || memcmp(cv[i].p, cw[i], cv[i].n) != 0) { fail("children", "code names mismatch"); break; }
		chn = shcl_children(ld, "", 0, &cv);
		const char *rw[] = { "a", "b", "code" };
		if (chn != 3) fail("children", "root count mismatch");
		else for (size_t i = 0; i < 3; i++) if (cv[i].n != strlen(rw[i]) || memcmp(cv[i].p, rw[i], cv[i].n) != 0) { fail("children", "root names mismatch"); break; }
		if (shcl_children(ld, "missing", 7, &cv) != 0) fail("children", "missing path not empty");
		shcl_free(ld);
	}
	// gitsby's report: children on a repeated key answered nothing, and a walk
	// had to know to index each instance. Same fixture in every runner.
	test_id("dd2mj", "children_and_instance_paths_walk_a_repeated_key");
	{
		const char *gt = "account: w\n\temail: e@x\n\t\tsshkey: k1\n\temail: f@x\n\t\tsshkey: k2\n";
		shcl_doc *gd = shcl_parse(gt, strlen(gt));
		shcl_str *gv; size_t gn = shcl_children(gd, "account(0).email", 16, &gv);
		if (gn != 2 || gv[0].n != 6 || memcmp(gv[0].p, "sshkey", 6) || gv[1].n != 6 || memcmp(gv[1].p, "sshkey", 6)) fail("children", "every instance's children not listed");
		gn = shcl_children(gd, "account.email(1)", 16, &gv);
		if (gn != 1) fail("children", "one instance's children not listed");
		const char *iw[] = { "account", "account.email(0)", "account.email(0).sshkey", "account.email(1)", "account.email(1).sshkey" };
		gn = shcl_instance_paths(gd, &gv);
		if (gn != 5) fail("instance_paths", "count mismatch");
		else for (size_t i = 0; i < 5; i++) if (gv[i].n != strlen(iw[i]) || memcmp(gv[i].p, iw[i], gv[i].n) != 0) { fail("instance_paths", "fixture mismatch"); break; }
		shcl_read_str gr = shcl_read_string(gd, "account.email(1).sshkey", 23);
		if (gr.status != SHCL_GOOD || gr.value.n != 2 || memcmp(gr.value.p, "k2", 2)) fail("instance_paths", "indexed path does not read");
		shcl_free(gd);
	}
	// The --json listings: each instance, a repeated one included, gets a path
	// that reads that one, with its name, value and line beside it. Same
	// fixture in every runner.
	test_id("ddqh6", "fields_give_each_instance_its_own_path");
	{
		const char *ft = "shard: 1\n\towner: ann\nshard: 0\n\towner: bob\n\towner: cy\n";
		shcl_doc *fd = shcl_parse(ft, strlen(ft));
		static const char *fp[] = { "shard(0)", "shard(0).owner", "shard(1)", "shard(1).owner(0)", "shard(1).owner(1)" };
		static const char *fnm[] = { "shard", "owner", "shard", "owner", "owner" };
		static const char *fv[] = { "1", "ann", "0", "bob", "cy" };
		#define FIELD_IS(F, I) ((F).path.n == strlen(fp[I]) && !memcmp((F).path.p, fp[I], (F).path.n) \
			&& (F).name.n == strlen(fnm[I]) && !memcmp((F).name.p, fnm[I], (F).name.n) \
			&& (F).value.n == strlen(fv[I]) && !memcmp((F).value.p, fv[I], (F).value.n) && (F).line == (size_t)(I) + 1)
		shcl_field *fa; size_t fn = shcl_fields(fd, &fa);
		if (fn != 5) fail("fields", "count mismatch");
		else for (size_t i = 0; i < 5; i++) {
			if (!FIELD_IS(fa[i], i)) { fail("fields", "fixture mismatch"); break; }
			shcl_read_str fr = shcl_read_string(fd, fp[i], strlen(fp[i]));
			if (fr.status != SHCL_GOOD || fr.value.n != strlen(fv[i]) || memcmp(fr.value.p, fv[i], fr.value.n)) { fail("fields", "a path did not read its own value"); break; }
		}
		shcl_read_field_list fl = shcl_read_fields(fd, "shard(1).owner", 14);
		if (fl.status != SHCL_GOOD || fl.n != 2 || !FIELD_IS(fl.values[0], 3) || !FIELD_IS(fl.values[1], 4)) fail("read_fields", "two instances");
		fl = shcl_read_fields(fd, "shard(0)", 8);
		if (fl.n != 1 || !FIELD_IS(fl.values[0], 0)) fail("read_fields", "one instance");
		// One slot per instance, and a slot that reached two is all empty.
		fl = shcl_read_fields(fd, "shard(*).owner", 14);
		if (fl.n != 2 || !FIELD_IS(fl.values[0], 1) || fl.values[1].path.n || fl.values[1].name.n || fl.values[1].value.n || fl.values[1].line) fail("read_fields", "slots");
		if (shcl_read_fields(fd, "nope", 4).status != SHCL_NOT_FOUND) fail("read_fields", "nope not NotFound");
		if (shcl_read_fields(fd, "a..b", 4).status != SHCL_BAD_PATH) fail("read_fields", "a..b not BadPath");
		fl = shcl_read_child_fields(fd, "", 0);
		if (fl.status != SHCL_GOOD || fl.n != 2 || !FIELD_IS(fl.values[0], 0) || !FIELD_IS(fl.values[1], 2)) fail("read_child_fields", "top level");
		fl = shcl_read_child_fields(fd, "shard", 5);
		if (fl.n != 3 || !FIELD_IS(fl.values[0], 1) || !FIELD_IS(fl.values[1], 3) || !FIELD_IS(fl.values[2], 4)) fail("read_child_fields", "every instance's children");
		if (shcl_read_child_fields(fd, "shard(1)", 8).n != 2) fail("read_child_fields", "one instance");
		if (shcl_read_child_fields(fd, "nope", 4).status != SHCL_NOT_FOUND) fail("read_child_fields", "nope not NotFound");
		if (shcl_read_child_fields(fd, "a..b", 4).status != SHCL_BAD_PATH) fail("read_child_fields", "a..b not BadPath");
		#undef FIELD_IS
		shcl_free(fd);
	}
	// authored_name: the author's spelling, unfolded; merged instances keep the
	// first binding's; unresolved or Multiple is empty; writer-built keeps the
	// setter path's spelling. Same fixture in every runner.
	test_id("dbegk", "authored_name");
	{
		const char *nt = "SYMBOLS: 3\nCode:\n\tx: 1\ncode:\n\ty: 2\n";
		shcl_doc *nd = shcl_parse(nt, strlen(nt));
		shcl_str sn = shcl_authored_name(nd, "symbols", 7);
		if (sn.n != 7 || memcmp(sn.p, "SYMBOLS", 7) != 0) fail("authored_name", "symbols spelling mismatch");
		sn = shcl_authored_name(nd, "code", 4);
		if (sn.n != 4 || memcmp(sn.p, "Code", 4) != 0) fail("authored_name", "code spelling mismatch");
		if (shcl_authored_name(nd, "missing", 7).n != 0) fail("authored_name", "missing path not empty");
		if (shcl_set_int(nd, "NewTop.n", 8, 1) != SHCL_SET_OK) fail("authored_name", "set_int NewTop.n failed");
		sn = shcl_authored_name(nd, "newtop", 6);
		if (sn.n != 6 || memcmp(sn.p, "NewTop", 6) != 0) fail("authored_name", "newtop spelling mismatch");
		shcl_free(nd);
		// Escapes ARE resolved on a name, so both spellings of the path find the
		// same node - while shcl_authored_name still hands back the source
		// spelling, which is the one thing it is for. Same fixture everywhere.
		const char *et = "\"Ab◉TAB◉Cd\": 2\n";
		shcl_doc *ed = shcl_parse(et, strlen(et));
		const char *es = "Ab◉TAB◉Cd";
		sn = shcl_authored_name(ed, "\"ab◉tab◉cd\"", strlen("\"ab◉tab◉cd\""));
		if (sn.n != strlen(es) || memcmp(sn.p, es, sn.n) != 0) fail("authored_name", "escaped spelling mismatch");
		sn = shcl_authored_name(ed, "\"ab\tcd\"", 7); // a real tab
		if (sn.n != strlen(es) || memcmp(sn.p, es, sn.n) != 0) fail("authored_name", "literal spelling mismatch");
		if (shcl_read_int(ed, "\"ab\tcd\"", 7).value != 2) fail("authored_name", "read via the literal spelling failed");
		{
			// Canonical output folds the case, as it always has, and escapes the tab.
			const char *ec = "\"ab◉TAB◉cd\": 2\n";
			shcl_str ecn = shcl_to_canonical(ed);
			if (!stamped_is(ecn, ec)) fail("authored_name", "canonical name spelling moved");
		}
		shcl_free(ed);
	}
	// raw_text: a value as written on its line, quotes and backticks kept, a
	// comment off. A value with no one line behind it - a raw block, a stacked
	// list, a setter's - reads as its display form. Answers are the other 3
	// bindings' `raw` on the same fixture.
	test_id("de1m6", "raw_text");
	{
		const char *rt =
			"port: \"8080\"\nsize: 0x10   # hex\nname: hello\nsingle: 'it'\nlist: [1, \"two\", 3]\nre: `a\\d+`\n"
			"code:\n\t```sh\n\techo hi\n\t```\ndup: 1\ndup: \"1\"\nstack:\n\t- a\n\t- \"b\"\narr: [ 1, 2 ]\n\tkid: 3\n"
			"empty:\nsp: [ 1 ,2 ]\nsite: a\nsite: b\nesc: \"a\\tb\"  # c\nSIZE2: [80]\nsel(a): b\n";
		shcl_doc *rd = shcl_parse(rt, strlen(rt));
		static const struct { const char *path, *load, *set; shcl_status st; } want[] = {
			{"port", "\"8080\"", "9090", SHCL_GOOD},
			{"size", "0x10", "16", SHCL_GOOD},
			{"name", "hello", "hello", SHCL_GOOD},
			{"single", "'it'", "'it'", SHCL_GOOD},
			{"list", "[1, \"two\", 3]", "[x, y]", SHCL_GOOD},
			{"re", "`a\\d+`", "`a\\d+`", SHCL_GOOD},
			{"code", "echo hi", "echo hi", SHCL_GOOD},
			{"dup", "1", "1", SHCL_GOOD},
			{"stack", "[a, \"b\"]", "[a, \"b\"]", SHCL_GOOD},
			{"arr", "", "", SHCL_GOOD}, // reopened empty by the field under it
			{"arr.kid", "3", "3", SHCL_GOOD},
			{"empty", "", "", SHCL_GOOD},
			{"sp", "[ 1 ,2 ]", "[ 1 ,2 ]", SHCL_GOOD},
			{"missing", "", "", SHCL_NOT_FOUND},
			{"site", "", "", SHCL_MULTIPLE},
			{"esc", "\"a\\tb\"", "\"a\\tb\"", SHCL_GOOD},
			{"size2", "[80]", "[80]", SHCL_GOOD},
			{"sel", "a", "a", SHCL_GOOD}, // the line's own value was dropped
		};
		for (int pass = 0; pass < 2; pass++) {
			if (pass == 1) {
				const char *xy[] = {"x", "y"}; size_t xyn[] = {1, 1};
				if (shcl_set_int(rd, "size", 4, 16) != SHCL_SET_OK || shcl_set_string(rd, "port", 4, "9090", 4) != SHCL_SET_OK
					|| shcl_set_string_array(rd, "list", 4, xy, xyn, 2) != SHCL_SET_OK) fail("raw_text", "setters failed");
			}
			for (size_t k = 0; k < sizeof want / sizeof want[0]; k++) {
				const char *w = pass ? want[k].set : want[k].load;
				size_t pl = strlen(want[k].path);
				shcl_str s = shcl_raw_text(rd, want[k].path, pl);
				shcl_read_str r = shcl_read_raw_text(rd, want[k].path, pl);
				if (s.n != strlen(w) || memcmp(s.p, w, s.n) != 0) { fprintf(stderr, "  %s: got '%.*s'\n", want[k].path, (int)s.n, s.p); fail("raw_text", pass ? "after a set" : "as loaded"); }
				if (r.status != want[k].st || r.value.n != s.n || (s.n && memcmp(r.value.p, s.p, s.n) != 0)) fail("raw_text", "status twin");
			}
		}
		if (shcl_read_raw_text(rd, "a..b", 4).status != SHCL_BAD_PATH) fail("raw_text", "a..b not BadPath");
		shcl_compact(rd);
		shcl_str rc = shcl_raw_text(rd, "re", 2);
		if (rc.n != 6 || memcmp(rc.p, "`a\\d+`", 6) != 0) fail("raw_text", "lost by shcl_compact");
		shcl_free(rd);
	}
	// The get-tier value survives only on Good; Empty/BadType/NotFound all fall
	// back to the call-site default, so a real zero can't be faked. `_or` is the
	// cross-binding spelling for it, so a routine ported between two bindings
	// cannot keep the call name while changing which tier it uses. Same
	// fixture in every runner (C's convenience tier is the value types only).
	test_id("dbeg3", "convenience_tier_falls_back_only_on_good");
	{
		const char *ct = "a: 42\nb: not-a-number\ne:\nblk:\n\t```html\n\thi\n\t```\n";
		shcl_doc *cd = shcl_parse(ct, strlen(ct));
		if (shcl_get_int_or(cd, "a", 1, 9) != 42) fail("get_or", "Good did not read through");
		if (shcl_get_int_or(cd, "b", 1, 9) != 9) fail("get_or", "BadType did not fall back");
		if (shcl_get_int_or(cd, "e", 1, 9) != 9) fail("get_or", "Empty did not fall back");
		if (shcl_get_int_or(cd, "missing", 7, 9) != 9) fail("get_or", "NotFound did not fall back");
		// C's convenience tier deliberately stops at the value types, so the
		// info-string read is only reachable on the status tier here.
		{ shcl_read_str ri = shcl_read_raw_info(cd, "blk", 3);
		  if (ri.status != SHCL_GOOD || ri.value.n != 4 || memcmp(ri.value.p, "html", 4))
			  fail("get_or", "read_raw_info did not read the info-string"); }
		if (shcl_get_float_or(cd, "missing", 7, 1.5) != 1.5) fail("get_or", "float did not fall back");
		if (shcl_get_bool_or(cd, "missing", 7, 1) != 1) fail("get_or", "bool did not fall back");
		// The ok predicate and the convenience tier deliberately disagree on an
		// explicitly emptied field: one asks whether the author spoke for it, the
		// other whether there is a usable value.
		if (!shcl_status_ok(shcl_read_int(cd, "e", 1).status)) fail("status_ok", "an emptied field is not ok");
		if (shcl_status_ok(shcl_read_int(cd, "missing", 7).status)) fail("status_ok", "a missing field is ok");
		shcl_free(cd);
	}
	// A bare number takes its unit's scale, and a unit cast from a number
	// outside the enum has none, so it is BadType as with no unit at all. It
	// read 10 as 0 with Good. Same fixture in the Go runner (2026112818310409).
	test_id("dfz2g", "a_bare_number_needs_a_unit_with_a_scale");
	{
		const char *ut = "a: 10\nb: 10s\nc: 10KB\nd-ms: 10\ne-kb: 10\n";
		shcl_doc *ud = shcl_parse(ut, strlen(ut));
		const int draws[] = {SHCL_DURATION_NONE, 99, -1, SHCL_DURATION_DAYS + 1}, sraws[] = {SHCL_SIZE_NONE, 99, -1, SHCL_SIZE_TEBI + 1};
		for (size_t k = 0; k < sizeof draws / sizeof *draws; k++) {
			shcl_duration_unit du = (shcl_duration_unit)draws[k];
			shcl_read_i64 r = shcl_read_duration(ud, "a", 1, du);
			if (r.status != SHCL_BAD_TYPE || r.value != 0) fail("bare duration", "a unit with no scale read the number");
			r = shcl_read_duration(ud, "b", 1, du);
			if (r.status != SHCL_GOOD || r.value != 10000) fail("bare duration", "10s stopped reading");
			r = shcl_read_duration(ud, "d-ms", 4, du);
			if (r.status != SHCL_GOOD || r.value != 10) fail("bare duration", "the name's unit stopped reading");
			shcl_size_unit su = (shcl_size_unit)sraws[k];
			for (int decimal = 0; decimal < 2; decimal++) {
				r = shcl_read_size(ud, "a", 1, su, decimal);
				if (r.status != SHCL_BAD_TYPE || r.value != 0) fail("bare size", "a unit with no scale read the number");
				r = shcl_read_size(ud, "c", 1, su, decimal);
				if (r.status != SHCL_GOOD || r.value == 0) fail("bare size", "10KB stopped reading");
				r = shcl_read_size(ud, "e-kb", 4, su, decimal);
				if (r.status != SHCL_GOOD || r.value == 0) fail("bare size", "the name's unit stopped reading");
			}
		}
		if (shcl_read_duration(ud, "a", 1, SHCL_DURATION_SECONDS).value != 10000) fail("bare duration", "seconds");
		if (shcl_read_size(ud, "a", 1, SHCL_SIZE_KIBI, 0).value != 10240) fail("bare size", "KiB");
		shcl_free(ud);
	}
	// parse_limited: the caps exist because a document amplifies to many times
	// its byte size in memory, so shcl_read_file's byte cap alone cannot bound
	// a load. Same fixture in every runner.
	test_id("dc1yj", "parse_limited_caps");
	{
		const char *lt = "a: 1\nb: 2\nc: 3\nd: 4\n";
		shcl_doc *ld = shcl_parse_limited(lt, strlen(lt), SHCL_STANDARD, 2, 0, 0);
		size_t ncap = 0, capline = 0;
		for (size_t k = 0; k < shcl_diag_count(ld); k++)
			if (strcmp(shcl_diag_code(ld, k), "E020") == 0) { ncap++; capline = shcl_diag_line(ld, k); }
		if (ncap != 1 || capline != 4) fail("parse_limited", "want one E020 at line 4");
		if (shcl_lost_count(ld) != 1) fail("parse_limited", "the remainder must count as lost");
		if (shcl_get_int_or(ld, "a", 1, 0) != 1) fail("parse_limited", "parsed part unreadable");
		if (shcl_exists(ld, "d", 1)) fail("parse_limited", "the remainder must not parse");
		shcl_free(ld);
		// A cap crossed by the document's last content line stops nothing, so
		// nothing reports (2026110613470304; it reported one E020 before).
		ld = shcl_parse_limited("a: 1\nb: 2\nc: 3", 15, SHCL_STANDARD, 2, 0, 0);
		ncap = 0;
		for (size_t k = 0; k < shcl_diag_count(ld); k++)
			if (strcmp(shcl_diag_code(ld, k), "E020") == 0) ncap++;
		if (ncap != 0 || shcl_lost_count(ld) != 0) fail("parse_limited", "last-line cross stops nothing");
		shcl_free(ld);
		// One line may overshoot the cap by its own path.
		ld = shcl_parse_limited("x.y.z: 1\n", 9, SHCL_STANDARD, 1, 0, 0);
		ncap = 0;
		for (size_t k = 0; k < shcl_diag_count(ld); k++)
			if (strcmp(shcl_diag_code(ld, k), "E020") == 0) ncap++;
		if (ncap != 0) fail("parse_limited", "deep last line stops nothing");
		if (shcl_get_int_or(ld, "x.y.z", 5, 0) != 1) fail("parse_limited", "overshot line must stay in the document");
		shcl_free(ld);
		// 0 is no cap: identical to shcl_parse_with.
		ld = shcl_parse_limited(lt, strlen(lt), SHCL_STANDARD, 0, 0, 0);
		if (shcl_diag_count(ld) != 0) fail("parse_limited", "uncapped must match parse_with");
		shcl_free(ld);
		// Element cap, inline spelling: the whole line is refused, the rest of
		// the document is untouched.
		const char *et = "arr: [1, 2, 3]\nok: 5\n";
		ld = shcl_parse_limited(et, strlen(et), SHCL_STANDARD, 0, 2, 0);
		ncap = 0; capline = 0;
		for (size_t k = 0; k < shcl_diag_count(ld); k++)
			if (strcmp(shcl_diag_code(ld, k), "E021") == 0) { ncap++; capline = shcl_diag_line(ld, k); }
		if (ncap != 1 || capline != 1) fail("parse_limited", "want one E021 at line 1");
		if (shcl_exists(ld, "arr", 3)) fail("parse_limited", "refused line must not bind");
		if (shcl_get_int_or(ld, "ok", 2, 0) != 5) fail("parse_limited", "rest of the document unreadable");
		if (shcl_lost_count(ld) != 1) fail("parse_limited", "refused line must count as lost");
		shcl_free(ld);
		// Element cap, stacked spelling: each element line past the cap is
		// refused on its own; the array keeps what fit.
		const char *st2 = "arr:\n\t- 1\n\t- 2\n\t- 3\n";
		ld = shcl_parse_limited(st2, strlen(st2), SHCL_STANDARD, 0, 2, 0);
		ncap = 0;
		for (size_t k = 0; k < shcl_diag_count(ld); k++)
			if (strcmp(shcl_diag_code(ld, k), "E021") == 0) ncap++;
		shcl_read_i64_arr ra = shcl_read_int_array(ld, "arr", 3);
		if (ncap != 1 || ra.status != SHCL_GOOD || ra.n != 2 || ra.values[0] != 1 || ra.values[1] != 2)
			fail("parse_limited", "stacked array must keep what fit");
		shcl_free(ld);
		// A malformed array past the cap stayed E019 and kept. Since 2026-10-05
		// the cap wins over a broken value, so this is E021 now: see
		// a_cap_wins_over_a_broken_value.
		// const char *bt = "arr: [1,, 2, 3]\nk: x\n\t- 1\n";
		// ld = shcl_parse_limited(bt, strlen(bt), SHCL_STANDARD, 0, 1, 0);
		// {
		// 	shcl_str canon = shcl_to_canonical(ld);
		// 	int ok = shcl_diag_count(ld) == 2
		// 		&& shcl_diag_line(ld, 0) == 1 && strcmp(shcl_diag_code(ld, 0), "E019") == 0
		// 		&& shcl_diag_line(ld, 1) == 3 && strcmp(shcl_diag_code(ld, 1), "E011") == 0
		// 		&& shcl_lost_count(ld) == 1
		// 		&& canon.n >= 15 && memcmp(canon.p, "arr: [1,, 2, 3]", 15) == 0;
		// 	if (!ok) fail("parse_limited", "a cap over a refused line must keep that line's code");
		// }
		// shcl_free(ld);
		// The count the cap judges is the count the array reads back as,
		// spelling by spelling: quoted commas, a backslash (a character, so it
		// shields nothing), the empty array, a quoted Unicode blank (content:
		// only a space or a tab is blank, and bare it is E025). Refused at one
		// under, kept at exact. A quote that never closes made the comma after
		// it split before the value syntax; that line is E017 now and binds
		// nothing. An empty slot is E019 now, and a bare comma E026.
		static const struct { const char *spelling; size_t n; } counts[] = {
			{"[1, 2, 3]", 3}, {"[\"a, b\", c]", 2}, {"[a\\, b, c]", 3}, {"[]", 0},
			{"[ ]", 0}, {" a ", 1}, {"[\"\", '']", 2}, {"'a\", b'", 1},
			// {"\"open, b", 2},
			{"\\", 1}, {"[x,\"\xe3\x80\x80\"]", 2}, {"[x, \"\xc2\xa0y\"]", 2}, {"[80]", 1},
		};
		for (size_t ci = 0; ci < sizeof counts / sizeof counts[0]; ci++) {
			char ctext[64]; snprintf(ctext, sizeof ctext, "v: %s\n", counts[ci].spelling);
			size_t n = counts[ci].n;
			ld = shcl_parse_limited(ctext, strlen(ctext), SHCL_STANDARD, 0, n ? n : 1, 0);
			for (size_t k = 0; k < shcl_diag_count(ld); k++)
				if (strcmp(shcl_diag_code(ld, k), "E021") == 0) fail("parse_limited", "count table: refused at the exact cap");
			shcl_read_str_arr sa = shcl_read_string_array(ld, "v", 1);
			if (sa.status != SHCL_GOOD || sa.n != n)
				fail("parse_limited", "count table: element count differs from the read");
			shcl_free(ld);
			if (n >= 2) {
				ld = shcl_parse_limited(ctext, strlen(ctext), SHCL_STANDARD, 0, n - 1, 0);
				if (shcl_lost_count(ld) != 1) fail("parse_limited", "count table: not refused one under");
				shcl_free(ld);
			}
		}
		// An open quote was judged before the cap and kept the line. Since
		// 2026-10-05 the cap wins: see a_cap_wins_over_a_broken_value.
		// const char *qt = "v: [a, \"open, b]\n";
		// ld = shcl_parse_limited(qt, strlen(qt), SHCL_STANDARD, 0, 1, 0);
		// if (shcl_diag_count(ld) != 1 || strcmp(shcl_diag_code(ld, 0), "E017") != 0 || shcl_lost_count(ld) != 0) fail("parse_limited", "refused line must report the cap alone");
		// shcl_free(ld);
		// A fence whose info string splits past the cap is refused with its
		// block, in both spellings, so the body never reads as live lines. Same
		// fixture in every runner. Only a comma with a blank after it splits
		// since 20261006.
		const char *fences[] = {
			"secrets:\n\t```a, b, c, d\n\tpassword: hunter2\n\t```\nafter: 1\n",
			"secrets: ```a, b, c, d\n\tpassword: hunter2\n\t```\nafter: 1\n",
		};
		for (size_t fi = 0; fi < 2; fi++) {
			ld = shcl_parse_limited(fences[fi], strlen(fences[fi]), SHCL_STANDARD, 0, 3, 0);
			if (shcl_diag_count(ld) != 1 || strcmp(shcl_diag_code(ld, 0), "E021") != 0) fail("parse_limited", "a capped fence must report the cap alone");
			if (shcl_exists(ld, "secrets.password", 16)) fail("parse_limited", "a capped fence's body bound");
			if (shcl_get_int_or(ld, "after", 5, 0) != 1) fail("parse_limited", "the line after a capped fence's block is gone");
			if (shcl_lost_count(ld) != 1) fail("parse_limited", "a capped fence must count one lost");
			shcl_free(ld);
		}
		// Diagnostic cap: the first N are listed and one E022 tail counts the
		// rest. Its severity is Error when any unlisted one was, so a scan of
		// the list for errors still finds one and error_count stays nonzero.
		char bad[9 * 50 + 1]; bad[0] = 0;
		for (int i = 0; i < 50; i++) strcat(bad, "no colon\n");
		ld = shcl_parse_limited(bad, strlen(bad), SHCL_STANDARD, 0, 0, 10);
		if (shcl_diag_count(ld) != 11) fail("parse_limited", "diag cap: want 11 listed");
		else {
			for (size_t k = 0; k < 10; k++) if (strcmp(shcl_diag_code(ld, k), "E014") != 0) fail("parse_limited", "diag cap: listed the wrong code");
			shcl_str tm = shcl_diag_message(ld, 10);
			const char *want = "diagnostic cap of 10 reached; 40 more not listed, 40 of them errors";
			if (strcmp(shcl_diag_code(ld, 10), "E022") != 0 || shcl_diag_severity(ld, 10) != SHCL_SEV_ERROR || shcl_diag_line(ld, 10) != 0 || tm.n != strlen(want) || memcmp(tm.p, want, tm.n) != 0)
				fail("parse_limited", "diag cap: tail differs");
		}
		if (shcl_error_count(ld) != 11) fail("parse_limited", "diag cap: error count");
		shcl_free(ld);
		ld = shcl_parse_limited(bad, strlen(bad), SHCL_STRICT, 0, 0, 10);
		if (!shcl_strict_failed(ld)) fail("parse_limited", "diag cap: capped strict load must fail");
		shcl_free(ld);
		// Hints past the cap leave a Hint tail, so a document with no error
		// still loads at Strict.
		const char *hints = "x: 1\nx: 2\ny: 1\ny: 2\n";
		ld = shcl_parse_limited(hints, strlen(hints), SHCL_STRICT, 0, 0, 1);
		if (shcl_strict_failed(ld) || shcl_diag_count(ld) != 2 || strcmp(shcl_diag_code(ld, 0), "H001") != 0 || strcmp(shcl_diag_code(ld, 1), "E022") != 0 || shcl_diag_severity(ld, 1) != SHCL_SEV_HINT || shcl_error_count(ld) != 0)
			fail("parse_limited", "hint tail differs");
		else {
			shcl_str tm = shcl_diag_message(ld, 1); const char *suffix = "1 more not listed, 0 of them errors";
			if (tm.n < strlen(suffix) || memcmp(tm.p + tm.n - strlen(suffix), suffix, strlen(suffix)) != 0) fail("parse_limited", "hint tail message");
		}
		shcl_free(ld);
		// At the cap exactly, nothing is unlisted and there is no tail.
		ld = shcl_parse_limited(hints, strlen(hints), SHCL_STANDARD, 0, 0, 2);
		if (shcl_diag_count(ld) != 2) fail("parse_limited", "at the cap: a tail appeared");
		shcl_free(ld);
		// A cap diagnostic is an error, so a Strict capped load fails - with
		// the parsed part still readable.
		ld = shcl_parse_limited(lt, strlen(lt), SHCL_STRICT, 2, 0, 0);
		if (!shcl_strict_failed(ld)) fail("parse_limited", "capped strict load must fail");
		if (shcl_get_int_or(ld, "a", 1, 0) != 1) fail("parse_limited", "failed strict doc unusable");
		shcl_free(ld);
	}
	// Comment lines and kept lines build no node but cost about what one does,
	// so the node cap counts them, and a file of nothing else stops at the
	// cap. E020 goes on the first line not parsed, and a cap crossed with only
	// blanks left stops nothing. Same fixture in every runner.
	test_id("df006", "the_node_cap_counts_comment_and_kept_lines");
	{
		// The first E020's line, or 0 for none, and how many there were.
		#define E020_AT(doc, nout, atout) do { (nout) = 0; (atout) = 0; \
			for (size_t k_ = 0; k_ < shcl_diag_count(doc); k_++) \
				if (strcmp(shcl_diag_code(doc, k_), "E020") == 0) { (nout)++; (atout) = shcl_diag_line(doc, k_); } } while (0)
		size_t n = 0, at = 0;
		// The cap is 3, so the fourth line taken is the one past it, and the
		// parse stops before the fifth.
		const char *ones[] = {"# c\n", "a b\n", "# c\na b\n"};
		for (size_t c = 0; c < 3; c++) {
			size_t ol = strlen(ones[c]), tl = ol * 1000, lines = (ol / 4) * 1000;
			char *ct = (char *)malloc(tl);
			if (!ct) { fail("held lines", "out of memory"); break; }
			for (size_t r = 0; r < 1000; r++) memcpy(ct + r * ol, ones[c], ol);
			shcl_doc *hd = shcl_parse_limited(ct, tl, SHCL_STANDARD, 3, 0, 100);
			E020_AT(hd, n, at);
			if (n != 1 || at != 5) fail(ones[c], "held lines: want one E020 at line 5");
			if (shcl_lost_count(hd) != lines - 4) fail(ones[c], "held lines: wrong lost count");
			shcl_free(hd); free(ct);
		}
		// Nodes and held lines share the one count.
		const char *mt = "# c\na: 1\nb b\nc: 3\nd: 4\n";
		shcl_doc *hd = shcl_parse_limited(mt, strlen(mt), SHCL_STANDARD, 3, 0, 0);
		E020_AT(hd, n, at);
		if (n != 1 || at != 5 || shcl_get_int_or(hd, "c", 1, 0) != 3) fail("held lines", "nodes and held lines share the count");
		shcl_free(hd);
		// The comment that crosses it on the last line loads, and Strict takes it.
		mt = "a: 1\n# b\n# c\n\n\n";
		hd = shcl_parse_limited(mt, strlen(mt), SHCL_STANDARD, 2, 0, 0);
		if (shcl_diag_count(hd) != 0) fail("held lines", "last-line comment must report nothing");
		shcl_free(hd);
		hd = shcl_parse_limited(mt, strlen(mt), SHCL_STRICT, 2, 0, 0);
		if (shcl_strict_failed(hd)) fail("held lines", "last-line comment must load under Strict");
		shcl_free(hd);
		// The overshoot line stays, and the next one is the first not parsed.
		mt = "x.y.z: 1\nw: 2\n";
		hd = shcl_parse_limited(mt, strlen(mt), SHCL_STANDARD, 1, 0, 0);
		E020_AT(hd, n, at);
		if (n != 1 || at != 2 || shcl_get_int_or(hd, "x.y.z", 5, 0) != 1 || shcl_lost_count(hd) != 1) fail("held lines", "overshoot: E020 on the next line");
		shcl_free(hd);
		#undef E020_AT
	}
	test_id("ddkpc", "a_cap_wins_over_a_broken_value");
	{
		// An item or a line past the caller's element cap is E021 and dropped,
		// even when its value is broken: the cap wins over a value fault. A
		// fault in the path or the name still comes first, and a broken item
		// within the cap is still kept. Same fixture in every runner.
		static const struct { const char *text, *own; } cc[] = {
			{"arr: [1,, 2, 3]\n", "1:E019"},
			{"arr: [a, \"open, b]\n", "1:E017"},
			{"arr: [a, b, c\n", "1:E019"},
			{"arr: [a, b] c\n", "1:E019"},
			{"arr: [a, b c, d]\n", "1:E025"},
		};
		char got[256], out[256]; size_t lost;
		for (size_t i = 0; i < sizeof cc / sizeof cc[0]; i++) {
			cap_codes(cc[i].text, 1, got, sizeof got, &lost, out, sizeof out);
			if (strcmp(got, "1:E021") != 0 || lost != 1 || strstr(out, "arr")) fail("cap_wins", cc[i].text);
			cap_codes(cc[i].text, 9, got, sizeof got, &lost, out, sizeof out);
			if (strcmp(got, cc[i].own) != 0 || lost != 0) fail("cap_wins", cc[i].text);
		}
		// A bare comma outside brackets counts its pieces the same way.
		cap_codes("a: x, y, z\n", 2, got, sizeof got, &lost, out, sizeof out);
		if (strcmp(got, "1:E021") != 0) fail("cap_wins", "bare comma past the cap");
		cap_codes("a: x, y, z\n", 3, got, sizeof got, &lost, out, sizeof out);
		if (strcmp(got, "1:E026") != 0) fail("cap_wins", "bare comma within the cap");
		// A stacked item past the cap is dropped whatever it holds; within the
		// cap a broken one is kept and the list loads around it.
		cap_codes("x:\n\t- a\n\t- b\n\t- \"open\n\t- c d\nz: 1\n", 2, got, sizeof got, &lost, out, sizeof out);
		if (strcmp(got, "4:E021 5:E021") != 0 || lost != 2 || strcmp(out, "x:\n\t- a\n\t- b\nz: 1\n## SHCL format 3.0\n") != 0) fail("cap_wins", "items past the cap");
		cap_codes("x:\n\t- a\n\t- \"open\n\t- b\n", 2, got, sizeof got, &lost, out, sizeof out);
		if (strcmp(got, "3:E017") != 0 || lost != 0 || !strstr(out, "- \"open")) fail("cap_wins", "a broken item within the cap");
		// An element under a field with a value is E011, cap or not.
		cap_codes("k: x\n\t- 1\n", 1, got, sizeof got, &lost, out, sizeof out);
		if (strcmp(got, "2:E011") != 0) fail("cap_wins", "item under a value");
		// The path and the name are judged first.
		cap_codes("404: [a, b, c]\n", 1, got, sizeof got, &lost, out, sizeof out);
		if (strcmp(got, "1:E014") != 0) fail("cap_wins", "a bad name past the cap");
	}
	test_id("ddkpd", "no_colon_repair_stays_narrow");
	{
		// Only one clean name or path with no colon is repaired (E015), a bad
		// bare name like 404 included. Anything with a blank in a bare name
		// could be a name or a name and a value, so it is E014 and kept as
		// written.
		static const struct { const char *line, *quoted; } nc[] = {
			{"square-miles 300", "\"square-miles 300\""},
			{"this is ! not parseable", "\"this is ! not parseable\""},
			{"user name", "\"user name\""},
			{"user\tname", "\"user◉TAB◉name\""},
			{"a.b c", "a.\"b c\""},
		};
		char text[128], want[128];
		for (size_t i = 0; i < sizeof nc / sizeof nc[0]; i++) {
			snprintf(text, sizeof text, "k: 1\n%s\nz: 2\n", nc[i].line);
			shcl_doc *nd = shcl_parse(text, strlen(text));
			shcl_str out = shcl_to_canonical(nd);
			if (shcl_diag_count(nd) != 1 || strcmp(shcl_diag_code(nd, 0), "E014") != 0) fail("no_colon", nc[i].line);
			if (shcl_lost_count(nd) != 0) fail("no_colon", nc[i].line);
			if (!stamped_is(out, text)) fail("no_colon", nc[i].line);
			if (shcl_exists(nd, nc[i].quoted, strlen(nc[i].quoted))) fail("no_colon", nc[i].quoted);
			shcl_free(nd);
		}
		// The message names where the second word starts, as before chunk A.
		const char *mt = "a:\n\t  square-miles 300\n";
		shcl_doc *md = shcl_parse(mt, strlen(mt));
		const char *mw = "malformed line skipped: unexpected character after the path, at column 17";
		shcl_str mm = shcl_diag_count(md) ? shcl_diag_message(md, 0) : shcl_to_canonical(md);
		if (shcl_diag_count(md) == 0 || mm.n != strlen(mw) || memcmp(mm.p, mw, mm.n) != 0) fail("no_colon", "the E014 message");
		shcl_free(md);
		static const struct { const char *line, *out; } rc[] = {
			{"404", "\"404\":"}, {"-x", "\"-x\":"}, {"a.9b", "a:\n\t\"9b\":"},
		};
		for (size_t i = 0; i < sizeof rc / sizeof rc[0]; i++) {
			snprintf(text, sizeof text, "%s\n", rc[i].line);
			snprintf(want, sizeof want, "%s\n", rc[i].out);
			shcl_doc *rd = shcl_parse(text, strlen(text));
			shcl_str out = shcl_to_canonical(rd);
			if (shcl_diag_count(rd) != 1 || strcmp(shcl_diag_code(rd, 0), "E015") != 0) fail("no_colon", rc[i].line);
			if (!stamped_is(out, want)) fail("no_colon", rc[i].line);
			shcl_free(rd);
		}
	}
	// load_file/save_file: the status separates absent / unreadable / parsed
	// with errors / clean, and a save round-trips through the atomic write.
	// Same fixture in every runner.
	test_id("dd5h6", "file_tier_load_save");
	{
		char tdir[256], tfile[288];
		snprintf(tdir, sizeof tdir, "%s/shcl-filetier-%ld", tmp_root(), (long)getpid());
#ifdef _WIN32
		if (_mkdir(tdir) != 0) fail("file_tier", "mkdir failed");
#else
		if (mkdir(tdir, 0700) != 0) fail("file_tier", "mkdir failed");
#endif
		snprintf(tfile, sizeof tfile, "%s/t.shcl", tdir);
		shcl_file_status fst;
		shcl_doc *fd = shcl_load_file(tfile, &fst);
		if (fst != SHCL_FILE_NOT_FOUND) fail("file_tier", "missing file status");
		shcl_free(fd);
		fd = shcl_load_file(tdir, &fst); // a directory is not readable
		if (fst != SHCL_FILE_UNREADABLE) fail("file_tier", "directory status");
		shcl_free(fd);
		// Bad encoding is unreadable too: the parser assumes well-formed text, so a
		// binary file loading clean would read back mangled and a later save would
		// write the mangled version over the original.
		{
			// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
			FILE *bf = fopen(tfile, "wb");
			if (!bf || fputs("a: 1\nb: \xff\xfe bad\n", bf) == EOF || fclose(bf) != 0) fail("file_tier", "seed write failed");
			fd = shcl_load_file(tfile, &fst);
			if (fst != SHCL_FILE_UNREADABLE) fail("file_tier", "bad encoding status");
			if (!stamped_is(shcl_to_canonical(fd), "")) fail("file_tier", "bad encoding document");
			shcl_free(fd);
		}
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		FILE *tf = fopen(tfile, "wb");
		if (!tf || fputs("a: 1\n: broken\n", tf) == EOF || fclose(tf) != 0) fail("file_tier", "seed write failed");
		fd = shcl_load_file(tfile, &fst);
		if (fst != SHCL_FILE_HAD_ERRORS) fail("file_tier", "broken file status");
		if (shcl_get_int_or(fd, "a", 1, 0) != 1) fail("file_tier", "broken file read");
		shcl_free(fd);
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		tf = fopen(tfile, "wb");
		if (!tf || fputs("a: 1\nb: x\n", tf) == EOF || fclose(tf) != 0) fail("file_tier", "seed rewrite failed");
		fd = shcl_load_file(tfile, &fst);
		if (fst != SHCL_FILE_CLEAN) fail("file_tier", "clean file status");
		// shcl_read_file is the load's read half on its own: the exact bytes,
		// or the status. The cap counts bytes, and a file exactly at it passes.
		// Same fixture in every runner.
		{
			size_t rn = 0; shcl_file_status rst;
			char *rt = shcl_read_file(tfile, 0, &rn, &rst);
			if (!rt || rst != SHCL_FILE_CLEAN || rn != 10 || memcmp(rt, "a: 1\nb: x\n", 11) != 0) fail("file_tier", "read_file");
			free(rt);
			rt = shcl_read_file(tfile, 10, &rn, &rst);
			if (!rt || rst != SHCL_FILE_CLEAN || rn != 10) fail("file_tier", "read_file at the cap");
			free(rt);
			rt = shcl_read_file(tfile, 9, &rn, &rst);
			if (rt || rst != SHCL_FILE_UNREADABLE) fail("file_tier", "read_file past the cap");
			free(rt);
			// A cap given as the type maximum used to overflow the over-cap
			// probe and read nothing. Same fixture in every runner.
			rt = shcl_read_file(tfile, (size_t)-1, &rn, &rst);
			if (!rt || rst != SHCL_FILE_CLEAN || rn != 10 || memcmp(rt, "a: 1\nb: x\n", 11) != 0) fail("file_tier", "read_file at the largest cap");
			free(rt);
			char none[320];
			snprintf(none, sizeof none, "%s/none.shcl", tdir);
			rt = shcl_read_file(none, 0, &rn, &rst);
			if (rt || rst != SHCL_FILE_NOT_FOUND) fail("file_tier", "read_file missing");
			free(rt);
		}
		if (shcl_set_int(fd, "c", 1, 3) != SHCL_SET_OK) fail("file_tier", "set_int failed");
		if (shcl_save_file(fd, tfile, NULL) != SHCL_SAVE_OK) fail("file_tier", "save failed");
		shcl_doc *fb = shcl_load_file(tfile, &fst);
		shcl_str c1 = shcl_to_canonical(fd), c2 = shcl_to_canonical(fb);
		if (fst != SHCL_FILE_CLEAN || c1.n != c2.n || memcmp(c1.p, c2.p, c1.n) != 0) fail("file_tier", "save round-trip mismatch");
		shcl_free(fb); shcl_free(fd);
		// Creating a file and overwriting one are two different code paths in
		// the write - the create picks its own mode, the overwrite copies the
		// target's, and the publish step differs by platform (windows goes
		// through ReplaceFile, with a rename fallback). Both run everywhere: an
		// overwrite used to throw outright on windows in the python binding,
		// which no POSIX-only fixture could ever have caught. Same fixture in
		// every runner.
		{
			char fresh[320];
			snprintf(fresh, sizeof fresh, "%s/fresh.shcl", tdir);
			shcl_doc *nd = shcl_parse("a: 1\n", 5);
			for (int pass = 0; pass < 2; pass++) {
				if (shcl_save_file(nd, fresh, NULL) != SHCL_SAVE_OK) fail("file_tier", pass ? "overwrite save failed" : "new file save failed");
				shcl_doc *nb = shcl_load_file(fresh, &fst);
				shcl_str nc = shcl_to_canonical(nb);
				if (fst != SHCL_FILE_CLEAN || !stamped_is(nc, "a: 1\n")) fail("file_tier", pass ? "overwritten file round-trip" : "new file round-trip");
				shcl_free(nb);
			}
			// A new file ends up where an ordinary create puts one - 0666 narrowed
			// by the umask - and an existing one keeps the mode it had. Neither
			// is visible on stdout, so no corpus case can see either, and
			// neither is a windows concept, so the mode half is POSIX-only.
#ifndef _WIN32
			{
				char probe[320], born[320];
				snprintf(probe, sizeof probe, "%s/probe", tdir);
				snprintf(born, sizeof born, "%s/born.shcl", tdir);
				// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
				FILE *pf = fopen(probe, "wb");
				if (!pf || fclose(pf) != 0) fail("file_tier", "probe create failed");
				struct stat ps, ns;
				if (stat(probe, &ps) != 0) fail("file_tier", "probe stat failed");
				if (shcl_save_file(nd, born, NULL) != SHCL_SAVE_OK) fail("file_tier", "new file save failed");
				if (stat(born, &ns) != 0) fail("file_tier", "new file stat failed");
				if ((ns.st_mode & 0777) != (ps.st_mode & 0777)) fail("file_tier", "new file mode");
				if (chmod(born, 0640) != 0) fail("file_tier", "chmod failed");
				if (shcl_save_file(nd, born, NULL) != SHCL_SAVE_OK) fail("file_tier", "existing file save failed");
				if (stat(born, &ns) != 0) fail("file_tier", "existing file stat failed");
				if ((ns.st_mode & 0777) != 0640) fail("file_tier", "existing file mode");
				// setuid and setgid come over too: applying the mode before
				// the data lets the kernel clear them on the write.
				// BSD gives a new file the directory's group, and refuses
				// setgid on a file whose group the caller is not in.
				// codeql[cpp/empty-if] a failed chown shows in the chmod check below, and (void) can't quiet warn_unused_result
				if (chown(born, (uid_t)-1, getegid()) != 0) { /* the chmod below says */ }
				if (chmod(born, 06750) == 0 && stat(born, &ns) == 0 && (ns.st_mode & 07777) == 06750) {
					if (shcl_save_file(nd, born, NULL) != SHCL_SAVE_OK) fail("file_tier", "set-id save failed");
					if (stat(born, &ns) != 0) fail("file_tier", "set-id stat failed");
					if ((ns.st_mode & 07777) != 06750) fail("file_tier", "set-id bits lost");
				} else {
					/* Setgid is cleared when the file's group is not one of the
					   caller's, which happens on ordinary boxes. The skip was
					   silent, so this fixture passed wherever it fired. */
					printf("conformance: skipping the set-id fixture (mode came back %o, want 6750)\n", (unsigned)(ns.st_mode & 07777));
				}
				remove(probe); remove(born);
			}
#endif
			// Windows-only, and C-only in effect: a path written with the platform
			// separator, a name outside the active code page, and a drive-relative
			// target. The fixture above joins with '/', which is why none of these
			// ever failed here - the writer split on '/' alone, and every file call
			// was the code-page one, so a backslash path failed outright and a
			// non-ANSI name went to disk under a mojibake spelling. The other
			// bindings split and open through their runtimes and never had it.
#ifdef _WIN32
			{
				char bsfile[320], u8file[320], drfile[320], cwd[320];
				snprintf(bsfile, sizeof bsfile, "%s\\bs.shcl", tdir);
				for (char *p = bsfile; *p; p++) if (*p == '/') *p = '\\';
				if (shcl_save_file(nd, bsfile, NULL) != SHCL_SAVE_OK) fail("file_tier", "backslash path save failed");
				shcl_doc *bb = shcl_load_file(bsfile, &fst);
				if (fst != SHCL_FILE_CLEAN) fail("file_tier", "backslash path load");
				shcl_free(bb); remove(bsfile);
				// Checked through the wide API on purpose: the narrow calls would
				// write and read back the same wrong name, so a round trip through
				// them proves nothing.
				snprintf(u8file, sizeof u8file, "%s/\xe6\x97\xa5.shcl", tdir);
				if (shcl_save_file(nd, u8file, NULL) != SHCL_SAVE_OK) fail("file_tier", "utf-8 name save failed");
				wchar_t wname[320];
				if (MultiByteToWideChar(CP_UTF8, 0, u8file, -1, wname, 320) == 0) fail("file_tier", "widen failed");
				if (GetFileAttributesW(wname) == INVALID_FILE_ATTRIBUTES) fail("file_tier", "utf-8 name not on disk under its own spelling");
				bb = shcl_load_file(u8file, &fst);
				if (fst != SHCL_FILE_CLEAN) fail("file_tier", "utf-8 name load");
				shcl_free(bb); _wremove(wname);
				// `C:x` names x in C:'s current directory, so the save has to end up
				// beside the fixture's other files once that directory is tdir.
				if (tdir[1] == ':' && _getcwd(cwd, sizeof cwd) && _chdir(tdir) == 0) {
					snprintf(drfile, sizeof drfile, "%c:dr.shcl", tdir[0]);
					if (shcl_save_file(nd, drfile, NULL) != SHCL_SAVE_OK) fail("file_tier", "drive-relative save failed");
					if (_chdir(cwd) != 0) fail("file_tier", "chdir back failed");
					snprintf(drfile, sizeof drfile, "%s/dr.shcl", tdir);
					bb = shcl_load_file(drfile, &fst);
					if (fst != SHCL_FILE_CLEAN) fail("file_tier", "drive-relative save ended up elsewhere");
					shcl_free(bb); remove(drfile);
				}
			}
#endif
			// (NULL, 0) through the public atomic write: fwrite with a null
			// buffer is undefined even at length zero, and only the sanitized
			// build of this runner would see it.
			if (!shcl_write_file_atomic(fresh, NULL, 0, NULL)) fail("file_tier", "atomic write of (NULL, 0) failed");
			{
				FILE *ef = fopen(fresh, "rb");
				if (!ef || fgetc(ef) != EOF) fail("file_tier", "atomic write of (NULL, 0) left bytes");
				if (ef) fclose(ef);
			}
			shcl_free(nd);
			remove(fresh);
		}
		// Content-malformed lines are retained as trivia (lost 0, the line
		// survives a save); position-dependent drops count as lost and make
		// shcl_save_file refuse until the caller opts into the lossy save.
		// Same fixture in every runner.
		const char *kt = "a: 1\nsquare-miles 300\nb: 2\n";
		shcl_doc *kd = shcl_parse(kt, strlen(kt));
		if (shcl_lost_count(kd) != 0) fail("lost", "kept lost_count not 0");
		shcl_str kc = shcl_to_canonical(kd);
		if (!contains(kc.p, kc.n, "square-miles 300\n")) fail("lost", "retained line missing");
		// An indent matching no level is kept as written when it holds a space,
		// which no level the emitter writes can equal, and lost when it is tabs.
		const char *sp = "a:\n\tb: 1\n  c: 2\n\td: 3\n";
		shcl_doc *spd = shcl_parse(sp, strlen(sp));
		if (shcl_lost_count(spd) != 0) fail("lost", "spaced lost_count not 0");
		shcl_str spc = shcl_to_canonical(spd);
		if (!stamped_is(spc, sp)) fail("lost", "spaced line not kept as written");
		shcl_free(spd);
		const char *lt2 = "a:\n\t\tb: 1\n\tc: 2\n";
		shcl_doc *lo = shcl_parse(lt2, strlen(lt2));
		if (shcl_lost_count(lo) != 1) fail("lost", "lost_count not 1");
		/* A parse never read the file an earlier fixture left there. */
		remove(tfile);
		if (shcl_save_file(kd, tfile, NULL) != SHCL_SAVE_OK) fail("lost", "kept save failed");
		shcl_doc *kb = shcl_load_file(tfile, &fst);
		shcl_str kbc = shcl_to_canonical(kb);
		if (!contains(kbc.p, kbc.n, "square-miles 300\n")) fail("lost", "retained line lost through save");
		shcl_free(kb);
		if (shcl_save_file(lo, tfile, NULL) != SHCL_SAVE_REFUSED) fail("lost", "save did not refuse a lossy save");
		// lo never read what kd wrote there.
		remove(tfile);
		if (shcl_save_file_lossy(lo, tfile, NULL) != SHCL_SAVE_OK) fail("lost", "lossy save failed");
		// A refusal and a failed write are separate values, not two spellings of
		// one message, and the gate answers before any i/o - so an unwritable path
		// still reports the refusal. Same fixture in every runner.
		char bad[320];
		snprintf(bad, sizeof bad, "%s/nope/t.shcl", tdir);
		if (shcl_save_file(kd, bad, NULL) != SHCL_SAVE_FAILED) fail("lost", "a failed write did not report as one");
		if (shcl_save_file(lo, bad, NULL) != SHCL_SAVE_REFUSED) fail("lost", "refusal did not survive an unwritable path");
		// A save that keeps lines writes the dropped line back as it was, so it
		// refuses only when it falls back to canonical. Here removing the line
		// above it would make it a child of `a`.
		shcl_doc *kl = shcl_parse_keep_lines(lt2, strlen(lt2), SHCL_STANDARD);
		if (shcl_set_int(kl, "a.b", 3, 5) != SHCL_SET_OK) fail("lost", "keep set failed");
		int klk = 0;
		remove(tfile);
		if (shcl_save_file_keep_lines(kl, tfile, &klk, NULL) != SHCL_SAVE_OK || !klk) fail("lost", "keep save did not keep a dropped line");
		size_t kll = 0; shcl_file_status kls;
		char *klt = shcl_read_file(tfile, 0, &kll, &kls);
		const char *klw = "a:\n\t\tb: 5\n\tc: 2\n## SHCL format 3.0\n";
		if (!klt || kll != strlen(klw) || memcmp(klt, klw, kll) != 0) fail("lost", "keep save text mismatch");
		free(klt);
		if (shcl_remove(kl, "a.b", 3) != 1) fail("lost", "keep remove failed");
		if (shcl_save_file_keep_lines(kl, tfile, &klk, NULL) != SHCL_SAVE_REFUSED) fail("lost", "keep save did not refuse its fallback");
		shcl_free(kl);
		shcl_free(lo); shcl_free(kd);
		remove(tfile); rmdir(tdir);
	}
	// The save gate on kept lines, from inside: once the edits that lose one are
	// fixed, no public call reaches the gate, so these take a line out by hand.
	// Same fixture in every runner.
	test_id("ddesc", "a_kept_line_gone_from_the_tree_refuses_the_save");
	{
		const char *kbase = "x: 1\nr: [1, 2\ny: 3\n";
		shcl_doc *kd = shcl_parse_keep_lines(kbase, strlen(kbase), SHCL_STANDARD);
		if (!kd) abort();
		if (shcl_lost_count(kd) != 0) fail("kept_gate", "lost before the edit");
		ShclVecSize *kids = &kd->nodes.data[0].children; // the root
		ShclTrivia *yt = kd->nodes.data[kids->data[kids->len - 1]].trivia;
		if (!yt || yt->leading.len == 0 || !lead_is_kept_line(&yt->leading.data[yt->leading.len - 1])) fail("kept_gate", "no kept line on y");
		else yt->leading.len--;
		if (shcl_lost_count(kd) != 1) fail("kept_gate", "lost_count not 1");
		int kk = 1;
		text_kept(kd, &kk);
		if (kk) fail("kept_gate", "the keep save kept lines with one gone");
		char kdir[256], kfile[288];
		snprintf(kdir, sizeof kdir, "%s/shcl-keptgate-%ld", tmp_root(), (long)getpid());
		snprintf(kfile, sizeof kfile, "%s/f.shcl", kdir);
#ifdef _WIN32
		if (_mkdir(kdir) != 0) fail("kept_gate", "mkdir failed");
#else
		if (mkdir(kdir, 0700) != 0) fail("kept_gate", "mkdir failed");
#endif
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		FILE *kf = fopen(kfile, "wb");
		if (kf) { fputs(kbase, kf); fclose(kf); }
		if (shcl_save_file(kd, kfile, NULL) != SHCL_SAVE_REFUSED) fail("kept_gate", "save_file did not refuse");
		if (shcl_save_file_keep_lines(kd, kfile, &kk, NULL) != SHCL_SAVE_REFUSED) fail("kept_gate", "save_file_keep_lines did not refuse");
		size_t kn = 0; shcl_file_status kst;
		char *kt = shcl_read_file(kfile, 0, &kn, &kst);
		if (!kt || kn != strlen(kbase) || memcmp(kt, kbase, kn) != 0) fail("kept_gate", "the file changed");
		free(kt);
		shcl_free(kd);
		remove(kfile); rmdir(kdir);
	}
	// A compaction rebuilds the document, so it carries the kept-line count
	// with the lost count, or a compacted document never refuses. C only.
	test_id("ddesm", "compact_keeps_the_kept_line_count");
	{
		const char *kbase = "x: 1\nr: [1, 2\ny: 3\n";
		shcl_doc *cd = shcl_parse(kbase, strlen(kbase));
		shcl_compact(cd);
		ShclVecSize *ck = &cd->nodes.data[0].children;
		ShclTrivia *cy = cd->nodes.data[ck->data[ck->len - 1]].trivia;
		if (cy && cy->leading.len) cy->leading.len--;
		if (shcl_lost_count(cd) != 1) fail("kept_gate", "a compacted document lost a kept line and did not count it");
		shcl_free(cd);
	}
	// design.md's table: a remove takes the kept line written as the field's own
	// line, and nothing beside it.
	test_id("ddesd", "a_remove_takes_the_kept_line_heading_its_field");
	{
		const char *ht = "a: [1\n\tb: 2\ny: 3\n";
		shcl_doc *hd = shcl_parse(ht, strlen(ht));
		if (shcl_remove(hd, "a", 1) != 1) fail("kept_gate", "remove a failed");
		if (shcl_lost_count(hd) != 0) fail("kept_gate", "removing a field opened from a kept line counted it lost");
		shcl_str hc = shcl_to_canonical(hd);
		if (!stamped_is(hc, "y: 3\n")) fail("kept_gate", "removing a field opened from a kept line left more than y");
		shcl_free(hd);
	}
	{
		// design.md's table: a remove leaves the kept lines beside its target,
		// above or below it, with the comments above them (2026100307163901).
		// Then a field opened only by the lines under it goes with the last of
		// them, and its kept line stays (escblock; 2026100307163907).
		static const struct { const char *id, *name, *text, *path, *want; } rc[] = {
			{"ddf8k", "a_remove_leaves_the_kept_lines_beside_it", "x: 1\nr: [1, 2\ny: 3\n", "y", "x: 1\nr: [1, 2\n"},
			{NULL, NULL, "x: 1\nbad name: 1\ny: 3\n", "y", "x: 1\nbad name: 1\n"},
			{NULL, NULL, "j:\n\tr: [1\n\tq: 1\nz: 2\n", "j.q", "j:\n\tr: [1\nz: 2\n"},
			{NULL, NULL, "j:\n\tq: 1\n\tr: [1\nz: 2\n", "j.q", "j:\n\tr: [1\nz: 2\n"},
			{NULL, NULL, "j:\n\tq: 1\n\tr: [1\n\tw: 3\nz: 2\n", "j.q", "j:\n\tr: [1\n\tw: 3\nz: 2\n"},
			{NULL, NULL, "# on r\nr: [1\n# on y\ny: 3\nz: 1\n", "y", "# on r\nr: [1\nz: 1\n"},
			{"ddf8m", "a_field_opened_by_a_kept_line_goes_with_its_last_line", "a: [1\n\tb: 2\ny: 3\n", "a.b", "a: [1\ny: 3\n"},
			{NULL, NULL, "a: [1\n\tb: 2\n\tc: 3\ny: 3\n", "a.b", "a: [1\n\tc: 3\ny: 3\n"},
			{NULL, NULL, "a: [1\n\tb: 2\n\tr: [3\ny: 3\n", "a.b", "a: [1\n\tr: [3\ny: 3\n"},
			{NULL, NULL, "o: [9\n\ta: [1\n\t\tb: 2\ny: 3\n", "o.a.b", "o: [9\n\ta: [1\ny: 3\n"},
			{NULL, NULL, "o:\n\ta: [1\n\t\tb: 2\n", "o.a.b", "o:\n\ta: [1\n"},
		};
		for (size_t i = 0; i < sizeof rc / sizeof rc[0]; i++) {
			if (rc[i].id) test_id(rc[i].id, rc[i].name);
			shcl_doc *rd = shcl_parse(rc[i].text, strlen(rc[i].text));
			size_t n = shcl_remove(rd, rc[i].path, strlen(rc[i].path));
			shcl_str out = shcl_to_canonical(rd);
			if (n != 1 || shcl_lost_count(rd) != 0 || !stamped_is(out, rc[i].want)) {
				fail("kept_gate", rc[i].text);
			} else {
				shcl_doc *back = shcl_parse(out.p, out.n);
				shcl_str again = shcl_to_canonical(back);
				if (again.n != out.n || memcmp(again.p, out.p, out.n) != 0) fail("kept_gate", "a remove wrote text that reloads otherwise");
				shcl_free(back);
			}
			shcl_free(rd);
		}
	}
	test_id("ddggc", "a_setter_comments_out_the_kept_line_heading_its_target");
	{
		// A setter on a field a kept line opened writes that line as a comment
		// with a note, so the file has one line for the field (2026100307163907).
		static const struct { const char *text, *path, *want; } sc[] = {
			{"a: [1\n\tb: 2\ny: 3\n", "a",
				"# a: [1  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing ']' on the line\na: 5\n\tb: 2\ny: 3\n"},
			{"o:\n\ta: \"x◉Q◉\"\n\t\tb: 2\n", "o.a",
				"o:\n\t# a: \"x◉Q◉\"  ## commented out by shcl when setting o.a, 2026-10-04 00:15:00 PDT: E023 unknown escape '◉Q◉'\n\ta: 5\n\t\tb: 2\n"},
			{"p: host: a.com\n\tq: 1\n", "p",
				"# p: host: a.com  ## commented out by shcl when setting p, 2026-10-04 00:15:00 PDT: E025 a colon then a space in a bare value\np: 5\n\tq: 1\n"},
			{"r: \"open\n\tq: 1\n", "r",
				"# r: \"open  ## commented out by shcl when setting r, 2026-10-04 00:15:00 PDT: E017 unterminated quote in value\nr: 5\n\tq: 1\n"},
			{"404: x\n\tq: 1\n", "\"404\"",
				"# 404: x  ## commented out by shcl when setting \"404\", 2026-10-04 00:15:00 PDT: E014 field name needs quotes\n\"404\": 5\n\tq: 1\n"},
		};
		for (size_t i = 0; i < sizeof sc / sizeof sc[0]; i++) {
			shcl_doc *sd = shcl_parse_keep_lines(sc[i].text, strlen(sc[i].text), SHCL_STANDARD);
			int took = shcl_set_int(sd, sc[i].path, strlen(sc[i].path), 5) == SHCL_SET_OK;
			shcl_str out = shcl_to_canonical(sd);
			if (!took || shcl_lost_count(sd) != 0 || !stamped_is(out, sc[i].want)) {
				fail("kept_gate", sc[i].text);
			} else {
				shcl_doc *back = shcl_parse(out.p, out.n);
				shcl_str again = shcl_to_canonical(back);
				if (shcl_diag_count(back) != 0 || shcl_count(back, sc[i].path, strlen(sc[i].path)) != 1 || again.n != out.n || memcmp(again.p, out.p, out.n) != 0)
					fail("kept_gate", "a setter wrote text that reloads otherwise");
				shcl_free(back);
				int kept = 0;
				shcl_str keep = text_kept(sd, &kept);
				if (!kept || keep.n != out.n || memcmp(keep.p, out.p, out.n) != 0) fail("kept_gate", "a setter's keep save differs from canonical");
			}
			shcl_free(sd);
		}
		// Only the field the kept line opened: a child of it, or a field beside
		// a kept line, leaves the line as it was.
		static const struct { const char *path, *want; } bc[] = {
			{"a.c", "a: [1\n\tb: 2\n\tc: 5\n"},
			{"z", "a: [1\n\tb: 2\n\nz: 5\n"},
		};
		for (size_t i = 0; i < sizeof bc / sizeof bc[0]; i++) {
			shcl_doc *bd = shcl_parse("a: [1\n\tb: 2\n", 12);
			int took = shcl_set_int(bd, bc[i].path, strlen(bc[i].path), 5) == SHCL_SET_OK;
			shcl_str out = shcl_to_canonical(bd);
			if (!took || !stamped_is(out, bc[i].want)) fail("kept_gate", bc[i].path);
			shcl_free(bd);
		}
	}
	test_id("ddgq4", "a_setter_comments_out_every_kept_line_of_its_name");
	{
		// A setter writing `a` writes every kept line named `a` in that block
		// as the noted comment, and a field it creates goes right under the
		// first of them, so a later hand fix never gives Multiple
		// (2026100307163907).
#define SETTER_NOTE(p) "  ## commented out by shcl when setting " p ", 2026-10-04 00:15:00 PDT: E019 malformed array, no closing ']' on the line"
		static const struct { const char *text, *path, *want; size_t count; } ec[] = {
			// No loaded `a`: the new line goes under the first comment.
			{"a: [1\ny: 3\n", "a", "# a: [1" SETTER_NOTE("a") "\na: 5\ny: 3\n", 1},
			{"x: 1\na: [1\ny: 3\na: [2\n", "a", "x: 1\n# a: [1" SETTER_NOTE("a") "\na: 5\ny: 3\n# a: [2" SETTER_NOTE("a") "\n", 1},
			// What was under the line goes under the new one.
			{"a: [1\n\t# under\n\tb: [2\ny: 3\n", "a", "# a: [1" SETTER_NOTE("a") "\na: 5\n\t# under\n\tb: [2\ny: 3\n", 1},
			// At the end of a block.
			{"o:\n\tx: 1\n\ta: [1\n", "o.a", "o:\n\tx: 1\n\t# a: [1" SETTER_NOTE("o.a") "\n\ta: 5\n", 1},
			// A field made on the way writes its line too.
			{"a: [1\ny: 3\n", "a.c", "# a: [1" SETTER_NOTE("a.c") "\na:\n\tc: 5\ny: 3\n", 1},
			// A loaded `a` changes in place.
			{"a: 1\nb: [1\na: [2\n", "a", "a: 5\nb: [1\n# a: [2" SETTER_NOTE("a") "\n", 1},
			// A kept line with a kept line under it stays as it is, since as
			// a comment it would leave that line under the field above.
			// Two valid lines wrote the first one here until a setter on a
			// repeated path was refused (2026100717500010); the refusal is
			// checked below.
			// {"a: 1\na: 2\n", "a", "a: 5\na: 2\n", 2},
			{"a: 1\na: [2\n\tc: [3\n", "a", "a: 5\na: [2\n\tc: [3\n", 1},
		};
#undef SETTER_NOTE
		for (size_t i = 0; i < sizeof ec / sizeof ec[0]; i++) {
			shcl_doc *ed = shcl_parse_keep_lines(ec[i].text, strlen(ec[i].text), SHCL_STANDARD);
			int took = shcl_set_int(ed, ec[i].path, strlen(ec[i].path), 5) == SHCL_SET_OK;
			shcl_str out = shcl_to_canonical(ed);
			if (!took || shcl_lost_count(ed) != 0 || !stamped_is(out, ec[i].want)) {
				fail("kept_gate", ec[i].text);
			} else {
				shcl_doc *back = shcl_parse(out.p, out.n);
				shcl_str again = shcl_to_canonical(back);
				if (shcl_count(back, ec[i].path, strlen(ec[i].path)) != ec[i].count || again.n != out.n || memcmp(again.p, out.p, out.n) != 0)
					fail("kept_gate", "a setter's comments reload otherwise");
				shcl_free(back);
				int kept = 0;
				shcl_str keep = text_kept(ed, &kept);
				if (!kept || keep.n != out.n || memcmp(keep.p, out.p, out.n) != 0) fail("kept_gate", "a setter's keep save differs from canonical");
			}
			shcl_free(ed);
		}
		// Two valid lines stay as they are: the setter refuses the path.
		{
			static const char tv[] = "a: 1\na: 2\n";
			shcl_doc *td = shcl_parse_keep_lines(tv, strlen(tv), SHCL_STANDARD);
			int tkept = 0;
			int ttook = shcl_set_int(td, "a", 1, 5) == SHCL_SET_OK;
			shcl_str tk = text_kept(td, &tkept);
			if (ttook || !tkept || !stamped_is(tk, tv)) fail("kept_gate", "two valid lines");
			shcl_free(td);
		}
		// shcl_set_comment makes the field without touching the line.
		shcl_doc *cd = shcl_parse("a: [1\ny: 3\n", 11);
		int took = shcl_set_comment(cd, "a", 1, "n", 1) == SHCL_SET_OK;
		shcl_str out = shcl_to_canonical(cd);
		static const char cwant[] = "a: [1\ny: 3\n\n# n\na:\n";
		if (!took || !stamped_is(out, cwant)) fail("kept_gate", "set_comment beside a kept line");
		shcl_free(cd);
	}
	test_id("ddggd", "a_note_names_the_zone_or_its_offset");
	{
		// The zone's short name, else its offset; and the test clock's form.
		static const struct { int offset; const char *name, *want; } zc[] = {
			{-420, "PDT", "PDT"}, {-420, "", "UTC-07:00"}, {240, "+04", "UTC+04:00"}, {330, "IST", "IST"},
			{-150, "-0230", "UTC-02:30"}, {0, "Pacific Daylight Time", "UTC+00:00"}, {0, "", "UTC+00:00"},
		};
		char label[64], when[32], name[64];
		int offset = 0;
		for (size_t i = 0; i < sizeof zc / sizeof zc[0]; i++) {
			zone_label(zc[i].offset, zc[i].name, label);
			if (strcmp(label, zc[i].want) != 0) fail("note_clock", zc[i].want);
		}
		if (!test_clock("2026-10-04 00:15:00 -420 PDT", when, &offset, name) || strcmp(when, "2026-10-04 00:15:00") != 0 || offset != -420 || strcmp(name, "PDT") != 0)
			fail("note_clock", "the test clock with a name");
		if (!test_clock("2026-10-04 00:15:00 60", when, &offset, name) || strcmp(when, "2026-10-04 00:15:00") != 0 || offset != 60 || name[0])
			fail("note_clock", "the test clock with no name");
		if (test_clock("2026-10-04 00:15:00", when, &offset, name) || test_clock("2026-10-04 00:15:00 x PDT", when, &offset, name))
			fail("note_clock", "a bad test clock was taken");
		local_clock(when, &offset, name);
		zone_label(offset, name, label);
		int shape = strlen(when) == 19 && offset >= -14 * 60 && offset <= 14 * 60;
		for (size_t k = 0; shape && k < 19; k++) {
			char c = when[k];
			shape = (k == 4 || k == 7) ? c == '-' : k == 10 ? c == ' ' : (k == 13 || k == 16) ? c == ':' : (c >= '0' && c <= '9');
		}
		if (!shape || (strncmp(label, "UTC+", 4) != 0 && strncmp(label, "UTC-", 4) != 0 && strcmp(label, name) != 0)) fail("note_clock", when);
	}
	test_id("ddese", "a_merged_layer_owes_its_kept_lines");
	{
		const char *kbase = "x: 1\nr: [1, 2\ny: 3\n";
		shcl_doc *md = shcl_parse("a: 1\n", 5);
		shcl_doc *ml = shcl_parse(kbase, strlen(kbase));
		shcl_merge(md, ml);
		shcl_str mc = shcl_to_canonical(md);
		if (shcl_lost_count(md) != 0 || !contains(mc.p, mc.n, "r: [1, 2\n")) fail("kept_gate", "a merged layer's kept line counted as lost or went missing");
		// Owed, not just present: taking it out again is a loss.
		ShclVecSize *mk = &md->nodes.data[0].children;
		ShclTrivia *my = md->nodes.data[mk->data[mk->len - 1]].trivia;
		if (my && my->leading.len) my->leading.len--;
		if (shcl_lost_count(md) != 1) fail("kept_gate", "a merged kept line taken out did not count as lost");
		shcl_free(ml); shcl_free(md);
	}
	// design.md's table: a settled kept line on a leaf the layer replaces goes
	// with the leaf's comments, so it is no longer owed.
	test_id("ddez8", "a_replaced_leaf_takes_its_settled_kept_line");
	{
		const char *rt = "x: 0\n\tc: 2\n  a: 5\nb: 1\n";
		shcl_doc *rd = shcl_parse(rt, strlen(rt));
		if (shcl_remove(rd, "x.c", 3) != 1) fail("kept_gate", "remove x.c failed");
		shcl_str rc = shcl_to_canonical(rd);
		const char *rw = "x: 0\n# a: 5\nb: 1\n";
		if (!stamped_is(rc, rw)) fail("kept_gate", "the replaced-leaf fixture did not settle its kept line");
		shcl_doc *rl = shcl_parse("b: 9\n", 5);
		shcl_merge(rd, rl);
		rc = shcl_to_canonical(rd);
		rw = "x: 0\nb: 9\n";
		if (!stamped_is(rc, rw)) fail("kept_gate", "the replaced leaf kept its settled line");
		if (shcl_lost_count(rd) != 0) fail("kept_gate", "a replaced leaf's settled line counted as lost");
		shcl_free(rl); shcl_free(rd);
	}
	// design.md's table: the footer dedup skips a layer's kept line the base
	// already has, so that copy is not owed.
	test_id("ddez9", "a_footer_line_the_base_has_is_not_owed_twice");
	{
		const char *ft = "bad name: 1\n";
		shcl_doc *fd = shcl_parse(ft, strlen(ft));
		shcl_doc *fl = shcl_parse(ft, strlen(ft));
		shcl_merge(fd, fl);
		shcl_str fc = shcl_to_canonical(fd);
		if (!stamped_is(fc, ft)) fail("kept_gate", "the footer dedup wrote the line twice");
		if (shcl_lost_count(fd) != 0) fail("kept_gate", "a deduped footer line counted as lost");
		shcl_free(fl); shcl_free(fd);
	}
	// design.md's table: a replaced leaf takes only its own comments, the ones
	// a remove would take. A settled line or a comment past a kept line beside
	// it stays with that line.
	test_id("ddg75", "a_replaced_leaf_leaves_the_lines_beside_it");
	{
		const char *bt = "    srv: a\n  srv(x): [3\nb(x): [4\n# mine\nq: c\n";
		shcl_doc *bd = shcl_parse(bt, strlen(bt));
		shcl_str bc = shcl_to_canonical(bd);
		const char *bw = "srv: a\n# srv(x): [3\nb(x): [4\n# mine\nq: c\n";
		if (!stamped_is(bc, bw)) fail("kept_gate", "the beside fixture did not settle its kept line");
		shcl_doc *bl = shcl_parse("q: 9\n", 5);
		shcl_merge(bd, bl);
		bc = shcl_to_canonical(bd);
		bw = "srv: a\n# srv(x): [3\nb(x): [4\nq: 9\n";
		if (!stamped_is(bc, bw)) fail("kept_gate", "a replaced leaf took the lines beside it");
		if (shcl_lost_count(bd) != 0) fail("kept_gate", "a replaced leaf's neighbors counted as lost");
		shcl_free(bl); shcl_free(bd);
		const char *pt = "p:\n\tq: c\n\t# mine\n\tb(x): [4\n\t# n\n";
		const char *pl = "p:\n\tq: 9\n";
		shcl_doc *pd = shcl_parse(pt, strlen(pt));
		shcl_doc *pld = shcl_parse(pl, strlen(pl));
		shcl_merge(pd, pld);
		bc = shcl_to_canonical(pd);
		bw = "p:\n\tb(x): [4\n\t# n\n\tq: 9\n";
		if (!stamped_is(bc, bw)) fail("kept_gate", "a replaced leaf took the lines below it");
		if (shcl_lost_count(pd) != 0) fail("kept_gate", "a replaced leaf's lines below counted as lost");
		shcl_free(pld); shcl_free(pd);
	}
	// set_raw: the body's shared indent survives a reload (the closing fence's
	// indent is what comes off), the info-string is stored as a fence line
	// reads it back, and an info with a line break or a `#` has no spelling and
	// fails the write. Same fixture in every runner.
	test_id("dbxm0", "set_raw_keeps_a_shared_indent_and_trims_the_info");
	{
		shcl_doc *sd = shcl_new();
		if (shcl_set_raw(sd, "q", 1, "  a\n  b", 7, " sql ", 5) != SHCL_SET_OK) fail("set_raw", "set_raw failed");
		shcl_str sc = shcl_to_canonical(sd);
		shcl_doc *back = shcl_parse(sc.p, sc.n);
		shcl_read_str br = shcl_read_raw(back, "q", 1);
		if (br.status != SHCL_GOOD || br.value.n != 7 || memcmp(br.value.p, "  a\n  b", 7) != 0) fail("set_raw", "shared indent did not survive a reload");
		shcl_read_str bi = shcl_read_raw_info(back, "q", 1);
		if (bi.status != SHCL_GOOD || bi.value.n != 3 || memcmp(bi.value.p, "sql", 3) != 0) fail("set_raw", "info not trimmed");
		if (shcl_set_raw(sd, "q", 1, "x", 1, "a\nb", 3) == SHCL_SET_OK) fail("set_raw", "info with a newline accepted");
		br = shcl_read_raw(sd, "q", 1);
		if (br.status != SHCL_GOOD || br.value.n != 7 || memcmp(br.value.p, "  a\n  b", 7) != 0) fail("set_raw", "refused write changed the document");
		// A trailing CR is a blank and comes off, as the load takes it; one
		// mid-info is content.
		if (shcl_set_raw(sd, "q", 1, "x", 1, "ab\r", 3) != SHCL_SET_OK) fail("set_raw", "info ending in a CR refused");
		shcl_free(back);
		sc = shcl_to_canonical(sd);
		back = shcl_parse(sc.p, sc.n);
		bi = shcl_read_raw_info(back, "q", 1);
		if (bi.status != SHCL_GOOD || bi.value.n != 2 || memcmp(bi.value.p, "ab", 2) != 0) fail("set_raw", "trailing CR on an info not trimmed");
		if (shcl_set_raw(sd, "q", 1, "x", 1, "a\rb", 3) != SHCL_SET_OK) fail("set_raw", "info with a mid-string CR refused");
		shcl_free(back);
		sc = shcl_to_canonical(sd);
		back = shcl_parse(sc.p, sc.n);
		bi = shcl_read_raw_info(back, "q", 1);
		if (bi.status != SHCL_GOOD || bi.value.n != 3 || memcmp(bi.value.p, "a\rb", 3) != 0) fail("set_raw", "mid-string CR info did not round-trip");
		if (shcl_set_raw(sd, "q", 1, "x", 1, "a # b", 5) == SHCL_SET_OK) fail("set_raw", "info with a # accepted");
		// An info string has no quoting of its own: quotes are characters in
		// it, so they hide nothing, and a `#` glued to the label opens a
		// comment too.
		if (shcl_set_raw(sd, "q", 1, "x", 1, "\"a # b\"", 7) == SHCL_SET_OK) fail("set_raw", "quoted # info accepted");
		if (shcl_set_raw(sd, "q", 1, "x", 1, "c#", 2) == SHCL_SET_OK) fail("set_raw", "glued # info accepted");
		shcl_free(back);
		// A body line ending in CR has no fence spelling: the load takes the
		// whole trailing CR run off every line, so it is refused rather than
		// lost. A CR mid-line is content and still round-trips.
		if (shcl_set_raw(sd, "q", 1, "a\r\nb", 4, "", 0) == SHCL_SET_OK) fail("set_raw", "body with a line-ending CR accepted");
		if (shcl_set_raw(sd, "q", 1, "\r", 1, "", 0) == SHCL_SET_OK) fail("set_raw", "body of one CR accepted");
		if (shcl_set_raw(sd, "q", 1, "a\rb", 3, "", 0) != SHCL_SET_OK) fail("set_raw", "body with a mid-line CR refused");
		sc = shcl_to_canonical(sd);
		back = shcl_parse(sc.p, sc.n);
		br = shcl_read_raw(back, "q", 1);
		if (br.status != SHCL_GOOD || br.value.n != 3 || memcmp(br.value.p, "a\rb", 3) != 0) fail("set_raw", "mid-line CR did not survive the reload");
		shcl_free(back); shcl_free(sd);
	}
	// A link to a file that is not there yet is written through like any
	// other link: the file appears where the link points and the link stays a
	// link. Same fixture in every POSIX runner.
#ifndef _WIN32
	test_id("dbxm1", "save_creates_the_file_behind_a_dangling_symlink");
	{
		char ddir[256], dreal[288], dlink[288], dtarget[320];
		snprintf(ddir, sizeof ddir, "%s/shcl-dangling-%ld", tmp_root(), (long)getpid());
		snprintf(dreal, sizeof dreal, "%s/real", ddir);
		snprintf(dlink, sizeof dlink, "%s/c.shcl", ddir);
		snprintf(dtarget, sizeof dtarget, "%s/real/c.shcl", ddir);
		if (mkdir(ddir, 0700) != 0 || mkdir(dreal, 0700) != 0) fail("dangling", "mkdir failed");
		if (symlink("real/c.shcl", dlink) != 0) fail("dangling", "symlink failed");
		shcl_doc *dd = shcl_parse("a: 1\n", 5);
		if (shcl_save_file(dd, dlink, NULL) != SHCL_SAVE_OK) fail("dangling", "save through a dangling link failed");
		struct stat ls;
		if (lstat(dlink, &ls) != 0 || !S_ISLNK(ls.st_mode)) fail("dangling", "the link is no longer a link");
		size_t tn; char *tt = read_file(dtarget, &tn);
		if (!tt || tn != 5 + sizeof SHCL_STAMP_LINE || memcmp(tt, "a: 1\n" SHCL_STAMP_LINE "\n", tn) != 0) fail("dangling", "file not created behind the link");
		free(tt); shcl_free(dd);
		remove(dlink); remove(dtarget); rmdir(dreal); rmdir(ddir);
	}
	// Two links pointing at each other resolve to nothing, so the save fails
	// and says why. It must not "fix" the cycle by dropping a regular file over
	// one of the links. Same fixture in every POSIX runner.
	test_id("dbzrb", "save_reports_a_symlink_cycle_instead_of_replacing_it");
	{
		char cdir[256], ca[288], cb[288];
		snprintf(cdir, sizeof cdir, "%s/shcl-cycle-%ld", tmp_root(), (long)getpid());
		snprintf(ca, sizeof ca, "%s/a.shcl", cdir);
		snprintf(cb, sizeof cb, "%s/b.shcl", cdir);
		if (mkdir(cdir, 0700) != 0) fail("cycle", "mkdir failed");
		if (symlink("b.shcl", ca) != 0 || symlink("a.shcl", cb) != 0) fail("cycle", "symlink failed");
		shcl_doc *cd = shcl_parse("a: 1\n", 5);
		if (shcl_save_file(cd, ca, NULL) == SHCL_SAVE_OK) fail("cycle", "a symlink cycle saved without an error");
		struct stat cs;
		if (lstat(ca, &cs) != 0 || !S_ISLNK(cs.st_mode)) fail("cycle", "a symlink cycle was replaced by a regular file");
		if (lstat(cb, &cs) != 0 || !S_ISLNK(cs.st_mode)) fail("cycle", "a symlink cycle was replaced by a regular file");
		shcl_free(cd);
		remove(ca); remove(cb); rmdir(cdir);
	}
	// Save outcomes in design.md, the rows the CLI's own check hides. A FIFO
	// was swapped for a regular file at exit 0, a link whose text names a
	// directory made a file of that name, and Go cleaned `lnk/..` as text where
	// the kernel follows lnk first. Same fixture in every POSIX runner.
	test_id("dcvb0", "save_replaces_only_a_regular_file");
	{
		char tdir[256], tp[320], tq[320], tr[320];
		snprintf(tdir, sizeof tdir, "%s/shcl-targets-%ld", tmp_root(), (long)getpid());
		if (mkdir(tdir, 0700) != 0) fail("targets", "mkdir failed");
		shcl_doc *td = shcl_parse("a: 1\n", 5);
		struct stat ts;
		snprintf(tp, sizeof tp, "%s/p.shcl", tdir);
		if (mkfifo(tp, 0600) != 0) fail("targets", "mkfifo failed");
		if (shcl_save_file(td, tp, NULL) == SHCL_SAVE_OK) fail("targets", "a FIFO saved without an error");
		if (lstat(tp, &ts) != 0 || !S_ISFIFO(ts.st_mode)) fail("targets", "a FIFO was replaced by a regular file");
		remove(tp);
		snprintf(tp, sizeof tp, "%s/l.shcl", tdir);
		snprintf(tq, sizeof tq, "%s/d", tdir);
		if (symlink("d/", tp) != 0) fail("targets", "symlink failed");
		if (shcl_save_file(td, tp, NULL) == SHCL_SAVE_OK) fail("targets", "a link naming a directory saved without an error");
		if (lstat(tq, &ts) == 0) fail("targets", "a link naming a directory made a file");
		remove(tp);
		snprintf(tp, sizeof tp, "%s/real", tdir); if (mkdir(tp, 0700) != 0) fail("targets", "mkdir failed");
		snprintf(tp, sizeof tp, "%s/real/sub", tdir); if (mkdir(tp, 0700) != 0) fail("targets", "mkdir failed");
		snprintf(tp, sizeof tp, "%s/top", tdir); if (mkdir(tp, 0700) != 0) fail("targets", "mkdir failed");
		snprintf(tp, sizeof tp, "%s/top/lnkdir", tdir);
		snprintf(tq, sizeof tq, "%s/real/sub/f.shcl", tdir);
		if (symlink("../real/sub", tp) != 0 || symlink("../x.shcl", tq) != 0) fail("targets", "symlink failed");
		snprintf(tr, sizeof tr, "%s/top/lnkdir/f.shcl", tdir);
		if (shcl_save_file(td, tr, NULL) != SHCL_SAVE_OK) fail("targets", "save through lnk/.. failed");
		snprintf(tr, sizeof tr, "%s/real/x.shcl", tdir);
		size_t xn; char *xt = read_file(tr, &xn);
		if (!xt || xn != 5 + sizeof SHCL_STAMP_LINE || memcmp(xt, "a: 1\n" SHCL_STAMP_LINE "\n", xn) != 0) fail("targets", "file not created behind lnk/..");
		free(xt);
		remove(tr); remove(tq); remove(tp);
		snprintf(tp, sizeof tp, "%s/top", tdir); rmdir(tp);
		snprintf(tp, sizeof tp, "%s/real/sub", tdir); rmdir(tp);
		snprintf(tp, sizeof tp, "%s/real", tdir); rmdir(tp);
		rmdir(tdir);
		shcl_free(td);
	}
#endif
	// A read-only target is rewritten, as it is on POSIX, and comes back
	// read-only; no temp file is left behind. Same fixture in every runner.
#ifdef _WIN32
	test_id("dbxm2", "save_rewrites_a_read_only_file");
	{
		char rdir[256], rfile[288];
		snprintf(rdir, sizeof rdir, "%s/shcl-readonly-%ld", tmp_root(), (long)getpid());
		snprintf(rfile, sizeof rfile, "%s/ro.shcl", rdir);
		if (_mkdir(rdir) != 0) fail("readonly", "mkdir failed");
		FILE *rf = fopen(rfile, "wb");
		if (!rf || fputs("a: 1\n", rf) == EOF || fclose(rf) != 0) fail("readonly", "seed write failed");
		if (!SetFileAttributesA(rfile, GetFileAttributesA(rfile) | FILE_ATTRIBUTE_READONLY)) fail("readonly", "set read-only failed");
		/* A parse never read the file there, so these saves force. */
		shcl_save_options rforce = {0};
		rforce.force = 1;
		shcl_doc *rd = shcl_parse("a: 2\n", 5);
		if (shcl_save_file_with(rd, rfile, rforce, NULL, NULL) != SHCL_SAVE_OK) fail("readonly", "save over a read-only file failed");
		size_t rn; char *rt = read_file(rfile, &rn);
		if (!rt || !stamped_is((shcl_str){rt, rn}, "a: 2\n")) fail("readonly", "file not rewritten");
		free(rt);
		if (!(GetFileAttributesA(rfile) & FILE_ATTRIBUTE_READONLY)) fail("readonly", "file did not come back read-only");
		// Hidden and system come back too: ReplaceFile's preserve list does not
		// include the basic attributes and the fallback move keeps none, so a
		// hidden config used to come back visible.
		SetFileAttributesA(rfile, (GetFileAttributesA(rfile) & ~(DWORD)FILE_ATTRIBUTE_READONLY) | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
		shcl_doc *hd = shcl_parse("a: 3\n", 5);
		if (shcl_save_file_with(hd, rfile, rforce, NULL, NULL) != SHCL_SAVE_OK) fail("attrs", "save over a hidden file failed");
		DWORD after = GetFileAttributesA(rfile);
		if (!(after & FILE_ATTRIBUTE_HIDDEN)) fail("attrs", "file did not come back hidden");
		if (!(after & FILE_ATTRIBUTE_SYSTEM)) fail("attrs", "file did not come back system");
		shcl_free(hd);
		SetFileAttributesA(rfile, FILE_ATTRIBUTE_NORMAL);
		SetFileAttributesA(rfile, GetFileAttributesA(rfile) | FILE_ATTRIBUTE_READONLY);
		// The temp name starts with a dot, so only the two directory entries
		// are skipped, not every dotfile. A planted lookalike proves the count
		// can see one: a filter that skipped every dotfile passed with nothing
		// to count, and nothing planted it.
		char planted[320]; snprintf(planted, sizeof planted, "%s/.ro.shcl.tmp999.0", rdir);
		FILE *pf = fopen(planted, "wb"); if (!pf || fclose(pf) != 0) fail("readonly", "planting a dot-named file failed");
		DIR *rdd = opendir(rdir); int left = 0; const struct dirent *re;
		while (rdd && (re = readdir(rdd))) if (strcmp(re->d_name, ".") != 0 && strcmp(re->d_name, "..") != 0) left++;
		if (rdd) closedir(rdd);
		if (left != 2) fail("readonly", left == 1 ? "the leftover count cannot see a dot-named file" : "a temp file was left behind");
		remove(planted);
		shcl_free(rd);
		SetFileAttributesA(rfile, FILE_ATTRIBUTE_NORMAL);
		remove(rfile); rmdir(rdir);
	}
	// A publish that fails leaves errno describing it. The wide calls report
	// through GetLastError and used to leave errno at 0, so the CLI printed
	// "Success" beside exit 8. A target held open without delete sharing
	// fails the replace; a device name fails the move.
	test_id("dc3b0", "a_failed_publish_sets_errno");
	{
		char hdir[256], hfile[288];
		snprintf(hdir, sizeof hdir, "%s/shcl-held-%ld", tmp_root(), (long)getpid());
		snprintf(hfile, sizeof hfile, "%s/held.shcl", hdir);
		if (_mkdir(hdir) != 0) fail("errno", "mkdir failed");
		FILE *hf = fopen(hfile, "wb");
		if (!hf || fputs("a: 1\n", hf) == EOF || fclose(hf) != 0) fail("errno", "seed write failed");
		wchar_t wh[320];
		if (MultiByteToWideChar(CP_UTF8, 0, hfile, -1, wh, 320) == 0) fail("errno", "widen failed");
		HANDLE hold = CreateFileW(wh, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (hold == INVALID_HANDLE_VALUE) fail("errno", "hold failed");
		errno = 0;
		if (shcl_write_file_atomic(hfile, "a: 2\n", 5, NULL)) fail("errno", "write over a held file succeeded");
		if (errno == 0) fail("errno", "failed publish left errno at 0");
		CloseHandle(hold);
		errno = 0;
		if (shcl_write_file_atomic("nul", "a: 2\n", 5, NULL)) fail("errno", "write to a device name succeeded");
		if (errno == 0) fail("errno", "failed publish to a device left errno at 0");
		DIR *hdd = opendir(hdir); const struct dirent *he;
		while (hdd && (he = readdir(hdd))) if (strcmp(he->d_name, ".") != 0 && strcmp(he->d_name, "..") != 0) {
			char left[600]; snprintf(left, sizeof left, "%s/%s", hdir, he->d_name); remove(left);
		}
		if (hdd) closedir(hdd);
		rmdir(hdir);
	}
	test_id("dbxm3", "publish_failures");
	publish_failures();
	test_id("ddatg", "temp_takes_the_targets_dacl");
	temp_takes_the_targets_dacl();
#endif
	// Reads and saves must not retain: a read of a plain field hands back a
	// slice of the retained input (a million reads once grew a document by
	// 32 MB), and a save emits into scratch (200 saves of 79 KB once grew it by
	// 17 MB). The bound is one arena block, well under either regression.
	test_id("dbxm4", "reads_and_saves_do_not_retain");
	{
		char gdir[256], gfile[288];
		snprintf(gdir, sizeof gdir, "%s/shcl-retain-%ld", tmp_root(), (long)getpid());
		snprintf(gfile, sizeof gfile, "%s/g.shcl", gdir);
#ifdef _WIN32
		if (_mkdir(gdir) != 0) fail("retain", "mkdir failed");
#else
		if (mkdir(gdir, 0700) != 0) fail("retain", "mkdir failed");
#endif
		// About 30 KB: 2000 keys, so an unfixed save shows up at once.
		size_t gcap = 2000 * 16 + 1, gn = 0; char *gt = xrealloc(NULL, gcap);
		// codeql[cpp/overflowing-snprintf] gcap fits all 2000 lines, 13 bytes each
		for (int i = 0; i < 2000; i++) gn += (size_t)snprintf(gt + gn, gcap - gn, "k%04d: v%04d\n", i, i);
		shcl_doc *gd = shcl_parse(gt, gn);
		size_t before = arena_bytes(&gd->arena);
		for (int i = 0; i < 100000; i++) {
			shcl_read_str r = shcl_read_string(gd, "k0042", 5);
			if (r.status != SHCL_GOOD || r.value.n != 5 || memcmp(r.value.p, "v0042", 5) != 0) { fail("retain", "read failed"); break; }
		}
		for (int i = 0; i < 200; i++) if (shcl_save_file(gd, gfile, NULL) != SHCL_SAVE_OK) { fail("retain", "save failed"); break; }
		size_t after = arena_bytes(&gd->arena);
		if (after > before + 65536) fail("retain", "reads and saves grew the document arena");
		shcl_free(gd); free(gt);
		remove(gfile); rmdir(gdir);
	}
	// Array reads must not grow the document arena, and the release call has to
	// give back what they do allocate. C-only: the other three hand back owned
	// collections their runtime reclaims, so there is nothing to mirror.
	test_id("dbze6", "array_reads_do_not_grow_the_arena");
	{
		const char *at = "ports: [80, 443, 8080]\n";
		shcl_doc *ad = shcl_parse(at, strlen(at));
		size_t docBefore = arena_bytes(&ad->arena);
		for (int i = 0; i < 20000; i++) {
			shcl_read_i64_arr r = shcl_read_int_array(ad, "ports", 5);
			if (r.status != SHCL_GOOD || r.n != 3 || r.values[1] != 443) { fail("array_retain", "read failed"); break; }
		}
		if (arena_bytes(&ad->arena) > docBefore + 4096) fail("array_retain", "array reads grew the document arena");
		shcl_reads_release(ad);
		if (arena_bytes(&ad->reads) != 0) fail("array_retain", "release did not reclaim the read arena");
		for (int i = 0; i < 20000; i++) {
			shcl_read_i64_arr r = shcl_read_int_array(ad, "ports", 5);
			if (r.status != SHCL_GOOD) { fail("array_retain", "read after release failed"); break; }
			shcl_reads_release(ad);
		}
		if (arena_bytes(&ad->reads) > 4096) fail("array_retain", "releasing per read did not keep the arena flat");
		shcl_free(ad);
	}
	// The copy-out reads leave the read arena as they found it, so a caller
	// that never releases still stays flat. Short buffers get what fits and
	// the whole count. C-only, for the same reason as above.
	test_id("dd3r4", "copy_out_reads_leave_the_arena");
	{
		const char *at = "ports: [80, 443, 8080]\nnames: [a, \"b c\"]\nwhen: [2026-01-02T03:04:05.25Z, 2027-01-01]\nflags: [true, false]\nf: [1.5, 2]\n";
		shcl_doc *ad = shcl_parse(at, strlen(at));
		size_t readsBefore = arena_bytes(&ad->reads);
		int64_t iv[3]; double fv[2]; int bv[2]; shcl_datetime dv[2]; shcl_str sv[2]; shcl_status sl[3];
		char buf[64]; size_t n = 0, len = 0;
		for (int i = 0; i < 20000; i++) {
			if (shcl_read_int_array_to(ad, "ports", 5, iv, sl, 3, &n) != SHCL_GOOD || n != 3 || iv[2] != 8080 || sl[1] != SHCL_GOOD) { fail("copy_out", "int array"); break; }
			if (shcl_read_float_array_to(ad, "f", 1, fv, NULL, 2, &n) != SHCL_GOOD || n != 2 || fv[0] != 1.5) { fail("copy_out", "float array"); break; }
			if (shcl_read_bool_array_to(ad, "flags", 5, bv, NULL, 2, &n) != SHCL_GOOD || n != 2 || bv[0] != 1 || bv[1] != 0) { fail("copy_out", "bool array"); break; }
			if (shcl_read_datetime_array_to(ad, "when", 4, dv, NULL, 2, &n) != SHCL_GOOD || n != 2 || dv[0].year != 2026 || dv[0].frac.n != 2 || memcmp(dv[0].frac.p, "25", 2) != 0) { fail("copy_out", "datetime array"); break; }
			if (shcl_read_string_array_to(ad, "names", 5, sv, NULL, 2, &n) != SHCL_GOOD || n != 2 || sv[1].n != 3 || memcmp(sv[1].p, "b c", 3) != 0) { fail("copy_out", "string array"); break; }
			if (shcl_read_string_to(ad, "names", 5, buf, sizeof buf, &len) != SHCL_GOOD || len != 10 || strcmp(buf, "[a, \"b c\"]") != 0) { fail("copy_out", "joined string"); break; }
		}
		if (arena_bytes(&ad->reads) != readsBefore) fail("copy_out", "copy-out reads grew the read arena");
		if (shcl_read_int_array_to(ad, "ports", 5, iv, sl, 1, &n) != SHCL_GOOD || n != 3 || iv[0] != 80) fail("copy_out", "short int buffer");
		if (shcl_read_string_to(ad, "names", 5, buf, 4, &len) != SHCL_GOOD || len != 10 || strcmp(buf, "[a,") != 0) fail("copy_out", "short string buffer");
		if (shcl_read_string_to(ad, "nope", 4, buf, sizeof buf, &len) != SHCL_NOT_FOUND || len != 0 || buf[0]) fail("copy_out", "missing path");
		if (shcl_read_int_array_to(ad, "nope", 4, iv, sl, 3, &n) != SHCL_NOT_FOUND || n != 0) fail("copy_out", "missing array");
		shcl_free(ad);
	}
	// Every field of shcl_datetime is public, so a caller can hand the renderer
	// values the parser never produces - a negative year, epoch seconds in sec,
	// a frac of any length. The buffer it documents is fixed, so the render has
	// to clamp. C-only: nothing to mirror where the caller cannot supply them.
	test_id("dc119", "datetime_render_clamps");
	{
		shcl_datetime worst;
		memset(&worst, 0, sizeof worst);
		char frac[4096]; memset(frac, '9', sizeof frac);
		worst.has_date = 1; worst.year = INT32_MIN; worst.month = UINT32_MAX; worst.day = UINT32_MAX;
		worst.has_time = 1; worst.hour = UINT32_MAX; worst.minute = UINT32_MAX;
		worst.has_second = 1; worst.second = UINT32_MAX;
		worst.has_frac = 1; worst.frac.p = frac; worst.frac.n = sizeof frac;
		worst.zone = SHCL_ZONE_OFFSET; worst.off_min = INT32_MIN;
		// On the heap and exactly the documented size, so a write past it is a
		// sanitizer stop rather than a quiet stamp on the next local.
		char *out = (char *)xrealloc(NULL, SHCL_DT_BUF);
		size_t dn = shcl_datetime_str(&worst, out);
		if (dn > SHCL_DT_BUF) fail("dt_clamp", "the render outgrew the buffer it documents");
		free(out);
		// The set path renders into its own SHCL_DT_BUF array before it judges
		// the value, so it has to survive the same value - and then refuse it,
		// since nothing this shape reads back.
		shcl_doc *dd = shcl_new();
		if (shcl_set_datetime(dd, "when", 4, &worst) == SHCL_SET_OK) fail("dt_clamp", "the setter bound a datetime the reader refuses");
		if (shcl_exists(dd, "when", 4)) fail("dt_clamp", "a refused datetime left a node behind");
		shcl_free(dd);
	}
	test_id("ddp6c", "bad_path_reads_say_bad_path");
	// A path the scanner refuses, or one with a value part, is BadPath on every
	// read with a status, where a path that parses and finds nothing stays
	// NotFound. The no-status calls give their empty answer and _or its
	// default. Same fixture in every runner.
	{
		const char *bt = "site: a\n\tport: 1\n";
		shcl_doc *bd = shcl_parse(bt, strlen(bt));
		if (shcl_read_int(bd, "site(0).port", 12).status != SHCL_GOOD) fail("bad_path", "site(0).port not good");
		if (shcl_read_int(bd, "nope", 4).status != SHCL_NOT_FOUND) fail("bad_path", "nope not NotFound");
		static const char *const bps[] = {"site[0].port", "site(.port", "site..port", "", "user name", "site.port: 1", "h:p"};
		for (size_t i = 0; i < sizeof bps / sizeof bps[0]; i++) {
			const char *p = bps[i]; size_t n = strlen(p);
			shcl_read_i64 ri = shcl_read_int(bd, p, n);
			if (ri.status != SHCL_BAD_PATH || ri.value != 0) fail("bad_path", p);
			shcl_status sts[] = {
				shcl_read_float(bd, p, n).status, shcl_read_bool_(bd, p, n).status,
				shcl_read_string(bd, p, n).status, shcl_read_raw(bd, p, n).status,
				shcl_read_raw_info(bd, p, n).status, shcl_read_datetime(bd, p, n).status,
				shcl_read_duration(bd, p, n, SHCL_DURATION_NONE).status,
				shcl_read_size(bd, p, n, SHCL_SIZE_NONE, 0).status,
				shcl_read_float_array(bd, p, n).status, shcl_read_bool_array(bd, p, n).status,
				shcl_read_string_array(bd, p, n).status, shcl_read_datetime_array(bd, p, n).status,
			};
			for (size_t k = 0; k < sizeof sts / sizeof sts[0]; k++)
				if (sts[k] != SHCL_BAD_PATH) fail("bad_path", p);
			shcl_read_i64_arr ra = shcl_read_int_array(bd, p, n);
			if (ra.status != SHCL_BAD_PATH || ra.n != 0 || ra.statuses) fail("bad_path", p);
			char buf[8] = "x"; size_t len = 9; int64_t iv[2]; shcl_status sl[2]; size_t an = 9;
			if (shcl_read_string_to(bd, p, n, buf, sizeof buf, &len) != SHCL_BAD_PATH || len != 0 || buf[0]) fail("bad_path", p);
			if (shcl_read_int_array_to(bd, p, n, iv, sl, 2, &an) != SHCL_BAD_PATH || an != 0) fail("bad_path", p);
			if (shcl_get_int_or(bd, p, n, 8) != 8 || shcl_get_float_or(bd, p, n, 8.5) != 8.5 || shcl_get_bool_or(bd, p, n, 1) != 1) fail("bad_path", p);
			shcl_str *bv;
			if (shcl_count(bd, p, n) != 0 || shcl_instances(bd, p, n, &bv) != 0) fail("bad_path", p);
			if (n && shcl_children(bd, p, n, &bv) != 0) fail("bad_path", p);
		}
		// The empty path is the top level for shcl_children, as documented.
		shcl_str *kids;
		if (shcl_children(bd, "", 0, &kids) != 1 || kids[0].n != 4 || memcmp(kids[0].p, "site", 4)) fail("bad_path", "children of the empty path");
		// Last in the order, so a worst-of aggregate puts it on top.
		if (SHCL_BAD_PATH <= SHCL_MULTIPLE || strcmp(shcl_status_name(SHCL_BAD_PATH), "BadPath") || shcl_status_code(SHCL_BAD_PATH) != 1) fail("bad_path", "order, name or code");
		shcl_free(bd);
	}
	test_id("ddq63", "list_reads_say_bad_path");
	// The list reads' status twins: BadPath for a path that cannot be read,
	// NotFound for one that matches nothing, Good otherwise, with the value the
	// plain call gives. Same fixture in every runner.
	{
		const char *lt = "site: a\n\tport: 1\nsite: b\n";
		shcl_doc *ld = shcl_parse(lt, strlen(lt));
		shcl_read_usize lc = shcl_read_count(ld, "site", 4);
		if (lc.value != 2 || lc.status != SHCL_GOOD) fail("list_reads", "read_count(site)");
		lc = shcl_read_count(ld, "site(0)", 7);
		if (lc.value != 1 || lc.status != SHCL_GOOD) fail("list_reads", "read_count(site(0))");
		// An unresolved wildcard slot still counts, as in shcl_count.
		lc = shcl_read_count(ld, "site(*).port", 12);
		if (lc.value != 2 || lc.status != SHCL_GOOD) fail("list_reads", "read_count(site(*).port)");
		if (shcl_read_count(ld, "nope", 4).status != SHCL_NOT_FOUND) fail("list_reads", "read_count(nope)");
		if (shcl_read_count(ld, "nope(*)", 7).status != SHCL_NOT_FOUND) fail("list_reads", "read_count(nope(*))");
		shcl_read_str_list li = shcl_read_instances(ld, "site", 4);
		if (li.status != SHCL_GOOD || li.n != 2 || li.values[0].n != 1 || li.values[0].p[0] != 'a' || li.values[1].n != 1 || li.values[1].p[0] != 'b') fail("list_reads", "read_instances(site)");
		li = shcl_read_instances(ld, "site(*).port", 12);
		if (li.status != SHCL_GOOD || li.n != 2 || li.values[0].n != 1 || li.values[0].p[0] != '1' || li.values[1].n != 0) fail("list_reads", "read_instances(site(*).port)");
		if (shcl_read_instances(ld, "nope", 4).status != SHCL_NOT_FOUND) fail("list_reads", "read_instances(nope)");
		shcl_read_str_list lk = shcl_read_children(ld, "site(0)", 7);
		if (lk.status != SHCL_GOOD || lk.n != 1 || lk.values[0].n != 4 || memcmp(lk.values[0].p, "port", 4)) fail("list_reads", "read_children(site(0))");
		// An empty section is Good, a missing one NotFound.
		lk = shcl_read_children(ld, "site(1)", 7);
		if (lk.status != SHCL_GOOD || lk.n != 0) fail("list_reads", "read_children(site(1))");
		if (shcl_read_children(ld, "nope", 4).status != SHCL_NOT_FOUND) fail("list_reads", "read_children(nope)");
		lk = shcl_read_children(ld, "", 0);
		if (lk.status != SHCL_GOOD || lk.n != 2 || lk.values[0].n != 4 || memcmp(lk.values[0].p, "site", 4) || lk.values[1].n != 4 || memcmp(lk.values[1].p, "site", 4)) fail("list_reads", "read_children of the empty path");
		static const char *const lps[] = {"site[0].port", "site(.port", "site..port", "", "user name", "site.port: 1", "h:p"};
		for (size_t i = 0; i < sizeof lps / sizeof lps[0]; i++) {
			const char *p = lps[i]; size_t n = strlen(p);
			lc = shcl_read_count(ld, p, n);
			if (lc.value != 0 || lc.status != SHCL_BAD_PATH) fail("list_reads", p);
			li = shcl_read_instances(ld, p, n);
			if (li.n != 0 || li.status != SHCL_BAD_PATH || !li.values) fail("list_reads", p);
			lk = shcl_read_children(ld, p, n);
			if (n && (lk.n != 0 || lk.status != SHCL_BAD_PATH || !lk.values)) fail("list_reads", p);
		}
		shcl_free(ld);
	}
	test_id("ddrhd", "path_twins_say_bad_path");
	// The other path calls' status twins: BadPath for a path that cannot be
	// read, NotFound for one that reaches nothing, Multiple where a single-node
	// call meets several. Same fixture in every runner.
	{
		const char *pt = "# about site\nsite: a\n\tport: 1\nsite: b\nName: x\n";
		shcl_doc *pd = shcl_parse(pt, strlen(pt));
		shcl_read_usize pl = shcl_read_line(pd, "site(0)", 7);
		if (pl.value != 2 || pl.status != SHCL_GOOD) fail("path_twins", "read_line(site(0))");
		pl = shcl_read_line(pd, "site", 4);
		if (pl.value != 0 || pl.status != SHCL_MULTIPLE) fail("path_twins", "read_line(site)");
		if (shcl_read_line(pd, "site(*).port", 12).status != SHCL_MULTIPLE) fail("path_twins", "read_line(site(*).port)");
		if (shcl_read_line(pd, "nope", 4).status != SHCL_NOT_FOUND) fail("path_twins", "read_line(nope)");
		shcl_read_str pa = shcl_read_authored_name(pd, "name", 4);
		if (pa.status != SHCL_GOOD || pa.value.n != 4 || memcmp(pa.value.p, "Name", 4)) fail("path_twins", "read_authored_name(name)");
		pa = shcl_read_authored_name(pd, "site", 4);
		if (pa.status != SHCL_MULTIPLE || pa.value.n != 0) fail("path_twins", "read_authored_name(site)");
		if (shcl_read_authored_name(pd, "nope", 4).status != SHCL_NOT_FOUND) fail("path_twins", "read_authored_name(nope)");
		shcl_read_usize_list pls = shcl_read_lines(pd, "site", 4);
		if (pls.status != SHCL_GOOD || pls.n != 2 || pls.values[0] != 2 || pls.values[1] != 4) fail("path_twins", "read_lines(site)");
		// An unresolved wildcard slot still counts, as in shcl_read_count.
		pls = shcl_read_lines(pd, "site(*).port", 12);
		if (pls.status != SHCL_GOOD || pls.n != 2 || pls.values[0] != 3 || pls.values[1] != 0) fail("path_twins", "read_lines(site(*).port)");
		if (shcl_read_lines(pd, "nope", 4).status != SHCL_NOT_FOUND) fail("path_twins", "read_lines(nope)");
		if (shcl_read_lines(pd, "nope(*)", 7).status != SHCL_NOT_FOUND) fail("path_twins", "read_lines(nope(*))");
		shcl_read_str_list pc = shcl_read_comments(pd, "site", 4);
		if (pc.status != SHCL_GOOD || pc.n != 1 || pc.values[0].n != 12 || memcmp(pc.values[0].p, "# about site", 12)) fail("path_twins", "read_comments(site)");
		// A node with no comment is Good, a missing one NotFound, and so is a
		// wildcard whose slots all miss.
		pc = shcl_read_comments(pd, "site(1)", 7);
		if (pc.status != SHCL_GOOD || pc.n != 0 || !pc.values) fail("path_twins", "read_comments(site(1))");
		if (shcl_read_comments(pd, "nope", 4).status != SHCL_NOT_FOUND) fail("path_twins", "read_comments(nope)");
		if (shcl_read_comments(pd, "site(*).nope", 12).status != SHCL_NOT_FOUND) fail("path_twins", "read_comments(site(*).nope)");
		shcl_read_bool pe = shcl_read_exists(pd, "site(*).port", 12);
		if (pe.value != 1 || pe.status != SHCL_GOOD) fail("path_twins", "read_exists(site(*).port)");
		pe = shcl_read_exists(pd, "site(*).nope", 12);
		if (pe.value != 0 || pe.status != SHCL_NOT_FOUND) fail("path_twins", "read_exists(site(*).nope)");
		if (shcl_read_exists(pd, "nope", 4).status != SHCL_NOT_FOUND) fail("path_twins", "read_exists(nope)");
		static const char *const pps[] = {"site[0].port", "site(.port", "site..port", "", "user name", "site.port: 1", "h:p"};
		for (size_t i = 0; i < sizeof pps / sizeof pps[0]; i++) {
			const char *p = pps[i]; size_t n = strlen(p);
			pl = shcl_read_line(pd, p, n);
			if (pl.value != 0 || pl.status != SHCL_BAD_PATH) fail("path_twins", p);
			pa = shcl_read_authored_name(pd, p, n);
			if (pa.value.n != 0 || pa.status != SHCL_BAD_PATH) fail("path_twins", p);
			pls = shcl_read_lines(pd, p, n);
			if (pls.n != 0 || pls.status != SHCL_BAD_PATH || !pls.values) fail("path_twins", p);
			pc = shcl_read_comments(pd, p, n);
			if (pc.n != 0 || pc.status != SHCL_BAD_PATH || !pc.values) fail("path_twins", p);
			pe = shcl_read_exists(pd, p, n);
			if (pe.value != 0 || pe.status != SHCL_BAD_PATH) fail("path_twins", p);
			pl = shcl_try_clear_comments(pd, p, n);
			if (pl.value != 0 || pl.status != SHCL_BAD_PATH) fail("path_twins", p);
			pl = shcl_try_remove(pd, p, n);
			if (pl.value != 0 || pl.status != SHCL_BAD_PATH) fail("path_twins", p);
		}
		{
			char was[128]; shcl_str c = shcl_to_canonical(pd);
			size_t wn = c.n < sizeof was ? c.n : sizeof was;
			memcpy(was, c.p, wn);
			shcl_doc *fresh = shcl_parse(pt, strlen(pt));
			c = shcl_to_canonical(fresh);
			if (c.n != wn || memcmp(c.p, was, wn)) fail("path_twins", "a bad path changed the document");
			shcl_free(fresh);
		}
		// A node a setter built has no source line, and says Good.
		if (shcl_set_int(pd, "built", 5, 1) != SHCL_SET_OK) fail("path_twins", "set_int(built)");
		pl = shcl_read_line(pd, "built", 5);
		if (pl.value != 0 || pl.status != SHCL_GOOD) fail("path_twins", "read_line(built)");
		pl = shcl_try_clear_comments(pd, "site(1)", 7);
		if (pl.value != 0 || pl.status != SHCL_GOOD) fail("path_twins", "try_clear_comments(site(1))");
		if (shcl_try_clear_comments(pd, "nope", 4).status != SHCL_NOT_FOUND) fail("path_twins", "try_clear_comments(nope)");
		pl = shcl_try_clear_comments(pd, "site", 4);
		if (pl.value != 1 || pl.status != SHCL_GOOD) fail("path_twins", "try_clear_comments(site)");
		pl = shcl_try_remove(pd, "site(*).port", 12);
		if (pl.value != 1 || pl.status != SHCL_GOOD) fail("path_twins", "try_remove(site(*).port)");
		pl = shcl_try_remove(pd, "site(*).port", 12);
		if (pl.value != 0 || pl.status != SHCL_NOT_FOUND) fail("path_twins", "second try_remove(site(*).port)");
		if (shcl_try_remove(pd, "nope", 4).status != SHCL_NOT_FOUND) fail("path_twins", "try_remove(nope)");
		pl = shcl_try_remove(pd, "site", 4);
		if (pl.value != 2 || pl.status != SHCL_GOOD) fail("path_twins", "try_remove(site)");
		shcl_free(pd);
	}
	// check_set_path: the path's half of a setter's status. Same fixture in
	// every runner.
	test_id("daqtc", "check_set_path_names_the_failure");
	{
		const char *wt = "a:\n\tb: 1\n";
		shcl_doc *wd = shcl_parse(wt, strlen(wt));
		if (shcl_check_set_path(wd, "a.b", 3) != SHCL_SET_OK) fail("check_set_path", "a.b not writable");
		if (shcl_check_set_path(wd, "a.new(Boston).x", 15) != SHCL_SET_OK) fail("check_set_path", "creatable path not writable");
		if (shcl_check_set_path(wd, "", 0) != SHCL_SET_BAD_PATH) fail("check_set_path", "empty path not bad");
		if (shcl_check_set_path(wd, "a..b", 4) != SHCL_SET_BAD_PATH) fail("check_set_path", "a..b not bad");
		if (shcl_check_set_path(wd, "a.b: 2", 6) != SHCL_SET_VALUE_IN_PATH) fail("check_set_path", "value part not flagged");
		if (shcl_check_set_path(wd, "a(*).b", 6) != SHCL_SET_WILDCARD) fail("check_set_path", "wildcard not flagged");
		if (shcl_check_set_path(wd, "a(5).b", 6) != SHCL_SET_NO_SUCH_INDEX) fail("check_set_path", "a(5) not flagged");
		if (shcl_check_set_path(wd, "nope(0).b", 9) != SHCL_SET_NO_SUCH_INDEX) fail("check_set_path", "off-tree index not flagged");
		{
			char deep[1026]; size_t dn = 0; // 513 segments: "d.d.d..."
			for (size_t i = 0; i < 513; i++) { if (i) deep[dn++] = '.'; deep[dn++] = 'd'; }
			if (shcl_check_set_path(wd, deep, dn) != SHCL_SET_TOO_DEEP) fail("check_set_path", "513 segments not too deep");
		}
		// A literal line break is writable wherever a path can have one: a name
		// emits through the name escaper and a selector value through the value
		// emitter, and both write a break \n and read it back as one. The
		// selector was refused while the value emitter still wrote elements in
		// their source spelling and had nothing to escape with. Not
		// corpus-pinnable - an ops line cannot contain a raw newline.
		if (shcl_check_set_path(wd, "a(\"p\nq\").b", 10) != SHCL_SET_OK) fail("check_set_path", "newline in selector not writable");
		if (shcl_check_set_path(wd, "\"x\ny\".b", 7) != SHCL_SET_OK) fail("check_set_path", "newline in name not writable");
		if (shcl_check_set_path(wd, "\"x\\ny\".b", 8) != SHCL_SET_OK) fail("check_set_path", "escaped newline not writable");
		// The probe never creates: the doc is unchanged after all of the above.
		if (shcl_count(wd, "a", 1) != 1) fail("check_set_path", "probe created nodes");
		shcl_free(wd);
	}
	// The values a setter refuses on a path shcl_check_set_path passes. Each
	// one here is refused, writes nothing, and the path checks OK. Same fixture
	// in every runner. setter_status_names_each_refusal has the status each one
	// gives.
	test_id("ddp7e", "refused_values_pass_the_path_check");
	{
		const char *rt = "ports: [80, 443]\nsec:\n\tx: 1\n";
		shcl_doc *base = shcl_parse(rt, strlen(rt));
		shcl_str bw = shcl_to_canonical(base);
		char *want = malloc(bw.n + 1);
		if (!want) { fprintf(stderr, "out of memory\n"); exit(1); }
		memcpy(want, bw.p, bw.n);
		size_t wantn = bw.n;
		shcl_free(base);
		shcl_datetime month13;
		memset(&month13, 0, sizeof month13);
		month13.has_date = 1; month13.year = 2026; month13.month = 13; month13.day = 1;
		const double inf_arr[] = {1.0, -INFINITY};
		const int64_t two[] = {1, 2};
		static const char *const what[] = {
			"NaN float", "infinite float", "infinite float in an array", "month 13",
			"raw info with #", "raw info with a line break", "raw body line ending in CR",
			"comment with a line break", "literal of two values", "literal with an open quote",
			"literal with a line break", "array on a field with lines under it",
			"literal array on a field with lines under it",
			// The path check says UnderArray for this one now
			// (2026100907362300), since no value could go there.
			// setter_status_names_each_refusal has it.
			// "field under an array",
		};
		static const char *const at[] = {"f", "f", "f", "t", "r", "r", "r", "sec.x", "l", "l", "l", "sec", "sec" /* , "ports.x" */};
		for (size_t i = 0; i < sizeof what / sizeof what[0]; i++) {
			shcl_doc *rd = shcl_parse(rt, strlen(rt));
			shcl_set_status took = SHCL_SET_OK;
			switch (i) {
			case 0: took = shcl_set_float(rd, "f", 1, NAN); break;
			case 1: took = shcl_set_float(rd, "f", 1, INFINITY); break;
			case 2: took = shcl_set_float_array(rd, "f", 1, inf_arr, 2); break;
			case 3: took = shcl_set_datetime(rd, "t", 1, &month13); break;
			case 4: took = shcl_set_raw(rd, "r", 1, "body", 4, "sh # x", 6); break;
			case 5: took = shcl_set_raw(rd, "r", 1, "body", 4, "sh\nx", 4); break;
			case 6: took = shcl_set_raw(rd, "r", 1, "a\r\nb", 4, "", 0); break;
			case 7: took = shcl_set_comment(rd, "sec.x", 5, "a\nb", 3); break;
			case 8: took = shcl_set_literal(rd, "l", 1, "a, b", 4); break;
			case 9: took = shcl_set_literal(rd, "l", 1, "\"abc", 4); break;
			case 10: took = shcl_set_literal(rd, "l", 1, "a\nb", 3); break;
			case 11: took = shcl_set_int_array(rd, "sec", 3, two, 2); break;
			case 12: took = shcl_set_literal(rd, "sec", 3, "[1, 2]", 6); break;
			/* codeql[cpp/commented-out-code] a case commented out in 4aea318a, kept since old tests aren't deleted */
			// default: took = shcl_set_int(rd, "ports.x", 7, 1); break;
			default: break;
			}
			if (took == SHCL_SET_OK) fail("refused_values", what[i]);
			if (shcl_check_set_path(rd, at[i], strlen(at[i])) != SHCL_SET_OK) fail("refused_values", what[i]);
			shcl_str got = shcl_to_canonical(rd);
			if (got.n != wantn || memcmp(got.p, want, wantn)) fail("refused_values", what[i]);
			shcl_free(rd);
		}
		free(want);
	}
	// Text that is not valid UTF-8 would save as a file whose next load fails
	// whole. Every setter that takes text refuses it, as Go's do: it gives
	// SHCL_SET_NOT_UTF8, writes nothing, and the path checks OK. The same cases
	// are in the Python runner, with a lone surrogate.
	test_id("ddp8k", "setters_refuse_text_that_is_not_utf8");
	{
		const char *ut = "sec:\n\tx: 1\nsrv: a\n";
		shcl_doc *base = shcl_parse(ut, strlen(ut));
		shcl_str bw = shcl_to_canonical(base);
		char *want = malloc(bw.n + 1);
		if (!want) { fprintf(stderr, "out of memory\n"); exit(1); }
		memcpy(want, bw.p, bw.n);
		size_t wantn = bw.n;
		shcl_free(base);
		static const char bad[] = "a\xff" "b", cut[] = "a\xc3", sur[] = "a\xed\xa0\x80" "b", over[] = "a\xc0\xaf";
		const char *const arr[] = {"ok", bad};
		const size_t lens[] = {2, sizeof bad - 1};
		static const char *const at[] = {
			"s", "s", "s", "s", "s", "s", "s", "sec.x", "r", "r", "r", "l", "l", "l", "l",
			// A path that is not UTF-8 checks BadPath now, from
			// shcl_check_set_path as from the setter (2026100907362300), so
			// these moved to setter_status_names_each_refusal.
			// "\"a\xff" "b\"", "\"a\xff" "b\".x", "srv(a\xff" "b).x", "srv(\"a\xff" "b\").x", "\"a\xff" "b\"",
		};
		for (size_t i = 0; i < sizeof at / sizeof at[0]; i++) {
			shcl_doc *ud = shcl_parse(ut, strlen(ut));
			const char *p = at[i]; size_t pn = strlen(p);
			shcl_set_status took = SHCL_SET_OK;
			switch (i) {
			case 0: took = shcl_set_string(ud, p, pn, bad, sizeof bad - 1); break;
			case 1: took = shcl_set_string(ud, p, pn, cut, sizeof cut - 1); break;
			case 2: took = shcl_set_string(ud, p, pn, sur, sizeof sur - 1); break;
			case 3: took = shcl_set_string(ud, p, pn, over, sizeof over - 1); break;
			case 4: took = shcl_set_string_default(ud, p, pn, bad, sizeof bad - 1); break;
			case 5: took = shcl_set_string_array(ud, p, pn, arr, lens, 2); break;
			case 6: took = shcl_set_string_array_default(ud, p, pn, arr, lens, 2); break;
			case 7: took = shcl_set_comment(ud, p, pn, bad, sizeof bad - 1); break;
			case 8: took = shcl_set_raw(ud, p, pn, bad, sizeof bad - 1, "", 0); break;
			case 9: took = shcl_set_raw(ud, p, pn, "body", 4, bad, sizeof bad - 1); break;
			case 10: took = shcl_set_raw_default(ud, p, pn, bad, sizeof bad - 1, "", 0); break;
			case 11: took = shcl_set_literal(ud, p, pn, bad, sizeof bad - 1); break;
			case 12: took = shcl_set_literal(ud, p, pn, "\"a\xff" "b\"", 5); break;
			case 13: took = shcl_set_literal(ud, p, pn, "[ok, a\xff" "b]", 9); break;
			case 14: took = shcl_set_literal_default(ud, p, pn, bad, sizeof bad - 1); break;
			/* codeql[cpp/commented-out-code] cases commented out in 4aea318a, kept since old tests aren't deleted */
			// case 19: took = shcl_set_comment(ud, p, pn, "c", 1); break;
			// default: took = shcl_set_int(ud, p, pn, 1); break;
			default: break;
			}
			char what[32];
			snprintf(what, sizeof what, "case %zu", i);
			if (took != SHCL_SET_NOT_UTF8) fail("not_utf8", what);
			if (shcl_check_set_path(ud, p, pn) != SHCL_SET_OK) fail("not_utf8", what);
			shcl_str got = shcl_to_canonical(ud);
			if (got.n != wantn || memcmp(got.p, want, wantn)) fail("not_utf8", what);
			shcl_free(ud);
		}
		free(want);
	}
	// A setter on a path that matches more than one field at any step writes
	// nothing and the path checks MULTIPLE, so a write never says OK where the
	// read after it would say Multiple. An index or value selector picks one.
	// Same fixture in every runner.
	test_id("ddp8h", "repeated_path_refuses_a_setter");
	{
		const char *mt = "port: 1\nport: 2\nsite: a\n\troot: /x\nsite: b\n\troot: /y\nsec:\n\tk: 1\n\tk: 2\n";
		shcl_doc *base = shcl_parse(mt, strlen(mt));
		shcl_str bw = shcl_to_canonical(base);
		char *want = malloc(bw.n + 1);
		if (!want) { fprintf(stderr, "out of memory\n"); exit(1); }
		memcpy(want, bw.p, bw.n);
		size_t wantn = bw.n;
		shcl_free(base);
		const int64_t nine[] = {9};
		static const char *const at[] = {
			"port", "port", "port", "port", "port", "port", "port", "port", "port",
			"site.root", "site.new", "site.new", "sec.k", "sec.k.x",
		};
		for (size_t i = 0; i < sizeof at / sizeof at[0]; i++) {
			shcl_doc *md = shcl_parse(mt, strlen(mt));
			const char *p = at[i]; size_t pn = strlen(p);
			shcl_set_status took = SHCL_SET_OK;
			switch (i) {
			case 0: took = shcl_set_int(md, p, pn, 9); break;
			case 1: took = shcl_set_string(md, p, pn, "9", 1); break;
			case 2: took = shcl_set_literal(md, p, pn, "9", 1); break;
			case 3: took = shcl_set_int_array(md, p, pn, nine, 1); break;
			case 4: took = shcl_set_empty(md, p, pn); break;
			case 5: took = shcl_set_raw(md, p, pn, "x", 1, "", 0); break;
			case 6: took = shcl_set_comment(md, p, pn, "c", 1); break;
			case 7: took = shcl_set_int_default(md, p, pn, 9); break;
			case 8: took = shcl_set_literal_default(md, p, pn, "9", 1); break;
			case 9: took = shcl_set_string(md, p, pn, "/z", 2); break;
			case 10: took = shcl_set_string(md, p, pn, "v", 1); break;
			case 11: took = shcl_set_string_default(md, p, pn, "v", 1); break;
			default: took = shcl_set_int(md, p, pn, 9); break;
			}
			if (took != SHCL_SET_MULTIPLE) fail("repeated_path", p);
			if (shcl_check_set_path(md, p, pn) != SHCL_SET_MULTIPLE) fail("repeated_path", p);
			shcl_str got = shcl_to_canonical(md);
			if (got.n != wantn || memcmp(got.p, want, wantn)) fail("repeated_path", p);
			shcl_free(md);
		}
		free(want);
		shcl_doc *md = shcl_parse(mt, strlen(mt));
		if (shcl_set_int(md, "port(1)", 7, 9) != SHCL_SET_OK || shcl_set_string(md, "site(1).root", 12, "/z", 2) != SHCL_SET_OK
			|| shcl_set_string(md, "site(a).root", 12, "/w", 2) != SHCL_SET_OK || shcl_set_int(md, "sec.k(0)", 8, 7) != SHCL_SET_OK)
			fail("repeated_path", "a setter naming one instance was refused");
		shcl_read_str rb = shcl_read_string(md, "site(b).root", 12), ra = shcl_read_string(md, "site(a).root", 12);
		if (shcl_get_int_or(md, "port(0)", 7, 0) != 1 || shcl_get_int_or(md, "port(1)", 7, 0) != 9
			|| shcl_get_int_or(md, "sec.k(0)", 8, 0) != 7 || rb.value.n != 2 || memcmp(rb.value.p, "/z", 2)
			|| ra.value.n != 2 || memcmp(ra.value.p, "/w", 2))
			fail("repeated_path", "wrote the wrong instance");
		// A remove takes every instance it matches, as a read sees them.
		if (shcl_remove(md, "port", 4) != 2 || shcl_check_set_path(md, "port", 4) != SHCL_SET_OK) fail("repeated_path", "remove");
		shcl_free(md);
	}
	// Every status a setter gives, in the order every binding numbers them,
	// and the names the other three print. Same fixture in every runner.
	test_id("ddq8b", "setter_status_values_in_order");
	{
		static const shcl_set_status all[] = {
			SHCL_SET_OK, SHCL_SET_BAD_PATH, SHCL_SET_VALUE_IN_PATH, SHCL_SET_WILDCARD, SHCL_SET_NO_SUCH_INDEX,
			SHCL_SET_TOO_DEEP, SHCL_SET_MULTIPLE, SHCL_SET_UNDER_ARRAY, SHCL_SET_HAS_CHILDREN, SHCL_SET_NOT_FINITE,
			SHCL_SET_BAD_DATETIME, SHCL_SET_BAD_RAW_INFO, SHCL_SET_BAD_RAW_BODY, SHCL_SET_BAD_COMMENT,
			SHCL_SET_NOT_ONE_VALUE, SHCL_SET_NOT_UTF8, SHCL_SET_OUT_OF_RANGE, SHCL_SET_NO_READ_BACK, SHCL_SET_RAW_BLOCK,
		};
		static const char *const snames[] = {
			"Ok", "BadPath", "ValueInPath", "Wildcard", "NoSuchIndex", "TooDeep", "Multiple", "UnderArray",
			"HasChildren", "NotFinite", "BadDateTime", "BadRawInfo", "BadRawBody", "BadComment", "NotOneValue",
			"NotUtf8", "OutOfRange", "NoReadBack", "RawBlock",
		};
		if (sizeof all / sizeof all[0] != sizeof snames / sizeof snames[0]) fail("setter_status_order", "a value and its name are not one to one");
		for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
			if ((size_t)all[i] != i) fail("setter_status_order", snames[i]);
			if (strcmp(shcl_set_status_name(all[i]), snames[i]) != 0) fail("setter_status_order", snames[i]);
		}
	}
	// A setter's status names why it wrote nothing. A path reason is the one
	// shcl_check_set_path gives, and wins over a value reason when both apply,
	// since the path is what to fix first; a value reason comes with a path
	// that checks OK. A default form on a path already there writes nothing and
	// gives what the plain setter would. Same fixture in every runner, plus C's
	// own: SHCL_SET_NOT_UTF8 for value, comment, info and body text, ahead of
	// the other value reasons, and SHCL_SET_BAD_PATH for a path that is not
	// UTF-8. OUT_OF_RANGE and NO_READ_BACK have no case: an int64_t is in
	// range, and no other value is known that fails to read back.
	test_id("ddq8c", "setter_status_names_each_refusal");
	{
		const char *st = "a:\n\tb: 1\nports: [80, 443]\nsec:\n\tx: 1\nport: 1\nport: 2\n";
		shcl_datetime month13;
		memset(&month13, 0, sizeof month13);
		month13.has_date = 1; month13.year = 2026; month13.month = 13; month13.day = 1;
		char deep[1026]; size_t dn = 0; // 513 segments: "d.d.d..."
		for (size_t i = 0; i < 513; i++) { if (i) deep[dn++] = '.'; deep[dn++] = 'd'; }
		deep[dn] = 0;
		const int64_t two[] = {1, 2}, one[] = {1};
		const double inf_pair[] = {1, INFINITY};
		static const char bad[] = "a\xff" "b";
		const char *const sv[] = {"v"}, *const sbad[] = {"x", bad};
		const size_t svl[] = {1}, sbadl[] = {1, sizeof bad - 1};
		static const struct { const char *path; shcl_set_status want; } sc[] = {
			{"a.b", SHCL_SET_OK}, {"a.c", SHCL_SET_OK}, {"a.b", SHCL_SET_OK},
			{"", SHCL_SET_BAD_PATH}, {"a..b", SHCL_SET_BAD_PATH}, {"a.b: 2", SHCL_SET_VALUE_IN_PATH},
			{"a(*).b", SHCL_SET_WILDCARD}, {"a(5).b", SHCL_SET_NO_SUCH_INDEX}, {NULL, SHCL_SET_TOO_DEEP},
			{"port", SHCL_SET_MULTIPLE}, {"ports.x", SHCL_SET_UNDER_ARRAY}, {"ports.x.y", SHCL_SET_UNDER_ARRAY},
			{"ports.x", SHCL_SET_UNDER_ARRAY}, {"ports.x", SHCL_SET_UNDER_ARRAY},
			{"sec", SHCL_SET_HAS_CHILDREN}, {"sec", SHCL_SET_HAS_CHILDREN}, {"sec", SHCL_SET_HAS_CHILDREN},
			{"f", SHCL_SET_NOT_FINITE}, {"f", SHCL_SET_NOT_FINITE}, {"a.b", SHCL_SET_NOT_FINITE},
			{"t", SHCL_SET_BAD_DATETIME},
			{"r", SHCL_SET_BAD_RAW_INFO}, {"r", SHCL_SET_BAD_RAW_INFO}, {"a.b", SHCL_SET_BAD_RAW_INFO},
			{"r", SHCL_SET_BAD_RAW_BODY}, {"sec.x", SHCL_SET_BAD_COMMENT},
			{"l", SHCL_SET_NOT_ONE_VALUE}, {"l", SHCL_SET_NOT_ONE_VALUE}, {"l", SHCL_SET_NOT_ONE_VALUE}, {"a.b", SHCL_SET_NOT_ONE_VALUE},
			// Both halves wrong: the path's reason.
			{"a(*).b", SHCL_SET_WILDCARD}, {"ports.x", SHCL_SET_UNDER_ARRAY}, {"a..b", SHCL_SET_BAD_PATH},
			{"a(5).b", SHCL_SET_NO_SUCH_INDEX}, {"port", SHCL_SET_MULTIPLE}, {"port", SHCL_SET_MULTIPLE},
			// C's own: text that is not UTF-8. It wins over the other value
			// reasons, and a path's reason still wins over it.
			{"s", SHCL_SET_NOT_UTF8}, {"s", SHCL_SET_NOT_UTF8}, {"s", SHCL_SET_NOT_UTF8}, {"s", SHCL_SET_NOT_UTF8},
			{"sec.x", SHCL_SET_NOT_UTF8}, {"sec.x", SHCL_SET_NOT_UTF8},
			{"r", SHCL_SET_NOT_UTF8}, {"r", SHCL_SET_NOT_UTF8}, {"r", SHCL_SET_NOT_UTF8}, {"a.b", SHCL_SET_NOT_UTF8},
			{"port", SHCL_SET_MULTIPLE}, {"a\xff" ".b", SHCL_SET_BAD_PATH}, {"a\xff" ".b", SHCL_SET_BAD_PATH},
			// A name or selector that is not UTF-8, from
			// setters_refuse_text_that_is_not_utf8.
			{"\"a\xff" "b\"", SHCL_SET_BAD_PATH}, {"\"a\xff" "b\".x", SHCL_SET_BAD_PATH}, {"srv(a\xff" "b).x", SHCL_SET_BAD_PATH},
			{"srv(\"a\xff" "b\").x", SHCL_SET_BAD_PATH}, {"\"a\xff" "b\"", SHCL_SET_BAD_PATH},
		};
		for (size_t i = 0; i < sizeof sc / sizeof sc[0]; i++) {
			const char *p = sc[i].path ? sc[i].path : deep; size_t pn = strlen(p);
			shcl_doc *sd = shcl_parse(st, strlen(st));
			shcl_str bt = shcl_to_canonical(sd);
			char *before = malloc(bt.n + 1);
			if (!before) { fprintf(stderr, "out of memory\n"); exit(1); }
			memcpy(before, bt.p, bt.n);
			size_t beforen = bt.n;
			shcl_set_status got = SHCL_SET_OK;
			switch (i) {
			case 0: got = shcl_set_int(sd, p, pn, 2); break;
			case 1: got = shcl_set_float(sd, p, pn, 2.5); break;
			case 2: got = shcl_set_int_default(sd, p, pn, 9); break;
			case 3: got = shcl_set_int(sd, p, pn, 1); break;
			case 4: got = shcl_set_string(sd, p, pn, "v", 1); break;
			case 5: case 6: case 7: case 8: got = shcl_set_int(sd, p, pn, 1); break;
			case 9: got = shcl_set_int(sd, p, pn, 9); break;
			case 10: case 11: got = shcl_set_int(sd, p, pn, 1); break;
			case 12: got = shcl_set_comment(sd, p, pn, "c", 1); break;
			case 13: got = shcl_set_int_default(sd, p, pn, 1); break;
			case 14: got = shcl_set_int_array(sd, p, pn, two, 2); break;
			case 15: got = shcl_set_string_array(sd, p, pn, sv, svl, 1); break;
			case 16: got = shcl_set_literal(sd, p, pn, "[1, 2]", 6); break;
			case 17: got = shcl_set_float(sd, p, pn, NAN); break;
			case 18: got = shcl_set_float_array(sd, p, pn, inf_pair, 2); break;
			case 19: got = shcl_set_float_default(sd, p, pn, NAN); break;
			case 20: got = shcl_set_datetime(sd, p, pn, &month13); break;
			case 21: got = shcl_set_raw(sd, p, pn, "body", 4, "sh # x", 6); break;
			case 22: got = shcl_set_raw(sd, p, pn, "body", 4, "sh\nx", 4); break;
			case 23: got = shcl_set_raw_default(sd, p, pn, "body", 4, "sh # x", 6); break;
			case 24: got = shcl_set_raw(sd, p, pn, "a\r\nb", 4, "", 0); break;
			case 25: got = shcl_set_comment(sd, p, pn, "a\nb", 3); break;
			case 26: got = shcl_set_literal(sd, p, pn, "a, b", 4); break;
			case 27: got = shcl_set_literal(sd, p, pn, "\"abc", 4); break;
			case 28: got = shcl_set_literal(sd, p, pn, "a\nb", 3); break;
			case 29: got = shcl_set_literal_default(sd, p, pn, "a, b", 4); break;
			case 30: got = shcl_set_float(sd, p, pn, NAN); break;
			case 31: got = shcl_set_literal(sd, p, pn, "a, b", 4); break;
			case 32: got = shcl_set_comment(sd, p, pn, "a\nb", 3); break;
			case 33: got = shcl_set_raw(sd, p, pn, "x", 1, "#", 1); break;
			case 34: got = shcl_set_int_array(sd, p, pn, one, 1); break;
			case 35: got = shcl_set_float_default(sd, p, pn, NAN); break;
			case 36: got = shcl_set_string(sd, p, pn, bad, sizeof bad - 1); break;
			case 37: got = shcl_set_string_array(sd, p, pn, sbad, sbadl, 2); break;
			case 38: got = shcl_set_literal(sd, p, pn, bad, sizeof bad - 1); break;
			case 39: got = shcl_set_literal(sd, p, pn, "a\xff, b", 5); break;
			case 40: got = shcl_set_comment(sd, p, pn, bad, sizeof bad - 1); break;
			case 41: got = shcl_set_comment(sd, p, pn, "a\xff\nb", 4); break;
			case 42: got = shcl_set_raw(sd, p, pn, bad, sizeof bad - 1, "", 0); break;
			case 43: got = shcl_set_raw(sd, p, pn, "body", 4, "sh\xff", 3); break;
			case 44: got = shcl_set_raw(sd, p, pn, "a\xff\r\nb", 5, "#", 1); break;
			case 45: got = shcl_set_string_default(sd, p, pn, bad, sizeof bad - 1); break;
			case 46: got = shcl_set_string(sd, p, pn, bad, sizeof bad - 1); break;
			case 47: got = shcl_set_int(sd, p, pn, 1); break;
			case 48: got = shcl_set_string(sd, p, pn, bad, sizeof bad - 1); break;
			case 53: got = shcl_set_comment(sd, p, pn, "c", 1); break;
			default: got = shcl_set_int(sd, p, pn, 1); break;
			}
			char what[96];
			snprintf(what, sizeof what, "case %zu: got %s, want %s", i, shcl_set_status_name(got), shcl_set_status_name(sc[i].want));
			if (got != sc[i].want) fail("setter_status", what);
			shcl_doc *cd = shcl_parse(st, strlen(st));
			shcl_set_status checked = shcl_check_set_path(cd, p, pn);
			shcl_free(cd);
			int path_reason = sc[i].want != SHCL_SET_OK && sc[i].want <= SHCL_SET_UNDER_ARRAY;
			if (path_reason ? checked != sc[i].want : checked != SHCL_SET_OK) fail("setter_status", what);
			shcl_str after = shcl_to_canonical(sd);
			if (got != SHCL_SET_OK && (after.n != beforen || memcmp(after.p, before, beforen) != 0)) fail("setter_status", what);
			free(before);
			shcl_free(sd);
		}
	}
	test_id("ddq8d", "setter_status_agrees_with_the_path_check");
	setter_status_agrees_with_the_path_check();
	// Both halves of a path can contain a line break and write it \n: a name
	// through the name escaper, a selector value through the value emitter. The
	// selector was refused while elements were stored in their source spelling
	// and the emitter had nothing to escape with. Same fixture in every runner.
	test_id("dcb7z", "a_line_break_in_a_path_writes_and_reads_back");
	{
		shcl_doc *nd = shcl_parse("z: 0\n", 5);
		if (shcl_set_int(nd, "x(\"p\nq\").c", sizeof "x(\"p\nq\").c" - 1, 1) != SHCL_SET_OK
			|| shcl_set_int(nd, "\"a\nb\".c", sizeof "\"a\nb\".c" - 1, 1) != SHCL_SET_OK)
			fail("path_newline", "a line break in a path was refused");
		shcl_str nt = shcl_to_canonical(nd);
		char ntext[256];
		if (nt.n >= sizeof ntext) {
			fail("path_newline", "the canonical text outgrew the fixture buffer");
		} else {
			memcpy(ntext, nt.p, nt.n); ntext[nt.n] = 0;
			shcl_doc *nb = shcl_parse(ntext, nt.n);
			if (shcl_error_count(nb) != 0) fail("path_newline", "the reload has errors");
			shcl_str n2 = shcl_to_canonical(nb);
			if (n2.n != nt.n || memcmp(n2.p, ntext, nt.n) != 0) fail("path_newline", "not a fixpoint");
			if (shcl_read_int(nb, "x(\"p◉NEWLINE◉q\").c", sizeof "x(\"p◉NEWLINE◉q\").c" - 1).value != 1
				|| shcl_read_int(nb, "\"a◉NEWLINE◉b\".c", sizeof "\"a◉NEWLINE◉b\".c" - 1).value != 1
				|| shcl_read_int(nb, "\"a\nb\".c", sizeof "\"a\nb\".c" - 1).value != 1)
				fail("path_newline", "a line break in a path did not read back");
			shcl_free(nb);
		}
		shcl_free(nd);
	}
	// Each setter is the inverse of its read, so a value with no spelling the
	// reader accepts fails the write and leaves the document alone. Same
	// fixture in every runner.
	test_id("dc25w", "setters_refuse_a_value_the_reader_refuses");
	{
		shcl_doc *sd = shcl_parse("z: 0\n", 5);
		double nonfinite[3]; nonfinite[0] = INFINITY; nonfinite[1] = -INFINITY; nonfinite[2] = NAN;
		for (int i = 0; i < 3; i++) {
			double pair[2]; pair[0] = 1; pair[1] = nonfinite[i];
			if (shcl_set_float(sd, "f", 1, nonfinite[i]) != SHCL_SET_NOT_FINITE || shcl_set_float_default(sd, "f", 1, nonfinite[i]) != SHCL_SET_NOT_FINITE || shcl_set_float_array(sd, "f", 1, pair, 2) != SHCL_SET_NOT_FINITE)
				fail("setters_refuse", "a non-finite float was written, or not as NOT_FINITE");
			// A default form on a path that is already there writes nothing, and
			// still refuses what the plain setter would.
			if (shcl_set_float_default(sd, "z", 1, nonfinite[i]) != SHCL_SET_NOT_FINITE || shcl_set_float_array_default(sd, "z", 1, pair, 2) != SHCL_SET_NOT_FINITE)
				fail("setters_refuse", "a non-finite float passed a default form on a present path");
		}
		if (shcl_set_float(sd, "f", 1, 2.5) != SHCL_SET_OK || shcl_get_float_or(sd, "f", 1, 0) != 2.5) fail("setters_refuse", "a finite float was refused");
		if (shcl_set_float_default(sd, "z", 1, 2.5) != SHCL_SET_OK || shcl_get_float_or(sd, "z", 1, 1) != 0) fail("setters_refuse", "a finite float default on a present path was refused or written");
		shcl_datetime bad[10]; memset(bad, 0, sizeof bad);
		// [0] nothing written
		bad[1].has_date = 1; bad[1].year = 2026; bad[1].month = 13; bad[1].day = 1;
		bad[2].has_date = 1; bad[2].year = 2026; bad[2].month = 2; bad[2].day = 30;
		bad[3].has_date = 1; bad[3].year = -1; bad[3].month = 1; bad[3].day = 1;
		bad[4].has_time = 1; bad[4].hour = 24;
		bad[5].has_time = 1; bad[5].hour = 1; bad[5].minute = 2; bad[5].has_frac = 1; bad[5].frac = s_lit("5"); // fraction with no seconds
		bad[6].has_time = 1; bad[6].hour = 1; bad[6].minute = 2; bad[6].has_second = 1; bad[6].second = 3; bad[6].has_frac = 1; bad[6].frac = s_lit(""); // empty fraction
		bad[7] = bad[6]; bad[7].frac = s_lit("12345678901"); // 11 digits
		bad[8].has_time = 1; bad[8].hour = 1; bad[8].minute = 2; bad[8].zone = SHCL_ZONE_OFFSET; bad[8].off_min = 9999; // +166:39
		bad[9].has_date = 1; bad[9].year = 2026; bad[9].month = 1; bad[9].day = 1; bad[9].zone = SHCL_ZONE_UTC; // zone on a date alone
		shcl_datetime good; memset(&good, 0, sizeof good); good.has_date = 1; good.year = 2026; good.month = 1; good.day = 1;
		for (int i = 0; i < 10; i++) {
			shcl_datetime pair[2]; pair[0] = good; pair[1] = bad[i];
			if (shcl_set_datetime(sd, "d", 1, &bad[i]) != SHCL_SET_BAD_DATETIME || shcl_set_datetime_default(sd, "d", 1, &bad[i]) != SHCL_SET_BAD_DATETIME || shcl_set_datetime_array(sd, "d", 1, pair, 2) != SHCL_SET_BAD_DATETIME)
				fail("setters_refuse", "a datetime the reader refuses was written, or not as BAD_DATETIME");
			if (shcl_set_datetime_default(sd, "z", 1, &bad[i]) != SHCL_SET_BAD_DATETIME || shcl_set_datetime_array_default(sd, "z", 1, pair, 2) != SHCL_SET_BAD_DATETIME)
				fail("setters_refuse", "a datetime the reader refuses passed a default form on a present path");
		}
		shcl_datetime ok = good; ok.day = 2; ok.has_time = 1; ok.hour = 3; ok.minute = 4; ok.has_second = 1; ok.second = 5; ok.has_frac = 1; ok.frac = s_lit("60"); ok.zone = SHCL_ZONE_OFFSET; ok.off_min = -90;
		if (shcl_set_datetime(sd, "d", 1, &ok) != SHCL_SET_OK) fail("setters_refuse", "a valid datetime was refused");
		shcl_read_dt rd = shcl_read_datetime(sd, "d", 1);
		char okb[SHCL_DT_BUF], rdb[SHCL_DT_BUF]; size_t okn = shcl_datetime_str(&ok, okb), rdn = shcl_datetime_str(&rd.value, rdb);
		if (rd.status != SHCL_GOOD || okn != rdn || memcmp(okb, rdb, okn) != 0) fail("setters_refuse", "the datetime read back differently");
		shcl_str canon = shcl_to_canonical(sd);
		const char *want = "z: 0\n\nf: 2.5\n\nd: \"2026-01-02T03:04:05.60-01:30\"\n";
		if (!stamped_is(canon, want)) fail("setters_refuse", "document after the refusals differs");
		shcl_free(sd);
	}
	test_id("ddkpb", "a_backtick_value_reads_raw_with_its_flag");
	{
		// A backtick value is raw text the program decodes itself: read as
		// written, with its own flag beside shcl_quoted. A setter keeps the
		// backticks when the new text fits in them, and the writer picks quotes
		// when it does not. Same fixture in every runner.
		const char *bt = "c: `#FF8800`\nq: \"x\"\nb: x\na: [`1`, b]\nn: `7`\n";
		shcl_doc *bd = shcl_parse(bt, strlen(bt));
		shcl_read_str br = shcl_read_string(bd, "c", 1);
		if (br.status != SHCL_GOOD || br.value.n != 7 || memcmp(br.value.p, "#FF8800", 7) != 0 || !shcl_quoted(bd, "c", 1) || !shcl_backtick(bd, "c", 1)) fail("backtick", "c");
		if (!shcl_quoted(bd, "q", 1) || shcl_backtick(bd, "q", 1)) fail("backtick", "q");
		if (shcl_quoted(bd, "b", 1) || shcl_backtick(bd, "b", 1)) fail("backtick", "b");
		shcl_read_str_arr ba = shcl_read_string_array(bd, "a", 1);
		if (ba.n != 2 || shcl_quoted(bd, "a", 1) || shcl_backtick(bd, "a", 1)) fail("backtick", "a");
		shcl_read_i64 bi = shcl_read_int(bd, "n", 1);
		if (bi.status != SHCL_GOOD || bi.value != 7 || !shcl_backtick(bd, "n", 1)) fail("backtick", "n");
		if (shcl_set_string(bd, "c", 1, "#00FF00", 7) != SHCL_SET_OK || !shcl_backtick(bd, "c", 1)) fail("backtick", "an overwrite lost the backticks");
		if (shcl_set_string(bd, "c", 1, "a`b", 3) != SHCL_SET_OK || shcl_backtick(bd, "c", 1)) fail("backtick", "a backtick value holding a backtick");
		shcl_str bc = shcl_to_canonical(bd);
		if (bc.n < 9 || memcmp(bc.p, "c: \"a`b\"\n", 9) != 0) fail("backtick", "the fixture wrote other text");
		shcl_free(bd);
	}
	// One combined diagnostics list (parse first, then validation) and an
	// error predicate, so recover-and-continue can't read as success by
	// accident. Same fixture in every runner.
	test_id("daqvk", "one_shot_load_and_validate");
	{
		const char *ot = ": nope\nport: x\n";
		const char *os = "field: port\n\ttype: int\n";
		shcl_doc *od = shcl_load_and_validate(ot, strlen(ot), os, strlen(os), SHCL_STANDARD);
		if (shcl_diag_count(od) != 2) fail("oneshot", "diag count not 2");
		else if (strcmp(shcl_diag_code(od, 0), "E014") || strcmp(shcl_diag_code(od, 1), "V003")) fail("oneshot", "codes not E014,V003");
		if (shcl_error_count(od) != 2) fail("oneshot", "error_count not 2");
		shcl_read_str pr = shcl_read_string(od, "port", 4); // doc still usable
		if (pr.status != SHCL_GOOD || pr.value.n != 1 || pr.value.p[0] != 'x') fail("oneshot", "port not readable");
		shcl_free(od);
		// Strict fails here as after shcl_parse_with (2026100717500012).
		shcl_doc *sd = shcl_load_and_validate(ot, strlen(ot), os, strlen(os), SHCL_STRICT);
		if (shcl_error_count(sd) < 2) fail("oneshot", "strict error_count < 2");
		if (!shcl_strict_failed(sd)) fail("oneshot", "strict load did not fail");
		shcl_free(sd);
		// An empty schema declares nothing and validates nothing.
		shcl_doc *pd = shcl_load_and_validate("a: 1\n", 5, "", 0, SHCL_STANDARD);
		if (shcl_error_count(pd) != 0 || shcl_diag_count(pd) != 0) fail("oneshot", "plain doc not clean");
		shcl_free(pd);
	}
	// Strict fails the load on any error diagnostic, from every entry point.
	// In C that is shcl_strict_failed on the document each one hands back;
	// the file status stays HadErrors. Same fixture in every runner.
	test_id("ddp9z", "strict_fails_the_same_from_every_entry_point");
	{
		char sdir[256], sfile[288], snone[288];
		snprintf(sdir, sizeof sdir, "%s/shcl-strictsame-%ld", tmp_root(), (long)getpid());
#ifdef _WIN32
		if (_mkdir(sdir) != 0) fail("strict_same", "mkdir failed");
#else
		if (mkdir(sdir, 0700) != 0) fail("strict_same", "mkdir failed");
#endif
		snprintf(sfile, sizeof sfile, "%s/t.shcl", sdir);
		snprintf(snone, sizeof snone, "%s/none.shcl", sdir);
		const char *st = ": nope\nport: 1\n";
		const char *ss = "field: port\n\ttype: int\n";
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		FILE *sf = fopen(sfile, "wb");
		if (!sf || fputs(st, sf) == EOF || fclose(sf) != 0) fail("strict_same", "seed write failed");
		const char *entries[] = {"parse_with", "parse_limited", "parse_keep_lines", "load_and_validate", "load_file_with", "load_file_keep_lines", "load_and_validate_with"};
		shcl_doc *ssd = shcl_parse(ss, strlen(ss));
		for (int lv = 0; lv < 2; lv++) {
			shcl_strictness level = lv ? SHCL_STRICT : SHCL_STANDARD;
			shcl_file_status fs1 = SHCL_FILE_CLEAN, fs2 = SHCL_FILE_CLEAN;
			shcl_doc *docs[7] = {
				shcl_parse_with(st, strlen(st), level),
				shcl_parse_limited(st, strlen(st), level, 0, 0, 0),
				shcl_parse_keep_lines(st, strlen(st), level),
				shcl_load_and_validate(st, strlen(st), ss, strlen(ss), level),
				shcl_load_file_with(sfile, level, &fs1),
				shcl_load_file_keep_lines(sfile, level, &fs2),
				shcl_load_and_validate_with(st, strlen(st), ssd, level),
			};
			for (int k = 0; k < 7; k++) {
				if (!docs[k]) { fail("strict_same", entries[k]); continue; }
				if (shcl_strict_failed(docs[k]) != lv) fail("strict_same", entries[k]);
				if (shcl_diag_count(docs[k]) != 1 || strcmp(shcl_diag_code(docs[k], 0), "E014")) fail("strict_same", entries[k]);
				if (shcl_get_int_or(docs[k], "port", 4, 0) != 1) fail("strict_same", entries[k]);
				shcl_free(docs[k]);
			}
			if (fs1 != SHCL_FILE_HAD_ERRORS || fs2 != SHCL_FILE_HAD_ERRORS) fail("strict_same", "file status");
			// A file that could not be read has no diagnostics, so Strict
			// gives its status like any other level.
			shcl_doc *nd = shcl_load_file_with(snone, level, &fs1);
			if (fs1 != SHCL_FILE_NOT_FOUND || !nd || shcl_strict_failed(nd)) fail("strict_same", "missing file");
			shcl_free(nd);
			nd = shcl_load_file_keep_lines(snone, level, &fs2);
			if (fs2 != SHCL_FILE_NOT_FOUND || !nd || shcl_strict_failed(nd)) fail("strict_same", "missing file, keep lines");
			shcl_free(nd);
		}
		// A schema finding is an error in the same list, so it fails the
		// one-shot at Strict too.
		shcl_doc *vd = shcl_load_and_validate("port: x\n", 8, ss, strlen(ss), SHCL_STRICT);
		if (!vd || !shcl_strict_failed(vd) || shcl_diag_count(vd) != 1 || strcmp(shcl_diag_code(vd, 0), "V003")) fail("strict_same", "schema finding");
		shcl_free(vd);
		shcl_free(ssd);
		dir_clear(sdir);
	}
	// A schema that does not load would otherwise drop the constraints on its
	// broken lines, or report every field as unknown - blaming the document.
	// Same fixture in every runner.
	test_id("dd524", "one_shot_load_reports_a_broken_schema");
	{
		const char *bt = "host: example\n";
		const char *bs = "field: apikey\n\ttype: string\n  required: true\n";
		shcl_doc *bd = shcl_load_and_validate(bt, strlen(bt), bs, strlen(bs), SHCL_STANDARD);
		if (shcl_diag_count(bd) != 1) fail("oneshot_broken", "expected only the schema fault");
		else if (strcmp(shcl_diag_code(bd, 0), "V099")) fail("oneshot_broken", "code not V099");
		if (shcl_error_count(bd) != 1) fail("oneshot_broken", "error_count not 1");
		shcl_free(bd);
		// A schema that loads still validates normally.
		shcl_doc *ld = shcl_load_and_validate(bt, strlen(bt), "field: host\n", 12, SHCL_STANDARD);
		if (shcl_error_count(ld) != 0) fail("oneshot_broken", "loading schema not clean");
		shcl_free(ld);
		// An empty schema still means "skip validation", not "everything unknown".
		shcl_doc *ed = shcl_load_and_validate(bt, strlen(bt), "", 0, SHCL_STANDARD);
		if (shcl_error_count(ed) != 0) fail("oneshot_broken", "empty schema not clean");
		shcl_free(ed);
	}
	// The quote never closes, so the max line is lost and a parse then
	// validate passed 99999 with no word. Same fixture in every runner.
	test_id("ddnzb", "validate_and_generate_report_a_broken_schema");
	{
		const char *qs = "field: port\n\ttype: int\n\tmax: \"65535\n";
		shcl_doc *qschema = shcl_parse(qs, strlen(qs));
		shcl_doc *qdoc = shcl_parse("port: 99999\n", 12);
		shcl_validation *qv = shcl_validate(qdoc, qschema);
		if (!qv || shcl_validation_count(qv) != 1) fail("validate_broken", "want a lone V099");
		else if (strcmp(shcl_validation_code(qv, 0), "V099") || shcl_validation_line(qv, 0) != 0 || shcl_validation_severity(qv, 0) != SHCL_SEV_ERROR) fail("validate_broken", "code not V099 at line 0");
		shcl_validation_free(qv);
		size_t before = shcl_diag_count(qschema);
		int ok = 1;
		shcl_str qt = shcl_generate(qschema, 1, &ok);
		if (ok || qt.n != 0) fail("validate_broken", "generate wrote a starter");
		if (shcl_diag_count(qschema) != before + 1 || strcmp(shcl_diag_code(qschema, before), "V099")) fail("validate_broken", "generate fault not a lone V099");
		shcl_free(qdoc); shcl_free(qschema);
		// A document that came through shcl_load_and_validate holds V codes of
		// its own, and they are not load errors when it is used as a schema.
		shcl_doc *checked = shcl_load_and_validate("field: port\n", 12, "field: other\n", 13, SHCL_STANDARD);
		if (shcl_diag_count(checked) == 0 || strcmp(shcl_diag_code(checked, 0), "V001")) fail("validate_broken", "checked schema: want V001 first");
		shcl_doc *pd = shcl_parse("port: 1\n", 8);
		shcl_validation *pv = shcl_validate(pd, checked);
		if (!pv || shcl_validation_count(pv) != 0) fail("validate_broken", "checked schema as a schema not clean");
		shcl_validation_free(pv); shcl_free(pd); shcl_free(checked);
		// So are the faults a failed shcl_generate records on its schema: the
		// same handle still validates with its V090 and surviving constraints.
		const char *fs = "field: port\n\ttype: int\n\tfrobnicate: 1\n";
		shcl_doc *fschema = shcl_parse(fs, strlen(fs));
		shcl_generate(fschema, 1, &ok);
		if (ok) fail("validate_broken", "generate passed a V090 schema");
		shcl_doc *fd = shcl_parse("port: x\n", 8);
		shcl_validation *fv = shcl_validate(fd, fschema);
		if (!fv || shcl_validation_count(fv) != 2 || strcmp(shcl_validation_code(fv, 0), "V090") || strcmp(shcl_validation_code(fv, 1), "V003")) fail("validate_broken", "validate after a failed generate not V090, V003");
		shcl_validation_free(fv); shcl_free(fd); shcl_free(fschema);
	}
	// The unknown-field chain key is length-prefixed, not NUL-joined: a single
	// field whose name literally contains a NUL must not impersonate the
	// two-segment path x.y. Same fixture in every runner.
	test_id("dd525", "nul_name_does_not_satisfy_a_dotted_schema_path");
	{
		static const char nt[] = "\"x\0y\": 1\n";
		shcl_doc *ns = shcl_parse("field: x.y\n", 11);
		shcl_doc *nd = shcl_parse(nt, sizeof nt - 1);
		shcl_validation *nv = shcl_validate(nd, ns);
		if (!nv) fail("nul_name", "validate returned NULL");
		else {
			if (shcl_validation_count(nv) != 1) fail("nul_name", "NUL-bearing name slipped past the sweep");
			else {
				shcl_str m = shcl_validation_message(nv, 0);
				if (strcmp(shcl_validation_code(nv, 0), "V001")) fail("nul_name", "code not V001");
				if (m.n < 14 || memcmp(m.p, "unknown field ", 14) != 0) fail("nul_name", "message not 'unknown field ...'");
			}
			shcl_validation_free(nv);
		}
		// The genuinely two-segment spelling still validates clean.
		shcl_doc *od = shcl_parse("x:\n\ty: 1\n", 9);
		shcl_validation *ov = shcl_validate(od, ns);
		if (!ov || shcl_validation_count(ov) != 0) fail("nul_name", "x.y did not validate clean");
		if (ov) shcl_validation_free(ov);
		shcl_free(od); shcl_free(nd); shcl_free(ns);
	}
	// (NULL, 0) is the usual C spelling of "no text", and a fast path that
	// hands it to memchr breaks glibc's nonnull contract. Only the sanitized
	// build of this runner can see that.
	test_id("dcbbm", "a_null_span_is_no_text");
	{
		shcl_doc *zd = shcl_parse("", 0);
		if (shcl_set_literal(zd, "l", 1, NULL, 0) != SHCL_SET_OK) fail("null_span", "set_literal refused (NULL, 0)");
		if (shcl_set_raw(zd, "r", 1, NULL, 0, NULL, 0) != SHCL_SET_OK) fail("null_span", "set_raw refused (NULL, 0)");
		if (shcl_set_literal_default(zd, "l2", 2, NULL, 0) != SHCL_SET_OK) fail("null_span", "set_literal_default refused (NULL, 0)");
		if (shcl_set_raw_default(zd, "r2", 2, NULL, 0, NULL, 0) != SHCL_SET_OK) fail("null_span", "set_raw_default refused (NULL, 0)");
		shcl_str zc = shcl_to_canonical(zd);
		const char *zwant = "l:\n\nr:\n\t```\n\t```\n\nl2:\n\nr2:\n\t```\n\t```\n";
		if (!stamped_is(zc, zwant)) fail("null_span", "document differs from empty literal and raw values");
		shcl_free(zd);
	}
	// Every arena a validate arms has to be disarmed before the call returns,
	// or the guard still names a frame that has gone. The suggestion scratch is
	// armed down inside the unknown-field sweep, so the sweep has to run: the
	// document has a field the schema does not declare.
	test_id("dc0b3", "validate_disarms_every_guard");
	{
		const char *vt = "port: 1\nprot: 2\n";
		const char *vs = "field: port\n\ttype: int\n";
		shcl_doc *vd = shcl_parse(vt, strlen(vt));
		shcl_doc *vsd = shcl_parse(vs, strlen(vs));
		shcl_validation *vv = shcl_validate(vd, vsd);
		if (!vv) fail("guards", "validate returned NULL");
		else {
			if (shcl_validation_count(vv) == 0) fail("guards", "the sweep reported nothing, so it did not run");
			if (vv->arena.panic || vv->scratch.panic) fail("guards", "validation arena still armed after the call");
			if (vd->index_arena.panic || vd->scratch.panic || vd->reads.panic) fail("guards", "document arena still armed after a validate");
			shcl_validation_free(vv);
		}
		shcl_free(vd); shcl_free(vsd);
	}
#ifndef _WIN32
	// Validation used to put one scratch arena per level of the depth cap on the
	// stack - 16 KB, which is nothing on a main thread and past the whole stack
	// of a small worker. The platform's smallest allowed thread stack is the
	// assertion: it is under the array the old code wanted on it.
	test_id("dc0b4", "validate_fits_a_small_stack");
	{
		pthread_attr_t at;
		pthread_t th;
		long floorBytes = sysconf(_SC_THREAD_STACK_MIN);
		size_t small = floorBytes > 0 ? (size_t)floorBytes : (size_t)16384;
		// FreeBSD allows 2 KB, too small for the loader's own lazy binding.
		// The old array was 16 KB, so that size still catches it.
		if (small < 16384) small = 16384;
		if (pthread_attr_init(&at) != 0 || pthread_attr_setstacksize(&at, small) != 0) {
			fail("small-stack", "cannot make a 32 KB thread attribute");
		} else if (pthread_create(&th, &at, validate_on_small_stack, NULL) != 0) {
			fail("small-stack", "cannot start a 32 KB thread");
		} else {
			void *res = NULL;
			pthread_join(th, &res);
			if (res == NULL) fail("small-stack", "validate did not finish on a 32 KB stack");
		}
		pthread_attr_destroy(&at);
	}
#endif
	// Formatting at the depth cap used to recurse once per level, about 190 KB
	// at -O2, which overflowed a 64 KB thread. musl gives a thread 128 KB, and
	// an embedded stack is smaller still.
	test_id("df0c9", "canonical_at_the_depth_cap_fits_a_64_kb_stack");
	if (!deep_on_64_kb(DEEP_FMT, "deep-stack")) fail("deep-stack", "parse and format at the depth cap were not clean on a 64 KB stack");
	// The merge and the clone it makes of unmatched blocks recursed the same
	// way, about 560 KB at the cap.
	test_id("df0d5", "merge_at_the_depth_cap_fits_a_64_kb_stack");
	if (!deep_on_64_kb(DEEP_MERGE, "deep-merge")) fail("deep-merge", "a merge at the depth cap was not clean on a 64 KB stack");
	// Resolving a wildcard per level, validating against a fragment that
	// mounts itself, and generating from a chain of mounts each recursed once
	// per level. Each took more than 64 KB at the cap, and generating more
	// than 256 KB.
	test_id("df32k", "wildcards_at_the_depth_cap_fit_a_64_kb_stack");
	if (!deep_on_64_kb(DEEP_WILDCARD, "deep-wildcard")) fail("deep-wildcard", "a wildcard read and validate at the depth cap were not clean on a 64 KB stack");
	test_id("df32m", "validate_through_mounts_at_the_depth_cap_fits_a_64_kb_stack");
	if (!deep_on_64_kb(DEEP_MOUNTS, "deep-mounts")) fail("deep-mounts", "validating through mounts at the depth cap was not clean on a 64 KB stack");
	test_id("df32n", "generate_through_mounts_at_the_depth_cap_fits_a_64_kb_stack");
	if (!deep_on_64_kb(DEEP_GENERATE, "deep-generate")) fail("deep-generate", "generating through a chain of mounts at the depth cap was not clean on a 64 KB stack");
	/* A path that names a directory - it ends in a separator, or its last
	   component is `.` or `..` - is not a document. A path cleanup drops the
	   trailing separator first, so a save through `f/.` used to rewrite `f` in
	   some bindings. Same fixture in every runner. */
	test_id("dc42n", "save_refuses_a_directory_shaped_path");
	{
		char ddir[256], dfile[320], dpath[336];
		snprintf(ddir, sizeof ddir, "%s/shcl-dirpath-%ld", tmp_root(), (long)getpid());
		snprintf(dfile, sizeof dfile, "%s/f.shcl", ddir);
#ifdef _WIN32
		if (_mkdir(ddir) != 0) fail("dirpath", "mkdir failed");
#else
		if (mkdir(ddir, 0700) != 0) fail("dirpath", "mkdir failed");
#endif
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		FILE *df = fopen(dfile, "wb");
		if (!df || fputs("a: 1\n", df) == EOF || fclose(df) != 0) fail("dirpath", "seed write failed");
		shcl_doc *dd = shcl_load_file(dfile, NULL);
		(void)shcl_set_int(dd, "a", 1, 2);
		/* Is a directory, before the changed and create checks, which read
		   such a path as a change or as a file there (2026110613470308). */
		static const char *sfx[] = { "/", "/.", "/.." };
		shcl_save_options dcreate = {0};
		dcreate.create = 1;
		for (size_t si = 0; si < sizeof sfx / sizeof sfx[0]; si++) {
			snprintf(dpath, sizeof dpath, "%s%s", dfile, sfx[si]);
			shcl_write_status dwhy = SHCL_WRITE_OK;
			if (shcl_save_file(dd, dpath, &dwhy) != SHCL_SAVE_FAILED || dwhy != SHCL_WRITE_IS_DIRECTORY) fail("dirpath", "a directory-shaped path was not a directory");
			dwhy = SHCL_WRITE_OK;
			if (shcl_save_file_with(dd, dpath, dcreate, NULL, &dwhy) != SHCL_SAVE_FAILED || dwhy != SHCL_WRITE_IS_DIRECTORY) fail("dirpath", "a create through a directory-shaped path was not a directory");
		}
		/* A folder at the path, made after the load. */
		char gfile[336];
		snprintf(gfile, sizeof gfile, "%s/g.shcl", ddir);
		shcl_doc *gd = shcl_load_file(gfile, NULL);
#ifdef _WIN32
		if (_mkdir(gfile) != 0) fail("dirpath", "mkdir g failed");
#else
		if (mkdir(gfile, 0700) != 0) fail("dirpath", "mkdir g failed");
#endif
		shcl_write_status gwhy = SHCL_WRITE_OK;
		if (shcl_save_file(gd, gfile, &gwhy) != SHCL_SAVE_FAILED || gwhy != SHCL_WRITE_IS_DIRECTORY) fail("dirpath", "a save over a folder was not a directory");
		shcl_free(gd);
		rmdir(gfile);
		size_t dn; char *dt = read_file(dfile, &dn);
		if (!dt || dn != 5 || memcmp(dt, "a: 1\n", 5) != 0) fail("dirpath", "a refused save changed the file");
		free(dt);
		if (shcl_save_file(dd, dfile, NULL) != SHCL_SAVE_OK) fail("dirpath", "the plain path did not save");
		shcl_free(dd);
		remove(dfile); rmdir(ddir);
	}

	/* Every reason a write gives, in the order every binding numbers them,
	   and the names the other three print. Same fixture in every runner. */
	test_id("ddqg3", "write_status_values_in_order");
	{
		static const shcl_write_status all[] = {
			SHCL_WRITE_OK, SHCL_WRITE_NOT_FOUND, SHCL_WRITE_UNREADABLE, SHCL_WRITE_PERMISSION_DENIED,
			SHCL_WRITE_DISK_FULL, SHCL_WRITE_READ_ONLY, SHCL_WRITE_IS_DIRECTORY, SHCL_WRITE_NOT_REGULAR, SHCL_WRITE_OTHER,
		};
		static const char *const wnames[] = {
			"Ok", "NotFound", "Unreadable", "PermissionDenied", "DiskFull", "ReadOnly", "IsDirectory", "NotRegular", "Other",
		};
		if (sizeof all / sizeof all[0] != sizeof wnames / sizeof wnames[0]) fail("write_status_order", "a value and its name are not one to one");
		for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
			if ((size_t)all[i] != i) fail("write_status_order", wnames[i]);
			if (strcmp(shcl_write_status_name(all[i]), wnames[i]) != 0) fail("write_status_order", wnames[i]);
		}
	}
	/* A failed write says why as a value, beside errno: from
	   shcl_write_file_atomic, a save, shcl_write_backup and shcl_upgrade_file.
	   A full disk and a read-only filesystem can't be made here without root;
	   the table test below maps those. Same fixture in every runner. */
	test_id("ddqg4", "write_status_names_each_failure");
	{
		char wdir[256], wp[400], wmissing[400];
		snprintf(wdir, sizeof wdir, "%s/shcl-wrstat-%ld", tmp_root(), (long)getpid());
		snprintf(wmissing, sizeof wmissing, "%s/nope/t.shcl", wdir);
#ifdef _WIN32
		if (_mkdir(wdir) != 0) fail("write_status", "mkdir failed");
		snprintf(wp, sizeof wp, "%s/sub", wdir);
		if (_mkdir(wp) != 0) fail("write_status", "mkdir failed");
#else
		if (mkdir(wdir, 0700) != 0) fail("write_status", "mkdir failed");
		snprintf(wp, sizeof wp, "%s/sub", wdir);
		if (mkdir(wp, 0700) != 0) fail("write_status", "mkdir failed");
#endif
		shcl_write_status why = SHCL_WRITE_OTHER;
		snprintf(wp, sizeof wp, "%s/ok.shcl", wdir);
		if (!shcl_write_file_atomic(wp, "a: 1\n", 5, &why) || why != SHCL_WRITE_OK) fail("write_status", "a plain write");
		why = SHCL_WRITE_OK;
		if (shcl_write_file_atomic(wmissing, "a: 1\n", 5, &why) || why != SHCL_WRITE_NOT_FOUND || errno != ENOENT) fail("write_status", "into a missing folder");
		shcl_doc *wd = shcl_parse("a: 1\n", 5);
		why = SHCL_WRITE_OK;
		if (shcl_save_file(wd, wmissing, &why) != SHCL_SAVE_FAILED || why != SHCL_WRITE_NOT_FOUND) fail("write_status", "save into a missing folder");
		why = SHCL_WRITE_OK;
		if (shcl_save_file_lossy(wd, wmissing, &why) != SHCL_SAVE_FAILED || why != SHCL_WRITE_NOT_FOUND) fail("write_status", "lossy save into a missing folder");
		shcl_doc *wk = shcl_parse_keep_lines("a: 1\n", 5, SHCL_STANDARD);
		why = SHCL_WRITE_OK;
		if (shcl_save_file_keep_lines(wk, wmissing, NULL, &why) != SHCL_SAVE_FAILED || why != SHCL_WRITE_NOT_FOUND) fail("write_status", "kept save into a missing folder");
		shcl_free(wk);
		/* A refusal is no write failure. */
		shcl_doc *wl = shcl_parse("a:\n\t\tb: 1\n\tc: 2\n", 16);
		why = SHCL_WRITE_OTHER;
		if (shcl_save_file(wl, wmissing, &why) != SHCL_SAVE_REFUSED || why != SHCL_WRITE_OK) fail("write_status", "a refusal");
		shcl_free(wl);
		/* Part of the path is a file: the folder isn't there either. */
		snprintf(wp, sizeof wp, "%s/ok.shcl/t.shcl", wdir);
		why = SHCL_WRITE_OK;
		if (shcl_write_file_atomic(wp, "a: 1\n", 5, &why) || why != SHCL_WRITE_NOT_FOUND) fail("write_status", "under a file");
		snprintf(wp, sizeof wp, "%s/sub", wdir);
		why = SHCL_WRITE_OK;
		if (shcl_write_file_atomic(wp, "a: 1\n", 5, &why) || why != SHCL_WRITE_IS_DIRECTORY) fail("write_status", "over a directory");
		shcl_upgraded wup;
		why = SHCL_WRITE_OK;
		if (shcl_upgrade_file(wp, NULL, 1, &wup, NULL, &why) != SHCL_UPGRADE_IO || why != SHCL_WRITE_IS_DIRECTORY) fail("write_status", "upgrade of a directory");
		shcl_upgraded_free(&wup);
		snprintf(wp, sizeof wp, "%s/ok.shcl/", wdir);
		why = SHCL_WRITE_OK;
		if (shcl_write_file_atomic(wp, "a: 1\n", 5, &why) || why != SHCL_WRITE_IS_DIRECTORY) fail("write_status", "through a trailing separator");
		snprintf(wp, sizeof wp, "%s/bin.shcl", wdir);
		if (!shcl_write_file_atomic(wp, "a: \xff\n", 5, NULL)) fail("write_status", "seed write failed");
		why = SHCL_WRITE_OK;
		char *bmsg = NULL;
		if (shcl_upgrade_file(wp, NULL, 1, &wup, &bmsg, &why) != SHCL_UPGRADE_IO || why != SHCL_WRITE_UNREADABLE || !bmsg || !strstr(bmsg, "UTF-8")) fail("write_status", "upgrade of a file that is not UTF-8");
		free(bmsg);
		shcl_upgraded_free(&wup);
		remove(wp);
		snprintf(wp, sizeof wp, "%s/ok.shcl", wdir);
		remove(wp);
		snprintf(wp, sizeof wp, "%s/sub", wdir);
		rmdir(wp);
#ifndef _WIN32
		snprintf(wp, sizeof wp, "%s/p.shcl", wdir);
		if (mkfifo(wp, 0600) != 0) fail("write_status", "mkfifo failed");
		why = SHCL_WRITE_OK;
		if (shcl_write_file_atomic(wp, "a: 1\n", 5, &why) || why != SHCL_WRITE_NOT_REGULAR) fail("write_status", "over a FIFO");
		why = SHCL_WRITE_OK;
		if (shcl_upgrade_file(wp, NULL, 1, &wup, NULL, &why) != SHCL_UPGRADE_IO || why != SHCL_WRITE_NOT_REGULAR) fail("write_status", "upgrade of a FIFO");
		shcl_upgraded_free(&wup);
		remove(wp);
		/* root writes anyway, so the rows wait for a probe that is refused. */
		char shut[300], v2[340];
		snprintf(shut, sizeof shut, "%s/shut", wdir);
		snprintf(v2, sizeof v2, "%s/v2.shcl", shut);
		if (mkdir(shut, 0700) != 0) fail("write_status", "mkdir failed");
		if (!shcl_write_file_atomic(v2, "x: a,b\n", 7, NULL)) fail("write_status", "seed write failed");
		if (chmod(shut, 0500) != 0) fail("write_status", "chmod failed");
		snprintf(wp, sizeof wp, "%s/probe", shut);
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		FILE *probe = fopen(wp, "wb");
		if (probe) {
			fclose(probe);
			remove(wp);
		} else {
			snprintf(wp, sizeof wp, "%s/t.shcl", shut);
			why = SHCL_WRITE_OK;
			if (shcl_write_file_atomic(wp, "a: 1\n", 5, &why) || why != SHCL_WRITE_PERMISSION_DENIED) fail("write_status", "into a shut folder");
			why = SHCL_WRITE_OK;
			if (shcl_write_backup(v2, "x: a,b\n", 7, 2, NULL, NULL, &why) != SHCL_UPGRADE_IO || why != SHCL_WRITE_PERMISSION_DENIED) fail("write_status", "backup into a shut folder");
			why = SHCL_WRITE_OK;
			if (shcl_upgrade_file(v2, "2.0", 1, &wup, NULL, &why) != SHCL_UPGRADE_IO || why != SHCL_WRITE_PERMISSION_DENIED) fail("write_status", "upgrade in a shut folder");
			shcl_upgraded_free(&wup);
			/* A file it may not read says so, not that it isn't UTF-8
			   (2026101514324707). */
			char locked[300];
			snprintf(locked, sizeof locked, "%s/locked.shcl", wdir);
			if (!shcl_write_file_atomic(locked, "a: 1\nb 2\n", 9, NULL) || chmod(locked, 0) != 0) fail("write_status", "seed write failed");
			char *lmsg = NULL;
			why = SHCL_WRITE_OK;
			if (shcl_upgrade_file(locked, NULL, 1, &wup, &lmsg, &why) != SHCL_UPGRADE_IO || why != SHCL_WRITE_PERMISSION_DENIED || !lmsg || strstr(lmsg, "UTF-8"))
				fail("write_status", "upgrade of a file it may not read");
			free(lmsg);
			shcl_upgraded_free(&wup);
			remove(locked);
		}
		if (chmod(shut, 0700) != 0) fail("write_status", "chmod back failed");
		remove(v2);
		rmdir(shut);
#endif
		shcl_free(wd);
		rmdir(wdir);
	}
	/* The table from errno to a write's reason, and on windows from the
	   system's code through shcl_errno_from_win32. Most rows can't be made to
	   happen on a test box: a full disk, a read-only mount, a file held open. */
	test_id("ddqg5", "write_status_of_errno");
	{
		static const struct { int e; shcl_write_status want; } rows[] = {
			{ ENOENT, SHCL_WRITE_NOT_FOUND }, { ENOTDIR, SHCL_WRITE_NOT_FOUND },
			{ EACCES, SHCL_WRITE_PERMISSION_DENIED }, { EPERM, SHCL_WRITE_PERMISSION_DENIED },
			{ ENOSPC, SHCL_WRITE_DISK_FULL }, { EROFS, SHCL_WRITE_READ_ONLY }, { EISDIR, SHCL_WRITE_IS_DIRECTORY },
			{ EIO, SHCL_WRITE_OTHER }, { EEXIST, SHCL_WRITE_OTHER }, { EINVAL, SHCL_WRITE_OTHER },
#ifdef EDQUOT
			{ EDQUOT, SHCL_WRITE_DISK_FULL },
#endif
		};
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++)
			if (s_write_status_of(rows[i].e) != rows[i].want) fail("write_status_of", strerror(rows[i].e));
#ifdef _WIN32
		static const struct { DWORD code; shcl_write_status want; } wrows[] = {
			{ 2, SHCL_WRITE_NOT_FOUND }, { 3, SHCL_WRITE_NOT_FOUND }, { 15, SHCL_WRITE_NOT_FOUND }, { 53, SHCL_WRITE_NOT_FOUND },
			{ 67, SHCL_WRITE_NOT_FOUND }, { 267, SHCL_WRITE_NOT_FOUND },
			{ 5, SHCL_WRITE_PERMISSION_DENIED }, { 32, SHCL_WRITE_PERMISSION_DENIED }, { 33, SHCL_WRITE_PERMISSION_DENIED },
			{ 1224, SHCL_WRITE_PERMISSION_DENIED },
			{ 39, SHCL_WRITE_DISK_FULL }, { 112, SHCL_WRITE_DISK_FULL }, { 1295, SHCL_WRITE_DISK_FULL },
			{ 19, SHCL_WRITE_READ_ONLY }, { 1117, SHCL_WRITE_OTHER },
		};
		for (size_t i = 0; i < sizeof wrows / sizeof wrows[0]; i++)
			if (s_write_status_of(shcl_errno_from_win32(wrows[i].code)) != wrows[i].want) fail("write_status_of", "a windows code");
#endif
	}

	/* A written value with both quote kinds is stored the way its own
	   reload stores it, so shcl_instances and a read's raw text agree across a
	   save. The emitter escapes the double quotes; the writer used to keep them
	   bare. Same fixture in every runner. */
	test_id("dc41h", "written_spelling_matches_its_reload");
	{
		shcl_doc *wd = shcl_parse("x: 1\n", 5);
		if (shcl_set_string(wd, "k", 1, "q\"q'", 4) != SHCL_SET_OK) fail("written_spelling", "set_string refused");
		/* The canonical text lives in wd's read arena, so it is copied onto
		   the stack before wb is parsed from it - a fixture value is short. */
		shcl_str wc = shcl_to_canonical(wd);
		char wcopy[64];
		if (wc.n > sizeof wcopy) fail("written_spelling", "canonical text longer than the fixture buffer");
		memcpy(wcopy, wc.p, wc.n < sizeof wcopy ? wc.n : sizeof wcopy);
		shcl_doc *wb = shcl_parse(wcopy, wc.n < sizeof wcopy ? wc.n : sizeof wcopy);
		shcl_str *wi = NULL, *bi = NULL;
		size_t wn = shcl_instances(wd, "k", 1, &wi), bn = shcl_instances(wb, "k", 1, &bi);
		if (wn != 1 || bn != 1 || wi[0].n != bi[0].n || memcmp(wi[0].p, bi[0].p, wi[0].n) != 0)
			fail("written_spelling", "instances differ across a reload");
		shcl_read_str r = shcl_read_string(wd, "k", 1);
		if (r.status != SHCL_GOOD || r.value.n != 4 || memcmp(r.value.p, "q\"q'", 4) != 0)
			fail("written_spelling", "written value did not read back");
		shcl_free(wb); shcl_free(wd);
	}

	/* A setter writes only what reads back. Each one builds its text through
	   the emitter and hands it to the tokenizer before the document is
	   touched, so for every input either the call refuses and the document is
	   byte-identical, or the canonical text reloads to itself and the read
	   gives the value back. Twelve review items were one setter's own trim,
	   carriage-return or `#` rule disagreeing with the parser's. Every
	   accepted write also goes into one document that is saved and loaded back
	   at the end, since the file tier checks what an in-memory reload does
	   not: a setter once took bytes the save wrote and the next load refused.
	   Same fixture in every runner. */
	test_id("dcb80", "setters_write_only_what_reads_back");
	{
		shcl_doc *every = shcl_parse("", 0);
		size_t slot = 0;
		/* The alphabet: every character that means something to the
		   tokenizer, plus a blank the load trims and a no-break space it does
		   not. Every string of one and two characters over it, and the empty
		   string. */
		static const char *const soup[] = { "\"", "'", "\\", "#", ",", "[", "]", "\r", "\n", " ", "\t", "\xc2\xa0", "a" };
		const size_t nsoup = sizeof soup / sizeof soup[0];
		for (size_t ai = 0; ai <= nsoup; ai++) for (size_t bi = 0; bi < (ai == 0 ? 1u : nsoup + 1); bi++) {
			char in[8]; size_t inn = 0;
			if (ai) { size_t l = strlen(soup[ai - 1]); memcpy(in, soup[ai - 1], l); inn = l; }
			if (ai && bi) { size_t l = strlen(soup[bi - 1]); memcpy(in + inn, soup[bi - 1], l); inn += l; }
			for (int kind = 0; kind < 6; kind++) {
				shcl_doc *sd = shcl_parse("k: 1\n", 5);
				char before[SOUP_BUF]; size_t bn;
				soup_text(sd, before, &bn);
				int applied = soup_set(sd, kind, "k", 1, in, inn) == SHCL_SET_OK;
				if (applied) {
					char sp[24]; int spn = snprintf(sp, sizeof sp, "k%zu", ++slot);
					if (soup_set(every, kind, sp, (size_t)spn, in, inn) != SHCL_SET_OK) soup_fail("a slot refused what k took", kind, in, inn);
				}
				char text[SOUP_BUF]; size_t tn;
				soup_text(sd, text, &tn);
				if (!applied) {
					if (tn != bn || memcmp(text, before, tn) != 0) soup_fail("a refused write changed the document", kind, in, inn);
					shcl_free(sd);
					continue;
				}
				shcl_doc *back = shcl_parse(text, tn);
				char again[SOUP_BUF]; size_t an2;
				soup_text(back, again, &an2);
				if (an2 != tn || memcmp(again, text, tn) != 0) soup_fail("written text is not a fixpoint", kind, in, inn);
				shcl_str *wi = NULL, *bk = NULL;
				size_t wn = shcl_instances(sd, "k", 1, &wi), bn2 = shcl_instances(back, "k", 1, &bk);
				int same = wn == bn2;
				for (size_t i = 0; same && i < wn; i++) same = wi[i].n == bk[i].n && memcmp(wi[i].p, bk[i].p, wi[i].n) == 0;
				if (!same) soup_fail("the value read differs after a reload", kind, in, inn);
				if (kind == 0) {
					shcl_read_str r = shcl_read_string(back, "k", 1);
					if (r.status != SHCL_GOOD || r.value.n != inn || memcmp(r.value.p, in, inn) != 0) soup_fail("string did not read back", kind, in, inn);
				} else if (kind == 2) {
					/* A comment has no accessor of its own, so the oracle is
					   the text: whatever the load would keep of what was
					   handed in has to be in the document, not a shortened
					   form of it. */
					size_t kn = inn;
					while (kn && (in[kn - 1] == ' ' || in[kn - 1] == '\t' || in[kn - 1] == '\r')) kn--;
					char kept[sizeof in]; memcpy(kept, in, kn); kept[kn] = '\0';
					if (!contains(text, tn, kept)) soup_fail("the comment handed in is not in the document", kind, in, inn);
				} else if (kind == 3 || kind == 4) {
					shcl_read_str rb = shcl_read_raw(back, "k", 1), rw = shcl_read_raw(sd, "k", 1);
					if (rb.status != rw.status || rb.value.n != rw.value.n || memcmp(rb.value.p, rw.value.p, rw.value.n) != 0) soup_fail("raw body did not read back", kind, in, inn);
					shcl_read_str ib = shcl_read_raw_info(back, "k", 1), iw = shcl_read_raw_info(sd, "k", 1);
					if (ib.status != iw.status || ib.value.n != iw.value.n || memcmp(ib.value.p, iw.value.p, iw.value.n) != 0) soup_fail("raw info did not read back", kind, in, inn);
				} else if (kind == 5) {
					shcl_read_str_arr ra = shcl_read_string_array(back, "k", 1);
					if (ra.n != 2 || ra.values[0].n != 1 || ra.values[0].p[0] != 'x'
						|| ra.values[1].n != inn || memcmp(ra.values[1].p, in, inn) != 0) soup_fail("array did not read back", kind, in, inn);
				}
				shcl_free(back); shcl_free(sd);
			}
			/* The same rule for a name: whatever shcl_quote_segment writes has
			   to come back as one segment holding that name, or the write is
			   refused. */
			shcl_doc *nd = shcl_parse("k: 1\n", 5);
			shcl_str qs = shcl_quote_segment(nd, in, inn);
			char qp[SOUP_BUF]; size_t qn = qs.n;
			if (qn > sizeof qp) fail("setters_read_back", "quoted segment longer than the fixture buffer");
			memcpy(qp, qs.p, qn);
			char before[SOUP_BUF]; size_t bn;
			soup_text(nd, before, &bn);
			int wrote = shcl_set_string(nd, qp, qn, "v", 1) == SHCL_SET_OK;
			if (wrote && shcl_set_string(every, qp, qn, "v", 1) != SHCL_SET_OK) soup_fail("the name was refused the second time", -1, in, inn);
			char text[SOUP_BUF]; size_t tn;
			soup_text(nd, text, &tn);
			if (!wrote) {
				if (tn != bn || memcmp(text, before, tn) != 0) soup_fail("a refused name write changed the document", -1, in, inn);
			} else {
				shcl_doc *back = shcl_parse(text, tn);
				char again[SOUP_BUF]; size_t an2;
				soup_text(back, again, &an2);
				if (an2 != tn || memcmp(again, text, tn) != 0) soup_fail("the name is not a fixpoint", -1, in, inn);
				shcl_read_str r = shcl_read_string(back, qp, qn);
				if (r.status != SHCL_GOOD || r.value.n != 1 || r.value.p[0] != 'v') soup_fail("the name did not read back", -1, in, inn);
				shcl_free(back);
			}
			shcl_free(nd);
		}
		char ef[288];
		snprintf(ef, sizeof ef, "%s/shcl-setters-%ld.shcl", tmp_root(), (long)getpid());
		if (shcl_save_file(every, ef, NULL) != SHCL_SAVE_OK) fail("setters_read_back", "every accepted write together would not save");
		else {
			shcl_file_status est;
			shcl_doc *eb = shcl_load_file(ef, &est);
			if (est != SHCL_FILE_CLEAN) fail("setters_read_back", "every accepted write together did not load clean");
			else {
				shcl_str et = shcl_to_canonical(every);
				char *ec = xrealloc(NULL, et.n + 1); memcpy(ec, et.p, et.n);
				shcl_str bt = shcl_to_canonical(eb);
				if (bt.n != et.n || memcmp(bt.p, ec, et.n) != 0) fail("setters_read_back", "every accepted write together changed on a save and load");
				free(ec);
			}
			shcl_free(eb);
			remove(ef);
		}
		shcl_free(every);
	}
	test_id("dd6ym", "format_version_caps_at_32_bits");
	/* Digits past 32 bits read as the largest 32-bit number, a newer format,
	   in every binding (20260926 item 9, 2026101514324705). */
	{
		const char *a = "##    Format   4294967295\na: 1\n", *b = "##    Format   4294967296\na: 1\n";
		if (shcl_format_version(a, strlen(a)) != 4294967295LL) fail("format_version_caps_at_32_bits", "4294967295 did not read as itself");
		/* Read as this major until 2026101514324705, which made a file naming
		   one too big a beta file to `upgrade --from=2.0`.
		if (shcl_format_version(b, strlen(b)) != SHCL_FORMAT_MAJOR) fail("format_version_caps_at_32_bits", "4294967296 did not read as the current major"); */
		if (shcl_format_version(b, strlen(b)) != (int64_t)UINT32_MAX) fail("format_version_caps_at_32_bits", "4294967296 did not read as the 32-bit cap");
	}
	test_id("dfdqy", "format_names_read");
	/* The format constants agree with each other, and every name in the
	   format table reads as its major after either stamp head. Rust's
	   format_names_read checks the same. */
	{
		char cur[32], buf[96];
		snprintf(cur, sizeof cur, "%d.%d", SHCL_FORMAT_MAJOR, SHCL_FORMAT_MINOR);
		snprintf(buf, sizeof buf, "%s%s", SHCL_STAMP_HEAD, cur);
		if (strcmp(buf, SHCL_STAMP_LINE)) fail("format_names_read", SHCL_STAMP_LINE);
		const char *const *last = shcl_format_names[SHCL_FORMAT_NAME_COUNT - 1];
		if (strcmp(last[0], cur) || strcmp(last[1], cur)) fail("format_names_read", "the last row is not this format");
		for (size_t k = 0; k < SHCL_FORMAT_NAME_COUNT; k++) {
			const char *name = shcl_format_names[k][0], *format = shcl_format_names[k][1];
			int before = !strcmp(name, format);
			for (size_t j = 0; j < k; j++) {
				if (!strcmp(shcl_format_names[j][0], name)) fail("format_names_read", name);
				if (!strcmp(shcl_format_names[j][0], format)) before = 1;
			}
			if (!before) fail("format_names_read", name);
			if (strcspn(name, "-") != strcspn(format, "-") || strncmp(name, format, strcspn(name, "-"))) fail("format_names_read", name);
			int64_t major = strtol(name, NULL, 10);
			const char *heads[2] = {SHCL_STAMP_HEAD, SHCL_FORMAT_LINE_HEAD};
			/* Only the stamps shcl wrote read; a pin's or an older format's name is ignored (2026120908123388). */
			for (size_t h = 0; h < 2; h++) {
				int n = snprintf(buf, sizeof buf, "a: 1\n%s%s\n", heads[h], name);
				shcl_read_i64 r = shcl_read_format_version(buf, (size_t)n);
				if (strcmp(name, cur) ? r.status != SHCL_NOT_FOUND : (r.value != major || r.status != SHCL_GOOD)) fail("format_names_read", buf);
			}
		}
	}
	test_id("dfgvg", "a_file_format_comes_from_its_stamp_and_mtime");
	/* A text's format comes from its stamp, then its mtime, and the newest
	   format they leave. Rust's a_file_format_comes_from_its_stamp_and_mtime
	   has the same rows. The mtimes are Unix seconds at UTC, and has_mtime 0
	   passes none. */
	{
		const char *plain = "a: 1\n", *beta1 = "a: 1\n##    Format   3\n";
		const struct { const char *text; int has_mtime; int64_t mtime; const char *want; } ff[] = {
			{plain, 0, 0, "3.0"},
			{plain, 1, 1784505600, "1.0"},     /* 2026-07-20 */
			{plain, 1, 1785758400, "1.1"},     /* 2026-08-03 12:00, the day before */
			{plain, 1, 1785715199, "1.0"},     /* 2026-08-02 23:59:59 */
			{plain, 1, 1788220800, "2.0"},     /* 2026-09-01 */
			{plain, 1, 1791590400, "3.0-a37"}, /* 2026-10-10 */
			{plain, 1, 1793750400, "3.0"},     /* 2026-11-04 */
			{plain, 1, 1782864000, "3.0"},     /* 2026-07-01, before any format */
			{plain, 1, -1, "3.0"},
			{beta1, 0, 0, "3.0"},
			{beta1, 1, 1790553600, "3.0-30d"}, /* 2026-09-28 */
			{beta1, 1, 1792800000, "3.0-a65"}, /* 2026-10-24 */
			{beta1, 1, 1792796400, "3.0-9ef"}, /* 2026-10-23 23:00 */
			{beta1, 1, 1788220800, "3.0"},     /* 2026-09-01, older than the stamp */
			/* A pin's or an older format's stamp is ignored, so the mtime decides (2026120908123388). */
			{"## SHCL format 3.0-231\n", 1, 1784505600, "1.0"},
			{"\xEF\xBB\xBF## SHCL format 2.0\na: 1\n", 1, 1794268800, "3.0"},
			{"##    Format   1\n", 1, 1794268800, "3.0"}, /* 2026-11-10 */
			{"##    Format   1\n", 1, 1784505600, "1.0"},
			{"## SHCL format 3.0-zzz\n", 1, 1791158400, "3.0-a37"}, /* 2026-10-05 */
			{"## SHCL format 1.2\n", 1, 1788220800, "2.0"},
			{"##    Format   3x\n", 1, 1788220800, "2.0"},
			{"## SHCL format 3.1\n", 1, 1788220800, NULL},
			{"##    Format   4\n", 0, 0, NULL},
			{"a: ~~~\n##    Format   3\n~~~\n", 1, 1788220800, "2.0"},
		};
		for (size_t k = 0; k < sizeof ff / sizeof ff[0]; k++) {
			const char *got = shcl_find_format(ff[k].text, strlen(ff[k].text), ff[k].has_mtime ? &ff[k].mtime : NULL);
			if (got != ff[k].want && (!got || !ff[k].want || strcmp(got, ff[k].want))) fail("a_file_format_comes_from_its_stamp_and_mtime", ff[k].text);
		}
		char buf[96];
		int64_t july = 1784505600;
		for (size_t k = 0; k < SHCL_FORMAT_NAME_COUNT; k++) {
			int n = snprintf(buf, sizeof buf, "a: 1\n%s%s\n", SHCL_STAMP_HEAD, shcl_format_names[k][0]);
			/* Of the names, only this format's stamp settles it; any other is ignored and the mtime decides (2026120908123388). */
			const char *got = shcl_find_format(buf, (size_t)n, &july);
			if (!got || strcmp(got, strcmp(shcl_format_names[k][0], "3.0") ? "1.0" : shcl_format_names[k][1])) fail("a_file_format_comes_from_its_stamp_and_mtime", buf);
		}
		/* Day by day, a text without a stamp goes through every format in
		   order. */
		const char *last = NULL;
		size_t own = 0;
		while (own < SHCL_FORMAT_NAME_COUNT && strcmp(shcl_format_names[own][0], shcl_format_names[own][1])) own++;
		for (int64_t day = 20648; day < 20770; day++) {
			int64_t t = day * 86400 + 43200;
			const char *got = shcl_find_format(plain, strlen(plain), &t);
			if (!got) { fail("a_file_format_comes_from_its_stamp_and_mtime", "no format by day"); break; }
			if (last && !strcmp(last, got)) continue;
			if (own >= SHCL_FORMAT_NAME_COUNT || strcmp(got, shcl_format_names[own][0])) { fail("a_file_format_comes_from_its_stamp_and_mtime", got); break; }
			last = got;
			for (own++; own < SHCL_FORMAT_NAME_COUNT && strcmp(shcl_format_names[own][0], shcl_format_names[own][1]); own++) {}
		}
		if (own != SHCL_FORMAT_NAME_COUNT) fail("a_file_format_comes_from_its_stamp_and_mtime", "a format never came by day");
	}
	test_id("dfgwf", "a_file_format_comes_from_its_tells");
	/* Of the formats a text's stamp and mtime leave, the one whose rules refuse
	   the fewest of its tells is its format, and a tie goes to the newest.
	   Rust's a_file_format_comes_from_its_tells has the same rows. The mtimes
	   are Unix seconds at UTC, and has_mtime 0 passes none. */
	{
		const int64_t sep1 = 1788220800;  /* 2026-09-01, 1.0 to 2.0 */
		const int64_t sep28 = 1790553600; /* 2026-09-28, to 3.0-30d */
		const int64_t oct10 = 1791590400; /* 2026-10-10, to 3.0-a37 */
		const int64_t oct20 = 1792454400; /* 2026-10-20, to 3.0-9ef */
		const int64_t nov10 = 1794268800; /* 2026-11-10, every format */
		const char *f3 = "a: 1\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n";
		const char *f3b1 = "a: 1\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n";
		const char *f2 = "a: 1\n#    Home     https://example.com/shcl\n#    Syntax   https://example.com/shcl/blob/main/project/spec.md\n";
		const struct { const char *text; int has_mtime; int64_t mtime; const char *want; } ft[] = {
			{"a: [1, 2]\n", 1, oct10, "2.0"},
			{"a: [1, 2]\n", 1, nov10, "3.0"},
			{"a: 1, 2\n", 1, nov10, "3.0-a37"},
			{"a: 1, 2\n", 0, 0, "3.0-a37"},
			{"a: x,\n", 0, 0, "3.0-a37"},
			{"a:\n\t* x\n\t* y\n", 1, nov10, "3.0-a37"},
			{"s[\"p\"].h: 1\n", 0, 0, "3.0-a37"},
			{"1a: x\n", 0, 0, "3.0-a37"},
			{"h: x\r y\n", 0, 0, "3.0-a37"},
			{"a: it's ok\n", 1, oct20, "3.0-a37"},
			{"a: it's ok\n", 1, nov10, "3.0"},
			{"a: \"it's\" ok\n", 1, oct20, "3.0-9ef"},
			/* Content newer than the mtime: every format left refuses it alike. */
			{"a:\n\t- x\n", 1, oct10, "3.0-a37"},
			{"s(p).h: 1\n", 1, sep1, "2.0"},
			{"a: [1, 2]\nb:\n\t- x\n", 1, oct10, "2.0"},
			{"a: 1, 2\nb: [3]\n", 0, 0, "2.0"},
			{"a: 1, 2\nb:\n\t- x\n\t- y\n", 0, 0, "3.0"},
			/* The footers. */
			{f3, 0, 0, "3.0-1f8"},
			{f3, 1, nov10, "3.0-1f8"},
			{f3b1, 1, nov10, "3.0"},
			{f3b1, 1, sep28, "3.0-30d"},
			{f2, 1, nov10, "2.0"},
			{f2, 1, 1784505600, "1.0"}, /* 2026-07-20 */
			/* Not tells: read clean both ways, refused by every format, or in a
			   raw body. */
			{"a: 'C:\\temp'\nb: \"x\\ty\"\nc: `q`\nd: 1,2\ne: 0o17\n", 0, 0, "3.0"},
			{"a: 'C:\\temp'\n", 1, sep1, "2.0"},
			{"b b: 1\ns[#0].h: 1\n- x\n", 0, 0, "3.0"},
			{"c: [1, 2]\n\tx: 1\n", 0, 0, "3.0"},
			{"a: ~~~\nb: 1, 2\n~~~\n", 0, 0, "3.0"},
			/* A whole stamp settles it. */
			{"a: 1, 2\n## SHCL format 3.0\n", 0, 0, "3.0"},
			{"\xEF\xBB\xBF" "a: 1, 2\n", 1, nov10, "3.0-a37"},
		};
		for (size_t k = 0; k < sizeof ft / sizeof ft[0]; k++) {
			const char *got = shcl_find_format(ft[k].text, strlen(ft[k].text), ft[k].has_mtime ? &ft[k].mtime : NULL);
			if (!got || strcmp(got, ft[k].want)) fail("a_file_format_comes_from_its_tells", ft[k].text);
		}
	}
	test_id("dfje7", "a_value_the_format_3_syntax_refuses_is_a_tell");
	/* A bare value the format 3 value syntax refuses with E025, or one a
	   backtick opens and doesn't close, read clean as text in every format to
	   3.0-a37, so it tells those apart from 3.0-9ef on. Rust's
	   a_value_the_format_3_syntax_refuses_is_a_tell has the same rows. The
	   mtimes are Unix seconds at UTC, and has_mtime 0 passes none. */
	{
		const int64_t sep1 = 1788220800;  /* 2026-09-01, 1.0 to 2.0 */
		const int64_t oct20 = 1792454400; /* 2026-10-20, to 3.0-9ef */
		const int64_t nov10 = 1794268800; /* 2026-11-10, every format */
		const struct { const char *text; int has_mtime; int64_t mtime; const char *want; } vt[] = {
			{"a: x\"y\n", 1, nov10, "3.0-a37"},
			{"a: x\"y\n", 0, 0, "3.0-a37"},
			{"a: x\"y\n", 1, sep1, "2.0"},
			{"a: O' Brien\n", 1, nov10, "3.0-a37"},
			{"a: x\ty\n", 1, nov10, "3.0-a37"},
			{"a: x]y\n", 1, nov10, "3.0-a37"},
			{"a: b c: d\n", 1, nov10, "3.0-a37"},
			{"a: x`y\n", 1, nov10, "3.0-a37"},
			{"a: `q\n", 1, nov10, "3.0-a37"},
			{"s:\n\ta: x\"y # c\n", 1, nov10, "3.0-a37"},
			{"a: z, x\"y\n", 1, nov10, "3.0-a37"},
			{"a: x\"y\nb: it's\n", 1, oct20, "3.0-a37"},
			/* One tell each way ties, and the tie goes to the newest. */
			{"a: x\"y\nb:\n\t- z\n", 1, nov10, "3.0"},
			/* Not tells. */
			{"a: \"q\n", 1, nov10, "3.0"},
			{"a: 'q\n", 1, nov10, "3.0"},
			{"a: \"x\" y\n", 1, nov10, "3.0"},
			{"a: [x\"y, z]\n", 1, nov10, "3.0"},
			{"s: p\ns(p).h: x\"y\n", 1, nov10, "3.0"},
			{"a:\n\t- x\"y\n", 1, nov10, "3.0"},
			{"x\"y: 1\n", 1, nov10, "3.0"},
		};
		for (size_t k = 0; k < sizeof vt / sizeof vt[0]; k++) {
			const char *got = shcl_find_format(vt[k].text, strlen(vt[k].text), vt[k].has_mtime ? &vt[k].mtime : NULL);
			if (!got || strcmp(got, vt[k].want)) fail("a_value_the_format_3_syntax_refuses_is_a_tell", vt[k].text);
		}
	}
	test_id("dfjsc", "a_value_of_2_quoted_runs_is_a_tell");
	/* A value a quote opens and the same quote ends, with text between 2
	   quoted runs, such as `"x" "y"`, read whole in 1.0 to 2.0, and 3.0-1f8 on
	   refuse it (E017), so it tells them apart. Rust's
	   a_value_of_2_quoted_runs_is_a_tell has the same rows. The mtimes are
	   Unix seconds at UTC, and has_mtime 0 passes none. */
	{
		const int64_t sep1 = 1788220800;  /* 2026-09-01, 1.0 to 2.0 */
		const int64_t oct20 = 1792454400; /* 2026-10-20, to 3.0-9ef */
		const int64_t nov10 = 1794268800; /* 2026-11-10, every format */
		const struct { const char *text; int has_mtime; int64_t mtime; const char *want; } qr[] = {
			{"a: \"x\" \"y\"\n", 1, nov10, "2.0"},
			{"a: \"x\" \"y\"\n", 0, 0, "2.0"},
			{"a: \"x\" \"y\"\n", 1, oct20, "2.0"},
			{"a: \"x\" \"y\"\n", 1, sep1, "2.0"},
			{"a: 'x' 'y'\n", 1, nov10, "2.0"},
			{"a: \"x\"\"y\"\n", 1, nov10, "2.0"},
			{"a: \"x\" \"y\" \"z\"\n", 1, nov10, "2.0"},
			{"a: \"x\" \"y #c\"\n", 1, nov10, "2.0"},
			{"a: \"x, y\" \"z\"\n", 1, nov10, "2.0"},
			{"a: \"x\\\" \"y\"\n", 1, nov10, "2.0"},
			{"a: z, \"x\" \"y\"\n", 1, nov10, "2.0"},
			{"s:\n\ta: \"x\" \"y\"  # c\n", 1, nov10, "2.0"},
			{"a:\n\t* \"x\" \"y\"\n", 1, nov10, "2.0"},
			{"a: \"x\" \"y\"\nb: x\"y\n", 1, nov10, "2.0"},
			/* An apostrophe the pins read as the close, which 2.x read escaped. */
			{"a: 't\\'wo'\n", 1, nov10, "2.0"},
			/* One tell each way ties, and the tie goes to the newest. */
			{"a: \"x\" \"y\"\nb:\n\t- z\n", 1, nov10, "3.0"},
			/* Not tells. */
			{"a: \"x\" y\n", 1, nov10, "3.0"},
			{"a: \"x\"y\n", 1, nov10, "3.0"},
			{"a: \"x\" 'y'\n", 1, nov10, "3.0"},
			{"a: \"x\" \"y\n", 1, nov10, "3.0"},
			{"a: \"x\" \"y\\\"\n", 1, nov10, "3.0"},
			{"a: \"x\" \"y\", \"q\n", 1, nov10, "3.0"},
			{"a:\n\t- \"x\" \"y\"\n", 1, nov10, "3.0"},
			{"\"x\" \"y\": 1\n", 1, nov10, "3.0"},
			/* The pins read these, so they're the format 3 value syntax's own
			   tells, a backtick and a `*` item. */
			{"a: `x` \"y\"\n", 1, nov10, "3.0-a37"},
			{"a:\n\t* \"t\\\"wo\"\n", 1, nov10, "3.0-a37"},
		};
		for (size_t k = 0; k < sizeof qr / sizeof qr[0]; k++) {
			const char *got = shcl_find_format(qr[k].text, strlen(qr[k].text), qr[k].has_mtime ? &qr[k].mtime : NULL);
			if (!got || strcmp(got, qr[k].want)) fail("a_value_of_2_quoted_runs_is_a_tell", qr[k].text);
		}
	}
	test_id("dfjt8", "a_quoted_value_with_a_backslash_pair_is_a_tell");
	/* A quoted value with a backslash pair that 1.0 to 3.0-a37 read as an
	   escape, such as `"t\"wo"`, read clean there, and 3.0-9ef on refuse it
	   (E017), so it tells them apart. Rust's
	   a_quoted_value_with_a_backslash_pair_is_a_tell has the same rows. The
	   mtimes are Unix seconds at UTC, and has_mtime 0 passes none. */
	{
		const int64_t sep1 = 1788220800;  /* 2026-09-01, 1.0 to 2.0 */
		const int64_t oct20 = 1792454400; /* 2026-10-20, to 3.0-9ef */
		const int64_t nov10 = 1794268800; /* 2026-11-10, every format */
		const struct { const char *text; int has_mtime; int64_t mtime; const char *want; } bq[] = {
			{"a: \"t\\\"wo\"\n", 1, nov10, "3.0-a37"},
			{"a: \"t\\\"wo\"\n", 0, 0, "3.0-a37"},
			{"a: \"t\\\"wo\"\n", 1, oct20, "3.0-a37"},
			{"a: \"t\\\"wo\"\n", 1, sep1, "2.0"},
			{"a: \"a\\\" b\"\n", 1, nov10, "3.0-a37"},
			{"a: \"\\\"\\\"\"\n", 1, nov10, "3.0-a37"},
			{"s:\n\ta: \"t\\\"wo\"  # c\n", 1, nov10, "3.0-a37"},
			{"a:\n\t* \"t\\\"wo\"\n", 1, nov10, "3.0-a37"},
			/* 2 tells against 3.0-9ef on and one against 3.0-1f8 on. */
			{"a: \"t\\\"wo\"\nb: \"x\" \"y\"\n", 1, nov10, "2.0"},
			/* One tell each way ties, and the tie goes to the newest. */
			{"a: \"t\\\"wo\"\nb:\n\t- z\n", 1, nov10, "3.0"},
			/* Not tells. */
			{"a: \"t\\\\\"\n", 1, nov10, "3.0"},
			{"a: \"t\\\"wo\n", 1, nov10, "3.0"},
			{"a: \"t\\\"wo\" x\n", 1, nov10, "3.0"},
			{"a: 't\\'wo\n", 1, nov10, "3.0"},
		};
		for (size_t k = 0; k < sizeof bq / sizeof bq[0]; k++) {
			const char *got = shcl_find_format(bq[k].text, strlen(bq[k].text), bq[k].has_mtime ? &bq[k].mtime : NULL);
			if (!got || strcmp(got, bq[k].want)) fail("a_quoted_value_with_a_backslash_pair_is_a_tell", bq[k].text);
		}
	}
	test_id("dfj93", "a_file_format_reads_through_a_stamp_mtime_and_body_that_disagree");
	/* Every pairing of a stamp, an mtime and a body whose tells disagree reads
	   as the design doc's 4 steps give it, from tables written here rather
	   than the library's. Then the files a writer could really leave, with
	   the format that wrote each. Rust's
	   a_file_format_reads_through_a_stamp_mtime_and_body_that_disagree has the
	   same rows. The mtimes are Unix seconds at UTC, and has_mtime 0 passes
	   none. */
	{
		static const char *const formats[] = {
			"1.0", "1.1", "2.0", "3.0-1f8", "3.0-30d", "3.0-b10", "3.0-f8e", "3.0-a37", "3.0-9ef",
			"3.0-a65", "3.0",
		};
#define FX_F2 "#    Syntax   https://example.com/shcl/blob/main/project/spec.md\n"
#define FX_F1F8 "##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n"
#define FX_FB1 "##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n"
		/* The stamp line, and the formats it leaves, oldest first. Empty for
		   a newer format's, which reads as none. A stamp shcl never wrote, as a
		   pin's or an older format's, is ignored, so it leaves them all
		   (2026120908123388). */
		static const struct { const char *line, *leaves; } stamps[] = {
			{"", "11111111111"},
			{"##    Format   1\n", "11111111111"},
			{"##    Format   2\n", "11111111111"},
			{"##    Format   3\n", "00011111111"},
			{"## SHCL format 2.0\n", "11111111111"},
			{"## SHCL format 3.0-871\n", "11111111111"},
			{"## SHCL format 3.0-a37\n", "11111111111"},
			{"## SHCL format 3.0-ea0\n", "11111111111"},
			{"## SHCL format 3.0\n", "00000000001"},
			{"## SHCL format 3.0-zzz\n", "11111111111"},
			{"## SHCL format 1.2\n", "11111111111"},
			{"##    Format   3x\n", "11111111111"},
			{"## SHCL format 3.1\n", ""},
		};
		/* The mtime, and the newest format it leaves. One that would leave
		   none is ignored, so it leaves them all. */
		static const struct { int has_mtime; int64_t mtime; size_t newest; } mtimes[] = {
			{0, 0, 10},
			{1, -1, 10},
			{1, 1783987199, 10}, /* 2026-07-13 23:59:59, before any format */
			{1, 1783987200, 0},  /* 2026-07-14, the day before 1.0 */
			{1, 1785715199, 0},
			{1, 1785715200, 1}, /* 2026-08-03 */
			{1, 1787615999, 1},
			{1, 1787616000, 2}, /* 2026-08-25 */
			{1, 1790121599, 2},
			{1, 1790121600, 3}, /* 2026-09-23 */
			{1, 1790207999, 3},
			{1, 1790208000, 4}, /* 2026-09-24 */
			{1, 1790726400, 5}, /* 2026-09-30 */
			{1, 1790899200, 6}, /* 2026-10-02 */
			{1, 1790985600, 7}, /* 2026-10-03 */
			{1, 1791849599, 7},
			{1, 1791849600, 8}, /* 2026-10-13 */
			{1, 1792799999, 8},
			{1, 1792800000, 9}, /* 2026-10-24 */
			{1, 1793750399, 9},
			{1, 1793750400, 10}, /* 2026-11-04 */
			{1, 4102444800, 10}, /* 2100-01-01 */
		};
		/* The body, and how many of its lines each format refuses or reads as
		   binding nothing, plus a footer its init didn't write. */
		static const struct { const char *text, *counts; } bodies[] = {
			{"a: 1\n", "00000000000"},
			{"a: 1, 2\n", "00000000111"},
			{"a:\n\t* x\n", "00000000111"},
			{"a: [1, 2]\n", "00011111000"},
			{"a:\n\t- x\n", "11111111000"},
			{"a: it's ok\n", "00000000100"},
			{"a: 1\n" FX_F2, "10011111111"},
			{"a: 1\n" FX_F1F8, "11101111111"},
			{"a: 1\n" FX_FB1, "11110000000"},
			/* A tie goes to the newest, and one line more decides it. */
			{"a: 1, 2\nb:\n\t- x\n", "11111111111"},
			{"a: 1, 2\nb: 3, 4\nc:\n\t- x\n", "11111111222"},
			{"a:\n\t- x\nb:\n\t- y\nc: 1, 2\n", "22222222111"},
			{"a: [1, 2]\nb: it's\n", "00011111100"},
			{"a: 1, 2\n" FX_FB1, "11110000111"},
		};
		const size_t nf = sizeof formats / sizeof formats[0];
		char text[256];
		for (size_t s = 0; s < sizeof stamps / sizeof stamps[0]; s++) {
			for (size_t m = 0; m < sizeof mtimes / sizeof mtimes[0]; m++) {
				for (size_t b = 0; b < sizeof bodies / sizeof bodies[0]; b++) {
					int n = snprintf(text, sizeof text, "%s%s", bodies[b].text, stamps[s].line);
					if (n < 0 || (size_t)n >= sizeof text) { fail("a_file_format_reads_through_a_stamp_mtime_and_body_that_disagree", "text too long"); continue; }
					const char *want = NULL;
					if (stamps[s].leaves[0]) {
						const char *leaves = stamps[s].leaves, *counts = bodies[b].counts;
						int by_mtime = 0;
						for (size_t f = 0; f < nf; f++) by_mtime |= f <= mtimes[m].newest && leaves[f] == '1';
						size_t best = nf;
						for (size_t f = 0; f < nf; f++) {
							if (leaves[f] != '1' || (by_mtime && f > mtimes[m].newest)) continue;
							if (best == nf || counts[f] <= counts[best]) best = f;
						}
						want = formats[best];
					}
					const char *got = shcl_find_format(text, (size_t)n, mtimes[m].has_mtime ? &mtimes[m].mtime : NULL);
					if (got != want && (!got || !want || strcmp(got, want))) fail("a_file_format_reads_through_a_stamp_mtime_and_body_that_disagree", text);
				}
			}
		}
		/* What a writer could leave: the text, the mtime, the format that
		   wrote it, and the format it reads as. */
		const int64_t oct10 = 1791590400; /* 2026-10-10 */
		const int64_t oct20 = 1792454400; /* 2026-10-20 */
		const int64_t nov20 = 1795132800; /* 2026-11-20 */
		const int64_t y2020 = 1577836800; /* before any format */
		const struct { const char *text; int has_mtime; int64_t mtime; const char *wrote, *reads; } real[] = {
			/* Read right, by one line or one second. */
			{"a: x\nb: 1, 2\nc: y\n", 1, nov20, "3.0-a37", "3.0-a37"},
			{"a: 1\n", 1, 1791849599, "3.0-a37", "3.0-a37"},
			{"a: 1\n", 1, 1791849600, "3.0-9ef", "3.0-9ef"},
			{"a: 1\n##    Format   3\n" FX_FB1, 1, 1790726399, "3.0-30d", "3.0-30d"},
			{"a: 1\n##    Format   3\n" FX_F1F8, 1, nov20, "3.0-1f8", "3.0-1f8"},
			{"a: [1, 2]\n" FX_F2, 1, nov20, "2.0", "2.0"},
			/* Read as another format, since nothing in the file tells them
			   apart. */
			{"a: 'C:\\temp'\n", 0, 0, "2.0", "3.0"},
			{"a: [1, 2]\n", 1, nov20, "3.0-a37", "3.0"},
			{"a: 1, 2\n", 1, y2020, "2.0", "3.0-a37"},
			{"a: 1\n##    Format   3\n" FX_FB1, 1, 1788220800, "3.0-b10", "3.0"},
			/* A hand-typed 2.0 stamp is ignored (2026120908123388). */
			{"a:\n\t- x\n## SHCL format 2.0\n", 0, 0, "3.0", "3.0"},
			{"a: it's ok\n", 1, oct20, "3.0", "3.0-a37"},
			{"a: 1, 2\n", 1, oct10, "2.0", "3.0-a37"},
		};
#undef FX_F2
#undef FX_F1F8
#undef FX_FB1
		for (size_t k = 0; k < sizeof real / sizeof real[0]; k++) {
			const char *got = shcl_find_format(real[k].text, strlen(real[k].text), real[k].has_mtime ? &real[k].mtime : NULL);
			if (!got || strcmp(got, real[k].reads)) fail("a_file_format_reads_through_a_stamp_mtime_and_body_that_disagree", real[k].text);
		}
	}
	test_id("ddqhb", "stamp_reads_say_why");
	/* The Format and Schema lines read with a status, so an unstamped file and
	   a damaged stamp read apart, and the load's H006 and H007 hints say the
	   same as the Format read on every row. Rust's stamp_reads_say_why has the
	   same rows. */
	{
		static const struct { const char *text; int64_t value; shcl_status status; size_t line; const char *hint; } ft[] = {
			{"a: 1\n", 0, SHCL_NOT_FOUND, 0, ""},
			{"a: 1\n##    Format   3\n", 3, SHCL_GOOD, 2, ""},
			{"##    Format   4\na: 1\n", 4, SHCL_GOOD, 1, "H006"},
			/* A stamp shcl never wrote is ignored, and H007 is no longer given (2026120908123388). */
			{"a: 1\n##    Format   2\n", 0, SHCL_NOT_FOUND, 0, ""},
			{"a: 1\n##    Format   3x\n", 0, SHCL_BAD_TYPE, 2, ""},
			{"a: 1\n##    Format\n", 0, SHCL_EMPTY, 2, ""},
			{"a: 1\n##    Format   \n", 0, SHCL_EMPTY, 2, ""},
			{"##    Format   x\n##    Format   2\n", 0, SHCL_BAD_TYPE, 1, ""},
			{"note: ~~~\n##    Format   4\n~~~\n", 0, SHCL_NOT_FOUND, 0, ""},
			{"a: 1\n##    Format  3\n", 0, SHCL_NOT_FOUND, 0, ""},
			{"\xEF\xBB\xBF##    Format   5\n", 5, SHCL_GOOD, 1, "H006"},
			/* Was this major and no hint until 2026101514324705.
			{"##    Format   4294967296\n", SHCL_FORMAT_MAJOR, SHCL_GOOD, 1, ""}, */
			{"##    Format   4294967296\n", (int64_t)UINT32_MAX, SHCL_GOOD, 1, "H006"},
			{"a:\n\t##    Format   1\n\tb: 1\n", 0, SHCL_NOT_FOUND, 0, ""},
			/* A refused line led by a fence character takes its block, as it
			   does in the parser (2026101514324701). */
			{"~x: ```\n\tb\n\t```\n##    Format   4\n", 4, SHCL_GOOD, 4, "H006"},
			{"`y: ```\n##    Format   4\n```\n", 0, SHCL_NOT_FOUND, 0, ""},
			/* The highest of several decides, wherever it is (2026110312163203). */
			{"##    Format   3\np: x\n##    Format   4\n", 4, SHCL_GOOD, 3, "H006"},
			{"##    Format   5\n##    Format   4\n", 5, SHCL_GOOD, 1, "H006"},
			{"##    Format   2\n##    Format   4\n##    Format   3\n", 4, SHCL_GOOD, 2, "H006"},
			/* The format's MAJOR.MINOR form, the stamp a save writes, and a
			   pin's name read as their major (2026111702033119). */
			{"a: 1\n##    Format   3.0\n", 3, SHCL_GOOD, 2, ""},
			{"a: 1\n## SHCL format 3.0\n", 3, SHCL_GOOD, 2, ""},
			{"## SHCL format 3.0-a37\na: 1\n", 0, SHCL_NOT_FOUND, 0, ""},
			{"## SHCL format 4.2\n", 4, SHCL_GOOD, 1, "H006"},
			{"a:\n\t## SHCL format 2.0\n\tb: 1\n", 0, SHCL_NOT_FOUND, 0, ""},
			{"## SHCL format 1.1\n## SHCL format 3.0\n", 3, SHCL_GOOD, 2, ""},
			{"## SHCL format 4294967296.0\n", (int64_t)UINT32_MAX, SHCL_GOOD, 1, "H006"},
			{"a: 1\n## SHCL format\n", 0, SHCL_EMPTY, 2, ""},
			{"a: 1\n## SHCL format 3.\n", 0, SHCL_BAD_TYPE, 2, ""},
			/* A carriage return after the indent is a blank, as in the parser
			   (2026111809400100). */
			{"a: 1\n\r##    Format   4\n", 4, SHCL_GOOD, 2, "H006"},
			{"a:\n\t\r## SHCL format 3.0\n\tb: 1\n", 3, SHCL_GOOD, 2, ""},
			{"a: 1\n##    Format   3.0-\n", 0, SHCL_BAD_TYPE, 2, ""},
			{"a: 1\n## SHCL format 3.0-A37\n", 0, SHCL_BAD_TYPE, 2, ""},
			{"a: 1\n## SHCL format .0\n", 0, SHCL_BAD_TYPE, 2, ""},
			{"a: 1\n## SHCL format 3-a37\n", 0, SHCL_BAD_TYPE, 2, ""},
			{"note: ~~~\n## SHCL format 4.0\n~~~\n", 0, SHCL_NOT_FOUND, 0, ""},
			{"a: 1\n## SHCL Format 3.0\n", 0, SHCL_NOT_FOUND, 0, ""},
			/* A newer minor of this major is a newer format, and the highest
			   minor decides (2026111702033137). */
			{"a: 1\n## SHCL format 3.1\n", 3, SHCL_GOOD, 2, "H006"},
			{"a: 1\n##    Format   3.1-x9\n", 3, SHCL_GOOD, 2, "H006"},
			{"## SHCL format 3.0\n## SHCL format 3.1\n", 3, SHCL_GOOD, 2, "H006"},
			{"## SHCL format 3.1\n##    Format   3\n", 3, SHCL_GOOD, 1, "H006"},
			{"## SHCL format 3.99999999999\n", 3, SHCL_GOOD, 1, "H006"},
			{"## SHCL format 3.00\n", 0, SHCL_NOT_FOUND, 0, ""},
		};
		for (size_t k = 0; k < sizeof ft / sizeof ft[0]; k++) {
			size_t n = strlen(ft[k].text);
			shcl_read_i64 r = shcl_read_format_version(ft[k].text, n);
			if (r.value != ft[k].value || r.status != ft[k].status) fail("stamp_reads_say_why", ft[k].text);
			if (shcl_format_version(ft[k].text, n) != (ft[k].status == SHCL_GOOD ? ft[k].value : -1)) fail("stamp_reads_say_why", ft[k].text);
			shcl_doc *hd = shcl_parse(ft[k].text, n);
			size_t hints = 0;
			for (size_t i = 0; i < shcl_diag_count(hd); i++) {
				const char *code = shcl_diag_code(hd, i);
				if (strcmp(code, "H006") && strcmp(code, "H007")) continue;
				hints++;
				if (strcmp(code, ft[k].hint) || shcl_diag_line(hd, i) != ft[k].line) fail("stamp_reads_say_why", ft[k].text);
			}
			if (hints != (ft[k].hint[0] ? 1u : 0u)) fail("stamp_reads_say_why", ft[k].text);
			shcl_free(hd);
		}
		static const struct { const char *text; const char *ref; shcl_status status; } st[] = {
			{"a: 1\n", "", SHCL_NOT_FOUND},
			{"##    Schema   ./s.shcl\n", "./s.shcl", SHCL_GOOD},
			{"##    Schema\na: 1\n", "", SHCL_EMPTY},
			{"##    Schema   \n##    Schema   b.shcl\n", "b.shcl", SHCL_GOOD},
			{"x: ~~~\n##    Schema   a\n~~~\n", "", SHCL_NOT_FOUND},
			{"`y: ```\n\t##    Schema   a\n\t```\n", "", SHCL_NOT_FOUND},
			{"~x: ```\n\tb\n\t```\n##    Schema   a\n", "a", SHCL_GOOD},
			{"a: 1\n \r##    Schema   a\n", "a", SHCL_GOOD},
		};
		for (size_t k = 0; k < sizeof st / sizeof st[0]; k++) {
			size_t n = strlen(st[k].text), rn = 99;
			shcl_read_str r = shcl_read_schema_ref(st[k].text, n);
			if (r.status != st[k].status || r.value.n != strlen(st[k].ref) || memcmp(r.value.p, st[k].ref, r.value.n)) fail("stamp_reads_say_why", st[k].text);
			const char *plain = shcl_schema_ref(st[k].text, n, &rn);
			if ((plain != NULL) != (st[k].status == SHCL_GOOD) || rn != (plain ? strlen(st[k].ref) : 0)) fail("stamp_reads_say_why", st[k].text);
		}
	}
	test_id("de0zr", "stamp_hints_quote_digits");
	/* The H006 and H007 hints quote the Format number as written, leading
	   zeros and all, while the read keeps its 32-bit cap. A long one is cut
	   the way any value in a message is (2026101514324705). Rust's
	   stamp_hints_quote_digits has the same rows. */
	{
		char longText[256], longShown[256];
		snprintf(longText, sizeof longText, "##    Format   1%0200d\n", 0);
		snprintf(longShown, sizeof longShown, "1%099d...%0100d (201 chars)", 0, 0);
		const struct { const char *text; int64_t value; const char *code; size_t line; const char *shown; } ht[] = {
			{"##    Format   4\n", 4, "H006", 1, "4"},
			{"##    Format   4294967296\n", (int64_t)UINT32_MAX, "H006", 1, "4294967296"},
			{"##    Format   99999999999\n", (int64_t)UINT32_MAX, "H006", 1, "99999999999"},
			{"##    Format   0004\n", 4, "H006", 1, "0004"},
			/* An older format's stamp is ignored and gets no H007 since 2026120908123388.
			{"a: 1\n##    Format   02\n", 2, "H007", 2, "02"}, */
			{longText, (int64_t)UINT32_MAX, "H006", 1, longShown},
		};
		for (size_t k = 0; k < sizeof ht / sizeof ht[0]; k++) {
			size_t n = strlen(ht[k].text);
			if (shcl_read_format_version(ht[k].text, n).value != ht[k].value) fail("stamp_hints_quote_digits", ht[k].text);
			char want[512];
			snprintf(want, sizeof want, "the file names format %s, %s than this reader's format %d.%d,", ht[k].shown, strcmp(ht[k].code, "H006") ? "older" : "newer", SHCL_FORMAT_MAJOR, SHCL_FORMAT_MINOR);
			shcl_doc *hd = shcl_parse(ht[k].text, n);
			size_t hints = 0;
			for (size_t i = 0; i < shcl_diag_count(hd); i++) {
				const char *code = shcl_diag_code(hd, i);
				if (strcmp(code, "H006") && strcmp(code, "H007")) continue;
				hints++;
				shcl_str hm = shcl_diag_message(hd, i);
				size_t wn = strlen(want);
				if (strcmp(code, ht[k].code) || shcl_diag_line(hd, i) != ht[k].line || hm.n < wn || memcmp(hm.p, want, wn)) fail("stamp_hints_quote_digits", ht[k].text);
			}
			if (hints != 1) fail("stamp_hints_quote_digits", ht[k].text);
			shcl_free(hd);
		}
	}
	test_id("dez5e", "e003_quotes_the_index_as_written");
	/* E003 names the index as written, leading zeros, a sign and all, as the
	   H006 hint quotes a Format number. One past u64 reads as the largest, and
	   the message used to name that (2026110613470313). Rust's
	   e003_quotes_the_index_as_written has the same rows. */
	{
		char longIndex[256], longShown[256];
		snprintf(longIndex, sizeof longIndex, "1%0200d", 0);
		snprintf(longShown, sizeof longShown, "1%099d...%0100d (201 chars)", 0, 0);
		const struct { const char *index; const char *shown; } et[] = {
			{"99999999999999999999999", "99999999999999999999999"},
			{"007", "007"},
			{"+1", "+1"},
			{"1", "1"},
			{longIndex, longShown},
		};
		for (size_t k = 0; k < sizeof et / sizeof et[0]; k++) {
			char text[512], want[512];
			snprintf(text, sizeof text, "c: x\nc(%s).d: 2\n", et[k].index);
			snprintf(want, sizeof want, "no instance %s of 'c'", et[k].shown);
			size_t n = strlen(text);
			shcl_doc *ed = shcl_parse(text, n);
			shcl_str em = shcl_diag_count(ed) == 1 ? shcl_diag_message(ed, 0) : (shcl_str){NULL, 0};
			if (shcl_diag_count(ed) != 1 || strcmp(shcl_diag_code(ed, 0), "E003") || shcl_diag_line(ed, 0) != 2 || em.n != strlen(want) || memcmp(em.p, want, em.n)) fail("e003_quotes_the_index_as_written", text);
			shcl_free(ed);
		}
	}
	test_id("ddkpe", "a_comma_splits_a_bare_value_only_before_a_blank");
	/* A comma splits a value outside brackets only with a blank, a comment or
	   the end after it; inside brackets every one does (value-syntax.md,
	   20261006). 2.x split on every comma, which migrate still reads. */
	{
		static const struct { const char *line; size_t pieces; } ct[] = {
			{"x: rw,noatime", 1}, {"x: ,a", 1}, {"x: a,,b", 1}, {"x: a, b", 2}, {"x: a,", 2},
			{"x: a,# c", 2}, {"x: a,\tb", 2}, {"x: [a,b]", 2}, {"x: [rw,noatime, c]", 3},
		};
		shcl_doc *cd = shcl_new();
		shcl_tokens ctok; memset(&ctok, 0, sizeof ctok);
		for (size_t i = 0; i < sizeof ct / sizeof ct[0]; i++) {
			shcl_tokenize(cd, ct[i].line, strlen(ct[i].line), ':', 0, SHCL_RULES_CURRENT, &ctok);
			if (ctok.nelem != ct[i].pieces) fail("comma_split", ct[i].line);
		}
		shcl_tokenize(cd, "x: a,b", 6, ':', 0, SHCL_RULES_V2, &ctok);
		if (ctok.nelem != 2) fail("comma_split", "2.x");
		shcl_free(cd);
	}
	test_id("ddkpf", "bare_spaces_colons_and_commas");
	/* Spaces in a bare value or item are fine. A tab, a bracket, a quote, or a
	   colon or comma with a blank or the end after it is one error, and its
	   message says what to do. */
	{
		static const struct { const char *text, *code, *fix; } bt[] = {
			{"x: host: a.com port: 80\n", "E025", "put each field on its own line"},
			{"x: done:\n", "E025", "quote it"},
			{"x: a\tb\n", "E025", "quote it"},
			{"x: a[b]c\n", "E025", "quote it"},
			{"x: [New York, Boston]\n", "E025", "quote it"},
			{"x: [a:, b]\n", "E025", "quote it"},
			{"x: a,\n", "E026", "write an array in brackets"},
			{"x: 80, 443\n", "E026", "write an array in brackets"},
			{"x: a: b, c\n", "E025", "put each field on its own line"},
			{"x:\n\t- name: value\n", "E027", "as instances"},
			{"x:\n\t- name:\n", "E027", "as instances"},
			{"x:\n\t- a, b\n", "E026", "quote the text"},
			{"x:\n\t- a\tb\n", "E025", "quote it"},
			{"x:\n\t- [a]\n", "E019", "quote the item"},
			{"x(a:b).y: 1\n", "E025", "quote it"},
			{"x(a,b).y: 1\n", "E025", "quote it"},
			{"x(a[b).y: 1\n", "E025", "quote it"},
			{"x(a(b).y: 1\n", "E025", "quote it"},
		};
		for (size_t i = 0; i < sizeof bt / sizeof bt[0]; i++) {
			shcl_doc *bd = shcl_parse(bt[i].text, strlen(bt[i].text));
			if (shcl_diag_count(bd) != 1 || strcmp(shcl_diag_code(bd, 0), bt[i].code) != 0) fail("bare_text", bt[i].text);
			else { shcl_str m = shcl_diag_message(bd, 0); if (!contains(m.p, m.n, bt[i].fix)) fail("bare_text", bt[i].text); }
			shcl_free(bd);
		}
		static const struct { const char *text, *path, *want; } gt[] = {
			{"x: My  App\n", "x", "My  App"},
			{"x: rw,noatime\n", "x", "rw,noatime"},
			{"x: :0\n", "x", ":0"},
			{"x: https://a.com:8080/p?q=1,2\n", "x", "https://a.com:8080/p?q=1,2"},
			{"x: Jul 12 2026  # c\n", "x", "Jul 12 2026"},
			{"x:\n\t- New  York\n\t- :0\n", "x", "[\"New  York\", \":0\"]"},
		};
		for (size_t i = 0; i < sizeof gt / sizeof gt[0]; i++) {
			shcl_doc *gd = shcl_parse(gt[i].text, strlen(gt[i].text));
			shcl_read_str gr = shcl_read_string(gd, gt[i].path, strlen(gt[i].path));
			if (shcl_diag_count(gd) != 0 || gr.status != SHCL_GOOD || gr.value.n != strlen(gt[i].want) || memcmp(gr.value.p, gt[i].want, gr.value.n) != 0) fail("bare_text", gt[i].text);
			shcl_free(gd);
		}
		shcl_doc *nd = shcl_parse("x: 80,443\n", 10);
		if (shcl_read_int(nd, "x", 1).status == SHCL_GOOD) fail("bare_text", "80,443 read as a number");
		shcl_free(nd);
	}
	test_id("ddkpg", "the_writer_quotes_a_colon_or_comma");
	/* The reader takes a colon or comma bare where it is text, but the writer
	   quotes any whitespace, colon, comma, paren or bracket wherever it sits,
	   so nobody has to know the reader's rules. A quoted value keeps its
	   quotes and its quote kind, a quoted number included. */
	{
		shcl_doc *qd = shcl_new();
		const char *tags[2] = {"rw,noatime", "b"}; size_t tl[2] = {10, 1};
		if (shcl_set_string(qd, "opts", 4, "rw,noatime", 10) != SHCL_SET_OK || shcl_set_string(qd, "display", 7, ":0", 2) != SHCL_SET_OK || shcl_set_string(qd, "end", 3, "a,", 2) != SHCL_SET_OK
			|| shcl_set_string(qd, "title", 5, "My App", 6) != SHCL_SET_OK || shcl_set_string_array(qd, "tags", 4, tags, tl, 2) != SHCL_SET_OK
			|| shcl_set_string(qd, "call", 4, "f(x)", 4) != SHCL_SET_OK || shcl_set_string(qd, "box", 3, "a[0]", 4) != SHCL_SET_OK || shcl_set_string(qd, "tabbed", 6, "a\tb", 3) != SHCL_SET_OK
			|| shcl_set_string(qd, "plain", 5, "a-b.c/d", 7) != SHCL_SET_OK)
			fail("writer_comma", "a setter refused");
		shcl_str qc = shcl_to_canonical(qd);
		const char *qw[] = {"opts: \"rw,noatime\"\n", "display: \":0\"\n", "end: \"a,\"\n", "title: \"My App\"\n", "tags: [\"rw,noatime\", b]\n",
			"call: \"f(x)\"\n", "box: \"a[0]\"\n", "tabbed: \"a◉TAB◉b\"\n", "plain: a-b.c/d\n"};
		for (size_t i = 0; i < sizeof qw / sizeof qw[0]; i++) if (!contains(qc.p, qc.n, qw[i])) fail("writer_comma", qw[i]);
		char qtext[256];
		if (qc.n >= sizeof qtext) fail("writer_comma", "the canonical text outgrew the fixture buffer");
		else {
			memcpy(qtext, qc.p, qc.n);
			shcl_doc *qb = shcl_parse(qtext, qc.n);
			shcl_str qb2 = shcl_to_canonical(qb);
			if (qb2.n != qc.n || memcmp(qb2.p, qtext, qc.n) != 0) fail("writer_comma", "the reload wrote other text");
			shcl_read_str_arr qa = shcl_read_string_array(qb, "tags", 4);
			if (qa.status != SHCL_GOOD || qa.n != 2 || qa.values[0].n != 10 || memcmp(qa.values[0].p, "rw,noatime", 10) != 0 || qa.values[1].n != 1 || qa.values[1].p[0] != 'b') fail("writer_comma", "tags");
			shcl_free(qb);
		}
		shcl_free(qd);
		shcl_doc *td = shcl_parse("n: \"1,000\"\n", 11);
		shcl_str tc = shcl_to_canonical(td);
		if (!stamped_is(tc, "n: \"1,000\"\n")) fail("writer_comma", "a quoted thousands comma lost its quotes");
		/* 2026101010054746: a quoted thousands number is text, like a bare one.
		if (shcl_get_int_or(td, "n", 1, 0) != 1000) fail("writer_comma", "n"); */
		if (shcl_read_int(td, "n", 1).status != SHCL_BAD_TYPE) fail("writer_comma", "n");
		shcl_free(td);
		const char *vin = "ver: \"8\"\nok: 'true'\nat: 2:30PM\nhost: localhost:8080\n";
		const char *vout = "ver: \"8\"\nok: 'true'\nat: \"2:30PM\"\nhost: \"localhost:8080\"\n";
		shcl_doc *vd = shcl_parse(vin, strlen(vin));
		shcl_str vc = shcl_to_canonical(vd);
		if (!stamped_is(vc, vout)) fail("writer_comma", "a quoted number lost its quotes, or a colon went bare");
		if (shcl_get_int_or(vd, "ver", 3, 0) != 8) fail("writer_comma", "ver");
		if (shcl_set_int(vd, "ver", 3, 9) != SHCL_SET_OK) fail("writer_comma", "set ver");
		vc = shcl_to_canonical(vd);
		if (vc.n < 9 || memcmp(vc.p, "ver: \"9\"\n", 9) != 0) fail("writer_comma", "a set over a quoted number dropped its quotes");
		shcl_free(vd);
		shcl_doc *hd = shcl_parse("t: a,b\nt: c\n", 12);
		shcl_str hm = shcl_diag_count(hd) ? shcl_diag_message(hd, 0) : shcl_to_canonical(hd);
		if (shcl_diag_count(hd) == 0 || strcmp(shcl_diag_code(hd, 0), "H001") != 0 || !contains(hm.p, hm.n, "t: [\"a,b\", c]")) fail("writer_comma", "the H001 hint");
		shcl_free(hd);
	}
	/* 2026101309122757: Loose reads a quoted thousands number again, and the
	   writer keeps a bare one bare, so this pins what no longer holds. */
	/* codeql[cpp/commented-out-code] a test commented out with its reason above, since old tests aren't deleted */
	// test_id("ddwhs", "a_thousands_comma_reads_the_same_after_a_save");
	// /* A thousands comma is text quoted or bare, so a typed read gives the same
	//    answer before and after the writer quotes it (2026101010054746). */
	// {
	// 	const char *tsrc = "p: 80,443\nq: \"1,000\"\nr: '-1,234,567'\n";
	// 	const char *thead = "p: \"80,443\"\nq: \"1,000\"\nr: '-1,234,567'\n";
	// 	const char *ttail = "s: \"1,000\"\n";
	// 	shcl_doc *td = shcl_parse(tsrc, strlen(tsrc));
	// 	if (shcl_set_string(td, "s", 1, "1,000", 5) != SHCL_SET_OK) fail("thousands", "set s");
	// 	shcl_str tout = shcl_to_canonical(td);
	// 	if (tout.n < strlen(thead) + strlen(ttail) || memcmp(tout.p, thead, strlen(thead)) != 0 || memcmp(tout.p + tout.n - strlen(ttail), ttail, strlen(ttail)) != 0) fail("thousands", "the canonical text");
	// 	shcl_doc *tb = shcl_parse(tout.p, tout.n);
	// 	const char *tpaths[] = { "p", "q", "r", "s" };
	// 	const char *ttexts[] = { "80,443", "1,000", "-1,234,567", "1,000" };
	// 	shcl_doc *tdocs[] = { td, tb };
	// 	for (size_t i = 0; i < 4; i++) {
	// 		for (size_t k = 0; k < 2; k++) {
	// 			if (shcl_read_int(tdocs[k], tpaths[i], 1).status != SHCL_BAD_TYPE) fail("thousands", tpaths[i]);
	// 			if (shcl_read_float(tdocs[k], tpaths[i], 1).status != SHCL_BAD_TYPE) fail("thousands", tpaths[i]);
	// 			shcl_read_str ts = shcl_read_string(tdocs[k], tpaths[i], 1);
	// 			if (ts.status != SHCL_GOOD || ts.value.n != strlen(ttexts[i]) || memcmp(ts.value.p, ttexts[i], ts.value.n) != 0) fail("thousands", tpaths[i]);
	// 		}
	// 	}
	// 	/* The setter's value counts as quoted, as its saved form is. */
	// 	if (!shcl_quoted(td, "s", 1) || !shcl_quoted(tb, "s", 1)) fail("thousands", "s not quoted");
	// 	shcl_free(tb);
	// 	shcl_free(td);
	// 	const char *lsrc = "q: \"1,000\"\nc: \"$1,200\"\n";
	// 	shcl_doc *tl = shcl_parse_with(lsrc, strlen(lsrc), SHCL_LOOSE);
	// 	if (!tl) fail("thousands", "loose load");
	// 	else {
	// 		if (shcl_read_int(tl, "q", 1).status != SHCL_BAD_TYPE) fail("thousands", "loose q");
	// 		if (shcl_read_int(tl, "c", 1).status != SHCL_BAD_TYPE) fail("thousands", "loose c");
	// 		shcl_free(tl);
	// 	}
	// }
	test_id("dfyb6", "loose_int_rounds_a_long_decimal_from_its_digits");
	/* A Loose int read of a decimal rounds from the text's own digits, so one past 2^53 isn't rounded twice through a double first (2026112810190744). */
	{
		const char *dtext = "a: 9007199254740993.0\nb: 4503599627370496.5\nc: 92233720368547758070%\nd: -4503599627370496.5\ne: 9223372036854775807.4\nf: 9223372036854775807.5\ng: -9223372036854775808.4\nh: 0.49999999999999999999\ni: 90071992547409931e-1\nj: \"9,007,199,254,740,993.5\"\nk: $9007199254740993.0\nm: 0.0e99999999999999999999\nn: 1e-99999999999999999999\no: 1e99999999999999999999\np: 250%\nq: .5\nr: -0.4\n";
		shcl_doc *ld = shcl_parse_with(dtext, strlen(dtext), SHCL_LOOSE);
		const char *dpaths[] = { "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "m", "n", "o", "p", "q", "r" };
		const int dgood[] = { 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1 };
		const int64_t dwant[] = { 9007199254740993LL, 4503599627370497LL, 922337203685477581LL, -4503599627370497LL, INT64_MAX, 0, INT64_MIN, 0, 9007199254740993LL, 9007199254740994LL, 9007199254740993LL, 0, 0, 0, 3, 1, 0 };
		if (!ld) fail("loose_long_decimal", "load");
		else {
			for (size_t i = 0; i < 17; i++) {
				shcl_read_i64 r = shcl_read_int(ld, dpaths[i], 1);
				if (dgood[i] && (r.status != SHCL_GOOD || r.value != dwant[i])) fail("loose_long_decimal", dpaths[i]);
				if (!dgood[i] && r.status != SHCL_BAD_TYPE) fail("loose_long_decimal", dpaths[i]);
			}
			shcl_free(ld);
		}
		/* More leading zeros in an exponent than Python's int() takes (2026122317203569). */
		char ztext[5100];
		int zn = snprintf(ztext, sizeof ztext, "s: 1e%05000d\n", 1);
		shcl_doc *zd = shcl_parse_with(ztext, (size_t)zn, SHCL_LOOSE);
		shcl_read_i64 zr = shcl_read_int(zd, "s", 1);
		if (zr.status != SHCL_GOOD || zr.value != 10) fail("loose_long_decimal", "s");
		shcl_free(zd);
	}
	test_id("ddwzz", "loose_reads_a_quoted_thousands_number");
	/* Loose reads a quoted thousands number, exact grouping only. Bare stays
	   text at every level, Standard and Strict refuse it, and the writer keeps
	   a bare one bare, so a typed read is the same after a save
	   (2026101309122757). */
	{
		const char *ltext = "a: \"1,200\"\nb: \"$1,200\"\nc: \"1,200.50\"\nd: 1,200\ne: \"1, 200\"\nf: \"1,2,3\"\ng: '-12,345,678'\nh: \"9,007,199,254,740,993\"\ni: \"1,2000\"\nj: \"1234,567\"\nk: \"$ 1,200\"\nm: \".1,200\"\nn: \"1,200%\"\nl:\n\t- 80,443\n";
		shcl_doc *ll = shcl_parse_with(ltext, strlen(ltext), SHCL_LOOSE);
		const char *ipaths[] = { "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "m", "n", "l" };
		const int igood[] = { 1, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 0 };
		const int64_t iwant[] = { 1200, 1200, 1201, 0, 0, 0, -12345678, 9007199254740993LL, 0, 0, 0, 0, 12, 0 };
		for (size_t i = 0; i < 14; i++) {
			shcl_read_i64 r = shcl_read_int(ll, ipaths[i], 1);
			if (igood[i] && (r.status != SHCL_GOOD || r.value != iwant[i])) fail("loose_thousands", ipaths[i]);
			if (!igood[i] && r.status != SHCL_BAD_TYPE) fail("loose_thousands", ipaths[i]);
			if (!igood[i] && shcl_read_float(ll, ipaths[i], 1).status != SHCL_BAD_TYPE) fail("loose_thousands", ipaths[i]);
		}
		if (shcl_read_float(ll, "c", 1).value != 1200.5 || shcl_read_float(ll, "b", 1).value != 1200.0 || shcl_read_float(ll, "n", 1).value != 12.0) fail("loose_thousands", "float");
		if (shcl_read_float(ll, "d", 1).status != SHCL_BAD_TYPE) fail("loose_thousands", "d float");
		shcl_read_str lb = shcl_read_string(ll, "b", 1);
		if (lb.value.n != 6 || memcmp(lb.value.p, "$1,200", 6) != 0) fail("loose_thousands", "b string");
		shcl_strictness levels[] = { SHCL_STANDARD, SHCL_STRICT };
		for (size_t k = 0; k < 2; k++) {
			shcl_doc *ld = shcl_parse_with(ltext, strlen(ltext), levels[k]);
			const char *spaths[] = { "a", "b", "c", "d", "g", "h", "n" };
			for (size_t i = 0; i < 7; i++) {
				if (shcl_read_int(ld, spaths[i], 1).status != SHCL_BAD_TYPE) fail("loose_thousands", spaths[i]);
				if (shcl_read_float(ld, spaths[i], 1).status != SHCL_BAD_TYPE) fail("loose_thousands", spaths[i]);
			}
			shcl_read_str lc = shcl_read_string(ld, "c", 1);
			if (lc.value.n != 8 || memcmp(lc.value.p, "1,200.50", 8) != 0) fail("loose_thousands", "c string");
			shcl_free(ld);
		}
		/* The bare ones stay bare, so they read as text after a save too. */
		shcl_str lout = shcl_to_canonical(ll);
		if (!contains(lout.p, lout.n, "\nd: 1,200\n") || !contains(lout.p, lout.n, "\n\t- 80,443\n") || lout.n < 11 || memcmp(lout.p, "a: \"1,200\"\n", 11) != 0) fail("loose_thousands", "the canonical text");
		/* A setter's value is written bare, and reads as text before the save. */
		shcl_doc *ls = shcl_parse_with("", 0, SHCL_LOOSE);
		const char *tv[] = { "$1,000" };
		const size_t tl[] = { 6 };
		if (shcl_set_string(ls, "s", 1, "1,000", 5) != SHCL_SET_OK || shcl_set_string_array(ls, "t", 1, tv, tl, 1) != SHCL_SET_OK) fail("loose_thousands", "set");
		shcl_str sout = shcl_to_canonical(ls);
		if (sout.n < 9 || memcmp(sout.p, "s: 1,000\n", 9) != 0 || !contains(sout.p, sout.n, "t: [\"$1,000\"]\n")) fail("loose_thousands", "the setter's text");
		if (shcl_quoted(ls, "s", 1) || shcl_read_int(ls, "s", 1).status != SHCL_BAD_TYPE) fail("loose_thousands", "s reads as quoted");
		shcl_read_i64_arr ta = shcl_read_int_array(ls, "t", 1);
		if (ta.n != 1 || ta.values[0] != 1000) fail("loose_thousands", "t");
		/* Over a quoted value too, whatever its quote kind (2026101514324702). */
		const char *osrc = "a: \"x\"\nb: 'x'\nc: `x`\n";
		shcl_doc *lo = shcl_parse_with(osrc, strlen(osrc), SHCL_LOOSE);
		const char *opaths[] = { "a", "b", "c" };
		const char *ovals[] = { "1,200", "$1,200", "1,200.50" };
		for (size_t i = 0; i < 3; i++) {
			if (shcl_set_string(lo, opaths[i], 1, ovals[i], strlen(ovals[i])) != SHCL_SET_OK) fail("loose_thousands", opaths[i]);
			if (shcl_quoted(lo, opaths[i], 1) || shcl_read_int(lo, opaths[i], 1).status != SHCL_BAD_TYPE) fail("loose_thousands", opaths[i]);
		}
		shcl_str oout = shcl_to_canonical(lo);
		const char *owant = "a: 1,200\nb: $1,200\nc: 1,200.50\n";
		if (!stamped_is(oout, owant)) fail("loose_thousands", "the overwritten text");
		/* A merge puts a stacked list in brackets, which quote its items. */
		const char *msrc = "l:\n\t- 1,200\n";
		shcl_doc *lm = shcl_parse_with(msrc, strlen(msrc), SHCL_LOOSE);
		if (shcl_read_int_array(lm, "l", 1).status != SHCL_BAD_TYPE) fail("loose_thousands", "l before");
		shcl_doc *lz = shcl_parse("z: 1\n", 5);
		shcl_merge(lm, lz);
		shcl_free(lz);
		shcl_str mout = shcl_to_canonical(lm);
		if (mout.n < 13 || memcmp(mout.p, "l: [\"1,200\"]\n", 13) != 0) fail("loose_thousands", "the merged text");
		shcl_read_i64_arr la = shcl_read_int_array(lm, "l", 1);
		if (la.n != 1 || la.values[0] != 1200) fail("loose_thousands", "l merged");
		shcl_doc *ldocs[] = { ll, ls, lo, lm };
		const char *cpaths[] = { "a", "b", "c", "d", "e", "g", "h", "k", "n", "l", "s", "t" };
		for (size_t k = 0; k < 4; k++) {
			shcl_str out = shcl_to_canonical(ldocs[k]);
			shcl_doc *back = shcl_parse_with(out.p, out.n, SHCL_LOOSE);
			for (size_t i = 0; i < 12; i++) {
				shcl_read_i64 x = shcl_read_int(ldocs[k], cpaths[i], 1), y = shcl_read_int(back, cpaths[i], 1);
				if (x.status != y.status || x.value != y.value) fail("loose_thousands", cpaths[i]);
				shcl_read_i64_arr xa = shcl_read_int_array(ldocs[k], cpaths[i], 1), ya = shcl_read_int_array(back, cpaths[i], 1);
				if (xa.status != ya.status || xa.n != ya.n || (xa.n && memcmp(xa.values, ya.values, xa.n * sizeof(int64_t)) != 0)) fail("loose_thousands", cpaths[i]);
				if (shcl_quoted(ldocs[k], cpaths[i], 1) != shcl_quoted(back, cpaths[i], 1)) fail("loose_thousands", cpaths[i]);
			}
			shcl_free(back);
		}
		shcl_free(lm);
		shcl_free(lo);
		shcl_free(ls);
		shcl_free(ll);
	}
	test_id("ddxen", "loose_reads_a_quoted_thousands_number_with_a_trailing_dot");
	/* A trailing `.` is fine on a quoted thousands number, as on a plain one.
	   A leading one is not, and a bare one stays bare (2026101318521195). */
	{
		const char *dtext = "a: \"1,200.\"\nb: \"$1,200.\"\nc: \"1,200.%\"\nd: 1,200.\ne: \".1,200\"\nf: \"1,200 .\"\ng: \"1,200..\"\nh: '-1,200.'\nl:\n\t- 9,000.\n";
		shcl_doc *dl = shcl_parse_with(dtext, strlen(dtext), SHCL_LOOSE);
		const char *ipaths[] = { "a", "b", "c", "d", "e", "f", "g", "h" };
		const int igood[] = { 1, 1, 1, 0, 0, 0, 0, 1 };
		const int64_t iwant[] = { 1200, 1200, 12, 0, 0, 0, 0, -1200 };
		for (size_t i = 0; i < 8; i++) {
			shcl_read_i64 r = shcl_read_int(dl, ipaths[i], 1);
			shcl_read_f64 f = shcl_read_float(dl, ipaths[i], 1);
			if (igood[i] && (r.status != SHCL_GOOD || r.value != iwant[i] || f.status != SHCL_GOOD)) fail("thousands_dot", ipaths[i]);
			if (!igood[i] && (r.status != SHCL_BAD_TYPE || f.status != SHCL_BAD_TYPE)) fail("thousands_dot", ipaths[i]);
		}
		if (shcl_read_float(dl, "a", 1).value != 1200.0 || shcl_read_float(dl, "c", 1).value != 12.0) fail("thousands_dot", "float");
		shcl_read_str da = shcl_read_string(dl, "a", 1);
		if (da.value.n != 6 || memcmp(da.value.p, "1,200.", 6) != 0) fail("thousands_dot", "a string");
		if (shcl_read_int_array(dl, "l", 1).status != SHCL_BAD_TYPE) fail("thousands_dot", "l");
		shcl_strictness levels[] = { SHCL_STANDARD, SHCL_STRICT };
		for (size_t k = 0; k < 2; k++) {
			shcl_doc *dd = shcl_parse_with(dtext, strlen(dtext), levels[k]);
			const char *spaths[] = { "a", "b", "c", "d", "h" };
			for (size_t i = 0; i < 5; i++) {
				if (shcl_read_int(dd, spaths[i], 1).status != SHCL_BAD_TYPE) fail("thousands_dot", spaths[i]);
				if (shcl_read_float(dd, spaths[i], 1).status != SHCL_BAD_TYPE) fail("thousands_dot", spaths[i]);
			}
			shcl_free(dd);
		}
		shcl_str dout = shcl_to_canonical(dl);
		if (!contains(dout.p, dout.n, "\nd: 1,200.\n") || !contains(dout.p, dout.n, "\n\t- 9,000.\n") || !contains(dout.p, dout.n, "\ne: \".1,200\"\n")) fail("thousands_dot", "the canonical text");
		shcl_doc *ds = shcl_parse_with("", 0, SHCL_LOOSE);
		if (shcl_set_string(ds, "s", 1, "1,000.", 6) != SHCL_SET_OK) fail("thousands_dot", "set");
		shcl_str sout = shcl_to_canonical(ds);
		if (sout.n < 10 || memcmp(sout.p, "s: 1,000.\n", 10) != 0) fail("thousands_dot", "the setter's text");
		if (shcl_read_int(ds, "s", 1).status != SHCL_BAD_TYPE) fail("thousands_dot", "s");
		shcl_doc *dm = shcl_parse_with(dtext, strlen(dtext), SHCL_LOOSE);
		shcl_doc *dz = shcl_parse("z: 1\n", 5);
		shcl_merge(dm, dz);
		shcl_free(dz);
		shcl_str mout = shcl_to_canonical(dm);
		if (!contains(mout.p, mout.n, "\nl: [\"9,000.\"]\n")) fail("thousands_dot", "the merged text");
		shcl_read_i64_arr dla = shcl_read_int_array(dm, "l", 1);
		if (dla.n != 1 || dla.values[0] != 9000) fail("thousands_dot", "l merged");
		shcl_doc *ddocs[] = { dl, ds, dm };
		const char *cpaths[] = { "a", "b", "c", "d", "e", "f", "g", "h", "l", "s" };
		for (size_t k = 0; k < 3; k++) {
			shcl_str out = shcl_to_canonical(ddocs[k]);
			shcl_doc *back = shcl_parse_with(out.p, out.n, SHCL_LOOSE);
			for (size_t i = 0; i < 10; i++) {
				shcl_read_i64 x = shcl_read_int(ddocs[k], cpaths[i], 1), y = shcl_read_int(back, cpaths[i], 1);
				if (x.status != y.status || x.value != y.value) fail("thousands_dot", cpaths[i]);
				shcl_read_f64 xf = shcl_read_float(ddocs[k], cpaths[i], 1), yf = shcl_read_float(back, cpaths[i], 1);
				if (xf.status != yf.status || memcmp(&xf.value, &yf.value, sizeof xf.value) != 0) fail("thousands_dot", cpaths[i]);
				shcl_read_i64_arr xa = shcl_read_int_array(ddocs[k], cpaths[i], 1), ya = shcl_read_int_array(back, cpaths[i], 1);
				if (xa.status != ya.status || xa.n != ya.n || (xa.n && memcmp(xa.values, ya.values, xa.n * sizeof(int64_t)) != 0)) fail("thousands_dot", cpaths[i]);
			}
			shcl_free(back);
		}
		shcl_free(dm);
		shcl_free(ds);
		shcl_free(dl);
	}
	/* The 6 tests below built a list with a field under it, which no load,
	   edit or merge builds now: the field line is kept and binds nothing
	   (E001, 2026102307143752). a_field_under_items_stays_kept pins what each
	   case does now. */
#if 0
	test_id("ddmbk", "a_list_no_text_loads_back_refuses_to_save");
	/* A list with a field under it (E001) after an empty binding of its name
	   that has fields: no text loads it back, since a reload joins the list's
	   header to that binding and drops its items (E008). The load is left as
	   it is; a save that would write it refuses (2026100511210900). An edit
	   and a merge can each leave one. Same fixture in every runner. */
	{
		const char *lsrc = "x: v\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n";
		shcl_doc *ld = shcl_parse_keep_lines(lsrc, strlen(lsrc), SHCL_STANDARD);
		if (shcl_lost_count(ld) != 0) fail("list_no_text", "the load lost a line");
		if (shcl_set_empty(ld, "x(v)", 4) != SHCL_SET_OK) fail("list_no_text", "set empty refused");
		shcl_str lt = shcl_to_canonical(ld);
		if (!str_is(lt, "x:\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n")) fail("list_no_text", "canonical");
		shcl_doc *lb = shcl_parse(lt.p, lt.n);
		if (shcl_lost_count(lb) != 2) fail("list_no_text", "the reload drops both items");
		shcl_free(lb);
		if (shcl_lost_count(ld) != 2) fail("list_no_text", "lost");
		int kept = 1;
		(void)text_kept(ld, &kept);
		if (kept) fail("list_no_text", "the source was canonical, and still no lines are kept");
		char ldir[256], lfile[288];
		snprintf(ldir, sizeof ldir, "%s/shcl-listsave-%ld", tmp_root(), (long)getpid());
#ifdef _WIN32
		if (_mkdir(ldir) != 0) fail("list_no_text", "mkdir failed");
#else
		if (mkdir(ldir, 0700) != 0) fail("list_no_text", "mkdir failed");
#endif
		snprintf(lfile, sizeof lfile, "%s/t.shcl", ldir);
		put_file(lfile, lsrc);
		if (shcl_save_file(ld, lfile, NULL) != SHCL_SAVE_REFUSED) fail("list_no_text", "save went through");
		int lk = 0;
		if (shcl_save_file_keep_lines(ld, lfile, &lk, NULL) != SHCL_SAVE_REFUSED) fail("list_no_text", "the keep save went through");
		if (!file_is(lfile, lsrc)) fail("list_no_text", "file changed");
		if (shcl_save_file_lossy(ld, lfile, NULL) != SHCL_SAVE_OK) fail("list_no_text", "lossy save failed");
		remove(lfile); rmdir(ldir);
		shcl_free(ld);
		/* The same through a merge: the list arrives over an empty binding. */
		shcl_doc *lm = shcl_parse("x:\n\tf: 1\n", 9);
		shcl_doc *lo = shcl_parse("x:\n\t- a\n\t- b\n\tg: 2\n", 19);
		shcl_merge(lm, lo);
		if (shcl_lost_count(lm) != 2) fail("list_no_text", "merge");
		shcl_free(lo); shcl_free(lm);
		/* An empty binding with no fields takes the list in, so nothing is
		   lost, and a list with no field under it goes in brackets. */
		const char *ok_src[] = {"x: v\nx:\n\t- a\n\tg: 2\n", "x: v\n\tf: 1\nx:\n\t- a\n\t- b\n"};
		for (size_t i = 0; i < 2; i++) {
			shcl_doc *od = shcl_parse(ok_src[i], strlen(ok_src[i]));
			if (shcl_set_empty(od, "x(v)", 4) != SHCL_SET_OK || shcl_lost_count(od) != 0) fail("list_no_text", ok_src[i]);
			shcl_free(od);
		}
	}
	test_id("ddmbm", "a_list_joining_an_emptied_field_keeps_its_fields_found");
	/* A setter that empties a field joins the stacked list after it, fields
	   and all, as a reload would. A read made before the write has the lookup
	   built, and the fields that moved still have to be found through it. */
	{
		static const struct { const char *src, *path, *field, *want; } jc[] = {
			{"b: x\nb:\n\t- 3\n\tk: 1\n", "b(0)", "b.k", "1"},
			{"b: x\nb: y z\n\t- 3\n\tk: 1\n", "b(0)", "b.k", "1"},
			{"x: v\nx:\n\t- a\n\tg: 2\n", "x(v)", "x.g", "2"},
		};
		for (size_t i = 0; i < sizeof jc / sizeof jc[0]; i++) {
			shcl_doc *jd = shcl_parse(jc[i].src, strlen(jc[i].src));
			if (shcl_read_string(jd, jc[i].field, strlen(jc[i].field)).status != SHCL_GOOD) fail("list_join_found", jc[i].src);
			if (shcl_set_empty(jd, jc[i].path, strlen(jc[i].path)) != SHCL_SET_OK) fail("list_join_found", jc[i].src);
			shcl_str jt = shcl_to_canonical(jd);
			shcl_doc *jb = shcl_parse(jt.p, jt.n);
			shcl_doc *both[2] = {jb, jd};
			for (int k = 0; k < 2; k++) {
				shcl_read_str jr = shcl_read_string(both[k], jc[i].field, strlen(jc[i].field));
				if (jr.status != SHCL_GOOD || !str_is(jr.value, jc[i].want)) fail("list_join_found", k ? "live" : "reload");
			}
			if (!same_paths(jd, jb)) fail("list_join_found", "paths");
			shcl_free(jb); shcl_free(jd);
		}
	}
	test_id("ddmbn", "a_list_the_source_loads_back_keeps_its_lines");
	/* A load can build that list too, under a kept array line (E028). The
	   canonical text writes the line as a comment and cannot load the list
	   back, so that save refuses. The source text does, so with no edits the
	   save that keeps lines writes it as it was. */
	{
		const char *ksrc = "c:\n\ts: 1\nc: [1]\n\tb(*): 1\n\t- 3\n\ta: 2\n";
		shcl_doc *kd = shcl_parse_keep_lines(ksrc, strlen(ksrc), SHCL_STANDARD);
		if (shcl_lost_count(kd) != 2) fail("list_source", "the wildcard line and the item");
		int kept = 0;
		shcl_str kt = text_kept(kd, &kept);
		if (!kept || !str_is(kt, ksrc)) fail("list_source", "keep");
		char kdir[256], kfile[288];
		snprintf(kdir, sizeof kdir, "%s/shcl-listsrc-%ld", tmp_root(), (long)getpid());
#ifdef _WIN32
		if (_mkdir(kdir) != 0) fail("list_source", "mkdir failed");
#else
		if (mkdir(kdir, 0700) != 0) fail("list_source", "mkdir failed");
#endif
		snprintf(kfile, sizeof kfile, "%s/t.shcl", kdir);
		put_file(kfile, ksrc);
		if (shcl_save_file(kd, kfile, NULL) != SHCL_SAVE_REFUSED) fail("list_source", "save went through");
		int kk = 0;
		if (shcl_save_file_keep_lines(kd, kfile, &kk, NULL) != SHCL_SAVE_OK || !kk) fail("list_source", "the keep save kept no lines");
		if (!file_is(kfile, ksrc)) fail("list_source", "file changed");
		remove(kfile); rmdir(kdir);
		shcl_free(kd);
	}
	test_id("ddmbp", "a_merged_list_joins_an_empty_field_past_a_comment");
	/* A merge adds a list with a field under it as a new instance after an
	   empty binding of its name. A comment or kept line left after the
	   binding held the join off, though a reload joins the two
	   (2026100520243961). */
	{
		static const char *mbase[] = {
			"p:\n\ts:\n\t# c\n",
			"p:\n\ts:\n\tk: [1\n",
			"p:\n\ts:\n\t# c\n\t\t# d\n",
			"p:\n\ts:\n\t# c\n\tt: 2\n",
		};
		const char *mover = "p:\n\ts:\n\t\t- 0\n\t\tc: 1\n";
		for (size_t i = 0; i < sizeof mbase / sizeof mbase[0]; i++) {
			shcl_doc *md = shcl_parse(mbase[i], strlen(mbase[i]));
			shcl_doc *mo = shcl_parse(mover, strlen(mover));
			shcl_merge(md, mo);
			shcl_free(mo);
			shcl_str mt = shcl_to_canonical(md);
			shcl_doc *mb = shcl_parse(mt.p, mt.n);
			shcl_str mbt = shcl_to_canonical(mb);
			if (mbt.n != mt.n || memcmp(mbt.p, mt.p, mt.n) != 0) fail("merged_list_join", mbase[i]);
			if (!same_paths(md, mb)) fail("merged_list_join", "paths");
			shcl_doc *both[2] = {md, mb};
			for (int k = 0; k < 2; k++) {
				shcl_read_str mr = shcl_read_string(both[k], "p.s.c", 5);
				if (mr.status != SHCL_GOOD || !str_is(mr.value, "1")) fail("merged_list_join", "p.s.c");
			}
			if (shcl_count(md, "p.s", 3) != 1) fail("merged_list_join", "instances");
			shcl_free(mb); shcl_free(md);
		}
	}
	test_id("ddqs0", "a_joined_list_files_the_bindings_lines_like_a_reload");
	/* A list that joins an empty binding brings its fields, and the binding's
	   own kept line inside its block is written after them. A merge left it
	   filed inside the block, so a remove of the last field wrote it before
	   the kept line among the items, and a reload after it
	   (2026100914525821). */
	{
		static const char *jbase[] = {"srv:\n\t[\n", "srv:\n\tx: 1\n\t[\n"};
		const char *jover = "srv:\n\t- 1\n\t*\n\tb: 1\n";
		for (size_t i = 0; i < 2; i++) {
			shcl_doc *jd = shcl_parse(jbase[i], strlen(jbase[i]));
			shcl_doc *jo = shcl_parse(jover, strlen(jover));
			shcl_merge(jd, jo);
			shcl_free(jo);
			if (i == 0 && !str_is(shcl_to_canonical(jd), "srv:\n\t- 1\n\t*\n\tb: 1\n\t[\n")) fail("joined_list", "merged");
			/* The write side's join, when a remove empties the binding. */
			if (i == 1 && shcl_remove(jd, "srv.x", 5) != 1) fail("joined_list", "remove srv.x");
			shcl_str jt = shcl_to_canonical(jd);
			shcl_doc *jb = shcl_parse(jt.p, jt.n);
			if (shcl_remove(jd, "srv.b", 5) != 1 || shcl_remove(jb, "srv.b", 5) != 1) fail("joined_list", "remove srv.b");
			shcl_str jdt = shcl_to_canonical(jd);
			if (i == 0 && !str_is(jdt, "srv:\n\t- 1\n\t*\n\t[\n")) fail("joined_list", "removed");
			shcl_str jbt = shcl_to_canonical(jb);
			if (jbt.n != jdt.n || memcmp(jbt.p, jdt.p, jdt.n) != 0) fail("joined_list", jbase[i]);
			shcl_free(jb); shcl_free(jd);
		}
	}
	test_id("ddmbq", "a_remove_settles_a_list_after_an_empty_field");
	/* The remove twin: the merge without the gap builds the list no text loads
	   back, after a binding with a field. A remove that takes that field joins
	   the list, and one that takes the list's field puts it in brackets, as a
	   reload reads each. */
	{
		static const struct { const char *path, *want; } rc[] = {
			{"p.s.x", "p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"},
			{"p.s.c", "p:\n\ts:\n\t\tx: 1\n\ts: [0]\n"},
		};
		for (size_t i = 0; i < sizeof rc / sizeof rc[0]; i++) {
			shcl_doc *rd = shcl_parse("p:\n\ts:\n\t\tx: 1\n", 14);
			shcl_doc *ro = shcl_parse("p:\n\ts:\n\t\t- 0\n\t\tc: 1\n", 20);
			shcl_merge(rd, ro);
			shcl_free(ro);
			if (shcl_lost_count(rd) == 0) fail("remove_list_join", "the list no text loads back");
			if (shcl_remove(rd, rc[i].path, strlen(rc[i].path)) != 1) fail("remove_list_join", "remove missed");
			shcl_str rt = shcl_to_canonical(rd);
			if (!str_is(rt, rc[i].want)) fail("remove_list_join", rc[i].path);
			shcl_doc *rb = shcl_parse(rt.p, rt.n);
			shcl_str rbt = shcl_to_canonical(rb);
			if (rbt.n != rt.n || memcmp(rbt.p, rt.p, rt.n) != 0 || !same_paths(rd, rb)) fail("remove_list_join", "reload differs");
			if (shcl_lost_count(rd) != 0) fail("remove_list_join", "lost");
			shcl_free(rb); shcl_free(rd);
		}
	}
#endif
	test_id("deava", "a_field_under_items_stays_kept");
	/* A field line under stacked items is kept and binds nothing (E001), and
	   so is an item after a field line (E008). Where an edit or a merge leaves
	   one that a reload would bind, it is written as a comment. Same fixture
	   in every runner. */
	{
		const char *fsrc = "a:\n\t- x\n\tb: 1\n\t- y\nc:\n\td: 1\n\t- z\n\te: 2\n";
		shcl_doc *fd = shcl_parse(fsrc, strlen(fsrc));
		if (shcl_diag_count(fd) != 2 || shcl_diag_line(fd, 0) != 3 || strcmp(shcl_diag_code(fd, 0), "E001") != 0
			|| shcl_diag_line(fd, 1) != 7 || strcmp(shcl_diag_code(fd, 1), "E008") != 0) fail("field_under_items", "diagnostics");
		shcl_read_str_arr fa = shcl_read_string_array(fd, "a", 1);
		if (fa.status != SHCL_GOOD || fa.n != 2 || !str_is(fa.values[0], "x") || !str_is(fa.values[1], "y")) fail("field_under_items", "a");
		if (shcl_read_string(fd, "a.b", 3).status == SHCL_GOOD) fail("field_under_items", "a.b binds");
		shcl_str *fk;
		if (shcl_children(fd, "c", 1, &fk) != 2 || !str_is(fk[0], "d") || !str_is(fk[1], "e")) fail("field_under_items", "c children");
		struct { const char *src, *want; int step; } fc[] = {
			{"a:\n\t- x\n\tb: 1\n\t- y\nc:\n\td: 1\n\t- z\n\te: 2\n", "a:\n\t- x\n\tb: 1\n\t- y\nc:\n\td: 1\n\t- z\n\te: 2\n", 0},
			/* A list after an empty binding of its name goes in brackets, so
			   the field line kept after its items is written as a comment. */
			{"x: v\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n", "x:\n\tf: 1\nx: [a, b]\n\t# g: 2\n", 1},
			{"p:\n\ts:\n\t\tx: 1\n", "p:\n\ts:\n\t\tx: 1\n\ts: [0]\n\t\t# c: 1\n", 2},
			/* A setter that replaces the list moves the kept line above it. */
			{"a:\n\t- x\n\tb: 1\n\t- y\nd: 1\n", "# b: 1\na:\n\t- p\n\t- q\nd: 1\n", 3},
			/* A remove of the field before it leaves the item where it would
			   join. */
			{"a:\n\tb: 1\n\t- x\n\tc: 2\n", "a:\n\t# - x\n\tc: 2\n", 4},
			{"a:\n\tb: 1\n\t- x\n\tc: 2\n", "a:\n\t# - x\n", 5},
			/* A line refused for its value still holds its level open under
			   items, for what is kept under it. A line that would bind through
			   it is E001. */
			{"a:\n\tb: x, , y\n\t\tno colon here\na: 1, , 2\n  - 0\n", "a: 1, , 2\na:\n\t- 0\n\tb: x, , y\n\t\tno colon here\n", 0},
			{"a:\n\t- 0\n\tb: x, , y\n\t\tc: 1\n\t\t- 2\n", "a:\n\t- 0\n\tb: x, , y\n\t\tc: 1\n\t\t- 2\n", 0},
			/* Once a merge brackets the list, such a line is a comment, at
			   most one level past the comment before it. */
			{"a:\n\t- 0\n\tb: x, , y\n\t\tc: p, , q\n\t# note\n\t\t\td: 1\n", "a: [0]\n\tb: x, , y\n\t\tc: p, , q\n\t# note\n\t\t# d: 1\nz: 1\n", 6},
		};
		for (size_t k = 0; k < sizeof fc / sizeof fc[0]; k++) {
			shcl_doc *cd = shcl_parse(fc[k].src, strlen(fc[k].src));
			int ok = 1;
			if (fc[k].step == 1) ok = shcl_set_empty(cd, "x(v)", 4) == SHCL_SET_OK;
			if (fc[k].step == 6) {
				shcl_doc *lo = shcl_parse("z: 1\n", 5);
				shcl_merge(cd, lo);
				shcl_free(lo);
			}
			if (fc[k].step == 2) {
				const char *ly = "p:\n\ts:\n\t\t- 0\n\t\tc: 1\n";
				shcl_doc *lo = shcl_parse(ly, strlen(ly));
				shcl_merge(cd, lo);
				shcl_free(lo);
			}
			if (fc[k].step == 3) {
				const char *pq[] = {"p", "q"}; size_t pql[] = {1, 1};
				ok = shcl_set_string_array(cd, "a", 1, pq, pql, 2) == SHCL_SET_OK;
			}
			if (fc[k].step == 4 || fc[k].step == 5) ok = shcl_remove(cd, "a.b", 3) == 1;
			if (fc[k].step == 5) ok = ok && shcl_remove(cd, "a.c", 3) == 1;
			if (!ok) fail("field_under_items", "an edit refused");
			shcl_str ct = shcl_to_canonical(cd);
			if (!stamped_is(ct, fc[k].want)) { fail("field_under_items", fc[k].want); fprintf(stderr, "  got %.*s\n", (int)ct.n, ct.p); }
			shcl_doc *cb = shcl_parse(ct.p, ct.n);
			shcl_str cbt = shcl_to_canonical(cb);
			if (cbt.n != ct.n || memcmp(cbt.p, ct.p, ct.n) != 0 || !same_paths(cd, cb)) fail("field_under_items", "reload differs");
			if (shcl_lost_count(cd) != 0 || shcl_lost_count(cb) != 0) fail("field_under_items", "lost");
			shcl_free(cb); shcl_free(cd);
		}
		shcl_free(fd);
		const char *hsrc = "a:\n\t- 0\n\tb: x, , y\n\t\tc: 1\n\t\t- 2\n";
		shcl_doc *hd = shcl_parse(hsrc, strlen(hsrc));
		if (shcl_diag_count(hd) != 3 || shcl_diag_line(hd, 0) != 3 || strcmp(shcl_diag_code(hd, 0), "E026") != 0
			|| shcl_diag_line(hd, 1) != 4 || strcmp(shcl_diag_code(hd, 1), "E001") != 0
			|| shcl_diag_line(hd, 2) != 5 || strcmp(shcl_diag_code(hd, 2), "E001") != 0) fail("field_under_items", "held open diagnostics");
		shcl_read_str_arr ha = shcl_read_string_array(hd, "a", 1);
		if (ha.status != SHCL_GOOD || ha.n != 1 || !str_is(ha.values[0], "0")) fail("field_under_items", "held open a");
		shcl_free(hd);
	}
	test_id("decb5", "an_index_onto_a_list_takes_no_field");
	/* An index can select a list, and a dotted line through it does what the
	   same field on the line under `srv(0):` does: an array line is kept for
	   the field (E028), and a field after stacked items is kept (E001). So no
	   load or merge builds a list with a field under it. Same fixture in
	   every runner. */
	{
		const char *isrc = "srv: [a]\nsrv(0).tls: on\n";
		shcl_doc *id = shcl_parse(isrc, strlen(isrc));
		if (shcl_diag_count(id) != 1 || shcl_diag_line(id, 0) != 1 || strcmp(shcl_diag_code(id, 0), "E028") != 0) fail("index_onto_list", "diagnostics");
		shcl_read_str it = shcl_read_string(id, "srv.tls", 7);
		if (it.status != SHCL_GOOD || !str_is(it.value, "on")) fail("index_onto_list", "srv.tls");
		shcl_free(id);
		const char *nsrc = "srv: [a]\nsrv(0):\n\ttls: on\n";
		id = shcl_parse(nsrc, strlen(nsrc));
		if (shcl_diag_count(id) != 1 || shcl_diag_line(id, 0) != 1 || strcmp(shcl_diag_code(id, 0), "E028") != 0) fail("index_onto_list", "nested diagnostics");
		shcl_free(id);
		const char *ssrc = "srv:\n\t- a\nsrv(0).tls: on\n";
		id = shcl_parse(ssrc, strlen(ssrc));
		if (shcl_diag_count(id) != 1 || shcl_diag_line(id, 0) != 3 || strcmp(shcl_diag_code(id, 0), "E001") != 0) fail("index_onto_list", "stacked diagnostics");
		shcl_read_str_arr ia = shcl_read_string_array(id, "srv", 3);
		if (ia.status != SHCL_GOOD || ia.n != 1 || !str_is(ia.values[0], "a")) fail("index_onto_list", "srv");
		if (shcl_read_string(id, "srv.tls", 7).status == SHCL_GOOD) fail("index_onto_list", "srv.tls binds");
		shcl_free(id);
		/* The last two are the 2M merge fuzz's case: the layer brought the
		   list and the field. */
		struct { const char *src, *want; int merge; } ic[] = {
			{"srv: [a]\nsrv(0).tls: on\n", "srv: [a]\n\ttls: on\n", 0},
			/* The emitter walks the index now, so the line stays as written,
			   where a reload keeps it again (2026102821334970,
			   an_index_with_no_instance_stays_kept). */
			// {"srv:\n\t- a\nsrv(0).tls: on\n", "srv:\n\t- a\n# srv(0).tls: on\n", 0},
			{"srv: [a]\nsrv(0).tls: on\n", "m: 1\nsrv: [a]\n\ttls: on\n", 1},
			{"srv:\n\t- a\nsrv(0).tls: on\n", "m: 1\nsrv: [a]\n# srv(0).tls: on\n", 1},
		};
		for (size_t k = 0; k < sizeof ic / sizeof ic[0]; k++) {
			shcl_doc *cd;
			if (ic[k].merge) {
				cd = shcl_parse("m: 1\n", 5);
				shcl_doc *lo = shcl_parse(ic[k].src, strlen(ic[k].src));
				shcl_merge(cd, lo);
				shcl_free(lo);
			} else {
				cd = shcl_parse(ic[k].src, strlen(ic[k].src));
			}
			shcl_str ct = shcl_to_canonical(cd);
			if (!stamped_is(ct, ic[k].want)) { fail("index_onto_list", ic[k].want); fprintf(stderr, "  got %.*s\n", (int)ct.n, ct.p); }
			shcl_doc *cb = shcl_parse(ct.p, ct.n);
			shcl_str cbt = shcl_to_canonical(cb);
			if (cbt.n != ct.n || memcmp(cbt.p, ct.p, ct.n) != 0 || !same_paths(cd, cb)) fail("index_onto_list", "reload differs");
			if (shcl_lost_count(cd) != 0 || shcl_lost_count(cb) != 0) fail("index_onto_list", "lost");
			shcl_free(cb); shcl_free(cd);
		}
	}
	test_id("deky2", "an_index_with_no_instance_stays_kept");
	/* An index that selects no instance bound before it is kept (E003): the
	   line binds nothing, opens none of its path's fields, and nothing is
	   lost. Where a merge or an edit puts an instance above it, it is written
	   as a comment. One that opens a raw block is dropped with it. Same
	   fixture in every runner. */
	{
		const char *nsrc = "a: 1\na(5).b: 2  # c\nx.a(0).b: 1\nh: \"open\n\tb(0).c: 1\na(3).d: [1, 2]\nz: 1\n";
		shcl_doc *nd = shcl_parse(nsrc, strlen(nsrc));
		static const struct { size_t line; const char *code; } want[] = {{2, "E003"}, {3, "E003"}, {4, "E017"}, {5, "E003"}, {6, "E003"}};
		int same = shcl_diag_count(nd) == 5;
		for (size_t k = 0; same && k < 5; k++) same = shcl_diag_line(nd, k) == want[k].line && strcmp(shcl_diag_code(nd, k), want[k].code) == 0;
		if (!same) fail("index_no_instance", "diagnostics");
		shcl_str *np;
		size_t npaths = shcl_paths(nd, &np);
		if (shcl_lost_count(nd) != 0 || npaths != 2 || !str_is(np[0], "a") || !str_is(np[1], "z")) fail("index_no_instance", "lost or paths");
		shcl_free(nd);
		const char *rsrc = "a: 1\na(5).b: ```\n\tbody: 1\n```\nz: 1\n";
		nd = shcl_parse(rsrc, strlen(rsrc));
		if (shcl_diag_count(nd) != 1 || shcl_diag_line(nd, 0) != 2 || strcmp(shcl_diag_code(nd, 0), "E003") != 0 || shcl_lost_count(nd) != 1) fail("index_no_instance", "raw");
		shcl_free(nd);
		/* A dotted line onto stacked items through an index stays as written.
		   A merge brings the instance above it. An edit far above it gives the
		   index one, and the document settles, so the edit back leaves the
		   comment, as a save and a reload would have. */
		const char *esrc = "p:\n\tx: bar\n\t\ty: 1\nw: 1\np.x(foo).y(0).z: 1\nq: 1\n";
		struct { const char *src, *layer; int sets; const char *want; } nc[] = {
			{nsrc, NULL, 0, nsrc},
			{"srv:\n\t- a\nsrv(0).tls: on\n", NULL, 0, "srv:\n\t- a\nsrv(0).tls: on\n"},
			{"a: 1\na(1).b: 2\nz: 1\n", "a: 1\na: 2\n", 0, "a: 1\na: 2\n# a(1).b: 2\nz: 1\n"},
			{esrc, NULL, 1, "p:\n\tx: foo\n\t\ty: 1\nw: 1\n# p.x(foo).y(0).z: 1\nq: 1\n"},
			{esrc, NULL, 2, "p:\n\tx: bar\n\t\ty: 1\nw: 1\n# p.x(foo).y(0).z: 1\nq: 1\n"},
		};
		for (size_t k = 0; k < sizeof nc / sizeof nc[0]; k++) {
			shcl_doc *cd = shcl_parse(nc[k].src, strlen(nc[k].src));
			if (nc[k].layer) {
				shcl_doc *lo = shcl_parse(nc[k].layer, strlen(nc[k].layer));
				shcl_merge(cd, lo);
				shcl_free(lo);
			}
			if (nc[k].sets > 0 && shcl_set_string(cd, "p.x", 3, "foo", 3) != SHCL_SET_OK) fail("index_no_instance", "set");
			if (nc[k].sets > 1 && shcl_set_string(cd, "p.x", 3, "bar", 3) != SHCL_SET_OK) fail("index_no_instance", "set back");
			shcl_str ct = shcl_to_canonical(cd);
			if (!stamped_is(ct, nc[k].want)) { fail("index_no_instance", nc[k].want); fprintf(stderr, "  got %.*s\n", (int)ct.n, ct.p); }
			shcl_doc *cb = shcl_parse(ct.p, ct.n);
			shcl_str cbt = shcl_to_canonical(cb);
			if (cbt.n != ct.n || memcmp(cbt.p, ct.p, ct.n) != 0 || !same_paths(cd, cb)) fail("index_no_instance", "reload differs");
			if (shcl_lost_count(cb) != 0) fail("index_no_instance", "reload lost");
			shcl_free(cb); shcl_free(cd);
		}
	}
	test_id("detse", "a_set_that_folds_leaves_kept_lines");
	/* A set that makes a second instance with a value one already has folds
	   it into that one. The data is as it was, so the text is too: the kept
	   lines beside it stay, and only a comment written against it goes
	   along. The lines that ended the block went above the old instance,
	   where one read as a comment or bound (2026110312163204). A kept line
	   among a stacked list's items that names the list goes above it as the
	   noted comment on the first set, not the second (2026110312163205). An
	   instance set to an earlier one's value, and the two instances' fields
	   folding, where a kept line beside one stays beside it, after the block
	   it folded into. Same fixture in every runner. */
	{
		const char *once = "# a: [1, 2  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing ']' on the line\na: 1\n";
		struct { const char *src, *path, *want; } fc[] = {
			{"a:\n\tb: y\n\tc: 1\n\t- 1\n", "a.b(z)", NULL},
			{"a: v\n\tb: y\n\tc: 1\n\t- 1\n", "a.b(z)", NULL},
			{"a:\n\tb: y\n\tc: 1\n\tx(3).y: 1\n", "a.b(z)", NULL},
			{"a:\n\tb: y\n\tc: 1\n\t-\n", "a.b(z)", NULL},
			{"a:\n\tb: y\n\tc: 1\n\tq: [1\n", "a.b(z)", NULL},
			{"a:\n\tb: y\n\tq: [1\n\t# note\nz: 1\n", "a.b(z)", NULL},
			{"c: 1\nb: y\n\tq: 1\nd: 1\n- 1\n", "b(a)", NULL},
			{"a:\n\tb: y\n\t# note\n\tq: [1\n\t# against\n\tb: x\n\tz: 1\n", "a.b(x)", "a:\n\t# against\n\tb: y\n\t# note\n\tq: [1\n\tz: 1\n"},
			{"b: y\n\tk:\n\t\tm: 1\n\t\tq: [1\nb: x\n\tp: [2\n\tk:\n\t\tm: 1\n\t\t- 2\n", "b(x)", "b: y\n\tk:\n\t\tm: 1\n\t\tq: [1\n\t\t- 2\n\tp: [2\n"},
			{"a:\n\t- 1\n\ta: [1, 2\n\t- 2\n", "a", once},
			{once, "a", NULL},
		};
		for (size_t k = 0; k < sizeof fc / sizeof fc[0]; k++) {
			const char *want = fc[k].want ? fc[k].want : fc[k].src;
			int a = fc[k].path[0] == 'a' && fc[k].path[1] == '\0';
			const char *text = a ? "1" : "y";
			shcl_doc *cd = shcl_parse(fc[k].src, strlen(fc[k].src));
			if (shcl_set_literal(cd, fc[k].path, strlen(fc[k].path), text, 1) != SHCL_SET_OK) fail("set_folds", fc[k].src);
			shcl_str ct = shcl_to_canonical(cd);
			if (!stamped_is(ct, want)) { fail("set_folds", want); fprintf(stderr, "  got %.*s\n", (int)ct.n, ct.p); }
			shcl_doc *cb = shcl_parse(ct.p, ct.n);
			shcl_str cbt = shcl_to_canonical(cb);
			if (cbt.n != ct.n || memcmp(cbt.p, ct.p, ct.n) != 0 || !same_paths(cd, cb)) fail("set_folds", "reload differs");
			if (shcl_lost_count(cb) != 0) fail("set_folds", "reload lost");
			shcl_free(cb); shcl_free(cd);
		}
	}
	test_id("dekz4", "a_replaced_leaf_keeps_the_lines_kept_in_its_block");
	/* A line kept in a leaf's block stays in the merged block when the other
	   layer replaces the leaf, as it does when a setter changes the leaf in
	   place. It went to the root, above the field, where an item reloaded as
	   E007. Same fixture in every runner. */
	{
		struct { const char *src, *want, *code; } rc[] = {
			{"val: 1\n\ta: [1\nz: 2\n", "val: 1\n\ta: [1\n\ta: [1\nz: 2\n", "E019"},
			{"val: 1\n\t- e\nz: 2\n", "val: 1\n\t- e\n\t- e\nz: 2\n", "E011"},
		};
		for (size_t k = 0; k < sizeof rc / sizeof rc[0]; k++) {
			shcl_doc *cd = shcl_parse(rc[k].src, strlen(rc[k].src));
			shcl_doc *lo = shcl_parse(rc[k].src, strlen(rc[k].src));
			shcl_merge(cd, lo);
			shcl_free(lo);
			shcl_str ct = shcl_to_canonical(cd);
			if (!stamped_is(ct, rc[k].want)) { fail("replaced_leaf", rc[k].want); fprintf(stderr, "  got %.*s\n", (int)ct.n, ct.p); }
			shcl_doc *cb = shcl_parse(ct.p, ct.n);
			shcl_str cbt = shcl_to_canonical(cb);
			if (cbt.n != ct.n || memcmp(cbt.p, ct.p, ct.n) != 0 || shcl_lost_count(cb) != 0) fail("replaced_leaf", "reload differs or loses");
			if (shcl_diag_count(cb) != 2 || shcl_diag_line(cb, 0) != 2 || strcmp(shcl_diag_code(cb, 0), rc[k].code) != 0
				|| shcl_diag_line(cb, 1) != 3 || strcmp(shcl_diag_code(cb, 1), rc[k].code) != 0) fail("replaced_leaf", "reload diagnostics");
			shcl_free(cb); shcl_free(cd);
		}
	}
	test_id("ddmbr", "a_setter_keeps_fields_and_arrays_apart");
	/* A field with lines under it takes one plain value or none (E028), so a
	   setter puts no field under an array and no array over fields. Each used
	   to write text that reloads as E028. */
	{
		const char *asrc = "l: [a]\nc: 1\n\tk: 2\n";
		shcl_doc *ad = shcl_parse(asrc, strlen(asrc));
		if (shcl_set_int(ad, "l.c", 3, 1) == SHCL_SET_OK) fail("setter_apart", "a field under an array");
		const char *one[1] = {"1"}; size_t onel[1] = {1};
		if (shcl_set_literal(ad, "c", 1, "[1, 2]", 6) == SHCL_SET_OK || shcl_set_string_array(ad, "c", 1, one, onel, 1) == SHCL_SET_OK) fail("setter_apart", "an array over fields");
		if (!stamped_is(shcl_to_canonical(ad), asrc)) fail("setter_apart", "changed");
		shcl_free(ad);
		/* An array with nothing under it takes a new one, and a stacked list
		   written with '- ' stays stacked. */
		const char *asrc2 = "l: [a]\nz:\n\t- a\n\t- b\n";
		ad = shcl_parse(asrc2, strlen(asrc2));
		const char *bc[2] = {"b", "c"}; size_t bcl[2] = {1, 1};
		const char *x1[1] = {"x"}; size_t x1l[1] = {1};
		if (shcl_set_string_array(ad, "l", 1, bc, bcl, 2) != SHCL_SET_OK || shcl_set_string_array(ad, "z", 1, x1, x1l, 1) != SHCL_SET_OK) fail("setter_apart", "an array setter refused");
		if (!stamped_is(shcl_to_canonical(ad), "l: [b, c]\nz:\n\t- x\n")) fail("setter_apart", "stacked");
		shcl_free(ad);
	}
	test_id("dc474", "edits_and_merges_match_a_reload");
	edits_and_merges_match_a_reload();
	test_id("ddhg1", "a_remove_keeps_a_settled_line_below_it");
	/* The issue's steps, which the fuzz reached with the value syntax: the
	   setter comments out `a: [1` and makes `a` with the lines under it, and
	   the new `c` goes between the kept line and the settled one, so the
	   settled line sits below it. The remove leaves it there. The reload
	   reads a plain comment and takes it with the field. */
	{
		const char *st = "a: [1\n\t\t\": \n\t d-: 2\n\te: 3\n";
		shcl_doc *sl = shcl_parse(st, strlen(st));
		if (shcl_clear_comments(sl, "a.d", 3) != 0) fail("settled_below", "clear_comments took a line at a.d");
		if (shcl_set_empty(sl, "a.c", 3) != SHCL_SET_OK || shcl_set_raw(sl, "b.c", 3, "body", 4, "v0", 2) != SHCL_SET_OK) fail("settled_below", "a setter refused");
		shcl_str sc = shcl_to_canonical(sl);
		shcl_doc *sb = shcl_parse(sc.p, sc.n);
		if (shcl_remove(sl, "a.c", 3) != 1 || shcl_remove(sb, "a.c", 3) != 1) fail("settled_below", "a remove missed");
		SeqBuf sa = {0}, sr = {0};
		sc = shcl_to_canonical(sl); seq_put(&sa, sc.p, sc.n);
		sc = shcl_to_canonical(sb); seq_put(&sr, sc.p, sc.n);
		if (!strstr(sa.p, "\n\t\":\n\t# d-: 2\n\nb:\n")) fail("settled_below", "the document did not keep its settled line");
		if (!strstr(sr.p, "\n\t\":\n\nb:\n")) fail("settled_below", "the reload kept the comment");
		if (!reload_took_only_comments(sa.p, sa.n, sr.p, sr.n) || reload_took_only_comments(sr.p, sr.n, sa.p, sa.n))
			fail("settled_below", "reload_took_only_comments got it wrong");
		free(sa.p); free(sr.p);
		shcl_free(sl); shcl_free(sb);
	}
	test_id("df352", "a_remove_that_moves_a_misplaced_line_adds_no_error");
	/* The fuzz's base and edits from 2026110714552634: the remove leaves a
	   misplaced line below the kept field line after it, where a reload of the
	   text without the removed line files it, and the misplaced line under them
	   reloads as E018 where it was E012. Same fixture in every runner. */
	{
		const char *mb = "window:\n\topacity: 1.0\n    m_argin: 4\n\n\tcol\tmns: 160\n\trows: 48\nfont:\n\tface:\n\t\tsize: 12\n    bad:\t 1\n\t\tfamily: mono\n\thint:\n  ~ bad: 2\n\t\tfist: 1\n\t\tsecond: 2\\a:\n    b: 1\n  c: 2\n     d 3\n    h: 6\nz: 9\n";
		const char *mcut = "window:\n\topacity: 1.0\n    m_argin: 4\n\n\tcol\tmns: 160\n\trows: 48\nfont:\n\tface:\n\t\tsize: 12\n    bad:\t 1\n\t\tfamily: mono\n\thint:\n  ~ bad: 2\n\t\tsecond: 2\\a:\n    b: 1\n  c: 2\n     d 3\n    h: 6\nz: 9\n";
		const char *mwant = "font:\n\tface:\n\t\tsize: 12\n    bad:\t 1\n\t\tfamily: mono\n\t\t\tkid2: 3\n\thint:\n\t\tsecond: 2\\a:\n  ~ bad: 2\n    b: 1\n  c: 2\n     d 3\n    h: 6\nz: 9\n";
		shcl_doc *md = shcl_parse_keep_lines(mb, strlen(mb), SHCL_STANDARD);
		shcl_doc *mc = shcl_parse(mcut, strlen(mcut));
		if (shcl_remove(md, "font.hint.fist", 14) != 1) fail("misplaced_move", "remove font.hint.fist");
		shcl_str mx = shcl_to_canonical(md), my = shcl_to_canonical(mc);
		if (mx.n != my.n || memcmp(mx.p, my.p, mx.n) != 0) fail("misplaced_move", "the remove differs from a reload of the cut text");
		if (shcl_remove(md, "window", 6) != 1 || shcl_set_int(md, "font.face.family.kid2", 21, 3) != SHCL_SET_OK) fail("misplaced_move", "remove window or set kid2");
		int mk = 0;
		shcl_str mt = text_kept(md, &mk);
		if (!mk || !stamped_is(mt, mwant)) { fail("misplaced_move", mwant); fprintf(stderr, "  got %.*s\n", (int)mt.n, mt.p); }
		shcl_doc *mr = shcl_parse(mt.p, mt.n);
		shcl_doc *mo = shcl_parse(mb, strlen(mb));
		mx = shcl_to_canonical(mr);
		my = shcl_to_canonical(md);
		if (mx.n != my.n || memcmp(mx.p, my.p, mx.n) != 0) fail("misplaced_move", "reload differs");
		if (!no_new_errors(mr, mo)) fail("misplaced_move", "a new error");
		shcl_free(mo); shcl_free(mr); shcl_free(mc); shcl_free(md);
	}
	test_id("dd6xj", "compact_keeps_generation_faults");
	{
		/* shcl_generate drops the faults of an earlier call first, and it tells
		   them by a flag the compaction copy used to clear, so two calls and a
		   compaction left the third listing two (20260926 item 6). */
		const char *sch = "field: a.b\n\ttype: int\n\tmin: 1\n\tmax: 10\n\tdefault: 99\n";
		shcl_doc *s = shcl_parse(sch, strlen(sch));
		int ok = 0;
		(void)shcl_generate(s, 1, &ok);
		(void)shcl_generate(s, 1, &ok);
		size_t before = shcl_diag_count(s);
		shcl_compact(s);
		(void)shcl_generate(s, 1, &ok);
		if (before == 0 || shcl_diag_count(s) != before) fail("compact_keeps_generation_faults", "a generation fault outlived the next shcl_generate");
		shcl_free(s);
	}
	test_id("ddmcw", "bracket_selectors_are_the_old_spelling");
	/* A selector is written in parens. One in brackets is the old spelling: a
	   file line is E029 and kept, and a lookup, a setter or a schema path in
	   brackets is refused. A body starting with `#`, the old index, is refused
	   too. Same fixture in every runner. */
	{
		const char *ot = "srv: web\n\tport: 80\nsrv[web]:\n\thost: h\n";
		shcl_doc *od = shcl_parse(ot, strlen(ot));
		if (shcl_diag_count(od) != 1 || strcmp(shcl_diag_code(od, 0), "E029") != 0 || shcl_diag_line(od, 0) != 3) fail("bracket_selector", "diagnostics");
		if (shcl_lost_count(od) != 0) fail("bracket_selector", "lost");
		shcl_read_str oh = shcl_read_string(od, "srv(web).host", 13);
		if (oh.status != SHCL_GOOD || !str_is(oh.value, "h")) fail("bracket_selector", "srv(web).host");
		if (shcl_count(od, "srv", 3) != 1) fail("bracket_selector", "srv count");
		// Was NotFound until reads got BadPath (2026100717500001).
		// if (shcl_read_string(od, "srv[web].host", 13).status != SHCL_NOT_FOUND) fail("bracket_selector", "srv[web].host found");
		if (shcl_read_string(od, "srv[web].host", 13).status != SHCL_BAD_PATH) fail("bracket_selector", "srv[web].host not BadPath");
		if (shcl_count(od, "srv[web]", 8) != 0) fail("bracket_selector", "srv[web] count");
		if (shcl_check_set_path(od, "srv[web].x", 10) != SHCL_SET_BAD_PATH) fail("bracket_selector", "check_set_path srv[web].x");
		if (shcl_check_set_path(od, "srv(#0).x", 9) != SHCL_SET_BAD_PATH) fail("bracket_selector", "check_set_path srv(#0).x");
		if (shcl_check_set_path(od, "srv(0).x", 8) != SHCL_SET_OK) fail("bracket_selector", "check_set_path srv(0).x");
		if (shcl_set_int(od, "srv[web].x", 10, 1) == SHCL_SET_OK) fail("bracket_selector", "a setter took a path in brackets");
		if (shcl_set_int(od, "srv(web).x", 10, 1) != SHCL_SET_OK) fail("bracket_selector", "a setter refused srv(web).x");
		shcl_str oc = shcl_to_canonical(od);
		if (oc.n < 19 || memcmp(oc.p, "srv[web]:\nsrv: web\n", 19) != 0) fail("bracket_selector", "canonical");
		shcl_tokens otok; memset(&otok, 0, sizeof otok);
		shcl_tokenize(od, "a(x).b[y].c: 1", 14, ':', 0, SHCL_RULES_CURRENT, &otok);
		if (!otok.has_bracket_selector || otok.bracket_selector != 6) fail("bracket_selector", "bracket_selector not 6");
		shcl_tokenize(od, "a(x).b(y).c: 1", 14, ':', 0, SHCL_RULES_CURRENT, &otok);
		if (otok.has_bracket_selector) fail("bracket_selector", "bracket_selector set with none");
		shcl_free(od);
		const char *osch = "field: \"srv[*].port\"\n";
		shcl_doc *os = shcl_parse(osch, strlen(osch));
		shcl_doc *odoc = shcl_parse("srv: a\n", 7);
		shcl_validation *ov = shcl_validate(odoc, os);
		int named = 0;
		for (size_t i = 0; i < shcl_validation_count(ov); i++) {
			shcl_str m = shcl_validation_message(ov, i);
			if (!strcmp(shcl_validation_code(ov, i), "V093") && contains(m.p, m.n, "parens")) named = 1;
		}
		if (!named) fail("bracket_selector", "no V093 naming parens");
		shcl_validation_free(ov);
		shcl_free(odoc); shcl_free(os);
	}
	test_id("ddmcx", "init_refuses_a_child_of_an_array_parent");
	/* A parent whose default is an array has no selector a child line can use,
	   since a selector matches one plain value. Generation refuses it rather
	   than write a child that makes another instance. */
	{
		const char *asch = "field: tags\n\trequired: yes\n\tdefault: [a]\nfield: tags.k\n\trequired: yes\n";
		shcl_doc *as = shcl_parse(asch, strlen(asch));
		int ok = 1;
		(void)shcl_generate(as, 1, &ok);
		int refused = 0;
		for (size_t i = 0; i < shcl_diag_count(as); i++) {
			shcl_str m = shcl_diag_message(as, i);
			if (!strcmp(shcl_diag_code(as, i), "V097") && contains(m.p, m.n, "no selector spelling")) refused = 1;
		}
		if (ok || !refused) fail("init_array_parent", "a child of an array parent generated");
		shcl_free(as);
	}
	test_id("ddmdt", "migrate_brackets_a_2x_comma_list");
	/* migrate writes a 2.x comma list in brackets, with or without a blank
	   after the comma, since 2.x read both as arrays. In a file that does not
	   say it is 2.x, `a,b` is a string under these rules, so it is left and
	   counted; `a, b` is an error here, so it converts either way. A lone bare
	   value these rules refuse is quoted. */
	{
		const char *t = "x: a, b\ny: a,b\nz: \"q\", r\nw: New York,,b\nv: done:\nu: rw,noatime\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), "2.0");
		if (mm.ambiguous != 0) fail("migrate_comma_list", "ambiguous with from_v2");
		if (!mig_starts(&mm, "x: [a, b]\ny: [a, b]\nz: [\"q\", r]\nw: [\"New York\", b]\nv: \"done:\"\nu: [rw, noatime]\n")) fail("migrate_comma_list", mm.text);
		shcl_free(mig_load(&mm, "migrate_comma_list"));
		free(mm.text);
		t = "x: a, b\ny: a,b\n";
		mm = shcl_migrate(t, strlen(t), NULL);
		if (mm.ambiguous != 1) fail("migrate_comma_list", "ambiguous not 1 without from_v2");
		if (!mig_starts(&mm, "x: [a, b]\ny: a,b\n")) fail("migrate_comma_list", mm.text);
		free(mm.text);
	}
	test_id("ddrgj", "migrate_writes_a_lone_2x_element_plain");
	/* A 2.x comma list with one element left once the empty slots go was the
	   plain value to 2.x, so `k: s,` and `k: s` were one field. In brackets they
	   would be two, and `[s]` reads as that string too. */
	{
		const char *t = "k: s,\nk: s\nq: , \"a b\"\nc: x,\n\td: 1\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), "2.0");
		if (mm.ambiguous != 0 || mm.lost != 0) fail("migrate_lone_element", "ambiguous or lost");
		if (!mig_starts(&mm, "k: s\nk: s\nq: \"a b\"\nc: x\n\td: 1\n")) fail("migrate_lone_element", mm.text);
		shcl_doc *d = mig_load(&mm, "migrate_lone_element");
		shcl_read_str r = shcl_read_string(d, "k", 1);
		if (shcl_count(d, "k", 1) != 1 || r.status != SHCL_GOOD || !str_is(r.value, "s")) fail("migrate_lone_element", "k does not read as one s");
		shcl_free(d);
		free(mm.text);
	}
	test_id("ddmdv", "migrate_writes_star_items_as_dashes");
	/* A 2.x `*` item becomes `- `, and an item these rules would read as
	   something else is quoted, such as one that looks like `- name: value`. */
	{
		const char *t = "list:\n\t* a\n\t* key: value\n\t* 'c'\n\t* O'Brien\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), "2.0");
		if (!mig_starts(&mm, "list:\n\t- a\n\t- \"key: value\"\n\t- 'c'\n\t- O'Brien\n")) fail("migrate_star_items", mm.text);
		shcl_doc *d = mig_load(&mm, "migrate_star_items");
		shcl_read_str_arr r = shcl_read_string_array(d, "list", 4);
		if (r.status != SHCL_GOOD || r.n != 4 || !str_is(r.values[0], "a") || !str_is(r.values[1], "key: value") || !str_is(r.values[2], "c") || !str_is(r.values[3], "O'Brien"))
			fail("migrate_star_items", "list does not read back");
		shcl_free(d);
		free(mm.text);
	}
	test_id("ddmdw", "migrate_quotes_a_name_not_led_by_a_letter");
	/* A bare 2.x name not led by a letter is quoted, so `-x: y` and `- :0`
	   stay fields rather than reading as list items, and `404` stays a name. */
	{
		const char *t = "404: a\n-x: y\nl:\n\t- :0\na.9b: 2\n_id: 7\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), "2.0");
		if (!mig_starts(&mm, "\"404\": a\n\"-x\": y\nl:\n\t\"-\" :0\na.\"9b\": 2\n\"_id\": 7\n")) fail("migrate_name_lead", mm.text);
		shcl_doc *d = mig_load(&mm, "migrate_name_lead");
		shcl_read_str r = shcl_read_string(d, "\"-x\"", 4);
		if (r.status != SHCL_GOOD || !str_is(r.value, "y")) fail("migrate_name_lead", "\"-x\"");
		r = shcl_read_string(d, "l.\"-\"", 5);
		if (r.status != SHCL_GOOD || !str_is(r.value, "0")) fail("migrate_name_lead", "l.\"-\"");
		shcl_read_i64 ri = shcl_read_int(d, "a.\"9b\"", 6);
		if (ri.status != SHCL_GOOD || ri.value != 2) fail("migrate_name_lead", "a.\"9b\"");
		shcl_free(d);
		free(mm.text);
	}
	test_id("ddmdx", "migrate_escapes_a_real_mark");
	/* 2.x read a `◉` as text. A name, a bare value and a selector body
	   holding one get the escape for a real mark, so they still read as that
	   text. */
	{
		#define MK "\xe2\x97\x89"
		const char *t = "\"a" MK "q" MK "\": 1\nbare: My" MK "SPACE" MK "App\ns[x" MK "y].p: 2\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), "2.0");
		shcl_doc *d = mig_load(&mm, "migrate_real_mark");
		shcl_str *ps; size_t np = shcl_paths(d, &ps);
		if (np < 2 || !str_is(ps[0], "\"a" MK "ESCAPE_CHAR" MK "q" MK "ESCAPE_CHAR" MK "\"") || !str_is(ps[1], "bare")) fail("migrate_real_mark", mm.text);
		shcl_read_str r = shcl_read_string(d, "bare", 4);
		if (r.status != SHCL_GOOD || !str_is(r.value, "My" MK "SPACE" MK "App")) fail("migrate_real_mark", "bare");
		if (shcl_count(d, "s", 1) != 1) fail("migrate_real_mark", "count s");
		r = shcl_read_string(d, "s(0)", 4);
		if (r.status != SHCL_GOOD || !str_is(r.value, "x" MK "y")) fail("migrate_real_mark", "s(0)");
		shcl_free(d);
		free(mm.text);
	}
	test_id("ddmdy", "migrate_quotes_a_bare_selector_these_rules_refuse");
	/* A 2.x selector goes in parens, and a bare body these rules refuse, such
	   as one with a quote or a space, is quoted, so its block still loads. */
	{
		const char *t = "srv[O'Brien].port: 1\nsrv[New York].port: 2\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), "2.0");
		if (!mig_starts(&mm, "srv(\"O'Brien\").port: 1\nsrv(\"New York\").port: 2\n")) fail("migrate_bare_selector", mm.text);
		shcl_doc *d = mig_load(&mm, "migrate_bare_selector");
		if (shcl_count(d, "srv", 3) != 2) fail("migrate_bare_selector", "count srv");
		shcl_free(d);
		free(mm.text);
	}
	test_id("ddmdz", "migrate_writes_selectors_in_parens");
	/* Every 2.x selector goes in parens: an index, a value, the sugar on a
	   segment before the last, and a body with a paren in it, quoted. A
	   selector in brackets is E029 under these rules, so a file that does not
	   say it is 2.x gets the same rewrite, with nothing counted. */
	{
		const char *t = "a[x].k: 1\nb: y\nb[0].k: 2\nc[a(b)].k: 3\ne:[f].g: 4\nr[\"x\"]:\n\ts: 1\n";
		const char *want = "a(x).k: 1\nb: y\nb(0).k: 2\nc(\"a(b)\").k: 3\ne(f).g: 4\nr(\"x\"):\n\ts: 1\n";
		for (int from = 1; from >= 0; from--) {
			shcl_migration mm = shcl_migrate(t, strlen(t), v2_from(from));
			if (mm.ambiguous != 0 || mm.lost != 0) fail("migrate_parens", from ? "counted with from_v2" : "counted without from_v2");
			if (!mig_starts(&mm, want)) fail("migrate_parens", mm.text);
			free(mm.text);
		}
		shcl_migration mm = shcl_migrate(t, strlen(t), "2.0");
		shcl_doc *d = mig_load(&mm, "migrate_parens");
		static const struct { const char *path; int64_t want; } reads[] = {
			{"c(\"a(b)\").k", 3}, {"e(f).g", 4}, {"b(y).k", 2}, {"r(x).s", 1},
		};
		for (size_t i = 0; i < sizeof reads / sizeof *reads; i++) {
			shcl_read_i64 ri = shcl_read_int(d, reads[i].path, strlen(reads[i].path));
			if (ri.status != SHCL_GOOD || ri.value != reads[i].want) fail("migrate_parens", reads[i].path);
		}
		shcl_free(d);
		free(mm.text);
	}
	test_id("ddme0", "migrate_counts_what_nothing_spells");
	/* What 2.x bound and nothing spells now is counted lost, so the CLI
	   refuses at 7: a selector with a comma, which matched an array value, and
	   a comma list with lines under it. A list of only empty slots, which 2.x
	   read as empty, is an empty value. */
	{
		const char *t = "a[x, y].b: 1\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), "2.0");
		if (mm.lost != 1) fail("migrate_lost", "a selector with a comma");
		free(mm.text);
		t = "a: 1, 2\n\tb: 1\nc: 3, 4\n";
		mm = shcl_migrate(t, strlen(t), "2.0");
		if (mm.lost != 1) fail("migrate_lost", "a comma list with lines under it");
		free(mm.text);
		t = "e: ,\nf: , # c\n";
		mm = shcl_migrate(t, strlen(t), "2.0");
		if (mm.lost != 0) fail("migrate_lost", "empty slots");
		if (!mig_starts(&mm, "e:\nf: # c\n")) fail("migrate_lost", mm.text);
		shcl_doc *d = mig_load(&mm, "migrate_lost");
		if (shcl_read_string(d, "e", 1).status != SHCL_EMPTY) fail("migrate_lost", "e not empty");
		shcl_free(d);
		free(mm.text);
	}
	test_id("ddme1", "migrate_leaves_what_reads_clean_now");
	/* A file that does not say it is 2.x could be a 3.0 one. A piece that
	   reads clean under these rules too, such as an escape, a backtick value,
	   `[a]` or a `- ` item, is left as written and counted, so the CLI asks
	   for --from=2.0 rather than changing a correct file at exit 0. A selector
	   in brackets is E029 now, so its line is rewritten the 2.x way. */
	{
		const char *t = "x: \"a" MK "TAB" MK "b\"\n\"n" MK "TAB" MK "\": 1\nl:\n\t- :0\ns[\"" MK "TAB" MK "\"].p: 1\nb: `abc`\nc: [a]\n";
		const char *want = "x: \"a" MK "TAB" MK "b\"\n\"n" MK "TAB" MK "\": 1\nl:\n\t- :0\ns(\"" MK "ESCAPE_CHAR" MK "TAB" MK "ESCAPE_CHAR" MK "\").p: 1\nb: `abc`\nc: [a]\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), NULL);
		if (mm.ambiguous != 5) fail("migrate_reads_clean", "ambiguous not 5");
		if (mm.len != strlen(want) || memcmp(mm.text, want, mm.len) != 0) fail("migrate_reads_clean", mm.text);
		free(mm.text);
		mm = shcl_migrate(t, strlen(t), "2.0");
		if (!contains(mm.text, mm.len, "ESCAPE_CHAR")) fail("migrate_reads_clean", "no ESCAPE_CHAR with from_v2");
		free(mm.text);
		#undef MK
	}
	#define MK "\xe2\x97\x89"
	test_id("de61g", "migrate_writes_the_text_2x_read");
	/* 2.x resolved a backslash pair in a value, an element, a `*` item, a
	   selector body and the sugar, bare or quoted, so migrate writes the text
	   2.x read (2026101911300000). Any other backslash was text in 2.x too. */
	{
		const char *t = "p: \"C:\\\\new\"\nt: C:\\temp\nq: a, b\ns: 'it\\'s'\nl: \"C:\\\\a\", x\\ty\nw: C:\\work\nsrv[a\\tb].port: 1\nn:['C:\\\\x']\nlist:\n\t* C:\\new\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), "2.0");
		if (mm.ambiguous != 0 || mm.lost != 0) fail("migrate_2x_read", mm.text);
		if (!mig_starts(&mm, "p: \"C:\\new\"\nt: \"C:" MK "TAB" MK "emp\"\nq: [a, b]\ns: \"it's\"\nl: [\"C:\\a\", \"x" MK "TAB" MK "y\"]\nw: C:\\work\nsrv(\"a" MK "TAB" MK "b\").port: 1\nn: \"C:\\x\"\nlist:\n\t- \"C:" MK "NEWLINE" MK "ew\"\n")) fail("migrate_2x_read", mm.text);
		shcl_doc *d = mig_load(&mm, "migrate_2x_read");
		static const char *const want[][2] = {{"p", "C:\\new"}, {"t", "C:\temp"}, {"s", "it's"}, {"w", "C:\\work"}, {"srv", "a\tb"}, {"n", "C:\\x"}};
		for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
			shcl_read_str r = shcl_read_string(d, want[i][0], strlen(want[i][0]));
			if (r.status != SHCL_GOOD || !str_is(r.value, want[i][1])) fail("migrate_2x_read", want[i][0]);
		}
		shcl_read_str_arr l = shcl_read_string_array(d, "l", 1);
		if (l.status != SHCL_GOOD || l.n != 2 || !str_is(l.values[0], "C:\\a") || !str_is(l.values[1], "x\ty")) fail("migrate_2x_read", "l");
		l = shcl_read_string_array(d, "list", 4);
		if (l.status != SHCL_GOOD || l.n != 1 || !str_is(l.values[0], "C:\new")) fail("migrate_2x_read", "list");
		shcl_free(d);
		free(mm.text);
		/* The call from the report. Without from_v2 the file could be a 3.0
		   one, so the two values are left and counted. Dated 2026-09-01, so
		   it's found to be 2.0 rather than 3.0-a37, which reads the comma
		   list too. */
		t = "p: \"C:\\\\new\"\nt: C:\\temp\nq: a, b\n";
		shcl_upgraded up = shcl_upgrade_dated(t, strlen(t), &up_sep1, NULL, 1);
		if (up.current || up.ambiguous != 2 || !up_is(&up, t)) fail("migrate_2x_read", "upgrade without from_v2");
		shcl_upgraded_free(&up);
		up = shcl_upgrade(t, strlen(t), "2.0", 1);
		if (up.current || up.ambiguous != 0 || up.lost != 0) fail("migrate_2x_read", "upgrade with from_v2");
		d = shcl_parse(up.text, up.len);
		shcl_read_str r = shcl_read_string(d, "p", 1);
		if (!str_is(r.value, "C:\\new")) fail("migrate_2x_read", up.text);
		r = shcl_read_string(d, "t", 1);
		if (!str_is(r.value, "C:\temp")) fail("migrate_2x_read", up.text);
		shcl_free(d);
		shcl_upgraded_free(&up);
	}
	test_id("dh1ch", "migrate_trims_a_blank_behind_a_backslash");
	/* 2.x trimmed a piece before it read the escapes, so a blank behind a backslash went at every edge, whichever White_Space character it was (2026120311082264). */
	{
		static const char *const blanks[] = {"\x20", "\x09", "\x0b", "\x0c", "\xc2\x85", "\xc2\xa0", "\xe1\x9a\x80", "\xe2\x80\x83", "\xe2\x80\xa8", "\xe2\x80\xa9", "\xe2\x80\xaf", "\xe2\x81\x9f", "\xe3\x80\x80"};
		static const char *const froms[] = {"1.0", "1.1", "2.0"};
		for (size_t i = 0; i < sizeof blanks / sizeof blanks[0] * 3; i++) {
			const char *c = blanks[i / 3];
			char t[128], keep[16];
			int n = snprintf(t, sizeof t, "v: x\\%s\nh: x\\%s# n\nl: a\\%s, b\\%s%s, c\\%s\ni:\n\t* x\\%s\nk: x\\%sy\n", c, c, c, c, c, c, c, c);
			snprintf(keep, sizeof keep, "x\\%sy", c);
			shcl_migration mm = shcl_migrate(t, (size_t)n, froms[i % 3]);
			if (mm.ambiguous != 0 || mm.lost != 0) fail("migrate_backslash_blank", mm.text);
			shcl_doc *d = mig_load(&mm, "migrate_backslash_blank");
			if (!str_is(shcl_read_string(d, "v", 1).value, "x\\") || !str_is(shcl_read_string(d, "h", 1).value, "x\\") || !str_is(shcl_read_string(d, "k", 1).value, keep)) fail("migrate_backslash_blank", mm.text);
			shcl_read_str_arr l = shcl_read_string_array(d, "l", 1);
			if (l.n != 3 || !str_is(l.values[0], "a\\") || !str_is(l.values[1], "b\\") || !str_is(l.values[2], "c\\")) fail("migrate_backslash_blank", mm.text);
			l = shcl_read_string_array(d, "i", 1);
			if (l.n != 1 || !str_is(l.values[0], "x\\")) fail("migrate_backslash_blank", mm.text);
			shcl_free(d);
			free(mm.text);
		}
		const char *t = "dirs: C:\\Logs\\ , D:\\Data\\ , x\ne: a\\ , b\nf: a\\\\ , b\ng: a\\ ,\nh: a\\\\\\ , \"q\" \\ , c\ni: p\\ q\nj: a, b\\ # c\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), "2.0");
		if (!mig_starts(&mm, "dirs: [\"C:\\Logs\\\", \"D:\\Data\\\", x]\ne: [\"a\\\", b]\nf: [a\\, b]\ng: \"a\\\"\nh: [\"a\\\\\", '\"q\" \\', c]\ni: p\\ q\nj: [a, b\\] # c\n")) fail("migrate_backslash_blank", mm.text);
		free(mm.text);
	}
	test_id("de61h", "migrate_counts_a_backslash_pair_in_an_unstamped_file");
	/* A file that does not say it is 2.x could be a 3.0 one, where a
	   backslash is text. A piece that reads clean under these rules too is
	   left and counted, so the CLI asks for --from=2.0. A line these rules
	   refuse is 2.x either way, and converts, and from naming 2.0 converts it
	   whole. A hand-typed `Format 2` line is ignored, as no shcl wrote one
	   (2026120908123388), so it no longer stands in for from. */
	{
		#define BS_UNSTAMPED "p: \"C:\\\\new\"\nt: C:\\temp\nw: C:\\work\nb: \"say \\\"hi\\\"\"\nl: a\\tb, c\n"
		const char *t = BS_UNSTAMPED;
		const char *want = "p: \"C:\\\\new\"\nt: C:\\temp\nw: C:\\work\nb: 'say \"hi\"'\nl: [\"a" MK "TAB" MK "b\", c]\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), NULL);
		if (mm.ambiguous != 2 || mm.lost != 0) fail("migrate_unstamped_pair", "counts");
		if (mm.len != strlen(want) || memcmp(mm.text, want, mm.len) != 0) fail("migrate_unstamped_pair", mm.text);
		free(mm.text);
		t = BS_UNSTAMPED;
		#undef BS_UNSTAMPED
		mm = shcl_migrate(t, strlen(t), "2.0");
		if (mm.ambiguous != 0 || mm.lost != 0) fail("migrate_unstamped_pair", "format 2 counts");
		if (!mig_starts(&mm, "p: \"C:\\new\"\nt: \"C:" MK "TAB" MK "emp\"\n")) fail("migrate_unstamped_pair", mm.text);
		free(mm.text);
	}
	test_id("de61j", "migrate_counts_a_quoted_name_with_a_backslash_pair_lost");
	/* 1.2 read a quoted name as typed and 2.0 resolved its backslash pairs,
	   so a name with one reads two ways across 2.x. Without from it stays as
	   written and counts as lost, and the rest of its line still converts.
	   With from, the format's step reads it as that format did, so it isn't
	   lost (2026111919213927). Any other backslash in a name was text under
	   both. */
	{
		const char *t = "'k\\\\x': C:\\temp\n\"n\\ty\".z: 1\n\"a\\b\": 2\nr: 3\n";
		shcl_migration mm = shcl_migrate(t, strlen(t), NULL);
		if (mm.lost != 2 || mm.ambiguous != 1) fail("migrate_lost_name", mm.text);
		free(mm.text);
		const char *froms[] = {"2.0", "1.1", "1.0"};
		for (size_t k = 0; k < sizeof froms / sizeof froms[0]; k++) {
			mm = shcl_migrate(t, strlen(t), froms[k]);
			if (mm.lost != 0 || mm.ambiguous != 0) fail("migrate_lost_name", mm.text);
			free(mm.text);
		}
		/* 2.0 resolved a name's backslash pairs, and 1.1 keyed it as typed. */
		mm = shcl_migrate(t, strlen(t), "2.0");
		if (!mig_starts(&mm, "\"k\\x\": \"C:" MK "TAB" MK "emp\"\n\"n" MK "TAB" MK "y\".z: 1\n\"a\\b\": 2\nr: 3\n")) fail("migrate_lost_name", mm.text);
		free(mm.text);
		mm = shcl_migrate(t, strlen(t), "1.1");
		if (!mig_starts(&mm, "'k\\\\x': \"C:" MK "TAB" MK "emp\"\n\"n\\ty\".z: 1\n\"a\\b\": 2\nr: 3\n")) fail("migrate_lost_name", mm.text);
		free(mm.text);
		/* upgrade's from takes the file as 2.0 the same way
		   (2026111917071578). */
		shcl_upgraded up = shcl_upgrade(t, strlen(t), "2.0", 1);
		if (up.lost != 0) fail("migrate_lost_name", "upgrade lost not 0");
		shcl_upgraded_free(&up);
	}
	#undef MK

	/* shcl_upgrade and shcl_upgrade_file (2026100313461649): a file this
	   version cannot load clean is backed up under a timestamped name and
	   written fresh, and a good one is never touched. The backup's name reads
	   the clock that main pins. */
#define UP_V2 "name: \"say \\\"hi\\\"\"\ntags: a, b\n\n#\n# This config file format is SHCL.\n# \"Simple Hierarchical Config Language\"\n#    Legal    SHCL is Copyright © 2026 Jim Collier. License: MIT. No warranty.\n#\n"
#define UP_TAG "_backup_20261004-001500_format-v2"
	test_id("ddmmg", "upgrade_leaves_a_clean_or_stamped_file");
	{
		/* a,b is one string now and an array under 2.x, but it loads clean,
		   and nothing says the file is 2.x. */
		const char *clean = "a: 1\nb: x,y\n";
		shcl_upgraded up = shcl_upgrade(clean, strlen(clean), NULL, 1);
		if (!up.current || !up_is(&up, clean) || up.diagnostics) fail("upgrade_clean", "clean");
		shcl_upgraded_free(&up);
		const char *stamped = "p: a,b\n\n" SHCL_GEN_BANNER;
		up = shcl_upgrade(stamped, strlen(stamped), "2.0", 1);
		if (!up.current) fail("upgrade_clean", "stamped");
		shcl_upgraded_free(&up);
		/* Old claim below, wrong since 2026101407100010: a beta Format 3 file
		   that loads with an error now converts with from_v2, so it isn't
		   always current. Don't uncomment. The new rule's test is
		   with_from_v2_a_stamped_file_with_an_error_is_taken_as_2x. */
		/* A beta build stamped the same Format line, so its errors are left
		   too. */
		// codeql[cpp/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
		/* const char *beta = "tags: a, b\n\n" SHCL_GEN_BANNER;
		up = shcl_upgrade(beta, strlen(beta), "2.0", 1);
		if (!up.current || !up_is(&up, beta) || up.format != 3) fail("upgrade_clean", "beta");
		shcl_upgraded_free(&up); */
	}
	test_id("ddy86", "with_from_v2_a_stamped_file_with_an_error_is_taken_as_2x");
	{
		/* The caller says a 2.x build wrote it, as a beta of 3.0 could have
		   (2026101407100010). The backup name keeps the format the line
		   names. */
		const char *beta = "tags: a, b\n\n" SHCL_GEN_BANNER;
		shcl_upgraded up = shcl_upgrade(beta, strlen(beta), "2.0", 1);
		if (up.current || up.format != 3 || up.lost != 0 || !up_is(&up, "tags: [a, b]\n\n" SHCL_GEN_BANNER)) fail("upgrade_beta", up.text);
		int e026 = 0;
		for (size_t i = 0; up.diagnostics && i < shcl_diag_count(up.diagnostics); i++) e026 |= !strcmp(shcl_diag_code(up.diagnostics, i), "E026");
		if (!e026) fail("upgrade_beta", "no E026");
		/* What it leaves loads clean, so the next start leaves it alone. */
		shcl_upgraded again = shcl_upgrade(up.text, up.len, "2.0", 1);
		if (!again.current) fail("upgrade_beta", "the fresh text is not current");
		shcl_upgraded_free(&again);
		shcl_upgraded_free(&up);
		/* Without from_v2, or when it loads clean, nothing changes. */
		up = shcl_upgrade(beta, strlen(beta), NULL, 1);
		if (!up.current || !up_is(&up, beta)) fail("upgrade_beta", "without from_v2");
		shcl_upgraded_free(&up);
		const char *stamped = "p: a,b\n\n" SHCL_GEN_BANNER;
		up = shcl_upgrade(stamped, strlen(stamped), "2.0", 1);
		if (!up.current) fail("upgrade_beta", "a clean stamped file");
		shcl_upgraded_free(&up);
		/* Old claim below, wrong since 2026101515372401: a fresh text that
		   would keep an error is refused, not current, and names its lines.
		   Don't uncomment. The new rule's test is
		   from_v2_refuses_a_conversion_that_keeps_an_error. */
		/* Nor when the fresh text would keep an error, which the next start
		   would take as 2.x again. */
		// codeql[cpp/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
		/* const char *stuck = "a: 1\nb 2\n##    Format   3\n";
		up = shcl_upgrade(stuck, strlen(stuck), "2.0", 1);
		if (!up.current || !up_is(&up, stuck) || up.diagnostics) fail("upgrade_beta", "stuck");
		shcl_upgraded_free(&up); */
		/* A lone stamp at the top goes too. */
		const char *top = "##    Format   3\nname: x\nrange: 0, 100\n";
		up = shcl_upgrade(top, strlen(top), "2.0", 1);
		if (!up_is(&up, "name: x\nrange: [0, 100]\n\n" SHCL_GEN_BANNER)) fail("upgrade_beta", up.text);
		shcl_upgraded_free(&up);
		/* migrate keeps leaving it alone: its text can keep a line with an
		   error, and a second run would take that as 2.x again. */
		shcl_migration m = shcl_migrate(beta, strlen(beta), "2.0");
		if (!m.current || m.len != strlen(beta) || memcmp(m.text, beta, m.len) != 0) fail("upgrade_beta", "migrate");
		free(m.text);
	}
	test_id("ddmmh", "upgrade_from_v2_rewrites_a_clean_file_that_reads_differently");
	{
		/* The caller says it is 2.x, where a,b was an array. */
		shcl_upgraded up = shcl_upgrade("p: a,b\n", 7, "2.0", 1);
		if (up.current || up.lost != 0 || (up.diagnostics && shcl_diag_count(up.diagnostics) != 0)) fail("upgrade_from_v2", "a,b");
		if (!up_is(&up, "p: [a, b]\n\n" SHCL_GEN_BANNER)) fail("upgrade_from_v2", up.text);
		shcl_upgraded_free(&up);
		/* Nothing reads differently, so there is nothing to do. */
		const char *same = "a: 1\nb: x\n";
		up = shcl_upgrade(same, strlen(same), "2.0", 1);
		if (!up.current || !up_is(&up, same)) fail("upgrade_from_v2", "same");
		shcl_upgraded_free(&up);
	}
	/* codeql[cpp/commented-out-code] a test commented out with its reason below, since old tests aren't deleted */
	// Taken out by 2026120908123388: a Format line naming an older format is ignored and kept as typed, so neither upgrade --from nor migrate rewrites it in place, and no H007 is given.
	// test_id("ddqrs", "an_older_format_line_becomes_this_one_in_place");
	// {
	// 	/* Nothing else changes, so only the stamp does, and only with from_v2
	// 	   (2026100717500017). */
	// 	const char *old = "port: 80\n##    Format   2\n";
	// 	shcl_upgraded up = shcl_upgrade(old, strlen(old), "2.0", 1);
	// 	if (up.current || up.format != 2 || up.lost != 0 || !up_is(&up, "port: 80\n##    Format   3.0\n")) fail("upgrade_restamp", up.text);
	// 	int h007 = 0;
	// 	for (size_t i = 0; up.diagnostics && i < shcl_diag_count(up.diagnostics); i++) h007 |= !strcmp(shcl_diag_code(up.diagnostics, i), "H007");
	// 	if (!h007) fail("upgrade_restamp", "no H007");
	// 	shcl_upgraded again = shcl_upgrade(up.text, up.len, "2.0", 1);
	// 	if (!again.current) fail("upgrade_restamp", "the restamped text is not current");
	// 	shcl_upgraded_free(&again);
	// 	shcl_upgraded_free(&up);
	// 	up = shcl_upgrade(old, strlen(old), NULL, 1);
	// 	if (!up.current || !up_is(&up, old)) fail("upgrade_restamp", "without from_v2");
	// 	shcl_upgraded_free(&up);
	// 	/* Indent, trailing blanks, line end and BOM stay as they were. */
	// 	const char *laid = "\xEF\xBB\xBFp: 1\r\n\t##    Format   1  \r\nq: 2";
	// 	up = shcl_upgrade(laid, strlen(laid), "2.0", 1);
	// 	if (!up_is(&up, "\xEF\xBB\xBFp: 1\r\n\t##    Format   3.0  \r\nq: 2")) fail("upgrade_restamp", up.text);
	// 	shcl_upgraded_free(&up);
	// 	/* migrate writes its stamp there too, and adds one only to a file with
	// 	   none (2026100916475300). */
	// 	const char *mig[][2] = {
	// 		{"port: 80\n##    Format   2\n", "port: 80\n##    Format   3.0\n"},
	// 		{"x: a,b\n##    Format   2\ny: 1\n", "x: [a, b]\n##    Format   3.0\ny: 1\n##    Migrated from SHCL 2.x.\n"},
	// 		{"port: 80\n", "port: 80\n##    Format   3.0\n"},
	// 	};
	// 	for (size_t i = 0; i < sizeof mig / sizeof mig[0]; i++) {
	// 		shcl_migration m = shcl_migrate(mig[i][0], strlen(mig[i][0]), NULL);
	// 		if (m.len != strlen(mig[i][1]) || memcmp(m.text, mig[i][1], m.len) != 0) fail("migrate_restamp", m.text);
	// 		free(m.text);
	// 	}
	// }
	test_id("ddy7w", "a_format_line_at_the_top_goes_when_the_block_goes_on");
	{
		/* The block names the format, so the file names one (2026101407100001). */
		const char *top = "##    Format   2\nname: x\nq: a,b\n";
		shcl_upgraded up = shcl_upgrade(top, strlen(top), "2.0", 1);
		if (!up_is(&up, "name: x\nq: [a, b]\n\n" SHCL_GEN_BANNER)) fail("top_format_line", up.text);
		shcl_upgraded_free(&up);
		static const struct { const char *in; int on; size_t gone; const char *want; } bc[] = {
			{"##    Format   2\nname: x\n", 1, 1, "name: x\n\n" SHCL_GEN_BANNER},
			/* Taking the block off leaves the top alone, as does putting one
			   on over a whole block there. beta1's line, since an older
			   format's is ignored (2026120908123388). */
			{"##    Format   3\nname: x\n", 0, 0, "##    Format   3.0\nname: x\n"},
			{SHCL_GEN_BANNER "name: x\n", 1, 0, SHCL_GEN_BANNER "name: x\n\n" SHCL_GEN_BANNER},
		};
		for (size_t i = 0; i < sizeof bc / sizeof bc[0]; i++) {
			shcl_doc *d = shcl_parse(bc[i].in, strlen(bc[i].in));
			size_t gone = shcl_set_banner(d, bc[i].on);
			shcl_str c = shcl_to_canonical(d);
			if (gone != bc[i].gone || c.n != strlen(bc[i].want) || memcmp(c.p, bc[i].want, c.n) != 0) fail("top_format_line", bc[i].in);
			shcl_free(d);
		}
	}
	test_id("dfe3q", "a_stamp_goes_where_a_format_line_goes");
	{
		/* The banner calls take a stamp as they take a Format line, and a
		   kept block's stamp names this format too. */
#define KEPT "##\n## This config file format is SHCL.\n"
		static const struct { const char *in; int on; size_t gone; const char *want; } bc[] = {
			{"## SHCL format 2.0\nname: x\n", 1, 1, "name: x\n\n" SHCL_GEN_BANNER},
			{"name: x\n## SHCL format 3.0\n", 1, 1, "name: x\n\n" SHCL_GEN_BANNER},
			{"name: x\n## SHCL format 3.0\n", 0, 1, "name: x\n## SHCL format 3.0\n"},
			{KEPT "## SHCL format 2.0\n##\nname: x\n", 1, 0, KEPT "## SHCL format 3.0\n##\nname: x\n\n" SHCL_GEN_BANNER},
		};
#undef KEPT
		for (size_t i = 0; i < sizeof bc / sizeof bc[0]; i++) {
			shcl_doc *d = shcl_parse(bc[i].in, strlen(bc[i].in));
			size_t gone = shcl_set_banner(d, bc[i].on);
			shcl_str c = shcl_to_canonical(d);
			if (gone != bc[i].gone || c.n != strlen(bc[i].want) || memcmp(c.p, bc[i].want, c.n) != 0) fail("stamp_banner", bc[i].in);
			shcl_free(d);
		}
	}
	test_id("dffsz", "banner_on_agrees_with_a_reload");
	{
		/* The save names this format on a Format line the document holds as
		   beta1's, so banner on reads the line the save writes, as a
		   reload does. A misplaced line under a field takes the block above
		   it inside that field, and that block comes off as one above a field
		   does. A beta1 block at the end that the save makes current stays. */
		const char *under = "a: 1\nc: 1\n##\n## This config file format is SHCL.\n##    Format   3\n##\n a note\n";
		const char *line = "##    Format   3.0\n";
		const char *at = strstr(SHCL_GEN_BANNER, line);
		if (!at) fail("banner_agree", "no Format line in the banner");
		int head = at ? (int)(at - SHCL_GEN_BANNER) : 0;
		const char *rest = at ? at + strlen(line) : "";
		char beta1[1024], beta1_want[1024];
		int nb = snprintf(beta1, sizeof beta1, "a: 1\n\n%.*s##    Format   3\n##    Owner    ops\n%s", head, SHCL_GEN_BANNER, rest);
		int nw = snprintf(beta1_want, sizeof beta1_want, "a: 1\n\n%.*s%s##    Owner    ops\n%s", head, SHCL_GEN_BANNER, line, rest);
		if (nb < 0 || nw < 0 || (size_t)nb >= sizeof beta1 || (size_t)nw >= sizeof beta1_want) fail("banner_agree", "buffer");
		const struct { const char *in; int on; size_t gone; const char *want; } bc[] = {
			{under, 1, 1, "a: 1\nc: 1\n\ta note\n\n" SHCL_GEN_BANNER},
			{under, 0, 1, "a: 1\nc: 1\n\ta note\n## SHCL format 3.0\n"},
			{beta1, 1, 0, beta1_want},
		};
		for (size_t i = 0; i < sizeof bc / sizeof bc[0]; i++) {
			shcl_doc *d = shcl_parse(bc[i].in, strlen(bc[i].in));
			shcl_str first = shcl_to_canonical(d);
			shcl_doc *back = shcl_parse(first.p, first.n);
			shcl_doc *both[] = {d, back};
			for (size_t k = 0; k < 2; k++) {
				size_t gone = shcl_set_banner(both[k], bc[i].on);
				shcl_str c = shcl_to_canonical(both[k]);
				if (gone != bc[i].gone || c.n != strlen(bc[i].want) || memcmp(c.p, bc[i].want, c.n) != 0) fail("banner_agree", bc[i].in);
			}
			shcl_free(back);
			shcl_free(d);
		}
	}
	test_id("ddmmj", "upgrade_writes_a_fresh_file_with_the_info_block");
	{
		/* Dated, so it's found to be 2.0 rather than 3.0-a37, which reads the
		   comma list too and wrote no `#` block. */
		shcl_upgraded up = shcl_upgrade_dated(UP_V2, strlen(UP_V2), &up_sep1, NULL, 1);
		if (up.current || up.ambiguous != 0 || up.lost != 0 || up.format != 2) fail("upgrade_fresh", "counts");
		int e026 = 0;
		for (size_t i = 0; up.diagnostics && i < shcl_diag_count(up.diagnostics); i++) e026 |= !strcmp(shcl_diag_code(up.diagnostics, i), "E026");
		if (!e026) fail("upgrade_fresh", "no E026");
		/* 2.x's block goes, links or none, and the one init writes takes its
		   place. Old claim below, wrong since 2026101911300000: the value is
		   the text 2.x read, with the backslash pairs resolved. Don't
		   uncomment.
		   if (!up_is(&up, "name: 'say \\\"hi\\\"'\ntags: [a, b]\n\n" SHCL_GEN_BANNER)) fail("upgrade_fresh", up.text); */
		if (!up_is(&up, "name: 'say \"hi\"'\ntags: [a, b]\n\n" SHCL_GEN_BANNER)) fail("upgrade_fresh", up.text);
		shcl_upgraded again = shcl_upgrade(up.text, up.len, NULL, 1);
		if (!again.current) fail("upgrade_fresh", "the fresh text is not current");
		shcl_upgraded_free(&again);
		shcl_upgraded_free(&up);
	}
	test_id("ddmmk", "upgrade_refuses_text_that_reads_two_ways");
	{
		const char *amb = "a: x,y\nb: \"q\n";
		shcl_upgraded up = shcl_upgrade_dated(amb, strlen(amb), &up_sep1, NULL, 1);
		if (up.current || up.ambiguous != 1 || !up_is(&up, amb)) fail("upgrade_ambiguous", "without from_v2");
		shcl_upgraded_free(&up);
		up = shcl_upgrade(amb, strlen(amb), "2.0", 1);
		const char *head = "a: [x, y]\nb: '\"q'\n\n##\n";
		if (up.ambiguous != 0 || up.len < strlen(head) || memcmp(up.text, head, strlen(head)) != 0) fail("upgrade_ambiguous", up.text);
		shcl_upgraded_free(&up);
	}
	test_id("dfshz", "a_comma_that_cuts_a_pair_in_2_waits_for_a_look");
	{
		/* 2.x split these at the comma, but nobody meant half a pair, so with
		   or without from nothing is written (2026111016205702). */
		static const char *const cut[] = {
			"query: `select a, b from t`\n",
			"k: sma(close, 10)\n",
			"k: f[a, b]\n",
			"k: {a, b}\n",
			"k: f(a, \"b\", c)\n",
			/* With from, the lines around it aren't rewritten either. */
			"a: x,y\nk: sma(close, 10)\n",
		};
		for (size_t i = 0; i < sizeof cut / sizeof cut[0]; i++) {
			size_t n = strlen(cut[i]);
			shcl_upgraded up = shcl_upgrade(cut[i], n, "2.0", 1);
			if (up.current || up.ambiguous != 1 || !up_is(&up, cut[i])) fail("upgrade_cut_pair", cut[i]);
			shcl_upgraded_free(&up);
			/* Without, one that loads clean now is left as a good file. */
			up = shcl_upgrade_dated(cut[i], n, &up_sep1, NULL, 1);
			if (!(up.current || up.ambiguous >= 1) || !up_is(&up, cut[i])) fail("upgrade_cut_pair", cut[i]);
			shcl_upgraded_free(&up);
			shcl_migration m = shcl_migrate_unstamped(cut[i], n, "2.0");
			if (m.ambiguous != 1 || !m.unfinished || m.len != n || memcmp(m.text, cut[i], n) != 0) fail("upgrade_cut_pair", cut[i]);
			free(m.text);
		}
		/* Whole pairs on each side, or no pair at all, split as 2.x read
		   them. */
		static const char *const whole[] = {"k: `a`, `b`\n", "k: f(a), g(b)\n", "k: a), (b\n", "k: it`s, b\n"};
		for (size_t i = 0; i < sizeof whole / sizeof whole[0]; i++) {
			shcl_migration m = shcl_migrate_unstamped(whole[i], strlen(whole[i]), "2.0");
			if (m.ambiguous != 0 || m.len < 5 || memcmp(m.text, "k: [\"", 5) != 0) fail("upgrade_cut_pair", whole[i]);
			shcl_doc *d = shcl_parse(m.text, m.len);
			shcl_read_str_arr r = shcl_read_string_array(d, "k", 1);
			if (r.n != 2) fail("upgrade_cut_pair", m.text);
			shcl_free(d);
			free(m.text);
		}
	}
	test_id("dfsja", "a_load_converts_around_a_comma_that_cuts_a_pair");
	{
		/* A load that converts keeps the rest of the file converted and that
		   line as typed, since nothing is written (2026111016205702). */
		char cdir[256], f[320];
		up_dir(cdir, sizeof cdir, "cutpair");
		snprintf(f, sizeof f, "%s/f.shcl", cdir);
		put_file(f, "a: x,y\nk: sma(close, 10)\n");
		shcl_load_options opts = {0};
		opts.migrate = 1;
		opts.from = "2.0";
		shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
		shcl_read_str_arr r = shcl_read_string_array(doc, "a", 1);
		if (r.n != 2 || r.values[0].n != 1 || r.values[0].p[0] != 'x' || r.values[1].n != 1 || r.values[1].p[0] != 'y') fail("load_cut_pair", "a is not [x, y]");
		/* Kept as typed, which these rules refuse. */
		int kept = 0;
		for (size_t i = 0; i < shcl_diag_count(doc); i++) kept |= shcl_diag_line(doc, i) == 2 && !strcmp(shcl_diag_code(doc, i), "E026");
		if (!kept) fail("load_cut_pair", "no E026 on line 2");
		shcl_free(doc);
		dir_clear(cdir);
	}
	test_id("ddmmm", "backup_name_puts_the_tag_before_the_extension");
	{
		static const struct { const char *file; uint32_t format; const char *want; } bn[] = {
			{"f.shcl", 2, "f" UP_TAG ".shcl"},
			{"a/b.c.shcl", 2, "a/b.c" UP_TAG ".shcl"},
			{".shclrc", 2, ".shclrc" UP_TAG},
			{"d.x/f", 2, "d.x/f" UP_TAG},
			{"f.shcl", 3, "f_backup_20261004-001500_format-v3.shcl"},
		};
		for (size_t i = 0; i < sizeof bn / sizeof bn[0]; i++) {
			char *got = shcl_backup_file_name(bn[i].file, bn[i].format);
			if (strcmp(got, bn[i].want) != 0) fail("backup_name", got);
			free(got);
		}
	}
	test_id("ddmmn", "upgrade_file_backs_up_then_rewrites");
	{
		char udir[256], file[320], backup[320];
		up_dir(udir, sizeof udir, "write");
		snprintf(file, sizeof file, "%s/f.shcl", udir);
		snprintf(backup, sizeof backup, "%s/f" UP_TAG ".shcl", udir);
		put_file(file, UP_V2);
#ifndef _WIN32
		if (chmod(file, 0640) != 0) fail("upgrade_file", "chmod failed");
#endif
		shcl_upgraded up; char *why = NULL;
		if (shcl_upgrade_file(file, NULL, 1, &up, &why, NULL) != SHCL_UPGRADE_OK) fail("upgrade_file", why ? why : "failed");
		free(why); why = NULL;
		if (!up.backup || strcmp(up.backup, backup) != 0) fail("upgrade_file", up.backup ? up.backup : "no backup");
		if (!file_is(backup, UP_V2)) fail("upgrade_file", "the backup is not the original");
		size_t n = 0; char *now = shcl_read_file(file, 0, &n, NULL);
		if (!now || n != up.len || memcmp(now, up.text, n) != 0) fail("upgrade_file", "the file is not the fresh text");
		free(now);
#ifndef _WIN32
		struct stat bs;
		if (stat(backup, &bs) != 0 || (bs.st_mode & 07777) != 0640) fail("upgrade_file", "backup mode");
#endif
		shcl_upgraded_free(&up);
		/* The second start finds a current file and writes nothing. */
		if (shcl_upgrade_file(file, NULL, 1, &up, &why, NULL) != SHCL_UPGRADE_OK || !up.current || up.backup) fail("upgrade_file", "again");
		free(why);
		shcl_upgraded_free(&up);
		if (dir_entries(udir) != 2) fail("upgrade_file", "entries");
		dir_clear(udir);
	}
	test_id("dffxd", "upgrade_can_leave_the_info_block_off");
	{
		/* Without the info block, upgrade ends the text with the stamp, and an
		   old block comes off as shcl_set_banner(d, 0) takes it. The text is
		   current on the next run, with from_v2 or without (2026111814503025). */
		const char *at = "upgrade no block";
		struct { const char *text; int v2; const char *want; } rows[] = {
			{UP_V2, 0, "name: 'say \"hi\"'\ntags: [a, b]\n## SHCL format 3.0\n"},
			{"p: a,b\n", 1, "p: [a, b]\n## SHCL format 3.0\n"},
			{"a: 1\r\nb: \"q\r\n", 0, "a: 1\r\nb: '\"q'\r\n## SHCL format 3.0\r\n"},
		};
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			shcl_upgraded up = shcl_upgrade_dated(rows[i].text, strlen(rows[i].text), &up_sep1, v2_from(rows[i].v2), 0);
			if (up.current || up.len != strlen(rows[i].want) || memcmp(up.text, rows[i].want, up.len) != 0) fail(at, rows[i].text);
			for (int v2 = 0; v2 < 2; v2++) {
				shcl_upgraded again = shcl_upgrade(up.text, up.len, v2_from(v2), 0);
				if (!again.current) fail(at, "not current on the next run");
				shcl_upgraded_free(&again);
			}
			shcl_upgraded_free(&up);
			/* With the block, for the same file. */
			up = shcl_upgrade_dated(rows[i].text, strlen(rows[i].text), &up_sep1, v2_from(rows[i].v2), 1);
			if (!up.text || !strstr(up.text, "## This config file format is SHCL.")) fail(at, "none with it");
			shcl_upgraded_free(&up);
		}
		/* shcl_upgrade_file writes the same text, and keeps the original. */
		char udir[256], file[320];
		up_dir(udir, sizeof udir, "nobanner");
		snprintf(file, sizeof file, "%s/f.shcl", udir);
		put_file(file, UP_V2);
		shcl_upgraded up;
		if (shcl_upgrade_file(file, NULL, 0, &up, NULL, NULL) != SHCL_UPGRADE_OK) fail(at, "upgrade_file");
		if (!up.backup || !file_is(up.backup, UP_V2)) fail(at, "backup");
		shcl_upgraded_free(&up);
		up = shcl_upgrade(UP_V2, strlen(UP_V2), NULL, 0);
		if (!file_is(file, up.text)) fail(at, "file text");
		shcl_upgraded_free(&up);
		if (shcl_upgrade_file(file, NULL, 0, &up, NULL, NULL) != SHCL_UPGRADE_OK || !up.current) fail(at, "again");
		shcl_upgraded_free(&up);
		dir_clear(udir);
	}
	test_id("ddmmp", "upgrade_file_never_writes_over_a_backup");
	{
		char udir[256], file[320], backup[320], none[320], amb[320];
		up_dir(udir, sizeof udir, "taken");
		snprintf(file, sizeof file, "%s/f.shcl", udir);
		snprintf(backup, sizeof backup, "%s/f" UP_TAG ".shcl", udir);
		put_file(file, UP_V2);
		put_file(backup, "x\n");
		shcl_upgraded up; char *why = NULL;
		if (shcl_upgrade_file(file, NULL, 1, &up, &why, NULL) != SHCL_UPGRADE_BACKUP_TAKEN || !why || strncmp(why, backup, strlen(backup)) != 0) fail("upgrade_taken", why ? why : "not refused");
		free(why); why = NULL;
		shcl_upgraded_free(&up);
		if (!file_is(file, UP_V2)) fail("upgrade_taken", "the file changed");
		if (!file_is(backup, "x\n")) fail("upgrade_taken", "the backup changed");
		/* Nothing at the path, and text that reads two ways, write nothing. */
		snprintf(none, sizeof none, "%s/none.shcl", udir);
		if (shcl_upgrade_file(none, NULL, 1, &up, NULL, NULL) != SHCL_UPGRADE_NOT_FOUND) fail("upgrade_taken", "none");
		shcl_upgraded_free(&up);
		snprintf(amb, sizeof amb, "%s/amb.shcl", udir);
		put_file(amb, "a: x,y\nb: \"q\n");
		pin_mtime(amb, up_sep1);
		if (shcl_upgrade_file(amb, NULL, 1, &up, NULL, NULL) != SHCL_UPGRADE_AMBIGUOUS || up.ambiguous != 1) fail("upgrade_taken", "amb");
		shcl_upgraded_free(&up);
		if (dir_entries(udir) != 3) fail("upgrade_taken", "entries");
		dir_clear(udir);
	}
	test_id("de4bd", "write_backup_refuses_a_swapped_file_and_text");
	{
		/* The file and its text are both strings, and swapped they wrote a
		   backup named after the text, read the text's length from the path,
		   and returned OK (2026101807501110). */
		char udir[256], file[320], text[320], sub[320];
		up_dir(udir, sizeof udir, "swap");
		snprintf(file, sizeof file, "%s/f.shcl", udir);
		/* Read as a path the text names a spot in udir, so a backup made of
		   it would show there. */
		snprintf(text, sizeof text, "%s/port: 80\nhost: x\n", udir);
		/* On the heap at its own length, so a read past it shows under ASan. */
		size_t flen = strlen(file);
		char *fheap = (char *)malloc(flen + 1);
		if (!fheap) abort();
		memcpy(fheap, file, flen + 1);
		char *name = NULL, *why = NULL;
		shcl_upgrade_error r = shcl_write_backup(text, fheap, strlen(text), 3, &name, &why, NULL);
		free(fheap);
		if (r == SHCL_UPGRADE_OK) fail("backup_swapped", name ? name : "not refused");
#ifndef _WIN32
		/* A newline is no part of a windows name, so the create refuses it there. */
		if (r != SHCL_UPGRADE_NOT_FOUND || !why || strncmp(why, text, strlen(text)) != 0) fail("backup_swapped", why ? why : "not NotFound");
#endif
		free(name); free(why); name = NULL; why = NULL;
		if (dir_entries(udir) != 0) fail("backup_swapped", "entries");
		snprintf(sub, sizeof sub, "%s/d", udir);
#ifdef _WIN32
		if (_mkdir(sub) != 0) fail("backup_swapped", "mkdir failed");
#else
		if (mkdir(sub, 0700) != 0) fail("backup_swapped", "mkdir failed");
#endif
		shcl_write_status wst = SHCL_WRITE_OK;
		if (shcl_write_backup(sub, "x: 1\n", 5, 3, &name, &why, &wst) != SHCL_UPGRADE_IO || wst != SHCL_WRITE_IS_DIRECTORY) fail("backup_swapped", why ? why : "directory");
		free(name); free(why);
		if (dir_entries(udir) != 1) fail("backup_swapped", "entries after the directory");
		dir_clear(udir);
		DIR *left = opendir(udir);
		if (left) { closedir(left); fail("backup_swapped", "its folder is left behind"); }
	}
	test_id("de02x", "from_v2_refuses_a_conversion_that_keeps_an_error");
	{
		/* The next run with from_v2 would read the fresh text by 2.x rules
		   again, and the 2.x escape on line 1 would grow each time
		   (2026101515372401). So nothing is made, with a Format line or not.
		   Line 2 is a name 2.0 refused, whose block it didn't open, so it is
		   the line named first since 2026112913584407, and the fixed text
		   mends it too. */
		const char *v2 = "\"k\xe2\x97\x89Q\xe2\x97\x89\": 1\n'C:\\': ~~~\n\tx\n\t~~~\nport: 8\xe3\x80\x80" "080\n";
		shcl_upgraded up = shcl_upgrade(v2, strlen(v2), "2.0", 1);
		if (up.current || !up_is(&up, v2) || up.lost != 0 || up.errors_left_n != 1 || up.errors_left[0] != 2) fail("upgrade_left", "2.x file");
		int e025 = 0;
		for (size_t i = 0; up.diagnostics && i < shcl_diag_count(up.diagnostics); i++)
			e025 |= !strcmp(shcl_diag_code(up.diagnostics, i), "E025") && shcl_diag_line(up.diagnostics, i) == 5;
		if (!e025) fail("upgrade_left", "no E025 on line 5");
		shcl_upgraded_free(&up);
		const char *stuck = "a: 1\nb 2\n##    Format   3\n";
		up = shcl_upgrade(stuck, strlen(stuck), "2.0", 1);
		if (up.current || !up_is(&up, stuck) || up.errors_left_n != 1 || up.errors_left[0] != 2 || !up.diagnostics) fail("upgrade_left", "stuck");
		shcl_upgraded_free(&up);
		/* Without from_v2 a stamped file is current, and nothing would read
		   the fresh text as 2.x again. */
		up = shcl_upgrade(stuck, strlen(stuck), NULL, 1);
		if (!up.current || up.errors_left) fail("upgrade_left", "stuck without from_v2");
		shcl_upgraded_free(&up);
		/* With the line fixed it converts, and the second run leaves it alone. */
		const char *fixed = "\"k\xe2\x97\x89Q\xe2\x97\x89\": 1\n'C:\\\\': ~~~\n\tx\n\t~~~\nport: \"8\xe3\x80\x80" "080\"\n";
		up = shcl_upgrade(fixed, strlen(fixed), "2.0", 1);
		shcl_doc *fresh = shcl_parse(up.text, up.len);
		if (up.current || up.errors_left || !fresh || shcl_error_count(fresh) != 0) fail("upgrade_left", "fixed");
		shcl_free(fresh);
		shcl_upgraded again = shcl_upgrade(up.text, up.len, "2.0", 1);
		if (!again.current) fail("upgrade_left", "fixed: the fresh text is not current");
		shcl_upgraded_free(&again);
		shcl_upgraded_free(&up);
		/* shcl_upgrade_file writes nothing, no backup either. */
		char udir[256], file[320];
		up_dir(udir, sizeof udir, "left");
		snprintf(file, sizeof file, "%s/f.shcl", udir);
		put_file(file, v2);
		char *why = NULL;
		const char *want = ": line(s) 2 would still have an error once converted from 2.x; nothing written";
		if (shcl_upgrade_file(file, "2.0", 1, &up, &why, NULL) != SHCL_UPGRADE_ERRORS_LEFT || up.errors_left_n != 1 || up.errors_left[0] != 2
			|| !why || strlen(why) < strlen(want) || strcmp(why + strlen(why) - strlen(want), want) != 0 || strncmp(why, file, strlen(file)) != 0)
			fail("upgrade_left", why ? why : "not refused");
		free(why);
		shcl_upgraded_free(&up);
		if (!file_is(file, v2)) fail("upgrade_left", "the file changed");
		if (dir_entries(udir) != 1) fail("upgrade_left", "entries");
		dir_clear(udir);
	}
	test_id("debk8", "a_block_kept_at_the_top_names_this_format_too");
	{
		/* The lone stamp comes off, and the block kept above the first field's
		   child named another format, which the fresh text then read as its
		   own (2026102309053667). Since 2026110312163203 the highest line
		   decides, so this file names format 4 and is left alone. */
		const char *top = "a: 1\n##    Format   3\n##\n## This config file format is SHCL.\n##    Format   4\n   b\n";
		if (shcl_format_version(top, strlen(top)) != 4) fail("upgrade_kept_top", "input");
		shcl_upgraded up = shcl_upgrade(top, strlen(top), "2.0", 1);
		if (!up.current || up.errors_left || up.ambiguous) fail("upgrade_kept_top", "made over");
		else if (up.len != strlen(top) || memcmp(up.text, top, up.len) != 0) fail("upgrade_kept_top", "text changed");
		shcl_upgraded_free(&up);
		/* shcl_set_banner takes the same path. */
		const char *sb = "a: 1\n##    Format   3\n##\n## This config file format is SHCL.\n##    Format   4\n   b: 2\n";
		shcl_doc *d = shcl_parse(sb, strlen(sb));
		if (!d) fail("upgrade_kept_top", "parse");
		else {
			shcl_set_banner(d, 1);
			shcl_str c = shcl_to_canonical(d);
			if (shcl_format_version(c.p, c.n) != 3) fail("upgrade_kept_top", "set_banner names another format");
			shcl_free(d);
		}
	}
	test_id("dej5b", "upgrade_keeps_each_line_where_it_was");
	{
		/* Blank lines and a raw block on its field's line stay put, so a line
		   number in the old file names the same line in the fresh one
		   (2026102620591101). */
		const char *lines = "\n\nt:\n\taliases: a, b\n\n\n\nu: ~~~\nraw\n~~~\nw: 2\n";
		const char *want = "\n\nt:\n\taliases: [a, b]\n\n\n\nu: ~~~\nraw\n~~~\nw: 2\n";
		for (int v2 = 1; v2 >= 0; v2--) {
			shcl_upgraded up = shcl_upgrade(lines, strlen(lines), v2_from(v2), 1);
			if (up.current || up.errors_left_n) fail("upgrade_keeps_lines", "not made over");
			else if (up.len < strlen(want) || memcmp(up.text, want, strlen(want)) != 0) fail("upgrade_keeps_lines", "lines moved");
			else {
				shcl_upgraded again = shcl_upgrade(up.text, up.len, NULL, 1);
				if (!again.current) fail("upgrade_keeps_lines", "a second run made it over again");
				shcl_upgraded_free(&again);
			}
			shcl_upgraded_free(&up);
		}
	}
#undef UP_V2
#undef UP_TAG

#ifdef _WIN32
	/* Windows-only, and wine cannot show either one: it maps onto a filesystem
	   with no MAX_PATH and follows a unix symlink before the API ever sees it.
	   The hosted windows job is where these are judged. */
	test_id("dc475", "save_through_a_long_path");
	{
		/* A path past MAX_PATH. The narrow and wide file calls both refuse one
		   unless it has the \\?\ prefix, so a save through a deep tree used
		   to fail on windows and work everywhere else. */
		char lp[1024], real_short[320]; size_t ln = 0;
		snprintf(real_short, sizeof real_short, "%s/shcl-short-%ld.shcl", tmp_root(), (long)getpid());
		size_t lbase = (size_t)snprintf(lp, sizeof lp, "%s/shcl-lp-%ld", tmp_root(), (long)getpid());
		ln = lbase;
		mkdir_long(lp);
		for (int i = 0; i < 12 && ln < sizeof lp - 64; i++) {
			ln += (size_t)snprintf(lp + ln, sizeof lp - ln, "/dddddddddddddddddddddddd%02d", i);
			mkdir_long(lp);
		}
		ln += (size_t)snprintf(lp + ln, sizeof lp - ln, "/cfg.shcl");
		if (ln <= MAX_PATH) fail("longpath", "the fixture path is not past MAX_PATH");
		/* The prefix is the mechanism, and wine's filesystem has no MAX_PATH to
		   refuse the path without it, so the spelling is asserted directly. */
		char *lr = shcl_resolve_target(lp);
		if (!lr || strncmp(lr, "\\\\?\\", 4) != 0) fail("longpath", "a path past MAX_PATH did not take the long-path prefix");
		free(lr);
		char *sr = shcl_resolve_target(real_short);
		if (!sr || strncmp(sr, "\\\\?\\", 4) == 0) fail("longpath", "a short path took the long-path prefix");
		free(sr);
		shcl_doc *ld = shcl_parse("a: 1\n", 5);
		if (shcl_save_file(ld, lp, NULL) != SHCL_SAVE_OK) fail("longpath", "save refused a path past MAX_PATH");
		/* Through the library, which is what has to add the prefix: the
		   runner's own reader is plain fopen and would refuse the path. */
		size_t rn = 0; shcl_file_status lst; char *rt = shcl_read_file(lp, 0, &rn, &lst);
		if (!rt || lst != SHCL_FILE_CLEAN || !stamped_is((shcl_str){rt, rn}, "a: 1\n"))
			fail("longpath", "the long path did not read back");
		free(rt);
		if (shcl_set_int(ld, "a", 1, 2) == SHCL_SET_OK && shcl_save_file(ld, lp, NULL) != SHCL_SAVE_OK)
			fail("longpath", "a rewrite of a path past MAX_PATH failed");
		shcl_free(ld);
		remove_long(lp);
		/* Up to the fixture's own root and no further: the walk is what removes
		   the tree, and one step too many would be someone else's directory. */
		for (ln = strlen(lp); ln > lbase; ) {
			while (ln > lbase && lp[ln] != '/') ln--;
			lp[ln] = '\0';
			rmdir_long(lp);
			if (ln > lbase) ln--;
		}
	}
	test_id("dc476", "winlink");
	{
		/* A save through a link replaces what the link points at, not the link.
		   An unprivileged symlink needs developer mode, so a runner without it
		   skips rather than failing on the setup. */
		char sdir[256], real[320], link[320];
		snprintf(sdir, sizeof sdir, "%s/shcl-link-%ld", tmp_root(), (long)getpid());
		if (_mkdir(sdir) != 0) fail("winlink", "mkdir failed");
		snprintf(real, sizeof real, "%s/real.shcl", sdir);
		snprintf(link, sizeof link, "%s/link.shcl", sdir);
		FILE *sf = fopen(real, "wb");
		if (!sf || fputs("a: 1\n", sf) == EOF || fclose(sf) != 0) fail("winlink", "seed write failed");
		wchar_t *wl = shcl_widen(link), *wr = shcl_widen(real);
		int made = wl && wr && CreateSymbolicLinkW(wl, wr, 0x2 /* ALLOW_UNPRIVILEGED_CREATE */);
		/* Wine reports success and creates nothing, so the attribute is what
		   says a link is really there. Without the privilege, so does windows. */
		if (made) {
			DWORD la = GetFileAttributesW(wl);
			made = la != INVALID_FILE_ATTRIBUTES && (la & FILE_ATTRIBUTE_REPARSE_POINT);
		}
		if (!made) { test_skip(); printf("conformance: winlink skipped (no symlink)\n"); }
		else {
			/* Loaded through the link, since a save over bytes the document
			   never read is refused (2026110613470307). */
			shcl_file_status lst;
			shcl_doc *sd = shcl_load_file(link, &lst);
			if (!sd || lst != SHCL_FILE_CLEAN || shcl_set_int(sd, "a", 1, 2) != SHCL_SET_OK) fail("winlink", "load through the link failed");
			else if (shcl_save_file(sd, link, NULL) != SHCL_SAVE_OK) fail("winlink", "save through the link failed");
			shcl_free(sd);
			size_t rn; char *rt = read_file(real, &rn);
			if (!rt || !stamped_is((shcl_str){rt, rn}, "a: 2\n")) fail("winlink", "the save did not reach the link's target");
			free(rt);
			DWORD a = GetFileAttributesW(wl);
			if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_REPARSE_POINT))
				fail("winlink", "the save replaced the link with a regular file");
			remove(link);
		}
		free(wl); free(wr);
		remove(real); _rmdir(sdir);
	}
	test_id("dd24q", "windangle");
	{
		/* 20260923 item 8: a read through a dangling link created a file where
		   the link pointed and deleted it again, the save side's probe. If the
		   delete failed, an empty file stayed and the next load read it as an
		   empty document. The directory's write time is what the create and
		   delete leave behind, so it is set back first and must not move. */
		char sdir[256], link[320];
		snprintf(sdir, sizeof sdir, "%s/shcl-dangle-%ld", tmp_root(), (long)getpid());
		if (_mkdir(sdir) != 0) fail("windangle", "mkdir failed");
		snprintf(link, sizeof link, "%s/link.shcl", sdir);
		wchar_t *wl = shcl_widen(link), *wd = shcl_widen(sdir);
		int made = wl && wd && CreateSymbolicLinkW(wl, L"gone.shcl", 0x2 /* ALLOW_UNPRIVILEGED_CREATE */);
		if (made) {
			DWORD la = GetFileAttributesW(wl);
			made = la != INVALID_FILE_ATTRIBUTES && (la & FILE_ATTRIBUTE_REPARSE_POINT);
		}
		if (!made) { test_skip(); printf("conformance: windangle skipped (no symlink)\n"); }
		else {
			FILETIME old_t = { 0x6C0D8000u, 0x01C0A6A4u }; /* early 2001 */
			FILETIME now_t;
			HANDLE dh = CreateFileW(wd, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			                        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
			if (dh == INVALID_HANDLE_VALUE || !SetFileTime(dh, NULL, NULL, &old_t)) fail("windangle", "could not set the directory's time");
			shcl_file_status st;
			shcl_doc *ld = shcl_load_file(link, &st);
			if (st != SHCL_FILE_NOT_FOUND) fail("windangle", "a read through a dangling link did not say not found");
			shcl_free(ld);
			if (dh != INVALID_HANDLE_VALUE) {
				if (!GetFileTime(dh, NULL, NULL, &now_t)) fail("windangle", "could not read the directory's time");
				else if (CompareFileTime(&now_t, &old_t) != 0) fail("windangle", "a read through a dangling link created a file");
				CloseHandle(dh);
			}
			wchar_t gone[320];
			swprintf(gone, sizeof gone / sizeof *gone, L"%ls\\gone.shcl", wd);
			if (GetFileAttributesW(gone) != INVALID_FILE_ATTRIBUTES) fail("windangle", "a read through a dangling link left a file");
			DeleteFileW(gone);
			remove(link);
		}
		free(wl); free(wd);
		_rmdir(sdir);
	}
	test_id("dd526", "windsave");
	{
		/* A save through a dangling link creates the file it points at and
		   keeps the link, as on POSIX. The windows resolve could not open the
		   link, fell through to its own name, and published a regular file over
		   it with the target never created. */
		char sdir[256], link[320];
		snprintf(sdir, sizeof sdir, "%s/shcl-dsave-%ld", tmp_root(), (long)getpid());
		if (_mkdir(sdir) != 0) fail("windsave", "mkdir failed");
		snprintf(link, sizeof link, "%s/link.shcl", sdir);
		wchar_t *wl = shcl_widen(link), *wd = shcl_widen(sdir);
		int made = wl && wd && CreateSymbolicLinkW(wl, L"gone.shcl", 0x2 /* ALLOW_UNPRIVILEGED_CREATE */);
		if (made) {
			DWORD la = GetFileAttributesW(wl);
			made = la != INVALID_FILE_ATTRIBUTES && (la & FILE_ATTRIBUTE_REPARSE_POINT);
		}
		if (!made) { test_skip(); printf("conformance: windsave skipped (no symlink)\n"); }
		else {
			shcl_doc *sd = shcl_parse("a: 1\n", 5);
			if (shcl_save_file(sd, link, NULL) != SHCL_SAVE_OK) fail("windsave", "save through a dangling link failed");
			shcl_free(sd);
			DWORD a = GetFileAttributesW(wl);
			if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_REPARSE_POINT))
				fail("windsave", "the save replaced the link with a regular file");
			char gone[320];
			snprintf(gone, sizeof gone, "%s/gone.shcl", sdir);
			size_t rn; char *rt = read_file(gone, &rn);
			if (!rt || rn != 5 + sizeof SHCL_STAMP_LINE || memcmp(rt, "a: 1\n" SHCL_STAMP_LINE "\n", rn) != 0) fail("windsave", "file not created behind the link");
			free(rt);
			remove(gone);
			remove(link);
		}
		free(wl); free(wd);
		_rmdir(sdir);
	}
#endif

	// A default form writes where the field is missing, empty or does not read
	// as its type, and keeps a value it replaces above the field as a comment
	// with a note. A raw block stays (RAW_BLOCK), an array on a field with
	// lines under it is refused as from the plain setter, and the value is
	// judged first. The typed read decides, at the document's strictness, so
	// `$5` is an int only when loose. A second call writes nothing, and the
	// canonical text is a fixpoint. Same table in every runner.
	test_id("ddrne", "default_fills_what_does_not_read");
	{
		static const char dtext[] = "port: abc  # the port\nempty:\ngood: 8080\nlist: [80, 443]\nflag: maybe\nports: 80\nwords: a\nscript:\n\t```sh\n\techo hi\n\t```\nsrv:\n\tk: 1\nn: $5\n";
#define DNOTE(line, path, what) "# " line "  ## replaced by shcl when setting a default for " path ", 2026-10-04 00:15:00 PDT: not " what
		static const struct { const char *op, *path; shcl_set_status want; const char *note; int writes; } dr[] = {
			{"int-default\tport\t9", "port", SHCL_SET_OK, DNOTE("port: abc", "port", "an int"), 1},
			{"int-default\tempty\t3", "empty", SHCL_SET_OK, "", 1},
			{"int-default\tgood\t1", "good", SHCL_SET_OK, "", 0},
			{"int-default\tlist\t1", "list", SHCL_SET_OK, DNOTE("list: [80, 443]", "list", "an int"), 1},
			{"float-default\tlist\t1.5", "list", SHCL_SET_OK, DNOTE("list: [80, 443]", "list", "a float"), 1},
			{"bool-default\tflag\ttrue", "flag", SHCL_SET_OK, DNOTE("flag: maybe", "flag", "a bool"), 1},
			{"datetime-default\tport\t2026-01-02", "port", SHCL_SET_OK, DNOTE("port: abc", "port", "a datetime"), 1},
			{"int-array-default\tports\t1", "ports", SHCL_SET_OK, "", 0},
			{"int-array-default\twords\t1\t2", "words", SHCL_SET_OK, DNOTE("words: a", "words", "an int array"), 1},
			{"raw-default\tport\tsh\techo", "port", SHCL_SET_OK, DNOTE("port: abc", "port", "a raw block"), 1},
			{"int-default\tscript\t1", "script", SHCL_SET_RAW_BLOCK, "", 0},
			{"int-array-default\tscript\t1", "script", SHCL_SET_RAW_BLOCK, "", 0},
			{"string-default\tscript\tx", "script", SHCL_SET_OK, "", 0},
			{"string-default\tempty\tx", "empty", SHCL_SET_OK, "", 1},
			{"literal-default\tport\t[1, 2]", "port", SHCL_SET_OK, "", 0},
			{"int-default\tsrv\t5", "srv", SHCL_SET_OK, "", 1},
			{"int-array-default\tsrv\t1", "srv", SHCL_SET_HAS_CHILDREN, "", 0},
			{"int-default\tn\t1", "n", SHCL_SET_OK, DNOTE("n: $5", "n", "an int"), 1},
		};
#undef DNOTE
		for (size_t i = 0; i < sizeof dr / sizeof dr[0]; i++) {
			char line[128];
			shcl_doc *dd = shcl_parse(dtext, sizeof dtext - 1);
			shcl_str before = shcl_to_canonical(dd);
			shcl_str *cs; size_t had = shcl_comments(dd, dr[i].path, strlen(dr[i].path), &cs);
			snprintf(line, sizeof line, "%s", dr[i].op);
			op_wrote = SHCL_SET_OK;
			try_apply_op_c(dd, line);
			if (op_wrote != dr[i].want) { fprintf(stderr, "FAIL default_fills: %s gave %s\n", dr[i].op, shcl_set_status_name(op_wrote)); nfail++; }
			shcl_str after = shcl_to_canonical(dd);
			int wrote = after.n != before.n || memcmp(after.p, before.p, after.n) != 0;
			if (wrote != dr[i].writes) { fprintf(stderr, "FAIL default_fills: %s wrote %d:\n%.*s", dr[i].op, wrote, (int)after.n, after.p); nfail++; }
			size_t nc = shcl_comments(dd, dr[i].path, strlen(dr[i].path), &cs);
			if (!dr[i].note[0]) { if (nc != had) { fprintf(stderr, "FAIL default_fills: %s added a comment\n", dr[i].op); nfail++; } }
			else if (nc != had + 1 || cs[had].n != strlen(dr[i].note) || memcmp(cs[had].p, dr[i].note, cs[had].n) != 0) {
				fprintf(stderr, "FAIL default_fills: %s note %.*s\n", dr[i].op, nc > had ? (int)cs[had].n : 0, nc > had ? cs[had].p : ""); nfail++;
			}
			shcl_doc *db = shcl_parse(after.p, after.n);
			shcl_str back = shcl_to_canonical(db);
			if (back.n != after.n || memcmp(back.p, after.p, after.n) != 0) { fprintf(stderr, "FAIL default_fills: %s is not a fixpoint\n", dr[i].op); nfail++; }
			snprintf(line, sizeof line, "%s", dr[i].op); try_apply_op_c(dd, line);
			snprintf(line, sizeof line, "%s", dr[i].op); try_apply_op_c(db, line);
			shcl_str a2 = shcl_to_canonical(dd), b2 = shcl_to_canonical(db);
			if (a2.n != after.n || memcmp(a2.p, after.p, after.n) != 0 || b2.n != after.n || memcmp(b2.p, after.p, after.n) != 0) { fprintf(stderr, "FAIL default_fills: %s a second call wrote\n", dr[i].op); nfail++; }
			shcl_free(db); shcl_free(dd);
		}
		shcl_doc *nan = shcl_parse(dtext, sizeof dtext - 1);
		shcl_str nb = shcl_to_canonical(nan);
		if (shcl_set_float_default(nan, "port", 4, NAN) != SHCL_SET_NOT_FINITE) fail("default_fills", "NaN over a bad value");
		shcl_str na = shcl_to_canonical(nan);
		if (na.n != nb.n || memcmp(na.p, nb.p, na.n) != 0) fail("default_fills", "a refused NaN wrote");
		shcl_free(nan);
		shcl_doc *loose = shcl_parse_with(dtext, sizeof dtext - 1, SHCL_LOOSE);
		shcl_str lb = shcl_to_canonical(loose);
		if (shcl_set_int_default(loose, "n", 1, 1) != SHCL_SET_OK) fail("default_fills", "loose $5 refused");
		shcl_str la = shcl_to_canonical(loose);
		if (la.n != lb.n || memcmp(la.p, lb.p, la.n) != 0 || shcl_read_int(loose, "n", 1).status != SHCL_GOOD) fail("default_fills", "loose $5 was replaced");
		shcl_free(loose);
	}
	// A replaced line kept as a comment goes through the save that keeps
	// lines, `fmt` and a reload unchanged, and a run of the same defaults on
	// the saved text writes nothing. Same fixture in every runner.
	test_id("ddrnj", "default_replace_round_trips");
	{
		static const char rtext[] = "srv:\n    Port:   abc     # keep\n    other: 1\nlist:\n  - 80\n  - x  # ex\nn: 5\n";
		static const char *const rops[] = {"int-default\tsrv.port\t9", "int-array-default\tlist\t1\t2", "int-default\tn\t7"};
		static const char rwant[] = "srv:\n    # port: abc  ## replaced by shcl when setting a default for srv.port, 2026-10-04 00:15:00 PDT: not an int\n    Port:   9     # keep\n    other: 1\n# ex\n# list: [80, x]  ## replaced by shcl when setting a default for list, 2026-10-04 00:15:00 PDT: not an int array\nlist:\n    - 1\n    - 2\nn: 5\n## SHCL format 3.0\n";
		char line[128];
		shcl_doc *rd = shcl_parse_keep_lines(rtext, sizeof rtext - 1, SHCL_STANDARD);
		for (size_t i = 0; i < 3; i++) { snprintf(line, sizeof line, "%s", rops[i]); apply_op_c(rd, line); }
		int kept = 0;
		shcl_str saved = text_kept(rd, &kept);
		if (!kept || saved.n != sizeof rwant - 1 || memcmp(saved.p, rwant, saved.n) != 0) { fprintf(stderr, "FAIL default_round_trip: kept %d:\n%.*s", kept, (int)saved.n, saved.p); nfail++; }
		shcl_str canon = shcl_to_canonical(rd);
		shcl_doc *r1 = shcl_parse(saved.p, saved.n), *r2 = shcl_parse(canon.p, canon.n);
		shcl_str c1 = shcl_to_canonical(r1), c2 = shcl_to_canonical(r2);
		if (c1.n != canon.n || memcmp(c1.p, canon.p, canon.n) != 0 || c2.n != canon.n || memcmp(c2.p, canon.p, canon.n) != 0) fail("default_round_trip", "reload or fmt changed it");
		shcl_doc *rb = shcl_parse_keep_lines(saved.p, saved.n, SHCL_STANDARD);
		for (size_t i = 0; i < 3; i++) { snprintf(line, sizeof line, "%s", rops[i]); apply_op_c(rb, line); }
		int kept2 = 0;
		shcl_str again = text_kept(rb, &kept2);
		if (!kept2 || again.n != saved.n || memcmp(again.p, saved.p, saved.n) != 0) fail("default_round_trip", "a second run wrote");
		shcl_str *cs; size_t nc = shcl_comments(rb, "srv.port", 8, &cs);
		if (nc != 1 || cs[0].n < 20 || memcmp(cs[0].p, "# port: abc  ## replaced", 24) != 0) fail("default_round_trip", "the note is not the field's comment");
		shcl_read_i64_arr ra = shcl_read_int_array(rb, "list", 4);
		if (shcl_get_int_or(rb, "srv.port", 8, 0) != 9 || ra.status != SHCL_GOOD || ra.n != 2 || ra.values[0] != 1 || ra.values[1] != 2) fail("default_round_trip", "reads after the round trip");
		shcl_free(rb); shcl_free(r1); shcl_free(r2); shcl_free(rd);
	}

	/* shcl_read_named_schema reads a Schema line by check's rules: from the
	   config's directory, or the working directory when the path has none; a
	   URL is never fetched; only a regular file is read, and none over 16 MiB.
	   The CLI's check is this call, so its rows in cli-regress pin the same
	   rules. Same fixture in every runner. */
	test_id("ddrna", "read_named_schema_follows_check_rules");
	{
		char nd[256], ncfg[300], np[400], nline[600];
		snprintf(nd, sizeof nd, "%s/shcl-namedschema-%ld", tmp_root(), (long)getpid());
		snprintf(ncfg, sizeof ncfg, "%s/cfg.shcl", nd);
#ifdef _WIN32
		if (_mkdir(nd) != 0) fail("named_schema", "mkdir failed");
		snprintf(np, sizeof np, "%s/sub", nd);
		if (_mkdir(np) != 0) fail("named_schema", "mkdir failed");
#else
		if (mkdir(nd, 0700) != 0) fail("named_schema", "mkdir failed");
		snprintf(np, sizeof np, "%s/sub", nd);
		if (mkdir(np, 0700) != 0) fail("named_schema", "mkdir failed");
#endif
		snprintf(np, sizeof np, "%s/s.shcl", nd); put_file(np, "field: port\n");
		snprintf(np, sizeof np, "%s/bad.shcl", nd); put_file(np, "a: \xff\n");
		snprintf(np, sizeof np, "%s/big.shcl", nd);
		{
			size_t bn = ((size_t)16 << 20) + 1;
			char *big = (char *)malloc(bn);
			// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
			FILE *bf = fopen(np, "wb");
			if (big && bf) { memset(big, 'a', bn); fwrite(big, 1, bn, bf); }
			else fail("named_schema", "big file");
			if (bf) fclose(bf);
			free(big);
		}
#define NAMED(ref, file) (snprintf(nline, sizeof nline, "a: 1\n##    Schema   %s\n", (ref)), shcl_read_named_schema(nline, strlen(nline), (file)))
		shcl_named_schema nr = NAMED("s.shcl", ncfg);
		snprintf(np, sizeof np, "%s/s.shcl", nd);
		if (nr.status != SHCL_SCHEMA_GOOD || strcmp(nr.text, "field: port\n") != 0 || nr.len != 12 || strcmp(nr.path, np) != 0
		    || nr.path_len != strlen(np) || nr.line != 2 || nr.message_len != 0 || nr.message[0])
			fail("named_schema", "good");
		shcl_named_schema_free(&nr);
		shcl_named_schema_free(&nr);
		nr = NAMED(np, "cfg.shcl");
		if (nr.status != SHCL_SCHEMA_GOOD || strcmp(nr.path, np) != 0) fail("named_schema", "absolute");
		shcl_named_schema_free(&nr);

		nr = shcl_read_named_schema("a: 1\n", 5, ncfg);
		if (nr.status != SHCL_SCHEMA_NOT_FOUND || nr.path_len != 0 || nr.line != 0 || !nr.text || !nr.message) fail("named_schema", "no line");
		shcl_named_schema_free(&nr);
		nr = shcl_read_named_schema("##    Schema\na: 1\n", 18, ncfg);
		if (nr.status != SHCL_SCHEMA_EMPTY || nr.path_len != 0 || nr.line != 1) fail("named_schema", "empty");
		shcl_named_schema_free(&nr);

		nr = NAMED("https://example.com/s.shcl", ncfg);
		if (nr.status != SHCL_SCHEMA_URL || strcmp(nr.path, "https://example.com/s.shcl") != 0 || nr.len != 0 || !nr.message_len)
			fail("named_schema", "url");
		shcl_named_schema_free(&nr);

		const char *nfiles[] = {"cfg.shcl", "-", "", NULL};
		for (size_t i = 0; i < 4; i++) {
			nr = NAMED("gone.shcl", nfiles[i]);
			if (nr.status != SHCL_SCHEMA_FILE_NOT_FOUND || strcmp(nr.path, "./gone.shcl") != 0) fail("named_schema", "relative to the working directory");
			shcl_named_schema_free(&nr);
		}
		nr = NAMED("gone.shcl", ncfg);
		snprintf(np, sizeof np, "%s/gone.shcl: ", nd);
		if (nr.status != SHCL_SCHEMA_FILE_NOT_FOUND || strncmp(nr.message, np, strlen(np)) != 0) fail("named_schema", "gone");
		shcl_named_schema_free(&nr);

		struct { const char *ref; shcl_schema_status want; } ncases[] = {
			{"sub", SHCL_SCHEMA_IS_DIRECTORY}, {"big.shcl", SHCL_SCHEMA_TOO_LARGE}, {"bad.shcl", SHCL_SCHEMA_UNREADABLE},
#ifdef _WIN32
			{"NUL", SHCL_SCHEMA_NOT_REGULAR},
			{"//host/share/s.shcl", SHCL_SCHEMA_NETWORK_PATH}, {"\\\\host\\share\\s.shcl", SHCL_SCHEMA_NETWORK_PATH},
			{"\\??\\C:\\s.shcl", SHCL_SCHEMA_NETWORK_PATH},
#else
			{"/dev/null", SHCL_SCHEMA_NOT_REGULAR}, {"fifo", SHCL_SCHEMA_NOT_REGULAR}, {"//host/share/s.shcl", SHCL_SCHEMA_FILE_NOT_FOUND},
#endif
		};
#ifndef _WIN32
		snprintf(np, sizeof np, "%s/fifo", nd);
		if (mkfifo(np, 0600) != 0) fail("named_schema", "mkfifo failed");
#endif
		for (size_t i = 0; i < sizeof ncases / sizeof *ncases; i++) {
			nr = NAMED(ncases[i].ref, ncfg);
			if (nr.status != ncases[i].want) { fail("named_schema", ncases[i].ref); fprintf(stderr, "  got %s\n", shcl_schema_status_name(nr.status)); }
#ifdef _WIN32
			if (ncases[i].want == SHCL_SCHEMA_NETWORK_PATH && strcmp(nr.path, ncases[i].ref) != 0) fail("named_schema", "network path as written");
#endif
			shcl_named_schema_free(&nr);
		}
		/* A path that comes off of a file can hold a NUL, which no open can take. */
		static const char nul_line[] = "##    Schema   s.shcl\0x\n";
		nr = shcl_read_named_schema(nul_line, sizeof nul_line - 1, ncfg);
		if (nr.status != SHCL_SCHEMA_UNREADABLE || nr.path_len != strlen(nd) + 9 || nr.message_len <= nr.path_len) fail("named_schema", "nul");
		shcl_named_schema_free(&nr);
#undef NAMED
		if (strcmp(shcl_schema_status_name(SHCL_SCHEMA_FILE_NOT_FOUND), "FileNotFound") != 0) fail("named_schema", "names");
		const char *nnames[] = {"s.shcl", "bad.shcl", "big.shcl", "fifo"};
		for (size_t i = 0; i < 4; i++) { snprintf(np, sizeof np, "%s/%s", nd, nnames[i]); remove(np); }
		snprintf(np, sizeof np, "%s/sub", nd);
#ifdef _WIN32
		_rmdir(np); _rmdir(nd);
#else
		rmdir(np); rmdir(nd);
#endif
	}

	test_id("ddrn6", "kind_reads_say_what_is_there");
	// shcl_kind and shcl_read_kind: what the value at a path is, from the
	// stored form, with the status shcl_read_line gives. Same fixture in every
	// runner.
	{
		const char *kt = "name: demo\nquoted: \"\"\ntags: [a, b]\none: [80]\nnone: []\nlist:\n\t- x\n\t- y\nnotes:\n\t~~~sql\n\tselect 1\n\t~~~\nblank:\nsite: a\n\tport: 1\nsite: b\nsrv:\n\thost: h\nlog: [x] y\n\tlevel: 1\n";
		shcl_doc *kd = shcl_parse(kt, strlen(kt));
		shcl_read_value_kind kr = shcl_read_kind(kd, "name", 4);
		if (kr.value != SHCL_KIND_SCALAR || kr.status != SHCL_GOOD) fail("kind_reads", "read_kind(name)");
		// `[80]` and `[]` are arrays though a scalar read takes them, and a
		// section header or a line kept for its value is empty.
		static const struct { const char *path; shcl_value_kind want; } kgood[] = {
			{"quoted", SHCL_KIND_SCALAR}, {"tags", SHCL_KIND_ARRAY}, {"one", SHCL_KIND_ARRAY},
			{"none", SHCL_KIND_ARRAY}, {"list", SHCL_KIND_ARRAY}, {"notes", SHCL_KIND_RAW},
			{"blank", SHCL_KIND_EMPTY}, {"srv", SHCL_KIND_EMPTY}, {"srv.host", SHCL_KIND_SCALAR},
			{"site(0)", SHCL_KIND_SCALAR}, {"site(0).port", SHCL_KIND_SCALAR}, {"log", SHCL_KIND_EMPTY},
			{"log.level", SHCL_KIND_SCALAR},
		};
		for (size_t i = 0; i < sizeof kgood / sizeof kgood[0]; i++) {
			const char *p = kgood[i].path; size_t n = strlen(p);
			kr = shcl_read_kind(kd, p, n);
			if (kr.value != kgood[i].want || kr.status != SHCL_GOOD) fail("kind_reads", p);
			if (shcl_kind(kd, p, n) != kgood[i].want) fail("kind_reads", p);
		}
		static const struct { const char *path; shcl_status want; } kmiss[] = {
			{"site", SHCL_MULTIPLE}, {"site(*)", SHCL_MULTIPLE}, {"site(*).port", SHCL_MULTIPLE},
			{"*", SHCL_MULTIPLE}, {"nope", SHCL_NOT_FOUND}, {"site(1).port", SHCL_NOT_FOUND},
			{"site(2)", SHCL_NOT_FOUND}, {"site[0].port", SHCL_BAD_PATH}, {"site(.port", SHCL_BAD_PATH},
			{"site..port", SHCL_BAD_PATH}, {"", SHCL_BAD_PATH}, {"user name", SHCL_BAD_PATH},
			{"site.port: 1", SHCL_BAD_PATH}, {"h:p", SHCL_BAD_PATH},
		};
		for (size_t i = 0; i < sizeof kmiss / sizeof kmiss[0]; i++) {
			const char *p = kmiss[i].path; size_t n = strlen(p);
			kr = shcl_read_kind(kd, p, n);
			if (kr.value != SHCL_KIND_EMPTY || kr.status != kmiss[i].want) fail("kind_reads", p);
			if (shcl_kind(kd, p, n) != SHCL_KIND_EMPTY) fail("kind_reads", p);
		}
		if (strcmp(shcl_value_kind_name(SHCL_KIND_EMPTY), "Empty") || strcmp(shcl_value_kind_name(SHCL_KIND_SCALAR), "Scalar")
			|| strcmp(shcl_value_kind_name(SHCL_KIND_ARRAY), "Array") || strcmp(shcl_value_kind_name(SHCL_KIND_RAW), "Raw"))
			fail("kind_reads", "shcl_value_kind_name");
		if (SHCL_KIND_EMPTY != 0 || SHCL_KIND_SCALAR != 1 || SHCL_KIND_ARRAY != 2 || SHCL_KIND_RAW != 3) fail("kind_reads", "order");
		shcl_doc *kfresh = shcl_parse(kt, strlen(kt));
		shcl_str kc1 = shcl_to_canonical(kd), kc2 = shcl_to_canonical(kfresh);
		if (kc1.n != kc2.n || memcmp(kc1.p, kc2.p, kc1.n)) fail("kind_reads", "a kind read changed the document");
		shcl_free(kfresh);
		// A node a setter built has the kind its setter wrote, and no line.
		const int64_t kone[] = {1};
		if (shcl_set_int(kd, "built", 5, 1) != SHCL_SET_OK) fail("kind_reads", "set built");
		if (shcl_set_int_array(kd, "arr", 3, kone, 1) != SHCL_SET_OK) fail("kind_reads", "set arr");
		if (shcl_set_raw(kd, "body", 4, "x", 1, "", 0) != SHCL_SET_OK) fail("kind_reads", "set body");
		if (shcl_set_comment(kd, "note", 4, "# c", 3) != SHCL_SET_OK) fail("kind_reads", "set note");
		if (shcl_set_int(kd, "blank", 5, 2) != SHCL_SET_OK) fail("kind_reads", "set blank");
		static const struct { const char *path; shcl_value_kind want; } kset[] = {
			{"built", SHCL_KIND_SCALAR}, {"arr", SHCL_KIND_ARRAY}, {"body", SHCL_KIND_RAW},
			{"note", SHCL_KIND_EMPTY}, {"blank", SHCL_KIND_SCALAR},
		};
		for (size_t i = 0; i < sizeof kset / sizeof kset[0]; i++) {
			const char *p = kset[i].path;
			kr = shcl_read_kind(kd, p, strlen(p));
			if (kr.value != kset[i].want || kr.status != SHCL_GOOD) fail("kind_reads", p);
		}
		if (shcl_read_line(kd, "built", 5).value != 0) fail("kind_reads", "line(built)");
		shcl_free(kd);
	}
	test_id("ddyej", "format_diagnostic_is_the_cli_line");
	// shcl_format_diagnostic gives the CLI's stderr line. Same fixture in
	// every runner; the prose is each binding's own.
	{
		const char *ft = "a: 1\nb: [x\n";
		shcl_doc *fdoc = shcl_parse(ft, strlen(ft));
		shcl_str fm = shcl_diag_message(fdoc, 0);
		size_t fn = 0;
		char *fs = shcl_format_diagnostic(shcl_diag_line(fdoc, 0), shcl_diag_severity(fdoc, 0), shcl_diag_code(fdoc, 0), fm, &fn);
		const char *fhead = "line 2: Error: E019 ";
		size_t fhn = strlen(fhead);
		if (!fm.n || fn != fhn + fm.n || memcmp(fs, fhead, fhn) || memcmp(fs + fhn, fm.p, fm.n) || fs[fn] || strlen(fs) != fn)
			fail("format_diagnostic", fs);
		free(fs);
		shcl_free(fdoc);
		static const struct { size_t line; shcl_severity sev; const char *code, *msg, *want; } fcases[] = {
			{4, SHCL_SEV_HINT, "H001", "", "line 4: Hint: H001"},
			{1, SHCL_SEV_ERROR, "V090", "z", "schema line 1: Error: V090 z"},
			{3, SHCL_SEV_ERROR, "V091", "x y", "schema line 3: Error: V091 x y"},
			{2, SHCL_SEV_ERROR, "V092", "z", "schema line 2: Error: V092 z"},
			{6, SHCL_SEV_ERROR, "V093", "z", "schema line 6: Error: V093 z"},
			{8, SHCL_SEV_ERROR, "V094", "z", "schema line 8: Error: V094 z"},
			{7, SHCL_SEV_ERROR, "V095", "z", "schema line 7: Error: V095 z"},
			{0, SHCL_SEV_ERROR, "V096", "z", "line 0: Error: V096 z"},
			{0, SHCL_SEV_ERROR, "V097", "z", "line 0: Error: V097 z"},
			{0, SHCL_SEV_ERROR, "V099", "z", "line 0: Error: V099 z"},
			{5, SHCL_SEV_ERROR, "V001", "z", "line 5: Error: V001 z"},
		};
		for (size_t i = 0; i < sizeof fcases / sizeof fcases[0]; i++) {
			shcl_str m; m.p = fcases[i].msg; m.n = strlen(fcases[i].msg);
			fs = shcl_format_diagnostic(fcases[i].line, fcases[i].sev, fcases[i].code, m, NULL);
			if (strcmp(fs, fcases[i].want)) fail("format_diagnostic", fs);
			free(fs);
		}
		// A NUL in the message comes through, counted.
		shcl_str nul; nul.p = "a\0b"; nul.n = 3;
		fs = shcl_format_diagnostic(1, SHCL_SEV_ERROR, "E001", nul, &fn);
		if (fn != 23 || memcmp(fs, "line 1: Error: E001 a\0b", 24)) fail("format_diagnostic", "NUL");
		free(fs);
		if (strcmp(shcl_severity_name(SHCL_SEV_ERROR), "Error") || strcmp(shcl_severity_name(SHCL_SEV_HINT), "Hint"))
			fail("format_diagnostic", "shcl_severity_name");
	}
	test_id("ddyfq", "format_value_is_the_setters_text");
	/* shcl_format_value is the text shcl_set_string writes after `k: ` in a
	   fresh document, NULL exactly where shcl_set_string refuses, and it reads
	   back as the text it was handed. Over the setter soup, the review's
	   examples and the typed setters' texts. Same fixture in every runner,
	   plus a byte that is not UTF-8, which C leaves to its caller. */
	{
		static const char *const soup[] = { "\"", "'", "\\", "#", ",", "[", "]", "\r", "\n", " ", "\t", "\xc2\xa0", "a" };
		const size_t nsoup = sizeof soup / sizeof soup[0];
		for (size_t ai = 0; ai <= nsoup; ai++) for (size_t bi = 0; bi < (ai == 0 ? 1u : nsoup + 1); bi++) {
			char in[8]; size_t inn = 0;
			if (ai) { size_t l = strlen(soup[ai - 1]); memcpy(in, soup[ai - 1], l); inn = l; }
			if (ai && bi) { size_t l = strlen(soup[bi - 1]); memcpy(in + inn, soup[bi - 1], l); inn += l; }
			fv_check(in, inn);
		}
		/* The review's examples, thousands numbers, and the typed setters'
		   texts. */
		static const char *const extra[] = {
			"2020", "@null", "1,200", "a.b", "-x", "He said \"hi\", it's", "`#FF8800`", "`",
			"$1,200", "1,200.50", "-1,200", "80,443", "rw,noatime", "2026-07-12T14:30", "-0.5",
			"true", "\xe2\x97\x89", ("a\xe2\x97\x89NEWLINE\xe2\x97\x89" "b"), "x\xe2\x80\x8by", "\xff",
		};
		for (size_t i = 0; i < sizeof extra / sizeof extra[0]; i++) fv_check(extra[i], strlen(extra[i]));
		/* Bare where shcl_quote_segment quotes them. */
		shcl_doc *qd = shcl_parse("", 0);
		static const char *const bare[] = { "2020", "@null", "1,200", "a.b", "-x" };
		for (size_t i = 0; i < sizeof bare / sizeof bare[0]; i++) {
			size_t n = 0, bn = strlen(bare[i]);
			char *v = shcl_format_value(bare[i], bn, &n);
			shcl_str q = shcl_quote_segment(qd, bare[i], bn);
			if (!v || strcmp(v, bare[i]) || (q.n == bn && !memcmp(q.p, bare[i], bn))) fail("format_value", bare[i]);
			free(v);
		}
		shcl_free(qd);
		static const struct { const char *in, *want; } spelled[] = {
			{ "He said \"hi\", it's", "\"He said \xe2\x97\x89" "DOUBLE_QUOTE\xe2\x97\x89hi\xe2\x97\x89" "DOUBLE_QUOTE\xe2\x97\x89, it's\"" },
			{ "`#FF8800`", "\"`#FF8800`\"" },
		};
		for (size_t i = 0; i < sizeof spelled / sizeof spelled[0]; i++) {
			char *v = shcl_format_value(spelled[i].in, strlen(spelled[i].in), NULL);
			if (!v || strcmp(v, spelled[i].want)) fail("format_value", spelled[i].in);
			free(v);
		}
		/* The typed setters write their value's text the way
		   shcl_set_string would. */
		shcl_doc *td = shcl_parse("", 0);
		if (shcl_set_int(td, "k", 1, -2020) != SHCL_SET_OK) fail("format_value", "set_int");
		fv_typed(td, "-2020", "set_int");
		td = shcl_parse("", 0);
		if (shcl_set_float(td, "k", 1, 0.1) != SHCL_SET_OK) fail("format_value", "set_float");
		char fb[SHCL_FLOAT_BUF]; fb[shcl_format_float(0.1, fb)] = 0;
		fv_typed(td, fb, "set_float");
		td = shcl_parse("", 0);
		if (shcl_set_bool(td, "k", 1, 1) != SHCL_SET_OK) fail("format_value", "set_bool");
		fv_typed(td, "true", "set_bool");
		shcl_datetime fdt;
		if (!shcl_parse_datetime("2026-07-12T14:30", 16, &fdt)) fail("format_value", "parse_datetime");
		td = shcl_parse("", 0);
		if (shcl_set_datetime(td, "k", 1, &fdt) != SHCL_SET_OK) fail("format_value", "set_datetime");
		char db[SHCL_DT_BUF]; db[shcl_datetime_str(&fdt, db)] = 0;
		fv_typed(td, db, "set_datetime");
		char *dv = shcl_format_value(db, strlen(db), NULL);
		if (!dv || strcmp(dv, "\"2026-07-12T14:30\"")) fail("format_value", "datetime quoted");
		free(dv);
	}
	test_id("de18q", "quote_segment_selects_a_held_value");
	/* spec.md: `name(` + shcl_quote_segment(value) + `)` picks the instance
	   holding that value, numbers included, where site(0) is the first
	   instance. Over the spec's examples and the setter soup, each value
	   written with shcl_format_value under one name (2026101514324720). Same
	   fixture in every runner. */
	{
		static const char *const soup[] = { "\"", "'", "\\", "#", ",", "[", "]", "\r", "\n", " ", "\t", "\xc2\xa0", "a" };
		static const char *const spec[] = { "first", "0", "2020", "@null", "a.b", "1,200", "-x", "a b", "x)", "(y", "a=b", "*", "true", "1.5", "2026-07-12" };
		const size_t nsoup = sizeof soup / sizeof soup[0], nspec = sizeof spec / sizeof spec[0];
		char held[256][16];
		size_t nheld = 0, tn = 0, tcap = 1;
		char *text = malloc(tcap);
		if (!text) fail("quote_segment selector", "out of memory");
		for (size_t i = 0; text && i < nspec + 1 + nsoup + nsoup * nsoup; i++) {
			char in[16] = { 0 };
			if (i < nspec) {
				memcpy(in, spec[i], strlen(spec[i]));
			} else if (i > nspec) {
				size_t k = i - nspec - 1;
				if (k < nsoup) {
					memcpy(in, soup[k], strlen(soup[k]));
				} else {
					size_t a = (k - nsoup) / nsoup, b = (k - nsoup) % nsoup, al = strlen(soup[a]);
					memcpy(in, soup[a], al);
					memcpy(in + al, soup[b], strlen(soup[b]));
				}
			}
			int dup = 0;
			for (size_t h = 0; h < nheld; h++) dup |= !strcmp(held[h], in);
			size_t fn = 0;
			char *f = dup ? NULL : shcl_format_value(in, strlen(in), &fn);
			if (!f) continue;
			while (tn + fn + 8 > tcap) {
				char *grown = realloc(text, tcap * 2);
				if (!grown) { fail("quote_segment selector", "out of memory"); free(f); free(text); text = NULL; break; }
				text = grown; tcap *= 2;
			}
			if (!text) break;
			memcpy(text + tn, "site: ", 6); memcpy(text + tn + 6, f, fn); text[tn + 6 + fn] = '\n';
			tn += fn + 7;
			free(f);
			memcpy(held[nheld++], in, sizeof in);
		}
		if (text) {
			shcl_doc *sd = shcl_parse(text, tn);
			if (shcl_count(sd, "site", 4) != nheld) fail("quote_segment selector", "site count");
			shcl_read_str first = shcl_read_string(sd, "site(0)", 7);
			if (first.value.n != 5 || memcmp(first.value.p, "first", 5)) fail("quote_segment selector", "site(0) is not the first instance");
			for (size_t h = 0; h < nheld; h++) {
				size_t hn = strlen(held[h]);
				shcl_str q = shcl_quote_segment(sd, held[h], hn);
				char path[64];
				if (q.n + 7 > sizeof path) { fail("quote_segment selector", held[h]); continue; }
				memcpy(path, "site(", 5); memcpy(path + 5, q.p, q.n); path[5 + q.n] = ')';
				size_t pn = q.n + 6;
				shcl_read_str r = shcl_read_string(sd, path, pn);
				if (shcl_count(sd, path, pn) != 1 || r.status != SHCL_GOOD || r.value.n != hn || memcmp(r.value.p, held[h], hn))
					fail("quote_segment selector", held[h]);
			}
			shcl_free(sd);
			free(text);
		}
	}
	test_id("ddyky", "format_array_is_the_setters_text");
	/* shcl_format_array is the text shcl_set_string_array writes after `k: `
	   in a fresh document, NULL exactly where shcl_set_string_array refuses,
	   and it reads back as the texts it was handed. Each text of the
	   format_value fixture alone and after another element, all of them at
	   once, and none; an element is shcl_format_value's text but for a
	   thousands number, which brackets quote; and the typed array setters'
	   texts. Same fixture in every runner, plus a byte that is not UTF-8. */
	{
		static const char *const soup[] = { "\"", "'", "\\", "#", ",", "[", "]", "\r", "\n", " ", "\t", "\xc2\xa0", "a" };
		static const char *const extra[] = {
			"2020", "@null", "1,200", "a.b", "-x", "He said \"hi\", it's", "`#FF8800`", "`",
			"$1,200", "1,200.50", "-1,200", "80,443", "rw,noatime", "2026-07-12T14:30", "-0.5",
			"true", "\xe2\x97\x89", ("a\xe2\x97\x89NEWLINE\xe2\x97\x89" "b"), "x\xe2\x80\x8by", "\xff",
		};
		const size_t nsoup = sizeof soup / sizeof soup[0], nextra = sizeof extra / sizeof extra[0];
		static const char *const thousands[] = { "1,200", "$1,200", "1,200.50", "-1,200", "80,443" };
		size_t ntexts = 0;
		char texts[(13 + 1) * (13 + 1) + 20][8];
		size_t tlens[(13 + 1) * (13 + 1) + 20];
		for (size_t ai = 0; ai <= nsoup; ai++) for (size_t bi = 0; bi < (ai == 0 ? 1u : nsoup + 1); bi++) {
			size_t inn = 0;
			if (ai) { size_t l = strlen(soup[ai - 1]); memcpy(texts[ntexts], soup[ai - 1], l); inn = l; }
			if (ai && bi) { size_t l = strlen(soup[bi - 1]); memcpy(texts[ntexts] + inn, soup[bi - 1], l); inn += l; }
			tlens[ntexts++] = inn;
		}
		size_t nsouped = ntexts;
		for (size_t i = 0; i < ntexts; i++) {
			const char *av[2] = { "x", texts[i] };
			size_t al[2] = { 1, tlens[i] };
			fa_check(av + 1, al + 1, 1);
			fa_check(av, al, 2);
		}
		size_t xlens[sizeof extra / sizeof extra[0]];
		for (size_t i = 0; i < nextra; i++) {
			xlens[i] = strlen(extra[i]);
			const char *av[2] = { "x", extra[i] };
			size_t al[2] = { 1, xlens[i] };
			fa_check(av + 1, al + 1, 1);
			fa_check(av, al, 2);
		}
		fa_check(extra, xlens, nextra);
		fa_check(NULL, NULL, 0);
		/* One element is shcl_format_value's text in brackets, but for a
		   thousands number. */
		for (size_t i = 0; i < nsouped + nextra; i++) {
			const char *t = i < nsouped ? texts[i] : extra[i - nsouped];
			size_t tn = i < nsouped ? tlens[i] : xlens[i - nsouped];
			size_t eln = 0, onen = 0;
			char *el = shcl_format_array(&t, &tn, 1, &eln), *one = shcl_format_value(t, tn, &onen);
			if (el && one) {
				int thou = 0;
				for (size_t k = 0; k < sizeof thousands / sizeof thousands[0]; k++) thou |= tn == strlen(thousands[k]) && !memcmp(t, thousands[k], tn);
				if (thou ? (onen != tn || memcmp(one, t, tn) || eln != tn + 4 || el[0] != '[' || el[1] != '"' || memcmp(el + 2, t, tn) || el[tn + 2] != '"' || el[tn + 3] != ']')
				         : (eln != onen + 2 || el[0] != '[' || memcmp(el + 1, one, onen) || el[onen + 1] != ']'))
					fa_fail("one element is not format_value's text", t, tn);
			}
			free(el); free(one);
		}
		static const struct { const char *in[4]; size_t n; const char *want; } spelled[] = {
			{ { NULL }, 0, "[]" },
			{ { "80" }, 1, "[80]" },
			{ { "80", "a b", "1,200", "@null" }, 4, "[80, \"a b\", \"1,200\", @null]" },
		};
		for (size_t i = 0; i < sizeof spelled / sizeof spelled[0]; i++) {
			size_t sl[4] = { 0 };
			for (size_t k = 0; k < spelled[i].n; k++) sl[k] = strlen(spelled[i].in[k]);
			char *v = shcl_format_array(spelled[i].in, sl, spelled[i].n, NULL);
			if (!v || strcmp(v, spelled[i].want)) fail("format_array", spelled[i].want);
			free(v);
		}
		/* The typed array setters write their values' texts the way
		   shcl_set_string_array would. */
		shcl_doc *td = shcl_parse("", 0);
		static const int64_t ints[] = { -2020, 80 };
		if (shcl_set_int_array(td, "k", 1, ints, 2) != SHCL_SET_OK) fail("format_array", "set_int_array");
		static const char *const intt[] = { "-2020", "80" };
		fa_typed(td, intt, 2, "set_int_array");
		td = shcl_parse("", 0);
		static const double fl[] = { 0.1 };
		if (shcl_set_float_array(td, "k", 1, fl, 1) != SHCL_SET_OK) fail("format_array", "set_float_array");
		char fb[SHCL_FLOAT_BUF]; fb[shcl_format_float(0.1, fb)] = 0;
		const char *flt[1] = { fb };
		fa_typed(td, flt, 1, "set_float_array");
		td = shcl_parse("", 0);
		static const int bools[] = { 1, 0 };
		if (shcl_set_bool_array(td, "k", 1, bools, 2) != SHCL_SET_OK) fail("format_array", "set_bool_array");
		static const char *const boolt[] = { "true", "false" };
		fa_typed(td, boolt, 2, "set_bool_array");
		shcl_datetime fdt;
		if (!shcl_parse_datetime("2026-07-12T14:30", 16, &fdt)) fail("format_array", "parse_datetime");
		td = shcl_parse("", 0);
		if (shcl_set_datetime_array(td, "k", 1, &fdt, 1) != SHCL_SET_OK) fail("format_array", "set_datetime_array");
		char db[SHCL_DT_BUF]; db[shcl_datetime_str(&fdt, db)] = 0;
		const char *dtt[1] = { db };
		fa_typed(td, dtt, 1, "set_datetime_array");
		size_t dbn = strlen(db);
		char *dv = shcl_format_array(dtt, &dbn, 1, NULL);
		if (!dv || strcmp(dv, "[\"2026-07-12T14:30\"]")) fail("format_array", "datetime quoted");
		free(dv);
	}
	test_id("dfya5", "set_stacked_beside_an_e028_line_keeps_its_fields");
	/* shcl_set_stacked on the first of 2 same-valued array siblings, when
	   the second has fields under it (an E028 line), leaves the list in
	   brackets, so the text reloads with the same paths. Same fixture in
	   every runner. */
	{
		static const char src[] = "dup: [v]\ndup: [v]\n\tx: 1\n\tq: 1\n";
		shcl_doc *d = shcl_parse_keep_lines(src, sizeof src - 1, SHCL_STANDARD);
		if (shcl_set_stacked(d, "dup(0)", 6, 1) != SHCL_SET_OK) fail("set_stacked e028", "status");
		shcl_str *wp, *gp;
		size_t wn = shcl_paths(d, &wp);
		if (wn != 3 || wp[1].n != 5 || memcmp(wp[1].p, "dup.x", 5) || wp[2].n != 5 || memcmp(wp[2].p, "dup.q", 5)) fail("set_stacked e028", "edited paths");
		shcl_str canon = shcl_to_canonical(d);
		for (int pass = 0; pass < 2; pass++) {
			int kept = 0;
			shcl_str t = pass ? text_kept(d, &kept) : canon;
			shcl_doc *b = shcl_parse(t.p, t.n);
			size_t bn = shcl_paths(b, &gp);
			int same = bn == wn;
			for (size_t i = 0; same && i < wn; i++) same = gp[i].n == wp[i].n && !memcmp(gp[i].p, wp[i].p, wp[i].n);
			if (!same) fail("set_stacked e028", pass ? "kept text reloads as another tree" : "canonical text reloads as another tree");
			shcl_free(b);
		}
		static const char bad[] = "dup:\n\t- v";
		for (size_t i = 0; i + sizeof bad - 1 <= canon.n; i++) if (!memcmp(canon.p + i, bad, sizeof bad - 1)) fail("set_stacked e028", "stacked");
		shcl_free(d);
	}
	test_id("dftxa", "set_stacked_writes_the_list_stacked");
	/* shcl_set_stacked writes a list one `- ` item per line, later array
	   setters keep it, and off, an empty list, a merge and an empty binding
	   of its name put it in brackets. A path with no list changes nothing.
	   Same fixture in every runner. */
	{
#define SK(what, ok) do { if (!(ok)) fail("set_stacked", what); } while (0)
		static const char st[] = "state:\n\tfirst-run-done: true\n";
		shcl_doc *d = shcl_parse(st, sizeof st - 1);
		const char *favs[] = { "/home/me/a long folder", "C:\\dir, with a comma", "x # not a comment", "[brackets]" };
		size_t flens[4];
		for (size_t i = 0; i < 4; i++) flens[i] = strlen(favs[i]);
		SK("set favorites", shcl_set_string_array(d, "state.favorites", 15, favs, flens, 4) == SHCL_SET_OK);
		SK("stack favorites", shcl_set_stacked(d, "state.favorites", 15, 1) == SHCL_SET_OK);
		SK("stacked text", sk_canon(d, "state:\n\tfirst-run-done: true\n\tfavorites:\n\t\t- \"/home/me/a long folder\"\n\t\t- \"C:\\dir, with a comma\"\n\t\t- \"x # not a comment\"\n\t\t- \"[brackets]\"\n", 0));
		SK("fixpoint", sk_fixpoint(d));
		{
			shcl_read_str_arr r = shcl_read_string_array(d, "state.favorites", 15);
			int same = r.status == SHCL_GOOD && r.n == 4;
			for (size_t i = 0; same && i < 4; i++) same = r.values[i].n == flens[i] && !memcmp(r.values[i].p, favs[i], flens[i]);
			SK("read back", same);
		}
		/* A later set keeps it stacked, one element and another type too. */
		const int64_t eighty = 80, onetwo[2] = { 1, 2 };
		SK("set 80", shcl_set_int_array(d, "state.favorites", 15, &eighty, 1) == SHCL_SET_OK);
		SK("still stacked", sk_canon(d, "\tfavorites:\n\t\t- 80\n", 1));
		SK("off", shcl_set_stacked(d, "state.favorites", 15, 0) == SHCL_SET_OK);
		SK("bracketed", sk_canon(d, "\tfavorites: [80]\n", 1));
		/* An empty list writes as [] either way, and the next set is in
		   brackets. */
		SK("on again", shcl_set_stacked(d, "state.favorites", 15, 1) == SHCL_SET_OK);
		SK("set empty", shcl_set_int_array(d, "state.favorites", 15, NULL, 0) == SHCL_SET_OK);
		SK("on empty", shcl_set_stacked(d, "state.favorites", 15, 1) == SHCL_SET_OK);
		SK("set 1 2", shcl_set_int_array(d, "state.favorites", 15, onetwo, 2) == SHCL_SET_OK);
		SK("bracketed after empty", sk_canon(d, "\tfavorites: [1, 2]\n", 1));
		/* No list there: Ok, and nothing changes. A wildcard is refused. */
		SK("scalar", shcl_set_stacked(d, "state.first-run-done", 20, 1) == SHCL_SET_OK);
		SK("missing", shcl_set_stacked(d, "nope", 4, 1) == SHCL_SET_OK);
		SK("not made", !shcl_exists(d, "nope", 4));
		SK("unchanged", sk_canon(d, "state:\n\tfirst-run-done: true\n\tfavorites: [1, 2]\n", 0));
		SK("wildcard", shcl_set_stacked(d, "state(*)", 8, 1) == SHCL_SET_WILDCARD);
		shcl_free(d);
		/* A list after an empty binding of its name stays in brackets. */
		static const char et[] = "a:\na: [1, 2]\nb: [3, 4]\nb:\n";
		shcl_doc *e = shcl_parse(et, sizeof et - 1);
		SK("a(1)", shcl_set_stacked(e, "a(1)", 4, 1) == SHCL_SET_OK);
		SK("b(0)", shcl_set_stacked(e, "b(0)", 4, 1) == SHCL_SET_OK);
		SK("empty binding text", sk_canon(e, "a:\na: [1, 2]\nb:\n\t- 3\n\t- 4\nb:\n", 0));
		SK("empty binding fixpoint", sk_fixpoint(e));
		shcl_free(e);
		/* A merge puts it back in brackets, after an earlier merge too. */
		shcl_doc *m = shcl_parse("k: [1, 2]\n", 10), *o1 = shcl_parse("j: 1\n", 5), *o2 = shcl_parse("j: 2\n", 5);
		shcl_merge(m, o1);
		SK("stack merged", shcl_set_stacked(m, "k", 1, 1) == SHCL_SET_OK);
		SK("merged stacked", sk_canon(m, "k:\n\t- 1\n\t- 2\n", 2));
		shcl_merge(m, o2);
		SK("merge brackets", sk_canon(m, "k: [1, 2]\n", 2));
		shcl_free(o2); shcl_free(o1); shcl_free(m);
		/* Off for a list the file stacked: the comment among its items goes
		   above. */
		static const char lt[] = "k:\n\t- 1\n\t# note\n\t- 2\n";
		shcl_doc *s = shcl_parse(lt, sizeof lt - 1);
		SK("off loaded", shcl_set_stacked(s, "k", 1, 0) == SHCL_SET_OK);
		SK("off loaded text", sk_canon(s, "# note\nk: [1, 2]\n", 0));
		shcl_free(s);
#undef SK
	}
	test_id("dekkm", "a_save_over_a_file_changed_since_the_load_is_refused");
	{
		/* A save over the file a load read refuses when another program changed
		   it since, writes nothing, and writes with force. A save over a file
		   the document never read, a parse's included, is refused the same way,
		   and nothing at the path is written (2026102910482342,
		   2026110613470307, 2026110907535001). Same fixture in every runner. */
		const char *at = "changed";
		char cdir[256], f[320], n[320], other[320], renamed[320];
		up_dir(cdir, sizeof cdir, "changed");
		snprintf(f, sizeof f, "%s/f.shcl", cdir);
		snprintf(n, sizeof n, "%s/new.shcl", cdir);
		snprintf(other, sizeof other, "%s/other.shcl", cdir);
		snprintf(renamed, sizeof renamed, "%s/renamed.shcl", cdir);
		shcl_save_options force = {0}, keep_force = {0};
		force.force = 1;
		keep_force.keep_lines = keep_force.force = 1;
		put_file(f, "a: 1\n");
		shcl_doc *doc = shcl_load_file(f, NULL);
		(void)shcl_set_int(doc, "a", 1, 2);
		put_file(f, "a: 9\n");
		shcl_write_status why = SHCL_WRITE_OTHER;
		if (shcl_save_file(doc, f, &why) != SHCL_SAVE_CHANGED || why != SHCL_WRITE_OK) fail(at, "save");
		if (shcl_save_file_lossy(doc, f, NULL) != SHCL_SAVE_CHANGED) fail(at, "lossy save");
		if (!file_is(f, "a: 9\n")) fail(at, "a refused save wrote");
		int k = 1;
		if (shcl_save_file_with(doc, f, force, &k, NULL) != SHCL_SAVE_OK || k) fail(at, "forced save");
		if (!file_is(f, "a: 2\n" SHCL_STAMP_LINE "\n")) fail(at, "forced save text");
		/* The next save is checked against what that one wrote. */
		(void)shcl_set_int(doc, "a", 1, 3);
		if (shcl_save_file(doc, f, NULL) != SHCL_SAVE_OK) fail(at, "save after own save");
		if (!file_is(f, "a: 3\n" SHCL_STAMP_LINE "\n")) fail(at, "save after own save text");
		/* The same bytes written again are no change. */
		put_file(f, "a: 3\n" SHCL_STAMP_LINE "\n");
		if (shcl_save_file(doc, f, NULL) != SHCL_SAVE_OK) fail(at, "save over the same bytes");
		shcl_free(doc);

		/* The line-keeping save, and a link to the file, are checked too. */
		put_file(f, "a: 1 # one\n");
		shcl_doc *kept = shcl_load_file_keep_lines(f, SHCL_STANDARD, NULL);
		(void)shcl_set_int(kept, "a", 1, 2);
		put_file(f, "a: 9 # nine\n");
		if (shcl_save_file_keep_lines(kept, f, NULL, NULL) != SHCL_SAVE_CHANGED) fail(at, "keep save");
#ifndef _WIN32
		char link[320];
		snprintf(link, sizeof link, "%s/link.shcl", cdir);
		if (symlink(f, link) != 0) fail(at, "symlink failed");
		if (shcl_save_file_keep_lines(kept, link, NULL, NULL) != SHCL_SAVE_CHANGED) fail(at, "keep save through a link");
#endif
		if (!file_is(f, "a: 9 # nine\n")) fail(at, "a refused keep save wrote");
		k = 0;
		if (shcl_save_file_with(kept, f, keep_force, &k, NULL) != SHCL_SAVE_OK || !k) fail(at, "forced keep save");
		if (!file_is(f, "a: 2 # one\n" SHCL_STAMP_LINE "\n")) fail(at, "forced keep save text");
		shcl_free(kept);

		/* Nothing at the path is no bytes to lose, so a file gone since the load
		   is written back, and a save-as to a new name is written, as an editor
		   writes them (2026110907535001). A file made where none was is a
		   change. */
		shcl_doc *gone = shcl_load_file(f, NULL);
		(void)shcl_set_int(gone, "a", 1, 4);
		remove(f);
		if (shcl_save_file(gone, f, NULL) != SHCL_SAVE_OK) fail(at, "save over a removed file");
		if (!file_is(f, "a: 4  # one\n" SHCL_STAMP_LINE "\n")) fail(at, "save over a removed file text");
		if (shcl_save_file(gone, renamed, NULL) != SHCL_SAVE_OK) fail(at, "save to a new name");
		if (!file_is(renamed, "a: 4  # one\n" SHCL_STAMP_LINE "\n")) fail(at, "save to a new name text");
		shcl_file_status st = SHCL_FILE_CLEAN;
		shcl_doc *fresh = shcl_load_file(n, &st);
		if (st != SHCL_FILE_NOT_FOUND) fail(at, "status, want NotFound");
		(void)shcl_set_int(fresh, "a", 1, 1);
		put_file(n, "b: 2\n");
		if (shcl_save_file(fresh, n, NULL) != SHCL_SAVE_CHANGED) fail(at, "save over a file made since");
		if (!file_is(n, "b: 2\n")) fail(at, "a refused save over a file made since wrote");
		remove(n);
		if (shcl_save_file(fresh, n, NULL) != SHCL_SAVE_OK) fail(at, "save where nothing is again");
		if (!file_is(n, "a: 1\n" SHCL_STAMP_LINE "\n")) fail(at, "save where nothing is again text");
		shcl_free(fresh);
#ifdef _WIN32
		/* A file that is there resolves to its long name, and one that is not
		   once resolved through a short folder name such as RUNNER~1, so a
		   removed or new file went unchecked when TEMP had one. Through the
		   folder's short name both ways, whatever TEMP is. */
		{
			wchar_t *wl = shcl_widen(cdir), ws[600];
			char sdir[1200];
			DWORD sn = wl ? GetShortPathNameW(wl, ws, 600) : 0;
			free(wl);
			if (sn > 0 && sn < 600 && WideCharToMultiByte(CP_UTF8, 0, ws, -1, sdir, (int)sizeof sdir, NULL, NULL) > 0) {
				char sf[1300], sn2[1300];
				snprintf(sf, sizeof sf, "%s\\short.shcl", sdir);
				snprintf(sn2, sizeof sn2, "%s\\shortnew.shcl", sdir);
				put_file(sf, "a: 1\n");
				shcl_doc *sg = shcl_load_file(sf, NULL);
				remove(sf);
				if (shcl_save_file(sg, sf, NULL) != SHCL_SAVE_OK) fail(at, "save over a removed file, short name");
				if (!file_is(sf, "a: 1\n" SHCL_STAMP_LINE "\n")) fail(at, "save over a removed file text, short name");
				shcl_free(sg);
				remove(sf);
				shcl_doc *snew = shcl_load_file(sn2, NULL);
				put_file(sn2, "b: 2\n");
				if (shcl_save_file(snew, sn2, NULL) != SHCL_SAVE_CHANGED) fail(at, "save over a file made since, short name");
				if (!file_is(sn2, "b: 2\n")) fail(at, "a refused save over a file made since wrote, short name");
				shcl_free(snew);
				remove(sn2);
			}
		}
		/* A load through a dangling link creates nothing, and still knows the
		   file the link names, through the link or not. */
		{
			char dl[320], dt[320];
			snprintf(dl, sizeof dl, "%s/dlink.shcl", cdir);
			snprintf(dt, sizeof dt, "%s/dtarget.shcl", cdir);
			wchar_t *wdl = shcl_widen(dl);
			int made = wdl && CreateSymbolicLinkW(wdl, L"dtarget.shcl", 0x2 /* ALLOW_UNPRIVILEGED_CREATE */);
			if (made) {
				DWORD la = GetFileAttributesW(wdl);
				made = la != INVALID_FILE_ATTRIBUTES && (la & FILE_ATTRIBUTE_REPARSE_POINT);
				if (!made) remove(dl);
			}
			free(wdl);
			if (made) {
				shcl_file_status dst = SHCL_FILE_CLEAN;
				shcl_doc *dd = shcl_load_file(dl, &dst);
				if (dst != SHCL_FILE_NOT_FOUND) fail(at, "dangling link, want NotFound");
				shcl_file_status tst = SHCL_FILE_CLEAN;
				free(shcl_read_file(dt, 0, NULL, &tst));
				if (tst != SHCL_FILE_NOT_FOUND) fail(at, "a load through a dangling link made the file");
				(void)shcl_set_int(dd, "a", 1, 1);
				put_file(dt, "b: 2\n");
				if (shcl_save_file(dd, dl, NULL) != SHCL_SAVE_CHANGED) fail(at, "save through a dangling link, file made since");
				if (shcl_save_file(dd, dt, NULL) != SHCL_SAVE_CHANGED) fail(at, "save over a dangling link's file, made since");
				if (!file_is(dt, "b: 2\n")) fail(at, "a refused save through a link wrote");
				shcl_free(dd);
				remove(dt);
				remove(dl);
			}
		}
#endif

		/* A file the document never read is checked too: a save-as over it is
		   refused, and force writes it. The load's file still is. */
		put_file(other, "z: 0\n");
		if (shcl_save_file(gone, other, NULL) != SHCL_SAVE_CHANGED) fail(at, "save over a file never read");
		if (!file_is(other, "z: 0\n")) fail(at, "a refused save over a file never read wrote");
		if (shcl_save_file_with(gone, other, force, NULL, NULL) != SHCL_SAVE_OK) fail(at, "forced save over a file never read");
		if (shcl_save_file(gone, other, NULL) != SHCL_SAVE_OK) fail(at, "save over what it wrote");
		put_file(f, "a: 8\n");
		if (shcl_save_file(gone, f, NULL) != SHCL_SAVE_CHANGED) fail(at, "save over the load's file after one elsewhere");
		if (!file_is(f, "a: 8\n")) fail(at, "a refused save over the load's file wrote");
		/* compact keeps the record. */
		shcl_compact(gone);
		if (shcl_save_file(gone, f, NULL) != SHCL_SAVE_CHANGED) fail(at, "save over the load's file after a compact");
		shcl_free(gone);
		/* A parse read no file, so it writes only where nothing is, or over
		   what it wrote itself. */
		shcl_doc *parsed = shcl_parse("a: 5\n", 5);
		if (shcl_save_file(parsed, other, NULL) != SHCL_SAVE_CHANGED) fail(at, "save of a parse");
		if (shcl_save_file_with(parsed, other, force, NULL, NULL) != SHCL_SAVE_OK) fail(at, "forced save of a parse");
		if (!file_is(other, "a: 5\n" SHCL_STAMP_LINE "\n")) fail(at, "save of a parse text");
		remove(f);
		if (shcl_save_file(parsed, f, NULL) != SHCL_SAVE_OK) fail(at, "save of a parse where nothing is");
		if (shcl_save_file(parsed, f, NULL) != SHCL_SAVE_OK) fail(at, "save of a parse over what it wrote");
		if (!file_is(f, "a: 5\n" SHCL_STAMP_LINE "\n")) fail(at, "save of a parse where nothing is text");
		shcl_free(parsed);
		dir_clear(cdir);
	}
	test_id("detpr", "a_changed_check_knows_its_file_by_any_spelling");
	{
		/* One file gives one answer however its path is spelled: bare, `./`,
		   absolute, through a link, in a folder made after the load, through
		   `..` under a folder made after it, or by another hard link. The check
		   reads the bytes at the save path, so a file the document never read,
		   such as the same name from another working folder, is refused too. A
		   FIFO swapped in gets the write's own refusal rather than a wait, and a
		   file the check can't read is a change. Nothing at the path is no
		   change, so a file gone since the load is written back
		   (2026110312163201, 2026110312163202, 2026110613470307,
		   2026110907535001). Same fixture in every runner. */
		const char *at = "spelled";
		char sdir[256], back[1024], ah[320], al[320], an[320], sub[320], nd[320];
		up_dir(sdir, sizeof sdir, "spelled");
		snprintf(ah, sizeof ah, "%s/h.shcl", sdir);
		snprintf(al, sizeof al, "%s/sub/l.shcl", sdir);
		snprintf(an, sizeof an, "%s/new/n.shcl", sdir);
		snprintf(sub, sizeof sub, "%s/sub", sdir);
		snprintf(nd, sizeof nd, "%s/new", sdir);
#ifdef _WIN32
		int moved_in = _getcwd(back, sizeof back) && _chdir(sdir) == 0 && _mkdir("sub") == 0;
#else
		int moved_in = getcwd(back, sizeof back) && chdir(sdir) == 0 && mkdir("sub", 0700) == 0;
#endif
		if (!moved_in) fail(at, "chdir failed");
		shcl_file_status st = SHCL_FILE_CLEAN;
		/* A bare name, gone since the load, is written back, since nothing
		   there is no bytes to lose (2026110907535001). */
		put_file("i.shcl", "a: 1\n");
		shcl_doc *gone = shcl_load_file("i.shcl", NULL);
		remove("i.shcl");
		if (shcl_save_file(gone, "./i.shcl", NULL) != SHCL_SAVE_OK) fail(at, "bare, gone");
		if (!file_is("i.shcl", "a: 1\n" SHCL_STAMP_LINE "\n")) fail(at, "bare, gone: text");
		shcl_free(gone);
		/* A bare name made where the load found nothing, by any spelling. */
		shcl_doc *fresh = shcl_load_file("h.shcl", &st);
		if (st != SHCL_FILE_NOT_FOUND) fail(at, "bare, new: want NotFound");
		(void)shcl_set_int(fresh, "a", 1, 1);
		put_file("h.shcl", "b: 2\n");
		if (shcl_save_file(fresh, "h.shcl", NULL) != SHCL_SAVE_CHANGED) fail(at, "bare, new");
		if (shcl_save_file(fresh, "./h.shcl", NULL) != SHCL_SAVE_CHANGED) fail(at, "dot, new");
		if (shcl_save_file(fresh, ah, NULL) != SHCL_SAVE_CHANGED) fail(at, "absolute, new");
		if (!file_is("h.shcl", "b: 2\n")) fail(at, "a refused save over a bare name wrote");
		shcl_free(fresh);
		/* Relative at the load, absolute at the save, and the other way round. */
		put_file("sub/l.shcl", "a: 1\n");
		shcl_doc *rel = shcl_load_file("sub/l.shcl", NULL);
		shcl_doc *full = shcl_load_file(al, NULL);
		put_file("sub/l.shcl", "a: 9\n");
		if (shcl_save_file(rel, al, NULL) != SHCL_SAVE_CHANGED) fail(at, "relative then absolute");
		if (shcl_save_file(full, "sub/l.shcl", NULL) != SHCL_SAVE_CHANGED) fail(at, "absolute then relative");
		if (!file_is("sub/l.shcl", "a: 9\n")) fail(at, "a refused relative save wrote");
		shcl_free(rel);
		shcl_free(full);
		/* A folder made after the load. */
		shcl_doc *later = shcl_load_file("new/n.shcl", NULL);
#ifdef _WIN32
		if (_mkdir("new") != 0) fail(at, "mkdir new failed");
#else
		if (mkdir("new", 0700) != 0) fail(at, "mkdir new failed");
#endif
		put_file("new/n.shcl", "b: 2\n");
		if (shcl_save_file(later, an, NULL) != SHCL_SAVE_CHANGED) fail(at, "new folder");
		if (!file_is("new/n.shcl", "b: 2\n")) fail(at, "a refused save in a new folder wrote");
		shcl_free(later);
		/* The same name from another working folder is another file, one the
		   document never read, so a save over it is refused. */
		put_file("m.shcl", "a: 1\n");
		shcl_doc *moved = shcl_load_file("m.shcl", NULL);
#ifdef _WIN32
		int in_sub = _chdir("sub") == 0;
#else
		int in_sub = chdir("sub") == 0;
#endif
		if (!in_sub) fail(at, "chdir sub failed");
		put_file("m.shcl", "z: 0\n");
		if (shcl_save_file(moved, "m.shcl", NULL) != SHCL_SAVE_CHANGED) fail(at, "another folder");
		if (!file_is("m.shcl", "z: 0\n")) fail(at, "another folder text");
		shcl_free(moved);
#ifdef _WIN32
		if (_chdir(sdir) != 0) fail(at, "chdir back failed");
#else
		if (chdir(sdir) != 0) fail(at, "chdir back failed");
		/* Through a link to the folder, with nothing there at the load. */
		if (symlink("sub", "ln") != 0) fail(at, "symlink failed");
		shcl_doc *linked = shcl_load_file("ln/k.shcl", NULL);
		put_file("sub/k.shcl", "b: 2\n");
		if (shcl_save_file(linked, "sub/k.shcl", NULL) != SHCL_SAVE_CHANGED) fail(at, "link");
		if (!file_is("sub/k.shcl", "b: 2\n")) fail(at, "a refused save through a link wrote");
		shcl_free(linked);
#endif
		/* `.` and a doubled separator under a folder made after the load name
		   no other file (2026110314240418, on Windows too since 2026110408432594). */
		shcl_doc *dotted = shcl_load_file("dn/./d.shcl", NULL);
#ifdef _WIN32
		if (_mkdir("dn") != 0) fail(at, "mkdir dn failed");
#else
		if (mkdir("dn", 0700) != 0) fail(at, "mkdir dn failed");
#endif
		put_file("dn/d.shcl", "b: 2\n");
		if (shcl_save_file(dotted, "dn/d.shcl", NULL) != SHCL_SAVE_CHANGED) fail(at, "dot under a new folder");
		shcl_doc *doubled = shcl_load_file("dd//d.shcl", NULL);
#ifdef _WIN32
		if (_mkdir("dd") != 0) fail(at, "mkdir dd failed");
#else
		if (mkdir("dd", 0700) != 0) fail(at, "mkdir dd failed");
#endif
		put_file("dd/d.shcl", "b: 2\n");
		if (shcl_save_file(doubled, "dd/d.shcl", NULL) != SHCL_SAVE_CHANGED) fail(at, "doubled under a new folder");
		if (!file_is("dn/d.shcl", "b: 2\n") || !file_is("dd/d.shcl", "b: 2\n")) fail(at, "a refused save under a new folder wrote");
		shcl_free(dotted);
		shcl_free(doubled);
		dir_clear("dn");
		dir_clear("dd");
#ifndef _WIN32
		/* A missing folder named with `..` is refused, as the kernel refuses
		   it, rather than canceled as text. Windows cancels it itself. */
		shcl_doc *through = shcl_load_file("q2.shcl", NULL);
		if (shcl_save_file(through, "nodir/../q.shcl", NULL) != SHCL_SAVE_FAILED) fail(at, "missing folder");
		if (access("q.shcl", F_OK) == 0) fail(at, "missing folder: q.shcl is there");
		shcl_free(through);
		/* Loaded through it while it's missing, saved through it once another
		   program made the folder and the file. */
		shcl_file_status ust = SHCL_FILE_CLEAN;
		shcl_doc *up_through = shcl_load_file("nodir/../q.shcl", &ust);
		if (ust != SHCL_FILE_NOT_FOUND) fail(at, "up through status");
		if (mkdir("nodir", 0700) != 0) fail(at, "mkdir nodir failed");
		put_file("q.shcl", "b: 2\n");
		if (shcl_save_file(up_through, "nodir/../q.shcl", NULL) != SHCL_SAVE_CHANGED) fail(at, "up through");
		if (!file_is("q.shcl", "b: 2\n")) fail(at, "a refused save up through a new folder wrote");
		shcl_free(up_through);
		rmdir("nodir");
		/* 2 hard links are 2 paths to one set of bytes. */
		put_file("h1.shcl", "a: 1\n");
		if (link("h1.shcl", "h2.shcl") != 0) fail(at, "link failed");
		shcl_doc *hard = shcl_load_file("h1.shcl", NULL);
		put_file("h2.shcl", "a: 9\n");
		if (shcl_save_file(hard, "h1.shcl", NULL) != SHCL_SAVE_CHANGED) fail(at, "hard link");
		if (!file_is("h1.shcl", "a: 9\n")) fail(at, "a refused save over a hard link wrote");
		shcl_free(hard);
		/* A FIFO swapped in is refused as the write refuses it, with no wait. */
		put_file("f.shcl", "a: 1\n");
		shcl_doc *fifo = shcl_load_file("./f.shcl", NULL);
		remove("f.shcl");
		if (mkfifo("f.shcl", 0600) != 0) fail(at, "mkfifo failed");
		shcl_write_status why = SHCL_WRITE_OK;
		if (shcl_save_file(fifo, "./f.shcl", &why) != SHCL_SAVE_FAILED || why != SHCL_WRITE_NOT_REGULAR) fail(at, "fifo");
		shcl_free(fifo);
		/* A file the check can't read, since another program wrote it and took
		   the read bit off, is a change. Root reads it anyway, so it's only
		   asked where the read fails. */
		put_file("p.shcl", "a: 1\n");
		shcl_doc *shut = shcl_load_file("./p.shcl", NULL);
		put_file("p.shcl", "a: 9\n");
		if (chmod("p.shcl", 0200) != 0) fail(at, "chmod failed");
		FILE *probe = fopen("p.shcl", "rb");
		if (probe) fclose(probe);
		else if (shcl_save_file(shut, "./p.shcl", NULL) != SHCL_SAVE_CHANGED) fail(at, "unreadable");
		if (chmod("p.shcl", 0600) != 0) fail(at, "chmod back failed");
		if (!file_is("p.shcl", "a: 9\n")) fail(at, "a refused save over an unreadable file wrote");
		shcl_free(shut);
#endif
#ifdef _WIN32
		if (_chdir(back) != 0) fail(at, "chdir home failed");
#else
		if (chdir(back) != 0) fail(at, "chdir home failed");
#endif
		dir_clear(sub);
		dir_clear(nd);
		dir_clear(sdir);
	}
	test_id("dekmj", "a_create_only_save_refuses_a_file_already_there");
	{
		/* A create-only save refuses a file that's there, and only one of
		   several saves at once makes it. A new file takes the mode asked for,
		   whatever the umask, and one already there keeps its own
		   (2026102910482343). Same fixture in every runner. */
		const char *at = "create";
		char xdir[256], f[320], n[320];
		up_dir(xdir, sizeof xdir, "create");
		snprintf(f, sizeof f, "%s/f.shcl", xdir);
		snprintf(n, sizeof n, "%s/n.shcl", xdir);
		shcl_save_options create = {0}, forced = {0};
		create.create = 1;
		forced.create = forced.force = 1;
		shcl_doc *doc = shcl_parse("a: 1\n", 5);
		int k = 1;
		if (shcl_save_file_with(doc, f, create, &k, NULL) != SHCL_SAVE_OK || k) fail(at, "create");
		if (!file_is(f, "a: 1\n" SHCL_STAMP_LINE "\n")) fail(at, "create text");
		(void)shcl_set_int(doc, "a", 1, 2);
		shcl_write_status why = SHCL_WRITE_OTHER;
		if (shcl_save_file_with(doc, f, create, NULL, &why) != SHCL_SAVE_EXISTS || why != SHCL_WRITE_OK) fail(at, "create over a file");
		/* force is the changed check's override, not this one's. */
		if (shcl_save_file_with(doc, f, forced, NULL, NULL) != SHCL_SAVE_EXISTS) fail(at, "forced create");
		if (!file_is(f, "a: 1\n" SHCL_STAMP_LINE "\n")) fail(at, "a refused create wrote");

		/* A load that found nothing, and another program made the file since. */
		shcl_doc *fresh = shcl_load_file(n, NULL);
		(void)shcl_set_int(fresh, "a", 1, 1);
		put_file(n, "b: 2\n");
		if (shcl_save_file_with(fresh, n, create, NULL, NULL) != SHCL_SAVE_EXISTS) fail(at, "create over a file made since the load");
		if (!file_is(n, "b: 2\n")) fail(at, "a refused create over a file made since wrote");
#ifndef _WIN32
		char link[320];
		snprintf(link, sizeof link, "%s/link.shcl", xdir);
		if (symlink(n, link) != 0) fail(at, "symlink failed");
		if (shcl_save_file_with(fresh, link, create, NULL, NULL) != SHCL_SAVE_EXISTS) fail(at, "create through a link");
		/* A link to nowhere is something at the path, so where it points
		   isn't made (2026110312163207). */
		char dangling[320], nowhere[320];
		struct stat ns;
		snprintf(dangling, sizeof dangling, "%s/dangling.shcl", xdir);
		snprintf(nowhere, sizeof nowhere, "%s/nowhere.shcl", xdir);
		if (symlink(nowhere, dangling) != 0) fail(at, "symlink failed");
		if (shcl_save_file_with(fresh, dangling, create, NULL, NULL) != SHCL_SAVE_EXISTS) fail(at, "create through a link to nowhere");
		if (lstat(nowhere, &ns) == 0) fail(at, "a refused create made the file a link to nowhere names");
#else
		/* Windows makes a link only with developer mode or the right to, so
		   the link rows skip there without it (2026110408432594). */
		char link[320], dangling[320], nowhere[320];
		snprintf(link, sizeof link, "%s/link.shcl", xdir);
		snprintf(dangling, sizeof dangling, "%s/dangling.shcl", xdir);
		snprintf(nowhere, sizeof nowhere, "%s/nowhere.shcl", xdir);
		wchar_t *wl = shcl_widen(link), *wn = shcl_widen(n), *wd = shcl_widen(dangling), *wo = shcl_widen(nowhere);
		if (!wl || !wn || !wd || !wo) fail(at, "widen failed");
		else if (!CreateSymbolicLinkW(wl, wn, 0x2 /* ALLOW_UNPRIVILEGED_CREATE */)) printf("conformance: dekmj link rows skipped (no symlink)\n");
		else {
			if (shcl_save_file_with(fresh, link, create, NULL, NULL) != SHCL_SAVE_EXISTS) fail(at, "create through a link");
			if (!CreateSymbolicLinkW(wd, wo, 0x2)) fail(at, "symlink failed");
			if (shcl_save_file_with(fresh, dangling, create, NULL, NULL) != SHCL_SAVE_EXISTS) fail(at, "create through a link to nowhere");
			if (GetFileAttributesW(wo) != INVALID_FILE_ATTRIBUTES) fail(at, "a refused create made the file a link to nowhere names");
		}
		free(wl); free(wn); free(wd); free(wo);
#endif
		shcl_free(fresh);

#ifndef _WIN32
		/* Several saves at once: one makes the file and the rest are told it's there. */
		/* static, since the threads read it through a global. */
		static char race[320];
		snprintf(race, sizeof race, "%s/race.shcl", xdir);
		create_path = race;
		pthread_t th[8];
		int made = 0, there = 0;
		if (pthread_barrier_init(&create_gate, NULL, 8) != 0) fail(at, "barrier");
		for (int i = 0; i < 8; i++)
			if (pthread_create(&th[i], NULL, create_once, (void *)(intptr_t)i) != 0) fail(at, "thread");
		for (int i = 0; i < 8; i++) {
			void *r = NULL;
			pthread_join(th[i], &r);
			made += (shcl_save_result)(intptr_t)r == SHCL_SAVE_OK;
			there += (shcl_save_result)(intptr_t)r == SHCL_SAVE_EXISTS;
		}
		pthread_barrier_destroy(&create_gate);
		if (made != 1 || there != 7) fail(at, "racing creates: want 1 made and 7 told it's there");

		struct stat ms;
		static const unsigned want[] = { 0600, 0604, 0666 };
		for (int i = 0; i < 3; i++) {
			char mp[320];
			snprintf(mp, sizeof mp, "%s/m%d.shcl", xdir, i);
			shcl_save_options o = {0};
			o.create = 1; o.mode = want[i];
			if (shcl_save_file_with(doc, mp, o, NULL, NULL) != SHCL_SAVE_OK) fail(at, "create with a mode");
			if (stat(mp, &ms) != 0 || (ms.st_mode & 07777) != want[i]) fail(at, "a new file's mode");
		}
		/* Only the permission bits; a plain save takes them too. */
		char mp[320];
		snprintf(mp, sizeof mp, "%s/m4.shcl", xdir);
		shcl_save_options o = {0};
		o.mode = 04640;
		if (shcl_save_file_with(doc, mp, o, NULL, NULL) != SHCL_SAVE_OK) fail(at, "save with a mode");
		if (stat(mp, &ms) != 0 || (ms.st_mode & 07777) != 0640) fail(at, "only the permission bits");
		/* A file already there keeps its own. */
		chmod(mp, 0644);
		o.mode = 0600;
		if (shcl_save_file_with(doc, mp, o, NULL, NULL) != SHCL_SAVE_OK) fail(at, "save over a file with a mode");
		if (stat(mp, &ms) != 0 || (ms.st_mode & 07777) != 0644) fail(at, "a file already there keeps its mode");
#endif
		shcl_free(doc);
		dir_clear(xdir);
	}
	test_id("dg0qv", "a_create_only_save_that_loses_the_race_is_told_the_file_is_there");
	{
		/* A create-only save that loses the race to make its file, at each place the loser can meet the winner's file: another save makes it right after this one's create check, so this one meets it at the changed check, or with force at the write's own check. Every row is Exists, with the winner's file left as it was (2026113010332686). Same rows in every runner. */
		const char *at = "create_race";
		char rdir[256], p[320];
		up_dir(rdir, sizeof rdir, "createrace");
		shcl_save_options rows[3];
		memset(rows, 0, sizeof rows);
		rows[0].create = rows[1].create = rows[2].create = 1;
		rows[1].force = 1;
		rows[2].keep_lines = rows[2].lossy = 1;
		static const char *const rnames[3] = { "plain", "forced", "kept" };
		/* Bytes this document never saw: the changed check is where it meets them. */
		for (int i = 0; i < 3; i++) {
			snprintf(p, sizeof p, "%s/%s.shcl", rdir, rnames[i]);
			shcl_doc *doc = shcl_parse_keep_lines("a: 1\n", 5, SHCL_STANDARD);
			plant_text = "b: 2\n";
			if (shcl_save_file_with(doc, p, rows[i], NULL, NULL) != SHCL_SAVE_EXISTS) fail(at, rnames[i]);
			if (!file_is(p, "b: 2\n")) fail(at, "a create that lost the race wrote");
			shcl_free(doc);
		}
		/* The bytes this document loaded, from a file removed since: the changed check passes, and the write's own check meets them. */
		snprintf(p, sizeof p, "%s/seen.shcl", rdir);
		plant_text = NULL;
		put_file(p, "a: 1\n");
		shcl_doc *seen = shcl_load_file(p, NULL);
		if (remove(p) != 0) fail(at, "remove failed");
		plant_text = "a: 1\n";
		if (shcl_save_file_with(seen, p, rows[0], NULL, NULL) != SHCL_SAVE_EXISTS) fail(at, "seen");
		if (!file_is(p, "a: 1\n")) fail(at, "a create that lost the race wrote over the bytes it saw");
		shcl_free(seen);
		plant_text = NULL;
		shcl_doc *doc = shcl_parse("a: 1\n", 5);
#ifndef _WIN32
		/* A link to nowhere is something at the path too. Static, since after_create_check reads it through a global. */
		static char nowhere[320];
		struct stat ns;
		snprintf(p, sizeof p, "%s/dangling.shcl", rdir);
		snprintf(nowhere, sizeof nowhere, "%s/nowhere.shcl", rdir);
		plant_link = nowhere;
		if (shcl_save_file_with(doc, p, rows[0], NULL, NULL) != SHCL_SAVE_EXISTS) fail(at, "link to nowhere");
		if (lstat(nowhere, &ns) == 0) fail(at, "a refused create made the file a link to nowhere names");
		plant_link = NULL;
#endif
		/* The control: with nothing made, the same save writes. */
		snprintf(p, sizeof p, "%s/alone.shcl", rdir);
		if (shcl_save_file_with(doc, p, rows[0], NULL, NULL) != SHCL_SAVE_OK) fail(at, "alone");
		shcl_free(doc);
		dir_clear(rdir);
	}
	test_id("dgynj", "a_save_that_found_no_file_does_not_replace_one");
	{
		/* A save whose changed check found no file only makes a new one: the file another save makes right after the check stays as it is, and the save is Changed. The write's own look used to take it for one to replace (2026122118092602). Same rows in every runner. */
		const char *at = "found_none";
		char rdir[256], p[320];
		up_dir(rdir, sizeof rdir, "foundnone");
		shcl_save_options rows[2];
		memset(rows, 0, sizeof rows);
		rows[1].keep_lines = rows[1].lossy = 1;
		static const char *const rnames[2] = { "plain", "kept" };
		for (int i = 0; i < 2; i++) {
			snprintf(p, sizeof p, "%s/%s.shcl", rdir, rnames[i]);
			shcl_doc *doc = shcl_parse_keep_lines("a: 1\n", 5, SHCL_STANDARD);
			plant_text = "b: 2\n";
			if (shcl_save_file_with(doc, p, rows[i], NULL, NULL) != SHCL_SAVE_CHANGED) fail(at, rnames[i]);
			if (!file_is(p, "b: 2\n")) fail(at, "a save that found no file wrote over one");
			shcl_free(doc);
		}
		/* A file removed since the load and back again, with the bytes it had. */
		snprintf(p, sizeof p, "%s/back.shcl", rdir);
		plant_text = NULL;
		put_file(p, "a: 1\n");
		shcl_doc *back = shcl_load_file(p, NULL);
		if (remove(p) != 0) fail(at, "remove failed");
		plant_text = "a: 1\n";
		if (shcl_save_file(back, p, NULL) != SHCL_SAVE_CHANGED) fail(at, "back");
		if (!file_is(p, "a: 1\n")) fail(at, "a save wrote over a file that came back");
		shcl_free(back);
		plant_text = NULL;
		shcl_doc *doc = shcl_parse("a: 1\n", 5);
#ifndef _WIN32
		/* Through a link to nowhere, which a plain save makes the file for. */
		char to[320];
		snprintf(p, sizeof p, "%s/link.shcl", rdir);
		snprintf(to, sizeof to, "%s/to.shcl", rdir);
		if (symlink(to, p) != 0) fail(at, "symlink failed");
		plant_text = "b: 2\n";
		if (shcl_save_file(doc, p, NULL) != SHCL_SAVE_CHANGED) fail(at, "link");
		if (!file_is(to, "b: 2\n")) fail(at, "a save through a link wrote over a file");
		plant_text = NULL;
		if (remove(to) != 0) fail(at, "remove failed");
		if (shcl_save_file(doc, p, NULL) != SHCL_SAVE_OK || !file_is(to, "a: 1\n" SHCL_STAMP_LINE "\n")) fail(at, "a save through a link to nowhere");
#endif
		/* The control: with nothing made, the same save writes. */
		snprintf(p, sizeof p, "%s/alone.shcl", rdir);
		if (shcl_save_file(doc, p, NULL) != SHCL_SAVE_OK) fail(at, "alone");
		shcl_free(doc);
		dir_clear(rdir);
	}
#ifdef _WIN32
	test_id("dgzbt", "a_file_moved_out_by_a_save_is_not_a_missing_one");
	{
		/* A load waits for the save that has the file out, and a save that would make the file is Changed, where the first said the file was missing and the second put a file with only its own text there (2026122121253805). Same rows in every runner. */
		const char *at = "moved_out", *text = "a: 1\nb: 2\n";
		char rdir[256];
		MovedOut m;
		up_dir(rdir, sizeof rdir, "movedout");
		snprintf(m.target, sizeof m.target, "%s/t.shcl", rdir);
		snprintf(m.away, sizeof m.away, "%s/.t.shcl.bak1.0", rdir);
		snprintf(m.lock, sizeof m.lock, "%s/.t.shcl.tmplock", rdir);
		put_file(m.target, text);
		move_out(at, &m);
		shcl_file_status st;
		shcl_doc *d = shcl_load_file(m.target, &st);
		came_back(at, &m);
		if (st != SHCL_FILE_CLEAN || shcl_get_int_or(d, "b", 1, 0) != 2) fail(at, "a load took the file for a missing one");
		shcl_free(d);
		move_out(at, &m);
		d = shcl_parse("c: 3\n", 5);
		shcl_save_result r = shcl_save_file(d, m.target, NULL);
		came_back(at, &m);
		if (r != SHCL_SAVE_CHANGED) fail(at, "a save made the file while another had it out");
		if (!file_is(m.target, text)) fail(at, "the file lost its text");
		/* A save that waited for one that wrote its own text is Changed too. */
		shcl_doc *old = shcl_load_file(m.target, NULL);
		take_lock(at, &m);
		m.thread = CreateThread(NULL, 0, write_other, &m, 0, NULL);
		if (!m.thread) fail(at, "CreateThread failed");
		r = shcl_save_file(old, m.target, NULL);
		came_back(at, &m);
		if (r != SHCL_SAVE_CHANGED || !file_is(m.target, "a: 9\n")) fail(at, "a save wrote over the one it waited for");
		shcl_free(old);
		/* A lock file nobody holds is in nobody's way: a missing file is still missing, with no wait, and a save takes the lock over. */
		if (remove(m.target) != 0) fail(at, "remove failed");
		put_file(m.lock, "");
		ULONGLONG from = GetTickCount64();
		shcl_free(shcl_load_file(m.target, &st));
		if (st != SHCL_FILE_NOT_FOUND || GetTickCount64() - from >= SHCL_LOAD_WAIT_MS) fail(at, "a missing file beside a stale lock");
		if (shcl_save_file(d, m.target, NULL) != SHCL_SAVE_OK) fail(at, "a save beside a stale lock");
		if (dir_entries(rdir) != 1) fail(at, "left something behind");
		shcl_free(d);
		dir_clear(rdir);
	}
#endif
	test_id("dfz1g", "a_save_to_a_name_that_is_not_utf8_fails_on_windows");
	{
		/* Windows can't spell a name that isn't UTF-8, so every save to one fails with EINVAL, create-only too, where it used to end the process as out of memory (2026112811091721). Elsewhere the bytes are the name. */
		const char *at = "not_utf8";
		char xdir[256], bad[320];
		up_dir(xdir, sizeof xdir, "notutf8");
		snprintf(bad, sizeof bad, "%s/bad\xff.shcl", xdir);
		shcl_doc *doc = shcl_parse("a: 1\n", 5);
		shcl_save_options how[4];
		memset(how, 0, sizeof how);
		how[1].force = 1;
		how[2].create = 1;
		how[3].create = how[3].force = 1;
		for (int i = 0; i < 4; i++) {
			shcl_write_status why = SHCL_WRITE_OK;
			errno = 0;
			shcl_save_result r = shcl_save_file_with(doc, bad, how[i], NULL, &why);
#ifdef _WIN32
			int e = errno;
			if (r != SHCL_SAVE_FAILED || why != SHCL_WRITE_OTHER || e != EINVAL) { char m[96]; snprintf(m, sizeof m, "save %d: result %d why %s errno %d", i, (int)r, shcl_write_status_name(why), e); fail(at, m); }
#else
			if (r != SHCL_SAVE_OK || !file_is(bad, "a: 1\n" SHCL_STAMP_LINE "\n")) fail(at, "a save to a name with a byte that isn't UTF-8");
			if (remove(bad) != 0) fail(at, "remove");
#endif
		}
		shcl_file_status st = SHCL_FILE_CLEAN;
		shcl_doc *ld = shcl_load_file(bad, &st);
		if (st != SHCL_FILE_NOT_FOUND && st != SHCL_FILE_UNREADABLE) fail(at, "a load from the name read something");
		shcl_free(ld);
		shcl_free(doc);
		dir_clear(xdir);
	}
	test_id("dfzq4", "a_long_or_non_ascii_name_reads_and_saves_as_a_short_one");
	{
		/* Each file check on every kind of name gives the short ASCII name's answer: the changed check, create-only over a file, a folder at the name, a save through a link, upgrade by mtime, and on windows the stat the CLI asks. There the checks handed windows a name past MAX_PATH without the long form, and the CLI asked the narrow stat, which misses a non-ASCII name, so each answered for a file not there (2026112914394950, 2026112914530390). Wine shows neither. */
		const char *at = "names";
#define NK_DATED "b: \"x\\ty\"\n"
		const int64_t nk_1f8 = 1790121600;
		char base[256];
		size_t bn = (size_t)snprintf(base, sizeof base, "%s/shcl-names-%ld", tmp_root(), (long)getpid());
		nk_mkdir(base);
		static const char *const kname[] = {"ascii", "e-acute", "cjk", "long", "verbatim"};
		static const char *const tail[] = {"", "\xc3\xa9", "\xe6\x97\xa5", "", ""};
#ifdef _WIN32
		const int kinds = 5;
#else
		const int kinds = 4;
#endif
		enum { NK_ASKS = 8 };
		char want[NK_ASKS][128];
		int links = 1;
		for (int k = 0; k < kinds; k++) {
			char ndir[1024], got[NK_ASKS][128];
			memset(got, 0, sizeof got);
			size_t dn = (size_t)snprintf(ndir, sizeof ndir, "%s/k%d", base, k);
			nk_mkdir(ndir);
			if (k >= 3)
				for (int i = 0; i < 3 && dn + 122 < sizeof ndir; i++) {
					int w = snprintf(ndir + dn, sizeof ndir - dn, "/%0120d", i);
					if (w < 0 || (size_t)w >= sizeof ndir - dn) break;
					dn += (size_t)w;
					nk_mkdir(ndir);
				}
			if (k >= 3 && dn < 300) fail(at, "the long kind is not past MAX_PATH");
			char f[1100], l[1100], u[1100], fd[1100], nf[1100], nl[1100], nu[1100], nfd[1100], lto[32];
			snprintf(f, sizeof f, "%s/t%s.shcl", ndir, tail[k]);
			snprintf(l, sizeof l, "%s/l%s.shcl", ndir, tail[k]);
			snprintf(u, sizeof u, "%s/u%s.shcl", ndir, tail[k]);
			snprintf(fd, sizeof fd, "%s/ndir%s.shcl", ndir, tail[k]);
			snprintf(lto, sizeof lto, "t%s.shcl", tail[k]);
			nk_name(nf, sizeof nf, f, k == 4);
			nk_name(nl, sizeof nl, l, k == 4);
			nk_name(nu, sizeof nu, u, k == 4);
			nk_name(nfd, sizeof nfd, fd, k == 4);

			/* Another program's edit between the load and the save. */
			nk_put(f, "a: 1\n");
			shcl_file_status st = SHCL_FILE_CLEAN;
			shcl_doc *d = shcl_load_file(nf, &st);
			nk_put(f, "a: 1\nz: 2\n");
			if (d) shcl_set_int(d, "a", 1, 2);
			shcl_save_options o = {0};
			shcl_save_result r = d ? shcl_save_file_with(d, nf, o, NULL, NULL) : SHCL_SAVE_FAILED;
			snprintf(got[0], sizeof got[0], "changed: load %d save %d kept %d", (int)st, (int)r, file_is(nf, "a: 1\nz: 2\n"));
			o.create = 1;
			r = d ? shcl_save_file_with(d, nf, o, NULL, NULL) : SHCL_SAVE_FAILED;
			snprintf(got[1], sizeof got[1], "create-only: %d kept %d", (int)r, file_is(nf, "a: 1\nz: 2\n"));
			shcl_free(d);

			/* A folder at the name. */
			nk_mkdir(fd);
			shcl_write_status why = SHCL_WRITE_OK;
			shcl_doc *p = shcl_parse("a: 1\n", 5);
			o.create = 0; o.force = 1;
			r = shcl_save_file_with(p, nfd, o, NULL, &why);
			shcl_doc *ld = shcl_load_file(nfd, &st);
			snprintf(got[2], sizeof got[2], "folder: save %d %s load %d", (int)r, shcl_write_status_name(why), (int)st);
			shcl_free(ld);
			o.create = 1; o.force = 0;
			r = shcl_save_file_with(p, nfd, o, NULL, &why);
			snprintf(got[3], sizeof got[3], "folder create-only: %d", (int)r);
			shcl_free(p);

			/* A save through a link keeps the link and edits what it names. */
			nk_put(f, "a: 1\n");
			if (links && nk_link(l, lto)) {
				shcl_doc *ln = shcl_load_file(nl, &st);
				if (ln) shcl_set_int(ln, "c", 1, 1);
				o.create = 0; o.force = 0;
				r = ln ? shcl_save_file_with(ln, nl, o, NULL, NULL) : SHCL_SAVE_FAILED;
				size_t tn = 0;
				char *t = shcl_read_file(nf, 0, &tn, NULL);
				snprintf(got[4], sizeof got[4], "link: %d still a link %d edit there %d", (int)r, nk_is_link(l), t && contains(t, tn, "c: 1"));
				free(t);
				shcl_free(ln);
				o.create = 1;
				r = shcl_save_file_with(ln = shcl_parse("a: 1\n", 5), nl, o, NULL, NULL);
				snprintf(got[5], sizeof got[5], "link create-only: %d", (int)r);
				shcl_free(ln);
			} else if (k == 0) {
				links = 0;
				printf("conformance: dfzq4 link rows skipped (no symlink)\n");
			}

			/* A file whose escape reads by its mtime: from 3.0-1f8 on, a pin's, which the upgrade rewrites, and undated, the current format's. */
			nk_put(u, NK_DATED);
			pin_mtime(u, nk_1f8);
#ifdef _WIN32
			int64_t mt = 0;
			int se = shcl_win_stat(nu, &mt);
			snprintf(got[7], sizeof got[7], "stat: %d mtime %d", se, se == 0 && mt == nk_1f8);
#endif
			shcl_upgraded up; char *uwhy = NULL;
			shcl_upgrade_error ue = shcl_upgrade_file(nu, NULL, 0, &up, &uwhy, NULL);
			snprintf(got[6], sizeof got[6], "upgrade: %d %.*s", (int)ue, ue == SHCL_UPGRADE_OK && up.text ? (int)(up.len < 60 ? up.len : 60) : 0, ue == SHCL_UPGRADE_OK && up.text ? up.text : "");
			if (up.backup) nk_remove(up.backup);
			shcl_upgraded_free(&up);
			free(uwhy);

			if (k == 0) {
				memcpy(want, got, sizeof want);
				char w[128];
				snprintf(w, sizeof w, "changed: load %d save %d kept 1", (int)SHCL_FILE_CLEAN, (int)SHCL_SAVE_CHANGED);
				if (strcmp(want[0], w) != 0) fail(at, want[0]);
				snprintf(w, sizeof w, "create-only: %d kept 1", (int)SHCL_SAVE_EXISTS);
				if (strcmp(want[1], w) != 0) fail(at, want[1]);
				snprintf(w, sizeof w, "link: %d still a link 1 edit there 1", (int)SHCL_SAVE_OK);
				if (links && strcmp(want[4], w) != 0) fail(at, want[4]);
				snprintf(w, sizeof w, "link create-only: %d", (int)SHCL_SAVE_EXISTS);
				if (links && strcmp(want[5], w) != 0) fail(at, want[5]);
				if (!strstr(want[6], "upgrade: 0 b: ") || !strstr(want[6], "TAB")) fail(at, want[6]);
				/* Undated it reads the other way, so the row above turns on the mtime. */
				shcl_upgraded u0 = shcl_upgrade_dated(NK_DATED, strlen(NK_DATED), NULL, NULL, 0);
				if (u0.text && contains(u0.text, u0.len, "TAB")) fail(at, "the upgrade does not turn on the mtime");
				shcl_upgraded_free(&u0);
			} else {
				for (int j = 0; j < NK_ASKS; j++)
					if (strcmp(got[j], want[j]) != 0) { char m[400]; snprintf(m, sizeof m, "%s: got \"%.127s\", the short name gives \"%.127s\"", kname[k], got[j], want[j]); fail(at, m); }
			}

			nk_remove(l);
			nk_remove(f);
			nk_remove(u);
			nk_remove(fd);
#ifdef _WIN32
			/* The CLI's own check that the file is gone since its read. */
			if (shcl_win_stat(nf, NULL) != ENOENT) { char m[160]; snprintf(m, sizeof m, "%s: a removed file does not stat as gone", kname[k]); fail(at, m); }
#endif
			/* Up the tree it made and no further. */
			for (;;) {
				nk_remove(ndir);
				char *cut = strrchr(ndir, '/');
				if (!cut || (size_t)(cut - ndir) <= bn) break;
				*cut = '\0';
			}
		}
		nk_remove(base);
#undef NK_DATED
	}
	test_id("dg0q9", "a_long_device_name_is_refused_on_windows");
	{
		/* A \\.\ name past MAX_PATH can't take the long form, and windows refused some calls on it and not others, so a save replaced a link, skipped the changed check and missed the mtime at exit 0 (2026113009064140). Every file call refuses it now with ENAMETOOLONG and leaves the file alone, while the plain, \\?\ and \??\ spellings of the same file and a short \\.\ name still read. Elsewhere there's no such name. */
#ifdef _WIN32
		const char *at = "device_long";
		char ndir[1024];
		size_t bn = (size_t)snprintf(ndir, sizeof ndir, "%s/shcl-dev-%ld", tmp_root(), (long)getpid()), dn = bn;
		nk_mkdir(ndir);
		for (int i = 0; i < 3; i++) { dn += (size_t)snprintf(ndir + dn, sizeof ndir - dn, "/%0100d", i); nk_mkdir(ndir); }
		char f[1100], l[1100], fd[1100], dev[1100] = "", devl[1100] = "", devfd[1100] = "", vb[1100] = "", nt[1100] = "", sf[400], sdev[400];
		snprintf(f, sizeof f, "%s/t.shcl", ndir);
		snprintf(l, sizeof l, "%s/l.shcl", ndir);
		snprintf(fd, sizeof fd, "%s/ndir.shcl", ndir);
		char *spell[] = {dev, devl, devfd, vb, nt};
		const char *pre[] = {"\\\\.\\", "\\\\.\\", "\\\\.\\", "\\\\?\\", "\\??\\"};
		const char *src[] = {f, l, fd, f, f};
		for (int i = 0; i < 5; i++) {
			int n = snprintf(spell[i], 1100, "%s%s", pre[i], src[i]);
			for (int j = 4; j < n; j++) if (spell[i][j] == '/') spell[i][j] = '\\';
		}
		nk_put(f, "a: 1\n");
		const int have_link = nk_link(l, "t.shcl");
		nk_mkdir(fd);

		shcl_file_status st = SHCL_FILE_CLEAN;
		errno = 0;
		shcl_doc *ld = shcl_load_file(dev, &st);
		if (st != SHCL_FILE_UNREADABLE) { char m[64]; snprintf(m, sizeof m, "load: status %d", (int)st); fail(at, m); }
		shcl_free(ld);
		size_t rn = 0;
		errno = 0;
		char *rt = shcl_read_file(dev, 0, &rn, NULL);
		if (rt || errno != ENAMETOOLONG) fail(at, "read_file");
		free(rt);
		if (shcl_win_stat(dev, NULL) != ENAMETOOLONG) fail(at, "the CLI's stat");

		shcl_doc *p = shcl_parse("a: 2\n", 5);
		shcl_save_options how[4];
		memset(how, 0, sizeof how);
		how[1].force = 1;
		how[2].create = 1;
		how[3].create = how[3].force = 1;
		const char *target[] = {dev, devl, devfd};
		for (int t = 0; t < 3; t++) {
			if (t == 1 && !have_link) continue;
			for (int i = 0; i < 4; i++) {
				shcl_write_status why = SHCL_WRITE_OK;
				errno = 0;
				shcl_save_result r = shcl_save_file_with(p, target[t], how[i], NULL, &why);
				int e = errno;
				if (r != SHCL_SAVE_FAILED || why != SHCL_WRITE_OTHER || e != ENAMETOOLONG) { char m[96]; snprintf(m, sizeof m, "save %d.%d: result %d why %s errno %d", t, i, (int)r, shcl_write_status_name(why), e); fail(at, m); }
			}
		}
		errno = 0;
		if (shcl_write_file_atomic(dev, "a: 3\n", 5, NULL) || errno != ENAMETOOLONG) fail(at, "write_file_atomic");
		if (!file_is(vb, "a: 1\n")) fail(at, "the file changed");
		if (have_link && !nk_is_link(l)) fail(at, "the link is gone");

		shcl_upgraded up; char *uwhy = NULL;
		shcl_upgrade_error ue = shcl_upgrade_file(dev, NULL, 0, &up, &uwhy, NULL);
		if (ue != SHCL_UPGRADE_IO || !uwhy || strncmp(uwhy, dev, strlen(dev)) != 0 || !strstr(uwhy, strerror(ENAMETOOLONG))) fail(at, uwhy ? uwhy : "upgrade_file");
		if (up.backup) nk_remove(up.backup);
		shcl_upgraded_free(&up);
		free(uwhy);
		char *bk = NULL, *bwhy = NULL;
		ue = shcl_write_backup(dev, "a: 1\n", 5, 0, &bk, &bwhy, NULL);
		if (ue == SHCL_UPGRADE_OK) fail(at, "write_backup");
		if (bk) nk_remove(bk);
		free(bk); free(bwhy);

		/* The other spellings of the same file still read and save. */
		for (int i = 3; i < 5; i++) {
			shcl_doc *v = shcl_load_file(spell[i], &st);
			if (!v || st != SHCL_FILE_CLEAN) { char m[64]; snprintf(m, sizeof m, "%s spelling: load %d", i == 3 ? "\\\\?\\" : "\\??\\", (int)st); fail(at, m); }
			shcl_free(v);
		}
		shcl_doc *v = shcl_load_file(f, &st);
		if (!v || st != SHCL_FILE_CLEAN || shcl_save_file(v, f, NULL) != SHCL_SAVE_OK) fail(at, "plain spelling");
		shcl_free(v);
		/* A short \\.\ name is as given, under the long form's threshold. */
		snprintf(sf, sizeof sf, "%.*s/s.shcl", (int)bn, ndir);
		int sn = snprintf(sdev, sizeof sdev, "\\\\.\\%s", sf);
		for (int j = 4; j < sn; j++) if (sdev[j] == '/') sdev[j] = '\\';
		if (sn < 240) {
			nk_put(sf, "a: 1\n");
			v = shcl_load_file(sdev, &st);
			if (v) shcl_set_int(v, "a", 1, 2);
			if (!v || st != SHCL_FILE_CLEAN || shcl_save_file(v, sdev, NULL) != SHCL_SAVE_OK || !file_is(sf, "a: 2\n" SHCL_STAMP_LINE "\n")) fail(at, "a short device name");
			shcl_free(v);
			nk_remove(sf);
		}
		shcl_free(p);

		nk_remove(l);
		nk_remove(f);
		nk_remove(fd);
		for (;;) {
			nk_remove(ndir);
			char *cut = strrchr(ndir, '/');
			if (!cut || (size_t)(cut - ndir) < bn) break;
			*cut = '\0';
		}
#endif
	}
	test_id("dgbyb", "a_verbatim_path_with_a_dot_part_names_no_file");
	{
		/* A \\?\ path with a `.` or `..` part names no file on windows, which folds neither there, so a read and every save to it fail and the file beside it keeps its bytes, as in Rust. The resolve took GetFullPathNameW's answer, which folds them, so the read and the write reached a file the checks found nothing at, and the CLI's upgrade --write crashed (2026120813203719). Elsewhere the kernel folds them too. */
#ifdef _WIN32
		const char *at = "verbatim_dot";
		const char *sp[] = {"\\.\\", "\\sub\\..\\"};
		for (int k = 0; k < 2; k++) {
			char d[600], sub[640], f[640], p[700];
			snprintf(d, sizeof d, "%s/shcl-vd%d-%ld", tmp_root(), k, (long)getpid());
			for (char *c = d; *c; c++) if (*c == '/') *c = '\\';
			snprintf(sub, sizeof sub, "%s\\sub", d);
			snprintf(f, sizeof f, "%s\\a.shcl", d);
			snprintf(p, sizeof p, "\\\\?\\%s%sa.shcl", d, sp[k]);
			nk_mkdir(d); nk_mkdir(sub);
			nk_put(f, "a: 1\nb: x\n");
			shcl_file_status st = SHCL_FILE_CLEAN;
			shcl_doc *ld = shcl_load_file(p, &st);
			if (st == SHCL_FILE_CLEAN) fail(at, "load read a file");
			size_t rn = 0;
			char *rt = shcl_read_file(p, 0, &rn, NULL);
			if (rt) fail(at, "read_file read a file");
			free(rt);
			shcl_doc *doc = shcl_parse("c: 2\n", 5);
			shcl_save_options how[3];
			memset(how, 0, sizeof how);
			how[1].force = 1;
			how[2].create = 1;
			for (int i = 0; i < 3; i++)
				if (shcl_save_file_with(doc, p, how[i], NULL, NULL) == SHCL_SAVE_OK) fail(at, "a save went through");
			if (ld && shcl_save_file(ld, p, NULL) == SHCL_SAVE_OK) fail(at, "a save of the load went through");
			if (shcl_write_file_atomic(p, "c: 2\n", 5, NULL)) fail(at, "write_file_atomic went through");
			shcl_upgraded up; char *uwhy = NULL;
			if (shcl_upgrade_file(p, NULL, 1, &up, &uwhy, NULL) == SHCL_UPGRADE_OK) fail(at, "upgrade_file found a file");
			if (up.backup) nk_remove(up.backup);
			shcl_upgraded_free(&up);
			free(uwhy);
			if (!file_is(f, "a: 1\nb: x\n")) fail(at, sp[k]);
			shcl_free(doc);
			shcl_free(ld);
			nk_remove(f); nk_remove(sub); nk_remove(d);
		}
#endif
	}
	test_id("dffw1", "a_newer_format_document_gives_no_text");
	{
		/* The line-keeping text call refuses a document from a newer format,
		   as its save does, so a program that writes the text itself can't
		   write a newer format's lines back by these rules. A current one
		   gives its text (2026111708542868). */
		const char *at = "newer_text";
		const char *newer[] = {"a: 1\n##    Format   4\n", "a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 4.0\n"};
		for (size_t i = 0; i < sizeof newer / sizeof newer[0]; i++) {
			shcl_doc *d = shcl_parse_keep_lines(newer[i], strlen(newer[i]), SHCL_STANDARD);
			shcl_str t = {"x", 1};
			int k = 1;
			if (!shcl_newer_format(d)) fail(at, newer[i]);
			if (shcl_to_text_keep_lines(d, &t, &k) != SHCL_SAVE_TOO_NEW || t.n || k) fail(at, newer[i]);
			if (shcl_set_int(d, "a", 1, 2) != SHCL_SET_OK) fail(at, "set");
			t.n = 1; k = 1;
			if (shcl_to_text_keep_lines(d, &t, &k) != SHCL_SAVE_TOO_NEW || t.n || k) fail(at, newer[i]);
			/* kept may be NULL, as before. */
			if (shcl_to_text_keep_lines(d, &t, NULL) != SHCL_SAVE_TOO_NEW) fail(at, newer[i]);
			shcl_free(d);
			/* Without the kept text too, where it would give the canonical form. */
			d = shcl_parse(newer[i], strlen(newer[i]));
			if (shcl_to_text_keep_lines(d, &t, &k) != SHCL_SAVE_TOO_NEW) fail(at, newer[i]);
			shcl_free(d);
		}
		/* A merge takes a newer layer's reading, and the text call with it. */
		shcl_doc *d = shcl_parse_keep_lines("a: 1\n", 5, SHCL_STANDARD);
		const char *ltext = "b: 2\n##    Format   4\n";
		shcl_doc *layer = shcl_parse(ltext, strlen(ltext));
		shcl_merge(d, layer);
		shcl_str t;
		if (shcl_to_text_keep_lines(d, &t, NULL) != SHCL_SAVE_TOO_NEW) fail(at, "merged");
		shcl_free(layer);
		shcl_free(d);
		/* This format, an older one and none give their text. */
		const char *cur[] = {"a: 1\n## SHCL format 3.0\n", "a: 1\n##    Format   3\n", "a: 1\n##    Format   2\n", "a: 1\n"};
		for (size_t i = 0; i < sizeof cur / sizeof cur[0]; i++) {
			d = shcl_parse_keep_lines(cur[i], strlen(cur[i]), SHCL_STANDARD);
			int k = 0;
			if (shcl_to_text_keep_lines(d, &t, &k) != SHCL_SAVE_OK || t.n == 0) fail(at, cur[i]);
			shcl_free(d);
		}
	}
	test_id("dekvx", "a_newer_format_document_saves_nowhere");
	{
		/* A document from a newer format reads and edits as usual, and every
		   save of it is refused with nothing written, whatever the options,
		   before any other check. The same reading as H006 decides, and a merge
		   takes a newer layer's (2026102910482344). Same fixture in every
		   runner. */
		const char *at = "newer";
		const char *newer = "a: 1\n\n##    Format   4\n";
		char ndir[256], f[320], other[320];
		up_dir(ndir, sizeof ndir, "newer");
		snprintf(f, sizeof f, "%s/f.shcl", ndir);
		snprintf(other, sizeof other, "%s/other.shcl", ndir);
		put_file(f, newer);
		shcl_doc *doc = shcl_load_file(f, NULL);
		if (!shcl_newer_format(doc)) fail(at, "a load: not newer");
		int hint = 0;
		for (size_t i = 0; i < shcl_diag_count(doc); i++) hint |= strcmp(shcl_diag_code(doc, i), "H006") == 0;
		if (!hint) fail(at, "no H006");
		if (shcl_get_int_or(doc, "a", 1, -1) != 1) fail(at, "read");
		if (shcl_set_int(doc, "a", 1, 2) != SHCL_SET_OK) fail(at, "set");
		if (shcl_get_int_or(doc, "a", 1, -1) != 2) fail(at, "read after the set");
		int k = 1;
		if (shcl_save_file(doc, f, NULL) != SHCL_SAVE_TOO_NEW) fail(at, "save");
		if (shcl_save_file_lossy(doc, f, NULL) != SHCL_SAVE_TOO_NEW) fail(at, "lossy");
		if (shcl_save_file_keep_lines(doc, f, &k, NULL) != SHCL_SAVE_TOO_NEW || k) fail(at, "keep lines");
		/* No option overrides it, and it comes before create's check. */
		shcl_save_options all = {0};
		all.lossy = all.keep_lines = all.force = all.create = all.banner = 1;
		all.mode = 0600;
		if (shcl_save_file_with(doc, f, all, NULL, NULL) != SHCL_SAVE_TOO_NEW) fail(at, "every option");
		if (!file_is(f, newer)) fail(at, "written");
		/* Anywhere else too, and nothing is made there. */
		if (shcl_save_file(doc, other, NULL) != SHCL_SAVE_TOO_NEW) fail(at, "elsewhere");
		shcl_file_status ost = SHCL_FILE_CLEAN;
		free(shcl_read_file(other, 0, NULL, &ost));
		if (ost != SHCL_FILE_NOT_FOUND) fail(at, "made elsewhere");
		/* compact keeps it. */
		shcl_compact(doc);
		if (!shcl_newer_format(doc)) fail(at, "a compact: not newer");
		shcl_free(doc);

		/* A parse reads the text the same way. */
		shcl_doc *parsed = shcl_parse(newer, strlen(newer));
		if (!shcl_newer_format(parsed)) fail(at, "a parse: not newer");
		if (shcl_save_file(parsed, other, NULL) != SHCL_SAVE_TOO_NEW) fail(at, "parse");
		shcl_free(parsed);
		/* This format, an older one, none, a damaged line, and one in a raw
		   body save as before. */
		const char *texts[] = {
			"a: 1\n##    Format   3\n",
			"a: 1\n##    Format   2\n",
			"a: 1\n",
			"a: 1\n##    Format   4x\n",
			"note:\n\t```\n##    Format   4\n\t```\n",
		};
		for (size_t i = 0; i < sizeof texts / sizeof *texts; i++) {
			shcl_doc *d = shcl_parse(texts[i], strlen(texts[i]));
			if (shcl_newer_format(d)) fail(at, texts[i]);
			/* A parse never read the file the last pass wrote. */
			remove(other);
			if (shcl_save_file(d, other, NULL) != SHCL_SAVE_OK) fail(at, texts[i]);
			shcl_free(d);
		}
		/* A merged layer's lines are the document's now. */
		shcl_doc *base = shcl_parse("b: 2\n", 5), *lay = shcl_parse(newer, strlen(newer));
		shcl_merge(base, lay);
		if (!shcl_newer_format(base)) fail(at, "a merge over a newer layer: not newer");
		if (shcl_save_file(base, other, NULL) != SHCL_SAVE_TOO_NEW) fail(at, "merged");
		shcl_doc *cur = shcl_parse("b: 2\n", 5);
		shcl_merge(lay, cur);
		if (!shcl_newer_format(lay)) fail(at, "a merge onto a newer document: not newer");
		shcl_free(cur);
		shcl_free(lay);
		shcl_free(base);
		/* A newer minor of this major is refused the same way, and upgrade
		   leaves it alone (2026111702033137). */
		remove(other);
		const char *minors[] = {
			"a: 1\n## SHCL format 3.1\n",
			"a: 1\n##    Format   3.1\n",
			"## SHCL format 3.0\na: 1\n## SHCL format 3.1-x9\n",
		};
		for (size_t i = 0; i < sizeof minors / sizeof *minors; i++) {
			shcl_doc *d = shcl_parse(minors[i], strlen(minors[i]));
			if (!shcl_newer_format(d)) fail(at, minors[i]);
			if (shcl_save_file(d, other, NULL) != SHCL_SAVE_TOO_NEW) fail(at, minors[i]);
			shcl_free(d);
			ost = SHCL_FILE_CLEAN;
			free(shcl_read_file(other, 0, NULL, &ost));
			if (ost != SHCL_FILE_NOT_FOUND) fail(at, minors[i]);
			for (int v2 = 0; v2 < 2; v2++) {
				shcl_upgraded up = shcl_upgrade(minors[i], strlen(minors[i]), v2_from(v2), 1);
				if (!up.current || up.len != strlen(minors[i]) || memcmp(up.text, minors[i], up.len) != 0) fail(at, minors[i]);
				shcl_upgraded_free(&up);
			}
		}
		dir_clear(ndir);
	}
	test_id("dffwx", "a_save_can_add_the_info_block");
	{
		/* A save adds the info block only when its options ask, and the
		   document keeps it, so the next save writes it too. Without, the
		   file gets only the stamp. The block's Format line is the stamp, so
		   none goes under it (2026111016205705). */
		const char *at = "save banner";
		char bdir[256], f[320];
		up_dir(bdir, sizeof bdir, "savebanner");
		snprintf(f, sizeof f, "%s/f.shcl", bdir);
		shcl_save_options force = {0}, banner = {0}, keep = {0};
		force.force = banner.force = banner.banner = 1;
		keep.keep_lines = keep.banner = 1;
		shcl_doc *w = shcl_parse("a: 1\n", 5);
		shcl_set_banner(w, 1);
		shcl_str wc = shcl_to_canonical(w);
		char *want = xrealloc(NULL, wc.n + 1);
		memcpy(want, wc.p, wc.n);
		want[wc.n] = 0;
		shcl_free(w);
		size_t bn = strlen(SHCL_GEN_BANNER);
		if (strncmp(want, "a: 1\n", 5) != 0 || wc.n < bn || strcmp(want + wc.n - bn, SHCL_GEN_BANNER) != 0 || strstr(want, SHCL_STAMP_HEAD)) fail(at, "want");
		/* Off, the file gets the stamp and no block. */
		shcl_doc *doc = shcl_parse("a: 1\n", 5);
		int k = 1;
		if (shcl_save_file_with(doc, f, force, &k, NULL) != SHCL_SAVE_OK || k) fail(at, "off");
		if (!file_is(f, "a: 1\n" SHCL_STAMP_LINE "\n")) fail(at, "off text");
		/* On, it ends with the block, and the document keeps it. Asked
		   again, the block already there stays the one block. */
		shcl_save_options seq[] = {banner, force, banner};
		for (size_t i = 0; i < sizeof seq / sizeof seq[0]; i++) {
			if (shcl_save_file_with(doc, f, seq[i], &k, NULL) != SHCL_SAVE_OK || k) fail(at, "on");
			if (!file_is(f, want)) fail(at, "on text");
		}
		shcl_free(doc);
		/* Keeping lines, the file's own lines stay as they were. */
		const char *own = "# note\na:   1\n";
		put_file(f, own);
		doc = shcl_load_file_keep_lines(f, SHCL_STANDARD, NULL);
		k = 0;
		if (shcl_save_file_with(doc, f, keep, &k, NULL) != SHCL_SAVE_OK || !k) fail(at, "kept");
		size_t gn = 0;
		char *got = read_file(f, &gn);
		got = xrealloc(got, gn + 1);
		got[gn] = 0;
		if (strncmp(got, own, strlen(own)) != 0 || gn < bn || strcmp(got + gn - bn, SHCL_GEN_BANNER) != 0 || strstr(got, SHCL_STAMP_HEAD)) fail(at, "kept text");
		free(got);
		shcl_doc *again = shcl_load_file_keep_lines(f, SHCL_STANDARD, NULL);
		shcl_str ac = shcl_to_canonical(again), dc = shcl_to_canonical(doc);
		if (ac.n != dc.n || memcmp(ac.p, dc.p, ac.n) != 0) fail(at, "reload");
		shcl_free(again);
		shcl_free(doc);
		/* A newer format's document is refused first, and gets no block. */
		const char *newer = "a: 1\n##    Format   4\n";
		doc = shcl_parse(newer, strlen(newer));
		size_t before = shcl_to_canonical(doc).n;
		if (shcl_save_file_with(doc, f, banner, NULL, NULL) != SHCL_SAVE_TOO_NEW) fail(at, "newer");
		if (shcl_to_canonical(doc).n != before) fail(at, "newer took the block");
		shcl_free(doc);
		free(want);
		dir_clear(bdir);
	}
	test_id("dfe4t", "a_load_that_migrates_saves_through_the_guards");
	{
		/* A load that migrates in memory writes nothing, and its save gets
		   every check a plain load's does, over the file it read
		   (2026111708542849). Same fixture in every runner. */
		const char *at = "load migrate";
		const char *old = "p: a,b\n# kept\nq: 1\n";
		char mdir[256], f[320], gone[320];
		up_dir(mdir, sizeof mdir, "loadmig");
		snprintf(f, sizeof f, "%s/f.shcl", mdir);
		snprintf(gone, sizeof gone, "%s/gone.shcl", mdir);
		shcl_load_options opts = {0};
		opts.keep_lines = opts.migrate = 1;
		opts.from = "2.0";
		shcl_migration mig = shcl_migrate_unstamped(old, strlen(old), "2.0");
		if (mig.len == strlen(old) && memcmp(mig.text, old, mig.len) == 0) fail(at, "migrate left the 2.x text as it was");
		/* The document is the migrated text's, and the load writes nothing. */
		put_file(f, old);
		shcl_file_status st = SHCL_FILE_UNREADABLE;
		shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, &st);
		if (st != SHCL_FILE_CLEAN) fail(at, "status");
		int k = 0;
		shcl_str kt = text_kept(doc, &k);
		if (!k || kt.n != mig.len + sizeof SHCL_STAMP_LINE || memcmp(kt.p, mig.text, mig.len) != 0 || memcmp(kt.p + mig.len, SHCL_STAMP_LINE "\n", sizeof SHCL_STAMP_LINE) != 0) fail(at, "kept text");
		if (!file_is(f, old)) fail(at, "the load wrote the file");
		/* A save over the file it read is no change, and keeps its lines. */
		if (shcl_set_int(doc, "q", 1, 2) != SHCL_SET_OK) fail(at, "set");
		k = 0;
		if (shcl_save_file_keep_lines(doc, f, &k, NULL) != SHCL_SAVE_OK || !k) fail(at, "save");
		if (!file_is(f, "p: [a, b]\n# kept\nq: 2\n" SHCL_STAMP_LINE "\n")) fail(at, "saved text");
		shcl_free(doc);
		free(mig.text);
		/* Another program's edit since the load is refused. */
		put_file(f, old);
		doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
		put_file(f, "p: x\n");
		if (shcl_save_file_keep_lines(doc, f, NULL, NULL) != SHCL_SAVE_CHANGED) fail(at, "changed");
		if (!file_is(f, "p: x\n")) fail(at, "a changed file was written");
		shcl_free(doc);
		/* A newer format's file is parsed as it is, and refuses every save. */
		const char *newer = "a: 1\n\n##    Format   4\n";
		put_file(f, newer);
		doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
		if (!shcl_newer_format(doc)) fail(at, "newer: not newer");
		if (shcl_save_file_keep_lines(doc, f, NULL, NULL) != SHCL_SAVE_TOO_NEW) fail(at, "newer save");
		if (!file_is(f, newer)) fail(at, "a newer file was written");
		shcl_free(doc);
		/* What the migration counts lost is lost to a canonical save. */
		const char *lossy = "k: [x, y]\n";
		shcl_migration lm = shcl_migrate_unstamped(lossy, strlen(lossy), "2.0");
		if (lm.lost == 0) fail(at, "migrate lost nothing");
		put_file(f, lossy);
		shcl_load_options canon = opts;
		canon.keep_lines = 0;
		doc = shcl_load_file_opts(f, SHCL_STANDARD, canon, NULL);
		if (shcl_lost_count(doc) != lm.lost) fail(at, "lost count");
		if (shcl_save_file(doc, f, NULL) != SHCL_SAVE_REFUSED) fail(at, "lossy save");
		if (!file_is(f, lossy)) fail(at, "a refused save wrote the file");
		shcl_free(doc);
		free(lm.text);
		/* Without migrate it is shcl_load_file, and with it a missing file is too. */
		put_file(f, old);
		shcl_load_options none = {0};
		shcl_file_status pst = SHCL_FILE_UNREADABLE, wst = SHCL_FILE_UNREADABLE;
		shcl_doc *plain = shcl_load_file_opts(f, SHCL_STANDARD, none, &pst);
		shcl_doc *want = shcl_load_file(f, &wst);
		shcl_str pc = shcl_to_canonical(plain), wc = shcl_to_canonical(want);
		if (pst != wst || pc.n != wc.n || memcmp(pc.p, wc.p, pc.n) != 0) fail(at, "no options: not shcl_load_file");
		shcl_free(plain);
		shcl_free(want);
		doc = shcl_load_file_opts(gone, SHCL_STANDARD, opts, &st);
		if (st != SHCL_FILE_NOT_FOUND) fail(at, "missing");
		shcl_free(doc);
		dir_clear(mdir);
	}
	test_id("dfh0h", "an_upgrade_converts_from_the_format_its_mtime_gives");
	{
		/* shcl_upgrade and shcl_upgrade_file find the format as the load does,
		   with the file's mtime, and make over only a file whose steps to this
		   format rewrite anything. One from 3.0-9ef on is current, its error
		   kept as typed (2026111908444554). Same rows in every runner. */
		const char *at = "upgrade convert";
		const int64_t aug6 = 1785974400;  /* 2026-08-06, to 1.1 */
		const int64_t oct20 = 1792454400; /* 2026-10-20, to 3.0-9ef */
		const int64_t nov10 = 1794268800; /* 2026-11-10, every format */
		const int64_t y2020 = 1577836800; /* before any format, so ignored */
		const char *quote = "a: \"q\n", *fresh = "a: '\"q'\n## SHCL format 3.0\n";
		/* Text from no file reads as the newest format its tells leave. */
		shcl_upgraded up = shcl_upgrade(quote, strlen(quote), NULL, 0);
		if (!up.current) fail(at, "no mtime made it over");
		shcl_upgraded_free(&up);
		/* The mtime, from_v2, and whether it's made over. */
		const struct { int64_t mtime; int from_v2, made; } cases[] = {
			{nov10, 0, 0},
			{oct20, 0, 0},
			{y2020, 0, 0},
			{aug6, 0, 1},
			{nov10, 1, 1},
		};
		char udir[256], f[320];
		up_dir(udir, sizeof udir, "upconv");
		snprintf(f, sizeof f, "%s/f.shcl", udir);
		for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
			const char *want = cases[i].made ? fresh : quote;
			up = shcl_upgrade_dated(quote, strlen(quote), &cases[i].mtime, v2_from(cases[i].from_v2), 0);
			if (up.current == cases[i].made || !up_is(&up, want)) fail(at, up.text ? up.text : "no text");
			shcl_upgraded_free(&up);
			put_file(f, quote);
			pin_mtime(f, cases[i].mtime);
			if (shcl_upgrade_file(f, v2_from(cases[i].from_v2), 0, &up, NULL, NULL) != SHCL_UPGRADE_OK || up.current == cases[i].made) fail(at, "upgrade_file");
			if (!file_is(f, want)) fail(at, "file text");
			if (cases[i].made && up.backup) remove(up.backup);
			shcl_upgraded_free(&up);
		}
		dir_clear(udir);
	}
	test_id("dfh8c", "an_upgrade_reads_a_beta1_stamp_as_the_load_does");
	{
		/* A file stamped beta1's `Format 3` names only a major, so
		   shcl_upgrade finds its format as the load does, with the mtime and
		   the tells, and makes it over by that format's steps. `3.0` settles
		   it, and a pin's stamp is ignored (2026120908123388). from_v2 still takes the file as
		   2.x (2026111912330681). Same rows in every runner. */
		const char *at = "upgrade beta1 stamp";
		const int64_t oct10 = 1791590400; /* 2026-10-10, to 3.0-a37 */
		const int64_t nov10 = 1794268800; /* 2026-11-10, every format */
		const char *beta = "a: \"x\\ty\"\n##    Format   3\n";
		const char *made = "a: \"x\xe2\x97\x89TAB\xe2\x97\x89y\"\n## SHCL format 3.0\n";
		/* The text, the mtime, from_v2, and the text shcl_upgrade gives, which
		   is the input when it's current. */
		const struct { const char *text; const int64_t *mtime; int from_v2; const char *want; } cases[] = {
			{beta, NULL, 0, beta},
			{beta, &nov10, 0, beta},
			{beta, &oct10, 0, made},
			{beta, &oct10, 1, beta},
			/* A pin's stamp is ignored since 2026120908123388, so it no longer settles the format.
			{"a: \"x\\ty\"\n## SHCL format 3.0-a37\n", NULL, 0, made}, */
			{"a: \"x\\ty\"\n## SHCL format 3.0\n", &oct10, 0, "a: \"x\\ty\"\n## SHCL format 3.0\n"},
			{"a: \"x\\ty\"\n##    Format   3.0\n", &oct10, 0, "a: \"x\\ty\"\n##    Format   3.0\n"},
			/* A pin that rewrites nothing leaves the file as it was. */
			{"a: 1\n##    Format   3\n", &oct10, 0, "a: 1\n##    Format   3\n"},
			/* A line the pin refused stays as typed, as on load. */
			{"o: \"open\n##    Format   3\n", &oct10, 0, "o: \"open\n## SHCL format 3.0\n"},
		};
		for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
			shcl_upgraded up = shcl_upgrade_dated(cases[i].text, strlen(cases[i].text), cases[i].mtime, v2_from(cases[i].from_v2), 0);
			if (up.current != (strcmp(cases[i].want, cases[i].text) == 0) || !up_is(&up, cases[i].want)) fail(at, up.text ? up.text : "no text");
			shcl_upgraded_free(&up);
		}
		char udir[256], f[320];
		up_dir(udir, sizeof udir, "upbeta");
		snprintf(f, sizeof f, "%s/f.shcl", udir);
		const struct { int64_t mtime; const char *want; } files[] = {{nov10, beta}, {oct10, made}};
		for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
			shcl_upgraded up;
			put_file(f, beta);
			pin_mtime(f, files[i].mtime);
			int is_beta = files[i].want == beta;
			if (shcl_upgrade_file(f, NULL, 0, &up, NULL, NULL) != SHCL_UPGRADE_OK || up.current != is_beta) fail(at, "upgrade_file");
			if (!file_is(f, files[i].want)) fail(at, "file text");
			if (!up.current && up.backup) remove(up.backup);
			shcl_upgraded_free(&up);
		}
		dir_clear(udir);
	}
	test_id("dfj9p", "a_file_whose_stamp_mtime_and_content_disagree_loads_and_upgrades_by_its_read");
	{
		/* A file whose stamp, mtime and content disagree loads and upgrades by
		   the format shcl_find_format gives it, with the mtime pinned on the
		   file. Rust's
		   a_file_whose_stamp_mtime_and_content_disagree_loads_and_upgrades_by_its_read
		   has the same rows. */
		const char *at = "a_file_whose_stamp_mtime_and_content_disagree_loads_and_upgrades_by_its_read";
		const int64_t sep1 = 1788220800;  /* 2026-09-01 */
		const int64_t oct10 = 1791590400; /* 2026-10-10 */
		const int64_t nov20 = 1795132800; /* 2026-11-20 */
		const int64_t y2020 = 1577836800; /* before any format */
#define DX_CT "a: 1, 2\nb: \"x\\ty\"\n"
#define DX_TAB "b: \"x\\ty\"\n"
#define DX_MADE "a: [1, 2]\nb: \"x\xe2\x97\x89TAB\xe2\x97\x89y\"\n"
#define DX_MADE_TAB "b: \"x\xe2\x97\x89TAB\xe2\x97\x89y\"\n"
#define DX_F3 "##    Format   3\n"
#define DX_F30 "##    Format   3.0\n"
#define DX_S SHCL_STAMP_LINE "\n"
		/* The text, its mtime, what shcl_upgrade gives, which is the text
		   when current, and NULL when it refuses, and what the load keeps,
		   with its errors. */
		const struct { const char *text; int64_t mtime; const char *upgraded, *loaded, *errors; } cases[] = {
			/* 2.0 by one second, so the escape reads 2 ways and upgrade
			   refuses, and from 3.0-1f8 on, a pin's escape. The load says so, and its save refuses (2026120219214186). */
			{DX_CT, 1790121599, NULL, "a: [1, 2]\n" DX_TAB DX_S, "E031@2"},
			{DX_CT, 1790121600, DX_MADE DX_S, DX_MADE DX_S, ""},
			/* A whole stamp beats the mtime and the tells. A 2.0 or pin stamp is ignored since 2026120908123388, so its rows are out.
			{DX_CT "## SHCL format 2.0\n", nov20, DX_MADE DX_S, DX_MADE DX_S, ""}, */
			{DX_CT DX_S, sep1, DX_CT DX_S, DX_CT DX_S, "E026@1"},
			// {"a:\n\t- x\n## SHCL format 2.0\n", nov20, "a:\n\t- x\n## SHCL format 2.0\n", "a:\n\t- x\n" DX_S, ""},
			// {"a: [1, 2]\n## SHCL format 3.0-a37\n", nov20, "a: [1, 2]\n## SHCL format 3.0-a37\n", "a: [1, 2]\n" DX_S, ""},
			/* A tie goes to 3.0, and one line more to 3.0-a37. */
			{DX_CT "c:\n\t- x\n", nov20, DX_CT "c:\n\t- x\n", DX_CT "c:\n\t- x\n" DX_S, "E026@1"},
			{DX_CT "c:\n\t- x\nd: 3, 4\n", nov20, DX_MADE "c:\n\t- x\nd: [3, 4]\n" DX_S, DX_MADE "c:\n\t- x\nd: [3, 4]\n" DX_S, ""},
			/* beta1's stamp, then 3.0-a37 or 3.0-9ef by one second, and an
			   mtime older than the stamp, which is ignored. */
			{DX_TAB DX_F3, 1791849599, DX_MADE_TAB DX_S, DX_MADE_TAB DX_F30, ""},
			{DX_TAB DX_F3, 1791849600, DX_TAB DX_F3, DX_TAB DX_F30, ""},
			{DX_TAB DX_F3, sep1, DX_TAB DX_F3, DX_TAB DX_F30, ""},
			/* Brackets read as 3.0, so a tab 3.0-a37 wrote stays a
			   backslash. */
			{"a: [1, 2]\n" DX_TAB, nov20, "a: [1, 2]\n" DX_TAB, "a: [1, 2]\n" DX_TAB DX_S, ""},
			/* An mtime before any format is ignored. */
			{DX_TAB, y2020, DX_TAB, DX_TAB DX_S, ""},
			{DX_TAB, oct10, DX_MADE_TAB DX_S, DX_MADE_TAB DX_S, ""},
			/* A Format 1 line is ignored since 2026120908123388, so its row is out.
			{"a: 1, 2\n##    Format   1\n", nov20, "a: [1, 2]\n" DX_S, "a: [1, 2]\n" DX_F30, ""}, */
		};
#undef DX_CT
#undef DX_TAB
#undef DX_MADE
#undef DX_MADE_TAB
#undef DX_F3
#undef DX_F30
#undef DX_S
		char xdir[256], f[320], errs[128];
		up_dir(xdir, sizeof xdir, "disagree");
		for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
			const char *text = cases[i].text;
			const char *want = cases[i].upgraded ? cases[i].upgraded : text;
			int current = cases[i].upgraded && !strcmp(cases[i].upgraded, text);
			shcl_upgraded up = shcl_upgrade_dated(text, strlen(text), &cases[i].mtime, NULL, 0);
			if (up.current != current || !up_is(&up, want)) {
				fprintf(stderr, "%s at %lld: %s\n", text, (long long)cases[i].mtime, up.text ? up.text : "no text");
				fail(at, "upgrade");
			}
			shcl_upgraded_free(&up);
			snprintf(f, sizeof f, "%s/f%zu.shcl", xdir, i);
			put_file(f, text);
			pin_mtime(f, cases[i].mtime);
			shcl_load_options opts = {0};
			opts.keep_lines = opts.migrate = 1;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			size_t en = 0;
			errs[0] = 0;
			for (size_t d = 0; doc && d < shcl_diag_count(doc); d++) {
				if (shcl_diag_severity(doc, d) != SHCL_SEV_ERROR) continue;
				int n = snprintf(errs + en, sizeof errs - en, "%s%s@%zu", en ? " " : "", shcl_diag_code(doc, d), shcl_diag_line(doc, d));
				if (n < 0 || (size_t)n >= sizeof errs - en) { fail(at, "errors too long"); break; }
				en += (size_t)n;
			}
			shcl_str kt = doc ? text_kept(doc, NULL) : (shcl_str){"", 0};
			/* A line that reads 2 ways keeps the save from going. */
			int apart = !strncmp(cases[i].errors, "E031@", 5);
			const char *loaded = apart ? "" : cases[i].loaded;
			if (apart && (!doc || shcl_old_format_line(doc) != (size_t)strtoul(cases[i].errors + 5, NULL, 10))) fail(at, "the line a save refuses at");
			if (!doc || kt.n != strlen(loaded) || memcmp(kt.p, loaded, kt.n) != 0 || strcmp(errs, cases[i].errors)) {
				fprintf(stderr, "load of %s at %lld: %.*s [%s]\n", text, (long long)cases[i].mtime, (int)kt.n, kt.p, errs);
				fail(at, "load");
			}
			shcl_free(doc);
			/* A text that reads 2 ways is refused, and the file stays. */
			shcl_upgraded fu;
			shcl_upgrade_error ue = shcl_upgrade_file(f, NULL, 0, &fu, NULL, NULL);
			if (ue != (cases[i].upgraded ? SHCL_UPGRADE_OK : SHCL_UPGRADE_AMBIGUOUS) || (ue == SHCL_UPGRADE_OK && fu.current != current)) fail(at, "upgrade_file");
			if (!file_is(f, want)) fail(at, "file text");
			shcl_upgraded_free(&fu);
		}
		dir_clear(xdir);
	}
	test_id("dfgyf", "a_load_converts_from_the_format_its_mtime_gives");
	{
		/* A load that migrates converts from the format shcl_find_format gives
		   the file's text and mtime, with the mtime pinned on the file. One
		   whose format reads like this one's but for refused lines comes back
		   as typed, and an older one goes through the 2.x migration that
		   stands in for its steps (2026111908443663). Same rows in every
		   runner. */
		const char *at = "load convert";
		const int64_t aug6 = 1785974400;  /* 2026-08-06, to 1.1 */
		const int64_t oct10 = 1791590400; /* 2026-10-10, to 3.0-a37 */
		const int64_t oct20 = 1792454400; /* 2026-10-20, to 3.0-9ef */
		const int64_t oct30 = 1793318400; /* 2026-10-30, to 3.0-a65 */
		const int64_t nov10 = 1794268800; /* 2026-11-10, every format */
		const int64_t y2020 = 1577836800; /* before any format, so ignored */
		const char *quote = "a: \"q\n", *brackets = "a: [1, 2]\n";
		/* The text, the mtime, from_v2, and whether it goes through migrate. */
		const struct { const char *text; int64_t mtime; int from_v2, migrated; } cases[] = {
			{quote, nov10, 0, 0},
			{quote, oct30, 0, 0},
			{quote, oct20, 0, 0},
			{quote, y2020, 0, 0},
			{quote, aug6, 0, 1},
			{quote, nov10, 1, 1},
			{brackets, nov10, 0, 0},
			{brackets, oct10, 0, 1},
		};
		char cdir[256], f[320];
		up_dir(cdir, sizeof cdir, "loadconv");
		snprintf(f, sizeof f, "%s/f.shcl", cdir);
		for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
			const char *text = cases[i].text;
			put_file(f, text);
			pin_mtime(f, cases[i].mtime);
			shcl_load_options opts = {0};
			opts.keep_lines = opts.migrate = 1;
			opts.from = v2_from(cases[i].from_v2);
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			shcl_migration mig = {0};
			if (cases[i].migrated) mig = shcl_migrate_unstamped(text, strlen(text), v2_from(cases[i].from_v2));
			const char *want = cases[i].migrated ? mig.text : text;
			size_t want_len = strlen(want);
			int k = 0;
			shcl_str kt = text_kept(doc, &k);
			if (kt.n != want_len + sizeof SHCL_STAMP_LINE || memcmp(kt.p, want, want_len) != 0 || memcmp(kt.p + want_len, SHCL_STAMP_LINE "\n", sizeof SHCL_STAMP_LINE) != 0) {
				fprintf(stderr, "%s at %lld, from_v2 %d: %.*s\n", text, (long long)cases[i].mtime, cases[i].from_v2, (int)kt.n, kt.p);
				fail(at, "kept text");
			}
			if (shcl_lost_count(doc) != (cases[i].migrated ? mig.lost : 0)) fail(at, "lost");
			if (!file_is(f, text)) fail(at, "the load wrote the file");
			shcl_free(doc);
			free(mig.text);
		}
		dir_clear(cdir);
	}
	test_id("dfh7e", "a_load_converts_from_a_pinned_dev_format");
	{
		/* A file from a pin of 3.0-1f8 to 3.0-a37 is rewritten into the
		   format 3 value syntax on load. A backslash outside double quotes was
		   text and stays, an escape in double quotes becomes its `◉`
		   name, and a line the pin refused stays as typed. Which escapes it
		   read and refused goes by the pin: `\u` from 3.0-b10, and a Windows
		   path from 3.0-f8e (2026111912004261). shcl_upgrade_dated makes over
		   the same text. Same rows in every runner. */
		#define MK "\xe2\x97\x89"
		const char *at = "pin convert";
		const int64_t sep26 = 1790380800; /* 2026-09-26, to 3.0-30d */
		const int64_t oct1 = 1790812800;  /* 2026-10-01, to 3.0-b10 */
		const int64_t oct10 = 1791590400; /* 2026-10-10, to 3.0-a37 */
		const char *text =
			"a: \"x\\ty\"\n"
			"b: 'C:\\new'\n"
			"c: C:\\temp\n"
			"d: 1, 2\n"
			"e: \"\\u00e9\"\n"
			"f:\n"
			"\t* one\n"
			"\t* \"t\\\"wo\"\n"
			"s: p\n"
			"s[\"p\"].h: 1\n"
			"\"q\\\"r\": 5\n"
			"p: \"C:\\temp\"\n"
			"u: \"\\q\"\n"
			"o: \"open\n";
		const char *common =
			"a: \"x" MK "TAB" MK "y\"\n"
			"b: 'C:\\new'\n"
			"c: C:\\temp\n"
			"d: [1, 2]\n";
		const char *tail =
			"f:\n"
			"\t- one\n"
			"\t- 't\"wo'\n"
			"s: p\n"
			"s(\"p\").h: 1\n"
			"'q\"r': 5\n";
		/* 3.0-30d read `\u` and `\q` as text. 3.0-b10 read `\u00e9` as a
		   character and refused `\q`, and 3.0-a37 refused the path too. */
		const struct { int64_t mtime; const char *e, *end; } cases[] = {
			{sep26, "e: \"\\u00e9\"\n", "p: \"C:" MK "TAB" MK "emp\"\nu: \"\\q\"\n"},
			{oct1, "e: \"\xc3\xa9\"\n", "p: \"C:" MK "TAB" MK "emp\"\nu: \"\\q\"\n"},
			{oct10, "e: \"\xc3\xa9\"\n", "p: \"C:\\temp\"\nu: \"\\q\"\n"},
		};
		char pdir[256], f[320], want[1024];
		up_dir(pdir, sizeof pdir, "pinconv");
		snprintf(f, sizeof f, "%s/f.shcl", pdir);
		for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
			snprintf(want, sizeof want, "%s%s%s%so: \"open\n" SHCL_STAMP_LINE "\n", common, cases[i].e, tail, cases[i].end);
			put_file(f, text);
			pin_mtime(f, cases[i].mtime);
			shcl_load_options opts = {0};
			opts.keep_lines = opts.migrate = 1;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			int k = 0;
			shcl_str kt = text_kept(doc, &k);
			if (kt.n != strlen(want) || memcmp(kt.p, want, kt.n) != 0 || shcl_lost_count(doc) != 0) {
				fprintf(stderr, "at %lld: %.*s\n", (long long)cases[i].mtime, (int)kt.n, kt.p);
				fail(at, "kept text");
			}
			shcl_free(doc);
			shcl_upgraded up = shcl_upgrade_dated(text, strlen(text), &cases[i].mtime, NULL, 0);
			if (up.current || !up_is(&up, want)) {
				fprintf(stderr, "upgrade at %lld: %s\n", (long long)cases[i].mtime, up.text ? up.text : "no text");
				fail(at, "upgrade");
			}
			shcl_upgraded_free(&up);
		}
		dir_clear(pdir);
		#undef MK
	}
	test_id("dfhfn", "a_load_converts_from_a_1x_or_2x_format");
	{
		/* A file from 1.0, 1.1 or 2.0 goes through the 2.x rewrite on load,
		   with each format's own reads where they differ. 1.x keyed a quoted
		   name by its text as typed and 2.0 resolved it, 1.x matched a quoted
		   selector against an array's display form too, and 1.0 matched a
		   selector's backslash pair as typed. A line the step can't be sure of
		   stays as typed and counts as lost (2026111917071578). Same rows in
		   every runner. */
		#define MK "\xe2\x97\x89"
		const char *at = "1x convert";
		const int64_t jul20 = 1784505600; /* 2026-07-20, to 1.0 */
		const int64_t aug6 = 1785974400;  /* 2026-08-06, to 1.1 */
		const int64_t sep1 = 1788220800;  /* 2026-09-01, to 2.0 */
		const char *text = "\"a\\\"b\": 1\n'a\"b': 2\n\"c\\td\": 3\ns: q\ns[\"q\\\"r\"].h: 1\nx: a, b\nx[\"a, b\"].h: 1\n";
		const char *mid = "\"c\\td\": 3\ns: q\n";
		/* 2.0 read `"c\td"` with a tab, which reads clean as text now, so the
		   file could be a 3.0 one, and it stays, counted lost, and the save refuses (2026120219214186). */
		const struct { int64_t mtime; const char *head, *tail; size_t lost; } cases[] = {
			{jul20, "'a\\\"b': 1\n'a\"b': 2\n", "s[\"q\\\"r\"].h: 1\nx: [a, b]\nx[\"a, b\"].h: 1\n", 2},
			{aug6, "'a\\\"b': 1\n'a\"b': 2\n", "s('q\"r').h: 1\nx: [a, b]\nx[\"a, b\"].h: 1\n", 1},
			{sep1, "'a\"b': 1\n'a\"b': 2\n", "s('q\"r').h: 1\nx: [a, b]\nx(\"a, b\").h: 1\n", 1},
		};
		char vdir[256], f[320], want[1024], want_v2[1024];
		up_dir(vdir, sizeof vdir, "v1conv");
		snprintf(f, sizeof f, "%s/f.shcl", vdir);
		for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
			snprintf(want, sizeof want, "%s%s%s" SHCL_STAMP_LINE "\n", cases[i].head, mid, cases[i].tail);
			put_file(f, text);
			pin_mtime(f, cases[i].mtime);
			shcl_load_options opts = {0};
			opts.keep_lines = opts.migrate = 1;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			int k = 0;
			shcl_str kt = text_kept(doc, &k);
			if (cases[i].mtime == sep1) {
				if (shcl_old_format_line(doc) != 3) fail(at, "the line a save refuses at");
				want[0] = 0;
			}
			if (kt.n != strlen(want) || memcmp(kt.p, want, kt.n) != 0 || shcl_lost_count(doc) != cases[i].lost) {
				fprintf(stderr, "at %lld: lost %zu\n%.*s\n", (long long)cases[i].mtime, shcl_lost_count(doc), (int)kt.n, kt.p);
				fail(at, "kept text");
			}
			shcl_free(doc);
			/* upgrade writes nothing over the name that reads 2 ways. */
			shcl_upgraded up = shcl_upgrade_dated(text, strlen(text), &cases[i].mtime, NULL, 0);
			int is2 = cases[i].mtime == sep1;
			if (!up_is(&up, is2 ? text : want) || up.lost != (is2 ? 0 : cases[i].lost) || up.ambiguous != (size_t)is2) {
				fprintf(stderr, "upgrade at %lld: lost %zu ambiguous %zu\n%s\n", (long long)cases[i].mtime, up.lost, up.ambiguous, up.text ? up.text : "no text");
				fail(at, "upgrade");
			}
			shcl_upgraded_free(&up);
			if (!is2) continue;
			/* from_v2 takes it as 2.0 too, and says it isn't a 3.0 one. */
			snprintf(want_v2, sizeof want_v2, "%s\"c" MK "TAB" MK "d\": 3\ns: q\n%s" SHCL_STAMP_LINE "\n", cases[i].head, cases[i].tail);
			up = shcl_upgrade_dated(text, strlen(text), NULL, "2.0", 0);
			if (!up_is(&up, want_v2) || up.lost != 0) {
				fprintf(stderr, "from_v2: lost %zu\n%s\n", up.lost, up.text ? up.text : "no text");
				fail(at, "from_v2");
			}
			shcl_upgraded_free(&up);
		}
		dir_clear(vdir);
		#undef MK
	}
	test_id("dfzkz", "upgrade_refuses_a_refused_line_that_opens_a_block_now");
	{
		/* A line an old format refused, kept as typed, where these rules open
		   a raw block on it and that format didn't, turns the fields after it
		   into a body. The upgrade writes nothing and names the line, with
		   from and without, clean now or not, and a load with migrate counts
		   the lines as lost (2026112913584407). A head every format read
		   takes its block both ways. Same rows in every runner. */
		const char *at = "split block";
		const int64_t b10 = 1790856000; /* 2026-10-01 12:00, 3.0-b10 */
		/* text, mtime (0 for none), from, the line named (0 for none), and
		   whether the load loses any. */
		const struct { const char *text; int64_t mtime; const char *from; size_t line; int lost; } rows[] = {
			{"a b: ```\nc: 1\nd: 2\n```\ne: 3\n", b10, NULL, 1, 1},
			{"'C:\\': ```\nc: 1\nd: 2\n", 0, "2.0", 1, 1},
			{"s(p).h: ```\nc: 1\nd: 2\n```\ne: 3\n", b10, NULL, 1, 1},
			{"s(p).h: ```\nc: 1\nd: 2\n```\ne: 3\n", 0, "2.0", 1, 1},
			{"x: 1\nit's: ~~~\nc: 1\n~~~\n", 0, "3.0-b10", 2, 1},
			{"a: ```\nc: 1\nd: 2\n```\ne: 3\n", b10, NULL, 0, 0},
			{"a: ```\nc: 1\nd: 2\n```\ne: 3\n", 0, "2.0", 0, 0},
		};
		char sdir[256], f[320];
		up_dir(sdir, sizeof sdir, "splitblock");
		snprintf(f, sizeof f, "%s/f.shcl", sdir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text;
			shcl_upgraded up = shcl_upgrade_dated(text, strlen(text), rows[i].mtime ? &rows[i].mtime : NULL, rows[i].from, 0);
			int named = rows[i].line ? up.errors_left_n == 1 && up.errors_left[0] == rows[i].line && !up.current && up_is(&up, text) : up.errors_left_n == 0;
			if (!named) fail(at, text);
			shcl_upgraded_free(&up);
			put_file(f, text);
			int64_t when = rows[i].mtime ? rows[i].mtime : 1794268800; /* 2026-11-10 when none */
			pin_mtime(f, when);
			shcl_load_options opts = {0};
			opts.migrate = 1;
			opts.from = rows[i].from;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			if (!doc || (shcl_lost_count(doc) > 0) != rows[i].lost) fail(at, "load lost count");
			shcl_free(doc);
		}
		dir_clear(sdir);
	}
	test_id("dfzn0", "upgrade_refuses_a_block_an_a37_or_2x_file_reads_apart");
	{
		/* 3.0-a37 let a line that doesn't tokenize take a fence after its
		   colon, and the pins before it didn't, so a file found to be 3.0-a37
		   by its mtime alone, which may be an older pin's, is refused where
		   the 2 read a block apart. Named 3.0-a37 by its stamp or from, it
		   reads by 3.0-a37's rules, where a `- ` line was a field line. A
		   clean 1.0 to 2.0 file found by its mtime is refused too where these
		   rules open a block 2.x didn't (2026112919211598, 2026112919212852).
		   Same rows in every runner. */
		const char *at = "a37 block";
		const int64_t a37 = 1791201600; /* 2026-10-05 12:00 */
		const int64_t f8e = 1790942400; /* 2026-10-02 12:00, before 3.0-a37 counts */
		const int64_t v20 = 1788264000; /* 2026-09-01 12:00 */
		#define ITEM "x:\n\t- k: ```\n\tc: 1\n\td: 2\n"
		#define FIELD "a b: ```\nc: 1\nd: 2\n```\ne: 3\n"
		#define STAMP "##    Format   3.0-a37\n"
		/* text, mtime, from, the line named (0 for none), and whether the
		   load loses any. */
		const struct { const char *text; int64_t mtime; const char *from; size_t line; int lost; } rows[] = {
			{ITEM, a37, NULL, 2, 1},
			{STAMP ITEM, a37, NULL, 3, 1},
			{ITEM, a37, "3.0-a37", 2, 1},
			{ITEM, f8e, NULL, 0, 0},
			{FIELD, a37, NULL, 1, 1},
			/* A pin's stamp is ignored since 2026120908123388, so only from names 3.0-a37 alone.
			{STAMP FIELD, a37, NULL, 0, 0}, */
			{FIELD, a37, "3.0-a37", 1, 0},
			{FIELD, a37, "3", 1, 1},
			{FIELD, f8e, NULL, 1, 1},
			{"s(p).h: ```\nc: 1\nd: 2\n```\ne: 3\n", v20, NULL, 1, 1},
			{"x: 1\n\"C:\\\": ~~~\nc: 1\n~~~\n", v20, NULL, 2, 1},
			{"a: ```\nc: 1\n```\ne: 3\n", v20, NULL, 0, 0},
		};
		#undef ITEM
		#undef FIELD
		#undef STAMP
		char adir[256], f[320];
		up_dir(adir, sizeof adir, "a37block");
		snprintf(f, sizeof f, "%s/f.shcl", adir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text;
			shcl_upgraded up = shcl_upgrade_dated(text, strlen(text), &rows[i].mtime, rows[i].from, 0);
			int named = rows[i].line ? up.errors_left_n == 1 && up.errors_left[0] == rows[i].line && !up.current && up_is(&up, text) : up.errors_left_n == 0;
			if (!named) fail(at, text);
			shcl_upgraded_free(&up);
			put_file(f, text);
			pin_mtime(f, rows[i].mtime);
			shcl_load_options opts = {0};
			opts.migrate = 1;
			opts.from = rows[i].from;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			if (!doc || (shcl_lost_count(doc) > 0) != rows[i].lost) fail(at, "load lost count");
			shcl_free(doc);
		}
		dir_clear(adir);
	}
	test_id("dfzp4", "upgrade_refuses_a_2x_scalar_beside_a_star_list_of_it");
	{
		/* A 1.0 to 2.0 file found by its mtime, with no from or Format line, where a scalar has a `*` list of it under the same parent, was one instance then and is 2 once the `*` line is a `- ` item. The upgrade writes nothing and names the scalar's line, and a load with migrate counts it lost. With from or a Format line the scalar is folded into `[x]` as before. A `- ` line those formats refused is no list of it (2026112914012958). Same rows in every runner. */
		const char *at = "2x fold";
		const int64_t v10 = 1784548800; /* 2026-07-20 12:00 */
		const int64_t v11 = 1786363200; /* 2026-08-10 12:00 */
		const int64_t v20 = 1788264000; /* 2026-09-01 12:00 */
		#define PAIR "k: v\nk:\n\t* v\n"
		/* text, mtime, from, the lines named (0 for none), whether the load loses any, and a line the upgrade's text has. */
		const struct { const char *text; int64_t mtime; const char *from; size_t lines[2]; int lost; const char *has; } rows[] = {
			{PAIR, v20, NULL, {1, 0}, 1, NULL},
			{PAIR, v11, NULL, {1, 0}, 1, NULL},
			{PAIR, v10, NULL, {1, 0}, 1, NULL},
			{"k:\n\t* v\nk: v\n", v20, NULL, {3, 0}, 1, NULL},
			{"p:\n\tk: v\n\tk:\n\t\t* v\n", v20, NULL, {2, 0}, 1, NULL},
			{"a: 1\na:\n\t* 1\nb: 2\nb:\n\t* 2\n", v20, NULL, {1, 4}, 1, NULL},
			{PAIR, v20, "2.0", {0, 0}, 0, "k: [v]\n"},
			/* A 2.0 stamp is ignored since 2026120908123388, so only from names 2.0.
			{"##    Format   2.0\n" PAIR, v20, NULL, {0, 0}, 0, "\nk: [v]\n"}, */
			{"k: v\nk:\n\t* w\n", v20, NULL, {0, 0}, 0, "\n\t- w\n"},
			{"k: v\nk:\n\t- v\n", v20, NULL, {0, 0}, 0, NULL},
		};
		#undef PAIR
		char fdir[256], f[320];
		up_dir(fdir, sizeof fdir, "2xfold");
		snprintf(f, sizeof f, "%s/f.shcl", fdir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text;
			shcl_upgraded up = shcl_upgrade_dated(text, strlen(text), &rows[i].mtime, rows[i].from, 0);
			size_t want = rows[i].lines[1] ? 2 : rows[i].lines[0] ? 1 : 0;
			int named = up.errors_left_n == want;
			for (size_t k = 0; named && k < want; k++) named = up.errors_left[k] == rows[i].lines[k];
			if (want && (up.current || !up_is(&up, text))) named = 0;
			if (rows[i].has && !(up.text && strstr(up.text, rows[i].has))) named = 0;
			if (!named) fail(at, text);
			shcl_upgraded_free(&up);
			put_file(f, text);
			pin_mtime(f, rows[i].mtime);
			shcl_load_options opts = {0};
			opts.migrate = 1;
			opts.from = rows[i].from;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			if (!doc || (shcl_lost_count(doc) > 0) != rows[i].lost) fail(at, "load lost count");
			shcl_free(doc);
		}
		dir_clear(fdir);
	}
	test_id("dg0pc", "upgrade_refuses_fields_beside_an_item_an_old_format_read");
	{
		/* Every format before 3.0-9ef refused a `- ` line and read a `*` item, and read the fields beside either under one parent. Now those fields are E001 and bind nothing, so in a file found to be that old the upgrade writes nothing and names each such field line, as with from, and a load with migrate counts them lost. A field above the item keeps its value. A `- ` item dated from 3.0-a65 on is left, but 3.0-9ef kept the fields beside it with an E001, so one dated then is named too (2026120118015517), and a `*` one, which those formats refuse, is read by an older format whatever the mtime (2026113008502166). Same rows in every runner. */
		const char *at = "fields beside an item";
		const int64_t v10 = 1784548800; /* 2026-07-20 12:00 */
		const int64_t v20 = 1788264000; /* 2026-09-01 12:00 */
		const int64_t f1f8 = 1790251200; /* 2026-09-24 12:00 */
		const int64_t b10 = 1790942400; /* 2026-10-02 12:00 */
		const int64_t a37 = 1791201600; /* 2026-10-05 12:00 */
		const int64_t e9ef = 1792497600; /* 2026-10-20 12:00 */
		const int64_t a65 = 1793534400; /* 2026-11-01 12:00 */
		#define DASH "x:\n\t- a\n\tc: 1\n\td: 2\n"
		#define STAR "x:\n\t* a\n\tc: 1\n\td: 2\n"
		/* text, mtime, from, the lines named (0 for none), and whether the load loses any. */
		const struct { const char *text; int64_t mtime; const char *from; size_t lines[2]; int lost; } rows[] = {
			{DASH, v20, NULL, {3, 4}, 1},
			{STAR, v20, NULL, {3, 4}, 1},
			{DASH, v10, NULL, {3, 4}, 1},
			{STAR, v10, NULL, {3, 4}, 1},
			{DASH, f1f8, NULL, {3, 4}, 1},
			{STAR, b10, NULL, {3, 4}, 1},
			{DASH, a37, NULL, {3, 4}, 1},
			{STAR, a37, NULL, {3, 4}, 1},
			{STAR, v20, "2.0", {3, 4}, 1},
			{"p:\n\tx:\n\t\t* a\n\t\t# n\n\n\t\tc: 1\n", v20, NULL, {6, 0}, 1},
			{"x:\n\tc: 1\n\td: 2\n\t* a\n", v20, NULL, {0, 0}, 0},
			{"x:\n\t* a\ny: 1\n", v20, NULL, {0, 0}, 0},
			{DASH, e9ef, NULL, {3, 4}, 1},
			{DASH, a65, NULL, {0, 0}, 0},
			{STAR, e9ef, NULL, {3, 4}, 1},
		};
		char fdir[256], f[320];
		up_dir(fdir, sizeof fdir, "beside");
		snprintf(f, sizeof f, "%s/f.shcl", fdir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text;
			shcl_upgraded up = shcl_upgrade_dated(text, strlen(text), &rows[i].mtime, rows[i].from, 0);
			size_t want = rows[i].lines[1] ? 2 : rows[i].lines[0] ? 1 : 0;
			int named = up.errors_left_n == want;
			for (size_t k = 0; named && k < want; k++) named = up.errors_left[k] == rows[i].lines[k];
			if (want && (up.current || !up_is(&up, text))) named = 0;
			if (!named) fail(at, text);
			shcl_upgraded_free(&up);
			put_file(f, text);
			pin_mtime(f, rows[i].mtime);
			shcl_load_options opts = {0};
			opts.migrate = 1;
			opts.from = rows[i].from;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			if (!doc || (shcl_lost_count(doc) > 0) != rows[i].lost) fail(at, "load lost count");
			shcl_free(doc);
		}
		dir_clear(fdir);
		/* With no format found the file may be 3.0, so only the fields the `*` rewrite takes count. */
		const struct { const char *text, *from; size_t lost; } mrows[] = {{STAR, NULL, 2}, {DASH, NULL, 0}, {STAR, "2.0", 2}};
		for (size_t i = 0; i < sizeof mrows / sizeof mrows[0]; i++) {
			shcl_migration m = shcl_migrate(mrows[i].text, strlen(mrows[i].text), mrows[i].from);
			if (m.lost != mrows[i].lost) fail(at, "migrate lost count");
			free(m.text);
		}
		#undef DASH
		#undef STAR
	}
	test_id("dg4kr", "a_migrate_load_names_a_value_that_reads_2_ways_and_its_save_refuses");
	{
		/* A load with migrate gives E031 on each line holding a piece that reads one way under the file's format and another under these rules, which it keeps as typed, and counts it lost, and the save refuses with SHCL_SAVE_OLD_FORMAT, shcl_old_format_line naming the first, whatever the options, until an upgrade with from settles it. A clean 1.x or 2.0 file without from reads by these rules, as the upgrade leaves it (2026120219214186). Same rows in every runner: text, mtime, from, and the lines given E031. */
		const char *at = "reads 2 ways";
		const int64_t v11 = 1786363200; /* 2026-08-10 12:00 */
		const int64_t v20 = 1788264000; /* 2026-09-01 12:00 */
		const struct { const char *text; int64_t mtime; const char *from; size_t lines[2]; } rows[] = {
			{"p: a,b\nk:\n\t* x\n", v11, NULL, {1, 0}},
			{"p: a,b\nk:\n\t* x\n", v20, NULL, {1, 0}},
			{"k:\n\t* x\np: a,b\nq: c,d\n", v20, NULL, {3, 4}},
			{"a: `x`\nk:\n\t* x\n", v20, NULL, {1, 0}},
			{"q: 1\np: sma(close, 10)\n", v20, "2.0", {2, 0}},
			{"p: a,b\nq: 1\n", v20, NULL, {0, 0}},
			{"p: a,b\nk:\n\t* x\n", v20, "2.0", {0, 0}},
		};
		char fdir[256], f[320];
		up_dir(fdir, sizeof fdir, "twoways");
		snprintf(f, sizeof f, "%s/f.shcl", fdir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text;
			size_t want_n = rows[i].lines[1] ? 2 : rows[i].lines[0] ? 1 : 0;
			for (int keep = 0; keep < 2; keep++) {
				put_file(f, text);
				pin_mtime(f, rows[i].mtime);
				shcl_load_options opts = {0};
				opts.keep_lines = keep;
				opts.migrate = 1;
				opts.from = rows[i].from;
				shcl_file_status st;
				shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, &st);
				if (!doc) { fail(at, "load"); continue; }
				size_t named = 0;
				for (size_t k = 0; k < shcl_diag_count(doc); k++) {
					if (strcmp(shcl_diag_code(doc, k), "E031") != 0) continue;
					if (named >= 2 || shcl_diag_line(doc, k) != rows[i].lines[named] || shcl_diag_severity(doc, k) != SHCL_SEV_ERROR) fail(at, text);
					named++;
				}
				if (named != want_n) fail(at, text);
				int kept = 0;
				shcl_str t;
				if (!want_n) {
					shcl_save_options go = {0};
					go.keep_lines = keep; go.force = 1; go.lossy = 1;
					if (shcl_save_file_with(doc, f, go, &kept, NULL) != SHCL_SAVE_OK) fail(at, text);
					shcl_free(doc);
					continue;
				}
				if (st != SHCL_FILE_HAD_ERRORS || shcl_lost_count(doc) < want_n) fail(at, text);
				if (shcl_old_format_line(doc) != rows[i].lines[0]) fail(at, text);
				shcl_save_options how[3] = {{0}, {0}, {0}};
				how[1].keep_lines = 1;
				how[2].lossy = 1; how[2].force = 1;
				for (size_t k = 0; k < 3; k++)
					if (shcl_save_file_with(doc, f, how[k], &kept, NULL) != SHCL_SAVE_OLD_FORMAT) fail(at, text);
				if (shcl_to_text_keep_lines(doc, &t, &kept) != SHCL_SAVE_OLD_FORMAT || t.n) fail(at, text);
				if (!file_is(f, text)) fail(at, "a refused save wrote the file");
				shcl_free(doc);
				/* A Strict load fails on it, as on any error. */
				doc = shcl_load_file_opts(f, SHCL_STRICT, opts, NULL);
				if (!doc || !shcl_strict_failed(doc)) fail(at, "Strict load passed");
				shcl_free(doc);
			}
		}
		/* The upgrade the refusal names settles it, and the load reads the 1.1 array. */
		put_file(f, "p: a,b\nk:\n\t* x\n");
		pin_mtime(f, v11);
		shcl_upgraded up;
		if (shcl_upgrade_file(f, "1.1", 0, &up, NULL, NULL) != SHCL_UPGRADE_OK) fail(at, "upgrade");
		shcl_upgraded_free(&up);
		shcl_load_options mo = {0};
		mo.migrate = 1;
		shcl_file_status st;
		shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, mo, &st);
		if (!doc || st != SHCL_FILE_CLEAN) fail(at, "load after upgrade");
		else {
			shcl_read_str_arr r = shcl_read_string_array(doc, "p", 1);
			if (r.n != 2 || r.values[0].n != 1 || r.values[0].p[0] != 'a' || r.values[1].p[0] != 'b') fail(at, "p after upgrade");
			if (shcl_save_file(doc, f, NULL) != SHCL_SAVE_OK) fail(at, "save after upgrade");
		}
		shcl_free(doc);
		dir_clear(fdir);
	}
	test_id("dgq6f", "kept_2_ways_merges_in_line_order_in_near_linear_time");
	{
		/* Each E031 from s_kept_2_ways goes after the diagnostics on its line, in line order, whatever order the lines come in, and the call costs about the lines plus the diagnostics: 200,000 of each, every one going in ahead of all, took many seconds one insert at a time (2026121611225671). Same rows in every runner. */
		shcl_doc *doc = shcl_parse_with("", 0, SHCL_STANDARD);
		if (!doc) { fail("kept_2_ways", "parse"); return 1; }
		static const size_t had[] = {1, 2, 2, 5};
		for (size_t k = 0; k < 4; k++) push_diag(doc, had[k], SHCL_SEV_ERROR, "E026", s_lit(""));
		size_t apart[] = {5, 2, 0, 7, 2};
		s_kept_2_ways(doc, apart, 5);
		static const size_t want_line[] = {0, 1, 2, 2, 2, 2, 5, 5, 7};
		static const char *const want_code[] = {"E031", "E026", "E026", "E026", "E031", "E031", "E026", "E031", "E031"};
		if (doc->diags.len != 9 || doc->lost != 5) fail("kept_2_ways", "count or lost");
		for (size_t k = 0; k < 9 && k < doc->diags.len; k++) if (doc->diags.data[k].line != want_line[k] || strcmp(doc->diags.data[k].code, want_code[k]) != 0) fail("kept_2_ways", "order");
		shcl_free(doc);
		enum { K2_MANY = 200000 };
		doc = shcl_parse_with("", 0, SHCL_STANDARD);
		if (!doc) { fail("kept_2_ways", "parse"); return 1; }
		size_t *lines = (size_t *)malloc(K2_MANY * sizeof *lines);
		if (!lines) { fail("kept_2_ways", "malloc"); return 1; }
		for (size_t k = 0; k < K2_MANY; k++) { push_diag(doc, 1000000 + k, SHCL_SEV_ERROR, "E026", s_lit("")); lines[k] = K2_MANY - 1 - k; }
		clock_t t0 = clock();
		s_kept_2_ways(doc, lines, K2_MANY);
		double took = (double)(clock() - t0) / CLOCKS_PER_SEC;
		int ordered = doc->diags.len == 2 * K2_MANY;
		for (size_t k = 0; ordered && k < doc->diags.len; k++) ordered = k < K2_MANY ? doc->diags.data[k].line == k && !strcmp(doc->diags.data[k].code, "E031") : doc->diags.data[k].line == 1000000 + k - K2_MANY;
		if (!ordered) fail("kept_2_ways", "order at scale");
		/* CPU time. The old insert took many seconds here, and the merge milliseconds, so the bound sits far from both. */
		if (took >= 5.0) fail("kept_2_ways", "over 5 s of CPU for 200,000 kept beside 200,000 diagnostics");
		free(lines);
		shcl_free(doc);
	}
	test_id("dgzn2", "an_old_files_nested_pairs_convert_in_a_few_parses");
	{
		/* A scalar beside a list of it alone in an older file is written as a list, and that can make a new pair below it or on a later line. The text was read again for each, 150 times here, so a small file took minutes (2026122212024581). A file of the same size with no pair is the control, and the 2 take under 24 times each other. They run about 8 times apart in Go, and over 80 on the old code. Same files in the Rust and Go runners, and Python counts the parses. */
		enum { LEVELS = 150, FILL = 3000 };
		static const char *const kinds[] = {"lists first", "scalars first", "flat"};
		SeqBuf text[2] = {{0}, {0}};
		for (int kind = 0; kind < 3; kind++) {
			for (int k = 0; k < 2; k++) {
				SeqBuf *t = &text[k];
				t->n = 0;
				for (int part = 0; part < 2; part++) {
					int scalars = part == (kind != 1);
					if (!scalars && kind == 2) { seq_puts(t, "k: [x]\n"); continue; }
					for (int i = 0; i < LEVELS; i++) {
						int pad = kind == 2 ? 0 : i;
						for (int line = 0; line < (scalars ? 1 : 2); line++) {
							for (int tab = 0; tab < pad; tab++) seq_puts(t, "\t");
							seq_puts(t, scalars ? (k ? "k: y\n" : "k: x\n") : line ? "k:\n" : "k: [x]\n");
						}
					}
				}
				for (size_t i = 0; i < FILL; i++) { seq_line(t, "f", i, ": "); seq_line(t, "value ", i, "\n"); }
			}
			int fine = 0;
			for (int tries = 0; tries < 3 && !fine; tries++) {
				double took[2];
				for (int k = 0; k < 2; k++) {
					clock_t t0 = clock();
					shcl_migration m = shcl_migrate(text[k].p, text[k].n, "3.0-a37");
					took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
					if (!m.text || strstr(m.text, "k: x\n")) { fail("nested pairs", kinds[kind]); return 1; }
					free(m.text);
				}
				fine = took[0] < 24 * took[1];
			}
			if (!fine) fail("nested pairs took over 24 times the CPU of plain lines", kinds[kind]);
		}
		free(text[0].p); free(text[1].p);
	}
	test_id("dgzn3", "scalars_beside_many_lists_of_one_convert_in_linear_time");
	{
		/* Each scalar was compared with every list of one under its parent, which C alone did (2026122212024618). 40,000 of each took about 9 times what the same file with no scalar did. */
		enum { EACH = 40000 };
		SeqBuf text[2] = {{0}, {0}};
		for (int k = 0; k < 2; k++) {
			for (size_t i = 0; i < EACH; i++) seq_line(&text[k], "a", 100000 + i, ": [x]\n");
			for (size_t i = 0; i < EACH; i++) seq_line(&text[k], "b", 100000 + i, k ? ": [y]\n" : ": 1\n");
		}
		int fine = 0;
		for (int tries = 0; tries < 3 && !fine; tries++) {
			double took[2];
			for (int k = 0; k < 2; k++) {
				clock_t t0 = clock();
				shcl_migration m = shcl_migrate(text[k].p, text[k].n, "3.0-a37");
				took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
				if (!m.text) { fail("many lists of one", "migrate"); return 1; }
				free(m.text);
			}
			fine = took[0] < 3 * took[1];
		}
		if (!fine) fail("many lists of one", "over 3 times the CPU of the same lines with no scalar");
		free(text[0].p); free(text[1].p);
	}
	test_id("dgzjq", "many_folds_in_one_block_cost_what_plain_lines_do");
	{
		/* A fold costs the same however long the list it is in: 80,000 of them took many times what as many plain lines do, since each looked its place up in a list out of order and moved the rest down (2026122210391128). Same file in the Rust and Go runners, and Python counts the steps. */
		enum { FOLDS = 80000 };
		const char *key = "\t~~~\n\tq\n\t~~~\n", *body = "\t\t~~~\n\t\t~~~\n";
		SeqBuf text[2] = {{0}, {0}};
		for (int k = 0; k < 2; k++) {
			SeqBuf *t = &text[k];
			seq_puts(t, "p:\n"); seq_puts(t, key); seq_puts(t, "p:\n");
			for (size_t i = 0; i < 2 * FOLDS; i++) seq_line(t, "\ty", i, ": 1\n");
			seq_puts(t, "p(0):\n");
			for (size_t i = 0; i < FOLDS; i++) { seq_line(t, "\tn", i, ":\n"); seq_puts(t, body); }
			for (size_t i = 0; i < FOLDS; i++) seq_line(t, "\tn", i, ":\n");
			seq_puts(t, "p:\n"); seq_puts(t, key); seq_puts(t, "p(0):\n");
			for (size_t i = 0; i < FOLDS; i++) { seq_line(t, k ? "\tm" : "\tn", i, ":\n"); seq_puts(t, body); }
		}
		int fine = 0;
		for (int tries = 0; tries < 3 && !fine; tries++) {
			double took[2];
			for (int k = 0; k < 2; k++) {
				clock_t t0 = clock();
				shcl_doc *doc = shcl_parse(text[k].p, text[k].n);
				took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
				if (!doc) { fail("many folds", "parse"); return 1; }
				if (doc->nodes.data[doc->nodes.data[0].children.data[0]].children.len != (size_t)(k ? 5 : 3) * FOLDS) fail("many folds", "fields");
				shcl_free(doc);
			}
			fine = took[0] < 3 * took[1];
		}
		if (!fine) fail("many folds", "over 3 times the CPU of plain lines");
		free(text[0].p); free(text[1].p);
	}
	test_id("dgzqh", "fields_by_index_under_many_array_lines_cost_what_plain_ones_do");
	{
		/* An array line given a field by index costs the same however many lines joined a field before it: each one looked through all of those for its own (2026122215024774). A stacked list or the same bracket line again gives the field its value too, and in the control it's another value. Same files in the Rust and Go runners, and Python counts the steps. */
		enum { ARRAYS = 40000 };
		static const char *const seconds[2][2] = {{"\ta:\n\t\t- x\n", "\ta:\n\t\t- y\n"}, {"\ta: [x]\n", "\ta: [y]\n"}};
		SeqBuf text[2] = {{0}, {0}};
		for (int kind = 0; kind < 2; kind++) {
			for (int k = 0; k < 2; k++) {
				SeqBuf *t = &text[k];
				t->n = 0;
				for (size_t i = 0; i < ARRAYS; i++) { seq_line(t, "p", i, ":\n\ta: [x]\n"); seq_puts(t, seconds[kind][k]); }
				for (int i = 0; i < 2 * ARRAYS; i++) seq_puts(t, "z:\n");
				for (size_t i = 0; i < ARRAYS; i++) seq_line(t, "p", i, ".a(0).c: 1\n");
			}
			int fine = 0;
			for (int tries = 0; tries < 3 && !fine; tries++) {
				double took[2];
				for (int k = 0; k < 2; k++) {
					clock_t t0 = clock();
					shcl_doc *doc = shcl_parse(text[k].p, text[k].n);
					took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
					if (!doc) { fail("fields by index", "parse"); return 1; }
					size_t under = 0;
					for (size_t i = 0; i < shcl_diag_count(doc); i++) under += !strcmp(shcl_diag_code(doc, i), "E028");
					if (under != ARRAYS) fail("fields by index", "array lines");
					shcl_free(doc);
				}
				fine = took[0] < 3 * took[1];
			}
			if (!fine) fail("fields by index took over 3 times the CPU of the control", seconds[kind][0]);
		}
		free(text[0].p); free(text[1].p);
	}
	test_id("dgzxy", "repeats_of_a_commented_list_cost_what_other_lists_do");
	{
		/* A list repeated under one name with comments on its items and between them costs what as many lists of other names do: every repeat sorted all of the first one's comments again, so 80,000 took seconds here and minutes in Python (2026122215024809). The comments still come out in item order, from a load and from a set that makes 2 fields one. Same files in the Rust and Go runners, and Python counts the steps. */
		static const char *const rows[2][2] = {
			{"a:\n\t- x # 1\n\t# m1\n\t- y # 2\na:\n\t- x # 3\n\t# m2\n\t- y # 4\n", "a:\n\t- x  # 1  # 3\n\t# m1\n\t# m2\n\t- y  # 2  # 4\n"},
			{"p: q\n\ta:\n\t\t- x # 1\n\t\t# m1\n\t\t- y # 2\np: r\n\ta:\n\t\t- x # 3\n\t\t# m2\n\t\t- y # 4\n", "p: q\n\ta:\n\t\t- x  # 1  # 3\n\t\t# m1\n\t\t# m2\n\t\t- y  # 2  # 4\n"},
		};
		for (int k = 0; k < 2; k++) {
			shcl_doc *doc = shcl_parse(rows[k][0], strlen(rows[k][0]));
			if (!doc) { fail("repeats of a list", "parse"); return 1; }
			if (k && shcl_set_string(doc, "p(1)", 4, "q", 1) != SHCL_SET_OK) fail("repeats of a list", "set");
			shcl_str got = shcl_to_canonical(doc);
			if (got.n < strlen(rows[k][1]) || memcmp(got.p, rows[k][1], strlen(rows[k][1])) != 0) fail("repeats of a list out of item order", rows[k][0]);
			shcl_free(doc);
		}
		enum { REPEATS = 40000 };
		SeqBuf text[2] = {{0}, {0}};
		for (size_t i = 0; i < REPEATS; i++) { seq_puts(&text[0], "a:\n\t- x # c\n\t# m\n\t- y # d\n"); seq_line(&text[1], "a", i, ":\n\t- x # c\n\t# m\n\t- y # d\n"); }
		int fine = 0;
		for (int tries = 0; tries < 3 && !fine; tries++) {
			double took[2];
			for (int k = 0; k < 2; k++) {
				clock_t t0 = clock();
				shcl_doc *doc = shcl_parse(text[k].p, text[k].n);
				took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
				if (!doc) { fail("repeats of a list", "parse"); return 1; }
				if (doc->nodes.data[0].children.len != (size_t)(k ? REPEATS : 1)) fail("repeats of a list", "fields");
				shcl_free(doc);
			}
			fine = took[0] < 3 * took[1];
		}
		if (!fine) fail("repeats of a list", "over 3 times the CPU of other lists");
		free(text[0].p); free(text[1].p);
	}
	test_id("dh09f", "raw_blocks_with_no_field_cost_what_fields_do");
	{
		/* A raw block with no field over it leaves the comments above it waiting, and each such block looked through all of those for a kept field line, so 80,000 took 3 s (2026122300393384). Held to comments over fields. Same files in the Rust and Go runners, and Python counts the steps. */
		enum { BLOCKS = 80000 };
		SeqBuf text[2] = {{0}, {0}};
		for (size_t i = 0; i < BLOCKS; i++) { seq_puts(&text[0], "# c\n~~~\nx\n~~~\n"); seq_puts(&text[1], "# c\na: 1\n# c\n# c\n"); }
		int fine = 0;
		for (int tries = 0; tries < 3 && !fine; tries++) {
			double took[2];
			for (int k = 0; k < 2; k++) {
				clock_t t0 = clock();
				shcl_doc *doc = shcl_parse(text[k].p, text[k].n);
				took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
				if (!doc) { fail("raw blocks with no field", "parse"); return 1; }
				if (shcl_diag_count(doc) != (size_t)(k ? 0 : BLOCKS)) fail("raw blocks with no field", "diagnostics");
				shcl_free(doc);
			}
			fine = took[0] < 8 * took[1];
		}
		if (!fine) fail("raw blocks with no field", "over 8 times the CPU of fields");
		free(text[0].p); free(text[1].p);
	}
	test_id("dh02z", "lines_filed_one_by_one_in_a_long_block_cost_what_the_block_does");
	{
		/* A field repeated with a kept line before it, and a merge of lists with comments, looked for each line's place from the start of the parent's list, so 160,000 of either took 6 to 7 s (2026122219521686). Held to the same files without the lines. Same files in the Rust and Go runners, and Python counts the steps. */
		enum { LONG = 80000 };
		for (int merge = 0; merge < 2; merge++) {
			SeqBuf text[2] = {{0}, {0}};
			for (int k = 0; k < 2; k++)
				for (size_t i = 0; i < LONG; i++) {
					if (merge) seq_line(&text[k], "l", i, k ? ":\n\t- x\n" : ":\n\t- x # c\n");
					else { seq_puts(&text[k], k ? "a: 1\n" : "* x\na: 1\n"); seq_line(&text[k], "c", i, ": 1\n"); }
				}
			int fine = 0;
			double took[2] = {0, 0};
			for (int tries = 0; tries < 3 && !fine; tries++) {
				for (int k = 0; k < 2; k++) {
					shcl_doc *one = shcl_parse("zz: 1\n", 6);
					clock_t t0 = clock();
					shcl_doc *doc = shcl_parse(text[k].p, text[k].n);
					if (!doc || !one) { fail("lines filed one by one", "parse"); return 1; }
					if (merge) { t0 = clock(); shcl_merge(doc, one); }
					took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
					if (doc->nodes.data[0].children.len != LONG + 1) fail("lines filed one by one", "fields");
					shcl_free(doc); shcl_free(one);
				}
				fine = took[0] < (merge ? 6 : 5) * took[1];
			}
			if (!fine) { fail("lines filed one by one", merge ? "a merge took far over the control" : "a load took far over the control"); printf("  %.3f s, control %.3f\n", took[0], took[1]); }
			free(text[0].p); free(text[1].p);
		}
	}
	{
		/* The block, what's written N times and its control, the path, how many, how many times the control's CPU and memory it may take, and how many are left as a comment. */
		static const struct { const char *id, *name, *top, *line, *more, *plain, *path; size_t n, left; int times, room; } rows[] = {
			/* A wildcard remove that empties many blocks looked each one up from the start of its parent's list, and moved the lines the blocks before it had left again for each, in new memory, so 40,000 took 6 s and 8,000 took 2.2 GB (2026122220441168). Held to blocks that keep a field. Same files in the Rust and Go runners, and Python counts the steps. */
			{"dh030", "a_wildcard_remove_that_empties_blocks_costs_what_one_that_leaves_a_field_does", "", "p", ":\n\tb: 1\n", ":\n\tb: 1\n\tc: 1\n", "*.b", 160000, 0, 4, 3},
			{NULL, NULL, "", "p", ": [x]\n\tb: 1\n", ":\n\tb: 1\n\tc: 1\n", "*.b", 4000, 4000, 12, 20},
			{NULL, NULL, "q:\n", "\tp", ": [x]\n\t\tb: 1\n", ":\n\t\tb: 1\n\t\tc: 1\n", "*.*.b", 4000, 4000, 12, 20},
			/* Removing the last field under an array line put each raw body kept there in the middle of one list, in new memory, so 5,000 took 4 GB (2026122220441124). Held to comments in their place. Same files in the Rust and Go runners. */
			{"dh031", "raw_bodies_that_become_comments_cost_what_comments_do", "a: [x]\n\tb: 1\n", "", "\tb..c: ~~~\n\t\tz\n\t\t~~~\n", "\tb..c: 1\n\t\t# z\n\t\t# y\n", "a.b", 1500, 1500, 12, 4},
		};
		for (size_t r = 0; r < sizeof rows / sizeof *rows; r++) {
			if (rows[r].id) test_id(rows[r].id, rows[r].name);
			SeqBuf text[2] = {{0}, {0}};
			for (int k = 0; k < 2; k++) {
				seq_puts(&text[k], rows[r].top);
				for (size_t i = 0; i < rows[r].n; i++) {
					if (rows[r].line[0]) seq_line(&text[k], rows[r].line, i, k ? rows[r].plain : rows[r].more);
					else seq_puts(&text[k], k ? rows[r].plain : rows[r].more);
				}
			}
			int fine = 0;
			double took[2] = {0, 0};
			size_t bytes[2] = {0, 0};
			for (int tries = 0; tries < 3 && !fine; tries++) {
				for (int k = 0; k < 2; k++) {
					shcl_doc *doc = shcl_parse(text[k].p, text[k].n);
					if (!doc) { fail("blocks a remove empties", "parse"); return 1; }
					clock_t t0 = clock();
					if (!shcl_remove(doc, rows[r].path, strlen(rows[r].path))) fail("blocks a remove empties", rows[r].path);
					bytes[k] = doc_bytes(doc);
					shcl_str out = shcl_to_canonical(doc);
					took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
					size_t left = 0;
					for (size_t i = 0; i + 3 <= out.n; i++) left += !memcmp(out.p + i, rows[r].line[0] ? "# p" : "# z", 3);
					if (left != (k && rows[r].line[0] ? 0 : rows[r].left)) fail("blocks a remove empties: lines left", rows[r].more);
					shcl_free(doc);
				}
				/* A run too short to time is judged by its memory alone. */
				fine = took[0] < rows[r].times * took[1] || took[0] < 0.02;
			}
			if (!fine) { fail("a remove took far over the control's CPU", rows[r].more); printf("  %.3f s, control %.3f\n", took[0], took[1]); }
			if (bytes[0] > (size_t)rows[r].room * bytes[1]) { fail("a remove took far over the control's memory", rows[r].more); printf("  %zu bytes, control %zu\n", bytes[0], bytes[1]); }
			free(text[0].p); free(text[1].p);
		}
	}
	test_id("dh04x", "a_merge_of_2_long_runs_of_comments_costs_what_one_above_a_field_does");
	{
		/* A merge looked through all of the lower file's comments for each of the upper one's, at the top, the end and the top of a block, so 40,000 lines in each took 4 to 14 s (2026122219461340). Half the lines are in both files, and those are written once. Held to comments above a field, which a merge keeps all of. Same files in the Rust and Go runners, and Python counts the reads. */
		enum { RUN = 40000 };
		static const struct { const char *top, *line, *end; size_t left; } rows[] = {
			{"z: 1\n", "# c", "a:\n\tb: 1\n", 2 * RUN},
			{"", "# c", "\na: 1\n", RUN + RUN / 2},
			{"a: 1\n\n", "# c", "", RUN + RUN / 2},
			{"a:\n", "\t# c", "\n\tb: 1\n", RUN + RUN / 2},
		};
		double took[4] = {0, 0, 0, 0};
		int fine = 0;
		for (int tries = 0; tries < 3 && !fine; tries++) {
			fine = 1;
			for (size_t r = 0; r < 4; r++) {
				shcl_doc *docs[2];
				for (size_t k = 0; k < 2; k++) {
					SeqBuf text = {0};
					seq_puts(&text, rows[r].top);
					for (size_t i = 0; i < RUN; i++) seq_line(&text, rows[r].line, i + k * RUN / 2, "\n");
					seq_puts(&text, rows[r].end);
					docs[k] = shcl_parse(text.p, text.n);
					free(text.p);
					if (!docs[k]) { fail("a merge of comments", "parse"); return 1; }
				}
				clock_t t0 = clock();
				shcl_merge(docs[0], docs[1]);
				took[r] = (double)(clock() - t0) / CLOCKS_PER_SEC;
				shcl_str out = shcl_to_canonical(docs[0]);
				size_t left = 0;
				for (size_t i = 0; i + 3 <= out.n; i++) left += !memcmp(out.p + i, "# c", 3);
				if (left != rows[r].left) fail("a merge of comments: lines left", rows[r].top);
				shcl_free(docs[0]); shcl_free(docs[1]);
				fine = fine && took[r] < 12 * took[0] + 0.02;
			}
		}
		if (!fine) { fail("a merge of comments", "took far over the control's CPU"); printf("  %.3f %.3f %.3f s, control %.3f\n", took[1], took[2], took[3], took[0]); }
	}
	test_id("dh051", "the_info_block_on_a_file_of_old_stamps_costs_what_it_does_on_comments");
	{
		/* Adding the info block to a file with many old Format lines or stamps wrote the whole text out once for each, so 16,000 took 32 to 45 s, and taking them out of one list in Go took 21 s more (2026122220441202). The rows are a stamp above each field, stamps among comments at the end, and titles of old blocks there. Held to comments that aren't stamps. Same files in the Rust and Go runners, and Python counts the texts. */
		enum { STAMPS = 16000 };
		static const struct { const char *top, *line[2]; int fields; } rows[] = {
			{"", {"## SHCL format 2.0\na", "## SHCL formal 2.0\na"}, 1},
			{"", {"##    Format   3\na", "##    Formal   3\na"}, 1},
			{"a: 1\n\n", {"## SHCL format 2.0\n# c\n", "## SHCL formal 2.0\n# c\n"}, 0},
			{"a: 1\n\n", {"##    Format   3\n# c\n", "##    Formal   3\n# c\n"}, 0},
			{"a: 1\n\n", {"## This config file format is SHCL.\n", "## This config file is.\n"}, 0},
		};
		for (size_t r = 0; r < sizeof rows / sizeof *rows; r++) {
			SeqBuf text[2] = {{0}, {0}};
			for (int k = 0; k < 2; k++) {
				seq_puts(&text[k], rows[r].top);
				for (size_t i = 0; i < STAMPS; i++) {
					if (rows[r].fields) seq_line(&text[k], rows[r].line[k], i, ": 1\n");
					else seq_puts(&text[k], rows[r].line[k]);
				}
			}
			int fine = 0;
			double took[2] = {0, 0};
			for (int tries = 0; tries < 3 && !fine; tries++) {
				for (int k = 0; k < 2; k++) {
					shcl_doc *doc = shcl_parse(text[k].p, text[k].n);
					if (!doc) { fail("the info block on old stamps", "parse"); return 1; }
					clock_t t0 = clock();
					size_t gone = shcl_set_banner(doc, 1);
					took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
					if (gone != (size_t)(k ? 0 : STAMPS)) fail("the info block on old stamps: how many came off", rows[r].line[k]);
					shcl_free(doc);
				}
				fine = took[0] < 12 * took[1] + 0.02;
			}
			if (!fine) { fail("the info block took far over the control's CPU", rows[r].line[0]); printf("  %.3f s, control %.3f\n", took[0], took[1]); }
			free(text[0].p); free(text[1].p);
		}
	}
	test_id("dgzxz", "many_lists_of_one_name_cost_what_lists_of_many_names_do");
	{
		/* The stacked lists of one name were one long chain in a map, and adding each walked all of it, which C alone did, so 80,000 took 11 s (2026122215024841). */
		enum { LISTS = 40000 };
		SeqBuf text[2] = {{0}, {0}};
		for (size_t i = 0; i < LISTS; i++) { seq_line(&text[0], "a:\n\t- x", i, "\n"); seq_line(&text[1], "a", i, ":\n\t- x\n"); }
		int fine = 0;
		for (int tries = 0; tries < 3 && !fine; tries++) {
			double took[2];
			for (int k = 0; k < 2; k++) {
				clock_t t0 = clock();
				shcl_doc *doc = shcl_parse(text[k].p, text[k].n);
				took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
				if (!doc) { fail("many lists of one name", "parse"); return 1; }
				if (doc->nodes.data[0].children.len != LISTS) fail("many lists of one name", "fields");
				shcl_free(doc);
			}
			fine = took[0] < 3 * took[1];
		}
		if (!fine) fail("many lists of one name", "over 3 times the CPU of as many names");
		free(text[0].p); free(text[1].p);
	}
	test_id("dgzy3", "a_long_list_with_a_comment_on_each_item_writes_in_linear_time");
	{
		/* A list with a comment on every item is written in time linear in its length: each item looked through all of the comments for its own, so 60,000 took over a minute in Python (2026122218393554). Same files in the Rust and Go runners, and Python counts the steps. */
		enum { ITEMS = 40000 };
		SeqBuf text[2] = {{0}, {0}};
		for (int k = 0; k < 2; k++) {
			seq_puts(&text[k], "a:\n");
			for (size_t i = 0; i < ITEMS; i++) seq_line(&text[k], "\t- x", i, k ? "\n" : " # c\n");
		}
		int fine = 0;
		for (int tries = 0; tries < 3 && !fine; tries++) {
			double took[2];
			for (int k = 0; k < 2; k++) {
				shcl_doc *doc = shcl_parse(text[k].p, text[k].n);
				if (!doc) { fail("a long list", "parse"); return 1; }
				clock_t t0 = clock();
				shcl_str out = shcl_to_canonical(doc);
				took[k] = (double)(clock() - t0) / CLOCKS_PER_SEC;
				if (out.n < text[k].n) fail("a long list", "written short");
				shcl_free(doc);
			}
			fine = took[0] < 5 * took[1];
		}
		if (!fine) fail("a long list", "over 5 times the CPU of one with no comments");
		free(text[0].p); free(text[1].p);
	}
	test_id("dg5c3", "a_migrate_load_from_older_of_a_major_3_stamp_names_the_lines_and_its_save_refuses");
	{
		/* A load with migrate and a from before this major, of a file whose stamp names this major and that loads with an error, reads it as it is, where the upgrade with the same from takes it as that format. So each line that upgrade rewrites gets E031 and counts lost, and the save refuses with SHCL_SAVE_OLD_FORMAT, shcl_old_format_line naming the first, whatever the options. A clean file, which the upgrade leaves, gets none (2026120116172612). Same rows in every runner: text, from, and the lines given E031. */
		const char *at = "major 3 stamp from older";
		const struct { const char *text; const char *from; size_t lines[2]; } rows[] = {
			{"p: a, b\n## SHCL format 3.0\n", "2.0", {1, 0}},
			{"p: a, b\n##    Format   3\n", "2.0", {1, 0}},
			/* A pin's or 2.0's stamp is ignored since 2026120908123388, so the rows holding one are out. */
			// {"p: a, b\n## SHCL format 3.0-a37\n", "1.1", {1, 0}},
			// {"## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n", "2.0", {2, 3}},
			{"## SHCL format 3.0\np: a,b\nk[x].n: 1\n", "2.0", {2, 3}},
			// {"## SHCL format 3.0-a37\np: a,b\nk[x].n: 1\n", "2.0", {2, 3}},
			{"##    Format   3\np: a,b\nk[x].n: 1\n", "1.1", {2, 3}},
			// {"## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n", "1.1", {2, 3}},
			{"## SHCL format 3.0\np: a,b\nq: 1\n", "2.0", {0, 0}},
			// {"## SHCL format 3.0-9ef\np: a,b\n", "1.1", {0, 0}},
			// {"## SHCL format 2.0\np: a,b\nk[x].n: 1\n", "1.1", {0, 0}},
			{"p: a, b\n## SHCL format 3.0\n", "3.0", {0, 0}},
		};
		char fdir[256], f[320];
		up_dir(fdir, sizeof fdir, "stamp3from");
		snprintf(f, sizeof f, "%s/m.shcl", fdir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text;
			size_t want_n = rows[i].lines[1] ? 2 : rows[i].lines[0] ? 1 : 0;
			for (int keep = 0; keep < 2; keep++) {
				put_file(f, text);
				shcl_load_options opts = {0};
				opts.keep_lines = keep;
				opts.migrate = 1;
				opts.from = rows[i].from;
				shcl_file_status st;
				shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, &st);
				if (!doc) { fail(at, "load"); continue; }
				size_t named = 0;
				for (size_t k = 0; k < shcl_diag_count(doc); k++) {
					if (strcmp(shcl_diag_code(doc, k), "E031") != 0) continue;
					if (named >= 2 || shcl_diag_line(doc, k) != rows[i].lines[named] || shcl_diag_severity(doc, k) != SHCL_SEV_ERROR) fail(at, text);
					named++;
				}
				if (named != want_n) fail(at, text);
				int kept = 0;
				shcl_str t;
				if (!want_n) {
					shcl_save_options go = {0};
					go.keep_lines = keep; go.force = 1; go.lossy = 1;
					if (shcl_old_format_line(doc) || shcl_save_file_with(doc, f, go, &kept, NULL) != SHCL_SAVE_OK) fail(at, text);
					shcl_free(doc);
					continue;
				}
				if (st != SHCL_FILE_HAD_ERRORS || shcl_lost_count(doc) < want_n) fail(at, text);
				if (shcl_old_format_line(doc) != rows[i].lines[0]) fail(at, text);
				shcl_save_options how[3] = {{0}, {0}, {0}};
				how[1].keep_lines = 1;
				how[2].lossy = 1; how[2].force = 1;
				for (size_t k = 0; k < 3; k++)
					if (shcl_save_file_with(doc, f, how[k], &kept, NULL) != SHCL_SAVE_OLD_FORMAT) fail(at, text);
				if (shcl_to_text_keep_lines(doc, &t, &kept) != SHCL_SAVE_OLD_FORMAT || t.n) fail(at, text);
				if (!file_is(f, text)) fail(at, "a refused save wrote the file");
				shcl_free(doc);
				doc = shcl_load_file_opts(f, SHCL_STRICT, opts, NULL);
				if (!doc || !shcl_strict_failed(doc)) fail(at, "Strict load passed");
				shcl_free(doc);
			}
		}
		/* The upgrade the refusal names settles it, and the load reads the list the upgrade wrote. */
		put_file(f, "## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n");
		shcl_upgraded up;
		if (shcl_upgrade_file(f, "2.0", 0, &up, NULL, NULL) != SHCL_UPGRADE_OK) fail(at, "upgrade");
		shcl_upgraded_free(&up);
		shcl_load_options mo = {0};
		mo.migrate = 1;
		mo.from = "2.0";
		shcl_file_status st;
		shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, mo, &st);
		if (!doc || st != SHCL_FILE_CLEAN) fail(at, "load after upgrade");
		else {
			shcl_read_str_arr r = shcl_read_string_array(doc, "p", 1);
			if (r.n != 2 || r.values[0].n != 1 || r.values[0].p[0] != 'a' || r.values[1].p[0] != 'b') fail(at, "p after upgrade");
			if (shcl_save_file(doc, f, NULL) != SHCL_SAVE_OK) fail(at, "save after upgrade");
		}
		shcl_free(doc);
		dir_clear(fdir);
	}
	test_id("dg684", "a_migrate_load_with_a_pins_from_of_a_clean_file_stamped_3_0_reads_it_as_the_upgrade_leaves_it");
	{
		/* A load with migrate and a pin's from, of a clean file stamped this format whole, reads it as it is, since the upgrade with the same from leaves such a file, and its save and a second such load read the same. One that loads with an error, or a pin's stamp, both convert (2026120321351036). Same rows in every runner: text, from, path, and whether the upgrade leaves it. */
		const char *at = "pin from on a 3.0 stamp";
		const struct { const char *text; const char *from; const char *path; int left; } rows[] = {
			{"## SHCL format 3.0\np: a,b\n", "3.0-a37", "p", 1},
			{"## SHCL format 3.0\np: a,b\n", "3.0-f8e", "p", 1},
			{"d: \"C:\\\\ok\"\n## SHCL format 3.0\n", "3.0-1f8", "d", 1},
			{"t: \"a\\tb\"\n## SHCL format 3.0\n", "3.0-a37", "t", 1},
			{"## SHCL format 3.0\np: a,b\nq: x, y\n", "3.0-a37", "p", 0},
			{"## SHCL format 3.0-a37\np: a,b\n", "3.0-a37", "p", 0},
		};
		const int64_t mtime = 1796126400; /* 2026-12-01 12:00 */
		char fdir[256], f[320], want[64];
		up_dir(fdir, sizeof fdir, "pinfrom");
		snprintf(f, sizeof f, "%s/m.shcl", fdir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text, *path = rows[i].path;
			for (int keep = 0; keep < 2; keep++) {
				put_file(f, text);
				pin_mtime(f, mtime);
				shcl_upgraded up = shcl_upgrade_dated(text, strlen(text), &mtime, rows[i].from, 0);
				if (up.current != rows[i].left) fail(at, text);
				shcl_doc *d = shcl_parse(up.text ? up.text : text, up.text ? up.len : strlen(text));
				shcl_upgraded_free(&up);
				if (!d) { fail(at, "parse"); continue; }
				shcl_read_str r = shcl_read_string(d, path, strlen(path));
				size_t wn = r.value.n < sizeof want ? r.value.n : sizeof want - 1;
				memcpy(want, r.value.p, wn);
				want[wn] = 0;
				shcl_free(d);
				if (rows[i].left) {
					d = shcl_parse(text, strlen(text));
					if (d) r = shcl_read_string(d, path, strlen(path));
					if (!d || r.value.n != wn || memcmp(r.value.p, want, wn) != 0) fail(at, "upgrade read");
					shcl_free(d);
				}
				shcl_load_options opts = {0};
				opts.keep_lines = keep;
				opts.migrate = 1;
				opts.from = rows[i].from;
				shcl_file_status st;
				shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, &st);
				if (!doc) { fail(at, "load"); continue; }
				r = shcl_read_string(doc, path, strlen(path));
				if (st != SHCL_FILE_CLEAN || r.value.n != wn || memcmp(r.value.p, want, wn) != 0) fail(at, text);
				shcl_save_options go = {0};
				go.keep_lines = keep;
				int kept = 0;
				if (shcl_save_file_with(doc, f, go, &kept, NULL) != SHCL_SAVE_OK) fail(at, "save");
				shcl_free(doc);
				doc = shcl_load_file(f, NULL);
				r = doc ? shcl_read_string(doc, path, strlen(path)) : r;
				if (!doc || r.value.n != wn || memcmp(r.value.p, want, wn) != 0) fail(at, "plain load after save");
				shcl_free(doc);
				doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
				r = doc ? shcl_read_string(doc, path, strlen(path)) : r;
				if (!doc || r.value.n != wn || memcmp(r.value.p, want, wn) != 0) fail(at, "second load after save");
				shcl_free(doc);
			}
		}
		dir_clear(fdir);
	}
	test_id("dgab3", "a_whole_stamp_beats_a_major_alone_or_a_pin_of_its_format");
	{
		/* Of 2 lines naming one format, the one naming it whole decides, wherever it is: beta1's `Format 3` in an info block above a `## SHCL format 3.0` stamp doesn't make the file a pin's, so the upgrade leaves it at any mtime (2026120517484212). Same rows in every runner: text and what shcl_find_format gives. */
		const char *at = "a whole stamp beats a major alone or a pin";
#define WS_BLOCK "##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n##\n"
#define WS_BETA1 "##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##\n"
#define WS_BODY "t: \"a\\tb\"\nw: \"C:\\\\x\"\n"
		const struct { const char *text; const char *want; } rows[] = {
			{WS_BODY WS_BLOCK "## SHCL format 3.0\n", "3.0"},
			{WS_BODY WS_BETA1 "## SHCL format 3.0\n", "3.0"},
			{"## SHCL format 3.0\n" WS_BODY WS_BLOCK, "3.0"},
			{"## SHCL format 3.0-a37\n" WS_BODY "## SHCL format 3.0\n", "3.0"},
			/* A pin's or 2.0's stamp is ignored since 2026120908123388, so it no longer decides over beta1's block or another line. */
			// {WS_BLOCK WS_BODY "## SHCL format 3.0-1f8\n", "3.0-1f8"},
			// {"##    Format   3\n## SHCL format 3.0-a37\n" WS_BODY, "3.0-a37"},
			// {"##    Format   2\nx: 1\n## SHCL format 2.0\n", "2.0"},
		};
#undef WS_BLOCK
#undef WS_BETA1
#undef WS_BODY
		const int64_t mtimes[] = {1790294400, 1791072000, 1796428800};
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text;
			size_t tn = strlen(text);
			for (size_t k = 0; k <= sizeof mtimes / sizeof mtimes[0]; k++) {
				const int64_t *mtime = k ? &mtimes[k - 1] : NULL;
				const char *got = shcl_find_format(text, tn, mtime);
				if (!got || strcmp(got, rows[i].want) != 0) fail(at, text);
				if (strcmp(rows[i].want, "3.0") != 0) continue;
				shcl_upgraded up = shcl_upgrade_dated(text, tn, mtime, NULL, 0);
				if (!up.current || up.len != tn || memcmp(up.text, text, tn) != 0) fail(at, text);
				shcl_upgraded_free(&up);
			}
		}
	}
	test_id("dgay4", "a_whole_stamp_beats_another_spelling_of_its_format");
	{
		/* A stamp's number ranks as naming the format whole, or a pin, only spelled as it reads, so `3.00` or `03.0` beside a `3.0` stamp ranks as a major alone, and the order of a file's format lines never decides, but for 2 pins (2026120716044615). A newer format's name still wins either way. Same rows in every runner. */
		const char *at = "a whole stamp beats another spelling of it";
#define OW_BODY "t: \"a\\tb\"\np: \"C:\\\\x\"\n"
		const char *body = OW_BODY;
		const int64_t mtimes[] = {1790294400, 1791201600, 1796428800};
		const size_t nm = sizeof mtimes / sizeof mtimes[0];
		const char *odd[] = {"3.00", "03.0", "3.000", "0003.0", "03.00", "3.00-a37", "03.0-a37"};
		const char *heads[] = {SHCL_STAMP_HEAD, SHCL_FORMAT_LINE_HEAD};
		char text[256], x[256], y[256], vx[256], vy[256];
		for (size_t i = 0; i < sizeof odd / sizeof odd[0]; i++)
			for (size_t h = 0; h < 2; h++)
				for (int below = 0; below < 2; below++) {
					if (below) snprintf(text, sizeof text, "%s## SHCL format 3.0\n%s%s\n", body, heads[h], odd[i]);
					else snprintf(text, sizeof text, "%s%s%s\n## SHCL format 3.0\n", body, heads[h], odd[i]);
					size_t tn = strlen(text);
					for (size_t k = 0; k <= nm; k++) {
						const int64_t *mtime = k ? &mtimes[k - 1] : NULL;
						const char *got = shcl_find_format(text, tn, mtime);
						if (!got || strcmp(got, "3.0") != 0) fail(at, text);
						shcl_upgraded up = shcl_upgrade_dated(text, tn, mtime, NULL, 0);
						if (!up.current || up.len != tn || memcmp(up.text, text, tn) != 0) fail(at, text);
						shcl_upgraded_free(&up);
					}
				}
		const char *spell[] = {"3", "3.0", "3.00", "03.0", "0003.0", "3.0-a37", "03.0-a37", "3.00-a37", "3.0-1f8", "3.1", "03.1", "1", "1.00", "01.0", "1.1", "1.01", "2", "2.0", "02.0"};
		const size_t ns = sizeof spell / sizeof spell[0];
		for (size_t i = 0; i < ns; i++)
			for (size_t j = i + 1; j < ns; j++) {
				if (strcmp(spell[i], "3.0-a37") == 0 && strcmp(spell[j], "3.0-1f8") == 0) continue;
				snprintf(x, sizeof x, "## SHCL format %s\n%s## SHCL format %s\n", spell[i], body, spell[j]);
				snprintf(y, sizeof y, "## SHCL format %s\n%s## SHCL format %s\n", spell[j], body, spell[i]);
				for (size_t k = 0; k <= nm; k++) {
					const int64_t *mtime = k ? &mtimes[k - 1] : NULL;
					const char *fx = shcl_find_format(x, strlen(x), mtime), *fy = shcl_find_format(y, strlen(y), mtime);
					shcl_upgraded ux = shcl_upgrade_dated(x, strlen(x), mtime, NULL, 0), uy = shcl_upgrade_dated(y, strlen(y), mtime, NULL, 0);
					values_of(ux.text, ux.len, vx, sizeof vx);
					values_of(uy.text, uy.len, vy, sizeof vy);
					if ((fx == NULL) != (fy == NULL) || (fx && strcmp(fx, fy) != 0) || ux.current != uy.current || strcmp(vx, vy) != 0) fail(at, x);
					shcl_upgraded_free(&ux);
					shcl_upgraded_free(&uy);
				}
			}
		const char *newer[] = {OW_BODY "## SHCL format 3.1\n## SHCL format 3.0\n", OW_BODY "## SHCL format 3.0\n## SHCL format 3.1\n"};
		for (size_t i = 0; i < 2; i++) {
			size_t tn = strlen(newer[i]);
			shcl_doc *p = shcl_parse(newer[i], tn), *d = shcl_parse_keep_lines(newer[i], tn, SHCL_STANDARD);
			shcl_str t = {"x", 1};
			int kept = 1;
			if (shcl_find_format(newer[i], tn, NULL) || !shcl_newer_format(p)) fail(at, newer[i]);
			if (shcl_to_text_keep_lines(d, &t, &kept) != SHCL_SAVE_TOO_NEW) fail(at, newer[i]);
			shcl_free(p);
			shcl_free(d);
		}
		const char *loads[] = {OW_BODY "## SHCL format 3.00\n## SHCL format 3.0\n", OW_BODY "## SHCL format 3.0\n## SHCL format 3.00\n"};
#undef OW_BODY
		char fdir[256], f[320];
		up_dir(fdir, sizeof fdir, "oddstamp");
		snprintf(f, sizeof f, "%s/o.shcl", fdir);
		for (size_t i = 0; i < 2; i++) {
			put_file(f, loads[i]);
			pin_mtime(f, 1791201600);
			shcl_file_status pst, st;
			shcl_doc *plain = shcl_load_file(f, &pst);
			shcl_load_options opts = {0};
			opts.migrate = 1;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, &st);
			if (!plain || !doc) { fail(at, "load"); shcl_free(plain); shcl_free(doc); continue; }
			shcl_read_str t = shcl_read_string(plain, "t", 1);
			if (t.value.n != 4 || memcmp(t.value.p, "a\\tb", 4) != 0) fail(at, "plain t");
			const char *paths[] = {"t", "p"};
			for (size_t k = 0; k < 2; k++) {
				shcl_read_str a = shcl_read_string(plain, paths[k], 1), b = shcl_read_string(doc, paths[k], 1);
				if (a.value.n != b.value.n || (a.value.n && memcmp(a.value.p, b.value.p, a.value.n) != 0)) fail(at, loads[i]);
			}
			shcl_free(plain);
			shcl_free(doc);
		}
		dir_clear(fdir);
	}
	test_id("dgddt", "a_written_stamp_decides_and_any_other_is_ignored");
	{
		/* Only a stamp shcl has written decides a file's format: `## SHCL format 3.0`, `##    Format   3.0` and beta1's `##    Format   3`, or one naming a newer format. Any other stamp line, as an older format's, a pin's or another spelling, under either head and wherever it is, changes nothing the stamp read decides, beside each written stamp or none, at any mtime. Of written stamps the newest decides, and a newer format's beats them. With a written stamp the content never decides (2026120908123388). Same rows in every runner. */
		const char *at = "a written stamp decides";
#define WR_BODY "l: a, b\nq: a,b\n"
		const int64_t mt[] = {1787227200, 1791201600, 1796428800};
		static const char *const ignored[] = {"2.0", "1.1", "1.0", "2", "1", "2.1", "0", "3.0-a37", "3.0-1f8", "3.0-zzz", "1.1-zzz", "3.00", "03.0"};
		static const char *const bases[][2] = {{"", ""}, {"", "## SHCL format 3.0\n"}, {"##    Format   3\n", ""}, {"##    Format   3.0\n", ""}};
		const char *heads[2] = {SHCL_STAMP_HEAD, SHCL_FORMAT_LINE_HEAD};
		char text[256], control[256];
		size_t cases = 0;
		for (size_t b = 0; b < 4; b++) {
			for (size_t o = 0; o < sizeof ignored / sizeof ignored[0]; o++) {
				for (size_t h = 0; h < 2; h++) {
					for (int first = 1; first >= 0; first--) {
						if (first) {
							snprintf(text, sizeof text, "%s%s\n%s" WR_BODY "%s", heads[h], ignored[o], bases[b][0], bases[b][1]);
							snprintf(control, sizeof control, "# c\n%s" WR_BODY "%s", bases[b][0], bases[b][1]);
						} else {
							snprintf(text, sizeof text, "%s" WR_BODY "%s%s\n%s", bases[b][0], heads[h], ignored[o], bases[b][1]);
							snprintf(control, sizeof control, "%s" WR_BODY "# c\n%s", bases[b][0], bases[b][1]);
						}
						size_t tn = strlen(text), wn = strlen(control);
						shcl_read_i64 x = shcl_read_format_version(text, tn), y = shcl_read_format_version(control, wn);
						if (x.status != y.status || x.value != y.value) fail(at, text);
						for (size_t k = 0; k <= 3; k++) {
							const int64_t *m = k ? &mt[k - 1] : NULL;
							cases++;
							const char *f1 = shcl_find_format(text, tn, m), *f2 = shcl_find_format(control, wn, m);
							if ((f1 != f2) && (!f1 || !f2 || strcmp(f1, f2) != 0)) fail(at, text);
							if (shcl_unconverted_line(text, tn, m) != shcl_unconverted_line(control, wn, m)) fail(at, text);
							shcl_upgraded u1 = shcl_upgrade_dated(text, tn, m, NULL, 0), u2 = shcl_upgrade_dated(control, wn, m, NULL, 0);
							int same = u1.current == u2.current && u1.errors_left_n == u2.errors_left_n;
							for (size_t e = 0; same && e < u1.errors_left_n; e++) same = u1.errors_left[e] == u2.errors_left[e];
							if (!same) fail(at, text);
							shcl_upgraded_free(&u1);
							shcl_upgraded_free(&u2);
						}
					}
				}
			}
		}
		if (cases != 832) fail(at, "case count");
		/* 2 ignored lines read as none at all (2026120819370936). */
		const char *both = "## SHCL format 1.1-zzz\n" WR_BODY "## SHCL format 2.1\n", *none = "# c\n" WR_BODY "# c\n";
		if (shcl_read_format_version(both, strlen(both)).status != SHCL_NOT_FOUND) fail(at, both);
		for (size_t k = 0; k <= 3; k++) {
			const int64_t *m = k ? &mt[k - 1] : NULL;
			const char *f1 = shcl_find_format(both, strlen(both), m), *f2 = shcl_find_format(none, strlen(none), m);
			if (shcl_unconverted_line(both, strlen(both), m) != shcl_unconverted_line(none, strlen(none), m) || (f1 != f2 && (!f1 || !f2 || strcmp(f1, f2) != 0))) fail(at, both);
		}
		/* The newest written stamp decides, then the first; a newer format's beats them. The C read gives the major, so the line is told by a restamped save. */
		static const struct { const char *text; int64_t major; const char *raw; } nw[] = {
			{"##    Format   3\n" WR_BODY "## SHCL format 3.0\n", 3, "3.0"},
			{"## SHCL format 3.0\n" WR_BODY "##    Format   3\n", 3, "3.0"},
			{"##    Format   3.0\n" WR_BODY "## SHCL format 3.0\n", 3, "3.0"},
			{"##    Format   3\n" WR_BODY "##    Format   3\n", 3, "3"},
			{"## SHCL format 3.0\n" WR_BODY "## SHCL format 3.1\n", 3, "3.1"},
			{"## SHCL format 5.4\n" WR_BODY "##    Format   3.0\n", 5, "5.4"},
			{"##    Format   4\n" WR_BODY "## SHCL format 5.4-x9\n", 5, "5.4-x9"},
			{"## SHCL format 2.0\n" WR_BODY "## SHCL format 4\n", 4, "4"},
		};
		const char *beta1 = "##    Format   3\n" WR_BODY;
		for (size_t i = 0; i < sizeof nw / sizeof nw[0]; i++) {
			const char *t = nw[i].text;
			size_t tn = strlen(t);
			shcl_read_i64 st = shcl_read_format_version(t, tn);
			if (st.status != SHCL_GOOD || st.value != nw[i].major) fail(at, t);
			int newer = nw[i].raw[0] != '3' || strcmp(nw[i].raw, "3.1") == 0;
			shcl_doc *d = shcl_parse(t, tn);
			if (shcl_newer_format(d) != newer) fail(at, t);
			shcl_free(d);
			for (size_t k = 0; k <= 3; k++) {
				const int64_t *m = k ? &mt[k - 1] : NULL;
				const char *got = shcl_find_format(t, tn, m);
				const char *want = newer ? NULL : strcmp(nw[i].raw, "3.0") == 0 ? "3.0" : shcl_find_format(beta1, strlen(beta1), m);
				if (got != want && (!got || !want || strcmp(got, want) != 0)) fail(at, t);
			}
		}
		/* With a written stamp, content another format reads is still this format's, with its errors. */
		const char *ct = "a: 1, 2\nb: \"x\\ty\"\n" WR_BODY "## SHCL format 3.0\n";
		for (size_t k = 0; k <= 3; k++) {
			const int64_t *m = k ? &mt[k - 1] : NULL;
			const char *got = shcl_find_format(ct, strlen(ct), m);
			shcl_upgraded u = shcl_upgrade_dated(ct, strlen(ct), m, NULL, 0);
			if (!got || strcmp(got, "3.0") != 0 || shcl_unconverted_line(ct, strlen(ct), m) != 0 || !u.current) fail(at, ct);
			shcl_upgraded_free(&u);
		}
#undef WR_BODY
	}
	/* codeql[cpp/commented-out-code] a test commented out with its reason below, since old tests aren't deleted */
	// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. a_written_stamp_decides_and_any_other_is_ignored pins the rule.
	// test_id("dgbzm", "a_major_3_stamp_naming_no_format_never_outranks_a_real_one");
	// {
	// 	/* A pin no row has, as `3.0-zzz`, names no format, so beside a real `2.0`, `1.1` or `3.0-a37` stamp it ranks below it in either order, across majors too, and a plain save refuses as older. Alone it still counts (2026120814031676). Same rows in every runner. */
	// 	const char *at = "a major 3 stamp naming no format never outranks a real one";
	// 	const int64_t recent = 1796428800;
	// 	const char *reals[] = {"2.0", "1.1", "3.0-a37"}, *odds[] = {"3.0-zzz", "3.0-a99", "3.0-1"};
	// 	char text[256];
	// 	for (size_t i = 0; i < 3; i++) {
	// 		for (size_t j = 0; j < 3; j++) {
	// 			for (int real_first = 1; real_first >= 0; real_first--) {
	// 				snprintf(text, sizeof text, "## SHCL format %s\nl: a, b\nq: a,b\n## SHCL format %s\n", real_first ? reals[i] : odds[j], real_first ? odds[j] : reals[i]);
	// 				size_t tn = strlen(text);
	// 				shcl_read_i64 st = shcl_read_format_version(text, tn);
	// 				if (st.status != SHCL_GOOD || st.value != reals[i][0] - '0') fail(at, text);
	// 				const char *got = shcl_find_format(text, tn, &recent);
	// 				if (!got || strcmp(got, reals[i]) != 0) fail(at, text);
	// 				if (shcl_unconverted_line(text, tn, &recent) != 2) fail(at, text);
	// 			}
	// 		}
	// 	}
	// 	snprintf(text, sizeof text, "l: a, b\nq: a,b\n## SHCL format 3.0-zzz\n");
	// 	if (shcl_unconverted_line(text, strlen(text), &recent) != 0) fail(at, text);
	// }
	// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. a_written_stamp_decides_and_any_other_is_ignored pins the rule.
	// test_id("dgc86", "a_pin_suffixed_stamp_naming_no_format_is_a_no_op_beside_a_real_one");
	// {
	// 	/* The stamp ranking class as a property: a line with a pin suffix that isn't spelled exactly as a row's name, as `3.00-zzz`, `03.0-a37` or `1.0-1`, names no format, so beside a real stamp, in either order and under either head, it changes nothing the stamp read decides: the real line is read, and shcl_find_format and shcl_unconverted_line give what they give with a comment there. Alone it still reads (2026120818280604). Same generated rows in every runner. */
	// 	const char *at = "a pin suffixed stamp naming no format is a no-op beside a real one";
	// 	const int64_t recent = 1796428800;
	// 	const char *ms[] = {"1", "2", "3"}, *minors[] = {"0", "00", "1"}, *pins[] = {"zzz", "a99", "1", "a37", "1f8", "231"};
	// 	const char *reals[] = {"2.0", "1.1", "1.0", "2", "3.0-a37", "3.0", "3"};
	// 	char odds[108][16], text[256], control[256];
	// 	size_t n_odds = 0, i = 0;
	// 	for (size_t m = 0; m < 3; m++) {
	// 		for (int zero = 0; zero < 2; zero++) {
	// 			for (size_t mi = 0; mi < 3; mi++) {
	// 				for (size_t pn = 0; pn < 6; pn++) {
	// 					char odd[16];
	// 					snprintf(odd, sizeof odd, "%s%s.%s-%s", zero ? "0" : "", ms[m], minors[mi], pins[pn]);
	// 					int row = 0;
	// 					for (size_t k = 0; k < SHCL_FORMAT_NAME_COUNT; k++) row = row || strcmp(shcl_format_names[k][0], odd) == 0;
	// 					if ((m == 2 && mi == 2) || row) continue;
	// 					memcpy(odds[n_odds++], odd, sizeof odd);
	// 				}
	// 			}
	// 		}
	// 	}
	// 	if (n_odds != 93) fail(at, "odd spellings");
	// 	for (size_t k = 0; k < n_odds; k++) {
	// 		snprintf(text, sizeof text, "l: a, b\nq: a,b\n## SHCL format %.15s\n", odds[k]);
	// 		shcl_read_i64 lone = shcl_read_format_version(text, strlen(text));
	// 		if (lone.status != SHCL_GOOD || lone.value != odds[k][odds[k][0] == '0' ? 1 : 0] - '0') fail(at, text);
	// 		for (size_t r = 0; r < 7; r++) {
	// 			for (int real_first = 1; real_first >= 0; real_first--) {
	// 				const char *head = i % 2 == 0 ? SHCL_STAMP_HEAD : SHCL_FORMAT_LINE_HEAD;
	// 				const int64_t *mtime = i % 3 == 0 ? NULL : &recent;
	// 				i++;
	// 				if (real_first) {
	// 					snprintf(text, sizeof text, "## SHCL format %s\nl: a, b\nq: a,b\n%s%.15s\n", reals[r], head, odds[k]);
	// 					snprintf(control, sizeof control, "## SHCL format %s\nl: a, b\nq: a,b\n# c\n", reals[r]);
	// 				} else {
	// 					snprintf(text, sizeof text, "%s%.15s\nl: a, b\nq: a,b\n## SHCL format %s\n", head, odds[k], reals[r]);
	// 					snprintf(control, sizeof control, "# c\nl: a, b\nq: a,b\n## SHCL format %s\n", reals[r]);
	// 				}
	// 				size_t tn = strlen(text), ctn = strlen(control);
	// 				shcl_read_i64 st = shcl_read_format_version(text, tn);
	// 				if (st.status != SHCL_GOOD || st.value != reals[r][0] - '0') fail(at, text);
	// 				const char *got = shcl_find_format(text, tn, mtime), *want = shcl_find_format(control, ctn, mtime);
	// 				if ((got == NULL) != (want == NULL) || (got && strcmp(got, want) != 0)) fail(at, text);
	// 				if (shcl_unconverted_line(text, tn, mtime) != shcl_unconverted_line(control, ctn, mtime)) fail(at, text);
	// 			}
	// 		}
	// 	}
	// 	if (i != 1302) fail(at, "case count");
	// }
	// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. a_written_stamp_decides_and_any_other_is_ignored pins the rule.
	// test_id("dgbn1", "a_stamp_naming_no_format_never_outranks_a_real_one");
	// {
	// 	/* A stamp line naming no format shcl has, as `2.1` beside `2.0` or `1.10` beside `1.0`, ranks below one that names a format, in either order, so the real stamp decides and a plain save of the file refuses as older. Alone it's still no stamp, and a newer format's name still wins (2026120723083867). Same rows in every runner. */
	// 	const char *at = "a stamp naming no format never outranks a real one";
// #define NS_BODY "l: a, b\nq: a,b\n"
	// 	const int64_t recent = 1796428800;
	// 	const struct { const char *real; const char *head; const char *odd; const char *want; } rows[] = {
	// 		{"2.0", SHCL_STAMP_HEAD, "2.1", "2.0"},
	// 		{"2.0", SHCL_STAMP_HEAD, "2.01", "2.0"},
	// 		{"2.0", SHCL_STAMP_HEAD, "2.5", "2.0"},
	// 		{"2.0", SHCL_STAMP_HEAD, "02.1", "2.0"},
	// 		{"2.0", SHCL_FORMAT_LINE_HEAD, "2.1", "2.0"},
	// 		{"2", SHCL_STAMP_HEAD, "2.1", "2.0"},
	// 		{"1.1", SHCL_STAMP_HEAD, "1.2", "1.1"},
	// 		{"1.1", SHCL_FORMAT_LINE_HEAD, "1.2", "1.1"},
	// 		{"1.0", SHCL_STAMP_HEAD, "1.10", "1.0"},
	// 		{"1.1", SHCL_STAMP_HEAD, "2.1", "1.1"},
	// 	};
	// 	char text[256], control[256], vu[256], vw[256];
	// 	for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
	// 		snprintf(control, sizeof control, "## SHCL format %s\n" NS_BODY, rows[i].real);
	// 		for (int real_first = 1; real_first >= 0; real_first--) {
	// 			if (real_first) snprintf(text, sizeof text, "## SHCL format %s\n" NS_BODY "%s%s\n", rows[i].real, rows[i].head, rows[i].odd);
	// 			else snprintf(text, sizeof text, "%s%s\n" NS_BODY "## SHCL format %s\n", rows[i].head, rows[i].odd, rows[i].real);
	// 			size_t tn = strlen(text);
	// 			shcl_read_i64 st = shcl_read_format_version(text, tn);
	// 			if (st.status != SHCL_GOOD || st.value != rows[i].real[0] - '0') fail(at, text);
	// 			for (int k = 0; k < 2; k++) {
	// 				const char *got = shcl_find_format(text, tn, k ? &recent : NULL);
	// 				if (!got || strcmp(got, rows[i].want) != 0) fail(at, text);
	// 			}
	// 			if (shcl_unconverted_line(text, tn, &recent) != 2) fail(at, text);
	// 			shcl_upgraded up = shcl_upgrade_dated(text, tn, &recent, NULL, 0), was = shcl_upgrade_dated(control, strlen(control), &recent, NULL, 0);
	// 			values_of(up.text, up.len, vu, sizeof vu);
	// 			values_of(was.text, was.len, vw, sizeof vw);
	// 			if (up.current || strcmp(vu, vw) != 0) fail(at, text);
	// 			shcl_upgraded_free(&up);
	// 			shcl_upgraded_free(&was);
	// 		}
	// 	}
	// 	const char *alone[] = {"2.1", "1.2", "1.10"};
	// 	for (size_t i = 0; i < 3; i++) {
	// 		snprintf(text, sizeof text, NS_BODY "## SHCL format %s\n", alone[i]);
	// 		if (shcl_unconverted_line(text, strlen(text), &recent) != 0) fail(at, text);
	// 	}
	// 	const char *newer[] = {"## SHCL format 2.0\n" NS_BODY "## SHCL format 3.1\n", "## SHCL format 3.1\n" NS_BODY "## SHCL format 2.0\n"};
	// 	for (size_t i = 0; i < 2; i++) {
	// 		shcl_read_i64 st = shcl_read_format_version(newer[i], strlen(newer[i]));
	// 		if (st.value != 3 || shcl_find_format(newer[i], strlen(newer[i]), NULL)) fail(at, newer[i]);
	// 	}
	// 	const char *saved = "## SHCL format 2.0\n" NS_BODY "## SHCL format 2.1\n";
// #undef NS_BODY
	// 	char fdir[256], f[320];
	// 	up_dir(fdir, sizeof fdir, "nostamp");
	// 	snprintf(f, sizeof f, "%s/n.shcl", fdir);
	// 	put_file(f, saved);
	// 	pin_mtime(f, recent);
	// 	shcl_file_status fst;
	// 	shcl_doc *doc = shcl_load_file(f, &fst);
	// 	if (!doc) fail(at, "load");
	// 	else {
	// 		if (shcl_old_format_line(doc) != 2 || shcl_save_file(doc, f, NULL) != SHCL_SAVE_OLD_FORMAT) fail(at, saved);
	// 		if (!file_is(f, saved)) fail(at, "a refused save wrote the file");
	// 		shcl_free(doc);
	// 	}
	// 	dir_clear(fdir);
	// }
	test_id("dg6kg", "a_pins_from_leaves_a_file_stamped_newer_as_it_is");
	{
		/* A pin's from leaves a file whose stamp names a newer format as it is, in shcl_migrate and in a load with migrate, as the upgrade with that from does, so the load reads as a plain load, H006 included (2026120414400080, 2026120414123149). Same rows in every runner: text, from and path. */
		const char *at = "pin from on a newer stamp";
		const struct { const char *text; const char *from; const char *path; } rows[] = {
			{"x: a, b\nt: \"a\\tb\"\n## SHCL format 4.0\n", "3.0-1f8", "x"},
			{"x: a, b\nt: \"a\\tb\"\n## SHCL format 4.0\n", "3.0-a37", "t"},
			{"x: a, b\nt: \"a\\tb\"\n## SHCL format 3.1\n", "3", "x"},
			{"x: a, b\nt: \"a\\tb\"\n##    Format   4\n", "3.0-30d", "t"},
			{"## SHCL format 4\nx: a, b\n", "3.0-a37", "x"},
			{"## SHCL format 3.1\nx: a,b\n", "3.0-f8e", "x"},
			{"## SHCL format 3.0\np: a,b\n## SHCL format 4.0\n", "3.0-b10", "p"},
			{"##    Format   4\np: a,b\n", "3.0-a37", "p"},
		};
		char fdir[256], f[320], want[512] = "", got[512] = "";
		up_dir(fdir, sizeof fdir, "newerpin");
		snprintf(f, sizeof f, "%s/n.shcl", fdir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text, *from = rows[i].from, *path = rows[i].path;
			size_t tn = strlen(text);
			for (int un = 0; un < 2; un++) {
				shcl_migration m = un ? shcl_migrate_unstamped(text, tn, from) : shcl_migrate(text, tn, from);
				if (!m.current || m.len != tn || memcmp(m.text, text, tn) != 0) fail(at, text);
				free(m.text);
			}
			shcl_upgraded up = shcl_upgrade_dated(text, tn, NULL, from, 0);
			if (!up.current) fail(at, "upgrade not current");
			shcl_upgraded_free(&up);
			put_file(f, text);
			shcl_file_status pst;
			shcl_doc *plain = shcl_load_file(f, &pst);
			if (!plain) { fail(at, "plain load"); continue; }
			/* The diagnostics as line and code, then the read's status and value, so a load reads as the plain one when the 2 strings match. */
			shcl_doc *docs[2] = {plain, NULL};
			char *outs[2] = {want, got};
			int h006 = 0;
			for (size_t k = 0; k < shcl_diag_count(plain); k++) h006 |= strcmp(shcl_diag_code(plain, k), "H006") == 0;
			if (!h006) fail(at, "plain load has no H006");
			for (int keep = 0; keep < 2; keep++) {
				shcl_load_options opts = {0};
				opts.keep_lines = keep;
				opts.migrate = 1;
				opts.from = from;
				shcl_file_status st;
				shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, &st);
				if (!doc) { fail(at, "load"); continue; }
				docs[1] = doc;
				for (int w = 0; w < 2; w++) {
					size_t n = 0;
					for (size_t k = 0; k < shcl_diag_count(docs[w]) && n < 400; k++) n += (size_t)snprintf(outs[w] + n, 512 - n, "%zu %s; ", shcl_diag_line(docs[w], k), shcl_diag_code(docs[w], k));
					shcl_read_str r = shcl_read_string(docs[w], path, strlen(path));
					snprintf(outs[w] + n, 512 - n, "%d %.*s", (int)r.status, (int)(r.value.n < 64 ? r.value.n : 64), r.value.p ? r.value.p : "");
				}
				if (st != pst || strcmp(want, got) != 0) fail(at, text);
				shcl_free(doc);
			}
			shcl_free(plain);
		}
		dir_clear(fdir);
	}
	test_id("dg6mm", "a_raw_body_line_like_a_format_line_that_the_conversion_changes_refuses_the_save");
	{
		/* A raw body line that starts like a Format line or stamp is a value no save rewrites, so where the conversion changes it, shcl_unconverted_line names it and the save refuses, as for any other line. After a load with migrate and a from before this major, of a file stamped this major, it gets E031 and the save refuses. Only the line shcl_read_format_version finds is skipped as the stamp (2026120415341996). Same rows in every runner: text, mtime, from (empty for a plain load), and the line named. */
		const char *at = "raw body line like a stamp";
		const int64_t nov20 = 1795176000; /* 2026-11-20 12:00 */
		const struct { const char *text; int64_t mtime; const char *from; size_t line; } rows[] = {
			/* A plain load's rows were stamped 2.0, which is ignored since 2026120908123388, so at a recent mtime nothing is older. */
			// {"## SHCL format 2.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", nov20, "", 3},
			// {"## SHCL format 2.0\nr: ~~~\n\t## SHCL format 2.0 is the old one\n~~~\n\t~~~\nx: 1\n", nov20, "", 3},
			// {"## SHCL format 2.0\nr: ~~~\n\t# Format 2\n~~~\n\t~~~\nx: 1\n", nov20, "", 3},
			{"## SHCL format 3.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", nov20, "2.0", 3},
			{"## SHCL format 3.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", nov20, "1.0", 3},
		};
		char fdir[256], f[320];
		up_dir(fdir, sizeof fdir, "rawstamp");
		snprintf(f, sizeof f, "%s/m.shcl", fdir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text;
			put_file(f, text);
			pin_mtime(f, rows[i].mtime);
			shcl_load_options opts = {0};
			opts.migrate = rows[i].from[0] != '\0';
			opts.from = rows[i].from[0] ? rows[i].from : NULL;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			if (!doc) { fail(at, "load"); continue; }
			if (!opts.migrate) {
				if (shcl_unconverted_line(text, strlen(text), &rows[i].mtime) != rows[i].line) fail(at, text);
			} else {
				size_t first = 0;
				for (size_t k = 0; k < shcl_diag_count(doc) && !first; k++)
					if (strcmp(shcl_diag_code(doc, k), "E031") == 0) first = shcl_diag_line(doc, k);
				if (first != rows[i].line) fail(at, text);
			}
			if (shcl_old_format_line(doc) != rows[i].line) fail(at, text);
			if (shcl_save_file(doc, f, NULL) != SHCL_SAVE_OLD_FORMAT) fail(at, text);
			if (!file_is(f, text)) fail(at, "a refused save wrote the file");
			shcl_free(doc);
		}
		dir_clear(fdir);
	}
	test_id("dg4h5", "a_save_of_an_older_format_file_refuses_and_names_the_line");
	{
		/* A save of a document loaded from a file found to be an older format, one the upgrade without from would convert, refuses with SHCL_SAVE_OLD_FORMAT and shcl_old_format_line names the line, rather than putting this format's stamp over lines it never converted. So does shcl_to_text_keep_lines, and no save option overrides it. After a load with migrate, only a line the upgrade with the same from names does. A file the upgrade leaves, or only restamps, saves as before, and so does a parse (2026120215010501). Same rows in every runner: text, mtime, the load (0 plain, 1 keep_lines, 2 migrate, 3 migrate and keep_lines), and the line named, 0 for none. */
		const char *at = "old format save";
		const int64_t v20 = 1787227200; /* 2026-08-20 12:00 */
		const int64_t a37 = 1791201600; /* 2026-10-05 12:00 */
		const int64_t e9ef = 1792497600; /* 2026-10-20 12:00 */
		const int64_t a65 = 1793534400; /* 2026-11-01 12:00 */
		const int64_t dec1 = 1796126400; /* 2026-12-01 12:00 */
		#define IDX "srv:\n\t- web\nsrv(0).tls: on\nb: 1\n"
		const struct { const char *text; int64_t mtime; int load; size_t line; } rows[] = {
			/* The rows stamped 2.0 or with a pin are out: such a stamp is ignored since 2026120908123388. */
			// {"## SHCL format 2.0\na: x, y\nb: 1\n", dec1, 0, 2},
			// {"## SHCL format 2.0\na: x, y\nb: 1\n", dec1, 1, 2},
			{"a: x, y\nb: 1\n", v20, 0, 1},
			// {"## SHCL format 3.0-a37\na: x, y\nb: 1\n", dec1, 1, 2},
			// {"## SHCL format 2.0\np: a,b\nq: x, y\n", dec1, 0, 2},
			// {"##    Format   2\nb: 1\na: x, y\n", dec1, 1, 3},
			{"b: 1\na: \"x\\ty\"\n", a37, 0, 2},
			{IDX, e9ef, 0, 3},
			{IDX, e9ef, 2, 3},
			{IDX, e9ef, 3, 3},
			{IDX, a65, 1, 0},
			// {"## SHCL format 2.0\np: a\nb: 1\n", dec1, 1, 0},
			{"p: a\nb: 1\n", v20, 0, 0},
			{"a: x, y\nb: 1\n## SHCL format 3.0\n", v20, 1, 0},
			{"a: x, y\nb: 1\n", dec1, 0, 0},
			{"##    Format   3\nsrv:\n\t- web\nsrv(0).tls: on\nb: 1\n", dec1, 0, 0},
			{"##    Format   3\nsrv:\n\t- web\nsrv(0).tls: on\nb: 1\n", e9ef, 1, 4},
			{"a: x, y\nb: 1\n", v20, 2, 0},
			{"a: x, y\nb: 1\n", v20, 3, 0},
			// {"## SHCL format 2.0\np: a,b\nb: 1\n", dec1, 3, 0},
		};
		#undef IDX
		char fdir[256], f[320];
		up_dir(fdir, sizeof fdir, "oldsave");
		snprintf(f, sizeof f, "%s/f.shcl", fdir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			const char *text = rows[i].text;
			size_t line = rows[i].line;
			if (rows[i].load < 2 && shcl_unconverted_line(text, strlen(text), &rows[i].mtime) != line) fail(at, text);
			put_file(f, text);
			pin_mtime(f, rows[i].mtime);
			shcl_load_options opts = {0};
			opts.keep_lines = rows[i].load % 2;
			opts.migrate = rows[i].load >= 2;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			if (!doc) { fail(at, "load"); continue; }
			if (shcl_set_int(doc, "b", 1, 2) != SHCL_SET_OK) fail(at, text);
			if (shcl_old_format_line(doc) != line) fail(at, text);
			shcl_str t;
			int kept = 0;
			if (!line) {
				if (shcl_to_text_keep_lines(doc, &t, &kept) != SHCL_SAVE_OK) fail(at, text);
				if (shcl_save_file_keep_lines(doc, f, &kept, NULL) != SHCL_SAVE_OK) fail(at, text);
				size_t n = 0; shcl_file_status st;
				char *got = shcl_read_file(f, 0, &n, &st);
				if (!got || n < 4 || !memchr(got, '2', n)) fail(at, "the save didn't write the edit");
				free(got);
				shcl_free(doc);
				continue;
			}
			if (shcl_to_text_keep_lines(doc, &t, &kept) != SHCL_SAVE_OLD_FORMAT || t.n) fail(at, text);
			shcl_save_options how[4] = {{0}, {0}, {0}, {0}};
			how[1].keep_lines = 1;
			how[2].lossy = 1; how[2].force = 1;
			how[3].banner = 1;
			for (size_t k = 0; k < 4; k++)
				if (shcl_save_file_with(doc, f, how[k], &kept, NULL) != SHCL_SAVE_OLD_FORMAT) fail(at, text);
			shcl_set_banner(doc, 0);
			if (shcl_save_file(doc, f, NULL) != SHCL_SAVE_OLD_FORMAT) fail(at, text);
			if (!file_is(f, text)) fail(at, "a refused save wrote the file");
			shcl_free(doc);
			/* The text holds no file, so its save is the caller's. */
			shcl_doc *pd = shcl_parse_keep_lines(text, strlen(text), SHCL_LOOSE);
			if (!pd || shcl_old_format_line(pd) || shcl_to_text_keep_lines(pd, &t, &kept) != SHCL_SAVE_OK) fail(at, "a parse refused");
			shcl_free(pd);
		}
		/* The upgrade the message names converts it, and the save then goes. Dated, since a 2.0 stamp is ignored (2026120908123388). */
		put_file(f, "a: x, y\nb: 1\n");
		pin_mtime(f, v20);
		shcl_upgraded up;
		if (shcl_upgrade_file(f, NULL, 0, &up, NULL, NULL) != SHCL_UPGRADE_OK) fail(at, "upgrade");
		shcl_upgraded_free(&up);
		shcl_doc *doc = shcl_load_file_keep_lines(f, SHCL_STANDARD, NULL);
		int kept = 0;
		if (!doc || shcl_set_int(doc, "b", 1, 2) != SHCL_SET_OK || shcl_save_file_keep_lines(doc, f, &kept, NULL) != SHCL_SAVE_OK || !kept) fail(at, "save after upgrade");
		if (!file_is(f, "a: [x, y]\nb: 2\n## SHCL format 3.0\n")) fail(at, "text after upgrade");
		shcl_free(doc);
		dir_clear(fdir);
	}
	test_id("dgq7d", "a_merge_of_an_older_format_layer_refuses_its_save");
	{
		/* A merged document has its layers' lines, so a save of it refuses as the save of a layer found to be an older format would, and shcl_old_format_line names that layer's line, rather than putting this format's stamp over them. So does shcl_to_text_keep_lines, a parse merged with such a layer, and a merge of the merged document. The document's own line comes first. A layer loaded with migrate saves as before unless its upgrade still names a line, and one this format reads saves as before (2026121611320932). Same rows in every runner: base text and mtime, layer text and mtime, whether the layer loads with migrate, the line the merged save names, 0 for none, and the line the layer alone names. */
		const char *at = "merge of an old format layer";
		const int64_t v20 = 1787227200; /* 2026-08-20 12:00 */
		const int64_t dec1 = 1796126400; /* 2026-12-01 12:00 */
		#define BASE "z: 1\n## SHCL format 3.0\n"
		#define OLD "a: x, y\nq: 2\n"
		const struct { const char *btext; int64_t bmtime; const char *otext; int64_t omtime; int migrate; size_t line, lline; } rows[] = {
			{BASE, dec1, OLD, v20, 0, 1, 1},
			{BASE, dec1, "q: 2\na: x, y\n", v20, 0, 2, 2},
			{"b: 1\na: x, y\n", v20, OLD, v20, 0, 2, 1},
			{BASE, dec1, OLD, v20, 1, 0, 0},
			{BASE, dec1, OLD, dec1, 0, 0, 0},
			{BASE, dec1, "srv:\n\t- web\nsrv(0).tls: on\nb: 1\n", 1792497600, 1, 3, 3},
		};
		#undef BASE
		#undef OLD
		char fdir[256], f[320], g[320], fresh[320];
		up_dir(fdir, sizeof fdir, "mergeold");
		snprintf(f, sizeof f, "%s/base.shcl", fdir);
		snprintf(g, sizeof g, "%s/over.shcl", fdir);
		snprintf(fresh, sizeof fresh, "%s/fresh.shcl", fdir);
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			size_t line = rows[i].line;
			put_file(f, rows[i].btext);
			pin_mtime(f, rows[i].bmtime);
			put_file(g, rows[i].otext);
			pin_mtime(g, rows[i].omtime);
			remove(fresh);
			shcl_load_options opts = {0};
			opts.migrate = rows[i].migrate;
			shcl_doc *doc = shcl_load_file(f, NULL);
			shcl_doc *over = shcl_load_file_opts(g, SHCL_STANDARD, opts, NULL);
			shcl_doc *parsed = shcl_parse("", 0);
			shcl_doc *twice = shcl_parse("", 0);
			if (!doc || !over || !parsed || !twice) { fail(at, "load"); shcl_free(doc); shcl_free(over); shcl_free(parsed); shcl_free(twice); continue; }
			shcl_merge(doc, over);
			shcl_merge(parsed, over);
			shcl_merge(twice, doc);
			if (shcl_old_format_line(doc) != line || shcl_old_format_line(parsed) != rows[i].lline || shcl_old_format_line(twice) != line) fail(at, rows[i].otext);
			shcl_str t;
			int kept = 0;
			if (!line) {
				if (shcl_to_text_keep_lines(doc, &t, &kept) != SHCL_SAVE_OK) fail(at, rows[i].otext);
				if (shcl_save_file(doc, f, NULL) != SHCL_SAVE_OK) fail(at, rows[i].otext);
				if (shcl_save_file(parsed, fresh, NULL) != SHCL_SAVE_OK) fail(at, rows[i].otext);
			} else {
				if (shcl_to_text_keep_lines(doc, &t, &kept) != SHCL_SAVE_OLD_FORMAT || t.n) fail(at, rows[i].otext);
				if (shcl_save_file(doc, f, NULL) != SHCL_SAVE_OLD_FORMAT) fail(at, rows[i].otext);
				if (!file_is(f, rows[i].btext)) fail(at, "a refused save wrote the file");
				if (shcl_save_file(parsed, fresh, NULL) != SHCL_SAVE_OLD_FORMAT || shcl_save_file(twice, fresh, NULL) != SHCL_SAVE_OLD_FORMAT) fail(at, rows[i].otext);
				struct stat sb;
				if (stat(fresh, &sb) == 0) fail(at, "a refused save made the file");
			}
			shcl_free(doc); shcl_free(over); shcl_free(parsed); shcl_free(twice);
		}
		dir_clear(fdir);
	}
	test_id("dg2b5", "upgrade_refuses_a_field_an_index_or_an_item_held");
	{
		/* A field the old formats bound through an index selector after a `*` or `-` list, or indented under the item, is E001 now and binds nothing, at the top level or under a parent. In a file found to be older than 3.0-9ef the upgrade writes nothing and names the line, as with from, and a load with migrate counts it lost (2026120110525687). The same in a file found to be 3.0-9ef, which kept such a field with an E001, but not in one from 3.0-a65 on (2026120118015517). Same rows in every runner. */
		const int64_t v10 = 1784548800; /* 2026-07-20 12:00 */
		const int64_t v20 = 1787227200; /* 2026-08-20 12:00 */
		const int64_t a37 = 1791201600; /* 2026-10-05 12:00 */
		const int64_t e9ef = 1792497600; /* 2026-10-20 12:00 */
		const int64_t a65 = 1793534400; /* 2026-11-01 12:00 */
		#define IDX "srv:\n\t- web\nsrv(0).tls: on\n"
		#define UNDER "x:\n\t* a\n\t\tc: 1\n\t\td: 2\n"
		const UpNamesRow rows[] = {
			{"srv:\n\t* web\nsrv[0].tls: on\n", v20, NULL, {3}},
			{"srv:\n\t- web\nsrv[0].tls: on\n", v20, NULL, {3}},
			{"x:\n\t* a\nx[0].c: 1\n", a37, NULL, {3}},
			{"a:\n\tsrv:\n\t\t* web\n\tsrv[0].tls: on\n", v20, NULL, {4}},
			{"srv:\n\t* web\nsrv[0].tls: on\n", v20, "2.0", {3}},
			{UNDER, v20, NULL, {3, 4}},
			{UNDER, v10, NULL, {3, 4}},
			{UNDER, a37, NULL, {3, 4}},
			{"x:\n\t- a\n\t\tc: 1\n\t\td: 2\n", v20, NULL, {3, 4}},
			{"x:\n\t- a\n\t\tc: 1\n\t\t\td: 2\n", v20, NULL, {3}},
			{UNDER, v20, "2.0", {3, 4}},
			{"x:\n\t- a\n\t\tc: 1\n", e9ef, NULL, {3}},
			{"x:\n\t* a\ny.c: 1\n", v20, NULL, {0}},
			{IDX, e9ef, NULL, {3}},
			{IDX, e9ef, "3.0-9ef", {3}},
			{IDX, a65, "3.0-9ef", {3}},
			{"x:\n\t- a\n\tc: 1\n\td: 2\n", e9ef, NULL, {3, 4}},
			{IDX, a65, NULL, {0}},
			{IDX, a65, "3.0-a65", {0}},
			{"x:\n\t- a\ny: 1\n", e9ef, NULL, {0}},
		};
		#undef UNDER
		#undef IDX
		up_names("field an index or an item held", "held", rows, sizeof rows / sizeof rows[0]);
	}
	test_id("dg2b9", "upgrade_refuses_a_fold_onto_a_selector_line");
	{
		/* A value selector that makes the instance a scalar folds into, as `servers[web].port: 80` beside `* web`, holds the leaf's value on its line, not the instance's. The fold leaves it, and the upgrade writes nothing and names the line, with from or without, and a load with migrate counts it lost. A dotted line whose last name is the scalar still folds (2026120111534761). Same rows in every runner. */
		const char *at = "fold onto a selector line";
		const int64_t v20 = 1787227200; /* 2026-08-20 12:00 */
		const int64_t a37 = 1791201600; /* 2026-10-05 12:00 */
		const int64_t dec1 = 1796126400; /* 2026-12-01 12:00 */
		#define SEL "servers:\n\t* web\nservers[web].port: 80\n"
		const UpNamesRow rows[] = {
			{SEL, dec1, NULL, {3}},
			{SEL, a37, NULL, {3}},
			{SEL, dec1, "2.0", {3}},
			{SEL, v20, NULL, {3}},
			{"servers:\n\t* web\nservers(web).port: 80\n", a37, "3.0-a37", {3}},
			{"servers:\n\t* web\nservers[web].port: 80\nservers[web].host: h\n", a37, NULL, {3}},
			{"x:\n\t* a\nx[a].c.d: 7\n", a37, NULL, {3}},
			{"p:\n\tx:\n\t\t* a\np.x[a].c: 7\n", a37, NULL, {4}},
		};
		#undef SEL
		up_names(at, "foldsel", rows, sizeof rows / sizeof rows[0]);
		const char *dotted = "p.x: a\np:\n\tx:\n\t\t* a\n";
		shcl_upgraded up = shcl_upgrade(dotted, strlen(dotted), "2.0", 0);
		if (up.errors_left_n || !up.text || strncmp(up.text, "p.x: [a]\n", 9) != 0) fail(at, "dotted fold");
		shcl_upgraded_free(&up);
	}
	test_id("dfjbk", "upgrade_from_1x_or_2x_keeps_a_raw_body_and_an_open_quote_as_read");
	/* 1.0 to 2.0 took the indent shared by a raw body's lines off each line,
	   where now only the closing fence's comes off. 1.x blanked a line of
	   blanks, and 2.0 took off what such a line shares with that indent. They
	   closed a block on a fence run with any White_Space at its edges, and a
	   quote in a piece that never closes kept the rest of the line in the
	   piece. The step out of each writes the text it read (2026112008173348,
	   2026112008173388). Same rows in every runner. */
	{
		const char *text = "r:\n\t```\n\t  line1\n\t   \n\n\t \n\t  line2\n\t```\nu: ~~~\n\t  x\n\t~~~\xe2\x80\xa8\no: don't, stop\n";
		const char *tail = "\tline2\n\t```\nu: ~~~\n\tx\n\t~~~\no: \"don't, stop\"\n";
		const struct { const char *from, *blanks; } rows[] = {{"1.0", "\n\n\n"}, {"1.1", "\n\n\n"}, {"2.0", "\t \n\n\n"}};
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			char want[256];
			snprintf(want, sizeof want, "r:\n\t```\n\tline1\n%s%s" SHCL_STAMP_LINE "\n", rows[i].blanks, tail);
			shcl_upgraded up = shcl_upgrade(text, strlen(text), rows[i].from, 0);
			if (!up_is(&up, want) || up.lost != 0 || up.ambiguous != 0) {
				fprintf(stderr, "from %s: lost %zu ambiguous %zu\n%s\n", rows[i].from, up.lost, up.ambiguous, up.text ? up.text : "no text");
				fail("upgrade_raw_body", rows[i].from);
			}
			shcl_upgraded_free(&up);
		}
		/* shcl_migrate's own read keeps a body as typed, as the 2.x builds
		   after 2.0 read it. */
		const char *typed = "r:\n\t```\n\t  line1\n\t   \n\n\t \n\t  line2\n";
		shcl_migration mm = shcl_migrate(text, strlen(text), NULL);
		if (mm.len < strlen(typed) || memcmp(mm.text, typed, strlen(typed)) != 0) fail("upgrade_raw_body", mm.text);
		free(mm.text);
	}
	test_id("dfjnf", "migrate_counts_a_raw_body_2x_read_otherwise");
	/* Without from or a Format line, a raw body that 1.0, 1.1 or 2.0 read
	   otherwise, with its shared indent taken off or closed on a fence run
	   with a Unicode blank at its edge, reads two ways, since the 2.x builds
	   after 2.0 read it as these rules do. It stays as typed, counts as
	   ambiguous, and the file is unfinished. A body every format read alike,
	   as 2.0's fmt wrote it, doesn't count, and from still rewrites it
	   (2026112013244228). Same rows in every runner. */
	{
		const char *indented = "q: ~~~sql\n  SELECT 1\n    FROM t\n~~~\nport: 80\n";
		const char *flush = "q: ~~~sql\nSELECT 1\n  FROM t\n~~~\nport: 80\n";
		/* Each comes back as typed, and only one that counts nothing is
		   stamped. */
		const struct { const char *text; size_t ambiguous; } rows[] = {
			{indented, 1},
			{"a:\n\t```\n\t\tx\n\t```\nb: ~~~\n y\n~~~\n", 2},
			{"u: ~~~\n\tx\n~~~\xe2\x80\xa8\nport: 80\n", 1},
			{flush, 0},
		};
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			char stamped[256];
			snprintf(stamped, sizeof stamped, "%s%s", rows[i].text, rows[i].ambiguous ? "" : "##    Format   3.0\n");
			for (int bare = 0; bare < 2; bare++) {
				const char *t = rows[i].text;
				shcl_migration m = bare ? shcl_migrate_unstamped(t, strlen(t), NULL) : shcl_migrate(t, strlen(t), NULL);
				const char *want = bare ? t : stamped;
				if (!m.text || m.len != strlen(want) || memcmp(m.text, want, m.len) != 0 || m.ambiguous != rows[i].ambiguous
					|| m.unfinished != (rows[i].ambiguous != 0) || m.lost != 0) {
					fprintf(stderr, "ambiguous %zu unfinished %d lost %zu\n%s\n", m.ambiguous, m.unfinished, m.lost, m.text ? m.text : "no text");
					fail("migrate_raw_body_2x", t);
				}
				free(m.text);
			}
		}
		shcl_migration m = shcl_migrate(indented, strlen(indented), "2.0");
		if (!m.text || m.ambiguous != 0 || m.unfinished || strncmp(m.text, flush, strlen(flush)) != 0) fail("migrate_raw_body_2x", "from 2.0");
		free(m.text);
	}
	test_id("dfjd1", "upgrade_from_1x_to_a37_folds_a_scalar_with_a_list_of_it");
	/* 1.0 to 3.0-a37 keyed an instance by its strings alone, so `k: x` and a
	   stacked list of `x` alone were one instance. The step out of each
	   writes such a scalar as an array of one, and one with lines under it is
	   E028 and counts as lost (2026112008173368). Same rows in every runner. */
	{
		const char *text = "d: x\nd: x # c\nd:\n\t* x\nb:\n\t* \"y,z\"\nb: \"y,z\"\nc: x\nc:\n\t* y\n";
		const char *want = "d: [x]\nd: [x] # c\nd:\n\t- x\nb:\n\t- \"y,z\"\nb: [\"y,z\"]\nc: x\nc:\n\t- y\n" SHCL_STAMP_LINE "\n";
		const char *froms[] = {"1.0", "1.1", "2.0", "3.0-1f8", "3.0-a37"};
		for (size_t i = 0; i < sizeof froms / sizeof froms[0]; i++) {
			shcl_upgraded up = shcl_upgrade(text, strlen(text), froms[i], 0);
			if (!up_is(&up, want) || up.lost != 0 || up.ambiguous != 0) {
				fprintf(stderr, "from %s: lost %zu ambiguous %zu\n%s\n", froms[i], up.lost, up.ambiguous, up.text ? up.text : "no text");
				fail("upgrade_fold_scalar", froms[i]);
			}
			shcl_doc *fd = up.text ? shcl_parse(up.text, strlen(up.text)) : NULL;
			if (!fd || shcl_count(fd, "d", 1) != 1 || shcl_count(fd, "b", 1) != 1 || shcl_count(fd, "c", 1) != 2) fail("upgrade_fold_scalar counts", froms[i]);
			shcl_free(fd);
			shcl_upgraded_free(&up);
		}
		const char *kids = "p: a\n\tq: y\np:\n\t* a\n";
		shcl_migration mk = shcl_migrate(kids, strlen(kids), "1.1");
		if (mk.lost != 1 || strncmp(mk.text, "p: [a]\n", 7) != 0) fail("upgrade_fold_scalar lines under it", mk.text);
		free(mk.text);
		/* shcl_migrate's own read of a file that may be 3.0 leaves it. */
		const char *may = "d: x\nd:\n\t- x\n";
		shcl_migration mm = shcl_migrate(may, strlen(may), NULL);
		if (strncmp(mm.text, "d: x\n", 5) != 0) fail("upgrade_fold_scalar migrate", mm.text);
		free(mm.text);
	}
	test_id("dfhjf", "migrate_reads_from_as_upgrade_does");
	/* shcl_migrate reads a caller's from as shcl_upgrade does, with no mtime,
	   and takes that format's step. A format whose steps rewrite nothing
	   leaves the text alone, and a name no format has is refused, as dfkst
	   checks.
	   A pin's rewrite names this format whole, so a second run with the same
	   pin leaves it alone (2026111919213927). Same table in every runner. */
	{
		#define MK "\xe2\x97\x89"
		const char *sq = "b: 'C:\\temp'\n";
		const char *sq_made = "b: \"C:" MK "TAB" MK "emp\"\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n";
		const char *tab = "a: \"x\\ty\"\n";
		const char *tab_made = "a: \"x" MK "TAB" MK "y\"\n##    Format   3.0\n";
		/* The text, from, and the text shcl_migrate gives, which is the input
		   when it's current. */
		const struct { const char *text, *from, *want; } rows[] = {
			{sq, "2.0", sq_made},
			{sq, "1", sq_made},
			{sq, "3.0", sq},
			{sq, "3.0-9ef", sq},
			{tab, "3.0-a37", tab_made},
			{tab, "3.0-231", tab_made},
			{tab_made, "3.0-a37", tab_made},
			{sq_made, "2.0", sq_made},
		};
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			shcl_migration mm = shcl_migrate(rows[i].text, strlen(rows[i].text), rows[i].from);
			int want_current = rows[i].want == rows[i].text;
			if (mm.current != want_current || mm.len != strlen(rows[i].want) || memcmp(mm.text, rows[i].want, mm.len) != 0) fail("migrate_from", mm.text);
			free(mm.text);
		}
		shcl_migration bare = shcl_migrate_unstamped(tab, strlen(tab), "3.0-a37");
		if (strcmp(bare.text, "a: \"x" MK "TAB" MK "y\"\n") != 0) fail("migrate_from", bare.text);
		free(bare.text);
		#undef MK
	}
	test_id("dfj8f", "migrate_says_when_it_could_not_finish");
	/* shcl_migrate says when the migration couldn't finish, so a program that
	   writes the version line itself after shcl_migrate_unstamped can leave it
	   off: a raw block that never closes, or ambiguous pieces, which is when
	   shcl_migrate leaves its own off (2026111014552300). Same rows in every
	   runner. */
	{
		const char *open = "notes: ```\nnever closed\n";
		const char *closed = "notes: ```\nclosed\n```\n";
		const char *sq = "b: 'C:\\temp'\n";
		/* The text, from, and whether the migration finishes. */
		const struct { const char *text, *from; int finishes; } rows[] = {
			{open, "2.0", 0},
			{open, NULL, 0},
			{"p: a,b\n", NULL, 0},
			{closed, "2.0", 1},
			{closed, NULL, 1},
			{sq, "2.0", 1},
			{sq, "3.0", 1},
		};
		for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
			size_t n = strlen(rows[i].text);
			shcl_migration bare = shcl_migrate_unstamped(rows[i].text, n, rows[i].from);
			shcl_migration full = shcl_migrate(rows[i].text, n, rows[i].from);
			if (bare.unfinished != !rows[i].finishes || full.unfinished != !rows[i].finishes) fail("migrate_unfinished", rows[i].text);
			if (contains(full.text, full.len, SHCL_FORMAT_LINE_HEAD) != (rows[i].finishes && !full.current)) fail("migrate_unfinished", full.text);
			free(bare.text);
			free(full.text);
		}
	}
	test_id("dfhhv", "a_caller_names_the_format_with_from");
	{
		/* from names the format, read as a stamp naming it would be, in place
		   of the file's own stamp and what shcl_find_format reads off it, in
		   shcl_upgrade and the load. A name no format has is refused, as dfkst
		   checks. A file stamped this format
		   whole is what a told upgrade writes, so a second run leaves it alone
		   (2026111918111481). Same rows in every runner. */
		#define MK "\xe2\x97\x89"
		const char *at = "from";
		const int64_t oct10 = 1791590400; /* 2026-10-10, to 3.0-a37 */
		const int64_t nov10 = 1794268800; /* 2026-11-10, every format */
		/* An escape to 2.0, and text from 3.0-1f8 on. */
		const char *sq = "b: 'C:\\temp'\n";
		const char *sq_made = "b: \"C:" MK "TAB" MK "emp\"\n" SHCL_STAMP_LINE "\n";
		/* An escape to 3.0-a37, and text from 3.0-9ef on. */
		const char *tab = "a: \"x\\ty\"\n";
		const char *tab_made = "a: \"x" MK "TAB" MK "y\"\n" SHCL_STAMP_LINE "\n";
		const char *pinned = "a: \"x\\ty\"\n## SHCL format 3.0-9ef\n";
		/* The text, the mtime, from, and the text shcl_upgrade gives, which
		   is the input when it's current. */
		const struct { const char *text; int64_t mtime; const char *from, *want; } cases[] = {
			{sq, nov10, NULL, sq},
			{sq, nov10, "2.0", sq_made},
			{sq, nov10, "1", sq_made},
			{sq, nov10, "3.0-a37", sq},
			{tab, nov10, NULL, tab},
			{tab, nov10, "3.0-a37", tab_made},
			{tab, nov10, "3.0-231", tab_made},
			{tab, nov10, "3.0-9ef", tab},
			{tab, oct10, NULL, tab_made},
			{tab, oct10, "3.0", tab},
			{pinned, nov10, NULL, pinned},
			{pinned, nov10, "3.0-a37", tab_made},
			{tab_made, nov10, "3.0-a37", tab_made},
		};
		for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
			shcl_upgraded up = shcl_upgrade_dated(cases[i].text, strlen(cases[i].text), &cases[i].mtime, cases[i].from, 0);
			if (up.current != (strcmp(cases[i].want, cases[i].text) == 0) || !up_is(&up, cases[i].want)) {
				fprintf(stderr, "%s at %lld, from %s: %s\n", cases[i].text, (long long)cases[i].mtime, cases[i].from ? cases[i].from : "none", up.text ? up.text : "no text");
				fail(at, "upgrade");
			}
			shcl_upgraded_free(&up);
		}
		shcl_upgraded twice = shcl_upgrade_dated(tab_made, strlen(tab_made), &nov10, "2.0", 0);
		if (!twice.current) fail(at, "made text with from 2.0");
		shcl_upgraded_free(&twice);
		char sq_kept[64];
		snprintf(sq_kept, sizeof sq_kept, "%s" SHCL_STAMP_LINE "\n", sq);
		const struct { const char *from, *want; } loads[] = {
			{NULL, sq_kept},
			{"2.0", sq_made},
			{"3.0-a37", sq_kept},
			{"1.2", sq_kept},
			{"4", sq_kept},
		};
		char fdir[256], f[320];
		up_dir(fdir, sizeof fdir, "from");
		snprintf(f, sizeof f, "%s/f.shcl", fdir);
		for (size_t i = 0; i < sizeof loads / sizeof loads[0]; i++) {
			put_file(f, sq);
			pin_mtime(f, nov10);
			shcl_load_options opts = {0};
			opts.keep_lines = opts.migrate = 1;
			opts.from = loads[i].from;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			int k = 0;
			shcl_str kt = text_kept(doc, &k);
			if (kt.n != strlen(loads[i].want) || memcmp(kt.p, loads[i].want, kt.n) != 0) {
				fprintf(stderr, "load, from %s: %.*s\n", loads[i].from ? loads[i].from : "none", (int)kt.n, kt.p);
				fail(at, "load");
			}
			shcl_free(doc);
		}
		dir_clear(fdir);
		#undef MK
	}
	test_id("dfkst", "a_from_that_names_no_format_is_refused");
	{
		/* from takes a name in shcl_format_names or the major of one alone, as
		   shcl_known_format says. Any other name converts nothing, and each
		   call says so: bad_from from the text calls, SHCL_UPGRADE_BAD_FROM
		   from shcl_upgrade_file, which writes nothing, and an E030 at line 0
		   from a load with migrate, which reads the file as it is
		   (2026112108444603). Same rows in every runner. */
		const char *at = "bad_from";
		for (size_t i = 0; i < SHCL_FORMAT_NAME_COUNT; i++) {
			char major[16];
			snprintf(major, sizeof major, "%.*s", (int)strcspn(shcl_format_names[i][0], "."), shcl_format_names[i][0]);
			if (!shcl_known_format(shcl_format_names[i][0]) || !shcl_known_format(shcl_format_names[i][1]) || !shcl_known_format(major)) fail(at, shcl_format_names[i][0]);
		}
		if (shcl_known_format(NULL)) fail(at, "NULL");
		const char *text = "p: a,b\nq: \"C:\\new\"\n";
		size_t n = strlen(text);
		shcl_upgraded good = shcl_upgrade(text, n, "2.0", 0);
		if (good.bad_from || good.current || up_is(&good, text)) fail(at, "upgrade from 2.0");
		shcl_upgraded_free(&good);
		shcl_migration two = shcl_migrate(text, n, "2");
		if (two.bad_from) fail(at, "migrate from 2");
		free(two.text);
		char fdir[256], f[320];
		up_dir(fdir, sizeof fdir, "badfrom");
		snprintf(f, sizeof f, "%s/f.shcl", fdir);
		put_file(f, text);
		/* Not "", which is no from in Go. */
		static const char *const bad_names[] = {"1.2", "2.0.0", "v2.0", "02", "3.1", "4", "3.0-zzz", " 2.0", "2.0\n"};
		const int64_t nov10 = 1794268800;
		for (size_t i = 0; i < sizeof bad_names / sizeof bad_names[0]; i++) {
			const char *name = bad_names[i];
			if (shcl_known_format(name)) fail(at, name);
			shcl_upgraded up = shcl_upgrade_dated(text, n, &nov10, name, 1);
			if (!up_is(&up, text) || up.current || !up.bad_from || up.ambiguous || up.lost || up.diagnostics || up.errors_left_n) fail(at, name);
			shcl_upgraded_free(&up);
			shcl_upgraded plain_up = shcl_upgrade(text, n, name, 0);
			if (!plain_up.bad_from) fail(at, name);
			shcl_upgraded_free(&plain_up);
			shcl_migration ms[2];
			ms[0] = shcl_migrate(text, n, name);
			ms[1] = shcl_migrate_unstamped(text, n, name);
			for (int k = 0; k < 2; k++) {
				if (ms[k].len != n || memcmp(ms[k].text, text, n) != 0 || ms[k].current || !ms[k].bad_from || !ms[k].unfinished || ms[k].ambiguous || ms[k].lost) fail(at, name);
				free(ms[k].text);
			}
			shcl_upgraded out;
			char *msg = NULL;
			shcl_upgrade_error e = shcl_upgrade_file(f, name, 0, &out, &msg, NULL);
			if (e != SHCL_UPGRADE_BAD_FROM || !msg || !strstr(msg, f)) fail(at, msg ? msg : name);
			free(msg);
			shcl_upgraded_free(&out);
			if (!file_is(f, text) || dir_entries(fdir) != 1) fail(at, "upgrade_file wrote");
			shcl_load_options opts = {0};
			opts.migrate = 1;
			opts.from = name;
			shcl_file_status st = SHCL_FILE_CLEAN;
			shcl_doc *doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, &st);
			shcl_doc *plain = shcl_load_file(f, NULL);
			size_t nd = shcl_diag_count(doc), np = shcl_diag_count(plain);
			if (nd != np + 1 || shcl_diag_line(doc, 0) != 0 || shcl_diag_severity(doc, 0) != SHCL_SEV_ERROR || strcmp(shcl_diag_code(doc, 0), "E030") != 0) fail(at, "load");
			for (size_t k = 0; k + 1 < nd && k < np; k++)
				if (shcl_diag_line(doc, k + 1) != shcl_diag_line(plain, k) || strcmp(shcl_diag_code(doc, k + 1), shcl_diag_code(plain, k)) != 0) fail(at, "load diagnostics");
			shcl_str a = shcl_to_canonical(doc), b = shcl_to_canonical(plain);
			if (st != SHCL_FILE_HAD_ERRORS || a.n != b.n || memcmp(a.p, b.p, a.n) != 0) fail(at, "load text");
			shcl_free(doc);
			shcl_free(plain);
			doc = shcl_load_file_opts(f, SHCL_STRICT, opts, NULL);
			if (!shcl_strict_failed(doc)) fail(at, "strict load");
			shcl_free(doc);
			opts.migrate = 0;
			doc = shcl_load_file_opts(f, SHCL_STANDARD, opts, NULL);
			for (size_t k = 0; k < shcl_diag_count(doc); k++)
				if (strcmp(shcl_diag_code(doc, k), "E030") == 0) fail(at, "load without migrate");
			shcl_free(doc);
		}
		dir_clear(fdir);
	}
	/* Every text a save writes names this format: a stamp is rewritten where
	   it is, with its own head, and a text with none gets one as its last
	   line. A newer format's stamp stays, and so does a kept text that ends
	   in a raw block left open, which has nowhere to put one. A merge leaves
	   a layer's stamp out and keeps the base's last. Same fixture in every
	   runner. */
	test_id("dfe65", "a_save_names_this_format");
	{
		static const struct { const char *text, *canonical, *kept; } sc[] = {
			{"", "" SHCL_STAMP_LINE "\n", "" SHCL_STAMP_LINE "\n"},
			{"a: 1\n", "a: 1\n" SHCL_STAMP_LINE "\n", "a: 1\n" SHCL_STAMP_LINE "\n"},
			{"a:  1", "a: 1\n" SHCL_STAMP_LINE "\n", "a:  1\n" SHCL_STAMP_LINE "\n"},
			{"a: 1\r\nb: 2\r\n", "a: 1\nb: 2\n" SHCL_STAMP_LINE "\n", "a: 1\r\nb: 2\r\n" SHCL_STAMP_LINE "\r\n"},
			{"a: 1\n\n", "a: 1\n" SHCL_STAMP_LINE "\n", "a: 1\n\n" SHCL_STAMP_LINE "\n"},
			{"##    Format   3\na: 1\n", "" SHCL_FORMAT_LINE "\na: 1\n", "" SHCL_FORMAT_LINE "\na: 1\n"},
			/* A 2.0 stamp is ignored since 2026120908123388. */
			// {"a: 1\n\t## SHCL format 2.0\n", "a: 1\n\t" SHCL_STAMP_LINE "\n", "a: 1\n\t" SHCL_STAMP_LINE "\n"},
			/* A stamp shcl never wrote, as a pin's, stays as typed and the save adds this format's (2026120908123388). */
			{"## SHCL format 3.0-a37\na: 1\n", "## SHCL format 3.0-a37\na: 1\n" SHCL_STAMP_LINE "\n", "## SHCL format 3.0-a37\na: 1\n" SHCL_STAMP_LINE "\n"},
			{"a: 1\n" SHCL_STAMP_LINE "\n", "a: 1\n" SHCL_STAMP_LINE "\n", "a: 1\n" SHCL_STAMP_LINE "\n"},
			{"a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 3.1\n"},
			{"a: 1\n##    Format   4\n", "a: 1\n##    Format   4\n", "a: 1\n##    Format   4\n"},
			{"a: ~~~\n\tx\n", "a:\n\t~~~\n\t\tx\n\t~~~\n" SHCL_STAMP_LINE "\n", "a: ~~~\n\tx\n"},
			{"a: ~~~\n\t##    Format   3\n\t~~~\n", "a:\n\t~~~\n\t##    Format   3\n\t~~~\n" SHCL_STAMP_LINE "\n", "a: ~~~\n\t##    Format   3\n\t~~~\n" SHCL_STAMP_LINE "\n"},
			/* The parser reads past a carriage return before a Format line, so
			   the save does too, and keeps it (2026111809400100). */
			{"a: 1\n\r##    Format   4\n", "a: 1\n##    Format   4\n", "a: 1\n\r##    Format   4\n"},
			{"a: 1\n\r##    Format   3\n", "a: 1\n" SHCL_FORMAT_LINE "\n", "a: 1\n\r" SHCL_FORMAT_LINE "\n"},
		};
		for (size_t i = 0; i < sizeof sc / sizeof sc[0]; i++) {
			shcl_doc *sd = shcl_parse_keep_lines(sc[i].text, strlen(sc[i].text), SHCL_STANDARD);
			int k = 0;
			if (!str_is(shcl_to_canonical(sd), sc[i].canonical)) fail("save_stamp canonical", sc[i].text);
			/* A newer format's text call refuses, as its save does
			   (2026111708542868); its canonical form still leaves the stamp. */
			if (shcl_newer_format(sd)) {
				if (text_kept(sd, &k).n || k) fail("save_stamp kept gave text", sc[i].text);
				shcl_free(sd);
			} else {
				if (!str_is(text_kept(sd, &k), sc[i].kept) || !k) fail("save_stamp kept", sc[i].text);
				shcl_free(sd);
				/* Saved again, nothing changes. */
				sd = shcl_parse_keep_lines(sc[i].kept, strlen(sc[i].kept), SHCL_STANDARD);
				if (!str_is(text_kept(sd, &k), sc[i].kept)) fail("save_stamp again", sc[i].text);
				shcl_free(sd);
			}
			sd = shcl_parse(sc[i].canonical, strlen(sc[i].canonical));
			if (!str_is(shcl_to_canonical(sd), sc[i].canonical)) fail("save_stamp again", sc[i].text);
			shcl_free(sd);
		}
		/* A layer's stamp stays out of the merge, and the base's stays last. */
		static const char *const mb[] = { "a: 1\n" SHCL_STAMP_LINE "\n", "a: 1\n##    Format   3\n" };
		static const char *const ml[] = { "b: 2\n# end\n" SHCL_STAMP_LINE "\n", "b: 2\n" SHCL_STAMP_LINE "\n" };
		static const char *const mw[] = { "a: 1\nb: 2\n# end\n" SHCL_STAMP_LINE "\n", "a: 1\nb: 2\n" SHCL_FORMAT_LINE "\n" };
		for (size_t i = 0; i < 2; i++) {
			shcl_doc *b = shcl_parse(mb[i], strlen(mb[i])), *l = shcl_parse(ml[i], strlen(ml[i]));
			shcl_merge(b, l);
			if (!str_is(shcl_to_canonical(b), mw[i])) fail("save_stamp merge", mb[i]);
			shcl_free(l);
			shcl_free(b);
		}
	}
	/* A layer's Format line repeats the base's whatever format each names, so
	   a layer saved since and a base that wasn't merge to one line, at the top
	   and in the footer. Same fixture in every runner. */
	test_id("dfe99", "a_merge_keeps_one_format_line");
	{
#define FBLOCK(n) "\n##\n## This config file format is SHCL.\n##    Format   " n "\n##\n"
		static const char *const mb[] = { "a: 1\n" FBLOCK("3"), "a: 1\n" FBLOCK("3.0"), "##    Format   3\n\na: 1\n" };
		static const char *const ml[] = { "b: 2\n" FBLOCK("3.0"), "b: 2\n" FBLOCK("3"), SHCL_FORMAT_LINE "\n\nb: 2\n" };
		static const char *const mw[] = { "a: 1\nb: 2\n" FBLOCK("3.0"), "a: 1\nb: 2\n" FBLOCK("3.0"), SHCL_FORMAT_LINE "\n\na: 1\n\nb: 2\n" };
#undef FBLOCK
		for (size_t i = 0; i < 3; i++) {
			shcl_doc *b = shcl_parse(mb[i], strlen(mb[i])), *l = shcl_parse(ml[i], strlen(ml[i]));
			shcl_merge(b, l);
			if (!str_is(shcl_to_canonical(b), mw[i])) fail("merge_format_line", mb[i]);
			shcl_free(l);
			shcl_free(b);
		}
	}
	/* Hashes that agree in their low bits, the way a crafted file's FNV name hashes can, spread over the buckets rather than chaining in one, and so do ones that agree in the low bits of h ^ (h >> 32), as Rust's old pick read them (2026121520180462). Same case in the Rust runner. */
	test_id("dgp6x", "a_crafted_bucket_cannot_pile_up");
	for (int shape = 0; shape < 2; shape++) {
		ShclArena a; memset(&a, 0, sizeof a);
		ShclCMap m; memset(&m, 0, sizeof m);
		const size_t n = 4096;
		for (size_t i = 0; i < n; i++) cmap_put(&a, &m, shape ? (uint64_t)i << 52 : ((uint64_t)i << 20) | 0x5a5a5u, i);
		size_t worst = 0, seen = 0;
		for (size_t b = 0; b < m.cap; b++) {
			size_t len = 0;
			for (ShclCMapEnt *e = m.buckets[b]; e; e = e->next) len++;
			if (len > worst) worst = len;
			seen += len;
		}
		size_t found = 0;
		for (size_t i = 0; i < n; i++) {
			uint64_t h = shape ? (uint64_t)i << 52 : ((uint64_t)i << 20) | 0x5a5a5u;
			ShclCMapEnt *e = cmap_first(&m, h);
			if (e && e->val == i && !cmap_next(e, h)) found++;
		}
		if (seen != n || found != n) fail("bucket_pile_up", "an entry went missing");
		if (worst > 16) { char msg[64]; snprintf(msg, sizeof msg, "shape %d: %zu entries in one bucket", shape, worst); fail("bucket_pile_up", msg); }
		arena_free(&a);
	}
	test_id_end();
	if (nfail) { fprintf(stderr, "conformance: %d failure(s)\n", nfail); return 1; }
	printf("conformance: %zu case(s) pass\n", nn);
	return 0;
}
