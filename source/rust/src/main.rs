// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

//! `shcl` CLI - the Tier 1 command binding. POSIX sh and PowerShell wrap this,
//! so the exit codes and flags below are a stable surface, not conveniences.

use shcl::{
	Diagnostic, Document, DurationUnit, FORMAT_MAJOR, GEN_BANNER, Piece, Quote, Rules, SaveError,
	SaveOptions, SchemaStatus, Severity, SizeUnit, Status, Strictness, Tokens, UpgradeError,
	format_diagnostic, format_float, format_version, generate, known_format, migrate,
	parse_datetime, read_named_schema, suppress_declared_reopens, suppress_declared_repeats,
	tokenize, unconverted_line, upgrade_dated, upgrade_file, write_backup, write_file_atomic,
};
use std::fmt::Write as _;
use std::process::ExitCode;

// Every stdout write goes through these. On windows a reader that closed
// early is not a signal but a write error, and the std print macros turn that
// into a panic, which the release build aborts on; a `fmt` piped into `more`
// must not do that. unix never reaches the error branch: main restores the
// SIGPIPE default and the write kills the process the conventional way.
macro_rules! out {
	($($arg:tt)*) => {{
		use std::io::Write;
		if let Err(e) = write!(std::io::stdout(), $($arg)*) {
			write_failed(&e);
		}
	}};
}
macro_rules! outln {
	($($arg:tt)*) => {{
		use std::io::Write;
		if let Err(e) = writeln!(std::io::stdout(), $($arg)*) {
			write_failed(&e);
		}
	}};
}

// Diagnostics and error messages. A stderr that cannot be written has nowhere
// to report that fact, and the document on stdout is still good, so the write
// result is dropped - what the print macros do instead is panic, which the
// release build turns into an abort with nothing delivered.
// stderr has no buffer, so writeln! straight to it made one write call per
// format piece, about eleven per diagnostic. The line is built first and goes
// out in one.
macro_rules! errln {
	($($arg:tt)*) => {{
		use std::io::Write;
		let line = format!("{}\n", format_args!($($arg)*));
		let _ = std::io::stderr().write_all(line.as_bytes());
	}};
}

/// A stdout write that failed. A reader that closed early is nothing to
/// report, since nobody is there to read it, so that leaves quietly the way Go
/// and C do. Anything else lost the output, which is the same failure as a
/// file that could not be written.
fn write_failed(e: &std::io::Error) -> ! {
	if e.kind() == std::io::ErrorKind::BrokenPipe {
		std::process::exit(0);
	}
	errln!("stdout: {}", e);
	std::process::exit(8)
}

const HELP: &str = "\
shcl - Simple Hierarchical Config Language (reference CLI)

Usage:
  shcl get [type] [options] FILE PATH    read one value or array at a path
  shcl set [--write|-w] [options] FILE   apply edits from --set or from ops on
                                         stdin, and print FILE with the edited
                                         lines changed. --write rewrites FILE
                                         in place instead, and creates FILE
                                         when it isn't there yet
  shcl fmt [--write|-w] [options] FILE   print the canonical form, or rewrite
                                         FILE in place with --write
  shcl check [options] FILE              load FILE and print its diagnostics.
                                         With --schema=SCHEMA, or the file's
                                         own '##    Schema   PATH' line, it
                                         also validates FILE against a schema
  shcl init [--no-banner] --schema=S     print a commented starter config from
                                         a schema. Required fields are live,
                                         optional ones are commented out, and
                                         wildcards get a note
  shcl count [options] FILE PATH         print the number of instances at a
                                         path
  shcl instances [options] FILE PATH     print each instance's value at a
                                         path, one per line
  shcl children [options] FILE [PATH]    print the child field names under a
                                         path, one per line. Without PATH, it
                                         prints the names at the top level
  shcl paths [options] FILE              print every field path in the
                                         document, one per line
  shcl migrate [options] FILE            rewrite a 2.x file for the current
                                         rules and print it. --write or -w
                                         rewrites FILE and saves a backup of
                                         the original beside it. --check names
                                         the lines that would change
  shcl upgrade [options] FILE            print FILE migrated, with its lines
                                         where they were, plus the info block.
                                         That's only for a FILE that doesn't
                                         load clean and names no format or an
                                         older one, or with --from one that
                                         reads differently once migrated. With
                                         --write, back FILE up and rewrite it.
                                         Any other file is left alone
  shcl tokens FILE                       print each line's lexical spans, to
                                         see why the parser read a line as it
                                         did. Each line is split on its own,
                                         raw bodies included
  shcl explain [CODE]                    explain what a diagnostic code means.
                                         Without CODE, list every code, one
                                         line each
  shcl help [CMD]                        print this help, or one subcommand's
                                         help with CMD. -h and --help do the
                                         same, and after CMD they give that
                                         subcommand's help
  shcl --version                         print the version, also as -v or -V
  shcl --about | --donate                show what shcl is, or how to support it

set edits FILE, the base document. Edits go in as the repeatable --set,
--set-literal, --set-default, --set-literal-default, and --remove options, which
persist with --write. When any of them is given, no ops are read from stdin.
Raw blocks go in only as a write-ops script on stdin, one op per line,
tab-separated. That script can make the other edits too. A FILE of '-' reads
stdin. When options give the edits, stdin is the document. When the ops script
is on stdin, the base is empty instead. With --write, a FILE that doesn't exist
yet is created. Lines the edits leave alone come back as they were written.
With --layer, or where the edited text wouldn't load back the same, the whole
document comes out canonical, the way fmt writes it. Without --layer, a note on
stderr says so. A result that would delete lines or values from the file is
refused at exit 7, whether it's printed or written. --lossy overrides that.
PATH ends at the first '=' outside quotes and parens, so a selector may contain
one. Ops:
  int|float|bool|string|datetime<TAB>PATH<TAB>VALUE       set a scalar
  <type>-array<TAB>PATH<TAB>V1<TAB>V2...                  set an inline array
  <type>[-array]-default<TAB>...                          set if not that type
  literal[-default]<TAB>PATH<TAB>TEXT                     set from value syntax
  raw[-default]<TAB>PATH<TAB>INFO<TAB>CONTENT             set a raw block
  empty<TAB>PATH   comment<TAB>PATH<TAB>TEXT   remove<TAB>PATH
  clear-comments<TAB>PATH                                 drop comments above
  banner<TAB>on|off                                       add or drop info block
String, comment, and raw CONTENT values read escapes the way a file does, as
NEWLINE or TAB between a pair of U+25C9 marks. A raw op's INFO is taken as
written, since a fence label has no escapes. A backslash is text. A line that
starts with # is a script comment, indented or not.

Types (get only, --string by default):
  --int --float --bool --datetime --string --raw --rawinfo --duration --size
  --array                                read the value as an array of the type
  --rawinfo reads a raw block's info-string, which is its fence tag, instead
  of its content
  --duration prints milliseconds and --size prints bytes. A bare number takes
  its unit from the field name, such as timeout-ms or cache_mb, or else from
  the --unit option
  An index in PATH, such as name(0), picks an instance of the field, never an
  item of its array, so --array is how a script reads the items

Options (the subcommands each belongs to are in parentheses):
  --default=VALUE                        (get) print VALUE when the read isn't
                                         Good. It implies --on-bad=default.
                                         For an array, VALUE fills each bad
                                         slot. A set -e script passes
                                         --default= to read an empty or missing
                                         value as an empty line at exit 0
  --on-bad=error|default|flag            (get) error fails loudly. default
                                         prints the --default value. flag
                                         prints the value when the read is
                                         Good, an empty line when it is Empty,
                                         and nothing otherwise, with the status
                                         as the exit code. Under --slots a bad
                                         slot's value is empty. flag is the
                                         default
  --slots                                (get) prefix each line with its slot
                                         status and a tab, with one line per
                                         element or per wildcard slot
  --json                                 (get/instances/children/paths) print
                                         one JSON object per line, with the
                                         field's path, value, and line. See
                                         'shcl help' for the details
  --paths                                (instances) print the path that reads
                                         each instance, such as shard(0),
                                         instead of its value
  --unit=UNIT                            (get) name the unit a bare number is
                                         in, when the field name doesn't give
                                         one. --duration takes ms s m h d, and
                                         --size takes B kB KB MB GB TB KiB MiB
                                         GiB TiB
  --decimal                              (get) make --size read KB to TB as
                                         powers of 1000 instead of 1024
  --no-banner                            (init, and set --write when it creates
                                         FILE) leave out the info block, which
                                         names the format and points to its
                                         spec
  --write                                (fmt/set/migrate/upgrade) rewrite
                                         FILE in place through a temp file and
                                         a rename. The short form is -w. It's
                                         refused with a FILE of '-'
  --lossy                                (fmt/set/migrate) go ahead even when
                                         the result would delete lines or
                                         values from the file. Without --lossy,
                                         the write is refused at exit 7 and
                                         nothing changes. set and migrate
                                         without --write exit 7 too, and set
                                         prints nothing. fmt takes --lossy
                                         only with --write
  --from=FORMAT                          (migrate/upgrade) say which format
                                         the file was written for, by name,
                                         such as 2.0 or 3.0-a37, or a major
                                         alone, such as 2, and rewrite the
                                         spellings it and these rules read
                                         differently. Without it, those are
                                         left alone and the command exits 7.
                                         With it, upgrade writes nothing and
                                         exits 7 when the fresh file would
                                         still have an error, and names the
                                         lines. On a file that wasn't written
                                         for FORMAT, it can change good lines.
                                         A name no format has is a usage
                                         error. With --write, the backup has
                                         the original
  --check                                (fmt/migrate) print nothing and exit 6
                                         when fmt would change the file or
                                         migrate would rewrite a line, which
                                         is named on stderr. Exit 7 instead
                                         when --write would refuse the file
  --strictness=loose|standard|strict     (get/set/fmt/check/count/instances/
                                         children/paths) set how strictly FILE
                                         loads. 1|2|3 also work. The default
                                         is standard
  --schema=SCHEMA                        (check/init) validate FILE against a
                                         schema, which adds V### diagnostics.
                                         Without it, check uses FILE's Schema
                                         line
  --layer=FILE                           (get/set/fmt/count/instances/children/
                                         paths) merge a layer under FILE with
                                         lower priority. It can repeat, and the
                                         earlier ones rank lower
  --set=PATH=VALUE                       (get/set/fmt/count/instances/children/
                                         paths) edit one path, applied after
                                         all files. It can repeat. A path that
                                         matches several fields is refused.
                                         Use name(0) to pick one. On 'set' it
                                         edits the document itself, so the
                                         edit persists with --write. VALUE
                                         goes in as data. Its type still
                                         follows the text, so 8 is an int, but
                                         a comma or quote in it is content
                                         rather than syntax
  --set-literal=PATH=TEXT                (same subcommands) like --set, except
                                         TEXT goes in as value syntax, the way
                                         a file writes it. 'ports=[80, 443]'
                                         writes an array of 2 elements,
                                         'title=\"My App\"' a string, and
                                         'color=`#FF8800`' a backtick value.
                                         Text with a # outside quotes is
                                         refused, and so is text that spans
                                         lines
  --set-default=PATH=VALUE               (same) like --set, but only where the
  --set-literal-default=PATH=TEXT        path is missing or has an empty
                                         value. These write out defaults
  --remove=PATH                          (same) delete every field the path
                                         matches, along with its subtree. That
                                         means each instance of a repeated
                                         name and each wildcard match.
                                         Removing nothing isn't an error, but
                                         a PATH that can't parse is
The 5 options above share one ordered list, so when 2 of them touch the same
path, they apply in the order given. Raw blocks still go in through the ops
script.

With --json, each line is one JSON object, with its keys in this order:
  \"path\"    the path that reads that one field, with (N) on a name that its
            parent repeats
  \"name\"    on children only
  \"value\"   always a string. On get it's the value read, or the --default in
            its place. Elsewhere it's the field's value. An array comes in
            brackets, a raw block gives its content, and a field without a
            value gives an empty string
  \"line\"    the field's line in the file it came from, or 0 when an edit made
            the field
  \"status\"  on get --slots only
paths --json lists every field, repeats included. A wildcard slot that matched
nothing has an empty path and line 0.

Value options take either form, such as --default=VALUE or --default VALUE.
In the space form the next argument is the value whatever it looks like, so
--default --int reads --int as the default. Use -- to end the options when a
FILE or PATH begins with a dash. The flags -h, --help, -v, -V, --version,
--about, and --donate count anywhere an option can go. When a run has several,
each prints once, in the order given.
An option that a subcommand doesn't use is a usage error instead of being
ignored. These are also refused:
  --write with --layer, with --set outside 'set', or with a FILE of '-'
  --lossy on 'fmt' without --write
  --no-banner on 'set' without --write
  --check with --write, --layer, or --set
  --paths with --json
  --layer=- on 'set'
  --array with --raw, --rawinfo, --duration, or --size
  --default with --on-bad=error or --on-bad=flag
  --on-bad=default without --default
  --unit without --duration or --size
  --decimal without --size
  '-' named more than once across FILE, --layer, and --schema
  a PATH that can't parse, with or without --default
Two options that ask for different answers are a usage error, whichever order
they come in, and the error names both. That means two different type
options, or one value option given two different values. Repeating an option
with the same value is allowed. --layer and --set are ordered lists, so they
can repeat.
Every subcommand that loads a document prints the load's diagnostics to
stderr, once per run. 'shcl explain CODE' gives the rule behind a code. An
in-place write is also refused when the rewrite would delete lines or values
from the file, unless --lossy is given. Where that would happen, set and
migrate without --write exit 7. fmt --write and set refuse a file that names a
newer format (H006) the same way, with no override. migrate refuses a file
that doesn't say which rules it was written for, when the 2.x and current
readings differ. --from=2.0 says the file is 2.x. migrate also reports a 2.x
binding that it can't convert. With --write, migrate and upgrade save the
original beside FILE as NAME_backup_YYYYmmDD-HHMMSS_format-vN.EXT, in local
time. N is the format the original was written for, and 2 for a file from
1.x. When that name is taken, they write nothing and exit 8. An upgrade writes
even when the fresh file drops lines or values, since the backup has them.
FILE may be '-' for stdin. With --layer, FILE is the highest file layer, and
each --layer is merged under it in order. --set applies last. 'fmt' with
layers prints the merged canonical document.

Exit codes:
  0  good
  1  usage error
  2  empty
  3  not found
  4  bad type
  5  multiple instances
  6  check failed, a strict load failed, init's schema has faults, or --check
     found a rewrite to make
  7  a result was refused for deleting lines or values without --lossy or for
     naming a newer format, migrate left something behind, or upgrade refused
     a file that reads two ways or would still have an error
  8  a file or stream couldn't be read or written
";

// About and donate are stdout, so they are byte-for-byte contracts across the
// bindings the same way the help text and the init banner are. The version
// interpolates from the crate so it cannot drift from Cargo.toml, and the build
// number is empty for a build outside the pipeline (build.rs).
const VERSION_LINE: &str = concat!(
	"shcl v",
	env!("CARGO_PKG_VERSION"),
	env!("SHCL_BUILD_SUFFIX")
);

// The version line plus the build's date, for a stamped build that isn't a
// release. The date is the viewer's own, so it can differ by a day between two
// people looking at one binary.
fn version_line() -> String {
	match build_date(env!("SHCL_BUILD_DATED")) {
		Some(date) => format!("{VERSION_LINE} ({date})"),
		None => VERSION_LINE.to_string(),
	}
}

// The build number is minutes from 2000 to the commit, in lower-case Crockford
// base32 (cicd.bash fBuildNumber). Seconds since 1970, or None when unstamped.
fn build_epoch(build: &str) -> Option<i64> {
	const DIGITS: &str = "0123456789abcdefghjkmnpqrstvwxyz";
	if build.is_empty() || build.len() > 9 {
		return None;
	}
	let mut minutes: i64 = 0;
	for c in build.chars() {
		minutes = minutes * 32 + DIGITS.find(c)? as i64;
	}
	Some(946_684_800 + minutes * 60)
}

fn build_date(build: &str) -> Option<String> {
	let (y, m, d) = local_civil(build_epoch(build)?);
	Some(format!("{y:04}-{m:02}-{d:02}"))
}

// Days since 1970 to a proleptic Gregorian date (Howard Hinnant's
// civil_from_days).
fn civil_from_days(days: i64) -> (i64, u32, u32) {
	let z = days + 719_468;
	let era = z.div_euclid(146_097);
	let doe = z.rem_euclid(146_097);
	let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
	let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	let mp = (5 * doy + 2) / 153;
	let d = (doy - (153 * mp + 2) / 5 + 1) as u32;
	let m = if mp < 10 { mp + 3 } else { mp - 9 } as u32;
	let y = yoe + era * 400 + i64::from(m <= 2);
	(y, m, d)
}

// The local date for a time, through the C library's zone rules. Falls back to
// the UTC date when the lookup fails, rather than print nothing.
#[cfg(unix)]
fn local_civil(epoch: i64) -> (i64, u32, u32) {
	// The 9 POSIX fields, then glibc's and the BSDs' tm_gmtoff and tm_zone,
	// which musl has too. Only the first 9 are read.
	#[repr(C)]
	struct Tm {
		sec: i32,
		min: i32,
		hour: i32,
		mday: i32,
		mon: i32,
		year: i32,
		wday: i32,
		yday: i32,
		isdst: i32,
		gmtoff: i64,
		zone: *const u8,
	}
	unsafe extern "C" {
		fn tzset();
		fn localtime_r(t: *const i64, tm: *mut Tm) -> *mut Tm;
	}
	let mut tm = Tm {
		sec: 0,
		min: 0,
		hour: 0,
		mday: 0,
		mon: 0,
		year: 0,
		wday: 0,
		yday: 0,
		isdst: 0,
		gmtoff: 0,
		zone: std::ptr::null(),
	};
	// SAFETY: tzset takes nothing. localtime_r writes only into tm, which is
	// at least as large as the platform's struct tm, and reads only t.
	let ok = unsafe {
		tzset();
		!localtime_r(&epoch, &mut tm).is_null()
	};
	if ok && (1..=12).contains(&(tm.mon + 1)) && (1..=31).contains(&tm.mday) {
		(
			i64::from(tm.year) + 1900,
			(tm.mon + 1) as u32,
			tm.mday as u32,
		)
	} else {
		civil_from_days(epoch.div_euclid(86_400))
	}
}

#[cfg(windows)]
fn local_civil(epoch: i64) -> (i64, u32, u32) {
	#[repr(C)]
	#[derive(Default)]
	struct SystemTime {
		year: u16,
		month: u16,
		dow: u16,
		day: u16,
		hour: u16,
		minute: u16,
		second: u16,
		ms: u16,
	}
	#[link(name = "kernel32")]
	unsafe extern "system" {
		fn SystemTimeToTzSpecificLocalTime(
			tz: *const u8,
			utc: *const SystemTime,
			local: *mut SystemTime,
		) -> i32;
	}
	let (y, m, d) = civil_from_days(epoch.div_euclid(86_400));
	let secs = epoch.rem_euclid(86_400);
	let utc = SystemTime {
		year: y as u16,
		month: m as u16,
		day: d as u16,
		hour: (secs / 3600) as u16,
		minute: (secs / 60 % 60) as u16,
		second: (secs % 60) as u16,
		..Default::default()
	};
	let mut local = SystemTime::default();
	// SAFETY: a null zone means the current one. Both structs are SYSTEMTIME's
	// 8 WORDs, and the call writes only into local.
	if unsafe { SystemTimeToTzSpecificLocalTime(std::ptr::null(), &utc, &mut local) } != 0 {
		(
			i64::from(local.year),
			u32::from(local.month),
			u32::from(local.day),
		)
	} else {
		(y, m, d)
	}
}

