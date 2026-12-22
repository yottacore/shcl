// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

// An allocation failure must not end the process. Every allocator here fails
// once a budget runs out; a parse or a validate that cannot finish comes back
// NULL, with nothing leaked and SHCL_OOM never reached. Its own translation
// unit because the allocator swap is global to the file - the same reason
// oom_hook.c has one.

#define _POSIX_C_SOURCE 200809L
#ifndef _WIN32
	// The CLI's own feature request, since main.c is built in below.
	#define _XOPEN_SOURCE 700
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <dirent.h>
#ifndef _WIN32
	#include <locale.h>
	#include <errno.h>
	#include <math.h>
	#include <fcntl.h>
	#include <stdarg.h>
	#include <assert.h>
	#include <unistd.h>
	#include <sys/stat.h>
	#include <sys/wait.h>
#endif

static long budget = 1L << 30;
static void *failing_malloc(size_t n) { if (--budget < 0) return NULL; return malloc(n); }
static void *failing_calloc(size_t a, size_t b) { if (--budget < 0) return NULL; return calloc(a, b); }
static void *failing_realloc(void *p, size_t n) { if (--budget < 0) return NULL; return realloc(p, n); }

// The default exits; this one says which path got there first and then does the
// same, because a hook that returns is documented as broken. save_sweep's save
// is allowed to get there, and jumps out as an embedder's hook may.
static jmp_buf oom_out;
static int oom_jumps = 0;
#define SHCL_OOM() do { if (oom_jumps) longjmp(oom_out, 1); fprintf(stderr, "FAIL oom_recover: SHCL_OOM reached\n"); exit(1); } while (0)

#define malloc failing_malloc
#define calloc failing_calloc
#define realloc failing_realloc
#define SHCL_IMPLEMENTATION
#include "shcl.h"
#undef malloc
#undef calloc
#undef realloc

static int failures = 0;
static void fail(const char *what) { fprintf(stderr, "FAIL oom_recover: %s\n", what); failures++; }

// A document big enough that the parse takes many allocations, so the budgets
// below fall in the middle of one rather than only at its edges.
static char *sample(size_t *len) {
	size_t cap = 64 * 1024;
	char *t = (char *)malloc(cap);
	size_t n = 0;
	n += (size_t)snprintf(t + n, cap - n, "group:\n");
	// codeql[cpp/overflowing-snprintf] 400 lines of about 30 bytes, in 64 KB
	for (int i = 0; i < 400; i++) n += (size_t)snprintf(t + n, cap - n, "\tkey%d: value number %d\n", i, i);
	*len = n;
	return t;
}

// The same document indented with four spaces, which is not its canonical
// form, so a load that keeps the text keeps a copy of it.
static char *spaced(const char *text, size_t len, size_t *out) {
	char *t = (char *)malloc(len * 4 + 1);
	size_t n = 0;
	for (size_t i = 0; i < len; i++) {
		if (text[i] == '\t') { memcpy(t + n, "    ", 4); n += 4; }
		else t[n++] = text[i];
	}
	*out = n;
	return t;
}

// A finished keep-lines load gives its own text back on a save with no edit.
static void check_kept(shcl_doc *d, const char *text, size_t len, const char *what) {
	int kept = 0;
	shcl_str t;
	if (shcl_to_text_keep_lines(d, &t, &kept) != SHCL_SAVE_OK) fail(what);
	// The text again, with the stamp a save adds as its last line.
	size_t sn = sizeof SHCL_STAMP_LINE;
	if (!kept || t.n != len + sn || memcmp(t.p, text, len) != 0 || memcmp(t.p + len, SHCL_STAMP_LINE "\n", sn) != 0) fail(what);
}

// A schema for half of it, with a constraint on every field it names. Half so
// the unknown-key sweep at the end of a validate has work to do as well. The
// one-field schema this replaced took eight allocations end to end, so the
// walk a budget could run out in was one field long.
static char *schema(size_t *len) {
	size_t cap = 64 * 1024;
	char *t = (char *)malloc(cap);
	size_t n = 0;
	for (int i = 0; i < 200; i++)
		// codeql[cpp/overflowing-snprintf] 200 lines of about 70 bytes, in 64 KB
		n += (size_t)snprintf(t + n, cap - n, "field: group.key%d\n\ttype: string\n\trequired: yes\n\tmin: 1\n\tmax: 100\n", i);
	*len = n;
	return t;
}

/* The pipeline's status line for this file's one test, with its test ID. */
static const char *open_id, *open_name;
static void test_id(const char *id, const char *name) { open_id = id; open_name = name; }
static int test_id_end(int failed) {
	printf("%-4s %s c %s\n", failed ? "FAIL" : "PASS", open_id, open_name);
	fflush(stdout);
	return failed ? 1 : 0;
}

