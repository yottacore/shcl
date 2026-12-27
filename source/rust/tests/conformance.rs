// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

//! Conformance-corpus runner. Every shipped binding must pass this corpus;
//! the Rust reference runs it natively here. Case layout and reads.tsv column
//! meanings are documented in project/conformance/README.md.

mod common;

use common::test_id;
use shcl::{
	Document, DurationUnit, FORMAT_LINE, FORMAT_LINE_HEAD, FORMAT_MAJOR, FORMAT_MINOR,
	FORMAT_NAMES, Field, MIGRATED_LINE, Rules, STAMP_HEAD, STAMP_LINE, SaveError, SizeUnit, Status,
	Strictness, Tokens, find_format, format_version, generate, migrate, migrate_unstamped,
	parse_datetime, quote_segment, read_format_version, read_schema_ref, schema_ref, tokenize,
	upgrade, upgrade_dated, upgrade_file,
};
use std::collections::BTreeSet;
use std::path::{Path, PathBuf};
use std::sync::Mutex;

/// The `from` that says a text was written for 2.x, as `--from=2.0` does.
fn v2_from(from_v2: bool) -> Option<&'static str> {
	from_v2.then_some("2.0")
}

/// What a save writes for `s`, which names no format.
fn with_stamp(s: &str) -> String {
	format!("{s}{STAMP_LINE}\n")
}

/// `saved` is `text` with the stamp a save writes: the same text, when it
/// names this format, a newer one, or ends in a raw block left open, or one
/// stamp line rewritten in place, or `STAMP_LINE` added as the last line.
fn only_the_stamp_differs(text: &str, saved: &str) -> bool {
	if saved == text {
		return true;
	}
	let eol = if text.contains("\r\n") { "\r\n" } else { "\n" };
	if let Some(tail) = saved.strip_prefix(text) {
		let tail = if text.is_empty() || text.ends_with('\n') {
			tail
		} else {
			tail.strip_prefix(eol).unwrap_or("")
		};
		return tail == format!("{STAMP_LINE}{eol}");
	}
	let (a, b): (Vec<&str>, Vec<&str>) = (text.split('\n').collect(), saved.split('\n').collect());
	let diff: Vec<usize> = (0..a.len().min(b.len()))
		.filter(|&i| a[i] != b[i])
		.collect();
	a.len() == b.len()
		&& diff.len() == 1
		&& [FORMAT_LINE_HEAD, STAMP_HEAD]
			.iter()
			.any(|h| a[diff[0]].trim_start().starts_with(h))
		&& [FORMAT_LINE, STAMP_LINE]
			.iter()
			.any(|h| b[diff[0]].trim_start().starts_with(h))
}

fn corpus_dir() -> PathBuf {
	Path::new(env!("CARGO_MANIFEST_DIR")).join("../../project/conformance")
}

/// TSV-safe form: real newlines/tabs in a value are written \n / \t.
fn tsv_escape(s: &str) -> String {
	s.replace('\n', "\\n").replace('\t', "\\t")
}

fn parse_level(s: Option<&str>) -> Strictness {
	match s {
		None | Some("") | Some("standard") => Strictness::Standard,
		Some("loose") => Strictness::Loose,
		Some("strict") => Strictness::Strict,
		Some(other) => panic!("unknown level '{}' in reads.tsv", other),
	}
}

struct Case {
	name: String,
	// The case's test ID, from its test-id file.
	id: String,
	input: String,
	expected_fmt: String,
	reads: String,
	// Golden `check` stdout at Standard: diag lines (line/severity/code) + summary.
	expected_diags: String,
	// Write dimension (optional): an ops script and its golden canonical output.
	write_ops: Option<String>,
	expected_write: Option<String>,
	// The same ops through the save that keeps lines.
	expected_keep: Option<String>,
	// Bad-op dimension (optional): ops that must each be rejected, applied alone.
	write_bad_ops: Option<String>,
	// Schema dimension (optional): a schema and the golden `check --schema` stdout.
	schema: Option<String>,
	expected_validate: Option<String>,
	// Layered-load dimension (optional): lower-priority layer files (in filename
	// order), optional `path=value` overrides, and the golden merged canonical.
	layers: Vec<String>,
	merge_sets: Option<String>,
	expected_merged: Option<String>,
	// Generation dimension (optional): a schema and the golden `init` output.
	init_schema: Option<String>,
	expected_init: Option<String>,
	// Migration dimension (optional): the golden `migrate` output of the input
	// and the load diagnostics of that output.
	expected_migrate: Option<String>,
	expected_migrate_diags: Option<String>,
}

/// An ops value with the file's escapes resolved, by the file's reader; a
/// backslash is text (mirrors the CLI's op_text).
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
		.find(|d| d.severity == shcl::Severity::Error)
	{
		Some(d) => Err(d.message.clone()),
		None => Ok(doc.read_string("v").value),
	}
}

/// Apply one write-ops line via the library Writer, with the same value gates
/// the CLI applies. Err = the op must be rejected (bad value or unusable path).
/// The error an op name no runner knows comes back as. A write-bad.ops row
/// spelled wrong is a fixture mistake, and without this it counted as exactly
/// the refusal the row exists to assert.
const UNKNOWN_OP: &str = "unknown op: ";

fn try_apply_op(doc: &mut Document, line: &str) -> Result<(), String> {
	let f: Vec<&str> = line.split('\t').collect();
	// The CLI's field count, both ways (2026101407100003).
	let (want, at_least) = match f[0] {
		"empty" | "remove" | "clear-comments" | "banner" => (2, false),
		"raw" | "raw-default" => (4, false),
		"int" | "float" | "bool" | "string" | "datetime" | "literal" | "comment"
		| "int-default" | "float-default" | "bool-default" | "string-default"
		| "datetime-default" | "literal-default" => (3, false),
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
	let v = f.get(2).copied().unwrap_or("");
	let pint = |s: &str| s.parse::<i64>().map_err(|_| format!("bad int: {}", s));
	let pflt = |s: &str| s.parse::<f64>().map_err(|_| format!("bad float: {}", s));
	let ints = |xs: &[&str]| xs.iter().map(|s| pint(s)).collect::<Result<Vec<_>, _>>();
	let flts = |xs: &[&str]| xs.iter().map(|s| pflt(s)).collect::<Result<Vec<_>, _>>();
	let pbool = |s: &str| match s {
		"true" => Ok(true),
		"false" => Ok(false),
		_ => Err(format!("bad bool: {}", s)),
	};
	let bools = |xs: &[&str]| xs.iter().map(|s| pbool(s)).collect::<Result<Vec<_>, _>>();
	let dt = |s: &str| parse_datetime(s).ok_or_else(|| format!("bad datetime: {}", s));
	let arr = &f[2.min(f.len())..];
	let texts = || {
		arr.iter()
			.map(|s| op_text(s))
			.collect::<Result<Vec<_>, _>>()
	};
	let content = || op_text(f.get(3).copied().unwrap_or(""));
	let wrote = match f.first().copied().unwrap_or("") {
		"int" => doc.set_int(path, pint(v)?),
		"float" => doc.set_float(path, pflt(v)?),
		"bool" => doc.set_bool(path, pbool(v)?),
		"string" => doc.set_string(path, &op_text(v)?),
		"datetime" => doc.set_datetime(path, &dt(v)?),
		"literal" => doc.set_literal(path, v),
		"literal-default" => doc.set_literal_default(path, v),
		"int-default" => doc.set_int_default(path, pint(v)?),
		"float-default" => doc.set_float_default(path, pflt(v)?),
		"bool-default" => doc.set_bool_default(path, pbool(v)?),
		"string-default" => doc.set_string_default(path, &op_text(v)?),
		"datetime-default" => doc.set_datetime_default(path, &dt(v)?),
		"int-array" => doc.set_int_array(path, &ints(arr)?),
		"float-array" => doc.set_float_array(path, &flts(arr)?),
		"bool-array" => doc.set_bool_array(path, &bools(arr)?),
		"string-array" => {
			let owned = texts()?;
			doc.set_string_array(path, &owned.iter().map(|s| s.as_str()).collect::<Vec<_>>())
		}
		"datetime-array" => {
			let dts = arr.iter().map(|s| dt(s)).collect::<Result<Vec<_>, _>>()?;
			doc.set_datetime_array(path, &dts)
		}
		"int-array-default" => doc.set_int_array_default(path, &ints(arr)?),
		"float-array-default" => doc.set_float_array_default(path, &flts(arr)?),
		"bool-array-default" => doc.set_bool_array_default(path, &bools(arr)?),
		"string-array-default" => {
			let owned = texts()?;
			doc.set_string_array_default(
				path,
				&owned.iter().map(|s| s.as_str()).collect::<Vec<_>>(),
			)
		}
		"datetime-array-default" => {
			let dts = arr.iter().map(|s| dt(s)).collect::<Result<Vec<_>, _>>()?;
			doc.set_datetime_array_default(path, &dts)
		}
		"raw" => doc.set_raw(path, &content()?, v),
		"raw-default" => doc.set_raw_default(path, &content()?, v),
		"empty" => doc.set_empty(path),
		"comment" => doc.set_comment(path, &op_text(v)?),
		"remove" => {
			doc.remove(path);
			shcl::SetStatus::Ok
		}
		"clear-comments" => {
			doc.clear_comments(path);
			shcl::SetStatus::Ok
		}
		"banner" => match path {
			"on" | "off" => {
				doc.set_banner(path == "on");
				shcl::SetStatus::Ok
			}
			_ => return Err(format!("bad banner: {}", path)),
		},
		other => return Err(format!("{}{}", UNKNOWN_OP, other)),
	};
	if wrote != shcl::SetStatus::Ok {
		return Err(format!("cannot write {}: {:?}", path, wrote));
	}
	Ok(())
}

/// A line of blanks is skipped like an empty one, as the CLI does
/// (2026101407100005).
fn is_blank_op(line: &str) -> bool {
	line.bytes().all(|b| matches!(b, b' ' | b'\t' | b'\r'))
}

/// Blanks before a `#` still make a comment line, as the CLI reads it
/// (2026101419280004).
fn is_comment_op(line: &str) -> bool {
	line.trim_start_matches([' ', '\t', '\r']).starts_with('#')
}

/// Good-path wrapper: the op must apply.
fn apply_op(doc: &mut Document, line: &str, at: &str) {
	try_apply_op(doc, line).unwrap_or_else(|e| panic!("{}: {}", at, e));
}

fn load_cases() -> Vec<Case> {
	let dir = corpus_dir();
	let mut cases: Vec<Case> = Vec::new();
	let entries =
		std::fs::read_dir(&dir).unwrap_or_else(|e| panic!("corpus dir {}: {}", dir.display(), e));
	for entry in entries {
		let path = entry.unwrap().path();
		if !path.is_dir() {
			continue;
		}
		// A case directory with no input.shcl is a mistake, not a non-case. The
		// runners all skipped one without a word while check-docs still wanted
		// its README note, so the case read as present and asserted nothing.
		let input = path.join("input.shcl");
		assert!(input.exists(), "{}: missing input.shcl", path.display());
		let read_opt = |name: &str| std::fs::read_to_string(path.join(name)).ok();
		// Layer files: every `layer*.shcl`, read in filename (= priority) order.
		let mut layer_names: Vec<String> = std::fs::read_dir(&path)
			.unwrap()
			.filter_map(|e| e.ok().map(|e| e.file_name().to_string_lossy().into_owned()))
			.filter(|n| n.starts_with("layer") && n.ends_with(".shcl"))
			.collect();
		layer_names.sort();
		let layers: Vec<String> = layer_names
			.iter()
			.map(|n| std::fs::read_to_string(path.join(n)).unwrap())
			.collect();
		cases.push(Case {
			name: path.file_name().unwrap().to_string_lossy().into_owned(),
			id: read_opt("test-id").map_or_else(|| "-----".to_string(), |s| s.trim().to_string()),
			input: std::fs::read_to_string(&input).unwrap(),
			expected_fmt: std::fs::read_to_string(path.join("expected.shcl")).unwrap(),
			reads: std::fs::read_to_string(path.join("reads.tsv")).unwrap(),
			expected_diags: std::fs::read_to_string(path.join("expected-diags.txt")).unwrap(),
			write_ops: read_opt("write.ops"),
			expected_write: read_opt("expected-write.shcl"),
			expected_keep: read_opt("expected-keep.shcl"),
			write_bad_ops: read_opt("write-bad.ops"),
			schema: read_opt("schema.shcl"),
			expected_validate: read_opt("expected-validate.txt"),
			layers,
			merge_sets: read_opt("merge.sets"),
			expected_merged: read_opt("expected-merged.shcl"),
			init_schema: read_opt("init-schema.shcl"),
			expected_init: read_opt("expected-init.shcl"),
			expected_migrate: read_opt("expected-migrate.shcl"),
			expected_migrate_diags: read_opt("expected-migrate-diags.txt"),
		});
	}
	cases.sort_by(|a, b| a.name.cmp(&b.name));
	assert!(
		!cases.is_empty(),
		"no corpus cases found under {}",
		dir.display()
	);
	cases
}

/// Cases failed so far, and how many of the corpus tests have finished.
struct Tally {
	done: usize,
	failed: BTreeSet<String>,
}

static TALLY: Mutex<Tally> = Mutex::new(Tally {
	done: 0,
	failed: BTreeSet::new(),
});

/// Runs `check` on every case, going on past one that fails, then fails the
/// test with the names of those that did. The corpus test to finish last
/// prints one status line per case, failed if any corpus test failed it.
fn each_case(check: impl Fn(&Case)) {
	let cases = load_cases();
	let mut failed = Vec::new();
	for case in &cases {
		if std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| check(case))).is_err() {
			failed.push(case.name.clone());
		}
	}
	// Counted off this file, so a new corpus test cannot be left out.
	let tests = include_str!("conformance.rs")
		.matches("\teach_case(|case| {")
		.count();
	let mut tally = TALLY.lock().unwrap_or_else(|e| e.into_inner());
	tally.done += 1;
	tally.failed.extend(failed.iter().cloned());
	if tally.done == tests {
		let _hold = std::io::stderr().lock();
		for case in &cases {
			let status = if tally.failed.contains(&case.name) {
				"FAIL"
			} else {
				"PASS"
			};
			common::status_line(status, &case.id, &format!("corpus/{}", case.name));
		}
	}
	drop(tally);
	assert!(
		failed.is_empty(),
		"{} case(s) failed: {}",
		failed.len(),
		failed.join(", ")
	);
}

/// A `duration[@UNIT]` or `size[@UNIT][+decimal]` row type, split: the read,
/// the unit a bare number takes, and whether KB to TB are powers of 1000.
fn unit_type(kind: &str) -> (&str, Option<&str>, bool) {
	let (rest, decimal) = match kind.strip_suffix("+decimal") {
		Some(r) => (r, true),
		None => (kind, false),
	};
	match rest.split_once('@') {
		Some((base, unit)) => (base, Some(unit), decimal),
		None => (rest, None, decimal),
	}
}

fn doc_for(case: &Case, level: Strictness) -> Document {
	Document::parse_with(&case.input, level).unwrap_or_else(|e| {
		panic!(
			"{}: load failed at {:?} but reads.tsv has reads there: {}",
			case.name, level, e
		)
	})
}

// A fixture compared two notes made on the real clock, and failed when the
// second came a second later (2026101912125490). Same check in every runner.
#[test]
fn the_clock_is_pinned_for_every_test() {
	let _id = test_id("de5g4");
	let mut doc = Document::parse("a: x\n");
	assert_eq!(doc.set_int_default("a", 1), shcl::SetStatus::Ok);
	assert_eq!(
		std::env::var("SHCL_TEST_CLOCK").as_deref(),
		Ok("2026-10-04 00:15:00 -420 PDT")
	);
	assert!(
		doc.to_canonical()
			.contains(", 2026-10-04 00:15:00 PDT: not an int\n"),
		"{}",
		doc.to_canonical()
	);
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn canonical_format_matches_expected() {
	let _id = test_id("d9tnm");
	each_case(|case| {
		let got = Document::parse(&case.input).to_canonical();
		assert_eq!(
			got, case.expected_fmt,
			"{}: canonical output differs from expected.shcl",
			case.name
		);
		// The formatter must be a fixpoint: canonicalizing its own output changes nothing.
		let again = Document::parse(&got).to_canonical();
		assert_eq!(again, got, "{}: formatter is not idempotent", case.name);
	});
}

/// The load diagnostics of `text` at Standard, written the way `check` prints
/// them: one line per diagnostic, then the summary.
fn diag_text(text: &str) -> String {
	let doc = Document::parse(text);
	let diags = doc.diagnostics();
	let mut got = String::new();
	for d in diags {
		got.push_str(&format!("line {}: {:?}: {}\n", d.line, d.severity, d.code));
	}
	let errors = diags
		.iter()
		.filter(|d| d.severity == shcl::Severity::Error)
		.count();
	if errors > 0 {
		got.push_str(&format!(
			"failed: {} diagnostic(s), {} error(s)\n",
			diags.len(),
			errors
		));
	} else {
		got.push_str(&format!("ok ({} diagnostic(s))\n", diags.len()));
	}
	got
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn diagnostics_match_expected() {
	let _id = test_id("da8s1");
	// Pins count, line, severity, and stable code per case - the same shape
	// `check` prints to stdout at Standard (its cross-binding contract).
	each_case(|case| {
		let got = diag_text(&case.input);
		assert_eq!(
			got, case.expected_diags,
			"{}: diagnostics differ from expected-diags.txt",
			case.name
		);
	});
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn validation_matches_expected() {
	let _id = test_id("da9w1");
	// Schema dimension: golden = the exact `check --schema` stdout at Standard
	// (doc parse diags, then validation diags, then the summary). A schema that
	// does not load cleanly is a single V099, mirroring the CLI. It comes from
	// validate() itself, and load_and_validate has to give the same list, so
	// every entry point is held to the one golden.
	each_case(|case| {
		let (schema_text, want) = match (&case.schema, &case.expected_validate) {
			(Some(s), Some(w)) => (s, w),
			(None, None) => return,
			_ => panic!(
				"{}: schema.shcl and expected-validate.txt must come as a pair",
				case.name
			),
		};
		let doc = Document::parse(&case.input);
		let mut diags: Vec<shcl::Diagnostic> = doc.diagnostics().to_vec();
		let sdoc = Document::parse(schema_text);
		diags.extend(doc.validate(&sdoc));
		if !sdoc
			.diagnostics()
			.iter()
			.any(|d| d.severity == shcl::Severity::Error)
		{
			shcl::suppress_declared_repeats(&sdoc, &mut diags);
			shcl::suppress_declared_reopens(&sdoc, &mut diags);
		}
		let mut got = String::new();
		for d in &diags {
			got.push_str(&format!("line {}: {:?}: {}\n", d.line, d.severity, d.code));
		}
		let one_shot =
			Document::load_and_validate(&case.input, schema_text, Strictness::Standard).unwrap();
		let mut lv = String::new();
		for d in one_shot.diagnostics() {
			lv.push_str(&format!("line {}: {:?}: {}\n", d.line, d.severity, d.code));
		}
		assert_eq!(
			lv, got,
			"{}: load_and_validate disagrees with parse then validate",
			case.name
		);
		let errors = diags
			.iter()
			.filter(|d| d.severity == shcl::Severity::Error)
			.count();
		if errors > 0 {
			got.push_str(&format!(
				"failed: {} diagnostic(s), {} error(s)\n",
				diags.len(),
				errors
			));
		} else {
			got.push_str(&format!("ok ({} diagnostic(s))\n", diags.len()));
		}
		assert_eq!(
			got, *want,
			"{}: validation output differs from expected-validate.txt",
			case.name
		);
	});
}

#[test]
fn convenience_tier_falls_back_only_on_good() {
	let _id = test_id("da6yp");
	// The get-tier value survives only on Good; Empty/BadType/NotFound all fall
	// back to the call-site default, so a real zero can't be faked. This pins the
	// semantic every port's *Or/get_*(default=) mirrors.
	let doc = Document::parse(
		"a: 42\nb: not-a-number\ne:\narr: [1, 2, 3]\nblk:\n\t```html\n\thi\n\t```\n",
	);
	assert_eq!(doc.get_int("a").unwrap_or(9), 42); // Good
	assert_eq!(doc.get_int("b").unwrap_or(9), 9); // BadType
	assert_eq!(doc.get_int("e").unwrap_or(9), 9); // Empty still falls back
	assert_eq!(doc.get_int("missing").unwrap_or(9), 9); // NotFound
	assert_eq!(doc.get_int_array("arr").unwrap_or(vec![7]), vec![1, 2, 3]);
	assert_eq!(doc.get_int_array("missing").unwrap_or(vec![7]), vec![7]);
	// Same reads under the cross-binding spelling: `_or` means "with a
	// fallback" everywhere, so a routine ported between two bindings cannot
	// keep the call name while changing which tier it uses.
	assert_eq!(doc.get_int_or("a", 9), 42);
	assert_eq!(doc.get_int_or("b", 9), 9);
	assert_eq!(doc.get_int_or("e", 9), 9);
	assert_eq!(doc.get_int_or("missing", 9), 9);
	assert_eq!(doc.get_int_array_or("arr", vec![7]), vec![1, 2, 3]);
	assert_eq!(doc.get_int_array_or("missing", vec![7]), vec![7]);
	assert_eq!(doc.get_string_or("missing", "fb".to_string()), "fb");
	// The raw block's info-string was the one typed read with no convenience
	// tier, so it alone forced a caller down to the status tier.
	assert_eq!(doc.get_raw_info("blk").unwrap(), "html");
	assert_eq!(doc.get_raw_info_or("blk", "fb".to_string()), "html");
	assert_eq!(doc.get_raw_info_or("missing", "fb".to_string()), "fb");
	// ok() and the convenience tier deliberately disagree on an explicitly
	// emptied field: one asks whether the author spoke for it, the other whether
	// there is a usable value.
	assert!(doc.read_int("e").ok());
	assert!(!doc.read_int("missing").ok());
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn reads_match_expected() {
	let _id = test_id("d9tnn");
	each_case(|case| {
		for (n, line) in case.reads.lines().enumerate() {
			if n == 0 || line.trim().is_empty() {
				continue; // header
			}
			let cols: Vec<&str> = line.split('\t').collect();
			assert!(
				cols.len() >= 4,
				"{}: reads.tsv line {} too short",
				case.name,
				n + 1
			);
			let (query, kind, expected, status) = (cols[0], cols[1], cols[2], cols[3]);
			let level = parse_level(cols.get(4).copied());
			let at = format!(
				"{}: reads.tsv line {} ({} {})",
				case.name,
				n + 1,
				query,
				kind
			);

			if kind == "load" {
				let ok = Document::parse_with(&case.input, level).is_ok();
				let want = match expected {
					"ok" => true,
					"fail" => false,
					other => panic!("{}: bad load expectation '{}'", at, other),
				};
				assert_eq!(ok, want, "{}: load outcome", at);
				continue;
			}

			let doc = doc_for(case, level);
			if kind == "schema" {
				let got = schema_ref(&case.input).unwrap_or_else(|| "-".to_string());
				assert_eq!(got, expected, "{}: schema", at);
				continue;
			}
			if kind == "lost" {
				let want: usize = expected
					.parse()
					.unwrap_or_else(|_| panic!("{}: bad lost count", at));
				assert_eq!(doc.lost_count(), want, "{}", at);
				continue;
			}
			if kind == "count" {
				let want: usize = expected
					.parse()
					.unwrap_or_else(|_| panic!("{}: bad count", at));
				assert_eq!(doc.count(query), want, "{}", at);
				// A status other than `-` pins the read_ twin too.
				if status != "-" {
					let r = doc.read_count(query);
					assert_eq!(
						(r.value, r.status.to_string().as_str()),
						(want, status),
						"{}",
						at
					);
				}
				continue;
			}
			if kind == "instances" {
				let got = doc.instances(query).join("|");
				assert_eq!(got, expected, "{}", at);
				if status != "-" {
					let r = doc.read_instances(query);
					assert_eq!(
						(r.value.join("|"), r.status.to_string()),
						(got, status.to_string()),
						"{}",
						at
					);
				}
				continue;
			}
			if kind == "children" {
				let got = doc.children(query).join("|");
				assert_eq!(got, expected, "{}", at);
				if status != "-" {
					let r = doc.read_children(query);
					assert_eq!(
						(r.value.join("|"), r.status.to_string()),
						(got, status.to_string()),
						"{}",
						at
					);
				}
				continue;
			}
			if kind == "paths" {
				let got = doc.paths().join("|");
				assert_eq!(got, expected, "{}", at);
				continue;
			}
			if kind == "instance_paths" {
				let got = doc.instance_paths().join("|");
				assert_eq!(got, expected, "{}", at);
				continue;
			}
			if kind == "comments" {
				let got = doc.comments(query).join("|");
				assert_eq!(got, expected, "{}", at);
				// A status other than `-` pins read_comments too.
				if status != "-" {
					let r = doc.read_comments(query);
					assert_eq!(
						(r.value.join("|"), r.status.to_string()),
						(got, status.to_string()),
						"{}",
						at
					);
				}
				continue;
			}

			let (got_value, got_status, got_slots): (String, shcl::Status, Vec<shcl::Status>) =
				match kind {
					"int" => {
						let r = doc.read_int(query);
						(r.value.to_string(), r.status, r.slots)
					}
					"float" => {
						let r = doc.read_float(query);
						(shcl::format_float(r.value), r.status, r.slots)
					}
					"bool" => {
						let r = doc.read_bool(query);
						(r.value.to_string(), r.status, r.slots)
					}
					"datetime" => {
						let r = doc.read_datetime(query);
						(r.value.to_string(), r.status, r.slots)
					}
					"string" => {
						let r = doc.read_string(query);
						(tsv_escape(&r.value), r.status, r.slots)
					}
					"raw" => {
						let r = doc.read_raw(query);
						(tsv_escape(&r.value), r.status, r.slots)
					}
					"rawinfo" => {
						let r = doc.read_raw_info(query);
						(tsv_escape(&r.value), r.status, r.slots)
					}
					k if k.starts_with("duration") || k.starts_with("size") => {
						let (base, unit, decimal) = unit_type(k);
						if base == "duration" {
							let u = unit
								.map(|u| DurationUnit::from_spelling(u).expect("duration unit"));
							let r = doc.read_duration(query, u);
							(r.value.as_millis().to_string(), r.status, r.slots)
						} else {
							let u = unit.map(|u| SizeUnit::from_spelling(u).expect("size unit"));
							let r = doc.read_size(query, u, decimal);
							(r.value.to_string(), r.status, r.slots)
						}
					}
					"int[]" => {
						let r = doc.read_int_array(query);
						(
							r.value
								.iter()
								.map(|v| v.to_string())
								.collect::<Vec<_>>()
								.join("|"),
							r.status,
							r.slots,
						)
					}
					"float[]" => {
						let r = doc.read_float_array(query);
						(
							r.value
								.iter()
								.map(|v| shcl::format_float(*v))
								.collect::<Vec<_>>()
								.join("|"),
							r.status,
							r.slots,
						)
					}
					"bool[]" => {
						let r = doc.read_bool_array(query);
						(
							r.value
								.iter()
								.map(|v| v.to_string())
								.collect::<Vec<_>>()
								.join("|"),
							r.status,
							r.slots,
						)
					}
					"datetime[]" => {
						let r = doc.read_datetime_array(query);
						(
							r.value
								.iter()
								.map(|v| v.to_string())
								.collect::<Vec<_>>()
								.join("|"),
							r.status,
							r.slots,
						)
					}
					"string[]" => {
						let r = doc.read_string_array(query);
						(
							r.value
								.iter()
								.map(|v| tsv_escape(v))
								.collect::<Vec<_>>()
								.join("|"),
							r.status,
							r.slots,
						)
					}
					other => panic!("{}: unknown type '{}'", at, other),
				};
			assert_eq!(format!("{:?}", got_status), status, "{}: status", at);
			if expected != "-" {
				assert_eq!(got_value, expected, "{}: value", at);
			}
			// Optional 6th column: per-slot statuses, |-joined (needs col 5 set).
			if let Some(want_slots) = cols.get(5) {
				let got = got_slots
					.iter()
					.map(|s| format!("{:?}", s))
					.collect::<Vec<_>>()
					.join("|");
				assert_eq!(&got, want_slots, "{}: slots", at);
			}
		}
	});
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn write_ops_match_expected() {
	let _id = test_id("da6qe");
	each_case(|case| {
		let (ops, want, keep) = match (&case.write_ops, &case.expected_write, &case.expected_keep) {
			(Some(o), Some(w), Some(k)) => (o, w, k),
			(None, None, None) => return,
			_ => panic!(
				"{}: write.ops, expected-write.shcl and expected-keep.shcl come together",
				case.name
			),
		};
		// Base doc loads at Standard; ops build/edit it via the library Writer.
		// The one that keeps lines is the same document.
		let mut doc = Document::parse(&case.input);
		let mut kept = Document::parse_keep_lines(&case.input, Strictness::Standard).unwrap();
		for (n, line) in ops.lines().enumerate() {
			if is_blank_op(line) || is_comment_op(line) {
				continue;
			}
			let at = format!("{}: write.ops line {}", case.name, n + 1);
			apply_op(&mut doc, line, &at);
			apply_op(&mut kept, line, &at);
		}
		let got = doc.to_canonical();
		let (text, lines) = kept.to_text_keep_lines().unwrap();
		assert_eq!(
			&text, keep,
			"{}: output differs from expected-keep.shcl",
			case.name
		);
		assert!(
			lines || text == got,
			"{}: a save that kept no lines is not canonical",
			case.name
		);
		assert_eq!(
			Document::parse(&text).to_canonical(),
			got,
			"{}: expected-keep.shcl reloads as another document",
			case.name
		);
		assert_eq!(
			&got, want,
			"{}: writer output differs from expected-write.shcl",
			case.name
		);
		// The written doc must be a formatter fixpoint like any canonical output.
		let again = Document::parse(&got).to_canonical();
		assert_eq!(
			again, got,
			"{}: written output is not a fmt fixpoint",
			case.name
		);
	});
}

/// One row of placement.txt: a text, the edits made to it in file order, and
/// what the saves must write after them.
struct PlacementRow {
	name: String,
	before: String,
	edits: Vec<(String, String)>,
	expected: String,
	keep: Option<String>,
}

/// A section's lines as text: trailing blank lines dropped, so rows can be
/// spaced apart, and a newline after each line left.
fn placement_text(lines: &[&str]) -> String {
	let end = lines
		.iter()
		.rposition(|l| !l.is_empty())
		.map_or(0, |i| i + 1);
	lines[..end].iter().map(|l| format!("{l}\n")).collect()
}

fn placement_rows() -> Vec<PlacementRow> {
	let path = corpus_dir().join("placement.txt");
	let text =
		std::fs::read_to_string(&path).unwrap_or_else(|e| panic!("{}: {}", path.display(), e));
	let mut rows: Vec<PlacementRow> = Vec::new();
	let mut section: Option<(String, Vec<&str>)> = None;
	let flush = |rows: &mut Vec<PlacementRow>, section: Option<(String, Vec<&str>)>| {
		let Some((kind, lines)) = section else {
			return;
		};
		let row = rows
			.last_mut()
			.expect("placement.txt: a section before the first row");
		let body = placement_text(&lines);
		match kind.as_str() {
			"before" => row.before = body,
			"ops" | "merge" => row.edits.push((kind, body)),
			"expected" => row.expected = body,
			"keep" => row.keep = Some(body),
			other => panic!("placement.txt: {}: unknown section '{}'", row.name, other),
		}
	};
	for line in text.lines() {
		let Some(marker) = line.strip_prefix(":: ") else {
			if let Some((_, lines)) = section.as_mut() {
				lines.push(line);
			}
			continue;
		};
		flush(&mut rows, section.take());
		if let Some(name) = marker.strip_prefix("row ") {
			rows.push(PlacementRow {
				name: name.to_string(),
				before: String::new(),
				edits: Vec::new(),
				expected: String::new(),
				keep: None,
			});
		} else {
			section = Some((marker.to_string(), Vec::new()));
		}
	}
	flush(&mut rows, section);
	assert!(!rows.is_empty(), "placement.txt: no rows");
	rows
}

/// Every past case of a comment an edit put in the wrong place, as a fixed
/// text (2026110616475903).
#[test]
fn placement_table_rows_match() {
	let _id = test_id("df4g0");
	let mut failed = Vec::new();
	for row in placement_rows() {
		let check = || {
			let merges = row.edits.iter().any(|(kind, _)| kind == "merge");
			assert!(
				!(merges && row.keep.is_some()),
				"{}: a merge row has no keep text",
				row.name
			);
			let mut doc = Document::parse(&row.before);
			let mut kept = Document::parse_keep_lines(&row.before, Strictness::Standard)
				.unwrap_or_else(|e| e.document);
			for (kind, body) in &row.edits {
				if kind == "merge" {
					doc.merge(&Document::parse(body));
					continue;
				}
				for (n, line) in body.lines().enumerate() {
					if is_blank_op(line) || is_comment_op(line) {
						continue;
					}
					let at = format!("{}: op {}", row.name, n + 1);
					apply_op(&mut doc, line, &at);
					apply_op(&mut kept, line, &at);
				}
			}
			let got = doc.to_canonical();
			assert_eq!(got, row.expected, "{}: canonical text", row.name);
			assert_eq!(
				Document::parse(&got).to_canonical(),
				got,
				"{}: expected text is not a fmt fixpoint",
				row.name
			);
			if let Some(want) = &row.keep {
				assert_eq!(
					&kept.to_text_keep_lines().unwrap().0,
					want,
					"{}: kept text",
					row.name
				);
			}
		};
		if std::panic::catch_unwind(std::panic::AssertUnwindSafe(check)).is_err() {
			failed.push(row.name.clone());
		}
	}
	assert!(
		failed.is_empty(),
		"{} row(s) failed: {}",
		failed.len(),
		failed.join(", ")
	);
}

/// A comment on a line that folds into an earlier field is that field's, from a load, a merge and an upgrade, though a blank sits above the field (2026122412513590). Same fixture in every runner.
#[test]
fn a_folded_line_keeps_its_comment() {
	let _id = test_id("dh2ms");
	let text = "a: 1\n\nsrv:\n\tport: 80\n# extra\nsrv:\n\ttls: true\n";
	let doc = Document::parse(text);
	assert_eq!(doc.comments("srv"), ["# extra"]);
	assert!(doc.to_canonical().contains("a: 1\n\n# extra\nsrv:\n"));
	let mut base = Document::parse("a: 1\n\nsrv:\n\tport: 80\n");
	base.merge(&Document::parse("# extra\nsrv:\n\ttls: true\n"));
	assert_eq!(base.comments("srv"), ["# extra"]);
	let old = text.replace("a: 1", "a: 1, 2");
	let up = upgrade(&old, Some("2.0"), false);
	assert_eq!(
		Document::parse(&up.text).comments("srv"),
		["# extra"],
		"{}",
		up.text
	);
	// 2 of them in turns, each with a comment (2026122419225984).
	let turns = "z: 1, 2\na: 1\nb: 2\na: 1\n# c1\n\n# c2\nb: 2\n";
	let up = Document::parse(&upgrade(turns, Some("2.0"), false).text);
	assert_eq!(up.comments("b"), ["# c2"], "{}", up.to_canonical());
}

/// A comment between a header and its raw block is the field's right after the load, and is written right above the header (2026122420095423). Same fixture in every runner.
#[test]
fn a_comment_above_a_raw_block_is_its_fields() {
	let _id = test_id("dh2vb");
	let doc = Document::parse("port: 80\n\nmotd:\n\t# shown\n\t~~~\n\thi\n\t~~~\n");
	assert_eq!(doc.comments("motd"), ["# shown"]);
	assert_eq!(doc.comments("port").len(), 0);
	let got = doc.to_canonical();
	assert!(got.contains("port: 80\n\n# shown\nmotd:\n"), "{got}");
}

/// A field set under a section's last comment and removed after a save leaves the comment, when a blank sets it off (2026122423582727). The blank that ends a file isn't kept, so the last text's comment goes. Same fixture in every runner.
#[test]
fn a_new_field_leaves_a_set_off_comment() {
	let _id = test_id("dh5bn");
	let texts = [
		"srv:\n\tport: 80\n\t# tls: true\n\ndb: 1\n",
		"srv:\n\tport: 80\n\n\t# tls: true\ndb: 1\n",
		"srv:\n\t# tls: true\n\ndb: 1\n",
		"srv:\n\tport: 80\n\t# tls: true\n\n",
	];
	for (i, text) in texts.iter().enumerate() {
		for note in [false, true] {
			let mut doc = Document::parse_keep_lines(text, Strictness::Standard).unwrap();
			let set = if note {
				doc.set_comment("srv.host", "note")
			} else {
				doc.set_string("srv.host", "x")
			};
			assert_eq!(set, shcl::SetStatus::Ok);
			let (saved, kept) = doc.to_text_keep_lines().unwrap();
			assert!(kept, "{saved}");
			let mut back = Document::parse_keep_lines(&saved, Strictness::Standard).unwrap();
			assert_eq!(back.remove("srv.host"), 1);
			let got = back.to_canonical();
			assert_eq!(got.contains("# tls: true\n"), i < 3, "{text}{saved}{got}");
		}
	}
}

/// A set in a file straight from init changes that line only, though init writes an optional key as a comment between 2 lines of its block (2026122416312715). Same fixture in every runner.
#[test]
fn a_set_in_an_init_file_keeps_its_lines() {
	let _id = test_id("dh2q6");
	let schema = "field: srv.host\n\ttype: string\n\trequired: yes\nfield: srv.size\n\ttype: int\nfield: srv.port\n\ttype: int\n\trequired: yes\n";
	let text = generate(&Document::parse(schema), false).unwrap();
	assert!(text.contains("# srv.size:\n"), "{text}");
	let mut doc = Document::parse_keep_lines(&text, Strictness::Standard).unwrap();
	let _ = doc.set_int("srv.port", 80);
	let want = text.replace("srv.port:\n", "srv.port: 80\n");
	assert_eq!(doc.to_text_keep_lines().unwrap(), (want, true));
}

/// Loaded to keep its lines and saved with no edits, every input is its own
/// text again, byte for byte.
#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn keeping_lines_without_edits_writes_the_input() {
	let _id = test_id("dd3t8");
	each_case(|case| {
		let doc = Document::parse_keep_lines(&case.input, Strictness::Standard)
			.unwrap_or_else(|e| e.document);
		// A newer format's text call refuses, as its save does.
		if doc.newer_format() {
			assert_eq!(
				doc.to_text_keep_lines(),
				Err(SaveError::TooNew {
					path: String::new()
				}),
				"{}: a newer format's text call gave text",
				case.name
			);
			return;
		}
		let (kept, all) = doc.to_text_keep_lines().unwrap();
		assert!(
			all && only_the_stamp_differs(&case.input, &kept),
			"{}: an unedited save changed more than the stamp: {:?}",
			case.name,
			kept
		);
	});
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn layered_merge_matches_expected() {
	let _id = test_id("dab71");
	// Layered-load dimension: fold the layer files (lowest first) and input.shcl
	// (highest file layer) via the library `merge`, apply the `path=value`
	// overrides as the top layer, and match the golden merged canonical.
	each_case(|case| {
		let Some(want) = &case.expected_merged else {
			return;
		};
		// Ordered lowest -> highest: the layer*.shcl files, then input.shcl.
		let mut texts: Vec<&str> = case.layers.iter().map(|s| s.as_str()).collect();
		texts.push(&case.input);
		let mut doc = Document::parse(texts[0]);
		for t in &texts[1..] {
			doc.merge(&Document::parse(t));
		}
		if let Some(sets) = &case.merge_sets {
			for line in sets.lines() {
				if line.is_empty() || line.starts_with('#') {
					continue;
				}
				let (p, v) = line
					.split_once('=')
					.unwrap_or_else(|| panic!("{}: bad merge.sets line: {}", case.name, line));
				assert_eq!(
					doc.set_string(p, v),
					shcl::SetStatus::Ok,
					"{}: merge.set did not apply: {}",
					case.name,
					line
				);
			}
		}
		let got = doc.to_canonical();
		assert_eq!(
			&got, want,
			"{}: merged output differs from expected-merged.shcl",
			case.name
		);
		// Reads answered by the merged document itself, not just its text: a
		// merged arena holds dropped nodes, a rebuilt index and cloned child
		// lists, and only a read walks those. `instances` is left out because it
		// hands back the source spelling, which canonical output may rewrite.
		// Same fixture in every runner.
		let back = Document::parse(&got);
		assert_eq!(doc.paths(), back.paths(), "{}: merged paths", case.name);
		for p in doc.paths() {
			assert_eq!(
				doc.count(&p),
				back.count(&p),
				"{}: merged count {}",
				case.name,
				p
			);
			assert_eq!(
				doc.children(&p),
				back.children(&p),
				"{}: merged children {}",
				case.name,
				p
			);
			let (x, y) = (doc.read_string(&p), back.read_string(&p));
			assert_eq!(
				(x.value, x.status),
				(y.value, y.status),
				"{}: merged read {}",
				case.name,
				p
			);
			let (x, y) = (doc.read_string_array(&p), back.read_string_array(&p));
			assert_eq!(
				(x.value, x.status, x.slots),
				(y.value, y.status, y.slots),
				"{}: merged array read {}",
				case.name,
				p
			);
		}
		// The merged doc must be a formatter fixpoint like any canonical output.
		let again = Document::parse(&got).to_canonical();
		assert_eq!(
			again, got,
			"{}: merged output is not a fmt fixpoint",
			case.name
		);
	});
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn migrate_matches_expected() {
	let _id = test_id("dcmf1");
	// Migration dimension: `migrate` on the input must reproduce the golden
	// byte for byte, and the golden's load diagnostics are pinned beside it,
	// so a rewrite that no longer loads cannot pass. A fmt fixpoint is not
	// required, since migrate keeps the author's layout; the migrate fixpoint
	// is checked next.
	each_case(|case| {
		let (want, want_diags) = match (&case.expected_migrate, &case.expected_migrate_diags) {
			(Some(w), Some(d)) => (w, d),
			(None, None) => return,
			_ => panic!(
				"{}: expected-migrate.shcl and expected-migrate-diags.txt must come as a pair",
				case.name
			),
		};
		let got = migrate(&case.input, Some("2.0")).text;
		assert_eq!(
			&got, want,
			"{}: migrate output differs from expected-migrate.shcl",
			case.name
		);
		assert_eq!(
			&diag_text(&got),
			want_diags,
			"{}: migrated text's diagnostics differ from expected-migrate-diags.txt",
			case.name
		);
	});
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn migrate_is_a_fixpoint() {
	let _id = test_id("dcns5");
	each_case(|case| {
		let once = migrate(&case.input, Some("2.0")).text;
		assert_eq!(
			migrate(&once, Some("2.0")).text,
			once,
			"{}: migrate changes its own output",
			case.name
		);
	});
}

/// The text with line `line` naming this format, indent and line end kept,
/// when that reads as the file's stamp. migrate writes its stamp there when
/// the input names an older format on that line (2026100916475300).
fn stamped_in_place(text: &str, line: usize) -> Option<String> {
	let bom = if text.starts_with('\u{feff}') {
		"\u{feff}"
	} else {
		""
	};
	let mut lines: Vec<String> = text[bom.len()..].split('\n').map(str::to_string).collect();
	let was = lines.get(line.checked_sub(1)?)?.clone();
	let indent = was.len() - was.trim_start_matches([' ', '\t']).len();
	let body = was[indent..].trim_end_matches([' ', '\t', '\r']);
	lines[line - 1] = format!(
		"{}{}{}",
		&was[..indent],
		FORMAT_LINE,
		&was[indent + body.len()..]
	);
	let out = format!("{bom}{}", lines.join("\n"));
	let now = read_format_version(&out);
	(now.status == Status::Good && now.value == FORMAT_MAJOR && now.line == line).then_some(out)
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn migrate_unstamped_is_migrate_without_the_stamp() {
	let _id = test_id("dd2kj");
	// Over every input, not only the migrate cases: the stamp is the one
	// difference, and a file is current exactly when its Format line says so.
	each_case(|case| {
		for from_v2 in [true, false] {
			let full = migrate(&case.input, v2_from(from_v2));
			let bare = migrate_unstamped(&case.input, v2_from(from_v2));
			assert_eq!(
				(bare.current, bare.ambiguous, bare.lost, bare.unfinished),
				(full.current, full.ambiguous, full.lost, full.unfinished),
				"{}: counts differ without the stamp",
				case.name
			);
			assert!(
				!bare.text.contains(FORMAT_LINE_HEAD) || case.input.contains(FORMAT_LINE_HEAD),
				"{}: migrate_unstamped wrote a Format line",
				case.name
			);
			// The stamp's lines end the way most of the input's lines do.
			let crlf = case.input.matches("\r\n").count();
			let eol = if crlf > case.input.matches('\n').count() - crlf {
				"\r\n"
			} else {
				"\n"
			};
			let mut want = bare.text.clone();
			if !full.current && full.text != bare.text {
				let old = read_format_version(&case.input);
				let in_place = (old.status == Status::Good)
					.then(|| stamped_in_place(&bare.text, old.line))
					.flatten();
				let add = in_place.is_none();
				if let Some(t) = in_place {
					want = t;
				}
				let changed = bare.text != case.input;
				if (add || changed) && !want.is_empty() && !want.ends_with('\n') {
					want.push_str(eol);
				}
				if add {
					want.push_str(FORMAT_LINE);
					want.push_str(eol);
				}
				if changed {
					want.push_str(MIGRATED_LINE);
					want.push_str(eol);
				}
			}
			assert_eq!(
				full.text, want,
				"{}: the stamp is not the only difference",
				case.name
			);
			assert_eq!(
				full.current,
				format_version(&case.input).is_some_and(|v| v >= FORMAT_MAJOR),
				"{}: current disagrees with format_version",
				case.name
			);
		}
	});
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn init_generation_matches_expected() {
	let _id = test_id("dab7m");
	// Generation dimension: `generate` on the schema must reproduce the golden
	// starter config, and that output must itself load cleanly.
	each_case(|case| {
		let (schema, want) = match (&case.init_schema, &case.expected_init) {
			(Some(s), Some(w)) => (s, w),
			(None, None) => return,
			_ => panic!(
				"{}: init-schema.shcl and expected-init.shcl must come as a pair",
				case.name
			),
		};
		let got = generate(&Document::parse(schema), false)
			.unwrap_or_else(|_| panic!("{}: init schema has faults", case.name));
		assert_eq!(
			&got, want,
			"{}: init output differs from expected-init.shcl",
			case.name
		);
		// The footer is the only difference the flag makes: everything before
		// it is byte-for-byte what the default run produced.
		let bare = generate(&Document::parse(schema), true)
			.unwrap_or_else(|_| panic!("{}: init schema has faults", case.name));
		assert!(
			!bare.is_empty() && got.starts_with(&bare),
			"{}: --no-banner output is not a prefix of the default",
			case.name
		);
		assert!(
			got[bare.len()..].contains("This config file format is SHCL."),
			"{}: default init output is missing the format footer",
			case.name
		);
		// The generated starter must be valid SHCL, and load without so much as
		// a hint: a starter that hints on its own first lines (H002 from a
		// parent re-opened after another field) teaches a reader to ignore them.
		let doc = Document::parse(&got);
		assert!(
			doc.diagnostics().is_empty(),
			"{}: generated starter does not load cleanly: {:?}",
			case.name,
			doc.diagnostics()
		);
		// And it must satisfy the very schema that produced it - case 026's
		// golden once failed its own schema (repeat lower bound and a
		// materialized wildcard were ignored).
		let sdoc = Document::parse(schema);
		let vs = doc.validate(&sdoc);
		assert!(
			!vs.iter().any(|d| d.severity == shcl::Severity::Error),
			"{}: generated starter fails its own schema: {:?}",
			case.name,
			vs
		);
	});
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn depth_cap_boundary_and_writer() {
	let _id = test_id("dactc");
	// Exactly at the cap: loads clean, formats, and round-trips.
	let segs: Vec<String> = (0..shcl::MAX_DEPTH).map(|i| format!("a{}", i)).collect();
	let at_cap = format!("{}: 1", segs.join("."));
	let doc = Document::parse(&at_cap);
	assert!(doc.diagnostics().is_empty(), "at-cap doc must load clean");
	let out = doc.to_canonical();
	assert_eq!(Document::parse(&out).to_canonical(), out);
	// One past the cap: a single E016, line skipped, strict load fails.
	let over = format!("a.{}: 1", segs.join("."));
	let doc2 = Document::parse(&over);
	assert_eq!(doc2.diagnostics().len(), 1);
	assert_eq!(doc2.diagnostics()[0].code, "E016");
	assert_eq!(doc2.to_canonical(), "## SHCL format 3.0\n");
	// The Writer refuses to create past the cap and stays a no-op.
	let mut w = Document::new();
	let deep_path = format!("a.{}", segs.join("."));
	assert_ne!(
		w.set_int(&deep_path, 1),
		shcl::SetStatus::Ok,
		"a too-deep path is not writable"
	);
	assert!(
		!w.exists("a"),
		"writer must not half-create a too-deep path"
	);
	assert_eq!(w.set_int(&segs.join("."), 2), shcl::SetStatus::Ok);
	assert!(w.exists("a0"), "writer must still create an at-cap path");
}

#[test]
fn parse_limited_caps() {
	let _id = test_id("dc1yg");
	// The caps exist because a document amplifies to many times its byte size
	// in memory, so read_file's byte cap alone cannot bound a load. Same
	// fixture in every runner.
	use shcl::Strictness;
	// Node cap: one E020 at the first line not parsed, the remainder counts
	// as lost, and what parsed before the cap stays readable.
	let text = "a: 1\nb: 2\nc: 3\nd: 4\n";
	let doc = Document::parse_limited(text, Strictness::Standard, 2, 0, 0).unwrap();
	let e020: Vec<_> = doc
		.diagnostics()
		.iter()
		.filter(|d| d.code == "E020")
		.collect();
	assert_eq!(e020.len(), 1, "one E020");
	assert_eq!(e020[0].line, 4);
	assert_eq!(doc.lost_count(), 1);
	assert_eq!(doc.get_int("a"), Ok(1));
	assert!(!doc.exists("d"), "the remainder must not parse");
	// A cap crossed by the document's last content line stops nothing, so
	// nothing reports (2026110613470304; it reported one E020 before).
	let doc = Document::parse_limited("a: 1\nb: 2\nc: 3", Strictness::Standard, 2, 0, 0).unwrap();
	assert_eq!(
		doc.diagnostics()
			.iter()
			.filter(|d| d.code == "E020")
			.count(),
		0
	);
	assert_eq!(doc.lost_count(), 0, "nothing was dropped");
	// One line may overshoot the cap by its own path.
	let doc = Document::parse_limited("x.y.z: 1\n", Strictness::Standard, 1, 0, 0).unwrap();
	assert_eq!(
		doc.diagnostics()
			.iter()
			.filter(|d| d.code == "E020")
			.count(),
		0
	);
	assert_eq!(doc.get_int("x.y.z"), Ok(1));
	// 0 is no cap: identical to parse_with.
	let doc = Document::parse_limited(text, Strictness::Standard, 0, 0, 0).unwrap();
	assert!(doc.diagnostics().is_empty());
	// Element cap, bracket spelling: the whole line is refused, the rest of
	// the document is untouched.
	let doc =
		Document::parse_limited("arr: [1, 2, 3]\nok: 5\n", Strictness::Standard, 0, 2, 0).unwrap();
	let e021: Vec<_> = doc
		.diagnostics()
		.iter()
		.filter(|d| d.code == "E021")
		.collect();
	assert_eq!(e021.len(), 1, "one E021");
	assert_eq!(e021[0].line, 1);
	assert!(!doc.exists("arr"));
	assert_eq!(doc.get_int("ok"), Ok(5));
	assert_eq!(doc.lost_count(), 1);
	// Element cap, stacked spelling: each element line past the cap is refused
	// on its own; the array keeps what fit.
	let doc = Document::parse_limited("arr:\n\t- 1\n\t- 2\n\t- 3\n", Strictness::Standard, 0, 2, 0)
		.unwrap();
	assert_eq!(
		doc.diagnostics()
			.iter()
			.filter(|d| d.code == "E021")
			.count(),
		1
	);
	assert_eq!(doc.get_int_array("arr"), Ok(vec![1, 2]));
	// A malformed array past the cap stayed E019 and kept. Since 2026-10-05
	// the cap wins over a broken value, so this is E021 now: see
	// a_cap_wins_over_a_broken_value.
	// let doc = Document::parse_limited(
	// 	"arr: [1,, 2, 3]\nk: x\n\t- 1\n",
	// 	Strictness::Standard,
	// 	0,
	// 	1,
	// 	0,
	// )
	// .unwrap();
	// let codes: Vec<_> = doc.diagnostics().iter().map(|d| (d.line, d.code)).collect();
	// assert_eq!(codes, vec![(1, "E019"), (3, "E011")]);
	// assert_eq!(doc.lost_count(), 1);
	// assert!(doc.to_canonical().contains("arr: [1,, 2, 3]"));
	// The count the cap judges is the count the array reads back as, spelling
	// by spelling: quoted commas, a backslash (a character, so it shields
	// nothing), the empty array, a quoted Unicode blank (content: only a space
	// or a tab is blank, and bare it is E025). Refused at one under, kept at
	// exact. A quote that never closes made the comma after it split before
	// the value syntax; that line is E017 now and binds nothing. An empty slot
	// is E019 now, and a bare comma E026.
	#[rustfmt::skip]
	let counts: &[(&str, usize)] = &[
		("[1, 2, 3]", 3), ("[\"a, b\", c]", 2), ("[a\\, b, c]", 3), ("[]", 0),
		("[ ]", 0), (" a ", 1), ("[\"\", '']", 2), ("'a\", b'", 1),
		// ("\"open, b", 2),
		("\\", 1), ("[x,\"\u{3000}\"]", 2), ("[x, \"\u{a0}y\"]", 2), ("[80]", 1),
	];
	for &(spelling, n) in counts {
		let text = format!("v: {spelling}\n");
		let doc = Document::parse_limited(&text, Strictness::Standard, 0, n.max(1), 0).unwrap();
		assert!(
			!doc.diagnostics().iter().any(|d| d.code == "E021"),
			"{spelling:?} at cap {n}"
		);
		if n == 0 {
			assert_eq!(doc.get_string_array("v"), Ok(vec![]), "{spelling:?} empty");
		} else {
			assert_eq!(
				doc.get_string_array("v").map(|a| a.len()),
				Ok(n),
				"{spelling:?}"
			);
		}
		if n >= 2 {
			let doc = Document::parse_limited(&text, Strictness::Standard, 0, n - 1, 0).unwrap();
			assert_eq!(doc.lost_count(), 1, "{spelling:?} at cap {}", n - 1);
		}
	}
	// An open quote was judged before the cap and kept the line. Since
	// 2026-10-05 the cap wins: see a_cap_wins_over_a_broken_value.
	// let doc =
	// 	Document::parse_limited("v: [a, \"open, b]\n", Strictness::Standard, 0, 1, 0).unwrap();
	// let codes: Vec<&str> = doc.diagnostics().iter().map(|d| d.code).collect();
	// assert_eq!(codes, ["E017"]);
	// assert_eq!(doc.lost_count(), 0);
	// A fence whose info string splits past the cap is refused with its block,
	// in both spellings, so the body never reads as live lines. Same fixture in
	// every runner. Only a comma with a blank after it splits since 20261006.
	for text in [
		"secrets:\n\t```a, b, c, d\n\tpassword: hunter2\n\t```\nafter: 1\n",
		"secrets: ```a, b, c, d\n\tpassword: hunter2\n\t```\nafter: 1\n",
	] {
		let doc = Document::parse_limited(text, Strictness::Standard, 0, 3, 0).unwrap();
		let codes: Vec<&str> = doc.diagnostics().iter().map(|d| d.code).collect();
		assert_eq!(codes, ["E021"], "{text:?}");
		assert!(!doc.exists("secrets.password"), "{text:?}");
		assert_eq!(doc.get_int("after"), Ok(1), "{text:?}");
		assert_eq!(doc.lost_count(), 1, "{text:?}");
	}
	// Diagnostic cap: the first N are listed and one E022 tail counts the
	// rest. Its severity is Error when any unlisted one was, so a scan of the
	// list for errors still finds one and error_count stays nonzero.
	let bad = "no colon\n".repeat(50);
	let doc = Document::parse_limited(&bad, Strictness::Standard, 0, 0, 10).unwrap();
	assert_eq!(doc.diagnostics().len(), 11);
	assert!(doc.diagnostics()[..10].iter().all(|d| d.code == "E014"));
	let tail = &doc.diagnostics()[10];
	assert_eq!(
		(tail.code, tail.severity, tail.line),
		("E022", shcl::Severity::Error, 0)
	);
	assert_eq!(
		tail.message,
		"diagnostic cap of 10 reached; 40 more not listed, 40 of them errors"
	);
	assert_eq!(doc.error_count(), 11);
	assert!(Document::parse_limited(&bad, Strictness::Strict, 0, 0, 10).is_err());
	// Hints past the cap leave a Hint tail, so a document with no error
	// still loads at Strict.
	let hints = "x: 1\nx: 2\ny: 1\ny: 2\n";
	let doc = Document::parse_limited(hints, Strictness::Strict, 0, 0, 1).unwrap();
	let codes: Vec<(&str, shcl::Severity)> = doc
		.diagnostics()
		.iter()
		.map(|d| (d.code, d.severity))
		.collect();
	assert_eq!(
		codes,
		[
			("H001", shcl::Severity::Hint),
			("E022", shcl::Severity::Hint)
		]
	);
	assert!(
		doc.diagnostics()[1]
			.message
			.ends_with("1 more not listed, 0 of them errors")
	);
	assert_eq!(doc.error_count(), 0);
	// At the cap exactly, nothing is unlisted and there is no tail.
	let doc = Document::parse_limited(hints, Strictness::Standard, 0, 0, 2).unwrap();
	assert_eq!(doc.diagnostics().len(), 2);
	// A cap diagnostic is an error, so a capped Strict load fails - with the
	// parsed part still on the error.
	let err = Document::parse_limited(text, Strictness::Strict, 2, 0, 0).unwrap_err();
	assert_eq!(err.document.get_int("a"), Ok(1));
}

/// Comment lines and kept lines build no node but cost about what one does,
/// so the node cap counts them, and a file of nothing else stops at the cap.
/// E020 goes on the first line not parsed, and a cap crossed with only
/// blanks left stops nothing. Same fixture in every runner.
#[test]
fn the_node_cap_counts_comment_and_kept_lines() {
	let _id = test_id("df003");
	use shcl::Strictness;
	let e020 = |doc: &Document| -> Vec<usize> {
		doc.diagnostics()
			.iter()
			.filter(|d| d.code == "E020")
			.map(|d| d.line)
			.collect()
	};
	// The cap is 3, so the fourth line taken is the one past it, and the
	// parse stops before the fifth.
	for (what, line) in [
		("comment", "# c\n"),
		("kept", "a b\n"),
		("mixed", "# c\na b\n"),
	] {
		let text = line.repeat(1000);
		let lines = text.lines().count();
		let doc = Document::parse_limited(&text, Strictness::Standard, 3, 0, 100).unwrap();
		assert_eq!(e020(&doc), vec![5], "{what}");
		assert_eq!(doc.lost_count(), lines - 4, "{what}");
	}
	// Nodes and held lines share the one count.
	let doc = Document::parse_limited(
		"# c\na: 1\nb b\nc: 3\nd: 4\n",
		Strictness::Standard,
		3,
		0,
		0,
	)
	.unwrap();
	assert_eq!(e020(&doc), vec![5]);
	assert_eq!(doc.get_int("c"), Ok(3));
	// The comment that crosses it on the last line loads, and Strict takes it.
	let text = "a: 1\n# b\n# c\n\n\n";
	let doc = Document::parse_limited(text, Strictness::Standard, 2, 0, 0).unwrap();
	assert!(doc.diagnostics().is_empty());
	assert!(Document::parse_limited(text, Strictness::Strict, 2, 0, 0).is_ok());
	// The overshoot line stays, and the next one is the first not parsed.
	let doc = Document::parse_limited("x.y.z: 1\nw: 2\n", Strictness::Standard, 1, 0, 0).unwrap();
	assert_eq!(e020(&doc), vec![2]);
	assert_eq!(doc.get_int("x.y.z"), Ok(1));
	assert_eq!(doc.lost_count(), 1);
}

/// An item or a line past the caller's element cap is E021 and dropped, even
/// when its value is broken: the cap wins over a value fault. A fault in the
/// path or the name still comes first, and a broken item within the cap is
/// still kept. Same fixture in every runner.
#[test]
fn a_cap_wins_over_a_broken_value() {
	let _id = test_id("ddj1c");
	use shcl::Strictness;
	let codes = |text: &str, cap: usize| {
		let doc = Document::parse_limited(text, Strictness::Standard, 0, cap, 0).unwrap();
		let c: Vec<(usize, &'static str)> =
			doc.diagnostics().iter().map(|d| (d.line, d.code)).collect();
		(c, doc.lost_count(), doc.to_canonical())
	};
	// Bracket arrays: an empty slot, an open quote, no closing bracket, text
	// after it. Each is E021 at a cap below its length, and its own code at a
	// cap that fits.
	for (text, own) in [
		("arr: [1,, 2, 3]\n", "E019"),
		("arr: [a, \"open, b]\n", "E017"),
		("arr: [a, b, c\n", "E019"),
		("arr: [a, b] c\n", "E019"),
		("arr: [a, b c, d]\n", "E025"),
	] {
		let (c, lost, out) = codes(text, 1);
		assert_eq!(c, vec![(1, "E021")], "{text:?}");
		assert_eq!(lost, 1, "{text:?}");
		assert!(!out.contains("arr"), "{text:?}");
		let (c, lost, _) = codes(text, 9);
		assert_eq!(c, vec![(1, own)], "{text:?} under the cap");
		assert_eq!(lost, 0, "{text:?} under the cap");
	}
	// A bare comma outside brackets counts its pieces the same way.
	assert_eq!(codes("a: x, y, z\n", 2).0, vec![(1, "E021")]);
	assert_eq!(codes("a: x, y, z\n", 3).0, vec![(1, "E026")]);
	// A stacked item past the cap is dropped whatever it holds; within the
	// cap a broken one is kept and the list loads around it.
	let (c, lost, out) = codes("x:\n\t- a\n\t- b\n\t- \"open\n\t- c d\nz: 1\n", 2);
	assert_eq!(c, vec![(4, "E021"), (5, "E021")]);
	assert_eq!(lost, 2);
	assert_eq!(out, "x:\n\t- a\n\t- b\nz: 1\n## SHCL format 3.0\n");
	let (c, lost, out) = codes("x:\n\t- a\n\t- \"open\n\t- b\n", 2);
	assert_eq!(c, vec![(3, "E017")]);
	assert_eq!(lost, 0);
	assert!(out.contains("- \"open"), "{out:?}");
	// An element under a field with a value is E011, cap or not.
	assert_eq!(codes("k: x\n\t- 1\n", 1).0, vec![(2, "E011")]);
	// The path and the name are judged first.
	assert_eq!(codes("404: [a, b, c]\n", 1).0, vec![(1, "E014")]);
}

#[test]
fn no_colon_repair_stays_narrow() {
	let _id = test_id("ddj7n");
	// Only one clean name or path with no colon is repaired (E015), a bad
	// bare name like 404 included. Anything with a blank in a bare name could
	// be a name or a name and a value, so it is E014 and kept as written.
	for (line, quoted) in [
		("square-miles 300", "\"square-miles 300\""),
		("this is ! not parseable", "\"this is ! not parseable\""),
		("user name", "\"user name\""),
		("user\tname", "\"user◉TAB◉name\""),
		("a.b c", "a.\"b c\""),
	] {
		let doc = Document::parse(&format!("k: 1\n{line}\nz: 2\n"));
		let codes: Vec<&str> = doc.diagnostics().iter().map(|d| d.code).collect();
		assert_eq!(codes, ["E014"], "{line:?}");
		assert_eq!(doc.lost_count(), 0, "{line:?}");
		assert_eq!(
			doc.to_canonical(),
			with_stamp(&format!("k: 1\n{line}\nz: 2\n")),
			"{line:?}"
		);
		assert!(!doc.exists(quoted), "{line:?}");
	}
	// The message names where the second word starts, as before chunk A.
	let doc = Document::parse("a:\n\t  square-miles 300\n");
	assert_eq!(
		doc.diagnostics()[0].message,
		"malformed line skipped: unexpected character after the path, at column 17"
	);
	for (line, out) in [
		("404", "\"404\":"),
		("-x", "\"-x\":"),
		("a.9b", "a:\n\t\"9b\":"),
	] {
		let doc = Document::parse(&format!("{line}\n"));
		let codes: Vec<&str> = doc.diagnostics().iter().map(|d| d.code).collect();
		assert_eq!(codes, ["E015"], "{line:?}");
		assert_eq!(
			doc.to_canonical(),
			with_stamp(&format!("{out}\n")),
			"{line:?}"
		);
	}
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn write_bad_ops_are_rejected() {
	let _id = test_id("dacv9");
	// Bad-op dimension: each write-bad.ops line, applied alone to the case
	// input, must be rejected (bad value, bad datetime, or unusable path) and
	// leave the document unchanged.
	// The names-no-op guard below is only worth something while a misspelled
	// op still comes back told apart from an ordinary refusal.
	let mut probe = Document::parse("a: 1\n");
	let e = try_apply_op(&mut probe, "itn\ta\t1").unwrap_err();
	assert!(
		e.starts_with(UNKNOWN_OP),
		"a misspelled op read as a refusal: {}",
		e
	);
	let e = try_apply_op(&mut probe, "int\ta\tx").unwrap_err();
	assert!(
		!e.starts_with(UNKNOWN_OP),
		"a refusal read as a misspelled op: {}",
		e
	);
	each_case(|case| {
		let Some(bad) = &case.write_bad_ops else {
			return;
		};
		for (n, line) in bad.lines().enumerate() {
			if is_blank_op(line) || is_comment_op(line) {
				continue;
			}
			let mut doc = Document::parse(&case.input);
			let before = doc.to_canonical();
			match try_apply_op(&mut doc, line) {
				Ok(()) => panic!(
					"{}: write-bad.ops line {} was accepted: {}",
					case.name,
					n + 1,
					line
				),
				Err(e) => assert!(
					!e.starts_with(UNKNOWN_OP),
					"{}: write-bad.ops line {} names no op: {}",
					case.name,
					n + 1,
					line
				),
			}
			assert_eq!(
				doc.to_canonical(),
				before,
				"{}: write-bad.ops line {} changed the document: {}",
				case.name,
				n + 1,
				line
			);
		}
	});
}

#[test]
fn one_shot_load_and_validate() {
	let _id = test_id("daqvh");
	// One combined diagnostics list (parse first, then validation) and an
	// error predicate, so recover-and-continue can't read as success by
	// accident. Same fixture in every runner.
	let text = ": nope\nport: x\n";
	let schema = "field: port\n\ttype: int\n";
	let doc = shcl::Document::load_and_validate(text, schema, Strictness::Standard).unwrap();
	let codes: Vec<&str> = doc.diagnostics().iter().map(|d| d.code).collect();
	assert_eq!(codes, vec!["E014", "V003"]);
	assert_eq!(doc.error_count(), 2);
	assert_eq!(doc.read_string("port").value, "x"); // doc still usable
	// Commented out 2026-10-08: Strict fails here as it does in parse_with
	// (2026100717500012); strict_fails_the_same_from_every_entry_point has it.
	// // Strict never throws here; the diagnostics are the answer.
	// let strict = shcl::Document::load_and_validate(text, schema, Strictness::Strict);
	// assert!(strict.error_count() >= 2);
	let strict = shcl::Document::load_and_validate(text, schema, Strictness::Strict).unwrap_err();
	assert_eq!(strict.document.error_count(), 2);
	// An empty schema declares nothing and validates nothing.
	let plain = shcl::Document::load_and_validate("a: 1\n", "", Strictness::Standard).unwrap();
	assert_eq!((plain.error_count(), plain.diagnostics().len()), (0, 0));
}

#[test]
fn strict_fails_the_same_from_every_entry_point() {
	let _id = test_id("ddp9w");
	// Strict fails the load on any error diagnostic, from every entry point,
	// with the document inside the error. The file tier and the one-shot gave
	// a plain document where parse_with failed. Same fixture in every runner.
	use shcl::{FileStatus, LoadError};
	let dir = std::env::temp_dir().join(format!("shcl-strictsame-{}", std::process::id()));
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("t.shcl");
	let fs = f.to_str().unwrap();
	let text = ": nope\nport: 1\n";
	std::fs::write(&f, text).unwrap();
	let schema = "field: port\n\ttype: int\n";
	let strict = Strictness::Strict;
	let runs: Vec<(&str, Result<Document, LoadError>)> = vec![
		("parse_with", Document::parse_with(text, strict)),
		(
			"parse_limited",
			Document::parse_limited(text, strict, 0, 0, 0),
		),
		("parse_keep_lines", Document::parse_keep_lines(text, strict)),
		(
			"load_and_validate",
			Document::load_and_validate(text, schema, strict),
		),
		(
			"load_and_validate_with",
			Document::load_and_validate_with(text, &Document::parse(schema), strict),
		),
		(
			"load_file_with",
			Document::load_file_with(fs, strict).map(|r| r.0),
		),
		(
			"load_file_keep_lines",
			Document::load_file_keep_lines(fs, strict).map(|r| r.0),
		),
	];
	for (name, run) in runs {
		let Err(e) = run else {
			panic!("{name}: a strict load with an error came back Ok");
		};
		let codes: Vec<&str> = e.diagnostics.iter().map(|d| d.code).collect();
		assert_eq!(codes, ["E014"], "{name}");
		assert_eq!(
			e.document.get_int("port"),
			Ok(1),
			"{name}: the document comes back"
		);
	}
	// A schema finding is an error in the same list, so it fails the
	// one-shot at Strict too.
	let e = Document::load_and_validate("port: x\n", schema, strict).unwrap_err();
	let codes: Vec<&str> = e.diagnostics.iter().map(|d| d.code).collect();
	assert_eq!(codes, ["V003"]);
	// Below Strict nothing fails, and the file status says HadErrors.
	let standard = Strictness::Standard;
	assert!(Document::parse_with(text, standard).is_ok());
	assert!(Document::parse_limited(text, standard, 0, 0, 0).is_ok());
	assert!(Document::parse_keep_lines(text, standard).is_ok());
	assert_eq!(
		Document::load_and_validate(text, schema, standard)
			.unwrap()
			.error_count(),
		1
	);
	assert_eq!(
		Document::load_file_with(fs, standard).unwrap().1,
		FileStatus::HadErrors
	);
	assert_eq!(
		Document::load_file_keep_lines(fs, standard).unwrap().1,
		FileStatus::HadErrors
	);
	// A file that could not be read has no diagnostics, so Strict gives its
	// status like any other level.
	let none = dir.join("none.shcl");
	let none = none.to_str().unwrap();
	assert_eq!(
		Document::load_file_with(none, strict).unwrap().1,
		FileStatus::NotFound
	);
	assert_eq!(
		Document::load_file_keep_lines(none, strict).unwrap().1,
		FileStatus::NotFound
	);
	let _ = std::fs::remove_dir_all(&dir);
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn load_and_validate_with_matches_the_text_form() {
	let _id = test_id("ddyf0");
	// The parsed-schema form gives what the text form gives: the same
	// combined list and the same strict answer, over every corpus schema at
	// every level, with one schema document reused across the loads. Same
	// fixture in every runner.
	fn answer(r: Result<Document, shcl::LoadError>) -> (bool, String, String) {
		let (failed, doc) = match r {
			Ok(d) => (false, d),
			Err(e) => (true, e.document),
		};
		let mut got = String::new();
		for d in doc.diagnostics() {
			got.push_str(&format!("{}\n", shcl::format_diagnostic(d)));
		}
		(failed, got, doc.to_canonical())
	}
	let levels = [Strictness::Loose, Strictness::Standard, Strictness::Strict];
	let mut compared = 0;
	for case in load_cases() {
		let Some(schema_text) = &case.schema else {
			continue;
		};
		let schema = Document::parse(schema_text);
		for level in levels {
			let want = answer(Document::load_and_validate(&case.input, schema_text, level));
			let got = answer(Document::load_and_validate_with(
				&case.input,
				&schema,
				level,
			));
			assert_eq!(got, want, "{} at {:?}", case.name, level);
			compared += 1;
		}
	}
	assert!(
		compared > 30,
		"only {compared} corpus schema loads compared"
	);
	// A validation error alone fails both at Strict, and a schema that does
	// not load gives both the lone V099.
	let schema = "field: port\n\ttype: int\n";
	for (text, schema) in [
		("port: x\n", schema),
		(": nope\nport: x\n", schema),
		("port: 1\n", "field: \"port\n"),
	] {
		for level in levels {
			let want = answer(Document::load_and_validate(text, schema, level));
			let got = answer(Document::load_and_validate_with(
				text,
				&Document::parse(schema),
				level,
			));
			assert_eq!(got, want, "{text:?} against {schema:?} at {level:?}");
		}
	}
	let e =
		Document::load_and_validate_with("port: x\n", &Document::parse(schema), Strictness::Strict)
			.unwrap_err();
	let codes: Vec<&str> = e.diagnostics.iter().map(|d| d.code).collect();
	assert_eq!(codes, ["V003"]);
	// Only the text form skips an empty schema. An empty schema document
	// declares nothing, so validate() and this call find every field unknown.
	let empty =
		Document::load_and_validate_with("a: 1\n", &Document::parse(""), Strictness::Standard)
			.unwrap();
	let codes: Vec<&str> = empty.diagnostics().iter().map(|d| d.code).collect();
	assert_eq!(codes, ["V001"]);
}

#[test]
fn check_set_path_names_the_failure() {
	let _id = test_id("daqta");
	// The path's half of a setter's status. Same fixture in every runner.
	let doc = Document::parse("a:\n\tb: 1\n");
	use shcl::SetStatus::*;
	assert_eq!(doc.check_set_path("a.b"), Ok);
	assert_eq!(doc.check_set_path("a.new(Boston).x"), Ok); // creatable
	assert_eq!(doc.check_set_path(""), BadPath);
	assert_eq!(doc.check_set_path("a..b"), BadPath);
	assert_eq!(doc.check_set_path("a.b: 2"), ValueInPath);
	assert_eq!(doc.check_set_path("a(*).b"), Wildcard);
	assert_eq!(doc.check_set_path("a(5).b"), NoSuchIndex);
	assert_eq!(doc.check_set_path("nope(0).b"), NoSuchIndex);
	let deep = vec!["d"; 513].join(".");
	assert_eq!(doc.check_set_path(&deep), TooDeep);
	// A literal line break is writable wherever a path can have one: a name
	// emits through the name escaper and a selector value through the value
	// emitter, and both write a break `\n` and read it back as one. The
	// selector was refused while the value emitter still wrote elements in
	// their source spelling and had nothing to escape with. Not corpus-pinnable
	// - an ops line cannot contain a raw newline.
	assert_eq!(doc.check_set_path("a(\"p\nq\").b"), Ok);
	assert_eq!(doc.check_set_path("\"x\ny\".b"), Ok);
	assert_eq!(doc.check_set_path("\"x\\ny\".b"), Ok);
	// The probe never creates: the doc is unchanged after all of the above.
	assert_eq!(doc.count("a"), 1);
	assert_eq!(doc.paths(), vec!["a", "a.b"]);
}

// The values a setter refuses on a path check_set_path passes. Each one here
// is refused, writes nothing, and the path checks Ok. Same fixture in every
// runner. setter_status_names_each_refusal has the status each one gives.
#[test]
fn refused_values_pass_the_path_check() {
	let _id = test_id("ddp7b");
	let text = "ports: [80, 443]\nsec:\n\tx: 1\n";
	let month13 = shcl::ShclDateTime {
		date: Some((2026, 13, 1)),
		..shcl::ShclDateTime::default()
	};
	type Set = Box<dyn Fn(&mut Document) -> shcl::SetStatus>;
	let cases: Vec<(&str, &str, Set)> = vec![
		("NaN float", "f", Box::new(|d| d.set_float("f", f64::NAN))),
		(
			"infinite float",
			"f",
			Box::new(|d| d.set_float("f", f64::INFINITY)),
		),
		(
			"infinite float in an array",
			"f",
			Box::new(|d| d.set_float_array("f", &[1.0, f64::NEG_INFINITY])),
		),
		(
			"month 13",
			"t",
			Box::new(move |d| d.set_datetime("t", &month13)),
		),
		(
			"raw info with #",
			"r",
			Box::new(|d| d.set_raw("r", "body", "sh # x")),
		),
		(
			"raw info with a line break",
			"r",
			Box::new(|d| d.set_raw("r", "body", "sh\nx")),
		),
		(
			"raw body line ending in CR",
			"r",
			Box::new(|d| d.set_raw("r", "a\r\nb", "")),
		),
		(
			"comment with a line break",
			"sec.x",
			Box::new(|d| d.set_comment("sec.x", "a\nb")),
		),
		(
			"literal of two values",
			"l",
			Box::new(|d| d.set_literal("l", "a, b")),
		),
		(
			"literal with an open quote",
			"l",
			Box::new(|d| d.set_literal("l", "\"abc")),
		),
		(
			"literal with a line break",
			"l",
			Box::new(|d| d.set_literal("l", "a\nb")),
		),
		(
			"array on a field with lines under it",
			"sec",
			Box::new(|d| d.set_int_array("sec", &[1, 2])),
		),
		(
			"literal array on a field with lines under it",
			"sec",
			Box::new(|d| d.set_literal("sec", "[1, 2]")),
		),
		// The path check says UnderArray for this one now (2026100907362300),
		// since no value could go there. setter_status_names_each_refusal
		// has it.
		// (
		// 	"field under an array",
		// 	"ports.x",
		// 	Box::new(|d| d.set_int("ports.x", 1)),
		// ),
	];
	for (what, path, set) in &cases {
		let mut doc = Document::parse(text);
		assert_ne!(
			set(&mut doc),
			shcl::SetStatus::Ok,
			"{what}: the setter wrote"
		);
		assert_eq!(doc.check_set_path(path), shcl::SetStatus::Ok, "{what}");
		assert_eq!(
			doc.to_canonical(),
			Document::parse(text).to_canonical(),
			"{what}: wrote something"
		);
	}
}

// Every status a setter gives, in the order every binding numbers them. The
// other three print the same names. Same fixture in every runner.
#[test]
fn setter_status_values_in_order() {
	let _id = test_id("ddq65");
	use shcl::SetStatus::*;
	let all = [
		Ok,
		BadPath,
		ValueInPath,
		Wildcard,
		NoSuchIndex,
		TooDeep,
		Multiple,
		UnderArray,
		HasChildren,
		NotFinite,
		BadDateTime,
		BadRawInfo,
		BadRawBody,
		BadComment,
		NotOneValue,
		NotUtf8,
		OutOfRange,
		NoReadBack,
		RawBlock,
	];
	let names: Vec<String> = all.iter().map(|s| format!("{s:?}")).collect();
	assert_eq!(
		names,
		[
			"Ok",
			"BadPath",
			"ValueInPath",
			"Wildcard",
			"NoSuchIndex",
			"TooDeep",
			"Multiple",
			"UnderArray",
			"HasChildren",
			"NotFinite",
			"BadDateTime",
			"BadRawInfo",
			"BadRawBody",
			"BadComment",
			"NotOneValue",
			"NotUtf8",
			"OutOfRange",
			"NoReadBack",
			"RawBlock",
		]
	);
	for (i, s) in all.iter().enumerate() {
		assert_eq!(*s as usize, i, "{s:?}");
	}
}

// A setter's status names why it wrote nothing. A path reason is the one
// check_set_path gives, and wins over a value reason when both apply, since
// the path is what to fix first; a value reason comes with a path that checks
// Ok. A default form on a path already there writes nothing and gives what
// the plain setter would. Same fixture in every runner. NotUtf8, OutOfRange
// and NoReadBack have no case: a Rust string is always UTF-8, an i64 is in
// range, and no other value is known that fails to read back.
#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn setter_status_names_each_refusal() {
	let _id = test_id("ddq64");
	use shcl::SetStatus::*;
	let text = "a:\n\tb: 1\nports: [80, 443]\nsec:\n\tx: 1\nport: 1\nport: 2\n";
	let month13 = shcl::ShclDateTime {
		date: Some((2026, 13, 1)),
		..shcl::ShclDateTime::default()
	};
	let deep = vec!["d"; 513].join(".");
	type Set = Box<dyn Fn(&mut Document) -> shcl::SetStatus>;
	let cases: Vec<(&str, shcl::SetStatus, Set)> = vec![
		("a.b", Ok, Box::new(|d| d.set_int("a.b", 2))),
		("a.c", Ok, Box::new(|d| d.set_float("a.c", 2.5))),
		("a.b", Ok, Box::new(|d| d.set_int_default("a.b", 9))),
		("", BadPath, Box::new(|d| d.set_int("", 1))),
		("a..b", BadPath, Box::new(|d| d.set_string("a..b", "v"))),
		("a.b: 2", ValueInPath, Box::new(|d| d.set_int("a.b: 2", 1))),
		("a(*).b", Wildcard, Box::new(|d| d.set_int("a(*).b", 1))),
		("a(5).b", NoSuchIndex, Box::new(|d| d.set_int("a(5).b", 1))),
		(
			&deep,
			TooDeep,
			Box::new(|d| d.set_int(&vec!["d"; 513].join("."), 1)),
		),
		("port", Multiple, Box::new(|d| d.set_int("port", 9))),
		("ports.x", UnderArray, Box::new(|d| d.set_int("ports.x", 1))),
		(
			"ports.x.y",
			UnderArray,
			Box::new(|d| d.set_int("ports.x.y", 1)),
		),
		(
			"ports.x",
			UnderArray,
			Box::new(|d| d.set_comment("ports.x", "c")),
		),
		(
			"ports.x",
			UnderArray,
			Box::new(|d| d.set_int_default("ports.x", 1)),
		),
		(
			"sec",
			HasChildren,
			Box::new(|d| d.set_int_array("sec", &[1, 2])),
		),
		(
			"sec",
			HasChildren,
			Box::new(|d| d.set_string_array("sec", &["v"])),
		),
		(
			"sec",
			HasChildren,
			Box::new(|d| d.set_literal("sec", "[1, 2]")),
		),
		("f", NotFinite, Box::new(|d| d.set_float("f", f64::NAN))),
		(
			"f",
			NotFinite,
			Box::new(|d| d.set_float_array("f", &[1.0, f64::INFINITY])),
		),
		(
			"a.b",
			NotFinite,
			Box::new(|d| d.set_float_default("a.b", f64::NAN)),
		),
		(
			"t",
			BadDateTime,
			Box::new(move |d| d.set_datetime("t", &month13)),
		),
		(
			"r",
			BadRawInfo,
			Box::new(|d| d.set_raw("r", "body", "sh # x")),
		),
		(
			"r",
			BadRawInfo,
			Box::new(|d| d.set_raw("r", "body", "sh\nx")),
		),
		(
			"a.b",
			BadRawInfo,
			Box::new(|d| d.set_raw_default("a.b", "body", "sh # x")),
		),
		("r", BadRawBody, Box::new(|d| d.set_raw("r", "a\r\nb", ""))),
		(
			"sec.x",
			BadComment,
			Box::new(|d| d.set_comment("sec.x", "a\nb")),
		),
		("l", NotOneValue, Box::new(|d| d.set_literal("l", "a, b"))),
		("l", NotOneValue, Box::new(|d| d.set_literal("l", "\"abc"))),
		("l", NotOneValue, Box::new(|d| d.set_literal("l", "a\nb"))),
		(
			"a.b",
			NotOneValue,
			Box::new(|d| d.set_literal_default("a.b", "a, b")),
		),
		// Both halves wrong: the path's reason.
		(
			"a(*).b",
			Wildcard,
			Box::new(|d| d.set_float("a(*).b", f64::NAN)),
		),
		(
			"ports.x",
			UnderArray,
			Box::new(|d| d.set_literal("ports.x", "a, b")),
		),
		("a..b", BadPath, Box::new(|d| d.set_comment("a..b", "a\nb"))),
		(
			"a(5).b",
			NoSuchIndex,
			Box::new(|d| d.set_raw("a(5).b", "x", "#")),
		),
		(
			"port",
			Multiple,
			Box::new(|d| d.set_int_array("port", &[1])),
		),
		(
			"port",
			Multiple,
			Box::new(|d| d.set_float_default("port", f64::NAN)),
		),
	];
	let path_reasons = [
		BadPath,
		ValueInPath,
		Wildcard,
		NoSuchIndex,
		TooDeep,
		Multiple,
		UnderArray,
	];
	for (path, want, set) in &cases {
		let mut doc = Document::parse(text);
		let before = doc.to_canonical();
		let got = set(&mut doc);
		assert_eq!(got, *want, "{path:?}");
		let checked = Document::parse(text).check_set_path(path);
		if path_reasons.contains(want) {
			assert_eq!(checked, *want, "{path:?}: check_set_path");
		} else {
			assert_eq!(checked, Ok, "{path:?}: check_set_path");
		}
		if got != Ok {
			assert_eq!(doc.to_canonical(), before, "{path:?}: wrote something");
		}
	}
}

// A setter on a path that matches more than one field at any step writes
// nothing and the path checks Multiple, so a write never says true where the
// read after it would say Multiple. An index or value selector picks one.
// Same fixture in every runner.
#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn repeated_path_refuses_a_setter() {
	let _id = test_id("ddp8e");
	let text = "port: 1\nport: 2\nsite: a\n\troot: /x\nsite: b\n\troot: /y\nsec:\n\tk: 1\n\tk: 2\n";
	type Set = Box<dyn Fn(&mut Document) -> shcl::SetStatus>;
	let cases: Vec<(&str, Set)> = vec![
		("port", Box::new(|d| d.set_int("port", 9))),
		("port", Box::new(|d| d.set_string("port", "9"))),
		("port", Box::new(|d| d.set_literal("port", "9"))),
		("port", Box::new(|d| d.set_int_array("port", &[9]))),
		("port", Box::new(|d| d.set_empty("port"))),
		("port", Box::new(|d| d.set_raw("port", "x", ""))),
		("port", Box::new(|d| d.set_comment("port", "c"))),
		("port", Box::new(|d| d.set_int_default("port", 9))),
		("port", Box::new(|d| d.set_literal_default("port", "9"))),
		("site.root", Box::new(|d| d.set_string("site.root", "/z"))),
		("site.new", Box::new(|d| d.set_string("site.new", "v"))),
		(
			"site.new",
			Box::new(|d| d.set_string_default("site.new", "v")),
		),
		("sec.k", Box::new(|d| d.set_int("sec.k", 9))),
		("sec.k.x", Box::new(|d| d.set_int("sec.k.x", 9))),
	];
	for (path, set) in &cases {
		let mut doc = Document::parse(text);
		assert_eq!(set(&mut doc), shcl::SetStatus::Multiple, "{path}");
		assert_eq!(
			doc.check_set_path(path),
			shcl::SetStatus::Multiple,
			"{path}"
		);
		assert_eq!(
			doc.to_canonical(),
			Document::parse(text).to_canonical(),
			"{path}: wrote something"
		);
	}
	let mut doc = Document::parse(text);
	assert_eq!(doc.set_int("port(1)", 9), shcl::SetStatus::Ok);
	assert_eq!(doc.set_string("site(1).root", "/z"), shcl::SetStatus::Ok);
	assert_eq!(doc.set_string("site(a).root", "/w"), shcl::SetStatus::Ok);
	assert_eq!(doc.set_int("sec.k(0)", 7), shcl::SetStatus::Ok);
	assert_eq!(doc.get_int_or("port(0)", 0), 1);
	assert_eq!(doc.get_int_or("port(1)", 0), 9);
	assert_eq!(doc.get_string_or("site(b).root", String::new()), "/z");
	assert_eq!(doc.get_string_or("site(a).root", String::new()), "/w");
	assert_eq!(doc.get_int_or("sec.k(0)", 0), 7);
	// A remove takes every instance it matches, as a read sees them.
	assert_eq!(doc.remove("port"), 2);
	assert_eq!(doc.check_set_path("port"), shcl::SetStatus::Ok);
}

#[test]
fn setters_refuse_a_value_the_reader_refuses() {
	let _id = test_id("dc25t");
	// Each setter is the inverse of its read, so a value with no spelling the
	// reader accepts fails the write and leaves the document alone. Same
	// fixture in every runner.
	use shcl::{ShclDateTime, Zone};
	let mut doc = Document::parse("z: 0\n");
	for v in [f64::INFINITY, f64::NEG_INFINITY, f64::NAN] {
		assert_eq!(doc.set_float("f", v), shcl::SetStatus::NotFinite, "{v}");
		assert_eq!(
			doc.set_float_default("f", v),
			shcl::SetStatus::NotFinite,
			"{v}"
		);
		assert_eq!(
			doc.set_float_array("f", &[1.0, v]),
			shcl::SetStatus::NotFinite,
			"{v}"
		);
		// A default form on a path that is already there writes nothing, and
		// still refuses what the plain setter would.
		assert_eq!(
			doc.set_float_default("z", v),
			shcl::SetStatus::NotFinite,
			"{v}"
		);
		assert_eq!(
			doc.set_float_array_default("z", &[1.0, v]),
			shcl::SetStatus::NotFinite,
			"{v}"
		);
	}
	assert_eq!(doc.set_float("f", 2.5), shcl::SetStatus::Ok);
	assert_eq!(doc.get_float("f"), Ok(2.5));
	assert_eq!(doc.set_float_default("z", 2.5), shcl::SetStatus::Ok);
	assert_eq!(doc.get_float("z"), Ok(0.0));
	let good = |d: Option<(i32, u32, u32)>, t: Option<(u32, u32, Option<u32>)>| ShclDateTime {
		date: d,
		time: t,
		frac: None,
		zone: None,
	};
	let with = |dt: ShclDateTime, frac: Option<&str>, zone: Option<Zone>| ShclDateTime {
		frac: frac.map(str::to_string),
		zone,
		..dt
	};
	let bad = [
		ShclDateTime::default(),                                 // nothing written
		good(Some((2026, 13, 1)), None),                         // month 13
		good(Some((2026, 2, 30)), None),                         // February 30
		good(Some((-1, 1, 1)), None),                            // negative year
		good(None, Some((24, 0, None))),                         // hour 24
		with(good(None, Some((1, 2, None))), Some("5"), None),   // fraction with no seconds
		with(good(None, Some((1, 2, Some(3)))), Some(""), None), // empty fraction
		with(good(None, Some((1, 2, Some(3)))), Some("12345678901"), None), // 11 digits
		with(
			good(None, Some((1, 2, None))),
			None,
			Some(Zone::OffsetMinutes(9999)),
		), // +166:39
		with(good(Some((2026, 1, 1)), None), None, Some(Zone::Utc)), // zone on a date alone
	];
	for dt in &bad {
		assert_eq!(
			doc.set_datetime("d", dt),
			shcl::SetStatus::BadDateTime,
			"{dt}"
		);
		assert_eq!(
			doc.set_datetime_default("d", dt),
			shcl::SetStatus::BadDateTime,
			"{dt}"
		);
		assert_eq!(
			doc.set_datetime_array("d", &[good(Some((2026, 1, 1)), None), dt.clone()]),
			shcl::SetStatus::BadDateTime,
			"{dt}"
		);
		assert_eq!(
			doc.set_datetime_default("z", dt),
			shcl::SetStatus::BadDateTime,
			"{dt}"
		);
		assert_eq!(
			doc.set_datetime_array_default("z", &[good(Some((2026, 1, 1)), None), dt.clone()]),
			shcl::SetStatus::BadDateTime,
			"{dt}"
		);
	}
	let ok = with(
		good(Some((2026, 1, 2)), Some((3, 4, Some(5)))),
		Some("60"),
		Some(Zone::OffsetMinutes(-90)),
	);
	assert_eq!(doc.set_datetime("d", &ok), shcl::SetStatus::Ok);
	assert_eq!(doc.get_datetime("d"), Ok(ok));
	assert_eq!(
		doc.to_canonical(),
		"z: 0\n\nf: 2.5\n\nd: \"2026-01-02T03:04:05.60-01:30\"\n## SHCL format 3.0\n"
	);
}

// A bare value `set_literal` stores counts as quoted when a save quotes it,
// as from every other setter, so the flag reads the same after a reload
// (2026110613470310). Same fixture in every runner.
#[test]
fn set_literal_quoted_flag_survives_a_save() {
	let _id = test_id("df08k");
	let cases = [
		("a", "10:00", true),
		("b", "(5)", true),
		("c", "- 5", true),
		("d", "1 200", true),
		("e", "1,2", true),
		("f", "2026-01-01T10:00", true),
		("g", "abc", false),
		("h", "1,200", false),
		("i", "'x'", true),
	];
	let mut doc = Document::parse("");
	for (path, text, _) in cases {
		assert_eq!(doc.set_literal(path, text), shcl::SetStatus::Ok, "{text:?}");
	}
	assert_eq!(doc.set_literal("j", "[10:00]"), shcl::SetStatus::Ok);
	let back = Document::parse(&doc.to_canonical());
	for (name, d) in [("set", &doc), ("reload", &back)] {
		for (path, text, quoted) in cases {
			assert_eq!(d.read_string(path).quoted, quoted, "{name} {text:?}");
		}
		assert!(d.read_string_array("j").quoted, "{name} [10:00]");
	}
}

// A backtick value is raw text the program decodes itself: read as written,
// with its own flag beside `quoted`. A setter keeps the backticks when the new
// text fits in them, and the writer picks quotes when it does not.
#[test]
fn a_backtick_value_reads_raw_with_its_flag() {
	let _id = test_id("ddhe0");
	let mut doc = Document::parse("c: `#FF8800`\nq: \"x\"\nb: x\na: [`1`, b]\nn: `7`\n");
	let r = doc.read_string("c");
	assert_eq!(
		(r.value.as_str(), r.quoted, r.backtick),
		("#FF8800", true, true)
	);
	let r = doc.read_string("q");
	assert_eq!((r.quoted, r.backtick), (true, false));
	let r = doc.read_string("b");
	assert_eq!((r.quoted, r.backtick), (false, false));
	let r = doc.read_string_array("a");
	assert_eq!((r.value.len(), r.quoted, r.backtick), (2, false, false));
	let r = doc.read_int("n");
	assert_eq!((r.value, r.backtick), (7, true));
	assert_eq!(doc.set_string("c", "#00FF00"), shcl::SetStatus::Ok);
	assert!(doc.read_string("c").backtick);
	assert_eq!(doc.set_string("c", "a`b"), shcl::SetStatus::Ok);
	assert!(!doc.read_string("c").backtick);
	assert!(doc.to_canonical().starts_with("c: \"a`b\"\n"));
}

#[test]
fn a_line_break_in_a_path_writes_and_reads_back() {
	let _id = test_id("dcb7v");
	// Both halves of a path can contain one and write it `◉NEWLINE◉`: a name through the
	// name escaper, a selector value through the value emitter. The selector
	// was refused while elements were stored in their source spelling and the
	// emitter had nothing to escape with. Same fixture in every runner.
	let mut doc = Document::parse("z: 0\n");
	assert_eq!(doc.set_int("x(\"p\nq\").c", 1), shcl::SetStatus::Ok);
	assert_eq!(doc.set_int("\"a\nb\".c", 1), shcl::SetStatus::Ok);
	let text = doc.to_canonical();
	let back = Document::parse(&text);
	assert_eq!(back.error_count(), 0);
	assert_eq!(back.to_canonical(), text);
	assert_eq!(back.read_int("x(\"p◉NEWLINE◉q\").c").value, 1);
	assert_eq!(back.read_int("\"a◉NEWLINE◉b\".c").value, 1);
	assert_eq!(back.read_int("\"a\nb\".c").value, 1);
}

#[test]
fn raw_block_line_endings_normalize_and_round_trip() {
	let _id = test_id("dbep1");
	// A raw body is the only content kept untrimmed, so it is the only place a
	// trailing CR survives the load - and one written back becomes CRLF, which
	// reads as neither. The whole trailing run comes off instead; a CR inside a
	// line is content and stays. Same fixture in every runner: a golden would be
	// rewritten by any platform's line-ending translation.
	let doc = Document::parse("r:\n\t~~~\n\tone\r\r\n\ta\rb\n\t~~~\n");
	assert_eq!(doc.read_raw("r").value, "one\na\rb");
	let canon = doc.to_canonical();
	assert_eq!(Document::parse(&canon).to_canonical(), canon);
}

#[test]
fn children_and_instance_paths_walk_a_repeated_key() {
	let _id = test_id("dd2kk");
	// gitsby's report: children() on a repeated key answered nothing, and a
	// walk had to know to index each instance.
	let doc =
		Document::parse("account: w\n\temail: e@x\n\t\tsshkey: k1\n\temail: f@x\n\t\tsshkey: k2\n");
	assert_eq!(doc.children("account(0).email"), vec!["sshkey", "sshkey"]);
	assert_eq!(doc.children("account.email(1)"), vec!["sshkey"]);
	assert_eq!(
		doc.instance_paths(),
		vec![
			"account",
			"account.email(0)",
			"account.email(0).sshkey",
			"account.email(1)",
			"account.email(1).sshkey",
		]
	);
	assert_eq!(
		doc.get_string("account.email(1).sshkey"),
		Ok("k2".to_string())
	);
}

#[test]
fn fields_give_each_instance_its_own_path() {
	let _id = test_id("ddqh3");
	// The --json listings: each instance, a repeated one included, gets
	// a path that reads that one, with its name, value and line beside it.
	let doc = Document::parse("shard: 1\n\towner: ann\nshard: 0\n\towner: bob\n\towner: cy\n");
	let all = doc.fields();
	let paths: Vec<&str> = all.iter().map(|f| f.path.as_str()).collect();
	assert_eq!(
		paths,
		vec![
			"shard(0)",
			"shard(0).owner",
			"shard(1)",
			"shard(1).owner(0)",
			"shard(1).owner(1)"
		]
	);
	assert_eq!(paths, doc.instance_paths());
	let names: Vec<&str> = all.iter().map(|f| f.name.as_str()).collect();
	assert_eq!(names, vec!["shard", "owner", "shard", "owner", "owner"]);
	let values: Vec<&str> = all.iter().map(|f| f.value.as_str()).collect();
	assert_eq!(values, vec!["1", "ann", "0", "bob", "cy"]);
	let lines: Vec<usize> = all.iter().map(|f| f.line).collect();
	assert_eq!(lines, vec![1, 2, 3, 4, 5]);
	for f in &all {
		assert_eq!(doc.get_string(&f.path), Ok(f.value.clone()), "{}", f.path);
	}
	let r = doc.read_fields("shard(1).owner");
	assert_eq!(r.status, shcl::Status::Good);
	assert_eq!(r.value, all[3..5].to_vec());
	assert_eq!(r.line, 0);
	let r = doc.read_fields("shard(0)");
	assert_eq!((r.value, r.line), (vec![all[0].clone()], 1));
	// One slot per instance, and a slot that reached two is all empty.
	let r = doc.read_fields("shard(*).owner");
	assert_eq!(r.value, vec![all[1].clone(), Field::default()]);
	assert_eq!(doc.read_fields("nope").status, shcl::Status::NotFound);
	assert_eq!(doc.read_fields("a..b").status, shcl::Status::BadPath);
	let r = doc.read_child_fields("");
	assert_eq!(r.value, vec![all[0].clone(), all[2].clone()]);
	let r = doc.read_child_fields("shard");
	assert_eq!(
		r.value,
		vec![all[1].clone(), all[3].clone(), all[4].clone()]
	);
	let r = doc.read_child_fields("shard(1)");
	assert_eq!((r.value.len(), r.line), (2, 3));
	assert_eq!(doc.read_child_fields("nope").status, shcl::Status::NotFound);
	assert_eq!(doc.read_child_fields("a..b").status, shcl::Status::BadPath);
}

#[test]
fn read_surface_line_quoted_children() {
	let _id = test_id("daqsz");
	// line/quoted on the read result, line(path), children(path). Same
	// fixture in every runner (C pins the same answers on shcl_quoted and
	// shcl_line; its read structs stay value+status).
	let text = "a: @null\nb: \"@null\"\ncode:\n\thook: 1\n\thook: 2\n\tdone: 3\n";
	let doc = Document::parse(text);
	assert!(!doc.read_string("a").quoted);
	assert!(doc.read_string("b").quoted);
	assert!(!doc.read_string("code").quoted);
	assert!(!doc.read_string("missing").quoted);
	// An array read of the same node answers the same: a one-element cell has
	// a single scalar element, so the flag means what it does on the scalar
	// read. More than one element, and there is no single element to report.
	assert!(doc.read_string_array("b").quoted);
	assert!(!doc.read_string_array("a").quoted);
	assert!(
		!Document::parse("m: [\"x\", \"y\"]\n")
			.read_string_array("m")
			.quoted
	);
	assert_eq!(doc.read_string("b").line, 2);
	assert_eq!(doc.line("code.done"), 6);
	assert_eq!(doc.line("code"), 3);
	assert_eq!(doc.line("missing"), 0);
	// lines(): the plural - a repeated field cites every instance, wildcard slots keep their index (0 = unresolved), a miss is the empty list.
	assert_eq!(doc.line("code.hook"), 0); // Multiple - the singular's gap
	assert_eq!(doc.lines("code.hook"), vec![4, 5]);
	assert_eq!(doc.lines("code.done"), vec![6]);
	assert_eq!(doc.lines("a"), vec![1]);
	assert_eq!(doc.lines("code(*).done"), vec![6]);
	assert_eq!(doc.lines("code(*).nope"), vec![0]);
	assert!(doc.lines("missing").is_empty());
	// One line per instance: line 4 repeats line 2's value, so it merges into that instance and adds no line (2026120409422346).
	let md = Document::parse("account: w\n\temail: A\n\temail: B\n\temail: A\n");
	assert_eq!(
		(md.count("account.email"), md.lines("account.email")),
		(2, vec![2, 3])
	);
	assert!(
		md.diagnostics()
			.iter()
			.any(|x| x.line == 4 && x.code == "H002")
	);
	assert_eq!(doc.children("code"), vec!["hook", "hook", "done"]);
	assert_eq!(doc.children(""), vec!["a", "b", "code"]);
	assert!(doc.children("missing").is_empty());
	// authored_name(): the author's spelling, unfolded; merged instances keep
	// the first binding's; unresolved or Multiple is empty; writer-built
	// keeps the setter path's spelling.
	let text2 = "SYMBOLS: 3\nCode:\n\tx: 1\ncode:\n\ty: 2\n";
	let mut d2 = Document::parse(text2);
	assert_eq!(d2.authored_name("symbols"), "SYMBOLS");
	assert_eq!(d2.authored_name("SYMBOLS"), "SYMBOLS");
	assert_eq!(d2.authored_name("code"), "Code");
	assert_eq!(d2.authored_name("missing"), "");
	assert_eq!(d2.set_int("NewTop.n", 1), shcl::SetStatus::Ok);
	assert_eq!(d2.authored_name("newtop"), "NewTop");
	// Escapes ARE resolved on a name, so both spellings of the path find the
	// same node - while authored_name still hands back the source spelling,
	// which is the one thing it is for. Same fixture in every runner.
	let d3 = Document::parse("\"Ab◉TAB◉Cd\": 2\n");
	assert_eq!(d3.authored_name("\"ab◉tab◉cd\""), "Ab◉TAB◉Cd");
	assert_eq!(d3.authored_name("\"ab\tcd\""), "Ab◉TAB◉Cd");
	assert_eq!(d3.read_int("\"ab\tcd\"").value, 2);
	// Canonical output folds the case, as it always has, and escapes the tab.
	assert_eq!(d3.to_canonical(), "\"ab◉TAB◉cd\": 2\n## SHCL format 3.0\n");
}

#[test]
fn file_tier_load_save() {
	let _id = test_id("dbcwv");
	// load_file/save_file: the status separates absent / unreadable / parsed
	// with errors / clean, and a save round-trips through the atomic write.
	// Same fixture in every runner.
	use shcl::FileStatus;
	let dir = std::env::temp_dir().join(format!("shcl-filetier-{}", std::process::id()));
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("t.shcl");
	let fs = f.to_str().unwrap();

	let (_, st) = Document::load_file(fs);
	assert_eq!(st, FileStatus::NotFound);
	let (_, st) = Document::load_file(dir.to_str().unwrap()); // a directory is not readable
	assert_eq!(st, FileStatus::Unreadable);
	// Bad encoding is unreadable too: the parser assumes well-formed text, so a
	// binary file loading clean would read back mangled and a later save would
	// write the mangled version over the original.
	std::fs::write(&f, b"a: 1\nb: \xff\xfe bad\n").unwrap();
	let (doc, st) = Document::load_file(fs);
	assert_eq!(st, FileStatus::Unreadable);
	assert_eq!(doc.to_canonical(), "## SHCL format 3.0\n");

	std::fs::write(&f, "a: 1\n: broken\n").unwrap();
	let (doc, st) = Document::load_file(fs);
	assert_eq!(st, FileStatus::HadErrors);
	assert_eq!(doc.get_int("a"), Ok(1));

	std::fs::write(&f, "a: 1\nb: x\n").unwrap();
	let (mut doc, st) = Document::load_file(fs);
	assert_eq!(st, FileStatus::Clean);
	// read_file is the load's read half on its own: the exact bytes, or the
	// status. The cap counts bytes, and a file exactly at it passes. Same
	// fixture in every runner.
	assert_eq!(shcl::read_file(fs, 0), Ok("a: 1\nb: x\n".to_string()));
	assert_eq!(shcl::read_file(fs, 10), Ok("a: 1\nb: x\n".to_string()));
	assert_eq!(shcl::read_file(fs, 9), Err(FileStatus::Unreadable));
	assert_eq!(
		shcl::read_file(dir.join("none.shcl").to_str().unwrap(), 0),
		Err(FileStatus::NotFound)
	);
	assert_eq!(doc.set_int("c", 3), shcl::SetStatus::Ok);
	doc.save_file(fs).unwrap();
	let (back, st) = Document::load_file(fs);
	assert_eq!(st, FileStatus::Clean);
	assert_eq!(back.to_canonical(), doc.to_canonical());

	// Creating a file and overwriting one are two different code paths in the
	// write - the create picks its own mode, the overwrite copies the target's,
	// and the publish step differs by platform (windows goes through
	// ReplaceFile, with a rename fallback). Both run everywhere: an overwrite
	// used to throw outright on windows in the python binding, which no
	// POSIX-only fixture could ever have caught. Same fixture in every runner.
	let fresh = dir.join("fresh.shcl");
	let fresh_s = fresh.to_str().unwrap().to_string();
	let mut fdoc = Document::parse("a: 1\n");
	fdoc.save_file(&fresh_s).unwrap();
	let (back, st) = Document::load_file(&fresh_s);
	assert_eq!(st, FileStatus::Clean);
	assert_eq!(back.to_canonical(), "a: 1\n## SHCL format 3.0\n");
	fdoc.save_file(&fresh_s).unwrap();
	let (back, st) = Document::load_file(&fresh_s);
	assert_eq!(st, FileStatus::Clean);
	assert_eq!(back.to_canonical(), "a: 1\n## SHCL format 3.0\n");

	// A new file ends up where an ordinary create puts one - 0666 narrowed by the
	// umask - and an existing one keeps the mode it had. Neither is visible on
	// stdout, so no corpus case can see either, and neither is a windows
	// concept, so the mode half is POSIX-only.
	#[cfg(unix)]
	{
		use std::os::unix::fs::PermissionsExt;
		let mode_of =
			|p: &std::path::Path| std::fs::metadata(p).unwrap().permissions().mode() & 0o777;
		let probe = dir.join("probe");
		std::fs::File::create(&probe).unwrap();
		let born = dir.join("born.shcl");
		fdoc.save_file(born.to_str().unwrap()).unwrap();
		assert_eq!(mode_of(&born), mode_of(&probe));
		std::fs::set_permissions(&born, std::fs::Permissions::from_mode(0o640)).unwrap();
		fdoc.save_file(born.to_str().unwrap()).unwrap();
		assert_eq!(mode_of(&born), 0o640);
		// setuid and setgid come over too: applying the mode before the data
		// lets the kernel clear them on the write.
		let id_of =
			|p: &std::path::Path| std::fs::metadata(p).unwrap().permissions().mode() & 0o7777;
		// BSD gives a new file the directory's group, and refuses setgid on a
		// file whose group the caller is not in. Its own group fixes both.
		// Miri has no getegid or chown, so the set-id half takes its skip there.
		#[cfg(not(miri))]
		{
			unsafe extern "C" {
				fn getegid() -> u32;
			}
			// SAFETY: getegid takes nothing and can't fail.
			let _ = std::os::unix::fs::chown(&born, None, Some(unsafe { getegid() }));
		}
		let set = std::fs::set_permissions(&born, std::fs::Permissions::from_mode(0o6750));
		if set.is_ok() && id_of(&born) == 0o6750 {
			fdoc.save_file(born.to_str().unwrap()).unwrap();
			assert_eq!(id_of(&born), 0o6750, "save dropped a set-id bit");
		} else {
			// Setgid is cleared when the file's group is not one of the caller's,
			// which happens on ordinary boxes. The skip was silent, so this
			// fixture passed wherever it fired.
			eprintln!(
				"conformance: skipping the set-id fixture (mode came back {:o}, want 6750)",
				id_of(&born)
			);
		}
		let _ = std::fs::remove_file(&probe);
		let _ = std::fs::remove_file(&born);
	}
	let _ = std::fs::remove_file(&fresh);

	let _ = std::fs::remove_file(&f);
	let _ = std::fs::remove_dir(&dir);
}

#[test]
fn read_file_at_the_largest_cap() {
	let _id = test_id("dbxk0");
	// A cap given as the type maximum used to overflow the over-cap probe and
	// read nothing. Same fixture in every runner.
	let dir = std::env::temp_dir().join(format!("shcl-readcap-{}", std::process::id()));
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("t.shcl");
	std::fs::write(&f, "a: 1\n").unwrap();
	assert_eq!(
		shcl::read_file(f.to_str().unwrap(), usize::MAX),
		Ok("a: 1\n".to_string())
	);
	let _ = std::fs::remove_file(&f);
	let _ = std::fs::remove_dir(&dir);
}

#[test]
fn set_raw_keeps_a_shared_indent_and_trims_the_info() {
	let _id = test_id("dbxk1");
	// The body's shared indent survives a reload (the closing fence's indent is
	// what comes off), the info-string is stored as a fence line reads it
	// back, and an info with a line break or a `#` has no spelling and fails
	// the write. Same fixture in every runner.
	let mut doc = Document::new();
	assert_eq!(doc.set_raw("q", "  a\n  b", " sql "), shcl::SetStatus::Ok);
	let back = Document::parse(&doc.to_canonical());
	assert_eq!(back.get_raw("q"), Ok("  a\n  b".to_string()));
	assert_eq!(back.read_raw_info("q").value, "sql");
	assert_ne!(doc.set_raw("q", "x", "a\nb"), shcl::SetStatus::Ok);
	// A trailing CR is a blank and comes off, as the load takes it; one
	// mid-info is content.
	assert_eq!(doc.set_raw("q", "x", "ab\r"), shcl::SetStatus::Ok);
	assert_eq!(
		Document::parse(&doc.to_canonical())
			.read_raw_info("q")
			.value,
		"ab"
	);
	assert_eq!(doc.set_raw("q", "x", "a\rb"), shcl::SetStatus::Ok);
	assert_eq!(
		Document::parse(&doc.to_canonical())
			.read_raw_info("q")
			.value,
		"a\rb"
	);
	assert_ne!(doc.set_raw("q", "x", "a # b"), shcl::SetStatus::Ok);
	// An info string has no quoting of its own: quotes are characters in it,
	// so they hide nothing, and a `#` glued to the label opens a comment too.
	assert_ne!(doc.set_raw("q", "x", "\"a # b\""), shcl::SetStatus::Ok);
	assert_ne!(doc.set_raw("q", "x", "c#"), shcl::SetStatus::Ok);
	// A body line ending in CR has no fence spelling: the load takes the whole
	// trailing CR run off every line, so it is refused rather than lost. A CR
	// mid-line is content and still round-trips.
	assert_ne!(doc.set_raw("q", "a\r\nb", ""), shcl::SetStatus::Ok);
	assert_ne!(doc.set_raw("q", "\r", ""), shcl::SetStatus::Ok);
	assert_eq!(doc.set_raw("q", "a\rb", ""), shcl::SetStatus::Ok);
	let back = Document::parse(&doc.to_canonical());
	assert_eq!(back.get_raw("q"), Ok("a\rb".to_string()));
}

#[cfg(unix)]
#[test]
fn save_creates_the_file_behind_a_dangling_symlink() {
	let _id = test_id("dbxk2");
	// A link to a file that is not there yet is written through like any other
	// link: the file appears where the link points and the link stays a link.
	// Same fixture in every POSIX runner.
	let dir = std::env::temp_dir().join(format!("shcl-dangling-{}", std::process::id()));
	std::fs::create_dir_all(dir.join("real")).unwrap();
	let link = dir.join("c.shcl");
	std::os::unix::fs::symlink("real/c.shcl", &link).unwrap();
	let mut doc = Document::parse("a: 1\n");
	doc.save_file(link.to_str().unwrap()).unwrap();
	assert!(
		std::fs::symlink_metadata(&link)
			.unwrap()
			.file_type()
			.is_symlink()
	);
	assert_eq!(
		std::fs::read_to_string(dir.join("real/c.shcl")).unwrap(),
		"a: 1\n## SHCL format 3.0\n"
	);
	let _ = std::fs::remove_file(&link);
	let _ = std::fs::remove_file(dir.join("real/c.shcl"));
	let _ = std::fs::remove_dir(dir.join("real"));
	let _ = std::fs::remove_dir(&dir);
}

#[cfg(unix)]
#[test]
fn save_reports_a_symlink_cycle_instead_of_replacing_it() {
	let _id = test_id("dbzr9");
	// Two links pointing at each other resolve to nothing, so the save fails
	// and says why. It must not "fix" the cycle by dropping a regular file over
	// one of the links. Same fixture in every POSIX runner.
	let dir = std::env::temp_dir().join(format!("shcl-cycle-{}", std::process::id()));
	std::fs::create_dir_all(&dir).unwrap();
	let (a, b) = (dir.join("a.shcl"), dir.join("b.shcl"));
	std::os::unix::fs::symlink("b.shcl", &a).unwrap();
	std::os::unix::fs::symlink("a.shcl", &b).unwrap();
	let mut doc = Document::parse("a: 1\n");
	match doc.save_file(a.to_str().unwrap()) {
		Err(shcl::SaveError::Io(e)) => assert_eq!(e.status, shcl::WriteStatus::Other),
		other => panic!("a symlink cycle saved as {other:?}"),
	}
	for link in [&a, &b] {
		assert!(
			std::fs::symlink_metadata(link)
				.unwrap()
				.file_type()
				.is_symlink(),
			"a symlink cycle was replaced by a regular file"
		);
	}
	let _ = std::fs::remove_file(&a);
	let _ = std::fs::remove_file(&b);
	let _ = std::fs::remove_dir(&dir);
}

#[cfg(unix)]
#[cfg_attr(miri, ignore = "starts a process")]
#[test]
fn save_replaces_only_a_regular_file() {
	let _id = test_id("dcvaj");
	// Save outcomes in design.md, the rows the CLI's own check hides. A FIFO
	// was swapped for a regular file at exit 0, a link whose text names a
	// directory made a file of that name, and Go cleaned `lnk/..` as text where
	// the kernel follows lnk first. Same fixture in every POSIX runner.
	let dir = std::env::temp_dir().join(format!("shcl-targets-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(dir.join("real/sub")).unwrap();
	std::fs::create_dir_all(dir.join("top")).unwrap();
	let mut doc = Document::parse("a: 1\n");
	let fifo = dir.join("p.shcl");
	assert!(
		std::process::Command::new("mkfifo")
			.arg(&fifo)
			.status()
			.unwrap()
			.success()
	);
	assert!(doc.save_file(fifo.to_str().unwrap()).is_err());
	assert!(
		std::os::unix::fs::FileTypeExt::is_fifo(
			&std::fs::symlink_metadata(&fifo).unwrap().file_type()
		),
		"a FIFO was replaced by a regular file"
	);
	let ldir = dir.join("l.shcl");
	std::os::unix::fs::symlink("d/", &ldir).unwrap();
	assert!(doc.save_file(ldir.to_str().unwrap()).is_err());
	assert!(
		!dir.join("d").exists(),
		"a link naming a directory made a file"
	);
	std::os::unix::fs::symlink("../real/sub", dir.join("top/lnkdir")).unwrap();
	std::os::unix::fs::symlink("../x.shcl", dir.join("real/sub/f.shcl")).unwrap();
	doc.save_file(dir.join("top/lnkdir/f.shcl").to_str().unwrap())
		.unwrap();
	assert_eq!(
		std::fs::read_to_string(dir.join("real/x.shcl")).unwrap(),
		"a: 1\n## SHCL format 3.0\n"
	);
	assert!(!dir.join("top/x.shcl").exists());
	let _ = std::fs::remove_dir_all(&dir);
}

#[cfg(windows)]
#[test]
fn save_rewrites_a_read_only_file() {
	let _id = test_id("dbxk3");
	// A read-only target is rewritten, as it is on POSIX, and comes back
	// read-only; no temp file is left behind. Same fixture in every runner.
	let dir = std::env::temp_dir().join(format!("shcl-readonly-{}", std::process::id()));
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("ro.shcl");
	std::fs::write(&f, "a: 1\n").unwrap();
	let mut perms = std::fs::metadata(&f).unwrap().permissions();
	perms.set_readonly(true);
	std::fs::set_permissions(&f, perms).unwrap();
	// A parse never read the file there, so these saves force.
	let force = shcl::SaveOptions {
		force: true,
		..shcl::SaveOptions::default()
	};
	let mut doc = Document::parse("a: 2\n");
	doc.save_file_with(f.to_str().unwrap(), &force).unwrap();
	assert_eq!(std::fs::read_to_string(&f).unwrap(), with_stamp("a: 2\n"));
	assert!(std::fs::metadata(&f).unwrap().permissions().readonly());
	let left: Vec<_> = std::fs::read_dir(&dir).unwrap().collect();
	assert_eq!(left.len(), 1);
	let mut perms = std::fs::metadata(&f).unwrap().permissions();
	// Windows only: this clears the read-only attribute, not a Unix mode.
	#[allow(clippy::permissions_set_readonly_false)]
	perms.set_readonly(false);
	std::fs::set_permissions(&f, perms).unwrap();
	// Hidden and system come back too: ReplaceFile's preserve list does not
	// include the basic attributes and the fallback rename keeps none, so a
	// hidden config used to come back visible.
	set_attrs(&f, 0x2 | 0x4);
	Document::parse("a: 3\n")
		.save_file_with(f.to_str().unwrap(), &force)
		.unwrap();
	let after = {
		use std::os::windows::fs::MetadataExt;
		std::fs::metadata(&f).unwrap().file_attributes()
	};
	assert!(after & 0x2 != 0, "file did not come back hidden");
	assert!(after & 0x4 != 0, "file did not come back system");
	set_attrs(&f, 0x80); // FILE_ATTRIBUTE_NORMAL, so the cleanup below works
	let _ = std::fs::remove_file(&f);
	let _ = std::fs::remove_dir(&dir);
}

#[cfg(windows)]
fn set_attrs(path: &std::path::Path, attrs: u32) {
	use std::os::windows::ffi::OsStrExt;
	#[link(name = "kernel32")]
	unsafe extern "system" {
		fn SetFileAttributesW(name: *const u16, attrs: u32) -> i32;
	}
	let wide: Vec<u16> = path
		.as_os_str()
		.encode_wide()
		.chain(std::iter::once(0))
		.collect();
	// SAFETY: wide is a NUL-terminated path that outlives the call.
	unsafe {
		SetFileAttributesW(wide.as_ptr(), attrs);
	}
}

/// A path that names a directory - it ends in a separator, or its last
/// component is `.` or `..` - is not a document. A canonicalize drops the
/// trailing separator first, so `save_file("f/")` used to rewrite `f`. Same
/// fixture in every runner.
#[test]
fn save_refuses_a_directory_shaped_path() {
	let _id = test_id("dc42j");
	use shcl::{SaveError, SaveOptions, WriteStatus};
	let dir = std::env::temp_dir().join(format!("shcl-dirpath-{}", std::process::id()));
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl");
	std::fs::write(&f, "a: 1\n").unwrap();
	let (mut doc, _) = Document::load_file(f.to_str().unwrap());
	let _ = doc.set_int("a", 2);
	// Is a directory, before the changed and create checks, which read such
	// a path as a change or as a file there (2026110613470308).
	let create = SaveOptions {
		create: true,
		..SaveOptions::default()
	};
	for suffix in ["/", "/.", "/.."] {
		let p = format!("{}{}", f.display(), suffix);
		for opts in [SaveOptions::default(), create] {
			match doc.save_file_with(&p, &opts) {
				Err(SaveError::Io(e)) => assert_eq!(e.status, WriteStatus::IsDirectory, "{p:?}"),
				other => panic!("save through {p:?} gave {other:?}"),
			}
		}
	}
	// A folder at the path, made after the load.
	let g = dir.join("g.shcl");
	let (mut gone, _) = Document::load_file(g.to_str().unwrap());
	std::fs::create_dir(&g).unwrap();
	match gone.save_file(g.to_str().unwrap()) {
		Err(SaveError::Io(e)) => assert_eq!(e.status, WriteStatus::IsDirectory),
		other => panic!("save over a folder gave {other:?}"),
	}
	std::fs::remove_dir(&g).unwrap();
	assert_eq!(std::fs::read_to_string(&f).unwrap(), "a: 1\n");
	assert!(doc.save_file(f.to_str().unwrap()).is_ok());
	assert_eq!(
		std::fs::read_to_string(&f).unwrap(),
		"a: 2\n## SHCL format 3.0\n"
	);
	let _ = std::fs::remove_file(&f);
	let _ = std::fs::remove_dir(&dir);
}

// Every reason a write gives, in the order every binding numbers them. The
// other three print the same names. Same fixture in every runner.
#[test]
fn write_status_values_in_order() {
	let _id = test_id("ddqfq");
	use shcl::WriteStatus::*;
	let all = [
		Ok,
		NotFound,
		Unreadable,
		PermissionDenied,
		DiskFull,
		ReadOnly,
		IsDirectory,
		NotRegular,
		Other,
	];
	let names: Vec<String> = all.iter().map(|s| format!("{s:?}")).collect();
	assert_eq!(
		names,
		[
			"Ok",
			"NotFound",
			"Unreadable",
			"PermissionDenied",
			"DiskFull",
			"ReadOnly",
			"IsDirectory",
			"NotRegular",
			"Other",
		]
	);
	for (i, s) in all.iter().enumerate() {
		assert_eq!(*s as usize, i, "{s:?}");
	}
}

/// A failed write says why as a value, beside the message it always had: from
/// `write_file_atomic`, a save, `write_backup` and `upgrade_file`. A full disk
/// and a read-only filesystem can't be made here without root; the library's
/// own test maps those. Same fixture in every runner.
#[cfg_attr(miri, ignore = "starts a process")]
#[test]
fn write_status_names_each_failure() {
	let _id = test_id("ddqfr");
	use shcl::{SaveError, UpgradeError, WriteStatus, upgrade_file, write_file_atomic};
	let dir = std::env::temp_dir().join(format!("shcl-wrstat-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(dir.join("sub")).unwrap();
	let at = |name: &str| dir.join(name).to_str().unwrap().to_string();
	let why = |r: Result<(), shcl::WriteError>| r.err().map(|e| e.status);
	let mut doc = Document::parse("a: 1\n");
	assert_eq!(why(write_file_atomic(&at("ok.shcl"), "a: 1\n")), None);
	let missing = at("nope/t.shcl");
	let e = write_file_atomic(&missing, "a: 1\n").unwrap_err();
	assert_eq!(e.status, WriteStatus::NotFound);
	assert!(e.message.starts_with(&missing), "{}", e.message);
	assert_eq!(e.to_string(), e.message);
	match doc.save_file(&missing) {
		Err(SaveError::Io(e)) => assert_eq!(e.status, WriteStatus::NotFound),
		other => panic!("save into a missing folder: {other:?}"),
	}
	match doc.save_file_lossy(&missing) {
		Err(SaveError::Io(e)) => assert_eq!(e.status, WriteStatus::NotFound),
		other => panic!("lossy save into a missing folder: {other:?}"),
	}
	match Document::parse_keep_lines("a: 1\n", Strictness::Standard)
		.unwrap()
		.save_file_keep_lines(&missing)
	{
		Err(SaveError::Io(e)) => assert_eq!(e.status, WriteStatus::NotFound),
		other => panic!("kept save into a missing folder: {other:?}"),
	}
	// Part of the path is a file: the folder isn't there either.
	assert_eq!(
		why(write_file_atomic(&at("ok.shcl/t.shcl"), "a: 1\n")),
		Some(WriteStatus::NotFound)
	);
	assert_eq!(
		why(write_file_atomic(&at("sub"), "a: 1\n")),
		Some(WriteStatus::IsDirectory)
	);
	assert_eq!(
		why(write_file_atomic(&format!("{}/", at("ok.shcl")), "a: 1\n")),
		Some(WriteStatus::IsDirectory)
	);
	match upgrade_file(&at("sub"), None, true) {
		Err(UpgradeError::Io(e)) => assert_eq!(e.status, WriteStatus::IsDirectory),
		other => panic!("upgrade of a directory: {other:?}"),
	}
	std::fs::write(at("bin.shcl"), b"a: \xff\n").unwrap();
	match upgrade_file(&at("bin.shcl"), None, true) {
		Err(UpgradeError::Io(e)) => {
			assert_eq!(e.status, WriteStatus::Unreadable);
			assert!(e.message.contains("UTF-8"), "{}", e.message);
		}
		other => panic!("upgrade of a file that is not UTF-8: {other:?}"),
	}
	#[cfg(unix)]
	{
		use std::os::unix::fs::PermissionsExt;
		let fifo = at("p.shcl");
		assert!(
			std::process::Command::new("mkfifo")
				.arg(&fifo)
				.status()
				.unwrap()
				.success()
		);
		assert_eq!(
			why(write_file_atomic(&fifo, "a: 1\n")),
			Some(WriteStatus::NotRegular)
		);
		match upgrade_file(&fifo, None, true) {
			Err(UpgradeError::Io(e)) => assert_eq!(e.status, WriteStatus::NotRegular),
			other => panic!("upgrade of a FIFO: {other:?}"),
		}
		// root writes anyway, so the rows wait for a probe that is refused.
		let shut = dir.join("shut");
		std::fs::create_dir(&shut).unwrap();
		std::fs::write(shut.join("v2.shcl"), "x: a,b\n").unwrap();
		std::fs::set_permissions(&shut, std::fs::Permissions::from_mode(0o500)).unwrap();
		if std::fs::write(shut.join("probe"), "").is_err() {
			let f = shut.join("t.shcl");
			assert_eq!(
				why(write_file_atomic(f.to_str().unwrap(), "a: 1\n")),
				Some(WriteStatus::PermissionDenied)
			);
			let v2 = shut.join("v2.shcl");
			match shcl::write_backup(v2.to_str().unwrap(), "x: a,b\n", 2) {
				Err(UpgradeError::Io(e)) => {
					assert_eq!(e.status, WriteStatus::PermissionDenied)
				}
				other => panic!("backup into a shut folder: {other:?}"),
			}
			match upgrade_file(v2.to_str().unwrap(), Some("2.0"), true) {
				Err(UpgradeError::Io(e)) => {
					assert_eq!(e.status, WriteStatus::PermissionDenied)
				}
				other => panic!("upgrade in a shut folder: {other:?}"),
			}
			// A file it may not read says so, not that it isn't UTF-8
			// (2026101514324707).
			let locked = dir.join("locked.shcl");
			std::fs::write(&locked, "a: 1\nb 2\n").unwrap();
			std::fs::set_permissions(&locked, std::fs::Permissions::from_mode(0o000)).unwrap();
			match upgrade_file(locked.to_str().unwrap(), None, true) {
				Err(UpgradeError::Io(e)) => {
					assert_eq!(e.status, WriteStatus::PermissionDenied);
					assert!(!e.message.contains("UTF-8"), "{}", e.message);
				}
				other => panic!("upgrade of a file it may not read: {other:?}"),
			}
		}
		std::fs::set_permissions(&shut, std::fs::Permissions::from_mode(0o700)).unwrap();
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A written value with both quote kinds is stored the way its own reload
/// stores it, so `instances` and a read's raw text agree across a save. The
/// emitter escapes the double quotes; the writer used to keep them bare. Same
/// fixture in every runner.
#[test]
fn written_spelling_matches_its_reload() {
	let _id = test_id("dc41f");
	let mut d = Document::parse("x: 1\n");
	assert_eq!(d.set_string("k", "q\"q'"), shcl::SetStatus::Ok);
	let back = Document::parse(&d.to_canonical());
	assert_eq!(back.instances("k"), d.instances("k"));
	assert_eq!(d.get_string_or("k", String::new()), "q\"q'");
}

/// The name index used to be rebuilt by walking the arena, which still holds every node a set-and-remove cycle ever made - so the first read after a merge grew with the number of edits, not with the document. Same fixture in every runner.
/// Two documents with the same arena: one churned by leaves, one by subtrees. A removed leaf leaves its parent's list, so neither walk indexes it; a removed subtree keeps its own list, and the old walk indexed every dead child. Three children a subtree, so the dead children the old walk indexed outnumber the dead nodes it only stepped over, which Python pays for the most. A sound rebuild walks from the root and fills a chain array sized by the arena, the same work on both, so the ratio sits near 1, and the old walk put it at 6 or more.
/// The two sides take turns, in rounds, so a slow or loaded machine slows both alike. A fixed time term was a machine constant, and it failed under emulation on a loaded host (2026113010333490).
#[cfg_attr(
	miri,
	ignore = "times a ratio, which means nothing under Miri, and never finishes there (2026102106592600)"
)]
#[cfg_attr(
	shcl_tsan,
	ignore = "times a ratio, which means nothing under ThreadSanitizer"
)]
#[test]
fn index_rebuild_ignores_removed_nodes() {
	let _id = test_id("dc412");
	let mut docs: Vec<Document> = Vec::new();
	for subtree in [false, true] {
		let mut d = Document::parse("g:\n\tk: 1\n");
		// Four nodes a cycle either way, so both arenas end the same size.
		for i in 0..25_000 {
			if subtree {
				for p in ["g.tmp.a", "g.tmp.b", "g.tmp.c"] {
					assert_eq!(d.set_int(p, i), shcl::SetStatus::Ok);
				}
				assert_eq!(d.remove("g.tmp"), 1);
			} else {
				for _ in 0..4 {
					assert_eq!(d.set_int("g.tmp", i), shcl::SetStatus::Ok);
					assert_eq!(d.remove("g.tmp"), 1);
				}
			}
		}
		docs.push(d);
	}
	let other = Document::parse("g:\n\tk: 1\n");
	let mut ms = [0.0f64; 2];
	for round in 0..20 {
		for turn in 0..2 {
			let side = (round + turn) % 2;
			let t0 = std::time::Instant::now();
			for _ in 0..100 {
				docs[side].merge(&other);
				assert_eq!(docs[side].get_int_or("g.k", -1), 1);
			}
			ms[side] += t0.elapsed().as_secs_f64() * 1000.0;
		}
	}
	assert!(
		ms[0] > 0.0,
		"the clock saw no time for 2000 rebuilds over the churned arena"
	);
	assert!(
		ms[1] <= ms[0] * 3.0,
		"index rebuild after subtree churn {:.1} ms against {:.1} ms after leaf churn of the same arena (bound 3x) - it walks nodes the document no longer holds",
		ms[1],
		ms[0]
	);
}

/// A merge settles the comments of the blocks it visited, not of the whole
/// tree: a whole-tree pass made each small merge cost the document, and a
/// caller folding many layers onto a big one paid it every time. Timed against
/// the same merges with the big block left out. Same fixture in every runner.
#[cfg_attr(
	miri,
	ignore = "times a ratio, which means nothing under Miri, and never finishes there (2026102106592600)"
)]
#[cfg_attr(
	shcl_tsan,
	ignore = "times a ratio, which means nothing under ThreadSanitizer"
)]
#[test]
fn merge_settles_only_what_it_touched() {
	let _id = test_id("dd29m");
	let mut ms = [0.0f64; 2];
	for (big, slot) in ms.iter_mut().enumerate() {
		let mut text = String::from("g:\n\tk: 1\n");
		if big == 1 {
			text.push_str("big:\n");
			for i in 0..100_000 {
				text.push_str(&format!("\tc{i}: {i}\n"));
			}
		}
		let mut d = Document::parse(&text);
		let other = Document::parse("g:\n\tk: 1\n");
		let t0 = std::time::Instant::now();
		for _ in 0..2000 {
			d.merge(&other);
		}
		*slot = t0.elapsed().as_secs_f64() * 1000.0;
		assert_eq!(d.get_int_or("g.k", -1), 1);
	}
	// The same bound as the index fixture above: the defect is a walk over a
	// hundred thousand nodes per merge, seconds past the constant term.
	let bound = if ms[0] <= 0.0 {
		3000.0
	} else {
		ms[0] * 25.0 + 1000.0
	};
	assert!(
		ms[1] <= bound,
		"2000 merges beside a big block {:.1} ms against {:.1} ms without it (bound {:.1} ms) - the merge settles blocks it never touched",
		ms[1],
		ms[0],
		bound
	);
}

/// A misplaced line kept as written made every edit and merge re-emit the
/// whole document to settle it, even one far from the line. Timed against
/// the same steps on the same document without the line. Same fixture in
/// every runner.
#[cfg_attr(
	miri,
	ignore = "times a ratio, which means nothing under Miri, and never finishes there (2026102106592600)"
)]
#[cfg_attr(
	shcl_tsan,
	ignore = "times a ratio, which means nothing under ThreadSanitizer"
)]
#[test]
fn a_far_kept_line_costs_an_edit_nothing() {
	let _id = test_id("dd2tf");
	let mut ms = [0.0f64; 2];
	for (kept, slot) in ms.iter_mut().enumerate() {
		let mut text = String::from("g:\n\tk: 1\nbig:\n");
		for i in 0..100_000 {
			text.push_str(&format!("\tc{i}: {i}\n"));
		}
		if kept == 1 {
			text.push_str(" x: y\n");
		}
		let mut d = Document::parse(&text);
		let other = Document::parse("g:\n\tj: 1\n");
		let t0 = std::time::Instant::now();
		// Edits first: a merge drops the name index, and the edit after it
		// would rebuild it over the whole document either way.
		for i in 0..500 {
			assert_eq!(d.set_int("g.k", i), shcl::SetStatus::Ok);
		}
		for _ in 0..500 {
			d.merge(&other);
		}
		*slot = t0.elapsed().as_secs_f64() * 1000.0;
		assert_eq!(d.get_int_or("g.k", -1), 499);
		assert_eq!(
			d.to_canonical().ends_with(&with_stamp("\n x: y\n")),
			kept == 1
		);
	}
	let bound = if ms[0] <= 0.0 {
		3000.0
	} else {
		ms[0] * 25.0 + 1000.0
	};
	assert!(
		ms[1] <= bound,
		"500 edits and merges beside a kept line {:.1} ms against {:.1} ms without it (bound {:.1} ms) - each one settles the whole document",
		ms[1],
		ms[0],
		bound
	);
}

/// A scalar beside a list of it alone in an older file is written as a list, and that can make a new pair below it or on a later line. The text was read again for each, 150 times here, so a small file took minutes (2026122212024581). A file of the same size with no pair is the control, and the 2 take under 24 times each other. They run about 8 times apart in Go, and over 80 on the old code. Same files in the Go and C runners, and Python counts the parses.
#[cfg_attr(
	miri,
	ignore = "times a ratio, which means nothing under Miri, and never finishes there (2026102106592600)"
)]
#[cfg_attr(
	shcl_tsan,
	ignore = "times a ratio, which means nothing under ThreadSanitizer"
)]
#[test]
fn an_old_files_nested_pairs_convert_in_a_few_parses() {
	let _id = test_id("dgzmz");
	let text = |kind: &str, val: &str| {
		let (mut lists, mut scalars) = (String::new(), String::new());
		for i in 0..150 {
			let pad = "\t".repeat(if kind == "flat" { 0 } else { i });
			lists.push_str(&format!("{pad}k: [x]\n{pad}k:\n"));
			scalars.push_str(&format!("{pad}k: {val}\n"));
		}
		if kind == "flat" {
			lists = "k: [x]\n".to_string();
		}
		let fill: String = (0..3000).map(|i| format!("f{i}: value {i}\n")).collect();
		if kind == "scalars first" {
			format!("{scalars}{lists}{fill}")
		} else {
			format!("{lists}{scalars}{fill}")
		}
	};
	for kind in ["lists first", "scalars first", "flat"] {
		let (pairs, plain) = (text(kind, "x"), text(kind, "y"));
		let mut tries = Vec::new();
		for _ in 0..3 {
			let took = [&pairs, &plain].map(|t| {
				let t0 = std::time::Instant::now();
				let m = shcl::migrate(t, Some("3.0-a37"));
				let took = t0.elapsed();
				assert!(!m.text.contains("k: x\n"), "{kind}: a pair is left");
				took
			});
			tries.push(took);
			if took[0] < took[1] * 24 {
				break;
			}
		}
		let last = tries[tries.len() - 1];
		assert!(
			last[0] < last[1] * 24,
			"{kind}: pairs and plain took {tries:?}"
		);
	}
}

/// A load that re-opens every block after a kept line looked for each
/// re-opened node in its parent's list, and walked the siblings between it
/// and the kept line, so the time went with the square of the blocks
/// (2026110613470305). Eight times the blocks has to take under 24 times the
/// time, 3 times the linear growth, where the old walk took 40 times and more.
/// Best of 3 each, against noise on the small side. Same fixture in every
/// runner.
#[cfg_attr(
	miri,
	ignore = "times a ratio, which means nothing under Miri, and never finishes there (2026102106592600)"
)]
#[cfg_attr(
	shcl_tsan,
	ignore = "times a ratio, which means nothing under ThreadSanitizer"
)]
#[test]
fn reopened_blocks_load_in_linear_time() {
	let _id = test_id("df010");
	let mut ms = [0.0f64; 2];
	for (slot, n) in ms.iter_mut().zip([6000, 48_000]) {
		let mut text = String::new();
		for i in 0..n {
			text.push_str(&format!("srv: v{i}\n\ta: 1\n"));
		}
		for i in 0..n {
			text.push_str(&format!("q{i}: [1\nsrv: v{i}\n\tb: 1\n"));
		}
		*slot = f64::INFINITY;
		for _ in 0..3 {
			let t0 = std::time::Instant::now();
			let d = Document::parse(&text);
			*slot = slot.min(t0.elapsed().as_secs_f64() * 1000.0);
			assert!(
				d.to_canonical()
					.ends_with(&format!("\nq{}: [1\n{STAMP_LINE}\n", n - 1))
			);
		}
	}
	let bound = ms[0].max(1.0) * 24.0;
	assert!(
		ms[1] <= bound,
		"48000 re-opened blocks {:.1} ms against {:.1} ms for 6000 (bound {:.1} ms) - the load's refile is not linear",
		ms[1],
		ms[0],
		bound
	);
}

/// Decoding a value's escapes cut the rest of the text off at each one in
/// Python, so the time went with the square of their count
/// (2026110613470306). Eight times the escapes has to take under 24 times the
/// time, 3 times the linear growth. Best of 3 each. Same fixture in every
/// runner.
#[cfg_attr(
	miri,
	ignore = "times a ratio, which means nothing under Miri, and never finishes there (2026102106592600)"
)]
#[cfg_attr(
	shcl_tsan,
	ignore = "times a ratio, which means nothing under ThreadSanitizer"
)]
#[test]
fn escapes_decode_in_linear_time() {
	let _id = test_id("df02a");
	let mut ms = [0.0f64; 2];
	for (slot, n) in ms.iter_mut().zip([10_000, 80_000]) {
		let text = format!("a: \"{}\"\n", "\u{25C9}TAB\u{25C9}".repeat(n));
		*slot = f64::INFINITY;
		for _ in 0..3 {
			let t0 = std::time::Instant::now();
			let d = Document::parse(&text);
			let got = d.get_string("a");
			*slot = slot.min(t0.elapsed().as_secs_f64() * 1000.0);
			assert_eq!(got.as_deref(), Ok("\t".repeat(n).as_str()));
			assert_eq!(d.to_canonical(), with_stamp(&text));
		}
	}
	let bound = ms[0].max(1.0) * 24.0;
	assert!(
		ms[1] <= bound,
		"80000 escapes {:.1} ms against {:.1} ms for 10000 (bound {:.1} ms) - escape decoding is not linear",
		ms[1],
		ms[0],
		bound
	);
}

/// The unknown-field check built each node's chain from the root and matched
/// it from the top, so a fragment that mounts itself cost the square of the
/// document's depth (2026110711492228). Four times the depth has to take under
/// 8 times the time, twice the linear growth, where the square took 16 times.
/// Best of 7 each, the two depths taken in turn, so a busy spell slows both
/// sides rather than only the deep one (2026112419395418). Same fixture in
/// every runner.
#[cfg_attr(
	miri,
	ignore = "times a ratio, which means nothing under Miri, and never finishes there (2026102106592600)"
)]
#[cfg_attr(
	shcl_tsan,
	ignore = "times a ratio, which means nothing under ThreadSanitizer"
)]
#[test]
fn recursive_mount_check_is_linear_in_depth() {
	let _id = test_id("dfjq6");
	let schema = Document::parse(
		"fragment: f\n\tfield: a\n\t\tinherits: f\n\tfield: leaf\n\t\ttype: int\nfield: a\n\tinherits: f\n",
	);
	let docs = [120, 480].map(|depth| {
		let text: String = (0..20)
			.map(|ln| format!("a(v{}).{}leaf: 1\n", ln, "a.".repeat(depth)))
			.collect();
		Document::parse(&text)
	});
	let mut ms = [f64::INFINITY; 2];
	for _ in 0..7 {
		for (slot, d) in ms.iter_mut().zip(&docs) {
			let t0 = std::time::Instant::now();
			let vs = d.validate(&schema);
			*slot = slot.min(t0.elapsed().as_secs_f64() * 1000.0);
			assert!(vs.is_empty(), "a legal chain was refused: {:?}", vs);
		}
	}
	let bound = ms[0].max(1.0) * 8.0;
	assert!(
		ms[1] <= bound,
		"recursive mount check {:.1} ms at depth 480 against {:.1} ms at depth 120 (bound {:.1} ms) - the check is not linear in the depth",
		ms[1],
		ms[0],
		bound
	);
}

#[test]
fn standard_trait_surface() {
	let _id = test_id("dbegt");
	// Rust-only: the traits a rust user reaches for before reading any docs.
	// Nothing here is new behavior, so there is no cross-binding fixture - the
	// other three already export the same capabilities under their own names.
	use std::str::FromStr;
	let doc = Document::from_str("a: 1\nb: 2\n").unwrap();
	assert_eq!(doc.to_string(), doc.to_canonical());
	assert_eq!(
		"a: 1\n".parse::<Document>().unwrap().to_canonical(),
		"a: 1\n## SHCL format 3.0\n"
	);
	// Clone is a deep copy: editing the copy must not reach the original.
	let mut copy = doc.clone();
	assert_eq!(copy.set_int("a", 9), shcl::SetStatus::Ok);
	assert_eq!(doc.get_int("a"), Ok(1));
	assert_eq!(copy.get_int("a"), Ok(9));
	assert_eq!(shcl::Status::BadType.to_string(), "BadType");
	assert_eq!(shcl::format_float(1.5), "1.5");
	assert_eq!(shcl::format_float(f64::INFINITY), "inf");
	assert_eq!(shcl::format_float(f64::NAN), "NaN");
	// Go's name for the datetime type, kept as an alias here and in Python.
	let _: shcl::DateTime = shcl::ShclDateTime::default();
}

// The 6 tests below built a list with a field under it, which no load,
// edit or merge builds now: the field line is kept and binds nothing (E001,
// 2026102307143752). a_field_under_items_stays_kept pins what each case
// does now.
// /// A list with a field under it (E001) after an empty binding of its name
// /// that has fields: no text loads it back, since a reload joins the list's
// /// header to that binding and drops its items (E008). The load is left as
// /// it is; a save that would write it refuses (2026100511210900). An edit and
// /// a merge can each leave one. Same fixture in every runner.
// #[cfg_attr(
// 	miri,
// 	ignore = "saves to disk, and Miri has no fchown or directory fsync"
// )]
// #[test]
// fn a_list_no_text_loads_back_refuses_to_save() {
// 	let _id = test_id("ddj1h");
// 	let src = "x: v\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n";
// 	let mut doc = Document::parse_keep_lines(src, Strictness::Standard).unwrap();
// 	assert_eq!(doc.lost_count(), 0);
// 	assert_eq!(doc.set_empty("x(v)"), shcl::SetStatus::Ok);
// 	let text = doc.to_canonical();
// 	assert_eq!(text, "x:\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n");
// 	assert_eq!(
// 		Document::parse(&text).lost_count(),
// 		2,
// 		"the reload drops both items"
// 	);
// 	assert_eq!(doc.lost_count(), 2);
// 	assert!(
// 		!doc.to_text_keep_lines().1,
// 		"the source was canonical, and still no lines are kept"
// 	);
// 	let dir = std::env::temp_dir().join(format!("shcl-unloadable-{}", std::process::id()));
// 	std::fs::create_dir_all(&dir).unwrap();
// 	let f = dir.join("t.shcl");
// 	let fs = f.to_str().unwrap();
// 	std::fs::write(&f, src).unwrap();
// 	assert!(matches!(
// 		doc.save_file(fs),
// 		Err(shcl::SaveError::Refused { lost: 2, .. })
// 	));
// 	assert!(matches!(
// 		doc.save_file_keep_lines(fs),
// 		Err(shcl::SaveError::Refused { lost: 2, .. })
// 	));
// 	assert_eq!(std::fs::read_to_string(&f).unwrap(), src);
// 	assert!(doc.save_file_lossy(fs).is_ok());
// 	std::fs::remove_dir_all(&dir).unwrap();
// 	// The same through a merge: the list arrives over an empty binding.
// 	let mut merged = Document::parse("x:\n\tf: 1\n");
// 	merged.merge(&Document::parse("x:\n\t- a\n\t- b\n\tg: 2\n"));
// 	assert_eq!(merged.lost_count(), 2, "{:?}", merged.to_canonical());
// 	// An empty binding with no fields takes the list in, so nothing is lost,
// 	// and a list with no field under it goes in brackets.
// 	let mut doc = Document::parse("x: v\nx:\n\t- a\n\tg: 2\n");
// 	assert_eq!(doc.set_empty("x(v)"), shcl::SetStatus::Ok);
// 	assert_eq!(doc.lost_count(), 0, "{:?}", doc.to_canonical());
// 	let mut doc = Document::parse("x: v\n\tf: 1\nx:\n\t- a\n\t- b\n");
// 	assert_eq!(doc.set_empty("x(v)"), shcl::SetStatus::Ok);
// 	assert_eq!(doc.lost_count(), 0, "{:?}", doc.to_canonical());
// }
//
// /// A setter that empties a field joins the stacked list after it, fields
// /// and all, as a reload would. A read made before the write has the lookup
// /// built, and the fields that moved still have to be found through it.
// #[test]
// fn a_list_joining_an_emptied_field_keeps_its_fields_found() {
// 	let _id = test_id("ddj2w");
// 	for (src, path, field, want) in [
// 		("b: x\nb:\n\t- 3\n\tk: 1\n", "b(0)", "b.k", "1"),
// 		("b: x\nb: y z\n\t- 3\n\tk: 1\n", "b(0)", "b.k", "1"),
// 		("x: v\nx:\n\t- a\n\tg: 2\n", "x(v)", "x.g", "2"),
// 	] {
// 		let mut doc = Document::parse(src);
// 		assert!(doc.get_string(field).is_ok(), "{src:?}");
// 		assert_eq!(doc.set_empty(path), shcl::SetStatus::Ok, "{src:?}");
// 		let back = Document::parse(&doc.to_canonical());
// 		assert_eq!(back.get_string(field).as_deref(), Ok(want), "{src:?}");
// 		assert_eq!(doc.get_string(field).as_deref(), Ok(want), "{src:?}");
// 		assert_eq!(doc.paths(), back.paths(), "{src:?}");
// 	}
// }
//
// /// A merge adds a list with a field under it as a new instance after an
// /// empty binding of its name. A comment or kept line left after the binding
// /// held the join off, though a reload joins the two (2026100520243961).
// #[test]
// fn a_merged_list_joins_an_empty_field_past_a_comment() {
// 	let _id = test_id("ddj9k");
// 	let layer = Document::parse("p:\n\ts:\n\t\t- 0\n\t\tc: 1\n");
// 	for base in [
// 		"p:\n\ts:\n\t# c\n",
// 		"p:\n\ts:\n\tk: [1\n",
// 		"p:\n\ts:\n\t# c\n\t\t# d\n",
// 		"p:\n\ts:\n\t# c\n\tt: 2\n",
// 	] {
// 		let mut doc = Document::parse(base);
// 		doc.merge(&layer);
// 		let text = doc.to_canonical();
// 		let back = Document::parse(&text);
// 		assert_eq!(back.to_canonical(), text, "{base:?}");
// 		assert_eq!(doc.paths(), back.paths(), "{base:?}");
// 		assert_eq!(doc.get_string("p.s.c").as_deref(), Ok("1"), "{base:?}");
// 		assert_eq!(back.get_string("p.s.c").as_deref(), Ok("1"), "{base:?}");
// 		assert_eq!(doc.instances("p.s").len(), 1, "{base:?}");
// 	}
// }
//
// /// A list that joins an empty binding brings its fields, and the binding's
// /// own kept line inside its block is written after them. A merge left it
// /// filed inside the block, so a remove of the last field wrote it before the
// /// kept line among the items, and a reload after it (2026100914525821).
// #[test]
// fn a_joined_list_files_the_bindings_lines_like_a_reload() {
// 	let _id = test_id("ddqs1");
// 	let mut doc = Document::parse("srv:\n\t[\n");
// 	doc.merge(&Document::parse("srv:\n\t- 1\n\t*\n\tb: 1\n"));
// 	let text = doc.to_canonical();
// 	assert_eq!(text, "srv:\n\t- 1\n\t*\n\tb: 1\n\t[\n");
// 	let mut back = Document::parse(&text);
// 	assert_eq!(doc.remove("srv.b"), 1);
// 	assert_eq!(back.remove("srv.b"), 1);
// 	assert_eq!(doc.to_canonical(), "srv:\n\t- 1\n\t*\n\t[\n");
// 	assert_eq!(back.to_canonical(), doc.to_canonical());
// 	// The write side's join, when a remove empties the binding.
// 	let mut doc = Document::parse("srv:\n\tx: 1\n\t[\n");
// 	doc.merge(&Document::parse("srv:\n\t- 1\n\t*\n\tb: 1\n"));
// 	assert_eq!(doc.remove("srv.x"), 1);
// 	let mut back = Document::parse(&doc.to_canonical());
// 	assert_eq!(doc.remove("srv.b"), 1);
// 	assert_eq!(back.remove("srv.b"), 1);
// 	assert_eq!(back.to_canonical(), doc.to_canonical());
// }
//
// /// The remove twin: the merge without the gap builds the list no text loads
// /// back, after a binding with a field. A remove that takes that field joins
// /// the list, and one that takes the list's field puts it in brackets, as a
// /// reload reads each.
// #[test]
// fn a_remove_settles_a_list_after_an_empty_field() {
// 	let _id = test_id("ddj9m");
// 	for (path, want) in [
// 		("p.s.x", "p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"),
// 		("p.s.c", "p:\n\ts:\n\t\tx: 1\n\ts: [0]\n"),
// 	] {
// 		let mut doc = Document::parse("p:\n\ts:\n\t\tx: 1\n");
// 		doc.merge(&Document::parse("p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"));
// 		assert!(doc.lost_count() > 0, "the list no text loads back");
// 		assert_eq!(doc.remove(path), 1);
// 		let text = doc.to_canonical();
// 		assert_eq!(text, want, "{path}");
// 		let back = Document::parse(&text);
// 		assert_eq!(back.to_canonical(), text, "{path}");
// 		assert_eq!(doc.paths(), back.paths(), "{path}");
// 		assert_eq!(doc.lost_count(), 0, "{path}");
// 	}
// }
//
// /// A load can build that list too, under a kept array line (E028). The
// /// canonical text writes the line as a comment and cannot load the list
// /// back, so that save refuses. The source text does, so with no edits the
// /// save that keeps lines writes it as it was.
// #[cfg_attr(
// 	miri,
// 	ignore = "saves to disk, and Miri has no fchown or directory fsync"
// )]
// #[test]
// fn a_list_the_source_loads_back_keeps_its_lines() {
// 	let _id = test_id("ddj53");
// 	let src = "c:\n\ts: 1\nc: [1]\n\tb(*): 1\n\t- 3\n\ta: 2\n";
// 	let doc = Document::parse_keep_lines(src, Strictness::Standard).unwrap();
// 	assert_eq!(doc.lost_count(), 2, "the wildcard line and the item");
// 	assert_eq!(doc.to_text_keep_lines(), (src.to_string(), true));
// 	let dir = std::env::temp_dir().join(format!("shcl-sourcelist-{}", std::process::id()));
// 	std::fs::create_dir_all(&dir).unwrap();
// 	let f = dir.join("t.shcl");
// 	let fs = f.to_str().unwrap();
// 	std::fs::write(&f, src).unwrap();
// 	assert!(matches!(
// 		doc.save_file(fs),
// 		Err(shcl::SaveError::Refused { lost: 2, .. })
// 	));
// 	assert!(matches!(doc.save_file_keep_lines(fs), Ok(true)));
// 	assert_eq!(std::fs::read_to_string(&f).unwrap(), src);
// 	std::fs::remove_dir_all(&dir).unwrap();
// }

/// A field line under stacked items is kept and binds nothing (E001), and so
/// is an item after a field line (E008). Where an edit or a merge leaves one
/// that a reload would bind, it is written as a comment. Same fixture in
/// every runner.
#[test]
fn a_field_under_items_stays_kept() {
	let _id = test_id("deav2");
	let check = |doc: &Document, want: &str| {
		let text = doc.to_canonical();
		assert_eq!(text, with_stamp(want));
		let back = Document::parse(&text);
		assert_eq!(back.to_canonical(), text);
		assert_eq!(doc.paths(), back.paths(), "{text:?}");
		assert_eq!(doc.lost_count(), 0, "{text:?}");
		assert_eq!(back.lost_count(), 0, "{text:?}");
	};
	// The load keeps both lines, and the items around them still join.
	let src = "a:\n\t- x\n\tb: 1\n\t- y\nc:\n\td: 1\n\t- z\n\te: 2\n";
	let doc = Document::parse(src);
	let codes: Vec<_> = doc.diagnostics().iter().map(|d| (d.line, d.code)).collect();
	assert_eq!(codes, [(3, "E001"), (7, "E008")]);
	assert_eq!(
		doc.get_string_array("a"),
		Ok(vec!["x".to_string(), "y".to_string()])
	);
	assert!(doc.get_string("a.b").is_err());
	assert_eq!(doc.children("c"), ["d", "e"]);
	check(&doc, src);
	// A list after an empty binding of its name goes in brackets, so the
	// field line kept after its items is written as a comment.
	let mut doc = Document::parse("x: v\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n");
	assert_eq!(doc.set_empty("x(v)"), shcl::SetStatus::Ok);
	check(&doc, "x:\n\tf: 1\nx: [a, b]\n\t# g: 2\n");
	let mut doc = Document::parse("p:\n\ts:\n\t\tx: 1\n");
	doc.merge(&Document::parse("p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"));
	check(&doc, "p:\n\ts:\n\t\tx: 1\n\ts: [0]\n\t\t# c: 1\n");
	// A setter that replaces the list moves the kept line above it.
	let mut doc = Document::parse("a:\n\t- x\n\tb: 1\n\t- y\nd: 1\n");
	assert_eq!(doc.set_string_array("a", &["p", "q"]), shcl::SetStatus::Ok);
	check(&doc, "# b: 1\na:\n\t- p\n\t- q\nd: 1\n");
	// A remove of the field before it leaves the item where it would join.
	let mut doc = Document::parse("a:\n\tb: 1\n\t- x\n\tc: 2\n");
	assert_eq!(doc.remove("a.b"), 1);
	check(&doc, "a:\n\t# - x\n\tc: 2\n");
	assert_eq!(doc.remove("a.c"), 1);
	check(&doc, "a:\n\t# - x\n");
	// A line refused for its value still holds its level open under items,
	// for what is kept under it. A line that would bind through it is E001.
	let doc = Document::parse("a:\n\tb: x, , y\n\t\tno colon here\na: 1, , 2\n  - 0\n");
	check(
		&doc,
		"a: 1, , 2\na:\n\t- 0\n\tb: x, , y\n\t\tno colon here\n",
	);
	let src = "a:\n\t- 0\n\tb: x, , y\n\t\tc: 1\n\t\t- 2\n";
	let doc = Document::parse(src);
	let codes: Vec<_> = doc.diagnostics().iter().map(|d| (d.line, d.code)).collect();
	assert_eq!(codes, [(3, "E026"), (4, "E001"), (5, "E001")]);
	assert_eq!(doc.get_string_array("a"), Ok(vec!["0".to_string()]));
	check(&doc, src);
	// Once a merge brackets the list, such a line is a comment, at most one
	// level past the comment before it.
	let mut doc = Document::parse("a:\n\t- 0\n\tb: x, , y\n\t\tc: p, , q\n\t# note\n\t\t\td: 1\n");
	doc.merge(&Document::parse("z: 1\n"));
	check(
		&doc,
		"a: [0]\n\tb: x, , y\n\t\tc: p, , q\n\t# note\n\t\t# d: 1\nz: 1\n",
	);
}

/// An index can select a list, and a dotted line through it does what the
/// same field on the line under `srv(0):` does: an array line is kept for
/// the field (E028), and a field after stacked items is kept (E001). So no
/// load or merge builds a list with a field under it. Same fixture in every
/// runner.
#[test]
fn an_index_onto_a_list_takes_no_field() {
	let _id = test_id("decb2");
	let check = |doc: &Document, want: &str| {
		let text = doc.to_canonical();
		assert_eq!(text, with_stamp(want));
		let back = Document::parse(&text);
		assert_eq!(back.to_canonical(), text);
		assert_eq!(doc.paths(), back.paths(), "{text:?}");
		assert_eq!(doc.lost_count(), 0, "{text:?}");
		assert_eq!(back.lost_count(), 0, "{text:?}");
	};
	let codes = |doc: &Document| -> Vec<(usize, &'static str)> {
		doc.diagnostics().iter().map(|d| (d.line, d.code)).collect()
	};
	let src = "srv: [a]\nsrv(0).tls: on\n";
	let doc = Document::parse(src);
	assert_eq!(codes(&doc), [(1, "E028")]);
	assert_eq!(doc.get_string("srv.tls"), Ok("on".to_string()));
	assert_eq!(
		codes(&Document::parse("srv: [a]\nsrv(0):\n\ttls: on\n")),
		[(1, "E028")]
	);
	check(&doc, "srv: [a]\n\ttls: on\n");
	let src = "srv:\n\t- a\nsrv(0).tls: on\n";
	let doc = Document::parse(src);
	assert_eq!(codes(&doc), [(3, "E001")]);
	assert_eq!(doc.get_string_array("srv"), Ok(vec!["a".to_string()]));
	assert!(doc.get_string("srv.tls").is_err());
	// The emitter walks the index now, so the line stays as written, where a
	// reload keeps it again (2026102821334970, an_index_with_no_instance_stays_kept).
	// check(&doc, "srv:\n\t- a\n# srv(0).tls: on\n");
	// The 2M merge fuzz's case: the layer brought the list and the field.
	let mut doc = Document::parse("m: 1\n");
	doc.merge(&Document::parse("srv: [a]\nsrv(0).tls: on\n"));
	check(&doc, "m: 1\nsrv: [a]\n\ttls: on\n");
	let mut doc = Document::parse("m: 1\n");
	doc.merge(&Document::parse("srv:\n\t- a\nsrv(0).tls: on\n"));
	check(&doc, "m: 1\nsrv: [a]\n# srv(0).tls: on\n");
}

/// An index that selects no instance bound before it is kept (E003): the
/// line binds nothing, opens none of its path's fields, and nothing is lost.
/// Where a merge or an edit puts an instance above it, it is written as a
/// comment. One that opens a raw block is dropped with it. Same fixture in
/// every runner.
#[test]
fn an_index_with_no_instance_stays_kept() {
	let _id = test_id("dekxz");
	let codes = |doc: &Document| -> Vec<(usize, &'static str)> {
		doc.diagnostics().iter().map(|d| (d.line, d.code)).collect()
	};
	let check = |doc: &Document, want: &str| {
		let text = doc.to_canonical();
		assert_eq!(text, with_stamp(want));
		let back = Document::parse(&text);
		assert_eq!(back.to_canonical(), text);
		assert_eq!(doc.paths(), back.paths(), "{text:?}");
		assert_eq!(back.lost_count(), 0, "{text:?}");
	};
	let src = "a: 1\na(5).b: 2  # c\nx.a(0).b: 1\nh: \"open\n\tb(0).c: 1\na(3).d: [1, 2]\nz: 1\n";
	let doc = Document::parse(src);
	assert_eq!(
		codes(&doc),
		[
			(2, "E003"),
			(3, "E003"),
			(4, "E017"),
			(5, "E003"),
			(6, "E003")
		]
	);
	assert_eq!(doc.lost_count(), 0);
	assert_eq!(doc.paths(), ["a", "z"]);
	check(&doc, src);
	let doc = Document::parse("a: 1\na(5).b: ```\n\tbody: 1\n```\nz: 1\n");
	assert_eq!(codes(&doc), [(2, "E003")]);
	assert_eq!(doc.lost_count(), 1);
	// A dotted line onto stacked items through an index stays as written.
	let src = "srv:\n\t- a\nsrv(0).tls: on\n";
	check(&Document::parse(src), src);
	// A merge brings the instance above it.
	let mut doc = Document::parse("a: 1\na(1).b: 2\nz: 1\n");
	doc.merge(&Document::parse("a: 1\na: 2\n"));
	check(&doc, "a: 1\na: 2\n# a(1).b: 2\nz: 1\n");
	// An edit far above it gives the index one, and the document settles.
	let mut doc = Document::parse("p:\n\tx: bar\n\t\ty: 1\nw: 1\np.x(foo).y(0).z: 1\nq: 1\n");
	assert_eq!(codes(&doc), [(5, "E003")]);
	assert_eq!(doc.set_string("p.x", "foo"), shcl::SetStatus::Ok);
	check(
		&doc,
		"p:\n\tx: foo\n\t\ty: 1\nw: 1\n# p.x(foo).y(0).z: 1\nq: 1\n",
	);
	// It settled to the comment, as a save and a reload would have.
	assert_eq!(doc.set_string("p.x", "bar"), shcl::SetStatus::Ok);
	check(
		&doc,
		"p:\n\tx: bar\n\t\ty: 1\nw: 1\n# p.x(foo).y(0).z: 1\nq: 1\n",
	);
}

/// A set that makes a second instance with a value one already has folds it
/// into that one. The data is as it was, so the text is too: the kept lines
/// beside it stay, and only a comment written against it goes along. The
/// lines that ended the block went above the old instance, where one read as
/// a comment or bound (2026110312163204). A kept line among a stacked list's
/// items that names the list goes above it as the noted comment on the first
/// set, not the second (2026110312163205). Same fixture in every runner.
#[test]
fn a_set_that_folds_leaves_kept_lines() {
	let _id = test_id("detsb");
	let set = |src: &str, path: &str, text: &str| -> String {
		let mut doc = Document::parse(src);
		assert_eq!(doc.set_literal(path, text), shcl::SetStatus::Ok, "{src:?}");
		let out = doc.to_canonical();
		let back = Document::parse(&out);
		assert_eq!(back.to_canonical(), out);
		assert_eq!(doc.paths(), back.paths(), "{out:?}");
		assert_eq!(back.lost_count(), 0, "{out:?}");
		out.strip_suffix(&format!("{STAMP_LINE}\n"))
			.unwrap_or_else(|| panic!("no stamp: {out:?}"))
			.to_string()
	};
	for src in [
		"a:\n\tb: y\n\tc: 1\n\t- 1\n",
		"a: v\n\tb: y\n\tc: 1\n\t- 1\n",
		"a:\n\tb: y\n\tc: 1\n\tx(3).y: 1\n",
		"a:\n\tb: y\n\tc: 1\n\t-\n",
		"a:\n\tb: y\n\tc: 1\n\tq: [1\n",
		"a:\n\tb: y\n\tq: [1\n\t# note\nz: 1\n",
	] {
		assert_eq!(set(src, "a.b(z)", "y"), src);
	}
	let src = "c: 1\nb: y\n\tq: 1\nd: 1\n- 1\n";
	assert_eq!(set(src, "b(a)", "y"), src);
	// An instance set to an earlier one's value.
	assert_eq!(
		set(
			"a:\n\tb: y\n\t# note\n\tq: [1\n\t# against\n\tb: x\n\tz: 1\n",
			"a.b(x)",
			"y"
		),
		"a:\n\t# against\n\tb: y\n\t# note\n\tq: [1\n\tz: 1\n"
	);
	// The two instances' fields fold too. A kept line beside one stays
	// beside it, after the block it folded into.
	assert_eq!(
		set(
			"b: y\n\tk:\n\t\tm: 1\n\t\tq: [1\nb: x\n\tp: [2\n\tk:\n\t\tm: 1\n\t\t- 2\n",
			"b(x)",
			"y"
		),
		"b: y\n\tk:\n\t\tm: 1\n\t\tq: [1\n\t\t- 2\n\tp: [2\n"
	);
	let once = set("a:\n\t- 1\n\ta: [1, 2\n\t- 2\n", "a", "1");
	assert_eq!(
		once,
		"# a: [1, 2  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing ']' on the line\na: 1\n"
	);
	assert_eq!(set(&once, "a", "1"), once);
}

/// A line kept in a leaf's block stays in the merged block when the other
/// layer replaces the leaf, as it does when a setter changes the leaf in
/// place. It went to the root, above the field, where an item reloaded as
/// E007. Same fixture in every runner.
#[test]
fn a_replaced_leaf_keeps_the_lines_kept_in_its_block() {
	let _id = test_id("dekz1");
	for (src, want, code) in [
		(
			"val: 1\n\ta: [1\nz: 2\n",
			"val: 1\n\ta: [1\n\ta: [1\nz: 2\n",
			"E019",
		),
		(
			"val: 1\n\t- e\nz: 2\n",
			"val: 1\n\t- e\n\t- e\nz: 2\n",
			"E011",
		),
	] {
		let mut doc = Document::parse(src);
		doc.merge(&Document::parse(src));
		let text = doc.to_canonical();
		assert_eq!(text, with_stamp(want));
		let back = Document::parse(&text);
		assert_eq!(back.to_canonical(), text);
		assert_eq!(back.lost_count(), 0, "{text:?}");
		let codes: Vec<(usize, &str)> = back
			.diagnostics()
			.iter()
			.map(|d| (d.line, d.code))
			.collect();
		assert_eq!(codes, [(2, code), (3, code)]);
	}
}

#[test]
fn lost_and_save_gate() {
	let _id = test_id("dbcxe");
	// Content-malformed lines are retained as trivia (lost_count 0, the line
	// survives a save); position-dependent drops count as lost and make
	// save_file refuse until the caller opts into save_file_lossy. Same
	// fixture in every runner.
	let mut kept = Document::parse("a: 1\nsquare-miles 300\nb: 2\n");
	assert_eq!(kept.lost_count(), 0);
	assert!(kept.to_canonical().contains("square-miles 300\n"));
	// An indent matching no level is kept as written when it holds a space,
	// which no level the emitter writes can equal, and lost when it is tabs.
	let spaced = Document::parse("a:\n\tb: 1\n  c: 2\n\td: 3\n");
	assert_eq!(spaced.lost_count(), 0);
	assert_eq!(
		spaced.to_canonical(),
		"a:\n\tb: 1\n  c: 2\n\td: 3\n## SHCL format 3.0\n"
	);
	let mut lost = Document::parse("a:\n\t\tb: 1\n\tc: 2\n");
	assert_eq!(lost.lost_count(), 1);
	let dir = std::env::temp_dir().join(format!("shcl-lostgate-{}", std::process::id()));
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("t.shcl");
	let fs = f.to_str().unwrap();
	assert!(kept.save_file(fs).is_ok());
	let (back, _) = Document::load_file(fs);
	assert!(back.to_canonical().contains("square-miles 300\n"));
	assert!(lost.save_file(fs).is_err());
	// lost never read what kept wrote there.
	std::fs::remove_file(&f).unwrap();
	assert!(lost.save_file_lossy(fs).is_ok());
	// A refusal and a failed write are separate values, not two spellings of one
	// message, and the gate answers before any i/o - so an unwritable path still
	// reports the refusal. Same fixture in every runner.
	let bad = dir.join("nope").join("t.shcl");
	let bads = bad.to_str().unwrap();
	assert!(matches!(kept.save_file(bads), Err(shcl::SaveError::Io(_))));
	assert!(matches!(
		lost.save_file(bads),
		Err(shcl::SaveError::Refused { lost: 1, .. })
	));
	// A save that keeps lines writes the dropped line back as it was, so it
	// refuses only when it falls back to canonical. Here removing the line
	// above it would make it a child of `a`.
	let mut keep =
		Document::parse_keep_lines("a:\n\t\tb: 1\n\tc: 2\n", Strictness::Standard).unwrap();
	assert_eq!(keep.set_int("a.b", 5), shcl::SetStatus::Ok);
	std::fs::remove_file(&f).unwrap();
	assert!(matches!(keep.save_file_keep_lines(fs), Ok(true)));
	assert_eq!(
		std::fs::read_to_string(fs).unwrap(),
		"a:\n\t\tb: 5\n\tc: 2\n## SHCL format 3.0\n"
	);
	assert_eq!(keep.remove("a.b"), 1);
	assert!(matches!(
		keep.save_file_keep_lines(fs),
		Err(shcl::SaveError::Refused { lost: 1, .. })
	));
	let _ = std::fs::remove_file(&f);
	let _ = std::fs::remove_dir(&dir);
}

#[test]
fn strict_failure_carries_document() {
	let _id = test_id("daqsp");
	// A failed strict load hands back the document and names the first
	// failures in the message - the diagnostics are the point.
	let e = Document::parse_with("ok: 1\n: nope\n", Strictness::Strict).unwrap_err();
	assert!(!e.diagnostics.is_empty());
	assert_eq!(e.document.read_int("ok").value, 1);
	let msg = e.to_string();
	assert!(msg.contains("; line "), "{}", msg);
}

#[test]
fn raw_is_source_text() {
	let _id = test_id("daqsg");
	// raw: the verbatim value span from the source line, quotes and all - not
	// the canonical form, which rewrites `[a,  "b c"]` to `[a, "b c"]`. Same
	// fixture in every runner whose read result exposes raw (the C read
	// structs deliberately do not).
	let doc = Document::parse("regex: \"^\\d{2,3}$\"\nlist: [a,  \"b c\"]\n");
	assert_eq!(
		doc.read_string("regex").raw.as_deref(),
		Some("\"^\\d{2,3}$\"")
	);
	assert_eq!(
		doc.read_string_array("list").raw.as_deref(),
		Some("[a,  \"b c\"]")
	);
	// A written value has no source spelling; raw falls back to display. The
	// selector's escaped spelling must reach the existing instance.
	let mut doc2 = Document::parse("who: 'q\"uote'\n");
	assert_eq!(
		doc2.set_int("who(\"q◉DQUOTE◉uote\").n", 5),
		shcl::SetStatus::Ok
	);
	assert_eq!(doc2.count("who"), 1);
	let r = doc2.read_int("who('q\"uote').n");
	assert_eq!((r.value, r.status), (5, shcl::Status::Good));
	assert_eq!(doc2.read_int("who('q\"uote').n").raw.as_deref(), Some("5"));
}

#[test]
fn paths_enumeration_shape() {
	let _id = test_id("dacx2");
	// paths(): file order, deduplicated, non-bare segments quoted so every
	// path resolves. Same fixture is pinned in every runner.
	let doc = Document::parse("a: 1\na.b: 2\n\"q n\": 3\nx:\n\tb: 4\nx.b: 5\n");
	assert_eq!(doc.paths(), vec!["a", "a.b", "\"q n\"", "x", "x.b"]);
	for p in doc.paths() {
		assert!(doc.count(&p) >= 1, "emitted path does not resolve: {}", p);
	}
	// quote_segment: same spelling both directions, injection-safe.
	assert_eq!(quote_segment("port"), "port");
	assert_eq!(quote_segment("q n"), "\"q n\"");
	assert_eq!(quote_segment("a.b"), "\"a.b\"");
	let r = doc.read_int(&quote_segment("q n"));
	assert_eq!((r.value, r.status), (3, shcl::Status::Good));
}

#[cfg_attr(
	miri,
	ignore = "a 2000-deep chain never finishes under Miri (2026102106592600)"
)]
#[test]
fn generation_bounds_a_multiplying_schema() {
	let _id = test_id("das80");
	// A chain longer than the nesting cap would outrun the stack if it were
	// followed all the way down; it is noted like a re-entering mount instead.
	// Too big for a golden, so it is pinned here (like the depth-cap case).
	let mut s = String::new();
	for i in 0..2000 {
		s.push_str(&format!(
			"fragment: f{}\n\tfield: c{}\n\t\tinherits: f{}\n",
			i,
			i,
			i + 1
		));
	}
	s.push_str("fragment: f2000\n\tfield: leaf\nfield: top\n\tinherits: f0\n");
	let out = generate(&Document::parse(&s), false).expect("deep chain should generate");
	assert!(
		out.contains("weren't generated"),
		"deep chain should be noted, not expanded"
	);
	// And what it does emit still loads clean, which is generation's promise.
	assert_eq!(Document::parse(&out).diagnostics().len(), 0);

	// Fragments mounted at two paths each double per level. Past the field
	// ceiling that is a schema fault, not an output nothing can hold.
	let mut b = String::new();
	for i in 0..26 {
		b.push_str(&format!(
			"fragment: g{}\n\tfield: a\n\t\tinherits: g{}\n\tfield: b\n\t\tinherits: g{}\n",
			i,
			i + 1,
			i + 1
		));
	}
	b.push_str("fragment: g26\n\tfield: leaf\nfield: top\n\tinherits: g0\n");
	let err = generate(&Document::parse(&b), false).expect_err("multiplying schema should fault");
	assert_eq!(err.len(), 1);
	assert_eq!(err[0].code, "V096");
}

#[test]
fn one_shot_load_reports_a_broken_schema() {
	let _id = test_id("das92");
	// A schema that does not load would otherwise drop the constraints on its
	// broken lines, or report every field as unknown - blaming the document.
	// Same fixture in every runner.
	let schema = "field: apikey\n\ttype: string\n  required: true\n";
	let doc = Document::load_and_validate("host: example\n", schema, Strictness::Standard).unwrap();
	let ds = doc.diagnostics();
	assert_eq!(ds.len(), 1, "expected only the schema fault, got {:?}", ds);
	assert_eq!(ds[0].code, "V099");
	assert_eq!(doc.error_count(), 1);
	// A schema that loads still validates normally.
	let ok = Document::load_and_validate("host: example\n", "field: host\n", Strictness::Standard)
		.unwrap();
	assert_eq!(ok.error_count(), 0);
	// An empty schema still means "skip validation", not "everything unknown".
	let none = Document::load_and_validate("host: example\n", "", Strictness::Standard).unwrap();
	assert_eq!(none.error_count(), 0);
}

#[test]
fn validate_and_generate_report_a_broken_schema() {
	let _id = test_id("ddnz8");
	// The quote never closes, so the max line is lost and a parse then
	// validate passed 99999 with no word. Same fixture in every runner.
	let schema = Document::parse("field: port\n\ttype: int\n\tmax: \"65535\n");
	let vs = Document::parse("port: 99999\n").validate(&schema);
	let codes: Vec<&str> = vs.iter().map(|d| d.code).collect();
	assert_eq!(codes, ["V099"]);
	assert_eq!((vs[0].line, vs[0].severity), (0, shcl::Severity::Error));
	let err = generate(&schema, true).expect_err("a starter from a schema that did not load");
	let codes: Vec<&str> = err.iter().map(|d| d.code).collect();
	assert_eq!(codes, ["V099"]);
	// A document that came through load_and_validate holds V codes of its own,
	// and they are not load errors when it is used as a schema.
	let checked =
		Document::load_and_validate("field: port\n", "field: other\n", Strictness::Standard)
			.unwrap();
	assert_eq!(checked.diagnostics()[0].code, "V001");
	assert!(Document::parse("port: 1\n").validate(&checked).is_empty());
}

#[test]
fn quote_segment_backslash_round_trips() {
	let _id = test_id("das9v");
	// A name ending in a backslash: the quoted spelling must not let the
	// closing quote be read as an escape pair.
	let mut doc = Document::new();
	let p = quote_segment("a\\");
	assert_eq!(
		doc.set_int(&p, 7),
		shcl::SetStatus::Ok,
		"path from quote_segment must be writable"
	);
	let r = doc.read_int(&p);
	assert_eq!((r.value, r.status), (7, shcl::Status::Good));
	// Survives emit + reparse, and every enumerated path still resolves.
	let re = Document::parse(&doc.to_canonical());
	assert_eq!(re.read_int(&p).value, 7);
	for path in re.paths() {
		assert!(
			re.count(&path) >= 1,
			"emitted path does not resolve: {}",
			path
		);
	}
	// Runs of backslashes: only a dangling odd run doubles.
	for name in ["\\", "a\\\\", "b\\\\\\", "\\.x"] {
		let mut d2 = Document::new();
		let q = quote_segment(name);
		assert_eq!(
			d2.set_int(&q, 3),
			shcl::SetStatus::Ok,
			"unwritable path for {:?}",
			name
		);
		assert_eq!(d2.read_int(&q).value, 3, "value lost for {:?}", name);
	}
}

#[test]
fn repeat_suppression_uses_parsed_leaf() {
	let _id = test_id("das9w");
	// A quoted last segment with a dot must not disavow an unrelated field
	// that happens to have the split-off text.
	let schema = Document::parse("field: 'a.\"b.c\"'\n\trepeat: [0, 5]\nfield: c\n");
	let doc = Document::parse("c: 1\nc: 2\n");
	let mut diags = doc.diagnostics().to_vec();
	assert_eq!(diags.iter().filter(|d| d.code == "H001").count(), 1);
	shcl::suppress_declared_repeats(&schema, &mut diags);
	assert_eq!(
		diags.iter().filter(|d| d.code == "H001").count(),
		1,
		"hint on 'c' wrongly suppressed by the a.\"b.c\" repeat"
	);
	// The declared leaf itself stays disavowed, quoted dot and all.
	let doc2 = Document::parse("a:\n\t\"b.c\": 1\n\t\"b.c\": 2\n");
	let mut d2 = doc2.diagnostics().to_vec();
	assert_eq!(d2.iter().filter(|d| d.code == "H001").count(), 1);
	shcl::suppress_declared_repeats(&schema, &mut d2);
	assert_eq!(d2.iter().filter(|d| d.code == "H001").count(), 0);
}

// A path the scanner refuses, or one with a value part, is BadPath on every
// read with a status, where a path that parses and finds nothing stays
// NotFound. The no-status calls give their empty answer and `_or` its
// default. Same fixture in every runner.
#[test]
fn bad_path_reads_say_bad_path() {
	let _id = test_id("ddp69");
	use shcl::Status::{BadPath, Good, Multiple, NotFound};
	let doc = Document::parse("site: a\n\tport: 1\n");
	assert_eq!(doc.read_int("site(0).port").status, Good);
	assert_eq!(doc.read_int("nope").status, NotFound);
	let bad = [
		"site[0].port",
		"site(.port",
		"site..port",
		"",
		"user name",
		"site.port: 1",
		"h:p",
	];
	for p in bad {
		let r = doc.read_int(p);
		assert_eq!(
			(r.status, r.value, r.raw.is_none()),
			(BadPath, 0, true),
			"{p:?}"
		);
		assert_eq!(doc.read_float(p).status, BadPath, "{p:?}");
		assert_eq!(doc.read_bool(p).status, BadPath, "{p:?}");
		assert_eq!(doc.read_string(p).status, BadPath, "{p:?}");
		assert_eq!(doc.read_raw(p).status, BadPath, "{p:?}");
		assert_eq!(doc.read_raw_info(p).status, BadPath, "{p:?}");
		assert_eq!(doc.read_datetime(p).status, BadPath, "{p:?}");
		assert_eq!(doc.read_duration(p, None).status, BadPath, "{p:?}");
		assert_eq!(doc.read_size(p, None, false).status, BadPath, "{p:?}");
		let a = doc.read_int_array(p);
		assert_eq!(
			(a.status, a.value.len(), a.slots.len()),
			(BadPath, 0, 0),
			"{p:?}"
		);
		assert_eq!(doc.read_float_array(p).status, BadPath, "{p:?}");
		assert_eq!(doc.read_bool_array(p).status, BadPath, "{p:?}");
		assert_eq!(doc.read_string_array(p).status, BadPath, "{p:?}");
		assert_eq!(doc.read_datetime_array(p).status, BadPath, "{p:?}");
		assert_eq!(doc.get_int(p), Err(BadPath), "{p:?}");
		assert_eq!(doc.get_string_array(p), Err(BadPath), "{p:?}");
		assert_eq!(doc.get_int_or(p, 8), 8, "{p:?}");
		assert_eq!(doc.count(p), 0, "{p:?}");
		assert!(doc.instances(p).is_empty(), "{p:?}");
		if !p.is_empty() {
			assert!(doc.children(p).is_empty(), "{p:?}");
		}
	}
	// The empty path is the top level for children(), as documented.
	assert_eq!(doc.children(""), vec!["site".to_string()]);
	// Last in the order, so a worst-of aggregate puts it on top.
	assert!(BadPath > Multiple);
	assert_eq!(BadPath.to_string(), "BadPath");
}

// The list reads' status twins: BadPath for a path that cannot be read,
// NotFound for one that matches nothing, Good otherwise, with the value the
// plain call gives. Same fixture in every runner.
#[test]
fn list_reads_say_bad_path() {
	let _id = test_id("ddq60");
	use shcl::Status::{BadPath, Good, NotFound};
	let doc = Document::parse("site: a\n\tport: 1\nsite: b\n");
	let c = doc.read_count("site");
	assert_eq!((c.value, c.status, c.line), (2, Good, 0));
	let c = doc.read_count("site(0)");
	assert_eq!((c.value, c.status, c.line), (1, Good, 1));
	// An unresolved wildcard slot still counts, as in count().
	let c = doc.read_count("site(*).port");
	assert_eq!((c.value, c.status), (2, Good));
	assert_eq!(doc.read_count("nope").status, NotFound);
	assert_eq!(doc.read_count("nope(*)").status, NotFound);
	let i = doc.read_instances("site");
	assert_eq!(
		(i.value, i.status),
		(vec!["a".to_string(), "b".to_string()], Good)
	);
	let i = doc.read_instances("site(*).port");
	assert_eq!(
		(i.value, i.status),
		(vec!["1".to_string(), String::new()], Good)
	);
	assert_eq!(doc.read_instances("nope").status, NotFound);
	let k = doc.read_children("site(0)");
	assert_eq!(
		(k.value, k.status, k.line),
		(vec!["port".to_string()], Good, 1)
	);
	// An empty section is Good, a missing one NotFound.
	let k = doc.read_children("site(1)");
	assert_eq!((k.value.len(), k.status), (0, Good));
	assert_eq!(doc.read_children("nope").status, NotFound);
	let k = doc.read_children("");
	assert_eq!(
		(k.value.join("|"), k.status),
		("site|site".to_string(), Good)
	);
	for p in [
		"site[0].port",
		"site(.port",
		"site..port",
		"",
		"user name",
		"site.port: 1",
		"h:p",
	] {
		let c = doc.read_count(p);
		assert_eq!((c.value, c.status, c.slots.len()), (0, BadPath, 0), "{p:?}");
		let i = doc.read_instances(p);
		assert_eq!((i.value.len(), i.status), (0, BadPath), "{p:?}");
		if !p.is_empty() {
			let k = doc.read_children(p);
			assert_eq!((k.value.len(), k.status), (0, BadPath), "{p:?}");
		}
	}
}

// The other path calls' status twins: BadPath for a path that cannot be
// read, NotFound for one that reaches nothing, Multiple where a single-node
// call meets several. Same fixture in every runner.
#[test]
fn path_twins_say_bad_path() {
	let _id = test_id("ddrha");
	use shcl::Status::{BadPath, Good, Multiple, NotFound};
	let text = "# about site\nsite: a\n\tport: 1\nsite: b\nName: x\n";
	let mut doc = Document::parse(text);
	let l = doc.read_line("site(0)");
	assert_eq!((l.value, l.status, l.line), (2, Good, 2));
	assert_eq!(
		(doc.read_line("site").value, doc.read_line("site").status),
		(0, Multiple)
	);
	assert_eq!(doc.read_line("site(*).port").status, Multiple);
	assert_eq!(doc.read_line("nope").status, NotFound);
	let a = doc.read_authored_name("name");
	assert_eq!((a.value.as_str(), a.status, a.line), ("Name", Good, 5));
	let a = doc.read_authored_name("site");
	assert_eq!((a.value.as_str(), a.status), ("", Multiple));
	assert_eq!(doc.read_authored_name("nope").status, NotFound);
	let l = doc.read_lines("site");
	assert_eq!((l.value, l.status), (vec![2, 4], Good));
	// An unresolved wildcard slot still counts, as in read_count().
	let l = doc.read_lines("site(*).port");
	assert_eq!((l.value, l.status), (vec![3, 0], Good));
	assert_eq!(doc.read_lines("nope").status, NotFound);
	assert_eq!(doc.read_lines("nope(*)").status, NotFound);
	let c = doc.read_comments("site");
	assert_eq!(
		(c.value, c.status),
		(vec!["# about site".to_string()], Good)
	);
	// A node with no comment is Good, a missing one NotFound, and so is a
	// wildcard whose slots all miss.
	let c = doc.read_comments("site(1)");
	assert_eq!((c.value.len(), c.status, c.line), (0, Good, 4));
	assert_eq!(doc.read_comments("nope").status, NotFound);
	assert_eq!(doc.read_comments("site(*).nope").status, NotFound);
	let e = doc.read_exists("site(*).port");
	assert_eq!((e.value, e.status, e.line), (true, Good, 3));
	let e = doc.read_exists("site(*).nope");
	assert_eq!((e.value, e.status), (false, NotFound));
	assert_eq!(doc.read_exists("nope").status, NotFound);
	for p in [
		"site[0].port",
		"site(.port",
		"site..port",
		"",
		"user name",
		"site.port: 1",
		"h:p",
	] {
		let l = doc.read_line(p);
		assert_eq!((l.value, l.status, l.slots.len()), (0, BadPath, 0), "{p:?}");
		let a = doc.read_authored_name(p);
		assert_eq!((a.value.as_str(), a.status), ("", BadPath), "{p:?}");
		let l = doc.read_lines(p);
		assert_eq!((l.value.len(), l.status), (0, BadPath), "{p:?}");
		let c = doc.read_comments(p);
		assert_eq!((c.value.len(), c.status), (0, BadPath), "{p:?}");
		let e = doc.read_exists(p);
		assert_eq!((e.value, e.status), (false, BadPath), "{p:?}");
		let r = doc.try_clear_comments(p);
		assert_eq!((r.value, r.status), (0, BadPath), "{p:?}");
		let r = doc.try_remove(p);
		assert_eq!((r.value, r.status), (0, BadPath), "{p:?}");
	}
	assert_eq!(doc.to_canonical(), Document::parse(text).to_canonical());
	// A node a setter built has no source line, and says Good.
	assert_eq!(doc.set_int("built", 1), shcl::SetStatus::Ok);
	let l = doc.read_line("built");
	assert_eq!((l.value, l.status), (0, Good));
	let r = doc.try_clear_comments("site(1)");
	assert_eq!((r.value, r.status, r.line), (0, Good, 4));
	assert_eq!(doc.try_clear_comments("nope").status, NotFound);
	let r = doc.try_clear_comments("site");
	assert_eq!((r.value, r.status), (1, Good));
	let r = doc.try_remove("site(*).port");
	assert_eq!((r.value, r.status, r.line), (1, Good, 3));
	let r = doc.try_remove("site(*).port");
	assert_eq!((r.value, r.status), (0, NotFound));
	assert_eq!(doc.try_remove("nope").status, NotFound);
	let r = doc.try_remove("site");
	assert_eq!((r.value, r.status), (2, Good));
}

#[test]
fn huge_selector_index_is_not_found() {
	let _id = test_id("das9x");
	// An index at or past 2^32 must report not-found on every target width,
	// never wrap into a live element (pins the contract; 64-bit passes either way).
	let doc = Document::parse("a: 1\na: 2\n");
	assert_eq!(doc.read_int("a(4294967296)").status, shcl::Status::NotFound);
	assert_eq!(
		doc.read_int("a(18446744073709551615)").status,
		shcl::Status::NotFound
	);
	assert_eq!(doc.count("a(4294967296)"), 0);
	assert_eq!(
		doc.check_set_path("a(4294967296)"),
		shcl::SetStatus::NoSuchIndex
	);
	let mut w = Document::parse("a: 1\na: 2\n");
	assert_ne!(w.set_int("a(4294967296)", 9), shcl::SetStatus::Ok);
	// In-range still works.
	assert_eq!(doc.read_int("a(1)").value, 2);
}

// A selector is written in parens. One in brackets is the old spelling: a
// file line is E029 and kept, and a lookup, a setter or a schema path in
// brackets is refused. A body starting with `#`, the old index, is refused
// too. Same fixture in every runner.
#[test]
fn bracket_selectors_are_the_old_spelling() {
	let _id = test_id("ddkd4");
	let mut doc = Document::parse("srv: web\n\tport: 80\nsrv[web]:\n\thost: h\n");
	let d = doc.diagnostics();
	assert_eq!((d.len(), d[0].code, d[0].line), (1, "E029", 3), "{d:?}");
	assert_eq!(doc.lost_count(), 0);
	assert_eq!(doc.read_string("srv(web).host").value, "h");
	assert_eq!(doc.count("srv"), 1);
	// Was NotFound until reads got BadPath (2026100717500001).
	// assert_eq!(
	// 	doc.read_string("srv[web].host").status,
	// 	shcl::Status::NotFound
	// );
	assert_eq!(
		doc.read_string("srv[web].host").status,
		shcl::Status::BadPath
	);
	assert_eq!(doc.count("srv[web]"), 0);
	assert_eq!(doc.check_set_path("srv[web].x"), shcl::SetStatus::BadPath);
	assert_eq!(doc.check_set_path("srv(#0).x"), shcl::SetStatus::BadPath);
	assert_eq!(doc.check_set_path("srv(0).x"), shcl::SetStatus::Ok);
	assert_ne!(doc.set_int("srv[web].x", 1), shcl::SetStatus::Ok);
	assert_eq!(doc.set_int("srv(web).x", 1), shcl::SetStatus::Ok);
	assert!(doc.to_canonical().starts_with("srv[web]:\nsrv: web\n"));
	let mut tok = Tokens::default();
	tokenize("a(x).b[y].c: 1", b':', false, Rules::Current, &mut tok);
	assert_eq!(tok.bracket_selector, Some(6));
	tokenize("a(x).b(y).c: 1", b':', false, Rules::Current, &mut tok);
	assert_eq!(tok.bracket_selector, None);
	let schema = Document::parse("field: \"srv[*].port\"\n");
	let v = Document::parse("srv: a\n").validate(&schema);
	assert!(
		v.iter()
			.any(|d| d.code == "V093" && d.message.contains("parens")),
		"{v:?}"
	);
}

// A parent whose default is an array has no selector a child line can use,
// since a selector matches one plain value. Generation refuses it rather
// than write a child that makes another instance.
#[test]
fn init_refuses_a_child_of_an_array_parent() {
	let _id = test_id("ddkd5");
	let schema = Document::parse(
		"field: tags\n\trequired: yes\n\tdefault: [a]\nfield: tags.k\n\trequired: yes\n",
	);
	let err = generate(&schema, true).expect_err("a child of an array parent generated");
	assert!(
		err.iter()
			.any(|d| d.code == "V097" && d.message.contains("no selector spelling")),
		"{err:?}"
	);
}

#[test]
fn nul_name_does_not_satisfy_a_dotted_schema_path() {
	let _id = test_id("dasb1");
	// The unknown-field chain key is length-prefixed, not NUL-joined: a single
	// field whose name literally contains a NUL must not impersonate the
	// two-segment path x.y. Same fixture in every runner.
	let schema = Document::parse("field: x.y\n");
	let doc = Document::parse("\"x\u{0}y\": 1\n");
	let vs = doc.validate(&schema);
	assert_eq!(vs.len(), 1, "NUL-bearing name slipped past the sweep");
	assert_eq!(vs[0].code, "V001");
	assert!(vs[0].message.starts_with("unknown field "));
	// The genuinely two-segment spelling still validates clean.
	let ok = Document::parse("x:\n\ty: 1\n");
	assert!(ok.validate(&schema).is_empty());
}

/// The alphabet the setter round-trip fixture draws from: every character
/// that means something to the tokenizer, plus a blank the load trims and a
/// no-break space it does not. Same fixture in every runner.
const SETTER_SOUP: &[&str] = &[
	"\"", "'", "\\", "#", ",", "[", "]", "\r", "\n", " ", "\t", "\u{a0}", "a",
];

/// Every string of one and two characters over that alphabet, and the empty
/// string.
fn soup_inputs() -> Vec<String> {
	let mut out = vec![String::new()];
	for a in SETTER_SOUP {
		out.push((*a).to_string());
		for b in SETTER_SOUP {
			out.push(format!("{}{}", a, b));
		}
	}
	out
}

/// Digits past 32 bits read as the largest 32-bit number, a newer format, in
/// every binding (20260926 item 9, 2026101514324705).
#[test]
fn format_version_caps_at_32_bits() {
	let _id = test_id("dd6yh");
	assert_eq!(
		format_version("##    Format   4294967295\na: 1\n"),
		Some(4294967295)
	);
	// Read as this major until 2026101514324705, which made a file naming
	// one too big a beta file to `upgrade --from=2.0`.
	// assert_eq!(
	// 	format_version("##    Format   4294967296\na: 1\n"),
	// 	Some(FORMAT_MAJOR)
	// );
	assert_eq!(
		format_version("##    Format   4294967296\na: 1\n"),
		Some(u32::MAX)
	);
}

/// The format constants agree with each other, and every name in the format
/// table reads as its major after either stamp head (2026111702033119).
#[test]
fn format_names_read() {
	let _id = test_id("dfdqv");
	let current = format!("{}.{}", FORMAT_MAJOR, FORMAT_MINOR);
	assert_eq!(STAMP_LINE, format!("{}{}", STAMP_HEAD, current));
	assert_eq!(
		FORMAT_NAMES[FORMAT_NAMES.len() - 1],
		(current.as_str(), current.as_str())
	);
	let mut seen: Vec<&str> = Vec::new();
	for (name, format) in FORMAT_NAMES {
		assert!(!seen.contains(&name), "{} twice", name);
		assert!(
			name == format || seen.contains(&format),
			"{} names {} before its row",
			name,
			format
		);
		assert_eq!(name.split('-').next(), format.split('-').next(), "{}", name);
		seen.push(name);
		let major: u32 = name.split('.').next().unwrap().parse().unwrap();
		// Only the stamps shcl wrote read; a pin's or an older format's name is ignored (2026120908123388).
		for head in [STAMP_HEAD, FORMAT_LINE_HEAD] {
			let text = format!("a: 1\n{}{}\n", head, name);
			let r = read_format_version(&text);
			if name == current {
				assert_eq!(
					(r.value, r.status, r.line),
					(major, shcl::Status::Good, 2),
					"{:?}",
					text
				);
				assert_eq!(r.raw.as_deref(), Some(name), "{:?}", text);
			} else {
				assert_eq!(r.status, shcl::Status::NotFound, "{:?}", text);
			}
		}
	}
}

/// A text's format comes from its stamp, then its mtime, and the newest
/// format they leave (2026111907075423). The same rows are in every
/// binding's runner. The mtimes are Unix seconds at UTC.
#[test]
fn a_file_format_comes_from_its_stamp_and_mtime() {
	let _id = test_id("dfgvd");
	let plain = "a: 1\n";
	let beta1 = "a: 1\n##    Format   3\n";
	let cases: [(&str, Option<i64>, Option<&str>); 24] = [
		(plain, None, Some("3.0")),
		(plain, Some(1784505600), Some("1.0")),     // 2026-07-20
		(plain, Some(1785758400), Some("1.1")),     // 2026-08-03 12:00, the day before
		(plain, Some(1785715199), Some("1.0")),     // 2026-08-02 23:59:59
		(plain, Some(1788220800), Some("2.0")),     // 2026-09-01
		(plain, Some(1791590400), Some("3.0-a37")), // 2026-10-10
		(plain, Some(1793750400), Some("3.0")),     // 2026-11-04
		(plain, Some(1782864000), Some("3.0")),     // 2026-07-01, before any format
		(plain, Some(-1), Some("3.0")),
		(beta1, None, Some("3.0")),
		(beta1, Some(1790553600), Some("3.0-30d")), // 2026-09-28
		(beta1, Some(1792800000), Some("3.0-a65")), // 2026-10-24
		(beta1, Some(1792796400), Some("3.0-9ef")), // 2026-10-23 23:00
		(beta1, Some(1788220800), Some("3.0")),     // 2026-09-01, older than the stamp
		// A pin's or an older format's stamp is ignored, so the mtime decides (2026120908123388).
		("## SHCL format 3.0-231\n", Some(1784505600), Some("1.0")),
		(
			"\u{feff}## SHCL format 2.0\na: 1\n",
			Some(1794268800),
			Some("3.0"),
		),
		("##    Format   1\n", Some(1794268800), Some("3.0")), // 2026-11-10
		("##    Format   1\n", Some(1784505600), Some("1.0")),
		(
			"## SHCL format 3.0-zzz\n",
			Some(1791158400),
			Some("3.0-a37"),
		), // 2026-10-05
		("## SHCL format 1.2\n", Some(1788220800), Some("2.0")),
		("##    Format   3x\n", Some(1788220800), Some("2.0")),
		("## SHCL format 3.1\n", Some(1788220800), None),
		("##    Format   4\n", None, None),
		(
			"a: ~~~\n##    Format   3\n~~~\n",
			Some(1788220800),
			Some("2.0"),
		),
	];
	for (text, mtime, want) in cases {
		assert_eq!(find_format(text, mtime), want, "{:?} at {:?}", text, mtime);
	}
	// Of FORMAT_NAMES, only this format's stamp settles it; any other is ignored and the mtime decides (2026120908123388).
	for (name, format) in FORMAT_NAMES {
		let text = format!("a: 1\n{}{}\n", STAMP_HEAD, name);
		assert_eq!(
			find_format(&text, Some(1784505600)),
			Some(if name == "3.0" { format } else { "1.0" }),
			"{}",
			name
		);
	}
	// Day by day, a text without a stamp goes through every format in order.
	let own: Vec<&str> = FORMAT_NAMES
		.iter()
		.filter(|(n, f)| n == f)
		.map(|(n, _)| *n)
		.collect();
	let mut seen: Vec<&str> = Vec::new();
	for day in 20648..20770_i64 {
		let f = find_format(plain, Some(day * 86400 + 43200)).unwrap_or_default();
		if seen.last() != Some(&f) {
			seen.push(f);
		}
	}
	assert_eq!(seen, own);
}

/// Of the formats a text's stamp and mtime leave, the one whose rules refuse
/// the fewest of its tells is its format, and a tie goes to the newest
/// (2026111907080400). The same rows are in every binding's runner. The
/// mtimes are Unix seconds at UTC.
#[test]
fn a_file_format_comes_from_its_tells() {
	let _id = test_id("dfgwc");
	let sep1 = Some(1788220800); // 2026-09-01, 1.0 to 2.0
	let sep28 = Some(1790553600); // 2026-09-28, to 3.0-30d
	let oct10 = Some(1791590400); // 2026-10-10, to 3.0-a37
	let oct20 = Some(1792454400); // 2026-10-20, to 3.0-9ef
	let nov10 = Some(1794268800); // 2026-11-10, every format
	let f3 = "a: 1\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n";
	let f3b1 = "a: 1\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n";
	let f2 = "a: 1\n#    Home     https://example.com/shcl\n#    Syntax   https://example.com/shcl/blob/main/project/spec.md\n";
	let cases: [(&str, Option<i64>, &str); 30] = [
		("a: [1, 2]\n", oct10, "2.0"),
		("a: [1, 2]\n", nov10, "3.0"),
		("a: 1, 2\n", nov10, "3.0-a37"),
		("a: 1, 2\n", None, "3.0-a37"),
		("a: x,\n", None, "3.0-a37"),
		("a:\n\t* x\n\t* y\n", nov10, "3.0-a37"),
		("s[\"p\"].h: 1\n", None, "3.0-a37"),
		("1a: x\n", None, "3.0-a37"),
		("h: x\r y\n", None, "3.0-a37"),
		("a: it's ok\n", oct20, "3.0-a37"),
		("a: it's ok\n", nov10, "3.0"),
		("a: \"it's\" ok\n", oct20, "3.0-9ef"),
		// Content newer than the mtime: every format left refuses it alike.
		("a:\n\t- x\n", oct10, "3.0-a37"),
		("s(p).h: 1\n", sep1, "2.0"),
		("a: [1, 2]\nb:\n\t- x\n", oct10, "2.0"),
		("a: 1, 2\nb: [3]\n", None, "2.0"),
		("a: 1, 2\nb:\n\t- x\n\t- y\n", None, "3.0"),
		// The footers.
		(f3, None, "3.0-1f8"),
		(f3, nov10, "3.0-1f8"),
		(f3b1, nov10, "3.0"),
		(f3b1, sep28, "3.0-30d"),
		(f2, nov10, "2.0"),
		(f2, Some(1784505600), "1.0"), // 2026-07-20
		// Not tells: read clean both ways, refused by every format, or in a
		// raw body.
		(
			"a: 'C:\\temp'\nb: \"x\\ty\"\nc: `q`\nd: 1,2\ne: 0o17\n",
			None,
			"3.0",
		),
		("a: 'C:\\temp'\n", sep1, "2.0"),
		("b b: 1\ns[#0].h: 1\n- x\n", None, "3.0"),
		("c: [1, 2]\n\tx: 1\n", None, "3.0"),
		("a: ~~~\nb: 1, 2\n~~~\n", None, "3.0"),
		// A whole stamp settles it.
		("a: 1, 2\n## SHCL format 3.0\n", None, "3.0"),
		("\u{feff}a: 1, 2\n", nov10, "3.0-a37"),
	];
	for (text, mtime, want) in cases {
		assert_eq!(
			find_format(text, mtime),
			Some(want),
			"{:?} at {:?}",
			text,
			mtime
		);
	}
}

/// A bare value the format 3 value syntax refuses with `E025`, or one a
/// backtick opens and doesn't close, read clean as text in every format to
/// 3.0-a37, so it tells those apart from 3.0-9ef on. An open quote or
/// apostrophe is `E017` in every format, and a bracketed value or a selector
/// in the line is refused by the older ones too, so those aren't tells
/// (2026111910270033). The same rows are in every binding's runner.
#[test]
fn a_value_the_format_3_syntax_refuses_is_a_tell() {
	let _id = test_id("dfje4");
	let sep1 = Some(1788220800); // 2026-09-01, 1.0 to 2.0
	let oct20 = Some(1792454400); // 2026-10-20, to 3.0-9ef
	let nov10 = Some(1794268800); // 2026-11-10, every format
	let cases: [(&str, Option<i64>, &str); 20] = [
		("a: x\"y\n", nov10, "3.0-a37"),
		("a: x\"y\n", None, "3.0-a37"),
		("a: x\"y\n", sep1, "2.0"),
		("a: O' Brien\n", nov10, "3.0-a37"),
		("a: x\ty\n", nov10, "3.0-a37"),
		("a: x]y\n", nov10, "3.0-a37"),
		("a: b c: d\n", nov10, "3.0-a37"),
		("a: x`y\n", nov10, "3.0-a37"),
		("a: `q\n", nov10, "3.0-a37"),
		("s:\n\ta: x\"y # c\n", nov10, "3.0-a37"),
		("a: z, x\"y\n", nov10, "3.0-a37"),
		("a: x\"y\nb: it's\n", oct20, "3.0-a37"),
		// One tell each way ties, and the tie goes to the newest.
		("a: x\"y\nb:\n\t- z\n", nov10, "3.0"),
		// Not tells.
		("a: \"q\n", nov10, "3.0"),
		("a: 'q\n", nov10, "3.0"),
		("a: \"x\" y\n", nov10, "3.0"),
		("a: [x\"y, z]\n", nov10, "3.0"),
		("s: p\ns(p).h: x\"y\n", nov10, "3.0"),
		("a:\n\t- x\"y\n", nov10, "3.0"),
		("x\"y: 1\n", nov10, "3.0"),
	];
	for (text, mtime, want) in cases {
		assert_eq!(
			find_format(text, mtime),
			Some(want),
			"{:?} at {:?}",
			text,
			mtime
		);
	}
}

/// A value a quote opens and the same quote ends, with text between 2 quoted
/// runs, such as `"x" "y"`, read whole in 1.0 to 2.0, without its outer
/// quotes. 3.0-1f8 on refuse it (`E017`), so it tells 1.0 to 2.0 apart from
/// them. A run the 2.x rules leave open, or a closing quote of another kind,
/// is refused by 1.0 to 2.0 too, so those aren't tells (2026112010395941).
/// The same rows are in every binding's runner.
#[test]
fn a_value_of_2_quoted_runs_is_a_tell() {
	let _id = test_id("dfjs9");
	let sep1 = Some(1788220800); // 2026-09-01, 1.0 to 2.0
	let oct20 = Some(1792454400); // 2026-10-20, to 3.0-9ef
	let nov10 = Some(1794268800); // 2026-11-10, every format
	let cases: [(&str, Option<i64>, &str); 26] = [
		("a: \"x\" \"y\"\n", nov10, "2.0"),
		("a: \"x\" \"y\"\n", None, "2.0"),
		("a: \"x\" \"y\"\n", oct20, "2.0"),
		("a: \"x\" \"y\"\n", sep1, "2.0"),
		("a: 'x' 'y'\n", nov10, "2.0"),
		("a: \"x\"\"y\"\n", nov10, "2.0"),
		("a: \"x\" \"y\" \"z\"\n", nov10, "2.0"),
		("a: \"x\" \"y #c\"\n", nov10, "2.0"),
		("a: \"x, y\" \"z\"\n", nov10, "2.0"),
		("a: \"x\\\" \"y\"\n", nov10, "2.0"),
		("a: z, \"x\" \"y\"\n", nov10, "2.0"),
		("s:\n\ta: \"x\" \"y\"  # c\n", nov10, "2.0"),
		("a:\n\t* \"x\" \"y\"\n", nov10, "2.0"),
		("a: \"x\" \"y\"\nb: x\"y\n", nov10, "2.0"),
		// An apostrophe the pins read as the close, which 2.x read escaped.
		("a: 't\\'wo'\n", nov10, "2.0"),
		// One tell each way ties, and the tie goes to the newest.
		("a: \"x\" \"y\"\nb:\n\t- z\n", nov10, "3.0"),
		// Not tells.
		("a: \"x\" y\n", nov10, "3.0"),
		("a: \"x\"y\n", nov10, "3.0"),
		("a: \"x\" 'y'\n", nov10, "3.0"),
		("a: \"x\" \"y\n", nov10, "3.0"),
		("a: \"x\" \"y\\\"\n", nov10, "3.0"),
		("a: \"x\" \"y\", \"q\n", nov10, "3.0"),
		("a:\n\t- \"x\" \"y\"\n", nov10, "3.0"),
		("\"x\" \"y\": 1\n", nov10, "3.0"),
		// The pins read these, so they're the format 3 value syntax's own
		// tells, a backtick and a `*` item.
		("a: `x` \"y\"\n", nov10, "3.0-a37"),
		("a:\n\t* \"t\\\"wo\"\n", nov10, "3.0-a37"),
	];
	for (text, mtime, want) in cases {
		assert_eq!(
			find_format(text, mtime),
			Some(want),
			"{:?} at {:?}",
			text,
			mtime
		);
	}
}

/// A quoted value with a backslash pair that 1.0 to 3.0-a37 read as an
/// escape, such as `"t\"wo"`, read clean there as `t"wo`. 3.0-9ef on refuse
/// it (`E017`), since the backslash is text and the second quote closes the
/// run, so it tells the formats to 3.0-a37 apart from them. A pair that both
/// read clean isn't a tell, and neither is a run the older formats leave open
/// (2026112016323606). The same rows are in every binding's runner.
#[test]
fn a_quoted_value_with_a_backslash_pair_is_a_tell() {
	let _id = test_id("dfjt5");
	let sep1 = Some(1788220800); // 2026-09-01, 1.0 to 2.0
	let oct20 = Some(1792454400); // 2026-10-20, to 3.0-9ef
	let nov10 = Some(1794268800); // 2026-11-10, every format
	let cases: [(&str, Option<i64>, &str); 14] = [
		("a: \"t\\\"wo\"\n", nov10, "3.0-a37"),
		("a: \"t\\\"wo\"\n", None, "3.0-a37"),
		("a: \"t\\\"wo\"\n", oct20, "3.0-a37"),
		("a: \"t\\\"wo\"\n", sep1, "2.0"),
		("a: \"a\\\" b\"\n", nov10, "3.0-a37"),
		("a: \"\\\"\\\"\"\n", nov10, "3.0-a37"),
		("s:\n\ta: \"t\\\"wo\"  # c\n", nov10, "3.0-a37"),
		("a:\n\t* \"t\\\"wo\"\n", nov10, "3.0-a37"),
		// 2 tells against 3.0-9ef on and one against 3.0-1f8 on.
		("a: \"t\\\"wo\"\nb: \"x\" \"y\"\n", nov10, "2.0"),
		// One tell each way ties, and the tie goes to the newest.
		("a: \"t\\\"wo\"\nb:\n\t- z\n", nov10, "3.0"),
		// Not tells.
		("a: \"t\\\\\"\n", nov10, "3.0"),
		("a: \"t\\\"wo\n", nov10, "3.0"),
		("a: \"t\\\"wo\" x\n", nov10, "3.0"),
		("a: 't\\'wo\n", nov10, "3.0"),
	];
	for (text, mtime, want) in cases {
		assert_eq!(
			find_format(text, mtime),
			Some(want),
			"{:?} at {:?}",
			text,
			mtime
		);
	}
}

/// Every pairing of a stamp, an mtime and a body whose tells disagree reads
/// as the design doc's 4 steps give it, from tables written here rather than
/// the library's: what each stamp leaves, the newest format each mtime
/// leaves, one second each side of every format's day, and how many of each
/// body's lines each format refuses or reads as binding nothing. Then the
/// files a writer could really leave, with the format that wrote each, where
/// the read gets it right only just, and where it reads another format by
/// design (2026112007272893). Same rows in every runner. The mtimes are Unix
/// seconds at UTC.
#[test]
fn a_file_format_reads_through_a_stamp_mtime_and_body_that_disagree() {
	let _id = test_id("dfj90");
	const FORMATS: [&str; 11] = [
		"1.0", "1.1", "2.0", "3.0-1f8", "3.0-30d", "3.0-b10", "3.0-f8e", "3.0-a37", "3.0-9ef",
		"3.0-a65", "3.0",
	];
	let f2 = "#    Syntax   https://example.com/shcl/blob/main/project/spec.md\n";
	let f1f8 = "##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n";
	let fb1 =
		"##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n";
	// The stamp line, and the formats it leaves, oldest first. Empty for a
	// newer format's, which reads as none. A stamp shcl never wrote, as a pin's or an older format's, is ignored, so it leaves them all (2026120908123388).
	let stamps: [(&str, &str); 13] = [
		("", "11111111111"),
		("##    Format   1\n", "11111111111"),
		("##    Format   2\n", "11111111111"),
		("##    Format   3\n", "00011111111"),
		("## SHCL format 2.0\n", "11111111111"),
		("## SHCL format 3.0-871\n", "11111111111"),
		("## SHCL format 3.0-a37\n", "11111111111"),
		("## SHCL format 3.0-ea0\n", "11111111111"),
		("## SHCL format 3.0\n", "00000000001"),
		("## SHCL format 3.0-zzz\n", "11111111111"),
		("## SHCL format 1.2\n", "11111111111"),
		("##    Format   3x\n", "11111111111"),
		("## SHCL format 3.1\n", ""),
	];
	// The mtime, and the newest format it leaves. One that would leave none
	// is ignored, so it leaves them all.
	let mtimes: [(Option<i64>, usize); 22] = [
		(None, 10),
		(Some(-1), 10),
		(Some(1783987199), 10), // 2026-07-13 23:59:59, before any format
		(Some(1783987200), 0),  // 2026-07-14, the day before 1.0
		(Some(1785715199), 0),
		(Some(1785715200), 1), // 2026-08-03
		(Some(1787615999), 1),
		(Some(1787616000), 2), // 2026-08-25
		(Some(1790121599), 2),
		(Some(1790121600), 3), // 2026-09-23
		(Some(1790207999), 3),
		(Some(1790208000), 4), // 2026-09-24
		(Some(1790726400), 5), // 2026-09-30
		(Some(1790899200), 6), // 2026-10-02
		(Some(1790985600), 7), // 2026-10-03
		(Some(1791849599), 7),
		(Some(1791849600), 8), // 2026-10-13
		(Some(1792799999), 8),
		(Some(1792800000), 9), // 2026-10-24
		(Some(1793750399), 9),
		(Some(1793750400), 10), // 2026-11-04
		(Some(4102444800), 10), // 2100-01-01
	];
	// The body, and how many of its lines each format refuses or reads as
	// binding nothing, plus a footer its init didn't write.
	let bodies: [(String, &str); 14] = [
		("a: 1\n".into(), "00000000000"),
		("a: 1, 2\n".into(), "00000000111"),
		("a:\n\t* x\n".into(), "00000000111"),
		("a: [1, 2]\n".into(), "00011111000"),
		("a:\n\t- x\n".into(), "11111111000"),
		("a: it's ok\n".into(), "00000000100"),
		(format!("a: 1\n{f2}"), "10011111111"),
		(format!("a: 1\n{f1f8}"), "11101111111"),
		(format!("a: 1\n{fb1}"), "11110000000"),
		// A tie goes to the newest, and one line more decides it.
		("a: 1, 2\nb:\n\t- x\n".into(), "11111111111"),
		("a: 1, 2\nb: 3, 4\nc:\n\t- x\n".into(), "11111111222"),
		("a:\n\t- x\nb:\n\t- y\nc: 1, 2\n".into(), "22222222111"),
		("a: [1, 2]\nb: it's\n".into(), "00011111100"),
		(format!("a: 1, 2\n{fb1}"), "11110000111"),
	];
	for (stamp, leaves) in stamps {
		for (mtime, newest) in mtimes {
			for (body, counts) in &bodies {
				let text = format!("{body}{stamp}");
				let want = (!leaves.is_empty()).then(|| {
					let by_stamp: Vec<usize> = (0..FORMATS.len())
						.filter(|&f| leaves.as_bytes()[f] == b'1')
						.collect();
					let by_mtime: Vec<usize> =
						by_stamp.iter().copied().filter(|&f| f <= newest).collect();
					let left = if by_mtime.is_empty() {
						by_stamp
					} else {
						by_mtime
					};
					let n = |f: usize| counts.as_bytes()[f];
					let best = left
						.iter()
						.copied()
						.reduce(|b, f| if n(f) <= n(b) { f } else { b })
						.unwrap();
					FORMATS[best]
				});
				assert_eq!(find_format(&text, mtime), want, "{text:?} at {mtime:?}");
			}
		}
	}
	// What a writer could leave: the text, the mtime, the format that wrote
	// it, and the format it reads as.
	let oct10 = Some(1791590400); // 2026-10-10
	let oct20 = Some(1792454400); // 2026-10-20
	let nov20 = Some(1795132800); // 2026-11-20
	let y2020 = Some(1577836800); // before any format
	let real = [
		// Read right, by one line or one second.
		(
			"a: x\nb: 1, 2\nc: y\n".to_string(),
			nov20,
			"3.0-a37",
			"3.0-a37",
		),
		("a: 1\n".to_string(), Some(1791849599), "3.0-a37", "3.0-a37"),
		("a: 1\n".to_string(), Some(1791849600), "3.0-9ef", "3.0-9ef"),
		(
			format!("a: 1\n##    Format   3\n{fb1}"),
			Some(1790726399),
			"3.0-30d",
			"3.0-30d",
		),
		(
			format!("a: 1\n##    Format   3\n{f1f8}"),
			nov20,
			"3.0-1f8",
			"3.0-1f8",
		),
		(format!("a: [1, 2]\n{f2}"), nov20, "2.0", "2.0"),
		// Read as another format, since nothing in the file tells them apart.
		("a: 'C:\\temp'\n".to_string(), None, "2.0", "3.0"),
		("a: [1, 2]\n".to_string(), nov20, "3.0-a37", "3.0"),
		("a: 1, 2\n".to_string(), y2020, "2.0", "3.0-a37"),
		(
			format!("a: 1\n##    Format   3\n{fb1}"),
			Some(1788220800),
			"3.0-b10",
			"3.0",
		),
		// A hand-typed 2.0 stamp is ignored (2026120908123388).
		(
			"a:\n\t- x\n## SHCL format 2.0\n".to_string(),
			None,
			"3.0",
			"3.0",
		),
		("a: it's ok\n".to_string(), oct20, "3.0", "3.0-a37"),
		("a: 1, 2\n".to_string(), oct10, "2.0", "3.0-a37"),
	];
	for (text, mtime, wrote, reads) in &real {
		assert_eq!(
			find_format(text, *mtime),
			Some(*reads),
			"{text:?} at {mtime:?}, written in {wrote}"
		);
	}
}

/// The Format and Schema lines read with a status, so an unstamped file and a
/// damaged stamp read apart, and the load's H006 and H007 hints say the same
/// as the Format read on every row (2026100912352401, 2026100717500017). The
/// same rows are in every binding's runner.
#[test]
fn stamp_reads_say_why() {
	let _id = test_id("ddqh8");
	use shcl::Status::{BadType, Empty, Good, NotFound};
	let formats = [
		("a: 1\n", 0, NotFound, 0, ""),
		("a: 1\n##    Format   3\n", 3, Good, 2, ""),
		("##    Format   4\na: 1\n", 4, Good, 1, "H006"),
		// A stamp shcl never wrote is ignored, and H007 is no longer given (2026120908123388).
		("a: 1\n##    Format   2\n", 0, NotFound, 0, ""),
		("a: 1\n##    Format   3x\n", 0, BadType, 2, ""),
		("a: 1\n##    Format\n", 0, Empty, 2, ""),
		("a: 1\n##    Format   \n", 0, Empty, 2, ""),
		// An ignored stamp leaves a line that does not read to say so.
		("##    Format   x\n##    Format   2\n", 0, BadType, 1, ""),
		// A raw body's content is not the file's stamp.
		("note: ~~~\n##    Format   4\n~~~\n", 0, NotFound, 0, ""),
		// Only the head the block writes names a format.
		("a: 1\n##    Format  3\n", 0, NotFound, 0, ""),
		("\u{feff}##    Format   5\n", 5, Good, 1, "H006"),
		// Was this major and no hint until 2026101514324705.
		// ("##    Format   4294967296\n", FORMAT_MAJOR, Good, 1, ""),
		("##    Format   4294967296\n", u32::MAX, Good, 1, "H006"),
		("a:\n\t##    Format   1\n\tb: 1\n", 0, NotFound, 0, ""),
		// A refused line led by a fence character takes its block, as it
		// does in the parser (2026101514324701).
		(
			"~x: ```\n\tb\n\t```\n##    Format   4\n",
			4,
			Good,
			4,
			"H006",
		),
		("`y: ```\n##    Format   4\n```\n", 0, NotFound, 0, ""),
		// The highest of several decides, wherever it is (2026110312163203).
		(
			"##    Format   3\np: x\n##    Format   4\n",
			4,
			Good,
			3,
			"H006",
		),
		("##    Format   5\n##    Format   4\n", 5, Good, 1, "H006"),
		(
			"##    Format   2\n##    Format   4\n##    Format   3\n",
			4,
			Good,
			2,
			"H006",
		),
		// The format's MAJOR.MINOR form, the stamp a save writes, and a pin's
		// name read as their major (2026111702033119).
		("a: 1\n##    Format   3.0\n", 3, Good, 2, ""),
		("a: 1\n## SHCL format 3.0\n", 3, Good, 2, ""),
		("## SHCL format 3.0-a37\na: 1\n", 0, NotFound, 0, ""),
		("## SHCL format 4.2\n", 4, Good, 1, "H006"),
		("a:\n\t## SHCL format 2.0\n\tb: 1\n", 0, NotFound, 0, ""),
		("## SHCL format 1.1\n## SHCL format 3.0\n", 3, Good, 2, ""),
		("## SHCL format 4294967296.0\n", u32::MAX, Good, 1, "H006"),
		("a: 1\n## SHCL format\n", 0, Empty, 2, ""),
		("a: 1\n## SHCL format 3.\n", 0, BadType, 2, ""),
		// A carriage return after the indent is a blank, as in the parser
		// (2026111809400100).
		("a: 1\n\r##    Format   4\n", 4, Good, 2, "H006"),
		("a:\n\t\r## SHCL format 3.0\n\tb: 1\n", 3, Good, 2, ""),
		("a: 1\n##    Format   3.0-\n", 0, BadType, 2, ""),
		("a: 1\n## SHCL format 3.0-A37\n", 0, BadType, 2, ""),
		("a: 1\n## SHCL format .0\n", 0, BadType, 2, ""),
		("a: 1\n## SHCL format 3-a37\n", 0, BadType, 2, ""),
		("note: ~~~\n## SHCL format 4.0\n~~~\n", 0, NotFound, 0, ""),
		("a: 1\n## SHCL Format 3.0\n", 0, NotFound, 0, ""),
		// A newer minor of this major is a newer format, and the highest
		// minor decides (2026111702033137).
		("a: 1\n## SHCL format 3.1\n", 3, Good, 2, "H006"),
		("a: 1\n##    Format   3.1-x9\n", 3, Good, 2, "H006"),
		(
			"## SHCL format 3.0\n## SHCL format 3.1\n",
			3,
			Good,
			2,
			"H006",
		),
		("## SHCL format 3.1\n##    Format   3\n", 3, Good, 1, "H006"),
		("## SHCL format 3.99999999999\n", 3, Good, 1, "H006"),
		("## SHCL format 3.00\n", 0, NotFound, 0, ""),
	];
	for (text, value, status, line, hint) in formats {
		let r = read_format_version(text);
		assert_eq!(
			(r.value, r.status, r.line),
			(value, status, line),
			"{:?}",
			text
		);
		assert_eq!(
			format_version(text),
			(status == Good).then_some(value),
			"{:?}",
			text
		);
		let hints: Vec<(&str, usize)> = Document::parse(text)
			.diagnostics()
			.iter()
			.filter(|d| d.code == "H006" || d.code == "H007")
			.map(|d| (d.code, d.line))
			.collect();
		let want: Vec<(&str, usize)> = if hint.is_empty() {
			vec![]
		} else {
			vec![(hint, line)]
		};
		assert_eq!(hints, want, "{:?}", text);
	}
	let schemas = [
		("a: 1\n", "", NotFound, 0),
		("##    Schema   ./s.shcl\n", "./s.shcl", Good, 1),
		("##    Schema\na: 1\n", "", Empty, 1),
		(
			"##    Schema   \n##    Schema   b.shcl\n",
			"b.shcl",
			Good,
			2,
		),
		("x: ~~~\n##    Schema   a\n~~~\n", "", NotFound, 0),
		("`y: ```\n\t##    Schema   a\n\t```\n", "", NotFound, 0),
		("~x: ```\n\tb\n\t```\n##    Schema   a\n", "a", Good, 4),
		("a: 1\n \r##    Schema   a\n", "a", Good, 2),
	];
	for (text, value, status, line) in schemas {
		let r = read_schema_ref(text);
		assert_eq!(
			(r.value.as_str(), r.status, r.line),
			(value, status, line),
			"{:?}",
			text
		);
		assert_eq!(
			schema_ref(text),
			(status == Good).then(|| value.to_string()),
			"{:?}",
			text
		);
	}
}

/// The H006 and H007 hints quote the Format number as written, leading zeros
/// and all, while the read keeps its 32-bit cap. A long one is cut the way
/// any value in a message is (2026101514324705). Same rows in every runner.
#[test]
fn stamp_hints_quote_digits() {
	let _id = test_id("de0zn");
	let zeros = |n: usize| "0".repeat(n);
	let rows = [
		(
			"##    Format   4\n".to_string(),
			4,
			"H006",
			1,
			"4".to_string(),
		),
		(
			"##    Format   4294967296\n".to_string(),
			u32::MAX,
			"H006",
			1,
			"4294967296".to_string(),
		),
		(
			"##    Format   99999999999\n".to_string(),
			u32::MAX,
			"H006",
			1,
			"99999999999".to_string(),
		),
		(
			"##    Format   0004\n".to_string(),
			4,
			"H006",
			1,
			"0004".to_string(),
		),
		// An older format's stamp is ignored and gets no H007 since 2026120908123388.
		// (
		// 	"a: 1\n##    Format   02\n".to_string(),
		// 	2,
		// 	"H007",
		// 	2,
		// 	"02".to_string(),
		// ),
		(
			format!("##    Format   1{}\n", zeros(200)),
			u32::MAX,
			"H006",
			1,
			format!("1{}...{} (201 chars)", zeros(99), zeros(100)),
		),
	];
	for (text, value, code, line, shown) in rows {
		assert_eq!(read_format_version(&text).value, value, "{:?}", text);
		let word = if code == "H006" { "newer" } else { "older" };
		let want = format!(
			"the file names format {}, {} than this reader's format {}.{},",
			shown, word, FORMAT_MAJOR, FORMAT_MINOR
		);
		let doc = Document::parse(&text);
		let hints: Vec<_> = doc
			.diagnostics()
			.iter()
			.filter(|d| d.code == "H006" || d.code == "H007")
			.collect();
		assert_eq!(hints.len(), 1, "{:?}", text);
		assert_eq!((hints[0].code, hints[0].line), (code, line), "{:?}", text);
		assert!(
			hints[0].message.starts_with(&want),
			"{:?}: {:?}",
			text,
			hints[0].message
		);
	}
}

/// `E003` names the index as written, leading zeros, a sign and all, as the
/// H006 hint quotes a Format number. One past u64 reads as the largest, and
/// the message used to name that (2026110613470313). A long one is cut the
/// way any value in a message is.
#[test]
fn e003_quotes_the_index_as_written() {
	let _id = test_id("dez5b");
	let long = format!("1{}", "0".repeat(200));
	let rows = [
		(
			"99999999999999999999999",
			"99999999999999999999999".to_string(),
		),
		("007", "007".to_string()),
		("+1", "+1".to_string()),
		("1", "1".to_string()),
		(
			long.as_str(),
			format!("1{}...{} (201 chars)", "0".repeat(99), "0".repeat(100)),
		),
	];
	for (index, shown) in rows {
		let text = format!("c: x\nc({}).d: 2\n", index);
		let doc = Document::parse(&text);
		let got: Vec<_> = doc
			.diagnostics()
			.iter()
			.map(|d| (d.line, d.code, d.message.clone()))
			.collect();
		assert_eq!(
			got,
			[(2, "E003", format!("no instance {} of 'c'", shown))],
			"{:?}",
			text
		);
	}
}

/// A setter writes only what reads back. Each one builds its text through the
/// emitter and hands it to the tokenizer before the document is touched, so
/// for every input either the call refuses and the document is byte-identical,
/// or the canonical text reloads to itself and the read gives the value back.
/// Twelve review items were one setter's own trim, carriage-return or `#` rule
/// disagreeing with the parser's. Every accepted write also goes into one
/// document that is saved and loaded back at the end, since the file tier
/// checks what an in-memory reload does not: a setter once took bytes the
/// save wrote and the next load refused. Same fixture in every runner.
#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn setters_write_only_what_reads_back() {
	let _id = test_id("dcb5r");
	let mut all = Document::parse("");
	let mut slot = 0;
	for s in soup_inputs() {
		for kind in 0..6 {
			let mut doc = Document::parse("k: 1\n");
			let before = doc.to_canonical();
			let set = |d: &mut Document, p: &str| match kind {
				0 => d.set_string(p, &s),
				1 => d.set_literal(p, &s),
				2 => d.set_comment(p, &s),
				3 => d.set_raw(p, &s, "t"),
				4 => d.set_raw(p, "body", &s),
				_ => d.set_string_array(p, &["x", s.as_str()]),
			};
			let applied = set(&mut doc, "k") == shcl::SetStatus::Ok;
			if applied {
				slot += 1;
				assert_eq!(
					set(&mut all, &format!("k{slot}")),
					shcl::SetStatus::Ok,
					"slot {slot} refused what k took (setter {kind}, input {s:?})"
				);
			}
			if !applied {
				assert_eq!(
					doc.to_canonical(),
					before,
					"a refused write changed the document (setter {}, input {:?})",
					kind,
					s
				);
				continue;
			}
			let text = doc.to_canonical();
			let back = Document::parse(&text);
			assert_eq!(
				back.to_canonical(),
				text,
				"written text is not a fixpoint (setter {}, input {:?}):\n{}",
				kind,
				s,
				text
			);
			assert_eq!(
				back.instances("k"),
				doc.instances("k"),
				"the value read differs after a reload (setter {}, input {:?}):\n{}",
				kind,
				s,
				text
			);
			match kind {
				0 => assert_eq!(back.read_string("k").value, s, "string {:?}", s),
				// A comment has no accessor of its own, so the oracle is the
				// text: whatever the load would keep of what was handed in has
				// to be in the document, not a shortened form of it.
				2 => assert!(
					text.contains(s.trim_end_matches([' ', '\t', '\r'])),
					"the comment handed in is not in the document ({:?}):\n{}",
					s,
					text
				),
				3 | 4 => {
					assert_eq!(back.get_raw("k"), doc.get_raw("k"), "raw body {:?}", s);
					assert_eq!(
						back.read_raw_info("k").value,
						doc.read_raw_info("k").value,
						"raw info {:?}",
						s
					);
				}
				5 => assert_eq!(
					back.read_string_array("k").value,
					vec!["x".to_string(), s.clone()],
					"array {:?}",
					s
				),
				_ => {}
			}
		}
		// The same rule for a name: whatever `quote_segment` writes has to come
		// back as one segment holding that name, or the write is refused.
		let path = shcl::quote_segment(&s);
		let mut doc = Document::parse("k: 1\n");
		let before = doc.to_canonical();
		let applied = doc.set_string(&path, "v") == shcl::SetStatus::Ok;
		if applied {
			assert_eq!(
				all.set_string(&path, "v"),
				shcl::SetStatus::Ok,
				"the name {s:?} was refused the second time"
			);
		}
		if !applied {
			assert_eq!(
				doc.to_canonical(),
				before,
				"a refused name write changed the document ({:?})",
				s
			);
			continue;
		}
		let text = doc.to_canonical();
		let back = Document::parse(&text);
		assert_eq!(
			back.to_canonical(),
			text,
			"name {:?} is not a fixpoint:\n{}",
			s,
			text
		);
		assert_eq!(
			back.read_string(&path).value,
			"v",
			"name {:?} did not read back:\n{}",
			s,
			text
		);
	}
	let dir = std::env::temp_dir().join(format!("shcl-setters-{}", std::process::id()));
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("all.shcl");
	let fs = f.to_str().unwrap();
	assert!(
		all.save_file(fs).is_ok(),
		"every accepted write together would not save"
	);
	let (back, st) = Document::load_file(fs);
	assert_eq!(
		st,
		shcl::FileStatus::Clean,
		"every accepted write together did not load clean"
	);
	assert_eq!(
		back.to_canonical(),
		all.to_canonical(),
		"every accepted write together changed on a save and load"
	);
	std::fs::remove_dir_all(&dir).unwrap();
}

// A comma splits a value outside brackets only with a blank, a comment or
// the end after it; inside brackets every one does (value-syntax.md,
// 20261006). 2.x split on every comma, which migrate still reads.
#[test]
fn a_comma_splits_a_bare_value_only_before_a_blank() {
	let _id = test_id("ddjy7");
	let mut tok = Tokens::default();
	for (line, pieces) in [
		("x: rw,noatime", 1),
		("x: ,a", 1),
		("x: a,,b", 1),
		("x: a, b", 2),
		("x: a,", 2),
		("x: a,# c", 2),
		("x: a,\tb", 2),
		("x: [a,b]", 2),
		("x: [rw,noatime, c]", 3),
	] {
		tokenize(line, b':', false, Rules::Current, &mut tok);
		assert_eq!(tok.elements.len(), pieces, "{line:?}");
	}
	tokenize("x: a,b", b':', false, Rules::V2, &mut tok);
	assert_eq!(tok.elements.len(), 2);
}

// Spaces in a bare value or item are fine. A tab, a bracket, a quote, or a
// colon or comma with a blank or the end after it is one error, and its
// message says what to do.
#[test]
fn bare_spaces_colons_and_commas() {
	let _id = test_id("ddjy8");
	for (text, code, fix) in [
		(
			"x: host: a.com port: 80\n",
			"E025",
			"put each field on its own line",
		),
		("x: done:\n", "E025", "quote it"),
		("x: a\tb\n", "E025", "quote it"),
		("x: a[b]c\n", "E025", "quote it"),
		("x: [New York, Boston]\n", "E025", "quote it"),
		("x: [a:, b]\n", "E025", "quote it"),
		("x: a,\n", "E026", "write an array in brackets"),
		("x: 80, 443\n", "E026", "write an array in brackets"),
		("x: a: b, c\n", "E025", "put each field on its own line"),
		("x:\n\t- name: value\n", "E027", "as instances"),
		("x:\n\t- name:\n", "E027", "as instances"),
		("x:\n\t- a, b\n", "E026", "quote the text"),
		("x:\n\t- a\tb\n", "E025", "quote it"),
		("x:\n\t- [a]\n", "E019", "quote the item"),
		("x(a:b).y: 1\n", "E025", "quote it"),
		("x(a,b).y: 1\n", "E025", "quote it"),
		("x(a[b).y: 1\n", "E025", "quote it"),
		("x(a(b).y: 1\n", "E025", "quote it"),
	] {
		let doc = Document::parse(text);
		let d = doc.diagnostics();
		assert_eq!(d.len(), 1, "{text:?}: {d:?}");
		assert_eq!(d[0].code, code, "{text:?}");
		assert!(d[0].message.contains(fix), "{text:?}: {}", d[0].message);
	}
	for (text, path, want) in [
		("x: My  App\n", "x", "My  App"),
		("x: rw,noatime\n", "x", "rw,noatime"),
		("x: :0\n", "x", ":0"),
		(
			"x: https://a.com:8080/p?q=1,2\n",
			"x",
			"https://a.com:8080/p?q=1,2",
		),
		("x: Jul 12 2026  # c\n", "x", "Jul 12 2026"),
		(
			"x:\n\t- New  York\n\t- :0\n",
			"x",
			"[\"New  York\", \":0\"]",
		),
	] {
		let doc = Document::parse(text);
		assert!(
			doc.diagnostics().is_empty(),
			"{text:?}: {:?}",
			doc.diagnostics()
		);
		assert_eq!(doc.get_string(path).as_deref(), Ok(want), "{text:?}");
	}
	assert!(Document::parse("x: 80,443\n").get_int("x").is_err());
}

// The reader takes a colon or comma bare where it is text, but the writer
// quotes any whitespace, colon, comma, paren or bracket wherever it sits, so
// nobody has to know the reader's rules. A quoted value keeps its quotes and
// its quote kind, a quoted number included.
#[test]
fn the_writer_quotes_a_colon_or_comma() {
	let _id = test_id("ddjy9");
	let mut doc = Document::new();
	assert_eq!(doc.set_string("opts", "rw,noatime"), shcl::SetStatus::Ok);
	assert_eq!(doc.set_string("display", ":0"), shcl::SetStatus::Ok);
	assert_eq!(doc.set_string("end", "a,"), shcl::SetStatus::Ok);
	assert_eq!(doc.set_string("title", "My App"), shcl::SetStatus::Ok);
	assert_eq!(
		doc.set_string_array("tags", &["rw,noatime", "b"]),
		shcl::SetStatus::Ok
	);
	assert_eq!(doc.set_string("call", "f(x)"), shcl::SetStatus::Ok);
	assert_eq!(doc.set_string("box", "a[0]"), shcl::SetStatus::Ok);
	assert_eq!(doc.set_string("tabbed", "a\tb"), shcl::SetStatus::Ok);
	assert_eq!(doc.set_string("plain", "a-b.c/d"), shcl::SetStatus::Ok);
	let out = doc.to_canonical();
	for want in [
		"opts: \"rw,noatime\"\n",
		"display: \":0\"\n",
		"end: \"a,\"\n",
		"title: \"My App\"\n",
		"tags: [\"rw,noatime\", b]\n",
		"call: \"f(x)\"\n",
		"box: \"a[0]\"\n",
		"tabbed: \"a◉TAB◉b\"\n",
		"plain: a-b.c/d\n",
	] {
		assert!(out.contains(want), "{want:?} not in {out:?}");
	}
	let back = Document::parse(&out);
	assert_eq!(back.to_canonical(), out);
	assert_eq!(
		back.get_string_array("tags"),
		Ok(vec!["rw,noatime".to_string(), "b".to_string()])
	);
	let doc = Document::parse("n: \"1,000\"\n");
	assert_eq!(doc.to_canonical(), "n: \"1,000\"\n## SHCL format 3.0\n");
	// 2026101010054746: a quoted thousands number is text, like a bare one.
	// assert_eq!(doc.get_int("n"), Ok(1000));
	assert!(doc.get_int("n").is_err());
	let text = "ver: \"8\"\nok: 'true'\nat: 2:30PM\nhost: localhost:8080\n";
	let mut doc = Document::parse(text);
	assert_eq!(
		doc.to_canonical(),
		"ver: \"8\"\nok: 'true'\nat: \"2:30PM\"\nhost: \"localhost:8080\"\n## SHCL format 3.0\n"
	);
	assert_eq!(doc.get_int("ver"), Ok(8));
	assert_eq!(doc.set_int("ver", 9), shcl::SetStatus::Ok);
	assert!(doc.to_canonical().starts_with("ver: \"9\"\n"));
	let doc = Document::parse("t: a,b\nt: c\n");
	let hint = &doc.diagnostics()[0];
	assert_eq!(hint.code, "H001");
	assert!(hint.message.contains("t: [\"a,b\", c]"), "{}", hint.message);
}

// 2026101309122757: Loose reads a quoted thousands number again, and the
// writer keeps a bare one bare, so this pins what no longer holds.
// // A thousands comma is text quoted or bare, so a typed read gives the same
// // answer before and after the writer quotes it (2026101010054746).
// #[test]
// fn a_thousands_comma_reads_the_same_after_a_save() {
// 	let _id = test_id("ddwhp");
// 	let mut doc = Document::parse("p: 80,443\nq: \"1,000\"\nr: '-1,234,567'\n");
// 	assert_eq!(doc.set_string("s", "1,000"), shcl::SetStatus::Ok);
// 	let out = doc.to_canonical();
// 	assert!(out.starts_with("p: \"80,443\"\nq: \"1,000\"\nr: '-1,234,567'\n"));
// 	assert!(out.ends_with("s: \"1,000\"\n"));
// 	let back = Document::parse(&out);
// 	for (path, text) in [
// 		("p", "80,443"),
// 		("q", "1,000"),
// 		("r", "-1,234,567"),
// 		("s", "1,000"),
// 	] {
// 		for d in [&doc, &back] {
// 			assert_eq!(d.read_int(path).status, Status::BadType, "{path} int");
// 			assert_eq!(d.read_float(path).status, Status::BadType, "{path} float");
// 			assert_eq!(d.get_string(path).as_deref(), Ok(text), "{path}");
// 		}
// 	}
// 	// The setter's value counts as quoted, as its saved form is.
// 	assert!(doc.read_string("s").quoted);
// 	assert!(back.read_string("s").quoted);
// 	let loose = Document::parse_with("q: \"1,000\"\nc: \"$1,200\"\n", Strictness::Loose).unwrap();
// 	assert_eq!(loose.read_int("q").status, Status::BadType);
// 	assert_eq!(loose.read_int("c").status, Status::BadType);
// }

// Loose reads a quoted thousands number, exact grouping only. Bare stays text
// at every level, Standard and Strict refuse it, and the writer keeps a bare
// one bare, so a typed read is the same after a save (2026101309122757).
#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn loose_reads_a_quoted_thousands_number() {
	let _id = test_id("ddwzw");
	let text = "a: \"1,200\"\nb: \"$1,200\"\nc: \"1,200.50\"\nd: 1,200\ne: \"1, 200\"\nf: \"1,2,3\"\ng: '-12,345,678'\nh: \"9,007,199,254,740,993\"\ni: \"1,2000\"\nj: \"1234,567\"\nk: \"$ 1,200\"\nm: \".1,200\"\nn: \"1,200%\"\nl:\n\t- 80,443\n";
	let loose = Document::parse_with(text, Strictness::Loose).unwrap();
	for (path, want) in [
		("a", Some(1200)),
		("b", Some(1200)),
		("c", Some(1201)),
		("d", None),
		("e", None),
		("f", None),
		("g", Some(-12_345_678)),
		("h", Some(9_007_199_254_740_993)),
		("i", None),
		("j", None),
		("k", None),
		("m", None),
		("n", Some(12)),
		("l", None),
	] {
		let r = loose.read_int(path);
		let f = loose.read_float(path);
		match want {
			Some(v) => assert_eq!((r.status, r.value), (Status::Good, v), "{path} int"),
			None => {
				assert_eq!(r.status, Status::BadType, "{path} int");
				assert_eq!(f.status, Status::BadType, "{path} float");
			}
		}
	}
	assert_eq!(loose.read_float("n").value, 12.0);
	assert_eq!(loose.read_float("c").value, 1200.5);
	assert_eq!(loose.read_float("b").value, 1200.0);
	assert_eq!(loose.read_float("d").status, Status::BadType);
	assert_eq!(loose.get_string("b").as_deref(), Ok("$1,200"));
	for level in [Strictness::Standard, Strictness::Strict] {
		let doc = Document::parse_with(text, level).unwrap();
		for path in ["a", "b", "c", "d", "g", "h", "n"] {
			assert_eq!(
				doc.read_int(path).status,
				Status::BadType,
				"{path} int {level:?}"
			);
			assert_eq!(
				doc.read_float(path).status,
				Status::BadType,
				"{path} float {level:?}"
			);
		}
		assert_eq!(doc.get_string("c").as_deref(), Ok("1,200.50"));
	}
	// The bare ones stay bare, so they read as text after a save too.
	let out = loose.to_canonical();
	assert!(out.contains("\nd: 1,200\n"), "{out}");
	assert!(out.contains("\n\t- 80,443\n"), "{out}");
	assert!(out.starts_with("a: \"1,200\"\n"), "{out}");
	// A setter's value is written bare, and reads as text before the save.
	let mut set = Document::parse_with("", Strictness::Loose).unwrap();
	assert_eq!(set.set_string("s", "1,000"), shcl::SetStatus::Ok);
	assert_eq!(set.set_string_array("t", &["$1,000"]), shcl::SetStatus::Ok);
	let out = set.to_canonical();
	assert!(
		out.starts_with("s: 1,000\n") && out.ends_with(&with_stamp("t: [\"$1,000\"]\n")),
		"{out}"
	);
	assert!(!set.read_string("s").quoted);
	assert_eq!(set.read_int("s").status, Status::BadType);
	assert_eq!(set.read_int_array("t").value, vec![1000]);
	// Over a quoted value too, whatever its quote kind (2026101514324702).
	let mut over = Document::parse_with("a: \"x\"\nb: 'x'\nc: `x`\n", Strictness::Loose).unwrap();
	for (path, v) in [("a", "1,200"), ("b", "$1,200"), ("c", "1,200.50")] {
		assert_eq!(over.set_string(path, v), shcl::SetStatus::Ok);
		assert!(!over.read_string(path).quoted, "{path}");
		assert_eq!(over.read_int(path).status, Status::BadType, "{path} int");
	}
	assert_eq!(
		over.to_canonical(),
		"a: 1,200\nb: $1,200\nc: 1,200.50\n## SHCL format 3.0\n"
	);
	// A merge puts a stacked list in brackets, which quote its items.
	let mut merged = Document::parse_with("l:\n\t- 1,200\n", Strictness::Loose).unwrap();
	assert_eq!(merged.read_int_array("l").status, Status::BadType);
	merged.merge(&Document::parse("z: 1\n"));
	assert!(merged.to_canonical().starts_with("l: [\"1,200\"]\n"));
	assert_eq!(merged.read_int_array("l").value, vec![1200]);
	for doc in [&loose, &set, &over, &merged] {
		let back = Document::parse_with(&doc.to_canonical(), Strictness::Loose).unwrap();
		for path in ["a", "b", "c", "d", "e", "g", "h", "k", "n", "l", "s", "t"] {
			let (x, y) = (doc.read_int(path), back.read_int(path));
			assert_eq!((x.status, x.value), (y.status, y.value), "{path} int");
			let (x, y) = (doc.read_int_array(path), back.read_int_array(path));
			assert_eq!((x.status, x.value), (y.status, y.value), "{path} int[]");
			assert_eq!(
				doc.read_string(path).quoted,
				back.read_string(path).quoted,
				"{path}"
			);
		}
	}
}

// A trailing `.` is fine on a quoted thousands number, as on a plain one. A
// leading one is not, and a bare one stays bare (2026101318521195).
#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn loose_reads_a_quoted_thousands_number_with_a_trailing_dot() {
	let _id = test_id("ddxej");
	let text = "a: \"1,200.\"\nb: \"$1,200.\"\nc: \"1,200.%\"\nd: 1,200.\ne: \".1,200\"\nf: \"1,200 .\"\ng: \"1,200..\"\nh: '-1,200.'\nl:\n\t- 9,000.\n";
	let loose = Document::parse_with(text, Strictness::Loose).unwrap();
	for (path, want) in [
		("a", Some(1200)),
		("b", Some(1200)),
		("c", Some(12)),
		("d", None),
		("e", None),
		("f", None),
		("g", None),
		("h", Some(-1200)),
	] {
		let r = loose.read_int(path);
		let f = loose.read_float(path);
		match want {
			Some(v) => {
				assert_eq!((r.status, r.value), (Status::Good, v), "{path} int");
				assert_eq!(f.status, Status::Good, "{path} float");
			}
			None => {
				assert_eq!(r.status, Status::BadType, "{path} int");
				assert_eq!(f.status, Status::BadType, "{path} float");
			}
		}
	}
	assert_eq!(loose.read_float("a").value, 1200.0);
	assert_eq!(loose.read_float("c").value, 12.0);
	assert_eq!(loose.get_string("a").as_deref(), Ok("1,200."));
	assert_eq!(loose.read_int_array("l").status, Status::BadType);
	for level in [Strictness::Standard, Strictness::Strict] {
		let doc = Document::parse_with(text, level).unwrap();
		for path in ["a", "b", "c", "d", "h"] {
			assert_eq!(
				doc.read_int(path).status,
				Status::BadType,
				"{path} int {level:?}"
			);
			assert_eq!(
				doc.read_float(path).status,
				Status::BadType,
				"{path} float {level:?}"
			);
		}
	}
	let out = loose.to_canonical();
	assert!(out.contains("\nd: 1,200.\n"), "{out}");
	assert!(out.contains("\n\t- 9,000.\n"), "{out}");
	assert!(out.contains("\ne: \".1,200\"\n"), "{out}");
	let mut set = Document::parse_with("", Strictness::Loose).unwrap();
	assert_eq!(set.set_string("s", "1,000."), shcl::SetStatus::Ok);
	assert!(set.to_canonical().starts_with("s: 1,000.\n"));
	assert_eq!(set.read_int("s").status, Status::BadType);
	let mut merged = Document::parse_with(text, Strictness::Loose).unwrap();
	merged.merge(&Document::parse("z: 1\n"));
	assert!(merged.to_canonical().contains("\nl: [\"9,000.\"]\n"));
	assert_eq!(merged.read_int_array("l").value, vec![9000]);
	for doc in [&loose, &set, &merged] {
		let back = Document::parse_with(&doc.to_canonical(), Strictness::Loose).unwrap();
		for path in ["a", "b", "c", "d", "e", "f", "g", "h", "l", "s"] {
			let (x, y) = (doc.read_int(path), back.read_int(path));
			assert_eq!((x.status, x.value), (y.status, y.value), "{path} int");
			let (x, y) = (doc.read_float(path), back.read_float(path));
			assert_eq!(
				(x.status, x.value.to_bits()),
				(y.status, y.value.to_bits()),
				"{path} float"
			);
			let (x, y) = (doc.read_int_array(path), back.read_int_array(path));
			assert_eq!((x.status, x.value), (y.status, y.value), "{path} int[]");
		}
	}
}

// A Loose int read of a decimal rounds from the text's own digits, so one past 2^53 isn't rounded twice through a double first (2026112810190744).
#[test]
fn loose_int_rounds_a_long_decimal_from_its_digits() {
	let _id = test_id("dfyb3");
	let text = "a: 9007199254740993.0\nb: 4503599627370496.5\nc: 92233720368547758070%\nd: -4503599627370496.5\ne: 9223372036854775807.4\nf: 9223372036854775807.5\ng: -9223372036854775808.4\nh: 0.49999999999999999999\ni: 90071992547409931e-1\nj: \"9,007,199,254,740,993.5\"\nk: $9007199254740993.0\nm: 0.0e99999999999999999999\nn: 1e-99999999999999999999\no: 1e99999999999999999999\np: 250%\nq: .5\nr: -0.4\n";
	// `s` has more leading zeros in its exponent than Python's int() takes (2026122317203569).
	let text = format!("{text}s: 1e{}1\n", "0".repeat(5000));
	let loose = Document::parse_with(&text, Strictness::Loose).unwrap();
	for (path, want) in [
		("s", Some(10)),
		("a", Some(9_007_199_254_740_993)),
		("b", Some(4_503_599_627_370_497)),
		("c", Some(922_337_203_685_477_581)),
		("d", Some(-4_503_599_627_370_497)),
		("e", Some(i64::MAX)),
		("f", None),
		("g", Some(i64::MIN)),
		("h", Some(0)),
		("i", Some(9_007_199_254_740_993)),
		("j", Some(9_007_199_254_740_994)),
		("k", Some(9_007_199_254_740_993)),
		("m", Some(0)),
		("n", Some(0)),
		("o", None),
		("p", Some(3)),
		("q", Some(1)),
		("r", Some(0)),
	] {
		let r = loose.read_int(path);
		match want {
			Some(v) => assert_eq!((r.status, r.value), (Status::Good, v), "{path}"),
			None => assert_eq!(r.status, Status::BadType, "{path}"),
		}
	}
}

// migrate writes a 2.x comma list in brackets, with or without a blank
// after the comma, since 2.x read both as arrays. In a file that does not
// say it is 2.x, `a,b` is a string under these rules, so it is left and
// counted; `a, b` is an error here, so it converts either way. A lone bare
// value these rules refuse is quoted.
#[test]
fn migrate_brackets_a_2x_comma_list() {
	let _id = test_id("ddjya");
	let m = migrate(
		"x: a, b\ny: a,b\nz: \"q\", r\nw: New York,,b\nv: done:\nu: rw,noatime\n",
		Some("2.0"),
	);
	assert_eq!(m.ambiguous, 0);
	assert!(
		m.text.starts_with(
			"x: [a, b]\ny: [a, b]\nz: [\"q\", r]\nw: [\"New York\", b]\nv: \"done:\"\nu: [rw, noatime]\n"
		),
		"{:?}",
		m.text
	);
	let back = Document::parse(&m.text);
	assert!(back.diagnostics().is_empty(), "{:?}", back.diagnostics());
	let m = migrate("x: a, b\ny: a,b\n", None);
	assert_eq!(m.ambiguous, 1);
	assert!(m.text.starts_with("x: [a, b]\ny: a,b\n"), "{:?}", m.text);
}

// A 2.x comma list with one element left once the empty slots go was the
// plain value to 2.x, so `k: s,` and `k: s` were one field. In brackets they
// would be two, and `[s]` reads as that string too.
#[test]
fn migrate_writes_a_lone_2x_element_plain() {
	let _id = test_id("ddrgf");
	let m = migrate("k: s,\nk: s\nq: , \"a b\"\nc: x,\n\td: 1\n", Some("2.0"));
	assert_eq!((m.ambiguous, m.lost), (0, 0));
	assert!(
		m.text.starts_with("k: s\nk: s\nq: \"a b\"\nc: x\n\td: 1\n"),
		"{:?}",
		m.text
	);
	let back = Document::parse(&m.text);
	assert!(back.diagnostics().is_empty(), "{:?}", back.diagnostics());
	assert_eq!(back.count("k"), 1);
	assert_eq!(back.get_string("k").as_deref(), Ok("s"));
}

// A 2.x `*` item becomes `- `, and an item these rules would read as
// something else is quoted, such as one that looks like `- name: value`.
#[test]
fn migrate_writes_star_items_as_dashes() {
	let _id = test_id("ddk4w");
	let m = migrate(
		"list:\n\t* a\n\t* key: value\n\t* 'c'\n\t* O'Brien\n",
		Some("2.0"),
	);
	assert!(
		m.text
			.starts_with("list:\n\t- a\n\t- \"key: value\"\n\t- 'c'\n\t- O'Brien\n"),
		"{:?}",
		m.text
	);
	let back = Document::parse(&m.text);
	assert!(back.diagnostics().is_empty(), "{:?}", back.diagnostics());
	assert_eq!(
		back.get_string_array("list").unwrap(),
		["a", "key: value", "c", "O'Brien"]
	);
}

// A bare 2.x name not led by a letter is quoted, so `-x: y` and `- :0` stay
// fields rather than reading as list items, and `404` stays a name.
#[test]
fn migrate_quotes_a_name_not_led_by_a_letter() {
	let _id = test_id("ddk4x");
	let m = migrate("404: a\n-x: y\nl:\n\t- :0\na.9b: 2\n_id: 7\n", Some("2.0"));
	assert!(
		m.text
			.starts_with("\"404\": a\n\"-x\": y\nl:\n\t\"-\" :0\na.\"9b\": 2\n\"_id\": 7\n"),
		"{:?}",
		m.text
	);
	let back = Document::parse(&m.text);
	assert!(back.diagnostics().is_empty(), "{:?}", back.diagnostics());
	assert_eq!(back.get_string("\"-x\"").unwrap(), "y");
	assert_eq!(back.get_string("l.\"-\"").unwrap(), "0");
	assert_eq!(back.get_int("a.\"9b\"").unwrap(), 2);
}

// 2.x read a `◉` as text. A name, a bare value and a selector body holding
// one get the escape for a real mark, so they still read as that text.
#[test]
fn migrate_escapes_a_real_mark() {
	let _id = test_id("ddk4y");
	let m = migrate(
		"\"a\u{25C9}q\u{25C9}\": 1\nbare: My\u{25C9}SPACE\u{25C9}App\ns[x\u{25C9}y].p: 2\n",
		Some("2.0"),
	);
	let back = Document::parse(&m.text);
	assert!(
		back.diagnostics().is_empty(),
		"{:?}\n{}",
		back.diagnostics(),
		m.text
	);
	assert_eq!(
		back.paths()[..2],
		[
			"\"a\u{25C9}ESCAPE_CHAR\u{25C9}q\u{25C9}ESCAPE_CHAR\u{25C9}\"",
			"bare"
		],
		"{}",
		m.text
	);
	assert_eq!(
		back.get_string("bare").unwrap(),
		"My\u{25C9}SPACE\u{25C9}App"
	);
	assert_eq!(back.count("s"), 1);
	assert_eq!(back.get_string("s(0)").unwrap(), "x\u{25C9}y");
}

// A 2.x selector goes in parens, and a bare body these rules refuse, such
// as one with a quote or a space, is quoted, so its block still loads.
#[test]
fn migrate_quotes_a_bare_selector_these_rules_refuse() {
	let _id = test_id("ddk4z");
	let m = migrate("srv[O'Brien].port: 1\nsrv[New York].port: 2\n", Some("2.0"));
	assert!(
		m.text
			.starts_with("srv(\"O'Brien\").port: 1\nsrv(\"New York\").port: 2\n"),
		"{:?}",
		m.text
	);
	let back = Document::parse(&m.text);
	assert!(back.diagnostics().is_empty(), "{:?}", back.diagnostics());
	assert_eq!(back.count("srv"), 2);
}

// Every 2.x selector goes in parens: an index, a value, the sugar on a
// segment before the last, and a body with a paren in it, quoted. A selector
// in brackets is `E029` under these rules, so a file that does not say it is
// 2.x gets the same rewrite, with nothing counted.
#[test]
fn migrate_writes_selectors_in_parens() {
	let _id = test_id("ddke1");
	let text = "a[x].k: 1\nb: y\nb[0].k: 2\nc[a(b)].k: 3\ne:[f].g: 4\nr[\"x\"]:\n\ts: 1\n";
	let want = "a(x).k: 1\nb: y\nb(0).k: 2\nc(\"a(b)\").k: 3\ne(f).g: 4\nr(\"x\"):\n\ts: 1\n";
	for from_v2 in [true, false] {
		let m = migrate(text, v2_from(from_v2));
		assert_eq!((m.ambiguous, m.lost), (0, 0), "{}", m.text);
		assert!(m.text.starts_with(want), "{:?}", m.text);
	}
	let back = Document::parse(&migrate(text, Some("2.0")).text);
	assert!(back.diagnostics().is_empty(), "{:?}", back.diagnostics());
	assert_eq!(back.get_int("c(\"a(b)\").k").unwrap(), 3);
	assert_eq!(back.get_int("e(f).g").unwrap(), 4);
	assert_eq!(back.get_int("b(y).k").unwrap(), 2);
	assert_eq!(back.get_int("r(x).s").unwrap(), 1);
}

// What 2.x bound and nothing spells now is counted lost, so the CLI
// refuses at 7: a selector with a comma, which matched an array value, adn
// a comma list with lines under it. A list of only empty slots, which 2.x
// read as empty, is an empty value.
#[test]
fn migrate_counts_what_nothing_spells() {
	let _id = test_id("ddk50");
	let m = migrate("a[x, y].b: 1\n", Some("2.0"));
	assert_eq!(m.lost, 1);
	let m = migrate("a: 1, 2\n\tb: 1\nc: 3, 4\n", Some("2.0"));
	assert_eq!(m.lost, 1, "{}", m.text);
	let m = migrate("e: ,\nf: , # c\n", Some("2.0"));
	assert_eq!(m.lost, 0);
	assert!(m.text.starts_with("e:\nf: # c\n"), "{:?}", m.text);
	let back = Document::parse(&m.text);
	assert!(back.diagnostics().is_empty(), "{:?}", back.diagnostics());
	assert_eq!(back.get_string("e"), Err(shcl::Status::Empty));
}

// A file that does not say it is 2.x could be a 3.0 one. A piece that reads
// clean under these rules too, such as an escape, a backtick value, `[a]` or
// a `- ` item, is left as written and counted, so the CLI asks for
// --from=2.0 rather than changing a correct file at exit 0. A selector in
// brackets is `E029` now, so its line is rewritten the 2.x way.
#[test]
fn migrate_leaves_what_reads_clean_now() {
	let _id = test_id("ddk51");
	let text = "x: \"a\u{25C9}TAB\u{25C9}b\"\n\"n\u{25C9}TAB\u{25C9}\": 1\nl:\n\t- :0\ns[\"\u{25C9}TAB\u{25C9}\"].p: 1\nb: `abc`\nc: [a]\n";
	let m = migrate(text, None);
	assert_eq!(m.ambiguous, 5, "{}", m.text);
	assert_eq!(
		m.text,
		text.replace(
			"s[\"\u{25C9}TAB\u{25C9}\"]",
			"s(\"\u{25C9}ESCAPE_CHAR\u{25C9}TAB\u{25C9}ESCAPE_CHAR\u{25C9}\")"
		)
	);
	assert!(migrate(text, Some("2.0")).text.contains("ESCAPE_CHAR"));
}

// 2.x resolved a backslash pair in a value, an element, a `*` item, a
// selector body and the sugar, bare or quoted, so migrate writes the text
// 2.x read (2026101911300000). Any other backslash was text in 2.x too.
#[test]
fn migrate_writes_the_text_2x_read() {
	let _id = test_id("de60f");
	let text = "p: \"C:\\\\new\"\nt: C:\\temp\nq: a, b\ns: 'it\\'s'\nl: \"C:\\\\a\", x\\ty\nw: C:\\work\nsrv[a\\tb].port: 1\nn:['C:\\\\x']\nlist:\n\t* C:\\new\n";
	let m = migrate(text, Some("2.0"));
	assert_eq!((m.ambiguous, m.lost), (0, 0), "{}", m.text);
	assert!(
		m.text.starts_with(
			"p: \"C:\\new\"\nt: \"C:\u{25C9}TAB\u{25C9}emp\"\nq: [a, b]\ns: \"it's\"\nl: [\"C:\\a\", \"x\u{25C9}TAB\u{25C9}y\"]\nw: C:\\work\nsrv(\"a\u{25C9}TAB\u{25C9}b\").port: 1\nn: \"C:\\x\"\nlist:\n\t- \"C:\u{25C9}NEWLINE\u{25C9}ew\"\n"
		),
		"{:?}",
		m.text
	);
	let back = Document::parse(&m.text);
	assert!(back.diagnostics().is_empty(), "{:?}", back.diagnostics());
	assert_eq!(back.get_string("p").unwrap(), "C:\\new");
	assert_eq!(back.get_string("t").unwrap(), "C:\temp");
	assert_eq!(back.get_string("s").unwrap(), "it's");
	assert_eq!(back.get_string_array("l").unwrap(), ["C:\\a", "x\ty"]);
	assert_eq!(back.get_string("w").unwrap(), "C:\\work");
	assert_eq!(back.get_string("srv").unwrap(), "a\tb");
	assert_eq!(back.get_string("n").unwrap(), "C:\\x");
	assert_eq!(back.get_string_array("list").unwrap(), ["C:\new"]);
	// The call from the report. Without from_v2 the file could be a 3.0 one,
	// so the two values are left and counted. Dated 2026-09-01, so it's found
	// to be 2.0 rather than 3.0-a37, which reads the comma list too.
	let text = "p: \"C:\\\\new\"\nt: C:\\temp\nq: a, b\n";
	let up = upgrade_dated(text, Some(1788220800), None, true);
	assert!(
		!up.current && up.ambiguous == 2 && up.text == text,
		"{up:?}"
	);
	let up = shcl::upgrade(text, Some("2.0"), true);
	assert!(!up.current && up.ambiguous == 0 && up.lost == 0, "{up:?}");
	let back = Document::parse(&up.text);
	assert_eq!(back.get_string("p").unwrap(), "C:\\new");
	assert_eq!(back.get_string("t").unwrap(), "C:\temp");
}

// 2.x trimmed a piece before it read the escapes, so a blank behind a backslash went at every edge, whichever White_Space character it was (2026120311082264).
#[test]
fn migrate_trims_a_blank_behind_a_backslash() {
	let _id = test_id("dh1ce");
	for c in
		" \t\u{b}\u{c}\u{85}\u{a0}\u{1680}\u{2003}\u{2028}\u{2029}\u{202f}\u{205f}\u{3000}".chars()
	{
		let text = format!(
			"v: x\\{c}\nh: x\\{c}# n\nl: a\\{c}, b\\{c}{c}, c\\{c}\ni:\n\t* x\\{c}\nk: x\\{c}y\n"
		);
		for from in ["1.0", "1.1", "2.0"] {
			let m = migrate(&text, Some(from));
			assert_eq!((m.ambiguous, m.lost), (0, 0), "{c:?} {from}");
			let back = Document::parse(&m.text);
			assert!(back.diagnostics().is_empty(), "{c:?} {:?}", m.text);
			assert_eq!(back.get_string("v").unwrap(), "x\\", "{c:?}");
			assert_eq!(back.get_string("h").unwrap(), "x\\", "{c:?}");
			assert_eq!(
				back.get_string_array("l").unwrap(),
				["a\\", "b\\", "c\\"],
				"{c:?}"
			);
			assert_eq!(back.get_string_array("i").unwrap(), ["x\\"], "{c:?}");
			assert_eq!(back.get_string("k").unwrap(), format!("x\\{c}y"), "{c:?}");
		}
	}
	let m = migrate(
		"dirs: C:\\Logs\\ , D:\\Data\\ , x\ne: a\\ , b\nf: a\\\\ , b\ng: a\\ ,\nh: a\\\\\\ , \"q\" \\ , c\ni: p\\ q\nj: a, b\\ # c\n",
		Some("2.0"),
	);
	assert!(m.text.starts_with("dirs: [\"C:\\Logs\\\", \"D:\\Data\\\", x]\ne: [\"a\\\", b]\nf: [a\\, b]\ng: \"a\\\"\nh: [\"a\\\\\", '\"q\" \\', c]\ni: p\\ q\nj: [a, b\\] # c\n"), "{}", m.text);
}

// A file that does not say it is 2.x could be a 3.0 one, where a backslash
// is text. A piece that reads clean under these rules too is left and
// counted, so the CLI asks for --from=2.0. A line these rules refuse is 2.x
// either way, and converts, and `from` naming 2.0 converts it whole. A
// hand-typed `Format 2` line is ignored, as no shcl wrote one
// (2026120908123388), so it no longer stands in for `from`.
#[test]
fn migrate_counts_a_backslash_pair_in_an_unstamped_file() {
	let _id = test_id("de60g");
	let text = "p: \"C:\\\\new\"\nt: C:\\temp\nw: C:\\work\nb: \"say \\\"hi\\\"\"\nl: a\\tb, c\n";
	let m = migrate(text, None);
	assert_eq!((m.ambiguous, m.lost), (2, 0), "{}", m.text);
	assert_eq!(
		m.text,
		"p: \"C:\\\\new\"\nt: C:\\temp\nw: C:\\work\nb: 'say \"hi\"'\nl: [\"a\u{25C9}TAB\u{25C9}b\", c]\n"
	);
	let m = migrate(text, Some("2.0"));
	assert_eq!((m.ambiguous, m.lost), (0, 0), "{}", m.text);
	assert!(
		m.text
			.starts_with("p: \"C:\\new\"\nt: \"C:\u{25C9}TAB\u{25C9}emp\"\n"),
		"{:?}",
		m.text
	);
}

// 1.2 read a quoted name as typed and 2.0 resolved its backslash pairs, so
// a name with one reads two ways across 2.x. Without `from` it stays as
// written and counts as lost, and the rest of its line still converts. With
// `from`, the format's step reads it as that format did, so it isn't lost
// (2026111919213927). Any other backslash in a name was text under both.
#[test]
fn migrate_counts_a_quoted_name_with_a_backslash_pair_lost() {
	let _id = test_id("de60h");
	let text = "'k\\\\x': C:\\temp\n\"n\\ty\".z: 1\n\"a\\b\": 2\nr: 3\n";
	let m = migrate(text, None);
	assert_eq!(m.lost, 2, "{}", m.text);
	assert_eq!(m.ambiguous, 1, "{}", m.text);
	for from in ["2.0", "1.1", "1.0"] {
		let m = migrate(text, Some(from));
		assert_eq!(m.lost, 0, "from {from}: {}", m.text);
		assert_eq!(m.ambiguous, 0, "from {from}: {}", m.text);
	}
	// 2.0 resolved a name's backslash pairs, and 1.1 keyed it as typed.
	for (from, names) in [
		(
			"2.0",
			"\"k\\x\": \"C:\u{25C9}TAB\u{25C9}emp\"\n\"n\u{25C9}TAB\u{25C9}y\".z: 1\n",
		),
		(
			"1.1",
			"'k\\\\x': \"C:\u{25C9}TAB\u{25C9}emp\"\n\"n\\ty\".z: 1\n",
		),
	] {
		let m = migrate(text, Some(from));
		assert!(
			m.text.starts_with(&format!("{names}\"a\\b\": 2\nr: 3\n")),
			"from {from}: {:?}",
			m.text
		);
	}
	// upgrade's `from` takes the file as 2.0 the same way (2026111917071578).
	let up = shcl::upgrade(text, Some("2.0"), true);
	assert_eq!(up.lost, 0, "{up:?}");
}

const DEFAULT_TEXT: &str = "port: abc  # the port\nempty:\ngood: 8080\nlist: [80, 443]\nflag: maybe\nports: 80\nwords: a\nscript:\n\t```sh\n\techo hi\n\t```\nsrv:\n\tk: 1\nn: $5\n";

// A default form writes where the field is missing, empty or does not read
// as its type, and keeps a value it replaces above the field as a comment
// with a note. A raw block stays (RawBlock), an array on a field with lines
// under it is refused as from the plain setter, and the value is judged
// first. The typed read decides, at the document's strictness, so `$5` is
// an int only when loose. A second call writes nothing, and the canonical
// text is a fixpoint. Same table in every runner.
#[test]
fn default_fills_what_does_not_read() {
	let _id = test_id("ddrnb");
	let note = |line: &str, path: &str, what: &str| {
		format!(
			"# {line}  ## replaced by shcl when setting a default for {path}, 2026-10-04 00:15:00 PDT: not {what}"
		)
	};
	// op line, status, the note above the field or "", whether it writes.
	let rows: Vec<(&str, &str, String, bool)> = vec![
		(
			"int-default\tport\t9",
			"Ok",
			note("port: abc", "port", "an int"),
			true,
		),
		("int-default\tempty\t3", "Ok", String::new(), true),
		("int-default\tgood\t1", "Ok", String::new(), false),
		(
			"int-default\tlist\t1",
			"Ok",
			note("list: [80, 443]", "list", "an int"),
			true,
		),
		(
			"float-default\tlist\t1.5",
			"Ok",
			note("list: [80, 443]", "list", "a float"),
			true,
		),
		(
			"bool-default\tflag\ttrue",
			"Ok",
			note("flag: maybe", "flag", "a bool"),
			true,
		),
		(
			"datetime-default\tport\t2026-01-02",
			"Ok",
			note("port: abc", "port", "a datetime"),
			true,
		),
		("int-array-default\tports\t1", "Ok", String::new(), false),
		(
			"int-array-default\twords\t1\t2",
			"Ok",
			note("words: a", "words", "an int array"),
			true,
		),
		(
			"raw-default\tport\tsh\techo",
			"Ok",
			note("port: abc", "port", "a raw block"),
			true,
		),
		("int-default\tscript\t1", "RawBlock", String::new(), false),
		(
			"int-array-default\tscript\t1",
			"RawBlock",
			String::new(),
			false,
		),
		("string-default\tscript\tx", "Ok", String::new(), false),
		("string-default\tempty\tx", "Ok", String::new(), true),
		("literal-default\tport\t[1, 2]", "Ok", String::new(), false),
		("int-default\tsrv\t5", "Ok", String::new(), true),
		(
			"int-array-default\tsrv\t1",
			"HasChildren",
			String::new(),
			false,
		),
		(
			"int-default\tn\t1",
			"Ok",
			note("n: $5", "n", "an int"),
			true,
		),
	];
	for (op, want, want_note, writes) in &rows {
		let mut doc = Document::parse(DEFAULT_TEXT);
		let before = doc.to_canonical();
		let path = op.split('\t').nth(1).unwrap();
		let had = doc.comments(path).len();
		let got = match try_apply_op(&mut doc, op) {
			Ok(()) => "Ok".to_string(),
			Err(e) => e.rsplit(": ").next().unwrap_or_default().to_string(),
		};
		assert_eq!(&got, want, "{op:?}");
		let after = doc.to_canonical();
		assert_eq!(after != before, *writes, "{op:?}:\n{after}");
		let notes = doc.comments(path);
		if want_note.is_empty() {
			assert_eq!(notes.len(), had, "{op:?}: {notes:?}");
		} else {
			assert_eq!(notes.len(), had + 1, "{op:?}: {notes:?}");
			assert_eq!(&notes[had], want_note, "{op:?}");
			assert!(
				after.contains(&format!("{}\n", notes[had])),
				"{op:?}:\n{after}"
			);
		}
		let back = Document::parse(&after);
		assert_eq!(back.to_canonical(), after, "{op:?}: not a fixpoint");
		let mut again = Document::parse(&after);
		try_apply_op(&mut doc, op).ok();
		try_apply_op(&mut again, op).ok();
		assert_eq!(doc.to_canonical(), after, "{op:?}: a second call wrote");
		assert_eq!(
			again.to_canonical(),
			after,
			"{op:?}: a call on the reload wrote"
		);
	}
	let mut nan = Document::parse(DEFAULT_TEXT);
	assert_eq!(
		nan.set_float_default("port", f64::NAN),
		shcl::SetStatus::NotFinite
	);
	assert_eq!(
		nan.to_canonical(),
		Document::parse(DEFAULT_TEXT).to_canonical()
	);
	let mut loose = Document::parse_with(DEFAULT_TEXT, Strictness::Loose).unwrap();
	let before = loose.to_canonical();
	assert_eq!(loose.set_int_default("n", 1), shcl::SetStatus::Ok);
	assert_eq!(loose.to_canonical(), before);
	assert_eq!(loose.read_int("n").status, Status::Good);
}

// A replaced line kept as a comment goes through the save that keeps lines,
// `fmt` and a reload unchanged, and a run of the same defaults on the saved
// text writes nothing. Same fixture in every runner.
#[test]
fn default_replace_round_trips() {
	let _id = test_id("ddrnf");
	let text = "srv:\n    Port:   abc     # keep\n    other: 1\nlist:\n  - 80\n  - x  # ex\nn: 5\n";
	let ops = [
		"int-default\tsrv.port\t9",
		"int-array-default\tlist\t1\t2",
		"int-default\tn\t7",
	];
	let want = "srv:\n    # port: abc  ## replaced by shcl when setting a default for srv.port, 2026-10-04 00:15:00 PDT: not an int\n    Port:   9     # keep\n    other: 1\n# ex\n# list: [80, x]  ## replaced by shcl when setting a default for list, 2026-10-04 00:15:00 PDT: not an int array\nlist:\n    - 1\n    - 2\nn: 5\n## SHCL format 3.0\n";
	let mut doc = Document::parse_keep_lines(text, Strictness::Standard).unwrap();
	for op in ops {
		apply_op(&mut doc, op, op);
	}
	let (saved, kept) = doc.to_text_keep_lines().unwrap();
	assert!(kept, "fell back to canonical:\n{saved}");
	assert_eq!(saved, want);
	let canon = doc.to_canonical();
	assert_eq!(Document::parse(&saved).to_canonical(), canon);
	assert_eq!(
		Document::parse(&canon).to_canonical(),
		canon,
		"fmt is not a fixpoint"
	);
	let mut back = Document::parse_keep_lines(&saved, Strictness::Standard).unwrap();
	for op in ops {
		apply_op(&mut back, op, op);
	}
	assert_eq!(back.to_text_keep_lines(), Ok((saved.clone(), true)));
	let notes = back.comments("srv.port");
	assert_eq!(notes.len(), 1, "{notes:?}");
	assert!(saved.contains(&notes[0]));
	assert_eq!(back.get_int("srv.port"), Ok(9));
	assert_eq!(back.get_int_array("list"), Ok(vec![1, 2]));
}

// read_named_schema reads a Schema line by check's rules: from the config's
// directory, or the working directory when the path has none; a URL is never
// fetched; only a regular file is read, and none over 16 MiB. The CLI's check
// is this call, so its rows in cli-regress pin the same rules. Same fixture
// in every runner.
#[cfg_attr(miri, ignore = "opens with O_NONBLOCK, which Miri can't")]
#[test]
fn read_named_schema_follows_check_rules() {
	let _id = test_id("ddrn7");
	use shcl::{SchemaStatus as S, read_named_schema};
	let dir = std::env::temp_dir().join(format!("shcl-namedschema-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(dir.join("sub")).unwrap();
	let d = dir.to_str().unwrap();
	let cfg = format!("{}/cfg.shcl", d);
	std::fs::write(dir.join("s.shcl"), "field: port\n").unwrap();
	std::fs::write(dir.join("bad.shcl"), b"a: \xff\n").unwrap();
	std::fs::write(dir.join("big.shcl"), vec![b'a'; (16 << 20) + 1]).unwrap();
	let line = |r: &str| format!("a: 1\n##    Schema   {}\n", r);

	let r = read_named_schema(&line("s.shcl"), &cfg);
	assert_eq!(
		(
			r.status,
			r.text.as_str(),
			r.path.clone(),
			r.line,
			r.message.as_str()
		),
		(S::Good, "field: port\n", format!("{}/s.shcl", d), 2, "")
	);
	let abs = format!("{}/s.shcl", d);
	assert_eq!(read_named_schema(&line(&abs), "cfg.shcl").path, abs);
	assert_eq!(read_named_schema(&line(&abs), "cfg.shcl").status, S::Good);

	let r = read_named_schema("a: 1\n", &cfg);
	assert_eq!((r.status, r.path.as_str(), r.line), (S::NotFound, "", 0));
	let r = read_named_schema("##    Schema\na: 1\n", &cfg);
	assert_eq!((r.status, r.path.as_str(), r.line), (S::Empty, "", 1));

	let r = read_named_schema(&line("https://example.com/s.shcl"), &cfg);
	assert_eq!(
		(r.status, r.path.as_str(), r.text.as_str()),
		(S::Url, "https://example.com/s.shcl", "")
	);
	assert!(!r.message.is_empty());

	for (file, want) in [
		("cfg.shcl", "./gone.shcl"),
		("-", "./gone.shcl"),
		("", "./gone.shcl"),
	] {
		let r = read_named_schema(&line("gone.shcl"), file);
		assert_eq!(
			(r.status, r.path.as_str()),
			(S::FileNotFound, want),
			"{:?}",
			file
		);
	}
	let r = read_named_schema(&line("gone.shcl"), &cfg);
	assert_eq!(r.status, S::FileNotFound);
	assert!(
		r.message.starts_with(&format!("{}/gone.shcl: ", d)),
		"{}",
		r.message
	);

	let named = |r: &str| read_named_schema(&line(r), &cfg).status;
	assert_eq!(named("sub"), S::IsDirectory);
	assert_eq!(named("big.shcl"), S::TooLarge);
	assert_eq!(named("bad.shcl"), S::Unreadable);
	assert_eq!(named("s.shcl\0x"), S::Unreadable);
	#[cfg(unix)]
	{
		assert_eq!(named("/dev/null"), S::NotRegular);
		let fifo = dir.join("fifo");
		assert!(
			std::process::Command::new("mkfifo")
				.arg(&fifo)
				.status()
				.unwrap()
				.success()
		);
		assert_eq!(named("fifo"), S::NotRegular);
		assert_eq!(named("//host/share/s.shcl"), S::FileNotFound);
	}
	#[cfg(windows)]
	{
		assert_eq!(named("NUL"), S::NotRegular);
		for r in [
			"//host/share/s.shcl",
			"\\\\host\\share\\s.shcl",
			"\\??\\C:\\s.shcl",
		] {
			let got = read_named_schema(&line(r), &cfg);
			assert_eq!((got.status, got.path.as_str()), (S::NetworkPath, r));
		}
	}
	assert_eq!(S::FileNotFound.to_string(), "FileNotFound");
	let _ = std::fs::remove_dir_all(&dir);
}

// kind() and read_kind(): what the value at a path is, from the stored form,
// with the status read_line() gives. Same fixture in every runner.
#[test]
fn kind_reads_say_what_is_there() {
	let _id = test_id("ddrn3");
	use shcl::Status::{BadPath, Good, Multiple, NotFound};
	use shcl::ValueKind::{Array, Empty, Raw, Scalar};
	let text = "name: demo\nquoted: \"\"\ntags: [a, b]\none: [80]\nnone: []\nlist:\n\t- x\n\t- y\nnotes:\n\t~~~sql\n\tselect 1\n\t~~~\nblank:\nsite: a\n\tport: 1\nsite: b\nsrv:\n\thost: h\nlog: [x] y\n\tlevel: 1\n";
	let mut doc = Document::parse(text);
	let k = doc.read_kind("name");
	assert_eq!((k.value, k.status, k.line), (Scalar, Good, 1));
	// `[80]` and `[]` are arrays though a scalar read takes them, and a
	// section header or a line kept for its value is empty.
	for (p, want) in [
		("quoted", Scalar),
		("tags", Array),
		("one", Array),
		("none", Array),
		("list", Array),
		("notes", Raw),
		("blank", Empty),
		("srv", Empty),
		("srv.host", Scalar),
		("site(0)", Scalar),
		("site(0).port", Scalar),
		("log", Empty),
		("log.level", Scalar),
	] {
		let k = doc.read_kind(p);
		assert_eq!((k.value, k.status), (want, Good), "{p:?}");
		assert_eq!(doc.kind(p), want, "{p:?}");
	}
	let k = doc.read_kind("notes");
	assert_eq!(k.line, 9);
	for (p, want) in [
		("site", Multiple),
		("site(*)", Multiple),
		("site(*).port", Multiple),
		("*", Multiple),
		("nope", NotFound),
		("site(1).port", NotFound),
		("site(2)", NotFound),
		("site[0].port", BadPath),
		("site(.port", BadPath),
		("site..port", BadPath),
		("", BadPath),
		("user name", BadPath),
		("site.port: 1", BadPath),
		("h:p", BadPath),
	] {
		let k = doc.read_kind(p);
		assert_eq!((k.value, k.status, k.line), (Empty, want, 0), "{p:?}");
		assert_eq!(doc.kind(p), Empty, "{p:?}");
	}
	let names: Vec<String> = [Empty, Scalar, Array, Raw]
		.iter()
		.map(|k| k.to_string())
		.collect();
	assert_eq!(names, ["Empty", "Scalar", "Array", "Raw"]);
	assert_eq!(doc.to_canonical(), Document::parse(text).to_canonical());
	// A node a setter built has the kind its setter wrote, and no line.
	assert_eq!(doc.set_int("built", 1), shcl::SetStatus::Ok);
	assert_eq!(doc.set_int_array("arr", &[1]), shcl::SetStatus::Ok);
	assert_eq!(doc.set_raw("body", "x", ""), shcl::SetStatus::Ok);
	assert_eq!(doc.set_comment("note", "# c"), shcl::SetStatus::Ok);
	assert_eq!(doc.set_int("blank", 2), shcl::SetStatus::Ok);
	for (p, want) in [
		("built", Scalar),
		("arr", Array),
		("body", Raw),
		("note", Empty),
		("blank", Scalar),
	] {
		let k = doc.read_kind(p);
		assert_eq!((k.value, k.status), (want, Good), "{p:?}");
	}
	assert_eq!(doc.read_kind("built").line, 0);
}

/// format_diagnostic gives the CLI's stderr line, and Display is the same.
/// Same fixture in every runner; the prose is each binding's own.
#[test]
fn format_diagnostic_is_the_cli_line() {
	let _id = test_id("ddyef");
	use shcl::{Diagnostic, Severity, format_diagnostic};
	let doc = shcl::Document::parse("a: 1\nb: [x\n");
	let d = &doc.diagnostics()[0];
	assert_eq!(
		format_diagnostic(d),
		format!("line 2: Error: E019 {}", d.message)
	);
	assert!(!d.message.is_empty());
	assert_eq!(d.to_string(), format_diagnostic(d));
	let made = |line, severity, code, message: &str| Diagnostic {
		line,
		severity,
		code,
		message: message.to_string(),
	};
	for (d, want) in [
		(made(4, Severity::Hint, "H001", ""), "line 4: Hint: H001"),
		(
			made(1, Severity::Error, "V090", "z"),
			"schema line 1: Error: V090 z",
		),
		(
			made(3, Severity::Error, "V091", "x y"),
			"schema line 3: Error: V091 x y",
		),
		(
			made(2, Severity::Error, "V092", "z"),
			"schema line 2: Error: V092 z",
		),
		(
			made(6, Severity::Error, "V093", "z"),
			"schema line 6: Error: V093 z",
		),
		(
			made(8, Severity::Error, "V094", "z"),
			"schema line 8: Error: V094 z",
		),
		(
			made(7, Severity::Error, "V095", "z"),
			"schema line 7: Error: V095 z",
		),
		(
			made(0, Severity::Error, "V096", "z"),
			"line 0: Error: V096 z",
		),
		(
			made(0, Severity::Error, "V097", "z"),
			"line 0: Error: V097 z",
		),
		(
			made(0, Severity::Error, "V099", "z"),
			"line 0: Error: V099 z",
		),
		(
			made(5, Severity::Error, "V001", "z"),
			"line 5: Error: V001 z",
		),
	] {
		assert_eq!(format_diagnostic(&d), want);
	}
	assert_eq!(Severity::Error.to_string(), "Error");
	assert_eq!(Severity::Hint.to_string(), "Hint");
}

/// format_value is the text set_string writes after `k: ` in a fresh document,
/// None exactly where set_string refuses, and it reads back as the text it was
/// handed. Over the setter soup, the review's examples and the typed setters'
/// texts. Same fixture in every runner.
#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn format_value_is_the_setters_text() {
	let _id = test_id("ddyfm");
	use shcl::{SetStatus, format_float, format_value};
	let mut inputs = soup_inputs();
	for s in FORMAT_VALUE_EXTRA {
		inputs.push(s.to_string());
	}
	for s in &inputs {
		let mut doc = Document::new();
		let st = doc.set_string("k", s);
		let got = format_value(s);
		if st != SetStatus::Ok {
			assert_eq!(got, None, "set_string refused {s:?} ({st:?})");
			continue;
		}
		let text = got.unwrap_or_else(|| panic!("no text for {s:?}, which set_string took"));
		assert_eq!(
			doc.to_canonical(),
			with_stamp(&format!("k: {text}\n")),
			"{s:?}"
		);
		assert_eq!(
			Document::parse(&format!("k: {text}\n"))
				.read_string("k")
				.value,
			*s,
			"{s:?} did not read back"
		);
	}
	// Bare where quote_segment quotes them.
	for s in ["2020", "@null", "1,200", "a.b", "-x"] {
		assert_eq!(format_value(s).as_deref(), Some(s));
		assert_ne!(quote_segment(s), s);
	}
	assert_eq!(
		format_value("He said \"hi\", it's").as_deref(),
		Some("\"He said ◉DOUBLE_QUOTE◉hi◉DOUBLE_QUOTE◉, it's\"")
	);
	assert_eq!(format_value("`#FF8800`").as_deref(), Some("\"`#FF8800`\""));
	// The typed setters write their value's text the way set_string would.
	let one = |set: &dyn Fn(&mut Document) -> SetStatus| {
		let mut d = Document::new();
		assert_eq!(set(&mut d), SetStatus::Ok);
		d.to_canonical()
	};
	let want = |t: &str| with_stamp(&format!("k: {}\n", format_value(t).unwrap_or_default()));
	assert_eq!(one(&|d| d.set_int("k", -2020)), want("-2020"));
	assert_eq!(one(&|d| d.set_float("k", 0.1)), want(&format_float(0.1)));
	assert_eq!(one(&|d| d.set_bool("k", true)), want("true"));
	let dt = parse_datetime("2026-07-12T14:30").unwrap_or_default();
	assert_eq!(one(&|d| d.set_datetime("k", &dt)), want(&dt.to_string()));
	assert_eq!(
		want(&dt.to_string()),
		"k: \"2026-07-12T14:30\"\n## SHCL format 3.0\n"
	);
}

/// spec.md says a `Document` is `Send` and `Sync`, so threads can read one at
/// once. A field that isn't stops this compiling (2026101514324720).
#[test]
fn document_is_send_and_sync() {
	let _id = test_id("de18r");
	fn shared<T: Send + Sync>() {}
	shared::<Document>();
}

/// spec.md: `name(` + `quote_segment(value)` + `)` picks the instance holding
/// that value, numbers included, where `site(0)` is the first instance. Over
/// the spec's examples and the setter soup, each value written with
/// format_value under one name (2026101514324720). Same fixture in every
/// runner.
#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn quote_segment_selects_a_held_value() {
	let _id = test_id("de18m");
	use shcl::format_value;
	let mut values: Vec<String> = [
		"first",
		"0",
		"2020",
		"@null",
		"a.b",
		"1,200",
		"-x",
		"a b",
		"x)",
		"(y",
		"a=b",
		"*",
		"true",
		"1.5",
		"2026-07-12",
	]
	.iter()
	.map(|s| s.to_string())
	.collect();
	values.extend(soup_inputs());
	let mut text = String::new();
	let mut held: Vec<String> = Vec::new();
	for v in values {
		if held.contains(&v) {
			continue;
		}
		if let Some(f) = format_value(&v) {
			text.push_str(&format!("site: {f}\n"));
			held.push(v);
		}
	}
	let doc = Document::parse(&text);
	assert_eq!(doc.count("site"), held.len(), "{text}");
	assert_eq!(doc.read_string("site(0)").value, "first");
	for v in &held {
		let path = format!("site({})", quote_segment(v));
		assert_eq!(doc.count(&path), 1, "{v:?} as {path:?}");
		let r = doc.read_string(&path);
		assert_eq!(
			(r.value.as_str(), r.status),
			(v.as_str(), shcl::Status::Good),
			"{v:?} as {path:?}"
		);
	}
}

/// Texts the format_value fixture adds to the setter soup: the review's
/// examples, thousands numbers, and the typed setters' texts.
const FORMAT_VALUE_EXTRA: &[&str] = &[
	"2020",
	"@null",
	"1,200",
	"a.b",
	"-x",
	"He said \"hi\", it's",
	"`#FF8800`",
	"`",
	"$1,200",
	"1,200.50",
	"-1,200",
	"80,443",
	"rw,noatime",
	"2026-07-12T14:30",
	"-0.5",
	"true",
	"◉",
	"a◉NEWLINE◉b",
	"x\u{200b}y",
];

/// format_array is the text set_string_array writes after `k: ` in a fresh
/// document, None exactly where set_string_array refuses, and it reads back as
/// the texts it was handed. Each text of the format_value fixture alone and
/// after another element, all of them at once, and none; an element is
/// format_value's text but for a thousands number, which brackets quote; and
/// the typed array setters' texts. Same fixture in every runner.
#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn format_array_is_the_setters_text() {
	let _id = test_id("ddykv");
	use shcl::{SetStatus, format_array, format_float, format_value};
	let mut texts = soup_inputs();
	for s in FORMAT_VALUE_EXTRA {
		texts.push(s.to_string());
	}
	let mut arrays: Vec<Vec<&str>> = texts.iter().map(|s| vec![s.as_str()]).collect();
	arrays.extend(texts.iter().map(|s| vec!["x", s.as_str()]));
	arrays.push(FORMAT_VALUE_EXTRA.to_vec());
	arrays.push(Vec::new());
	for a in &arrays {
		let mut doc = Document::new();
		let st = doc.set_string_array("k", a);
		let got = format_array(a);
		if st != SetStatus::Ok {
			assert_eq!(got, None, "set_string_array refused {a:?} ({st:?})");
			continue;
		}
		let text = got.unwrap_or_else(|| panic!("no text for {a:?}, which set_string_array took"));
		assert_eq!(
			doc.to_canonical(),
			with_stamp(&format!("k: {text}\n")),
			"{a:?}"
		);
		assert_eq!(
			Document::parse(&format!("k: {text}\n"))
				.read_string_array("k")
				.value,
			*a,
			"{a:?} did not read back"
		);
	}
	// One element is format_value's text in brackets, but for a thousands
	// number.
	let thousands = ["1,200", "$1,200", "1,200.50", "-1,200", "80,443"];
	for s in &texts {
		let (Some(el), Some(one)) = (format_array(&[s.as_str()]), format_value(s)) else {
			continue;
		};
		if thousands.contains(&s.as_str()) {
			assert_eq!((one.as_str(), el), (s.as_str(), format!("[\"{s}\"]")));
		} else {
			assert_eq!(el, format!("[{one}]"), "{s:?}");
		}
	}
	assert_eq!(format_array(&[]).as_deref(), Some("[]"));
	assert_eq!(format_array(&["80"]).as_deref(), Some("[80]"));
	assert_eq!(
		format_array(&["80", "a b", "1,200", "@null"]).as_deref(),
		Some("[80, \"a b\", \"1,200\", @null]")
	);
	// The typed array setters write their values' texts the way
	// set_string_array would.
	let one = |set: &dyn Fn(&mut Document) -> SetStatus| {
		let mut d = Document::new();
		assert_eq!(set(&mut d), SetStatus::Ok);
		d.to_canonical()
	};
	let want = |t: &[&str]| with_stamp(&format!("k: {}\n", format_array(t).unwrap_or_default()));
	assert_eq!(
		one(&|d| d.set_int_array("k", &[-2020, 80])),
		want(&["-2020", "80"])
	);
	let f = format_float(0.1);
	assert_eq!(one(&|d| d.set_float_array("k", &[0.1])), want(&[&f]));
	assert_eq!(
		one(&|d| d.set_bool_array("k", &[true, false])),
		want(&["true", "false"])
	);
	let dt = parse_datetime("2026-07-12T14:30").unwrap_or_default();
	let dts = dt.to_string();
	assert_eq!(
		one(&|d| d.set_datetime_array("k", std::slice::from_ref(&dt))),
		want(&[&dts])
	);
	assert_eq!(
		want(&[&dts]),
		"k: [\"2026-07-12T14:30\"]\n## SHCL format 3.0\n"
	);
}

/// A save over the file a load read refuses when another program changed it
/// since, writes nothing, and writes with force. A save over a file the
/// document never read, a parse's included, is refused the same way, and
/// nothing at the path is written (2026102910482342, 2026110613470307,
/// 2026110907535001).
#[test]
fn a_save_over_a_file_changed_since_the_load_is_refused() {
	let _id = test_id("dekj6");
	use shcl::{SaveError, SaveOptions};
	let dir = std::env::temp_dir().join(format!("shcl-changed-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let at = |name: &str| dir.join(name).to_str().unwrap().to_string();
	let read = |p: &str| std::fs::read_to_string(p).unwrap();
	let changed = |p: &str| SaveError::Changed {
		path: p.to_string(),
	};
	let force = SaveOptions {
		force: true,
		..SaveOptions::default()
	};
	let f = at("f.shcl");
	std::fs::write(&f, "a: 1\n").unwrap();
	let (mut doc, _) = Document::load_file(&f);
	let _ = doc.set_int("a", 2);
	std::fs::write(&f, "a: 9\n").unwrap();
	assert_eq!(doc.save_file(&f), Err(changed(&f)));
	assert_eq!(doc.save_file_lossy(&f), Err(changed(&f)));
	assert_eq!(read(&f), "a: 9\n");
	assert_eq!(
		doc.save_file(&f).unwrap_err().to_string(),
		format!(
			"{f}: refusing to save: what's there isn't what this document read or wrote; nothing written, and force writes over it"
		)
	);
	assert_eq!(doc.save_file_with(&f, &force), Ok(false));
	assert_eq!(read(&f), "a: 2\n## SHCL format 3.0\n");
	// The next save is checked against what that one wrote.
	let _ = doc.set_int("a", 3);
	assert_eq!(doc.save_file(&f), Ok(()));
	assert_eq!(read(&f), "a: 3\n## SHCL format 3.0\n");
	// The same bytes written again are no change.
	std::fs::write(&f, "a: 3\n## SHCL format 3.0\n").unwrap();
	assert_eq!(doc.save_file(&f), Ok(()));

	// The line-keeping save, and a link to the file, are checked too.
	std::fs::write(&f, "a: 1 # one\n").unwrap();
	let (mut kept, _) = Document::load_file_keep_lines(&f, Strictness::Standard).unwrap();
	let _ = kept.set_int("a", 2);
	std::fs::write(&f, "a: 9 # nine\n").unwrap();
	assert_eq!(kept.save_file_keep_lines(&f), Err(changed(&f)));
	#[cfg(unix)]
	{
		let link = at("link.shcl");
		std::os::unix::fs::symlink(&f, &link).unwrap();
		assert_eq!(kept.save_file_keep_lines(&link), Err(changed(&link)));
	}
	assert_eq!(read(&f), "a: 9 # nine\n");
	let keep_force = SaveOptions {
		keep_lines: true,
		force: true,
		..SaveOptions::default()
	};
	assert_eq!(kept.save_file_with(&f, &keep_force), Ok(true));
	assert_eq!(read(&f), "a: 2 # one\n## SHCL format 3.0\n");

	// Nothing at the path is no bytes to lose, so a file gone since the load
	// is written back, and a save-as to a new name is written, as an editor
	// writes them (2026110907535001). A file made where none was is a change.
	let (mut gone, _) = Document::load_file(&f);
	let _ = gone.set_int("a", 4);
	std::fs::remove_file(&f).unwrap();
	assert_eq!(gone.save_file(&f), Ok(()));
	assert_eq!(read(&f), "a: 4  # one\n## SHCL format 3.0\n");
	let renamed = at("renamed.shcl");
	assert_eq!(gone.save_file(&renamed), Ok(()));
	assert_eq!(read(&renamed), "a: 4  # one\n## SHCL format 3.0\n");
	let n = at("new.shcl");
	let (mut fresh, st) = Document::load_file(&n);
	assert_eq!(st, shcl::FileStatus::NotFound);
	let _ = fresh.set_int("a", 1);
	std::fs::write(&n, "b: 2\n").unwrap();
	assert_eq!(fresh.save_file(&n), Err(changed(&n)));
	assert_eq!(read(&n), "b: 2\n");
	std::fs::remove_file(&n).unwrap();
	assert_eq!(fresh.save_file(&n), Ok(()));
	assert_eq!(read(&n), "a: 1\n## SHCL format 3.0\n");

	// A file the document never read is checked too: a save-as over it is
	// refused, and force writes it. The load's file still is.
	let other = at("other.shcl");
	std::fs::write(&other, "z: 0\n").unwrap();
	assert_eq!(gone.save_file(&other), Err(changed(&other)));
	assert_eq!(read(&other), "z: 0\n");
	assert_eq!(gone.save_file_with(&other, &force), Ok(false));
	assert_eq!(gone.save_file(&other), Ok(()));
	std::fs::write(&f, "a: 8\n").unwrap();
	assert_eq!(gone.save_file(&f), Err(changed(&f)));
	assert_eq!(read(&f), "a: 8\n");
	// A parse read no file, so it writes only where nothing is, or over what
	// it wrote itself.
	let mut parsed = Document::parse("a: 5\n");
	assert_eq!(parsed.save_file(&other), Err(changed(&other)));
	assert_eq!(parsed.save_file_with(&other, &force), Ok(false));
	assert_eq!(read(&other), "a: 5\n## SHCL format 3.0\n");
	std::fs::remove_file(&f).unwrap();
	assert_eq!(parsed.save_file(&f), Ok(()));
	assert_eq!(parsed.save_file(&f), Ok(()));
	assert_eq!(read(&f), "a: 5\n## SHCL format 3.0\n");
	let _ = std::fs::remove_dir_all(&dir);
}

/// A create-only save refuses a file that's there, and only one of several
/// saves at once makes it. A new file takes the mode asked for, whatever the
/// umask, and one already there keeps its own (2026102910482343).
#[test]
fn a_create_only_save_refuses_a_file_already_there() {
	let _id = test_id("dekm5");
	use shcl::{SaveError, SaveOptions};
	let dir = std::env::temp_dir().join(format!("shcl-create-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let at = |name: &str| dir.join(name).to_str().unwrap().to_string();
	let read = |p: &str| std::fs::read_to_string(p).unwrap();
	let create = SaveOptions {
		create: true,
		..SaveOptions::default()
	};
	let f = at("f.shcl");
	let mut doc = Document::parse("a: 1\n");
	assert_eq!(doc.save_file_with(&f, &create), Ok(false));
	assert_eq!(read(&f), "a: 1\n## SHCL format 3.0\n");
	let _ = doc.set_int("a", 2);
	let exists = SaveError::Exists { path: f.clone() };
	assert_eq!(doc.save_file_with(&f, &create), Err(exists.clone()));
	assert_eq!(
		exists.to_string(),
		format!(
			"{f}: refusing to save: a file is already there, but create asks for a new one; nothing written"
		)
	);
	// force is the changed check's override, not this one's.
	let forced = SaveOptions {
		force: true,
		..create
	};
	assert_eq!(doc.save_file_with(&f, &forced), Err(exists.clone()));
	assert_eq!(read(&f), "a: 1\n## SHCL format 3.0\n");

	// A load that found nothing, and another program made the file since.
	let n = at("n.shcl");
	let (mut fresh, _) = Document::load_file(&n);
	let _ = fresh.set_int("a", 1);
	std::fs::write(&n, "b: 2\n").unwrap();
	assert_eq!(
		fresh.save_file_with(&n, &create),
		Err(SaveError::Exists { path: n.clone() })
	);
	assert_eq!(read(&n), "b: 2\n");
	// Windows makes a link only with developer mode or the right to, so the
	// link rows skip there without it (2026110408432594).
	#[cfg(unix)]
	let symlink = |to: &str, from: &str| {
		std::os::unix::fs::symlink(to, from).unwrap();
		true
	};
	#[cfg(windows)]
	let symlink = |to: &str, from: &str| std::os::windows::fs::symlink_file(to, from).is_ok();
	let link = at("link.shcl");
	if !symlink(&n, &link) {
		eprintln!("dekm5: link rows skipped (no symlink)");
	} else {
		// A link to a file is the file.
		assert_eq!(
			fresh.save_file_with(&link, &create),
			Err(SaveError::Exists { path: link.clone() })
		);
		// And a link to nowhere is something at the path, so where it points
		// isn't made (2026110312163207).
		let dangling = at("dangling.shcl");
		let nowhere = at("nowhere.shcl");
		assert!(symlink(&nowhere, &dangling));
		assert_eq!(
			fresh.save_file_with(&dangling, &create),
			Err(SaveError::Exists {
				path: dangling.clone()
			})
		);
		assert!(std::fs::symlink_metadata(&nowhere).is_err());
	}

	// Several saves at once: one makes the file and the rest are told it's there.
	let race = at("race.shcl");
	let gate = std::sync::Arc::new(std::sync::Barrier::new(8));
	let saves: Vec<_> = (0..8)
		.map(|i| {
			let (gate, race) = (gate.clone(), race.clone());
			std::thread::spawn(move || {
				let mut d = Document::parse(&format!("n: {i}\n"));
				gate.wait();
				d.save_file_with(&race, &create)
			})
		})
		.collect();
	let saved: Vec<_> = saves.into_iter().map(|t| t.join().unwrap()).collect();
	assert_eq!(saved.iter().filter(|r| r.is_ok()).count(), 1);
	assert!(
		saved
			.iter()
			.all(|r| r.is_ok() || *r == Err(SaveError::Exists { path: race.clone() }))
	);
	assert!(read(&race).starts_with("n: "));

	#[cfg(unix)]
	{
		use std::os::unix::fs::PermissionsExt;
		let mode = |p: &str| std::fs::metadata(p).unwrap().permissions().mode() & 0o7777;
		for (name, want) in [("m1.shcl", 0o600), ("m2.shcl", 0o604), ("m3.shcl", 0o666)] {
			let p = at(name);
			let opts = SaveOptions {
				create: true,
				mode: want,
				..SaveOptions::default()
			};
			assert_eq!(doc.save_file_with(&p, &opts), Ok(false));
			assert_eq!(mode(&p), want, "{name}");
		}
		// Only the permission bits; a plain save takes them too.
		let p = at("m4.shcl");
		let opts = SaveOptions {
			mode: 0o4640,
			..SaveOptions::default()
		};
		assert_eq!(doc.save_file_with(&p, &opts), Ok(false));
		assert_eq!(mode(&p), 0o640);
		// A file already there keeps its own.
		std::fs::set_permissions(&p, std::fs::Permissions::from_mode(0o644)).unwrap();
		let opts = SaveOptions {
			mode: 0o600,
			..SaveOptions::default()
		};
		assert_eq!(doc.save_file_with(&p, &opts), Ok(false));
		assert_eq!(mode(&p), 0o644);
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A document from a newer format reads and edits as usual, and every save
/// of it is refused with nothing written, whatever the options, before any
/// other check. The same reading as H006 decides, and a merge takes a newer
/// layer's (2026102910482344).
#[test]
fn a_newer_format_document_saves_nowhere() {
	let _id = test_id("dekvt");
	use shcl::{SaveError, SaveOptions};
	let dir = std::env::temp_dir().join(format!("shcl-newer-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let at = |name: &str| dir.join(name).to_str().unwrap().to_string();
	let read = |p: &str| std::fs::read_to_string(p).unwrap();
	let newer = "a: 1\n\n##    Format   4\n";
	let f = at("f.shcl");
	std::fs::write(&f, newer).unwrap();
	let (mut doc, _) = Document::load_file(&f);
	assert!(doc.newer_format());
	assert!(doc.diagnostics().iter().any(|d| d.code == "H006"));
	assert_eq!(doc.get_int("a"), Ok(1));
	assert_eq!(doc.set_int("a", 2), shcl::SetStatus::Ok);
	assert_eq!(doc.get_int("a"), Ok(2));
	let too_new = |p: &str| SaveError::TooNew {
		path: p.to_string(),
	};
	assert_eq!(doc.save_file(&f), Err(too_new(&f)));
	assert_eq!(
		too_new(&f).to_string(),
		format!(
			"{f}: refusing to save: the document has lines from a newer format than this reader's; nothing written"
		)
	);
	assert_eq!(doc.save_file_lossy(&f), Err(too_new(&f)));
	assert_eq!(doc.save_file_keep_lines(&f), Err(too_new(&f)));
	// No option overrides it, and it comes before create's check.
	let all = SaveOptions {
		lossy: true,
		keep_lines: true,
		force: true,
		create: true,
		mode: 0o600,
		banner: true,
	};
	assert_eq!(doc.save_file_with(&f, &all), Err(too_new(&f)));
	assert_eq!(read(&f), newer);
	// Anywhere else too, and nothing is made there.
	let other = at("other.shcl");
	assert_eq!(doc.save_file(&other), Err(too_new(&other)));
	assert!(!Path::new(&other).exists());

	// A parse reads the text the same way.
	let mut parsed = Document::parse(newer);
	assert!(parsed.newer_format());
	assert_eq!(parsed.save_file(&other), Err(too_new(&other)));
	// This format, an older one, none, a damaged line, and one in a raw body
	// save as before.
	for text in [
		"a: 1\n##    Format   3\n",
		"a: 1\n##    Format   2\n",
		"a: 1\n",
		"a: 1\n##    Format   4x\n",
		"note:\n\t```\n##    Format   4\n\t```\n",
	] {
		let mut d = Document::parse(text);
		assert!(!d.newer_format(), "{text:?}");
		// A parse never read the file the last pass wrote.
		let _ = std::fs::remove_file(&other);
		assert_eq!(d.save_file(&other), Ok(()), "{text:?}");
	}
	// A merged layer's lines are the document's now.
	let mut base = Document::parse("b: 2\n");
	base.merge(&Document::parse(newer));
	assert!(base.newer_format());
	assert_eq!(base.save_file(&other), Err(too_new(&other)));
	let mut under = Document::parse(newer);
	under.merge(&Document::parse("b: 2\n"));
	assert!(under.newer_format());
	// A newer minor of this major is refused the same way, and upgrade
	// leaves it alone (2026111702033137).
	let _ = std::fs::remove_file(&other);
	for text in [
		"a: 1\n## SHCL format 3.1\n",
		"a: 1\n##    Format   3.1\n",
		"## SHCL format 3.0\na: 1\n## SHCL format 3.1-x9\n",
	] {
		let mut d = Document::parse(text);
		assert!(d.newer_format(), "{text:?}");
		assert_eq!(d.save_file(&other), Err(too_new(&other)), "{text:?}");
		assert!(!Path::new(&other).exists());
		for from_v2 in [false, true] {
			let up = shcl::upgrade(text, from_v2.then_some("2.0"), true);
			assert!(up.current, "{text:?}");
			assert_eq!(up.text, text);
		}
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// The line-keeping text call refuses a document from a newer format, as its
/// save does, so a program that writes the text itself can't write a newer
/// format's lines back by these rules. A current one gives its text
/// (2026111708542868).
#[test]
fn a_newer_format_document_gives_no_text() {
	let _id = test_id("dffvy");
	let too_new = Err(SaveError::TooNew {
		path: String::new(),
	});
	for text in [
		"a: 1\n##    Format   4\n",
		"a: 1\n## SHCL format 3.1\n",
		"a: 1\n## SHCL format 4.0\n",
	] {
		let mut doc =
			Document::parse_keep_lines(text, Strictness::Standard).unwrap_or_else(|e| e.document);
		assert!(doc.newer_format(), "{text:?}");
		assert_eq!(doc.to_text_keep_lines(), too_new, "{text:?}");
		assert_eq!(doc.set_int("a", 2), shcl::SetStatus::Ok);
		assert_eq!(doc.to_text_keep_lines(), too_new, "{text:?}");
		// Without the kept text too, where it would give the canonical form.
		assert_eq!(Document::parse(text).to_text_keep_lines(), too_new);
	}
	assert_eq!(
		SaveError::TooNew {
			path: String::new()
		}
		.to_string(),
		"refusing to save: the document has lines from a newer format than this reader's; nothing written"
	);
	// A merge takes a newer layer's reading, and the text call with it.
	let mut doc = Document::parse_keep_lines("a: 1\n", Strictness::Standard).unwrap();
	doc.merge(&Document::parse("b: 2\n##    Format   4\n"));
	assert_eq!(doc.to_text_keep_lines(), too_new);
	// This format, an older one and none give their text.
	for text in [
		"a: 1\n## SHCL format 3.0\n",
		"a: 1\n##    Format   3\n",
		"a: 1\n##    Format   2\n",
		"a: 1\n",
	] {
		let doc =
			Document::parse_keep_lines(text, Strictness::Standard).unwrap_or_else(|e| e.document);
		assert!(doc.to_text_keep_lines().is_ok(), "{text:?}");
	}
}

/// A save adds the info block only when its options ask, and the document
/// keeps it, so the next save writes it too. Without, the file gets only the
/// stamp. The block's Format line is the stamp, so none goes under it
/// (2026111016205705).
#[test]
fn a_save_can_add_the_info_block() {
	let _id = test_id("dffwt");
	use shcl::{GEN_BANNER, SaveOptions};
	let dir = std::env::temp_dir().join(format!("shcl-savebanner-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	let read = |p: &str| std::fs::read_to_string(p).unwrap();
	let force = SaveOptions {
		force: true,
		..SaveOptions::default()
	};
	let banner = SaveOptions {
		banner: true,
		..force
	};
	let mut want = Document::parse("a: 1\n");
	want.set_banner(true);
	let want = want.to_canonical();
	assert!(
		want.starts_with("a: 1\n") && want.ends_with(GEN_BANNER),
		"{want:?}"
	);
	assert!(!want.contains(STAMP_HEAD), "{want:?}");

	// Off, the file gets the stamp and no block.
	let mut doc = Document::parse("a: 1\n");
	assert_eq!(doc.save_file_with(&f, &force), Ok(false));
	assert_eq!(read(&f), with_stamp("a: 1\n"));
	// On, it ends with the block, and the document keeps it.
	assert_eq!(doc.save_file_with(&f, &banner), Ok(false));
	assert_eq!(read(&f), want);
	assert_eq!(doc.save_file_with(&f, &force), Ok(false));
	assert_eq!(read(&f), want);
	// Asked again, the block already there stays the one block.
	assert_eq!(doc.save_file_with(&f, &banner), Ok(false));
	assert_eq!(read(&f), want);

	// Keeping lines, the file's own lines stay as they were.
	let own = "# note\na:   1\n";
	std::fs::write(&f, own).unwrap();
	let (mut doc, _) = Document::load_file_keep_lines(&f, Strictness::Standard).unwrap();
	let keep = SaveOptions {
		keep_lines: true,
		banner: true,
		..SaveOptions::default()
	};
	assert_eq!(doc.save_file_with(&f, &keep), Ok(true));
	let got = read(&f);
	assert!(got.starts_with(own) && got.ends_with(GEN_BANNER), "{got:?}");
	assert!(!got.contains(STAMP_HEAD), "{got:?}");
	let (again, _) = Document::load_file_keep_lines(&f, Strictness::Standard).unwrap();
	assert_eq!(again.to_canonical(), doc.to_canonical());

	// A newer format's document is refused first, and gets no block.
	let newer = Document::parse("a: 1\n##    Format   4\n");
	let mut doc = newer.clone();
	assert_eq!(
		doc.save_file_with(&f, &banner),
		Err(SaveError::TooNew { path: f.clone() })
	);
	assert_eq!(doc.to_canonical(), newer.to_canonical());
	let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn a_load_that_migrates_saves_through_the_guards() {
	let _id = test_id("dfe4q");
	use shcl::{FileStatus, LoadOptions, SaveError};
	let dir = std::env::temp_dir().join(format!("shcl-loadmig-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	let read = |p: &str| std::fs::read_to_string(p).unwrap();
	let old = "p: a,b\n# kept\nq: 1\n";
	let opts = LoadOptions {
		keep_lines: true,
		migrate: true,
		from: Some("2.0"),
	};
	let migrated = migrate_unstamped(old, Some("2.0")).text;
	assert_ne!(migrated, old);

	// The document is the migrated text's, and the load writes nothing.
	std::fs::write(&f, old).unwrap();
	let (mut doc, st) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
	assert_eq!(st, FileStatus::Clean);
	assert_eq!(doc.to_text_keep_lines(), Ok((with_stamp(&migrated), true)));
	assert_eq!(read(&f), old);
	// A save over the file it read is no change, and keeps its lines.
	assert_eq!(doc.set_int("q", 2), shcl::SetStatus::Ok);
	assert_eq!(doc.save_file_keep_lines(&f), Ok(true));
	assert_eq!(read(&f), with_stamp(&migrated).replace("q: 1", "q: 2"));

	// Another program's edit since the load is refused.
	std::fs::write(&f, old).unwrap();
	let (mut doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
	std::fs::write(&f, "p: x\n").unwrap();
	assert_eq!(
		doc.save_file_keep_lines(&f),
		Err(SaveError::Changed { path: f.clone() })
	);
	assert_eq!(read(&f), "p: x\n");

	// A newer format's file is parsed as it is, and refuses every save.
	let newer = "a: 1\n\n##    Format   4\n";
	std::fs::write(&f, newer).unwrap();
	let (mut doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
	assert!(doc.newer_format());
	assert_eq!(
		doc.save_file_keep_lines(&f),
		Err(SaveError::TooNew { path: f.clone() })
	);
	assert_eq!(read(&f), newer);

	// What migrate counts lost is lost to a canonical save.
	let lossy = "k: [x, y]\n";
	let m = migrate_unstamped(lossy, Some("2.0"));
	assert!(m.lost > 0);
	std::fs::write(&f, lossy).unwrap();
	let canon = LoadOptions {
		keep_lines: false,
		..opts
	};
	let (mut doc, _) = Document::load_file_opts(&f, Strictness::Standard, &canon).unwrap();
	assert_eq!(doc.lost_count(), m.lost);
	assert_eq!(
		doc.save_file(&f),
		Err(SaveError::Refused {
			path: f.clone(),
			lost: m.lost,
		})
	);
	assert_eq!(read(&f), lossy);

	// Without migrate it is load_file, and with it a missing file is too.
	std::fs::write(&f, old).unwrap();
	let (plain, st) =
		Document::load_file_opts(&f, Strictness::Standard, &LoadOptions::default()).unwrap();
	let (want, wst) = Document::load_file(&f);
	assert_eq!((plain.to_canonical(), st), (want.to_canonical(), wst));
	let gone = dir.join("gone.shcl").to_str().unwrap().to_string();
	let (_, st) = Document::load_file_opts(&gone, Strictness::Standard, &opts).unwrap();
	assert_eq!(st, FileStatus::NotFound);
	let _ = std::fs::remove_dir_all(&dir);
}

/// A load that migrates converts from the format `find_format` gives the
/// file's text and mtime, with the mtime pinned on the file. One whose
/// format reads like this one's but for refused lines comes back as typed,
/// and an older one goes through the 2.x rewrite (2026111908443663). Same
/// rows in every runner.
#[test]
fn a_load_converts_from_the_format_its_mtime_gives() {
	let _id = test_id("dfgyc");
	use shcl::LoadOptions;
	use std::time::{Duration, UNIX_EPOCH};
	let dir = std::env::temp_dir().join(format!("shcl-loadconv-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	let aug6 = 1785974400; // 2026-08-06, to 1.1
	let oct10 = 1791590400; // 2026-10-10, to 3.0-a37
	let oct20 = 1792454400; // 2026-10-20, to 3.0-9ef
	let oct30 = 1793318400; // 2026-10-30, to 3.0-a65
	let nov10 = 1794268800; // 2026-11-10, every format
	let y2020 = 1577836800; // before any format, so ignored
	let quote = "a: \"q\n";
	let brackets = "a: [1, 2]\n";
	// The text, the mtime, from_v2, and whether it goes through migrate.
	let cases: [(&str, u64, bool, bool); 8] = [
		(quote, nov10, false, false),
		(quote, oct30, false, false),
		(quote, oct20, false, false),
		(quote, y2020, false, false),
		(quote, aug6, false, true),
		(quote, nov10, true, true),
		(brackets, nov10, false, false),
		(brackets, oct10, false, true),
	];
	for (text, mtime, from_v2, migrated) in cases {
		std::fs::write(&f, text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime))
			.unwrap();
		drop(file);
		let opts = LoadOptions {
			keep_lines: true,
			migrate: true,
			from: from_v2.then_some("2.0"),
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		let (want, lost) = if migrated {
			let m = migrate_unstamped(text, v2_from(from_v2));
			(m.text, m.lost)
		} else {
			(text.to_string(), 0)
		};
		let got = (doc.to_text_keep_lines().map(|t| t.0), doc.lost_count());
		assert_eq!(
			got,
			(Ok(with_stamp(&want)), lost),
			"{text:?} at {mtime}, from_v2 {from_v2}"
		);
		assert_eq!(std::fs::read_to_string(&f).unwrap(), text);
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A file from a pin of 3.0-1f8 to 3.0-a37 is rewritten into the format 3
/// value syntax on load. A backslash outside double quotes was text and
/// stays, an escape in double quotes becomes its `◉` name, and a line the pin
/// refused stays as typed. Which escapes it read and refused goes by the
/// pin: `\u` from 3.0-b10, and a Windows path from 3.0-f8e
/// (2026111912004261). `upgrade_dated` makes over the same text. Same rows
/// in every runner.
#[test]
fn a_load_converts_from_a_pinned_dev_format() {
	let _id = test_id("dfh4s");
	use shcl::LoadOptions;
	use std::time::{Duration, UNIX_EPOCH};
	let dir = std::env::temp_dir().join(format!("shcl-pinconv-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	let sep26 = 1790380800; // 2026-09-26, to 3.0-30d
	let oct1 = 1790812800; // 2026-10-01, to 3.0-b10
	let oct10 = 1791590400; // 2026-10-10, to 3.0-a37
	let text = concat!(
		"a: \"x\\ty\"\n",
		"b: 'C:\\new'\n",
		"c: C:\\temp\n",
		"d: 1, 2\n",
		"e: \"\\u00e9\"\n",
		"f:\n",
		"\t* one\n",
		"\t* \"t\\\"wo\"\n",
		"s: p\n",
		"s[\"p\"].h: 1\n",
		"\"q\\\"r\": 5\n",
		"p: \"C:\\temp\"\n",
		"u: \"\\q\"\n",
		"o: \"open\n",
	);
	let common = concat!(
		"a: \"x\u{25c9}TAB\u{25c9}y\"\n",
		"b: 'C:\\new'\n",
		"c: C:\\temp\n",
		"d: [1, 2]\n",
	);
	let tail = concat!(
		"f:\n",
		"\t- one\n",
		"\t- 't\"wo'\n",
		"s: p\n",
		"s(\"p\").h: 1\n",
		"'q\"r': 5\n",
	);
	// 3.0-30d read `\u` and `\q` as text. 3.0-b10 read `\u00e9` as a
	// character and refused `\q`, and 3.0-a37 refused the path too.
	let cases = [
		(
			sep26,
			"e: \"\\u00e9\"\n",
			"p: \"C:\u{25c9}TAB\u{25c9}emp\"\nu: \"\\q\"\n",
		),
		(
			oct1,
			"e: \"\u{e9}\"\n",
			"p: \"C:\u{25c9}TAB\u{25c9}emp\"\nu: \"\\q\"\n",
		),
		(oct10, "e: \"\u{e9}\"\n", "p: \"C:\\temp\"\nu: \"\\q\"\n"),
	];
	for (mtime, e, end) in cases {
		std::fs::write(&f, text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime))
			.unwrap();
		drop(file);
		let opts = LoadOptions {
			keep_lines: true,
			migrate: true,
			from: None,
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		let want = format!("{common}{e}{tail}{end}o: \"open\n");
		assert_eq!(
			(doc.to_text_keep_lines().map(|t| t.0), doc.lost_count()),
			(Ok(with_stamp(&want)), 0),
			"at {mtime}"
		);
		let up = upgrade_dated(text, Some(mtime as i64), None, false);
		assert!(!up.current, "at {mtime}");
		assert_eq!(up.text, with_stamp(&want), "at {mtime}");
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A file from 1.0, 1.1 or 2.0 goes through the 2.x rewrite on load, with
/// each format's own reads where they differ. 1.x keyed a quoted name by its
/// text as typed and 2.0 resolved it, 1.x matched a quoted selector against
/// an array's display form too, and 1.0 matched a selector's backslash pair
/// as typed. A line the step can't be sure of stays as typed and counts as
/// lost (2026111917071578). Same rows in every runner.
#[test]
fn a_load_converts_from_a_1x_or_2x_format() {
	let _id = test_id("dfhe6");
	use shcl::LoadOptions;
	use std::time::{Duration, UNIX_EPOCH};
	let dir = std::env::temp_dir().join(format!("shcl-v1conv-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	let jul20 = 1784505600; // 2026-07-20, to 1.0
	let aug6 = 1785974400; // 2026-08-06, to 1.1
	let sep1 = 1788220800; // 2026-09-01, to 2.0
	let text = concat!(
		"\"a\\\"b\": 1\n",
		"'a\"b': 2\n",
		"\"c\\td\": 3\n",
		"s: q\n",
		"s[\"q\\\"r\"].h: 1\n",
		"x: a, b\n",
		"x[\"a, b\"].h: 1\n",
	);
	let mid = "\"c\\td\": 3\ns: q\n";
	let cases = [
		(
			jul20,
			"'a\\\"b': 1\n'a\"b': 2\n",
			"s[\"q\\\"r\"].h: 1\nx: [a, b]\nx[\"a, b\"].h: 1\n",
			2,
		),
		(
			aug6,
			"'a\\\"b': 1\n'a\"b': 2\n",
			"s('q\"r').h: 1\nx: [a, b]\nx[\"a, b\"].h: 1\n",
			1,
		),
		// 2.0 read `"c\td"` with a tab, which reads clean as text now, so the
		// file could be a 3.0 one, and it stays, counted lost, and the save refuses (2026120219214186).
		(
			sep1,
			"'a\"b': 1\n'a\"b': 2\n",
			"s('q\"r').h: 1\nx: [a, b]\nx(\"a, b\").h: 1\n",
			1,
		),
	];
	for (mtime, head, tail, lost) in cases {
		std::fs::write(&f, text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime))
			.unwrap();
		drop(file);
		let opts = LoadOptions {
			keep_lines: true,
			migrate: true,
			from: None,
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		let want = format!("{head}{mid}{tail}");
		let saved = if mtime == sep1 {
			Err(shcl::SaveError::OldFormat {
				path: String::new(),
				line: 3,
			})
		} else {
			Ok(with_stamp(&want))
		};
		assert_eq!(
			(doc.to_text_keep_lines().map(|t| t.0), doc.lost_count()),
			(saved, lost),
			"at {mtime}"
		);
		// upgrade writes nothing over the name that reads 2 ways.
		let up = upgrade_dated(text, Some(mtime as i64), None, false);
		let made = if mtime == sep1 {
			(text.to_string(), 0, 1)
		} else {
			(with_stamp(&want), lost, 0)
		};
		assert_eq!((up.text, up.lost, up.ambiguous), made, "upgrade at {mtime}");
		if mtime != sep1 {
			continue;
		}
		// from_v2 takes it as 2.0 too, and says it isn't a 3.0 one.
		let up = upgrade_dated(text, None, Some("2.0"), false);
		assert_eq!(
			(up.text, up.lost),
			(
				with_stamp(&want.replace("\"c\\td\"", "\"c\u{25c9}TAB\u{25c9}d\"")),
				0
			),
			"from_v2"
		);
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// 1.0 to 2.0 took the indent shared by a raw body's lines off each line,
/// where now only the closing fence's comes off. 1.x blanked a line of
/// blanks, and 2.0 took off what such a line shares with that indent. They
/// closed a block on a fence run with any White_Space at its edges, and a
/// quote in a piece that never closes kept the rest of the line in the piece.
/// The step out of each writes the text it read (2026112008173348,
/// 2026112008173388). Same rows in every runner.
#[test]
fn upgrade_from_1x_or_2x_keeps_a_raw_body_and_an_open_quote_as_read() {
	let _id = test_id("dfjbg");
	let text = "r:\n\t```\n\t  line1\n\t   \n\n\t \n\t  line2\n\t```\nu: ~~~\n\t  x\n\t~~~\u{2028}\no: don't, stop\n";
	let tail = "\tline2\n\t```\nu: ~~~\n\tx\n\t~~~\no: \"don't, stop\"\n";
	for (from, blanks) in [("1.0", "\n\n\n"), ("1.1", "\n\n\n"), ("2.0", "\t \n\n\n")] {
		let up = shcl::upgrade(text, Some(from), false);
		let want = format!("r:\n\t```\n\tline1\n{blanks}{tail}");
		assert_eq!(
			(up.text, up.lost, up.ambiguous),
			(with_stamp(&want), 0, 0),
			"from {from}"
		);
	}
	// migrate's own read keeps a body as typed, as the 2.x builds after 2.0
	// read it.
	let m = shcl::migrate(text, None);
	assert!(
		m.text
			.starts_with("r:\n\t```\n\t  line1\n\t   \n\n\t \n\t  line2\n"),
		"{}",
		m.text
	);
}

/// A line an old format refused, kept as typed, where these rules open a raw
/// block on it and that format didn't, turns the fields after it into a body.
/// The upgrade writes nothing and names the line, with `from` and without,
/// clean now or not, and a load with `migrate` counts the lines as lost
/// (2026112913584407). A head every format read takes its block both ways.
/// Same rows in every runner.
#[test]
#[cfg_attr(miri, ignore)]
fn upgrade_refuses_a_refused_line_that_opens_a_block_now() {
	let _id = test_id("dfzkw");
	use shcl::LoadOptions;
	use std::time::{Duration, UNIX_EPOCH};
	let b10 = 1790856000; // 2026-10-01 12:00, 3.0-b10
	let body = "c: 1\nd: 2\n```\ne: 3\n";
	// text, mtime, from, the lines named, and whether the load loses any.
	let rows = [
		(format!("a b: ```\n{body}"), Some(b10), None, vec![1], true),
		(
			"'C:\\': ```\nc: 1\nd: 2\n".to_string(),
			None,
			Some("2.0"),
			vec![1],
			true,
		),
		(
			format!("s(p).h: ```\n{body}"),
			Some(b10),
			None,
			vec![1],
			true,
		),
		(
			format!("s(p).h: ```\n{body}"),
			None,
			Some("2.0"),
			vec![1],
			true,
		),
		(
			"x: 1\nit's: ~~~\nc: 1\n~~~\n".to_string(),
			None,
			Some("3.0-b10"),
			vec![2],
			true,
		),
		(format!("a: ```\n{body}"), Some(b10), None, vec![], false),
		(format!("a: ```\n{body}"), None, Some("2.0"), vec![], false),
	];
	let dir = std::env::temp_dir().join(format!("shcl-splitblock-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	for (text, mtime, from, lines, lost) in rows {
		let up = upgrade_dated(&text, mtime, from, false);
		assert_eq!(
			(up.errors_left.clone(), up.current && !lines.is_empty()),
			(lines.clone(), false),
			"{text:?} at {mtime:?} from {from:?}: {}",
			up.text
		);
		if !lines.is_empty() {
			assert_eq!(up.text, text);
		}
		std::fs::write(&f, &text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		let at = mtime.unwrap_or(1794268800); // 2026-11-10 when none
		file.set_modified(UNIX_EPOCH + Duration::from_secs(at as u64))
			.unwrap();
		drop(file);
		let opts = LoadOptions {
			keep_lines: false,
			migrate: true,
			from,
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		assert_eq!(doc.lost_count() > 0, lost, "load of {text:?} from {from:?}");
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// 3.0-a37 let a line that doesn't tokenize take a fence after its colon,
/// and the pins before it didn't, so a file found to be 3.0-a37 by its mtime
/// alone, which may be an older pin's, is refused where the 2 read a block
/// apart. Named 3.0-a37 by its stamp or `from`, it reads by 3.0-a37's rules,
/// where a `- ` line was a field line. A clean 1.0 to 2.0 file found by its
/// mtime is refused too where these rules open a block 2.x didn't
/// (2026112919211598, 2026112919212852). Same rows in every runner.
#[test]
#[cfg_attr(miri, ignore)]
fn upgrade_refuses_a_block_an_a37_or_2x_file_reads_apart() {
	let _id = test_id("dfzmx");
	use shcl::LoadOptions;
	use std::time::{Duration, UNIX_EPOCH};
	let a37 = 1791201600; // 2026-10-05 12:00
	let f8e = 1790942400; // 2026-10-02 12:00, before 3.0-a37 counts
	let v20 = 1788264000; // 2026-09-01 12:00
	let item = "x:\n\t- k: ```\n\tc: 1\n\td: 2\n";
	let field = "a b: ```\nc: 1\nd: 2\n```\ne: 3\n";
	let stamp = "##    Format   3.0-a37\n";
	// text, mtime, from, the lines named, and whether the load loses any.
	let rows = [
		(item.to_string(), a37, None, vec![2], true),
		(format!("{stamp}{item}"), a37, None, vec![3], true),
		(item.to_string(), a37, Some("3.0-a37"), vec![2], true),
		(item.to_string(), f8e, None, vec![], false),
		(field.to_string(), a37, None, vec![1], true),
		// A pin's stamp is ignored since 2026120908123388, so only `from` names 3.0-a37 alone.
		// (format!("{stamp}{field}"), a37, None, vec![], false),
		(field.to_string(), a37, Some("3.0-a37"), vec![1], false),
		(field.to_string(), a37, Some("3"), vec![1], true),
		(field.to_string(), f8e, None, vec![1], true),
		(
			"s(p).h: ```\nc: 1\nd: 2\n```\ne: 3\n".to_string(),
			v20,
			None,
			vec![1],
			true,
		),
		(
			"x: 1\n\"C:\\\": ~~~\nc: 1\n~~~\n".to_string(),
			v20,
			None,
			vec![2],
			true,
		),
		(
			"a: ```\nc: 1\n```\ne: 3\n".to_string(),
			v20,
			None,
			vec![],
			false,
		),
	];
	let dir = std::env::temp_dir().join(format!("shcl-a37block-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	for (text, mtime, from, lines, lost) in rows {
		let up = upgrade_dated(&text, Some(mtime), from, false);
		assert_eq!(
			up.errors_left, lines,
			"{text:?} at {mtime} from {from:?}: {}",
			up.text
		);
		if !lines.is_empty() {
			assert!(!up.current, "{text:?} at {mtime} from {from:?}");
			assert_eq!(up.text, text);
		}
		std::fs::write(&f, &text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime as u64))
			.unwrap();
		drop(file);
		let opts = LoadOptions {
			keep_lines: false,
			migrate: true,
			from,
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		assert_eq!(
			doc.lost_count() > 0,
			lost,
			"load of {text:?} at {mtime} from {from:?}"
		);
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A 1.0 to 2.0 file found by its mtime, with no `from` or Format line, where a scalar has a `*` list of it under the same parent, was one instance then and is 2 once the `*` line is a `- ` item. The upgrade writes nothing and names the scalar's line, and a load with `migrate` counts it lost. With `from` or a Format line the scalar is folded into `[x]` as before. A `- ` line those formats refused is no list of it (2026112914012958). Same rows in every runner.
#[test]
#[cfg_attr(miri, ignore)]
fn upgrade_refuses_a_2x_scalar_beside_a_star_list_of_it() {
	let _id = test_id("dfzp1");
	use shcl::LoadOptions;
	use std::time::{Duration, UNIX_EPOCH};
	let v10 = 1784548800; // 2026-07-20 12:00
	let v11 = 1786363200; // 2026-08-10 12:00
	let v20 = 1788264000; // 2026-09-01 12:00
	let pair = "k: v\nk:\n\t* v\n";
	// text, mtime, from, the lines named, whether the load loses any, and a line the upgrade's text has.
	let rows = [
		(pair.to_string(), v20, None, vec![1], true, ""),
		(pair.to_string(), v11, None, vec![1], true, ""),
		(pair.to_string(), v10, None, vec![1], true, ""),
		(
			"k:\n\t* v\nk: v\n".to_string(),
			v20,
			None,
			vec![3],
			true,
			"",
		),
		(
			"p:\n\tk: v\n\tk:\n\t\t* v\n".to_string(),
			v20,
			None,
			vec![2],
			true,
			"",
		),
		(
			"a: 1\na:\n\t* 1\nb: 2\nb:\n\t* 2\n".to_string(),
			v20,
			None,
			vec![1, 4],
			true,
			"",
		),
		(pair.to_string(), v20, Some("2.0"), vec![], false, "k: [v]"),
		// A 2.0 stamp is ignored since 2026120908123388, so only `from` names 2.0.
		// (
		// 	format!("##    Format   2.0\n{pair}"),
		// 	v20,
		// 	None,
		// 	vec![],
		// 	false,
		// 	"k: [v]",
		// ),
		(
			"k: v\nk:\n\t* w\n".to_string(),
			v20,
			None,
			vec![],
			false,
			"\t- w",
		),
		(
			"k: v\nk:\n\t- v\n".to_string(),
			v20,
			None,
			vec![],
			false,
			"",
		),
	];
	let dir = std::env::temp_dir().join(format!("shcl-2xfold-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	for (text, mtime, from, lines, lost, has) in rows {
		let up = upgrade_dated(&text, Some(mtime), from, false);
		assert_eq!(
			up.errors_left, lines,
			"{text:?} at {mtime} from {from:?}: {}",
			up.text
		);
		if !lines.is_empty() {
			assert!(!up.current, "{text:?} at {mtime} from {from:?}");
			assert_eq!(up.text, text);
		}
		assert!(
			up.text.lines().any(|l| has.is_empty() || l == has),
			"{text:?} at {mtime} from {from:?}: {}",
			up.text
		);
		std::fs::write(&f, &text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime as u64))
			.unwrap();
		drop(file);
		let opts = LoadOptions {
			keep_lines: false,
			migrate: true,
			from,
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		assert_eq!(
			doc.lost_count() > 0,
			lost,
			"load of {text:?} at {mtime} from {from:?}"
		);
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// Every format before 3.0-9ef refused a `- ` line and read a `*` item, and read the fields beside either under one parent. Now those fields are E001 and bind nothing, so in a file found to be that old the upgrade writes nothing and names each such field line, as with `from`, and a load with `migrate` counts them lost. A field above the item keeps its value. A `- ` item dated from 3.0-a65 on is left, but 3.0-9ef kept the fields beside it with an E001, so one dated then is named too (2026120118015517), and a `*` one, which those formats refuse, is read by an older format whatever the mtime (2026113008502166). Same rows in every runner.
#[test]
#[cfg_attr(miri, ignore)]
fn upgrade_refuses_fields_beside_an_item_an_old_format_read() {
	let _id = test_id("dg0p9");
	use shcl::LoadOptions;
	use std::time::{Duration, UNIX_EPOCH};
	let v10 = 1784548800; // 2026-07-20 12:00
	let v20 = 1788264000; // 2026-09-01 12:00
	let f1f8 = 1790251200; // 2026-09-24 12:00
	let b10 = 1790942400; // 2026-10-02 12:00
	let a37 = 1791201600; // 2026-10-05 12:00
	let e9ef = 1792497600; // 2026-10-20 12:00
	let a65 = 1793534400; // 2026-11-01 12:00
	let dash = "x:\n\t- a\n\tc: 1\n\td: 2\n";
	let star = "x:\n\t* a\n\tc: 1\n\td: 2\n";
	// text, mtime, from, the lines named, and whether the load loses any.
	let rows = [
		(dash, v20, None, vec![3, 4], true),
		(star, v20, None, vec![3, 4], true),
		(dash, v10, None, vec![3, 4], true),
		(star, v10, None, vec![3, 4], true),
		(dash, f1f8, None, vec![3, 4], true),
		(star, b10, None, vec![3, 4], true),
		(dash, a37, None, vec![3, 4], true),
		(star, a37, None, vec![3, 4], true),
		(star, v20, Some("2.0"), vec![3, 4], true),
		(
			"p:\n\tx:\n\t\t* a\n\t\t# n\n\n\t\tc: 1\n",
			v20,
			None,
			vec![6],
			true,
		),
		("x:\n\tc: 1\n\td: 2\n\t* a\n", v20, None, vec![], false),
		("x:\n\t* a\ny: 1\n", v20, None, vec![], false),
		(dash, e9ef, None, vec![3, 4], true),
		(dash, a65, None, vec![], false),
		(star, e9ef, None, vec![3, 4], true),
	];
	let dir = std::env::temp_dir().join(format!("shcl-beside-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	for (text, mtime, from, lines, lost) in rows {
		let up = upgrade_dated(text, Some(mtime), from, false);
		assert_eq!(
			up.errors_left, lines,
			"{text:?} at {mtime} from {from:?}: {}",
			up.text
		);
		if !lines.is_empty() {
			assert!(!up.current, "{text:?} at {mtime} from {from:?}");
			assert_eq!(up.text, text);
		}
		std::fs::write(&f, text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime as u64))
			.unwrap();
		drop(file);
		let opts = LoadOptions {
			keep_lines: false,
			migrate: true,
			from,
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		assert_eq!(
			doc.lost_count() > 0,
			lost,
			"load of {text:?} at {mtime} from {from:?}"
		);
	}
	let _ = std::fs::remove_dir_all(&dir);
	// With no format found the file may be 3.0, so only the fields the `*` rewrite takes count.
	assert_eq!(shcl::migrate(star, None).lost, 2);
	assert_eq!(shcl::migrate(dash, None).lost, 0);
	assert_eq!(shcl::migrate(star, Some("2.0")).lost, 2);
}

/// A load with `migrate` gives `E031` on each line holding a piece that reads one way under the file's format and another under these rules, which it keeps as typed, and counts it lost, and the save refuses with `OldFormat` naming the first, whatever the options, until `upgrade` with `from` settles it. A clean 1.x or 2.0 file without `from` reads by these rules, as the upgrade leaves it (2026120219214186). Same rows in every runner: text, mtime, `from`, and the lines given `E031`.
#[test]
#[cfg_attr(miri, ignore)]
fn a_migrate_load_names_a_value_that_reads_2_ways_and_its_save_refuses() {
	let _id = test_id("dg4kn");
	use shcl::{LoadOptions, SaveError, SaveOptions, Severity, upgrade_file};
	use std::time::{Duration, UNIX_EPOCH};
	let v11 = 1786363200; // 2026-08-10 12:00
	let v20 = 1788264000; // 2026-09-01 12:00
	let rows: [(&str, i64, Option<&str>, &[usize]); 7] = [
		("p: a,b\nk:\n\t* x\n", v11, None, &[1]),
		("p: a,b\nk:\n\t* x\n", v20, None, &[1]),
		("k:\n\t* x\np: a,b\nq: c,d\n", v20, None, &[3, 4]),
		("a: `x`\nk:\n\t* x\n", v20, None, &[1]),
		("q: 1\np: sma(close, 10)\n", v20, Some("2.0"), &[2]),
		("p: a,b\nq: 1\n", v20, None, &[]),
		("p: a,b\nk:\n\t* x\n", v20, Some("2.0"), &[]),
	];
	let dir = std::env::temp_dir().join(format!("shcl-twoways-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	let put = |text: &str, mtime: i64| {
		std::fs::write(&f, text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime as u64))
			.unwrap();
	};
	for (text, mtime, from, lines) in rows {
		let at = format!("{text:?} at {mtime}, from {from:?}");
		for keep_lines in [false, true] {
			put(text, mtime);
			let opts = LoadOptions {
				keep_lines,
				migrate: true,
				from,
			};
			let (mut doc, st) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
			let named: Vec<usize> = doc
				.diagnostics()
				.iter()
				.filter(|d| d.code == "E031")
				.inspect(|d| assert_eq!(d.severity, Severity::Error, "{at}"))
				.map(|d| d.line)
				.collect();
			assert_eq!(named, lines, "{at}");
			if lines.is_empty() {
				assert!(
					doc.save_file_with(
						&f,
						&SaveOptions {
							keep_lines,
							force: true,
							lossy: true,
							..SaveOptions::default()
						}
					)
					.is_ok(),
					"{at}"
				);
				continue;
			}
			assert_eq!(st, shcl::FileStatus::HadErrors, "{at}");
			assert!(doc.lost_count() >= lines.len(), "{at}");
			let refused = Err(SaveError::OldFormat {
				path: f.clone(),
				line: lines[0],
			});
			for how in [
				SaveOptions::default(),
				SaveOptions {
					keep_lines: true,
					..SaveOptions::default()
				},
				SaveOptions {
					lossy: true,
					force: true,
					..SaveOptions::default()
				},
			] {
				assert_eq!(
					doc.save_file_with(&f, &how).map(|_| ()),
					refused,
					"{at}, {how:?}"
				);
			}
			assert_eq!(
				doc.to_text_keep_lines(),
				Err(SaveError::OldFormat {
					path: String::new(),
					line: lines[0]
				}),
				"{at}"
			);
			assert_eq!(std::fs::read_to_string(&f).unwrap(), text, "{at}");
			// A Strict load fails on it, as on any error.
			assert!(
				Document::load_file_opts(&f, Strictness::Strict, &opts).is_err(),
				"{at}"
			);
		}
	}
	// The upgrade the refusal names settles it, and the load reads the 1.1 array.
	put("p: a,b\nk:\n\t* x\n", v11);
	assert!(upgrade_file(&f, Some("1.1"), false).is_ok());
	let opts = LoadOptions {
		keep_lines: false,
		migrate: true,
		from: None,
	};
	let (mut doc, st) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
	assert_eq!(st, shcl::FileStatus::Clean);
	assert_eq!(doc.read_string_array("p").value, vec!["a", "b"]);
	assert!(doc.save_file(&f).is_ok());
	let _ = std::fs::remove_dir_all(&dir);
}

/// A load with `migrate` and a `from` before this major, of a file whose stamp names this major and that loads with an error, reads it as it is, where the upgrade with the same `from` takes it as that format. So each line that upgrade rewrites gets `E031` and counts lost, and the save refuses with `OldFormat` naming the first, whatever the options. A clean file, which the upgrade leaves, gets none (2026120116172612). Same rows in every runner: text, `from`, and the lines given `E031`.
#[test]
#[cfg_attr(miri, ignore)]
fn a_migrate_load_from_older_of_a_major_3_stamp_names_the_lines_and_its_save_refuses() {
	let _id = test_id("dg5c0");
	use shcl::{LoadOptions, SaveError, SaveOptions, Severity, upgrade_file};
	let rows: [(&str, &str, &[usize]); 6] = [
		// A pin's or 2.0's stamp is ignored since 2026120908123388, so the rows holding one are out.
		("p: a, b\n## SHCL format 3.0\n", "2.0", &[1]),
		("p: a, b\n##    Format   3\n", "2.0", &[1]),
		// ("p: a, b\n## SHCL format 3.0-a37\n", "1.1", &[1]),
		// (
		// 	"## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n",
		// 	"2.0",
		// 	&[2, 3],
		// ),
		("## SHCL format 3.0\np: a,b\nk[x].n: 1\n", "2.0", &[2, 3]),
		// (
		// 	"## SHCL format 3.0-a37\np: a,b\nk[x].n: 1\n",
		// 	"2.0",
		// 	&[2, 3],
		// ),
		("##    Format   3\np: a,b\nk[x].n: 1\n", "1.1", &[2, 3]),
		// (
		// 	"## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n",
		// 	"1.1",
		// 	&[2, 3],
		// ),
		("## SHCL format 3.0\np: a,b\nq: 1\n", "2.0", &[]),
		// ("## SHCL format 3.0-9ef\np: a,b\n", "1.1", &[]),
		// ("## SHCL format 2.0\np: a,b\nk[x].n: 1\n", "1.1", &[]),
		("p: a, b\n## SHCL format 3.0\n", "3.0", &[]),
	];
	let dir = std::env::temp_dir().join(format!("shcl-stamp3from-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("m.shcl").to_str().unwrap().to_string();
	for (text, from, lines) in rows {
		let at = format!("{text:?} from {from}");
		for keep_lines in [false, true] {
			std::fs::write(&f, text).unwrap();
			let opts = LoadOptions {
				keep_lines,
				migrate: true,
				from: Some(from),
			};
			let (mut doc, st) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
			let named: Vec<usize> = doc
				.diagnostics()
				.iter()
				.filter(|d| d.code == "E031")
				.inspect(|d| assert_eq!(d.severity, Severity::Error, "{at}"))
				.map(|d| d.line)
				.collect();
			assert_eq!(named, lines, "{at}");
			if lines.is_empty() {
				let how = SaveOptions {
					keep_lines,
					force: true,
					lossy: true,
					..SaveOptions::default()
				};
				assert!(doc.save_file_with(&f, &how).is_ok(), "{at}");
				continue;
			}
			assert_eq!(st, shcl::FileStatus::HadErrors, "{at}");
			assert!(doc.lost_count() >= lines.len(), "{at}");
			let refused = Err(SaveError::OldFormat {
				path: f.clone(),
				line: lines[0],
			});
			for how in [
				SaveOptions::default(),
				SaveOptions {
					keep_lines: true,
					..SaveOptions::default()
				},
				SaveOptions {
					lossy: true,
					force: true,
					..SaveOptions::default()
				},
			] {
				assert_eq!(
					doc.save_file_with(&f, &how).map(|_| ()),
					refused,
					"{at}, {how:?}"
				);
			}
			assert_eq!(
				doc.to_text_keep_lines(),
				Err(SaveError::OldFormat {
					path: String::new(),
					line: lines[0]
				}),
				"{at}"
			);
			assert_eq!(std::fs::read_to_string(&f).unwrap(), text, "{at}");
			assert!(
				Document::load_file_opts(&f, Strictness::Strict, &opts).is_err(),
				"{at}"
			);
		}
	}
	// The upgrade the refusal names settles it, and the load reads the list the upgrade wrote.
	std::fs::write(&f, "## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n").unwrap();
	assert!(upgrade_file(&f, Some("2.0"), false).is_ok());
	let opts = LoadOptions {
		keep_lines: false,
		migrate: true,
		from: Some("2.0"),
	};
	let (mut doc, st) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
	assert_eq!(st, shcl::FileStatus::Clean);
	assert_eq!(doc.read_string_array("p").value, vec!["a", "b"]);
	assert!(doc.save_file(&f).is_ok());
	let _ = std::fs::remove_dir_all(&dir);
}

/// A raw body line that starts like a Format line or stamp is a value no save rewrites, so where the conversion changes it, `unconverted_line` names it and the save refuses, as for any other line. After a load with `migrate` and a `from` before this major, of a file stamped this major, it gets `E031` and the save refuses. Only the line `read_format_version` finds is skipped as the stamp (2026120415341996). Same rows in every runner: text, mtime, `from` (empty for a plain load), and the line named.
#[test]
#[cfg_attr(miri, ignore)]
fn a_raw_body_line_like_a_format_line_that_the_conversion_changes_refuses_the_save() {
	let _id = test_id("dg6mh");
	use shcl::{LoadOptions, SaveError, unconverted_line};
	use std::time::{Duration, UNIX_EPOCH};
	let nov20 = 1795176000; // 2026-11-20 12:00
	let rows: [(&str, i64, &str, usize); 2] = [
		// A plain load's rows were stamped 2.0, which is ignored since 2026120908123388, so at a recent mtime nothing is older.
		// (
		// 	"## SHCL format 2.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n",
		// 	nov20,
		// 	"",
		// 	3,
		// ),
		// (
		// 	"## SHCL format 2.0\nr: ~~~\n\t## SHCL format 2.0 is the old one\n~~~\n\t~~~\nx: 1\n",
		// 	nov20,
		// 	"",
		// 	3,
		// ),
		// (
		// 	"## SHCL format 2.0\nr: ~~~\n\t# Format 2\n~~~\n\t~~~\nx: 1\n",
		// 	nov20,
		// 	"",
		// 	3,
		// ),
		(
			"## SHCL format 3.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n",
			nov20,
			"2.0",
			3,
		),
		(
			"## SHCL format 3.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n",
			nov20,
			"1.0",
			3,
		),
	];
	let dir = std::env::temp_dir().join(format!("shcl-rawstamp-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("m.shcl").to_str().unwrap().to_string();
	for (text, mtime, from, line) in rows {
		let at = format!("{text:?} from {from:?}");
		std::fs::write(&f, text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime as u64))
			.unwrap();
		drop(file);
		let opts = LoadOptions {
			keep_lines: false,
			migrate: !from.is_empty(),
			from: (!from.is_empty()).then_some(from),
		};
		let (mut doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		if from.is_empty() {
			assert_eq!(unconverted_line(text, Some(mtime)), Some(line), "{at}");
		} else {
			let named: Vec<usize> = doc
				.diagnostics()
				.iter()
				.filter(|d| d.code == "E031")
				.map(|d| d.line)
				.collect();
			assert_eq!(named.first(), Some(&line), "{at}: {named:?}");
		}
		assert_eq!(
			doc.save_file(&f).map(|_| ()),
			Err(SaveError::OldFormat {
				path: f.clone(),
				line
			}),
			"{at}"
		);
		assert_eq!(std::fs::read_to_string(&f).unwrap(), text, "{at}");
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A load with `migrate` and a pin's `from`, of a clean file stamped this format whole, reads it as it is, since the upgrade with the same `from` leaves such a file, and its save and a second such load read the same. One that loads with an error, or a pin's stamp, both convert (2026120321351036). Same rows in every runner: text, `from`, path, and whether the upgrade leaves it.
#[test]
#[cfg_attr(miri, ignore)]
fn a_migrate_load_with_a_pins_from_of_a_clean_file_stamped_3_0_reads_it_as_the_upgrade_leaves_it() {
	let _id = test_id("dg681");
	use shcl::{LoadOptions, SaveOptions, upgrade_dated};
	use std::time::UNIX_EPOCH;
	let rows: [(&str, &str, &str, bool); 6] = [
		("## SHCL format 3.0\np: a,b\n", "3.0-a37", "p", true),
		("## SHCL format 3.0\np: a,b\n", "3.0-f8e", "p", true),
		(
			"d: \"C:\\\\ok\"\n## SHCL format 3.0\n",
			"3.0-1f8",
			"d",
			true,
		),
		("t: \"a\\tb\"\n## SHCL format 3.0\n", "3.0-a37", "t", true),
		(
			"## SHCL format 3.0\np: a,b\nq: x, y\n",
			"3.0-a37",
			"p",
			false,
		),
		("## SHCL format 3.0-a37\np: a,b\n", "3.0-a37", "p", false),
	];
	let dir = std::env::temp_dir().join(format!("shcl-pinfrom-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("m.shcl").to_str().unwrap().to_string();
	for (text, from, path, left) in rows {
		for keep_lines in [false, true] {
			let at = format!("{text:?} from {from}, keep_lines {keep_lines}");
			std::fs::write(&f, text).unwrap();
			let mtime = std::fs::metadata(&f)
				.unwrap()
				.modified()
				.unwrap()
				.duration_since(UNIX_EPOCH)
				.unwrap()
				.as_secs() as i64;
			let up = upgrade_dated(text, Some(mtime), Some(from), false);
			assert_eq!(up.current, left, "{at}");
			let want = Document::parse(&up.text).read_string(path).value;
			if left {
				assert_eq!(want, Document::parse(text).read_string(path).value, "{at}");
			}
			let opts = LoadOptions {
				keep_lines,
				migrate: true,
				from: Some(from),
			};
			let (mut doc, st) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
			assert_eq!(st, shcl::FileStatus::Clean, "{at}");
			assert_eq!(doc.read_string(path).value, want, "{at}");
			let how = SaveOptions {
				keep_lines,
				..SaveOptions::default()
			};
			assert!(doc.save_file_with(&f, &how).is_ok(), "{at}");
			assert_eq!(
				Document::load_file(&f).0.read_string(path).value,
				want,
				"{at}"
			);
			let (again, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
			assert_eq!(again.read_string(path).value, want, "{at}");
		}
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// Of 2 lines naming one format, the one naming it whole decides, wherever it is: beta1's `Format 3` in an info block above a `## SHCL format 3.0` stamp doesn't make the file a pin's, so the upgrade leaves it at any mtime (2026120517484212). Same rows in every runner: text, the line read, its raw name and what find_format gives.
#[test]
fn a_whole_stamp_beats_a_major_alone_or_a_pin_of_its_format() {
	let _id = test_id("dgab0");
	use shcl::{find_format, read_format_version, upgrade_dated};
	let block = "##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n##\n";
	let beta1 = "##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##\n";
	let body = "t: \"a\\tb\"\nw: \"C:\\\\x\"\n";
	#[rustfmt::skip]
	let rows: [(String, usize, &str, &str); 4] = [
		(format!("{body}{block}## SHCL format 3.0\n"), 7, "3.0", "3.0"),
		(format!("{body}{beta1}## SHCL format 3.0\n"), 7, "3.0", "3.0"),
		(format!("## SHCL format 3.0\n{body}{block}"), 1, "3.0", "3.0"),
		(format!("## SHCL format 3.0-a37\n{body}## SHCL format 3.0\n"), 4, "3.0", "3.0"),
		// A pin's or 2.0's stamp is ignored since 2026120908123388, so it no longer decides over beta1's block or another line.
		// (format!("{block}{body}## SHCL format 3.0-1f8\n"), 7, "3.0-1f8", "3.0-1f8"),
		// (format!("##    Format   3\n## SHCL format 3.0-a37\n{body}"), 2, "3.0-a37", "3.0-a37"),
		// ("##    Format   2\nx: 1\n## SHCL format 2.0\n".to_string(), 3, "2.0", "2.0"),
	];
	for (text, line, raw, want) in &rows {
		let st = read_format_version(text);
		assert_eq!(
			(st.line, st.raw.as_deref()),
			(*line, Some(*raw)),
			"{text:?}"
		);
		for mtime in [
			None,
			Some(1_790_294_400),
			Some(1_791_072_000),
			Some(1_796_428_800),
		] {
			let at = format!("{text:?} at {mtime:?}");
			assert_eq!(find_format(text, mtime), Some(*want), "{at}");
			if *want == "3.0" {
				let up = upgrade_dated(text, mtime, None, false);
				assert!(up.current, "{at}");
				assert_eq!(&up.text, text, "{at}");
			}
		}
	}
}

/// A stamp's number ranks as naming the format whole, or a pin, only spelled as it reads, so `3.00` or `03.0` beside a `3.0` stamp ranks as a major alone, and the order of a file's format lines never decides, but for 2 pins (2026120716044615). A newer format's name still wins either way. Same rows in every runner.
#[test]
#[cfg_attr(miri, ignore)]
fn a_whole_stamp_beats_another_spelling_of_its_format() {
	let _id = test_id("dgay1");
	use shcl::{LoadOptions, find_format, read_format_version, upgrade_dated};
	use std::time::{Duration, UNIX_EPOCH};
	let body = "t: \"a\\tb\"\np: \"C:\\\\x\"\n";
	let times = [
		None,
		Some(1_790_294_400),
		Some(1_791_201_600),
		Some(1_796_428_800),
	];
	for odd in [
		"3.00", "03.0", "3.000", "0003.0", "03.00", "3.00-a37", "03.0-a37",
	] {
		for head in [STAMP_HEAD, FORMAT_LINE_HEAD] {
			for below in [false, true] {
				let text = if below {
					format!("{body}## SHCL format 3.0\n{head}{odd}\n")
				} else {
					format!("{body}{head}{odd}\n## SHCL format 3.0\n")
				};
				let st = read_format_version(&text);
				assert_eq!(
					(st.line, st.raw.as_deref()),
					(if below { 3 } else { 4 }, Some("3.0")),
					"{text:?}"
				);
				for m in times {
					let up = upgrade_dated(&text, m, None, false);
					assert_eq!(find_format(&text, m), Some("3.0"), "{text:?} at {m:?}");
					assert!(up.current && up.text == text, "{text:?} at {m:?}");
				}
			}
		}
	}
	let names = [
		"3", "3.0", "3.00", "03.0", "0003.0", "3.0-a37", "03.0-a37", "3.00-a37", "3.0-1f8", "3.1",
		"03.1", "1", "1.00", "01.0", "1.1", "1.01", "2", "2.0", "02.0",
	];
	let values = |t: &str| {
		t.split('\n')
			.filter(|l| !l.starts_with('#'))
			.map(str::to_string)
			.collect::<Vec<_>>()
	};
	for (i, a) in names.iter().enumerate() {
		for b in &names[i + 1..] {
			if [*a, *b] == ["3.0-a37", "3.0-1f8"] {
				continue;
			}
			let x = format!("## SHCL format {a}\n{body}## SHCL format {b}\n");
			let y = format!("## SHCL format {b}\n{body}## SHCL format {a}\n");
			for m in times {
				let (ux, uy) = (
					upgrade_dated(&x, m, None, false),
					upgrade_dated(&y, m, None, false),
				);
				assert_eq!(
					(find_format(&x, m), ux.current, values(&ux.text)),
					(find_format(&y, m), uy.current, values(&uy.text)),
					"{a} and {b} at {m:?}"
				);
			}
		}
	}
	for text in [
		format!("{body}## SHCL format 3.1\n## SHCL format 3.0\n"),
		format!("{body}## SHCL format 3.0\n## SHCL format 3.1\n"),
	] {
		assert_eq!(
			read_format_version(&text).raw.as_deref(),
			Some("3.1"),
			"{text:?}"
		);
		assert_eq!(find_format(&text, None), None, "{text:?}");
		assert!(Document::parse(&text).newer_format(), "{text:?}");
		let kept = Document::parse_keep_lines(&text, Strictness::Standard).unwrap();
		assert!(
			matches!(kept.to_text_keep_lines(), Err(SaveError::TooNew { .. })),
			"{text:?}"
		);
	}
	let dir = std::env::temp_dir().join(format!("shcl-oddstamp-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("o.shcl").to_str().unwrap().to_string();
	for text in [
		format!("{body}## SHCL format 3.00\n## SHCL format 3.0\n"),
		format!("{body}## SHCL format 3.0\n## SHCL format 3.00\n"),
	] {
		std::fs::write(&f, &text).unwrap();
		let file = std::fs::OpenOptions::new().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(1_791_201_600))
			.unwrap();
		drop(file);
		let (plain, _) = Document::load_file(&f);
		let opts = LoadOptions {
			migrate: true,
			..LoadOptions::default()
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		assert_eq!(plain.read_string("t").value, "a\\tb", "{text:?}");
		for path in ["t", "p"] {
			assert_eq!(
				doc.read_string(path).value,
				plain.read_string(path).value,
				"{text:?} {path}"
			);
		}
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// Only a stamp shcl has written decides a file's format: `## SHCL format 3.0`, `##    Format   3.0` and beta1's `##    Format   3`, or one naming a newer format. Any other stamp line, as an older format's, a pin's or another spelling, under either head and wherever it is, changes nothing the stamp read decides, beside each written stamp or none, at any mtime. Of written stamps the newest decides, and a newer format's beats them. With a written stamp the content never decides (2026120908123388). Same rows in every runner.
#[test]
#[cfg_attr(miri, ignore = "over 1,000 stamp reads")]
fn a_written_stamp_decides_and_any_other_is_ignored() {
	let _id = test_id("dgddq");
	use shcl::{find_format, read_format_version, unconverted_line, upgrade_dated};
	let body = "l: a, b\nq: a,b\n";
	let times = [
		None,
		Some(1_787_227_200),
		Some(1_791_201_600),
		Some(1_796_428_800),
	];
	let ignored = [
		"2.0", "1.1", "1.0", "2", "1", "2.1", "0", "3.0-a37", "3.0-1f8", "3.0-zzz", "1.1-zzz",
		"3.00", "03.0",
	];
	let bases = [
		("", ""),
		("", "## SHCL format 3.0\n"),
		("##    Format   3\n", ""),
		("##    Format   3.0\n", ""),
	];
	let mut n = 0;
	for (top, end) in bases {
		for odd in ignored {
			for head in [STAMP_HEAD, FORMAT_LINE_HEAD] {
				for odd_first in [true, false] {
					let line = format!("{head}{odd}\n");
					let (text, control) = if odd_first {
						(
							format!("{line}{top}{body}{end}"),
							format!("# c\n{top}{body}{end}"),
						)
					} else {
						(
							format!("{top}{body}{line}{end}"),
							format!("{top}{body}# c\n{end}"),
						)
					};
					let (a, b) = (read_format_version(&text), read_format_version(&control));
					assert_eq!(
						(a.status, a.raw.as_deref(), a.line),
						(b.status, b.raw.as_deref(), b.line),
						"{text:?}"
					);
					for m in times {
						n += 1;
						let at = format!("{text:?} at {m:?}");
						assert_eq!(find_format(&text, m), find_format(&control, m), "{at}");
						assert_eq!(
							unconverted_line(&text, m),
							unconverted_line(&control, m),
							"{at}"
						);
						let (x, y) = (
							upgrade_dated(&text, m, None, false),
							upgrade_dated(&control, m, None, false),
						);
						assert_eq!(
							(x.current, x.errors_left),
							(y.current, y.errors_left),
							"{at}"
						);
					}
				}
			}
		}
	}
	assert_eq!(n, 832);
	// 2 ignored lines read as none at all (2026120819370936).
	let both = format!("## SHCL format 1.1-zzz\n{body}## SHCL format 2.1\n");
	let none = format!("# c\n{body}# c\n");
	assert_eq!(read_format_version(&both).status, Status::NotFound);
	for m in times {
		assert_eq!(
			unconverted_line(&both, m),
			unconverted_line(&none, m),
			"{m:?}"
		);
		assert_eq!(find_format(&both, m), find_format(&none, m), "{m:?}");
	}
	// The newest written stamp decides, then the first; a newer format's beats them.
	let rows = [
		(
			format!("##    Format   3\n{body}## SHCL format 3.0\n"),
			4,
			"3.0",
		),
		(
			format!("## SHCL format 3.0\n{body}##    Format   3\n"),
			1,
			"3.0",
		),
		(
			format!("##    Format   3.0\n{body}## SHCL format 3.0\n"),
			1,
			"3.0",
		),
		(
			format!("##    Format   3\n{body}##    Format   3\n"),
			1,
			"3",
		),
		(
			format!("## SHCL format 3.0\n{body}## SHCL format 3.1\n"),
			4,
			"3.1",
		),
		(
			format!("## SHCL format 5.4\n{body}##    Format   3.0\n"),
			1,
			"5.4",
		),
		(
			format!("##    Format   4\n{body}## SHCL format 5.4-x9\n"),
			4,
			"5.4-x9",
		),
		(
			format!("## SHCL format 2.0\n{body}## SHCL format 4\n"),
			4,
			"4",
		),
	];
	for (text, line, raw) in &rows {
		let st = read_format_version(text);
		assert_eq!(
			(st.status, st.line, st.raw.as_deref()),
			(Status::Good, *line, Some(*raw)),
			"{text:?}"
		);
		let newer = !raw.starts_with('3') || *raw == "3.1";
		assert_eq!(Document::parse(text).newer_format(), newer, "{text:?}");
		for m in times {
			let want = if newer {
				None
			} else if *raw == "3.0" {
				Some("3.0")
			} else {
				find_format(&format!("##    Format   3\n{body}"), m)
			};
			assert_eq!(find_format(text, m), want, "{text:?} at {m:?}");
		}
	}
	// With a written stamp, content another format reads is still this format's, with its errors.
	let text = format!("a: 1, 2\nb: \"x\\ty\"\n{body}## SHCL format 3.0\n");
	for m in times {
		assert_eq!(find_format(&text, m), Some("3.0"), "{m:?}");
		assert_eq!(unconverted_line(&text, m), None, "{m:?}");
		assert!(upgrade_dated(&text, m, None, false).current, "{m:?}");
	}
}

// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. a_written_stamp_decides_and_any_other_is_ignored pins the rule.
// /// A pin no row has, as `3.0-zzz`, names no format, so beside a real `2.0`, `1.1` or `3.0-a37` stamp it ranks below it in either order, across majors too, and a plain save refuses as older. Alone it still counts (2026120814031676). Same rows in every runner.
// #[test]
// fn a_major_3_stamp_naming_no_format_never_outranks_a_real_one() {
// 	let _id = test_id("dgbzh");
// 	use shcl::{find_format, read_format_version, unconverted_line};
// 	let body = "l: a, b\nq: a,b\n";
// 	let recent = 1_796_428_800;
// 	for real in ["2.0", "1.1", "3.0-a37"] {
// 		for odd in ["3.0-zzz", "3.0-a99", "3.0-1"] {
// 			for real_first in [true, false] {
// 				let text = if real_first {
// 					format!("## SHCL format {real}\n{body}## SHCL format {odd}\n")
// 				} else {
// 					format!("## SHCL format {odd}\n{body}## SHCL format {real}\n")
// 				};
// 				let st = read_format_version(&text);
// 				assert_eq!(
// 					(st.line, st.raw.as_deref()),
// 					(if real_first { 1 } else { 4 }, Some(real)),
// 					"{text:?}"
// 				);
// 				assert_eq!(find_format(&text, Some(recent)), Some(real), "{text:?}");
// 				assert_eq!(unconverted_line(&text, Some(recent)), Some(2), "{text:?}");
// 			}
// 		}
// 	}
// 	let text = format!("{body}## SHCL format 3.0-zzz\n");
// 	assert_eq!(read_format_version(&text).raw.as_deref(), Some("3.0-zzz"));
// 	assert_eq!(unconverted_line(&text, Some(recent)), None, "{text:?}");
// }

// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. a_written_stamp_decides_and_any_other_is_ignored pins the rule.
// /// The stamp ranking class as a property: a line with a pin suffix that isn't spelled exactly as a row's name, as `3.00-zzz`, `03.0-a37` or `1.0-1`, names no format, so beside a real stamp, in either order and under either head, it changes nothing the stamp read decides: the real line is read, and `find_format` and `unconverted_line` give what they give with a comment there. Alone it still reads (2026120818280604). Same generated rows in every runner.
// #[test]
// #[cfg_attr(miri, ignore = "over 1,000 stamp reads; dgbzh covers the same path")]
// fn a_pin_suffixed_stamp_naming_no_format_is_a_no_op_beside_a_real_one() {
// 	let _id = test_id("dgc83");
// 	use shcl::{find_format, read_format_version, unconverted_line};
// 	let body = "l: a, b\nq: a,b\n";
// 	let recent = 1_796_428_800;
// 	let mut odds = Vec::new();
// 	for m in ["1", "2", "3"] {
// 		for major in [m.to_string(), format!("0{m}")] {
// 			for minor in ["0", "00", "1"] {
// 				for pin in ["zzz", "a99", "1", "a37", "1f8", "231"] {
// 					let odd = format!("{major}.{minor}-{pin}");
// 					if (m == "3" && minor == "1") || FORMAT_NAMES.iter().any(|(n, _)| *n == odd) {
// 						continue;
// 					}
// 					odds.push(odd);
// 				}
// 			}
// 		}
// 	}
// 	assert_eq!(odds.len(), 93);
// 	let mut i = 0;
// 	for odd in &odds {
// 		let lone = format!("{body}## SHCL format {odd}\n");
// 		assert_eq!(
// 			read_format_version(&lone).raw.as_deref(),
// 			Some(odd.as_str()),
// 			"{lone:?}"
// 		);
// 		for real in ["2.0", "1.1", "1.0", "2", "3.0-a37", "3.0", "3"] {
// 			for real_first in [true, false] {
// 				let head = if i % 2 == 0 {
// 					STAMP_HEAD
// 				} else {
// 					FORMAT_LINE_HEAD
// 				};
// 				let mtime = if i % 3 == 0 { None } else { Some(recent) };
// 				i += 1;
// 				let (top, end) = if real_first {
// 					(format!("## SHCL format {real}"), format!("{head}{odd}"))
// 				} else {
// 					(format!("{head}{odd}"), format!("## SHCL format {real}"))
// 				};
// 				let text = format!("{top}\n{body}{end}\n");
// 				let control = if real_first {
// 					format!("{top}\n{body}# c\n")
// 				} else {
// 					format!("# c\n{body}{end}\n")
// 				};
// 				let st = read_format_version(&text);
// 				assert_eq!(
// 					(st.line, st.raw.as_deref()),
// 					(if real_first { 1 } else { 4 }, Some(real)),
// 					"{text:?}"
// 				);
// 				assert_eq!(
// 					find_format(&text, mtime),
// 					find_format(&control, mtime),
// 					"{text:?}"
// 				);
// 				assert_eq!(
// 					unconverted_line(&text, mtime),
// 					unconverted_line(&control, mtime),
// 					"{text:?}"
// 				);
// 			}
// 		}
// 	}
// 	assert_eq!(i, 1302);
// }

// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. a_written_stamp_decides_and_any_other_is_ignored pins the rule.
// /// A stamp line naming no format shcl has, as `2.1` beside `2.0` or `1.10` beside `1.0`, ranks below one that names a format, in either order, so the real stamp decides and a plain save of the file refuses as older. Alone it's still no stamp, and a newer format's name still wins (2026120723083867). Same rows in every runner.
// #[test]
// #[cfg_attr(miri, ignore)]
// fn a_stamp_naming_no_format_never_outranks_a_real_one() {
// 	let _id = test_id("dgbmy");
// 	use shcl::{find_format, read_format_version, unconverted_line, upgrade_dated};
// 	use std::time::{Duration, UNIX_EPOCH};
// 	let body = "l: a, b\nq: a,b\n";
// 	let recent = 1_796_428_800;
// 	let rows = [
// 		("2.0", STAMP_HEAD, "2.1", "2.0"),
// 		("2.0", STAMP_HEAD, "2.01", "2.0"),
// 		("2.0", STAMP_HEAD, "2.5", "2.0"),
// 		("2.0", STAMP_HEAD, "02.1", "2.0"),
// 		("2.0", FORMAT_LINE_HEAD, "2.1", "2.0"),
// 		("2", STAMP_HEAD, "2.1", "2.0"),
// 		("1.1", STAMP_HEAD, "1.2", "1.1"),
// 		("1.1", FORMAT_LINE_HEAD, "1.2", "1.1"),
// 		("1.0", STAMP_HEAD, "1.10", "1.0"),
// 		("1.1", STAMP_HEAD, "2.1", "1.1"),
// 	];
// 	let values = |t: &str| {
// 		t.split('\n')
// 			.filter(|l| !l.starts_with('#'))
// 			.map(str::to_string)
// 			.collect::<Vec<_>>()
// 	};
// 	for (real, head, odd, want) in rows {
// 		let control = format!("## SHCL format {real}\n{body}");
// 		for real_first in [true, false] {
// 			let text = if real_first {
// 				format!("## SHCL format {real}\n{body}{head}{odd}\n")
// 			} else {
// 				format!("{head}{odd}\n{body}## SHCL format {real}\n")
// 			};
// 			let st = read_format_version(&text);
// 			assert_eq!(
// 				(st.line, st.raw.as_deref()),
// 				(if real_first { 1 } else { 4 }, Some(real)),
// 				"{text:?}"
// 			);
// 			for m in [None, Some(recent)] {
// 				assert_eq!(find_format(&text, m), Some(want), "{text:?} at {m:?}");
// 			}
// 			assert_eq!(unconverted_line(&text, Some(recent)), Some(2), "{text:?}");
// 			let (up, was) = (
// 				upgrade_dated(&text, Some(recent), None, false),
// 				upgrade_dated(&control, Some(recent), None, false),
// 			);
// 			assert!(!up.current, "{text:?}");
// 			assert_eq!(values(&up.text), values(&was.text), "{text:?}");
// 		}
// 	}
// 	for odd in ["2.1", "1.2", "1.10"] {
// 		let text = format!("{body}## SHCL format {odd}\n");
// 		assert_eq!(read_format_version(&text).raw.as_deref(), Some(odd));
// 		assert_eq!(unconverted_line(&text, Some(recent)), None, "{text:?}");
// 	}
// 	for text in [
// 		format!("## SHCL format 2.0\n{body}## SHCL format 3.1\n"),
// 		format!("## SHCL format 3.1\n{body}## SHCL format 2.0\n"),
// 	] {
// 		assert_eq!(
// 			read_format_version(&text).raw.as_deref(),
// 			Some("3.1"),
// 			"{text:?}"
// 		);
// 		assert_eq!(find_format(&text, None), None, "{text:?}");
// 	}
// 	let dir = std::env::temp_dir().join(format!("shcl-nostamp-{}", std::process::id()));
// 	let _ = std::fs::remove_dir_all(&dir);
// 	std::fs::create_dir_all(&dir).unwrap();
// 	let f = dir.join("n.shcl").to_str().unwrap().to_string();
// 	let text = format!("## SHCL format 2.0\n{body}## SHCL format 2.1\n");
// 	std::fs::write(&f, &text).unwrap();
// 	let file = std::fs::File::options().write(true).open(&f).unwrap();
// 	file.set_modified(UNIX_EPOCH + Duration::from_secs(recent as u64))
// 		.unwrap();
// 	drop(file);
// 	let (mut doc, _) = Document::load_file(&f);
// 	assert_eq!(
// 		doc.save_file(&f).map(|_| ()),
// 		Err(SaveError::OldFormat {
// 			path: f.clone(),
// 			line: 2
// 		})
// 	);
// 	assert_eq!(std::fs::read_to_string(&f).unwrap(), text);
// 	let _ = std::fs::remove_dir_all(&dir);
// }

/// A pin's `from` leaves a file whose stamp names a newer format as it is, in `migrate` and in a load with `migrate`, as the upgrade with that `from` does, so the load reads as a plain load, `H006` included (2026120414400080, 2026120414123149). Same rows in every runner: text, `from` and path.
#[test]
#[cfg_attr(miri, ignore)]
fn a_pins_from_leaves_a_file_stamped_newer_as_it_is() {
	let _id = test_id("dg6kd");
	use shcl::{LoadOptions, migrate, migrate_unstamped, upgrade_dated};
	let body = "x: a, b\nt: \"a\\tb\"\n";
	let rows: [(String, &str, &str); 8] = [
		(format!("{body}## SHCL format 4.0\n"), "3.0-1f8", "x"),
		(format!("{body}## SHCL format 4.0\n"), "3.0-a37", "t"),
		(format!("{body}## SHCL format 3.1\n"), "3", "x"),
		(format!("{body}##    Format   4\n"), "3.0-30d", "t"),
		("## SHCL format 4\nx: a, b\n".to_string(), "3.0-a37", "x"),
		("## SHCL format 3.1\nx: a,b\n".to_string(), "3.0-f8e", "x"),
		(
			"## SHCL format 3.0\np: a,b\n## SHCL format 4.0\n".to_string(),
			"3.0-b10",
			"p",
		),
		("##    Format   4\np: a,b\n".to_string(), "3.0-a37", "p"),
	];
	let dir = std::env::temp_dir().join(format!("shcl-newerpin-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("n.shcl").to_str().unwrap().to_string();
	let diags = |d: &Document| {
		d.diagnostics()
			.iter()
			.map(|x| (x.line, x.code))
			.collect::<Vec<_>>()
	};
	for (text, from, path) in &rows {
		let at = format!("{text:?} from {from}");
		for m in [
			migrate(text, Some(from)),
			migrate_unstamped(text, Some(from)),
		] {
			assert!(m.current, "{at}");
			assert_eq!(&m.text, text, "{at}");
		}
		assert!(upgrade_dated(text, None, Some(from), false).current, "{at}");
		std::fs::write(&f, text).unwrap();
		let (plain, plain_st) = Document::load_file(&f);
		assert!(diags(&plain).iter().any(|d| d.1 == "H006"), "{at}");
		for keep_lines in [false, true] {
			let opts = LoadOptions {
				keep_lines,
				migrate: true,
				from: Some(from),
			};
			let (doc, st) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
			assert_eq!(st, plain_st, "{at}");
			assert_eq!(diags(&doc), diags(&plain), "{at}");
			let (got, want) = (doc.read_string(path), plain.read_string(path));
			assert_eq!((got.value, got.status), (want.value, want.status), "{at}");
		}
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A save of a document loaded from a file found to be an older format, one the upgrade without `from` would convert, refuses with `OldFormat` and names the line, rather than putting this format's stamp over lines it never converted. So does `to_text_keep_lines`, and no save option overrides it. After a load with `migrate`, only a line the upgrade with the same `from` names does. A file the upgrade leaves, or only restamps, saves as before, and so does a parse (2026120215010501). Same rows in every runner: text, mtime, the load (0 plain, 1 keep_lines, 2 migrate, 3 migrate and keep_lines), and the line named, 0 for none.
#[test]
#[cfg_attr(miri, ignore)]
fn a_save_of_an_older_format_file_refuses_and_names_the_line() {
	let _id = test_id("dg4h2");
	use shcl::{LoadOptions, SaveError, SaveOptions, unconverted_line, upgrade_file};
	use std::time::{Duration, UNIX_EPOCH};
	let v20 = 1787227200; // 2026-08-20 12:00
	let a37 = 1791201600; // 2026-10-05 12:00
	let e9ef = 1792497600; // 2026-10-20 12:00
	let a65 = 1793534400; // 2026-11-01 12:00
	let dec1 = 1796126400; // 2026-12-01 12:00
	let idx = "srv:\n\t- web\nsrv(0).tls: on\nb: 1\n";
	let rows: [(&str, i64, u8, usize); 13] = [
		// The rows stamped 2.0 or with a pin are out: such a stamp is ignored since 2026120908123388.
		// ("## SHCL format 2.0\na: x, y\nb: 1\n", dec1, 0, 2),
		// ("## SHCL format 2.0\na: x, y\nb: 1\n", dec1, 1, 2),
		("a: x, y\nb: 1\n", v20, 0, 1),
		// ("## SHCL format 3.0-a37\na: x, y\nb: 1\n", dec1, 1, 2),
		// ("## SHCL format 2.0\np: a,b\nq: x, y\n", dec1, 0, 2),
		// ("##    Format   2\nb: 1\na: x, y\n", dec1, 1, 3),
		("b: 1\na: \"x\\ty\"\n", a37, 0, 2),
		(idx, e9ef, 0, 3),
		(idx, e9ef, 2, 3),
		(idx, e9ef, 3, 3),
		(idx, a65, 1, 0),
		// ("## SHCL format 2.0\np: a\nb: 1\n", dec1, 1, 0),
		("p: a\nb: 1\n", v20, 0, 0),
		("a: x, y\nb: 1\n## SHCL format 3.0\n", v20, 1, 0),
		("a: x, y\nb: 1\n", dec1, 0, 0),
		(
			"##    Format   3\nsrv:\n\t- web\nsrv(0).tls: on\nb: 1\n",
			dec1,
			0,
			0,
		),
		(
			"##    Format   3\nsrv:\n\t- web\nsrv(0).tls: on\nb: 1\n",
			e9ef,
			1,
			4,
		),
		("a: x, y\nb: 1\n", v20, 2, 0),
		("a: x, y\nb: 1\n", v20, 3, 0),
		// ("## SHCL format 2.0\np: a,b\nb: 1\n", dec1, 3, 0),
	];
	let dir = std::env::temp_dir().join(format!("shcl-oldsave-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	let put = |text: &str, mtime: i64| {
		std::fs::write(&f, text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime as u64))
			.unwrap();
	};
	for (text, mtime, load, line) in rows {
		let at = format!("{text:?} at {mtime}, load {load}");
		if load == 0 || load == 1 {
			assert_eq!(
				unconverted_line(text, Some(mtime)),
				(line != 0).then_some(line),
				"{at}"
			);
		}
		let opts = LoadOptions {
			keep_lines: load % 2 == 1,
			migrate: load >= 2,
			from: None,
		};
		put(text, mtime);
		let (mut doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		assert_eq!(doc.set_int("b", 2), shcl::SetStatus::Ok, "{at}");
		if line == 0 {
			assert!(doc.to_text_keep_lines().is_ok(), "{at}");
			assert!(doc.save_file_keep_lines(&f).is_ok(), "{at}");
			assert!(
				std::fs::read_to_string(&f).unwrap().contains("b: 2"),
				"{at}"
			);
			continue;
		}
		assert_eq!(
			doc.to_text_keep_lines(),
			Err(SaveError::OldFormat {
				path: String::new(),
				line
			}),
			"{at}"
		);
		let refused = Err(SaveError::OldFormat {
			path: f.clone(),
			line,
		});
		for how in [
			SaveOptions::default(),
			SaveOptions {
				keep_lines: true,
				..SaveOptions::default()
			},
			SaveOptions {
				lossy: true,
				force: true,
				..SaveOptions::default()
			},
			SaveOptions {
				banner: true,
				..SaveOptions::default()
			},
		] {
			assert_eq!(
				doc.save_file_with(&f, &how).map(|_| ()),
				refused,
				"{at}, {how:?}"
			);
		}
		doc.set_banner(false);
		assert_eq!(doc.save_file(&f), refused, "{at}");
		assert_eq!(std::fs::read_to_string(&f).unwrap(), text, "{at}");
		// The text holds no file, so its save is the caller's.
		assert!(
			Document::parse_keep_lines(text, Strictness::Loose)
				.unwrap()
				.to_text_keep_lines()
				.is_ok(),
			"{at}"
		);
	}
	// The upgrade the message names converts it, and the save then goes.
	put("## SHCL format 2.0\na: x, y\nb: 1\n", dec1);
	assert!(upgrade_file(&f, None, false).is_ok());
	let (mut doc, _) = Document::load_file_keep_lines(&f, Strictness::Standard).unwrap();
	assert_eq!(doc.set_int("b", 2), shcl::SetStatus::Ok);
	assert_eq!(doc.save_file_keep_lines(&f), Ok(true));
	assert!(
		std::fs::read_to_string(&f)
			.unwrap()
			.contains("\na: [x, y]\nb: 2\n")
	);
	let _ = std::fs::remove_dir_all(&dir);
}

/// A merged document has its layers' lines, so a save of it refuses as the save of a layer found to be an older format would, naming that layer's line, rather than putting this format's stamp over them. So does `to_text_keep_lines`, a parse merged with such a layer, and a merge of the merged document. The document's own line comes first. A layer loaded with `migrate` saves as before unless its upgrade still names a line, and one this format reads saves as before (2026121611320932). Same rows in every runner: base text and mtime, layer text and mtime, whether the layer loads with `migrate`, the line the merged save names, 0 for none, and the line the layer alone names.
#[test]
#[cfg_attr(miri, ignore)]
fn a_merge_of_an_older_format_layer_refuses_its_save() {
	let _id = test_id("dgq7a");
	use shcl::{LoadOptions, SaveError};
	use std::time::{Duration, UNIX_EPOCH};
	let v20 = 1787227200; // 2026-08-20 12:00
	let dec1 = 1796126400; // 2026-12-01 12:00
	let base = "z: 1\n## SHCL format 3.0\n";
	let old = "a: x, y\nq: 2\n";
	let rows: [(&str, i64, &str, i64, bool, usize, usize); 6] = [
		(base, dec1, old, v20, false, 1, 1),
		(base, dec1, "q: 2\na: x, y\n", v20, false, 2, 2),
		("b: 1\na: x, y\n", v20, old, v20, false, 2, 1),
		(base, dec1, old, v20, true, 0, 0),
		(base, dec1, old, dec1, false, 0, 0),
		(
			base,
			dec1,
			"srv:\n\t- web\nsrv(0).tls: on\nb: 1\n",
			1792497600,
			true,
			3,
			3,
		),
	];
	let dir = std::env::temp_dir().join(format!("shcl-mergeold-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("base.shcl").to_str().unwrap().to_string();
	let g = dir.join("over.shcl").to_str().unwrap().to_string();
	let put = |path: &str, text: &str, mtime: i64| {
		std::fs::write(path, text).unwrap();
		let file = std::fs::File::options().write(true).open(path).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime as u64))
			.unwrap();
	};
	for (btext, bmtime, otext, omtime, migrate, line, lline) in rows {
		let at = format!("{btext:?} at {bmtime}, {otext:?} at {omtime}, migrate {migrate}");
		put(&f, btext, bmtime);
		put(&g, otext, omtime);
		let opts = LoadOptions {
			keep_lines: false,
			migrate,
			from: None,
		};
		let (mut doc, _) = Document::load_file(&f);
		let (over, _) = Document::load_file_opts(&g, Strictness::Standard, &opts).unwrap();
		doc.merge(&over);
		let mut parsed = Document::parse("");
		parsed.merge(&over);
		let mut twice = Document::parse("");
		twice.merge(&doc);
		let fresh = dir.join("fresh.shcl").to_str().unwrap().to_string();
		let _ = std::fs::remove_file(&fresh);
		if line == 0 {
			assert!(doc.to_text_keep_lines().is_ok(), "{at}");
			assert!(doc.save_file(&f).is_ok(), "{at}");
			assert!(parsed.save_file(&fresh).is_ok(), "{at}");
			continue;
		}
		assert_eq!(
			doc.to_text_keep_lines(),
			Err(SaveError::OldFormat {
				path: String::new(),
				line
			}),
			"{at}"
		);
		assert_eq!(
			doc.save_file(&f),
			Err(SaveError::OldFormat {
				path: f.clone(),
				line
			}),
			"{at}"
		);
		assert_eq!(std::fs::read_to_string(&f).unwrap(), btext, "{at}");
		for (d, line) in [(&mut parsed, lline), (&mut twice, line)] {
			assert_eq!(
				d.save_file(&fresh),
				Err(SaveError::OldFormat {
					path: fresh.clone(),
					line
				}),
				"{at}"
			);
			assert!(!Path::new(&fresh).exists(), "{at}");
		}
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// Each row's text upgraded at its mtime and `from` names the lines given and writes nothing, and a load with `migrate` loses a value exactly when a line is named.
fn assert_upgrade_names(tag: &str, rows: &[(&str, i64, Option<&str>, Vec<usize>)]) {
	use shcl::LoadOptions;
	use std::time::{Duration, UNIX_EPOCH};
	let dir = std::env::temp_dir().join(format!("shcl-{tag}-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	for (text, mtime, from, lines) in rows {
		let up = upgrade_dated(text, Some(*mtime), *from, false);
		assert_eq!(
			&up.errors_left, lines,
			"{text:?} at {mtime} from {from:?}: {}",
			up.text
		);
		if !lines.is_empty() {
			assert!(!up.current, "{text:?} at {mtime} from {from:?}");
			assert_eq!(&up.text, text);
		}
		std::fs::write(&f, text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(*mtime as u64))
			.unwrap();
		drop(file);
		let opts = LoadOptions {
			keep_lines: false,
			migrate: true,
			from: *from,
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		assert_eq!(
			doc.lost_count() > 0,
			!lines.is_empty(),
			"load of {text:?} at {mtime} from {from:?}"
		);
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A field the old formats bound through an index selector after a `*` or `-` list, or indented under the item, is E001 now and binds nothing, at the top level or under a parent. In a file found to be older than 3.0-9ef the upgrade writes nothing and names the line, as with `from`, and a load with `migrate` counts it lost (2026120110525687). The same in a file found to be 3.0-9ef, which kept such a field with an E001, but not in one from 3.0-a65 on (2026120118015517). Same rows in every runner.
#[test]
#[cfg_attr(miri, ignore)]
fn upgrade_refuses_a_field_an_index_or_an_item_held() {
	let _id = test_id("dg2b2");
	let v10 = 1784548800; // 2026-07-20 12:00
	let v20 = 1787227200; // 2026-08-20 12:00
	let a37 = 1791201600; // 2026-10-05 12:00
	let e9ef = 1792497600; // 2026-10-20 12:00
	let a65 = 1793534400; // 2026-11-01 12:00
	let idx = "srv:\n\t- web\nsrv(0).tls: on\n";
	let under = "x:\n\t* a\n\t\tc: 1\n\t\td: 2\n";
	let rows = [
		("srv:\n\t* web\nsrv[0].tls: on\n", v20, None, vec![3]),
		("srv:\n\t- web\nsrv[0].tls: on\n", v20, None, vec![3]),
		("x:\n\t* a\nx[0].c: 1\n", a37, None, vec![3]),
		(
			"a:\n\tsrv:\n\t\t* web\n\tsrv[0].tls: on\n",
			v20,
			None,
			vec![4],
		),
		("srv:\n\t* web\nsrv[0].tls: on\n", v20, Some("2.0"), vec![3]),
		(under, v20, None, vec![3, 4]),
		(under, v10, None, vec![3, 4]),
		(under, a37, None, vec![3, 4]),
		("x:\n\t- a\n\t\tc: 1\n\t\td: 2\n", v20, None, vec![3, 4]),
		("x:\n\t- a\n\t\tc: 1\n\t\t\td: 2\n", v20, None, vec![3]),
		(under, v20, Some("2.0"), vec![3, 4]),
		("x:\n\t- a\n\t\tc: 1\n", e9ef, None, vec![3]),
		("x:\n\t* a\ny.c: 1\n", v20, None, vec![]),
		(idx, e9ef, None, vec![3]),
		(idx, e9ef, Some("3.0-9ef"), vec![3]),
		(idx, a65, Some("3.0-9ef"), vec![3]),
		("x:\n\t- a\n\tc: 1\n\td: 2\n", e9ef, None, vec![3, 4]),
		(idx, a65, None, vec![]),
		(idx, a65, Some("3.0-a65"), vec![]),
		("x:\n\t- a\ny: 1\n", e9ef, None, vec![]),
	];
	assert_upgrade_names("held", &rows);
}

/// A value selector that makes the instance a scalar folds into, as `servers[web].port: 80` beside `* web`, holds the leaf's value on its line, not the instance's. The fold leaves it, and the upgrade writes nothing and names the line, with `from` or without, and a load with `migrate` counts it lost. A dotted line whose last name is the scalar still folds (2026120111534761). Same rows in every runner.
#[test]
#[cfg_attr(miri, ignore)]
fn upgrade_refuses_a_fold_onto_a_selector_line() {
	let _id = test_id("dg2b6");
	let v20 = 1787227200; // 2026-08-20 12:00
	let a37 = 1791201600; // 2026-10-05 12:00
	let dec1 = 1796126400; // 2026-12-01 12:00
	let sel = "servers:\n\t* web\nservers[web].port: 80\n";
	let rows = [
		(sel, dec1, None, vec![3]),
		(sel, a37, None, vec![3]),
		(sel, dec1, Some("2.0"), vec![3]),
		(sel, v20, None, vec![3]),
		(
			"servers:\n\t* web\nservers(web).port: 80\n",
			a37,
			Some("3.0-a37"),
			vec![3],
		),
		(
			"servers:\n\t* web\nservers[web].port: 80\nservers[web].host: h\n",
			a37,
			None,
			vec![3],
		),
		("x:\n\t* a\nx[a].c.d: 7\n", a37, None, vec![3]),
		("p:\n\tx:\n\t\t* a\np.x[a].c: 7\n", a37, None, vec![4]),
	];
	assert_upgrade_names("foldsel", &rows);
	let up = shcl::upgrade("p.x: a\np:\n\tx:\n\t\t* a\n", Some("2.0"), false);
	assert!(
		up.errors_left.is_empty() && up.text.starts_with("p.x: [a]\n"),
		"{:?} {}",
		up.errors_left,
		up.text
	);
}

/// Without `from` or a Format line, a raw body that 1.0, 1.1 or 2.0 read
/// otherwise, with its shared indent taken off or closed on a fence run with
/// a Unicode blank at its edge, reads two ways, since the 2.x builds after
/// 2.0 read it as these rules do. It stays as typed, counts as ambiguous, and
/// the file is unfinished. A body every format read alike, as 2.0's fmt wrote
/// it, doesn't count, and `from` still rewrites it (2026112013244228). Same
/// rows in every runner.
#[test]
fn migrate_counts_a_raw_body_2x_read_otherwise() {
	let _id = test_id("dfjnc");
	let indented = "q: ~~~sql\n  SELECT 1\n    FROM t\n~~~\nport: 80\n";
	let flush = "q: ~~~sql\nSELECT 1\n  FROM t\n~~~\nport: 80\n";
	// text and ambiguous. Each comes back as typed, and only one that
	// counts nothing is stamped.
	let rows = [
		(indented, 1),
		("a:\n\t```\n\t\tx\n\t```\nb: ~~~\n y\n~~~\n", 2),
		("u: ~~~\n\tx\n~~~\u{2028}\nport: 80\n", 1),
		(flush, 0),
	];
	for (text, ambiguous) in rows {
		let stamped = if ambiguous == 0 {
			format!("{text}##    Format   3.0\n")
		} else {
			text.to_string()
		};
		for (m, want) in [
			(migrate(text, None), stamped.as_str()),
			(migrate_unstamped(text, None), text),
		] {
			assert_eq!(
				(m.text.as_str(), m.ambiguous, m.unfinished, m.lost),
				(want, ambiguous, ambiguous != 0, 0),
				"{text:?}"
			);
		}
	}
	let m = migrate(indented, Some("2.0"));
	assert_eq!((m.ambiguous, m.unfinished), (0, false), "{}", m.text);
	assert!(m.text.starts_with(flush), "{}", m.text);
}

/// 1.0 to 3.0-a37 keyed an instance by its strings alone, so `k: x` and a
/// stacked list of `x` alone were one instance. The step out of each writes
/// such a scalar as an array of one, and one with lines under it is E028 and
/// counts as lost (2026112008173368). Same rows in every runner.
#[test]
fn upgrade_from_1x_to_a37_folds_a_scalar_with_a_list_of_it() {
	let _id = test_id("dfjcy");
	let text = "d: x\nd: x # c\nd:\n\t* x\nb:\n\t* \"y,z\"\nb: \"y,z\"\nc: x\nc:\n\t* y\n";
	let want = "d: [x]\nd: [x] # c\nd:\n\t- x\nb:\n\t- \"y,z\"\nb: [\"y,z\"]\nc: x\nc:\n\t- y\n";
	for from in ["1.0", "1.1", "2.0", "3.0-1f8", "3.0-a37"] {
		let up = shcl::upgrade(text, Some(from), false);
		assert_eq!(
			(up.text.as_str(), up.lost, up.ambiguous),
			(with_stamp(want).as_str(), 0, 0),
			"from {from}"
		);
		let doc = Document::parse(&up.text);
		assert_eq!(
			(doc.count("d"), doc.count("b"), doc.count("c")),
			(1, 1, 2),
			"from {from}"
		);
	}
	let m = shcl::migrate("p: a\n\tq: y\np:\n\t* a\n", Some("1.1"));
	assert_eq!(
		(m.lost, m.text.starts_with("p: [a]\n")),
		(1, true),
		"{}",
		m.text
	);
	// migrate's own read of a file that may be 3.0 leaves it.
	let m = shcl::migrate("d: x\nd:\n\t- x\n", None);
	assert!(m.text.starts_with("d: x\n"), "{}", m.text);
}

/// `upgrade` and `upgrade_file` find the format as the load does, with the
/// file's mtime, and make over only a file whose steps to this format rewrite
/// anything. One from 3.0-9ef on is current, its error kept as typed
/// (2026111908444554). Same rows in every runner.
#[test]
fn an_upgrade_converts_from_the_format_its_mtime_gives() {
	let _id = test_id("dfh0e");
	use std::time::{Duration, UNIX_EPOCH};
	let dir = std::env::temp_dir().join(format!("shcl-upconv-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	let aug6 = 1785974400; // 2026-08-06, to 1.1
	let oct20 = 1792454400; // 2026-10-20, to 3.0-9ef
	let nov10 = 1794268800; // 2026-11-10, every format
	let y2020 = 1577836800; // before any format, so ignored
	let quote = "a: \"q\n";
	let fresh = "a: '\"q'\n## SHCL format 3.0\n";
	// Text from no file reads as the newest format its tells leave.
	assert!(upgrade(quote, None, false).current);
	// The mtime, from_v2, and whether it's made over.
	let cases: [(u64, bool, bool); 5] = [
		(nov10, false, false),
		(oct20, false, false),
		(y2020, false, false),
		(aug6, false, true),
		(nov10, true, true),
	];
	for (mtime, from_v2, made) in cases {
		let up = upgrade_dated(
			quote,
			Some(i64::try_from(mtime).unwrap()),
			from_v2.then_some("2.0"),
			false,
		);
		let want = if made { fresh } else { quote };
		assert_eq!(
			(up.current, up.text.as_str()),
			(!made, want),
			"{mtime}, from_v2 {from_v2}"
		);
		std::fs::write(&f, quote).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime))
			.unwrap();
		drop(file);
		let up = upgrade_file(&f, from_v2.then_some("2.0"), false).unwrap();
		assert_eq!(up.current, !made, "file at {mtime}, from_v2 {from_v2}");
		assert_eq!(std::fs::read_to_string(&f).unwrap(), want);
		if made {
			let _ = std::fs::remove_file(&up.backup);
		}
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A file stamped beta1's `Format 3` names only a major, so `upgrade` finds
/// its format as the load does, with the mtime and the tells, and makes it
/// over by that format's steps. `3.0` settles it, and a pin's stamp is
/// ignored (2026120908123388). `from_v2` still takes the file as 2.x (2026111912330681). Same
/// rows in every runner.
#[test]
fn an_upgrade_reads_a_beta1_stamp_as_the_load_does() {
	let _id = test_id("dfh89");
	use std::time::{Duration, UNIX_EPOCH};
	let oct10 = 1791590400; // 2026-10-10, to 3.0-a37
	let nov10 = 1794268800; // 2026-11-10, every format
	let tab = "a: \"x\\ty\"\n";
	let beta = format!("{tab}##    Format   3\n");
	let made = with_stamp("a: \"x\u{25c9}TAB\u{25c9}y\"\n");
	// The text, the mtime, from_v2, and the text upgrade gives, which is the
	// input when it's current.
	let cases = [
		(beta.clone(), None, false, beta.clone()),
		(beta.clone(), Some(nov10), false, beta.clone()),
		(beta.clone(), Some(oct10), false, made.clone()),
		(beta.clone(), Some(oct10), true, beta.clone()),
		// A pin's stamp is ignored since 2026120908123388, so it no longer settles the format.
		// (
		// 	format!("{tab}## SHCL format 3.0-a37\n"),
		// 	None,
		// 	false,
		// 	made.clone(),
		// ),
		(with_stamp(tab), Some(oct10), false, with_stamp(tab)),
		(
			format!("{tab}##    Format   3.0\n"),
			Some(oct10),
			false,
			format!("{tab}##    Format   3.0\n"),
		),
		// A pin that rewrites nothing leaves the file as it was.
		(
			"a: 1\n##    Format   3\n".to_string(),
			Some(oct10),
			false,
			"a: 1\n##    Format   3\n".to_string(),
		),
		// A line the pin refused stays as typed, as on load.
		(
			"o: \"open\n##    Format   3\n".to_string(),
			Some(oct10),
			false,
			with_stamp("o: \"open\n"),
		),
	];
	for (text, mtime, from_v2, want) in &cases {
		let up = upgrade_dated(text, *mtime, from_v2.then_some("2.0"), false);
		assert_eq!(
			(up.current, up.text.as_str()),
			(want == text, want.as_str()),
			"{text:?} at {mtime:?}, from_v2 {from_v2}"
		);
	}
	let dir = std::env::temp_dir().join(format!("shcl-upbeta-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	for (mtime, want) in [(nov10, &beta), (oct10, &made)] {
		std::fs::write(&f, &beta).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(mtime.unsigned_abs()))
			.unwrap();
		drop(file);
		let up = upgrade_file(&f, None, false).unwrap();
		assert_eq!(up.current, want == &beta, "file at {mtime}");
		assert_eq!(
			&std::fs::read_to_string(&f).unwrap(),
			want,
			"file at {mtime}"
		);
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A file whose stamp, mtime and content disagree loads and upgrades by the
/// format `find_format` gives it, with the mtime pinned on the file. One
/// second or one line flips a row from one format's conversion to another's,
/// and where the read misses the writer, the file is kept as typed and an
/// error stays in it (2026112007272912). Same rows in every runner.
#[test]
fn a_file_whose_stamp_mtime_and_content_disagree_loads_and_upgrades_by_its_read() {
	let _id = test_id("dfj9k");
	use shcl::LoadOptions;
	use std::time::{Duration, UNIX_EPOCH};
	let dir = std::env::temp_dir().join(format!("shcl-disagree-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let sep1 = 1788220800; // 2026-09-01
	let oct10 = 1791590400; // 2026-10-10
	let nov20 = 1795132800; // 2026-11-20
	let y2020 = 1577836800; // before any format
	let ct = "a: 1, 2\nb: \"x\\ty\"\n";
	let tab = "b: \"x\\ty\"\n";
	let made = "a: [1, 2]\nb: \"x\u{25c9}TAB\u{25c9}y\"\n";
	let made_tab = "b: \"x\u{25c9}TAB\u{25c9}y\"\n";
	let f3 = "##    Format   3\n";
	let f30 = "##    Format   3.0\n";
	// The text, its mtime, what upgrade gives, which is the text when
	// current, and what the load keeps, with its errors.
	let cases: [(String, u64, Option<String>, String, &str); 11] = [
		// 2.0 by one second, so the escape reads 2 ways and upgrade
		// refuses, and from 3.0-1f8 on, a pin's escape. The load says so, and its save refuses (2026120219214186).
		(
			ct.into(),
			1790121599,
			None,
			format!("a: [1, 2]\n{tab}{STAMP_LINE}\n"),
			"E031@2",
		),
		(
			ct.into(),
			1790121600,
			Some(with_stamp(made)),
			with_stamp(made),
			"",
		),
		// A whole stamp beats the mtime and the tells. A 2.0 or pin stamp is ignored since 2026120908123388, so its rows are out.
		// (
		// 	format!("{ct}## SHCL format 2.0\n"),
		// 	nov20,
		// 	Some(with_stamp(made)),
		// 	with_stamp(made),
		// 	"",
		// ),
		(
			with_stamp(ct),
			sep1,
			Some(with_stamp(ct)),
			with_stamp(ct),
			"E026@1",
		),
		// (
		// 	"a:\n\t- x\n## SHCL format 2.0\n".into(),
		// 	nov20,
		// 	Some("a:\n\t- x\n## SHCL format 2.0\n".into()),
		// 	with_stamp("a:\n\t- x\n"),
		// 	"",
		// ),
		// (
		// 	"a: [1, 2]\n## SHCL format 3.0-a37\n".into(),
		// 	nov20,
		// 	Some("a: [1, 2]\n## SHCL format 3.0-a37\n".into()),
		// 	with_stamp("a: [1, 2]\n"),
		// 	"",
		// ),
		// A tie goes to 3.0, and one line more to 3.0-a37.
		(
			format!("{ct}c:\n\t- x\n"),
			nov20,
			Some(format!("{ct}c:\n\t- x\n")),
			with_stamp(&format!("{ct}c:\n\t- x\n")),
			"E026@1",
		),
		(
			format!("{ct}c:\n\t- x\nd: 3, 4\n"),
			nov20,
			Some(with_stamp(&format!("{made}c:\n\t- x\nd: [3, 4]\n"))),
			with_stamp(&format!("{made}c:\n\t- x\nd: [3, 4]\n")),
			"",
		),
		// beta1's stamp, then 3.0-a37 or 3.0-9ef by one second, and an mtime
		// older than the stamp, which is ignored.
		(
			format!("{tab}{f3}"),
			1791849599,
			Some(with_stamp(made_tab)),
			format!("{made_tab}{f30}"),
			"",
		),
		(
			format!("{tab}{f3}"),
			1791849600,
			Some(format!("{tab}{f3}")),
			format!("{tab}{f30}"),
			"",
		),
		(
			format!("{tab}{f3}"),
			sep1,
			Some(format!("{tab}{f3}")),
			format!("{tab}{f30}"),
			"",
		),
		// Brackets read as 3.0, so a tab 3.0-a37 wrote stays a backslash.
		(
			format!("a: [1, 2]\n{tab}"),
			nov20,
			Some(format!("a: [1, 2]\n{tab}")),
			with_stamp(&format!("a: [1, 2]\n{tab}")),
			"",
		),
		// An mtime before any format is ignored.
		(tab.into(), y2020, Some(tab.into()), with_stamp(tab), ""),
		(
			tab.into(),
			oct10,
			Some(with_stamp(made_tab)),
			with_stamp(made_tab),
			"",
		),
		// A Format 1 line is ignored since 2026120908123388, so its row is out.
		// (
		// 	"a: 1, 2\n##    Format   1\n".to_string(),
		// 	nov20,
		// 	Some(with_stamp("a: [1, 2]\n")),
		// 	format!("a: [1, 2]\n{f30}"),
		// 	"",
		// ),
	];
	let opts = LoadOptions {
		keep_lines: true,
		migrate: true,
		from: None,
	};
	for (i, (text, mtime, upgraded, loaded, errors)) in cases.iter().enumerate() {
		let at = Some(i64::try_from(*mtime).unwrap());
		let up = upgrade_dated(text, at, None, false);
		let want = upgraded.as_deref().unwrap_or(text);
		assert_eq!(
			(up.current, up.text.as_str()),
			(upgraded.as_deref() == Some(text.as_str()), want),
			"{text:?} at {mtime}"
		);
		let f = dir.join(format!("f{i}.shcl")).to_str().unwrap().to_string();
		std::fs::write(&f, text).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(*mtime))
			.unwrap();
		drop(file);
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		let got: Vec<String> = doc
			.diagnostics()
			.iter()
			.filter(|d| d.severity == shcl::Severity::Error)
			.map(|d| format!("{}@{}", d.code, d.line))
			.collect();
		// A line that reads 2 ways keeps the save from going.
		let saved = match errors.strip_prefix("E031@") {
			Some(line) => Err(shcl::SaveError::OldFormat {
				path: String::new(),
				line: line.parse().unwrap(),
			}),
			None => Ok(loaded.clone()),
		};
		assert_eq!(
			(doc.to_text_keep_lines().map(|t| t.0), got.join(" ")),
			(saved, errors.to_string()),
			"load of {text:?} at {mtime}"
		);
		// A text that reads 2 ways is refused, and the file stays.
		let up = upgrade_file(&f, None, false).map(|u| u.current);
		assert_eq!(
			(up.ok(), std::fs::read_to_string(&f).unwrap().as_str()),
			(upgraded.as_ref().map(|u| u == text), want),
			"upgrade_file of {text:?} at {mtime}"
		);
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// A caller's `from` names the format a file was written in, by a name in
/// `FORMAT_NAMES` or a major alone, in place of its stamp and what
/// `find_format` reads off it, in `upgrade` and the load. A name no format
/// has is refused, as `dfksh` checks. A file
/// stamped this format whole is what a told upgrade writes, so a second run
/// leaves it alone (2026111918111481). Same rows in every runner.
// migrate reads a caller's `from` as upgrade does, with no mtime, and takes
// that format's step. A format whose steps rewrite nothing leaves the text
// alone, and a name no format has is refused, as `dfksh` checks. A pin's
// rewrite names this format whole, so a second run with the same pin leaves
// it alone (2026111919213927). Same table in every runner.
#[test]
fn migrate_reads_from_as_upgrade_does() {
	let _id = test_id("dfhjc");
	let note = "##    Format   3.0\n##    Migrated from SHCL 2.x.\n";
	let sq = "b: 'C:\\temp'\n";
	let sq_made = format!("b: \"C:\u{25c9}TAB\u{25c9}emp\"\n{note}");
	let tab = "a: \"x\\ty\"\n";
	let tab_made = "a: \"x\u{25c9}TAB\u{25c9}y\"\n##    Format   3.0\n";
	// The text, from, and the text migrate gives, which is the input when
	// it's current.
	let cases: [(&str, &str, &str); 8] = [
		(sq, "2.0", &sq_made),
		(sq, "1", &sq_made),
		(sq, "3.0", sq),
		(sq, "3.0-9ef", sq),
		(tab, "3.0-a37", tab_made),
		(tab, "3.0-231", tab_made),
		(tab_made, "3.0-a37", tab_made),
		(&sq_made, "2.0", &sq_made),
	];
	for (text, from, want) in cases {
		let m = migrate(text, Some(from));
		assert_eq!(
			(m.current, m.text.as_str()),
			(want == text, want),
			"{text:?}, from {from}"
		);
	}
	assert_eq!(
		migrate_unstamped(tab, Some("3.0-a37")).text,
		"a: \"x\u{25c9}TAB\u{25c9}y\"\n"
	);
}

// migrate says when the migration couldn't finish, so a program that writes
// the version line itself after migrate_unstamped can leave it off: a raw
// block that never closes, or ambiguous pieces, which is when migrate leaves
// its own off (2026111014552300). Same rows in every runner.
#[test]
fn migrate_says_when_it_could_not_finish() {
	let _id = test_id("dfj8c");
	let open = "notes: ```\nnever closed\n";
	let closed = "notes: ```\nclosed\n```\n";
	let sq = "b: 'C:\\temp'\n";
	// The text, from, and whether the migration finishes.
	let cases: [(&str, Option<&str>, bool); 7] = [
		(open, Some("2.0"), false),
		(open, None, false),
		("p: a,b\n", None, false),
		(closed, Some("2.0"), true),
		(closed, None, true),
		(sq, Some("2.0"), true),
		(sq, Some("3.0"), true),
	];
	for (text, from, finishes) in cases {
		let bare = migrate_unstamped(text, from);
		let full = migrate(text, from);
		assert_eq!(
			(bare.unfinished, full.unfinished),
			(!finishes, !finishes),
			"{text:?}, from {from:?}"
		);
		assert_eq!(
			full.text.contains(FORMAT_LINE_HEAD),
			finishes && !full.current,
			"{text:?}, from {from:?}: {:?}",
			full.text
		);
	}
}

#[test]
fn a_caller_names_the_format_with_from() {
	let _id = test_id("dfhgc");
	use shcl::LoadOptions;
	use std::time::{Duration, UNIX_EPOCH};
	let oct10 = 1791590400; // 2026-10-10, to 3.0-a37
	let nov10 = 1794268800; // 2026-11-10, every format
	// An escape to 2.0, and text from 3.0-1f8 on.
	let sq = "b: 'C:\\temp'\n";
	let sq_made = with_stamp("b: \"C:\u{25c9}TAB\u{25c9}emp\"\n");
	// An escape to 3.0-a37, and text from 3.0-9ef on.
	let tab = "a: \"x\\ty\"\n";
	let tab_made = with_stamp("a: \"x\u{25c9}TAB\u{25c9}y\"\n");
	let pinned = format!("{tab}## SHCL format 3.0-9ef\n");
	// The text, the mtime, from, and the text upgrade gives, which is the
	// input when it's current.
	let cases: [(&str, i64, Option<&str>, &str); 13] = [
		(sq, nov10, None, sq),
		(sq, nov10, Some("2.0"), &sq_made),
		(sq, nov10, Some("1"), &sq_made),
		(sq, nov10, Some("3.0-a37"), sq),
		(tab, nov10, None, tab),
		(tab, nov10, Some("3.0-a37"), &tab_made),
		(tab, nov10, Some("3.0-231"), &tab_made),
		(tab, nov10, Some("3.0-9ef"), tab),
		(tab, oct10, None, &tab_made),
		(tab, oct10, Some("3.0"), tab),
		(&pinned, nov10, None, &pinned),
		(&pinned, nov10, Some("3.0-a37"), &tab_made),
		(&tab_made, nov10, Some("3.0-a37"), &tab_made),
	];
	for (text, mtime, from, want) in cases {
		let up = upgrade_dated(text, Some(mtime), from, false);
		assert_eq!(
			(up.current, up.text.as_str()),
			(want == text, want),
			"{text:?} at {mtime}, from {from:?}"
		);
	}
	assert!(upgrade_dated(&tab_made, Some(nov10), Some("2.0"), false).current);
	let dir = std::env::temp_dir().join(format!("shcl-from-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	for (from, want) in [
		(None, with_stamp(sq)),
		(Some("2.0"), sq_made.clone()),
		(Some("3.0-a37"), with_stamp(sq)),
		(Some("1.2"), with_stamp(sq)),
		(Some("4"), with_stamp(sq)),
	] {
		std::fs::write(&f, sq).unwrap();
		let file = std::fs::File::options().write(true).open(&f).unwrap();
		file.set_modified(UNIX_EPOCH + Duration::from_secs(nov10.unsigned_abs()))
			.unwrap();
		drop(file);
		let opts = LoadOptions {
			keep_lines: true,
			migrate: true,
			from,
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		assert_eq!(
			doc.to_text_keep_lines().map(|t| t.0),
			Ok(want),
			"load, from {from:?}"
		);
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// `from` takes a name in `FORMAT_NAMES` or the major of one alone, as
/// `known_format` says. Any other name converts nothing, and each call says
/// so: `bad_from` from the text calls, `BadFrom` from `upgrade_file`, which
/// writes nothing, and an `E030` at line 0 from a load with `migrate`, which
/// reads the file as it is (2026112108444603). Same rows in every runner.
#[test]
fn a_from_that_names_no_format_is_refused() {
	let _id = test_id("dfksh");
	use shcl::{FileStatus, LoadOptions, Severity, UpgradeError, known_format};
	for (name, format) in FORMAT_NAMES {
		let major = name.split('.').next().unwrap();
		assert!(
			known_format(name) && known_format(format) && known_format(major),
			"{name}"
		);
	}
	let text = "p: a,b\nq: \"C:\\new\"\n";
	let up = upgrade(text, Some("2.0"), false);
	assert!(!up.bad_from && !up.current && up.text != text);
	assert!(!migrate(text, Some("2")).bad_from);
	let dir = std::env::temp_dir().join(format!("shcl-bad-from-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	let f = dir.join("f.shcl").to_str().unwrap().to_string();
	std::fs::write(&f, text).unwrap();
	// Not "", which is no `from` in Go.
	for name in [
		"1.2", "2.0.0", "v2.0", "02", "3.1", "4", "3.0-zzz", " 2.0", "2.0\n",
	] {
		assert!(!known_format(name), "{name:?}");
		let up = upgrade_dated(text, Some(1794268800), Some(name), true);
		assert_eq!(
			(
				up.text.as_str(),
				up.current,
				up.bad_from,
				up.ambiguous,
				up.lost
			),
			(text, false, true, 0, 0),
			"upgrade, from {name:?}"
		);
		assert!(
			up.diagnostics.is_empty() && up.errors_left.is_empty(),
			"{name:?}"
		);
		assert!(upgrade(text, Some(name), false).bad_from, "{name:?}");
		for m in [
			migrate(text, Some(name)),
			migrate_unstamped(text, Some(name)),
		] {
			assert_eq!(
				(m.text.as_str(), m.current, m.bad_from, m.unfinished),
				(text, false, true, true),
				"migrate, from {name:?}"
			);
			assert_eq!((m.ambiguous, m.lost), (0, 0), "{name:?}");
		}
		match upgrade_file(&f, Some(name), false) {
			Err(UpgradeError::BadFrom { path, from }) => {
				assert_eq!((path, from.as_str()), (f.clone(), name))
			}
			other => panic!("upgrade_file, from {name:?}: {other:?}"),
		}
		assert_eq!(std::fs::read_to_string(&f).unwrap(), text);
		assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 1, "{name:?}");
		let opts = LoadOptions {
			keep_lines: false,
			migrate: true,
			from: Some(name),
		};
		let (doc, st) = Document::load_file_opts(&f, Strictness::Standard, &opts).unwrap();
		let (plain, _) = Document::load_file(&f);
		let first = &doc.diagnostics()[0];
		assert_eq!(
			(first.line, first.severity, first.code),
			(0, Severity::Error, "E030"),
			"load, from {name:?}"
		);
		let codes = |d: &[shcl::Diagnostic]| d.iter().map(|d| (d.line, d.code)).collect::<Vec<_>>();
		assert_eq!(
			codes(&doc.diagnostics()[1..]),
			codes(plain.diagnostics()),
			"{name:?}"
		);
		assert_eq!(st, FileStatus::HadErrors, "{name:?}");
		assert_eq!(doc.to_canonical(), plain.to_canonical(), "{name:?}");
		assert!(
			Document::load_file_opts(&f, Strictness::Strict, &opts).is_err(),
			"{name:?}"
		);
		let off = LoadOptions {
			migrate: false,
			..opts
		};
		let (doc, _) = Document::load_file_opts(&f, Strictness::Standard, &off).unwrap();
		assert!(
			doc.diagnostics().iter().all(|d| d.code != "E030"),
			"{name:?}"
		);
	}
	let _ = std::fs::remove_dir_all(&dir);
}

/// Every text a save writes names this format: a stamp is rewritten where it
/// is, with its own head, and a text with none gets one as its last line. A
/// newer format's stamp stays, and so does a kept text that ends in a raw
/// block left open, which has nowhere to put one. A merge leaves a layer's
/// stamp out and keeps the base's last. Same fixture in every runner.
#[test]
fn a_save_names_this_format() {
	let _id = test_id("dfe62");
	let s = STAMP_LINE;
	let f = FORMAT_LINE;
	let stamped = format!("a: 1\n{s}\n");
	for (text, canonical, kept) in [
		("", format!("{s}\n"), format!("{s}\n")),
		("a: 1\n", format!("a: 1\n{s}\n"), format!("a: 1\n{s}\n")),
		("a:  1", format!("a: 1\n{s}\n"), format!("a:  1\n{s}\n")),
		(
			"a: 1\r\nb: 2\r\n",
			format!("a: 1\nb: 2\n{s}\n"),
			format!("a: 1\r\nb: 2\r\n{s}\r\n"),
		),
		("a: 1\n\n", format!("a: 1\n{s}\n"), format!("a: 1\n\n{s}\n")),
		(
			"##    Format   3\na: 1\n",
			format!("{f}\na: 1\n"),
			format!("{f}\na: 1\n"),
		),
		// A 2.0 stamp is ignored since 2026120908123388.
		// (
		// 	"a: 1\n\t## SHCL format 2.0\n",
		// 	format!("a: 1\n\t{s}\n"),
		// 	format!("a: 1\n\t{s}\n"),
		// ),
		// A stamp shcl never wrote, as a pin's, stays as typed and the save adds this format's (2026120908123388).
		(
			"## SHCL format 3.0-a37\na: 1\n",
			format!("## SHCL format 3.0-a37\na: 1\n{s}\n"),
			format!("## SHCL format 3.0-a37\na: 1\n{s}\n"),
		),
		(
			stamped.as_str(),
			format!("a: 1\n{s}\n"),
			format!("a: 1\n{s}\n"),
		),
		(
			"a: 1\n## SHCL format 3.1\n",
			"a: 1\n## SHCL format 3.1\n".into(),
			"a: 1\n## SHCL format 3.1\n".into(),
		),
		(
			"a: 1\n##    Format   4\n",
			"a: 1\n##    Format   4\n".into(),
			"a: 1\n##    Format   4\n".into(),
		),
		(
			"a: ~~~\n\tx\n",
			format!("a:\n\t~~~\n\t\tx\n\t~~~\n{s}\n"),
			"a: ~~~\n\tx\n".into(),
		),
		(
			"a: ~~~\n\t##    Format   3\n\t~~~\n",
			format!("a:\n\t~~~\n\t##    Format   3\n\t~~~\n{s}\n"),
			format!("a: ~~~\n\t##    Format   3\n\t~~~\n{s}\n"),
		),
		// The parser reads past a carriage return before a Format line, so the
		// save does too, and keeps it (2026111809400100).
		(
			"a: 1\n\r##    Format   4\n",
			"a: 1\n##    Format   4\n".into(),
			"a: 1\n\r##    Format   4\n".into(),
		),
		(
			"a: 1\n\r##    Format   3\n",
			format!("a: 1\n{f}\n"),
			format!("a: 1\n\r{f}\n"),
		),
	] {
		let doc =
			Document::parse_keep_lines(text, Strictness::Standard).unwrap_or_else(|e| e.document);
		assert_eq!(doc.to_canonical(), canonical, "canonical {text:?}");
		// A newer format's text call refuses, as its save does
		// (2026111708542868); its canonical form still leaves the stamp.
		if doc.newer_format() {
			assert_eq!(
				doc.to_text_keep_lines(),
				Err(SaveError::TooNew {
					path: String::new()
				}),
				"kept {text:?}"
			);
		} else {
			assert_eq!(
				doc.to_text_keep_lines(),
				Ok((kept.clone(), true)),
				"kept {text:?}"
			);
			// Saved again, nothing changes.
			let back = Document::parse_keep_lines(&kept, Strictness::Standard)
				.unwrap_or_else(|e| e.document);
			assert_eq!(back.to_text_keep_lines().unwrap().0, kept, "again {text:?}");
		}
		assert_eq!(
			Document::parse(&canonical).to_canonical(),
			canonical,
			"again {text:?}"
		);
	}
	// A layer's stamp stays out of the merge, and the base's stays last.
	let mut doc = Document::parse(&format!("a: 1\n{s}\n"));
	doc.merge(&Document::parse(&format!("b: 2\n# end\n{s}\n")));
	assert_eq!(doc.to_canonical(), format!("a: 1\nb: 2\n# end\n{s}\n"));
	let mut doc = Document::parse("a: 1\n##    Format   3\n");
	doc.merge(&Document::parse(&format!("b: 2\n{s}\n")));
	assert_eq!(doc.to_canonical(), format!("a: 1\nb: 2\n{f}\n"));
}

/// A layer's Format line repeats the base's whatever format each names, so a
/// layer saved since and a base that wasn't merge to one line, at the top and
/// in the footer. Same fixture in every runner.
#[test]
fn a_merge_keeps_one_format_line() {
	let _id = test_id("dfe96");
	let f = FORMAT_LINE;
	let block =
		|n: &str| format!("\n##\n## This config file format is SHCL.\n##    Format   {n}\n##\n");
	for (base, layer, want) in [
		(
			format!("a: 1\n{}", block("3")),
			format!("b: 2\n{}", block("3.0")),
			format!("a: 1\nb: 2\n{}", block("3.0")),
		),
		(
			format!("a: 1\n{}", block("3.0")),
			format!("b: 2\n{}", block("3")),
			format!("a: 1\nb: 2\n{}", block("3.0")),
		),
		(
			"##    Format   3\n\na: 1\n".to_string(),
			format!("{f}\n\nb: 2\n"),
			format!("{f}\n\na: 1\n\nb: 2\n"),
		),
	] {
		let mut doc = Document::parse(&base);
		doc.merge(&Document::parse(&layer));
		assert_eq!(doc.to_canonical(), want, "{base:?} under {layer:?}");
	}
}

/// set_stacked on the first of 2 same-valued array siblings, when the second
/// has fields under it (an `E028` line), leaves the list in brackets, so the
/// text reloads with the same paths. Same fixture in every runner.
#[test]
fn set_stacked_beside_an_e028_line_keeps_its_fields() {
	let _id = test_id("dfya2");
	use shcl::SetStatus;
	let src = "dup: [v]\ndup: [v]\n\tx: 1\n\tq: 1\n";
	let mut d = Document::parse_keep_lines(src, Strictness::Standard).unwrap();
	assert_eq!(d.set_stacked("dup(0)", true), SetStatus::Ok);
	let want = d.paths();
	assert!(want.contains(&"dup.x".to_string()) && want.contains(&"dup.q".to_string()));
	let canon = d.to_canonical();
	assert_eq!(Document::parse(&canon).paths(), want, "{canon:?}");
	let (kept, _) = d.to_text_keep_lines().unwrap();
	assert_eq!(Document::parse(&kept).paths(), want, "{kept:?}");
	assert!(!canon.contains("dup:\n\t- v"), "{canon:?}");
}

/// set_stacked writes a list one `- ` item per line, later array setters keep
/// it, and off, an empty list, a merge and an empty binding of its name put it
/// in brackets. A path with no list changes nothing. Same fixture in every
/// runner.
#[test]
fn set_stacked_writes_the_list_stacked() {
	let _id = test_id("dftx7");
	use shcl::SetStatus;
	let mut d = Document::parse("state:\n\tfirst-run-done: true\n");
	let favs = [
		"/home/me/a long folder",
		"C:\\dir, with a comma",
		"x # not a comment",
		"[brackets]",
	];
	assert_eq!(d.set_string_array("state.favorites", &favs), SetStatus::Ok);
	assert_eq!(d.set_stacked("state.favorites", true), SetStatus::Ok);
	let t = d.to_canonical();
	assert_eq!(
		t,
		with_stamp(
			"state:\n\tfirst-run-done: true\n\tfavorites:\n\t\t- \"/home/me/a long folder\"\n\t\t- \"C:\\dir, with a comma\"\n\t\t- \"x # not a comment\"\n\t\t- \"[brackets]\"\n"
		)
	);
	let back = Document::parse(&t);
	assert_eq!(back.read_string_array("state.favorites").value, favs);
	assert_eq!(back.to_canonical(), t);
	// A later set keeps it stacked, one element and another type too.
	assert_eq!(d.set_int_array("state.favorites", &[80]), SetStatus::Ok);
	assert!(d.to_canonical().contains("\tfavorites:\n\t\t- 80\n"));
	assert_eq!(d.set_stacked("state.favorites", false), SetStatus::Ok);
	assert!(d.to_canonical().contains("\tfavorites: [80]\n"));
	// An empty list writes as [] either way, and the next set is in brackets.
	assert_eq!(d.set_stacked("state.favorites", true), SetStatus::Ok);
	assert_eq!(d.set_int_array("state.favorites", &[]), SetStatus::Ok);
	assert_eq!(d.set_stacked("state.favorites", true), SetStatus::Ok);
	assert_eq!(d.set_int_array("state.favorites", &[1, 2]), SetStatus::Ok);
	assert!(d.to_canonical().contains("\tfavorites: [1, 2]\n"));
	// No list there: Ok, and nothing changes. A wildcard is refused.
	let before = d.to_canonical();
	assert_eq!(d.set_stacked("state.first-run-done", true), SetStatus::Ok);
	assert_eq!(d.set_stacked("nope", true), SetStatus::Ok);
	assert!(!d.exists("nope"));
	assert_eq!(d.to_canonical(), before);
	assert_eq!(d.set_stacked("state(*)", true), SetStatus::Wildcard);
	// A list after an empty binding of its name stays in brackets.
	let mut e = Document::parse("a:\na: [1, 2]\nb: [3, 4]\nb:\n");
	assert_eq!(e.set_stacked("a(1)", true), SetStatus::Ok);
	assert_eq!(e.set_stacked("b(0)", true), SetStatus::Ok);
	let t = e.to_canonical();
	assert_eq!(t, with_stamp("a:\na: [1, 2]\nb:\n\t- 3\n\t- 4\nb:\n"));
	assert_eq!(Document::parse(&t).to_canonical(), t);
	// A merge puts it back in brackets, after an earlier merge too.
	let mut m = Document::parse("k: [1, 2]\n");
	m.merge(&Document::parse("j: 1\n"));
	assert_eq!(m.set_stacked("k", true), SetStatus::Ok);
	assert!(m.to_canonical().starts_with("k:\n\t- 1\n\t- 2\n"));
	m.merge(&Document::parse("j: 2\n"));
	assert!(m.to_canonical().starts_with("k: [1, 2]\n"));
	// Off for a list the file stacked: the comment among its items goes above.
	let mut s = Document::parse("k:\n\t- 1\n\t# note\n\t- 2\n");
	assert_eq!(s.set_stacked("k", false), SetStatus::Ok);
	assert_eq!(s.to_canonical(), with_stamp("# note\nk: [1, 2]\n"));
}