#[cfg(not(any(unix, windows)))]
fn local_civil(epoch: i64) -> (i64, u32, u32) {
	civil_from_days(epoch.div_euclid(86_400))
}

// The second line of `--version` and `--about`.
const COPYRIGHT_LINE: &str = "Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ].";

// What `--version` prints, and what `--about` opens with.
fn version_text() -> String {
	format!("{}\n{COPYRIGHT_LINE}\n", version_line())
}

const ABOUT_BODY: &str = "\
Project: https://github.com/yottacore/shcl
Licensed under the MIT License. Full text at:
  https://spdx.org/licenses/MIT.html
No warranty.

Simple Hierarchical Config Language. Forgiving to write, predictable to read.
Types live in your code, not in the file, so nothing is guessed at parse time.
One broken line is skipped with a note instead of taking down the whole file.
";

const DONATE: &str = "\
shcl is free software under the MIT License, and stays that way.

If it saves you time and you want to give something back:
  https://github.com/sponsors/jim-collier
  https://ko-fi.com/jimcollier

A star on the project, a clear bug report, or a mention to someone who needs it
are worth just as much.
";

/// The diagnostic code table behind `shcl explain`. One entry per code: a
/// `CODE|severity|summary` head line, then its detail indented two spaces.
/// spec.md's diagnostic tables are the long form; this is the same rules cut
/// to what a terminal shows. Like the help text it is byte-for-byte across the
/// bindings, and crosscheck compares every code.
const CODES: &str = "\
E001|error|field line under a parent that has stacked '- ' list items
  A parent has list items or named children, but not both. The field line
  is kept and the items stay.
E002|error|value after a last-segment selector (a.b(X): v)
  The selector already says which instance, so the value has nowhere to go
  and is ignored. Put the value on the line that creates the instance.
E003|error|selector names an instance that doesn't exist
  This happens with a(5).b when there's only one a. An index selects an
  existing instance by position and never creates one, so a binding line
  should select by value instead.
E004|error|wildcard selector on a binding line
  Wildcards read every instance, so there's no single one to write to.
  They only work in queries.
E005|error|unterminated raw block, with no closing fence
  The block runs to the end of the file. Close it with a fence at the
  opening fence's indent.
E006|error|raw-block fence with no parent field to bind to
  A raw block is a field's value, so a fence needs a field line above it.
E007|error|stacked '- ' list item with no parent field
  A '- value' line is an item of the field above it.
E008|error|stacked '- ' list item under a parent with field children
  The parent already has named children, so the item is kept as written
  and binds nothing. What's written under it goes with it (E018).
E009|error|empty stacked '- ' list item
  A '-' with nothing after it has no value to add.
E011|error|stacked '- ' item for a field that already has a value
  The field's value is kept. The item is kept as written and binds
  nothing. A field is written one way or the other, not both.
E012|error|indentation matches no open level
  The line is skipped, and anything written deeper is skipped with it
  (E018). A save writes them back as they were when the indent has a
  space. A line indented with tabs alone would bind there, so it's lost.
  Indent to a column some open parent already uses.
E013|error|a line starting with '*', the old list item marker
  A list item is written '- value' now. The line is kept as written and
  binds nothing, and the other items still load. What's written under it
  goes with it.
E014|error|malformed line, or a bare field name that needs quotes
  A bare name is a letter, then letters, digits, '-', and '_'. A name that
  breaks only that rule, such as 404 or user name, still reads. The line is
  kept, and the lines under it load under that name. Quote the name to fix
  it. Any other malformed line is kept as written, and the lines under it
  go with it. The prose names the reason and the byte column. A field name
  with a quote that never closes is E014 too. A raw block the line opens is
  kept with it.
E015|error|missing colon, repaired as an empty value
  The name binds with no value instead of the line being dropped.
E016|error|nesting deeper than the 512-level cap, so the line is skipped
  The cap makes any loadable document safe to format, merge, and copy in
  every binding.
E017|error|an open quote or backtick in a value or selector body
  A piece that starts with a quote must end with the matching one. The line
  is kept verbatim and binds nothing. In a value, the lines under it still
  load, under the field with no value. The same typo in a field name is
  E014.
E018|error|line written under a line that was skipped
  The line is skipped along with the one above it, so the block under a
  skipped line never binds one level up instead. Fix the line above and
  this one comes back with it.
E019|error|a bracket array that isn't well formed
  An array is one line, ports: [80, 443], and [] is the empty array. Text
  after the closing ']', a bare '[' or ']' inside, an empty element, or no
  closing ']' on the line is malformed. Quote the value if it's text, as in
  log: \"[INFO] started\". A list item that is an array is E019 too, since
  arrays don't nest. The line is kept verbatim. It binds nothing, and
  nothing counts as lost. The lines under it still load, under the field
  with no value, so a read on the field is Empty when one of them loads and
  NotFound when none does.
E020|error|node cap exceeded, only under a caller-supplied cap
  The parse stopped there and the unparsed remainder counts as lost, so a
  later save refuses instead of writing a truncated file.
E021|error|array longer than the caller-supplied element cap
  The line is skipped whole instead of being cut down to a value the author
  never wrote. A fence line's info string is split the same way.
E022|error/hint|the diagnostics list was cut at the caller-supplied cap
  This entry ends the list and counts what wasn't listed. It's an error
  when any unlisted entry was an error, so a scan for errors still finds
  one. Otherwise it's a hint.
E023|error|a bad escape
  An escape is a name from the escape list between a pair of ◉ marks, such
  as ◉TAB◉, ◉NEWLINE◉, or ◉U+200B◉, and a real ◉ is written ◉ESCAPE_CHAR◉.
  Anything else between two marks is an error, and so is a mark with no
  partner. A backslash is plain text. The line is kept verbatim. It binds
  nothing, and a read on it is NotFound. When only the value is wrong, the
  lines under it still load, under the field with no value, and a read on
  the field is Empty once one of them loads. When the name is wrong, a raw
  block the line opens is kept with it.
E025|error|a tab, a quote, a bracket, or a loose colon in bare text
  A bare value or list item may contain spaces, which are kept as typed. A
  tab or other whitespace, a quote, a bracket, or a colon with a space or
  the end after it is an error. For example, host: a.com port: 80 is two
  fields on one line. Put each field on its own line, or quote the value.
  An apostrophe inside a word, as in O'Brien, is text. An array element or
  a selector body takes no whitespace or quote, and a selector body takes
  no colon, comma, or paren either. Whitespace at either end is trimmed
  first. The line is kept verbatim and binds nothing. In a value, the lines
  under it still load, under the field with no value.
E026|error|a bare comma with a space or the end after it
  ports: 80, 443 is an error. Write the array in brackets, ports: [80, 443],
  or quote text that has a comma. A comma with text right after it is text,
  so opts: rw,noatime is one string. The line is kept verbatim and binds
  nothing. The lines under it still load, under the field with no value. A
  list item with a bare comma, such as - a, b, is kept the same way, and the
  other items still load.
E027|error|a list item like - name: or - name: value
  A colon with a space or the end after it is how YAML starts an object in
  a list, and SHCL writes one as an instance. A colon with text after it is
  fine, as in - localhost:8080. Quote the item if it's text, as in
  - \"name: a\". The line is kept as written, and the other items still load.
E028|error|an array on a field with lines under it
  A field with fields under it takes one plain value or none, so
  route: [GET, POST] with lines under it is an error. Give the field one
  value, and put the list in a field under it, such as methods: [GET, POST].
  The line is kept verbatim, and the lines under it load under the field
  with no value.
E029|error|a selector in brackets, the old spelling
  Selectors are written in parens, as in person(Bucky).city,
  person(\"New York\"), person(0), and person(*). Brackets are only for
  arrays. The line is kept as written and binds nothing. When it selects by
  value, the lines under it still load, under the instance it names. On a
  command line, quote the path, since a bare ( is a syntax error in most
  shells.
E030|error|a from that names no format, on a load with migrate
  A program loaded the file with migrate and a from that names no format,
  such as 1.2, or 2.0.0, a release number in place of a format. Nothing
  was converted, and the file was read as it is. Pass a name --from takes,
  such as 2.0 or 3.0-a37, or the major alone.
E031|error|a value that reads 2 ways, on a load with migrate
  A program loaded the file with migrate, and the line reads one way under
  the format the file was written in and another under these rules, such
  as p: a,b, an array in 2.x and one string now. It was kept as typed and
  counts as lost, and a save refuses until it's settled. Run shcl upgrade
  with --from naming the file's format, or edit the line.
H001|hint|repeated bare leaf (an array written as repeated lines)
  Repeated leaves are legal, since that's how instances are written. But
  'tags: red' twice and 'tags: [red, blue]' look alike, so the parser says
  which one it read. A schema's repeat bound above 1 turns the hint off.
  Names ignore case, so 'Order: a' and 'order: b' repeat one name, and the
  hint names each spelling.
H002|hint|a binding merged with a non-adjacent earlier one
  The two have the same name and value, so they combine. That's legal, and
  only the parser can see it happened. The prose names the earlier line,
  and a schema can turn the hint off per section with 'reopen: true'.
H005|hint|a value in another unit than its field name ends in
  timeout-ms: 5s reads as 5000 milliseconds, since a unit in the value
  wins over the one the name gives a bare number. It's legal, and often a
  slip.
H006|hint|the file names a newer format than this reader
  The info block's Format line names a format past the one this shcl reads,
  so the file may use rules it doesn't know, and a line can read
  differently than its author meant. The load goes on as usual, but a save
  is refused, since it would write each line by these rules. A shcl made
  for that format reads it as written.
H008|hint|a '#' against text opens a comment
  A '#' outside quotes opens a comment wherever it sits, so
  url: http://h/#frag reads http://h/, color: #fff reads nothing, and
  lang: c# reads c. Quote the value to keep the '#', as in color: \"#fff\".
  The hint comes when text sits right before the '#' in a bare value, an
  array element, a selector body, or a fence label, or right after it where
  that piece is empty. A blank before it, as in port: 80  # main, makes a
  plain comment. A fence label can't contain a '#'.
H009|hint|2 plain blocks merged into one, so their children repeat
  A line with no value that opens a block an earlier such line opened,
  under the same parent, joins that block, as 'planet:' twice does. A
  child under it that repeats one from before gets H001, and this hint
  names them on the later block's line. If 2 blocks were meant, give each
  a value, as in 'planet: Earth'. If arrays were meant, H001 has that
  advice. A schema's repeat bound above 1 on every child it names turns
  it off.
H010|hint|a bare number in a selector picked by position, not by value
  A bare number in a selector is an index, so node(2) is the third
  'node', counting from 0. When another 'node' has the value 2, the line
  binds under the third one, which may not be the one meant. Quote the
  number, as in node(\"2\"), to pick the instance whose value is 2. Keep
  it bare to pick by position. A lookup path reads the same way, and
  get, count, instances and children print this hint for one on stderr.
V001|error|unknown field
  No schema path matches it. Only the topmost unknown node is reported,
  and its subtree is skipped. The prose has the did-you-mean suggestion.
V002|error|required path missing
  The path is declared 'required: yes', and nothing in the document
  resolves it.
V003|error|wrong type
  The value doesn't read as the declared type.
V004|error|value not in the allowed set
  The line number is where the node's first offending element is.
V005|error|below the declared min
  The prose names the bound and the value that missed it.
V006|error|above the declared max
  The prose names the bound and the value that missed it.
V007|error|instance count out of repeat bounds
  There are too few or too many instances of a field that the schema
  bounds with 'repeat'.
V008|error|repeated field with no repeat in the schema
  A field without children is written more than once under one parent, and
  the schema gives it no 'repeat', so a read finds more than one value. Give
  it a 'repeat' above 1, or write one line, such as an array.
V090|error|unknown schema key
  It's a schema fault. The key is dropped, and the rest of the schema still
  checks the document. The line number is a schema line.
V091|error|unknown schema type name
  It's a schema fault, on a schema line.
V092|error|bad schema constraint value
  It's a schema fault, on a schema line. It also fires for min or max
  without a numeric type, and for 'allowed' with 'type: raw'.
V093|error|bad schema path
  It's a schema fault, on a schema line. The path spelling couldn't be
  read, so the unknown-field sweep turns off with it.
V094|error|bad fragment declaration
  The fragment has no name, is a duplicate, or has a non-field key inside.
  It's a schema fault, on a schema line.
V095|error|'inherits' names no declared fragment
  It's a schema fault, on a schema line. A mount naming a missing fragment
  checks nothing at the mount.
V096|error|schema expands to more fields than generation allows
  Generation lays every path out flat, so mounts multiply. The line number
  is 0, since this is about the output rather than a schema line.
V097|error|generated output doesn't load, or fails its own schema
  init checks its own output before returning it, so a starter config that
  would fail its first check is a fault instead. A default outside its
  field's constraints is one cause. A required path nothing can generate is
  the other, such as one with an index selector, a(0), or a * name. The
  line number is 0.
V099|error|schema failed to load
  The schema had error diagnostics of its own, and they're printed above
  this one with their own line numbers. The line number is 0.
";

/// Codes no load reports any more: `CODE|severity it had|replacement`, with
/// the replacement empty when nothing took its rule. An old log can still
/// name one, so `explain` says where it went rather than calling it unknown.
const RETIRED: &str = "\
E010|error|E026
E024|error|
H003|hint|
H004|hint|
H007|hint|
";

fn status_code(st: Status) -> u8 {
	match st {
		Status::Good => 0,
		Status::Empty => 2,
		Status::NotFound => 3,
		Status::BadType => 4,
		Status::Multiple => 5,
		Status::BadPath => 1,
	}
}

/// Which spelling produced one edit. They share a single ordered list, so two
/// options touching the same path resolve in the order given.
#[derive(Clone, Copy, PartialEq)]
enum SetKind {
	Data,
	Literal,
	DataDefault,
	LiteralDefault,
	Remove,
}

/// One `--set`/`--set-literal` override. Both spellings share a list so they
/// apply in the order given, which is what decides the winner when two target
/// the same path.
struct Set {
	path: String,
	value: String,
	kind: SetKind,
}

impl Set {
	fn apply(&self, doc: &mut Document) -> shcl::SetStatus {
		match self.kind {
			SetKind::Data => doc.set_string(&self.path, &self.value),
			SetKind::Literal => doc.set_literal(&self.path, &self.value),
			SetKind::DataDefault => doc.set_string_default(&self.path, &self.value),
			SetKind::LiteralDefault => doc.set_literal_default(&self.path, &self.value),
			// Removing nothing is not a failure, the same as the ops script's
			// `remove`: the point of the option is the path's absence after.
			SetKind::Remove => {
				doc.remove(&self.path);
				shcl::SetStatus::Ok
			}
		}
	}
	fn opt(&self) -> &'static str {
		match self.kind {
			SetKind::Data => "--set",
			SetKind::Literal => "--set-literal",
			SetKind::DataDefault => "--set-default",
			SetKind::LiteralDefault => "--set-literal-default",
			SetKind::Remove => "--remove",
		}
	}
}

/// The type options, as one list. `Kind::from_opt` is still the reader; this
/// is for the places that need the spellings themselves - the did-you-mean on
/// a typo, and the per-subcommand help.
const TYPE_OPTS: [&str; 9] = [
	"--int",
	"--float",
	"--bool",
	"--datetime",
	"--string",
	"--raw",
	"--rawinfo",
	"--duration",
	"--size",
];

#[derive(Clone, Copy, PartialEq)]
enum Kind {
	Int,
	Float,
	Bool,
	Datetime,
	String,
	Raw,
	RawInfo,
	Duration,
	Size,
}

impl Kind {
	fn from_opt(opt: &str) -> Option<Kind> {
		Some(match opt {
			"--int" => Kind::Int,
			"--float" => Kind::Float,
			"--bool" => Kind::Bool,
			"--datetime" => Kind::Datetime,
			"--string" => Kind::String,
			"--raw" => Kind::Raw,
			"--rawinfo" => Kind::RawInfo,
			"--duration" => Kind::Duration,
			"--size" => Kind::Size,
			_ => return None,
		})
	}
	fn name(self) -> &'static str {
		match self {
			Kind::Int => "int",
			Kind::Float => "float",
			Kind::Bool => "bool",
			Kind::Datetime => "datetime",
			Kind::String => "string",
			Kind::Raw => "raw",
			Kind::RawInfo => "rawinfo",
			Kind::Duration => "duration",
			Kind::Size => "size",
		}
	}
}

#[derive(Clone, Copy, PartialEq)]
enum OnBad {
	Error,
	Default,
	Flag,
}

impl OnBad {
	fn name(self) -> &'static str {
		match self {
			OnBad::Error => "error",
			OnBad::Default => "default",
			OnBad::Flag => "flag",
		}
	}
}

struct Opts {
	kind: Kind,
	// Which type option was given, if any. `kind` cannot answer that, since it
	// starts at the default type.
	kind_opt: Option<Kind>,
	kind_text: Option<String>, // as it was typed, for the competing-pair message
	// The first competing pair the line held. Two options that ask for different
	// answers are a usage error whichever order they came in, so the pair is
	// recorded here rather than refused on the spot and the "not valid for this
	// subcommand" answer still comes first. `clash_opt` is set when the pair is
	// one option repeated with a different value, in which case a and b are the
	// two values; otherwise a and b are whole option spellings.
	clash_opt: Option<&'static str>,
	clash: Option<(String, String)>,
	array: bool,
	slots: bool,
	json: bool,
	paths: bool,
	default: Option<String>,
	on_bad: OnBad,
	// What an explicit --on-bad asked for, whatever the order. --default sets
	// on_bad too, so without this the two options silently overwrote each other
	// and which one survived depended on which came last.
	on_bad_arg: Option<OnBad>,
	on_bad_text: Option<String>,
	strictness: Strictness,
	strictness_text: Option<String>,
	write: bool,
	lossy: bool,
	from: Option<String>,
	check: bool,
	no_banner: bool,
	schema: Option<String>,
	unit: Option<String>, // --unit, read against the type at check time
	decimal: bool,
	layers: Vec<String>,     // lower-priority layers, in listed order
	sets: Vec<Set>,          // final override layer, in the order given
	args: Vec<String>,       // positional: FILE [PATH]
	seen: Vec<&'static str>, // canonical names of options given, for per-command validation
	// A value option in space form that took the LAST word on the line. That
	// word is usually the FILE, and the usage line alone never says so.
	swallowed: Option<(String, String)>,
}

/// The informational outputs the command line asks for, each once, in the
/// order first asked. Only tokens in option position count: the value of a
/// value-taking option and anything after `--` are data (a FILE or PATH
/// written `-h` needs the `--` anyway, since the option parser would refuse
/// it). Scanning values too once let a read of a missing path answer with the
/// help text and exit 0. `--about` opens with the version line, so it covers
/// `--version`.
fn asked_for(argv: &[String]) -> Vec<&'static str> {
	let mut asked: Vec<&'static str> = Vec::new();
	let mut i = 0;
	while i < argv.len() {
		let want = match argv[i].as_str() {
			"-h" | "--help" => "help",
			"-v" | "-V" | "--version" => "version",
			"--about" => "about",
			"--donate" => "donate",
			"--" => break,
			"--default"
			| "--on-bad"
			| "--strictness"
			| "--schema"
			| "--from"
			| "--unit"
			| "--layer"
			| "--set"
			| "--set-literal"
			| "--set-default"
			| "--set-literal-default"
			| "--remove" => {
				i += 1;
				""
			}
			_ => "",
		};
		if !want.is_empty() && !asked.contains(&want) {
			asked.push(want);
		}
		i += 1;
	}
	if asked.contains(&"about") {
		asked.retain(|w| *w != "version");
	}
	asked
}

/// The flags that ask for an informational output.
const INFO_FLAGS: [&str; 7] = [
	"-h",
	"--help",
	"-v",
	"-V",
	"--version",
	"--about",
	"--donate",
];

