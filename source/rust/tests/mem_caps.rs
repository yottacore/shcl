// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

// Allocation bounds the corpus cannot see: a capped parse must not hold what
// it is about to refuse. Its own test binary because the counting allocator
// is global to the process, and the other test files run in parallel.

mod common;

use common::test_id;
use std::alloc::{GlobalAlloc, Layout, System};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Mutex, MutexGuard};

struct Counting;
static IN_USE: AtomicUsize = AtomicUsize::new(0);
static PEAK: AtomicUsize = AtomicUsize::new(0);

fn note(delta: isize) {
	let now = if delta >= 0 {
		IN_USE.fetch_add(delta as usize, Ordering::Relaxed) + delta as usize
	} else {
		IN_USE.fetch_sub((-delta) as usize, Ordering::Relaxed) - (-delta) as usize
	};
	PEAK.fetch_max(now, Ordering::Relaxed);
}

// SAFETY: every call goes straight to System, with only a counter on the side.
unsafe impl GlobalAlloc for Counting {
	unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
		note(layout.size() as isize);
		ALLOCS.fetch_add(1, Ordering::Relaxed);
		// SAFETY: the caller keeps GlobalAlloc's contract, passed on as is.
		unsafe { System.alloc(layout) }
	}
	unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
		note(-(layout.size() as isize));
		// SAFETY: the caller keeps GlobalAlloc's contract, passed on as is.
		unsafe { System.dealloc(ptr, layout) }
	}
	unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
		note(new_size as isize - layout.size() as isize);
		// SAFETY: the caller keeps GlobalAlloc's contract, passed on as is.
		unsafe { System.realloc(ptr, layout, new_size) }
	}
}

#[global_allocator]
static GLOBAL: Counting = Counting;

static ALLOCS: AtomicUsize = AtomicUsize::new(0);

// One test at a time, and one lock for all of them: the harness runs the tests
// in this file on threads, and the counters are global. A test takes its turn
// before it builds its input, or the build counts into whichever measurement
// is running beside it (2026101308163572).
static ONE_AT_A_TIME: Mutex<()> = Mutex::new(());

type Turn = MutexGuard<'static, ()>;

fn my_turn() -> Turn {
	// A failed test poisons the lock. The rest still measure fine.
	ONE_AT_A_TIME.lock().unwrap_or_else(|e| e.into_inner())
}

/// Allocation calls made while f runs. The path scan used to build and free two
/// strings per segment per line, which no timing threshold could catch: it is a
/// few percent of a parse and inside the noise of any machine.
/// The harness's own threads still allocate now and then, so a single reading
/// can only come out too high. The same call repeated is deterministic, so the
/// lowest of several is the real figure.
fn allocs_during(_turn: &Turn, mut f: impl FnMut()) -> usize {
	let mut best = usize::MAX;
	for _ in 0..5 {
		let start = ALLOCS.load(Ordering::Relaxed);
		f();
		best = best.min(ALLOCS.load(Ordering::Relaxed) - start);
	}
	best
}