// Files a save left beside NAME in DIR, a lock still held included. Removes what it can.
static int left_beside(const char *dir, const char *name) {
	DIR *dh = opendir(dir);
	if (!dh) { fail("could not list the save sweep's folder"); return 0; }
	int found = 0;
	size_t n = strlen(name);
	for (struct dirent *e; (e = readdir(dh)) != NULL;) {
		if (e->d_name[0] != '.' || strncmp(e->d_name + 1, name, n) != 0 || e->d_name[n + 1] != '.') continue;
		char at[1200];
		int w = snprintf(at, sizeof at, "%s/%s", dir, e->d_name);
		if (w > 0 && (size_t)w < sizeof at) remove(at);
		fprintf(stderr, "oom_recover: a save left %s\n", e->d_name);
		found++;
	}
	closedir(dh);
	return found;
}

// One save with B allocations to go. *jumped is set when it got to the hook.
static shcl_save_result save_within(shcl_doc *d, const char *path, long b, int *jumped) {
	oom_jumps = 1;
	if (SHCL_SETJMP(oom_out)) { *jumped = 1; return SHCL_SAVE_FAILED; }
	budget = b;
	return shcl_save_file(d, path, NULL);
}

// Each allocation of a save failed in turn, with a hook that longjmps. None may leave a temp file, or on windows the save lock, or every later save of the file waits for it and fails (2026122215024877). Only windows looks at the file again under a lock, so only there did this ever fail.
static int save_sweep(void) {
	test_id("dgzqj", "a_save_out_of_memory_leaves_no_lock_or_temp_file");
	const int before = failures;
	const char *dir = getenv("TMPDIR");
	if (!dir) dir = getenv("TMP");
	if (!dir) dir = getenv("TEMP");
	if (!dir) dir = "/tmp";
	char name[64], path[1024];
	snprintf(name, sizeof name, "shcl-oom-save-%ld.shcl", (long)getpid());
	int w = snprintf(path, sizeof path, "%s/%s", dir, name);
	if (w < 0 || (size_t)w >= sizeof path) { fail("the save sweep's folder has too long a name"); return test_id_end(1); }
	int hooked = 0, failed = 0, done = 0;
	for (long b = 0; b < 400 && !done && failures == before; b++) {
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		FILE *f = fopen(
			// codeql[cpp/path-injection] the test's own file, under the temp folder the environment names
			path, "wb");
		if (!f) { fail("could not write the save sweep's file"); break; }
		fputs("a: 1\n", f); fclose(f);
		shcl_file_status st = SHCL_FILE_CLEAN;
		shcl_doc *d = shcl_load_file(path, &st);
		if (!d || shcl_set_int(d, "a", 1, 2) != SHCL_SET_OK) { fail("the save sweep's document"); break; }
		int jumped = 0;
		shcl_save_result r = save_within(d, path, b, &jumped);
		if (jumped) hooked++;
		else if (r == SHCL_SAVE_OK && budget >= 0) done = 1;
		else if (r == SHCL_SAVE_FAILED) failed++;
		else if (r != SHCL_SAVE_OK) fail("a save out of memory gave neither Ok nor Failed");
		oom_jumps = 0; budget = 1L << 30;
		if (left_beside(dir, name)) fail("a save out of memory left a file");
		else if (!done && shcl_save_file(d, path, NULL) != SHCL_SAVE_OK) fail("the save after one out of memory");
		shcl_free(d);
	}
	if (!hooked || !failed || !done) fail("the save sweep never got to the hook, a failed save and a whole one");
	remove(path);
	return test_id_end(failures - before);
}

#ifndef _WIN32
static int cli_sweep(void);
#endif