/// A path no document can hold, which a remove would take as a miss and
/// exit 0: one the scanner rejects, or one with a value part. A missing path
/// or a wildcard is still fine.
fn unusable_path(doc: &Document, path: &str) -> bool {
	matches!(
		doc.check_set_path(path),
		shcl::SetStatus::BadPath | shcl::SetStatus::ValueInPath
	)
}

/// A path with a selector in brackets, the old spelling (E029). A 2.x habit
/// still types it, so a refusal names it.
fn bracket_path(path: &str) -> bool {
	let mut tok = Tokens::default();
	tokenize(path, b':', true, Rules::Current, &mut tok);
	tok.bracket_selector.is_some()
}

const BRACKET_PATH: &str = "a selector is written in parens now, name(value)";

/// What a path the scanner refused is called.
fn bad_path(path: &str) -> &'static str {
	if bracket_path(path) {
		BRACKET_PATH
	} else {
		"not a usable path"
	}
}

/// A read's PATH that cannot parse is a usage error, the same as --remove's.
/// The library's `_or` reads give their default for it, so `get --default`
/// would print the default at exit 0 and a 2.x script would never hear about it.
fn refuse_read_path(path: &str) -> bool {
	if !unusable_path(&Document::new(), path) {
		return false;
	}
	errln!("bad PATH ({}): {} (see --help)", bad_path(path), path);
	true
}

/// H010 for a lookup path: a bare number in a selector picks an instance by
/// position, where another instance has the number as its value. A library
/// lookup has nowhere to say so, so the CLI does (2026110217340701).
fn say_index_hints(doc: &Document, path: &str) {
	let mut tok = Tokens::default();
	tokenize(path, b':', true, Rules::Current, &mut tok);
	for seg in &tok.segments {
		let Some(sel) = seg.selector.filter(|s| s.quote == Quote::None) else {
			continue;
		};
		let body = &path[sel.start..sel.end];
		let digits = body.strip_prefix('+').unwrap_or(body);
		if digits.is_empty() || !digits.bytes().all(|b| b.is_ascii_digit()) {
			continue;
		}
		let (Ok(n), Some(k)) = (digits.parse::<u64>(), path[sel.end..].find(')')) else {
			continue;
		};
		let end = sel.end + k + 1;
		let by_value = format!("{}\"{}\"{}", &path[..sel.start], n, &path[sel.end..end]);
		let (a, b) = (doc.read_line(&path[..end]), doc.read_line(&by_value));
		if a.status == Status::Good && b.status == Status::Good && a.value != b.value {
			errln!(
				"{}: Hint: H010 index {} picks a '{}' by position, not the one whose value is {}; write (\"{}\") to pick that one by value",
				path,
				n,
				&path[seg.name.start..seg.name.end],
				n,
				n
			);
		}
	}
}

/// PATH=VALUE at the first `=` outside quotes and parens, so a selector
/// holding one (`x(a=b).c=1`) still addresses its instance. The tokenizer
/// reads the path half with `=` as its separator, so quotes and parens
/// mean here exactly what they mean in a file; an argument whose path half
/// is not a path at all has no `=` to split at.
fn split_set(arg: &str) -> Option<(&str, &str)> {
	let mut tok = Tokens::default();
	tokenize(arg, b'=', true, Rules::Current, &mut tok);
	tok.sep.map(|i| (&arg[..i], &arg[i + 1..]))
}

/// Levenshtein distance capped at `cap`; past it, `cap + 1`. The validator has
/// one of these for schema field names, but it is not public API and the CLI's
/// lists are a dozen short words, so the CLI computes its own.
fn edit_distance(a: &str, b: &str, cap: usize) -> usize {
	let a: Vec<char> = a.chars().collect();
	let b: Vec<char> = b.chars().collect();
	let inf = cap + 1;
	if a.len().abs_diff(b.len()) > cap {
		return inf;
	}
	let mut prev: Vec<usize> = (0..=b.len()).collect();
	let mut cur = vec![0usize; b.len() + 1];
	for i in 1..=a.len() {
		cur[0] = i;
		for j in 1..=b.len() {
			let cost = usize::from(a[i - 1] != b[j - 1]);
			cur[j] = (prev[j] + 1).min(cur[j - 1] + 1).min(prev[j - 1] + cost);
		}
		std::mem::swap(&mut prev, &mut cur);
	}
	prev[b.len()].min(inf)
}

/// "; did you mean 'x'?" for the nearest candidate within two edits, or
/// nothing. Same wording the validator's unknown-field suggestion uses, and
/// prose either way - a typo's exit code is 1 whether or not this has an idea.
fn suggest(cands: &[&str], word: &str) -> String {
	// Every candidate is ASCII, and C counts distance in bytes where the other
	// three count characters, so a word that is not ASCII gets no suggestion
	// rather than one the four bindings could disagree on.
	if !word.is_ascii() {
		return String::new();
	}
	let w = word.to_ascii_lowercase();
	let mut best: Option<(usize, &str)> = None;
	for c in cands {
		let d = edit_distance(&w, &c.to_ascii_lowercase(), 2);
		if d <= 2 && best.is_none_or(|(bd, _)| d < bd) {
			best = Some((d, c));
		}
	}
	match best {
		Some((_, c)) => format!("; did you mean '{}'?", c),
		None => String::new(),
	}
}

/// Every command word, for the same. The informational flags are in the list
/// too, so a word left over from 2.x, such as `version`, points at its flag.
fn command_names() -> Vec<&'static str> {
	let mut v: Vec<&'static str> = COMMANDS.to_vec();
	v.extend(["help", "--version", "--about", "--donate"]);
	v
}

/// Every option spelling some subcommand takes. Built from the table
/// `check_opts` judges against, so a new option becomes suggestable the moment
/// it is accepted somewhere.
fn option_names() -> Vec<&'static str> {
	// The informational flags are in no subcommand's table but are options to
	// anyone typing one.
	let mut v: Vec<&'static str> = vec!["--help", "--version", "--about", "--donate"];
	for cmd in COMMANDS {
		for o in allowed_opts(cmd) {
			if *o == "--<type>" {
				for t in TYPE_OPTS {
					if !v.contains(&t) {
						v.push(t);
					}
				}
			} else if !v.contains(o) {
				v.push(o);
			}
		}
	}
	v
}

/// Options a release took that a later one renamed, with the spelling that
/// took over. beta1's own hint names `--from-2x`, so a program built on it
/// keeps sending people to a flag that's gone.
const RENAMED_OPTS: [(&str, &str); 1] = [("--from-2x", "--from=2.0")];

/// What an unknown option's message adds: where a renamed one went, or the
/// nearest real one.
fn option_hint(name: &str) -> String {
	match RENAMED_OPTS.iter().find(|(old, _)| *old == name) {
		Some((_, new)) => format!("; it's '{}' now", new),
		None => suggest(&option_names(), name),
	}
}

/// A real option by any spelling, `-w` included. The suggestions draw on
/// `option_names` alone, which leaves the short form out.
fn known_option(name: &str) -> bool {
	name == "-w" || option_names().contains(&name)
}

fn parse_opts(argv: &[String]) -> Result<Opts, String> {
	let mut o = Opts {
		kind: Kind::String,
		kind_opt: None,
		kind_text: None,
		clash_opt: None,
		clash: None,
		array: false,
		slots: false,
		json: false,
		paths: false,
		default: None,
		on_bad: OnBad::Flag,
		on_bad_arg: None,
		on_bad_text: None,
		strictness: Strictness::Standard,
		strictness_text: None,
		write: false,
		lossy: false,
		from: None,
		check: false,
		no_banner: false,
		schema: None,
		unit: None,
		decimal: false,
		layers: Vec::new(),
		sets: Vec::new(),
		args: Vec::new(),
		seen: Vec::new(),
		swallowed: None,
	};
	// Value-taking options accept both --opt=VALUE and the space form --opt VALUE.
	let mut i = 0;
	while i < argv.len() {
		let a = argv[i].as_str();
		// Everything after `--` is positional, so a file or path may begin
		// with a dash.
		if a == "--" {
			o.args.extend(argv[i + 1..].iter().cloned());
			return Ok(o);
		}
		if let Some(k) = Kind::from_opt(a) {
			if let (Some(prev), Some(prev_text)) = (o.kind_opt, o.kind_text.take())
				&& prev != k
			{
				note_clash(&mut o, None, &prev_text, a);
			}
			o.kind = k;
			o.kind_opt = Some(k);
			o.kind_text = Some(a.to_string());
			o.seen.push("--<type>");
			i += 1;
			continue;
		}
		match a {
			"--array" => {
				o.array = true;
				o.seen.push("--array");
			}
			"--slots" => {
				o.slots = true;
				o.seen.push("--slots");
			}
			"--json" => {
				o.json = true;
				o.seen.push("--json");
			}
			"--paths" => {
				o.paths = true;
				o.seen.push("--paths");
			}
			"--write" | "-w" => {
				o.write = true;
				o.seen.push("--write");
			}
			"--lossy" => {
				o.lossy = true;
				o.seen.push("--lossy");
			}
			"--check" => {
				o.check = true;
				o.seen.push("--check");
			}
			"--no-banner" => {
				o.no_banner = true;
				o.seen.push("--no-banner");
			}
			"--decimal" => {
				o.decimal = true;
				o.seen.push("--decimal");
			}
			"--default"
			| "--on-bad"
			| "--strictness"
			| "--schema"
			| "--from"
			| "--unit"
			| "--layer"
			| "--set"
			| "--set-literal"
			| "--set-default"
			| "--set-literal-default"
			| "--remove" => {
				i += 1;
				let v = argv
					.get(i)
					.ok_or_else(|| format!("missing value for {} (try {}=VALUE)", a, a))?;
				set_value_opt(&mut o, a, v)?;
				if i + 1 == argv.len() {
					o.swallowed = Some((a.to_string(), v.clone()));
				}
			}
			_ if a.starts_with("--default=") => set_value_opt(&mut o, "--default", &a[10..])?,
			_ if a.starts_with("--on-bad=") => set_value_opt(&mut o, "--on-bad", &a[9..])?,
			_ if a.starts_with("--strictness=") => set_value_opt(&mut o, "--strictness", &a[13..])?,
			_ if a.starts_with("--schema=") => set_value_opt(&mut o, "--schema", &a[9..])?,
			_ if a.starts_with("--from=") => set_value_opt(&mut o, "--from", &a[7..])?,
			_ if a.starts_with("--unit=") => set_value_opt(&mut o, "--unit", &a[7..])?,
			_ if a.starts_with("--layer=") => set_value_opt(&mut o, "--layer", &a[8..])?,
			_ if a.starts_with("--set=") => set_value_opt(&mut o, "--set", &a[6..])?,
			_ if a.starts_with("--set-literal-default=") => {
				set_value_opt(&mut o, "--set-literal-default", &a[22..])?
			}
			_ if a.starts_with("--set-literal=") => {
				set_value_opt(&mut o, "--set-literal", &a[14..])?
			}
			_ if a.starts_with("--set-default=") => {
				set_value_opt(&mut o, "--set-default", &a[14..])?
			}
			_ if a.starts_with("--remove=") => set_value_opt(&mut o, "--remove", &a[9..])?,
			_ if a.starts_with('-') && a.len() > 1 => {
				// The suggestion is against the name half: `--stricness=1` is a
				// typo in the option, not in a spelling that includes a value.
				let name = a.split('=').next().unwrap_or(a);
				// Every value option is matched above, so a real name here is a
				// flag given a value. Calling it unknown would suggest it back.
				if known_option(name) {
					return Err(format!("option {} takes no value (see --help)", name));
				}
				return Err(format!(
					"unknown option: {}{} (see --help)",
					a,
					option_hint(name)
				));
			}
			_ => o.args.push(argv[i].clone()),
		}
		i += 1;
	}
	Ok(o)
}

/// Record the first competing pair. Only the first is kept: the line is already
/// a usage error, and a second pair would just change which one gets named.
fn note_clash(o: &mut Opts, opt: Option<&'static str>, a: &str, b: &str) {
	if o.clash.is_none() {
		o.clash_opt = opt;
		o.clash = Some((a.to_string(), b.to_string()));
	}
}

fn set_value_opt(o: &mut Opts, name: &str, v: &str) -> Result<(), String> {
	match name {
		"--default" => {
			if let Some(prev) = o.default.take()
				&& prev != v
			{
				note_clash(o, Some("--default"), &prev, v);
			}
			o.default = Some(v.to_string());
			o.on_bad = OnBad::Default;
			o.seen.push("--default");
		}
		"--on-bad" => {
			let mode = match v.to_ascii_lowercase().as_str() {
				"error" => OnBad::Error,
				"default" => OnBad::Default,
				"flag" => OnBad::Flag,
				_ => return Err(format!("bad --on-bad value: {} (see --help)", v)),
			};
			if let Some(prev) = o.on_bad_text.take()
				&& o.on_bad_arg != Some(mode)
			{
				note_clash(o, Some("--on-bad"), &prev, v);
			}
			o.on_bad = mode;
			o.on_bad_arg = Some(mode);
			o.on_bad_text = Some(v.to_string());
			o.seen.push("--on-bad");
		}
		"--strictness" => {
			let level = Strictness::from_arg(v)
				.ok_or_else(|| format!("bad --strictness value: {} (see --help)", v))?;
			if let Some(prev) = o.strictness_text.take()
				&& o.strictness != level
			{
				note_clash(o, Some("--strictness"), &prev, v);
			}
			o.strictness = level;
			o.strictness_text = Some(v.to_string());
			o.seen.push("--strictness");
		}
		"--schema" => {
			if let Some(prev) = o.schema.take()
				&& prev != v
			{
				note_clash(o, Some("--schema"), &prev, v);
			}
			o.schema = Some(v.to_string());
			o.seen.push("--schema");
		}
		"--from" => {
			if !known_format(v) {
				return Err(format!(
					"bad --from value (no format has that name): {} (see --help)",
					v
				));
			}
			if let Some(prev) = o.from.take()
				&& prev != v
			{
				note_clash(o, Some("--from"), &prev, v);
			}
			o.from = Some(v.to_string());
			o.seen.push("--from");
		}
		"--unit" => {
			if let Some(prev) = o.unit.take()
				&& prev != v
			{
				note_clash(o, Some("--unit"), &prev, v);
			}
			o.unit = Some(v.to_string());
			o.seen.push("--unit");
		}
		"--layer" => {
			o.layers.push(v.to_string());
			o.seen.push("--layer");
		}
		"--remove" => {
			if v.is_empty() {
				return Err("bad --remove value (want PATH) (see --help)".to_string());
			}
			if unusable_path(&Document::new(), v) {
				return Err(format!(
					"bad --remove value ({}): {} (see --help)",
					bad_path(v),
					v
				));
			}
			o.sets.push(Set {
				path: v.to_string(),
				value: String::new(),
				kind: SetKind::Remove,
			});
			o.seen.push("--remove");
		}
		"--set" | "--set-literal" | "--set-default" | "--set-literal-default" => {
			let (p, val) = split_set(v).filter(|(p, _)| !p.is_empty()).ok_or_else(|| {
				format!(
					"bad {} value (want PATH=VALUE, quotes and parens balanced): {} (see --help)",
					name, v
				)
			})?;
			let (kind, canon) = match name {
				"--set-literal" => (SetKind::Literal, "--set-literal"),
				"--set-default" => (SetKind::DataDefault, "--set-default"),
				"--set-literal-default" => (SetKind::LiteralDefault, "--set-literal-default"),
				_ => (SetKind::Data, "--set"),
			};
			o.sets.push(Set {
				path: p.to_string(),
				value: val.to_string(),
				kind,
			});
			o.seen.push(canon);
		}
		_ => return Err(format!("unknown option: {} (see --help)", name)),
	}
	Ok(())
}

/// The options each subcommand takes. `check_opts` judges against it, the
/// per-subcommand help is cut from the full help with it, and the shell
/// completions have the same table (check-completions.bash diffs the two).
fn allowed_opts(cmd: &str) -> &'static [&'static str] {
	let allowed: &[&str] = match cmd {
		"get" => &[
			"--<type>",
			"--array",
			"--slots",
			"--json",
			"--unit",
			"--decimal",
			"--default",
			"--on-bad",
			"--strictness",
			"--layer",
			"--set",
			"--set-literal",
			"--set-default",
			"--set-literal-default",
			"--remove",
		],
		"set" => &[
			"--strictness",
			"--layer",
			"--set",
			"--set-literal",
			"--set-default",
			"--set-literal-default",
			"--remove",
			"--write",
			"--lossy",
			"--no-banner",
		],
		"fmt" => &[
			"--write",
			"--lossy",
			"--check",
			"--strictness",
			"--layer",
			"--set",
			"--set-literal",
			"--set-default",
			"--set-literal-default",
			"--remove",
		],
		"check" => &["--strictness", "--schema"],

		"init" => &["--schema", "--no-banner"],
		"migrate" => &["--write", "--lossy", "--from", "--check"],
		"upgrade" => &["--write", "--from"],
		"tokens" | "explain" => &[],
		"count" => &[
			"--strictness",
			"--layer",
			"--set",
			"--set-literal",
			"--set-default",
			"--set-literal-default",
			"--remove",
		],
		"instances" => &[
			"--paths",
			"--json",
			"--strictness",
			"--layer",
			"--set",
			"--set-literal",
			"--set-default",
			"--set-literal-default",
			"--remove",
		],
		"children" | "paths" => &[
			"--json",
			"--strictness",
			"--layer",
			"--set",
			"--set-literal",
			"--set-default",
			"--set-literal-default",
			"--remove",
		],
		_ => &[],
	};
	allowed
}

/// The subcommand a help asks about, if any. `shcl help CMD` names it after the
/// word, which takes one topic at most and the informational flags;
/// `shcl CMD --help` names it first. A help flag after `help` asks for the same
/// thing twice, so it is no topic. A usage error comes back as its exit code.
fn help_topic(argv: &[String]) -> Result<Option<&str>, u8> {
	let first = argv.first().map(|s| s.as_str());
	let topic = if first == Some("help") {
		let words: Vec<&str> = argv[1..]
			.iter()
			.map(|s| s.as_str())
			.filter(|w| !INFO_FLAGS.contains(w))
			.collect();
		if words.len() > 1 {
			errln!("usage: shcl help [CMD] (see --help)");
			return Err(1);
		}
		words.first().copied()
	} else {
		first.filter(|f| !f.starts_with('-'))
	};
	match topic {
		None | Some("help") => Ok(None),
		Some(t) if COMMANDS.contains(&t) => Ok(Some(t)),
		Some(t) => {
			errln!(
				"unknown command: {}{} (see --help)",
				t,
				suggest(&command_names(), t)
			);
			Err(1)
		}
	}
}

