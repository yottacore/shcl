// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

// SHCL reference implementation for C: parser, accessor, writer/formatter.
// Single-header, drop-in: copy this file into your tree and, in exactly ONE .c,
//   #define SHCL_IMPLEMENTATION
//   #include "shcl.h"
// Do that in a .c of its own. gcc -fanalyzer doesn't finish on this file
// without --param=analyzer-bb-explosion-factor=2, and one run without it grew
// to 67 GB.
// Everything is byte-for-byte with the Rust reference (source/rust); the cicd
// cross-binding check compares CLI stdout + exit codes across every binding.
// The language spec lives in project/spec.md; project/conformance/ pins behavior.
// Structure deliberately mirrors the reference over C-local shortcuts, so a fix
// there ports here by mechanical diff (parity over idiom - see
// project/style-guide_code.md).
//
// The C++ interface in shcl.hpp runs on this core and is not a second parser.
// A C++ caller includes only that one, and sees none of this file.
//
// A shcl_doc is not thread safe. Every call on one writes to it, reads too,
// since a read fills the document's arena and its name index. Keep a document
// to one thread at a time, or hold a lock around each call. The C++ interface
// takes that lock itself, so its const members are safe from several threads.
//
// Compile-time knobs, each defined before the implementation include:
//   SHCL_NO_FILE_IO  leave the file tier out (no file I/O in the library)
//   SHCL_OOM()       what an allocation failure outside a parse does; the
//                    default prints and exits 70, which suits the CLI and
//                    nothing else. A parse or a validate never reaches it:
//                    those unwind and return NULL.
//   SHCL_ARENA_MALLOC
//                    for a sanitizer build: every arena request is a malloc
//                    of its own, so ASan sees an overrun a shared block hides
// A hook that longjmps out arms its recovery point with SHCL_SETJMP, below.

#ifndef SHCL_H
#define SHCL_H

// Infer 1.3.0 loses the value when a struct-returning call is stored into a
// struct field or through a pointer, as in `r.t = s_slice(...)`, and calls the
// field uninitialized when it's read. Every one of its reports here has that
// shape, so the type is off for this file rather than at each of 65 lines.
// @infer-ignore-every PULSE_UNINITIALIZED_VALUE

// The file tier calls POSIX (fdopen, fileno, fchmod, open, fsync, getpid). Those
// prototypes are feature-gated, and a feature request only counts before the
// first system header - so it goes here rather than beside the code needing it,
// and a consumer who already asked for a level keeps theirs.
#if !defined(SHCL_NO_FILE_IO) && !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
	// Too late to ask: glibc and musl both guard features.h with _FEATURES_H, so
	// its presence here means a system header already fixed the level. Without
	// this the first symptom is "implicit declaration of function 'readlink'"
	// twenty pages down, which names nothing that leads back to include order.
	// The check cannot misfire on a build that would have worked: any level that
	// declares the POSIX calls leaves _POSIX_C_SOURCE defined, and the condition
	// above has already let that through.
	#ifdef _FEATURES_H
		#error "shcl.h has to be included before any system header, because the file tier needs POSIX prototypes and a feature-test request only counts before the first one. Move the include up, or define _POSIX_C_SOURCE 200809L (or _GNU_SOURCE) ahead of everything, or build with SHCL_NO_FILE_IO."
	#endif
	// NOLINTBEGIN(bugprone-reserved-identifier): POSIX names these
	#define _POSIX_C_SOURCE 200809L
	#define _XOPEN_SOURCE 700
	// NOLINTEND(bugprone-reserved-identifier)
#endif


#include <stddef.h>
#include <stdint.h>

// Arm a setjmp recovery point that a longjmp from inside this library has to
// reach. mingw's setjmp hands longjmp a target frame, and longjmp then unwinds
// through SEH to get there. gcc's unwind info for a function that has both a
// frame pointer and saved xmm registers puts those save slots at offsets the
// real unwinder resolves past the top of the stack, and the read faults. Wine
// resolves them from a different base and never sees it, which is why the same
// binary passes there. A NULL frame makes longjmp restore the context without
// unwinding at all, and a C recovery point needs nothing more, since nothing in
// between has a destructor or a __finally. Include <setjmp.h> before using it.
// The full shape is in project/style-guide_code.md under the C deviations.
//
// What it costs an embedder, on mingw x86_64 only: the jump skips the unwind,
// so a C++ frame between the recovery point and the failed allocation does not
// run its destructors, and a __finally block does not run either. That is
// nothing for the library's own two recovery points, and it is not nothing for
// an embedder arming one across their own frames - so on that target, keep the
// frames between the two plain, or accept the leak. Everywhere else the plain
// setjmp is in use and the unwind is the platform's ordinary one. mingw takes
// the same unwinding branch on aarch64, and nothing builds this for aarch64
// windows today; if that changes, the shape has to be measured there before
// the guard is widened rather than assumed to match.
#if defined(__MINGW32__) && defined(__x86_64__) && defined(__SEH__)
	#define SHCL_SETJMP(buf) _setjmp((buf), NULL)
#else
	#define SHCL_SETJMP(buf) setjmp(buf)
#endif

#ifdef __cplusplus
extern "C" {
#endif

// A borrowed byte string (length-delimited; text may hold NUL and is UTF-8).
typedef struct { const char *p; size_t n; } shcl_str;

typedef enum { SHCL_LOOSE, SHCL_STANDARD, SHCL_STRICT } shcl_strictness;
typedef enum { SHCL_SEV_ERROR, SHCL_SEV_HINT } shcl_severity;

// Read status sentinels. Empty is informational - the empty value still returns.
// Ordered by severity so a worst-of aggregate is the largest. SHCL_BAD_PATH is
// a path the scanner refused or one with a `: value` part; SHCL_NOT_FOUND is a
// usable path that matched nothing.
typedef enum {
	SHCL_GOOD, SHCL_EMPTY, SHCL_NOT_FOUND, SHCL_BAD_TYPE, SHCL_MULTIPLE, SHCL_BAD_PATH
} shcl_status;

// What a setter did: SHCL_SET_OK when the write applied, or why it wrote
// nothing. shcl_check_set_path gives the path's half of it, the reasons up to
// SHCL_SET_UNDER_ARRAY, without writing. The rest are about the value, so only
// a setter gives them. When both halves are wrong the path's reason wins, and
// SHCL_SET_NOT_UTF8 comes before the other value reasons. New values go on
// the end; the other bindings number them in this order. SHCL_SET_OK is 0, so
// compare with it: a bare `if (!shcl_set_int(...))` reads a refusal as
// success.
typedef enum {
	SHCL_SET_OK,             // the write applied
	SHCL_SET_BAD_PATH,       // an empty path, one the scanner refuses, or a field or instance it would create with no line reading back as itself
	SHCL_SET_VALUE_IN_PATH,  // the path has a `: value` part; a write takes its value separately
	SHCL_SET_WILDCARD,       // a wildcard; wildcards are query-only
	SHCL_SET_NO_SUCH_INDEX,  // a `(k)` instance that is not there, and a write never creates one
	SHCL_SET_TOO_DEEP,       // deeper than the nesting cap; the writer never creates past it
	SHCL_SET_MULTIPLE,       // a step matches more than one field; `(k)` or `(value)` picks one
	SHCL_SET_UNDER_ARRAY,    // a field the write would create under one holding an array (E028)
	SHCL_SET_HAS_CHILDREN,   // an array on a field with lines under it (E028)
	SHCL_SET_NOT_FINITE,     // a NaN or infinite float
	SHCL_SET_BAD_DATETIME,   // a datetime the reader would refuse, such as month 13
	SHCL_SET_BAD_RAW_INFO,   // a raw block's info string holds a `#` or a line break
	SHCL_SET_BAD_RAW_BODY,   // a raw block's body has a line ending in a carriage return
	SHCL_SET_BAD_COMMENT,    // comment text holding a line break
	SHCL_SET_NOT_ONE_VALUE,  // shcl_set_literal text that is not one value
	SHCL_SET_NOT_UTF8,       // value, comment, info or body text that is not valid UTF-8
	SHCL_SET_OUT_OF_RANGE,   // an int past the 64-bit range; never from C, whose int64_t cannot hold one
	SHCL_SET_NO_READ_BACK,   // any other value that would not read back as itself; none is known
	SHCL_SET_RAW_BLOCK       // a default of another type at a raw block, whose body a replace would lose
} shcl_set_status;

typedef struct shcl_doc shcl_doc;

// Local (floating) date/time unless a zone suffix was present. has_* fields say
// which parts were written; format via shcl_datetime_str.
typedef enum { SHCL_ZONE_NONE, SHCL_ZONE_UTC, SHCL_ZONE_OFFSET } shcl_zone_kind;
typedef struct {
	int has_date; int32_t year; uint32_t month; uint32_t day;
	int has_time; uint32_t hour; uint32_t minute; int has_second; uint32_t second;
	int has_frac; shcl_str frac;      // fractional-second digits, as typed
	shcl_zone_kind zone; int32_t off_min;
} shcl_datetime;

typedef struct { int64_t value;  shcl_status status; } shcl_read_i64;
typedef struct { double  value;  shcl_status status; } shcl_read_f64;
typedef struct { int     value;  shcl_status status; } shcl_read_bool;
typedef struct { shcl_str value; shcl_status status; } shcl_read_str;
typedef struct { shcl_datetime value; shcl_status status; } shcl_read_dt;

// Array results also give one status per slot (element, or wildcard instance)
// in statuses[0..n); status is then the worst slot. NULL on whole-path errors.
typedef struct { int64_t *values; size_t n; shcl_status status; const shcl_status *statuses; } shcl_read_i64_arr;
typedef struct { double  *values; size_t n; shcl_status status; const shcl_status *statuses; } shcl_read_f64_arr;
typedef struct { int     *values; size_t n; shcl_status status; const shcl_status *statuses; } shcl_read_bool_arr;
typedef struct { shcl_str *values; size_t n; shcl_status status; const shcl_status *statuses; } shcl_read_str_arr;
typedef struct { shcl_datetime *values; size_t n; shcl_status status; const shcl_status *statuses; } shcl_read_dt_arr;

// The status twins' results (shcl_read_count, shcl_read_lines,
// shcl_try_remove and the rest): the plain call's answer with a status, and no
// per-slot statuses.
typedef struct { size_t value; shcl_status status; } shcl_read_usize;
typedef struct { shcl_str *values; size_t n; shcl_status status; } shcl_read_str_list;
typedef struct { size_t *values; size_t n; shcl_status status; } shcl_read_usize_list;
// One field as a listing shows it: the path that reads exactly that field,
// written the way shcl_instance_paths writes it, the name as stored, the value
// as shcl_instances gives it, and the 1-based source line (0 for a node a
// setter built).
typedef struct { shcl_str path; shcl_str name; shcl_str value; size_t line; } shcl_field;
typedef struct { shcl_field *values; size_t n; shcl_status status; } shcl_read_field_list;
// What the value at a path is, as shcl_kind and shcl_read_kind give it.
// SHCL_KIND_EMPTY is a field with nothing after the colon, a section's header
// included; `x: []` is SHCL_KIND_ARRAY with no elements. The order is every
// binding's.
typedef enum { SHCL_KIND_EMPTY, SHCL_KIND_SCALAR, SHCL_KIND_ARRAY, SHCL_KIND_RAW } shcl_value_kind;
typedef struct { shcl_value_kind value; shcl_status status; } shcl_read_value_kind;

// Maximum nesting depth (levels below the document root), enforced at load and
// by the Writer. Deeper lines are skipped with an E016 error. The cap bounds
// the tree walks (emit, merge, clone), which keep their own stacks here, so a
// hostile or machine-generated document can make a load fail but never crash
// the consumer.
#define SHCL_MAX_DEPTH ((size_t)512)

// How much of a file's own name the temporary file beside it borrows, in bytes.
#define SHCL_TMP_NAME_BYTES ((size_t)64)

// A parse never fails on the document's account: bad lines are skipped and
// diagnosed. It returns NULL only when an allocation failed, which is the one
// thing it cannot work around - the process is left standing either way. Text
// need not be NUL terminated. Free with shcl_free.
shcl_doc *shcl_parse(const char *text, size_t len);
shcl_doc *shcl_parse_with(const char *text, size_t len, shcl_strictness s);
// Parse with resource caps beside the strictness: max_nodes stops the parse
// once a line takes the count past it (one E020 error on the first line not
// parsed; the unparsed remainder counts as lost), where the count is the
// nodes built plus the comment lines and kept lines held, max_elements refuses any line whose array would
// hold more elements (E021, that line alone skipped), max_diags lists only
// that many diagnostics and ends the list with one E022 counting the rest
// (an error whenever an unlisted one was, so the strict gate still fails).
// 0 disables a cap.
shcl_doc *shcl_parse_limited(const char *text, size_t len, shcl_strictness s, size_t max_nodes, size_t max_elements, size_t max_diags);
void shcl_free(shcl_doc *d);

// True when a strict load would fail (strictness==strict and an error diagnostic
// exists). At loose/standard this is always false. It is how every call that
// takes a strictness reports a strict failure, the one-shot and file loads
// included (2026100717500012).
int shcl_strict_failed(const shcl_doc *d);
shcl_strictness shcl_strictness_of(const shcl_doc *d);

// Diagnostics, in emission order (parse-time diagnostics, then repeated-leaf hints).
size_t shcl_diag_count(const shcl_doc *d);
size_t shcl_diag_line(const shcl_doc *d, size_t i);
shcl_severity shcl_diag_severity(const shcl_doc *d, size_t i);
shcl_str shcl_diag_message(const shcl_doc *d, size_t i);
// Stable machine code (E001.., H001..) identifying the diagnostic kind - the
// contract; the message prose is a free, per-binding voice. NUL-terminated.
const char *shcl_diag_code(const shcl_doc *d, size_t i);
// How many lines or values parsing dropped that canonical output cannot
// re-emit - bad indentation, an unusable selector, a line past the depth cap.
// Content-malformed lines do NOT count: those are retained as trivia and
// survive a save. Nonzero means a save would delete hand-written content, so
// shcl_save_file refuses then (shcl_save_file_lossy overrides), and
// shcl_save_file_keep_lines does when it cannot keep the lines. It also counts
// lines the load kept as written that an edit took and design.md's kept-lines
// table does not let it take.
size_t shcl_lost_count(const shcl_doc *d);
// 1 when the text named a newer format than this reader's, the one H006 hints
// at, from a load or a parse, or a merged layer's did. Reads work as usual,
// and so do edits, but every save refuses with SHCL_SAVE_TOO_NEW, since it
// would write the lines by these rules.
int shcl_newer_format(const shcl_doc *d);
// The line a save of a document loaded from a file refuses at with
// SHCL_SAVE_OLD_FORMAT, as shcl_to_text_keep_lines does, or 0 when none does:
// shcl_unconverted_line of the bytes the load read, at the file's mtime. After
// a load with migrate, which converted it, the first line the upgrade with the
// same from names in errors_left, since that load keeps such a line as typed.
// 0 for a document from a parse, which read no file (2026120215010501).
// Else the first merged layer's answer, a line of that layer's file (2026121611320932).
size_t shcl_old_format_line(shcl_doc *d);
// How many error-severity diagnostics the document has - the "did this
// file have errors?" predicate, so recover-and-continue can't read as success
// by accident. Counts whatever the shcl_diag_* accessors hold (after
// shcl_load_and_validate, that includes validation errors).
size_t shcl_error_count(const shcl_doc *d);

// Schema validation (spec.md "Schema validation"): check d against a schema
// document (itself plain SHCL). Zero diagnostics = the document conforms.
// A schema with a load error of its own gives a lone V099 and checks nothing,
// the same answer as shcl_load_and_validate and `check --schema`.
// Diagnostic lines are document lines (0 = document scope); schema faults
// (V09x, schema-file lines) come first, and the surviving constraints still
// check the document. The unknown-field sweep runs too, unless a fault cost
// the schema a path spelling (an unreadable `field:` path, or a mount naming
// no declared fragment) - only those can turn declared fields into false
// unknowns; a key-level fault keeps its entry's chain. The result owns copies
// of all its strings - free with shcl_validation_free.
// The H001/H002 hints a schema disavows are NOT dropped by this call: they live
// on the parse's diagnostics, which validation does not touch. Parse then
// validate and they are still there - call shcl_suppress_declared_repeats /
// shcl_suppress_declared_reopens yourself, or use shcl_load_and_validate,
// which runs both for you.
// NULL only when an allocation failed.
typedef struct shcl_validation shcl_validation;
shcl_validation *shcl_validate(shcl_doc *d, shcl_doc *schema);
size_t shcl_validation_count(const shcl_validation *v);
size_t shcl_validation_line(const shcl_validation *v, size_t i);
shcl_severity shcl_validation_severity(const shcl_validation *v, size_t i);
shcl_str shcl_validation_message(const shcl_validation *v, size_t i);
const char *shcl_validation_code(const shcl_validation *v, size_t i);
void shcl_validation_free(shcl_validation *v);

// Drop the H001 hints a schema disavows: a field whose declared repeat upper
// bound is above 1 repeats BY DESIGN (repetition is its instance mechanism),
// so the repeated-bare-leaf hint is structurally a false positive there and
// trains users to ignore hints. Matching is by leaf name - the filter
// consumers were hand-rolling - which errs toward quiet, for a hint. Used by
// `check --schema` and shcl_load_and_validate; call it wherever doc
// diagnostics and a schema meet. Compacts doc's own diagnostic list in place
// (the C spelling of filtering a caller-held list).
void shcl_suppress_declared_repeats(shcl_doc *schema, shcl_doc *doc);

// Sibling for H002: drop the merge hints a schema disavows via `reopen: true`
// on a section's entry - a section meant to be written in parts. Same leaf-name
// matching and in-place compaction as shcl_suppress_declared_repeats.
void shcl_suppress_declared_reopens(shcl_doc *schema, shcl_doc *doc);

// One-shot load-and-validate: parse at a strictness, validate against a
// schema, and hand back a document whose shcl_diag_* accessors serve ONE
// combined list (parse first, then validation - the order `check --schema`
// prints), so half the errors can't vanish because a caller forgot one of the
// two lists. NULL only on an allocation failure. At strict, shcl_strict_failed
// says it failed on any error in that combined list, a schema finding
// included, as after shcl_parse_with; below strict, shcl_error_count answers
// "did it fail". An empty schema text skips validation entirely, and one that does not load adds
// a lone V099, as shcl_validate does. H001 hints the schema disavows
// (a declared repeat upper bound above 1) are dropped. Free with shcl_free.
// The schema text is parsed and handed to shcl_load_and_validate_with.
shcl_doc *shcl_load_and_validate(const char *text, size_t len, const char *schema, size_t slen, shcl_strictness s);
// shcl_load_and_validate with a schema already parsed, so a program that
// validates on every start parses its schema once. Same combined list, same
// strict rule, same lone V099 for a schema that did not load, and the same
// hints dropped. The schema is always validated against, as shcl_validate
// does; only the text form skips an empty one. The schema stays the caller's.
// shcl_parse_with then shcl_validate is not the same: the shcl_diag_*
// accessors and shcl_error_count keep the load's values, the disavowed hints
// stay, and strict fails only on a load error. NULL only on an allocation
// failure. Free with shcl_free.
shcl_doc *shcl_load_and_validate_with(const char *text, size_t len, shcl_doc *schema, shcl_strictness s);

// File tier (optional companion; compile out with -DSHCL_NO_FILE_IO to keep
// the core free of file I/O). Paths are UTF-8 on every platform: on windows
// they are widened for the file calls rather than read in the active code
// page, so a program's own main() has to hand over UTF-8 too (the wide
// command line, not the narrow argv). Load does not fail on the file's account: the
// document always comes back usable (empty when the file could not be read),
// and the status out-param (may be NULL) separates the four cases a consumer's
// own load path otherwise confuses. At strict, shcl_strict_failed says the load
// failed, as after shcl_parse_with; the status is HAD_ERRORS either way. NULL
// means an allocation failed, as for a parse. Save writes the canonical text through a temp file in
// the same directory plus a rename - the same mechanics the CLI's --write
// uses - so an interrupted save can never truncate the config it rewrites.
// On windows a failed save can leave nothing at the path, when the old file was
// moved aside and could not be put back. The other bindings' errors name the
// two files then; here errno is all there is, so: the old file is
// .NAME.bakPID.N and the new text .NAME.tmpPID.N, beside the target. A save
// that waited 10 seconds for another one to publish the same file fails with
// EACCES, and .NAME.tmplock is that one's lock.
#ifndef SHCL_NO_FILE_IO
typedef enum {
	SHCL_FILE_CLEAN,      /* read and parsed, no error diagnostics (hints allowed) */
	SHCL_FILE_HAD_ERRORS, /* read and parsed, but error diagnostics are present */
	SHCL_FILE_NOT_FOUND,  /* no file at the path */
	SHCL_FILE_UNREADABLE  /* exists but could not be read (permissions, a directory, bad encoding, past a shcl_read_file cap) */
} shcl_file_status;
#endif
/* Outside the file calls, since shcl_to_text_keep_lines answers with it too.
   Save refuses when the write would delete content from the file
   (shcl_lost_count); shcl_save_file_lossy is the override, and is the only way
   to write then. It also refuses when something is at the path and its bytes
   are neither what the load read nor what this document's last save wrote,
   so another program's edit, or a file this document never read, is not
   lost; the force option is the override. Nothing at the path is written, as
   a save-as to a new name or over a file removed since the load. The
   failures are separate values rather than one falsey answer because they
   need different handling: a refusal is the caller's to reverse, a write
   failure is the disk's answer with errno describing it. CHANGED is the
   other bindings' "PATH: refusing to save: what's there isn't what this
   document read or wrote; nothing written, and force writes over it", EXISTS
   their "PATH: refusing to save: a file is already there, but create asks
   for a new one; nothing written", and TOO_NEW their "PATH: refusing to
   save: the document has lines from a newer format than this reader's;
   nothing written". OLD_FORMAT is their "PATH: refusing to save: line N was
   written for an older format and reads differently in this one, so the file
   needs upgrade first; nothing written", with N from shcl_old_format_line. */
typedef enum {
	SHCL_SAVE_OK,      /* written */
	SHCL_SAVE_REFUSED, /* the lost-content gate fired; lossy overrides */
	SHCL_SAVE_FAILED,  /* the write itself failed; *why and errno say why */
	SHCL_SAVE_CHANGED, /* the bytes at the path are neither what the load read nor what the last save wrote; nothing written, force overrides */
	SHCL_SAVE_EXISTS,  /* create found a file there, or another save made it first; nothing written */
	SHCL_SAVE_TOO_NEW, /* the document is from a newer format (shcl_newer_format); nothing written, and nothing overrides it */
	SHCL_SAVE_OLD_FORMAT /* the file the document was loaded from is an older format, and the line shcl_old_format_line gives reads differently in this one; nothing written, nothing overrides it, and shcl_upgrade_file converts it */
} shcl_save_result;
#ifndef SHCL_NO_FILE_IO
/* How shcl_save_file_with saves. All zero, as {0} gives, is shcl_save_file. */
typedef struct {
	int lossy;      /* write even when the save deletes content, as shcl_save_file_lossy */
	int keep_lines; /* keep the lines no edit touched, as shcl_save_file_keep_lines */
	int force;      /* write over whatever is at the path, even a file this document never read or one changed since */
	int create;     /* only make a new file: SHCL_SAVE_EXISTS when one is there, even one another save makes at the same time */
	unsigned mode;  /* the permission bits (0777) a file this save makes gets, exactly, whatever the umask; 0 is an ordinary create's; a file already there keeps its own, and windows has no such bits */
	int banner;     /* give the document the info block before the save, as shcl_set_banner(d, 1), so the file ends with it and its Format line is the stamp; 0 adds no block, only the stamp */
} shcl_save_options;
/* How shcl_load_file_opts loads. All zero, as {0} gives, is
   shcl_load_file_with. The level is its own argument, since it is the one
   choice every load makes, and a zero level is SHCL_LOOSE. */
typedef struct {
	int keep_lines; /* keep the text for shcl_to_text_keep_lines, as shcl_load_file_keep_lines; with migrate, the migrated text */
	int migrate;    /* parse the file converted to this format, from the format its text and mtime give; the file is not written, and a save checks the path against the bytes the load read */
	const char *from; /* the format the file was written in, by a name in shcl_format_names or a major alone, as shcl_upgrade's from; it overrides the file's stamp and what shcl_find_format reads off it; NULL for none; ignored without migrate */
} shcl_load_options;
/* Why a write failed, so a program can tell a missing folder from no
   permission or a full disk without reading errno itself. NOT_FOUND and
   UNREADABLE are shcl_file_status's names. Every call that writes takes a
   shcl_write_status *why (may be NULL), set to SHCL_WRITE_OK when it wrote or
   failed for another reason, such as a refusal. errno is left set as well.
   New values go on the end; the other bindings number them in this order. */
typedef enum {
	SHCL_WRITE_OK,                /* the write went through */
	SHCL_WRITE_NOT_FOUND,         /* the folder it goes in is not there, or part of the path is a file */
	SHCL_WRITE_UNREADABLE,        /* shcl_upgrade_file could not read the file as UTF-8 text */
	SHCL_WRITE_PERMISSION_DENIED, /* no permission to write there, or for shcl_upgrade_file to read the file; on windows, also a file another process holds open */
	SHCL_WRITE_DISK_FULL,         /* the disk is full, or the user's quota is */
	SHCL_WRITE_READ_ONLY,         /* a read-only filesystem, or write-protected media */
	SHCL_WRITE_IS_DIRECTORY,      /* the path names a directory */
	SHCL_WRITE_NOT_REGULAR,       /* something at the path that is not a regular file, such as a FIFO or a device */
	SHCL_WRITE_OTHER              /* anything else; errno says what */
} shcl_write_status;
// Textual name of a file status, the shcl_status_name of this enum, so
// logging one reads as a case rather than a number. NUL-terminated, static.
const char *shcl_file_status_name(shcl_file_status s);
// The write status's name as the other bindings print it, "Ok" to "Other".
const char *shcl_write_status_name(shcl_write_status s);
shcl_doc *shcl_load_file(const char *path, shcl_file_status *status);
shcl_doc *shcl_load_file_with(const char *path, shcl_strictness s, shcl_file_status *status);
// The read half on its own: the file's text, malloc'd and NUL-terminated (the
// caller frees it), with *len set; or NULL with the status saying why. A file
// past max_bytes is unreadable; 0 is no cap.
char *shcl_read_file(const char *path, size_t max_bytes, size_t *len, shcl_file_status *status);
shcl_save_result shcl_save_file(shcl_doc *d, const char *path, shcl_write_status *why);
shcl_save_result shcl_save_file_lossy(shcl_doc *d, const char *path, shcl_write_status *why);
// The temp-file-and-rename write the saves go through, for bytes that are not
// a document. 1 when it wrote, 0 when it failed, with *why saying why.
int shcl_write_file_atomic(const char *path, const char *data, size_t n, shcl_write_status *why);
// shcl_load_file_with, keeping the text for shcl_to_text_keep_lines.
shcl_doc *shcl_load_file_keep_lines(const char *path, shcl_strictness s, shcl_file_status *status);
// shcl_load_file_with, as the options describe. With migrate, the document is
// the file converted to this format in memory, for a program whose files may
// be older: shcl_find_format works out its format from its text and its
// mtime, and it goes through one step per format from there, as the format
// versions design doc's Reading and converting says. Its save goes through
// every check a save of a plain load does, over the file it read. The lines
// a step counts in lost count in shcl_lost_count, so a save that would write
// them canonical refuses as for any lost line. A file naming a newer
// format is parsed as it is, so its save is SHCL_SAVE_TOO_NEW.
shcl_doc *shcl_load_file_opts(const char *path, shcl_strictness s, shcl_load_options opts, shcl_file_status *status);
// shcl_save_file with shcl_to_text_keep_lines: *kept (when not NULL) is 1 when
// it kept the lines, 0 when it wrote the canonical form instead. A line the
// load dropped comes back as written when the lines are kept, so this refuses
// the way shcl_save_file does only when it would write canonical.
shcl_save_result shcl_save_file_keep_lines(shcl_doc *d, const char *path, int *kept, shcl_write_status *why);
// The save the options describe, with *kept as shcl_save_file_keep_lines sets
// it. The other three save calls come here. A save records what it wrote, so
// it is a write: not concurrent with another call on the document.
shcl_save_result shcl_save_file_with(shcl_doc *d, const char *path, shcl_save_options opts, int *kept, shcl_write_status *why);
// What shcl_read_named_schema found. NOT_FOUND and EMPTY are
// shcl_read_schema_ref's answers; the rest say why a named schema was not
// read. New values go on the end; the other bindings number them in this
// order.
typedef enum {
	SHCL_SCHEMA_GOOD,           /* the schema's text was read */
	SHCL_SCHEMA_NOT_FOUND,      /* no line names a schema */
	SHCL_SCHEMA_EMPTY,          /* a Schema line with nothing after the word */
	SHCL_SCHEMA_URL,            /* the line names a URL, which is not fetched */
	SHCL_SCHEMA_NETWORK_PATH,   /* on windows, a path starting with two slashes or backslashes, or with \??\, which names a network share or a device */
	SHCL_SCHEMA_FILE_NOT_FOUND, /* nothing at the path */
	SHCL_SCHEMA_IS_DIRECTORY,   /* the path names a directory */
	SHCL_SCHEMA_NOT_REGULAR,    /* something at the path that is not a regular file, such as a FIFO or a device */
	SHCL_SCHEMA_TOO_LARGE,      /* a file over 16 MiB */
	SHCL_SCHEMA_UNREADABLE      /* no permission, text that is not UTF-8, or another read error */
} shcl_schema_status;
// The schema status's name as the other bindings print it, "Good" to
// "Unreadable".
const char *shcl_schema_status_name(shcl_schema_status s);
// What shcl_read_named_schema gives back; shcl_named_schema_free gives back
// all of it. text, path and message are malloc'd and NUL-terminated, never
// NULL, with their lengths beside them, since a path from a file can hold a
// NUL. text is the schema's text when status is SHCL_SCHEMA_GOOD, else empty.
// path is where the line points: the path resolved from the config file's
// directory, or the URL or network path as written; empty when no line names
// one. line is the Schema line's number, 0 with none. message says why
// nothing was read, naming the path, and is empty for GOOD, NOT_FOUND and
// EMPTY.
typedef struct {
	shcl_schema_status status;
	char *text; size_t len;
	char *path; size_t path_len;
	size_t line;
	char *message; size_t message_len;
} shcl_named_schema;
// The schema a config file names on its Schema line, read the way `check`
// reads it. text is the config's text and file its path (NULL reads as ""),
// which only says where a relative path starts: the config file's directory,
// or the working directory when file has none, such as "-" for stdin. A URL
// is not fetched, and on windows neither is a network share or a device path.
// Only a regular file is read, and none over 16 MiB, so a line in a file
// someone else wrote cannot make a program wait on a FIFO or read a device
// until memory runs out.
shcl_named_schema shcl_read_named_schema(const char *text, size_t len, const char *file);
// Frees what an shcl_named_schema holds and zeroes it, so a second call is
// harmless.
void shcl_named_schema_free(shcl_named_schema *ns);
#endif

// Schema-driven generation (`shcl init --schema`): a commented, typed starter
// config from a schema document. Required paths are live (their `default`, or an
// empty value); optional paths are commented out; wildcard paths are listed in a
// trailing comment block. Prose the generator writes is `##` and a commented-out
// setting is `# `, so the two read apart; both are ordinary comments to the
// language, and nothing reads them back. A path whose last segment selects by
// value is written without that selector when it has a `default`, since a value
// after the selector would be ignored: `env(prod)` with `default: prod` is
// `env: prod`. The output loads clean and validates clean against the
// schema that produced it, both checked against the finished text, so a line
// that does not load, or a schema whose own `default` breaks its field's
// constraints, is a fault (V097) instead of a starter config that fails the
// first time it is checked; the faults go onto the schema document's
// diagnostics. A footer naming the format and pointing at the spec is
// written last unless no_banner; the flag is negative so passing 0 writes the
// footer. *ok is set to 1 on success, 0 if the schema has faults (V09x) - then
// the returned string is empty and nothing was kept. A schema with a load error
// of its own is a lone V099, as `init` refuses it. Bytes live in the schema's
// read arena; valid until shcl_free, or until shcl_reads_release. Generation
// faults from an earlier call on the same schema are dropped first, so the list
// describes this call; the schema's own diagnostics stay. A fault's message is
// valid until that next call drops it, or until shcl_free. A failed allocation
// goes to SHCL_OOM, as for any other call on a built document, once the call
// has given back what it held; it never returns text the self-check did not
// read.
shcl_str shcl_generate(shcl_doc *schema, int no_banner, int *ok);

// The info block shcl_generate writes at the bottom unless no_banner. Public
// because a program that creates a config file of its own writes the same
// block, and a second copy of a byte-for-byte contract drifts.
#define SHCL_GEN_BANNER \
	"##\n" \
	"## This config file format is SHCL.\n" \
	"## \"Simple Hierarchical Config Language\"\n" \
	"##    Format   3.0\n" \
	"##    Home     https://github.com/yottacore/shcl\n" \
	"##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n" \
	"##    Legal    SHCL is Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]. License: MIT. No warranty.\n" \
	"##\n"

// Canonical form (block layout, tabs, insertion order, minimal quoting). The
// returned bytes live in the document's read arena; valid until shcl_free, or
// until shcl_reads_release. The
// bytes may contain NUL - never hand them to a strlen-based API.
shcl_str shcl_to_canonical(shcl_doc *d);
// shcl_parse_with, keeping a copy of the text for shcl_to_text_keep_lines. The
// document is the same one shcl_parse_with gives; only that save differs.
shcl_doc *shcl_parse_keep_lines(const char *text, size_t len, shcl_strictness s);
// The text a save that keeps lines writes, and in *kept (when not NULL) whether
// it kept them. Each line the edits did not touch is the loaded text's own
// line, byte for byte; a changed value is written into its line; new lines are
// indented the way the lines around them are. The result has to reload as this
// document. When it does not, or the document was not loaded with
// shcl_parse_keep_lines or shcl_load_file_keep_lines, or it took a merge, this
// is shcl_to_canonical and *kept is 0. Same lifetime as shcl_to_canonical.
// The text goes in *text, and the answer is SHCL_SAVE_OK. A document from a
// newer format (shcl_newer_format) is SHCL_SAVE_TOO_NEW, as its save is, with
// *text empty and *kept 0, since a program that writes this text would write
// its lines by these rules. The message is the other bindings' "refusing to
// save: the document has lines from a newer format than this reader's;
// nothing written", with no path.
shcl_save_result shcl_to_text_keep_lines(shcl_doc *d, shcl_str *text, int *kept);

// Instance count at a path (0 when nothing matches).
size_t shcl_count(shcl_doc *d, const char *path, size_t plen);
// shcl_count with a status: SHCL_GOOD, SHCL_NOT_FOUND when the path matches
// nothing, or SHCL_BAD_PATH when it cannot be read as a path. A wildcard with
// no slots matches nothing, as in shcl_read_int_array.
shcl_read_usize shcl_read_count(shcl_doc *d, const char *path, size_t plen);
// Instance display values, in file order. Writes an arena-owned array to *out.
size_t shcl_instances(shcl_doc *d, const char *path, size_t plen, shcl_str **out);
// shcl_instances with a status, the way shcl_read_count has them. Unresolved
// wildcard slots stay "" as in shcl_instances, and still count as a match, as
// they do in shcl_read_count. values is arena-owned, like shcl_instances' list.
shcl_read_str_list shcl_read_instances(shcl_doc *d, const char *path, size_t plen);
// 1-based source line of the binding at a path, for consumer checks the
// schema cannot express. 0 when the path does not resolve to exactly one
// node, or the node was writer-built. Merged instances cite the first
// binding's line, matching diagnostics.
size_t shcl_line(shcl_doc *d, const char *path, size_t plen);
// shcl_line with a status: SHCL_GOOD, SHCL_NOT_FOUND when the path matches
// nothing, SHCL_MULTIPLE when it matches more than one node, as the typed reads
// say, or SHCL_BAD_PATH when it cannot be read as a path. A writer-built node is
// SHCL_GOOD with 0.
shcl_read_usize shcl_read_line(shcl_doc *d, const char *path, size_t plen);
// 1 when the single scalar value at a path was quoted in the source, so a
// consumer can tell a quoted plain string from a bare word that happens to
// spell a reserved one - `mode: "on"` against `mode: on`. 0 for anything that
// is not one scalar element (empty, a raw block, an array of other than one
// element, an unresolved or ambiguous path). A written value counts as quoted
// when a save would quote it. Sits beside shcl_line rather than in the read
// structs for the same reason shcl_raw_text does: C keeps those structs two
// fields wide.
int shcl_quoted(shcl_doc *d, const char *path, size_t plen);
// 1 when that single scalar value was a backtick value: raw text the program
// decodes itself, which SHCL hands back as written. A backtick value counts as
// quoted too. 0 for anything shcl_quoted gives 0.
int shcl_backtick(shcl_doc *d, const char *path, size_t plen);

// The field name at a path exactly as the author wrote it (case unfolded,
// outer quotes stripped), so a message can echo SYMBOLS when the file said
// SYMBOLS. Escape sequences stay as written too: a name is stored, compared
// and emitted with its escapes RESOLVED, so this is the one call that hands the
// source spelling back - which is what an as-authored accessor is for.
// Resolution mirrors shcl_line: empty when the path does not resolve to
// exactly one node. Merged instances keep the first binding's spelling; a
// writer-built node keeps the spelling the setter's path used.
// Borrowed from the document's own arena, so it outlives shcl_reads_release and
// is valid until shcl_free or shcl_compact - the name is stored, not built.
shcl_str shcl_authored_name(shcl_doc *d, const char *path, size_t plen);
// shcl_authored_name with a status, the way shcl_read_line has them:
// SHCL_MULTIPLE for a repeated field, SHCL_NOT_FOUND or SHCL_BAD_PATH otherwise.
// value is borrowed the same way.
shcl_read_str shcl_read_authored_name(shcl_doc *d, const char *path, size_t plen);
// The value at a path as written on its line: quotes and backticks kept,
// escapes as typed, a trailing comment off - `0x10` where shcl_read_int gives
// 16, `"8080"` where shcl_read_string gives 8080. A value with no one source
// line behind it reads as its display form: a raw block's content, a stacked
// list in brackets, a value a setter wrote. This is the other bindings' read
// `raw`, kept out of the read structs for the reason shcl_quoted is.
// Resolution mirrors shcl_line: empty when the path does not resolve to
// exactly one node. Lives in the document's read arena; valid until shcl_free,
// shcl_compact or shcl_reads_release.
shcl_str shcl_raw_text(shcl_doc *d, const char *path, size_t plen);
// shcl_raw_text with a status, the way shcl_read_line has them: SHCL_GOOD,
// SHCL_NOT_FOUND, SHCL_MULTIPLE for a repeated field, or SHCL_BAD_PATH. An empty
// value is SHCL_GOOD with "". Not shcl_read_raw, which reads a raw block.
shcl_read_str shcl_read_raw_text(shcl_doc *d, const char *path, size_t plen);
// What the value at a path is: scalar, array, raw block or empty, so a generic
// tool can pick its read without trying each. It answers from the stored form,
// so `x: [80]` is an array though a scalar read takes it. SHCL_KIND_EMPTY when
// the path does not resolve to exactly one node, as shcl_line gives 0;
// shcl_read_kind says which miss it was.
shcl_value_kind shcl_kind(shcl_doc *d, const char *path, size_t plen);
// shcl_kind with a status, the way shcl_read_line has them: SHCL_GOOD,
// SHCL_NOT_FOUND, SHCL_MULTIPLE for a repeated field, or SHCL_BAD_PATH. An
// empty value is SHCL_GOOD with SHCL_KIND_EMPTY, so a written `x:` and a
// missing field read apart.
shcl_read_value_kind shcl_read_kind(shcl_doc *d, const char *path, size_t plen);
// The kind's name as the other bindings print it, "Empty" to "Raw".
const char *shcl_value_kind_name(shcl_value_kind k);
// The plural shcl_line: 1-based source lines at a path, one per instance in file order, so a repeated field - the case that most wants a citable line - yields each instance's. An instance's line is the first that bound it, since a later line with the same name and value merges into it (H002) and adds no entry. Wildcard slots that did not resolve stay in the list as 0, and a writer-built node is 0, so indices keep matching shcl_count. Writes an arena-owned array to *out.
size_t shcl_lines(shcl_doc *d, const char *path, size_t plen, size_t **out);
// shcl_lines with a status, the way shcl_read_count has them. Unresolved
// wildcard slots stay 0 as in shcl_lines, and still count as a match. values is
// arena-owned, like shcl_lines' list.
shcl_read_usize_list shcl_read_lines(shcl_doc *d, const char *path, size_t plen);
// Child field names under a path, in file order, duplicates included - the
// "what keys are in this section?" question shcl_paths (deduplicated,
// path-shaped) cannot answer. An empty or whitespace-only path enumerates the
// top level. A path with several instances lists the children of each in
// turn, the way a dotted path reaches all of them. Names come back as stored;
// shcl_quote_segment makes one splice-safe in a path. Writes an arena-owned
// array to *out.
size_t shcl_children(shcl_doc *d, const char *path, size_t plen, shcl_str **out);
// shcl_children with a status, the way shcl_read_count has them. A node with no
// children is SHCL_GOOD with n 0, so an empty section and a missing one read
// differently. values is arena-owned, like shcl_children's list.
shcl_read_str_list shcl_read_children(shcl_doc *d, const char *path, size_t plen);
// Every field path in the document, in file order, deduplicated - a query
// recipe for tooling. A segment that is not bare-name-safe is emitted quoted
// and escaped - the form the path scanner accepts - so each path is a
// well-formed lookup path and nothing in the document is hidden. The
// instances of a repeated field share one path here, and shcl_instance_paths
// gives each its own, with an index. Returns the count; *out stays valid until
// shcl_free, or until shcl_reads_release.
size_t shcl_paths(shcl_doc *d, shcl_str **out);
// shcl_paths one instance at a time: every binding's path in file order, with
// `(i)` on each segment whose name repeats under its parent, so each path
// reads exactly one node and a repeated block is walked instance by instance.
// Segments are written as shcl_paths writes them. Returns the count; *out
// stays valid until shcl_free, or until shcl_reads_release.
size_t shcl_instance_paths(shcl_doc *d, shcl_str **out);
// shcl_instance_paths as a field list: each binding's path, name, value and
// line, in the same order. Returns the count; *out stays valid until shcl_free,
// or until shcl_reads_release.
size_t shcl_fields(shcl_doc *d, shcl_field **out);
// shcl_read_instances with each instance's path, name and line beside its
// value. The path is the one shcl_instance_paths writes for that node, so two
// instances with one value still get paths that read one each. An unresolved
// wildcard slot is an all-empty field, line 0. values is arena-owned, like
// shcl_read_instances' list.
shcl_read_field_list shcl_read_fields(shcl_doc *d, const char *path, size_t plen);
// shcl_read_children with each child's path, value and line beside its name,
// paths written as shcl_instance_paths writes them. An empty or
// whitespace-only path is the top level. values is arena-owned.
shcl_read_field_list shcl_read_child_fields(shcl_doc *d, const char *path, size_t plen);
// Quote one path segment so it can be spliced into a lookup path: a bare name
// passes through, anything else comes back quoted and escaped in the form the
// path scanner accepts. Splicing user-typed text into a path without this is
// path injection - a dotted name silently reads as nesting. Same spelling
// shcl_paths and the canonical emitter produce. Result lives in the
// document's read arena; valid until shcl_free, or until shcl_reads_release.
shcl_str shcl_quote_segment(shcl_doc *d, const char *name, size_t len);

shcl_read_i64  shcl_read_int(shcl_doc *d, const char *path, size_t plen);
shcl_read_f64  shcl_read_float(shcl_doc *d, const char *path, size_t plen);
shcl_read_bool shcl_read_bool_(shcl_doc *d, const char *path, size_t plen);
shcl_read_dt   shcl_read_datetime(shcl_doc *d, const char *path, size_t plen);
shcl_read_str  shcl_read_string(shcl_doc *d, const char *path, size_t plen);
shcl_read_str  shcl_read_raw(shcl_doc *d, const char *path, size_t plen);
shcl_read_str  shcl_read_raw_info(shcl_doc *d, const char *path, size_t plen);

// The unit a duration or size read gives a bare number, when the field name
// gives none; the NONE value asks for none. SHCL_SIZE_KILO to SHCL_SIZE_TERA
// are powers of 1024 unless the read asks for decimal; KIBI to TEBI always are.
typedef enum { SHCL_DURATION_NONE, SHCL_DURATION_MILLIS, SHCL_DURATION_SECONDS, SHCL_DURATION_MINUTES, SHCL_DURATION_HOURS, SHCL_DURATION_DAYS } shcl_duration_unit;
typedef enum { SHCL_SIZE_NONE, SHCL_SIZE_BYTES, SHCL_SIZE_KILO, SHCL_SIZE_MEGA, SHCL_SIZE_GIGA, SHCL_SIZE_TERA, SHCL_SIZE_KIBI, SHCL_SIZE_MEBI, SHCL_SIZE_GIBI, SHCL_SIZE_TEBI } shcl_size_unit;
// The unit a value spelling names (ms s m h d; B KB kB MB GB TB KiB MiB GiB
// TiB, letter case read), or the NONE value; and the spelling back, "" for
// NONE. Static strings.
shcl_duration_unit shcl_duration_unit_from_spelling(const char *s, size_t n);
shcl_size_unit shcl_size_unit_from_spelling(const char *s, size_t n);
const char *shcl_duration_unit_spelling(shcl_duration_unit u);
const char *shcl_size_unit_spelling(shcl_size_unit u);
// A duration in whole milliseconds: `500ms`, `30s`, `1h 30m`, `2d`. A bare
// number takes its unit from the field name when the name ends in one
// (`timeout-ms`, `delay_seconds`), else from unit, and is BAD_TYPE with
// neither. A size in whole bytes the same way: `512MB`, `1.5 GiB`.
shcl_read_i64  shcl_read_duration(shcl_doc *d, const char *path, size_t plen, shcl_duration_unit unit);
shcl_read_i64  shcl_read_size(shcl_doc *d, const char *path, size_t plen, shcl_size_unit unit, int decimal);

shcl_read_i64_arr  shcl_read_int_array(shcl_doc *d, const char *path, size_t plen);
shcl_read_f64_arr  shcl_read_float_array(shcl_doc *d, const char *path, size_t plen);
shcl_read_bool_arr shcl_read_bool_array(shcl_doc *d, const char *path, size_t plen);
shcl_read_dt_arr   shcl_read_datetime_array(shcl_doc *d, const char *path, size_t plen);
shcl_read_str_arr  shcl_read_string_array(shcl_doc *d, const char *path, size_t plen);

// Copy-out reads, for a caller that keeps what it reads and would rather not
// have to call shcl_reads_release. Each leaves the read arena as it found it.
// shcl_read_string_to writes at most cap - 1 bytes and a NUL, like snprintf,
// and sets *len to the whole length, so *len >= cap means the buffer was
// short. The value can hold a NUL, so go by *len. A plain single-string read
// never needed this; one of an array's joined text did.
// The array forms copy the first cap values into out, and the per-slot
// statuses into slots unless it is NULL, and set *n to the whole count, so
// *n > cap means the buffers were short. A string element, and a datetime's
// fraction digits, point into the document itself, valid until shcl_free or
// shcl_compact, not into the read arena. The return is the status the plain
// read gives.
shcl_status shcl_read_string_to(shcl_doc *d, const char *path, size_t plen, char *buf, size_t cap, size_t *len);
shcl_status shcl_read_int_array_to(shcl_doc *d, const char *path, size_t plen, int64_t *out, shcl_status *slots, size_t cap, size_t *n);
shcl_status shcl_read_float_array_to(shcl_doc *d, const char *path, size_t plen, double *out, shcl_status *slots, size_t cap, size_t *n);
shcl_status shcl_read_bool_array_to(shcl_doc *d, const char *path, size_t plen, int *out, shcl_status *slots, size_t cap, size_t *n);
shcl_status shcl_read_datetime_array_to(shcl_doc *d, const char *path, size_t plen, shcl_datetime *out, shcl_status *slots, size_t cap, size_t *n);
shcl_status shcl_read_string_array_to(shcl_doc *d, const char *path, size_t plen, shcl_str *out, shcl_status *slots, size_t cap, size_t *n);

// Give back everything the read calls have handed out. Every result from a read
// - shcl_read_*, shcl_children, shcl_paths, shcl_instance_paths, shcl_fields, shcl_comments, shcl_instances, shcl_lines,
// shcl_quote_segment, shcl_to_canonical, shcl_generate - is invalid after this; the document itself is untouched
// and stays readable, so the next read works normally. Optional: leave it alone
// and results live until shcl_free, which is the documented contract and what a
// read-once consumer wants. A process polling the same document in a loop calls
// it between passes so the memory does not climb.
// It levels off rather than going to zero: the largest block stays, so the next
// pass writes into it instead of asking the system again. The resting cost
// after this call is therefore the size of the biggest single result the
// process has ever taken - a shcl_to_canonical of a 100 MiB document leaves
// about that much held until shcl_free.
void shcl_reads_release(shcl_doc *d);
// The write-side counterpart. A write goes into a bump arena and the value it
// replaced stays there until shcl_free, so a process rewriting one field in a
// loop grows by a few dozen bytes per write, and a removed node's storage goes
// the same way. A merge is the case that makes this matter: folding a layer
// rebuilds every parent it touches, so a process merging in a loop grows by
// hundreds of kilobytes a call, not dozens of bytes.
// Compaction rebuilds the document into fresh arenas holding only what it now
// contains - same content, same diagnostics, same lost count, same strictness -
// and gives the old ones back.
// Every read result is invalid after it, as after shcl_reads_release. Optional,
// for a long-running writer; a write-once consumer never needs it. On an
// allocation failure the document is left as it was.
void shcl_compact(shcl_doc *d);

// Convenience tier: the value, or the call-site fallback unless the read is Good
// - so a missing/empty/bad/ambiguous read cannot masquerade as a real zero. The
// string/datetime/raw and array reads keep the shcl_read_* status tier above.
// `_or` means "with a fallback" in every binding, so a routine ported between
// two of them cannot keep the call name while changing which tier it uses.
int64_t shcl_get_int_or(shcl_doc *d, const char *path, size_t plen, int64_t def);
int64_t shcl_get_duration_or(shcl_doc *d, const char *path, size_t plen, shcl_duration_unit unit, int64_t def);
int64_t shcl_get_size_or(shcl_doc *d, const char *path, size_t plen, shcl_size_unit unit, int decimal, int64_t def);
double  shcl_get_float_or(shcl_doc *d, const char *path, size_t plen, double def);
int     shcl_get_bool_or(shcl_doc *d, const char *path, size_t plen, int def);

// --- Tokenizer: a line's lexical spans, and the 2.x migration ---------------
// The one reader of a line's parts, made public so a tool can see the spans
// the parser sees (`shcl tokens`). Every field is a byte offset into the text
// that was tokenized; nothing is copied. A piece is quoted only when its first
// character is a quote and the matching quote is the last thing before the
// piece ends; SHCL_QUOTE_OPEN is a piece that began with a quote it never
// closed, kept literally, quotes and all. SHCL_QUOTE_BACKTICK is a raw value,
// read as written: value elements only.
typedef enum { SHCL_QUOTE_NONE, SHCL_QUOTE_SINGLE, SHCL_QUOTE_DOUBLE, SHCL_QUOTE_BACKTICK, SHCL_QUOTE_OPEN } shcl_quote;
// One piece of the text: byte offsets of its content. For a quoted piece the
// quotes sit just outside the span; for an open or bare piece the span is
// the trimmed text itself.
typedef struct { size_t start, end; shcl_quote quote; } shcl_piece;
// One path segment: its name, an optional `[selector]` body, and whether the
// name was the bare `*` wildcard (lookups only).
typedef struct { shcl_piece name; shcl_piece selector; int has_selector; int star; } shcl_seg_tok;
// The spans of one line, or of one lookup path. Each call clears and reuses
// it, and the two arrays grow in the read arena of the document passed on
// that call. Zero it before its first use, before handing it a different
// document, and after shcl_free, shcl_compact or shcl_reads_release on the one
// it last used; the arrays die with that arena. cap is the caller's element cap (0 = none):
// the scan stops as soon as the value holds more elements than this, and
// capped says it did, with elements then incomplete. cap is kept across calls.
typedef struct { // NOLINT(clang-analyzer-optin.performance.Padding): each flag sits beside the field it guards
	shcl_seg_tok *segments; size_t nseg;
	int has_sep; size_t sep;          // the separator (`:` on a line, `=` in --set); none when the path ran to the end or into a comment
	size_t value_start, value_end;    // everything after the separator up to the comment, trimmed
	shcl_piece *elements; size_t nelem; // the value's comma-separated pieces, empty ones included, each trimmed; for a bracket array, the pieces between the brackets
	int has_array; size_t array;      // the `[` that opens a bracket array, when the value is one
	int has_array_fault; size_t array_fault_at; const char *array_fault_why; // where a bracket array stops being well formed, and why (E019)
	int has_comment; size_t comment;  // the `#` that opens a trailing comment
	int has_fault; size_t fault_at; const char *fault_why; // where the path stopped making sense, and why (E014 as a whole)
	int has_misspelled; size_t misspelled; // the first bare name that breaks the spelling rule but still reads, such as `404` or `user name` (E014, level held open)
	int has_bracket_selector; size_t bracket_selector; // the first selector written in brackets, `x[a]`, the old spelling (E029); its body is read as a selector all the same
	size_t cap; int capped;
	int has_glued; size_t glued;      // a `#` that opened a comment against a bare piece's text (H008): `http://h/#frag`, or `#fff` where the piece is empty
	size_t seg_cap, elem_cap;         // storage bookkeeping
	const void *arena;                // the read arena the two arrays live in
} shcl_tokens;
// Which spelling the tokenizer reads: the current rules, or the 2.x rules for
// shcl_migrate only.
typedef enum { SHCL_RULES_CURRENT, SHCL_RULES_V2 } shcl_rules;
// Tokenize one line (sep ':') or one lookup path (path: the bare `*` name
// wildcard is admitted, and a `#` in a selector body opens no comment); text
// is the line after its indent, or the path.
void shcl_tokenize(shcl_doc *d, const char *text, size_t len, char sep, int path, shcl_rules rules, shcl_tokens *out);
// The value half alone: everything from `from` on, split into pieces, with
// the comment found on the way.
void shcl_tokenize_value(shcl_doc *d, const char *text, size_t len, size_t from, shcl_rules rules, shcl_tokens *out);
// How many elements the value holds: a quoted piece counts even when empty
// ("" is a real element), an empty bare slot does not.
size_t shcl_tokens_element_count(const shcl_tokens *t);
// The format major the info block names. It moves with the format, not with
// the header: a file says which rule set it was written for, and nothing else
// does. SHCL_FORMAT_LINE_HEAD is what shcl_migrate matches to find the line,
// so a later major can still read an older file's number. The banner's Syntax
// link names the tag that opened this major, and moves with it.
#define SHCL_FORMAT_MAJOR 3
#define SHCL_FORMAT_LINE_HEAD "##    Format   "
#define SHCL_FORMAT_LINE "##    Format   3.0"
// The format minor. A minor adds syntax, and a file of an older minor of the
// same major reads the same under it.
#define SHCL_FORMAT_MINOR 0
// The start of the stamp a save writes, up to the format's name, and the
// whole stamp for this format. Its read takes `3` as beta1's row wrote it,
// `3.0`, and a pin such as `3.0-a37`, as it does after SHCL_FORMAT_LINE_HEAD.
#define SHCL_STAMP_HEAD "## SHCL format "
#define SHCL_STAMP_LINE "## SHCL format 3.0"
// Every format shcl knows, oldest first, as {name, format} rows. A format's
// own row comes first, and the rows after it name the other spellings it goes
// by: each dev snapshot a consumer pinned, by its commit's first 3
// characters, reads as the pin format it falls in. The order is the order the
// formats were published in. A release before 3.0 is named for the earliest
// version that read it, and pre-releases fold into their release.
#define SHCL_FORMAT_NAME_COUNT 19
extern const char *const shcl_format_names[SHCL_FORMAT_NAME_COUNT][2];
// Whether from takes name, NUL-terminated: a name in shcl_format_names, or
// the major of one alone, such as `2`. Every call that takes from refuses any
// other name, a newer format's and a pin no row has included, and converts
// nothing, since a mistyped name read as no from would quietly do something
// else. NULL is none, and is no name.
int shcl_known_format(const char *name);
#define SHCL_MIGRATED_LINE "##    Migrated from SHCL 2.x."
// The start of a line naming the file's schema, written like the Format line,
// for check and for editors: `##    Schema   ./app.schema.shcl`.
#define SHCL_SCHEMA_LINE_HEAD "##    Schema   "

// What shcl_migrate produced, and what it could not keep. text is
// malloc'd and NUL-terminated, the caller frees it, len is its length, and it
// may hold NUL if the input did. current: the file already names its format,
// so there was nothing to migrate and text is the input. ambiguous: pieces
// both rule sets read cleanly and differently, such as `a,b` or an escape,
// runs of lines one rule set reads as a raw body and the other as fields, and
// a raw body 1.0 to 2.0 read with its shared indent taken off or closed early,
// which nothing can decide between, left as written. A backslash pair 2.x
// resolved is one of them, as in `"C:\\new"`. Also a comma list whose commas
// cut a backtick, paren, bracket or brace pair in 2, such as `sma(close, 10)`,
// which 2.x split and nobody meant split. That is the only kind when from named the
// file's format, and then text is the input. lost: lines 2.x bound a value on that nothing binds now, since
// there is no 3.0 spelling to move to: bracket text after the colon, a
// selector holding a comma, which matched an array value, and a comma list
// with lines under it (E028 in brackets). Also a quoted name with a backslash
// pair, which 1.2 read as typed and 2.0 resolved, so it is kept as written
// where the format isn't found, as in shcl_migrate, and a selector 1.0 or 1.1
// matched otherwise. unfinished: the migration couldn't finish, so
// shcl_migrate left the version line off: ambiguous is nonzero, or a raw block
// never closes under either rule set, where the line would be one more line
// of its content. A program that writes the version line itself after
// shcl_migrate_unstamped leaves it off too, or the next run takes the file as
// current. bad_from: from names no format shcl_known_format takes, such as
// `1.2` or `2.0.0`, so nothing was converted: text is the input, and
// unfinished is set.
typedef struct { char *text; size_t len; int current; size_t ambiguous; size_t lost; int unfinished; int bad_from; } shcl_migration;

// Rewrite a document written under the 2.x lexical rules so this parser reads
// the same tree; everything the two rule sets agree on comes through as
// written. from, a NUL-terminated format name or NULL for none, names the
// format the file was written in, read as shcl_upgrade reads it, which is the
// only thing that can settle the spellings the two rule sets read
// differently. The rewrite is that format's step: from 1.0 to 2.0, the 2.x
// rewrite with that format's reads of a quoted name and a selector, and from
// 3.0-1f8 to 3.0-a37, that pin's. A backslash pair 2.x resolved is written as
// the text 2.x read. Without from, a quoted name with one stays as written
// and counts in lost, and without from or a Format line, a raw body 1.0 to
// 2.0 read otherwise stays as typed and counts in ambiguous. A name no format
// has, such as `1.2`, is no from. A
// format whose steps rewrite nothing, and a newer one, leave the file
// untouched, and so does a pin's when the file's stamp names this format
// whole, which is what a rewrite from a pin names. A stamp naming a newer
// format leaves it untouched too, whatever from names.
// An allocation failure inside it frees its own working memory before SHCL_OOM
// runs, so a hook that longjmps out is not left holding the two arenas.
shcl_migration shcl_migrate(const char *text, size_t len, const char *from);
// shcl_migrate without the version line or the migrated note, for a program
// that writes SHCL_GEN_BANNER itself, which includes the version line. The
// next run can tell the result is current only once that is written.
shcl_migration shcl_migrate_unstamped(const char *text, size_t len, const char *from);
// The format major a document's `##    Format   N` line names, read the way
// shcl_migrate reads it, or -1 when no line names one, which is every 2.x file
// and a current one written without the info block, and when the line names
// no number; shcl_read_format_version tells those apart. shcl_migrate hands a
// file back untouched exactly when this is SHCL_FORMAT_MAJOR or more, so a
// program can ask before it rewrites anything. Digits past 32 bits read as
// UINT32_MAX, a format newer than this one.
int64_t shcl_format_version(const char *text, size_t len);
// shcl_format_version with a status: SHCL_GOOD with the major, SHCL_NOT_FOUND
// when no line names a format, SHCL_EMPTY for a Format line with nothing after
// the word, or SHCL_BAD_TYPE for one whose number does not read, such as
// `##    Format   3x`, so an unstamped file and a damaged stamp read apart.
// value is 0 unless SHCL_GOOD. The load's H006 hint comes from this same
// reading, and quotes the number as written. Only a stamp shcl has written,
// or one naming a newer format, counts (2026120908123388).
shcl_read_i64 shcl_read_format_version(const char *text, size_t len);
// The format a text was written in, by its stamp, *mtime in Unix seconds,
// and its tells, as the 4 steps of the format versions design doc's Finding a
// file's format give it: a name from shcl_format_names, or NULL for a stamp
// naming a newer format than this reader's. Only a stamp shcl has written
// counts (2026120908123388). `3.0` settles it, and beta1's `Format 3` names
// only a major, and leaves every format of that major. Any other stamp, such
// as `2.0` or `3.0-a37`, is no stamp. The mtime then takes off every format first
// written after it, counted from the day before, so the writer's time zone
// doesn't matter. It doesn't take off an older format, since a program pinned
// to an old shcl still writes one. An mtime that would take off every format
// is ignored, which covers one before any format existed and one older than
// the stamp. Of the formats left, the one whose rules refuse the fewest of the
// text's tells is the answer, and a tie goes to the newest, so a text without
// tells reads as the newest format left. Text from no file passes NULL.
const char *shcl_find_format(const char *text, size_t len, const int64_t *mtime);
// The schema a document's `##    Schema   REF` line names: a path, or a URL
// for an editor to fetch, as a pointer into text with its length in *ref_len.
// NULL when no line names one, and when the only Schema line names nothing;
// shcl_read_schema_ref tells those apart. The first line naming one wins, and
// one inside a raw body is that block's content, as with the Format line.
// Either line may be indented, since the formatter indents a comment to the
// field below it. A relative path is the caller's to resolve, from the config
// file's directory.
const char *shcl_schema_ref(const char *text, size_t len, size_t *ref_len);
// shcl_schema_ref with a status: SHCL_GOOD with the reference, SHCL_NOT_FOUND
// when no line names a schema, or SHCL_EMPTY when a Schema line has nothing
// after the word, so an unstamped file and a damaged line read apart. Any
// other text is a reference, whether or not it leads anywhere. value points
// into text, and is empty unless SHCL_GOOD.
shcl_read_str shcl_read_schema_ref(const char *text, size_t len);

// What shcl_upgrade made of a document, and shcl_upgrade_file of a file.
// shcl_upgraded_free gives back all of it. text is malloc'd and
// NUL-terminated, len its length: the fresh file's text, or the input when
// current, ambiguous or errors_left. current: the input loads with no error
// under these rules and, with from, migrates to the same text and names no
// older format, or its stamp names this format whole, so it is left as it is.
// A file stamped beta1's `Format 3` is current when shcl_find_format finds it
// to be 3.0-9ef or later, unless from names an older format and it loads with
// an error.
// format: the format the input was written for, which goes in the backup's
// name: what its Format line names, else 2. ambiguous: as shcl_migration's;
// nonzero means the text reads two ways and nothing is written. lost: lines
// and values of the input the fresh text does not carry over, the ones 2.x
// bound that nothing binds now and the ones the load of the migrated text
// drops. The backup still has them. diagnostics: the input's load, whose
// shcl_diag_* calls give what it found, which is why it needed the upgrade
// unless it loaded clean and from said it reads otherwise; NULL when current.
// backup: where shcl_upgrade_file put the original, malloc'd; NULL from
// shcl_upgrade, and when nothing was written. errors_left, errors_left_n:
// with from, the input's lines still in error once converted, malloc'd (NULL
// when none), and with from or without, a line the old format refused, where
// these rules open or close a raw block on it and that format didn't, or the
// other way, alone, and without from or a Format line, in a file found to be 1.0 to 2.0, a scalar's line where the rewrite gives it a list of it alone under the same parent, as a `*` list of `x` beside `k: x`, since those formats read the 2 as one instance, and in a file found to be older than 3.0-9ef, with or without from, an index line that counted 2 equal blocks or lists as 2, which are one from the line that makes them equal now, and a field line beside a `- ` item under one parent that these rules give E001 and that format read, as `c: 1` after `* a`, and in a file found to be 3.0-9ef, every line these rules give E001, since 3.0-9ef kept its field, as `srv(0).tls: on` after `- web`;
// any means nothing is written and text is the input, since the
// next run with from would take the fresh text for that format again.
// bad_from: from names no format shcl_known_format takes, such as `1.2` or
// `2.0.0`, so nothing was converted and text is the input; current is 0,
// since nothing said the file needs nothing.
typedef struct {
	char *text; size_t len;
	int current;
	uint32_t format;
	size_t ambiguous;
	size_t lost;
	shcl_doc *diagnostics;
	char *backup;
	size_t *errors_left; size_t errors_left_n;
	int bad_from;
} shcl_upgraded;
// A config file written for an older format, made over for this one: the
// input run through shcl_migrate_unstamped, then saved keeping its lines, so
// each line, blank ones included, stays where it was. With banner, the info
// block `init` writes goes at the end in place of an old one there. Without,
// an old one comes off as shcl_set_banner(d, 0) takes it, and the text ends
// with the stamp every save writes. Where the lines can't
// be kept, or keeping them keeps an error, it is written the way `fmt` writes
// it. A whole block above the first field stays, so a file with its block
// at the top comes out with 2, both naming this format. This and a save with
// shcl_save_options' banner are the library calls that write the block. A file
// whose stamp names this format whole comes back current
// and untouched, and so does one that loads with no error under these rules,
// since a program calling this on every start must never rewrite a good file.
// from names the format the file was written in, by a name in
// shcl_format_names or a major alone, NUL-terminated, read as a stamp naming
// it would be, in place of the file's stamp and what shcl_find_format reads
// off it; NULL for none. A name shcl_known_format refuses, such as `1.2`, a
// newer format's or a pin no row has, converts nothing and sets bad_from. A
// stamp naming a newer format leaves the file alone.
// With a 2.x or older format, a file that loads clean is still made over when
// migrate would change it, as it would `p: a,b`, an array under 2.x and one
// string now. One it would not change that names an older format gets this
// format on that Format line, and nothing else. A file naming this major that
// loads with an error is taken as that format, as with a beta of 3.0 that
// wrote 2.x lines, and one that loads clean is left alone. With a pin, a file
// that loads clean is made over too, unless its stamp names this format whole,
// which is what the made-over file names. With from, any file is made over
// only when the fresh text loads clean; when it wouldn't, errors_left names
// the lines still in error. Pass from only for a file known to be old, never
// on every start: a file this format wrote that picks up an error later would
// be read by the old rules too.
//
// Without from, the file's format is shcl_find_format's, from the text
// alone, and only a format whose steps to this one rewrite anything gets made
// over: one from 3.0-9ef on is current, its errors kept as typed, as a load
// with migrate keeps them, but for an E001 line in one from 3.0-9ef, which errors_left names. One from 3.0-1f8 to 3.0-a37 goes through that
// format's step rather than shcl_migrate_unstamped, and is made over even when
// it loads clean, since `"x\ty"` loads clean now and held a tab then. One from
// 1.0 to 2.0 goes through the 2.x rewrite with that format's reads of a quoted
// name and a selector. A file stamped beta1's
// `Format 3` or a pin is read the same way, and the made-over file's Format
// line names this format whole.
// shcl_upgrade_dated takes the file's mtime too.
shcl_upgraded shcl_upgrade(const char *text, size_t len, const char *from, int banner);
// shcl_upgrade, with mtime for shcl_find_format: the file's, in Unix seconds,
// or NULL for text from no file. shcl_upgrade_file passes the file's.
shcl_upgraded shcl_upgrade_dated(const char *text, size_t len, const int64_t *mtime, const char *from, int banner);
// Frees what an shcl_upgraded holds and zeroes it, so a second call is
// harmless.
void shcl_upgraded_free(shcl_upgraded *up);
// The first line of text, read from a file with mtime in Unix seconds, that
// was written for an older format and reads differently in this one, so a save
// that stamps the file as this format without converting it would change what
// it says. Only a file whose stamp or mtime rules this format out counts as
// older here, as the first 2 of shcl_find_format's steps do, so a file with no
// stamp and a recent mtime, whose tells alone point at an older format, has
// none. 0 too when shcl_upgrade_dated without from leaves the text as it is, or
// changes only its stamp, block or layout. That covers a file found to be
// 3.0-9ef or later with no line it names, and a 1.x or 2.0 file that loads
// clean. A line errors_left names is the answer, else the first line the load
// with migrate rewrites. A text that reads 2 ways names the first line the
// conversion with its format given as from rewrites, or line 1. A save of a
// document loaded from such a file refuses with SHCL_SAVE_OLD_FORMAT, as
// shcl_to_text_keep_lines does, and `shcl` refuses its --write
// (2026120215010501).
size_t shcl_unconverted_line(const char *text, size_t len, const int64_t *mtime);
// The name a config file's backup gets:
// `NAME_backup_YYYYmmDD-HHMMSS_format-vN.EXT`, in local time, with N the
// format the file was written for. The tag goes before the last dot of the
// file name, or on the end when it has none, and a leading dot is part of the
// name. SHCL_TEST_CLOCK stands in for the clock, as in a setter's note.
// malloc'd; the caller frees it.
char *shcl_backup_file_name(const char *file, uint32_t format);
#ifndef SHCL_NO_FILE_IO
// Why shcl_upgrade_file or shcl_write_backup wrote nothing, or not all of it.
// Each failure also hands back a message, malloc'd, worded as the other
// bindings word the error.
typedef enum {
	SHCL_UPGRADE_OK,
	SHCL_UPGRADE_NOT_FOUND,    // nothing at the path
	SHCL_UPGRADE_AMBIGUOUS,    // the file does not say which rules it was written for, and some of it reads two ways; from settles it. Or a comma sits inside a backtick, paren, bracket or brace pair, which 2.x split there, and only a look settles that
	SHCL_UPGRADE_BACKUP_TAKEN, // something is already at the backup's name; it is never written over
	SHCL_UPGRADE_IO,           // a read or write failed; the message names the file, and *why says why
	SHCL_UPGRADE_ERRORS_LEFT,  // with from, the fresh text would still have an error on the lines errors_left names, or a line the old format refused opens or closes a raw block it didn't
	SHCL_UPGRADE_BAD_FROM      // from names no format shcl_known_format takes (shcl_upgraded's bad_from)
} shcl_upgrade_error;
// Keep text, the bytes last read from file, under shcl_backup_file_name,
// before something replaces them. The create is exclusive, so an earlier
// backup or anything else at the name is never written over, and the copy is
// synced before this returns. It is born private, then given the original's
// group and mode (on windows its DACL), so a private config never has a
// readable copy. *name gets the backup's name, malloc'd, on success; on a
// failure *message (when not NULL) gets why. The caller frees both. A file
// that isn't there is SHCL_UPGRADE_NOT_FOUND, and a directory or a FIFO is
// SHCL_UPGRADE_IO, as from shcl_upgrade_file.
shcl_upgrade_error shcl_write_backup(const char *file, const char *text, size_t len, uint32_t format, char **name, char **message, shcl_write_status *why);
// shcl_upgrade on a file, for a program to call when it starts, before its
// load. A file that needs it is kept under shcl_backup_file_name by
// shcl_write_backup, then the fresh text replaces it through
// shcl_write_file_atomic, so the path always holds one or the other. A file
// shcl_upgrade finds current is not written at all, and also neither is one
// that changed after it was read, that reads two ways, or that errors_left
// says would still have an error. Opt-in on purpose: a program that keeps its
// own backups has no need of it. On success *out is filled, its backup naming
// the copy when one was made, and its text is what the path now holds. On a
// failure *out is left empty but for ambiguous, which has the count for
// SHCL_UPGRADE_AMBIGUOUS, and errors_left for SHCL_UPGRADE_ERRORS_LEFT, and
// *message (when not NULL) gets why. Either way shcl_upgraded_free(out) is
// safe, and the caller frees the message.
shcl_upgrade_error shcl_upgrade_file(const char *path, const char *from, int banner, shcl_upgraded *out, char **message, shcl_write_status *why);
#endif

// --- Writer: typed emit, defaults, comments, structural edits ---------------
// The reverse of the reads. Each setter builds the canonical stored text for a
// typed value and places it at a path (creating intermediate nodes). New values
// are copied into the arena, so the caller's buffers need not outlive the call.
// Every setter returns SHCL_SET_OK when the write applied. Any other value
// means nothing was written, and names why: the path's reason when the path
// is wrong, as shcl_check_set_path gives it, else the value's. A step of the
// path that matches more than one field is SHCL_SET_MULTIPLE, since the read
// after the write would say Multiple; `port(0)` or `site(1).root` picks one.
// A _default form writes unless the field already reads as its type, and on
// a path whose value reads it gives what the plain setter would. Worth
// checking rather than assuming: an ignored refusal means the save that
// follows writes a document missing the edit, and reports success doing it. SHCL_SET_OK is 0, so test `!= SHCL_SET_OK`, never `!`.
shcl_doc *shcl_new(void); // an empty document (start point for generation), or NULL on an allocation failure
int shcl_exists(shcl_doc *d, const char *path, size_t plen);       // 0/1
// shcl_exists with a status: SHCL_GOOD when it is 1, SHCL_NOT_FOUND when the
// path reaches no real node, or SHCL_BAD_PATH when it cannot be read as a path.
shcl_read_bool shcl_read_exists(shcl_doc *d, const char *path, size_t plen);
// Lines kept as written beside a node stay where they were, and a field opened
// only by the lines under it goes with the last of them. A removed node's
// storage is not reclaimed until shcl_compact or shcl_free.
size_t shcl_remove(shcl_doc *d, const char *path, size_t plen);    // count deleted
// shcl_remove with a status: SHCL_GOOD, SHCL_NOT_FOUND when the path reaches no
// real node, or SHCL_BAD_PATH when it cannot be read as a path, which removes
// nothing.
shcl_read_usize shcl_try_remove(shcl_doc *d, const char *path, size_t plen);
// Text holding a line break is SHCL_SET_BAD_COMMENT.
shcl_set_status shcl_set_comment(shcl_doc *d, const char *path, size_t plen, const char *text, size_t tlen);
// The comment lines above the node(s) at a path, the ones shcl_clear_comments
// takes, in file order, each from its `#` on. A program can tell its own
// comment from one a user wrote there, and shcl_set_comment puts a line it gave
// back as it was. Returns the count, 0 when the path reaches nothing; *out
// stays valid until shcl_free, or until shcl_reads_release.
size_t shcl_comments(shcl_doc *d, const char *path, size_t plen, shcl_str **out);
// shcl_comments with a status, the way shcl_try_remove has them. A node with no
// comment above it is SHCL_GOOD with n 0. values lives as long as *out above.
shcl_read_str_list shcl_read_comments(shcl_doc *d, const char *path, size_t plen);
// Take off the comment lines above the node(s) at a path, the ones
// shcl_set_comment adds to, so a comment can be replaced rather than stacked.
// Those are the lines the load put between the node and the binding line
// before it, so a heading written for a group of fields goes too, back to a
// line kept as written for being malformed. That line stays, and so do the
// comments above it, which are its own. A comment on the node's own line stays
// too. Returns how many lines came off, 0 when the path reaches nothing.
size_t shcl_clear_comments(shcl_doc *d, const char *path, size_t plen);
// shcl_clear_comments with a status, the way shcl_try_remove has them. A node
// with no comment above it is SHCL_GOOD with 0.
shcl_read_usize shcl_try_clear_comments(shcl_doc *d, const char *path, size_t plen);
// Put the info block (SHCL_GEN_BANNER) at the end of the document, or with on
// 0 just take it off. An old block comes off first, found by its "This config
// file format is SHCL." line, never by its links or Legal line, which a later
// release may word differently. It runs from the lone "##" above that line to
// the next one, so a "##" comment of the file's own stays, even written right
// against it. A version line shcl_migrate stamped, or a stamp outside a block, comes off too, with the note
// under it. Both are looked for in the footer and above every field but the
// first one and its first child down, since a field added below one by hand
// takes it as its comment, and among the lines indented under a field that
// no field below takes. A line in an old block that the block does not
// write is the author's, such as a Schema line, and stays where the block was.
// With on, a block that already ends the file as this release writes it stays
// as it is, the author's lines in it too. A block at the top of the file is
// left alone. A dotted first line hangs it on its last name, which a saved
// file writes as the first field's first child, so a block there is left alone
// too, however it got there. A lone Format line or stamp there comes off with on, since
// the new block names the format. A kept block's Format line or stamp is set to this format too, since it
// reads first. A save adds the block only when shcl_save_options' banner asks;
// this is for a program that wants it in a file it writes. Returns how many old blocks came
// off.
size_t shcl_set_banner(shcl_doc *d, int on);
shcl_set_status shcl_set_empty(shcl_doc *d, const char *path, size_t plen);
// Whether a setter could write at this path, and why not when it could not,
// so a consumer's error message need not guess. SHCL_SET_OK means the same
// validation the setters run would pass. Probes only; never creates. It gives
// only the path reasons, SHCL_SET_BAD_PATH to SHCL_SET_UNDER_ARRAY. A setter
// can still refuse its value on an OK path, and its own status says why.
shcl_set_status shcl_check_set_path(shcl_doc *d, const char *path, size_t plen);
// The status's name as the other bindings print it, "Ok" to "RawBlock".
const char *shcl_set_status_name(shcl_set_status s);

shcl_set_status shcl_set_int(shcl_doc *d, const char *path, size_t plen, int64_t v);
// A NaN or infinite float is SHCL_SET_NOT_FINITE, from the array form too.
shcl_set_status shcl_set_float(shcl_doc *d, const char *path, size_t plen, double v);
shcl_set_status shcl_set_bool(shcl_doc *d, const char *path, size_t plen, int v);
shcl_set_status shcl_set_string(shcl_doc *d, const char *path, size_t plen, const char *s, size_t slen);
// A datetime the reader would refuse is SHCL_SET_BAD_DATETIME.
shcl_set_status shcl_set_datetime(shcl_doc *d, const char *path, size_t plen, const shcl_datetime *dt);
// SHCL_SET_BAD_RAW_INFO for an info string holding a `#` or a line break,
// SHCL_SET_BAD_RAW_BODY for a body line ending in CR.
shcl_set_status shcl_set_raw(shcl_doc *d, const char *path, size_t plen, const char *content, size_t clen, const char *info, size_t ilen);

// Arrays, one per call, written in brackets: one element is [80] and none is
// []. An array on a field with lines under it is SHCL_SET_HAS_CHILDREN.
shcl_set_status shcl_set_int_array(shcl_doc *d, const char *path, size_t plen, const int64_t *v, size_t n);
shcl_set_status shcl_set_float_array(shcl_doc *d, const char *path, size_t plen, const double *v, size_t n);
shcl_set_status shcl_set_bool_array(shcl_doc *d, const char *path, size_t plen, const int *v, size_t n);
shcl_set_status shcl_set_string_array(shcl_doc *d, const char *path, size_t plen, const char *const *v, const size_t *lens, size_t n);
shcl_set_status shcl_set_datetime_array(shcl_doc *d, const char *path, size_t plen, const shcl_datetime *v, size_t n);
// How the list at a path is written: on 1, one `- ` item per line, and on 0 in
// brackets. It lasts through later array setters on that field until one
// writes an empty list, and a merge puts every list in brackets. A path with
// no list, an empty one, or a list with fields under it is SHCL_SET_OK and
// changes nothing, and so is on 1 for a list after an empty binding of its
// name, since a stacked header there would join that binding on a reload.
shcl_set_status shcl_set_stacked(shcl_doc *d, const char *path, size_t plen, int on);

// Binds text as value syntax rather than as data: "[80, 443]" becomes a
// two-element array where shcl_set_string would store one string that has to be
// quoted. For a caller holding value text - a config line, a user's --set
// argument - that has to be written without knowing its shape first. Gives
// SHCL_SET_NOT_ONE_VALUE for text that could not be one line's value: a line
// break, or what a file line is refused for in a value (a malformed array, a
// bare comma, a quote that never closes, a bad escape, or what bare text may
// not hold), and for text holding a # outside quotes, which a file would read
// as a comment, so the text after it would be lost.
shcl_set_status shcl_set_literal(shcl_doc *d, const char *path, size_t plen, const char *text, size_t tlen);

// Default forms - the "emit defaults" half of the Writer. Each writes unless
// the field already reads as its type, by the typed read at the document's
// strictness: missing, empty or not that type, the field gets the default, and
// an old value stays above it as a comment with a note. A raw block there
// stays and gives SHCL_SET_RAW_BLOCK. The string and literal forms count any
// value, since any value reads as a string.
shcl_set_status shcl_set_int_default(shcl_doc *d, const char *path, size_t plen, int64_t v);
shcl_set_status shcl_set_float_default(shcl_doc *d, const char *path, size_t plen, double v);
shcl_set_status shcl_set_bool_default(shcl_doc *d, const char *path, size_t plen, int v);
shcl_set_status shcl_set_string_default(shcl_doc *d, const char *path, size_t plen, const char *s, size_t slen);
shcl_set_status shcl_set_datetime_default(shcl_doc *d, const char *path, size_t plen, const shcl_datetime *dt);
shcl_set_status shcl_set_literal_default(shcl_doc *d, const char *path, size_t plen, const char *text, size_t tlen);
shcl_set_status shcl_set_raw_default(shcl_doc *d, const char *path, size_t plen, const char *content, size_t clen, const char *info, size_t ilen);
shcl_set_status shcl_set_int_array_default(shcl_doc *d, const char *path, size_t plen, const int64_t *v, size_t n);
shcl_set_status shcl_set_float_array_default(shcl_doc *d, const char *path, size_t plen, const double *v, size_t n);
shcl_set_status shcl_set_bool_array_default(shcl_doc *d, const char *path, size_t plen, const int *v, size_t n);
shcl_set_status shcl_set_string_array_default(shcl_doc *d, const char *path, size_t plen, const char *const *v, const size_t *lens, size_t n);
shcl_set_status shcl_set_datetime_array_default(shcl_doc *d, const char *path, size_t plen, const shcl_datetime *v, size_t n);

// --- Layered loading --------------------------------------------------------
// Overlay `over` (a higher-priority layer) onto `d` (the lower one). Container
// instances merge by (name, value) like the in-file rule; a leaf name present
// in `over` replaces d's same-named children at that scope - provided those
// base children are leaves too (real override for scalars, arrays, raw blocks;
// a bare section header merges instead of wiping); over-only nodes are
// appended. `over`'s content is deep-copied into d's arena, so d stays valid
// after `over` is freed.
//
// The fold is not associative: (A+B)+C and A+(B+C) differ where a bare header
// meets an overridden leaf, so a cached upper pair is not the same document the
// CLI's left fold produces. d keeps its own strictness, so a value from a
// stricter layer reads with d's coercion. And a replaced node is kept until
// shcl_free or shcl_compact - hundreds of kilobytes a merge on a large base,
// four orders of magnitude more than a single write, so a process folding
// layers in a loop is the one that has to call shcl_compact rather than the one
// that rewrites a field. It costs a pass over the touched scopes plus an index
// rebuild on the next read. A document merged onto itself is left as it is.
void shcl_merge(shcl_doc *d, const shcl_doc *over);

// CLI/aliases: 1|2|3 or loose|standard|strict. Returns 1 on success.
int shcl_strictness_from_arg(const char *s, size_t n, shcl_strictness *out);

// Format helpers matching the reference's textual output.
// out must be at least SHCL_FLOAT_BUF bytes; returns the byte length written.
#define SHCL_FLOAT_BUF 512
size_t shcl_format_float(double v, char *out);
// One value the way shcl_set_string writes it after the colon of a field it
// makes, so `k: 2020`, `k: "a b"`, `k: 1,200`. Every scalar setter writes its
// value's text the same way, so shcl_format_value of shcl_format_float's text
// is what shcl_set_float writes, and the same goes for an int, a bool or a
// datetime's text. An overwrite can keep the old value's quote kind instead.
// malloc'd and NUL-terminated; the caller frees it. *out_len, when out_len
// isn't NULL, gets the byte length. NULL when shcl_set_string would refuse
// the text (SHCL_SET_NOT_UTF8, SHCL_SET_NO_READ_BACK). A value has no length
// bound, so there is no fixed buffer as for shcl_format_float.
char *shcl_format_value(const char *text, size_t len, size_t *out_len);
// An array the way shcl_set_string_array writes it after the colon of a field
// it makes, brackets and all, so `k: [80, "a b", "1,200"]`. One element is
// `[80]` and none is `[]`. An element is quoted where shcl_format_value would
// leave it bare only for a thousands number, whose comma would split it in
// brackets. Every typed array setter writes its values' texts the same way.
// Takes texts and lens as shcl_set_string_array does. malloc'd and
// NUL-terminated; the caller frees it. *out_len, when out_len isn't NULL, gets
// the byte length. NULL when shcl_set_string_array would refuse the texts
// (SHCL_SET_NOT_UTF8, SHCL_SET_NO_READ_BACK).
char *shcl_format_array(const char *const *texts, const size_t *lens, size_t n, size_t *out_len);
// Renders a datetime into out (>= SHCL_DT_BUF bytes); returns byte length. A
// frac longer than 30 bytes is truncated, and the whole rendering is clamped to
// SHCL_DT_BUF bytes, so a hand-built value cannot overrun the documented buffer
// (parsed input never gets near either limit).
#define SHCL_DT_BUF 64
size_t shcl_datetime_str(const shcl_datetime *dt, char *out);
// The reverse: text to a datetime, per the whitelist. Returns 1 on success and
// leaves *out untouched on failure. The other three bindings export this, and
// the C CLI reached the internal one only by compiling the implementation into
// its own translation unit.
int shcl_parse_datetime(const char *text, size_t tlen, shcl_datetime *out);
// Status <-> the CLI exit code / textual name.
int shcl_status_code(shcl_status s);
const char *shcl_status_name(shcl_status s);
// "Error" or "Hint", the way check prints a severity. Static storage.
const char *shcl_severity_name(shcl_severity s);
// One diagnostic the way the CLI prints it on stderr: `line N: Error: CODE
// message`, from the parts shcl_diag_* or shcl_validation_* give. V090 to
// V095 count lines in the schema file, so theirs reads `schema line N`. The
// message is this binding's own prose, and only the code is the same in all
// four. With no message the line ends at the code. malloc'd and
// NUL-terminated; the caller frees it. *len, when len isn't NULL, gets the
// byte length, since a message may hold a NUL.
char *shcl_format_diagnostic(size_t line, shcl_severity sev, const char *code, shcl_str message, size_t *len);
// Whether the author addressed the field at all: Good or Empty. A status
// predicate rather than a per-struct helper, since every read struct has
// the same status. Note this deliberately answers differently from the
// convenience tier, which falls back on Empty like any other non-Good read -
// this asks "is this field spoken for", shcl_get_int_or asks "do I have a
// usable value", and an explicitly emptied field is where the two diverge.
int shcl_status_ok(shcl_status s);

#ifdef __cplusplus
}
#endif

// ===========================================================================
#ifdef SHCL_IMPLEMENTATION

#ifdef __cplusplus
// The implementation zero-initializes aggregates with the C idiom `{0}`; C++
// -Wextra flags every one as a missing-field-initializer, which would break a
// consumer compiling this header into a C++ TU with -Werror. Scoped to the
// implementation only.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <inttypes.h>
#include <setjmp.h>
#include <locale.h>
#include <time.h>

// SHCL writes a float with '.', but strtod and printf use whatever the host
// locale calls the decimal point - so in a consumer that has called setlocale
// both directions of float conversion need translating. The CLI never sets a
// locale, which is why only library callers ever saw this.
static const char *dec_point(void) {
	const char *p = localeconv()->decimal_point;
	return (p && *p) ? p : ".";
}

/* Line suppressions for the static analyzers. gcc's analyzer loses a pointer
   once it's stored in a volatile local, and reports it leaked at the next line
   (gcc 12 to 15), so the recovery points' owners sit between the BEGIN and END
   pair. SHCL_ANALYZER_SKIP is clang's suppress attribute, with each site's
   reason beside it, and expands to nothing outside the analyzer. */
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 10
	#define SHCL_VOLATILE_OWNER_BEGIN _Pragma("GCC diagnostic push") _Pragma("GCC diagnostic ignored \"-Wanalyzer-malloc-leak\"")
	#define SHCL_VOLATILE_OWNER_END _Pragma("GCC diagnostic pop")
#else
	#define SHCL_VOLATILE_OWNER_BEGIN
	#define SHCL_VOLATILE_OWNER_END
#endif
#ifdef __clang_analyzer__
	#define SHCL_ANALYZER_SKIP [[clang::suppress]]
#else
	#define SHCL_ANALYZER_SKIP
#endif

// --- arena (bump allocator; growable vectors grow by copy, bulk-freed) -------

// Where an allocation failure goes when there is no call to fail. A parse and a
// validate arm a recovery point first, so those unwind and hand the caller NULL
// instead; what is left is a read, a write or a merge on a document already
// built, and there the default is the CLI's contract (exit 70) - wrong for a
// process that is not the library's to end. An embedder defines SHCL_OOM before
// the implementation to longjmp out, log, or abort on its own terms. Nothing is
// unwound first, so a hook that returns leaks whatever was being built - and
// then aborts, because the allocation it was called for still failed. A hook
// that longjmps arms its recovery point with SHCL_SETJMP, for the reason given
// there: the unwind it starts crosses this library's frames, not just its own.
#ifndef SHCL_OOM
	#define SHCL_OOM() do { fprintf(stderr, "shcl: out of memory\n"); exit(70); } while (0)
#endif

/* Unwind to the recovery point `panic` names, or fall back to the macro when
   nothing armed one. Keeping on with a failed allocation is not an option: a
   bump arena holds its vectors' bookkeeping, so a request served out of
   nowhere hands back node indices that are no longer node indices. Marked as
   not returning, or an analyzer walks on past it into the NULL block. */
#if defined(__GNUC__)
	#define SHCL_NORETURN __attribute__((noreturn))
	#define SHCL_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
	#define SHCL_NORETURN __declspec(noreturn)
	#define SHCL_NOINLINE __declspec(noinline)
#else
	#define SHCL_NORETURN
	#define SHCL_NOINLINE
#endif
static SHCL_NORETURN void arena_panic(jmp_buf *panic) {
	if (panic) longjmp(*panic, 1);
	SHCL_OOM();
	/* A hook that returns leaves nothing to carry on with - the allocation
	   still failed - so it stops here rather than reading the null pointer one
	   line later, which is what used to happen. */
	abort();
}

typedef struct ShclBlock { struct ShclBlock *next; size_t used, cap; } ShclBlock;
/* last/last_n: the most recent allocation, so a vector or string builder that
   grows with nothing allocated after it extends in place. A bump arena cannot
   free, so without this every doubling abandons the copy before it - measured
   at two thirds of a large parse's memory. `last` always points into `head`.
   panic: where an allocation failure unwinds to; NULL means SHCL_OOM. */
typedef struct { ShclBlock *head; void *last; size_t last_n; int growing; jmp_buf *panic; } ShclArena;

/* SHCL_ARENA_MALLOC is for the sanitizer build. Every request is a malloc of
   its own, the size asked and no more, and a reset or a release frees what it
   gives back, so ASan sees an overrun or a stale read that one shared block
   hides. */
#ifdef SHCL_ARENA_MALLOC
	#define SHCL_ARENA_EACH 1
#else
	#define SHCL_ARENA_EACH 0
#endif

static void *arena_alloc(ShclArena *a, size_t n) {
	if (SHCL_ARENA_EACH) {
		ShclBlock *b = (ShclBlock *)malloc(sizeof(ShclBlock) + (n ? n : 1));
		if (!b) arena_panic(a->panic);
		b->next = a->head; b->used = n; b->cap = n; a->head = b;
		a->last = b + 1; a->last_n = n;
		return b + 1;
	}
	n = (n + 15u) & ~(size_t)15u;
	if (n == 0) n = 16;
	if (!a->head || a->head->used + n > a->head->cap) {
		/* A block opened for a vector or builder that just doubled gets room to
		   double once more, so the next growth extends in place instead of
		   abandoning this copy. Without it a buffer that reaches N bytes has
		   spent about 2N getting there, and none of it is reclaimable. */
		size_t cap = n > (size_t)65536 ? (a->growing ? n * 2 : n) : (size_t)65536;
		ShclBlock *b = (ShclBlock *)malloc(sizeof(ShclBlock) + cap);
		if (!b) arena_panic(a->panic);
		b->next = a->head; b->used = 0; b->cap = cap; a->head = b;
	}
	void *p = (char *)(a->head + 1) + a->head->used;
	a->head->used += n;
	a->last = p; a->last_n = n;
	return p;
}
static void arena_free(ShclArena *a) {
	ShclBlock *b = a->head;
	while (b) { ShclBlock *n = b->next; free(b); b = n; }
	a->head = NULL; a->last = NULL; a->last_n = 0; a->growing = 0;
}
/* Hand an arena the recovery point its owner armed. */
// codeql[cpp/stack-address-escape] the caller that armed it disarms it before returning
static void arena_guard(ShclArena *a, jmp_buf *panic) { a->panic = panic; }
static void *arena_grow(ShclArena *a, void *old, size_t oldcap, size_t newcap, size_t sz) { // NOLINT(bugprone-easily-swappable-parameters): old size, then new, in every grow
	/* Extend in place when nothing has been allocated since `old`. */
	if (!SHCL_ARENA_EACH && old && a->head && old == a->last) {
		size_t want = (newcap * sz + 15u) & ~(size_t)15u;
		if (want <= a->last_n) return old;
		size_t extra = want - a->last_n;
		if (a->head->used + extra <= a->head->cap) {
			a->head->used += extra; a->last_n = want;
			return old;
		}
	}
	a->growing = 1;
	void *p = arena_alloc(a, newcap * sz);
	a->growing = 0;
	if (old && oldcap) memcpy(p, old, oldcap * sz);
	return p;
}
/* A point to roll back to. A bump arena cannot free one allocation, but it can
   give back everything since a mark, which is what a setter needs when the
   value it just encoded turns out to be refused. Only sound when nothing
   allocated after the mark is still referenced. */
typedef struct { ShclBlock *head; size_t used; void *last; size_t last_n; } ShclMark;

static ShclMark arena_mark(ShclArena *a) {
	ShclMark m; m.head = a->head; m.used = a->head ? a->head->used : 0;
	m.last = a->last; m.last_n = a->last_n;
	return m;
}

/* The first block opened after the mark stays, empty, when it is the plain
   64K one. A mark taken where a block is full, as on a default form's empty
   probe, otherwise mallocs and frees a block on every call, and musl maps and
   unmaps one that size each time, which made the reads gate 4x slower there
   (2026101316013509). */
static void arena_release(ShclArena *a, ShclMark m) {
	ShclBlock *keep = NULL;
	while (a->head && a->head != m.head) {
		ShclBlock *n = a->head->next;
		if (!SHCL_ARENA_EACH && n == m.head && a->head->cap == (size_t)65536) keep = a->head;
		else free(a->head);
		a->head = n;
	}
	if (a->head) a->head->used = m.used;
	a->last = m.last; a->last_n = m.last_n;
	if (keep) {
		keep->used = 0; keep->next = a->head; a->head = keep;
		/* `last` points into head, and the mark's is in the block below. */
		a->last = NULL; a->last_n = 0;
	}
}

// Reset a scratch arena, keeping its newest (largest) block so steady-state
// reads never re-malloc. Bump arenas cannot free per-object, so without this
// every resolver temporary would live until shcl_free - a long-running process
// doing reads would grow without bound.
static void arena_reset(ShclArena *a) {
	if (SHCL_ARENA_EACH) { arena_free(a); return; }
	if (!a->head) return;
	ShclBlock *b = a->head->next;
	while (b) { ShclBlock *n = b->next; free(b); b = n; }
	a->head->next = NULL; a->head->used = 0;
	a->last = NULL; a->last_n = 0;
}
/* Like arena_reset, but the block kept is the largest rather than the newest.
   The name index's chain array is one block sized by the node arena, and a
   consumer merging once a second rebuilds it every time; freed, windows hands
   the block back to the system and faults it in again on the next build, a
   quarter of a millisecond per merge there. Kept, the rebuild reuses it. */
static void arena_reset_largest(ShclArena *a) {
	if (SHCL_ARENA_EACH) { arena_free(a); return; }
	ShclBlock *best = NULL, *b;
	for (b = a->head; b; b = b->next) if (!best || b->cap > best->cap) best = b;
	for (b = a->head; b;) { ShclBlock *n = b->next; if (b != best) free(b); b = n; }
	a->head = best;
	if (best) { best->next = NULL; best->used = 0; }
	a->last = NULL; a->last_n = 0; a->growing = 0;
}
/* And the other way: the block kept is the smallest. A default form's probe
   judges one value in scratch and keeps nothing, and the newest block there is
   the one that grew for the last value, so arena_reset would hold three times
   the largest value ever defaulted until the document is freed. */
static void arena_reset_smallest(ShclArena *a) {
	if (SHCL_ARENA_EACH) { arena_free(a); return; }
	ShclBlock *best = NULL, *b;
	for (b = a->head; b; b = b->next) if (!best || b->cap < best->cap) best = b;
	for (b = a->head; b;) { ShclBlock *n = b->next; if (b != best) free(b); b = n; }
	a->head = best;
	if (best) { best->next = NULL; best->used = 0; }
	a->last = NULL; a->last_n = 0; a->growing = 0;
}

// NOLINTBEGIN(bugprone-macro-parentheses): a name and a type, which can't take parentheses
#define DEFINE_VEC(Name, T) \
	typedef struct { T *data; size_t len, cap; } Name; \
	static void Name##_push(ShclArena *a, Name *v, T x) { \
		if (v->len == v->cap) { size_t nc = v->cap ? v->cap * 2 : 8; \
			v->data = (T *)arena_grow(a, v->data, v->cap, nc, sizeof(T)); v->cap = nc; } \
		v->data[v->len++] = x; }
// NOLINTEND(bugprone-macro-parentheses)

// --- byte-string helpers -----------------------------------------------------

typedef shcl_str ShclStr;
static ShclStr s_lit(const char *z) { ShclStr s; s.p = z; s.n = strlen(z); return s; }
static ShclStr s_empty(void) { ShclStr s; s.p = ""; s.n = 0; return s; }
static int s_eq(ShclStr a, ShclStr b) { return a.n == b.n && (a.n == 0 || memcmp(a.p, b.p, a.n) == 0); }
static ShclStr s_dup(ShclArena *a, ShclStr x) {
	if (x.n == 0) return s_empty();
	char *m = (char *)arena_alloc(a, x.n); memcpy(m, x.p, x.n);
	ShclStr r; r.p = m; r.n = x.n; return r;
}
/* Keep s as-is when it already slices the retained input copy (src), else dup
   it into the arena. The parse dups the whole input once and stores slices of
   that copy; this is the store-site gate that makes mixed provenance safe. */
static ShclStr s_keep(ShclArena *a, ShclStr src, ShclStr s) {
	if (s.n && (uintptr_t)s.p >= (uintptr_t)src.p && (uintptr_t)s.p + s.n <= (uintptr_t)src.p + src.n) return s;
	return s_dup(a, s);
}
static ShclStr s_slice(ShclStr s, size_t from, size_t to) { ShclStr r; r.p = s.p + from; r.n = to - from; return r; }
static int s_starts(ShclStr s, const char *pre) {
	size_t n = strlen(pre); return s.n >= n && memcmp(s.p, pre, n) == 0;
}

typedef struct { char *data; size_t len, cap; } ShclSB;
static void sb_put(ShclArena *a, ShclSB *s, const char *p, size_t n) {
	if (!n) return;
	if (s->len + n > s->cap) { size_t nc = s->cap ? s->cap * 2 : 32;
		while (nc < s->len + n) nc *= 2;
		s->data = (char *)arena_grow(a, s->data, s->cap, nc, 1); s->cap = nc; }
	memcpy(s->data + s->len, p, n); s->len += n;
}
/* Open the builder at a size the caller already knows. A bump arena abandons
   every step of a doubling climb, so a 20 MB value built from 32 bytes cost
   about four times its own size. */
static void sb_reserve(ShclArena *a, ShclSB *s, size_t n) {
	if (n <= s->cap) return;
	s->data = (char *)arena_grow(a, s->data, s->cap, n, 1); s->cap = n;
}
static void sb_putc(ShclArena *a, ShclSB *s, char c) { sb_put(a, s, &c, 1); }
static void sb_puts(ShclArena *a, ShclSB *s, const char *z) { sb_put(a, s, z, strlen(z)); }
static void sb_putS(ShclArena *a, ShclSB *s, ShclStr x) { sb_put(a, s, x.p, x.n); }
static ShclStr sb_S(ShclSB *s) { ShclStr r; r.p = s->data ? s->data : ""; r.n = s->len; return r; }

// --- UTF-8 (input is validated at the CLI; here we assume it is well formed) --

static size_t utf8_decode(const char *p, size_t n, size_t i, uint32_t *cp) {
	unsigned char c = (unsigned char)p[i];
	if (c < 0x80) { *cp = c; return 1; }
	if ((c >> 5) == 0x6 && i + 1 < n) {
		*cp = ((uint32_t)(c & 0x1F) << 6) | (p[i + 1] & 0x3F); return 2;
	}
	if ((c >> 4) == 0xE && i + 2 < n) {
		*cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[i + 1] & 0x3F) << 6) | (p[i + 2] & 0x3F); return 3;
	}
	if ((c >> 3) == 0x1E && i + 3 < n) {
		*cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(p[i + 1] & 0x3F) << 12)
			| ((uint32_t)(p[i + 2] & 0x3F) << 6) | (p[i + 3] & 0x3F); return 4;
	}
	*cp = c; return 1;
}
static size_t utf8_encode(uint32_t cp, char out[4]) {
	if (cp < 0x80) { out[0] = (char)cp; return 1; }
	if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
	if (cp < 0x10000) {
		out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
		out[2] = (char)(0x80 | (cp & 0x3F)); return 3;
	}
	out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
	out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F)); return 4;
}
// Byte length of the last codepoint in s (0 if empty); *cp gets its value.
static size_t utf8_last(ShclStr s, uint32_t *cp) {
	if (s.n == 0) { *cp = 0; return 0; }
	size_t i = s.n - 1;
	while (i > 0 && ((unsigned char)s.p[i] & 0xC0) == 0x80) i--;
	utf8_decode(s.p, s.n, i, cp);
	return s.n - i;
}
static void sb_put_cp(ShclArena *a, ShclSB *s, uint32_t cp) {
	char buf[4]; size_t l = utf8_encode(cp, buf); sb_put(a, s, buf, l);
}

// Decode s into a codepoint array with byte offsets (off has n+1 entries).
typedef struct { uint32_t *cp; size_t *off; size_t n; } ShclCPs;
static ShclCPs decode_cps(ShclArena *a, ShclStr s) {
	size_t m = 0;
	for (size_t i = 0; i < s.n;) { uint32_t c; i += utf8_decode(s.p, s.n, i, &c); m++; }
	ShclCPs r; r.n = m;
	r.cp = (uint32_t *)arena_alloc(a, (m ? m : 1) * sizeof(uint32_t));
	r.off = (size_t *)arena_alloc(a, (m + 1) * sizeof(size_t));
	size_t i = 0, k = 0;
	while (i < s.n) { uint32_t c; size_t l = utf8_decode(s.p, s.n, i, &c); r.cp[k] = c; r.off[k] = i; i += l; k++; }
	r.off[m] = s.n;
	return r;
}

// --- whitespace (Rust char::is_whitespace / Unicode White_Space) + ascii ------

static int is_ws(uint32_t c) {
	switch (c) {
	case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x20:
	case 0x85: case 0xA0: case 0x1680:
	case 0x2000: case 0x2001: case 0x2002: case 0x2003: case 0x2004:
	case 0x2005: case 0x2006: case 0x2007: case 0x2008: case 0x2009:
	case 0x200A: case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000:
		return 1;
	default: return 0;
	}
}
static ShclStr trim_start(ShclStr s) {
	size_t i = 0;
	while (i < s.n) { uint32_t c; size_t l = utf8_decode(s.p, s.n, i, &c); if (!is_ws(c)) break; i += l; }
	return s_slice(s, i, s.n);
}
static ShclStr trim_end(ShclStr s) {
	while (s.n) { uint32_t c; size_t l = utf8_last(s, &c); if (!is_ws(c)) break; s.n -= l; }
	return s;
}
static ShclStr s_trim(ShclStr s) { return trim_end(trim_start(s)); }

/* The grammar's wsp: a space, a tab or a carriage return. The parser trims
   with this and nothing wider - a no-break space or a line separator after a
   value is content, and a Unicode trim used to delete it with no diagnostic. */
static int is_wsp(uint32_t c) { return c == ' ' || c == '\t' || c == '\r'; }
static ShclStr trim_wsp_start(ShclStr s) {
	size_t i = 0;
	while (i < s.n && is_wsp((unsigned char)s.p[i])) i++;
	return s_slice(s, i, s.n);
}
static ShclStr trim_wsp_end(ShclStr s) {
	while (s.n && is_wsp((unsigned char)s.p[s.n - 1])) s.n--;
	return s;
}
static ShclStr s_trim_wsp(ShclStr s) { return trim_wsp_end(trim_wsp_start(s)); }
/* Spaces and tabs only, at both ends: a raw body keeps its carriage returns. */
static ShclStr s_trim_sp_tab(ShclStr s) {
	size_t i = 0;
	while (i < s.n && (s.p[i] == ' ' || s.p[i] == '\t')) i++;
	while (s.n > i && (s.p[s.n - 1] == ' ' || s.p[s.n - 1] == '\t')) s.n--;
	return s_slice(s, i, s.n);
}

static int is_adigit(uint32_t c) { return c >= '0' && c <= '9'; }
static int is_aalnum(uint32_t c) {
	return is_adigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
static int is_bare_name_char(uint32_t c) {
	return (c < 128 && is_aalnum(c)) || c == '-' || c == '_';
}
static int all_adigit0(ShclStr s) { for (size_t i = 0; i < s.n; i++) if (!is_adigit((unsigned char)s.p[i])) return 0; return 1; }
static ShclStr ascii_lower(ShclArena *a, ShclStr s) {
	char *m = (char *)arena_alloc(a, s.n ? s.n : 1);
	for (size_t i = 0; i < s.n; i++) { unsigned char c = (unsigned char)s.p[i]; m[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c; }
	ShclStr r; r.p = m; r.n = s.n; return r;
}
static ShclStr fold_name(ShclArena *a, ShclStr s) { return ascii_lower(a, s); }
/* True when folding and escape resolution cannot change a name's spelling:
   no A-Z (fold identity), and no escape mark inside quotes, the one place an
   escape resolves. A bare name takes no escapes. Then the stored name can be
   the source slice itself. */
static int has_mark(ShclStr s);
static int name_plain(ShclStr s, shcl_quote q) {
	if ((q == SHCL_QUOTE_SINGLE || q == SHCL_QUOTE_DOUBLE) && has_mark(s)) return 0;
	for (size_t i = 0; i < s.n; i++) {
		unsigned char c = (unsigned char)s.p[i];
		if (c >= 'A' && c <= 'Z') return 0;
	}
	return 1;
}

// --- in-memory model ---------------------------------------------------------

/* How an element was written. The writer keeps the author's quote kind where
   the text allows it, and a backtick value stays in backticks. */
typedef enum { MARK_BARE, MARK_SINGLE, MARK_DOUBLE, MARK_BACKTICK } ShclElMark;
typedef struct { ShclStr text; ShclElMark mark; } ShclElement; // text: the logical string - quotes stripped, escapes resolved
DEFINE_VEC(ShclVecEl, ShclElement)
static int el_quoted(const ShclElement *e) { return e->mark != MARK_BARE; }

/* V_CELL is one scalar, in els[0]. V_ARRAY is `[a, b]` or a stacked list, and
   `[]` is the empty array. */
typedef enum { V_EMPTY, V_CELL, V_RAW, V_ARRAY } ShclVKind;
typedef struct { ShclStr content; ShclStr info; unsigned char fence_char; size_t fence_len; } ShclRawVal;
typedef struct {
	ShclVKind kind;
	ShclElement *els; size_t nels;                 // V_CELL (one) and V_ARRAY
	size_t cap_els;                            // stacked-list growth only (0 elsewhere)
	ShclRawVal *raw;                               // V_RAW only, else NULL: inline, the four fields sat in every node
} ShclValue;

DEFINE_VEC(ShclVecSize, size_t)
DEFINE_VEC(ShclVecS, ShclStr)

/* One whole-line comment held as trivia, plus whether a blank line preceded
   it - so a blank between comment-only regions survives the round-trip
   (blank runs collapse to one, same as nodes). */
/* depth: levels deeper than the place it is emitted at. A comment written under
   the one before it keeps that nesting, so a commented-out block comes back in
   its shape.
   line: the source line it was read from, for the save that keeps lines; 0 for
   one a write made or moved.
   kept: a misplaced line kept as written that the settle turned into a
   comment, since as written it would bind. It is still the user's line, not a
   comment, so shcl_clear_comments and shcl_comments leave it alone. */
typedef struct { ShclStr text; int blank_before; size_t depth; size_t line; int kept; } ShclLead;
DEFINE_VEC(ShclVecLead, ShclLead)
static ShclLead lead_at(ShclStr text, int blank_before, size_t depth, size_t line) { ShclLead l; l.text = text; l.blank_before = blank_before; l.depth = depth; l.line = line; l.kept = 0; return l; } // NOLINT(bugprone-easily-swappable-parameters): the fields in ShclLead's order
static ShclLead lead_make(ShclStr text, int blank_before, size_t depth) { return lead_at(text, blank_before, depth, 0); }
static ShclLead lead_plain(ShclStr text) { return lead_make(text, 0, 0); }
/* A copy into another arena, source line and all. */
static ShclLead lead_copy(ShclArena *a, const ShclLead *l) { ShclLead c = lead_at(s_dup(a, l->text), l->blank_before, l->depth, l->line); c.kept = l->kept; return c; }
/* A copy that no longer stands for a source line, as a merge moves it. */
static ShclLead lead_moved(ShclArena *a, const ShclLead *l) { ShclLead c = lead_make(s_dup(a, l->text), l->blank_before, l->depth); c.kept = l->kept; return c; }
/* A line the load kept as written, settled or not. The save gate counts these
   (design.md, Kept lines under edits). */
static int lead_is_kept_line(const ShclLead *l) { return l->kept || !(l->text.n && l->text.p[0] == '#'); }
static size_t kept_shortfall(const shcl_doc *d);
static size_t kept_taken(shcl_doc *d, size_t node);
/* A kept line among a stacked list's elements, with how many elements come
   before it. */
typedef struct { size_t before; ShclLead lead; } ShclAmong;
DEFINE_VEC(ShclVecAmong, ShclAmong)
/* The comment trailing a stacked list item, and the item's index. */
typedef struct { size_t at; ShclStr text; } ShclNote;
DEFINE_VEC(ShclVecNote, ShclNote)

/* Comment trivia, verbatim from `#` to end of line. Never part of identity
   or reads; merged instances concatenate leading, first trailing wins
   (later ones demote to leading - a canonical line has room for one). */
typedef struct {
	ShclVecLead leading;
	ShclStr trailing; /* n == 0 = none */
	/* Whole-line comments that followed this node's subtree at a deeper indent
	   than the next binding - they belong to this block, not the next node, so
	   a run trailing a block's last child stays put instead of re-attaching
	   dedented. Emitted after the subtree at this node's depth. */
	ShclVecLead after;
	/* Whole-line comments written inside this node's block when no bound child
	   could take them - a header whose children are all commented still owns
	   those lines. Emitted after the subtree one level deeper than this node. */
	ShclVecLead inside;
	/* The comments that open this node's block: above its first child and
	   set off from it by a blank, so they are the block's, not the child's.
	   The root's are the top of the file. Emitted after the node's line, one
	   level deeper. Never a kept line but one the settle wrote as a comment,
	   since a run stops at one. */
	ShclVecLead head;
	/* Kept lines that sat among this node's stacked list elements. They keep
	   the list stacked on output, so a line fixed by hand is still inside the
	   list. */
	ShclVecAmong among;
	/* The comment trailing a stacked list item, with the item's index. Like
	   the lines among the items, they keep the list stacked on output. */
	ShclVecNote notes;
} ShclTrivia;

typedef struct {
	ShclStr name;
	/* The name as the author wrote it (case unfolded, quotes and escapes
	   resolved) - what shcl_authored_name hands back, via node_authored.
	   Merged instances keep the first binding's spelling, like shcl_line and
	   comments. Empty = written exactly like `name` (the overwhelmingly
	   common case). */
	ShclStr name_src;
	ShclValue value;
	ShclVecSize children;
	size_t parent;
	size_t line;
	/* Comment trivia, hung off to the side: most nodes have none, and the
	   four empty containers were a third of every node. NULL = none. */
	ShclTrivia *trivia;
	int star_list;  /* value built from stacked "- " lines, and written that way */
	/* Blank-line grouping is the other half of hand-authored layout: set when
	   a blank line preceded this node's binding line (runs collapse to one). */
	int blank_before;
	/* This node has decided its src - set by the first source line whose
	   value the node holds, whether or not a string was worth keeping. */
	int src_set;
	/* Verbatim value text from the source line (after the colon, comment
	   stripped, trimmed) - what shcl_raw_text hands back, a slice of the kept
	   input. Empty when the value was synthesized (writer, stacked list, fence)
	   or the spelling is exactly the display form; raw_of falls back to the
	   display form either way. */
	ShclStr src;
} ShclNode;
typedef struct { ShclNode *data; size_t len, cap; } ShclVecNode;

/* generated: pushed by shcl_generate, which drops its own at the start of the
   next call. Matching by code dropped too little, and a document that came
   through shcl_load_and_validate can hold V09x of its own. */
typedef struct { size_t line; shcl_severity sev; ShclStr message; const char *code; int generated; } ShclDiag;
DEFINE_VEC(ShclVecDiag, ShclDiag)

/* Hash-keyed child map (the parser's accelerator and the read index); the
   operations sit with the parser below. */
typedef struct ShclCMapEnt { struct ShclCMapEnt *next; uint64_t hash; size_t val; } ShclCMapEnt;
typedef struct { ShclCMapEnt **buckets; size_t cap, len; uint64_t key; } ShclCMap;

struct shcl_doc {
	ShclArena arena;
	// Per-resolve temporaries (path scans, resolver vectors, display strings
	// built only to compare). Reset on entry to each resolve, so read-only use
	// of a long-lived document stays flat; anything HANDED BACK to the caller
	// lives in `reads` (valid until shcl_free or shcl_reads_release).
	ShclArena scratch;
	// Results handed back by the read calls. Its own arena so a long-running
	// consumer polling one document can give them back with shcl_reads_release
	// instead of growing until shcl_free. Freed with the document either way,
	// so a caller that never calls it sees the documented lifetime unchanged.
	ShclArena reads;
	// The messages of shcl_generate's faults, given back when the next call drops them, so generating from one faulty schema in a loop stays flat (2026112811591760).
	ShclArena gen_faults;
	ShclVecNode nodes;
	/* Armed for the length of a parse and cleared before it returns: the two
	   vectors above are malloc storage, so they cannot read it off an arena. */
	jmp_buf *panic;
	ShclVecDiag diags;
	shcl_strictness strictness;
	ShclVecLead orphans; /* top-level comments after the last binding line */
	/* Lines or values parsing dropped that canonical output cannot re-emit
	   (bad indentation, an unusable selector, past the depth cap, ...).
	   Content-malformed lines are NOT counted - they are retained as trivia
	   and survive a save. shcl_lost_count serves it; shcl_save_file gates on
	   it. */
	size_t lost;
	/* How many kept lines the document must still write: the load's, plus a
	   merged layer's, less those design.md's kept-lines table lets an edit
	   take. Fewer in the tree than this counts as lost. */
	size_t kept_owed;
	/* Read accelerator: the first child of each (parent, name), chained on to
	   the next same-named sibling, plus the chain tail so an append is O(1).
	   A hash collision chains a stranger in; the lookup checks the name, so
	   the chain is only ever a superset. Built on the first path lookup and
	   kept current by the writer (a new child appends, a removed one
	   unlinks); only a merge drops it. Without it every lookup scans the
	   parent's children, so a flat document read or written key by key was
	   quadratic. Its own arena, freed on drop: the document arena cannot
	   give it back.
	   index_built: 0 none, 1 built, 2 in flux. The build and every append
	   allocate, and an SHCL_OOM hook that longjmps leaves whatever they were
	   in the middle of; a lookup that finds 2 drops the lot and rebuilds,
	   because a half-built chain can loop and a walk over it never ends. */
	ShclArena index_arena;
	int index_built;
	ShclCMap index_first;    /* name_key -> first child */
	ShclCMap index_last;     /* name_key -> chain tail */
	size_t *index_next;  /* per node; NIL ends the chain */
	size_t index_next_cap;
	/* The document a default form checks values against, built on the first
	   one that finds its path already there, and the flag that makes a
	   document a probe: w_set_marked stops once the value is judged and gives
	   the value back, so a probe is never written. */
	shcl_doc *probe_doc;
	int probe;
	/* Holds a misplaced line kept as written, so edits have to settle it. */
	int kept;
	/* Holds an array line kept for the lines under it (E028), which an edit
	   can leave with none. */
	int arrays;
	/* Every list has been put in brackets by a merge, so the next one only
	   has the nodes it brings or visits to do. */
	int bracketed;
	/* What the last settle's kept lines were modeled through, as node and
	   place-in-parent pairs, and a sum of it, so an edit that changes none of
	   it skips the settle. Removing a block above all of it goes unseen, which
	   leaves kept set with no such line left: the next check costs the same,
	   and nothing is wrong. malloc'd; shcl_free and shcl_compact give it back. */
	size_t *kept_near; size_t kept_near_len, kept_near_cap;
	uint64_t kept_sum;
	/* A kept line with an index in its path was judged by the instances
	   written before it, which can sit anywhere above it, so every edit
	   settles while one is held. */
	int walked;
	/* Joins equal blocks and lists at the end of the parse, as 1.1 to beta1 did, for folds_apart. late_folds says there were any. */
	int late, late_folds;
	/* Set for v2_fold_scalars' parses alone, to read a scalar beside a list of it as that list. */
	struct ShclPairs *pairs;
	/* The parse's multi-line bindings, as pairs: a raw block's or a stacked
	   list's binding line and the last line it took. Edits leave it alone;
	   only a reparse reads it. */
	ShclVecSize ends;
	/* Each line counted in lost, once per count, kept only when track_dropped
	   is set, for the save that keeps lines: a capped parse of a huge bad file
	   would hold one per line. Only a reparse reads it. */
	int track_dropped; ShclVecSize dropped;
	/* The text a load kept for shcl_to_text_keep_lines, BOM and all, and
	   empty when that text was already canonical, since the canonical form is
	   then the one that keeps its lines. A merge drops it: the layer's lines
	   are not this text's. */
	int has_source; ShclStr source;
	/* What a save checks the bytes at its path against: the text the load
	   read, NULL when it found nothing there or no load read a file, and what
	   this document's last save wrote, NULL before one. No path is kept, since
	   a path taken at the load names another file by the save once a folder or
	   a link on it changes, and every spelling of one file reads the same
	   bytes. A merge keeps them, since the file under the merged document is
	   still the one the load read. malloc'd. */
	char *read_text, *saved_text; size_t read_len, saved_len;
	/* The text named a newer format than this one (H006), so its lines may
	   read differently there, and a save refuses. A merge takes a layer's. */
	int newer;
	/* The mtime of the file read_text came from, when has_mtime, for
	   shcl_find_format, and shcl_old_format_line's answer plus 1, 0 until it
	   is worked out. A load with migrate works it out as it loads. */
	int has_mtime;
	int64_t read_mtime;
	size_t older;
	/* The first merged layer's shcl_old_format_line answer, since its lines are in the document now (2026121611320932). */
	size_t layer_old;
};

/* Point every allocation a document can make at one recovery point, or back at
   SHCL_OOM with NULL. A call that holds documents of its own across other
   allocations arms this, so a longjmping hook cannot strand them. */
static void doc_guard(shcl_doc *d, jmp_buf *panic) {
	if (!d) return;
	// codeql[cpp/stack-address-escape] the caller that armed it disarms it before returning
	d->panic = panic;
	arena_guard(&d->arena, panic); arena_guard(&d->scratch, panic);
	arena_guard(&d->reads, panic); arena_guard(&d->index_arena, panic);
	arena_guard(&d->gen_faults, panic);
}
#define ROOT ((size_t)0)
#define NODE(d, i) ((d)->nodes.data[i])
#define NIL ((size_t)-1)
/* Stack entry for a binding line that was skipped: it still owns its indent
   level, so the lines written under it are skipped with it instead of
   re-parenting one level up. */
#define DEAD ((size_t)-1)
/* Stack entry for a line whose indent matched no open level (E012): never a
   level a sibling can bind at, but deeper lines are still under it. It sits on
   top of the levels open before it without closing any of them. */
#define UNOPENED ((size_t)-2)
/* Stack entry for a field line refused for its value alone (E017, E019,
   E023, E025, E026) or for a bare name that still reads (E014): it binds
   nothing, but its path is fine, so the first line that binds under it opens
   the path as `name:` would and binds there. */
#define LAZY ((size_t)-3)

/* The node vector lives in malloc storage, not the bump arena: the arena
   cannot reclaim the abandoned copy at each doubling, which held about one
   extra full array at peak. realloc extends in place or frees the old block.
   Every doc comes from do_parse (calloc zeroes the vector); shcl_free is the
   one teardown and frees it. */
// codeql[cpp/large-parameter] a push takes its element by value, as the DEFINE_VEC pushes do
static void nodes_push(shcl_doc *d, ShclNode x) {
	ShclVecNode *v = &d->nodes;
	if (v->len == v->cap) {
		size_t nc = v->cap ? v->cap * 2 : 8;
		ShclNode *nd = (ShclNode *)realloc(v->data, nc * sizeof(ShclNode));
		if (!nd) arena_panic(d->panic);
		v->data = nd; v->cap = nc;
	}
	v->data[v->len++] = x;
}

/* Nil-safe trivia reads (empty defaults) and the get-or-create for writes;
   the sidecar is allocated in the document arena on the first write. */
static ShclVecLead triv_leading(const ShclNode *n) { if (n->trivia) return n->trivia->leading; ShclVecLead v; memset(&v, 0, sizeof v); return v; }
static ShclStr triv_trailing(const ShclNode *n) { return n->trivia ? n->trivia->trailing : s_empty(); }
static ShclVecLead triv_after(const ShclNode *n) { if (n->trivia) return n->trivia->after; ShclVecLead v; memset(&v, 0, sizeof v); return v; }
static ShclVecLead triv_inside(const ShclNode *n) { if (n->trivia) return n->trivia->inside; ShclVecLead v; memset(&v, 0, sizeof v); return v; }
static ShclVecLead triv_head(const ShclNode *n) { if (n->trivia) return n->trivia->head; ShclVecLead v; memset(&v, 0, sizeof v); return v; }
static ShclVecAmong triv_among(const ShclNode *n) { if (n->trivia) return n->trivia->among; ShclVecAmong v; memset(&v, 0, sizeof v); return v; }
static ShclVecNote triv_notes(const ShclNode *n) { if (n->trivia) return n->trivia->notes; ShclVecNote v; memset(&v, 0, sizeof v); return v; }
static ShclTrivia *triv_mut(ShclArena *a, ShclNode *n) {
	if (!n->trivia) { n->trivia = (ShclTrivia *)arena_alloc(a, sizeof(ShclTrivia)); memset(n->trivia, 0, sizeof(ShclTrivia)); }
	return n->trivia;
}

/* Which trivia list a line sits in. */
typedef enum { SITE_LEADING, SITE_INSIDE, SITE_AFTER, SITE_AMONG, SITE_ORPHANS, SITE_HEAD } ShclSite;

/* The as-authored name spelling; empty name_src means "same as name". */
static ShclStr node_authored(const ShclNode *n) { return n->name_src.n ? n->name_src : n->name; }
/* Store a name's authored spelling: the empty sentinel when it matches the
   folded name, so the duplicate string never gets allocated. */
static ShclStr spelled(ShclArena *a, ShclStr name, ShclStr name_src) {
	return s_eq(name_src, name) ? s_empty() : s_dup(a, name_src);
}

/* The lines among a list's items and the comments on them, back in item order after another list's went on the end. Ties stay as they were, which qsort alone doesn't promise. An insertion sort is quadratic on 2 long lists end to end. */
typedef struct { size_t at, was; } ShclItemAt;
static int item_at_cmp(const void *x, const void *y) { // NOLINT(bugprone-easily-swappable-parameters): qsort's signature
	const ShclItemAt *a = (const ShclItemAt *)x, *b = (const ShclItemAt *)y;
	if (a->at != b->at) return a->at < b->at ? -1 : 1;
	return (a->was > b->was) - (a->was < b->was);
}
static void among_sort(ShclArena *t, ShclVecAmong *v) {
	size_t n = 1;
	while (n < v->len && v->data[n - 1].before <= v->data[n].before) n++;
	if (n >= v->len) return;
	ShclItemAt *at = (ShclItemAt *)arena_alloc(t, v->len * sizeof *at);
	ShclAmong *was = (ShclAmong *)arena_alloc(t, v->len * sizeof *was);
	for (size_t i = 0; i < v->len; i++) { at[i].at = v->data[i].before; at[i].was = i; was[i] = v->data[i]; }
	qsort(at, v->len, sizeof *at, item_at_cmp);
	for (size_t i = 0; i < v->len; i++) v->data[i] = was[at[i].was];
}
static void notes_sort(ShclArena *t, ShclVecNote *v) {
	size_t n = 1;
	while (n < v->len && v->data[n - 1].at <= v->data[n].at) n++;
	if (n >= v->len) return;
	ShclItemAt *at = (ShclItemAt *)arena_alloc(t, v->len * sizeof *at);
	ShclNote *was = (ShclNote *)arena_alloc(t, v->len * sizeof *was);
	for (size_t i = 0; i < v->len; i++) { at[i].at = v->data[i].at; at[i].was = i; was[i] = v->data[i]; }
	qsort(at, v->len, sizeof *at, item_at_cmp);
	for (size_t i = 0; i < v->len; i++) v->data[i] = was[at[i].was];
}
static void sort_item_lines(shcl_doc *d, size_t node) {
	ShclTrivia *t = NODE(d, node).trivia;
	if (t) { among_sort(&d->scratch, &t->among); notes_sort(&d->scratch, &t->notes); }
}

/* Merge a later instance into an earlier one under the in-file merge rule:
   children and trivia move over, first trailing wins (a second demotes to a
   leading line), first spelling stays. The caller drops the loser from the
   parent's child list; it keeps its arena slot, unreferenced. It also calls
   sort_item_lines before anything reads those lines in order: the parser once,
   after its last fold, since a list repeated 80,000 times was sorted each time (2026122215024809). */
static void fold_node_into(shcl_doc *d, size_t survivor, size_t loser) { // NOLINT(bugprone-easily-swappable-parameters): survivor first, as in the Rust twin
	ShclArena *a = &d->arena;
	ShclVecSize kids = NODE(d, loser).children;
	/* The lines that opened the loser's block sit right above its first
	   child, which now follows the survivor's last one. */
	ShclTrivia *lh = NODE(d, loser).trivia;
	if (lh && lh->head.len && NODE(d, survivor).children.len) {
		ShclVecSize *sk = &NODE(d, survivor).children;
		ShclTrivia *at = triv_mut(a, &NODE(d, sk->data[sk->len - 1]));
		for (size_t k = 0; k < lh->head.len; k++) ShclVecLead_push(a, &at->after, lh->head.data[k]);
		lh->head.len = 0;
	}
	for (size_t k = 0; k < kids.len; k++) {
		NODE(d, kids.data[k]).parent = survivor;
		ShclVecSize_push(a, &NODE(d, survivor).children, kids.data[k]);
	}
	NODE(d, loser).children.len = 0;
	const ShclTrivia *lt = NODE(d, loser).trivia;
	if (lt) {
		NODE(d, loser).trivia = NULL;
		ShclTrivia *st = triv_mut(a, &NODE(d, survivor));
		for (size_t k = 0; k < lt->leading.len; k++)
			ShclVecLead_push(a, &st->leading, lt->leading.data[k]);
		for (size_t k = 0; k < lt->head.len; k++)
			ShclVecLead_push(a, &st->head, lt->head.data[k]);
		if (lt->trailing.n) {
			if (st->trailing.n == 0) st->trailing = lt->trailing;
			else ShclVecLead_push(a, &st->leading, lead_plain(lt->trailing));
		}
		for (size_t k = 0; k < lt->after.len; k++)
			ShclVecLead_push(a, &st->after, lt->after.data[k]);
		for (size_t k = 0; k < lt->inside.len; k++)
			ShclVecLead_push(a, &st->inside, lt->inside.data[k]);
		for (size_t k = 0; k < lt->among.len; k++)
			ShclVecAmong_push(a, &st->among, lt->among.data[k]);
		for (size_t k = 0; k < lt->notes.len; k++)
			ShclVecNote_push(a, &st->notes, lt->notes.data[k]);
	}
}

static ShclValue v_empty(void) { ShclValue v; memset(&v, 0, sizeof v); v.kind = V_EMPTY; return v; }
static int v_is_empty(const ShclValue *v) { return v->kind == V_EMPTY; }

static ShclStr emit_array(ShclArena *a, const ShclElement *els, size_t n);
/* Human/display form; also what selectors match against (case-sensitive). An
   array is its canonical bracket form, so `x: 80` and `x: [80]` never display
   alike. */
static ShclStr value_display(ShclArena *a, const ShclValue *v) {
	if (v->kind == V_EMPTY) return s_empty();
	if (v->kind == V_RAW) return v->raw->content;
	if (v->kind == V_CELL) return v->els[0].text;
	return emit_array(a, v->els, v->nels);
}
/* True when a source value spelling is exactly the display form - the case
   where src need not be stored, since raw_of's fallback reproduces it. */
static int src_matches_display(ShclArena *a, const ShclValue *v, ShclStr s) {
	switch (v->kind) {
	case V_EMPTY: return s.n == 0;
	case V_RAW: return s_eq(s, v->raw->content);
	case V_CELL: return s_eq(s, v->els[0].text);
	case V_ARRAY: return s_eq(s, value_display(a, v));
	}
	return 0;
}

// --- Tokenizer - the one place the lexical rules live ------------------------
//
// Every reading of a line's parts goes through tokenize: the parser's line
// dispatch, the path scanner behind every lookup and setter, the comment and
// comma splits, the element cap, the unterminated-quote check, shcl_set_literal
// and the CLI's --set split. Seven scanners used to have their own copy of
// these rules, and every scanner defect since July was two of them
// disagreeing. The rules, one sentence each:
//
// - A piece (a name, a selector body, a value element) is quoted only when
//   its first character is a quote and the next matching quote is the last
//   thing before the piece ends. A backtick quotes a value element the same
//   way, as a raw value. A backslash is plain text everywhere. A piece that
//   began with a quote it never closed is kept literally, and the parser
//   refuses its line (E017).
// - `◉NAME◉` escapes are read in bare and quoted value text, quoted
//   names and selector bodies, never in a backtick value, a bare name, a
//   comment or a raw block (resolve_marks).
// - `#` outside quotes and backticks opens a comment, wherever it sits.
// - A space, a tab and a carriage return are blanks: trimmed at a piece's
//   edge. A bare value or list item may hold spaces; any other whitespace in
//   it, and any at all in an array element or selector body, the parser
//   refuses (E025), along with a quote, a bracket, and a colon with a blank
//   or the end after it.
// - A bare name is an ASCII letter, then ASCII letters, digits, `-` and `_`.
//   A file line's name that breaks only that rule still reads, up to the
//   separator, a dot, a bracket or a comment, and is marked misspelled
//   (E014). A `(` right after a name opens a selector, whose bare body runs
//   to the first `)`. A `[` there is the old selector spelling: read the
//   same way, to its `]`, and noted, so the parser refuses it (E029).
// - A value is split on unquoted commas with a blank, a comment or the end
//   after them, each piece trimmed; any other comma is text (`rw,noatime`).
//   More than one piece outside brackets is a bare comma, which the parser
//   refuses (E026). Inside brackets every comma splits.
// - A value that starts with `[` is a bracket array: its pieces run to the
//   `]` that closes it, and nothing but a comment may follow. A bare `[` or
//   `]` inside, an empty piece, or no `]` on the line is malformed, which the
//   parser refuses (E019). `[]` is the empty array.
//
// Under SHCL_RULES_V2 the tokenizer reads the 2.x spellings instead, for
// shcl_migrate: every comma splits, a backslash shields the next character in
// bare and single-quoted value text, a bare selector body still runs to its
// first `]`, a separator followed by `[` is the selector sugar, and an open
// quote swallows the rest of the line.
// A quote left open in a line's name half, as in `a[b'c]`, keeps a `#`
// after it as text up to that quote's close. Under the private SHCL_LEX_PIN it reads
// the spellings of the pins from 3.0-1f8 to 3.0-a37, for their conversion
// step: every comma splits, a backslash escapes in double quotes only, a
// selector is in brackets, and a `[` after the separator is plain text.
//
// The two span vectors grow in whatever arena the caller hands over - the
// parser's scratch for a parse, the read arena for the public entry points -
// and a tokens struct reused across lines keeps its capacity. Nothing is
// copied out of the text.

typedef shcl_quote ShclQuote; typedef shcl_piece ShclPiece; typedef shcl_seg_tok ShclSegTok;
typedef shcl_tokens ShclTokens; typedef shcl_rules ShclRules;

/* shcl_rules, and the rules the pins from 3.0-1f8 to 3.0-a37 read by, which
   only their conversion step asks for, so they aren't public. PIN: every
   comma splits, a backslash escapes in double quotes and nowhere else, a
   selector is in brackets, and a `[` after the separator is bracket text,
   which they refused. */
typedef enum { SHCL_LEX_CURRENT, SHCL_LEX_V2, SHCL_LEX_PIN } ShclLex;
static ShclLex lex_of(ShclRules r) { return r == SHCL_RULES_V2 ? SHCL_LEX_V2 : SHCL_LEX_CURRENT; }

static void tok_clear(ShclTokens *t) {
	t->nseg = 0; t->has_sep = 0; t->sep = 0; t->value_start = 0; t->value_end = 0; t->nelem = 0;
	t->has_array = 0; t->array = 0; t->has_array_fault = 0; t->array_fault_at = 0; t->array_fault_why = NULL;
	t->has_comment = 0; t->comment = 0; t->has_fault = 0; t->fault_at = 0; t->fault_why = NULL; t->capped = 0;
	t->has_misspelled = 0; t->misspelled = 0; t->has_bracket_selector = 0; t->bracket_selector = 0;
	t->has_glued = 0; t->glued = 0;
}
static void tok_push_seg(ShclArena *a, ShclTokens *t, ShclSegTok s) {
	if (t->nseg == t->seg_cap) { size_t nc = t->seg_cap ? t->seg_cap * 2 : 8; t->segments = (ShclSegTok *)arena_grow(a, t->segments, t->seg_cap, nc, sizeof(ShclSegTok)); t->seg_cap = nc; }
	t->segments[t->nseg++] = s;
}
static void tok_push_elem(ShclArena *a, ShclTokens *t, ShclPiece p) {
	if (t->nelem == t->elem_cap) { size_t nc = t->elem_cap ? t->elem_cap * 2 : 8; t->elements = (ShclPiece *)arena_grow(a, t->elements, t->elem_cap, nc, sizeof(ShclPiece)); t->elem_cap = nc; }
	t->elements[t->nelem++] = p;
}
static void tok_fault(ShclTokens *t, size_t at, const char *why) { t->has_fault = 1; t->fault_at = at; t->fault_why = why; }
static void tok_array_fault(ShclTokens *t, size_t at, const char *why) { t->has_array_fault = 1; t->array_fault_at = at; t->array_fault_why = why; }
static int piece_quoted(ShclQuote q) { return q == SHCL_QUOTE_SINGLE || q == SHCL_QUOTE_DOUBLE; }
static size_t min_sz(size_t a, size_t b) { return a < b ? a : b; }

size_t shcl_tokens_element_count(const shcl_tokens *t) {
	size_t n = 0;
	for (size_t i = 0; i < t->nelem; i++) if (t->elements[i].quote != SHCL_QUOTE_NONE || t->elements[i].end > t->elements[i].start) n++;
	return n;
}

static void skip_wsp(ShclStr s, size_t *pos) { while (*pos < s.n && is_wsp((unsigned char)s.p[*pos])) (*pos)++; }

static int white_space(uint32_t c);
/* Byte length of the blank at s.p[i], or 0. 2.x trimmed every Unicode
   White_Space character at a piece's edges, a no-break space and a vertical
   tab included, so its rules count those as blanks too. */
static size_t blank_len(ShclStr s, size_t i, ShclLex rules) {
	unsigned char b = (unsigned char)s.p[i];
	if (is_wsp(b)) return 1;
	if (rules != SHCL_LEX_V2 || b < 0x0B || (b > 0x0C && b < 0x80)) return 0;
	uint32_t c;
	size_t n = utf8_decode(s.p, s.n, i, &c);
	return (n > 1 || b < 0x80) && white_space(c) ? n : 0;
}
static void skip_blank(ShclStr s, size_t *pos, ShclLex rules) {
	size_t n;
	while (*pos < s.n && (n = blank_len(s, *pos, rules)) != 0) *pos += n;
}

/* Byte length of the UTF-8 character at s.p[i]. The scan only ever compares
   against ASCII structure characters, which UTF-8 guarantees cannot appear
   inside a multibyte sequence, so it advances by whole characters and every
   offset it records is a character boundary. A byte that starts nothing, or a
   sequence cut short, steps only over the continuation bytes really there, so
   it never hides a quote or runs past the end (2026100511212359). */
static size_t utf8_len(ShclStr s, size_t i) {
	unsigned char b = (unsigned char)s.p[i];
	size_t want = b >= 0xC0 && b < 0xE0 ? 2 : b >= 0xE0 && b < 0xF0 ? 3 : b >= 0xF0 && b < 0xF8 ? 4 : 1;
	size_t n = 1;
	while (n < want && i + n < s.n && ((unsigned char)s.p[i + n] & 0xC0) == 0x80) n++;
	return n;
}
/* Where the character ending at at starts, with s split as utf8_len splits it,
   so a walk back counts what a walk forward counts. Skipping continuation bytes
   alone didn't, and on bytes that aren't UTF-8 walked past 0 (2026121611571429). */
static size_t utf8_back(ShclStr s, size_t at) {
	for (size_t back = 1; back <= 4 && back <= at; back++) {
		size_t j = at - back;
		if (((unsigned char)s.p[j] & 0xC0) != 0x80) return j + utf8_len(s, j) == at ? j : at - 1;
	}
	return at - 1;
}

/* Where a file line's bare name that breaks the spelling rule stops. */
static int name_stop(unsigned char b, char sep) {
	switch (b) {
	case '.': case '(': case ')': case '[': case ']': case '#': case ',': case '"': case '\'': case '`': case '\n': return 1;
	default: return b == (unsigned char)sep;
	}
}

/* Offset of the quote that closes the one at pos; 0 when there is none. 2.x
   read a backslash as an escape inside quotes; now it is text. */
static int quote_close(ShclStr s, size_t pos, ShclLex rules, size_t *close) {
	char q = s.p[pos];
	int escapes = rules == SHCL_LEX_V2 || (rules == SHCL_LEX_PIN && q == '"');
	size_t i = pos + 1;
	while (i < s.n) {
		if (escapes && s.p[i] == '\\' && i + 1 < s.n) { i += 1 + utf8_len(s, i + 1); continue; }
		if (s.p[i] == q) { *close = i; return 1; }
		i += utf8_len(s, i);
	}
	return 0;
}

/* True when the byte at i opens a comment. Being outside quotes is the
   caller's business. */
static int comment_at(ShclStr s, size_t i) {
	return s.p[i] == '#';
}

#define SHCL_GLUED_HINT "a '#' against text opens a comment; quote the value if the '#' is part of it"

/* Whether the comment a bare piece ended at, the `#` at `at`, is against
   text: the piece's last character sits right before it, or the piece is
   empty and a character other than a blank or `#` follows (H008).
   `port: 80  # main` and `a: # note` are plain comments. */
static int glued_comment(ShclStr s, const ShclPiece *p, size_t at) {
	if (p->quote == SHCL_QUOTE_SINGLE || p->quote == SHCL_QUOTE_DOUBLE || p->quote == SHCL_QUOTE_BACKTICK) return 0;
	if (p->end > p->start) return p->end == at;
	if (at + 1 >= s.n) return 0;
	char c = s.p[at + 1];
	return c != ' ' && c != '\t' && c != '\r' && c != '#';
}

/* A comma at `at` with a blank, a comment or the end after it. Only that one
   splits a value outside brackets; `rw,noatime` is one piece. */
static int loose_comma(ShclStr s, size_t at) {
	if (at + 1 >= s.n) return 1;
	char c = s.p[at + 1];
	return c == ' ' || c == '\t' || c == '\r' || c == '#';
}

/* One piece from pos: a value element up to an unquoted comma or comment, or
   a selector body up to an unquoted `)` or `]` (term). Fills the trimmed
   piece and returns the offset of what ended it: the terminator, a comment's
   `#`, or the end of the text. comments is 0 only for a selector body in a
   lookup path, where a `#` opens nothing. In a bracket array (array) the
   `]` that closes it ends a value element too, and every comma does;
   elsewhere only a loose one does, 2.x aside. */
static size_t scan_piece(ShclStr s, size_t pos, char term, ShclLex rules, int comments, int array, ShclPiece *out) {
	/* 2.x's wider trim is taken for a value piece only. The selector arm of
	   migrate cuts a body by its own offsets. */
	ShclLex edges = term == ',' ? rules : SHCL_LEX_CURRENT;
	skip_blank(s, &pos, edges);
	size_t start = pos;
	ShclQuote quote = SHCL_QUOTE_NONE;
	int every_comma = term != ',' || array || rules != SHCL_LEX_CURRENT;
	/* A backtick quotes a raw value element. 2.x had none, a selector body
	   takes none, and a run of three opens a raw block instead. */
	int tick = rules == SHCL_LEX_CURRENT && term == ',' && !(pos + 3 <= s.n && memcmp(s.p + pos, "```", 3) == 0);
	if (pos < s.n && (s.p[pos] == '"' || s.p[pos] == '\'' || (tick && s.p[pos] == '`'))) {
		size_t close;
		if (quote_close(s, pos, rules, &close)) {
			/* A value piece may also end at a comment or the line end; a
			   selector body ends at its bracket and nowhere else. */
			size_t i = close + 1;
			skip_blank(s, &i, edges);
			int ended;
			if (i < s.n) {
				char c = s.p[i];
				ended = (c == term && (every_comma || loose_comma(s, i))) || (array && c == ']') || (term == ',' && comments && comment_at(s, i));
			} else ended = term == ',';
			if (ended) {
				out->start = pos + 1; out->end = close;
				out->quote = s.p[pos] == '"' ? SHCL_QUOTE_DOUBLE : s.p[pos] == '`' ? SHCL_QUOTE_BACKTICK : SHCL_QUOTE_SINGLE;
				return i;
			}
			/* Text after the closing quote: the quote was a character after
			   all, and the scan restarts at it. 2.x went on from the close
			   with the quotes read as a pair. */
			quote = SHCL_QUOTE_OPEN;
			if (rules == SHCL_LEX_V2) pos = close + 1;
		} else {
			quote = SHCL_QUOTE_OPEN;
			if (rules == SHCL_LEX_V2) {
				/* 2.x: an open quote swallowed the rest of the line. */
				size_t end = start;
				for (size_t i = start; i < s.n;) {
					size_t k = blank_len(s, i, edges);
					if (k) i += k;
					else { i += utf8_len(s, i); end = min_sz(i, s.n); }
				}
				out->start = start; out->end = end; out->quote = quote;
				return s.n;
			}
		}
	}
	/* 2.x shielded a backslash in value text only. A bare selector body ran to its first `]`, the same as now, so shielding one here would hide the `]`. Now a backslash is text. */
	int shield = rules == SHCL_LEX_V2 && term == ',';
	size_t content_end = start;
	while (pos < s.n) {
		unsigned char b = (unsigned char)s.p[pos];
		if (shield && b == '\\' && pos + 1 < s.n) {
			/* It trimmed a piece before it read the escapes, so a blank after the backslash is an edge until more text follows. */
			size_t edge = pos + 1;
			pos = edge + utf8_len(s, edge);
			content_end = blank_len(s, edge, edges) ? edge : min_sz(pos, s.n);
			continue;
		}
		/* 2.0 read a quote inside a piece as text, but a comma or a `#`
		   before its close did not end the piece. One that never closes is
		   text too, as `don't` is, and so is the rest of the line after it. */
		if (shield && (b == '"' || b == '\'')) {
			size_t close;
			if (quote_close(s, pos, rules, &close)) { pos = close + 1; content_end = pos; continue; }
			while (pos < s.n) {
				size_t k = blank_len(s, pos, edges);
				if (k) pos += k;
				else { pos += utf8_len(s, pos); content_end = min_sz(pos, s.n); }
			}
			break;
		}
		if (b == (unsigned char)term) {
			if (every_comma || loose_comma(s, pos)) break;
		} else if ((array && b == ']') || (comments && comment_at(s, pos))) break;
		int blank = blank_len(s, pos, edges) != 0;
		pos += utf8_len(s, pos);
		if (!blank) content_end = min_sz(pos, s.n);
	}
	/* 2.x judged a value piece quoted by its shape after the scan: a quote at
	   both ends, the last one not escaped, however many closes sat between. A
	   selector body had to close right before its `]`, or the line was E014. */
	if (rules == SHCL_LEX_V2 && term == ',' && quote == SHCL_QUOTE_OPEN && content_end - start >= 2 && s.p[content_end - 1] == s.p[start]) {
		size_t run = 0;
		while (run < content_end - 1 - start && s.p[content_end - 2 - run] == '\\') run++;
		if (run % 2 == 0) {
			out->start = start + 1; out->end = content_end - 1;
			out->quote = s.p[start] == '"' ? SHCL_QUOTE_DOUBLE : SHCL_QUOTE_SINGLE;
			return min_sz(pos, s.n);
		}
	}
	out->start = start; out->end = content_end; out->quote = quote;
	return min_sz(pos, s.n);
}

static void scan_array(ShclArena *a, ShclStr text, size_t from, size_t open_at, ShclTokens *out);

/* The value half: everything from `from` on, split into pieces, with the
   comment found on the way. */
/* 2.0's comment strip from pos to end, with the quote *open already open (0
   for none): a backslash shields the next character, and a quote opens until
   the same quote. Leaves in *open the quote still open at end, and gives the
   first `#` outside quotes, where the strip stopped, or end for none. */
static size_t v2_quotes(ShclStr s, size_t pos, size_t end, unsigned char *open) {
	while (pos < end) {
		unsigned char b = (unsigned char)s.p[pos];
		if (b == '\\') { pos += 1 + (pos + 1 < end ? utf8_len(s, pos + 1) : 0); continue; }
		if (*open) { if (b == *open) *open = 0; }
		else if (b == '"' || b == '\'') *open = b;
		else if (b == '#') return pos;
		pos += utf8_len(s, pos);
	}
	return end;
}

static void scan_value(ShclArena *a, ShclStr text, size_t from, ShclLex rules, int comments, ShclTokens *out) {
	if (rules == SHCL_LEX_CURRENT) {
		size_t at = from; skip_wsp(text, &at);
		if (at < text.n && text.p[at] == '[') { scan_array(a, text, from, at, out); return; }
	}
	size_t pos = from, stop_at, count = 0;
	for (;;) {
		ShclPiece piece; size_t stop = scan_piece(text, pos, ',', rules, comments, 0, &piece);
		tok_push_elem(a, out, piece);
		if (piece.quote != SHCL_QUOTE_NONE || piece.end > piece.start) {
			count++;
			if (out->cap && count > out->cap) { out->capped = 1; out->value_start = from; out->value_end = from; return; }
		}
		if (stop < text.n && text.p[stop] == ',') { pos = stop + 1; continue; }
		if (stop < text.n) {
			out->has_comment = 1; out->comment = stop;
			if (glued_comment(text, &piece, stop)) { out->has_glued = 1; out->glued = stop; }
		}
		stop_at = stop;
		break;
	}
	size_t va = from; skip_wsp(text, &va);
	size_t vb = stop_at;
	while (vb > va && is_wsp((unsigned char)text.p[vb - 1])) vb--;
	out->value_start = min_sz(va, vb); out->value_end = vb;
	if (out->nelem) {
		ShclPiece *last = &out->elements[out->nelem - 1];
		if (last->quote != SHCL_QUOTE_SINGLE && last->quote != SHCL_QUOTE_DOUBLE && last->quote != SHCL_QUOTE_BACKTICK && last->end > vb)
			last->end = vb > last->start ? vb : last->start;
	}
}

/* A bracket array from the `[` at open_at: its pieces, each up to an unquoted
   comma or the `]` that closes it, then nothing but a comment. A fault is
   noted and the scan goes on, so the comment is still found. Past the element
   cap the scan stops, as a bare value's does: the line is refused for that
   whatever else is wrong with it. */
static void scan_array(ShclArena *a, ShclStr s, size_t from, size_t open_at, ShclTokens *out) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	out->has_array = 1; out->array = open_at;
	size_t pos = open_at + 1, count = 0, stop_at;
	int closed = 0; size_t close = 0;
	for (;;) {
		ShclPiece piece; size_t stop = scan_piece(s, pos, ',', SHCL_LEX_CURRENT, 1, 1, &piece);
		tok_push_elem(a, out, piece);
		if (piece.quote == SHCL_QUOTE_NONE && piece.end == piece.start) {
			/* `[]`, blanks or not, is the empty array; any other empty piece
			   is a slip. */
			int only = out->nelem == 1 && stop < s.n && s.p[stop] == ']';
			if (!only && !out->has_array_fault) tok_array_fault(out, piece.start, "an empty element");
		} else {
			count++;
			if (out->cap && count > out->cap) { out->capped = 1; out->value_start = from; out->value_end = from; return; }
			if (piece.quote == SHCL_QUOTE_NONE && !out->has_array_fault) {
				const char *k = (const char *)memchr(s.p + piece.start, '[', piece.end - piece.start);
				if (k) tok_array_fault(out, (size_t)(k - s.p), "a '[' inside an array");
			}
		}
		if (stop < s.n && s.p[stop] == ',') { pos = stop + 1; continue; }
		if (stop < s.n && s.p[stop] == ']') { closed = 1; close = stop; }
		else if (stop < s.n && glued_comment(s, &piece, stop)) { out->has_glued = 1; out->glued = stop; }
		stop_at = stop;
		break;
	}
	size_t end = stop_at;
	if (closed) {
		size_t after = close + 1; skip_wsp(s, &after);
		end = after;
		if (after < s.n && !comment_at(s, after)) {
			if (!out->has_array_fault) tok_array_fault(out, after, "text after ']'");
			/* The comment past the stray text, found the way a value finds it. */
			for (;;) {
				ShclPiece piece; size_t stop = scan_piece(s, after, ',', SHCL_LEX_CURRENT, 1, 0, &piece);
				if (stop < s.n && s.p[stop] == ',') { after = stop + 1; continue; }
				if (stop < s.n && glued_comment(s, &piece, stop)) { out->has_glued = 1; out->glued = stop; }
				end = stop;
				break;
			}
		}
	} else {
		/* The one fault a reader can see from the outside, so it wins. */
		tok_array_fault(out, open_at, "no closing ']' on the line");
	}
	if (end < s.n) { out->has_comment = 1; out->comment = end; }
	if (out->nelem == 1 && out->elements[0].quote == SHCL_QUOTE_NONE && out->elements[0].end == out->elements[0].start) out->nelem = 0;
	size_t b = end;
	while (b > open_at && is_wsp((unsigned char)s.p[b - 1])) b--;
	out->value_start = open_at; out->value_end = b;
}
static void lex_value(ShclArena *a, ShclStr text, size_t from, ShclLex rules, ShclTokens *out) {
	tok_clear(out);
	scan_value(a, text, from, rules, 1, out);
}
static void tokenize_value(ShclArena *a, ShclStr text, size_t from, ShclRules rules, ShclTokens *out) {
	lex_value(a, text, from, lex_of(rules), out);
}

/* Tokenize one line (sep = ':') or one lookup path (path: the bare `*` name
   wildcard is admitted, and a `#` in a selector body opens no comment); the
   CLI's --set passes '='. out is cleared and reused, so a parse allocates
   once per document rather than once per line. text is the line after its
   indent, or the path. */
static void lex_line(ShclArena *a, ShclStr text, char sep, int path, ShclLex rules, ShclTokens *out) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order; sep is a char literal
	tok_clear(out);
	ShclStr s = text;
	size_t pos = 0;
	for (;;) {
		skip_wsp(s, &pos);
		if (pos >= s.n) { tok_fault(out, pos, "expected a field name"); return; }
		ShclSegTok seg; memset(&seg, 0, sizeof seg);
		if (s.p[pos] == '"' || s.p[pos] == '\'') {
			size_t close;
			if (!quote_close(s, pos, rules, &close)) { tok_fault(out, pos, "unterminated quote in a field name"); return; }
			seg.name.start = pos + 1; seg.name.end = close;
			seg.name.quote = s.p[pos] == '"' ? SHCL_QUOTE_DOUBLE : SHCL_QUOTE_SINGLE;
			pos = close + 1;
		} else if (path && s.p[pos] == '*') {
			seg.star = 1; pos++;
			seg.name.start = pos - 1; seg.name.end = pos; seg.name.quote = SHCL_QUOTE_NONE;
		} else {
			size_t start = pos;
			while (pos < s.n && is_bare_name_char((unsigned char)s.p[pos])) pos++;
			/* A file line's name that breaks only the spelling rule still
			   reads, so the lines under it can load under it (E014). A lookup
			   path takes the old bare run, any first character. A name led by
			   a byte order mark does not read: at the start of a file the load
			   strips the mark, so the line would bind as something else. One
			   led by a `*` is a list item's line, which never gets here. */
			int bom = start + 3 <= s.n && (unsigned char)s.p[start] == 0xEF && (unsigned char)s.p[start + 1] == 0xBB && (unsigned char)s.p[start + 2] == 0xBF;
			if (!path && rules == SHCL_LEX_CURRENT && s.p[start] != '*' && !bom) {
				size_t run = pos, end = pos;
				while (pos < s.n && !name_stop((unsigned char)s.p[pos], sep)) {
					unsigned char b = (unsigned char)s.p[pos];
					pos += utf8_len(s, pos);
					if (!is_wsp(b)) end = min_sz(pos, s.n);
				}
				pos = end;
				unsigned char c0 = (unsigned char)s.p[start];
				int letter = (c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z');
				if (end > start && !out->has_misspelled && (run < end || !letter)) { out->has_misspelled = 1; out->misspelled = start; }
			}
			if (pos == start) { tok_fault(out, pos, "expected a field name"); return; }
			seg.name.start = start; seg.name.end = pos; seg.name.quote = SHCL_QUOTE_NONE;
		}
		skip_wsp(s, &pos);
		/* 2.x wrote a selector in brackets only. Now it is parens, and a
		   bracket one still reads, to its `]`, so the parser can say why. */
		int have_open = 0; size_t open = 0; char close = ']';
		if (pos < s.n && s.p[pos] == '(' && rules == SHCL_LEX_CURRENT) { have_open = 1; open = pos; close = ')'; }
		else if (pos < s.n && s.p[pos] == '[') {
			if (rules == SHCL_LEX_CURRENT && !out->has_bracket_selector) { out->has_bracket_selector = 1; out->bracket_selector = pos; }
			have_open = 1; open = pos;
		}
		if (!have_open && rules == SHCL_LEX_V2 && pos < s.n && s.p[pos] == sep) {
			size_t q = pos + 1; skip_wsp(s, &q);
			if (q < s.n && s.p[q] == '[') { have_open = 1; open = q; }
		}
		if (have_open) {
			if (seg.star) { tok_fault(out, open, "selector on a name wildcard"); return; }
			ShclPiece piece; size_t stop = scan_piece(s, open + 1, close, rules, !path, 0, &piece);
			if (!path && stop < s.n && comment_at(s, stop) && glued_comment(s, &piece, stop)) { out->has_glued = 1; out->glued = stop; }
			if (stop >= s.n || s.p[stop] != close) { tok_fault(out, open, "unterminated selector"); return; }
			if (piece.end == piece.start && piece.quote == SHCL_QUOTE_NONE) { tok_fault(out, open, "empty selector"); return; }
			if (piece.quote == SHCL_QUOTE_OPEN && rules == SHCL_LEX_V2) { tok_fault(out, open, "unterminated quote in a selector"); return; }
			seg.selector = piece; seg.has_selector = 1;
			pos = stop + 1;
			skip_wsp(s, &pos);
		}
		tok_push_seg(a, out, seg);
		if (pos >= s.n) return;
		char b = s.p[pos];
		if (b == '.') { pos++; continue; }
		/* 2.0 stripped a comment off the whole line before reading its path,
		   so a quote left open in the name half, as in `a[b'c]`, kept a `#`
		   after it as text up to that quote's close. Commas split the value
		   alone, so only where the comment starts moves. */
		unsigned char carried = 0;
		if (rules == SHCL_LEX_V2 && !path) (void)v2_quotes(s, 0, pos, &carried);
		if (b == sep) {
			out->has_sep = 1; out->sep = pos;
			if (!carried) { scan_value(a, text, pos + 1, rules, 1, out); return; }
			size_t comment = v2_quotes(s, pos + 1, s.n, &carried);
			scan_value(a, s_slice(text, 0, comment), pos + 1, rules, 0, out);
			if (comment < s.n) { out->has_comment = 1; out->comment = comment; }
			return;
		}
		/* 2.0 read that `#` as text after the path, and refused the line. */
		if (comment_at(s, pos) && carried) { tok_fault(out, pos, "unexpected character after the path"); return; }
		if (comment_at(s, pos)) { out->has_comment = 1; out->comment = pos; return; }
		tok_fault(out, pos, "unexpected character after the path");
		return;
	}
}
static void tokenize(ShclArena *a, ShclStr text, char sep, int path, ShclRules rules, ShclTokens *out) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order; sep is a char literal
	lex_line(a, text, sep, path, lex_of(rules), out);
}

/* The two arrays belong to the arena they were grown in. Kept across a
   second document, the next push would write into the first one's memory,
   and once that one is freed, into memory nobody owns. A guard, not a
   promise: a freed document whose address comes back looks the same, so the
   header asks the caller to zero the struct. A per-document serial would
   need a global counter, and C99 has no atomics to keep two threads off it. */
static void tok_adopt(ShclArena *a, shcl_tokens *t) {
	if (t->arena == a) return;
	t->segments = NULL; t->seg_cap = 0; t->nseg = 0;
	t->elements = NULL; t->elem_cap = 0; t->nelem = 0;
	t->arena = a;
}
void shcl_tokenize(shcl_doc *d, const char *text, size_t len, char sep, int path, shcl_rules rules, shcl_tokens *out) { // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer; sep is a char
	ShclStr s; s.p = text ? text : ""; s.n = len;
	tok_adopt(&d->reads, out);
	tokenize(&d->reads, s, sep, path, rules, out);
}
void shcl_tokenize_value(shcl_doc *d, const char *text, size_t len, size_t from, shcl_rules rules, shcl_tokens *out) { // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
	ShclStr s; s.p = text ? text : ""; s.n = len;
	tok_adopt(&d->reads, out);
	tokenize_value(&d->reads, s, from, rules, out);
}

/* Whether a piece's escapes are read: bare and quoted text. A backtick value
   is raw, and an open piece is refused before anything reads it. */
static int decodes(ShclQuote q) { return q == SHCL_QUOTE_NONE || q == SHCL_QUOTE_SINGLE || q == SHCL_QUOTE_DOUBLE; }
static int resolve_marks(ShclArena *a, ShclStr raw, ShclStr *out, ShclStr *why);

/* The text of a piece as the reader sees it: escapes applied, except in a
   backtick value, which is as written - the slice it came in as when there
   is nothing to resolve, so the store sites own the copy question (s_keep,
   or an explicit dup). A bare field name takes no escapes either; path_of
   reads those. */
static ShclStr piece_text(ShclArena *a, const ShclPiece *p, ShclStr text) {
	ShclStr raw = s_slice(text, p->start, p->end);
	if (!decodes(p->quote) || !has_mark(raw)) return raw;
	ShclStr out, why;
	return resolve_marks(a, raw, &out, &why) ? out : raw;
}

static ShclElMark mark_of(ShclQuote q) {
	switch (q) {
	case SHCL_QUOTE_SINGLE: return MARK_SINGLE;
	case SHCL_QUOTE_DOUBLE: return MARK_DOUBLE;
	case SHCL_QUOTE_BACKTICK: return MARK_BACKTICK;
	default: return MARK_BARE;
	}
}

/* The element a value piece makes; 0 for an empty bare slot (dropped, never
   an error). */
static int element_of(ShclArena *a, const ShclPiece *p, ShclStr text, ShclElement *out) {
	if (p->quote == SHCL_QUOTE_NONE && p->end == p->start) return 0;
	out->text = piece_text(a, p, text);
	out->mark = mark_of(p->quote);
	return 1;
}

// The value the tokenized pieces give: an array for a bracket array, else the
// one element, or Empty. A second piece outside brackets is a bare comma,
// which every caller refuses first (E026). Element texts go into `a` (only
// when built - see piece_text); the growing element vector is a per-call
// temporary and goes to `tmp`, so only the exact-size final array reaches the
// document arena.
static ShclValue cell_of_tokens(ShclArena *a, ShclArena *tmp, const ShclTokens *tok, ShclStr text) { // NOLINT(bugprone-easily-swappable-parameters): result arena first, then scratch
	if (!tok->has_array) {
		for (size_t i = 0; i < tok->nelem; i++) {
			ShclElement e;
			if (!element_of(a, &tok->elements[i], text, &e)) continue;
			ShclValue v; memset(&v, 0, sizeof v); v.kind = V_CELL;
			v.els = (ShclElement *)arena_alloc(a, sizeof(ShclElement));
			v.els[0] = e; v.nels = 1;
			return v;
		}
		return v_empty();
	}
	ShclVecEl els = {0};
	for (size_t i = 0; i < tok->nelem; i++) {
		ShclElement e;
		if (element_of(a, &tok->elements[i], text, &e)) ShclVecEl_push(tmp, &els, e);
	}
	ShclValue v; memset(&v, 0, sizeof v); v.kind = V_ARRAY;
	v.els = (ShclElement *)arena_alloc(a, (els.len ? els.len : 1) * sizeof(ShclElement));
	if (els.len) memcpy(v.els, els.data, els.len * sizeof(ShclElement));
	v.nels = els.len;
	return v;
}

// Reads text as the value half of a line - see shcl_set_literal.
static int literal_value(ShclArena *a, ShclArena *tmp, ShclStr text, ShclValue *out);

// gen-escapes.py: begin
/* Generated from Unicode 18.0 by cicd/utility/gen-escapes.py. Edit the script, not this block. */
static const uint32_t invisible_ranges[][2] = {
	{0x0000, 0x0008},
	{0x000B, 0x001F},
	{0x007F, 0x009F},
	{0x00AD, 0x00AD},
	{0x034F, 0x034F},
	{0x061C, 0x061C},
	{0x115F, 0x1160},
	{0x17B4, 0x17B5},
	{0x180B, 0x180F},
	{0x200B, 0x200B},
	{0x200E, 0x200F},
	{0x2028, 0x202E},
	{0x2060, 0x206F},
	{0x3164, 0x3164},
	{0xFE00, 0xFE0F},
	{0xFEFF, 0xFEFF},
	{0xFFA0, 0xFFA0},
	{0xFFF0, 0xFFFB},
	{0x1BCA0, 0x1BCA3},
	{0x1D173, 0x1D17A},
	{0xE0000, 0xE0FFF},
};
static const uint32_t selector_ranges[][2] = {
	{0x180B, 0x180D},
	{0x180F, 0x180F},
	{0xFE00, 0xFE0F},
	{0xE0100, 0xE01EF},
};
static const uint32_t white_space_ranges[][2] = {
	{0x0009, 0x000D},
	{0x0020, 0x0020},
	{0x0085, 0x0085},
	{0x00A0, 0x00A0},
	{0x1680, 0x1680},
	{0x2000, 0x200A},
	{0x2028, 0x2029},
	{0x202F, 0x202F},
	{0x205F, 0x205F},
	{0x3000, 0x3000},
};
static const char escape_mark[] = "\xE2\x97\x89";
static const struct { const char *name; const char *text; size_t len; } escape_names[] = {
	{"NUL", "\x00", 1},
	{"NULL", "\x00", 1},
	{"BEL", "\x07", 1},
	{"BELL", "\x07", 1},
	{"BACKSPACE", "\x08", 1},
	{"BS", "\x08", 1},
	{"TAB", "\x09", 1},
	{"HT", "\x09", 1},
	{"HORIZONTAL_TAB", "\x09", 1},
	{"NEWLINE", "\x0A", 1},
	{"LF", "\x0A", 1},
	{"LINEFEED", "\x0A", 1},
	{"LINE_FEED", "\x0A", 1},
	{"NEW_LINE", "\x0A", 1},
	{"VT", "\x0B", 1},
	{"VERTICAL_TAB", "\x0B", 1},
	{"VERTICALTAB", "\x0B", 1},
	{"FF", "\x0C", 1},
	{"FORM_FEED", "\x0C", 1},
	{"FORMFEED", "\x0C", 1},
	{"CR", "\x0D", 1},
	{"CARRIAGERETURN", "\x0D", 1},
	{"CARRIAGE_RETURN", "\x0D", 1},
	{"CRLF", "\x0D\x0A", 2},
	{"CARRIAGERETURN_LINEFEED", "\x0D\x0A", 2},
	{"CARRIAGE_RETURN_LINE_FEED", "\x0D\x0A", 2},
	{"ESC", "\x1B", 1},
	{"ESCAPE", "\x1B", 1},
	{"DEL", "\x7F", 1},
	{"DELETE", "\x7F", 1},
	{"SPACE", "\x20", 1},
	{"SINGLE_QUOTE", "\x27", 1},
	{"SQUOTE", "\x27", 1},
	{"S_QUOTE", "\x27", 1},
	{"SINGLEQUOTE", "\x27", 1},
	{"DOUBLE_QUOTE", "\x22", 1},
	{"DQUOTE", "\x22", 1},
	{"D_QUOTE", "\x22", 1},
	{"DOUBLEQUOTE", "\x22", 1},
	{"BACK_TICK", "\x60", 1},
	{"BACKTICK", "\x60", 1},
	{"TICK", "\x60", 1},
	{"ESCAPE_CHAR", "\xE2\x97\x89", 3},
	{"FISHEYE", "\xE2\x97\x89", 3},
};
static const char *const code_prefixes[] = {
	"U+",
	"UNICODE+",
	"UNICODE-",
	"UNICODE_",
	"UNICODE",
	"U-",
	"U_",
	"U",
};
// gen-escapes.py: end
static int in_ranges(const uint32_t (*ranges)[2], size_t n, uint32_t c) {
	for (size_t k = 0; k < n && ranges[k][0] <= c; k++) if (c <= ranges[k][1]) return 1;
	return 0;
}
/* Unicode's White_Space, which a bare value or selector body cannot hold. */
static int white_space(uint32_t c) { return in_ranges(white_space_ranges, sizeof white_space_ranges / sizeof *white_space_ranges, c); }

#define ESCAPE_MARK_LEN (sizeof escape_mark - 1)
static const char *find_mark(ShclStr s, size_t from) {
	for (size_t i = from; i + ESCAPE_MARK_LEN <= s.n; i++)
		if (memcmp(s.p + i, escape_mark, ESCAPE_MARK_LEN) == 0) return s.p + i;
	return NULL;
}
static int has_mark(ShclStr s) { return find_mark(s, 0) != NULL; }

static ShclStr v_one_line(ShclArena *a, ShclStr t);
static ShclStr v_one_line_in(ShclArena *a, ShclStr t, const char *open, const char *close);
/* How many characters of a value a message shows. A 5 MB value made a 5 MB
   stderr line. */
#define SHCL_DIAG_TEXT_MAX 200
static size_t v_char_count(ShclStr s);
static void v_cut_ends(ShclStr s, size_t total, ShclStr *head, ShclStr *tail);
static void v_put_shown(ShclArena *a, ShclSB *o, ShclStr t, const char *mark);
static ShclStr schema_text(ShclArena *a, ShclStr s);
static int ascii_ieq(ShclStr a, const char *b, size_t n) {
	if (a.n != n) return 0;
	for (size_t i = 0; i < n; i++) {
		unsigned char x = (unsigned char)a.p[i], y = (unsigned char)b[i];
		if (x >= 'a' && x <= 'z') x = (unsigned char)(x - 32);
		if (y >= 'a' && y <= 'z') y = (unsigned char)(y - 32);
		if (x != y) return 0;
	}
	return 1;
}
static void sb_put_mark_note(ShclArena *a, ShclSB *m) {
	sb_puts(a, m, ", and a real "); sb_puts(a, m, escape_mark); sb_puts(a, m, " is ");
	sb_puts(a, m, escape_mark); sb_puts(a, m, "ESCAPE_CHAR"); sb_puts(a, m, escape_mark);
}

/* The text one escape name stands for: a name from the list, either case, or
   a code point prefix and one to six hex digits. 0 and the message when it is
   neither. */
static int escape_text(ShclArena *a, ShclStr name, ShclSB *out, ShclStr *why) {
	int spelled_ok = name.n > 0;
	for (size_t i = 0; i < name.n && spelled_ok; i++) {
		unsigned char b = (unsigned char)name.p[i];
		spelled_ok = is_aalnum(b) || b == '_' || b == '-' || b == '+';
	}
	if (spelled_ok) {
		for (size_t k = 0; k < sizeof escape_names / sizeof *escape_names; k++)
			if (ascii_ieq(name, escape_names[k].name, strlen(escape_names[k].name))) { sb_put(a, out, escape_names[k].text, escape_names[k].len); return 1; }
		for (size_t k = 0; k < sizeof code_prefixes / sizeof *code_prefixes; k++) {
			size_t pl = strlen(code_prefixes[k]);
			if (name.n < pl || !ascii_ieq(s_slice(name, 0, pl), code_prefixes[k], pl)) continue;
			ShclStr digits = s_slice(name, pl, name.n);
			if (digits.n == 0 || digits.n > 6) continue;
			uint32_t v = 0; int hex = 1;
			for (size_t i = 0; i < digits.n; i++) {
				unsigned char h = (unsigned char)digits.p[i];
				if (h >= '0' && h <= '9') v = v << 4 | (uint32_t)(h - '0');
				else if ((h | 0x20) >= 'a' && (h | 0x20) <= 'f') v = v << 4 | (uint32_t)((h | 0x20) - 'a' + 10);
				else { hex = 0; break; }
			}
			if (!hex) continue;
			if (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
				ShclSB m = {0};
				sb_puts(a, &m, "escape "); sb_putS(a, &m, v_one_line_in(a, name, "'\xE2\x97\x89", "\xE2\x97\x89'"));
				sb_puts(a, &m, " names no Unicode character");
				*why = sb_S(&m); return 0;
			}
			sb_put_cp(a, out, v); return 1;
		}
	}
	ShclSB m = {0};
	sb_puts(a, &m, "unknown escape "); sb_putS(a, &m, v_one_line_in(a, name, "'\xE2\x97\x89", "\xE2\x97\x89'"));
	sb_puts(a, &m, "; an escape is a name from the escape list"); sb_put_mark_note(a, &m);
	*why = sb_S(&m); return 0;
}

/* The text of a piece with its escapes resolved. The marks pair up left to
   right, and the text between each pair must be a name on the list or a code
   point. 0 and the message for the first one that is not (E023). Text with
   no mark comes back as the slice it came in as - nearly every piece, and a
   copy per piece would be most of a parse's memory. */
static int resolve_marks(ShclArena *a, ShclStr raw, ShclStr *out, ShclStr *why) { // NOLINT(bugprone-easily-swappable-parameters): out-params for the Rust twin's Ok and Err
	const char *at = find_mark(raw, 0);
	if (!at) { *out = raw; return 1; }
	ShclSB o = {0};
	size_t rest = 0;
	while (at) {
		size_t open = (size_t)(at - raw.p);
		sb_putS(a, &o, s_slice(raw, rest, open));
		const char *close = find_mark(raw, open + ESCAPE_MARK_LEN);
		if (!close) {
			ShclSB m = {0};
			sb_puts(a, &m, "a '"); sb_puts(a, &m, escape_mark); sb_puts(a, &m, "' with no partner; an escape is ");
			sb_puts(a, &m, escape_mark); sb_puts(a, &m, "NAME"); sb_puts(a, &m, escape_mark); sb_put_mark_note(a, &m);
			*why = sb_S(&m); return 0;
		}
		size_t c = (size_t)(close - raw.p);
		if (!escape_text(a, s_slice(raw, open + ESCAPE_MARK_LEN, c), &o, why)) return 0;
		rest = c + ESCAPE_MARK_LEN;
		at = find_mark(raw, rest);
	}
	sb_putS(a, &o, s_slice(raw, rest, raw.n));
	*out = sb_S(&o);
	return 1;
}
/* Characters canonical output writes as an escape, so a reader of the file
   sees every character that is there: the controls, the line and paragraph
   separators, the interlinear annotation marks, and what Unicode
   calls default-ignorable, such as zero-width spaces, direction marks and tag
   characters. The zero-width joiner and non-joiner are not in the list, since
   emoji and several scripts need them, and invisible_at keeps two more kinds
   where text needs them. */
static int invisible(uint32_t c) {
	return (c < ' ' || c > '~') && in_ranges(invisible_ranges, sizeof invisible_ranges / sizeof *invisible_ranges, c);
}
/* A character a variation selector can modify: one written as itself that is
   not a blank or a joiner. Another selector is not one, so a run of them
   cannot contain hidden text. */
static int selector_base(uint32_t c) { return c > ' ' && c != 0x200C && c != 0x200D && !invisible(c); }
static int flag_spec(uint32_t c) { return (c >= 0xE0030 && c <= 0xE0039) || (c >= 0xE0061 && c <= 0xE007A); }
/* Whether the tag at t[i] is part of a subdivision flag, as UTS #51 defines
   one: U+1F3F4, three to seven tag digits or lowercase tag letters, and the
   cancel tag. */
static int flag_tag(ShclStr t, size_t i) {
	size_t start = i; int count = 0; uint32_t c;
	for (;;) {
		size_t l = utf8_last(s_slice(t, 0, start), &c);
		if (l == 0 || !flag_spec(c)) break;
		if (++count > 7) return 0;
		start -= l;
	}
	if (utf8_last(s_slice(t, 0, start), &c) != 4 || c != 0x1F3F4) return 0;
	count = 0;
	for (size_t k = start; k < t.n;) {
		k += utf8_decode(t.p, t.n, k, &c);
		if (!flag_spec(c)) return c == 0xE007F && count >= 3;
		if (++count > 7) return 0;
	}
	return 0;
}
/* The width of the character at t[i] when it is written as an escape, else
   0. A variation selector stays as written directly after a visible
   character, and the tags of a subdivision flag stay too; anywhere else they
   hide text. A byte that is not UTF-8 is never escaped. */
static size_t invisible_at(ShclStr t, size_t i, uint32_t *cp) {
	size_t l = utf8_decode(t.p, t.n, i, cp);
	if (l == 1 && *cp >= 0x80) return 0;
	if (!invisible(*cp)) return 0;
	if (in_ranges(selector_ranges, sizeof selector_ranges / sizeof *selector_ranges, *cp)) {
		uint32_t p; size_t pl = utf8_last(s_slice(t, 0, i), &p);
		return pl > 0 && !(pl == 1 && p >= 0x80) && selector_base(p) ? 0 : l;
	}
	if (*cp >= 0xE0020 && *cp <= 0xE007F) return flag_tag(t, i) ? 0 : l;
	return l;
}

// --- Durations and sizes ---------------------------------------------------
// A number with a unit, or a bare number whose unit the field name or the
// caller gives.

static uint64_t duration_millis(shcl_duration_unit u) {
	switch (u) {
	case SHCL_DURATION_MILLIS: return 1;
	case SHCL_DURATION_SECONDS: return 1000;
	case SHCL_DURATION_MINUTES: return 60000;
	case SHCL_DURATION_HOURS: return 3600000;
	case SHCL_DURATION_DAYS: return 86400000;
	default: return 0;
	}
}
static uint64_t size_bytes(shcl_size_unit u, int decimal) {
	uint64_t k = decimal ? 1000 : 1024;
	switch (u) {
	case SHCL_SIZE_BYTES: return 1;
	case SHCL_SIZE_KILO: return k;
	case SHCL_SIZE_MEGA: return k * k;
	case SHCL_SIZE_GIGA: return k * k * k;
	case SHCL_SIZE_TERA: return k * k * k * k;
	case SHCL_SIZE_KIBI: return (uint64_t)1 << 10;
	case SHCL_SIZE_MEBI: return (uint64_t)1 << 20;
	case SHCL_SIZE_GIBI: return (uint64_t)1 << 30;
	case SHCL_SIZE_TEBI: return (uint64_t)1 << 40;
	default: return 0;
	}
}
static const char *const duration_spellings[] = {"", "ms", "s", "m", "h", "d"};
static const char *const size_spellings[] = {"", "B", "KB", "MB", "GB", "TB", "KiB", "MiB", "GiB", "TiB"};
const char *shcl_duration_unit_spelling(shcl_duration_unit u) {
	return (unsigned)u < sizeof duration_spellings / sizeof *duration_spellings ? duration_spellings[u] : "";
}
const char *shcl_size_unit_spelling(shcl_size_unit u) {
	return (unsigned)u < sizeof size_spellings / sizeof *size_spellings ? size_spellings[u] : "";
}
shcl_duration_unit shcl_duration_unit_from_spelling(const char *s, size_t n) {
	for (size_t u = 1; u < sizeof duration_spellings / sizeof *duration_spellings; u++)
		if (strlen(duration_spellings[u]) == n && memcmp(duration_spellings[u], s, n) == 0) return (shcl_duration_unit)u;
	return SHCL_DURATION_NONE;
}
/* Letter case is read, since Mb is megabits to most readers; kB is the one
   other spelling taken. */
shcl_size_unit shcl_size_unit_from_spelling(const char *s, size_t n) {
	if (n == 2 && memcmp(s, "kB", 2) == 0) return SHCL_SIZE_KILO;
	for (size_t u = 1; u < sizeof size_spellings / sizeof *size_spellings; u++)
		if (strlen(size_spellings[u]) == n && memcmp(size_spellings[u], s, n) == 0) return (shcl_size_unit)u;
	return SHCL_SIZE_NONE;
}
/* The longest duration a read gives, in milliseconds: Go's time.Duration
   range, so every binding holds every duration another one reads. */
#define SHCL_DURATION_MAX_MS 9223372036854ULL

/* Field name endings that give a bare number its unit, after a `-` or `_`.
   min, m and s are left out: `retries-min` is a minimum, and a trailing s is
   usually a plural. A capitalized word (`timeoutMs`) is not a boundary,
   since names fold to lower case and fmt writes them folded. */
static const struct { const char *end; shcl_duration_unit unit; } duration_names[] = {
	{"ms", SHCL_DURATION_MILLIS}, {"sec", SHCL_DURATION_SECONDS}, {"seconds", SHCL_DURATION_SECONDS},
	{"minutes", SHCL_DURATION_MINUTES}, {"hours", SHCL_DURATION_HOURS}, {"days", SHCL_DURATION_DAYS},
};
static const struct { const char *end; shcl_size_unit unit; } size_names[] = {
	{"bytes", SHCL_SIZE_BYTES}, {"kb", SHCL_SIZE_KILO}, {"mb", SHCL_SIZE_MEGA}, {"gb", SHCL_SIZE_GIGA}, {"tb", SHCL_SIZE_TERA},
	{"kib", SHCL_SIZE_KIBI}, {"mib", SHCL_SIZE_MEBI}, {"gib", SHCL_SIZE_GIBI}, {"tib", SHCL_SIZE_TEBI},
};
/* name ends in end, in any letter case, after a `-` or `_`. */
static int name_ends(ShclStr name, const char *end) {
	size_t n = strlen(end);
	if (name.n <= n) return 0;
	size_t at = name.n - n;
	for (size_t i = 0; i < n; i++) if ((name.p[at + i] | 0x20) != end[i]) return 0;
	return name.p[at - 1] == '-' || name.p[at - 1] == '_';
}
static shcl_duration_unit name_duration_unit(ShclStr name) {
	for (size_t i = 0; i < sizeof duration_names / sizeof *duration_names; i++)
		if (name_ends(name, duration_names[i].end)) return duration_names[i].unit;
	return SHCL_DURATION_NONE;
}
static shcl_size_unit name_size_unit(ShclStr name) {
	for (size_t i = 0; i < sizeof size_names / sizeof *size_names; i++)
		if (name_ends(name, size_names[i].end)) return size_names[i].unit;
	return SHCL_SIZE_NONE;
}
/* A decimal number at the start of s: digits, then a point and more digits
   if there is a point. The two digit runs and where it ended. */
static int decimal_at(ShclStr s, ShclStr *ip, ShclStr *fp, size_t *end) {
	size_t i = 0;
	while (i < s.n && is_adigit((unsigned char)s.p[i])) i++;
	if (i == 0) return 0;
	*ip = s_slice(s, 0, i);
	if (i >= s.n || s.p[i] != '.') { *fp = s_slice(s, i, i); *end = i; return 1; }
	size_t j = i + 1;
	while (j < s.n && is_adigit((unsigned char)s.p[j])) j++;
	if (j == i + 1) return 0;
	*fp = s_slice(s, i + 1, j); *end = j; return 1;
}
/* int.frac times scale, exactly: 0 when that is not a whole number or does
   not fit, so 1.5s is 1500 ms and 0.0001s is refused. At most 18 digits
   after the point count, which keeps the sum in 64 bits: the fraction's
   share is below scale, and dividing out their common factor first gets it
   without a wider product. */
static int scaled(ShclStr ip, ShclStr fp, uint64_t scale, uint64_t *out) {
	while (ip.n && ip.p[0] == '0') { ip.p++; ip.n--; }
	while (fp.n && fp.p[fp.n - 1] == '0') fp.n--;
	if (ip.n > 19 || fp.n > 18) return 0;
	uint64_t whole = 0;
	for (size_t i = 0; i < ip.n; i++) {
		uint64_t dg = (uint64_t)(ip.p[i] - '0');
		if (whole > (UINT64_MAX - dg) / 10) return 0;
		whole = whole * 10 + dg;
	}
	if (whole && scale > UINT64_MAX / whole) return 0;
	uint64_t total = whole * scale;
	if (fp.n) {
		uint64_t part = 0, den = 1;
		for (size_t i = 0; i < fp.n; i++) { part = part * 10 + (uint64_t)(fp.p[i] - '0'); den *= 10; }
		uint64_t a = scale, b = den;
		while (b) { uint64_t t = a % b; a = b; b = t; }
		uint64_t step = den / a;
		if (part % step) return 0;
		uint64_t add = part / step * (scale / a);
		if (total > UINT64_MAX - add) return 0;
		total += add;
	}
	*out = total; return 1;
}
/* A duration in whole milliseconds, and the units the text used, as a bit
   set (bit u for unit u): parts such as `1h 30m`, largest unit first and each
   once, with blanks allowed between a number and its unit and between parts.
   A bare number takes bare, and fails without one. No sign. */
static int parse_duration_text(ShclStr t, shcl_duration_unit bare, int64_t *ms, unsigned *units, shcl_duration_unit *first) {
	t = s_trim_wsp(t);
	ShclStr ip, fp; size_t end;
	*units = 0; *first = SHCL_DURATION_NONE;
	if (decimal_at(t, &ip, &fp, &end) && end == t.n) {
		uint64_t v;
		// By its scale, not by NONE: a unit cast from a number outside the enum has none either, and read 10 as 0 (2026112818310409).
		if (duration_millis(bare) == 0 || !scaled(ip, fp, duration_millis(bare), &v) || v > SHCL_DURATION_MAX_MS) return 0;
		*ms = (int64_t)v; return 1;
	}
	ShclStr rest = t;
	uint64_t total = 0;
	shcl_duration_unit last = SHCL_DURATION_NONE;
	while (rest.n) {
		if (!decimal_at(rest, &ip, &fp, &end)) return 0;
		rest = trim_wsp_start(s_slice(rest, end, rest.n));
		size_t n = 0;
		while (n < rest.n && ((unsigned char)rest.p[n] | 0x20) >= 'a' && ((unsigned char)rest.p[n] | 0x20) <= 'z') n++;
		shcl_duration_unit u = shcl_duration_unit_from_spelling(rest.p, n);
		if (u == SHCL_DURATION_NONE || (last != SHCL_DURATION_NONE && last <= u)) return 0;
		uint64_t v;
		if (!scaled(ip, fp, duration_millis(u), &v) || total > UINT64_MAX - v) return 0;
		total += v;
		if (last == SHCL_DURATION_NONE) *first = u;
		last = u;
		*units |= 1u << u;
		rest = trim_wsp_start(s_slice(rest, n, rest.n));
	}
	if (last == SHCL_DURATION_NONE || total > SHCL_DURATION_MAX_MS) return 0;
	*ms = (int64_t)total; return 1;
}
/* A size in whole bytes, and the unit the text used (NONE for a bare
   number): a number, blanks allowed, then a unit. A bare number takes bare,
   and fails without one. No sign. */
static int parse_size_text(ShclStr t, shcl_size_unit bare, int decimal, int64_t *bytes, shcl_size_unit *unit) {
	t = s_trim_wsp(t);
	ShclStr ip, fp; size_t end;
	if (!decimal_at(t, &ip, &fp, &end)) return 0;
	ShclStr rest = trim_wsp_start(s_slice(t, end, t.n));
	*unit = SHCL_SIZE_NONE;
	if (rest.n && (*unit = shcl_size_unit_from_spelling(rest.p, rest.n)) == SHCL_SIZE_NONE) return 0; // NOLINT(bugprone-assignment-in-if-condition): assign, then test
	shcl_size_unit use = *unit != SHCL_SIZE_NONE ? *unit : bare;
	uint64_t v;
	if (size_bytes(use, decimal) == 0 || !scaled(ip, fp, size_bytes(use, decimal), &v) || v > (uint64_t)INT64_MAX) return 0; // by its scale, as a bare duration
	*bytes = (int64_t)v; return 1;
}
/* Whether a name ends in a duration or size unit. Asked before a value's text
   is built for unit_clash, since most names do not, and that text goes in
   scratch nothing frees until the parse ends. */
static int unit_named(ShclStr name) {
	return name_duration_unit(name) != SHCL_DURATION_NONE || name_size_unit(name) != SHCL_SIZE_NONE;
}
/* A value in another unit than the one its field name ends in (H005), as
   `timeout-ms: 5s`. The value's unit is the one read, so this is a hint. */
static int unit_clash(ShclArena *a, ShclStr name, ShclStr text, ShclStr *msg) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	const char *v = NULL, *nm = NULL;
	shcl_duration_unit nu = name_duration_unit(name);
	int64_t x; unsigned units; shcl_duration_unit first;
	if (nu != SHCL_DURATION_NONE && parse_duration_text(text, SHCL_DURATION_NONE, &x, &units, &first) && !(units & (1u << nu))) {
		v = shcl_duration_unit_spelling(first); nm = shcl_duration_unit_spelling(nu);
	}
	shcl_size_unit su = name_size_unit(name), vu;
	if (!v && su != SHCL_SIZE_NONE && parse_size_text(text, SHCL_SIZE_NONE, 0, &x, &vu) && vu != SHCL_SIZE_NONE && vu != su) {
		v = shcl_size_unit_spelling(vu); nm = shcl_size_unit_spelling(su);
	}
	if (!v) return 0;
	ShclSB m = {0};
	sb_puts(a, &m, "value is in "); sb_puts(a, &m, v); sb_puts(a, &m, " but the name says "); sb_puts(a, &m, nm);
	sb_puts(a, &m, "; the value's unit is the one read");
	*msg = sb_S(&m); return 1;
}

/* Why a line is refused, and whether its name still reads (opens): then the
   line holds its level open, so what is written under it loads under that
   name. at is where on the line it went wrong, as a byte offset into the text
   after the indent, for a message that names the column. */
typedef struct { const char *code; ShclStr msg; int opens; int has_at; size_t at; } ShclFault;
static int fault_set(ShclFault *f, const char *code, ShclStr msg, int opens) {
	f->code = code; f->msg = msg; f->opens = opens; f->has_at = 0; f->at = 0;
	return 1;
}

/* Where a bare piece sits, which sets what it may hold (value-syntax.md,
   Specification). A field value: spaces are fine, and a loose comma splits
   it. A list item: as a value, but a loose colon is judged later. An element
   in `[]`: no whitespace, and every comma splits. A selector body: no
   whitespace, colon, comma, bracket or paren either, and no `#` to start it. */
typedef enum { BARE_VALUE, BARE_ITEM, BARE_ELEMENT, BARE_SELECTOR } ShclBare;
static const char *bare_name(ShclBare kind) {
	switch (kind) {
	case BARE_VALUE: return "value";
	case BARE_ITEM: return "list item";
	case BARE_ELEMENT: return "array element";
	default: return "selector";
	}
}

/* A colon at i of raw with whitespace or the end after it: what a field line
   run into the one before it looks like. */
static int loose_colon(ShclStr raw, size_t i) {
	if (raw.p[i] != ':') return 0;
	if (i + 1 >= raw.n) return 1;
	uint32_t c; utf8_decode(raw.p, raw.n, i + 1, &c);
	return white_space(c);
}

/* The apostrophe at i of raw has text right before and after it, such as
   O'Brien: bare text in a value or item, since only a first character opens
   a quote. */
static int in_word(ShclStr raw, size_t i) {
	if (i == 0 || i + 1 >= raw.n) return 0;
	size_t j = i - 1;
	while (j > 0 && (raw.p[j] & 0xC0) == 0x80) j--;
	uint32_t before, after;
	utf8_decode(raw.p, raw.n, j, &before);
	utf8_decode(raw.p, raw.n, i + 1, &after);
	return !white_space(before) && !white_space(after);
}

/* What a bare piece may not hold (E025): the first such character, named with
   the fix for the message. 0 when there is none. */
static int bare_trouble(ShclArena *a, ShclStr raw, ShclBare kind, ShclStr *why) {
	int strict = kind == BARE_ELEMENT || kind == BARE_SELECTOR;
	const char *kn = bare_name(kind);
	/* The old `[#N]` index. A file line reads that `#` as a comment, so only
	   a lookup path gets here with one. */
	if (kind == BARE_SELECTOR && raw.n && raw.p[0] == '#') {
		*why = s_lit("a '#' at the start of a bare selector; an index is a bare number as in x(0), and a value that starts with '#' is quoted");
		return 1;
	}
	for (size_t i = 0; i < raw.n;) {
		uint32_t c; size_t l = utf8_decode(raw.p, raw.n, i, &c);
		const char *trouble = NULL;
		ShclSB m = {0};
		if (c == '\'' && !strict && in_word(raw, i)) { i += l; continue; }
		if (c == '\'' || c == '"' || c == '`') trouble = "a quote";
		else if (c == '[' || c == ']') trouble = "a bracket";
		else if ((c == '(' || c == ')') && kind == BARE_SELECTOR) trouble = "a paren";
		else if (c == '\t' && !strict) trouble = "a tab";
		else if (c == ' ' && strict) trouble = "a space";
		else if (white_space(c) && strict) trouble = "whitespace";
		else if (white_space(c) && c != ' ') trouble = "whitespace other than a space";
		else if ((c == ':' || c == ',') && kind == BARE_SELECTOR) {
			sb_puts(a, &m, c == ':' ? "a colon" : "a comma"); sb_puts(a, &m, " in a bare selector; quote it");
			*why = sb_S(&m); return 1;
		} else if (c == ':' && kind != BARE_ITEM && loose_colon(raw, i)) {
			if (i + 1 == raw.n) { sb_puts(a, &m, "a colon at the end of a bare "); sb_puts(a, &m, kn); sb_puts(a, &m, "; quote it"); }
			else if (kind == BARE_VALUE) sb_puts(a, &m, "a colon then a space in a bare value; put each field on its own line, or quote the value");
			else { sb_puts(a, &m, "a colon then a space in a bare "); sb_puts(a, &m, kn); sb_puts(a, &m, "; quote it"); }
			*why = sb_S(&m); return 1;
		}
		if (trouble) {
			sb_puts(a, &m, trouble); sb_puts(a, &m, " in a bare "); sb_puts(a, &m, kn); sb_puts(a, &m, "; quote it");
			*why = sb_S(&m); return 1;
		}
		i += l;
	}
	return 0;
}

/* What is wrong with one piece of value text: an open quote (E017), a bad
   escape (E023), or what a bare piece of its kind may not hold (E025). A
   backtick value is raw, so only an open one is wrong. */
static int piece_fault(ShclArena *a, const ShclPiece *p, ShclStr s, ShclBare kind, const char **code, ShclStr *msg) {
	if (p->quote == SHCL_QUOTE_OPEN) {
		ShclSB m = {0}; sb_puts(a, &m, "unterminated quote in "); sb_puts(a, &m, bare_name(kind));
		*code = "E017"; *msg = sb_S(&m); return 1;
	}
	if (p->quote == SHCL_QUOTE_BACKTICK) return 0;
	ShclStr raw = s_slice(s, p->start, p->end);
	if (has_mark(raw)) {
		ShclStr out, why;
		if (!resolve_marks(a, raw, &out, &why)) { *code = "E023"; *msg = why; return 1; }
	}
	if (p->quote == SHCL_QUOTE_NONE && bare_trouble(a, raw, kind, msg)) { *code = "E025"; return 1; }
	return 0;
}

/* A malformed bracket array (E019). Only the value is wrong, so the name
   still reads. */
static int array_fault(ShclArena *a, const ShclTokens *tok, ShclFault *f) {
	if (!tok->has_array_fault) return 0;
	ShclSB m = {0};
	sb_puts(a, &m, "malformed array, "); sb_puts(a, &m, tok->array_fault_why); sb_puts(a, &m, "; quote the value if it is text");
	return fault_set(f, "E019", sb_S(&m), 1);
}

/* The first fault in a value: one of its pieces, then a loose comma outside
   brackets (E026). A piece first, since an open quote or a space is what a
   comma beside it most often means. Only the value is wrong, so the name
   still reads. */
static int value_fault(ShclArena *a, const ShclTokens *tok, ShclStr s, ShclFault *f) {
	ShclBare kind = tok->has_array ? BARE_ELEMENT : BARE_VALUE;
	for (size_t i = 0; i < tok->nelem; i++) {
		const char *code; ShclStr msg;
		if (piece_fault(a, &tok->elements[i], s, kind, &code, &msg)) return fault_set(f, code, msg, 1);
	}
	if (!tok->has_array && tok->nelem > 1)
		return fault_set(f, "E026", s_lit("a comma then a space or the end in a bare value; write an array in brackets as [a, b], or quote the text"), 1);
	return 0;
}

/* Why a stacked item's value is refused: an array, since arrays do not nest
   (E019), what a value is refused for, a loose comma (E026), or a colon with
   whitespace or the end after it, the way YAML starts an object in a list
   (E027). */
static int item_fault(ShclArena *a, const ShclTokens *tok, ShclStr s, ShclFault *f) {
	if (tok->has_array) return fault_set(f, "E019", s_lit("a list item is one value, and arrays don't nest; quote the item if it is text"), 1);
	for (size_t i = 0; i < tok->nelem; i++) {
		const char *code; ShclStr msg;
		if (piece_fault(a, &tok->elements[i], s, BARE_ITEM, &code, &msg)) return fault_set(f, code, msg, 1);
	}
	if (tok->nelem > 1) return fault_set(f, "E026", s_lit("a comma then a space or the end in a list item; an item is one value, so quote the text"), 1);
	ShclElement el;
	if (tok->nelem && !element_of(a, &tok->elements[0], s, &el)) return fault_set(f, "E009", s_lit("empty list element"), 1);
	if (tok->nelem == 1 && tok->elements[0].quote == SHCL_QUOTE_NONE) {
		ShclStr raw = s_slice(s, tok->elements[0].start, tok->elements[0].end);
		for (size_t i = 0; i < raw.n; i++)
			if (loose_colon(raw, i)) return fault_set(f, "E027", s_lit("a list item with a colon then a space or the end; write a list of objects as instances, or quote the item if it is text"), 1);
	}
	return 0;
}

/* A fault in a path that leaves its name unread: a bad escape in a quoted
   name, or anything a value could have wrong in a selector body. The line
   takes its block with it, since there is no name to hold open. */
static int path_fault(ShclArena *a, const ShclTokens *tok, ShclStr s, ShclFault *f) {
	for (size_t i = 0; i < tok->nseg; i++) {
		const ShclSegTok *seg = &tok->segments[i];
		if (seg->name.quote == SHCL_QUOTE_SINGLE || seg->name.quote == SHCL_QUOTE_DOUBLE) {
			ShclStr raw = s_slice(s, seg->name.start, seg->name.end);
			ShclStr out, why;
			if (has_mark(raw) && !resolve_marks(a, raw, &out, &why)) return fault_set(f, "E023", why, 0);
		}
		if (seg->has_selector) {
			const char *code; ShclStr msg;
			if (piece_fault(a, &seg->selector, s, BARE_SELECTOR, &code, &msg)) return fault_set(f, code, msg, 0);
		}
	}
	return 0;
}

/* The half of line_fault judged before the element cap: the path and the
   name. A line with no colon that is one name or path, `404` included, is the
   missing colon (E015), so the name rule asks only of a line that has one. A
   blank in a bare name with no colon could be a name and a value, so that line
   is not guessed at (spec.md, Error handling philosophy). A selector in
   brackets comes first, since it is what most often makes the rest look
   wrong. Its line is kept, and holds its level open as the path it would read
   as in parens, when that reads. */
static int wildcard_fault(ShclArena *a, const ShclTokens *tok, ShclStr s, ShclFault *f);
static int name_fault(ShclArena *a, const ShclTokens *tok, ShclStr s, ShclFault *f) {
	if (tok->has_bracket_selector) {
		ShclFault pf;
		int opens = !path_fault(a, tok, s, &pf);
		fault_set(f, "E029", s_lit("selector in brackets; write it in parens as name(value), since brackets are only for arrays"), opens);
		f->has_at = 1; f->at = tok->bracket_selector;
		return 1;
	}
	if (path_fault(a, tok, s, f)) return 1;
	if (!tok->has_misspelled) return wildcard_fault(a, tok, s, f);
	if (tok->has_sep) return fault_set(f, "E014", s_lit("field name needs quotes; a bare name is a letter, then letters, digits, '-', and '_'"), 1);
	size_t blank = 0; int found = 0;
	for (size_t i = 0; i < tok->nseg && !found; i++) {
		const ShclPiece *nm = &tok->segments[i].name;
		if (nm->quote != SHCL_QUOTE_NONE) continue;
		for (size_t k = nm->start; k < nm->end; k++) if (is_wsp((unsigned char)s.p[k])) { blank = k; found = 1; break; }
	}
	if (!found) return wildcard_fault(a, tok, s, f);
	fault_set(f, "E014", s_lit("malformed line skipped: unexpected character after the path"), 1);
	size_t k = blank;
	while (k < s.n && is_wsp((unsigned char)s.p[k])) k++;
	if (k < s.n) { f->has_at = 1; f->at = k; }
	return 1;
}

/* A stacked list item's line: `-` then a blank or the end. The blank is what
   keeps `-x: y` a field line (E014) and `- -5` the item `-5`. */
static int is_item(ShclStr text) { return text.n && text.p[0] == '-' && (text.n == 1 || is_wsp((unsigned char)text.p[1])); }

/* A line's text after its indent that is read as a field line: not a comment,
   a list item, or an old `*` item (E013). */
static int is_field_text(ShclStr text) { return !(text.n && (text.p[0] == '#' || text.p[0] == '*')) && !is_item(text); }

/* A selector matches one plain value, quoted or not, never an array or a raw
   block (value-syntax.md, Selectors and discriminators). */
static int single_scalar(const ShclValue *v) { return v->kind == V_CELL; }

/* The predicate a `(value)` selector matches with: the display form, which is
   built from logical strings, so `("q◉DQUOTE◉uote")` finds `'q"uote'` - a
   logical-string match, not spelling against spelling. */
static ShclStr disp_key(ShclArena *a, const ShclValue *v) {
	return value_display(a, v);
}

// FNV-1a, fed the same byte sequence the old built key strings contained -
// the accelerator maps key on a u64 and a hit verifies against the arena, so
// the strings themselves never get built. The hash only has to be stable
// within one parse, not injective; a collision just chains in the slot.
static uint64_t fnv_byte(uint64_t h, unsigned char b) { return (h ^ b) * 1099511628211ull; }
static uint64_t fnv_str(uint64_t h, ShclStr s) {
	for (size_t i = 0; i < s.n; i++) h = fnv_byte(h, (unsigned char)s.p[i]);
	return h;
}
/* A length prefix in decimal, written without allocating. */
static uint64_t fnv_dec(uint64_t h, size_t n) { // NOLINT(bugprone-easily-swappable-parameters): hash first, as in every fnv_ helper
	char buf[20];
	size_t i = sizeof buf;
	do { buf[--i] = (char)('0' + n % 10); n /= 10; } while (n);
	while (i < sizeof buf) h = fnv_byte(h, (unsigned char)buf[i++]);
	return h;
}
static uint64_t cmap_hash(ShclStr name, ShclStr key) { // NOLINT(bugprone-easily-swappable-parameters): name, then key, as disp_hash hashes them
	uint64_t h = 1469598103934665603ull;
	h = fnv_str(h, name);
	h = fnv_byte(h, 0xFFu); /* separator; equality still verifies both parts */
	return fnv_str(h, key);
}
static uint64_t name_key(size_t parent, ShclStr name) {
	uint64_t h = 1469598103934665603ull;
	h = fnv_dec(h, parent);
	h = fnv_byte(h, 0xFFu);
	return fnv_str(h, name);
}

/* Hash of the (name, merge-key) pair, spelling the merge-key byte sequence -
   'e', or each cell or array element (and the raw info-string)
   length-prefixed so the sequence is injective - without building it as a
   string. Elements are the logical strings, so two spellings of one string are
   one instance: names have followed that rule since 2.0, and a `(value)`
   selector matches on the logical text already. Brackets are part of the
   value, so `[80]` is not the scalar 80. */
static uint64_t merge_hash(ShclStr name, const ShclValue *v) {
	uint64_t h = 1469598103934665603ull;
	h = fnv_str(h, name);
	h = fnv_byte(h, 0xFFu);
	if (v->kind == V_EMPTY) return fnv_byte(h, 'e');
	if (v->kind == V_CELL || v->kind == V_ARRAY) {
		h = fnv_byte(h, v->kind == V_CELL ? 'c' : 'a'); h = fnv_byte(h, ':');
		for (size_t i = 0; i < v->nels; i++) {
			h = fnv_dec(h, v->els[i].text.n);
			h = fnv_byte(h, ':');
			h = fnv_str(h, v->els[i].text);
		}
		return h;
	}
	/* Info-string is part of identity (a `sql` and a `python` block are
	   different values even with equal bodies); fence style is not. */
	h = fnv_byte(h, 'r'); h = fnv_byte(h, ':');
	h = fnv_dec(h, v->raw->info.n);
	h = fnv_byte(h, ':');
	h = fnv_str(h, v->raw->info);
	return fnv_str(h, v->raw->content);
}
static uint64_t value_hash(const ShclValue *v) { return merge_hash(s_empty(), v); }

/* The exact (name, merge-key) equality a hashed hit is verified with -
   compares what the two key strings would have held, element by element. The
   quoted flag is not part of the key, same as the strings never included it. */
static int value_eq(const ShclValue *a, const ShclValue *b) {
	if (a->kind != b->kind) return 0;
	if (a->kind == V_EMPTY) return 1;
	if (a->kind == V_CELL || a->kind == V_ARRAY) {
		if (a->nels != b->nels) return 0;
		for (size_t i = 0; i < a->nels; i++)
			if (!s_eq(a->els[i].text, b->els[i].text)) return 0;
		return 1;
	}
	return s_eq(a->raw->info, b->raw->info) && s_eq(a->raw->content, b->raw->content);
}
static int merge_eq(ShclStr name_a, const ShclValue *va, ShclStr name_b, const ShclValue *vb) {
	return s_eq(name_a, name_b) && value_eq(va, vb);
}


/* Hash of the (name, display) pair a `(value)` selector matches with - what
   disp_key gives, streamed instead of built. A selector never matches an
   array, so an array only has to hash the same way every time. */
static uint64_t disp_hash(ShclStr name, const ShclValue *v) {
	uint64_t h = 1469598103934665603ull;
	h = fnv_str(h, name);
	h = fnv_byte(h, 0xFFu);
	if (v->kind == V_CELL) {
		h = fnv_str(h, v->els[0].text);
	} else if (v->kind == V_ARRAY) {
		h = fnv_byte(h, 0xFEu);
		for (size_t i = 0; i < v->nels; i++) { h = fnv_dec(h, v->els[i].text.n); h = fnv_byte(h, ':'); h = fnv_str(h, v->els[i].text); }
	} else if (v->kind == V_RAW) {
		h = fnv_str(h, v->raw->content);
	}
	return h;
}
/* The query-side twin of disp_hash: the selector's text is the logical
   string already, so its bytes feed straight in. */
static uint64_t disp_hash_text(ShclStr name, ShclStr want) { return cmap_hash(name, want); }

// Opening fence: a run of >=3 backticks or tildes, then an optional info string.
// The info is a slice of rest; the parse stores it as a slice of the retained
// input copy.
typedef struct { int ok; unsigned char ch; size_t len; ShclStr info; } ShclFence;
static ShclFence fence_open(ShclStr rest) {
	ShclFence f; f.ok = 0; f.ch = 0; f.len = 0; f.info = s_empty();
	if (rest.n == 0) return f;
	unsigned char first = (unsigned char)rest.p[0];
	if (first != '`' && first != '~') return f;
	size_t run = 0;
	while (run < rest.n && (unsigned char)rest.p[run] == first) run++;
	if (run < 3) return f;
	f.ok = 1; f.ch = first; f.len = run;
	f.info = s_trim_wsp(s_slice(rest, run, rest.n));
	return f;
}
/* The fence a field line's value opens, if it opens one. A line that did not
   tokenize opens one too when a fence follows its first colon past where it
   stopped making sense, with no comment before that colon. Read as lines, such
   a body would bind, and its closing fence would open a block of its own. a
   holds the value's pieces for a line that did not tokenize. */
static ShclFence line_fence(ShclArena *a, const ShclTokens *tok, ShclStr rest) {
	if (tok->has_fault) {
		size_t sep = tok->fault_at;
		while (sep < rest.n && rest.p[sep] != ':' && !comment_at(rest, sep)) sep++;
		if (sep >= rest.n || rest.p[sep] != ':') return fence_open(s_empty());
		ShclTokens value; memset(&value, 0, sizeof value);
		tokenize_value(a, rest, sep + 1, SHCL_RULES_CURRENT, &value);
		return fence_open(s_slice(rest, value.value_start, value.value_end));
	}
	if (!tok->has_sep) { ShclFence f; f.ok = 0; f.ch = 0; f.len = 0; f.info = s_empty(); return f; }
	/* A capped scan zeroed the value, and a fence is told by its leading run
	   alone. */
	return fence_open(tok->capped ? s_trim_wsp(s_slice(rest, tok->value_start, rest.n)) : s_slice(rest, tok->value_start, tok->value_end));
}

/* The fence a line opens under the field above it, read as a value. */
static ShclFence child_fence(ShclArena *a, ShclStr rest, ShclTokens *tok) {
	tokenize_value(a, rest, 0, SHCL_RULES_CURRENT, tok);
	/* A capped scan zeroed the value, and a fence is told by its leading run
	   alone. */
	return fence_open(tok->capped ? rest : s_slice(rest, tok->value_start, tok->value_end));
}
/* min_len is the opening fence's length, which the grammar puts at three or
   more, so the length test already rules out the empty line the loop below
   would otherwise accept. */
static int is_fence_close(ShclStr line, unsigned char ch, size_t min_len) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclStr t = s_trim_sp_tab(line);
	if (t.n < min_len) return 0;
	for (size_t i = 0; i < t.n; i++) if ((unsigned char)t.p[i] != ch) return 0;
	return 1;
}

/* The leading space/tab run of a line (the indent). */
static ShclStr leading_ws(ShclStr line) {
	size_t n = 0;
	while (n < line.n && (line.p[n] == ' ' || line.p[n] == '\t')) n++;
	return s_slice(line, 0, n);
}

/* Remove a raw block's nesting indent from one content line: only what the
   line actually shares with it, so a shallower line (whitespace-only, or
   written flush left) keeps its own spacing rather than being blanked. */
static ShclStr strip_common(ShclStr line, ShclStr common) {
	size_t k = 0;
	while (k < common.n && k < line.n && common.p[k] == line.p[k]) k++;
	return s_slice(line, k, line.n);
}

// --- Migration: a 2.x document rewritten for the current lexical rules -------

static ShclStr quote_text(ShclArena *a, ShclStr t);
static int needs_quotes(ShclStr t);
static ShclStr emit_element(ShclArena *a, const ShclElement *e);
static ShclElement new_element(ShclStr text);
static ShclElMark writer_mark(ShclStr t);
static ShclStr emit_scalar(ShclArena *a, const ShclElement *e);
static ShclElement new_scalar(ShclStr text);
static ShclStr escape_name(ShclArena *a, ShclStr name);
static ShclStr diag_name(ShclArena *a, ShclStr name);
static ShclStr diag_value(ShclArena *a, const ShclValue *v);
/* How many values a diagnostic lists before it only counts the rest. H001
   once listed all 400,000 lines of a repeated field on one stderr line. */
#define SHCL_DIAG_LIST_MAX 3
static void diag_list_end(ShclArena *a, ShclSB *s, size_t total, const char *close);
static int index_shape(ShclStr body);
static int selector_reads_back(ShclArena *a, ShclStr body, ShclStr text, int quoted);

/* One edit to a line: replace start..end with the text. */
typedef struct { size_t start, end; ShclStr with; } ShclEdit;
DEFINE_VEC(ShclVecEdit, ShclEdit)
static void edit_push(ShclArena *a, ShclVecEdit *v, size_t start, size_t end, ShclStr with) {
	ShclEdit e; e.start = start; e.end = end; e.with = with; ShclVecEdit_push(a, v, e);
}

static ShclStr s_splice(ShclArena *a, ShclStr text, ShclVecEdit *edits) {
	/* Stable by start, the way the reference sorts, so two edits at one
	   offset keep the order they were found in. */
	for (size_t i = 1; i < edits->len; i++) {
		ShclEdit e = edits->data[i]; size_t j = i;
		while (j > 0 && edits->data[j - 1].start > e.start) { edits->data[j] = edits->data[j - 1]; j--; }
		edits->data[j] = e;
	}
	ShclSB out = {0};
	size_t at = 0;
	for (size_t i = 0; i < edits->len; i++) {
		sb_putS(a, &out, s_slice(text, at, edits->data[i].start));
		sb_putS(a, &out, edits->data[i].with);
		at = edits->data[i].end;
	}
	sb_putS(a, &out, s_slice(text, at, text.n));
	return sb_S(&out);
}

/* True when the current tokenizer reads this spelling as one whole piece,
   quoted the same way, with exactly this text, so nothing has to change. */
static int reads_same(ShclArena *a, ShclStr spelling, int quoted, ShclStr logical) {
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize_value(a, spelling, 0, SHCL_RULES_CURRENT, &tok);
	const char *code; ShclStr msg;
	return tok.nelem == 1
		&& tok.value_start == 0 && tok.value_end == spelling.n
		&& piece_quoted(tok.elements[0].quote) == quoted
		&& !piece_fault(a, &tok.elements[0], spelling, BARE_VALUE, &code, &msg)
		&& s_eq(piece_text(a, &tok.elements[0], spelling), logical);
}

/* How a changed piece is written: the way the writer writes its text, so it
   reads back as that text. The text is the one 2.x read (v2_text). */
static ShclStr migrate_spelling(ShclArena *a, ShclStr logical, int bare) {
	if (bare && !needs_quotes(logical)) return logical;
	return quote_text(a, logical);
}

/* The text 2.x read for a piece as written: `\t`, `\n`, `\\`, `\"` and `\'`
   resolved, in a value, an element and a selector body, bare or quoted. Any
   other backslash stays, and so does one at the end. */
static ShclStr v2_text(ShclArena *a, ShclStr raw) {
	if (raw.n == 0 || !memchr(raw.p, '\\', raw.n)) return raw;
	ShclSB out = {0};
	size_t i = 0;
	while (i < raw.n) {
		char c = raw.p[i++];
		if (c != '\\') { sb_putc(a, &out, c); continue; }
		if (i == raw.n) { sb_putc(a, &out, '\\'); break; }
		c = raw.p[i++];
		switch (c) {
		case 't': sb_putc(a, &out, '\t'); break;
		case 'n': sb_putc(a, &out, '\n'); break;
		case '\\': case '"': case '\'': sb_putc(a, &out, c); break;
		default: sb_putc(a, &out, '\\'); sb_putc(a, &out, c); break;
		}
	}
	return sb_S(&out);
}

/* True when the old rules read this bare `[...]` body as the JSON-habit
   array rather than a discriminator: more than one element, where under 2.x
   a comma behind a backslash was not one. */
static int v2_bracket_array(ShclArena *a, ShclStr body, ShclLex rules) {
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	lex_value(a, body, 0, rules, &tok);
	return tok.nelem > 1;
}

/* Which escapes a pin from 3.0-1f8 to 3.0-a37 read in double quotes, the only
   place it read any, and which it refused. Later ones refuse more.
   FROM_30D: 3.0-1f8 and 3.0-30d: `\t`, `\n`, `\\`, `\"` and `\'`. Any other
   backslash is text.
   FROM_B10: 3.0-b10: also `\u` with 4 hex digits and `\U` with 8. Any other
   pair is refused (E023).
   FROM_F8E: 3.0-f8e: also refused is a value that starts like a Windows
   path, a drive or a share, and holds `\t` or `\n` (E024).
   FROM_A37: 3.0-a37: as 3.0-f8e, and a line that doesn't tokenize opens a
   raw block when a fence follows the first colon past where it stopped, with
   no comment before that colon.
   FROM_F8E_OR_A37: 3.0-a37 or an older pin, where neither from nor the stamp
   named 3.0-a37 alone, since no text tells them apart. A line the 2 read a
   block apart on can't be read either way (2026112919211598). */
typedef enum { SHCL_PIN_FROM_30D, SHCL_PIN_FROM_B10, SHCL_PIN_FROM_F8E, SHCL_PIN_FROM_A37, SHCL_PIN_FROM_F8E_OR_A37 } ShclPin;

/* Which of 1.0 to 2.0 a text read by the 2.x rules was written in, where they
   read a line otherwise. Their values and line syntax are the same.
   EITHER: migrate's own, with no format found: 1.2 keyed a quoted name by its
   text as typed, and 2.0 resolved its backslash pairs, so a name with one
   stays as typed and counts as lost.
   FROM_10: 1.0: as 1.1, and it also matched a selector by its text as typed,
   so one with a backslash pair could miss the instance 1.1 finds.
   FROM_11: 1.1 and 1.2 keyed a quoted name by its text as typed, so `"a\"b"`
   and `'a"b'` were 2 fields, and matched a quoted selector against an array's
   display form too, so `x["a, b"]` found `x: a, b`.
   FROM_20: 2.0 resolved a quoted name's backslash pairs. */
typedef enum { SHCL_V2_EITHER, SHCL_V2_FROM_10, SHCL_V2_FROM_11, SHCL_V2_FROM_20 } ShclV2Read;

/* What turns a text in one format of shcl_format_days into the next one's, as
   the design doc's Reading and converting says. A new format adds a row to
   shcl_format_steps, and a kind here only when no step yet does what it
   needs. SAME: the 2 formats read every line the same, but for lines the
   older one refuses, which stay as typed. Nothing changes. V2: migrate's
   rewrite from the 2.x rules, which lands on the current format, with the
   reads of the format of 1.0 to 2.0 it starts from. PIN: the rewrite from the
   rules of a pin from 3.0-1f8 to 3.0-a37 into the format 3 value syntax,
   where a backslash is text. It ends at the current format. A line those
   rules refused stays as typed. */
typedef enum { SHCL_STEP_SAME, SHCL_STEP_V2, SHCL_STEP_PIN } ShclStepKind;

/* A step: its kind, for PIN which pin's rules, and for V2 which format's
   reads. Other kinds leave pin and v2 at their first values, which nothing
   reads. */
typedef struct { ShclStepKind kind; ShclPin pin; ShclV2Read v2; } ShclStep;

/* The counters a line rewrite reports back, and the one thing it asks.
   rules: the old rules the text is read by, V2 or PIN. pin: under PIN, which
   pinned rules, so which escapes they read and refused. v2: under V2, which
   of 1.0 to 2.0, if the format was found.
   bracketed: the line just rewritten put a 2.x comma list in brackets.
   refused_now: these rules refuse the line about to be rewritten, so it is
   not a correct 3.0 line, whatever the file is. */
/* either_way: under FROM_F8E_OR_A37, the line just read opens a raw block
   under 3.0-a37's rules and not under the older pins'.
   told: the caller named the format, so its own check names the lines
   still in error. */
typedef struct { ShclLex rules; ShclPin pin; ShclV2Read v2; int from_v2; size_t ambiguous; size_t lost; int bracketed; int refused_now; int unfinished; int keep_whole; int either_way; int told; } ShclMigrating;

/* The character a `\u` or `\U` escape names under 3.0-b10 to 3.0-a37 in *cp,
   and how many hex digits it takes in *len: 4 after `u`, 8 after `U`. 0 for a
   short run, a surrogate or a value past U+10FFFF. */
static int pin_codepoint(char kind, ShclStr after, uint32_t *cp, size_t *len) {
	size_t n = kind == 'u' ? 4 : 8;
	if (after.n < n) return 0;
	uint32_t v = 0;
	for (size_t i = 0; i < n; i++) {
		char c = after.p[i];
		uint32_t d;
		if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
		else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
		else return 0;
		if (v > 0x10FFFF) return 0;
		v = v * 16 + d;
	}
	if (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return 0;
	*cp = v; *len = n;
	return 1;
}

/* What 3.0-1f8 to 3.0-a37 read in double quotes: `\t`, `\n`, `\\`, `\"` and
   `\'` resolved, and with codepoints, from 3.0-b10, `\u` with 4 hex digits and
   `\U` with 8. Any other backslash stays. */
static ShclStr pin_escapes(ShclArena *a, ShclStr raw, int codepoints) {
	if (raw.n == 0 || !memchr(raw.p, '\\', raw.n)) return raw;
	ShclSB out = {0};
	size_t i = 0;
	while (i < raw.n) {
		char c = raw.p[i++];
		if (c != '\\') { sb_putc(a, &out, c); continue; }
		if (i == raw.n) { sb_putc(a, &out, '\\'); break; }
		c = raw.p[i];
		uint32_t cp; size_t len;
		if (c == 't') { sb_putc(a, &out, '\t'); i++; }
		else if (c == 'n') { sb_putc(a, &out, '\n'); i++; }
		else if (c == '\\' || c == '"' || c == '\'') { sb_putc(a, &out, c); i++; }
		else if ((c == 'u' || c == 'U') && codepoints && pin_codepoint(c, s_slice(raw, i + 1, raw.n), &cp, &len)) { sb_put_cp(a, &out, cp); i += 1 + len; }
		/* The character after it is copied on the next pass. */
		else sb_putc(a, &out, '\\');
	}
	return sb_S(&out);
}

/* True when the pin refused this double-quoted text: from 3.0-b10 a backslash
   pair it didn't know (E023), and from 3.0-f8e, in a value, `\t` or `\n` in
   text that starts like a Windows path, a drive or a share (E024). */
static int pin_bad_quoted(ShclStr raw, int value, ShclPin pin) {
	if (pin == SHCL_PIN_FROM_30D) return 0;
	int tab = 0;
	size_t i = 0;
	while (i < raw.n) {
		if (raw.p[i++] != '\\') continue;
		if (i == raw.n) return 1;
		char c = raw.p[i++];
		uint32_t cp; size_t len;
		if (c == 't' || c == 'n') tab = 1;
		else if (c == 'u' || c == 'U') {
			if (!pin_codepoint(c, s_slice(raw, i, raw.n), &cp, &len)) return 1;
			i += len;
		} else if (c != '\\' && c != '"' && c != '\'') return 1;
	}
	unsigned char c0 = raw.n ? (unsigned char)raw.p[0] : 0;
	int drive = raw.n >= 3 && ((c0 | 0x20) >= 'a' && (c0 | 0x20) <= 'z') && raw.p[1] == ':' && raw.p[2] == '\\';
	int share = raw.n >= 2 && raw.p[0] == '\\' && raw.p[1] == '\\';
	return pin >= SHCL_PIN_FROM_F8E && value && tab && (drive || share);
}

/* The text the old rules read for a piece as written, quoted as quote says:
   v2_text under 2.x, and under the rules of 3.0-1f8 to 3.0-a37 the escapes in
   double quotes only. */
static ShclStr old_text(ShclArena *a, ShclStr raw, ShclQuote quote, const ShclMigrating *st) {
	if (st->rules == SHCL_LEX_PIN) return quote == SHCL_QUOTE_DOUBLE ? pin_escapes(a, raw, st->pin >= SHCL_PIN_FROM_B10) : raw;
	return v2_text(a, raw);
}

/* Whether the pin refused piece p of rest, a value one or not: a quote that
   never closes, or a bad escape in double quotes. */
static int pin_refused_piece(ShclStr rest, const ShclPiece *p, int value, const ShclMigrating *st) {
	return p->quote == SHCL_QUOTE_OPEN || (p->quote == SHCL_QUOTE_DOUBLE && pin_bad_quoted(s_slice(rest, p->start, p->end), value, st->pin));
}

/* True when the old rules refused a line, as tokenized by them, so it has no
   reading to keep and stays as typed. Only the rules of 3.0-1f8 to 3.0-a37 are
   asked: a quote that never closes as a piece's last character (E017), a `[`
   first after the separator (E019), and from 3.0-b10 a bad escape in double
   quotes. The 2.x rewrite judges its lines itself. */
static int old_refused(ShclStr rest, const ShclTokens *tok, int item, const ShclMigrating *st) {
	if (st->rules != SHCL_LEX_PIN) return 0;
	for (size_t i = 0; i < tok->nseg; i++) {
		const ShclSegTok *seg = &tok->segments[i];
		if (pin_refused_piece(rest, &seg->name, 0, st) || (seg->has_selector && pin_refused_piece(rest, &seg->selector, 0, st))) return 1;
	}
	if (!tok->has_sep && !item) return 0;
	/* A raw block's info string is not escape text. */
	int fenced = !item && fence_open(s_slice(rest, tok->value_start, rest.n)).ok;
	int bracket = !item && tok->nelem > 0 && tok->elements[0].quote == SHCL_QUOTE_NONE && tok->elements[0].end > tok->elements[0].start && rest.p[tok->elements[0].start] == '[';
	if (bracket) return 1;
	for (size_t i = 0; !fenced && i < tok->nelem; i++)
		if (pin_refused_piece(rest, &tok->elements[i], 1, st)) return 1;
	return 0;
}

/* 2.x trimmed a blank the current rules keep, such as a no-break space or a
   vertical tab, at a piece's edges. A run of blanks on either side of the
   piece from ea to eb that holds one becomes a space, or nothing at the end
   of the line. */
static void v2_edge_edits(ShclArena *a, ShclStr text, size_t ea, size_t eb, ShclVecEdit *edits) {
	size_t i = ea, j = eb;
	int kept = 0;
	while (i > 0) {
		uint32_t c;
		size_t n = utf8_last(s_slice(text, 0, i), &c);
		if (!white_space(c)) break;
		if (!is_wsp(c)) kept = 1;
		i -= n;
	}
	if (kept) edit_push(a, edits, i, ea, s_lit(ea == text.n ? "" : " "));
	kept = 0;
	while (j < text.n) {
		uint32_t c;
		size_t n = utf8_decode(text.p, text.n, j, &c);
		if (!white_space(c)) break;
		if (!is_wsp(c)) kept = 1;
		j += n;
	}
	if (kept) edit_push(a, edits, eb, j, s_lit(j == text.n ? "" : " "));
}

/* The re-spellings a value's pieces need. Each piece is cut the 2.x way (a
   backslash shields the next character, an open quote is kept whole, a quote
   at both ends makes it quoted) and rewritten only where the current rules
   would read it as other text than 2.x did. 2.x resolved a backslash pair,
   so `"C:\\new"` is written `"C:\new"` and `C:\temp` gets the tab escape. */
static void value_edits(ShclArena *a, ShclStr text, const ShclTokens *tok, ShclVecEdit *edits, const ShclMigrating *st) {
	for (size_t i = 0; i < tok->nelem; i++) {
		const ShclPiece *p = &tok->elements[i];
		ShclStr raw = s_slice(text, p->start, p->end), why;
		int quoted = piece_quoted(p->quote);
		size_t ea = quoted ? p->start - 1 : p->start, eb = quoted ? p->end + 1 : p->end;
		if (st->rules == SHCL_LEX_V2) v2_edge_edits(a, text, ea, eb, edits);
		/* A comma or a `#` in a bare piece sat inside a quote 2.0 paired. */
		if (p->quote == SHCL_QUOTE_NONE && !memchr(raw.p, '\\', raw.n) && !memchr(raw.p, ',', raw.n) && !memchr(raw.p, '#', raw.n) && !has_mark(raw) && raw.n && !bare_trouble(a, raw, BARE_VALUE, &why)) continue;
		ShclStr logical = old_text(a, raw, p->quote, st);
		if (reads_same(a, s_slice(text, ea, eb), quoted, logical)) continue;
		edit_push(a, edits, ea, eb, migrate_spelling(a, logical, !(quoted || p->quote == SHCL_QUOTE_OPEN)));
	}
}

/* True when a 2.x comma list's commas cut a backtick pair, or a paren,
   bracket or brace pair, in 2, as in `` `select a, b` `` or `sma(close, 10)`.
   Only bare elements count, and a quoted one between keeps the pair open. */
static int v2_split_cuts_pair(ShclArena *a, ShclStr text, const ShclTokens *tok) {
	/* The element each open mark sits in. A pair's open mark goes on the
	   stack as its element times 4, plus 1 to 3 for which pair. */
	size_t tick = 0;
	int ticking = 0;
	ShclVecSize open = {0};
	for (size_t k = 0; k < tok->nelem; k++) {
		const ShclPiece *p = &tok->elements[k];
		if (p->quote != SHCL_QUOTE_NONE) continue;
		for (size_t j = p->start; j < p->end; j++) {
			const char *pairs = "([{)]}";
			const char *hit = text.p[j] ? strchr(pairs, text.p[j]) : NULL;
			if (text.p[j] == '`') {
				if (!ticking) { ticking = 1; tick = k; }
				else if (tick < k) return 1;
				else ticking = 0;
				continue;
			}
			if (!hit) continue;
			size_t kind = (size_t)(hit - pairs) % 3 + 1;
			if (hit - pairs < 3) {
				ShclVecSize_push(a, &open, k * 4 + kind);
				continue;
			}
			if (open.len && open.data[open.len - 1] % 4 == kind) {
				if (open.data[open.len - 1] / 4 < k) return 1;
				open.len--;
			}
		}
	}
	return 0;
}

/* True for a 2.x item that ends in a lone backslash with a blank and a comma after it. Bare, 2.x would read `a\,` as an escaped comma, so it goes in quotes. */
static int v2_lone_backslash(ShclStr text, const ShclPiece *p, const ShclMigrating *st) {
	size_t run = 0, after = p->end;
	while (run < p->end - p->start && text.p[p->end - 1 - run] == '\\') run++;
	skip_blank(text, &after, SHCL_LEX_V2);
	return st->rules == SHCL_LEX_V2 && run % 2 == 1 && after < text.n && text.p[after] == ',';
}

/* One 2.x element, as the text 2.x read, the way the writer writes it, unless its quoted spelling already reads the same. */
static ShclStr v2_element_text(ShclArena *a, ShclStr text, const ShclPiece *p, const ShclMigrating *st) {
	ShclStr logical = old_text(a, s_slice(text, p->start, p->end), p->quote, st);
	int quoted = piece_quoted(p->quote);
	if (quoted && reads_same(a, s_slice(text, p->start - 1, p->end + 1), 1, logical)) return s_slice(text, p->start - 1, p->end + 1);
	if (p->quote == SHCL_QUOTE_NONE && !needs_quotes(logical) && !v2_lone_backslash(text, p, st)) return logical;
	return quote_text(a, logical);
}

/* A 2.x value with a comma in brackets, since 2.x read every comma as an
   array. Its empty elements go, as 2.x dropped them. Each element is written
   the way the writer writes one inside `[]`, unless its quoted spelling
   already reads the same. */
static ShclStr v2_array_text(ShclArena *a, ShclStr text, const ShclTokens *tok, const ShclMigrating *st) {
	ShclSB out = {0};
	sb_putc(a, &out, '[');
	for (size_t i = 0; i < tok->nelem; i++) {
		const ShclPiece *p = &tok->elements[i];
		if (p->quote == SHCL_QUOTE_NONE && p->end <= p->start) continue;
		if (out.len > 1) sb_puts(a, &out, ", ");
		sb_putS(a, &out, v2_element_text(a, text, p, st));
	}
	sb_putc(a, &out, ']');
	return sb_S(&out);
}

/* True when the current rules read a value with no fault, as one piece:
   then `a,b` is a string now and was an array under 2.x. */
static int reads_clean_now(ShclArena *a, ShclStr text, size_t from) {
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize_value(a, text, from, SHCL_RULES_CURRENT, &tok);
	ShclFault f;
	return !tok.has_array && tok.nelem == 1 && !value_fault(a, &tok, text, &f);
}

/* The name a quoted field name, quotes included, reads as under the current
   rules, in *out; 0 when it does not read as one clean name. */
static int quoted_name_now(ShclArena *a, ShclStr spelled, ShclStr *out) {
	ShclSB l = {0};
	sb_putS(a, &l, spelled); sb_putc(a, &l, ':');
	ShclStr line = sb_S(&l);
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(a, line, ':', 0, SHCL_RULES_CURRENT, &tok);
	if (tok.has_fault || tok.has_misspelled || tok.nseg != 1) return 0;
	const ShclSegTok *seg = &tok.segments[0];
	if (seg->has_selector || !piece_quoted(seg->name.quote)) return 0;
	ShclStr why;
	return resolve_marks(a, s_slice(line, seg->name.start, seg->name.end), out, &why);
}

/* Defined below, beside the stamp reads. */
static int s_has(ShclStr text, ShclStr needle);

/* fence_on/ch/len: the block a child-indent or same-line fence opened, which
   the caller copies through until its close. */
static ShclStr migrate_line(ShclArena *ta, ShclArena *a, ShclStr rest, ShclTokens *tok, int *fence_on, unsigned char *fence_ch, size_t *fence_len, ShclMigrating *st) {
	if (rest.n == 0 || rest.p[0] == '#') return rest;
	/* A child-indent fence: 2.x read the info string to the end of the line. */
	ShclFence f = fence_open(rest);
	if (f.ok) { *fence_on = 1; *fence_ch = f.ch; *fence_len = f.len; return rest; }
	ShclVecEdit edits = {0};
	if (rest.p[0] == '*' && rest.n > 1 && is_wsp((unsigned char)rest.p[1])) {
		lex_value(ta, rest, 1, st->rules, tok);
		if (old_refused(rest, tok, 1, st)) return rest;
		edit_push(a, &edits, 0, 1, s_lit("-"));
		/* A bare comma was refused (E010), so there is nothing to convert.
		   A value's rules are an item's, and stricter about a colon, so
		   what reads clean as one reads clean as the other. */
		if (tok->nelem == 1) value_edits(a, rest, tok, &edits, st);
	} else {
		lex_line(ta, rest, ':', 0, st->rules, tok);
		/* 3.0-a37 let a line that doesn't tokenize take a fence after its
		   colon, as the current rules do, and the older pins didn't. A `- `
		   line was a field line then, and is an item now, which takes none
		   (2026112919211598). */
		if (tok->has_fault && st->rules == SHCL_LEX_PIN && st->pin >= SHCL_PIN_FROM_A37) {
			ShclFence lf = line_fence(ta, tok, rest);
			if (lf.ok) {
				*fence_on = 1; *fence_ch = lf.ch; *fence_len = lf.len;
				st->either_way = st->pin == SHCL_PIN_FROM_F8E_OR_A37;
			}
		}
		if (tok->has_fault || old_refused(rest, tok, 0, st)) return rest;
		/* A quote in the name half moved the comment for 1.0 to 2.0, and not
		   for the 2.x builds after them, so a file that doesn't say which it
		   was written for reads 2 ways. */
		unsigned char carried = 0;
		if (tok->has_sep && st->rules == SHCL_LEX_V2 && !st->from_v2) (void)v2_quotes(rest, 0, tok->sep, &carried);
		if (carried) {
			ShclTokens plain; memset(&plain, 0, sizeof plain);
			lex_value(ta, rest, tok->sep + 1, SHCL_LEX_V2, &plain);
			int same = plain.has_comment == tok->has_comment && (!plain.has_comment || plain.comment == tok->comment) && plain.nelem == tok->nelem;
			for (size_t i = 0; same && i < plain.nelem; i++) same = plain.elements[i].start == tok->elements[i].start && plain.elements[i].end == tok->elements[i].end && plain.elements[i].quote == tok->elements[i].quote;
			if (!same) { st->ambiguous++; return rest; }
		}
		size_t last = tok->nseg - 1;
		/* A selector in brackets is E029 now, so its line never reads clean
		   and is rewritten whatever the file says it is. Only `name:[disc]`
		   ending the line is a value here. */
		for (size_t i = 0; i < tok->nseg; i++)
			if (tok->segments[i].has_selector && !(i == last && !tok->has_sep)) st->refused_now = 1;
		for (size_t i = 0; i < tok->nseg; i++) {
			const ShclSegTok *seg = &tok->segments[i];
			ShclStr name = s_slice(rest, seg->name.start, seg->name.end);
			/* A quoted name with a backslash pair read as typed under 1.2 and
			   resolved under 2.0, so unless the format was found the file
			   can't say which name it meant. It stays as written and counts
			   as lost. Any other backslash is text either way. Only a real
			   escape mark needs another spelling. A bare name not led by a
			   letter goes in quotes, since `-` then a blank would start a list
			   item now.
			   A file that does not say it is 2.x could be a 3.0 one. Where it
			   reads clean under these rules as well, it is left and counted.
			   Under the rules of 3.0-1f8 to 3.0-a37 a double-quoted name
			   resolved its escapes, and 2 spellings of one name were one, so it
			   gets the spelling of the name it read, as under 2.0. 1.x keyed it
			   by its text as typed, so it gets a spelling of that. */
			int respell = 0, clean_now = 0;
			ShclStr logical_name = name;
			int found = st->rules == SHCL_LEX_PIN || (st->v2 != SHCL_V2_EITHER && piece_quoted(seg->name.quote));
			if (found && seg->name.quote != SHCL_QUOTE_NONE) {
				if ((name.n && memchr(name.p, '\\', name.n)) || has_mark(name)) {
					if (st->v2 != SHCL_V2_FROM_10 && st->v2 != SHCL_V2_FROM_11)
						logical_name = old_text(a, name, seg->name.quote, st);
					ShclStr now;
					clean_now = quoted_name_now(a, s_slice(rest, seg->name.start - 1, seg->name.end + 1), &now);
					respell = !clean_now || !s_eq(now, logical_name);
				} else clean_now = 1;
			} else if (piece_quoted(seg->name.quote)) {
				int pair = !s_eq(v2_text(a, name), name);
				if (pair) st->lost++;
				if (!pair && ((name.n && memchr(name.p, '\\', name.n)) || has_mark(name))) {
					ShclStr now;
					clean_now = quoted_name_now(a, s_slice(rest, seg->name.start - 1, seg->name.end + 1), &now);
					respell = !clean_now || !s_eq(now, name);
				}
			} else {
				/* `-` then a blank is a list item now. */
				clean_now = name.n == 1 && name.p[0] == '-' && (seg->name.end >= rest.n || is_wsp((unsigned char)rest.p[seg->name.end]));
				respell = !(name.n && ((name.p[0] | 0x20) >= 'a' && (name.p[0] | 0x20) <= 'z'));
			}
			if (respell && clean_now && !st->from_v2 && !st->refused_now) st->ambiguous++;
			else if (respell) {
				int q = seg->name.quote != SHCL_QUOTE_NONE;
				edit_push(a, &edits, q ? seg->name.start - 1 : seg->name.start, q ? seg->name.end + 1 : seg->name.end, escape_name(a, logical_name));
			}
			if (!seg->has_selector) continue;
			const ShclPiece *sel = &seg->selector;
			int quoted = piece_quoted(sel->quote);
			/* Back from the body to the `[`, and forward to the `]`. */
			size_t open = quoted ? sel->start - 1 : sel->start;
			while (open > 0 && is_wsp((unsigned char)rest.p[open - 1])) open--;
			open -= 1;
			size_t close = quoted ? sel->end + 1 : sel->end;
			while (rest.p[close] != ']') close++;
			int has_colon = 0; size_t colon = 0;
			size_t k = open;
			while (k > 0 && is_wsp((unsigned char)rest.p[k - 1])) k--;
			if (k > 0 && rest.p[k - 1] == ':') { has_colon = 1; colon = k - 1; }
			ShclStr body = s_slice(rest, sel->start, sel->end);
			ShclStr spelled = quoted ? s_slice(rest, sel->start - 1, sel->end + 1) : body;
			/* 2.x matched a selector by its text with the backslash pairs
			   resolved, as it read a value. */
			ShclStr logical = old_text(a, body, sel->quote, st);
			if (i == last && !tok->has_sep) {
				if (has_colon) {
					/* name:[disc] with nothing after it: 2.x read it as
					   `name: disc`. Two or more elements in there was refused
					   as a bracket array - a comma behind a backslash was not
					   one - and an index or the wildcard was refused as a
					   selector, so those stay as written. A bare body moves
					   into a value, where a fence run opens a raw block and a
					   leading `[` opens an array, so the emitter writes it. */
					if (!quoted && (index_shape(body) || (body.n == 1 && body.p[0] == '*'))) return rest;
					/* 2.x bound the bracket array, as one folded string. There
					   is no spelling to move that to - in brackets it is an
					   array of several now - so the binding goes, and the
					   caller hears about it rather than reading exit 0. */
					if (!quoted && v2_bracket_array(a, body, st->rules)) { st->lost++; return rest; }
					/* `[a]` is a one-element array now. */
					if (!st->from_v2 && !st->refused_now) {
						ShclTokens now; memset(&now, 0, sizeof now);
						tokenize_value(a, rest, colon + 1, SHCL_RULES_CURRENT, &now);
						ShclFault vf;
						if (now.has_array && !now.has_array_fault && !value_fault(a, &now, rest, &vf)) { st->ambiguous++; return rest; }
					}
					ShclStr spelling;
					if (!quoted) spelling = migrate_spelling(a, logical, 1);
					else if (reads_same(a, spelled, 1, logical)) spelling = spelled;
					else spelling = migrate_spelling(a, logical, 0);
					ShclSB sb = {0}; sb_puts(a, &sb, ": "); sb_putS(a, &sb, spelling);
					edit_push(a, &edits, colon, close + 1, sb_S(&sb));
					continue;
				}
			} else if (has_colon) {
				/* The colon goes, and one space after it when the author
				   spaced both sides, so `base : [x]` comes out `base (x)`. */
				int spaced = colon > 0 && is_wsp((unsigned char)rest.p[colon - 1]) && is_wsp((unsigned char)rest.p[colon + 1]);
				edit_push(a, &edits, colon, colon + 1 + (size_t)spaced, s_empty());
			}
			int index = !quoted && (index_shape(body) || (body.n == 1 && body.p[0] == '*'));
			/* 2.x matched an array value by its display form, and a selector
			   matches one plain value now, so nothing spells this. 1.x did
			   that for a quoted one too, and 1.0 matched a backslash pair as
			   typed, so the line can't say which instance it meant. */
			int v1_miss = 0;
			if (!index) {
				int comma = quoted && s_has(logical, s_lit(", "));
				if (st->v2 == SHCL_V2_FROM_10) v1_miss = comma || !s_eq(logical, body);
				else if (st->v2 == SHCL_V2_FROM_11) v1_miss = comma;
			}
			if (v1_miss || (!index && !quoted && v2_bracket_array(a, body, st->rules))) { st->lost++; return rest; }
			edit_push(a, &edits, open, open + 1, s_lit("("));
			edit_push(a, &edits, close, close + 1, s_lit(")"));
			/* A backslash pair 2.x resolved, a quote or a blank the body has
			   bare, a paren, or a real escape mark needs another spelling. */
			if (!index && !selector_reads_back(a, spelled, logical, quoted)) {
				ShclStr spelling = migrate_spelling(a, logical, 0);
				/* Nothing reads back as that body, so there is no way to
				   write it in parens. */
				if (!selector_reads_back(a, spelling, logical, 1)) { st->lost++; return rest; }
				edit_push(a, &edits, quoted ? sel->start - 1 : sel->start, quoted ? sel->end + 1 : sel->end, spelling);
			}
		}
		if (tok->has_sep) {
			/* A same-line fence: the info string ran to the end of the line. */
			ShclFence vf = fence_open(s_slice(rest, tok->value_start, rest.n));
			if (vf.ok) { *fence_on = 1; *fence_ch = vf.ch; *fence_len = vf.len; return s_splice(a, rest, &edits); }
			if (tok->nelem > 1) {
				/* 2.x split `sma(close, 10)` in 2, but nobody means half a
				   pair, so it waits for a look whatever the file is. A file
				   that does not say it is 2.x could be a 3.0 one, where `a,b`
				   is a string. `a, b` is an error there, so it is safe. */
				if (v2_split_cuts_pair(a, rest, tok)) st->ambiguous++; // NOLINT(bugprone-branch-clone): same order as the other bindings' checks
				else if (st->from_v2 || !reads_clean_now(a, rest, tok->sep + 1)) {
					size_t kept = shcl_tokens_element_count(tok);
					/* Only empty slots, which 2.x dropped: an empty value. */
					if (kept == 0) edit_push(a, &edits, tok->sep + 1, tok->value_end, s_empty());
					else if (kept == 1) {
						/* One left, which 2.x read as the plain value: `s,`
						   is `s`, and joins a `k: s` beside it, which `[s]`
						   would not. */
						for (size_t i = 0; i < tok->nelem; i++) {
							const ShclPiece *p = &tok->elements[i];
							if (p->quote == SHCL_QUOTE_NONE && p->end <= p->start) continue;
							edit_push(a, &edits, tok->value_start, tok->value_end, v2_element_text(a, rest, p, st));
							break;
						}
					} else {
						st->bracketed = 1;
						edit_push(a, &edits, tok->value_start, tok->value_end, v2_array_text(a, rest, tok, st));
					}
				} else st->ambiguous++;
			} else {
				size_t before = edits.len;
				value_edits(a, rest, tok, &edits, st);
				if (!st->from_v2 && !st->refused_now && edits.len > before && reads_clean_now(a, rest, tok->sep + 1)) {
					edits.len = before;
					st->ambiguous++;
				}
			}
		}
	}
	return s_splice(a, rest, &edits);
}

/* Walks a document's lines and tells raw-body content from the rest, the way
   one rule set reads the file: the current rules find a block where the parser
   does, and the 2.x rules where the rewrite does. */
typedef struct {
	ShclLex rules;
	ShclTokens tok;
	int fence_on; unsigned char fence_ch; size_t fence_len;
	/* Only the blocks a line opens are wanted, not what the rewrite counts. */
	ShclMigrating dry;
} ShclRawLines;

static void raw_lines_init(ShclRawLines *w, ShclLex rules) {
	memset(w, 0, sizeof *w);
	w->rules = rules;
	w->dry.rules = rules;
	w->dry.pin = SHCL_PIN_FROM_A37;
	w->dry.v2 = SHCL_V2_EITHER;
	w->dry.from_v2 = 1;
}

/* The raw block a line opens under the current rules: a fence line under a
   field, or a field line whose value is a fence, read as the parser reads
   them. A line refused for where it sits or for its text still takes its
   body. A line led by a fence character that opens no fence is a field line
   to the parser, as `~x: ~~~` is. */
static ShclFence opens_raw(ShclArena *ta, ShclStr rest, ShclTokens *tok) {
	rest = trim_wsp_start(rest);
	if (rest.p[0] == '`' || rest.p[0] == '~') {
		ShclFence f = child_fence(ta, rest, tok);
		if (f.ok) return f;
	}
	if (!is_field_text(rest)) return fence_open(s_empty());
	tokenize(ta, rest, ':', 0, SHCL_RULES_CURRENT, tok);
	return line_fence(ta, tok, rest);
}

/* The next line's text past its indent and the blanks after it in *rest, as the
   parser reads a comment, or 0 when the line is part of a raw block, fences
   included. */
static int raw_lines_step(ShclArena *ta, ShclArena *sc, ShclRawLines *w, ShclStr line, ShclStr *rest) {
	size_t bn = line.n;
	while (bn > 0 && line.p[bn - 1] == '\r') bn--;
	ShclStr body = s_slice(line, 0, bn);
	if (w->fence_on) {
		if (is_fence_close(body, w->fence_ch, w->fence_len)) w->fence_on = 0;
		return 0;
	}
	*rest = trim_wsp_end(s_slice(body, leading_ws(body).n, body.n));
	/* Only a line with a run of three backticks or tildes can open a block, so
	   the rest skip the tokenizer. */
	for (size_t k = 0; k + 2 < rest->n; k++) {
		char c = rest->p[k];
		if ((c == '`' || c == '~') && rest->p[k + 1] == c && rest->p[k + 2] == c) {
			if (w->rules == SHCL_LEX_CURRENT) {
				ShclFence f = opens_raw(ta, *rest, &w->tok);
				w->fence_on = f.ok; w->fence_ch = f.ch; w->fence_len = f.len;
			} else {
				arena_reset(sc);
				migrate_line(ta, sc, *rest, &w->tok, &w->fence_on, &w->fence_ch, &w->fence_len, &w->dry);
			}
			break;
		}
	}
	/* A carriage return is a blank but never indent, so the parser takes
	   `\r##    Format   4` as the comment `##    Format   4`, and so does the
	   canonical form. */
	*rest = trim_wsp_start(*rest);
	return 1;
}

/* What a document's Format line says, as shcl_read_format_version gives it,
   with the line it is on and, when SHCL_GOOD, the digits as written there,
   which the hints quote. */
typedef struct { int64_t value; int64_t minor; shcl_status status; size_t line; ShclStr digits; } ShclStamp;

/* The Format line's head without the blanks before the number. A line that is
   only this names no number. */
#define SHCL_FORMAT_WORD "##    Format"

const char *const shcl_format_names[SHCL_FORMAT_NAME_COUNT][2] = {
	{"1.0", "1.0"},
	{"1.1", "1.1"},
	{"2.0", "2.0"},
	{"3.0-1f8", "3.0-1f8"},
	{"3.0-871", "3.0-1f8"},
	{"3.0-30d", "3.0-30d"},
	{"3.0-0c9", "3.0-30d"},
	{"3.0-00f", "3.0-30d"},
	{"3.0-f2a", "3.0-30d"},
	{"3.0-b10", "3.0-b10"},
	{"3.0-f8e", "3.0-f8e"},
	{"3.0-a37", "3.0-a37"},
	{"3.0-231", "3.0-a37"},
	{"3.0-9ef", "3.0-9ef"},
	{"3.0-ea0", "3.0-9ef"},
	{"3.0-a65", "3.0-a65"},
	{"3.0-217", "3.0-a65"},
	{"3.0-a01", "3.0-a65"},
	{"3.0", "3.0"},
};

/* The stamp's head without the blank before the format, as SHCL_FORMAT_WORD
   is. */
#define SHCL_STAMP_WORD "## SHCL format"

/* A stamp's digits from k on as a number, capped at 32 bits, with k left
   after them. */
static int64_t stamp_number(ShclStr n, size_t *k) {
	uint64_t u = 0; int big = 0;
	for (; *k < n.n && is_adigit((unsigned char)n.p[*k]); (*k)++) {
		if (!big) { u = u * 10 + (uint64_t)(n.p[*k] - '0'); if (u > UINT32_MAX) big = 1; }
	}
	return big ? (int64_t)UINT32_MAX : (int64_t)u;
}

/* The major a stamp's format names, with its minor in *minor: `3` as beta1
   wrote it, which is minor 0, `3.0`, or a pin such as `3.0-a37`, or -1 when
   it is none of those. A number too big for 32 bits reads as the largest that
   fits, a format newer than this one. */
static int64_t stamp_format(ShclStr n, int64_t *minor) {
	size_t k = 0;
	int64_t major = stamp_number(n, &k);
	*minor = 0;
	if (k == 0) return -1;
	if (k < n.n) {
		if (n.p[k] != '.') return -1;
		size_t d = ++k;
		*minor = stamp_number(n, &k);
		if (k == d) return -1;
		if (k < n.n) {
			if (n.p[k] != '-' || k + 1 == n.n) return -1;
			for (k++; k < n.n; k++) {
				unsigned char c = (unsigned char)n.p[k];
				if (!is_adigit(c) && (c < 'a' || c > 'z')) return -1;
			}
		}
	}
	return major;
}

/* The stamp names a newer format than this reader's: a newer major, or a
   newer minor of this one, whose added syntax these rules don't know. A save
   of it would write those lines by these rules, so none does. */
static int names_newer(ShclStamp st) {
	return st.status == SHCL_GOOD && (st.value > SHCL_FORMAT_MAJOR || (st.value == SHCL_FORMAT_MAJOR && st.minor > SHCL_FORMAT_MINOR));
}

static shcl_read_i64 stamp_read(const char *text, size_t len, int *newer);
static ShclStamp stamp_of(const char *text, size_t len);

/* Whether text holds needle anywhere. */
static int s_has(ShclStr text, ShclStr needle) {
	if (needle.n == 0) return 1;
	for (size_t i = 0; i + needle.n <= text.n; i++) {
		const char *hit = (const char *)memchr(text.p + i, needle.p[0], text.n - needle.n + 1 - i);
		if (!hit) return 0;
		// codeql[cpp/loop-variable-changed] skips ahead to the memchr hit
		i = (size_t)(hit - text.p);
		if (memcmp(hit, needle.p, needle.n) == 0) return 1;
	}
	return 0;
}

/* The stamp lines shcl has written, head and format: `## SHCL format 3.0`, the info block's `##    Format   3.0`, and beta1's `##    Format   3`. Of the stamp lines, only these and one naming a newer format decide a file's format. Any other, as `2.0`, `1.1`, `3.0-a37` or `3.00`, is ignored and kept as typed, since shcl never wrote it (2026120908123388). */
static const char *const written_stamps[3] = {"## SHCL format 3.0", "##    Format   3.0", "##    Format   3"};

/* shcl_read_format_version() on text with the BOM already off. Digits that do
   not fit 32 bits read as the largest number that does: a format newer than
   this one, so the file is left alone like any other newer one.
   A Format line pasted into a raw body is that block's content, and taking it
   as the file's would rewrite a current file, or leave an old one alone. A
   stamp counts outside the blocks the parser finds. A line that names no
   number counts where these rules or 2.x's read it outside a block, and only
   when no stamp counts, and it never decides the format.
   Only a stamp line in written_stamps, or one naming a newer format, counts, and every other is ignored. Of those, the newest decides, `3.0` over beta1's `3`, and the first of equals (2026120908123388). */
static ShclStamp format_line_read(ShclArena *ta, ShclArena *sc, ShclStr text) {
	size_t headn = sizeof(SHCL_FORMAT_LINE_HEAD) - 1, stampn = sizeof(SHCL_STAMP_HEAD) - 1, start = 0;
	ShclStamp none; none.value = 0; none.minor = 0; none.status = SHCL_NOT_FOUND; none.line = 0; none.digits = s_empty();
	/* Most documents have no Format line, and every load asks. */
	if (!s_has(text, s_lit(SHCL_FORMAT_WORD)) && !s_has(text, s_lit(SHCL_STAMP_WORD))) return none;
	ShclStamp newest = none, unread = none;
	int newest_dot = 0;
	ShclRawLines now, then;
	raw_lines_init(&now, SHCL_LEX_CURRENT);
	raw_lines_init(&then, SHCL_LEX_V2);
	size_t lineno = 0;
	for (size_t i = 0; i <= text.n; i++) {
		if (i < text.n && text.p[i] != '\n') continue;
		ShclStr raw = s_slice(text, start, i);
		start = i + 1;
		lineno++;
		ShclStr current = s_empty(), old = s_empty();
		int in_now = raw_lines_step(ta, sc, &now, raw, &current);
		int in_then = raw_lines_step(ta, sc, &then, raw, &old);
		ShclStr line = in_now ? current : old;
		if (!(in_now || in_then)) continue;
		ShclStr n;
		if (line.n >= headn && memcmp(line.p, SHCL_FORMAT_LINE_HEAD, headn) == 0) n = s_slice(line, headn, line.n);
		else if (line.n >= stampn && memcmp(line.p, SHCL_STAMP_HEAD, stampn) == 0) n = s_slice(line, stampn, line.n);
		else if (s_eq(line, s_lit(SHCL_FORMAT_WORD)) || s_eq(line, s_lit(SHCL_STAMP_WORD))) n = s_empty();
		else continue;
		int64_t minor;
		int64_t v = stamp_format(n, &minor);
		if (v < 0) {
			if (!unread.line) { unread.status = n.n ? SHCL_BAD_TYPE : SHCL_EMPTY; unread.line = lineno; }
			continue;
		}
		int counts = v > SHCL_FORMAT_MAJOR || (v == SHCL_FORMAT_MAJOR && minor > SHCL_FORMAT_MINOR);
		for (size_t k = 0; k < sizeof written_stamps / sizeof written_stamps[0]; k++) counts = counts || s_eq(line, s_lit(written_stamps[k]));
		if (!in_now || !counts) continue;
		int dot = n.n && memchr(n.p, '.', n.n) != NULL;
		if (!newest.line || v > newest.value || (v == newest.value && (minor > newest.minor || (minor == newest.minor && dot && !newest_dot)))) {
			newest.value = v; newest.minor = minor; newest.status = SHCL_GOOD; newest.line = lineno; newest.digits = n; newest_dot = dot;
		}
	}
	return newest.line ? newest : unread;
}

/* The text with the Format line format_line_read found on `line` naming this
   format instead, indent and line end kept, built in *sb from a. 0 when the new
   line would not read as the file's stamp, as when a rewrite left it in a raw
   body, so a caller adds the line rather than lose it. */
static int restamp_as(ShclArena *a, ShclArena *sc, ShclStr text, size_t line, const char *stamp, ShclSB *sb);
static int restamp(ShclArena *a, ShclArena *sc, ShclStr text, size_t line, ShclSB *sb) {
	return restamp_as(a, sc, text, line, SHCL_FORMAT_LINE, sb);
}

/* restamp() writing stamp on the line. */
static int restamp_as(ShclArena *a, ShclArena *sc, ShclStr text, size_t line, const char *stamp, ShclSB *sb) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclStr bom = s_empty(), body = text;
	if (text.n >= 3 && (unsigned char)text.p[0] == 0xEF && (unsigned char)text.p[1] == 0xBB && (unsigned char)text.p[2] == 0xBF) {
		bom = s_slice(text, 0, 3);
		body = s_slice(text, 3, text.n);
	}
	memset(sb, 0, sizeof *sb);
	sb_reserve(a, sb, text.n + 4);
	sb_putS(a, sb, bom);
	size_t start = 0, lineno = 0;
	for (size_t i = 0; i <= body.n; i++) {
		if (i < body.n && body.p[i] != '\n') continue;
		ShclStr l = s_slice(body, start, i);
		start = i + 1;
		if (lineno++ > 0) sb_putc(a, sb, '\n');
		if (lineno != line) { sb_putS(a, sb, l); continue; }
		/* The indent and any carriage return after it stay, as raw_lines_step
		   skips them. */
		ShclStr lead = s_slice(l, 0, l.n - trim_wsp_start(l).n);
		ShclStr rest = trim_wsp_end(s_slice(l, lead.n, l.n));
		sb_putS(a, sb, lead);
		sb_puts(a, sb, stamp);
		sb_putS(a, sb, s_slice(l, lead.n + rest.n, l.n));
	}
	ShclStr r = sb_S(sb);
	ShclStamp now = format_line_read(a, sc, s_slice(r, bom.n, r.n));
	return now.status == SHCL_GOOD && now.value == SHCL_FORMAT_MAJOR && now.line == line;
}

/* The stamp read names this format whole, as `3.0`, rather than beta1's major
   alone or a pin. */
static int names_this(ShclStamp st) {
	ShclStr line = s_lit(SHCL_STAMP_LINE);
	return st.status == SHCL_GOOD && s_eq(st.digits, s_slice(line, sizeof(SHCL_STAMP_HEAD) - 1, line.n));
}

/* The text a save writes, in *out from a: its stamp names this format. The
   line format_line_read finds is rewritten where it is, with its own head, and
   a text with none gets SHCL_STAMP_LINE at the end, ending with eol. A text
   naming a newer format keeps its line, so the next load still sees it. 0 when
   the added line would not read as the stamp, as after a raw block left open. */
static int stamped_in(ShclArena *a, ShclArena *sc, ShclStr text, const char *eol, ShclStr *out) {
	ShclStr body = text;
	if (text.n >= 3 && (unsigned char)text.p[0] == 0xEF && (unsigned char)text.p[1] == 0xBB && (unsigned char)text.p[2] == 0xBF) body = s_slice(text, 3, text.n);
	ShclStamp found = format_line_read(a, sc, body);
	if (names_newer(found) || names_this(found)) { *out = text; return 1; }
	ShclSB sb;
	if (found.status == SHCL_GOOD) {
		size_t start = 0, lineno = 1;
		for (size_t i = 0; i < body.n && lineno < found.line; i++) if (body.p[i] == '\n') { lineno++; start = i + 1; }
		size_t end = start;
		while (end < body.n && body.p[end] != '\n') end++;
		ShclStr head = s_slice(body, start, end);
		head = s_slice(head, leading_ws(head).n, head.n);
		const char *line = s_starts(head, SHCL_STAMP_WORD) ? SHCL_STAMP_LINE : SHCL_FORMAT_LINE;
		if (restamp_as(a, sc, text, found.line, line, &sb)) { *out = sb_S(&sb); return 1; }
	}
	memset(&sb, 0, sizeof sb);
	sb_reserve(a, &sb, text.n + sizeof(SHCL_STAMP_LINE) + 2);
	sb_putS(a, &sb, text);
	SHCL_ANALYZER_SKIP if (body.n && body.p[body.n - 1] != '\n') sb_puts(a, &sb, eol); // body.n is what the emitter wrote; clang loses it
	sb_puts(a, &sb, SHCL_STAMP_LINE);
	sb_puts(a, &sb, eol);
	ShclStr r = sb_S(&sb);
	if (!names_this(format_line_read(a, sc, s_slice(r, text.n - body.n, r.n)))) return 0;
	*out = r;
	return 1;
}

/* The line ending most of the text's lines end with. A tie goes to LF. */
static const char *majority_eol(ShclStr text) {
	size_t crlf = 0, lf = 0;
	for (size_t i = 0; i < text.n; i++) {
		if (text.p[i] != '\n') continue;
		if (i > 0 && text.p[i - 1] == '\r') crlf++;
		else lf++;
	}
	return crlf > lf ? "\r\n" : "\n";
}

/* The two arenas a migration builds in, and the document it parses to ask
   which lines these rules refuse. They sit off the frame so the recovery point
   in migrate_text can still reach them: a longjmping SHCL_OOM skips this frame,
   and an ordinary local is indeterminate by the time the jump arrives. */
typedef struct { ShclArena a, sc; shcl_doc *doc, *then; unsigned char *flags; size_t nlines; } ShclMigrateOwn;

/* The diagnostics of text's load, in own->doc, which the caller frees. */
static const ShclVecDiag *migrate_load(ShclMigrateOwn *own, ShclStr text) {
	shcl_doc *d = own->doc = shcl_parse(text.p, text.n);
	if (!d) arena_panic(own->a.panic);
	return &d->diags;
}
static void migrate_unload(ShclMigrateOwn *own) { shcl_free(own->doc); own->doc = NULL; }

/* Marks in mark the field lines the text's parse gives E001, and gives how many. That code is only for a field line where a parent holds `- ` items, whatever its column or path. */
static size_t fields_beside_items(ShclMigrateOwn *own, ShclStr text, unsigned char *mark, size_t nlines) {
	if (!text.n || !memchr(text.p, '-', text.n)) return 0;
	const ShclVecDiag *dv = migrate_load(own, text);
	size_t n = 0;
	for (size_t k = 0; k < dv->len; k++) {
		size_t line = dv->data[k].line;
		if (strcmp(dv->data[k].code, "E001") != 0 || line < 1 || line > nlines || mark[line]) continue;
		mark[line] = 1;
		n++;
	}
	migrate_unload(own);
	return n;
}

/* What a parse here does that a load doesn't. NULL for a load. */
typedef struct { int late; struct ShclPairs *pairs; } ShclParseHow;
static shcl_doc *do_parse(const char *text, size_t len, shcl_strictness strict, size_t max_nodes, size_t max_elements, size_t max_diags, int track_dropped, const ShclParseHow *how);

/* By bytes, a shorter name first where the rest is the same. */
static int s_order(ShclStr a, ShclStr b) {
	size_t n = min_sz(a.n, b.n);
	int c = n ? memcmp(a.p, b.p, n) : 0;
	return c ? c : (a.n > b.n) - (a.n < b.n);
}
typedef struct { ShclStr name; size_t at, node; } ShclNamed;
static int named_cmp(const void *x, const void *y) { // NOLINT(bugprone-easily-swappable-parameters): qsort's signature
	const ShclNamed *a = (const ShclNamed *)x, *b = (const ShclNamed *)y;
	int c = s_order(a->name, b->name);
	return c ? c : (a->at > b->at) - (a->at < b->at);
}
/* A node's children by name, since the order of 2 names is nothing a read sees. */
static ShclNamed *kids_by_name(ShclArena *a, const shcl_doc *d, size_t n, size_t *len) {
	ShclVecSize kids = NODE(d, n).children;
	*len = kids.len;
	ShclNamed *v = (ShclNamed *)arena_alloc(a, (kids.len + 1) * sizeof *v);
	for (size_t k = 0; k < kids.len; k++) { v[k].name = NODE(d, kids.data[k]).name; v[k].at = k; v[k].node = kids.data[k]; }
	if (kids.len) qsort(v, kids.len, sizeof *v, named_cmp);
	return v;
}
/* Marks the lines that read otherwise now that 2 equal blocks or lists of one name are one instance from the line that makes them equal, and gives how many. 1.1 to 3.0-a37 joined them at the end of the parse, and 1.0 never did, so an index on a line before that counted both, and a line between put its fields ahead of the second one's. */
static size_t folds_apart(ShclMigrateOwn *own, ShclStr text, unsigned char *mark, size_t nlines) { // NOLINT(bugprone-easily-swappable-parameters): mark and nlines go together
	/* A fence or a stacked list under its field's line is what joins late. */
	if (!text.n || (!memchr(text.p, '~', text.n) && !memchr(text.p, '`', text.n) && !memchr(text.p, '-', text.n))) return 0;
	const ShclParseHow how = {1, NULL};
	const shcl_doc *then = own->then = do_parse(text.p, text.n, SHCL_STANDARD, 0, 0, 0, 0, &how);
	if (!then) arena_panic(own->a.panic);
	size_t n = 0;
	if (then->late_folds) {
		(void)migrate_load(own, text);
		const shcl_doc *now = own->doc;
		ShclVecSize open = {0};
		ShclVecSize_push(&own->sc, &open, 0); ShclVecSize_push(&own->sc, &open, 0);
		while (open.len) {
			size_t b = open.data[--open.len], a = open.data[--open.len], nw, ni;
			const ShclNamed *was = kids_by_name(&own->sc, then, a, &nw), *is = kids_by_name(&own->sc, now, b, &ni);
			for (size_t i = 0, j = 0; i < nw || j < ni;) {
				const ShclNode *w = i < nw ? &NODE(then, was[i].node) : NULL, *m = j < ni ? &NODE(now, is[j].node) : NULL;
				if (w && m && merge_eq(w->name, &w->value, m->name, &m->value)) {
					ShclVecSize_push(&own->sc, &open, was[i++].node); ShclVecSize_push(&own->sc, &open, is[j++].node);
					continue;
				}
				/* The first of a name says it, so on to the next name. */
				const ShclNode *first = !w || (m && s_order(m->name, w->name) < 0) ? m : w;
				if (!first) break;
				if (first->line >= 1 && first->line <= nlines && !mark[first->line]) { mark[first->line] = 1; n++; }
				while (i < nw && s_eq(was[i].name, first->name)) i++;
				while (j < ni && s_eq(is[j].name, first->name)) j++;
			}
		}
		migrate_unload(own);
	}
	shcl_free(own->then); own->then = NULL;
	return n;
}

/* The fence run of a line that closed a raw block under 1.0 to 2.0, which
   trimmed every White_Space character off its edges, where now only a space
   or a tab comes off: 1 with the run in *run when run isn't NULL, or 0. */
static int v2_fence_close(ShclStr line, unsigned char ch, size_t len, ShclStr *run) { // NOLINT(bugprone-easily-swappable-parameters): fence char, then run length, as the fence reader gives them
	ShclStr t = s_trim(line);
	if (t.n < len) return 0;
	for (size_t i = 0; i < t.n; i++) if ((unsigned char)t.p[i] != ch) return 0;
	if (run) *run = t;
	return 1;
}

/* One line of rest, from pos, its carriage returns off, with *next past its
   '\n' or past the end. */
static ShclStr raw_body_line(ShclStr rest, size_t pos, size_t *next) {
	size_t e = pos;
	while (e < rest.n && rest.p[e] != '\n') e++;
	*next = e + 1;
	size_t bn = e;
	while (bn > pos && rest.p[bn - 1] == '\r') bn--;
	return s_slice(rest, pos, bn);
}

/* A raw body as 1.0 to 2.0 read it, for the lines in rest, the text after
   its opening line's '\n'. Those formats took the indent shared by the
   body's lines that hold more than blanks off each line. 1.x blanked a line
   of blanks, and 2.0 took off what such a line shares with that indent. Now
   only the closing fence's indent comes off. So when a line would read
   otherwise now, each line that holds more than blanks is written as that
   indent and the text it read then, which a second run reads the same, and
   a line of blanks only where it reads otherwise. The rest stay as typed, a
   NULL p. A block that never closes stays as typed, since 2.x read it with
   an error and it is unfinished here. migrate's own read, with no format
   found, keeps them all too, since the 2.x dev builds after 2.0 read a body
   as it reads now, and counts a body 1.0 to 2.0 read otherwise as
   ambiguous. *count gets the number of lines, 0 with NULL when none
   change. In a. */
static ShclStr *v2_raw_body(ShclArena *a, ShclStr rest, unsigned char ch, size_t len, ShclV2Read v2, size_t *count) {
	*count = 0;
	if (v2 == SHCL_V2_EITHER) return NULL;
	size_t nb = 0, pos = 0, next = 0;
	int closed = 0;
	ShclStr nest = s_empty();
	while (pos <= rest.n) {
		ShclStr b = raw_body_line(rest, pos, &next);
		if (v2_fence_close(b, ch, len, NULL)) { nest = leading_ws(b); closed = 1; break; }
		nb++;
		pos = next;
	}
	if (!closed) return NULL;
	ShclStr *body = (ShclStr *)arena_alloc(a, (nb + 1) * sizeof *body);
	ShclStr *then = (ShclStr *)arena_alloc(a, (nb + 1) * sizeof *then);
	pos = 0;
	for (size_t k = 0; k < nb; k++) { body[k] = raw_body_line(rest, pos, &next); pos = next; }
	ShclStr common = s_empty();
	int seen = 0;
	for (size_t k = 0; k < nb; k++) {
		if (!s_trim(body[k]).n) continue;
		ShclStr lead = leading_ws(body[k]);
		if (!seen) { common = lead; seen = 1; continue; }
		size_t n = 0;
		while (n < common.n && n < lead.n && common.p[n] == lead.p[n]) n++;
		common.n = n;
	}
	int same = 1;
	for (size_t k = 0; k < nb; k++) {
		if (v2 == SHCL_V2_FROM_20) then[k] = strip_common(body[k], common);
		else if (!s_trim(body[k]).n) then[k] = s_empty();
		else then[k] = s_slice(body[k], common.n, body[k].n);
		if (!s_eq(strip_common(body[k], nest), then[k])) same = 0;
	}
	if (same) return NULL;
	ShclStr *out = (ShclStr *)arena_alloc(a, (nb + 1) * sizeof *out);
	for (size_t k = 0; k < nb; k++) {
		ShclStr want = s_empty();
		if (then[k].n) {
			char *w = (char *)arena_alloc(a, nest.n + then[k].n);
			memcpy(w, nest.p, nest.n);
			memcpy(w + nest.n, then[k].p, then[k].n);
			want.p = w; want.n = nest.n + then[k].n;
		}
		int keep = s_trim(body[k]).n ? s_eq(body[k], want) : s_eq(strip_common(body[k], nest), then[k]);
		if (keep) { out[k].p = NULL; out[k].n = 0; }
		else out[k] = want;
	}
	*count = nb;
	return out;
}

/* Whether 1.0, 1.1 or 2.0 read a raw body, for the lines in rest, the text
   after its opening line's '\n', otherwise than these rules do: with the
   indent its lines shared taken off, or closed on a line only they took as
   its closing fence. Scratch in a. */
static int v2_reads_body_otherwise(ShclArena *a, ShclStr rest, unsigned char ch, size_t len) { // NOLINT(bugprone-easily-swappable-parameters): fence char, then run length, as the fence reader gives them
	for (size_t pos = 0, next = 0; pos <= rest.n; pos = next) {
		ShclStr b = raw_body_line(rest, pos, &next);
		if (v2_fence_close(b, ch, len, NULL)) {
			if (!is_fence_close(b, ch, len)) return 1;
			break;
		}
	}
	static const ShclV2Read reads[] = {SHCL_V2_FROM_11, SHCL_V2_FROM_20};
	for (size_t r = 0; r < sizeof reads / sizeof reads[0]; r++) {
		size_t n = 0;
		ShclStr *body = v2_raw_body(a, rest, ch, len, reads[r], &n);
		for (size_t k = 0; body && k < n; k++) if (body[k].p) return 1;
	}
	return 0;
}

/* A list of one, or a line read as one: its parent, name and text. */
typedef struct { size_t parent; ShclStr name, text; } ShclPairAt;
static int pair_at_cmp(const void *x, const void *y) { // NOLINT(bugprone-easily-swappable-parameters): qsort's signature
	const ShclPairAt *a = (const ShclPairAt *)x, *b = (const ShclPairAt *)y;
	int c = (a->parent > b->parent) - (a->parent < b->parent);
	if (!c) c = s_order(a->name, b->name);
	return c ? c : s_order(a->text, b->text);
}
typedef struct { size_t parent; uint64_t hash; size_t child; } ShclPairKid;
static int pair_kid_cmp(const void *x, const void *y) { // NOLINT(bugprone-easily-swappable-parameters): qsort's signature
	const ShclPairKid *a = (const ShclPairKid *)x, *b = (const ShclPairKid *)y;
	int c = (a->parent > b->parent) - (a->parent < b->parent);
	if (!c) c = (a->hash > b->hash) - (a->hash < b->hash);
	return c ? c : (a->child > b->child) - (a->child < b->child);
}
/* Per node of the parse: where its parent was and where it was in the pass before, 1 past each and 0 for not looked up or nowhere, how many lines that were a list already it has, and 1 past where a fold put it. */
typedef struct { size_t under, was, lists, into; } ShclPairNode;
DEFINE_VEC(ShclVecPairNode, ShclPairNode)
/* A line read as a list, and what its value is written as. */
typedef struct { size_t line; ShclPairAt at; ShclStr with; } ShclPairLine;
DEFINE_VEC(ShclVecPairLine, ShclPairLine)
/* What the pass before read, for a parse in v2_fold_scalars that takes each scalar beside a list of it alone as that list. So a run of them, or one under another, is one pass rather than one each (2026122212024581). What the parse adds is in its document's arena. */
typedef struct ShclPairs {
	const shcl_doc *was;
	/* Each list of one and each node with children, sorted. */
	ShclPairKid *kids; size_t nkids;
	ShclVecPairNode nodes;
	ShclVecPairLine wrote;
	/* An index line picked an instance after one of wrote, or none, which could differ pass by pass. */
	int index;
} ShclPairs;

static int is_list_of_one(const ShclNode *nd) { return nd->value.kind == V_ARRAY && nd->value.nels == 1; }

/* In a, for the parse of the text after was's. */
static ShclPairs *pairs_of(ShclArena *a, const shcl_doc *was) {
	ShclPairs *q = (ShclPairs *)arena_alloc(a, sizeof *q);
	memset(q, 0, sizeof *q);
	q->was = was;
	q->kids = (ShclPairKid *)arena_alloc(a, (was->nodes.len + 1) * sizeof *q->kids);
	for (size_t p = 0; p < was->nodes.len; p++) {
		ShclVecSize ch = NODE(was, p).children;
		for (size_t k = 0; k < ch.len; k++) {
			const ShclNode *nd = &NODE(was, ch.data[k]);
			if (!nd->children.len && !is_list_of_one(nd)) continue;
			ShclPairKid *kid = &q->kids[q->nkids++];
			kid->parent = p; kid->hash = merge_hash(nd->name, &nd->value); kid->child = ch.data[k];
		}
	}
	qsort(q->kids, q->nkids, sizeof *q->kids, pair_kid_cmp);
	return q;
}

/* The child of at in the pass before, 1 past it, or 0. */
static size_t pair_step(const ShclPairs *q, size_t at, ShclStr name, const ShclValue *v) {
	ShclPairKid want; want.parent = at; want.hash = merge_hash(name, v); want.child = 0;
	size_t lo = 0, hi = q->nkids;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (pair_kid_cmp(&q->kids[mid], &want) < 0) lo = mid + 1; else hi = mid;
	}
	if (lo == q->nkids || q->kids[lo].parent != at || q->kids[lo].hash != want.hash) return 0;
	const ShclNode *nd = &NODE(q->was, q->kids[lo].child);
	return merge_eq(nd->name, &nd->value, name, v) ? q->kids[lo].child + 1 : 0;
}

static size_t pair_end(const ShclPairs *q, size_t n) {
	while (n < q->nodes.len && q->nodes.data[n].into) n = q->nodes.data[n].into - 1;
	return n;
}

/* Whether each line read as a list still has one beside it that was a list already. A list can go once the lines under a scalar move, and passes one at a time would have stopped there. */
static int pairs_kept(ShclArena *a, const ShclPairs *q, const shcl_doc *d) {
	if (q->index) return 0;
	ShclPairAt *there = (ShclPairAt *)arena_alloc(a, (d->nodes.len + 1) * sizeof *there);
	size_t n = 0;
	for (size_t k = 0; k < d->nodes.len; k++) {
		if (!NODE(d, k).star_list && (k >= q->nodes.len || !q->nodes.data[k].lists)) continue;
		const ShclNode *nd = &NODE(d, pair_end(q, k));
		if (!is_list_of_one(nd)) continue;
		there[n].parent = pair_end(q, nd->parent); there[n].name = nd->name; there[n].text = nd->value.els[0].text;
		n++;
	}
	if (n) qsort(there, n, sizeof *there, pair_at_cmp);
	for (size_t k = 0; k < q->wrote.len; k++) {
		ShclPairAt at = q->wrote.data[k].at;
		at.parent = pair_end(q, at.parent);
		if (!n || !bsearch(&at, there, n, sizeof *there, pair_at_cmp)) return 0;
	}
	return 1;
}

/* Whether a line's value is one the fold can write in brackets. */
static int one_plain(const ShclTokens *tok) { return !tok->has_fault && tok->has_sep && !tok->has_array && tok->nelem == 1; }

/* The first passes read the text alone, so what they settle comes out as it always did. After them each reads what the one before found too. With lines left after the last, those count as lost, and the upgrade writes nothing. */
enum { SHCL_FOLD_PLAIN = 8, SHCL_FOLD_PASSES = 16 };

/* Writes with as the value of line at, or with write 0 only says whether it can be. */
static int write_folded(ShclArena *a, ShclStr *lines, size_t n, size_t at, ShclStr with, ShclTokens *tok, int write) { // NOLINT(bugprone-easily-swappable-parameters): lines and n go together
	if (at < 1 || at > n) return 0;
	ShclStr line = lines[at - 1];
	size_t bom = at == 1 && line.n >= 3 && (unsigned char)line.p[0] == 0xEF && (unsigned char)line.p[1] == 0xBB && (unsigned char)line.p[2] == 0xBF ? 3 : 0;
	size_t bn = line.n;
	while (bn > bom && line.p[bn - 1] == '\r') bn--;
	ShclStr body = s_slice(line, bom, bn);
	ShclStr indent = leading_ws(body);
	lex_line(a, trim_wsp_end(s_slice(body, indent.n, body.n)), ':', 0, SHCL_LEX_CURRENT, tok);
	if (!one_plain(tok)) return 0;
	if (!write) return 1;
	size_t start = bom + indent.n;
	ShclSB nw = {0, 0, 0};
	sb_putS(a, &nw, s_slice(line, 0, start + tok->value_start));
	sb_putS(a, &nw, with);
	sb_putS(a, &nw, s_slice(line, start + tok->value_end, line.n));
	lines[at - 1] = sb_S(&nw);
	return 1;
}

/* 1.0 to 3.0-a37 keyed an instance by its strings alone, so `k: x` and a list
   of `x` alone under the same parent were one instance, which a fold made
   where the list closed. A list isn't a scalar now, so they read as 2. Each
   such scalar is written as an array of one, and the text read again, since a
   line of the same scalar that folded into it reads apart then, and the lines
   under it can make a new pair. 0 when nothing changes, else 1 with the text
   in *out and each line written marked 2 in flags, as a bracketed comma list
   is. The line of each such scalar left as it was because it holds a child's
   value, as `k[x].c: 1` does, is marked 8 (2026120111534761), and so is one
   left when SHCL_FOLD_PASSES ran out. */
static int v2_fold_scalars(ShclMigrateOwn *own, ShclStr text, ShclTokens *tok, unsigned char *flags, size_t nlines, ShclStr *out) { // NOLINT(bugprone-easily-swappable-parameters): flags and nlines go together
	ShclArena *a = &own->a, *sc = &own->sc;
	/* Only a stacked list or brackets make an array. */
	if (!memchr(text.p, '-', text.n) && !memchr(text.p, '[', text.n)) return 0;
	size_t n = 1;
	for (size_t i = 0; i < text.n; i++) n += text.p[i] == '\n';
	ShclStr *lines = (ShclStr *)arena_alloc(a, n * sizeof *lines);
	for (size_t i = 0, k = 0, start = 0; i <= text.n; i++) {
		if (i < text.n && text.p[i] != '\n') continue;
		lines[k++] = s_slice(text, start, i);
		start = i + 1;
	}
	int wrote = 0, held = 0;
	ShclSB joined = {0, 0, 0};
	for (int pass = 1; pass <= SHCL_FOLD_PASSES; pass++) {
		joined.len = 0;
		for (size_t k = 0; k < n; k++) {
			if (k) sb_putc(a, &joined, '\n');
			sb_putS(a, &joined, lines[k]);
		}
		arena_reset(sc);
		if (own->then) {
			ShclPairs *q = pairs_of(sc, own->then);
			const ShclParseHow how = {0, q};
			shcl_doc *fast = own->doc = do_parse(joined.data, joined.len, SHCL_STANDARD, 0, 0, 0, 0, &how);
			if (!fast) arena_panic(a->panic);
			fast->pairs = NULL;
			int kept = pairs_kept(sc, q, fast);
			/* The parse read these as written already, so only a hit needs another. */
			for (size_t k = 0; kept && k < q->wrote.len; k++) {
				if (!write_folded(a, lines, n, q->wrote.data[k].line, q->wrote.data[k].with, tok, 1)) continue;
				if (q->wrote.data[k].line <= nlines) flags[q->wrote.data[k].line] |= 2;
				wrote = 1;
			}
			shcl_free(own->then); own->then = NULL;
			if (!kept) migrate_unload(own);
		}
		if (!own->doc) (void)migrate_load(own, sb_S(&joined));
		const shcl_doc *d = own->doc;
		size_t *stack = (size_t *)arena_alloc(sc, (d->nodes.len + 1) * sizeof *stack);
		ShclPairAt *lists = (ShclPairAt *)arena_alloc(sc, (d->nodes.len + 1) * sizeof *lists);
		size_t top = 0;
		stack[top++] = ROOT;
		int again = 0;
		while (top) {
			const ShclNode *p = &d->nodes.data[stack[--top]];
			size_t nl = 0;
			for (size_t j = 0; j < p->children.len; j++) {
				size_t c = p->children.data[j];
				stack[top++] = c;
				const ShclNode *nd = &d->nodes.data[c];
				if (is_list_of_one(nd)) { lists[nl].parent = 0; lists[nl].name = nd->name; lists[nl].text = nd->value.els[0].text; nl++; }
			}
			if (!nl) continue;
			/* Sorted, since a walk of them for each scalar is quadratic (2026122212024618). */
			qsort(lists, nl, sizeof *lists, pair_at_cmp);
			for (size_t j = 0; j < p->children.len; j++) {
				const ShclNode *nd = &d->nodes.data[p->children.data[j]];
				if (nd->value.kind != V_CELL || nd->line == 0 || nd->line > n) continue;
				ShclPairAt at; at.parent = 0; at.name = nd->name; at.text = nd->value.els[0].text;
				if (!bsearch(&at, lists, nl, sizeof *lists, pair_at_cmp)) continue;
				/* A selector line made the instance, and the value on it is a child's. */
				int own_line = 1, last = pass == SHCL_FOLD_PASSES;
				for (size_t q = 0; q < nd->children.len && own_line; q++) own_line = d->nodes.data[nd->children.data[q]].line != nd->line;
				if (own_line && !write_folded(a, lines, n, nd->line, emit_array(a, nd->value.els, 1), tok, !last)) continue;
				int written = own_line && !last;
				if (nd->line <= nlines) flags[nd->line] |= written ? 2 : 8;
				if (written) wrote = 1; else held = 1;
				if (own_line) again = 1;
			}
		}
		if (again && pass >= SHCL_FOLD_PLAIN && pass < SHCL_FOLD_PASSES) { own->then = own->doc; own->doc = NULL; }
		else migrate_unload(own);
		if (!again) break;
	}
	if (!wrote && !held) return 0;
	joined.len = 0;
	for (size_t k = 0; k < n; k++) {
		if (k) sb_putc(a, &joined, '\n');
		sb_putS(a, &joined, lines[k]);
	}
	*out = sb_S(&joined);
	return 1;
}

/* Which file this is cannot always be read off the text: `p: a,b` is an array
   under 2.x and one string under these rules, and a raw block can open where
   only one rule set sees it, so rewriting a 3.0 file changes what it says. So
   the version line decides. A file that names this format comes back
   untouched; one that names an older format, or a caller passing from_v2, gets
   every rewrite. Anything else leaves those pieces alone where these rules
   read the line cleanly, counted in st->ambiguous for the caller to refuse
   over. A rewritten file is stamped with the version line, so the second run
   has an answer the first one did not; stamp 0 leaves it off. An older Format
   line becomes that line where it is; a file with none gets it at the end.
   beta takes a file naming this format as 2.x too, which only shcl_upgrade
   asks for, once the caller has said so. */
static ShclStr migrate(ShclMigrateOwn *own, ShclStr text, ShclMigrating *st, int *current, int stamp, int beta) { // NOLINT(bugprone-easily-swappable-parameters): migrate_text's flags, passed straight on
	ShclArena *a = &own->a, *sc = &own->sc;
	ShclStr whole = text, bom = s_empty();
	if (text.n >= 3 && (unsigned char)text.p[0] == 0xEF && (unsigned char)text.p[1] == 0xBB && (unsigned char)text.p[2] == 0xBF) {
		bom = s_slice(text, 0, 3);
		text = s_slice(text, 3, text.n);
	}
	ShclStamp named = format_line_read(a, sc, text);
	int64_t version = named.status == SHCL_GOOD ? named.value : -1;
	/* A newer stamp leaves the file alone whatever the step, as upgrade_into's early return does, so a pin's from can't rewrite it either (2026120414400080). */
	if (names_newer(named) || (st->rules != SHCL_LEX_PIN && (version > SHCL_FORMAT_MAJOR || (version == SHCL_FORMAT_MAJOR && !beta)))) { *current = 1; return whole; }
	if (version >= 0) st->from_v2 = 1;
	/* Per line: these rules refuse it (1), it put a 2.x comma list in
	   brackets (2), or the old rules and these read a raw block apart after
	   it (4). */
	size_t nlines = 1;
	for (size_t i = 0; i < text.n; i++) nlines += text.p[i] == '\n';
	unsigned char *flags = (unsigned char *)arena_alloc(a, nlines + 1);
	memset(flags, 0, nlines + 1);
	own->flags = flags; own->nlines = nlines;
	int bracketed = 0;
	/* Where a file that does not say it is 2.x might be a 3.0 one, the lines
	   these rules already refuse are safe to rewrite. */
	if (!st->from_v2) {
		const ShclVecDiag *dv = migrate_load(own, text);
		for (size_t k = 0; k < dv->len; k++)
			if (dv->data[k].sev == SHCL_SEV_ERROR && dv->data[k].line <= nlines) flags[dv->data[k].line] |= 1;
		migrate_unload(own);
	}
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	int changed = 0;
	ShclSB out = {0};
	sb_reserve(a, &out, whole.n + 96);
	sb_putS(a, &out, bom);
	int fence_on = 0; unsigned char fence_ch = 0; size_t fence_len = 0;
	/* The output as the parser will read it, for where its raw blocks are. */
	ShclRawLines now;
	raw_lines_init(&now, SHCL_LEX_CURRENT);
	int split = 0;
	size_t start = 0, lineno = 0;
	/* A raw body's lines as the format read them, from its opening line on. */
	ShclStr *raw_body = NULL;
	size_t raw_n = 0, raw_at = 0;
	for (size_t i = 0; i <= text.n; i++) {
		if (i < text.n && text.p[i] != '\n') continue;
		ShclStr line = s_slice(text, start, i);
		if (lineno++ > 0) sb_putc(a, &out, '\n');
		size_t out_start = out.len;
		int raw_then = fence_on;
		size_t bn = line.n;
		while (bn > 0 && line.p[bn - 1] == '\r') bn--;
		ShclStr body = s_slice(line, 0, bn), cr = s_slice(line, bn, line.n);
		if (fence_on) {
			/* Only where the current rules read the same block. */
			ShclStr run = s_empty();
			int closed_then = st->v2 != SHCL_V2_EITHER && now.fence_on && now.fence_ch == fence_ch && now.fence_len == fence_len
				&& v2_fence_close(body, fence_ch, fence_len, &run);
			ShclStr then; then.p = NULL; then.n = 0;
			if (raw_at < raw_n) then = raw_body[raw_at++];
			if (is_fence_close(body, fence_ch, fence_len)) {
				fence_on = 0;
				sb_putS(a, &out, line);
			} else if (closed_then) {
				/* A close only 1.0 to 2.0 read goes without the blanks that
				   hid it now. */
				fence_on = 0;
				sb_putS(a, &out, leading_ws(body));
				sb_putS(a, &out, run);
				sb_putS(a, &out, cr);
				changed = 1;
			} else if (then.p) {
				sb_putS(a, &out, then);
				sb_putS(a, &out, cr);
				changed = 1;
			} else {
				sb_putS(a, &out, line);
			}
		} else {
			arena_reset(sc);
			ShclStr indent = leading_ws(body);
			ShclStr rest_full = s_slice(body, indent.n, body.n);
			ShclStr rest = trim_wsp_end(rest_full);
			// lost counts lines, and one line can lose several values.
			size_t lost_before = st->lost;
			st->bracketed = 0;
			st->either_way = 0;
			st->refused_now = (flags[lineno] & 1) != 0;
			size_t ambiguous_before = st->ambiguous;
			ShclStr migrated = migrate_line(a, sc, rest, &tok, &fence_on, &fence_ch, &fence_len, st);
			if (st->lost > lost_before) st->lost = lost_before + 1;
			if (st->ambiguous > ambiguous_before) flags[lineno] |= 16;
			if (st->bracketed) { flags[lineno] |= 2; bracketed = 1; }
			if (!s_eq(migrated, rest)) changed = 1;
			sb_putS(a, &out, indent);
			sb_putS(a, &out, migrated);
			sb_putS(a, &out, s_slice(rest_full, rest.n, rest_full.n));
			sb_putS(a, &out, cr);
		}
		/* Lines one rule set reads as a raw body and the other as fields are
		   one more thing that reads two ways, counted once per run of them. */
		ShclStr written; written.p = out.data + out_start; written.n = out.len - out_start;
		ShclStr ignored = s_empty();
		int differs = (!raw_lines_step(a, sc, &now, written, &ignored)) != raw_then;
		if (differs && !split && !st->from_v2) { st->ambiguous++; flags[lineno > 1 ? lineno - 1 : 1] |= 16; }
		/* Known to be old, a line the old rules refused stays as typed, and
		   where that opens or closes a block they didn't, the lines after it
		   read as another value (2026112913584407). A 1.0 to 2.0 file found
		   by its mtime is known to be old here too (2026112919212852). */
		if (differs && (st->from_v2 || st->v2 != SHCL_V2_EITHER)) {
			st->lost++;
			if (!split) flags[lineno - 1] |= 4;
		}
		split = differs;
		/* Where the line opens a block under 3.0-a37 and not under the pins
		   before it, and nothing said which, it reads apart under one of them
		   whatever the current rules read. */
		if (st->either_way) {
			st->either_way = 0;
			st->lost++;
			flags[lineno] |= 4;
		}
		/* A body is written to read as it did only where the current rules
		   open the same block on the same line. */
		if (fence_on && !raw_then && now.fence_on && now.fence_ch == fence_ch && now.fence_len == fence_len) {
			raw_at = 0; raw_n = 0;
			raw_body = i < text.n ? v2_raw_body(a, s_slice(text, i + 1, text.n), fence_ch, fence_len, st->v2, &raw_n) : NULL;
			/* A file that may be 3.0 keeps the body as typed, and one 1.0 to
			   2.0 read otherwise reads two ways. */
			if (st->v2 == SHCL_V2_EITHER && !st->from_v2 && i < text.n
				&& v2_reads_body_otherwise(sc, s_slice(text, i + 1, text.n), fence_ch, fence_len)) {
				st->ambiguous++;
				flags[lineno] |= 16;
			}
		}
		start = i + 1;
	}
	/* A scalar written as an array to fold as it did is E028 too where it heads lines of its own. */
	ShclStr folded;
	if (st->from_v2 && v2_fold_scalars(own, sb_S(&out), &tok, flags, nlines, &folded)) {
		out.len = 0;
		sb_putS(a, &out, folded);
		/* It can put back what the line's own rewrite took off. */
		changed = !s_eq(folded, whole);
		bracketed = 1;
		/* A scalar the fold can't write was one instance with its list then and is 2 now, so its line is named and counted lost, and the upgrade writes nothing, since the fresh text can load clean (2026120111534761). */
		for (size_t k = 1; k <= nlines; k++)
			if (flags[k] & 8) { st->lost++; flags[k] |= 4; }
	} else if (!st->from_v2 && st->v2 != SHCL_V2_EITHER) {
		/* Found to be 1.0 to 2.0 with nothing that says so, a scalar beside a list of it that the rewrite made, as of a `*` list, was one instance then and is 2 now. The fold is left to a caller that names the format (2026112008173368), so the scalar's line is named and counted lost, and the upgrade writes nothing (2026112914012958). A pair the input already has was 2 then too, since those rules refused its `- ` line, so it stays. */
		unsigned char *now_at = (unsigned char *)arena_alloc(a, nlines + 1), *had_at = (unsigned char *)arena_alloc(a, nlines + 1);
		memset(now_at, 0, nlines + 1); memset(had_at, 0, nlines + 1);
		if (v2_fold_scalars(own, sb_S(&out), &tok, now_at, nlines, &folded)) {
			(void)v2_fold_scalars(own, text, &tok, had_at, nlines, &folded);
			for (size_t k = 1; k <= nlines; k++)
				if ((now_at[k] & 10) && !(had_at[k] & 10)) { st->lost++; flags[k] |= 4; }
		}
	}
	/* A field beside a `- ` item under one parent is E001 now and binds nothing, and so is one indented under the item, or reaching the items through an index, as `srv(0).tls` (2026120110525687). Every format before 3.0-9ef refused a `- ` line and read the fields beside it, and read the fields beside a `*` item, which the rewrite makes a `- ` one. So in a file known to be old, each such field line counts lost and is named, and the upgrade writes nothing, as with `from`, whose own check names them (2026113008502166). One that may be 3.0 counts only the lines the rewrite gave the E001. */
	unsigned char *beside = (unsigned char *)arena_alloc(a, nlines + 1);
	memset(beside, 0, nlines + 1);
	if (fields_beside_items(own, sb_S(&out), beside, nlines)) {
		unsigned char *had = (unsigned char *)arena_alloc(a, nlines + 1);
		memset(had, 0, nlines + 1);
		if (!st->from_v2 && st->v2 == SHCL_V2_EITHER) (void)fields_beside_items(own, text, had, nlines);
		for (size_t k = 1; k <= nlines; k++)
			if (beside[k] && !had[k]) {
				st->lost++;
				if (!st->told) flags[k] |= 4;
			}
	}
	/* An index line that counted 2 equal instances as 2, or a line between them, reads otherwise now, so it counts lost and is named, and the upgrade writes nothing (2026122212024657). The text can load clean. */
	memset(beside, 0, nlines + 1);
	if (folds_apart(own, sb_S(&out), beside, nlines)) {
		/* One that may be 3.0 counts only what the rewrite gave. */
		unsigned char *had = (unsigned char *)arena_alloc(a, nlines + 1);
		memset(had, 0, nlines + 1);
		if (!st->from_v2 && st->v2 == SHCL_V2_EITHER) (void)folds_apart(own, text, had, nlines);
		for (size_t k = 1; k <= nlines; k++)
			if (beside[k] && !had[k]) { st->lost++; flags[k] |= 4; }
	}
	/* 2.x let a comma list head lines of its own, and nothing spells that
	   now: in brackets it is E028, and as one string it reads as another
	   value. */
	if (bracketed) {
		const ShclVecDiag *dv = migrate_load(own, sb_S(&out));
		for (size_t k = 0; k < dv->len; k++)
			if (!strcmp(dv->data[k].code, "E028") && dv->data[k].line <= nlines && (flags[dv->data[k].line] & 2)) st->lost++;
		migrate_unload(own);
	}
	/* Stamping a file whose ambiguous pieces were left alone would claim a
	   migration that did not finish, and the next run would then skip it. A
	   document that never closes its raw block has nowhere to put the line
	   either, under either rule set: appended, it would be another line of the
	   block's content. The lines end the way most of the file's do. An older
	   Format line becomes this one where it is, so the file names one format. */
	st->unfinished = st->ambiguous > 0 || fence_on || now.fence_on;
	/* Told the file is 2.x, only a comma inside a pair is left for a look,
	   and the rest rewritten without a stamp would be rewritten again on the
	   next run. So nothing is. A load reads the rest converted. */
	if (st->keep_whole && st->from_v2 && st->ambiguous > 0) return whole;
	if (stamp && !st->unfinished) {
		const char *eol = majority_eol(text);
		ShclSB re;
		int add_format = !(version >= 0 && restamp(a, sc, sb_S(&out), named.line, &re));
		if (!add_format) out = re;
		if ((add_format || changed) && out.len && out.data[out.len - 1] != '\n') sb_puts(a, &out, eol);
		if (add_format) { sb_puts(a, &out, SHCL_FORMAT_LINE); sb_puts(a, &out, eol); }
		/* The note names 2.x, so a pin's rewrite goes without it. */
		if (changed && st->rules != SHCL_LEX_PIN) { sb_puts(a, &out, SHCL_MIGRATED_LINE); sb_puts(a, &out, eol); }
	}
	return sb_S(&out);
}

/* The recovery path reads only the volatile own and outer, which nothing
   assigns, so -Wclobbered's guess at migrate's inlined locals is wrong here
   too. gcc 14 and 15 make it at -O1 with the sanitizers. */
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wclobbered"
#endif
/* Rewrite a document written under the 2.x rules so this parser reads the
   same tree. Each line is read with the 2.x tokenizer and rewritten only
   where the two rule sets disagree (value-syntax.md, Migration). A piece is
   written another way only where these rules would read it as other text
   than 2.x did: a backslash pair 2.x resolved, such as `\\` or `\t`, a real
   `◉`, a quote, tab or bracket in bare text, an open quote, which is quoted
   whole. A comma list goes in brackets, a `*` item becomes
   `- `, a bare name not led by a letter is quoted, and a selector goes from
   brackets to parens, its body quoted where these rules would refuse it bare.
   The name:[disc] selector sugar loses its colon, and on a last segment
   becomes `name: disc`, with `disc` written the way the formatter writes a
   value.
   Everything else - comments, blank lines, raw bodies, layout, a line 2.x
   could not read - comes through as written. One shape has no spelling here
   at all: a fence label holding a `#`, which 2.x ran to the end of the line
   and which now ends at the `#`. A quoted name with a backslash pair stays as
   written and counts in lost, since 1.2 read it as typed and 2.0 resolved it.
   A step out of 1.0, 1.1 or 2.0 writes a raw body to read as that format
   read it, with the indent its lines shared taken off, and migrate's own
   read counts one they read otherwise in ambiguous. A file taken as
   3.0-a37 or older, by from or its Format line, gets `[x]` for a scalar `x`
   beside a stacked list of `x` alone, since those were one instance then and
   a list isn't a scalar now.
   The output and the reused tokens live in `a`; the per-line temporaries go
   to `sc`, reset per line, so a large document costs its own size and not
   every line's scratch on top. An allocation failure goes to outer when it is
   not NULL, the recovery point of a call that holds memory of its own around
   this one, else to SHCL_OOM.
   step is the one the text's format starts with, and says which rules it was
   written by: a pin's, for a file found to be in one of those formats,
   whatever its Format line says, or 2.x's. SAME doesn't come here. split_at,
   when not NULL, gets a malloc'd list the caller frees of each line after
   which the old rules and these read a raw block apart, in a file known to be
   old, where the lines that follow count as lost, and in a 1.0 to 2.0 file nothing named old, each scalar the rewrite gives a list of it alone, which then counts as lost, and split_n its length. */
static shcl_migration migrate_text(const char *text, size_t len, int from_v2, int stamp, int beta, ShclStep step, int keep_whole, size_t **split_at, size_t *split_n, size_t **ambiguous_at, size_t *ambiguous_n, jmp_buf *outer) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order; each caller is a named wrapper
	SHCL_VOLATILE_OWNER_BEGIN
	ShclMigrateOwn *volatile own = (ShclMigrateOwn *)calloc(1, sizeof *own);
	if (!own) arena_panic(outer);
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		/* An allocation failed below. Drop what the two arenas hold - about two
		   megabytes on a large file - then hand the failure on: the allocation
		   still failed, so the hook gets its say with nothing left behind. */
		ShclMigrateOwn *bad = own;
		shcl_free(bad->doc); shcl_free(bad->then); arena_free(&bad->a); arena_free(&bad->sc); free(bad);
		arena_panic(outer);
	}
	arena_guard(&own->a, &panic); arena_guard(&own->sc, &panic);
	ShclStr in; in.p = text ? text : ""; in.n = len;
	ShclMigrating st; memset(&st, 0, sizeof st);
	int pinned = step.kind == SHCL_STEP_PIN;
	st.rules = pinned ? SHCL_LEX_PIN : SHCL_LEX_V2;
	st.pin = pinned ? step.pin : SHCL_PIN_FROM_A37;
	st.v2 = step.kind == SHCL_STEP_V2 ? step.v2 : SHCL_V2_EITHER;
	st.from_v2 = from_v2 || pinned;
	st.keep_whole = keep_whole;
	st.told = from_v2;
	shcl_migration m; memset(&m, 0, sizeof m);
	ShclStr r = migrate(own, in, &st, &m.current, stamp, beta);
	m.ambiguous = st.ambiguous; m.lost = st.lost; m.unfinished = st.unfinished; m.len = r.n;
	m.text = (char *)malloc(r.n + 1);
	if (!m.text) {
		ShclMigrateOwn *bad = own;
		arena_free(&bad->a); arena_free(&bad->sc); free(bad);
		arena_panic(outer);
	}
	memcpy(m.text, r.p, r.n); m.text[r.n] = 0;
	size_t nsplit = 0;
	for (size_t k = 1; split_at && own->flags && k <= own->nlines; k++) nsplit += (own->flags[k] & 4) != 0;
	if (nsplit) {
		size_t *at = (size_t *)malloc(nsplit * sizeof *at);
		if (!at) {
			ShclMigrateOwn *bad = own;
			free(m.text); arena_free(&bad->a); arena_free(&bad->sc); free(bad);
			arena_panic(outer);
		}
		size_t u = 0;
		for (size_t k = 1; k <= own->nlines; k++)
			if (own->flags[k] & 4) at[u++] = k;
		*split_at = at; *split_n = nsplit;
	}
	/* Each piece counted in ambiguous, by its line: for a raw body or a run of lines read apart, the line that opens it. */
	size_t napart = 0;
	for (size_t k = 1; ambiguous_at && own->flags && k <= own->nlines; k++) napart += (own->flags[k] & 16) != 0;
	if (napart) {
		size_t *at = (size_t *)malloc(napart * sizeof *at);
		if (!at) {
			ShclMigrateOwn *bad = own;
			free(m.text); arena_free(&bad->a); arena_free(&bad->sc); free(bad);
			arena_panic(outer);
		}
		size_t u = 0;
		for (size_t k = 1; k <= own->nlines; k++)
			if (own->flags[k] & 16) at[u++] = k;
		*ambiguous_at = at; *ambiguous_n = napart;
	}
	/* The recovery point is this frame's; the arenas go with it, so nothing is
	   left holding a jmp_buf that has gone out of scope. */
	ShclMigrateOwn *done = own;
	arena_free(&done->a); arena_free(&done->sc); free(done);
	return m;
}
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic pop
#endif

/* restamp() for shcl_upgrade, on the line its own read of the text finds: a
   malloc'd copy with its length in *out_len, or NULL when the text names no
   older format or the new line would not read as the stamp. With whole, a
   line naming this major but not this format whole, as beta1's `Format 3`
   or a pin, is rewritten too. An allocation failure goes to outer. */
static char *restamp_text(const char *text, size_t len, size_t *out_len, int whole, jmp_buf *outer) {
	SHCL_VOLATILE_OWNER_BEGIN
	ShclMigrateOwn *volatile own = (ShclMigrateOwn *)calloc(1, sizeof *own);
	if (!own) arena_panic(outer);
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		ShclMigrateOwn *bad = own;
		arena_free(&bad->a); arena_free(&bad->sc); free(bad);
		arena_panic(outer);
	}
	arena_guard(&own->a, &panic); arena_guard(&own->sc, &panic);
	ShclStr in; in.p = text ? text : ""; in.n = len;
	ShclStr body = in;
	if (in.n >= 3 && (unsigned char)in.p[0] == 0xEF && (unsigned char)in.p[1] == 0xBB && (unsigned char)in.p[2] == 0xBF) body = s_slice(in, 3, in.n);
	ShclStamp named = format_line_read(&own->a, &own->sc, body);
	ShclSB re;
	char *r = NULL;
	int older = whole ? !names_this(named) && !names_newer(named) : named.value < SHCL_FORMAT_MAJOR;
	if (named.status == SHCL_GOOD && older && restamp(&own->a, &own->sc, in, named.line, &re)) {
		ShclStr t = sb_S(&re);
		r = (char *)malloc(t.n + 1);
		if (!r) longjmp(panic, 1);
		memcpy(r, t.p, t.n); r[t.n] = 0;
		*out_len = t.n;
	}
	ShclMigrateOwn *done = own;
	arena_free(&done->a); arena_free(&done->sc); free(done);
	return r;
}

/* The text as it is, current, in a malloc'd copy the caller frees. */
static shcl_migration migration_as_is(const char *text, size_t len) {
	shcl_migration m; memset(&m, 0, sizeof m);
	m.current = 1; m.len = len;
	m.text = (char *)malloc(len + 1);
	if (!m.text) arena_panic(NULL);
	if (len) memcpy(m.text, text, len);
	m.text[len] = 0;
	return m;
}

static ShclStep s_first_rewrite(const char *format);
static ShclStep s_step_of(const char *text, size_t len, const char *from, const char *format);
static int from_format(const char *text, size_t len, const int64_t *mtime, const char *from, const char **format);

/* shcl_migrate's reading of from, as shcl_upgrade's with no mtime, into the
   step the rewrite takes. */
static shcl_migration migrate_from(const char *text, size_t len, const char *from, int stamp) {
	if (!text) { text = ""; len = 0; }
	if (from && !shcl_known_format(from)) {
		shcl_migration m = migration_as_is(text, len);
		m.current = 0; m.unfinished = 1; m.bad_from = 1;
		return m;
	}
	const char *format = NULL;
	int told = from_format(text, len, NULL, from, &format);
	ShclStep step = {SHCL_STEP_V2, SHCL_PIN_FROM_30D, SHCL_V2_EITHER};
	if (told) {
		step = s_step_of(text, len, from, format);
		if (step.kind == SHCL_STEP_SAME) return migration_as_is(text, len);
	}
	if (step.kind == SHCL_STEP_PIN && names_this(stamp_of(text, len))) return migration_as_is(text, len);
	return migrate_text(text, len, told, stamp, 0, step, 1, NULL, NULL, NULL, NULL, NULL);
}

shcl_migration shcl_migrate(const char *text, size_t len, const char *from) {
	return migrate_from(text, len, from, 1);
}

shcl_migration shcl_migrate_unstamped(const char *text, size_t len, const char *from) {
	return migrate_from(text, len, from, 0);
}

static size_t swap_banner(shcl_doc *d, int on, int v2);
static int size_cmp(const void *pa, const void *pb);

/* What shcl_upgrade holds while it works, off the frame for the same reason
   as ShclMigrateOwn. */
typedef struct { shcl_doc *before, *fresh, *made; char *migrated, *stamped, *text; size_t *left, *apart, apart_n; } ShclUpgradeOwn;

static void keep_source_in(shcl_doc *k, ShclStr t);
static ShclStr emit_canonical(shcl_doc *d);
static ShclStr canonical_stamped(shcl_doc *d);
static int keep_text(shcl_doc *d, ShclStr *out);
static int keep_text_stamped(shcl_doc *d, ShclStr *out);

/* The fresh file's text, saved the way `set` saves, so each line of the
   input is on the same line here, blank ones included (2026102620591101).
   Where the lines can't be kept, or keeping them keeps an error the canonical
   form repairs, such as a missing colon, it is the canonical form. Without the
   info block, whose Format line names this format, both get the stamp a save
   writes. Both live in the document's arena. */
static shcl_str upgrade_text(shcl_doc *fresh, int banner, jmp_buf *panic) {
	shcl_str canonical = s_dup(&fresh->reads, banner ? emit_canonical(fresh) : canonical_stamped(fresh));
	ShclStr t;
	int kept = banner ? keep_text(fresh, &t) : keep_text_stamped(fresh, &t);
	shcl_str lines = s_dup(&fresh->reads, t);
	if (!kept) return canonical;
	shcl_doc *d = shcl_parse(lines.p, lines.n);
	if (!d) longjmp(*panic, 1);
	size_t n = shcl_error_count(d);
	shcl_free(d);
	d = shcl_parse(canonical.p, canonical.n);
	if (!d) longjmp(*panic, 1);
	int better = n <= shcl_error_count(d);
	shcl_free(d);
	return better ? lines : canonical;
}

/* Defined beside shcl_format_days. */
static ShclStep s_first_rewrite(const char *format);
/* Defined beside shcl_find_format. */
static int from_format(const char *text, size_t len, const int64_t *mtime, const char *from, const char **format);

/* The lines with an error on them, in order, each once, into *out (malloc'd).
   Returns how many. */
static size_t error_lines(const shcl_doc *d, size_t **out, jmp_buf *panic) {
	size_t nd = shcl_diag_count(d), n = 0;
	size_t *lines = (size_t *)malloc((nd ? nd : 1) * sizeof *lines);
	if (!lines) longjmp(*panic, 1);
	*out = lines;
	for (size_t i = 0; i < nd; i++)
		if (shcl_diag_severity(d, i) == SHCL_SEV_ERROR) lines[n++] = shcl_diag_line(d, i);
	if (n) qsort(lines, n, sizeof *lines, size_cmp);
	size_t u = 0;
	for (size_t i = 0; i < n; i++)
		if (!u || lines[i] != lines[u - 1]) lines[u++] = lines[i];
	return u;
}

/* In a file found to be 3.0-9ef, the field lines d gives E001, which bind nothing now, in order, each once, into *out (malloc'd). Returns how many. 3.0-9ef kept each such field, with one E001 for its parent, as `srv(0).tls: on` after a `- ` item, and its step changes no text, so they count lost and the upgrade names them (2026120118015517). */
static size_t kept_by_9ef(const char *format, const shcl_doc *d, size_t **out, jmp_buf *panic) {
	*out = NULL;
	if (!format || strcmp(format, "3.0-9ef") != 0) return 0;
	size_t nd = shcl_diag_count(d), n = 0;
	size_t *lines = (size_t *)malloc((nd ? nd : 1) * sizeof *lines);
	if (!lines) arena_panic(panic);
	*out = lines;
	for (size_t i = 0; i < nd; i++)
		if (strcmp(shcl_diag_code(d, i), "E001") == 0) lines[n++] = shcl_diag_line(d, i);
	if (n) qsort(lines, n, sizeof *lines, size_cmp);
	size_t u = 0;
	for (size_t i = 0; i < n; i++)
		if (!u || lines[i] != lines[u - 1]) lines[u++] = lines[i];
	return u;
}

static void upgrade_into(ShclUpgradeOwn *own, jmp_buf *panic, const char *text, size_t len, const int64_t *mtime, const char *from, int banner, shcl_upgraded *up) { // NOLINT(bugprone-easily-swappable-parameters): shcl_upgrade_dated's order, as in the Rust twin
	if (!text) { text = ""; len = 0; }
	/* Read here rather than before the setjmp, where -Wclobbered guesses
	   they could be lost. */
	ShclStamp named = stamp_of(text, len);
	int newer = names_newer(named);
	int64_t version = named.status == SHCL_GOOD ? named.value : -1;
	up->current = 1;
	up->format = version < 0 ? 2 : (uint32_t)version;
	shcl_str keep; keep.p = text; keep.n = len;
	int restamped = 0;
	/* The load's step table, in its upgrade form, so a format whose run is
	   all SAME has nothing to do. beta1's `Format 3` names only a major, so
	   shcl_find_format reads it as the load does, with the mtime and the
	   tells. */
	ShclStep step = {SHCL_STEP_SAME, SHCL_PIN_FROM_30D, SHCL_V2_EITHER};
	int told = 0;
	if (from && !shcl_known_format(from)) {
		up->current = 0;
		up->bad_from = 1;
	} else if (!newer) {
		const char *format = NULL;
		told = from_format(text, len, mtime, from, &format);
		if (!told) format = shcl_find_format(text, len, mtime);
		step = s_step_of(text, len, from, format);
		if (step.kind == SHCL_STEP_SAME && format && strcmp(format, "3.0-9ef") == 0) {
			own->before = shcl_parse(text, len);
			if (!own->before) longjmp(*panic, 1);
			free(own->left);
			size_t n = kept_by_9ef(format, own->before, &own->left, panic);
			if (n) { up->current = 0; up->errors_left = own->left; up->errors_left_n = n; own->left = NULL; }
		}
	}
	if (step.kind != SHCL_STEP_SAME) {
		int pinned = step.kind == SHCL_STEP_PIN;
		own->before = shcl_parse(text, len);
		if (!own->before) longjmp(*panic, 1);
		int clean = shcl_error_count(own->before) == 0;
		shcl_migration m; memset(&m, 0, sizeof m);
		size_t nsplit = 0;
		/* A beta of 3.0 wrote this format's line too, so only the caller can
		   say a 2.x build wrote the file. One that loads clean is what an
		   upgrade leaves, so a second run over its output leaves it alone. A
		   file found to be from 3.0-1f8 to 3.0-a37 can load clean and still
		   read otherwise, as `"x\ty"` does, so it is made over as the load
		   makes it over. One stamped this format whole is what a told
		   upgrade writes, so a second run over it with the same from leaves
		   it alone. */
		if (clean && !pinned && !told) {
			/* But a line 1.0 to 2.0 refused, which opens a raw block now and
			   opened none then, still turns the lines after it into a body.
			   The line is named, as with from (2026112919212852). */
			m = migrate_text(text, len, 0, 0, 1, step, 0, &own->left, &nsplit, NULL, NULL, panic);
			own->migrated = m.text;
			if (nsplit) up->current = 0;
		} else if (!clean || ((pinned || (told && version != SHCL_FORMAT_MAJOR)) && !(told && names_this(named)))) {
			m = migrate_text(text, len, told, 0, 1, step, 0, &own->left, &nsplit, &own->apart, &own->apart_n, panic);
			own->migrated = m.text;
			/* A 2.x file can load clean and still read differently now, as
			   `a,b` does. One migrate leaves as it was has nothing to do, but an
			   older Format line, which would keep the load's H007 hint, becomes
			   this one. One it left for a look isn't done. */
			if (!clean || m.ambiguous || nsplit || m.len != len || (len && memcmp(m.text, text, len) != 0)) {
				up->current = 0;
				up->ambiguous = m.ambiguous;
			} else if (version >= 0) {
				size_t n = 0;
				char *re = restamp_text(text, len, &n, 0, panic);
				if (re) {
					/* The same text as the input, so the copy can go. */
					free(own->migrated);
					own->migrated = re;
					restamped = 1;
					up->current = 0;
					keep.p = re; keep.n = n;
				}
			}
		}
		/* A line the old rules refused, kept as typed, where these rules open
		   or close a raw block on it and those didn't, or the other way, turns
		   the lines after it into another value. Nothing is written, with or
		   without from, clean or not, and the line is named, since a canonical
		   form that closes the block can still load clean (2026112913584407). */
		if (!up->current && !up->ambiguous && !restamped && nsplit) {
			up->errors_left = own->left; up->errors_left_n = nsplit; own->left = NULL;
		} else if (!up->current && !up->ambiguous && !restamped) {
			own->fresh = shcl_parse(m.text, m.len);
			if (!own->fresh) longjmp(*panic, 1);
			doc_guard(own->fresh, panic);
			up->lost = m.lost + shcl_lost_count(own->fresh);
			/* migrate keeps every line where it was, so these are the input's. */
			size_t nleft = error_lines(own->fresh, &own->left, panic);
			ShclStr src; src.p = m.text; src.n = m.len;
			keep_source_in(own->fresh, src);
			/* Only 2.x's block is in `#` comments. */
			swap_banner(own->fresh, banner, !pinned);
			keep = upgrade_text(own->fresh, banner, panic);
			/* The block names this format, but a beta1 `Format 3` line above
			   it is the one read, and would send the next run to
			   shcl_find_format again, so it names this format too, as the
			   stamp a save without the block writes. */
			size_t ns = 0;
			own->stamped = restamp_text(keep.p, keep.n, &ns, 1, panic);
			if (own->stamped) { keep.p = own->stamped; keep.n = ns; }
			/* With from it goes only when that leaves it loading clean, or
			   the next run with it would read the result by the old rules
			   again (2026101515372401). Without, a line in error stays as
			   typed, as on load. */
			if (told) {
				own->made = shcl_parse(keep.p, keep.n);
				if (!own->made) longjmp(*panic, 1);
				if (shcl_error_count(own->made)) {
					/* Empty only if a clean text formats to one with an error,
					   and then the fresh text's own lines are better than none. */
					if (!nleft) { free(own->left); own->left = NULL; nleft = error_lines(own->made, &own->left, panic); }
					up->lost = 0;
					keep.p = text; keep.n = len;
					up->errors_left = own->left; up->errors_left_n = nleft; own->left = NULL;
				}
			}
		}
	}
	own->text = (char *)malloc(keep.n + 1);
	if (!own->text) longjmp(*panic, 1);
	if (keep.n) memcpy(own->text, keep.p, keep.n);
	own->text[keep.n] = 0;
	up->text = own->text; up->len = keep.n;
	own->text = NULL;
	if (!up->current) { up->diagnostics = own->before; own->before = NULL; }
}

shcl_upgraded shcl_upgrade(const char *text, size_t len, const char *from, int banner) {
	return shcl_upgrade_dated(text, len, NULL, from, banner);
}

static shcl_upgraded s_upgrade_at(const char *text, size_t len, const int64_t *mtime, const char *from, int banner, size_t **apart, size_t *apart_n);

shcl_upgraded shcl_upgrade_dated(const char *text, size_t len, const int64_t *mtime, const char *from, int banner) {
	return s_upgrade_at(text, len, mtime, from, banner, NULL, NULL);
}

/* shcl_upgrade_dated, and *apart gets the malloc'd line of each piece its ambiguous counts, *apart_n their number, NULL and 0 when that is 0. */
static shcl_upgraded s_upgrade_at(const char *text, size_t len, const int64_t *mtime, const char *from, int banner, size_t **apart, size_t *apart_n) { // NOLINT(bugprone-easily-swappable-parameters): shcl_upgrade_dated's order
	shcl_upgraded up; memset(&up, 0, sizeof up);
	SHCL_VOLATILE_OWNER_BEGIN
	ShclUpgradeOwn *volatile own = (ShclUpgradeOwn *)calloc(1, sizeof *own);
	if (!own) { SHCL_OOM(); abort(); }
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		ShclUpgradeOwn *bad = own;
		shcl_free(bad->before); shcl_free(bad->fresh); shcl_free(bad->made); free(bad->migrated); free(bad->stamped); free(bad->text); free(bad->left); free(bad->apart); free(bad);
		SHCL_OOM();
		abort();
	}
	upgrade_into(own, &panic, text, len, mtime, from, banner, &up);
	ShclUpgradeOwn *done = own;
	if (apart && up.ambiguous) { *apart = done->apart; *apart_n = done->apart_n; done->apart = NULL; }
	shcl_free(done->before); shcl_free(done->fresh); shcl_free(done->made); free(done->migrated); free(done->stamped); free(done->left); free(done->apart); free(done);
	return up;
}

void shcl_upgraded_free(shcl_upgraded *up) {
	if (!up) return;
	free(up->text); shcl_free(up->diagnostics); free(up->backup); free(up->errors_left);
	memset(up, 0, sizeof *up);
}

/* A pin's step on a file stamped this format whole that loads clean, which the upgrade with the same from leaves as it is, since a told upgrade writes such a file, so the load reads it as it is too (2026120321351036). */
static int s_told_and_left(const char *text, size_t len, int told, ShclStep step) {
	if (!told || step.kind != SHCL_STEP_PIN || !names_this(stamp_of(text, len))) return 0;
	shcl_doc *d = shcl_parse(text, len);
	if (!d) arena_panic(NULL);
	int clean = shcl_error_count(d) == 0;
	shcl_free(d);
	return clean;
}

/* The text, written in format, as the current format reads it, one step per
   format in order, in memory. NULL, a newer format's, comes back as it is.
   told says a caller named the format, so every rewrite is made. from is the
   caller's, for s_step_of. The text is malloc'd, and the caller frees it. */
static shcl_migration s_convert(const char *text, size_t len, const char *from, const char *format, int told) {
	ShclStep step = s_step_of(text, len, from, format);
	if (s_told_and_left(text, len, told, step)) return migration_as_is(text, len);
	if (step.kind != SHCL_STEP_SAME) return migrate_text(text, len, told, 0, 0, step, 0, NULL, NULL, NULL, NULL, NULL);
	shcl_migration m = migration_as_is(text, len);
	if (format && strcmp(format, "3.0-9ef") == 0) {
		shcl_doc *d = shcl_parse(text, len);
		if (!d) arena_panic(NULL);
		size_t *lines = NULL;
		m.lost = kept_by_9ef(format, d, &lines, NULL);
		free(lines);
		shcl_free(d);
	}
	return m;
}

/* The next line of *rest, its line end off, into *line; 0 when there is none. */
static int s_next_line(ShclStr *rest, int *more, ShclStr *line) {
	if (!*more) return 0;
	const char *nl = rest->n ? (const char *)memchr(rest->p, '\n', rest->n) : NULL;
	line->p = rest->p;
	line->n = nl ? (size_t)(nl - rest->p) : rest->n;
	if (nl) { rest->p = nl + 1; rest->n -= line->n + 1; } else *more = 0;
	while (line->n && line->p[line->n - 1] == '\r') line->n--;
	return 1;
}
/* s_first_line_apart, and with all, every such line in order into the malloc'd *out, *out_n their number. */
static size_t s_lines_apart(const char *a, size_t an, const char *b, size_t bn, int all, size_t **out, size_t *out_n) { // NOLINT(bugprone-easily-swappable-parameters): 2 texts, each with its length
	if (an >= 3 && memcmp(a, "\xEF\xBB\xBF", 3) == 0) { a += 3; an -= 3; }
	if (bn >= 3 && memcmp(b, "\xEF\xBB\xBF", 3) == 0) { b += 3; bn -= 3; }
	size_t sa = stamp_of(a, an).line, sb = stamp_of(b, bn).line;
	ShclStr x = {a, an}, y = {b, bn}, lx = {a, 0}, ly = {b, 0};
	int x_more = 1, y_more = 1;
	size_t found = 0;
	for (size_t n = 1;; n++) {
		int hx = s_next_line(&x, &x_more, &lx), hy = s_next_line(&y, &y_more, &ly);
		if (!hx && !hy) return found;
		int differ;
		if (hx && hy) {
			differ = !s_eq(lx, ly) && !(n == sa && n == sb);
		} else {
			ShclStr l = hx ? lx : ly;
			differ = l.n && n != (hx ? sa : sb);
		}
		if (!differ) continue;
		if (!found) found = n;
		if (!all) return found;
		size_t *grown = (size_t *)realloc(*out, (*out_n + 1) * sizeof **out);
		if (!grown) { SHCL_OOM(); abort(); }
		*out = grown;
		(*out)[(*out_n)++] = n;
	}
}
/* The first line, counted from 1, where 2 texts with the same lines in the
   same places differ, line ends aside, or 0. The Format line or stamp
   stamp_of finds in each is skipped, since a save rewrites it anyway. Any
   other line that looks like one, as in a raw body, is a value no save
   rewrites, so it counts (2026120415341996). */
static size_t s_first_line_apart(const char *a, size_t an, const char *b, size_t bn) {
	return s_lines_apart(a, an, b, bn, 0, NULL, NULL);
}

int64_t shcl_format_version(const char *text, size_t len) {
	shcl_read_i64 r = shcl_read_format_version(text, len);
	return r.status == SHCL_GOOD ? r.value : -1;
}

shcl_read_i64 shcl_read_format_version(const char *text, size_t len) {
	return stamp_read(text, len, NULL);
}

/* shcl_read_format_version, with *newer, when given, set as names_newer
   says. */
static shcl_read_i64 stamp_read(const char *text, size_t len, int *newer) {
	ShclStamp st = stamp_of(text, len);
	if (newer) *newer = names_newer(st);
	shcl_read_i64 r; r.value = st.status == SHCL_GOOD ? st.value : 0; r.status = st.status;
	return r;
}

/* What the Format line or stamp in text says, as format_line_read() reads it
   with the BOM off. Its digits point into text. */
static ShclStamp stamp_of(const char *text, size_t len) {
	SHCL_VOLATILE_OWNER_BEGIN
	ShclMigrateOwn *volatile own = (ShclMigrateOwn *)calloc(1, sizeof *own);
	if (!own) { SHCL_OOM(); abort(); }
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		ShclMigrateOwn *bad = own;
		arena_free(&bad->a); arena_free(&bad->sc); free(bad);
		SHCL_OOM();
		abort();
	}
	arena_guard(&own->a, &panic); arena_guard(&own->sc, &panic);
	ShclStr in; in.p = text ? text : ""; in.n = len;
	if (in.n >= 3 && (unsigned char)in.p[0] == 0xEF && (unsigned char)in.p[1] == 0xBB && (unsigned char)in.p[2] == 0xBF) in = s_slice(in, 3, in.n);
	ShclStamp st = format_line_read(&own->a, &own->sc, in);
	ShclMigrateOwn *done = own;
	arena_free(&done->a); arena_free(&done->sc); free(done);
	return st;
}

/* Each format in shcl_format_names, oldest first, with the day it was first
   written, in days since 1970-01-01 UTC: a release's publish date, or a pin's
   commit date. */
static const struct { const char *name; int64_t day; } shcl_format_days[11] = {
	{"1.0", 20649},     /* 2026-07-15 */
	{"1.1", 20669},     /* 2026-08-04 */
	{"2.0", 20691},     /* 2026-08-26 */
	{"3.0-1f8", 20720}, /* 2026-09-24 */
	{"3.0-30d", 20721}, /* 2026-09-25 */
	{"3.0-b10", 20727}, /* 2026-10-01 */
	{"3.0-f8e", 20729}, /* 2026-10-03 */
	{"3.0-a37", 20730}, /* 2026-10-04 */
	{"3.0-9ef", 20740}, /* 2026-10-14 */
	{"3.0-a65", 20751}, /* 2026-10-25 */
	{"3.0", 20762},     /* 2026-11-05 */
};

/* The step out of each format of shcl_format_days but the current one, in the
   same order. */
static const ShclStep shcl_format_steps[sizeof shcl_format_days / sizeof shcl_format_days[0] - 1] = {
	{SHCL_STEP_V2, SHCL_PIN_FROM_30D, SHCL_V2_FROM_10},  /* 1.0, read as 1.1 but where a fold was late */
	{SHCL_STEP_V2, SHCL_PIN_FROM_30D, SHCL_V2_FROM_11},  /* 1.1 */
	{SHCL_STEP_V2, SHCL_PIN_FROM_30D, SHCL_V2_FROM_20},  /* 2.0 */
	{SHCL_STEP_PIN, SHCL_PIN_FROM_30D, SHCL_V2_EITHER},  /* 3.0-1f8, read as 3.0-30d but where a line has an error */
	{SHCL_STEP_PIN, SHCL_PIN_FROM_30D, SHCL_V2_EITHER},  /* 3.0-30d */
	{SHCL_STEP_PIN, SHCL_PIN_FROM_B10, SHCL_V2_EITHER},  /* 3.0-b10 */
	{SHCL_STEP_PIN, SHCL_PIN_FROM_F8E, SHCL_V2_EITHER},  /* 3.0-f8e */
	{SHCL_STEP_PIN, SHCL_PIN_FROM_A37, SHCL_V2_EITHER},  /* 3.0-a37 */
	{SHCL_STEP_SAME, SHCL_PIN_FROM_30D, SHCL_V2_EITHER}, /* 3.0-9ef, which refused an apostrophe inside a bare word */
	{SHCL_STEP_SAME, SHCL_PIN_FROM_30D, SHCL_V2_EITHER}, /* 3.0-a65 */
};

/* The first step of the run from format to the current one that changes
   anything, or one of kind SAME when every step from there is SAME, as from
   the current format, or for NULL, a newer format's. */
static ShclStep s_first_rewrite(const char *format) {
	size_t steps = sizeof shcl_format_steps / sizeof shcl_format_steps[0], at = steps;
	for (size_t k = 0; format && k < steps; k++) {
		if (strcmp(shcl_format_days[k].name, format) == 0) { at = k; break; }
	}
	for (; at < steps; at++) {
		if (shcl_format_steps[at].kind != SHCL_STEP_SAME) return shcl_format_steps[at];
	}
	ShclStep none = {SHCL_STEP_SAME, SHCL_PIN_FROM_30D, SHCL_V2_EITHER};
	return none;
}

static uint32_t named_formats(ShclStr name);

/* s_first_rewrite for the format from or the text's stamp and the mtime gave.
   A file found to be 3.0-a37 may be from an older pin, since the mtime doesn't
   rule those out and no text tells them apart, so its step is 3.0-a37's only
   where from, else the stamp, names that format alone. */
static ShclStep s_step_of(const char *text, size_t len, const char *from, const char *format) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order, and from is a caller's name where format is the one found
	ShclStep step = s_first_rewrite(format);
	if (step.kind != SHCL_STEP_PIN || step.pin != SHCL_PIN_FROM_A37) return step;
	uint32_t named = 0;
	if (from) {
		ShclStr f; f.p = from; f.n = strlen(from);
		named = named_formats(f);
	} else {
		ShclStamp st = stamp_of(text, len);
		if (st.status == SHCL_GOOD) named = named_formats(st.digits);
	}
	size_t days = sizeof shcl_format_days / sizeof shcl_format_days[0];
	for (size_t k = 0; k < days; k++) {
		if (strcmp(shcl_format_days[k].name, "3.0-a37") == 0 && named == (uint32_t)1 << k) return step;
	}
	step.pin = SHCL_PIN_FROM_F8E_OR_A37;
	return step;
}

/* The runs of shcl_format_days the design doc's Tells table counts each tell
   against, by their first and last format. A footer's run is the formats
   whose `init` wrote it, and it counts against the rest. A spelling 2 formats
   both read clean, such as an escape, isn't a tell here. */
static const char *const shcl_tell_runs[8][2] = {
	/* Refused from the format 3 value syntax on: a comma list, `*` items, a
	   bracket selector, a bare name led by a digit, a quote, a tab, a CR, a
	   bracket or a loose colon in a bare value, an open backtick, a quoted
	   value with a backslash pair the older formats read as an escape. */
	{"3.0-9ef", "3.0"},
	/* A bracketed value, which binds nothing. */
	{"3.0-1f8", "3.0-a37"},
	/* `-` items and a paren selector. */
	{"1.0", "3.0-a37"},
	/* An apostrophe inside a bare word. */
	{"3.0-9ef", "3.0-9ef"},
	/* The footers, by their Syntax line. */
	{"1.1", "2.0"},
	{"3.0-1f8", "3.0-1f8"},
	{"3.0-30d", "3.0"},
	/* A value a quote opens and closes with text between 2 runs, such as
	   `"x" "y"`, which 1.0 to 2.0 read whole. */
	{"3.0-1f8", "3.0"},
};

enum { TELL_REFUSED_NOW, TELL_BRACKETS, TELL_NEW_SPELLING, TELL_APOSTROPHE, TELL_FOOTER_2, TELL_FOOTER_1F8, TELL_FOOTER_3, TELL_QUOTE_RUNS };

/* The Syntax line of each footer, and the tell it is. */
static const struct { const char *head, *tag; int tell; } shcl_tell_footers[3] = {
	{"#    Syntax   ", "", TELL_FOOTER_2},
	{"##    Syntax   ", "/v3.0.0/", TELL_FOOTER_1F8},
	{"##    Syntax   ", "/v3.0.0-beta1/", TELL_FOOTER_3},
};

/* A tell's run as bits of shcl_format_days. */
static uint32_t tell_run(int tell) {
	size_t count = sizeof shcl_format_days / sizeof shcl_format_days[0], a = 0, b = 0;
	for (size_t k = 0; k < count; k++) {
		if (strcmp(shcl_format_days[k].name, shcl_tell_runs[tell][0]) == 0) a = k;
		if (strcmp(shcl_format_days[k].name, shcl_tell_runs[tell][1]) == 0) b = k;
	}
	return ((((uint32_t)1) << (b + 1)) - 1) & ~((((uint32_t)1) << a) - 1);
}

/* The errors these rules give a line, as bits, for line_tells. */
enum { TELL_ERR_ANY = 1, TELL_ERR_E013 = 2, TELL_ERR_E014 = 4, TELL_ERR_E025 = 8, TELL_ERR_E026 = 16, TELL_ERR_E029 = 32, TELL_ERR_E017 = 64 };

/* A field value the format 3 value syntax refuses and every format before it
   read clean as text: a bare value with a quote, a tab, a bracket or a loose
   colon inside it (E025), or one a backtick opens and doesn't close (E017). A
   quote or an apostrophe that opens a value and never closes is E017 in every
   format, so it isn't one. A bracketed value or a selector in the line is
   refused by the older formats too. */
static int value_told(ShclArena *ta, ShclStr rest, unsigned errs, const ShclTokens *tok) {
	if (tok->has_array) return 0;
	for (size_t k = 0; k < tok->nseg; k++) {
		if (tok->segments[k].has_selector) return 0;
	}
	for (size_t e = 0; e < tok->nelem; e++) {
		const shcl_piece *p = &tok->elements[e];
		ShclStr why;
		if (p->quote == SHCL_QUOTE_NONE && (errs & TELL_ERR_E025) && bare_trouble(ta, s_slice(rest, p->start, p->end), BARE_VALUE, &why)) return 1;
		if (p->quote == SHCL_QUOTE_OPEN && (errs & TELL_ERR_E017) && p->start < rest.n && rest.p[p->start] == '`') return 1;
	}
	return 0;
}

static int any_open(const ShclTokens *tok) {
	for (size_t e = 0; e < tok->nelem; e++) {
		if (tok->elements[e].quote == SHCL_QUOTE_OPEN) return 1;
	}
	return 0;
}

/* The formats that refuse a value from `from` the format 3 value syntax
   refuses with E017, where 1.0 to 2.0 close every quote in it. A piece a quote
   opens and the same quote ends, with text between 2 quoted runs, such as
   `"x" "y"` or `'x' 'y'`, is refused by the pins from 3.0-1f8 to 3.0-a37 too,
   which keep the text as typed. 1.0 to 2.0 read it whole, without its outer
   quotes. A backslash pair the pins and 1.0 to 2.0 read as an escape, such as
   `"t\"wo"`, is read clean by every format to 3.0-a37, and only 3.0-9ef on
   refuse it. A piece the 2.x rules leave open was refused by 1.0 to 2.0 as
   well, so it isn't one. Leaves tok holding the 2.x reading. */
static uint32_t quote_tells(ShclArena *ta, ShclStr rest, size_t from, ShclTokens *tok) {
	lex_value(ta, rest, from, SHCL_LEX_PIN, tok);
	int pins_open = any_open(tok);
	lex_value(ta, rest, from, SHCL_LEX_V2, tok);
	if (any_open(tok)) return 0;
	return tell_run(pins_open ? TELL_QUOTE_RUNS : TELL_REFUSED_NOW);
}

/* The formats a line's tells count against, as bits of shcl_format_days.
   errs are the errors these rules give the line. What these rules refuse is
   told by its code, and what they read clean by its tokens. A line these rules
   refuse for another reason has no tell, since the other formats refuse it
   too. */
static uint32_t line_tells(ShclArena *ta, ShclStr rest, unsigned errs, ShclTokens *tok) {
	if (rest.p[0] == '*') {
		if (!(errs & TELL_ERR_E013)) return 0;
		return tell_run(TELL_REFUSED_NOW) | quote_tells(ta, rest, 1, tok);
	}
	if (is_item(rest)) return errs ? 0 : tell_run(TELL_NEW_SPELLING);
	tokenize(ta, rest, ':', 0, SHCL_RULES_CURRENT, tok);
	int led_by_digit = tok->has_misspelled && tok->misspelled < rest.n && rest.p[tok->misspelled] >= '0' && rest.p[tok->misspelled] <= '9';
	uint32_t run = 0;
	if ((errs & (TELL_ERR_E026 | TELL_ERR_E029)) || ((errs & TELL_ERR_E025) && memchr(rest.p, '\r', rest.n)) || ((errs & TELL_ERR_E014) && led_by_digit) || value_told(ta, rest, errs, tok))
		run |= tell_run(TELL_REFUSED_NOW);
	if (errs) {
		int plain = !tok->has_fault && !tok->has_array;
		for (size_t k = 0; k < tok->nseg; k++) {
			if (tok->segments[k].has_selector) plain = 0;
		}
		if (plain && (errs & TELL_ERR_E017) && tok->has_sep) run |= quote_tells(ta, rest, tok->sep + 1, tok);
		return run;
	}
	if (tok->has_array) run |= tell_run(TELL_BRACKETS);
	for (size_t k = 0; k < tok->nseg; k++) {
		if (tok->segments[k].has_selector) { run |= tell_run(TELL_NEW_SPELLING); break; }
	}
	for (size_t e = 0; e < tok->nelem; e++) {
		const shcl_piece *p = &tok->elements[e];
		if (p->quote != SHCL_QUOTE_NONE) continue;
		int found = 0;
		for (size_t k = p->start + 1; k + 1 < p->end; k++) {
			if (rest.p[k] == '\'' && !is_wsp((unsigned char)rest.p[k - 1]) && !is_wsp((unsigned char)rest.p[k + 1])) { found = 1; break; }
		}
		if (found) { run |= tell_run(TELL_APOSTROPHE); break; }
	}
	return run;
}

/* The one format of left that reads the text most legally, as the last 2
   steps of the design doc's Finding a file's format give it. Each counts the
   lines with a tell it refuses or reads as binding nothing, plus each footer
   its `init` didn't write. The lowest count wins, and a tie goes to the
   newest, so a format the tells take off loses to any they leave. */
static uint32_t most_legal(ShclStr in, uint32_t left_in) {
	/* The pick reads it after the setjmp, so it's held in memory rather than
	   in a register gcc thinks a longjmp could clobber. */
	const volatile uint32_t left = left_in;
	SHCL_VOLATILE_OWNER_BEGIN
	ShclMigrateOwn *volatile own = (ShclMigrateOwn *)calloc(1, sizeof *own);
	if (!own) { SHCL_OOM(); abort(); }
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		ShclMigrateOwn *bad = own;
		if (bad->doc) shcl_free(bad->doc);
		arena_free(&bad->a); arena_free(&bad->sc); free(bad);
		SHCL_OOM();
		abort();
	}
	arena_guard(&own->a, &panic); arena_guard(&own->sc, &panic);
	if (in.n >= 3 && (unsigned char)in.p[0] == 0xEF && (unsigned char)in.p[1] == 0xBB && (unsigned char)in.p[2] == 0xBF) in = s_slice(in, 3, in.n);
	size_t nlines = 1;
	for (size_t i = 0; i < in.n; i++) nlines += in.p[i] == '\n';
	unsigned char *errs = (unsigned char *)arena_alloc(&own->a, nlines + 1);
	memset(errs, 0, nlines + 1);
	const ShclVecDiag *diags = migrate_load(own, in);
	for (size_t k = 0; k < diags->len; k++) {
		const ShclDiag *dg = &diags->data[k];
		if (dg->sev != SHCL_SEV_ERROR || dg->line < 1 || dg->line > nlines) continue;
		unsigned bit = TELL_ERR_ANY;
		if (strcmp(dg->code, "E013") == 0) bit |= TELL_ERR_E013;
		else if (strcmp(dg->code, "E014") == 0) bit |= TELL_ERR_E014;
		else if (strcmp(dg->code, "E025") == 0) bit |= TELL_ERR_E025;
		else if (strcmp(dg->code, "E026") == 0) bit |= TELL_ERR_E026;
		else if (strcmp(dg->code, "E029") == 0) bit |= TELL_ERR_E029;
		else if (strcmp(dg->code, "E017") == 0) bit |= TELL_ERR_E017;
		errs[dg->line] |= (unsigned char)bit;
	}
	migrate_unload(own);
	size_t count = sizeof shcl_format_days / sizeof shcl_format_days[0];
	size_t against[sizeof shcl_format_days / sizeof shcl_format_days[0]] = {0};
	uint32_t footers = 0;
	ShclRawLines lines;
	raw_lines_init(&lines, SHCL_LEX_CURRENT);
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	size_t start = 0, ln = 0;
	for (size_t i = 0; i <= in.n; i++) {
		if (i < in.n && in.p[i] != '\n') continue;
		ShclStr raw = s_slice(in, start, i);
		start = i + 1;
		ln++;
		ShclStr rest = s_empty();
		if (!raw_lines_step(&own->a, &own->sc, &lines, raw, &rest) || rest.n == 0) continue;
		if (rest.p[0] == '#') {
			for (size_t f = 0; f < 3; f++) {
				if (s_starts(rest, shcl_tell_footers[f].head) && s_has(rest, s_lit(shcl_tell_footers[f].tag))) footers |= (uint32_t)1 << shcl_tell_footers[f].tell;
			}
			continue;
		}
		uint32_t run = line_tells(&own->a, rest, errs[ln], &tok);
		for (size_t f = 0; f < count; f++) against[f] += (run >> f) & 1;
	}
	static const int footer_tells[3] = {TELL_FOOTER_2, TELL_FOOTER_1F8, TELL_FOOTER_3};
	for (size_t t = 0; t < 3; t++) {
		if (!((footers >> footer_tells[t]) & 1)) continue;
		uint32_t wrote = tell_run(footer_tells[t]);
		for (size_t f = 0; f < count; f++) against[f] += ((wrote >> f) & 1) ^ 1;
	}
	ShclMigrateOwn *done = own;
	arena_free(&done->a); arena_free(&done->sc); free(done);
	size_t best = count;
	for (size_t f = 0; f < count; f++) {
		if (((left >> f) & 1) && (best == count || against[f] <= against[best])) best = f;
	}
	return best == count ? left : (uint32_t)1 << best;
}

static uint32_t named_formats(ShclStr name);
static const char *pick_format(const char *text, size_t len, const int64_t *mtime, uint32_t by_stamp);

const char *shcl_find_format(const char *text, size_t len, const int64_t *mtime) {
	ShclStamp st = stamp_of(text, len);
	if (names_newer(st)) return NULL;
	return pick_format(text, len, mtime, st.status == SHCL_GOOD ? named_formats(st.digits) : 0);
}

/* The formats of shcl_format_days a stamp or from naming name leaves, as bits: the one a whole format's or a pin's name gives, or every format of a major named alone, as beta1's `3`. 0 for any other name, such as `1.2`. */
static uint32_t named_formats(ShclStr name) {
	size_t count = sizeof shcl_format_days / sizeof shcl_format_days[0];
	for (size_t k = 0; k < SHCL_FORMAT_NAME_COUNT; k++) {
		if (!s_eq(name, s_lit(shcl_format_names[k][0]))) continue;
		for (size_t i = 0; i < count; i++)
			if (strcmp(shcl_format_days[i].name, shcl_format_names[k][1]) == 0) return (uint32_t)1 << i;
		break;
	}
	if (name.n == 0) return 0;
	for (size_t i = 0; i < name.n; i++)
		if (name.p[i] < '0' || name.p[i] > '9') return 0;
	int64_t minor, fminor;
	int64_t major = stamp_format(name, &minor);
	uint32_t left = 0;
	for (size_t k = 0; k < count; k++) {
		int64_t fmajor = stamp_format(s_lit(shcl_format_days[k].name), &fminor);
		if (major >= 0 && fmajor == major) left |= (uint32_t)1 << k;
	}
	return left;
}

int shcl_known_format(const char *name) {
	if (!name) return 0;
	for (size_t i = 0; i < SHCL_FORMAT_NAME_COUNT; i++) {
		const char *n = shcl_format_names[i][0];
		size_t major = strcspn(n, ".");
		if (!strcmp(n, name) || (strlen(name) == major && !strncmp(n, name, major))) return 1;
	}
	return 0;
}

/* What a caller's from names, read as a stamp naming it would be, in place
   of the text's own stamp: 0 when there's no from, or it names no format
   shcl knows, so the text's stamp and the scan decide. A caller checks
   shcl_known_format first. Else 1, with the
   format in *format, NULL for a newer format than this reader's, which leaves
   nothing to do. A major alone, such as `1`, leaves its formats to the mtime
   and the tells. */
static int from_format(const char *text, size_t len, const int64_t *mtime, const char *from, const char **format) {
	if (!from) return 0;
	ShclStr name = s_lit(from);
	int64_t minor;
	int64_t major = stamp_format(name, &minor);
	if (major > SHCL_FORMAT_MAJOR || (major == SHCL_FORMAT_MAJOR && minor > SHCL_FORMAT_MINOR)) { *format = NULL; return 1; }
	uint32_t left = named_formats(name);
	if (!left) return 0;
	*format = pick_format(text, len, mtime, left);
	return 1;
}

/* shcl_find_format's last 3 steps over the formats by_stamp leaves, every
   one when it's 0. */
/* The formats of shcl_format_days the stamp's by_stamp and mtime leave, as
   bits, before the tells: the first 2 of shcl_find_format's steps. */
static uint32_t dated_formats(const int64_t *mtime, uint32_t by_stamp) {
	size_t count = sizeof shcl_format_days / sizeof shcl_format_days[0];
	uint32_t left = ((uint32_t)1 << count) - 1;
	if (by_stamp) left = by_stamp;
	if (mtime) {
		uint32_t by_mtime = 0;
		for (size_t k = 0; k < count; k++) {
			if (*mtime >= (shcl_format_days[k].day - 1) * 86400) by_mtime |= (uint32_t)1 << k;
		}
		if (left & by_mtime) left &= by_mtime;
	}
	return left;
}

static const char *pick_format(const char *text, size_t len, const int64_t *mtime, uint32_t by_stamp) {
	size_t count = sizeof shcl_format_days / sizeof shcl_format_days[0];
	uint32_t left = dated_formats(mtime, by_stamp);
	if (left & (left - 1)) {
		ShclStr in; in.p = text ? text : ""; in.n = len;
		left = most_legal(in, left);
	}
	size_t newest = 0;
	for (size_t k = 0; k < count; k++) if (left & ((uint32_t)1 << k)) newest = k;
	return shcl_format_days[newest].name;
}

size_t shcl_unconverted_line(const char *text, size_t len, const int64_t *mtime) {
	if (!text) { text = ""; len = 0; }
	/* The tells alone don't make a file older: one typed today with a slip is
	   this format's. */
	ShclStamp st = stamp_of(text, len);
	size_t count = sizeof shcl_format_days / sizeof shcl_format_days[0];
	if (names_newer(st) || dated_formats(mtime, st.status == SHCL_GOOD ? named_formats(st.digits) : 0) >> (count - 1)) return 0;
	shcl_upgraded up = shcl_upgrade_dated(text, len, mtime, NULL, 0);
	size_t at = 0;
	int ambiguous = up.ambiguous != 0;
	if (up.current || up.bad_from) {
		shcl_upgraded_free(&up);
		return 0;
	}
	if (up.errors_left_n) at = up.errors_left[0];
	shcl_upgraded_free(&up);
	if (at) return at;
	const char *format = shcl_find_format(text, len, mtime);
	shcl_migration m = s_convert(text, len, NULL, format, 0);
	if (!m.text) { SHCL_OOM(); abort(); }
	at = s_first_line_apart(text, len, m.text, m.len);
	free(m.text);
	if (at || !ambiguous) return at;
	m = s_convert(text, len, format, format, 1);
	if (!m.text) { SHCL_OOM(); abort(); }
	at = s_first_line_apart(text, len, m.text, m.len);
	free(m.text);
	return at ? at : 1;
}

size_t shcl_old_format_line(shcl_doc *d) {
	if (d->read_text && !d->older) d->older = shcl_unconverted_line(d->read_text, d->read_len, d->has_mtime ? &d->read_mtime : NULL) + 1;
	return d->read_text && d->older > 1 ? d->older - 1 : d->layer_old;
}

/* shcl_old_format_line for a merge's layer, which it only reads, so the answer isn't kept on it. */
static size_t s_layer_old_line(const shcl_doc *over) {
	size_t own = !over->read_text ? 0 : over->older ? over->older - 1 : shcl_unconverted_line(over->read_text, over->read_len, over->has_mtime ? &over->read_mtime : NULL);
	return own ? own : over->layer_old;
}

/* The Schema line's reference: SHCL_GOOD with it in *out, SHCL_EMPTY for a
   Schema line with nothing after the word, else SHCL_NOT_FOUND. *line_no
   gets the line it is on, 0 with none. The line is new in this format, so
   the blocks are the parser's. */
static shcl_status schema_line_ref(ShclArena *ta, ShclArena *sc, ShclStr text, ShclStr *out, size_t *line_no) {
	size_t headn = sizeof(SHCL_SCHEMA_LINE_HEAD) - 1, start = 0, ln = 0;
	ShclStr word = trim_wsp_end(s_lit(SHCL_SCHEMA_LINE_HEAD));
	*line_no = 0;
	if (!s_has(text, word)) return SHCL_NOT_FOUND;
	size_t empty = 0;
	ShclRawLines lines;
	raw_lines_init(&lines, SHCL_LEX_CURRENT);
	for (size_t i = 0; i <= text.n; i++) {
		if (i < text.n && text.p[i] != '\n') continue;
		ShclStr raw = s_slice(text, start, i);
		start = i + 1;
		ln++;
		ShclStr rest = s_empty();
		if (!raw_lines_step(ta, sc, &lines, raw, &rest)) continue;
		if (s_eq(rest, word)) { if (!empty) empty = ln; continue; }
		if (rest.n >= headn && memcmp(rest.p, SHCL_SCHEMA_LINE_HEAD, headn) == 0) {
			ShclStr r = s_trim_wsp(s_slice(rest, headn, rest.n));
			if (r.n) { *out = r; *line_no = ln; return SHCL_GOOD; }
		}
	}
	*line_no = empty;
	return empty ? SHCL_EMPTY : SHCL_NOT_FOUND;
}

/* The recovery path reads only the volatile carrier, so -Wclobbered's guess
   about the walk inlined below is wrong here the way it is for do_parse. */
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wclobbered"
#endif
const char *shcl_schema_ref(const char *text, size_t len, size_t *ref_len) {
	shcl_read_str r = shcl_read_schema_ref(text, len);
	if (ref_len) *ref_len = r.status == SHCL_GOOD ? r.value.n : 0;
	return r.status == SHCL_GOOD ? r.value.p : NULL;
}

/* shcl_read_schema_ref, with the line it is on in *line_no. */
static shcl_read_str s_read_schema_ref_at(const char *text, size_t len, size_t *line_no) {
	SHCL_VOLATILE_OWNER_BEGIN
	ShclMigrateOwn *volatile own = (ShclMigrateOwn *)calloc(1, sizeof *own);
	if (!own) { SHCL_OOM(); abort(); }
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		ShclMigrateOwn *bad = own;
		arena_free(&bad->a); arena_free(&bad->sc); free(bad);
		SHCL_OOM();
		abort();
	}
	arena_guard(&own->a, &panic); arena_guard(&own->sc, &panic);
	ShclStr in; in.p = text ? text : ""; in.n = len;
	if (in.n >= 3 && (unsigned char)in.p[0] == 0xEF && (unsigned char)in.p[1] == 0xBB && (unsigned char)in.p[2] == 0xBF) in = s_slice(in, 3, in.n);
	ShclStr ref = s_empty();
	shcl_status st = schema_line_ref(&own->a, &own->sc, in, &ref, line_no);
	ShclMigrateOwn *done = own;
	arena_free(&done->a); arena_free(&done->sc); free(done);
	shcl_read_str r; r.value = ref; r.status = st;
	return r;
}

shcl_read_str shcl_read_schema_ref(const char *text, size_t len) {
	size_t line_no;
	return s_read_schema_ref_at(text, len, &line_no);
}
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic pop
#endif

// --- Path scanner (shared by file lines and accessor queries) ----------------

typedef enum { SEL_NONE, SEL_VALUE, SEL_INDEX, SEL_WILDCARD } ShclSelTag;
/* quoted: the selector text was quoted in the path. A quoted selector is
   scalar-only - it matches a single-element value whose logical string equals
   the text - so quoting distinguishes the scalar "a, b" from the two-element
   list a, b, the same way quoting escapes elsewhere. */
typedef struct { ShclSelTag tag; ShclStr value; uint64_t index; int quoted; } ShclSelector; // u64: width must not vary with target pointer size
typedef struct { ShclStr name; ShclStr name_src; ShclSelector sel; int star; } ShclSegment; // name_src: as authored (unfolded, escapes as written); star: bare `*` name wildcard; quoted "*" stays a literal name
// codeql[cpp/large-parameter] DEFINE_VEC's push takes its element by value, for every type
DEFINE_VEC(ShclVecSeg, ShclSegment)
typedef struct { int ok; ShclVecSeg segs; int has_value; ShclStr value_text; ShclStr err; } ShclPathScan; // value_text: after the separator colon, before any comment, trimmed

/* The spelling of an index selector - an optional `+`, then digits - whatever
   its size. The grammar says 1*DIGIT, with no upper bound. */
static int index_shape(ShclStr body) {
	size_t i = 0;
	if (i < body.n && body.p[i] == '+') i++;
	if (i >= body.n) return 0;
	for (; i < body.n; i++) if (!is_adigit((unsigned char)body.p[i])) return 0;
	return 1;
}
// usize parse: optional single leading '+', >=1 digit, no overflow.
static int parse_u64(ShclStr s, uint64_t *out) {
	size_t i = 0;
	if (i < s.n && s.p[i] == '+') i++;
	if (i >= s.n) return 0;
	uint64_t v = 0;
	for (; i < s.n; i++) {
		unsigned char c = (unsigned char)s.p[i];
		if (!is_adigit(c)) return 0;
		if (v > (UINT64_MAX - (c - '0')) / 10) return 0;
		v = v * 10 + (c - '0');
	}
	*out = v; return 1;
}

/* What a selector body means: `*` the wildcard, an index shape an index, a
   quoted body a value match, anything else a bare value match. */
static ShclSelector selector_of(ShclArena *a, const ShclPiece *p, ShclStr text) {
	ShclSelector sel; sel.tag = SEL_NONE; sel.value = s_empty(); sel.index = 0; sel.quoted = 0;
	ShclStr body = piece_text(a, p, text);
	uint64_t idx;
	if (piece_quoted(p->quote)) {
		// quotes force a value match, even numeric - and scalar-only
		sel.tag = SEL_VALUE; sel.value = body; sel.quoted = 1; return sel;
	}
	if (body.n == 1 && body.p[0] == '*') { sel.tag = SEL_WILDCARD; return sel; }
	if (parse_u64(body, &idx)) { sel.tag = SEL_INDEX; sel.index = idx; return sel; }
	if (index_shape(body)) {
		/* All digits but past u64: an index no instance can have, not a
		   value selector that would create one on a write. */
		sel.tag = SEL_INDEX; sel.index = UINT64_MAX; return sel;
	}
	sel.tag = SEL_VALUE; sel.value = body; return sel;
}

/* The path the tokens give. ok == 0 with err is the tokenizer's fault: input
   that is not a path at all, which the caller skips with a diagnostic. */
static ShclPathScan path_of(ShclArena *a, const ShclTokens *tok, ShclStr text) {
	ShclPathScan ps; ps.ok = 0; memset(&ps.segs, 0, sizeof ps.segs); ps.has_value = 0; ps.value_text = s_empty(); ps.err = s_empty();
	if (tok->has_fault) { ps.err = s_lit(tok->fault_why); return ps; }
	for (size_t i = 0; i < tok->nseg; i++) {
		const ShclSegTok *st = &tok->segments[i];
		ShclStr raw = s_slice(text, st->name.start, st->name.end);
		/* Names resolve escapes, the same rule values follow when they are
		   compared: two spellings of one name are one name. name_src keeps the
		   source spelling, which is what shcl_authored_name hands back.
		   A name with nothing to resolve and no upper case is already its own
		   resolved, folded spelling, so the source slice becomes the name and
		   nothing is allocated. That is nearly every name in a document, and
		   this runs once per segment per line. A bare name takes no escapes,
		   so only a quoted one resolves them. */
		ShclSegment seg;
		seg.name = name_plain(raw, st->name.quote) ? raw : fold_name(a, piece_quoted(st->name.quote) ? piece_text(a, &st->name, text) : raw);
		seg.name_src = raw; seg.star = st->star;
		if (st->has_selector) seg.sel = selector_of(a, &st->selector, text);
		else { seg.sel.tag = SEL_NONE; seg.sel.value = s_empty(); seg.sel.index = 0; seg.sel.quoted = 0; }
		ShclVecSeg_push(a, &ps.segs, seg);
	}
	ps.ok = 1; ps.has_value = tok->has_sep;
	if (tok->has_sep) ps.value_text = s_slice(text, tok->value_start, tok->value_end);
	return ps;
}

/* Why a lookup path with a selector in brackets is refused. */
#define BRACKET_LOOKUP "selector in brackets; write it in parens as name(value)"

/* Why a lookup path with a `#` outside quotes and selectors is refused. */
#define COMMENT_LOOKUP "a '#' opens a comment; quote a name that contains one"

/* Scan a lookup path `a . b (sel) . c`: the document-line spelling plus the
   bare `*` segment (the name wildcard - any child name), which document lines
   never take; only lookups (reads, the writer probe, schema paths) do.
   Whitespace around dots, colons and parens is insignificant. A path a file
   line could not hold is refused the same: a selector in brackets (E029), a
   bad escape, or a bare selector body with whitespace, a quote, a colon, a
   comma, a bracket, a paren or a leading `#` in it (E025). A `#` anywhere
   else opens a comment, as it does on a file line, where `a#b: 1` binds
   nothing; a path cut there would name the field above. */
static ShclPathScan scan_lookup(ShclArena *a, ShclStr input) {
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(a, input, ':', 1, SHCL_RULES_CURRENT, &tok);
	ShclFault f;
	if (tok.has_bracket_selector || (!tok.has_sep && tok.has_comment)) {
		ShclPathScan ps; ps.ok = 0; memset(&ps.segs, 0, sizeof ps.segs); ps.has_value = 0; ps.value_text = s_empty();
		ps.err = s_lit(tok.has_bracket_selector ? BRACKET_LOOKUP : COMMENT_LOOKUP);
		return ps;
	}
	if (path_fault(a, &tok, input, &f)) {
		ShclPathScan ps; ps.ok = 0; memset(&ps.segs, 0, sizeof ps.segs); ps.has_value = 0; ps.value_text = s_empty(); ps.err = f.msg;
		return ps;
	}
	return path_of(a, &tok, input);
}

// --- small integer/string helpers used below --------------------------------

static void sb_put_u64(ShclArena *a, ShclSB *s, uint64_t v) {
	char t[24]; int j = 0;
	if (v == 0) t[j++] = '0';
	while (v) { t[j++] = (char)('0' + (v % 10)); v /= 10; }
	char o[24]; for (int k = 0; k < j; k++) o[k] = t[j - 1 - k];
	// cppcheck-suppress uninitvar  ## j >= 1 always (v==0 writes '0'), so o[0..j-1] is filled
	sb_put(a, s, o, (size_t)j);
}

typedef struct { ShclStr indent; size_t node; } ShclStackEnt;
DEFINE_VEC(ShclVecStack, ShclStackEnt)
typedef struct { int present; size_t idx; shcl_status miss; } ShclSlot;
DEFINE_VEC(ShclVecSlot, ShclSlot)

// --- coercion ("intelligent but safe"; Loose re-admits a closed list) --------

static const uint32_t SHCL_CURRENCY[] = {
	'$', 0xA2, 0xA3, 0xA4, 0xA5, 0x20A9, 0x20AA, 0x20AB, 0x20AC, 0x20AD,
	0x20AE, 0x20B1, 0x20B2, 0x20B4, 0x20B9, 0x20BA, 0x20BC, 0x20BD, 0x20BE, 0x20BF,
};
/* The remainder after a leading currency symbol, with the space a person writes
   after one taken off, so `$ 1200` reads the same as `$1200` in both the int
   path and the float path's shape test. */
static ShclStr strip_currency(ShclStr t) {
	if (t.n == 0) return t;
	uint32_t c; size_t l = utf8_decode(t.p, t.n, 0, &c);
	for (size_t i = 0; i < sizeof(SHCL_CURRENCY) / sizeof(SHCL_CURRENCY[0]); i++)
		if (c == SHCL_CURRENCY[i]) return trim_start(s_slice(t, l, t.n));
	return t;
}

/* A thousands number the way Loose reads one in quotes (spec.md): a currency
   sign, a sign, 1 to 3 digits then groups of exactly 3 behind commas, a `.`
   and any digits, and a `%`, all optional but the digits and one comma. No
   blanks anywhere, so the writer can keep a bare one bare. With plain set,
   gives the number with the commas, the currency and the `%` off, in a, and
   whether the `%` was there. */
static int thousands_number(ShclArena *a, ShclStr t, ShclStr *plain, int *percent) {
	if (t.n == 0 || !memchr(t.p, ',', t.n)) return 0;
	uint32_t c; size_t l = utf8_decode(t.p, t.n, 0, &c);
	for (size_t i = 0; i < sizeof(SHCL_CURRENCY) / sizeof(SHCL_CURRENCY[0]); i++)
		if (c == SHCL_CURRENCY[i]) { t = s_slice(t, l, t.n); break; }
	int pct = t.n > 0 && t.p[t.n - 1] == '%';
	if (pct) t = s_slice(t, 0, t.n - 1);
	ShclStr body = t;
	if (body.n > 0 && (body.p[0] == '+' || body.p[0] == '-')) body = s_slice(body, 1, body.n);
	size_t i = 0, groups = 0;
	while (i < body.n && is_adigit((unsigned char)body.p[i])) i++;
	if (i == 0 || i > 3) return 0;
	while (i < body.n && body.p[i] == ',') {
		size_t j = i + 1;
		while (j < body.n && is_adigit((unsigned char)body.p[j])) j++;
		if (j - i - 1 != 3) return 0;
		groups++;
		i = j;
	}
	if (!groups) return 0;
	if (i < body.n) {
		/* A bare trailing `.` is fine, as on a plain number. */
		if (body.p[i] != '.') return 0;
		size_t j = i + 1;
		while (j < body.n && is_adigit((unsigned char)body.p[j])) j++;
		if (j != body.n) return 0;
	}
	if (plain) {
		ShclSB o = {0, 0, 0}; sb_reserve(a, &o, t.n);
		for (size_t k = 0; k < t.n; k++) if (t.p[k] != ',') sb_putc(a, &o, t.p[k]);
		*plain = sb_S(&o);
		*percent = pct;
	}
	return 1;
}

// [+/-]digits, fully consumed, no overflow.
static int parse_i64_s(ShclStr t, int64_t *out) {
	size_t i = 0; int neg = 0;
	if (i < t.n && (t.p[i] == '+' || t.p[i] == '-')) { neg = (t.p[i] == '-'); i++; }
	if (i >= t.n) return 0;
	uint64_t v = 0; uint64_t lim = neg ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
	for (; i < t.n; i++) {
		unsigned char c = (unsigned char)t.p[i];
		if (!is_adigit(c)) return 0;
		if (v > (lim - (c - '0')) / 10) return 0;
		v = v * 10 + (c - '0');
	}
	if (neg) *out = (v == (uint64_t)INT64_MAX + 1) ? INT64_MIN : -(int64_t)v;
	else *out = (int64_t)v;
	return 1;
}
// radix_digit: the value of an ASCII hex digit, or -1.
static int radix_digit(unsigned char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}
// radix_body: the digits after a `0x`, `0o` or `0b` prefix, either case, with
// their radix. A bare leading zero is BadType outside Loose, so `0o` is the
// one way to write an octal mode.
static int radix_body(ShclStr t, unsigned *radix, ShclStr *digits) {
	if (t.n < 3 || t.p[0] != '0') return 0;
	switch (t.p[1]) {
	case 'x': case 'X': *radix = 16; break;
	case 'o': case 'O': *radix = 8; break;
	case 'b': case 'B': *radix = 2; break;
	default: return 0;
	}
	*digits = s_slice(t, 2, t.n);
	for (size_t i = 0; i < digits->n; i++) {
		int d = radix_digit((unsigned char)digits->p[i]);
		if (d < 0 || (unsigned)d >= *radix) return 0;
	}
	return 1;
}
// The magnitude, as u64 (guarded against u64 overflow). The sign range-check is
// the caller's, so the negative i64_min magnitude (0x8000000000000000) reads.
static int parse_radix_u64(ShclStr h, unsigned radix, uint64_t *out) {
	uint64_t v = 0;
	for (size_t i = 0; i < h.n; i++) {
		uint64_t d = (uint64_t)radix_digit((unsigned char)h.p[i]);
		if (v > (UINT64_MAX - d) / radix) return 0;
		v = v * radix + d;
	}
	*out = v; return 1;
}
static void split_byte(ShclArena *a, ShclStr s, char sep, ShclVecS *out) {
	size_t start = 0;
	for (size_t i = 0; i <= s.n; i++)
		if (i == s.n || s.p[i] == sep) { ShclVecS_push(a, out, s_slice(s, start, i)); start = i + 1; }
}

static int parse_int_text(ShclArena *a, const ShclElement *e, shcl_strictness level, int64_t *out);
static int parse_float_text(ShclArena *a, const ShclElement *e, shcl_strictness level, double *out);
static int parse_int_text_wide(const ShclElement *e, double *out);

static int float_shape_ok(ShclStr t) {
	ShclStr body = t;
	if (body.n > 0 && (body.p[0] == '+' || body.p[0] == '-')) body = s_slice(body, 1, body.n);
	if (body.n == 0) return 0;
	ShclStr mant = body, exp = s_empty(); int has_exp = 0;
	for (size_t i = 0; i < body.n; i++)
		if (body.p[i] == 'e' || body.p[i] == 'E') { mant = s_slice(body, 0, i); exp = s_slice(body, i + 1, body.n); has_exp = 1; break; }
	if (has_exp) {
		ShclStr xb = exp;
		if (xb.n > 0 && (xb.p[0] == '+' || xb.p[0] == '-')) xb = s_slice(xb, 1, xb.n);
		if (xb.n == 0 || !all_adigit0(xb)) return 0;
	}
	ShclStr ip = mant, fp = s_empty(); int has_dot = 0;
	for (size_t i = 0; i < mant.n; i++)
		if (mant.p[i] == '.') { ip = s_slice(mant, 0, i); fp = s_slice(mant, i + 1, mant.n); has_dot = 1; break; }
	(void)has_dot;
	if (ip.n == 0 && fp.n == 0) return 0;
	return all_adigit0(ip) && all_adigit0(fp);
}
static int strtod_full(ShclArena *a, ShclStr t, double *out) {
	const char *dp = dec_point(); size_t dn = strlen(dp);
	char *buf = (char *)arena_alloc(a, t.n * dn + 1);
	size_t j = 0;
	for (size_t i = 0; i < t.n; i++) {
		if (t.p[i] == '.') { memcpy(buf + j, dp, dn); j += dn; }
		else buf[j++] = t.p[i];
	}
	buf[j] = '\0';
	char *end; double v = strtod(buf, &end);
	if (end != buf + j) return 0;
	/* A literal past the double range is an infinity, which no double holds
	   and no setter can write back: BadType, like a text that is not a number
	   at all. */
	if (!isfinite(v)) return 0;
	*out = v; return 1;
}
/* The number a Loose read sees, with the thousands commas, the currency and
   a `%` taken off, and whether the `%` was there. */
static ShclStr loose_number_text(ShclArena *a, const ShclElement *e, int *percent) {
	ShclStr t = s_trim(e->text), plain; int pct;
	*percent = 0;
	if (el_quoted(e) && thousands_number(a, t, &plain, &pct)) { *percent = pct; return plain; }
	t = strip_currency(t);
	if (t.n > 0 && t.p[t.n - 1] == '%') { *percent = 1; return trim_end(s_slice(t, 0, t.n - 1)); }
	return t;
}
static int64_t sat_add_i64(int64_t x, int64_t y) {
	if (y > 0 && x > INT64_MAX - y) return INT64_MAX;
	if (y < 0 && x < INT64_MIN - y) return INT64_MIN;
	return x + y;
}
/* A Loose decimal, in the shape float_shape_ok takes, as the integer it
   names, rounded half away from zero from its own digits. 0 past the i64
   range. */
static int round_decimal_text(ShclStr t, int percent, int64_t *out) {
	int neg = t.n > 0 && t.p[0] == '-';
	ShclStr body = t;
	if (body.n > 0 && (body.p[0] == '+' || body.p[0] == '-')) body = s_slice(body, 1, body.n);
	ShclStr mant = body, exp = s_empty();
	for (size_t i = 0; i < body.n; i++)
		if (body.p[i] == 'e' || body.p[i] == 'E') { mant = s_slice(body, 0, i); exp = s_slice(body, i + 1, body.n); break; }
	ShclStr whole = mant, frac = s_empty();
	for (size_t i = 0; i < mant.n; i++)
		if (mant.p[i] == '.') { whole = s_slice(mant, 0, i); frac = s_slice(mant, i + 1, mant.n); break; }
	/* The digits run on from the whole part into the fraction. */
	size_t nd = whole.n + frac.n, lead = 0;
	#define SHCL_DIG(i) ((i) < whole.n ? whole.p[(i)] : frac.p[(i) - whole.n])
	while (lead < nd && SHCL_DIG(lead) == '0') lead++;
	if (lead == nd) { *out = 0; return 1; }
	/* An exponent past i64 leaves 0 or a value out of range, whatever the digits. */
	int xneg = exp.n > 0 && exp.p[0] == '-';
	ShclStr xb = exp;
	if (xb.n > 0 && (xb.p[0] == '+' || xb.p[0] == '-')) xb = s_slice(xb, 1, xb.n);
	int64_t x = 0;
	for (size_t i = 0; i < xb.n; i++) {
		if (x > (INT64_MAX - 9) / 10) { x = INT64_MAX; break; }
		x = x * 10 + (xb.p[i] - '0');
	}
	if (xneg) x = x == INT64_MAX ? INT64_MIN : -x;
	/* How many of the digits come before the point. */
	int64_t k = sat_add_i64(sat_add_i64((int64_t)(nd - lead), x), -((int64_t)frac.n + (percent ? 2 : 0)));
	if (k > 19) return 0;
	uint64_t m = 0;
	for (int64_t i = 0; i < k; i++) {
		size_t at = lead + (size_t)i;
		m = m * 10 + (at < nd ? (uint64_t)(SHCL_DIG(at) - '0') : 0);
	}
	if (k >= 0 && lead + (size_t)k < nd && SHCL_DIG(lead + (size_t)k) >= '5') m++;
	#undef SHCL_DIG
	if (neg) {
		if (m == (uint64_t)INT64_MAX + 1) *out = INT64_MIN;
		else if (m <= (uint64_t)INT64_MAX) *out = -(int64_t)m;
		else return 0;
	} else {
		if (m <= (uint64_t)INT64_MAX) *out = (int64_t)m;
		else return 0;
	}
	return 1;
}
static int parse_float_text(ShclArena *a, const ShclElement *e, shcl_strictness level, double *out) {
	ShclStr t = s_trim(e->text); int percent = 0;
	if (level == SHCL_LOOSE) t = loose_number_text(a, e, &percent);
	double v;
	if (float_shape_ok(t)) {
		if (!strtod_full(a, t, &v)) return 0;
	} else {
		ShclElement el; el.text = t; el.mark = e->mark;
		int64_t iv;
		if (parse_int_text(a, &el, SHCL_STANDARD, &iv)) v = (double)iv;
		else if (!parse_int_text_wide(&el, &v)) return 0;
	}
	*out = percent ? v / 100.0 : v; return 1;
}
/* The integer spellings the plain float parse does not read - hex, octal and
   binary - past the i64 range, as a double: a float read is bounded by the
   double, not by the integer type. The number goes in digit by digit in the
   double, so every binding rounds the same way; the spellings mirror
   parse_int_text. */
static int parse_int_text_wide(const ShclElement *e, double *out) {
	ShclStr t = s_trim(e->text);
	int neg = 0; ShclStr body = t;
	if (t.n > 0 && t.p[0] == '-') { neg = 1; body = s_slice(t, 1, t.n); }
	else if (t.n > 0 && t.p[0] == '+') body = s_slice(t, 1, t.n);
	unsigned radix; ShclStr digits;
	if (!radix_body(body, &radix, &digits)) return 0;
	double v = 0.0;
	for (size_t i = 0; i < digits.n; i++)
		v = v * (double)radix + (double)radix_digit((unsigned char)digits.p[i]);
	if (!isfinite(v)) return 0;
	*out = neg ? -v : v; return 1;
}
static int parse_int_text(ShclArena *a, const ShclElement *e, shcl_strictness level, int64_t *out) {
	ShclStr t = s_trim(e->text);
	if (level == SHCL_LOOSE) {
		/* A whole thousands number goes in exact. One with a decimal part or
		   a `%` takes the Loose path below and rounds. */
		ShclStr plain; int pct;
		if (el_quoted(e) && thousands_number(a, t, &plain, &pct) && !pct && !memchr(plain.p, '.', plain.n))
			return parse_i64_s(plain, out);
		t = strip_currency(t);
	}
	ShclStr body = t;
	if (body.n > 0 && (body.p[0] == '+' || body.p[0] == '-')) body = s_slice(body, 1, body.n);
	if (body.n > 0 && all_adigit0(body)) {
		/* `0644` means octal to whoever wrote it, so it isn't read as 644
		   outside Loose. */
		if (level != SHCL_LOOSE && body.n > 1 && body.p[0] == '0') return 0;
		return parse_i64_s(t, out);
	}
	/* Hex, octal and binary. */
	int neg = 0; ShclStr prefixed = t;
	if (t.n > 0 && t.p[0] == '-') { neg = 1; prefixed = s_slice(t, 1, t.n); }
	else if (t.n > 0 && t.p[0] == '+') { prefixed = s_slice(t, 1, t.n); }
	unsigned radix; ShclStr digits;
	if (radix_body(prefixed, &radix, &digits)) {
		uint64_t m; if (!parse_radix_u64(digits, radix, &m)) return 0;
		if (neg) {
			if (m == (uint64_t)INT64_MAX + 1) *out = INT64_MIN;
			else if (m <= (uint64_t)INT64_MAX) *out = -(int64_t)m;
			else return 0;
		} else {
			if (m <= (uint64_t)INT64_MAX) *out = (int64_t)m;
			else return 0;
		}
		return 1;
	}
	if (level == SHCL_LOOSE) {
		/* A decimal rounds from its digits, since a double has already
		   rounded one past 2^53. */
		int pct; ShclStr num = loose_number_text(a, e, &pct);
		if (float_shape_ok(num)) return round_decimal_text(num, pct, out);
		double f;
		if (parse_float_text(a, e, level, &f)) {
			double r = round(f);
			/* INT64_MAX has no exact double, so the top bound is 2^63 itself,
			   exclusively; INT64_MIN is exact. */
			if (r >= -9223372036854775808.0 && r < 9223372036854775808.0) {
				*out = (int64_t)r;
				return 1;
			}
		}
	}
	return 0;
}
static int parse_bool_text(ShclArena *a, ShclStr t, shcl_strictness level, int *out) {
	ShclStr s = ascii_lower(a, s_trim(t));
	#define SHCL_EQ(z) (s.n == strlen(z) && memcmp(s.p, z, s.n) == 0)
	if (SHCL_EQ("true")) { *out = 1; return 1; }
	if (SHCL_EQ("false")) { *out = 0; return 1; }
	if (level == SHCL_STRICT) return 0;
	if (SHCL_EQ("yes") || SHCL_EQ("on") || SHCL_EQ("1")) { *out = 1; return 1; }
	if (SHCL_EQ("no") || SHCL_EQ("off") || SHCL_EQ("0")) { *out = 0; return 1; }
	if (level == SHCL_LOOSE) {
		if (SHCL_EQ("t") || SHCL_EQ("y") || SHCL_EQ("enable") || SHCL_EQ("enabled")) { *out = 1; return 1; }
		if (SHCL_EQ("f") || SHCL_EQ("n") || SHCL_EQ("disable") || SHCL_EQ("disabled")) { *out = 0; return 1; }
	}
	#undef SHCL_EQ
	return 0;
}

// --- date/time (closed whitelist; shape match, then calendar validation) -----

static uint32_t month_from_name(ShclArena *a, ShclStr s) {
	static const char *names[] = {
		"jan","feb","mar","apr","may","jun","jul","aug","sep","oct","nov","dec",
		"january","february","march","april","june","july","august","september",
		"october","november","december"
	};
	static const uint32_t vals[] = { 1,2,3,4,5,6,7,8,9,10,11,12, 1,2,3,4,6,7,8,9,10,11,12 };
	ShclStr l = ascii_lower(a, s);
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (l.n == strlen(names[i]) && memcmp(l.p, names[i], l.n) == 0) return vals[i];
	return 0;
}
static uint32_t days_in_month(int32_t y, uint32_t m) { // NOLINT(bugprone-easily-swappable-parameters): year, then month, as in the Rust twin
	switch (m) {
	case 1: case 3: case 5: case 7: case 8: case 10: case 12: return 31;
	case 4: case 6: case 9: case 11: return 30;
	case 2: return ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0) ? 29 : 28;
	default: return 0;
	}
}
static int valid_date(int32_t y, uint32_t m, uint32_t d) {
	return m >= 1 && m <= 12 && d >= 1 && d <= days_in_month(y, m);
}
static int parse_num2(ShclStr s, uint32_t *out) {
	if (!(s.n == 1 || s.n == 2) || !all_adigit0(s)) return 0;
	uint32_t v = 0; for (size_t i = 0; i < s.n; i++) v = v * 10 + (uint32_t)(s.p[i] - '0');
	*out = v; return 1;
}
static int parse_year4(ShclStr s, int32_t *out) {
	if (s.n != 4 || !all_adigit0(s)) return 0;
	int32_t v = 0; for (size_t i = 0; i < s.n; i++) v = v * 10 + (s.p[i] - '0');
	*out = v; return 1;
}
static void split_ws(ShclArena *a, ShclStr s, ShclVecS *out) {
	size_t i = 0;
	while (i < s.n) {
		uint32_t c; size_t l = utf8_decode(s.p, s.n, i, &c);
		if (is_ws(c)) { i += l; continue; }
		size_t start = i;
		while (i < s.n) { uint32_t d; size_t l2 = utf8_decode(s.p, s.n, i, &d); if (is_ws(d)) break; i += l2; }
		ShclVecS_push(a, out, s_slice(s, start, i));
	}
}
typedef struct { int ok; int32_t y; uint32_t m, d; } ShclDatePart;
static ShclDatePart parse_date_part(ShclArena *a, ShclStr s) {
	ShclDatePart r; r.ok = 0; r.y = 0; r.m = 0; r.d = 0;
	s = s_trim(s);
	if (s.n == 8 && all_adigit0(s)) {
		int32_t y; uint32_t m, d;
		if (parse_year4(s_slice(s, 0, 4), &y) && parse_num2(s_slice(s, 4, 6), &m) && parse_num2(s_slice(s, 6, 8), &d) && valid_date(y, m, d)) { r.ok = 1; r.y = y; r.m = m; r.d = d; }
		return r;
	}
	ShclVecS toks = {0}; split_ws(a, s, &toks);
	if (toks.len == 3) {
		uint32_t mm;
		if ((mm = month_from_name(a, toks.data[0]))) { // NOLINT(bugprone-assignment-in-if-condition): assign, then test
			ShclStr day_tok = toks.data[1];
			if (day_tok.n > 0 && day_tok.p[day_tok.n - 1] == ',') day_tok = s_slice(day_tok, 0, day_tok.n - 1);
			uint32_t d; int32_t y;
			/* The day is DD, like every other form's: a plain integer parse
			   takes a leading '+' and any number of leading zeros, which the
			   whitelist does not list and the delimited spellings refuse. */
			if (parse_num2(day_tok, &d) && parse_year4(toks.data[2], &y) && valid_date(y, mm, d)) { r.ok = 1; r.y = y; r.m = mm; r.d = d; }
			return r;
		}
		if ((mm = month_from_name(a, toks.data[1]))) { // NOLINT(bugprone-assignment-in-if-condition): assign, then test
			uint32_t d; int32_t y;
			if (parse_num2(toks.data[0], &d) && parse_year4(toks.data[2], &y) && valid_date(y, mm, d)) { r.ok = 1; r.y = y; r.m = mm; r.d = d; }
			return r;
		}
		return r;
	}
	if (toks.len != 1) return r;
	char delim = 0; int have = 0;
	for (size_t i = 0; i < s.n; i++) if (s.p[i] == '-' || s.p[i] == '/' || s.p[i] == '.') { delim = s.p[i]; have = 1; break; }
	if (!have) return r;
	ShclVecS parts = {0}; split_byte(a, s, delim, &parts);
	if (parts.len != 3) return r;
	for (size_t i = 0; i < parts.len; i++) if (parts.data[i].n == 0) return r;
	size_t dcount = 0; for (size_t i = 0; i < s.n; i++) if (s.p[i] == '-' || s.p[i] == '/' || s.p[i] == '.') dcount++;
	if (dcount != 2) return r;
	if (parts.data[0].n == 4 && all_adigit0(parts.data[0])) {
		int32_t y; uint32_t m, d;
		if (parse_year4(parts.data[0], &y) && parse_num2(parts.data[1], &m) && parse_num2(parts.data[2], &d) && valid_date(y, m, d)) { r.ok = 1; r.y = y; r.m = m; r.d = d; }
		return r;
	}
	uint32_t mm;
	if ((mm = month_from_name(a, parts.data[0]))) { // NOLINT(bugprone-assignment-in-if-condition): assign, then test
		uint32_t d; int32_t y;
		if (parse_num2(parts.data[1], &d) && parse_year4(parts.data[2], &y) && valid_date(y, mm, d)) { r.ok = 1; r.y = y; r.m = mm; r.d = d; }
		return r;
	}
	if ((mm = month_from_name(a, parts.data[1]))) { // NOLINT(bugprone-assignment-in-if-condition): assign, then test
		uint32_t d; int32_t y;
		if (parse_num2(parts.data[0], &d) && parse_year4(parts.data[2], &y) && valid_date(y, mm, d)) { r.ok = 1; r.y = y; r.m = mm; r.d = d; }
		return r;
	}
	return r;
}
typedef struct {
	int ok; uint32_t h, mi; int has_sec; uint32_t sec;
	int has_frac; ShclStr frac; shcl_zone_kind zone; int32_t off;
} ShclTimePart;
static uint32_t low_a(unsigned char c) { return (c >= 'A' && c <= 'Z') ? (uint32_t)(c + 32) : c; }
static ShclTimePart parse_time_part(ShclArena *a, ShclStr s) {
	ShclTimePart r; memset(&r, 0, sizeof r); r.zone = SHCL_ZONE_NONE;
	ShclStr t = s_trim(s);
	if (t.n > 0 && (t.p[t.n - 1] == 'Z' || t.p[t.n - 1] == 'z')) {
		r.zone = SHCL_ZONE_UTC; t = trim_end(s_slice(t, 0, t.n - 1));
	} else if (t.n >= 6 && ((unsigned char)t.p[t.n - 6] & 0xC0) != 0x80) {
		ShclStr tail = s_slice(t, t.n - 6, t.n);
		unsigned char sign = (unsigned char)tail.p[0];
		if ((sign == '+' || sign == '-') && is_adigit((unsigned char)tail.p[1]) && is_adigit((unsigned char)tail.p[2])
			&& tail.p[3] == ':' && is_adigit((unsigned char)tail.p[4]) && is_adigit((unsigned char)tail.p[5])) {
			int hh = (tail.p[1] - '0') * 10 + (tail.p[2] - '0');
			int mm = (tail.p[4] - '0') * 10 + (tail.p[5] - '0');
			if (hh <= 23 && mm <= 59) {
				int off = hh * 60 + mm; if (sign == '-') off = -off;
				r.zone = SHCL_ZONE_OFFSET; r.off = off;
				t = trim_end(s_slice(t, 0, t.n - 6));
			}
		}
	}
	int meridiem = -1; // 0 = AM, 1 = PM
	if (t.n >= 2 && low_a((unsigned char)t.p[t.n - 1]) == 'm' && low_a((unsigned char)t.p[t.n - 2]) == 'a') { meridiem = 0; t = s_slice(t, 0, t.n - 2); }
	else if (t.n >= 2 && low_a((unsigned char)t.p[t.n - 1]) == 'm' && low_a((unsigned char)t.p[t.n - 2]) == 'p') { meridiem = 1; t = s_slice(t, 0, t.n - 2); }
	t = trim_end(t);
	ShclStr hms = t; ShclStr frac = s_empty(); int has_frac = 0;
	for (size_t i = 0; i < t.n; i++) if (t.p[i] == '.') {
		hms = s_slice(t, 0, i); ShclStr f = s_slice(t, i + 1, t.n);
		if (f.n == 0 || f.n > 9 || !all_adigit0(f)) return r;
		frac = f; has_frac = 1; break;
	}
	ShclVecS parts = {0}; split_byte(a, hms, ':', &parts);
	if (parts.len < 2 || parts.len > 3) return r;
	if (has_frac && parts.len != 3) return r;
	uint32_t h_raw, mi;
	if (!parse_num2(parts.data[0], &h_raw)) return r;
	if (parts.data[1].n != 2 || !parse_num2(parts.data[1], &mi)) return r;
	int has_sec = 0; uint32_t sec = 0;
	if (parts.len == 3) { if (parts.data[2].n != 2 || !parse_num2(parts.data[2], &sec)) return r; has_sec = 1; }
	if (mi > 59 || (has_sec && sec > 59)) return r;
	uint32_t h;
	if (meridiem == -1) { if (h_raw > 23) return r; h = h_raw; }
	else {
		if (h_raw < 1 || h_raw > 12) return r;
		if (meridiem == 0) h = (h_raw == 12) ? 0 : h_raw;
		else h = (h_raw == 12) ? 12 : h_raw + 12;
	}
	r.ok = 1; r.h = h; r.mi = mi; r.has_sec = has_sec; r.sec = sec;
	r.has_frac = has_frac; r.frac = frac;
	return r;
}
static int parse_datetime(ShclArena *a, ShclStr text, shcl_datetime *out) {
	memset(out, 0, sizeof *out); out->zone = SHCL_ZONE_NONE;
	ShclStr t = s_trim(text);
	if (t.n == 0) return 0;
	size_t colon = (size_t)-1;
	for (size_t i = 0; i < t.n; i++) if (t.p[i] == ':') { colon = i; break; }
	if (colon != (size_t)-1) {
		size_t k = colon;
		while (k > 0 && is_adigit((unsigned char)t.p[k - 1]) && colon - k < 2) k--;
		if (k == colon) return 0;
		if (k == 0) {
			ShclTimePart tp = parse_time_part(a, t);
			if (!tp.ok) return 0;
			out->has_time = 1; out->hour = tp.h; out->minute = tp.mi;
			out->has_second = tp.has_sec; out->second = tp.sec;
			out->has_frac = tp.has_frac; out->frac = tp.frac; out->zone = tp.zone; out->off_min = tp.off;
			return 1;
		}
		uint32_t sepc; size_t sep_len = utf8_last(s_slice(t, 0, k), &sepc);
		if (!(sepc == 'T' || sepc == 't' || sepc == ' ' || sepc == '_' || sepc == '-' || sepc == '/' || sepc == '.')) return 0;
		ShclDatePart dp = parse_date_part(a, s_slice(t, 0, k - sep_len));
		if (!dp.ok) return 0;
		ShclTimePart tp = parse_time_part(a, s_slice(t, k, t.n));
		if (!tp.ok) return 0;
		out->has_date = 1; out->year = dp.y; out->month = dp.m; out->day = dp.d;
		out->has_time = 1; out->hour = tp.h; out->minute = tp.mi;
		out->has_second = tp.has_sec; out->second = tp.sec;
		out->has_frac = tp.has_frac; out->frac = tp.frac; out->zone = tp.zone; out->off_min = tp.off;
		return 1;
	}
	ShclDatePart dp = parse_date_part(a, t);
	if (!dp.ok) return 0;
	out->has_date = 1; out->year = dp.y; out->month = dp.m; out->day = dp.d;
	return 1;
}

// --- parser ------------------------------------------------------------------

/* Per-node hash-of-(name, merge-key) -> matching children. Pure lookup
   accelerator for select_or_create (the linear scan was O(children^2) per
   parent); the children vec keeps the order. Chained buckets, entries
   arena-allocated. An entry has only the hash and a value - no key
   string is built or stored; equality past the hash is the caller's to
   verify against what the value names (merge_eq for the parser maps). Two
   different exact keys can collide in the hash, so same-hash entries keep
   insertion order (append, and the rehash preserves it) and first-inserted
   keeps winning like the scan did. A value that mutates in place (empty
   field filled, star element added) moves its entry via remap_child. */

/* The per-node accelerator slots, the reference's lazy child_map/disp_map
   shape: 8 bytes per node, NULL until the node's first entry, the map struct
   made in the parser arena on demand - an inline struct per node cost three
   times the slot and mostly held empty maps (leaves never fill one). The
   slot vector itself is parser-lifetime malloc storage, like the node vector
   and for the same reason (bump-arena doublings are never given back);
   do_parse frees both at its single exit. */
typedef struct { ShclCMap **data; size_t len, cap; } ShclVecMapPtr;
static void maps_push(jmp_buf *panic, ShclVecMapPtr *v, ShclCMap *x) {
	if (v->len == v->cap) {
		size_t nc = v->cap ? v->cap * 2 : 8;
		ShclCMap **nd = (ShclCMap **)realloc(v->data, nc * sizeof(ShclCMap *)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion): grows the pointer array itself
		if (!nd) arena_panic(panic);
		v->data = nd; v->cap = nc;
	}
	v->data[v->len++] = x;
}
static ShclCMap *map_mut(ShclArena *a, ShclVecMapPtr *v, size_t i) {
	if (!v->data[i]) { v->data[i] = (ShclCMap *)arena_alloc(a, sizeof(ShclCMap)); memset(v->data[i], 0, sizeof(ShclCMap)); }
	return v->data[i];
}

/* The bucket pick. FNV's low bits only see the low bits of the input, so a crafted file can make a whole map's hashes agree there, and a pick of h's low bits chains them all in one bucket (2026121520180462). A per-map key no one outside the process sees, mixed through every bit, stops that. Nothing printed depends on it: lookups go by the whole hash, and same-hash entries keep insertion order. */
static uint64_t cmap_mix(uint64_t x) { x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; x ^= x >> 33; return x; }
static size_t cmap_slot(const ShclCMap *m, uint64_t h, size_t cap) { return (size_t)(cmap_mix(h ^ m->key) & (cap - 1)); }
/* Addresses under ASLR plus the clock; no shared state, so threads are fine. */
static void cmap_key(ShclCMap *m, const void *buckets) {
	int here = 0;
	m->key = cmap_mix((uint64_t)(uintptr_t)m ^ cmap_mix((uint64_t)(uintptr_t)buckets) ^ cmap_mix((uint64_t)(uintptr_t)&here + (uint64_t)time(NULL)));
}
/* First entry with this hash, in insertion order; cmap_next walks the rest.
   m may be NULL: a node whose map was never created has no entries. */
static ShclCMapEnt *cmap_first(const ShclCMap *m, uint64_t h) {
	if (!m || !m->cap) return NULL;
	for (ShclCMapEnt *e = m->buckets[cmap_slot(m, h, m->cap)]; e; e = e->next)
		if (e->hash == h) return e;
	return NULL;
}
static ShclCMapEnt *cmap_next(ShclCMapEnt *e, uint64_t h) {
	for (e = e->next; e; e = e->next)
		if (e->hash == h) return e;
	return NULL;
}
static void cmap_put(ShclArena *a, ShclCMap *m, uint64_t h, size_t val) { // NOLINT(bugprone-easily-swappable-parameters): hash, then the value it maps to
	if (m->len + 1 > m->cap - m->cap / 4) { /* grow at 75%; also covers cap 0 */
		size_t nc = m->cap ? m->cap * 2 : 8;
		ShclCMapEnt **nb = (ShclCMapEnt **)arena_alloc(a, nc * sizeof(ShclCMapEnt *));
		memset(nb, 0, nc * sizeof(ShclCMapEnt *)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion): zeroes the bucket array itself
		if (!m->cap) cmap_key(m, (const void *)nb);
		for (size_t b = 0; b < m->cap; b++)
			for (ShclCMapEnt *e = m->buckets[b], *nx; e; e = nx) {
				nx = e->next;
				/* append, so same-hash entries keep their insertion order */
				size_t db = cmap_slot(m, e->hash, nc);
				ShclCMapEnt **tail = &nb[db];
				while (*tail) tail = &(*tail)->next;
				e->next = NULL; *tail = e;
			}
		m->buckets = nb; m->cap = nc;
	}
	ShclCMapEnt *e = (ShclCMapEnt *)arena_alloc(a, sizeof *e);
	e->hash = h; e->val = val; e->next = NULL;
	ShclCMapEnt **tail = &m->buckets[cmap_slot(m, h, m->cap)];
	while (*tail) tail = &(*tail)->next;
	*tail = e;
	m->len++;
}
/* Size an empty map for n entries, when the count is known, so it never grows.
   Each growth leaves the old table behind in the arena. */
static void cmap_reserve(ShclArena *a, ShclCMap *m, size_t n) {
	size_t nc = 8;
	while (nc - nc / 4 < n) nc *= 2;
	m->buckets = (ShclCMapEnt **)arena_alloc(a, nc * sizeof(ShclCMapEnt *));
	memset(m->buckets, 0, nc * sizeof(ShclCMapEnt *)); // NOLINT(bugprone-multi-level-implicit-pointer-conversion): zeroes the bucket array itself
	m->cap = nc;
	cmap_key(m, (const void *)m->buckets);
}
/* Unlink the (hash, val) entry - a node holds at most one entry per map, so
   nothing else can match the pair. */
static void cmap_del(ShclCMap *m, uint64_t h, size_t val) {
	if (!m || !m->cap) return;
	for (ShclCMapEnt **pp = &m->buckets[cmap_slot(m, h, m->cap)]; *pp; pp = &(*pp)->next) {
		ShclCMapEnt *e = *pp;
		if (e->hash == h && e->val == val) { *pp = e->next; m->len--; return; }
	}
}

/* A pending whole-line comment during parse: text, source indent (used only
   to decide whether it hangs on a deeper block), and the blank it consumed.
   Both strings slice the retained input copy, except the text of a kept line
   with the raw body it took, built in the document's arena. ceiling is the
   shortest incoming indent already checked against it: a later check can only
   hang it from a shorter one, so a longer one skips it. */
typedef struct { ShclStr text; ShclStr indent; int blank_before; size_t ceiling; size_t line; } ShclPend;
/* One comment on a comment_depth chain: its indent and depth. */
typedef struct { ShclStr indent; size_t depth; } ShclDepthEnt;
DEFINE_VEC(ShclVecDepth, ShclDepthEnt)
DEFINE_VEC(ShclVecPend, ShclPend)
/* Every pending entry before end has a ceiling at or under indent_len. */
typedef struct { size_t end; size_t indent_len; } ShclPendMark;
DEFINE_VEC(ShclVecPendMark, ShclPendMark)
/* A LAZY level's line, for opening it: the stack entry it sits at, its path
   (copied out of the line's arena), and how many pending lines go with it,
   its own included. */
typedef struct { size_t at; ShclSegment *segs; size_t nsegs; size_t line; ShclStr indent; size_t pend; size_t depth; } ShclLazy;
DEFINE_VEC(ShclVecLazy, ShclLazy)

/* A child's place in its parent's list, kept once a fold has taken a child out of one. Finding the child there, and moving the rest down over it, each took a walk of the list per fold (2026122210391128). seq rises along every list, since a child only ever goes at the end of one, and is NIL once a fold took the child. holes is how many of its own children were taken and are still in its list. */
/* open is set while a fold has the node's new children still to do. */
typedef struct { size_t prev, next, seq, holes; int open; } ShclKin;

/* An array line a node's level was opened by, and what the node had before
   it: its leading line count and its blank. */
/* note is NIL when the node had no trailing comment before the line, so the line's own is that one. Else it's where the line's own comment is among the leading lines, if it has one. */
/* blank is the blank above the line, which a re-mention owes the line after
   it. */
/* upto is how many leading lines the node had when a stacked list of the same value joined it, which then gives it its value too. (size_t)-1 with none. */
/* rec is where the line's own record is in folded, NIL for a line that made its node. Looking for it took a walk per array line (2026122215024774). */
typedef struct { size_t node, line, leads, note; int blank; size_t upto, rec; } ShclArrayMark;
/* One fold or re-mention at load: the node a later line joined, that line,
   and the blank above it. */
typedef struct { size_t node, line; int blank; } ShclFoldRec;
DEFINE_VEC(ShclVecFoldRec, ShclFoldRec)
DEFINE_VEC(ShclVecArrayMark, ShclArrayMark)

/* What a parse owns outright and has to give back, on the heap rather than in
   do_parse's frame: the recovery path is reached by longjmp, which leaves a
   local the parse has written to indeterminate. */
typedef struct { ShclArena line, hints; ShclVecMapPtr cmaps, dmaps;
	/* Empty until the first fold, then one per node. */
	ShclKin *kin; size_t nkin, kin_cap, kin_seq;
	/* Nodes a bracket line made that a stacked list joined. The list still gives them their value once an E028 took the bracket line. */
	ShclCMap listed;
	/* The nodes d->late leaves to join at the end. */
	ShclVecSize late_twins; } ShclParseOwn;

/* pending: whole-line comments waiting for the next line that binds a node.
   The source indent is kept only to decide after-attachment (a comment deeper
   than the next binding hangs on the block it sits in).
   pend_marks: lengths rise along the stack, so a hang check pops the marks
   above its own indent and walks only what they covered. Without it a run of
   retained bad lines is rewalked per line and a plain text file parses in
   quadratic time.
   star_*: a stacked list defers its merge-key remap while it is the open field
   (rebuilding the key per element is O(list^2) time); (key hash, display
   hash) at deferral start, and the deferred remap flushes before any other
   map lookup. */
/* dmaps: per-node hash-of-(name, display) -> first matching child - the
   `(value)` selector accelerator (display is a different, non-injective
   predicate from cmaps' merge key). Ownership is by hash alone and a query
   verifies its hit against the arena; same first-wins discipline, same
   mutation sites. */
// reent_node/reent_line pair up node -> line of the re-open that H002-hinted
// it, found through reent_at by the node's hash: a file can re-open every
// block, and a scan made that the square of the count. A merge under a hinted container
// combines the same two textual regions, so it hints too even when it ends up on
// the newest child at its own scope - that is how every merged level reports,
// not just the outermost. The stored line splits old children (hint) from ones
// the re-opened region itself created (silent).
/* tmp: the parser's own bookkeeping - the child accelerator, the indent stack,
   the pending-comment list, the line index - is dead the moment parsing ends,
   so it goes in the scratch arena rather than the document's. In a bump arena
   the document's is never reclaimed, and the accelerator alone is one hash map
   per node. Everything a node keeps (name, value, trivia text) is still dup'd
   into the document arena. Nothing resets scratch during a parse; the first
   read after it does. */
typedef struct { shcl_doc *d; ShclParseOwn *own; ShclArena *tmp; ShclArena *line; ShclArena *hints; ShclStr src; ShclVecStack stack; ShclVecMapPtr *cmaps; ShclVecMapPtr *dmaps; ShclVecPend pending; ShclVecPendMark pend_marks; ShclVecDepth depth_chain; ShclVecDepth held_chain; int star_open; size_t star_node; uint64_t star_key; uint64_t star_disp; int saw_blank; ShclVecSize reent_node; ShclVecSize reent_line; ShclCMap reent_at;
	/* Each fold or re-mention, for adopt_folded(). */
	ShclVecFoldRec folded;
	/* shcl_parse_limited's caps, 0 = uncapped: nodes counted against the
	   arena (root excluded) plus held, elements against a single value's
	   cell. */
	size_t max_nodes, max_elements;
	/* Comment lines and kept lines taken so far. They cost about what a node
	   does and build none, so a file of nothing else would pass the node cap
	   untouched. */
	size_t held;
	/* Diagnostic cap: past it nothing is listed, only counted (errors, hints),
	   for the one tail entry the parse ends with. */
	size_t max_diags, unlisted_errors, unlisted_hints;
	/* Indent of the last E012 line kept as written, while the lines after it
	   sit under it; those are E018 and are kept as written too. */
	int has_kept_hold; ShclStr kept_hold;
	int kept_any;
	ShclVecLazy lazies;
	/* The text's lines, and the last array line each node's level was opened
	   by, for one found to have a field under it after it bound (E028):
	   array_at maps a node to its entry in array_marks. */
	int kept_arrays;
	ShclVecS src_lines;
	ShclVecArrayMark array_marks; ShclCMap array_at; } ShclParser;

static void push_diag(shcl_doc *d, size_t line, shcl_severity sev, const char *code, ShclStr msg) {
	ShclDiag dg; dg.line = line; dg.sev = sev; dg.message = msg; dg.code = code; dg.generated = 0;
	ShclVecDiag_push(&d->arena, &d->diags, dg);
}
/* A generation fault on the schema document. The text outlives the call, so it
   is copied into the schema's fault arena here, which the next call empties. */
static void push_gen_diag(shcl_doc *schema, size_t line, shcl_severity sev, const char *code, ShclStr msg) {
	ShclDiag dg; dg.line = line; dg.sev = sev; dg.message = s_dup(&schema->gen_faults, msg); dg.code = code; dg.generated = 1;
	ShclVecDiag_push(&schema->arena, &schema->diags, dg);
}
/* Every parse diagnostic goes through here, so the cap sees them all. A
   message is built in the per-line arena and copied into the document only
   when listed, so an unlisted one costs nothing past its own line. */
static void p_diag(ShclParser *P, size_t line, shcl_severity sev, const char *code, ShclStr msg) {
	if (P->max_diags && P->d->diags.len >= P->max_diags) {
		if (sev == SHCL_SEV_ERROR) P->unlisted_errors++; else P->unlisted_hints++;
		return;
	}
	push_diag(P->d, line, sev, code, s_dup(&P->d->arena, msg));
}
static void p_err(ShclParser *P, size_t line, const char *code, ShclStr msg) { p_diag(P, line, SHCL_SEV_ERROR, code, msg); }
/* H008, from the scan that found the comment. It changes nothing the load
   reads, so it comes first among its line's diagnostics. */
static void hint_glued(ShclParser *P, size_t line, const ShclTokens *tok) {
	if (tok->has_glued) p_diag(P, line, SHCL_SEV_HINT, "H008", s_lit(SHCL_GLUED_HINT));
}

static size_t remap_child(ShclParser *P, size_t node, uint64_t old_key, uint64_t old_disp);
static size_t fold_pair(ShclParser *P, size_t parent, size_t kept, size_t gone, int apart);
static size_t find_by_value(ShclParser *P, size_t cur, ShclStr name, ShclStr text);

static void kin_push(ShclParser *P) {
	ShclParseOwn *o = P->own;
	if (o->nkin == o->kin_cap) {
		size_t nc = o->kin_cap ? o->kin_cap * 2 : P->d->nodes.len + 8;
		ShclKin *nk = (ShclKin *)realloc(o->kin, nc * sizeof *nk);
		if (!nk) arena_panic(P->d->panic);
		o->kin = nk; o->kin_cap = nc;
	}
	ShclKin k; k.prev = NIL; k.next = NIL; k.seq = NIL; k.holes = 0; k.open = 0;
	o->kin[o->nkin++] = k;
}
static int kin_gone(const ShclParser *P, size_t node) { return node < P->own->nkin && P->own->kin[node].seq == NIL; }
/* A child about to go at the end of its parent's list, after prev. The last one there is never a hole. */
static void link_kid(ShclParser *P, size_t node, size_t prev) { // NOLINT(bugprone-easily-swappable-parameters): the child, then the one before it
	ShclParseOwn *o = P->own;
	if (!o->nkin) return;
	while (o->nkin <= node) kin_push(P);
	if (prev != NIL) o->kin[prev].next = node;
	o->kin[node].prev = prev; o->kin[node].next = NIL; o->kin[node].seq = o->kin_seq++;
}
/* Fill kin for the tree so far, at the first fold. Most files have none, and pay nothing for it. */
static void track_kin(ShclParser *P) {
	if (P->own->nkin) return;
	while (P->own->nkin < P->d->nodes.len) kin_push(P);
	for (size_t n = 0; n < P->d->nodes.len; n++) {
		const ShclVecSize *kids = &NODE(P->d, n).children;
		for (size_t k = 0; k < kids->len; k++) link_kid(P, kids->data[k], k ? kids->data[k - 1] : NIL);
	}
}
static void close_holes(ShclParser *P, size_t parent) {
	if (parent >= P->own->nkin || !P->own->kin[parent].holes) return;
	P->own->kin[parent].holes = 0;
	ShclVecSize *kids = &NODE(P->d, parent).children;
	size_t w = 0;
	for (size_t k = 0; k < kids->len; k++) if (!kin_gone(P, kids->data[k])) kids->data[w++] = kids->data[k];
	kids->len = w;
}
/* Take a child out of its parent's list. It stays there as a hole until the holes are half the list, so a fold doesn't move the rest each time. */
static void take_kid(ShclParser *P, size_t parent, size_t node) { // NOLINT(bugprone-easily-swappable-parameters): parent first, as in the Rust twin
	ShclKin *kin = P->own->kin;
	size_t prev = kin[node].prev, next = kin[node].next;
	if (prev != NIL) kin[prev].next = next;
	if (next != NIL) kin[next].prev = prev;
	kin[node].seq = NIL;
	ShclVecSize *kids = &NODE(P->d, parent).children;
	kin[parent].holes++;
	while (kids->len && kin[kids->data[kids->len - 1]].seq == NIL) { kids->len--; kin[parent].holes--; }
	if (kin[parent].holes > kids->len / 2) close_holes(P, parent);
}

/* Rekey the open stacked list once its level is closed, so no more items can join it. Runs before anything looks a sibling up, and at the end of the parse. A list whose level is still open keeps its old key: only a fence under it looks anything up then, for a raw value. */
static void close_list(ShclParser *P) {
	if (!P->star_open) return;
	for (size_t k = 0; k < P->stack.len; k++)
		if (P->stack.data[k].node == P->star_node) return;
	P->star_open = 0;
	remap_child(P, P->star_node, P->star_key, P->star_disp);
}

static size_t select_or_create(ShclParser *P, size_t parent, ShclStr name, ShclStr name_src, ShclValue value, size_t line) {
	ShclArena *a = &P->d->arena;
	close_list(P);
	uint64_t h = merge_hash(name, &value);
	for (ShclCMapEnt *e = cmap_first(P->cmaps->data[parent], h); e; e = cmap_next(e, h))
		if (merge_eq(NODE(P->d, e->val).name, &NODE(P->d, e->val).value, name, &value)) return e->val;
	size_t idx = P->d->nodes.len;
	ShclNode n; memset(&n, 0, sizeof n);
	n.name = s_keep(a, P->src, name);
	n.name_src = s_eq(name_src, name) ? s_empty() : s_keep(a, P->src, name_src);
	n.value = value; n.parent = parent; n.line = line; n.star_list = 0;
	nodes_push(P->d, n);
	ShclVecSize *kids = &NODE(P->d, parent).children;
	link_kid(P, idx, kids->len ? kids->data[kids->len - 1] : NIL);
	ShclVecSize_push(a, kids, idx);
	maps_push(P->d->panic, P->cmaps, NULL);
	maps_push(P->d->panic, P->dmaps, NULL);
	cmap_put(P->tmp, map_mut(P->tmp, P->cmaps, parent), h, idx);
	uint64_t hd = disp_hash(name, &value);
	if (!cmap_first(P->dmaps->data[parent], hd))
		cmap_put(P->tmp, map_mut(P->tmp, P->dmaps, parent), hd, idx);
	return idx;
}

/* The child of parent with the same name and value as node, itself included, or -1. */
static size_t twin_of(const ShclParser *P, size_t parent, uint64_t key, size_t node) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	const ShclNode *nd = &NODE(P->d, node);
	for (ShclCMapEnt *e = cmap_first(P->cmaps->data[parent], key); e; e = cmap_next(e, key))
		if (merge_eq(NODE(P->d, e->val).name, &NODE(P->d, e->val).value, nd->name, &nd->value)) return e->val;
	return (size_t)-1;
}
/* Enter a child in its parent's maps. First-wins, so lookups keep matching the
   earliest sibling, like the scan did. */
static void key_child(ShclParser *P, size_t parent, uint64_t key, size_t node) {
	cmap_put(P->tmp, map_mut(P->tmp, P->cmaps, parent), key, node);
	uint64_t hd = disp_hash(NODE(P->d, node).name, &NODE(P->d, node).value);
	if (!cmap_first(P->dmaps->data[parent], hd)) cmap_put(P->tmp, map_mut(P->tmp, P->dmaps, parent), hd, node);
}

/* A node's value changed in place (an empty field filled by a fence, a stacked
   list closed, an array line emptied): move its map entries from the old key to
   the new one. A sibling that holds the new one already is the same instance
   from here on, so the 2 fold now and not at the end of the parse, or a later
   index would count both (2026122123101355). Returns the node that stays. */
static size_t remap_child(ShclParser *P, size_t node, uint64_t old_key, uint64_t old_disp) {
	shcl_doc *d = P->d;
	size_t parent = NODE(d, node).parent;
	if (d->pairs && node < d->pairs->nodes.len) d->pairs->nodes.data[node].under = 0;
	cmap_del(P->cmaps->data[parent], old_key, node);
	cmap_del(P->dmaps->data[parent], old_disp, node);
	uint64_t key = merge_hash(NODE(d, node).name, &NODE(d, node).value);
	size_t twin = twin_of(P, parent, key, node);
	if (twin == (size_t)-1) { key_child(P, parent, key, node); return node; }
	if (d->late) { ShclVecSize_push(P->tmp, &P->own->late_twins, node); return node; }
	/* The later of the 2 goes. */
	track_kin(P);
	size_t kept = twin, gone = node;
	if (P->own->kin[node].seq < P->own->kin[twin].seq) { kept = node; gone = twin; }
	int apart = P->own->kin[gone].prev != kept;
	take_kid(P, parent, gone);
	if (kept == node) {
		cmap_del(P->cmaps->data[parent], key, twin);
		cmap_del(P->dmaps->data[parent], disp_hash(NODE(d, twin).name, &NODE(d, twin).value), twin);
		key_child(P, parent, key, node);
	}
	for (size_t k = 0; k < P->stack.len; k++)
		if (P->stack.data[k].node == gone) P->stack.data[k].node = kept;
	/* Pairs of a node and where its new children start. Only into nodes that stay: a fold moves the loser's children up to join the survivor's, where they can pair. */
	ShclVecSize open = {0};
	size_t up = kept, first = fold_pair(P, parent, kept, gone, apart);
	for (;;) {
		ShclVecSize *ch = &NODE(d, up).children;
		size_t w = first;
		for (size_t k = first; k < ch->len; k++) {
			size_t c = ch->data[k];
			key = merge_hash(NODE(d, c).name, &NODE(d, c).value);
			size_t t = twin_of(P, up, key, c);
			if (t == (size_t)-1) { link_kid(P, c, w ? ch->data[w - 1] : NIL); ch->data[w++] = c; key_child(P, up, key, c); continue; }
			size_t from = fold_pair(P, up, t, c, !w || ch->data[w - 1] != t);
			/* Two late twins can go into one node, whose first turn takes both's children (2026122213403175). */
			if (P->own->kin[t].open) continue;
			P->own->kin[t].open = 1;
			ShclVecSize_push(P->line, &open, t); ShclVecSize_push(P->line, &open, from);
		}
		ch->len = w;
		if (!open.len) return kept;
		first = open.data[--open.len]; up = open.data[--open.len];
		P->own->kin[up].open = 0;
	}
}

static void fold_late_twins(ShclParser *P) {
	shcl_doc *d = P->d;
	d->late = 0;
	const ShclVecSize *late = &P->own->late_twins;
	d->late_folds = late->len != 0;
	for (size_t k = 0; k < late->len; k++) {
		size_t n = late->data[k];
		if (kin_gone(P, n)) continue; /* an earlier one of these took it along */
		remap_child(P, n, merge_hash(NODE(d, n).name, &NODE(d, n).value), disp_hash(NODE(d, n).name, &NODE(d, n).value));
	}
}

/* The trailing comment becomes the last leading line, taking the node's blank
   with it, which is the order the emitter writes them in. */
static void trailing_to_leading(shcl_doc *d, ShclNode *nd) {
	ShclVecLead_push(&d->arena, &nd->trivia->leading, lead_make(nd->trivia->trailing, nd->blank_before, 0));
	nd->trivia->trailing = s_empty();
	nd->blank_before = 0;
}

/* Written stacked: a list the file wrote one `- ` item per line, kept that
   way like an author's quotes, or one holding a kept line among its items or
   a comment on one. */
static int stacks(const ShclNode *nd) {
	if (nd->value.kind != V_ARRAY || !nd->value.nels) return 0;
	return nd->star_list || triv_among(nd).len || triv_notes(nd).len;
}

/* Who gets the lines of something an edit took away (design.md, Lines an
   edit takes from their node): what takes its place, such as a list for its
   items; else the next sibling; else the parent's trailing lines, or the
   footer at the top, with the parent as the node. HEIR_NEXT's above is what
   comes before it now, for refile_pair, or DEAD while its parent's list is
   rebuilt, which files the lines itself. */
typedef enum { HEIR_TAKES, HEIR_NEXT, HEIR_LAST } ShclHeirKind;
/* The lead lists something can be taken out of. SPOT_FOOTER's node is the
   root. */
typedef enum { SPOT_LEADING, SPOT_AFTER, SPOT_HEAD, SPOT_INSIDE, SPOT_FOOTER } ShclSpot;
typedef struct { ShclHeirKind kind; size_t node, above; } ShclHeir;

/* adopt for what takes the place of what went, which a list's settle needs
   outside a document: right above its line, after its own comments, with
   its blank above them. A blank above a comment among them goes, since it
   would set the heir's own comments off from its line (2026112017363707).
   One above a kept line stays, as kept lines do. */
static void adopt_heir(shcl_doc *d, ShclNode *nd, ShclVecLead lines) {
	if (!lines.len) return;
	for (size_t i = 0; i < lines.len; i++)
		if (!lead_is_kept_line(&lines.data[i])) lines.data[i].blank_before = 0;
	lines.data[0].blank_before = nd->blank_before;
	nd->blank_before = 0;
	ShclTrivia *t = triv_mut(&d->arena, nd);
	for (size_t i = 0; i < lines.len; i++) ShclVecLead_push(&d->arena, &t->leading, lines.data[i]);
}

/* A list after an empty binding of its name cannot be written stacked: its
   bare header would merge into that binding on a reload. It goes in
   brackets, and the lines among its elements and the comments on them go
   above it, in order, where a reload files what sits there. True when it
   moved any line. */
static int unstack(shcl_doc *d, ShclNode *nd) {
	nd->star_list = 0;
	/* An item the brackets will quote counts as quoted now, as a setter's
	   does, so a read gives the same answer before the save as after it. */
	if (nd->value.kind == V_ARRAY)
		for (size_t i = 0; i < nd->value.nels; i++)
			if (!el_quoted(&nd->value.els[i])) nd->value.els[i].mark = writer_mark(nd->value.els[i].text);
	ShclTrivia *t = nd->trivia;
	if (!t) return 0;
	ShclArena *a = &d->arena;
	ShclVecLead orphans = {0};
	size_t k = 0;
	for (size_t i = 0; i < t->among.len; i++) {
		for (; k < t->notes.len && t->notes.data[k].at < t->among.data[i].before; k++)
			ShclVecLead_push(a, &orphans, lead_plain(t->notes.data[k].text));
		ShclVecLead_push(a, &orphans, t->among.data[i].lead);
	}
	for (; k < t->notes.len; k++) ShclVecLead_push(a, &orphans, lead_plain(t->notes.data[k].text));
	t->among.len = 0;
	t->notes.len = 0;
	adopt_heir(d, nd, orphans);
	return orphans.len > 0;
}

/* A merge writes a list in brackets. */
static void bracket(shcl_doc *d, ShclNode *nd) {
	if (nd->star_list || nd->trivia) unstack(d, nd);
}

/* A block's inside comments go to its last child's own, where a reload
   files them. A no-op with no children. */
static void settle_inside(shcl_doc *d, size_t n) {
	ShclNode *nd = &NODE(d, n);
	if (!nd->children.len || !nd->trivia || !nd->trivia->inside.len) return;
	ShclArena *a = &d->arena;
	ShclTrivia *kt = triv_mut(a, &NODE(d, nd->children.data[nd->children.len - 1]));
	for (size_t k = 0; k < nd->trivia->inside.len; k++) ShclVecLead_push(a, &kt->after, nd->trivia->inside.data[k]);
	nd->trivia->inside.len = 0;
}

/* A list after an empty binding of its name, which a stacked header would
   join on a reload. In brackets when it can be. A list with fields under it
   cannot, so it joins that binding here, as a reload joins it, when that
   binding has no field the items would land after. True when it joined, and
   the caller drops it from its parent's children. */
static int fold_list_into_empty(shcl_doc *d, size_t empty, size_t list) {
	unstack(d, &NODE(d, list));
	const ShclNode *e = &NODE(d, empty);
	if (!stacks(&NODE(d, list)) || !v_is_empty(&e->value) || e->children.len || triv_after(e).len) return 0;
	NODE(d, empty).value = NODE(d, list).value;
	NODE(d, list).value = v_empty();
	NODE(d, empty).star_list = 1;
	fold_node_into(d, empty, list);
	/* The binding's lines inside its block now follow the list's fields,
	   where a reload files them. No merge or remove settles this block
	   after the join. */
	settle_inside(d, empty);
	return 1;
}

static int heads_block(ShclArena *a, const ShclNode *node);

/* The array a field's kept line written in place of its own line binds on a reload, before the lines under it open the field. In scratch. */
static int kept_head_value(shcl_doc *d, const ShclNode *nd, ShclValue *out) {
	if (!heads_block(&d->scratch, nd)) return 0;
	ShclVecLead lead = triv_leading(nd);
	if (!lead.len) return 0;
	ShclStr text = lead.data[lead.len - 1].text;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(&d->scratch, text, ':', 0, SHCL_RULES_CURRENT, &tok);
	if (!tok.has_array) return 0;
	*out = cell_of_tokens(&d->scratch, &d->scratch, &tok, text);
	return 1;
}

/* A field written from its kept array line (E028) after a stacked list of that value: a reload joins the line to the list and puts the fields under it among the items, so the list goes in brackets, which the line joins and opens a field of its own beside (2026112818381427). `earlier` holds the stacked lists of its name before `c`. */
static void unstack_joined(shcl_doc *d, const ShclVecSize *earlier, size_t c) {
	if (!earlier->len) return;
	ShclStr name = NODE(d, c).name;
	ShclValue v;
	if (!kept_head_value(d, &NODE(d, c), &v)) return;
	for (size_t k = 0; k < earlier->len; k++) {
		ShclNode *l = &NODE(d, earlier->data[k]);
		if (stacks(l) && merge_eq(name, &l->value, name, &v)) unstack(d, l);
	}
}

/* A raw block after an empty binding of its name is written with the fence on
   the binding's line, where no comment can follow it, so the emitter writes its
   trailing comment on a line of its own above, after the node's blank. A
   reload files that line as a leading comment, so file it there now. The maps
   live in scratch, like the emitter's. True when a list joined an empty
   binding. */
static int settle_fence_trailing(shcl_doc *d, size_t n) {
	ShclVecSize kids = NODE(d, n).children;
	size_t k = 0;
	while (k < kids.len && !(NODE(d, kids.data[k]).value.kind == V_RAW && triv_trailing(&NODE(d, kids.data[k])).n) && !stacks(&NODE(d, kids.data[k]))) k++;
	if (k == kids.len) return 0;
	ShclCMap empties; memset(&empties, 0, sizeof empties);
	/* A list of them per name. With an entry each, the lists of one name are one chain, and every put walks it (2026122215024841). */
	ShclCMap by_name; memset(&by_name, 0, sizeof by_name);
	ShclVecSize *lists = NULL; size_t nl = 0, cl = 0;
	size_t folded = 0;
	for (size_t i = 0; i < kids.len; i++) {
		size_t c = kids.data[i];
		ShclNode *nd = &NODE(d, c);
		uint64_t h = cmap_hash(nd->name, s_empty());
		size_t li = NIL;
		/* The map is empty until there's a list. */
		for (ShclCMapEnt *e = lists ? cmap_first(&by_name, h) : NULL; e; e = cmap_next(e, h))
			if (s_eq(NODE(d, lists[e->val].data[0]).name, nd->name)) { li = e->val; break; }
		if (li != NIL) unstack_joined(d, &lists[li], c);
		if (stacks(nd)) {
			if (li == NIL) {
				if (nl == cl) { size_t nc = cl ? cl * 2 : 8; lists = (ShclVecSize *)arena_grow(&d->scratch, lists, cl, nc, sizeof(ShclVecSize)); cl = nc; }
				memset(&lists[nl], 0, sizeof lists[nl]);
				li = nl++;
				cmap_put(&d->scratch, &by_name, h, li);
			}
			ShclVecSize_push(&d->scratch, &lists[li], c);
		}
		size_t empty = NIL; /* entries name the empty sibling, so a hit verifies */
		for (ShclCMapEnt *e = cmap_first(&empties, h); e; e = cmap_next(e, h))
			if (s_eq(NODE(d, e->val).name, nd->name)) { empty = e->val; break; }
		if (nd->value.kind == V_RAW && empty != NIL && nd->trivia && nd->trivia->trailing.n) {
			trailing_to_leading(d, nd);
		} else if (empty != NIL && stacks(nd)) {
			/* A join leaves the node with no value, and a dropped child is
			   marked by its parent link. */
			if (fold_list_into_empty(d, empty, c)) { NODE(d, c).parent = DEAD; folded++; }
		} else if (v_is_empty(&nd->value) && empty == NIL) {
			cmap_put(&d->scratch, &empties, h, c);
		}
	}
	if (!folded) return 0;
	ShclVecSize *ch = &NODE(d, n).children;
	size_t w = 0;
	for (size_t i = 0; i < ch->len; i++)
		if (NODE(d, ch->data[i]).parent != DEAD) ch->data[w++] = ch->data[i];
	ch->len = w;
	return 1;
}

/* File a block's comments where a reload does, in place. A block's inside
   comments are written after its last child's block, at that child's level,
   so a reload files them as the last child's own. A child's comments at its
   own level sit right above the next sibling, so a reload files them as that
   sibling's leading ones, from the first one at that level on. The load runs
   this once the tree is final; a merge, a new child and the writer's fold run
   it where they change a child list, or the next step comes out differently
   depending on whether the file was saved in between. The text does not move.
   `from` is the first child whose leading list may gain, so a new last child
   costs one pair; it cannot put a fence after an empty binding either, so
   only a full pass looks for one. */
static void settle_pairs(shcl_doc *d, size_t n, size_t from);
static void settle_head(shcl_doc *d, size_t n);
static void settle_tail(shcl_doc *d, size_t n);
static int settle_block(shcl_doc *d, size_t n, size_t from) {
	if (!NODE(d, n).children.len) {
		settle_head(d, n);
		settle_tail(d, n);
		return 0;
	}
	int joined = from <= 1 && settle_fence_trailing(d, n);
	settle_pairs(d, n, from);
	/* A line the pass above moved off an empty binding no longer holds its
	   join off, and a reload joins it (2026100520243961). */
	if (from <= 1 && settle_fence_trailing(d, n)) {
		joined = 1;
		settle_pairs(d, n, 1);
	}
	/* After the join, which can take the last child. */
	settle_head(d, n);
	settle_inside(d, n);
	settle_tail(d, n);
	return joined;
}

/* A block with no child left has no first child for its opening lines to sit
   above, and a reload files them as the lines inside it. The root's go to
   the footer, in settle_first_blank. */
static void settle_head(shcl_doc *d, size_t n) {
	if (n == ROOT || NODE(d, n).children.len) return;
	ShclTrivia *t = NODE(d, n).trivia;
	if (!t || !t->head.len) return;
	ShclArena *a = &d->arena;
	ShclVecLead ins = {0};
	for (size_t k = 0; k < t->head.len; k++) ShclVecLead_push(a, &ins, t->head.data[k]);
	for (size_t k = 0; k < t->inside.len; k++) ShclVecLead_push(a, &ins, t->inside.data[k]);
	t->inside = ins;
	t->head.len = 0;
}

/* How many of a run of lines above a field line are set off from it: the
   comments before the first kept line, up to the last one a blank sets off
   from the line below it. Those are the node above's, or the parent's
   (design.md, Lines an edit takes from their node). comment[i] and above[i]
   say whether line i is a comment and has a blank above, and blank is the
   field line's blank. */
static size_t set_off(size_t n, int blank, const unsigned char *comment, const unsigned char *above) { // NOLINT(bugprone-easily-swappable-parameters): every call passes locals named comment and above
	size_t cut = 0;
	for (size_t i = 0; i < n; i++) {
		if (above[i] && i > 0) cut = i;
		if (!comment[i]) return cut;
	}
	if (blank && n > 0) cut = n;
	return cut;
}

/* The lines between 2 children are filed as a reload files them, from child
   `from` on: a child's comments at its own level go above the next sibling,
   but for a run set off from it by a blank, which stays the child's. The
   first child does the same with the lines that open the block. */
static void refile_pair(shcl_doc *d, size_t owner, size_t next);
static void settle_pairs(shcl_doc *d, size_t n, size_t from) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	size_t owner = from <= 1 ? n : NODE(d, n).children.data[from - 1];
	for (size_t i = from <= 1 ? 0 : from; i < NODE(d, n).children.len; i++) {
		size_t next = NODE(d, n).children.data[i];
		refile_pair(d, owner, next);
		owner = next;
	}
}

/* settle_pairs() for the lines above child next alone. owner is what comes
   before it, the previous child or else the parent: the run is the lines that
   open the parent's block, or the previous child's trailing lines from the
   first at its own level, then the child's leading lines. Only lines that
   change sides move. */
static void restep(ShclVecLead *v);
static void refile_pair(shcl_doc *d, size_t owner, size_t next) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclArena *a = &d->arena;
	int opens = NODE(d, next).parent == owner;
	ShclTrivia *ot = NODE(d, owner).trivia;
	size_t at = 0, plen = 0;
	if (ot && opens) plen = ot->head.len;
	else if (ot) {
		while (at < ot->after.len && ot->after.data[at].depth != 0) at++;
		plen = ot->after.len - at;
	}
	ShclVecLead ld = triv_leading(&NODE(d, next));
	size_t total = plen + ld.len;
	if (!total) return;
	/* A kept line the settle wrote as a comment is set off as the comment a
	   reload reads it as. */
	unsigned char *comment = (unsigned char *)arena_alloc(&d->scratch, total * 2);
	unsigned char *above = comment + total;
	for (size_t k = 0; k < total; k++) {
		const ShclLead *l = k < plen ? (opens ? &ot->head.data[k] : &ot->after.data[at + k]) : &ld.data[k - plen];
		comment[k] = l->text.n && l->text.p[0] == '#';
		above[k] = (unsigned char)l->blank_before;
	}
	size_t cut = set_off(total, NODE(d, next).blank_before, comment, above);
	if (cut == plen) return;
	ShclTrivia *nt = triv_mut(a, &NODE(d, next));
	if (cut < plen) {
		ShclVecLead *list = opens ? &ot->head : &ot->after;
		ShclVecLead moved = {0};
		for (size_t k = at + cut; k < list->len; k++) ShclVecLead_push(a, &moved, list->data[k]);
		for (size_t k = 0; k < nt->leading.len; k++) ShclVecLead_push(a, &moved, nt->leading.data[k]);
		list->len = at + cut;
		nt->leading = moved;
		return;
	}
	ot = triv_mut(a, &NODE(d, owner));
	ShclVecLead *list = opens ? &ot->head : &ot->after;
	size_t up = cut - plen;
	for (size_t k = 0; k < up; k++) ShclVecLead_push(a, list, nt->leading.data[k]);
	memmove(nt->leading.data, nt->leading.data + up, (nt->leading.len - up) * sizeof(ShclLead));
	nt->leading.len -= up;
	restep(&nt->leading);
}

/* The emitter drops a blank before the first thing it prints, so a document
   that kept one there would not survive its own canonical form, and a merge or
   a new first line - where it is no longer first - would place a blank nobody
   wrote. Clear it wherever output starts. */
static void settle_kept(shcl_doc *d); /* with the emitter, which it runs */
static void adopt_folded(shcl_doc *d, ShclVecFoldRec *folded);
static void resettle_kept(shcl_doc *d);
/* A field written after the footer's last kept line takes the lines up to it,
   and the run a blank sets off from it starts again at that field's level,
   as refile_pair files it. A reload of the footer files it so too
   (2026111111560900). */
static void restep_set_off(shcl_doc *d, ShclVecLead *v) {
	size_t k = v->len;
	while (k > 0 && v->data[k - 1].text.n && v->data[k - 1].text.p[0] == '#') k--;
	if (!k) return;
	unsigned char *comment = (unsigned char *)arena_alloc(&d->scratch, k * 2);
	unsigned char *above = comment + k;
	for (size_t j = 0; j < k; j++) {
		comment[j] = v->data[j].text.n && v->data[j].text.p[0] == '#';
		above[j] = (unsigned char)v->data[j].blank_before;
	}
	size_t cut = set_off(k, 0, comment, above);
	if (!cut) return;
	ShclVecLead tail = *v;
	tail.data += cut;
	tail.len -= cut;
	restep(&tail);
}

/* A block's lines after its last field, up to the last kept line, are
   restepped from the cut set_off gives, as settle_first_blank does for the
   footer: that is the cut and the restep a new child's settle makes
   (2026111702420992). */
static void settle_tail(shcl_doc *d, size_t n) {
	if (n == ROOT) return;
	ShclVecSize kids = NODE(d, n).children;
	size_t at = kids.len ? kids.data[kids.len - 1] : n;
	ShclTrivia *t = NODE(d, at).trivia;
	if (!t) return;
	if (at == n) {
		restep_set_off(d, &t->inside);
		return;
	}
	size_t from = 0;
	while (from < t->after.len && t->after.data[from].depth != 0) from++;
	if (from == t->after.len) return;
	ShclVecLead tail = t->after;
	tail.data += from;
	tail.len -= from;
	restep_set_off(d, &tail);
}

static void settle_first_blank(shcl_doc *d) {
	ShclVecSize kids = NODE(d, ROOT).children;
	/* The lines at the ends are filed as a reload files them first: the last
	   top-level field's trailing lines at its own level, and the top of the
	   file with no field under it, are the footer. */
	size_t last = kids.len ? kids.data[kids.len - 1] : ROOT;
	ShclTrivia *lt = NODE(d, last).trivia;
	if (lt) {
		ShclVecLead *list = last == ROOT ? &lt->head : &lt->after;
		size_t at = 0;
		if (last != ROOT)
			while (at < list->len && list->data[at].depth != 0) at++;
		if (at < list->len) {
			ShclVecLead moved = {0};
			for (size_t k = at; k < list->len; k++) ShclVecLead_push(&d->arena, &moved, list->data[k]);
			for (size_t k = 0; k < d->orphans.len; k++) ShclVecLead_push(&d->arena, &moved, d->orphans.data[k]);
			d->orphans = moved;
			list->len = at;
		}
	}
	restep_set_off(d, &d->orphans);
	ShclTrivia *rt = NODE(d, ROOT).trivia;
	if (rt && rt->head.len) {
		rt->head.data[0].blank_before = 0;
	} else if (kids.len) {
		ShclNode *n = &NODE(d, kids.data[0]);
		if (n->trivia && n->trivia->leading.len) n->trivia->leading.data[0].blank_before = 0;
		else n->blank_before = 0;
	} else if (d->orphans.len) {
		d->orphans.data[0].blank_before = 0;
	}
}

/* Where nodes sit in their parents' lists, for a loop that asks about many: a walk of the list for each made a load or a remove quadratic (2026122219521686). Walks until that costs as much as the table, so one question stays cheap. The table is in scratch. A caller that changes a list calls place_forget. */
typedef struct { size_t *at; unsigned char *seen; size_t walked; } ShclPlaces;

static void place_index(shcl_doc *d, ShclPlaces *pl, size_t p) {
	if (!pl->at) {
		size_t nn = d->nodes.len;
		pl->at = (size_t *)arena_alloc(&d->scratch, nn * sizeof *pl->at);
		pl->seen = (unsigned char *)arena_alloc(&d->scratch, nn);
		for (size_t k = 0; k < nn; k++) pl->at[k] = NIL;
		memset(pl->seen, 0, nn);
	}
	if (pl->seen[p]) return;
	pl->seen[p] = 1;
	const ShclVecSize *kids = &NODE(d, p).children;
	for (size_t k = 0; k < kids->len; k++) pl->at[kids->data[k]] = k;
}

static void place_forget(ShclPlaces *pl, size_t p) {
	if (pl->seen) pl->seen[p] = 0;
}

/* The node's slot, or NIL when it's not in its parent's list. */
static size_t place_slot(shcl_doc *d, ShclPlaces *pl, size_t node) {
	size_t p = NODE(d, node).parent;
	if (p >= d->nodes.len) return NIL;
	const ShclVecSize *kids = &NODE(d, p).children;
	if (!pl->at) {
		pl->walked += kids->len;
		if (pl->walked < d->nodes.len) {
			for (size_t k = 0; k < kids->len; k++) if (kids->data[k] == node) return k;
			return NIL;
		}
	}
	place_index(d, pl, p);
	size_t k = pl->at[node];
	return k < kids->len && kids->data[k] == node ? k : NIL;
}

/* The first slot of p's list from k on that shcl_try_remove hasn't emptied. A
   slot it did has the next one to look at in at. */
static size_t place_next_kept(const shcl_doc *d, const ShclPlaces *pl, size_t p, size_t k) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	const ShclVecSize *kids = &NODE(d, p).children;
	while (k < kids->len && NODE(d, kids->data[k]).parent == DEAD) {
		size_t to = pl->at ? pl->at[kids->data[k]] : 0;
		k = to > k ? to : k + 1;
	}
	return k;
}

/* The lines above a node filed as a reload files them: a run a blank sets
   off from it is the one above's. A no-op for a node not in its parent's
   list. In a loop, with one pl for all of it. */
static void refile_by(shcl_doc *d, size_t node, ShclPlaces *pl) {
	size_t k = place_slot(d, pl, node);
	if (k == NIL) return;
	size_t p = NODE(d, node).parent;
	refile_pair(d, k ? NODE(d, p).children.data[k - 1] : p, node);
}
static void refile(shcl_doc *d, size_t node) {
	ShclPlaces pl = {0};
	refile_by(d, node, &pl);
}

/* The lines between every 2 children filed again as a reload files them,
   once the settle wrote kept lines as comments, which a run a blank sets off
   can now take in. */
static void refile_all(shcl_doc *d) {
	ShclVecSize stack = {0};
	ShclVecSize_push(&d->scratch, &stack, ROOT);
	while (stack.len) {
		size_t n = stack.data[--stack.len];
		settle_pairs(d, n, 0);
		const ShclVecSize *kids = &NODE(d, n).children;
		for (size_t k = 0; k < kids->len; k++) ShclVecSize_push(&d->scratch, &stack, kids->data[k]);
	}
	settle_first_blank(d);
}

static int size_cmp(const void *pa, const void *pb) {
	size_t x = *(const size_t *)pa, y = *(const size_t *)pb;
	return x < y ? -1 : x > y;
}
/* How many levels past its place a pending line is written: the place's own
   level for a comment no deeper than base, the place's own indent, which also
   starts a new chain; for a deeper one, one level under the nearest comment
   before it whose indent its own extends, level with one it equals, or at the
   place's level when there is none. depth_chain holds those comments' indents
   with their depths, innermost last. A field line kept for its value or name
   goes by the same rule over held_chain, the kept lines before it: it holds
   its level on a reload, so it goes deeper only under one of those, which a
   reload holds open for it. That line then takes its place in depth_chain at
   its own level, so a comment nests under it too (2026100218185700). A
   misplaced line, which has its own indent, sits at the place's level and
   leaves both alone. */
static size_t chain_depth(ShclParser *P, ShclVecDepth *chain, ShclStr base, ShclStr indent);
static size_t comment_depth(ShclParser *P, ShclStr base, ShclStr text, ShclStr indent) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	if (text.n && (text.p[0] == ' ' || text.p[0] == '\t')) return 0;
	if (text.n && text.p[0] == '#') return chain_depth(P, &P->depth_chain, base, indent);
	size_t depth = chain_depth(P, &P->held_chain, base, indent);
	/* It is written at its own level, so on a reload nothing at that level or
	   deeper is left for a comment after it to nest under. */
	ShclVecDepth *chain = &P->depth_chain;
	while (chain->len) {
		const ShclDepthEnt *top = &chain->data[chain->len - 1];
		if (top->depth < depth && indent.n > top->indent.n && (top->indent.n == 0 || memcmp(indent.p, top->indent.p, top->indent.n) == 0)) break;
		chain->len--;
	}
	ShclDepthEnt e; e.indent = indent; e.depth = depth;
	ShclVecDepth_push(P->tmp, chain, e);
	return depth;
}

/* comment_depth() over one chain. */
static size_t chain_depth(ShclParser *P, ShclVecDepth *chain, ShclStr base, ShclStr indent) {
	ShclDepthEnt e; e.indent = indent; e.depth = 0;
	if (!(indent.n > base.n && (base.n == 0 || memcmp(indent.p, base.p, base.n) == 0))) {
		chain->len = 0;
		ShclVecDepth_push(P->tmp, chain, e);
		return 0;
	}
	while (chain->len) {
		const ShclDepthEnt *top = &chain->data[chain->len - 1];
		if (s_eq(top->indent, indent)) return top->depth;
		if (indent.n > top->indent.n && (top->indent.n == 0 || memcmp(indent.p, top->indent.p, top->indent.n) == 0)) break;
		chain->len--;
	}
	e.depth = chain->len ? chain->data[chain->len - 1].depth + 1 : 0;
	ShclVecDepth_push(P->tmp, chain, e);
	return e.depth;
}

/* A pending line kept for what it says, not for where it sits: neither a
   comment nor a misplaced line, which has its own indent. */
static int is_field(ShclStr text) {
	return !(text.n && (text.p[0] == '#' || text.p[0] == ' ' || text.p[0] == '\t'));
}

/* Hand pending leading comments (and this line's trailing one) to a node.
   First trailing wins; a later one demotes to leading so nothing is lost.
   Comment text is stored verbatim, so pending and trailing alike are slices
   of the retained input copy - nothing to duplicate. */
static void attach_trivia(ShclParser *P, size_t node, ShclStr indent, ShclStr trailing) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclArena *a = &P->d->arena;
	if (P->pending.len) {
		ShclTrivia *t = triv_mut(a, &NODE(P->d, node));
		P->depth_chain.len = 0;
		P->held_chain.len = 0;
		for (size_t k = 0; k < P->pending.len; k++) {
			const ShclPend *p = &P->pending.data[k];
			ShclVecLead_push(a, &t->leading, lead_at(p->text, p->blank_before, comment_depth(P, indent, p->text, p->indent), p->line));
		}
		P->pending.len = 0;
		P->pend_marks.len = 0;
	}
	if (trailing.n) {
		ShclTrivia *t = triv_mut(a, &NODE(P->d, node));
		if (t->trailing.n == 0) t->trailing = trailing;
		else ShclVecLead_push(a, &t->leading, lead_plain(trailing));
	}
}

/* Comments written deeper than the incoming line belong to the block they sit
   in, not to the next binding: hang each on the deepest node whose bound
   indent prefixes the comment's, among the levels the incoming line is
   closing. Written at that node's own level the comment trails it (`after`);
   written deeper it sits inside the node's block (`inside`) - so a header
   whose children are all commented still owns them at their depth. Runs
   before the incoming line resolves (and at end of parse with the empty
   indent, so tail comments keep their block). */
static void hang_deeper_pending(ShclParser *P, ShclStr new_indent) {
	if (P->pending.len == 0) return;
	ShclArena *a = &P->d->arena;
	/* Only entries above the last mark at or under this indent can hang. */
	while (P->pend_marks.len && P->pend_marks.data[P->pend_marks.len - 1].indent_len > new_indent.n) P->pend_marks.len--;
	size_t w = P->pend_marks.len ? P->pend_marks.data[P->pend_marks.len - 1].end : 0;
	const size_t start = w;
	/* A comment never goes ahead of the one written before it. Once one stays
	   for the incoming line every later one stays too, and one whose block
	   would be written out before the last one's goes there with it instead.
	   What sits before w stays, so no comment after it can hang. A kept field
	   line is the exception below. */
	int kept = w > 0;
	/* Where the last comment went: stack index, node, at its own level. */
	size_t last_si = (size_t)-1, last_node = 0; int last_own = 0;
	size_t last_field_si = (size_t)-1; int last_field_own = 0;
	P->depth_chain.len = 0;
	P->held_chain.len = 0;
	for (size_t k = w; k < P->pending.len; k++) {
		ShclPend p = P->pending.data[k];
		/* A kept field line goes to the block it sits in whatever stays
		   before it, since that block is its parent on a reload. Comments
		   give way to it. */
		int field = is_field(p.text);
		if ((!kept || field) && p.ceiling > new_indent.n) {
			/* A level shallower than the incoming line stays open and may
			   still gain children, so a comment must not hang there - it
			   would emit below the child; keep it pending instead. */
			size_t si = (size_t)-1, target = (size_t)-1; int at_own_level = 0;
			for (size_t ii = P->stack.len; ii-- > 0;) {
				ShclStr ind = P->stack.data[ii].indent; size_t n = P->stack.data[ii].node;
				if (n != ROOT && n != DEAD && n != UNOPENED && n != LAZY && ind.n >= new_indent.n && p.indent.n >= ind.n && memcmp(p.indent.p, ind.p, ind.n) == 0) {
					/* A list element's column is an entry with the list's node on
					   the list's own entry. It is inside the list, not its level. */
					int column = ii > 0 && P->stack.data[ii - 1].node == n;
					si = ii; target = n; at_own_level = ind.n == p.indent.n && !column; break;
				}
			}
			/* A root node's trailing comment emits at column zero, which is
			   exactly how the document's own trailing comment is written, so
			   keeping the two apart here made a merge depend on whether the
			   layer had been formatted first. Let it orphan, the way a reload
			   of this document's own output reads it. A comment deeper than the
			   node keeps an indent of its own and comes back where it was, so
			   it still hangs. */
			if (target != (size_t)-1 && (!at_own_level || NODE(P->d, target).parent != ROOT)) {
				/* A deeper block is written out first, and a block's inside
				   comments before its after ones. */
				if (last_si != (size_t)-1 && !field && (si > last_si || (si == last_si && !at_own_level && last_own))) { si = last_si; target = last_node; at_own_level = last_own; }
				if (si != last_si || at_own_level != last_own) P->depth_chain.len = 0;
				last_si = si; last_node = target; last_own = at_own_level;
				/* A kept line's parent goes to the same block it does, whatever
				   block the comments between them went to. */
				if (field && (si != last_field_si || at_own_level != last_field_own)) { P->held_chain.len = 0; last_field_si = si; last_field_own = at_own_level; }
				ShclStr base = P->stack.data[si].indent;
				ShclTrivia *t = triv_mut(a, &NODE(P->d, target));
				ShclVecLead *list = at_own_level ? &t->after : &t->inside;
				/* The comments that stayed right above it go along, so the two
				   keep their order and a save can keep both lines. */
				if (field) {
					size_t from = w;
					while (from > start && P->pending.data[from - 1].text.n && P->pending.data[from - 1].text.p[0] == '#') from--;
					for (size_t q = from; q < w; q++) {
						const ShclPend *c = &P->pending.data[q];
						ShclVecLead_push(a, list, lead_at(c->text, c->blank_before, comment_depth(P, base, c->text, c->indent), c->line));
					}
					w = from;
					kept = w > 0;
				}
				ShclVecLead_push(a, list, lead_at(p.text, p.blank_before, comment_depth(P, base, p.text, p.indent), p.line));
				continue;
			}
		}
		kept = 1;
		if (p.ceiling > new_indent.n) p.ceiling = new_indent.n;
		P->pending.data[w++] = p;
	}
	P->pending.len = w;
	if (P->pend_marks.len && P->pend_marks.data[P->pend_marks.len - 1].indent_len == new_indent.n) P->pend_marks.data[P->pend_marks.len - 1].end = w;
	else { ShclPendMark m; m.end = w; m.indent_len = new_indent.n; ShclVecPendMark_push(P->tmp, &P->pend_marks, m); }
}

/* Where a line at an indent sits, without moving anything: found says a
   parent was found (0 is resolve_parent's refusal), and the stack is cut back
   to `to`, or, with push, past a skipped line's column (to, when held) before
   this one's is pushed. The emitter runs it on its model of the stack a reload
   will have. */
typedef struct { int found; size_t parent; int push; int held; size_t to; } ShclLocated;

/* Which open level this indent belongs to, walking down from the top. Equal
   to a level is its sibling. Deeper than a level is its child, unless a level
   opened under that one is still open, in which case the line falls between
   the two. Anything else is a recoverable error. */
static ShclLocated locate_in(const ShclStackEnt *stack, size_t len, ShclStr indent) {
	ShclLocated r; memset(&r, 0, sizeof r);
	for (size_t ii = len; ii-- > 0;) {
		ShclStr ind = stack[ii].indent; size_t node = stack[ii].node;
		if (s_eq(ind, indent)) {
			/* Back at a skipped line's column: refused the same way. */
			if (node == UNOPENED) { r.to = ii + 1; return r; }
			/* Sibling of stack[ii]: its parent is the entry below it. Keep the
			   sentinel; a top-level line resolves to ROOT. */
			size_t parent = (ii == 0) ? ROOT : stack[ii - 1].node;
			r.found = 1; r.parent = parent == UNOPENED ? DEAD : parent; r.to = ii ? ii : 1;
			return r;
		}
		if (indent.n > ind.n && (ind.n == 0 || memcmp(indent.p, ind.p, ind.n) == 0)) {
			/* A skipped line's unopened level sits on top without opening
			   anything, so it does not count as a level in between. */
			if (ii + 1 < len && stack[ii + 1].node != UNOPENED) break;
			r.found = 1; r.parent = node == UNOPENED ? DEAD : node; r.to = ii + 1;
			return r;
		}
		if (node == UNOPENED) { r.to = ii; r.held = 1; }
	}
	/* Skipped, but it holds its own column: whatever is written deeper is
	   skipped with it, and a line back at it is refused the same way instead
	   of binding one level up. It closes nothing, so a later line that matches
	   a level open before it still binds there, as in 2.0.0. The hold ends at
	   the first line neither under it nor at it, this one included, which
	   keeps one on the stack at most. */
	r.push = 1;
	return r;
}

/* resolve_parent() without moving anything. */
static ShclLocated locate(const ShclParser *P, ShclStr indent) { return locate_in(P->stack.data, P->stack.len, indent); }

/* found is locate() on the same indent, which the line loop has already
   asked. */
static int resolve_parent(ShclParser *P, ShclStr indent, ShclLocated found, size_t *out) {
	if (found.push) {
		if (found.held) P->stack.len = found.to;
		ShclStackEnt se; se.indent = indent; se.node = UNOPENED; ShclVecStack_push(P->tmp, &P->stack, se);
	} else {
		P->stack.len = found.to;
	}
	/* Set either way: an older gcc cannot see that no caller reads it on a miss. */
	*out = found.found ? found.parent : ROOT;
	return found.found;
}

/* What became of a line the parser did not bind whole. Only the funnel
   (p_refuse) reads it; the count and the level follow from it. */
typedef enum {
	OUT_VALUE_DROPPED, /* the line binds; a value on it has nowhere to go and is gone */
	OUT_RETAINED,      /* content-malformed: kept verbatim as trivia and written back in place */
	OUT_DROPPED,       /* read but not applicable here; re-emitted it could bind elsewhere, so it is gone and counts */
	OUT_STOPPED        /* the parse stopped before this line; the rest was never read */
} ShclOutcomeKind;
typedef struct { ShclOutcomeKind kind; ShclStr text; int blank_before; const ShclStr *rest; size_t nrest; } ShclOutcome;
static ShclOutcome out_kind(ShclOutcomeKind kind) { ShclOutcome o; memset(&o, 0, sizeof o); o.kind = kind; return o; }
static ShclOutcome out_retained(ShclStr text, int blank_before) { ShclOutcome o = out_kind(OUT_RETAINED); o.text = text; o.blank_before = blank_before; return o; }
static ShclOutcome out_stopped(const ShclStr *rest, size_t nrest) { ShclOutcome o = out_kind(OUT_STOPPED); o.rest = rest; o.nrest = nrest; return o; }

/* The one exit for a line the parser does not bind whole. An arm says what
   became of the line and nothing else: the lost count and the level the line
   holds follow from the outcome here, so no arm can forget either. design.md's
   outcome table gives each code its row. */
static void p_refuse(ShclParser *P, size_t line, const char *code, ShclStr msg, ShclOutcome out, ShclStr indent) {
	p_err(P, line, code, msg);
	int holds = out.kind == OUT_RETAINED || out.kind == OUT_DROPPED;
	size_t n = 0;
	switch (out.kind) {
	case OUT_VALUE_DROPPED: case OUT_DROPPED:
		n = 1;
		break;
	case OUT_STOPPED:
		for (size_t r = 0; r < out.nrest; r++)
			if (s_trim_wsp(out.rest[r]).n) n++;
		break;
	case OUT_RETAINED: break;
	}
	P->d->lost += n;
	/* Which line that was, for the save that keeps lines. Its parse has no node
	   cap, so it never stops early. */
	if (P->d->track_dropped && (out.kind == OUT_VALUE_DROPPED || out.kind == OUT_DROPPED))
		ShclVecSize_push(&P->d->arena, &P->d->dropped, line);
	if (out.kind == OUT_RETAINED) {
		/* One retained outcome makes one pend, and each pend becomes one lead,
		   so right after a load kept_lines() equals this. An arm that files a
		   retained line nowhere breaks that, and the save gate then refuses
		   even a plain fmt --write, as it should. */
		P->d->kept_owed++;
		P->held++;
		/* A line kept as written never hangs on a block: its indent is not one
		   the output's levels are written with, so the block it would match
		   here is not the one it matches on a reload. It waits for the next
		   binding line, as do the pending lines after it. */
		ShclPend pd; pd.text = out.text; pd.indent = indent; pd.blank_before = out.blank_before; pd.line = line;
		pd.ceiling = out.text.n && (out.text.p[0] == ' ' || out.text.p[0] == '\t') ? 0 : indent.n;
		ShclVecPend_push(P->tmp, &P->pending, pd);
	}
	/* A refused line owns its indent, so what is written deeper is skipped
	   with it (E018). An indent that matched no level already holds an
	   unopened one, which refuses a sibling the same way; that one stays. */
	size_t top = P->stack.len - 1;
	if (holds && !(s_eq(P->stack.data[top].indent, indent) && P->stack.data[top].node == UNOPENED)) {
		ShclStackEnt se; se.indent = indent; se.node = DEAD; ShclVecStack_push(P->tmp, &P->stack, se);
	}
}

/* A line refused for where it sits rather than for what it says: E012, or
   E018 under one. Written back exactly as it was, it sits the same way on a
   reload, as long as its indent holds a space, since no level the emitter
   opens is written with one. A tab-only indent would bind there, and a line
   opening a raw block would take its body along, so those are dropped. An
   E018 line is kept only under a kept E012 one. rest is the trimmed line
   after its indent and any blanks. */
static void misplaced(ShclParser *P, size_t line, const char *code, ShclStr indent, ShclStr rest, int had_blank, int raw) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	int e012 = strcmp(code, "E012") == 0;
	int keep = 0;
	if (!raw) {
		if (e012) keep = indent.n && memchr(indent.p, ' ', indent.n) != NULL;
		else keep = P->has_kept_hold && indent.n > P->kept_hold.n && memcmp(indent.p, P->kept_hold.p, P->kept_hold.n) == 0;
	}
	if (keep) P->kept_any = 1;
	ShclStr msg;
	if (e012) {
		P->has_kept_hold = keep; P->kept_hold = keep ? indent : s_empty();
		msg = s_lit("indentation matches no open level");
	} else {
		msg = s_lit("parent line was skipped; line skipped");
	}
	if (!keep) { p_refuse(P, line, code, msg, out_kind(OUT_DROPPED), indent); return; }
	/* Both slice the retained input copy; they sit side by side unless blanks
	   holding a carriage return came between. */
	ShclStr text;
	if (indent.p + indent.n == rest.p) { text.p = indent.p; text.n = indent.n + rest.n; }
	else { ShclSB b = {0}; sb_putS(&P->d->arena, &b, indent); sb_putS(&P->d->arena, &b, rest); text = sb_S(&b); }
	p_refuse(P, line, code, msg, out_retained(text, had_blank), indent);
}

/* Diagnose a line written under a skipped line, and skip it too. Its own
   level stays dead so deeper lines go the same way. */
static void skip_under_dead(ShclParser *P, size_t line, ShclStr indent) {
	p_refuse(P, line, "E018", s_lit("parent line was skipped; line skipped"), out_kind(OUT_DROPPED), indent);
}

/* The single H002 wording site: the merge hint and the schema suppressor
   both come here, same discipline as h001_head. */
static ShclStr h002_head(ShclArena *a, ShclStr name) {
	ShclSB s = {0};
	sb_puts(a, &s, "merged with '"); sb_putS(a, &s, diag_name(a, name)); sb_puts(a, &s, "' at ");
	return sb_S(&s);
}
static uint64_t array_mark_hash(size_t node) { return fnv_dec(14695981039346656037ull, node); }
static size_t reent_get(const ShclParser *P, size_t node) {
	uint64_t h = array_mark_hash(node);
	for (ShclCMapEnt *e = cmap_first(&P->reent_at, h); e; e = cmap_next(e, h))
		if (P->reent_node.data[e->val] == node) return P->reent_line.data[e->val];
	return 0;
}
static void reent_set(ShclParser *P, size_t node, size_t line) {
	uint64_t h = array_mark_hash(node);
	for (ShclCMapEnt *e = cmap_first(&P->reent_at, h); e; e = cmap_next(e, h))
		if (P->reent_node.data[e->val] == node) { P->reent_line.data[e->val] = line; return; }
	cmap_put(P->tmp, &P->reent_at, h, P->reent_node.len);
	ShclVecSize_push(P->tmp, &P->reent_node, node); ShclVecSize_push(P->tmp, &P->reent_line, line);
}
static void hint_fold(ShclParser *P, size_t parent, size_t kept, size_t gone, int apart) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order, kept before gone as in fold_node_into
	size_t at = NODE(P->d, kept).line, line = NODE(P->d, gone).line;
	size_t rl = reent_get(P, parent);
	int cross_region = (rl != 0 && at < rl);
	if (at != line && (apart || cross_region)) {
		ShclSB m = {0};
		sb_putS(P->line, &m, h002_head(P->line, NODE(P->d, kept).name));
		sb_puts(P->line, &m, "line "); sb_put_u64(P->line, &m, at);
		sb_puts(P->line, &m, ", since lines with the same name and value combine");
		p_diag(P, line, SHCL_SEV_HINT, "H002", sb_S(&m));
		reent_set(P, kept, line);
	}
}
static void array_mark_set(ShclParser *P, ShclArrayMark mark) {
	uint64_t h = array_mark_hash(mark.node);
	for (ShclCMapEnt *e = cmap_first(&P->array_at, h); e; e = cmap_next(e, h))
		if (P->array_marks.data[e->val].node == mark.node) { P->array_marks.data[e->val] = mark; return; }
	cmap_put(P->tmp, &P->array_at, h, P->array_marks.len);
	ShclVecArrayMark_push(P->tmp, &P->array_marks, mark);
}
/* The node's mark, taken out of the map. */
static int array_mark_pop(ShclParser *P, size_t node, ShclArrayMark *mark) {
	uint64_t h = array_mark_hash(node);
	for (ShclCMapEnt *e = cmap_first(&P->array_at, h); e; e = cmap_next(e, h))
		if (P->array_marks.data[e->val].node == node) { *mark = P->array_marks.data[e->val]; cmap_del(&P->array_at, h, e->val); return 1; }
	return 0;
}

static int is_listed(const ShclParser *P, size_t node) {
	uint64_t h = array_mark_hash(node);
	for (ShclCMapEnt *e = cmap_first(&P->own->listed, h); e; e = cmap_next(e, h)) if (e->val == node) return 1;
	return 0;
}
/* True when another line gave nd the marked line's value too, so a field under that one opens beside it. */
static int mark_beside(const ShclArrayMark *m, const ShclNode *nd) { return m->line != nd->line || m->upto != (size_t)-1; }

/* Fold one pair, hinting the way a merge at parse time does (select_or_create):
   when the 2 were not next to each other, or sit under a hinted re-open
   (20260923 item 11). Returns where the loser's children start among the
   survivor's, not keyed there yet. */
/* A parse for v2_fold_scalars alone gets to the ones below. Not inlined, so a load's frames don't have their locals. */
static ShclPairNode *pair_node(ShclParser *P, size_t node) {
	ShclPairNode none; memset(&none, 0, sizeof none);
	ShclVecPairNode *v = &P->d->pairs->nodes;
	while (v->len <= node) ShclVecPairNode_push(&P->d->arena, v, none);
	return &v->data[node];
}
static int pair_wrote(const ShclPairs *q, size_t line) {
	size_t lo = 0, hi = q->wrote.len;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (q->wrote.data[mid].line < line) lo = mid + 1; else hi = mid;
	}
	return lo < q->wrote.len && q->wrote.data[lo].line == line;
}
static SHCL_NOINLINE void pair_fold(ShclParser *P, size_t kept, size_t gone) {
	size_t lists = pair_node(P, gone)->lists;
	pair_node(P, gone)->into = kept + 1; pair_node(P, gone)->lists = 0;
	pair_node(P, kept)->lists += lists;
}
/* After a line bound node: whether it's an array line, one read as a list included. */
static SHCL_NOINLINE int pair_bound(ShclParser *P, const ShclArrayMark *mark, int arrayed) {
	if (arrayed) pair_node(P, mark->node)->lists++;
	return arrayed || pair_wrote(P->d->pairs, mark->line);
}
/* Makes a scalar line's value a list, where the pass before had a list of it alone at the same path. A scalar there already is one the fold can't write, and the line is part of it. */
static SHCL_NOINLINE void pair_line(ShclParser *P, size_t parent, const ShclSegment *seg, ShclValue *v, size_t line) {
	shcl_doc *d = P->d;
	ShclPairs *q = d->pairs;
	if (v->kind != V_CELL) return;
	ShclStr name = seg->name, text = P->src_lines.data[line - 1];
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	lex_line(P->line, trim_wsp_end(s_slice(text, leading_ws(text).n, text.n)), ':', 0, SHCL_LEX_CURRENT, &tok);
	if (!one_plain(&tok)) return;
	uint64_t h = merge_hash(name, v);
	for (ShclCMapEnt *e = cmap_first(P->cmaps->data[parent], h); e; e = cmap_next(e, h))
		if (merge_eq(NODE(d, e->val).name, &NODE(d, e->val).value, name, v)) return;
	size_t np = 0, at = ROOT;
	for (size_t up = parent; up != ROOT; up = NODE(d, up).parent) np++;
	size_t *path = (size_t *)arena_alloc(P->line, (np + 1) * sizeof *path);
	np = 0;
	for (size_t up = parent; up != ROOT; up = NODE(d, up).parent) path[np++] = up;
	while (np) {
		size_t n = path[--np];
		ShclPairNode *pn = pair_node(P, n);
		if (pn->under != at + 1) { pn->under = at + 1; pn->was = pair_step(q, at, NODE(d, n).name, &NODE(d, n).value); }
		if (!pn->was) return;
		at = pn->was - 1;
	}
	ShclValue list = *v; list.kind = V_ARRAY;
	if (!pair_step(q, at, name, &list)) return;
	ShclPairLine w; w.line = line; w.at.parent = parent; w.at.name = s_dup(&d->arena, name); w.at.text = s_dup(&d->arena, v->els[0].text); w.with = emit_array(&d->arena, v->els, 1);
	ShclVecPairLine_push(&d->arena, &q->wrote, w);
	*v = list;
}

static size_t fold_pair(ShclParser *P, size_t parent, size_t kept, size_t gone, int apart) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order, kept before gone as in fold_node_into
	shcl_doc *d = P->d;
	hint_fold(P, parent, kept, gone, apart);
	if (d->pairs) pair_fold(P, kept, gone);
	size_t rl = reent_get(P, gone);
	if (rl && !reent_get(P, kept)) reent_set(P, kept, rl);
	ShclFoldRec f; f.node = kept; f.line = NODE(d, gone).line; f.blank = NODE(d, gone).blank_before;
	ShclVecFoldRec_push(P->tmp, &P->folded, f);
	size_t leads = triv_leading(&NODE(d, kept)).len;
	ShclArrayMark mark;
	if (array_mark_pop(P, gone, &mark)) {
		mark.node = kept; mark.leads += leads;
		mark.rec = mark.line == f.line ? P->folded.len - 1 : NIL;
		if (mark.upto != (size_t)-1) mark.upto += leads;
		if (mark.note != NIL) mark.note += leads;
		else if (triv_trailing(&NODE(d, kept)).n) mark.note = leads + triv_leading(&NODE(d, gone)).len; /* the fold puts it after the later one's leading lines */
		array_mark_set(P, mark);
	} else if (array_mark_pop(P, kept, &mark)) {
		if (mark.upto == (size_t)-1) mark.upto = leads;
		array_mark_set(P, mark);
	}
	if ((NODE(d, gone).star_list || is_listed(P, gone)) && !NODE(d, kept).star_list && !is_listed(P, kept))
		cmap_put(P->tmp, &P->own->listed, array_mark_hash(kept), kept);
	P->cmaps->data[gone] = NULL;
	P->dmaps->data[gone] = NULL;
	P->own->kin[gone].seq = NIL;
	close_holes(P, gone);
	size_t first = NODE(d, kept).children.len;
	fold_node_into(d, kept, gone);
	return first;
}

/* Open the field beside an array that keeps its value, and give it the array's level. */
static size_t open_beside(ShclParser *P, size_t node, size_t line) { // NOLINT(bugprone-easily-swappable-parameters): the array, then its line
	ShclStr name = NODE(P->d, node).name, name_src = node_authored(&NODE(P->d, node));
	size_t opened = select_or_create(P, NODE(P->d, node).parent, name, name_src, v_empty(), line);
	for (size_t k = P->stack.len; k-- > 0;)
		if (P->stack.data[k].node == node) { P->stack.data[k].node = opened; break; }
	return opened;
}

/* A field binds under an array line, which a field with lines under it
   cannot take (E028). The line is kept as written, written in place of the
   field's own, and the field is open with no value, as a line refused for its
   value alone opens it. When the line joined an earlier binding of the same
   value, that one keeps its value and the field opens on its own. Returns the
   field, which takes the level. */
static size_t array_under(ShclParser *P, size_t node) {
	shcl_doc *d = P->d;
	ShclArena *a = &d->arena;
	ShclArrayMark mark; memset(&mark, 0, sizeof mark);
	int marked = array_mark_pop(P, node, &mark);
	if (d->pairs && marked && pair_node(P, node)->lists && !pair_wrote(d->pairs, mark.line)) pair_node(P, node)->lists--;
	/* An earlier line under it took the bracket line, and what is left is the list's (2026122209534733). */
	if (!marked && is_listed(P, node)) return open_beside(P, node, NODE(d, node).line);
	size_t line = marked ? mark.line : NODE(d, node).line;
	if (line < 1 || line > P->src_lines.len) return node;
	ShclStr text = trim_wsp_start(trim_wsp_end(P->src_lines.data[line - 1]));
	p_err(P, line, "E028", s_lit("an array on a field with lines under it; the field takes one plain value or none"));
	d->kept_owed++;
	P->kept_arrays = 1;
	ShclTokens ttok; memset(&ttok, 0, sizeof ttok);
	tokenize(P->line, text, ':', 0, SHCL_RULES_CURRENT, &ttok);
	int noted = ttok.has_comment;
	if (marked && mark_beside(&mark, &NODE(d, node))) {
		/* The lines this one brought to the binding it joined go with it, and
		   so do its blank and its comment, which its kept text has. */
		int blank_before = mark.blank && mark.line != NODE(d, node).line;
		if (mark.rec != NIL) P->folded.data[mark.rec].blank = 0;
		ShclTrivia *t = triv_mut(a, &NODE(d, node));
		size_t end = min_sz(mark.upto, t->leading.len), at = min_sz(mark.leads, end);
		ShclVecLead moved = {0};
		for (size_t k = at; k < end; k++) if (!noted || k != mark.note) ShclVecLead_push(P->tmp, &moved, t->leading.data[k]);
		for (size_t k = end; k < t->leading.len; k++) t->leading.data[at + k - end] = t->leading.data[k];
		t->leading.len -= end - at;
		/* With no comment of its own, a later line's, and that line opened this field. */
		if (!noted && mark.note == NIL && mark.upto == (size_t)-1 && t->trailing.n) { ShclVecLead_push(P->tmp, &moved, lead_plain(t->trailing)); t->trailing = s_empty(); }
		if (noted && mark.note == NIL) t->trailing = s_empty();
		size_t opened = open_beside(P, node, line);
		ShclVecLead_push(P->tmp, &moved, lead_at(text, blank_before, 0, line));
		ShclTrivia *ot = triv_mut(a, &NODE(d, opened));
		for (size_t k = 0; k < moved.len; k++) ShclVecLead_push(a, &ot->leading, moved.data[k]);
		return opened;
	}
	ShclNode *nd = &NODE(d, node);
	uint64_t old_key = merge_hash(nd->name, &nd->value);
	uint64_t old_disp = disp_hash(nd->name, &nd->value);
	nd->value = v_empty();
	nd->src = s_empty();
	nd->src_set = 0;
	int blank_before = nd->blank_before;
	nd->blank_before = 0;
	ShclTrivia *t = triv_mut(a, nd);
	/* The first line's own comment is always the trailing one. With none of its own, that's a later line's (2026122209534589). */
	if (t->trailing.n && !noted) ShclVecLead_push(a, &t->leading, lead_plain(t->trailing));
	t->trailing = s_empty();
	ShclVecLead_push(a, &t->leading, lead_at(text, blank_before, 0, line));
	return remap_child(P, node, old_key, old_disp);
}

/* The index selector's step: picks the nth instance of the segment's name under *cur_io, or refuses the line (0). */
static int attach_index_seg(ShclParser *P, size_t *cur_io, const ShclSegment *seg, int is_last, const ShclValue *value_p, size_t line, ShclStr indent) {
	size_t cur = *cur_io; ShclValue value = *value_p;
	size_t found = (size_t)-1, nth = 0; ShclVecSize ch = NODE(P->d, cur).children;
	for (size_t k = 0; k < ch.len; k++) {
		size_t c = ch.data[k];
		if (kin_gone(P, c) || !s_eq(NODE(P->d, c).name, seg->name)) continue;
		if (nth == seg->sel.index) { found = c; break; }
		nth++;
	}
	if (found != (size_t)-1) {
		if (P->d->pairs && P->d->pairs->wrote.len && NODE(P->d, found).line >= P->d->pairs->wrote.data[0].line) P->d->pairs->index = 1;
		/* A bare number picks by position, so where another instance
		   has it as its value, that may be the one meant (H010). */
		ShclSB nb = {0}; sb_put_u64(P->line, &nb, seg->sel.index);
		size_t named = find_by_value(P, cur, seg->name, sb_S(&nb));
		if (named != (size_t)-1 && named != found) {
			ShclSB m = {0};
			sb_puts(P->line, &m, "index "); sb_putS(P->line, &m, sb_S(&nb));
			sb_puts(P->line, &m, " picks a '"); sb_putS(P->line, &m, diag_name(P->line, seg->name));
			sb_puts(P->line, &m, "' by position, not the one whose value is "); sb_putS(P->line, &m, sb_S(&nb));
			sb_puts(P->line, &m, "; write (\""); sb_putS(P->line, &m, sb_S(&nb)); sb_puts(P->line, &m, "\") to pick that one by value");
			p_diag(P, line, SHCL_SEV_HINT, "H010", sb_S(&m));
		}
		cur = found;
		/* A field through an index onto an array line goes as one on
		   the line under `srv(0):` does (E028). */
		if (!is_last && !NODE(P->d, cur).star_list && NODE(P->d, cur).value.kind == V_ARRAY) cur = array_under(P, cur);
	} else {
		/* index_miss keeps a parsed line with one first (E003). */
		ShclSB m = {0}; sb_puts(P->line, &m, "no instance "); sb_put_u64(P->line, &m, seg->sel.index); sb_puts(P->line, &m, " of '"); sb_putS(P->line, &m, diag_name(P->line, seg->name)); sb_putc(P->line, &m, '\'');
		p_refuse(P, line, "E003", sb_S(&m), out_kind(OUT_DROPPED), indent); return 0;
	}
	/* Same as the value selector: the instance is already chosen, so a
	   trailing value has nowhere to bind. */
	if (is_last && !v_is_empty(&value)) {
		ShclSB m = {0}; sb_puts(P->line, &m, "value after selector on '"); sb_putS(P->line, &m, diag_name(P->line, seg->name)); sb_puts(P->line, &m, "' ignored");
		p_refuse(P, line, "E002", sb_S(&m), out_kind(OUT_VALUE_DROPPED), indent);
	}
	*cur_io = cur;
	return 1;
}

/* A path step with no selector: the child of that name with the line's value, or for a step before the last, NULL, with none. */
static SHCL_NOINLINE size_t bind_name(ShclParser *P, size_t parent, const ShclSegment *seg, const ShclValue *value, size_t line) {
	ShclValue v = value ? *value : v_empty();
	if (value && P->d->pairs) pair_line(P, parent, seg, &v, line);
	return select_or_create(P, parent, seg->name, seg->name_src, v, line);
}
static int attach_path(ShclParser *P, size_t parent, ShclSegment *segs, size_t nsegs, ShclValue value, size_t line, ShclStr indent, size_t *out) {
	ShclArena *a = &P->d->arena;
	close_list(P);
	if (parent != ROOT && !NODE(P->d, parent).star_list && NODE(P->d, parent).value.kind == V_ARRAY) parent = array_under(P, parent);
	/* Nesting cap: parent depth plus the segments this line adds. Checked
	   before any node is created so a rejected line leaves nothing behind. */
	size_t parent_depth = 0;
	for (size_t up = parent; up != ROOT; up = NODE(P->d, up).parent) parent_depth++;
	if (parent_depth + nsegs > SHCL_MAX_DEPTH) {
		ShclSB m = {0}; sb_puts(P->line, &m, "nesting deeper than "); sb_put_u64(P->line, &m, SHCL_MAX_DEPTH); sb_puts(P->line, &m, " levels; line skipped");
		p_refuse(P, line, "E016", sb_S(&m), out_kind(OUT_DROPPED), indent);
		return 0;
	}
	size_t cur = parent;
	for (size_t i = 0; i < nsegs; i++) {
		const ShclSegment *seg = &segs[i];
		int is_last = (i + 1 == nsegs);
		switch (seg->sel.tag) {
		case SEL_VALUE: {
			/* Same display predicate resolution uses, so a selector also
			   selects an array-valued instance instead of
			   creating a spurious second one - via the dmaps accelerator (the
			   inline spelling was quadratic in siblings without it). Create
			   only when nothing matches. */
			size_t found = find_by_value(P, cur, seg->name, seg->sel.value);
			if (found != (size_t)-1) {
				cur = found;
			} else {
				ShclValue disc; memset(&disc, 0, sizeof disc); disc.kind = V_CELL;
				ShclElement *e = (ShclElement *)arena_alloc(a, sizeof(ShclElement));
				*e = new_scalar(s_keep(a, P->src, seg->sel.value));
				disc.els = e; disc.nels = 1;
				cur = select_or_create(P, cur, seg->name, seg->name_src, disc, line);
			}
			if (is_last && !v_is_empty(&value)) {
				ShclSB m = {0}; sb_puts(P->line, &m, "value after selector on '"); sb_putS(P->line, &m, diag_name(P->line, seg->name)); sb_puts(P->line, &m, "' ignored");
				p_refuse(P, line, "E002", sb_S(&m), out_kind(OUT_VALUE_DROPPED), indent);
			}
			break;
		}
		case SEL_INDEX:
			if (!attach_index_seg(P, &cur, seg, is_last, &value, line, indent)) return 0;
			break;
		case SEL_WILDCARD: /* name_fault keeps a parsed line with one first (E004) */
			p_refuse(P, line, "E004", s_lit("wildcard selector is query-only"), out_kind(OUT_DROPPED), indent); return 0;
		case SEL_NONE: {
			size_t seg_parent = cur;
			size_t before = P->d->nodes.len;
			cur = bind_name(P, cur, seg, is_last ? &value : NULL, line);
			/* Two separately-written bindings just combined: legal (the
			   merge rule), but only the parser can see it happened, so
			   say so. Adjacent re-mentions (still the newest binding at
			   this scope) and selector/path-intermediate merges stay
			   silent - those are the deliberate redundant-path idiom.
			   Under a hinted container the newest-child pass does not
			   apply to children the earlier region wrote: those merges
			   combine the same two regions, so every level reports. */
			if (is_last && cur < before && NODE(P->d, cur).line != line) {
				ShclVecSize sib = NODE(P->d, seg_parent).children;
				int non_last = (sib.len == 0 || sib.data[sib.len - 1] != cur);
				size_t rl = reent_get(P, seg_parent);
				int cross_region = (rl != 0 && NODE(P->d, cur).line < rl);
				if (non_last || cross_region) {
					ShclSB m = {0};
					sb_putS(P->line, &m, h002_head(P->line, seg->name));
					sb_puts(P->line, &m, "line "); sb_put_u64(P->line, &m, NODE(P->d, cur).line);
					sb_puts(P->line, &m, ", since lines with the same name and value combine");
					p_diag(P, line, SHCL_SEV_HINT, "H002", sb_S(&m));
					reent_set(P, cur, line);
				}
			}
			break;
		}
		}
	}
	*out = cur; return 1;
}

/* The child of `cur` named `name` whose one plain value is the selector text
   (escapes applied), or (size_t)-1. */
static size_t find_by_value(ShclParser *P, size_t cur, ShclStr name, ShclStr text) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclStr want = text;
	uint64_t hd = disp_hash_text(name, want);
	size_t found = (size_t)-1;
	/* Ownership in dmaps is by hash alone, so the one candidate is verified
	   exactly against the arena; a failed verify is a miss. */
	{
		ShclCMapEnt *e = cmap_first(P->dmaps->data[cur], hd);
		if (e && s_eq(NODE(P->d, e->val).name, name)
			&& s_eq(disp_key(P->line, &NODE(P->d, e->val).value), want))
			found = e->val;
	}
	/* The accelerator keeps just the first same-display child, which may be
	   a raw block where the selector wants the scalar. */
	if (found != (size_t)-1 && !single_scalar(&NODE(P->d, found).value)) {
		found = (size_t)-1;
	}
	/* A scalar child with this text is exactly the one-element value the
	   merge map is keyed on, so ask that map: a scan of every sibling was the
	   same answer, quadratic on the create path. Nothing here is kept, so
	   the probe value lives on the stack. */
	if (found == (size_t)-1) {
		ShclElement el = new_scalar(want);
		ShclValue disc; memset(&disc, 0, sizeof disc);
		disc.kind = V_CELL; disc.els = &el; disc.nels = 1;
		uint64_t h = merge_hash(name, &disc);
		for (ShclCMapEnt *e = cmap_first(P->cmaps->data[cur], h); e; e = cmap_next(e, h))
			if (merge_eq(NODE(P->d, e->val).name, &NODE(P->d, e->val).value, name, &disc)) { found = e->val; break; }
	}
	return found;
}

/* Consume raw-block content after an opening fence. Returns the value; *next
   gets the next line index. The closing fence's indent is stripped from each
   content line (the opening line's when the block never closes); the rest is
   content. */
static ShclValue consume_raw(ShclParser *P, const ShclStr *lines, size_t nlines, size_t i, size_t open_line, ShclStr open_indent, ShclFence fence, size_t *next) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclArena *a = &P->d->arena;
	unsigned char ch = fence.ch; size_t len = fence.len; ShclStr info = fence.info;
	ShclVecS content = {0}; int closed = 0; /* line list: parse-lifetime temporary */
	ShclStr nest = open_indent;
	while (i < nlines) {
		if (is_fence_close(lines[i], ch, len)) {
			/* The closing fence's indent is the nesting; everything a content
			   line has past it is content, so a body whose lines all
			   share an indent keeps it (a writer-built block depends on that). */
			nest = leading_ws(lines[i]);
			closed = 1; i++; break;
		}
		ShclVecS_push(P->tmp, &content, lines[i]); i++;
	}
	if (!closed) p_err(P, open_line, "E005", s_lit("unterminated raw block"));
	ShclSB out = {0};
	for (size_t k = 0; k < content.len; k++) {
		if (k) sb_putc(a, &out, '\n');
		sb_putS(a, &out, strip_common(content.data[k], nest));
	}
	ShclValue v; memset(&v, 0, sizeof v);
	v.kind = V_RAW;
	v.raw = (ShclRawVal *)arena_alloc(a, sizeof(ShclRawVal));
	v.raw->content = sb_S(&out); v.raw->info = info; v.raw->fence_char = ch; v.raw->fence_len = len;
	*next = i;
	return v;
}

/* A wildcard selector on a line that would bind (E004). Wrong wherever the
   line sits, so it is kept and re-diagnoses the same on a reload. */
static int wildcard_fault(ShclArena *a, const ShclTokens *tok, ShclStr s, ShclFault *f) {
	for (size_t i = 0; i < tok->nseg; i++)
		if (tok->segments[i].has_selector && selector_of(a, &tok->segments[i].selector, s).tag == SEL_WILDCARD)
			return fault_set(f, "E004", s_lit("wildcard selector is query-only"), 0);
	return 0;
}

/* The half of line_fault judged after the element cap: the value. A line
   past the cap is refused for that whatever its value (E021). A raw block's
   info string is not value text, so a fence line's value is not judged. */
static int value_side_fault(ShclArena *a, const ShclTokens *tok, ShclStr text, ShclFault *f) {
	if (array_fault(a, tok, f)) return 1;
	if (line_fence(a, tok, text).ok) return 0;
	return value_fault(a, tok, text, f);
}

/* Why a field line that scanned is refused: a path that does not read, a bare
   name that breaks the spelling rule, a malformed bracket array, a bare comma,
   or a value with an open quote, a bad escape, or whitespace or a quote in
   bare text. */
static int line_fault(ShclArena *a, const ShclTokens *tok, ShclStr text, ShclFault *f) {
	return name_fault(a, tok, text, f) || value_side_fault(a, tok, text, f);
}

/* A path segment a LAZY level can open: no index or wildcard selector, which
   could fail to place it. */
static int opens_as_written(const ShclSegment *seg) { return seg->sel.tag == SEL_NONE || seg->sel.tag == SEL_VALUE; }

/* True when a reload holds this kept line's level open (LAZY): a field line
   refused for its value alone, or a bare name that still reads, with a path
   that opens. */
/* A kept line that reads clean, so only where it sat refused it: 1 for a
   field line (E001), 2 for a `- ` item (E008), else 0. */
static int kept_for_place(ShclArena *a, ShclStr text) {
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	ShclFault f;
	if (is_item(text)) {
		tokenize_value(a, text, 1, SHCL_RULES_CURRENT, &tok);
		return item_fault(a, &tok, text, &f) ? 0 : 2;
	}
	if (!is_field_text(text)) return 0;
	tokenize(a, text, ':', 0, SHCL_RULES_CURRENT, &tok);
	/* An array line is settle_arrays()'s. */
	if (tok.has_array || !path_of(a, &tok, text).ok) return 0;
	return line_fault(a, &tok, text, &f) ? 0 : 1;
}

/* The path of a kept field line that reads clean and has an index in it,
   array or not, ok only then. A reload walks it over the instances written
   before it. */
static ShclPathScan indexed_path(ShclArena *a, ShclStr text) {
	ShclPathScan none; memset(&none, 0, sizeof none);
	if (!is_field_text(text)) return none;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(a, text, ':', 0, SHCL_RULES_CURRENT, &tok);
	ShclFault f;
	if (line_fault(a, &tok, text, &f)) return none;
	ShclPathScan scan = path_of(a, &tok, text);
	if (!scan.ok) return none;
	for (size_t k = 0; k < scan.segs.len; k++)
		if (scan.segs.data[k].sel.tag == SEL_INDEX) return scan;
	return none;
}

static int opens_later(ShclArena *a, ShclStr text) {
	if (!is_field_text(text)) return 0;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(a, text, ':', 0, SHCL_RULES_CURRENT, &tok);
	ShclPathScan scan = path_of(a, &tok, text);
	if (!scan.ok) return 0;
	for (size_t k = 0; k < scan.segs.len; k++)
		if (!opens_as_written(&scan.segs.data[k])) return 0;
	ShclFault f;
	return line_fault(a, &tok, text, &f) ? f.opens : tok.has_array;
}

/* A field line refused for its value alone holds its level open for what is
   written under it. Called right after the refusal pushed the line's level.
   A path that could not open, or would open past the nesting cap, leaves the
   level dead. */
static void hold_open(ShclParser *P, size_t parent, const ShclSegment *segs, size_t nsegs, size_t line, ShclStr indent) { // NOLINT(bugprone-easily-swappable-parameters): a count follows its array
	size_t at = P->stack.len - 1;
	if (!(P->stack.data[at].node == DEAD && s_eq(P->stack.data[at].indent, indent))) return;
	for (size_t k = 0; k < nsegs; k++)
		if (!opens_as_written(&segs[k])) return;
	while (P->lazies.len && P->lazies.data[P->lazies.len - 1].at >= at) P->lazies.len--;
	size_t depth = 0;
	if (parent == LAZY) {
		if (P->lazies.len) depth = P->lazies.data[P->lazies.len - 1].depth;
	} else {
		for (size_t up = parent; up != ROOT; up = NODE(P->d, up).parent) depth++;
	}
	if (depth + nsegs > SHCL_MAX_DEPTH) return;
	/* The segments live in the line's arena, which the next line resets. */
	ShclSegment *copy = (ShclSegment *)arena_alloc(P->tmp, (nsegs ? nsegs : 1) * sizeof(ShclSegment));
	for (size_t k = 0; k < nsegs; k++) {
		copy[k] = segs[k];
		copy[k].name = s_dup(P->tmp, segs[k].name);
		copy[k].name_src = s_dup(P->tmp, segs[k].name_src);
		copy[k].sel.value = s_dup(P->tmp, segs[k].sel.value);
	}
	P->stack.data[at].node = LAZY;
	ShclLazy lz; lz.at = at; lz.segs = copy; lz.nsegs = nsegs; lz.line = line; lz.indent = indent; lz.pend = P->pending.len; lz.depth = depth + nsegs;
	ShclVecLazy_push(P->tmp, &P->lazies, lz);
}

/* The node a path's first segment bound, from the one its last did. */
static size_t head_of(ShclParser *P, size_t node, size_t nsegs) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	for (size_t k = 1; k < nsegs; k++) node = NODE(P->d, node).parent;
	return node;
}

/* The first count pending lines become the node's leading lines, the lines
   inside its block after its children, its trailing lines, or the lines that
   open its block. */
static void give_pending(ShclParser *P, size_t node, ShclStr indent, size_t count, ShclSite site) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	if (!count) return;
	ShclArena *a = &P->d->arena;
	ShclTrivia *t = triv_mut(a, &NODE(P->d, node));
	ShclVecLead *list = site == SITE_INSIDE ? &t->inside : site == SITE_AFTER ? &t->after : site == SITE_HEAD ? &t->head : &t->leading;
	P->depth_chain.len = 0;
	P->held_chain.len = 0;
	for (size_t j = 0; j < count; j++) {
		const ShclPend *pn = &P->pending.data[j];
		ShclVecLead_push(a, list, lead_at(pn->text, pn->blank_before, comment_depth(P, indent, pn->text, pn->indent), pn->line));
	}
	memmove(P->pending.data, P->pending.data + count, (P->pending.len - count) * sizeof(ShclPend));
	P->pending.len -= count;
	for (size_t j = 0; j < P->pend_marks.len; j++) P->pend_marks.data[j].end = P->pend_marks.data[j].end > count ? P->pend_marks.data[j].end - count : 0;
	for (size_t j = 0; j < P->lazies.len; j++) P->lazies.data[j].pend = P->lazies.data[j].pend > count ? P->lazies.data[j].pend - count : 0;
}

/* The pending comments a blank sets off from the field line that just bound
   node go to the node written above it, as its trailing lines, or with none,
   to its parent as the lines that open its block. A dotted line is written as
   its last name, so that name's place decides. A line that joined an earlier
   node is written after the parent's last child. */
static void give_set_off(ShclParser *P, size_t node, size_t line, ShclStr indent, int blank) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	size_t n = P->pending.len;
	if (!n) return;
	unsigned char *comment = (unsigned char *)arena_alloc(P->tmp, n * 2);
	unsigned char *above = comment + n;
	for (size_t k = 0; k < n; k++) {
		const ShclPend *pn = &P->pending.data[k];
		comment[k] = pn->text.n && pn->text.p[0] == '#';
		above[k] = (unsigned char)pn->blank_before;
	}
	size_t cut = set_off(n, blank, comment, above);
	if (!cut) return;
	shcl_doc *d = P->d;
	size_t parent = NODE(d, node).parent;
	const ShclVecSize *kids = &NODE(d, parent).children;
	size_t up = NIL;
	if (NODE(d, node).line == line) {
		for (size_t k = kids->len; k-- > 0;)
			if (kids->data[k] == node) {
				while (k > 0 && kin_gone(P, kids->data[k - 1])) k--;
				if (k > 0) up = kids->data[k - 1];
				break;
			}
	} else if (kids->len) {
		up = kids->data[kids->len - 1];
	}
	if (up != NIL) give_pending(P, up, indent, cut, SITE_AFTER);
	else give_pending(P, parent, indent, cut, SITE_HEAD);
}

/* The node a line binds under: a LAZY level, and any LAZY one it sits under,
   opens here as an empty field, the way its line would have bound with
   nothing after the colon. Its own line and the comments before it go with
   it. */
static size_t open_lazy(ShclParser *P, size_t parent) {
	if (parent != LAZY) return parent;
	size_t top = P->stack.len - 1;
	size_t from = top;
	while (from > 1 && P->stack.data[from - 1].node == LAZY) from--;
	size_t node = P->stack.data[from - 1].node;
	for (size_t at = from; at <= top; at++) {
		size_t k = P->lazies.len;
		while (k > 0 && P->lazies.data[k - 1].at != at) k--;
		if (k == 0) break;
		ShclLazy lz = P->lazies.data[k - 1];
		memmove(&P->lazies.data[k - 1], &P->lazies.data[k], (P->lazies.len - k) * sizeof(ShclLazy));
		P->lazies.len--;
		/* hold_open let through only a path that opens. */
		size_t opened = 0;
		if (attach_path(P, node, lz.segs, lz.nsegs, v_empty(), lz.line, lz.indent, &opened)) node = opened;
		P->stack.data[at].node = node;
		size_t count = lz.pend < P->pending.len ? lz.pend : P->pending.len;
		give_pending(P, head_of(P, node, lz.nsegs), lz.indent, count, SITE_LEADING);
	}
	return node;
}

/* True when a line binding at parent would put a field under stacked items:
   the parent is a list, or a LAZY level held open under one. */
static int under_items(const ShclParser *P, size_t parent) {
	size_t node = parent;
	if (parent == LAZY) {
		size_t from = P->stack.len - 1;
		while (from > 1 && P->stack.data[from - 1].node == LAZY) from--;
		node = P->stack.data[from - 1].node;
	}
	return node < P->d->nodes.len && NODE(P->d, node).star_list;
}

/* The child named name with no value that select_or_create would select for
   a path step, without creating it, or -1. */
static size_t empty_child(ShclParser *P, size_t cur, ShclStr name) {
	ShclValue empty = v_empty();
	uint64_t h = merge_hash(name, &empty);
	for (ShclCMapEnt *e = cmap_first(P->cmaps->data[cur], h); e; e = cmap_next(e, h))
		if (merge_eq(NODE(P->d, e->val).name, &NODE(P->d, e->val).value, name, &empty)) return e->val;
	return (size_t)-1;
}

/* The child one path step selects under cur without creating it, or -1. */
static size_t found_step(ShclParser *P, size_t cur, const ShclSegment *seg) {
	if (cur >= P->d->nodes.len) return (size_t)-1;
	switch (seg->sel.tag) {
	case SEL_NONE: return empty_child(P, cur, seg->name);
	case SEL_VALUE: return find_by_value(P, cur, seg->name, seg->sel.value);
	case SEL_INDEX: {
		size_t nth = 0; ShclVecSize ch = NODE(P->d, cur).children;
		for (size_t k = 0; k < ch.len; k++) {
			size_t c = ch.data[k];
			if (kin_gone(P, c) || !s_eq(NODE(P->d, c).name, seg->name)) continue;
			if (nth == seg->sel.index) return c;
			nth++;
		}
		return (size_t)-1;
	}
	default: return (size_t)-1;
	}
}

/* The node array_under leaves a field under node to bind in, found without
   moving anything, or -1 when it would create one. */
static size_t array_opens(ShclParser *P, size_t node) {
	const ShclNode *nd = &NODE(P->d, node);
	if (node == ROOT || nd->star_list || nd->value.kind != V_ARRAY) return node;
	size_t empty = empty_child(P, nd->parent, nd->name);
	if (empty != (size_t)-1) return empty;
	uint64_t h = array_mark_hash(node);
	for (ShclCMapEnt *e = cmap_first(&P->array_at, h); e; e = cmap_next(e, h)) {
		const ShclArrayMark *m = &P->array_marks.data[e->val];
		if (m->node != node) continue;
		return mark_beside(m, nd) && m->line >= 1 && m->line <= P->src_lines.len ? empty : node;
	}
	return is_listed(P, node) ? empty : node;
}

/* The node a line binds under, found without opening it: a LAZY level, and
   any LAZY one it sits under, as open_lazy would open them. -1 when that
   would create one. */
static size_t held_node(ShclParser *P, size_t parent) {
	if (parent != LAZY) return parent;
	size_t from = P->stack.len - 1;
	while (from > 1 && P->stack.data[from - 1].node == LAZY) from--;
	size_t node = array_opens(P, P->stack.data[from - 1].node);
	for (size_t j = 0; j < P->lazies.len; j++) {
		const ShclLazy *lz = &P->lazies.data[j];
		if (lz->at < from) continue;
		for (size_t k = 0; k < lz->nsegs; k++) {
			if (node != (size_t)-1) node = found_step(P, node, &lz->segs[k]);
			if (node == (size_t)-1) return node;
			node = array_opens(P, node);
		}
	}
	return node;
}

/* True when a dotted path reaches stacked items through an index before its
   last segment, as `srv(0).tls: on` does after `srv:` and `- a`. Its field
   would go under the list, as the line under `srv(0):` would. Only an index
   selects a list, and it never creates, so a step that finds nothing ends the
   walk. */
static int through_items(ShclParser *P, size_t parent, const ShclSegment *segs, size_t nsegs) {
	if (nsegs == 0) return 0;
	int indexed = 0;
	for (size_t i = 0; i + 1 < nsegs; i++) indexed |= segs[i].sel.tag == SEL_INDEX;
	if (!indexed) return 0;
	size_t node = held_node(P, parent);
	if (node != (size_t)-1) node = array_opens(P, node);
	for (size_t i = 0; i + 1 < nsegs; i++) {
		if (node != (size_t)-1) node = found_step(P, node, &segs[i]);
		if (node == (size_t)-1) return 0;
		if (NODE(P->d, node).star_list) return 1;
		node = array_opens(P, node);
	}
	return 0;
}

/* The index segment of a line's path that selects no instance among those
   bound before it (E003), walked as attach_path will walk it, creating
   nothing: its position, or nsegs for none. A step that would create a field
   leaves every index after it nothing to select. Judged before anything
   opens, so a kept line opens none of its path's fields. */
static size_t index_miss(ShclParser *P, size_t parent, const ShclSegment *segs, size_t nsegs) {
	int indexed = 0;
	for (size_t i = 0; i < nsegs; i++) indexed |= segs[i].sel.tag == SEL_INDEX;
	if (!indexed) return nsegs;
	size_t node = held_node(P, parent);
	if (node != (size_t)-1) node = array_opens(P, node);
	for (size_t i = 0; i < nsegs; i++) {
		size_t found = node == (size_t)-1 ? (size_t)-1 : found_step(P, node, &segs[i]);
		if (segs[i].sel.tag != SEL_INDEX) { node = found; continue; }
		if (found == (size_t)-1) {
			if (P->d->pairs && P->d->pairs->wrote.len) P->d->pairs->index = 1;
			return i;
		}
		node = i + 1 < nsegs ? array_opens(P, found) : found;
	}
	return nsegs;
}

/* Where the parse resumes after a refused field line. Every arm that skips one
   comes through here, so a skipped line whose value opens a raw block takes the
   body with it: read as lines, the body would bind or be refused line by line,
   and its closing fence would open a block that runs to the end of the file. A
   line whose path did not parse takes it too, when a fence follows its colon
   (line_fence). */
static size_t skip_field_line(ShclParser *P, const ShclStr *lines, size_t nlines, size_t i, ShclStr indent, const ShclTokens *tok, ShclStr rest) {
	ShclFence f = line_fence(P->tmp, tok, rest);
	if (!f.ok) return i + 1;
	size_t next;
	(void)consume_raw(P, lines, nlines, i + 1, i + 1, indent, f, &next);
	return next;
}

/* skip_field_line() for a line the refusal just kept: the body is kept too, on
   the end of the line's text, so a save writes it back under its line and the
   load still holds one kept line for it. As in a field's block, the closing
   fence's indent comes off each body line, and the body goes one level under
   the line when it is written. A block that never closed gets its closing
   fence, or whatever a save writes after it would read as its body. */
static size_t keep_body(ShclParser *P, const ShclStr *lines, size_t nlines, size_t i, ShclStr indent, const ShclTokens *tok, ShclStr rest) {
	ShclFence f = line_fence(P->tmp, tok, rest);
	if (!f.ok) return i + 1;
	size_t next;
	(void)consume_raw(P, lines, nlines, i + 1, i + 1, indent, f, &next);
	int closed = next > i + 1 && is_fence_close(lines[next - 1], f.ch, f.len);
	size_t body_end = closed ? next - 1 : next;
	ShclStr nest = closed ? leading_ws(lines[next - 1]) : indent;
	if (!P->pending.len) return next;
	ShclArena *a = &P->d->arena;
	ShclPend *last = &P->pending.data[P->pending.len - 1];
	ShclSB text = {0};
	sb_putS(a, &text, last->text);
	for (size_t k = i + 1; k < body_end; k++) { sb_putc(a, &text, '\n'); sb_putS(a, &text, strip_common(lines[k], nest)); }
	sb_putc(a, &text, '\n');
	if (closed) sb_putS(a, &text, s_trim_sp_tab(lines[next - 1]));
	else for (size_t k = 0; k < f.len; k++) sb_putc(a, &text, (char)f.ch);
	last->text = sb_S(&text);
	if (next > i + 1) { ShclVecSize_push(a, &P->d->ends, i + 1); ShclVecSize_push(a, &P->d->ends, next); }
	return next;
}

/* Returns the node the block ended up on ((size_t)-1 = no parent, diagnosed). */
static size_t bind_block(ShclParser *P, size_t parent, ShclValue value, size_t line, ShclStr indent) {
	if (parent == ROOT) { p_refuse(P, line, "E006", s_lit("raw block with no parent field"), out_kind(OUT_DROPPED), indent); return (size_t)-1; }
	close_list(P);
	if (v_is_empty(&NODE(P->d, parent).value)) {
		uint64_t old_key = merge_hash(NODE(P->d, parent).name, &NODE(P->d, parent).value);
		uint64_t old_disp = disp_hash(NODE(P->d, parent).name, &NODE(P->d, parent).value);
		NODE(P->d, parent).value = value;
		return remap_child(P, parent, old_key, old_disp);
	}
	ShclStr name = NODE(P->d, parent).name; ShclStr name_src = node_authored(&NODE(P->d, parent)); size_t gp = NODE(P->d, parent).parent;
	return select_or_create(P, gp, name, name_src, value, line);
}

/* True when the parent's stacked list already holds as many items as the
   caller's element cap allows, so another item line is refused (E021). */
static int list_full(ShclParser *P, size_t parent) {
	/* A held-open level has no node yet, and LAZY is past the node vector. */
	if (!P->max_elements || parent == ROOT || parent >= P->d->nodes.len) return 0;
	const ShclNode *nd = &NODE(P->d, parent);
	return nd->children.len == 0 && nd->star_list && nd->value.kind == V_ARRAY && nd->value.nels >= P->max_elements;
}
static void refuse_capped(ShclParser *P, size_t line, ShclStr indent) {
	ShclSB m = {0}; sb_puts(P->line, &m, "array longer than "); sb_put_u64(P->line, &m, P->max_elements); sb_puts(P->line, &m, " elements; line skipped");
	p_refuse(P, line, "E021", sb_S(&m), out_kind(OUT_DROPPED), indent);
}

/* One stacked-list item (`- scalar`) appends to the parent's array. */
static int add_star_element(ShclParser *P, size_t parent, const ShclTokens *tok, ShclStr text, size_t line, ShclStr indent) {
	ShclArena *a = &P->d->arena;
	ShclPiece piece = tok->elements[0];
	ShclElement el;
	if (!element_of(a, &piece, text, &el)) return 0; /* item_fault kept an empty one (E009) */
	ShclStr clash;
	int clashed = unit_clash(P->tmp, NODE(P->d, parent).name, el.text, &clash);
	/* Element cap: each element line past it is refused on its own, the way
	   any other bad element line is. Only a line that would join the list:
	   the item arm kept one under a field with a value (E011), cap or not. */
	if (list_full(P, parent)) { refuse_capped(P, line, indent); return 0; }
	ShclNode *node = &NODE(P->d, parent);
	if (node->value.kind == V_EMPTY) {
		close_list(P);
		P->star_open = 1; P->star_node = parent; P->star_key = merge_hash(node->name, &node->value); P->star_disp = disp_hash(node->name, &node->value);
		/* Seed capacity for geometric growth: a fresh full-size copy per `* `
		   line kept every discarded copy in the arena - quadratic memory. */
		ShclElement *arr = (ShclElement *)arena_alloc(a, 4 * sizeof(ShclElement)); arr[0] = el;
		node->value.kind = V_ARRAY; node->value.els = arr; node->value.nels = 1; node->value.cap_els = 4;
		node->star_list = 1;
	} else {
		/* The item arm kept any other value's item (E011). */
		if (!P->star_open || P->star_node != parent) {
			close_list(P);
			P->star_open = 1; P->star_node = parent; P->star_key = merge_hash(node->name, &node->value); P->star_disp = disp_hash(node->name, &node->value);
		}
		if (node->value.nels == node->value.cap_els) {
			size_t nc = node->value.cap_els ? node->value.cap_els * 2 : 4;
			ShclElement *arr = (ShclElement *)arena_alloc(a, nc * sizeof(ShclElement));
			memcpy(arr, node->value.els, node->value.nels * sizeof(ShclElement));
			node->value.els = arr; node->value.cap_els = nc;
		}
		node->value.els[node->value.nels++] = el;
	}
	if (clashed) p_diag(P, line, SHCL_SEV_HINT, "H005", clash);
	/* A kept element holds its column as a dropped one does, with the field as
	   that level's node: a line written deeper binds where it always did, and a
	   line back at the element's column is its sibling, where no level had been
	   opened there and every later sibling was E012 (20260918b item 28). */
	ShclStackEnt se; se.indent = indent; se.node = parent; ShclVecStack_push(P->tmp, &P->stack, se);
	return 1;
}

/* Lines waiting for the list item that just joined sat among the list's
   items, so they stay there, comments and kept lines alike. */
static void keep_among(ShclParser *P, size_t parent, ShclStr indent) {
	if (!P->pending.len) return;
	if (NODE(P->d, parent).value.kind != V_ARRAY) return;
	size_t before = NODE(P->d, parent).value.nels - 1;
	ShclArena *a = &P->d->arena;
	P->depth_chain.len = 0;
	P->held_chain.len = 0;
	for (size_t r = 0; r < P->pending.len; r++) {
		ShclPend pd = P->pending.data[r];
		ShclAmong am; am.before = before; am.lead = lead_make(pd.text, pd.blank_before, comment_depth(P, indent, pd.text, pd.indent));
		ShclVecAmong_push(a, &triv_mut(a, &NODE(P->d, parent))->among, am);
	}
	P->pending.len = 0;
	P->pend_marks.len = 0;
}

/* The single H001 wording site: the hint builder and the schema suppressor
   both come here, so the suppressor matches the exact head the builder
   emitted - never a re-parse of free prose. (The leaf name cannot ride on
   the diagnostic itself: consumers build diagnostics literally, so the field
   set is frozen.) */
static ShclStr h001_head(ShclArena *a, ShclStr name) {
	ShclSB s = {0};
	ShclStr shown = diag_name(a, name);
	sb_putc(a, &s, '\'');
	sb_putS(a, &s, shown);
	sb_puts(a, &s, "' repeats as a bare leaf - did you mean '");
	sb_putS(a, &s, shown);
	sb_puts(a, &s, ": ");
	return sb_S(&s);
}

/* The parse's diagnostics in line order, stable, so a hint found only after
   the pass (a fold, a repeated leaf) sits with its line and two on one line
   keep the order they were found in. qsort is not stable, and a late hint
   can sit far from its line, so a bottom-up merge through a scratch buffer.
   A list already in order, the usual case, costs one pass. */
static void diags_by_line(ShclArena *tmp, ShclVecDiag *v) {
	size_t n = v->len, i = 1;
	while (i < n && v->data[i - 1].line <= v->data[i].line) i++;
	if (i >= n) return;
	ShclDiag *src = v->data, *dst = (ShclDiag *)arena_alloc(tmp, n * sizeof *dst);
	for (size_t width = 1; width < n; width *= 2) {
		for (size_t lo = 0; lo < n; lo += 2 * width) {
			size_t mid = n - lo > width ? lo + width : n;
			size_t hi = n - mid > width ? mid + width : n;
			size_t l = lo, r = mid, k = lo;
			while (l < mid && r < hi) dst[k++] = src[r].line < src[l].line ? src[r++] : src[l++];
			while (l < mid) dst[k++] = src[l++];
			while (r < hi) dst[k++] = src[r++];
		}
		ShclDiag *t = src; src = dst; dst = t;
	}
	if (src != v->data) memcpy(v->data, src, n * sizeof *src);
}

/* The load's hint for a file whose stamp names a newer format than this one, a newer minor of this major included: H006. It reads the line the way shcl_read_format_version does, so the two never disagree. The number is quoted as written, leading zeros and all, since the read caps one too big for 32 bits. Only a stamp shcl wrote or a newer one counts, so no stamp names an older format, and H007, which named one, is no longer given (2026120908123388). The walk builds in the per-line arena and the hints one, both free before the first line. */
static void stamp_hint(ShclParser *P, ShclStr text) {
	ShclStamp st = format_line_read(P->line, P->hints, text);
	/* Read here, so the save's refusal and the hint come from one reading. */
	int newer = names_newer(st);
	P->d->newer = newer;
	if (newer) {
		ShclSB m = {0};
		sb_puts(P->line, &m, "the file names format "); sb_putS(P->line, &m, v_one_line_in(P->line, st.digits, "", ""));
		sb_puts(P->line, &m, ", newer than this reader's format ");
		sb_put_u64(P->line, &m, SHCL_FORMAT_MAJOR);
		sb_puts(P->line, &m, ".");
		sb_put_u64(P->line, &m, SHCL_FORMAT_MINOR);
		sb_puts(P->line, &m, ", so some lines may read differently than written");
		p_diag(P, st.line, SHCL_SEV_HINT, "H006", sb_S(&m));
	}
	arena_reset(P->line);
	arena_reset(P->hints);
}

/* Re-open lines by node, then line, for H009. */
static int reopen_cmp(const void *pa, const void *pb) {
	const ShclFoldRec *x = (const ShclFoldRec *)pa, *y = (const ShclFoldRec *)pb;
	if (x->node != y->node) return x->node < y->node ? -1 : 1;
	return x->line < y->line ? -1 : x->line > y->line;
}

/* The single H009 wording site for one child name, as the hint lists it and
   the suppressor matches it. */
static ShclStr h009_item(ShclArena *a, ShclStr name) {
	ShclSB s = {0};
	sb_putc(a, &s, '\'');
	sb_putS(a, &s, diag_name(a, name));
	sb_putc(a, &s, '\'');
	return sb_S(&s);
}

/* A block opened again by a line with no value, whose children then repeat
   ones from before it, gets H009 on that line too: 2 plain blocks became
   one. */
static void emit_repeated_leaf_hints(ShclParser *P) {
	ShclArena *a = &P->d->arena;
	/* Grouping bookkeeping (name buckets, member lists, joined displays) is
	   dead on return, so it lives in its own arena, freed here - built in the
	   document arena it cost several times the hints it found and could never
	   be given back. Only the hint messages go into the document arena. The
	   parse owns it rather than this frame, so an allocation failure - which
	   unwinds straight out of here - still has something to free it with. */
	ShclArena *tmp = P->hints;
	arena_guard(tmp, a->panic);
	/* The member list is made only when a name repeats. Nearly every name is
	   seen once, and a list per child was most of what this pass allocated. */
	typedef struct { size_t first; ShclVecSize nodes; } Group;
	typedef struct { ShclVecS names; ShclStr example; } Joined;
	/* Node -> the later lines that opened it again, each with no value, in the
	   parse's scratch, which outlives this pass. */
	ShclFoldRec *ro = NULL; size_t nro = 0, rk = 0;
	if (P->folded.len) {
		ro = (ShclFoldRec *)arena_alloc(P->tmp, P->folded.len * sizeof *ro);
		for (size_t k = 0; k < P->folded.len; k++) {
			ShclFoldRec f = P->folded.data[k];
			if (f.line != NODE(P->d, f.node).line && NODE(P->d, f.node).value.kind == V_EMPTY) ro[nro++] = f;
		}
		if (nro > 1) qsort(ro, nro, sizeof *ro, reopen_cmp);
	}
	for (size_t parent = 0; parent < P->d->nodes.len; parent++) {
		ShclVecSize ch = NODE(P->d, parent).children;
		size_t rlo = rk;
		while (rk < nro && ro[rk].node == parent) rk++;
		if (ch.len < 2) continue;
		/* p_diag copies the message out, so nothing from one parent is needed
		   by the next. */
		arena_reset(tmp);
		size_t nopen = 0; size_t *opens = NULL; Joined *joined = NULL;
		if (rk > rlo) {
			opens = (size_t *)arena_alloc(tmp, (rk - rlo) * sizeof *opens);
			for (size_t k = rlo; k < rk; k++)
				if (!nopen || opens[nopen - 1] != ro[k].line) opens[nopen++] = ro[k].line;
			joined = (Joined *)arena_alloc(tmp, nopen * sizeof *joined);
			memset(joined, 0, nopen * sizeof *joined);
		}
		ShclVecS names = {0}; Group *groups = NULL; size_t ngroups = 0, cgroups = 0;
		ShclCMap group_of; memset(&group_of, 0, sizeof group_of);
		for (size_t k = 0; k < ch.len; k++) {
			size_t c = ch.data[k]; ShclStr nm = NODE(P->d, c).name;
			uint64_t h = cmap_hash(nm, s_empty());
			size_t g = (size_t)-1;
			for (ShclCMapEnt *e = cmap_first(&group_of, h); e; e = cmap_next(e, h)) // a hit names an entry pushed beside it
				SHCL_ANALYZER_SKIP if (s_eq(names.data[e->val], nm)) { g = e->val; break; }
			if (g == (size_t)-1) {
				ShclVecS_push(tmp, &names, nm);
				if (ngroups == cgroups) { size_t nc = cgroups ? cgroups * 2 : 8; groups = (Group *)arena_grow(tmp, groups, cgroups, nc, sizeof(Group)); cgroups = nc; }
				memset(&groups[ngroups], 0, sizeof(Group)); groups[ngroups].first = c;
				cmap_put(tmp, &group_of, h, ngroups++);
			} else {
				Group *grp = &groups[g];
				if (grp->nodes.len == 0) ShclVecSize_push(tmp, &grp->nodes, grp->first);
				ShclVecSize_push(tmp, &grp->nodes, c);
			}
		}
		for (size_t gi = 0; gi < ngroups; gi++) {
			ShclVecSize grp = groups[gi].nodes;
			if (grp.len < 2) continue;
			int all_scalar = 1; size_t maxline = 0;
			for (size_t k = 0; k < grp.len; k++) {
				size_t c = grp.data[k];
				if (!(NODE(P->d, c).children.len == 0 && NODE(P->d, c).value.kind == V_CELL)) { all_scalar = 0; break; }
				if (NODE(P->d, c).line > maxline) maxline = NODE(P->d, c).line;
			}
			if (!all_scalar) continue;
			ShclSB m = {0}; sb_putS(tmp, &m, h001_head(tmp, names.data[gi])); sb_putc(tmp, &m, '[');
			for (size_t k = 0; k < grp.len && k < SHCL_DIAG_LIST_MAX; k++) { if (k) sb_puts(tmp, &m, ", "); sb_putS(tmp, &m, diag_value(tmp, &NODE(P->d, grp.data[k]).value)); }
			diag_list_end(tmp, &m, grp.len, "]'?");
			/* Spellings that fold to one name, in first-appearance order. */
			ShclVecS spell = {0};
			ShclCMap seen; memset(&seen, 0, sizeof seen);
			for (size_t k = 0; k < grp.len; k++) {
				ShclStr au = node_authored(&NODE(P->d, grp.data[k]));
				uint64_t h = cmap_hash(au, s_empty());
				int dup = 0;
				for (ShclCMapEnt *e = cmap_first(&seen, h); e; e = cmap_next(e, h)) // a hit names an entry pushed beside it
					SHCL_ANALYZER_SKIP if (s_eq(spell.data[e->val], au)) { dup = 1; break; }
				if (!dup) { cmap_put(tmp, &seen, h, spell.len); ShclVecS_push(tmp, &spell, au); }
			}
			if (spell.len > 1) {
				sb_puts(tmp, &m, " - ");
				for (size_t k = 0; k < spell.len && k < SHCL_DIAG_LIST_MAX; k++) { if (k) sb_puts(tmp, &m, ", "); sb_putS(tmp, &m, h009_item(tmp, spell.data[k])); }
				if (spell.len > SHCL_DIAG_LIST_MAX) sb_puts(tmp, &m, ", ...");
				if (spell.len > SHCL_DIAG_LIST_MAX) {
					char n[48];
					snprintf(n, sizeof n, " (and %zu more)", spell.len - SHCL_DIAG_LIST_MAX);
					sb_puts(tmp, &m, n);
				}
				sb_puts(tmp, &m, " are spellings of one name, since names ignore case");
			}
			p_diag(P, maxline, SHCL_SEV_HINT, "H001", sb_S(&m));
			if (!nopen) continue;
			/* A member past re-open k, with one before it: the block that line
			   opened repeats a child from before. */
			size_t first = grp.data[0];
			for (size_t k = 1; k < grp.len; k++)
				if (NODE(P->d, grp.data[k]).line < NODE(P->d, first).line) first = grp.data[k];
			size_t earliest = NODE(P->d, first).line;
			for (size_t k = 0; k < grp.len; k++) {
				size_t ln = NODE(P->d, grp.data[k]).line, lo = 0, hi = nopen;
				while (lo < hi) { size_t mid = lo + (hi - lo) / 2; if (opens[mid] < ln) lo = mid + 1; else hi = mid; }
				if (lo == 0 || earliest >= opens[lo - 1]) continue;
				Joined *j = &joined[lo - 1];
				if (j->names.len && s_eq(j->names.data[j->names.len - 1], names.data[gi])) continue;
				if (!j->names.len) j->example = diag_value(tmp, &NODE(P->d, first).value);
				ShclVecS_push(tmp, &j->names, names.data[gi]);
			}
		}
		for (size_t k = 0; k < nopen; k++) {
			ShclVecS jn = joined[k].names;
			if (!jn.len) continue;
			ShclSB m = {0};
			for (size_t q = 0; q < jn.len && q < SHCL_DIAG_LIST_MAX; q++) { if (q) sb_puts(tmp, &m, ", "); sb_putS(tmp, &m, h009_item(tmp, jn.data[q])); }
			diag_list_end(tmp, &m, jn.len, "");
			ShclStr block = diag_name(tmp, NODE(P->d, parent).name);
			sb_puts(tmp, &m, jn.len == 1 ? " repeats in '" : " repeat in '");
			sb_putS(tmp, &m, block);
			sb_puts(tmp, &m, "', since this line and line ");
			sb_put_u64(tmp, &m, NODE(P->d, parent).line);
			sb_puts(tmp, &m, " both open it with no value, so they are one block - for separate blocks, give each a value, as in '");
			sb_putS(tmp, &m, block);
			sb_puts(tmp, &m, ": ");
			sb_putS(tmp, &m, joined[k].example);
			sb_putc(tmp, &m, '\'');
			p_diag(P, opens[k], SHCL_SEV_HINT, "H009", sb_S(&m));
		}
	}
	arena_free(tmp);
}

/* The parse proper. Split from do_parse so that no local of a function holding
   a setjmp is written after it: which of those a compiler thinks an unwind
   could clobber varies by version and optimization level, and -Wclobbered is
   an error here. */
static void parse_body(shcl_doc *d, ShclParseOwn *own, const char *text, size_t len, size_t max_nodes, size_t max_elements, size_t max_diags) { // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer, then the caps in shcl_parse_limited's order
	ShclArena *a = &d->arena;
	ShclNode root; memset(&root, 0, sizeof root); root.value = v_empty(); root.parent = 0; root.line = 0;
	nodes_push(d, root);
	/* Per-line temporaries - the path scan above all, which allocates a segment
	   vector for every line parsed - reset at the top of each iteration. They
	   cannot share the scratch arena: that one keeps the parser's bookkeeping
	   for the whole parse. Everything a node keeps is dup'd into the document
	   arena before the next reset. */
	ShclParser P; P.d = d; P.own = own; P.tmp = &d->scratch; P.line = &own->line; P.hints = &own->hints; P.cmaps = &own->cmaps; P.dmaps = &own->dmaps; memset(&P.stack, 0, sizeof P.stack); memset(&P.pending, 0, sizeof P.pending); memset(&P.pend_marks, 0, sizeof P.pend_marks); memset(&P.depth_chain, 0, sizeof P.depth_chain); memset(&P.held_chain, 0, sizeof P.held_chain);
	P.star_open = 0; P.star_node = 0; P.star_key = 0; P.star_disp = 0; P.saw_blank = 0;
	P.max_nodes = max_nodes; P.held = 0; P.max_elements = max_elements; P.max_diags = max_diags; P.unlisted_errors = 0; P.unlisted_hints = 0;
	P.has_kept_hold = 0; P.kept_hold = s_empty(); P.kept_any = 0; memset(&P.lazies, 0, sizeof P.lazies);
	P.kept_arrays = 0; memset(&P.src_lines, 0, sizeof P.src_lines); memset(&P.array_marks, 0, sizeof P.array_marks); memset(&P.array_at, 0, sizeof P.array_at);
	memset(&P.reent_node, 0, sizeof P.reent_node); memset(&P.reent_line, 0, sizeof P.reent_line); memset(&P.reent_at, 0, sizeof P.reent_at); memset(&P.folded, 0, sizeof P.folded);
	ShclStackEnt e0; e0.indent = s_empty(); e0.node = ROOT; ShclVecStack_push(P.tmp, &P.stack, e0);
	maps_push(d->panic, P.cmaps, NULL);
	maps_push(d->panic, P.dmaps, NULL);
	/* One tokens struct for the whole parse; its two span vectors grow in the
	   scratch arena, so nothing of them stays with the document. */
	ShclTokens tok; memset(&tok, 0, sizeof tok); tok.cap = max_elements;

	ShclStr full; full.p = text ? text : ""; full.n = len;
	if (full.n >= 3 && (unsigned char)full.p[0] == 0xEF && (unsigned char)full.p[1] == 0xBB && (unsigned char)full.p[2] == 0xBF) full = s_slice(full, 3, full.n);
	/* The whole input, retained once in the document arena. Every stored
	   string below is either a slice of this copy (names, element texts,
	   comments, raw info) or built beside it, so nothing references the
	   caller's buffer and per-piece duplication disappears. */
	full = s_dup(a, full);
	P.src = full;
	/* Read before the text is cut into lines, as the reference does. */
	stamp_hint(&P, full);
	ShclVecS lines = {0};
	{
		/* No cap counts a blank line, so this list is what a file of them
		   costs: sized once, as doubling in a bump arena keeps every copy. */
		lines.cap = 1;
		for (size_t i = 0; i < full.n; i++) lines.cap += full.p[i] == '\n';
		lines.data = (ShclStr *)arena_alloc(P.tmp, lines.cap * sizeof *lines.data);
		size_t start = 0;
		for (size_t i = 0; i <= full.n; i++) {
			if (i == full.n || full.p[i] == '\n') {
				/* A newline-terminated text splits into one more piece than it
				   has lines. An unterminated raw block took that empty tail as
				   a body line, so the same last line read differently with and
				   without its newline, which the grammar says are one document. */
				if (i == full.n && start == full.n && full.n) break;
				ShclStr l = s_slice(full, start, i);
				/* The whole trailing CR run goes, not just one: a raw block keeps its
				   content untrimmed, so a line left ending in CR would be written back
				   as CRLF and read as neither - the one shape where the count shows. */
				while (l.n > 0 && l.p[l.n - 1] == '\r') l.n--;
				ShclVecS_push(P.tmp, &lines, l);
				start = i + 1;
			}
		}
	}
	P.src_lines = lines;
	size_t i = 0;
	while (i < lines.len) {
		/* Node cap: reported at the first line not parsed, so the count can
		   overshoot by at most one line's path. The unparsed remainder counts
		   as lost, which is what keeps shcl_save_file from writing a silently
		   truncated document. With only blanks left nothing stopped, so
		   nothing reports. */
		if (P.max_nodes && d->nodes.len - 1 + P.held > P.max_nodes) {
			size_t k = i;
			while (k < lines.len && s_trim_wsp(lines.data[k]).n == 0) k++;
			if (k < lines.len) {
				ShclSB m = {0}; sb_puts(P.line, &m, "node cap of "); sb_put_u64(P.line, &m, P.max_nodes); sb_puts(P.line, &m, " exceeded; parse stopped");
				p_refuse(&P, i + 1, "E020", sb_S(&m), out_stopped(lines.data + i, lines.len - i), s_empty());
			}
			break;
		}
		arena_reset(&own->line);
		size_t lineno = i + 1;
		ShclStr line = trim_wsp_end(lines.data[i]);
		size_t ind = 0; while (ind < line.n && (line.p[ind] == ' ' || line.p[ind] == '\t')) ind++;
		ShclStr indent = s_slice(line, 0, ind);
		/* A carriage return is a blank but never indent, so a run of blanks
		   holding one comes off the front of the rest instead. */
		ShclStr rest = trim_wsp_start(s_slice(line, ind, line.n));
		size_t lead = line.n - ind - rest.n;
		if (rest.n == 0) { P.saw_blank = 1; i++; continue; }
		/* Whole-line comment: hold it for the next line that binds a node. It
		   consumes a pending blank into its own flag, so a blank between
		   comment-only regions survives the round-trip. Text and indent are
		   slices of the retained input copy, so they store as-is. */
		if (rest.p[0] == '#') {
			P.held++;
			ShclPend pd; pd.text = rest; pd.indent = indent; pd.blank_before = P.saw_blank; pd.ceiling = indent.n; pd.line = lineno; P.saw_blank = 0;
			ShclVecPend_push(P.tmp, &P.pending, pd);
			i++; continue;
		}
		/* A kept misplaced line holds only the lines written under it. */
		if (P.has_kept_hold && !(indent.n > P.kept_hold.n && memcmp(indent.p, P.kept_hold.p, P.kept_hold.n) == 0)) P.has_kept_hold = 0;
		/* Any other line consumes the pending blank; only a field line that
		   binds turns it into grouping. */
		int had_blank = P.saw_blank; P.saw_blank = 0;
		/* A binding line claims the pending comments - but deeper-written ones
		   hang on their own block first. A line refused for where it sits
		   closes nothing, so it leaves them for the next line: kept, its indent
		   would measure the levels differently on a reload, and dropped, a
		   reload never sees it. */
		ShclLocated found = locate(&P, indent);
		if (found.found && found.parent != DEAD) hang_deeper_pending(&P, indent);
		/* Child-indent fence: a value line for its parent field. The fence and
		   its info string are the value; a comment may follow them. */
		ShclFence f; f.ok = 0; f.ch = 0; f.len = 0; f.info = s_empty();
		if (rest.p[0] == '`' || rest.p[0] == '~') f = child_fence(P.tmp, rest, &tok);
		if (f.ok) {
			hint_glued(&P, lineno, &tok);
			ShclStr fcomment = tok.has_comment ? s_slice(rest, tok.comment, rest.n) : s_empty();
			size_t parent;
			int resolved = resolve_parent(&P, indent, found, &parent);
			size_t next; ShclValue val = consume_raw(&P, lines.data, lines.len, i + 1, lineno, indent, f, &next);
			/* The body goes with its fence: parsed live, it would read as root
			   bindings and the closing fence would open a second block. */
			if (!resolved) { p_refuse(&P, lineno, "E012", s_lit("indentation matches no open level"), out_kind(OUT_DROPPED), indent); i = next; continue; }
			if (parent == DEAD) skip_under_dead(&P, lineno, indent);
			else if (tok.capped) {
				/* The block goes with its line, or the body would read as live
				   lines. */
				ShclSB m = {0}; sb_puts(P.line, &m, "array longer than "); sb_put_u64(P.line, &m, P.max_elements); sb_puts(P.line, &m, " elements; line skipped");
				p_refuse(&P, lineno, "E021", sb_S(&m), out_kind(OUT_DROPPED), indent);
			}
			else if (parent == LAZY && under_items(&P, parent)) {
				/* It would open a field under the list. The block goes with it,
				   as with a field line there. */
				p_refuse(&P, lineno, "E001", s_lit("field mixed with list elements"), out_kind(OUT_DROPPED), indent);
			}
			else {
				parent = open_lazy(&P, parent);
				/* The fence binds its field again, so a kept field line before
				   it, which sits under that field, stays in the block, with the
				   comments before it. A misplaced line never hangs on a block,
				   so it waits for the next line. */
				/* The root goes first: with no field over the block, every line before it still waits (2026122300393384). */
				size_t kf = P.pending.len, si = P.stack.len;
				while (parent != ROOT && kf > 0 && !is_field(P.pending.data[kf - 1].text)) kf--;
				while (si > 0 && P.stack.data[si - 1].node != parent) si--;
				if (parent != ROOT && kf > 0 && si > 0) {
					ShclPend *misplaced = (ShclPend *)arena_alloc(P.tmp, kf * sizeof(ShclPend));
					size_t moved = 0, off = 0;
					for (size_t r = 0; r < kf; r++) {
						ShclStr t = P.pending.data[r].text;
						if (!(t.n && (t.p[0] == ' ' || t.p[0] == '\t'))) P.pending.data[moved++] = P.pending.data[r];
						else misplaced[off++] = P.pending.data[r];
					}
					memcpy(P.pending.data + moved, misplaced, off * sizeof(ShclPend));
					give_pending(&P, parent, P.stack.data[si - 1].indent, moved, SITE_INSIDE);
				}
				/* The line the block belongs to, which a fold of the filled field leaves. */
				size_t filled = parent != ROOT && v_is_empty(&NODE(d, parent).value) ? NODE(d, parent).line : 0;
				size_t bnode = bind_block(&P, parent, val, lineno, indent);
				if (bnode != (size_t)-1) {
					ShclVecSize_push(a, &d->ends, filled ? filled : NODE(d, bnode).line); ShclVecSize_push(a, &d->ends, next);
					attach_trivia(&P, bnode, indent, fcomment);
				}
			}
			i = next; continue;
		}
		/* Stacked-list item: `-` then a blank or the end. A bare name starts
		   with a letter, so no field line starts that way. A `-` alone is an
		   empty item (E009), so a kept one, written back with its blank
		   trimmed, reloads as the same line. */
		int item = is_item(rest);
		if (item || rest.p[0] == '*') {
			if (item) {
				tokenize_value(P.tmp, rest, 1, SHCL_RULES_CURRENT, &tok);
				hint_glued(&P, lineno, &tok);
				size_t parent;
				if (!resolve_parent(&P, indent, found, &parent)) { misplaced(&P, lineno, "E012", indent, rest, had_blank, 0); i++; continue; }
				if (parent == DEAD) { misplaced(&P, lineno, "E018", indent, rest, had_blank, 0); i++; continue; }
				/* An item past the cap is refused for that, whatever its value.
				   A good one finds out where it would join. */
				ShclFault fault;
				if (item_fault(P.line, &tok, rest, &fault)) {
					if (list_full(&P, parent)) refuse_capped(&P, lineno, indent);
					else p_refuse(&P, lineno, fault.code, fault.msg, out_retained(trim_wsp_end(rest), had_blank), indent);
					i++; continue;
				}
				/* Opened here, a line held open under stacked items would be a
				   field under the list. */
				if (parent == LAZY && under_items(&P, parent)) {
					P.kept_any = 1;
					p_refuse(&P, lineno, "E001", s_lit("field mixed with list elements"), out_retained(trim_wsp_end(rest), had_blank), indent);
					i++; continue;
				}
				parent = open_lazy(&P, parent);
				/* Uniform-or-nothing (spec): an item after field children is
				   kept, as a field after items is (E001). */
				if (parent != ROOT && NODE(d, parent).children.len != 0) {
					P.kept_any = 1;
					p_refuse(&P, lineno, "E008", s_lit("list element mixed with field children"), out_retained(trim_wsp_end(rest), had_blank), indent);
					i++; continue;
				}
				/* No field above it, or one with a value already: kept the same
				   way. Nothing the item says is wrong, so the emitter asks the
				   reload before it writes one. */
				const char *hcode = NULL, *hmsg = NULL;
				if (parent == ROOT) { hcode = "E007"; hmsg = "list element with no parent field"; }
				else if (NODE(d, parent).value.kind != V_EMPTY && !(NODE(d, parent).star_list && NODE(d, parent).value.kind == V_ARRAY)) {
					hcode = "E011"; hmsg = "field already has a value; list element ignored";
				}
				if (hcode) {
					P.kept_any = 1;
					p_refuse(&P, lineno, hcode, s_lit(hmsg), out_retained(trim_wsp_end(rest), had_blank), indent);
					i++; continue;
				}
				/* Elements have no node of their own; trivia rides the field. */
				ShclStr ecomment = tok.has_comment ? s_slice(rest, tok.comment, rest.n) : s_empty();
				if (add_star_element(&P, parent, &tok, rest, lineno, indent)) {
					keep_among(&P, parent, indent);
					/* A comment on an item stays on its item. */
					if (ecomment.n && NODE(d, parent).value.kind == V_ARRAY) {
						ShclNote nt; nt.at = NODE(d, parent).value.nels - 1; nt.text = ecomment;
						ShclVecNote_push(a, &triv_mut(a, &NODE(d, parent))->notes, nt);
						ecomment = s_empty();
					}
				}
				size_t head = NODE(d, parent).line;
				if (d->ends.len && d->ends.data[d->ends.len - 2] == head) d->ends.data[d->ends.len - 1] = lineno;
				else { ShclVecSize_push(a, &d->ends, head); ShclVecSize_push(a, &d->ends, lineno); }
				attach_trivia(&P, parent, indent, ecomment);
				i++; continue;
			}
			{
				size_t parent;
				if (!resolve_parent(&P, indent, found, &parent)) { misplaced(&P, lineno, "E012", indent, rest, had_blank, 0); i++; continue; }
				if (parent == DEAD) { misplaced(&P, lineno, "E018", indent, rest, had_blank, 0); i++; continue; }
			}
			/* The old item marker. Content-malformed at any position, so safe
			   to retain, and the items around it still load. The BOM exception
			   the field arm makes cannot apply here: this line starts with the
			   '*' that brought us in. */
			p_refuse(&P, lineno, "E013", s_lit("a list item is written '- ' now rather than '*'"), out_retained(trim_wsp_end(rest), had_blank), indent);
			i++; continue;
		}
		/* Field line. */
		tokenize(P.tmp, rest, ':', 0, SHCL_RULES_CURRENT, &tok);
		hint_glued(&P, lineno, &tok);
		ShclStr comment = tok.has_comment ? s_slice(rest, tok.comment, rest.n) : s_empty();
		size_t parent;
		if (!resolve_parent(&P, indent, found, &parent)) { misplaced(&P, lineno, "E012", indent, rest, had_blank, line_fence(P.tmp, &tok, rest).ok); i = skip_field_line(&P, lines.data, lines.len, i, indent, &tok, rest); continue; }
		if (parent == DEAD) { misplaced(&P, lineno, "E018", indent, rest, had_blank, line_fence(P.tmp, &tok, rest).ok); i = skip_field_line(&P, lines.data, lines.len, i, indent, &tok, rest); continue; }
		ShclPathScan scan = path_of(&own->line, &tok, rest);
		if (!scan.ok) {
			ShclSB m = {0}; sb_puts(P.line, &m, "malformed line skipped: "); sb_putS(P.line, &m, scan.err);
			/* The column counts bytes from the line start, so all four bindings
			   report it the same on non-ASCII text. */
			sb_puts(P.line, &m, ", at column "); sb_put_u64(P.line, &m, (uint64_t)(indent.n + lead + tok.fault_at + 1));
			/* Content-malformed at any position, so retained - except a line led
			   by a BOM, which the file-start strip would rewrite into something
			   that can bind. */
			int bom = rest.n >= 3 && (unsigned char)rest.p[0] == 0xEF && (unsigned char)rest.p[1] == 0xBB && (unsigned char)rest.p[2] == 0xBF;
			p_refuse(&P, lineno, "E014", sb_S(&m), bom ? out_kind(OUT_DROPPED) : out_retained(trim_wsp_end(rest), had_blank), indent);
			i = bom ? skip_field_line(&P, lines.data, lines.len, i, indent, &tok, rest) : keep_body(&P, lines.data, lines.len, i, indent, &tok, rest);
			continue;
		}
		size_t next = i + 1;
		int listed;
		/* A line that reads only one way, or no way, is kept verbatim rather
		   than read with a guess: a malformed array, an open quote, a bad
		   escape, a tab, a quote or a loose colon, a bare comma, or a bare name
		   that breaks the spelling rule. The path and the name are judged
		   before the cap, and the value after it, so a line past the cap is
		   E021 whatever its value. When the name still reads, the lines under
		   it still load, under the path opened empty. */
		{
			ShclFault fault;
			int faulted = name_fault(P.line, &tok, rest, &fault);
			if (!faulted && !tok.capped) faulted = value_side_fault(P.line, &tok, rest, &fault);
			close_list(&P);
			listed = under_items(&P, parent) || through_items(&P, parent, scan.segs.data, scan.segs.len);
			if (faulted) {
				ShclStr fmsg = fault.msg;
				if (fault.has_at) {
					ShclSB m = {0}; sb_putS(P.line, &m, fault.msg);
					sb_puts(P.line, &m, ", at column "); sb_put_u64(P.line, &m, (uint64_t)(indent.n + lead + fault.at + 1));
					fmsg = sb_S(&m);
				}
				p_refuse(&P, lineno, fault.code, fmsg, out_retained(trim_wsp_end(rest), had_blank), indent);
				if (fault.opens) hold_open(&P, parent, scan.segs.data, scan.segs.len, lineno, indent);
				/* Only a fault in the name leaves a fence to read here. */
				i = keep_body(&P, lines.data, lines.len, i, indent, &tok, rest); continue;
			}
		}
		/* Element cap: the whole line is refused, so a capped load never holds
		   a truncated array that would read as the document's value. The scan
		   stopped at the cap, so nothing past it was built either, and the
		   value span is empty: this has to come before the value is read, or
		   the line would bind as empty. */
		if (tok.capped) {
			ShclSB m = {0}; sb_puts(P.line, &m, "array longer than "); sb_put_u64(P.line, &m, P.max_elements); sb_puts(P.line, &m, " elements; line skipped");
			p_refuse(&P, lineno, "E021", sb_S(&m), out_kind(OUT_DROPPED), indent);
			i = skip_field_line(&P, lines.data, lines.len, i, indent, &tok, rest); continue;
		}
		/* A field under stacked items, or one that would open a field there
		   through a line held open: kept, so a list never has a field under
		   it. One that opens a raw block is dropped with it, as a misplaced one
		   is: moved where it binds, it could not be written as a comment. */
		if (listed) {
			if (line_fence(P.tmp, &tok, rest).ok) {
				p_refuse(&P, lineno, "E001", s_lit("field mixed with list elements"), out_kind(OUT_DROPPED), indent);
				i = skip_field_line(&P, lines.data, lines.len, i, indent, &tok, rest); continue;
			}
			P.kept_any = 1;
			if (tok.has_array) P.kept_arrays = 1;
			p_refuse(&P, lineno, "E001", s_lit("field mixed with list elements"), out_retained(trim_wsp_end(rest), had_blank), indent);
			i++; continue;
		}
		/* An index that selects no instance bound before it: kept the same
		   way, since an instance written above it later would make it bind. */
		{
			size_t miss = index_miss(&P, parent, scan.segs.data, scan.segs.len);
			if (miss < scan.segs.len) {
				/* The index as written, as H006 quotes a Format number, since
				   one past u64 reads as the largest. */
				const ShclSegment *seg = &scan.segs.data[miss];
				const ShclPiece *sel = &tok.segments[miss].selector;
				ShclSB m = {0}; sb_puts(P.line, &m, "no instance "); sb_putS(P.line, &m, v_one_line_in(P.line, s_slice(rest, sel->start, sel->end), "", "")); sb_puts(P.line, &m, " of '"); sb_putS(P.line, &m, diag_name(P.line, seg->name)); sb_putc(P.line, &m, '\'');
				if (line_fence(P.tmp, &tok, rest).ok) {
					p_refuse(&P, lineno, "E003", sb_S(&m), out_kind(OUT_DROPPED), indent);
					i = skip_field_line(&P, lines.data, lines.len, i, indent, &tok, rest); continue;
				}
				P.kept_any = 1;
				p_refuse(&P, lineno, "E003", sb_S(&m), out_retained(trim_wsp_end(rest), had_blank), indent);
				i++; continue;
			}
		}
		ShclValue value;
		int celled = 0;
		/* The verbatim value span, kept for shcl_raw_text (only the plain
		   scalar/inline-array case has a one-line source spelling). */
		ShclStr src_text = s_empty();
		if (!scan.has_value) {
			/* A clean path with no colon is the one defined repair: the obvious
			   intent is that path with an empty value. */
			p_err(&P, lineno, "E015", s_lit("missing colon; repaired as an empty value"));
			value = v_empty();
		}
		else if (scan.value_text.n == 0) value = v_empty();
		else {
			ShclFence vf = fence_open(scan.value_text);
			if (vf.ok) value = consume_raw(&P, lines.data, lines.len, i + 1, lineno, indent, vf, &next);
			else {
				src_text = scan.value_text;
				value = cell_of_tokens(a, &own->line, &tok, rest);
				celled = 1;
			}
		}
		/* Record only when the bound node holds exactly this line's value (a
		   merge into an equal-valued node keeps the first line's span; a value
		   dropped after a last-segment selector records nothing). */
		uint64_t vkey = celled ? value_hash(&value) : 0;
		size_t node = 0; /* attach_path fills it; the init quiets gcc's inlining-dependent maybe-uninitialized */
		/* A line held open by a kept line keeps its lines as built. */
		int held_open = parent == LAZY;
		parent = open_lazy(&P, parent);
		size_t nsegs = scan.segs.len;
		int arrayed = tok.has_array;
		if (attach_path(&P, parent, scan.segs.data, scan.segs.len, value, lineno, indent, &node)) {
			if (!held_open) {
				/* A kept line before a dotted line goes to its first name,
				   below, so a run set off from it goes above that name. */
				size_t at = node;
				if (nsegs > 1)
					for (size_t k = 0; k < P.pending.len; k++)
						if (is_field(P.pending.data[k].text)) { at = head_of(&P, node, nsegs); break; }
				give_set_off(&P, at, lineno, indent, had_blank);
			}
			for (size_t k = 0; celled && unit_named(NODE(d, node).name) && k < tok.nelem; k++) {
				ShclStr clash;
				if (unit_clash(P.tmp, NODE(d, node).name, piece_text(P.tmp, &tok.elements[k], rest), &clash)) { p_diag(&P, lineno, SHCL_SEV_HINT, "H005", clash); break; }
			}
			if (celled && !NODE(d, node).src_set && value_hash(&NODE(d, node).value) == vkey) {
				NODE(d, node).src_set = 1;
				if (!src_matches_display(P.line, &NODE(d, node).value, src_text)) NODE(d, node).src = s_keep(a, P.src, src_text);
			}
			/* What the node had before this line, for an array line that
			   turns out to have a field under it. */
			ShclArrayMark mark; mark.node = node; mark.line = lineno; mark.leads = triv_leading(&NODE(d, node)).len;
			mark.note = triv_trailing(&NODE(d, node)).n ? 0 : NIL; mark.blank = had_blank; mark.upto = (size_t)-1; mark.rec = NIL;
			/* A re-mention's blank goes on with what it leaves, in
			   adopt_folded(). */
			int again = NODE(d, node).line != lineno;
			if (had_blank && !again) NODE(d, node).blank_before = 1;
			if (next > i + 1) { ShclVecSize_push(a, &d->ends, lineno); ShclVecSize_push(a, &d->ends, next); }
			/* A kept line before a dotted line sits level with its first
			   segment, so it goes there with the comments before it. Under the
			   last one it would be written deeper and read as a child. */
			if (nsegs > 1) {
				size_t kf = P.pending.len;
				while (kf > 0 && !is_field(P.pending.data[kf - 1].text)) kf--;
				give_pending(&P, head_of(&P, node, nsegs), indent, kf, SITE_LEADING);
			}
			if (again) { mark.rec = P.folded.len; ShclFoldRec rec; rec.node = node; rec.line = lineno; rec.blank = had_blank; ShclVecFoldRec_push(P.tmp, &P.folded, rec); }
			attach_trivia(&P, node, indent, comment);
			ShclStackEnt se; se.indent = indent; se.node = node; ShclVecStack_push(P.tmp, &P.stack, se);
			if (mark.note != NIL && triv_leading(&NODE(d, node)).len) mark.note = triv_leading(&NODE(d, node)).len - 1;
			if (d->pairs) arrayed = pair_bound(&P, &mark, arrayed);
			if (arrayed) array_mark_set(&P, mark);
		}
		i = next;
	}
	/* Indented tail comments keep their block; only top-level ones orphan.
	   Before the last list closes, which can fold it into an earlier one: its
	   own comments come first there. */
	hang_deeper_pending(&P, s_empty());
	P.stack.len = 1;
	close_list(&P);
	fold_late_twins(&P);
	/* Every node, if anything folded. The settle below reads the lines in order. */
	for (size_t n = 0; n < own->nkin; n++) { close_holes(&P, n); sort_item_lines(d, n); }
	for (size_t n = 0; n < d->nodes.len; n++) settle_block(d, n, 1);
	emit_repeated_leaf_hints(&P);
	/* Before the cap entry, which ends the list. */
	arena_reset(P.hints);
	diags_by_line(P.hints, &d->diags);
	P.depth_chain.len = 0;
	P.held_chain.len = 0;
	for (size_t k = 0; k < P.pending.len; k++)
		ShclVecLead_push(a, &d->orphans, lead_at(P.pending.data[k].text, P.pending.data[k].blank_before, comment_depth(&P, s_empty(), P.pending.data[k].text, P.pending.data[k].indent), P.pending.data[k].line));
	/* The one entry past the cap: what was not listed, and whether any of it
	   was an error, so a consumer scanning the list for errors still finds
	   one and a strict load still fails. */
	if (P.unlisted_errors + P.unlisted_hints) {
		ShclSB m = {0};
		sb_puts(a, &m, "diagnostic cap of "); sb_put_u64(a, &m, P.max_diags);
		sb_puts(a, &m, " reached; "); sb_put_u64(a, &m, P.unlisted_errors + P.unlisted_hints);
		sb_puts(a, &m, " more not listed, "); sb_put_u64(a, &m, P.unlisted_errors); sb_puts(a, &m, " of them errors");
		push_diag(d, 0, P.unlisted_errors ? SHCL_SEV_ERROR : SHCL_SEV_HINT, "E022", sb_S(&m)); /* line 0: about the list */
	}
	adopt_folded(d, &P.folded);
	/* After the fold, which can give the first node a blank from a later line
	   and the footer lines read before the ones there. */
	settle_first_blank(d);
	/* The parser's scratch is dead by now, and the settle builds in it. */
	d->kept = P.kept_any;
	d->arrays = P.kept_arrays;
	settle_kept(d);
}

/* -Wclobbered guesses at which locals an unwind could leave indeterminate, and
   it guesses badly once parse_body is inlined into the frame holding the
   setjmp: the recovery path below reads only the two volatile carriers and
   returns. clang has no such warning, so naming it there is itself an error. */
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wclobbered"
#endif
static shcl_doc *do_parse(const char *text, size_t len, shcl_strictness strict, size_t max_nodes, size_t max_elements, size_t max_diags, int track_dropped, const ShclParseHow *how) { // NOLINT(bugprone-easily-swappable-parameters): the caps in shcl_parse_limited's order, then 2 flags
	/* The two the unwind path has to reach. volatile because that path arrives
	   by longjmp, which leaves an ordinary local indeterminate. */
	SHCL_VOLATILE_OWNER_BEGIN
	shcl_doc *volatile doc = (shcl_doc *)calloc(1, sizeof *doc);
	if (!doc) return NULL;
	ShclParseOwn *volatile owned = (ShclParseOwn *)calloc(1, sizeof *owned);
	if (!owned) { free(doc); return NULL; }
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		/* An allocation failed somewhere below. Nothing built so far can be
		   trusted and there is no way to finish, so the whole document goes and
		   the caller gets NULL - with the process still standing, which is the
		   point. */
		shcl_doc *bad = doc; ShclParseOwn *badOwn = owned;
		bad->panic = NULL;
		arena_free(&badOwn->line); arena_free(&badOwn->hints);
		free(badOwn->cmaps.data); free(badOwn->dmaps.data); free(badOwn->kin); free(badOwn); // NOLINT(bugprone-multi-level-implicit-pointer-conversion): frees the pointer arrays themselves
		shcl_free(bad);
		return NULL;
	}
	// codeql[cpp/stack-address-escape] disarmed below, before do_parse returns
	doc->panic = &panic;
	arena_guard(&doc->arena, &panic); arena_guard(&doc->scratch, &panic);
	arena_guard(&doc->reads, &panic); arena_guard(&doc->index_arena, &panic);
	arena_guard(&owned->line, &panic); arena_guard(&owned->hints, &panic);
	doc->strictness = strict;
	doc->track_dropped = track_dropped;
	if (how) { doc->late = how->late; doc->pairs = how->pairs; }
	parse_body(doc, owned, text, len, max_nodes, max_elements, max_diags);
	/* The recovery point is this frame's; leaving it armed would send a later
	   read or write jumping into a frame that is gone. */
	shcl_doc *d = doc; ShclParseOwn *own = owned;
	d->panic = NULL;
	arena_guard(&d->arena, NULL); arena_guard(&d->scratch, NULL);
	arena_guard(&d->reads, NULL); arena_guard(&d->index_arena, NULL);
	arena_free(&own->line); arena_free(&own->hints);
	free(own->cmaps.data); free(own->dmaps.data); free(own->kin); free(own); // NOLINT(bugprone-multi-level-implicit-pointer-conversion): frees the pointer arrays themselves
	/* The parser borrows scratch for its lines vector, per-parent maps, stack
	   and pending lists - about ten times the input, dead the moment the parse
	   ends. Every resolve resets it anyway, so a document nobody reads would
	   otherwise keep all of it until it was freed. */
	arena_free(&d->scratch);
	return d;
}
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic pop
#endif

// --- accessor: path resolution ----------------------------------------------

typedef enum { R_NONE, R_ONE, R_MANY, R_SLOTS } ShclRKind;
typedef struct { ShclRKind kind; size_t one; ShclVecSize many; ShclVecSlot slots; } ShclResolved;

/* Size the chain array to the arena, NIL-filled past the old end, so a node
   the writer pushes always has a slot. The array lives in the index arena and
   can move on growth; the stored pointer is the only reference. */
static void index_reserve(shcl_doc *d, size_t need) {
	if (need <= d->index_next_cap) return;
	size_t nc = d->index_next_cap ? d->index_next_cap * 2 : 8;
	while (nc < need) nc *= 2;
	d->index_next = (size_t *)arena_grow(&d->index_arena, d->index_next, d->index_next_cap, nc, sizeof(size_t));
	for (size_t i = d->index_next_cap; i < nc; i++) d->index_next[i] = NIL;
	d->index_next_cap = nc;
}
static void index_append(shcl_doc *d, uint64_t key, size_t node) {
	ShclArena *a = &d->index_arena;
	int was = d->index_built;
	d->index_built = 2;
	index_reserve(d, node + 1);
	d->index_next[node] = NIL;
	ShclCMapEnt *prev = cmap_first(&d->index_last, key);
	if (prev) { d->index_next[prev->val] = node; prev->val = node; }
	else { cmap_put(a, &d->index_first, key, node); cmap_put(a, &d->index_last, key, node); }
	d->index_built = was;
}
/* Walks the chain to find the predecessor; a chain is one name's siblings. */
static void index_unlink(shcl_doc *d, uint64_t key, size_t node) {
	ShclCMapEnt *fe = cmap_first(&d->index_first, key);
	if (!fe) return;
	size_t next = d->index_next[node];
	if (fe->val == node) {
		if (next == NIL) {
			cmap_del(&d->index_first, key, node);
			ShclCMapEnt *le = cmap_first(&d->index_last, key);
			if (le) cmap_del(&d->index_last, key, le->val);
		} else {
			fe->val = next;
		}
	} else {
		size_t c = fe->val;
		while (c != NIL && d->index_next[c] != node) c = d->index_next[c];
		if (c == NIL) return;
		d->index_next[c] = next;
		if (next == NIL) {
			ShclCMapEnt *le = cmap_first(&d->index_last, key);
			if (le) le->val = c;
		}
	}
	d->index_next[node] = NIL;
}
/* A merge drops the index, and so does a lookup that finds a cut-short one; the next lookup rebuilds it. */
static void index_drop(shcl_doc *d) {
	arena_reset_largest(&d->index_arena);
	memset(&d->index_first, 0, sizeof d->index_first);
	memset(&d->index_last, 0, sizeof d->index_last);
	d->index_next = NULL;
	d->index_next_cap = 0;
	d->index_built = 0;
}
static void name_index(shcl_doc *d) {
	if (d->index_built == 1) return;
	if (d->index_built) index_drop(d);
	d->index_built = 2;
	index_reserve(d, d->nodes.len ? d->nodes.len : 1);
	/* From the root, not across the arena: a removed subtree's nodes are still
	   there with their child lists intact, so an arena walk indexes every node
	   the document ever held. Chains stay in file order - a chain is one
	   parent's same-named children, and each parent's are appended in order.
	   The stack rides in the index arena, which this call owns. */
	ShclVecSize stack = {0};
	ShclVecSize_push(&d->index_arena, &stack, ROOT);
	while (stack.len) {
		size_t p = stack.data[--stack.len];
		ShclVecSize ch = NODE(d, p).children;
		for (size_t k = 0; k < ch.len; k++) {
			index_append(d, name_key(p, NODE(d, ch.data[k]).name), ch.data[k]);
			ShclVecSize_push(&d->index_arena, &stack, ch.data[k]);
		}
	}
	d->index_built = 1;
}

static void children_named(shcl_doc *d, ShclArena *a, size_t parent, ShclStr name, ShclVecSize *out) {
	name_index(d);
	ShclCMapEnt *e = cmap_first(&d->index_first, name_key(parent, name));
	size_t c = e ? e->val : NIL;
	while (c != NIL) {
		if (s_eq(NODE(d, c).name, name) && NODE(d, c).parent == parent) ShclVecSize_push(a, out, c);
		c = d->index_next[c];
	}
}

/* A wildcard instance still to walk, and the segment its walk starts at. */
typedef struct { size_t node, seg; } ShclSubWalk;
DEFINE_VEC(ShclVecSubWalk, ShclSubWalk)

// The slots one wildcard instance adds to the run: normally one - the node, or
// why the rest of the path did not reach one node - but a further wildcard in
// the rest adds its own, so the two compose into one flat run of leaves rather
// than one unreadable slot. Its own stack rather than a call per wildcard, as
// in Python: a path can hold a wildcard per document level, which at the depth
// cap outran a small thread's stack. Children go on reversed, so slots come out
// in file order.
static void resolve_slots(shcl_doc *d, size_t inst, ShclSegment *segs, size_t nsegs, int group, ShclVecSlot *slots) { // NOLINT(bugprone-easily-swappable-parameters): a count follows its array
	ShclArena *a = &d->scratch;
	ShclVecSubWalk todo = {0};
	ShclSubWalk w0; w0.node = inst; w0.seg = 0;
	ShclVecSubWalk_push(a, &todo, w0);
	while (todo.len) {
		ShclSubWalk w = todo.data[--todo.len];
		ShclVecSize cur = {0};
		ShclVecSize_push(a, &cur, w.node);
		int split = 0;
		for (size_t si = w.seg; si < nsegs; si++) {
			const ShclSegment *seg = &segs[si];
			ShclVecSize next = {0};
			for (size_t k = 0; k < cur.len; k++) {
				ShclVecSize ch = NODE(d, cur.data[k]).children;
				if (seg->star) {
					for (size_t j = 0; j < ch.len; j++) ShclVecSize_push(a, &next, ch.data[j]);
				} else {
					children_named(d, a, cur.data[k], seg->name, &next);
				}
			}
			if (seg->star || seg->sel.tag == SEL_WILDCARD) {
				if (si + 1 == nsegs) {
					for (size_t k = 0; k < next.len; k++) { ShclSlot sl; sl.present = 1; sl.idx = next.data[k]; sl.miss = SHCL_NOT_FOUND; ShclVecSlot_push(a, slots, sl); }
				} else {
					for (size_t k = next.len; k > 0; k--) { ShclSubWalk c; c.node = next.data[k - 1]; c.seg = si + 1; ShclVecSubWalk_push(a, &todo, c); }
				}
				split = 1;
				break;
			}
			switch (seg->sel.tag) {
			case SEL_VALUE: {
				ShclVecSize f = {0};
				ShclStr want = seg->sel.value;
				for (size_t k = 0; k < next.len; k++) if (single_scalar(&NODE(d, next.data[k]).value) && s_eq(disp_key(a, &NODE(d, next.data[k]).value), want)) ShclVecSize_push(a, &f, next.data[k]);
				cur = f; break;
			}
			case SEL_INDEX: {
				ShclVecSize f = {0};
				if (seg->sel.index < next.len) ShclVecSize_push(a, &f, next.data[seg->sel.index]);
				cur = f; break;
			}
			case SEL_NONE: case SEL_WILDCARD: cur = next; break;
			}
		}
		if (split) continue;
		if (cur.len > 1 && group) {
			for (size_t j = 0; j < cur.len; j++) { ShclSlot m; m.present = 1; m.idx = cur.data[j]; m.miss = SHCL_GOOD; ShclVecSlot_push(a, slots, m); }
			continue;
		}
		ShclSlot sl; sl.present = cur.len == 1; sl.idx = cur.len == 1 ? cur.data[0] : 0;
		sl.miss = cur.len > 1 ? SHCL_MULTIPLE : SHCL_NOT_FOUND;
		ShclVecSlot_push(a, slots, sl);
	}
}

// `group`: a sub-path reaching several nodes joins the slot list instead of
// becoming one SHCL_MULTIPLE slot. Reads want the slot per instance, so they
// leave it off; remove and exists want every node behind the wildcard.
static ShclResolved resolve_from(shcl_doc *d, const size_t *start, size_t nstart, ShclSegment *segs, size_t nsegs, int group) { // NOLINT(bugprone-easily-swappable-parameters): a count follows its array
	ShclArena *a = &d->scratch; // candidates, slots, compare strings: dead after the call
	ShclVecSize cur = {0};
	// cppcheck-suppress objectIndex  ## single-element callers pass nstart == 1, so start[i] stays at 0
	for (size_t i = 0; i < nstart; i++) ShclVecSize_push(a, &cur, start[i]);
	for (size_t si = 0; si < nsegs; si++) {
		const ShclSegment *seg = &segs[si];
		ShclVecSize next = {0};
		for (size_t k = 0; k < cur.len; k++) {
			ShclVecSize ch = NODE(d, cur.data[k]).children;
			if (seg->star) {
				for (size_t j = 0; j < ch.len; j++) ShclVecSize_push(a, &next, ch.data[j]);
			} else {
				children_named(d, a, cur.data[k], seg->name, &next);
			}
		}
		if (seg->star) {
			// Name wildcard: same per-slot split as `(*)`, over every child.
			ShclSegment *rest = segs + si + 1; size_t nrest = nsegs - si - 1;
			ShclVecSlot slots = {0};
			for (size_t k = 0; k < next.len; k++) {
				if (nrest == 0) { ShclSlot sl; sl.present = 1; sl.idx = next.data[k]; sl.miss = SHCL_NOT_FOUND; ShclVecSlot_push(a, &slots, sl); }
				else resolve_slots(d, next.data[k], rest, nrest, group, &slots);
			}
			ShclResolved R; R.kind = R_SLOTS; R.slots = slots; memset(&R.many, 0, sizeof R.many); R.one = 0;
			return R;
		}
		switch (seg->sel.tag) {
		case SEL_NONE: cur = next; break;
		case SEL_VALUE: {
			ShclVecSize f = {0};
			ShclStr want = seg->sel.value;
			for (size_t k = 0; k < next.len; k++) if (single_scalar(&NODE(d, next.data[k]).value) && s_eq(disp_key(a, &NODE(d, next.data[k]).value), want)) ShclVecSize_push(a, &f, next.data[k]);
			cur = f; break;
		}
		case SEL_INDEX: {
			ShclVecSize f = {0};
			// Infer: index < len means a push filled next.data, so it isn't NULL here.
			// @infer-ignore NULLPTR_DEREFERENCE
			if (seg->sel.index < next.len) ShclVecSize_push(a, &f, next.data[seg->sel.index]);
			cur = f; break;
		}
		case SEL_WILDCARD: {
			ShclSegment *rest = segs + si + 1; size_t nrest = nsegs - si - 1;
			ShclVecSlot slots = {0};
			for (size_t k = 0; k < next.len; k++) {
				if (nrest == 0) { ShclSlot sl; sl.present = 1; sl.idx = next.data[k]; sl.miss = SHCL_NOT_FOUND; ShclVecSlot_push(a, &slots, sl); }
				else resolve_slots(d, next.data[k], rest, nrest, group, &slots);
			}
			ShclResolved R; R.kind = R_SLOTS; R.slots = slots; memset(&R.many, 0, sizeof R.many); R.one = 0;
			return R;
		}
		}
	}
	ShclResolved R; memset(&R, 0, sizeof R);
	if (cur.len == 0) R.kind = R_NONE;
	else if (cur.len == 1) { R.kind = R_ONE; R.one = cur.data[0]; }
	else { R.kind = R_MANY; R.many = cur; }
	return R;
}
static int resolve_mode(shcl_doc *d, ShclStr path, ShclResolved *out, int group) {
	// Every public read/query funnels through here, so this reset is the
	// scratch lifetime: the previous resolve's temporaries die now, and the
	// ShclResolved this call fills stays usable until the next resolve.
	arena_reset(&d->scratch);
	ShclPathScan ps = scan_lookup(&d->scratch, path);
	// 0 is a BadPath read: the same paths check_set_path calls BadPath or
	// ValueInPath, since a query has no value part and an empty one names nothing.
	if (!ps.ok || ps.has_value || ps.segs.len == 0) return 0;
	size_t root = ROOT;
	*out = resolve_from(d, &root, 1, ps.segs.data, ps.segs.len, group);
	return 1;
}
static int resolve(shcl_doc *d, ShclStr path, ShclResolved *out) { return resolve_mode(d, path, out, 0); }
// resolve() with every node behind a wildcard slot in the list, for the callers
// that act on the whole match rather than read one value per instance.
static int resolve_group(shcl_doc *d, ShclStr path, ShclResolved *out) { return resolve_mode(d, path, out, 1); }
// Single node at a path, or the failing status.
static shcl_status node_at(shcl_doc *d, ShclStr path, size_t *out) {
	ShclResolved r;
	if (!resolve(d, path, &r)) return SHCL_BAD_PATH;
	if (r.kind == R_NONE) return SHCL_NOT_FOUND;
	if (r.kind == R_MANY || r.kind == R_SLOTS) return SHCL_MULTIPLE;
	*out = r.one; return SHCL_GOOD;
}
static shcl_status value_at(shcl_doc *d, ShclStr path, ShclValue **out) {
	size_t n = 0; shcl_status st = node_at(d, path, &n);
	if (st == SHCL_GOOD) *out = &NODE(d, n).value;
	return st;
}
/* The one element a scalar read takes: `[80]` reads as 80 and `[]` as
   empty, while two elements are not one scalar. */
static shcl_status scalar_element(ShclValue *v, ShclElement **el) {
	*el = NULL;
	if (v->kind == V_EMPTY) return SHCL_EMPTY;
	if (v->kind == V_RAW) return SHCL_BAD_TYPE;
	if (v->nels == 1) { *el = &v->els[0]; return SHCL_GOOD; }
	return v->nels == 0 ? SHCL_EMPTY : SHCL_BAD_TYPE;
}
static shcl_status scalar_at(shcl_doc *d, ShclStr path, ShclElement **el) {
	ShclValue *v; shcl_status st = value_at(d, path, &v);
	if (st != SHCL_GOOD) { *el = NULL; return st; }
	return scalar_element(v, el);
}

// ShclElement list for array reads plus a per-slot pre-status: NULL entry => the
// slot has no coercible scalar and sts[i] already says why (a present element
// can still turn BadType if coercion fails). Wildcard slots stay aligned - the
// spec never drops one silently. The lists go into `a`: public reads pass the
// doc read arena (results live until shcl_free or shcl_reads_release); internal queries pass a private
// arena so probing a caller-owned doc leaves nothing behind.
static shcl_status array_elements(shcl_doc *d, ShclArena *a, ShclStr path, ShclElement ***els, shcl_status **sts, size_t *n) {
	ShclResolved r;
	*els = NULL; *sts = NULL; *n = 0;
	if (!resolve(d, path, &r)) return SHCL_BAD_PATH;
	if (r.kind == R_SLOTS) {
		size_t m = r.slots.len;
		ShclElement **arr = (ShclElement **)arena_alloc(a, (m ? m : 1) * sizeof(ShclElement *));
		shcl_status *st = (shcl_status *)arena_alloc(a, (m ? m : 1) * sizeof(shcl_status));
		for (size_t i = 0; i < m; i++) {
			arr[i] = NULL;
			if (!r.slots.data[i].present) { st[i] = r.slots.data[i].miss; continue; }
			st[i] = scalar_element(&NODE(d, r.slots.data[i].idx).value, &arr[i]);
		}
		// No slots at all means the wildcard's parent is not there, so the
		// path did not resolve - Empty is for a node that is.
		*els = arr; *sts = st; *n = m; return m == 0 ? SHCL_NOT_FOUND : SHCL_GOOD;
	}
	if (r.kind == R_NONE) return SHCL_NOT_FOUND;
	if (r.kind == R_MANY) return SHCL_MULTIPLE;
	ShclValue *v = &NODE(d, r.one).value;
	if (v->kind == V_EMPTY) return SHCL_EMPTY;
	if (v->kind == V_RAW) return SHCL_BAD_TYPE;
	size_t m = v->nels;
	ShclElement **arr = (ShclElement **)arena_alloc(a, (m ? m : 1) * sizeof(ShclElement *));
	shcl_status *st = (shcl_status *)arena_alloc(a, (m ? m : 1) * sizeof(shcl_status));
	for (size_t i = 0; i < m; i++) { arr[i] = &v->els[i]; st[i] = SHCL_GOOD; }
	*els = arr; *sts = st; *n = m; return SHCL_GOOD;
}

static shcl_status worst_slot(const shcl_status *sts, size_t n, shcl_status floor_) {
	shcl_status w = floor_;
	for (size_t i = 0; i < n; i++) if (sts[i] > w) w = sts[i];
	return w;
}

size_t shcl_count(shcl_doc *d, const char *path, size_t plen) {
	return shcl_read_count(d, path, plen).value;
}
shcl_read_usize shcl_read_count(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_usize R; R.value = 0; R.status = SHCL_GOOD;
	ShclStr p; p.p = path; p.n = plen;
	ShclResolved r; if (!resolve(d, p, &r)) { R.status = SHCL_BAD_PATH; return R; }
	switch (r.kind) {
	case R_NONE: R.status = SHCL_NOT_FOUND; break;
	case R_ONE: R.value = 1; break;
	case R_MANY: R.value = r.many.len; break;
	case R_SLOTS: R.value = r.slots.len; if (!R.value) R.status = SHCL_NOT_FOUND; break;
	}
	return R;
}
static ShclStr emit_name(ShclArena *a, ShclStr name);

size_t shcl_paths(shcl_doc *d, shcl_str **out) {
	ShclArena *a = &d->reads;
	// Walk stack + dedup set: dead after the call. Every other read resets
	// scratch inside its path lookup; this one takes no path, so it resets
	// here, or the document grows 11 KB per call for its whole lifetime.
	arena_reset(&d->scratch);
	ShclArena *t = &d->scratch;
	typedef struct { size_t node; ShclStr prefix; } PEnt;
	PEnt *stack = NULL; size_t sn = 0, sc = 0;
	shcl_str *arr = NULL; size_t n = 0, cap = 0;
	ShclCMap seen; memset(&seen, 0, sizeof seen);
	#define PPUSH(N, P) do { if (sn == sc) { size_t nc = sc ? sc * 2 : 16; stack = (PEnt *)arena_grow(t, stack, sc, nc, sizeof(PEnt)); sc = nc; } stack[sn].node = (N); stack[sn].prefix = (P); sn++; } while (0)
	ShclVecSize top = NODE(d, ROOT).children;
	for (size_t i = top.len; i > 0; i--) PPUSH(top.data[i - 1], s_empty());
	while (sn) {
		PEnt e = stack[--sn];
		ShclStr seg = emit_name(a, NODE(d, e.node).name);
		ShclStr path;
		if (e.prefix.n == 0) path = seg;
		else { ShclSB b = {0}; sb_putS(a, &b, e.prefix); sb_putc(a, &b, '.'); sb_putS(a, &b, seg); path = sb_S(&b); }
		uint64_t h = cmap_hash(path, s_empty());
		int dup = 0;
		SHCL_ANALYZER_SKIP for (ShclCMapEnt *en = cmap_first(&seen, h); en; en = cmap_next(en, h)) { // a hit names an entry pushed beside it
			ShclStr sp; sp.p = arr[en->val].p; sp.n = arr[en->val].n;
			if (s_eq(sp, path)) { dup = 1; break; }
		}
		if (!dup) {
			cmap_put(t, &seen, h, n);
			if (n == cap) { size_t nc = cap ? cap * 2 : 16; arr = (shcl_str *)arena_grow(a, arr, cap, nc, sizeof(shcl_str)); cap = nc; }
			arr[n].p = path.p; arr[n].n = path.n; n++;
		}
		ShclVecSize kids = NODE(d, e.node).children;
		for (size_t i = kids.len; i > 0; i--) PPUSH(kids.data[i - 1], path);
	}
	#undef PPUSH
	if (!arr) arr = (shcl_str *)arena_alloc(a, sizeof(shcl_str));
	*out = arr; return n;
}

typedef struct { size_t node; ShclStr path; } ShclWalked;
typedef struct { size_t up; size_t nth; } ShclPlace; // nth NIL where the name doesn't repeat; up NIL for a node no longer in the tree

// Where each node sits for shcl_instance_paths, by node index: the node above
// it, and its (i) where its name repeats there. Also the nodes in file order.
// Numbers only, so a read builds the paths of the nodes it names and no
// others: every node's path under a 1 MB name is 1 MB each (2026121521013629).
// One walk, so a field list costs the same however wide its parent is; a
// lookup per path would scan every sibling each time. All in t.
static size_t instance_places(shcl_doc *d, ShclArena *t, ShclPlace **places, size_t **order) {
	typedef struct { size_t node; size_t total; size_t at; } NCount; // node names the count's name
	ShclPlace *pl = (ShclPlace *)arena_alloc(t, (d->nodes.len ? d->nodes.len : 1) * sizeof(ShclPlace));
	for (size_t i = 0; i < d->nodes.len; i++) { pl[i].up = NIL; pl[i].nth = NIL; }
	size_t *stack = NULL; size_t sn = 0, sc = 0;
	size_t *arr = NULL; size_t n = 0, cap = 0;
	#define PPUSH(N) do { if (sn == sc) { size_t nc = sc ? sc * 2 : 16; stack = (size_t *)arena_grow(t, stack, sc, nc, sizeof(size_t)); sc = nc; } stack[sn++] = (N); } while (0)
	PPUSH(ROOT);
	while (sn) {
		size_t node = stack[--sn];
		if (node != ROOT) {
			if (n == cap) { size_t nc = cap ? cap * 2 : 16; arr = (size_t *)arena_grow(t, arr, cap, nc, sizeof(size_t)); cap = nc; }
			arr[n++] = node;
		}
		ShclVecSize kids = NODE(d, node).children;
		if (!kids.len) continue;
		ShclCMap names; memset(&names, 0, sizeof names);
		NCount *counts = (NCount *)arena_alloc(t, kids.len * sizeof(NCount));
		size_t *which = (size_t *)arena_alloc(t, kids.len * sizeof(size_t));
		size_t nn = 0;
		for (size_t i = 0; i < kids.len; i++) {
			ShclStr name = NODE(d, kids.data[i]).name;
			uint64_t h = cmap_hash(name, s_empty());
			size_t hit = NIL;
			for (ShclCMapEnt *en = cmap_first(&names, h); en; en = cmap_next(en, h))
				if (s_eq(NODE(d, counts[en->val].node).name, name)) { hit = en->val; break; }
			if (hit == NIL) { hit = nn++; counts[hit].node = kids.data[i]; counts[hit].total = 0; counts[hit].at = 0; cmap_put(t, &names, h, hit); }
			counts[hit].total++;
			which[i] = hit;
		}
		for (size_t i = 0; i < kids.len; i++) {
			NCount *c = &counts[which[i]];
			pl[kids.data[i]].up = node;
			pl[kids.data[i]].nth = c->total > 1 ? c->at++ : NIL;
		}
		for (size_t i = kids.len; i > 0; i--) PPUSH(kids.data[i - 1]);
	}
	#undef PPUSH
	*places = pl; *order = arr; return n;
}

static void instance_segment(shcl_doc *d, ShclArena *a, ShclSB *b, size_t node, size_t nth) { // NOLINT(bugprone-easily-swappable-parameters): the node, then its (i)
	sb_putS(a, b, emit_name(a, NODE(d, node).name));
	if (nth != NIL) {
		char ix[32]; int len = snprintf(ix, sizeof ix, "(%llu)", (unsigned long long)nth);
		ShclStr ixs; ixs.p = ix; ixs.n = (size_t)len;
		sb_putS(a, b, ixs);
	}
}

// One node's shcl_instance_paths path, from instance_places, built in a; the
// chain above it goes to t. "" for a node no longer in the tree.
static ShclStr instance_path_of(shcl_doc *d, ShclArena *a, ShclArena *t, const ShclPlace *pl, size_t node) { // NOLINT(bugprone-easily-swappable-parameters): the path's arena, then scratch for the chain
	ShclVecSize chain = {0};
	for (size_t n = node; n != ROOT; n = pl[n].up) {
		if (pl[n].up == NIL) return s_empty();
		ShclVecSize_push(t, &chain, n);
	}
	ShclSB b = {0};
	for (size_t k = chain.len; k > 0; k--) {
		if (k < chain.len) sb_putc(a, &b, '.');
		instance_segment(d, a, &b, chain.data[k - 1], pl[chain.data[k - 1]].nth);
	}
	return sb_S(&b);
}

// Every node under the root with its shcl_instance_paths path, in file order.
// The paths go to pa; the list and the walk's temporaries to t, which the
// caller resets. A parent comes before its children, so each path is its
// parent's plus one segment.
static size_t instance_walk(shcl_doc *d, ShclArena *pa, ShclArena *t, ShclWalked **out) { // NOLINT(bugprone-easily-swappable-parameters): result arena first, then scratch
	ShclPlace *pl; size_t *order;
	size_t m = instance_places(d, t, &pl, &order);
	size_t *row = (size_t *)arena_alloc(t, (d->nodes.len ? d->nodes.len : 1) * sizeof(size_t));
	ShclWalked *arr = (ShclWalked *)arena_alloc(t, (m ? m : 1) * sizeof(ShclWalked));
	size_t n = 0;
	for (size_t k = 0; k < m; k++) {
		size_t node = order[k], up = pl[node].up;
		if (up == NIL) continue;
		ShclSB b = {0};
		if (up != ROOT) { sb_putS(pa, &b, arr[row[up]].path); sb_putc(pa, &b, '.'); }
		instance_segment(d, pa, &b, node, pl[node].nth);
		row[node] = n;
		arr[n].node = node; arr[n].path = sb_S(&b); n++;
	}
	*out = arr; return n;
}

size_t shcl_instance_paths(shcl_doc *d, shcl_str **out) {
	ShclArena *a = &d->reads;
	// Same reset as shcl_paths: this read takes no path.
	arena_reset(&d->scratch);
	ShclWalked *w; size_t n = instance_walk(d, a, &d->scratch, &w);
	shcl_str *arr = (shcl_str *)arena_alloc(a, (n ? n : 1) * sizeof(shcl_str));
	for (size_t i = 0; i < n; i++) { arr[i].p = w[i].path.p; arr[i].n = w[i].path.n; }
	*out = arr; return n;
}

static shcl_field field_of(shcl_doc *d, ShclArena *a, size_t node, ShclStr path) {
	shcl_field f;
	f.path = path;
	f.name = NODE(d, node).name;
	f.value = value_display(a, &NODE(d, node).value);
	f.line = NODE(d, node).line; // writer-built nodes have 0
	return f;
}

size_t shcl_fields(shcl_doc *d, shcl_field **out) {
	ShclArena *a = &d->reads;
	arena_reset(&d->scratch); // takes no path, as shcl_paths
	ShclWalked *w; size_t n = instance_walk(d, a, &d->scratch, &w);
	shcl_field *arr = (shcl_field *)arena_alloc(a, (n ? n : 1) * sizeof(shcl_field));
	for (size_t i = 0; i < n; i++) arr[i] = field_of(d, a, w[i].node, w[i].path);
	*out = arr; return n;
}

shcl_read_field_list shcl_read_fields(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_field_list R; R.n = 0; R.status = SHCL_GOOD;
	ShclArena *a = &d->reads; ShclStr p; p.p = path; p.n = plen;
	ShclResolved r;
	if (!resolve(d, p, &r)) R.status = SHCL_BAD_PATH;
	else if (r.kind == R_NONE || (r.kind == R_SLOTS && r.slots.len == 0)) R.status = SHCL_NOT_FOUND;
	if (R.status != SHCL_GOOD) { R.values = (shcl_field *)arena_alloc(a, sizeof(shcl_field)); return R; }
	// After the resolve, which resets scratch.
	ShclPlace *pl; size_t *order; instance_places(d, &d->scratch, &pl, &order);
	size_t m = r.kind == R_ONE ? 1 : r.kind == R_MANY ? r.many.len : r.slots.len;
	shcl_field *arr = (shcl_field *)arena_alloc(a, m * sizeof(shcl_field));
	for (size_t k = 0; k < m; k++) {
		if (r.kind == R_SLOTS && !r.slots.data[k].present) {
			arr[k].path = arr[k].name = arr[k].value = s_empty(); arr[k].line = 0;
			continue;
		}
		size_t node = r.kind == R_ONE ? r.one : r.kind == R_MANY ? r.many.data[k] : r.slots.data[k].idx;
		arr[k] = field_of(d, a, node, instance_path_of(d, a, &d->scratch, pl, node));
	}
	R.values = arr; R.n = m; return R;
}

shcl_read_field_list shcl_read_child_fields(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_field_list R; R.n = 0; R.status = SHCL_GOOD;
	ShclArena *a = &d->reads; ShclStr p; p.p = path; p.n = plen;
	ShclResolved r; r.kind = R_NONE;
	int top = s_trim(p).n == 0;
	if (!top) {
		if (!resolve(d, p, &r)) R.status = SHCL_BAD_PATH;
		else if (r.kind == R_NONE || (r.kind == R_SLOTS && r.slots.len == 0)) R.status = SHCL_NOT_FOUND;
		if (R.status != SHCL_GOOD) { R.values = (shcl_field *)arena_alloc(a, sizeof(shcl_field)); return R; }
	} else {
		arena_reset(&d->scratch);
	}
	ShclPlace *pl; size_t *order; instance_places(d, &d->scratch, &pl, &order);
	ShclVecSize nodes = {0};
	if (top) ShclVecSize_push(&d->scratch, &nodes, ROOT);
	else if (r.kind == R_ONE) ShclVecSize_push(&d->scratch, &nodes, r.one);
	else if (r.kind == R_MANY) for (size_t k = 0; k < r.many.len; k++) ShclVecSize_push(&d->scratch, &nodes, r.many.data[k]);
	else for (size_t k = 0; k < r.slots.len; k++) if (r.slots.data[k].present) ShclVecSize_push(&d->scratch, &nodes, r.slots.data[k].idx);
	size_t total = 0;
	for (size_t k = 0; k < nodes.len; k++) total += NODE(d, nodes.data[k]).children.len;
	shcl_field *arr = (shcl_field *)arena_alloc(a, (total ? total : 1) * sizeof(shcl_field));
	size_t n = 0;
	for (size_t k = 0; k < nodes.len; k++) {
		ShclVecSize kids = NODE(d, nodes.data[k]).children;
		for (size_t j = 0; j < kids.len; j++) arr[n++] = field_of(d, a, kids.data[j], instance_path_of(d, a, &d->scratch, pl, kids.data[j]));
	}
	R.values = arr; R.n = n; return R;
}

shcl_str shcl_quote_segment(shcl_doc *d, const char *name, size_t len) {
	ShclStr in; in.p = name; in.n = len;
	ShclStr q = emit_name(&d->reads, in);
	if (q.p == in.p) q = s_dup(&d->reads, in); // bare passthrough: copy so the result outlives the caller's buffer
	shcl_str out; out.p = q.p; out.n = q.n;
	return out;
}

static shcl_status instances_in(shcl_doc *d, ShclArena *a, ShclStr p, shcl_str **out, size_t *n) {
	// Wildcard slots that did not resolve stay in the list as "" so indices
	// keep matching shcl_count.
	ShclResolved r;
	*n = 0;
	if (!resolve(d, p, &r)) { *out = (shcl_str *)arena_alloc(a, sizeof(shcl_str)); return SHCL_BAD_PATH; }
	if (r.kind == R_SLOTS) {
		size_t m = r.slots.len;
		shcl_str *arr = (shcl_str *)arena_alloc(a, (m ? m : 1) * sizeof(shcl_str));
		for (size_t k = 0; k < m; k++)
			arr[k] = r.slots.data[k].present ? value_display(a, &NODE(d, r.slots.data[k].idx).value) : s_empty();
		*out = arr; *n = m; return m ? SHCL_GOOD : SHCL_NOT_FOUND;
	}
	ShclVecSize nodes = {0};
	if (r.kind == R_ONE) ShclVecSize_push(a, &nodes, r.one);
	else if (r.kind == R_MANY) for (size_t k = 0; k < r.many.len; k++) ShclVecSize_push(a, &nodes, r.many.data[k]);
	shcl_str *arr = (shcl_str *)arena_alloc(a, (nodes.len ? nodes.len : 1) * sizeof(shcl_str));
	for (size_t k = 0; k < nodes.len; k++) arr[k] = value_display(a, &NODE(d, nodes.data[k]).value);
	*out = arr; *n = nodes.len; return r.kind == R_NONE ? SHCL_NOT_FOUND : SHCL_GOOD;
}
size_t shcl_instances(shcl_doc *d, const char *path, size_t plen, shcl_str **out) {
	shcl_read_str_list r = shcl_read_instances(d, path, plen);
	*out = r.values; return r.n;
}
shcl_read_str_list shcl_read_instances(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_str_list R; ShclStr p; p.p = path; p.n = plen;
	R.status = instances_in(d, &d->reads, p, &R.values, &R.n);
	return R;
}

size_t shcl_line(shcl_doc *d, const char *path, size_t plen) {
	return shcl_read_line(d, path, plen).value;
}
shcl_read_usize shcl_read_line(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_usize R; R.value = 0;
	ShclStr p; p.p = path; p.n = plen; size_t n = 0;
	R.status = node_at(d, p, &n);
	if (R.status == SHCL_GOOD) R.value = NODE(d, n).line; // writer-built nodes have 0
	return R;
}

int shcl_quoted(shcl_doc *d, const char *path, size_t plen) {
	ShclStr p; p.p = path; p.n = plen; ShclElement *el;
	if (scalar_at(d, p, &el) != SHCL_GOOD) return 0;
	return el_quoted(el);
}

int shcl_backtick(shcl_doc *d, const char *path, size_t plen) {
	ShclStr p; p.p = path; p.n = plen; ShclElement *el;
	if (scalar_at(d, p, &el) != SHCL_GOOD) return 0;
	return el->mark == MARK_BACKTICK;
}

shcl_str shcl_authored_name(shcl_doc *d, const char *path, size_t plen) {
	return shcl_read_authored_name(d, path, plen).value;
}
shcl_read_str shcl_read_authored_name(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_str R; R.value = s_empty();
	ShclStr p; p.p = path; p.n = plen; size_t n = 0;
	R.status = node_at(d, p, &n);
	if (R.status == SHCL_GOOD) R.value = node_authored(&NODE(d, n));
	return R;
}

/* A read's raw: the verbatim source value text when the value came from one
   source line, else the display form (writer-built, stacked list, raw block -
   shapes with no one-line source spelling). */
static ShclStr raw_of(shcl_doc *d, size_t n) {
	if (NODE(d, n).src.n) return NODE(d, n).src;
	return value_display(&d->reads, &NODE(d, n).value);
}
shcl_str shcl_raw_text(shcl_doc *d, const char *path, size_t plen) {
	return shcl_read_raw_text(d, path, plen).value;
}
shcl_read_str shcl_read_raw_text(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_str R; R.value = s_empty();
	ShclStr p; p.p = path; p.n = plen; size_t n = 0;
	R.status = node_at(d, p, &n);
	if (R.status == SHCL_GOOD) R.value = raw_of(d, n);
	return R;
}

shcl_value_kind shcl_kind(shcl_doc *d, const char *path, size_t plen) {
	return shcl_read_kind(d, path, plen).value;
}
shcl_read_value_kind shcl_read_kind(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_value_kind R; R.value = SHCL_KIND_EMPTY;
	ShclStr p; p.p = path; p.n = plen; size_t n = 0;
	R.status = node_at(d, p, &n);
	if (R.status != SHCL_GOOD) return R;
	switch (NODE(d, n).value.kind) {
	case V_EMPTY: R.value = SHCL_KIND_EMPTY; break;
	case V_CELL: R.value = SHCL_KIND_SCALAR; break;
	case V_ARRAY: R.value = SHCL_KIND_ARRAY; break;
	case V_RAW: R.value = SHCL_KIND_RAW; break;
	}
	return R;
}

size_t shcl_lines(shcl_doc *d, const char *path, size_t plen, size_t **out) {
	shcl_read_usize_list r = shcl_read_lines(d, path, plen);
	*out = r.values; return r.n;
}
shcl_read_usize_list shcl_read_lines(shcl_doc *d, const char *path, size_t plen) {
	// Wildcard slots that did not resolve stay in the list as 0 so indices
	// keep matching shcl_count.
	shcl_read_usize_list R; R.n = 0; R.status = SHCL_GOOD;
	ShclArena *a = &d->reads; ShclStr p; p.p = path; p.n = plen;
	ShclResolved r;
	if (!resolve(d, p, &r)) R.status = SHCL_BAD_PATH;
	else if (r.kind == R_NONE || (r.kind == R_SLOTS && r.slots.len == 0)) R.status = SHCL_NOT_FOUND;
	if (R.status != SHCL_GOOD) { R.values = (size_t *)arena_alloc(a, sizeof(size_t)); return R; }
	if (r.kind == R_SLOTS) {
		size_t m = r.slots.len;
		size_t *arr = (size_t *)arena_alloc(a, m * sizeof(size_t));
		for (size_t k = 0; k < m; k++)
			arr[k] = r.slots.data[k].present ? NODE(d, r.slots.data[k].idx).line : 0;
		R.values = arr; R.n = m; return R;
	}
	ShclVecSize nodes = {0};
	if (r.kind == R_ONE) ShclVecSize_push(a, &nodes, r.one);
	else if (r.kind == R_MANY) for (size_t k = 0; k < r.many.len; k++) ShclVecSize_push(a, &nodes, r.many.data[k]);
	size_t *arr = (size_t *)arena_alloc(a, (nodes.len ? nodes.len : 1) * sizeof(size_t));
	for (size_t k = 0; k < nodes.len; k++) arr[k] = NODE(d, nodes.data[k]).line; // writer-built nodes have 0
	R.values = arr; R.n = nodes.len; return R;
}

size_t shcl_children(shcl_doc *d, const char *path, size_t plen, shcl_str **out) {
	shcl_read_str_list r = shcl_read_children(d, path, plen);
	*out = r.values; return r.n;
}
shcl_read_str_list shcl_read_children(shcl_doc *d, const char *path, size_t plen) {
	// Names come back as stored (already arena-owned); only the array is new.
	shcl_read_str_list R; R.n = 0; R.status = SHCL_GOOD;
	ShclArena *a = &d->reads; ShclStr p; p.p = path; p.n = plen;
	arena_reset(&d->scratch); // the node list is dead after the call
	ShclVecSize nodes = {0};
	if (s_trim(p).n == 0) {
		ShclVecSize_push(&d->scratch, &nodes, ROOT);
	} else {
		ShclResolved r;
		if (!resolve(d, p, &r)) R.status = SHCL_BAD_PATH;
		else if (r.kind == R_NONE || (r.kind == R_SLOTS && r.slots.len == 0)) R.status = SHCL_NOT_FOUND;
		if (R.status != SHCL_GOOD) { R.values = (shcl_str *)arena_alloc(a, sizeof(shcl_str)); return R; }
		if (r.kind == R_ONE) ShclVecSize_push(&d->scratch, &nodes, r.one);
		else if (r.kind == R_MANY) for (size_t k = 0; k < r.many.len; k++) ShclVecSize_push(&d->scratch, &nodes, r.many.data[k]);
		else if (r.kind == R_SLOTS)
			for (size_t k = 0; k < r.slots.len; k++)
				if (r.slots.data[k].present) ShclVecSize_push(&d->scratch, &nodes, r.slots.data[k].idx);
	}
	size_t total = 0;
	for (size_t k = 0; k < nodes.len; k++) total += NODE(d, nodes.data[k]).children.len;
	shcl_str *arr = (shcl_str *)arena_alloc(a, (total ? total : 1) * sizeof(shcl_str));
	size_t n = 0;
	for (size_t k = 0; k < nodes.len; k++) {
		ShclVecSize kids = NODE(d, nodes.data[k]).children;
		for (size_t j = 0; j < kids.len; j++) { arr[n].p = NODE(d, kids.data[j]).name.p; arr[n].n = NODE(d, kids.data[j]).name.n; n++; }
	}
	R.values = arr; R.n = n; return R;
}

// --- Writer ------------------------------------------------------------------
// The reverse of the reads. Reads and shcl_to_canonical walk the children vecs,
// so mutating the arena directly is enough - the parser's child map is gone by
// now. New value text is dup'd into the arena; the caller's buffers may go away.

static ShclStr w_dupz(ShclArena *a, const char *p, size_t n) { ShclStr s; s.p = p; s.n = n; return s_dup(a, s); }
static ShclStr w_int_text(ShclArena *a, int64_t v) { char b[32]; int n = snprintf(b, sizeof b, "%lld", (long long)v); return w_dupz(a, b, (size_t)n); }
static ShclStr w_float_text(ShclArena *a, double v) { char b[SHCL_FLOAT_BUF]; size_t n = shcl_format_float(v, b); return w_dupz(a, b, n); }
static ShclStr w_bool_text(int v) { return v ? s_lit("true") : s_lit("false"); }
static ShclStr w_dt_text(ShclArena *a, const shcl_datetime *dt) { char b[SHCL_DT_BUF]; size_t n = shcl_datetime_str(dt, b); return w_dupz(a, b, n); }
/* Whether a datetime's canonical spelling reads back as the same value: the
   setter's inverse-of-the-read promise, checked by making the round trip. */
static int dt_reads_back(ShclArena *scratch, const shcl_datetime *dt) {
	char b[SHCL_DT_BUF]; ShclStr t; t.p = b; t.n = shcl_datetime_str(dt, b);
	shcl_datetime back;
	if (!parse_datetime(scratch, t, &back)) return 0;
	if (back.has_date != dt->has_date || back.has_time != dt->has_time || back.has_second != dt->has_second || back.has_frac != dt->has_frac || back.zone != dt->zone) return 0;
	if (dt->has_date && (back.year != dt->year || back.month != dt->month || back.day != dt->day)) return 0;
	if (dt->has_time && (back.hour != dt->hour || back.minute != dt->minute || (dt->has_second && back.second != dt->second))) return 0;
	if (dt->has_frac && !s_eq(back.frac, dt->frac)) return 0;
	if (dt->zone == SHCL_ZONE_OFFSET && back.off_min != dt->off_min) return 0;
	return 1;
}


/* Defined with the emitter: each check is the emitted spelling read back. */
static ShclStr value_half(ShclArena *a, ShclArena *tmp, ShclStr text, ShclTokens *out);
static int value_reads_back(ShclArena *a, const ShclValue *v);
static int fence_reads_back(ShclArena *a, const ShclRawVal *r);
static int value_is_utf8(const ShclValue *v);
static int shcl_utf8_valid(const char *p, size_t n);
static int name_reads_back(ShclArena *a, ShclStr name);
static int comment_line(ShclArena *a, ShclStr text, ShclStr *out);

// Pick a backtick fence long enough that no content line closes it early.
static void w_choose_fence(ShclStr content, unsigned char *fc, size_t *fl) {
	size_t maxrun = 0, start = 0;
	for (size_t i = 0;; i++) {
		if (i == content.n || content.p[i] == '\n') {
			ShclStr t = s_trim_sp_tab(s_slice(content, start, i));
			if (t.n > 0) {
				int all = 1;
				for (size_t k = 0; k < t.n; k++) if (t.p[k] != '`') { all = 0; break; }
				if (all && t.n > maxrun) maxrun = t.n;
			}
			if (i == content.n) break;
			start = i + 1;
		}
	}
	*fc = '`'; *fl = maxrun + 1 < 3 ? 3 : maxrun + 1;
}

static int backtick_holds(ShclStr t);
static ShclValue w_cell1(ShclArena *a, ShclStr text) {
	ShclValue v; memset(&v, 0, sizeof v); v.kind = V_CELL;
	ShclElement *e = (ShclElement *)arena_alloc(a, sizeof(ShclElement)); *e = new_scalar(text);
	v.els = e; v.nels = 1; return v;
}
// An array setter's value: written in brackets whatever its length, so one
// element is `[80]` and none is `[]`.
static ShclValue w_array(ShclArena *a, const ShclStr *texts, size_t n) {
	ShclValue v; memset(&v, 0, sizeof v); v.kind = V_ARRAY;
	ShclElement *els = (ShclElement *)arena_alloc(a, (n ? n : 1) * sizeof(ShclElement));
	for (size_t i = 0; i < n; i++) els[i] = new_element(texts[i]);
	v.els = els; v.nels = n; return v;
}

static void restep(ShclVecLead *v);
static void index_drop(shcl_doc *d);
/* settle_block, dropping the name index when a list joined an empty binding,
   since that moves fields to another parent. */
static void w_settle(shcl_doc *d, size_t n, size_t from) {
	if (settle_block(d, n, from)) index_drop(d);
}

static size_t w_new_child(shcl_doc *d, size_t parent, ShclStr name, ShclStr name_src, ShclValue value) {
	/* A list written stacked would get the child after its elements, which
	   reloads as E001, so it goes inline. */
	if (stacks(&NODE(d, parent)) && unstack(d, &NODE(d, parent))) refile(d, parent);
	ShclArena *a = &d->arena;
	size_t idx = d->nodes.len;
	ShclNode n; memset(&n, 0, sizeof n);
	n.name = s_dup(a, name); n.name_src = spelled(a, name, name_src); n.value = value; n.parent = parent;
	/* Hand-written files separate top-level sections with a blank line;
	   writer-built ones do the same (the emitter never blanks line 1). */
	n.blank_before = (parent == ROOT);
	nodes_push(d, n);
	ShclVecSize_push(a, &NODE(d, parent).children, idx);
	if (d->index_built == 1) index_append(d, name_key(parent, name), idx);
	/* Kept lines that end the block stay where they were, so the new field
	   goes after the last of them, as a reload files them. The comments
	   after it stay at the end, and so does a kept line the settle wrote as
	   a comment, since a reload reads it as one. */
	ShclVecLead *tail = parent == ROOT ? &d->orphans : NODE(d, parent).trivia ? &NODE(d, parent).trivia->inside : NULL;
	size_t k = tail ? tail->len : 0;
	while (k > 0 && tail->data[k - 1].text.n && tail->data[k - 1].text.p[0] == '#') k--;
	if (k > 0) {
		ShclVecLead lines; memset(&lines, 0, sizeof lines);
		for (size_t j = 0; j < k; j++) ShclVecLead_push(a, &lines, tail->data[j]);
		memmove(tail->data, tail->data + k, (tail->len - k) * sizeof *tail->data);
		tail->len -= k;
		restep(tail);
		triv_mut(a, &NODE(d, idx))->leading = lines;
	}
	w_settle(d, parent, NODE(d, parent).children.len - 1);
	return idx;
}

/* The validation walk w_check_set_path and w_place share. `trail`, when non-NULL,
   receives where each segment ended up - (size_t)-1 from the point the path falls
   off the existing tree - so w_place can create from exactly there instead of
   scanning the path and walking the tree a second time. `ps` is the caller's
   already-scanned path, so the scan happens once too. */
static shcl_set_status w_probe_write(shcl_doc *d, ShclArena *a, const ShclPathScan *psp, size_t *trail) {
	const ShclPathScan ps = *psp;
	if (!ps.ok) return SHCL_SET_BAD_PATH;
	if (ps.has_value) return SHCL_SET_VALUE_IN_PATH;
	if (ps.segs.len == 0) return SHCL_SET_BAD_PATH;
	/* Writer side of the load-time nesting cap: never create deeper. */
	if (ps.segs.len > SHCL_MAX_DEPTH) return SHCL_SET_TOO_DEEP;
	if (!trail) trail = (size_t *)arena_alloc(a, ps.segs.len * sizeof(size_t));
	/* Once this probe falls off the existing tree, a later `(k)` can never
	   match (fresh intermediates are created childless), so an index segment
	   past that point is unresolvable. */
	int off = 0; size_t pr = ROOT;
	for (size_t i = 0; i < ps.segs.len; i++) {
		ShclSegment *seg = &ps.segs.data[i];
		if (seg->star) return SHCL_SET_WILDCARD;
		if (seg->sel.tag == SEL_WILDCARD) return SHCL_SET_WILDCARD;
		if (seg->sel.tag == SEL_INDEX) {
			if (off) return SHCL_SET_NO_SUCH_INDEX;
			ShclVecSize matches = {0};
			children_named(d, a, pr, seg->name, &matches);
			if (seg->sel.index >= (uint64_t)matches.len) return SHCL_SET_NO_SUCH_INDEX;
			pr = matches.data[seg->sel.index];
		} else if (!off) {
			size_t found = (size_t)-1;
			ShclStr want = (seg->sel.tag == SEL_VALUE) ? seg->sel.value : s_empty();
			ShclVecSize cands = {0};
			children_named(d, a, pr, seg->name, &cands);
			/* A write agrees with the read after it, which would say
			   Multiple, so it never picks one instance for the caller. */
			for (size_t k = 0; k < cands.len; k++) {
				size_t c = cands.data[k];
				if (seg->sel.tag == SEL_VALUE && !(single_scalar(&NODE(d, c).value) && s_eq(disp_key(a, &NODE(d, c).value), want))) continue;
				if (found != (size_t)-1) return SHCL_SET_MULTIPLE;
				found = c;
			}
			if (found == (size_t)-1) off = 1; else pr = found;
		}
		trail[i] = off ? (size_t)-1 : pr;
	}
	/* Nothing is created until every segment the write would create is known
	   to read back: the name through the name escaper, an instance selector
	   as the value it binds, and the first under a field that takes a field
	   under it, which an array does not (E028). These come after the walk,
	   so a reason it finds further on still wins. */
	for (size_t i = 0; i < ps.segs.len; i++) {
		const ShclSegment *seg = &ps.segs.data[i];
		if (trail[i] != (size_t)-1) continue;
		if (i > 0 && trail[i - 1] != (size_t)-1 && NODE(d, trail[i - 1]).value.kind == V_ARRAY) return SHCL_SET_UNDER_ARRAY;
		if (!name_reads_back(a, seg->name)) return SHCL_SET_BAD_PATH;
		if (seg->sel.tag == SEL_VALUE) {
			ShclValue sv = w_cell1(a, seg->sel.value);
			if (!value_reads_back(a, &sv)) return SHCL_SET_BAD_PATH;
		}
	}
	return SHCL_SET_OK;
}

// Whether a write at this path could go ahead - the validation walk w_place
// runs before creating anything. SHCL_SET_OK means w_place's gate would pass;
// nothing is created. Temporaries (scan, compare strings) go into `a`.
static shcl_set_status w_check_set_path(shcl_doc *d, ShclArena *a, ShclStr path) {
	ShclPathScan ps = scan_lookup(a, path);
	return w_probe_write(d, a, &ps, NULL);
}

static size_t w_set_child(shcl_doc *d, size_t parent, ShclStr name, ShclStr name_src, ShclValue value, ShclStr path);

/* The node a write at this path lands on when it is already there. */
static int w_write_target(shcl_doc *d, ShclStr path, size_t *out) {
	ShclArena *t = &d->scratch;
	ShclPathScan ps = scan_lookup(t, path);
	size_t *trail = (size_t *)arena_alloc(t, (ps.segs.len ? ps.segs.len : 1) * sizeof(size_t));
	if (w_probe_write(d, t, &ps, trail) != SHCL_SET_OK || !ps.segs.len || trail[ps.segs.len - 1] == (size_t)-1) return 0;
	*out = trail[ps.segs.len - 1];
	return 1;
}

// Walk (creating as needed) to the node a write targets. A step that matches
// more than one instance is refused (SHCL_SET_MULTIPLE). Returns SHCL_SET_OK +
// *out, or the reason w_check_set_path gives when the path is unusable for a
// write. Validation runs first, so a doomed path leaves no half-created
// intermediates behind. A setter creating a field deals with the kept lines of
// its name, as w_set_child says.
static shcl_set_status w_place(shcl_doc *d, ShclStr path, int setter, size_t *out) {
	ShclArena *a = &d->arena;
	// The probe, the scan, and the compare strings are dead once this returns,
	// so they go through scratch (reset like resolve's; no resolve runs in
	// here) - repeated setters must not grow the doc. Only what w_new_child
	// dups persists.
	ShclArena *t = &d->scratch;
	arena_reset(t);
	ShclPathScan ps = scan_lookup(t, path);
	size_t *trail = (size_t *)arena_alloc(t, (ps.segs.len ? ps.segs.len : 1) * sizeof(size_t));
	shcl_set_status checked = w_probe_write(d, t, &ps, trail);
	if (checked != SHCL_SET_OK) return checked;
	size_t cur = ROOT;
	for (size_t i = 0; i < ps.segs.len; i++) {
		const ShclSegment *seg = &ps.segs.data[i];
		/* The probe already resolved every segment that exists; only the tail
		   it fell off has anything to create. */
		if (trail[i] != (size_t)-1) { cur = trail[i]; continue; }
		ShclValue v;
		if (seg->sel.tag == SEL_NONE) v = v_empty();
		else if (seg->sel.tag == SEL_VALUE) v = w_cell1(a, s_dup(a, seg->sel.value));
		/* Unreachable: w_probe_write refuses a wildcard outright and an
		   unresolvable index, so neither reaches an empty trail slot. Belt
		   only. */
		else if (seg->sel.tag == SEL_INDEX) return SHCL_SET_NO_SUCH_INDEX;
		else return SHCL_SET_WILDCARD;
		cur = setter ? w_set_child(d, cur, seg->name, seg->name_src, v, path) : w_new_child(d, cur, seg->name, seg->name_src, v);
	}
	*out = cur; return SHCL_SET_OK;
}

/* The write-side twin of settle_fence_trailing: only the written name's
   instances can change, and walking them off the index keeps a write off the
   rest of the block. */
static size_t w_join_fence_name(shcl_doc *d, size_t parent, ShclStr name);
static void w_settle_fence_name(shcl_doc *d, size_t parent, ShclStr name) {
	size_t joined = w_join_fence_name(d, parent, name);
	if (joined == NIL) return;
	ShclVecSize *pk = &NODE(d, parent).children;
	size_t w = 0;
	for (size_t j = 0; j < pk->len; j++) if (pk->data[j] != joined) pk->data[w++] = pk->data[j];
	pk->len = w;
}

/* w_settle_fence_name, but for a list that joined an empty binding: the
   caller takes that one out of the parent's list. There's one at most, since
   the binding isn't empty after it, and NIL is none. */
static size_t w_join_fence_name(shcl_doc *d, size_t parent, ShclStr name) {
	size_t joined = NIL;
	ShclVecSize cands = {0};
	children_named(d, &d->scratch, parent, name, &cands);
	size_t empty = NIL;
	ShclVecSize lists = {0};
	for (size_t k = 0; k < cands.len; k++) {
		size_t c = cands.data[k];
		unstack_joined(d, &lists, c);
		if (stacks(&NODE(d, c))) ShclVecSize_push(&d->scratch, &lists, c);
		ShclNode *nd = &NODE(d, c);
		if (empty != NIL && nd->value.kind == V_RAW && nd->trivia && nd->trivia->trailing.n) trailing_to_leading(d, nd);
		else if (empty != NIL && stacks(nd)) {
			if (!fold_list_into_empty(d, empty, c)) continue;
			joined = c;
			if (d->index_built == 1) {
				index_unlink(d, name_key(parent, name), c);
				/* The binding had no fields, so all of them came over. */
				ShclVecSize moved = NODE(d, empty).children;
				for (size_t m = 0; m < moved.len; m++) {
					ShclStr nm = NODE(d, moved.data[m]).name;
					index_unlink(d, name_key(c, nm), moved.data[m]);
					index_append(d, name_key(empty, nm), moved.data[m]);
				}
			}
		}
		else if (v_is_empty(&nd->value) && empty == NIL) empty = c;
	}
	return joined;
}

/* Folding moves the loser's children up a level, where they can collide with
   the survivor's own. The parser's fold is depth-first for the same reason;
   only a node that just received children can hold a new pair. */
static int beside_kept(shcl_doc *d, ShclNode *nd, ShclVecLead *left, int owed);
static void adopt(shcl_doc *d, ShclHeir to, ShclVecLead *lines, int blank);
static void adopt_by(shcl_doc *d, ShclHeir to, ShclVecLead *lines, int blank, ShclPlaces *pl);
static ShclHeir heir_at(const shcl_doc *d, size_t parent, size_t at);
static ShclVecLead *spot_list(shcl_doc *d, size_t n, ShclSpot spot);
static void w_fold_dups_below(shcl_doc *d, size_t start) {
	ShclArena *t = &d->scratch;
	ShclVecSize stack = {0};
	ShclVecSize_push(t, &stack, start);
	while (stack.len) {
		size_t parent = stack.data[--stack.len];
		ShclCMap first; memset(&first, 0, sizeof first);
		/* Off the parent while it is rebuilt, as in Rust, so adopt finds no
		   place to file at; the settle below files the whole list. */
		ShclVecSize kids = NODE(d, parent).children;
		ShclVecSize *ch = &kids;
		NODE(d, parent).children.len = 0;
		if (ch->len) cmap_reserve(t, &first, ch->len);
		size_t w = 0;
		/* What a folded node leaves, as in w_collapse_dup, for the next node
		   that stays. */
		ShclVecLead left = {0};
		int blank = 0;
		for (size_t k = 0; k < ch->len; k++) {
			size_t c = ch->data[k];
			uint64_t h = merge_hash(NODE(d, c).name, &NODE(d, c).value);
			size_t survivor = (size_t)-1;
			for (ShclCMapEnt *e = cmap_first(&first, h); e; e = cmap_next(e, h))
				if (merge_eq(NODE(d, e->val).name, &NODE(d, e->val).value, NODE(d, c).name, &NODE(d, c).value)) { survivor = e->val; break; }
			if (survivor != (size_t)-1) {
				blank = beside_kept(d, &NODE(d, c), &left, blank);
				ShclVecSize moved = NODE(d, c).children;
				fold_node_into(d, survivor, c);
				sort_item_lines(d, survivor);
				if (d->index_built == 1) {
					index_unlink(d, name_key(parent, NODE(d, c).name), c);
					for (size_t m = 0; m < moved.len; m++) {
						ShclStr nm = NODE(d, moved.data[m]).name;
						index_unlink(d, name_key(c, nm), moved.data[m]);
						index_append(d, name_key(survivor, nm), moved.data[m]);
					}
				}
				ShclVecSize_push(t, &stack, survivor);
			} else {
				cmap_put(t, &first, h, c);
				adopt(d, (ShclHeir){.kind = HEIR_NEXT, .node = c, .above = DEAD}, &left, blank);
				blank = 0;
				ch->data[w++] = c;
			}
		}
		ch->len = w;
		NODE(d, parent).children = kids;
		adopt(d, (ShclHeir){.kind = HEIR_LAST, .node = parent}, &left, blank);
		w_settle(d, parent, 1);
	}
}

/* A written value may now collide with a same-named sibling under the in-file
   merge rule; fold the pair the way a reparse would (earlier sibling survives,
   later one folds children and trivia in) so Writer output stays a formatter
   fixpoint. */
static void w_collapse_dup(shcl_doc *d, size_t node) {
	size_t parent = NODE(d, node).parent;
	const ShclNode *me = &NODE(d, node);
	ShclVecSize cands = {0};
	children_named(d, &d->scratch, parent, me->name, &cands);
	size_t other = (size_t)-1;
	for (size_t k = 0; k < cands.len; k++) {
		size_t c = cands.data[k];
		if (c != node && merge_eq(NODE(d, c).name, &NODE(d, c).value, me->name, &me->value)) { other = c; break; }
	}
	if (other == (size_t)-1) return;
	ShclVecSize ch = NODE(d, parent).children;
	size_t pos_node = (size_t)-1, pos_other = (size_t)-1;
	for (size_t k = 0; k < ch.len; k++) {
		if (ch.data[k] == node) pos_node = k;
		else if (ch.data[k] == other) pos_other = k;
	}
	size_t survivor = (pos_other < pos_node) ? other : node;
	size_t loser = (survivor == node) ? other : node;
	size_t at = (survivor == node) ? pos_other : pos_node;
	/* The data does not change, so the kept lines beside the loser stay where
	   they were, as a remove leaves them. Only the comments written against
	   it go with it. */
	ShclVecLead left = {0};
	int blank = beside_kept(d, &NODE(d, loser), &left, 0);
	ShclVecSize moved = NODE(d, loser).children;
	fold_node_into(d, survivor, loser);
	sort_item_lines(d, survivor);
	ShclVecSize *pk = &NODE(d, parent).children;
	size_t w = 0;
	for (size_t k = 0; k < pk->len; k++) if (pk->data[k] != loser) pk->data[w++] = pk->data[k];
	pk->len = w;
	adopt(d, heir_at(d, parent, at), &left, blank);
	w_settle(d, parent, 1);
	if (d->index_built == 1) {
		index_unlink(d, name_key(parent, NODE(d, loser).name), loser);
		for (size_t k = 0; k < moved.len; k++) {
			ShclStr nm = NODE(d, moved.data[k]).name;
			index_unlink(d, name_key(loser, nm), moved.data[k]);
			index_append(d, name_key(survivor, nm), moved.data[k]);
		}
	}
	w_fold_dups_below(d, survivor);
}

/* The setters encode into the document arena before the path is validated, and
   a bump arena never gives that back - a refused 20 MB write used to cost the
   document 85 MB permanently. w_place allocates only in scratch until its
   probe passes, so on a refusal nothing but the encoded value sits past the
   mark. The mark is taken by the caller, before it encodes. A value refused
   by its read-back is checked in scratch, and nothing resets scratch after a
   refusal, so it goes back here. */
/* The instance a write of v at path would fold into: one with that value,
   beside the one a (value) selector at the end of the path would make.
   (size_t)-1 when the selector finds one, or the path is not Ok. Its work
   goes through scratch, as w_place's does. */
static size_t w_same_instance(shcl_doc *d, ShclStr path, const ShclValue *v) {
	ShclArena *t = &d->scratch;
	arena_reset(t);
	ShclPathScan ps = scan_lookup(t, path);
	if (!ps.ok || !ps.segs.len) return (size_t)-1;
	const ShclSegment *last = &ps.segs.data[ps.segs.len - 1];
	if (last->sel.tag != SEL_VALUE) return (size_t)-1;
	size_t *trail = (size_t *)arena_alloc(t, ps.segs.len * sizeof(size_t));
	if (w_probe_write(d, t, &ps, trail) != SHCL_SET_OK || trail[ps.segs.len - 1] != (size_t)-1) return (size_t)-1;
	size_t parent = ps.segs.len > 1 ? trail[ps.segs.len - 2] : ROOT;
	if (parent == (size_t)-1) return (size_t)-1;
	ShclVecSize cands = {0};
	children_named(d, t, parent, last->name, &cands);
	for (size_t k = 0; k < cands.len; k++)
		if (merge_eq(NODE(d, cands.data[k]).name, &NODE(d, cands.data[k]).value, last->name, v)) return cands.data[k];
	return (size_t)-1;
}

/* Where a lead sits: its list, the node that list is on, and its place in it. */
typedef struct { ShclSite site; size_t owner, k; } ShclKeptAt;
static int comment_out_kept(shcl_doc *d, size_t parent, ShclStr name, ShclStr path, int anchor, ShclKeptAt *first);
static void refile_noted(shcl_doc *d, size_t parent, size_t owed);
/* An overwrite keeps the quote kind the old value was written in, when the
   new text can be written that way (value-syntax.md, Canonical output). The
   kind is the one a save writes, so the answer is the same after a reload.
   A thousands number stays bare whatever it replaces, since in quotes Loose
   would read it as a number (spec.md). */
static void keep_mark(ShclArena *a, const ShclValue *old, ShclValue *now) {
	if (old->kind != V_CELL || now->kind != V_CELL) return;
	const ShclElement *was = &old->els[0];
	ShclElement *el = &now->els[0];
	if (thousands_number(NULL, el->text, NULL, NULL)) return;
	ShclStr written = emit_scalar(a, was);
	ShclElMark mark; int fits;
	if (written.n && written.p[0] == '\'') { mark = MARK_SINGLE; fits = !memchr(el->text.p, '\'', el->text.n); }
	else if (written.n && written.p[0] == '"') { mark = MARK_DOUBLE; fits = !memchr(el->text.p, '"', el->text.n); }
	else if (written.n && written.p[0] == '`' && was->mark == MARK_BACKTICK) { mark = MARK_BACKTICK; fits = backtick_holds(el->text); }
	else return;
	if (!fits) return;
	ShclElMark before = el->mark;
	el->mark = mark;
	if (!value_reads_back(a, now)) el->mark = before;
}

/* A refused value still answers with the path's reason when the path is wrong
   too, as shcl_check_set_path would. Asked only once a write has failed, so
   one that applies walks the path once. Nothing resets scratch after a
   refusal, so it goes back here. */
static shcl_set_status w_refuse(shcl_doc *d, ShclStr path, shcl_set_status why) {
	arena_reset(&d->scratch);
	shcl_set_status bad = w_check_set_path(d, &d->scratch, path);
	arena_reset(&d->scratch);
	return bad != SHCL_SET_OK ? bad : why;
}

/* keep_quotes: whether an overwrite keeps the old value's quote kind. A
   literal says its own quotes, so it does not. */
static shcl_set_status w_set_marked_as(shcl_doc *d, ShclStr path, ShclValue v, ShclMark m, int keep_quotes) {
	size_t idx;
	if (!value_reads_back(&d->scratch, &v)) {
		/* Asked before the release, which takes the value's text with it. */
		shcl_set_status why = SHCL_SET_NO_READ_BACK;
		if (!value_is_utf8(&v)) why = SHCL_SET_NOT_UTF8;
		else if (v.kind == V_RAW && !fence_reads_back(&d->scratch, v.raw)) why = SHCL_SET_BAD_RAW_INFO;
		else if (v.kind == V_RAW) why = SHCL_SET_BAD_RAW_BODY;
		arena_release(&d->arena, m);
		return w_refuse(d, path, why);
	}
	if (d->probe) { arena_release(&d->arena, m); arena_reset_smallest(&d->scratch); return SHCL_SET_OK; }
	size_t fresh = d->nodes.len;
	/* A field with lines under it takes one plain value or none (E028).
	   w_write_target finds it only on a path that checks Ok. */
	if (v.kind == V_ARRAY) {
		size_t n;
		if (w_write_target(d, path, &n) && NODE(d, n).children.len) { arena_release(&d->arena, m); return SHCL_SET_HAS_CHILDREN; }
	}
	/* A new instance with a value one already has would fold into that one,
	   so the set is a set of that one, which leaves its lines be. */
	shcl_set_status placed = SHCL_SET_OK;
	idx = w_same_instance(d, path, &v);
	if (idx == (size_t)-1) placed = w_place(d, path, 1, &idx);
	if (placed != SHCL_SET_OK) { arena_release(&d->arena, m); return placed; }
	if (keep_quotes) keep_mark(&d->scratch, &NODE(d, idx).value, &v);
	/* A list written stacked stays stacked, as an overwrite keeps quotes,
	   unless there is nothing left to stack. */
	int stacked = stacks(&NODE(d, idx)) && v.kind == V_ARRAY && v.nels;
	NODE(d, idx).value = v;
	NODE(d, idx).src = s_empty(); /* written value has no source spelling */
	/* No longer the list the lines among its elements sat in. */
	if (unstack(d, &NODE(d, idx))) refile(d, idx);
	NODE(d, idx).star_list = stacked;
	/* w_place has already done it for a field it created. After the unstack,
	   so a line of its name from among the items, now above it, is a comment
	   too. */
	if (idx < fresh && d->kept_owed > 0) {
		size_t owed = d->kept_owed;
		comment_out_kept(d, NODE(d, idx).parent, NODE(d, idx).name, path, 0, NULL);
		refile_noted(d, NODE(d, idx).parent, owed);
	}
	/* An empty binding or a raw block can put a fence after an empty sibling of its name, and a stacked list can take a later sibling's kept array line on a reload. */
	int fence_side = v.kind == V_EMPTY || v.kind == V_RAW || stacks(&NODE(d, idx));
	size_t parent = NODE(d, idx).parent;
	ShclStr name = NODE(d, idx).name;
	w_collapse_dup(d, idx);
	if (fence_side) w_settle_fence_name(d, parent, name);
	settle_first_blank(d);
	resettle_kept(d);
	return SHCL_SET_OK;
}
static shcl_set_status w_set_marked(shcl_doc *d, ShclStr path, ShclValue v, ShclMark m) { return w_set_marked_as(d, path, v, m, 1); }

shcl_doc *shcl_new(void) { return shcl_parse("", 0); }

/* The real nodes a path reaches, every node behind a wildcard slot included,
   for the calls that act on the whole match. The list is in scratch until the
   next resolve. SHCL_NOT_FOUND when there are none, so a wildcard whose slots
   all miss is SHCL_NOT_FOUND here, unlike shcl_read_count. */
static shcl_status targets_at(shcl_doc *d, ShclStr p, ShclVecSize *out) {
	ShclResolved r; ShclVecSize found = {0};
	*out = found;
	if (!resolve_group(d, p, &r)) return SHCL_BAD_PATH;
	if (r.kind == R_ONE) ShclVecSize_push(&d->scratch, &found, r.one);
	else if (r.kind == R_MANY) found = r.many;
	else if (r.kind == R_SLOTS) for (size_t i = 0; i < r.slots.len; i++) if (r.slots.data[i].present) ShclVecSize_push(&d->scratch, &found, r.slots.data[i].idx);
	*out = found;
	return found.len ? SHCL_GOOD : SHCL_NOT_FOUND;
}

int shcl_exists(shcl_doc *d, const char *path, size_t plen) {
	return shcl_read_exists(d, path, plen).value;
}
shcl_read_bool shcl_read_exists(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_bool R; ShclStr p; p.p = path; p.n = plen; ShclVecSize targets;
	R.status = targets_at(d, p, &targets);
	R.value = R.status == SHCL_GOOD;
	return R;
}

static int heads_block(ShclArena *a, const ShclNode *node);
static int opened_by_kept(ShclArena *a, const ShclNode *node);

/* A reload starts a comment run at 0 and steps one level at a time past the
   comment or kept field line before it, so a comment left after the line it
   sat under went is pulled back to fit. */
static void restep(ShclVecLead *v) {
	size_t room = 0;
	for (size_t k = 0; k < v->len; k++) {
		if (is_field(v->data[k].text)) { room = v->data[k].depth + 1; continue; }
		if (!(v->data[k].text.n && v->data[k].text.p[0] == '#')) continue;
		if (v->data[k].depth > room) v->data[k].depth = room;
		room = v->data[k].depth + 1;
	}
}

/* What a remove of this node leaves of its lines, by design.md's kept-lines
   table, onto the end of left: the kept lines beside it, with the comments
   that sit with them, and the comments a blank sets off from it below. Above
   it that is everything up to its last kept line, below it everything from
   its first kept line or blank, so a comment written against the node goes
   with it. The kept line written in place of its `name:` line goes too. What
   goes stays on the node, where a fold of two instances still wants it.
   The blank above the node goes on the first line left under it, else it is
   still owed, and the return says so. owed is a blank from a node just above
   that went too. */
static int beside_kept(shcl_doc *d, ShclNode *nd, ShclVecLead *left, int owed) {
	int heads = heads_block(&d->scratch, nd);
	int blank = owed || nd->blank_before;
	nd->blank_before = 0;
	ShclTrivia *t = nd->trivia;
	if (!t) return blank;
	size_t end = 0;
	for (size_t k = t->leading.len - (heads ? 1 : 0); k > 0; k--)
		if (lead_is_kept_line(&t->leading.data[k - 1])) { end = k; break; }
	for (size_t k = 0; k < end; k++) ShclVecLead_push(&d->arena, left, t->leading.data[k]);
	if (end) {
		memmove(t->leading.data, t->leading.data + end, (t->leading.len - end) * sizeof *t->leading.data);
		t->leading.len -= end;
	}
	if (t->leading.len && t->leading.data[0].blank_before) {
		blank = 1;
		t->leading.data[0].blank_before = 0;
	}
	size_t from = t->after.len;
	for (size_t k = 0; k < t->after.len; k++)
		if (lead_is_kept_line(&t->after.data[k]) || t->after.data[k].blank_before) { from = k; break; }
	size_t under = left->len;
	for (size_t k = from; k < t->after.len; k++) ShclVecLead_push(&d->arena, left, t->after.data[k]);
	t->after.len = from;
	if (under < left->len && left->data) {
		left->data[under].blank_before = left->data[under].blank_before || blank;
		blank = 0;
	}
	return blank;
}

/* The range of lines a load's fold or re-mention gave this node from a later
   line: its leading lines from the first read after its own line, but the
   kept line written in place of its line. 0 with none there. */
static int folded_from(shcl_doc *d, ShclNode *nd, size_t *from_out, size_t *end_out) { // NOLINT(bugprone-easily-swappable-parameters): from, then end, as the Rust twin returns them
	ShclTrivia *t = nd->trivia;
	if (!t) return 0;
	size_t from = t->leading.len;
	for (size_t k = 0; k < t->leading.len; k++)
		if (t->leading.data[k].line > nd->line) { from = k; break; }
	if (from == t->leading.len) return 0;
	size_t end = t->leading.len - (heads_block(&d->scratch, nd) ? 1 : 0);
	*from_out = from; *end_out = end;
	return end > from;
}

/* What adopt_folded hands on: the parent, the child it goes above (past the
   last, the block's end), the line it was read at, the line when has is set,
   and the blank. seq keeps the lines of one fold in their order. */
typedef struct { size_t parent, at, line, seq; int has, blank; ShclLead l; } ShclFoldMove;
static int fold_move_cmp(const void *pa, const void *pb) {
	const ShclFoldMove *x = (const ShclFoldMove *)pa, *y = (const ShclFoldMove *)pb;
	if (x->parent != y->parent) return x->parent < y->parent ? -1 : 1;
	if (x->at != y->at) return x->at < y->at ? -1 : 1;
	if (x->line != y->line) return x->line < y->line ? -1 : 1;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}
static int fold_rec_cmp(const void *pa, const void *pb) {
	const ShclFoldRec *x = (const ShclFoldRec *)pa, *y = (const ShclFoldRec *)pb;
	if (x->node != y->node) return x->node < y->node ? -1 : 1;
	return x->line < y->line ? -1 : x->line > y->line;
}
/* For each move of adopt_folded, at holds the first child it may go above.
   Set it to the child the lines go above: the first at or past that one read
   after the line, or past the last. One sweep per parent from its end,
   keeping only the children no earlier one hides, so a fold far from its
   later instance doesn't walk every sibling between them. */
static int place_cmp(const void *pa, const void *pb) {
	const ShclFoldMove *x = *(const ShclFoldMove *const *)pa, *y = *(const ShclFoldMove *const *)pb;
	if (x->parent != y->parent) return x->parent < y->parent ? -1 : 1;
	if (x->at != y->at) return x->at > y->at ? -1 : 1;
	return 0;
}
static void place_folded(shcl_doc *d, ShclFoldMove *moves, size_t n) {
	ShclFoldMove **order = (ShclFoldMove **)arena_alloc(&d->scratch, n * sizeof *order);
	for (size_t m = 0; m < n; m++) order[m] = &moves[m];
	qsort((void *)order, n, sizeof *order, place_cmp);
	/* Child places, their lines rising toward the bottom. */
	for (size_t k = 0; k < n;) {
		size_t p = order[k]->parent;
		ShclVecSize kids = NODE(d, p).children;
		size_t *seen = (size_t *)arena_alloc(&d->scratch, (kids.len ? kids.len : 1) * sizeof *seen), nseen = 0;
		size_t next = kids.len;
		for (; k < n && order[k]->parent == p; k++) {
			ShclFoldMove *m = order[k];
			while (next > m->at) {
				next--;
				size_t line = NODE(d, kids.data[next]).line;
				while (nseen && NODE(d, kids.data[seen[nseen - 1]]).line <= line) nseen--;
				seen[nseen++] = next;
			}
			size_t lo = 0, hi = nseen;
			while (lo < hi) {
				size_t mid = lo + (hi - lo) / 2;
				if (NODE(d, kids.data[seen[mid]]).line > m->line) lo = mid + 1;
				else hi = mid;
			}
			m->at = lo ? seen[lo - 1] : kids.len;
		}
	}
}

static void fold_move_push(shcl_doc *d, ShclFoldMove **moves, size_t *n, size_t *cap, ShclFoldMove m) { // NOLINT(bugprone-easily-swappable-parameters): count, then room
	if (*n == *cap) {
		size_t ncap = *cap ? 2 * *cap : 8;
		ShclFoldMove *grown = (ShclFoldMove *)arena_alloc(&d->scratch, ncap * sizeof *grown);
		if (*n) memcpy(grown, *moves, *n * sizeof **moves);
		*moves = grown; *cap = ncap;
	}
	m.seq = *n;
	(*moves)[(*n)++] = m;
}

/* A load's fold hands on what the later instance leaves, as a setter's fold
   does (collapse_dup): the kept lines read beside it, with the comments
   before them, and the blank above it go to the next sibling read after
   them, or the end of the block, through adopt. The comments written against
   it stay with the node it joined. folded holds the node each fold or
   re-mention joined, its line, and its blank. */
static SHCL_NOINLINE void adopt_folded(shcl_doc *d, ShclVecFoldRec *folded) {
	if (!folded->len) return;
	qsort(folded->data, folded->len, sizeof *folded->data, fold_rec_cmp);
	ShclPlaces pl = {0};
	/* All first, since 2 folds can fill one place. */
	ShclFoldMove *moves = NULL;
	size_t n = 0, cap = 0;
	for (size_t x = 0; x < folded->len;) {
		size_t c = folded->data[x].node, y = x;
		while (y < folded->len && folded->data[y].node == c) y++;
		ShclFoldRec *each = folded->data + x;
		size_t neach = y - x;
		x = y;
		/* Every line that binds to a node already there is here, so a file
		   that re-opens many blocks has many with nothing to hand on, and
		   those may cost no more than this test. */
		size_t a = 0, b = 0;
		int span = folded_from(d, &NODE(d, c), &a, &b);
		int owes = 0;
		for (size_t k = 0; k < neach && !owes; k++) owes = each[k].blank;
		for (size_t k = a; span && !owes && k < b; k++) {
			ShclLead *l = &NODE(d, c).trivia->leading.data[k];
			owes = lead_is_kept_line(l) || l->blank_before;
		}
		if (!owes) continue;
		size_t p = NODE(d, c).parent;
		size_t at = place_slot(d, &pl, c);
		if (at == NIL) continue;
		ShclFoldMove m;
		memset(&m, 0, sizeof m);
		m.parent = p; m.at = at + 1;
		/* What the later lines leave, as beside_kept splits a node's lines: up
		   to the last kept line among them. The rest are the comments written
		   against a later line, which stay, but for the blank above them. */
		if (span) {
			ShclTrivia *t = NODE(d, c).trivia;
			size_t end = a;
			for (size_t k = b; k > a; k--)
				if (lead_is_kept_line(&t->leading.data[k - 1])) { end = k; break; }
			size_t line = 0;
			for (size_t k = a; k < end; k++) {
				if (t->leading.data[k].line > line) line = t->leading.data[k].line;
				m.line = line; m.has = 1; m.blank = 0; m.l = t->leading.data[k];
				fold_move_push(d, &moves, &n, &cap, m);
			}
			memmove(t->leading.data + a, t->leading.data + end, (t->leading.len - end) * sizeof *t->leading.data);
			t->leading.len -= end - a;
			/* The first comment each later line left owes its blank. */
			size_t r = 0, first = (size_t)-1;
			for (size_t k = a; k < b - (end - a); k++) {
				ShclLead *l = &t->leading.data[k];
				while (r < neach && each[r].line < l->line) r++;
				if (l->line == 0 || r == first) continue;
				first = r;
				if (l->blank_before) {
					l->blank_before = 0;
					m.line = l->line; m.has = 0; m.blank = 1;
					fold_move_push(d, &moves, &n, &cap, m);
				}
			}
			restep(&t->leading);
		}
		for (size_t k = 0; k < neach; k++)
			if (each[k].blank) {
				m.line = each[k].line; m.has = 0; m.blank = 1;
				fold_move_push(d, &moves, &n, &cap, m);
			}
	}
	if (!n) return;
	place_folded(d, moves, n);
	qsort(moves, n, sizeof *moves, fold_move_cmp);
	for (size_t k = 0; k < n;) {
		size_t p = moves[k].parent, j = moves[k].at;
		ShclVecLead group = {0};
		int blank = 0;
		for (; k < n && moves[k].parent == p && moves[k].at == j; k++) {
			if (moves[k].has) ShclVecLead_push(&d->arena, &group, moves[k].l);
			blank |= moves[k].blank;
		}
		adopt_by(d, heir_at(d, p, j), &group, blank, &pl);
		if ((k == n || moves[k].parent != p) && settle_block(d, p, 1)) place_forget(&pl, p);
	}
}

/* Lines an edit took off a node that went, and the blank above it when blank
   is set, go to `to` (design.md, Lines an edit takes from their node). What
   takes its place keeps its comments against its line, and the lines go
   after them. A next sibling gets them above its comments, since a kept line
   beside what went stays above them. Past the last child they go after it,
   or inside the block, or to the footer at the top, and the blank goes to
   the first of the parent's trailing lines. With none of those it goes,
   since nothing under it is left to set off. A misplaced line has no level
   at the end of a block, so it goes to the next binding line, as a reload
   files it, with the comments after it that come before another misplaced
   line or the end. Takes lines. */
static ShclVecLead adopt_here(shcl_doc *d, ShclHeir to, ShclVecLead *lines, int blank);
static ShclHeir heir_below(shcl_doc *d, size_t p, ShclPlaces *pl);
static void adopt(shcl_doc *d, ShclHeir to, ShclVecLead *lines, int blank) {
	ShclPlaces pl = {0};
	adopt_by(d, to, lines, blank, &pl);
}

/* adopt in a loop, which looks its nodes up in pl. */
static void adopt_by(shcl_doc *d, ShclHeir to, ShclVecLead *lines, int blank, ShclPlaces *pl) {
	ShclVecLead below = adopt_here(d, to, lines, blank);
	if (below.len) (void)adopt_here(d, heir_below(d, to.node, pl), &below, 0);
}

/* Right after block p: the next binding line, or the footer. */
static ShclHeir heir_below(shcl_doc *d, size_t p, ShclPlaces *pl) {
	for (size_t at = p; at != ROOT; at = NODE(d, at).parent) {
		size_t k = place_slot(d, pl, at);
		if (k == NIL) continue;
		size_t up = NODE(d, at).parent;
		k = place_next_kept(d, pl, up, k + 1);
		if (k < NODE(d, up).children.len) return (ShclHeir){.kind = HEIR_NEXT, .node = NODE(d, up).children.data[k], .above = at};
	}
	return (ShclHeir){.kind = HEIR_LAST, .node = ROOT};
}

/* adopt, but for the lines that go below the block `to` ends, which it
   returns. */
static ShclVecLead adopt_here(shcl_doc *d, ShclHeir to, ShclVecLead *lines, int blank) {
	ShclVecLead below = {0};
	if (blank && (to.kind == HEIR_TAKES || to.kind == HEIR_NEXT)) {
		/* Above the node's comments, else above its line. */
		ShclNode *nd = &NODE(d, to.node);
		if (nd->trivia && nd->trivia->leading.len) nd->trivia->leading.data[0].blank_before = 1;
		else nd->blank_before = 1;
	}
	if (to.kind == HEIR_TAKES) {
		adopt_heir(d, &NODE(d, to.node), *lines);
		memset(lines, 0, sizeof *lines);
		return below;
	}
	if (to.kind == HEIR_NEXT) {
		if (!lines->len) return below;
		ShclTrivia *t = triv_mut(&d->arena, &NODE(d, to.node));
		for (size_t k = 0; k < t->leading.len; k++) ShclVecLead_push(&d->arena, lines, t->leading.data[k]);
		t->leading = *lines;
		restep(&t->leading);
		memset(lines, 0, sizeof *lines);
		if (to.above != DEAD) refile_pair(d, to.above, to.node);
		return below;
	}
	if (to.node == ROOT) {
		if (blank && d->orphans.len) d->orphans.data[0].blank_before = 1;
		if (!lines->len) return below;
		for (size_t k = 0; k < d->orphans.len; k++) ShclVecLead_push(&d->arena, lines, d->orphans.data[k]);
		d->orphans = *lines;
		restep(&d->orphans);
		memset(lines, 0, sizeof *lines);
		return below;
	}
	size_t parent = to.node;
	ShclTrivia *pt = NODE(d, parent).trivia;
	if (blank && pt && pt->after.len) pt->after.data[0].blank_before = 1;
	size_t at = lines->len;
	for (size_t k = 0; k < lines->len; k++) {
		ShclStr x = lines->data[k].text;
		if (x.n && (x.p[0] == ' ' || x.p[0] == '\t')) { at = k; break; }
	}
	/* A comment goes with the line after it, as a reload files it: it stays
	   above a kept field line, and goes down before a misplaced line or past
	   the last line (2026111109022600). */
	size_t w = at, next = at;
	for (size_t k = at; k < lines->len; k++) {
		if (next < k) next = k;
		while (next < lines->len && lines->data[next].text.n && lines->data[next].text.p[0] == '#') next++;
		if (next < lines->len && is_field(lines->data[next].text)) lines->data[w++] = lines->data[k];
		else ShclVecLead_push(&d->arena, &below, lines->data[k]);
	}
	lines->len = w;
	if (w) {
		/* Stacked with no kept line among the elements is gone on a reload, so
		   it may not decide how these lines are written. */
		ShclNode *nd = &NODE(d, parent);
		nd->star_list = stacks(nd);
		ShclVecLead *list = nd->children.len
			? &triv_mut(&d->arena, &NODE(d, nd->children.data[nd->children.len - 1]))->after
			: &triv_mut(&d->arena, nd)->inside;
		for (size_t k = 0; k < w; k++) ShclVecLead_push(&d->arena, list, lines->data[k]);
		restep(list);
	}
	memset(lines, 0, sizeof *lines);
	return below;
}

/* The heir of what left slot at in parent's list: the sibling now there,
   else the parent. */
/* The lead list spot names on node n. */
static ShclVecLead *spot_list(shcl_doc *d, size_t n, ShclSpot spot) {
	if (spot == SPOT_FOOTER) return &d->orphans;
	ShclTrivia *t = triv_mut(&d->arena, &NODE(d, n));
	if (spot == SPOT_AFTER) return &t->after;
	if (spot == SPOT_HEAD) return &t->head;
	if (spot == SPOT_INSIDE) return &t->inside;
	return &t->leading;
}

static ShclHeir heir_at(const shcl_doc *d, size_t parent, size_t at) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	const ShclVecSize *kids = &NODE(d, parent).children;
	if (at < kids->len) return (ShclHeir){.kind = HEIR_NEXT, .node = kids->data[at], .above = at ? kids->data[at - 1] : parent};
	return (ShclHeir){.kind = HEIR_LAST, .node = parent};
}

/* A part of a lead list shcl_try_remove is putting lines above, and the one after it. Only a list's first lines can still change, so the rest waits in these rather than move again for each block that goes, which took 2.2 GB on a 135 KB file (2026122220441168). */
typedef struct ShclHeldPart { ShclVecLead v; struct ShclHeldPart *under; } ShclHeldPart;
typedef struct { ShclHeldPart *top, *bottom; } ShclHeldList;
/* The held parts of each node's leading, after and inside lists, the footer's
   under the root's leading. In scratch, made when there's something to hold. */
typedef struct { ShclHeldList *lists; ShclVecSize used; } ShclHeldEnds;

static size_t held_slot(size_t n, ShclSpot spot) {
	return n * 3 + (spot == SPOT_AFTER ? 1u : spot == SPOT_INSIDE ? 2u : 0u);
}

/* Where the lines start that nothing put above the list can change: past the
   first that isn't a comment, which ends what set_off reads, and where restep
   gives them the levels they have whatever comes before. block is for the
   lines at the end of a block, which adopt also reads for misplaced ones:
   those start past a field line and have none. It's the length when there's no
   such place. */
static size_t still_from(const ShclVecLead *v, int block) {
	size_t first = 0;
	while (first < v->len && s_starts(v->data[first].text, "#")) first++;
	size_t at = first + 1, room = 0;
	for (size_t k = first; k < v->len; k++) {
		if (is_field(v->data[k].text)) { at = k + 1; room = v->data[k].depth + 1; break; }
		if (block) return v->len;
		if (s_starts(v->data[k].text, "#")) { at = k; break; }
	}
	for (size_t k = at; k < v->len; k++) {
		const ShclLead *l = &v->data[k];
		if (s_starts(l->text, "#")) {
			if (l->depth > room) return v->len;
			room = l->depth + 1;
		} else if (is_field(l->text)) room = l->depth + 1;
		else if (block) return v->len;
	}
	return at < v->len ? at : v->len;
}

/* Set aside the end of a lead list that no line put above it can change. */
static void hold_leads(shcl_doc *d, ShclHeldEnds *held, size_t n, ShclSpot spot) {
	ShclVecLead *list = spot_list(d, n, spot);
	size_t at = still_from(list, spot == SPOT_AFTER || spot == SPOT_INSIDE);
	if (at == list->len) return;
	if (!held->lists) {
		held->lists = (ShclHeldList *)arena_alloc(&d->scratch, d->nodes.len * 3 * sizeof *held->lists);
		memset(held->lists, 0, d->nodes.len * 3 * sizeof *held->lists);
	}
	ShclHeldPart *part = (ShclHeldPart *)arena_alloc(&d->scratch, sizeof *part);
	part->v.data = list->data + at;
	part->v.len = part->v.cap = list->len - at;
	ShclHeldList *h = &held->lists[held_slot(n, spot)];
	part->under = h->top;
	h->top = part;
	if (!part->under) h->bottom = part;
	/* No room left, so a push takes new memory rather than the part's. */
	list->len = list->cap = at;
	ShclVecSize_push(&d->scratch, &held->used, n);
	ShclVecSize_push(&d->scratch, &held->used, (size_t)spot);
}

static void push_parts(shcl_doc *d, ShclVecLead *list, const ShclHeldPart *part) {
	for (; part; part = part->under)
		for (size_t k = 0; k < part->v.len; k++) ShclVecLead_push(&d->arena, list, part->v.data[k]);
}

/* Put back what hold_leads set aside. */
static void unhold_leads(shcl_doc *d, ShclHeldEnds *held, size_t n, ShclSpot spot) {
	if (!held->lists) return;
	ShclHeldList *h = &held->lists[held_slot(n, spot)];
	const ShclHeldPart *part = h->top;
	if (!part) return;
	memset(h, 0, sizeof *h);
	push_parts(d, spot_list(d, n, spot), part);
}

/* adopt for shcl_try_remove, where the blocks that go one after another hand
   their lines to one place. tail is what was held of the last list in lines.
   more says that others may go. What goes below the block goes the same way,
   so it comes round twice at most. */
static void hand_on(shcl_doc *d, ShclHeir to, ShclVecLead *lines, ShclHeldList tail, int more, ShclHeldEnds *held, ShclPlaces *pl) {
	ShclVecLead below;
	do {
		size_t n = to.node;
		ShclSpot spot = SPOT_LEADING;
		if (to.kind == HEIR_NEXT) unhold_leads(d, held, to.above, SPOT_AFTER);
		else if (n == ROOT) spot = SPOT_FOOTER;
		else if (NODE(d, n).children.len) { spot = SPOT_AFTER; n = NODE(d, n).children.data[NODE(d, n).children.len - 1]; }
		else spot = SPOT_INSIDE;
		/* The tail can stay held only at the end of the list it goes to. The
		   comments that end it go below with a misplaced line. */
		int stays = tail.top && (spot == SPOT_AFTER || spot == SPOT_INSIDE);
		if (stays && s_starts(tail.bottom->v.data[tail.bottom->v.len - 1].text, "#"))
			for (size_t k = 0; stays && k < lines->len; k++) stays = !s_starts(lines->data[k].text, " ") && !s_starts(lines->data[k].text, "\t");
		if (stays) unhold_leads(d, held, n, spot);
		else push_parts(d, lines, tail.top);
		below = adopt_here(d, to, lines, 0);
		if (stays) held->lists[held_slot(n, spot)] = tail;
		if (more) hold_leads(d, held, n, spot);
		if (stays) { ShclVecSize_push(&d->scratch, &held->used, n); ShclVecSize_push(&d->scratch, &held->used, (size_t)spot); }
		if (below.len) {
			to = heir_below(d, to.node, pl);
			memset(&tail, 0, sizeof tail);
			lines = &below;
		}
	} while (below.len);
}

/* Take what shcl_try_remove marked out of the child lists of parents. */
static void drop_dead(shcl_doc *d, ShclVecSize *parents) {
	if (!parents->len) return;
	qsort(parents->data, parents->len, sizeof *parents->data, size_cmp);
	for (size_t i = 0; i < parents->len; i++) {
		if (i > 0 && parents->data[i - 1] == parents->data[i]) continue;
		ShclVecSize *kids = &NODE(d, parents->data[i]).children;
		size_t w = 0;
		for (size_t k = 0; k < kids->len; k++) if (NODE(d, kids->data[k]).parent != DEAD) kids->data[w++] = kids->data[k];
		kids->len = w;
	}
}

/* An empty binding that lost its last field takes a stacked list of its name
   after it, and a list that lost its last field goes in brackets there, as a
   reload reads them (2026100520243961). emptied is the parents that lost one,
   and what a list leaves is marked dead, for drop_dead. Apart from
   shcl_try_remove since CodeQL counts its loops (de5ag). */
static void join_emptied(shcl_doc *d, ShclVecSize *emptied, ShclVecSize *gone, ShclVecSize *gone_from, ShclVecSize *holed) { // NOLINT(bugprone-easily-swappable-parameters): what it reads, then the 3 it adds to
	ShclArena *a = &d->scratch;
	if (emptied->len) qsort(emptied->data, emptied->len, sizeof *emptied->data, size_cmp);
	ShclCMap done; memset(&done, 0, sizeof done);
	for (size_t k = 0; k < emptied->len; k++) {
		size_t pn = emptied->data[k];
		if (k > 0 && emptied->data[k - 1] == pn) continue;
		const ShclNode *nd = &NODE(d, pn);
		if (pn == ROOT || nd->parent == DEAD || nd->children.len || (nd->value.kind != V_EMPTY && nd->value.kind != V_ARRAY)) continue;
		/* A second look at one name finds nothing new, unless a list joined.
		   Entries name a node that had one, so a hit verifies. */
		size_t pp = nd->parent;
		uint64_t h = name_key(pp, nd->name);
		int seen = 0;
		for (ShclCMapEnt *e = cmap_first(&done, h); e && !seen; e = cmap_next(e, h)) seen = NODE(d, e->val).parent == pp && s_eq(NODE(d, e->val).name, nd->name);
		if (seen) continue;
		size_t c = w_join_fence_name(d, pp, nd->name);
		if (c == NIL) { cmap_put(a, &done, h, pn); continue; }
		NODE(d, c).parent = DEAD;
		ShclVecSize_push(a, gone, c); ShclVecSize_push(a, gone_from, pp);
		ShclVecSize_push(a, holed, pp);
	}
}

size_t shcl_remove(shcl_doc *d, const char *path, size_t plen) {
	return shcl_try_remove(d, path, plen).value;
}
shcl_read_usize shcl_try_remove(shcl_doc *d, const char *path, size_t plen) {
	// Work vectors only, so they go in the scratch the resolve below resets -
	// the document arena is never reset, and a wildcard remove left two vectors
	// sized to the target count sitting in it until shcl_compact.
	shcl_read_usize R; R.value = 0;
	ShclArena *a = &d->scratch; ShclStr p; p.p = path; p.n = plen;
	ShclVecSize targets;
	R.status = targets_at(d, p, &targets);
	// A miss still settles below, as it always has.
	if (R.status == SHCL_BAD_PATH) return R;
	// Mark first, rebuild each touched child list once. Dropping one target at
	// a time rebuilt the same list once per target, which is quadratic when a
	// path matches many siblings. The pair of vectors is one vector of (node,
	// parent) pairs in the other three.
	ShclVecSize marked = {0}, parents = {0};
	for (size_t i = 0; i < targets.len; i++) {
		size_t t = targets.data[i]; size_t pn = NODE(d, t).parent;
		// A node already marked would pass DEAD into the rebuild below as an
		// index, so skip it rather than trust resolve never to name one twice.
		if (pn == DEAD) continue;
		if (d->kept_owed > 0) {
			size_t took = kept_taken(d, t);
			d->kept_owed = took < d->kept_owed ? d->kept_owed - took : 0;
		}
		if (d->index_built == 1) index_unlink(d, name_key(pn, NODE(d, t).name), t);
		NODE(d, t).parent = DEAD;
		ShclVecSize_push(a, &marked, t); ShclVecSize_push(a, &parents, pn);
	}
	// Rebuilding a list puts back the parent of every node it drops, so a mark
	// still standing is also the answer to "has this parent been done yet" -
	// no separate pass to dedupe the parents.
	ShclPlaces pl = {0};
	for (size_t i = 0; i < marked.len; i++) {
		if (NODE(d, marked.data[i]).parent != DEAD) continue;
		size_t pn = parents.data[i];
		/* A list written stacked for the fields under it stays stacked: a
		   remove only takes lines away. */
		int stacked = stacks(&NODE(d, pn));
		/* Off the parent while it is rebuilt, as in Rust, so adopt finds no
		   place to file at; the settle below files the whole list. */
		ShclVecSize old = NODE(d, pn).children;
		ShclVecSize *kids = &old;
		NODE(d, pn).children.len = 0;
		ShclVecLead left = {0};
		size_t w = 0;
		/* The blank above what went, for the next line left in its place. */
		int blank = 0;
		for (size_t k = 0; k < kids->len; k++) {
			size_t c = kids->data[k];
			if (NODE(d, c).parent == DEAD) {
				NODE(d, c).parent = pn;
				blank = beside_kept(d, &NODE(d, c), &left, blank);
			} else {
				adopt(d, (ShclHeir){.kind = HEIR_NEXT, .node = c, .above = DEAD}, &left, blank);
				blank = 0;
				kids->data[w++] = c;
			}
		}
		kids->len = w;
		NODE(d, pn).children = old;
		NODE(d, pn).star_list = NODE(d, pn).star_list || stacked;
		/* The next merge has a stacked list to put in brackets. */
		d->bracketed = d->bracketed && !stacked;
		adopt_by(d, (ShclHeir){.kind = HEIR_LAST, .node = pn}, &left, blank, &pl);
		/* The lines around what went are filed as a reload files them. */
		settle_pairs(d, pn, 0);
		settle_head(d, pn);
	}
	/* A field opened only by the lines under it goes with the last of them,
	   and its own kept line stays where it was (escblock). */
	ShclVecSize open = {0}, emptied = {0};
	for (size_t i = 0; i < parents.len; i++) { ShclVecSize_push(a, &open, parents.data[i]); ShclVecSize_push(a, &emptied, parents.data[i]); }
	/* Marked as above, and out of the lists in one pass at the end. One at the
	   end of its list comes off at once, so the last child is a real one. */
	ShclVecSize gone = {0}, gone_from = {0}, holed = {0};
	ShclHeldEnds held; memset(&held, 0, sizeof held);
	while (open.len) {
		size_t pn = open.data[--open.len];
		size_t pp = NODE(d, pn).parent;
		if (pn == ROOT || pp == DEAD || NODE(d, pn).children.len) continue;
		unhold_leads(d, &held, pn, SPOT_LEADING);
		if (!opened_by_kept(&d->scratch, &NODE(d, pn))) continue;
		size_t at = place_slot(d, &pl, pn);
		if (at == NIL) continue;
		unhold_leads(d, &held, pn, SPOT_INSIDE);
		ShclTrivia *t = NODE(d, pn).trivia;
		ShclVecLead left = t->leading;
		for (size_t k = 0; k < t->head.len; k++) {
			ShclLead l = t->head.data[k];
			l.depth++;
			ShclVecLead_push(&d->arena, &left, l);
		}
		for (size_t k = 0; k < t->inside.len; k++) {
			ShclLead l = t->inside.data[k];
			l.depth++;
			ShclVecLead_push(&d->arena, &left, l);
		}
		for (size_t k = 0; k < t->after.len; k++) ShclVecLead_push(&d->arena, &left, t->after.data[k]);
		memset(&t->leading, 0, sizeof t->leading);
		t->head.len = 0;
		t->inside.len = 0;
		t->after.len = 0;
		if (d->index_built == 1) index_unlink(d, name_key(pp, NODE(d, pn).name), pn);
		int stacked = stacks(&NODE(d, pp));
		NODE(d, pp).star_list = NODE(d, pp).star_list || stacked;
		d->bracketed = d->bracketed && !stacked;
		NODE(d, pn).parent = DEAD;
		ShclVecSize_push(a, &gone, pn); ShclVecSize_push(a, &gone_from, pp);
		size_t next = place_next_kept(d, &pl, pp, at + 1);
		if (pl.at) pl.at[pn] = next;
		ShclVecSize *kids = &NODE(d, pp).children;
		while (kids->len && NODE(d, kids->data[kids->len - 1]).parent == DEAD) kids->len--;
		ShclHeir to = {.kind = HEIR_LAST, .node = pp};
		if (next < kids->len) {
			ShclVecSize_push(a, &holed, pp);
			while (at > 0 && NODE(d, kids->data[at - 1]).parent == DEAD) at--;
			to = (ShclHeir){.kind = HEIR_NEXT, .node = kids->data[next], .above = at ? kids->data[at - 1] : pp};
		}
		ShclHeldList tail; memset(&tail, 0, sizeof tail);
		if (held.lists) {
			ShclHeldList *h = &held.lists[held_slot(pn, SPOT_AFTER)];
			tail = *h;
			memset(h, 0, sizeof *h);
		}
		hand_on(d, to, &left, tail, open.len > 0, &held, &pl);
		ShclVecSize_push(a, &open, pp);
		ShclVecSize_push(a, &emptied, pp);
	}
	for (size_t k = 0; k + 1 < held.used.len; k += 2) unhold_leads(d, &held, held.used.data[k], (ShclSpot)held.used.data[k + 1]);
	drop_dead(d, &holed);
	holed.len = 0;
	join_emptied(d, &emptied, &gone, &gone_from, &holed);
	drop_dead(d, &holed);
	for (size_t k = 0; k < gone.len; k++) NODE(d, gone.data[k]).parent = gone_from.data[k];
	settle_first_blank(d);
	resettle_kept(d);
	R.value = targets.len; return R;
}

shcl_set_status shcl_check_set_path(shcl_doc *d, const char *path, size_t plen) {
	ShclStr p; p.p = path; p.n = plen;
	// A probe, not a write: temporaries go into scratch (reset like resolve's -
	// the previous query's die now), never permanently into the doc arena.
	arena_reset(&d->scratch);
	return w_check_set_path(d, &d->scratch, p);
}

/* A comment line right above a node, after any already there. text is in
   the document arena. */
static void w_push_comment(shcl_doc *d, size_t idx, ShclStr text) {
	ShclArena *a = &d->arena;
	/* The node's own blank moves above the new comment; otherwise the blank
	   would separate the comment from what it annotates. The lines already
	   above the node are written above its blank, so they stay there, a kept
	   line's comments included (2026111022100191). */
	ShclNode *nd = &NODE(d, idx);
	ShclLead lead = lead_plain(text);
	ShclTrivia *t = triv_mut(a, nd);
	lead.blank_before = nd->blank_before;
	nd->blank_before = 0;
	ShclVecLead_push(a, &t->leading, lead);
	settle_first_blank(d);
	resettle_kept(d);
}

/* Attach a leading comment line to the node at a path (creating an empty node
   if it does not exist yet, so a section can be annotated). A missing `#` is
   added, and trailing whitespace comes off the way the load takes it, so text
   that is blank leaves a bare `#`. Text holding a line break is refused
   (SHCL_SET_BAD_COMMENT): a comment is one line, and keeping only the first
   would drop the rest with nothing to say so. Text that is not valid UTF-8
   is SHCL_SET_NOT_UTF8. */
shcl_set_status shcl_set_comment(shcl_doc *d, const char *path, size_t plen, const char *text, size_t tlen) {
	ShclArena *a = &d->arena; ShclStr p; p.p = path; p.n = plen; size_t idx;
	ShclStr in; in.p = text ? text : ""; in.n = tlen; ShclStr line;
	if (!comment_line(&d->scratch, in, &line)) return w_refuse(d, p, shcl_utf8_valid(in.p, in.n) ? SHCL_SET_BAD_COMMENT : SHCL_SET_NOT_UTF8);
	/* Copied out ahead of w_place, which resets the scratch the line was built
	   in; a refused place gives the copy straight back. */
	ShclMark m = arena_mark(a);
	ShclStr out = s_dup(a, line);
	shcl_set_status placed = w_place(d, p, 0, &idx);
	if (placed != SHCL_SET_OK) { arena_release(a, m); return placed; }
	w_push_comment(d, idx, out);
	return SHCL_SET_OK;
}

/* A node's own comments among its leading lines, the ones clear_comments
   takes and comments reads, as [from, end): those after its last kept line,
   as a remove takes them, up to the kept line written in place of its
   `name:` line. A comment on the far side of a kept line is that line's
   (2026111021095858). */
static void own_comments(shcl_doc *d, const ShclNode *nd, size_t *from, size_t *end) {
	*from = *end = 0;
	if (!nd->trivia) return;
	const ShclVecLead *ld = &nd->trivia->leading;
	*end = ld->len - (ld->len && heads_block(&d->scratch, nd) ? 1 : 0);
	for (size_t k = *end; k > 0; k--)
		if (lead_is_kept_line(&ld->data[k - 1])) { *from = k; break; }
}

size_t shcl_comments(shcl_doc *d, const char *path, size_t plen, shcl_str **out) {
	shcl_read_str_list r = shcl_read_comments(d, path, plen);
	*out = r.values; return r.n;
}
shcl_read_str_list shcl_read_comments(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_str_list R;
	ShclArena *a = &d->reads; ShclStr p; p.p = path; p.n = plen;
	shcl_str *arr = NULL; size_t n = 0, cap = 0;
	ShclVecSize targets;
	R.status = targets_at(d, p, &targets);
	for (size_t i = 0; i < targets.len; i++) {
		const ShclNode *nd = &NODE(d, targets.data[i]);
		size_t from, end;
		own_comments(d, nd, &from, &end);
		for (size_t k = from; k < end; k++) {
			ShclStr l = nd->trivia->leading.data[k].text;
			if (n == cap) { size_t nc = cap ? cap * 2 : 8; arr = (shcl_str *)arena_grow(a, arr, cap, nc, sizeof(shcl_str)); cap = nc; }
			arr[n].p = l.p; arr[n].n = l.n; n++;
		}
	}
	if (!arr) arr = (shcl_str *)arena_alloc(a, sizeof(shcl_str));
	R.values = arr; R.n = n; return R;
}

size_t shcl_clear_comments(shcl_doc *d, const char *path, size_t plen) {
	return shcl_try_clear_comments(d, path, plen).value;
}
shcl_read_usize shcl_try_clear_comments(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_usize R; R.value = 0;
	ShclStr p; p.p = path; p.n = plen; ShclVecSize targets;
	R.status = targets_at(d, p, &targets);
	if (R.status != SHCL_GOOD) return R;
	size_t cleared = 0;
	for (size_t i = 0; i < targets.len; i++) {
		ShclNode *nd = &NODE(d, targets.data[i]);
		size_t from, end;
		own_comments(d, nd, &from, &end);
		if (from == end) continue;
		cleared += end - from;
		ShclVecLead *ld = &nd->trivia->leading;
		/* The blank above the run is the one that separates it from what
		   comes before, so it stays with whatever is now in its place. */
		int blank = ld->data[from].blank_before;
		memmove(ld->data + from, ld->data + end, (ld->len - end) * sizeof *ld->data);
		ld->len -= end - from;
		/* The kept line heading the node may have sat under a comment that
		   went. */
		restep(ld);
		if (from < ld->len) ld->data[from].blank_before |= blank;
		else nd->blank_before |= blank;
	}
	if (cleared) { settle_first_blank(d); resettle_kept(d); }
	R.value = cleared; return R;
}

/* The info block's first two text lines. An old block is found by the first,
   which no release has worded differently. */
static const char banner_title[] = "## This config file format is SHCL.";
static const char banner_name[] = "## \"Simple Hierarchical Config Language\"";

static int banner_in_run(const ShclLead *l, const char *mark) { return s_starts(l->text, mark) && !l->blank_before; }

/* The names on the info block's own lines, in any release. An old block's
   other lines are kept. */
static const char *const banner_fields[] = { "Format", "Home", "Syntax", "Legal" };

/* Whether t is a line the info block writes, in mark comments: a lone mark,
   the block's two text lines, one of its named lines, the note shcl_migrate
   writes under the Format line, or a stamp. Any other line in a block is the
   author's. */
static int banner_own(ShclStr t, const char *mark) {
	size_t mn = strlen(mark);
	if (!s_starts(t, mark)) return 0;
	ShclStr r = { t.p + mn, t.n - mn };
	if (!r.n || s_eq(r, s_lit(banner_title + 2)) || s_eq(r, s_lit(banner_name + 2)) || s_eq(t, s_lit(SHCL_MIGRATED_LINE)) || s_starts(t, SHCL_STAMP_HEAD)) return 1;
	if (!s_starts(r, "    ")) return 0;
	r.p += 4;
	r.n -= 4;
	for (size_t f = 0; f < sizeof banner_fields / sizeof banner_fields[0]; f++) {
		size_t n = strlen(banner_fields[f]);
		if (s_starts(r, banner_fields[f]) && (r.n == n || r.p[n] == ' ')) return 1;
	}
	return 0;
}

/* Where the info block starts in v when it ends v and reads as this release
   writes it, the author's lines in it aside; v->len when it does not. */
static size_t current_footer(const ShclVecLead *v) {
	size_t t = v->len;
	while (t > 0 && !s_eq(v->data[t - 1].text, s_lit(banner_title))) t--;
	if (t < 2 || !s_eq(v->data[t - 2].text, s_lit("##"))) return v->len;
	t--;
	for (size_t k = t; k < v->len; k++)
		if (!s_starts(v->data[k].text, "##") || v->data[k].blank_before) return v->len;
	const char *b = SHCL_GEN_BANNER;
	for (size_t k = t - 1; k < v->len; k++) {
		if (!banner_own(v->data[k].text, "##")) continue;
		const char *nl = strchr(b, '\n');
		if (!nl) return v->len;
		ShclStr line = { b, (size_t)(nl - b) };
		if (!s_eq(v->data[k].text, line)) return v->len;
		b = nl + 1;
	}
	return *b ? v->len : t - 1;
}

/* Where the info block is in v, from the lone "##" above its "This config
   file format is SHCL." line to the next lone "##", and each version line
   shcl_migrate stamped or stamp outside one, with the note under it, as start and end pairs in
   one list, in a. A block with no closing "##" ends after its last line
   written the block's way. A "##" comment around one stays out of it, even
   written right against it. A mark of "#" finds 2.x's block instead, which
   had no version line. With blocks 0 a block is left whole, and only a
   Format line or stamp outside one counts. */
static ShclVecSize banner_spans(ShclArena *a, const ShclVecLead *v, const char *mark, int blocks) {
	char title[64], name[64], field[16];
	snprintf(title, sizeof title, "%s%s", mark, banner_title + 2);
	snprintf(name, sizeof name, "%s%s", mark, banner_name + 2);
	snprintf(field, sizeof field, "%s    ", mark);
	int v3 = !strcmp(mark, "##");
	ShclVecSize spans = {0};
	/* Where the run from the last title closes or ends, which holds for the titles in it. */
	size_t i = 0, close = 0;
	int prev_kept = 0;
	while (i < v->len) {
		size_t start = i, end = i + 1;
		if (s_eq(v->data[i].text, s_lit(title))) {
			if (close < end) close = end;
			while (close < v->len && banner_in_run(&v->data[close], mark) && !s_eq(v->data[close].text, s_lit(mark))) close++;
			if (close < v->len && banner_in_run(&v->data[close], mark)) end = close + 1;
			else
				while (end < close && (s_starts(v->data[end].text, field) || s_eq(v->data[end].text, s_lit(name)))) end++;
			if (!blocks) {
				prev_kept = 1;
				i = end;
				continue;
			}
			if (prev_kept && !v->data[i].blank_before && s_eq(v->data[i - 1].text, s_lit(mark))) start = i - 1;
		} else if (v3 && (s_starts(v->data[i].text, SHCL_FORMAT_LINE_HEAD) || s_starts(v->data[i].text, SHCL_STAMP_HEAD))) {
			if (end < v->len && banner_in_run(&v->data[end], mark) && s_eq(v->data[end].text, s_lit(SHCL_MIGRATED_LINE))) end++;
		} else {
			prev_kept = 1;
			i++;
			continue;
		}
		ShclVecSize_push(a, &spans, start);
		ShclVecSize_push(a, &spans, end);
		prev_kept = 0;
		i = end;
	}
	return spans;
}

/* Take the info block out of the lead list spot names on node n, where
   banner_spans finds it. A line in a block that the block does not write is
   the author's, as a Schema line or an "##    Owner" line is, and stays
   where the block was. The blank that set a block off goes on the first line
   left, else on the line that followed, else on the line the list is above.
   Returns how many came off. */
static size_t take_banners(shcl_doc *d, size_t n, ShclSpot spot, const char *mark, int blocks) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclVecLead *v = spot_list(d, n, spot);
	ShclVecSize spans = banner_spans(&d->scratch, v, mark, blocks);
	if (!spans.len) return 0;
	size_t w = 0, k = 0, end = 0;
	int owed = 0;
	for (size_t i = 0; i < v->len; i++) {
		ShclLead *l = &v->data[i];
		if (k < spans.len && spans.data[k] == i) { end = spans.data[k + 1]; k += 2; owed |= l->blank_before; }
		if (i < end && banner_own(l->text, mark)) continue;
		l->blank_before |= owed;
		owed = 0;
		v->data[w++] = *l;
	}
	v->len = w;
	/* What followed a block steps up to fit the run. */
	restep(v);
	if (spot == SPOT_LEADING) NODE(d, n).blank_before |= owed;
	return spans.len / 2;
}

size_t shcl_set_banner(shcl_doc *d, int on) { return swap_banner(d, on, 0); }

static void restamp_leads(shcl_doc *d);

/* shcl_set_banner, and with v2 the block 2.x's `init` wrote, in `#`
   comments, comes off too. Only shcl_upgrade asks for that: under these rules
   the old block is a comment of the file's own. */
static size_t swap_banner(shcl_doc *d, int on, int v2) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	static const char *const marks[] = { "##", "#" };
	size_t nmarks = v2 ? 2 : 1;
	if (on) restamp_leads(d);
	ShclArena *t = &d->scratch;
	arena_reset(t);
	size_t removed = 0;
	/* The first line's comments are the top of the file, on the first node
	   down, as a dotted line puts them on its last name. */
	ShclVecSize top = {0};
	ShclVecSize_push(t, &top, ROOT);
	for (size_t n = ROOT; NODE(d, n).children.len;) {
		n = NODE(d, n).children.data[0];
		ShclVecSize_push(t, &top, n);
	}
	ShclVecSize stack = {0};
	for (size_t i = 0; i < NODE(d, ROOT).children.len; i++) ShclVecSize_push(t, &stack, NODE(d, ROOT).children.data[i]);
	while (stack.len) {
		size_t n = stack.data[--stack.len];
		for (size_t i = 0; i < NODE(d, n).children.len; i++) ShclVecSize_push(t, &stack, NODE(d, n).children.data[i]);
		int at_top = 0;
		for (size_t i = 0; i < top.len && !at_top; i++) at_top = top.data[i] == n;
		for (size_t k = 0; k < nmarks; k++) {
			if (!NODE(d, n).trivia) continue;
			/* A block set off from the lines around it is filed as the trailing
			   lines of the field above, or as the lines that open a block. A
			   blank it leaves is the next line's, which has one. */
			removed += take_banners(d, n, SPOT_AFTER, marks[k], 1);
			removed += take_banners(d, n, SPOT_HEAD, marks[k], 1);
			/* So is one under a field that no field below could take. */
			removed += take_banners(d, n, SPOT_INSIDE, marks[k], 1);
			if (at_top && !on) continue;
			removed += take_banners(d, n, SPOT_LEADING, marks[k], !at_top);
		}
	}
	/* The top of the file set off from the first field is the root's. */
	if (on && NODE(d, ROOT).trivia)
		for (size_t k = 0; k < nmarks; k++) removed += take_banners(d, ROOT, SPOT_HEAD, marks[k], 0);
	ShclVecLead *o = &d->orphans;
	/* A block that already ends the file as this release writes it stays as
	   it is, and so do the author's lines in it. */
	size_t current = on ? current_footer(o) : o->len, tail = o->len - current;
	ShclVecLead block = {0};
	for (size_t k = current; k < o->len; k++) ShclVecLead_push(t, &block, o->data[k]);
	o->len = current;
	for (size_t k = 0; k < nmarks; k++) removed += take_banners(d, ROOT, SPOT_FOOTER, marks[k], 1);
	for (size_t k = 0; k < block.len; k++) ShclVecLead_push(&d->arena, o, block.data[k]);
	if (on) {
		/* A block kept at the top reads before the new one, so it names this
		   format too (2026102309053667). */
		for (size_t i = 0; i < top.len; i++) {
			ShclTrivia *tr = NODE(d, top.data[i]).trivia;
			ShclVecLead *list = !tr ? NULL : top.data[i] == ROOT ? &tr->head : &tr->leading;
			for (size_t k = 0; list && k < list->len; k++) {
				ShclLead *l = &list->data[k];
				const char *line = s_starts(l->text, SHCL_FORMAT_LINE_HEAD) ? SHCL_FORMAT_LINE : s_starts(l->text, SHCL_STAMP_HEAD) ? SHCL_STAMP_LINE : NULL;
				if (line && !s_eq(l->text, s_lit(line))) { l->text = s_lit(line); l->line = 0; }
			}
		}
	}
	if (on && !tail) {
		int open = o->len || NODE(d, ROOT).children.len;
		/* The lines point into the literal, which outlives any document. */
		const char *b = SHCL_GEN_BANNER;
		for (size_t n = 0; *b; n++) {
			const char *nl = strchr(b, '\n');
			ShclStr line; line.p = b; line.n = (size_t)(nl - b);
			ShclVecLead_push(&d->arena, o, lead_make(line, n == 0 && open, 0));
			b = nl + 1;
		}
	}
	settle_first_blank(d);
	resettle_kept(d);
	return removed;
}

shcl_set_status shcl_set_empty(shcl_doc *d, const char *path, size_t plen) { ShclStr p; p.p = path; p.n = plen; ShclMark m = arena_mark(&d->arena); return w_set_marked(d, p, v_empty(), m); }
shcl_set_status shcl_set_int(shcl_doc *d, const char *path, size_t plen, int64_t v) { ShclArena *a = &d->arena; ShclStr p; p.p = path; p.n = plen; ShclMark m = arena_mark(a); return w_set_marked(d, p, w_cell1(a, w_int_text(a, v)), m); } // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
/* An infinity or a NaN has no spelling the reader accepts
   (SHCL_SET_NOT_FINITE), and neither does a datetime the reader would refuse
   (SHCL_SET_BAD_DATETIME: month 13, a fraction with no seconds, an empty
   struct): each fails the write rather than binding text that cannot read
   back. */
shcl_set_status shcl_set_float(shcl_doc *d, const char *path, size_t plen, double v) { ShclStr p; p.p = path; p.n = plen; if (!isfinite(v)) return w_refuse(d, p, SHCL_SET_NOT_FINITE); ShclArena *a = &d->arena; ShclMark m = arena_mark(a); return w_set_marked(d, p, w_cell1(a, w_float_text(a, v)), m); } // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
shcl_set_status shcl_set_bool(shcl_doc *d, const char *path, size_t plen, int v) { ShclArena *a = &d->arena; ShclStr p; p.p = path; p.n = plen; ShclMark m = arena_mark(a); return w_set_marked(d, p, w_cell1(a, w_bool_text(v)), m); } // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
shcl_set_status shcl_set_string(shcl_doc *d, const char *path, size_t plen, const char *s, size_t slen) { ShclArena *a = &d->arena; ShclStr p; p.p = path; p.n = plen; ShclStr in; in.p = s; in.n = slen; ShclMark m = arena_mark(a); return w_set_marked(d, p, w_cell1(a, s_dup(a, in)), m); }

/* Read text as the value half of a line, for the setters that take value
   syntax rather than data: whatever a file line means with this text is what
   gets stored, so a trailing blank comes off as it would in a file. What is
   refused is what a file reports as an error, since a setter has no
   diagnostic to report it with: a line break, which no file line can hold, a
   malformed bracket array (E019), and whatever a value is refused for on a
   line: a loose comma (E026), an unterminated quote (E017), a bad escape
   (E023), or what bare text may not hold (E025). A `#` outside quotes is
   refused too. In a file it opens a comment and the value ends there, so the
   text after it would be dropped with nothing to say so. A bracket array is
   stored as an array. */
static int literal_value(ShclArena *a, ShclArena *tmp, ShclStr text, ShclValue *out) {
	for (size_t i = 0; i < text.n; i++) { if (text.p[i] == '\n') return 0; }
	/* One copy of the value text up front: the elements slice it, and the
	   caller's buffer need not outlive the call (the setter contract). */
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	ShclStr line = value_half(a, tmp, text, &tok);
	/* A fence opener has no body here, so it is stored as the text it is, as
	   before backtick values. */
	int fence = fence_open(s_slice(line, tok.value_start, tok.value_end)).ok;
	ShclFault f;
	if (tok.has_comment || array_fault(tmp, &tok, &f) || (tok.nelem > 1 && !tok.has_array) || (!fence && value_fault(tmp, &tok, line, &f))) return 0;
	*out = cell_of_tokens(a, tmp, &tok, line);
	/* No source wrote it either, so bare text the save quotes counts as
	   quoted, as from the other setters. The author's quotes stay. */
	for (size_t i = 0; i < out->nels; i++) {
		if (out->els[i].mark != MARK_BARE) continue;
		out->els[i] = out->kind == V_CELL ? new_scalar(out->els[i].text) : new_element(out->els[i].text);
	}
	return 1;
}

/* An array on a field with lines under it is SHCL_SET_HAS_CHILDREN, as from
   the array setters, and text that is not valid UTF-8 is SHCL_SET_NOT_UTF8. */
shcl_set_status shcl_set_literal(shcl_doc *d, const char *path, size_t plen, const char *text, size_t tlen) {
	ShclArena *a = &d->arena; ShclStr p; p.p = path; p.n = plen; ShclStr in; in.p = text; in.n = tlen;
	ShclValue v;
	ShclMark m = arena_mark(a);
	if (!literal_value(a, &d->scratch, in, &v)) {
		arena_release(a, m);
		return w_refuse(d, p, shcl_utf8_valid(in.p, in.n) ? SHCL_SET_NOT_ONE_VALUE : SHCL_SET_NOT_UTF8);
	}
	/* Text that parsed as one value and still has no line that reads back is
	   still not one value, as far as the caller can tell. */
	shcl_set_status st = w_set_marked_as(d, p, v, m, 0);
	return st == SHCL_SET_NO_READ_BACK ? SHCL_SET_NOT_ONE_VALUE : st;
}
shcl_set_status shcl_set_datetime(shcl_doc *d, const char *path, size_t plen, const shcl_datetime *dt) { ShclStr p; p.p = path; p.n = plen; if (!dt_reads_back(&d->scratch, dt)) return w_refuse(d, p, SHCL_SET_BAD_DATETIME); ShclArena *a = &d->arena; ShclMark m = arena_mark(a); return w_set_marked(d, p, w_cell1(a, w_dt_text(a, dt)), m); }
// Bind a raw block at a path, picking a fence longer than any content line.
// The info-string is stored as a fence line would read it back (trimmed the
// way the load trims one); one that would not read back whole - it holds a
// line break, or a `#`, which reads as a comment - fails the write
// (SHCL_SET_BAD_RAW_INFO), as does a body line ending in CR
// (SHCL_SET_BAD_RAW_BODY), since the load takes the trailing CR run off every
// line.
shcl_set_status shcl_set_raw(shcl_doc *d, const char *path, size_t plen, const char *content, size_t clen, const char *info, size_t ilen) {
	ShclArena *a = &d->arena; ShclStr p; p.p = path; p.n = plen;
	ShclStr it; it.p = info ? info : ""; it.n = ilen;
	it = s_trim_wsp(it);
	ShclMark m = arena_mark(a);
	ShclStr c = w_dupz(a, content, clen), inf = s_dup(a, it);
	unsigned char fc; size_t fl; w_choose_fence(c, &fc, &fl);
	ShclValue v; memset(&v, 0, sizeof v); v.kind = V_RAW;
	v.raw = (ShclRawVal *)arena_alloc(a, sizeof(ShclRawVal));
	v.raw->content = c; v.raw->info = inf; v.raw->fence_char = fc; v.raw->fence_len = fl;
	return w_set_marked(d, p, v, m);
}

shcl_set_status shcl_set_int_array(shcl_doc *d, const char *path, size_t plen, const int64_t *v, size_t n) {
	ShclArena *a = &d->arena; ShclStr p; p.p = path; p.n = plen; ShclMark m = arena_mark(a); ShclStr *t = (ShclStr *)arena_alloc(a, (n ? n : 1) * sizeof(ShclStr));
	for (size_t i = 0; i < n; i++) t[i] = w_int_text(a, v[i]);
	return w_set_marked(d, p, w_array(a, t, n), m);
}
shcl_set_status shcl_set_float_array(shcl_doc *d, const char *path, size_t plen, const double *v, size_t n) {
	ShclStr p; p.p = path; p.n = plen;
	for (size_t i = 0; i < n; i++) if (!isfinite(v[i])) return w_refuse(d, p, SHCL_SET_NOT_FINITE);
	ShclArena *a = &d->arena; ShclMark m = arena_mark(a); ShclStr *t = (ShclStr *)arena_alloc(a, (n ? n : 1) * sizeof(ShclStr));
	for (size_t i = 0; i < n; i++) t[i] = w_float_text(a, v[i]);
	return w_set_marked(d, p, w_array(a, t, n), m);
}
shcl_set_status shcl_set_bool_array(shcl_doc *d, const char *path, size_t plen, const int *v, size_t n) {
	ShclArena *a = &d->arena; ShclStr p; p.p = path; p.n = plen; ShclMark m = arena_mark(a); ShclStr *t = (ShclStr *)arena_alloc(a, (n ? n : 1) * sizeof(ShclStr));
	for (size_t i = 0; i < n; i++) t[i] = w_bool_text(v[i]);
	return w_set_marked(d, p, w_array(a, t, n), m);
}
shcl_set_status shcl_set_string_array(shcl_doc *d, const char *path, size_t plen, const char *const *v, const size_t *lens, size_t n) {
	ShclArena *a = &d->arena; ShclStr p; p.p = path; p.n = plen; ShclMark m = arena_mark(a); ShclStr *t = (ShclStr *)arena_alloc(a, (n ? n : 1) * sizeof(ShclStr));
	for (size_t i = 0; i < n; i++) { ShclStr in; in.p = v[i]; in.n = lens[i]; t[i] = s_dup(a, in); }
	return w_set_marked(d, p, w_array(a, t, n), m);
}
shcl_set_status shcl_set_datetime_array(shcl_doc *d, const char *path, size_t plen, const shcl_datetime *v, size_t n) {
	ShclStr p; p.p = path; p.n = plen;
	for (size_t i = 0; i < n; i++) if (!dt_reads_back(&d->scratch, &v[i])) return w_refuse(d, p, SHCL_SET_BAD_DATETIME);
	ShclArena *a = &d->arena; ShclMark m = arena_mark(a); ShclStr *t = (ShclStr *)arena_alloc(a, (n ? n : 1) * sizeof(ShclStr));
	for (size_t i = 0; i < n; i++) t[i] = w_dt_text(a, &v[i]);
	return w_set_marked(d, p, w_array(a, t, n), m);
}
shcl_set_status shcl_set_stacked(shcl_doc *d, const char *path, size_t plen, int on) { // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
	ShclStr p; p.p = path; p.n = plen;
	arena_reset(&d->scratch);
	shcl_set_status why = w_check_set_path(d, &d->scratch, p);
	size_t idx;
	int found = why == SHCL_SET_OK && w_write_target(d, p, &idx);
	arena_reset(&d->scratch);
	if (!found) return why;
	ShclNode *nd = &NODE(d, idx);
	on = on != 0;
	if (nd->value.kind != V_ARRAY || !nd->value.nels || nd->children.len || (stacks(nd) != 0) == on) return SHCL_SET_OK;
	if (on) {
		nd->star_list = 1;
		nd->src = s_empty();
		/* The next merge has a stacked list to put in brackets. */
		d->bracketed = 0;
		w_settle_fence_name(d, nd->parent, nd->name);
	} else if (unstack(d, nd)) refile(d, idx);
	settle_first_blank(d);
	resettle_kept(d);
	return SHCL_SET_OK;
}

/* Default forms - the "emit defaults" half of the Writer. Each one makes sure
   the field has a usable value of its type: it writes where the path is
   missing, where the field is empty, and where its value does not read as
   that type by the typed read at the document's strictness. A value it
   replaces stays above the field as a comment with a note (design.md, Default
   forms). Where the value reads, nothing is written, and the call still
   reports what a write there would: the path's verdict, then the value's,
   which the same setter gives on the probe document. NULL means the path
   alone refuses, and *st says why. */
static shcl_doc *w_default_probe(shcl_doc *d, const char *path, size_t plen, shcl_set_status *st) {
	*st = shcl_check_set_path(d, path, plen);
	if (*st != SHCL_SET_OK) return NULL;
	if (!d->probe_doc) {
		shcl_doc *e = shcl_new();
		/* A hook that returns leaves no probe to ask, as arena_panic says. */
		if (!e) { SHCL_OOM(); abort(); }
		e->probe = 1;
		d->probe_doc = e;
	}
	/* A refused value leaves its working set in scratch, and nothing else
	   ever resets a probe's. */
	arena_reset_smallest(&d->probe_doc->scratch);
	return d->probe_doc;
}

/* What a default form writes, for whichever setter it stands in front of. */
typedef struct {
	const void *v;
	size_t n;
	const size_t *lens;
	const char *info;
	size_t ilen;
} WDefault;
typedef shcl_set_status (*w_default_set)(shcl_doc *d, const char *path, size_t plen, const WDefault *w);
typedef shcl_status (*w_default_reads)(shcl_doc *d, const char *path, size_t plen);

static void put_note_text(ShclArena *a, ShclSB *b, ShclStr s);
static void note_stamp(ShclArena *a, ShclSB *b);
static int emit_value_text(ShclArena *a, const ShclValue *v, ShclStr *out);

/* A default written over a value that does not read as its type. The old
   line goes above the field as a comment, so nothing typed by hand is lost.
   A raw block stays, since its body has no one-line comment. */
static shcl_set_status w_replace_default(shcl_doc *d, const char *path, size_t plen, const char *what, w_default_set set, const WDefault *w) {
	ShclArena *a = &d->arena; ShclStr p; p.p = path; p.n = plen; size_t idx;
	if (!w_write_target(d, p, &idx)) return set(d, path, plen, w);
	if (NODE(d, idx).value.kind == V_RAW) return SHCL_SET_RAW_BLOCK;
	/* Written the way the canonical text writes the line, so the note is the
	   same on a document and on a reload of its text. */
	ShclMark m = arena_mark(a);
	ShclStr val;
	emit_value_text(&d->scratch, &NODE(d, idx).value, &val);
	ShclSB b = {0};
	sb_puts(a, &b, "# "); sb_putS(a, &b, emit_name(&d->scratch, NODE(d, idx).name));
	sb_puts(a, &b, ": "); sb_putS(a, &b, val);
	sb_puts(a, &b, "  ## replaced by shcl when setting a default for ");
	put_note_text(a, &b, p);
	sb_puts(a, &b, ", ");
	note_stamp(a, &b);
	sb_puts(a, &b, ": not "); sb_puts(a, &b, what);
	ShclStr was = sb_S(&b);
	size_t parent = NODE(d, idx).parent; ShclStr name = NODE(d, idx).name;
	shcl_set_status st = set(d, path, plen, w);
	if (st != SHCL_SET_OK) { arena_release(a, m); return st; }
	/* A value equal to another instance's folds the two, and the earlier one
	   stays. Asked of the name's instances, not every sibling, or N defaults
	   under one parent cost N squared. */
	size_t at = idx, k;
	ShclVecSize kids = {0};
	children_named(d, &d->scratch, parent, name, &kids);
	for (k = 0; k < kids.len && kids.data[k] != idx; k++) {}
	if (k == kids.len) {
		for (size_t i = 0; i < kids.len; i++) {
			const ShclNode *c = &NODE(d, kids.data[i]);
			if (merge_eq(c->name, &c->value, name, &NODE(d, idx).value)) { at = kids.data[i]; break; }
		}
	}
	w_push_comment(d, at, was);
	return SHCL_SET_OK;
}

static shcl_set_status w_set_default(shcl_doc *d, const char *path, size_t plen, const char *what, w_default_reads reads, w_default_set set, const WDefault *w) {
	if (!shcl_exists(d, path, plen)) return set(d, path, plen, w);
	shcl_set_status st;
	shcl_doc *e = w_default_probe(d, path, plen, &st);
	if (!e) return st;
	st = set(e, "v", 1, w);
	if (st != SHCL_SET_OK) return st;
	ShclMark m = arena_mark(&d->reads);
	shcl_status r = reads(d, path, plen);
	arena_release(&d->reads, m);
	if (r == SHCL_GOOD) return SHCL_SET_OK;
	if (r == SHCL_BAD_TYPE) return w_replace_default(d, path, plen, what, set, w);
	return set(d, path, plen, w);
}

static shcl_status w_reads_int(shcl_doc *d, const char *p, size_t n) { return shcl_read_int(d, p, n).status; }
static shcl_status w_reads_float(shcl_doc *d, const char *p, size_t n) { return shcl_read_float(d, p, n).status; }
static shcl_status w_reads_bool(shcl_doc *d, const char *p, size_t n) { return shcl_read_bool_(d, p, n).status; }
static shcl_status w_reads_string(shcl_doc *d, const char *p, size_t n) { return shcl_read_string(d, p, n).status; }
static shcl_status w_reads_datetime(shcl_doc *d, const char *p, size_t n) { return shcl_read_datetime(d, p, n).status; }
static shcl_status w_reads_raw(shcl_doc *d, const char *p, size_t n) { return shcl_read_raw(d, p, n).status; }
static shcl_status w_reads_int_array(shcl_doc *d, const char *p, size_t n) { return shcl_read_int_array(d, p, n).status; }
static shcl_status w_reads_float_array(shcl_doc *d, const char *p, size_t n) { return shcl_read_float_array(d, p, n).status; }
static shcl_status w_reads_bool_array(shcl_doc *d, const char *p, size_t n) { return shcl_read_bool_array(d, p, n).status; }
static shcl_status w_reads_string_array(shcl_doc *d, const char *p, size_t n) { return shcl_read_string_array(d, p, n).status; }
static shcl_status w_reads_datetime_array(shcl_doc *d, const char *p, size_t n) { return shcl_read_datetime_array(d, p, n).status; }

static shcl_set_status w_sets_int(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_int(d, p, n, *(const int64_t *)w->v); }
static shcl_set_status w_sets_float(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_float(d, p, n, *(const double *)w->v); }
static shcl_set_status w_sets_bool(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_bool(d, p, n, *(const int *)w->v); }
static shcl_set_status w_sets_string(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_string(d, p, n, (const char *)w->v, w->n); }
static shcl_set_status w_sets_literal(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_literal(d, p, n, (const char *)w->v, w->n); }
static shcl_set_status w_sets_datetime(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_datetime(d, p, n, (const shcl_datetime *)w->v); }
static shcl_set_status w_sets_raw(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_raw(d, p, n, (const char *)w->v, w->n, w->info, w->ilen); }
static shcl_set_status w_sets_int_array(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_int_array(d, p, n, (const int64_t *)w->v, w->n); }
static shcl_set_status w_sets_float_array(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_float_array(d, p, n, (const double *)w->v, w->n); }
static shcl_set_status w_sets_bool_array(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_bool_array(d, p, n, (const int *)w->v, w->n); }
static shcl_set_status w_sets_string_array(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_string_array(d, p, n, (const char *const *)w->v, w->lens, w->n); }
static shcl_set_status w_sets_datetime_array(shcl_doc *d, const char *p, size_t n, const WDefault *w) { return shcl_set_datetime_array(d, p, n, (const shcl_datetime *)w->v, w->n); }

shcl_set_status shcl_set_int_default(shcl_doc *d, const char *path, size_t plen, int64_t v) { WDefault w = {&v, 0, NULL, NULL, 0}; return w_set_default(d, path, plen, "an int", w_reads_int, w_sets_int, &w); } // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
shcl_set_status shcl_set_float_default(shcl_doc *d, const char *path, size_t plen, double v) { WDefault w = {&v, 0, NULL, NULL, 0}; return w_set_default(d, path, plen, "a float", w_reads_float, w_sets_float, &w); } // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
shcl_set_status shcl_set_bool_default(shcl_doc *d, const char *path, size_t plen, int v) { WDefault w = {&v, 0, NULL, NULL, 0}; return w_set_default(d, path, plen, "a bool", w_reads_bool, w_sets_bool, &w); } // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
shcl_set_status shcl_set_string_default(shcl_doc *d, const char *path, size_t plen, const char *s, size_t slen) { WDefault w = {s, slen, NULL, NULL, 0}; return w_set_default(d, path, plen, "a string", w_reads_string, w_sets_string, &w); }
shcl_set_status shcl_set_literal_default(shcl_doc *d, const char *path, size_t plen, const char *text, size_t tlen) { WDefault w = {text, tlen, NULL, NULL, 0}; return w_set_default(d, path, plen, "a string", w_reads_string, w_sets_literal, &w); }
shcl_set_status shcl_set_datetime_default(shcl_doc *d, const char *path, size_t plen, const shcl_datetime *dt) { WDefault w = {dt, 0, NULL, NULL, 0}; return w_set_default(d, path, plen, "a datetime", w_reads_datetime, w_sets_datetime, &w); }
shcl_set_status shcl_set_raw_default(shcl_doc *d, const char *path, size_t plen, const char *content, size_t clen, const char *info, size_t ilen) { WDefault w = {content, clen, NULL, info, ilen}; return w_set_default(d, path, plen, "a raw block", w_reads_raw, w_sets_raw, &w); }
shcl_set_status shcl_set_int_array_default(shcl_doc *d, const char *path, size_t plen, const int64_t *v, size_t n) { WDefault w = {v, n, NULL, NULL, 0}; return w_set_default(d, path, plen, "an int array", w_reads_int_array, w_sets_int_array, &w); }
shcl_set_status shcl_set_float_array_default(shcl_doc *d, const char *path, size_t plen, const double *v, size_t n) { WDefault w = {v, n, NULL, NULL, 0}; return w_set_default(d, path, plen, "a float array", w_reads_float_array, w_sets_float_array, &w); }
shcl_set_status shcl_set_bool_array_default(shcl_doc *d, const char *path, size_t plen, const int *v, size_t n) { WDefault w = {v, n, NULL, NULL, 0}; return w_set_default(d, path, plen, "a bool array", w_reads_bool_array, w_sets_bool_array, &w); }
shcl_set_status shcl_set_string_array_default(shcl_doc *d, const char *path, size_t plen, const char *const *v, const size_t *lens, size_t n) { WDefault w = {v, n, lens, NULL, 0}; return w_set_default(d, path, plen, "a string array", w_reads_string_array, w_sets_string_array, &w); } // NOLINT(bugprone-multi-level-implicit-pointer-conversion): WDefault keeps an array as void *, and w_sets_string_array casts it back
shcl_set_status shcl_set_datetime_array_default(shcl_doc *d, const char *path, size_t plen, const shcl_datetime *v, size_t n) { WDefault w = {v, n, NULL, NULL, 0}; return w_set_default(d, path, plen, "a datetime array", w_reads_datetime_array, w_sets_datetime_array, &w); }

// --- Layered loading: overlay a higher-priority document onto a lower one ----

// Deep-copy a value from `over`'s arena into `d`'s, so the merged doc is
// self-contained (over may be freed after the merge).
static ShclValue w_dup_value(ShclArena *a, const ShclValue *v) {
	ShclValue r; memset(&r, 0, sizeof r); r.kind = v->kind;
	if (v->kind == V_CELL || v->kind == V_ARRAY) {
		r.nels = v->nels;
		r.els = (ShclElement *)arena_alloc(a, (v->nels ? v->nels : 1) * sizeof(ShclElement));
		for (size_t i = 0; i < v->nels; i++) { r.els[i].text = s_dup(a, v->els[i].text); r.els[i].mark = v->els[i].mark; }
	} else if (v->kind == V_RAW) {
		r.raw = (ShclRawVal *)arena_alloc(a, sizeof(ShclRawVal));
		r.raw->content = s_dup(a, v->raw->content); r.raw->info = s_dup(a, v->raw->info);
		r.raw->fence_char = v->raw->fence_char; r.raw->fence_len = v->raw->fence_len;
	}
	return r;
}

// Deep-copy over's subtree at `oi` into d's arena under `parent`. d->nodes may
// reallocate on push, so parent's children vec is fetched only via NODE().
static ShclTrivia *w_clone_trivia(ShclArena *a, const ShclTrivia *st) {
	ShclTrivia *nt = (ShclTrivia *)arena_alloc(a, sizeof(ShclTrivia));
	memset(nt, 0, sizeof(ShclTrivia));
	nt->trailing = s_dup(a, st->trailing);
	for (size_t i = 0; i < st->leading.len; i++) ShclVecLead_push(a, &nt->leading, lead_copy(a, &st->leading.data[i]));
	for (size_t i = 0; i < st->after.len; i++) ShclVecLead_push(a, &nt->after, lead_copy(a, &st->after.data[i]));
	for (size_t i = 0; i < st->inside.len; i++) ShclVecLead_push(a, &nt->inside, lead_copy(a, &st->inside.data[i]));
	for (size_t i = 0; i < st->head.len; i++) ShclVecLead_push(a, &nt->head, lead_copy(a, &st->head.data[i]));
	for (size_t i = 0; i < st->among.len; i++) {
		ShclAmong am; am.before = st->among.data[i].before;
		am.lead = lead_copy(a, &st->among.data[i].lead);
		ShclVecAmong_push(a, &nt->among, am);
	}
	for (size_t i = 0; i < st->notes.len; i++) {
		ShclNote no; no.at = st->notes.data[i].at; no.text = s_dup(a, st->notes.data[i].text);
		ShclVecNote_push(a, &nt->notes, no);
	}
	return nt;
}
/* A node and the node it came from, for the walks that keep their own stack. */
typedef struct { size_t node, from; } ShclNodePair;
DEFINE_VEC(ShclVecNodePair, ShclNodePair)

/* One node of w_clone_subtree: everything but the children. */
static size_t w_clone_node(shcl_doc *d, const shcl_doc *over, size_t oi, size_t parent) { // NOLINT(bugprone-easily-swappable-parameters): source node, then the parent it goes under
	ShclArena *a = &d->arena;
	const ShclNode *src = &over->nodes.data[oi];
	ShclNode n; memset(&n, 0, sizeof n);
	n.name = s_dup(a, src->name);
	n.name_src = s_dup(a, src->name_src);
	n.value = w_dup_value(a, &src->value);
	n.parent = parent;
	n.line = src->line;
	n.star_list = src->star_list;
	n.blank_before = src->blank_before;
	n.src_set = src->src_set;
	n.src = s_dup(a, src->src);
	if (src->trivia) n.trivia = w_clone_trivia(a, src->trivia);
	size_t idx = d->nodes.len;
	nodes_push(d, n);
	return idx;
}

/* merged: the copy is a merge's, which writes every list in brackets. The
   reference recurses once per level; this keeps its own stack, as Python's
   does, so a subtree at the nesting cap fits a small thread stack. Children
   are queued last first so they pop in source order, and each appends to its
   own parent, so sibling order holds. */
static size_t w_clone_subtree(shcl_doc *d, const shcl_doc *over, size_t oi, size_t parent, int merged) { // NOLINT(bugprone-easily-swappable-parameters): source node, then the parent it goes under
	ShclArena *a = &d->arena;
	size_t root = w_clone_node(d, over, oi, parent);
	ShclVecNodePair todo; memset(&todo, 0, sizeof todo);
	ShclNodePair top; top.node = root; top.from = oi;
	ShclVecNodePair_push(&d->scratch, &todo, top);
	while (todo.len) {
		ShclNodePair p = todo.data[--todo.len];
		size_t first = todo.len;
		size_t nk = over->nodes.data[p.from].children.len; // const doc: stable
		for (size_t i = 0; i < nk; i++) {
			size_t ok = over->nodes.data[p.from].children.data[i];
			size_t c = w_clone_node(d, over, ok, p.node);
			ShclVecSize_push(a, &NODE(d, p.node).children, c);
			ShclNodePair q; q.node = c; q.from = ok;
			ShclVecNodePair_push(&d->scratch, &todo, q);
		}
		for (size_t lo = first, hi = todo.len; lo + 1 < hi; lo++, hi--) {
			ShclNodePair t = todo.data[lo]; todo.data[lo] = todo.data[hi - 1]; todo.data[hi - 1] = t;
		}
		/* Its child list is final now, and bracketing reads only the node. */
		if (merged) bracket(d, &NODE(d, p.node));
	}
	return root;
}

/* What 2 lines a merge writes once have in common, but for their depth. */
static ShclStr repeat_key(const ShclLead *l) {
	return s_starts(l->text, SHCL_FORMAT_LINE_HEAD) ? s_lit(SHCL_FORMAT_LINE_HEAD) : s_starts(l->text, SHCL_STAMP_HEAD) ? s_lit(SHCL_STAMP_HEAD) : l->text;
}
static int repeat_in(const ShclCMap *had, const ShclVecLead *here, const ShclLead *l, uint64_t h) {
	for (ShclCMapEnt *e = cmap_first(had, h); e; e = cmap_next(e, h))
		if (here->data[e->val].depth == l->depth && s_eq(repeat_key(&here->data[e->val]), repeat_key(l))) return 1;
	return 0;
}
/* Which of a merge's lines repeat one of `here`, in t: the same depth and
   text, or a Format line or stamp with the same head, whatever format each
   names. A save rewrites the line it reads to name this format, so a layer
   saved since and a base that wasn't would otherwise write the line twice. */
static const unsigned char *repeats(ShclArena *t, const ShclVecLead *here, const ShclVecLead *over) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	unsigned char *dup = (unsigned char *)arena_alloc(t, over->len + 1);
	memset(dup, 0, over->len + 1);
	if (!here->len || !over->len) return dup;
	ShclCMap had; memset(&had, 0, sizeof had);
	/* One entry a line, since equal ones would be one long chain. */
	for (size_t i = 0; i < here->len; i++) {
		uint64_t h = name_key(here->data[i].depth, repeat_key(&here->data[i]));
		if (!repeat_in(&had, here, &here->data[i], h)) cmap_put(t, &had, h, i);
	}
	for (size_t i = 0; i < over->len; i++) dup[i] = (unsigned char)repeat_in(&had, here, &over->data[i], name_key(over->data[i].depth, repeat_key(&over->data[i])));
	return dup;
}

/* The top of a layer's file joins the top of this one, as its footer joins
   the footer: a line already here is not written twice. A blank sets it off
   from the lines above it and the first field. */
static void merge_top(shcl_doc *d, const shcl_doc *over) {
	ShclArena *a = &d->arena;
	const ShclTrivia *ot = over->nodes.data[ROOT].trivia;
	if (!ot || !ot->head.len) return;
	ShclVecLead here = triv_head(&NODE(d, ROOT));
	size_t had = here.len;
	const unsigned char *dup = repeats(&d->scratch, &here, &ot->head);
	int added = 0;
	for (size_t i = 0; i < ot->head.len; i++) {
		const ShclLead *o = &ot->head.data[i];
		if (s_starts(o->text, SHCL_STAMP_HEAD)) continue;
		ShclTrivia *t = triv_mut(a, &NODE(d, ROOT));
		if (dup[i]) continue;
		ShclLead c = lead_copy(a, o);
		if (!added) c.blank_before = had > 0;
		ShclVecLead_push(a, &t->head, c);
		added = 1;
	}
	ShclVecSize kids = NODE(d, ROOT).children;
	if (added && kids.len) {
		ShclNode *nd = &NODE(d, kids.data[0]);
		if (nd->trivia && nd->trivia->leading.len) nd->trivia->leading.data[0].blank_before = 1;
		else nd->blank_before = 1;
	}
}

/* A matched instance keeps the base node, so the over side's comments have to
   move onto it or they are lost. Same rule as an in-file merge: leading
   concatenates in layer order, first trailing wins. Text is dup'd into d's
   arena - over may be freed after the merge. */
static void adopt_trivia(shcl_doc *d, size_t base, const shcl_doc *over, size_t ok) {
	ShclArena *a = &d->arena;
	const ShclTrivia *st = over->nodes.data[ok].trivia;
	if (!st) return;
	ShclTrivia *bt = triv_mut(a, &NODE(d, base));
	for (size_t i = 0; i < st->leading.len; i++)
		ShclVecLead_push(a, &bt->leading, lead_moved(a, &st->leading.data[i]));
	if (st->trailing.n) {
		if (bt->trailing.n == 0) bt->trailing = s_dup(a, st->trailing);
		else ShclVecLead_push(a, &bt->leading, lead_plain(s_dup(a, st->trailing)));
	}
	for (size_t i = 0; i < st->after.len; i++)
		ShclVecLead_push(a, &bt->after, lead_moved(a, &st->after.data[i]));
	for (size_t i = 0; i < st->inside.len; i++)
		ShclVecLead_push(a, &bt->inside, lead_moved(a, &st->inside.data[i]));
	/* As at the top of the file: a blank sets the layer's opening lines off
	   from the base's, and a line already there isn't written twice. */
	size_t had = bt->head.len;
	const unsigned char *dup = repeats(&d->scratch, &bt->head, &st->head);
	for (size_t i = 0; i < st->head.len; i++) {
		const ShclLead *o = &st->head.data[i];
		if (dup[i]) continue;
		ShclLead c = lead_moved(a, o);
		if (had && bt->head.len == had) c.blank_before = 1;
		ShclVecLead_push(a, &bt->head, c);
	}
	for (size_t i = 0; i < st->among.len; i++) {
		ShclAmong am; am.before = st->among.data[i].before;
		am.lead = lead_moved(a, &st->among.data[i].lead);
		ShclVecAmong_push(a, &bt->among, am);
	}
	for (size_t i = 0; i < st->notes.len; i++) {
		ShclNote no; no.at = st->notes.data[i].at; no.text = s_dup(a, st->notes.data[i].text);
		ShclVecNote_push(a, &bt->notes, no);
	}
	sort_item_lines(d, base);
}

/* True when child pos of kids has lines under its block at its own level that
   a blank sets off from the next child, so they are its own. */
static int set_off_tail(const shcl_doc *over, ShclVecSize kids, size_t pos) {
	ShclVecLead after = triv_after(&over->nodes.data[kids.data[pos]]);
	int off = 0;
	for (size_t i = 0; i < after.len && !off; i++) off = after.data[i].depth == 0;
	if (!off || pos + 1 >= kids.len) return 0;
	const ShclNode *nd = &over->nodes.data[kids.data[pos + 1]];
	ShclVecLead lead = triv_leading(nd);
	return lead.len ? lead.data[0].blank_before : nd->blank_before;
}

/* A blank above the node's comments, else above its line. */
static void blank_over(ShclNode *nd) {
	if (nd->trivia && nd->trivia->leading.len) nd->trivia->leading.data[0].blank_before = 1;
	else nd->blank_before = 1;
}

/* The layer's opening lines of block bp, and the lines under a child in tails,
   keep the blank under them. Else the settle files them as the next child's
   comments, which is where a reload of the text without the blank puts them
   (2026112112314153). The top of the file is merge_top's. */
static void keep_set_off(shcl_doc *d, size_t bp, const shcl_doc *over, size_t op, const ShclCMap *tails) {
	ShclVecSize kids = NODE(d, bp).children;
	if (bp != ROOT && triv_head(&over->nodes.data[op]).len && kids.len) blank_over(&NODE(d, kids.data[0]));
	if (!tails->len) return;
	for (size_t i = 0; i + 1 < kids.len; i++) {
		size_t c = kids.data[i];
		for (ShclCMapEnt *e = cmap_first(tails, (uint64_t)c); e; e = cmap_next(e, (uint64_t)c))
			if (e->val == c) { blank_over(&NODE(d, kids.data[i + 1])); break; }
	}
}

// One grouping pass over each side, then a single children rebuild: the old
// shape re-filtered the over side per distinct name and re-scanned (and
// re-keyed) the base side per over node - three O(K^2) terms at one parent,
// plus a fresh children vector per replaced name.
// One level of the overlay. The pairs whose subtrees still have to be merged
// go on pending, in order.
// codeql[cpp/complex-block] laid out as the Rust reference's w_overlay is, for parity
static void w_overlay_level(shcl_doc *d, size_t bp, const shcl_doc *over, size_t op, ShclVecNodePair *pending) {
	ShclArena *a = &d->arena;
	ShclArena *t = &d->scratch;
	ShclVecSize okids = over->nodes.data[op].children; // const doc: stable
	/* A child's lines under its block, which a blank set off from the next
	   line in its own file, keep a blank under them: the base's, the ones the
	   layer gives a matched child, and a copied child's. */
	ShclCMap tails; memset(&tails, 0, sizeof tails);
	// Over side: name -> bucket of child positions, in first-appearance
	// order. Map hits verify against what the entry's value names (hash-only
	// entries store no key).
	ShclVecS order = {0}; ShclVecSize *buckets = NULL; size_t nb = 0, cb = 0;
	ShclCMap group_of; memset(&group_of, 0, sizeof group_of);
	for (size_t i = 0; i < okids.len; i++) {
		size_t k = okids.data[i]; ShclStr nm = over->nodes.data[k].name;
		uint64_t h = cmap_hash(nm, s_empty());
		size_t g = (size_t)-1;
		for (ShclCMapEnt *e = cmap_first(&group_of, h); e; e = cmap_next(e, h)) // a hit names an entry pushed beside it
			SHCL_ANALYZER_SKIP if (s_eq(order.data[e->val], nm)) { g = e->val; break; }
		if (g == (size_t)-1) {
			if (nb == cb) { size_t nc = cb ? cb * 2 : 8; buckets = (ShclVecSize *)arena_grow(t, buckets, cb, nc, sizeof(ShclVecSize)); cb = nc; }
			memset(&buckets[nb], 0, sizeof buckets[nb]);
			g = nb++;
			cmap_put(t, &group_of, h, g);
			ShclVecS_push(t, &order, nm);
		}
		ShclVecSize_push(t, &buckets[g], i);
	}
	// Base side, one pass: every child of a name (entries index a posting
	// list, whose first element names it), which names have a container
	// instance, and which child has each (name, merge key). The posting
	// list is what keeps the override arm below off a scan of every base
	// child, which made N overridden leaves quadratic (20260918b item 58).
	ShclVecSize base = {0};
	{ ShclVecSize bk = NODE(d, bp).children; for (size_t i = 0; i < bk.len; i++) ShclVecSize_push(t, &base, bk.data[i]); }
	ShclVecSize *named = NULL; size_t nn = 0, cn = 0;
	ShclCMap by_name, has_cont, by_key;
	memset(&by_name, 0, sizeof by_name); memset(&has_cont, 0, sizeof has_cont); memset(&by_key, 0, sizeof by_key);
	for (size_t i = 0; i < base.len; i++) {
		size_t b = base.data[i]; ShclStr nm = NODE(d, b).name;
		uint64_t hn = cmap_hash(nm, s_empty());
		size_t ni = (size_t)-1;
		for (ShclCMapEnt *e = cmap_first(&by_name, hn); e; e = cmap_next(e, hn)) // a hit names an entry pushed beside it
			SHCL_ANALYZER_SKIP if (s_eq(NODE(d, named[e->val].data[0]).name, nm)) { ni = e->val; break; }
		if (ni == (size_t)-1) {
			if (nn == cn) { size_t nc = cn ? cn * 2 : 8; named = (ShclVecSize *)arena_grow(t, named, cn, nc, sizeof(ShclVecSize)); cn = nc; }
			memset(&named[nn], 0, sizeof named[nn]);
			ni = nn++;
			cmap_put(t, &by_name, hn, ni);
		}
		ShclVecSize_push(t, &named[ni], b);
		if (NODE(d, b).children.len > 0) {
			int seenc = 0;
			for (ShclCMapEnt *e = cmap_first(&has_cont, hn); e; e = cmap_next(e, hn))
				if (s_eq(NODE(d, e->val).name, nm)) { seenc = 1; break; }
			if (!seenc) cmap_put(t, &has_cont, hn, b);
		}
		uint64_t hk = merge_hash(nm, &NODE(d, b).value);
		int seenk = 0;
		for (ShclCMapEnt *e = cmap_first(&by_key, hk); e; e = cmap_next(e, hk))
			if (merge_eq(NODE(d, e->val).name, &NODE(d, e->val).value, nm, &NODE(d, b).value)) { seenk = 1; break; }
		if (!seenk) cmap_put(t, &by_key, hk, b);
	}
	for (size_t j = 0; j < base.len; j++)
		if (set_off_tail(d, base, j)) cmap_put(t, &tails, (uint64_t)base.data[j], base.data[j]);
	// Decide per name. A name whose over-side nodes are all leaves is an
	// override - but only when the base side of the group is leaf-shaped too.
	// Against a base container, a childless over-node is a wrapper mention,
	// not a leaf, so it falls through to the instance merge: a bare section
	// header in a higher layer never wipes the subtree below it. Replaced
	// groups splice in the rebuild; everything appended (unmatched instances,
	// and replaced names base never had) keeps the over file's order, which
	// the per-name pass here would otherwise regroup: app_at is indexed by
	// the over child's position.
	ShclVecSize *rep = (ShclVecSize *)arena_alloc(t, (nb ? nb : 1) * sizeof(ShclVecSize));
	int *is_rep = (int *)arena_alloc(t, (nb ? nb : 1) * sizeof(int));
	size_t *app_at = (size_t *)arena_alloc(t, (okids.len ? okids.len : 1) * sizeof(size_t));
	for (size_t i = 0; i < okids.len; i++) app_at[i] = (size_t)-1;
	size_t nappended = 0;
	int any_rep = 0;
	ShclValue ev; memset(&ev, 0, sizeof ev); ev.kind = V_EMPTY;
	for (size_t gi = 0; gi < nb; gi++) {
		ShclStr name = order.data[gi];
		ShclVecSize grp = buckets[gi];
		memset(&rep[gi], 0, sizeof rep[gi]); is_rep[gi] = 0;
		int over_leafy = 1;
		for (size_t i = 0; i < grp.len; i++) if (over->nodes.data[okids.data[grp.data[i]]].children.len > 0) { over_leafy = 0; break; }
		uint64_t hn = cmap_hash(name, s_empty());
		int inb = 0, bc = 0; size_t bni = (size_t)-1;
		for (ShclCMapEnt *e = cmap_first(&by_name, hn); e; e = cmap_next(e, hn)) // a hit names an entry pushed beside it
			SHCL_ANALYZER_SKIP if (s_eq(NODE(d, named[e->val].data[0]).name, name)) { inb = 1; bni = e->val; break; }
		for (ShclCMapEnt *e = cmap_first(&has_cont, hn); e; e = cmap_next(e, hn))
			if (s_eq(NODE(d, e->val).name, name)) { bc = 1; break; }
		if (over_leafy && !bc) {
			for (size_t i = 0; i < grp.len; i++) {
				size_t pos = grp.data[i];
				size_t c = w_clone_subtree(d, over, okids.data[pos], bp, 1);
				if (set_off_tail(over, okids, pos)) cmap_put(t, &tails, (uint64_t)c, c);
				if (inb) ShclVecSize_push(t, &rep[gi], c);
				else { app_at[pos] = c; nappended++; }
			}
			if (inb) {
				is_rep[gi] = 1; any_rep = 1;
				/* The replaced leaf's comments go with it, which the spec
				   allows; a content-malformed line retained on it is content
				   the parser promised to keep, so those move onto the
				   replacement. A comment starts with `#`, a retained line
				   never does. The texts already live in the document arena. */
				ShclVecLead kept = {0}, inside = {0};
				for (size_t i = 0; i < named[bni].len; i++) {
					size_t b = named[bni].data[i];
					const ShclTrivia *bt = NODE(d, b).trivia;
					if (!bt) continue;
					/* The leaf's own comments are the ones a remove would
					   take: above it those after its last kept line, below it
					   those before its first kept line or blank. The rest sit
					   with a kept line beside it, or a blank sets them off,
					   and stay. A settled line counts as the comment a reload
					   reads it as. */
					size_t above = 0, below = bt->after.len;
					for (size_t k = bt->leading.len; k > 0; k--)
						if (!(bt->leading.data[k - 1].text.n && bt->leading.data[k - 1].text.p[0] == '#')) { above = k; break; }
					for (size_t k = 0; k < bt->after.len; k++)
						if (!(bt->after.data[k].text.n && bt->after.data[k].text.p[0] == '#') || bt->after.data[k].blank_before) { below = k; break; }
					for (size_t k = 0; k < above; k++) ShclVecLead_push(t, &kept, bt->leading.data[k]);
					const ShclVecLead *lists[3] = { &bt->leading, &bt->inside, &bt->after };
					size_t from[3] = { above, 0, 0 }, to[3] = { bt->leading.len, bt->inside.len, below };
					/* A line kept inside its block stays there, as when a setter
					   changes the leaf in place. */
					for (size_t li = 0; li < 3; li++) {
						for (size_t k = from[li]; k < to[li]; k++) {
							if (!(lists[li]->data[k].text.n && lists[li]->data[k].text.p[0] == '#')) ShclVecLead_push(t, li == 1 ? &inside : &kept, lists[li]->data[k]);
							/* A settled one goes with the leaf's comments
							   (decided 2026-09-28), so it is no longer owed. */
							else if (lists[li]->data[k].kept && d->kept_owed > 0) d->kept_owed--;
						}
						/* The lines among a list's elements come after its leading ones. */
						if (li == 0) {
							for (size_t k = 0; k < bt->among.len; k++) {
								if (!(bt->among.data[k].lead.text.n && bt->among.data[k].lead.text.p[0] == '#')) ShclVecLead_push(t, &kept, bt->among.data[k].lead);
								else if (bt->among.data[k].lead.kept && d->kept_owed > 0) d->kept_owed--;
							}
						}
					}
					for (size_t k = below; k < bt->after.len; k++) ShclVecLead_push(t, &kept, bt->after.data[k]);
				}
				if (kept.len) {
					ShclTrivia *ct = triv_mut(a, &NODE(d, rep[gi].data[0]));
					ShclVecLead lead = {0};
					for (size_t k = 0; k < kept.len; k++) ShclVecLead_push(a, &lead, kept.data[k]);
					for (size_t k = 0; k < ct->leading.len; k++) ShclVecLead_push(a, &lead, ct->leading.data[k]);
					ct->leading = lead;
					/* Comments from two sources now share one run. */
					restep(&ct->leading);
				}
				if (inside.len) {
					ShclTrivia *ct = triv_mut(a, &NODE(d, rep[gi].data[0]));
					ShclVecLead ins = {0};
					for (size_t k = 0; k < inside.len; k++) ShclVecLead_push(a, &ins, inside.data[k]);
					for (size_t k = 0; k < ct->inside.len; k++) ShclVecLead_push(a, &ins, ct->inside.data[k]);
					ct->inside = ins;
					restep(&ct->inside);
				}
			}
		} else {
			for (size_t i = 0; i < grp.len; i++) {
				size_t pos = grp.data[i];
				size_t ok = okids.data[pos];
				uint64_t hk = merge_hash(name, &over->nodes.data[ok].value);
				size_t b = (size_t)-1;
				for (ShclCMapEnt *e = cmap_first(&by_key, hk); e; e = cmap_next(e, hk))
					if (merge_eq(NODE(d, e->val).name, &NODE(d, e->val).value, name, &over->nodes.data[ok].value)) { b = e->val; break; }
				/* A raw block in the higher layer fills a same-named empty binding
				   below, exactly as a fence line fills one inside a single file.
				   Without it, merging two documents and parsing them run together
				   disagree: both bindings survive here and fold there, so the
				   merged output is not a formatter fixpoint. */
				if (b == (size_t)-1 && over->nodes.data[ok].value.kind == V_RAW) {
					uint64_t he = merge_hash(name, &ev);
					size_t emt = (size_t)-1;
					for (ShclCMapEnt *e = cmap_first(&by_key, he); e; e = cmap_next(e, he))
						if (merge_eq(NODE(d, e->val).name, &NODE(d, e->val).value, name, &ev)) { emt = e->val; break; }
					if (emt != (size_t)-1) {
						NODE(d, emt).value = w_dup_value(a, &over->nodes.data[ok].value);
						cmap_del(&by_key, he, emt);
						int seenk = 0;
						for (ShclCMapEnt *e = cmap_first(&by_key, hk); e; e = cmap_next(e, hk))
							if (merge_eq(NODE(d, e->val).name, &NODE(d, e->val).value, name, &over->nodes.data[ok].value)) { seenk = 1; break; }
						if (!seenk) cmap_put(t, &by_key, hk, emt);
						b = emt;
					}
				}
				if (b != (size_t)-1) {
					if (set_off_tail(over, okids, pos)) cmap_put(t, &tails, (uint64_t)b, b);
					adopt_trivia(d, b, over, ok);
					ShclNodePair pr; pr.node = b; pr.from = ok;
					ShclVecNodePair_push(t, pending, pr);
				}
				else {
					app_at[pos] = w_clone_subtree(d, over, ok, bp, 1); nappended++;
					if (set_off_tail(over, okids, pos)) cmap_put(t, &tails, (uint64_t)app_at[pos], app_at[pos]);
				}
			}
		}
	}
	if (!any_rep && nappended == 0) { keep_set_off(d, bp, over, op, &tails); return; }
	// Rebuild once: each replaced group goes to its name's first original
	// position (dropped nodes stay in the arena, unreferenced - reads and
	// emit walk children from the root), appends go at the end. One splice
	// per group, flagged on the group itself.
	int *spliced = (int *)arena_alloc(t, (nb ? nb : 1) * sizeof(int));
	for (size_t gi = 0; gi < nb; gi++) spliced[gi] = 0;
	/* Built in scratch and copied out exactly sized below: a builder growing in
	   the document arena abandons its doubling chain there, which cost about a
	   megabyte per merge on a 40000-child parent. */
	ShclVecSize nw = {0};
	for (size_t i = 0; i < base.len; i++) {
		size_t b = base.data[i]; ShclStr nm = NODE(d, b).name;
		uint64_t hn = cmap_hash(nm, s_empty());
		size_t g = (size_t)-1;
		for (ShclCMapEnt *e = cmap_first(&group_of, hn); e; e = cmap_next(e, hn))
			if (s_eq(order.data[e->val], nm)) { g = e->val; break; }
		if (g != (size_t)-1 && is_rep[g]) {
			if (!spliced[g]) {
				spliced[g] = 1;
				for (size_t k = 0; k < rep[g].len; k++) ShclVecSize_push(t, &nw, rep[g].data[k]);
			}
		} else {
			ShclVecSize_push(t, &nw, b);
		}
	}
	for (size_t k = 0; k < okids.len; k++) if (app_at[k] != (size_t)-1) ShclVecSize_push(t, &nw, app_at[k]);
	/* Into the parent's own array when it fits, which a leaf override always
	   does: an exact-sized copy per merge abandoned the whole list in the
	   document arena each time - 420 KB per merge on a 40000-key parent, where
	   the spec promises about a megabyte for five hundred. Appends that outgrow
	   it get room to double, so a stack of them amortizes. */
	ShclVecSize kept = NODE(d, bp).children;
	if (!kept.data || nw.len > kept.cap) {
		kept.cap = nw.len ? nw.len * 2 : 1;
		kept.data = (size_t *)arena_alloc(a, kept.cap * sizeof(size_t));
	}
	for (size_t k = 0; k < nw.len; k++) kept.data[k] = nw.data[k];
	kept.len = nw.len;
	NODE(d, bp).children = kept;
	keep_set_off(d, bp, over, op, &tails);
}

/* The reference recurses once per level here. This keeps its own stack, as
   Python's does, so a merge at the nesting cap fits a small thread stack. A
   level's rebuild reads nothing the deeper levels change, so deferring them
   changes no result, and the walk stays depth-first and in order. touched
   gets the base blocks it visits, which are the ones a merge settles. */
static void w_overlay(shcl_doc *d, size_t bp, const shcl_doc *over, size_t op, ShclVecSize *touched) {
	ShclVecNodePair todo; memset(&todo, 0, sizeof todo);
	ShclNodePair top; top.node = bp; top.from = op;
	ShclVecNodePair_push(&d->scratch, &todo, top);
	while (todo.len) {
		ShclNodePair p = todo.data[--todo.len];
		ShclVecSize_push(&d->scratch, touched, p.node);
		size_t first = todo.len;
		w_overlay_level(d, p.node, over, p.from, &todo);
		for (size_t lo = first, hi = todo.len; lo + 1 < hi; lo++, hi--) {
			ShclNodePair t = todo.data[lo]; todo.data[lo] = todo.data[hi - 1]; todo.data[hi - 1] = t;
		}
		/* A merge writes a list in brackets, once its child list is final. */
		if (p.node != bp) bracket(d, &NODE(d, p.node));
	}
}

void shcl_merge(shcl_doc *d, const shcl_doc *over) {
	// The walk reads over while it writes d, so the same document on both sides
	// grew until SHCL_OOM.
	if (over == d) return;
	index_drop(d);
	d->has_source = 0;
	d->lost += over->lost;
	/* The layer's lines are in the document now, read by these rules. */
	d->newer |= over->newer;
	/* And a layer's save refusing its unconverted lines refuses them here too, or they'd go out under this format's stamp. */
	if (!d->layer_old) d->layer_old = s_layer_old_line(over);
	d->kept_owed += over->kept_owed;
	/* The layer's own kept lines were modeled against its own tree. */
	int fresh = over->kept;
	d->kept |= over->kept;
	d->arrays |= over->arrays;
	ShclArena *a = &d->arena;
	arena_reset(&d->scratch); // merge temporaries (compare keys, clone lists) die here
	/* Only a block the overlay visited can have a changed child list or
	   comments; the rest was settled when it was built. Settling the whole tree
	   made every merge cost the document (20260924 item 6). A block's settle
	   writes only below it, so the order does not matter. */
	/* Every list goes in brackets, whatever form its layers used, so a merge of
	   the merged text gives the same text. After the first, only what the
	   overlay brings or visits can be stacked. */
	if (!d->bracketed) {
		ShclVecSize moved = {0};
		for (size_t n = 1; n < d->nodes.len; n++) {
			const ShclTrivia *tr = NODE(d, n).trivia;
			if (tr && (tr->among.len || tr->notes.len)) ShclVecSize_push(&d->scratch, &moved, n);
			bracket(d, &NODE(d, n));
		}
		/* The lines a list's items had are filed as a reload files them. */
		ShclPlaces pl = {0};
		for (size_t k = 0; k < moved.len; k++) refile_by(d, moved.data[k], &pl);
		d->bracketed = 1;
	}
	/* A stamp at the end stays the last line, so a merge over the saved text
	   gives what one over the document does. */
	ShclLead stamp;
	memset(&stamp, 0, sizeof stamp);
	int has_stamp = d->orphans.len && d->orphans.data[d->orphans.len - 1].depth == 0 && s_starts(d->orphans.data[d->orphans.len - 1].text, SHCL_STAMP_HEAD);
	if (has_stamp) stamp = d->orphans.data[--d->orphans.len];
	ShclVecSize touched = {0};
	w_overlay(d, ROOT, over, ROOT, &touched);
	merge_top(d, over);
	for (size_t k = 0; k < touched.len; k++) w_settle(d, touched.data[k], 1);
	// Layers commonly share a footer; keeping one copy of each keeps a stack
	// of files from repeating it once per layer. Only the lines already here
	// count: a layer's own repeats are its content.
	const unsigned char *dup = repeats(&d->scratch, &d->orphans, &over->orphans);
	/* A repeat skipped here may be the line the next one sat under, and a
	   reload puts a comment at most one level past the comment or kept field
	   line before it, so none goes deeper than that. */
	size_t room = 0;
	for (size_t k = d->orphans.len; k-- > 0;) if (!s_starts(d->orphans.data[k].text, " ") && !s_starts(d->orphans.data[k].text, "\t")) { room = d->orphans.data[k].depth + 1; break; }
	for (size_t i = 0; i < over->orphans.len; i++) {
		ShclStr ot = over->orphans.data[i].text;
		size_t depth = over->orphans.data[i].depth;
		/* A layer's stamp names the layer's file, and the merged text gets its
		   own when it is written. */
		if (s_starts(ot, SHCL_STAMP_HEAD)) continue;
		/* A kept line with kept lines under it goes in whole, so none of them
		   lands under some other line. */
		int whole = 0;
		if (is_field(ot)) {
			size_t prev = i, next = i + 1;
			while (prev > 0 && !is_field(over->orphans.data[prev - 1].text)) prev--;
			while (next < over->orphans.len && !is_field(over->orphans.data[next].text)) next++;
			whole = (depth > 0 && prev > 0) || (next < over->orphans.len && over->orphans.data[next].depth > 0);
		}
		if (dup[i] && !whole) {
			/* The table lets the dedup skip a footer line the base has. */
			if (lead_is_kept_line(&over->orphans.data[i]) && d->kept_owed > 0) d->kept_owed--;
			continue;
		}
		if (ot.n && ot.p[0] == '#') { if (depth > room) depth = room; room = depth + 1; }
		else if (is_field(ot)) room = depth + 1;
		ShclLead o = lead_moved(a, &over->orphans.data[i]);
		o.depth = depth;
		ShclVecLead_push(a, &d->orphans, o);
	}
	if (has_stamp) ShclVecLead_push(a, &d->orphans, stamp);
	settle_first_blank(d);
	if (fresh) settle_kept(d);
	else resettle_kept(d);
}

int64_t shcl_get_int_or(shcl_doc *d, const char *path, size_t plen, int64_t def) { // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
	shcl_read_i64 r = shcl_read_int(d, path, plen); return r.status == SHCL_GOOD ? r.value : def;
}
double shcl_get_float_or(shcl_doc *d, const char *path, size_t plen, double def) { // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
	shcl_read_f64 r = shcl_read_float(d, path, plen); return r.status == SHCL_GOOD ? r.value : def;
}
int shcl_get_bool_or(shcl_doc *d, const char *path, size_t plen, int def) { // NOLINT(bugprone-easily-swappable-parameters): a length follows its pointer
	shcl_read_bool r = shcl_read_bool_(d, path, plen); return r.status == SHCL_GOOD ? r.value : def;
}

shcl_read_i64 shcl_read_int(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_i64 R; ShclStr p; p.p = path; p.n = plen; ShclElement *el; shcl_status st = scalar_at(d, p, &el);
	if (st != SHCL_GOOD) { R.value = 0; R.status = st; return R; }
	int64_t v; if (parse_int_text(&d->scratch, el, d->strictness, &v)) { R.value = v; R.status = SHCL_GOOD; }
	else { R.value = 0; R.status = SHCL_BAD_TYPE; }
	return R;
}
shcl_read_f64 shcl_read_float(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_f64 R; ShclStr p; p.p = path; p.n = plen; ShclElement *el; shcl_status st = scalar_at(d, p, &el);
	if (st != SHCL_GOOD) { R.value = 0; R.status = st; return R; }
	double v; if (parse_float_text(&d->scratch, el, d->strictness, &v)) { R.value = v; R.status = SHCL_GOOD; }
	else { R.value = 0; R.status = SHCL_BAD_TYPE; }
	return R;
}
shcl_read_bool shcl_read_bool_(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_bool R; ShclStr p; p.p = path; p.n = plen; ShclElement *el; shcl_status st = scalar_at(d, p, &el);
	if (st != SHCL_GOOD) { R.value = 0; R.status = st; return R; }
	int v; if (parse_bool_text(&d->scratch, el->text, d->strictness, &v)) { R.value = v; R.status = SHCL_GOOD; }
	else { R.value = 0; R.status = SHCL_BAD_TYPE; }
	return R;
}
shcl_read_dt shcl_read_datetime(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_dt R; ShclStr p; p.p = path; p.n = plen; ShclElement *el; shcl_status st = scalar_at(d, p, &el);
	memset(&R.value, 0, sizeof R.value); R.value.zone = SHCL_ZONE_NONE;
	if (st != SHCL_GOOD) { R.status = st; return R; }
	// scratch, not the doc arena: parse_datetime only allocates split temporaries
	// there, and the frac it hands back slices el->text, which outlives the call.
	if (parse_datetime(&d->scratch, el->text, &R.value)) R.status = SHCL_GOOD;
	else { memset(&R.value, 0, sizeof R.value); R.value.zone = SHCL_ZONE_NONE; R.status = SHCL_BAD_TYPE; }
	return R;
}
/* scalar_at with the node's name, for the reads whose bare number takes its
   unit from the name. */
static shcl_status scalar_named_at(shcl_doc *d, ShclStr path, ShclElement **el, ShclStr *name) {
	ShclResolved r;
	*el = NULL;
	if (!resolve(d, path, &r)) return SHCL_BAD_PATH;
	if (r.kind == R_NONE) return SHCL_NOT_FOUND;
	if (r.kind == R_MANY || r.kind == R_SLOTS) return SHCL_MULTIPLE;
	*name = NODE(d, r.one).name;
	return scalar_element(&NODE(d, r.one).value, el);
}
shcl_read_i64 shcl_read_duration(shcl_doc *d, const char *path, size_t plen, shcl_duration_unit unit) {
	shcl_read_i64 R; ShclStr p; p.p = path; p.n = plen; ShclElement *el; ShclStr name = s_empty();
	shcl_status st = scalar_named_at(d, p, &el, &name);
	R.value = 0;
	if (st != SHCL_GOOD) { R.status = st; return R; }
	shcl_duration_unit bare = name_duration_unit(name);
	if (bare == SHCL_DURATION_NONE) bare = unit;
	unsigned units; shcl_duration_unit first;
	R.status = parse_duration_text(el->text, bare, &R.value, &units, &first) ? SHCL_GOOD : SHCL_BAD_TYPE;
	if (R.status != SHCL_GOOD) R.value = 0;
	return R;
}
shcl_read_i64 shcl_read_size(shcl_doc *d, const char *path, size_t plen, shcl_size_unit unit, int decimal) {
	shcl_read_i64 R; ShclStr p; p.p = path; p.n = plen; ShclElement *el; ShclStr name = s_empty();
	shcl_status st = scalar_named_at(d, p, &el, &name);
	R.value = 0;
	if (st != SHCL_GOOD) { R.status = st; return R; }
	shcl_size_unit bare = name_size_unit(name), vu;
	if (bare == SHCL_SIZE_NONE) bare = unit;
	R.status = parse_size_text(el->text, bare, decimal, &R.value, &vu) ? SHCL_GOOD : SHCL_BAD_TYPE;
	if (R.status != SHCL_GOOD) R.value = 0;
	return R;
}
int64_t shcl_get_duration_or(shcl_doc *d, const char *path, size_t plen, shcl_duration_unit unit, int64_t def) {
	shcl_read_i64 r = shcl_read_duration(d, path, plen, unit); return r.status == SHCL_GOOD ? r.value : def;
}
int64_t shcl_get_size_or(shcl_doc *d, const char *path, size_t plen, shcl_size_unit unit, int decimal, int64_t def) { // NOLINT(bugprone-easily-swappable-parameters): the reference's order; the C++ veneer takes the flag as a bool
	shcl_read_i64 r = shcl_read_size(d, path, plen, unit, decimal); return r.status == SHCL_GOOD ? r.value : def;
}
/* Any value reads as a string: a raw block yields its content, an array its
   canonical bracket form (quoting and escapes intact), so the string re-parses
   to the same array, and `[80]` never reads as `80`. Escapes are applied. */
shcl_read_str shcl_read_string(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_str R; ShclStr p; p.p = path; p.n = plen; ShclValue *v; shcl_status st = value_at(d, p, &v);
	if (st != SHCL_GOOD) { R.value = s_empty(); R.status = st; return R; }
	if (v->kind == V_EMPTY) { R.value = s_empty(); R.status = SHCL_EMPTY; }
	else if (v->kind == V_RAW) { R.value = v->raw->content; R.status = SHCL_GOOD; }
	else if (v->kind == V_CELL) { R.value = v->els[0].text; R.status = SHCL_GOOD; }
	else { R.value = emit_array(&d->reads, v->els, v->nels); R.status = SHCL_GOOD; }
	return R;
}
shcl_read_str shcl_read_raw(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_str R; ShclStr p; p.p = path; p.n = plen; ShclValue *v; shcl_status st = value_at(d, p, &v);
	R.value = s_empty(); R.status = st;
	if (st != SHCL_GOOD) return R;
	switch (v->kind) {
	case V_RAW: R.value = v->raw->content; break;
	case V_EMPTY: R.status = SHCL_EMPTY; break;
	case V_CELL: case V_ARRAY: R.status = SHCL_BAD_TYPE; break;
	}
	return R;
}
shcl_read_str shcl_read_raw_info(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_str R; ShclStr p; p.p = path; p.n = plen; ShclValue *v; shcl_status st = value_at(d, p, &v);
	if (st != SHCL_GOOD) { R.value = s_empty(); R.status = st; return R; }
	/* An empty binding has no block, so no info string: `Empty`, the same as a `read_raw` on it. Only a value that is there and is not a block is a type mismatch. */
	if (v->kind == V_RAW) { R.value = v->raw->info; R.status = SHCL_GOOD; }
	else if (v->kind == V_EMPTY) { R.value = s_empty(); R.status = SHCL_EMPTY; }
	else { R.value = s_empty(); R.status = SHCL_BAD_TYPE; }
	return R;
}

static shcl_read_i64_arr read_int_array_in(shcl_doc *d, ShclArena *a, ShclStr p) {
	shcl_read_i64_arr R; ShclElement **els; shcl_status *sts; size_t n;
	shcl_status st = array_elements(d, a, p, &els, &sts, &n);
	if (st != SHCL_GOOD && st != SHCL_EMPTY) { R.values = NULL; R.n = 0; R.status = st; R.statuses = NULL; return R; }
	int64_t *out = (int64_t *)arena_alloc(a, (n ? n : 1) * sizeof(int64_t));
	for (size_t i = 0; i < n; i++) { int64_t v; if (els[i] && parse_int_text(&d->scratch, els[i], d->strictness, &v)) out[i] = v; else { out[i] = 0; if (els[i]) sts[i] = SHCL_BAD_TYPE; } }
	R.values = out; R.n = n; R.status = worst_slot(sts, n, st); R.statuses = sts; return R;
}
shcl_read_i64_arr shcl_read_int_array(shcl_doc *d, const char *path, size_t plen) {
	ShclStr p; p.p = path; p.n = plen;
	return read_int_array_in(d, &d->reads, p);
}
shcl_read_f64_arr shcl_read_float_array(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_f64_arr R; ShclStr p; p.p = path; p.n = plen; ShclElement **els; shcl_status *sts; size_t n;
	shcl_status st = array_elements(d, &d->reads, p, &els, &sts, &n);
	if (st != SHCL_GOOD && st != SHCL_EMPTY) { R.values = NULL; R.n = 0; R.status = st; R.statuses = NULL; return R; }
	double *out = (double *)arena_alloc(&d->reads, (n ? n : 1) * sizeof(double));
	for (size_t i = 0; i < n; i++) { double v; if (els[i] && parse_float_text(&d->scratch, els[i], d->strictness, &v)) out[i] = v; else { out[i] = 0; if (els[i]) sts[i] = SHCL_BAD_TYPE; } }
	R.values = out; R.n = n; R.status = worst_slot(sts, n, st); R.statuses = sts; return R;
}
shcl_read_bool_arr shcl_read_bool_array(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_bool_arr R; ShclStr p; p.p = path; p.n = plen; ShclElement **els; shcl_status *sts; size_t n;
	shcl_status st = array_elements(d, &d->reads, p, &els, &sts, &n);
	if (st != SHCL_GOOD && st != SHCL_EMPTY) { R.values = NULL; R.n = 0; R.status = st; R.statuses = NULL; return R; }
	int *out = (int *)arena_alloc(&d->reads, (n ? n : 1) * sizeof(int));
	for (size_t i = 0; i < n; i++) { int v; if (els[i] && parse_bool_text(&d->scratch, els[i]->text, d->strictness, &v)) out[i] = v; else { out[i] = 0; if (els[i]) sts[i] = SHCL_BAD_TYPE; } }
	R.values = out; R.n = n; R.status = worst_slot(sts, n, st); R.statuses = sts; return R;
}
shcl_read_dt_arr shcl_read_datetime_array(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_dt_arr R; ShclStr p; p.p = path; p.n = plen; ShclElement **els; shcl_status *sts; size_t n;
	shcl_status st = array_elements(d, &d->reads, p, &els, &sts, &n);
	if (st != SHCL_GOOD && st != SHCL_EMPTY) { R.values = NULL; R.n = 0; R.status = st; R.statuses = NULL; return R; }
	shcl_datetime *out = (shcl_datetime *)arena_alloc(&d->reads, (n ? n : 1) * sizeof(shcl_datetime));
	for (size_t i = 0; i < n; i++) {
		memset(&out[i], 0, sizeof out[i]); out[i].zone = SHCL_ZONE_NONE;
		if (els[i]) { if (!parse_datetime(&d->scratch, els[i]->text, &out[i])) { memset(&out[i], 0, sizeof out[i]); out[i].zone = SHCL_ZONE_NONE; sts[i] = SHCL_BAD_TYPE; } }
	}
	R.values = out; R.n = n; R.status = worst_slot(sts, n, st); R.statuses = sts; return R;
}
shcl_read_str_arr shcl_read_string_array(shcl_doc *d, const char *path, size_t plen) {
	shcl_read_str_arr R; ShclStr p; p.p = path; p.n = plen; ShclElement **els; shcl_status *sts; size_t n;
	shcl_status st = array_elements(d, &d->reads, p, &els, &sts, &n);
	if (st != SHCL_GOOD && st != SHCL_EMPTY) { R.values = NULL; R.n = 0; R.status = st; R.statuses = NULL; return R; }
	shcl_str *out = (shcl_str *)arena_alloc(&d->reads, (n ? n : 1) * sizeof(shcl_str));
	for (size_t i = 0; i < n; i++) out[i] = els[i] ? els[i]->text : s_empty();
	R.values = out; R.n = n; R.status = worst_slot(sts, n, st); R.statuses = sts; return R;
}

shcl_status shcl_read_string_to(shcl_doc *d, const char *path, size_t plen, char *buf, size_t cap, size_t *len) {
	ShclMark m = arena_mark(&d->reads);
	shcl_read_str r = shcl_read_string(d, path, plen);
	if (len) *len = r.value.n;
	if (buf && cap) {
		size_t k = r.value.n < cap - 1 ? r.value.n : cap - 1;
		if (k) memcpy(buf, r.value.p, k);
		buf[k] = '\0';
	}
	arena_release(&d->reads, m);
	return r.status;
}

/* The shared tail of the array forms: copy what fits, then give the read
   arena back to the mark taken before the read. */
static shcl_status read_copied(shcl_doc *d, ShclMark m, const void *vals, const shcl_status *sts, size_t count, shcl_status st, void *out, size_t size, shcl_status *slots, size_t cap, size_t *n) {
	size_t k = count < cap ? count : cap;
	if (k && out && vals) memcpy(out, vals, k * size);
	if (k && slots && sts) memcpy(slots, sts, k * sizeof *slots);
	if (n) *n = count;
	arena_release(&d->reads, m);
	return st;
}
shcl_status shcl_read_int_array_to(shcl_doc *d, const char *path, size_t plen, int64_t *out, shcl_status *slots, size_t cap, size_t *n) {
	ShclMark m = arena_mark(&d->reads); shcl_read_i64_arr r = shcl_read_int_array(d, path, plen);
	return read_copied(d, m, r.values, r.statuses, r.n, r.status, out, sizeof *out, slots, cap, n);
}
shcl_status shcl_read_float_array_to(shcl_doc *d, const char *path, size_t plen, double *out, shcl_status *slots, size_t cap, size_t *n) {
	ShclMark m = arena_mark(&d->reads); shcl_read_f64_arr r = shcl_read_float_array(d, path, plen);
	return read_copied(d, m, r.values, r.statuses, r.n, r.status, out, sizeof *out, slots, cap, n);
}
shcl_status shcl_read_bool_array_to(shcl_doc *d, const char *path, size_t plen, int *out, shcl_status *slots, size_t cap, size_t *n) {
	ShclMark m = arena_mark(&d->reads); shcl_read_bool_arr r = shcl_read_bool_array(d, path, plen);
	return read_copied(d, m, r.values, r.statuses, r.n, r.status, out, sizeof *out, slots, cap, n);
}
shcl_status shcl_read_datetime_array_to(shcl_doc *d, const char *path, size_t plen, shcl_datetime *out, shcl_status *slots, size_t cap, size_t *n) {
	ShclMark m = arena_mark(&d->reads); shcl_read_dt_arr r = shcl_read_datetime_array(d, path, plen);
	return read_copied(d, m, r.values, r.statuses, r.n, r.status, out, sizeof *out, slots, cap, n);
}
shcl_status shcl_read_string_array_to(shcl_doc *d, const char *path, size_t plen, shcl_str *out, shcl_status *slots, size_t cap, size_t *n) {
	ShclMark m = arena_mark(&d->reads); shcl_read_str_arr r = shcl_read_string_array(d, path, plen);
	return read_copied(d, m, r.values, r.statuses, r.n, r.status, out, sizeof *out, slots, cap, n);
}

// --- formatter (canonical output) -------------------------------------------

/* The quotes the writer picks: double, or single when the text has a `"` and
   no `'`. A backslash plays no part. */
static int picks_single(ShclStr t) { return t.n && memchr(t.p, '"', t.n) && !memchr(t.p, '\'', t.n); } // t.n first: an empty name from a caller can come with no buffer, and memchr on NULL is undefined at any length (2026112811591806)

/* A character the writer escapes: by its first name when the list has one,
   otherwise as a code point with at least four hex digits. */
static void sb_put_escape(ShclArena *a, ShclSB *s, ShclStr one) {
	sb_puts(a, s, escape_mark);
	for (size_t k = 0; k < sizeof escape_names / sizeof *escape_names; k++)
		if (escape_names[k].len == one.n && memcmp(escape_names[k].text, one.p, one.n) == 0) { sb_puts(a, s, escape_names[k].name); sb_puts(a, s, escape_mark); return; }
	uint32_t cp; utf8_decode(one.p, one.n, 0, &cp);
	char b[16]; int n = snprintf(b, sizeof b, "%s%04" PRIX32, code_prefixes[0], cp);
	if (n > 0) sb_put(a, s, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
	sb_puts(a, s, escape_mark);
}

/* The text in quote q, with every character a reader could not see or that
   would end the piece written as an escape: a line break, a carriage return
   or the pair of them, a tab, the other controls on the list by name, a
   hidden character by code point, a real escape mark, and q itself. */
static ShclStr quote_with(ShclArena *a, ShclStr t, char q) {
	ShclSB s = {0};
	sb_reserve(a, &s, t.n + 2);
	sb_putc(a, &s, q);
	for (size_t i = 0; i < t.n;) {
		if (t.p[i] == '\r' && i + 1 < t.n && t.p[i + 1] == '\n') {
			sb_puts(a, &s, escape_mark); sb_puts(a, &s, "CRLF"); sb_puts(a, &s, escape_mark);
			i += 2; continue;
		}
		uint32_t cp; size_t l = utf8_decode(t.p, t.n, i, &cp);
		if (cp == (unsigned char)q || cp == '\t' || cp == '\n' || cp == 0x25C9 || invisible_at(t, i, &cp)) sb_put_escape(a, &s, s_slice(t, i, i + l));
		else sb_put(a, &s, t.p + i, l);
		i += l;
	}
	sb_putc(a, &s, q);
	return sb_S(&s);
}

/* Quote a logical string so the tokenizer reads it back as the same string,
   in the quotes the writer picks. */
static ShclStr quote_text(ShclArena *a, ShclStr t) { return quote_with(a, t, picks_single(t) ? '\'' : '"'); }

/* Quoting for a value, list item or array element (value-syntax.md,
   Canonical output): bare only when the text has no whitespace, none of the
   characters that open, split or escape a piece, and needs no escape. The
   reader takes spaces and an inner colon or comma bare, as in `2:30PM` or
   `rw,noatime`, but the writer quotes them so nobody has to know that. */
static int needs_quotes(ShclStr t) {
	if (t.n == 0) return 1;
	for (size_t i = 0; i < t.n;) {
		uint32_t c; size_t l = utf8_decode(t.p, t.n, i, &c);
		if (white_space(c) || c == '#' || c == '"' || c == '\'' || c == '`' || c == ':' || c == ',' || c == '(' || c == ')'
		    || c == '[' || c == ']' || c == 0x25C9)
			return 1;
		if (invisible_at(t, i, &c)) return 1;
		i += l;
	}
	return fence_open(t).ok;
}

/* Whether text can be a backtick value: no backtick, which would end it, and
   nothing the writer would have to escape, since a backtick value has no
   escapes. */
static int backtick_holds(ShclStr t) {
	for (size_t i = 0; i < t.n;) {
		uint32_t c; size_t l = utf8_decode(t.p, t.n, i, &c);
		if (c == '`' || c == '\n' || c == '\r' || invisible_at(t, i, &c)) return 0;
		i += l;
	}
	return 1;
}

/* A value, list item or array element as written: bare when it can be, else
   in the author's quote kind when the text allows it, else the quotes the
   writer picks. Quotes are never dropped, a quoted number included, since
   quoting it is how a file says it is text. A backtick value stays in
   backticks whatever it holds. */
static ShclStr emit_element(ShclArena *a, const ShclElement *e) {
	ShclStr t = e->text;
	if (e->mark == MARK_BACKTICK && backtick_holds(t)) {
		ShclSB s = {0}; sb_reserve(a, &s, t.n + 2);
		sb_putc(a, &s, '`'); sb_putS(a, &s, t); sb_putc(a, &s, '`');
		return sb_S(&s);
	}
	if (e->mark == MARK_BARE && !needs_quotes(t)) return t;
	if (e->mark == MARK_SINGLE && !memchr(t.p, '\'', t.n)) return quote_with(a, t, '\'');
	if (e->mark == MARK_DOUBLE && !memchr(t.p, '"', t.n)) return quote_with(a, t, '"');
	return quote_text(a, t);
}

/* A value or `- ` item as written. The same as an array element, but a bare
   thousands number stays bare: there is no bracket for its comma to split,
   and in quotes Loose would read it as a number (spec.md). */
static ShclStr emit_scalar(ShclArena *a, const ShclElement *e) {
	if (!el_quoted(e) && thousands_number(a, e->text, NULL, NULL)) return e->text;
	return emit_element(a, e);
}

// An element no source wrote. It counts as quoted when canonical output will
// quote it, so shcl_quoted gives the same answer before a save as after one.
static ShclElement new_element(ShclStr text) {
	ShclElement e; e.text = text;
	e.mark = writer_mark(text);
	return e;
}

/* How the writer marks text it quotes itself: bare when it can be, else in
   the quotes it picks. */
static ShclElMark writer_mark(ShclStr t) {
	return !needs_quotes(t) ? MARK_BARE : picks_single(t) ? MARK_SINGLE : MARK_DOUBLE;
}

/* A value no source wrote, quoted the way emit_scalar writes it. */
static ShclElement new_scalar(ShclStr text) {
	if (!thousands_number(NULL, text, NULL, NULL)) return new_element(text);
	ShclElement e; e.text = text; e.mark = MARK_BARE;
	return e;
}

/* Emit a stored (escape-resolved) name in a spelling that reads back as the
   same name: bare when the spelling rule allows it, else quoted the way a
   value is, escapes and all. */
static ShclStr escape_name(ShclArena *a, ShclStr name) {
	if (name.n > 0 && ((name.p[0] >= 'a' && name.p[0] <= 'z') || (name.p[0] >= 'A' && name.p[0] <= 'Z'))) {
		size_t i = 0;
		while (i < name.n && is_bare_name_char((unsigned char)name.p[i])) i++;
		if (i == name.n) return name;
	}
	return quote_text(a, name);
}
static ShclStr emit_name(ShclArena *a, ShclStr name) { return escape_name(a, name); }
/* A field name for a diagnostic message: put the way the emitter would
   write it, so a name with a line break, a dot or a quote cannot pose as
   something it is not - a raw `a.b` reads exactly like `a` nesting `b`, and a
   raw line break splits one diagnostic across two. */
static ShclStr diag_name(ShclArena *a, ShclStr name) { return escape_name(a, name); }
/* One element of a value, written for a diagnostic message: the emitter's
   spelling inside `[]`, the only place a message puts one, so a value with a
   line break cannot split one diagnostic across two. A long one is cut like
   any value in a message, with its length after it. */
static ShclStr diag_element(ShclArena *a, const ShclElement *e) {
	size_t total = v_char_count(e->text);
	if (total <= SHCL_DIAG_TEXT_MAX) return emit_element(a, e);
	ShclStr head, tail; v_cut_ends(e->text, total, &head, &tail);
	ShclSB t = {0, 0, 0}; sb_putS(a, &t, head); sb_puts(a, &t, "..."); sb_putS(a, &t, tail);
	ShclElement cut = {sb_S(&t), e->mark};
	ShclSB o = {0, 0, 0}; sb_putS(a, &o, emit_element(a, &cut));
	sb_puts(a, &o, " ("); sb_put_u64(a, &o, total); sb_puts(a, &o, " chars)");
	return sb_S(&o);
}
/* A value for a diagnostic message. Only a scalar reaches this today, from
   the H001 hint; a raw block has no one-line form worth suggesting. */
static ShclStr diag_value(ShclArena *a, const ShclValue *v) {
	if (v->kind != V_CELL) return value_display(a, v);
	return diag_element(a, &v->els[0]);
}
/* The caller writes the first SHCL_DIAG_LIST_MAX values itself, then this
   closes the list: ", ..." when some were left out, close, and the count of
   the rest. */
static void diag_list_end(ShclArena *a, ShclSB *s, size_t total, const char *close) {
	if (total > SHCL_DIAG_LIST_MAX) sb_puts(a, s, ", ...");
	sb_puts(a, s, close);
	if (total > SHCL_DIAG_LIST_MAX) {
		char n[48];
		snprintf(n, sizeof n, " (and %zu more)", total - SHCL_DIAG_LIST_MAX);
		sb_puts(a, s, n);
	}
}

// --- The write side's one rule: what is written has to read back ------------
//
// A setter builds its text through the emitter and reads it back with the
// tokenizer before the document is touched. If the read does not give the
// value it was handed, the write is refused and nothing changes. No setter
// decides for itself what a quote, a `#`, a comma or a carriage return means:
// twelve review items were one setter's private rule disagreeing with the
// parser's. The typed setters keep their own render-and-parse-back on top,
// since a float or a datetime has to read back as that type and not merely as
// the same text. Every check builds in the arena it is handed - scratch at
// each call site, dead by the time the setter returns.

/* An array the way emit_line writes it: `[a, b]`, and `[]` for none. */
static ShclStr emit_array(ShclArena *a, const ShclElement *els, size_t n) {
	ShclSB out = {0, 0, 0};
	sb_putc(a, &out, '[');
	for (size_t i = 0; i < n; i++) { if (i) sb_puts(a, &out, ", "); sb_putS(a, &out, emit_element(a, &els[i])); }
	sb_putc(a, &out, ']');
	return sb_S(&out);
}
/* The value half of a binding line, the way emit_line writes it, or empty
   with 0 for a value with no one-line form. */
static int emit_value_text(ShclArena *a, const ShclValue *v, ShclStr *out) {
	if (v->kind == V_CELL) { *out = emit_scalar(a, &v->els[0]); return 1; }
	if (v->kind == V_ARRAY) { *out = emit_array(a, v->els, v->nels); return 1; }
	*out = s_empty(); return 0;
}

/* The opening fence line of a raw block: the fence run, then the info string
   behind a space when it would otherwise extend the run. */
static ShclStr emit_fence_line(ShclArena *a, const ShclRawVal *r) {
	ShclSB out = {0, 0, 0};
	for (size_t k = 0; k < r->fence_len; k++) sb_putc(a, &out, (char)r->fence_char);
	if (r->info.n > 0) {
		if ((unsigned char)r->info.p[0] == r->fence_char) sb_putc(a, &out, ' ');
		sb_putS(a, &out, r->info);
	}
	return sb_S(&out);
}

/* True when a piece reads as this exact text, without building it. */
static int piece_is(ShclArena *a, const ShclPiece *p, ShclStr text, ShclStr want) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclStr raw = s_slice(text, p->start, p->end);
	if (decodes(p->quote) && has_mark(raw)) { ShclStr out, why; return resolve_marks(a, raw, &out, &why) && s_eq(out, want); }
	return s_eq(raw, want);
}

/* Scan text as a line's value half, behind the colon a field line puts there.
   `a` holds the line the token spans index into, `tmp` the token
   bookkeeping. */
static ShclStr value_half(ShclArena *a, ShclArena *tmp, ShclStr text, ShclTokens *out) { // NOLINT(bugprone-easily-swappable-parameters): result arena first, then scratch
	char *m = (char *)arena_alloc(a, text.n + 1);
	m[0] = ':';
	if (text.n) memcpy(m + 1, text.p, text.n);
	ShclStr line; line.p = m; line.n = text.n + 1;
	tokenize_value(tmp, line, 1, SHCL_RULES_CURRENT, out);
	return line;
}

// Whole-buffer UTF-8 validation. The parser assumes well-formed input, so the
// file tier has to reject bad bytes the way the reference's read-to-string and
// python's decoding open do, and a setter refuses them, as Go's do, since the
// next load of the saved file would refuse the whole file.
static int shcl_utf8_valid(const char *p, size_t n) {
	size_t i = 0;
	while (i < n) {
		unsigned char c = (unsigned char)p[i];
		if (c < 0x80) { i++; continue; }
		size_t need; uint32_t cp; uint32_t lo;
		if ((c >> 5) == 0x6) { need = 1; cp = c & 0x1F; lo = 0x80; }
		else if ((c >> 4) == 0xE) { need = 2; cp = c & 0x0F; lo = 0x800; }
		else if ((c >> 3) == 0x1E) { need = 3; cp = c & 0x07; lo = 0x10000; }
		else return 0;
		if (i + need >= n) return 0;
		for (size_t k = 1; k <= need; k++) { unsigned char cc = (unsigned char)p[i + k]; if ((cc & 0xC0) != 0x80) return 0; cp = (cp << 6) | (cc & 0x3F); }
		if (cp < lo || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
		i += need + 1;
	}
	return 1;
}

/* True when a raw block's opening fence line, its info string with it, comes
   back off the page as itself. */
static int fence_reads_back(ShclArena *a, const ShclRawVal *r) {
	ShclStr line = emit_fence_line(a, r);
	if ((line.n && memchr(line.p, '\n', line.n)) || !shcl_utf8_valid(line.p, line.n)) return 0;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize_value(a, line, 0, SHCL_RULES_CURRENT, &tok);
	ShclFence f = fence_open(s_slice(line, tok.value_start, tok.value_end));
	return f.ok && f.ch == r->fence_char && f.len == r->fence_len && s_eq(f.info, r->info);
}

/* False when any text a value holds is not valid UTF-8, which is the first
   thing a refused value is asked, so a setter names the bytes rather than
   what they broke. */
static int value_is_utf8(const ShclValue *v) {
	for (size_t i = 0; i < v->nels; i++) if (!shcl_utf8_valid(v->els[i].text.p, v->els[i].text.n)) return 0;
	return v->kind != V_RAW || (shcl_utf8_valid(v->raw->info.p, v->raw->info.n) && shcl_utf8_valid(v->raw->content.p, v->raw->content.n));
}

/* True when a value comes back off the page as itself. */
static int value_reads_back(ShclArena *a, const ShclValue *v) {
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	if (v->kind == V_EMPTY) return 1;
	if (v->kind == V_CELL || v->kind == V_ARRAY) {
		ShclStr text; emit_value_text(a, v, &text);
		if ((text.n && memchr(text.p, '\n', text.n)) || !shcl_utf8_valid(text.p, text.n)) return 0;
		ShclStr line = value_half(a, a, text, &tok);
		ShclFault f;
		if (tok.has_comment || tok.has_array != (v->kind == V_ARRAY) || array_fault(a, &tok, &f) || value_fault(a, &tok, line, &f)) return 0;
		/* Compared against the pieces rather than against a rebuilt value: a
		   bulk write runs this per set, and the text is right there. */
		size_t k = 0;
		for (size_t i = 0; i < tok.nelem; i++) {
			const ShclPiece *p = &tok.elements[i];
			if (p->quote == SHCL_QUOTE_NONE && p->end == p->start) continue;
			if (k == v->nels || !piece_is(a, p, line, v->els[k].text)) return 0;
			k++;
		}
		return k == v->nels;
	}
	const ShclRawVal *r = v->raw;
	if (!fence_reads_back(a, r) || !shcl_utf8_valid(r->content.p, r->content.n)) return 0;
	/* A body line ending in a carriage return loses it to the load's line-end
	   trim, and one spelling the closing fence would end the block early. */
	size_t start = 0;
	for (size_t i = 0; i <= r->content.n; i++) if (i == r->content.n || r->content.p[i] == '\n') {
		ShclStr l = s_slice(r->content, start, i);
		if (l.n && l.p[l.n - 1] == '\r') return 0;
		if (is_fence_close(l, r->fence_char, r->fence_len)) return 0;
		start = i + 1;
	}
	return 1;
}

/* True when a field name comes back off a line as itself. */
static int name_reads_back(ShclArena *a, ShclStr name) {
	ShclStr text = escape_name(a, name);
	if ((text.n && memchr(text.p, '\n', text.n)) || !shcl_utf8_valid(text.p, text.n)) return 0;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(a, text, ':', 0, SHCL_RULES_CURRENT, &tok);
	return !tok.has_fault && tok.nseg == 1 && !tok.segments[0].has_selector
		&& piece_is(a, &tok.segments[0].name, text, name);
}

/* The comment line this text is written as, 0 when it has no spelling. A `#`
   is added when the text has none. The load trims every line's end, so
   the trimmed text is what gets written; text holding a line break is refused
   rather than cut down to its first line. */
static int comment_line(ShclArena *a, ShclStr text, ShclStr *out) {
	if ((text.n && memchr(text.p, '\n', text.n)) || !shcl_utf8_valid(text.p, text.n)) return 0;
	ShclStr t = trim_wsp_end(text), line;
	if (t.n && t.p[0] == '#') line = t;
	else if (t.n == 0) line = s_lit("#");
	else { ShclSB b = {0, 0, 0}; sb_puts(a, &b, "# "); sb_putS(a, &b, t); line = sb_S(&b); }
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize_value(a, line, 0, SHCL_RULES_CURRENT, &tok);
	if (!tok.has_comment || tok.comment != 0 || trim_wsp_end(line).n != line.n) return 0;
	*out = line;
	return 1;
}

/* Inline comment, canonically two spaces before the `#`. */
static void emit_trailing(ShclArena *a, ShclSB *out, ShclStr trailing) {
	if (trailing.n) { sb_puts(a, out, "  "); sb_putS(a, out, trailing); }
}
typedef struct { size_t node; ShclSite site; size_t i; size_t depth; } ShclFell;
DEFINE_VEC(ShclVecFell, ShclFell)
/* A kept line held open since the last binding line, by its indent. */
typedef struct { ShclStr indent, text; } ShclHeld;
DEFINE_VEC(ShclVecHeld, ShclHeld)

/* Canonical text on its way out, with a model of the level stack a reload of
   it will have at this point: the sentinel and one level per tab up to open,
   which the last binding line leaves, then what the lines refused since then
   pushed, and the indent of a kept misplaced line that the lines under it are
   kept with. All of it lives in scratch. */
typedef struct {
	ShclArena *a;
	ShclSB out;
	ptrdiff_t open;
	ShclVecStack tail;
	int has_hold; ShclStr hold;
	const char *tabs; size_t ntabs;
	/* settle_kept only: the lines written as comments, where they sit and at
	   what depth, and how many went out as written. Then the nodes the lines
	   since the last binding line came from, each with its place in its
	   parent's list, and those a kept line was modeled through, both as
	   pairs. */
	int record; ShclVecFell fell; size_t verbatim;
	ShclVecSize near; size_t flushed; ShclVecSize kept_near;
	/* Per binding depth, LV_ITEMS when that node has a `- ` item written,
	   LV_FIELDS when it has a field line under it, and LV_VALUED when it
	   has a value an item cannot join, for a kept line refused only for
	   where it sits, and in lv_at the node and its place in its parent's
	   list, as pairs. Then each kept line held open since the last binding
	   line, and whether a kept line was asked about the instances written
	   before it. */
	ShclVecSize lv, lv_at;
	ShclVecHeld lazies;
	int walked;
	/* shcl_to_text_keep_lines only: where the lines from each source line
	   start (offset, line; 0 for none), each raw body with the tabs its lines
	   are padded with (start, end, pad), and where each value is written on
	   its binding line (start, end), all flat. */
	int lines; ShclVecSize marks, bodies, spans;
	/* restamp_leads only: where each comment line starts, and its node, site
	   and place in that list, all flat. */
	int track; ShclVecSize sites;
} ShclEmit;

static void emit_init(ShclEmit *e, ShclArena *a, size_t cap, int record) { // NOLINT(bugprone-easily-swappable-parameters): a capacity, then the record flag
	memset(e, 0, sizeof *e);
	e->a = a; e->open = -1; e->record = record;
	e->out.cap = cap ? cap : 16;
	e->out.data = (char *)arena_alloc(a, e->out.cap);
}

/* n tabs, from a buffer that only ever gets a bigger successor, so a slice
   handed out earlier stays good. */
static ShclStr emit_tabs(ShclEmit *e, size_t n) {
	if (n > e->ntabs) {
		size_t nc = e->ntabs ? e->ntabs : 64;
		while (nc < n) nc *= 2;
		char *b = (char *)arena_alloc(e->a, nc);
		memset(b, '\t', nc);
		e->tabs = b; e->ntabs = nc;
	}
	ShclStr t; t.p = e->tabs; t.n = n;
	return t;
}

enum { LV_ITEMS = 1, LV_FIELDS = 2, LV_VALUED = 4 };

/* A binding line at this depth: the stack is its levels and nothing else. */
static void emit_bound(ShclEmit *e, size_t depth, size_t node, size_t pos) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	if (e->lv.len > depth) e->lv.len = depth;
	if (e->lv.len) e->lv.data[e->lv.len - 1] |= LV_FIELDS;
	ShclVecSize_push(e->a, &e->lv, 0);
	e->lv_at.len = 2 * depth;
	ShclVecSize_push(e->a, &e->lv_at, node);
	ShclVecSize_push(e->a, &e->lv_at, pos);
	e->lazies.len = 0;
	e->open = (ptrdiff_t)depth;
	e->tail.len = 0;
	e->has_hold = 0;
	e->near.len = 0;
	e->flushed = 0;
}

static void emit_mark(ShclEmit *e, size_t line) {
	if (!e->lines) return;
	ShclVecSize_push(e->a, &e->marks, e->out.len);
	ShclVecSize_push(e->a, &e->marks, line);
}

/* A value written from at to here, the space before it included. */
static void emit_span(ShclEmit *e, size_t at) {
	if (!e->lines) return;
	ShclVecSize_push(e->a, &e->spans, at);
	ShclVecSize_push(e->a, &e->spans, e->out.len);
}

static void emit_near(ShclEmit *e, size_t idx, size_t pos) {
	if (!e->record) return;
	ShclVecSize_push(e->a, &e->near, idx);
	ShclVecSize_push(e->a, &e->near, pos);
}

/* A line at this indent through the reload's resolve_parent(): the parent it
   finds, and the model as it leaves it, not yet taken. */
typedef struct { int found; size_t parent; ptrdiff_t open; const ShclStackEnt *tail; size_t ntail; } ShclTrial;
static ShclTrial emit_resolve(ShclEmit *e, ShclStr indent) {
	size_t levels = (size_t)(e->open + 2);
	ShclStackEnt *st = (ShclStackEnt *)arena_alloc(e->a, (levels + e->tail.len + 1) * sizeof(ShclStackEnt));
	st[0].indent = s_empty(); st[0].node = ROOT;
	for (size_t k = 0; k + 1 < levels; k++) { st[k + 1].indent = emit_tabs(e, k); st[k + 1].node = ROOT; }
	for (size_t k = 0; k < e->tail.len; k++) st[levels + k] = e->tail.data[k];
	size_t len = levels + e->tail.len;
	ShclLocated r = locate_in(st, len, indent);
	if (r.push) {
		if (r.held) len = r.to;
		st[len].indent = indent; st[len].node = UNOPENED; len++;
	} else {
		len = r.to;
	}
	ShclTrial t; t.found = r.found; t.parent = r.parent;
	if (len <= levels) { t.open = (ptrdiff_t)len - 2; t.tail = NULL; t.ntail = 0; }
	else { t.open = e->open; t.tail = st + levels; t.ntail = len - levels; }
	return t;
}

static void emit_take(ShclEmit *e, const ShclTrial *t) {
	e->open = t->open;
	e->tail.len = 0;
	for (size_t k = 0; k < t->ntail; k++) ShclVecStack_push(e->a, &e->tail, t->tail[k]);
}

/* Take a resolve, then the refusal's push: a refused line holds its own column
   unless it already sits there as a skipped line's. */
static void emit_refused(ShclEmit *e, ShclStr indent, const ShclTrial *t) {
	emit_take(e, t);
	if (!(e->tail.len && s_eq(e->tail.data[e->tail.len - 1].indent, indent) && e->tail.data[e->tail.len - 1].node == UNOPENED)) {
		ShclStackEnt se; se.indent = indent; se.node = DEAD; ShclVecStack_push(e->a, &e->tail, se);
	}
}

/* A line a reload binds, such as a list element: it resolves, then holds its
   column with a live node. */
static void emit_placed(ShclEmit *e, ShclStr indent) {
	ShclTrial t = emit_resolve(e, indent);
	emit_take(e, &t);
	ShclStackEnt se; se.indent = indent; se.node = ROOT; ShclVecStack_push(e->a, &e->tail, se);
	e->has_hold = 0;
}

/* True when a field's last leading line is one kept for its value alone,
   naming just this field, so that line is written in place of the bare
   `name:` line: a reload opens the field from it the same way. An empty block
   keeps its own line, since nothing would open the field. Only what a reload
   restores counts, so a document and its reload agree. */
static int heads_block(ShclArena *a, const ShclNode *node) {
	return node->children.len != 0 && opened_by_kept(a, node);
}

/* heads_block() but for the children: a field a reload would open only from
   the lines under it, so it goes with the last of them. */
static int opened_by_kept(ShclArena *a, const ShclNode *node) {
	if (!v_is_empty(&node->value) || node->blank_before || triv_trailing(node).n) return 0;
	ShclVecLead lead = triv_leading(node);
	if (lead.len == 0) return 0;
	const ShclLead *l = &lead.data[lead.len - 1];
	if (l->depth != 0 || (l->text.n && (l->text.p[0] == ' ' || l->text.p[0] == '\t')) || !opens_later(a, l->text)) return 0;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(a, l->text, ':', 0, SHCL_RULES_CURRENT, &tok);
	ShclPathScan scan = path_of(a, &tok, l->text);
	return scan.ok && scan.segs.len == 1 && scan.segs.data[0].sel.tag == SEL_NONE && s_eq(scan.segs.data[0].name, node->name);
}

/* A misplaced line's text as the comment it falls back to. */
static ShclStr commented(ShclArena *a, ShclStr text) {
	ShclSB b = {0};
	sb_puts(a, &b, "# "); sb_putS(a, &b, s_slice(text, leading_ws(text).n, text.n));
	return sb_S(&b);
}

/* A path in a note, kept to one line, the way schema_text shows one. */
// Infer: the builder's block is on a's list, which arena_free frees.
// @infer-ignore MEMORY_LEAK_C
static void put_note_text(ShclArena *a, ShclSB *b, ShclStr s) { v_put_shown(a, b, s, escape_mark); }

#if !defined(_WIN32) || defined(SHCL_NO_FILE_IO)
/* A struct tm's local time as text, and its offset from the UTC one for the
   same instant. */
static void clock_fields(const struct tm *local, const struct tm *utc, char when[32], int *offset) {
	int days = local->tm_yday - utc->tm_yday;
	if (local->tm_year != utc->tm_year) days = local->tm_year < utc->tm_year ? -1 : 1;
	*offset = (days * 24 + local->tm_hour - utc->tm_hour) * 60 + local->tm_min - utc->tm_min;
	snprintf(when, 32, "%04d-%02d-%02d %02d:%02d:%02d", (local->tm_year + 1900) % 10000, (local->tm_mon + 1) % 100,
		local->tm_mday % 100, local->tm_hour % 100, local->tm_min % 100, local->tm_sec % 100);
}
#endif

/* The local time as "YYYY-mm-DD HH:MM:SS", its offset from UTC in minutes,
   and the zone's short name, or "" when there is none. With the file tier. */
static void local_clock(char when[32], int *offset, char name[64]);
static void clock_now(char when[32], int *offset, char name[64]);

/* SHCL_TEST_CLOCK's "YYYY-mm-DD HH:MM:SS OFFSET_MINUTES [NAME]". */
static int test_clock(const char *spec, char when[32], int *offset, char name[64]) {
	char date[16], tod[16], off[16], zone[64];
	int n = spec ? sscanf(spec, "%15s %15s %15s %63s", date, tod, off, zone) : 0;
	if (n < 3) return 0;
	char rest[2];
	if (n == 4 && sscanf(spec, "%*s %*s %*s %*s %1s", rest) == 1) return 0;
	char *end;
	long v = strtol(off, &end, 10);
	if (*end || end == off || v != (long)(int)v) return 0;
	if (strlen(date) + 1 + strlen(tod) >= 32) return 0;
	snprintf(when, 32, "%s %s", date, tod);
	*offset = (int)v;
	snprintf(name, 64, "%s", n == 4 ? zone : "");
	return 1;
}

/* The zone's short name, such as PDT, or its offset when it has none:
   Windows gives only long names, and some zones a number such as `+03`. */
static void zone_label(int offset, const char *name, char out[64]) {
	int alpha = name[0] != 0;
	for (const char *c = name; *c; c++)
		if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z'))) alpha = 0;
	if (alpha) { snprintf(out, 64, "%s", name); return; }
	char sign = offset < 0 ? '-' : '+';
	long m = offset < 0 ? -(long)offset : (long)offset;
	snprintf(out, 64, "UTC%c%02ld:%02ld", sign, m / 60, m % 60);
}

/* Local time to the second, with the zone, for a setter's note on a line it
   commented out. SHCL_TEST_CLOCK stands in for the system clock and zone, so
   tests can pin the text. */
static void note_stamp(ShclArena *a, ShclSB *b) {
	char when[32], name[64], label[64];
	int offset = 0;
	clock_now(when, &offset, name);
	zone_label(offset, name, label);
	sb_puts(a, b, when); sb_putc(a, b, ' '); sb_puts(a, b, label);
}

/* The local time, its offset and zone name, or SHCL_TEST_CLOCK's. */
static void clock_now(char when[32], int *offset, char name[64]) {
	if (!test_clock(getenv("SHCL_TEST_CLOCK"), when, offset, name)) local_clock(when, offset, name);
}

/* Where the file name starts in a path: after the last separator, or on
   windows after a drive with no separator (C:cfg.shcl). A backslash is a
   separator only on windows. */
static size_t file_name_start(const char *file) {
	size_t start = 0;
	for (size_t i = 0; file[i]; i++) {
#ifdef _WIN32
		if (file[i] == '/' || file[i] == '\\') start = i + 1;
#else
		if (file[i] == '/') start = i + 1;
#endif
	}
#ifdef _WIN32
	unsigned char c = (unsigned char)file[0];
	if (start == 0 && (c | 0x20) >= 'a' && (c | 0x20) <= 'z' && file[1] == ':') start = 2;
#endif
	return start;
}

char *shcl_backup_file_name(const char *file, uint32_t format) {
	char when[32], name[64], stamp[32], tag[64];
	int offset = 0;
	clock_now(when, &offset, name);
	size_t k = 0;
	for (const char *c = when; *c && k + 1 < sizeof stamp; c++) {
		if (*c == '-' || *c == ':') continue;
		stamp[k++] = *c == ' ' ? '-' : *c;
	}
	stamp[k] = 0;
	int tn = snprintf(tag, sizeof tag, "_backup_%s_format-v%" PRIu32, stamp, format);
	if (tn < 0 || (size_t)tn >= sizeof tag) tn = 0;
	size_t n = strlen(file), start = file_name_start(file);
	const char *dot = strrchr(file + start, '.');
	size_t at = dot && dot > file + start ? (size_t)(dot - file) : n;
	char *out = (char *)malloc(n + (size_t)tn + 1);
	if (!out) { SHCL_OOM(); abort(); }
	memcpy(out, file, at);
	memcpy(out + at, tag, (size_t)tn);
	memcpy(out + at + (size_t)tn, file + at, n - at + 1);
	return out;
}

/* The code the load gave a kept line that names just `name`, at the level of
   the block it sits in, with its message in *msg; NULL for any other line. A
   field line refused for its value alone is one a reload would read as
   another `name` once fixed by hand. A line with a raw body could not be
   commented out as one line. */
static const char *kept_naming(ShclArena *a, const ShclLead *l, ShclStr name, ShclStr *msg) {
	char c = l->text.n ? l->text.p[0] : '\0';
	if (l->depth != 0 || !is_field_text(l->text) || c == ' ' || c == '\t' || (l->text.n && memchr(l->text.p, '\n', l->text.n))) return NULL;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(a, l->text, ':', 0, SHCL_RULES_CURRENT, &tok);
	ShclPathScan scan = path_of(a, &tok, l->text);
	if (!scan.ok || scan.segs.len != 1 || scan.segs.data[0].sel.tag != SEL_NONE || !s_eq(scan.segs.data[0].name, name)) return NULL;
	ShclFault f;
	if (!line_fault(a, &tok, l->text, &f) || !f.opens) return NULL;
	*msg = f.msg;
	return f.code;
}

/* A kept line a setter writes as a comment, with the note giving why and
   when. It is a plain comment from here on, as a reload reads it. */
static void note_lead(shcl_doc *d, ShclLead *l, ShclStr path, const char *code, ShclStr msg) {
	/* The reason, without the advice after it. */
	const char *semi = msg.n ? (const char *)memchr(msg.p, ';', msg.n) : NULL;
	ShclStr why = semi ? s_slice(msg, 0, (size_t)(semi - msg.p)) : msg;
	ShclSB b = {0};
	sb_putS(&d->arena, &b, commented(&d->scratch, l->text));
	sb_puts(&d->arena, &b, "  ## commented out by shcl when setting ");
	put_note_text(&d->arena, &b, path);
	sb_puts(&d->arena, &b, ", ");
	note_stamp(&d->arena, &b);
	sb_puts(&d->arena, &b, ": "); sb_puts(&d->arena, &b, code);
	sb_putc(&d->arena, &b, ' '); sb_putS(&d->arena, &b, why);
	l->text = sb_S(&b);
	l->line = 0;
	l->kept = 0;
}

/* How many lines after v->data[k] are written under it: each line deeper than
   it up to the next field line that is not, with the comments and misplaced
   lines among them, since neither ends the lines it holds open. */
static size_t run_under(const ShclVecLead *v, size_t k) {
	size_t depth = v->data[k].depth, last = k;
	for (size_t i = k + 1; i < v->len; i++) {
		char c = v->data[i].text.n ? v->data[i].text.p[0] : '\0';
		/* A misplaced line is at depth 0, whatever its own indent. */
		if (v->data[i].depth > depth) last = i;
		else if (c != '#' && c != ' ' && c != '\t') break;
	}
	return last - k;
}

static ShclVecLead *leads_mut(shcl_doc *d, ShclSite site, size_t owner) {
	if (site == SITE_ORPHANS) return &d->orphans;
	ShclTrivia *t = triv_mut(&d->arena, &NODE(d, owner));
	return site == SITE_LEADING ? &t->leading : site == SITE_INSIDE ? &t->inside : site == SITE_HEAD ? &t->head : &t->after;
}

typedef struct { ShclKeptAt at; const char *code; ShclStr msg; } ShclKeptName;
DEFINE_VEC(ShclVecKeptName, ShclKeptName)

static void kept_named_in(shcl_doc *d, ShclVecKeptName *out, ShclSite site, size_t owner, ShclVecLead leads, ShclStr name) {
	for (size_t k = 0; k < leads.len; k++) {
		ShclKeptName kn;
		kn.code = kept_naming(&d->scratch, &leads.data[k], name, &kn.msg);
		if (!kn.code) continue;
		kn.at.site = site; kn.at.owner = owner; kn.at.k = k;
		ShclVecKeptName_push(&d->scratch, out, kn);
	}
}

/* The kept lines naming just `name` in the block under parent, in the order
   they are written, each with the fault the load gave it. */
static void kept_named(shcl_doc *d, size_t parent, ShclStr name, ShclVecKeptName *out) {
	for (size_t i = 0; i < NODE(d, parent).children.len; i++) {
		size_t c = NODE(d, parent).children.data[i];
		kept_named_in(d, out, SITE_LEADING, c, triv_leading(&NODE(d, c)), name);
		kept_named_in(d, out, SITE_AFTER, c, triv_after(&NODE(d, c)), name);
	}
	kept_named_in(d, out, SITE_INSIDE, parent, triv_inside(&NODE(d, parent)), name);
	if (parent == ROOT) kept_named_in(d, out, SITE_ORPHANS, ROOT, d->orphans, name);
}

/* A setter writing a field writes every kept line of its name in the block as
   a comment with a note, the one heading the field included, so a hand fix of
   one later never gives Multiple (design.md, Kept lines under edits). Each is
   no longer owed. With anchor, the first one is where a new field goes, put
   in *first, and the kept lines under it go under that field. Any other with
   a kept line under it stays, since as a comment it would leave that line
   under the field above. */
static int comment_out_kept(shcl_doc *d, size_t parent, ShclStr name, ShclStr path, int anchor, ShclKeptAt *first) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	int found = 0;
	if (d->kept_owed == 0) return 0;
	ShclVecKeptName names; memset(&names, 0, sizeof names);
	kept_named(d, parent, name, &names);
	for (size_t i = 0; i < names.len; i++) {
		ShclKeptName *kn = &names.data[i];
		ShclVecLead *leads = leads_mut(d, kn->at.site, kn->at.owner);
		size_t k = kn->at.k, end = k + 1 + run_under(leads, k);
		int misplaced = 0, fields = 0;
		for (size_t j = k + 1; j < end; j++) {
			ShclStr t = leads->data[j].text;
			if (t.n && (t.p[0] == ' ' || t.p[0] == '\t')) misplaced = 1;
			else if (!(t.n && t.p[0] == '#')) fields = 1;
		}
		/* A misplaced line under it is filed by its own text, so it cannot
		   move with it either. */
		if (misplaced) continue;
		if (anchor && !found) { *first = kn->at; found = 1; }
		else if (fields) continue;
		note_lead(d, &leads->data[k], path, kn->code, kn->msg);
		if (d->kept_owed > 0) d->kept_owed--;
	}
	return found;
}

/* A new field right under the kept line at `at`, which a setter just wrote as
   a comment. The lines written under that line go under the field, where a
   reload files them. */
static size_t w_new_child_under(shcl_doc *d, size_t parent, ShclStr name, ShclStr name_src, ShclValue value, ShclKeptAt at) {
	if (stacks(&NODE(d, parent)) && unstack(d, &NODE(d, parent))) refile(d, parent);
	ShclArena *a = &d->arena;
	ShclVecLead *leads = leads_mut(d, at.site, at.owner);
	size_t k = at.k, end = k + 1 + run_under(leads, k);
	ShclVecLead leading, under, after, rest;
	memset(&leading, 0, sizeof leading); memset(&under, 0, sizeof under);
	memset(&after, 0, sizeof after); memset(&rest, 0, sizeof rest);
	for (size_t j = k + 1; j < end; j++) {
		ShclLead l = leads->data[j];
		if (l.depth > 0) l.depth--;
		ShclVecLead_push(a, &under, l);
	}
	restep(&under);
	for (size_t j = end; j < leads->len; j++) ShclVecLead_push(a, &rest, leads->data[j]);
	/* Above the field, what was written before the line. After a sibling, that
	   stays with the sibling and the settle below moves it. */
	if (at.site == SITE_AFTER) {
		ShclVecLead_push(a, &leading, leads->data[k]);
		leads->len = k;
		after = rest;
	} else {
		for (size_t j = 0; j <= k; j++) ShclVecLead_push(a, &leading, leads->data[j]);
		if (at.site == SITE_LEADING) restep(&rest);
		*leads = rest;
	}
	ShclVecSize *kids = &NODE(d, parent).children;
	size_t pos = kids->len;
	if (at.site == SITE_LEADING || at.site == SITE_AFTER)
		for (size_t j = 0; j < kids->len; j++)
			if (kids->data[j] == at.owner) { pos = at.site == SITE_AFTER ? j + 1 : j; break; }
	size_t idx = d->nodes.len;
	ShclNode n; memset(&n, 0, sizeof n);
	n.name = s_dup(a, name); n.name_src = spelled(a, name, name_src); n.value = value; n.parent = parent;
	nodes_push(d, n);
	ShclTrivia *t = triv_mut(a, &NODE(d, idx));
	t->leading = leading; t->after = after; t->inside = under;
	kids = &NODE(d, parent).children;
	ShclVecSize_push(a, kids, idx);
	memmove(kids->data + pos + 1, kids->data + pos, (kids->len - 1 - pos) * sizeof *kids->data);
	kids->data[pos] = idx;
	/* No other field of this name, so the index order holds. */
	if (d->index_built == 1) index_append(d, name_key(parent, name), idx);
	w_settle(d, parent, pos);
	return idx;
}

/* A setter creating a field writes the kept lines of its name in the block as
   comments, and with no other field of that name the new one goes right under
   the first of them (design.md, Kept lines under edits). */
static size_t w_set_child(shcl_doc *d, size_t parent, ShclStr name, ShclStr name_src, ShclValue value, ShclStr path) {
	ShclVecSize same = {0};
	children_named(d, &d->scratch, parent, name, &same);
	ShclKeptAt at;
	size_t owed = d->kept_owed;
	size_t node = comment_out_kept(d, parent, name, path, same.len == 0, &at) ? w_new_child_under(d, parent, name, name_src, value, at) : w_new_child(d, parent, name, name_src, value);
	refile_noted(d, parent, owed);
	return node;
}

/* A kept line a setter wrote as a comment is filed as the comment a reload
   reads it as, so a run a blank sets off from the field below is the line
   above's, not the field's (2026111623445822). */
static void refile_noted(shcl_doc *d, size_t parent, size_t owed) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	if (d->kept_owed != owed) settle_pairs(d, parent, 0);
}

/* A kept line, and the raw body and fence it took, if any, which go one level
   under it, as a field's block does. The body moves with its line. */
static void push_kept(ShclEmit *e, ShclStr text, size_t pad) {
	ShclArena *a = e->a;
	const char *nl = text.n ? (const char *)memchr(text.p, '\n', text.n) : NULL;
	if (!nl) { sb_putS(a, &e->out, text); sb_putc(a, &e->out, '\n'); return; }
	size_t cut = (size_t)(nl - text.p);
	sb_putS(a, &e->out, s_slice(text, 0, cut)); sb_putc(a, &e->out, '\n');
	ShclStr block = s_slice(text, cut + 1, text.n);
	size_t body = e->out.len;
	size_t fence = 0;
	for (size_t k = block.n; k > 0; k--) if (block.p[k - 1] == '\n') { fence = k; break; }
	if (fence) {
		size_t start = 0;
		for (size_t k = 0; k < fence; k++) if (block.p[k] == '\n') {
			ShclStr l = s_slice(block, start, k);
			if (l.n) sb_putS(a, &e->out, emit_tabs(e, pad + 1));
			sb_putS(a, &e->out, l); sb_putc(a, &e->out, '\n');
			start = k + 1;
		}
	}
	size_t end = e->out.len;
	sb_putS(a, &e->out, emit_tabs(e, pad + 1));
	sb_putS(a, &e->out, s_slice(block, fence, block.n)); sb_putc(a, &e->out, '\n');
	if (e->lines) {
		ShclVecSize_push(a, &e->bodies, body);
		ShclVecSize_push(a, &e->bodies, end);
		ShclVecSize_push(a, &e->bodies, pad + 1);
	}
}

/* The node a field under node binds in on a reload, as the parser's array_opens finds it: under a bracket array, the instance of its name with no value among the parent's first upto children (all of them for -1). */
static size_t written_opens(const shcl_doc *d, size_t node, size_t upto) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	const ShclNode *nd = &d->nodes.data[node];
	if (nd->value.kind != V_ARRAY || stacks(nd)) return node;
	ShclVecSize ch = d->nodes.data[nd->parent].children;
	size_t n = upto < ch.len ? upto : ch.len;
	for (size_t k = 0; k < n; k++)
		if (d->nodes.data[ch.data[k]].value.kind == V_EMPTY && s_eq(d->nodes.data[ch.data[k]].name, nd->name)) return ch.data[k];
	return node;
}

/* The child a reload's path step selects under cur among its first upto
   children (all of them for -1), as the parser's found_step does, or -1. */
static size_t written_step(const shcl_doc *d, size_t cur, size_t upto, const ShclSegment *seg) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclVecSize ch = d->nodes.data[cur].children;
	size_t n = upto < ch.len ? upto : ch.len;
	uint64_t nth = 0;
	for (size_t k = 0; k < n; k++) {
		size_t c = ch.data[k];
		const ShclNode *nd = &d->nodes.data[c];
		if (!s_eq(nd->name, seg->name)) continue;
		switch (seg->sel.tag) {
		case SEL_NONE: if (nd->value.kind == V_EMPTY) return c; break;
		case SEL_VALUE: if (nd->value.kind == V_CELL && s_eq(nd->value.els[0].text, seg->sel.value)) return c; break;
		case SEL_INDEX: if (nth == seg->sel.index) return c; nth++; break;
		default: break;
		}
	}
	return (size_t)-1;
}

/* True when a reload keeps a clean field line with an index in its path where
   the emit model stands, after its resolve found a live parent: an index
   selects none of the instances written before it (E003), or one reaches
   stacked items before the last segment (E001). Lines held open since the
   last binding line are walked first, as the reload opens them. */
static int index_refuses(const shcl_doc *d, ShclEmit *e, const ShclTrial *t, const ShclSegment *segs, size_t nsegs) {
	for (size_t k = 0; k < t->ntail; k++) if (t->tail[k].node != LAZY) return 0;
	size_t node = ROOT;
	if (t->open >= 0) {
		if ((size_t)t->open >= e->lv.len) return 0;
		node = e->lv_at.data[2 * (size_t)t->open];
	}
	/* Of the first node's children, only those written so far. */
	size_t below = (size_t)(t->open + 1);
	size_t upto = below < e->lv.len ? e->lv_at.data[2 * below + 1] + 1 : 0;
	if (t->open >= 0) {
		size_t at = written_opens(d, node, e->lv_at.data[2 * (size_t)t->open + 1] + 1);
		if (at != node) { node = at; upto = (size_t)-1; }
	}
	for (size_t k = 0; k < t->ntail; k++) {
		const ShclHeld *h = NULL;
		for (size_t j = e->lazies.len; j-- > 0 && !h;)
			if (s_eq(e->lazies.data[j].indent, t->tail[k].indent)) h = &e->lazies.data[j];
		if (!h) return 0;
		ShclTokens tok; memset(&tok, 0, sizeof tok);
		tokenize(e->a, h->text, ':', 0, SHCL_RULES_CURRENT, &tok);
		ShclPathScan scan = path_of(e->a, &tok, h->text);
		if (!scan.ok) return 0;
		for (size_t j = 0; j < scan.segs.len; j++) {
			node = written_step(d, node, upto, &scan.segs.data[j]);
			/* Opening it creates a field, with no instance under it. */
			if (node == (size_t)-1) return 1;
			node = written_opens(d, node, upto);
			upto = (size_t)-1;
		}
	}
	int through = 0;
	for (size_t i = 0; i + 1 < nsegs; i++) through |= segs[i].sel.tag == SEL_INDEX;
	for (size_t i = 0; i < nsegs; i++) {
		size_t c = written_step(d, node, upto, &segs[i]), among = upto;
		upto = (size_t)-1;
		if (c != (size_t)-1) {
			if (through && i + 1 < nsegs && stacks(&d->nodes.data[c])) return 1;
			node = written_opens(d, c, among);
			continue;
		}
		if (segs[i].sel.tag == SEL_INDEX) return 1;
		/* Created, so every index after it selects nothing. */
		for (size_t j = i + 1; j < nsegs; j++) if (segs[j].sel.tag == SEL_INDEX) return 1;
		return 0;
	}
	return 0;
}

/* Write a run of comments and kept lines, base levels deep. A misplaced line
   kept as written (its text has its own indent, a comment's never does)
   goes back as it was only where a reload keeps it again, which the model of
   the reload's stack answers the way the parser will: refused for its indent,
   or under the kept line before it. A merge or an edit can leave it where it
   would bind, and there it is written as a comment, which reads the same.
   node, site and first name the list and the index of its first line, for
   settle_kept. */
static void push_leads(shcl_doc *d, ShclEmit *e, const ShclLead *leads, size_t n, size_t base, size_t node, ShclSite site, size_t first) { // NOLINT(bugprone-easily-swappable-parameters): a count follows its array
	ShclArena *a = e->a;
	size_t last_comment = 0;
	for (size_t i = 0; i < n; i++) {
		const ShclLead *c = &leads[i];
		if (c->blank_before && e->out.len) sb_putc(a, &e->out, '\n');
		/* A kept line among list elements is part of the list's run. */
		if (site != SITE_AMONG) {
			emit_mark(e, c->line);
			if (e->track) { ShclVecSize_push(a, &e->sites, e->out.len); ShclVecSize_push(a, &e->sites, node); ShclVecSize_push(a, &e->sites, (size_t)site); ShclVecSize_push(a, &e->sites, first + i); }
		}
		if (c->text.n && (c->text.p[0] == ' ' || c->text.p[0] == '\t')) {
			ShclStr indent = leading_ws(c->text);
			ShclTrial t = emit_resolve(e, indent);
			int under = e->has_hold && indent.n > e->hold.n && memcmp(indent.p, e->hold.p, e->hold.n) == 0;
			int keep = !t.found ? memchr(indent.p, ' ', indent.n) != NULL : t.parent == DEAD ? under : 0;
			if (keep) {
				if (!t.found) { e->has_hold = 1; e->hold = indent; }
				emit_refused(e, indent, &t);
				e->verbatim++;
				if (e->record) {
					for (size_t k = e->flushed; k < e->near.len; k++) ShclVecSize_push(a, &e->kept_near, e->near.data[k]);
					e->flushed = e->near.len;
				}
				sb_putS(a, &e->out, c->text); sb_putc(a, &e->out, '\n');
			} else {
				/* Level with the comment or kept field line before it, so the
				   run's nesting reads back the same. */
				if (e->record) { ShclFell f; f.node = node; f.site = site; f.i = first + i; f.depth = last_comment; ShclVecFell_push(a, &e->fell, f); }
				sb_putS(a, &e->out, emit_tabs(e, base + last_comment));
				sb_puts(a, &e->out, "# "); sb_putS(a, &e->out, s_slice(c->text, indent.n, c->text.n)); sb_putc(a, &e->out, '\n');
			}
			continue;
		}
		size_t pad = base + c->depth;
		size_t before = last_comment;
		last_comment = c->depth;
		if (!(c->text.n && c->text.p[0] == '#')) {
			/* A kept malformed line resolves and holds its column on a reload,
			   open for the lines under it when only its value was wrong. */
			ShclStr ind = emit_tabs(e, pad);
			ShclTrial t = emit_resolve(e, ind);
			/* One kept only for where it sat reloads kept only as E001 under a
			   list with an item written, or under lines held open on one, and
			   an item only as E008 under a field with a field line written,
			   E011 under one with a value, or E007 at the root. Anywhere else
			   it would bind: a comment then. */
			ShclPathScan segs = indexed_path(a, c->text);
			int kind = kept_for_place(a, c->text);
			if (!kind && segs.ok) kind = 1;
			if (kind) {
				int stays = kind == 2 && t.found && t.parent == ROOT && t.open == -1 && !t.ntail;
				if (pad > 0 && !t.ntail && t.open == (ptrdiff_t)pad - 1 && pad - 1 < e->lv.len && t.found && t.parent != DEAD && t.parent != UNOPENED)
					stays = (e->lv.data[pad - 1] & (kind == 1 ? LV_ITEMS : (LV_FIELDS | LV_VALUED))) != 0;
				if (t.found && t.parent == LAZY && t.open >= 0 && (size_t)t.open < e->lv.len && (e->lv.data[t.open] & LV_ITEMS)) {
					int held = 1;
					for (size_t k = 0; k < t.ntail; k++) held = held && t.tail[k].node == LAZY;
					stays = stays || held;
				}
				/* One with an index in its path is kept too where the index
				   selects none of the instances written before it (E003), or
				   reaches stacked items through one (E001). */
				if (segs.ok && !stays && t.found && t.parent != DEAD && t.parent != UNOPENED) {
					stays = index_refuses(d, e, &t, segs.segs.data, segs.segs.len);
					e->walked |= stays;
				}
				if (!stays && !memchr(c->text.p, '\n', c->text.n)) {
					/* A comment nests at most one level past the line before it,
					   or a reload reads it shallower. */
					size_t depth = c->depth < before + 1 ? c->depth : before + 1;
					last_comment = depth;
					if (e->record) { ShclFell f; f.node = node; f.site = site; f.i = first + i; f.depth = depth; ShclVecFell_push(a, &e->fell, f); }
					sb_putS(a, &e->out, emit_tabs(e, base + depth));
					sb_putS(a, &e->out, commented(a, c->text)); sb_putc(a, &e->out, '\n');
					continue;
				}
				e->verbatim++;
				if (e->record) {
					for (size_t k = e->flushed; k < e->near.len; k++) ShclVecSize_push(a, &e->kept_near, e->near.data[k]);
					e->flushed = e->near.len;
				}
			}
			e->has_hold = 0;
			if (t.found && t.parent != DEAD && opens_later(a, c->text)) {
				emit_take(e, &t);
				ShclHeld h; h.indent = ind; h.text = c->text; ShclVecHeld_push(a, &e->lazies, h);
				ShclStackEnt se; se.indent = ind; se.node = LAZY; ShclVecStack_push(a, &e->tail, se);
			}
			else emit_refused(e, ind, &t);
		}
		sb_putS(a, &e->out, emit_tabs(e, pad));
		push_kept(e, c->text, pad);
	}
}

/* One step of the emit walk: a node's line, then its children, or with post
   set, what the node writes after its children. */
typedef struct { size_t idx, pos, depth; int would_merge, post; } ShclEmitStep;
DEFINE_VEC(ShclVecEmitStep, ShclEmitStep)

// Queue a sibling run, last first so the first pops first. The parent walk
// already knows whether an earlier same-name sibling is empty (the raw
// same-line-fence hazard), so one seen-empties set here replaces a per-child
// rescan of the whole run.
static void emit_children(shcl_doc *d, const ShclVecSize *kids, size_t depth, ShclEmit *e, ShclVecEmitStep *todo) {
	ShclCMap empties; memset(&empties, 0, sizeof empties);
	size_t first = todo->len;
	for (size_t i = 0; i < kids->len; i++) {
		size_t c = kids->data[i];
		ShclNode *n = &NODE(d, c);
		uint64_t h = cmap_hash(n->name, s_empty());
		int seen = 0; /* entries name the empty sibling, so a hit verifies */
		for (ShclCMapEnt *en = cmap_first(&empties, h); en; en = cmap_next(en, h))
			if (s_eq(NODE(d, en->val).name, n->name)) { seen = 1; break; }
		int wm = n->value.kind == V_RAW && seen;
		if (v_is_empty(&n->value) && !seen)
			cmap_put(&d->scratch, &empties, h, c);
		ShclEmitStep s; s.idx = c; s.pos = i; s.depth = depth; s.would_merge = wm; s.post = 0;
		ShclVecEmitStep_push(e->a, todo, s);
	}
	for (size_t lo = first, hi = todo->len; lo + 1 < hi; lo++, hi--) {
		ShclEmitStep t = todo->data[lo]; todo->data[lo] = todo->data[hi - 1]; todo->data[hi - 1] = t;
	}
}

static void emit_line(shcl_doc *d, size_t idx, size_t pos, size_t depth, int would_merge, ShclEmit *e);
/* The reference recurses once per level here. This walks its own stack in
   the same order, since at the nesting cap the recursion wanted about 190 KB
   of stack, more than a small thread has. */
static void emit_tree(shcl_doc *d, ShclEmit *e) {
	ShclVecEmitStep todo; memset(&todo, 0, sizeof todo);
	ShclVecSize rc = NODE(d, ROOT).children;
	emit_children(d, &rc, 0, e, &todo);
	while (todo.len) {
		ShclEmitStep s = todo.data[--todo.len];
		if (s.post) {
			emit_near(e, s.idx, s.pos);
			/* Comments this block owns with no child to take them, one deeper. */
			ShclVecLead ins = triv_inside(&NODE(d, s.idx));
			push_leads(d, e, ins.data, ins.len, s.depth + 1, s.idx, SITE_INSIDE, 0);
			/* Comments that hung on this block after its last child. */
			ShclVecLead aft = triv_after(&NODE(d, s.idx));
			push_leads(d, e, aft.data, aft.len, s.depth, s.idx, SITE_AFTER, 0);
			continue;
		}
		emit_line(d, s.idx, s.pos, s.depth, s.would_merge, e);
		/* The comments that open this block, above its first child. */
		ShclVecLead hd = triv_head(&NODE(d, s.idx));
		push_leads(d, e, hd.data, hd.len, s.depth + 1, s.idx, SITE_HEAD, 0);
		/* Under the children, so it pops after them. */
		s.post = 1;
		ShclVecEmitStep_push(e->a, &todo, s);
		ShclVecSize ch = NODE(d, s.idx).children;
		emit_children(d, &ch, s.depth + 1, e, &todo);
	}
}

static void emit_line(shcl_doc *d, size_t idx, size_t pos, size_t depth, int would_merge, ShclEmit *e) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	/* The whole emit - the output buffer and the quoted/escaped spellings both -
	   is built in scratch; shcl_to_canonical copies the finished bytes into the
	   document arena once. Building it there instead retained several times the
	   output on every save, in an arena that cannot give it back. */
	ShclArena *a = &d->scratch;
	ShclSB *out = &e->out;
	ShclNode *node = &NODE(d, idx);
	ShclValue *v = &node->value;
	ShclVecLead lead = triv_leading(node);
	ShclStr trailing = triv_trailing(node);
	/* Same-line fence spelling can't have an inline comment (an unbalanced
	   quote in the info-string could hide the `#` on reparse), so its trailing
	   comment joins the leading lines instead; the flag comes from the
	   parent's walk. Each blank rides its own comment (or the binding line),
	   never as the first output line. */
	emit_near(e, idx, pos);
	push_leads(d, e, lead.data, lead.len, depth, idx, SITE_LEADING, 0);
	/* The kept line just written opens this block on a reload. */
	if (heads_block(a, node)) {
		emit_bound(e, depth, idx, pos);
		emit_near(e, idx, pos);
		return;
	}
	if (node->blank_before && out->len) sb_putc(a, out, '\n');
	emit_mark(e, node->line);
	if (would_merge && trailing.n) {
		for (size_t z = 0; z < depth; z++) sb_putc(a, out, '\t');
		sb_putS(a, out, trailing); sb_putc(a, out, '\n');
	}
	for (size_t k = 0; k < depth; k++) sb_putc(a, out, '\t');
	sb_putS(a, out, emit_name(a, node->name));
	sb_putc(a, out, ':');
	emit_bound(e, depth, idx, pos);
	emit_near(e, idx, pos);
	if (depth < e->lv.len && v->kind != V_EMPTY && !stacks(node)) e->lv.data[depth] |= LV_VALUED;
	if (v->kind == V_EMPTY) { emit_span(e, out->len); emit_trailing(a, out, trailing); sb_putc(a, out, '\n'); }
	else if (v->kind == V_ARRAY && stacks(node)) {
		/* Stacked, with the kept lines where they sat. */
		emit_trailing(a, out, trailing);
		sb_putc(a, out, '\n');
		ShclVecAmong am = triv_among(node);
		ShclVecNote notes = triv_notes(node);
		size_t next = 0, noted = 0;
		for (size_t i = 0; i < v->nels; i++) {
			size_t from = next;
			while (next < am.len && am.data[next].before <= i) next++;
			for (size_t j = from; j < next; j++) push_leads(d, e, &am.data[j].lead, 1, depth + 1, idx, SITE_AMONG, j);
			ShclStr column = emit_tabs(e, depth + 1);
			sb_putS(a, out, column);
			sb_puts(a, out, "- ");
			sb_putS(a, out, emit_scalar(a, &v->els[i]));
			for (; noted < notes.len && notes.data[noted].at == i; noted++) emit_trailing(a, out, notes.data[noted].text);
			sb_putc(a, out, '\n');
			emit_placed(e, column);
			if (depth < e->lv.len) e->lv.data[depth] |= LV_ITEMS;
		}
		for (size_t j = next; j < am.len; j++) push_leads(d, e, &am.data[j].lead, 1, depth + 1, idx, SITE_AMONG, j);
	}
	else if (v->kind == V_CELL || v->kind == V_ARRAY) {
		size_t at = out->len;
		sb_putc(a, out, ' ');
		ShclStr text; emit_value_text(a, v, &text);
		sb_putS(a, out, text);
		emit_span(e, at);
		emit_trailing(a, out, trailing);
		sb_putc(a, out, '\n');
	} else {
		const ShclRawVal *r = v->raw;
		if (would_merge) sb_putc(a, out, ' ');
		else { emit_trailing(a, out, trailing); sb_putc(a, out, '\n'); }
		if (!would_merge) for (size_t k = 0; k < depth + 1; k++) sb_putc(a, out, '\t');
		sb_putS(a, out, emit_fence_line(a, r));
		sb_putc(a, out, '\n');
		size_t body = out->len;
		if (r->content.n > 0) {
			size_t start = 0;
			for (size_t i = 0; i <= r->content.n; i++) if (i == r->content.n || r->content.p[i] == '\n') {
				ShclStr l = s_slice(r->content, start, i);
				if (l.n > 0) for (size_t z = 0; z < depth + 1; z++) sb_putc(a, out, '\t');
				sb_putS(a, out, l); sb_putc(a, out, '\n');
				start = i + 1;
			}
		}
		size_t end = out->len;
		for (size_t k = 0; k < depth + 1; k++) sb_putc(a, out, '\t');
		for (size_t k = 0; k < r->fence_len; k++) sb_putc(a, out, (char)r->fence_char);
		sb_putc(a, out, '\n');
		if (e->lines) {
			ShclVecSize_push(e->a, &e->bodies, body);
			ShclVecSize_push(e->a, &e->bodies, end);
			ShclVecSize_push(e->a, &e->bodies, depth + 1);
		}
	}
}

static void emit_all(shcl_doc *d, ShclEmit *e) {
	/* The top of the file, set off from the first field. */
	ShclVecLead top = triv_head(&NODE(d, ROOT));
	push_leads(d, e, top.data, top.len, 0, ROOT, SITE_HEAD, 0);
	emit_tree(d, e);
	/* Comments that never found a following line re-emit at the end. */
	emit_near(e, ROOT, 0);
	push_leads(d, e, d->orphans.data, d->orphans.len, 0, ROOT, SITE_ORPHANS, 0);
}

/* The canonical text, built in scratch (valid until the next resolve). Emit's
   own temporaries go there too, so a program that saves periodically does not
   grow by several times the output on every save. */
static ShclStr emit_canonical(shcl_doc *d) {
	arena_reset(&d->scratch);
	/* Pre-sized by node count, so the builder does not double its way up. */
	ShclEmit e; emit_init(&e, &d->scratch, d->nodes.len * 24, 0);
	emit_all(d, &e);
	return sb_S(&e.out);
}

/* stamped_in() on text a save of d writes, its result in d's scratch: the
   text itself when it already names a format it keeps, or has nowhere to put
   a stamp. Its own arenas are freed before it returns. */
static ShclStr stamped(shcl_doc *d, ShclStr text, const char *eol) {
	SHCL_VOLATILE_OWNER_BEGIN
	ShclMigrateOwn *volatile own = (ShclMigrateOwn *)calloc(1, sizeof *own);
	if (!own) { SHCL_OOM(); abort(); }
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		ShclMigrateOwn *bad = own;
		arena_free(&bad->a); arena_free(&bad->sc); free(bad);
		SHCL_OOM();
		abort();
	}
	arena_guard(&own->a, &panic); arena_guard(&own->sc, &panic);
	ShclStr out;
	int changed = stamped_in(&own->a, &own->sc, text, eol, &out) && (out.p != text.p || out.n != text.n);
	ShclStr r = changed ? s_dup(&d->scratch, out) : text;
	ShclMigrateOwn *done = own;
	arena_free(&done->a); arena_free(&done->sc); free(done);
	return r;
}

/* The canonical text a save writes: its stamp names this format, as every
   save's does. A document naming a newer format keeps its stamp. In d's
   scratch, as emit_canonical's is. */
static ShclStr canonical_stamped(shcl_doc *d) {
	arena_reset(&d->scratch);
	ShclEmit e; emit_init(&e, &d->scratch, d->nodes.len * 24 + sizeof SHCL_STAMP_LINE + 2, 0);
	emit_all(d, &e);
	ShclStr t = sb_S(&e.out);
	/* With no Format or stamp line to read, the stamp goes on the end in the
	   same buffer, so a save or a released read loop allocates nothing more
	   (mem_bounds). The canonical form closes every raw block, so the added
	   line reads as the stamp. */
	if (!s_has(t, s_lit(SHCL_FORMAT_WORD)) && !s_has(t, s_lit(SHCL_STAMP_WORD))) {
		const char *eol = majority_eol(t);
		if (t.n && t.p[t.n - 1] != '\n') sb_puts(&d->scratch, &e.out, eol);
		sb_puts(&d->scratch, &e.out, SHCL_STAMP_LINE);
		sb_puts(&d->scratch, &e.out, eol);
		return sb_S(&e.out);
	}
	return stamped(d, t, majority_eol(t));
}

/* The line a save writes for a Format line or stamp t, when that is another
   line, else NULL. */
static const char *restamped_lead(ShclStr t) {
	const char *line = s_starts(t, SHCL_FORMAT_LINE_HEAD) ? SHCL_FORMAT_LINE : s_starts(t, SHCL_STAMP_HEAD) ? SHCL_STAMP_LINE : NULL;
	return line && !s_eq(t, s_lit(line)) ? line : NULL;
}

/* The Format line or stamp the save rewrites to name this format, set to name
   it in the document too, so banner on judges the line the save writes, as it
   does on a reload of that save. A beta1 block at the end that the save makes
   current is current here too. The emit says which lead the line came from. */
static void restamp_leads(shcl_doc *d) {
	arena_reset(&d->scratch);
	ShclEmit e; emit_init(&e, &d->scratch, d->nodes.len * 24, 0);
	e.track = 1;
	emit_all(d, &e);
	ShclStr text = sb_S(&e.out);
	ShclStamp found = stamp_of(text.p, text.n);
	if (found.status != SHCL_GOOD || names_newer(found) || names_this(found)) return;
	size_t start = 0;
	for (size_t at = 1; at < found.line; start++) at += text.p[start] == '\n';
	for (size_t k = 0; k < e.sites.len; k += 4) {
		const size_t *site = &e.sites.data[k];
		if (site[0] != start) continue;
		ShclLead *l = &leads_mut(d, (ShclSite)site[2], site[1])->data[site[3]];
		const char *line = restamped_lead(l->text);
		if (line) { l->text = s_lit(line); l->line = 0; }
		return;
	}
}

/* One pass of settle_kept: returns whether a line moved out of a list. */
static int settle_kept_once(shcl_doc *d) {
	arena_reset(&d->scratch);
	ShclEmit e; emit_init(&e, &d->scratch, 0, 1);
	emit_all(d, &e);
	d->kept = e.verbatim > 0;
	d->walked = e.walked;
	if (e.kept_near.len > d->kept_near_cap) {
		size_t *grown = (size_t *)realloc(d->kept_near, e.kept_near.len * sizeof(size_t));
		// Infer: the emit's blocks stay on d->scratch, which shcl_free frees.
		// @infer-ignore MEMORY_LEAK_C
		if (!grown) arena_panic(d->panic);
		d->kept_near = grown; d->kept_near_cap = e.kept_near.len;
	}
	if (e.kept_near.len) memcpy(d->kept_near, e.kept_near.data, e.kept_near.len * sizeof(size_t));
	d->kept_near_len = e.kept_near.len;
	ShclArena *a = &d->arena;
	size_t among = 0;
	for (size_t k = 0; k < e.fell.len; k++) {
		const ShclFell *f = &e.fell.data[k];
		ShclVecLead *list;
		if (f->site == SITE_AMONG) { among++; continue; }
		if (f->site == SITE_ORPHANS) list = &d->orphans;
		else {
			ShclTrivia *t = triv_mut(a, &NODE(d, f->node));
			list = f->site == SITE_LEADING ? &t->leading : f->site == SITE_INSIDE ? &t->inside : f->site == SITE_HEAD ? &t->head : &t->after;
		}
		ShclLead *l = &list->data[f->i];
		l->text = commented(a, l->text);
		l->depth = f->depth;
		l->kept = 1;
	}
	if (e.fell.len > among) refile_all(d);
	/* Out of each list, then onto the end of the leading lines in order. */
	ShclPlaces pl = {0};
	ShclVecSize fell = {0};
	for (size_t k = 0; k < e.fell.len; k++) if (e.fell.data[k].site == SITE_AMONG) ShclVecSize_push(&d->scratch, &fell, k);
	for (size_t end = fell.len, from; end > 0; end = from) {
		const ShclFell *f = &e.fell.data[fell.data[end - 1]];
		from = end - 1;
		while (from > 0 && e.fell.data[fell.data[from - 1]].node == f->node) from--;
		ShclTrivia *t = triv_mut(a, &NODE(d, f->node));
		ShclVecLead lines = {0};
		size_t stay = 0;
		for (size_t i = 0, out = from; i < t->among.len; i++) {
			if (out < end && e.fell.data[fell.data[out]].i == i) { ShclVecLead_push(&d->scratch, &lines, t->among.data[i].lead); out++; }
			else t->among.data[stay++] = t->among.data[i];
		}
		t->among.len = stay;
		size_t depth = 0;
		for (size_t q = t->leading.len; q-- > 0;) if (!s_starts(t->leading.data[q].text, " ") && !s_starts(t->leading.data[q].text, "\t")) { depth = t->leading.data[q].depth; break; }
		for (size_t q = 0; q < lines.len; q++) {
			ShclLead *l = &lines.data[q];
			l->text = commented(a, l->text);
			l->depth = depth;
			l->line = 0;
			l->kept = 1;
		}
		/* Right above the line, with its blank above them, as a reload files
		   them. */
		adopt(d, (ShclHeir){.kind = HEIR_TAKES, .node = f->node}, &lines, 0);
		refile_by(d, f->node, &pl);
	}
	/* A line moved above the first list in the file is now the first thing
	   written, so its blank goes the way the load's did. */
	if (among) settle_first_blank(d);
	return among > 0;
	// Infer: the emit's blocks stay on d->scratch, which shcl_free frees.
	// @infer-ignore MEMORY_LEAK_C
}

/* Make a misplaced line kept as written into the comment the emitter writes it
   as, wherever it would now bind as written, so the document is the one its
   saved text reloads as and the next edit comes out the same either way. One among
   a list's elements goes above the list, as a reload files a comment there.
   A line moved out of a list can leave it written inline, which changes what
   the lines after it sit under, so it goes again until nothing moves. Runs
   after a load and after each edit, and only while the document holds such a
   line. */
static uint64_t lead_sum(uint64_t h, const ShclLead *l) {
	h = fnv_dec(h, l->depth);
	h = fnv_dec(h, l->text.n);
	return fnv_str(h, l->text);
}

/* Everything the emit model reads from the nodes in kept_near: each one still
   at its place in its parent's list, its child count, its value's form and its
   comment lines. A kept line's parent chain needs no entry, since a binding
   line resets the model to its own depth. */
static uint64_t near_sum(const shcl_doc *d) {
	uint64_t h = 1469598103934665603ull;
	for (size_t k = 0; k + 1 < d->kept_near_len; k += 2) {
		size_t n = d->kept_near[k], pos = d->kept_near[k + 1];
		const ShclNode *nd = &NODE(d, n);
		h = fnv_dec(h, n);
		h = fnv_dec(h, nd->children.len);
		if (n == ROOT) {
			ShclVecLead top = triv_head(nd);
			const ShclVecLead *ends[2] = { &d->orphans, &top };
			for (size_t j = 0; j < 2; j++) {
				h = fnv_dec(h, ends[j]->len);
				for (size_t i = 0; i < ends[j]->len; i++) h = lead_sum(h, &ends[j]->data[i]);
			}
			continue;
		}
		int linked = nd->parent < d->nodes.len && pos < NODE(d, nd->parent).children.len && NODE(d, nd->parent).children.data[pos] == n;
		h = fnv_byte(h, (unsigned char)linked);
		h = fnv_byte(h, (unsigned char)stacks(nd));
		h = fnv_byte(h, (unsigned char)nd->value.kind);
		if (nd->value.kind == V_ARRAY) h = fnv_dec(h, nd->value.nels);
		if (!nd->trivia) { h = fnv_byte(h, 0u); continue; }
		const ShclVecLead *lists[4] = { &nd->trivia->leading, &nd->trivia->inside, &nd->trivia->after, &nd->trivia->head };
		for (size_t j = 0; j < 4; j++) {
			h = fnv_dec(h, lists[j]->len);
			for (size_t i = 0; i < lists[j]->len; i++) h = lead_sum(h, &lists[j]->data[i]);
		}
		h = fnv_dec(h, nd->trivia->among.len);
		for (size_t i = 0; i < nd->trivia->among.len; i++) {
			h = fnv_dec(h, nd->trivia->among.data[i].before);
			h = lead_sum(h, &nd->trivia->among.data[i].lead);
		}
	}
	return h;
}

/* A field line kept only for the lines under it: a whole array, and nothing
   else wrong with it (E028). */
static int array_kept(ShclArena *t, ShclStr text) {
	if (!is_field(text) || !is_field_text(text)) return 0;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(t, text, ':', 0, SHCL_RULES_CURRENT, &tok);
	if (!tok.has_array) return 0;
	ShclPathScan scan = path_of(t, &tok, text);
	if (!scan.ok) return 0;
	/* One with an index in its path is the emitter's, which asks the
	   instances written before it. */
	for (size_t k = 0; k < scan.segs.len; k++)
		if (scan.segs.data[k].sel.tag == SEL_INDEX) return 0;
	ShclFault f;
	return !line_fault(t, &tok, text, &f);
}

/* The raw body and fence a kept line took, as the comments they fall back to
   with it, one level under it at depth, where push_kept writes them, on the
   end of out. A body line keeps its own indent past that level. block is the
   text after the line's own. Returns how many it put in. */
static size_t push_commented_body(shcl_doc *d, ShclVecLead *out, size_t depth, ShclStr block) {
	size_t n = 0, from = 0;
	for (size_t i = 0; i <= block.n; i++) {
		if (i < block.n && block.p[i] != '\n') continue;
		ShclStr b = trim_wsp_end(s_slice(block, from, i));
		ShclStr text = s_lit("#");
		if (b.n) {
			ShclSB sb = {0};
			sb_puts(&d->arena, &sb, "# "); sb_putS(&d->arena, &sb, b);
			text = sb_S(&sb);
		}
		ShclLead l = lead_make(text, 0, depth);
		l.kept = 1;
		ShclVecLead_push(&d->arena, out, l);
		n++;
		from = i + 1;
	}
	return n;
}

/* Comment out each kept array line in a run but one written in place of the
   line of a field with fields under it, the run's last when heads says so.
   Anywhere else no field binds under it on a reload, so it would bind
   itself. What sat under it goes the same way, since a comment holds no
   level. A raw body and fence under a line go as comments one level under
   it, or a reload reads the body as fields; added counts those lines. True
   when it wrote any. */
static int settle_array_run(shcl_doc *d, ShclVecLead *run, int heads, size_t *added) {
	ShclVecLead out = {0};
	int settled = 0, grown = 0, held = 0;
	/* The level of the array line this one is under, when held says so. */
	size_t under = 0;
	for (size_t k = 0; k < run->len; k++) {
		ShclLead l = run->data[k];
		ShclStr body = s_empty();
		int has_body = 0;
		if (!s_starts(l.text, "#")) {
			if (held && l.depth <= under) held = 0;
			if (!held && l.text.n && array_kept(&d->scratch, l.text) && !(heads && k + 1 == run->len)) { settled = held = 1; under = l.depth; }
			if (held) {
				ShclStr text = l.text;
				const char *nl = (const char *)memchr(text.p, '\n', text.n);
				size_t cut = nl ? (size_t)(nl - text.p) : text.n;
				l.text = commented(&d->arena, s_slice(text, 0, cut));
				l.kept = 1;
				if (nl) { has_body = 1; body = s_slice(text, cut + 1, text.n); }
			}
		}
		/* Into a new list from the first body on, since each one put in the middle moved the rest over, and took the whole list's memory again (2026122220441124). */
		if (has_body && !grown) {
			for (size_t j = 0; j < k; j++) ShclVecLead_push(&d->arena, &out, run->data[j]);
			grown = 1;
		}
		if (!grown) { run->data[k] = l; continue; }
		ShclVecLead_push(&d->arena, &out, l);
		if (has_body) *added += push_commented_body(d, &out, l.depth + 1, body);
	}
	if (grown) *run = out;
	if (settled) restep(run);
	return settled;
}

/* A kept array line stays kept only while it heads a field with fields under
   it (E028). One a merge or an edit leaves anywhere else would bind on a
   reload, so it is written as a comment, the way the settle writes a
   misplaced line that would read differently. */
/* settle_arrays(), true when it wrote any line as a comment. */
static int settle_arrays_once(shcl_doc *d) {
	int any = 0;
	/* Lines a raw body adds once written as comments, each one kept. */
	size_t added = 0;
	ShclArena *t = &d->scratch;
	ShclVecSize stack = {0};
	for (size_t k = 0; k < NODE(d, ROOT).children.len; k++) ShclVecSize_push(t, &stack, NODE(d, ROOT).children.data[k]);
	while (stack.len) {
		size_t n = stack.data[--stack.len];
		for (size_t k = 0; k < NODE(d, n).children.len; k++) ShclVecSize_push(t, &stack, NODE(d, n).children.data[k]);
		int heads = heads_block(t, &NODE(d, n));
		ShclTrivia *tr = NODE(d, n).trivia;
		if (!tr) continue;
		any |= settle_array_run(d, &tr->leading, heads, &added);
		/* Among a stacked list's items and after them, an array line is kept
		   for where it sits (E001), and a reload keeps it again. */
		if (stacks(&NODE(d, n))) {
			any |= settle_array_run(d, &tr->after, 0, &added);
			continue;
		}
		any |= settle_array_run(d, &tr->inside, 0, &added);
		any |= settle_array_run(d, &tr->after, 0, &added);
		ShclVecAmong out = {0};
		for (size_t from = 0; from < tr->among.len;) {
			size_t at = tr->among.data[from].before;
			ShclVecLead run = {0};
			for (; from < tr->among.len && tr->among.data[from].before == at; from++) ShclVecLead_push(t, &run, tr->among.data[from].lead);
			any |= settle_array_run(d, &run, 0, &added);
			for (size_t k = 0; k < run.len; k++) {
				ShclAmong x; x.before = at; x.lead = run.data[k];
				ShclVecAmong_push(&d->arena, &out, x);
			}
		}
		if (out.len) tr->among = out;
	}
	any |= settle_array_run(d, &d->orphans, 0, &added);
	if (d->kept_owed) d->kept_owed += added;
	return any;
}

static void settle_arrays(shcl_doc *d) {
	if (!d->arrays) return;
	if (settle_arrays_once(d)) refile_all(d);
}

static void settle_kept(shcl_doc *d) {
	settle_arrays(d);
	/* A line moved out of a list can leave it written inline, which changes
	   what the lines after it sit under, so go again until nothing moves. */
	int was = d->kept;
	while (d->kept && settle_kept_once(d)) {}
	if (d->kept) d->kept_sum = near_sum(d);
	/* One of those may have been the line under a kept array. */
	if (was) settle_arrays(d);
}

/* After an edit. A kept line binds or not by the lines between it and the
   binding line above, so an edit that changed none of the nodes those came
   from cannot move it, and the whole-document emit is skipped (20260924d
   item 2). */
static void resettle_kept(shcl_doc *d) {
	if (d->kept && (d->walked || near_sum(d) != d->kept_sum)) settle_kept(d);
	else settle_arrays(d);
}

shcl_str shcl_to_canonical(shcl_doc *d) {
	/* The returned bytes live in the document arena - that is the documented
	   contract. A save goes through emit_canonical directly, so it retains
	   nothing (200 saves of 79 KB grew a document by 17 MB). */
	return s_dup(&d->reads, canonical_stamped(d));
}

/* The canonical text with what the save that keeps lines needs to line it up
   against the source, built in scratch. */
static void emit_marked(shcl_doc *d, ShclEmit *e) {
	arena_reset(&d->scratch);
	emit_init(e, &d->scratch, d->nodes.len * 24, 0);
	e->lines = 1;
	emit_all(d, e);
}

/* A run of canonical lines from one source line on (0: from none), with the
   blank lines written before it and the spans of its values, as a range of
   the emit's flat span pairs. As a group, line is the first source line of
   its runs and part_from..part_to the runs. */
typedef struct { size_t line, start, end, blanks, span_from, span_to, part_from, part_to; } ShclUnit;
DEFINE_VEC(ShclVecUnit, ShclUnit)

/* Where the line starting at pos ends, past its newline. */
static size_t line_end(ShclStr text, size_t pos) {
	const char *nl = (const char *)memchr(text.p + pos, '\n', text.n - pos);
	return nl ? (size_t)(nl - text.p) + 1 : text.n;
}

/* The line ending t ends with: CRLF, LF or none. */
static const char *eol_of(ShclStr t) {
	if (t.n >= 2 && t.p[t.n - 2] == '\r' && t.p[t.n - 1] == '\n') return "\r\n";
	if (t.n >= 1 && t.p[t.n - 1] == '\n') return "\n";
	return "";
}

static size_t tabs_of(ShclStr s) {
	size_t n = 0;
	while (n < s.n && s.p[n] == '\t') n++;
	return n;
}

static ShclVecUnit units_of(ShclArena *a, ShclEmit *e) {
	ShclStr text = sb_S(&e->out);
	ShclVecUnit units = {0};
	size_t mi = 0, bi = 0, tag = 0, blanks = 0, pos = 0;
	int open = 0;
	while (pos < text.n) {
		size_t next = line_end(text, pos);
		while (mi < e->marks.len && e->marks.data[mi] <= pos) { tag = e->marks.data[mi + 1]; mi += 2; }
		while (bi < e->bodies.len && e->bodies.data[bi + 1] <= pos) bi += 3;
		int in_body = bi < e->bodies.len && e->bodies.data[bi] <= pos;
		if (text.p[pos] == '\n' && !in_body) { blanks++; open = 0; }
		else if (open && units.len && units.data[units.len - 1].line == tag) units.data[units.len - 1].end = next;
		else {
			ShclUnit u; u.line = tag; u.start = pos; u.end = next; u.blanks = blanks; u.span_from = 0; u.span_to = 0;
			u.part_from = units.len; u.part_to = units.len + 1;
			ShclVecUnit_push(a, &units, u);
			blanks = 0;
			open = 1;
		}
		pos = next;
	}
	size_t si = 0;
	for (size_t k = 0; k < units.len; k++) {
		ShclUnit *u = &units.data[k];
		while (si < e->spans.len && e->spans.data[si] < u->start) si += 2;
		u->span_from = si;
		while (si < e->spans.len && e->spans.data[si] < u->end) si += 2;
		u->span_to = si;
	}
	return units;
}

/* The runs one source line wrote, and every run between them, as one group,
   with a line inside a raw block or a stacked list counted as the binding
   line's. A comment the canonical form writes between a dotted line's block
   and its child sits inside such a group, and the group is kept or rewritten
   whole (20260925b item 2). */
static ShclVecUnit group_units(ShclArena *a, const ShclVecUnit *units, const size_t *owner, size_t n_owner) {
	size_t size = n_owner;
	for (size_t i = 0; i < units->len; i++) if (units->data[i].line + 1 > size) size = units->data[i].line + 1;
	size_t *last = (size_t *)arena_alloc(a, size * sizeof(size_t));
	memset(last, 0, size * sizeof(size_t));
	#define KL_OF(u) ((u).line < n_owner ? owner[(u).line] : (u).line)
	for (size_t i = 0; i < units->len; i++) last[KL_OF(units->data[i])] = i;
	ShclVecUnit groups = {0};
	for (size_t i = 0; i < units->len;) {
		size_t j = i, line = 0;
		for (size_t k = i; k <= j; k++) {
			size_t o = KL_OF(units->data[k]);
			if (o == 0) continue;
			if (last[o] > j) j = last[o];
			if (line == 0 || o < line) line = o;
		}
		#undef KL_OF
		ShclUnit g;
		g.line = line; g.start = units->data[i].start; g.end = units->data[j].end; g.blanks = units->data[i].blanks;
		g.span_from = units->data[i].span_from; g.span_to = units->data[j].span_to;
		g.part_from = i; g.part_to = j + 1;
		ShclVecUnit_push(a, &groups, g);
		i = j + 1;
	}
	return groups;
}

/* One level's indent as the source writes it, when known. */
typedef struct { int has; ShclStr s; } ShclIndent;
DEFINE_VEC(ShclVecIndent, ShclIndent)

static void indents_resize(ShclArena *a, ShclVecIndent *v, size_t n) {
	if (v->len > n) { v->len = n; return; }
	while (v->len < n) { ShclIndent none; none.has = 0; none.s = s_empty(); ShclVecIndent_push(a, v, none); }
}

/* The indent a new line depth levels down gets: the last one written there,
   or the nearest shallower one plus a level. */
static ShclStr indent_for(ShclArena *a, const ShclVecIndent *indents, size_t depth, ShclStr step) {
	size_t j = depth;
	while (j > 0 && (j >= indents->len || !indents->data[j].has)) j--;
	ShclStr base = j < indents->len && indents->data[j].has ? indents->data[j].s : s_empty();
	ShclSB b = {0, 0, 0};
	sb_putS(a, &b, base);
	for (size_t k = j; k < depth; k++) sb_putS(a, &b, step);
	return sb_S(&b);
}

/* A source line written at depth. One whose indent does not nest under the
   level above it, a dotted path for one, says nothing about the levels after
   it. */
static void note_indent(ShclArena *a, ShclVecIndent *indents, size_t depth, ShclStr indent) {
	int fits;
	if (depth == 0) fits = indent.n == 0;
	else {
		fits = indent.n != 0;
		if (fits && depth - 1 < indents->len && indents->data[depth - 1].has) {
			ShclStr up = indents->data[depth - 1].s;
			fits = indent.n > up.n && memcmp(indent.p, up.p, up.n) == 0;
		}
	}
	if (fits) {
		indents_resize(a, indents, depth + 1);
		indents->data[depth].has = 1; indents->data[depth].s = indent;
	} else if (indents->len > 1) indents->len = 1;
}

/* A run the edits wrote, indented the way the lines around it are. A raw
   body keeps its own tabs past the pad, and a kept line its indent. */
static void write_run(ShclArena *a, ShclSB *out, ShclEmit *e, size_t pos, size_t end, ShclVecIndent *indents, ShclStr step, const char *eol) {
	ShclStr text = sb_S(&e->out);
	while (pos < end) {
		size_t next = line_end(text, pos);
		ShclStr line = s_slice(text, pos, next - 1);
		size_t lo = 0, hi = e->bodies.len / 3;
		while (lo < hi) { size_t mid = (lo + hi) / 2; if (e->bodies.data[mid * 3] <= pos) lo = mid + 1; else hi = mid; }
		if (lo > 0 && pos < e->bodies.data[(lo - 1) * 3 + 1]) {
			size_t pad = e->bodies.data[(lo - 1) * 3 + 2];
			if (line.n) {
				sb_putS(a, out, indent_for(a, indents, pad, step));
				sb_putS(a, out, s_slice(line, pad, line.n));
			}
		} else {
			size_t depth = tabs_of(line);
			if (depth < line.n && line.p[depth] == ' ') sb_putS(a, out, line);
			else {
				ShclStr indent = indent_for(a, indents, depth, step);
				sb_putS(a, out, indent);
				sb_putS(a, out, s_slice(line, depth, line.n));
				indents_resize(a, indents, depth + 1);
				indents->data[depth].has = 1; indents->data[depth].s = indent;
			}
		}
		sb_puts(a, out, eol);
		pos = next;
	}
}

/* A source line split for an edit: the text without its trailing blanks, what
   followed that, and where the part after the indent starts. */
typedef struct { ShclStr t, tail, rest; size_t head; } ShclSrcLine;
static ShclSrcLine src_line(ShclStr line) {
	ShclSrcLine r;
	ShclStr body = line;
	if (body.n && body.p[body.n - 1] == '\n') body.n--;
	r.t = trim_wsp_end(body);
	r.tail = s_slice(line, r.t.n, line.n);
	r.rest = trim_wsp_start(s_slice(r.t, leading_ws(r.t).n, r.t.n));
	r.head = r.t.n - r.rest.n;
	return r;
}

/* A binding line the edits rewrote, with the name written the way the source
   line wrote it. 0 unless both lines bind one plain name. */
static int authored_head(ShclArena *a, ShclStr src, ShclStr canon, ShclStr *out) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclSrcLine sl = src_line(src);
	ShclStr c = s_slice(canon, tabs_of(canon), canon.n);
	ShclStr texts[2]; texts[0] = sl.rest; texts[1] = c;
	size_t sep[2];
	for (size_t k = 0; k < 2; k++) {
		ShclStr text = texts[k];
		if (!is_field_text(text)) return 0;
		ShclTokens tok; memset(&tok, 0, sizeof tok);
		tokenize(a, text, ':', 0, SHCL_RULES_CURRENT, &tok);
		if (tok.nseg != 1 || tok.segments[0].has_selector || tok.has_fault || !tok.has_sep) return 0;
		sep[k] = tok.sep;
	}
	ShclSB b = {0, 0, 0};
	sb_putS(a, &b, s_slice(sl.t, 0, sl.head + sep[0] + 1));
	sb_putS(a, &b, s_slice(c, sep[1] + 1, c.n));
	*out = sb_S(&b);
	return 1;
}

/* A run whose only change is its last value, written into the source line in
   place of the old one, so the name, spacing and comment stay as they were.
   0 when anything else changed or the line is not a plain field. */
static int splice_value(ShclArena *a, ShclStr line, ShclEmit *was, const ShclUnit *w, ShclEmit *now, const ShclUnit *u, ShclStr *out) {
	size_t n0 = (w->span_to - w->span_from) / 2, n1 = (u->span_to - u->span_from) / 2;
	if (n0 == 0 || n0 != n1) return 0;
	ShclStr t0 = sb_S(&was->out), t1 = sb_S(&now->out);
	const size_t *s0 = was->spans.data + w->span_from, *s1 = now->spans.data + u->span_from;
	size_t p0 = w->start, p1 = u->start;
	for (size_t k = 0; k < n0; k++) {
		if (!s_eq(s_slice(t0, p0, s0[2 * k]), s_slice(t1, p1, s1[2 * k]))) return 0;
		if (k + 1 < n0 && !s_eq(s_slice(t0, s0[2 * k], s0[2 * k + 1]), s_slice(t1, s1[2 * k], s1[2 * k + 1]))) return 0;
		p0 = s0[2 * k + 1]; p1 = s1[2 * k + 1];
	}
	if (!s_eq(s_slice(t0, p0, w->end), s_slice(t1, p1, u->end))) return 0;
	ShclStr value = s_slice(t1, s1[2 * (n1 - 1)], s1[2 * (n1 - 1) + 1]);
	ShclSrcLine sl = src_line(line);
	if (!is_field_text(sl.rest)) return 0;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(a, sl.rest, ':', 0, SHCL_RULES_CURRENT, &tok);
	if (!tok.has_sep || tok.has_fault) return 0;
	size_t colon = tok.sep, vs = tok.value_start, ve = tok.value_end;
	if (fence_open(s_slice(sl.rest, vs, ve)).ok || tok.has_array_fault) return 0;
	/* The blanks after the colon stay as they were when there was a value and
	   still is one; the canonical value comes with one space. */
	size_t from = vs == ve ? colon + 1 : ve;
	int gap = vs != ve && value.n && value.p[0] == ' ';
	ShclSB b = {0, 0, 0};
	sb_putS(a, &b, s_slice(sl.t, 0, sl.head + colon + 1));
	if (gap) sb_putS(a, &b, s_slice(sl.rest, colon + 1, vs));
	sb_putS(a, &b, gap ? s_slice(value, 1, value.n) : value);
	sb_putS(a, &b, s_slice(sl.rest, from, sl.rest.n));
	sb_putS(a, &b, sl.tail);
	*out = sb_S(&b);
	return 1;
}

/* splice_value for a group: the runs line up one for one and differ in one,
   the last its source line wrote, so the line's last value is its value.
   *at is the line and *out its new text. */
static int splice_group(ShclArena *a, const ShclVecS *lines, ShclEmit *was, const ShclVecUnit *wr, const ShclUnit *w, ShclEmit *now, const ShclVecUnit *ur, const ShclUnit *u, size_t *at, ShclStr *out) {
	size_t len = w->part_to - w->part_from;
	if (len != u->part_to - u->part_from) return 0;
	ShclStr t0 = sb_S(&was->out), t1 = sb_S(&now->out);
	const ShclUnit *x = wr->data + w->part_from, *y = ur->data + u->part_from;
	size_t hit = NIL;
	for (size_t k = 0; k < len; k++) {
		if (x[k].line != y[k].line || x[k].blanks != y[k].blanks) return 0;
		if (!s_eq(s_slice(t0, x[k].start, x[k].end), s_slice(t1, y[k].start, y[k].end))) {
			if (hit != NIL) return 0;
			hit = k;
		}
	}
	if (hit == NIL) return 0;
	for (size_t k = hit + 1; k < len; k++) if (x[k].line == x[hit].line) return 0;
	size_t l = x[hit].line;
	if (l < 1 || l > lines->len) return 0;
	if (!splice_value(a, lines->data[l - 1], was, &x[hit], now, &y[hit], out)) return 0;
	*at = l;
	return 1;
}

/* What a keep-lines save holds past its own frame: the reparsed source and
   the reload of the result. Off the frame, so a longjmping SHCL_OOM can give
   them back. */
typedef struct { shcl_doc *loaded, *back; } ShclKeepOwn;

static int kl_blank(ShclStr l) {
	while (l.n && l.p[l.n - 1] == '\n') l.n--;
	return s_trim_wsp(l).n == 0;
}

static int code_cmp(const void *x, const void *y) {
	return strcmp(*(const char *const *)x, *(const char *const *)y);
}

/* Each error code d loads with, of loaded with at least as often. */
static int errors_within(ShclArena *a, const shcl_doc *d, const shcl_doc *of) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	const shcl_doc *docs[2]; docs[0] = d; docs[1] = of;
	const char **codes[2]; size_t count[2];
	for (size_t k = 0; k < 2; k++) {
		codes[k] = (const char **)arena_alloc(a, (docs[k]->diags.len + 1) * sizeof(char *));
		count[k] = 0;
		for (size_t i = 0; i < docs[k]->diags.len; i++)
			if (docs[k]->diags.data[i].sev == SHCL_SEV_ERROR) codes[k][count[k]++] = docs[k]->diags.data[i].code;
		qsort(codes[k], count[k], sizeof(char *), code_cmp); // NOLINT(bugprone-multi-level-implicit-pointer-conversion): sorts the pointer array; code_cmp reads each one back
	}
	size_t j = 0;
	for (size_t i = 0; i < count[0]; i++) {
		while (j < count[1] && strcmp(codes[1][j], codes[0][i]) < 0) j++;
		if (j == count[1] || strcmp(codes[1][j], codes[0][i]) != 0) return 0;
		j++;
	}
	return 1;
}

/* The save that keeps lines, on the loaded text: the loaded document's
   canonical runs line up with the text by the source line each came from,
   and the edited document's runs that match one exactly take that line's
   text. 0 when the result would not reload as d. *out lives in d's scratch,
   or is the source itself. */
/* The lines no group stands for that sat right after a kept group, when the
   group that followed it then does not follow it now. They go out before the
   next source group, a new line not indented past them, or the end. A new line
   indented past them goes first, since one written under a dropped line would
   be dropped with it. A line the load dropped comes back this way. */
static void kl_flush(ShclArena *a, ShclSB *ob, const ShclVecS *lines, unsigned char *left, unsigned char *wrote, size_t from, size_t to) { // NOLINT(bugprone-easily-swappable-parameters): the 2 flag arrays, then a from-to range
	/* The blank lines among them stay, up to the last one written. */
	size_t last = 0;
	for (size_t k = (to < lines->len + 1 ? to : lines->len + 1); k > from; k--)
		if (left[k - 1]) { last = k - 1; break; }
	for (size_t k = from; k < to; k++) {
		if (left[k]) { sb_putS(a, ob, lines->data[k - 1]); wrote[k] = 1; left[k] = 0; }
		else if (k < last && kl_blank(lines->data[k - 1])) sb_putS(a, ob, lines->data[k - 1]);
	}
}

/* Whether line k is one of the names' lines left out, from cut, the first
   blank line above them, through the end of their group. */
static int kl_skip(size_t k, size_t took, size_t cut, const size_t *end) { return took && k >= cut && k <= end[took]; } // NOLINT(bugprone-easily-swappable-parameters): a line, then the range it is tested against

/* Whether every line from start to end of canonical out heads a block, a name
   alone or an instance's: the next line not blank sits deeper, and it is no
   comment. */
static int heads_only(ShclStr out, size_t start, size_t end) {
	size_t pos = start, heads = 0;
	while (pos < end) {
		size_t next = line_end(out, pos), k = pos;
		while (k < next && out.p[k] == '\t') k++;
		if (k < next && out.p[k] == '\n') { pos = next; continue; }
		if (k < next && out.p[k] == '#') return 0;
		size_t depth = k - pos, at = next;
		while (at < out.n && out.p[at] == '\n') at++;
		size_t d = 0;
		while (at + d < out.n && out.p[at + d] == '\t') d++;
		if (at >= out.n || d <= depth) return 0;
		heads++;
		pos = next;
	}
	return heads > 0;
}

/* With drop_bare the names a dotted line opened go with the line when what is
   under them now comes from the next line, which names them again. *bare says
   whether any went. A reload that differs, as when the names had a comment,
   has the caller write them. */
static int keep_lines(shcl_doc *d, ShclKeepOwn *own, jmp_buf *panic, ShclStr *out, int drop_bare, int *bare) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	/* A text that was canonical keeps its lines as the canonical form. */
	if (d->source.n == 0) { *out = emit_canonical(d); return 1; }
	ShclArena *a = &d->scratch;
	ShclEmit now; emit_marked(d, &now);
	shcl_doc *ld = own->loaded = do_parse(d->source.p, d->source.n, d->strictness, 0, 0, 0, 1, NULL);
	if (!ld) arena_panic(panic);
	doc_guard(ld, panic);
	ShclEmit was; emit_marked(ld, &was);
	ShclStr nowS = sb_S(&now.out), wasS = sb_S(&was.out);
	if (s_eq(nowS, wasS)) { *out = d->source; return 1; }
	ShclStr src = d->source, body = src;
	size_t bom = 0;
	if (src.n >= 3 && (unsigned char)src.p[0] == 0xEF && (unsigned char)src.p[1] == 0xBB && (unsigned char)src.p[2] == 0xBF) { bom = 3; body = s_slice(src, 3, src.n); }
	ShclVecS lines = {0};
	for (size_t pos = 0; pos < body.n;) {
		size_t next = line_end(body, pos);
		ShclVecS_push(a, &lines, s_slice(body, pos, next));
		pos = next;
	}
	size_t n = lines.len;
	#define KL_LINE(l) (lines.data[(l) - 1])
	/* The lines each source line stands for: its own, through the end of a raw
	   block or a stacked list. Ranges that overlap, as a list taken up again
	   further down, run together, and each line in a run counts as the run's
	   first line, which stands for the whole run. */
	size_t *owns = (size_t *)arena_alloc(a, (n + 2) * sizeof(size_t));
	size_t *owner = (size_t *)arena_alloc(a, (n + 2) * sizeof(size_t));
	for (size_t k = 0; k < n + 2; k++) owns[k] = owner[k] = k;
	for (size_t k = 0; k + 1 < ld->ends.len; k += 2) {
		size_t l = ld->ends.data[k], e = ld->ends.data[k + 1];
		if (l > n) continue;
		if (e > n) e = n;
		if (e > owns[l]) owns[l] = e;
	}
	size_t *end = (size_t *)arena_alloc(a, (n + 2) * sizeof(size_t));
	memcpy(end, owns, (n + 2) * sizeof(size_t));
	size_t run = 0, run_end = 0;
	for (size_t k = 1; k <= n; k++) {
		if (k <= run_end) owner[k] = run;
		else run = k;
		if (owns[k] > run_end) run_end = owns[k];
		end[run] = run_end;
	}
	ShclVecUnit wasR = units_of(a, &was), isR = units_of(a, &now);
	ShclVecUnit wasU = group_units(a, &wasR, owner, n + 2), isU = group_units(a, &isR, owner, n + 2);
	/* Each source line's group in the loaded text, and the lines it stands
	   for, through its last run's. */
	size_t *at = (size_t *)arena_alloc(a, (n + 2) * sizeof(size_t));
	/* The group each source line's runs are in, by its first line. */
	size_t *group_of = (size_t *)arena_alloc(a, (n + 2) * sizeof(size_t));
	for (size_t k = 0; k < n + 2; k++) { at[k] = NIL; group_of[k] = 0; }
	for (size_t i = 0; i < wasU.len; i++) {
		const ShclUnit *g = &wasU.data[i];
		if (g->line == 0 || g->line > n) continue;
		at[g->line] = i;
		for (size_t r = g->part_from; r < g->part_to; r++) {
			size_t rl = wasR.data[r].line;
			if (rl != 0 && rl <= n && end[owner[rl]] > end[g->line]) end[g->line] = end[owner[rl]];
			if (rl != 0 && rl <= n) group_of[rl] = g->line;
		}
	}
	ShclVecSize claimed = {0};
	for (size_t l = 1; l <= n; l++) if (at[l] != NIL) ShclVecSize_push(a, &claimed, l);
	/* The first group after each one's lines, for telling two that sat next to
	   each other. */
	size_t *next = (size_t *)arena_alloc(a, (n + 2) * sizeof(size_t));
	memset(next, 0, (n + 2) * sizeof(size_t));
	for (size_t k = 0; k < claimed.len; k++) {
		size_t l = claimed.data[k], lo = 0, hi = claimed.len;
		while (lo < hi) { size_t mid = (lo + hi) / 2; if (claimed.data[mid] <= end[l]) lo = mid + 1; else hi = mid; }
		next[l] = lo < claimed.len ? claimed.data[lo] : n + 1;
	}
	/* A line no group stands for, as a repeat the load folded away, goes out
	   only as it was written, between two kept groups or at either end. One
	   that is not blank and is left out makes the save fall back, since every
	   line no edit touched has to come back (20260925c item 1). */
	unsigned char *left = (unsigned char *)arena_alloc(a, n + 2);
	memset(left, 0, n + 2);
	for (size_t k = 1; k <= n; k++) left[k] = !kl_blank(KL_LINE(k));
	for (size_t k = 0; k < claimed.len; k++)
		for (size_t l = claimed.data[k]; l <= end[claimed.data[k]] && l <= n; l++) left[l] = 0;
	/* A repeat the load folded away goes when the edits took every line under
	   it, and the blank lines above it go along: the field is still written
	   where it first was. A remove writes no line the document did not write
	   before (2026100115323232). */
	unsigned char *present = (unsigned char *)arena_alloc(a, n + 2);
	unsigned char *tagged = (unsigned char *)arena_alloc(a, n + 2);
	unsigned char *dropped = (unsigned char *)arena_alloc(a, n + 2);
	unsigned char *released = (unsigned char *)arena_alloc(a, n + 2);
	memset(present, 0, n + 2); memset(tagged, 0, n + 2); memset(dropped, 0, n + 2); memset(released, 0, n + 2);
	for (size_t r = 0; r < isR.len; r++) if (isR.data[r].line != 0 && isR.data[r].line <= n) present[owner[isR.data[r].line]] = 1;
	for (size_t r = 0; r < wasR.len; r++) if (wasR.data[r].line != 0 && wasR.data[r].line <= n) tagged[owner[wasR.data[r].line]] = 1;
	for (size_t k = 0; k < ld->dropped.len; k++) if (ld->dropped.data[k] <= n) dropped[ld->dropped.data[k]] = 1;
	for (size_t h = n; h >= 1; h--) {
		if (!left[h] || dropped[h]) continue;
		ShclStr hi = leading_ws(KL_LINE(h));
		int any = 0, all = 1;
		for (size_t k = h + 1; k <= n; k++) {
			if (kl_blank(KL_LINE(k))) continue;
			/* A line in a raw body or a stacked list is under h when the line
			   it belongs to is, whatever its own indent. */
			size_t o = owner[k];
			ShclStr ki = leading_ws(KL_LINE(k));
			if (o == k && !(ki.n > hi.n && memcmp(ki.p, hi.p, hi.n) == 0)) break;
			any = 1;
			int gone = released[k] || (tagged[o] && !present[o]);
			if (!gone) { all = 0; break; }
		}
		if (any && all) { left[h] = 0; released[h] = 1; }
	}
	/* Which source lines went out as written. Every line the load dropped has
	   to, or the save falls back: a rewritten group can span one, as a stacked
	   list over a refused element (20260926 item 1). */
	unsigned char *wrote = (unsigned char *)arena_alloc(a, n + 2);
	memset(wrote, 0, n + 2);
	/* New lines end the way most of the file's lines do. */
	const char *eol = majority_eol(body);
	/* One level of the source's indent: the one most blocks use for a line
	   one level in, each block counted once, by its first such line. A tie
	   goes to one tab when that is among them, else to the block first in the
	   file, so one odd block does not set it (2026100115403386). Failing that,
	   the first indented line, a list element or a fence. */
	ShclStr step = s_lit("\t");
	int found = 0;
	unsigned char *one_in = (unsigned char *)arena_alloc(a, n + 2);
	memset(one_in, 0, n + 2);
	for (size_t i = 0; i < wasR.len; i++) {
		const ShclUnit *u = &wasR.data[i];
		if (u->line == 0 || u->line > n || tabs_of(s_slice(wasS, u->start, wasS.n)) != 1) continue;
		if (leading_ws(KL_LINE(u->line)).n) one_in[u->line] = 1;
	}
	ShclStr *steps = (ShclStr *)arena_alloc(a, (n + 1) * sizeof(ShclStr));
	size_t *counts = (size_t *)arena_alloc(a, (n + 1) * sizeof(size_t));
	size_t nsteps = 0, top_line = 0, block = (size_t)-1, most = 0;
	for (size_t l = 1; l <= n; l++) {
		ShclStr ln = KL_LINE(l);
		if (owner[l] == l && !kl_blank(ln) && leading_ws(ln).n == 0 && ln.p[0] != '#') top_line = l;
		if (!one_in[l] || block == top_line) continue;
		block = top_line;
		ShclStr ind = leading_ws(ln);
		size_t j = 0;
		while (j < nsteps && !s_eq(steps[j], ind)) j++;
		if (j == nsteps) { steps[nsteps] = ind; counts[nsteps++] = 0; }
		if (++counts[j] > most) most = counts[j];
	}
	for (size_t j = 0; j < nsteps && !found; j++)
		if (counts[j] == most && s_eq(steps[j], s_lit("\t"))) { step = steps[j]; found = 1; }
	for (size_t j = 0; j < nsteps && !found; j++)
		if (counts[j] == most) { step = steps[j]; found = 1; }
	for (size_t l = 1; l <= n && !found; l++) {
		if (kl_blank(KL_LINE(l))) continue;
		ShclStr ind = leading_ws(KL_LINE(l));
		if (ind.n) { step = ind; found = 1; }
	}
	ShclSB ob = {0, 0, 0};
	sb_reserve(a, &ob, src.n + nowS.n / 8 + 1);
	sb_putS(a, &ob, s_slice(src, 0, bom));
	ShclVecIndent indents = {0};
	{ ShclIndent top; top.has = 1; top.s = s_empty(); ShclVecIndent_push(a, &indents, top); }
	/* The line of the group just written while it is a source one, and the
	   end of the last source group met, kept or not. */
	size_t prev = 0, reach = 0;
	/* The last kept group whose following lines are still to go out. */
	size_t owed = 0;
	/* The first group written, and the source line of names left out, whose
	   place the next group takes. */
	size_t lead = 0, gone = 0;
	for (size_t i = 0; i < isU.len; i++) {
		const ShclUnit *u = &isU.data[i];
		size_t l = u->line;
		int known = l != 0 && l <= n && at[l] != NIL;
		size_t took = gone;
		gone = 0;
		if (known) {
			/* The canonical form writes this above a source line that sat above
			   it: blocks folded together from two places, or a selector's child
			   under an earlier block. Keeping some of the lines would move the
			   others, so the save falls back. */
			if (l <= reach) return 0;
			reach = end[l];
		}
		const ShclUnit *from = known ? &wasU.data[at[l]] : NULL;
		int same = from && s_eq(s_slice(wasS, from->start, from->end), s_slice(nowS, u->start, u->end));
		/* An edit that takes a dotted line's last name leaves the names
		   before it with nothing of their own. When the next source line is
		   what is under them now, it names them again, so the names go with
		   the line, from the group it was in: a remove writes no line the
		   document did not write. */
		size_t names = 0;
		if (drop_bare && !same && !took && l != 0 && l <= n && heads_only(nowS, u->start, u->end)) {
			names = group_of[l];
			if (names && !(i + 1 < isU.len && isU.data[i + 1].line != 0 && isU.data[i + 1].line == next[names])) names = 0;
		}
		if (names) {
			gone = names;
			*bare = 1;
			if (lead == i) lead = i + 1;
			continue;
		}
		/* The next group stands where the names' line was. The blank lines
		   above that line stay, since the remove handed its blank to the
		   next line. */
		size_t at_l = took ? took : l, cut = took;
		ShclStr spliced = s_empty();
		size_t splice_at = 0;
		int has_splice = from && !same && splice_group(a, &lines, &was, &wasR, from, &now, &isR, u, &splice_at, &spliced);
		int kept = same || has_splice;
		/* The blank lines above a group stay while it has a blank before it.
		   The canonical form can write that blank inside a kept group, as a
		   dotted line's child's, while the source has it above. */
		int blanks_stay = u->blanks > 0;
		for (size_t r = u->part_from + 1; kept && r < u->part_to; r++) if (isR.data[r].blanks > 0) blanks_stay = 1;
		/* Between two groups that stay next to each other, the source's own
		   lines: a repeat the load folded away stays, and so do the blank
		   lines. The same before the first group. Before any other group from
		   the source, its own blank lines. */
		if (ob.len > bom && ob.data[ob.len - 1] != '\n') sb_puts(a, &ob, eol);
		size_t depth = tabs_of(s_slice(nowS, u->start, u->end));
		if (owed != 0) {
			int pay;
			if (known) pay = !(kept && prev == owed && next[prev] == at_l);
			else {
				ShclStr ind = indent_for(a, &indents, depth, step);
				size_t k = end[owed] + 1;
				while (k < next[owed] && !left[k]) k++;
				pay = 0;
				if (k < next[owed]) {
					ShclStr li = leading_ws(KL_LINE(k));
					pay = ind.n <= li.n || (li.n && memcmp(ind.p, li.p, li.n) != 0);
				}
			}
			if (pay) {
				kl_flush(a, &ob, &lines, left, wrote, end[owed] + 1, next[owed]);
				if (ob.len > bom && ob.data[ob.len - 1] != '\n') sb_puts(a, &ob, eol);
				owed = 0;
			}
		}
		if (known) owed = 0;
		if (i == lead) {
			if (kept && claimed.len && claimed.data[0] == at_l)
				for (size_t k = 1; k < l; k++)
					if (!kl_skip(k, took, cut, end)) { sb_putS(a, &ob, KL_LINE(k)); wrote[k] = 1; left[k] = 0; }
		} else if (kept && prev != 0 && next[prev] == at_l) {
			int blanks = 0;
			/* A blank line above a source line written here stays with it. */
			size_t last = 0;
			for (size_t k = end[prev] + 1; k < l; k++) {
				if (kl_skip(k, took, cut, end)) continue;
				if (kl_blank(KL_LINE(k))) blanks = 1;
				else last = k;
			}
			for (size_t k = end[prev] + 1; k < l; k++)
				if (!kl_skip(k, took, cut, end) && (blanks_stay || !kl_blank(KL_LINE(k)) || k < last)) { sb_putS(a, &ob, KL_LINE(k)); wrote[k] = 1; left[k] = 0; }
			if (!blanks) for (size_t k = 0; k < u->blanks; k++) sb_puts(a, &ob, eol);
		} else if (known && blanks_stay && l > 1 && kl_blank(KL_LINE(l - 1)) && !kl_skip(l - 1, took, cut, end)) {
			size_t k = l - 1;
			while (k > 1 && kl_blank(KL_LINE(k - 1))) k--;
			for (; k < l; k++) sb_putS(a, &ob, KL_LINE(k));
		} else {
			for (size_t k = 0; k < u->blanks; k++) sb_puts(a, &ob, eol);
		}
		if (kept) {
			/* A spliced line's value replaces the lines it took, as a stacked
			   list's elements. */
			for (size_t k = l; k <= end[l]; k++) {
				// codeql[cpp/loop-variable-changed] a splice skips past the lines it took
				if (has_splice && k == splice_at) { sb_putS(a, &ob, spliced); k = owns[k]; }
				else { sb_putS(a, &ob, KL_LINE(k)); wrote[k] = 1; }
			}
			/* A line kept as written holds no level's indent. */
			if (!(u->start + depth < nowS.n && nowS.p[u->start + depth] == ' '))
				note_indent(a, &indents, depth, leading_ws(KL_LINE(wasR.data[from->part_from].line)));
			prev = l;
			owed = l;
		} else {
			/* A binding the edits rewrote keeps its line's indent and name. */
			size_t start = u->start;
			if (known && u->part_to - u->part_from == 1) {
				size_t first = line_end(nowS, u->start);
				ShclStr head;
				if (authored_head(a, KL_LINE(l), s_slice(nowS, u->start, first - 1), &head)) {
					sb_putS(a, &ob, head);
					/* A changed line keeps its own line ending. */
					const char *own_eol = eol_of(KL_LINE(l));
					sb_puts(a, &ob, *own_eol ? own_eol : eol);
					note_indent(a, &indents, depth, leading_ws(KL_LINE(l)));
					start = first;
				}
			}
			write_run(a, &ob, &now, start, u->end, &indents, step, eol);
			prev = 0;
		}
	}
	if (owed != 0) {
		if (ob.len > bom && ob.data[ob.len - 1] != '\n') sb_puts(a, &ob, eol);
		kl_flush(a, &ob, &lines, left, wrote, end[owed] + 1, n + 1);
	}
	/* The blank lines the source ends with stay at the end. */
	if (ob.len > bom && ob.data[ob.len - 1] != '\n') sb_puts(a, &ob, eol);
	size_t tail = 1;
	for (size_t k = 0; k < claimed.len; k++) {
		size_t t = end[claimed.data[k]] + 1;
		if (t > tail) tail = t;
	}
	int all_blank = 1;
	for (size_t k = tail; k <= n; k++) if (!kl_blank(KL_LINE(k))) all_blank = 0;
	if (ob.len > bom && all_blank) for (size_t k = tail; k <= n; k++) sb_putS(a, &ob, KL_LINE(k));
	for (size_t k = 1; k <= n; k++) if (left[k]) return 0;
	for (size_t k = 0; k < ld->dropped.len; k++) if (!wrote[ld->dropped.data[k]]) return 0;
	/* So does a last line with no newline. The line that ends the text now
	   can be one kept with the other line ending. */
	if (body.n && body.p[body.n - 1] != '\n') ob.len -= strlen(eol_of(sb_S(&ob)));
	#undef KL_LINE
	ShclStr text = sb_S(&ob);
	/* The reload has to be the document, and it may not load with an error
	   the source did not have: a child the edits gave an element list that
	   stayed stacked reads back the same and is E001 (20260925b item 1). A line
	   the load dropped went out as written, and the reload has to drop each one
	   again: one that now binds, even to the same document, reads differently
	   from how the file had it. */
	shcl_doc *back = own->back = do_parse(text.p, text.n, d->strictness, 0, 0, 0, 0, NULL);
	if (!back) arena_panic(panic);
	doc_guard(back, panic);
	if (back->lost != ld->lost || !s_eq(emit_canonical(back), nowS) || !errors_within(a, back, ld)) return 0;
	*out = text;
	return 1;
}

/* The text a keep-lines save writes, and whether it kept the lines: the
   canonical form when there is no source or the lines would not reload the
   same. *out lives in d's scratch or arena, until the next call on d.
   The recovery path reads only the volatile own, so -Wclobbered's guess at
   keep_lines' inlined locals is wrong here too. gcc 13 and 14 at -O3 make it. */
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wclobbered"
#endif
static int keep_text(shcl_doc *d, ShclStr *out) {
	/* The reparse check cannot see a kept line gone from both the tree and the
	   text, so falling back leaves it to the lost-count gate. */
	if (!d->has_source || kept_shortfall(d) > 0) { *out = emit_canonical(d); return 0; }
	SHCL_VOLATILE_OWNER_BEGIN
	ShclKeepOwn *volatile own = (ShclKeepOwn *)calloc(1, sizeof *own);
	if (!own) { SHCL_OOM(); abort(); }
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		ShclKeepOwn *bad = own;
		shcl_free(bad->loaded); shcl_free(bad->back); free(bad);
		doc_guard(d, NULL);
		SHCL_OOM();
		abort();
	}
	doc_guard(d, &panic);
	int bare = 0;
	int kept = keep_lines(d, own, &panic, out, 1, &bare);
	if (!kept && bare) {
		/* Names left out that no later line named again are written. */
		shcl_free(own->loaded);
		shcl_free(own->back);
		own->loaded = own->back = NULL;
		kept = keep_lines(d, own, &panic, out, 0, &bare);
	}
	doc_guard(d, NULL);
	ShclKeepOwn *done = own;
	shcl_free(done->loaded); shcl_free(done->back); free(done);
	if (!kept) *out = emit_canonical(d);
	return kept;
}
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic pop
#endif

/* keep_text() with the stamp a save writes: a kept file without one gets
   SHCL_STAMP_LINE as a new last line, ended the way new lines are. A kept text
   that ends in a raw block left open has nowhere to put one, as in `migrate`,
   so it goes without. The canonical side is canonical_stamped(). */
static int keep_text_stamped(shcl_doc *d, ShclStr *out) {
	if (!keep_text(d, out)) {
		*out = canonical_stamped(d);
		return 0;
	}
	*out = stamped(d, *out, majority_eol(d->source.n ? d->source : *out));
	return 1;
}

shcl_save_result shcl_to_text_keep_lines(shcl_doc *d, shcl_str *text, int *kept) {
	if (kept) *kept = 0;
	if (d->newer) {
		*text = s_empty();
		return SHCL_SAVE_TOO_NEW;
	}
	if (shcl_old_format_line(d)) {
		*text = s_empty();
		return SHCL_SAVE_OLD_FORMAT;
	}
	ShclStr t;
	int k = keep_text_stamped(d, &t);
	if (kept) *kept = k;
	*text = s_dup(&d->reads, t);
	return SHCL_SAVE_OK;
}

/* Keep a copy of the loaded text on the document, or nothing when the text is
   already its canonical form. A failed copy frees it and answers NULL, the way
   a failed parse does. */
static void keep_source_in(shcl_doc *k, ShclStr t) {
	k->source = s_eq(emit_canonical(k), t) ? s_empty() : s_dup(&k->arena, t);
	k->has_source = 1;
}
/* The recovery path reads only the volatile carrier, so -Wclobbered's guess
   about the arguments is wrong here the way it is for do_parse. */
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wclobbered"
#endif
static shcl_doc *keep_source(shcl_doc *parsed, const char *text, size_t len) {
	SHCL_VOLATILE_OWNER_BEGIN
	shcl_doc *volatile d = parsed;
	if (!d) return NULL;
	SHCL_VOLATILE_OWNER_END
	ShclStr t; t.p = text ? text : ""; t.n = len;
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		shcl_doc *bad = d;
		shcl_free(bad);
		return NULL;
	}
	doc_guard(d, &panic);
	shcl_doc *k = d;
	keep_source_in(k, t);
	doc_guard(k, NULL);
	return k;
}
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic pop
#endif

shcl_doc *shcl_parse_keep_lines(const char *text, size_t len, shcl_strictness s) {
	return keep_source(shcl_parse_with(text, len, s), text, len);
}

// --- format helpers + remaining public API ----------------------------------

// Whether a decimal spelling reads back as exactly v, decided with integer
// arithmetic rather than strtod: more than one C runtime (msvcrt, and wine's)
// parses some 15-digit spellings one ulp off, and a spelling that only reads
// back on a correct libc is not a spelling every binding agrees on. A double
// is m * 2^e; a decimal d * 10^k reads back when it sits inside v's rounding
// interval, half a spacing each way, except below a power of two where the
// spacing halves. A midpoint reads back only when m is even (ties to even).
// Both ends are scaled to integers by 2^S * 10^T once per value; a candidate
// then costs one small multiply and a shift before the compare.
typedef struct { uint32_t w[96]; int n; } ShclBig;
static void big_set(ShclBig *b, uint64_t v) { memset(b, 0, sizeof *b); b->w[0] = (uint32_t)v; b->w[1] = (uint32_t)(v >> 32); b->n = b->w[1] ? 2 : (b->w[0] ? 1 : 0); }
static void big_mul_small(ShclBig *b, uint32_t m) {
	uint64_t carry = 0;
	for (int i = 0; i < b->n; i++) { uint64_t t = (uint64_t)b->w[i] * m + carry; b->w[i] = (uint32_t)t; carry = t >> 32; }
	if (carry && b->n < (int)(sizeof b->w / sizeof b->w[0])) b->w[b->n++] = (uint32_t)carry;
}
static void big_mul_pow10(ShclBig *b, int t) {
	static const uint32_t p10[9] = { 1u, 10u, 100u, 1000u, 10000u, 100000u, 1000000u, 10000000u, 100000000u };
	for (; t >= 9; t -= 9) big_mul_small(b, 1000000000u);
	// codeql[cpp/constant-comparison] cppcheck can't see that the loop leaves t under 9
	if (t > 0 && t < 9) big_mul_small(b, p10[t]);
}
static void big_shl(ShclBig *b, int bits) {
	int limbs = bits / 32, cap = (int)(sizeof b->w / sizeof b->w[0]);
	if (limbs && b->n) {
		if (b->n + limbs > cap) limbs = cap - b->n;
		memmove(b->w + limbs, b->w, (size_t)b->n * sizeof b->w[0]);
		memset(b->w, 0, (size_t)limbs * sizeof b->w[0]);
		b->n += limbs;
	}
	if (bits % 32) big_mul_small(b, 1u << (bits % 32));
}
static int big_cmp(const ShclBig *a, const ShclBig *b) {
	if (a->n != b->n) return a->n < b->n ? -1 : 1;
	for (int i = a->n; i-- > 0;) if (a->w[i] != b->w[i]) return a->w[i] < b->w[i] ? -1 : 1;
	return 0;
}
typedef struct { ShclBig lo, hi; int S, T, even; } ShclF64Interval;
// exp10 is the decimal exponent of v's 17-digit spelling: the smallest k any
// shorter spelling can have is exp10 - 16, which fixes T for all of them.
static void f64_interval(double v, int exp10, ShclF64Interval *iv) { // NOLINT(bugprone-easily-swappable-parameters): a value, then its exponent
	uint64_t bits; memcpy(&bits, &v, sizeof bits);
	int E = (int)((bits >> 52) & 0x7FF); uint64_t F = bits & 0xFFFFFFFFFFFFFull;
	uint64_t m = E ? (F | (1ull << 52)) : F; int e = E ? E - 1075 : -1074;
	int above = e - 1, below = (E > 1 && F == 0) ? e - 2 : e - 1;   // log2 of each half-width
	iv->S = below < 0 ? -below : 0;
	iv->T = exp10 - 16 < 0 ? 16 - exp10 : 0;
	iv->even = (m & 1) == 0;
	// v -+ 2^x = (m * 2^(e-x) -+ 1) * 2^x, and e - x is 1 or 2.
	big_set(&iv->lo, (m << (e - below)) - 1); big_shl(&iv->lo, below + iv->S); big_mul_pow10(&iv->lo, iv->T);
	big_set(&iv->hi, (m << (e - above)) + 1); big_shl(&iv->hi, above + iv->S); big_mul_pow10(&iv->hi, iv->T);
}
static int f64_reads_back(const char *tmp, const ShclF64Interval *iv) {
	// The spelling: digits then an exponent, sign already known to match v.
	const char *s = tmp; if (*s == '-' || *s == '+') s++;
	uint64_t d = 0; int nd = 0;
	for (; *s && *s != 'e' && *s != 'E'; s++) if (*s >= '0' && *s <= '9') { d = d * 10 + (uint64_t)(*s - '0'); nd++; }
	if (!nd || *s == '\0') return 0;
	int k = atoi(s + 1) - (nd - 1);
	if (k + iv->T < 0) return 0;
	ShclBig D; big_set(&D, d); big_mul_pow10(&D, k + iv->T); big_shl(&D, iv->S);
	int cl = big_cmp(&D, &iv->lo), ch = big_cmp(&D, &iv->hi);
	if (cl > 0 && ch < 0) return 1;
	return (cl == 0 || ch == 0) && iv->even;
}

// The correctly rounded string at a precision is the closest one, but at a
// power of two the rounding interval is lopsided, and the neighbor one digit
// up or down can read back while the closest does not. The shortest-digits
// algorithms the other bindings use find it; stepping the last digit of the
// "%.*e" text in tmp by delta (with carry) and reading it back does the same.
// A carry past the leading digit is a shorter spelling, already tried.
static int f64_neighbor(const char *tmp, const ShclF64Interval *iv, int delta, char *out) {
	memcpy(out, tmp, strlen(tmp) + 1);
	char *e = strchr(out, 'e');
	if (!e || e == out) return 0;
	char *p = e - 1;
	for (;;) {
		if (*p >= '0' && *p <= '9') {
			int d = *p - '0' + delta;
			if (d >= 0 && d <= 9) { *p = (char)('0' + d); break; }
			*p = (char)(d < 0 ? '9' : '0');
		}
		if (p == out) return 0;
		p--;
	}
	if (*(out[0] == '-' ? out + 1 : out) == '0') return 0;
	return f64_reads_back(out, iv);
}

size_t shcl_format_float(double v, char *out) {
	// NOLINTBEGIN(bugprone-not-null-terminated-result): the length is returned, and no NUL is wanted
	if (isnan(v)) { memcpy(out, "NaN", 3); return 3; }
	if (isinf(v)) { if (v < 0) { memcpy(out, "-inf", 4); return 4; } memcpy(out, "inf", 3); return 3; }
	if (v == 0.0) { if (signbit(v)) { memcpy(out, "-0", 2); return 2; } out[0] = '0'; return 1; }
	// NOLINTEND(bugprone-not-null-terminated-result)
	char tmp[64], alt[64]; int prec;
	// A locale's decimal point is whatever it is; the digit walks skip it.
	ShclF64Interval iv;
	snprintf(tmp, sizeof tmp, "%.16e", v);
	f64_interval(v, atoi(strchr(tmp, 'e') + 1), &iv);
	for (prec = 1; prec <= 17; prec++) {
		snprintf(tmp, sizeof tmp, "%.*e", prec - 1, v);
		if (f64_reads_back(tmp, &iv)) break;
		if (f64_neighbor(tmp, &iv, 1, alt) || f64_neighbor(tmp, &iv, -1, alt)) { memcpy(tmp, alt, sizeof tmp); break; }
	}
	{
		const char *dp = dec_point(); size_t dn = strlen(dp);
		if (dn != 1 || *dp != '.') {
			char *q = strstr(tmp, dp);
			if (q) { *q = '.'; memmove(q + 1, q + dn, strlen(q + dn) + 1); }
		}
	}
	const char *s = tmp; int neg = 0;
	if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
	char digits[24]; int nd = 0;
	digits[nd++] = *s++;
	if (*s == '.') { s++; while (*s >= '0' && *s <= '9') digits[nd++] = *s++; }
	int E = 0;
	if (*s == 'e' || *s == 'E') { s++; int es = 1; if (*s == '-') { es = -1; s++; } else if (*s == '+') s++; while (*s >= '0' && *s <= '9') { E = E * 10 + (*s - '0'); s++; } E *= es; }
	int pointPos = E + 1;
	char *o = out; if (neg) *o++ = '-';
	if (pointPos <= 0) { *o++ = '0'; *o++ = '.'; for (int z = 0; z < -pointPos; z++) *o++ = '0'; for (int k = 0; k < nd; k++) *o++ = digits[k]; }
	else if (pointPos >= nd) { for (int k = 0; k < nd; k++) *o++ = digits[k]; for (int z = 0; z < pointPos - nd; z++) *o++ = '0'; }
	else { for (int k = 0; k < pointPos; k++) *o++ = digits[k]; *o++ = '.'; for (int k = pointPos; k < nd; k++) *o++ = digits[k]; }
	return (size_t)(o - out);
}
size_t shcl_datetime_str(const shcl_datetime *dt, char *out) {
	// Every field is public, so a hand-built struct can have values parsing
	// never yields (a -1 sentinel, epoch seconds in sec): render whole into a
	// worst-case local buffer (~109 bytes), then clamp the copy to the
	// documented SHCL_DT_BUF. Parsed values stay under the clamp (<= 56 with
	// the frac cap), so their output is unchanged.
	char b[128];
	char *o = b;
	if (dt->has_date) { o += snprintf(o, sizeof b, "%04d-%02u-%02u", dt->year, dt->month, dt->day); if (dt->has_time) *o++ = 'T'; }
	if (dt->has_time) {
		o += snprintf(o, (size_t)(b + sizeof b - o), "%02u:%02u", dt->hour, dt->minute);
		if (dt->has_second) o += snprintf(o, (size_t)(b + sizeof b - o), ":%02u", dt->second);
		if (dt->has_frac) {
			// frac keeps its own cap: the fixed parts plus 30 digits stay
			// inside the clamp for every parsed value.
			size_t fn = dt->frac.n > 30 ? 30 : dt->frac.n;
			*o++ = '.'; memcpy(o, dt->frac.p, fn); o += fn;
		}
	}
	if (dt->zone == SHCL_ZONE_UTC) *o++ = 'Z';
	else if (dt->zone == SHCL_ZONE_OFFSET) {
		// widen before negating: INT32_MIN has no 32-bit negation
		long long off = dt->off_min; char sign = off < 0 ? '-' : '+'; long long ao = off < 0 ? -off : off;
		o += snprintf(o, (size_t)(b + sizeof b - o), "%c%02lld:%02lld", sign, ao / 60, ao % 60);
	}
	size_t n = (size_t)(o - b);
	if (n > SHCL_DT_BUF) n = SHCL_DT_BUF;
	memcpy(out, b, n);
	return n;
}
int shcl_status_code(shcl_status s) {
	switch (s) { case SHCL_GOOD: return 0; case SHCL_EMPTY: return 2; case SHCL_NOT_FOUND: return 3; case SHCL_BAD_TYPE: return 4; case SHCL_MULTIPLE: return 5; case SHCL_BAD_PATH: return 1; }
	return 1;
}
const char *shcl_status_name(shcl_status s) {
	switch (s) { case SHCL_GOOD: return "Good"; case SHCL_EMPTY: return "Empty"; case SHCL_NOT_FOUND: return "NotFound"; case SHCL_BAD_TYPE: return "BadType"; case SHCL_MULTIPLE: return "Multiple"; case SHCL_BAD_PATH: return "BadPath"; }
	return "Good";
}
int shcl_status_ok(shcl_status s) { return s == SHCL_GOOD || s == SHCL_EMPTY; }
const char *shcl_severity_name(shcl_severity s) { return s == SHCL_SEV_HINT ? "Hint" : "Error"; }
char *shcl_format_diagnostic(size_t line, shcl_severity sev, const char *code, shcl_str message, size_t *len) {
	/* V096 and V097 are about generation as a whole and V099 a schema that
	   did not load, all line 0, which is no schema line. */
	const char *space = (strncmp(code, "V09", 3) == 0 && strcmp(code, "V096") != 0 && strcmp(code, "V097") != 0
		&& strcmp(code, "V099") != 0) ? "schema line" : "line";
	char head[64];
	int hn = snprintf(head, sizeof head, "%s %zu: %s: ", space, line, shcl_severity_name(sev));
	if (hn < 0 || (size_t)hn >= sizeof head) hn = 0;
	size_t cn = strlen(code), n = (size_t)hn + cn + (message.n ? 1 + message.n : 0);
	char *out = (char *)malloc(n + 1);
	if (!out) { SHCL_OOM(); abort(); }
	memcpy(out, head, (size_t)hn);
	memcpy(out + (size_t)hn, code, cn);
	if (message.n) {
		out[(size_t)hn + cn] = ' ';
		memcpy(out + (size_t)hn + cn + 1, message.p, message.n);
	}
	out[n] = 0;
	if (len) *len = n;
	return out;
}
const char *shcl_value_kind_name(shcl_value_kind k) {
	switch (k) { case SHCL_KIND_EMPTY: return "Empty"; case SHCL_KIND_SCALAR: return "Scalar"; case SHCL_KIND_ARRAY: return "Array"; case SHCL_KIND_RAW: return "Raw"; }
	return "Unknown";
}
const char *shcl_set_status_name(shcl_set_status s) {
	switch (s) {
	case SHCL_SET_OK: return "Ok";
	case SHCL_SET_BAD_PATH: return "BadPath";
	case SHCL_SET_VALUE_IN_PATH: return "ValueInPath";
	case SHCL_SET_WILDCARD: return "Wildcard";
	case SHCL_SET_NO_SUCH_INDEX: return "NoSuchIndex";
	case SHCL_SET_TOO_DEEP: return "TooDeep";
	case SHCL_SET_MULTIPLE: return "Multiple";
	case SHCL_SET_UNDER_ARRAY: return "UnderArray";
	case SHCL_SET_HAS_CHILDREN: return "HasChildren";
	case SHCL_SET_NOT_FINITE: return "NotFinite";
	case SHCL_SET_BAD_DATETIME: return "BadDateTime";
	case SHCL_SET_BAD_RAW_INFO: return "BadRawInfo";
	case SHCL_SET_BAD_RAW_BODY: return "BadRawBody";
	case SHCL_SET_BAD_COMMENT: return "BadComment";
	case SHCL_SET_NOT_ONE_VALUE: return "NotOneValue";
	case SHCL_SET_NOT_UTF8: return "NotUtf8";
	case SHCL_SET_OUT_OF_RANGE: return "OutOfRange";
	case SHCL_SET_NO_READ_BACK: return "NoReadBack";
	case SHCL_SET_RAW_BLOCK: return "RawBlock";
	}
	return "Unknown";
}
int shcl_parse_datetime(const char *text, size_t tlen, shcl_datetime *out) {
	/* Its own arena: the internal call splits the text into temporaries, and a
	   standalone caller has no document to lend one. Freed before returning, so
	   nothing here outlives the call. */
	ShclArena a = {0, 0, 0, 0, 0};
	ShclStr t; t.p = text; t.n = tlen;
	shcl_datetime got;
	int ok = parse_datetime(&a, t, &got);
	arena_free(&a);
	if (ok) *out = got;
	return ok;
}
/* shcl_format_value and shcl_format_array: the setter's own path, the same
   element, emitter and read-back check. A cell when array is 0, from texts[0]
   alone. There's no document to lend an arena, so it has its own, given back
   before the hook on an allocation failure, as restamp_text's are. */
static char *w_format(int array, const char *const *texts, const size_t *lens, size_t n, size_t *out_len) {
	if (out_len) *out_len = 0;
	SHCL_VOLATILE_OWNER_BEGIN
	ShclMigrateOwn *volatile own = (ShclMigrateOwn *)calloc(1, sizeof *own);
	if (!own) arena_panic(NULL);
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		ShclMigrateOwn *bad = own;
		arena_free(&bad->a); arena_free(&bad->sc); free(bad);
		arena_panic(NULL);
	}
	arena_guard(&own->a, &panic);
	ShclStr *ins = (ShclStr *)arena_alloc(&own->a, (n ? n : 1) * sizeof(ShclStr));
	for (size_t i = 0; i < n; i++) { ins[i].p = texts[i] ? texts[i] : ""; ins[i].n = lens[i]; ins[i] = s_dup(&own->a, ins[i]); }
	ShclValue v = array ? w_array(&own->a, ins, n) : w_cell1(&own->a, ins[0]);
	ShclStr t;
	char *out = NULL;
	if (value_reads_back(&own->a, &v) && emit_value_text(&own->a, &v, &t)) {
		out = (char *)malloc(t.n + 1);
		if (!out) longjmp(panic, 1);
		if (t.n) memcpy(out, t.p, t.n);
		out[t.n] = 0;
		if (out_len) *out_len = t.n;
	}
	ShclMigrateOwn *done = own;
	arena_free(&done->a); arena_free(&done->sc); free(done);
	return out;
}
char *shcl_format_value(const char *text, size_t len, size_t *out_len) {
	return w_format(0, &text, &len, 1, out_len);
}
char *shcl_format_array(const char *const *texts, const size_t *lens, size_t n, size_t *out_len) {
	return w_format(1, texts, lens, n, out_len);
}

int shcl_strictness_from_arg(const char *s, size_t n, shcl_strictness *out) {
	char buf[16]; if (n >= sizeof buf) return 0;
	for (size_t i = 0; i < n; i++) { unsigned char c = (unsigned char)s[i]; buf[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c; }
	buf[n] = '\0';
	if (!strcmp(buf, "loose") || !strcmp(buf, "1")) { *out = SHCL_LOOSE; return 1; }
	if (!strcmp(buf, "standard") || !strcmp(buf, "2")) { *out = SHCL_STANDARD; return 1; }
	if (!strcmp(buf, "strict") || !strcmp(buf, "3")) { *out = SHCL_STRICT; return 1; }
	return 0;
}

shcl_doc *shcl_parse(const char *text, size_t len) { return do_parse(text, len, SHCL_STANDARD, 0, 0, 0, 0, NULL); }
shcl_doc *shcl_parse_with(const char *text, size_t len, shcl_strictness s) { return do_parse(text, len, s, 0, 0, 0, 0, NULL); }
/* Parse with resource caps beside the strictness, for input the consumer does
   not control: a document amplifies to many times its byte size in memory, so
   a size cap alone cannot bound what a load allocates. max_nodes stops the
   parse once a line takes the count past it - one E020 error on the first
   line not parsed, and the unparsed remainder counts as lost so a save cannot
   silently truncate. The count is the nodes built plus the comment lines and
   kept lines held, since each costs about what a node does.
   max_elements refuses any line whose array would hold more elements (E021,
   that line alone is skipped). 0 disables a cap, making this shcl_parse_with.
   Both caps are parse-time only; the write API is the consumer's own
   arithmetic. A cap diagnostic is an error, so shcl_error_count answers
   whether a Strict load would have failed; the parsed part stays readable. */
shcl_doc *shcl_parse_limited(const char *text, size_t len, shcl_strictness s, size_t max_nodes, size_t max_elements, size_t max_diags) { return do_parse(text, len, s, max_nodes, max_elements, max_diags, 0, NULL); }
void shcl_free(shcl_doc *d) { if (!d) return; shcl_free(d->probe_doc); free(d->nodes.data); free(d->kept_near); free(d->read_text); free(d->saved_text); arena_free(&d->arena); arena_free(&d->scratch); arena_free(&d->reads); arena_free(&d->index_arena); arena_free(&d->gen_faults); free(d); }
void shcl_reads_release(shcl_doc *d) { if (d) arena_reset(&d->reads); }
void shcl_compact(shcl_doc *d) {
	if (!d) return;
	/* The copy is off the frame, so the recovery point can give it back: a
	   longjmping SHCL_OOM skips this frame, and every cut-short compaction
	   used to keep the half-built copy for good (20260918b item 22). */
	SHCL_VOLATILE_OWNER_BEGIN
	shcl_doc *volatile fresh = shcl_new();
	if (!fresh) return;
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		shcl_doc *bad = fresh;
		bad->probe_doc = NULL; // d's, never the copy's to free
		shcl_free(bad);
		doc_guard(d, NULL);
		return; // d is left as it was, as the header says
	}
	shcl_doc *n = fresh;
	doc_guard(n, &panic);
	doc_guard(d, &panic);
	ShclArena *a = &n->arena;
	// The tree, root's own trivia included, then everything the load recorded
	// that a save or a strict gate reads off the document.
	const ShclNode *root = &d->nodes.data[ROOT];
	NODE(n, ROOT).blank_before = root->blank_before;
	if (root->trivia) NODE(n, ROOT).trivia = w_clone_trivia(a, root->trivia);
	for (size_t i = 0; i < root->children.len; i++) {
		size_t c = w_clone_subtree(n, d, root->children.data[i], ROOT, 0);
		ShclVecSize_push(a, &NODE(n, ROOT).children, c);
	}
	/* Whole, so a generation fault stays one and the next shcl_generate still
	   drops it (20260926 item 6). */
	for (size_t i = 0; i < d->diags.len; i++) {
		ShclDiag dg = d->diags.data[i];
		dg.message = s_dup(a, dg.message);
		ShclVecDiag_push(a, &n->diags, dg);
	}
	for (size_t i = 0; i < d->orphans.len; i++) ShclVecLead_push(a, &n->orphans, lead_copy(a, &d->orphans.data[i]));
	for (size_t i = 0; i < d->ends.len; i++) ShclVecSize_push(a, &n->ends, d->ends.data[i]);
	n->has_source = d->has_source;
	if (d->has_source) n->source = s_dup(a, d->source);
	n->strictness = d->strictness;
	n->lost = d->lost;
	n->newer = d->newer;
	n->kept_owed = d->kept_owed;
	n->kept = d->kept;
	n->arrays = d->arrays;
	n->bracketed = d->bracketed;
	n->probe_doc = d->probe_doc;
	/* Every node has a new number, so what the last settle recorded names
	   the wrong ones. The copy already cost the document. Before the swap,
	   where a failed allocation still leaves d as it was (20260926 item 3). */
	settle_kept(n);
	doc_guard(n, NULL);
	doc_guard(d, NULL);
	// Swap the rebuilt document in and give the old storage back. The loaded
	// file's record moves with it, past the last step that can fail, since the
	// recovery above frees the copy.
	n->read_text = d->read_text; n->read_len = d->read_len; n->saved_text = d->saved_text; n->saved_len = d->saved_len;
	n->read_mtime = d->read_mtime; n->has_mtime = d->has_mtime; n->older = d->older; n->layer_old = d->layer_old;
	shcl_doc old = *d;
	*d = *n;
	free(n);
	free(old.nodes.data); free(old.kept_near); arena_free(&old.arena); arena_free(&old.scratch); arena_free(&old.reads); arena_free(&old.index_arena); arena_free(&old.gen_faults);
}
int shcl_strict_failed(const shcl_doc *d) {
	if (d->strictness != SHCL_STRICT) return 0;
	for (size_t i = 0; i < d->diags.len; i++) if (d->diags.data[i].sev == SHCL_SEV_ERROR) return 1;
	return 0;
}
shcl_strictness shcl_strictness_of(const shcl_doc *d) { return d->strictness; }
size_t shcl_diag_count(const shcl_doc *d) { return d->diags.len; }
size_t shcl_diag_line(const shcl_doc *d, size_t i) { return d->diags.data[i].line; }
shcl_severity shcl_diag_severity(const shcl_doc *d, size_t i) { return d->diags.data[i].sev; }
shcl_str shcl_diag_message(const shcl_doc *d, size_t i) { return d->diags.data[i].message; }
const char *shcl_diag_code(const shcl_doc *d, size_t i) { return d->diags.data[i].code; }

// --- Validator: schema-as-SHCL ----------------------------------------------
// The schema is an ordinary parsed document: a flat list of `field: <path>`
// instances whose children are the constraints (closed vocabulary - see
// spec.md "Schema validation"). Validation reuses the accessor's path scan and
// the typed coercions, so document strictness composes for free. Schema faults
// (V09x) come first and the surviving constraints still check the document;
// the unknown-field sweep skips only when a fault cost a path spelling. One
// line-number space per result.
// Everything (scratch and results) lives in the validation's own arena.

/* scratch: v_unknown's suggestion workspace. On the validation rather than in
   that frame so an allocation failure, which unwinds past it, can free it. */
struct shcl_validation { ShclArena arena, scratch; ShclVecDiag diags; };

static const char *v_schema_types[] = {
	"int", "float", "bool", "string", "datetime", "raw", "duration", "size",
	"int-array", "float-array", "bool-array", "string-array", "datetime-array",
};

typedef enum { ALLOW_INTS, ALLOW_FLOATS, ALLOW_BOOLS, ALLOW_DATES, ALLOW_STRINGS } ShclAllowKind;

typedef struct {
	ShclStr path; // as written in the schema; message text only
	ShclVecSeg segs;
	const char *ty; // member of v_schema_types; NULL = untyped
	int required;
	int has_allowed; ShclAllowKind akind; size_t a_n;
	int64_t *a_ints; double *a_floats; int *a_bools; shcl_datetime *a_dates; ShclStr *a_strs;
	int has_min_i, has_max_i, has_min_f, has_max_f;
	int64_t min_i, max_i; double min_f, max_f;
	/* duration and size: the unit a bare number takes when the field name
	   gives none, base 10 for KB to TB, and the bounds as the schema wrote
	   them, since min_i and max_i hold them in milliseconds or bytes. */
	shcl_duration_unit unit_d; shcl_size_unit unit_s; int decimal;
	ShclStr min_text, max_text;
	int has_repeat; uint64_t rep_lo, rep_hi;
	int reopen;                 // H002 suppressor only; validation ignores it
	ShclStr inherits;           // fragment mounted at this path (subtree shape); .n == 0 = none
	size_t inherits_line; // schema line of the `inherits` key, for V095
	// Generator-only (`shcl init`): validation ignores both. has_* gates them.
	int has_desc; ShclStr desc;
	int has_default; ShclStr default_text;
} ShclVCons;
// codeql[cpp/large-parameter] DEFINE_VEC's push takes its element by value, for every type
DEFINE_VEC(ShclVecVCons, ShclVCons)

// An interpreted schema: the top-level constraints plus the named fragments
// their `inherits` keys can mount.
typedef struct { ShclStr name; ShclVecVCons fields; } ShclVFrag;
DEFINE_VEC(ShclVecVFrag, ShclVFrag)
// paths_complete: 0 when a fault cost the schema a path spelling (unreadable
// `field:` path, or a mount naming no declared fragment). Key-level faults
// keep their entry's chain, so only these two classes can turn declared
// fields into false unknowns - the sweep runs unless one of them happened.
/* fmap: fragment name -> index in frags. The other three bindings hold their
   fragments in a map; a linear scan here made the duplicate check quadratic in
   the fragment count, and every mount pays it again. */
typedef struct { ShclVecVCons cons; ShclVecVFrag frags; ShclCMap fmap; int paths_complete; } ShclVSchemaDef;

static size_t v_frag_index(const ShclVSchemaDef *def, ShclStr name) {
	uint64_t h = cmap_hash(name, s_empty());
	for (ShclCMapEnt *e = cmap_first(&def->fmap, h); e; e = cmap_next(e, h))
		if (s_eq(def->frags.data[e->val].name, name)) return e->val;
	return SIZE_MAX;
}

static const ShclVecVCons *v_frag_get(const ShclVSchemaDef *def, ShclStr name) {
	size_t i = v_frag_index(def, name);
	return i == SIZE_MAX ? NULL : &def->frags.data[i].fields;
}

static void v_diag(ShclArena *a, ShclVecDiag *out, size_t line, const char *code, ShclStr msg) {
	ShclDiag dg; dg.line = line; dg.sev = SHCL_SEV_ERROR; dg.message = msg; dg.code = code; dg.generated = 0;
	ShclVecDiag_push(a, out, dg);
}
static ShclStr v_msgz(ShclArena *a, const char *z) { ShclStr s; s.p = z; s.n = strlen(z); return s_dup(a, s); }
/* Schema text for a diagnostic or a generated comment: a path or a type as the
   schema wrote it, kept to one line, with what fmt escapes shown its way. A ◉
   stays as written, since in a path it is the path's own escape. */
static ShclStr schema_text(ShclArena *a, ShclStr s) {
	ShclSB b = {0, 0, 0};
	v_put_shown(a, &b, s, escape_mark);
	return sb_S(&b);
}
// The tail of every V090, which points a program's own key at `meta`.
#define V_META_HINT "; a program's own keys go under a field's 'meta'"
static ShclStr v_msg3(ShclArena *a, const char *pre, ShclStr mid, const char *post) {
	ShclSB s = {0, 0, 0};
	sb_puts(a, &s, pre); sb_putS(a, &s, mid); sb_puts(a, &s, post);
	return sb_S(&s);
}
static ShclStr v_msg_key(ShclArena *a, const char *key) {
	ShclSB s = {0, 0, 0};
	sb_puts(a, &s, "bad schema constraint '"); sb_puts(a, &s, key); sb_puts(a, &s, "'");
	return sb_S(&s);
}

// One scalar constraint value, or 0.
static int v_single_text(const ShclValue *v, ShclStr *out) {
	if (v->kind != V_CELL) return 0;
	*out = v->els[0].text;
	return 1;
}

/* Two datetimes naming the same moment, whatever the spelling. The struct
   mirrors what was written, so 12:00:00Z and 12:00:00+00:00 are different values
   field by field while naming one time, and 12:00:00 and 12:00:00.0 differ only
   in written precision. A (value) selector matches on text, but an allowed set
   is about the value, so it compares here. An absent zone is local and matches
   no zone at all - that is the one spelling difference that is a real
   difference. */
static ShclStr v_frac_key(ShclStr f) {
	while (f.n && f.p[f.n - 1] == '0') f.n--;
	return f;
}
/* Days since 1970-01-01 for a civil date, negative before it. */
static int64_t v_days_from_civil(int32_t y, uint32_t m, uint32_t d) {
	int64_t yy = m <= 2 ? (int64_t)y - 1 : (int64_t)y;
	int64_t era = (yy >= 0 ? yy : yy - 399) / 400;
	int64_t yoe = yy - era * 400;
	int64_t doy = (153 * (int64_t)((m + 9) % 12) + 2) / 5 + (int64_t)d - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}
/* A zoned value as an instant: the written clock less its offset, the date
   carrying the day wrap. A time alone lives on a 24-hour cycle. */
static int64_t v_moment_minutes(const shcl_datetime *x, int32_t off) {
	int64_t hm = (x->has_time ? (int64_t)x->hour * 60 + x->minute : 0) - off;
	if (x->has_date) return v_days_from_civil(x->year, x->month, x->day) * 1440 + hm;
	return ((hm % 1440) + 1440) % 1440;
}
static int v_same_moment(const shcl_datetime *x, const shcl_datetime *y) {
	if (x->has_date != y->has_date || x->has_time != y->has_time) return 0;
	if (x->has_time && (x->has_second != y->has_second || (x->has_second && x->second != y->second))) return 0;
	{
		ShclStr a; a.p = x->has_frac ? x->frac.p : ""; a.n = x->has_frac ? x->frac.n : 0;
		ShclStr b; b.p = y->has_frac ? y->frac.p : ""; b.n = y->has_frac ? y->frac.n : 0;
		if (!s_eq(v_frac_key(a), v_frac_key(b))) return 0;
	}
	{
		int xh = x->zone != SHCL_ZONE_NONE, yh = y->zone != SHCL_ZONE_NONE;
		if (xh != yh) return 0;
		if (!xh) {
			if (x->has_date && (x->year != y->year || x->month != y->month || x->day != y->day)) return 0;
			if (x->has_time && (x->hour != y->hour || x->minute != y->minute)) return 0;
			return 1;
		}
		int xo = x->zone == SHCL_ZONE_OFFSET ? x->off_min : 0;
		int yo = y->zone == SHCL_ZONE_OFFSET ? y->off_min : 0;
		return v_moment_minutes(x, xo) == v_moment_minutes(y, yo);
	}
}

// One `field:` instance (top-level or inside a fragment) -> a constraint into
// *out. Zero return = faults were reported and the constraint is dropped.
static int v_parse_field(ShclArena *a, shcl_doc *schema, size_t f, ShclVecDiag *faults, ShclVCons *out) {
	ShclNode *node = &NODE(schema, f);
	ShclStr path;
	if (!v_single_text(&node->value, &path)) {
		v_diag(a, faults, node->line, "V093", v_msgz(a, "bad schema path"));
		return 0;
	}
	ShclPathScan ps = scan_lookup(a, path);
	if (!ps.ok && s_eq(ps.err, s_lit(BRACKET_LOOKUP))) {
		v_diag(a, faults, node->line, "V093", v_msg3(a, "bad schema path: ", schema_text(a, path), "; " BRACKET_LOOKUP));
		return 0;
	}
	if (!ps.ok || ps.has_value) {
		v_diag(a, faults, node->line, "V093", v_msg3(a, "bad schema path: ", schema_text(a, path), ""));
		return 0;
	}
	ShclVCons c; memset(&c, 0, sizeof c);
	c.path = path; c.segs = ps.segs;
	// Deferred so `min: 1` may precede `type: int` in the file.
	int required = -1;
	int reopen_seen = 0;
	size_t allowed_at = (size_t)-1, min_at = (size_t)-1, max_at = (size_t)-1, default_at = (size_t)-1;
	size_t unit_at = (size_t)-1, decimal_key_at = (size_t)-1;
	ShclVecSize kids = NODE(schema, f).children;
	for (size_t ki = 0; ki < kids.len; ki++) {
		ShclNode *kid = &NODE(schema, kids.data[ki]);
		if (v_is_empty(&kid->value)) continue; // dangling key: treated as absent
		if (s_eq(kid->name, s_lit("type"))) {
			ShclStr t;
			int ok = v_single_text(&kid->value, &t);
			const char *canon = NULL;
			if (ok) {
				ShclStr low = ascii_lower(a, t);
				for (size_t x = 0; x < sizeof v_schema_types / sizeof v_schema_types[0]; x++)
					if (s_eq(low, s_lit(v_schema_types[x]))) { canon = v_schema_types[x]; break; }
				if (canon) {
					if (c.ty) v_diag(a, faults, kid->line, "V092", v_msg_key(a, "type"));
					else c.ty = canon;
				} else {
					v_diag(a, faults, kid->line, "V091", v_msg3(a, "unknown schema type '", schema_text(a, low), "'"));
				}
			} else {
				v_diag(a, faults, kid->line, "V092", v_msg_key(a, "type"));
			}
		} else if (s_eq(kid->name, s_lit("required"))) {
			ShclStr t; int b = 0;
			int ok = v_single_text(&kid->value, &t) && parse_bool_text(a, t, SHCL_STANDARD, &b);
			if (ok && required < 0) required = b;
			else v_diag(a, faults, kid->line, "V092", v_msg_key(a, "required"));
		} else if (s_eq(kid->name, s_lit("reopen"))) {
			/* Consumed by the H002 suppressor; validation itself ignores it,
			   but a bad value still faults so a typo cannot silently disavow
			   nothing. */
			ShclStr t; int b = 0;
			int ok = v_single_text(&kid->value, &t) && parse_bool_text(a, t, SHCL_STANDARD, &b);
			if (ok && !reopen_seen) { reopen_seen = 1; c.reopen = b; }
			else v_diag(a, faults, kid->line, "V092", v_msg_key(a, "reopen"));
		} else if (s_eq(kid->name, s_lit("allowed"))) {
			if ((kid->value.kind == V_CELL || (kid->value.kind == V_ARRAY && kid->value.nels)) && allowed_at == (size_t)-1) allowed_at = kids.data[ki];
			else v_diag(a, faults, kid->line, "V092", v_msg_key(a, "allowed"));
		} else if (s_eq(kid->name, s_lit("min"))) {
			if (kid->value.kind == V_CELL && min_at == (size_t)-1) min_at = kids.data[ki];
			else v_diag(a, faults, kid->line, "V092", v_msg_key(a, "min"));
		} else if (s_eq(kid->name, s_lit("max"))) {
			if (kid->value.kind == V_CELL && max_at == (size_t)-1) max_at = kids.data[ki];
			else v_diag(a, faults, kid->line, "V092", v_msg_key(a, "max"));
		} else if (s_eq(kid->name, s_lit("unit"))) {
			if (kid->value.kind == V_CELL && unit_at == (size_t)-1) unit_at = kids.data[ki];
			else v_diag(a, faults, kid->line, "V092", v_msg_key(a, "unit"));
		} else if (s_eq(kid->name, s_lit("decimal"))) {
			ShclStr t; int b = 0;
			int ok = v_single_text(&kid->value, &t) && parse_bool_text(a, t, SHCL_STANDARD, &b);
			if (ok && decimal_key_at == (size_t)-1) { decimal_key_at = kids.data[ki]; c.decimal = b; }
			else v_diag(a, faults, kid->line, "V092", v_msg_key(a, "decimal"));
		} else if (s_eq(kid->name, s_lit("repeat"))) {
			/* A schema value's elements: a scalar's one, or an array's. */
			int listed = kid->value.kind == V_CELL || kid->value.kind == V_ARRAY;
			if (listed && !c.has_repeat && (kid->value.nels == 1 || kid->value.nels == 2)) {
				uint64_t lo, hi;
				if (parse_u64(kid->value.els[0].text, &lo) && parse_u64(kid->value.els[kid->value.nels - 1].text, &hi) && lo <= hi) {
					c.has_repeat = 1; c.rep_lo = lo; c.rep_hi = hi;
				} else {
					v_diag(a, faults, kid->line, "V092", v_msg_key(a, "repeat"));
				}
			} else {
				v_diag(a, faults, kid->line, "V092", v_msg_key(a, "repeat"));
			}
		} else if (s_eq(kid->name, s_lit("inherits"))) {
			ShclStr t;
			if (v_single_text(&kid->value, &t) && t.n && c.inherits.n == 0) {
				c.inherits = t; c.inherits_line = kid->line;
			} else {
				v_diag(a, faults, kid->line, "V092", v_msg_key(a, "inherits"));
			}
		} else if (s_eq(kid->name, s_lit("desc"))) {
			// Generator-only (`shcl init`); validation ignores it. First wins.
			// The comment is prose, so an array's elements are all taken, kept
			// as written.
			if (!c.has_desc && (kid->value.kind == V_CELL || kid->value.kind == V_ARRAY)) {
				ShclSB s = {0, 0, 0};
				for (size_t x = 0; x < kid->value.nels; x++) { if (x) sb_puts(a, &s, ", "); sb_putS(a, &s, kid->value.els[x].text); }
				c.has_desc = 1; c.desc = sb_S(&s);
			}
		} else if (s_eq(kid->name, s_lit("default"))) {
			if (!c.has_default) {
				if (kid->value.kind == V_CELL || kid->value.kind == V_ARRAY) {
					c.has_default = 1; emit_value_text(a, &kid->value, &c.default_text);
				}
				default_at = kids.data[ki];
			}
		} else if (s_eq(kid->name, s_lit("meta"))) {
			// A program's own data. shcl reads none of it, the lines under it
			// included.
		} else {
			v_diag(a, faults, kid->line, "V090", v_msg3(a, "unknown schema key '", diag_name(a, kid->name), "'" V_META_HINT));
		}
	}
	c.required = required > 0;
	/* A raw block has no inline spelling, so a `default` that is one cannot
	   reach a generated line - it used to be dropped and the field emitted with
	   no value at all - and a `default` under `type: raw` goes out inline and
	   then fails its own type check. */
	if (default_at != (size_t)-1) {
		const ShclNode *dkid = &schema->nodes.data[default_at];
		int raw_typed = c.ty && !strcmp(c.ty, "raw");
		if (dkid->value.kind == V_RAW || (raw_typed && c.has_default))
			v_diag(a, faults, dkid->line, "V092", v_msg_key(a, "default"));
	}
	const char *base = c.ty ? c.ty : "string";
	size_t blen = strlen(base);
	if (blen > 6 && memcmp(base + blen - 6, "-array", 6) == 0) {
		// Base kind name, without the -array suffix (still a literal member).
		for (size_t x = 0; x < sizeof v_schema_types / sizeof v_schema_types[0]; x++)
			if (strlen(v_schema_types[x]) == blen - 6 && memcmp(v_schema_types[x], base, blen - 6) == 0) { base = v_schema_types[x]; break; }
	}
	int is_duration = strcmp(base, "duration") == 0, is_size = strcmp(base, "size") == 0;
	/* `unit` and `decimal` belong to the types that read a bare number in
	   one, and a unit has to be one that type takes. */
	if (unit_at != (size_t)-1) {
		ShclNode *kid = &NODE(schema, unit_at);
		ShclStr t = kid->value.els[0].text;
		if (is_duration) c.unit_d = shcl_duration_unit_from_spelling(t.p, t.n);
		if (is_size) c.unit_s = shcl_size_unit_from_spelling(t.p, t.n);
		if (c.unit_d == SHCL_DURATION_NONE && c.unit_s == SHCL_SIZE_NONE) v_diag(a, faults, kid->line, "V092", v_msg_key(a, "unit"));
	}
	if (decimal_key_at != (size_t)-1 && !is_size) {
		v_diag(a, faults, NODE(schema, decimal_key_at).line, "V092", v_msg_key(a, "decimal"));
		c.decimal = 0;
	}
	if (allowed_at != (size_t)-1) {
		ShclNode *kid = &NODE(schema, allowed_at);
		ShclElement *els = kid->value.els; size_t n = kid->value.nels;
		// Schema values are read at Standard; only the document's values
		// coerce at the document's strictness.
		int ok = 1;
		c.a_n = n;
		if (strcmp(base, "int") == 0) {
			c.akind = ALLOW_INTS;
			c.a_ints = (int64_t *)arena_alloc(a, (n ? n : 1) * sizeof(int64_t));
			for (size_t x = 0; x < n && ok; x++) ok = parse_int_text(a, &els[x], SHCL_STANDARD, &c.a_ints[x]);
		} else if (strcmp(base, "float") == 0) {
			c.akind = ALLOW_FLOATS;
			c.a_floats = (double *)arena_alloc(a, (n ? n : 1) * sizeof(double));
			for (size_t x = 0; x < n && ok; x++) ok = parse_float_text(a, &els[x], SHCL_STANDARD, &c.a_floats[x]);
		} else if (strcmp(base, "bool") == 0) {
			c.akind = ALLOW_BOOLS;
			c.a_bools = (int *)arena_alloc(a, (n ? n : 1) * sizeof(int));
			for (size_t x = 0; x < n && ok; x++) ok = parse_bool_text(a, els[x].text, SHCL_STANDARD, &c.a_bools[x]);
		} else if (strcmp(base, "datetime") == 0) {
			c.akind = ALLOW_DATES;
			c.a_dates = (shcl_datetime *)arena_alloc(a, (n ? n : 1) * sizeof(shcl_datetime));
			for (size_t x = 0; x < n && ok; x++) ok = parse_datetime(a, els[x].text, &c.a_dates[x]);
		} else if (strcmp(base, "raw") == 0 || is_duration || is_size) {
			/* A raw body has no element space to enumerate, and a duration or
			   size is bounded with min and max rather than listed. */
			ok = 0;
		} else {
			c.akind = ALLOW_STRINGS;
			c.a_strs = (ShclStr *)arena_alloc(a, (n ? n : 1) * sizeof(ShclStr));
			for (size_t x = 0; x < n; x++) c.a_strs[x] = els[x].text;
		}
		if (ok) c.has_allowed = 1;
		else v_diag(a, faults, kid->line, "V092", v_msg_key(a, "allowed"));
	}
	for (int mm = 0; mm < 2; mm++) {
		int is_min = mm == 0;
		size_t at = is_min ? min_at : max_at;
		if (at == (size_t)-1) continue;
		ShclNode *kid = &NODE(schema, at);
		const ShclElement *el = &kid->value.els[0];
		const char *key = is_min ? "min" : "max";
		if (strcmp(base, "int") == 0) {
			int64_t v;
			if (parse_int_text(a, el, SHCL_STANDARD, &v)) {
				if (is_min) { c.has_min_i = 1; c.min_i = v; }
				else { c.has_max_i = 1; c.max_i = v; }
			} else v_diag(a, faults, kid->line, "V092", v_msg_key(a, key));
		} else if (strcmp(base, "float") == 0) {
			double v;
			if (parse_float_text(a, el, SHCL_STANDARD, &v)) {
				if (is_min) { c.has_min_f = 1; c.min_f = v; }
				else { c.has_max_f = 1; c.max_f = v; }
			} else v_diag(a, faults, kid->line, "V092", v_msg_key(a, key));
		} else if (is_duration || is_size) {
			/* Read the way the document's value is: its own unit, then the
			   field name's, then the schema's `unit`. A path that ends in `*`
			   has no one name to give it. */
			ShclStr name = s_empty();
			if (c.segs.len > 0 && !c.segs.data[c.segs.len - 1].star) name = c.segs.data[c.segs.len - 1].name;
			shcl_duration_unit bare_d = name_duration_unit(name);
			if (bare_d == SHCL_DURATION_NONE) bare_d = c.unit_d;
			shcl_size_unit bare_s = name_size_unit(name);
			if (bare_s == SHCL_SIZE_NONE) bare_s = c.unit_s;
			int64_t v; unsigned units; shcl_duration_unit first; shcl_size_unit vu;
			int ok = is_duration ? parse_duration_text(el->text, bare_d, &v, &units, &first)
				: parse_size_text(el->text, bare_s, c.decimal, &v, &vu);
			if (ok) {
				if (is_min) { c.has_min_i = 1; c.min_i = v; c.min_text = el->text; }
				else { c.has_max_i = 1; c.max_i = v; c.max_text = el->text; }
			} else v_diag(a, faults, kid->line, "V092", v_msg_key(a, key));
		} else {
			v_diag(a, faults, kid->line, "V092", v_msg_key(a, key));
		}
	}
	/* A lower bound above the upper one admits nothing, so every value fails
	   twice and the schema, not the config, is what has to change. Reported at
	   the max line. The range goes, not the field: a key-level fault keeps its
	   entry, so the path still legalizes its name chain for the unknown-field
	   sweep, and the document is not told off twice per value for a range it
	   could never have satisfied. */
	if ((c.has_min_i && c.has_max_i && c.min_i > c.max_i)
	    || (c.has_min_f && c.has_max_f && c.min_f > c.max_f)) {
		size_t line = max_at != (size_t)-1 ? NODE(schema, max_at).line : node->line;
		v_diag(a, faults, line, "V092", v_msg_key(a, "max"));
		c.has_min_i = c.has_max_i = c.has_min_f = c.has_max_f = 0;
		c.min_text = c.max_text = s_empty();
	}
	*out = c;
	return 1;
}

// Interpret a parsed schema document into constraints and fragments, plus any
// schema faults (V09x, schema-file lines). Whatever parsed cleanly is kept
// even when faults are present - a broken key drops that key, a broken field
// drops that field - so a caller can still check the document against the
// surviving constraints.
static void v_build_schema(ShclArena *a, shcl_doc *schema, ShclVSchemaDef *def, ShclVecDiag *faults) {
	def->paths_complete = 1;
	ShclVecSize top = NODE(schema, ROOT).children;
	for (size_t fi = 0; fi < top.len; fi++) {
		ShclNode *node = &NODE(schema, top.data[fi]);
		if (s_eq(node->name, s_lit("field"))) {
			ShclVCons c;
			if (v_parse_field(a, schema, top.data[fi], faults, &c)) ShclVecVCons_push(a, &def->cons, c);
			else def->paths_complete = 0;
		} else if (s_eq(node->name, s_lit("fragment"))) {
			ShclStr name;
			if (!v_single_text(&node->value, &name) || name.n == 0) {
				v_diag(a, faults, node->line, "V094", v_msgz(a, "bad schema fragment"));
				continue;
			}
			// Two `fragment` blocks of one name never reach here: the parse
			// merges them into one node and reports H002. Kept as a guard in
			// case that changes, which is why no case pins it.
			if (v_frag_get(def, name)) {
				v_diag(a, faults, node->line, "V094", v_msg3(a, "bad schema fragment '", diag_name(a, name), "': duplicate"));
				continue;
			}
			ShclVFrag fr; fr.name = name; memset(&fr.fields, 0, sizeof fr.fields);
			ShclVecSize kids = NODE(schema, top.data[fi]).children;
			for (size_t ki = 0; ki < kids.len; ki++) {
				const ShclNode *kid = &NODE(schema, kids.data[ki]);
				if (s_eq(kid->name, s_lit("field"))) {
					ShclVCons c;
					if (v_parse_field(a, schema, kids.data[ki], faults, &c)) ShclVecVCons_push(a, &fr.fields, c);
					else def->paths_complete = 0;
				} else {
					ShclSB s = {0, 0, 0};
					sb_puts(a, &s, "bad schema fragment '"); sb_putS(a, &s, diag_name(a, name));
					sb_puts(a, &s, "': unknown key '"); sb_putS(a, &s, diag_name(a, kid->name)); sb_puts(a, &s, "'");
					v_diag(a, faults, kid->line, "V094", sb_S(&s));
				}
			}
			cmap_put(a, &def->fmap, cmap_hash(name, s_empty()), def->frags.len);
			ShclVecVFrag_push(a, &def->frags, fr);
		} else {
			v_diag(a, faults, node->line, "V090", v_msg3(a, "unknown schema key '", diag_name(a, node->name), "'" V_META_HINT));
		}
	}
	// Every mount must name a declared fragment; cycles (self or mutual) are
	// legal - expansion is demand-driven against a finite document.
	for (size_t g = 0; g <= def->frags.len; g++) {
		const ShclVecVCons *list = g == 0 ? &def->cons : &def->frags.data[g - 1].fields;
		for (size_t i = 0; i < list->len; i++) {
			const ShclVCons *c = &list->data[i];
			if (c->inherits.n && !v_frag_get(def, c->inherits)) {
				v_diag(a, faults, c->inherits_line, "V095", v_msg3(a, "unknown schema fragment '", diag_name(a, c->inherits), "'"));
				def->paths_complete = 0;
			}
		}
	}
	// One constraint per line in practice, so line order = file order. Insertion
	// sort keeps equal lines stable (qsort is not stable).
	for (size_t i = 1; i < faults->len; i++) {
		ShclDiag key = faults->data[i];
		size_t j = i;
		while (j > 0 && faults->data[j - 1].line > key.line) { faults->data[j] = faults->data[j - 1]; j--; }
		faults->data[j] = key;
	}
}

// Levenshtein distance over codepoints capped at cap, for the "did you mean"
// prose (never the code): anything past the cap comes back as cap + 1. Only
// the band |i - j| <= cap of the table is computed, so a pair costs linear
// time in the names' length, and a length gap past the cap needs no table at
// all.
static size_t v_edit_distance(ShclArena *a, ShclStr sa, ShclStr sb, size_t cap) {
	ShclCPs ca = decode_cps(a, sa);
	ShclCPs cb = decode_cps(a, sb);
	size_t inf = cap + 1;
	if ((ca.n > cb.n ? ca.n - cb.n : cb.n - ca.n) > cap) return inf;
	size_t *prev = (size_t *)arena_alloc(a, (cb.n + 1) * sizeof(size_t));
	size_t *cur = (size_t *)arena_alloc(a, (cb.n + 1) * sizeof(size_t));
	for (size_t j = 0; j <= cb.n; j++) { prev[j] = j < inf ? j : inf; cur[j] = inf; }
	for (size_t i = 1; i <= ca.n; i++) {
		cur[0] = i < inf ? i : inf;
		size_t lo = i > cap ? i - cap : 1;
		size_t hi = i + cap < cb.n ? i + cap : cb.n;
		if (lo > 1) cur[lo - 1] = inf;
		size_t row_min = cur[0];
		for (size_t j = lo; j <= hi; j++) {
			size_t cost = ca.cp[i - 1] == cb.cp[j - 1] ? 0 : 1;
			size_t m = prev[j] + 1;
			if (cur[j - 1] + 1 < m) m = cur[j - 1] + 1;
			if (prev[j - 1] + cost < m) m = prev[j - 1] + cost;
			if (m > inf) m = inf;
			cur[j] = m;
			if (m < row_min) row_min = m;
		}
		if (hi < cb.n) cur[hi + 1] = inf;
		// No cell in a later row can come back under this row's minimum.
		if (row_min > cap) return inf;
		size_t *t = prev; prev = cur; cur = t;
	}
	return prev[cb.n];
}

/* The legal names under one parent chain, each once, in schema order. Every
   unknown field used to be compared with every sibling, and the list held one
   copy per schema field, so a document whose names all miss cost the schema
   times the document (20260918b item 10). Past the first few queries on a
   chain, each name of up to SHCL_SUGGEST_INDEXED characters is filed under
   every spelling it has with up to two characters deleted. Two names within
   edit distance 2 share such a spelling, so a query checks only the names its
   own spellings find. A longer name keeps the scan, filtered by length. */
typedef struct {
	ShclVecS names;
	ShclCMap seen;
	size_t queries;
	int indexed;
	// One map entry per spelling, naming its list in posts. A list per entry
	// would put each name at the tail of one bucket chain, which is quadratic
	// in a common spelling's list.
	ShclCMap index;
	ShclVecSize *posts; size_t nposts, cposts;
	ShclVecSize longs;
	// The query that last looked at each name, so a name found under several
	// spellings is measured once.
	size_t *stamp;
} ShclSuggestNames;
#define SHCL_SUGGEST_INDEXED 16
// Queries the scan answers before a chain gets its index. A few typos in a
// large section should not pay for indexing it.
#define SHCL_SUGGEST_SCANS 16

static void suggest_push(ShclArena *a, ShclSuggestNames *sn, ShclStr name) {
	uint64_t h = fnv_str(1469598103934665603ull, name);
	for (ShclCMapEnt *e = cmap_first(&sn->seen, h); e; e = cmap_next(e, h))
		if (s_eq(sn->names.data[e->val], name)) return;
	cmap_put(a, &sn->seen, h, sn->names.len);
	ShclVecS_push(a, &sn->names, name);
}

static size_t suggest_cps(ShclStr s) {
	size_t n = 0;
	for (size_t i = 0; i < s.n; i++) if (((unsigned char)s.p[i] & 0xC0u) != 0x80u) n++;
	return n;
}

/* Call F with the hash of each spelling of S with none, one or two of its
   characters deleted. The same spelling can come up more than once. */
typedef void (*ShclSpellFn)(void *ctx, uint64_t h);
static void deletion_spellings(ShclArena *tmp, ShclStr s, ShclSpellFn f, void *ctx) {
	size_t n = suggest_cps(s), k = 0;
	size_t *off = (size_t *)arena_alloc(tmp, (n + 1) * sizeof *off);
	for (size_t i = 0; i < s.n; i++) if (((unsigned char)s.p[i] & 0xC0u) != 0x80u) off[k++] = i;
	off[n] = s.n;
	for (size_t x = 0; x <= n; x++) {
		for (size_t y = x; y <= n; y++) {
			// x == n is no deletion; y == n with x < n is one; else two.
			if (x == n && y != n) continue;
			if (x < n && y == x) continue;
			uint64_t h = 1469598103934665603ull;
			for (size_t c = 0; c < n; c++) {
				if (c == x || c == y) continue;
				for (size_t i = off[c]; i < off[c + 1]; i++) h = fnv_byte(h, (unsigned char)s.p[i]);
			}
			f(ctx, h);
		}
	}
}

typedef struct { ShclArena *a; ShclSuggestNames *sn; size_t i; } ShclSpellFile;
static void suggest_file(void *ctx, uint64_t h) {
	ShclSpellFile *c = (ShclSpellFile *)ctx;
	ShclSuggestNames *sn = c->sn;
	ShclCMapEnt *e = cmap_first(&sn->index, h);
	size_t k;
	if (e) k = e->val;
	else {
		if (sn->nposts == sn->cposts) {
			size_t nc = sn->cposts ? sn->cposts * 2 : 8;
			sn->posts = (ShclVecSize *)arena_grow(c->a, sn->posts, sn->cposts, nc, sizeof(ShclVecSize));
			sn->cposts = nc;
		}
		memset(&sn->posts[sn->nposts], 0, sizeof sn->posts[sn->nposts]);
		k = sn->nposts++;
		cmap_put(c->a, &sn->index, h, k);
	}
	// A name's own spellings come in a run, so a repeat is the last entry.
	ShclVecSize *list = &sn->posts[k];
	if (!list->len || list->data[list->len - 1] != c->i) ShclVecSize_push(c->a, list, c->i);
}

typedef struct { ShclArena *tmp; ShclSuggestNames *sn; ShclStr name; int have; size_t best_dist, best_i; } ShclSpellFind;
static void suggest_consider(ShclSpellFind *c, size_t i) {
	size_t dist = v_edit_distance(c->tmp, c->name, c->sn->names.data[i], 2);
	if (dist <= 2 && (!c->have || dist < c->best_dist || (dist == c->best_dist && i < c->best_i))) {
		c->have = 1; c->best_dist = dist; c->best_i = i;
	}
}
static void suggest_find(void *ctx, uint64_t h) {
	ShclSpellFind *c = (ShclSpellFind *)ctx;
	ShclCMapEnt *e = cmap_first(&c->sn->index, h);
	if (!e) return;
	const ShclVecSize *list = &c->sn->posts[e->val];
	for (size_t k = 0; k < list->len; k++) {
		size_t i = list->data[k];
		if (c->sn->stamp[i] == c->sn->queries) continue;
		c->sn->stamp[i] = c->sn->queries;
		suggest_consider(c, i);
	}
}

// Closest legal sibling name (same parent chain, schema order, edit distance
// <= 2) appended as "; did you mean 'x'?" - or nothing. Prose only.
static void v_suggest(ShclArena *a, ShclArena *tmp, ShclSuggestNames *sn, ShclStr name, ShclSB *msg) { // NOLINT(bugprone-easily-swappable-parameters): result arena first, then scratch
	/* tmp holds the DP rows and codepoint decodes - dead after this call.
	   Resetting per unknown field keeps a wholesale unmatched document (the
	   case this feature exists for) at one sweep's peak. The sibling lists
	   are prebuilt once per validate by v_unknown, and a chain's index lives
	   in the validation arena beside them. */
	arena_reset(tmp);
	if (!sn) return;
	sn->queries++;
	ShclSpellFind find; find.tmp = tmp; find.sn = sn; find.name = name; find.have = 0; find.best_dist = 0; find.best_i = 0;
	if (sn->queries <= SHCL_SUGGEST_SCANS) {
		for (size_t i = 0; i < sn->names.len; i++) suggest_consider(&find, i);
	} else {
		if (!sn->indexed) {
			sn->indexed = 1;
			sn->stamp = (size_t *)arena_alloc(a, (sn->names.len ? sn->names.len : 1) * sizeof *sn->stamp);
			for (size_t i = 0; i < sn->names.len; i++) {
				sn->stamp[i] = 0;
				if (suggest_cps(sn->names.data[i]) > SHCL_SUGGEST_INDEXED) { ShclVecSize_push(a, &sn->longs, i); continue; }
				ShclSpellFile file; file.a = a; file.sn = sn; file.i = i;
				deletion_spellings(tmp, sn->names.data[i], suggest_file, &file);
			}
		}
		size_t qn = suggest_cps(name);
		if (qn <= SHCL_SUGGEST_INDEXED + 2) deletion_spellings(tmp, name, suggest_find, &find);
		for (size_t k = 0; k < sn->longs.len; k++) {
			size_t ln = suggest_cps(sn->names.data[sn->longs.data[k]]);
			if ((ln > qn ? ln - qn : qn - ln) <= 2) suggest_consider(&find, sn->longs.data[k]);
		}
	}
	if (find.have) {
		sb_puts(a, msg, "; did you mean '");
		sb_putS(a, msg, diag_name(a, sn->names.data[find.best_i]));
		sb_puts(a, msg, "'?");
	}
}

// Resolution contexts: the whole document for a plain path; each enclosing
// instance for the part of a path after a wildcard. required/repeat evaluate
// per context (anchor line 0 = document scope), so `server(*).port` + required
// means a port under EACH server - vacuously true with no servers.
typedef struct { size_t anchor; ShclVecSize found; } ShclVCtx;
DEFINE_VEC(ShclVecVCtx, ShclVCtx)

/* A wildcard instance whose contexts are still to resolve: the segment its
   walk starts at, and the line its required/repeat checks anchor to. */
typedef struct { size_t node, seg, anchor; } ShclVCtxWalk;
DEFINE_VEC(ShclVecVCtxWalk, ShclVCtxWalk)

// Its own stack rather than a call per wildcard, as in Python: a path can hold
// a wildcard per document level, which at the depth cap outran a small
// thread's stack. Instances go on reversed, so contexts come out in the
// reference's order.
static void v_contexts(ShclArena *a, shcl_doc *d, const size_t *start, size_t nstart, ShclSegment *segs, size_t nsegs, size_t anchor, ShclVecVCtx *out) { // NOLINT(bugprone-easily-swappable-parameters): a count follows its array
	ShclVecVCtxWalk todo = {0};
	int first = 1;
	while (first || todo.len) {
		ShclVecSize cur = {0};
		size_t at = 0, anc = anchor;
		if (first) {
			// cppcheck-suppress objectIndex  ## single-element callers pass nstart == 1, so start[i] stays at 0
			for (size_t i = 0; i < nstart; i++) ShclVecSize_push(a, &cur, start[i]);
			first = 0;
		} else {
			ShclVCtxWalk w = todo.data[--todo.len];
			ShclVecSize_push(a, &cur, w.node);
			at = w.seg; anc = w.anchor;
		}
		int split = 0;
		for (size_t si = at; si < nsegs; si++) {
			const ShclSegment *seg = &segs[si];
			ShclVecSize next = {0};
			for (size_t k = 0; k < cur.len; k++) {
				ShclVecSize ch = NODE(d, cur.data[k]).children;
				if (seg->star) {
					for (size_t j = 0; j < ch.len; j++) ShclVecSize_push(a, &next, ch.data[j]);
				} else {
					children_named(d, a, cur.data[k], seg->name, &next);
				}
			}
			if (seg->star || seg->sel.tag == SEL_WILDCARD) {
				// Wildcard, or the name wildcard (the same per-instance split,
				// over any child name): the rest resolves per instance.
				if (si + 1 == nsegs) {
					ShclVCtx ctx; ctx.anchor = anc; ctx.found = next; ShclVecVCtx_push(a, out, ctx);
				} else {
					for (size_t k = next.len; k > 0; k--) {
						ShclVCtxWalk w; w.node = next.data[k - 1]; w.seg = si + 1; w.anchor = NODE(d, w.node).line;
						ShclVecVCtxWalk_push(a, &todo, w);
					}
				}
				split = 1;
				break;
			}
			switch (seg->sel.tag) {
			case SEL_VALUE: {
				ShclVecSize f = {0};
				ShclStr want = seg->sel.value;
				for (size_t k = 0; k < next.len; k++) if (single_scalar(&NODE(d, next.data[k]).value) && s_eq(disp_key(a, &NODE(d, next.data[k]).value), want)) ShclVecSize_push(a, &f, next.data[k]);
				cur = f; break;
			}
			case SEL_INDEX: {
				ShclVecSize f = {0};
				// Infer: index < len means a push filled next.data, so it isn't NULL here.
				// @infer-ignore NULLPTR_DEREFERENCE
				if (seg->sel.index < next.len) ShclVecSize_push(a, &f, next.data[seg->sel.index]);
				cur = f; break;
			}
			case SEL_NONE: case SEL_WILDCARD: cur = next; break;
			}
		}
		if (!split) { ShclVCtx ctx; ctx.anchor = anc; ctx.found = cur; ShclVecVCtx_push(a, out, ctx); }
	}
}

static void v_wrong_type(ShclArena *a, ShclVecDiag *out, size_t line, const ShclVCons *c) {
	ShclSB s = {0, 0, 0};
	sb_puts(a, &s, "wrong type at '"); sb_putS(a, &s, schema_text(a, c->path));
	sb_puts(a, &s, "': value isn't a valid "); sb_puts(a, &s, c->ty ? c->ty : "string");
	v_diag(a, out, line, "V003", sb_S(&s));
}
/* Value text for a diagnostic message. See v_one_line_in. */
static ShclStr v_one_line(ShclArena *a, ShclStr t) { return v_one_line_in(a, t, "", ""); }
static size_t v_char_count(ShclStr s) {
	size_t total = 0;
	for (size_t i = 0; i < s.n; i += utf8_len(s, i)) total++;
	return total;
}
/* The first and last SHCL_DIAG_TEXT_MAX / 2 characters of s, which has total
   of them. Cut on characters, never inside one. */
static void v_cut_ends(ShclStr s, size_t total, ShclStr *head, ShclStr *tail) { // NOLINT(bugprone-easily-swappable-parameters): out-params, head before tail
	size_t half = SHCL_DIAG_TEXT_MAX / 2, n = 0, h = s.n, t = s.n;
	for (size_t i = 0; i < s.n; i += utf8_len(s, i)) {
		if (n == half) h = i;
		if (n == total - half) { t = i; break; }
		n++;
	}
	*head = s_slice(s, 0, h); *tail = s_slice(s, t, s.n);
}
/* A real escape mark in a message's value text. ◉ESCAPE_CHAR◉ reads oddly in
   an E023 message about that very mark. */
#define SHCL_SHOWN_MARK "\xE2\x97\x89" " (U+25C9)"
/* t the way fmt writes it in quotes, less the quotes, with two changes: a `"`
   is itself, and a real escape mark is mark. The writer's own output is taken
   apart rather than a second list kept here, so a message can't drift from
   fmt. */
static void v_put_shown(ShclArena *a, ShclSB *o, ShclStr t, const char *mark) {
	ShclStr w = quote_with(a, t, '"');
	ShclStr rest = s_slice(w, 1, w.n - 1);
	const char *at;
	while ((at = find_mark(rest, 0)) != NULL) {
		size_t from = (size_t)(at - rest.p);
		sb_put(a, o, rest.p, from);
		ShclStr after = s_slice(rest, from + ESCAPE_MARK_LEN, rest.n);
		/* The writer closes every escape it opens. */
		const char *close = find_mark(after, 0);
		size_t end = close ? (size_t)(close - after.p) : after.n;
		ShclStr name = s_slice(after, 0, end);
		const char *text = NULL;
		for (size_t k = 0; k < sizeof escape_names / sizeof *escape_names; k++)
			if (strlen(escape_names[k].name) == name.n && memcmp(escape_names[k].name, name.p, name.n) == 0) { text = escape_names[k].text; break; }
		if (text && strcmp(text, "\"") == 0) sb_putc(a, o, '"');
		else if (text && strcmp(text, escape_mark) == 0) sb_puts(a, o, mark);
		else { sb_puts(a, o, escape_mark); sb_putS(a, o, name); sb_puts(a, o, escape_mark); }
		rest = close ? s_slice(after, end + ESCAPE_MARK_LEN, after.n) : s_slice(after, after.n, after.n);
	}
	sb_putS(a, o, rest);
}
/* Value text for a diagnostic message, between open and close. It stays one
   line, and each character shows the way fmt writes it in quotes (see
   v_put_shown), so nothing in it reads as a 2.x backslash escape. A raw
   block's body is the value that made this necessary - it holds its own line
   breaks. Past SHCL_DIAG_TEXT_MAX characters the middle is cut, and the length
   goes after close. */
static ShclStr v_one_line_in(ShclArena *a, ShclStr t, const char *open, const char *close) {
	size_t total = v_char_count(t);
	ShclSB o = {0, 0, 0};
	sb_reserve(a, &o, t.n < (size_t)SHCL_DIAG_TEXT_MAX * 4 ? t.n + 16 : (size_t)SHCL_DIAG_TEXT_MAX * 4 + 16);
	sb_puts(a, &o, open);
	if (total <= SHCL_DIAG_TEXT_MAX) v_put_shown(a, &o, t, SHCL_SHOWN_MARK);
	else {
		ShclStr head, tail; v_cut_ends(t, total, &head, &tail);
		ShclSB cut = {0, 0, 0};
		sb_putS(a, &cut, head); sb_puts(a, &cut, "..."); sb_putS(a, &cut, tail);
		v_put_shown(a, &o, sb_S(&cut), SHCL_SHOWN_MARK);
	}
	sb_puts(a, &o, close);
	if (total > SHCL_DIAG_TEXT_MAX) { sb_puts(a, &o, " ("); sb_put_u64(a, &o, total); sb_puts(a, &o, " chars)"); }
	return sb_S(&o);
}
static void v_not_allowed_shown(ShclArena *a, ShclVecDiag *out, size_t line, const ShclVCons *c, ShclStr shown) {
	ShclSB s = {0, 0, 0};
	sb_puts(a, &s, "value not allowed at '"); sb_putS(a, &s, schema_text(a, c->path));
	sb_puts(a, &s, "': "); sb_putS(a, &s, shown);
	v_diag(a, out, line, "V004", sb_S(&s));
}
static void v_not_allowed(ShclArena *a, ShclVecDiag *out, size_t line, const ShclVCons *c, ShclStr text) {
	v_not_allowed_shown(a, out, line, c, v_one_line(a, text));
}

// V005/V006. rel is "below min " or "above max "; bound is the schema's own
// spelling of it, so the float half reads the same as the annotation line.
static void v_out_of_range(ShclArena *a, ShclVecDiag *out, size_t line, const ShclVCons *c, const char *code, const char *rel, ShclStr bound, ShclStr text) { // NOLINT(bugprone-easily-swappable-parameters): the code and its words, then the bound and the value, in message order
	ShclSB s = {0, 0, 0};
	sb_puts(a, &s, "value "); sb_puts(a, &s, rel); sb_putS(a, &s, bound);
	sb_puts(a, &s, " at '"); sb_putS(a, &s, schema_text(a, c->path));
	sb_puts(a, &s, "': "); sb_putS(a, &s, v_one_line(a, text));
	v_diag(a, out, line, code, sb_S(&s));
}

// Diagnostic messages go to a (they outlive the walk); coercion temporaries
// and compare strings go to lv, the walk level's scratch.
/* A field the schema gives no `repeat` reads as one value, so the same
   leaf written twice under one parent (H001's shape, or a merged block's
   children) passes every per-node check and then reads Multiple. Instances
   with children are the table idiom and stay legal, and a `(*)` leaf names
   its instances. A `*` leaf has no one name. Same-parent nodes are
   adjacent in `found`, one run per parent. */
static void v_repeated(ShclArena *a, const shcl_doc *d, const ShclVCons *c, const ShclVecSize *found, ShclVecDiag *out) {
	if (!c->segs.len) return;
	const ShclSegment *last = &c->segs.data[c->segs.len - 1];
	if (last->star || last->sel.tag == SEL_WILDCARD) return;
	for (size_t i = 0; i < found->len;) {
		size_t parent = NODE(d, found->data[i]).parent, j = i;
		int leaves = 1;
		for (; j < found->len && NODE(d, found->data[j]).parent == parent; j++)
			if (NODE(d, found->data[j]).children.len) leaves = 0;
		if (j - i > 1 && leaves) {
			ShclSB s = {0, 0, 0};
			sb_puts(a, &s, "repeated field at '"); sb_putS(a, &s, schema_text(a, c->path));
			sb_puts(a, &s, "': "); sb_put_u64(a, &s, (uint64_t)(j - i));
			sb_puts(a, &s, " lines, and the schema has no repeat for it");
			v_diag(a, out, NODE(d, found->data[i + 1]).line, "V008", sb_S(&s));
		}
		i = j;
	}
}

static void v_node(ShclArena *a, ShclArena *lv, shcl_doc *d, const ShclVCons *c, size_t n, ShclVecDiag *out) { // NOLINT(bugprone-easily-swappable-parameters): result arena first, then the level's
	ShclNode *node = &NODE(d, n);
	size_t line = node->line;
	const char *ty = c->ty;
	size_t tlen = ty ? strlen(ty) : 0;
	int is_array = ty && tlen > 6 && memcmp(ty + tlen - 6, "-array", 6) == 0;
	size_t blen = is_array ? tlen - 6 : tlen;
	// base kind compare helper against a literal
	#define V_BASE_IS(z) (ty && blen == strlen(z) && memcmp(ty, z, blen) == 0)
	if (node->value.kind == V_EMPTY) {
		// Empty passes everything; required already counted it as present.
		return;
	}
	if (node->value.kind == V_RAW) {
		// A raw block satisfies `raw` and scalar `string` (any value reads as a
		// string); every other kind is a type miss.
		if (ty && ((!V_BASE_IS("raw") && !V_BASE_IS("string")) || is_array)) { v_wrong_type(a, out, line, c); return; }
		if (c->has_allowed && c->akind == ALLOW_STRINGS) {
			int found = 0;
			for (size_t x = 0; x < c->a_n; x++) if (s_eq(c->a_strs[x], node->value.raw->content)) { found = 1; break; }
			if (!found) v_not_allowed(a, out, line, c, node->value.raw->content);
		}
		return;
	}
	ShclElement *els = node->value.els; size_t nels = node->value.nels;
	if (V_BASE_IS("raw")) { v_wrong_type(a, out, line, c); return; }
	// A string read of an array is its bracket form, so that is the text the
	// allowed set sees: `x: 80` and `x: [80]` are two values.
	if (!is_array && (!ty || V_BASE_IS("string")) && node->value.kind == V_ARRAY) {
		ShclStr text = value_display(lv, &node->value);
		if (c->has_allowed && c->akind == ALLOW_STRINGS) {
			int found = 0;
			for (size_t x = 0; x < c->a_n; x++) if (s_eq(c->a_strs[x], text)) { found = 1; break; }
			if (!found) {
				// The bracket form, cut short like any list in a message.
				ShclSB brief = {0, 0, 0}; sb_putc(lv, &brief, '[');
				for (size_t x = 0; x < nels && x < SHCL_DIAG_LIST_MAX; x++) { if (x) sb_puts(lv, &brief, ", "); sb_putS(lv, &brief, diag_element(lv, &els[x])); }
				diag_list_end(lv, &brief, nels, "]");
				// The emitter's text is one line already.
				v_not_allowed_shown(a, out, line, c, sb_S(&brief));
			}
		}
		return;
	}
	// A scalar kind on a multi-element value is the array-where-one-scalar-
	// expected miss.
	if (!is_array && nels > 1) { v_wrong_type(a, out, line, c); return; }
	if (V_BASE_IS("int")) {
		int64_t *vals = (int64_t *)arena_alloc(lv, (nels ? nels : 1) * sizeof(int64_t));
		for (size_t x = 0; x < nels; x++)
			if (!parse_int_text(lv, &els[x], d->strictness, &vals[x])) { v_wrong_type(a, out, line, c); return; }
		if (c->has_allowed && c->akind == ALLOW_INTS) {
			for (size_t x = 0; x < nels; x++) {
				int found = 0;
				for (size_t y = 0; y < c->a_n; y++) if (c->a_ints[y] == vals[x]) { found = 1; break; }
				if (!found) { v_not_allowed(a, out, line, c, els[x].text); break; }
			}
		}
		if (c->has_min_i) { for (size_t x = 0; x < nels; x++) if (vals[x] < c->min_i) { ShclStr b; char nb[32]; b.p = nb; b.n = (size_t)snprintf(nb, sizeof nb, "%" PRId64, c->min_i); v_out_of_range(a, out, line, c, "V005", "below min ", b, els[x].text); break; } }
		if (c->has_max_i) { for (size_t x = 0; x < nels; x++) if (vals[x] > c->max_i) { ShclStr b; char nb[32]; b.p = nb; b.n = (size_t)snprintf(nb, sizeof nb, "%" PRId64, c->max_i); v_out_of_range(a, out, line, c, "V006", "above max ", b, els[x].text); break; } }
	} else if (V_BASE_IS("float")) {
		double *vals = (double *)arena_alloc(lv, (nels ? nels : 1) * sizeof(double));
		for (size_t x = 0; x < nels; x++)
			if (!parse_float_text(lv, &els[x], d->strictness, &vals[x])) { v_wrong_type(a, out, line, c); return; }
		if (c->has_allowed && c->akind == ALLOW_FLOATS) {
			for (size_t x = 0; x < nels; x++) {
				int found = 0;
				// codeql[cpp/equality-on-floats] an allowed float matches exactly, as in the reference
				for (size_t y = 0; y < c->a_n; y++) if (c->a_floats[y] == vals[x]) { found = 1; break; }
				if (!found) { v_not_allowed(a, out, line, c, els[x].text); break; }
			}
		}
		if (c->has_min_f) { for (size_t x = 0; x < nels; x++) if (vals[x] < c->min_f) { ShclStr b; char fb[SHCL_FLOAT_BUF]; b.p = fb; b.n = shcl_format_float(c->min_f, fb); v_out_of_range(a, out, line, c, "V005", "below min ", b, els[x].text); break; } }
		if (c->has_max_f) { for (size_t x = 0; x < nels; x++) if (vals[x] > c->max_f) { ShclStr b; char fb[SHCL_FLOAT_BUF]; b.p = fb; b.n = shcl_format_float(c->max_f, fb); v_out_of_range(a, out, line, c, "V006", "above max ", b, els[x].text); break; } }
	} else if (V_BASE_IS("bool")) {
		int *vals = (int *)arena_alloc(lv, (nels ? nels : 1) * sizeof(int));
		for (size_t x = 0; x < nels; x++)
			if (!parse_bool_text(lv, els[x].text, d->strictness, &vals[x])) { v_wrong_type(a, out, line, c); return; }
		if (c->has_allowed && c->akind == ALLOW_BOOLS) {
			for (size_t x = 0; x < nels; x++) {
				int found = 0;
				for (size_t y = 0; y < c->a_n; y++) if ((c->a_bools[y] != 0) == (vals[x] != 0)) { found = 1; break; }
				if (!found) { v_not_allowed(a, out, line, c, els[x].text); break; }
			}
		}
	} else if (V_BASE_IS("datetime")) {
		shcl_datetime *vals = (shcl_datetime *)arena_alloc(lv, (nels ? nels : 1) * sizeof(shcl_datetime));
		for (size_t x = 0; x < nels; x++)
			if (!parse_datetime(lv, els[x].text, &vals[x])) { v_wrong_type(a, out, line, c); return; }
		if (c->has_allowed && c->akind == ALLOW_DATES) {
			for (size_t x = 0; x < nels; x++) {
				int found = 0;
				for (size_t y = 0; y < c->a_n; y++) if (v_same_moment(&c->a_dates[y], &vals[x])) { found = 1; break; }
				if (!found) { v_not_allowed(a, out, line, c, els[x].text); break; }
			}
		}
	} else if (V_BASE_IS("duration") || V_BASE_IS("size")) {
		// A bare number takes its unit from the field name first, as the read
		// does, then the schema's `unit`.
		int is_duration = V_BASE_IS("duration");
		int64_t *vals = (int64_t *)arena_alloc(lv, (nels ? nels : 1) * sizeof(int64_t));
		for (size_t x = 0; x < nels; x++) {
			int ok;
			if (is_duration) {
				shcl_duration_unit bare = name_duration_unit(node->name);
				unsigned units; shcl_duration_unit first;
				ok = parse_duration_text(els[x].text, bare != SHCL_DURATION_NONE ? bare : c->unit_d, &vals[x], &units, &first);
			} else {
				shcl_size_unit bare = name_size_unit(node->name), vu;
				ok = parse_size_text(els[x].text, bare != SHCL_SIZE_NONE ? bare : c->unit_s, c->decimal, &vals[x], &vu);
			}
			if (!ok) { v_wrong_type(a, out, line, c); return; }
		}
		if (c->has_allowed && c->akind == ALLOW_INTS) {
			for (size_t x = 0; x < nels; x++) {
				int found = 0;
				for (size_t y = 0; y < c->a_n; y++) if (c->a_ints[y] == vals[x]) { found = 1; break; }
				if (!found) { v_not_allowed(a, out, line, c, els[x].text); break; }
			}
		}
		if (c->has_min_i && c->min_text.n) { for (size_t x = 0; x < nels; x++) if (vals[x] < c->min_i) { v_out_of_range(a, out, line, c, "V005", "below min ", v_one_line(a, c->min_text), els[x].text); break; } }
		if (c->has_max_i && c->max_text.n) { for (size_t x = 0; x < nels; x++) if (vals[x] > c->max_i) { v_out_of_range(a, out, line, c, "V006", "above max ", v_one_line(a, c->max_text), els[x].text); break; } }
	} else {
		// string kind or untyped: every element coerces; only the allowed set
		// can fail, in logical-string space.
		if (c->has_allowed && c->akind == ALLOW_STRINGS) {
			for (size_t x = 0; x < nels; x++) {
				ShclStr s = els[x].text;
				int found = 0;
				for (size_t y = 0; y < c->a_n; y++) if (s_eq(c->a_strs[y], s)) { found = 1; break; }
				if (!found) { v_not_allowed(a, out, line, c, s); break; }
			}
		}
	}
	#undef V_BASE_IS
}

/* (fragment, node) pairs already mounted: the map holds hashes only, so the
   parallel frag/node lists hold what each entry actually names - that is what
   a hit verifies against. */
typedef struct { ShclCMap map; ShclVecS frag; ShclVecSize node; } ShclVMounts;

/* One active level of the mount walk: the constraint, its mount looked up
   once, its contexts, and where the walk over them is. While mounting, fi is
   the next field of the fragment mounted at found[k] of context i. */
typedef struct {
	const ShclVCons *c;
	const ShclVecVCons *fcs;
	ShclVecVCtx ctxs;
	size_t i, k, fi;
	int opened, mounting;
} ShclVLevel;
// codeql[cpp/large-parameter] DEFINE_VEC's push takes its element by value, for every type
DEFINE_VEC(ShclVecVLevel, ShclVLevel)

// lv is this level's scratch arena (next slot in the caller's per-level pool);
// resetting it here reuses the previous sibling's block instead of retaining
// every level's temporaries in the validation arena until it is freed. Level
// L's contexts stay live in lv while deeper levels run in lv+1.
static void v_check_open(ShclArena *a, ShclArena *lv, shcl_doc *d, const ShclVCons *c, const ShclVSchemaDef *def, size_t start, size_t anchor0, ShclVecVLevel *levels) { // NOLINT(bugprone-easily-swappable-parameters): result arena first, then the level's
	arena_reset(lv);
	ShclVLevel L; memset(&L, 0, sizeof L);
	L.c = c;
	v_contexts(lv, d, &start, 1, c->segs.data, c->segs.len, anchor0, &L.ctxs);
	// The mount is the constraint's, not the node's, so it is looked up once
	// here rather than once per resolved node.
	L.fcs = c->inherits.n ? v_frag_get(def, c->inherits) : NULL;
	ShclVecVLevel_push(a, levels, L);
}

// A mounted fragment's fields run per resolved node, right after that node's
// own checks, in fragment order - depth-first, so diagnostic order stays
// derivable. Termination is structural: every mount descends at least one
// document level, and the document is finite (depth capped at 512, which is
// what bounds the level pool). The levels are kept in `levels` rather than one
// call per mount, as in Python: a fragment mounting itself descends one level
// per document level, which at the depth cap outran a small thread's stack.
// `levels` is the caller's, reused across constraints; level L uses lvls[L].
static void v_check_from(ShclArena *a, ShclArena *lvls, shcl_doc *d, const ShclVCons *c0, const ShclVSchemaDef *def, size_t start, size_t anchor0, ShclVecDiag *out, ShclVMounts *mounted, ShclVecVLevel *levels) {
	levels->len = 0;
	v_check_open(a, lvls, d, c0, def, start, anchor0, levels);
	while (levels->len) {
		size_t depth = levels->len - 1;
		ShclVLevel *L = &levels->data[depth];
		ShclArena *lv = lvls + depth;
		const ShclVCons *c = L->c;
		if (L->mounting) {
			if (L->fi < L->fcs->len) {
				size_t n = L->ctxs.data[L->i].found.data[L->k];
				const ShclVCons *fc = &L->fcs->data[L->fi++];
				// L moves if the push grows the vector.
				v_check_open(a, lv + 1, d, fc, def, n, NODE(d, n).line, levels);
				continue;
			}
			L->mounting = 0;
			L->k++;
			continue;
		}
		if (L->i >= L->ctxs.len) { levels->len--; continue; }
		ShclVCtx *ctx = &L->ctxs.data[L->i];
		if (!L->opened) {
			L->opened = 1;
			if (c->required && ctx->found.len == 0)
				v_diag(a, out, ctx->anchor, "V002", v_msg3(a, "required path missing: ", schema_text(a, c->path), ""));
			if (c->has_repeat) {
				uint64_t n = (uint64_t)ctx->found.len;
				if (n < c->rep_lo || n > c->rep_hi) {
					ShclSB s = {0, 0, 0};
					sb_puts(a, &s, "instance count out of bounds at '"); sb_putS(a, &s, schema_text(a, c->path));
					sb_puts(a, &s, "': "); sb_put_u64(a, &s, n);
					sb_puts(a, &s, " not in "); sb_put_u64(a, &s, c->rep_lo);
					sb_puts(a, &s, ".."); sb_put_u64(a, &s, c->rep_hi);
					v_diag(a, out, ctx->anchor, "V007", sb_S(&s));
				}
			} else {
				v_repeated(a, d, c, &ctx->found, out);
			}
		}
		if (L->k >= ctx->found.len) { L->i++; L->k = 0; L->opened = 0; continue; }
		size_t n = ctx->found.data[L->k];
		v_node(a, lv, d, c, n, out);
		if (L->fcs) {
			// Two constraints can resolve to the same node and mount the
			// same fragment there. The second mount would repeat the
			// first's work and its diagnostics, and repeating it per
			// level is what makes a recursive schema cost double per
			// document level, so each pair is done once.
			char kb[sizeof n]; memcpy(kb, &n, sizeof n);
			ShclStr nkey; nkey.p = kb; nkey.n = sizeof n;
			uint64_t h = cmap_hash(c->inherits, nkey);
			int seen = 0;
			for (ShclCMapEnt *e = cmap_first(&mounted->map, h); e; e = cmap_next(e, h))
				if (mounted->node.data[e->val] == n && s_eq(mounted->frag.data[e->val], c->inherits)) { seen = 1; break; }
			if (!seen) {
				size_t mi = mounted->frag.len;
				ShclVecS_push(a, &mounted->frag, c->inherits);
				ShclVecSize_push(a, &mounted->node, n);
				cmap_put(a, &mounted->map, h, mi);
				L->mounting = 1; L->fi = 0;
				continue;
			}
		}
		L->k++;
	}
}

/* The schema's paths as one trie per constraint list - the top-level list and
   each fragment's - in one node list, with node 0 the top-level root. A
   document node is known when its chain reaches any trie node: stars match any
   one name, every prefix of a path is legal, and a chain that goes on past a
   path that inherits a fragment goes on in that fragment's trie. Each document
   node's set comes from its parent's set and its own name, so a node costs its
   name and not its depth. Building every node's chain from the root and
   matching it from the top made the check the square of the depth
   (2026110711492228). The reference keeps a name map per node; here one map
   keyed on (parent, name) holds every named edge, and each node keeps the edge
   that leads to it for the verify. */
typedef struct {
	size_t parent; ShclStr name;
	size_t star; /* SIZE_MAX for none */
	ShclVecSize mounts; /* roots of the fragments the paths ending here inherit */
	/* Legal names under this chain, for "did you mean", as a row of `sibs`, or
	   SIZE_MAX. Only the top-level nodes reached by names alone have any,
	   since a star or a mount has no one parent chain to suggest under. */
	size_t sibs;
} ShclPathNode;
DEFINE_VEC(ShclVecPathNode, ShclPathNode)
typedef struct {
	ShclVecPathNode nodes;
	ShclCMap edges;
	ShclSuggestNames *sibs; size_t nsib, csib;
} ShclPathTrie;

static size_t trie_node(ShclArena *a, ShclPathTrie *t, size_t parent, ShclStr name) {
	ShclPathNode n; n.parent = parent; n.name = name; n.star = SIZE_MAX; n.sibs = SIZE_MAX;
	memset(&n.mounts, 0, sizeof n.mounts);
	ShclVecPathNode_push(a, &t->nodes, n);
	return t->nodes.len - 1;
}

static size_t trie_child(const ShclPathTrie *t, size_t at, ShclStr name) {
	uint64_t h = name_key(at, name);
	for (ShclCMapEnt *e = cmap_first(&t->edges, h); e; e = cmap_next(e, h)) {
		const ShclPathNode *k = &t->nodes.data[e->val];
		if (k->parent == at && s_eq(k->name, name)) return e->val;
	}
	return SIZE_MAX;
}

static void trie_add(ShclArena *a, ShclPathTrie *t, size_t root, const ShclVecVCons *cons, const ShclVSchemaDef *def, const size_t *roots, int top) { // NOLINT(bugprone-easily-swappable-parameters): the trie, then what goes in it
	for (size_t i = 0; i < cons->len; i++) {
		const ShclVCons *c = &cons->data[i];
		size_t at = root;
		// No sibling entry for '*' or below it; deeper names are reached
		// through the star.
		int named = top;
		for (size_t si = 0; si < c->segs.len; si++) {
			const ShclSegment *s = &c->segs.data[si];
			named = named && !s->star;
			if (named) {
				if (t->nodes.data[at].sibs == SIZE_MAX) {
					if (t->nsib == t->csib) { size_t nc = t->csib ? t->csib * 2 : 8; t->sibs = (ShclSuggestNames *)arena_grow(a, t->sibs, t->csib, nc, sizeof(ShclSuggestNames)); t->csib = nc; }
					memset(&t->sibs[t->nsib], 0, sizeof t->sibs[t->nsib]);
					t->nodes.data[at].sibs = t->nsib++;
				}
				suggest_push(a, &t->sibs[t->nodes.data[at].sibs], s->name);
			}
			size_t next = s->star ? t->nodes.data[at].star : trie_child(t, at, s->name);
			if (next == SIZE_MAX) {
				next = trie_node(a, t, at, s->star ? s_empty() : s->name);
				if (s->star) t->nodes.data[at].star = next;
				else cmap_put(a, &t->edges, name_key(at, s->name), next);
			}
			at = next;
		}
		if (c->inherits.n && roots) {
			size_t fi = v_frag_index(def, c->inherits);
			if (fi != SIZE_MAX) ShclVecSize_push(a, &t->nodes.data[at].mounts, roots[fi]);
		}
	}
}

static void trie_build(ShclArena *a, ShclPathTrie *t, const ShclVSchemaDef *def) {
	memset(t, 0, sizeof *t);
	trie_node(a, t, SIZE_MAX, s_empty());
	// A fragment is only reached through a mount, and only a top-level path
	// can start a chain of them. roots[k] is fragment k's root.
	size_t *roots = NULL;
	for (size_t i = 0; i < def->cons.len; i++) {
		if (!def->cons.data[i].inherits.n) continue;
		roots = (size_t *)arena_alloc(a, (def->frags.len ? def->frags.len : 1) * sizeof *roots);
		for (size_t fi = 0; fi < def->frags.len; fi++) roots[fi] = trie_node(a, t, SIZE_MAX, s_empty());
		break;
	}
	trie_add(a, t, 0, &def->cons, def, roots, 1);
	if (roots)
		for (size_t fi = 0; fi < def->frags.len; fi++) trie_add(a, t, roots[fi], &def->frags.data[fi].fields, def, roots, 0);
}

static void trie_look(ShclArena *a, const ShclPathTrie *t, size_t at, ShclStr name, ShclVecSize *pool, size_t *stamp, size_t pass) { // NOLINT(bugprone-easily-swappable-parameters): the trie node, then the name it takes
	size_t ks[2];
	ks[0] = trie_child(t, at, name);
	ks[1] = t->nodes.data[at].star;
	for (int j = 0; j < 2; j++) {
		size_t k = ks[j];
		if (k == SIZE_MAX || stamp[k] == pass) continue;
		stamp[k] = pass;
		ShclVecSize_push(a, pool, k);
	}
}

// Appends to pool the trie nodes a chain reaches when name follows a chain
// that reached pool[from..to]. stamp keeps a node to one entry per pass, as
// two mounts of one fragment reach the same nodes.
static void trie_step(ShclArena *a, const ShclPathTrie *t, ShclVecSize *pool, size_t from, size_t to, ShclStr name, size_t *stamp, size_t pass) { // NOLINT(bugprone-easily-swappable-parameters): the range of pool, then the name
	for (size_t i = from; i < to; i++) {
		size_t at = pool->data[i];
		trie_look(a, t, at, name, pool, stamp, pass);
		const ShclVecSize *m = &t->nodes.data[at].mounts;
		for (size_t r = 0; r < m->len; r++) trie_look(a, t, m->data[r], name, pool, stamp, pass);
	}
}

/* A document path in quotes for a V001 message, from each node's shown name
   and its length in characters. Past SHCL_DIAG_TEXT_MAX characters the middle
   is cut and the length goes after the quote, as v_one_line_in does for a
   value. Every unknown child of a 1 MB name made its own 1 MB message
   (2026121521425694). */
static void v_diag_path(ShclArena *a, ShclSB *o, const ShclVecS *segs, const ShclVecSize *counts) {
	size_t total = segs->len - 1;
	for (size_t i = 0; i < segs->len; i++) total += counts->data[i];
	sb_putc(a, o, '\'');
	if (total <= SHCL_DIAG_TEXT_MAX) {
		for (size_t i = 0; i < segs->len; i++) {
			if (i) sb_putc(a, o, '.');
			sb_putS(a, o, segs->data[i]);
		}
		sb_putc(a, o, '\'');
		return;
	}
	size_t half = SHCL_DIAG_TEXT_MAX / 2, need = half;
	for (size_t i = 0; i < segs->len; i++) {
		if (i && need) { sb_putc(a, o, '.'); need--; }
		if (!need) break;
		ShclStr sg = segs->data[i];
		if (counts->data[i] <= need) { sb_putS(a, o, sg); need -= counts->data[i]; }
		else {
			size_t cut = 0;
			for (size_t n = 0; n < need; n++) cut += utf8_len(sg, cut);
			sb_putS(a, o, s_slice(sg, 0, cut));
			need = 0;
		}
	}
	sb_puts(a, o, "...");
	/* Back to where the tail starts, then forward. An array of its pieces was 3 KB of stack, inlined into every validate (2026122201121995). */
	size_t first = segs->len, at = 0;
	int dot = 0;
	need = half;
	while (first > 0 && need) {
		ShclStr sg = segs->data[--first];
		at = 0; dot = 0;
		if (counts->data[first] <= need) need -= counts->data[first];
		else {
			/* From the end, so a long name costs only what is kept. */
			at = sg.n;
			for (size_t n = 0; n < need; n++) at = utf8_back(sg, at);
			need = 0;
		}
		if (first > 0 && need) { dot = 1; need--; }
	}
	if (dot) sb_putc(a, o, '.');
	for (size_t i = first; i < segs->len; i++) {
		if (i > first) sb_putc(a, o, '.');
		sb_putS(a, o, s_slice(segs->data[i], i == first ? at : 0, segs->data[i].n));
	}
	sb_puts(a, o, "' (");
	sb_put_u64(a, o, total);
	sb_puts(a, o, " chars)");
}

/* A pending node of the sweep: its depth, its parent's trie nodes as a range
   of the pool, and the top-level trie node its parent's chain spells by names
   alone, which holds its siblings, or SIZE_MAX. */
typedef struct { size_t node, depth, from, to, named; } ShclUnkFrame;
DEFINE_VEC(ShclVecUnkFrame, ShclUnkFrame)

// Unknown-field sweep: a schema path legalizes its name chain and every prefix
// (selectors ignored). Only the topmost unknown node is reported; its subtree
// is implied unknown and skipped.
static void v_unknown(ShclArena *a, ShclArena *tmp, shcl_doc *d, const ShclVSchemaDef *def, ShclVecDiag *out) {
	arena_guard(tmp, a->panic); // v_suggest scratch, reset per unknown field
	ShclPathTrie trie;
	trie_build(a, &trie, def);
	size_t *stamp = (size_t *)arena_alloc(a, trie.nodes.len * sizeof *stamp);
	memset(stamp, 0, trie.nodes.len * sizeof *stamp);
	size_t pass = 0;
	// The document's root reaches the top-level root.
	ShclVecSize pool = {0};
	ShclVecSize_push(a, &pool, 0);
	// The document nodes down to the current one, for the message only, and
	// the shown names of the first few, each made once.
	ShclVecSize path = {0};
	ShclVecS segs = {0};
	ShclVecSize counts = {0};
	ShclVecUnkFrame stack = {0};
	ShclVecSize top = NODE(d, ROOT).children;
	for (size_t i = top.len; i > 0; i--) {
		ShclUnkFrame f; f.node = top.data[i - 1]; f.depth = 0; f.from = 0; f.to = 1; f.named = 0;
		ShclVecUnkFrame_push(a, &stack, f);
	}
	while (stack.len) {
		ShclUnkFrame fr = stack.data[--stack.len];
		const ShclNode *node = &NODE(d, fr.node);
		path.len = fr.depth;
		if (segs.len > fr.depth) segs.len = counts.len = fr.depth;
		ShclVecSize_push(a, &path, fr.node);
		pass++;
		size_t at = pool.len;
		trie_step(a, &trie, &pool, fr.from, fr.to, node->name, stamp, pass);
		if (pool.len == at) {
			for (size_t p = segs.len; p < path.len; p++) {
				ShclStr seg = diag_name(a, NODE(d, path.data[p]).name);
				ShclVecS_push(a, &segs, seg);
				ShclVecSize_push(a, &counts, v_char_count(seg));
			}
			ShclSB msg = {0, 0, 0};
			sb_puts(a, &msg, "unknown field ");
			v_diag_path(a, &msg, &segs, &counts);
			size_t sg = fr.named == SIZE_MAX ? SIZE_MAX : trie.nodes.data[fr.named].sibs;
			v_suggest(a, tmp, sg == SIZE_MAX ? NULL : &trie.sibs[sg], node->name, &msg);
			v_diag(a, out, node->line, "V001", sb_S(&msg));
			continue;
		}
		ShclVecSize ch = node->children;
		if (!ch.len) { pool.len = at; continue; }
		size_t named = fr.named == SIZE_MAX ? SIZE_MAX : trie_child(&trie, fr.named, node->name);
		size_t end = pool.len;
		for (size_t i = ch.len; i > 0; i--) {
			ShclUnkFrame f; f.node = ch.data[i - 1]; f.depth = fr.depth + 1; f.from = at; f.to = end; f.named = named;
			ShclVecUnkFrame_push(a, &stack, f);
		}
	}
	arena_free(tmp);
}

/* The lone V099 that every schema entry point gives a schema with load errors
   of its own. Validation's own codes are V and are not load errors: a
   document that came through shcl_load_and_validate holds some, and so does a
   schema shcl_generate recorded its faults on. */
static int schema_load_fault(const shcl_doc *schema, ShclDiag *fault) {
	for (size_t i = 0; i < schema->diags.len; i++) {
		const ShclDiag *dg = &schema->diags.data[i];
		if (dg->sev != SHCL_SEV_ERROR || (dg->code && dg->code[0] == 'V')) continue;
		fault->line = 0; fault->sev = SHCL_SEV_ERROR; fault->code = "V099";
		fault->message = s_lit("schema failed to load"); fault->generated = 0;
		return 1;
	}
	return 0;
}

/* The recovery path reads only the two volatile carriers, so -Wclobbered's
   guess about a helper inlined below is wrong here the way it is for
   do_parse. */
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wclobbered"
#endif
shcl_validation *shcl_validate(shcl_doc *d, shcl_doc *schema) { // NOLINT(bugprone-easily-swappable-parameters): the document, then its schema; a swap reports errors on any real config
	/* Same shape as do_parse: the two the unwind path has to reach are
	   volatile, the working copies below are not. */
	SHCL_VOLATILE_OWNER_BEGIN
	shcl_validation *volatile val = (shcl_validation *)malloc(sizeof *val);
	if (!val) return NULL;
	SHCL_VOLATILE_OWNER_END
	memset(val, 0, sizeof *val);
	ShclArena *volatile levels = NULL;
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		shcl_validation *bad = val; ShclArena *badLevels = levels;
		if (badLevels) { for (size_t i = 0; i <= SHCL_MAX_DEPTH; i++) arena_free(&badLevels[i]); free(badLevels); }
		/* The name index is the only thing on the document this call builds,
		   and half of one is worse than none. Everything else it touched is
		   scratch. */
		index_drop(d);
		arena_guard(&d->index_arena, NULL); arena_guard(&d->scratch, NULL); arena_guard(&d->reads, NULL);
		arena_free(&bad->arena); arena_free(&bad->scratch); free(bad);
		return NULL;
	}
	shcl_validation *v = val;
	arena_guard(&v->arena, &panic);
	// A schema that did not load would drop the constraints on its broken
	// lines, or report every field as unknown - either way blaming the
	// document for the schema.
	ShclDiag fault;
	if (schema_load_fault(schema, &fault)) {
		ShclVecDiag_push(&v->arena, &v->diags, fault);
		arena_guard(&v->arena, NULL);
		return v;
	}
	/* Reading the document allocates too - the name index above all - so the
	   read-side arenas unwind here rather than to SHCL_OOM. */
	arena_guard(&d->index_arena, &panic); arena_guard(&d->scratch, &panic); arena_guard(&d->reads, &panic);
	ShclArena *a = &v->arena;
	ShclVSchemaDef def; memset(&def, 0, sizeof def);
	ShclVecDiag faults = {0};
	v_build_schema(a, schema, &def, &faults);
	v->diags = faults;
	// One scratch arena per mount level, reset and reused across
	// sibling calls: peak retention is one block per active document level,
	// not every level of every walk. The parser caps depth at SHCL_MAX_DEPTH
	// and every mount starts at least one level deeper, so the pool cannot be
	// outrun; untouched slots never allocate.
	// On the heap, not the stack: one slot per level of the depth cap is 16 KB,
	// which is fine on a main thread and not on a small-stack one.
	ShclArena *lvls = (ShclArena *)calloc(SHCL_MAX_DEPTH + 1, sizeof *lvls);
	// Infer: arena_panic longjmps to the setjmp branch, which frees val.
	// @infer-ignore MEMORY_LEAK_C
	if (!lvls) arena_panic(&panic);
	// Infer: the setjmp branch reads levels after a longjmp.
	// @infer-ignore DEAD_STORE
	levels = lvls;
	for (size_t i = 0; i <= SHCL_MAX_DEPTH; i++) arena_guard(&lvls[i], &panic);
	// One mount set for the whole schema: two top-level paths can resolve to
	// the same node and mount the same fragment there, and the spec says each
	// fragment runs once per node. Entries live in the validation arena, so
	// the set needs no own teardown.
	ShclVMounts mounted; memset(&mounted, 0, sizeof mounted);
	ShclVecVLevel walk = {0};
	for (size_t i = 0; i < def.cons.len; i++) v_check_from(a, lvls, d, &def.cons.data[i], &def, ROOT, 0, &v->diags, &mounted, &walk);
	// Nothing returns between the alloc and here, so every slot is reached.
	for (size_t i = 0; i <= SHCL_MAX_DEPTH; i++) arena_free(&lvls[i]);
	free(lvls);
	levels = NULL;
	if (def.paths_complete) v_unknown(a, &v->scratch, d, &def, &v->diags);
	/* This frame is about to go; the arenas outlive it. v->scratch is armed
	   inside v_unknown, so it is disarmed here with the rest rather than left
	   pointing at a frame that has returned. */
	arena_guard(&v->arena, NULL); arena_guard(&v->scratch, NULL);
	arena_guard(&d->index_arena, NULL); arena_guard(&d->scratch, NULL); arena_guard(&d->reads, NULL);
	return v;
}
#if defined(__GNUC__) && !defined(__clang__)
	#pragma GCC diagnostic pop
#endif
size_t shcl_validation_count(const shcl_validation *v) { return v->diags.len; }
size_t shcl_validation_line(const shcl_validation *v, size_t i) { return v->diags.data[i].line; }
shcl_severity shcl_validation_severity(const shcl_validation *v, size_t i) { return v->diags.data[i].sev; }
shcl_str shcl_validation_message(const shcl_validation *v, size_t i) {
	shcl_str s; s.p = v->diags.data[i].message.p; s.n = v->diags.data[i].message.n; return s;
}
const char *shcl_validation_code(const shcl_validation *v, size_t i) { return v->diags.data[i].code; }
void shcl_validation_free(shcl_validation *v) { if (!v) return; arena_free(&v->arena); arena_free(&v->scratch); free(v); }

/* Leaf names of the schema entries pick accepts, top-level fields and every
   fragment's fields alike. Read through the built schema, so the names are
   the ones validation will use (escapes resolved) and an entry whose key
   faulted disavows nothing. Everything is built in tmp. */
static int v_pick_repeat(const ShclVCons *c) { return c->has_repeat && c->rep_hi > 1; }
static int v_pick_reopen(const ShclVCons *c) { return c->reopen; }
static ShclVecS v_disavowed_names(shcl_doc *schema, ShclArena *tmp, int (*pick)(const ShclVCons *)) {
	ShclVSchemaDef def; memset(&def, 0, sizeof def);
	ShclVecDiag faults = {0};
	v_build_schema(tmp, schema, &def, &faults);
	ShclVecS names = {0};
	for (size_t g = 0; g <= def.frags.len; g++) {
		const ShclVecVCons *list = g == 0 ? &def.cons : &def.frags.data[g - 1].fields;
		for (size_t i = 0; i < list->len; i++) {
			const ShclVCons *c = &list->data[i];
			if (!pick(c) || c->segs.len == 0) continue;
			/* Name wildcard: no single leaf name to disavow. */
			const ShclSegment *last = &c->segs.data[c->segs.len - 1];
			if (!last->star) ShclVecS_push(tmp, &names, last->name);
		}
	}
	return names;
}

/* Everything a suppressor builds - instance/repeat query results as well as the
   collected names (which must survive the per-read scratch resets) - goes into
   an arena the caller owns: the function owns neither doc, so it must not leave
   allocations behind in either. */
static void suppress_repeats_in(ShclArena *tmp, shcl_doc *schema, shcl_doc *doc) { // NOLINT(bugprone-easily-swappable-parameters): one caller, shcl_load_and_validate_with
	ShclVecS names = v_disavowed_names(schema, tmp, v_pick_repeat);
	if (!names.len) return;
	ShclVecS heads = {0}, items = {0};
	for (size_t k = 0; k < names.len; k++) ShclVecS_push(tmp, &heads, h001_head(tmp, names.data[k]));
	for (size_t k = 0; k < names.len; k++) ShclVecS_push(tmp, &items, h009_item(tmp, names.data[k]));
	size_t w = 0;
	for (size_t i = 0; i < doc->diags.len; i++) {
		ShclDiag dg = doc->diags.data[i];
		int drop = 0;
		if (strcmp(dg.code, "H001") == 0) {
			ShclStr m = dg.message;
			for (size_t k = 0; k < heads.len; k++) {
				ShclStr h = heads.data[k];
				if (m.n >= h.n && memcmp(m.p, h.p, h.n) == 0) { drop = 1; break; }
			}
		} else if (strcmp(dg.code, "H009") == 0) {
			/* H009 goes with the H001s of the children it names, so it goes
			   when every one it shows is disavowed. It lists them first, and
			   they're matched against the builder's own pieces. */
			ShclStr rest = dg.message;
			for (;;) {
				size_t hit = (size_t)-1;
				for (size_t k = 0; k < items.len; k++) {
					ShclStr it = items.data[k];
					if (rest.n >= it.n && memcmp(rest.p, it.p, it.n) == 0) { hit = k; break; }
				}
				if (hit == (size_t)-1) break;
				rest.p += items.data[hit].n; rest.n -= items.data[hit].n;
				if (!(rest.n >= 3 && memcmp(rest.p, ", '", 3) == 0)) { drop = 1; break; }
				rest.p += 2; rest.n -= 2;
			}
		}
		if (!drop) doc->diags.data[w++] = dg;
	}
	doc->diags.len = w;
}

static void suppress_reopens_in(ShclArena *tmp, shcl_doc *schema, shcl_doc *doc) { // NOLINT(bugprone-easily-swappable-parameters): one caller, shcl_load_and_validate_with
	ShclVecS names = v_disavowed_names(schema, tmp, v_pick_reopen);
	if (!names.len) return;
	ShclVecS heads = {0};
	for (size_t k = 0; k < names.len; k++) ShclVecS_push(tmp, &heads, h002_head(tmp, names.data[k]));
	size_t w = 0;
	for (size_t i = 0; i < doc->diags.len; i++) {
		ShclDiag dg = doc->diags.data[i];
		int drop = 0;
		if (strcmp(dg.code, "H002") == 0) {
			ShclStr m = dg.message;
			for (size_t k = 0; k < heads.len; k++) {
				ShclStr h = heads.data[k];
				if (m.n >= h.n && memcmp(m.p, h.p, h.n) == 0) { drop = 1; break; }
			}
		}
		if (!drop) doc->diags.data[w++] = dg;
	}
	doc->diags.len = w;
}

/* The public suppressors own their arena off the frame, so a longjmping
   SHCL_OOM cannot strand it; the failure is handed on once it is freed. */
static void suppress_owned(shcl_doc *schema, shcl_doc *doc, void (*run)(ShclArena *, shcl_doc *, shcl_doc *)) {
	SHCL_VOLATILE_OWNER_BEGIN
	ShclArena *volatile tmp = (ShclArena *)calloc(1, sizeof *tmp);
	if (!tmp) { SHCL_OOM(); abort(); }
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		ShclArena *bad = tmp;
		doc_guard(schema, NULL); doc_guard(doc, NULL);
		arena_free(bad); free(bad);
		SHCL_OOM();
		abort();
	}
	arena_guard(tmp, &panic);
	doc_guard(schema, &panic); doc_guard(doc, &panic);
	run(tmp, schema, doc);
	doc_guard(schema, NULL); doc_guard(doc, NULL);
	ShclArena *done = tmp;
	arena_free(done); free(done);
}
void shcl_suppress_declared_repeats(shcl_doc *schema, shcl_doc *doc) { suppress_owned(schema, doc, suppress_repeats_in); }
void shcl_suppress_declared_reopens(shcl_doc *schema, shcl_doc *doc) { suppress_owned(schema, doc, suppress_reopens_in); }

// How many lines or values parsing dropped that canonical output cannot
// re-emit - bad indentation, an unusable selector, a line past the depth cap.
// Content-malformed lines do NOT count: those are retained as trivia and
// survive a save. Nonzero means a save would delete hand-written content, so
// shcl_save_file refuses then (shcl_save_file_lossy overrides), and
// shcl_save_file_keep_lines does when it cannot keep the lines.
static size_t kept_in(const ShclVecLead *v) {
	size_t n = 0;
	for (size_t i = 0; i < v->len; i++) if (lead_is_kept_line(&v->data[i])) n++;
	return n;
}

static size_t kept_among(const ShclVecAmong *v) {
	size_t n = 0;
	for (size_t i = 0; i < v->len; i++) if (lead_is_kept_line(&v->data[i].lead)) n++;
	return n;
}

/* Kept lines in all of one node's trivia lists. */
static size_t kept_in_lists(const ShclNode *nd) {
	const ShclTrivia *t = nd->trivia;
	if (!t) return 0;
	return kept_in(&t->leading) + kept_in(&t->after) + kept_in(&t->inside) + kept_in(&t->head) + kept_among(&t->among);
}

/* Kept lines in every list of the subtree under the nodes in stack[0..len),
   those nodes included. A stack, since a recursive walk overflowed Windows'
   1 MB main stack on the deepest legal document; each node goes on it once,
   so the node count bounds it. */
static size_t kept_walk(const shcl_doc *d, size_t *stack, size_t len) {
	size_t n = 0;
	while (len) {
		const ShclNode *nd = &NODE(d, stack[--len]);
		n += kept_in_lists(nd);
		for (size_t k = 0; k < nd->children.len; k++) stack[len++] = nd->children.data[k];
	}
	return n;
}

static size_t *kept_stack(const shcl_doc *d) {
	size_t *stack = (size_t *)malloc((d->nodes.len + 1) * sizeof *stack);
	if (!stack) { SHCL_OOM(); abort(); }
	return stack;
}

/* Kept lines in the live tree and the orphans. From ROOT, since a removed node
   stays in the arena. */
static size_t kept_lines(const shcl_doc *d) {
	size_t *stack = kept_stack(d);
	stack[0] = ROOT;
	size_t n = kept_in(&d->orphans) + kept_walk(d, stack, 1);
	free(stack);
	return n;
}

/* Kept lines the document owes and no longer holds. Free on a document that
   never had one. */
static size_t kept_shortfall(const shcl_doc *d) {
	if (d->kept_owed == 0) return 0;
	size_t have = kept_lines(d);
	return have < d->kept_owed ? d->kept_owed - have : 0;
}

/* The kept lines a remove of node takes, by design.md's table: every one
   written inside its block, and the one written as its own line. Read from
   where the lines sit before the edit, so a remove that drops one beside its
   target is caught by the gate rather than allowed. */
static size_t kept_taken(shcl_doc *d, size_t node) {
	const ShclNode *nd = &NODE(d, node);
	size_t n = 0;
	if (nd->trivia) n = kept_in(&nd->trivia->inside) + kept_in(&nd->trivia->head) + kept_among(&nd->trivia->among);
	if (nd->trivia && heads_block(&d->scratch, nd) && lead_is_kept_line(&nd->trivia->leading.data[nd->trivia->leading.len - 1])) n++;
	size_t *stack = kept_stack(d);
	for (size_t k = 0; k < nd->children.len; k++) stack[k] = nd->children.data[k];
	n += kept_walk(d, stack, nd->children.len);
	free(stack);
	return n;
}

size_t shcl_lost_count(const shcl_doc *d) { return d->lost + kept_shortfall(d); }
int shcl_newer_format(const shcl_doc *d) { return d->newer; }

size_t shcl_error_count(const shcl_doc *d) {
	size_t n = 0;
	for (size_t i = 0; i < d->diags.len; i++) if (d->diags.data[i].sev == SHCL_SEV_ERROR) n++;
	return n;
}

/* What a load and validate holds between its calls. Off the frame, so the
   recovery point below can still reach it: a longjmping SHCL_OOM skips this
   frame, and every cut-short call used to keep the document, the schema and
   the validation for good (20260918b item 22). */
typedef struct { shcl_doc *d, *sd; shcl_validation *v; ShclArena tmp; } ShclLoadOwn;

/* sd is the caller's schema, armed for the call and handed back disarmed.
   Validation reads its nodes without allocating on it today, but a cut-short
   call must never leave half a name index on a schema the caller keeps. */
static void load_release(ShclLoadOwn *own, int keep_doc) {
	arena_free(&own->tmp);
	shcl_validation_free(own->v);
	if (!keep_doc && own->sd) index_drop(own->sd);
	doc_guard(own->sd, NULL);
	if (keep_doc) doc_guard(own->d, NULL);
	else shcl_free(own->d);
	free(own);
}

shcl_doc *shcl_load_and_validate(const char *text, size_t len, const char *schema, size_t slen, shcl_strictness s) {
	ShclStr st; st.p = schema ? schema : ""; st.n = schema ? slen : 0;
	if (s_trim(st).n == 0) return shcl_parse_with(text, len, s);
	shcl_doc *sd = shcl_parse(schema, slen);
	if (!sd) return NULL;
	shcl_doc *d = shcl_load_and_validate_with(text, len, sd, s);
	shcl_free(sd);
	return d;
}

shcl_doc *shcl_load_and_validate_with(const char *text, size_t len, shcl_doc *schema, shcl_strictness s) {
	SHCL_VOLATILE_OWNER_BEGIN
	ShclLoadOwn *volatile own = (ShclLoadOwn *)calloc(1, sizeof *own);
	if (!own) return NULL;
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		load_release(own, 0);
		return NULL;
	}
	arena_guard(&own->tmp, &panic);
	shcl_doc *d = own->d = shcl_parse_with(text, len, s);
	if (!d) { load_release(own, 0); return NULL; }
	doc_guard(d, &panic);
	own->sd = schema;
	doc_guard(schema, &panic);
	// shcl_validate would give the same lone V099; a broken schema disavows
	// no hints either, so nothing is suppressed.
	ShclDiag fault;
	if (schema_load_fault(schema, &fault)) {
		push_diag(d, fault.line, fault.sev, fault.code, fault.message);
		load_release(own, 1);
		return d;
	}
	shcl_validation *v = own->v = shcl_validate(d, schema);
	if (!v) { load_release(own, 0); return NULL; }
	// The validate disarmed the document's read arenas on its way out.
	doc_guard(d, &panic);
	for (size_t i = 0; i < v->diags.len; i++) {
		ShclDiag dg = v->diags.data[i];
		/* the validation arena dies below; codes are static strings */
		dg.message = s_dup(&d->arena, dg.message);
		ShclVecDiag_push(&d->arena, &d->diags, dg);
	}
	suppress_repeats_in(&own->tmp, schema, d);
	suppress_reopens_in(&own->tmp, schema, d);
	load_release(own, 1);
	return d;
}

// --- File tier (optional; compile out with -DSHCL_NO_FILE_IO) ----------------

#ifndef SHCL_NO_FILE_IO
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#ifdef _WIN32
	#include <windows.h>
	// The save's temp-file create reads and sets DACLs. mingw links advapi32
	// by default; gcc refuses the pragma it does not know under -Werror.
	#ifdef _MSC_VER
		#pragma comment(lib, "advapi32")
	#endif
	#include <io.h>
	#include <process.h>
	#include <sys/stat.h>
	#include <wchar.h>
#else
	#include <unistd.h>
	#include <sys/stat.h>
	// realpath is XSI; declared here so the single-header build works under a
	// plain -std=c11 -D_POSIX_C_SOURCE consumer too (the symbol is always in
	// libc even when the prototype is feature-gated away).
	extern char *realpath(const char *, char *);
#endif

#ifdef _WIN32
// The narrow file calls read a path in the active code page, so a UTF-8 path
// with anything outside it cannot be opened - or worse, opens a mojibake name
// that round-trips through the same mistake. Convert once and use the wide
// forms. Bad UTF-8 fails (EINVAL) rather than folding to U+FFFD, which would
// quietly name a different file. malloc'd, and the caller frees it.
static wchar_t *s_win_long(wchar_t *w);
static wchar_t *shcl_widen(const char *s) {
	int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
	wchar_t *w = n > 0 ? (wchar_t *)malloc((size_t)n * sizeof(wchar_t)) : NULL;
	if (w) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n);
	else errno = n > 0 ? ENOMEM : EINVAL;
	return w ? s_win_long(w) : NULL;
}

// Rust's LEGACY_MAX_PATH. A full path this long or longer gets the long form, as Rust's std gives every file call.
#define SHCL_WIN_LONG_AT 248

// W as every wide file call can take it: past SHCL_WIN_LONG_AT its full path with the \\?\ prefix, since without the prefix a call refuses a name past MAX_PATH, and only the names a save resolved had it. So a link, a folder, an mtime or a create-only check past MAX_PATH asked about nothing there and answered for a missing file (2026112914530390). The full path first, because the prefix turns off the rewrite of `/`, `.` and `..`. Shorter, and a name already in the \\?\ or \??\ form, stay as given. Takes W and gives it back or frees it; NULL is ENOMEM, or ENAMETOOLONG below.
// A long name that can't take the form is refused, ENAMETOOLONG, rather than passed on: a \\.\ name, or a full path that is neither a drive nor a share. Windows refuses some calls on such a name past MAX_PATH and not others, so each check answered for a missing file, and a save replaced a link and skipped the changed check at exit 0 (2026113009064140). A refusal, since this helper has been fixed twice for names it missed; design.md's table under the long name bullet is the rule.
static wchar_t *s_win_long(wchar_t *w) {
	if (w[0] == L'\\' && (w[1] == L'\\' || w[1] == L'?') && w[2] == L'?' && w[3] == L'\\') return w;
	DWORD need = GetFullPathNameW(w, 0, NULL, NULL);
	if (need < SHCL_WIN_LONG_AT) return w;
	wchar_t *fp = (wchar_t *)malloc((size_t)need * sizeof *fp);
	if (!fp) { free(w); errno = ENOMEM; return NULL; }
	DWORD got = GetFullPathNameW(w, need, fp, NULL);
	int unc = got >= 3 && fp[0] == L'\\' && fp[1] == L'\\' && fp[2] != L'?' && fp[2] != L'.';
	int drive = got >= 3 && fp[1] == L':' && fp[2] == L'\\';
	if (got && got < need && !unc && !drive) { free(fp); free(w); errno = ENAMETOOLONG; return NULL; }
	if (!got || got >= need) { free(fp); return w; }
	const wchar_t *head = unc ? L"\\\\?\\UNC" : L"\\\\?\\";
	size_t hn = wcslen(head), skip = unc ? 1 : 0;
	wchar_t *out = (wchar_t *)malloc((hn + got - skip + 1) * sizeof *out);
	if (!out) { free(fp); free(w); errno = ENOMEM; return NULL; }
	wmemcpy(out, head, hn);
	wmemcpy(out + hn, fp + skip, got - skip + 1);
	free(fp); free(w);
	return out;
}

// For a check that asks what is at a path, after shcl_widen came back NULL: a name that isn't UTF-8 names no file, so 0, and the write that follows fails with EINVAL as every other file call does. Only ENOMEM is out of memory (2026112811091721).
static int s_unnamed(void) {
	if (errno == ENOMEM) { SHCL_OOM(); abort(); }
	return 0;
}

// The Win32 calls report through GetLastError and leave errno alone, and
// errno is what the header promises a failed write describes. The common
// causes map; the rest is EIO, which at least is not "Success".
static int shcl_errno_from_win32(DWORD e) {
	switch (e) {
	case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_DRIVE: case ERROR_BAD_NETPATH: case ERROR_BAD_NET_NAME: return ENOENT;
	case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: case ERROR_USER_MAPPED_FILE: return EACCES;
	case ERROR_ALREADY_EXISTS: case ERROR_FILE_EXISTS: return EEXIST;
	case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: return ENOMEM;
	case ERROR_INVALID_NAME: case ERROR_BAD_PATHNAME: case ERROR_INVALID_PARAMETER: case ERROR_FILENAME_EXCED_RANGE: return EINVAL;
	case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: case ERROR_DISK_QUOTA_EXCEEDED: return ENOSPC;
	case ERROR_WRITE_PROTECT: return EROFS;
	case ERROR_BUSY: return EBUSY;
	case ERROR_DIRECTORY: return ENOTDIR;
	// A link that points at itself. Without this the message read "Invalid
	// argument" where the other three say "too many levels of symbolic links",
	// which is the wording the Save outcomes table uses.
	case ERROR_CANT_RESOLVE_FILENAME: return ELOOP;
	default: return EIO;
	}
}

// stat through the wide calls: 0 with the mtime in Unix seconds in *MTIME, which may be NULL, or the errno. A link is followed, as stat and Rust's metadata follow it. The narrow stat read a UTF-8 name in the code page, and missed every non-ASCII name (2026112914394950). msvcrt's _wstat64 goes through local time, and in winter read a summer mtime an hour early, so a file within the hour after a format's date read as the older format; the file's own time is what Rust reads.
static int shcl_win_stat(const char *path, int64_t *mtime) {
	wchar_t *w = shcl_widen(path);
	if (!w) return errno;
	HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	free(w);
	if (h == INVALID_HANDLE_VALUE) return shcl_errno_from_win32(GetLastError());
	FILETIME ft;
	int ok = GetFileTime(h, NULL, NULL, &ft) != 0;
	CloseHandle(h);
	if (!ok) return EIO;
	// 100 ns ticks from 1601, floored to seconds from 1970, as stat gives them.
	int64_t t = (int64_t)(((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - INT64_C(116444736000000000);
	if (mtime) *mtime = t / 10000000 - (t < 0 && t % 10000000 != 0);
	return 0;
}

static int shcl_publish_new_file(const wchar_t *tmp, const wchar_t *target);

// A scanner or an indexer that opens the fresh temp file blocks the replace and
// the rename both, for a moment, and one try made that a failed save.
#define SHCL_PUBLISH_TRIES 5
#define SHCL_PUBLISH_PAUSE_MS 50

static int shcl_path_there(const wchar_t *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }

// The temp name with its `.tmp` swapped for `.bak`, so the two sit side by side
// and are the same length. The last `.tmp` is the one the save added. Malloc'd
// and the caller frees it; NULL when that fails.
static wchar_t *shcl_backup_name(const wchar_t *tmp) {
	size_t n = wcslen(tmp);
	wchar_t *b = (wchar_t *)malloc((n + 5) * sizeof(wchar_t));
	if (!b) return NULL;
	memcpy(b, tmp, (n + 1) * sizeof(wchar_t));
	wchar_t *name = b;
	for (wchar_t *c = b; *c; c++)
		if (*c == L'\\' || *c == L'/') name = c + 1;
	wchar_t *at = NULL;
	for (wchar_t *p = wcsstr(name, L".tmp"); p; p = wcsstr(p + 1, L".tmp")) at = p;
	if (at) memcpy(at, L".bak", 4 * sizeof(wchar_t));
	else memcpy(b + n, L".bak", 5 * sizeof(wchar_t));
	return b;
}

// The exclusive create of a save's temp file over an existing file. A plain
// create takes the directory's ACL, so the new text of a private config sat
// where others could read it until the replace, and a fallback move published
// that wider ACL. The temp is born with the file's DACL instead. Best effort:
// when that cannot be read, the directory's it is, as for a new file. An fd,
// or -1 with errno set.
static int shcl_create_like(const wchar_t *wfrom, const wchar_t *wto) {
	PSECURITY_DESCRIPTOR sd = NULL;
	DWORD need = 0;
	GetFileSecurityW(wfrom, DACL_SECURITY_INFORMATION, NULL, 0, &need);
	if (need > 0 && (sd = (PSECURITY_DESCRIPTOR)malloc(need)) != NULL && !GetFileSecurityW(wfrom, DACL_SECURITY_INFORMATION, sd, need, &need)) {
		free(sd);
		sd = NULL;
	}
	SECURITY_ATTRIBUTES sa = { (DWORD)sizeof sa, sd, FALSE };
	HANDLE h = CreateFileW(wto, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, sd ? &sa : NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		errno = shcl_errno_from_win32(GetLastError());
		free(sd);
		return -1;
	}
	// A create takes the ACEs but drops the auto-inherited mark, and without it
	// a later change to the directory's ACL does not reach the file once a
	// fallback move makes the temp the config. Setting the same DACL again with
	// the request bit puts it back.
	SECURITY_DESCRIPTOR_CONTROL control = 0;
	DWORD revision = 0;
	if (sd && GetSecurityDescriptorControl(sd, &control, &revision) && (control & SE_DACL_AUTO_INHERITED)
		&& SetSecurityDescriptorControl(sd, SE_DACL_AUTO_INHERIT_REQ, SE_DACL_AUTO_INHERIT_REQ))
		(void)SetFileSecurityW(wto, DACL_SECURITY_INFORMATION, sd);
	free(sd);
	int fd = _open_osfhandle((intptr_t)h, _O_WRONLY | _O_BINARY);
	if (fd < 0) {
		int e = errno;
		CloseHandle(h);
		DeleteFileW(wto);
		errno = e;
	}
	return fd;
}

// ReplaceFile copies the destination's ACLs, security attributes and named
// streams onto the replacement; a move publishes a brand-new file and leaves
// all of it behind. What it does NOT copy is the basic attributes - hidden and
// system - which the save re-applies by hand. It needs the destination to
// exist, and it fails rather than skip a merge it cannot do (no WRITE_DAC,
// say), so a create and any failure fall back to MoveFileEx - which is there
// regardless because C rename() will not replace an existing file on Windows at
// all. WRITE_THROUGH is asked for and documented as unsupported by ReplaceFile;
// the move's own WRITE_THROUGH is the one that means something.
//
// ReplaceFile is given a backup name, because without one a failure between its
// two moves deletes the old file (1176) or leaves it under a name nobody is told
// (1177). With one, 1177 leaves it at the backup and nothing at the target, so
// the old file is put back. If even that fails, neither file is removed, and
// since errno cannot say where they are, the file tier's comment at the top
// does. Any other failure removes the temp file.
static int shcl_publish_file(const wchar_t *tmp, const wchar_t *target) {
	wchar_t *backup = shcl_backup_name(tmp);
	if (!backup) { _wremove(tmp); errno = ENOMEM; return 0; }
	int moved_away = 0;
	DWORD err = 0;
	for (int tries = 1;; tries++) {
		if (!moved_away && shcl_path_there(target)) {
			// The save has gone through, so a backup that will not come off
			// is left rather than failing it.
			if (ReplaceFileW(target, tmp, backup, REPLACEFILE_WRITE_THROUGH, NULL, NULL)) {
				_wremove(backup);
				free(backup);
				return 1;
			}
			moved_away = !shcl_path_there(target) && shcl_path_there(backup);
		}
		if (MoveFileExW(tmp, target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
			if (moved_away) _wremove(backup);
			free(backup);
			return 1;
		}
		err = GetLastError();
		if (tries == SHCL_PUBLISH_TRIES) break;
		Sleep(SHCL_PUBLISH_PAUSE_MS);
	}
	if (shcl_path_there(target) || (moved_away && shcl_publish_new_file(backup, target))) _wremove(tmp);
	free(backup);
	errno = shcl_errno_from_win32(err);
	return 0;
}

// The publish for a save that found nothing at the path, which must not replace
// a file that turned up since. A move without the replace flag refuses an
// existing target, and needs no hard links.
static int shcl_publish_new_file(const wchar_t *tmp, const wchar_t *target) {
	int ok = MoveFileExW(tmp, target, MOVEFILE_WRITE_THROUGH) != 0;
	if (!ok) errno = shcl_errno_from_win32(GetLastError());
	return ok;
}
#endif

#ifdef _WIN32
static char *shcl_resolve_path(const char *file, int for_save);
#endif
static FILE *shcl_fopen_rb(const char *path) {
#ifdef _WIN32
	// Through the same resolver the write side uses, so a read past MAX_PATH
	// works too: the narrow and wide file calls both refuse such a path unless
	// it has the long-path prefix. A path the resolver cannot resolve is
	// opened as given, which is what it did before. A read never probes a
	// dangling link: the probe creates a file where the link points, and a
	// read has nothing to create.
	char *real = shcl_resolve_path(path, 0);
	wchar_t *w = shcl_widen(real ? real : path);
	free(real);
	FILE *f = w ? _wfopen(w, L"rb") : NULL;
	int e = errno; free(w); errno = e;
	return f;
#else
	return fopen(path, "rb");
#endif
}

// Where the directory part of TARGET ends: the last separator, or NULL for a
// bare name. Windows takes either slash, and a path built with the platform
// separator is all backslashes; a drive-relative `C:x` has no separator at all
// and splits after the colon, where the reference's Path::parent splits it.
static const char *shcl_last_sep(const char *target) {
	const char *sep = strrchr(target, '/');
#ifdef _WIN32
	const char *bs = strrchr(target, '\\');
	if (bs && (!sep || bs > sep)) sep = bs;
	if (!sep && target[0] && target[1] == ':') sep = target + 1;
#endif
	return sep;
}

// At most the first 64 bytes of the name, cut where a character starts, so the
// temp's own length is fixed. Keeping the whole name put the temp over the
// filesystem's 255 bytes at a target name in the low 240s - and the exact
// cut-off moved with the width of the process id, so the same file saved on one
// machine and failed on another. Bytes, not characters: 64 characters of four
// bytes each put it back over. A truncated name can collide; the exclusive
// create and the eight attempts already answer that.
static size_t s_tmp_base(const char *b) {
	size_t i = 0;
	while (i < SHCL_TMP_NAME_BYTES && b[i]) i++;
	while (i > 0 && ((unsigned char)b[i] & 0xC0u) == 0x80u) i--;
	return i;
}

#ifdef _WIN32
// The way back from shcl_widen. malloc'd UTF-8 the caller frees; NULL with
// errno saying why.
static char *shcl_narrow(const wchar_t *w) {
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
	char *s = n > 0 ? (char *)malloc((size_t)n) : NULL;
	if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
	else errno = n > 0 ? ENOMEM : EINVAL;
	return s;
}
// Something is at the path and it is not a disk file: a device name such as
// CON, NUL or COM1. An attribute test cannot see one - a device answers
// GetFileAttributes with the same ARCHIVE bit an ordinary file does - so the
// save read it as a file, tried to replace it, and the refusal came from
// whichever later step happened to fail. Answers 0 for a path with nothing at
// it, which is a save's ordinary create.
static int shcl_not_a_disk_file(const char *path) {
	wchar_t *w = shcl_widen(path);
	if (!w) return 0;
	// The handle first, since it is the OS's own answer and it keeps an exotic
	// but real path (a volume-prefixed `\\.\C:\dir\file`) out of the device case.
	HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                       NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h != INVALID_HANDLE_VALUE) {
		DWORD type = GetFileType(h);
		CloseHandle(h); free(w);
		return type != FILE_TYPE_DISK;
	}
	// CON refuses that open outright (ERROR_INVALID_PARAMETER), and a serial
	// port nobody has answers not-found, so a failed open cannot mean "nothing
	// is there". A reserved name resolves into the device namespace from
	// whatever directory it is typed in, and the full path is where that shows:
	// `\\.\CON` against a drive path for an ordinary name. Long paths overflow
	// the buffer and fall through to the create, which is what they did before.
	wchar_t full[MAX_PATH];
	DWORD n = GetFullPathNameW(w, MAX_PATH, full, NULL);
	free(w);
	// A drive after the prefix is a volume path to a file that is not there
	// yet, which a create has to be let through (20260926 item 8).
	int drive = n >= 6 && ((full[4] >= L'A' && full[4] <= L'Z') || (full[4] >= L'a' && full[4] <= L'z')) && full[5] == L':';
	return n > 0 && n < MAX_PATH
	       && full[0] == L'\\' && full[1] == L'\\' && full[2] == L'.' && full[3] == L'\\' && !drive;
}
// A `.` or `..` part in a \\?\ path P. Windows doesn't fold them there, so such a path names nothing.
static int s_win_dot_part(const wchar_t *p) {
	for (const wchar_t *s = p + 4; *s;) {
		const wchar_t *e = s;
		while (*e && *e != L'\\') e++;
		size_t n = (size_t)(e - s);
		if ((n == 1 && s[0] == L'.') || (n == 2 && s[0] == L'.' && s[1] == L'.')) return 1;
		s = *e ? e + 1 : e;
	}
	return 0;
}
// A path with nothing at it, spelled as a file there would be: its folder's
// final path plus the name, as the reference canonicalizes the parent. The
// full path alone keeps a short name such as RUNNER~1, where a file that is
// there comes back long, so one file had two names. FP is a full path.
// malloc'd; NULL when the folder cannot be opened.
static wchar_t *s_win_final_parent(const wchar_t *fp) {
	const wchar_t *sep = wcsrchr(fp, L'\\');
	if (!sep || !sep[1]) return NULL;
	// A folder at a drive's root keeps its separator: C: alone is the drive's
	// current folder, and \\?\C: the volume.
	size_t dn = (size_t)(sep - fp);
	if (dn > 0 && fp[dn - 1] == L':') dn++;
	wchar_t *dir = (wchar_t *)malloc((dn + 1) * sizeof *dir);
	if (!dir) return NULL;
	wmemcpy(dir, fp, dn);
	dir[dn] = L'\0';
	HANDLE h = CreateFileW(dir, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                       NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	free(dir);
	if (h == INVALID_HANDLE_VALUE) return NULL;
	wchar_t *out = NULL;
	DWORD need = GetFinalPathNameByHandleW(h, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
	size_t nn = wcslen(sep + 1);
	if (need && (out = (wchar_t *)malloc(((size_t)need + nn + 2) * sizeof *out))) {
		DWORD got = GetFinalPathNameByHandleW(h, out, need, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
		if (!got || got >= need) { free(out); out = NULL; }
		else {
			if (out[got - 1] != L'\\') out[got++] = L'\\';
			wmemcpy(out + got, sep + 1, nn + 1);
		}
	}
	CloseHandle(h);
	return out;
}
// The path a save actually rewrites. A symlink or junction is followed, so a
// save through a linked-in config replaces the file it points at rather than
// the link - the same thing the POSIX side has always done. The answer comes
// back \\?\-prefixed, which is also what takes a path past MAX_PATH, so the
// prefix is kept only where the name would otherwise be too long for the temp
// file beside it; a short path stays the plain name it was. A file that is not
// there yet has no final path, so its folder's final path is used, or its full
// path prefixed by hand. malloc'd UTF-8; NULL with errno saying why. A read
// passes FOR_SAVE 0 and gets ENOENT for a dangling link rather than the probe
// below.
static char *shcl_resolve_path(const char *file, int for_save) {
	wchar_t *w = shcl_widen(file);
	if (!w) return NULL;
	wchar_t *full = NULL;
	int dotted = 0;
	HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                       NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h != INVALID_HANDLE_VALUE) {
		DWORD need = GetFinalPathNameByHandleW(h, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
		if (need && (full = (wchar_t *)malloc((size_t)need * sizeof *full))
		    && !GetFinalPathNameByHandleW(h, full, need, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS)) {
			free(full); full = NULL;
		}
		CloseHandle(h);
	}
	if (!full) {
		// A dangling link: the open above follows links, so it failed, and the
		// full-path fallback below would name the link itself - so the save
		// would put a regular file where the link was. Windows follows a link
		// on create, so creating through it names the file the link points at;
		// the probe file comes away again and the save publishes there. A link
		// this cannot resolve (it points at a directory, or it cycles) is an
		// error rather than a fall-through, since falling through is what ate
		// the link. Rust and Go create through the link and keep it, and the
		// Save outcomes table in design.md says that is the rule.
		WIN32_FIND_DATAW fd;
		HANDLE fh = FindFirstFileW(w, &fd);
		int is_link = 0;
		if (fh != INVALID_HANDLE_VALUE) {
			is_link = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
			          && (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
			FindClose(fh);
		}
		if (is_link && !for_save) { free(w); errno = ENOENT; return NULL; }
		if (is_link) {
			HANDLE ch = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			                        NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
			if (ch == INVALID_HANDLE_VALUE) { DWORD e = GetLastError(); free(w); errno = shcl_errno_from_win32(e); return NULL; }
			DWORD need = GetFinalPathNameByHandleW(ch, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
			if (need && (full = (wchar_t *)malloc((size_t)need * sizeof *full))
			    && !GetFinalPathNameByHandleW(ch, full, need, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS)) {
				free(full); full = NULL;
			}
			CloseHandle(ch);
			if (!full) { free(w); errno = EIO; return NULL; }
			DeleteFileW(full);
		} else {
			// Not there yet (or not openable): build the long-path spelling from
			// the full path instead. \\server\share becomes \\?\UNC\server\share.
			// A \\?\ path with a `.` or `..` part stays as given, as Rust's resolve leaves it. GetFullPathNameW, the folder's final path and the plain name below each fold them, where every other call takes them as names, so a read and a save reached a file the checks found nothing at (2026120813203719).
			dotted = w[0] == L'\\' && w[1] == L'\\' && w[2] == L'?' && w[3] == L'\\' && s_win_dot_part(w);
			DWORD need = dotted ? (DWORD)wcslen(w) + 1 : GetFullPathNameW(w, 0, NULL, NULL);
			if (!need) { free(w); errno = shcl_errno_from_win32(GetLastError()); return NULL; }
			wchar_t *fp = (wchar_t *)malloc((size_t)need * sizeof *fp);
			if (!fp) { free(w); errno = ENOMEM; return NULL; }
			if (dotted) wmemcpy(fp, w, need);
			else if (!GetFullPathNameW(w, need, fp, NULL)) {
				DWORD e = GetLastError();
				free(fp); free(w); errno = shcl_errno_from_win32(e); return NULL;
			}
			full = dotted ? NULL : s_win_final_parent(fp);
			if (!full) {
				// Already prefixed (`\\?\` or `\\.\`): it is the spelling a caller
				// reaches for past MAX_PATH, and prefixing it again built
				// `\\?\UNC\?\C:\...`, which no create can open. Under MAX_PATH the
				// strip below happened to undo that, so it bit only long paths.
				int pref = fp[0] == L'\\' && fp[1] == L'\\' && (fp[2] == L'?' || fp[2] == L'.') && fp[3] == L'\\';
				int unc = !pref && fp[0] == L'\\' && fp[1] == L'\\';
				size_t fn = wcslen(fp);
				full = (wchar_t *)malloc((fn + 10) * sizeof *full);
				if (!full) { free(fp); free(w); errno = ENOMEM; return NULL; }
				if (pref) wmemcpy(full, fp, fn + 1);
				else {
					const wchar_t *head = unc ? L"\\\\?\\UNC" : L"\\\\?\\";
					size_t hn = wcslen(head), skip = unc ? 1 : 0;
					wmemcpy(full, head, hn);
					wmemcpy(full + hn, fp + skip, fn - skip + 1);
				}
			}
			free(fp);
		}
	}
	free(w);
	char *out = shcl_narrow(full);
	free(full);
	if (!out) return NULL;
	// The temp file sits beside the target with a suffix of its own, so the
	// prefix stays on anything near the limit, not only over it. Below that it
	// comes off, so an ordinary save writes the plain name it always did.
	size_t on = strlen(out);
	if (on + 48 < MAX_PATH && !dotted) {
		if (!strncmp(out, "\\\\?\\UNC\\", 8)) { memmove(out + 2, out + 8, on - 8 + 1); }
		else if (!strncmp(out, "\\\\?\\", 4)) memmove(out, out + 4, on - 4 + 1);
	}
	return out;
}
static char *shcl_resolve_target(const char *file) { return shcl_resolve_path(file, 1); }
#endif

#ifndef _WIN32
static int shcl_names_a_directory(const char *path);
// The path a save actually rewrites. A symlink is followed so the write goes
// through it; realpath does that but needs the target to exist, so a dangling
// link is walked by hand and the file is created where it points. A path that
// is no link at all is a plain create at the path as given. A link cycle is an
// error (errno ELOOP): silently creating a regular file in its place would be
// the exact replacement the symlink walk exists to avoid. malloc'd; NULL with
// errno saying why.
static char *shcl_resolve_target(const char *file) {
	char *p = realpath(file, NULL);
	if (p) return p;
	size_t pn = strlen(file);
	if (!(p = (char *)malloc(pn + 1))) return NULL; // NOLINT(bugprone-assignment-in-if-condition): assign, then test
	memcpy(p, file, pn + 1);
	for (int hop = 0; hop < 40; hop++) {
		size_t cap = 256; char *link = NULL; ssize_t got;
		for (;;) {
			char *grown = (char *)realloc(link, cap);
			// Infer: realloc failed, so link is still the live block.
			// @infer-ignore USE_AFTER_FREE
			if (!grown) { free(link); free(p); return NULL; }
			link = grown;
			got = readlink(p, link, cap);
			if (got < 0 || (size_t)got < cap) break;
			cap *= 2;
		}
		if (got < 0) { free(link); break; }
		link[got] = '\0';
		// A link whose text ends in a separator, `.` or `..` can only reach a
		// directory, and the kernel refuses to create a file through it.
		if (shcl_names_a_directory(link)) { free(link); free(p); errno = EISDIR; return NULL; }
		if (link[0] == '/') { free(p); p = link; continue; }
		// Relative to the link's own directory; a bare name sits in ".".
		const char *slash = strrchr(p, '/');
		size_t dn = slash ? (size_t)(slash - p) : 0;
		char *joined = (char *)malloc(dn + (size_t)got + 3); // NOLINT(clang-analyzer-optin.taint.TaintedAlloc): got is under cap, the buffer readlink filled
		if (!joined) { free(link); free(p); return NULL; }
		if (!slash) { memcpy(joined, "./", 2); memcpy(joined + 2, link, (size_t)got + 1); } // NOLINT(bugprone-not-null-terminated-result): the second copy brings the NUL
		else if (dn == 0) { joined[0] = '/'; memcpy(joined + 1, link, (size_t)got + 1); }
		else { memcpy(joined, p, dn); joined[dn] = '/'; memcpy(joined + dn + 1, link, (size_t)got + 1); }
		free(link); free(p); p = joined;
	}
	{
		char probe[1];
		if (readlink(p, probe, sizeof probe) >= 0) { free(p); errno = ELOOP; return NULL; }
	}
	return p;
}

// fsync the directory a save published into. The fsync on the file only covered
// the file; the rename is a directory change, so without this a power cut right
// after a save can lose the publish and leave the old content. Best effort - a
// filesystem that refuses an fsync on a directory is not a reason to fail a
// write that already succeeded.
static void shcl_sync_dir(const char *target) {
	const char *slash = strrchr(target, '/');
	size_t n = slash ? (size_t)(slash - target) : 0;
	char *dir = (char *)malloc(n + 2);
	if (!dir) return;
	if (!slash) { dir[0] = '.'; n = 1; }
	else if (n == 0) { dir[0] = '/'; n = 1; }
	else memcpy(dir, target, n);
	dir[n] = '\0';
	// codeql[cpp/path-injection] opens the path its caller named, which is the job
	int dfd = open(dir, O_RDONLY);
	if (dfd >= 0) { (void)fsync(dfd); close(dfd); }
	free(dir);
}

// The publish for a save that found nothing at the path, which must not replace
// a file that turned up since. A hard link fails on anything at the target, so
// the check and the publish are one step, and the temp name comes off after.
// The save has gone through by then, so a temp name that will not come off is
// left rather than failing it. A filesystem with no hard links gets a check and
// a rename, which leaves only that short gap.
static int shcl_publish_new_file(const char *tmp, const char *target) {
	if (link(tmp, target) == 0) { (void)unlink(tmp); return 1; }
	if (errno == EEXIST) return 0;
	struct stat st;
	if (lstat(target, &st) == 0) { errno = EEXIST; return 0; }
	if (errno != ENOENT) return 0; // any other answer isn't a free name
	// codeql[cpp/toctou-race-condition] the fallback with no hard links, whose short gap the comment above names
	return rename(tmp, target) == 0;
}

// Move the finished temp file over the target; see the windows one for why that
// is a plain rename only here. A failure removes the temp file.
static int shcl_publish_file(const char *tmp, const char *target) {
	if (rename(tmp, target) == 0) return 1;
	int e = errno;
	(void)unlink(tmp);
	errno = e;
	return 0;
}
#endif

/* A path that names a directory rather than a file: it ends in a separator, or
   its last component is `.` or `..`. The OS refuses to open such a path as a
   regular file, but a path cleanup drops the trailing separator first, so a
   save through `f/.` used to rewrite `f` in some bindings. */
static int shcl_names_a_directory(const char *path) {
	size_t n = strlen(path);
	if (!n) return 0;
	char lastc = path[n - 1];
	if (lastc == '/') return 1;
#ifdef _WIN32
	if (lastc == '\\') return 1;
#endif
	const char *last = shcl_last_sep(path);
	last = last ? last + 1 : path;
	return !strcmp(last, ".") || !strcmp(last, "..");
}

// The file tier's write mechanism (also what the CLI's --write uses): a temp
// file in the same dir, then a rename over the target, so an interrupted write
// can never truncate the config it rewrites. The data is synced before the
// rename so a crash cannot publish an empty file. The target is resolved
// through symlinks first (a dangling link gets its file created where it
// points) and the original's whole mode - setuid, setgid and sticky included,
// as an editor's rewrite would keep it - is copied onto the temp file; other
// hard links to the old inode keep the old content (inherent to rename).
// Returns 1 on success, 0 on failure with errno left describing it, and
// *not_regular set when that is why, since EINVAL could be anything.
// want is what may be at the path, mode is shcl_save_options' mode, and *exists
// is set when something want rules out is there.
// A link at the path as given, which a create-only save refuses. The resolve
// follows a link to nowhere and finds nothing where it points
// (2026110312163207, and on Windows 2026110408432594).
static int s_link_at(const char *path) {
#ifndef _WIN32
	struct stat st;
	return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
#else
	wchar_t *w = shcl_widen(path);
	if (!w) return s_unnamed(); // a name windows can't spell has nothing at it
	DWORD a = GetFileAttributesW(w);
	free(w);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#endif
}

/* What s_write_file_atomic may find at its path. It looks again for itself,
   and a file another save had moved out for a moment can be back by then
   (2026122118092602). */
typedef enum {
	SHCL_EXPECT_ANY,     /* a regular file is replaced */
	SHCL_EXPECT_NO_FILE, /* the changed check found no file, so one there now is SHCL_SAVE_CHANGED */
	SHCL_EXPECT_NOTHING, /* a create-only save: anything there is SHCL_SAVE_EXISTS, a link to nowhere too */
	SHCL_EXPECT_CHANGED, /* s_file_expects only: bytes nobody here has seen, so no write */
	SHCL_EXPECT_NO_MEMORY /* s_file_expects only: the read ran out, and the caller says what that does */
} ShclExpect;

#ifdef _WIN32
// How long a save waits for the others publishing the same file, how long a load does, and the pause between looks.
#define SHCL_SAVE_WAIT_MS 10000
#define SHCL_LOAD_WAIT_MS 1000
#define SHCL_LOCK_PAUSE_MS 5

// The file a save holds open while it publishes. Every binding uses this name. Windows drops a trailing dot or blank and takes what's after a `:` as a stream, so those come off, and each spelling of a file has the one lock. Malloc'd and the caller frees it; NULL with errno set.
static wchar_t *shcl_save_lock_name(const char *target) {
	const char *sep = shcl_last_sep(target), *base = sep ? sep + 1 : target;
	size_t n = strcspn(base, ":"), cut = s_tmp_base(base), cap = strlen(target) + 16;
	while (n && (base[n - 1] == ' ' || base[n - 1] == '.')) n--;
	if (n > cut) n = cut;
	char *name = (char *)malloc(cap);
	if (!name) return NULL;
	snprintf(name, cap, "%.*s.%.*s.tmplock", (int)(base - target), target, (int)n, base);
	wchar_t *w = shcl_widen(name);
	free(name);
	return w;
}

// ReplaceFile moves the old file out before the new one goes in, so a save that makes a new file could publish in between, and the one with the file out then wrote over it, or lost to it (2026122121253805). So one save at a time publishes a file. The lock is a file nobody else can open, and windows removes it when the handle closes, a killed process's too. Taken once the temp file is written, which shows the folder takes files, so a refusal here is another save's lock. 1 with the handle in *LOCK, which is INVALID_HANDLE_VALUE where the volume can't do this, and the save goes on without, as it did before there was a lock. 0 with errno set when the wait ran out.
static int shcl_hold_save_lock(const char *target, HANDLE *lock) {
	*lock = INVALID_HANDLE_VALUE;
	wchar_t *w = shcl_save_lock_name(target);
	if (!w) return 0;
	ULONGLONG from = GetTickCount64();
	for (;;) {
		// a link someone put there is opened itself, never what it points to
		*lock = CreateFileW(w, GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
		DWORD e = *lock == INVALID_HANDLE_VALUE ? GetLastError() : 0;
		if (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION) break;
		if (GetTickCount64() - from >= SHCL_SAVE_WAIT_MS) { free(w); errno = shcl_errno_from_win32(e); return 0; }
		Sleep(SHCL_LOCK_PAUSE_MS);
	}
	free(w);
	return 1;
}

// A save is publishing the file at PATH now. A lock file nobody holds, left by a power cut, opens, and isn't one. A link to a file moved out isn't followed, so a load through one is told it's missing, and its save is still refused.
static int shcl_being_saved(const char *path) {
	char *real = shcl_resolve_path(path, 0);
	wchar_t *w = real ? shcl_save_lock_name(real) : NULL;
	free(real);
	if (!w) return 0;
	HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	int held = h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
	free(w);
	if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
	return held;
}
#endif

// checked is the document whose changed check let the save through, or NULL when none was made.
static ShclExpect s_file_expects(const shcl_doc *d, const char *path);
static int s_write_file_atomic(const char *path, const char *data, size_t n, ShclExpect want, unsigned mode, const shcl_doc *checked, int *not_regular, int *exists) { // NOLINT(bugprone-easily-swappable-parameters): path, then data, as in shcl_write_file_atomic; see 2026101807501110
	if (shcl_names_a_directory(path)) { errno = EISDIR; return 0; }
#ifndef _WIN32
	char *real = shcl_resolve_target(path);
	if (!real) return 0;
	const char *target = real;
	#define SHCL_FILE_CLEANUP() do { free(real); } while (0)
	#define SHCL_FILE_UNLINK() remove(tmp)
#else
	char *real = shcl_resolve_target(path);
	if (!real) return 0;
	const char *target = real;
	wchar_t *wtarget = shcl_widen(target), *wtmp = NULL;
	if (!wtarget) { free(real); return 0; }
	// A read-only file cannot be replaced, and a read-only temp cannot be
	// removed after a failure, so the attribute comes off the target for the
	// publish and goes back on the new file after it - the same outcome as
	// POSIX, where the rename never needed the file writable. Hidden and system
	// ride back the same way: ReplaceFile's documented preserve list does not
	// include the basic attributes, and the fallback move keeps nothing, so a
	// hidden config came back visible.
	#define SHCL_CARRIED_ATTRS ((DWORD)(FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))
	DWORD attrs = GetFileAttributesW(wtarget);
	int read_only = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0;
	DWORD carried = attrs == INVALID_FILE_ATTRIBUTES ? 0 : (attrs & SHCL_CARRIED_ATTRS);
	#define SHCL_FILE_CLEANUP() do { free(real); free(wtarget); free(wtmp); } while (0)
	#define SHCL_FILE_UNLINK() _wremove(wtmp)
#endif
	const char *slash = shcl_last_sep(target);
	size_t tmpcap = strlen(target) + 48;
	char *tmp = (char *)malloc(tmpcap);
	if (!tmp) { SHCL_FILE_CLEANUP(); return 0; }
	// Exclusive create: anything already sitting at the predictable name -
	// including a planted symlink - must fail rather than be written through.
	// A file that already exists keeps its own mode, so its temp is born private
	// and the real mode goes on below - the copy is never briefly readable to
	// anyone the original was not. A file that does not exist yet has no mode to
	// preserve, so it takes the one an ordinary create would: 0666 narrowed by
	// the umask, like every other file the user's tools produce, unless the
	// caller gave one.
	mode &= 0777;
#ifndef _WIN32
	(void)checked;
	struct stat st;
	int have_st = (stat(target, &st) == 0);
	if (want == SHCL_EXPECT_NOTHING && (have_st || lstat(target, &st) == 0 || s_link_at(path))) {
		errno = EEXIST; *exists = 1;
		free(tmp); SHCL_FILE_CLEANUP(); return 0;
	}
	// Only a regular file is replaced. A rename over a FIFO or a device node
	// swaps it for a regular file at exit 0. Save outcomes in design.md is the
	// rule for what a save does with each thing it can find at the path. POSIX
	// has no errno for "not a regular file"; EINVAL is the nearest.
	if (have_st && !S_ISREG(st.st_mode)) {
		errno = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
		*not_regular = !S_ISDIR(st.st_mode);
		free(tmp); SHCL_FILE_CLEANUP(); return 0;
	}
	if (want == SHCL_EXPECT_NO_FILE && have_st) {
		errno = EEXIST; *exists = 1;
		free(tmp); SHCL_FILE_CLEANUP(); return 0;
	}
#else
	(void)mode;
	if (want == SHCL_EXPECT_NOTHING && (attrs != INVALID_FILE_ATTRIBUTES || s_link_at(path))) {
		errno = EEXIST; *exists = 1;
		free(tmp); SHCL_FILE_CLEANUP(); return 0;
	}
	if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
		errno = EISDIR;
		free(tmp); SHCL_FILE_CLEANUP(); return 0;
	}
	// The same rule as the POSIX arm above: only a regular file is replaced. The
	// attribute test alone answers just "is it a directory", and a device has no
	// attributes to test.
	if (shcl_not_a_disk_file(target)) {
		errno = EINVAL;
		*not_regular = 1;
		free(tmp); SHCL_FILE_CLEANUP(); return 0;
	}
	if (want == SHCL_EXPECT_NO_FILE && attrs != INVALID_FILE_ATTRIBUTES) {
		errno = EEXIST; *exists = 1;
		free(tmp); SHCL_FILE_CLEANUP(); return 0;
	}
#endif
	int fd = -1;
	for (int attempt = 0; attempt < 8; attempt++) {
		if (slash) snprintf(tmp, tmpcap, "%.*s.%.*s.tmp%ld.%d", (int)(slash - target + 1), target, (int)s_tmp_base(slash + 1), slash + 1, (long)getpid(), attempt);
		else snprintf(tmp, tmpcap, ".%.*s.tmp%ld.%d", (int)s_tmp_base(target), target, (long)getpid(), attempt);
#ifdef _WIN32
		free(wtmp);
		if (!(wtmp = shcl_widen(tmp))) break;
		fd = attrs != INVALID_FILE_ATTRIBUTES ? shcl_create_like(wtarget, wtmp)
			: _wopen(wtmp, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
		// codeql[cpp/path-injection] opens the path its caller named, which is the job
		fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, have_st || mode ? 0600 : 0666);
#endif
		if (fd >= 0) break;
	}
	if (fd < 0) { free(tmp); SHCL_FILE_CLEANUP(); return 0; }
	FILE *f = fdopen(fd, "wb");
	if (!f) { close(fd); SHCL_FILE_UNLINK(); free(tmp); SHCL_FILE_CLEANUP(); return 0; }
	int ok = (n == 0 || fwrite(data, 1, n, f) == n) && fflush(f) == 0;
#ifdef _WIN32
	ok = ok && _commit(_fileno(f)) == 0;
#else
	ok = ok && fsync(fileno(f)) == 0;
	// On the descriptor, so umask cannot narrow it the way it narrows a create
	// mode, and after the data, because a write by anyone but root clears
	// setuid/setgid. Best effort: a filesystem that cannot store the mode is
	// not a failure.
	// The group first, because a chown clears setuid/setgid on most systems.
	// Best effort like the mode: a caller who is not in the old group keeps its
	// own, which is what it had before this. The owner is not copied - see the
	// file tier in spec.md.
	// The result goes into a variable rather than a (void) cast: glibc marks
	// fchown warn_unused_result, and a cast does not silence that everywhere
	// (gcc 13 on the hosted runner refuses it, gcc 14 here does not).
	if (ok && have_st) { int chown_rc = fchown(fileno(f), (uid_t)-1, st.st_gid); (void)chown_rc; }
	if (ok && have_st) (void)fchmod(fileno(f), st.st_mode & 07777);
	if (ok && !have_st && mode) (void)fchmod(fileno(f), (mode_t)mode); // best effort, and the temp was born private
#endif
	ok = (fclose(f) == 0) && ok;
	// Nothing was at the path when the save started, so nothing that turns up
	// before the publish is written over. A failed replace decides for itself
	// whether the temp file can go, since on windows it may be all that is left.
	int replacing = 0;
#ifdef _WIN32
	// Held past the publish and the attributes after it.
	HANDLE lock = INVALID_HANDLE_VALUE;
	ok = ok && shcl_hold_save_lock(target, &lock);
	// The wait for the lock can be long, and the save it waited for put its own text there, so the changed check is made again under the lock.
	if (ok && checked) {
		ShclExpect now = s_file_expects(checked, path);
		if (now == SHCL_EXPECT_CHANGED) { ok = 0; errno = EEXIST; *exists = 1; }
		// No SHCL_OOM here: a hook that longjmps would leave the lock held and the temp file there (2026122215024877).
		if (now == SHCL_EXPECT_NO_MEMORY) { ok = 0; errno = ENOMEM; }
	}
	if (read_only) SetFileAttributesW(wtarget, attrs & ~(DWORD)FILE_ATTRIBUTE_READONLY);
	if (ok) {
		replacing = attrs != INVALID_FILE_ATTRIBUTES;
		ok = replacing ? shcl_publish_file(wtmp, wtarget) : shcl_publish_new_file(wtmp, wtarget);
		if (!ok && want != SHCL_EXPECT_ANY && errno == EEXIST) *exists = 1;
	}
	if (read_only || carried) {
		DWORD now = GetFileAttributesW(wtarget);
		if (now != INVALID_FILE_ATTRIBUTES)
			SetFileAttributesW(wtarget, now | carried | (read_only ? (DWORD)FILE_ATTRIBUTE_READONLY : 0));
	}
	if (lock != INVALID_HANDLE_VALUE) { int e = errno; CloseHandle(lock); errno = e; }
	#undef SHCL_CARRIED_ATTRS
#else
	if (ok) {
		replacing = have_st;
		ok = replacing ? shcl_publish_file(tmp, target) : shcl_publish_new_file(tmp, target);
		if (!ok && want != SHCL_EXPECT_ANY && errno == EEXIST) *exists = 1;
	}
	if (ok) shcl_sync_dir(target);
#endif
	// The unlink must not overwrite the errno the failure left behind.
	if (!ok && !replacing) { int e = errno; SHCL_FILE_UNLINK(); errno = e; }
	free(tmp);
	SHCL_FILE_CLEANUP();
#undef SHCL_FILE_CLEANUP
#undef SHCL_FILE_UNLINK
	return ok ? 1 : 0;
}

// The reason for errno after a failed write. The windows codes reach errno
// through shcl_errno_from_win32, which sorts them the way the other bindings'
// shared table does.
static shcl_write_status s_write_status_of(int e) {
	switch (e) {
	case ENOENT: case ENOTDIR: return SHCL_WRITE_NOT_FOUND;
	case EACCES: case EPERM: return SHCL_WRITE_PERMISSION_DENIED;
	case ENOSPC: return SHCL_WRITE_DISK_FULL; // NOLINT(bugprone-branch-clone): EDQUOT isn't everywhere, so it can't share this label
#ifdef EDQUOT
	case EDQUOT: return SHCL_WRITE_DISK_FULL;
#endif
	case EROFS: return SHCL_WRITE_READ_ONLY;
	case EISDIR: return SHCL_WRITE_IS_DIRECTORY;
	default: return SHCL_WRITE_OTHER;
	}
}

int shcl_write_file_atomic(const char *path, const char *data, size_t n, shcl_write_status *why) {
	int not_regular = 0, exists = 0;
	int ok = s_write_file_atomic(path, data, n, SHCL_EXPECT_ANY, 0, NULL, &not_regular, &exists);
	if (why) *why = ok ? SHCL_WRITE_OK : not_regular ? SHCL_WRITE_NOT_REGULAR : s_write_status_of(errno);
	return ok;
}

const char *shcl_write_status_name(shcl_write_status s) {
	switch (s) {
	case SHCL_WRITE_OK: return "Ok";
	case SHCL_WRITE_NOT_FOUND: return "NotFound";
	case SHCL_WRITE_UNREADABLE: return "Unreadable";
	case SHCL_WRITE_PERMISSION_DENIED: return "PermissionDenied";
	case SHCL_WRITE_DISK_FULL: return "DiskFull";
	case SHCL_WRITE_READ_ONLY: return "ReadOnly";
	case SHCL_WRITE_IS_DIRECTORY: return "IsDirectory";
	case SHCL_WRITE_NOT_REGULAR: return "NotRegular";
	case SHCL_WRITE_OTHER: return "Other";
	}
	return "Other";
}

// File tier, read half on its own: the text of PATH, malloc'd and
// NUL-terminated (the caller frees it), with *LEN set and *STATUS CLEAN; or
// NULL with the status saying why not - NOT_FOUND, or UNREADABLE for
// everything else (permissions, a directory, bad encoding, or a file past
// MAX_BYTES; 0 is no cap). shcl_load_file is this plus a parse. A consumer
// that needs the exact bytes it last saw - to tell its own save coming back as
// a change notification from somebody else's edit - or a bound on how much it
// will read before a parse, calls this and parses the text itself.
/* The regular file at PATH opened to read, for a check that it didn't change,
   or NULL with *NOT_REGULAR set when something else is there, such as a FIFO
   swapped in, which the open doesn't wait on. */
static FILE *s_fopen_regular(const char *path, int *not_regular) {
	*not_regular = 0;
#ifdef _WIN32
	// A folder won't open to read there, so it's asked first. Windows has no
	// FIFO at a path.
	wchar_t *w = shcl_widen(path);
	if (!w) return NULL; // EINVAL for a name that isn't UTF-8, ENOMEM for no memory
	DWORD a = GetFileAttributesW(w);
	free(w);
	if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) { *not_regular = 1; return NULL; }
	return shcl_fopen_rb(path);
#else
	// The open doesn't wait, and the fstat after it decides, so nothing is
	// asked of the path before it.
	struct stat st;
	int oflags = O_RDONLY | O_NONBLOCK;
#ifdef O_CLOEXEC
	oflags |= O_CLOEXEC;
#endif
	int fd = open(path, oflags);
	if (fd < 0) return NULL;
	int fl = fcntl(fd, F_GETFL);
	if (fl == -1 || fcntl(fd, F_SETFL, fl & ~O_NONBLOCK) == -1 || fstat(fd, &st) != 0) {
		int e = errno; close(fd); errno = e;
		return NULL;
	}
	if (!S_ISREG(st.st_mode)) { close(fd); *not_regular = 1; return NULL; }
	FILE *f = fdopen(fd, "rb");
	// Infer: fdopen failed, so fd is still open and ours to close.
	// @infer-ignore USE_AFTER_FREE
	if (!f) { int e = errno; close(fd); errno = e; }
	return f;
#endif
}

// shcl_read_file, with *err the errno when the open or a read failed, and 0
// for a file over the cap or not UTF-8. With NOT_REGULAR, only a regular file
// is read, as s_fopen_regular says.
static char *s_read_file(const char *path, size_t max_bytes, size_t *len, shcl_file_status *status, int *err, int *not_regular) { // NOLINT(bugprone-easily-swappable-parameters): err is always set, not_regular is NULL for a plain read
	*err = 0;
	FILE *f = not_regular ? s_fopen_regular(path, not_regular) : shcl_fopen_rb(path);
	if (!f && not_regular && *not_regular) {
		if (status) *status = SHCL_FILE_UNREADABLE;
		return NULL;
	}
	if (!f) {
		*err = errno;
		if (status) *status = (*err == ENOENT) ? SHCL_FILE_NOT_FOUND : SHCL_FILE_UNREADABLE;
		return NULL;
	}
	// One byte past the cap is read, so a file exactly at it passes and one
	// over is caught without trusting a length from stat.
	size_t limit = (max_bytes && max_bytes < (size_t)-1) ? max_bytes + 1 : (size_t)-1;
	size_t cap = (size_t)1 << 16, n = 0;
	if (cap > limit) cap = limit;
	char *buf = (char *)malloc(cap + 1);
	int rerr = buf == NULL;
	if (rerr) *err = ENOMEM;
	while (!rerr) {
		if (n == cap) {
			if (cap >= limit) break;
			size_t ncap = cap > limit / 2 ? limit : cap * 2;
			char *nb = (char *)realloc(buf, ncap + 1);
			if (!nb) { rerr = 1; *err = ENOMEM; break; }
			buf = nb; cap = ncap;
		}
		size_t want = cap - n;
		size_t got = fread(buf + n, 1, want, f);
		n += got;
		if (got < want) {
			if (ferror(f)) { rerr = 1; *err = errno ? errno : EIO; } // a directory reads this way on POSIX
			break;
		}
	}
	fclose(f);
	if (!rerr && max_bytes && n > max_bytes) rerr = 1;
	// The read succeeds on any bytes, unlike the reference's read-to-string and
	// python's decoding open - so bad encoding needs its own test, or a binary
	// file loads clean, reads back mangled, and a later save writes the mangled
	// version over the original. Its own copy rather than the CLI's: that one
	// also gates argv and stdin, which exist with the file tier compiled out.
	if (!rerr && !shcl_utf8_valid(buf, n)) rerr = 1;
	if (rerr) {
		free(buf);
		if (status) *status = SHCL_FILE_UNREADABLE;
		return NULL;
	}
	buf[n] = '\0';
	if (len) *len = n;
	if (status) *status = SHCL_FILE_CLEAN;
	return buf;
}

char *shcl_read_file(const char *path, size_t max_bytes, size_t *len, shcl_file_status *status) {
	int err;
#ifdef _WIN32
	// A save on windows has the file out of its path for a moment, and then the open finds nothing, or is refused. Neither is the answer while that save holds its lock, so wait for it and look again (2026122121253805). 2 looks with no lock held settle it, since the save can finish between a look and the one at its lock.
	ULONGLONG from = GetTickCount64();
	for (int quiet = 0; quiet < 2;) {
		char *buf = s_read_file(path, max_bytes, len, status, &err, NULL);
		if (buf || !err || err == ENOMEM || GetTickCount64() - from >= SHCL_LOAD_WAIT_MS) return buf;
		if (shcl_being_saved(path)) { quiet = 0; Sleep(SHCL_LOCK_PAUSE_MS); }
		else quiet++;
	}
	return NULL;
#else
	return s_read_file(path, max_bytes, len, status, &err, NULL);
#endif
}

const char *shcl_schema_status_name(shcl_schema_status s) {
	switch (s) {
	case SHCL_SCHEMA_GOOD: return "Good";
	case SHCL_SCHEMA_NOT_FOUND: return "NotFound";
	case SHCL_SCHEMA_EMPTY: return "Empty";
	case SHCL_SCHEMA_URL: return "Url";
	case SHCL_SCHEMA_NETWORK_PATH: return "NetworkPath";
	case SHCL_SCHEMA_FILE_NOT_FOUND: return "FileNotFound";
	case SHCL_SCHEMA_IS_DIRECTORY: return "IsDirectory";
	case SHCL_SCHEMA_NOT_REGULAR: return "NotRegular";
	case SHCL_SCHEMA_TOO_LARGE: return "TooLarge";
	case SHCL_SCHEMA_UNREADABLE: return "Unreadable";
	}
	return "Unreadable";
}

/* The most a Schema line's file may hold. A regular file can still read
   without end: the kernel's page map has size 0 and reads as hundreds of GiB. */
#define SHCL_SCHEMA_FILE_MAX ((size_t)16 << 20)

/* A malloc'd, NUL-terminated copy of A then B, either of which may hold a
   NUL; *n gets the length. */
static char *s_join_n(const char *a, size_t an, const char *b, size_t bn, size_t *n) {
	char *out = (char *)malloc(an + bn + 1);
	if (!out) { SHCL_OOM(); abort(); }
	if (an) memcpy(out, a, an);
	if (bn) memcpy(out + an, b, bn);
	out[an + bn] = '\0';
	*n = an + bn;
	return out;
}

/* Sets why read_named_schema read nothing: STATUS, and the path then WHY. */
static void s_schema_refuse(shcl_named_schema *ns, shcl_schema_status status, const char *why) {
	free(ns->message);
	ns->status = status;
	size_t wn = strlen(why);
	char *tail = (char *)malloc(wn + 3);
	if (!tail) { SHCL_OOM(); abort(); }
	tail[0] = ':'; tail[1] = ' ';
	memcpy(tail + 2, why, wn + 1);
	ns->message = s_join_n(ns->path, ns->path_len, tail, wn + 2, &ns->message_len); // NOLINT(clang-analyzer-unix.Malloc): ns owns path and message, and shcl_named_schema_free frees both
	free(tail);
}

/* shcl_read_named_schema's read of ns->path: only a regular file, and no
   more of it than SHCL_SCHEMA_FILE_MAX. */
static void s_read_schema_file(shcl_named_schema *ns) {
	const char *path = ns->path;
	if (memchr(path, 0, ns->path_len)) { s_schema_refuse(ns, SHCL_SCHEMA_UNREADABLE, strerror(EINVAL)); return; }
#ifdef _WIN32
	wchar_t *w = shcl_widen(path);
	DWORD attrs = w ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
	free(w);
	int is_dir = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
	if (!is_dir && shcl_not_a_disk_file(path)) { s_schema_refuse(ns, SHCL_SCHEMA_NOT_REGULAR, "not a regular file"); return; }
	if (is_dir) { s_schema_refuse(ns, SHCL_SCHEMA_IS_DIRECTORY, "Is a directory"); return; }
	FILE *f = shcl_fopen_rb(path);
	if (!f) { s_schema_refuse(ns, errno == ENOENT ? SHCL_SCHEMA_FILE_NOT_FOUND : SHCL_SCHEMA_UNREADABLE, strerror(errno)); return; }
	/* Asked again of the handle, since the path can change after the test. */
	if (GetFileType((HANDLE)_get_osfhandle(_fileno(f))) != FILE_TYPE_DISK) {
		fclose(f);
		s_schema_refuse(ns, SHCL_SCHEMA_NOT_REGULAR, "not a regular file");
		return;
	}
#else
	/* Asked before the open too, since opening a FIFO waits for a writer. */
	struct stat st;
	if (stat(path, &st) == 0 && !S_ISREG(st.st_mode)) {
		if (S_ISDIR(st.st_mode)) s_schema_refuse(ns, SHCL_SCHEMA_IS_DIRECTORY, "Is a directory");
		else s_schema_refuse(ns, SHCL_SCHEMA_NOT_REGULAR, "not a regular file");
		return;
	}
	/* The path can turn into a FIFO between the stat and the open, so the open
	   does not wait, and the flag comes straight back off: only the open
	   waits, and the fstat refuses a FIFO before any read. */
	int oflags = O_RDONLY | O_NONBLOCK;
#ifdef O_CLOEXEC
	oflags |= O_CLOEXEC;
#endif
	// codeql[cpp/path-injection] opens the path its caller named, which is the job
	int fd = open(path, oflags);
	if (fd < 0) { s_schema_refuse(ns, errno == ENOENT ? SHCL_SCHEMA_FILE_NOT_FOUND : SHCL_SCHEMA_UNREADABLE, strerror(errno)); return; }
	int fl = fcntl(fd, F_GETFL);
	if (fl == -1 || fcntl(fd, F_SETFL, fl & ~O_NONBLOCK) == -1) {
		int e = errno;
		close(fd);
		s_schema_refuse(ns, SHCL_SCHEMA_UNREADABLE, strerror(e));
		return;
	}
	if (fstat(fd, &st) == 0 && !S_ISREG(st.st_mode)) {
		close(fd);
		if (S_ISDIR(st.st_mode)) s_schema_refuse(ns, SHCL_SCHEMA_IS_DIRECTORY, "Is a directory");
		else s_schema_refuse(ns, SHCL_SCHEMA_NOT_REGULAR, "not a regular file");
		return;
	}
	FILE *f = fdopen(fd, "rb");
	// Infer: fdopen failed, so fd is still open and ours to close.
	// @infer-ignore USE_AFTER_FREE
	if (!f) { int e = errno; close(fd); s_schema_refuse(ns, SHCL_SCHEMA_UNREADABLE, strerror(e)); return; }
#endif
	/* Fixed reads, since the page map refuses one that is not a multiple of 8.
	   Unbuffered, or musl's stdio asks the kernel for the size less a byte plus
	   its own buffer, and the page map refuses that (2026101316013508). One
	   read past the cap is what tells a file at it from one over it. */
	errno = 0;
	if (setvbuf(f, NULL, _IONBF, 0) != 0) {
		int e = errno ? errno : EIO;
		fclose(f);
		s_schema_refuse(ns, SHCL_SCHEMA_UNREADABLE, strerror(e));
		return;
	}
	size_t cap = (size_t)1 << 16, n = 0;
	char *buf = (char *)malloc(cap + 1);
	if (!buf) { fclose(f); SHCL_OOM(); abort(); }
	for (;;) {
		if (cap - n < ((size_t)1 << 16)) {
			char *nb = (char *)realloc(buf, cap * 2 + 1);
			// Infer: realloc failed, so buf is still the live block.
			// @infer-ignore USE_AFTER_FREE
			if (!nb) { free(buf); fclose(f); SHCL_OOM(); abort(); }
			buf = nb; cap *= 2;
		}
		errno = 0;
		size_t got = fread(buf + n, 1, (size_t)1 << 16, f);
		n += got;
		if (n > SHCL_SCHEMA_FILE_MAX) {
			free(buf); fclose(f);
			s_schema_refuse(ns, SHCL_SCHEMA_TOO_LARGE, "too large for a schema, which can't be over 16 MiB");
			return;
		}
		/* Short only at the end or on an error, and reading on from either is
		   no use. */
		if (got < ((size_t)1 << 16)) break;
	}
	if (ferror(f)) {
		int e = errno ? errno : EIO;
		free(buf); fclose(f);
		s_schema_refuse(ns, SHCL_SCHEMA_UNREADABLE, strerror(e));
		return;
	}
	fclose(f);
	if (!shcl_utf8_valid(buf, n)) {
		free(buf);
		s_schema_refuse(ns, SHCL_SCHEMA_UNREADABLE, "stream did not contain valid UTF-8");
		return;
	}
	buf[n] = '\0';
	free(ns->text);
	ns->text = buf; ns->len = n;
	ns->status = SHCL_SCHEMA_GOOD;
}

shcl_named_schema shcl_read_named_schema(const char *text, size_t len, const char *file) {
	shcl_named_schema ns;
	memset(&ns, 0, sizeof ns);
	ns.status = SHCL_SCHEMA_NOT_FOUND;
	ns.text = s_join_n("", 0, "", 0, &ns.len);
	ns.path = s_join_n("", 0, "", 0, &ns.path_len);
	ns.message = s_join_n("", 0, "", 0, &ns.message_len);
	if (!file) file = "";
	shcl_read_str r = s_read_schema_ref_at(text, len, &ns.line);
	if (r.status == SHCL_EMPTY) ns.status = SHCL_SCHEMA_EMPTY;
	if (r.status != SHCL_GOOD) return ns;
	const char *named = r.value.p;
	size_t n = r.value.n;
	int url = 0;
	for (size_t i = 0; i + 3 <= n; i++)
		if (memcmp(named + i, "://", 3) == 0) { url = 1; break; }
	if (url) {
		free(ns.path);
		ns.path = s_join_n(named, n, "", 0, &ns.path_len);
		s_schema_refuse(&ns, SHCL_SCHEMA_URL, "a schema named by URL is not fetched");
		return ns;
	}
	unsigned char c = (unsigned char)named[0];
	int absolute = c == '/';
#ifdef _WIN32
	/* Two separators, or the NT prefix, name a share or a device, and a line
	   in a file someone else wrote must not reach another host. */
	int two = n >= 2 && (named[0] == '/' || named[0] == '\\') && (named[1] == '/' || named[1] == '\\');
	if (two || (n >= 4 && memcmp(named, "\\??\\", 4) == 0)) {
		free(ns.path);
		ns.path = s_join_n(named, n, "", 0, &ns.path_len);
		s_schema_refuse(&ns, SHCL_SCHEMA_NETWORK_PATH, "a Schema line can't name a network or device path");
		return ns;
	}
	absolute = absolute || c == '\\' || (n >= 2 && named[1] == ':' && (c | 0x20) >= 'a' && (c | 0x20) <= 'z');
#endif
	size_t start = file_name_start(file);
	free(ns.path);
	if (absolute) ns.path = s_join_n(named, n, "", 0, &ns.path_len);
	else if (start == 0) ns.path = s_join_n("./", 2, named, n, &ns.path_len);
	else ns.path = s_join_n(file, start, named, n, &ns.path_len);
	s_read_schema_file(&ns);
	return ns;
}

void shcl_named_schema_free(shcl_named_schema *ns) {
	if (!ns) return;
	free(ns->text); free(ns->path); free(ns->message);
	memset(ns, 0, sizeof *ns);
}

// Anything at all at the path as given, a link to nowhere included.
static int s_something_at(const char *path) {
#ifdef _WIN32
	wchar_t *w = shcl_widen(path);
	if (!w) return s_unnamed();
	int there = GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES;
	free(w);
	return there;
#else
	struct stat st;
	return lstat(path, &st) == 0;
#endif
}

/* 1 with path's mtime in Unix seconds in *out, or 0 when it can't be read or
   is before 1970, which shcl_find_format would ignore anyway. -1 out of
   memory, on windows only, where the caller frees what it holds first. */
static int s_file_mtime(const char *path, int64_t *out) {
#ifdef _WIN32
	int64_t t = 0;
	int e = shcl_win_stat(path, &t);
	if (e == ENOMEM) return -1;
	if (e || t < 0) return 0;
	*out = t;
	return 1;
#else
	struct stat st;
	if (stat(path, &st) != 0 || st.st_mtime < 0) return 0;
	*out = (int64_t)st.st_mtime;
	return 1;
#endif
}

/* Every load that reads a file comes here, as the reference's load_file_any:
   read, parse, and keep the text for a save's changed check. A file that could
   not be read gives a save nothing to compare, so its bytes are as unread as a
   parsed document's. migrate says to parse the migrated text, with from the
   caller's format or NULL. */
/* E031's message, on a load with migrate. */
#define SHCL_READS_2_WAYS "the line reads one way under the format the file was written in and another under these rules, so it was kept as typed; upgrade with --from, or an edit of the line, settles it"

/* With a from before this major, the lines of a file whose stamp names this major, as `3.0`, a pin or beta1's `Format 3`, that the upgrade with the same from rewrites, or refuses over as reading 2 ways or splitting a raw block, where the load with migrate reads the file as it is, since the stamp says it was converted. Only a file that loads with an error has any, as the upgrade leaves a clean one. Their number, into the malloc'd *lines. A load with migrate gives each an E031 and counts it lost, and the save refuses (2026120116172612). */
static size_t s_kept_by_stamp(const char *text, size_t len, const int64_t *mtime, const char *from, size_t **lines) {
	*lines = NULL;
	if (!from || !shcl_known_format(from)) return 0;
	ShclStamp named = stamp_of(text, len);
	if (named.status != SHCL_GOOD || named.value != SHCL_FORMAT_MAJOR || names_newer(named)) return 0;
	const char *format = NULL;
	from_format(text, len, mtime, from, &format);
	ShclStep step = s_step_of(text, len, from, format);
	if (step.kind != SHCL_STEP_V2) return 0;
	shcl_doc *before = shcl_parse(text, len);
	if (!before) { SHCL_OOM(); abort(); }
	size_t errors = shcl_error_count(before);
	shcl_free(before);
	if (!errors) return 0;
	size_t *split = NULL, nsplit = 0, *apart = NULL, napart = 0, n = 0;
	shcl_migration m = migrate_text(text, len, 1, 0, 1, step, 0, &split, &nsplit, &apart, &napart, NULL);
	if (!m.text) { SHCL_OOM(); abort(); }
	s_lines_apart(text, len, m.text, m.len, 1, lines, &n);
	free(m.text);
	size_t *all = (size_t *)realloc(*lines, (n + nsplit + napart + 1) * sizeof *all);
	if (!all) { SHCL_OOM(); abort(); }
	if (nsplit) memcpy(all + n, split, nsplit * sizeof *all);
	n += nsplit;
	if (napart) memcpy(all + n, apart, napart * sizeof *all);
	n += napart;
	free(split); free(apart);
	qsort(all, n, sizeof *all, size_cmp);
	size_t kept = 0;
	for (size_t k = 0; k < n; k++)
		if (!kept || all[k] != all[kept - 1]) all[kept++] = all[k];
	*lines = all;
	return kept;
}

/* An E031 error on each line, kept as typed since it reads 2 ways, and each counts lost. Sorts apart. */
static void s_kept_2_ways(shcl_doc *d, size_t *apart, size_t napart) {
	/* Counted here rather than in the funnel, since these lines come from the upgrade with the same from, after the parse. */
	d->lost += napart;
	if (!napart) return;
	/* One merge from the back, each after the diagnostics on its line, since an insert per line went quadratic on a file with many (2026121611225671). */
	qsort(apart, napart, sizeof *apart, size_cmp);
	ShclStr msg = s_lit(SHCL_READS_2_WAYS);
	size_t i = d->diags.len;
	for (size_t k = 0; k < napart; k++) push_diag(d, 0, SHCL_SEV_ERROR, "E031", msg);
	ShclDiag *dg = d->diags.data, e031 = dg[d->diags.len - 1];
	size_t j = napart, at = d->diags.len;
	while (j) {
		if (i && dg[i - 1].line > apart[j - 1]) dg[--at] = dg[--i];
		else { e031.line = apart[--j]; dg[--at] = e031; }
	}
}

static shcl_doc *s_load_file_any(const char *path, shcl_strictness s, int keep, int migrate, const char *from, shcl_file_status *status) { // NOLINT(bugprone-easily-swappable-parameters): the reference's order, and the 3 callers sit below
	size_t len = 0;
	shcl_file_status st = SHCL_FILE_UNREADABLE;
	char *buf = shcl_read_file(path, 0, &len, &st);
	if (status) *status = st;
	shcl_doc *d;
	// A name no format has converts nothing, and the load says so, as a
	// schema that doesn't load is a V099 at line 0.
	int bad_from = migrate && from && !shcl_known_format(from);
	int64_t mtime = 0;
	int timed = buf ? s_file_mtime(path, &mtime) : 0;
#ifdef _WIN32
	if (timed < 0) { free(buf); return NULL; } // a load gives NULL for this, and never reaches SHCL_OOM
#endif
	const int64_t *mt = timed ? &mtime : NULL;
	size_t mig_ambiguous = 0;
	if (buf && migrate && !bad_from) {
		// from names the format, whatever the stamp and the mtime say.
		const char *format = NULL;
		int told = from_format(buf, len, mt, from, &format);
		if (!told) format = shcl_find_format(buf, len, mt);
		shcl_migration mig = s_convert(buf, len, from, format, told);
		if (!mig.text) { free(buf); return NULL; }
		mig_ambiguous = mig.ambiguous;
		d = keep ? shcl_parse_keep_lines(mig.text, mig.len, s) : shcl_parse_with(mig.text, mig.len, s);
		free(mig.text);
		// migrate's count, summed as a merge sums a layer's. Its lines are gone
		// before the parse sees the text, so the funnel never meets them.
		if (d) d->lost += mig.lost;
	} else {
		d = !buf ? shcl_parse_with("", 0, s) : keep ? shcl_parse_keep_lines(buf, len, s) : shcl_parse_with(buf, len, s);
	}
	if (d && buf && bad_from) {
		ShclSB m = {0};
		sb_puts(&d->arena, &m, "no format has the name ");
		sb_putS(&d->arena, &m, v_one_line_in(&d->arena, s_lit(from), "'", "'"));
		sb_puts(&d->arena, &m, " given as from, so the file was read as it is");
		push_diag(d, 0, SHCL_SEV_ERROR, "E030", sb_S(&m));
		ShclDiag first = d->diags.data[d->diags.len - 1];
		memmove(d->diags.data + 1, d->diags.data, (d->diags.len - 1) * sizeof *d->diags.data);
		d->diags.data[0] = first;
	}
	// The file's own bytes, so a save over it is no change.
	if (d && buf) {
		d->read_text = buf; d->read_len = len;
		if (mt) { d->read_mtime = mtime; d->has_mtime = 1; }
		// The migrated document is converted, so only a line the upgrade with the same from refuses holds a save back.
		if (migrate && !bad_from) {
			size_t *apart = NULL, napart = 0;
			shcl_upgraded up = s_upgrade_at(buf, len, mt, from, 0, &apart, &napart);
			d->older = (up.errors_left_n ? up.errors_left[0] : napart ? apart[0] : 0) + 1;
			shcl_upgraded_free(&up);
			/* A piece that reads 2 ways stays as typed, which the upgrade refuses over, so each line is lost and said (2026120219214186). */
			if (mig_ambiguous) s_kept_2_ways(d, apart, napart);
			free(apart);
			/* A stamp naming this major keeps an older from from the conversion, where the upgrade with it takes the file as that format, so each line it would rewrite is kept as typed, said and lost (2026120116172612). */
			size_t *kept = NULL;
			size_t nkept = s_kept_by_stamp(buf, len, mt, from, &kept);
			s_kept_2_ways(d, kept, nkept);
			if (d->older == 1 && nkept) d->older = kept[0] + 1;
			free(kept);
		}
		buf = NULL;
	}
	free(buf);
	if (!d || st != SHCL_FILE_CLEAN || !status) return d;
	for (size_t i = 0; i < d->diags.len; i++)
		if (d->diags.data[i].sev == SHCL_SEV_ERROR) { *status = SHCL_FILE_HAD_ERRORS; break; }
	return d;
}

// File tier, load half: read and parse PATH. Never fails - the document
// always comes back usable (empty when the file could not be read), and the
// status out-param separates the four cases consumers otherwise confuse:
// absent, present-but-unreadable, parsed with errors, clean.
shcl_doc *shcl_load_file_with(const char *path, shcl_strictness s, shcl_file_status *status) {
	return s_load_file_any(path, s, 0, 0, NULL, status);
}

const char *shcl_file_status_name(shcl_file_status s) {
	switch (s) { case SHCL_FILE_CLEAN: return "Clean"; case SHCL_FILE_HAD_ERRORS: return "HadErrors"; case SHCL_FILE_NOT_FOUND: return "NotFound"; case SHCL_FILE_UNREADABLE: return "Unreadable"; }
	return "Clean";
}

shcl_doc *shcl_load_file(const char *path, shcl_file_status *status) {
	return shcl_load_file_with(path, SHCL_STANDARD, status);
}

// shcl_load_file_with, keeping the text for shcl_to_text_keep_lines.
shcl_doc *shcl_load_file_keep_lines(const char *path, shcl_strictness s, shcl_file_status *status) {
	return s_load_file_any(path, s, 1, 0, NULL, status);
}

shcl_doc *shcl_load_file_opts(const char *path, shcl_strictness s, shcl_load_options opts, shcl_file_status *status) {
	return s_load_file_any(path, s, opts.keep_lines != 0, opts.migrate != 0, opts.from, status);
}

// File tier, save half: write the document's canonical text to PATH through
// shcl_write_file_atomic. SHCL_SAVE_OK on success. Refuses when the write
// would delete content from the file (shcl_lost_count) - that is
// SHCL_SAVE_REFUSED, distinct from SHCL_SAVE_FAILED so the caller need not
// guess which happened; shcl_save_file_lossy writes anyway. Refuses with
// SHCL_SAVE_CHANGED when something is at PATH now and it is neither what the
// load read nor what this document's last save wrote, so another program's
// edit, or a file nobody read, is not lost; the force option writes anyway.
// Nothing at PATH is written, as a save-as to a new name. A document from a
// newer format is SHCL_SAVE_TOO_NEW (shcl_newer_format).
shcl_save_result shcl_save_file(shcl_doc *d, const char *path, shcl_write_status *why) {
	shcl_save_options o = {0};
	return shcl_save_file_with(d, path, o, NULL, why);
}

// shcl_save_file without the lost-content gate: writes even when the
// write deletes content from the file. The caller owns that choice. Never returns
// SHCL_SAVE_REFUSED - the gate is the one thing it skips. The changed check
// still applies.
shcl_save_result shcl_save_file_lossy(shcl_doc *d, const char *path, shcl_write_status *why) {
	shcl_save_options o = {0};
	o.lossy = 1;
	return shcl_save_file_with(d, path, o, NULL, why);
}

// shcl_save_file with shcl_to_text_keep_lines: *kept (when not NULL) is 1 when
// it kept the lines, 0 when it wrote the canonical form instead. A line the
// load dropped comes back as written when the lines are kept, so this refuses
// the way shcl_save_file does only when it would write canonical.
shcl_save_result shcl_save_file_keep_lines(shcl_doc *d, const char *path, int *kept, shcl_write_status *why) {
	shcl_save_options o = {0};
	o.keep_lines = 1;
	return shcl_save_file_with(d, path, o, kept, why);
}

static int s_same_bytes(const char *a, size_t an, const char *b, size_t bn) {
	return a && an == bn && (an == 0 || memcmp(a, b, an) == 0);
}

/* What the write may find at PATH, as given and read now, or SHCL_EXPECT_CHANGED
   when its bytes are neither what the load read nor what the last save wrote.
   Nothing there means no bytes to lose, so a save-as to a new name and a file
   removed since the load are written, as an editor writes them, but only as a
   new file. Content only, so a touch alone is no change. Something that
   isn't a regular file is left to the write, which refuses it, and so is a
   path the write can't reach a file through: part of it a file, a folder not
   there, or a link cycle. A file that can't be read is a change, since the
   rename that replaces it needs no read access. */
static ShclExpect s_file_expects(const shcl_doc *d, const char *path) {
	size_t n = 0;
	shcl_file_status st = SHCL_FILE_UNREADABLE;
	int err = 0, not_regular = 0;
	char *now = s_read_file(path, 0, &n, &st, &err, &not_regular);
	if (now) {
		int same = s_same_bytes(d->read_text, d->read_len, now, n) || s_same_bytes(d->saved_text, d->saved_len, now, n);
		free(now);
		return same ? SHCL_EXPECT_ANY : SHCL_EXPECT_CHANGED;
	}
	if (not_regular) return SHCL_EXPECT_NO_FILE;
	if (st == SHCL_FILE_NOT_FOUND || err == ENOTDIR || err == ELOOP) return SHCL_EXPECT_NO_FILE;
	if (err == ENOMEM) return SHCL_EXPECT_NO_MEMORY;
#ifdef _WIN32
	// A name that isn't UTF-8 names no file there, so the write gives its EINVAL rather than this a Changed. A long name shcl_widen refuses gets the write's ENAMETOOLONG the same way.
	if (err == EINVAL && !shcl_utf8_valid(path, strlen(path))) return SHCL_EXPECT_NO_FILE;
	if (err == ENAMETOOLONG) return SHCL_EXPECT_NO_FILE;
#endif
	return SHCL_EXPECT_CHANGED;
}

// Runs when a save's check finds nothing at the path, a create-only save's create check or another's changed check. The test runners define it before the implementation to make the file there, as a racing save would.
#ifndef SHCL_AFTER_CREATE_CHECK
	#define SHCL_AFTER_CREATE_CHECK(path) ((void)0)
#endif

shcl_save_result shcl_save_file_with(shcl_doc *d, const char *path, shcl_save_options opts, int *kept, shcl_write_status *why) {
	if (kept) *kept = 0;
	if (why) *why = SHCL_WRITE_OK;
	// First, and no option overrides it: whatever else is true, the save
	// would write a newer format's lines by these rules.
	if (d->newer) return SHCL_SAVE_TOO_NEW;
	// Then the stamp this save writes would say lines an older format wrote were this one's.
	if (shcl_old_format_line(d)) return SHCL_SAVE_OLD_FORMAT;
	// The document keeps the block whether or not the write goes, so the next
	// save, with the option or not, writes it again.
	if (opts.banner) shcl_set_banner(d, 1);
	ShclStr t;
	int k = 0;
	if (opts.keep_lines) k = keep_text_stamped(d, &t);
	else t = canonical_stamped(d);
	if (!opts.lossy && !k && shcl_lost_count(d) > 0) return SHCL_SAVE_REFUSED;
	// The is-a-directory rows of Save outcomes answer before the checks,
	// which would read such a path as a change or as something there.
	if (shcl_names_a_directory(path)) {
		if (why) *why = SHCL_WRITE_IS_DIRECTORY;
		errno = EISDIR;
		return SHCL_SAVE_FAILED;
	}
	// Before the changed check, so a create that loses to another program is
	// told the file is there.
	if (opts.create) {
		if (s_something_at(path)) return SHCL_SAVE_EXISTS;
		SHCL_AFTER_CREATE_CHECK(path);
	}
	// The bytes at the path have to be ones this document has seen there,
	// whatever file the path names now. That's a check and not a lock: an edit
	// between it and the rename is still lost.
	ShclExpect want = opts.force ? SHCL_EXPECT_ANY : s_file_expects(d, path);
	if (want == SHCL_EXPECT_NO_MEMORY) { SHCL_OOM(); abort(); }
	if (want == SHCL_EXPECT_CHANGED) {
		// A create whose check found nothing, meeting a file here, lost the race to whatever made it, so it gets the create's refusal, as the order above says (2026113010332686).
		if (opts.create && s_something_at(path)) return SHCL_SAVE_EXISTS;
		return SHCL_SAVE_CHANGED;
	}
	if (opts.create) want = SHCL_EXPECT_NOTHING;
	else if (want == SHCL_EXPECT_NO_FILE) SHCL_AFTER_CREATE_CHECK(path);
	// Taken before the write, so running out after it cannot leave the record
	// naming text the file no longer holds.
	char *wrote = (char *)malloc(t.n + 1);
	if (!wrote) { SHCL_OOM(); abort(); }
	if (kept) *kept = k;
	int not_regular = 0, exists = 0;
	if (!s_write_file_atomic(path, t.p, t.n, want, opts.mode, want == SHCL_EXPECT_ANY && !opts.force ? d : NULL, &not_regular, &exists)) {
		free(wrote);
		if (exists) return opts.create ? SHCL_SAVE_EXISTS : SHCL_SAVE_CHANGED;
		if (why) *why = not_regular ? SHCL_WRITE_NOT_REGULAR : s_write_status_of(errno);
		return SHCL_SAVE_FAILED;
	}
	if (t.n) memcpy(wrote, t.p, t.n);
	wrote[t.n] = '\0';
	free(d->saved_text);
	d->saved_text = wrote; d->saved_len = t.n;
	return SHCL_SAVE_OK;
}

/* An upgrade's failure message, malloc'd into *out when the caller asked for
   one, and the error handed back. */
static shcl_upgrade_error upgrade_fail(char **out, shcl_upgrade_error e, const char *fmt, ...) {
	if (!out) return e;
	va_list ap;
	va_start(ap, fmt);
	// Infer: C99 lets vsnprintf take NULL with a size of 0, to measure.
	// @infer-ignore NULLPTR_DEREFERENCE
	int n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	char *m = (char *)malloc(n > 0 ? (size_t)n + 1 : 1);
	if (!m) { SHCL_OOM(); abort(); }
	m[0] = 0;
	va_start(ap, fmt);
	if (n > 0) vsnprintf(m, (size_t)n + 1, fmt, ap);
	va_end(ap);
	*out = m;
	return e;
}

/* "5, 9, 12", malloc'd. */
static char *upgrade_lines(const size_t *lines, size_t n) {
	size_t cap = n * 22 + 1;
	char *s = (char *)malloc(cap);
	if (!s) { SHCL_OOM(); abort(); }
	size_t at = 0;
	s[0] = 0;
	for (size_t i = 0; i < n; i++) {
		int k = snprintf(s + at, cap - at, i ? ", %zu" : "%zu", lines[i]);
		if (k < 0 || (size_t)k >= cap - at) break;
		at += (size_t)k;
	}
	return s;
}

/* The file still holds the bytes last read from it. */
static int upgrade_holds(const char *path, const char *text, size_t len) { // NOLINT(bugprone-easily-swappable-parameters): path, then the text read from it; a swap refuses
	size_t n = 0;
	int err = 0, not_regular = 0;
	char *now = s_read_file(path, 0, &n, NULL, &err, &not_regular);
	int same = now && n == len && (len == 0 || memcmp(now, text, len) == 0);
	free(now);
	return same;
}

static void upgrade_remove(const char *name) {
#ifdef _WIN32
	wchar_t *w = shcl_widen(name);
	if (w) _wremove(w);
	free(w);
#else
	(void)remove(name);
#endif
}

// The reason that goes with an upgrade's failure, into *why when the caller
// asked for one.
static shcl_upgrade_error upgrade_why(shcl_write_status *why, shcl_write_status st, shcl_upgrade_error e) {
	if (why) *why = st;
	return e;
}

/* The file shcl_write_backup or shcl_upgrade_file keeps is there and is a
   regular file. A FIFO or a device would block the read or be replaced by a
   file, and text passed where the file goes got a backup named after it
   (2026101807501110). Any other failure is left to the read or the create,
   whose path shares every folder with this one. */
static shcl_upgrade_error s_check_kept_file(const char *path, char **message, shcl_write_status *why) {
#ifdef _WIN32
	wchar_t *w = shcl_widen(path);
	DWORD attrs = w ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
	DWORD err = w && attrs == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
	free(w);
	if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return upgrade_fail(message, SHCL_UPGRADE_NOT_FOUND, "%s: no such file", path);
	int is_dir = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
	if (is_dir || shcl_not_a_disk_file(path))
		return upgrade_why(why, is_dir ? SHCL_WRITE_IS_DIRECTORY : SHCL_WRITE_NOT_REGULAR,
			upgrade_fail(message, SHCL_UPGRADE_IO, "%s: not a regular file", path));
#else
	struct stat st;
	if (stat(path, &st) == 0) {
		if (!S_ISREG(st.st_mode))
			return upgrade_why(why, S_ISDIR(st.st_mode) ? SHCL_WRITE_IS_DIRECTORY : SHCL_WRITE_NOT_REGULAR,
				upgrade_fail(message, SHCL_UPGRADE_IO, "%s: not a regular file", path));
	} else if (errno == ENOENT) {
		return upgrade_fail(message, SHCL_UPGRADE_NOT_FOUND, "%s: no such file", path);
	}
#endif
	return SHCL_UPGRADE_OK;
}

shcl_upgrade_error shcl_write_backup(const char *file, const char *text, size_t len, uint32_t format, char **name, char **message, shcl_write_status *why) { // NOLINT(bugprone-easily-swappable-parameters): the reference's order; a swap is refused when the text names no regular file (2026101807501110)
	if (name) *name = NULL;
	if (message) *message = NULL;
	if (why) *why = SHCL_WRITE_OK;
	char *bk = shcl_backup_file_name(file, format);
	shcl_upgrade_error kept = s_check_kept_file(file, message, why);
	if (kept != SHCL_UPGRADE_OK) {
		free(bk);
		return kept;
	}
#ifdef _WIN32
	/* A new file takes the directory's ACL, so the backup is born with the
	   original's DACL instead (shcl_create_like). */
	wchar_t *wfile = shcl_widen(file), *wbk = shcl_widen(bk);
	int fd = wfile && wbk ? shcl_create_like(wfile, wbk) : -1;
	int e = errno;
	free(wfile); free(wbk);
	errno = e;
#else
	// codeql[cpp/path-injection] opens the path its caller named, which is the job
	int fd = open(bk, O_WRONLY | O_CREAT | O_EXCL, 0600);
#endif
	if (fd < 0) {
		int ce = errno;
		if (ce != EEXIST && why) *why = s_write_status_of(ce);
		shcl_upgrade_error r = ce == EEXIST
			? upgrade_fail(message, SHCL_UPGRADE_BACKUP_TAKEN, "%s: already exists; the original would be kept there, so nothing was written", bk)
			: upgrade_fail(message, SHCL_UPGRADE_IO, "%s: %s", bk, strerror(ce));
		free(bk);
		return r;
	}
	FILE *f = fdopen(fd, "wb");
	int ok = f != NULL;
	if (!f) close(fd);
	ok = ok && (len == 0 || fwrite(text, 1, len, f) == len) && fflush(f) == 0;
#ifdef _WIN32
	ok = ok && _commit(_fileno(f)) == 0;
#else
	/* The group first, since a chown clears setuid/setgid. Best effort, the
	   way the save keeps both; fchown is warn_unused_result, and a cast does
	   not silence that everywhere. */
	struct stat st;
	if (ok && stat(file, &st) == 0) {
		int chown_rc = fchown(fileno(f), (uid_t)-1, st.st_gid);
		(void)chown_rc;
		(void)fchmod(fileno(f), st.st_mode & 07777);
	}
	ok = ok && fsync(fileno(f)) == 0;
#endif
	int e2 = errno;
	if (f) ok = (fclose(f) == 0) && ok;
	if (!ok) {
		upgrade_remove(bk);
		if (why) *why = s_write_status_of(e2);
		upgrade_fail(message, SHCL_UPGRADE_IO, "%s: %s", bk, strerror(e2));
		free(bk);
		return SHCL_UPGRADE_IO;
	}
	if (name) *name = bk;
	else free(bk);
	return SHCL_UPGRADE_OK;
}

shcl_upgrade_error shcl_upgrade_file(const char *path, const char *from, int banner, shcl_upgraded *out, char **message, shcl_write_status *why) { // NOLINT(bugprone-easily-swappable-parameters): public, in the reference's order; a swap refuses
	if (message) *message = NULL;
	if (why) *why = SHCL_WRITE_OK;
	memset(out, 0, sizeof *out);
	if (from && !shcl_known_format(from)) {
		ShclArena a = {0, 0, 0, 0, 0};
		ShclStr shown = v_one_line_in(&a, s_lit(from), "'", "'");
		shcl_upgrade_error r = upgrade_fail(message, SHCL_UPGRADE_BAD_FROM, "%s: no format has the name %.*s given as from; nothing written", path, (int)shown.n, shown.p);
		arena_free(&a);
		return r;
	}
	shcl_upgrade_error kept = s_check_kept_file(path, message, why);
	if (kept != SHCL_UPGRADE_OK) return kept;
	size_t len = 0;
	shcl_file_status fst = SHCL_FILE_UNREADABLE;
	int rerr = 0;
	/* The errno too, since the status alone would hide the system's reason
	   (2026101514324707). */
	char *text = s_read_file(path, 0, &len, &fst, &rerr, NULL);
	if (!text) {
		if (fst == SHCL_FILE_NOT_FOUND) return upgrade_fail(message, SHCL_UPGRADE_NOT_FOUND, "%s: no such file", path);
		if (rerr) return upgrade_why(why, s_write_status_of(rerr), upgrade_fail(message, SHCL_UPGRADE_IO, "%s: %s", path, strerror(rerr)));
		return upgrade_why(why, SHCL_WRITE_UNREADABLE, upgrade_fail(message, SHCL_UPGRADE_IO, "%s: can't be read as UTF-8 text", path));
	}
	int64_t mtime = 0;
	int timed = s_file_mtime(path, &mtime);
#ifdef _WIN32
	if (timed < 0) { free(text); SHCL_OOM(); abort(); }
#endif
	shcl_upgraded up = shcl_upgrade_dated(text, len, timed ? &mtime : NULL, from, banner);
	shcl_upgrade_error r = SHCL_UPGRADE_OK;
	if (up.current) { // NOLINT(bugprone-branch-clone): already current and just written both hand the result back
		*out = up;
	} else if (up.ambiguous != 0) {
		r = upgrade_fail(message, SHCL_UPGRADE_AMBIGUOUS, "%s: %zu value(s) read one way under 2.x and another under these rules, and the file doesn't say which it was written for, or have a comma inside a backtick, paren, bracket or brace pair; nothing written", path, up.ambiguous);
		out->ambiguous = up.ambiguous;
		shcl_upgraded_free(&up);
	} else if (up.errors_left_n) {
		char *lines = upgrade_lines(up.errors_left, up.errors_left_n);
		r = upgrade_fail(message, SHCL_UPGRADE_ERRORS_LEFT, "%s: line(s) %s would still have an error once converted from 2.x; nothing written", path, lines);
		free(lines);
		out->errors_left = up.errors_left; out->errors_left_n = up.errors_left_n;
		up.errors_left = NULL;
		shcl_upgraded_free(&up);
	} else if (!upgrade_holds(path, text, len)) {
		r = upgrade_why(why, SHCL_WRITE_OTHER, upgrade_fail(message, SHCL_UPGRADE_IO, "%s: changed since it was read; nothing written", path));
		shcl_upgraded_free(&up);
	} else if ((r = shcl_write_backup(path, text, len, up.format, &up.backup, message, why)) != SHCL_UPGRADE_OK) { // NOLINT(bugprone-assignment-in-if-condition): assign, then test
		shcl_upgraded_free(&up);
	} else if (!shcl_write_file_atomic(path, up.text, up.len, why)) {
		int e = errno;
		/* With the original still in place the backup would only stand in the
		   way of the next run. A replace that fails part way on windows can
		   leave nothing at the path, and then the backup is all there is. */
		if (upgrade_holds(path, text, len)) {
			upgrade_remove(up.backup);
			r = upgrade_fail(message, SHCL_UPGRADE_IO, "%s: %s", path, strerror(e));
		} else {
			r = upgrade_fail(message, SHCL_UPGRADE_IO, "%s: %s; the original is %s", path, strerror(e), up.backup);
		}
		shcl_upgraded_free(&up);
	} else {
		*out = up;
	}
	free(text);
	return r;
}

#ifdef _WIN32
/* Windows names a zone only in full, such as "Pacific Daylight Time", so the
   label is always the offset. */
static void local_clock(char when[32], int *offset, char name[64]) {
	FILETIME now, utc_ft, local_ft;
	SYSTEMTIME utc, local;
	GetSystemTimeAsFileTime(&now);
	int ok = FileTimeToSystemTime(&now, &utc) != 0;
	utc.wMilliseconds = 0;
	ok = ok && SystemTimeToTzSpecificLocalTime(NULL, &utc, &local) != 0
		&& SystemTimeToFileTime(&utc, &utc_ft) != 0
		&& SystemTimeToFileTime(&local, &local_ft) != 0;
	if (!ok) { local = utc; local_ft = utc_ft; }
	/* FILETIME counts 100 ns ticks. */
	int64_t ticks = (int64_t)(((uint64_t)local_ft.dwHighDateTime << 32) | local_ft.dwLowDateTime)
		- (int64_t)(((uint64_t)utc_ft.dwHighDateTime << 32) | utc_ft.dwLowDateTime);
	*offset = (int)(ticks / 600000000);
	snprintf(when, 32, "%04u-%02u-%02u %02u:%02u:%02u", (unsigned)local.wYear % 10000u, (unsigned)local.wMonth % 100u,
		(unsigned)local.wDay % 100u, (unsigned)local.wHour % 100u, (unsigned)local.wMinute % 100u, (unsigned)local.wSecond % 100u);
	name[0] = 0;
}
#else
/* The offset is the local time less UTC for the same instant, since
   tm_gmtoff is not in POSIX's struct tm. */
static void local_clock(char when[32], int *offset, char name[64]) {
	time_t now = time(NULL);
	struct tm local, utc;
	memset(&local, 0, sizeof local); memset(&utc, 0, sizeof utc);
	tzset();
	if (!gmtime_r(&now, &utc)) utc.tm_year = 70;
	if (!localtime_r(&now, &local)) local = utc;
	clock_fields(&local, &utc, when, offset);
	size_t n = strftime(name, 64, "%Z", &local);
	name[n] = 0;
}
#endif
#else
/* Without the file tier there is no POSIX: the C library's own calls, which
   share one buffer, so each is copied out at once. */
static void local_clock(char when[32], int *offset, char name[64]) {
	time_t now = time(NULL);
	struct tm local, utc;
	memset(&local, 0, sizeof local); memset(&utc, 0, sizeof utc);
	const struct tm *p = gmtime(&now);
	if (p) utc = *p; else utc.tm_year = 70;
	p = localtime(&now);
	local = p ? *p : utc;
	clock_fields(&local, &utc, when, offset);
	size_t n = strftime(name, 64, "%Z", &local);
	name[n] = 0;
#ifdef _WIN32
	name[0] = 0;
#endif
}
#endif /* SHCL_NO_FILE_IO */

// --- Schema-driven generation (`shcl init --schema`) ------------------------

static ShclStr v_allowed_join(ShclArena *a, const ShclVCons *c) {
	ShclSB s = {0, 0, 0};
	char nb[64];
	for (size_t i = 0; i < c->a_n; i++) {
		if (i) sb_puts(a, &s, ", ");
		switch (c->akind) {
			case ALLOW_INTS: { snprintf(nb, sizeof nb, "%" PRId64, c->a_ints[i]); sb_puts(a, &s, nb); break; }
			case ALLOW_FLOATS: { char fb[SHCL_FLOAT_BUF]; ShclStr f; f.p = fb; f.n = shcl_format_float(c->a_floats[i], fb); sb_putS(a, &s, f); break; }
			case ALLOW_BOOLS: sb_puts(a, &s, c->a_bools[i] ? "true" : "false"); break;
			case ALLOW_DATES: { char db[SHCL_DT_BUF]; ShclStr d; d.p = db; d.n = shcl_datetime_str(&c->a_dates[i], db); sb_putS(a, &s, d); break; }
			case ALLOW_STRINGS: sb_putS(a, &s, c->a_strs[i]); break;
		}
	}
	return sb_S(&s);
}

// The `## type, ...` annotation line summarizing a constraint. Values keep
// their text, with a line break written as its escape.
static ShclStr v_gen_annotation(ShclArena *a, const ShclVCons *c, ShclStr tyname) {
	ShclSB s = {0, 0, 0};
	char nb[80];
	sb_putS(a, &s, tyname);
	if (c->unit_d != SHCL_DURATION_NONE) { sb_puts(a, &s, " in "); sb_puts(a, &s, shcl_duration_unit_spelling(c->unit_d)); }
	else if (c->unit_s != SHCL_SIZE_NONE) { sb_puts(a, &s, " in "); sb_puts(a, &s, shcl_size_unit_spelling(c->unit_s)); }
	if (c->decimal) sb_puts(a, &s, ", KB to TB in powers of 1000");
	if (c->has_allowed) {
		sb_puts(a, &s, ", one of: "); sb_putS(a, &s, v_allowed_join(a, c));
	}
	// The bounds are their own part of the annotation line, not an alternative
	// to `allowed`. A field can have both, and the validator enforces both. A
	// duration or size bound reads the way the schema wrote it.
	if (c->min_text.n || c->max_text.n) {
		sb_puts(a, &s, ", ");
		if (c->min_text.n && c->max_text.n) { sb_putS(a, &s, c->min_text); sb_putc(a, &s, '-'); sb_putS(a, &s, c->max_text); }
		else if (c->min_text.n) { sb_puts(a, &s, ">= "); sb_putS(a, &s, c->min_text); }
		else { sb_puts(a, &s, "<= "); sb_putS(a, &s, c->max_text); }
	} else if (c->has_min_i || c->has_max_i) {
		if (c->has_min_i && c->has_max_i) snprintf(nb, sizeof nb, ", %" PRId64 "-%" PRId64, c->min_i, c->max_i);
		else if (c->has_min_i) snprintf(nb, sizeof nb, ", >= %" PRId64, c->min_i);
		else snprintf(nb, sizeof nb, ", <= %" PRId64, c->max_i);
		sb_puts(a, &s, nb);
	} else if (c->has_min_f || c->has_max_f) {
		char fb[SHCL_FLOAT_BUF];
		sb_puts(a, &s, ", ");
		if (c->has_min_f && c->has_max_f) {
			ShclStr f; f.p = fb; f.n = shcl_format_float(c->min_f, fb); sb_putS(a, &s, f);
			sb_putc(a, &s, '-');
			ShclStr g; g.p = fb; g.n = shcl_format_float(c->max_f, fb); sb_putS(a, &s, g);
		} else if (c->has_min_f) {
			sb_puts(a, &s, ">= "); ShclStr f; f.p = fb; f.n = shcl_format_float(c->min_f, fb); sb_putS(a, &s, f);
		} else {
			sb_puts(a, &s, "<= "); ShclStr f; f.p = fb; f.n = shcl_format_float(c->max_f, fb); sb_putS(a, &s, f);
		}
	}
	if (c->has_repeat) {
		if (c->rep_lo == c->rep_hi) snprintf(nb, sizeof nb, ", repeat %" PRIu64, c->rep_lo);
		else snprintf(nb, sizeof nb, ", repeat %" PRIu64 "-%" PRIu64, c->rep_lo, c->rep_hi);
		sb_puts(a, &s, nb);
	}
	if (c->required) sb_puts(a, &s, ", required");
	return sb_S(&s);
}

// A field must exist when required or its repeat lower bound is 1+; a
// commented-out line for either would fail the very schema that produced it.
static int g_must_exist(const ShclVCons *c) { return c->required || (c->has_repeat && c->rep_lo >= 1); }
static int g_has_wild(const ShclVCons *c) {
	for (size_t si = 0; si < c->segs.len; si++) if (c->segs.data[si].sel.tag == SEL_WILDCARD) return 1;
	return 0;
}
// An index selector needs a pre-existing instance, which a starter config has
// none of. A path deeper than a document may nest cannot be generated
// either: the line would draw E016 on the way back in. A newline in a name or a
// by-value selector is writable, since both are written escaped.
// The reason doubles as the predicate, so the refusal cannot name a path for a
// reason generation did not act on.
static const char *g_why_unwritable(const ShclVCons *c) {
	if (c->segs.len > SHCL_MAX_DEPTH) return "it nests past the depth cap";
	for (size_t si = 0; si < c->segs.len; si++) {
		const ShclSegment *sg = &c->segs.data[si];
		if (sg->sel.tag == SEL_INDEX) return "an index selector needs an instance that doesn't exist yet";
		if (sg->star) return "a * name segment has no name to write";
	}
	return "";
}
static int g_unwritable(const ShclVCons *c) { return g_why_unwritable(c)[0] != '\0'; }
// A repeat lower bound of 2 or more is the one documented shortfall - the line
// is emitted once and the count reported - so it is not the fault below.
static int g_cannot_satisfy(const ShclVCons *c) { return c->required || (c->has_repeat && c->rep_lo == 1); }
// A default with a literal newline cannot sit on a value line; the quoted
// escaped spelling reads back to the same string.
static ShclStr g_default_text(ShclArena *a, ShclStr v) {
	int has = 0;
	for (size_t k = 0; k < v.n; k++) if (v.p[k] == '\n') { has = 1; break; }
	if (!has) return v;
	return quote_text(a, v);
}

// Ceiling on how many fields one schema may expand to. Fragments that mount
// each other at more than one path multiply, so a short schema can otherwise
// ask for more output than the machine can hold; past this the generator
// reports a schema fault rather than running until something breaks.
#define GEN_MAX_FIELDS ((size_t)10000)

/* Whether a V007 from the self-check is the sanctioned kind: its message ends
   `: N not in LO..HI`, and LO is 2 or more. */
static int v007_sanctioned(ShclStr message) {
	const char *tail = NULL;
	for (size_t i = 0; i + 8 <= message.n; i++) if (memcmp(message.p + i, " not in ", 8) == 0) tail = message.p + i + 8;
	if (!tail) return 0;
	uint64_t lo = 0; size_t k = 0, n = message.n - (size_t)(tail - message.p);
	while (k < n && tail[k] >= '0' && tail[k] <= '9') { lo = lo * 10 + (uint64_t)(tail[k] - '0'); k++; }
	return k > 0 && lo >= 2;
}

/* Parent lines with a value, keyed by their segment names: the live
   must-exist concrete constraints with a default. A dotted child of one has
   to select that instance by the value, or it names the empty-valued one. */
typedef struct { const ShclVecSeg *segs; ShclStr value; } ShclParentValue;
typedef struct { ShclParentValue *data; size_t len; } ShclParentValues;
static const ShclStr *parent_value_for(const ShclParentValues *pv, const ShclVecSeg *segs, size_t n) {
	for (size_t i = 0; i < pv->len; i++) {
		if (pv->data[i].segs->len != n) continue;
		int eq = 1;
		for (size_t k = 0; k < n && eq; k++) eq = s_eq(pv->data[i].segs->data[k].name, segs->data[k].name);
		if (eq) return &pv->data[i].value;
	}
	return NULL;
}

/* Whether BODY between parens on a file line reads back as a value selector
   for TEXT, quoted or bare as asked. */
static int selector_reads_back(ShclArena *a, ShclStr body, ShclStr text, int quoted) { // NOLINT(bugprone-easily-swappable-parameters): the Rust twin's order
	ShclSB l = {0, 0, 0};
	sb_puts(a, &l, "x("); sb_putS(a, &l, body); sb_puts(a, &l, "):");
	ShclStr line = sb_S(&l);
	/* The tokenizer reads one line and never sees a line end, so text with a
	   real line break would read back here and then be written across two lines,
	   which is not the same path. A file line cannot hold one, so refuse and let
	   the escaped spelling be tried instead. */
	for (size_t k = 0; k < line.n; k++) if (line.p[k] == '\n' || line.p[k] == '\r') return 0;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(a, line, ':', 0, SHCL_RULES_CURRENT, &tok);
	ShclFault f;
	if (tok.has_comment || tok.has_misspelled || path_fault(a, &tok, line, &f)) return 0;
	ShclPathScan ps = path_of(a, &tok, line);
	if (!ps.ok || ps.segs.len != 1) return 0;
	const ShclSelector *sel = &ps.segs.data[0].sel;
	return sel->tag == SEL_VALUE && s_eq(sel->value, text) && !sel->quoted == !quoted;
}

/* Whether a schema path written on a file line reads back as the same
   segments. A lookup path takes spellings a file line does not. */
static int path_reads_back(ShclArena *a, ShclStr path, const ShclVecSeg *segs) {
	ShclSB l = {0, 0, 0};
	sb_putS(a, &l, path); sb_putc(a, &l, ':');
	ShclStr line = sb_S(&l);
	/* The tokenizer reads one line and never sees a line end, so text with a
	   real line break would read back here and then be written across two lines,
	   which is not the same path. A file line cannot hold one, so refuse and let
	   the escaped spelling be tried instead. */
	for (size_t k = 0; k < line.n; k++) if (line.p[k] == '\n' || line.p[k] == '\r') return 0;
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize(a, line, ':', 0, SHCL_RULES_CURRENT, &tok);
	ShclFault f;
	if (tok.has_comment || tok.has_misspelled || path_fault(a, &tok, line, &f)) return 0;
	ShclPathScan ps = path_of(a, &tok, line);
	if (!ps.ok || ps.segs.len != segs->len) return 0;
	for (size_t k = 0; k < segs->len; k++) {
		const ShclSegment *x = &ps.segs.data[k], *y = &segs->data[k];
		if (!s_eq(x->name, y->name) || !x->star != !y->star || x->sel.tag != y->sel.tag) return 0;
		if (x->sel.tag == SEL_VALUE && (!s_eq(x->sel.value, y->sel.value) || !x->sel.quoted != !y->sel.quoted)) return 0;
		if (x->sel.tag == SEL_INDEX && x->sel.index != y->sel.index) return 0;
	}
	return 1;
}

/* The selector body that picks out the instance a line `name: v` makes, in
   *OUT, or 0 when no body can. It is built from the element the reader takes
   out of that line's value, and each candidate is scanned back the way a file
   line is scanned, so none of the scanner's rules is copied here to go stale.
   That copy was the cause twice: an all-digit body past 64 bits, and a quoted
   array element written as the body. The spelling the value was written in
   goes first. A selector matches one plain value, never an array, so an array
   has no body. */
static int gen_selector_text(ShclArena *a, ShclStr v, ShclStr *out) {
	ShclStr spelled = g_default_text(a, v);
	ShclTokens tok; memset(&tok, 0, sizeof tok);
	tokenize_value(a, spelled, 0, SHCL_RULES_CURRENT, &tok);
	if (tok.nelem != 1 || tok.has_array) return 0;
	ShclStr text = piece_text(a, &tok.elements[0], spelled);
	ShclStr body[3];
	int quoted[3], n = 0;
	if (piece_quoted(tok.elements[0].quote)) { body[n] = s_slice(spelled, tok.value_start, tok.value_end); quoted[n++] = 1; }
	body[n] = text; quoted[n++] = 0;
	body[n] = quote_text(a, text); quoted[n++] = 1;
	for (int k = 0; k < n; k++) {
		if (selector_reads_back(a, body[k], text, quoted[k])) { *out = body[k]; return 1; }
	}
	return 0;
}

// Render parsed segments back as a dotted path, dropping wildcard selectors
// (a generated line targets the one instance it materializes) and quoting a
// name that needs it, so the result is a path the scanner reads back the same.
// A segment whose prefix names a live line with a value selects that
// instance by the value, in place of a wildcard or a bare name. The path goes
// in *OUT; 0 when a selector has no spelling a file line reads back.
static int gen_path_text(ShclArena *a, const ShclVecSeg *segs, const ShclParentValues *pv, ShclStr *out_path) {
	ShclSB out = {0, 0, 0};
	char nb[32];
	for (size_t i = 0; i < segs->len; i++) {
		const ShclSegment *s = &segs->data[i];
		if (i > 0) sb_putc(a, &out, '.');
		if (s->star) sb_putc(a, &out, '*');
		else sb_putS(a, &out, emit_name(a, s->name));
		const ShclStr *v = (i + 1 < segs->len && s->sel.tag != SEL_VALUE) ? parent_value_for(pv, segs, i + 1) : NULL;
		if (v) {
			ShclStr body;
			if (!gen_selector_text(a, *v, &body)) return 0;
			sb_putc(a, &out, '('); sb_putS(a, &out, body); sb_putc(a, &out, ')');
			continue;
		}
		switch (s->sel.tag) {
		case SEL_VALUE: {
			// The body as the schema meant it: a quoted one stays quoted, and
			// a bare one goes bare when a file line reads it back.
			ShclStr qb = quote_text(a, s->sel.value), body;
			if (!s->sel.quoted && selector_reads_back(a, s->sel.value, s->sel.value, 0)) body = s->sel.value;
			else if (selector_reads_back(a, qb, s->sel.value, 1)) body = qb;
			else return 0;
			sb_putc(a, &out, '('); sb_putS(a, &out, body); sb_putc(a, &out, ')'); break;
		}
		case SEL_INDEX: { int nn = snprintf(nb, sizeof nb, "(%" PRIu64 ")", s->sel.index); sb_put(a, &out, nb, (size_t)nn); break; }
		case SEL_WILDCARD: case SEL_NONE: break;
		}
	}
	*out_path = sb_S(&out);
	return 1;
}

/* One list g_expand_mounts is part way through: the mount's path and
   segments its fields are prefixed with (none at the top), and the next field. */
typedef struct { const ShclVecVCons *list; size_t i; int has_at; ShclStr at_path; ShclVecSeg at_segs; } ShclGExpand;
DEFINE_VEC(ShclVecGExpand, ShclGExpand)

// Inline every fragment mount into a flat constraint list, depth-first in
// schema order, each field's path and segments prefixed by its mount's. A
// mount whose fragment is already expanding (a cycle) stops there and is
// recorded as (path, fragment name) for the trailing not-generated block.
// The lists being expanded are kept in `todo` rather than one call per mount,
// as in Python: a chain of mounts runs to the depth cap, which outran a small
// thread's stack. `chain` holds the fragment names todo's lists belong to,
// one fewer than todo, since the top list has none.
static void g_expand_mounts(ShclArena *a, const ShclVSchemaDef *def, ShclVecVCons *out, ShclVecS *cut_path, ShclVecS *cut_frag) {
	ShclVecS chain = {0, 0, 0};
	ShclVecGExpand todo = {0};
	ShclGExpand top; memset(&top, 0, sizeof top); top.list = &def->cons;
	ShclVecGExpand_push(a, &todo, top);
	while (todo.len) {
		ShclGExpand *f = &todo.data[todo.len - 1];
		if (f->i >= f->list->len) {
			todo.len--;
			if (todo.len) chain.len--;
			continue;
		}
		const ShclVCons *c = &f->list->data[f->i++];
		ShclVCons cc = *c;
		if (f->has_at) {
			ShclSB p = {0, 0, 0};
			sb_putS(a, &p, f->at_path); sb_putc(a, &p, '.'); sb_putS(a, &p, c->path);
			cc.path = sb_S(&p);
			ShclVecSeg segs = {0, 0, 0};
			for (size_t k = 0; k < f->at_segs.len; k++) ShclVecSeg_push(a, &segs, f->at_segs.data[k]);
			for (size_t k = 0; k < c->segs.len; k++) ShclVecSeg_push(a, &segs, c->segs.data[k]);
			cc.segs = segs;
		}
		// Past the ceiling the whole expansion stops: nothing after it is
		// generated, and the caller reports V096.
		if (out->len > GEN_MAX_FIELDS) return;
		ShclVecVCons_push(a, out, cc);
		if (!c->inherits.n) continue;
		int cycling = 0;
		for (size_t k = 0; k < chain.len; k++) if (s_eq(chain.data[k], c->inherits)) { cycling = 1; break; }
		// A chain long enough to outrun the stack, or a mount that
		// re-enters, stops here and is noted instead of expanded.
		if (cycling || chain.len >= SHCL_MAX_DEPTH) {
			ShclVecS_push(a, cut_path, schema_text(a, cc.path));
			ShclVecS_push(a, cut_frag, schema_text(a, c->inherits));
			continue;
		}
		const ShclVecVCons *fcs = v_frag_get(def, c->inherits);
		if (!fcs) continue;
		ShclVecS_push(a, &chain, c->inherits);
		// f is not used again: the push can move it.
		ShclGExpand below; below.list = fcs; below.i = 0; below.has_at = 1; below.at_path = cc.path; below.at_segs = cc.segs;
		ShclVecGExpand_push(a, &todo, below);
	}
}

/* What a generation holds while it works: its private arena and the nested
   documents of the self-check. */
typedef struct { ShclArena tmp; shcl_doc *self_, *one; shcl_validation *v; } ShclGenOwn;

static void gen_release(shcl_doc *schema, ShclGenOwn *own) {
	shcl_validation_free(own->v);
	shcl_free(own->one);
	shcl_free(own->self_);
	arena_free(&own->tmp);
	doc_guard(schema, NULL);
	free(own);
}

/* The work of shcl_generate, in a frame of its own so the recovery point in
   the caller leaves nothing here that a longjmp could clobber. */
static shcl_str generate_in(shcl_doc *schema, int no_banner, int *ok, ShclGenOwn *own, jmp_buf *panic) {
	ShclArena *a = &own->tmp;
	ShclVSchemaDef def; memset(&def, 0, sizeof def);
	ShclVecDiag faults = {0, 0, 0};
	/* What an earlier call on this schema pushed is that call's answer, not
	   this one's. Drop it, or a caller generating in a loop collects one copy
	   per attempt and the diagnostic count stops meaning anything. Only what
	   generation pushed goes: the schema's own diagnostics stay. */
	{
		size_t w = 0;
		for (size_t i = 0; i < schema->diags.len; i++) {
			if (schema->diags.data[i].generated) continue;
			schema->diags.data[w++] = schema->diags.data[i];
		}
		schema->diags.len = w;
		// Their messages went with them. After the list, so none left in it points here.
		arena_reset(&schema->gen_faults);
	}
	shcl_str r;
	// A starter config from what survived a broken load would leave out the
	// fields on the broken lines with no word about them.
	ShclDiag fault;
	if (schema_load_fault(schema, &fault)) {
		push_gen_diag(schema, fault.line, fault.sev, fault.code, fault.message);
		if (ok) *ok = 0;
		ShclStr e = s_empty(); r.p = e.p; r.n = e.n; return r;
	}
	// Generation lays the whole schema out, so unlike validation it has no
	// safe partial mode: any fault fails it.
	v_build_schema(a, schema, &def, &faults);
	if (faults.len) {
		// Recorded on the schema document like every other generation fault,
		// so a caller sees the V09x list itself and does not have to rebuild
		// it by validating an empty document (which adds that document's own
		// V002/V007 to the list).
		for (size_t i = 0; i < faults.len; i++) push_gen_diag(schema, faults.data[i].line, faults.data[i].sev, faults.data[i].code, faults.data[i].message);
		if (ok) *ok = 0;
		ShclStr e = s_empty(); r.p = e.p; r.n = e.n; return r;
	}
	if (ok) *ok = 1;
	ShclVecVCons cons = {0, 0, 0};
	ShclVecS cut_path = {0, 0, 0}, cut_frag = {0, 0, 0};
	g_expand_mounts(a, &def, &cons, &cut_path, &cut_frag);
	if (cons.len > GEN_MAX_FIELDS) {
		// Generation-only fault: recorded on the schema document (this
		// signature has no fault list of its own to return).
		ShclSB m = {0, 0, 0};
		sb_puts(a, &m, "schema expands past "); sb_put_u64(a, &m, GEN_MAX_FIELDS);
		sb_puts(a, &m, " fields; fragments mounted at more than one path multiply");
		// the diag outlives this call: its text must leave the private arena
		push_gen_diag(schema, 0, SHCL_SEV_ERROR, "V096", sb_S(&m));
		if (ok) *ok = 0;
		ShclStr e = s_empty(); r.p = e.p; r.n = e.n; return r;
	}
	// Live concrete paths materialize instances; decide which must-exist
	// wildcards get filled (their first-wildcard parent chain is a prefix of
	// some live path's name list). Fixpoint: a fill can materialize another's
	// parent. Live paths are stored as their segment-name lists.
	size_t nlive = 0, clive = 0;
	ShclVecSeg *live = NULL;
	int *fill = (int *)arena_alloc(a, (cons.len ? cons.len : 1) * sizeof *fill);
	for (size_t i = 0; i < cons.len; i++) fill[i] = 0;
	#define LIVE_PUSH(SEGS) do { if (nlive == clive) { clive = clive ? clive * 2 : 8; ShclVecSeg *nl = (ShclVecSeg *)arena_alloc(a, clive * sizeof *nl); for (size_t t = 0; t < nlive; t++) nl[t] = live[t]; live = nl; } live[nlive++] = (SEGS); } while (0)
	for (size_t i = 0; i < cons.len; i++) {
		const ShclVCons *c = &cons.data[i];
		if (!g_has_wild(c) && !g_unwritable(c) && g_must_exist(c)) LIVE_PUSH(c->segs);
	}
	for (;;) {
		int changed = 0;
		for (size_t i = 0; i < cons.len; i++) {
			const ShclVCons *c = &cons.data[i];
			if (fill[i] || !g_has_wild(c) || g_unwritable(c) || !g_must_exist(c)) continue;
			size_t k = 0;
			while (c->segs.data[k].sel.tag != SEL_WILDCARD) k++;
			size_t plen = k + 1; // parent chain: names up to and including the wildcard segment
			int hit = 0;
			for (size_t li = 0; li < nlive && !hit; li++) {
				if (live[li].len < plen) continue;
				int eq = 1;
				for (size_t s2 = 0; s2 < plen; s2++) if (!s_eq(live[li].data[s2].name, c->segs.data[s2].name)) { eq = 0; break; }
				hit = eq;
			}
			// A wildcard in the last segment needs no other line to
			// materialize its parent: the line generated from it is that
			// instance.
			if (plen == c->segs.len) hit = 1;
			if (hit) { fill[i] = 1; LIVE_PUSH(c->segs); changed = 1; }
		}
		if (!changed) break;
	}
	#undef LIVE_PUSH
	/* A live line with a value materializes an instance with that value,
	   and a dotted child names the empty-valued instance instead - so `srv:
	   web` followed by `srv.port:` is two `srv` nodes, and the child never
	   ends up where the schema looks. Any line under such a parent selects it
	   by its value: `srv(web).port:`. */
	ShclParentValues pv; pv.len = 0;
	pv.data = (ShclParentValue *)arena_alloc(a, (cons.len ? cons.len : 1) * sizeof *pv.data);
	for (size_t i = 0; i < cons.len; i++) {
		const ShclVCons *c = &cons.data[i];
		// A filled wildcard emits a valued line of its own, so it belongs here too.
		if ((!g_has_wild(c) || fill[i]) && !g_unwritable(c) && g_must_exist(c) && c->has_default) { pv.data[pv.len].segs = &c->segs; pv.data[pv.len].value = c->default_text; pv.len++; }
	}
	/* A commented line under a commented valued parent has the same problem
	   once both are uncommented, so it selects the parent's default too. A
	   live line keeps the dotted form under a commented parent: selecting by
	   value would make the optional parent exist. The live values go first, so
	   a lookup finds them before a commented one. */
	ShclParentValues cpv; cpv.len = pv.len;
	cpv.data = (ShclParentValue *)arena_alloc(a, (cons.len ? cons.len : 1) * sizeof *cpv.data);
	for (size_t i = 0; i < pv.len; i++) cpv.data[i] = pv.data[i];
	for (size_t i = 0; i < cons.len; i++) {
		const ShclVCons *c = &cons.data[i];
		if (!g_has_wild(c) && !g_unwritable(c) && !g_must_exist(c) && c->has_default) { cpv.data[cpv.len].segs = &c->segs; cpv.data[cpv.len].value = c->default_text; cpv.len++; }
	}
	/* A path that cannot be written at all belongs in the trailing note, but one
	   that must exist can never be satisfied from there: the self-check would
	   then report the document as missing a path, which points at the config
	   rather than at the schema line that cannot be generated.
	   Every such path is named, not just the first: fixing one only to be
	   refused over the next tells nobody how much is wrong. */
	int blocked = 0;
	for (size_t i = 0; i < cons.len; i++) {
		const ShclVCons *c = &cons.data[i];
		if (!g_cannot_satisfy(c) || !g_unwritable(c) || g_has_wild(c)) continue;
		ShclSB m = {0, 0, 0};
		sb_puts(a, &m, "required path can't be generated: ");
		sb_putS(a, &m, schema_text(a, c->path));
		sb_puts(a, &m, ", because ");
		sb_puts(a, &m, g_why_unwritable(c));
		push_gen_diag(schema, 0, SHCL_SEV_ERROR, "V097", sb_S(&m));
		blocked = 1;
	}
	if (blocked) {
		if (ok) *ok = 0;
		ShclStr e = s_empty(); r.p = e.p; r.n = e.n; return r;
	}
	ShclSB out = {0, 0, 0};
	ShclVecS wild_path = {0, 0, 0}, wild_type = {0, 0, 0};
	/* Dropping a trailing `(*)` can render the same line a concrete sibling
	   already wrote; the first spelling wins. A line from a dropped `(value)`
	   selector is its own instance, so two of them with different values are
	   both written: `env(prod)` and `env(dev)` are two `env` lines. A plain
	   line blocks its path; a by-value line blocks only its own value. Hash
	   first, bytes only on a hash hit, so the scan stays cheap at the field
	   cap. */
	ShclVecS emitted = {0, 0, 0};
	uint64_t *emitted_hash = (uint64_t *)arena_alloc(a, (cons.len ? cons.len : 1) * sizeof *emitted_hash);
	int *emitted_plain = (int *)arena_alloc(a, (cons.len ? cons.len : 1) * sizeof *emitted_plain);
	ShclStr *emitted_val = (ShclStr *)arena_alloc(a, (cons.len ? cons.len : 1) * sizeof *emitted_val);
	// A child whose valued parent has no selector spelling cannot be written.
	int unspellable = 0;
	/* One block per generated line - its desc, annotation and binding - and the
	   constraint it came from, so the blocks can be laid out in tree order
	   below. */
	ShclVecS block_text = {0, 0, 0};
	ShclVecSize block_cons = {0, 0, 0};
	// An optional field's line goes out commented, with the constraint it came
	// from, since the self-check below cannot see a comment.
	ShclVecS commented_line = {0, 0, 0};
	ShclVecSize commented_cons = {0, 0, 0};
	for (size_t i = 0; i < cons.len; i++) {
		ShclVCons *c = &cons.data[i];
		ShclStr tyname;
		if (c->ty) { tyname.p = c->ty; tyname.n = strlen(c->ty); } else tyname = s_lit("any");
		if (g_unwritable(c) || (g_has_wild(c) && !fill[i])) {
			ShclVecS_push(a, &wild_path, schema_text(a, c->path)); ShclVecS_push(a, &wild_type, tyname);
			continue;
		}
		// A filled wildcard emits in dotted form, targeting the materialized
		// instance - by its value when the materializing line has one.
		// Rebuilt from the parsed segments, not by cutting text out of the
		// path: the same path can be written several ways, and only the
		// segments say what it means. Otherwise the schema's own spelling.
		const ShclParentValues *values = g_must_exist(c) ? &pv : &cpv;
		int under_valued_parent = 0;
		for (size_t k = 1; k < c->segs.len && !under_valued_parent; k++)
			under_valued_parent = c->segs.data[k - 1].sel.tag == SEL_NONE && parent_value_for(values, &c->segs, k) != NULL;
		// A name with a newline has no verbatim spelling on a binding line;
		// the segment renderer escapes it, so such a path goes through there
		// whether or not it was filled.
		// A value after a last-segment selector is ignored, so a default there
		// goes on the bare path: the line materializes the instance, and
		// validation below decides whether the default names the one selected.
		int selects_by_value = c->has_default && c->segs.len && c->segs.data[c->segs.len - 1].sel.tag == SEL_VALUE;
		// The schema's own spelling is kept when a file line reads it back as
		// the same path. A selector body holding a `#` is fine in a lookup and
		// opens a comment on a file line, so that one goes through the renderer.
		ShclStr path = c->path;
		int spelled = 1;
		if (selects_by_value) {
			ShclVecSeg segs = {0, 0, 0};
			for (size_t k = 0; k < c->segs.len; k++) ShclVecSeg_push(a, &segs, c->segs.data[k]);
			ShclSelector *last = &segs.data[segs.len - 1].sel;
			last->tag = SEL_NONE; last->value = s_empty(); last->index = 0; last->quoted = 0;
			spelled = gen_path_text(a, &segs, values, &path);
		} else if (fill[i] || under_valued_parent || !path_reads_back(a, c->path, &c->segs))
			spelled = gen_path_text(a, &c->segs, values, &path);
		if (!spelled) {
			ShclSB m = {0, 0, 0};
			sb_puts(a, &m, "required path can't be generated: ");
			sb_putS(a, &m, schema_text(a, c->path));
			sb_puts(a, &m, ", because its parent's value has no selector spelling");
			push_gen_diag(schema, 0, SHCL_SEV_ERROR, "V097", sb_S(&m));
			unspellable = 1;
			continue;
		}
		uint64_t ph = fnv_str(1469598103934665603ull, path);
		ShclStr dval = c->has_default ? c->default_text : s_empty();
		int dup = 0;
		for (size_t k = 0; k < emitted.len && !dup; k++)
			dup = emitted_hash[k] == ph && s_eq(emitted.data[k], path)
				&& (emitted_plain[k] || !selects_by_value || s_eq(emitted_val[k], dval));
		if (dup) continue;
		emitted_hash[emitted.len] = ph;
		emitted_plain[emitted.len] = !selects_by_value;
		emitted_val[emitted.len] = dval;
		ShclVecS_push(a, &emitted, path);
		ShclSB blk = {0};
		if (c->has_desc) {
			size_t start = 0;
			for (size_t k = 0; k <= c->desc.n; k++) {
				if (k == c->desc.n || c->desc.p[k] == '\n') {
					sb_puts(a, &blk, k == start ? "##" : "## ");
					ShclStr ln; ln.p = c->desc.p + start; ln.n = k - start; sb_putS(a, &blk, ln);
					sb_putc(a, &blk, '\n');
					start = k + 1;
				}
			}
		}
		sb_puts(a, &blk, "## "); sb_putS(a, &blk, schema_text(a, v_gen_annotation(a, c, tyname))); sb_putc(a, &blk, '\n');
		ShclSB ln = {0};
		sb_putS(a, &ln, path);
		if (c->has_default) { sb_puts(a, &ln, ": "); sb_putS(a, &ln, g_default_text(a, c->default_text)); }
		else sb_putc(a, &ln, ':');
		sb_putc(a, &ln, '\n');
		if (!g_must_exist(c)) sb_puts(a, &blk, "# ");
		sb_putS(a, &blk, sb_S(&ln));
		if (!g_must_exist(c)) {
			ShclVecS_push(a, &commented_line, sb_S(&ln));
			ShclVecSize_push(a, &commented_cons, i);
		}
		ShclVecS_push(a, &block_text, sb_S(&blk));
		ShclVecSize_push(a, &block_cons, i);
	}
	if (unspellable) {
		if (ok) *ok = 0;
		ShclStr e = s_empty(); r.p = e.p; r.n = e.n; return r;
	}
	/* Tree order, first appearance first. A schema may list a.host.srv before
	   a, and emitted as listed with another field between them, `a: x` re-opens
	   a and the load hints it (H002) - in the one file meant to show the format
	   at its cleanest. Every prefix is ranked by where it first appears (a hash
	   of its length-prefixed names stands for the prefix), so a parent's block
	   comes before its children's, siblings keep schema order, and a schema
	   already in tree order is unchanged. A parent's key is a prefix of its
	   children's and a shorter key sorts first; the merge sort is stable, so
	   two blocks on one path keep their order. */
	size_t nblk = block_text.len, total = 0;
	for (size_t b = 0; b < nblk; b++) total += cons.data[block_cons.data[b]].segs.len;
	size_t *keys = (size_t *)arena_alloc(a, (total ? total : 1) * sizeof *keys);
	size_t *key_at = (size_t *)arena_alloc(a, (nblk + 1) * sizeof *key_at);
	ShclCMap rank = {0, 0, 0, 0};
	size_t pos = 0;
	for (size_t b = 0; b < nblk; b++) {
		const ShclVecSeg *segs = &cons.data[block_cons.data[b]].segs;
		key_at[b] = pos;
		uint64_t h = 1469598103934665603ull;
		for (size_t k = 0; k < segs->len; k++) {
			h = fnv_str(fnv_dec(h, segs->data[k].name.n), segs->data[k].name);
			ShclCMapEnt *e = cmap_first(&rank, h);
			size_t rk = e ? e->val : rank.len;
			if (!e) cmap_put(a, &rank, h, rk);
			keys[pos++] = rk;
		}
	}
	key_at[nblk] = pos;
	size_t *order = (size_t *)arena_alloc(a, (nblk ? nblk : 1) * sizeof *order);
	size_t *merged = (size_t *)arena_alloc(a, (nblk ? nblk : 1) * sizeof *merged);
	for (size_t b = 0; b < nblk; b++) order[b] = b;
	for (size_t width = 1; width < nblk; width *= 2) {
		for (size_t lo = 0; lo < nblk; lo += 2 * width) {
			size_t mid = lo + width < nblk ? lo + width : nblk, hi = lo + 2 * width < nblk ? lo + 2 * width : nblk;
			size_t i = lo, j = mid, o = lo;
			while (i < mid && j < hi) {
				size_t x = order[i], y = order[j], xs = key_at[x], ys = key_at[y];
				int le = 1;
				for (;; xs++, ys++) {
					if (xs == key_at[x + 1]) break;              // x is a prefix of y, or equal
					if (ys == key_at[y + 1]) { le = 0; break; }  // y is a proper prefix of x
					if (keys[xs] != keys[ys]) { le = keys[xs] < keys[ys]; break; }
				}
				if (le) merged[o++] = order[i++]; else merged[o++] = order[j++];
			}
			while (i < mid) merged[o++] = order[i++];
			while (j < hi) merged[o++] = order[j++];
		}
		memcpy(order, merged, nblk * sizeof *order);
	}
	for (size_t n = 0; n < nblk; n++) {
		if (n) sb_putc(a, &out, '\n');
		sb_putS(a, &out, block_text.data[order[n]]);
	}
	// Cycle-cut mounts last: their "type" column names the fragment that
	// belongs at the path.
	for (size_t i = 0; i < cut_path.len; i++) {
		ShclVecS_push(a, &wild_path, cut_path.data[i]);
		ShclVecS_push(a, &wild_type, cut_frag.data[i]);
	}
	if (wild_path.len) {
		if (nblk) sb_putc(a, &out, '\n');
		sb_puts(a, &out, "## These paths need an instance name, so they weren't generated:\n");
		for (size_t i = 0; i < wild_path.len; i++) {
			sb_puts(a, &out, "##   "); sb_putS(a, &out, wild_path.data[i]);
			sb_puts(a, &out, "   "); sb_putS(a, &out, wild_type.data[i]); sb_putc(a, &out, '\n');
		}
	}
	if (!no_banner) {
		if (out.len) sb_putc(a, &out, '\n');
		sb_puts(a, &out, SHCL_GEN_BANNER);
	}
	ShclStr s = sb_S(&out);
	/* The output promises to validate clean against the schema that produced
	   it, so check that here rather than trusting each branch above. A
	   `default` outside its own field's constraints is the schema's fault, and
	   the author should hear about it instead of getting a starter config that
	   fails the first time it is checked. The one sanctioned shortfall is a
	   V007 for a repeat lower bound of 2+: generating that many identical
	   lines merges them into one. A lower bound of 1 is a must-exist path
	   like any other, so its V007 is a fault. */
	{
		// A NULL from a nested call is an allocation that failed, not a text
		// that passed: reading it as "no faults" returned unchecked text.
		shcl_doc *self_ = own->self_ = shcl_parse(s.p, s.n);
		if (!self_) arena_panic(panic);
		doc_guard(self_, panic);
		size_t nbad = 0;
		/* The load comes first, in the order `check --schema` prints: a line that
		   does not load is refused even when validation happens to pass without it. */
		for (size_t i = 0; i < self_->diags.len; i++) {
			const ShclDiag *dg = &self_->diags.data[i];
			if (dg->sev != SHCL_SEV_ERROR) continue;
			ShclSB m = {0, 0, 0};
			sb_puts(a, &m, "generated text doesn't load: ");
			sb_puts(a, &m, dg->code); sb_putc(a, &m, ' '); sb_putS(a, &m, dg->message);
			/* the diag outlives this call and self_: its text must leave both */
			push_gen_diag(schema, 0, SHCL_SEV_ERROR, "V097", sb_S(&m));
			nbad++;
		}
		shcl_validation *v = own->v = shcl_validate(self_, schema);
		if (!v) arena_panic(panic);
		size_t nv = shcl_validation_count(v);
		for (size_t i = 0; i < nv; i++) {
			const char *code = shcl_validation_code(v, i);
			if (shcl_validation_severity(v, i) != SHCL_SEV_ERROR) continue;
			if (code && strcmp(code, "V007") == 0 && v007_sanctioned(shcl_validation_message(v, i))) continue;
			ShclSB m = {0, 0, 0};
			sb_puts(a, &m, "generated value fails the schema that produced it: ");
			sb_putS(a, &m, shcl_validation_message(v, i));
			/* the diag outlives this call: its text must leave the private arena */
			push_gen_diag(schema, 0, SHCL_SEV_ERROR, "V097", sb_S(&m));
			nbad++;
		}
		shcl_validation_free(v); own->v = NULL;
		shcl_free(self_); own->self_ = NULL;
		/* A commented default fails the same check once someone uncomments it.
		   Each line is read back alone and only its value is checked:
		   uncommenting every line at once would pair a valued parent with a
		   dotted child, which names a second instance, and fault a schema whose
		   lines each work. The value is found through the field's own path, the
		   way validation finds it, so a default naming another instance than the
		   path selects is caught here as it is for a required field. */
		for (size_t j = 0; j < commented_line.len; j++) {
			ShclStr text = commented_line.data[j];
			shcl_doc *one = own->one = shcl_parse(text.p, text.n);
			if (!one) arena_panic(panic);
			doc_guard(one, panic);
			for (size_t i = 0; i < one->diags.len; i++) {
				const ShclDiag *dg = &one->diags.data[i];
				if (dg->sev != SHCL_SEV_ERROR) continue;
				ShclSB m = {0, 0, 0};
				sb_puts(a, &m, "generated text doesn't load: ");
				sb_puts(a, &m, dg->code); sb_putc(a, &m, ' '); sb_putS(a, &m, dg->message);
				push_gen_diag(schema, 0, SHCL_SEV_ERROR, "V097", sb_S(&m));
				nbad++;
			}
			if (NODE(one, ROOT).children.len) {
				const ShclVCons *cc = &cons.data[commented_cons.data[j]];
				ShclVecVCtx ctxs = {0};
				size_t start = ROOT, nfound = 0;
				v_contexts(a, one, &start, 1, cc->segs.data, cc->segs.len, 0, &ctxs);
				ShclVecDiag found = {0, 0, 0};
				for (size_t k = 0; k < ctxs.len; k++) {
					for (size_t q = 0; q < ctxs.data[k].found.len; q++, nfound++) v_node(a, a, one, cc, ctxs.data[k].found.data[q], &found);
				}
				if (!nfound) {
					ShclSB m = {0, 0, 0};
					sb_puts(a, &m, "generated value fails the schema that produced it: default doesn't name the instance its path selects: ");
					sb_putS(a, &m, schema_text(a, cc->path));
					push_gen_diag(schema, 0, SHCL_SEV_ERROR, "V097", sb_S(&m));
					nbad++;
				}
				for (size_t i = 0; i < found.len; i++) {
					if (found.data[i].sev != SHCL_SEV_ERROR) continue;
					ShclSB m = {0, 0, 0};
					sb_puts(a, &m, "generated value fails the schema that produced it: ");
					sb_putS(a, &m, found.data[i].message);
					push_gen_diag(schema, 0, SHCL_SEV_ERROR, "V097", sb_S(&m));
					nbad++;
				}
			}
			shcl_free(one); own->one = NULL;
		}
		if (nbad) {
			if (ok) *ok = 0;
			ShclStr e = s_empty(); r.p = e.p; r.n = e.n;
			return r;
		}
	}
	/* Only now does the text leave the private arena, and it goes to the read
	   arena rather than the document's own: a refused call then costs the
	   schema nothing, and a caller generating in a loop can give the copies
	   back with shcl_reads_release. */
	ShclStr kept = s_dup(&schema->reads, s); r.p = kept.p; r.n = kept.n;
	
	return r;
}

shcl_str shcl_generate(shcl_doc *schema, int no_banner, int *ok) {
	// Only the returned bytes are contracted to live in the schema's arena;
	// the constraint/fault lists, expansion copies, and the output builder are
	// ~60x that, so they build in a private arena (shcl_validate's discipline)
	// and die here - the caller may generate from one schema repeatedly. The
	// arena and the self-check's documents sit off the frame, where the
	// recovery point can still reach them (20260918b item 22).
	SHCL_VOLATILE_OWNER_BEGIN
	ShclGenOwn *volatile own = (ShclGenOwn *)calloc(1, sizeof *own);
	if (!own) { SHCL_OOM(); abort(); }
	SHCL_VOLATILE_OWNER_END
	jmp_buf panic;
	if (SHCL_SETJMP(panic)) {
		/* An allocation failed below, or a nested parse or validate came back
		   NULL for one. Give back what the call holds, then hand the failure
		   on: the self-check did not run, so there is no answer to return. */
		gen_release(schema, own);
		SHCL_OOM();
		abort();
	}
	arena_guard(&own->tmp, &panic);
	doc_guard(schema, &panic);
	/* Called through a volatile pointer so no compiler can inline the work back
	   into this frame, where every local it keeps would sit beside the setjmp. */
	shcl_str (*volatile run)(shcl_doc *, int, int *, ShclGenOwn *, jmp_buf *) = generate_in;
	shcl_str r = run(schema, no_banner, ok, own, &panic);
	gen_release(schema, own);
	return r;
}

#ifdef __cplusplus
#pragma GCC diagnostic pop
#endif

// The implementation's short internal macros would otherwise outlive the header
// in the consumer's own translation unit, where these names are common.
#undef DEFINE_VEC
#undef ROOT
#undef NODE
#undef NIL
#undef DEAD
#undef UNOPENED
#undef GEN_MAX_FIELDS

#endif // SHCL_IMPLEMENTATION
#endif // SHCL_H
