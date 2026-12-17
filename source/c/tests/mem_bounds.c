// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

// Allocation bounds the corpus cannot see. A capped parse must not hold what
// it is about to refuse, and a read-only loop over a long-lived document must
// stay flat once shcl_reads_release has run. Its own translation unit because
// the counting allocator is global to the file.

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Nested rather than one expression: gcc 12 parses the whole #if line before it
   short-circuits, and refuses __has_feature(...) where the macro is undefined. */
#if defined(__has_feature)
#	if __has_feature(address_sanitizer)
#		define SHCL_UNDER_ASAN 1
#	endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#	define SHCL_UNDER_ASAN 1
#endif

static size_t allocated = 0;
static void *counting_malloc(size_t n) { allocated += n; return malloc(n); }
static void *counting_calloc(size_t a, size_t b) { allocated += a * b; return calloc(a, b); }
static void *counting_realloc(void *p, size_t n) { allocated += n; return realloc(p, n); }

#define malloc counting_malloc
#define calloc counting_calloc
#define realloc counting_realloc
#define SHCL_IMPLEMENTATION
#include "shcl.h"
#undef malloc
#undef calloc
#undef realloc

static size_t arena_bytes(const ShclArena *a) {
	size_t n = 0;
	for (const ShclBlock *b = a->head; b; b = b->next) n += b->used;
	return n;
}

// What the arena holds from the system, used or not: a reset gives nothing
// back from the block it keeps.
static size_t arena_caps(const ShclArena *a) {
	size_t n = 0;
	for (const ShclBlock *b = a->head; b; b = b->next) n += b->cap;
	return n;
}

// Whether p points into one of the arena's blocks.
static int arena_holds(const ShclArena *a, const void *p) {
	for (const ShclBlock *b = a->head; b; b = b->next) {
		const char *base = (const char *)(b + 1);
		if ((const char *)p >= base && (const char *)p < base + b->cap) return 1;
	}
	return 0;
}

static int failures = 0;
// Wall time in milliseconds: clock() is CPU time, and on windows it ticks in
// whole milliseconds, too coarse for a ratio of two runs.
#ifdef _WIN32
#include <windows.h>
static double wall_ms(void) {
	LARGE_INTEGER f, c;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
#else
static double wall_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}
#endif

static void fail(const char *what) { fprintf(stderr, "FAIL mem_bounds: %s\n", what); failures++; }

/* The pipeline's status line for each test, with its test ID. A new one
   closes the one before. */
static const char *open_id, *open_name;
static int open_base = 0;
static int test_id_end(int failed) {
	printf("%-4s %s c %s\n", failed ? "FAIL" : "PASS", open_id, open_name);
	fflush(stdout);
	return failed ? 1 : 0;
}
static void test_id(const char *id, const char *name) {
	if (open_id) test_id_end(failures > open_base);
	open_id = id; open_name = name; open_base = failures;
}