/// One subcommand's slice of the help: its usage entry, the type block when it
/// takes one, and the option entries `allowed_opts` lets it have. Cut from the
/// full help rather than written out a second time, so the two cannot drift
/// and the four bindings stay byte-identical for free. An entry keeps the
/// "(get)" style annotation it has there, which still reads true.
fn help_for(cmd: &str) -> String {
	let mut out = String::from("Usage:\n");
	let want = format!("  shcl {} ", cmd);
	let mut taking = false;
	for l in HELP.lines() {
		if l.starts_with("  shcl ") {
			taking = l.starts_with(&want);
		} else if taking && !l.starts_with("   ") {
			taking = false;
		}
		if taking {
			out.push_str(l);
			out.push('\n');
		}
	}
	// A paragraph of the full help that opens with the subcommand's own name is
	// that subcommand's - today that is set's write-ops block, which is the
	// half of set a user most needs in front of them. Its first line only: a
	// wrapped line inside one can start with any word.
	let lead = format!("{} ", cmd);
	if let Some(para) = HELP.split("\n\n").find(|p| p.starts_with(&lead)) {
		out.push('\n');
		for l in para.lines() {
			out.push_str(l);
			out.push('\n');
		}
	}
	let allowed = allowed_opts(cmd);
	if allowed.contains(&"--<type>") {
		out.push('\n');
		for l in HELP
			.lines()
			.skip_while(|l| !l.starts_with("Types ("))
			.take_while(|l| !l.is_empty())
		{
			out.push_str(l);
			out.push('\n');
		}
	}
	// The option entries, in the order the full help lists them. A head line is
	// `  --name`; the deeper-indented lines under it are its text, and the
	// first line at column zero ends the block.
	let mut opts = String::new();
	let mut in_block = false;
	let mut keep = false;
	for l in HELP.lines() {
		if !in_block {
			in_block = l.starts_with("Options (");
			continue;
		}
		if l.starts_with("  --") {
			let name = l[2..].split(['=', ' ']).next().unwrap_or("");
			keep = allowed.contains(&name);
		} else if !l.starts_with("   ") {
			break;
		}
		if keep {
			opts.push_str(l);
			opts.push('\n');
		}
	}
	if opts.is_empty() {
		out.push_str(&format!("\n{} takes no options.\n", cmd));
	} else {
		out.push_str("\nOptions (the subcommands each belongs to are in parentheses):\n");
		out.push_str(&opts);
	}
	out.push_str("\nSee 'shcl help' for the full text, and 'shcl explain CODE' for a code.\n");
	out
}

/// Every option must be meaningful for its subcommand; an option that would be
/// silently ignored (`set --write` before it existed, `--schema` on `get`) is a
/// usage error instead.
fn check_opts(cmd: &str, o: &Opts) -> Result<(), u8> {
	let allowed = allowed_opts(cmd);
	for s in &o.seen {
		if !allowed.contains(s) {
			if *s == "--<type>" {
				errln!("type options are not valid for {} (see --help)", cmd);
			} else if cmd == "init" && *s == "--strictness" {
				// Deliberate, not an oversight: the schema is a program artifact,
				// so it always loads at Standard - the same rule `check --schema`
				// follows for the schema half.
				errln!(
					"option --strictness not valid for init: a schema always loads at standard strictness, since it's a program artifact rather than user data (see --help)"
				);
			} else if cmd == "check"
				&& matches!(
					*s,
					"--layer"
						| "--set" | "--set-literal"
						| "--set-default" | "--set-literal-default"
						| "--remove"
				) {
				// The one refusal a user is likely to want anyway: check reports
				// line numbers, and a merged document has no single file to
				// number against. Naming the pipeline turns a dead end into a
				// one-liner.
				errln!(
					"option {} not valid for check: diagnostics cite line numbers, which a merged document has none of. Pipe instead: shcl fmt {} ... FILE | shcl check --schema=SCHEMA -",
					s,
					s
				);
			} else {
				errln!("option {} not valid for {} (see --help)", s, cmd);
			}
			return Err(1);
		}
	}
	// Options that ask for different answers used to resolve last-wins with
	// nothing said, so which answer you got depended on typing order. Two type
	// options are one case, one value option given two values the other.
	// Repeating an option with the same value competes with nothing and stays
	// allowed, and so do --layer and --set, which are ordered lists.
	if let Some((a, b)) = &o.clash {
		match o.clash_opt {
			Some(opt) => errln!(
				"{}={} cannot be combined with {}={} (see --help)",
				opt,
				a,
				opt,
				b
			),
			None => errln!("{} cannot be combined with {} (see --help)", a, b),
		}
		return Err(1);
	}
	// --unit and --decimal say how to read a bare number, which only the
	// duration and size reads have.
	if o.unit.is_some() && !matches!(o.kind, Kind::Duration | Kind::Size) {
		errln!("--unit needs --duration or --size (see --help)");
		return Err(1);
	}
	if o.decimal && o.kind != Kind::Size {
		errln!("--decimal needs --size (see --help)");
		return Err(1);
	}
	if let Some(u) = &o.unit {
		let known = match o.kind {
			Kind::Duration => DurationUnit::from_spelling(u).is_some(),
			_ => SizeUnit::from_spelling(u).is_some(),
		};
		if !known {
			errln!(
				"bad --unit value for --{}: {} (see --help)",
				o.kind.name(),
				u
			);
			return Err(1);
		}
	}
	// Writing back the merged document would fold the lower layers permanently
	// into the top file, which is the opposite of what layering is for. On 'set'
	// the --set values are edits to the document rather than a layer over it, so
	// persisting them is the whole point; everywhere else they stay ephemeral.
	if o.write && !o.layers.is_empty() {
		errln!("--write cannot be combined with --layer (see --help)");
		return Err(1);
	}
	if o.write && !o.sets.is_empty() && cmd != "set" {
		errln!(
			"--write cannot be combined with {} (see --help)",
			o.sets[0].opt()
		);
		return Err(1);
	}
	// --default says "substitute this" and --on-bad=error says "fail instead", so
	// the two together are a contradiction. Each used to overwrite the other's
	// mode, which made the answer depend on the order they were typed in.
	if o.default.is_some()
		&& let Some(mode) = o.on_bad_arg
		&& mode != OnBad::Default
	{
		errln!(
			"--default cannot be combined with --on-bad={} (see --help)",
			mode.name()
		);
		return Err(1);
	}
	// Without a --default there is nothing to substitute, and a bad read
	// printed an empty line at exit 0 (2026101407100004).
	if o.on_bad_arg == Some(OnBad::Default) && o.default.is_none() {
		errln!("--on-bad=default needs --default (see --help)");
		return Err(1);
	}
	// --lossy only overrides a refusal, and fmt refuses only in place, so there
	// it would read as protection the command never had. set and migrate ask
	// the gate on stdout too (2026100717500003).
	if o.lossy && !o.write && cmd == "fmt" {
		errln!("--lossy is only meaningful with --write (see --help)");
		return Err(1);
	}
	// On set, --no-banner shapes only the file a write creates, so without
	// --write it would be accepted and do nothing.
	if o.no_banner && cmd == "set" && !o.write {
		errln!("--no-banner is only meaningful with --write (see --help)");
		return Err(1);
	}
	if o.check && o.write {
		errln!("--check cannot be combined with --write (see --help)");
		return Err(1);
	}
	// --check asks whether FILE is canonical, and a merge or an edit is never
	// FILE, so it said "would rewrite" every time (2026101407100002).
	if o.check && !o.layers.is_empty() {
		errln!("--check cannot be combined with --layer (see --help)");
		return Err(1);
	}
	if o.check && !o.sets.is_empty() {
		errln!(
			"--check cannot be combined with {} (see --help)",
			o.sets[0].opt()
		);
		return Err(1);
	}
	// Both say what a line holds, and a JSON line already has the path.
	if o.paths && o.json {
		errln!("--paths cannot be combined with --json (see --help)");
		return Err(1);
	}
	// The ops script already has stdin, so a layer cannot read it too.
	if cmd == "set" && o.layers.iter().any(|l| l == "-") {
		errln!(
			"--layer=- is not valid for set: stdin already has the ops script or the document (see --help)"
		);
		return Err(1);
	}
	// Stdin reads once; a second '-' would silently get an empty document.
	let stdin_uses = o.layers.iter().filter(|l| *l == "-").count()
		+ usize::from(o.schema.as_deref() == Some("-"))
		+ usize::from(o.args.first().map(|f| f == "-").unwrap_or(false));
	if stdin_uses > 1 {
		errln!("'-' (stdin) can be named only once across FILE, --layer and --schema (see --help)");
		return Err(1);
	}
	Ok(())
}

/// Why a setter wrote nothing, from the status it gave. The library knows
/// which rule refused the write, so nothing here works it out again: a copy
/// of the rule in the CLI is how the two drift. The text is the same in all
/// four CLIs.
fn refusal(st: shcl::SetStatus, path: &str) -> &'static str {
	use shcl::SetStatus::*;
	match st {
		// Not a refusal; no caller asks.
		Ok => "written",
		BadPath => bad_path(path),
		ValueInPath => "a path with a value part cannot be written",
		Wildcard => "a wildcard path cannot be written",
		NoSuchIndex => "no instance at that index",
		TooDeep => "deeper than the nesting cap",
		Multiple => "the path matches multiple instances; name(0) picks one",
		UnderArray => "an array takes no lines under it",
		HasChildren => "a field with lines under it takes one plain value or none",
		NotFinite => "a float has to be finite",
		BadDateTime => "the datetime does not read back as the same one",
		BadRawInfo => {
			"the info string has no spelling that reads back: a '#' in it opens a comment, and a line break has no inline spelling"
		}
		BadRawBody => {
			"the block body has no spelling that reads back: a line ending in a carriage return is trimmed on the way back in, and a line spelling the closing fence would end the block early"
		}
		BadComment => "the comment text is not one line",
		NotOneValue => "the value text is not one value",
		NotUtf8 => "the text is not valid UTF-8",
		OutOfRange => "the int is outside the 64-bit range",
		NoReadBack => "the value has no spelling that reads back",
		RawBlock => "a raw block is there, and a default of another type would lose its body",
	}
}

/// The load's diagnostics, one line each, in the shape every command uses.
fn say_diagnostics(diags: &[Diagnostic]) {
	say_diagnostics_from("", diags);
}

/// The same, labeled with the file the diagnostics came from. Under `--layer`
/// several files are loaded and their line numbers share one space on the
/// screen, so two layers with a bad line 2 printed the same thing twice with
/// nothing to tell them apart.
fn say_diagnostics_from(file: &str, diags: &[Diagnostic]) {
	for d in diags {
		if file.is_empty() {
			errln!("{}", format_diagnostic(d));
		} else {
			errln!("{} {}", file, format_diagnostic(d));
		}
	}
}

/// Load `file` with `o`'s lower-priority `--layer` files underneath it and its
/// `--set` overrides on top - the layered-load fold. Every layer parses at the
/// requested strictness; a strict-load failure on any layer aborts like a
/// single-file strict failure (exit 6, nothing printed).
///
/// Prints every layer's diagnostics itself, lowest layer first, before the
/// `--set` overrides run: they belong to the load, and a refused edit used to
/// return before anything was said about them. A merge does not pass
/// diagnostics on, so the merged document only holds the lowest layer's -
/// reading them off it drops the diagnostics for FILE itself, which is the one
/// the caller named.
fn load_layered(o: &Opts, file: &str) -> Result<Document, u8> {
	load_layered_from(o, file, None, false).map(|(doc, _)| doc)
}

/// The same fold with FILE's text given rather than read, which is how `set`
/// creates a file or takes an empty document, and FILE's text handed back.
/// `set` kept its own copy of the fold, and twice a fix to this one missed it.
fn load_layered_from(
	o: &Opts,
	file: &str,
	base: Option<String>,
	keep: bool,
) -> Result<(Document, String), u8> {
	// Lowest -> highest file layer: the --layer files in order, then FILE.
	let mut texts: Vec<String> = Vec::with_capacity(o.layers.len() + 1);
	for lf in &o.layers {
		texts.push(read_input(lf).map_err(|e| {
			errln!("{}", e);
			EXIT_IO
		})?);
	}
	let base_text = match base {
		Some(t) => t,
		None => read_input(file).map_err(|e| {
			errln!("{}", e);
			EXIT_IO
		})?,
	};
	texts.push(base_text);
	// Lowest layer first, each labeled with its own file when there is more
	// than one: the line numbers share a space on the screen otherwise, and two
	// layers with a bad line 2 printed the same thing twice.
	let names: Vec<&str> = o
		.layers
		.iter()
		.map(String::as_str)
		.chain(std::iter::once(file))
		.collect();
	let label = |i: usize| if names.len() > 1 { names[i] } else { "" };
	// Only a document with no layers under it keeps its lines: a merge drops them.
	let mut doc = load_from(label(0), &texts[0], o.strictness, keep && texts.len() == 1)?;
	say_diagnostics_from(label(0), doc.diagnostics());
	for (i, t) in texts[1..].iter().enumerate() {
		let over = load_from(label(i + 1), t, o.strictness, false)?;
		say_diagnostics_from(label(i + 1), over.diagnostics());
		doc.merge(&over);
	}
	for s in &o.sets {
		let st = s.apply(&mut doc);
		if st != shcl::SetStatus::Ok {
			errln!(
				"{}: cannot write {}: {} (see --help)",
				s.opt(),
				s.path,
				refusal(st, &s.path)
			);
			return Err(1);
		}
	}
	let base_text = texts.pop().unwrap_or_default();
	Ok((doc, base_text))
}

/// The in-place half of `fmt`/`set`. Overwriting the source is the one place a
/// recovered load turns destructive, so the diagnostics go out even though the
/// command succeeded, and the save runs through the library's own gate rather
/// than a second copy of the rule - the CLI and a consumer program cannot then
/// disagree about which rewrites are safe.
fn write_back(doc: &mut Document, file: &str, o: &Opts, read: Option<&str>, keep: bool) -> u8 {
	// A newer format's lines would go back by these rules whatever the bytes
	// say, so this refusal comes first, as in the library's save.
	if doc.newer_format() {
		errln!(
			"{}: refusing to rewrite: the document has lines from a newer format than this reader's (see H006)",
			file
		);
		return 7;
	}
	if let Some(line) = read.and_then(|t| older_line(file, t)) {
		errln!(
			"{}: refusing to rewrite: line {} was written for an older format and reads differently in this one; shcl upgrade converts the file first",
			file,
			line
		);
		return 7;
	}
	// `read` is the bytes FILE held when the command read it, and None when
	// this write is creating FILE. A file removed since the read is written as
	// a new one, as the library's save and an editor write it (2026110914412379).
	let was = read;
	let read = read.filter(|_| !gone_since_read(file));
	if let Some(before) = read
		&& !unchanged_since_read(file, before)
	{
		return EXIT_IO;
	}
	// Nothing to write: what the save would publish is already on disk. A
	// rewrite would give the file a new inode and mtime for nothing, so an
	// idempotent `--set-default` in a provisioning script reported a change on
	// every run, watchers fired, other hard links broke, and a canonical file
	// in a read-only directory failed. The refusal comes first: a load that
	// dropped content refuses the write whatever the bytes say, unless the
	// lines were kept, which writes the dropped lines back as they were.
	let (text, kept) = if keep {
		match doc.to_text_keep_lines() {
			Ok(t) => t,
			Err(e) => {
				errln!("{}: {}", file, e);
				return 7;
			}
		}
	} else {
		(doc.to_canonical(), false)
	};
	if let Some(before) = read
		&& (o.lossy || kept || doc.lost_count() == 0)
		&& text == before
	{
		return 0;
	}
	// The text is already built, so the line-keeping save writes it rather
	// than building it again, with the same refusal save_file_keep_lines
	// makes (20260926 idea 3).
	// The check above is this write's changed check. The library's would
	// refuse every file, since the parse read none. With nothing at FILE that
	// is what's wanted: one that turns up by now was another save's, moved out
	// for a moment when this command looked (2026122118092602).
	let save = |doc: &mut Document, lossy| {
		let opts = SaveOptions {
			lossy,
			keep_lines: keep,
			force: read.is_some(),
			..SaveOptions::default()
		};
		doc.save_file_with(file, &opts).map(|_| ())
	};
	let r = match (o.lossy, keep) {
		(lossy, _) if read.is_none() => save(doc, lossy),
		(true, true) => write_file_atomic(file, &text).map_err(SaveError::Io),
		(true, false) => save(doc, true),
		(false, true) if !kept && doc.lost_count() > 0 => Err(SaveError::Refused {
			path: file.to_string(),
			lost: doc.lost_count(),
		}),
		(false, true) => write_file_atomic(file, &text).map_err(SaveError::Io),
		(false, false) => save(doc, false),
	};
	match r {
		Ok(()) => {
			// A created file is the one write with nothing to compare against
			// afterwards, and a typo in the name used to end at exit 0 with an
			// empty stderr and a new file nobody asked for.
			if read.is_none() {
				errln!("{}: created", file);
			}
			// A save meant to keep the lines rewrote the whole file, and that
			// is worth a line (20260926 idea 2).
			if keep && !kept {
				errln!(
					"{}: rewritten in the canonical form; the lines could not be kept as they were",
					file
				);
			}
			0
		}
		Err(SaveError::Refused { lost, .. }) => {
			// The rule stays in the library; only the wording is the CLI's,
			// because the override a user has here is a flag, not a function.
			errln!(
				"{}: refusing to rewrite: this write would delete {} line(s) or value(s) from the file (--lossy overrides)",
				file,
				lost
			);
			7
		}
		Err(SaveError::Changed { .. }) => {
			match was {
				Some(_) => errln!("{}: changed since it was read; nothing written", file),
				None => errln!("{}: {}", file, APPEARED),
			}
			EXIT_IO
		}
		Err(e) => {
			errln!("{}", e);
			EXIT_IO
		}
	}
}

/// What a create says about a FILE that wasn't there when it looked.
const APPEARED: &str = "file exists (it appeared while the edits were read)";

/// Nothing is at FILE, so `set --write` creates it. A look that fails any other
/// way isn't an answer, and a disk that failed for a moment got a new file
/// written over a good one (2026122118092602).
fn path_absent(file: &str) -> bool {
	use std::io::ErrorKind;
	matches!(std::fs::metadata(file), Err(e) if matches!(e.kind(), ErrorKind::NotFound | ErrorKind::NotADirectory))
}

/// FILE still holds the bytes the load read. `set` waits on stdin between the
/// load and the save, and an edit made in that wait was reverted at exit 0.
/// A gap is left between this read and the publish, the width of one save.
/// Something swapped in that isn't a regular file gets the save's own error
/// here, since the write after this may find nothing to do.
fn unchanged_since_read(file: &str, before: &str) -> bool {
	match read_regular(file) {
		Ok(Some(now)) if now == before.as_bytes() => true,
		Ok(None) => {
			// A folder gets the words a folder there from the start gets.
			if std::path::Path::new(file).is_dir() {
				errln!("{}: Is a directory", file);
			} else {
				errln!("{}: not a regular file", file);
			}
			false
		}
		_ => {
			errln!("{}: changed since it was read; nothing written", file);
			false
		}
	}
}

/// Nothing is at FILE now, so the save writes it as a new file.
fn gone_since_read(file: &str) -> bool {
	matches!(std::fs::metadata(file), Err(e) if e.kind() == std::io::ErrorKind::NotFound)
}

/// The bytes of the regular file at PATH, or Ok(None) when something else is
/// there, such as a FIFO swapped in, which the open doesn't wait on. The
/// library's copy is private.
fn read_regular(path: &str) -> std::io::Result<Option<Vec<u8>>> {
	use std::io::Read;
	if !std::fs::metadata(path)?.is_file() {
		return Ok(None);
	}
	let mut f = open_no_wait(path)?;
	if !f.metadata()?.is_file() {
		return Ok(None);
	}
	let mut bytes = Vec::new();
	f.read_to_end(&mut bytes)?;
	Ok(Some(bytes))
}

/// Opening a FIFO waits for a writer, and the path can turn into one between
/// the stat and the open. So on POSIX the open does not wait, and the flag
/// comes straight back off.
#[cfg(all(unix, not(miri)))]
fn open_no_wait(path: &str) -> std::io::Result<std::fs::File> {
	use std::os::fd::AsRawFd;
	use std::os::unix::fs::OpenOptionsExt;
	const F_GETFL: i32 = 3;
	const F_SETFL: i32 = 4;
	// Linux on mips and sparc has its own values; no release builds for either.
	#[cfg(any(target_os = "linux", target_os = "android"))]
	const O_NONBLOCK: i32 = 0o4000;
	#[cfg(not(any(target_os = "linux", target_os = "android")))]
	const O_NONBLOCK: i32 = 0x4;
	unsafe extern "C" {
		fn fcntl(fd: i32, cmd: i32, ...) -> i32;
	}
	let f = std::fs::OpenOptions::new()
		.read(true)
		.custom_flags(O_NONBLOCK)
		.open(path)?;
	let fd = f.as_raw_fd();
	// SAFETY: fd is open for as long as f lives, and these two commands take
	// an int or nothing, so the variadic call passes what fcntl reads.
	let flags = unsafe { fcntl(fd, F_GETFL) };
	// SAFETY: as above.
	if flags == -1 || unsafe { fcntl(fd, F_SETFL, flags & !O_NONBLOCK) } == -1 {
		return Err(std::io::Error::last_os_error());
	}
	Ok(f)
}
// Miri refuses O_NONBLOCK on an open, and its tests make no FIFO.
#[cfg(any(not(unix), miri))]
fn open_no_wait(path: &str) -> std::io::Result<std::fs::File> {
	std::fs::File::open(path)
}