int main(void) {
	test_id("dc114", "oom_recover");
	size_t len; char *text = sample(&len);

	// Every budget short of the whole parse must come back NULL, and the ones
	// past it must read right. Nothing in between may crash or exit.
	int sawNull = 0, sawDoc = 0;
	for (long b = 0; b < 400; b++) {
		budget = b;
		shcl_doc *d = shcl_parse(text, len);
		budget = 1L << 30;
		if (!d) { sawNull = 1; continue; }
		sawDoc = 1;
		// Read something only a finished parse can produce. An int read of a
		// string field answers with its fallback on a whole document and on a
		// truncated one alike, so it could not tell the two apart - which is
		// what this line is here for.
		shcl_str *kids = NULL;
		size_t nk = shcl_children(d, "group", 5, &kids);
		if (nk != 400 || kids[399].n != 6 || memcmp(kids[399].p, "key399", 6) != 0) fail("a parse that finished came back short");
		shcl_free(d);
	}
	if (!sawNull) fail("no budget was tight enough to fail a parse");
	if (!sawDoc) fail("no budget was loose enough to finish a parse");

	// A load is the same call plus a read, so it reports the same way.
	{
		// A mingw binary's fopen does not translate /tmp, and windows hosts do
		// not all have a C:\tmp for it to go in.
		const char *dir = getenv("TMPDIR");
		if (!dir) dir = getenv("TMP");
		if (!dir) dir = getenv("TEMP");
		if (!dir) dir = "/tmp";
		char path[512];
		snprintf(path, sizeof path, "%s/shcl-oom-recover.shcl", dir);
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		FILE *f = fopen(path, "wb");
		if (!f) fail("could not write the fixture");
		else {
			fwrite(text, 1, len, f); fclose(f);
			int sawNullL = 0;
			for (long b = 0; b < 400; b++) {
				budget = b;
				shcl_file_status st = SHCL_FILE_CLEAN;
				shcl_doc *d = shcl_load_file(path, &st);
				budget = 1L << 30;
				if (!d) sawNullL = 1; else shcl_free(d);
			}
			if (!sawNullL) fail("no budget was tight enough to fail a load");
			remove(path);
		}
	}

	// The loads that keep the text copy it and parse it once more to see
	// whether it is canonical, all behind a recovery point of their own.
	{
		size_t klen; char *ktext = spaced(text, len, &klen);
		int sawNullK = 0, sawDocK = 0;
		for (long b = 0; b < 400; b++) {
			budget = b;
			shcl_doc *d = shcl_parse_keep_lines(ktext, klen, SHCL_STANDARD);
			budget = 1L << 30;
			if (!d) { sawNullK = 1; continue; }
			sawDocK = 1;
			check_kept(d, ktext, klen, "a keep-lines parse that finished did not keep its text");
			shcl_free(d);
		}
		if (!sawNullK) fail("no budget was tight enough to fail a keep-lines parse");
		if (!sawDocK) fail("no budget was loose enough to finish a keep-lines parse");

		const char *dir = getenv("TMPDIR");
		if (!dir) dir = getenv("TMP");
		if (!dir) dir = getenv("TEMP");
		if (!dir) dir = "/tmp";
		char path[512];
		snprintf(path, sizeof path, "%s/shcl-oom-recover-keep.shcl", dir);
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		FILE *f = fopen(path, "wb");
		if (!f) fail("could not write the keep-lines fixture");
		else {
			fwrite(ktext, 1, klen, f); fclose(f);
			int sawNullL = 0, sawDocL = 0;
			for (long b = 0; b < 400; b++) {
				budget = b;
				shcl_file_status st = SHCL_FILE_CLEAN;
				shcl_doc *d = shcl_load_file_keep_lines(path, SHCL_STANDARD, &st);
				budget = 1L << 30;
				if (!d) { sawNullL = 1; continue; }
				sawDocL = 1;
				check_kept(d, ktext, klen, "a keep-lines load that finished did not keep its text");
				shcl_free(d);
			}
			if (!sawNullL) fail("no budget was tight enough to fail a keep-lines load");
			if (!sawDocL) fail("no budget was loose enough to finish a keep-lines load");
			remove(path);
		}
		free(ktext);
	}

	// Validation reports the same way its parse does.
	{
		size_t slen; char *sch = schema(&slen);
		shcl_doc *d = shcl_parse(text, len);
		shcl_doc *s = shcl_parse(sch, slen);
		if (!d || !s) fail("the unbudgeted parses failed");
		else {
			// The same bound the parse and load sweeps use. It is well past
			// what a validate costs, which is the point: a budget that runs
			// out anywhere must come back NULL, and one loose enough to finish
			// must be in the sweep, or the tight ones prove nothing about a
			// path the call otherwise takes.
			int sawNullV = 0, sawVal = 0;
			for (long b = 0; b < 400; b++) {
				budget = b;
				shcl_validation *v = shcl_validate(d, s);
				budget = 1L << 30;
				if (!v) sawNullV = 1; else { sawVal = 1; shcl_validation_free(v); }
			}
			if (!sawNullV) fail("no budget was tight enough to fail a validate");
			if (!sawVal) fail("no budget was loose enough to finish a validate");
		}
		shcl_free(s); shcl_free(d);
		free(sch);
	}

	// A compaction settles a kept misplaced line on the copy, and a failed
	// allocation there leaves the document as it was (20260926 item 3). The
	// settle used to run after the swap, out of reach of the recovery point.
	{
		const char *kt = "a:\n\tb: 1\n c: 2\n\td: 3\n";
		int sawSame = 0, sawDone = 0;
		for (long b = 0; b < 400; b++) {
			shcl_doc *d = shcl_parse(kt, strlen(kt));
			if (!d) { fail("the unbudgeted kept-line parse failed"); break; }
			shcl_str c0 = shcl_to_canonical(d);
			char was[256]; size_t wn = c0.n < sizeof was ? c0.n : sizeof was;
			memcpy(was, c0.p, wn);
			budget = b;
			shcl_compact(d);
			budget = 1L << 30;
			shcl_str c1 = shcl_to_canonical(d);
			if (c1.n != wn || memcmp(c1.p, was, wn) != 0) fail("a compaction changed a document with a kept line");
			if (b == 0) sawSame = 1; else sawDone = 1;
			shcl_free(d);
		}
		if (!sawSame || !sawDone) fail("the kept-line compaction sweep did not run");
	}

	free(text);
	if (failures == 0) printf("oom_recover: ok\n");
	int rc = test_id_end(failures);
	rc |= save_sweep();
#ifndef _WIN32
	rc |= cli_sweep();
#endif
	return rc;
}