int main(void) {
	test_id("dc25j", "mem_bounds");
	// The clock every runner pins, as conformance.c does.
#ifdef _WIN32
	_putenv_s("SHCL_TEST_CLOCK", "2026-10-04 00:15:00 -420 PDT");
#else
	setenv("SHCL_TEST_CLOCK", "2026-10-04 00:15:00 -420 PDT", 1);
#endif
	// Element cap: 200k elements on one line, refused at a cap of 8. The
	// refused line used to be built in full first, so the cap saved nothing.
	size_t reps = 200000, tlen = 6 + reps * 3 + 9;
	char *text = (char *)malloc(tlen + 1);
	if (!text) { fail("out of memory"); return test_id_end(1); }
	memcpy(text, "arr: [", 6);
	for (size_t i = 0; i < reps; i++) memcpy(text + 6 + i * 3, "1, ", 3);
	memcpy(text + 6 + reps * 3, "1]\nok: 5\n", 10);
	size_t before = allocated;
	shcl_doc *d = shcl_parse_limited(text, tlen, SHCL_STANDARD, 0, 8, 0);
	size_t capped = allocated - before;
	if (!d || shcl_lost_count(d) != 1 || shcl_get_int_or(d, "ok", 2, 0) != 5) fail("capped parse: wrong result");
	shcl_free(d);
	before = allocated;
	d = shcl_parse_limited(text, tlen, SHCL_STANDARD, 0, 0, 0);
	size_t uncapped = allocated - before;
	shcl_read_i64_arr ra = shcl_read_int_array(d, "arr", 3);
	if (ra.status != SHCL_GOOD || ra.n != reps + 1) fail("uncapped parse: wrong result");
	shcl_free(d);
	printf("mem_bounds: element cap: capped %zu, uncapped %zu, text %zu\n", capped, uncapped, tlen);
	if (capped > tlen * 8) fail("a capped parse held the array it refused");
	free(text);

	// Diagnostic cap: the stacked spelling refuses each element line past the
	// cap on its own, and every refusal is a diagnostic. With the element cap
	// alone, 200k refused lines cost more than the elements they refused; the
	// diagnostic cap is what bounds that, and an unlisted message must not
	// stay in the document either.
	tlen = 5 + reps * 5;
	text = (char *)malloc(tlen + 1);
	memcpy(text, "arr:\n", 5);
	for (size_t i = 0; i < reps; i++) memcpy(text + 5 + i * 5, "\t- 1\n", 5);
	before = allocated;
	d = shcl_parse_limited(text, tlen, SHCL_STANDARD, 0, 8, 100);
	size_t dcapped = allocated - before;
	if (!d || shcl_diag_count(d) != 101 || shcl_lost_count(d) != reps - 8) fail("diagnostic-capped parse: wrong result");
	shcl_free(d);
	printf("mem_bounds: diagnostic cap: %zu for text %zu\n", dcapped, tlen);
	if (dcapped > tlen * 8) fail("a diagnostic-capped parse held its unlisted diagnostics");
	free(text);

	// The parser borrows the scratch arena for its lines vector, per-parent
	// maps, stack and pending lists - about ten times the input. It used to sit
	// there until the first resolve, so a parsed document nobody read kept
	// all of it.
	tlen = 0;
	text = (char *)malloc(reps * 24 + 1);
	for (size_t i = 0; i < 20000; i++) tlen += (size_t)sprintf(text + tlen, "sect%zu:\n\tk: %zu\n", i, i);
	d = shcl_parse(text, tlen);
	size_t leftover = d ? arena_bytes(&d->scratch) : 0;
	printf("mem_bounds: parse scratch: %zu bytes left for text %zu\n", leftover, tlen);
	if (!d || shcl_get_int_or(d, "sect19999.k", 11, -1) != 19999) fail("scratch check: wrong result");
	if (leftover > 4096) fail("a parse left its temporaries in the scratch arena");
	shcl_free(d);
	free(text);

	// A read-only loop over a long-lived document, with shcl_reads_release
	// between passes, must stay flat: every read call, including the two that
	// take no path and so never pass through the path lookup's scratch reset.
	// shcl_paths grew the document 11 KB per call before the reset.
	ShclSB sb = {0}; ShclArena tmp = {0};
	for (int i = 0; i < 60; i++) { char line[48]; snprintf(line, sizeof line, "group%d:\n\ta: 1\n\tb: [x, y]\n", i); sb_puts(&tmp, &sb, line); }
	d = shcl_parse(sb.data, sb.len);
	arena_free(&tmp);
	if (!d) { fail("document for the read loop did not parse"); return test_id_end(failures); }
	// One call per loop: a path read anywhere in the same loop resets scratch
	// on the next call's behalf and hides a call that does not reset it.
	for (int which = 0; which < 4; which++) {
		size_t grew = 0;
		for (int pass = 0; pass < 2; pass++) {
			// The first pass warms every arena; growth is judged on the second.
			if (pass == 1) before = allocated;
			for (int i = 0; i < 2000; i++) {
				size_t got = 0;
				if (which == 0) { shcl_str *paths; got = shcl_paths(d, &paths); }
				else if (which == 1) { shcl_str *kids; got = shcl_children(d, "group7", 6, &kids); }
				else if (which == 2) got = shcl_read_string_array(d, "group7.b", 8).n;
				else got = shcl_to_canonical(d).n != 0;
				if (got != (size_t[]){180, 2, 2, 1}[which]) { fail("read loop: wrong result"); break; }
				shcl_reads_release(d);
			}
		}
		grew = allocated - before;
		printf("mem_bounds: read loop %d: %zu bytes over 2000 released passes\n", which, grew);
		if (grew > 4096) fail("a released read loop grew the document");
	}
	shcl_free(d);

	// The datetime reads split their text in the document arena, which nothing
	// resets, so a long-running reader grew without bound where the int read
	// stayed flat. One read per loop, for the same reason as above.
	{
		const char *dtext = "t: 2026-01-02 03:04:05.123456 +01:30\nts: [\"Jan 02 2026\", 2026-01-03T04:05:06.5Z, 20260104]\n";
		d = shcl_parse(dtext, strlen(dtext));
		if (!d) { fail("document for the datetime loop did not parse"); return test_id_end(failures); }
		for (int which = 0; which < 2; which++) {
			size_t arena0 = 0;
			for (int pass = 0; pass < 2; pass++) {
				if (pass == 1) { before = allocated; arena0 = arena_bytes(&d->arena); }
				for (int i = 0; i < 20000; i++) {
					int ok = which == 0 ? shcl_read_datetime(d, "t", 1).status == SHCL_GOOD : shcl_read_datetime_array(d, "ts", 2).n == 3;
					if (!ok) { fail("datetime loop: wrong result"); break; }
					shcl_reads_release(d);
				}
			}
			size_t agrew = arena_bytes(&d->arena) - arena0, grew = allocated - before;
			printf("mem_bounds: datetime loop %d: arena +%zu, %zu bytes allocated over 20000 released reads\n", which, agrew, grew);
			if (agrew != 0 || grew > 4096) fail("a datetime read grew the document");
		}
		shcl_free(d);
	}

	// A setter encodes into the document arena before the path is validated, so
	// a refused write used to cost the document the whole encoded value, for as
	// long as it lived.
	d = shcl_parse("a: 1\n", 5);
	size_t held = arena_bytes(&d->arena);
	size_t big = 4u * 1024 * 1024;
	char *blob = (char *)malloc(big);
	memset(blob, 'x', big);
	if (shcl_set_string(d, "a(*)", 4, blob, big) == SHCL_SET_OK) fail("refused setter: the wildcard write was accepted");
	for (int i = 0; i < 5; i++) if (shcl_set_raw(d, "a(*)", 4, blob, big, "", 0) == SHCL_SET_OK) fail("refused setter: the raw write was accepted");
	for (int i = 0; i < 10000; i++) if (shcl_set_int(d, "a(*)", 4, i) == SHCL_SET_OK) fail("refused setter: the int write was accepted");
	size_t after = arena_bytes(&d->arena);
	printf("mem_bounds: refused writes: arena %zu -> %zu over 24 MB refused\n", held, after);
	if (after > held + 4096) fail("a refused setter kept the value it encoded");
	if (shcl_get_int_or(d, "a", 1, -1) != 1) fail("refused setter: the document changed");
	shcl_free(d);

	// The paths above are refused by the path, and w_place resets scratch. A
	// value refusal is checked in scratch too, and used to leave it there.
	d = shcl_parse("a: 1\n", 5);
	size_t mib = 1024u * 1024;
	memset(blob, 'x', mib);
	blob[mib / 2] = '#';
	char *lit = (char *)malloc(mib);
	memset(lit, 'y', mib);
	lit[0] = '"';
	for (int i = 0; i < 200; i++) {
		if (shcl_set_raw(d, "r", 1, "body", 4, blob, mib) == SHCL_SET_OK) fail("refused setter: a raw info string holding # was accepted");
		if (shcl_set_literal(d, "l", 1, lit, mib) == SHCL_SET_OK) fail("refused setter: an unterminated literal was accepted");
	}
	size_t scap = 0;
	for (const ShclBlock *b = d->scratch.head; b; b = b->next) scap += b->cap;
	printf("mem_bounds: value refusals: scratch %zu bytes after 400 refused MiB values\n", scap);
	if (scap > 64 * mib) fail("a value refusal kept its working set in scratch");
	shcl_free(d);
	free(lit);
	free(blob);

	// Generation used to copy its output into the schema's own arena before
	// checking it, so a refused call kept the text it never returned and a
	// succeeding one could never be released.
	const char *badschema = "field: server.port\n\ttype: int\n\trequired: yes\n\tmin: 1\n\tmax: 10\n\tdefault: 99\n";
	d = shcl_parse(badschema, strlen(badschema));
	held = arena_bytes(&d->arena);
	int gok = 1;
	for (int i = 0; i < 200; i++) { shcl_str t = shcl_generate(d, 1, &gok); if (gok || t.n) fail("refused generation returned something"); }
	printf("mem_bounds: refused generation: arena %zu -> %zu, %zu diagnostic(s)\n", held, arena_bytes(&d->arena), shcl_diag_count(d));
	if (arena_bytes(&d->arena) > held + 200 * 256) fail("a refused generation kept its output");
	if (shcl_diag_count(d) != 1) fail("generation faults accumulated across calls");
	shcl_free(d);
	// A schema that does not build: its build faults were pushed by the call
	// and dropped by code, V096 and V097 only, so each call added one more copy
	// (20260918b item 24). A schema diagnostic of the document's own stays.
	const char *nobuild = "field: srv\n\trepeat: 0..5\nbad line\n";
	d = shcl_parse(nobuild, strlen(nobuild));
	size_t own_diags = shcl_diag_count(d);
	for (int i = 0; i < 50; i++) { shcl_str t = shcl_generate(d, 1, &gok); if (gok || t.n) fail("a schema that does not build generated"); }
	printf("mem_bounds: unbuilt generation: %zu diagnostic(s) of its own, %zu after 50 calls\n", own_diags, shcl_diag_count(d));
	if (shcl_diag_count(d) != own_diags + 1) fail("schema build faults accumulated across generate calls");
	if (own_diags < 1 || strcmp(shcl_diag_code(d, 0), "E014") != 0) fail("the schema's own diagnostic was dropped");
	shcl_free(d);
	// The hint filters build the schema they read, and used to build it in the
	// schema's own arena, so a program holding one schema grew it per call.
	{
		const char *hschema = "field: item\n\trepeat: [0, 5]\nfield: sect\n\treopen: true\n";
		const char *htext = "item: a\nsect:\n\tk: 1\nother: 1\nitem: b\nsect:\n\tj: 2\n";
		shcl_doc *hs = shcl_parse(hschema, strlen(hschema));
		size_t sheld = arena_bytes(&hs->arena), dgrew = 0;
		for (int i = 0; i < 2000; i++) {
			shcl_doc *hd = shcl_parse(htext, strlen(htext));
			size_t dheld = arena_bytes(&hd->arena);
			if (shcl_diag_count(hd) != 2) { fail("hint filter: the document lost its hints before the filter"); shcl_free(hd); break; }
			shcl_suppress_declared_repeats(hs, hd);
			shcl_suppress_declared_reopens(hs, hd);
			dgrew += arena_bytes(&hd->arena) - dheld;
			if (shcl_diag_count(hd) != 0) fail("hint filter: a declared hint stayed");
			shcl_free(hd);
		}
		printf("mem_bounds: hint filter: schema arena %zu -> %zu, documents +%zu over 2000 calls\n", sheld, arena_bytes(&hs->arena), dgrew);
		if (arena_bytes(&hs->arena) != sheld || dgrew != 0) fail("a hint filter kept its working set in a document it does not own");
		shcl_free(hs);
	}
	d = shcl_parse("field: a\n\trequired: yes\n", 24);
	held = arena_bytes(&d->arena);
	for (int i = 0; i < 200; i++) { shcl_str t = shcl_generate(d, 1, &gok); if (!gok || !t.n) fail("generation failed"); shcl_reads_release(d); }
	printf("mem_bounds: released generation: arena %zu -> %zu\n", held, arena_bytes(&d->arena));
	if (arena_bytes(&d->arena) > held + 4096) fail("a released generation still grew the document");
	shcl_free(d);

	// The name index used to be rebuilt by walking the arena, which still holds every node a set-and-remove cycle ever made - so the first read after a merge grew with the number of edits, not with the document. Same fixture in every runner.
	// Two documents with the same arena: one churned by leaves, one by subtrees. A removed leaf leaves its parent's list, so neither walk indexes it; a removed subtree keeps its own list, and the old walk indexed every dead child. Three children a subtree, so the dead children the old walk indexed outnumber the dead nodes it only stepped over, which Python pays for the most. A sound rebuild walks from the root and fills a chain array sized by the arena, the same work on both, so the ratio sits near 1, and the old walk put it at 6 or more.
	// The two sides take turns, in rounds, so a slow or loaded machine slows both alike. A fixed time term was a machine constant, and it failed under emulation on a loaded host (2026113010333490). On windows the allocator hands the freed chain array back to the system and faults it in again on the next rebuild, which both sides pay alike.
	{
		double t[2] = {0.0, 0.0};
		shcl_doc *cds[2];
		for (int subtree = 0; subtree < 2; subtree++) {
			shcl_doc *cd = shcl_parse("g:\n\tk: 1\n", 9);
			// Four nodes a cycle either way, so both arenas end the same size.
			for (int i = 0; i < 25000; i++) {
				int ok = 1;
				if (subtree) ok = shcl_set_int(cd, "g.tmp.a", 7, i) == SHCL_SET_OK && shcl_set_int(cd, "g.tmp.b", 7, i) == SHCL_SET_OK && shcl_set_int(cd, "g.tmp.c", 7, i) == SHCL_SET_OK && shcl_remove(cd, "g.tmp", 5) == 1;
				else for (int j = 0; j < 4 && ok; j++) ok = shcl_set_int(cd, "g.tmp", 5, i) == SHCL_SET_OK && shcl_remove(cd, "g.tmp", 5) == 1;
				if (!ok) { fail("churn cycle: set or remove refused"); break; }
			}
			cds[subtree] = cd;
		}
		// A second document: merging one onto itself returns before the index is dropped, so nothing would be rebuilt.
		shcl_doc *ov = shcl_parse("g:\n\tk: 1\n", 9);
		for (int round = 0; round < 20; round++) {
			for (int turn = 0; turn < 2; turn++) {
				int side = (round + turn) % 2;
				double c0 = wall_ms();
				for (int i = 0; i < 100; i++) { shcl_merge(cds[side], ov); if (shcl_get_int_or(cds[side], "g.k", 3, -1) != 1) fail("index walk: wrong result"); }
				t[side] += wall_ms() - c0;
			}
		}
		shcl_free(ov);
		shcl_free(cds[0]);
		shcl_free(cds[1]);
		printf("mem_bounds: index rebuild: %.1f ms after 100k leaf set+remove, %.1f ms after 25k three-child subtree set+remove\n", t[0], t[1]);
		/* A ratio between two timings says nothing under a sanitizer, which
		   costs per allocation rather than per node walked. The plain build in
		   the test stage is where this is judged. */
#ifdef SHCL_UNDER_ASAN
		printf("mem_bounds: index rebuild ratio not judged under a sanitizer\n");
#else
		if (t[0] <= 0.0) fail("the clock saw no time for 2000 rebuilds over the churned arena");
		else if (t[1] > t[0] * 3) fail("the index rebuild walks nodes the document no longer holds");
#endif
	}

	/* A merge settles the comments of the blocks it visited, not of the whole
	   tree: a whole-tree pass made each small merge cost the document, and a
	   caller folding many layers onto a big one paid it every time. Timed
	   against the same merges with the big block left out. Same fixture in
	   every runner. */
	{
		double t[2];
		size_t cap = 3000000, len = 0;
		char *mtext = (char *)malloc(cap);
		if (!mtext) { fail("merge fixture: no memory"); return test_id_end(failures); }
		for (int withbig = 0; withbig < 2; withbig++) {
			len = (size_t)snprintf(mtext, cap, "g:\n\tk: 1\n");
			if (withbig) {
				len += (size_t)snprintf(mtext + len, cap - len, "big:\n");
				// codeql[cpp/overflowing-snprintf] cap is 3 MB, twice what these 100000 lines take
				for (int i = 0; i < 100000; i++) len += (size_t)snprintf(mtext + len, cap - len, "\tc%d: %d\n", i, i);
			}
			shcl_doc *md = shcl_parse(mtext, len);
			shcl_doc *ov = shcl_parse("g:\n\tk: 1\n", 9);
			double c0 = wall_ms();
			for (int i = 0; i < 2000; i++) shcl_merge(md, ov);
			t[withbig] = wall_ms() - c0;
			if (shcl_get_int_or(md, "g.k", 3, -1) != 1) fail("merge fixture: wrong result");
			shcl_free(ov);
			shcl_free(md);
		}
		free(mtext);
		printf("mem_bounds: merge settle: %.1f ms alone, %.1f ms beside a 100k-child block\n", t[0], t[1]);
#ifdef SHCL_UNDER_ASAN
		printf("mem_bounds: merge settle ratio not judged under a sanitizer\n");
#else
		// The same bound as the index fixture above: the defect is a walk over
		// a hundred thousand nodes per merge, seconds past the constant term.
		{
			double bound = t[0] <= 0.0 ? 3000.0 : t[0] * 25 + 1000;
			if (t[1] > bound) fail("the merge settles blocks it never touched");
		}
#endif
	}

	/* A misplaced line kept as written made every edit and merge re-emit the
	   whole document to settle it, even one far from the line. Timed against
	   the same steps on the same document without the line. Same fixture in
	   every runner. Edits first, since a merge drops the name index and the
	   edit after it would rebuild it over the whole document either way. */
	{
		double t[2];
		size_t cap = 3000000, len = 0;
		char *ktext = (char *)malloc(cap);
		if (!ktext) { fail("kept-line fixture: no memory"); return test_id_end(failures); }
		for (int kept = 0; kept < 2; kept++) {
			len = (size_t)snprintf(ktext, cap, "g:\n\tk: 1\nbig:\n");
			// codeql[cpp/overflowing-snprintf] cap is 3 MB, twice what these 100000 lines take
			for (int i = 0; i < 100000; i++) len += (size_t)snprintf(ktext + len, cap - len, "\tc%d: %d\n", i, i);
			if (kept) len += (size_t)snprintf(ktext + len, cap - len, " x: y\n");
			shcl_doc *kd = shcl_parse(ktext, len);
			shcl_doc *ov = shcl_parse("g:\n\tj: 1\n", 9);
			double c0 = wall_ms();
			for (int i = 0; i < 500; i++) if (shcl_set_int(kd, "g.k", 3, i) != SHCL_SET_OK) fail("kept-line fixture: set refused");
			for (int i = 0; i < 500; i++) shcl_merge(kd, ov);
			t[kept] = wall_ms() - c0;
			if (shcl_get_int_or(kd, "g.k", 3, -1) != 499) fail("kept-line fixture: wrong result");
			shcl_str canon = shcl_to_canonical(kd);
			static const char end[] = "\n x: y\n" SHCL_STAMP_LINE "\n";
			int tail = canon.n >= sizeof end - 1 && memcmp(canon.p + canon.n - (sizeof end - 1), end, sizeof end - 1) == 0;
			if (tail != kept) fail("kept-line fixture: the kept line is not where the fixture put it");
			shcl_free(ov);
			shcl_free(kd);
		}
		free(ktext);
		printf("mem_bounds: kept-line settle: %.1f ms without the line, %.1f ms with it\n", t[0], t[1]);
#ifdef SHCL_UNDER_ASAN
		printf("mem_bounds: kept-line settle ratio not judged under a sanitizer\n");
#else
		{
			double bound = t[0] <= 0.0 ? 3000.0 : t[0] * 25 + 1000;
			if (t[1] > bound) fail("each edit and merge settles the whole document");
		}
#endif
	}

	// shcl_authored_name hands back the stored spelling, which lives in the
	// document's own arena - so it outlives shcl_reads_release, where the header
	// used to promise the shorter read-arena lifetime.
	{
		shcl_doc *ad = shcl_parse("SYMBOLS: 3\n", 11);
		shcl_str an = shcl_authored_name(ad, "symbols", 7);
		if (an.n != 7 || memcmp(an.p, "SYMBOLS", 7) != 0) fail("authored_name: wrong spelling");
		shcl_reads_release(ad);
		if (an.n != 7 || memcmp(an.p, "SYMBOLS", 7) != 0) fail("authored_name did not survive a read release");
		shcl_free(ad);
	}

	// A merge rebuilt the parent's child list in the document arena: first with
	// a builder whose every doubling step was abandoned there, then with an
	// exact-sized copy that still left the whole old list behind - 420 KB per
	// merge on a 40000-key parent, against the spec's "about a megabyte" for
	// five hundred. The list is rewritten in place now when it fits, so a leaf
	// override costs its cloned node and little else. A string value climbed
	// from 32 bytes the same way once; it is opened at its own size.
	{
		size_t keys = 20000, cap = keys * 24 + 16, tl = 0;
		char *txt = (char *)malloc(cap);
		for (size_t i = 0; i < keys; i++) tl += (size_t)sprintf(txt + tl, "k%zu: %zu\n", i, i);
		shcl_doc *base = shcl_parse(txt, tl);
		shcl_doc *over = shcl_parse("k0: 9\nk1: 8\nk2: 7\nk3: 6\nk4: 5\nk5: 4\nk6: 3\nk7: 2\n", 48);
		size_t start = arena_bytes(&base->arena);
		for (int i = 0; i < 200; i++) shcl_merge(base, over);
		size_t per = (arena_bytes(&base->arena) - start) / 200;
		printf("mem_bounds: merge: %zu bytes per merge of 8 leaves onto %zu keys (list is %zu)\n", per, keys, keys * sizeof(size_t));
		if (shcl_get_int_or(base, "k0", 2, -1) != 9 || shcl_get_int_or(base, "k7", 2, -1) != 2) fail("merge: wrong result");
		// Eight cloned nodes and their values, nothing list-sized.
		if (per > 4096) fail("a merge retained the parent's whole child list");
		shcl_free(over); shcl_free(base); free(txt);
	}
	// Remove's mark-and-rebuild work vectors were pushed on the document arena,
	// which nothing resets, so removing n same-named leaves left two n-sized
	// vectors plus their regrow garbage behind until shcl_compact.
	{
		size_t n = 20000, cap = n * 16 + 16, tl = 0;
		char *txt = (char *)malloc(cap);
		for (size_t i = 0; i < n; i++) tl += (size_t)sprintf(txt + tl, "k: %zu\n", i);
		d = shcl_parse(txt, tl);
		held = arena_bytes(&d->arena);
		size_t gone = shcl_remove(d, "k", 1);
		size_t grew = arena_bytes(&d->arena) - held;
		printf("mem_bounds: remove: %zu bytes to remove %zu of %zu instances\n", grew, gone, n);
		if (gone != n || shcl_count(d, "k", 1) != 0) fail("remove: wrong result");
		// Nothing target-sized: the three vectors are 480 KB between them.
		if (grew > 8192) fail("a remove retained its work vectors in the document arena");
		shcl_free(d); free(txt);
	}
	{
		big = 4u * 1024 * 1024;
		blob = (char *)malloc(big);
		memset(blob, 'x', big);
		d = shcl_parse("a: 1\n", 5);
		held = arena_bytes(&d->arena);
		if (shcl_set_string(d, "a", 1, blob, big) != SHCL_SET_OK) fail("set_string of a large value failed");
		size_t grew = arena_bytes(&d->arena) - held;
		printf("mem_bounds: set_string: %zu bytes for a %zu-byte value\n", grew, big);
		// The builder is opened at the value's own size, so the only slack is
		// the arena's block rounding. A doubling climb costs a multiple.
		if (grew > big + 65536) fail("a string value cost more than its own size");
		shcl_free(d);
		free(blob);
	}

	// A write goes into a bump arena and the value it replaced stays behind, so
	// a loop rewriting one field grows the document until shcl_free. Compaction
	// is the way out: the rebuilt document holds what it now contains and no
	// more, and reads the same.
	d = shcl_parse("group:\n\tkey: 1\n\tother: x\n", 26);
	size_t fresh = arena_bytes(&d->arena);
	for (int i = 0; i < 100000; i++) shcl_set_int(d, "group.key", 9, i);
	size_t grown = arena_bytes(&d->arena);
	shcl_str want = shcl_to_canonical(d);
	char *wcopy = (char *)malloc(want.n); memcpy(wcopy, want.p, want.n); size_t wn = want.n;
	shcl_compact(d);
	size_t compacted = arena_bytes(&d->arena);
	shcl_str got = shcl_to_canonical(d);
	printf("mem_bounds: writes: fresh %zu, after 100k rewrites %zu, compacted %zu\n", fresh, grown, compacted);
	if (grown < 1000000) fail("the rewrite loop did not grow the arena (the test measures nothing)");
	// The replaced value and little else: the path scan once stayed behind
	// too, about a kilobyte per call.
	if ((grown - fresh) / 100000 > 256) fail("a setter kept its path scan in the document arena");
	if (compacted > fresh * 2 + 4096) fail("compaction did not give the replaced values back");
	if (got.n != wn || memcmp(got.p, wcopy, wn) != 0 || shcl_get_int_or(d, "group.key", 9, -1) != 99999) fail("compaction changed the document");
	free(wcopy);
	shcl_free(d);

	// A default form on a present path writes nothing, but judges the value in
	// its probe document's scratch, and the reset after kept the newest block -
	// the one that grew for the value. One 4 MB string default held 12 MB until
	// shcl_free, and the array form 40.
	{
		big = (size_t)4 << 20;
		blob = (char *)malloc(big);
		memset(blob, 'x', big);
		d = shcl_parse("b: 1\n", 5);
		const char *arr[2] = {blob, blob};
		size_t lens[2] = {big, big};
		if (shcl_set_string_default(d, "b", 1, blob, big) != SHCL_SET_OK) fail("default probe: the string was refused");
		if (shcl_set_string_array_default(d, "b", 1, arr, lens, 2) != SHCL_SET_OK) fail("default probe: the array was refused");
		held = arena_caps(&d->arena) + arena_caps(&d->scratch) + arena_caps(&d->reads);
		if (d->probe_doc) held += arena_caps(&d->probe_doc->arena) + arena_caps(&d->probe_doc->scratch) + arena_caps(&d->probe_doc->reads);
		printf("mem_bounds: default probe: %zu bytes held after two 4 MB defaults\n", held);
		if (held > 1024 * 1024) fail("a default form that wrote nothing kept the value's working set");
		if (shcl_get_int_or(d, "b", 1, -1) != 1) fail("default probe: the document changed");
		shcl_free(d);
		free(blob);
	}

	// A tokens struct handed a second document grows in that one's read arena.
	// Its arrays stayed in the first one's, so freeing the first and tokenizing
	// again wrote into freed memory. The header asks for a zero between
	// documents; this is the guard for a caller who forgets, while both live.
	{
		shcl_doc *da = shcl_parse("a: 1\n", 5), *db = shcl_parse("b: 2\n", 5);
		shcl_tokens t;
		memset(&t, 0, sizeof t);
		shcl_tokenize(da, "a.b: 1, 2", 9, ':', 0, SHCL_RULES_CURRENT, &t);
		shcl_tokenize(db, "x.y.z: 3, 4, 5", 14, ':', 0, SHCL_RULES_CURRENT, &t);
		if (!arena_holds(&db->reads, t.segments) || !arena_holds(&db->reads, t.elements)) fail("tokens kept growing in another document's arena");
		shcl_free(da);
		shcl_tokenize(db, "p.q.r.s: 6, 7, 8, 9", 19, ':', 0, SHCL_RULES_CURRENT, &t);
		if (t.nseg != 4 || t.nelem != 4 || t.elements[3].start != 18) fail("tokens reused across documents: wrong result");
		shcl_free(db);
	}

	// Rolling back to a mark taken where a block is full gave the block it
	// opened back to the system, so the next call opened another. A default
	// form on a present path does that every call, on its empty probe, and
	// musl maps and unmaps each one: the reads gate ran 4x its glibc time.
	test_id("ddxfw", "mem_bounds_mark_at_block_end");
	{
		size_t keys = 2000, cap = keys * 24 + 16, tl = 0;
		char *txt = (char *)malloc(cap);
		for (size_t i = 0; i < keys; i++) tl += (size_t)sprintf(txt + tl, "k%zu: %zu\n", i, i);
		d = shcl_parse(txt, tl);
		char p[32];
		size_t grew = 0;
		for (int pass = 0; pass < 2; pass++) {
			if (pass == 1) before = allocated;
			for (size_t i = 0; i < keys; i++) {
				int pl = snprintf(p, sizeof p, "k%zu", i);
				if (shcl_set_int_default(d, p, (size_t)pl, 0) != SHCL_SET_OK) { fail("block-end mark: a default was refused"); break; }
			}
		}
		grew = allocated - before;
		printf("mem_bounds: default on present paths: %zu bytes allocated over %zu calls\n", grew, keys);
		if (shcl_get_int_or(d, "k7", 2, -1) != 7) fail("block-end mark: the document changed");
		if (grew > 4096) fail("a default form on a present path allocates a block per call");
		// The same in the document arena: a refused write with its head block
		// filled to the end.
		ShclArena *da = &d->arena;
		if (da->head && da->head->cap > da->head->used) arena_alloc(da, da->head->cap - da->head->used);
		for (int pass = 0; pass < 2; pass++) {
			if (pass == 1) before = allocated;
			for (int i = 0; i < 2000; i++) if (shcl_set_int(d, "k1(*)", 5, i) == SHCL_SET_OK) { fail("block-end mark: the wildcard write was accepted"); break; }
		}
		grew = allocated - before;
		printf("mem_bounds: refused write at a block end: %zu bytes allocated over 2000 calls\n", grew);
		if (grew > 4096) fail("a refused write at a block end allocates a block per call");
		shcl_free(d); free(txt);
	}

	// A file of comment lines and kept lines builds no node, so the node cap
	// never fired and each line was held: 100 times the file at 4 MB. Set
	// against the same number of field lines, which stop at the cap and cost
	// only the per-line split.
	test_id("df009", "mem_bounds_comment_and_kept_lines");
	{
		size_t nl = 200000, ncap = 1000, hl = 0, fl = 0;
		char *ht = (char *)malloc(nl * 17 + 1), *ft = (char *)malloc(nl * 12 + 1);
		if (!ht || !ft) { fail("out of memory"); return test_id_end(1); }
		for (size_t i = 0; i < nl; i++) {
			const char *one = i % 2 == 0 ? "# a comment line\n" : "kept line\n";
			size_t n = strlen(one);
			memcpy(ht + hl, one, n); hl += n;
			fl += (size_t)sprintf(ft + fl, "k%zu: 1\n", i);
		}
		before = allocated;
		d = shcl_parse_limited(ft, fl, SHCL_STANDARD, ncap, 0, 0);
		size_t base = allocated - before;
		shcl_free(d);
		before = allocated;
		d = shcl_parse_limited(ht, hl, SHCL_STANDARD, ncap, 0, 0);
		size_t hcost = allocated - before;
		size_t ncap020 = 0, at = 0;
		for (size_t k = 0; d && k < shcl_diag_count(d); k++)
			if (strcmp(shcl_diag_code(d, k), "E020") == 0) { ncap020++; at = shcl_diag_line(d, k); }
		printf("mem_bounds: comment and kept lines: capped %zu, as many field lines %zu\n", hcost, base);
		if (hcost >= base * 2) fail("a capped parse held its comment and kept lines");
		if (!d || ncap020 != 1 || at != ncap + 2 || shcl_lost_count(d) != nl - ncap - 1) fail("held lines: E020 not on the first line not parsed");
		shcl_free(d); free(ht); free(ft);
	}

	/* No cap counts a blank line, so the parse walks them all. What it holds
	   for each is its place in the list of lines, 16 bytes, which a 1-byte
	   line makes 16 times the file, beside the one copy of the text. The list
	   grew by doubling, which a bump arena cannot give back (2026110707441368).
	   Under a stamp, as a saved file has one, since the stamp's reading walks
	   the lines too. */
	test_id("dfrg9", "mem_bounds_blank_lines_cost_one_list_of_lines");
	{
		const char *stamp = "## SHCL format 3.0\n";
		size_t sl = strlen(stamp), bl = sl + 200000;
		char *bt = (char *)malloc(bl);
		if (!bt) { fail("out of memory"); return test_id_end(1); }
		memcpy(bt, stamp, sl);
		memset(bt + sl, '\n', bl - sl);
		before = allocated;
		d = shcl_parse_limited(bt, bl, SHCL_STANDARD, 1000, 1000, 100);
		size_t bcost = allocated - before;
		printf("mem_bounds: blank lines: %zu bytes for %zu of text\n", bcost, bl);
		if (bcost >= bl * 20) fail("a capped parse of blank lines held more than one list of lines");
		shcl_free(d); free(bt);
	}

	/* A load that re-opens every block after a kept line looked for each
	   re-opened node in its parent's list, and walked the siblings between it
	   and the kept line, so the time went with the square of the blocks
	   (2026110613470305). Here the re-open hint's own lookup was a scan too.
	   Eight times the blocks has to take under 24 times the time, 3 times the
	   linear growth, where the old walk took 40 times and more. Best of 3
	   each, against noise on the small side. Same fixture in every runner. */
	test_id("df013", "reopened_blocks_load_in_linear_time");
	{
		double t[2];
		size_t sizes[2] = {6000, 48000}, cap = 48000 * 96 + 1;
		char *rtext = (char *)malloc(cap), rtail[64];
		if (!rtext) { fail("re-opened fixture: no memory"); return test_id_end(1); }
		for (int side = 0; side < 2; side++) {
			size_t n = sizes[side], len = 0;
			// codeql[cpp/overflowing-snprintf] cap is 96 bytes a block, about twice what one takes
			for (size_t i = 0; i < n; i++) len += (size_t)snprintf(rtext + len, cap - len, "srv: v%zu\n\ta: 1\n", i);
			// codeql[cpp/overflowing-snprintf] the same 96 bytes a block also fit these second lines
			for (size_t i = 0; i < n; i++) len += (size_t)snprintf(rtext + len, cap - len, "q%zu: [1\nsrv: v%zu\n\tb: 1\n", i, i);
			int rtn = snprintf(rtail, sizeof rtail, "\nq%zu: [1\n%s\n", n - 1, SHCL_STAMP_LINE);
			t[side] = 1e300;
			for (int r = 0; r < 3; r++) {
				double c0 = wall_ms();
				shcl_doc *rd = shcl_parse(rtext, len);
				double ms = wall_ms() - c0;
				if (ms < t[side]) t[side] = ms;
				shcl_str canon = shcl_to_canonical(rd);
				if (canon.n < (size_t)rtn || memcmp(canon.p + canon.n - (size_t)rtn, rtail, (size_t)rtn) != 0) fail("re-opened fixture: the kept lines did not go to the end of the file");
				shcl_free(rd);
			}
		}
		free(rtext);
		printf("mem_bounds: re-opened blocks: %.1f ms for 6000, %.1f ms for 48000\n", t[0], t[1]);
#ifdef SHCL_UNDER_ASAN
		printf("mem_bounds: re-opened blocks ratio not judged under a sanitizer\n");
#else
		if (t[1] > (t[0] > 1.0 ? t[0] : 1.0) * 24) fail("the load's refile is not linear");
#endif
	}

	/* Decoding a value's escapes cut the rest of the text off at each one in
	   Python, so the time went with the square of their count
	   (2026110613470306). Eight times the escapes has to take under 24 times
	   the time, 3 times the linear growth. Best of 3 each. Same fixture in
	   every runner. */
	test_id("df02b", "escapes_decode_in_linear_time");
	{
		static const char esc[] = "\xe2\x97\x89TAB\xe2\x97\x89";
		const size_t el = sizeof esc - 1;
		double t[2];
		size_t sizes[2] = {10000, 80000}, cap = 80000 * el + 8;
		char *etext = (char *)malloc(cap);
		if (!etext) { fail("escape fixture: no memory"); return test_id_end(1); }
		for (int side = 0; side < 2; side++) {
			size_t n = sizes[side], len = 0;
			memcpy(etext, "a: \"", 4); len = 4;
			for (size_t i = 0; i < n; i++) { memcpy(etext + len, esc, el); len += el; }
			memcpy(etext + len, "\"\n", 2); len += 2;
			t[side] = 1e300;
			for (int r = 0; r < 3; r++) {
				double c0 = wall_ms();
				shcl_doc *ed = shcl_parse(etext, len);
				shcl_read_str egot = shcl_read_string(ed, "a", 1);
				double ms = wall_ms() - c0;
				if (ms < t[side]) t[side] = ms;
				int ok = egot.status == SHCL_GOOD && egot.value.n == n;
				for (size_t i = 0; ok && i < n; i++) ok = egot.value.p[i] == '\t';
				shcl_str canon = shcl_to_canonical(ed);
				if (!ok || canon.n != len + sizeof SHCL_STAMP_LINE || memcmp(canon.p, etext, len) != 0 || memcmp(canon.p + len, SHCL_STAMP_LINE "\n", sizeof SHCL_STAMP_LINE) != 0) fail("escape fixture: wrong result");
				shcl_free(ed);
			}
		}
		free(etext);
		printf("mem_bounds: escapes: %.1f ms for 10000, %.1f ms for 80000\n", t[0], t[1]);
#ifdef SHCL_UNDER_ASAN
		printf("mem_bounds: escapes ratio not judged under a sanitizer\n");
#else
		if (t[1] > (t[0] > 1.0 ? t[0] : 1.0) * 24) fail("escape decoding is not linear");
#endif
	}

	/* The chain matcher compared each candidate path against the whole rest
	   of the chain at every mount it went through, so a fragment that mounts
	   itself cost the cube of the document's depth (2026110613470309). Each
	   node then still built its chain from the root and matched it from the
	   top, which is the square (2026110711492228). Four times the depth has to
	   take under 8 times the time, twice the linear growth, where the square
	   took 16 times. Best of 7 each, the two depths taken in turn, so a busy
	   spell slows both sides rather than only the deep one
	   (2026112419395418). Same fixture in every runner, and corpus case 220
	   pins the answers at depth. */
	test_id("df080", "recursive_mount_check_is_linear_in_depth");
	{
		static const char rschema[] = "fragment: f\n\tfield: a\n\t\tinherits: f\n\tfield: leaf\n\t\ttype: int\nfield: a\n\tinherits: f\n";
		shcl_doc *rs = shcl_parse(rschema, sizeof rschema - 1);
		shcl_doc *rd[2] = {NULL, NULL};
		double t[2] = {1e300, 1e300};
		size_t depths[2] = {120, 480}, lines = 20, cap = lines * (480 * 2 + 32) + 1;
		char *rtext = (char *)malloc(cap);
		if (!rs || !rtext) { fail("recursive mount fixture: no memory"); free(rtext); shcl_free(rs); return test_id_end(1); }
		for (int side = 0; side < 2; side++) {
			size_t len = 0;
			for (size_t ln = 0; ln < lines; ln++) {
				// codeql[cpp/overflowing-snprintf] cap holds every line at the deeper side
				len += (size_t)snprintf(rtext + len, cap - len, "a(v%zu).", ln);
				for (size_t k = 0; k < depths[side]; k++) { memcpy(rtext + len, "a.", 2); len += 2; }
				memcpy(rtext + len, "leaf: 1\n", 8); len += 8;
			}
			rd[side] = shcl_parse(rtext, len);
			if (!rd[side]) { fail("recursive mount fixture: no memory"); free(rtext); shcl_free(rd[0]); shcl_free(rs); return test_id_end(1); }
		}
		free(rtext);
		for (int r = 0; r < 7; r++) {
			for (int side = 0; side < 2; side++) {
				double c0 = wall_ms();
				shcl_validation *v = shcl_validate(rd[side], rs);
				double ms = wall_ms() - c0;
				if (ms < t[side]) t[side] = ms;
				if (!v || shcl_validation_count(v) != 0) fail("recursive mount fixture: a legal chain was refused");
				shcl_validation_free(v);
			}
		}
		shcl_free(rd[0]);
		shcl_free(rd[1]);
		shcl_free(rs);
		printf("mem_bounds: recursive mount check: %.1f ms at depth 120, %.1f ms at depth 480\n", t[0], t[1]);
#ifdef SHCL_UNDER_ASAN
		printf("mem_bounds: recursive mount ratio not judged under a sanitizer\n");
#else
		if (t[1] > (t[0] > 1.0 ? t[0] : 1.0) * 8) fail("the recursive mount check is not linear in the depth");
#endif
	}

	/* Each call drops the last call's faults, and their messages used to stay in the schema's arena, about 32 bytes a call for good (2026112811591760). After the first call nothing grows, faults or not. */
	test_id("dfz1j", "generating_from_a_faulty_schema_in_a_loop_stays_flat");
	{
		static const char *const faulty[] = {
			"field: a\n\ttype: nosuch\n",
			"field: server.port\n\ttype: int\n\trequired: yes\n\tmin: 1\n\tmax: 10\n\tdefault: 99\n",
			"field: srv\n\trepeat: 0..5\nbad line\n",
			"field: a\n\trequired: yes\n",
		};
		for (size_t k = 0; k < sizeof faulty / sizeof *faulty; k++) {
			shcl_doc *gs = shcl_parse(faulty[k], strlen(faulty[k]));
			if (!gs) { fail("faulty schema: no memory"); break; }
			gok = 0;
			(void)shcl_generate(gs, 1, &gok);
			shcl_reads_release(gs);
			size_t own = arena_bytes(&gs->arena), faults = arena_bytes(&gs->gen_faults), ndiag = shcl_diag_count(gs);
			for (int i = 0; i < 2000; i++) { (void)shcl_generate(gs, 1, &gok); shcl_reads_release(gs); }
			printf("mem_bounds: generation %zu: arena %zu -> %zu, faults %zu -> %zu, %zu diagnostic(s)\n", k, own, arena_bytes(&gs->arena), faults, arena_bytes(&gs->gen_faults), shcl_diag_count(gs));
			if (arena_bytes(&gs->arena) != own || arena_bytes(&gs->gen_faults) != faults) fail("generating from one schema grew it");
			if (shcl_diag_count(gs) != ndiag) fail("generation faults accumulated across calls");
			if (k < 3 && (gok || ndiag == 0 || shcl_diag_message(gs, ndiag - 1).n == 0)) fail("a faulty schema's last fault has no message");
			shcl_free(gs);
		}
	}

	/* A field list read built every node's path to pick the few it names, and a path is its parent's plus one segment, so a long name with many children cost the children times the name: 2 GB for one value of a 1 MB file (2026121521013629). Here 100 MB against a bound of 8 times the text. Beside it, the property the paths keep: each instance path reads back one field with that path, and the child lists cover every field once. Same fixture in every runner. */
	test_id("dgp83", "field_reads_build_only_their_paths");
	{
		enum { NAME_LEN = 100000, KIDS = 1000 };
		size_t acap = 16 + NAME_LEN + KIDS * 16, alen = 0;
		char *atext = (char *)malloc(acap), *deep = (char *)malloc(NAME_LEN + 8);
		if (!atext || !deep) { fail("out of memory"); free(atext); free(deep); return test_id_end(1); }
		memcpy(atext, "top: 1\n", 7); alen = 7;
		memset(atext + alen, 'p', NAME_LEN); alen += NAME_LEN;
		memcpy(atext + alen, ":\n", 2); alen += 2;
		// codeql[cpp/overflowing-snprintf] cap gives each child 16 bytes, and its line takes at most 9
		for (int k = 0; k < KIDS; k++) alen += (size_t)snprintf(atext + alen, acap - alen, "\tv%d: 1\n", k);
		memset(deep, 'p', NAME_LEN); memcpy(deep + NAME_LEN, ".v999", 6);
		shcl_doc *ad = shcl_parse_limited(atext, alen, SHCL_STANDARD, KIDS + 10, 16, 100);
		if (!ad) { fail("long name fixture: no memory"); free(atext); free(deep); return test_id_end(1); }
		static const char *const what[] = {"one top-level value", "one value under the long name", "the top level's children"};
		for (int k = 0; k < 3; k++) {
			const char *ap = k == 0 ? "top" : k == 1 ? deep : "";
			const char *wpath = k == 1 ? deep : "top";
			before = allocated;
			shcl_read_field_list fl = k == 2 ? shcl_read_child_fields(ad, ap, strlen(ap)) : shcl_read_fields(ad, ap, strlen(ap));
			size_t acost = allocated - before;
			printf("mem_bounds: %s: %zu bytes for %zu of text\n", what[k], acost, alen);
			if (fl.status != SHCL_GOOD || fl.n == 0 || fl.values[0].path.n != strlen(wpath) || memcmp(fl.values[0].path.p, wpath, fl.values[0].path.n) != 0) fail("a field read gave the wrong path");
			if (acost > alen * 8) fail("a field read built paths it didn't return");
			shcl_reads_release(ad);
		}
		shcl_free(ad); free(atext); free(deep);
		const char *ptext = "a: 1\na: 2\n\"x y\":\n\tb: 1\n\tb:\n\t\tc: 3\n\t\tc: 4\n\td: 4\nblk:\n\tk: 1\nblk:\n\tk: 2\n\tk: 3\nq.r: 5\n";
		shcl_doc *pd = shcl_parse(ptext, strlen(ptext));
		if (!pd) { fail("path property fixture: no memory"); return test_id_end(1); }
		shcl_field *all; size_t nall = shcl_fields(pd, &all);
		shcl_str *paths; size_t npaths = shcl_instance_paths(pd, &paths);
		if (nall < 10 || npaths != nall) fail("the field and path lists differ in length");
		size_t listed = shcl_read_child_fields(pd, "", 0).n;
		for (size_t i = 0; i < nall && i < npaths; i++) {
			shcl_read_field_list one = shcl_read_fields(pd, paths[i].p, paths[i].n);
			if (one.status != SHCL_GOOD || one.n != 1 || one.values[0].path.n != all[i].path.n || memcmp(one.values[0].path.p, all[i].path.p, all[i].path.n) != 0 || one.values[0].line != all[i].line || one.values[0].value.n != all[i].value.n || memcmp(one.values[0].value.p, all[i].value.p, all[i].value.n) != 0) fail("an instance path doesn't read back as its field");
			shcl_read_field_list kids = shcl_read_child_fields(pd, all[i].path.p, all[i].path.n);
			for (size_t j = 0; j < kids.n; j++) {
				int known = 0;
				for (size_t q = 0; q < npaths && !known; q++) known = paths[q].n == kids.values[j].path.n && memcmp(paths[q].p, kids.values[j].path.p, paths[q].n) == 0;
				if (!known) fail("a child's path is not an instance path");
			}
			listed += kids.n;
		}
		if (listed != nall) fail("the child lists don't name every field once");
		shcl_free(pd);
	}

	/* Each V001 message held the field's whole path, so every unknown child of a long name copied the name: 100 MB of messages here, and 50 GB for a 1.3 MB file (2026121521425694). A path past 200 characters is cut in the middle, with its length after it, as a long value is. Same fixture in every runner. */
	test_id("dgp93", "unknown_field_messages_cut_a_long_path");
	{
		enum { NAME_LEN = 100000, KIDS = 1000 };
		size_t ucap = 1024 + NAME_LEN + KIDS * 16, ulen = 0;
		char *utext = (char *)malloc(ucap), *uwant = (char *)malloc(1024);
		if (!utext || !uwant) { fail("out of memory"); free(utext); free(uwant); return test_id_end(1); }
		memcpy(utext, "top: 1\n", 7); ulen = 7;
		memset(utext + ulen, 'p', NAME_LEN); ulen += NAME_LEN;
		memcpy(utext + ulen, ":\n", 2); ulen += 2;
		// codeql[cpp/overflowing-snprintf] cap gives each child 16 bytes, and its line takes at most 9
		for (int k = 0; k < KIDS; k++) ulen += (size_t)snprintf(utext + ulen, ucap - ulen, "\tv%d: 1\n", k);
		for (int q = 198; q <= 199; q++) { memset(utext + ulen, 'q', (size_t)q); ulen += (size_t)q; memcpy(utext + ulen, ":\n\tr: 1\n", 8); ulen += 8; }
		shcl_doc *ud = shcl_parse(utext, ulen), *us = shcl_parse("field: \"*\"\n", 11);
		if (!ud || !us) { fail("unknown field fixture: no memory"); shcl_free(ud); shcl_free(us); free(utext); free(uwant); return test_id_end(1); }
		before = allocated;
		shcl_validation *uv = shcl_validate(ud, us);
		size_t ucost = allocated - before, nv = 0, total = 0, at[3] = {0, KIDS, KIDS + 1};
		printf("mem_bounds: unknown fields under a long name: %zu bytes for %zu of text\n", ucost, ulen);
		if (!uv) fail("unknown field fixture: no validation");
		else {
			shcl_str ugot[KIDS + 2];
			for (size_t i = 0; i < shcl_validation_count(uv); i++) {
				if (strcmp(shcl_validation_code(uv, i), "V001") != 0) continue;
				shcl_str m = shcl_validation_message(uv, i);
				if (nv < KIDS + 2) ugot[nv] = m;
				nv++; total += m.n;
			}
			if (nv != KIDS + 2) fail("unknown field fixture: wrong V001 count");
			else for (int k = 0; k < 3; k++) {
				size_t w = 0;
				w += (size_t)snprintf(uwant + w, 1024 - w, "unknown field '");
				char c = k == 0 ? 'p' : 'q';
				size_t heads = k == 1 ? 198 : 100, tails = k == 0 ? 97 : 98;
				memset(uwant + w, c, heads); w += heads;
				if (k != 1) { memcpy(uwant + w, "...", 3); w += 3; memset(uwant + w, c, tails); w += tails; }
				w += (size_t)snprintf(uwant + w, 1024 - w, "%s", k == 0 ? ".v0' (100003 chars)" : k == 1 ? ".r'" : ".r' (201 chars)");
				if (ugot[at[k]].n != w || memcmp(ugot[at[k]].p, uwant, w) != 0) { fail("a V001 message isn't cut as a long value is"); printf("  ugot %.300s\n", ugot[at[k]].p); }
			}
			if (total > ulen * 4) fail("V001 messages copy the long path");
			if (ucost > ulen * 16) fail("validation allocated more than 16 times the text");
		}
		shcl_validation_free(uv); shcl_free(ud); shcl_free(us); free(utext); free(uwant);
	}

	/* The cut's walk back skipped continuation bytes, so on a quoted name that isn't UTF-8 it found fewer characters than the count and read before the name (2026121611571429). The cut stays inside the name, counted as utf8_len counts. C only: Rust and Python strings can't hold these bytes. */
	test_id("dgq5z", "unknown_field_cut_of_a_name_that_isnt_utf8_stays_in_the_name");
	{
		enum { GROUPS = 100 };
		/* 300 lone continuation bytes; 150 z then 150 of them; a 3-byte character and 2 strays, 100 times. Each is 302 characters with its quotes. */
		static const char *const want_tail[] = {"\x80", "\x80", "\xE2\x80\x80\x80\x80"};
		static const char *const want_head[] = {"\x80", "z", "\xE2\x80\x80\x80\x80"};
		for (int k = 0; k < 3; k++) {
			char *nt = (char *)malloc(1024), *nw = (char *)malloc(1024);
			if (!nt || !nw) { fail("out of memory"); free(nt); free(nw); break; }
			size_t tn = 0, mn = 0;
			nt[tn++] = '"';
			if (k < 2) { memset(nt + tn, k ? 'z' : (char)0x80, 150); memset(nt + tn + 150, (char)0x80, 150); tn += 300; }
			else for (int g = 0; g < GROUPS; g++) { memcpy(nt + tn, want_tail[2], 5); tn += 5; }
			memcpy(nt + tn, "\": 1\n", 5); tn += 5;
			/* Exact size, so a read before the name leaves the block. */
			char *exact = (char *)malloc(tn);
			if (!exact) { fail("out of memory"); free(nt); free(nw); break; }
			memcpy(exact, nt, tn);
			shcl_doc *nd = shcl_parse(exact, tn), *ns = shcl_parse("field: known\n", 13);
			shcl_validation *nv2 = nd && ns ? shcl_validate(nd, ns) : NULL;
			mn += (size_t)snprintf(nw, 1024, "unknown field '\"");
			size_t hl = strlen(want_head[k]), tl = strlen(want_tail[k]);
			for (size_t c = 0; c < (k == 2 ? 33u : 99u); c++) { memcpy(nw + mn, want_head[k], hl); mn += hl; }
			memcpy(nw + mn, "...", 3); mn += 3;
			for (size_t c = 0; c < (k == 2 ? 33u : 99u); c++) { memcpy(nw + mn, want_tail[k], tl); mn += tl; }
			mn += (size_t)snprintf(nw + mn, 1024 - mn, "\"' (302 chars)");
			if (!nv2 || shcl_validation_count(nv2) != 1 || strcmp(shcl_validation_code(nv2, 0), "V001") != 0) fail("a name that isn't UTF-8: no V001");
			else {
				shcl_str m = shcl_validation_message(nv2, 0);
				if (m.n != mn || memcmp(m.p, nw, mn) != 0) { fail("a V001 cut of a name that isn't UTF-8 left the name"); printf("  case %d: %zu bytes, want %zu\n", k, m.n, mn); }
			}
			shcl_validation_free(nv2); shcl_free(nd); shcl_free(ns); free(exact); free(nt); free(nw);
		}
	}

	int last_failed = failures > open_base;
	if (!failures) printf("mem_bounds: OK\n");
	test_id_end(last_failed);
	return failures ? 1 : 0;
}