/// A file or stream that could not be read or written. Its own code since a
/// script's remedy - fix the path, the permissions, the disk - has nothing to
/// do with the remedy for a usage error, which keeps 1.
const EXIT_IO: u8 = 8;

/// Something is at the path and it is not a disk file: a device name such as
/// CON, NUL or COM1. `std::fs::metadata` cannot see one - a device answers with
/// the same ARCHIVE bit an ordinary file does. The library has the same call
/// for its own save; this is a second copy because it is private there and the
/// CLI has to answer before it reads FILE, not after.
#[cfg(windows)]
fn not_a_disk_file(file: &str) -> bool {
	use std::os::windows::ffi::OsStrExt;
	#[link(name = "kernel32")]
	unsafe extern "system" {
		fn CreateFileW(
			name: *const u16,
			access: u32,
			share: u32,
			sa: *const u8,
			disp: u32,
			flags: u32,
			tmpl: isize,
		) -> isize;
		fn GetFileType(handle: isize) -> u32;
		fn CloseHandle(handle: isize) -> i32;
		fn GetFullPathNameW(name: *const u16, len: u32, buf: *mut u16, part: *mut *mut u16) -> u32;
	}
	const FILE_TYPE_DISK: u32 = 0x1;
	const FILE_READ_ATTRIBUTES: u32 = 0x80;
	const FILE_SHARE_ALL: u32 = 0x7;
	const OPEN_EXISTING: u32 = 3;
	const FILE_FLAG_BACKUP_SEMANTICS: u32 = 0x0200_0000;
	const MAX_PATH: usize = 260;
	let wide: Vec<u16> = std::ffi::OsStr::new(file)
		.encode_wide()
		.chain(std::iter::once(0))
		.collect();
	// SAFETY: as the library's copy. wide is NUL-terminated and outlives each
	// call, the handle is closed once, and full's real length is passed.
	unsafe {
		let handle = CreateFileW(
			wide.as_ptr(),
			FILE_READ_ATTRIBUTES,
			FILE_SHARE_ALL,
			std::ptr::null(),
			OPEN_EXISTING,
			FILE_FLAG_BACKUP_SEMANTICS,
			0,
		);
		if handle != -1 {
			let kind = GetFileType(handle);
			CloseHandle(handle);
			return kind != FILE_TYPE_DISK;
		}
		let mut full = [0u16; MAX_PATH];
		let n = GetFullPathNameW(
			wide.as_ptr(),
			MAX_PATH as u32,
			full.as_mut_ptr(),
			std::ptr::null_mut(),
		) as usize;
		// A drive after the prefix is a volume path to a file that is not
		// there yet, which a create has to be let through (20260926 item 8).
		let drive =
			full[4] < 128 && (full[4] as u8).is_ascii_alphabetic() && full[5] == u16::from(b':');
		n > 0
			&& n < MAX_PATH
			&& full[0] == u16::from(b'\\')
			&& full[1] == u16::from(b'\\')
			&& full[2] == u16::from(b'.')
			&& full[3] == u16::from(b'\\')
			&& !drive
	}
}

/// A `--write` FILE is a regular file or nothing yet. Asked before the read,
/// since reading a FIFO takes what was written to it and the save would then
/// refuse it anyway, and since a read of windows CON waits on the console
/// rather than returning. A directory is left to the read, which names it.
fn write_target_ok(file: &str) -> bool {
	#[cfg(windows)]
	if !std::path::Path::new(file).is_dir() && not_a_disk_file(file) {
		errln!("{}: not a regular file", file);
		return false;
	}
	match std::fs::metadata(file) {
		Ok(m) if !m.is_file() && !m.is_dir() => {
			errln!("{}: not a regular file", file);
			false
		}
		_ => true,
	}
}

/// No stream on the other end at all, as opposed to one that failed part way
/// through. POSIX says EBADF; windows has no single answer - a handle a shell
/// closed comes back as an invalid handle or an invalid function depending on
/// how it was closed, and the runtimes map those to their own codes.
fn stdin_unattached(e: &std::io::Error) -> bool {
	match e.raw_os_error() {
		Some(9) => cfg!(unix),
		Some(1) | Some(6) | Some(22) => cfg!(windows),
		_ => false,
	}
}

/// Stdin to its end, onto `got`. The standard library's own stdin takes an EBADF for the end, and on Windows a non-blocking pipe with nothing in it yet, and either one cut the text short at exit 0 (2026122118380600).
#[cfg(not(windows))]
fn drain_stdin(got: &mut Vec<u8>) -> std::io::Result<()> {
	use std::io::Read;
	use std::os::fd::AsFd;
	let fd = std::io::stdin().as_fd().try_clone_to_owned()?;
	std::fs::File::from(fd).read_to_end(got).map(|_| ())
}
#[cfg(windows)]
fn drain_stdin(got: &mut Vec<u8>) -> std::io::Result<()> {
	use std::ffi::c_void;
	use std::io::Read;
	use std::os::windows::io::AsRawHandle;
	unsafe extern "system" {
		fn GetConsoleMode(handle: *mut c_void, mode: *mut u32) -> i32;
		fn ReadFile(
			handle: *mut c_void,
			buf: *mut u8,
			len: u32,
			got: *mut u32,
			overlapped: *mut c_void,
		) -> i32;
	}
	const ERROR_BROKEN_PIPE: i32 = 109;
	const ERROR_NO_DATA: i32 = 232;
	let stdin = std::io::stdin();
	let handle = stdin.as_raw_handle();
	let mut mode = 0u32;
	// SAFETY: it only writes mode, and a handle that is no console, or none at all, fails the call.
	if unsafe { GetConsoleMode(handle, &mut mode) } != 0 {
		// A console gives UTF-16, which the standard library converts.
		return stdin.lock().read_to_end(got).map(|_| ());
	}
	let mut chunk = vec![0u8; 1 << 16];
	loop {
		let mut n = 0u32;
		// SAFETY: chunk is as long as the length given and outlives the call, which waits for the read since there is no overlapped.
		let ok = unsafe {
			ReadFile(
				handle,
				chunk.as_mut_ptr(),
				chunk.len() as u32,
				&mut n,
				std::ptr::null_mut(),
			)
		};
		if ok == 0 {
			let e = std::io::Error::last_os_error();
			return match e.raw_os_error() {
				Some(ERROR_BROKEN_PIPE) => Ok(()),
				// The system's text for it is "The pipe is being closed", which it isn't.
				Some(ERROR_NO_DATA) => Err(std::io::ErrorKind::WouldBlock.into()),
				_ => Err(e),
			};
		}
		if n == 0 {
			return Ok(());
		}
		got.extend_from_slice(&chunk[..n as usize]);
	}
}

fn read_stdin() -> Result<String, String> {
	let mut got = Vec::new();
	if let Err(e) = drain_stdin(&mut got) {
		// A stdin that is not attached at all reads as empty. POSIX gives EOF
		// for that; windows answers "invalid handle". One that gave some bytes
		// was attached, so its error is a failed read.
		if !got.is_empty() || !stdin_unattached(&e) {
			return Err(format!("stdin: {}", e));
		}
	}
	String::from_utf8(got).map_err(|_| "stdin: stream did not contain valid UTF-8".to_string())
}

fn read_input(file: &str) -> Result<String, String> {
	if file == "-" {
		read_stdin()
	} else {
		// The message for reading a directory is the platform's, and windows
		// puts it four different ways depending on the binding, so all four
		// print this one instead.
		if std::fs::metadata(file).map(|m| m.is_dir()).unwrap_or(false) {
			return Err(format!("{}: Is a directory", file));
		}
		std::fs::read_to_string(file).map_err(|e| format!("{}: {}", file, e))
	}
}

/// The line a save of FILE, which held `text`, would put this format's stamp over unconverted, as the library's save refuses it. None for stdin, which no format is found for by a date (2026120215010501).
fn older_line(file: &str, text: &str) -> Option<usize> {
	if file == "-" {
		return None;
	}
	unconverted_line(text, file_mtime(file))
}

/// FILE's mtime in Unix seconds, as the library's upgrade_file reads it. None
/// for stdin, and when it can't be read or is before 1970.
fn file_mtime(file: &str) -> Option<i64> {
	if file == "-" {
		return None;
	}
	let t = std::fs::metadata(file).ok()?.modified().ok()?;
	i64::try_from(t.duration_since(std::time::UNIX_EPOCH).ok()?.as_secs()).ok()
}

/// A load, labeled with the file the text came from, so a strict failure in
/// one layer of a fold says which layer.
fn load_from(file: &str, text: &str, strictness: Strictness, keep: bool) -> Result<Document, u8> {
	let loaded = if keep {
		Document::parse_keep_lines(text, strictness)
	} else {
		Document::parse_with(text, strictness)
	};
	match loaded {
		Ok(d) => Ok(d),
		Err(e) => {
			say_diagnostics_from(file, &e.diagnostics);
			let errors = e
				.diagnostics
				.iter()
				.filter(|d| d.severity == Severity::Error)
				.count();
			errln!("strict load failed: {} error diagnostic(s)", errors);
			Err(6)
		}
	}
}

/// One value read, formatted for the shell: scalars print as one line, arrays
/// one element per line.
fn do_get(o: &Opts) -> u8 {
	let [file, path] = o.args.as_slice() else {
		errln!("usage: shcl get [type] [options] FILE PATH (see --help)");
		return 1;
	};
	if refuse_read_path(path) {
		return 1;
	}
	let doc = match load_layered(o, file) {
		Ok(d) => d,
		Err(code) => return code,
	};
	say_index_hints(&doc, path);
	let (lines, status, slots): (Vec<String>, Status, Vec<Status>) = if o.array {
		match o.kind {
			Kind::Int => {
				let r = doc.read_int_array(path);
				(
					r.value.iter().map(|v| v.to_string()).collect(),
					r.status,
					r.slots,
				)
			}
			Kind::Float => {
				let r = doc.read_float_array(path);
				(
					r.value.iter().map(|v| format_float(*v)).collect(),
					r.status,
					r.slots,
				)
			}
			Kind::Bool => {
				let r = doc.read_bool_array(path);
				(
					r.value.iter().map(|v| v.to_string()).collect(),
					r.status,
					r.slots,
				)
			}
			Kind::Datetime => {
				let r = doc.read_datetime_array(path);
				(
					r.value.iter().map(|v| v.to_string()).collect(),
					r.status,
					r.slots,
				)
			}
			Kind::Raw | Kind::RawInfo | Kind::Duration | Kind::Size => {
				errln!("--{} has no --array form (see --help)", o.kind.name());
				return 1;
			}
			Kind::String => {
				let r = doc.read_string_array(path);
				(r.value, r.status, r.slots)
			}
		}
	} else {
		match o.kind {
			Kind::Int => {
				let r = doc.read_int(path);
				(vec![r.value.to_string()], r.status, Vec::new())
			}
			Kind::Float => {
				let r = doc.read_float(path);
				(vec![format_float(r.value)], r.status, Vec::new())
			}
			Kind::Bool => {
				let r = doc.read_bool(path);
				(vec![r.value.to_string()], r.status, Vec::new())
			}
			Kind::Datetime => {
				let r = doc.read_datetime(path);
				(vec![r.value.to_string()], r.status, Vec::new())
			}
			Kind::Raw => {
				let r = doc.read_raw(path);
				(vec![r.value], r.status, Vec::new())
			}
			Kind::RawInfo => {
				let r = doc.read_raw_info(path);
				(vec![r.value], r.status, Vec::new())
			}
			Kind::Duration => {
				let unit = o.unit.as_deref().and_then(DurationUnit::from_spelling);
				let r = doc.read_duration(path, unit);
				(vec![r.value.as_millis().to_string()], r.status, Vec::new())
			}
			Kind::Size => {
				let unit = o.unit.as_deref().and_then(SizeUnit::from_spelling);
				let r = doc.read_size(path, unit, o.decimal);
				(vec![r.value.to_string()], r.status, Vec::new())
			}
			Kind::String => {
				let r = doc.read_string(path);
				(vec![r.value], r.status, Vec::new())
			}
		}
	};
	// Per-line slot status: falls back to the aggregate for scalar reads.
	let slot_at = |i: usize| slots.get(i).copied().unwrap_or(status);
	// The field each line came from, for --json: one per slot on a wildcard
	// read, else the one field the read reached, else none.
	let fields = if o.json {
		doc.read_fields(path).value
	} else {
		Vec::new()
	};
	let json_at = |i: usize, value: &str, count: usize, st: Status| {
		let f = if fields.len() == count {
			fields.get(i)
		} else if fields.len() == 1 {
			fields.first()
		} else {
			None
		};
		let none = shcl::Field::default();
		let f = f.unwrap_or(&none);
		json_line(&f.path, None, value, f.line, o.slots.then_some(st))
	};
	// An array or a slot listing is one line per element, so a value holding a
	// line break takes its escaped spelling there. A plain scalar read prints
	// the value as it is, since the whole output is that one value.
	let emit = |lines: &[String]| {
		for (i, l) in lines.iter().enumerate() {
			if o.json {
				outln!("{}", json_at(i, l, lines.len(), slot_at(i)));
			} else if o.slots {
				outln!("{:?}\t{}", slot_at(i), one_line(l));
			} else if o.array {
				outln!("{}", one_line(l));
			} else {
				outln!("{}", l);
			}
		}
	};
	// Why the read failed is worth saying even when the exit code already
	// shows it: at the default mode the user otherwise gets no output, a
	// nonzero code, and nothing to go on. Stdout is untouched - this only ever
	// goes to stderr. Two silences are deliberate: `default` mode, because a
	// caller who supplied a fallback has already said the miss is expected, and
	// Empty outside `error` mode, because an empty value is a legitimate answer
	// here rather than a failure - the same reason `ok()` counts it as fine.
	let say = status != Status::Good
		&& o.on_bad != OnBad::Default
		&& (status != Status::Empty || o.on_bad == OnBad::Error);
	if say {
		let type_name = if o.array {
			format!("{} array", o.kind.name())
		} else {
			o.kind.name().to_string()
		};
		let reason = match status {
			// The text the typed read parsed: quotes off and escapes read, so
			// a quoted value is not quoted twice.
			Status::BadType => match doc.read_string(path) {
				r if r.raw.is_some() => match leading_zero_fix(&r.value) {
					Some(fix) if o.kind == Kind::Int && !o.array => {
						format!(
							"value {} has a leading zero, so write {}",
							quoted(&r.value),
							fix
						)
					}
					_ => format!("value {} is not a valid {}", quoted(&r.value), type_name),
				},
				_ => format!("value is not a valid {}", type_name),
			},
			Status::NotFound => "no value at that path".to_string(),
			Status::Empty => "the value is empty".to_string(),
			Status::Multiple => "the path matches multiple instances".to_string(),
			// Refused before the load, so only a library read meets it.
			Status::BadPath => "not a usable path".to_string(),
			Status::Good => String::new(), // handled above; keep the match total
		};
		errln!(
			"cannot read {} as {}: {} (in {})",
			path,
			type_name,
			reason,
			file
		);
	}
	match (status, o.on_bad) {
		(Status::Good, _) => {
			emit(&lines);
			status_code(status)
		}
		// Under flag, an empty value and a --slots listing print what --default=
		// would, with the status's exit code, so no type's zero gets out. An
		// array read with no slots, empty or missing, prints no element, as
		// before: one line there would read as one empty element.
		(s, b)
			if b == OnBad::Default
				|| (b == OnBad::Flag
					&& (s == Status::Empty || o.slots)
					&& !(o.array && slots.is_empty())) =>
		{
			if !slots.is_empty() {
				// Array read: the default substitutes per bad slot; alignment holds.
				let dv = o.default.clone().unwrap_or_default();
				let subbed: Vec<String> = lines
					.iter()
					.enumerate()
					.map(|(i, l)| {
						if slot_at(i) == Status::Good {
							l.clone()
						} else {
							dv.clone()
						}
					})
					.collect();
				emit(&subbed);
			} else {
				let dv = o.default.clone().unwrap_or_default();
				if o.json {
					outln!("{}", json_at(0, &dv, lines.len(), status));
				} else if o.slots {
					outln!("{:?}\t{}", status, one_line(&dv));
				} else if o.array {
					outln!("{}", one_line(&dv));
				} else {
					outln!("{}", dv);
				}
			}
			if o.on_bad == OnBad::Default {
				0
			} else {
				status_code(status)
			}
		}
		// The message already went to stderr above; error mode differs only in
		// printing nothing on stdout. Flag prints nothing either, so a script
		// that skips the exit code gets no zero to carry on with.
		_ => status_code(status),
	}
}

/// What to write instead of an int with a leading zero, such as `0o644 for
/// octal or 644 for decimal` for `0644`, or None when `v` has none. A read
/// refuses one outside Loose (`parse_int_text` in the library).
fn leading_zero_fix(v: &str) -> Option<String> {
	let (sign, body) = match v.strip_prefix('-') {
		Some(r) => ("-", r),
		None => ("", v.strip_prefix('+').unwrap_or(v)),
	};
	if body.len() < 2 || !body.starts_with('0') || !body.bytes().all(|b| b.is_ascii_digit()) {
		return None;
	}
	let digits = match body.trim_start_matches('0') {
		"" => "0",
		d => d,
	};
	Some(if digits != "0" && digits.bytes().all(|b| b < b'8') {
		format!("{sign}0o{digits} for octal or {sign}{digits} for decimal")
	} else {
		format!("{sign}{digits}")
	})
}

/// How many characters of a value a message shows (`DIAG_TEXT_MAX` in the
/// library).
const QUOTED_MAX: usize = 200;

/// A value's text, quoted for a message, the way the library shows a value:
/// one line whatever it holds, with each character the way `fmt` writes it in
/// quotes (see `push_shown`). Past QUOTED_MAX characters the middle is cut,
/// and the length goes after the closing quote.
fn quoted(s: &str) -> String {
	let total = s.chars().count();
	let mut out = String::with_capacity(s.len().min(QUOTED_MAX * 4) + 18);
	out.push('"');
	if total <= QUOTED_MAX {
		push_shown(&mut out, s);
	} else {
		let half = QUOTED_MAX / 2;
		let head = s.char_indices().nth(half).map_or(s.len(), |(i, _)| i);
		let tail = s
			.char_indices()
			.nth(total - half)
			.map_or(s.len(), |(i, _)| i);
		push_shown(&mut out, &format!("{}...{}", &s[..head], &s[tail..]));
	}
	out.push('"');
	if total > QUOTED_MAX {
		let _ = write!(out, " ({} chars)", total);
	}
	out
}