// The race only shows when the harness happens to run 2 of these side by side,
// so no run of the tests proves the order. Read it from the source instead:
// every test here opens on its ID and then its turn, before anything else.
#[test]
fn every_test_takes_its_turn_first() {
	let _id = test_id("de1a9");
	let _turn = my_turn();
	let src = include_str!("mem_caps.rs");
	let mut tests = 0;
	let mut late = Vec::new();
	for chunk in src.split("#[test]\n").skip(1) {
		let mut body = chunk
			.lines()
			.map(str::trim)
			.filter(|l| !l.is_empty() && !l.starts_with("//"));
		let name = body.next().unwrap_or("");
		tests += 1;
		let id = body.next().unwrap_or("");
		let turn = body.next().unwrap_or("");
		let took_turn = turn.starts_with("let ") && turn.ends_with("= my_turn();");
		if !id.starts_with("let _id = test_id(") || !took_turn {
			late.push(name);
		}
	}
	assert!(
		tests >= 4,
		"found {tests} tests in mem_caps.rs; has the #[test] line changed?"
	);
	assert!(
		late.is_empty(),
		"these take their turn after doing something else first: {late:?}"
	);
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn a_plain_name_costs_the_scan_nothing() {
	let _id = test_id("dc483");
	let turn = my_turn();
	use shcl::{Document, Strictness};
	// Same document twice over, once with one segment a line and once with
	// four. The extra segments add no extra text, so anything the count
	// gains is the scan allocating per segment.
	let lines = 2_000;
	let flat: String = (0..lines).map(|i| format!("k{}: v\n", i)).collect();
	let deep: String = (0..lines).map(|i| format!("a.b.c.k{}: v\n", i)).collect();
	let one = allocs_during(&turn, || {
		Document::parse_with(&flat, Strictness::Standard).unwrap();
	});
	let four = allocs_during(&turn, || {
		Document::parse_with(&deep, Strictness::Standard).unwrap();
	});
	// Three more segments a line. What is left is the segment vector growing to
	// hold them, about one allocation per extra segment; the scan used to add
	// two more on top of that, for the resolved and the folded spelling.
	let extra = four.saturating_sub(one);
	assert!(
		extra < lines * 3 * 2,
		"the path scan allocates per segment: {} allocations for {} lines of four segments against {} for one",
		four,
		lines,
		one
	);
}

/// Peak bytes held above the starting point while f runs: what the call
/// needed at its worst, not what it touched in total.
fn peak_during(_turn: &Turn, f: impl FnOnce()) -> usize {
	let start = IN_USE.load(Ordering::Relaxed);
	PEAK.store(start, Ordering::Relaxed);
	f();
	PEAK.load(Ordering::Relaxed) - start
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn comment_and_kept_lines_count_against_the_node_cap() {
	let _id = test_id("df007");
	let turn = my_turn();
	use shcl::{Document, Strictness};
	// A file of comment lines and kept lines builds no node, so the node cap
	// never fired and each line was held: 100 times the file at 4 MB. Set
	// against the same number of field lines, which stop at the cap and
	// cost only the per-line split.
	let lines = 200_000;
	let held: String = (0..lines)
		.map(|i| {
			if i % 2 == 0 {
				"# a comment line\n"
			} else {
				"kept line\n"
			}
		})
		.collect();
	let fields: String = (0..lines).map(|i| format!("k{i}: 1\n")).collect();
	let cap = 1_000;
	let base = peak_during(&turn, || {
		Document::parse_limited(&fields, Strictness::Standard, cap, 0, 0).unwrap();
	});
	let (mut at, mut lost) = (Vec::new(), 0);
	let capped = peak_during(&turn, || {
		let doc = Document::parse_limited(&held, Strictness::Standard, cap, 0, 0).unwrap();
		at = doc
			.diagnostics()
			.iter()
			.filter(|d| d.code == "E020")
			.map(|d| d.line)
			.collect();
		lost = doc.lost_count();
	});
	assert!(
		capped < base * 2,
		"a capped parse held its comment and kept lines: {capped} bytes against {base} for as many field lines"
	);
	assert_eq!(at, vec![cap + 2], "E020 goes on the first line not parsed");
	assert_eq!(lost, lines - cap - 1);
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn element_cap_bounds_the_parse() {
	let _id = test_id("dc25e");
	let turn = my_turn();
	use shcl::{Document, Strictness};
	let text = format!("arr: [{}1]\nok: 5\n", "1, ".repeat(200_000));
	let capped = peak_during(&turn, || {
		let doc = Document::parse_limited(&text, Strictness::Standard, 0, 8, 0).unwrap();
		assert_eq!(doc.lost_count(), 1);
		assert_eq!(doc.get_int("ok"), Ok(5));
	});
	// The refused line used to be built in full first (48x the text), so the
	// cap saved nothing. What a capped parse holds is the text and its lines.
	assert!(
		capped < text.len() * 8,
		"a capped parse held the array it refused: {capped} bytes for {} of text",
		text.len()
	);
}

#[cfg_attr(
	miri,
	ignore = "200k refused lines never finish under Miri (2026102106592600)"
)]
#[test]
fn diagnostic_cap_bounds_the_parse() {
	let _id = test_id("dc26v");
	let turn = my_turn();
	use shcl::{Document, Strictness};
	// The stacked spelling refuses each element line past the cap on its own,
	// and every refusal is a diagnostic: with the element cap alone, 200k
	// refused lines cost more than the elements they refused. The diagnostic
	// cap is what bounds that.
	let text = format!("arr:\n{}", "\t- 1\n".repeat(200_000));
	let capped = peak_during(&turn, || {
		let doc = Document::parse_limited(&text, Strictness::Standard, 0, 8, 100).unwrap();
		assert_eq!(doc.diagnostics().len(), 101);
		assert_eq!(doc.lost_count(), 200_000 - 8);
	});
	assert!(
		capped < text.len() * 8,
		"a diagnostic-capped parse held its unlisted diagnostics: {capped} bytes for {} of text",
		text.len()
	);
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn blank_lines_cost_one_list_of_lines() {
	let _id = test_id("dfrg6");
	let turn = my_turn();
	use shcl::{Document, Strictness};
	// No cap counts a blank line, so the parse walks them all. What it holds
	// for each is its place in the list of lines, 16 bytes, which a 1-byte
	// line makes 16 times the file. That list was held twice, and grown by
	// doubling, for 32 to 48 times (2026110707441368). Under a stamp, as a
	// saved file has one, since the stamp's reading walks the lines too.
	let text = format!("## SHCL format 3.0\n{}", "\n".repeat(200_000));
	let capped = peak_during(&turn, || {
		Document::parse_limited(&text, Strictness::Standard, 1_000, 1_000, 100).unwrap();
	});
	assert!(
		capped < text.len() * 20,
		"a capped parse of blank lines held {capped} bytes for {} of text",
		text.len()
	);
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn field_reads_build_only_their_paths() {
	let _id = test_id("dgp81");
	let turn = my_turn();
	use shcl::{Document, Status, Strictness};
	use std::collections::HashSet;
	// A field list read built every node's path to pick the few it names, and
	// a path is its parent's plus one segment, so a long name with many
	// children cost the children times the name: 2 GB for one value of a 1 MB
	// file (2026121521013629). Here 100 MB against a bound of 8 times the
	// text. Beside it, the property the paths keep: each instance path reads
	// back one field with that path, and the child lists cover every field
	// once. Same fixture in every runner.
	let (name_len, kids) = (100_000, 1_000);
	let long = "p".repeat(name_len);
	let mut text = format!("top: 1\n{long}:\n");
	for i in 0..kids {
		text.push_str(&format!("\tv{i}: 1\n"));
	}
	let doc = Document::parse_limited(&text, Strictness::Standard, kids + 10, 16, 100).unwrap();
	let deep = format!("{long}.v999");
	for (what, path, child, want) in [
		("one top-level value", "top", false, "top"),
		(
			"one value under the long name",
			deep.as_str(),
			false,
			deep.as_str(),
		),
		("the top level's children", "", true, "top"),
	] {
		let mut got = None;
		let cost = peak_during(&turn, || {
			got = Some(if child {
				doc.read_child_fields(path)
			} else {
				doc.read_fields(path)
			});
		});
		let r = got.unwrap();
		assert!(
			r.status == Status::Good && r.value.first().is_some_and(|f| f.path == want),
			"{what}: {:?} {} field(s)",
			r.status,
			r.value.len()
		);
		assert!(
			cost <= text.len() * 8,
			"{what} held {cost} bytes on {} of text",
			text.len()
		);
	}
	let prop = Document::parse(
		"a: 1\na: 2\n\"x y\":\n\tb: 1\n\tb:\n\t\tc: 3\n\t\tc: 4\n\td: 4\nblk:\n\tk: 1\nblk:\n\tk: 2\n\tk: 3\nq.r: 5\n",
	);
	let all = prop.fields();
	let paths = prop.instance_paths();
	assert!(
		all.len() >= 10 && paths.len() == all.len(),
		"{} fields, {} paths",
		all.len(),
		paths.len()
	);
	for (p, f) in paths.iter().zip(&all) {
		let r = prop.read_fields(p);
		assert!(
			r.status == Status::Good && r.value == [f.clone()],
			"{p:?} reads back as {:?} {:?}",
			r.status,
			r.value
		);
	}
	let known: HashSet<&String> = paths.iter().collect();
	let mut listed = prop.read_child_fields("").value.len();
	for f in &all {
		for c in prop.read_child_fields(&f.path).value {
			assert!(
				known.contains(&c.path),
				"child {:?} of {:?} is not an instance path",
				c.path,
				f.path
			);
			listed += 1;
		}
	}
	assert_eq!(
		listed,
		all.len(),
		"the child lists name {listed} fields of {}",
		all.len()
	);
}

#[cfg_attr(
	all(miri, not(shcl_miri_all)),
	ignore = "slow under Miri; --miri-all runs it"
)]
#[test]
fn unknown_field_messages_cut_a_long_path() {
	let _id = test_id("dgp90");
	let turn = my_turn();
	use shcl::Document;
	// Each V001 message held the field's whole path, so every unknown child
	// of a long name copied the name: 100 MB of messages here, and 50 GB for
	// a 1.3 MB file (2026121521425694). A path past 200 characters is cut in
	// the middle, with its length after it, as a long value is. Same fixture
	// in every runner.
	let (name_len, kids) = (100_000, 1_000);
	let long = "p".repeat(name_len);
	let mut text = format!("top: 1\n{long}:\n");
	for i in 0..kids {
		text.push_str(&format!("\tv{i}: 1\n"));
	}
	let (q198, q199) = ("q".repeat(198), "q".repeat(199));
	text.push_str(&format!("{q198}:\n\tr: 1\n{q199}:\n\tr: 1\n"));
	let doc = Document::parse(&text);
	let schema = Document::parse("field: \"*\"\n");
	let mut got = Vec::new();
	let cost = peak_during(&turn, || got = doc.validate(&schema));
	let msgs: Vec<&str> = got
		.iter()
		.filter(|d| d.code == "V001")
		.map(|d| d.message.as_str())
		.collect();
	assert_eq!(msgs.len(), kids + 2, "{} V001 of {}", msgs.len(), got.len());
	assert_eq!(
		msgs[0],
		format!(
			"unknown field '{}...{}.v0' (100003 chars)",
			"p".repeat(100),
			"p".repeat(97)
		)
	);
	assert_eq!(msgs[kids], format!("unknown field '{q198}.r'"));
	assert_eq!(
		msgs[kids + 1],
		format!(
			"unknown field '{}...{}.r' (201 chars)",
			"q".repeat(100),
			"q".repeat(98)
		)
	);
	let total: usize = msgs.iter().map(|m| m.len()).sum();
	assert!(
		total <= text.len() * 4,
		"{total} bytes of V001 messages on {} of text",
		text.len()
	);
	assert!(
		cost <= text.len() * 16,
		"validation held {cost} bytes on {} of text",
		text.len()
	);
}