#ifndef _WIN32
// The CLI is the caller that turns a parse's NULL into exit 70. Built in here so the library it calls runs on the same budget, with its main renamed and run in a forked child per budget. Its own allocations stay off the budget, since CodeQL reads main.c's functions twice and calls one unreachable when the two bodies differ.
#define main shcl_cli_main
// codeql[cpp/include-non-header] the CLI built into this test, so it calls the budgeted library
#include "../cmd/shcl/main.c"
#undef main

// Runs the CLI with every library allocation from the Nth on failing, for each N until a run gets through. Each must end at an exit code the CLI gives, 70 for out of memory, and never on a signal (2026120219561466: the path checks of get, count, instances and --remove handed a NULL document on).
static int cli_sweep(void) {
	test_id("dg4mv", "the C CLI exits 70, not on a signal, when an early allocation fails");
	const char *dir = getenv("TMPDIR");
	char file[4096];
	snprintf(file, sizeof file, "%s/shcl-oom-XXXXXX", dir && *dir ? dir : "/tmp");
	int fd = mkstemp(file);
	if (fd < 0) { fprintf(stderr, "FAIL oom_recover: cannot make the CLI sweep's input file\n"); return test_id_end(1); }
	const char *doc = "a: 1\nb:\n\tc: x\n";
	int bad = write(fd, doc, strlen(doc)) != (ssize_t)strlen(doc);
	if (bad) fprintf(stderr, "FAIL oom_recover: cannot write the CLI sweep's input file\n");
	close(fd);
	const char *cmds[][4] = { { "get", file, "b.c", NULL }, { "count", file, "b.c", NULL }, { "instances", file, "b.c", NULL }, { "set", "--remove=b.c", file, NULL } };
	for (size_t k = 0; k < sizeof cmds / sizeof cmds[0]; k++) {
		char *argv[5] = { (char *)"shcl", NULL, NULL, NULL, NULL };
		for (int i = 0; i < 3; i++) argv[i + 1] = (char *)cmds[k][i];
		int sawOom = 0, sawDone = 0;
		for (long b = 0; b < 5000 && !sawDone; b++) {
			fflush(stdout); fflush(stderr);
			pid_t pid = fork();
			if (pid < 0) { fprintf(stderr, "FAIL oom_recover: fork\n"); bad = 1; break; }
			if (pid == 0) {
				int nul = open("/dev/null", O_WRONLY);
				if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
				budget = b;
				_exit(shcl_cli_main(4, argv));
			}
			int st = 0;
			if (waitpid(pid, &st, 0) != pid) { fprintf(stderr, "FAIL oom_recover: waitpid\n"); bad = 1; break; }
			int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
			if (code == 70) sawOom = 1;
			else if (code == 0) sawDone = 1;
			else if (code < 0 || code > 10) {
				fprintf(stderr, "FAIL oom_recover: shcl %s %s %s with allocation %ld on failing: %s %d\n", argv[1], argv[2], argv[3], b + 1, WIFSIGNALED(st) ? "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : code);
				bad = 1;
			}
		}
		if (!sawOom || !sawDone) { fprintf(stderr, "FAIL oom_recover: the sweep of shcl %s did not reach both an out of memory exit and a finished run\n", argv[1]); bad = 1; }
	}
	unlink(file);
	return test_id_end(bad);
}
#endif