/// `s` the way `fmt` writes it in quotes, less the quotes, with a `"` as
/// itself and a real escape mark as itself with its code after it, as the
/// library's messages show one. The writer's own `quote_segment` does the
/// escaping, so a message can't drift from `fmt`; those two are its first
/// names on the escape list.
fn push_shown(out: &mut String, s: &str) {
	let written = shcl::quote_segment(s);
	let mut rest = match written.as_bytes().first() {
		Some(b'"' | b'\'') => &written[1..written.len() - 1],
		_ => written.as_str(),
	};
	while let Some(at) = rest.find('\u{25C9}') {
		out.push_str(&rest[..at]);
		let after = &rest[at + '\u{25C9}'.len_utf8()..];
		// The writer closes every escape it opens.
		let close = after.find('\u{25C9}').unwrap_or(after.len());
		match &after[..close] {
			"DOUBLE_QUOTE" => out.push('"'),
			"ESCAPE_CHAR" => out.push_str("\u{25C9} (U+25C9)"),
			name => {
				let _ = write!(out, "\u{25C9}{}\u{25C9}", name);
			}
		}
		rest = after.get(close + '\u{25C9}'.len_utf8()..).unwrap_or("");
	}
	out.push_str(rest);
}

fn do_fmt(o: &Opts) -> u8 {
	let [file] = o.args.as_slice() else {
		errln!("usage: shcl fmt [--write|-w] [options] FILE (see --help)");
		return 1;
	};
	if o.write && file == "-" {
		errln!("fmt --write cannot rewrite stdin; drop --write to print, or pass a FILE");
		return 1;
	}
	if o.write && !write_target_ok(file) {
		return EXIT_IO;
	}
	let (mut doc, read) = match load_layered_from(o, file, None, false) {
		Ok(loaded) => loaded,
		Err(code) => return code,
	};
	// `--check` is `migrate --check`'s sibling, and the spelling every other
	// formatter has: print nothing, and say by the exit code whether a rewrite
	// would change the file. It was `shcl fmt f | cmp -s - f` before.
	if o.check {
		// The save gate `--write` goes through is asked first, so 6 never
		// promises a rewrite the same command would refuse to make.
		if doc.newer_format() {
			errln!(
				"{}: fmt --write would refuse: the document has lines from a newer format than this reader's (see H006)",
				file
			);
			return 7;
		}
		if let Some(line) = older_line(file, &read) {
			errln!(
				"{}: fmt --write would refuse: line {} was written for an older format and reads differently in this one; shcl upgrade converts the file first",
				file,
				line
			);
			return 7;
		}
		if !o.lossy && doc.lost_count() != 0 {
			errln!(
				"{}: fmt --write would refuse: it would delete {} line(s) or value(s) from the file (--lossy overrides)",
				file,
				doc.lost_count()
			);
			return 7;
		}
		if doc.to_canonical() == read {
			return 0;
		}
		errln!("{}: not canonical; fmt --write would rewrite it", file);
		return 6;
	}
	if o.write {
		return write_back(&mut doc, file, o, Some(&read), false);
	}
	out!("{}", doc.to_canonical());
	0
}

/// The numbers of the lines migrate writes differently, counted from 1. The
/// rewrite goes line for line and only appends, so line N of the input is line
/// N of the output. It never touches a line's carriage returns, but the stamp
/// ends an unterminated last line the way most lines end, which can put a CR
/// after it, so those are left out of the compare.
fn rewritten_lines(before: &str, after: &str) -> Vec<usize> {
	if before.is_empty() {
		return Vec::new();
	}
	let before = before.strip_suffix('\n').unwrap_or(before);
	before
		.split('\n')
		.zip(after.split('\n'))
		.enumerate()
		.filter(|(_, (a, b))| a.trim_end_matches('\r') != b.trim_end_matches('\r'))
		.map(|(i, _)| i + 1)
		.collect()
}

/// The `ambiguous` count, `cut` of it comma lists 2.x split inside a pair,
/// which --from doesn't rewrite either (2026111016205702). Each kind says its
/// own way out (2026112516450897).
fn say_ambiguous(file: &str, count: usize, cut: usize, outcome: &str) {
	let cut = cut.min(count);
	if count > cut {
		errln!(
			"{}: {} value(s) read one way under 2.x and another under these rules, and the file doesn't say which it was written for; {} (--from=FORMAT rewrites them)",
			file,
			count - cut,
			outcome
		);
	}
	if cut != 0 {
		errln!(
			"{}: {} value(s) have a comma inside a backtick, paren, bracket or brace pair, which 2.x split there and nobody means; {} (quote them or split them by hand, then run again)",
			file,
			cut,
			outcome
		);
	}
}

/// The `from` that counts a file's cut pairs, since told the file is 2.x,
/// `ambiguous` counts nothing else. The run is in memory and writes nothing.
const CUT_PAIR_PROBE: Option<&str> = Some("2.0");

/// A 2.x file rewritten for the current rules. The rewrite is text to text;
/// the load after it is for the diagnostics and the save gate, the same gate
/// `fmt --write` goes through.
fn do_migrate(o: &Opts) -> u8 {
	let [file] = o.args.as_slice() else {
		errln!("usage: shcl migrate [options] FILE (see --help)");
		return 1;
	};
	if o.write && file == "-" {
		errln!("migrate --write cannot rewrite stdin; drop --write to print, or pass a FILE");
		return 1;
	}
	if o.write && !write_target_ok(file) {
		return EXIT_IO;
	}
	let text = match read_input(file) {
		Ok(t) => t,
		Err(e) => {
			errln!("{}", e);
			return EXIT_IO;
		}
	};
	let m = migrate(&text, o.from.as_deref());
	let doc = match load_from("", &m.text, o.strictness, false) {
		Ok(d) => d,
		Err(code) => return code,
	};
	say_diagnostics_from("", doc.diagnostics());
	// The file says it was written for these rules, so there is nothing to do
	// and nothing to write. Saying so beats printing the input back silently.
	if m.current {
		// Without --from, only the file's own stamp makes it current. With it,
		// a format whose steps rewrite nothing does too, stamp or not.
		match o.from.as_deref() {
			Some(f) if !migrate(&text, None).current => errln!(
				"{}: nothing to migrate: --from={} reads the same as the current format",
				file,
				f
			),
			_ => errln!(
				"{}: nothing to migrate: the file already names its format",
				file
			),
		}
		if !o.write && !o.check {
			out!("{}", m.text);
		}
		return 0;
	}
	let mut rc = 0;
	if m.ambiguous != 0 {
		// With --from, the only ones left are commas inside a pair.
		let cut = if o.from.is_some() {
			m.ambiguous
		} else {
			migrate(&text, CUT_PAIR_PROBE).ambiguous
		};
		say_ambiguous(file, m.ambiguous, cut, "left as written");
		rc = 7;
	}
	if m.lost != 0 {
		errln!(
			"{}: {} line(s) bound a value under 2.x that nothing binds now: bracket text after the colon, a selector with a comma, a comma list with lines under it, or a quoted name with a backslash escape (--lossy overrides)",
			file,
			m.lost
		);
		if !o.lossy {
			rc = 7;
		}
	}
	// With nothing ambiguous, the stamp is left off only when a raw block runs
	// to the end of the file, where the line would be the block's content.
	// Unstamped, the next run could not tell the file was migrated.
	if m.ambiguous == 0 && format_version(&m.text).is_none_or(|v| v < FORMAT_MAJOR) {
		errln!(
			"{}: a raw block never closes, so there is nowhere to put the Format line; close it and run migrate again",
			file
		);
		rc = 7;
	}
	let rewritten = rewritten_lines(&text, &m.text);
	// A save keeps a line at an indent no level matches, but 2.x placed some
	// such lines by a looser rule and read them, so a migration that leaves
	// one has not brought the file across. With nothing lost, every one of
	// them is kept.
	let misplaced = doc
		.diagnostics()
		.iter()
		.filter(|d| d.code == "E012" || d.code == "E018")
		.count();
	if o.check {
		for n in &rewritten {
			errln!("{}:{}: migrate would rewrite this line", file, n);
		}
		// Same as `fmt --check`: the save gate `--write` goes through is asked
		// before 6, so 6 never promises a rewrite that would be refused.
		if rc == 0 {
			rc = migrate_would_refuse(file, &doc, misplaced, o);
		}
		if rc == 0 && !rewritten.is_empty() {
			rc = 6;
		}
		return rc;
	}
	if o.write {
		if rc != 0 {
			errln!("{}: refusing to rewrite; nothing changed", file);
			return rc;
		}
		if doc.lost_count() != 0 && !o.lossy {
			errln!(
				"{}: refusing to rewrite: the migrated text drops {} line(s) or value(s) on load (--lossy overrides)",
				file,
				doc.lost_count()
			);
			return 7;
		}
		if misplaced != 0 && !o.lossy {
			errln!(
				"{}: refusing to rewrite: the migrated text leaves {} line(s) unread at an indent no open level matches (--lossy overrides)",
				file,
				misplaced
			);
			return 7;
		}
		if !unchanged_since_read(file, &text) {
			return EXIT_IO;
		}
		// Only a rewrite leaves a 2.x original to keep. A file that just
		// gains the Format line reads the same either way, and may be a 3.0
		// file with no stamp.
		let old = if rewritten.is_empty() {
			None
		} else {
			match write_backup(file, &text, format_version(&text).unwrap_or(2)) {
				Ok(old) => Some(old),
				Err(e) => {
					errln!("{}", e);
					return EXIT_IO;
				}
			}
		};
		return match write_file_atomic(file, &m.text) {
			Ok(()) => {
				match &old {
					Some(old) => errln!(
						"{}: migrated, {} line(s) rewritten; the original is {}",
						file,
						rewritten.len(),
						old
					),
					None => errln!("{}: migrated, {} line(s) rewritten", file, rewritten.len()),
				}
				0
			}
			Err(e) => {
				errln!("{}", e);
				// With the original still in place the copy would only stand
				// in the way of the next run. A replace that fails part way on
				// windows can leave nothing at FILE, and then the copy is all
				// there is.
				if let Some(old) = &old {
					if matches!(read_regular(file), Ok(Some(now)) if now == text.as_bytes()) {
						let _ = std::fs::remove_file(old);
					} else {
						errln!("{}: the original is {}", file, old);
					}
				}
				EXIT_IO
			}
		};
	}
	// The text itself keeps every line, so it prints whatever the gate says,
	// but the exit is the one --write would give, as for the refusals above
	// (2026100717500003).
	if rc == 0 {
		rc = migrate_would_refuse(file, &doc, misplaced, o);
	}
	out!("{}", m.text);
	rc
}

/// The save gate `migrate --write` goes through, asked without writing: 7 with
/// the reason on stderr when the write would refuse, else 0.
fn migrate_would_refuse(file: &str, doc: &Document, misplaced: usize, o: &Opts) -> u8 {
	if o.lossy {
		return 0;
	}
	if doc.lost_count() != 0 {
		errln!(
			"{}: migrate --write would refuse: the migrated text drops {} line(s) or value(s) on load (--lossy overrides)",
			file,
			doc.lost_count()
		);
		return 7;
	}
	if misplaced != 0 {
		errln!(
			"{}: migrate --write would refuse: the migrated text leaves {} line(s) unread at an indent no open level matches (--lossy overrides)",
			file,
			misplaced
		);
		return 7;
	}
	0
}

/// The cut pairs among an upgrade's `ambiguous` count.
fn cut_pairs(o: &Opts, text: &str, mtime: Option<i64>, count: usize) -> usize {
	// With --from, the only ones left are commas inside a pair.
	if o.from.is_some() {
		count
	} else {
		upgrade_dated(text, mtime, CUT_PAIR_PROBE, false).ambiguous
	}
}

/// A file this shcl cannot load clean, backed up and written fresh: the
/// library's `upgrade_file` with --write, and its text half without, which
/// prints the fresh text and touches nothing.
fn do_upgrade(o: &Opts) -> u8 {
	let [file] = o.args.as_slice() else {
		errln!("usage: shcl upgrade [options] FILE (see --help)");
		return 1;
	};
	if o.write && file == "-" {
		errln!("upgrade --write cannot rewrite stdin; drop --write to print, or pass a FILE");
		return 1;
	}
	if o.write && !write_target_ok(file) {
		return EXIT_IO;
	}
	// Read here with --write too, so a file that can't be read says why the
	// same way either way, and a refusal or a failed save still has the
	// load's diagnostics to print (2026101514324706).
	let text = match read_input(file) {
		Ok(t) => t,
		Err(e) => {
			errln!("{}", e);
			return EXIT_IO;
		}
	};
	// The mtime upgrade_file reads, so the text half finds the same format.
	let mtime = file_mtime(file);
	let up = if o.write {
		match upgrade_file(file, o.from.as_deref(), true) {
			Ok(up) => up,
			Err(e) => {
				say_diagnostics_from(
					"",
					&upgrade_dated(&text, mtime, o.from.as_deref(), true).diagnostics,
				);
				return match e {
					UpgradeError::Ambiguous { count, .. } => {
						say_ambiguous(
							file,
							count,
							cut_pairs(o, &text, mtime, count),
							"nothing written",
						);
						7
					}
					UpgradeError::ErrorsLeft { .. } => {
						errln!("{}", e);
						7
					}
					_ => {
						errln!("{}", e);
						EXIT_IO
					}
				};
			}
		}
	} else {
		upgrade_dated(&text, mtime, o.from.as_deref(), true)
	};
	if up.current {
		// `diagnostics` is empty when current, but the file is still loaded,
		// and every loading subcommand says what its load found
		// (2026101419280005).
		say_diagnostics(Document::parse(&up.text).diagnostics());
		errln!("{}: nothing to upgrade, left as is", file);
		if !o.write {
			out!("{}", up.text);
		}
		return 0;
	}
	say_diagnostics_from("", &up.diagnostics);
	if up.ambiguous != 0 {
		say_ambiguous(
			file,
			up.ambiguous,
			cut_pairs(o, &text, mtime, up.ambiguous),
			"nothing written",
		);
		return 7;
	}
	if !up.errors_left.is_empty() {
		errln!(
			"{}",
			UpgradeError::ErrorsLeft {
				path: file.clone(),
				lines: up.errors_left
			}
		);
		return 7;
	}
	if up.lost != 0 {
		errln!(
			"{}: {} line(s) or value(s) aren't in the fresh file{}",
			file,
			up.lost,
			if o.write { "; the backup has them" } else { "" }
		);
	}
	if o.write {
		errln!("{}: upgraded; the original is {}", file, up.backup);
	} else {
		out!("{}", up.text);
	}
	0
}

/// `CODE  severity  summary` - the one line both explain forms lead with.
fn code_line(head: &str) -> String {
	let mut f = head.split('|');
	let code = f.next().unwrap_or("");
	let sev = f.next().unwrap_or("");
	let summary = f.next().unwrap_or("");
	format!("{}  {:<10}  {}", code, sev, summary)
}

/// The head lines of the code table, in table order.
fn code_heads() -> impl Iterator<Item = &'static str> {
	CODES.lines().filter(|l| !l.starts_with(' '))
}

/// The explain entry for a retired code, or None when the code was never one.
fn retired_entry(code: &str) -> Option<String> {
	let line = RETIRED
		.lines()
		.find(|l| l.split('|').next() == Some(code))?;
	let mut f = line.split('|').skip(1);
	let sev = f.next().unwrap_or("");
	let by = f.next().unwrap_or("");
	Some(if by.is_empty() {
		format!(
			"{}\n  Loads no longer report {}, and no other code took its rule.\n",
			code_line(&format!("{}|retired|{}, with no replacement", code, sev)),
			code
		)
	} else {
		format!(
			"{}\n  Loads no longer report {}. 'shcl explain {}' has the rule now.\n",
			code_line(&format!("{}|retired|{}, replaced by {}", code, sev, by)),
			code,
			by
		)
	})
}

fn do_explain(o: &Opts) -> u8 {
	let code = match o.args.as_slice() {
		[] => {
			let mut body = String::from("Diagnostic codes:\n\n");
			for h in code_heads() {
				body.push_str(&code_line(h));
				body.push('\n');
			}
			body.push_str("\n'shcl explain CODE' has the rule behind one of them.\n");
			out!("\n{}\n", body);
			return 0;
		}
		[c] => c.to_ascii_uppercase(),
		_ => {
			errln!("usage: shcl explain [CODE] (see --help)");
			return 1;
		}
	};
	// The entry runs from its head line to the next one. Built up first, since
	// a code the table does not have prints nothing at all.
	let mut body = String::new();
	let mut found = false;
	for l in CODES.lines() {
		if !l.starts_with(' ') {
			if found {
				break;
			}
			found = l.split('|').next() == Some(code.as_str());
			if found {
				body.push_str(&code_line(l));
				body.push('\n');
			}
			continue;
		}
		if found {
			body.push_str(l);
			body.push('\n');
		}
	}
	if !found {
		if let Some(entry) = retired_entry(&code) {
			out!("\n{}\n", entry);
			return 0;
		}
		let names: Vec<&str> = code_heads()
			.map(|h| h.split('|').next().unwrap_or(""))
			.collect();
		errln!(
			"unknown diagnostic code: {}{} (shcl explain lists them all)",
			code,
			suggest(&names, &code)
		);
		return 1;
	}
	out!("\n{}\n", body);
	0
}

/// Every line's spans, one line of output per input line: the indent
/// length, then each token as `kind=start-end` with a mark for how it was
/// quoted (`'`, `"`, a backtick, or `?` for a quote that never closed),
/// offsets counted from the first character after the indent. A blank line
/// and a comment line say so; every other line is tokenized on its own, raw
/// bodies included, since this is the lexical view and not the parse.
fn do_tokens(o: &Opts) -> u8 {
	let [file] = o.args.as_slice() else {
		errln!("usage: shcl tokens FILE (see --help)");
		return 1;
	};
	let text = match read_input(file) {
		Ok(t) => t,
		Err(e) => {
			errln!("{}", e);
			return EXIT_IO;
		}
	};
	let text = text.strip_prefix('\u{feff}').unwrap_or(&text);
	let mut lines: Vec<&str> = text.split('\n').map(|l| l.trim_end_matches('\r')).collect();
	if text.ends_with('\n') {
		lines.pop();
	}
	let mut tok = Tokens::default();
	let mut out = String::new();
	for (i, line) in lines.iter().enumerate() {
		let ilen = line
			.bytes()
			.take_while(|&b| b == b' ' || b == b'\t')
			.count();
		let rest = &line[ilen..];
		let rest = rest.trim_end_matches([' ', '\t', '\r']);
		let _ = write!(out, "{}:{}", i + 1, ilen);
		if rest.is_empty() {
			out.push_str(" blank\n");
			continue;
		}
		// The parser takes a leading carriage return off with the indent's blanks.
		let body = rest.trim_start_matches([' ', '\t', '\r']);
		let lead = rest.len() - body.len();
		if body.starts_with('#') {
			out.push_str(" comment\n");
			continue;
		}
		let mark = |p: &Piece| match p.quote {
			Quote::None => "",
			Quote::Single => "'",
			Quote::Double => "\"",
			Quote::Backtick => "`",
			Quote::Open => "?",
		};
		// A list item and a fence line are value halves on their own. A `-` is
		// an item when a blank or the end follows it (20260923 item 12).
		let item = body
			.strip_prefix('-')
			.is_some_and(|a| a.is_empty() || a.starts_with([' ', '\t', '\r']));
		let fence = body.starts_with("```") || body.starts_with("~~~");
		if item || fence {
			shcl::tokenize_value(rest, lead + usize::from(item), Rules::Current, &mut tok);
			out.push_str(if item { " item" } else { " fence" });
			let _ = write!(out, " value={}-{}", tok.value.0, tok.value.1);
			push_array(&mut out, &tok);
			for p in &tok.elements {
				let _ = write!(out, " elem={}-{}{}", p.start, p.end, mark(p));
			}
			if let Some(at) = tok.comment {
				let _ = write!(out, " comment={}", at);
			}
			out.push('\n');
			continue;
		}
		tokenize(rest, b':', false, Rules::Current, &mut tok);
		for seg in &tok.segments {
			let kind = if seg.star { "star" } else { "name" };
			let name = &seg.name;
			let _ = write!(out, " {}={}-{}{}", kind, name.start, name.end, mark(name));
			if let Some(sel) = &seg.selector {
				let _ = write!(out, " sel={}-{}{}", sel.start, sel.end, mark(sel));
			}
		}
		if let Some(at) = tok.sep {
			let _ = write!(out, " sep={} value={}-{}", at, tok.value.0, tok.value.1);
			push_array(&mut out, &tok);
			for p in &tok.elements {
				let _ = write!(out, " elem={}-{}{}", p.start, p.end, mark(p));
			}
		}
		if let Some(at) = tok.comment {
			let _ = write!(out, " comment={}", at);
		}
		if let Some((at, why)) = tok.fault {
			let _ = write!(out, " fault={}:{}", at, why);
		}
		out.push('\n');
	}
	out!("{}", out);
	0
}

