// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

//! `upgrade` and `upgrade_file`: a file this version cannot load clean is
//! backed up under a timestamped name and written fresh, and a good one is
//! never touched. The backup's name reads the clock test_id pins.

mod common;

use common::test_id;
use shcl::{
	Document, GEN_BANNER, LoadOptions, Strictness, UpgradeError, WriteStatus, backup_file_name,
	migrate, migrate_unstamped, upgrade, upgrade_dated, upgrade_file, write_backup,
};

/// 2026-09-01, an mtime that leaves 2.0 the newest format. Without it, a text
/// with no tells reads as this format, which leaves its errors as typed
/// (2026111908444554).
const SEP1: i64 = 1788220800;

fn pin_mtime(file: &std::path::Path, secs: i64) {
	let f = std::fs::File::options().write(true).open(file).unwrap();
	f.set_modified(
		std::time::UNIX_EPOCH + std::time::Duration::from_secs(u64::try_from(secs).unwrap()),
	)
	.unwrap();
}

fn scratch(tag: &str) -> std::path::PathBuf {
	let dir = std::env::temp_dir().join(format!("shcl-upgrade-{}-{}", tag, std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(&dir).unwrap();
	dir
}

const V2_FILE: &str = "name: \"say \\\"hi\\\"\"\ntags: a, b\n\n#\n# This config file format is SHCL.\n# \"Simple Hierarchical Config Language\"\n#    Legal    SHCL is Copyright © 2026 Jim Collier. License: MIT. No warranty.\n#\n";

#[test]
fn upgrade_leaves_a_clean_or_stamped_file() {
	let _id = test_id("ddmhb");
	// a,b is one string now and an array under 2.x, but it loads clean, and
	// nothing says the file is 2.x.
	let clean = "a: 1\nb: x,y\n";
	let up = upgrade(clean, None, true);
	assert!(up.current && up.text == clean && up.diagnostics.is_empty());
	let up = upgrade(&stamped_comma_list(), Some("2.0"), true);
	assert!(up.current);
	// Old claim below, wrong since 2026101407100010: a beta Format 3 file that
	// loads with an error now converts with from_v2, so it isn't always
	// current. Don't uncomment. The new rule's test is
	// with_from_v2_a_stamped_file_with_an_error_is_taken_as_2x.
	// A beta build stamped the same Format line, so its errors are left too.
	// let beta = format!("tags: a, b\n\n{}", GEN_BANNER);
	// let up = upgrade(&beta, true);
	// assert!(up.current && up.text == beta && up.format == 3);
}

#[test]
fn with_from_v2_a_stamped_file_with_an_error_is_taken_as_2x() {
	let _id = test_id("ddy83");
	// The caller says a 2.x build wrote it, as a beta of 3.0 could have
	// (2026101407100010). The backup name keeps the format the line names.
	let beta = format!("tags: a, b\n\n{}", GEN_BANNER);
	let up = upgrade(&beta, Some("2.0"), true);
	assert!(!up.current && up.format == 3 && up.lost == 0);
	assert!(up.diagnostics.iter().any(|d| d.code == "E026"));
	assert_eq!(up.text, format!("tags: [a, b]\n\n{}", GEN_BANNER));
	// What it leaves loads clean, so the next start leaves it alone.
	assert!(upgrade(&up.text, Some("2.0"), true).current);
	// Without from_v2, or when it loads clean, nothing changes.
	let up = upgrade(&beta, None, true);
	assert!(up.current && up.text == beta);
	assert!(upgrade(&stamped_comma_list(), Some("2.0"), true).current);
	// Old claim below, wrong since 2026101515372401: a fresh text that would
	// keep an error is refused, not current, and names its lines. Don't
	// uncomment. The new rule's test is
	// from_v2_refuses_a_conversion_that_keeps_an_error.
	// Nor when the fresh text would keep an error, which the next start would
	// take as 2.x again.
	// let stuck = "a: 1\nb 2\n##    Format   3\n";
	// let up = upgrade(stuck, true);
	// assert!(up.current && up.text == stuck && up.diagnostics.is_empty());
	// A lone stamp at the top goes too.
	let up = upgrade(
		"##    Format   3\nname: x\nrange: 0, 100\n",
		Some("2.0"),
		true,
	);
	assert_eq!(
		up.text,
		format!("name: x\nrange: [0, 100]\n\n{}", GEN_BANNER)
	);
	// migrate keeps leaving it alone: its text can keep a line with an error,
	// and a second run would take that as 2.x again.
	let m = migrate(&beta, Some("2.0"));
	assert!(m.current && m.text == beta);
}

#[test]
fn from_v2_refuses_a_conversion_that_keeps_an_error() {
	let _id = test_id("de02t");
	// The next run with from_v2 would read the fresh text by 2.x rules again,
	// and the 2.x escape on line 1 would grow each time (2026101515372401).
	// So nothing is made, with a Format line or not.
	// Line 2 is a name 2.0 refused, whose block it didn't open, so it is the
	// line named first since 2026112913584407, and the fixed text mends it
	// too.
	let v2 = "\"k\u{25c9}Q\u{25c9}\": 1\n'C:\\': ~~~\n\tx\n\t~~~\nport: 8\u{3000}080\n";
	let up = upgrade(v2, Some("2.0"), true);
	assert!(!up.current && up.text == v2 && up.lost == 0);
	assert_eq!(up.errors_left, vec![2]);
	assert!(
		up.diagnostics
			.iter()
			.any(|d| d.code == "E025" && d.line == 5)
	);
	let stuck = "a: 1\nb 2\n##    Format   3\n";
	let up = upgrade(stuck, Some("2.0"), true);
	assert!(!up.current && up.text == stuck && up.errors_left == vec![2]);
	assert!(up.diagnostics.iter().any(|d| d.code == "E014"));
	// Without from_v2 a stamped file is current, and nothing would read the
	// fresh text as 2.x again.
	assert!(upgrade(stuck, None, true).current);
	// With the line fixed it converts, and the second run leaves it alone.
	let fixed = v2
		.replace("8\u{3000}080", "\"8\u{3000}080\"")
		.replace("'C:\\'", "'C:\\\\'");
	let up = upgrade(&fixed, Some("2.0"), true);
	assert!(!up.current && up.errors_left.is_empty());
	assert_eq!(Document::parse(&up.text).error_count(), 0);
	assert!(upgrade(&up.text, Some("2.0"), true).current);
	// upgrade_file writes nothing, no backup either.
	let dir = scratch("left");
	let file = dir.join("f.shcl");
	let path = file.to_str().unwrap();
	std::fs::write(&file, v2).unwrap();
	let got = upgrade_file(path, Some("2.0"), true).unwrap_err();
	assert_eq!(
		got,
		UpgradeError::ErrorsLeft {
			path: path.to_string(),
			lines: vec![2]
		}
	);
	assert!(got.to_string().ends_with(
		": line(s) 2 would still have an error once converted from 2.x; nothing written"
	));
	assert_eq!(std::fs::read_to_string(&file).unwrap(), v2);
	assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 1);
	let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn a_block_kept_at_the_top_names_this_format_too() {
	let _id = test_id("debk5");
	// The lone stamp comes off, and the block kept above the first field's
	// child named another format, which the fresh text then read as its own
	// (2026102309053667). Since 2026110312163203 the highest line decides,
	// so this file names format 4 and is left alone.
	let text =
		"a: 1\n##    Format   3\n##\n## This config file format is SHCL.\n##    Format   4\n   b\n";
	assert_eq!(shcl::format_version(text), Some(4));
	let up = upgrade(text, Some("2.0"), true);
	assert!(up.current && up.errors_left.is_empty() && up.ambiguous == 0);
	assert_eq!(up.text, text);
	// set_banner takes the same path.
	let mut doc = Document::parse(
		"a: 1\n##    Format   3\n##\n## This config file format is SHCL.\n##    Format   4\n   b: 2\n",
	);
	let _ = doc.set_banner(true);
	assert_eq!(shcl::format_version(&doc.to_canonical()), Some(3));
}

#[test]
fn upgrade_keeps_each_line_where_it_was() {
	let _id = test_id("dej58");
	// Blank lines and a raw block on its field's line stay put, so a line
	// number in the old file names the same line in the fresh one
	// (2026102620591101).
	let text = "\n\nt:\n\taliases: a, b\n\n\n\nu: ~~~\nraw\n~~~\nw: 2\n";
	for from_v2 in [true, false] {
		let up = upgrade(text, from_v2.then_some("2.0"), true);
		assert!(!up.current && up.errors_left.is_empty(), "{from_v2}");
		assert!(
			up.text
				.starts_with("\n\nt:\n\taliases: [a, b]\n\n\n\nu: ~~~\nraw\n~~~\nw: 2\n"),
			"{from_v2}: {:?}",
			up.text
		);
		assert!(upgrade(&up.text, None, true).current);
	}
}

fn stamped_comma_list() -> String {
	format!("p: a,b\n\n{}", GEN_BANNER)
}

#[test]
fn upgrade_from_v2_rewrites_a_clean_file_that_reads_differently() {
	let _id = test_id("ddmjf");
	// The caller says it is 2.x, where a,b was an array.
	let up = upgrade("p: a,b\n", Some("2.0"), true);
	assert!(!up.current && up.lost == 0 && up.diagnostics.is_empty());
	assert_eq!(up.text, format!("p: [a, b]\n\n{}", GEN_BANNER));
	// Nothing reads differently, so there is nothing to do.
	let same = "a: 1\nb: x\n";
	let up = upgrade(same, Some("2.0"), true);
	assert!(up.current && up.text == same);
}

// Taken out by 2026120908123388: a Format line naming an older format is ignored and kept as typed, so neither upgrade --from nor migrate rewrites it in place, and no H007 is given.
// #[test]
// fn an_older_format_line_becomes_this_one_in_place() {
// 	let _id = test_id("ddqrp");
// 	// Nothing else changes, so only the stamp does, and only with from_v2
// 	// (2026100717500017).
// 	let old = "port: 80\n##    Format   2\n";
// 	let up = upgrade(old, Some("2.0"), true);
// 	assert!(!up.current && up.format == 2 && up.lost == 0);
// 	assert_eq!(up.text, "port: 80\n##    Format   3.0\n");
// 	assert!(up.diagnostics.iter().any(|d| d.code == "H007"));
// 	assert!(upgrade(&up.text, Some("2.0"), true).current);
// 	let up = upgrade(old, None, true);
// 	assert!(up.current && up.text == old);
// 	// Indent, trailing blanks, line end and BOM stay as they were.
// 	let up = upgrade(
// 		"\u{feff}p: 1\r\n\t##    Format   1  \r\nq: 2",
// 		Some("2.0"),
// 		true,
// 	);
// 	assert_eq!(up.text, "\u{feff}p: 1\r\n\t##    Format   3.0  \r\nq: 2");
// 	// migrate writes its stamp there too, and adds one only to a file with
// 	// none (2026100916475300).
// 	assert_eq!(migrate(old, None).text, "port: 80\n##    Format   3.0\n");
// 	assert_eq!(
// 		migrate("x: a,b\n##    Format   2\ny: 1\n", None).text,
// 		"x: [a, b]\n##    Format   3.0\ny: 1\n##    Migrated from SHCL 2.x.\n"
// 	);
// 	assert_eq!(
// 		migrate("port: 80\n", None).text,
// 		"port: 80\n##    Format   3.0\n"
// 	);
// }

#[test]
fn a_format_line_at_the_top_goes_when_the_block_goes_on() {
	let _id = test_id("ddy7s");
	// The block names the format, so the file names one (2026101407100001).
	let up = upgrade("##    Format   2\nname: x\nq: a,b\n", Some("2.0"), true);
	assert_eq!(up.text, format!("name: x\nq: [a, b]\n\n{}", GEN_BANNER));
	let mut doc = Document::parse("##    Format   2\nname: x\n");
	assert_eq!(doc.set_banner(true), 1);
	assert_eq!(doc.to_canonical(), format!("name: x\n\n{}", GEN_BANNER));
	// Taking the block off leaves the top alone, as does putting one on over
	// a whole block there.
	// beta1's line, since an older format's is ignored (2026120908123388).
	let mut doc = Document::parse("##    Format   3\nname: x\n");
	assert_eq!(doc.set_banner(false), 0);
	assert_eq!(doc.to_canonical(), "##    Format   3.0\nname: x\n");
	let top = format!("{}name: x\n", GEN_BANNER);
	let mut doc = Document::parse(&top);
	assert_eq!(doc.set_banner(true), 0);
	assert_eq!(doc.to_canonical(), format!("{}\n{}", top, GEN_BANNER));
}

#[test]
fn a_stamp_goes_where_a_format_line_goes() {
	let _id = test_id("dfe3m");
	// The banner calls take a stamp as they take a Format line, and a kept
	// block's stamp names this format too.
	let kept = "##\n## This config file format is SHCL.\n";
	let cases = [
		(
			"## SHCL format 2.0\nname: x\n",
			true,
			1,
			format!("name: x\n\n{GEN_BANNER}"),
		),
		(
			"name: x\n## SHCL format 3.0\n",
			true,
			1,
			format!("name: x\n\n{GEN_BANNER}"),
		),
		(
			"name: x\n## SHCL format 3.0\n",
			false,
			1,
			"name: x\n## SHCL format 3.0\n".to_string(),
		),
		(
			&format!("{kept}## SHCL format 2.0\n##\nname: x\n"),
			true,
			0,
			format!("{kept}## SHCL format 3.0\n##\nname: x\n\n{GEN_BANNER}"),
		),
	];
	for (text, on, gone, want) in cases {
		let mut doc = Document::parse(text);
		assert_eq!(doc.set_banner(on), gone, "{text:?}");
		assert_eq!(doc.to_canonical(), want, "{text:?}");
	}
}

#[test]
fn banner_on_agrees_with_a_reload() {
	let _id = test_id("dffsw");
	// The save names this format on a Format line the document holds as
	// beta1's, so banner on reads the line the save writes, as a reload
	// does. A misplaced line under a field takes the block above it inside
	// that field, and that block comes off as one above a field does. A
	// beta1 block at the end that the save makes current stays.
	let under =
		"a: 1\nc: 1\n##\n## This config file format is SHCL.\n##    Format   3\n##\n a note\n";
	let line = "##    Format   3.0\n";
	let owner = "##    Owner    ops\n";
	let beta1 = format!(
		"a: 1\n\n{}",
		GEN_BANNER.replace(line, &format!("##    Format   3\n{owner}"))
	);
	let cases = [
		(
			under,
			true,
			1,
			format!("a: 1\nc: 1\n\ta note\n\n{GEN_BANNER}"),
		),
		(
			under,
			false,
			1,
			"a: 1\nc: 1\n\ta note\n## SHCL format 3.0\n".to_string(),
		),
		(
			&beta1,
			true,
			0,
			format!(
				"a: 1\n\n{}",
				GEN_BANNER.replace(line, &format!("{line}{owner}"))
			),
		),
	];
	for (text, on, gone, want) in cases {
		let mut doc = Document::parse(text);
		let mut back = Document::parse(&doc.to_canonical());
		for d in [&mut doc, &mut back] {
			assert_eq!(d.set_banner(on), gone, "{text:?} {on}");
			assert_eq!(d.to_canonical(), want, "{text:?} {on}");
		}
	}
}

#[test]
fn upgrade_writes_a_fresh_file_with_the_info_block() {
	let _id = test_id("ddmhc");
	// Dated, so it's found to be 2.0 rather than 3.0-a37, which reads the
	// comma list too and wrote no `#` block.
	let up = upgrade_dated(V2_FILE, Some(SEP1), None, true);
	assert!(!up.current && up.ambiguous == 0 && up.lost == 0);
	assert_eq!(up.format, 2);
	assert!(up.diagnostics.iter().any(|d| d.code == "E026"));
	// 2.x's block goes, links or none, and the one init writes takes its
	// place.
	// Old claim below, wrong since 2026101911300000: the value is the text
	// 2.x read, with the backslash pairs resolved. Don't uncomment.
	// let want = format!("name: 'say \\\"hi\\\"'\ntags: [a, b]\n\n{}", GEN_BANNER);
	let want = format!("name: 'say \"hi\"'\ntags: [a, b]\n\n{}", GEN_BANNER);
	assert_eq!(up.text, want);
	assert!(upgrade(&up.text, None, true).current);
}

#[test]
fn upgrade_refuses_text_that_reads_two_ways() {
	let _id = test_id("ddmhd");
	let text = "a: x,y\nb: \"q\n";
	let up = upgrade_dated(text, Some(SEP1), None, true);
	assert!(!up.current && up.ambiguous == 1 && up.text == text);
	let up = upgrade(text, Some("2.0"), true);
	assert!(up.ambiguous == 0 && up.text.starts_with("a: [x, y]\nb: '\"q'\n\n##\n"));
}

#[test]
fn a_comma_that_cuts_a_pair_in_2_waits_for_a_look() {
	let _id = test_id("dfshw");
	// 2.x split these at the comma, but nobody meant half a pair, so with
	// or without `from` nothing is written (2026111016205702).
	for text in [
		"query: `select a, b from t`\n",
		"k: sma(close, 10)\n",
		"k: f[a, b]\n",
		"k: {a, b}\n",
		"k: f(a, \"b\", c)\n",
		// With from, the lines around it aren't rewritten either.
		"a: x,y\nk: sma(close, 10)\n",
	] {
		let up = upgrade(text, Some("2.0"), true);
		assert!(
			!up.current && up.ambiguous == 1 && up.text == text,
			"{text:?}: {up:?}"
		);
		// Without, one that loads clean now is left as a good file.
		let up = upgrade_dated(text, Some(SEP1), None, true);
		assert!(
			(up.current || up.ambiguous >= 1) && up.text == text,
			"{text:?}: {up:?}"
		);
		let m = migrate_unstamped(text, Some("2.0"));
		assert!(
			m.ambiguous == 1 && m.unfinished && m.text == text,
			"{text:?}: {m:?}"
		);
	}
	// Whole pairs on each side, or no pair at all, split as 2.x read them.
	for text in [
		"k: `a`, `b`\n",
		"k: f(a), g(b)\n",
		"k: a), (b\n",
		"k: it`s, b\n",
	] {
		let m = migrate_unstamped(text, Some("2.0"));
		assert!(
			m.ambiguous == 0 && m.text.starts_with("k: [\""),
			"{text:?}: {m:?}"
		);
		let doc = Document::parse(&m.text);
		assert_eq!(doc.read_string_array("k").value.len(), 2, "{text:?}: {m:?}");
	}
}

/// A load that converts keeps the rest of the file converted and that line
/// as typed, since nothing is written (2026111016205702).
#[cfg_attr(miri, ignore = "reads a file, which Miri's isolation refuses")]
#[test]
fn a_load_converts_around_a_comma_that_cuts_a_pair() {
	let _id = test_id("dfsj7");
	let dir = scratch("cutpair");
	let f = dir.join("f.shcl");
	std::fs::write(&f, "a: x,y\nk: sma(close, 10)\n").unwrap();
	let opts = LoadOptions {
		keep_lines: false,
		migrate: true,
		from: Some("2.0"),
	};
	let (doc, _) =
		Document::load_file_opts(f.to_str().unwrap(), Strictness::Standard, &opts).unwrap();
	assert_eq!(doc.read_string_array("a").value, ["x", "y"]);
	// Kept as typed, which these rules refuse.
	assert!(
		doc.diagnostics()
			.iter()
			.any(|d| d.code == "E026" && d.line == 2)
	);
	let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn backup_name_puts_the_tag_before_the_extension() {
	let _id = test_id("ddmhe");
	let tag = "_backup_20261004-001500_format-v2";
	assert_eq!(backup_file_name("f.shcl", 2), format!("f{tag}.shcl"));
	assert_eq!(
		backup_file_name("a/b.c.shcl", 2),
		format!("a/b.c{tag}.shcl")
	);
	assert_eq!(backup_file_name(".shclrc", 2), format!(".shclrc{tag}"));
	assert_eq!(backup_file_name("d.x/f", 2), format!("d.x/f{tag}"));
	assert_eq!(
		backup_file_name("f.shcl", 3),
		"f_backup_20261004-001500_format-v3.shcl"
	);
}

#[test]
fn upgrade_file_backs_up_then_rewrites() {
	let _id = test_id("ddmhf");
	let dir = scratch("write");
	let file = dir.join("f.shcl");
	let path = file.to_str().unwrap();
	std::fs::write(&file, V2_FILE).unwrap();
	#[cfg(unix)]
	{
		use std::os::unix::fs::PermissionsExt;
		std::fs::set_permissions(&file, std::fs::Permissions::from_mode(0o640)).unwrap();
	}
	let up = upgrade_file(path, None, true).unwrap();
	let backup = dir.join("f_backup_20261004-001500_format-v2.shcl");
	assert_eq!(up.backup, backup.to_str().unwrap());
	assert_eq!(std::fs::read_to_string(&backup).unwrap(), V2_FILE);
	assert_eq!(std::fs::read_to_string(&file).unwrap(), up.text);
	#[cfg(unix)]
	{
		use std::os::unix::fs::PermissionsExt;
		let mode = std::fs::metadata(&backup).unwrap().permissions().mode();
		assert_eq!(mode & 0o7777, 0o640);
	}
	// The second start finds a current file and writes nothing.
	let again = upgrade_file(path, None, true).unwrap();
	assert!(again.current && again.backup.is_empty());
	assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 2);
	let _ = std::fs::remove_dir_all(&dir);
}

/// Without the info block, upgrade ends the text with the stamp, and an old
/// block comes off as `set_banner(false)` takes it. The text is current on
/// the next run, with `from_v2` or without (2026111814503025).
#[test]
fn upgrade_can_leave_the_info_block_off() {
	let _id = test_id("dffxa");
	for (text, from_v2, want) in [
		(
			V2_FILE,
			false,
			"name: 'say \"hi\"'\ntags: [a, b]\n## SHCL format 3.0\n",
		),
		("p: a,b\n", true, "p: [a, b]\n## SHCL format 3.0\n"),
		(
			"a: 1\r\nb: \"q\r\n",
			false,
			"a: 1\r\nb: '\"q'\r\n## SHCL format 3.0\r\n",
		),
	] {
		let up = upgrade_dated(text, Some(SEP1), from_v2.then_some("2.0"), false);
		assert!(!up.current, "{text:?}");
		assert_eq!(up.text, want, "{text:?}");
		assert!(upgrade(&up.text, None, false).current, "{text:?}");
		assert!(upgrade(&up.text, Some("2.0"), false).current, "{text:?}");
		// With the block, for the same file.
		let with = upgrade_dated(text, Some(SEP1), from_v2.then_some("2.0"), true).text;
		assert!(
			with.contains("## This config file format is SHCL."),
			"{with:?}"
		);
	}
	// upgrade_file writes the same text, and keeps the original.
	let dir = scratch("nobanner");
	let file = dir.join("f.shcl");
	let path = file.to_str().unwrap();
	std::fs::write(&file, V2_FILE).unwrap();
	let up = upgrade_file(path, None, false).unwrap();
	assert_eq!(
		std::fs::read_to_string(&file).unwrap(),
		upgrade(V2_FILE, None, false).text
	);
	assert_eq!(std::fs::read_to_string(&up.backup).unwrap(), V2_FILE);
	assert!(upgrade_file(path, None, false).unwrap().current);
	let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn upgrade_file_never_writes_over_a_backup() {
	let _id = test_id("ddmhg");
	let dir = scratch("taken");
	let file = dir.join("f.shcl");
	let path = file.to_str().unwrap();
	std::fs::write(&file, V2_FILE).unwrap();
	let backup = dir.join("f_backup_20261004-001500_format-v2.shcl");
	std::fs::write(&backup, "x\n").unwrap();
	let got = upgrade_file(path, None, true);
	assert_eq!(
		got.unwrap_err(),
		UpgradeError::BackupTaken(backup.to_str().unwrap().to_string())
	);
	assert_eq!(std::fs::read_to_string(&file).unwrap(), V2_FILE);
	assert_eq!(std::fs::read_to_string(&backup).unwrap(), "x\n");
	// Nothing at the path, and text that reads two ways, write nothing.
	let none = dir.join("none.shcl");
	assert!(matches!(
		upgrade_file(none.to_str().unwrap(), None, true),
		Err(UpgradeError::NotFound(_))
	));
	let amb = dir.join("amb.shcl");
	std::fs::write(&amb, "a: x,y\nb: \"q\n").unwrap();
	pin_mtime(&amb, SEP1);
	assert!(matches!(
		upgrade_file(amb.to_str().unwrap(), None, true),
		Err(UpgradeError::Ambiguous { count: 1, .. })
	));
	assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 3);
	let _ = std::fs::remove_dir_all(&dir);
}

/// The file and its text are both strings, and swapped they wrote a backup
/// named after the text and returned its name (2026101807501110).
#[test]
fn write_backup_refuses_a_swapped_file_and_text() {
	let _id = test_id("de4ba");
	let dir = scratch("swap");
	let file = dir.join("f.shcl").to_str().unwrap().to_string();
	// Read as a path the text names a spot in dir, so a backup made of it
	// would show there.
	let text = format!("{}/port: 80\nhost: x\n", dir.to_str().unwrap());
	let got = write_backup(&text, &file, 3);
	assert!(got.is_err(), "{got:?}");
	// A newline is no part of a windows name, so the create refuses it there.
	#[cfg(not(windows))]
	assert_eq!(got, Err(UpgradeError::NotFound(text.clone())));
	assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 0);
	let sub = dir.join("d");
	std::fs::create_dir(&sub).unwrap();
	match write_backup(sub.to_str().unwrap(), "x: 1\n", 3) {
		Err(UpgradeError::Io(e)) => assert_eq!(e.status, WriteStatus::IsDirectory),
		other => panic!("backup of a directory: {other:?}"),
	}
	let left: Vec<_> = std::fs::read_dir(&dir)
		.unwrap()
		.map(|e| e.unwrap().file_name())
		.collect();
	assert_eq!(left, vec![std::ffi::OsString::from("d")]);
	let _ = std::fs::remove_dir_all(&dir);
}