/// A bracket array's `[` and, when it is malformed, where and why.
fn push_array(out: &mut String, tok: &Tokens) {
	if let Some(at) = tok.array {
		let _ = write!(out, " array={}", at);
	}
	if let Some((at, why)) = tok.array_fault {
		let _ = write!(out, " array-fault={}:{}", at, why);
	}
}

/// An ops-script value with its escapes resolved, `◉TAB◉` and `◉NEWLINE◉` and
/// the rest of the file's names, so a tab or a line break can sit on one op
/// line. A backslash is text, as in a file (2026100717500002). The file's own
/// reader does it, on the value in quotes, so the two can't drift.
fn op_text(s: &str) -> Result<String, String> {
	if !s.contains('◉') {
		return Ok(s.to_string());
	}
	let text = if s.contains('"') && !s.contains('\'') {
		format!("v: '{}'\n", s)
	} else {
		format!("v: \"{}\"\n", s.replace('"', "◉DOUBLE_QUOTE◉"))
	};
	let doc = Document::parse(&text);
	match doc
		.diagnostics()
		.iter()
		.find(|d| d.severity == Severity::Error)
	{
		Some(d) => Err(d.message.clone()),
		None => Ok(doc.read_string("v").value),
	}
}

fn apply_op(doc: &mut Document, line: &str) -> Result<(), String> {
	let f: Vec<&str> = line.split('\t').collect();
	// Every op but the array forms takes a fixed number of tab-separated
	// fields. Extra ones used to be dropped, so a `raw` whose content held a
	// literal tab lost everything after it and still reported success; the
	// escape for a tab inside a value is `◉TAB◉`. Missing ones read as empty,
	// so `raw<TAB>n<TAB>info` wrote an empty block (2026101407100003).
	let (want, at_least) = match f.first().copied().unwrap_or("") {
		"empty" | "remove" | "clear-comments" | "banner" => (2, false),
		"raw" | "raw-default" => (4, false),
		"int" | "float" | "bool" | "string" | "datetime" | "literal" | "comment"
		| "int-default" | "float-default" | "bool-default" | "string-default"
		| "datetime-default" | "literal-default" => (3, false),
		// Any number of elements, none included, but always a PATH.
		"int-array"
		| "float-array"
		| "bool-array"
		| "string-array"
		| "datetime-array"
		| "int-array-default"
		| "float-array-default"
		| "bool-array-default"
		| "string-array-default"
		| "datetime-array-default" => (2, true),
		// An unknown op is named below.
		_ => (0, false),
	};
	if want != 0 && (f.len() < want || (!at_least && f.len() > want)) {
		return Err(format!(
			"{} takes {}{} tab-separated field(s), got {}",
			f[0],
			if at_least { "at least " } else { "" },
			want,
			f.len()
		));
	}
	let path = f.get(1).copied().unwrap_or("");
	let val = || f.get(2).copied().unwrap_or("");
	// A leading zero is refused, as a read refuses it: `0644` or a umask's
	// `0022` is octal to whoever wrote it.
	let pint = |s: &str| {
		let body = s.strip_prefix(['+', '-']).unwrap_or(s);
		if body.len() > 1 && body.starts_with('0') {
			return Err(format!("bad int: {}", s));
		}
		s.parse::<i64>().map_err(|_| format!("bad int: {}", s))
	};
	// The language's own float reader takes inf and nan; the document's does
	// not, so they are bad values here, the way a bad datetime is.
	let pflt = |s: &str| {
		s.parse::<f64>()
			.ok()
			.filter(|v| v.is_finite())
			.ok_or_else(|| format!("bad float: {}", s))
	};
	let pbool = |s: &str| match s {
		"true" => Ok(true),
		"false" => Ok(false),
		_ => Err(format!("bad bool: {}", s)),
	};
	let arr = &f[2.min(f.len())..];
	let text = |s: &str| op_text(s).map_err(|e| format!("cannot write {}: {}", path, e));
	let texts = || arr.iter().map(|s| text(s)).collect::<Result<Vec<_>, _>>();
	let content = || text(f.get(3).copied().unwrap_or(""));
	let wrote = match f.first().copied().unwrap_or("") {
		"int" => doc.set_int(path, pint(val())?),
		"float" => doc.set_float(path, pflt(val())?),
		"bool" => doc.set_bool(path, pbool(val())?),
		"string" => doc.set_string(path, &text(val())?),
		"datetime" => {
			let dt = parse_datetime(val()).ok_or_else(|| format!("bad datetime: {}", val()))?;
			doc.set_datetime(path, &dt)
		}
		"literal" => doc.set_literal(path, val()),
		"literal-default" => doc.set_literal_default(path, val()),
		"int-default" => doc.set_int_default(path, pint(val())?),
		"float-default" => doc.set_float_default(path, pflt(val())?),
		"bool-default" => doc.set_bool_default(path, pbool(val())?),
		"string-default" => doc.set_string_default(path, &text(val())?),
		"datetime-default" => {
			let dt = parse_datetime(val()).ok_or_else(|| format!("bad datetime: {}", val()))?;
			doc.set_datetime_default(path, &dt)
		}
		"int-array" => doc.set_int_array(
			path,
			&arr.iter().map(|s| pint(s)).collect::<Result<Vec<_>, _>>()?,
		),
		"float-array" => doc.set_float_array(
			path,
			&arr.iter().map(|s| pflt(s)).collect::<Result<Vec<_>, _>>()?,
		),
		"bool-array" => doc.set_bool_array(
			path,
			&arr.iter()
				.map(|s| pbool(s))
				.collect::<Result<Vec<_>, _>>()?,
		),
		"string-array" => {
			let owned = texts()?;
			doc.set_string_array(path, &owned.iter().map(|s| s.as_str()).collect::<Vec<_>>())
		}
		"datetime-array" => {
			let dts: Vec<_> = arr
				.iter()
				.map(|s| parse_datetime(s).ok_or_else(|| format!("bad datetime: {}", s)))
				.collect::<Result<Vec<_>, _>>()?;
			doc.set_datetime_array(path, &dts)
		}
		"int-array-default" => doc.set_int_array_default(
			path,
			&arr.iter().map(|s| pint(s)).collect::<Result<Vec<_>, _>>()?,
		),
		"float-array-default" => doc.set_float_array_default(
			path,
			&arr.iter().map(|s| pflt(s)).collect::<Result<Vec<_>, _>>()?,
		),
		"bool-array-default" => doc.set_bool_array_default(
			path,
			&arr.iter()
				.map(|s| pbool(s))
				.collect::<Result<Vec<_>, _>>()?,
		),
		"string-array-default" => {
			let owned = texts()?;
			doc.set_string_array_default(
				path,
				&owned.iter().map(|s| s.as_str()).collect::<Vec<_>>(),
			)
		}
		"datetime-array-default" => {
			let dts: Vec<_> = arr
				.iter()
				.map(|s| parse_datetime(s).ok_or_else(|| format!("bad datetime: {}", s)))
				.collect::<Result<Vec<_>, _>>()?;
			doc.set_datetime_array_default(path, &dts)
		}
		"raw" => doc.set_raw(path, &content()?, val()),
		"raw-default" => doc.set_raw_default(path, &content()?, val()),
		"empty" => doc.set_empty(path),
		"comment" => doc.set_comment(path, &text(val())?),
		"remove" | "clear-comments" if unusable_path(doc, path) => {
			return Err(format!("cannot {} {}: {}", f[0], path, bad_path(path)));
		}
		"remove" => {
			doc.remove(path);
			shcl::SetStatus::Ok
		}
		"clear-comments" => {
			doc.clear_comments(path);
			shcl::SetStatus::Ok
		}
		// The second field is on or off, not a path.
		"banner" => match path {
			"on" | "off" => {
				doc.set_banner(path == "on");
				shcl::SetStatus::Ok
			}
			_ => return Err(format!("bad banner: {} (on or off)", path)),
		},
		// An op indented with a tab has nothing before its first tab, and the
		// message used to name nothing (2026101514324709).
		other if other.trim_matches([' ', '\r']).is_empty() => {
			return Err("unknown op: none before the first tab".to_string());
		}
		other => return Err(format!("unknown op: {}", other)),
	};
	if wrote != shcl::SetStatus::Ok {
		return Err(format!("cannot write {}: {}", path, refusal(wrote, path)));
	}
	Ok(())
}

fn do_set(o: &Opts) -> u8 {
	let [file] = o.args.as_slice() else {
		errln!("usage: shcl set [--write|-w] [options] FILE (see --help)");
		return 1;
	};
	if o.write && file == "-" {
		errln!("set --write cannot rewrite stdin; drop --write to print, or pass a FILE");
		return 1;
	}
	if o.write && !write_target_ok(file) {
		return EXIT_IO;
	}
	// Base doc: with the edits given as options no ops script is read, so a '-'
	// file is the document on stdin the way it is everywhere else; only when
	// stdin is the ops script does '-' mean an empty base. Reading neither threw
	// a piped document away at exit 0.
	// --write names the file this command produces, so a FILE that is not there
	// yet is a create and the edits go into a new document. Only under --write,
	// and only when nothing is at the path at all: without --write there is
	// nothing to create, and a file that exists but cannot be read is still an
	// error rather than something to quietly write over.
	// A created file starts out as the info block, so a new config says what
	// format it is. Comments in an otherwise empty document are the
	// document's trailing trivia, so the edits go above it and the write
	// still goes through the library's save gate.
	// The --layer files sit under it and --set overrides sit on top, before
	// ops, through the same fold every other subcommand uses.
	let creating = o.write && file != "-" && path_absent(file);
	let base = if creating {
		Some(if o.no_banner {
			String::new()
		} else {
			GEN_BANNER.to_string()
		})
	} else if file == "-" && o.sets.is_empty() {
		Some(String::new())
	} else {
		None
	};
	// Lines the edits leave alone are written back as they were, so a
	// hand-kept file stays the way it was kept. A created file has none.
	let (mut doc, read) = match load_layered_from(o, file, base, !creating) {
		Ok(loaded) => loaded,
		Err(code) => return code,
	};
	// --set gives the edits, so stdin is left alone: reading it here would
	// block on the console for anyone who passed edits as options.
	let mut ops = String::new();
	if o.sets.is_empty() {
		use std::io::IsTerminal;
		// Say so before blocking at a terminal, where nothing on stdin used to
		// read as a hang. A pipe gets no note, since a script piping ops in
		// knows (2026100717500018). The program-name prefix marks it as a
		// notice; errors have none.
		if std::io::stdin().is_terminal() {
			errln!(
				"shcl: reading write-ops from stdin (one op per line, tab-separated; end with EOF)"
			);
		}
		// Nothing attached is an empty script, as it's an empty document
		// (2026101514324710).
		ops = match read_stdin() {
			Ok(s) => s,
			Err(e) => {
				errln!("{}", e);
				return EXIT_IO;
			}
		};
	}
	// Byte order marks off the front: Windows PowerShell 5.1 puts one or more
	// before text it pipes to a program (20260924 item 7), and the first op
	// then read as unknown. No op starts with one.
	let ops = ops.trim_start_matches('\u{feff}');
	// Split on the newline and take one CR off each piece: that is the CR of a
	// CRLF, or of a CRLF at EOF that lost its LF. A second one is the value's,
	// and `lines()` plus a strip used to eat it.
	for (n, line) in ops.split('\n').enumerate() {
		let line = line.strip_suffix('\r').unwrap_or(line);
		// A line of blanks is skipped like an empty one, and blanks before a
		// `#` still make a comment, so an indented here-doc isn't read as ops
		// with no name (2026101407100005, 2026101419280004).
		let lead = line.trim_start_matches([' ', '\t', '\r']);
		if lead.is_empty() || lead.starts_with('#') {
			continue;
		}
		if let Err(e) = apply_op(&mut doc, line) {
			// Every op error is a usage error, so the pointer goes on here
			// rather than on each message (2026101407100007).
			errln!("op line {}: {} (see --help)", n + 1, e);
			return 1;
		}
	}
	if o.write {
		// "Create" was decided before the wait on stdin, so a file that turned
		// up meanwhile is refused rather than replaced.
		if creating && !path_absent(file) {
			errln!("{}: {}", file, APPEARED);
			return EXIT_IO;
		}
		// The banner seeded an empty document, so the blank line above it was
		// the document's first and the parse drops those on purpose. Put it
		// back now that the edits sit above it, so a created file reads the
		// way init's output does.
		if creating && !o.no_banner {
			let text = doc.to_canonical();
			if let Some(head) = text.strip_suffix(GEN_BANNER)
				&& !head.is_empty()
				&& !head.ends_with("\n\n")
			{
				doc = Document::parse(&format!("{}\n{}", head, GEN_BANNER));
			}
		}
		// A file that was there is read again first, for the same wait.
		return write_back(
			&mut doc,
			file,
			o,
			(!creating).then_some(read.as_str()),
			!creating,
		);
	}
	// `shcl set f ... > f.new && mv f.new f` is a common edit, so the print
	// answers the way --write would: the same refusal, and the same word when
	// the lines could not be kept. Only a print with no layers tried to keep
	// them (2026100717500003).
	if doc.newer_format() {
		errln!(
			"{}: refusing to print: the document has lines from a newer format than this reader's (see H006)",
			file
		);
		return 7;
	}
	if let Some(line) = older_line(file, &read) {
		errln!(
			"{}: refusing to print: line {} was written for an older format and reads differently in this one; shcl upgrade converts the file first",
			file,
			line
		);
		return 7;
	}
	let (text, kept) = match doc.to_text_keep_lines() {
		Ok(t) => t,
		Err(e) => {
			errln!("{}: {}", file, e);
			return 7;
		}
	};
	if !kept && !o.lossy && doc.lost_count() > 0 {
		errln!(
			"{}: refusing to print: this result would delete {} line(s) or value(s) from the file (--lossy overrides)",
			file,
			doc.lost_count()
		);
		return 7;
	}
	out!("{}", text);
	if !kept && o.layers.is_empty() {
		errln!(
			"{}: printed in the canonical form; the lines could not be kept as they were",
			file
		);
	}
	0
}

/// The schema `check` validates against: `--schema`, else the one the file
/// names on its Schema line, read by the library's rules. A URL is left to
/// editors, since a check that reads the network because of a line in a file
/// is not one to run unattended. None when there is nothing to validate
/// against; an error is a schema that cannot be read.
fn schema_for(o: &Opts, file: &str, text: &str) -> Result<Option<String>, String> {
	if let Some(schema) = &o.schema {
		return read_input(schema).map(Some);
	}
	let named = read_named_schema(text, file);
	match named.status {
		SchemaStatus::Good => Ok(Some(named.text)),
		SchemaStatus::NotFound | SchemaStatus::Empty => Ok(None),
		SchemaStatus::Url => {
			errln!(
				"the file names its schema by URL ({}), which check doesn't fetch; pass --schema=SCHEMA to validate against it",
				named.path
			);
			Ok(None)
		}
		_ => Err(named.message),
	}
}

fn do_check(o: &Opts) -> u8 {
	let [file] = o.args.as_slice() else {
		errln!("usage: shcl check [options] FILE (see --help)");
		return 1;
	};
	let text = match read_input(file) {
		Ok(t) => t,
		Err(e) => {
			errln!("{}", e);
			return EXIT_IO;
		}
	};
	// A strict load fails and still hands back the document it recovered, which
	// is what the library's one-shot `load_and_validate` validates. So the schema
	// half runs either way: at strict a user was getting less out of `check` than
	// at standard on the same file, and `check` writes nothing, so `fmt`'s refusal
	// to rewrite a strict-failing document does not apply.
	let (doc, strict_failed) = match Document::parse_with(&text, o.strictness) {
		Ok(doc) => (doc, false),
		Err(e) => (e.document, true),
	};
	let diags = {
		let mut diags = doc.diagnostics().to_vec();
		// --schema: append validation diagnostics under the same contract.
		// The schema itself always loads at Standard (a program artifact);
		// one that does not load cleanly is a single V099 schema fault.
		let schema_text = match schema_for(o, file, &text) {
			Ok(s) => s,
			Err(e) => {
				errln!("{}", e);
				return EXIT_IO;
			}
		};
		if let Some(stext) = &schema_text {
			let sdoc = Document::parse(stext);
			if sdoc
				.diagnostics()
				.iter()
				.any(|d| d.severity == Severity::Error)
			{
				for d in sdoc.diagnostics() {
					errln!("schema {}", format_diagnostic(d));
				}
				diags.push(Diagnostic {
					line: 0,
					severity: Severity::Error,
					message: "schema failed to load".to_string(),
					code: "V099",
				});
			} else {
				// The schema's own load has something to say too: an H001
				// on a repeated `allowed` is what explains the V092 below
				// it. On stderr with the schema's own line numbers, the
				// way a V099's are - stdout is the code contract.
				for d in sdoc.diagnostics() {
					errln!("schema {}", format_diagnostic(d));
				}
				diags.extend(doc.validate(&sdoc));
				suppress_declared_repeats(&sdoc, &mut diags);
				suppress_declared_reopens(&sdoc, &mut diags);
			}
		}
		diags
	};
	// stdout gets the stable codes - the cross-binding contract. The prose is
	// per-binding voice and goes to stderr (which the differential check drops).
	// A V090-V095 line number is a SCHEMA line (the code table says so); the
	// prose names the file so the two number spaces cannot be confused.
	for d in &diags {
		outln!("line {}: {}: {}", d.line, d.severity, d.code);
	}
	say_diagnostics(&diags);
	// The codes are the portable half of a diagnostic and nothing else on
	// screen says where to look one up.
	if !diags.is_empty() {
		errln!("(run 'shcl explain CODE' for the rule behind a code)");
	}
	let errors = diags
		.iter()
		.filter(|d| d.severity == Severity::Error)
		.count();
	if strict_failed {
		outln!("strict load failed: {} diagnostic(s)", diags.len());
		6
	} else if errors > 0 {
		// Loaded, but lines were dropped: nonzero so a CI gate on check catches it.
		outln!("failed: {} diagnostic(s), {} error(s)", diags.len(), errors);
		6
	} else {
		outln!("ok ({} diagnostic(s))", diags.len());
		0
	}
}

fn do_init(o: &Opts) -> u8 {
	if !o.args.is_empty() {
		errln!("init takes no file argument (see --help)");
		return 1;
	}
	let Some(schema_file) = &o.schema else {
		errln!("init needs --schema=FILE (see --help)");
		return 1;
	};
	let stext = match read_input(schema_file) {
		Ok(t) => t,
		Err(e) => {
			errln!("{}", e);
			return EXIT_IO;
		}
	};
	// The schema always loads at Standard - a program artifact, not user data.
	let sdoc = Document::parse(&stext);
	if sdoc
		.diagnostics()
		.iter()
		.any(|d| d.severity == Severity::Error)
	{
		for d in sdoc.diagnostics() {
			errln!("schema {}", format_diagnostic(d));
		}
		errln!("init: schema failed to load");
		// A broken schema is a config-semantics failure, not a usage error:
		// same exit as `check --schema` reporting it.
		return 6;
	}
	match generate(&sdoc, o.no_banner) {
		Ok(text) => {
			out!("{}", text);
			0
		}
		Err(faults) => {
			// V090-V095 have a schema line; V096 and V097 are about generation
			// as a whole and have line 0, so "schema line 0" named a line space
			// they are not in.
			say_diagnostics(&faults);
			errln!("init: schema has faults");
			6
		}
	}
}

// The characters a listing quotes as a line break: each one a consumer's
// line split may break at, and each one `fmt` escapes (2026110613470324).
// gen-escapes.py: begin
// Generated from Unicode 18.0 by cicd/utility/gen-escapes.py. Edit the script, not this block.
#[rustfmt::skip]
const LINE_BREAKS: [char; 10] = ['\u{A}', '\u{B}', '\u{C}', '\u{D}', '\u{1C}', '\u{1D}', '\u{1E}', '\u{85}', '\u{2028}', '\u{2029}'];
// gen-escapes.py: end

/// A value in a one-per-line listing. `instances` promises one line per
/// instance, and a value holding a line break broke that, so a caller splitting
/// on newlines counted more instances than `count` reports. Only such a value
/// changes: anything else comes out as it is. It comes out quoted with the
/// writer's escapes, `"a◉NEWLINE◉b"`, as `init` writes a default. A line break
/// is never bare in a name either, so `quote_segment` gives exactly that.
fn one_line(v: &str) -> String {
	if !v.contains(&LINE_BREAKS[..]) {
		return v.to_string();
	}
	shcl::quote_segment(v)
}

fn do_enum(o: &Opts, want_count: bool) -> u8 {
	let [file, path] = o.args.as_slice() else {
		let name = if want_count { "count" } else { "instances" };
		errln!("usage: shcl {} [options] FILE PATH (see --help)", name);
		return 1;
	};
	if refuse_read_path(path) {
		return 1;
	}
	let doc = match load_layered(o, file) {
		Ok(d) => d,
		Err(code) => return code,
	};
	say_index_hints(&doc, path);
	if want_count {
		outln!("{}", doc.count(path));
	} else if o.json || o.paths {
		let r = doc.read_fields(path);
		if r.status != Status::Good {
			return list_miss(r.status, path, file);
		}
		for f in r.value {
			if o.json {
				outln!("{}", json_line(&f.path, None, &f.value, f.line, None));
			} else {
				outln!("{}", f.path);
			}
		}
	} else {
		let r = doc.read_instances(path);
		if r.status != Status::Good {
			return list_miss(r.status, path, file);
		}
		for v in r.value {
			outln!("{}", one_line(&v));
		}
	}
	0
}

/// A list that reaches nothing exits 3, as `get` does, so a script can tell
/// a missing section from an empty one, which lists nothing at 0. `count`
/// needs no such exit, since its 0 already says it.
fn list_miss(st: Status, path: &str, file: &str) -> u8 {
	let reason = match st {
		// Refused before the load, so only a library read meets it.
		Status::BadPath => "not a usable path",
		_ => "no field at that path",
	};
	errln!("cannot list {}: {} (in {})", path, reason, file);
	status_code(st)
}

/// One line of --json output. The keys always come in this order, and only
/// what JSON requires is escaped, the way `jq -c` writes it, so the four
/// CLIs agree byte for byte and a line run through `jq -c .` comes back the
/// same.
fn json_line(
	path: &str,
	name: Option<&str>,
	value: &str,
	line: usize,
	st: Option<Status>,
) -> String {
	let mut out = String::with_capacity(path.len() + value.len() + 40);
	out.push_str("{\"path\":");
	push_json(&mut out, path);
	if let Some(name) = name {
		out.push_str(",\"name\":");
		push_json(&mut out, name);
	}
	out.push_str(",\"value\":");
	push_json(&mut out, value);
	let _ = write!(out, ",\"line\":{}", line);
	if let Some(st) = st {
		let _ = write!(out, ",\"status\":\"{:?}\"", st);
	}
	out.push('}');
	out
}

fn push_json(out: &mut String, s: &str) {
	out.push('"');
	for c in s.chars() {
		match c {
			'"' => out.push_str("\\\""),
			'\\' => out.push_str("\\\\"),
			'\n' => out.push_str("\\n"),
			'\r' => out.push_str("\\r"),
			'\t' => out.push_str("\\t"),
			'\u{8}' => out.push_str("\\b"),
			'\u{c}' => out.push_str("\\f"),
			c if c < ' ' || c == '\u{7f}' => {
				let _ = write!(out, "\\u{:04x}", c as u32);
			}
			c => out.push(c),
		}
	}
	out.push('"');
}

/// Child field names under a path, one per line, in file order and with
/// duplicates kept. PATH may be left out to enumerate the top level. Each name
/// comes out in the form a path accepts, so one holding a dot or a quote
/// splices back into a path with no further work.
fn do_children(o: &Opts) -> u8 {
	let (file, path) = match o.args.as_slice() {
		[file] => (file.as_str(), ""),
		[file, path] => (file.as_str(), path.as_str()),
		_ => {
			errln!("usage: shcl children [options] FILE [PATH] (see --help)");
			return 1;
		}
	};
	// The empty path is the top level here, as the library documents it.
	if !path.is_empty() && refuse_read_path(path) {
		return 1;
	}
	let doc = match load_layered(o, file) {
		Ok(d) => d,
		Err(code) => return code,
	};
	say_index_hints(&doc, path);
	if o.json {
		let r = doc.read_child_fields(path);
		if r.status != Status::Good {
			return list_miss(r.status, path, file);
		}
		for f in r.value {
			outln!(
				"{}",
				json_line(&f.path, Some(&f.name), &f.value, f.line, None)
			);
		}
		return 0;
	}
	let r = doc.read_children(path);
	if r.status != Status::Good {
		return list_miss(r.status, path, file);
	}
	for name in r.value {
		outln!("{}", shcl::quote_segment(&name));
	}
	0
}

/// Every field path in the document, one per line, in file order and
/// deduplicated - the whole-document counterpart of `children`.
fn do_paths(o: &Opts) -> u8 {
	let [file] = o.args.as_slice() else {
		errln!("usage: shcl paths [options] FILE (see --help)");
		return 1;
	};
	let doc = match load_layered(o, file) {
		Ok(d) => d,
		Err(code) => return code,
	};
	if o.json {
		for f in doc.fields() {
			outln!("{}", json_line(&f.path, None, &f.value, f.line, None));
		}
		return 0;
	}
	for p in doc.paths() {
		outln!("{}", p);
	}
	0
}

const COMMANDS: [&str; 13] = [
	"get",
	"set",
	"fmt",
	"check",
	"init",
	"count",
	"instances",
	"children",
	"paths",
	"migrate",
	"upgrade",
	"tokens",
	"explain",
];

fn run(cmd: &str, o: &Opts) -> u8 {
	if let Err(code) = check_opts(cmd, o) {
		return code;
	}
	// A value option in space form takes the next word, so `check --schema FILE`
	// leaves no FILE and the usage line alone never says where it went. Judged
	// after the options, so an option the command does not take is named as
	// that. init and explain want no FILE.
	if cmd != "init"
		&& cmd != "explain"
		&& o.args.is_empty()
		&& let Some((name, v)) = &o.swallowed
	{
		errln!(
			"option {} took '{}' as its value, so no FILE is left; write it {}=VALUE",
			name,
			v,
			name
		);
		return 1;
	}
	// Every command spelled out, and the last arm a refusal rather than a
	// fall-through: with a catch-all, adding a name to COMMANDS without adding
	// an arm here quietly ran whichever command the catch-all named, with no
	// compile error and no message. main() gates on COMMANDS first, so the arm
	// below is only reachable through that mistake.
	match cmd {
		"get" => do_get(o),
		"set" => do_set(o),
		"fmt" => do_fmt(o),
		"check" => do_check(o),
		"init" => do_init(o),
		"count" => do_enum(o, true),
		"instances" => do_enum(o, false),
		"children" => do_children(o),
		"paths" => do_paths(o),
		"migrate" => do_migrate(o),
		"upgrade" => do_upgrade(o),
		"tokens" => do_tokens(o),
		"explain" => do_explain(o),
		other => {
			errln!("{}: no dispatch arm (see --help)", other);
			1
		}
	}
}

#[cfg(feature = "profiling")]
const PROFILE_FREQ: i32 = 199;
#[cfg(feature = "profiling")]
const PROFILE_BLOCKLIST: [&str; 4] = ["libc", "libpthread", "vdso", "libgcc"];

/// pprof files a sample under the start address of each function on its stack,
/// then names the whole bucket from the inline frames of whichever sample
/// opened it. Fat LTO folds most of the parser into one function, so every
/// sample in it got one name, and the top of the graph was an accessor that
/// happened to be first. It asks libgcc for that start address through this
/// symbol, and a definition in the binary wins over the shared library's, so
/// answering with the address itself files each instruction on its own and
/// its inline frames are its own. Profiling builds only.
#[cfg(feature = "profiling")]
#[unsafe(no_mangle)]
pub extern "C" fn _Unwind_FindEnclosingFunction(
	pc: *mut std::ffi::c_void,
) -> *mut std::ffi::c_void {
	pc
}

/// cicd profiler stage only (profiling builds, SHCL_PROFILE_OUT set): repeat the
/// command under an in-process sampler for SHCL_PROFILE_SECS, then write a
/// flamegraph SVG. Never compiled into a normal build.
#[cfg(feature = "profiling")]
fn run_profiled(cmd: &str, o: &Opts, out: &str) -> u8 {
	let secs: u64 = std::env::var("SHCL_PROFILE_SECS")
		.ok()
		.and_then(|v| v.parse().ok())
		.unwrap_or(8);
	let guard = pprof::ProfilerGuardBuilder::default()
		.frequency(PROFILE_FREQ)
		.blocklist(&PROFILE_BLOCKLIST)
		.build()
		.expect("pprof: failed to start profiler");
	let deadline = std::time::Instant::now() + std::time::Duration::from_secs(secs);
	let mut code = run(cmd, o);
	while std::time::Instant::now() < deadline {
		code = run(cmd, o);
	}
	let report = guard
		.report()
		.build()
		.expect("pprof: failed to build report");
	let file = std::fs::File::create(out).expect("pprof: failed to create SVG");
	report
		.flamegraph(file)
		.expect("pprof: failed to write flamegraph");
	// The blocklist above drops a sample whose leaf is inside libc rather than
	// truncating it, so allocation, copying and write time never reach the
	// graph and every percentage in it is a share of what survived. It is there
	// to keep the signal handler out of libc's own unwinder, so the drop stays;
	// what it cannot do is go unsaid. The count rides beside the SVG so the
	// report can repeat it.
	let kept: isize = report.data.values().sum();
	let expected = secs as isize * PROFILE_FREQ as isize;
	std::fs::write(
		format!("{}.samples", out),
		format!("{} {}\n", kept, expected),
	)
	.ok();
	errln!(
		"shcl: wrote flamegraph -> {} ({} of about {} samples; the rest had a leaf inside libc)",
		out,
		kept,
		expected
	);
	code
}

/// cicd profiler stage only (SHCL_PROFILE_CHECK set): the sampler's
/// attribution against a workload whose answer is known, so a graph is not
/// trusted on faith. Two loops inlined into one function cost three to one,
/// and their samples have to split about that way. When a bucket takes one
/// name for the whole function, one of them gets everything.
#[cfg(feature = "profiling")]
fn profile_check() -> u8 {
	let guard = pprof::ProfilerGuardBuilder::default()
		.frequency(PROFILE_FREQ)
		.blocklist(&PROFILE_BLOCKLIST)
		.build()
		.expect("pprof: failed to start profiler");
	let deadline = std::time::Instant::now() + std::time::Duration::from_secs(3);
	let mut x = 0u64;
	while std::time::Instant::now() < deadline {
		x ^= calibrate_both(std::hint::black_box(20_000));
	}
	std::hint::black_box(x);
	let report = guard
		.report()
		.build()
		.expect("pprof: failed to build report");
	let (mut three, mut one) = (0isize, 0isize);
	for (frames, n) in &report.data {
		let names: Vec<String> = frames.frames.iter().flatten().map(|s| s.name()).collect();
		if names.iter().any(|n| n.contains("calibrate_three")) {
			three += n;
		} else if names.iter().any(|n| n.contains("calibrate_one")) {
			one += n;
		}
	}
	let share = 100 * three / (three + one).max(1);
	let ok = three + one >= 200 && (65..=85).contains(&share);
	errln!(
		"shcl: profiler attribution {}: {} of {} samples in the 3-to-1 loop pair went to the larger, {}% where 75% is right",
		if ok { "ok" } else { "WRONG" },
		three,
		three + one,
		share
	);
	u8::from(!ok)
}

#[cfg(feature = "profiling")]
#[inline(never)]
fn calibrate_both(n: u64) -> u64 {
	calibrate_three(std::hint::black_box(3 * n)) ^ calibrate_one(std::hint::black_box(n))
}

#[cfg(feature = "profiling")]
#[inline(always)]
fn calibrate_three(n: u64) -> u64 {
	let mut x = 0x9e37u64;
	for k in 0..n {
		x = x.rotate_left(5) ^ k.wrapping_mul(0x9e37_79b9_7f4a_7c15);
	}
	x
}

#[cfg(feature = "profiling")]
#[inline(always)]
fn calibrate_one(n: u64) -> u64 {
	let mut x = 0x7f4au64;
	for k in 0..n {
		x = x.rotate_left(7) ^ k.wrapping_mul(0xc2b2_ae3d_27d4_eb4f);
	}
	x
}

/// Rust's runtime sets SIGPIPE to SIG_IGN, so a closed stdout comes back as an
/// EPIPE write error and the next println! panics (exit 134). Restore SIG_DFL so
/// a broken pipe kills us by signal - the conventional 141 - like head/cat, and
/// matching the other bindings. Self-contained extern to stay zero-dep.
#[cfg(unix)]
fn reset_sigpipe() {
	const SIGPIPE: i32 = 13;
	const SIG_DFL: usize = 0;
	// SAFETY: called first thing in main, before any thread starts, and
	// SIG_DFL needs no handler to stay alive.
	unsafe {
		unsafe extern "C" {
			fn signal(signum: i32, handler: usize) -> usize;
		}
		signal(SIGPIPE, SIG_DFL);
	}
}
#[cfg(not(unix))]
fn reset_sigpipe() {}

fn main() -> ExitCode {
	let code = run_cli();
	// A tail still sitting in the buffer when the work is done fails the same
	// way a write does.
	if let Err(e) = std::io::Write::flush(&mut std::io::stdout()) {
		write_failed(&e);
	}
	ExitCode::from(code)
}

fn run_cli() -> u8 {
	reset_sigpipe();
	#[cfg(feature = "profiling")]
	if std::env::var_os("SHCL_PROFILE_CHECK").is_some() {
		return profile_check();
	}
	let argv: Vec<String> = match std::env::args_os()
		.skip(1)
		.map(|a| a.into_string())
		.collect::<Result<Vec<_>, _>>()
	{
		Ok(v) => v,
		Err(_) => {
			errln!("invalid argument encoding (expected UTF-8)");
			return 1;
		}
	};
	let first = argv.first().map(|s| s.as_str());
	let mut asked = asked_for(&argv);
	// Asking for nothing at all asks for the help, and so does the `help` word,
	// which comes first on the line when it is there.
	if (first == Some("help") || argv.is_empty()) && !asked.contains(&"help") {
		asked.insert(0, "help");
	}
	// One convention: each output asked for prints once, in the order asked,
	// and the run succeeds. Blank lines go before, between and after, to set
	// the text off from the prompts around it. A lone `--version` is what a
	// script reads, so it goes out bare.
	if !asked.is_empty() {
		let mut blocks: Vec<String> = Vec::new();
		for want in &asked {
			match *want {
				"help" => match help_topic(&argv) {
					Ok(Some(t)) => blocks.push(help_for(t)),
					Ok(None) => blocks.push(HELP.to_string()),
					Err(code) => return code,
				},
				"version" => blocks.push(version_text()),
				"about" => blocks.push(format!("{}{ABOUT_BODY}", version_text())),
				_ => blocks.push(DONATE.to_string()),
			}
		}
		if asked == ["version"] {
			out!("{}", version_text());
		} else {
			out!("\n{}\n", blocks.join("\n"));
		}
		return 0;
	}
	let cmd = argv[0].as_str();
	if !COMMANDS.contains(&cmd) {
		// Before the options are judged, so a typo in the command is reported
		// as that and not as an option the wrong command cannot take.
		if cmd.starts_with('-') && cmd != "--" {
			let name = cmd.split('=').next().unwrap_or(cmd);
			if known_option(name) {
				// It is a real option, just in front of the subcommand. Calling
				// it unknown and then suggesting the same spelling back says
				// nothing about what is actually wrong.
				errln!("option {} goes after the subcommand (see --help)", name);
			} else {
				errln!("unknown option: {}{} (see --help)", cmd, option_hint(name));
			}
		} else {
			errln!(
				"unknown command: {}{} (see --help)",
				cmd,
				suggest(&command_names(), cmd)
			);
		}
		return 1;
	}
	let o = match parse_opts(&argv[1..]) {
		Ok(o) => o,
		Err(e) => {
			errln!("{}", e);
			return 1;
		}
	};
	#[cfg(feature = "profiling")]
	if let Ok(out) = std::env::var("SHCL_PROFILE_OUT") {
		return run_profiled(cmd, &o, &out);
	}
	run(cmd, &o)
}

// The build date's pieces. No test here reads the clock, so none pins it.
#[cfg(test)]
mod build_date_tests {
	use super::*;

	// The status line tests/common prints, since that module is out of reach.
	struct TestId(&'static str);

	fn test_id(id: &'static str) -> TestId {
		TestId(id)
	}

	impl Drop for TestId {
		fn drop(&mut self) {
			use std::io::Write;
			let status = if std::thread::panicking() {
				"FAIL"
			} else {
				"PASS"
			};
			let thread = std::thread::current();
			let name = thread.name().unwrap_or("?");
			let _ = writeln!(
				std::io::stderr().lock(),
				"{:<4} {} rust {}",
				status,
				self.0,
				name
			);
		}
	}

	#[test]
	fn build_number_decodes_to_the_commit_minute() {
		let _id = test_id("debj8");
		// The same rows shell-regress pins fBuildNumber with.
		for (epoch, build) in [
			(946_684_800, "0"),
			(946_686_720, "10"),
			(946_746_240, "100"),
			(2_052_828_780, "hjkmn"),
			(2_959_950_660, "zzzzz"),
		] {
			assert_eq!(build_epoch(build), Some(epoch), "{build}");
		}
		for bad in ["", "i", "u", "A", "1-2", "0000000000"] {
			assert_eq!(build_epoch(bad), None, "{bad:?}");
		}
	}

	#[test]
	fn day_counts_turn_into_calendar_dates() {
		let _id = test_id("debj9");
		for (days, date) in [
			(0, (1970, 1, 1)),
			(-1, (1969, 12, 31)),
			(10_957, (2000, 1, 1)),
			(19_782, (2024, 2, 29)),
			(47_541, (2100, 3, 1)),
		] {
			assert_eq!(civil_from_days(days), date, "{days}");
		}
	}

	#[test]
	fn the_local_date_is_within_a_day_of_utc() {
		let _id = test_id("debja");
		if cfg!(miri) {
			return;
		}
		for epoch in [946_684_800_i64, 1_761_177_599, 1_761_177_600, 2_052_828_780] {
			let day = epoch.div_euclid(86_400);
			let near = [
				civil_from_days(day - 1),
				civil_from_days(day),
				civil_from_days(day + 1),
			];
			assert!(
				near.contains(&local_civil(epoch)),
				"{epoch}: {:?}",
				local_civil(epoch)
			);
		}
		assert_eq!(build_date(""), None);
		let date = build_date("hjkmn").unwrap();
		assert!(
			date.len() == 10 && date.as_bytes()[4] == b'-' && date.as_bytes()[7] == b'-',
			"{date}"
		);
	}
}
