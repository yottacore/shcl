#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

# Conformance-corpus runner for the Python binding. Same corpus every shipped
# binding must pass; column meanings live in project/conformance/README.md. Plain
# stdlib (no pytest) so cicd runs it with a bare python3. Exit nonzero on any miss.

import ast
import collections
import contextlib
import decimal
import enum
import errno
import gc
import math
import os
import re
import stat
import sys
import tempfile
import time
import tracemalloc
import types
from pathlib import Path
from typing import Any, Optional
from unittest import mock

_HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, os.path.dirname(_HERE))            # source/python (the lib)
import shcl  # noqa: E402

_REPO = os.path.dirname(os.path.dirname(os.path.dirname(_HERE)))   # github/
CORPUS = os.path.join(_REPO, "project", "conformance")
## Every test runs on this clock, set once before the first. A setter's note
## and a backup's name read it, and two of them made a second apart differ. A
## test that needs the real clock calls shcl._local_clock.
TEST_CLOCK = "2026-10-04 00:15:00 -420 PDT"


def with_stamp(s: str) -> str:
	"""What a save writes for `s`, which names no format."""
	return s + shcl.STAMP_LINE + "\n"


def v2_from(on: bool) -> Optional[str]:
	"""from_ for what was from_v2: 2.0 when on."""
	return "2.0" if on else None


def tidy_stamp(t: str) -> str:
	"""A blank line a save that keeps lines kept above an added stamp is one
	the canonical form drops."""
	return t.replace("\n\n" + shcl.STAMP_LINE + "\n", "\n" + shcl.STAMP_LINE + "\n")


def keep_text(doc):
	"""to_text_keep_lines(), or None for a document from a newer format, whose
	text call refuses as its save does."""
	try:
		t = doc.to_text_keep_lines()
	except shcl.SaveTooNew as e:
		if not doc.newer_format() or str(e.path) != "":
			raise
		return None
	if doc.newer_format():
		raise SystemExit("a newer format's text call gave text")
	return t


def only_the_stamp_differs(text: str, saved: str) -> bool:
	"""`saved` is `text` with the stamp a save writes: the same text, when it
	names this format, a newer one, or ends in a raw block left open, or one
	stamp line rewritten in place, or STAMP_LINE added as the last line."""
	if saved == text:
		return True
	eol = "\r\n" if "\r\n" in text else "\n"
	if saved.startswith(text):
		tail = saved[len(text):]
		if text and not text.endswith("\n"):
			if not tail.startswith(eol):
				return False
			tail = tail[len(eol):]
		return tail == shcl.STAMP_LINE + eol
	a, b = text.split("\n"), saved.split("\n")
	diff = [i for i in range(min(len(a), len(b))) if a[i] != b[i]]
	return (
		len(a) == len(b)
		and len(diff) == 1
		and a[diff[0]].lstrip(" \t").startswith((shcl.FORMAT_LINE_HEAD, shcl.STAMP_HEAD))
		and b[diff[0]].lstrip(" \t").startswith((shcl.FORMAT_LINE, shcl.STAMP_LINE))
	)

## One status line per test, with its test ID, for the pipeline's console. A
## marker opens a test and closes the one before it. A test fails on an exit
## while it is open, or on a failure added to FAILS since it opened.
FAILS: list[str] = []
_open: dict[str, Any] = {}
## The corpus cases while their dimensions run, and where their failures start.
_corpus: dict[str, Any] = {}


def test_line(status: str, tid: str, name: str) -> None:
	print(f"{status:<4} {tid} python {name}", flush=True)


def test_id_end(status: Optional[str] = None) -> None:
	if not _open:
		return
	if status is None:
		status = "FAIL" if len(FAILS) > _open["fails"] else _open["status"]
	test_line(status, _open["tid"], _open["name"])
	_open.clear()


def test_id(tid: str, name: str) -> None:
	test_id_end()
	_open.update(tid=tid, name=name, status="PASS", fails=len(FAILS))


def test_skip() -> None:
	if _open:
		_open["status"] = "SKIP"


## A ResourceWarning goes off in a destructor, where no exception can get out,
## so -W error alone only prints it. This fails the test that was open.
def _unraisable(u: Any) -> None:
	FAILS.append(f"unraisable in {u.object!r}: {u.exc_type.__name__}: {u.exc_value}")
	sys.__unraisablehook__(u)


def corpus_lines(abort: str = "") -> None:
	## A case failed when a failure message names it first. After an exit part
	## way through, only the cases known to fail get a line: the rest did not
	## all run.
	cases, start = _corpus["cases"], _corpus["start"]
	_corpus.clear()
	named = FAILS[start:] + ([abort] if abort else [])
	for case in cases:
		bad = any(f.startswith(case["name"] + ": ") for f in named)
		if bad or not abort:
			test_line("FAIL" if bad else "PASS", case["id"], "corpus/" + case["name"])


def tsv_escape(s):
	return s.replace("\n", "\\n").replace("\t", "\\t")


def parse_level(s):
	if s in (None, "", "standard"):
		return shcl.Strictness.Standard
	if s == "loose":
		return shcl.Strictness.Loose
	if s == "strict":
		return shcl.Strictness.Strict
	raise SystemExit(f"unknown level '{s}' in reads.tsv")


def load_cases():
	cases = []
	for name in sorted(os.listdir(CORPUS)):
		d = os.path.join(CORPUS, name)
		if not os.path.isdir(d):
			continue
		# A case directory with no input.shcl is a mistake, not a non-case: it
		# used to be skipped without a word while check-docs still wanted its
		# README note, so the case read as present and asserted nothing.
		inp = os.path.join(d, "input.shcl")
		if not os.path.exists(inp):
			raise SystemExit(f"{name}: missing input.shcl")
		# Its test ID. A synthetic corpus built for a gate may have none.
		tid = _text_or_none(os.path.join(d, "test-id"))
		case = {
			"name": name,
			"id": tid.strip() if tid else "-----",
			"input": _read(inp),
			"expected": _read(os.path.join(d, "expected.shcl")),
			"reads": _read(os.path.join(d, "reads.tsv")),
			"expected_diags": _read(os.path.join(d, "expected-diags.txt")),
			"write_ops": None,
			"expected_write": None,
			"expected_keep": None,
			"write_bad_ops": None,
		}
		# write.ops, expected-write.shcl and expected-keep.shcl come together.
		ops = os.path.join(d, "write.ops")
		if os.path.exists(ops):
			case["write_ops"] = _read(ops)
			case["expected_write"] = _read(os.path.join(d, "expected-write.shcl"))
			case["expected_keep"] = _read(os.path.join(d, "expected-keep.shcl"))
		elif os.path.exists(os.path.join(d, "expected-keep.shcl")):
			raise SystemExit(f"{name}: expected-keep.shcl without write.ops")
		bad = os.path.join(d, "write-bad.ops")
		if os.path.exists(bad):
			case["write_bad_ops"] = _read(bad)
		case["schema"] = None
		case["expected_validate"] = None
		sch = os.path.join(d, "schema.shcl")
		if os.path.exists(sch):
			case["schema"] = _read(sch)
			case["expected_validate"] = _read(os.path.join(d, "expected-validate.txt"))
		case["layers"] = []
		case["merge_sets"] = ""
		case["expected_merged"] = None
		em = os.path.join(d, "expected-merged.shcl")
		if os.path.exists(em):
			# Layer files: every layer*.shcl, in filename (= priority) order.
			for n in sorted(os.listdir(d)):
				if n.startswith("layer") and n.endswith(".shcl"):
					case["layers"].append(_read(os.path.join(d, n)))
			ms = os.path.join(d, "merge.sets")
			if os.path.exists(ms):
				case["merge_sets"] = _read(ms)
			case["expected_merged"] = _read(em)
		case["init_schema"] = None
		case["expected_init"] = None
		isch = os.path.join(d, "init-schema.shcl")
		if os.path.exists(isch):
			case["init_schema"] = _read(isch)
			case["expected_init"] = _read(os.path.join(d, "expected-init.shcl"))
		case["expected_migrate"] = None
		case["expected_migrate_diags"] = None
		emig = os.path.join(d, "expected-migrate.shcl")
		emigd = os.path.join(d, "expected-migrate-diags.txt")
		if os.path.exists(emig) != os.path.exists(emigd):
			raise SystemExit(f"{name}: expected-migrate.shcl and expected-migrate-diags.txt must come as a pair")
		if os.path.exists(emig):
			case["expected_migrate"] = _read(emig)
			case["expected_migrate_diags"] = _read(emigd)
		cases.append(case)
	if not cases:
		raise SystemExit(f"no corpus cases found under {CORPUS}")
	return cases


def _read(path):
	with open(path, "rb") as f:
		return f.read().decode("utf-8")


def _diag_text(text):
	"""The load diagnostics of `text` at Standard, written the way `check`
	prints them: one line per diagnostic, then the summary."""
	diags = shcl.Document.parse(text).diagnostics()
	got = ""
	errors = 0
	for d in diags:
		got += f"line {d.line}: {d.severity.name}: {d.code}\n"
		if d.severity == shcl.Severity.Error:
			errors += 1
	if errors > 0:
		got += f"failed: {len(diags)} diagnostic(s), {errors} error(s)\n"
	else:
		got += f"ok ({len(diags)} diagnostic(s))\n"
	return got


def _stamped_in_place(text: str, line: int) -> Optional[str]:
	"""The text with line `line` naming this format, indent and line end kept,
	when that reads as the file's stamp. migrate writes its stamp there when
	the input names an older format on that line (2026100916475300)."""
	bom = "\ufeff" if text.startswith("\ufeff") else ""
	lines = text[len(bom):].split("\n")
	if not 0 < line <= len(lines):
		return None
	was = lines[line - 1]
	indent = len(was) - len(was.lstrip(" \t"))
	body = was[indent:].rstrip(" \t\r")
	lines[line - 1] = was[:indent] + shcl.FORMAT_LINE + was[indent + len(body):]
	out = bom + "\n".join(lines)
	now = shcl.read_format_version(out)
	if now.status is not shcl.Status.Good or now.value != shcl.FORMAT_MAJOR or now.line != line:
		return None
	return out


def scalar_read(doc, kind, query):
	# Returns (value_string, status, slot_statuses).
	if kind == "int":
		r = doc.read_int(query)
		return str(r.value), r.status, r.slots
	if kind == "float":
		r = doc.read_float(query)
		return shcl.format_float(r.value), r.status, r.slots
	if kind == "bool":
		r = doc.read_bool(query)
		return ("true" if r.value else "false"), r.status, r.slots
	if kind == "datetime":
		r = doc.read_datetime(query)
		return str(r.value), r.status, r.slots
	if kind == "string":
		r = doc.read_string(query)
		return tsv_escape(r.value), r.status, r.slots
	if kind == "raw":
		r = doc.read_raw(query)
		return tsv_escape(r.value), r.status, r.slots
	if kind == "rawinfo":
		r = doc.read_raw_info(query)
		return tsv_escape(r.value), r.status, r.slots
	if kind == "int[]":
		r = doc.read_int_array(query)
		return "|".join(str(v) for v in r.value), r.status, r.slots
	if kind == "float[]":
		r = doc.read_float_array(query)
		return "|".join(shcl.format_float(v) for v in r.value), r.status, r.slots
	if kind == "bool[]":
		r = doc.read_bool_array(query)
		return "|".join("true" if v else "false" for v in r.value), r.status, r.slots
	if kind == "datetime[]":
		r = doc.read_datetime_array(query)
		return "|".join(str(v) for v in r.value), r.status, r.slots
	if kind == "string[]":
		r = doc.read_string_array(query)
		return "|".join(tsv_escape(v) for v in r.value), r.status, r.slots
	if kind.startswith(("duration", "size")):
		# duration[@UNIT] or size[@UNIT][+decimal]: the unit a bare number
		# takes, and KB to TB in powers of 1000.
		rest = kind.removesuffix("+decimal")
		decimal = rest != kind
		base, _, unit = rest.partition("@")
		if base == "duration":
			du = shcl.DurationUnit.from_spelling(unit) if unit else None
			r = doc.read_duration(query, du)
			ms = r.value.days * 86_400_000 + r.value.seconds * 1000 + r.value.microseconds // 1000
			return str(ms), r.status, r.slots
		su = shcl.SizeUnit.from_spelling(unit) if unit else None
		r = doc.read_size(query, su, decimal)
		return str(r.value), r.status, r.slots
	raise SystemExit(f"unknown type '{kind}'")


def _op_text(s):
	# An ops value with the file's escapes resolved, by the file's reader; a
	# backslash is text (mirrors the CLI's _op_text). Raises ValueError.
	if "◉" not in s:
		return s
	if '"' in s and "'" not in s:
		text = f"v: '{s}'\n"
	else:
		text = 'v: "' + s.replace('"', "◉DOUBLE_QUOTE◉") + '"\n'
	doc = shcl.Document.parse(text)
	for d in doc.diagnostics():
		if d.severity == shcl.Severity.Error:
			raise ValueError(d.message)
	return doc.read_string("v").value


def _op_dt(s):
	dt = shcl.parse_datetime(s)
	if dt is None:
		raise ValueError(f"bad datetime: {s}")
	return dt


def _op_bool(s):
	if s == "true":
		return True
	if s == "false":
		return False
	raise ValueError(f"bad bool: {s}")


def _op_int(s):
	# Rust i64 FromStr grammar by hand: int() alone is too lax (it accepts
	# underscores, surrounding whitespace, and non-ASCII digits).
	t = s[1:] if s[:1] in ("+", "-") else s
	if t == "" or any(c < "0" or c > "9" for c in t):
		raise ValueError(f"bad int: {s}")
	# Length-gate before int(): CPython 3.11+ refuses >4300 decimal digits, but the
	# reference just overflows. Leading zeros are legal and don't count toward range.
	digits = t.lstrip("0") or "0"
	if len(digits) > 19:
		raise ValueError(f"bad int: {s}")
	v = -int(digits) if s[:1] == "-" else int(digits)
	if v < -(2 ** 63) or v > 2 ** 63 - 1:
		raise ValueError(f"bad int: {s}")
	return v


def _float_grammar_ok(s):
	# Rust f64 FromStr grammar: optional sign, then inf|infinity|nan (ASCII
	# case-insensitive) or digits['.'[digits]] / '.'digits, with an optional
	# e|E[sign]digits exponent. ASCII digits only, whole string must match.
	t = s[1:] if s[:1] in ("+", "-") else s
	low = "".join(chr(ord(c) + 32) if "A" <= c <= "Z" else c for c in t)
	if low in ("inf", "infinity", "nan"):
		return True
	n = len(t)

	def digits(j):
		while j < n and "0" <= t[j] <= "9":
			j += 1
		return j

	j = digits(0)
	int_digits = j > 0
	frac_digits = False
	if j < n and t[j] == ".":
		k = digits(j + 1)
		frac_digits = k > j + 1
		j = k
	if not int_digits and not frac_digits:
		return False
	if j < n and t[j] in ("e", "E"):
		j += 1
		if j < n and t[j] in ("+", "-"):
			j += 1
		k = digits(j)
		if k == j:
			return False
		j = k
	return j == n


def _op_flt(s):
	# float() after the grammar gate is safe. Overflow (1e400) yields inf,
	# which the reader refuses, so it is a bad value like the CLI says.
	if not _float_grammar_ok(s):
		raise ValueError(f"bad float: {s}")
	x = float(s)
	if not math.isfinite(x):
		raise ValueError(f"bad float: {s}")
	return x


# What an op name this runner does not have comes back as. A write-bad.ops row
# spelled wrong is a fixture mistake, and without telling it apart it counted as
# exactly the refusal the row exists to assert.
_UNKNOWN_OP = "unknown op: "


# The CLI's field counts, both ways (2026101407100003). An array form takes any
# number of elements, but always a PATH.
_OP_FIELDS = {
	"empty": 2, "remove": 2, "clear-comments": 2, "banner": 2,
	"raw": 4, "raw-default": 4,
	"int": 3, "float": 3, "bool": 3, "string": 3, "datetime": 3, "literal": 3, "comment": 3,
	"int-default": 3, "float-default": 3, "bool-default": 3, "string-default": 3,
	"datetime-default": 3, "literal-default": 3,
}
_OP_FIELDS_AT_LEAST = {
	"int-array": 2, "float-array": 2, "bool-array": 2, "string-array": 2, "datetime-array": 2,
	"int-array-default": 2, "float-array-default": 2, "bool-array-default": 2,
	"string-array-default": 2, "datetime-array-default": 2,
}


def _blank_op(line):
	# A line of blanks is skipped like an empty one, as the CLI does
	# (2026101407100005).
	return line.strip(" \t\r") == ""


def _comment_op(line):
	# Blanks before a `#` still make a comment line, as the CLI reads it
	# (2026101419280004).
	return line.lstrip(" \t\r").startswith("#")


def try_apply_op(doc, line):
	# Apply one write-ops line via the library Writer, with the same value gates
	# the CLI applies. A returned string = the op must be rejected (bad value or
	# unusable path); None = applied.
	f = line.split("\t")
	want = _OP_FIELDS.get(f[0])
	if want is not None and len(f) != want:
		return f"{f[0]} takes {want} tab-separated field(s), got {len(f)}"
	least = _OP_FIELDS_AT_LEAST.get(f[0])
	if least is not None and len(f) < least:
		return f"{f[0]} takes at least {least} tab-separated field(s), got {len(f)}"

	def g(i):
		return f[i] if i < len(f) else ""

	path, v = g(1), g(2)
	arr = f[2:] if len(f) > 2 else []
	op = f[0]
	try:
		if op == "int":
			wrote = doc.set_int(path, _op_int(v))
		elif op == "float":
			wrote = doc.set_float(path, _op_flt(v))
		elif op == "bool":
			wrote = doc.set_bool(path, _op_bool(v))
		elif op == "string":
			wrote = doc.set_string(path, _op_text(v))
		elif op == "datetime":
			wrote = doc.set_datetime(path, _op_dt(v))
		elif op == "literal":
			wrote = doc.set_literal(path, v)
		elif op == "literal-default":
			wrote = doc.set_literal_default(path, v)
		elif op == "int-default":
			wrote = doc.set_int_default(path, _op_int(v))
		elif op == "float-default":
			wrote = doc.set_float_default(path, _op_flt(v))
		elif op == "bool-default":
			wrote = doc.set_bool_default(path, _op_bool(v))
		elif op == "string-default":
			wrote = doc.set_string_default(path, _op_text(v))
		elif op == "datetime-default":
			wrote = doc.set_datetime_default(path, _op_dt(v))
		elif op == "int-array":
			wrote = doc.set_int_array(path, [_op_int(x) for x in arr])
		elif op == "float-array":
			wrote = doc.set_float_array(path, [_op_flt(x) for x in arr])
		elif op == "bool-array":
			wrote = doc.set_bool_array(path, [_op_bool(x) for x in arr])
		elif op == "string-array":
			wrote = doc.set_string_array(path, [_op_text(x) for x in arr])
		elif op == "datetime-array":
			wrote = doc.set_datetime_array(path, [_op_dt(x) for x in arr])
		elif op == "int-array-default":
			wrote = doc.set_int_array_default(path, [_op_int(x) for x in arr])
		elif op == "float-array-default":
			wrote = doc.set_float_array_default(path, [_op_flt(x) for x in arr])
		elif op == "bool-array-default":
			wrote = doc.set_bool_array_default(path, [_op_bool(x) for x in arr])
		elif op == "string-array-default":
			wrote = doc.set_string_array_default(path, [_op_text(x) for x in arr])
		elif op == "datetime-array-default":
			wrote = doc.set_datetime_array_default(path, [_op_dt(x) for x in arr])
		elif op == "raw":
			wrote = doc.set_raw(path, _op_text(g(3)), v)
		elif op == "raw-default":
			wrote = doc.set_raw_default(path, _op_text(g(3)), v)
		elif op == "empty":
			wrote = doc.set_empty(path)
		elif op == "comment":
			wrote = doc.set_comment(path, _op_text(v))
		elif op == "remove":
			doc.remove(path)
			wrote = shcl.SetStatus.Ok
		elif op == "clear-comments":
			doc.clear_comments(path)
			wrote = shcl.SetStatus.Ok
		elif op == "banner":
			if path not in ("on", "off"):
				return f"bad banner: {path}"
			doc.set_banner(path == "on")
			wrote = shcl.SetStatus.Ok
		else:
			return f"{_UNKNOWN_OP}{op}"
	except ValueError as e:
		return str(e)
	if wrote is not shcl.SetStatus.Ok:
		return f"cannot write {path}: {wrote.name}"
	return None


def apply_op(doc, line, at):
	# Good-path wrapper: the op must apply.
	err = try_apply_op(doc, line)
	if err is not None:
		raise SystemExit(f"{at}: {err}")


def _placement_text(lines):
	# Trailing blank lines are dropped, so rows can be spaced apart.
	while lines and lines[-1] == "":
		lines = lines[:-1]
	return "".join(f"{line}\n" for line in lines)


def placement_rows():
	# placement.txt: a text, the edits made to it in file order, and what the
	# saves must write after them.
	rows = []
	section = None
	text = _read(os.path.join(CORPUS, "placement.txt"))
	if text.endswith("\n"):
		text = text[:-1]

	def flush():
		if section is None:
			return
		kind, lines = section
		if not rows:
			raise SystemExit("placement.txt: a section before the first row")
		row = rows[-1]
		body = _placement_text(lines)
		if kind in ("before", "expected", "keep"):
			row[kind] = body
		elif kind in ("ops", "merge"):
			row["edits"].append((kind, body))
		else:
			raise SystemExit(f"placement.txt: {row['name']}: unknown section '{kind}'")

	for line in text.split("\n"):
		if not line.startswith(":: "):
			if section is not None:
				section[1].append(line)
			continue
		flush()
		section = None
		marker = line[3:]
		if marker.startswith("row "):
			rows.append({"name": marker[4:], "before": "", "edits": [], "expected": "", "keep": None})
		else:
			section = (marker, [])
	flush()
	if not rows:
		raise SystemExit("placement.txt: no rows")
	return rows


# The alphabet the setter round-trip fixture draws from: every character that
# means something to the tokenizer, plus a blank the load trims and a no-break
# space it does not. Same fixture in every runner.
SETTER_SOUP = ('"', "'", "\\", "#", ",", "[", "]", "\r", "\n", " ", "\t", "\u00a0", "a")


# What the format_value fixture adds to the setter soup: the review's
# examples, thousands numbers, and the typed setters' texts.
FORMAT_VALUE_EXTRA = (
	"2020", "@null", "1,200", "a.b", "-x", "He said \"hi\", it's", "`#FF8800`", "`",
	"$1,200", "1,200.50", "-1,200", "80,443", "rw,noatime", "2026-07-12T14:30", "-0.5",
	"true", "\u25c9", "a\u25c9NEWLINE\u25c9b", "x\u200by",
)


def soup_inputs():
	# Every string of one and two characters over that alphabet, and the empty
	# string.
	out = [""]
	for a in SETTER_SOUP:
		out.append(a)
		for b in SETTER_SOUP:
			out.append(a + b)
	return out


def _text_or_none(path):
	try:
		return _read(path)
	except OSError:
		return None


def windows_publish_failures(td):
	# A save always puts its temp file beside the target, so these call the
	# publish directly.
	test_id("dcyec", "a_failed_publish_loses_neither_file")
	_failed_publish_loses_neither_file(td)
	test_id("dcyed", "a_brief_hold_is_waited_out")
	_brief_hold_is_waited_out(td)
	test_id("dgzbs", "a_file_moved_out_by_a_save_is_not_a_missing_one")
	_moved_out_is_not_missing(td)
	test_id_end()


def _failed_publish_loses_neither_file(td):
	import subprocess

	# Taking add-file away from the target's folder, with the temp file in
	# another, lets ReplaceFile move the old file out to the backup and then
	# refuses the new one its place: error 1177, with nothing at the target.
	# Neither the rename nor putting the old file back can get in either.
	x, y = os.path.join(td, "px"), os.path.join(td, "py")
	os.makedirs(x)
	os.makedirs(y)
	target, tmp = os.path.join(y, "t.shcl"), os.path.join(x, ".t.shcl.tmp1.0")
	backup = os.path.join(x, ".t.shcl.bak1.0")
	for path, text in ((target, "old\n"), (tmp, "new\n"), (os.path.join(x, "probe"), "")):
		with open(path, "w", encoding="utf-8", newline="") as fh:
			fh.write(text)
	subprocess.run(["icacls", y, "/deny", "*S-1-1-0:(WD)"], check=True, capture_output=True)
	try:
		# The hosted runner's administrator is let through anyway, and the
		# case cannot be set up there.
		try:
			os.rename(os.path.join(x, "probe"), os.path.join(y, "probe"))
			print("conformance: skipping the failed-publish fixture (a move into a denied folder went through)")
			return
		except OSError:
			# Refused, which is what the fixture needs.
			pass
		try:
			shcl._publish_file(tmp, target)
			raise SystemExit("the publish went through")
		except OSError as e:
			msg = str(e)
	finally:
		subprocess.run(["icacls", y, "/remove:d", "*S-1-1-0"], check=True, capture_output=True)
	if _text_or_none(target) == "old\n":
		if os.path.exists(tmp):
			raise SystemExit(f"the temp file was left: {msg}")
		return
	if _text_or_none(target) is not None:
		raise SystemExit(f"target holds neither text: {msg}")
	if _text_or_none(backup) != "old\n" or _text_or_none(tmp) != "new\n":
		raise SystemExit(f"a failed publish lost a file: {msg}")
	if backup not in msg or tmp not in msg:
		raise SystemExit(f"the error does not name both files: {msg}")


def _moved_out_is_not_missing(td):
	import ctypes
	import threading

	# A save that has the file out of its path, as ReplaceFile does, holding its lock as every binding does. A load waits for it, and a save that would make the file is Changed, where the first said the file was missing and the second put a file with only its own text there (2026122121253805). Same rows in every runner.
	at = "a file moved out by a save"
	d = os.path.join(td, "pm")
	os.makedirs(d)
	target, away, lock = os.path.join(d, "t.shcl"), os.path.join(d, ".t.shcl.bak1.0"), os.path.join(d, ".t.shcl.tmplock")
	text = "a: 1\nb: 2\n"
	with open(target, "w", encoding="utf-8", newline="") as fh:
		fh.write(text)
	k32 = shcl._win32().k32
	bad = ctypes.c_void_p(-1).value

	def take_lock():
		# GENERIC_WRITE, no sharing, OPEN_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE
		held = k32.CreateFileW(lock, 0x40000000, 0, None, 4, 0x04000000, None)
		if held in (None, bad):
			raise SystemExit(f"{at}: could not take the lock")
		return held

	def move_out():
		held = take_lock()
		os.rename(target, away)
		failed = []

		def put_back():
			time.sleep(0.1)
			# os.rename refuses a target that's there, so a file made meanwhile stays to be seen.
			try:
				os.rename(away, target)
			except OSError as e:
				failed.append(e)
			k32.CloseHandle(held)

		th = threading.Thread(target=put_back)
		th.start()
		return th, failed

	th, failed = move_out()
	doc, st = shcl.Document.load_file(target)
	th.join()
	if failed or st is not shcl.FileStatus.Clean or doc.get_int("b") != 2:
		raise SystemExit(f"{at}: a load gave {st}, {failed}")
	th, failed = move_out()
	fresh = shcl.Document.parse("c: 3\n")
	try:
		fresh.save_file(target)
		raise SystemExit(f"{at}: a save of a new file went through")
	except shcl.SaveChanged:
		pass
	finally:
		th.join()
	if failed or _read(target) != text:
		raise SystemExit(f"{at}: the file holds {_read(target)!r}, {failed}")
	# A save that waited for one that wrote its own text is Changed too.
	doc, _ = shcl.Document.load_file(target)
	held = take_lock()

	def write_other():
		time.sleep(0.1)
		with open(target, "w", encoding="utf-8", newline="") as fh:
			fh.write("a: 9\n")
		k32.CloseHandle(held)

	th = threading.Thread(target=write_other)
	th.start()
	try:
		doc.save_file(target)
		raise SystemExit(f"{at}: a save wrote over the one it waited for")
	except shcl.SaveChanged:
		pass
	finally:
		th.join()
	if _read(target) != "a: 9\n":
		raise SystemExit(f"{at}: the file holds {_read(target)!r}")
	# A lock file nobody holds is in nobody's way: a missing file is still missing, with no wait, and a save takes the lock over.
	os.remove(target)
	with open(lock, "wb"):
		pass
	begun = time.monotonic()
	st = shcl.Document.load_file(target)[1]
	if st is not shcl.FileStatus.NotFound or time.monotonic() - begun >= shcl._LOAD_WAIT:
		raise SystemExit(f"{at}: a missing file beside a stale lock gave {st}")
	fresh.save_file(target)
	if os.listdir(d) != ["t.shcl"]:
		raise SystemExit(f"{at}: left behind {os.listdir(d)}")


def _brief_hold_is_waited_out(td):
	import ctypes
	import threading

	# Anything holding the temp file open without delete sharing fails the
	# replace and the rename both, the way a scanner looking at a fresh file
	# does. A hold that ends in a few milliseconds must not fail the save.
	k32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
	k32.CreateFileW.restype = ctypes.c_void_p
	k32.CreateFileW.argtypes = [
		ctypes.c_wchar_p,
		ctypes.c_ulong,
		ctypes.c_ulong,
		ctypes.c_void_p,
		ctypes.c_ulong,
		ctypes.c_ulong,
		ctypes.c_void_p,
	]
	k32.CloseHandle.argtypes = [ctypes.c_void_p]
	h = os.path.join(td, "ph")
	os.makedirs(h)
	target, tmp = os.path.join(h, "t.shcl"), os.path.join(h, ".t.shcl.tmp1.0")
	for path, text in ((target, "old\n"), (tmp, "new\n")):
		with open(path, "w", encoding="utf-8", newline="") as fh:
			fh.write(text)
	# GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING
	hold = k32.CreateFileW(tmp, 0x80000000, 0x1, None, 3, 0, None)
	if hold in (None, ctypes.c_void_p(-1).value):
		raise SystemExit("could not hold the temp file open")

	def free():
		time.sleep(0.02)
		k32.CloseHandle(hold)

	freed = threading.Thread(target=free)
	freed.start()
	try:
		shcl._publish_file(tmp, target)
	except OSError as e:
		raise SystemExit(f"a brief hold failed the publish: {e}") from None
	finally:
		freed.join()
	if _read(target) != "new\n":
		raise SystemExit("a brief hold: the target was not replaced")
	if os.path.exists(tmp) or os.path.exists(os.path.join(h, ".t.shcl.bak1.0")):
		raise SystemExit("a brief hold: the temp or the backup was left behind")


def _temp_takes_the_targets_dacl(td):
	import ctypes
	import subprocess
	import threading

	# A save over a file whose DACL is narrower than its directory's must not
	# put the new text under the directory's. Holding the target without delete
	# sharing fails the publish on every try, which keeps the temp file there
	# long enough for a poller to read its DACL. Same fixture in every runner.
	if hasattr(ctypes.WinDLL("ntdll"), "wine_get_version"):  # type: ignore[attr-defined]
		print("conformance: skipping the temp-file DACL fixture (wine keeps no ACLs)")
		test_skip()
		return
	adv = ctypes.WinDLL("advapi32", use_last_error=True)  # type: ignore[attr-defined]
	k32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
	adv.GetFileSecurityW.restype = ctypes.c_int
	adv.GetFileSecurityW.argtypes = [ctypes.c_wchar_p, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong)]
	to_sddl = adv.ConvertSecurityDescriptorToStringSecurityDescriptorW
	to_sddl.restype = ctypes.c_int
	to_sddl.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.POINTER(ctypes.c_void_p), ctypes.c_void_p]
	k32.LocalFree.argtypes = [ctypes.c_void_p]
	k32.CreateFileW.restype = ctypes.c_void_p
	k32.CreateFileW.argtypes = [ctypes.c_wchar_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_void_p]
	k32.CloseHandle.argtypes = [ctypes.c_void_p]

	def sddl(path):
		# The file's DACL as SDDL, or None when it cannot be read.
		need = ctypes.c_ulong(0)
		adv.GetFileSecurityW(path, 0x4, None, 0, ctypes.byref(need))
		if not need.value:
			return None
		sd = (ctypes.c_uint64 * ((need.value + 7) // 8))()
		if not adv.GetFileSecurityW(path, 0x4, sd, ctypes.sizeof(sd), ctypes.byref(need)):
			return None
		out = ctypes.c_void_p()
		if not to_sddl(sd, 1, 0x4, ctypes.byref(out), None) or out.value is None:
			return None
		text = ctypes.wstring_at(out.value)
		k32.LocalFree(out)
		return text

	def poll(path, stop, seen):
		while not stop.is_set():
			got = sddl(path)
			if got is not None:
				seen.append(got)

	d = os.path.join(td, "pdacl")
	os.makedirs(d)
	subprocess.run(["icacls", d, "/grant", "*S-1-5-32-545:(OI)(CI)(R)"], check=True, capture_output=True)
	setups = (
		("a.shcl", ["/inheritance:r", "/grant:r", os.environ.get("USERNAME", "") + ":(F)"], "D:P"),
		("b.shcl", ["/grant", "*S-1-5-19:(R)"], "D:AI"),
	)
	for name, acl, prefix in setups:
		target = os.path.join(d, name)
		with open(target, "w", encoding="utf-8", newline="") as fh:
			fh.write("a: 1\n")
		subprocess.run(["icacls", target, *acl], check=True, capture_output=True)
		want = sddl(target) or ""
		if not want.startswith(prefix):
			raise SystemExit(f"{name}: the fixture did not take: {want}")
		tmp = os.path.join(d, f".{name}.tmp{os.getpid()}.0")
		# GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING
		hold = k32.CreateFileW(target, 0x80000000, 0x1, None, 3, 0, None)
		if hold in (None, ctypes.c_void_p(-1).value):
			raise SystemExit("could not hold the target open")
		seen: list[str] = []
		stop = threading.Event()
		poller = threading.Thread(target=poll, args=(tmp, stop, seen))
		poller.start()
		held = None
		try:
			shcl.write_file_atomic(target, "a: 2\n")
		except shcl.WriteError as e:
			held = e
		finally:
			stop.set()
			poller.join()
			k32.CloseHandle(hold)
		if held is None:
			raise SystemExit(f"{name}: a save over a held file went through")
		if not seen:
			raise SystemExit(f"{name}: the temp file was never seen")
		if seen[-1] != want:
			raise SystemExit(f"{name}: the temp file's DACL is {seen[-1]}, want {want}")
		left = [n for n in os.listdir(d) if ".tmp" in n or ".bak" in n]
		if left:
			raise SystemExit(f"{name}: left behind: {left}")
		shcl.write_file_atomic(target, "a: 2\n")
		if sddl(target) != want:
			raise SystemExit(f"{name}: the saved file's DACL is {sddl(target)}, want {want}")
	fresh, plain = os.path.join(d, "n.shcl"), os.path.join(d, "p.shcl")
	shcl.write_file_atomic(fresh, "a: 2\n")
	with open(plain, "w", encoding="utf-8", newline="") as fh:
		fh.write("a: 2\n")
	born = sddl(plain)
	if born is None:
		raise SystemExit("the plain file's DACL could not be read")
	if sddl(fresh) != born:
		raise SystemExit(f"a new file's DACL is {sddl(fresh)}, want {born}")
	with open(fresh, "rb") as nh, open(os.path.join(d, "b.shcl"), "rb") as bh:
		if nh.read() != bh.read():
			raise SystemExit("an overwrite and a create wrote different bytes")
	# With no DACL to copy, the create still goes through, with the
	# directory's.
	copied = os.path.join(d, "c.shcl")
	os.close(shcl._create_like(os.path.join(d, "missing.shcl"), copied))
	if sddl(copied) != born:
		raise SystemExit(f"a temp file with no DACL to copy has {sddl(copied)}, want {born}")


class _FakeDLLFunc:
	def __init__(self, call):
		self.call = call
		self.restype = None
		self.argtypes = None

	def __call__(self, *args):
		return self.call(*args)


def _fake_file_security(path, info, buf, size, need):
	if buf is None:
		need._obj.value = 40
		return 0
	return 1


def _fake_sd_control(sd, control, revision):
	control._obj.value = 0x0400
	return 1


_FAKE_DLL_CALLS = {"GetFileSecurityW": _fake_file_security, "GetSecurityDescriptorControl": _fake_sd_control, "CreateFileW": lambda *a: 7}
_fake_dll_loads: list[str] = []


class _FakeDLL:
	# Stands in for ctypes.WinDLL, so the save's windows calls run anywhere.
	# The calls a save needs succeed, and a file's DACL reads as 40 bytes.
	def __init__(self, name, use_last_error=False):
		_fake_dll_loads.append(name)

	def __getattr__(self, name):
		fn = _FakeDLLFunc(_FAKE_DLL_CALLS.get(name, lambda *a: 1))
		setattr(self, name, fn)
		return fn


def windows_calls_build_their_ctypes_once():
	# Each WinDLL, Structure and ctypes array type is a class of its own, so
	# a reference cycle. The save's windows calls made them on every call,
	# which piled up for the collector and failed the soak on windows
	# (2026101711273980). Here a second round of them must make none.
	import ctypes

	fake_msvcrt = types.ModuleType("msvcrt")
	fake_msvcrt.open_osfhandle = lambda h, flags: -1  # type: ignore[attr-defined]
	_fake_dll_loads.clear()
	shcl._win32.cache_clear()
	with tempfile.TemporaryDirectory() as d, \
		mock.patch.object(ctypes, "WinDLL", _FakeDLL, create=True), \
		mock.patch.object(os, "O_BINARY", 0x8000, create=True), \
		mock.patch.dict(sys.modules, {"msvcrt": fake_msvcrt}):
		target, tmp = os.path.join(d, "t.shcl"), os.path.join(d, "t.shcl.tmp")
		Path(target).write_bytes(b"a: 1\n")
		Path(tmp).write_bytes(b"a: 2\n")

		def round_of_calls():
			shcl._restore_attrs(target, 0x2)
			shcl._create_like(target, tmp)
			shcl._windows_publish_file(tmp, target)

		try:
			round_of_calls()
			made = list(_fake_dll_loads)
			gc.collect()
			gc.set_debug(gc.DEBUG_SAVEALL)
			for _ in range(3):
				round_of_calls()
			gc.collect()
		finally:
			gc.set_debug(0)
			left = list(gc.garbage)
			gc.garbage.clear()
			shcl._win32.cache_clear()
	gc.collect()
	if sorted(made) != ["advapi32", "kernel32"]:
		raise SystemExit(f"the first round loaded {made}, want advapi32 and kernel32")
	if _fake_dll_loads != made:
		raise SystemExit(f"later rounds loaded {_fake_dll_loads[len(made):]} again")
	if left:
		raise SystemExit(f"later rounds left {len(left)} object(s) in reference cycles, such as {left[:3]!r}")


def setters_write_only_what_reads_back():
	# A setter writes only what reads back. Each one builds its text through the
	# emitter and hands it to the tokenizer before the document is touched, so
	# for every input either the call refuses and the document is byte-identical,
	# or the canonical text reloads to itself and the read gives the value back.
	# Twelve review items were one setter's own trim, carriage-return or `#` rule
	# disagreeing with the parser's. Every accepted write also goes into one
	# document that is saved and loaded back at the end, since the file tier
	# checks what an in-memory reload does not: a setter once took bytes the save
	# wrote and the next load refused. Same fixture in every runner.
	def put(d, kind, p, s):
		if kind == 0:
			return d.set_string(p, s)
		if kind == 1:
			return d.set_literal(p, s)
		if kind == 2:
			return d.set_comment(p, s)
		if kind == 3:
			return d.set_raw(p, s, "t")
		if kind == 4:
			return d.set_raw(p, "body", s)
		return d.set_string_array(p, ["x", s])

	every = shcl.Document.parse("")
	slot = 0
	for s in soup_inputs():
		for kind in range(6):
			doc = shcl.Document.parse("k: 1\n")
			before = doc.to_canonical()
			applied = put(doc, kind, "k", s)
			if applied:
				slot += 1
				if not put(every, kind, f"k{slot}", s):
					raise SystemExit(f"slot {slot} refused what k took (setter {kind}, input {s!r})")
			if not applied:
				if doc.to_canonical() != before:
					raise SystemExit(f"a refused write changed the document (setter {kind}, input {s!r})")
				continue
			text = doc.to_canonical()
			back = shcl.Document.parse(text)
			if back.to_canonical() != text:
				raise SystemExit(f"written text is not a fixpoint (setter {kind}, input {s!r}):\n{text}")
			if back.instances("k") != doc.instances("k"):
				raise SystemExit(f"the value read differs after a reload (setter {kind}, input {s!r}):\n{text}")
			if kind == 0 and back.read_string("k").value != s:
				raise SystemExit(f"string {s!r} read back {back.read_string('k').value!r}")
			# A comment has no accessor of its own, so the oracle is the text:
			# whatever the load would keep of what was handed in has to be in the
			# document, not a shortened form of it.
			if kind == 2 and s.rstrip(" \t\r") not in text:
				raise SystemExit(f"the comment handed in is not in the document ({s!r}):\n{text}")
			if kind in (3, 4):
				if back.get_raw("k") != doc.get_raw("k"):
					raise SystemExit(f"raw body {s!r} got {back.get_raw('k')!r}")
				if back.read_raw_info("k").value != doc.read_raw_info("k").value:
					raise SystemExit(f"raw info {s!r} got {back.read_raw_info('k').value!r}")
			if kind == 5 and back.read_string_array("k").value != ["x", s]:
				raise SystemExit(f"array {s!r} got {back.read_string_array('k').value!r}")
		# The same rule for a name: whatever quote_segment writes has to come
		# back as one segment holding that name, or the write is refused.
		path = shcl.quote_segment(s)
		doc = shcl.Document.parse("k: 1\n")
		before = doc.to_canonical()
		applied = doc.set_string(path, "v")
		if applied and not every.set_string(path, "v"):
			raise SystemExit(f"the name {s!r} was refused the second time")
		if not applied:
			if doc.to_canonical() != before:
				raise SystemExit(f"a refused name write changed the document ({s!r})")
			continue
		text = doc.to_canonical()
		back = shcl.Document.parse(text)
		if back.to_canonical() != text:
			raise SystemExit(f"name {s!r} is not a fixpoint:\n{text}")
		if back.read_string(path).value != "v":
			raise SystemExit(f"name {s!r} did not read back:\n{text}")
	with tempfile.TemporaryDirectory() as td:
		f = os.path.join(td, "all.shcl")
		every.save_file(f)
		back, st = shcl.Document.load_file(f)
		if st != shcl.FileStatus.Clean:
			raise SystemExit(f"every accepted write together loaded {st}")
		if back.to_canonical() != every.to_canonical():
			raise SystemExit("every accepted write together changed on a save and load")


def setter_status_agrees_with_the_path_check():
	# A setter's status agrees with check_set_path over generated documents:
	# a path reason is what check_set_path gives for that path, a value reason
	# comes with a path that checks Ok, and a refusal writes nothing. The
	# reference runs it over its fuzz soup; this runs it over the sequence
	# fixture's documents and the setter soup.
	S = shcl.SetStatus
	g = SeqGen(0x5EED57A71C0000D1)
	soup = soup_inputs()
	seen = set()
	for i in range(3000):
		text = g.doc()
		doc = shcl.Document.parse(text)
		paths = doc.paths()
		if not paths or g.below(4) == 0:
			path = f"new{g.below(3)}.k"
		else:
			path = paths[g.below(len(paths))]
		path += ("", "", "", "", ".kid", "(*)", "(7)", "..x")[g.below(8)]
		v = soup[g.below(len(soup))]
		checked = doc.check_set_path(path)
		before = doc.to_canonical()
		op = g.below(10)
		if op == 0:
			got = doc.set_int(path, 7)
		elif op == 1:
			got = doc.set_string(path, v)
		elif op == 2:
			got = doc.set_literal(path, v)
		elif op == 3:
			got = doc.set_comment(path, v)
		elif op == 4:
			got = doc.set_raw(path, v, soup[g.below(len(soup))])
		elif op == 5:
			got = doc.set_int_array(path, [1, 2])
		elif op == 6:
			got = doc.set_float(path, math.nan if len(v) % 2 == 0 else 1.5)
		elif op == 7:
			got = doc.set_literal_default(path, v)
		elif op == 8:
			got = doc.set_int_array_default(path, [3])
		else:
			got = doc.set_empty(path)
		seen.add(got.name)
		want = got if got.value <= S.UnderArray.value else S.Ok
		if checked is not want:
			raise SystemExit(f"iteration {i}: op {op} at {path!r} with {v!r} gave {got}, check_set_path {checked}:\n{text}")
		if got is not S.Ok and doc.to_canonical() != before:
			raise SystemExit(f"iteration {i}: op {op} at {path!r} gave {got} and wrote:\n{text}")
	# Guard: the documents still reach path and value reasons both.
	for want_name in ("Ok", "BadPath", "Wildcard", "NoSuchIndex", "Multiple", "UnderArray", "HasChildren",
			"NotFinite", "BadRawInfo", "BadComment", "NotOneValue"):
		if want_name not in seen:
			raise SystemExit(f"never saw {want_name}: {sorted(seen)}")


class SeqGen:
	"""The sequence fixture's generator: xorshift64* on a fixed seed, so every
	runner builds the same documents and the same steps."""

	def __init__(self, seed):
		self.s = seed

	def below(self, n):
		x = self.s
		x ^= x >> 12
		x ^= (x << 25) & 0xFFFFFFFFFFFFFFFF
		x ^= x >> 27
		self.s = x
		return ((x * 0x2545F4914F6CDD1D) & 0xFFFFFFFFFFFFFFFF) % n

	def doc(self):
		# Lines that have comments and blanks somewhere a later step can move
		# them: comments at every depth, empty and reopened blocks, a same-line
		# fence with a comment after an empty binding, and misplaced lines kept
		# as written, one of them among a list's elements.
		out = []
		depth = 0
		for _ in range(1 + self.below(10)):
			r = self.below(6)
			if r == 0:
				depth = 0
			elif r == 1:
				depth = max(depth - 1, 0)
			elif r == 2:
				depth = min(depth + 1, 3)
			ind = "\t" * depth
			name = SEQ_NAMES[self.below(3)]
			shape = self.below(10)
			if shape == 0:
				out.append(f"{ind}# c{self.below(3)}")
			elif shape == 1:
				out.append("")
			elif shape == 2:
				out.append(f"{ind}{name}:")
			elif shape == 3:
				out.append(f"{ind}{name}: {self.below(3)}")
			elif shape == 4:
				out.append(f"{ind}{name}: ```x  # t\n{ind}\tbody\n{ind}\t```")
			elif shape == 5:
				out.append(f"{ind}{name}: {self.below(3)}  # t")
			elif shape == 6:
				out.append(f"{ind}{name}.{name}: 1")
			elif shape == 7:
				out.append(f"{ind} {name}: {self.below(3)}")
			elif shape == 8:
				out.append(f"{ind}{name}:\n{ind}\t- 1\n{ind} x: 1\n{ind}\t- 2")
			else:
				out.append(f"{ind}\t# deep")
		return "".join(line + "\n" for line in out)


SEQ_NAMES = ["a", "b", "m"]


def placed(code):
	"""A line refused only for where it sits, as one code. An edit around it
	can change which it gets, and it stays kept either way. Removing the field
	before an E008 item under a field with a value leaves it E011. A misplaced
	line is the same, as its own code: it's E018 under a kept E012 line and
	E012 elsewhere, so moving the line above it changes it."""
	if code in ("E001", "E003", "E007", "E008", "E011"):
		return "placed"
	return "misplaced" if code in ("E012", "E018") else code


def no_new_errors(text, base):
	"""Every error code text loads with, base loaded with at least as often,
	with placed's codes as one."""
	count = collections.Counter(placed(d.code) for d in shcl.Document.parse(base).diagnostics() if d.severity == shcl.Severity.Error)
	count.subtract(placed(d.code) for d in shcl.Document.parse(text).diagnostics() if d.severity == shcl.Severity.Error)
	return min(count.values(), default=0) >= 0


def a_remove_that_moves_a_misplaced_line_adds_no_error():
	"""The fuzz's base and edits from 2026110714552634: the remove leaves a
	misplaced line below the kept field line after it, where a reload of the
	text without the removed line files it, and the misplaced line under them
	reloads as E018 where it was E012. Same fixture in every runner."""
	base = "window:\n\topacity: 1.0\n    m_argin: 4\n\n\tcol\tmns: 160\n\trows: 48\nfont:\n\tface:\n\t\tsize: 12\n    bad:\t 1\n\t\tfamily: mono\n\thint:\n  ~ bad: 2\n\t\tfist: 1\n\t\tsecond: 2\\a:\n    b: 1\n  c: 2\n     d 3\n    h: 6\nz: 9\n"
	want = "font:\n\tface:\n\t\tsize: 12\n    bad:\t 1\n\t\tfamily: mono\n\t\t\tkid2: 3\n\thint:\n\t\tsecond: 2\\a:\n  ~ bad: 2\n    b: 1\n  c: 2\n     d 3\n    h: 6\nz: 9\n## SHCL format 3.0\n"
	doc = shcl.Document.parse_keep_lines(base, shcl.Strictness.Standard)
	if doc.remove("font.hint.fist") != 1:
		raise SystemExit("remove font.hint.fist")
	cut = shcl.Document.parse(base.replace("\t\tfist: 1\n", "", 1))
	if doc.to_canonical() != cut.to_canonical():
		raise SystemExit(f"remove {doc.to_canonical()!r}, reload of the cut text {cut.to_canonical()!r}")
	if doc.remove("window") != 1 or not doc.set_int("font.face.family.kid2", 3):
		raise SystemExit("remove window or set kid2")
	text, kept = doc.to_text_keep_lines()
	if (text, kept) != (want, True):
		raise SystemExit(f"kept {kept} {text!r}, want {want!r}")
	if shcl.Document.parse(text).to_canonical() != doc.to_canonical():
		raise SystemExit(f"reload differs: {text!r}")
	if not no_new_errors(text, base):
		raise SystemExit(f"a new error: {text!r}")


def keeps_every_line(base):
	"""On a base that loads clean, a new field saved with the lines kept writes
	every line of the base that is not blank, in order. A repeat the load
	folded away comes back too (20260925c item 1). A kept misplaced line is
	left out, since it turns into a comment once a new field above it would
	take it as a child."""
	doc = shcl.Document.parse_keep_lines(base, shcl.Strictness.Standard)
	if any(d.severity == shcl.Severity.Error for d in doc.diagnostics()) or not doc.set_int("zz_new", 1):
		return True
	text, kept = doc.to_text_keep_lines()
	rest = iter(text.split("\n"))
	return not kept or all(any(t == ln for t in rest) for ln in base.split("\n") if ln.strip())


def list_with_field(doc) -> bool:
	"""A list with a field under it. No load builds one, since that field line
	is kept and binds nothing (E001), and no edit or merge does either. It was
	the shape no text loaded back after an empty binding of its name
	(2026100511210900)."""
	for p in doc.instance_paths():
		r = doc.read_string(p)
		if doc.children(p) and r.status == shcl.Status.Good and not r.quoted and r.value.startswith("[") and doc.read_string_array(p).status == shcl.Status.Good:
			return True
	return False


def reload_took_only_comments(live: str, back: str) -> bool:
	"""A kept line the settle turned into a comment is still the user's line,
	so clear_comments and a remove beside it leave it (design.md, Kept lines
	under edits). The canonical text writes it as a comment, and the reload
	takes it like one, so the two cannot agree (20260926 item 2). True when
	that is all that differs: the reload's comment lines are some of the
	document's, in order, and without comment and blank lines the two load as
	one document. A comment the reload took can also take a blank with it,
	step the comments after it back a level, or leave a kept line heading the
	block below, so the rest is compared as documents. A check of the
	target's comments missed one below the target (2026100506223902)."""

	def comment(line: str) -> bool:
		return line.lstrip("\t").startswith("#")

	have = iter(ln.lstrip("\t") for ln in live.split("\n") if comment(ln))
	if not all(any(h == ln.lstrip("\t") for h in have) for ln in back.split("\n") if comment(ln)):
		return False

	def bare(text: str) -> str:
		rest = "".join(ln + "\n" for ln in text.split("\n") if ln and not comment(ln))
		return shcl.Document.parse(rest).to_canonical()

	return bare(live) == bare(back)


def a_remove_keeps_a_settled_line_below_it():
	# The issue's steps, which the fuzz reached with the value syntax: the
	# setter comments out `a: [1` and makes `a` with the lines under it, and
	# the new `c` goes between the kept line and the settled one, so the
	# settled line sits below it. The remove leaves it there. The reload reads
	# a plain comment and takes it with the field.
	live = shcl.Document.parse("a: [1\n\t\t\": \n\t d-: 2\n\te: 3\n")
	if live.clear_comments("a.d") != 0:
		raise SystemExit("clear_comments took a line at a.d")
	if not live.set_empty("a.c") or not live.set_raw("b.c", "body", "v0"):
		raise SystemExit("a setter refused")
	back = shcl.Document.parse(live.to_canonical())
	if live.remove("a.c") != 1 or back.remove("a.c") != 1:
		raise SystemExit("a remove missed")
	a, b = live.to_canonical(), back.to_canonical()
	if "\n\t\":\n\t# d-: 2\n\nb:\n" not in a:
		raise SystemExit(f"the document wrote {a!r}")
	if "\n\t\":\n\nb:\n" not in b:
		raise SystemExit(f"the reload wrote {b!r}")
	if not reload_took_only_comments(a, b) or reload_took_only_comments(b, a):
		raise SystemExit(f"reload_took_only_comments got it wrong:\n{a}---\n{b}")


def edits_and_merges_match_a_reload():
	# A merge or an edit leaves the document its own saved text reloads as,
	# comments included, so the next step comes out the same whether or not the file
	# was saved in between. Comments were filed one way by a load and another by
	# a merge, a new child or the writer's fold three times in three days, and
	# the text fixpoint cannot see it, since both placements are fixpoints. Same
	# fixture in every runner.
	g = SeqGen(0x5EED0923C0DE0003)
	for i in range(3000):
		base = g.doc()
		# Loaded to keep its lines, which is the same tree: each step's save
		# that keeps them reloads as the document, or is the canonical form.
		live = shcl.Document.parse_keep_lines(base, shcl.Strictness.Standard)
		log = "base:\n" + base
		if not keeps_every_line(base):
			raise SystemExit(f"a new field moved or dropped a line at iteration {i}:\n{log}")
		for _ in range(2 + g.below(3)):
			back = shcl.Document.parse(live.to_canonical())
			paths = live.paths()
			if not paths or g.below(3) == 0:
				path = SEQ_NAMES[g.below(3)] + "." + SEQ_NAMES[g.below(3)]
			else:
				path = paths[g.below(len(paths))]
			v = f"v{g.below(3)}"
			op = g.below(11)
			layer = g.doc()
			for d in (live, back):
				if op <= 1:
					d.merge(shcl.Document.parse(layer))
				elif op == 2:
					d.set_int(path, 7)
				elif op == 3:
					d.set_string(path, v)
				elif op == 4:
					d.remove(path)
				elif op == 5:
					d.set_comment(path, v)
				elif op == 6:
					d.set_empty(path)
				elif op == 7:
					d.set_raw(path, "body", v)
				elif op == 8:
					d.set_int_default(path, 1)
				elif op == 9:
					d.clear_comments(path)
				else:
					d.set_banner(v != "v0")
			log += f"merge:\n{layer}" if op <= 1 else f"op {op} at {path!r}\n"
			if list_with_field(live):
				raise SystemExit(f"a list with a field under it at iteration {i}:\n{log}")
			a, b = live.to_canonical(), back.to_canonical()
			if a != b and not (op in (4, 9) and reload_took_only_comments(a, b)):
				raise SystemExit(f"a step on the document and on its reload differ at iteration {i}:\n{log}--- live\n{a}--- reload\n{b}")
			t, kept = keep_text(live) or ("", False)
			if kept and tidy_stamp(shcl.Document.parse(t).to_canonical()) != a:
				raise SystemExit(f"kept lines reload as another document at iteration {i}:\n{log}--- wrote\n{t}")
			if kept and not no_new_errors(t, base):
				raise SystemExit(f"kept lines load with a new error at iteration {i}:\n{log}--- wrote\n{t}")
			# Every line the load dropped went out as written (20260926 item 1).
			if kept and shcl.Document.parse(t).lost_count() != shcl.Document.parse(base).lost_count():
				raise SystemExit(f"kept lines lost a dropped line at iteration {i}:\n{log}--- wrote\n{t}")
			if not kept and t != a:
				raise SystemExit(f"a save that kept no lines is not canonical at iteration {i}:\n{log}")


def main():
	fails = FAILS
	os.environ["SHCL_TEST_CLOCK"] = TEST_CLOCK
	cases = load_cases()

	test_id("de5g6", "the_clock_is_pinned_for_every_test")
	# A fixture compared two notes made on the real clock, and failed when the
	# second came a second later (2026101912125490). Same check in every runner.
	pdoc = shcl.Document.parse("a: x\n")
	ptook = pdoc.set_int_default("a", 1)
	if os.environ.get("SHCL_TEST_CLOCK") != TEST_CLOCK or not ptook or ", 2026-10-04 00:15:00 PDT: not an int\n" not in pdoc.to_canonical():
		fails.append(f"pinned clock: SHCL_TEST_CLOCK is {os.environ.get('SHCL_TEST_CLOCK')!r} and a note reads {pdoc.to_canonical()!r}")

	test_id("dcvcj", "surrogate_parses_and_fails_the_save")
	# A lone surrogate, which os.listdir, sys.argv and os.environ hand out, is
	# one more character to the parse and to a lookup path, as it was before
	# the tokenizer read bytes (20260918b item 20). A strict encode made parse
	# raise, where it promises never to. The save is where it fails. Python
	# only: no other binding's string can hold one.
	sdoc = shcl.Document.parse("a: x\udc80\n\"k\udc81\": 2\n")
	if sdoc.to_canonical() != with_stamp("a: x\udc80\n\"k\udc81\": 2\n") or sdoc.diagnostics():
		fails.append("surrogate: the parse did not keep the text")
	if sdoc.read_string("a").value != "x\udc80" or sdoc.read_string('"k\udc81"').status != shcl.Status.Good:
		fails.append("surrogate: a read did not find what the parse kept")
	# Was NotFound until reads got BadPath (2026100717500001): a bare name
	# outside ASCII is refused, so the quoted spelling is the miss now.
	# Kept commented out, since old tests aren't deleted.
	# if sdoc.read_string("z\udc80").status != shcl.Status.NotFound or sdoc.exists("q\udc80.r"):
	# 	fails.append("surrogate: a path holding one is not NotFound")
	if sdoc.read_string("z\udc80").status != shcl.Status.BadPath or sdoc.exists("q\udc80.r"):
		fails.append("surrogate: a bare path holding one is not BadPath")
	if sdoc.read_string('"z\udc80"').status != shcl.Status.NotFound or sdoc.exists('"q\udc80".r'):
		fails.append("surrogate: a quoted path holding one is not NotFound")
	with tempfile.TemporaryDirectory() as sd:
		try:
			sdoc.save_file(os.path.join(sd, "s.shcl"))
			fails.append("surrogate: a document with no UTF-8 spelling saved")
		except shcl.SaveFailed:
			# Refused, as it should be.
			pass

	test_id("dcvdc", "tokenize_value_takes_a_negative_offset_as_zero")
	# The reference's tokenizer offset is unsigned, so a negative one has
	# nothing else it can mean. Go panicked and Python read it as an offset
	# from the end (20260918b item 31). Same fixture in the Go test.
	neg, zero = shcl.Tokens(), shcl.Tokens()
	shcl.tokenize_value("x, 'y' # c", -3, shcl.Rules.Current, neg)
	shcl.tokenize_value("x, 'y' # c", 0, shcl.Rules.Current, zero)
	if [(p.start, p.end, p.quote) for p in neg.elements] != [(p.start, p.end, p.quote) for p in zero.elements] \
			or neg.value != zero.value or neg.comment != zero.comment:
		fails.append("a negative tokenizer offset did not read as zero")

	test_id("dcvch", "merge_onto_itself_leaves_it_alone")
	# A document merged onto itself is left as it is (20260918b item 19). The
	# walk read over while it wrote self, so Go doubled a retained line, Python
	# grew without end and C ran out of memory. Every corpus input, and the
	# three lines that showed it. Same fixture in every runner.
	for name, text in [("self-merge", "# c\na: 1\nbad line\n")] + [(c["name"], c["input"]) for c in cases]:
		doc = shcl.Document.parse(text)
		before = doc.to_canonical()
		doc.merge(doc)
		if doc.to_canonical() != before:
			fails.append(f"{name}: merge onto itself changed the document")

	test_id_end()
	_corpus.update(cases=cases, start=len(FAILS))
	# Write dimension: the library Writer must reproduce expected-write.shcl and
	# the result must be a formatter fixpoint.
	# The one loaded to keep its lines is the same document, and its save must
	# reproduce expected-keep.shcl.
	for case in cases:
		if case["write_ops"] is None:
			continue
		doc = shcl.Document.parse(case["input"])
		keep = shcl.Document.parse_keep_lines(case["input"], shcl.Strictness.Standard)
		for n, line in enumerate(case["write_ops"].split("\n")):
			line = line[:-1] if line.endswith("\r") else line
			if _blank_op(line) or _comment_op(line):
				continue
			at = f"{case['name']}: write.ops line {n + 1}"
			apply_op(doc, line, at)
			apply_op(keep, line, at)
		got = doc.to_canonical()
		if got != case["expected_write"]:
			fails.append(f"{case['name']}: writer output differs from expected-write.shcl")
		if shcl.Document.parse(got).to_canonical() != got:
			fails.append(f"{case['name']}: written output is not a fmt fixpoint")
		text, lines_kept = keep.to_text_keep_lines()
		if text != case["expected_keep"]:
			fails.append(f"{case['name']}: output differs from expected-keep.shcl")
		if not lines_kept and text != got:
			fails.append(f"{case['name']}: a save that kept no lines is not canonical")
		if shcl.Document.parse(text).to_canonical() != got:
			fails.append(f"{case['name']}: expected-keep.shcl reloads as another document")

	# Loaded to keep its lines and saved with no edits, every input is its own
	# text again, byte for byte, but for the stamp a save writes.
	for case in cases:
		kdoc = shcl.Document.parse_keep_lines(case["input"], shcl.Strictness.Standard)
		# A newer format's text call refuses, as its save does.
		if kdoc.newer_format():
			if keep_text(kdoc) is not None:
				fails.append(f"{case['name']}: a newer format's text call gave text")
			continue
		ktext, kall = kdoc.to_text_keep_lines()
		if not kall or not only_the_stamp_differs(case["input"], ktext):
			fails.append(f"{case['name']}: an unedited save changed more than the stamp: {ktext!r}")

	# Every past case of a comment an edit put in the wrong place, as a fixed
	# text (2026110616475903).
	test_id("df4g3", "placement_table_rows_match")
	for row in placement_rows():
		name = row["name"]
		if row["keep"] is not None and any(kind == "merge" for kind, _ in row["edits"]):
			fails.append(f"{name}: a merge row has no keep text")
			continue
		doc = shcl.Document.parse(row["before"])
		keep = shcl.Document.parse_keep_lines(row["before"], shcl.Strictness.Standard)
		for kind, body in row["edits"]:
			if kind == "merge":
				doc.merge(shcl.Document.parse(body))
				continue
			for n, line in enumerate(body.split("\n")):
				if _blank_op(line) or _comment_op(line):
					continue
				at = f"{name}: op {n + 1}"
				apply_op(doc, line, at)
				apply_op(keep, line, at)
		got = doc.to_canonical()
		if got != row["expected"]:
			fails.append(f"{name}: canonical text\ngot:\n{got}want:\n{row['expected']}")
			continue
		if shcl.Document.parse(got).to_canonical() != got:
			fails.append(f"{name}: expected text is not a fmt fixpoint")
		if row["keep"] is not None and keep.to_text_keep_lines()[0] != row["keep"]:
			fails.append(f"{name}: kept text\ngot:\n{keep.to_text_keep_lines()[0]}want:\n{row['keep']}")

	# A comment on a line that folds into an earlier field is that field's, from a load, a merge and an upgrade, though a blank sits above the field (2026122412513590). Same fixture in every runner.
	test_id("dh2mv", "a_folded_line_keeps_its_comment")
	ftext = "a: 1\n\nsrv:\n\tport: 80\n# extra\nsrv:\n\ttls: true\n"
	fdoc = shcl.Document.parse(ftext)
	if "a: 1\n\n# extra\nsrv:\n" not in fdoc.to_canonical():
		fails.append(f"a_folded_line_keeps_its_comment: load wrote {fdoc.to_canonical()!r}")
	fbase = shcl.Document.parse("a: 1\n\nsrv:\n\tport: 80\n")
	fbase.merge(shcl.Document.parse("# extra\nsrv:\n\ttls: true\n"))
	fup = shcl.Document.parse(shcl.upgrade(ftext.replace("a: 1", "a: 1, 2"), "2.0", False).text)
	for fwhat, fd in (("load", fdoc), ("merge", fbase), ("upgrade", fup)):
		if fd.comments("srv") != ["# extra"]:
			fails.append(f"a_folded_line_keeps_its_comment: {fwhat}: {fd.comments('srv')} in {fd.to_canonical()!r}")

	# 2 of them in turns, each with a comment (2026122419225984).
	fup = shcl.Document.parse(shcl.upgrade("z: 1, 2\na: 1\nb: 2\na: 1\n# c1\n\n# c2\nb: 2\n", "2.0", False).text)
	if fup.comments("b") != ["# c2"]:
		fails.append(f"a_folded_line_keeps_its_comment: upgrade in turns: {fup.comments('b')} in {fup.to_canonical()!r}")

	test_id("dh5bq", "a_new_field_leaves_a_set_off_comment")
	# A field set under a section's last comment and removed after a save leaves the comment, when a blank sets it off (2026122423582727). The blank that ends a file isn't kept, so the last text's comment goes. Same fixture in every runner.
	for ni, ntext in enumerate((
		"srv:\n\tport: 80\n\t# tls: true\n\ndb: 1\n",
		"srv:\n\tport: 80\n\n\t# tls: true\ndb: 1\n",
		"srv:\n\t# tls: true\n\ndb: 1\n",
		"srv:\n\tport: 80\n\t# tls: true\n\n",
	)):
		for nset in (lambda d: d.set_string("srv.host", "x"), lambda d: d.set_comment("srv.host", "note")):
			ndoc = shcl.Document.parse_keep_lines(ntext, shcl.Strictness.Standard)
			nset(ndoc)
			nsaved, nkept = ndoc.to_text_keep_lines()
			nback = shcl.Document.parse_keep_lines(nsaved, shcl.Strictness.Standard)
			nback.remove("srv.host")
			if not nkept or ("# tls: true\n" in nback.to_canonical()) != (ni < 3):
				fails.append(f"a_new_field_leaves_a_set_off_comment: {ntext!r}: saved {nsaved!r}, left {nback.to_canonical()!r}")

	# A comment between a header and its raw block is the field's right after the load, and is written right above the header (2026122420095423). Same fixture in every runner.
	test_id("dh2vd", "a_comment_above_a_raw_block_is_its_fields")
	rdoc = shcl.Document.parse("port: 80\n\nmotd:\n\t# shown\n\t~~~\n\thi\n\t~~~\n")
	if rdoc.comments("motd") != ["# shown"] or rdoc.comments("port") or "port: 80\n\n# shown\nmotd:\n" not in rdoc.to_canonical():
		fails.append(f"a_comment_above_a_raw_block_is_its_fields: {rdoc.comments('motd')} {rdoc.comments('port')} {rdoc.to_canonical()!r}")

	# A set in a file straight from init changes that line only, though init writes an optional key as a comment between 2 lines of its block (2026122416312715). Same fixture in every runner.
	test_id("dh2q8", "a_set_in_an_init_file_keeps_its_lines")
	itext, _ = shcl.generate(shcl.Document.parse("field: srv.host\n\ttype: string\n\trequired: yes\nfield: srv.size\n\ttype: int\nfield: srv.port\n\ttype: int\n\trequired: yes\n"))
	idoc = shcl.Document.parse_keep_lines(itext, shcl.Strictness.Standard)
	idoc.set_int("srv.port", 80)
	igot, ikept = idoc.to_text_keep_lines()
	if "# srv.size:\n" not in itext or not ikept or igot != itext.replace("srv.port:\n", "srv.port: 80\n"):
		fails.append(f"a_set_in_an_init_file_keeps_its_lines: {ikept} {igot!r}")

	# Bad-op dimension: each write-bad.ops line, applied alone to the case input, must be rejected (bad value, bad datetime, or unusable path) and leave the document unchanged.
	test_id("dd5h8", "a_misspelled_op_is_told_apart_from_a_refusal")
	# The names-no-op guard below only works while a misspelled op still gets a different result from an ordinary refusal.
	opdoc = shcl.Document.parse("a: 1\n")
	err = try_apply_op(opdoc, "itn\ta\t1")
	if err is None or not err.startswith(_UNKNOWN_OP):
		fails.append(f"a misspelled op read as a refusal: {err}")
	err = try_apply_op(opdoc, "int\ta\tx")
	if err is None or err.startswith(_UNKNOWN_OP):
		fails.append(f"a refusal read as a misspelled op: {err}")
	test_id_end()
	for case in cases:
		if case["write_bad_ops"] is None:
			continue
		for n, line in enumerate(case["write_bad_ops"].split("\n")):
			line = line[:-1] if line.endswith("\r") else line
			if _blank_op(line) or _comment_op(line):
				continue
			doc = shcl.Document.parse(case["input"])
			before = doc.to_canonical()
			err = try_apply_op(doc, line)
			if err is None:
				fails.append(f"{case['name']}: write-bad.ops line {n + 1} was accepted: {line}")
			elif err.startswith(_UNKNOWN_OP):
				fails.append(f"{case['name']}: write-bad.ops line {n + 1} names no op: {line}")
			if doc.to_canonical() != before:
				fails.append(f"{case['name']}: write-bad.ops line {n + 1} changed the document: {line}")

	# Layered-load dimension: fold the layer files (lowest first) and input.shcl (highest file layer) via the library merge, apply the path=value overrides as the top layer, and match the golden merged canonical.
	for case in cases:
		if case["expected_merged"] is None:
			continue
		texts = list(case["layers"]) + [case["input"]]
		doc = shcl.Document.parse(texts[0])
		for t in texts[1:]:
			doc.merge(shcl.Document.parse(t))
		for line in case["merge_sets"].split("\n"):
			if line == "" or line.startswith("#"):
				continue
			eq = line.find("=")
			if eq < 0:
				raise SystemExit(f"{case['name']}: bad merge.sets line: {line}")
			if not doc.set_string(line[:eq], line[eq + 1:]):
				raise SystemExit(f"{case['name']}: merge.set did not apply: {line}")
		got = doc.to_canonical()
		# Read the merged document itself too, rather than only its text. A merged arena has dropped nodes, a rebuilt index, and cloned child lists, and only a read walks those. instances() is left out because it returns the source spelling, which canonical output may rewrite. Same fixture in every runner.
		mback = shcl.Document.parse(got)
		if doc.paths() != mback.paths():
			fails.append(f"{case['name']}: merged paths differ from a reparse")
		for mp in doc.paths():
			if doc.count(mp) != mback.count(mp):
				fails.append(f"{case['name']}: merged count {mp}")
			if doc.children(mp) != mback.children(mp):
				fails.append(f"{case['name']}: merged children {mp}")
			mx, my = doc.read_string(mp), mback.read_string(mp)
			if (mx.value, mx.status) != (my.value, my.status):
				fails.append(f"{case['name']}: merged read {mp}")
			mx, my = doc.read_string_array(mp), mback.read_string_array(mp)
			if (mx.value, mx.status, mx.slots) != (my.value, my.status, my.slots):
				fails.append(f"{case['name']}: merged array read {mp}")
		if got != case["expected_merged"]:
			fails.append(f"{case['name']}: merged output differs from expected-merged.shcl")
		if shcl.Document.parse(got).to_canonical() != got:
			fails.append(f"{case['name']}: merged output is not a fmt fixpoint")

	# Generation dimension: generate on the schema must reproduce the golden
	# starter config, and that output must itself load cleanly.
	for case in cases:
		if case["init_schema"] is None:
			continue
		text, ifaults = shcl.generate(shcl.Document.parse(case["init_schema"]))
		if ifaults:
			fails.append(f"{case['name']}: init schema has faults")
			continue
		if text != case["expected_init"]:
			fails.append(f"{case['name']}: init output differs from expected-init.shcl")
		# The footer is the only difference the flag makes: everything before
		# it is byte-for-byte what the default run produced.
		bare, _ = shcl.generate(shcl.Document.parse(case["init_schema"]), True)
		if not bare or not text.startswith(bare):
			fails.append(f"{case['name']}: --no-banner output is not a prefix of the default")
		elif "This config file format is SHCL." not in text[len(bare):]:
			fails.append(f"{case['name']}: default init output is missing the format footer")
		# Valid SHCL, and not so much as a hint: a starter that hints on its own
		# first lines (H002 from a parent re-opened after another field) teaches
		# a reader to ignore them.
		gdoc = shcl.Document.parse(text)
		if gdoc.diagnostics():
			fails.append(f"{case['name']}: generated starter does not load cleanly: {gdoc.diagnostics()}")
		# And it must satisfy the very schema that produced it - case 026's
		# golden once failed its own schema (repeat lower bound and a
		# materialized wildcard were ignored).
		sdoc = shcl.Document.parse(case["init_schema"])
		if any(d.severity == shcl.Severity.Error for d in gdoc.validate(sdoc)):
			fails.append(f"{case['name']}: generated starter fails its own schema")

	# Migration dimension: migrate on the input must reproduce the golden byte
	# for byte, and the golden's load diagnostics are pinned beside it, so a
	# rewrite that no longer loads cannot pass. A fmt fixpoint is not required,
	# since migrate keeps the author's layout; the migrate fixpoint is checked
	# next.
	for case in cases:
		if case["expected_migrate"] is None:
			continue
		got = shcl.migrate(case["input"], "2.0").text
		if got != case["expected_migrate"]:
			fails.append(f"{case['name']}: migrate output differs from expected-migrate.shcl")
		if _diag_text(got) != case["expected_migrate_diags"]:
			fails.append(f"{case['name']}: migrated text's diagnostics differ from expected-migrate-diags.txt")
	for case in cases:
		once = shcl.migrate(case["input"], "2.0").text
		if shcl.migrate(once, "2.0").text != once:
			fails.append(f"{case['name']}: migrate changes its own output")
	# Over every input, not only the migrate cases: the stamp is the one
	# difference, and a file is current exactly when its Format line says so.
	for case in cases:
		for from_v2 in (True, False):
			stamped = shcl.migrate(case["input"], v2_from(from_v2))
			unstamped = shcl.migrate_unstamped(case["input"], v2_from(from_v2))
			if (unstamped.current, unstamped.ambiguous, unstamped.lost, unstamped.unfinished) != (
				stamped.current,
				stamped.ambiguous,
				stamped.lost,
				stamped.unfinished,
			):
				fails.append(f"{case['name']}: counts differ without the stamp")
			if shcl.FORMAT_LINE_HEAD in unstamped.text and shcl.FORMAT_LINE_HEAD not in case["input"]:
				fails.append(f"{case['name']}: migrate_unstamped wrote a Format line")
			# The stamp's lines end the way most of the input's lines do.
			crlf = case["input"].count("\r\n")
			eol = "\r\n" if crlf > case["input"].count("\n") - crlf else "\n"
			stamp_want = unstamped.text
			if not stamped.current and stamped.text != unstamped.text:
				stamp_old = shcl.read_format_version(case["input"])
				stamp_in = _stamped_in_place(unstamped.text, stamp_old.line) if stamp_old.status is shcl.Status.Good else None
				stamp_add = stamp_in is None
				if stamp_in is not None:
					stamp_want = stamp_in
				stamp_changed = unstamped.text != case["input"]
				if (stamp_add or stamp_changed) and stamp_want and not stamp_want.endswith("\n"):
					stamp_want += eol
				if stamp_add:
					stamp_want += shcl.FORMAT_LINE + eol
				if stamp_changed:
					stamp_want += shcl.MIGRATED_LINE + eol
			if stamped.text != stamp_want:
				fails.append(f"{case['name']}: the stamp is not the only difference")
			named = shcl.format_version(case["input"])
			if stamped.current != (named is not None and named >= shcl.FORMAT_MAJOR):
				fails.append(f"{case['name']}: current disagrees with format_version")

	# Diagnostics: count, line, severity, and stable code per case - the same
	# shape `check` prints to stdout at Standard (its cross-binding contract).
	for case in cases:
		if _diag_text(case["input"]) != case["expected_diags"]:
			fails.append(f"{case['name']}: diagnostics differ from expected-diags.txt")

	# Schema dimension: golden = the exact `check --schema` stdout at Standard
	# (doc parse diags, then validation diags, then the summary). A schema that
	# does not load cleanly is a single V099, mirroring the CLI. It comes from
	# validate() itself, and load_and_validate has to give the same list, so
	# every entry point is held to the one golden.
	for case in cases:
		if case["schema"] is None:
			continue
		doc = shcl.Document.parse(case["input"])
		diags = list(doc.diagnostics())
		sdoc = shcl.Document.parse(case["schema"])
		diags.extend(doc.validate(sdoc))
		if not any(sd.severity == shcl.Severity.Error for sd in sdoc.diagnostics()):
			shcl.suppress_declared_repeats(sdoc, diags)
			shcl.suppress_declared_reopens(sdoc, diags)
		got = ""
		errors = 0
		for d in diags:
			got += f"line {d.line}: {d.severity.name}: {d.code}\n"
			if d.severity == shcl.Severity.Error:
				errors += 1
		one_shot = shcl.Document.load_and_validate(case["input"], case["schema"], shcl.Strictness.Standard)
		lv = "".join(f"line {d.line}: {d.severity.name}: {d.code}\n" for d in one_shot.diagnostics())
		if lv != got:
			fails.append(f"{case['name']}: load_and_validate disagrees with parse then validate")
		if errors > 0:
			got += f"failed: {len(diags)} diagnostic(s), {errors} error(s)\n"
		else:
			got += f"ok ({len(diags)} diagnostic(s))\n"
		if got != case["expected_validate"]:
			fails.append(f"{case['name']}: validation output differs from expected-validate.txt")

	# The canonical formatter must match expected.shcl and be a fixpoint.
	for case in cases:
		got = shcl.Document.parse(case["input"]).to_canonical()
		if got != case["expected"]:
			fails.append(f"{case['name']}: canonical output differs from expected.shcl")
		again = shcl.Document.parse(got).to_canonical()
		if again != got:
			fails.append(f"{case['name']}: formatter is not idempotent")

	# Typed reads must match expected value + status.
	for case in cases:
		for n, line in enumerate(case["reads"].split("\n")):
			if n == 0 or not line.strip():
				continue
			cols = line.split("\t")
			if len(cols) < 4:
				fails.append(f"{case['name']}: reads.tsv line {n + 1} too short")
				continue
			query, kind, expected, status = cols[0], cols[1], cols[2], cols[3]
			level = parse_level(cols[4] if len(cols) > 4 else None)
			at = f"{case['name']}: reads.tsv line {n + 1} ({query} {kind})"

			if kind == "load":
				try:
					shcl.Document.parse_with(case["input"], level)
					ok = True
				except shcl.LoadError:
					ok = False
				want = {"ok": True, "fail": False}.get(expected)
				if want is None:
					fails.append(f"{at}: bad load expectation '{expected}'")
				elif ok != want:
					fails.append(f"{at}: load outcome (got {ok}, want {want})")
				continue

			try:
				doc = shcl.Document.parse_with(case["input"], level)
			except shcl.LoadError as e:
				fails.append(f"{at}: load failed but reads.tsv has reads there: {e}")
				continue

			if kind == "schema":
				got = shcl.schema_ref(case["input"]) or "-"
				if got != expected:
					fails.append(f"{at}: schema got {got!r} want {expected!r}")
				continue
			if kind == "lost":
				if str(doc.lost_count()) != expected:
					fails.append(f"{at}: lost got {doc.lost_count()} want {expected}")
				continue
			if kind == "count":
				if str(doc.count(query)) != expected:
					fails.append(f"{at}: count got {doc.count(query)} want {expected}")
				# A status other than `-` pins the read_ twin too.
				rc = doc.read_count(query)
				if status != "-" and (str(rc.value), rc.status.name) != (expected, status):
					fails.append(f"{at}: read_count got {rc.value} {rc.status.name} want {expected} {status}")
				continue
			if kind == "instances":
				got = "|".join(doc.instances(query))
				if got != expected:
					fails.append(f"{at}: instances got {got!r} want {expected!r}")
				ri = doc.read_instances(query)
				if status != "-" and ("|".join(ri.value), ri.status.name) != (expected, status):
					fails.append(f"{at}: read_instances got {ri.value!r} {ri.status.name} want {expected!r} {status}")
				continue
			if kind == "children":
				got = "|".join(doc.children(query))
				if got != expected:
					fails.append(f"{at}: children got {got!r} want {expected!r}")
				rk = doc.read_children(query)
				if status != "-" and ("|".join(rk.value), rk.status.name) != (expected, status):
					fails.append(f"{at}: read_children got {rk.value!r} {rk.status.name} want {expected!r} {status}")
				continue
			if kind == "paths":
				got = "|".join(doc.paths())
				if got != expected:
					fails.append(f"{at}: paths got {got!r} want {expected!r}")
				continue
			if kind == "instance_paths":
				got = "|".join(doc.instance_paths())
				if got != expected:
					fails.append(f"{at}: instance_paths got {got!r} want {expected!r}")
				continue
			if kind == "comments":
				got = "|".join(doc.comments(query))
				if got != expected:
					fails.append(f"{at}: comments got {got!r} want {expected!r}")
				# A status other than `-` pins read_comments too.
				rm = doc.read_comments(query)
				if status != "-" and ("|".join(rm.value), rm.status.name) != (expected, status):
					fails.append(f"{at}: read_comments got {rm.value!r} {rm.status.name} want {expected!r} {status}")
				continue

			got_value, got_status, got_slots = scalar_read(doc, kind, query)
			if got_status.name != status:
				fails.append(f"{at}: status got {got_status.name} want {status}")
			if expected != "-" and got_value != expected:
				fails.append(f"{at}: value got {got_value!r} want {expected!r}")
			# Optional 6th column: per-slot statuses, |-joined (needs col 5 set).
			if len(cols) > 5:
				got = "|".join(st.name for st in got_slots)
				if got != cols[5]:
					fails.append(f"{at}: slots got {got!r} want {cols[5]!r}")

	corpus_lines()
	if fails:
		for f in fails:
			sys.stderr.write("FAIL " + f + "\n")
		sys.stderr.write(f"conformance: {len(fails)} failure(s)\n")
		return 1
	test_id("daqry", "paths_enumeration_shape")
	# paths(): file order, deduplicated, non-bare segments quoted so every
	# path resolves. Same fixture is pinned in every runner.
	pdoc = shcl.Document.parse('a: 1\na.b: 2\n"q n": 3\nx:\n\tb: 4\nx.b: 5\n')
	if pdoc.paths() != ["a", "a.b", '"q n"', "x", "x.b"]:
		raise SystemExit(f"paths() fixture mismatch: {pdoc.paths()}")
	for p in pdoc.paths():
		if pdoc.count(p) < 1:
			raise SystemExit("emitted path does not resolve: " + p)
	# quote_segment: same spelling both directions, injection-safe.
	if (shcl.quote_segment("port"), shcl.quote_segment("q n"), shcl.quote_segment("a.b")) != ("port", '"q n"', '"a.b"'):
		raise SystemExit("quote_segment spelling drift")
	qr = pdoc.read_int(shcl.quote_segment("q n"))
	if (qr.value, qr.status) != (3, shcl.Status.Good):
		raise SystemExit("quoted segment read failed")
	test_id("daqvm", "one_shot_load_and_validate")
	# One combined diagnostics list (parse first, then validation) and an
	# error predicate, so recover-and-continue can't read as success by
	# accident. Same fixture in every runner.
	otext = ": nope\nport: x\n"
	oschema = "field: port\n\ttype: int\n"
	odoc = shcl.Document.load_and_validate(otext, oschema, shcl.Strictness.Standard)
	ocodes = [d.code for d in odoc.diagnostics()]
	if ocodes != ["E014", "V003"]:
		raise SystemExit(f"load_and_validate codes got {ocodes}")
	if odoc.error_count() != 2:
		raise SystemExit(f"error_count got {odoc.error_count()}")
	if odoc.read_string("port").value != "x":  # doc still usable
		raise SystemExit("load_and_validate doc not readable")
	# Commented out 2026-10-08: Strict raises here as it does in parse_with
	# (2026100717500012); strict_fails_the_same_from_every_entry_point has it.
	# # Strict never raises here; the diagnostics are the answer.
	# ostrict = shcl.Document.load_and_validate(otext, oschema, shcl.Strictness.Strict)
	# if ostrict.error_count() < 2:
	# 	raise SystemExit(f"strict error_count got {ostrict.error_count()}")
	try:
		shcl.Document.load_and_validate(otext, oschema, shcl.Strictness.Strict)
		raise SystemExit("strict load_and_validate did not raise")
	except shcl.LoadError as e:
		if e.document is None or e.document.error_count() != 2:
			raise SystemExit("strict load_and_validate lost its document") from e
	# An empty schema declares nothing and validates nothing.
	oplain = shcl.Document.load_and_validate("a: 1\n", "", shcl.Strictness.Standard)
	if (oplain.error_count(), len(oplain.diagnostics())) != (0, 0):
		raise SystemExit("empty-schema load_and_validate not clean")
	test_id("ddp9y", "strict_fails_the_same_from_every_entry_point")
	# Strict fails the load on any error diagnostic, from every entry point,
	# with the document inside the error. The file tier and the one-shot gave
	# a plain document where parse_with raised. Same fixture in every runner.
	with tempfile.TemporaryDirectory() as std_dir:
		sf = os.path.join(std_dir, "t.shcl")
		stext = ": nope\nport: 1\n"
		with open(sf, "w", encoding="utf-8", newline="") as fh:
			fh.write(stext)
		sschema = "field: port\n\ttype: int\n"
		strict = shcl.Strictness.Strict
		D = shcl.Document
		sruns = [
			("parse_with", lambda: D.parse_with(stext, strict)),
			("parse_limited", lambda: D.parse_limited(stext, strict)),
			("parse_keep_lines", lambda: D.parse_keep_lines(stext, strict)),
			("load_and_validate", lambda: D.load_and_validate(stext, sschema, strict)),
			("load_and_validate_with", lambda: D.load_and_validate_with(stext, D.parse(sschema), strict)),
			("load_file_with", lambda: D.load_file_with(sf, strict)),
			("load_file_keep_lines", lambda: D.load_file_keep_lines(sf, strict)),
		]
		for sname, srun in sruns:
			try:
				srun()
				raise SystemExit(f"{sname}: a strict load with an error did not raise")
			except shcl.LoadError as e:
				if [d.code for d in e.diagnostics] != ["E014"]:
					raise SystemExit(f"{sname}: diagnostics {[d.code for d in e.diagnostics]}") from e
				if e.document is None or e.document.get_int("port") != 1:
					raise SystemExit(f"{sname}: the document does not come back") from e
		# A schema finding is an error in the same list, so it fails the
		# one-shot at Strict too.
		try:
			D.load_and_validate("port: x\n", sschema, strict)
			raise SystemExit("a schema finding at Strict did not raise")
		except shcl.LoadError as e:
			if [d.code for d in e.diagnostics] != ["V003"]:
				raise SystemExit(f"schema finding at Strict: {[d.code for d in e.diagnostics]}") from e
		# Below Strict nothing fails, and the file status says HadErrors.
		standard = shcl.Strictness.Standard
		D.parse_with(stext, standard)
		D.parse_limited(stext, standard)
		D.parse_keep_lines(stext, standard)
		if D.load_and_validate(stext, sschema, standard).error_count() != 1:
			raise SystemExit("load_and_validate at Standard")
		if D.load_file_with(sf, standard)[1] != shcl.FileStatus.HadErrors:
			raise SystemExit("load_file_with at Standard")
		if D.load_file_keep_lines(sf, standard)[1] != shcl.FileStatus.HadErrors:
			raise SystemExit("load_file_keep_lines at Standard")
		# A file that could not be read has no diagnostics, so Strict gives
		# its status like any other level.
		snone = os.path.join(std_dir, "none.shcl")
		if D.load_file_with(snone, strict)[1] != shcl.FileStatus.NotFound:
			raise SystemExit("load_file_with on a missing file")
		if D.load_file_keep_lines(snone, strict)[1] != shcl.FileStatus.NotFound:
			raise SystemExit("load_file_keep_lines on a missing file")
	test_id("ddyf2", "load_and_validate_with_matches_the_text_form")
	# The parsed-schema form gives what the text form gives: the same
	# combined list and the same strict answer, over every corpus schema at
	# every level, with one schema document reused across the loads. Same
	# fixture in every runner.

	def lvw_answer(run, *args):
		try:
			doc = run(*args)
			failed = False
		except shcl.LoadError as e:
			doc = e.document
			failed = True
		return (failed, [shcl.format_diagnostic(d) for d in doc.diagnostics()], doc.to_canonical())

	lvw_levels = (shcl.Strictness.Loose, shcl.Strictness.Standard, shcl.Strictness.Strict)
	lvw_compared = 0
	for case in cases:
		if case["schema"] is None:
			continue
		lvw_schema = shcl.Document.parse(case["schema"])
		for level in lvw_levels:
			want = lvw_answer(shcl.Document.load_and_validate, case["input"], case["schema"], level)
			got = lvw_answer(shcl.Document.load_and_validate_with, case["input"], lvw_schema, level)
			if got != want:
				raise SystemExit(f"{case['name']} at {level}: load_and_validate_with gave {got}, want {want}")
			lvw_compared += 1
	if lvw_compared <= 30:
		raise SystemExit(f"only {lvw_compared} corpus schema loads compared")
	# A validation error alone fails both at Strict, and a schema that does
	# not load gives both the lone V099.
	lvw_int = "field: port\n\ttype: int\n"
	for ltext, lschema in (("port: x\n", lvw_int), (": nope\nport: x\n", lvw_int), ("port: 1\n", 'field: "port\n')):
		for level in lvw_levels:
			want = lvw_answer(shcl.Document.load_and_validate, ltext, lschema, level)
			got = lvw_answer(shcl.Document.load_and_validate_with, ltext, shcl.Document.parse(lschema), level)
			if got != want:
				raise SystemExit(f"{ltext!r} against {lschema!r} at {level}: got {got}, want {want}")
	try:
		shcl.Document.load_and_validate_with("port: x\n", shcl.Document.parse(lvw_int), shcl.Strictness.Strict)
		raise SystemExit("load_and_validate_with: a schema finding at Strict did not raise")
	except shcl.LoadError as e:
		if [d.code for d in e.diagnostics] != ["V003"]:
			raise SystemExit(f"load_and_validate_with at Strict: {[d.code for d in e.diagnostics]}") from e
	# Only the text form skips an empty schema. An empty schema document
	# declares nothing, so validate() and this call find every field unknown.
	lvw_empty = shcl.Document.load_and_validate_with("a: 1\n", shcl.Document.parse(""), shcl.Strictness.Standard)
	if [d.code for d in lvw_empty.diagnostics()] != ["V001"]:
		raise SystemExit(f"empty schema document: {[d.code for d in lvw_empty.diagnostics()]}")
	test_id("dd527", "one_shot_load_reports_a_broken_schema")
	# A schema that does not load would otherwise drop the constraints on its
	# broken lines, or report every field as unknown - blaming the document.
	# Same fixture in every runner.
	bschema = "field: apikey\n\ttype: string\n  required: true\n"
	bdoc = shcl.Document.load_and_validate("host: example\n", bschema, shcl.Strictness.Standard)
	bds = bdoc.diagnostics()
	if [d.code for d in bds] != ["V099"]:
		raise SystemExit(f"broken schema: expected only the schema fault, got {[d.code for d in bds]}")
	if bdoc.error_count() != 1:
		raise SystemExit(f"broken schema: error_count got {bdoc.error_count()}")
	# A schema that loads still validates normally.
	if shcl.Document.load_and_validate("host: example\n", "field: host\n", shcl.Strictness.Standard).error_count() != 0:
		raise SystemExit("loading schema: load_and_validate not clean")
	# An empty schema still means "skip validation", not "everything unknown".
	if shcl.Document.load_and_validate("host: example\n", "", shcl.Strictness.Standard).error_count() != 0:
		raise SystemExit("empty schema: load_and_validate not clean")
	test_id("ddnza", "validate_and_generate_report_a_broken_schema")
	# The quote never closes, so the max line is lost and a parse then
	# validate passed 99999 with no word. Same fixture in every runner.
	qschema = shcl.Document.parse('field: port\n\ttype: int\n\tmax: "65535\n')
	qvs = shcl.Document.parse("port: 99999\n").validate(qschema)
	if [(d.line, d.severity, d.code) for d in qvs] != [(0, shcl.Severity.Error, "V099")]:
		raise SystemExit(f"broken schema: validate got {[d.code for d in qvs]}, want a lone V099")
	qtext, qfaults = shcl.generate(qschema, True)
	if qtext != "" or [d.code for d in qfaults] != ["V099"]:
		raise SystemExit(f"broken schema: generate got {qtext!r}, {[d.code for d in qfaults]}, want a lone V099")
	# A document that came through load_and_validate holds V codes of its own,
	# and they are not load errors when it is used as a schema.
	qchecked = shcl.Document.load_and_validate("field: port\n", "field: other\n", shcl.Strictness.Standard)
	if not qchecked.diagnostics() or qchecked.diagnostics()[0].code != "V001":
		raise SystemExit("checked schema: want V001 first")
	if shcl.Document.parse("port: 1\n").validate(qchecked):
		raise SystemExit("checked schema as a schema: validate not clean")
	test_id("dd528", "nul_name_does_not_satisfy_a_dotted_schema_path")
	# The unknown-field chain key is length-prefixed, not NUL-joined: a single
	# field whose name literally contains a NUL must not impersonate the
	# two-segment path x.y. Same fixture in every runner.
	nschema = shcl.Document.parse("field: x.y\n")
	nvs = shcl.Document.parse("\"x\x00y\": 1\n").validate(nschema)
	if len(nvs) != 1:
		raise SystemExit(f"NUL-bearing name slipped past the sweep: {[d.code for d in nvs]}")
	if nvs[0].code != "V001" or not nvs[0].message.startswith("unknown field "):
		raise SystemExit(f"NUL name: got {nvs[0].code} {nvs[0].message!r}")
	# The genuinely two-segment spelling still validates clean.
	if shcl.Document.parse("x:\n\ty: 1\n").validate(nschema) != []:
		raise SystemExit("x.y did not validate clean")
	test_id("dd529", "docstrings_come_first")
	# A docstring below the first statement is an inert expression, and the
	# method has no documentation. merge lost its own that way, and no linter
	# says so.
	if not (shcl.Document.merge.__doc__ or "").strip():
		raise SystemExit("Document.merge has no docstring")
	with open(shcl.__file__, encoding="utf-8") as src:
		stree = ast.parse(src.read())
	for snode in ast.walk(stree):
		if isinstance(snode, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)):
			for sst in snode.body[1:]:
				if isinstance(sst, ast.Expr) and isinstance(sst.value, ast.Constant) and isinstance(sst.value.value, str):
					raise SystemExit(f"shcl.py:{sst.lineno}: a string statement below the first one documents nothing")
	test_id("ddp6b", "bad_path_reads_say_bad_path")
	# A path the scanner refuses, or one with a value part, is BadPath on every
	# read with a status, where a path that parses and finds nothing stays
	# NotFound. The no-status calls give their empty answer and _or its
	# default. Same fixture in every runner.
	bpdoc = shcl.Document.parse("site: a\n\tport: 1\n")
	if bpdoc.read_int("site(0).port").status is not shcl.Status.Good:
		raise SystemExit(f"site(0).port {bpdoc.read_int('site(0).port')!r}")
	if bpdoc.read_int("nope").status is not shcl.Status.NotFound:
		raise SystemExit(f"nope {bpdoc.read_int('nope')!r}")
	for bpath in ("site[0].port", "site(.port", "site..port", "", "user name", "site.port: 1", "h:p"):
		bpr = bpdoc.read_int(bpath)
		if (bpr.status, bpr.value, bpr.raw) != (shcl.Status.BadPath, 0, None):
			raise SystemExit(f"read_int({bpath!r}) {bpr!r}")
		for bpread in (
			bpdoc.read_float, bpdoc.read_bool, bpdoc.read_string, bpdoc.read_raw,
			bpdoc.read_raw_info, bpdoc.read_datetime, bpdoc.read_duration, bpdoc.read_size,
			bpdoc.read_float_array, bpdoc.read_bool_array, bpdoc.read_string_array,
			bpdoc.read_datetime_array,
		):
			if bpread(bpath).status is not shcl.Status.BadPath:
				raise SystemExit(f"{bpread.__name__}({bpath!r}) {bpread(bpath)!r}")
		bpa = bpdoc.read_int_array(bpath)
		if (bpa.status, bpa.value, bpa.slots) != (shcl.Status.BadPath, [], []):
			raise SystemExit(f"read_int_array({bpath!r}) {bpa!r}")
		for bpget in (bpdoc.get_int, bpdoc.get_string_array):
			bpraised = None
			try:
				bpget(bpath)
			except shcl.StatusError as e:
				bpraised = e.status
			if bpraised is not shcl.Status.BadPath:
				raise SystemExit(f"{bpget.__name__}({bpath!r}) raised {bpraised}")
		if bpdoc.get_int(bpath, 8) != 8 or bpdoc.get_int_or(bpath, 8) != 8:
			raise SystemExit(f"get_int default ({bpath!r})")
		if bpdoc.count(bpath) != 0 or bpdoc.instances(bpath) != []:
			raise SystemExit(f"count/instances ({bpath!r})")
		if bpath and bpdoc.children(bpath) != []:
			raise SystemExit(f"children({bpath!r}) {bpdoc.children(bpath)}")
	# The empty path is the top level for children(), as documented.
	if bpdoc.children("") != ["site"]:
		raise SystemExit(f"children('') {bpdoc.children('')}")
	# Last in the order, so a worst-of aggregate puts it on top; its value is
	# the CLI's usage exit.
	if list(shcl.Status)[-1] is not shcl.Status.BadPath or shcl.Status.BadPath.value != 1:
		raise SystemExit(f"BadPath order or value {list(shcl.Status)}")
	test_id("ddq62", "list_reads_say_bad_path")
	# The list reads' status twins: BadPath for a path that cannot be read,
	# NotFound for one that matches nothing, Good otherwise, with the value the
	# plain call gives. Same fixture in every runner.
	ldoc = shcl.Document.parse("site: a\n\tport: 1\nsite: b\n")
	lgood = shcl.Status.Good
	lc = ldoc.read_count("site")
	if (lc.value, lc.status, lc.line) != (2, lgood, 0):
		raise SystemExit(f"read_count(site) {lc!r}")
	lc = ldoc.read_count("site(0)")
	if (lc.value, lc.status, lc.line) != (1, lgood, 1):
		raise SystemExit(f"read_count(site(0)) {lc!r}")
	# An unresolved wildcard slot still counts, as in count().
	lc = ldoc.read_count("site(*).port")
	if (lc.value, lc.status) != (2, lgood):
		raise SystemExit(f"read_count(site(*).port) {lc!r}")
	for lpath in ("nope", "nope(*)"):
		if ldoc.read_count(lpath).status is not shcl.Status.NotFound:
			raise SystemExit(f"read_count({lpath!r}) {ldoc.read_count(lpath)!r}")
	li = ldoc.read_instances("site")
	if (li.value, li.status) != (["a", "b"], lgood):
		raise SystemExit(f"read_instances(site) {li!r}")
	li = ldoc.read_instances("site(*).port")
	if (li.value, li.status) != (["1", ""], lgood):
		raise SystemExit(f"read_instances(site(*).port) {li!r}")
	if ldoc.read_instances("nope").status is not shcl.Status.NotFound:
		raise SystemExit(f"read_instances(nope) {ldoc.read_instances('nope')!r}")
	lk = ldoc.read_children("site(0)")
	if (lk.value, lk.status, lk.line) != (["port"], lgood, 1):
		raise SystemExit(f"read_children(site(0)) {lk!r}")
	# An empty section is Good, a missing one NotFound.
	lk = ldoc.read_children("site(1)")
	if (lk.value, lk.status) != ([], lgood):
		raise SystemExit(f"read_children(site(1)) {lk!r}")
	if ldoc.read_children("nope").status is not shcl.Status.NotFound:
		raise SystemExit(f"read_children(nope) {ldoc.read_children('nope')!r}")
	lk = ldoc.read_children("")
	if ("|".join(lk.value), lk.status) != ("site|site", lgood):
		raise SystemExit(f"read_children('') {lk!r}")
	for lpath in ("site[0].port", "site(.port", "site..port", "", "user name", "site.port: 1", "h:p"):
		lc = ldoc.read_count(lpath)
		if (lc.value, lc.status, lc.slots) != (0, shcl.Status.BadPath, []):
			raise SystemExit(f"read_count({lpath!r}) {lc!r}")
		li = ldoc.read_instances(lpath)
		if (li.value, li.status) != ([], shcl.Status.BadPath):
			raise SystemExit(f"read_instances({lpath!r}) {li!r}")
		lk = ldoc.read_children(lpath)
		if lpath and (lk.value, lk.status) != ([], shcl.Status.BadPath):
			raise SystemExit(f"read_children({lpath!r}) {lk!r}")
	test_id("ddrhc", "path_twins_say_bad_path")
	# The other path calls' status twins: BadPath for a path that cannot be
	# read, NotFound for one that reaches nothing, Multiple where a single-node
	# call meets several. Same fixture in every runner.
	ptext = "# about site\nsite: a\n\tport: 1\nsite: b\nName: x\n"
	pdoc = shcl.Document.parse(ptext)
	pgood, pnf, pmul, pbad = shcl.Status.Good, shcl.Status.NotFound, shcl.Status.Multiple, shcl.Status.BadPath
	pl = pdoc.read_line("site(0)")
	if (pl.value, pl.status, pl.line) != (2, pgood, 2):
		raise SystemExit(f"read_line(site(0)) {pl!r}")
	pl = pdoc.read_line("site")
	if (pl.value, pl.status) != (0, pmul):
		raise SystemExit(f"read_line(site) {pl!r}")
	if pdoc.read_line("site(*).port").status is not pmul:
		raise SystemExit(f"read_line(site(*).port) {pdoc.read_line('site(*).port')!r}")
	if pdoc.read_line("nope").status is not pnf:
		raise SystemExit(f"read_line(nope) {pdoc.read_line('nope')!r}")
	pa = pdoc.read_authored_name("name")
	if (pa.value, pa.status, pa.line) != ("Name", pgood, 5):
		raise SystemExit(f"read_authored_name(name) {pa!r}")
	pa = pdoc.read_authored_name("site")
	if (pa.value, pa.status) != ("", pmul):
		raise SystemExit(f"read_authored_name(site) {pa!r}")
	if pdoc.read_authored_name("nope").status is not pnf:
		raise SystemExit(f"read_authored_name(nope) {pdoc.read_authored_name('nope')!r}")
	pls = pdoc.read_lines("site")
	if (pls.value, pls.status) != ([2, 4], pgood):
		raise SystemExit(f"read_lines(site) {pls!r}")
	# An unresolved wildcard slot still counts, as in read_count().
	pls = pdoc.read_lines("site(*).port")
	if (pls.value, pls.status) != ([3, 0], pgood):
		raise SystemExit(f"read_lines(site(*).port) {pls!r}")
	for ppath in ("nope", "nope(*)"):
		if pdoc.read_lines(ppath).status is not pnf:
			raise SystemExit(f"read_lines({ppath!r}) {pdoc.read_lines(ppath)!r}")
	pc = pdoc.read_comments("site")
	if (pc.value, pc.status) != (["# about site"], pgood):
		raise SystemExit(f"read_comments(site) {pc!r}")
	# A node with no comment is Good, a missing one NotFound, and so is a
	# wildcard whose slots all miss.
	pc = pdoc.read_comments("site(1)")
	if (pc.value, pc.status, pc.line) != ([], pgood, 4):
		raise SystemExit(f"read_comments(site(1)) {pc!r}")
	for ppath in ("nope", "site(*).nope"):
		if pdoc.read_comments(ppath).status is not pnf:
			raise SystemExit(f"read_comments({ppath!r}) {pdoc.read_comments(ppath)!r}")
	pe = pdoc.read_exists("site(*).port")
	if (pe.value, pe.status, pe.line) != (True, pgood, 3):
		raise SystemExit(f"read_exists(site(*).port) {pe!r}")
	pe = pdoc.read_exists("site(*).nope")
	if (pe.value, pe.status) != (False, pnf):
		raise SystemExit(f"read_exists(site(*).nope) {pe!r}")
	if pdoc.read_exists("nope").status is not pnf:
		raise SystemExit(f"read_exists(nope) {pdoc.read_exists('nope')!r}")
	for ppath in ("site[0].port", "site(.port", "site..port", "", "user name", "site.port: 1", "h:p"):
		pl = pdoc.read_line(ppath)
		if (pl.value, pl.status, pl.slots) != (0, pbad, []):
			raise SystemExit(f"read_line({ppath!r}) {pl!r}")
		pa = pdoc.read_authored_name(ppath)
		if (pa.value, pa.status) != ("", pbad):
			raise SystemExit(f"read_authored_name({ppath!r}) {pa!r}")
		pls = pdoc.read_lines(ppath)
		if (pls.value, pls.status) != ([], pbad):
			raise SystemExit(f"read_lines({ppath!r}) {pls!r}")
		pc = pdoc.read_comments(ppath)
		if (pc.value, pc.status) != ([], pbad):
			raise SystemExit(f"read_comments({ppath!r}) {pc!r}")
		pe = pdoc.read_exists(ppath)
		if (pe.value, pe.status) != (False, pbad):
			raise SystemExit(f"read_exists({ppath!r}) {pe!r}")
		pr = pdoc.try_clear_comments(ppath)
		if (pr.value, pr.status) != (0, pbad):
			raise SystemExit(f"try_clear_comments({ppath!r}) {pr!r}")
		pr = pdoc.try_remove(ppath)
		if (pr.value, pr.status) != (0, pbad):
			raise SystemExit(f"try_remove({ppath!r}) {pr!r}")
	if pdoc.to_canonical() != shcl.Document.parse(ptext).to_canonical():
		raise SystemExit(f"a bad path changed the document:\n{pdoc.to_canonical()}")
	# A node a setter built has no source line, and says Good.
	if pdoc.set_int("built", 1) is not shcl.SetStatus.Ok:
		raise SystemExit("set_int(built)")
	pl = pdoc.read_line("built")
	if (pl.value, pl.status) != (0, pgood):
		raise SystemExit(f"read_line(built) {pl!r}")
	pr = pdoc.try_clear_comments("site(1)")
	if (pr.value, pr.status, pr.line) != (0, pgood, 4):
		raise SystemExit(f"try_clear_comments(site(1)) {pr!r}")
	if pdoc.try_clear_comments("nope").status is not pnf:
		raise SystemExit("try_clear_comments(nope)")
	pr = pdoc.try_clear_comments("site")
	if (pr.value, pr.status) != (1, pgood):
		raise SystemExit(f"try_clear_comments(site) {pr!r}")
	pr = pdoc.try_remove("site(*).port")
	if (pr.value, pr.status, pr.line) != (1, pgood, 3):
		raise SystemExit(f"try_remove(site(*).port) {pr!r}")
	pr = pdoc.try_remove("site(*).port")
	if (pr.value, pr.status) != (0, pnf):
		raise SystemExit(f"second try_remove(site(*).port) {pr!r}")
	if pdoc.try_remove("nope").status is not pnf:
		raise SystemExit("try_remove(nope)")
	pr = pdoc.try_remove("site")
	if (pr.value, pr.status) != (2, pgood):
		raise SystemExit(f"try_remove(site) {pr!r}")
	test_id("daqtd", "check_set_path_names_the_failure")
	# The path's half of a setter's status. Same fixture in every runner.
	wdoc = shcl.Document.parse("a:\n\tb: 1\n")
	for wpath, wwant in (
		("a.b", shcl.SetStatus.Ok),
		("a.new(Boston).x", shcl.SetStatus.Ok),   # creatable
		("", shcl.SetStatus.BadPath),
		("a..b", shcl.SetStatus.BadPath),
		("a.b: 2", shcl.SetStatus.ValueInPath),
		("a(*).b", shcl.SetStatus.Wildcard),
		("a(5).b", shcl.SetStatus.NoSuchIndex),
		("nope(0).b", shcl.SetStatus.NoSuchIndex),
		(".".join(["d"] * 513), shcl.SetStatus.TooDeep),
		# A literal line break is writable wherever a path can have one: a name
		# emits through the name escaper and a selector value through the value
		# emitter, and both write a break \n and read it back as one. The
		# selector was refused while the value emitter still wrote elements in
		# their source spelling and had nothing to escape with. Not
		# corpus-pinnable - an ops line cannot contain a raw newline.
		('a("p\nq").b', shcl.SetStatus.Ok),
		('"x\ny".b', shcl.SetStatus.Ok),
		('"x\\ny".b', shcl.SetStatus.Ok),
	):
		wgot = wdoc.check_set_path(wpath)
		if wgot is not wwant:
			raise SystemExit(f"check_set_path({wpath!r}) got {wgot} want {wwant}")
	# The probe never creates: the doc is unchanged after all of the above.
	if wdoc.count("a") != 1:
		raise SystemExit("check_set_path probe created an instance")
	if wdoc.paths() != ["a", "a.b"]:
		raise SystemExit(f"check_set_path probe changed paths: {wdoc.paths()}")
	test_id("ddp7d", "refused_values_pass_the_path_check")
	# The values a setter refuses on a path check_set_path passes. Each one
	# here is refused, writes nothing, and the path checks Ok. Same fixture in
	# every runner, plus Python's own: an int outside the 64-bit range.
	# setter_status_names_each_refusal has the status each one gives.
	rtext = "ports: [80, 443]\nsec:\n\tx: 1\n"
	rwant = shcl.Document.parse(rtext).to_canonical()
	for rwhat, rpath, rset in (
		("NaN float", "f", lambda d: d.set_float("f", math.nan)),
		("infinite float", "f", lambda d: d.set_float("f", math.inf)),
		("infinite float in an array", "f", lambda d: d.set_float_array("f", [1.0, -math.inf])),
		("month 13", "t", lambda d: d.set_datetime("t", shcl.ShclDateTime(date=(2026, 13, 1)))),
		("raw info with #", "r", lambda d: d.set_raw("r", "body", "sh # x")),
		("raw info with a line break", "r", lambda d: d.set_raw("r", "body", "sh\nx")),
		("raw body line ending in CR", "r", lambda d: d.set_raw("r", "a\r\nb", "")),
		("comment with a line break", "sec.x", lambda d: d.set_comment("sec.x", "a\nb")),
		("literal of two values", "l", lambda d: d.set_literal("l", "a, b")),
		("literal with an open quote", "l", lambda d: d.set_literal("l", '"abc')),
		("literal with a line break", "l", lambda d: d.set_literal("l", "a\nb")),
		("array on a field with lines under it", "sec", lambda d: d.set_int_array("sec", [1, 2])),
		("literal array on a field with lines under it", "sec", lambda d: d.set_literal("sec", "[1, 2]")),
		# The path check says UnderArray for this one now (2026100907362300),
		# since no value could go there. setter_status_names_each_refusal has
		# it.
		# ("field under an array", "ports.x", lambda d: d.set_int("ports.x", 1)),
		("int past 64 bits", "i", lambda d: d.set_int("i", 1 << 64)),
		("int array past 64 bits", "i", lambda d: d.set_int_array("i", [1, -(1 << 63) - 1])),
	):
		rdoc = shcl.Document.parse(rtext)
		if rset(rdoc) is shcl.SetStatus.Ok:
			raise SystemExit(f"{rwhat}: the setter wrote")
		if rdoc.check_set_path(rpath) is not shcl.SetStatus.Ok:
			raise SystemExit(f"{rwhat}: check_set_path = {rdoc.check_set_path(rpath)}")
		if rdoc.to_canonical() != rwant:
			raise SystemExit(f"{rwhat}: wrote {rdoc.to_canonical()!r}")
	test_id("ddq7q", "setter_status_values_in_order")
	# Every status a setter gives, in the order every binding numbers them.
	# The other three print the same names. Same fixture in every runner.
	snames = [st.name for st in shcl.SetStatus]
	if snames != [
		"Ok", "BadPath", "ValueInPath", "Wildcard", "NoSuchIndex", "TooDeep", "Multiple", "UnderArray",
		"HasChildren", "NotFinite", "BadDateTime", "BadRawInfo", "BadRawBody", "BadComment", "NotOneValue",
		"NotUtf8", "OutOfRange", "NoReadBack", "RawBlock",
	]:
		raise SystemExit(f"SetStatus names {snames}")
	if [st.value for st in shcl.SetStatus] != list(range(len(snames))):
		raise SystemExit(f"SetStatus values {[st.value for st in shcl.SetStatus]}")
	test_id("ddq7t", "setter_status_only_ok_is_true")
	# Python-only: only Ok is true, so a caller's `if not doc.set_int(...)`
	# from when setters gave a bool still means refused. A plain IntEnum would
	# make Ok, the 0, the false one.
	for st in shcl.SetStatus:
		if bool(st) != (st is shcl.SetStatus.Ok):
			raise SystemExit(f"bool({st}) is {bool(st)}")
	if isinstance(shcl.SetStatus.Ok, int):
		raise SystemExit("SetStatus.Ok compares as an int")
	tdoc = shcl.Document.parse("p: 1\np: 2\n")
	if tdoc.set_int("p", 3) or not tdoc.set_int("q", 3):
		raise SystemExit(f"a setter's truth value: {tdoc.to_canonical()!r}")
	test_id("dgdry", "int_setters_write_a_subclass_by_its_number")
	# Python-only: an int subclass can spell itself otherwise. An (int, Enum) member's str is its name, an IntEnum's was too before 3.11, and set_int wrote `m: M.FAST` at Ok, which reads back BadType (2026120920324282). format_float raised on a (float, Enum) member, whose repr isn't a number.
	class SubMode(int, enum.Enum):
		FAST = 1
		SLOW = 2

	class SubOdd(int):
		def __str__(self):
			return "odd"

		def __repr__(self):
			return "odd"

	class SubHalf(float, enum.Enum):
		HALF = 0.5

	for iscname, iscset, iscread, iscwant, isctext in (
		("m", lambda d: d.set_int("m", SubMode.FAST), lambda d: d.read_int("m"), 1, "m: 1"),
		("o", lambda d: d.set_int("o", SubOdd(-7)), lambda d: d.read_int("o"), -7, "o: -7"),
		("a", lambda d: d.set_int_array("a", [SubMode.SLOW, SubOdd(3), 4]), lambda d: d.read_int_array("a"), [2, 3, 4], "a: [2, 3, 4]"),
		("md", lambda d: d.set_int_default("md", SubMode.SLOW), lambda d: d.read_int("md"), 2, "md: 2"),
		("ad", lambda d: d.set_int_array_default("ad", [SubOdd(9)]), lambda d: d.read_int_array("ad"), [9], "ad: [9]"),
		("f", lambda d: d.set_float("f", SubHalf.HALF), lambda d: d.read_float("f"), 0.5, "f: 0.5"),
	):
		iscdoc = shcl.Document.parse("z: 0\n")
		iscst = iscset(iscdoc)
		isctxt = iscdoc.to_canonical()
		for iscd in (iscdoc, shcl.Document.parse(isctxt)):
			iscr = iscread(iscd)
			if iscst is not shcl.SetStatus.Ok or iscr.status is not shcl.Status.Good or iscr.value != iscwant or isctext not in isctxt.split("\n"):
				raise SystemExit(f"{iscname}: {iscst}, read {iscr.status} {iscr.value!r}, text {isctxt!r}")
	for iscf, iscfwant in ((SubHalf.HALF, "0.5"), (SubMode.SLOW, "2"), (SubOdd(12), "12"), (0.25, "0.25"), (3, "3")):
		if shcl.format_float(iscf) != iscfwant:
			raise SystemExit(f"format_float({iscf!r}) {shcl.format_float(iscf)!r}, want {iscfwant!r}")
	test_id("dh5x9", "float_text_ignores_the_decimal_context")
	# Python-only: the program owns the decimal module's context, and DefaultContext too. A precision of 6 there made set_float write 1234567.89 as 1234570 and still return Ok (2026122700363311).
	dcfloats = [1234567.89, 3.141592653589793, -0.1, 1e22, 1.7976931348623157e308, 5e-324, 100.0, -0.0]
	dcwant = ["1234567.89", "3.141592653589793", "-0.1", "10000000000000000000000", "17976931348623157" + "0" * 292, "0." + "0" * 323 + "5", "100", "-0"]
	dcschema = shcl.Document.parse("field: r\n\ttype: float\n\tmin: 1234567.89\n\tmax: 7654321.125\nfield: r2\n\ttype: float\n\tdefault: 1234567.89\n\tmin: 1234567.89\n")

	def dcrun():
		dcdoc = shcl.Document.parse("k: 0.5\n")
		dcout: list[list[Any]] = [[shcl.format_float(x) for x in dcfloats]]
		for dcx in dcfloats:
			dcst = dcdoc.set_float("k", dcx)
			dcr = shcl.Document.parse(dcdoc.to_canonical()).read_float("k")
			dcout.append([dcst.name, dcr.value == dcx, dcr.status.name])
		dcout.append([dcdoc.set_float_array("a", dcfloats).name, dcdoc.set_float_default("d", 1234567.89).name, dcdoc.set_float_array_default("ad", [1234567.89]).name])
		dcout.append([dcdoc.to_canonical()])
		dcout.append([x.message for dct in ("r: 1\n", "r: 9999999\n") for x in shcl.Document.parse(dct).validate(dcschema)])
		dcout.append([str(shcl.generate(dcschema, False))])
		dcout.append([shcl.format_float(10**30 + 1)])
		return dcout

	dcplain = dcrun()
	if dcplain[0] != dcwant or any(x != ["Ok", True, "Good"] for x in dcplain[1:1 + len(dcfloats)]):
		raise SystemExit(f"float text: {dcplain!r}")
	# An int given to format_float itself is written whole, past the 28 digits of the default context too.
	if dcplain[-1] != ["1" + "0" * 29 + "1"] or not any("1234567.89" in x for x in dcplain[-3]) or not any("7654321.125" in x for x in dcplain[-3]) or "1234567.89" not in dcplain[-2][0]:
		raise SystemExit(f"float limits: {dcplain[-3:]!r}")
	for dcname, dcset in (
		("prec", {"prec": 6}),
		("range", {"Emax": 5, "Emin": -5}),
		("clamp", {"prec": 3, "Emax": 5, "Emin": -5, "clamp": 1, "rounding": decimal.ROUND_UP, "capitals": 0}),
		("traps", {"prec": 6, "traps": dict.fromkeys(decimal.getcontext().traps, True)}),
	):
		for dcwhere in (decimal.getcontext(), decimal.DefaultContext):
			dckept = dcwhere.copy()
			try:
				for dck, dcv in dcset.items():
					setattr(dcwhere, dck, dcv)
				try:
					dcgot = dcrun()
				except decimal.DecimalException as dce:
					raise SystemExit(f"decimal {dcname}: raised {type(dce).__name__}") from dce
			finally:
				for dck in dcset:
					setattr(dcwhere, dck, getattr(dckept, dck))
			if dcgot != dcplain:
				raise SystemExit(f"decimal {dcname}: {[(x, y) for x, y in zip(dcgot, dcplain) if x != y]!r}")
	test_id("ddq7r", "setter_status_names_each_refusal")
	# A setter's status names why it wrote nothing. A path reason is the one
	# check_set_path gives, and wins over a value reason when both apply, since
	# the path is what to fix first; a value reason comes with a path that
	# checks Ok. A default form on a path already there writes nothing and
	# gives what the plain setter would. Same fixture in every runner, plus
	# Python's own NotUtf8 and OutOfRange cases. NoReadBack has no case: no
	# value is known that fails to read back.
	S = shcl.SetStatus
	stext = "a:\n\tb: 1\nports: [80, 443]\nsec:\n\tx: 1\nport: 1\nport: 2\n"
	smonth13 = shcl.ShclDateTime(date=(2026, 13, 1))
	sdeep = ".".join(["d"] * 513)
	sbad = "a\udcffb"
	for spath, swant, sset in (
		("a.b", S.Ok, lambda d: d.set_int("a.b", 2)),
		("a.c", S.Ok, lambda d: d.set_float("a.c", 2.5)),
		("a.b", S.Ok, lambda d: d.set_int_default("a.b", 9)),
		("", S.BadPath, lambda d: d.set_int("", 1)),
		("a..b", S.BadPath, lambda d: d.set_string("a..b", "v")),
		("a.b: 2", S.ValueInPath, lambda d: d.set_int("a.b: 2", 1)),
		("a(*).b", S.Wildcard, lambda d: d.set_int("a(*).b", 1)),
		("a(5).b", S.NoSuchIndex, lambda d: d.set_int("a(5).b", 1)),
		(sdeep, S.TooDeep, lambda d: d.set_int(sdeep, 1)),
		("port", S.Multiple, lambda d: d.set_int("port", 9)),
		("ports.x", S.UnderArray, lambda d: d.set_int("ports.x", 1)),
		("ports.x.y", S.UnderArray, lambda d: d.set_int("ports.x.y", 1)),
		("ports.x", S.UnderArray, lambda d: d.set_comment("ports.x", "c")),
		("ports.x", S.UnderArray, lambda d: d.set_int_default("ports.x", 1)),
		("sec", S.HasChildren, lambda d: d.set_int_array("sec", [1, 2])),
		("sec", S.HasChildren, lambda d: d.set_string_array("sec", ["v"])),
		("sec", S.HasChildren, lambda d: d.set_literal("sec", "[1, 2]")),
		("f", S.NotFinite, lambda d: d.set_float("f", math.nan)),
		("f", S.NotFinite, lambda d: d.set_float_array("f", [1.0, math.inf])),
		("a.b", S.NotFinite, lambda d: d.set_float_default("a.b", math.nan)),
		("t", S.BadDateTime, lambda d: d.set_datetime("t", smonth13)),
		("r", S.BadRawInfo, lambda d: d.set_raw("r", "body", "sh # x")),
		("r", S.BadRawInfo, lambda d: d.set_raw("r", "body", "sh\nx")),
		("a.b", S.BadRawInfo, lambda d: d.set_raw_default("a.b", "body", "sh # x")),
		("r", S.BadRawBody, lambda d: d.set_raw("r", "a\r\nb", "")),
		("sec.x", S.BadComment, lambda d: d.set_comment("sec.x", "a\nb")),
		("l", S.NotOneValue, lambda d: d.set_literal("l", "a, b")),
		("l", S.NotOneValue, lambda d: d.set_literal("l", '"abc')),
		("l", S.NotOneValue, lambda d: d.set_literal("l", "a\nb")),
		("a.b", S.NotOneValue, lambda d: d.set_literal_default("a.b", "a, b")),
		# Both halves wrong: the path's reason.
		("a(*).b", S.Wildcard, lambda d: d.set_float("a(*).b", math.nan)),
		("ports.x", S.UnderArray, lambda d: d.set_literal("ports.x", "a, b")),
		("a..b", S.BadPath, lambda d: d.set_comment("a..b", "a\nb")),
		("a(5).b", S.NoSuchIndex, lambda d: d.set_raw("a(5).b", "x", "#")),
		("port", S.Multiple, lambda d: d.set_int_array("port", [1])),
		("port", S.Multiple, lambda d: d.set_float_default("port", math.nan)),
		# Python's own. Text with no UTF-8 spelling in a value is NotUtf8, in a
		# path BadPath, and an int past 64 bits OutOfRange.
		("s", S.NotUtf8, lambda d: d.set_string("s", sbad)),
		("sec.x", S.NotUtf8, lambda d: d.set_comment("sec.x", sbad)),
		("r", S.NotUtf8, lambda d: d.set_raw("r", "body", sbad)),
		("r", S.NotUtf8, lambda d: d.set_raw("r", sbad, "")),
		("l", S.NotUtf8, lambda d: d.set_literal("l", sbad)),
		("a.b", S.NotUtf8, lambda d: d.set_string_default("a.b", sbad)),
		(f'"{sbad}"', S.BadPath, lambda d: d.set_int(f'"{sbad}"', 1)),
		(f'"{sbad}".x', S.BadPath, lambda d: d.set_int(f'"{sbad}".x', 1)),
		(f"a({sbad}).x", S.BadPath, lambda d: d.set_int(f"a({sbad}).x", 1)),
		(f'a("{sbad}").x', S.BadPath, lambda d: d.set_int(f'a("{sbad}").x', 1)),
		(f'"{sbad}"', S.BadPath, lambda d: d.set_comment(f'"{sbad}"', "c")),
		(f'"{sbad}"', S.BadPath, lambda d: d.set_string(f'"{sbad}"', sbad)),
		("i", S.OutOfRange, lambda d: d.set_int("i", 1 << 64)),
		("i", S.OutOfRange, lambda d: d.set_int_array("i", [1, -(1 << 63) - 1])),
		("a.b", S.OutOfRange, lambda d: d.set_int_default("a.b", 1 << 63)),
		("a(*).b", S.Wildcard, lambda d: d.set_int("a(*).b", 1 << 64)),
	):
		sdoc = shcl.Document.parse(stext)
		sbefore = sdoc.to_canonical()
		sgot = sset(sdoc)
		if sgot is not swant:
			raise SystemExit(f"{spath!r}: got {sgot}, want {swant}")
		schecked = shcl.Document.parse(stext).check_set_path(spath)
		if schecked is not (swant if swant.value <= S.UnderArray.value else S.Ok):
			raise SystemExit(f"{spath!r}: check_set_path = {schecked}")
		if sgot is not S.Ok and sdoc.to_canonical() != sbefore:
			raise SystemExit(f"{spath!r}: wrote {sdoc.to_canonical()!r}")
	test_id("ddq7s", "setter_status_agrees_with_the_path_check")
	setter_status_agrees_with_the_path_check()
	test_id("ddp8g", "repeated_path_refuses_a_setter")
	# A setter on a path that matches more than one field at any step writes
	# nothing and the path checks Multiple, so a write never says Ok where the
	# read after it would say Multiple. An index or value selector picks
	# one. Same fixture in every runner.
	mtext = "port: 1\nport: 2\nsite: a\n\troot: /x\nsite: b\n\troot: /y\nsec:\n\tk: 1\n\tk: 2\n"
	mwant = shcl.Document.parse(mtext).to_canonical()
	for mpath, mset in (
		("port", lambda d: d.set_int("port", 9)),
		("port", lambda d: d.set_string("port", "9")),
		("port", lambda d: d.set_literal("port", "9")),
		("port", lambda d: d.set_int_array("port", [9])),
		("port", lambda d: d.set_empty("port")),
		("port", lambda d: d.set_raw("port", "x", "")),
		("port", lambda d: d.set_comment("port", "c")),
		("port", lambda d: d.set_int_default("port", 9)),
		("port", lambda d: d.set_literal_default("port", "9")),
		("site.root", lambda d: d.set_string("site.root", "/z")),
		("site.new", lambda d: d.set_string("site.new", "v")),
		("site.new", lambda d: d.set_string_default("site.new", "v")),
		("sec.k", lambda d: d.set_int("sec.k", 9)),
		("sec.k.x", lambda d: d.set_int("sec.k.x", 9)),
	):
		mdoc = shcl.Document.parse(mtext)
		mgot = mset(mdoc)
		if mgot is not shcl.SetStatus.Multiple:
			raise SystemExit(f"{mpath}: the setter gave {mgot}")
		if mdoc.check_set_path(mpath) is not shcl.SetStatus.Multiple:
			raise SystemExit(f"{mpath}: check_set_path = {mdoc.check_set_path(mpath)}")
		if mdoc.to_canonical() != mwant:
			raise SystemExit(f"{mpath}: wrote {mdoc.to_canonical()!r}")
	mdoc = shcl.Document.parse(mtext)
	if not (mdoc.set_int("port(1)", 9) and mdoc.set_string("site(1).root", "/z")
			and mdoc.set_string("site(a).root", "/w") and mdoc.set_int("sec.k(0)", 7)):
		raise SystemExit("a setter naming one instance was refused")
	if (mdoc.get_int_or("port(0)", 0), mdoc.get_int_or("port(1)", 0), mdoc.get_string_or("site(b).root", ""),
			mdoc.get_string_or("site(a).root", ""), mdoc.get_int_or("sec.k(0)", 0)) != (1, 9, "/z", "/w", 7):
		raise SystemExit(f"wrote the wrong instance: {mdoc.to_canonical()!r}")
	# A remove takes every instance it matches, as a read sees them.
	if mdoc.remove("port") != 2 or mdoc.check_set_path("port") is not shcl.SetStatus.Ok:
		raise SystemExit("remove on a repeated path")
	test_id("ddp8j", "setters_refuse_text_that_is_not_utf8")
	# A lone surrogate has no UTF-8 spelling, so no save could write it. Every
	# setter that takes text refuses it, as Go's refuse bytes that are not
	# UTF-8: it gives NotUtf8, writes nothing, and the path checks Ok. The same
	# cases are in the C runner.
	utext = "sec:\n\tx: 1\nsrv: a\n"
	uwant = shcl.Document.parse(utext).to_canonical()
	ubad = "a\udcffb"
	for upath, uset in (
		("s", lambda d: d.set_string("s", ubad)),
		("s", lambda d: d.set_string_default("s", ubad)),
		("s", lambda d: d.set_string_array("s", ["ok", ubad])),
		("s", lambda d: d.set_string_array_default("s", ["ok", ubad])),
		("sec.x", lambda d: d.set_comment("sec.x", ubad)),
		("r", lambda d: d.set_raw("r", ubad, "")),
		("r", lambda d: d.set_raw("r", "body", ubad)),
		("r", lambda d: d.set_raw_default("r", ubad, "")),
		("l", lambda d: d.set_literal("l", ubad)),
		("l", lambda d: d.set_literal("l", f'"{ubad}"')),
		("l", lambda d: d.set_literal("l", f"[ok, {ubad}]")),
		("l", lambda d: d.set_literal_default("l", ubad)),
		# A path that is not UTF-8 checks BadPath now, from check_set_path as
		# from the setter (2026100907362300), so these moved to
		# setter_status_names_each_refusal.
		# (f'"{ubad}"', lambda d: d.set_int(f'"{ubad}"', 1)),
		# (f'"{ubad}".x', lambda d: d.set_int(f'"{ubad}".x', 1)),
		# (f"srv({ubad}).x", lambda d: d.set_int(f"srv({ubad}).x", 1)),
		# (f'srv("{ubad}").x', lambda d: d.set_int(f'srv("{ubad}").x', 1)),
		# (f'"{ubad}"', lambda d: d.set_comment(f'"{ubad}"', "c")),
	):
		udoc = shcl.Document.parse(utext)
		ugot = uset(udoc)
		if ugot is not shcl.SetStatus.NotUtf8:
			raise SystemExit(f"{upath!r}: the setter gave {ugot}")
		if udoc.check_set_path(upath) is not shcl.SetStatus.Ok:
			raise SystemExit(f"{upath!r}: check_set_path = {udoc.check_set_path(upath)}")
		if udoc.to_canonical() != uwant:
			raise SystemExit(f"{upath!r}: wrote {udoc.to_canonical()!r}")
	test_id("dc25x", "setters_refuse_a_value_the_reader_refuses")
	# Each setter is the inverse of its read, so a value with no spelling the
	# reader accepts fails the write and leaves the document alone. Same
	# fixture in every runner.
	sdoc = shcl.Document.parse("z: 0\n")
	NF = shcl.SetStatus.NotFinite
	for v in (math.inf, -math.inf, math.nan):
		if (sdoc.set_float("f", v), sdoc.set_float_default("f", v), sdoc.set_float_array("f", [1.0, v])) != (NF, NF, NF):
			raise SystemExit(f"float {v} was not refused as NotFinite")
		# A default form on a path that is already there writes nothing, and
		# still refuses what the plain setter would.
		if (sdoc.set_float_default("z", v), sdoc.set_float_array_default("z", [1.0, v])) != (NF, NF):
			raise SystemExit(f"float {v} passed a default form on a present path")
	if sdoc.set_float("f", 2.5) is not shcl.SetStatus.Ok or sdoc.get_float("f") != 2.5:
		raise SystemExit("a finite float was refused")
	if sdoc.set_float_default("z", 2.5) is not shcl.SetStatus.Ok or sdoc.get_float("z") != 0:
		raise SystemExit("a finite float default on a present path was refused or written")
	DT = shcl.ShclDateTime
	bad_dts = [
		DT(),                                                  # nothing written
		DT(date=(2026, 13, 1)),                                # month 13
		DT(date=(2026, 2, 30)),                                # February 30
		DT(date=(-1, 1, 1)),                                   # negative year
		DT(time=(24, 0, None)),                                # hour 24
		DT(time=(1, 2, None), frac="5"),                       # fraction with no seconds
		DT(time=(1, 2, 3), frac=""),                           # empty fraction
		DT(time=(1, 2, 3), frac="12345678901"),                # 11 digits
		DT(time=(1, 2, None), zone=("offset", 9999)),          # +166:39
		DT(date=(2026, 1, 1), zone=("utc", None)),             # zone on a date alone
	]
	BD = shcl.SetStatus.BadDateTime
	for dt in bad_dts:
		if (sdoc.set_datetime("d", dt), sdoc.set_datetime_default("d", dt), sdoc.set_datetime_array("d", [DT(date=(2026, 1, 1)), dt])) != (BD, BD, BD):
			raise SystemExit(f"datetime {dt} was not refused as BadDateTime")
		if (sdoc.set_datetime_default("z", dt), sdoc.set_datetime_array_default("z", [DT(date=(2026, 1, 1)), dt])) != (BD, BD):
			raise SystemExit(f"datetime {dt} passed a default form on a present path")
	ok_dt = DT(date=(2026, 1, 2), time=(3, 4, 5), frac="60", zone=("offset", -90))
	if sdoc.set_datetime("d", ok_dt) is not shcl.SetStatus.Ok or str(sdoc.get_datetime("d")) != str(ok_dt):
		raise SystemExit("a valid datetime was refused or read back differently")
	if sdoc.to_canonical() != with_stamp('z: 0\n\nf: 2.5\n\nd: "2026-01-02T03:04:05.60-01:30"\n'):
		raise SystemExit(f"document after the refusals: {sdoc.to_canonical()!r}")
	test_id("ddkh2", "a_backtick_value_reads_raw_with_its_flag")
	# A backtick value is raw text the program decodes itself: read as
	# written, with its own flag beside .quoted. A setter keeps the backticks
	# when the new text fits in them, and the writer picks quotes when it does
	# not. Same fixture in every runner.
	bdoc = shcl.Document.parse("c: `#FF8800`\nq: \"x\"\nb: x\na: [`1`, b]\nn: `7`\n")
	br = bdoc.read_string("c")
	if (br.value, br.quoted, br.backtick) != ("#FF8800", True, True):
		raise SystemExit(f"backtick c: {br!r}")
	br = bdoc.read_string("q")
	if (br.quoted, br.backtick) != (True, False):
		raise SystemExit(f"backtick q: {br!r}")
	br = bdoc.read_string("b")
	if (br.quoted, br.backtick) != (False, False):
		raise SystemExit(f"backtick b: {br!r}")
	bra = bdoc.read_string_array("a")
	if (len(bra.value), bra.quoted, bra.backtick) != (2, False, False):
		raise SystemExit(f"backtick a: {bra!r}")
	bri = bdoc.read_int("n")
	if (bri.value, bri.backtick) != (7, True):
		raise SystemExit(f"backtick n: {bri!r}")
	if not bdoc.set_string("c", "#00FF00") or not bdoc.read_string("c").backtick:
		raise SystemExit("an overwrite lost the backticks")
	if not bdoc.set_string("c", "a`b") or bdoc.read_string("c").backtick:
		raise SystemExit("a backtick value holding a backtick")
	if not bdoc.to_canonical().startswith('c: "a`b"\n'):
		raise SystemExit(f"backtick fixture wrote {bdoc.to_canonical()!r}")
	test_id("dbep4", "raw_block_line_endings_normalize_and_round_trip")
	# A raw body is the only content kept untrimmed, so it is the only place a
	# trailing CR survives the load - and one written back becomes CRLF, which
	# reads as neither. The whole trailing run comes off instead; a CR inside a
	# line is content and stays. Same fixture in every runner: a golden would be
	# rewritten by any platform's line-ending translation.
	rdoc = shcl.Document.parse("r:\n\t~~~\n\tone\r\r\n\ta\rb\n\t~~~\n")
	if rdoc.read_raw("r").value != "one\na\rb":
		raise SystemExit(f"raw content: {rdoc.read_raw('r').value!r}")
	rcanon = rdoc.to_canonical()
	if shcl.Document.parse(rcanon).to_canonical() != rcanon:
		raise SystemExit("raw block with CR is not a formatter fixpoint")
	test_id("dd2mk", "children_and_instance_paths_walk_a_repeated_key")
	# gitsby's report: children() on a repeated key answered nothing, and a
	# walk had to know to index each instance.
	gdoc = shcl.Document.parse("account: w\n\temail: e@x\n\t\tsshkey: k1\n\temail: f@x\n\t\tsshkey: k2\n")
	if gdoc.children("account(0).email") != ["sshkey", "sshkey"]:
		raise SystemExit(f"children across instances got {gdoc.children('account(0).email')}")
	if gdoc.children("account.email(1)") != ["sshkey"]:
		raise SystemExit(f"children of one instance got {gdoc.children('account.email(1)')}")
	want_paths = [
		"account",
		"account.email(0)",
		"account.email(0).sshkey",
		"account.email(1)",
		"account.email(1).sshkey",
	]
	if gdoc.instance_paths() != want_paths:
		raise SystemExit(f"instance_paths() got {gdoc.instance_paths()}")
	if gdoc.get_string("account.email(1).sshkey") != "k2":
		raise SystemExit("an instance path did not read its node")
	test_id("ddqh5", "fields_give_each_instance_its_own_path")
	# The --json listings: each instance, a repeated one included, gets a path
	# that reads that one, with its name, value and line beside it.
	fdoc = shcl.Document.parse("shard: 1\n\towner: ann\nshard: 0\n\towner: bob\n\towner: cy\n")
	F = shcl.Field
	fall = fdoc.fields()
	fwant = [
		F("shard(0)", "shard", "1", 1),
		F("shard(0).owner", "owner", "ann", 2),
		F("shard(1)", "shard", "0", 3),
		F("shard(1).owner(0)", "owner", "bob", 4),
		F("shard(1).owner(1)", "owner", "cy", 5),
	]
	if fall != fwant:
		raise SystemExit(f"fields() got {fall}")
	if fdoc.instance_paths() != [fld.path for fld in fwant]:
		raise SystemExit(f"instance_paths() got {fdoc.instance_paths()}")
	for fld in fall:
		if fdoc.get_string(fld.path) != fld.value:
			raise SystemExit(f"{fld.path} did not read its own value")
	fr = fdoc.read_fields("shard(1).owner")
	if fr.status != shcl.Status.Good or fr.line != 0 or fr.value != fall[3:5]:
		raise SystemExit(f"read_fields over two got {fr.value} {fr.status} {fr.line}")
	fr = fdoc.read_fields("shard(0)")
	if fr.line != 1 or fr.value != fall[0:1]:
		raise SystemExit(f"read_fields over one got {fr.value} {fr.line}")
	# One slot per instance, and a slot that reached two is all empty.
	if fdoc.read_fields("shard(*).owner").value != [fall[1], F()]:
		raise SystemExit(f"read_fields over slots got {fdoc.read_fields('shard(*).owner').value}")
	if fdoc.read_fields("nope").status != shcl.Status.NotFound or fdoc.read_fields("a..b").status != shcl.Status.BadPath:
		raise SystemExit("read_fields status")
	if fdoc.read_child_fields("").value != [fall[0], fall[2]]:
		raise SystemExit(f"read_child_fields top got {fdoc.read_child_fields('').value}")
	if fdoc.read_child_fields("shard").value != [fall[1], fall[3], fall[4]]:
		raise SystemExit(f"read_child_fields shard got {fdoc.read_child_fields('shard').value}")
	fr = fdoc.read_child_fields("shard(1)")
	if len(fr.value) != 2 or fr.line != 3:
		raise SystemExit(f"read_child_fields shard(1) got {fr.value} {fr.line}")
	if fdoc.read_child_fields("nope").status != shcl.Status.NotFound or fdoc.read_child_fields("a..b").status != shcl.Status.BadPath:
		raise SystemExit("read_child_fields status")
	test_id("df08n", "set_literal_quoted_flag_survives_a_save")
	# A bare value set_literal stores counts as quoted when a save quotes it,
	# as from every other setter, so the flag reads the same after a reload
	# (2026110613470310). Same fixture in every runner.
	qcases = [
		("a", "10:00", True),
		("b", "(5)", True),
		("c", "- 5", True),
		("d", "1 200", True),
		("e", "1,2", True),
		("f", "2026-01-01T10:00", True),
		("g", "abc", False),
		("h", "1,200", False),
		("i", "'x'", True),
	]
	qdoc = shcl.Document.parse("")
	for path, text, _ in qcases:
		if qdoc.set_literal(path, text) != shcl.SetStatus.Ok:
			raise SystemExit(f"set_literal {text!r} refused")
	if qdoc.set_literal("j", "[10:00]") != shcl.SetStatus.Ok:
		raise SystemExit("set_literal [10:00] refused")
	qback = shcl.Document.parse(qdoc.to_canonical())
	for name, qd in (("set", qdoc), ("reload", qback)):
		for path, text, quoted in qcases:
			if qd.read_string(path).quoted != quoted:
				raise SystemExit(f"set_literal {name} {text!r}: quoted {not quoted}")
		if not qd.read_string_array("j").quoted:
			raise SystemExit(f"set_literal {name} [10:00]: reads unquoted")
	test_id("dbxkn", "read_surface_line_quoted_children")
	# line/quoted on the read result, line(path), children(path). Same
	# fixture in every runner (C pins the same answers on shcl_quoted and
	# shcl_line; its read structs stay value+status).
	ldoc = shcl.Document.parse('a: @null\nb: "@null"\ncode:\n\thook: 1\n\thook: 2\n\tdone: 3\n')
	if ldoc.read_string("a").quoted:
		raise SystemExit("unquoted read reports quoted")
	if not ldoc.read_string("b").quoted:
		raise SystemExit("quoted read not flagged")
	if ldoc.read_string("code").quoted:
		raise SystemExit("a block reports quoted")
	if ldoc.read_string("missing").quoted:
		raise SystemExit("missing path reports quoted")
	if ldoc.read_string("b").line != 2:
		raise SystemExit(f"read line got {ldoc.read_string('b').line}")
	if ldoc.line("code.done") != 6:
		raise SystemExit(f"line() got {ldoc.line('code.done')}")
	if ldoc.line("code") != 3:
		raise SystemExit(f"line() on merged instance got {ldoc.line('code')}")
	if ldoc.line("missing") != 0:
		raise SystemExit(f"line() on missing path got {ldoc.line('missing')}")
	# lines(): the plural - a repeated field cites every instance, wildcard slots keep their index (0 = unresolved), a miss is the empty list.
	if ldoc.line("code.hook") != 0:  # Multiple - the singular's gap
		raise SystemExit(f"line() on repeated field got {ldoc.line('code.hook')}")
	if ldoc.lines("code.hook") != [4, 5]:
		raise SystemExit(f"lines() got {ldoc.lines('code.hook')}")
	if ldoc.lines("code.done") != [6]:
		raise SystemExit(f"lines() single got {ldoc.lines('code.done')}")
	if ldoc.lines("a") != [1]:
		raise SystemExit(f"lines() top-level got {ldoc.lines('a')}")
	if ldoc.lines("code(*).done") != [6]:
		raise SystemExit(f"lines() wildcard got {ldoc.lines('code(*).done')}")
	if ldoc.lines("code(*).nope") != [0]:
		raise SystemExit(f"lines() unresolved slot got {ldoc.lines('code(*).nope')}")
	if ldoc.lines("missing"):
		raise SystemExit("lines() on missing path not empty")
	# One line per instance: line 4 repeats line 2's value, so it merges into that instance and adds no line (2026120409422346).
	mdoc = shcl.Document.parse("account: w\n\temail: A\n\temail: B\n\temail: A\n")
	if (mdoc.count("account.email"), mdoc.lines("account.email")) != (2, [2, 3]):
		raise SystemExit(f"merged leaf: count {mdoc.count('account.email')}, lines {mdoc.lines('account.email')}")
	if not any(x.line == 4 and x.code == "H002" for x in mdoc.diagnostics()):
		raise SystemExit("merged leaf: no H002 on line 4")
	if ldoc.children("code") != ["hook", "hook", "done"]:
		raise SystemExit(f"children() got {ldoc.children('code')}")
	if ldoc.children("") != ["a", "b", "code"]:
		raise SystemExit(f"top-level children() got {ldoc.children('')}")
	if ldoc.children("missing"):
		raise SystemExit("children() on missing path not empty")
	# authored_name(): the author's spelling, unfolded; merged instances keep
	# the first binding's; unresolved or Multiple is empty; writer-built
	# keeps the setter path's spelling.
	sdoc2 = shcl.Document.parse("SYMBOLS: 3\nCode:\n\tx: 1\ncode:\n\ty: 2\n")
	if sdoc2.authored_name("symbols") != "SYMBOLS":
		raise SystemExit(f"authored_name(symbols) got {sdoc2.authored_name('symbols')}")
	if sdoc2.authored_name("code") != "Code":
		raise SystemExit(f"authored_name(code) got {sdoc2.authored_name('code')}")
	if sdoc2.authored_name("missing") != "":
		raise SystemExit("authored_name(missing) not empty")
	if not sdoc2.set_int("NewTop.n", 1):
		raise SystemExit("set_int NewTop.n failed")
	if sdoc2.authored_name("newtop") != "NewTop":
		raise SystemExit(f"authored_name(newtop) got {sdoc2.authored_name('newtop')}")
	# Escapes ARE resolved on a name, so both spellings of the path find the same
	# node - while authored_name still hands back the source spelling, which is
	# the one thing it is for. Same fixture in every runner.
	sdoc3 = shcl.Document.parse('"Ab◉TAB◉Cd": 2\n')
	esc_name = sdoc3.authored_name('"ab◉tab◉cd"')
	if esc_name != "Ab◉TAB◉Cd":
		raise SystemExit(f"authored_name escaped got {esc_name!r}")
	lit_name = sdoc3.authored_name('"ab\tcd"')
	if lit_name != "Ab◉TAB◉Cd":
		raise SystemExit(f"authored_name via the literal spelling got {lit_name!r}")
	if sdoc3.read_int('"ab\tcd"').value != 2:
		raise SystemExit("read via the literal spelling failed")
	# Canonical output folds the case, as it always has, and escapes the tab.
	if sdoc3.to_canonical() != with_stamp('"ab◉TAB◉cd": 2\n'):
		raise SystemExit(f"canonical name spelling got {sdoc3.to_canonical()!r}")
	# An array read of a one-element cell answers the same as the scalar read of
	# the same node: there is a single scalar element, which is what the flag is
	# about. More than one element, and there is none to report. Same fixture in
	# Rust and Go.
	qdoc = shcl.Document.parse('a: @null\nb: "@null"\n')
	if not qdoc.read_string_array("b").quoted:
		raise SystemExit("a one-element quoted cell reads unquoted as an array")
	if qdoc.read_string_array("a").quoted:
		raise SystemExit("a one-element bare cell reads quoted as an array")
	if shcl.Document.parse('m: ["x", "y"]\n').read_string_array("m").quoted:
		raise SystemExit("a two-element cell reported a single element's quoting")
	test_id("dc42p", "save_refuses_a_directory_shaped_path")
	# A path that names a directory - it ends in a separator, or its last
	# component is `.` or `..` - is not a document. A path cleanup drops the
	# trailing separator first, so a save through `f/.` used to rewrite `f` in
	# some bindings. Same fixture in every runner.
	with tempfile.TemporaryDirectory() as dtd:
		dfile = os.path.join(dtd, "f.shcl")
		with open(dfile, "w", encoding="utf-8", newline="") as fh:
			fh.write("a: 1\n")
		ddoc, _ = shcl.Document.load_file(dfile)
		ddoc.set_int("a", 2)
		# Is a directory, before the changed and create checks, which read
		# such a path as a change or as a file there (2026110613470308).
		for suffix in ("/", "/.", "/.."):
			for dopts in (shcl.SaveOptions(), shcl.SaveOptions(create=True)):
				try:
					ddoc.save_file_with(dfile + suffix, dopts)
					raise SystemExit(f"save through {dfile + suffix} was accepted")
				except shcl.SaveFailed as de:
					if de.status != shcl.WriteStatus.IsDirectory:
						raise SystemExit(f"save through {dfile + suffix}: {de.status}") from None
		if _read(dfile) != "a: 1\n":
			raise SystemExit("a refused save changed the file")
		# A folder at the path, made after the load.
		gfile = os.path.join(dtd, "g.shcl")
		gdoc, _ = shcl.Document.load_file(gfile)
		os.mkdir(gfile)
		try:
			gdoc.save_file(gfile)
			raise SystemExit("a save over a folder was accepted")
		except shcl.SaveFailed as ge:
			if ge.status != shcl.WriteStatus.IsDirectory:
				raise SystemExit(f"a save over a folder: {ge.status}") from None
		os.rmdir(gfile)
		ddoc.save_file(dfile)
		if _read(dfile) != with_stamp("a: 2\n"):
			raise SystemExit("the plain path did not save")
	test_id("dc425", "typed_array_setters_take_a_list")
	# A typed array setter takes a list of its type, not any iterable: a str is a
	# sequence of one-character strings, so set_string_array("abc") wrote three
	# elements, and a generator was consumed by the type check before the setter
	# read it - an empty value written at True. The three untyped setters raised
	# from inside on a non-string; they gate like their typed siblings now.
	# Python-only: the other three bindings are statically typed here.
	gdoc = shcl.Document.new()
	for setter, args in (
		("set_string_array", ("k", "abc")),
		("set_int_array", ("k", b"12")),
		("set_comment", ("k", 5)),
		("set_raw", ("k", 5, "")),
		("set_literal", ("k", 5)),
	):
		try:
			getattr(gdoc, setter)(*args)
			raise SystemExit(f"{setter} accepted the wrong type")
		except TypeError:
			pass
	gen = (x for x in [1, 2, 3])   # not a list on purpose: that is the fixture
	if not gdoc.set_int_array("k", gen) or gdoc.to_canonical() != with_stamp("k: [1, 2, 3]\n"):  # type: ignore[arg-type]
		raise SystemExit(f"a generator wrote {gdoc.to_canonical()!r}")
	test_id("dc41j", "written_spelling_matches_its_reload")
	# A written value with both quote kinds is stored the way its own reload
	# stores it, so instances() and a read's raw text agree across a save. The
	# emitter escapes the double quotes; the writer used to keep them bare. Same
	# fixture in every runner.
	wdoc = shcl.Document.parse("x: 1\n")
	if not wdoc.set_string("k", "q\"q'"):
		raise SystemExit("set_string refused")
	wback = shcl.Document.parse(wdoc.to_canonical())
	if wback.instances("k") != wdoc.instances("k"):
		raise SystemExit(f"instances after a reload {wback.instances('k')}, written {wdoc.instances('k')}")
	if wdoc.get_string_or("k", "") != "q\"q'":
		raise SystemExit("written value did not read back")
	test_id("dc414", "index_rebuild_ignores_removed_nodes")
	# The name index used to be rebuilt by walking the arena, which still holds every node a set-and-remove cycle ever made - so the first read after a merge grew with the number of edits, not with the document. Same fixture in every runner.
	# Two documents with the same arena: one churned by leaves, one by subtrees. A removed leaf leaves its parent's list, so neither walk indexes it; a removed subtree keeps its own list, and the old walk indexed every dead child. Three children a subtree, so the dead children the old walk indexed outnumber the dead nodes it only stepped over, which Python pays for the most. A sound rebuild walks from the root and fills a chain list sized by the arena, the same work on both, so the ratio sits near 1, and the old walk put it at 6 or more.
	# The two sides take turns, in rounds, so a slow or loaded machine slows both alike. A fixed time term was a machine constant, and it failed under emulation on a loaded host (2026113010333490).
	idocs = []
	for subtree in (False, True):
		idoc = shcl.Document.parse("g:\n\tk: 1\n")
		# Four nodes a cycle either way, so both arenas end the same size.
		for i in range(25000):
			if subtree:
				ok = idoc.set_int("g.tmp.a", i) and idoc.set_int("g.tmp.b", i) and idoc.set_int("g.tmp.c", i) and idoc.remove("g.tmp") == 1
			else:
				ok = all(idoc.set_int("g.tmp", i) and idoc.remove("g.tmp") == 1 for _ in range(4))
			if not ok:
				raise SystemExit(f"churn cycle {i}: set or remove refused")
		idocs.append(idoc)
	iother = shcl.Document.parse("g:\n\tk: 1\n")
	ms = [0.0, 0.0]
	for rnd in range(20):
		for turn in range(2):
			side = (rnd + turn) % 2
			t0 = time.perf_counter()
			for _ in range(100):
				idocs[side].merge(iother)
				if idocs[side].get_int_or("g.k", -1) != 1:
					raise SystemExit("index walk: wrong result")
			ms[side] += (time.perf_counter() - t0) * 1000.0
	if ms[0] <= 0:
		raise SystemExit("the clock saw no time for 2000 rebuilds over the churned arena")
	if ms[1] > ms[0] * 3:
		raise SystemExit(f"index rebuild after subtree churn {ms[1]:.1f} ms against {ms[0]:.1f} ms after leaf churn of the same arena (bound 3x) - it walks nodes the document no longer holds")
	test_id("dd29p", "merge_settles_only_what_it_touched")
	# A merge settles the comments of the blocks it visited, not of the whole
	# tree: a whole-tree pass made each small merge cost the document, and a
	# caller folding many layers onto a big one paid it every time. Timed
	# against the same merges with the big block left out. Same fixture in every
	# runner, with 200 merges here rather than 2000: the defect is still seconds.
	ms = []
	for big in (False, True):
		text = "g:\n\tk: 1\n"
		if big:
			text += "big:\n" + "".join(f"\tc{i}: {i}\n" for i in range(100000))
		mdoc = shcl.Document.parse(text)
		mother = shcl.Document.parse("g:\n\tk: 1\n")
		t0 = time.perf_counter()
		for _ in range(200):
			mdoc.merge(mother)
		ms.append((time.perf_counter() - t0) * 1000.0)
		if mdoc.get_int_or("g.k", -1) != 1:
			raise SystemExit("merge fixture: wrong result")
	bound = 3000.0 if ms[0] <= 0 else ms[0] * 25 + 1000
	if ms[1] > bound:
		raise SystemExit(f"200 merges beside a big block {ms[1]:.1f} ms against {ms[0]:.1f} ms without it (bound {bound:.1f} ms) - the merge settles blocks it never touched")
	test_id("dd2th", "a_far_kept_line_costs_an_edit_nothing")
	# A misplaced line kept as written made every edit and merge re-emit the
	# whole document to settle it, even one far from the line. Timed against the
	# same steps on the same document without the line. Same fixture in every
	# runner, with 50 of each here rather than 500: the defect is still seconds.
	# Edits first, since a merge drops the name index and the edit after it
	# would rebuild it over the whole document either way.
	ms = []
	for with_line in (False, True):
		text = "g:\n\tk: 1\nbig:\n" + "".join(f"\tc{i}: {i}\n" for i in range(100000))
		if with_line:
			text += " x: y\n"
		kdoc = shcl.Document.parse(text)
		kother = shcl.Document.parse("g:\n\tj: 1\n")
		t0 = time.perf_counter()
		for i in range(50):
			if not kdoc.set_int("g.k", i):
				raise SystemExit("kept-line fixture: set_int refused")
		for _ in range(50):
			kdoc.merge(kother)
		ms.append((time.perf_counter() - t0) * 1000.0)
		if kdoc.get_int_or("g.k", -1) != 49:
			raise SystemExit("kept-line fixture: wrong result")
		if kdoc.to_canonical().endswith(with_stamp("\n x: y\n")) != with_line:
			raise SystemExit("kept-line fixture: the kept line is not where the fixture put it")
	bound = 3000.0 if ms[0] <= 0 else ms[0] * 25 + 1000
	if ms[1] > bound:
		raise SystemExit(f"50 edits and merges beside a kept line {ms[1]:.1f} ms against {ms[0]:.1f} ms without it (bound {bound:.1f} ms) - each one settles the whole document")
	test_id("df012", "reopened_blocks_load_in_linear_time")
	# A load that re-opens every block after a kept line looked for each
	# re-opened node in its parent's list, and walked the siblings between it
	# and the kept line, so the time went with the square of the blocks
	# (2026110613470305). Eight times the blocks has to take under 24 times the
	# time, 3 times the linear growth, where the old walk took 40 times and
	# more. Same fixture in every runner, at half the blocks here and best of 2
	# on the big side rather than 3: the old walk is still past 10 times over.
	ms = []
	for n, runs in ((3000, 3), (24000, 2)):
		text = "".join(f"srv: v{i}\n\ta: 1\n" for i in range(n))
		text += "".join(f"q{i}: [1\nsrv: v{i}\n\tb: 1\n" for i in range(n))
		best = float("inf")
		for _ in range(runs):
			t0 = time.perf_counter()
			rdoc = shcl.Document.parse(text)
			best = min(best, (time.perf_counter() - t0) * 1000.0)
			if not rdoc.to_canonical().endswith(with_stamp(f"\nq{n - 1}: [1\n")):
				raise SystemExit("re-opened fixture: the kept lines did not go to the end of the file")
		ms.append(best)
	bound = max(ms[0], 1.0) * 24
	if ms[1] > bound:
		raise SystemExit(f"24000 re-opened blocks {ms[1]:.1f} ms against {ms[0]:.1f} ms for 3000 (bound {bound:.1f} ms) - the load's refile is not linear")
	test_id("df026", "escapes_decode_in_linear_time")
	# Decoding a value's escapes cut the rest of the text off at each one, so
	# the time went with the square of their count (2026110613470306). Eight
	# times the escapes has to take under 24 times the time, 3 times the linear
	# growth, where the old walk took 45 times. Same fixture in every runner,
	# best of 2 on the big side here rather than 3.
	ms = []
	for n, runs in ((10000, 3), (80000, 2)):
		text = "a: \"" + "\u25c9TAB\u25c9" * n + "\"\n"
		best = float("inf")
		for _ in range(runs):
			t0 = time.perf_counter()
			edoc = shcl.Document.parse(text)
			got = edoc.get_string("a")
			best = min(best, (time.perf_counter() - t0) * 1000.0)
			if got != "\t" * n or edoc.to_canonical() != with_stamp(text):
				raise SystemExit("escape fixture: wrong result")
		ms.append(best)
	bound = max(ms[0], 1.0) * 24
	if ms[1] > bound:
		raise SystemExit(f"80000 escapes {ms[1]:.1f} ms against {ms[0]:.1f} ms for 10000 (bound {bound:.1f} ms) - escape decoding is not linear")
	test_id("dfjq8", "recursive_mount_check_is_linear_in_depth")
	# The unknown-field check built each node's chain from the root and matched
	# it from the top, so a fragment that mounts itself cost the square of the
	# document's depth (2026110711492228). Four times the depth has to take
	# under 8 times the time, twice the linear growth, where the square took 16
	# times. Best of 7 each, the two depths taken in turn, so a busy spell
	# slows both sides rather than only the deep one (2026112419395418). Same
	# fixture in every runner.
	rschema = shcl.Document.parse("fragment: f\n\tfield: a\n\t\tinherits: f\n\tfield: leaf\n\t\ttype: int\nfield: a\n\tinherits: f\n")
	rdocs = [shcl.Document.parse("".join(f"a(v{ln})." + "a." * depth + "leaf: 1\n" for ln in range(20))) for depth in (120, 480)]
	ms = [float("inf")] * 2
	for _ in range(7):
		for slot, rdoc in enumerate(rdocs):
			t0 = time.perf_counter()
			rvs = rdoc.validate(rschema)
			ms[slot] = min(ms[slot], (time.perf_counter() - t0) * 1000.0)
			if rvs:
				raise SystemExit(f"recursive mount fixture: a legal chain was refused: {rvs!r}")
	bound = max(ms[0], 1.0) * 8
	if ms[1] > bound:
		raise SystemExit(f"recursive mount check {ms[1]:.1f} ms at depth 480 against {ms[0]:.1f} ms at depth 120 (bound {bound:.1f} ms) - the check is not linear in the depth")
	test_id("df027", "an_escape_message_is_built_only_for_an_error")
	# A good escape built the E023 text it never read (2026110613470306).
	built = []
	one_line_in = shcl._one_line_in

	def counted(*a):
		built.append(a)
		return one_line_in(*a)

	shcl._one_line_in = counted
	# len(), not the list's truth: CodeQL takes `built` as the empty list it
	# starts as, and would call the rest of main() unreachable.
	try:
		good = shcl._resolve_marks("x\u25c9TAB\u25c9y\u25c9U+41\u25c9z\u25c9ESCAPE_CHAR\u25c9")
		if good != ("x\tyAz\u25c9", None) or len(built):
			raise SystemExit(f"good escapes: {good!r}, message text built {len(built)} times")
		bad = shcl._resolve_marks("x\u25c9NOPE\u25c9")
		if bad[0] is not None or "'\u25c9NOPE\u25c9'" not in (bad[1] or "") or len(built) == 0:
			raise SystemExit(f"unknown escape: {bad!r}")
	finally:
		shcl._one_line_in = one_line_in
	test_id("ddes7", "a_kept_line_gone_from_the_tree_refuses_the_save")
	# The save gate on kept lines, from inside: once the edits that lose one
	# are fixed, no public call reaches the gate, so this takes a line out by
	# hand. Same fixture in every runner.
	kbase = "x: 1\nr: [1, 2\ny: 3\n"

	def kept_child(doc, name):
		return next(c for c in doc.arena[shcl._ROOT].children if doc.arena[c].name == name)

	kdoc = shcl.Document.parse_keep_lines(kbase, shcl.Strictness.Standard)
	if kdoc.lost_count() != 0:
		fails.append("kept gate: lost before the edit")
	gone = kdoc.arena[kept_child(kdoc, "y")]._triv().leading.pop()
	if not gone.is_kept_line():
		fails.append(f"kept gate: took {gone.text!r}, not a kept line")
	if kdoc.lost_count() != 1:
		fails.append(f"kept gate: lost_count {kdoc.lost_count()}, want 1")
	if kdoc.to_text_keep_lines()[1]:
		fails.append("kept gate: the keep save kept lines with one gone")
	with tempfile.TemporaryDirectory() as ktd:
		kpath = os.path.join(ktd, "f.shcl")
		with open(kpath, "w", encoding="utf-8", newline="") as kf:
			kf.write(kbase)
		for save in (kdoc.save_file, kdoc.save_file_keep_lines):
			try:
				save(kpath)
				fails.append(f"kept gate: {save.__name__} wrote")
			except shcl.SaveRefused as e:
				if e.lost != 1:
					fails.append(f"kept gate: {save.__name__} refused with {e.lost}")
				if str(e) != f"{kpath}: refusing to save: this write would delete 1 line(s) or value(s) from the file; the diagnostics say which, and save_file_lossy writes anyway":
					fails.append(f"kept gate: {save.__name__} said {e}")
		with open(kpath, encoding="utf-8", newline="") as kf:
			if kf.read() != kbase:
				fails.append("kept gate: the file changed")

	test_id("ddes8", "a_remove_takes_the_kept_line_heading_its_field")
	# design.md's table: a remove takes the kept line written as the field's
	# own line, and nothing beside it.
	kdoc = shcl.Document.parse("a: [1\n\tb: 2\ny: 3\n")
	if kdoc.remove("a") != 1 or kdoc.lost_count() != 0 or kdoc.to_canonical() != with_stamp("y: 3\n"):
		fails.append(f"kept gate: removing a field opened from a kept line lost {kdoc.lost_count()} and wrote {kdoc.to_canonical()!r}")

	def check_removes(cases):
		for text, path, want in cases:
			kdoc = shcl.Document.parse(text)
			n = kdoc.remove(path)
			out = kdoc.to_canonical()
			if n != 1 or kdoc.lost_count() != 0 or out != with_stamp(want):
				fails.append(f"kept gate: removing {path} from {text!r} took {n}, lost {kdoc.lost_count()} and wrote {out!r}")
			elif shcl.Document.parse(out).to_canonical() != out:
				fails.append(f"kept gate: removing {path} from {text!r} wrote text that reloads otherwise")

	test_id("ddf8g", "a_remove_leaves_the_kept_lines_beside_it")
	# design.md's table: a remove leaves the kept lines beside its target,
	# above or below it, with the comments above them (2026100307163901).
	check_removes([
		(kbase, "y", "x: 1\nr: [1, 2\n"),
		("x: 1\nbad name: 1\ny: 3\n", "y", "x: 1\nbad name: 1\n"),
		("j:\n\tr: [1\n\tq: 1\nz: 2\n", "j.q", "j:\n\tr: [1\nz: 2\n"),
		("j:\n\tq: 1\n\tr: [1\nz: 2\n", "j.q", "j:\n\tr: [1\nz: 2\n"),
		("j:\n\tq: 1\n\tr: [1\n\tw: 3\nz: 2\n", "j.q", "j:\n\tr: [1\n\tw: 3\nz: 2\n"),
		("# on r\nr: [1\n# on y\ny: 3\nz: 1\n", "y", "# on r\nr: [1\nz: 1\n"),
	])

	test_id("ddf8h", "a_field_opened_by_a_kept_line_goes_with_its_last_line")
	# A field opened only by the lines under it goes with the last of them,
	# and its kept line stays (escblock; 2026100307163907).
	check_removes([
		("a: [1\n\tb: 2\ny: 3\n", "a.b", "a: [1\ny: 3\n"),
		("a: [1\n\tb: 2\n\tc: 3\ny: 3\n", "a.b", "a: [1\n\tc: 3\ny: 3\n"),
		("a: [1\n\tb: 2\n\tr: [3\ny: 3\n", "a.b", "a: [1\n\tr: [3\ny: 3\n"),
		("o: [9\n\ta: [1\n\t\tb: 2\ny: 3\n", "o.a.b", "o: [9\n\ta: [1\ny: 3\n"),
		("o:\n\ta: [1\n\t\tb: 2\n", "o.a.b", "o:\n\ta: [1\n"),
	])

	test_id("ddgga", "a_setter_comments_out_the_kept_line_heading_its_target")
	# A setter on a field a kept line opened writes that line as a comment
	# with a note, so the file has one line for the field (2026100307163907).
	for text, set_path, set_want in [
		("a: [1\n\tb: 2\ny: 3\n", "a",
			"# a: [1  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing ']' on the line\na: 5\n\tb: 2\ny: 3\n"),
		("o:\n\ta: \"x◉Q◉\"\n\t\tb: 2\n", "o.a",
			"o:\n\t# a: \"x◉Q◉\"  ## commented out by shcl when setting o.a, 2026-10-04 00:15:00 PDT: E023 unknown escape '◉Q◉'\n\ta: 5\n\t\tb: 2\n"),
		("p: host: a.com\n\tq: 1\n", "p",
			"# p: host: a.com  ## commented out by shcl when setting p, 2026-10-04 00:15:00 PDT: E025 a colon then a space in a bare value\np: 5\n\tq: 1\n"),
		("r: \"open\n\tq: 1\n", "r",
			"# r: \"open  ## commented out by shcl when setting r, 2026-10-04 00:15:00 PDT: E017 unterminated quote in value\nr: 5\n\tq: 1\n"),
		("404: x\n\tq: 1\n", "\"404\"",
			"# 404: x  ## commented out by shcl when setting \"404\", 2026-10-04 00:15:00 PDT: E014 field name needs quotes\n\"404\": 5\n\tq: 1\n"),
	]:
		kdoc = shcl.Document.parse_keep_lines(text, shcl.Strictness.Standard)
		took = kdoc.set_int(set_path, 5)
		out = kdoc.to_canonical()
		if not took or kdoc.lost_count() != 0 or out != with_stamp(set_want):
			fails.append(f"kept gate: setting {set_path} in {text!r} wrote {out!r}")
			continue
		back = shcl.Document.parse(out)
		if back.diagnostics() or back.count(set_path) != 1 or back.to_canonical() != out:
			fails.append(f"kept gate: the reload of {out!r} differs")
		if kdoc.to_text_keep_lines() != (out, True):
			fails.append(f"kept gate: the keep save of {text!r} gave {kdoc.to_text_keep_lines()!r}")
	# Only the field the kept line opened: a child of it, or a field beside a
	# kept line, leaves the line as it was.
	for set_path, set_want in [("a.c", "a: [1\n\tb: 2\n\tc: 5\n"), ("z", "a: [1\n\tb: 2\n\nz: 5\n")]:
		kdoc = shcl.Document.parse("a: [1\n\tb: 2\n")
		if not kdoc.set_int(set_path, 5) or kdoc.to_canonical() != with_stamp(set_want):
			fails.append(f"kept gate: setting {set_path} beside a kept line wrote {kdoc.to_canonical()!r}")

	test_id("ddgq3", "a_setter_comments_out_every_kept_line_of_its_name")
	# A setter writing `a` writes every kept line named `a` in that block as
	# the noted comment, and a field it creates goes right under the first of
	# them, so a later hand fix never gives Multiple (2026100307163907).
	na, noa, nac = (f"  ## commented out by shcl when setting {p}, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing ']' on the line" for p in ("a", "o.a", "a.c"))
	for text, set_path, set_want, set_count in [
		# No loaded `a`: the new line goes under the first comment.
		("a: [1\ny: 3\n", "a", f"# a: [1{na}\na: 5\ny: 3\n", 1),
		("x: 1\na: [1\ny: 3\na: [2\n", "a", f"x: 1\n# a: [1{na}\na: 5\ny: 3\n# a: [2{na}\n", 1),
		# What was under the line goes under the new one.
		("a: [1\n\t# under\n\tb: [2\ny: 3\n", "a", f"# a: [1{na}\na: 5\n\t# under\n\tb: [2\ny: 3\n", 1),
		# At the end of a block.
		("o:\n\tx: 1\n\ta: [1\n", "o.a", f"o:\n\tx: 1\n\t# a: [1{noa}\n\ta: 5\n", 1),
		# A field made on the way writes its line too.
		("a: [1\ny: 3\n", "a.c", f"# a: [1{nac}\na:\n\tc: 5\ny: 3\n", 1),
		# A loaded `a` changes in place.
		("a: 1\nb: [1\na: [2\n", "a", f"a: 5\nb: [1\n# a: [2{na}\n", 1),
		# A kept line with a kept line under it stays as it is, since as a
		# comment it would leave that line under the field above.
		# Two valid lines wrote the first one here until a setter on a
		# repeated path was refused (2026100717500010); the refusal is
		# checked below.
		# ("a: 1\na: 2\n", "a", "a: 5\na: 2\n", 2),
		("a: 1\na: [2\n\tc: [3\n", "a", "a: 5\na: [2\n\tc: [3\n", 1),
	]:
		kdoc = shcl.Document.parse_keep_lines(text, shcl.Strictness.Standard)
		took = kdoc.set_int(set_path, 5)
		out = kdoc.to_canonical()
		if not took or kdoc.lost_count() != 0 or out != with_stamp(set_want):
			fails.append(f"kept gate: setting {set_path} in {text!r} wrote {out!r}")
			continue
		back = shcl.Document.parse(out)
		if back.count(set_path) != set_count or back.to_canonical() != out:
			fails.append(f"kept gate: the reload of {out!r} differs")
		if kdoc.to_text_keep_lines() != (out, True):
			fails.append(f"kept gate: the keep save of {text!r} gave {kdoc.to_text_keep_lines()!r}")
	# Two valid lines stay as they are: the setter refuses the path.
	kdoc = shcl.Document.parse_keep_lines("a: 1\na: 2\n", shcl.Strictness.Standard)
	if kdoc.set_int("a", 5) or kdoc.to_text_keep_lines() != (with_stamp("a: 1\na: 2\n"), True):
		fails.append(f"kept gate: two valid lines gave {kdoc.to_text_keep_lines()!r}")
	# set_comment makes the field without touching the line.
	kdoc = shcl.Document.parse("a: [1\ny: 3\n")
	if not kdoc.set_comment("a", "n") or kdoc.to_canonical() != with_stamp("a: [1\ny: 3\n\n# n\na:\n"):
		fails.append(f"kept gate: set_comment beside a kept line wrote {kdoc.to_canonical()!r}")

	test_id("ddggb", "a_note_names_the_zone_or_its_offset")
	# The zone's short name, else its offset; and the test clock's form.
	for offset, name, want in [
		(-420, "PDT", "PDT"), (-420, "", "UTC-07:00"), (240, "+04", "UTC+04:00"), (330, "IST", "IST"),
		(-150, "-0230", "UTC-02:30"), (0, "Pacific Daylight Time", "UTC+00:00"), (0, "", "UTC+00:00"),
	]:
		if shcl._zone_label(offset, name) != want:
			fails.append(f"note clock: zone label of {offset} {name!r} is {shcl._zone_label(offset, name)!r}, want {want!r}")
	for spec, want in [
		("2026-10-04 00:15:00 -420 PDT", ("2026-10-04 00:15:00", -420, "PDT")),
		("2026-10-04 00:15:00 60", ("2026-10-04 00:15:00", 60, "")),
		("2026-10-04 00:15:00", None),
		("2026-10-04 00:15:00 x PDT", None),
	]:
		if shcl._test_clock(spec) != want:
			fails.append(f"note clock: test clock {spec!r} read as {shcl._test_clock(spec)!r}")
	when, offset, name = shcl._local_clock()
	label = f"{when} {shcl._zone_label(offset, name)}"
	if not re.fullmatch(r"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d ([A-Za-z]+|UTC[+-]\d\d:\d\d)", label) or abs(offset) > 14 * 60:
		fails.append(f"note clock: the local clock gave {label!r} ({offset})")

	test_id("ddes9", "a_merged_layer_owes_its_kept_lines")
	kdoc = shcl.Document.parse("a: 1\n")
	kdoc.merge(shcl.Document.parse(kbase))
	if kdoc.lost_count() != 0 or "r: [1, 2\n" not in kdoc.to_canonical():
		fails.append("kept gate: a merged layer's kept line counted as lost or went missing")
	# Owed, not just present: taking it out again is a loss.
	kdoc.arena[kept_child(kdoc, "y")]._triv().leading.pop()
	if kdoc.lost_count() != 1:
		fails.append(f"kept gate: a merged kept line taken out gave lost_count {kdoc.lost_count()}, want 1")

	test_id("ddez6", "a_replaced_leaf_takes_its_settled_kept_line")
	# design.md's table: a settled kept line on a leaf the layer replaces goes
	# with the leaf's comments, so it is no longer owed.
	kdoc = shcl.Document.parse("x: 0\n\tc: 2\n  a: 5\nb: 1\n")
	if kdoc.remove("x.c") != 1 or kdoc.to_canonical() != with_stamp("x: 0\n# a: 5\nb: 1\n"):
		fails.append(f"kept gate: the replaced-leaf fixture wrote {kdoc.to_canonical()!r} after the remove")
	kdoc.merge(shcl.Document.parse("b: 9\n"))
	if kdoc.lost_count() != 0 or kdoc.to_canonical() != with_stamp("x: 0\nb: 9\n"):
		fails.append(f"kept gate: a replaced leaf's settled line lost {kdoc.lost_count()} and wrote {kdoc.to_canonical()!r}")

	test_id("ddez7", "a_footer_line_the_base_has_is_not_owed_twice")
	# design.md's table: the footer dedup skips a layer's kept line the base
	# already has, so that copy is not owed.
	kdoc = shcl.Document.parse("bad name: 1\n")
	kdoc.merge(shcl.Document.parse("bad name: 1\n"))
	if kdoc.lost_count() != 0 or kdoc.to_canonical() != with_stamp("bad name: 1\n"):
		fails.append(f"kept gate: a deduped footer line lost {kdoc.lost_count()} and wrote {kdoc.to_canonical()!r}")

	test_id("ddg74", "a_replaced_leaf_leaves_the_lines_beside_it")
	# design.md's table: a replaced leaf takes only its own comments, the ones
	# a remove would take. A settled line or a comment past a kept line beside
	# it stays with that line.
	kdoc = shcl.Document.parse("    srv: a\n  srv(x): [3\nb(x): [4\n# mine\nq: c\n")
	if kdoc.to_canonical() != with_stamp("srv: a\n# srv(x): [3\nb(x): [4\n# mine\nq: c\n"):
		fails.append(f"kept gate: the beside fixture loaded as {kdoc.to_canonical()!r}")
	kdoc.merge(shcl.Document.parse("q: 9\n"))
	if kdoc.lost_count() != 0 or kdoc.to_canonical() != with_stamp("srv: a\n# srv(x): [3\nb(x): [4\nq: 9\n"):
		fails.append(f"kept gate: a replaced leaf's neighbors lost {kdoc.lost_count()} and wrote {kdoc.to_canonical()!r}")
	kdoc = shcl.Document.parse("p:\n\tq: c\n\t# mine\n\tb(x): [4\n\t# n\n")
	kdoc.merge(shcl.Document.parse("p:\n\tq: 9\n"))
	if kdoc.lost_count() != 0 or kdoc.to_canonical() != with_stamp("p:\n\tb(x): [4\n\t# n\n\tq: 9\n"):
		fails.append(f"kept gate: a replaced leaf's lines below lost {kdoc.lost_count()} and wrote {kdoc.to_canonical()!r}")
	# The failure report above has run already, so these end the run here.
	if fails:
		test_id_end()
		raise SystemExit("\n".join(f"FAIL {f}" for f in fails))
	test_id("dc3sq", "diagnostics_hand_out_a_copy")
	# What a read hands out must not be the document's own list: a caller
	# clearing it used to take the document's diagnostics with it, and a failed
	# strict load handed out the same list again. Same fixture in Go.
	adoc = shcl.Document.parse("a: 1\na: 2\n")
	handed = adoc.diagnostics()
	if not handed:
		raise SystemExit("aliasing fixture: want a diagnostic to work with")
	handed.clear()
	if not adoc.diagnostics():
		raise SystemExit("diagnostics() handed out the document's own list")
	try:
		shcl.Document.parse_with("a\n", shcl.Strictness.Strict)
		raise SystemExit("aliasing fixture: want a strict load failure")
	except shcl.LoadError as e:
		e.diagnostics.clear()
		if e.document is not None and not e.document.diagnostics():
			raise SystemExit("LoadError shares the document's diagnostics list") from None
	test_id("dfz2f", "a_negative_count_is_a_value_error")
	# A count Rust and C take unsigned is a ValueError when negative, rather
	# than being read as a count: a mode of -1 made a file anyone can write, a
	# cap of -1 dropped every line, and a format of -1 named a backup
	# format-v-1. A wrong type is a TypeError, and 0 is still no cap. Go panics
	# for the same (2026112812433082).
	with tempfile.TemporaryDirectory() as nd:
		nfile = os.path.join(nd, "c.shcl")
		with open(nfile, "w", encoding="utf-8", newline="") as fh:
			fh.write("a: 1\n")
		ncalls = [
			("parse_limited max_nodes", lambda n: shcl.Document.parse_limited("a: 1\n", shcl.Strictness.Standard, n, 0, 0)),
			("parse_limited max_elements", lambda n: shcl.Document.parse_limited("a: 1\n", shcl.Strictness.Standard, 0, n, 0)),
			("parse_limited max_diags", lambda n: shcl.Document.parse_limited("a: 1\n", shcl.Strictness.Standard, 0, 0, n)),
			("read_file max_bytes", lambda n: shcl.read_file(nfile, n)),
			("backup_file_name format", lambda n: shcl.backup_file_name(nfile, n)),
			("write_backup format", lambda n: shcl.write_backup(nfile, "a: 1\n", n)),
			("save_file_with mode", lambda n: shcl.Document.parse("a: 1\n").save_file_with(os.path.join(nd, "m.shcl"), shcl.SaveOptions(create=True, mode=n))),
		]
		for nwhat, ncall in ncalls:
			for bad, err in ((-1, ValueError), (-(2**70), ValueError), ("1", TypeError), (True, TypeError), (1.0, TypeError)):
				try:
					ncall(bad)
				except err as e:
					if err is ValueError and nwhat.split()[-1] not in str(e):
						FAILS.append(f"{nwhat} {bad!r}: {e} does not name the argument")
				except Exception as e:
					FAILS.append(f"{nwhat} {bad!r}: {type(e).__name__} {e}, want {err.__name__}")
				else:
					FAILS.append(f"{nwhat} {bad!r}: no {err.__name__}")
		if sorted(os.listdir(nd)) != ["c.shcl"]:
			FAILS.append(f"a refused call left {sorted(os.listdir(nd))}")
	ndoc = shcl.Document.parse_limited("a: 1\nb: 2\n", shcl.Strictness.Standard, 0, 0, 0)
	if ndoc.diagnostics() or ndoc.get_int("b") != 2:
		FAILS.append("an uncapped parse_limited changed")
	if not shcl.backup_file_name("/x/c.shcl", 0).endswith("_format-v0.shcl"):
		FAILS.append("backup format 0 changed")
	test_id("dc26x", "parse_limited_caps")
	# parse_limited: the caps exist because a document amplifies to many times
	# its byte size in memory, so read_file's byte cap alone cannot bound a
	# load. Same fixture in every runner.
	ltext = "a: 1\nb: 2\nc: 3\nd: 4\n"
	ldoc = shcl.Document.parse_limited(ltext, shcl.Strictness.Standard, 2, 0)
	lcaps = [g for g in ldoc.diagnostics() if g.code == "E020"]
	if len(lcaps) != 1 or lcaps[0].line != 4:
		raise SystemExit(f"node cap: {[(g.line, g.code) for g in ldoc.diagnostics()]}")
	if ldoc.lost_count() != 1 or ldoc.get_int("a") != 1 or ldoc.exists("d"):
		raise SystemExit("node cap: remainder must be lost and unparsed")
	# A cap crossed by the document's last content line stops nothing, so
	# nothing reports (2026110613470304; it reported one E020 before).
	ldoc = shcl.Document.parse_limited("a: 1\nb: 2\nc: 3", shcl.Strictness.Standard, 2, 0)
	if sum(1 for g in ldoc.diagnostics() if g.code == "E020") != 0 or ldoc.lost_count() != 0:
		raise SystemExit("node cap crossed on the last line stops nothing")
	ldoc = shcl.Document.parse_limited("x.y.z: 1\n", shcl.Strictness.Standard, 1, 0)
	if sum(1 for g in ldoc.diagnostics() if g.code == "E020") != 0 or ldoc.get_int("x.y.z") != 1:
		raise SystemExit("node cap overshoot line must stay in the document")
	ldoc = shcl.Document.parse_limited(ltext, shcl.Strictness.Standard, 0, 0)
	if ldoc.diagnostics():
		raise SystemExit("uncapped parse_limited must match parse_with")
	ldoc = shcl.Document.parse_limited("arr: [1, 2, 3]\nok: 5\n", shcl.Strictness.Standard, 0, 2)
	lcaps = [g for g in ldoc.diagnostics() if g.code == "E021"]
	if len(lcaps) != 1 or lcaps[0].line != 1 or ldoc.exists("arr") or ldoc.get_int("ok") != 5 or ldoc.lost_count() != 1:
		raise SystemExit("element cap: the whole line is refused, the rest untouched")
	ldoc = shcl.Document.parse_limited("arr:\n\t- 1\n\t- 2\n\t- 3\n", shcl.Strictness.Standard, 0, 2)
	if sum(1 for g in ldoc.diagnostics() if g.code == "E021") != 1 or ldoc.get_int_array("arr") != [1, 2]:
		raise SystemExit("element cap: a stacked array keeps what fit")
	# A malformed array past the cap stayed E019 and kept. Since 2026-10-05
	# the cap wins over a broken value, so this is E021 now: see
	# a_cap_wins_over_a_broken_value.
	# ldoc = shcl.Document.parse_limited("arr: [1,, 2, 3]\nk: x\n\t- 1\n", shcl.Strictness.Standard, 0, 1)
	# lgot = [(g.line, g.code) for g in ldoc.diagnostics()]
	# if lgot != [(1, "E019"), (3, "E011")] or ldoc.lost_count() != 1 or "arr: [1,, 2, 3]" not in ldoc.to_canonical():
	# 	raise SystemExit(f"element cap over a refused line: {lgot} lost {ldoc.lost_count()}")
	# The count the cap judges is the count the array reads back as, spelling
	# by spelling: quoted commas, a backslash (a character, so it shields
	# nothing), the empty array, a quoted Unicode blank (content: only a space
	# or a tab is blank, and bare it is E025). Refused at one under, kept at
	# exact. A quote that never closes made the comma after it split before
	# the value syntax; that line is E017 now and binds nothing. An empty slot
	# is E019 now, and a bare comma E026.
	counts = [
		("[1, 2, 3]", 3), ('["a, b", c]', 2), ("[a\\, b, c]", 3), ("[]", 0),
		("[ ]", 0), (" a ", 1), ("[\"\", '']", 2), ("'a\", b'", 1),
		# ('"open, b', 2),
		("\\", 1), ('[x,"\u3000"]', 2), ('[x, "\u00a0y"]', 2), ("[80]", 1),
	]
	for spelling, n in counts:
		text = f"v: {spelling}\n"
		ldoc = shcl.Document.parse_limited(text, shcl.Strictness.Standard, 0, max(n, 1))
		if any(g.code == "E021" for g in ldoc.diagnostics()):
			raise SystemExit(f"{spelling!r} at cap {n}: E021")
		r = ldoc.read_string_array("v")
		if n == 0:
			if r.status != shcl.Status.Good or r.value:
				raise SystemExit(f"{spelling!r}: want empty, got {r.status}")
		elif r.status != shcl.Status.Good or len(r.value) != n:
			raise SystemExit(f"{spelling!r}: want {n} elements, got {r.value} {r.status}")
		if n >= 2:
			ldoc = shcl.Document.parse_limited(text, shcl.Strictness.Standard, 0, n - 1)
			if ldoc.lost_count() != 1:
				raise SystemExit(f"{spelling!r} at cap {n - 1}: not refused")
	# An open quote was judged before the cap and kept the line. Since
	# 2026-10-05 the cap wins: see a_cap_wins_over_a_broken_value.
	# ldoc = shcl.Document.parse_limited('v: [a, "open, b]\n', shcl.Strictness.Standard, 0, 1)
	# if [g.code for g in ldoc.diagnostics()] != ["E017"] or ldoc.lost_count() != 0:
	# 	raise SystemExit("refused line must report the cap alone")
	# A fence whose info string splits past the cap is refused with its block,
	# in both spellings, so the body never reads as live lines. Same fixture in
	# every runner. Only a comma with a blank after it splits since 20261006.
	for ftext in (
		"secrets:\n\t```a, b, c, d\n\tpassword: hunter2\n\t```\nafter: 1\n",
		"secrets: ```a, b, c, d\n\tpassword: hunter2\n\t```\nafter: 1\n",
	):
		ldoc = shcl.Document.parse_limited(ftext, shcl.Strictness.Standard, 0, 3)
		if (
			[g.code for g in ldoc.diagnostics()] != ["E021"]
			or ldoc.exists("secrets.password")
			or ldoc.get_int("after", None) != 1
			or ldoc.lost_count() != 1
		):
			raise SystemExit(f"{ftext!r}: a capped fence must go with its block")
	# What a capped parse holds is the text and its lines. The refused line
	# used to be built in full first (38x the text), so the cap saved nothing.
	btext = "arr: [" + "1, " * 200000 + "1]\nok: 5\n"
	tracemalloc.start()
	ldoc = shcl.Document.parse_limited(btext, shcl.Strictness.Standard, 0, 8)
	lpeak = tracemalloc.get_traced_memory()[1]
	tracemalloc.stop()
	if ldoc.lost_count() != 1 or ldoc.get_int("ok") != 5:
		raise SystemExit("capped parse: wrong result")
	if lpeak > len(btext) * 8:
		raise SystemExit(f"a capped parse held the array it refused: {lpeak} bytes for {len(btext)} of text")
	# Diagnostic cap: the first N are listed and one E022 tail counts the
	# rest. Its severity is Error when any unlisted one was, so a scan of the
	# list for errors still finds one and error_count stays nonzero.
	bad = "no colon\n" * 50
	ldoc = shcl.Document.parse_limited(bad, shcl.Strictness.Standard, 0, 0, 10)
	lds = ldoc.diagnostics()
	if len(lds) != 11 or any(g.code != "E014" for g in lds[:10]):
		raise SystemExit(f"diag cap: {[g.code for g in lds]}")
	if (lds[10].code, lds[10].severity, lds[10].line, lds[10].message) != (
		"E022", shcl.Severity.Error, 0, "diagnostic cap of 10 reached; 40 more not listed, 40 of them errors"
	):
		raise SystemExit(f"diag cap tail: {lds[10]}")
	if ldoc.error_count() != 11:
		raise SystemExit(f"diag cap: error count {ldoc.error_count()}")
	try:
		shcl.Document.parse_limited(bad, shcl.Strictness.Strict, 0, 0, 10)
		raise SystemExit("diag cap: capped strict load must fail")
	except shcl.LoadError:
		pass
	# Hints past the cap leave a Hint tail, so a document with no error still
	# loads at Strict.
	hints = "x: 1\nx: 2\ny: 1\ny: 2\n"
	ldoc = shcl.Document.parse_limited(hints, shcl.Strictness.Strict, 0, 0, 1)
	lds = ldoc.diagnostics()
	if [(g.code, g.severity) for g in lds] != [("H001", shcl.Severity.Hint), ("E022", shcl.Severity.Hint)]:
		raise SystemExit(f"hint tail: {[(g.code, g.severity) for g in lds]}")
	if not lds[1].message.endswith("1 more not listed, 0 of them errors") or ldoc.error_count() != 0:
		raise SystemExit(f"hint tail: {lds[1].message} {ldoc.error_count()}")
	# At the cap exactly, nothing is unlisted and there is no tail.
	if len(shcl.Document.parse_limited(hints, shcl.Strictness.Standard, 0, 0, 2).diagnostics()) != 2:
		raise SystemExit("at the cap: a tail appeared")
	# The stacked spelling refuses each element line past the cap on its own,
	# and every refusal is a diagnostic: with the element cap alone, 200k
	# refused lines cost more than the elements they refused. The diagnostic
	# cap is what bounds that.
	btext = "arr:\n" + "\t- 1\n" * 200000
	tracemalloc.start()
	ldoc = shcl.Document.parse_limited(btext, shcl.Strictness.Standard, 0, 8, 100)
	lpeak = tracemalloc.get_traced_memory()[1]
	tracemalloc.stop()
	if len(ldoc.diagnostics()) != 101 or ldoc.lost_count() != 200000 - 8:
		raise SystemExit("diagnostic-capped parse: wrong result")
	# 16x rather than 8x: the split lines alone are 10x here, since a
	# five-byte line is a fifty-byte str object. Uncapped it is 48x.
	if lpeak > len(btext) * 16:
		raise SystemExit(f"a diagnostic-capped parse held its unlisted diagnostics: {lpeak} bytes for {len(btext)} of text")
	try:
		shcl.Document.parse_limited(ltext, shcl.Strictness.Strict, 2, 0)
		raise SystemExit("capped strict load must fail")
	except shcl.LoadError as ex:
		if ex.document is None or ex.document.get_int("a") != 1:
			raise SystemExit("failed strict doc must stay readable") from None
	test_id("df005", "the_node_cap_counts_comment_and_kept_lines")
	# Comment lines and kept lines build no node but cost about what one
	# does, so the node cap counts them, and a file of nothing else stops at
	# the cap. E020 goes on the first line not parsed, and a cap crossed with
	# only blanks left stops nothing. Same fixture in every runner.
	def e020_at(d):
		return [g.line for g in d.diagnostics() if g.code == "E020"]
	# The cap is 3, so the fourth line taken is the one past it, and the
	# parse stops before the fifth.
	for what, one in (("comment", "# c\n"), ("kept", "a b\n"), ("mixed", "# c\na b\n")):
		ctext = one * 1000
		ldoc = shcl.Document.parse_limited(ctext, shcl.Strictness.Standard, 3, 0, 100)
		if e020_at(ldoc) != [5] or ldoc.lost_count() != ctext.count("\n") - 4:
			raise SystemExit(f"{what}: E020 at {e020_at(ldoc)}, lost {ldoc.lost_count()}")
	# Nodes and held lines share the one count.
	ldoc = shcl.Document.parse_limited("# c\na: 1\nb b\nc: 3\nd: 4\n", shcl.Strictness.Standard, 3, 0)
	if e020_at(ldoc) != [5] or ldoc.get_int("c") != 3:
		raise SystemExit(f"shared count: E020 at {e020_at(ldoc)}")
	# The comment that crosses it on the last line loads, and Strict takes it.
	ctext = "a: 1\n# b\n# c\n\n\n"
	ldoc = shcl.Document.parse_limited(ctext, shcl.Strictness.Standard, 2, 0)
	if ldoc.diagnostics():
		raise SystemExit(f"last-line comment: {[(g.line, g.code) for g in ldoc.diagnostics()]}")
	shcl.Document.parse_limited(ctext, shcl.Strictness.Strict, 2, 0)
	# The overshoot line stays, and the next one is the first not parsed.
	ldoc = shcl.Document.parse_limited("x.y.z: 1\nw: 2\n", shcl.Strictness.Standard, 1, 0)
	if e020_at(ldoc) != [2] or ldoc.get_int("x.y.z") != 1 or ldoc.lost_count() != 1:
		raise SystemExit(f"overshoot: E020 at {e020_at(ldoc)}, lost {ldoc.lost_count()}")

	test_id("df00a", "comment_and_kept_lines_count_against_the_node_cap")
	# A file of comment lines and kept lines builds no node, so the node cap
	# never fired and each line was held: 100 times the file at 4 MB. Set
	# against the same number of field lines, which stop at the cap and cost
	# only the per-line split.
	nlines, ncap = 200000, 1000
	htext = "".join("# a comment line\n" if k % 2 == 0 else "kept line\n" for k in range(nlines))
	ftext = "".join(f"k{k}: 1\n" for k in range(nlines))
	tracemalloc.start()
	shcl.Document.parse_limited(ftext, shcl.Strictness.Standard, ncap, 0)
	fpeak = tracemalloc.get_traced_memory()[1]
	tracemalloc.stop()
	tracemalloc.start()
	ldoc = shcl.Document.parse_limited(htext, shcl.Strictness.Standard, ncap, 0)
	hpeak = tracemalloc.get_traced_memory()[1]
	tracemalloc.stop()
	if hpeak >= fpeak * 2:
		raise SystemExit(f"a capped parse held its comment and kept lines: {hpeak} bytes against {fpeak} for as many field lines")
	if e020_at(ldoc) != [ncap + 2] or ldoc.lost_count() != nlines - ncap - 1:
		raise SystemExit(f"held lines: E020 at {e020_at(ldoc)}, lost {ldoc.lost_count()}")

	test_id("dfrg8", "blank_lines_cost_one_list_of_lines")
	# No cap counts a blank line, so the parse walks them all. What it holds
	# for each is its place in the list of lines, 8 bytes here, as every
	# empty line is the one empty string. A second list beside it, for the
	# carriage returns, made 17 times the file (2026110707441368). Under a
	# stamp, as a saved file has one, since the stamp's reading walks the
	# lines too.
	btext = "## SHCL format 3.0\n" + "\n" * 200000
	tracemalloc.start()
	shcl.Document.parse_limited(btext, shcl.Strictness.Standard, 1000, 1000, 100)
	bpeak = tracemalloc.get_traced_memory()[1]
	tracemalloc.stop()
	if bpeak >= len(btext) * 12:
		raise SystemExit(f"a capped parse of blank lines held {bpeak} bytes for {len(btext)} of text")

	test_id("dgp82", "field_reads_build_only_their_paths")
	# A field list read built every node's path to pick the few it names, and
	# a path is its parent's plus one segment, so a long name with many
	# children cost the children times the name: 2 GB for one value of a 1 MB
	# file (2026121521013629). Here 100 MB against a bound of 8 times the
	# text. Beside it, the property the paths keep: each instance path reads
	# back one field with that path, and the child lists cover every field
	# once. Same fixture in every runner.
	fr_long = "p" * 100000
	fr_text = "top: 1\n" + fr_long + ":\n" + "".join(f"\tv{k}: 1\n" for k in range(1000))
	fr_adoc = shcl.Document.parse_limited(fr_text, shcl.Strictness.Standard, 1010, 16, 100)
	for fr_what, fr_read, fr_want in (
		("one top-level value", lambda: fr_adoc.read_fields("top"), "top"),
		("one value under the long name", lambda: fr_adoc.read_fields(fr_long + ".v999"), fr_long + ".v999"),
		("the top level's children", lambda: fr_adoc.read_child_fields(""), "top"),
	):
		tracemalloc.start()
		fr_r = fr_read()
		fr_peak = tracemalloc.get_traced_memory()[1]
		tracemalloc.stop()
		if fr_r.status != shcl.Status.Good or not fr_r.value or fr_r.value[0].path != fr_want:
			raise SystemExit(f"{fr_what}: {fr_r.status} {len(fr_r.value)} field(s)")
		if fr_peak > len(fr_text) * 8:
			raise SystemExit(f"{fr_what} held {fr_peak} bytes on {len(fr_text)} of text")
	fr_doc = shcl.Document.parse("a: 1\na: 2\n\"x y\":\n\tb: 1\n\tb:\n\t\tc: 3\n\t\tc: 4\n\td: 4\nblk:\n\tk: 1\nblk:\n\tk: 2\n\tk: 3\nq.r: 5\n")
	fr_all = fr_doc.fields()
	fr_paths = fr_doc.instance_paths()
	if len(fr_all) < 10 or len(fr_paths) != len(fr_all):
		raise SystemExit(f"{len(fr_all)} fields, {len(fr_paths)} paths")
	for fr_p, fr_f in zip(fr_paths, fr_all):
		fr_one = fr_doc.read_fields(fr_p)
		if fr_one.status != shcl.Status.Good or fr_one.value != [fr_f]:
			raise SystemExit(f"{fr_p!r} reads back as {fr_one.status} {[(x.path, x.value) for x in fr_one.value]}")
	fr_known = set(fr_paths)
	fr_listed = len(fr_doc.read_child_fields("").value)
	for fr_f in fr_all:
		for fr_kid in fr_doc.read_child_fields(fr_f.path).value:
			if fr_kid.path not in fr_known:
				raise SystemExit(f"child {fr_kid.path!r} of {fr_f.path!r} is not an instance path")
			fr_listed += 1
	if fr_listed != len(fr_all):
		raise SystemExit(f"the child lists name {fr_listed} fields of {len(fr_all)}")

	test_id("dgp92", "unknown_field_messages_cut_a_long_path")
	# Each V001 message held the field's whole path, so every unknown child of
	# a long name copied the name: 100 MB of messages here, and 50 GB for a
	# 1.3 MB file (2026121521425694). A path past 200 characters is cut in the
	# middle, with its length after it, as a long value is. Same fixture in
	# every runner.
	uf_q198, uf_q199 = "q" * 198, "q" * 199
	uf_text = "top: 1\n" + "p" * 100000 + ":\n" + "".join(f"\tv{k}: 1\n" for k in range(1000)) + f"{uf_q198}:\n\tr: 1\n{uf_q199}:\n\tr: 1\n"
	uf_doc = shcl.Document.parse(uf_text)
	uf_schema = shcl.Document.parse('field: "*"\n')
	tracemalloc.start()
	uf_got = uf_doc.validate(uf_schema)
	uf_peak = tracemalloc.get_traced_memory()[1]
	tracemalloc.stop()
	uf_msgs = [d.message for d in uf_got if d.code == "V001"]
	if len(uf_msgs) != 1002:
		raise SystemExit(f"{len(uf_msgs)} V001 of {len(uf_got)}")
	for uf_i, uf_want in (
		(0, "unknown field '" + "p" * 100 + "..." + "p" * 97 + ".v0' (100003 chars)"),
		(1000, f"unknown field '{uf_q198}.r'"),
		(1001, "unknown field '" + "q" * 100 + "..." + "q" * 98 + ".r' (201 chars)"),
	):
		if uf_msgs[uf_i] != uf_want:
			raise SystemExit(f"V001 {uf_i} is {uf_msgs[uf_i][:300]!r}, want {uf_want[:300]!r}")
	if sum(len(m) for m in uf_msgs) > len(uf_text) * 4:
		raise SystemExit(f"{sum(len(m) for m in uf_msgs)} characters of V001 messages on {len(uf_text)} of text")
	if uf_peak > len(uf_text) * 16:
		raise SystemExit(f"validation held {uf_peak} bytes on {len(uf_text)} of text")

	test_id("ddkh3", "a_cap_wins_over_a_broken_value")
	# An item or a line past the caller's element cap is E021 and dropped,
	# even when its value is broken: the cap wins over a value fault. A fault
	# in the path or the name still comes first, and a broken item within the
	# cap is still kept. Same fixture in every runner.

	def cap_codes(text, cap):
		cdoc = shcl.Document.parse_limited(text, shcl.Strictness.Standard, 0, cap)
		return [(g.line, g.code) for g in cdoc.diagnostics()], cdoc.lost_count(), cdoc.to_canonical()

	# Bracket arrays: an empty slot, an open quote, no closing bracket, text
	# after it. Each is E021 at a cap below its length, and its own code at a
	# cap that fits.
	for ctext, own in (
		("arr: [1,, 2, 3]\n", "E019"),
		('arr: [a, "open, b]\n', "E017"),
		("arr: [a, b, c\n", "E019"),
		("arr: [a, b] c\n", "E019"),
		("arr: [a, b c, d]\n", "E025"),
	):
		got, lost, out = cap_codes(ctext, 1)
		if got != [(1, "E021")] or lost != 1 or "arr" in out:
			raise SystemExit(f"{ctext!r} at cap 1: {got} lost {lost} out {out!r}")
		got, lost, _ = cap_codes(ctext, 9)
		if got != [(1, own)] or lost != 0:
			raise SystemExit(f"{ctext!r} under the cap: {got} lost {lost}")
	# A bare comma outside brackets counts its pieces the same way.
	if cap_codes("a: x, y, z\n", 2)[0] != [(1, "E021")]:
		raise SystemExit(f"bare comma past the cap: {cap_codes('a: x, y, z', 2)[0]}")
	if cap_codes("a: x, y, z\n", 3)[0] != [(1, "E026")]:
		raise SystemExit(f"bare comma within the cap: {cap_codes('a: x, y, z', 3)[0]}")
	# A stacked item past the cap is dropped whatever it holds; within the
	# cap a broken one is kept and the list loads around it.
	got, lost, out = cap_codes("x:\n\t- a\n\t- b\n\t- \"open\n\t- c d\nz: 1\n", 2)
	if got != [(4, "E021"), (5, "E021")] or lost != 2 or out != with_stamp("x:\n\t- a\n\t- b\nz: 1\n"):
		raise SystemExit(f"items past the cap: {got} lost {lost} out {out!r}")
	got, lost, out = cap_codes("x:\n\t- a\n\t- \"open\n\t- b\n", 2)
	if got != [(3, "E017")] or lost != 0 or '- "open' not in out:
		raise SystemExit(f"a broken item within the cap: {got} lost {lost} out {out!r}")
	# An element under a field with a value is E011, cap or not.
	if cap_codes("k: x\n\t- 1\n", 1)[0] != [(2, "E011")]:
		raise SystemExit("item under a value")
	# The path and the name are judged first.
	if cap_codes("404: [a, b, c]\n", 1)[0] != [(1, "E014")]:
		raise SystemExit(f"a bad name past the cap: {cap_codes('404: [a, b, c]', 1)[0]}")

	test_id("ddkh4", "no_colon_repair_stays_narrow")
	# Only one clean name or path with no colon is repaired (E015), a bad bare
	# name like 404 included. Anything with a blank in a bare name could be a
	# name or a name and a value, so it is E014 and kept as written.
	for nline, nquoted in (
		("square-miles 300", '"square-miles 300"'),
		("this is ! not parseable", '"this is ! not parseable"'),
		("user name", '"user name"'),
		("user\tname", '"user◉TAB◉name"'),
		("a.b c", 'a."b c"'),
	):
		ndoc = shcl.Document.parse(f"k: 1\n{nline}\nz: 2\n")
		if [g.code for g in ndoc.diagnostics()] != ["E014"]:
			raise SystemExit(f"{nline!r}: {ndoc.diagnostics()}")
		if ndoc.lost_count() != 0:
			raise SystemExit(f"{nline!r}: lost_count {ndoc.lost_count()}")
		if ndoc.to_canonical() != with_stamp(f"k: 1\n{nline}\nz: 2\n"):
			raise SystemExit(f"{nline!r} wrote {ndoc.to_canonical()!r}")
		if ndoc.exists(nquoted):
			raise SystemExit(f"{nline!r} bound {nquoted}")
	# The message names where the second word starts, as before chunk A.
	ndoc = shcl.Document.parse("a:\n\t  square-miles 300\n")
	if ndoc.diagnostics()[0].message != "malformed line skipped: unexpected character after the path, at column 17":
		raise SystemExit(f"message {ndoc.diagnostics()[0].message!r}")
	for nline, nout in (("404", '"404":'), ("-x", '"-x":'), ("a.9b", 'a:\n\t"9b":')):
		ndoc = shcl.Document.parse(f"{nline}\n")
		if [g.code for g in ndoc.diagnostics()] != ["E015"]:
			raise SystemExit(f"{nline!r}: {ndoc.diagnostics()}")
		if ndoc.to_canonical() != with_stamp(f"{nout}\n"):
			raise SystemExit(f"{nline!r} wrote {ndoc.to_canonical()!r}")
	test_id("dbeb2", "set_int_refuses_past_64_bits")
	# Also python-only: an int outside the 64-bit range the other three
	# bindings use writes text every reader calls bad-type, so the setter
	# refuses instead. The edges themselves still write.
	rdoc = shcl.Document.parse("a: 1")
	if rdoc.set_int("b", 1 << 63) or rdoc.set_int("b", -(1 << 63) - 1):
		raise SystemExit("set_int accepted an out-of-range value")
	if rdoc.set_int_array("c", [1, 1 << 64]):
		raise SystemExit("set_int_array accepted an out-of-range value")
	if not rdoc.set_int("d", (1 << 63) - 1) or not rdoc.set_int("e", -(1 << 63)):
		raise SystemExit("set_int refused an in-range edge")
	if rdoc.to_canonical() != with_stamp("a: 1\n\nd: 9223372036854775807\n\ne: -9223372036854775808\n"):
		raise SystemExit(f"set_int range check left the wrong document: {rdoc.to_canonical()!r}")
	test_id("dbeb3", "deep_documents_from_a_deep_caller")
	# Also python-only: the frame budget is small, so a document at the
	# documented depth cap has to survive every walk from an already-deep
	# caller. Merge and clone were the two still recursing.
	deep = "\n".join("\t" * i + f"l{i}:" for i in range(511)) + "\n" + "\t" * 511 + "v: 1\n"

	def _at_depth(k, fn):
		if k:
			return _at_depth(k - 1, fn)
		return fn()

	def _merge_deep():
		base = shcl.Document.parse(deep)
		base.merge(shcl.Document.parse(deep))
		return base.to_canonical()

	if _at_depth(900, _merge_deep) != _merge_deep():
		raise SystemExit("deep merge from a deep caller diverged")
	# Wildcard resolution, validation through mounts and the unknown-field
	# sweep behind it, and generation through mounts each recursed one
	# frame per level, so from a caller 600 frames deep a document or
	# schema at the cap raised RecursionError. Each from that depth.
	ddoc = shcl.Document.parse(deep)
	stars = ".".join(["*"] * 512)
	if _at_depth(600, lambda: ddoc.count(stars)) != 1:
		raise SystemExit("deep wildcard resolve from a deep caller")
	vschema = shcl.Document.parse("field: l0\n\tinherits: f\nfragment: f\n\tfield: *\n\t\tinherits: f\n")
	if _at_depth(600, lambda: ddoc.validate(vschema)) != []:
		raise SystemExit("deep validate through mounts from a deep caller")
	wschema = shcl.Document.parse(f"field: {stars}\n")
	if _at_depth(600, lambda: ddoc.validate(wschema)) != []:
		raise SystemExit("deep wildcard validate from a deep caller")
	# 512 distinct fragments in one chain: a re-entered name cuts at once,
	# so only a chain that long reaches the depth cut.
	gs = ["field: a\n\tinherits: f0\n"]
	for k in range(512):
		gs.append(f"fragment: f{k}\n\tfield: b\n" + (f"\t\tinherits: f{k + 1}\n" if k < 511 else ""))
	gschema = shcl.Document.parse("".join(gs))
	gtext, gfaults = _at_depth(600, lambda: shcl.generate(gschema))
	if gfaults or gtext != shcl.generate(gschema)[0] or gtext.count("\n#") < 512:
		raise SystemExit("deep generate through mounts from a deep caller")
	test_id("dd6h9", "file_tier_load_save")
	# load_file/save_file: the status separates absent / unreadable / parsed
	# with errors / clean, and a save round-trips through the atomic write.
	# Same fixture in every runner.
	with tempfile.TemporaryDirectory() as td:
		fpath = os.path.join(td, "t.shcl")
		_, fst = shcl.Document.load_file(fpath)
		if fst != shcl.FileStatus.NotFound:
			raise SystemExit(f"load_file missing got {fst}")
		_, fst = shcl.Document.load_file(td)  # a directory is not readable
		if fst != shcl.FileStatus.Unreadable:
			raise SystemExit(f"load_file directory got {fst}")
		# Python-only, so not in the shared fixture: a NUL in the path raises
		# ValueError out of the path calls where the other bindings report. Both
		# halves promise a status or a message, never a throw.
		_, fst = shcl.Document.load_file("a\0b")
		if fst != shcl.FileStatus.Unreadable:
			raise SystemExit(f"load_file NUL path got {fst}")
		try:
			shcl.Document.parse("a: 1").save_file("a\0b")
			raise SystemExit("save_file NUL path reported success")
		except shcl.SaveFailed:
			pass
		# Bad encoding is unreadable too: the parser assumes well-formed text, so a
		# binary file loading clean would read back mangled and a later save would
		# write the mangled version over the original.
		with open(fpath, "wb") as fbin:
			fbin.write(b"a: 1\nb: \xff\xfe bad\n")
		fdoc, fst = shcl.Document.load_file(fpath)
		if fst != shcl.FileStatus.Unreadable or fdoc.to_canonical() != with_stamp(""):
			raise SystemExit(f"load_file bad encoding got {fst} {fdoc.to_canonical()!r}")
		# newline="" on the seeds below: text mode would translate \n on windows,
		# so the fixture would be feeding different bytes there than anywhere else.
		with open(fpath, "w", encoding="utf-8", newline="") as fh:
			fh.write("a: 1\n: broken\n")
		fdoc, fst = shcl.Document.load_file(fpath)
		if fst != shcl.FileStatus.HadErrors:
			raise SystemExit(f"load_file broken got {fst}")
		if fdoc.get_int("a", default=0) != 1:
			raise SystemExit("load_file broken read failed")
		with open(fpath, "w", encoding="utf-8", newline="") as fh:
			fh.write("a: 1\nb: x\n")
		fdoc, fst = shcl.Document.load_file(fpath)
		if fst != shcl.FileStatus.Clean:
			raise SystemExit(f"load_file clean got {fst}")
		# read_file is the load's read half on its own: the exact bytes, or
		# the status. The cap counts bytes, and a file exactly at it passes.
		# Same fixture in every runner.
		if shcl.read_file(fpath, 0) != ("a: 1\nb: x\n", shcl.FileStatus.Clean):
			raise SystemExit("read_file")
		if shcl.read_file(fpath, 10) != ("a: 1\nb: x\n", shcl.FileStatus.Clean):
			raise SystemExit("read_file at the cap")
		if shcl.read_file(fpath, 9) != (None, shcl.FileStatus.Unreadable):
			raise SystemExit("read_file past the cap")
		# A cap given as the type maximum used to overflow the over-cap probe
		# and read nothing. Same fixture in every runner.
		if shcl.read_file(fpath, sys.maxsize) != ("a: 1\nb: x\n", shcl.FileStatus.Clean):
			raise SystemExit("read_file at the largest cap")
		if shcl.read_file(os.path.join(td, "none.shcl"), 0) != (None, shcl.FileStatus.NotFound):
			raise SystemExit("read_file missing")
		if not fdoc.set_int("c", 3):
			raise SystemExit("set_int c failed")
		fdoc.save_file(fpath)
		fback, fst = shcl.Document.load_file(fpath)
		if fst != shcl.FileStatus.Clean or fback.to_canonical() != fdoc.to_canonical():
			raise SystemExit("save round-trip mismatch")
		# Creating a file and overwriting one are two different code paths in
		# the write - the create picks its own mode, the overwrite copies the
		# target's, and the publish step differs by platform (windows goes
		# through ReplaceFile, with a rename fallback). Both run everywhere: an
		# overwrite used to throw outright on windows here, which no POSIX-only
		# fixture could ever have caught. Same fixture in every runner.
		fresh = os.path.join(td, "fresh.shcl")
		ndoc = shcl.Document.parse("a: 1\n")
		ndoc.save_file(fresh)
		back, bst = shcl.Document.load_file(fresh)
		if bst != shcl.FileStatus.Clean or back.to_canonical() != with_stamp("a: 1\n"):
			raise SystemExit("new file did not round-trip")
		ndoc.save_file(fresh)
		back, bst = shcl.Document.load_file(fresh)
		if bst != shcl.FileStatus.Clean or back.to_canonical() != with_stamp("a: 1\n"):
			raise SystemExit("overwritten file did not round-trip")

		test_id("ddaxv", "save_writes_lf_bytes")
		# A load reads a CR as a blank, so only the bytes show a text-mode fd on
		# windows. Python-only: the other three write through binary handles.
		lfdoc = shcl.Document.parse("a: 1\nb:\n\tc: 2\n")
		lf = os.path.join(td, "lf.shcl")
		for how in ("create", "overwrite"):
			lfdoc.save_file(lf)
			written = Path(lf).read_bytes()
			if written != b"a: 1\nb:\n\tc: 2\n## SHCL format 3.0\n":
				raise SystemExit(f"{how} wrote {written!r}")

		test_id("dbhad", "save_keeps_the_file_mode")
		# A new file ends up where an ordinary create puts one - 0666 narrowed by the
		# umask - and an existing one keeps the mode it had. Neither is visible
		# on stdout, so no corpus case can see either, and neither is a windows
		# concept, so the mode half is POSIX-only.
		if os.name == "posix":
			probe = os.path.join(td, "probe")
			Path(probe).touch()
			mode_want = os.stat(probe).st_mode & 0o777
			born = os.path.join(td, "born.shcl")
			ndoc.save_file(born)
			mode = os.stat(born).st_mode & 0o777
			if mode != mode_want:
				raise SystemExit(f"new file mode {mode:o}, want {mode_want:o}")
			# codeql[py/overly-permissive-file] a fixture mode the test reads back
			os.chmod(born, 0o640)
			ndoc.save_file(born)
			mode = os.stat(born).st_mode & 0o777
			if mode != 0o640:
				raise SystemExit(f"existing file mode {mode:o}, want 640")
			test_id("dbzbp", "save_keeps_set_id_bits")
			# setuid and setgid come over too: applying the mode before the
			# data lets the kernel clear them on the write.
			# BSD gives a new file the directory's group, and refuses setgid on
			# a file whose group the caller is not in. Its own group fixes both.
			try:
				os.chown(born, -1, os.getegid())
				# codeql[py/overly-permissive-file] a fixture mode the test reads back
				os.chmod(born, 0o6750)
			except PermissionError:
				# Not allowed here, and the check below skips it.
				pass
			if os.stat(born).st_mode & 0o7777 == 0o6750:
				ndoc.save_file(born)
				if os.stat(born).st_mode & 0o7777 != 0o6750:
					raise SystemExit("save dropped a set-id bit")
			else:
				# Setgid is cleared when the file's group is not one of the caller's,
				# which happens on ordinary boxes. The skip was silent, so this
				# fixture passed wherever it fired.
				got = os.stat(born).st_mode & 0o7777
				print(f"conformance: skipping the set-id fixture (mode came back {got:o}, want 6750)")
				test_skip()
			test_id("dbxkp", "save_creates_the_file_behind_a_dangling_symlink")
			# A link to a file that is not there yet is written through like any
			# other link: the file appears where the link points and the link
			# stays a link. Same fixture in every POSIX runner.
			os.mkdir(os.path.join(td, "real"))
			link = os.path.join(td, "c.shcl")
			os.symlink("real/c.shcl", link)
			shcl.Document.parse("a: 1\n").save_file(link)
			if not os.path.islink(link):
				raise SystemExit("save replaced the dangling link")
			if _read(os.path.join(td, "real", "c.shcl")) != with_stamp("a: 1\n"):
				raise SystemExit("save did not create the file behind the link")
			test_id("dct3s", "save_takes_a_name_with_no_early_character_start")
			# A name whose first 64 bytes hold no character start: the cut backs
			# off to nothing, and the temp name used to fall back to the whole
			# path, directory and all, so the save failed. Python-only: the
			# other three have no fallback to reach.
			os.mkdir(os.path.join(td, "sub"))
			odd = os.path.join(td, "sub", os.fsdecode(b"\xc3" + b"\x80" * 70))
			# A filesystem that holds UTF-8 names only, such as ZFS with
			# utf8only, refuses this name whatever the temp is called.
			try:
				with open(odd, "w"):
					pass
				os.remove(odd)
				takes_odd = True
			except OSError:
				takes_odd = False
				print("conformance: skipping the non-UTF-8 name save (this filesystem refuses the name)")
				test_skip()
			if takes_odd:
				try:
					shcl.write_file_atomic(odd, "a: 1\n")
				except shcl.WriteError as werr:
					raise SystemExit(f"save of a name with no early character start failed: {werr}") from None
				if _read(odd) != "a: 1\n":
					raise SystemExit("save of a name with no early character start wrote the wrong text")
		if os.name != "nt":
			test_id("dbzrc", "save_reports_a_symlink_cycle_instead_of_replacing_it")
			# Two links pointing at each other resolve to nothing, so the save
			# fails and says why. It must not "fix" the cycle by dropping a
			# regular file over one of the links. Same fixture in every POSIX
			# runner.
			cyc_a = os.path.join(td, "cyc-a.shcl")
			cyc_b = os.path.join(td, "cyc-b.shcl")
			os.symlink("cyc-b.shcl", cyc_a)
			os.symlink("cyc-a.shcl", cyc_b)
			try:
				shcl.Document.parse("a: 1\n").save_file(cyc_a)
				raise SystemExit("a symlink cycle saved without an error")
			except shcl.SaveFailed:
				pass
			for link in (cyc_a, cyc_b):
				if not os.path.islink(link):
					raise SystemExit("a symlink cycle was replaced by a regular file")
			test_id("dcvb1", "save_replaces_only_a_regular_file")
			# Save outcomes in design.md, the rows the CLI's own check hides. A
			# FIFO was swapped for a regular file at exit 0, a link whose text
			# names a directory made a file of that name, and Go cleaned `lnk/..`
			# as text where the kernel follows lnk first. Same fixture in every
			# POSIX runner.
			tdoc = shcl.Document.parse("a: 1\n")
			fifo = os.path.join(td, "p.shcl")
			os.mkfifo(fifo)
			try:
				tdoc.save_file(fifo)
				raise SystemExit("a FIFO saved without an error")
			except shcl.SaveFailed:
				pass
			if not stat.S_ISFIFO(os.lstat(fifo).st_mode):
				raise SystemExit("a FIFO was replaced by a regular file")
			ldir = os.path.join(td, "l.shcl")
			os.symlink("d/", ldir)
			try:
				tdoc.save_file(ldir)
				raise SystemExit("a link naming a directory saved without an error")
			except shcl.SaveFailed:
				pass
			if os.path.lexists(os.path.join(td, "d")):
				raise SystemExit("a link naming a directory made a file")
			os.makedirs(os.path.join(td, "tgt", "real", "sub"))
			os.makedirs(os.path.join(td, "tgt", "top"))
			os.symlink("../real/sub", os.path.join(td, "tgt", "top", "lnkdir"))
			os.symlink("../x.shcl", os.path.join(td, "tgt", "real", "sub", "f.shcl"))
			tdoc.save_file(os.path.join(td, "tgt", "top", "lnkdir", "f.shcl"))
			if _read(os.path.join(td, "tgt", "real", "x.shcl")) != with_stamp("a: 1\n"):
				raise SystemExit("save did not create the file behind lnk/..")
			if os.path.lexists(os.path.join(td, "tgt", "top", "x.shcl")):
				raise SystemExit("lnk/.. was cleaned as text")
		if os.name == "nt":
			test_id("dbxkq", "save_rewrites_a_read_only_file")
			# A read-only target is rewritten, as it is on POSIX, and comes back
			# read-only; no temp file is left behind. Same fixture in every runner.
			ro = os.path.join(td, "ro.shcl")
			with open(ro, "w", encoding="utf-8", newline="") as fh:
				fh.write("a: 1\n")
			os.chmod(ro, stat.S_IREAD)
			# A parse never read the file there, so these saves force.
			rforce = shcl.SaveOptions(force=True)
			shcl.Document.parse("a: 2\n").save_file_with(ro, rforce)
			if _read(ro) != with_stamp("a: 2\n"):
				raise SystemExit("read-only file not rewritten")
			if os.stat(ro).st_mode & stat.S_IWRITE:
				raise SystemExit("rewritten file did not come back read-only")
			if [n for n in os.listdir(td) if ".tmp" in n]:
				raise SystemExit("read-only rewrite left a temp file")
			os.chmod(ro, stat.S_IREAD | stat.S_IWRITE)
			test_id("dc3vw", "save_keeps_hidden_and_system")
			# Hidden and system come back too: ReplaceFile's preserve list does
			# not include the basic attributes and the os.replace fallback
			# keeps none, so a hidden config used to come back visible.
			import ctypes

			# WinDLL and st_file_attributes exist only on windows, and mypy
			# checks this file against the POSIX stubs, where both are absent.
			k32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
			k32.SetFileAttributesW(ro, 0x2 | 0x4)
			shcl.Document.parse("a: 3\n").save_file_with(ro, rforce)
			after = os.stat(ro).st_file_attributes  # type: ignore[attr-defined]
			if not after & 0x2:
				raise SystemExit("file did not come back hidden")
			if not after & 0x4:
				raise SystemExit("file did not come back system")
			k32.SetFileAttributesW(ro, 0x80)
			windows_publish_failures(td)
			test_id("ddath", "temp_takes_the_targets_dacl")
			_temp_takes_the_targets_dacl(td)
		test_id("dbxkr", "a_surrogate_save_leaves_no_temp_file")
		# A document holding a lone surrogate has no UTF-8 spelling; the save
		# fails like any other failed write, and leaves no temp file behind.
		# A setter put the surrogate in until setters refused text with no UTF-8
		# spelling (2026100815543610); a parse still keeps one.
		# surdoc = shcl.Document.parse("a: 1\n")
		# if not surdoc.set_string("s", "\udcff"):
		# 	raise SystemExit("set_string refused a surrogate")
		surdoc = shcl.Document.parse("a: 1\ns: \udcff\n")
		if surdoc.read_string("s").value != "\udcff":
			raise SystemExit("the parse dropped a surrogate")
		try:
			surdoc.save_file(fpath + ".sur")
			raise SystemExit("save_file wrote a lone surrogate")
		except shcl.SaveFailed:
			pass
		if [n for n in os.listdir(td) if ".tmp" in n]:
			raise SystemExit("failed save left a temp file")
		test_id("ddqfx", "write_status_values_in_order")
		# Every reason a write gives, in the order every binding numbers them.
		# The other three print the same names. Same fixture in every runner.
		wnames = [st.name for st in shcl.WriteStatus]
		if wnames != ["Ok", "NotFound", "Unreadable", "PermissionDenied", "DiskFull", "ReadOnly", "IsDirectory", "NotRegular", "Other"]:
			raise SystemExit(f"WriteStatus names {wnames}")
		if [st.value for st in shcl.WriteStatus] != list(range(len(wnames))):
			raise SystemExit(f"WriteStatus values {[st.value for st in shcl.WriteStatus]}")
		test_id("ddqg0", "write_status_only_ok_is_true")
		# Python-only, as with SetStatus.
		for wst in shcl.WriteStatus:
			if bool(wst) != (wst is shcl.WriteStatus.Ok):
				raise SystemExit(f"bool({wst}) is {bool(wst)}")
		test_id("ddqg1", "write_file_atomic_raises")
		# A failed write raises, as the saves do, where it used to return the
		# message: a bare call read as success. Same message as before.
		wdir = os.path.join(td, "wrstat")
		os.mkdir(wdir)
		shcl.write_file_atomic(os.path.join(wdir, "ok.shcl"), "a: 1\n")
		wmissing = os.path.join(wdir, "nope", "t.shcl")
		try:
			shcl.write_file_atomic(wmissing, "a: 1\n")
			raise SystemExit("a write into a missing folder went through")
		except shcl.WriteError as wfail:
			if not str(wfail).startswith(wmissing + ": ") or wfail.status is not shcl.WriteStatus.NotFound:
				raise SystemExit(f"a write into a missing folder: {wfail!r} {wfail.status}") from None
		test_id("ddwn3", "write_failure_names_no_temp_file")
		# FILE: and the system's own message, as the other three say it. The OS
		# error's own text names the temp file as a repr, which doubled a
		# windows path's backslashes (2026100719122102), so the errors here
		# carry one on every platform.
		wtarget = os.path.join(wdir, "reason.shcl")
		wdenied = os.strerror(errno.EACCES)
		wtmp = "C:\\Users\\x\\.reason.shcl.tmp1.0"

		def deny_open(*_a: Any, **_k: Any) -> int:
			raise PermissionError(errno.EACCES, wdenied, wtmp)

		def deny_replace(*_a: Any, **_k: Any) -> None:
			raise PermissionError(errno.EACCES, wdenied, wtmp, "C:\\Users\\x\\reason.shcl")

		wcalls: list[tuple[str, Any, str]] = [("temp file", deny_open, f"{wtarget}: can't create a temporary file: {wdenied}")]
		# A replace on windows is ReplaceFile first, so only POSIX gets here.
		if os.name != "nt":
			wcalls.append(("publish", deny_replace, f"{wtarget}: {wdenied}"))
		for wwhat, wfake, wwant in wcalls:
			if wwhat == "publish":
				shcl.write_file_atomic(wtarget, "a: 1\n")
			wgot = ""
			with mock.patch.object(os, "open" if wwhat == "temp file" else "replace", wfake):
				try:
					shcl.write_file_atomic(wtarget, "a: 2\n")
				except shcl.WriteError as wfail:
					wgot = str(wfail)
			if wgot != wwant:
				raise SystemExit(f"a failed {wwhat} says {wgot!r}, want {wwant!r}")
		test_id("ddqfy", "write_status_names_each_failure")
		# A failed write says why as a value, beside the message it always
		# had: from write_file_atomic, a save, write_backup and upgrade_file. A
		# full disk and a read-only filesystem can't be made here without root;
		# the table test below maps those. Same fixture in every runner.
		os.mkdir(os.path.join(wdir, "sub"))

		def wstatus(call: Any) -> Optional[shcl.WriteStatus]:
			try:
				call()
			except (shcl.WriteError, shcl.SaveFailed, shcl.UpgradeFailed) as wfail:
				return wfail.status
			return None

		wdoc = shcl.Document.parse("a: 1\n")
		wkept = shcl.Document.parse_keep_lines("a: 1\n", shcl.Strictness.Standard)

		def wat(name: str) -> str:
			return os.path.join(wdir, name)

		wrows: list[tuple[str, Any, Optional[shcl.WriteStatus]]] = [
			("a plain write", lambda: shcl.write_file_atomic(wat("ok.shcl"), "a: 1\n"), None),
			("save into a missing folder", lambda: wdoc.save_file(wmissing), shcl.WriteStatus.NotFound),
			("lossy save into a missing folder", lambda: wdoc.save_file_lossy(wmissing), shcl.WriteStatus.NotFound),
			("kept save into a missing folder", lambda: wkept.save_file_keep_lines(wmissing), shcl.WriteStatus.NotFound),
			("under a file", lambda: shcl.write_file_atomic(wat("ok.shcl/t.shcl"), "a: 1\n"), shcl.WriteStatus.NotFound),
			("over a directory", lambda: shcl.write_file_atomic(wat("sub"), "a: 1\n"), shcl.WriteStatus.IsDirectory),
			("through a trailing separator", lambda: shcl.write_file_atomic(wat("ok.shcl") + "/", "a: 1\n"), shcl.WriteStatus.IsDirectory),
			("upgrade of a directory", lambda: shcl.upgrade_file(wat("sub"), None, True), shcl.WriteStatus.IsDirectory),
		]
		with open(wat("bin.shcl"), "wb") as bfh:
			bfh.write(b"a: \xff\n")
		wrows.append(("upgrade of a file that is not UTF-8", lambda: shcl.upgrade_file(wat("bin.shcl"), None, True), shcl.WriteStatus.Unreadable))
		try:
			shcl.upgrade_file(wat("bin.shcl"), None, True)
		except shcl.UpgradeFailed as bfail:
			if "UTF-8" not in str(bfail):
				raise SystemExit(f"upgrade of a file that is not UTF-8: {bfail}") from None
		if os.name != "nt":
			os.mkfifo(wat("p.shcl"))
			wrows.append(("over a FIFO", lambda: shcl.write_file_atomic(wat("p.shcl"), "a: 1\n"), shcl.WriteStatus.NotRegular))
			wrows.append(("upgrade of a FIFO", lambda: shcl.upgrade_file(wat("p.shcl"), None, True), shcl.WriteStatus.NotRegular))
		for what, call, want in wrows:
			got = wstatus(call)
			if got is not want:
				raise SystemExit(f"{what}: {got}, want {want}")
		if os.name != "nt":
			# root writes anyway, so the rows wait for a probe that is refused.
			shut = wat("shut")
			os.mkdir(shut)
			v2 = os.path.join(shut, "v2.shcl")
			with open(v2, "w", encoding="utf-8") as fh:
				fh.write("x: a,b\n")
			os.chmod(shut, 0o500)
			try:
				try:
					with open(os.path.join(shut, "probe"), "w"):
						pass
					refused = False
				except OSError:
					refused = True
				if refused:
					for what, call in (
						("into a shut folder", lambda: shcl.write_file_atomic(os.path.join(shut, "t.shcl"), "a: 1\n")),
						("backup into a shut folder", lambda: shcl.write_backup(v2, "x: a,b\n", 2)),
						("upgrade in a shut folder", lambda: shcl.upgrade_file(v2, "2.0", True)),
					):
						got = wstatus(call)
						if got is not shcl.WriteStatus.PermissionDenied:
							raise SystemExit(f"{what}: {got}")
					# A file it may not read says so, not that it isn't UTF-8
					# (2026101514324707).
					locked = wat("locked.shcl")
					with open(locked, "w", encoding="utf-8") as fh:
						fh.write("a: 1\nb 2\n")
					os.chmod(locked, 0o000)
					try:
						shcl.upgrade_file(locked, None, True)
						raise SystemExit("upgrade of a file it may not read: no error")
					except shcl.UpgradeFailed as lfail:
						if lfail.status is not shcl.WriteStatus.PermissionDenied or "UTF-8" in str(lfail):
							raise SystemExit(f"upgrade of a file it may not read: {lfail.status} {lfail}") from None
			finally:
				os.chmod(shut, 0o700)
		test_id("ddqfz", "write_status_of_os_errors")
		# The table from an OS error to a write's reason. Most rows can't be
		# made to happen on a test box: a full disk, a read-only mount, a file
		# held open.
		wtable: list[tuple[BaseException, shcl.WriteStatus]] = [
			(FileNotFoundError(errno.ENOENT, "x"), shcl.WriteStatus.NotFound),
			(NotADirectoryError(errno.ENOTDIR, "x"), shcl.WriteStatus.NotFound),
			(PermissionError(errno.EACCES, "x"), shcl.WriteStatus.PermissionDenied),
			(PermissionError(errno.EPERM, "x"), shcl.WriteStatus.PermissionDenied),
			(IsADirectoryError(errno.EISDIR, "x"), shcl.WriteStatus.IsDirectory),
			(OSError(errno.ENOSPC, "x"), shcl.WriteStatus.DiskFull),
			(OSError(errno.EROFS, "x"), shcl.WriteStatus.ReadOnly),
			(OSError(errno.EIO, "x"), shcl.WriteStatus.Other),
			(FileExistsError(errno.EEXIST, "x"), shcl.WriteStatus.Other),
			(ValueError("embedded null byte"), shcl.WriteStatus.Other),
		]
		if hasattr(errno, "EDQUOT"):
			wtable.append((OSError(errno.EDQUOT, "x"), shcl.WriteStatus.DiskFull))
		for code, wname in (
			(2, "NotFound"), (3, "NotFound"), (15, "NotFound"), (53, "NotFound"), (67, "NotFound"), (267, "NotFound"),
			(5, "PermissionDenied"), (32, "PermissionDenied"), (33, "PermissionDenied"), (1224, "PermissionDenied"),
			(39, "DiskFull"), (112, "DiskFull"), (1295, "DiskFull"), (19, "ReadOnly"), (1117, "Other"),
		):
			# What a windows OSError holds; built by hand, it reads the same here.
			we = OSError(errno.EIO, "x")
			we.winerror = code  # type: ignore[attr-defined]
			wtable.append((we, shcl.WriteStatus[wname]))
		for exc, want in wtable:
			got = shcl._write_status_of(exc)
			if got is not want:
				raise SystemExit(f"{exc!r} {getattr(exc, 'winerror', None)}: {got}, want {want}")
		test_id("ddqg2", "document_constructor_is_empty")
		# Document() is an empty document, as Document.new() is and as the
		# other three's plain constructors are. It raised TypeError over the
		# parser's own arguments.
		edoc = shcl.Document()
		if edoc.to_canonical() != shcl.Document.new().to_canonical() or edoc.diagnostics() or edoc.lost_count() != 0:
			raise SystemExit(f"Document(): {edoc.to_canonical()!r} {edoc.diagnostics()}")
		if edoc.set_int("a.b", 1) is not shcl.SetStatus.Ok or edoc.to_canonical() != with_stamp("a:\n\tb: 1\n"):
			raise SystemExit(f"Document() then a setter: {edoc.to_canonical()!r}")
		if edoc.strictness() is not shcl.Strictness.Standard:
			raise SystemExit(f"Document() strictness {edoc.strictness()}")
		test_id("dbxks", "an_int_is_not_a_path")
		# A path is a str or a PathLike, never a descriptor: read_file(0) used
		# to read stdin and close it.
		bad_path: Any = 0
		for call in (
			lambda: shcl.read_file(bad_path),
			lambda: shcl.Document.load_file(bad_path),
			lambda: shcl.write_file_atomic(bad_path, "a: 1\n"),
		):
			try:
				call()
				raise SystemExit("an int was taken as a path")
			except TypeError:
				pass
		os.fstat(0)  # raises if the read closed stdin
		test_id("dbee1", "lost_and_save_gate")
		# Content-malformed lines are retained as trivia (lost_count 0, the
		# line survives a save); position-dependent drops count as lost and
		# make save_file refuse until the caller opts into save_file_lossy.
		# Same fixture in every runner.
		kept = shcl.Document.parse("a: 1\nsquare-miles 300\nb: 2\n")
		if kept.lost_count() != 0:
			raise SystemExit(f"kept lost_count got {kept.lost_count()}")
		if "square-miles 300\n" not in kept.to_canonical():
			raise SystemExit("retained line missing from canonical output")
		# An indent matching no level is kept as written when it holds a
		# space, which no level the emitter writes can equal, and lost when it
		# is tabs.
		spaced = shcl.Document.parse("a:\n\tb: 1\n  c: 2\n\td: 3\n")
		if spaced.lost_count() != 0:
			raise SystemExit(f"spaced lost_count got {spaced.lost_count()}")
		if spaced.to_canonical() != with_stamp("a:\n\tb: 1\n  c: 2\n\td: 3\n"):
			raise SystemExit(f"spaced line not kept as written: {spaced.to_canonical()!r}")
		lostdoc = shcl.Document.parse("a:\n\t\tb: 1\n\tc: 2\n")
		if lostdoc.lost_count() != 1:
			raise SystemExit(f"lost lost_count got {lostdoc.lost_count()}")
		# A parse never read the file an earlier fixture left there.
		if os.path.exists(fpath):
			os.remove(fpath)
		kept.save_file(fpath)
		kback, _ = shcl.Document.load_file(fpath)
		if "square-miles 300\n" not in kback.to_canonical():
			raise SystemExit("retained line lost through save round-trip")
		try:
			lostdoc.save_file(fpath)
			raise SystemExit("save_file did not refuse a lossy save")
		except shcl.SaveRefused:
			pass
		# lostdoc never read what kept wrote there.
		os.remove(fpath)
		lostdoc.save_file_lossy(fpath)
		# A refusal and a failed write are separate classes, not two spellings of
		# one message, and the gate answers before any i/o - so an unwritable path
		# still reports the refusal. Same fixture in every runner.
		bad = os.path.join(td, "nope", "t.shcl")
		try:
			kept.save_file(bad)
			raise SystemExit("save_file to an unwritable path reported success")
		except shcl.SaveRefused:
			raise SystemExit("a failed write reported as a refusal") from None
		except shcl.SaveFailed:
			pass
		try:
			lostdoc.save_file(bad)
			raise SystemExit("save_file did not refuse an unwritable path")
		except shcl.SaveRefused as e:
			if e.lost != 1:
				raise SystemExit(f"SaveRefused lost got {e.lost}") from None
		# A save that keeps lines writes the dropped line back as it was, so it
		# refuses only when it falls back to canonical. Here removing the line
		# above it would make it a child of `a`.
		keep = shcl.Document.parse_keep_lines("a:\n\t\tb: 1\n\tc: 2\n", shcl.Strictness.Standard)
		if not keep.set_int("a.b", 5):
			raise SystemExit("keep set_int a.b failed")
		os.remove(fpath)
		if keep.save_file_keep_lines(fpath) is not True:
			raise SystemExit("save_file_keep_lines did not keep the dropped line")
		with open(fpath, encoding="utf-8", newline="") as fh:
			if fh.read() != with_stamp("a:\n\t\tb: 5\n\tc: 2\n"):
				raise SystemExit("save_file_keep_lines wrote the wrong text")
		if keep.remove("a.b") != 1:
			raise SystemExit("keep remove a.b failed")
		try:
			keep.save_file_keep_lines(fpath)
			raise SystemExit("save_file_keep_lines did not refuse a canonical fallback")
		except shcl.SaveRefused as e:
			if e.lost != 1:
				raise SystemExit(f"SaveRefused lost got {e.lost}") from None
	test_id("daqsr", "strict_failure_carries_document")
	# A failed strict load hands back the document and names the first
	# failures in the message - the diagnostics are the point.
	try:
		shcl.Document.parse_with("ok: 1\n: nope\n", shcl.Strictness.Strict)
		raise SystemExit("strict load unexpectedly passed")
	except shcl.LoadError as le:
		if le.document is None or le.document.read_int("ok").value != 1:
			raise SystemExit("LoadError does not include a usable document") from None
		if "; line " not in str(le):
			raise SystemExit("LoadError message lacks diagnostics: " + str(le)) from None
	test_id("daqsj", "raw_is_source_text")
	# raw: the verbatim value span from the source line, quotes and all - not
	# the canonical form, which rewrites `[a,  "b c"]` to `[a, "b c"]`. Same
	# fixture in every runner whose read result exposes raw (the C read
	# structs deliberately do not).
	rdoc = shcl.Document.parse('regex: "^\\d{2,3}$"\nlist: [a,  "b c"]\n')
	if rdoc.read_string("regex").raw != '"^\\d{2,3}$"':
		raise SystemExit(f"raw fixture mismatch: {rdoc.read_string('regex').raw!r}")
	if rdoc.read_string_array("list").raw != '[a,  "b c"]':
		raise SystemExit(f"raw fixture mismatch: {rdoc.read_string_array('list').raw!r}")
	# A written value has no source spelling; raw falls back to display. The
	# selector's escaped spelling must reach the existing instance.
	rdoc2 = shcl.Document.parse("who: 'q\"uote'\n")
	if not rdoc2.set_int('who("q◉DQUOTE◉uote").n', 5):
		raise SystemExit("escaped selector write failed")
	if rdoc2.count("who") != 1:
		raise SystemExit("escaped selector created a second instance")
	rr = rdoc2.read_int('who(\'q"uote\').n')
	if (rr.value, rr.status) != (5, shcl.Status.Good):
		raise SystemExit("escaped selector read failed")
	if rr.raw != "5":
		raise SystemExit(f"written raw mismatch: {rr.raw!r}")
	test_id("dbeg4", "convenience_tier_falls_back_only_on_good")
	# The get-tier value survives only on Good; Empty/BadType/NotFound all fall
	# back to the call-site default, so a real zero can't be faked. `_or` is the
	# cross-binding spelling for it, so a routine ported between two bindings
	# cannot keep the call name while changing which tier it uses. Same
	# fixture in every runner.
	cdoc = shcl.Document.parse("a: 42\nb: not-a-number\ne:\narr: [1, 2, 3]\nblk:\n\t```html\n\thi\n\t```\n")
	if cdoc.get_int_or("a", 9) != 42:
		raise SystemExit(f"get_int_or Good got {cdoc.get_int_or('a', 9)}")
	for p in ("b", "e", "missing"):
		if cdoc.get_int_or(p, 9) != 9:
			raise SystemExit(f"get_int_or({p!r}) did not fall back")
	if cdoc.get_int_array_or("arr", [7]) != [1, 2, 3]:
		raise SystemExit(f"get_int_array_or Good got {cdoc.get_int_array_or('arr', [7])}")
	if cdoc.get_int_array_or("missing", [7]) != [7]:
		raise SystemExit("get_int_array_or missing did not fall back")
	if cdoc.get_string_or("missing", "fb") != "fb":
		raise SystemExit("get_string_or missing did not fall back")
	# The must-exist form raises a class a caller can catch by its public name.
	try:
		cdoc.get_int("missing")
		raise SystemExit("get_int on a missing field did not raise")
	except shcl.StatusError as e:
		if e.status != shcl.Status.NotFound:
			raise SystemExit(f"get_int missing raised {e.status}") from None
	# The raw block's info-string was the one typed read with no convenience
	# tier, so it alone forced a caller down to the status tier.
	if cdoc.get_raw_info("blk") != "html":
		raise SystemExit("get_raw_info did not read the info-string")
	if cdoc.get_raw_info_or("blk", "fb") != "html":
		raise SystemExit("get_raw_info_or Good did not read through")
	if cdoc.get_raw_info_or("missing", "fb") != "fb":
		raise SystemExit("get_raw_info_or missing did not fall back")
	# ok() and the convenience tier deliberately disagree on an explicitly
	# emptied field: one asks whether the author spoke for it, the other whether
	# there is a usable value.
	if not cdoc.read_int("e").ok():
		raise SystemExit("an emptied field is not ok()")
	if cdoc.read_int("missing").ok():
		raise SystemExit("a missing field is ok()")
	test_id("dbxkt", "set_raw_keeps_a_shared_indent_and_trims_the_info")
	# The body's shared indent survives a reload (the closing fence's indent
	# is what comes off), the info-string is stored as a fence line reads it
	# back, and an info with a line break or a `#` has no spelling and fails
	# the write. Same fixture in every runner.
	rawdoc = shcl.Document.new()
	if not rawdoc.set_raw("q", "  a\n  b", " sql "):
		raise SystemExit("set_raw failed")
	rawback = shcl.Document.parse(rawdoc.to_canonical())
	if rawback.get_raw("q") != "  a\n  b":
		raise SystemExit(f"set_raw indent got {rawback.get_raw('q')!r}")
	if rawback.read_raw_info("q").value != "sql":
		raise SystemExit("set_raw info not trimmed")
	if rawdoc.set_raw("q", "x", "a\nb"):
		raise SystemExit("set_raw accepted an info with a line break")
	# A trailing CR is a blank and comes off, as the load takes it; one
	# mid-info is content.
	if not rawdoc.set_raw("q", "x", "ab\r"):
		raise SystemExit("set_raw refused an info ending in CR")
	if shcl.Document.parse(rawdoc.to_canonical()).read_raw_info("q").value != "ab":
		raise SystemExit("set_raw trailing CR info not trimmed")
	if not rawdoc.set_raw("q", "x", "a\rb"):
		raise SystemExit("set_raw refused an info with a mid-string CR")
	rawback = shcl.Document.parse(rawdoc.to_canonical())
	if rawback.read_raw_info("q").value != "a\rb":
		raise SystemExit(f"set_raw mid-string CR info got {rawback.read_raw_info('q').value!r}")
	if rawdoc.set_raw("q", "x", "a # b"):
		raise SystemExit("set_raw accepted an info with a #")
	# An info string has no quoting of its own: quotes are characters in it,
	# so they hide nothing, and a `#` glued to the label opens a comment too.
	if rawdoc.set_raw("q", "x", '"a # b"'):
		raise SystemExit("set_raw accepted a quoted #")
	if rawdoc.set_raw("q", "x", "c#"):
		raise SystemExit("set_raw accepted a # glued to the label")
	# A body line ending in CR has no fence spelling: the load takes the whole
	# trailing CR run off every line, so it is refused rather than lost. A CR
	# mid-line is content and still round-trips.
	if rawdoc.set_raw("q", "a\r\nb", "") or rawdoc.set_raw("q", "\r", ""):
		raise SystemExit("set_raw accepted a body with a line-ending CR")
	if not rawdoc.set_raw("q", "a\rb", ""):
		raise SystemExit("set_raw refused a body with a mid-line CR")
	rawback = shcl.Document.parse(rawdoc.to_canonical())
	if rawback.get_raw("q") != "a\rb":
		raise SystemExit(f"set_raw mid-line CR got {rawback.get_raw('q')!r}")
	test_id("dbxkv", "typed_setters_take_exactly_their_type")
	# Typed setters take exactly their type and raise a TypeError naming the
	# setter for anything else, rather than writing text the reader of that
	# type would call bad-type (set_int of 3.5 wrote `3.5`). bool is an int
	# in Python, so the int and float gates carve it out; an int is a float.
	tdoc = shcl.Document.parse("a: 1\n")
	for setter, args in (
		("set_int", ("a", 3.5)),
		("set_int", ("a", True)),
		("set_int", ("a", "3")),
		("set_float", ("a", True)),
		("set_float", ("a", "1.5")),
		("set_bool", ("a", 1)),
		("set_string", ("a", 5)),
		("set_datetime", ("a", "2026-01-01")),
		("set_int_array", ("a", [1, 2.5])),
		("set_float_array", ("a", [1.5, False])),
		("set_bool_array", ("a", [True, 0])),
		("set_string_array", ("a", ["x", None])),
		("set_datetime_array", ("a", ["2026-01-01"])),
		("set_int_default", ("a", 1.0)),
		("set_float_default", ("a", "1")),
		("set_bool_default", ("a", "true")),
		("set_string_default", ("a", 1)),
		("set_datetime_default", ("a", 1)),
		("set_int_array_default", ("a", [True])),
		("set_float_array_default", ("a", ["1"])),
		("set_bool_array_default", ("a", [1])),
		("set_string_array_default", ("a", [1])),
		("set_datetime_array_default", ("a", [1])),
	):
		try:
			getattr(tdoc, setter)(*args)
			raise SystemExit(f"{setter} accepted {args[1]!r}")
		except TypeError as e:
			if not str(e).startswith(setter + ":"):
				raise SystemExit(f"{setter} TypeError does not name it: {e}") from None
	if tdoc.to_canonical() != with_stamp("a: 1\n"):
		raise SystemExit("a refused setter changed the document")
	if not tdoc.set_float("f", 3) or tdoc.read_float("f").value != 3.0:
		raise SystemExit("set_float refused an int")
	if not tdoc.set_float_array_default("g", [1, 2.5]) or tdoc.read_float_array("g").value != [1.0, 2.5]:
		raise SystemExit("set_float_array_default refused an int element")
	test_id("dbz57", "set_float_writes_an_int_as_its_f64")
	# Python-only: an int is written as the float it converts to, the f64 a
	# caller of the other bindings would hold - not its exact digits. One past
	# the float range has no f64 but inf, which the reader refuses, so it
	# fails the write like any other infinity.
	if not tdoc.set_float("h", 9007199254740993) or tdoc.read_string("h").value != "9007199254740992":
		raise SystemExit(f"set_float of a wide int wrote {tdoc.read_string('h').value!r}")
	if tdoc.set_float_array("i", [10 ** 400, -(10 ** 400)]) or tdoc.exists("i"):
		raise SystemExit("set_float_array past the float range bound a value")

	test_id("dcb81", "setters_write_only_what_reads_back")
	setters_write_only_what_reads_back()
	test_id("dd16n", "edits_and_merges_match_a_reload")
	edits_and_merges_match_a_reload()
	test_id("ddhg0", "a_remove_keeps_a_settled_line_below_it")
	a_remove_keeps_a_settled_line_below_it()
	test_id("df351", "a_remove_that_moves_a_misplaced_line_adds_no_error")
	a_remove_that_moves_a_misplaced_line_adds_no_error()

	test_id("dcrns", "repr_names_the_fields")
	# Python-only: Diagnostic and Read used to print as object addresses, where
	# the other three print their fields. Printing a value is how Python gets
	# debugged, so the repr has to name them.
	rdoc = shcl.Document.parse("a: 1\nbad line\n")
	dtext = repr(rdoc.diagnostics()[0])
	if "E014" not in dtext or "line=2" not in dtext or "0x" in dtext:
		raise SystemExit(f"Diagnostic repr is not readable: {dtext}")
	rtext = repr(rdoc.read_int("a"))
	if "value=1" not in rtext or "Status.Good" not in rtext or "0x" in rtext:
		raise SystemExit(f"Read repr is not readable: {rtext}")

	test_id("dcvgk", "datetimes_compare_by_field")
	# Python-only, and the same class as the two above: two parses of one
	# datetime compared unequal, since nothing but identity said otherwise.
	# The other three compare field by field. Same-moment is a separate
	# question and belongs to the value code, so `12:00:00Z` and
	# `12:00:00+00:00` still differ here.
	ddoc = shcl.Document.parse("a: 2026-09-19T12:00:00Z\nb: 2026-09-19T12:00:00Z\n"
		"c: 2026-09-19T12:00:00+00:00\nd: 2026-09-19\n")
	da, db, dc, dd = (ddoc.get_datetime(p) for p in ("a", "b", "c", "d"))
	if da != db or hash(da) != hash(db) or len({da, db}) != 1:
		raise SystemExit("two parses of one datetime are not equal")
	if da in (dd, dc, "2026-09-19T12:00:00Z"):
		raise SystemExit("datetimes that differ compare equal")
	dtxt = repr(da)
	if "2026" not in dtxt or "zone=" not in dtxt or "0x" in dtxt:
		raise SystemExit(f"ShclDateTime repr is not readable: {dtxt}")

	test_id("dcb83", "a_line_break_in_a_path_writes_and_reads_back")
	# Both halves of a path can contain a line break and write it \n: a name
	# through the name escaper, a selector value through the value emitter. The
	# selector was refused while elements were stored in their source spelling
	# and the emitter had nothing to escape with. Same fixture in every runner.
	nldoc = shcl.Document.parse("z: 0\n")
	if not nldoc.set_int('x("p\nq").c', 1) or not nldoc.set_int('"a\nb".c', 1):
		raise SystemExit("a line break in a path was refused")
	nltext = nldoc.to_canonical()
	nlback = shcl.Document.parse(nltext)
	if nlback.error_count() != 0:
		raise SystemExit(f"the reload has {nlback.error_count()} error(s):\n{nltext}")
	if nlback.to_canonical() != nltext:
		raise SystemExit(f"a line break in a path is not a fixpoint:\n{nltext}")
	for nlpath in ('x("p◉NEWLINE◉q").c', '"a◉NEWLINE◉b".c', '"a\nb".c'):
		if nlback.read_int(nlpath).value != 1:
			raise SystemExit(f"read {nlpath!r} got {nlback.read_int(nlpath).value}")

	test_id("dc0aj", "hot_path_shortcuts_hold")
	# Three hot-path shortcuts this binding has because it is the slow one.
	# Each is asserted structurally, by what the code does rather than by a
	# clock: a wall-time threshold on a constant-factor win either flakes or
	# never fires. Their combined effect was parse-plus-emit 1.05 s -> 0.87 s on
	# a 1.7 MB document, output byte-identical.
	class _CountingList(list):
		iters = 0

		def __iter__(self):
			_CountingList.iters += 1
			return list.__iter__(self)

	pdoc = shcl.Document.parse("one: a\ntwo: [a, b]\n")
	for pnode in pdoc.arena:
		if pnode.value.kind in ("cell", "array"):
			pnode.value.els = _CountingList(pnode.value.els)
	for want_len, want_iters in ((1, 0), (2, 2)):
		_CountingList.iters = 0
		for pnode in pdoc.arena:
			if pnode.value.kind in ("cell", "array") and len(pnode.value.els) == want_len:
				pnode.value.display()
				shcl._merge_key(pnode.name, pnode.value)
		if _CountingList.iters != want_iters:
			raise SystemExit(
				f"display/merge-key walked a {want_len}-element cell {_CountingList.iters} time(s), want {want_iters}"
			)

	# The source-attach guard settles the common line by identity, so neither
	# key is built. Anything above zero means it went back to comparing a value
	# with itself the long way.
	key_calls = [0]
	real_value_key = shcl._value_key
	try:
		shcl._value_key = lambda v: (key_calls.__setitem__(0, key_calls[0] + 1), real_value_key(v))[1]
		shcl.Document.parse("".join(f"k{i}: v{i}\n" for i in range(200)))
	finally:
		shcl._value_key = real_value_key
	if key_calls[0]:
		raise SystemExit(f"the source-attach guard built {key_calls[0]} value key(s) on 200 plain lines")

	test_id("dcq4d", "value_fast_path_matches_the_byte_loop")
	# The value fast path has to answer exactly what the byte loop does, at any
	# offset public tokenize_value takes - including one mid-character, where
	# the loop strides past a comma that bytes.find would have split on. U+00E9
	# is two bytes, so offset 1 is its continuation byte and the comma is at 2.
	nbtok = shcl.Tokens()
	shcl.tokenize_value("é,", 1, shcl.Rules.Current, nbtok)
	nbspans = [(p.start, p.end) for p in nbtok.elements]
	if nbspans != [(1, 3)]:
		raise SystemExit(f"tokenize_value from a mid-character offset gave {nbspans}, want [(1, 3)]")
	# A comma splits only with a blank or the end after it, on the fast path
	# as in the loop. A `#` after the value sends the same text down the loop.
	for fv in ("a,b", "a, b", "a,", "a ,b", ",a", "a,,b", "a, ,b", " a , b", "x,\t,y", "rw,noatime, c"):
		ftok, ltok = shcl.Tokens(), shcl.Tokens()
		shcl.tokenize_value(fv, 0, shcl.Rules.Current, ftok)
		shcl.tokenize_value(fv + "#c", 0, shcl.Rules.Current, ltok)
		fspans = [(p.start, p.end) for p in ftok.elements]
		lspans = [(p.start, p.end) for p in ltok.elements]
		if fspans != lspans or ftok.value != ltok.value:
			raise SystemExit(f"{fv!r}: the fast path gave {fspans} {ftok.value}, the loop {lspans} {ltok.value}")

	test_id("dd6yk", "format_version_caps_at_32_bits")
	# Digits past 32 bits read as the largest 32-bit number, a newer format,
	# in every binding (20260926 item 9, 2026101514324705).
	if shcl.format_version("##    Format   4294967295\na: 1\n") != 4294967295:
		raise SystemExit("format_version: 4294967295 did not read as itself")
	# Read as this major until 2026101514324705, which made a file naming one
	# too big a beta file to `upgrade --from=2.0`.
	# Kept commented out, since old tests aren't deleted.
	# if shcl.format_version("##    Format   4294967296\na: 1\n") != shcl.FORMAT_MAJOR:
	# 	raise SystemExit("format_version: 4294967296 did not read as the current major")
	if shcl.format_version("##    Format   4294967296\na: 1\n") != 0xFFFFFFFF:
		raise SystemExit("format_version: 4294967296 did not read as the 32-bit cap")

	test_id("dfdqx", "format_names_read")
	# The format constants agree with each other, and every name in the format
	# table reads as its major after either stamp head. Rust's
	# format_names_read checks the same.
	fcurrent = f"{shcl.FORMAT_MAJOR}.{shcl.FORMAT_MINOR}"
	if shcl.STAMP_HEAD + fcurrent != shcl.STAMP_LINE:
		raise SystemExit(f"STAMP_LINE {shcl.STAMP_LINE!r}")
	if shcl.FORMAT_NAMES[-1] != (fcurrent, fcurrent):
		raise SystemExit(f"last format row {shcl.FORMAT_NAMES[-1]}")
	fseen: set[str] = set()
	for fname, fformat in shcl.FORMAT_NAMES:
		if fname in fseen:
			raise SystemExit(f"format name {fname} twice")
		if fname != fformat and fformat not in fseen:
			raise SystemExit(f"format name {fname} names {fformat} before its row")
		if fname.split("-")[0] != fformat.split("-")[0]:
			raise SystemExit(f"format name {fname}: {fformat} is another number")
		fseen.add(fname)
		fmajor = int(fname.split(".")[0])
		# Only the stamps shcl wrote read; a pin's or an older format's name is ignored (2026120908123388).
		for fhead in (shcl.STAMP_HEAD, shcl.FORMAT_LINE_HEAD):
			fnt = f"a: 1\n{fhead}{fname}\n"
			fnr = shcl.read_format_version(fnt)
			fnwant = (fmajor, shcl.Status.Good, 2, fname) if fname == fcurrent else (0, shcl.Status.NotFound, 0, None)
			if (fnr.value, fnr.status, fnr.line, fnr.raw) != fnwant:
				raise SystemExit(f"read_format_version {fnt!r}: {fnr}")

	test_id("dfgvf", "a_file_format_comes_from_its_stamp_and_mtime")
	# A text's format comes from its stamp, then its mtime, and the newest
	# format they leave. Rust's a_file_format_comes_from_its_stamp_and_mtime
	# has the same rows. The mtimes are Unix seconds at UTC.
	ffplain = "a: 1\n"
	ffbeta1 = "a: 1\n##    Format   3\n"
	for fftext, ffmtime, ffwant in (
		(ffplain, None, "3.0"),
		(ffplain, 1784505600, "1.0"),  # 2026-07-20
		(ffplain, 1785758400, "1.1"),  # 2026-08-03 12:00, the day before
		(ffplain, 1785715199, "1.0"),  # 2026-08-02 23:59:59
		(ffplain, 1788220800, "2.0"),  # 2026-09-01
		(ffplain, 1791590400, "3.0-a37"),  # 2026-10-10
		(ffplain, 1793750400, "3.0"),  # 2026-11-04
		(ffplain, 1782864000, "3.0"),  # 2026-07-01, before any format
		(ffplain, -1, "3.0"),
		(ffbeta1, None, "3.0"),
		(ffbeta1, 1790553600, "3.0-30d"),  # 2026-09-28
		(ffbeta1, 1792800000, "3.0-a65"),  # 2026-10-24
		(ffbeta1, 1792796400, "3.0-9ef"),  # 2026-10-23 23:00
		(ffbeta1, 1788220800, "3.0"),  # 2026-09-01, older than the stamp
		# A pin's or an older format's stamp is ignored, so the mtime decides (2026120908123388).
		("## SHCL format 3.0-231\n", 1784505600, "1.0"),
		("\ufeff## SHCL format 2.0\na: 1\n", 1794268800, "3.0"),
		("##    Format   1\n", 1794268800, "3.0"),  # 2026-11-10
		("##    Format   1\n", 1784505600, "1.0"),
		("## SHCL format 3.0-zzz\n", 1791158400, "3.0-a37"),  # 2026-10-05
		("## SHCL format 1.2\n", 1788220800, "2.0"),
		("##    Format   3x\n", 1788220800, "2.0"),
		("## SHCL format 3.1\n", 1788220800, None),
		("##    Format   4\n", None, None),
		("a: ~~~\n##    Format   3\n~~~\n", 1788220800, "2.0"),
	):
		if shcl.find_format(fftext, ffmtime) != ffwant:
			raise SystemExit(f"find_format {fftext!r} at {ffmtime}: {shcl.find_format(fftext, ffmtime)!r}, want {ffwant!r}")
	# Of FORMAT_NAMES, only this format's stamp settles it; any other is ignored and the mtime decides (2026120908123388).
	for ffname, ffformat in shcl.FORMAT_NAMES:
		if shcl.find_format(f"a: 1\n{shcl.STAMP_HEAD}{ffname}\n", 1784505600) != (ffformat if ffname == "3.0" else "1.0"):
			raise SystemExit(f"find_format: stamp {ffname}")
	# Day by day, a text without a stamp goes through every format in order.
	ffown: list[str | None] = [n for n, f in shcl.FORMAT_NAMES if n == f]
	ffseen: list[str | None] = []
	for ffday in range(20648, 20770):
		ffgot = shcl.find_format(ffplain, ffday * 86400 + 43200)
		if not ffseen or ffseen[-1] != ffgot:
			ffseen.append(ffgot)
	if ffseen != ffown:
		raise SystemExit(f"find_format by day: {ffseen}, want {ffown}")

	test_id("dfgwe", "a_file_format_comes_from_its_tells")
	# Of the formats a text's stamp and mtime leave, the one whose rules
	# refuse the fewest of its tells is its format, and a tie goes to the
	# newest. Rust's a_file_format_comes_from_its_tells has the same rows. The
	# mtimes are Unix seconds at UTC.
	ftsep1 = 1788220800  # 2026-09-01, 1.0 to 2.0
	ftsep28 = 1790553600  # 2026-09-28, to 3.0-30d
	ftoct10 = 1791590400  # 2026-10-10, to 3.0-a37
	ftoct20 = 1792454400  # 2026-10-20, to 3.0-9ef
	ftnov10 = 1794268800  # 2026-11-10, every format
	ftf3 = "a: 1\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n"
	ftf3b1 = "a: 1\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n"
	ftf2 = "a: 1\n#    Home     https://example.com/shcl\n#    Syntax   https://example.com/shcl/blob/main/project/spec.md\n"
	for fttext, ftmtime, ftwant in (
		("a: [1, 2]\n", ftoct10, "2.0"),
		("a: [1, 2]\n", ftnov10, "3.0"),
		("a: 1, 2\n", ftnov10, "3.0-a37"),
		("a: 1, 2\n", None, "3.0-a37"),
		("a: x,\n", None, "3.0-a37"),
		("a:\n\t* x\n\t* y\n", ftnov10, "3.0-a37"),
		("s[\"p\"].h: 1\n", None, "3.0-a37"),
		("1a: x\n", None, "3.0-a37"),
		("h: x\r y\n", None, "3.0-a37"),
		("a: it's ok\n", ftoct20, "3.0-a37"),
		("a: it's ok\n", ftnov10, "3.0"),
		("a: \"it's\" ok\n", ftoct20, "3.0-9ef"),
		# Content newer than the mtime: every format left refuses it alike.
		("a:\n\t- x\n", ftoct10, "3.0-a37"),
		("s(p).h: 1\n", ftsep1, "2.0"),
		("a: [1, 2]\nb:\n\t- x\n", ftoct10, "2.0"),
		("a: 1, 2\nb: [3]\n", None, "2.0"),
		("a: 1, 2\nb:\n\t- x\n\t- y\n", None, "3.0"),
		# The footers.
		(ftf3, None, "3.0-1f8"),
		(ftf3, ftnov10, "3.0-1f8"),
		(ftf3b1, ftnov10, "3.0"),
		(ftf3b1, ftsep28, "3.0-30d"),
		(ftf2, ftnov10, "2.0"),
		(ftf2, 1784505600, "1.0"),  # 2026-07-20
		# Not tells: read clean both ways, refused by every format, or in a
		# raw body.
		("a: 'C:\\temp'\nb: \"x\\ty\"\nc: `q`\nd: 1,2\ne: 0o17\n", None, "3.0"),
		("a: 'C:\\temp'\n", ftsep1, "2.0"),
		("b b: 1\ns[#0].h: 1\n- x\n", None, "3.0"),
		("c: [1, 2]\n\tx: 1\n", None, "3.0"),
		("a: ~~~\nb: 1, 2\n~~~\n", None, "3.0"),
		# A whole stamp settles it.
		("a: 1, 2\n## SHCL format 3.0\n", None, "3.0"),
		("\ufeffa: 1, 2\n", ftnov10, "3.0-a37"),
	):
		if shcl.find_format(fttext, ftmtime) != ftwant:
			raise SystemExit(f"find_format {fttext!r} at {ftmtime}: {shcl.find_format(fttext, ftmtime)!r}, want {ftwant!r}")

	test_id("dfje6", "a_value_the_format_3_syntax_refuses_is_a_tell")
	# A bare value the format 3 value syntax refuses with E025, or one a
	# backtick opens and doesn't close, read clean as text in every format to
	# 3.0-a37, so it tells those apart from 3.0-9ef on. Rust's
	# a_value_the_format_3_syntax_refuses_is_a_tell has the same rows. The
	# mtimes are Unix seconds at UTC.
	vtsep1 = 1788220800  # 2026-09-01, 1.0 to 2.0
	vtoct20 = 1792454400  # 2026-10-20, to 3.0-9ef
	vtnov10 = 1794268800  # 2026-11-10, every format
	for vttext, vtmtime, vtwant in (
		('a: x"y\n', vtnov10, "3.0-a37"),
		('a: x"y\n', None, "3.0-a37"),
		('a: x"y\n', vtsep1, "2.0"),
		("a: O' Brien\n", vtnov10, "3.0-a37"),
		("a: x\ty\n", vtnov10, "3.0-a37"),
		("a: x]y\n", vtnov10, "3.0-a37"),
		("a: b c: d\n", vtnov10, "3.0-a37"),
		("a: x`y\n", vtnov10, "3.0-a37"),
		("a: `q\n", vtnov10, "3.0-a37"),
		('s:\n\ta: x"y # c\n', vtnov10, "3.0-a37"),
		('a: z, x"y\n', vtnov10, "3.0-a37"),
		('a: x"y\nb: it\'s\n', vtoct20, "3.0-a37"),
		# One tell each way ties, and the tie goes to the newest.
		('a: x"y\nb:\n\t- z\n', vtnov10, "3.0"),
		# Not tells.
		('a: "q\n', vtnov10, "3.0"),
		("a: 'q\n", vtnov10, "3.0"),
		('a: "x" y\n', vtnov10, "3.0"),
		('a: [x"y, z]\n', vtnov10, "3.0"),
		('s: p\ns(p).h: x"y\n', vtnov10, "3.0"),
		('a:\n\t- x"y\n', vtnov10, "3.0"),
		('x"y: 1\n', vtnov10, "3.0"),
	):
		if shcl.find_format(vttext, vtmtime) != vtwant:
			raise SystemExit(f"find_format {vttext!r} at {vtmtime}: {shcl.find_format(vttext, vtmtime)!r}, want {vtwant!r}")

	test_id("dfjsb", "a_value_of_2_quoted_runs_is_a_tell")
	# A value a quote opens and the same quote ends, with text between 2
	# quoted runs, such as `"x" "y"`, read whole in 1.0 to 2.0, and 3.0-1f8 on
	# refuse it (E017), so it tells them apart. Rust's
	# a_value_of_2_quoted_runs_is_a_tell has the same rows. The mtimes are
	# Unix seconds at UTC.
	qrsep1 = 1788220800  # 2026-09-01, 1.0 to 2.0
	qroct20 = 1792454400  # 2026-10-20, to 3.0-9ef
	qrnov10 = 1794268800  # 2026-11-10, every format
	for qrtext, qrmtime, qrwant in (
		('a: "x" "y"\n', qrnov10, "2.0"),
		('a: "x" "y"\n', None, "2.0"),
		('a: "x" "y"\n', qroct20, "2.0"),
		('a: "x" "y"\n', qrsep1, "2.0"),
		("a: 'x' 'y'\n", qrnov10, "2.0"),
		('a: "x""y"\n', qrnov10, "2.0"),
		('a: "x" "y" "z"\n', qrnov10, "2.0"),
		('a: "x" "y #c"\n', qrnov10, "2.0"),
		('a: "x, y" "z"\n', qrnov10, "2.0"),
		('a: "x\\" "y"\n', qrnov10, "2.0"),
		('a: z, "x" "y"\n', qrnov10, "2.0"),
		('s:\n\ta: "x" "y"  # c\n', qrnov10, "2.0"),
		('a:\n\t* "x" "y"\n', qrnov10, "2.0"),
		('a: "x" "y"\nb: x"y\n', qrnov10, "2.0"),
		# An apostrophe the pins read as the close, which 2.x read escaped.
		("a: 't\\'wo'\n", qrnov10, "2.0"),
		# One tell each way ties, and the tie goes to the newest.
		('a: "x" "y"\nb:\n\t- z\n', qrnov10, "3.0"),
		# Not tells.
		('a: "x" y\n', qrnov10, "3.0"),
		('a: "x"y\n', qrnov10, "3.0"),
		("a: \"x\" 'y'\n", qrnov10, "3.0"),
		('a: "x" "y\n', qrnov10, "3.0"),
		('a: "x" "y\\"\n', qrnov10, "3.0"),
		('a: "x" "y", "q\n', qrnov10, "3.0"),
		('a:\n\t- "x" "y"\n', qrnov10, "3.0"),
		('"x" "y": 1\n', qrnov10, "3.0"),
		# The pins read these, so they're the format 3 value syntax's own
		# tells, a backtick and a `*` item.
		('a: `x` "y"\n', qrnov10, "3.0-a37"),
		('a:\n\t* "t\\"wo"\n', qrnov10, "3.0-a37"),
	):
		if shcl.find_format(qrtext, qrmtime) != qrwant:
			raise SystemExit(f"find_format {qrtext!r} at {qrmtime}: {shcl.find_format(qrtext, qrmtime)!r}, want {qrwant!r}")

	test_id("dfjt7", "a_quoted_value_with_a_backslash_pair_is_a_tell")
	# A quoted value with a backslash pair that 1.0 to 3.0-a37 read as an
	# escape, such as `"t\"wo"`, read clean there, and 3.0-9ef on refuse it
	# (E017), so it tells them apart. Rust's
	# a_quoted_value_with_a_backslash_pair_is_a_tell has the same rows. The
	# mtimes are Unix seconds at UTC.
	bqsep1 = 1788220800  # 2026-09-01, 1.0 to 2.0
	bqoct20 = 1792454400  # 2026-10-20, to 3.0-9ef
	bqnov10 = 1794268800  # 2026-11-10, every format
	for bqtext, bqmtime, bqwant in (
		('a: "t\\"wo"\n', bqnov10, "3.0-a37"),
		('a: "t\\"wo"\n', None, "3.0-a37"),
		('a: "t\\"wo"\n', bqoct20, "3.0-a37"),
		('a: "t\\"wo"\n', bqsep1, "2.0"),
		('a: "a\\" b"\n', bqnov10, "3.0-a37"),
		('a: "\\"\\""\n', bqnov10, "3.0-a37"),
		('s:\n\ta: "t\\"wo"  # c\n', bqnov10, "3.0-a37"),
		('a:\n\t* "t\\"wo"\n', bqnov10, "3.0-a37"),
		# 2 tells against 3.0-9ef on and one against 3.0-1f8 on.
		('a: "t\\"wo"\nb: "x" "y"\n', bqnov10, "2.0"),
		# One tell each way ties, and the tie goes to the newest.
		('a: "t\\"wo"\nb:\n\t- z\n', bqnov10, "3.0"),
		# Not tells.
		('a: "t\\\\"\n', bqnov10, "3.0"),
		('a: "t\\"wo\n', bqnov10, "3.0"),
		('a: "t\\"wo" x\n', bqnov10, "3.0"),
		("a: 't\\'wo\n", bqnov10, "3.0"),
	):
		if shcl.find_format(bqtext, bqmtime) != bqwant:
			raise SystemExit(f"find_format {bqtext!r} at {bqmtime}: {shcl.find_format(bqtext, bqmtime)!r}, want {bqwant!r}")

	test_id("dfj92", "a_file_format_reads_through_a_stamp_mtime_and_body_that_disagree")
	# Every pairing of a stamp, an mtime and a body whose tells disagree reads
	# as the design doc's 4 steps give it, from tables written here rather
	# than the library's. Then the files a writer could really leave, with the
	# format that wrote each. Rust's
	# a_file_format_reads_through_a_stamp_mtime_and_body_that_disagree has the
	# same rows. The mtimes are Unix seconds at UTC.
	fxformats = (
		"1.0", "1.1", "2.0", "3.0-1f8", "3.0-30d", "3.0-b10", "3.0-f8e", "3.0-a37", "3.0-9ef",
		"3.0-a65", "3.0",
	)
	fxf2 = "#    Syntax   https://example.com/shcl/blob/main/project/spec.md\n"
	fxf1f8 = "##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n"
	fxfb1 = "##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n"
	# The stamp line, and the formats it leaves, oldest first. Empty for a
	# newer format's, which reads as none. A stamp shcl never wrote, as a pin's or an older format's, is ignored, so it leaves them all (2026120908123388).
	fxstamps = (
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
	)
	# The mtime, and the newest format it leaves. One that would leave none
	# is ignored, so it leaves them all.
	fxmtimes = (
		(None, 10),
		(-1, 10),
		(1783987199, 10),  # 2026-07-13 23:59:59, before any format
		(1783987200, 0),  # 2026-07-14, the day before 1.0
		(1785715199, 0),
		(1785715200, 1),  # 2026-08-03
		(1787615999, 1),
		(1787616000, 2),  # 2026-08-25
		(1790121599, 2),
		(1790121600, 3),  # 2026-09-23
		(1790207999, 3),
		(1790208000, 4),  # 2026-09-24
		(1790726400, 5),  # 2026-09-30
		(1790899200, 6),  # 2026-10-02
		(1790985600, 7),  # 2026-10-03
		(1791849599, 7),
		(1791849600, 8),  # 2026-10-13
		(1792799999, 8),
		(1792800000, 9),  # 2026-10-24
		(1793750399, 9),
		(1793750400, 10),  # 2026-11-04
		(4102444800, 10),  # 2100-01-01
	)
	# The body, and how many of its lines each format refuses or reads as
	# binding nothing, plus a footer its init didn't write.
	fxbodies = (
		("a: 1\n", "00000000000"),
		("a: 1, 2\n", "00000000111"),
		("a:\n\t* x\n", "00000000111"),
		("a: [1, 2]\n", "00011111000"),
		("a:\n\t- x\n", "11111111000"),
		("a: it's ok\n", "00000000100"),
		("a: 1\n" + fxf2, "10011111111"),
		("a: 1\n" + fxf1f8, "11101111111"),
		("a: 1\n" + fxfb1, "11110000000"),
		# A tie goes to the newest, and one line more decides it.
		("a: 1, 2\nb:\n\t- x\n", "11111111111"),
		("a: 1, 2\nb: 3, 4\nc:\n\t- x\n", "11111111222"),
		("a:\n\t- x\nb:\n\t- y\nc: 1, 2\n", "22222222111"),
		("a: [1, 2]\nb: it's\n", "00011111100"),
		("a: 1, 2\n" + fxfb1, "11110000111"),
	)
	for fxstamp, fxleaves in fxstamps:
		for fxmtime, fxnewest in fxmtimes:
			for fxbody, fxcounts in fxbodies:
				fxtext = fxbody + fxstamp
				fxwant = None
				if fxleaves:
					fxby_stamp = [k for k in range(len(fxformats)) if fxleaves[k] == "1"]
					fxleft = [k for k in fxby_stamp if k <= fxnewest] or fxby_stamp
					fxbest = fxleft[0]
					for fxf in fxleft[1:]:
						if fxcounts[fxf] <= fxcounts[fxbest]:
							fxbest = fxf
					fxwant = fxformats[fxbest]
				fxgot = shcl.find_format(fxtext, fxmtime)
				if fxgot != fxwant:
					raise SystemExit(f"find_format {fxtext!r} at {fxmtime}: {fxgot!r}, want {fxwant!r}")
	# What a writer could leave: the text, the mtime, the format that wrote
	# it, and the format it reads as.
	fxoct10 = 1791590400  # 2026-10-10
	fxoct20 = 1792454400  # 2026-10-20
	fxnov20 = 1795132800  # 2026-11-20
	fxy2020 = 1577836800  # before any format
	for fxtext, fxmtime, fxwrote, fxreads in (
		# Read right, by one line or one second.
		("a: x\nb: 1, 2\nc: y\n", fxnov20, "3.0-a37", "3.0-a37"),
		("a: 1\n", 1791849599, "3.0-a37", "3.0-a37"),
		("a: 1\n", 1791849600, "3.0-9ef", "3.0-9ef"),
		("a: 1\n##    Format   3\n" + fxfb1, 1790726399, "3.0-30d", "3.0-30d"),
		("a: 1\n##    Format   3\n" + fxf1f8, fxnov20, "3.0-1f8", "3.0-1f8"),
		("a: [1, 2]\n" + fxf2, fxnov20, "2.0", "2.0"),
		# Read as another format, since nothing in the file tells them apart.
		("a: 'C:\\temp'\n", None, "2.0", "3.0"),
		("a: [1, 2]\n", fxnov20, "3.0-a37", "3.0"),
		("a: 1, 2\n", fxy2020, "2.0", "3.0-a37"),
		("a: 1\n##    Format   3\n" + fxfb1, 1788220800, "3.0-b10", "3.0"),
		# A hand-typed 2.0 stamp is ignored (2026120908123388).
		("a:\n\t- x\n## SHCL format 2.0\n", None, "3.0", "3.0"),
		("a: it's ok\n", fxoct20, "3.0", "3.0-a37"),
		("a: 1, 2\n", fxoct10, "2.0", "3.0-a37"),
	):
		fxgot = shcl.find_format(fxtext, fxmtime)
		if fxgot != fxreads:
			raise SystemExit(f"find_format {fxtext!r} at {fxmtime}, written in {fxwrote}: {fxgot!r}, want {fxreads!r}")

	test_id("ddqha", "stamp_reads_say_why")
	# The Format and Schema lines read with a status, so an unstamped file and
	# a damaged stamp read apart, and the load's H006 and H007 hints say the
	# same as the Format read on every row. Rust's stamp_reads_say_why has the
	# same rows.
	G, E, NF, BT = shcl.Status.Good, shcl.Status.Empty, shcl.Status.NotFound, shcl.Status.BadType
	for ftext, fvalue, fstatus, fline, fhint in (
		("a: 1\n", 0, NF, 0, ""),
		("a: 1\n##    Format   3\n", 3, G, 2, ""),
		("##    Format   4\na: 1\n", 4, G, 1, "H006"),
		# A stamp shcl never wrote is ignored, and H007 is no longer given (2026120908123388).
		("a: 1\n##    Format   2\n", 0, NF, 0, ""),
		("a: 1\n##    Format   3x\n", 0, BT, 2, ""),
		("a: 1\n##    Format\n", 0, E, 2, ""),
		("a: 1\n##    Format   \n", 0, E, 2, ""),
		("##    Format   x\n##    Format   2\n", 0, BT, 1, ""),
		("note: ~~~\n##    Format   4\n~~~\n", 0, NF, 0, ""),
		("a: 1\n##    Format  3\n", 0, NF, 0, ""),
		("\ufeff##    Format   5\n", 5, G, 1, "H006"),
		# Was this major and no hint until 2026101514324705.
		# ("##    Format   4294967296\n", shcl.FORMAT_MAJOR, G, 1, ""),
		("##    Format   4294967296\n", 0xFFFFFFFF, G, 1, "H006"),
		("a:\n\t##    Format   1\n\tb: 1\n", 0, NF, 0, ""),
		# A refused line led by a fence character takes its block, as it does
		# in the parser (2026101514324701).
		("~x: ```\n\tb\n\t```\n##    Format   4\n", 4, G, 4, "H006"),
		("`y: ```\n##    Format   4\n```\n", 0, NF, 0, ""),
		# The highest of several decides, wherever it is (2026110312163203).
		("##    Format   3\np: x\n##    Format   4\n", 4, G, 3, "H006"),
		("##    Format   5\n##    Format   4\n", 5, G, 1, "H006"),
		("##    Format   2\n##    Format   4\n##    Format   3\n", 4, G, 2, "H006"),
		# The format's MAJOR.MINOR form, the stamp a save writes, and a pin's
		# name read as their major (2026111702033119).
		("a: 1\n##    Format   3.0\n", 3, G, 2, ""),
		("a: 1\n## SHCL format 3.0\n", 3, G, 2, ""),
		("## SHCL format 3.0-a37\na: 1\n", 0, NF, 0, ""),
		("## SHCL format 4.2\n", 4, G, 1, "H006"),
		("a:\n\t## SHCL format 2.0\n\tb: 1\n", 0, NF, 0, ""),
		("## SHCL format 1.1\n## SHCL format 3.0\n", 3, G, 2, ""),
		("## SHCL format 4294967296.0\n", 0xFFFFFFFF, G, 1, "H006"),
		("a: 1\n## SHCL format\n", 0, E, 2, ""),
		("a: 1\n## SHCL format 3.\n", 0, BT, 2, ""),
		# A carriage return after the indent is a blank, as in the parser
		# (2026111809400100).
		("a: 1\n\r##    Format   4\n", 4, G, 2, "H006"),
		("a:\n\t\r## SHCL format 3.0\n\tb: 1\n", 3, G, 2, ""),
		("a: 1\n##    Format   3.0-\n", 0, BT, 2, ""),
		("a: 1\n## SHCL format 3.0-A37\n", 0, BT, 2, ""),
		("a: 1\n## SHCL format .0\n", 0, BT, 2, ""),
		("a: 1\n## SHCL format 3-a37\n", 0, BT, 2, ""),
		("note: ~~~\n## SHCL format 4.0\n~~~\n", 0, NF, 0, ""),
		("a: 1\n## SHCL Format 3.0\n", 0, NF, 0, ""),
		# A newer minor of this major is a newer format, and the highest
		# minor decides (2026111702033137).
		("a: 1\n## SHCL format 3.1\n", 3, G, 2, "H006"),
		("a: 1\n##    Format   3.1-x9\n", 3, G, 2, "H006"),
		("## SHCL format 3.0\n## SHCL format 3.1\n", 3, G, 2, "H006"),
		("## SHCL format 3.1\n##    Format   3\n", 3, G, 1, "H006"),
		("## SHCL format 3.99999999999\n", 3, G, 1, "H006"),
		("## SHCL format 3.00\n", 0, NF, 0, ""),
	):
		stamp = shcl.read_format_version(ftext)
		if (stamp.value, stamp.status, stamp.line) != (fvalue, fstatus, fline):
			raise SystemExit(f"read_format_version {ftext!r}: {stamp}")
		if shcl.format_version(ftext) != (fvalue if fstatus is G else None):
			raise SystemExit(f"format_version {ftext!r}: {shcl.format_version(ftext)}")
		stamp_hints = [(d.code, d.line) for d in shcl.Document.parse(ftext).diagnostics() if d.code in ("H006", "H007")]
		if stamp_hints != ([(fhint, fline)] if fhint else []):
			raise SystemExit(f"hints {ftext!r}: {stamp_hints}")
	for stext, sref, sstatus, sline in (
		("a: 1\n", "", NF, 0),
		("##    Schema   ./s.shcl\n", "./s.shcl", G, 1),
		("##    Schema\na: 1\n", "", E, 1),
		("##    Schema   \n##    Schema   b.shcl\n", "b.shcl", G, 2),
		("x: ~~~\n##    Schema   a\n~~~\n", "", NF, 0),
		("`y: ```\n\t##    Schema   a\n\t```\n", "", NF, 0),
		("~x: ```\n\tb\n\t```\n##    Schema   a\n", "a", G, 4),
		("a: 1\n \r##    Schema   a\n", "a", G, 2),
	):
		rs = shcl.read_schema_ref(stext)
		if (rs.value, rs.status, rs.line) != (sref, sstatus, sline):
			raise SystemExit(f"read_schema_ref {stext!r}: {rs}")
		if shcl.schema_ref(stext) != (sref if sstatus is G else None):
			raise SystemExit(f"schema_ref {stext!r}: {shcl.schema_ref(stext)}")

	test_id("de0zq", "stamp_hints_quote_digits")
	# The H006 and H007 hints quote the Format number as written, leading
	# zeros and all, while the read keeps its 32-bit cap. A long one is cut the
	# way any value in a message is (2026101514324705). Rust's
	# stamp_hints_quote_digits has the same rows.
	for htext, hvalue, hcode, hline, hshown in (
		("##    Format   4\n", 4, "H006", 1, "4"),
		("##    Format   4294967296\n", 0xFFFFFFFF, "H006", 1, "4294967296"),
		("##    Format   99999999999\n", 0xFFFFFFFF, "H006", 1, "99999999999"),
		("##    Format   0004\n", 4, "H006", 1, "0004"),
		# An older format's stamp is ignored and gets no H007 since 2026120908123388.
		# ("a: 1\n##    Format   02\n", 2, "H007", 2, "02"),
		("##    Format   1" + "0" * 200 + "\n", 0xFFFFFFFF, "H006", 1, "1" + "0" * 99 + "..." + "0" * 100 + " (201 chars)"),
	):
		if shcl.read_format_version(htext).value != hvalue:
			raise SystemExit(f"read_format_version {htext!r}: {shcl.read_format_version(htext)}")
		word = "newer" if hcode == "H006" else "older"
		hwant = f"the file names format {hshown}, {word} than this reader's format {shcl.FORMAT_MAJOR}.{shcl.FORMAT_MINOR},"
		quoted_hints = [d for d in shcl.Document.parse(htext).diagnostics() if d.code in ("H006", "H007")]
		if len(quoted_hints) != 1 or (quoted_hints[0].code, quoted_hints[0].line) != (hcode, hline) \
				or not quoted_hints[0].message.startswith(hwant):
			raise SystemExit(f"hints {htext!r}: {quoted_hints}")

	test_id("dez5d", "e003_quotes_the_index_as_written")
	# E003 names the index as written, leading zeros, a sign and all, as the
	# H006 hint quotes a Format number. One past u64 reads as the largest, and
	# the message used to name that (2026110613470313). Rust's
	# e003_quotes_the_index_as_written has the same rows.
	for eindex, eshown in (
		("99999999999999999999999", "99999999999999999999999"),
		("007", "007"),
		("+1", "+1"),
		("1", "1"),
		("1" + "0" * 200, "1" + "0" * 99 + "..." + "0" * 100 + " (201 chars)"),
	):
		etext = f"c: x\nc({eindex}).d: 2\n"
		ediags = [(d.line, d.code, d.message) for d in shcl.Document.parse(etext).diagnostics()]
		if ediags != [(2, "E003", f"no instance {eshown} of 'c'")]:
			raise SystemExit(f"E003 text {etext!r}: {ediags}")

	test_id("dcb20", "tokenizer_helpers_are_module_level")
	# The tokenizer's helpers are module level. Defined inside it they would
	# be rebuilt, with a fresh cell each, once per document line.
	for fn in (shcl.tokenize, shcl.tokenize_value, shcl._scan_piece):
		inner = [c.co_name for c in fn.__code__.co_consts if isinstance(c, types.CodeType)]
		if inner:
			raise SystemExit(f"{fn.__name__} rebuilds {inner} on every call")

	test_id("ddkh5", "a_comma_splits_a_bare_value_only_before_a_blank")
	# A comma splits a value outside brackets only with a blank, a comment or
	# the end after it; inside brackets every one does (value-syntax.md,
	# 20261006). 2.x split on every comma, which migrate still reads.
	ctok = shcl.Tokens()
	for cline, cpieces in (
		("x: rw,noatime", 1),
		("x: ,a", 1),
		("x: a,,b", 1),
		("x: a, b", 2),
		("x: a,", 2),
		("x: a,# c", 2),
		("x: a,\tb", 2),
		("x: [a,b]", 2),
		("x: [rw,noatime, c]", 3),
	):
		shcl.tokenize(cline, ":", False, shcl.Rules.Current, ctok)
		if len(ctok.elements) != cpieces:
			raise SystemExit(f"{cline!r}: {len(ctok.elements)} pieces, want {cpieces}")
	shcl.tokenize("x: a,b", ":", False, shcl.Rules.V2, ctok)
	if len(ctok.elements) != 2:
		raise SystemExit(f"2.x: {len(ctok.elements)} pieces")

	test_id("ddkh6", "bare_spaces_colons_and_commas")
	# Spaces in a bare value or item are fine. A tab, a bracket, a quote, or a
	# colon or comma with a blank or the end after it is one error, and its
	# message says what to do.
	for btext, bcode, bfix in (
		("x: host: a.com port: 80\n", "E025", "put each field on its own line"),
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
	):
		bds = shcl.Document.parse(btext).diagnostics()
		if len(bds) != 1 or bds[0].code != bcode or bfix not in bds[0].message:
			raise SystemExit(f"{btext!r}: {bds}")
	for btext, bpath, bwant in (
		("x: My  App\n", "x", "My  App"),
		("x: rw,noatime\n", "x", "rw,noatime"),
		("x: :0\n", "x", ":0"),
		("x: https://a.com:8080/p?q=1,2\n", "x", "https://a.com:8080/p?q=1,2"),
		("x: Jul 12 2026  # c\n", "x", "Jul 12 2026"),
		("x:\n\t- New  York\n\t- :0\n", "x", '["New  York", ":0"]'),
	):
		bdoc = shcl.Document.parse(btext)
		if bdoc.diagnostics():
			raise SystemExit(f"{btext!r}: {bdoc.diagnostics()}")
		if bdoc.get_string(bpath, None) != bwant:
			raise SystemExit(f"{btext!r}: {bdoc.read_string(bpath)!r}")
	if shcl.Document.parse("x: 80,443\n").read_int("x").status == shcl.Status.Good:
		raise SystemExit("80,443 read as a number")

	test_id("ddkh7", "the_writer_quotes_a_colon_or_comma")
	# The reader takes a colon or comma bare where it is text, but the writer
	# quotes any whitespace, colon, comma, paren or bracket wherever it sits, so
	# nobody has to know the reader's rules. A quoted value keeps its quotes and
	# its quote kind, a quoted number included.
	qcdoc = shcl.Document.new()
	if not (qcdoc.set_string("opts", "rw,noatime") and qcdoc.set_string("display", ":0") and qcdoc.set_string("end", "a,")
			and qcdoc.set_string("title", "My App") and qcdoc.set_string_array("tags", ["rw,noatime", "b"])
			and qcdoc.set_string("call", "f(x)") and qcdoc.set_string("box", "a[0]") and qcdoc.set_string("tabbed", "a\tb")
			and qcdoc.set_string("plain", "a-b.c/d")):
		raise SystemExit("a setter refused")
	qcout = qcdoc.to_canonical()
	for qcwant in (
		'opts: "rw,noatime"\n', 'display: ":0"\n', 'end: "a,"\n', 'title: "My App"\n', 'tags: ["rw,noatime", b]\n',
		'call: "f(x)"\n', 'box: "a[0]"\n', 'tabbed: "a◉TAB◉b"\n', "plain: a-b.c/d\n",
	):
		if qcwant not in qcout:
			raise SystemExit(f"{qcwant!r} not in {qcout!r}")
	qcback = shcl.Document.parse(qcout)
	if qcback.to_canonical() != qcout:
		raise SystemExit(f"reload wrote {qcback.to_canonical()!r}")
	if qcback.get_string_array("tags", None) != ["rw,noatime", "b"]:
		raise SystemExit(f"tags: {qcback.read_string_array('tags')!r}")
	qcdoc = shcl.Document.parse('n: "1,000"\n')
	if qcdoc.to_canonical() != with_stamp('n: "1,000"\n'):
		raise SystemExit(f"wrote {qcdoc.to_canonical()!r}")
	# 2026101010054746: a quoted thousands number is text, like a bare one.
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if qcdoc.get_int("n", None) != 1000:
	# 	raise SystemExit(f"n: {qcdoc.read_int('n')!r}")
	if qcdoc.read_int("n").status != shcl.Status.BadType:
		raise SystemExit(f"n: {qcdoc.read_int('n')!r}")
	qcdoc = shcl.Document.parse("ver: \"8\"\nok: 'true'\nat: 2:30PM\nhost: localhost:8080\n")
	if qcdoc.to_canonical() != with_stamp("ver: \"8\"\nok: 'true'\nat: \"2:30PM\"\nhost: \"localhost:8080\"\n"):
		raise SystemExit(f"wrote {qcdoc.to_canonical()!r}")
	if qcdoc.get_int("ver", None) != 8:
		raise SystemExit(f"ver: {qcdoc.read_int('ver')!r}")
	if not qcdoc.set_int("ver", 9) or not qcdoc.to_canonical().startswith('ver: "9"\n'):
		raise SystemExit(f"ver set wrote {qcdoc.to_canonical()!r}")
	qchint = shcl.Document.parse("t: a,b\nt: c\n").diagnostics()[0]
	if qchint.code != "H001" or 't: ["a,b", c]' not in qchint.message:
		raise SystemExit(f"hint {qchint!r}")

	# 2026101309122757: Loose reads a quoted thousands number again, and the
	# writer keeps a bare one bare, so this pins what no longer holds.
	# test_id("ddwhr", "a_thousands_comma_reads_the_same_after_a_save")
	# # A thousands comma is text quoted or bare, so a typed read gives the same
	# # answer before and after the writer quotes it (2026101010054746).
	# tcdoc = shcl.Document.parse("p: 80,443\nq: \"1,000\"\nr: '-1,234,567'\n")
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if not tcdoc.set_string("s", "1,000"):
	# 	raise SystemExit("set s")
	# tcout = tcdoc.to_canonical()
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if not tcout.startswith("p: \"80,443\"\nq: \"1,000\"\nr: '-1,234,567'\n") or not tcout.endswith('s: "1,000"\n'):
	# 	raise SystemExit(f"wrote {tcout!r}")
	# tcback = shcl.Document.parse(tcout)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# for tcpath, tctext in (("p", "80,443"), ("q", "1,000"), ("r", "-1,234,567"), ("s", "1,000")):
	# 	for tcd in (tcdoc, tcback):
	# 		if tcd.read_int(tcpath).status != shcl.Status.BadType:
	# 			raise SystemExit(f"{tcpath} int: {tcd.read_int(tcpath)!r}")
	# 		if tcd.read_float(tcpath).status != shcl.Status.BadType:
	# 			raise SystemExit(f"{tcpath} float: {tcd.read_float(tcpath)!r}")
	# 		if tcd.get_string(tcpath, None) != tctext:
	# 			raise SystemExit(f"{tcpath}: {tcd.read_string(tcpath)!r}")
	# # The setter's value counts as quoted, as its saved form is.
	# if not tcdoc.read_string("s").quoted or not tcback.read_string("s").quoted:
	# 	raise SystemExit("s not quoted")
	# tcloose = shcl.Document.parse_with("q: \"1,000\"\nc: \"$1,200\"\n", shcl.Strictness.Loose)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if tcloose.read_int("q").status != shcl.Status.BadType or tcloose.read_int("c").status != shcl.Status.BadType:
	# 	raise SystemExit(f"loose: {tcloose.read_int('q')!r} {tcloose.read_int('c')!r}")

	test_id("dfyb5", "loose_int_rounds_a_long_decimal_from_its_digits")
	# A Loose int read of a decimal rounds from the text's own digits, so one past 2^53 isn't rounded twice through a double first (2026112810190744).
	ld_text = "a: 9007199254740993.0\nb: 4503599627370496.5\nc: 92233720368547758070%\nd: -4503599627370496.5\ne: 9223372036854775807.4\nf: 9223372036854775807.5\ng: -9223372036854775808.4\nh: 0.49999999999999999999\ni: 90071992547409931e-1\nj: \"9,007,199,254,740,993.5\"\nk: $9007199254740993.0\nm: 0.0e99999999999999999999\nn: 1e-99999999999999999999\no: 1e99999999999999999999\np: 250%\nq: .5\nr: -0.4\n"
	ld_loose = shcl.Document.parse_with(ld_text, shcl.Strictness.Loose)
	for ld_path, ld_want in (("a", 9007199254740993), ("b", 4503599627370497), ("c", 922337203685477581), ("d", -4503599627370497),
			("e", 2 ** 63 - 1), ("f", None), ("g", -(2 ** 63)), ("h", 0), ("i", 9007199254740993), ("j", 9007199254740994),
			("k", 9007199254740993), ("m", 0), ("n", 0), ("o", None), ("p", 3), ("q", 1), ("r", 0)):
		ld_r = ld_loose.read_int(ld_path)
		if ld_want is None and ld_r.status != shcl.Status.BadType:
			raise SystemExit(f"{ld_path}: {ld_r!r}")
		if ld_want is not None and (ld_r.status != shcl.Status.Good or ld_r.value != ld_want):
			raise SystemExit(f"{ld_path}: {ld_r!r}")

	test_id("dh1cj", "a_loose_exponent_takes_any_number_of_leading_zeros")
	# CPython's int() counts leading zeros toward its digit limit, so each of these raised ValueError (2026122317203569).
	lz_zeros = "0" * 5000
	lz_schema = shcl.Document.parse("field: a\n\ttype: int\nfield: b\n")
	for lz_num, lz_want in ((f"1e{lz_zeros}1", 10), (f"1e+{lz_zeros}1", 10), (f"25e-{lz_zeros}1", 3), (f"7e{lz_zeros}", 7), (f"7e-{lz_zeros}", 7), (f"-1.5e{lz_zeros}1", -15), (f"1e{lz_zeros}2%", 1)):
		lz_doc = shcl.Document.parse_with(f"a: {lz_num}\nb: [{lz_num}, 2]\n", shcl.Strictness.Loose)
		if lz_doc.get_int("a") != lz_want or lz_doc.read_int_array("b").value != [lz_want, 2]:
			raise SystemExit(f"{lz_num[:4]}: {lz_doc.read_int('a').value} {lz_doc.read_int_array('b').value}")
		if lz_doc.validate(lz_schema) or lz_doc.set_int_default("a", 1) != shcl.SetStatus.Ok or lz_doc.get_int("a") != lz_want:
			raise SystemExit(f"{lz_num[:4]}: {lz_doc.validate(lz_schema)!r}")
	lz_doc = shcl.Document.parse_with(f"a: 1e{lz_zeros}99\nb: 1e-{lz_zeros}99\n", shcl.Strictness.Loose)
	if lz_doc.read_int("a").status != shcl.Status.BadType or lz_doc.get_int("b") != 0:
		raise SystemExit(f"{lz_doc.read_int('a').status} {lz_doc.read_int('b').value}")

	test_id("ddwzy", "loose_reads_a_quoted_thousands_number")
	# Loose reads a quoted thousands number, exact grouping only. Bare stays
	# text at every level, Standard and Strict refuse it, and the writer keeps
	# a bare one bare, so a typed read is the same after a save
	# (2026101309122757).
	lt_text = "a: \"1,200\"\nb: \"$1,200\"\nc: \"1,200.50\"\nd: 1,200\ne: \"1, 200\"\nf: \"1,2,3\"\ng: '-12,345,678'\nh: \"9,007,199,254,740,993\"\ni: \"1,2000\"\nj: \"1234,567\"\nk: \"$ 1,200\"\nm: \".1,200\"\nn: \"1,200%\"\nl:\n\t- 80,443\n"
	lt_loose = shcl.Document.parse_with(lt_text, shcl.Strictness.Loose)
	for lt_path, lt_want in (("a", 1200), ("b", 1200), ("c", 1201), ("d", None), ("e", None), ("f", None),
			("g", -12345678), ("h", 9007199254740993), ("i", None), ("j", None), ("k", None), ("m", None),
			("n", 12), ("l", None)):
		lt_r = lt_loose.read_int(lt_path)
		if lt_want is None and lt_r.status != shcl.Status.BadType:
			raise SystemExit(f"{lt_path} int: {lt_r!r}")
		if lt_want is None and lt_loose.read_float(lt_path).status != shcl.Status.BadType:
			raise SystemExit(f"{lt_path} float: {lt_loose.read_float(lt_path)!r}")
		if lt_want is not None and (lt_r.status != shcl.Status.Good or lt_r.value != lt_want):
			raise SystemExit(f"{lt_path} int: {lt_r!r}")
	if lt_loose.read_float("c").value != 1200.5 or lt_loose.read_float("b").value != 1200.0 or lt_loose.read_float("n").value != 12.0:
		raise SystemExit(f"float: {lt_loose.read_float('c')!r} {lt_loose.read_float('b')!r}")
	if lt_loose.read_float("d").status != shcl.Status.BadType or lt_loose.get_string("b", None) != "$1,200":
		raise SystemExit(f"d: {lt_loose.read_float('d')!r}")
	for lt_level in (shcl.Strictness.Standard, shcl.Strictness.Strict):
		lt_doc = shcl.Document.parse_with(lt_text, lt_level)
		for lt_path in ("a", "b", "c", "d", "g", "h", "n"):
			if lt_doc.read_int(lt_path).status != shcl.Status.BadType or lt_doc.read_float(lt_path).status != shcl.Status.BadType:
				raise SystemExit(f"{lt_path} at {lt_level}: {lt_doc.read_int(lt_path)!r}")
		if lt_doc.get_string("c", None) != "1,200.50":
			raise SystemExit(f"c: {lt_doc.read_string('c')!r}")
	# The bare ones stay bare, so they read as text after a save too.
	lt_out = lt_loose.to_canonical()
	if "\nd: 1,200\n" not in lt_out or "\n\t- 80,443\n" not in lt_out or not lt_out.startswith('a: "1,200"\n'):
		raise SystemExit(f"wrote {lt_out!r}")
	# A setter's value is written bare, and reads as text before the save.
	lt_set = shcl.Document.parse_with("", shcl.Strictness.Loose)
	if not lt_set.set_string("s", "1,000") or not lt_set.set_string_array("t", ["$1,000"]):
		raise SystemExit("set")
	lt_out = lt_set.to_canonical()
	if not lt_out.startswith("s: 1,000\n") or not lt_out.endswith(with_stamp('t: ["$1,000"]\n')):
		raise SystemExit(f"wrote {lt_out!r}")
	if lt_set.read_string("s").quoted or lt_set.read_int("s").status != shcl.Status.BadType:
		raise SystemExit("s reads as quoted")
	if lt_set.read_int_array("t").value != [1000]:
		raise SystemExit(f"t: {lt_set.read_int_array('t')!r}")
	# Over a quoted value too, whatever its quote kind (2026101514324702).
	lt_over = shcl.Document.parse_with("a: \"x\"\nb: 'x'\nc: `x`\n", shcl.Strictness.Loose)
	for lt_path, lt_v in (("a", "1,200"), ("b", "$1,200"), ("c", "1,200.50")):
		if not lt_over.set_string(lt_path, lt_v):
			raise SystemExit(f"set {lt_path}")
		if lt_over.read_string(lt_path).quoted or lt_over.read_int(lt_path).status != shcl.Status.BadType:
			raise SystemExit(f"{lt_path} reads as quoted")
	if lt_over.to_canonical() != with_stamp("a: 1,200\nb: $1,200\nc: 1,200.50\n"):
		raise SystemExit(f"over wrote {lt_over.to_canonical()!r}")
	# A merge puts a stacked list in brackets, which quote its items.
	lt_merged = shcl.Document.parse_with("l:\n\t- 1,200\n", shcl.Strictness.Loose)
	if lt_merged.read_int_array("l").status != shcl.Status.BadType:
		raise SystemExit(f"l before: {lt_merged.read_int_array('l')!r}")
	lt_merged.merge(shcl.Document.parse("z: 1\n"))
	if not lt_merged.to_canonical().startswith('l: ["1,200"]\n') or lt_merged.read_int_array("l").value != [1200]:
		raise SystemExit(f"merged {lt_merged.to_canonical()!r} {lt_merged.read_int_array('l')!r}")
	for lt_doc in (lt_loose, lt_set, lt_over, lt_merged):
		lt_back = shcl.Document.parse_with(lt_doc.to_canonical(), shcl.Strictness.Loose)
		for lt_path in ("a", "b", "c", "d", "e", "g", "h", "k", "n", "l", "s", "t"):
			lt_x, lt_y = lt_doc.read_int(lt_path), lt_back.read_int(lt_path)
			if (lt_x.status, lt_x.value) != (lt_y.status, lt_y.value):
				raise SystemExit(f"{lt_path} int: {lt_x!r} vs {lt_y!r}")
			lt_xa, lt_ya = lt_doc.read_int_array(lt_path), lt_back.read_int_array(lt_path)
			if (lt_xa.status, lt_xa.value) != (lt_ya.status, lt_ya.value):
				raise SystemExit(f"{lt_path} int[]: {lt_xa!r} vs {lt_ya!r}")
			if lt_doc.read_string(lt_path).quoted != lt_back.read_string(lt_path).quoted:
				raise SystemExit(f"{lt_path} quoted")

	test_id("ddxem", "loose_reads_a_quoted_thousands_number_with_a_trailing_dot")
	# A trailing `.` is fine on a quoted thousands number, as on a plain one.
	# A leading one is not, and a bare one stays bare (2026101318521195).
	td_text = "a: \"1,200.\"\nb: \"$1,200.\"\nc: \"1,200.%\"\nd: 1,200.\ne: \".1,200\"\nf: \"1,200 .\"\ng: \"1,200..\"\nh: '-1,200.'\nl:\n\t- 9,000.\n"
	td_loose = shcl.Document.parse_with(td_text, shcl.Strictness.Loose)
	for td_path, td_want in (("a", 1200), ("b", 1200), ("c", 12), ("d", None), ("e", None), ("f", None),
			("g", None), ("h", -1200)):
		td_r, td_f = td_loose.read_int(td_path), td_loose.read_float(td_path)
		if td_want is None and (td_r.status != shcl.Status.BadType or td_f.status != shcl.Status.BadType):
			raise SystemExit(f"{td_path}: {td_r!r} {td_f!r}")
		if td_want is not None and (td_r.status != shcl.Status.Good or td_r.value != td_want or td_f.status != shcl.Status.Good):
			raise SystemExit(f"{td_path}: {td_r!r} {td_f!r}")
	if td_loose.read_float("a").value != 1200.0 or td_loose.read_float("c").value != 12.0:
		raise SystemExit(f"float: {td_loose.read_float('a')!r} {td_loose.read_float('c')!r}")
	if td_loose.get_string("a", None) != "1,200." or td_loose.read_int_array("l").status != shcl.Status.BadType:
		raise SystemExit(f"a: {td_loose.read_string('a')!r} {td_loose.read_int_array('l')!r}")
	for td_level in (shcl.Strictness.Standard, shcl.Strictness.Strict):
		td_doc = shcl.Document.parse_with(td_text, td_level)
		for td_path in ("a", "b", "c", "d", "h"):
			if td_doc.read_int(td_path).status != shcl.Status.BadType or td_doc.read_float(td_path).status != shcl.Status.BadType:
				raise SystemExit(f"{td_path} at {td_level}: {td_doc.read_int(td_path)!r}")
	td_out = td_loose.to_canonical()
	if "\nd: 1,200.\n" not in td_out or "\n\t- 9,000.\n" not in td_out or '\ne: ".1,200"\n' not in td_out:
		raise SystemExit(f"wrote {td_out!r}")
	td_set = shcl.Document.parse_with("", shcl.Strictness.Loose)
	if not td_set.set_string("s", "1,000."):
		raise SystemExit("set")
	if not td_set.to_canonical().startswith("s: 1,000.\n") or td_set.read_int("s").status != shcl.Status.BadType:
		raise SystemExit(f"set wrote {td_set.to_canonical()!r}")
	td_merged = shcl.Document.parse_with(td_text, shcl.Strictness.Loose)
	td_merged.merge(shcl.Document.parse("z: 1\n"))
	if '\nl: ["9,000."]\n' not in td_merged.to_canonical() or td_merged.read_int_array("l").value != [9000]:
		raise SystemExit(f"merged {td_merged.to_canonical()!r} {td_merged.read_int_array('l')!r}")
	for td_doc in (td_loose, td_set, td_merged):
		td_back = shcl.Document.parse_with(td_doc.to_canonical(), shcl.Strictness.Loose)
		for td_path in ("a", "b", "c", "d", "e", "f", "g", "h", "l", "s"):
			td_x, td_y = td_doc.read_int(td_path), td_back.read_int(td_path)
			if (td_x.status, td_x.value) != (td_y.status, td_y.value):
				raise SystemExit(f"{td_path} int: {td_x!r} vs {td_y!r}")
			td_xf, td_yf = td_doc.read_float(td_path), td_back.read_float(td_path)
			if (td_xf.status, td_xf.value) != (td_yf.status, td_yf.value):
				raise SystemExit(f"{td_path} float: {td_xf!r} vs {td_yf!r}")
			td_xa, td_ya = td_doc.read_int_array(td_path), td_back.read_int_array(td_path)
			if (td_xa.status, td_xa.value) != (td_ya.status, td_ya.value):
				raise SystemExit(f"{td_path} int[]: {td_xa!r} vs {td_ya!r}")

	# The 6 tests below built a list with a field under it, which no load,
	# edit or merge builds now: the field line is kept and binds nothing
	# (E001, 2026102307143752). a_field_under_items_stays_kept pins what each
	# case does now.
	# test_id("ddkn9", "a_list_no_text_loads_back_refuses_to_save")
	# # A list with a field under it (E001) after an empty binding of its name
	# # that has fields: no text loads it back, since a reload joins the list's
	# # header to that binding and drops its items (E008). The load is left as
	# # it is; a save that would write it refuses (2026100511210900). An edit
	# # and a merge can each leave one. Same fixture in every runner.
	# lsrc = "x: v\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n"
	# ldoc = shcl.Document.parse_keep_lines(lsrc, shcl.Strictness.Standard)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if ldoc.lost_count() != 0:
	# 	raise SystemExit(f"load lost {ldoc.lost_count()}")
	# if not ldoc.set_empty("x(v)"):
	# 	raise SystemExit("set empty refused")
	# ltext = ldoc.to_canonical()
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if ltext != "x:\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n":
	# 	raise SystemExit(f"canonical {ltext!r}")
	# if shcl.Document.parse(ltext).lost_count() != 2:
	# 	raise SystemExit(f"the reload drops both items: {shcl.Document.parse(ltext).lost_count()}")
	# if ldoc.lost_count() != 2:
	# 	raise SystemExit(f"lost {ldoc.lost_count()}")
	# if ldoc.to_text_keep_lines()[1]:
	# 	raise SystemExit("the source was canonical, and still no lines are kept")
	# with tempfile.TemporaryDirectory() as ld:
	# 	lf = os.path.join(ld, "t.shcl")
	# 	Path(lf).write_bytes(lsrc.encode())
	# 	for lsave in (ldoc.save_file, ldoc.save_file_keep_lines):
	# 		try:
	# 			lsave(lf)
	# 			raise SystemExit(f"{lsave.__name__} went through")
	# 		except shcl.SaveRefused as e:
	# 			if e.lost != 2:
	# 				raise SystemExit(f"{lsave.__name__}: lost {e.lost}") from None
	# 	if Path(lf).read_bytes() != lsrc.encode():
	# 		raise SystemExit(f"file changed: {Path(lf).read_bytes()!r}")
	# 	ldoc.save_file_lossy(lf)
	# # The same through a merge: the list arrives over an empty binding.
	# lmerged = shcl.Document.parse("x:\n\tf: 1\n")
	# lmerged.merge(shcl.Document.parse("x:\n\t- a\n\t- b\n\tg: 2\n"))
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if lmerged.lost_count() != 2:
	# 	raise SystemExit(f"merge lost {lmerged.lost_count()}: {lmerged.to_canonical()!r}")
	# # An empty binding with no fields takes the list in, so nothing is lost,
	# # and a list with no field under it goes in brackets.
	# for lsrc in ("x: v\nx:\n\t- a\n\tg: 2\n", "x: v\n\tf: 1\nx:\n\t- a\n\t- b\n"):
	# 	ldoc = shcl.Document.parse(lsrc)
	# 	if not ldoc.set_empty("x(v)") or ldoc.lost_count() != 0:
	# 		raise SystemExit(f"{lsrc!r}: lost {ldoc.lost_count()}: {ldoc.to_canonical()!r}")
	#
	# test_id("ddkna", "a_list_joining_an_emptied_field_keeps_its_fields_found")
	# # A setter that empties a field joins the stacked list after it, fields
	# # and all, as a reload would. A read made before the write has the lookup
	# # built, and the fields that moved still have to be found through it.
	# for jsrc, jpath, jfield, jwant in (
	# 	("b: x\nb:\n\t- 3\n\tk: 1\n", "b(0)", "b.k", "1"),
	# 	("b: x\nb: y z\n\t- 3\n\tk: 1\n", "b(0)", "b.k", "1"),
	# 	("x: v\nx:\n\t- a\n\tg: 2\n", "x(v)", "x.g", "2"),
	# ):
	# 	jdoc = shcl.Document.parse(jsrc)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 	if jdoc.read_string(jfield).status != shcl.Status.Good:
	# 		raise SystemExit(f"{jsrc!r}: before: {jdoc.read_string(jfield)!r}")
	# 	if not jdoc.set_empty(jpath):
	# 		raise SystemExit(f"{jsrc!r}: set empty refused")
	# 	jback = shcl.Document.parse(jdoc.to_canonical())
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 	for jd, jwhich in ((jback, "reload"), (jdoc, "live")):
	# 		jr = jd.read_string(jfield)
	# 		if jr.status != shcl.Status.Good or jr.value != jwant:
	# 			raise SystemExit(f"{jsrc!r}: {jwhich}: {jr!r}")
	# 	if jdoc.paths() != jback.paths():
	# 		raise SystemExit(f"{jsrc!r}: paths {jdoc.paths()} vs {jback.paths()}")
	#
	# test_id("ddknb", "a_list_the_source_loads_back_keeps_its_lines")
	# # A load can build that list too, under a kept array line (E028). The
	# # canonical text writes the line as a comment and cannot load the list
	# # back, so that save refuses. The source text does, so with no edits the
	# # save that keeps lines writes it as it was.
	# ksrc = "c:\n\ts: 1\nc: [1]\n\tb(*): 1\n\t- 3\n\ta: 2\n"
	# kdoc = shcl.Document.parse_keep_lines(ksrc, shcl.Strictness.Standard)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if kdoc.lost_count() != 2:
	# 	raise SystemExit(f"the wildcard line and the item: lost {kdoc.lost_count()}")
	# if kdoc.to_text_keep_lines() != (ksrc, True):
	# 	raise SystemExit(f"keep: {kdoc.to_text_keep_lines()!r}")
	# with tempfile.TemporaryDirectory() as kd:
	# 	kpath = os.path.join(kd, "t.shcl")
	# 	Path(kpath).write_bytes(ksrc.encode())
	# 	try:
	# 		kdoc.save_file(kpath)
	# 		raise SystemExit("save went through")
	# 	except shcl.SaveRefused as e:
	# 		if e.lost != 2:
	# 			raise SystemExit(f"save: lost {e.lost}") from None
	# 	if not kdoc.save_file_keep_lines(kpath):
	# 		raise SystemExit("the keep save kept no lines")
	# 	if Path(kpath).read_bytes() != ksrc.encode():
	# 		raise SystemExit(f"file changed: {Path(kpath).read_bytes()!r}")
	#
	# test_id("ddknc", "a_merged_list_joins_an_empty_field_past_a_comment")
	# # A merge adds a list with a field under it as a new instance after an
	# # empty binding of its name. A comment or kept line left after the
	# # binding held the join off, though a reload joins the two
	# # (2026100520243961).
	# for mbase in (
	# 	"p:\n\ts:\n\t# c\n",
	# 	"p:\n\ts:\n\tk: [1\n",
	# 	"p:\n\ts:\n\t# c\n\t\t# d\n",
	# 	"p:\n\ts:\n\t# c\n\tt: 2\n",
	# ):
	# 	mdoc = shcl.Document.parse(mbase)
	# 	mdoc.merge(shcl.Document.parse("p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"))
	# 	mtext = mdoc.to_canonical()
	# 	mback = shcl.Document.parse(mtext)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 	if mback.to_canonical() != mtext:
	# 		raise SystemExit(f"{mbase!r}: not a fixpoint: {mtext!r}")
	# 	if mdoc.paths() != mback.paths():
	# 		raise SystemExit(f"{mbase!r}: paths {mdoc.paths()} vs {mback.paths()}")
	# 	for md in (mdoc, mback):
	# 		mr = md.read_string("p.s.c")
	# 		if mr.status != shcl.Status.Good or mr.value != "1":
	# 			raise SystemExit(f"{mbase!r}: p.s.c {mr!r}")
	# 	if len(mdoc.instances("p.s")) != 1:
	# 		raise SystemExit(f"{mbase!r}: {len(mdoc.instances('p.s'))} instances")
	#
	# test_id("ddqs3", "a_joined_list_files_the_bindings_lines_like_a_reload")
	# # A list that joins an empty binding brings its fields, and the binding's
	# # own kept line inside its block is written after them. A merge left it
	# # filed inside the block, so a remove of the last field wrote it before
	# # the kept line among the items, and a reload after it (2026100914525821).
	# ylayer = shcl.Document.parse("srv:\n\t- 1\n\t*\n\tb: 1\n")
	# ydoc = shcl.Document.parse("srv:\n\t[\n")
	# ydoc.merge(ylayer)
	# ytext = ydoc.to_canonical()
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if ytext != "srv:\n\t- 1\n\t*\n\tb: 1\n\t[\n":
	# 	raise SystemExit(f"joined list: merged {ytext!r}")
	# yback = shcl.Document.parse(ytext)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if ydoc.remove("srv.b") != 1 or yback.remove("srv.b") != 1:
	# 	raise SystemExit("joined list: remove srv.b")
	# if ydoc.to_canonical() != "srv:\n\t- 1\n\t*\n\t[\n":
	# 	raise SystemExit(f"joined list: removed {ydoc.to_canonical()!r}")
	# if yback.to_canonical() != ydoc.to_canonical():
	# 	raise SystemExit(f"joined list: reload {yback.to_canonical()!r}, document {ydoc.to_canonical()!r}")
	# # The write side's join, when a remove empties the binding.
	# ydoc = shcl.Document.parse("srv:\n\tx: 1\n\t[\n")
	# ydoc.merge(ylayer)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if ydoc.remove("srv.x") != 1:
	# 	raise SystemExit("joined list: remove srv.x")
	# yback = shcl.Document.parse(ydoc.to_canonical())
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if ydoc.remove("srv.b") != 1 or yback.remove("srv.b") != 1:
	# 	raise SystemExit("joined list: remove srv.b after the join")
	# if yback.to_canonical() != ydoc.to_canonical():
	# 	raise SystemExit(f"joined list after the join: reload {yback.to_canonical()!r}, document {ydoc.to_canonical()!r}")
	#
	# test_id("ddknd", "a_remove_settles_a_list_after_an_empty_field")
	# # The remove twin: the merge without the gap builds the list no text loads
	# # back, after a binding with a field. A remove that takes that field joins
	# # the list, and one that takes the list's field puts it in brackets, as a
	# # reload reads each.
	# for rpath, rwant in (
	# 	("p.s.x", "p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"),
	# 	("p.s.c", "p:\n\ts:\n\t\tx: 1\n\ts: [0]\n"),
	# ):
	# 	rdoc = shcl.Document.parse("p:\n\ts:\n\t\tx: 1\n")
	# 	rdoc.merge(shcl.Document.parse("p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"))
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 	if rdoc.lost_count() == 0:
	# 		raise SystemExit(f"{rpath}: the list no text loads back")
	# 	if rdoc.remove(rpath) != 1:
	# 		raise SystemExit(f"{rpath}: remove missed")
	# 	rtext = rdoc.to_canonical()
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 	if rtext != rwant:
	# 		raise SystemExit(f"{rpath}: {rtext!r}")
	# 	rback = shcl.Document.parse(rtext)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 	if rback.to_canonical() != rtext or rdoc.paths() != rback.paths():
	# 		raise SystemExit(f"{rpath}: reload differs")
	# 	if rdoc.lost_count() != 0:
	# 		raise SystemExit(f"{rpath}: lost {rdoc.lost_count()}")

	test_id("deav9", "a_field_under_items_stays_kept")
	# A field line under stacked items is kept and binds nothing (E001), and
	# so is an item after a field line (E008). Where an edit or a merge leaves
	# one that a reload would bind, it is written as a comment. Same fixture
	# in every runner.

	def fu_check(doc, want):
		text = doc.to_canonical()
		if text != with_stamp(want):
			raise SystemExit(f"canonical {text!r}, want {want!r}")
		back = shcl.Document.parse(text)
		if back.to_canonical() != text or doc.paths() != back.paths():
			raise SystemExit(f"reload differs: {text!r}")
		if doc.lost_count() != 0 or back.lost_count() != 0:
			raise SystemExit(f"lost {doc.lost_count()}, reload {back.lost_count()}: {text!r}")

	fu_src = "a:\n\t- x\n\tb: 1\n\t- y\nc:\n\td: 1\n\t- z\n\te: 2\n"
	fu_doc = shcl.Document.parse(fu_src)
	if [(d.line, d.code) for d in fu_doc.diagnostics()] != [(3, "E001"), (7, "E008")]:
		raise SystemExit(f"diagnostics {fu_doc.diagnostics()!r}")
	if fu_doc.get_string_array("a") != ["x", "y"]:
		raise SystemExit(f"a: {fu_doc.get_string_array('a')!r}")
	if fu_doc.read_string("a.b").status is shcl.Status.Good:
		raise SystemExit("a.b binds")
	if fu_doc.children("c") != ["d", "e"]:
		raise SystemExit(f"c children {fu_doc.children('c')!r}")
	fu_check(fu_doc, fu_src)
	# A list after an empty binding of its name goes in brackets, so the
	# field line kept after its items is written as a comment.
	fu_doc = shcl.Document.parse("x: v\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n")
	if fu_doc.set_empty("x(v)") != shcl.SetStatus.Ok:
		raise SystemExit("set empty refused")
	fu_check(fu_doc, "x:\n\tf: 1\nx: [a, b]\n\t# g: 2\n")
	fu_doc = shcl.Document.parse("p:\n\ts:\n\t\tx: 1\n")
	fu_doc.merge(shcl.Document.parse("p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"))
	fu_check(fu_doc, "p:\n\ts:\n\t\tx: 1\n\ts: [0]\n\t\t# c: 1\n")
	# A setter that replaces the list moves the kept line above it.
	fu_doc = shcl.Document.parse("a:\n\t- x\n\tb: 1\n\t- y\nd: 1\n")
	if fu_doc.set_string_array("a", ["p", "q"]) != shcl.SetStatus.Ok:
		raise SystemExit("set array refused")
	fu_check(fu_doc, "# b: 1\na:\n\t- p\n\t- q\nd: 1\n")
	# A remove of the field before it leaves the item where it would join.
	fu_doc = shcl.Document.parse("a:\n\tb: 1\n\t- x\n\tc: 2\n")
	if fu_doc.remove("a.b") != 1:
		raise SystemExit("remove a.b")
	fu_check(fu_doc, "a:\n\t# - x\n\tc: 2\n")
	if fu_doc.remove("a.c") != 1:
		raise SystemExit("remove a.c")
	fu_check(fu_doc, "a:\n\t# - x\n")
	# A line refused for its value still holds its level open under items,
	# for what is kept under it. A line that would bind through it is E001.
	fu_doc = shcl.Document.parse("a:\n\tb: x, , y\n\t\tno colon here\na: 1, , 2\n  - 0\n")
	fu_check(fu_doc, "a: 1, , 2\na:\n\t- 0\n\tb: x, , y\n\t\tno colon here\n")
	fu_src = "a:\n\t- 0\n\tb: x, , y\n\t\tc: 1\n\t\t- 2\n"
	fu_doc = shcl.Document.parse(fu_src)
	if [(d.line, d.code) for d in fu_doc.diagnostics()] != [(3, "E026"), (4, "E001"), (5, "E001")]:
		raise SystemExit(f"diagnostics {fu_doc.diagnostics()!r}")
	if fu_doc.get_string_array("a") != ["0"]:
		raise SystemExit(f"a: {fu_doc.get_string_array('a')!r}")
	fu_check(fu_doc, fu_src)
	# Once a merge brackets the list, such a line is a comment, at most one
	# level past the comment before it.
	fu_doc = shcl.Document.parse("a:\n\t- 0\n\tb: x, , y\n\t\tc: p, , q\n\t# note\n\t\t\td: 1\n")
	fu_doc.merge(shcl.Document.parse("z: 1\n"))
	fu_check(fu_doc, "a: [0]\n\tb: x, , y\n\t\tc: p, , q\n\t# note\n\t\t# d: 1\nz: 1\n")

	test_id("decb4", "an_index_onto_a_list_takes_no_field")
	# An index can select a list, and a dotted line through it does what the
	# same field on the line under `srv(0):` does: an array line is kept for
	# the field (E028), and a field after stacked items is kept (E001). So no
	# load or merge builds a list with a field under it. Same fixture in every
	# runner.
	ix_doc = shcl.Document.parse("srv: [a]\nsrv(0).tls: on\n")
	if [(d.line, d.code) for d in ix_doc.diagnostics()] != [(1, "E028")]:
		raise SystemExit(f"diagnostics {ix_doc.diagnostics()!r}")
	ix_read = ix_doc.read_string("srv.tls")
	if ix_read.status is not shcl.Status.Good or ix_read.value != "on":
		raise SystemExit(f"srv.tls: {ix_read!r}")
	ix_nested = shcl.Document.parse("srv: [a]\nsrv(0):\n\ttls: on\n")
	if [(d.line, d.code) for d in ix_nested.diagnostics()] != [(1, "E028")]:
		raise SystemExit(f"nested diagnostics {ix_nested.diagnostics()!r}")
	fu_check(ix_doc, "srv: [a]\n\ttls: on\n")
	ix_doc = shcl.Document.parse("srv:\n\t- a\nsrv(0).tls: on\n")
	if [(d.line, d.code) for d in ix_doc.diagnostics()] != [(3, "E001")]:
		raise SystemExit(f"diagnostics {ix_doc.diagnostics()!r}")
	if ix_doc.get_string_array("srv") != ["a"]:
		raise SystemExit(f"srv: {ix_doc.get_string_array('srv')!r}")
	if ix_doc.read_string("srv.tls").status is shcl.Status.Good:
		raise SystemExit("srv.tls binds")
	# The emitter walks the index now, so the line stays as written, where a
	# reload keeps it again (2026102821334970, an_index_with_no_instance_stays_kept).
	# fu_check(ix_doc, "srv:\n\t- a\n# srv(0).tls: on\n")
	# The 2M merge fuzz's case: the layer brought the list and the field.
	ix_doc = shcl.Document.parse("m: 1\n")
	ix_doc.merge(shcl.Document.parse("srv: [a]\nsrv(0).tls: on\n"))
	fu_check(ix_doc, "m: 1\nsrv: [a]\n\ttls: on\n")
	ix_doc = shcl.Document.parse("m: 1\n")
	ix_doc.merge(shcl.Document.parse("srv:\n\t- a\nsrv(0).tls: on\n"))
	fu_check(ix_doc, "m: 1\nsrv: [a]\n# srv(0).tls: on\n")

	test_id("deky1", "an_index_with_no_instance_stays_kept")
	# An index that selects no instance bound before it is kept (E003): the
	# line binds nothing, opens none of its path's fields, and nothing is lost.
	# Where a merge or an edit puts an instance above it, it is written as a
	# comment. One that opens a raw block is dropped with it. Same fixture in
	# every runner.

	def nx_check(doc, want):
		text = doc.to_canonical()
		if text != with_stamp(want):
			raise SystemExit(f"canonical {text!r}, want {want!r}")
		back = shcl.Document.parse(text)
		if back.to_canonical() != text or doc.paths() != back.paths():
			raise SystemExit(f"reload differs: {text!r}")
		if back.lost_count() != 0:
			raise SystemExit(f"reload lost {back.lost_count()}: {text!r}")

	def nx_codes(doc):
		return [(d.line, d.code) for d in doc.diagnostics()]

	nx_src = "a: 1\na(5).b: 2  # c\nx.a(0).b: 1\nh: \"open\n\tb(0).c: 1\na(3).d: [1, 2]\nz: 1\n"
	nx_doc = shcl.Document.parse(nx_src)
	if nx_codes(nx_doc) != [(2, "E003"), (3, "E003"), (4, "E017"), (5, "E003"), (6, "E003")]:
		raise SystemExit(f"diagnostics {nx_codes(nx_doc)!r}")
	if nx_doc.lost_count() != 0 or nx_doc.paths() != ["a", "z"]:
		raise SystemExit(f"lost {nx_doc.lost_count()}, paths {nx_doc.paths()!r}")
	nx_check(nx_doc, nx_src)
	nx_doc = shcl.Document.parse("a: 1\na(5).b: ```\n\tbody: 1\n```\nz: 1\n")
	if nx_codes(nx_doc) != [(2, "E003")] or nx_doc.lost_count() != 1:
		raise SystemExit(f"raw: diagnostics {nx_codes(nx_doc)!r}, lost {nx_doc.lost_count()}")
	# A dotted line onto stacked items through an index stays as written.
	nx_src = "srv:\n\t- a\nsrv(0).tls: on\n"
	nx_check(shcl.Document.parse(nx_src), nx_src)
	# A merge brings the instance above it.
	nx_doc = shcl.Document.parse("a: 1\na(1).b: 2\nz: 1\n")
	nx_doc.merge(shcl.Document.parse("a: 1\na: 2\n"))
	nx_check(nx_doc, "a: 1\na: 2\n# a(1).b: 2\nz: 1\n")
	# An edit far above it gives the index one, and the document settles.
	nx_doc = shcl.Document.parse("p:\n\tx: bar\n\t\ty: 1\nw: 1\np.x(foo).y(0).z: 1\nq: 1\n")
	if nx_codes(nx_doc) != [(5, "E003")]:
		raise SystemExit(f"edit: diagnostics {nx_codes(nx_doc)!r}")
	if not nx_doc.set_string("p.x", "foo"):
		raise SystemExit("set refused")
	nx_check(nx_doc, "p:\n\tx: foo\n\t\ty: 1\nw: 1\n# p.x(foo).y(0).z: 1\nq: 1\n")
	# It settled to the comment, as a save and a reload would have.
	if not nx_doc.set_string("p.x", "bar"):
		raise SystemExit("set back refused")
	nx_check(nx_doc, "p:\n\tx: bar\n\t\ty: 1\nw: 1\n# p.x(foo).y(0).z: 1\nq: 1\n")

	test_id("detsd", "a_set_that_folds_leaves_kept_lines")
	# A set that makes a second instance with a value one already has folds it
	# into that one. The data is as it was, so the text is too: the kept lines
	# beside it stay, and only a comment written against it goes along. The
	# lines that ended the block went above the old instance, where one read
	# as a comment or bound (2026110312163204). A kept line among a stacked
	# list's items that names the list goes above it as the noted comment on
	# the first set, not the second (2026110312163205). Same fixture in every
	# runner.

	def fo_set(src, path, text):
		doc = shcl.Document.parse(src)
		st = doc.set_literal(path, text)
		if st is not shcl.SetStatus.Ok:
			raise SystemExit(f"set {path!r} on {src!r}: {st}")
		out = doc.to_canonical()
		back = shcl.Document.parse(out)
		if back.to_canonical() != out or doc.paths() != back.paths():
			raise SystemExit(f"reload differs: {out!r}")
		if back.lost_count() != 0:
			raise SystemExit(f"reload lost {back.lost_count()}: {out!r}")
		if not out.endswith(shcl.STAMP_LINE + "\n"):
			raise SystemExit(f"no stamp: {out!r}")
		return out[:-len(shcl.STAMP_LINE + "\n")]

	def fo_expect(got, want):
		if got != want:
			raise SystemExit(f"got {got!r}, want {want!r}")

	for fo_src in (
		"a:\n\tb: y\n\tc: 1\n\t- 1\n",
		"a: v\n\tb: y\n\tc: 1\n\t- 1\n",
		"a:\n\tb: y\n\tc: 1\n\tx(3).y: 1\n",
		"a:\n\tb: y\n\tc: 1\n\t-\n",
		"a:\n\tb: y\n\tc: 1\n\tq: [1\n",
		"a:\n\tb: y\n\tq: [1\n\t# note\nz: 1\n",
	):
		fo_expect(fo_set(fo_src, "a.b(z)", "y"), fo_src)
	fo_src = "c: 1\nb: y\n\tq: 1\nd: 1\n- 1\n"
	fo_expect(fo_set(fo_src, "b(a)", "y"), fo_src)
	# An instance set to an earlier one's value.
	fo_expect(
		fo_set("a:\n\tb: y\n\t# note\n\tq: [1\n\t# against\n\tb: x\n\tz: 1\n", "a.b(x)", "y"),
		"a:\n\t# against\n\tb: y\n\t# note\n\tq: [1\n\tz: 1\n",
	)
	# The two instances' fields fold too. A kept line beside one stays beside
	# it, after the block it folded into.
	fo_expect(
		fo_set("b: y\n\tk:\n\t\tm: 1\n\t\tq: [1\nb: x\n\tp: [2\n\tk:\n\t\tm: 1\n\t\t- 2\n", "b(x)", "y"),
		"b: y\n\tk:\n\t\tm: 1\n\t\tq: [1\n\t\t- 2\n\tp: [2\n",
	)
	fo_once = fo_set("a:\n\t- 1\n\ta: [1, 2\n\t- 2\n", "a", "1")
	fo_expect(fo_once, "# a: [1, 2  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing ']' on the line\na: 1\n")
	fo_expect(fo_set(fo_once, "a", "1"), fo_once)

	test_id("dekz3", "a_replaced_leaf_keeps_the_lines_kept_in_its_block")
	# A line kept in a leaf's block stays in the merged block when the other
	# layer replaces the leaf, as it does when a setter changes the leaf in
	# place. It went to the root, above the field, where an item reloaded as
	# E007. Same fixture in every runner.
	for rl_src, rl_want, rl_code in (
		("val: 1\n\ta: [1\nz: 2\n", "val: 1\n\ta: [1\n\ta: [1\nz: 2\n", "E019"),
		("val: 1\n\t- e\nz: 2\n", "val: 1\n\t- e\n\t- e\nz: 2\n", "E011"),
	):
		rl_doc = shcl.Document.parse(rl_src)
		rl_doc.merge(shcl.Document.parse(rl_src))
		rl_text = rl_doc.to_canonical()
		if rl_text != with_stamp(rl_want):
			raise SystemExit(f"canonical {rl_text!r}, want {rl_want!r}")
		rl_back = shcl.Document.parse(rl_text)
		if rl_back.to_canonical() != rl_text or rl_back.lost_count() != 0:
			raise SystemExit(f"reload differs or loses: {rl_text!r}")
		if [(d.line, d.code) for d in rl_back.diagnostics()] != [(2, rl_code), (3, rl_code)]:
			raise SystemExit(f"reload diagnostics {rl_back.diagnostics()!r}")

	test_id("ddkn8", "a_setter_keeps_fields_and_arrays_apart")
	# A field with lines under it takes one plain value or none (E028), so a
	# setter puts no field under an array and no array over fields. Each used
	# to write text that reloads as E028.
	asrc = "l: [a]\nc: 1\n\tk: 2\n"
	adoc = shcl.Document.parse(asrc)
	if adoc.set_int("l.c", 1):
		raise SystemExit(f"a field under an array: {adoc.to_canonical()!r}")
	if adoc.set_literal("c", "[1, 2]") or adoc.set_string_array("c", ["1"]):
		raise SystemExit(f"an array over fields: {adoc.to_canonical()!r}")
	if adoc.to_canonical() != with_stamp(asrc):
		raise SystemExit(f"changed: {adoc.to_canonical()!r}")
	# An array with nothing under it takes a new one, and a stacked list
	# written with '- ' stays stacked.
	adoc = shcl.Document.parse("l: [a]\nz:\n\t- a\n\t- b\n")
	if not adoc.set_string_array("l", ["b", "c"]) or not adoc.set_string_array("z", ["x"]):
		raise SystemExit("an array setter refused")
	if adoc.to_canonical() != with_stamp("l: [b, c]\nz:\n\t- x\n"):
		raise SystemExit(f"got {adoc.to_canonical()!r}")

	test_id("ddknz", "bracket_selectors_are_the_old_spelling")
	# A selector is written in parens. One in brackets is the old spelling: a
	# file line is E029 and kept, and a lookup, a setter or a schema path in
	# brackets is refused. A body starting with `#`, the old index, is refused
	# too. Same fixture in every runner.
	odoc = shcl.Document.parse("srv: web\n\tport: 80\nsrv[web]:\n\thost: h\n")
	ods = odoc.diagnostics()
	if len(ods) != 1 or ods[0].code != "E029" or ods[0].line != 3:
		raise SystemExit(f"diagnostics {ods}")
	if odoc.lost_count() != 0:
		raise SystemExit(f"lost {odoc.lost_count()}")
	if odoc.read_string("srv(web).host").value != "h":
		raise SystemExit(f"srv(web).host = {odoc.read_string('srv(web).host')!r}")
	if odoc.count("srv") != 1:
		raise SystemExit(f"srv count {odoc.count('srv')}")
	# Was NotFound until reads got BadPath (2026100717500001).
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if odoc.read_string("srv[web].host").status != shcl.Status.NotFound:
	# 	raise SystemExit(f"srv[web].host {odoc.read_string('srv[web].host')!r}")
	if odoc.read_string("srv[web].host").status != shcl.Status.BadPath:
		raise SystemExit(f"srv[web].host {odoc.read_string('srv[web].host')!r}")
	if odoc.count("srv[web]") != 0:
		raise SystemExit(f"srv[web] count {odoc.count('srv[web]')}")
	for opath, owant in (
		("srv[web].x", shcl.SetStatus.BadPath),
		("srv(#0).x", shcl.SetStatus.BadPath),
		("srv(0).x", shcl.SetStatus.Ok),
	):
		if odoc.check_set_path(opath) != owant:
			raise SystemExit(f"check_set_path({opath!r}) = {odoc.check_set_path(opath)}, want {owant}")
	if odoc.set_int("srv[web].x", 1):
		raise SystemExit("a setter took a path in brackets")
	if not odoc.set_int("srv(web).x", 1):
		raise SystemExit("a setter refused srv(web).x")
	if not odoc.to_canonical().startswith("srv[web]:\nsrv: web\n"):
		raise SystemExit(f"got {odoc.to_canonical()!r}")
	otok = shcl.Tokens()
	shcl.tokenize("a(x).b[y].c: 1", ":", False, shcl.Rules.Current, otok)
	if otok.bracket_selector != 6:
		raise SystemExit(f"bracket_selector {otok.bracket_selector}, want 6")
	shcl.tokenize("a(x).b(y).c: 1", ":", False, shcl.Rules.Current, otok)
	if otok.bracket_selector is not None:
		raise SystemExit(f"bracket_selector {otok.bracket_selector}, want None")
	oschema = shcl.Document.parse('field: "srv[*].port"\n')
	if not any(v.code == "V093" and "parens" in v.message for v in shcl.Document.parse("srv: a\n").validate(oschema)):
		raise SystemExit("no V093 naming parens")

	test_id("ddkp0", "init_refuses_a_child_of_an_array_parent")
	# A parent whose default is an array has no selector a child line can use,
	# since a selector matches one plain value. Generation refuses it rather
	# than write a child that makes another instance.
	aschema = shcl.Document.parse("field: tags\n\trequired: yes\n\tdefault: [a]\nfield: tags.k\n\trequired: yes\n")
	atext, afaults = shcl.generate(aschema, True)
	if not any(d.code == "V097" and "no selector spelling" in d.message for d in afaults):
		raise SystemExit(f"a child of an array parent generated: {atext!r} {afaults}")

	test_id("ddmba", "migrate_brackets_a_2x_comma_list")
	# migrate writes a 2.x comma list in brackets, with or without a blank
	# after the comma, since 2.x read both as arrays. In a file that does not
	# say it is 2.x, `a,b` is a string under these rules, so it is left and
	# counted; `a, b` is an error here, so it converts either way. A lone bare
	# value these rules refuse is quoted.
	mm = shcl.migrate("x: a, b\ny: a,b\nz: \"q\", r\nw: New York,,b\nv: done:\nu: rw,noatime\n", "2.0")
	if mm.ambiguous != 0:
		raise SystemExit(f"ambiguous {mm.ambiguous}")
	if not mm.text.startswith("x: [a, b]\ny: [a, b]\nz: [\"q\", r]\nw: [\"New York\", b]\nv: \"done:\"\nu: [rw, noatime]\n"):
		raise SystemExit(repr(mm.text))
	if shcl.Document.parse(mm.text).diagnostics():
		raise SystemExit(f"{shcl.Document.parse(mm.text).diagnostics()}")
	mm = shcl.migrate("x: a, b\ny: a,b\n", None)
	if mm.ambiguous != 1:
		raise SystemExit(f"ambiguous {mm.ambiguous}")
	if not mm.text.startswith("x: [a, b]\ny: a,b\n"):
		raise SystemExit(repr(mm.text))

	test_id("ddrgh", "migrate_writes_a_lone_2x_element_plain")
	# A 2.x comma list with one element left once the empty slots go was the
	# plain value to 2.x, so `k: s,` and `k: s` were one field. In brackets they
	# would be two, and `[s]` reads as that string too.
	mm = shcl.migrate("k: s,\nk: s\nq: , \"a b\"\nc: x,\n\td: 1\n", "2.0")
	if (mm.ambiguous, mm.lost) != (0, 0):
		raise SystemExit(f"ambiguous {mm.ambiguous}, lost {mm.lost}")
	if not mm.text.startswith("k: s\nk: s\nq: \"a b\"\nc: x\n\td: 1\n"):
		raise SystemExit(repr(mm.text))
	lone = shcl.Document.parse(mm.text)
	if lone.diagnostics() or lone.count("k") != 1 or lone.get_string("k") != "s":
		raise SystemExit(f"{lone.diagnostics()} {lone.count('k')} {lone.get_string('k')!r}")

	test_id("ddmbb", "migrate_writes_star_items_as_dashes")
	# A 2.x `*` item becomes `- `, and an item these rules would read as
	# something else is quoted, such as one that looks like `- name: value`.
	mm = shcl.migrate("list:\n\t* a\n\t* key: value\n\t* 'c'\n\t* O'Brien\n", "2.0")
	if not mm.text.startswith("list:\n\t- a\n\t- \"key: value\"\n\t- 'c'\n\t- O'Brien\n"):
		raise SystemExit(repr(mm.text))
	mback = shcl.Document.parse(mm.text)
	if mback.diagnostics():
		raise SystemExit(f"{mback.diagnostics()}")
	mread = mback.read_string_array("list")
	if mread.status != shcl.Status.Good or mread.value != ["a", "key: value", "c", "O'Brien"]:
		raise SystemExit(f"list: {mread.value!r} {mread.status}")

	test_id("ddmbc", "migrate_quotes_a_name_not_led_by_a_letter")
	# A bare 2.x name not led by a letter is quoted, so `-x: y` and `- :0`
	# stay fields rather than reading as list items, and `404` stays a name.
	mm = shcl.migrate("404: a\n-x: y\nl:\n\t- :0\na.9b: 2\n_id: 7\n", "2.0")
	if not mm.text.startswith("\"404\": a\n\"-x\": y\nl:\n\t\"-\" :0\na.\"9b\": 2\n\"_id\": 7\n"):
		raise SystemExit(repr(mm.text))
	mback = shcl.Document.parse(mm.text)
	if mback.diagnostics():
		raise SystemExit(f"{mback.diagnostics()}")
	for mpath, mwant in (("\"-x\"", "y"), ("l.\"-\"", "0")):
		mread = mback.read_string(mpath)
		if mread.status != shcl.Status.Good or mread.value != mwant:
			raise SystemExit(f"{mpath}: {mread.value!r} {mread.status}")
	mint = mback.read_int("a.\"9b\"")
	if mint.status != shcl.Status.Good or mint.value != 2:
		raise SystemExit(f"a.9b: {mint.value!r} {mint.status}")

	test_id("ddmbd", "migrate_escapes_a_real_mark")
	# 2.x read a `◉` as text. A name, a bare value and a selector body
	# holding one get the escape for a real mark, so they still read as that
	# text.
	mm = shcl.migrate("\"a\u25c9q\u25c9\": 1\nbare: My\u25c9SPACE\u25c9App\ns[x\u25c9y].p: 2\n", "2.0")
	mback = shcl.Document.parse(mm.text)
	if mback.diagnostics():
		raise SystemExit(f"{mback.diagnostics()}\n{mm.text}")
	mpaths = mback.paths()
	if len(mpaths) < 2 or mpaths[0] != "\"a\u25c9ESCAPE_CHAR\u25c9q\u25c9ESCAPE_CHAR\u25c9\"" or mpaths[1] != "bare":
		raise SystemExit(f"{mpaths!r}\n{mm.text}")
	mread = mback.read_string("bare")
	if mread.status != shcl.Status.Good or mread.value != "My\u25c9SPACE\u25c9App":
		raise SystemExit(f"bare: {mread.value!r} {mread.status}")
	if mback.count("s") != 1:
		raise SystemExit(f"count s {mback.count('s')}")
	mread = mback.read_string("s(0)")
	if mread.status != shcl.Status.Good or mread.value != "x\u25c9y":
		raise SystemExit(f"s(0): {mread.value!r} {mread.status}")

	test_id("ddmbe", "migrate_quotes_a_bare_selector_these_rules_refuse")
	# A 2.x selector goes in parens, and a bare body these rules refuse, such
	# as one with a quote or a space, is quoted, so its block still loads.
	mm = shcl.migrate("srv[O'Brien].port: 1\nsrv[New York].port: 2\n", "2.0")
	if not mm.text.startswith("srv(\"O'Brien\").port: 1\nsrv(\"New York\").port: 2\n"):
		raise SystemExit(repr(mm.text))
	mback = shcl.Document.parse(mm.text)
	if mback.diagnostics():
		raise SystemExit(f"{mback.diagnostics()}")
	if mback.count("srv") != 2:
		raise SystemExit(f"count srv {mback.count('srv')}")

	test_id("ddmbf", "migrate_writes_selectors_in_parens")
	# Every 2.x selector goes in parens: an index, a value, the sugar on a
	# segment before the last, and a body with a paren in it, quoted. A
	# selector in brackets is E029 under these rules, so a file that does not
	# say it is 2.x gets the same rewrite, with nothing counted.
	mtext = "a[x].k: 1\nb: y\nb[0].k: 2\nc[a(b)].k: 3\ne:[f].g: 4\nr[\"x\"]:\n\ts: 1\n"
	mwant_text = "a(x).k: 1\nb: y\nb(0).k: 2\nc(\"a(b)\").k: 3\ne(f).g: 4\nr(\"x\"):\n\ts: 1\n"
	for mfrom in (True, False):
		mm = shcl.migrate(mtext, v2_from(mfrom))
		if mm.ambiguous != 0 or mm.lost != 0:
			raise SystemExit(f"from_v2 {mfrom}: ambiguous {mm.ambiguous}, lost {mm.lost}\n{mm.text}")
		if not mm.text.startswith(mwant_text):
			raise SystemExit(f"from_v2 {mfrom}: {mm.text!r}")
	mback = shcl.Document.parse(shcl.migrate(mtext, "2.0").text)
	if mback.diagnostics():
		raise SystemExit(f"{mback.diagnostics()}")
	for mpath, mwant_int in (("c(\"a(b)\").k", 3), ("e(f).g", 4), ("b(y).k", 2), ("r(x).s", 1)):
		mint = mback.read_int(mpath)
		if mint.status != shcl.Status.Good or mint.value != mwant_int:
			raise SystemExit(f"{mpath}: {mint.value!r} {mint.status}")

	test_id("ddmbg", "migrate_counts_what_nothing_spells")
	# What 2.x bound and nothing spells now is counted lost, so the CLI
	# refuses at 7: a selector with a comma, which matched an array value, and
	# a comma list with lines under it. A list of only empty slots, which 2.x
	# read as empty, is an empty value.
	mm = shcl.migrate("a[x, y].b: 1\n", "2.0")
	if mm.lost != 1:
		raise SystemExit(f"lost {mm.lost}")
	mm = shcl.migrate("a: 1, 2\n\tb: 1\nc: 3, 4\n", "2.0")
	if mm.lost != 1:
		raise SystemExit(f"lost {mm.lost}\n{mm.text}")
	mm = shcl.migrate("e: ,\nf: , # c\n", "2.0")
	if mm.lost != 0:
		raise SystemExit(f"lost {mm.lost}")
	if not mm.text.startswith("e:\nf: # c\n"):
		raise SystemExit(repr(mm.text))
	mback = shcl.Document.parse(mm.text)
	if mback.diagnostics():
		raise SystemExit(f"{mback.diagnostics()}")
	if mback.read_string("e").status != shcl.Status.Empty:
		raise SystemExit(f"e: {mback.read_string('e').status}")

	test_id("ddmbh", "migrate_leaves_what_reads_clean_now")
	# A file that does not say it is 2.x could be a 3.0 one. A piece that
	# reads clean under these rules too, such as an escape, a backtick value,
	# `[a]` or a `- ` item, is left as written and counted, so the CLI asks
	# for --from=2.0 rather than changing a correct file at exit 0. A selector
	# in brackets is E029 now, so its line is rewritten the 2.x way.
	mtext = "x: \"a\u25c9TAB\u25c9b\"\n\"n\u25c9TAB\u25c9\": 1\nl:\n\t- :0\ns[\"\u25c9TAB\u25c9\"].p: 1\nb: `abc`\nc: [a]\n"
	mm = shcl.migrate(mtext, None)
	if mm.ambiguous != 5:
		raise SystemExit(f"ambiguous {mm.ambiguous}\n{mm.text}")
	mwant_text = mtext.replace("s[\"\u25c9TAB\u25c9\"]", "s(\"\u25c9ESCAPE_CHAR\u25c9TAB\u25c9ESCAPE_CHAR\u25c9\")", 1)
	if mm.text != mwant_text:
		raise SystemExit(f"got {mm.text!r}\nwant {mwant_text!r}")
	if "ESCAPE_CHAR" not in shcl.migrate(mtext, "2.0").text:
		raise SystemExit("no ESCAPE_CHAR with from_v2")

	test_id("de61d", "migrate_writes_the_text_2x_read")
	# 2.x resolved a backslash pair in a value, an element, a `*` item, a
	# selector body and the sugar, bare or quoted, so migrate writes the text
	# 2.x read (2026101911300000). Any other backslash was text in 2.x too.
	mtext = "p: \"C:\\\\new\"\nt: C:\\temp\nq: a, b\ns: 'it\\'s'\nl: \"C:\\\\a\", x\\ty\nw: C:\\work\nsrv[a\\tb].port: 1\nn:['C:\\\\x']\nlist:\n\t* C:\\new\n"
	mm = shcl.migrate(mtext, "2.0")
	if (mm.ambiguous, mm.lost) != (0, 0):
		raise SystemExit(f"ambiguous {mm.ambiguous} lost {mm.lost}\n{mm.text}")
	mwant_text = "p: \"C:\\new\"\nt: \"C:\u25c9TAB\u25c9emp\"\nq: [a, b]\ns: \"it's\"\nl: [\"C:\\a\", \"x\u25c9TAB\u25c9y\"]\nw: C:\\work\nsrv(\"a\u25c9TAB\u25c9b\").port: 1\nn: \"C:\\x\"\nlist:\n\t- \"C:\u25c9NEWLINE\u25c9ew\"\n"
	if not mm.text.startswith(mwant_text):
		raise SystemExit(f"got {mm.text!r}\nwant {mwant_text!r}")
	mback = shcl.Document.parse(mm.text)
	if mback.diagnostics():
		raise SystemExit(f"{mback.diagnostics()}")
	for mpath, mwant in (("p", "C:\\new"), ("t", "C:\temp"), ("s", "it's"), ("w", "C:\\work"), ("srv", "a\tb"), ("n", "C:\\x")):
		if mback.get_string(mpath) != mwant:
			raise SystemExit(f"{mpath}: {mback.get_string(mpath)!r}")
	if mback.get_string_array("l") != ["C:\\a", "x\ty"]:
		raise SystemExit(f"l: {mback.get_string_array('l')!r}")
	if mback.get_string_array("list") != ["C:\new"]:
		raise SystemExit(f"list: {mback.get_string_array('list')!r}")
	# The call from the report. Without from_v2 the file could be a 3.0 one,
	# so the two values are left and counted. Dated 2026-09-01, so it's found
	# to be 2.0 rather than 3.0-a37, which reads the comma list too.
	mtext = "p: \"C:\\\\new\"\nt: C:\\temp\nq: a, b\n"
	mup = shcl.upgrade_dated(mtext, 1788220800, None, True)
	if mup.current or mup.ambiguous != 2 or mup.text != mtext:
		raise SystemExit(f"{mup.current} {mup.ambiguous} {mup.text!r}")
	mup = shcl.upgrade(mtext, "2.0", True)
	if mup.current or mup.ambiguous != 0 or mup.lost != 0:
		raise SystemExit(f"{mup.current} {mup.ambiguous} {mup.lost}")
	mback = shcl.Document.parse(mup.text)
	if mback.get_string("p") != "C:\\new" or mback.get_string("t") != "C:\temp":
		raise SystemExit(repr(mup.text))

	test_id("dh1cg", "migrate_trims_a_blank_behind_a_backslash")
	# 2.x trimmed a piece before it read the escapes, so a blank behind a backslash went at every edge, whichever White_Space character it was (2026120311082264).
	for tb_c in " \t\x0b\x0c\x85\xa0\u1680\u2003\u2028\u2029\u202f\u205f\u3000":
		tb_text = "v: x\\@\nh: x\\@# n\nl: a\\@, b\\@@, c\\@\ni:\n\t* x\\@\nk: x\\@y\n".replace("@", tb_c)
		for tb_from in ("1.0", "1.1", "2.0"):
			tb_m = shcl.migrate(tb_text, tb_from)
			tb_back = shcl.Document.parse(tb_m.text)
			if (tb_m.ambiguous, tb_m.lost) != (0, 0) or tb_back.diagnostics():
				raise SystemExit(f"{tb_c!r} {tb_from}: {tb_m.ambiguous} {tb_m.lost} {tb_m.text!r}")
			if [tb_back.get_string(k) for k in "vhk"] != ["x\\", "x\\", f"x\\{tb_c}y"] or tb_back.get_string_array("l") != ["a\\", "b\\", "c\\"] or tb_back.get_string_array("i") != ["x\\"]:
				raise SystemExit(f"{tb_c!r} {tb_from}: {tb_m.text!r}")
	tb_m = shcl.migrate("dirs: C:\\Logs\\ , D:\\Data\\ , x\ne: a\\ , b\nf: a\\\\ , b\ng: a\\ ,\nh: a\\\\\\ , \"q\" \\ , c\ni: p\\ q\nj: a, b\\ # c\n", "2.0")
	if not tb_m.text.startswith("dirs: [\"C:\\Logs\\\", \"D:\\Data\\\", x]\ne: [\"a\\\", b]\nf: [a\\, b]\ng: \"a\\\"\nh: [\"a\\\\\", '\"q\" \\', c]\ni: p\\ q\nj: [a, b\\] # c\n"):
		raise SystemExit(f"{tb_m.text!r}")

	test_id("de61e", "migrate_counts_a_backslash_pair_in_an_unstamped_file")
	# A file that does not say it is 2.x could be a 3.0 one, where a backslash
	# is text. A piece that reads clean under these rules too is left and
	# counted, so the CLI asks for --from=2.0. A line these rules refuse is 2.x
	# either way, and converts, and from naming 2.0 converts it whole. A
	# hand-typed `Format 2` line is ignored, as no shcl wrote one
	# (2026120908123388), so it no longer stands in for from.
	mtext = "p: \"C:\\\\new\"\nt: C:\\temp\nw: C:\\work\nb: \"say \\\"hi\\\"\"\nl: a\\tb, c\n"
	mm = shcl.migrate(mtext, None)
	if (mm.ambiguous, mm.lost) != (2, 0):
		raise SystemExit(f"ambiguous {mm.ambiguous} lost {mm.lost}\n{mm.text}")
	mwant_text = "p: \"C:\\\\new\"\nt: C:\\temp\nw: C:\\work\nb: 'say \"hi\"'\nl: [\"a\u25c9TAB\u25c9b\", c]\n"
	if mm.text != mwant_text:
		raise SystemExit(f"got {mm.text!r}\nwant {mwant_text!r}")
	mm = shcl.migrate(mtext, "2.0")
	if (mm.ambiguous, mm.lost) != (0, 0):
		raise SystemExit(f"ambiguous {mm.ambiguous} lost {mm.lost}\n{mm.text}")
	if not mm.text.startswith("p: \"C:\\new\"\nt: \"C:\u25c9TAB\u25c9emp\"\n"):
		raise SystemExit(repr(mm.text))

	test_id("de61f", "migrate_counts_a_quoted_name_with_a_backslash_pair_lost")
	# 1.2 read a quoted name as typed and 2.0 resolved its backslash pairs, so
	# a name with one reads two ways across 2.x. Without from_ it stays as
	# written and counts as lost, and the rest of its line still converts. With
	# from_, the format's step reads it as that format did, so it isn't lost
	# (2026111919213927). Any other backslash in a name was text under both.
	mtext = "'k\\\\x': C:\\temp\n\"n\\ty\".z: 1\n\"a\\b\": 2\nr: 3\n"
	mm = shcl.migrate(mtext, None)
	if mm.lost != 2 or mm.ambiguous != 1:
		raise SystemExit(f"lost {mm.lost} ambiguous {mm.ambiguous}\n{mm.text}")
	for mfrom in ("2.0", "1.1", "1.0"):
		mm = shcl.migrate(mtext, mfrom)
		if mm.lost != 0 or mm.ambiguous != 0:
			raise SystemExit(f"from_ {mfrom}: lost {mm.lost} ambiguous {mm.ambiguous}\n{mm.text}")
	# 2.0 resolved a name's backslash pairs, and 1.1 keyed it as typed.
	for mfrom, mnames in (
		("2.0", "\"k\\x\": \"C:\u25c9TAB\u25c9emp\"\n\"n\u25c9TAB\u25c9y\".z: 1\n"),
		("1.1", "'k\\\\x': \"C:\u25c9TAB\u25c9emp\"\n\"n\\ty\".z: 1\n"),
	):
		mm = shcl.migrate(mtext, mfrom)
		if not mm.text.startswith(mnames + "\"a\\b\": 2\nr: 3\n"):
			raise SystemExit(f"from_ {mfrom}: {mm.text!r}")
	# upgrade's from_ takes the file as 2.0 the same way (2026111917071578).
	if shcl.upgrade(mtext, "2.0", True).lost != 0:
		raise SystemExit("upgrade: lost not 0")

	# upgrade and upgrade_file (2026100313461649): a file this version cannot
	# load clean is backed up under a timestamped name and written fresh, and
	# a good one is never touched. The backup's name reads the clock that main
	# pins.
	up_v2 = "name: \"say \\\"hi\\\"\"\ntags: a, b\n\n#\n# This config file format is SHCL.\n# \"Simple Hierarchical Config Language\"\n#    Legal    SHCL is Copyright © 2026 Jim Collier. License: MIT. No warranty.\n#\n"
	up_tag = "_backup_20261004-001500_format-v2"

	test_id("ddmkq", "upgrade_leaves_a_clean_or_stamped_file")
	# a,b is one string now and an array under 2.x, but it loads clean, and
	# nothing says the file is 2.x.
	up = shcl.upgrade("a: 1\nb: x,y\n", None, True)
	if not up.current or up.text != "a: 1\nb: x,y\n" or up.diagnostics:
		raise SystemExit(f"clean: {up.current} {up.text!r} {up.diagnostics}")
	if not shcl.upgrade(f"p: a,b\n\n{shcl.GEN_BANNER}", "2.0", True).current:
		raise SystemExit("stamped: not current")
	# Old claim below, wrong since 2026101407100010: a beta Format 3 file that
	# loads with an error now converts with from_v2, so it isn't always
	# current. Don't uncomment. The new rule's test is
	# with_from_v2_a_stamped_file_with_an_error_is_taken_as_2x.
	# A beta build stamped the same Format line, so its errors are left too.
	# up_beta = f"tags: a, b\n\n{shcl.GEN_BANNER}"
	# up = shcl.upgrade(up_beta, True)
	# if not up.current or up.text != up_beta or up.format != 3:
	# 	raise SystemExit(f"beta: {up.current} {up.format} {up.text!r}")

	test_id("ddy85", "with_from_v2_a_stamped_file_with_an_error_is_taken_as_2x")
	# The caller says a 2.x build wrote it, as a beta of 3.0 could have
	# (2026101407100010). The backup name keeps the format the line names.
	up_beta = f"tags: a, b\n\n{shcl.GEN_BANNER}"
	up = shcl.upgrade(up_beta, "2.0", True)
	if up.current or up.format != 3 or up.lost != 0 or up.text != f"tags: [a, b]\n\n{shcl.GEN_BANNER}":
		raise SystemExit(f"beta: {up.current} {up.format} {up.lost} {up.text!r}")
	if not any(d.code == "E026" for d in up.diagnostics):
		raise SystemExit(f"beta: no E026 in {up.diagnostics}")
	# What it leaves loads clean, so the next start leaves it alone.
	if not shcl.upgrade(up.text, "2.0", True).current:
		raise SystemExit("beta: the fresh text is not current")
	# Without from_v2, or when it loads clean, nothing changes.
	up = shcl.upgrade(up_beta, None, True)
	if not up.current or up.text != up_beta:
		raise SystemExit(f"beta without from_v2: {up.current} {up.text!r}")
	if not shcl.upgrade(f"p: a,b\n\n{shcl.GEN_BANNER}", "2.0", True).current:
		raise SystemExit("beta: a clean stamped file is not current")
	# Old claim below, wrong since 2026101515372401: a fresh text that would
	# keep an error is refused, not current, and names its lines. Don't
	# uncomment. The new rule's test is
	# from_v2_refuses_a_conversion_that_keeps_an_error.
	# Nor when the fresh text would keep an error, which the next start would
	# take as 2.x again.
	# up_stuck = "a: 1\nb 2\n##    Format   3\n"
	# up = shcl.upgrade(up_stuck, True)
	# if not up.current or up.text != up_stuck or up.diagnostics:
	# 	raise SystemExit(f"beta stuck: {up.current} {up.text!r} {up.diagnostics}")
	# A lone stamp at the top goes too.
	up = shcl.upgrade("##    Format   3\nname: x\nrange: 0, 100\n", "2.0", True)
	if up.text != f"name: x\nrange: [0, 100]\n\n{shcl.GEN_BANNER}":
		raise SystemExit(f"beta top stamp: {up.text!r}")
	# migrate keeps leaving it alone: its text can keep a line with an error,
	# and a second run would take that as 2.x again.
	up_m = shcl.migrate(up_beta, "2.0")
	if not up_m.current or up_m.text != up_beta:
		raise SystemExit(f"beta migrate: {up_m.current} {up_m.text!r}")

	test_id("de02w", "from_v2_refuses_a_conversion_that_keeps_an_error")
	# The next run with from_v2 would read the fresh text by 2.x rules again,
	# and the 2.x escape on line 1 would grow each time (2026101515372401).
	# So nothing is made, with a Format line or not.
	# Line 2 is a name 2.0 refused, whose block it didn't open, so it is the
	# line named first since 2026112913584407, and the fixed text mends it
	# too.
	up_left = "\"k\u25c9Q\u25c9\": 1\n'C:\\': ~~~\n\tx\n\t~~~\nport: 8\u3000080\n"
	up = shcl.upgrade(up_left, "2.0", True)
	if up.current or up.text != up_left or up.lost != 0 or up.errors_left != [2]:
		raise SystemExit(f"left: {up.current} {up.lost} {up.errors_left} {up.text!r}")
	if not any(d.code == "E025" and d.line == 5 for d in up.diagnostics):
		raise SystemExit(f"left: no E025 on line 5 in {up.diagnostics}")
	up_stuck = "a: 1\nb 2\n##    Format   3\n"
	up = shcl.upgrade(up_stuck, "2.0", True)
	if up.current or up.text != up_stuck or up.errors_left != [2] or not up.diagnostics:
		raise SystemExit(f"left stuck: {up.current} {up.errors_left} {up.text!r}")
	# Without from_v2 a stamped file is current, and nothing would read the
	# fresh text as 2.x again.
	if not shcl.upgrade(up_stuck, None, True).current:
		raise SystemExit("left stuck without from_v2: not current")
	# With the line fixed it converts, and the second run leaves it alone.
	up = shcl.upgrade(up_left.replace("8\u3000080", "\"8\u3000080\"").replace("'C:\\'", "'C:\\\\'"), "2.0", True)
	if up.current or up.errors_left or shcl.Document.parse(up.text).error_count() != 0:
		raise SystemExit(f"left fixed: {up.current} {up.errors_left} {up.text!r}")
	if not shcl.upgrade(up.text, "2.0", True).current:
		raise SystemExit("left fixed: the fresh text is not current")
	# upgrade_file writes nothing, no backup either.
	with tempfile.TemporaryDirectory() as ud:
		up_path = os.path.join(ud, "f.shcl")
		with open(up_path, "wb") as uf:
			uf.write(up_left.encode("utf-8"))
		try:
			shcl.upgrade_file(up_path, "2.0", True)
			raise SystemExit("left: wrote")
		except shcl.UpgradeErrorsLeft as e:
			if e.path != up_path or e.lines != [2] or not str(e).endswith(": line(s) 2 would still have an error once converted from 2.x; nothing written"):
				raise SystemExit(f"left: {e.path!r} {e.lines} {e}") from None
		with open(up_path, "rb") as uf:
			if uf.read() != up_left.encode("utf-8"):
				raise SystemExit("left: the file changed")
		if len(os.listdir(ud)) != 1:
			raise SystemExit(f"left: {os.listdir(ud)}")

	test_id("debk7", "a_block_kept_at_the_top_names_this_format_too")
	# The lone stamp comes off, and the block kept above the first field's
	# child named another format, which the fresh text then read as its own
	# (2026102309053667). Since 2026110312163203 the highest line decides,
	# so this file names format 4 and is left alone.
	up_top = "a: 1\n##    Format   3\n##\n## This config file format is SHCL.\n##    Format   4\n   b\n"
	if shcl.format_version(up_top) != 4:
		raise SystemExit(f"kept top: input names {shcl.format_version(up_top)}")
	up = shcl.upgrade(up_top, "2.0", True)
	if not up.current or up.errors_left or up.ambiguous or up.text != up_top:
		raise SystemExit(f"kept top: made over {up.current} {up.errors_left} {up.ambiguous}")
	# set_banner takes the same path.
	up_doc = shcl.Document.parse("a: 1\n##    Format   3\n##\n## This config file format is SHCL.\n##    Format   4\n   b: 2\n")
	up_doc.set_banner(True)
	if shcl.format_version(up_doc.to_canonical()) != 3:
		raise SystemExit(f"kept top: set_banner names {shcl.format_version(up_doc.to_canonical())}")

	test_id("dej5a", "upgrade_keeps_each_line_where_it_was")
	# Blank lines and a raw block on its field's line stay put, so a line
	# number in the old file names the same line in the fresh one
	# (2026102620591101).
	up_lines = "\n\nt:\n\taliases: a, b\n\n\n\nu: ~~~\nraw\n~~~\nw: 2\n"
	for keep_v2 in (True, False):
		up = shcl.upgrade(up_lines, v2_from(keep_v2), True)
		if up.current or up.errors_left:
			raise SystemExit(f"keeps lines {keep_v2}: {up.current} {up.errors_left}")
		if not up.text.startswith("\n\nt:\n\taliases: [a, b]\n\n\n\nu: ~~~\nraw\n~~~\nw: 2\n"):
			raise SystemExit(f"keeps lines {keep_v2}: lines moved: {up.text!r}")
		if not shcl.upgrade(up.text, None, True).current:
			raise SystemExit(f"keeps lines {keep_v2}: a second run made it over again: {up.text!r}")

	test_id("ddmkr", "upgrade_from_v2_rewrites_a_clean_file_that_reads_differently")
	# The caller says it is 2.x, where a,b was an array.
	up = shcl.upgrade("p: a,b\n", "2.0", True)
	if up.current or up.lost != 0 or up.diagnostics:
		raise SystemExit(f"a,b: {up.current} {up.lost} {up.diagnostics}")
	if up.text != f"p: [a, b]\n\n{shcl.GEN_BANNER}":
		raise SystemExit(repr(up.text))
	# Nothing reads differently, so there is nothing to do.
	up = shcl.upgrade("a: 1\nb: x\n", "2.0", True)
	if not up.current or up.text != "a: 1\nb: x\n":
		raise SystemExit(f"same: {up.current} {up.text!r}")

	# Taken out by 2026120908123388: a Format line naming an older format is ignored and kept as typed, so neither upgrade --from nor migrate rewrites it in place, and no H007 is given.
	# test_id("ddqrr", "an_older_format_line_becomes_this_one_in_place")
	# # Nothing else changes, so only the stamp does, and only with from_v2
	# # (2026100717500017).
	# up_old = "port: 80\n##    Format   2\n"
	# up = shcl.upgrade(up_old, "2.0", True)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if up.current or up.format != 2 or up.lost != 0 or up.text != "port: 80\n##    Format   3.0\n":
	# 	raise SystemExit(f"restamp: {up.current} {up.format} {up.lost} {up.text!r}")
	# if not any(d.code == "H007" for d in up.diagnostics):
	# 	raise SystemExit(f"no H007 in {up.diagnostics}")
	# if not shcl.upgrade(up.text, "2.0", True).current:
	# 	raise SystemExit("the restamped text is not current")
	# up = shcl.upgrade(up_old, None, True)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if not up.current or up.text != up_old:
	# 	raise SystemExit(f"without from_v2: {up.current} {up.text!r}")
	# # Indent, trailing blanks, line end and BOM stay as they were.
	# up = shcl.upgrade("\ufeffp: 1\r\n\t##    Format   1  \r\nq: 2", "2.0", True)
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if up.text != "\ufeffp: 1\r\n\t##    Format   3.0  \r\nq: 2":
	# 	raise SystemExit(f"layout: {up.text!r}")



	# # migrate writes its stamp there too, and adds one only to a file with
	# # none (2026100916475300).
	# for up_in, up_want in (
	# 	(up_old, "port: 80\n##    Format   3.0\n"),
	# 	("x: a,b\n##    Format   2\ny: 1\n", "x: [a, b]\n##    Format   3.0\ny: 1\n##    Migrated from SHCL 2.x.\n"),
	# 	("port: 80\n", "port: 80\n##    Format   3.0\n"),
	# ):
	# 	if shcl.migrate(up_in, None).text != up_want:
	# 		raise SystemExit(f"migrate {up_in!r}: {shcl.migrate(up_in, None).text!r}")

	test_id("ddy7v", "a_format_line_at_the_top_goes_when_the_block_goes_on")
	# The block names the format, so the file names one (2026101407100001).
	up = shcl.upgrade("##    Format   2\nname: x\nq: a,b\n", "2.0", True)
	if up.text != f"name: x\nq: [a, b]\n\n{shcl.GEN_BANNER}":
		raise SystemExit(f"upgrade: {up.text!r}")
	top_doc = shcl.Document.parse("##    Format   2\nname: x\n")
	top_n = top_doc.set_banner(True)
	if top_n != 1 or top_doc.to_canonical() != f"name: x\n\n{shcl.GEN_BANNER}":
		raise SystemExit(f"on: {top_n} {top_doc.to_canonical()!r}")
	# Taking the block off leaves the top alone, as does putting one on over
	# a whole block there. beta1's line, since an older format's is ignored (2026120908123388).
	top_doc = shcl.Document.parse("##    Format   3\nname: x\n")
	top_n = top_doc.set_banner(False)
	if top_n != 0 or top_doc.to_canonical() != "##    Format   3.0\nname: x\n":
		raise SystemExit(f"off: {top_n} {top_doc.to_canonical()!r}")
	top_text = f"{shcl.GEN_BANNER}name: x\n"
	top_doc = shcl.Document.parse(top_text)
	top_n = top_doc.set_banner(True)
	if top_n != 0 or top_doc.to_canonical() != f"{top_text}\n{shcl.GEN_BANNER}":
		raise SystemExit(f"top block: {top_n} {top_doc.to_canonical()!r}")

	test_id("dfe3p", "a_stamp_goes_where_a_format_line_goes")
	# The banner calls take a stamp as they take a Format line, and a kept
	# block's stamp names this format too.
	stamp_kept = "##\n## This config file format is SHCL.\n"
	for stamp_in, stamp_on, stamp_gone, stamp_want in (
		("## SHCL format 2.0\nname: x\n", True, 1, f"name: x\n\n{shcl.GEN_BANNER}"),
		("name: x\n## SHCL format 3.0\n", True, 1, f"name: x\n\n{shcl.GEN_BANNER}"),
		("name: x\n## SHCL format 3.0\n", False, 1, "name: x\n## SHCL format 3.0\n"),
		(f"{stamp_kept}## SHCL format 2.0\n##\nname: x\n", True, 0, f"{stamp_kept}## SHCL format 3.0\n##\nname: x\n\n{shcl.GEN_BANNER}"),
	):
		stamp_doc = shcl.Document.parse(stamp_in)
		stamp_n = stamp_doc.set_banner(stamp_on)
		if stamp_n != stamp_gone or stamp_doc.to_canonical() != stamp_want:
			raise SystemExit(f"stamp {stamp_in!r}: {stamp_n} {stamp_doc.to_canonical()!r}")

	test_id("dffsy", "banner_on_agrees_with_a_reload")
	# The save names this format on a Format line the document holds as
	# beta1's, so banner on reads the line the save writes, as a reload
	# does. A misplaced line under a field takes the block above it inside
	# that field, and that block comes off as one above a field does. A
	# beta1 block at the end that the save makes current stays.
	agree_under = "a: 1\nc: 1\n##\n## This config file format is SHCL.\n##    Format   3\n##\n a note\n"
	agree_line = "##    Format   3.0\n"
	agree_owner = "##    Owner    ops\n"
	agree_beta1 = "a: 1\n\n" + shcl.GEN_BANNER.replace(agree_line, "##    Format   3\n" + agree_owner, 1)
	for agree_text, agree_on, agree_gone, agree_want in (
		(agree_under, True, 1, f"a: 1\nc: 1\n\ta note\n\n{shcl.GEN_BANNER}"),
		(agree_under, False, 1, "a: 1\nc: 1\n\ta note\n## SHCL format 3.0\n"),
		(agree_beta1, True, 0, "a: 1\n\n" + shcl.GEN_BANNER.replace(agree_line, agree_line + agree_owner, 1)),
	):
		agree_doc = shcl.Document.parse(agree_text)
		agree_back = shcl.Document.parse(agree_doc.to_canonical())
		for agree_d in (agree_doc, agree_back):
			agree_n = agree_d.set_banner(agree_on)
			if agree_n != agree_gone or agree_d.to_canonical() != agree_want:
				raise SystemExit(f"agree {agree_text!r} {agree_on}: {agree_n} {agree_d.to_canonical()!r}")

	test_id("ddmks", "upgrade_writes_a_fresh_file_with_the_info_block")
	# Dated 2026-09-01, so it's found to be 2.0 rather than 3.0-a37, which
	# reads the comma list too and wrote no `#` block.
	up = shcl.upgrade_dated(up_v2, 1788220800, None, True)
	if up.current or up.ambiguous != 0 or up.lost != 0 or up.format != 2:
		raise SystemExit(f"{up.current} {up.ambiguous} {up.lost} {up.format}")
	if not any(d.code == "E026" for d in up.diagnostics):
		raise SystemExit(f"{up.diagnostics}")
	# 2.x's block goes, links or none, and the one init writes takes its
	# place.
	# Old claim below, wrong since 2026101911300000: the value is the text
	# 2.x read, with the backslash pairs resolved. Don't uncomment.
	# up_want = f"name: 'say \\\"hi\\\"'\ntags: [a, b]\n\n{shcl.GEN_BANNER}"
	up_want = f"name: 'say \"hi\"'\ntags: [a, b]\n\n{shcl.GEN_BANNER}"
	if up.text != up_want:
		raise SystemExit(f"got {up.text!r}\nwant {up_want!r}")
	if not shcl.upgrade(up.text, None, True).current:
		raise SystemExit("the fresh text is not current")

	# 2026-09-01, an mtime that leaves 2.0 the newest format. Without it, a
	# text with no tells reads as this format, which leaves its errors as
	# typed (2026111908444554).
	up_sep1 = 1788220800

	test_id("ddmkt", "upgrade_refuses_text_that_reads_two_ways")
	up_amb = "a: x,y\nb: \"q\n"
	up = shcl.upgrade_dated(up_amb, up_sep1, None, True)
	if up.current or up.ambiguous != 1 or up.text != up_amb:
		raise SystemExit(f"{up.current} {up.ambiguous} {up.text!r}")
	up = shcl.upgrade(up_amb, "2.0", True)
	if up.ambiguous != 0 or not up.text.startswith("a: [x, y]\nb: '\"q'\n\n##\n"):
		raise SystemExit(f"from_v2: {up.ambiguous} {up.text!r}")

	test_id("dfshy", "a_comma_that_cuts_a_pair_in_2_waits_for_a_look")
	# 2.x split these at the comma, but nobody meant half a pair, so with or
	# without from nothing is written (2026111016205702).
	for up_cut in (
		"query: `select a, b from t`\n",
		"k: sma(close, 10)\n",
		"k: f[a, b]\n",
		"k: {a, b}\n",
		"k: f(a, \"b\", c)\n",
		# With from, the lines around it aren't rewritten either.
		"a: x,y\nk: sma(close, 10)\n",
	):
		up = shcl.upgrade(up_cut, "2.0", True)
		if up.current or up.ambiguous != 1 or up.text != up_cut:
			raise SystemExit(f"{up_cut!r} from 2.x: {up.current} {up.ambiguous} {up.text!r}")
		# Without, one that loads clean now is left as a good file.
		up = shcl.upgrade_dated(up_cut, up_sep1, None, True)
		if not (up.current or up.ambiguous >= 1) or up.text != up_cut:
			raise SystemExit(f"{up_cut!r} unsaid: {up.current} {up.ambiguous} {up.text!r}")
		m = shcl.migrate_unstamped(up_cut, "2.0")
		if m.ambiguous != 1 or not m.unfinished or m.text != up_cut:
			raise SystemExit(f"{up_cut!r} migrated: {m.ambiguous} {m.unfinished} {m.text!r}")
	# Whole pairs on each side, or no pair at all, split as 2.x read them.
	for up_cut in ("k: `a`, `b`\n", "k: f(a), g(b)\n", "k: a), (b\n", "k: it`s, b\n"):
		m = shcl.migrate_unstamped(up_cut, "2.0")
		if m.ambiguous != 0 or not m.text.startswith('k: ["'):
			raise SystemExit(f"{up_cut!r}: {m.ambiguous} {m.text!r}")
		n = len(shcl.Document.parse(m.text).read_string_array("k").value)
		if n != 2:
			raise SystemExit(f"{up_cut!r}: {n} elements in {m.text!r}")

	test_id("dfsj9", "a_load_converts_around_a_comma_that_cuts_a_pair")
	# A load that converts keeps the rest of the file converted and that line
	# as typed, since nothing is written (2026111016205702).
	with tempfile.TemporaryDirectory() as cut_dir:
		cut_file = os.path.join(cut_dir, "f.shcl")
		with open(cut_file, "w", encoding="utf-8") as fh:
			fh.write("a: x,y\nk: sma(close, 10)\n")
		cut_doc = shcl.Document.load_file_opts(cut_file, shcl.Strictness.Standard, shcl.LoadOptions(migrate=True, from_="2.0"))[0]
		if cut_doc.read_string_array("a").value != ["x", "y"]:
			raise SystemExit(f"a: {cut_doc.read_string_array('a').value!r}")
		# Kept as typed, which these rules refuse.
		if not any(d.code == "E026" and d.line == 2 for d in cut_doc.diagnostics()):
			raise SystemExit(f"no E026 on line 2: {cut_doc.diagnostics()!r}")

	test_id("ddmkv", "backup_name_puts_the_tag_before_the_extension")
	for up_file, up_format, up_want in (
		("f.shcl", 2, f"f{up_tag}.shcl"),
		("a/b.c.shcl", 2, f"a/b.c{up_tag}.shcl"),
		(".shclrc", 2, f".shclrc{up_tag}"),
		("d.x/f", 2, f"d.x/f{up_tag}"),
		("f.shcl", 3, "f_backup_20261004-001500_format-v3.shcl"),
	):
		if shcl.backup_file_name(up_file, up_format) != up_want:
			raise SystemExit(f"{up_file}: {shcl.backup_file_name(up_file, up_format)!r}")

	test_id("ddmkw", "upgrade_file_backs_up_then_rewrites")
	with tempfile.TemporaryDirectory() as ud:
		up_path = os.path.join(ud, "f.shcl")
		with open(up_path, "wb") as uf:
			uf.write(up_v2.encode("utf-8"))
		if os.name == "posix":
			# codeql[py/overly-permissive-file] a fixture mode the test reads back
			os.chmod(up_path, 0o640)
		up = shcl.upgrade_file(up_path, None, True)
		up_backup = os.path.join(ud, f"f{up_tag}.shcl")
		if up.backup != up_backup:
			raise SystemExit(f"backup {up.backup!r}")
		with open(up_backup, "rb") as uf:
			if uf.read() != up_v2.encode("utf-8"):
				raise SystemExit("the backup is not the original")
		with open(up_path, "rb") as uf:
			if uf.read() != up.text.encode("utf-8"):
				raise SystemExit("the file is not the fresh text")
		if os.name == "posix" and stat.S_IMODE(os.stat(up_backup).st_mode) != 0o640:
			raise SystemExit(f"mode {stat.S_IMODE(os.stat(up_backup).st_mode):o}")
		# The second start finds a current file and writes nothing.
		up = shcl.upgrade_file(up_path, None, True)
		if not up.current or up.backup != "" or len(os.listdir(ud)) != 2:
			raise SystemExit(f"again: {up.current} {up.backup!r} {os.listdir(ud)}")

	test_id("ddmkx", "upgrade_file_never_writes_over_a_backup")
	with tempfile.TemporaryDirectory() as ud:
		up_path = os.path.join(ud, "f.shcl")
		with open(up_path, "wb") as uf:
			uf.write(up_v2.encode("utf-8"))
		up_backup = os.path.join(ud, f"f{up_tag}.shcl")
		with open(up_backup, "wb") as uf:
			uf.write(b"x\n")
		try:
			shcl.upgrade_file(up_path, None, True)
			raise SystemExit("taken: wrote")
		except shcl.UpgradeBackupTaken as e:
			if e.name != up_backup:
				raise SystemExit(f"taken: {e.name!r}") from None
		with open(up_path, "rb") as uf:
			if uf.read() != up_v2.encode("utf-8"):
				raise SystemExit("taken: the file changed")
		with open(up_backup, "rb") as uf:
			if uf.read() != b"x\n":
				raise SystemExit("taken: the backup changed")
		# Nothing at the path, and text that reads two ways, write nothing.
		try:
			shcl.upgrade_file(os.path.join(ud, "none.shcl"), None, True)
			raise SystemExit("none: no error")
		except shcl.UpgradeNotFound:
			pass
		up_amb_path = os.path.join(ud, "amb.shcl")
		with open(up_amb_path, "wb") as uf:
			uf.write(b"a: x,y\nb: \"q\n")
		os.utime(up_amb_path, (up_sep1, up_sep1))
		try:
			shcl.upgrade_file(up_amb_path, None, True)
			raise SystemExit("amb: no error")
		except shcl.UpgradeAmbiguous as e:
			if e.count != 1:
				raise SystemExit(f"amb: count {e.count}") from None
		if len(os.listdir(ud)) != 3:
			raise SystemExit(f"left {os.listdir(ud)}")

	test_id("dffxc", "upgrade_can_leave_the_info_block_off")
	# Without the info block, upgrade ends the text with the stamp, and an old
	# block comes off as set_banner(False) takes it. The text is current on
	# the next run, with from_v2 or without (2026111814503025).
	for ub_text, ub_v2, ub_want in (
		(up_v2, False, "name: 'say \"hi\"'\ntags: [a, b]\n## SHCL format 3.0\n"),
		("p: a,b\n", True, "p: [a, b]\n## SHCL format 3.0\n"),
		("a: 1\r\nb: \"q\r\n", False, "a: 1\r\nb: '\"q'\r\n## SHCL format 3.0\r\n"),
	):
		up = shcl.upgrade_dated(ub_text, up_sep1, v2_from(ub_v2), False)
		if up.current or up.text != ub_want:
			raise SystemExit(f"no block {ub_text!r}: {up.current} {up.text!r}")
		if not shcl.upgrade(up.text, None, False).current or not shcl.upgrade(up.text, "2.0", False).current:
			raise SystemExit(f"no block {ub_text!r}: not current on the next run")
		# With the block, for the same file.
		if "## This config file format is SHCL." not in shcl.upgrade_dated(ub_text, up_sep1, v2_from(ub_v2), True).text:
			raise SystemExit(f"no block {ub_text!r}: none with it")
	# upgrade_file writes the same text, and keeps the original.
	with tempfile.TemporaryDirectory() as ud:
		up_path = os.path.join(ud, "f.shcl")
		with open(up_path, "wb") as uf:
			uf.write(up_v2.encode("utf-8"))
		up = shcl.upgrade_file(up_path, None, False)
		with open(up_path, encoding="utf-8", newline="") as uf:
			ub_got = uf.read()
		with open(up.backup, encoding="utf-8", newline="") as uf:
			ub_old = uf.read()
		if ub_got != shcl.upgrade(up_v2, None, False).text or ub_old != up_v2:
			raise SystemExit(f"no block file: {ub_got!r}, backup {ub_old!r}")
		if not shcl.upgrade_file(up_path, None, False).current:
			raise SystemExit("no block file: not current on the next run")

	test_id("de4bc", "write_backup_refuses_a_swapped_file_and_text")
	# The file and its text are both strings, and swapped they wrote a backup
	# named after the text and returned its name (2026101807501110).
	with tempfile.TemporaryDirectory() as ud:
		up_path = os.path.join(ud, "f.shcl")
		# Read as a path the text names a spot in ud, so a backup made of it
		# would show there.
		up_text = ud + "/port: 80\nhost: x\n"
		try:
			got = shcl.write_backup(up_text, up_path, 3)
			raise SystemExit(f"swapped: wrote {got!r}")
		except shcl.UpgradeNotFound as e:
			if e.path != up_text:
				raise SystemExit(f"swapped: {e.path!r}") from None
		except shcl.UpgradeError:
			# A newline is no part of a windows name, so the create refuses it there.
			if os.name != "nt":
				raise
		if os.listdir(ud):
			raise SystemExit(f"swapped: left {os.listdir(ud)}")
		up_sub = os.path.join(ud, "d")
		os.mkdir(up_sub)
		try:
			shcl.write_backup(up_sub, "x: 1\n", 3)
			raise SystemExit("directory: wrote")
		except shcl.UpgradeFailed as e:
			if e.status != shcl.WriteStatus.IsDirectory:
				raise SystemExit(f"directory: {e.status}") from None
		if os.listdir(ud) != ["d"]:
			raise SystemExit(f"directory: left {os.listdir(ud)}")

	test_id("dekj7", "a_save_over_a_file_changed_since_the_load_is_refused")
	# A save over the file a load read refuses when another program changed it
	# since, writes nothing, and writes with force. A save over a file the
	# document never read, a parse's included, is refused the same way, and
	# nothing at the path is written (2026102910482342, 2026110613470307,
	# 2026110907535001).
	with tempfile.TemporaryDirectory() as cd:
		def cread(p):
			with open(p, encoding="utf-8", newline="") as fh:
				return fh.read()

		def cwrite(p, t):
			with open(p, "w", encoding="utf-8", newline="") as fh:
				fh.write(t)

		def refused(what, call, p):
			try:
				call()
			except shcl.SaveChanged as e:
				if e.path != p:
					raise SystemExit(f"{what}: path {e.path!r}") from None
				return str(e)
			raise SystemExit(f"{what}: saved")

		def same(what, got, want):
			if got != want:
				raise SystemExit(f"{what}: {got!r}, want {want!r}")

		force = shcl.SaveOptions(force=True)
		cf = os.path.join(cd, "f.shcl")
		cwrite(cf, "a: 1\n")
		cdoc, _ = shcl.Document.load_file(cf)
		cdoc.set_int("a", 2)
		cwrite(cf, "a: 9\n")
		refused("plain", lambda: cdoc.save_file(cf), cf)
		refused("lossy", lambda: cdoc.save_file_lossy(cf), cf)
		same("left", cread(cf), "a: 9\n")
		same("message", refused("plain", lambda: cdoc.save_file(cf), cf), f"{cf}: refusing to save: what's there isn't what this document read or wrote; nothing written, and force writes over it")
		same("force", cdoc.save_file_with(cf, force), False)
		same("forced", cread(cf), "a: 2\n## SHCL format 3.0\n")
		# The next save is checked against what that one wrote.
		cdoc.set_int("a", 3)
		cdoc.save_file(cf)
		same("next", cread(cf), "a: 3\n## SHCL format 3.0\n")
		# The same bytes written again are no change.
		cwrite(cf, "a: 3\n## SHCL format 3.0\n")
		cdoc.save_file(cf)

		# The line-keeping save, and a link to the file, are checked too.
		cwrite(cf, "a: 1 # one\n")
		ckept, _ = shcl.Document.load_file_keep_lines(cf, shcl.Strictness.Standard)
		ckept.set_int("a", 2)
		cwrite(cf, "a: 9 # nine\n")
		refused("kept", lambda: ckept.save_file_keep_lines(cf), cf)
		if os.name != "nt":
			clink = os.path.join(cd, "link.shcl")
			os.symlink(cf, clink)
			refused("link", lambda: ckept.save_file_keep_lines(clink), clink)
		same("kept left", cread(cf), "a: 9 # nine\n")
		same("kept force", ckept.save_file_with(cf, shcl.SaveOptions(keep_lines=True, force=True)), True)
		same("kept forced", cread(cf), "a: 2 # one\n## SHCL format 3.0\n")

		# Nothing at the path is no bytes to lose, so a file gone since the
		# load is written back, and a save-as to a new name is written, as an
		# editor writes them (2026110907535001). A file made where none was is
		# a change.
		cgone, _ = shcl.Document.load_file(cf)
		cgone.set_int("a", 4)
		os.remove(cf)
		cgone.save_file(cf)
		same("gone", cread(cf), "a: 4  # one\n## SHCL format 3.0\n")
		crenamed = os.path.join(cd, "renamed.shcl")
		cgone.save_file(crenamed)
		same("renamed", cread(crenamed), "a: 4  # one\n## SHCL format 3.0\n")
		cn = os.path.join(cd, "new.shcl")
		cfresh, cst = shcl.Document.load_file(cn)
		same("new status", cst, shcl.FileStatus.NotFound)
		cfresh.set_int("a", 1)
		cwrite(cn, "b: 2\n")
		refused("made", lambda: cfresh.save_file(cn), cn)
		same("made left", cread(cn), "b: 2\n")
		os.remove(cn)
		cfresh.save_file(cn)
		same("created", cread(cn), "a: 1\n## SHCL format 3.0\n")

		# A file the document never read is checked too: a save-as over it is
		# refused, and force writes it. The load's file still is.
		cother = os.path.join(cd, "other.shcl")
		cwrite(cother, "z: 0\n")
		refused("other", lambda: cgone.save_file(cother), cother)
		same("other left", cread(cother), "z: 0\n")
		same("other force", cgone.save_file_with(cother, force), False)
		cgone.save_file(cother)
		cwrite(cf, "a: 8\n")
		refused("still", lambda: cgone.save_file(cf), cf)
		same("still left", cread(cf), "a: 8\n")
		# A parse read no file, so it writes only where nothing is, or over
		# what it wrote itself.
		cparsed = shcl.Document.parse("a: 5\n")
		refused("parsed", lambda: cparsed.save_file(cother), cother)
		same("parsed force", cparsed.save_file_with(cother, force), False)
		same("parsed", cread(cother), "a: 5\n## SHCL format 3.0\n")
		os.remove(cf)
		cparsed.save_file(cf)
		cparsed.save_file(cf)
		same("parsed new", cread(cf), "a: 5\n## SHCL format 3.0\n")

	test_id("detpp", "a_changed_check_knows_its_file_by_any_spelling")
	# One file gives one answer however its path is spelled: bare, `./`,
	# absolute, through a link, in a folder made after the load, through `..`
	# under a folder made after it, or by another hard link. The check reads
	# the bytes at the save path, so a file the document never read, such as
	# the same name from another working folder, is refused too. A FIFO
	# swapped in gets the write's own refusal rather than a wait, and a file
	# the check can't read is a change. Nothing at the path is no change, so a
	# file gone since the load is written back (2026110312163201,
	# 2026110312163202, 2026110613470307, 2026110907535001).
	with tempfile.TemporaryDirectory() as sd:
		def sread(p):
			with open(p, encoding="utf-8", newline="") as fh:
				return fh.read()

		def swrite(p, t):
			with open(p, "w", encoding="utf-8", newline="") as fh:
				fh.write(t)

		def srefused(what, call, p):
			try:
				call()
			except shcl.SaveChanged as e:
				if e.path != p:
					raise SystemExit(f"{what}: path {e.path!r}") from None
				return
			raise SystemExit(f"{what}: saved")

		def ssame(what, got, want):
			if got != want:
				raise SystemExit(f"{what}: {got!r}, want {want!r}")

		def sabs(name):
			return os.path.join(sd, name)

		sback = os.getcwd()
		os.chdir(sd)
		try:
			os.mkdir("sub")
			# A bare name, gone since the load, is written back, since nothing
			# there is no bytes to lose (2026110907535001).
			swrite("i.shcl", "a: 1\n")
			sgone, _ = shcl.Document.load_file("i.shcl")
			os.remove("i.shcl")
			sgone.save_file("./i.shcl")
			ssame("bare gone", sread("i.shcl"), "a: 1\n## SHCL format 3.0\n")

			# A bare name made where the load found nothing, by any spelling.
			sfresh, st = shcl.Document.load_file("h.shcl")
			ssame("bare new status", st, shcl.FileStatus.NotFound)
			sfresh.set_int("a", 1)
			swrite("h.shcl", "b: 2\n")
			srefused("bare new", lambda: sfresh.save_file("h.shcl"), "h.shcl")
			srefused("dot new", lambda: sfresh.save_file("./h.shcl"), "./h.shcl")
			srefused("abs new", lambda: sfresh.save_file(sabs("h.shcl")), sabs("h.shcl"))
			ssame("bare new left", sread("h.shcl"), "b: 2\n")

			# Relative at the load, absolute at the save, and the other way.
			swrite("sub/l.shcl", "a: 1\n")
			srel, _ = shcl.Document.load_file("sub/l.shcl")
			sfull, _ = shcl.Document.load_file(sabs("sub/l.shcl"))
			swrite("sub/l.shcl", "a: 9\n")
			srefused("rel then abs", lambda: srel.save_file(sabs("sub/l.shcl")), sabs("sub/l.shcl"))
			srefused("abs then rel", lambda: sfull.save_file("sub/l.shcl"), "sub/l.shcl")
			ssame("rel left", sread("sub/l.shcl"), "a: 9\n")

			# A folder made after the load.
			slater, st = shcl.Document.load_file("new/n.shcl")
			ssame("new folder status", st, shcl.FileStatus.NotFound)
			os.mkdir("new")
			swrite("new/n.shcl", "b: 2\n")
			srefused("new folder", lambda: slater.save_file(sabs("new/n.shcl")), sabs("new/n.shcl"))
			ssame("new folder left", sread("new/n.shcl"), "b: 2\n")

			# Through a link to the folder, with nothing there at the load.
			if os.name != "nt":
				os.symlink("sub", "ln")
				slinked, _ = shcl.Document.load_file("ln/k.shcl")
				swrite("sub/k.shcl", "b: 2\n")
				srefused("link", lambda: slinked.save_file("sub/k.shcl"), "sub/k.shcl")
				ssame("link left", sread("sub/k.shcl"), "b: 2\n")

			# The same name from another working folder is another file, one
			# the document never read, so a save over it is refused.
			swrite("m.shcl", "a: 1\n")
			smoved, _ = shcl.Document.load_file("m.shcl")
			os.chdir("sub")
			swrite("m.shcl", "z: 0\n")
			srefused("moved", lambda: smoved.save_file("m.shcl"), "m.shcl")
			ssame("moved left", sread("m.shcl"), "z: 0\n")
			os.chdir(sd)

			# `.` and a doubled separator under a folder made after the load
			# name no other file (2026110314240418, on Windows too since
			# 2026110408432594).
			sdotted, _ = shcl.Document.load_file("dn/./d.shcl")
			os.mkdir("dn")
			swrite("dn/d.shcl", "b: 2\n")
			srefused("dot under a new folder", lambda: sdotted.save_file("dn/d.shcl"), "dn/d.shcl")
			sdoubled, _ = shcl.Document.load_file("dd//d.shcl")
			os.mkdir("dd")
			swrite("dd/d.shcl", "b: 2\n")
			srefused("doubled under a new folder", lambda: sdoubled.save_file(sabs("dd/d.shcl")), sabs("dd/d.shcl"))
			ssame("dotted left", sread("dn/d.shcl") + sread("dd/d.shcl"), "b: 2\nb: 2\n")

			if os.name != "nt":
				# A missing folder named with `..` is refused, as the kernel
				# refuses it, rather than canceled as text. Windows cancels it
				# itself.
				sthrough, _ = shcl.Document.load_file("q2.shcl")
				try:
					sthrough.save_file("nodir/../q.shcl")
					raise SystemExit("missing folder: saved")
				except shcl.SaveFailed:
					pass
				ssame("missing folder left", os.path.exists("q.shcl"), False)
				# Loaded through it while it's missing, saved through it once
				# another program made the folder and the file.
				supthrough, st = shcl.Document.load_file("nodir/../q.shcl")
				ssame("up through status", st, shcl.FileStatus.NotFound)
				os.mkdir("nodir")
				swrite("q.shcl", "b: 2\n")
				srefused("up through", lambda: supthrough.save_file("nodir/../q.shcl"), "nodir/../q.shcl")
				ssame("up through left", sread("q.shcl"), "b: 2\n")
				# 2 hard links are 2 paths to one set of bytes.
				swrite("h1.shcl", "a: 1\n")
				os.link("h1.shcl", "h2.shcl")
				shard, _ = shcl.Document.load_file("h1.shcl")
				swrite("h2.shcl", "a: 9\n")
				srefused("hard link", lambda: shard.save_file("h1.shcl"), "h1.shcl")
				ssame("hard link left", sread("h1.shcl"), "a: 9\n")

			if hasattr(os, "mkfifo"):
				# A FIFO swapped in is refused as the write refuses it, with no
				# wait.
				swrite("f.shcl", "a: 1\n")
				sfifo, _ = shcl.Document.load_file("./f.shcl")
				os.remove("f.shcl")
				os.mkfifo("f.shcl")
				try:
					sfifo.save_file("./f.shcl")
					raise SystemExit("fifo: saved")
				except shcl.SaveFailed as e:
					ssame("fifo", e.status, shcl.WriteStatus.NotRegular)

				# A file the check can't read, since another program wrote it
				# and took the read bit off, is a change. Root reads it anyway,
				# so it's only asked where the read fails.
				swrite("p.shcl", "a: 1\n")
				sshut, _ = shcl.Document.load_file("./p.shcl")
				swrite("p.shcl", "a: 9\n")
				os.chmod("p.shcl", 0o200)
				try:
					with open("p.shcl", "rb"):
						shut_reads = True
				except OSError:
					shut_reads = False
				if not shut_reads:
					srefused("unreadable", lambda: sshut.save_file("./p.shcl"), "./p.shcl")
				os.chmod("p.shcl", 0o600)
				ssame("unreadable left", sread("p.shcl"), "a: 9\n")
		finally:
			os.chdir(sback)

	test_id("dekm6", "a_create_only_save_refuses_a_file_already_there")
	# A create-only save refuses a file that's there, and only one of several
	# saves at once makes it. A new file takes the mode asked for, whatever the
	# umask, and one already there keeps its own (2026102910482343).
	with tempfile.TemporaryDirectory() as xd:
		def xread(p):
			with open(p, encoding="utf-8", newline="") as fh:
				return fh.read()

		def xsame(what, got, want):
			if got != want:
				raise SystemExit(f"{what}: {got!r}, want {want!r}")

		def xrefused(what, call, p):
			try:
				call()
			except shcl.SaveExists as e:
				if e.path != p:
					raise SystemExit(f"{what}: path {e.path!r}") from None
				return str(e)
			raise SystemExit(f"{what}: saved")

		create = shcl.SaveOptions(create=True)
		xf = os.path.join(xd, "f.shcl")
		xdoc = shcl.Document.parse("a: 1\n")
		xsame("made", xdoc.save_file_with(xf, create), False)
		xsame("made text", xread(xf), "a: 1\n## SHCL format 3.0\n")
		xdoc.set_int("a", 2)
		xsame("message", xrefused("there", lambda: xdoc.save_file_with(xf, create), xf),
			f"{xf}: refusing to save: a file is already there, but create asks for a new one; nothing written")
		# force is the changed check's override, not this one's.
		xrefused("forced", lambda: xdoc.save_file_with(xf, shcl.SaveOptions(create=True, force=True)), xf)
		xsame("left", xread(xf), "a: 1\n## SHCL format 3.0\n")

		# A load that found nothing, and another program made the file since.
		xn = os.path.join(xd, "n.shcl")
		xfresh, _ = shcl.Document.load_file(xn)
		xfresh.set_int("a", 1)
		with open(xn, "w", encoding="utf-8", newline="") as fh:
			fh.write("b: 2\n")
		xrefused("made since", lambda: xfresh.save_file_with(xn, create), xn)
		xsame("made since left", xread(xn), "b: 2\n")
		# Windows makes a link only with developer mode or the right to, so the
		# link rows skip there without it (2026110408432594).
		xlink = os.path.join(xd, "link.shcl")
		try:
			os.symlink(xn, xlink)
			xlinked = True
		except OSError:
			if os.name != "nt":
				raise
			xlinked = False
			print("conformance: dekm6 link rows skipped (no symlink)")
		if xlinked:
			xrefused("link", lambda: xfresh.save_file_with(xlink, create), xlink)
			# A link to nowhere is something at the path, so where it points
			# isn't made (2026110312163207).
			xdangling = os.path.join(xd, "dangling.shcl")
			xnowhere = os.path.join(xd, "nowhere.shcl")
			os.symlink(xnowhere, xdangling)
			xrefused("link to nowhere", lambda: xfresh.save_file_with(xdangling, create), xdangling)
			xsame("link to nowhere made", os.path.lexists(xnowhere), False)

		# Several saves at once: one makes the file and the rest are told it's there.
		import threading
		xrace = os.path.join(xd, "race.shcl")
		xgate = threading.Barrier(8)
		xgot: list[str] = []

		def xsave(i):
			d = shcl.Document.parse(f"n: {i}\n")
			xgate.wait()
			try:
				d.save_file_with(xrace, create)
				xgot.append("ok")
			except shcl.SaveExists:
				xgot.append("exists")
		xthreads = [threading.Thread(target=xsave, args=(i,)) for i in range(8)]
		for t in xthreads:
			t.start()
		for t in xthreads:
			t.join()
		xsame("race", sorted(xgot), ["exists"] * 7 + ["ok"])
		xsame("race text", xread(xrace).startswith("n: "), True)

		if os.name != "nt":
			def xmode(p):
				return stat.S_IMODE(os.stat(p).st_mode)
			for name, want in (("m1.shcl", 0o600), ("m2.shcl", 0o604), ("m3.shcl", 0o666)):
				mp = os.path.join(xd, name)
				xsame(name, xdoc.save_file_with(mp, shcl.SaveOptions(create=True, mode=want)), False)
				xsame(name + " mode", oct(xmode(mp)), oct(want))
			# Only the permission bits; a plain save takes them too.
			mp = os.path.join(xd, "m4.shcl")
			xdoc.save_file_with(mp, shcl.SaveOptions(mode=0o4640))
			xsame("m4 mode", oct(xmode(mp)), oct(0o640))
			# A file already there keeps its own.
			# codeql[py/overly-permissive-file] a fixture mode the test reads back
			os.chmod(mp, 0o644)
			xdoc.save_file_with(mp, shcl.SaveOptions(mode=0o600))
			xsame("kept mode", oct(xmode(mp)), oct(0o644))

	test_id("dg0qt", "a_create_only_save_that_loses_the_race_is_told_the_file_is_there")
	# A create-only save that loses the race to make its file, at each place the loser can meet the winner's file: another save makes it right after this one's create check, so this one meets it at the changed check, or with force at the write's own check. Every row is Exists, with the winner's file left as it was (2026113010332686). Same rows in every runner.
	with tempfile.TemporaryDirectory() as rd:
		def rread(p):
			with open(p, encoding="utf-8", newline="") as fh:
				return fh.read()

		def rsame(what, got, want):
			if got != want:
				raise SystemExit(f"{what}: {got!r}, want {want!r}")

		def rrefused(what, call, p):
			try:
				call()
			except shcl.SaveExists as e:
				if e.path != p:
					raise SystemExit(f"{what}: path {e.path!r}") from None
				return
			except shcl.SaveError as e:
				raise SystemExit(f"{what}: {e}, want SaveExists") from None
			raise SystemExit(f"{what}: saved")

		def rplant(text):
			def write(p):
				with open(p, "w", encoding="utf-8", newline="") as fh:
					fh.write(text)
			shcl._after_create_check = write

		rhook = shcl._after_create_check
		rcreate = shcl.SaveOptions(create=True)
		try:
			# Bytes this document never saw: the changed check is where it meets them.
			for name, opts in (
				("plain.shcl", rcreate),
				("forced.shcl", shcl.SaveOptions(create=True, force=True)),
				("kept.shcl", shcl.SaveOptions(create=True, keep_lines=True, lossy=True)),
			):
				rp = os.path.join(rd, name)
				rdoc = shcl.Document.parse_keep_lines("a: 1\n", shcl.Strictness.Standard)
				rplant("b: 2\n")
				rrefused(name, lambda d=rdoc, p=rp, o=opts: d.save_file_with(p, o), rp)
				rsame(name + " left", rread(rp), "b: 2\n")

			# The bytes this document loaded, from a file removed since: the changed check passes, and the write's own check meets them.
			rp = os.path.join(rd, "seen.shcl")
			with open(rp, "w", encoding="utf-8", newline="") as fh:
				fh.write("a: 1\n")
			rseen, _ = shcl.Document.load_file(rp)
			os.remove(rp)
			rplant("a: 1\n")
			rrefused("seen", lambda: rseen.save_file_with(rp, rcreate), rp)
			rsame("seen left", rread(rp), "a: 1\n")

			# A link to nowhere is something at the path too.
			if os.name != "nt":
				rdangling = os.path.join(rd, "dangling.shcl")
				rnowhere = os.path.join(rd, "nowhere.shcl")
				shcl._after_create_check = lambda p: os.symlink(rnowhere, p)
				rrefused("link to nowhere", lambda: shcl.Document.parse("a: 1\n").save_file_with(rdangling, rcreate), rdangling)
				rsame("link to nowhere made", os.path.lexists(rnowhere), False)

			# The control: with nothing made, the same save writes.
			shcl._after_create_check = rhook
			rsame("alone", shcl.Document.parse("a: 1\n").save_file_with(os.path.join(rd, "alone.shcl"), rcreate), False)
		finally:
			shcl._after_create_check = rhook

	test_id("dgynh", "a_save_that_found_no_file_does_not_replace_one")
	# A save whose changed check found no file only makes a new one: the file another save makes right after the check stays as it is, and the save is Changed. The write's own look used to take it for one to replace (2026122118092602). Same rows in every runner.
	with tempfile.TemporaryDirectory() as fnd:
		def fnput(p, text):
			with open(p, "w", encoding="utf-8", newline="") as fh:
				fh.write(text)

		def fnhas(what, p, want):
			with open(p, encoding="utf-8", newline="") as fh:
				got = fh.read()
			if got != want:
				raise SystemExit(f"{what}: {got!r}, want {want!r}")

		def fnchanged(what, call, p):
			try:
				call()
			except shcl.SaveChanged as e:
				if e.path != p:
					raise SystemExit(f"{what}: path {e.path!r}") from None
				return
			except shcl.SaveError as e:
				raise SystemExit(f"{what}: {e}, want SaveChanged") from None
			raise SystemExit(f"{what}: saved")

		fnhook = shcl._after_create_check
		try:
			for name, opts in (("plain.shcl", shcl.SaveOptions()), ("kept.shcl", shcl.SaveOptions(keep_lines=True, lossy=True))):
				fnp = os.path.join(fnd, name)
				fndoc = shcl.Document.parse_keep_lines("a: 1\n", shcl.Strictness.Standard)
				shcl._after_create_check = lambda p: fnput(p, "b: 2\n")
				fnchanged(name, lambda d=fndoc, p=fnp, o=opts: d.save_file_with(p, o), fnp)
				fnhas(name, fnp, "b: 2\n")

			# A file removed since the load and back again, with the bytes it had.
			fnp = os.path.join(fnd, "back.shcl")
			fnput(fnp, "a: 1\n")
			fnback, _ = shcl.Document.load_file(fnp)
			os.remove(fnp)
			shcl._after_create_check = lambda p: fnput(p, "a: 1\n")
			fnchanged("back", lambda: fnback.save_file(fnp), fnp)
			fnhas("back", fnp, "a: 1\n")

			# Through a link to nowhere, which a plain save makes the file for.
			if os.name != "nt":
				fnlink, fnto = os.path.join(fnd, "link.shcl"), os.path.join(fnd, "to.shcl")
				os.symlink(fnto, fnlink)
				fndoc = shcl.Document.parse("a: 1\n")
				shcl._after_create_check = lambda p: fnput(p, "b: 2\n")
				fnchanged("link", lambda: fndoc.save_file(fnlink), fnlink)
				fnhas("link", fnto, "b: 2\n")
				shcl._after_create_check = fnhook
				os.remove(fnto)
				fndoc.save_file(fnlink)
				fnhas("link", fnto, "a: 1\n" + shcl.STAMP_LINE + "\n")

			# The control: with nothing made, the same save writes.
			shcl._after_create_check = fnhook
			shcl.Document.parse("a: 1\n").save_file(os.path.join(fnd, "alone.shcl"))
		finally:
			shcl._after_create_check = fnhook

	test_id("dekvv", "a_newer_format_document_saves_nowhere")
	# A document from a newer format reads and edits as usual, and every save
	# of it is refused with nothing written, whatever the options, before any
	# other check. The same reading as H006 decides, and a merge takes a newer
	# layer's (2026102910482344).
	with tempfile.TemporaryDirectory() as nd:
		def nread(p):
			with open(p, encoding="utf-8", newline="") as fh:
				return fh.read()

		def nsame(what, got, want):
			if got != want:
				raise SystemExit(f"{what}: {got!r}, want {want!r}")

		def nrefused(what, call, p):
			try:
				call()
			except shcl.SaveTooNew as e:
				if e.path != p:
					raise SystemExit(f"{what}: path {e.path!r}") from None
				return str(e)
			raise SystemExit(f"{what}: saved")

		newer = "a: 1\n\n##    Format   4\n"
		nf = os.path.join(nd, "f.shcl")
		with open(nf, "w", encoding="utf-8", newline="") as fh:
			fh.write(newer)
		ndoc, _ = shcl.Document.load_file(nf)
		nsame("newer", ndoc.newer_format(), True)
		nsame("hint", any(d.code == "H006" for d in ndoc.diagnostics()), True)
		nsame("read", ndoc.get_int("a"), 1)
		nsame("set", ndoc.set_int("a", 2), shcl.SetStatus.Ok)
		nsame("read after", ndoc.get_int("a"), 2)
		nsame("message", nrefused("save", lambda: ndoc.save_file(nf), nf),
			f"{nf}: refusing to save: the document has lines from a newer format than this reader's; nothing written")
		nrefused("lossy", lambda: ndoc.save_file_lossy(nf), nf)
		nrefused("keep", lambda: ndoc.save_file_keep_lines(nf), nf)
		# No option overrides it, and it comes before create's check.
		nall = shcl.SaveOptions(lossy=True, keep_lines=True, force=True, create=True, mode=0o600, banner=True)
		nrefused("all", lambda: ndoc.save_file_with(nf, nall), nf)
		nsame("left", nread(nf), newer)
		# Anywhere else too, and nothing is made there.
		nother = os.path.join(nd, "other.shcl")
		nrefused("other", lambda: ndoc.save_file(nother), nother)
		nsame("none made", os.path.exists(nother), False)

		# A parse reads the text the same way.
		nparsed = shcl.Document.parse(newer)
		nsame("parsed", nparsed.newer_format(), True)
		nrefused("parsed save", lambda: nparsed.save_file(nother), nother)
		# This format, an older one, none, a damaged line, and one in a raw
		# body save as before.
		for text in ("a: 1\n##    Format   3\n", "a: 1\n##    Format   2\n", "a: 1\n",
				"a: 1\n##    Format   4x\n", "note:\n\t```\n##    Format   4\n\t```\n"):
			d = shcl.Document.parse(text)
			nsame(repr(text), d.newer_format(), False)
			# A parse never read the file the last pass wrote.
			if os.path.exists(nother):
				os.remove(nother)
			d.save_file(nother)
		# A merged layer's lines are the document's now.
		nbase = shcl.Document.parse("b: 2\n")
		nbase.merge(shcl.Document.parse(newer))
		nsame("merged", nbase.newer_format(), True)
		nrefused("merged save", lambda: nbase.save_file(nother), nother)
		nunder = shcl.Document.parse(newer)
		nunder.merge(shcl.Document.parse("b: 2\n"))
		nsame("merged under", nunder.newer_format(), True)
		# A newer minor of this major is refused the same way, and upgrade
		# leaves it alone (2026111702033137).
		if os.path.exists(nother):
			os.remove(nother)
		for text in ("a: 1\n## SHCL format 3.1\n", "a: 1\n##    Format   3.1\n",
				"## SHCL format 3.0\na: 1\n## SHCL format 3.1-x9\n"):
			d = shcl.Document.parse(text)
			nsame(repr(text), d.newer_format(), True)
			nrefused(repr(text), lambda d=d: d.save_file(nother), nother)
			nsame("none made " + repr(text), os.path.exists(nother), False)
			for from_v2 in (False, True):
				up = shcl.upgrade(text, v2_from(from_v2), True)
				nsame("upgrade " + repr(text), (up.current, up.text), (True, text))

	test_id("dffvz", "a_newer_format_document_gives_no_text")
	# The line-keeping text call refuses a document from a newer format, as
	# its save does, so a program that writes the text itself can't write a
	# newer format's lines back by these rules. A current one gives its text
	# (2026111708542868).
	def tn_text(what, doc):
		try:
			got = doc.to_text_keep_lines()
		except shcl.SaveTooNew as e:
			if str(e.path) != "":
				raise SystemExit(f"text call {what}: path {e.path!r}") from None
			return
		raise SystemExit(f"text call {what}: gave {got!r}")

	for text in ("a: 1\n##    Format   4\n", "a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 4.0\n"):
		d = shcl.Document.parse_keep_lines(text, shcl.Strictness.Standard)
		if not d.newer_format():
			raise SystemExit(f"text call {text!r}: not newer")
		tn_text(repr(text), d)
		if d.set_int("a", 2) != shcl.SetStatus.Ok:
			raise SystemExit(f"text call {text!r}: set refused")
		tn_text("edited " + repr(text), d)
		# Without the kept text too, where it would give the canonical form.
		tn_text("parsed " + repr(text), shcl.Document.parse(text))
	tn_want = "refusing to save: the document has lines from a newer format than this reader's; nothing written"
	if str(shcl.SaveTooNew("")) != tn_want:
		raise SystemExit(f"text call message: {str(shcl.SaveTooNew(''))!r}")
	# A merge takes a newer layer's reading, and the text call with it.
	d = shcl.Document.parse_keep_lines("a: 1\n", shcl.Strictness.Standard)
	d.merge(shcl.Document.parse("b: 2\n##    Format   4\n"))
	tn_text("merged", d)
	# This format, an older one and none give their text.
	for text in ("a: 1\n## SHCL format 3.0\n", "a: 1\n##    Format   3\n", "a: 1\n##    Format   2\n", "a: 1\n"):
		shcl.Document.parse_keep_lines(text, shcl.Strictness.Standard).to_text_keep_lines()

	test_id("dffww", "a_save_can_add_the_info_block")
	# A save adds the info block only when its options ask, and the document
	# keeps it, so the next save writes it too. Without, the file gets only
	# the stamp. The block's Format line is the stamp, so none goes under it
	# (2026111016205705).
	with tempfile.TemporaryDirectory() as ibd:
		ibf = os.path.join(ibd, "f.shcl")

		def ibread():
			with open(ibf, encoding="utf-8", newline="") as fh:
				return fh.read()

		def ibsave(doc, opts, want_kept):
			got = doc.save_file_with(ibf, opts)
			if got is not want_kept:
				raise SystemExit(f"info block save: kept {got!r}")

		def ibshape(what, text, head):
			if not text.startswith(head) or not text.endswith(shcl.GEN_BANNER) or shcl.STAMP_HEAD in text:
				raise SystemExit(f"info block {what}: {text!r}")

		ib_force = shcl.SaveOptions(force=True)
		ib_banner = shcl.SaveOptions(force=True, banner=True)
		ibw = shcl.Document.parse("a: 1\n")
		ibw.set_banner(True)
		ib_want = ibw.to_canonical()
		ibshape("want", ib_want, "a: 1\n")

		# Off, the file gets the stamp and no block.
		ibdoc = shcl.Document.parse("a: 1\n")
		ibsave(ibdoc, ib_force, False)
		if ibread() != with_stamp("a: 1\n"):
			raise SystemExit(f"info block off: {ibread()!r}")
		# On, it ends with the block, and the document keeps it. Asked again,
		# the block already there stays the one block.
		for ibo in (ib_banner, ib_force, ib_banner):
			ibsave(ibdoc, ibo, False)
			if ibread() != ib_want:
				raise SystemExit(f"info block on: {ibread()!r}")

		# Keeping lines, the file's own lines stay as they were.
		ib_own = "# note\na:   1\n"
		with open(ibf, "w", encoding="utf-8", newline="") as fh:
			fh.write(ib_own)
		ibdoc = shcl.Document.load_file_keep_lines(ibf, shcl.Strictness.Standard)[0]
		ibsave(ibdoc, shcl.SaveOptions(keep_lines=True, banner=True), True)
		ibshape("kept", ibread(), ib_own)
		ibagain = shcl.Document.load_file_keep_lines(ibf, shcl.Strictness.Standard)[0]
		if ibagain.to_canonical() != ibdoc.to_canonical():
			raise SystemExit(f"info block reload: {ibagain.to_canonical()!r}")

		# A newer format's document is refused first, and gets no block.
		ibdoc = shcl.Document.parse("a: 1\n##    Format   4\n")
		ib_before = ibdoc.to_canonical()
		try:
			ibdoc.save_file_with(ibf, ib_banner)
		except shcl.SaveTooNew:
			pass
		else:
			raise SystemExit("info block newer: written")
		if ibdoc.to_canonical() != ib_before:
			raise SystemExit(f"info block newer: {ibdoc.to_canonical()!r}")

	test_id("dfe4s", "a_load_that_migrates_saves_through_the_guards")
	# A load that migrates in memory writes nothing, and its save gets every
	# check a plain load's does, over the file it read (2026111708542849).
	with tempfile.TemporaryDirectory() as md:
		mf = os.path.join(md, "f.shcl")

		def mwrite(text):
			with open(mf, "w", encoding="utf-8", newline="") as fh:
				fh.write(text)

		def mread():
			with open(mf, encoding="utf-8", newline="") as fh:
				return fh.read()

		def msame(what, got, want):
			if got != want:
				raise SystemExit(f"{what}: {got!r}, want {want!r}")

		def mraises(what, call, kind):
			try:
				call()
			except kind as e:
				return e
			raise SystemExit(f"{what}: saved")

		def mload(opts):
			return shcl.Document.load_file_opts(mf, shcl.Strictness.Standard, opts)

		mold = "p: a,b\n# kept\nq: 1\n"
		mopts = shcl.LoadOptions(keep_lines=True, migrate=True, from_="2.0")
		migrated = shcl.migrate_unstamped(mold, "2.0").text
		if migrated == mold:
			raise SystemExit("migrate left the 2.x text as it was")
		# The document is the migrated text's, and the load writes nothing.
		mwrite(mold)
		mdoc, mst = mload(mopts)
		msame("status", mst, shcl.FileStatus.Clean)
		msame("kept text", mdoc.to_text_keep_lines(), (with_stamp(migrated), True))
		msame("file after load", mread(), mold)
		# A save over the file it read is no change, and keeps its lines.
		msame("set", mdoc.set_int("q", 2), shcl.SetStatus.Ok)
		msame("save", mdoc.save_file_keep_lines(mf), True)
		msame("saved", mread(), with_stamp(migrated).replace("q: 1", "q: 2"))
		# Another program's edit since the load is refused.
		mwrite(mold)
		mdoc, _ = mload(mopts)
		mwrite("p: x\n")
		e = mraises("changed", lambda: mdoc.save_file_keep_lines(mf), shcl.SaveChanged)
		msame("changed path", e.path, mf)
		msame("changed left", mread(), "p: x\n")
		# A newer format's file is parsed as it is, and refuses every save.
		mnewer = "a: 1\n\n##    Format   4\n"
		mwrite(mnewer)
		mdoc, _ = mload(mopts)
		msame("newer", mdoc.newer_format(), True)
		e = mraises("newer", lambda: mdoc.save_file_keep_lines(mf), shcl.SaveTooNew)
		msame("newer path", e.path, mf)
		msame("newer left", mread(), mnewer)
		# What migrate counts lost is lost to a canonical save.
		mlossy = "k: [x, y]\n"
		mm = shcl.migrate_unstamped(mlossy, "2.0")
		if mm.lost == 0:
			raise SystemExit("migrate lost nothing")
		mwrite(mlossy)
		mdoc, _ = mload(shcl.LoadOptions(migrate=True, from_="2.0"))
		msame("lost", mdoc.lost_count(), mm.lost)
		e = mraises("lossy", lambda: mdoc.save_file(mf), shcl.SaveRefused)
		msame("lossy refusal", (e.path, e.lost), (mf, mm.lost))
		msame("lossy left", mread(), mlossy)
		# Without migrate it is load_file, and with it a missing file is too.
		mwrite(mold)
		mplain, mpst = mload(shcl.LoadOptions())
		mwant, mwst = shcl.Document.load_file(mf)
		msame("no options", (mplain.to_canonical(), mpst), (mwant.to_canonical(), mwst))
		_, mst = shcl.Document.load_file_opts(os.path.join(md, "gone.shcl"), shcl.Strictness.Standard, mopts)
		msame("missing", mst, shcl.FileStatus.NotFound)

	test_id("dfgye", "a_load_converts_from_the_format_its_mtime_gives")
	# A load that migrates converts from the format find_format gives the
	# file's text and mtime, with the mtime pinned on the file. One whose
	# format reads like this one's but for refused lines comes back as typed,
	# and an older one goes through the 2.x migration that stands in for its
	# steps (2026111908443663). Same rows in every runner.
	with tempfile.TemporaryDirectory() as cd:
		cf = os.path.join(cd, "f.shcl")
		aug6 = 1785974400  # 2026-08-06, to 1.1
		oct10 = 1791590400  # 2026-10-10, to 3.0-a37
		oct20 = 1792454400  # 2026-10-20, to 3.0-9ef
		oct30 = 1793318400  # 2026-10-30, to 3.0-a65
		nov10 = 1794268800  # 2026-11-10, every format
		y2020 = 1577836800  # before any format, so ignored
		cquote, cbrackets = 'a: "q\n', "a: [1, 2]\n"
		# The text, the mtime, from_v2, and whether it goes through migrate.
		for ctext, cmtime, cv2, cmigrated in (
			(cquote, nov10, False, False),
			(cquote, oct30, False, False),
			(cquote, oct20, False, False),
			(cquote, y2020, False, False),
			(cquote, aug6, False, True),
			(cquote, nov10, True, True),
			(cbrackets, nov10, False, False),
			(cbrackets, oct10, False, True),
		):
			with open(cf, "w", encoding="utf-8", newline="") as fh:
				fh.write(ctext)
			os.utime(cf, (cmtime, cmtime))
			cdoc, _ = shcl.Document.load_file_opts(cf, shcl.Strictness.Standard, shcl.LoadOptions(keep_lines=True, migrate=True, from_=v2_from(cv2)))
			cwant, clost = ctext, 0
			if cmigrated:
				cm = shcl.migrate_unstamped(ctext, v2_from(cv2))
				cwant, clost = cm.text, cm.lost
			cgot = (cdoc.to_text_keep_lines()[0], cdoc.lost_count())
			if cgot != (with_stamp(cwant), clost):
				raise SystemExit(f"{ctext!r} at {cmtime}, from_v2 {cv2}: {cgot!r}, want {(with_stamp(cwant), clost)!r}")
			with open(cf, encoding="utf-8", newline="") as fh:
				if fh.read() != ctext:
					raise SystemExit(f"{ctext!r}: the load wrote the file")

	test_id("dfh6n", "a_load_converts_from_a_pinned_dev_format")
	# A file from a pin of 3.0-1f8 to 3.0-a37 is rewritten into the format 3
	# value syntax on load. A backslash outside double quotes was text and
	# stays, an escape in double quotes becomes its `◉` name, and a line the
	# pin refused stays as typed. Which escapes it read and refused goes by
	# the pin: `\u` from 3.0-b10, and a Windows path from 3.0-f8e
	# (2026111912004261). upgrade_dated makes over the same text. Same rows
	# in every runner.
	with tempfile.TemporaryDirectory() as pd:
		pf = os.path.join(pd, "f.shcl")
		sep26 = 1790380800  # 2026-09-26, to 3.0-30d
		oct1 = 1790812800  # 2026-10-01, to 3.0-b10
		oct10 = 1791590400  # 2026-10-10, to 3.0-a37
		ptext = (
			'a: "x\\ty"\n'
			"b: 'C:\\new'\n"
			"c: C:\\temp\n"
			"d: 1, 2\n"
			'e: "\\u00e9"\n'
			"f:\n"
			"\t* one\n"
			'\t* "t\\"wo"\n'
			"s: p\n"
			's["p"].h: 1\n'
			'"q\\"r": 5\n'
			'p: "C:\\temp"\n'
			'u: "\\q"\n'
			'o: "open\n'
		)
		pcommon = 'a: "x\u25c9TAB\u25c9y"\n' "b: 'C:\\new'\n" "c: C:\\temp\n" "d: [1, 2]\n"
		ptail = "f:\n" "\t- one\n" "\t- 't\"wo'\n" "s: p\n" 's("p").h: 1\n' "'q\"r': 5\n"
		# 3.0-30d read `\u` and `\q` as text. 3.0-b10 read `\u00e9` as a
		# character and refused `\q`, and 3.0-a37 refused the path too.
		for pmtime, pe, pend in (
			(sep26, 'e: "\\u00e9"\n', 'p: "C:\u25c9TAB\u25c9emp"\nu: "\\q"\n'),
			(oct1, 'e: "\u00e9"\n', 'p: "C:\u25c9TAB\u25c9emp"\nu: "\\q"\n'),
			(oct10, 'e: "\u00e9"\n', 'p: "C:\\temp"\nu: "\\q"\n'),
		):
			with open(pf, "w", encoding="utf-8", newline="") as fh:
				fh.write(ptext)
			os.utime(pf, (pmtime, pmtime))
			pdoc, _ = shcl.Document.load_file_opts(pf, shcl.Strictness.Standard, shcl.LoadOptions(keep_lines=True, migrate=True, from_=None))
			pwant = with_stamp(f'{pcommon}{pe}{ptail}{pend}o: "open\n')
			pgot = (pdoc.to_text_keep_lines()[0], pdoc.lost_count())
			if pgot != (pwant, 0):
				raise SystemExit(f"at {pmtime}: {pgot!r}, want {(pwant, 0)!r}")
			up = shcl.upgrade_dated(ptext, pmtime, None, False)
			if up.current or up.text != pwant:
				raise SystemExit(f"upgrade at {pmtime}: {up.current} {up.text!r}, want {pwant!r}")

	test_id("dfzky", "upgrade_refuses_a_refused_line_that_opens_a_block_now")
	# A line an old format refused, kept as typed, where these rules open a
	# raw block on it and that format didn't, turns the fields after it into a
	# body. The upgrade writes nothing and names the line, with from and
	# without, clean now or not, and a load with migrate counts the lines as
	# lost (2026112913584407). A head every format read takes its block both
	# ways. Same rows in every runner.
	sb_b10 = 1790856000  # 2026-10-01 12:00, 3.0-b10
	sb_body = "c: 1\nd: 2\n```\ne: 3\n"
	# text, mtime, from, the lines named, and whether the load loses any.
	sb_rows = [
		("a b: ```\n" + sb_body, sb_b10, None, [1], True),
		("'C:\\': ```\nc: 1\nd: 2\n", None, "2.0", [1], True),
		("s(p).h: ```\n" + sb_body, sb_b10, None, [1], True),
		("s(p).h: ```\n" + sb_body, None, "2.0", [1], True),
		("x: 1\nit's: ~~~\nc: 1\n~~~\n", None, "3.0-b10", [2], True),
		("a: ```\n" + sb_body, sb_b10, None, [], False),
		("a: ```\n" + sb_body, None, "2.0", [], False),
	]
	with tempfile.TemporaryDirectory() as sb_dir:
		sb_f = os.path.join(sb_dir, "f.shcl")
		for sb_text, sb_mtime, sb_from, sb_lines, sb_lost in sb_rows:
			sb_up = shcl.upgrade_dated(sb_text, sb_mtime, sb_from, False)
			if sb_up.errors_left != sb_lines or (sb_lines and (sb_up.current or sb_up.text != sb_text)):
				raise SystemExit(f"{sb_text!r} at {sb_mtime} from {sb_from}: errors_left {sb_up.errors_left}, want {sb_lines}, current {sb_up.current}\n{sb_up.text}")
			with open(sb_f, "w", encoding="utf-8", newline="") as fh:
				fh.write(sb_text)
			sb_at = sb_mtime if sb_mtime is not None else 1794268800  # 2026-11-10 when none
			os.utime(sb_f, (sb_at, sb_at))
			sb_doc, _ = shcl.Document.load_file_opts(sb_f, shcl.Strictness.Standard, shcl.LoadOptions(migrate=True, from_=sb_from))
			if (sb_doc.lost_count() > 0) != sb_lost:
				raise SystemExit(f"load of {sb_text!r} from {sb_from}: lost {sb_doc.lost_count()}")

	test_id("dfzmz", "upgrade_refuses_a_block_an_a37_or_2x_file_reads_apart")
	# 3.0-a37 let a line that doesn't tokenize take a fence after its colon,
	# and the pins before it didn't, so a file found to be 3.0-a37 by its
	# mtime alone, which may be an older pin's, is refused where the 2 read a
	# block apart. Named 3.0-a37 by its stamp or from, it reads by 3.0-a37's
	# rules, where a `- ` line was a field line. A clean 1.0 to 2.0 file found
	# by its mtime is refused too where these rules open a block 2.x didn't
	# (2026112919211598, 2026112919212852). Same rows in every runner.
	ab_a37 = 1791201600  # 2026-10-05 12:00
	ab_f8e = 1790942400  # 2026-10-02 12:00, before 3.0-a37 counts
	ab_v20 = 1788264000  # 2026-09-01 12:00
	ab_item = "x:\n\t- k: ```\n\tc: 1\n\td: 2\n"
	ab_field = "a b: ```\nc: 1\nd: 2\n```\ne: 3\n"
	ab_stamp = "##    Format   3.0-a37\n"
	# text, mtime, from, the lines named, and whether the load loses any.
	ab_rows = [
		(ab_item, ab_a37, None, [2], True),
		(ab_stamp + ab_item, ab_a37, None, [3], True),
		(ab_item, ab_a37, "3.0-a37", [2], True),
		(ab_item, ab_f8e, None, [], False),
		(ab_field, ab_a37, None, [1], True),
		# A pin's stamp is ignored since 2026120908123388, so only from names 3.0-a37 alone.
		# (ab_stamp + ab_field, ab_a37, None, [], False),
		(ab_field, ab_a37, "3.0-a37", [1], False),
		(ab_field, ab_a37, "3", [1], True),
		(ab_field, ab_f8e, None, [1], True),
		("s(p).h: ```\nc: 1\nd: 2\n```\ne: 3\n", ab_v20, None, [1], True),
		("x: 1\n\"C:\\\": ~~~\nc: 1\n~~~\n", ab_v20, None, [2], True),
		("a: ```\nc: 1\n```\ne: 3\n", ab_v20, None, [], False),
	]
	with tempfile.TemporaryDirectory() as ab_dir:
		ab_f = os.path.join(ab_dir, "f.shcl")
		for ab_text, ab_mtime, ab_from, ab_lines, ab_lost in ab_rows:
			ab_up = shcl.upgrade_dated(ab_text, ab_mtime, ab_from, False)
			if ab_up.errors_left != ab_lines or (ab_lines and (ab_up.current or ab_up.text != ab_text)):
				raise SystemExit(f"{ab_text!r} at {ab_mtime} from {ab_from}: errors_left {ab_up.errors_left}, want {ab_lines}, current {ab_up.current}\n{ab_up.text}")
			with open(ab_f, "w", encoding="utf-8", newline="") as fh:
				fh.write(ab_text)
			os.utime(ab_f, (ab_mtime, ab_mtime))
			ab_doc, _ = shcl.Document.load_file_opts(ab_f, shcl.Strictness.Standard, shcl.LoadOptions(migrate=True, from_=ab_from))
			if (ab_doc.lost_count() > 0) != ab_lost:
				raise SystemExit(f"load of {ab_text!r} at {ab_mtime} from {ab_from}: lost {ab_doc.lost_count()}")

	test_id("dfzp3", "upgrade_refuses_a_2x_scalar_beside_a_star_list_of_it")
	# A 1.0 to 2.0 file found by its mtime, with no from or Format line, where a scalar has a `*` list of it under the same parent, was one instance then and is 2 once the `*` line is a `- ` item. The upgrade writes nothing and names the scalar's line, and a load with migrate counts it lost. With from or a Format line the scalar is folded into `[x]` as before. A `- ` line those formats refused is no list of it (2026112914012958). Same rows in every runner.
	sf_v10 = 1784548800  # 2026-07-20 12:00
	sf_v11 = 1786363200  # 2026-08-10 12:00
	sf_v20 = 1788264000  # 2026-09-01 12:00
	sf_pair = "k: v\nk:\n\t* v\n"
	# text, mtime, from, the lines named, whether the load loses any, and a line the upgrade's text has.
	sf_rows = [
		(sf_pair, sf_v20, None, [1], True, ""),
		(sf_pair, sf_v11, None, [1], True, ""),
		(sf_pair, sf_v10, None, [1], True, ""),
		("k:\n\t* v\nk: v\n", sf_v20, None, [3], True, ""),
		("p:\n\tk: v\n\tk:\n\t\t* v\n", sf_v20, None, [2], True, ""),
		("a: 1\na:\n\t* 1\nb: 2\nb:\n\t* 2\n", sf_v20, None, [1, 4], True, ""),
		(sf_pair, sf_v20, "2.0", [], False, "k: [v]"),
		# A 2.0 stamp is ignored since 2026120908123388, so only from names 2.0.
		# ("##    Format   2.0\n" + sf_pair, sf_v20, None, [], False, "k: [v]"),
		("k: v\nk:\n\t* w\n", sf_v20, None, [], False, "\t- w"),
		("k: v\nk:\n\t- v\n", sf_v20, None, [], False, ""),
	]
	with tempfile.TemporaryDirectory() as sf_dir:
		sf_f = os.path.join(sf_dir, "f.shcl")
		for sf_text, sf_mtime, sf_from, sf_lines, sf_lost, sf_has in sf_rows:
			sf_up = shcl.upgrade_dated(sf_text, sf_mtime, sf_from, False)
			if sf_up.errors_left != sf_lines or (sf_lines and (sf_up.current or sf_up.text != sf_text)):
				raise SystemExit(f"{sf_text!r} at {sf_mtime} from {sf_from}: errors_left {sf_up.errors_left}, want {sf_lines}, current {sf_up.current}\n{sf_up.text}")
			if sf_has and sf_has not in sf_up.text.split("\n"):
				raise SystemExit(f"{sf_text!r} at {sf_mtime} from {sf_from}: no line {sf_has!r} in {sf_up.text!r}")
			with open(sf_f, "w", encoding="utf-8", newline="") as fh:
				fh.write(sf_text)
			os.utime(sf_f, (sf_mtime, sf_mtime))
			sf_doc, _ = shcl.Document.load_file_opts(sf_f, shcl.Strictness.Standard, shcl.LoadOptions(migrate=True, from_=sf_from))
			if (sf_doc.lost_count() > 0) != sf_lost:
				raise SystemExit(f"load of {sf_text!r} at {sf_mtime} from {sf_from}: lost {sf_doc.lost_count()}")

	test_id("dg0pb", "upgrade_refuses_fields_beside_an_item_an_old_format_read")
	# Every format before 3.0-9ef refused a `- ` line and read a `*` item, and read the fields beside either under one parent. Now those fields are E001 and bind nothing, so in a file found to be that old the upgrade writes nothing and names each such field line, as with from, and a load with migrate counts them lost. A field above the item keeps its value. A `- ` item dated from 3.0-a65 on is left, but 3.0-9ef kept the fields beside it with an E001, so one dated then is named too (2026120118015517), and a `*` one, which those formats refuse, is read by an older format whatever the mtime (2026113008502166). Same rows in every runner.
	fb_v10 = 1784548800  # 2026-07-20 12:00
	fb_v20 = 1788264000  # 2026-09-01 12:00
	fb_1f8 = 1790251200  # 2026-09-24 12:00
	fb_b10 = 1790942400  # 2026-10-02 12:00
	fb_a37 = 1791201600  # 2026-10-05 12:00
	fb_9ef = 1792497600  # 2026-10-20 12:00
	fb_a65 = 1793534400  # 2026-11-01 12:00
	fb_dash = "x:\n\t- a\n\tc: 1\n\td: 2\n"
	fb_star = "x:\n\t* a\n\tc: 1\n\td: 2\n"
	# text, mtime, from, the lines named, and whether the load loses any.
	fb_rows = [
		(fb_dash, fb_v20, None, [3, 4], True),
		(fb_star, fb_v20, None, [3, 4], True),
		(fb_dash, fb_v10, None, [3, 4], True),
		(fb_star, fb_v10, None, [3, 4], True),
		(fb_dash, fb_1f8, None, [3, 4], True),
		(fb_star, fb_b10, None, [3, 4], True),
		(fb_dash, fb_a37, None, [3, 4], True),
		(fb_star, fb_a37, None, [3, 4], True),
		(fb_star, fb_v20, "2.0", [3, 4], True),
		("p:\n\tx:\n\t\t* a\n\t\t# n\n\n\t\tc: 1\n", fb_v20, None, [6], True),
		("x:\n\tc: 1\n\td: 2\n\t* a\n", fb_v20, None, [], False),
		("x:\n\t* a\ny: 1\n", fb_v20, None, [], False),
		(fb_dash, fb_9ef, None, [3, 4], True),
		(fb_dash, fb_a65, None, [], False),
		(fb_star, fb_9ef, None, [3, 4], True),
	]
	with tempfile.TemporaryDirectory() as fb_dir:
		fb_f = os.path.join(fb_dir, "f.shcl")
		for fb_text, fb_mtime, fb_from, fb_lines, fb_lost in fb_rows:
			fb_up = shcl.upgrade_dated(fb_text, fb_mtime, fb_from, False)
			if fb_up.errors_left != fb_lines or (fb_lines and (fb_up.current or fb_up.text != fb_text)):
				raise SystemExit(f"{fb_text!r} at {fb_mtime} from {fb_from}: errors_left {fb_up.errors_left}, want {fb_lines}, current {fb_up.current}\n{fb_up.text}")
			with open(fb_f, "w", encoding="utf-8", newline="") as fh:
				fh.write(fb_text)
			os.utime(fb_f, (fb_mtime, fb_mtime))
			fb_doc, _ = shcl.Document.load_file_opts(fb_f, shcl.Strictness.Standard, shcl.LoadOptions(migrate=True, from_=fb_from))
			if (fb_doc.lost_count() > 0) != fb_lost:
				raise SystemExit(f"load of {fb_text!r} at {fb_mtime} from {fb_from}: lost {fb_doc.lost_count()}")
	# With no format found the file may be 3.0, so only the fields the `*` rewrite takes count.
	for fb_text, fb_from, fb_n in ((fb_star, None, 2), (fb_dash, None, 0), (fb_star, "2.0", 2)):
		fb_m = shcl.migrate(fb_text, fb_from)
		if fb_m.lost != fb_n:
			raise SystemExit(f"migrate {fb_text!r} from {fb_from}: lost {fb_m.lost}, want {fb_n}")

	def up_names(rows):
		# Each row's text upgraded at its mtime and from names the lines given and writes nothing, and a load with migrate loses a value exactly when a line is named.
		with tempfile.TemporaryDirectory() as un_dir:
			un_f = os.path.join(un_dir, "f.shcl")
			for un_text, un_mtime, un_from, un_lines in rows:
				un_up = shcl.upgrade_dated(un_text, un_mtime, un_from, False)
				if un_up.errors_left != un_lines or (un_lines and (un_up.current or un_up.text != un_text)):
					raise SystemExit(f"{un_text!r} at {un_mtime} from {un_from}: errors_left {un_up.errors_left}, want {un_lines}, current {un_up.current}\n{un_up.text}")
				with open(un_f, "w", encoding="utf-8", newline="") as fh:
					fh.write(un_text)
				os.utime(un_f, (un_mtime, un_mtime))
				un_doc, _ = shcl.Document.load_file_opts(un_f, shcl.Strictness.Standard, shcl.LoadOptions(migrate=True, from_=un_from))
				if (un_doc.lost_count() > 0) != bool(un_lines):
					raise SystemExit(f"load of {un_text!r} at {un_mtime} from {un_from}: lost {un_doc.lost_count()}")

	test_id("dg4kq", "a_migrate_load_names_a_value_that_reads_2_ways_and_its_save_refuses")
	# A load with migrate gives E031 on each line holding a piece that reads one way under the file's format and another under these rules, which it keeps as typed, and counts it lost, and the save raises SaveOldFormat naming the first, whatever the options, until upgrade with from_ settles it. A clean 1.x or 2.0 file without from_ reads by these rules, as the upgrade leaves it (2026120219214186). Same rows in every runner: text, mtime, from_, and the lines given E031.
	tw_v11 = 1786363200  # 2026-08-10 12:00
	tw_v20 = 1788264000  # 2026-09-01 12:00
	tw_rows = [
		("p: a,b\nk:\n\t* x\n", tw_v11, None, [1]),
		("p: a,b\nk:\n\t* x\n", tw_v20, None, [1]),
		("k:\n\t* x\np: a,b\nq: c,d\n", tw_v20, None, [3, 4]),
		("a: `x`\nk:\n\t* x\n", tw_v20, None, [1]),
		("q: 1\np: sma(close, 10)\n", tw_v20, "2.0", [2]),
		("p: a,b\nq: 1\n", tw_v20, None, []),
		("p: a,b\nk:\n\t* x\n", tw_v20, "2.0", []),
	]
	with tempfile.TemporaryDirectory() as tw_dir:
		tw_f = os.path.join(tw_dir, "f.shcl")

		def tw_put(text, mtime):
			with open(tw_f, "w", encoding="utf-8", newline="") as fh:
				fh.write(text)
			os.utime(tw_f, (mtime, mtime))

		for tw_text, tw_mtime, tw_from, tw_lines in tw_rows:
			for tw_keep in (False, True):
				tw_at = f"{tw_text!r} at {tw_mtime}, from {tw_from}, keep_lines {tw_keep}"
				tw_put(tw_text, tw_mtime)
				tw_opts = shcl.LoadOptions(keep_lines=tw_keep, migrate=True, from_=tw_from)
				tw_doc, tw_st = shcl.Document.load_file_opts(tw_f, shcl.Strictness.Standard, tw_opts)
				tw_named = [d.line for d in tw_doc.diagnostics() if d.code == "E031" and d.severity is shcl.Severity.Error]
				if tw_named != tw_lines:
					raise SystemExit(f"{tw_at}: E031 on {tw_named}, want {tw_lines}")
				if not tw_lines:
					tw_doc.save_file_with(tw_f, shcl.SaveOptions(keep_lines=tw_keep, force=True, lossy=True))
					continue
				if tw_st is not shcl.FileStatus.HadErrors or tw_doc.lost_count() < len(tw_lines):
					raise SystemExit(f"{tw_at}: status {tw_st}, lost {tw_doc.lost_count()}")
				for tw_how in (shcl.SaveOptions(), shcl.SaveOptions(keep_lines=True), shcl.SaveOptions(lossy=True, force=True)):
					try:
						tw_doc.save_file_with(tw_f, tw_how)
						raise SystemExit(f"{tw_at}: save wrote")
					except shcl.SaveOldFormat as e:
						if e.line != tw_lines[0] or e.path != tw_f:
							raise SystemExit(f"{tw_at}: save {e}") from e
				try:
					tw_doc.to_text_keep_lines()
					raise SystemExit(f"{tw_at}: text call gave text")
				except shcl.SaveOldFormat as e:
					if e.line != tw_lines[0] or str(e.path):
						raise SystemExit(f"{tw_at}: text call {e}") from e
				with open(tw_f, encoding="utf-8", newline="") as fh:
					if fh.read() != tw_text:
						raise SystemExit(f"{tw_at}: file changed")
				# A Strict load fails on it, as on any error.
				try:
					shcl.Document.load_file_opts(tw_f, shcl.Strictness.Strict, tw_opts)
					raise SystemExit(f"{tw_at}: Strict load passed")
				except shcl.LoadError:
					pass
		# The upgrade the refusal names settles it, and the load reads the 1.1 array.
		tw_put("p: a,b\nk:\n\t* x\n", tw_v11)
		shcl.upgrade_file(tw_f, "1.1", False)
		tw_doc, tw_st = shcl.Document.load_file_opts(tw_f, shcl.Strictness.Standard, shcl.LoadOptions(migrate=True))
		if tw_st is not shcl.FileStatus.Clean or tw_doc.read_string_array("p").value != ["a", "b"]:
			raise SystemExit(f"after upgrade: {tw_st}, {tw_doc.read_string_array('p').value}")
		tw_doc.save_file(tw_f)

	test_id("dgq6e", "kept_2_ways_merges_in_line_order_in_near_linear_time")
	# Each E031 from _kept_2_ways goes after the diagnostics on its line, in line order, whatever order the lines come in, and the call reads each diagnostic's line about once: one insert at a time read every line per insert, quadratic on a file with many (2026121611225671). Same rows in every runner. The work is counted, so load can't flake it.
	k2_doc = shcl._Parser().parse("", shcl.Strictness.Standard)
	k2_doc.diags[:] = [shcl.Diagnostic(n, shcl.Severity.Error, "", "E026") for n in (1, 2, 2, 5)]
	k2_doc._kept_2_ways([5, 2, 0, 7, 2])
	k2_got = [(d.line, d.code) for d in k2_doc.diags]
	if k2_got != [(0, "E031"), (1, "E026"), (2, "E026"), (2, "E026"), (2, "E031"), (2, "E031"), (5, "E026"), (5, "E031"), (7, "E031")] or k2_doc.lost_count() != 5:
		raise SystemExit(f"kept_2_ways order: {k2_got}, lost {k2_doc.lost_count()}")

	class K2Counted:
		reads = 0

		def __init__(self, line: int) -> None:
			self._line = line
			self.code = "E026"

		@property
		def line(self) -> int:
			K2Counted.reads += 1
			return self._line

	k2_many = 3000
	k2_doc = shcl._Parser().parse("", shcl.Strictness.Standard)
	k2_doc.diags[:] = [K2Counted(1_000_000 + n) for n in range(k2_many)]
	k2_doc._kept_2_ways(list(range(k2_many))[::-1])
	k2_lines = [d._line if isinstance(d, K2Counted) else d.line for d in k2_doc.diags]
	if k2_lines != list(range(k2_many)) + [1_000_000 + n for n in range(k2_many)]:
		raise SystemExit("kept_2_ways order at scale")
	# The old insert read 9,000,000 lines here.
	if K2Counted.reads > 3 * 2 * k2_many:
		raise SystemExit(f"kept_2_ways read {K2Counted.reads} lines for {k2_many} kept and {k2_many} diagnostics")

	test_id("dgzn1", "an_old_files_nested_pairs_convert_in_a_few_parses")
	# A scalar beside a list of it alone in an older file is written as a list, and that can make a new pair below it or on a later line. The text was read again for each, 150 times here, so a small file took minutes (2026122212024581). Same files as in the other runners, but the parses are counted, so load can't flake it.
	np_parse = shcl._Parser.parse
	np_count = [0]

	def np_counted(*args, **kwargs):
		np_count[0] += 1
		return np_parse(*args, **kwargs)

	def np_text(kind: str) -> str:
		pads = ["" if kind == "flat" else "\t" * i for i in range(150)]
		lists = "k: [x]\n" if kind == "flat" else "".join(f"{pad}k: [x]\n{pad}k:\n" for pad in pads)
		scalars = "".join(f"{pad}k: x\n" for pad in pads)
		fill = "".join(f"f{i}: value {i}\n" for i in range(100))
		return (scalars + lists if kind == "scalars first" else lists + scalars) + fill

	for np_kind in ("lists first", "scalars first", "flat"):
		np_count[0] = 0
		shcl._Parser.parse = np_counted
		try:
			np_got = shcl.migrate(np_text(np_kind), "3.0-a37").text
		finally:
			shcl._Parser.parse = np_parse
		if "k: x\n" in np_got:
			raise SystemExit(f"nested pairs, {np_kind}: a pair is left")
		if np_count[0] > 30:
			raise SystemExit(f"nested pairs, {np_kind}: {np_count[0]} parses")

	test_id("dgzjp", "many_folds_in_one_block_cost_what_plain_lines_do")
	# A fold costs the same however long the list it is in: each looked its place up in a list out of order and moved the rest down (2026122210391128). Same file as in the other runners, but smaller, and the list steps are counted, so load can't flake it.
	class MfKids(list):
		steps = 0

		def __contains__(self, item: object) -> bool:
			MfKids.steps += len(self)
			return list.__contains__(self, item)

		def __iter__(self):
			MfKids.steps += len(self)
			return list.__iter__(self)

		def index(self, *args):
			MfKids.steps += len(self)
			return list.index(self, *args)

		def pop(self, at=-1):
			MfKids.steps += 1 if at == -1 else len(self) - at
			return list.pop(self, at)

	mf_node = shcl._Node

	def mf_counted(*args):
		nd = mf_node(*args)
		nd.children = MfKids(nd.children)
		return nd

	mf_n = 1000
	mf_key, mf_body = "\t~~~\n\tq\n\t~~~\n", "\t\t~~~\n\t\t~~~\n"
	mf_text = "p:\n" + mf_key + "p:\n" + "".join(f"\ty{i}: 1\n" for i in range(2 * mf_n)) + "p(0):\n"
	mf_text += "".join(f"\tn{i}:\n{mf_body}" for i in range(mf_n)) + "".join(f"\tn{i}:\n" for i in range(mf_n))
	mf_text += "p:\n" + mf_key + "p(0):\n" + "".join(f"\tn{i}:\n{mf_body}" for i in range(mf_n))
	shcl._Node = mf_counted  # type: ignore[misc]
	try:
		mf_doc = shcl.Document.parse(mf_text)
	finally:
		shcl._Node = mf_node  # type: ignore[misc]
	mf_kids = mf_doc.arena[mf_doc.arena[0].children[0]].children
	if len(mf_kids) != 3 * mf_n or not isinstance(mf_kids, MfKids):
		raise SystemExit(f"many folds: {len(mf_kids)} fields")
	# The old way took over 8,000 steps a fold here.
	if MfKids.steps > 100 * mf_n:
		raise SystemExit(f"many folds: {MfKids.steps} list steps for {mf_n} folds")

	test_id("dgzqg", "fields_by_index_under_many_array_lines_cost_what_plain_ones_do")
	# An array line given a field by index costs the same however many lines joined a field before it: each one looked through all of those for its own (2026122215024774). A stacked list or the same bracket line again gives the field its value too, and in the control it's another value. Same files as in the other runners, but smaller, and the looks through those lines are counted, so load can't flake it.
	class AuFolded(list):
		steps = 0

		def __iter__(self):
			for f in list.__iter__(self):
				AuFolded.steps += 1
				yield f

		def __reversed__(self):
			for f in list.__reversed__(self):
				AuFolded.steps += 1
				yield f

	au_parser = shcl._Parser

	class AuParser(shcl._Parser):
		def __init__(self, *args, **kwargs):
			super().__init__(*args, **kwargs)
			self.folded = AuFolded(self.folded)

	au_n = 1000
	for au_second in ("a:\n\t\t- x", "a: [x]"):
		au_text = "".join(f"p{i}:\n\ta: [x]\n\t{au_second}\n" for i in range(au_n)) + "z:\n" * (2 * au_n)
		au_text += "".join(f"p{i}.a(0).c: 1\n" for i in range(au_n))
		AuFolded.steps = 0
		shcl._Parser = AuParser  # type: ignore[misc]
		try:
			au_doc = shcl.Document.parse(au_text)
		finally:
			shcl._Parser = au_parser  # type: ignore[misc]
		au_under = sum(d.code == "E028" for d in au_doc.diagnostics())
		if au_under != au_n or not AuFolded.steps:
			raise SystemExit(f"fields by index: {au_second!r}: {au_under} array lines, {AuFolded.steps} steps")
		# The old way took over 2,000 steps a line here.
		if AuFolded.steps > 20 * au_n:
			raise SystemExit(f"fields by index: {au_second!r}: {AuFolded.steps} steps for {au_n} array lines")

	test_id("dgzxx", "repeats_of_a_commented_list_cost_what_other_lists_do")
	# A list repeated under one name with comments on its items and between them costs what as many lists of other names do: every repeat sorted all of the first one's comments again, so 80,000 took seconds here and minutes in Python (2026122215024809). The comments still come out in item order, from a load and from a set that makes 2 fields one. Same files as in the other runners, but smaller, and the looks through the comments are counted, so load can't flake it.
	class RcLines(list):
		steps = 0

		def sort(self, *args, **kwargs):
			RcLines.steps += len(self)
			list.sort(self, *args, **kwargs)

		def __iter__(self):
			RcLines.steps += len(self)
			return list.__iter__(self)

		def __getitem__(self, at):
			RcLines.steps += 1
			return list.__getitem__(self, at)

	rc_trivia = shcl._Trivia

	class RcTrivia(shcl._Trivia):
		__slots__ = ()

		def __init__(self):
			super().__init__()
			self.among, self.notes = RcLines(), RcLines()

	rc_one, rc_two = "a:\n\t- x # 1\n\t# m1\n\t- y # 2\n", "a:\n\t- x # 3\n\t# m2\n\t- y # 4\n"
	rc_want = "a:\n\t- x  # 1  # 3\n\t# m1\n\t# m2\n\t- y  # 2  # 4\n"

	def rc_under(t: str) -> str:
		return t.replace("a:", "\ta:").replace("\n\t", "\n\t\t")

	rc_got = shcl.Document.parse(rc_one + rc_two).to_canonical()
	if not rc_got.startswith(rc_want):
		raise SystemExit(f"repeats of a list: loaded as {rc_got!r}")
	rc_doc = shcl.Document.parse("p: q\n" + rc_under(rc_one) + "p: r\n" + rc_under(rc_two))
	rc_doc.set_string("p(1)", "q")
	if not rc_doc.to_canonical().startswith("p: q\n" + rc_under(rc_want)):
		raise SystemExit(f"repeats of a list: set to {rc_doc.to_canonical()!r}")
	rc_n = 1000
	shcl._Trivia = RcTrivia  # type: ignore[misc]
	try:
		rc_doc = shcl.Document.parse("a:\n\t- x # c\n\t# m\n\t- y # d\n" * rc_n)
	finally:
		shcl._Trivia = rc_trivia  # type: ignore[misc]
	rc_t = rc_doc.arena[rc_doc.arena[0].children[0]].trivia
	if rc_t is None or not isinstance(rc_t.notes, RcLines) or (len(rc_t.among), len(rc_t.notes)) != (rc_n, 2 * rc_n):
		raise SystemExit("repeats of a list: the comments didn't all go to the first")
	# The old way took over 1,000 steps a repeat here.
	if RcLines.steps > 20 * rc_n:
		raise SystemExit(f"repeats of a list: {RcLines.steps} steps for {rc_n} repeats")

	# The looks through child lists adn through lead lists, counted, for the next 2.
	class PlKids(list):
		steps = 0

		def __iter__(self):
			PlKids.steps += len(self)
			return list.__iter__(self)

		def __contains__(self, x):
			PlKids.steps += len(self)
			return list.__contains__(self, x)

		def index(self, *args):
			PlKids.steps += len(self)
			return list.index(self, *args)

		def __delitem__(self, at):
			PlKids.steps += len(self)
			list.__delitem__(self, at)

	class PlNode(shcl._Node):
		__slots__ = ("kid_list",)

		@property
		def children(self):
			return self.kid_list

		@children.setter
		def children(self, kids):
			self.kid_list = PlKids(kids)

	pl_node, pl_restep = shcl._Node, shcl._restep

	def pl_count(leads):
		PlKids.steps += len(leads)
		pl_restep(leads)

	def pl_steps(work):
		shcl._Node, shcl._restep = PlNode, pl_count  # type: ignore[misc]
		PlKids.steps = 0
		try:
			return work(), PlKids.steps
		finally:
			shcl._Node, shcl._restep = pl_node, pl_restep  # type: ignore[misc]

	pl_n = 1000

	test_id("dh02x", "lines_filed_one_by_one_in_a_long_block_cost_what_the_block_does")
	# A field repeated with a kept line before it, and a merge of lists with comments, looked for each line's place from the start of the parent's list, so a 0.6 MB file took 24 s (2026122219521686). Same files as in the other runners, but smaller, and the looks are counted, so load can't flake it.
	pl_doc, pl_took = pl_steps(lambda: shcl.Document.parse("".join(f"* x\na: 1\nc{i}: 1\n" for i in range(pl_n))))
	if len(pl_doc.arena[0].children) != pl_n + 1:
		raise SystemExit("lines filed one by one: fields missing")
	# The old way took over 500 steps a repeat here.
	if not 0 < pl_took < 50 * pl_n:
		raise SystemExit(f"lines filed one by one: a load took {pl_took} steps for {pl_n} repeats")

	def pl_merge():
		doc = shcl.Document.parse("".join(f"l{i}:\n\t- x # c\n" for i in range(pl_n)))
		doc.merge(shcl.Document.parse("zz: 1\n"))
		return doc

	pl_doc, pl_took = pl_steps(pl_merge)
	if pl_doc.to_canonical().count("# c\nl") != pl_n:
		raise SystemExit("lines filed one by one: a merge lost comments")
	if not 0 < pl_took < 50 * pl_n:
		raise SystemExit(f"lines filed one by one: a merge took {pl_took} steps for {pl_n} lists")

	test_id("dh02y", "a_wildcard_remove_that_empties_blocks_costs_what_one_that_leaves_a_field_does")
	# A wildcard remove that empties many blocks looked each one up from the start of its parent's list, and moved the lines the blocks before it had left again for each, so 8,000 took 5 s (2026122220441168). Same files as in the other runners, but smaller, and the looks are counted, so load can't flake it.
	for pl_text, pl_path, pl_left in (
		("".join(f"p{i}:\n\tb: 1\n" for i in range(pl_n)), "*.b", 0),
		("".join(f"p{i}: [x]\n\tb: 1\n" for i in range(pl_n)), "*.b", pl_n),
		("q:\n" + "".join(f"\tp{i}: [x]\n\t\tb: 1\n" for i in range(pl_n)), "*.*.b", pl_n),
	):
		def pl_remove(text=pl_text, path=pl_path):
			doc = shcl.Document.parse(text)
			return doc, doc.remove(path)

		(pl_doc, pl_gone), pl_took = pl_steps(pl_remove)
		if pl_gone != pl_n or pl_doc.to_canonical().count("# p") != pl_left:
			raise SystemExit(f"a wildcard remove: {pl_gone} went from {pl_text[:20]!r}")
		# The old way took over 1,000 steps a block here.
		if not 0 < pl_took < 100 * pl_n:
			raise SystemExit(f"a wildcard remove: {pl_took} steps for {pl_n} blocks of {pl_text[:20]!r}")

	test_id("dh04w", "a_merge_of_2_long_runs_of_comments_costs_what_one_above_a_field_does")
	# A merge looked through all of the lower file's comments for each of the upper one's, at the top, the end and the top of a block, so 40,000 lines in each took minutes (2026122219461340). Half the lines are in both files, and those are written once. Held to comments above a field, which a merge keeps all of. Same files as in the other runners, but smaller, and the reads of a comment's text are counted, so load can't flake it.
	mc_lead = shcl._Lead

	class McLead(shcl._Lead):
		__slots__ = ()
		reads = 0

		@property
		def text(self):
			McLead.reads += 1
			return mc_lead.text.__get__(self)

		@text.setter
		def text(self, t):
			mc_lead.text.__set__(self, t)

	mc_n = 1000
	for mc_top, mc_pad, mc_end in (("", "", "\na: 1\n"), ("a: 1\n\n", "", ""), ("a:\n", "\t", "\n\tb: 1\n")):
		mc_text = [mc_top + "".join(f"{mc_pad}# c{i}\n" for i in range(k, k + mc_n)) + mc_end for k in (0, mc_n // 2)]
		shcl._Lead = McLead  # type: ignore[misc]
		try:
			mc_doc, mc_over = (shcl.Document.parse(t) for t in mc_text)
			McLead.reads = 0
			mc_doc.merge(mc_over)
			mc_took = McLead.reads
		finally:
			shcl._Lead = mc_lead  # type: ignore[misc]
		if mc_doc.to_canonical().count("# c") != mc_n + mc_n // 2:
			raise SystemExit(f"a merge of comments: some missing or written twice in {mc_text[0][:20]!r}")
		# The old way took over 800 reads a line here.
		if not 0 < mc_took < 50 * mc_n:
			raise SystemExit(f"a merge of comments: {mc_took} reads for {mc_n} lines a file of {mc_text[0][:20]!r}")

	test_id("dh050", "the_info_block_on_a_file_of_old_stamps_costs_what_it_does_on_comments")
	# Adding the info block to a file with many old Format lines or stamps wrote the whole text out once for each, so 16,000 took 32 to 45 s, and taking them out of one list in Go took 21 s more (2026122220441202). The rows are a stamp above each field, stamps among comments at the end, and titles of old blocks there. Held to comments that aren't stamps. Same files as in the other runners, but smaller, and the texts written and the looks at a comment are counted, so load can't flake it.
	ib_emit = shcl._Emit

	class IbEmit(shcl._Emit):
		__slots__ = ()
		made = 0

		def __init__(self, record):
			IbEmit.made += 1
			super().__init__(record)

	for ib_top, ib_line in (
		("", "## SHCL format 2.0\naN: 1\n"),
		("", "##    Format   3\naN: 1\n"),
		("a: 1\n\n", "## SHCL format 2.0\n# c\n"),
		("a: 1\n\n", "##    Format   3\n# c\n"),
		("a: 1\n\n", "## This config file format is SHCL.\n"),
	):
		shcl._Lead, shcl._Emit = McLead, IbEmit  # type: ignore[misc]
		try:
			ib_doc = shcl.Document.parse(ib_top + "".join(ib_line.replace("N", str(i)) for i in range(mc_n)))
			McLead.reads = IbEmit.made = 0
			ib_gone = ib_doc.set_banner(True)
		finally:
			shcl._Lead, shcl._Emit = mc_lead, ib_emit  # type: ignore[misc]
		if ib_gone != mc_n or not ib_doc.to_canonical().endswith(shcl.GEN_BANNER):
			raise SystemExit(f"the info block on old stamps: {ib_gone} came off for {ib_line!r}")
		# The old way wrote a text for each stamp, and read a title 500 times.
		if not 0 < IbEmit.made < 10 or not 0 < McLead.reads < 100 * mc_n:
			raise SystemExit(f"the info block on old stamps: {IbEmit.made} texts and {McLead.reads} reads for {mc_n} of {ib_line!r}")

	test_id("dh09g", "raw_blocks_with_no_field_cost_what_fields_do")
	# A raw block with no field over it leaves the comments above it waiting, and each such block looked through all of those for a kept field line, so 24,000 took 23 s (2026122300393384). Same file as in the other runners, but smaller, and the looks are counted, so load can't flake it.
	rb_field, rb_looks = shcl._is_field, [0]

	def rb_counted(text):
		rb_looks[0] += 1
		return rb_field(text)

	rb_n = 1000
	shcl._is_field = rb_counted
	try:
		rb_doc = shcl.Document.parse("# c\n~~~\nx\n~~~\n" * rb_n)
	finally:
		shcl._is_field = rb_field
	if [d.code for d in rb_doc.diagnostics()] != ["E006"] * rb_n:
		raise SystemExit(f"raw blocks with no field: {len(rb_doc.diagnostics())} diagnostics")
	# The old way took 500 looks a block here.
	if rb_looks[0] > 20 * rb_n:
		raise SystemExit(f"raw blocks with no field: {rb_looks[0]} looks for {rb_n} blocks")

	test_id("dh09h", "migrate_copies_no_rest_of_the_file_for_a_raw_block")
	# migrate copied every line after a raw block's first, once or twice for each block, so 80,000 blocks took 60 s (2026122300393437). The lines copied are counted, with and without from.
	class RbLines(list):
		copied = 0

		def __getitem__(self, at):
			got = list.__getitem__(self, at)
			if isinstance(at, slice):
				RbLines.copied += len(got)
			return got

	class RbText(str):
		split_up = 0

		def split(self, *args):
			RbText.split_up += 1
			return RbLines(str.split(self, *args))

	rb_text = "".join(f"q{i}: ~~~\n\tx\n\t~~~\n" for i in range(rb_n))
	for rb_from in (None, "2.0"):
		RbLines.copied = RbText.split_up = 0
		rb_got = shcl.migrate(RbText(rb_text), rb_from)
		if rb_got.text.count("~~~") != 2 * rb_n or not RbText.split_up:
			raise SystemExit(f"migrate of raw blocks, from {rb_from}: {RbText.split_up} splits")
		# The old way copied 1,500 lines a block here.
		if RbLines.copied > 20 * rb_n:
			raise SystemExit(f"migrate of raw blocks, from {rb_from}: {RbLines.copied} lines copied for {rb_n} blocks")

	test_id("dgzy2", "a_long_list_with_a_comment_on_each_item_writes_in_linear_time")
	# A list with a comment on every item is written in time linear in its length: each item looked through all of the comments for its own, so 60,000 took over a minute in Python (2026122218393554). Same files as in the other runners, but smaller, and the looks through the comments are counted, so load can't flake it.
	shcl._Trivia = RcTrivia  # type: ignore[misc]
	try:
		li_doc = shcl.Document.parse("a:\n" + "".join(f"\t- x{i} # c\n" for i in range(rc_n)))
	finally:
		shcl._Trivia = rc_trivia  # type: ignore[misc]
	RcLines.steps = 0
	if li_doc.to_canonical().count("  # c\n") != rc_n or not RcLines.steps:
		raise SystemExit(f"a long list: comments missing, or {RcLines.steps} steps")
	# The old way took 1,000 steps an item here.
	if RcLines.steps > 20 * rc_n:
		raise SystemExit(f"a long list: {RcLines.steps} steps for {rc_n} items")

	test_id("dg5c2", "a_migrate_load_from_older_of_a_major_3_stamp_names_the_lines_and_its_save_refuses")
	# A load with migrate and a from_ before this major, of a file whose stamp names this major and that loads with an error, reads it as it is, where the upgrade with the same from_ takes it as that format. So each line that upgrade rewrites gets E031 and counts lost, and the save raises SaveOldFormat naming the first, whatever the options. A clean file, which the upgrade leaves, gets none (2026120116172612). Same rows in every runner: text, from_, and the lines given E031.
	ks_rows = [
		("p: a, b\n## SHCL format 3.0\n", "2.0", [1]),
		("p: a, b\n##    Format   3\n", "2.0", [1]),
		# A pin's or 2.0's stamp is ignored since 2026120908123388, so the rows holding one are out.
		# ("p: a, b\n## SHCL format 3.0-a37\n", "1.1", [1]),
		# ("## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n", "2.0", [2, 3]),
		("## SHCL format 3.0\np: a,b\nk[x].n: 1\n", "2.0", [2, 3]),
		# ("## SHCL format 3.0-a37\np: a,b\nk[x].n: 1\n", "2.0", [2, 3]),
		("##    Format   3\np: a,b\nk[x].n: 1\n", "1.1", [2, 3]),
		# ("## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n", "1.1", [2, 3]),
		("## SHCL format 3.0\np: a,b\nq: 1\n", "2.0", []),
		# ("## SHCL format 3.0-9ef\np: a,b\n", "1.1", []),
		# ("## SHCL format 2.0\np: a,b\nk[x].n: 1\n", "1.1", []),
		("p: a, b\n## SHCL format 3.0\n", "3.0", []),
	]
	with tempfile.TemporaryDirectory() as ks_dir:
		ks_f = os.path.join(ks_dir, "m.shcl")

		def ks_put(text):
			with open(ks_f, "w", encoding="utf-8", newline="") as fh:
				fh.write(text)

		for ks_text, ks_from, ks_lines in ks_rows:
			for ks_keep in (False, True):
				ks_at = f"{ks_text!r} from {ks_from}, keep_lines {ks_keep}"
				ks_put(ks_text)
				ks_opts = shcl.LoadOptions(keep_lines=ks_keep, migrate=True, from_=ks_from)
				ks_doc, ks_st = shcl.Document.load_file_opts(ks_f, shcl.Strictness.Standard, ks_opts)
				ks_named = [d.line for d in ks_doc.diagnostics() if d.code == "E031" and d.severity is shcl.Severity.Error]
				if ks_named != ks_lines:
					raise SystemExit(f"{ks_at}: E031 on {ks_named}, want {ks_lines}")
				if not ks_lines:
					ks_doc.save_file_with(ks_f, shcl.SaveOptions(keep_lines=ks_keep, force=True, lossy=True))
					continue
				if ks_st is not shcl.FileStatus.HadErrors or ks_doc.lost_count() < len(ks_lines):
					raise SystemExit(f"{ks_at}: status {ks_st}, lost {ks_doc.lost_count()}")
				for ks_how in (shcl.SaveOptions(), shcl.SaveOptions(keep_lines=True), shcl.SaveOptions(lossy=True, force=True)):
					try:
						ks_doc.save_file_with(ks_f, ks_how)
						raise SystemExit(f"{ks_at}: save wrote")
					except shcl.SaveOldFormat as e:
						if e.line != ks_lines[0] or e.path != ks_f:
							raise SystemExit(f"{ks_at}: save {e}") from e
				try:
					ks_doc.to_text_keep_lines()
					raise SystemExit(f"{ks_at}: text call gave text")
				except shcl.SaveOldFormat as e:
					if e.line != ks_lines[0] or str(e.path):
						raise SystemExit(f"{ks_at}: text call {e}") from e
				with open(ks_f, encoding="utf-8", newline="") as fh:
					if fh.read() != ks_text:
						raise SystemExit(f"{ks_at}: file changed")
				try:
					shcl.Document.load_file_opts(ks_f, shcl.Strictness.Strict, ks_opts)
					raise SystemExit(f"{ks_at}: Strict load passed")
				except shcl.LoadError:
					pass
		# The upgrade the refusal names settles it, and the load reads the list the upgrade wrote.
		ks_put("## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n")
		shcl.upgrade_file(ks_f, "2.0", False)
		ks_doc, ks_st = shcl.Document.load_file_opts(ks_f, shcl.Strictness.Standard, shcl.LoadOptions(migrate=True, from_="2.0"))
		if ks_st is not shcl.FileStatus.Clean or ks_doc.read_string_array("p").value != ["a", "b"]:
			raise SystemExit(f"after upgrade: {ks_st}, {ks_doc.read_string_array('p').value}")
		ks_doc.save_file(ks_f)

	test_id("dg683", "a_migrate_load_with_a_pins_from_of_a_clean_file_stamped_3_0_reads_it_as_the_upgrade_leaves_it")
	# A load with migrate and a pin's from_, of a clean file stamped this format whole, reads it as it is, since the upgrade with the same from_ leaves such a file, and its save and a second such load read the same. One that loads with an error, or a pin's stamp, both convert (2026120321351036). Same rows in every runner: text, from_, path, and whether the upgrade leaves it.
	pl_rows = [
		("## SHCL format 3.0\np: a,b\n", "3.0-a37", "p", True),
		("## SHCL format 3.0\np: a,b\n", "3.0-f8e", "p", True),
		('d: "C:\\\\ok"\n## SHCL format 3.0\n', "3.0-1f8", "d", True),
		('t: "a\\tb"\n## SHCL format 3.0\n', "3.0-a37", "t", True),
		("## SHCL format 3.0\np: a,b\nq: x, y\n", "3.0-a37", "p", False),
		("## SHCL format 3.0-a37\np: a,b\n", "3.0-a37", "p", False),
	]
	with tempfile.TemporaryDirectory() as pl_dir:
		pl_f = os.path.join(pl_dir, "m.shcl")
		for pl_text, pl_from, pl_path, pl_left in pl_rows:
			for pl_keep in (False, True):
				pl_at = f"{pl_text!r} from {pl_from}, keep_lines {pl_keep}"
				with open(pl_f, "w", encoding="utf-8", newline="") as fh:
					fh.write(pl_text)
				pl_up = shcl.upgrade_dated(pl_text, os.path.getmtime(pl_f), pl_from, False)
				if pl_up.current != pl_left:
					raise SystemExit(f"{pl_at}: upgrade current {pl_up.current}")
				pl_want = shcl.Document.parse(pl_up.text).read_string(pl_path).value
				if pl_left and pl_want != shcl.Document.parse(pl_text).read_string(pl_path).value:
					raise SystemExit(f"{pl_at}: upgrade read {pl_want!r}")
				pl_opts = shcl.LoadOptions(keep_lines=pl_keep, migrate=True, from_=pl_from)
				pl_doc, pl_st = shcl.Document.load_file_opts(pl_f, shcl.Strictness.Standard, pl_opts)
				if pl_st is not shcl.FileStatus.Clean or pl_doc.read_string(pl_path).value != pl_want:
					raise SystemExit(f"{pl_at}: load {pl_st}, {pl_doc.read_string(pl_path).value!r}, want {pl_want!r}")
				pl_doc.save_file_with(pl_f, shcl.SaveOptions(keep_lines=pl_keep))
				pl_plain, _ = shcl.Document.load_file(pl_f)
				pl_again, _ = shcl.Document.load_file_opts(pl_f, shcl.Strictness.Standard, pl_opts)
				if pl_plain.read_string(pl_path).value != pl_want or pl_again.read_string(pl_path).value != pl_want:
					raise SystemExit(f"{pl_at}: after save {pl_plain.read_string(pl_path).value!r}, {pl_again.read_string(pl_path).value!r}")

	test_id("dgab2", "a_whole_stamp_beats_a_major_alone_or_a_pin_of_its_format")
	# Of 2 lines naming one format, the one naming it whole decides, wherever it is: beta1's `Format 3` in an info block above a `## SHCL format 3.0` stamp doesn't make the file a pin's, so the upgrade leaves it at any mtime (2026120517484212). Same rows in every runner: text, the line read, its raw name and what find_format gives.
	ws_block = "##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n##\n"
	ws_beta1 = "##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##\n"
	ws_body = 't: "a\\tb"\nw: "C:\\\\x"\n'
	ws_rows = [
		(ws_body + ws_block + "## SHCL format 3.0\n", 7, "3.0", "3.0"),
		(ws_body + ws_beta1 + "## SHCL format 3.0\n", 7, "3.0", "3.0"),
		("## SHCL format 3.0\n" + ws_body + ws_block, 1, "3.0", "3.0"),
		("## SHCL format 3.0-a37\n" + ws_body + "## SHCL format 3.0\n", 4, "3.0", "3.0"),
		# A pin's or 2.0's stamp is ignored since 2026120908123388, so it no longer decides over beta1's block or another line.
		# (ws_block + ws_body + "## SHCL format 3.0-1f8\n", 7, "3.0-1f8", "3.0-1f8"),
		# ("##    Format   3\n## SHCL format 3.0-a37\n" + ws_body, 2, "3.0-a37", "3.0-a37"),
		# ("##    Format   2\nx: 1\n## SHCL format 2.0\n", 3, "2.0", "2.0"),
	]
	for ws_text, ws_line, ws_raw, ws_want in ws_rows:
		ws_st = shcl.read_format_version(ws_text)
		if (ws_st.line, ws_st.raw) != (ws_line, ws_raw):
			raise SystemExit(f"{ws_text!r}: line {ws_st.line}, {ws_st.raw!r}")
		for ws_mtime in (None, 1790294400, 1791072000, 1796428800):
			if shcl.find_format(ws_text, ws_mtime) != ws_want:
				raise SystemExit(f"{ws_text!r} at {ws_mtime}: {shcl.find_format(ws_text, ws_mtime)!r}")
			if ws_want == "3.0":
				ws_up = shcl.upgrade_dated(ws_text, ws_mtime, None, False)
				if not ws_up.current or ws_up.text != ws_text:
					raise SystemExit(f"{ws_text!r} at {ws_mtime}: upgraded")

	test_id("dgay3", "a_whole_stamp_beats_another_spelling_of_its_format")
	# A stamp's number ranks as naming the format whole, or a pin, only spelled as it reads, so `3.00` or `03.0` beside a `3.0` stamp ranks as a major alone, and the order of a file's format lines never decides, but for 2 pins (2026120716044615). A newer format's name still wins either way. Same rows in every runner.
	ow_body = 't: "a\\tb"\np: "C:\\\\x"\n'
	ow_times = (None, 1790294400, 1791201600, 1796428800)
	for ow_odd in ("3.00", "03.0", "3.000", "0003.0", "03.00", "3.00-a37", "03.0-a37"):
		for ow_head in (shcl.STAMP_HEAD, shcl.FORMAT_LINE_HEAD):
			for ow_below in (False, True):
				ow_text = ow_body + (f"## SHCL format 3.0\n{ow_head}{ow_odd}\n" if ow_below else f"{ow_head}{ow_odd}\n## SHCL format 3.0\n")
				ow_st = shcl.read_format_version(ow_text)
				if (ow_st.line, ow_st.raw) != (3 if ow_below else 4, "3.0"):
					raise SystemExit(f"{ow_text!r}: line {ow_st.line}, {ow_st.raw!r}")
				for ow_m in ow_times:
					ow_up = shcl.upgrade_dated(ow_text, ow_m, None, False)
					if shcl.find_format(ow_text, ow_m) != "3.0" or not ow_up.current or ow_up.text != ow_text:
						raise SystemExit(f"{ow_text!r} at {ow_m}: {shcl.find_format(ow_text, ow_m)!r}, upgraded")
	ow_names = ("3", "3.0", "3.00", "03.0", "0003.0", "3.0-a37", "03.0-a37", "3.00-a37", "3.0-1f8", "3.1", "03.1", "1", "1.00", "01.0", "1.1", "1.01", "2", "2.0", "02.0")
	for ow_i, ow_a in enumerate(ow_names):
		for ow_b in ow_names[ow_i + 1:]:
			if {ow_a, ow_b} == {"3.0-a37", "3.0-1f8"}:
				continue
			ow_x = f"## SHCL format {ow_a}\n{ow_body}## SHCL format {ow_b}\n"
			ow_y = f"## SHCL format {ow_b}\n{ow_body}## SHCL format {ow_a}\n"
			for ow_m in ow_times:
				ow_ux, ow_uy = shcl.upgrade_dated(ow_x, ow_m, None, False), shcl.upgrade_dated(ow_y, ow_m, None, False)
				ow_vx = [ow_l for ow_l in ow_ux.text.split("\n") if not ow_l.startswith("#")]
				ow_vy = [ow_l for ow_l in ow_uy.text.split("\n") if not ow_l.startswith("#")]
				if shcl.find_format(ow_x, ow_m) != shcl.find_format(ow_y, ow_m) or ow_ux.current != ow_uy.current or ow_vx != ow_vy:
					raise SystemExit(f"{ow_a} and {ow_b} at {ow_m}: {shcl.find_format(ow_x, ow_m)!r} {ow_vx!r}, swapped {shcl.find_format(ow_y, ow_m)!r} {ow_vy!r}")
	for ow_text in (ow_body + "## SHCL format 3.1\n## SHCL format 3.0\n", ow_body + "## SHCL format 3.0\n## SHCL format 3.1\n"):
		if shcl.read_format_version(ow_text).raw != "3.1" or shcl.find_format(ow_text, None) is not None or not shcl.Document.parse(ow_text).newer_format():
			raise SystemExit(f"{ow_text!r}: not newer")
		try:
			shcl.Document.parse_keep_lines(ow_text, shcl.Strictness.Standard).to_text_keep_lines()
			raise SystemExit(f"{ow_text!r}: saved")
		except shcl.SaveTooNew:
			pass
	with tempfile.TemporaryDirectory() as ow_dir:
		ow_f = os.path.join(ow_dir, "o.shcl")
		for ow_text in (ow_body + "## SHCL format 3.00\n## SHCL format 3.0\n", ow_body + "## SHCL format 3.0\n## SHCL format 3.00\n"):
			with open(ow_f, "w", newline="") as ow_h:
				ow_h.write(ow_text)
			os.utime(ow_f, (1791201600, 1791201600))
			ow_plain, _ = shcl.Document.load_file(ow_f)
			ow_doc, _ = shcl.Document.load_file_opts(ow_f, shcl.Strictness.Standard, shcl.LoadOptions(migrate=True))
			if (ow_doc.read_string("t").value, ow_doc.read_string("p").value) != (ow_plain.read_string("t").value, ow_plain.read_string("p").value) or ow_plain.read_string("t").value != "a\\tb":
				raise SystemExit(f"{ow_text!r}: load with migrate {ow_doc.read_string('t').value!r} {ow_doc.read_string('p').value!r}")

	test_id("dgdds", "a_written_stamp_decides_and_any_other_is_ignored")
	# Only a stamp shcl has written decides a file's format: `## SHCL format 3.0`, `##    Format   3.0` and beta1's `##    Format   3`, or one naming a newer format. Any other stamp line, as an older format's, a pin's or another spelling, under either head and wherever it is, changes nothing the stamp read decides, beside each written stamp or none, at any mtime. Of written stamps the newest decides, and a newer format's beats them. With a written stamp the content never decides (2026120908123388). Rust's a_written_stamp_decides_and_any_other_is_ignored has the same rows.
	wr_body = "l: a, b\nq: a,b\n"
	wr_times = (None, 1787227200, 1791201600, 1796428800)
	wr_ignored = ("2.0", "1.1", "1.0", "2", "1", "2.1", "0", "3.0-a37", "3.0-1f8", "3.0-zzz", "1.1-zzz", "3.00", "03.0")
	wr_bases = (("", ""), ("", "## SHCL format 3.0\n"), ("##    Format   3\n", ""), ("##    Format   3.0\n", ""))
	wr_n = 0
	for wr_top, wr_end in wr_bases:
		for wr_odd in wr_ignored:
			for wr_head in (shcl.STAMP_HEAD, shcl.FORMAT_LINE_HEAD):
				for wr_first in (True, False):
					wr_line = f"{wr_head}{wr_odd}\n"
					if wr_first:
						wr_text, wr_control = wr_line + wr_top + wr_body + wr_end, "# c\n" + wr_top + wr_body + wr_end
					else:
						wr_text, wr_control = wr_top + wr_body + wr_line + wr_end, wr_top + wr_body + "# c\n" + wr_end
					wr_a, wr_b = shcl.read_format_version(wr_text), shcl.read_format_version(wr_control)
					if (wr_a.status, wr_a.raw, wr_a.line) != (wr_b.status, wr_b.raw, wr_b.line):
						raise SystemExit(f"{wr_text!r}: read {wr_a}, control {wr_b}")
					for wr_m in wr_times:
						wr_n += 1
						wr_x, wr_y = shcl.upgrade_dated(wr_text, wr_m, None, False), shcl.upgrade_dated(wr_control, wr_m, None, False)
						wr_got = (shcl.find_format(wr_text, wr_m), shcl.unconverted_line(wr_text, wr_m), wr_x.current, wr_x.errors_left)
						wr_want = (shcl.find_format(wr_control, wr_m), shcl.unconverted_line(wr_control, wr_m), wr_y.current, wr_y.errors_left)
						if wr_got != wr_want:
							raise SystemExit(f"{wr_text!r} at {wr_m}: {wr_got}, control {wr_want}")
	if wr_n != 832:
		raise SystemExit(f"{wr_n} cases")
	# 2 ignored lines read as none at all (2026120819370936).
	wr_both = f"## SHCL format 1.1-zzz\n{wr_body}## SHCL format 2.1\n"
	wr_none = f"# c\n{wr_body}# c\n"
	if shcl.read_format_version(wr_both).status is not shcl.Status.NotFound:
		raise SystemExit(f"both: {shcl.read_format_version(wr_both)}")
	for wr_m in wr_times:
		if (shcl.unconverted_line(wr_both, wr_m), shcl.find_format(wr_both, wr_m)) != (shcl.unconverted_line(wr_none, wr_m), shcl.find_format(wr_none, wr_m)):
			raise SystemExit(f"both at {wr_m}")
	# The newest written stamp decides, then the first; a newer format's beats them.
	for wr_text, wr_at, wr_raw in (
		(f"##    Format   3\n{wr_body}## SHCL format 3.0\n", 4, "3.0"),
		(f"## SHCL format 3.0\n{wr_body}##    Format   3\n", 1, "3.0"),
		(f"##    Format   3.0\n{wr_body}## SHCL format 3.0\n", 1, "3.0"),
		(f"##    Format   3\n{wr_body}##    Format   3\n", 1, "3"),
		(f"## SHCL format 3.0\n{wr_body}## SHCL format 3.1\n", 4, "3.1"),
		(f"## SHCL format 5.4\n{wr_body}##    Format   3.0\n", 1, "5.4"),
		(f"##    Format   4\n{wr_body}## SHCL format 5.4-x9\n", 4, "5.4-x9"),
		(f"## SHCL format 2.0\n{wr_body}## SHCL format 4\n", 4, "4"),
	):
		wr_st = shcl.read_format_version(wr_text)
		if (wr_st.status, wr_st.line, wr_st.raw) != (shcl.Status.Good, wr_at, wr_raw):
			raise SystemExit(f"{wr_text!r}: read {wr_st}")
		wr_newer = not wr_raw.startswith("3") or wr_raw == "3.1"
		if shcl.Document.parse(wr_text).newer_format() != wr_newer:
			raise SystemExit(f"{wr_text!r}: newer_format")
		for wr_m in wr_times:
			wr_fwant = None if wr_newer else "3.0" if wr_raw == "3.0" else shcl.find_format(f"##    Format   3\n{wr_body}", wr_m)
			if shcl.find_format(wr_text, wr_m) != wr_fwant:
				raise SystemExit(f"{wr_text!r} at {wr_m}: {shcl.find_format(wr_text, wr_m)!r}, want {wr_fwant!r}")
	# With a written stamp, content another format reads is still this format's, with its errors.
	wr_text = f"a: 1, 2\nb: \"x\\ty\"\n{wr_body}## SHCL format 3.0\n"
	for wr_m in wr_times:
		if shcl.find_format(wr_text, wr_m) != "3.0" or shcl.unconverted_line(wr_text, wr_m) is not None or not shcl.upgrade_dated(wr_text, wr_m, None, False).current:
			raise SystemExit(f"content at {wr_m}")

	# Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. a_written_stamp_decides_and_any_other_is_ignored pins the rule.
	# test_id("dgbzk", "a_major_3_stamp_naming_no_format_never_outranks_a_real_one")
	# # A pin no row has, as `3.0-zzz`, names no format, so beside a real `2.0`, `1.1` or `3.0-a37` stamp it ranks below it in either order, across majors too, and a plain save refuses as older. Alone it still counts (2026120814031676). Same rows in every runner.
	# m3_body = "l: a, b\nq: a,b\n"
	# m3_recent = 1796428800
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# for m3_real in ("2.0", "1.1", "3.0-a37"):
	# 	for m3_odd in ("3.0-zzz", "3.0-a99", "3.0-1"):
	# 		for m3_real_first in (True, False):
	# 			m3_text = f"## SHCL format {m3_real}\n{m3_body}## SHCL format {m3_odd}\n" if m3_real_first else f"## SHCL format {m3_odd}\n{m3_body}## SHCL format {m3_real}\n"
	# 			m3_st = shcl.read_format_version(m3_text)
	# 			if (m3_st.line, m3_st.raw) != (1 if m3_real_first else 4, m3_real):
	# 				raise SystemExit(f"{m3_text!r}: line {m3_st.line}, {m3_st.raw!r}")
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 			if shcl.find_format(m3_text, m3_recent) != m3_real:
	# 				raise SystemExit(f"{m3_text!r}: find {shcl.find_format(m3_text, m3_recent)!r}")
	# 			if shcl.unconverted_line(m3_text, m3_recent) != 2:
	# 				raise SystemExit(f"{m3_text!r}: unconverted {shcl.unconverted_line(m3_text, m3_recent)!r}")
	# m3_text = f"{m3_body}## SHCL format 3.0-zzz\n"
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# if shcl.read_format_version(m3_text).raw != "3.0-zzz" or shcl.unconverted_line(m3_text, m3_recent) is not None:
	# 	raise SystemExit(f"{m3_text!r}: lone pin no row has")
	#
	# test_id("dgc85", "a_pin_suffixed_stamp_naming_no_format_is_a_no_op_beside_a_real_one")
	# # The stamp ranking class as a property: a line with a pin suffix that isn't spelled exactly as a row's name, as `3.00-zzz`, `03.0-a37` or `1.0-1`, names no format, so beside a real stamp, in either order and under either head, it changes nothing the stamp read decides: the real line is read, and find_format and unconverted_line give what they give with a comment there. Alone it still reads (2026120818280604). Same generated rows in every runner.
	# ps_body = "l: a, b\nq: a,b\n"
	# ps_recent = 1796428800
	# ps_odds = []
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# for ps_m in ("1", "2", "3"):
	# 	for ps_major in (ps_m, "0" + ps_m):
	# 		for ps_minor in ("0", "00", "1"):
	# 			for ps_pin in ("zzz", "a99", "1", "a37", "1f8", "231"):
	# 				ps_odd = f"{ps_major}.{ps_minor}-{ps_pin}"
	# 				if (ps_m == "3" and ps_minor == "1") or any(n == ps_odd for n, _ in shcl.FORMAT_NAMES):
	# 					continue
	# 				ps_odds.append(ps_odd)
	# if len(ps_odds) != 93:
	# 	raise SystemExit(f"{len(ps_odds)} odd spellings")
	# ps_i = 0
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# for ps_odd in ps_odds:
	# 	ps_lone = f"{ps_body}## SHCL format {ps_odd}\n"
	# 	if shcl.read_format_version(ps_lone).raw != ps_odd:
	# 		raise SystemExit(f"{ps_lone!r}: lone")
	# 	for ps_real in ("2.0", "1.1", "1.0", "2", "3.0-a37", "3.0", "3"):
	# 		for ps_real_first in (True, False):
	# 			ps_head = shcl.STAMP_HEAD if ps_i % 2 == 0 else shcl.FORMAT_LINE_HEAD
	# 			ps_mtime = None if ps_i % 3 == 0 else ps_recent
	# 			ps_i += 1
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 			if ps_real_first:
	# 				ps_text = f"## SHCL format {ps_real}\n{ps_body}{ps_head}{ps_odd}\n"
	# 				ps_control = f"## SHCL format {ps_real}\n{ps_body}# c\n"
	# 			else:
	# 				ps_text = f"{ps_head}{ps_odd}\n{ps_body}## SHCL format {ps_real}\n"
	# 				ps_control = f"# c\n{ps_body}## SHCL format {ps_real}\n"
	# 			ps_st = shcl.read_format_version(ps_text)
	# 			if (ps_st.line, ps_st.raw) != (1 if ps_real_first else 4, ps_real):
	# 				raise SystemExit(f"{ps_text!r}: line {ps_st.line}, {ps_st.raw!r}")
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 			if shcl.find_format(ps_text, ps_mtime) != shcl.find_format(ps_control, ps_mtime):
	# 				raise SystemExit(f"{ps_text!r}: find {shcl.find_format(ps_text, ps_mtime)!r}")
	# 			if shcl.unconverted_line(ps_text, ps_mtime) != shcl.unconverted_line(ps_control, ps_mtime):
	# 				raise SystemExit(f"{ps_text!r}: unconverted {shcl.unconverted_line(ps_text, ps_mtime)!r}")
	# if ps_i != 1302:
	# 	raise SystemExit(f"{ps_i} cases")
	#
	# test_id("dgbn0", "a_stamp_naming_no_format_never_outranks_a_real_one")
	# # A stamp line naming no format shcl has, as `2.1` beside `2.0` or `1.10` beside `1.0`, ranks below one that names a format, in either order, so the real stamp decides and a plain save of the file refuses as older. Alone it's still no stamp, and a newer format's name still wins (2026120723083867). Same rows in every runner.
	# ns_body = "l: a, b\nq: a,b\n"
	# ns_recent = 1796428800
	# ns_rows = (
	# 	("2.0", shcl.STAMP_HEAD, "2.1", "2.0"),
	# 	("2.0", shcl.STAMP_HEAD, "2.01", "2.0"),
	# 	("2.0", shcl.STAMP_HEAD, "2.5", "2.0"),
	# 	("2.0", shcl.STAMP_HEAD, "02.1", "2.0"),
	# 	("2.0", shcl.FORMAT_LINE_HEAD, "2.1", "2.0"),
	# 	("2", shcl.STAMP_HEAD, "2.1", "2.0"),
	# 	("1.1", shcl.STAMP_HEAD, "1.2", "1.1"),
	# 	("1.1", shcl.FORMAT_LINE_HEAD, "1.2", "1.1"),
	# 	("1.0", shcl.STAMP_HEAD, "1.10", "1.0"),
	# 	("1.1", shcl.STAMP_HEAD, "2.1", "1.1"),
	# )
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# for ns_real, ns_head, ns_odd, ns_want in ns_rows:
	# 	ns_control = f"## SHCL format {ns_real}\n{ns_body}"
	# 	for ns_real_first in (True, False):
	# 		ns_text = f"## SHCL format {ns_real}\n{ns_body}{ns_head}{ns_odd}\n" if ns_real_first else f"{ns_head}{ns_odd}\n{ns_body}## SHCL format {ns_real}\n"
	# 		ns_st = shcl.read_format_version(ns_text)
	# 		if (ns_st.line, ns_st.raw) != (1 if ns_real_first else 4, ns_real):
	# 			raise SystemExit(f"{ns_text!r}: line {ns_st.line}, {ns_st.raw!r}")
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 		for ns_m in (None, ns_recent):
	# 			if shcl.find_format(ns_text, ns_m) != ns_want:
	# 				raise SystemExit(f"{ns_text!r} at {ns_m}: {shcl.find_format(ns_text, ns_m)!r}")
	# 		if shcl.unconverted_line(ns_text, ns_recent) != 2:
	# 			raise SystemExit(f"{ns_text!r}: unconverted {shcl.unconverted_line(ns_text, ns_recent)!r}")
	# 		ns_up, ns_was = shcl.upgrade_dated(ns_text, ns_recent, None, False), shcl.upgrade_dated(ns_control, ns_recent, None, False)
	# 		ns_vu = [ns_l for ns_l in ns_up.text.split("\n") if not ns_l.startswith("#")]
	# 		ns_vw = [ns_l for ns_l in ns_was.text.split("\n") if not ns_l.startswith("#")]
	# codeql[py/commented-out-code] a test commented out with its reason above, since old tests aren't deleted
	# 		if ns_up.current or ns_vu != ns_vw:
	# 			raise SystemExit(f"{ns_text!r}: upgraded {ns_up.text!r}, control {ns_was.text!r}")
	# for ns_odd in ("2.1", "1.2", "1.10"):
	# 	ns_text = f"{ns_body}## SHCL format {ns_odd}\n"
	# 	if shcl.read_format_version(ns_text).raw != ns_odd or shcl.unconverted_line(ns_text, ns_recent) is not None:
	# 		raise SystemExit(f"{ns_text!r}: alone")
	# for ns_text in (f"## SHCL format 2.0\n{ns_body}## SHCL format 3.1\n", f"## SHCL format 3.1\n{ns_body}## SHCL format 2.0\n"):
	# 	if shcl.read_format_version(ns_text).raw != "3.1" or shcl.find_format(ns_text, None) is not None:
	# 		raise SystemExit(f"{ns_text!r}: not newer")
	# with tempfile.TemporaryDirectory() as ns_dir:
	# 	ns_f = os.path.join(ns_dir, "n.shcl")
	# 	ns_text = f"## SHCL format 2.0\n{ns_body}## SHCL format 2.1\n"
	# 	with open(ns_f, "w", encoding="utf-8", newline="") as fh:
	# 		fh.write(ns_text)
	# 	os.utime(ns_f, (ns_recent, ns_recent))
	# 	ns_doc, _ = shcl.Document.load_file(ns_f)
	# 	try:
	# 		ns_doc.save_file(ns_f)
	# 		raise SystemExit(f"{ns_text!r}: save wrote")
	# 	except shcl.SaveOldFormat as e:
	# 		if e.line != 2 or e.path != ns_f:
	# 			raise SystemExit(f"{ns_text!r}: save {e}") from e
	# 	with open(ns_f, encoding="utf-8", newline="") as fh:
	# 		if fh.read() != ns_text:
	# 			raise SystemExit(f"{ns_text!r}: file changed")

	test_id("dg6kf", "a_pins_from_leaves_a_file_stamped_newer_as_it_is")
	# A pin's from_ leaves a file whose stamp names a newer format as it is, in migrate and in a load with migrate, as the upgrade with that from_ does, so the load reads as a plain load, H006 included (2026120414400080, 2026120414123149). Same rows in every runner: text, from_ and path.
	nw_body = 'x: a, b\nt: "a\\tb"\n'
	nw_rows = [
		(nw_body + "## SHCL format 4.0\n", "3.0-1f8", "x"),
		(nw_body + "## SHCL format 4.0\n", "3.0-a37", "t"),
		(nw_body + "## SHCL format 3.1\n", "3", "x"),
		(nw_body + "##    Format   4\n", "3.0-30d", "t"),
		("## SHCL format 4\nx: a, b\n", "3.0-a37", "x"),
		("## SHCL format 3.1\nx: a,b\n", "3.0-f8e", "x"),
		("## SHCL format 3.0\np: a,b\n## SHCL format 4.0\n", "3.0-b10", "p"),
		("##    Format   4\np: a,b\n", "3.0-a37", "p"),
	]

	def nw_diags(d):
		return [(x.line, x.code) for x in d.diagnostics()]

	with tempfile.TemporaryDirectory() as nw_dir:
		nw_f = os.path.join(nw_dir, "n.shcl")
		for nw_text, nw_from, nw_path in nw_rows:
			nw_at = f"{nw_text!r} from {nw_from}"
			for nw_m in (shcl.migrate(nw_text, nw_from), shcl.migrate_unstamped(nw_text, nw_from)):
				if not nw_m.current or nw_m.text != nw_text:
					raise SystemExit(f"{nw_at}: migrate {nw_m.current} {nw_m.text!r}")
			if not shcl.upgrade_dated(nw_text, None, nw_from, False).current:
				raise SystemExit(f"{nw_at}: upgrade not current")
			with open(nw_f, "w", encoding="utf-8", newline="") as fh:
				fh.write(nw_text)
			nw_plain, nw_plain_st = shcl.Document.load_file(nw_f)
			if not any(c == "H006" for _, c in nw_diags(nw_plain)):
				raise SystemExit(f"{nw_at}: plain load {nw_diags(nw_plain)}")
			nw_want = nw_plain.read_string(nw_path)
			for nw_keep in (False, True):
				nw_doc, nw_st = shcl.Document.load_file_opts(nw_f, shcl.Strictness.Standard, shcl.LoadOptions(keep_lines=nw_keep, migrate=True, from_=nw_from))
				nw_got = nw_doc.read_string(nw_path)
				if nw_st is not nw_plain_st or nw_diags(nw_doc) != nw_diags(nw_plain) or (nw_got.value, nw_got.status) != (nw_want.value, nw_want.status):
					raise SystemExit(f"{nw_at}, keep {nw_keep}: load {nw_st} {nw_diags(nw_doc)} {nw_got.value!r}, want {nw_plain_st} {nw_diags(nw_plain)} {nw_want.value!r}")

	test_id("dg6mk", "a_raw_body_line_like_a_format_line_that_the_conversion_changes_refuses_the_save")
	# A raw body line that starts like a Format line or stamp is a value no save rewrites, so where the conversion changes it, unconverted_line names it and the save refuses, as for any other line. After a load with migrate and a from_ before this major, of a file stamped this major, it gets E031 and the save refuses. Only the line read_format_version finds is skipped as the stamp (2026120415341996). Same rows in every runner: text, mtime, from_ (empty for a plain load), and the line named.
	rb_nov20 = 1795176000  # 2026-11-20 12:00
	rb_rows = [
		# A plain load's rows were stamped 2.0, which is ignored since 2026120908123388, so at a recent mtime nothing is older.
		# ("## SHCL format 2.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", rb_nov20, "", 3),
		# ("## SHCL format 2.0\nr: ~~~\n\t## SHCL format 2.0 is the old one\n~~~\n\t~~~\nx: 1\n", rb_nov20, "", 3),
		# ("## SHCL format 2.0\nr: ~~~\n\t# Format 2\n~~~\n\t~~~\nx: 1\n", rb_nov20, "", 3),
		("## SHCL format 3.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", rb_nov20, "2.0", 3),
		("## SHCL format 3.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", rb_nov20, "1.0", 3),
	]
	with tempfile.TemporaryDirectory() as rb_dir:
		rb_f = os.path.join(rb_dir, "m.shcl")
		for rb_text, rb_mtime, rb_from, rb_line in rb_rows:
			rb_at = f"{rb_text!r} from {rb_from!r}"
			with open(rb_f, "w", encoding="utf-8", newline="") as fh:
				fh.write(rb_text)
			os.utime(rb_f, (rb_mtime, rb_mtime))
			rb_doc, _ = shcl.Document.load_file_opts(rb_f, shcl.Strictness.Standard, shcl.LoadOptions(migrate=bool(rb_from), from_=rb_from or None))
			if not rb_from:
				if shcl.unconverted_line(rb_text, rb_mtime) != rb_line:
					raise SystemExit(f"{rb_at}: unconverted_line {shcl.unconverted_line(rb_text, rb_mtime)}, want {rb_line}")
			else:
				rb_named = [d.line for d in rb_doc.diagnostics() if d.code == "E031"]
				if rb_named[:1] != [rb_line]:
					raise SystemExit(f"{rb_at}: E031 on {rb_named}, want {rb_line} first")
			try:
				rb_doc.save_file(rb_f)
				raise SystemExit(f"{rb_at}: save wrote")
			except shcl.SaveOldFormat as e:
				if e.line != rb_line:
					raise SystemExit(f"{rb_at}: save {e}") from e
			with open(rb_f, encoding="utf-8", newline="") as fh:
				if fh.read() != rb_text:
					raise SystemExit(f"{rb_at}: file changed")

	test_id("dg4h4", "a_save_of_an_older_format_file_refuses_and_names_the_line")
	# A save of a document loaded from a file found to be an older format, one the upgrade without from_ would convert, raises SaveOldFormat and names the line, rather than putting this format's stamp over lines it never converted. So does to_text_keep_lines, and no save option overrides it. After a load with migrate, only a line the upgrade with the same from_ names does. A file the upgrade leaves, or only restamps, saves as before, and so does a parse (2026120215010501). Same rows in every runner: text, mtime, the load (0 plain, 1 keep_lines, 2 migrate, 3 migrate and keep_lines), and the line named, 0 for none.
	os_v20 = 1787227200  # 2026-08-20 12:00
	os_a37 = 1791201600  # 2026-10-05 12:00
	os_9ef = 1792497600  # 2026-10-20 12:00
	os_a65 = 1793534400  # 2026-11-01 12:00
	os_dec1 = 1796126400  # 2026-12-01 12:00
	os_idx = "srv:\n\t- web\nsrv(0).tls: on\nb: 1\n"
	os_rows = [
		# The rows stamped 2.0 or with a pin are out: such a stamp is ignored since 2026120908123388.
		# ("## SHCL format 2.0\na: x, y\nb: 1\n", os_dec1, 0, 2),
		# ("## SHCL format 2.0\na: x, y\nb: 1\n", os_dec1, 1, 2),
		("a: x, y\nb: 1\n", os_v20, 0, 1),
		# ("## SHCL format 3.0-a37\na: x, y\nb: 1\n", os_dec1, 1, 2),
		# ("## SHCL format 2.0\np: a,b\nq: x, y\n", os_dec1, 0, 2),
		# ("##    Format   2\nb: 1\na: x, y\n", os_dec1, 1, 3),
		("b: 1\na: \"x\\ty\"\n", os_a37, 0, 2),
		(os_idx, os_9ef, 0, 3),
		(os_idx, os_9ef, 2, 3),
		(os_idx, os_9ef, 3, 3),
		(os_idx, os_a65, 1, 0),
		# ("## SHCL format 2.0\np: a\nb: 1\n", os_dec1, 1, 0),
		("p: a\nb: 1\n", os_v20, 0, 0),
		("a: x, y\nb: 1\n## SHCL format 3.0\n", os_v20, 1, 0),
		("a: x, y\nb: 1\n", os_dec1, 0, 0),
		("##    Format   3\nsrv:\n\t- web\nsrv(0).tls: on\nb: 1\n", os_dec1, 0, 0),
		("##    Format   3\nsrv:\n\t- web\nsrv(0).tls: on\nb: 1\n", os_9ef, 1, 4),
		("a: x, y\nb: 1\n", os_v20, 2, 0),
		("a: x, y\nb: 1\n", os_v20, 3, 0),
		# ("## SHCL format 2.0\np: a,b\nb: 1\n", os_dec1, 3, 0),
	]
	with tempfile.TemporaryDirectory() as os_dir:
		os_f = os.path.join(os_dir, "f.shcl")

		def os_put(text, mtime):
			with open(os_f, "w", encoding="utf-8", newline="") as fh:
				fh.write(text)
			os.utime(os_f, (mtime, mtime))

		def os_file():
			with open(os_f, encoding="utf-8", newline="") as fh:
				return fh.read()

		for os_text, os_mtime, os_load, os_line in os_rows:
			os_at = f"{os_text!r} at {os_mtime}, load {os_load}"
			if os_load < 2 and shcl.unconverted_line(os_text, os_mtime) != (os_line or None):
				raise SystemExit(f"{os_at}: unconverted_line {shcl.unconverted_line(os_text, os_mtime)}, want {os_line}")
			os_put(os_text, os_mtime)
			os_doc, _ = shcl.Document.load_file_opts(os_f, shcl.Strictness.Standard, shcl.LoadOptions(keep_lines=os_load % 2 == 1, migrate=os_load >= 2))
			if os_doc.set_int("b", 2) != shcl.SetStatus.Ok:
				raise SystemExit(f"{os_at}: set refused")
			if not os_line:
				os_doc.to_text_keep_lines()
				os_doc.save_file_keep_lines(os_f)
				if "b: 2" not in os_file():
					raise SystemExit(f"{os_at}: wrote {os_file()!r}")
				continue
			try:
				os_doc.to_text_keep_lines()
				raise SystemExit(f"{os_at}: text call gave text")
			except shcl.SaveOldFormat as e:
				if e.line != os_line or str(e.path):
					raise SystemExit(f"{os_at}: text call {e}") from e
			for os_how in (shcl.SaveOptions(), shcl.SaveOptions(keep_lines=True), shcl.SaveOptions(lossy=True, force=True), shcl.SaveOptions(banner=True)):
				try:
					os_doc.save_file_with(os_f, os_how)
					raise SystemExit(f"{os_at}: save wrote")
				except shcl.SaveOldFormat as e:
					if e.line != os_line or e.path != os_f:
						raise SystemExit(f"{os_at}: save {e}") from e
			os_doc.set_banner(False)
			try:
				os_doc.save_file(os_f)
				raise SystemExit(f"{os_at}: save after banner off wrote")
			except shcl.SaveOldFormat as e:
				if e.line != os_line:
					raise SystemExit(f"{os_at}: save after banner off {e}") from e
			if os_file() != os_text:
				raise SystemExit(f"{os_at}: file now {os_file()!r}")
			# The text holds no file, so its save is the caller's.
			shcl.Document.parse_keep_lines(os_text, shcl.Strictness.Loose).to_text_keep_lines()
		# The upgrade the message names converts it, and the save then goes.
		os_put("## SHCL format 2.0\na: x, y\nb: 1\n", os_dec1)
		shcl.upgrade_file(os_f, None, False)
		os_doc, _ = shcl.Document.load_file_keep_lines(os_f, shcl.Strictness.Standard)
		os_doc.set_int("b", 2)
		if not os_doc.save_file_keep_lines(os_f) or "\na: [x, y]\nb: 2\n" not in os_file():
			raise SystemExit(f"after upgrade: {os_file()!r}")

	test_id("dgq7c", "a_merge_of_an_older_format_layer_refuses_its_save")
	# A merged document has its layers' lines, so a save of it refuses as the save of a layer found to be an older format would, naming that layer's line, rather than putting this format's stamp over them. So does to_text_keep_lines, a parse merged with such a layer, and a merge of the merged document. The document's own line comes first. A layer loaded with migrate saves as before unless its upgrade still names a line, and one this format reads saves as before (2026121611320932). Same rows in every runner: base text and mtime, layer text and mtime, whether the layer loads with migrate, the line the merged save names, 0 for none, and the line the layer alone names.
	mo_v20 = 1787227200  # 2026-08-20 12:00
	mo_dec1 = 1796126400  # 2026-12-01 12:00
	mo_base = "z: 1\n## SHCL format 3.0\n"
	mo_old = "a: x, y\nq: 2\n"
	mo_rows = [
		(mo_base, mo_dec1, mo_old, mo_v20, False, 1, 1),
		(mo_base, mo_dec1, "q: 2\na: x, y\n", mo_v20, False, 2, 2),
		("b: 1\na: x, y\n", mo_v20, mo_old, mo_v20, False, 2, 1),
		(mo_base, mo_dec1, mo_old, mo_v20, True, 0, 0),
		(mo_base, mo_dec1, mo_old, mo_dec1, False, 0, 0),
		(mo_base, mo_dec1, "srv:\n\t- web\nsrv(0).tls: on\nb: 1\n", 1792497600, True, 3, 3),
	]
	with tempfile.TemporaryDirectory() as mo_dir:
		mo_f = os.path.join(mo_dir, "base.shcl")
		mo_g = os.path.join(mo_dir, "over.shcl")
		mo_fresh = os.path.join(mo_dir, "fresh.shcl")

		def mo_put(path, text, mtime):
			with open(path, "w", encoding="utf-8", newline="") as fh:
				fh.write(text)
			os.utime(path, (mtime, mtime))

		for mo_btext, mo_bmtime, mo_otext, mo_omtime, mo_migrate, mo_line, mo_lline in mo_rows:
			mo_at = f"{mo_btext!r} at {mo_bmtime}, {mo_otext!r} at {mo_omtime}, migrate {mo_migrate}"
			mo_put(mo_f, mo_btext, mo_bmtime)
			mo_put(mo_g, mo_otext, mo_omtime)
			if os.path.exists(mo_fresh):
				os.remove(mo_fresh)
			mo_doc, _ = shcl.Document.load_file(mo_f)
			mo_over, _ = shcl.Document.load_file_opts(mo_g, shcl.Strictness.Standard, shcl.LoadOptions(migrate=mo_migrate))
			mo_doc.merge(mo_over)
			mo_parsed = shcl.Document.parse("")
			mo_parsed.merge(mo_over)
			mo_twice = shcl.Document.parse("")
			mo_twice.merge(mo_doc)
			if not mo_line:
				mo_doc.to_text_keep_lines()
				mo_doc.save_file(mo_f)
				mo_parsed.save_file(mo_fresh)
				continue
			try:
				mo_doc.to_text_keep_lines()
				raise SystemExit(f"{mo_at}: text call gave text")
			except shcl.SaveOldFormat as e:
				if e.line != mo_line or str(e.path):
					raise SystemExit(f"{mo_at}: text call {e}") from e
			try:
				mo_doc.save_file(mo_f)
				raise SystemExit(f"{mo_at}: save wrote")
			except shcl.SaveOldFormat as e:
				if e.line != mo_line or e.path != mo_f:
					raise SystemExit(f"{mo_at}: save {e}") from e
			with open(mo_f, encoding="utf-8", newline="") as fh:
				if fh.read() != mo_btext:
					raise SystemExit(f"{mo_at}: file changed")
			for mo_d, mo_want in ((mo_parsed, mo_lline), (mo_twice, mo_line)):
				try:
					mo_d.save_file(mo_fresh)
					raise SystemExit(f"{mo_at}: merged parse's save wrote")
				except shcl.SaveOldFormat as e:
					if e.line != mo_want:
						raise SystemExit(f"{mo_at}: merged parse's save {e}") from e
				if os.path.lexists(mo_fresh):
					raise SystemExit(f"{mo_at}: wrote {mo_fresh}")

	test_id("dg2b4", "upgrade_refuses_a_field_an_index_or_an_item_held")
	# A field the old formats bound through an index selector after a `*` or `-` list, or indented under the item, is E001 now and binds nothing, at the top level or under a parent. In a file found to be older than 3.0-9ef the upgrade writes nothing and names the line, as with from, and a load with migrate counts it lost (2026120110525687). The same in a file found to be 3.0-9ef, which kept such a field with an E001, but not in one from 3.0-a65 on (2026120118015517). Same rows in every runner.
	un_v10 = 1784548800  # 2026-07-20 12:00
	un_v20 = 1787227200  # 2026-08-20 12:00
	un_a37 = 1791201600  # 2026-10-05 12:00
	un_9ef = 1792497600  # 2026-10-20 12:00
	un_a65 = 1793534400  # 2026-11-01 12:00
	un_idx = "srv:\n\t- web\nsrv(0).tls: on\n"
	un_under = "x:\n\t* a\n\t\tc: 1\n\t\td: 2\n"
	up_names([
		("srv:\n\t* web\nsrv[0].tls: on\n", un_v20, None, [3]),
		("srv:\n\t- web\nsrv[0].tls: on\n", un_v20, None, [3]),
		("x:\n\t* a\nx[0].c: 1\n", un_a37, None, [3]),
		("a:\n\tsrv:\n\t\t* web\n\tsrv[0].tls: on\n", un_v20, None, [4]),
		("srv:\n\t* web\nsrv[0].tls: on\n", un_v20, "2.0", [3]),
		(un_under, un_v20, None, [3, 4]),
		(un_under, un_v10, None, [3, 4]),
		(un_under, un_a37, None, [3, 4]),
		("x:\n\t- a\n\t\tc: 1\n\t\td: 2\n", un_v20, None, [3, 4]),
		("x:\n\t- a\n\t\tc: 1\n\t\t\td: 2\n", un_v20, None, [3]),
		(un_under, un_v20, "2.0", [3, 4]),
		("x:\n\t- a\n\t\tc: 1\n", un_9ef, None, [3]),
		("x:\n\t* a\ny.c: 1\n", un_v20, None, []),
		(un_idx, un_9ef, None, [3]),
		(un_idx, un_9ef, "3.0-9ef", [3]),
		(un_idx, un_a65, "3.0-9ef", [3]),
		("x:\n\t- a\n\tc: 1\n\td: 2\n", un_9ef, None, [3, 4]),
		(un_idx, un_a65, None, []),
		(un_idx, un_a65, "3.0-a65", []),
		("x:\n\t- a\ny: 1\n", un_9ef, None, []),
	])

	test_id("dg2b8", "upgrade_refuses_a_fold_onto_a_selector_line")
	# A value selector that makes the instance a scalar folds into, as `servers[web].port: 80` beside `* web`, holds the leaf's value on its line, not the instance's. The fold leaves it, and the upgrade writes nothing and names the line, with from or without, and a load with migrate counts it lost. A dotted line whose last name is the scalar still folds (2026120111534761). Same rows in every runner.
	un_dec1 = 1796126400  # 2026-12-01 12:00
	un_sel = "servers:\n\t* web\nservers[web].port: 80\n"
	up_names([
		(un_sel, un_dec1, None, [3]),
		(un_sel, un_a37, None, [3]),
		(un_sel, un_dec1, "2.0", [3]),
		(un_sel, un_v20, None, [3]),
		("servers:\n\t* web\nservers(web).port: 80\n", un_a37, "3.0-a37", [3]),
		("servers:\n\t* web\nservers[web].port: 80\nservers[web].host: h\n", un_a37, None, [3]),
		("x:\n\t* a\nx[a].c.d: 7\n", un_a37, None, [3]),
		("p:\n\tx:\n\t\t* a\np.x[a].c: 7\n", un_a37, None, [4]),
	])
	un_up = shcl.upgrade("p.x: a\np:\n\tx:\n\t\t* a\n", "2.0", False)
	if un_up.errors_left or not un_up.text.startswith("p.x: [a]\n"):
		raise SystemExit(f"dotted fold: {un_up.errors_left} {un_up.text!r}")

	test_id("dfjbj", "upgrade_from_1x_or_2x_keeps_a_raw_body_and_an_open_quote_as_read")
	# 1.0 to 2.0 took the indent shared by a raw body's lines off each line,
	# where now only the closing fence's comes off. 1.x blanked a line of
	# blanks, and 2.0 took off what such a line shares with that indent. They
	# closed a block on a fence run with any White_Space at its edges, and a
	# quote in a piece that never closes kept the rest of the line in the
	# piece. The step out of each writes the text it read (2026112008173348,
	# 2026112008173388). Same rows in every runner.
	rtext = "r:\n\t```\n\t  line1\n\t   \n\n\t \n\t  line2\n\t```\nu: ~~~\n\t  x\n\t~~~\u2028\no: don't, stop\n"
	rtail = "\tline2\n\t```\nu: ~~~\n\tx\n\t~~~\no: \"don't, stop\"\n"
	for rfrom, rblanks in (("1.0", "\n\n\n"), ("1.1", "\n\n\n"), ("2.0", "\t \n\n\n")):
		rup = shcl.upgrade(rtext, rfrom, False)
		rwant = with_stamp("r:\n\t```\n\tline1\n" + rblanks + rtail)
		if (rup.text, rup.lost, rup.ambiguous) != (rwant, 0, 0):
			raise SystemExit(f"from {rfrom}: {rup.text!r} lost {rup.lost} ambiguous {rup.ambiguous}, want {rwant!r}")
	# migrate's own read keeps a body as typed, as the 2.x builds after 2.0
	# read it.
	rm = shcl.migrate(rtext, None)
	if not rm.text.startswith("r:\n\t```\n\t  line1\n\t   \n\n\t \n\t  line2\n"):
		raise SystemExit(f"migrate: {rm.text!r}")

	test_id("dfjne", "migrate_counts_a_raw_body_2x_read_otherwise")
	# Without from_ or a Format line, a raw body that 1.0, 1.1 or 2.0 read
	# otherwise, with its shared indent taken off or closed on a fence run with
	# a Unicode blank at its edge, reads two ways, since the 2.x builds after
	# 2.0 read it as these rules do. It stays as typed, counts as ambiguous,
	# and the file is unfinished. A body every format read alike, as 2.0's fmt
	# wrote it, doesn't count, and from_ still rewrites it (2026112013244228).
	# Same rows in every runner.
	rbindented = "q: ~~~sql\n  SELECT 1\n    FROM t\n~~~\nport: 80\n"
	rbflush = "q: ~~~sql\nSELECT 1\n  FROM t\n~~~\nport: 80\n"
	# Each comes back as typed, and only one that counts nothing is stamped.
	for rbtext, rbamb in (
		(rbindented, 1),
		("a:\n\t```\n\t\tx\n\t```\nb: ~~~\n y\n~~~\n", 2),
		("u: ~~~\n\tx\n~~~\u2028\nport: 80\n", 1),
		(rbflush, 0),
	):
		rbstamped = rbtext + "##    Format   3.0\n" if rbamb == 0 else rbtext
		for rbm, rbwant in ((shcl.migrate(rbtext, None), rbstamped), (shcl.migrate_unstamped(rbtext, None), rbtext)):
			rbgot = (rbm.text, rbm.ambiguous, rbm.unfinished, rbm.lost)
			if rbgot != (rbwant, rbamb, rbamb != 0, 0):
				raise SystemExit(f"{rbtext!r}: {rbgot!r}, want {(rbwant, rbamb, rbamb != 0, 0)!r}")
	rbm = shcl.migrate(rbindented, "2.0")
	if rbm.ambiguous != 0 or rbm.unfinished or not rbm.text.startswith(rbflush):
		raise SystemExit(f"from 2.0: {rbm.ambiguous} {rbm.unfinished} {rbm.text!r}")

	test_id("dfjd0", "upgrade_from_1x_to_a37_folds_a_scalar_with_a_list_of_it")
	# 1.0 to 3.0-a37 keyed an instance by its strings alone, so `k: x` and a
	# stacked list of `x` alone were one instance. The step out of each writes
	# such a scalar as an array of one, and one with lines under it is E028
	# and counts as lost (2026112008173368). Same rows in every runner.
	sftext = "d: x\nd: x # c\nd:\n\t* x\nb:\n\t* \"y,z\"\nb: \"y,z\"\nc: x\nc:\n\t* y\n"
	sfwant = with_stamp("d: [x]\nd: [x] # c\nd:\n\t- x\nb:\n\t- \"y,z\"\nb: [\"y,z\"]\nc: x\nc:\n\t- y\n")
	for sffrom in ("1.0", "1.1", "2.0", "3.0-1f8", "3.0-a37"):
		sfup = shcl.upgrade(sftext, sffrom, False)
		if (sfup.text, sfup.lost, sfup.ambiguous) != (sfwant, 0, 0):
			raise SystemExit(f"from {sffrom}: {sfup.text!r} lost {sfup.lost} ambiguous {sfup.ambiguous}, want {sfwant!r}")
		sfdoc = shcl.Document.parse(sfup.text)
		if (sfdoc.count("d"), sfdoc.count("b"), sfdoc.count("c")) != (1, 1, 2):
			raise SystemExit(f"from {sffrom}: counts {sfdoc.count('d')} {sfdoc.count('b')} {sfdoc.count('c')}, want 1 1 2")
	sfm = shcl.migrate("p: a\n\tq: y\np:\n\t* a\n", "1.1")
	if sfm.lost != 1 or not sfm.text.startswith("p: [a]\n"):
		raise SystemExit(f"lines under it: lost {sfm.lost}, {sfm.text!r}")
	# migrate's own read of a file that may be 3.0 leaves it.
	sfm = shcl.migrate("d: x\nd:\n\t- x\n", None)
	if not sfm.text.startswith("d: x\n"):
		raise SystemExit(f"migrate: {sfm.text!r}")

	test_id("dfhf2", "a_load_converts_from_a_1x_or_2x_format")
	# A file from 1.0, 1.1 or 2.0 goes through the 2.x rewrite on load, with
	# each format's own reads where they differ. 1.x keyed a quoted name by
	# its text as typed and 2.0 resolved it, 1.x matched a quoted selector
	# against an array's display form too, and 1.0 matched a selector's
	# backslash pair as typed. A line the step can't be sure of stays as
	# typed and counts as lost (2026111917071578). Same rows in every runner.
	with tempfile.TemporaryDirectory() as vd:
		vf = os.path.join(vd, "f.shcl")
		jul20 = 1784505600  # 2026-07-20, to 1.0
		aug6 = 1785974400  # 2026-08-06, to 1.1
		sep1 = 1788220800  # 2026-09-01, to 2.0
		vtext = '"a\\"b": 1\n' "'a\"b': 2\n" '"c\\td": 3\n' "s: q\n" 's["q\\"r"].h: 1\n' "x: a, b\n" 'x["a, b"].h: 1\n'
		vmid = '"c\\td": 3\ns: q\n'
		# 2.0 read `"c\td"` with a tab, which reads clean as text now, so the
		# file could be a 3.0 one, and it stays, counted lost, and the save refuses (2026120219214186).
		for vmtime, vhead, vtail, vlost in (
			(jul20, "'a\\\"b': 1\n'a\"b': 2\n", 's["q\\"r"].h: 1\nx: [a, b]\nx["a, b"].h: 1\n', 2),
			(aug6, "'a\\\"b': 1\n'a\"b': 2\n", "s('q\"r').h: 1\nx: [a, b]\nx[\"a, b\"].h: 1\n", 1),
			(sep1, "'a\"b': 1\n'a\"b': 2\n", "s('q\"r').h: 1\nx: [a, b]\nx(\"a, b\").h: 1\n", 1),
		):
			with open(vf, "w", encoding="utf-8", newline="") as fh:
				fh.write(vtext)
			os.utime(vf, (vmtime, vmtime))
			vdoc, _ = shcl.Document.load_file_opts(vf, shcl.Strictness.Standard, shcl.LoadOptions(keep_lines=True, migrate=True, from_=None))
			vwant = vhead + vmid + vtail
			try:
				vsaved = vdoc.to_text_keep_lines()[0]
			except shcl.SaveOldFormat as e:
				vsaved = f"OldFormat@{e.line}"
			vgot = (vsaved, vdoc.lost_count())
			vexp = ("OldFormat@3" if vmtime == sep1 else with_stamp(vwant), vlost)
			if vgot != vexp:
				raise SystemExit(f"at {vmtime}: {vgot!r}, want {vexp!r}")
			# upgrade writes nothing over the name that reads 2 ways.
			up = shcl.upgrade_dated(vtext, vmtime, None, False)
			vmade = (with_stamp(vwant), vlost, 0) if vmtime != sep1 else (vtext, 0, 1)
			if (up.text, up.lost, up.ambiguous) != vmade:
				raise SystemExit(f"upgrade at {vmtime}: {(up.text, up.lost, up.ambiguous)!r}, want {vmade!r}")
			if vmtime != sep1:
				continue
			# from_v2 takes it as 2.0 too, and says it isn't a 3.0 one.
			up = shcl.upgrade_dated(vtext, None, "2.0", False)
			vwant_v2 = with_stamp(vwant.replace('"c\\td"', '"c\u25c9TAB\u25c9d"', 1))
			if (up.text, up.lost) != (vwant_v2, 0):
				raise SystemExit(f"from_v2: {(up.text, up.lost)!r}, want {(vwant_v2, 0)!r}")

	test_id("dfh0g", "an_upgrade_converts_from_the_format_its_mtime_gives")
	# upgrade and upgrade_file find the format as the load does, with the
	# file's mtime, and make over only a file whose steps to this format
	# rewrite anything. One from 3.0-9ef on is current, its error kept as
	# typed (2026111908444554). Same rows in every runner.
	with tempfile.TemporaryDirectory() as ud:
		uf = os.path.join(ud, "f.shcl")
		aug6 = 1785974400  # 2026-08-06, to 1.1
		oct20 = 1792454400  # 2026-10-20, to 3.0-9ef
		nov10 = 1794268800  # 2026-11-10, every format
		y2020 = 1577836800  # before any format, so ignored
		uquote, ufresh = 'a: "q\n', "a: '\"q'\n## SHCL format 3.0\n"
		# Text from no file reads as the newest format its tells leave.
		if not shcl.upgrade(uquote, None, False).current:
			raise SystemExit("upgrade with no mtime made it over")
		# The mtime, from_v2, and whether it's made over.
		for umtime, uv2, umade in (
			(nov10, False, False),
			(oct20, False, False),
			(y2020, False, False),
			(aug6, False, True),
			(nov10, True, True),
		):
			uwant = ufresh if umade else uquote
			up = shcl.upgrade_dated(uquote, umtime, v2_from(uv2), False)
			if (up.current, up.text) != (not umade, uwant):
				raise SystemExit(f"{umtime}, from_v2 {uv2}: {(up.current, up.text)!r}, want {uwant!r}")
			with open(uf, "w", encoding="utf-8", newline="") as fh:
				fh.write(uquote)
			os.utime(uf, (umtime, umtime))
			up = shcl.upgrade_file(uf, v2_from(uv2), False)
			if up.current == umade:
				raise SystemExit(f"file at {umtime}, from_v2 {uv2}: current {up.current}")
			with open(uf, encoding="utf-8", newline="") as fh:
				ugot = fh.read()
			if ugot != uwant:
				raise SystemExit(f"file at {umtime}, from_v2 {uv2}: holds {ugot!r}, want {uwant!r}")
			if umade:
				os.remove(up.backup)

	test_id("dfh8b", "an_upgrade_reads_a_beta1_stamp_as_the_load_does")
	# A file stamped beta1's `Format 3` names only a major, so upgrade finds
	# its format as the load does, with the mtime and the tells, and makes it
	# over by that format's steps. `3.0` settles it, and a pin's stamp is
	# ignored (2026120908123388). from_v2 still takes the file as 2.x (2026111912330681). Same rows
	# in every runner.
	boct10 = 1791590400  # 2026-10-10, to 3.0-a37
	bnov10 = 1794268800  # 2026-11-10, every format
	btab = 'a: "x\\ty"\n'
	bbeta = btab + "##    Format   3\n"
	bmade = with_stamp('a: "x\u25c9TAB\u25c9y"\n')
	# The text, the mtime, from_v2, and the text upgrade gives, which is the
	# input when it's current.
	for btext, bmtime, bv2, bwant in (
		(bbeta, None, False, bbeta),
		(bbeta, bnov10, False, bbeta),
		(bbeta, boct10, False, bmade),
		(bbeta, boct10, True, bbeta),
		# A pin's stamp is ignored since 2026120908123388, so it no longer settles the format.
		# (btab + "## SHCL format 3.0-a37\n", None, False, bmade),
		(with_stamp(btab), boct10, False, with_stamp(btab)),
		(btab + "##    Format   3.0\n", boct10, False, btab + "##    Format   3.0\n"),
		# A pin that rewrites nothing leaves the file as it was.
		("a: 1\n##    Format   3\n", boct10, False, "a: 1\n##    Format   3\n"),
		# A line the pin refused stays as typed, as on load.
		('o: "open\n##    Format   3\n', boct10, False, with_stamp('o: "open\n')),
	):
		up = shcl.upgrade_dated(btext, bmtime, v2_from(bv2), False)
		if (up.current, up.text) != (bwant == btext, bwant):
			raise SystemExit(f"{btext!r} at {bmtime}, from_v2 {bv2}: {(up.current, up.text)!r}, want {bwant!r}")
	with tempfile.TemporaryDirectory() as bd:
		bf = os.path.join(bd, "f.shcl")
		for bmtime, bwant in ((bnov10, bbeta), (boct10, bmade)):
			with open(bf, "w", encoding="utf-8", newline="") as fh:
				fh.write(bbeta)
			os.utime(bf, (bmtime, bmtime))
			up = shcl.upgrade_file(bf, None, False)
			if up.current != (bwant == bbeta):
				raise SystemExit(f"file at {bmtime}: current {up.current}")
			with open(bf, encoding="utf-8", newline="") as fh:
				bgot = fh.read()
			if bgot != bwant:
				raise SystemExit(f"file at {bmtime}: holds {bgot!r}, want {bwant!r}")
			if not up.current:
				os.remove(up.backup)

	test_id("dfj9n", "a_file_whose_stamp_mtime_and_content_disagree_loads_and_upgrades_by_its_read")
	# A file whose stamp, mtime and content disagree loads and upgrades by the
	# format find_format gives it, with the mtime pinned on the file. Rust's
	# a_file_whose_stamp_mtime_and_content_disagree_loads_and_upgrades_by_its_read
	# has the same rows.
	xsep1 = 1788220800  # 2026-09-01
	xoct10 = 1791590400  # 2026-10-10
	xnov20 = 1795132800  # 2026-11-20
	xy2020 = 1577836800  # before any format
	xct = "a: 1, 2\nb: \"x\\ty\"\n"
	xtab = "b: \"x\\ty\"\n"
	xmade = "a: [1, 2]\nb: \"x\u25c9TAB\u25c9y\"\n"
	xmade_tab = "b: \"x\u25c9TAB\u25c9y\"\n"
	xf3 = "##    Format   3\n"
	xf30 = "##    Format   3.0\n"
	xopts = shcl.LoadOptions(keep_lines=True, migrate=True)
	with tempfile.TemporaryDirectory() as xd:
		# The text, its mtime, what upgrade gives, which is the text when
		# current, and None when it refuses, and what the load keeps, with its
		# errors.
		for xi, (xtext, xmtime, xupgraded, xloaded, xerrors) in enumerate((
			# 2.0 by one second, so the escape reads 2 ways and upgrade
			# refuses, and from 3.0-1f8 on, a pin's escape. The load says so, and its save refuses (2026120219214186).
			(xct, 1790121599, None, "a: [1, 2]\n" + xtab + shcl.STAMP_LINE + "\n", "E031@2"),
			(xct, 1790121600, with_stamp(xmade), with_stamp(xmade), ""),
			# A whole stamp beats the mtime and the tells. A 2.0 or pin stamp is ignored since 2026120908123388, so its rows are out.
			# (xct + "## SHCL format 2.0\n", xnov20, with_stamp(xmade), with_stamp(xmade), ""),
			(with_stamp(xct), xsep1, with_stamp(xct), with_stamp(xct), "E026@1"),
			# ("a:\n\t- x\n## SHCL format 2.0\n", xnov20, "a:\n\t- x\n## SHCL format 2.0\n", with_stamp("a:\n\t- x\n"), ""),
			# ("a: [1, 2]\n## SHCL format 3.0-a37\n", xnov20, "a: [1, 2]\n## SHCL format 3.0-a37\n", with_stamp("a: [1, 2]\n"), ""),
			# A tie goes to 3.0, and one line more to 3.0-a37.
			(xct + "c:\n\t- x\n", xnov20, xct + "c:\n\t- x\n", with_stamp(xct + "c:\n\t- x\n"), "E026@1"),
			(xct + "c:\n\t- x\nd: 3, 4\n", xnov20, with_stamp(xmade + "c:\n\t- x\nd: [3, 4]\n"), with_stamp(xmade + "c:\n\t- x\nd: [3, 4]\n"), ""),
			# beta1's stamp, then 3.0-a37 or 3.0-9ef by one second, and an
			# mtime older than the stamp, which is ignored.
			(xtab + xf3, 1791849599, with_stamp(xmade_tab), xmade_tab + xf30, ""),
			(xtab + xf3, 1791849600, xtab + xf3, xtab + xf30, ""),
			(xtab + xf3, xsep1, xtab + xf3, xtab + xf30, ""),
			# Brackets read as 3.0, so a tab 3.0-a37 wrote stays a backslash.
			("a: [1, 2]\n" + xtab, xnov20, "a: [1, 2]\n" + xtab, with_stamp("a: [1, 2]\n" + xtab), ""),
			# An mtime before any format is ignored.
			(xtab, xy2020, xtab, with_stamp(xtab), ""),
			(xtab, xoct10, with_stamp(xmade_tab), with_stamp(xmade_tab), ""),
			# A Format 1 line is ignored since 2026120908123388, so its row is out.
			# ("a: 1, 2\n##    Format   1\n", xnov20, with_stamp("a: [1, 2]\n"), "a: [1, 2]\n" + xf30, ""),
		)):
			xwant = xtext if xupgraded is None else xupgraded
			up = shcl.upgrade_dated(xtext, xmtime, None, False)
			if (up.current, up.text) != (xupgraded == xtext, xwant):
				raise SystemExit(f"{xtext!r} at {xmtime}: {(up.current, up.text)!r}, want {xwant!r}")
			xf = os.path.join(xd, f"f{xi}.shcl")
			with open(xf, "w", encoding="utf-8", newline="") as fh:
				fh.write(xtext)
			os.utime(xf, (xmtime, xmtime))
			xdoc, _ = shcl.Document.load_file_opts(xf, shcl.Strictness.Standard, xopts)
			xerrs = " ".join(f"{d.code}@{d.line}" for d in xdoc.diagnostics() if d.severity == shcl.Severity.Error)
			# A line that reads 2 ways keeps the save from going.
			try:
				xgot = xdoc.to_text_keep_lines()[0]
			except shcl.SaveOldFormat as e:
				xgot = xloaded if xerrors == f"E031@{e.line}" else str(e)
			if (xgot, xerrs) != (xloaded, xerrors):
				raise SystemExit(f"load of {xtext!r} at {xmtime}: {(xgot, xerrs)!r}, want {(xloaded, xerrors)!r}")
			# A text that reads 2 ways is refused, and the file stays.
			try:
				xcurrent = shcl.upgrade_file(xf, None, False).current
			except shcl.UpgradeAmbiguous:
				xcurrent = None
			with open(xf, encoding="utf-8", newline="") as fh:
				xheld = fh.read()
			if (xcurrent, xheld) != (None if xupgraded is None else xupgraded == xtext, xwant):
				raise SystemExit(f"upgrade_file of {xtext!r} at {xmtime}: {(xcurrent, xheld)!r}, want {xwant!r}")

	test_id("dfhje", "migrate_reads_from_as_upgrade_does")
	# migrate reads a caller's from_ as upgrade does, with no mtime, and takes
	# that format's step. A format whose steps rewrite nothing leaves the text
	# alone, and a name no format has is refused, as dfksj checks. A pin's
	# rewrite names this format whole, so a second run with the same pin
	# leaves it alone (2026111919213927). Same table in every runner.
	mnote = "##    Format   3.0\n##    Migrated from SHCL 2.x.\n"
	msq = "b: 'C:\\temp'\n"
	msq_made = "b: \"C:\u25c9TAB\u25c9emp\"\n" + mnote
	mtab = "a: \"x\\ty\"\n"
	mtab_made = "a: \"x\u25c9TAB\u25c9y\"\n##    Format   3.0\n"
	# The text, from_, and the text migrate gives, which is the input when
	# it's current.
	for mt, mfrom, mwant in (
		(msq, "2.0", msq_made),
		(msq, "1", msq_made),
		(msq, "3.0", msq),
		(msq, "3.0-9ef", msq),
		(mtab, "3.0-a37", mtab_made),
		(mtab, "3.0-231", mtab_made),
		(mtab_made, "3.0-a37", mtab_made),
		(msq_made, "2.0", msq_made),
	):
		mm = shcl.migrate(mt, mfrom)
		if (mm.current, mm.text) != (mwant == mt, mwant):
			raise SystemExit(f"{mt!r}, from_ {mfrom}: current {mm.current}, {mm.text!r}")
	if shcl.migrate_unstamped(mtab, "3.0-a37").text != "a: \"x\u25c9TAB\u25c9y\"\n":
		raise SystemExit("migrate_unstamped from_ 3.0-a37")

	test_id("dfj8e", "migrate_says_when_it_could_not_finish")
	# migrate says when the migration couldn't finish, so a program that
	# writes the version line itself after migrate_unstamped can leave it off:
	# a raw block that never closes, or ambiguous pieces, which is when
	# migrate leaves its own off (2026111014552300). Same rows in every runner.
	uopen = "notes: ```\nnever closed\n"
	uclosed = "notes: ```\nclosed\n```\n"
	usq = "b: 'C:\\temp'\n"
	# The text, from_, and whether the migration finishes.
	for ut, ufrom, ufinishes in (
		(uopen, "2.0", False),
		(uopen, None, False),
		("p: a,b\n", None, False),
		(uclosed, "2.0", True),
		(uclosed, None, True),
		(usq, "2.0", True),
		(usq, "3.0", True),
	):
		ubare, ufull = shcl.migrate_unstamped(ut, ufrom), shcl.migrate(ut, ufrom)
		if (ubare.unfinished, ufull.unfinished) != (not ufinishes, not ufinishes):
			raise SystemExit(f"{ut!r}, from_ {ufrom}: unfinished {ubare.unfinished}, {ufull.unfinished}")
		if (shcl.FORMAT_LINE_HEAD in ufull.text) != (ufinishes and not ufull.current):
			raise SystemExit(f"{ut!r}, from_ {ufrom}: {ufull.text!r}")

	test_id("dfhhb", "a_caller_names_the_format_with_from")
	# A caller's from_ names the format a file was written in, by a name in
	# FORMAT_NAMES or a major alone, in place of its stamp and what
	# find_format reads off it, in upgrade and the load. A name no format has
	# is refused, as dfksj checks. A file stamped
	# this format whole is what a told upgrade writes, so a second run leaves
	# it alone (2026111918111481). Same rows in every runner.
	foct10 = 1791590400  # 2026-10-10, to 3.0-a37
	fnov10 = 1794268800  # 2026-11-10, every format
	# An escape to 2.0, and text from 3.0-1f8 on.
	fsq = "b: 'C:\\temp'\n"
	fsq_made = with_stamp('b: "C:\u25c9TAB\u25c9emp"\n')
	# An escape to 3.0-a37, and text from 3.0-9ef on.
	ftab = 'a: "x\\ty"\n'
	ftab_made = with_stamp('a: "x\u25c9TAB\u25c9y"\n')
	fpinned = ftab + "## SHCL format 3.0-9ef\n"
	# The text, the mtime, from_, and the text upgrade gives, which is the
	# input when it's current.
	for ftext, fmtime, ffrom, fwant in (
		(fsq, fnov10, None, fsq),
		(fsq, fnov10, "2.0", fsq_made),
		(fsq, fnov10, "1", fsq_made),
		(fsq, fnov10, "3.0-a37", fsq),
		(ftab, fnov10, None, ftab),
		(ftab, fnov10, "3.0-a37", ftab_made),
		(ftab, fnov10, "3.0-231", ftab_made),
		(ftab, fnov10, "3.0-9ef", ftab),
		(ftab, foct10, None, ftab_made),
		(ftab, foct10, "3.0", ftab),
		(fpinned, fnov10, None, fpinned),
		(fpinned, fnov10, "3.0-a37", ftab_made),
		(ftab_made, fnov10, "3.0-a37", ftab_made),
	):
		up = shcl.upgrade_dated(ftext, fmtime, ffrom, False)
		if (up.current, up.text) != (fwant == ftext, fwant):
			raise SystemExit(f"{ftext!r} at {fmtime}, from {ffrom!r}: {(up.current, up.text)!r}, want {fwant!r}")
	if not shcl.upgrade_dated(ftab_made, fnov10, "2.0", False).current:
		raise SystemExit("from 2.0 over a file stamped 3.0: not current")
	with tempfile.TemporaryDirectory() as fd:
		ff = os.path.join(fd, "f.shcl")
		for ffrom, fwant in (
			(None, with_stamp(fsq)),
			("2.0", fsq_made),
			("3.0-a37", with_stamp(fsq)),
			("1.2", with_stamp(fsq)),
			("4", with_stamp(fsq)),
		):
			with open(ff, "w", encoding="utf-8", newline="") as fh:
				fh.write(fsq)
			os.utime(ff, (fnov10, fnov10))
			fdoc, _ = shcl.Document.load_file_opts(ff, shcl.Strictness.Standard, shcl.LoadOptions(keep_lines=True, migrate=True, from_=ffrom))
			fgot = fdoc.to_text_keep_lines()[0]
			if fgot != fwant:
				raise SystemExit(f"load, from {ffrom!r}: {fgot!r}, want {fwant!r}")

	test_id("dfksj", "a_from_that_names_no_format_is_refused")
	# from_ takes a name in FORMAT_NAMES or the major of one alone, as
	# known_format says. Any other name converts nothing, and each call says
	# so: bad_from from the text calls, UpgradeBadFrom from upgrade_file,
	# which writes nothing, and an E030 at line 0 from a load with migrate,
	# which reads the file as it is (2026112108444603). Same rows in every
	# runner.
	for bname, bformat in shcl.FORMAT_NAMES:
		if not (shcl.known_format(bname) and shcl.known_format(bformat) and shcl.known_format(bname.split(".")[0])):
			raise SystemExit(f"known_format {bname!r}")
	btext = 'p: a,b\nq: "C:\\new"\n'
	bup = shcl.upgrade(btext, "2.0", False)
	if bup.bad_from or bup.current or bup.text == btext:
		raise SystemExit("upgrade from_ 2.0")
	if shcl.migrate(btext, "2").bad_from:
		raise SystemExit("migrate from_ 2")
	with tempfile.TemporaryDirectory() as bd:
		bf = os.path.join(bd, "f.shcl")
		with open(bf, "w", encoding="utf-8", newline="") as fh:
			fh.write(btext)
		# Not "", which is no from in Go.
		for bname in ("1.2", "2.0.0", "v2.0", "02", "3.1", "4", "3.0-zzz", " 2.0", "2.0\n"):
			if shcl.known_format(bname):
				raise SystemExit(f"known_format {bname!r}")
			bup = shcl.upgrade_dated(btext, 1794268800, bname, True)
			if (bup.text, bup.current, bup.bad_from, bup.ambiguous, bup.lost) != (btext, False, True, 0, 0):
				raise SystemExit(f"upgrade, from_ {bname!r}: {(bup.text, bup.current, bup.bad_from, bup.ambiguous, bup.lost)!r}")
			if bup.diagnostics or bup.errors_left or not shcl.upgrade(btext, bname, False).bad_from:
				raise SystemExit(f"upgrade, from_ {bname!r}")
			for bm in (shcl.migrate(btext, bname), shcl.migrate_unstamped(btext, bname)):
				if (bm.text, bm.current, bm.bad_from, bm.unfinished, bm.ambiguous, bm.lost) != (btext, False, True, True, 0, 0):
					raise SystemExit(f"migrate, from_ {bname!r}")
			try:
				shcl.upgrade_file(bf, bname, False)
				raise SystemExit(f"upgrade_file, from_ {bname!r}: no error")
			except shcl.UpgradeBadFrom as e:
				if (e.path, e.from_) != (bf, bname):
					raise SystemExit(f"upgrade_file, from_ {bname!r}: {(e.path, e.from_)!r}") from None
			with open(bf, encoding="utf-8", newline="") as fh:
				if fh.read() != btext:
					raise SystemExit(f"upgrade_file, from_ {bname!r}: the file changed")
			if len(os.listdir(bd)) != 1:
				raise SystemExit(f"upgrade_file, from_ {bname!r}: {os.listdir(bd)!r}")
			bopts = shcl.LoadOptions(migrate=True, from_=bname)
			bdoc, bst = shcl.Document.load_file_opts(bf, shcl.Strictness.Standard, bopts)
			bplain, _ = shcl.Document.load_file(bf)
			bfirst = bdoc.diagnostics()[0]
			if (bfirst.line, bfirst.severity, bfirst.code) != (0, shcl.Severity.Error, "E030"):
				raise SystemExit(f"load, from_ {bname!r}: {bfirst!r}")
			if [(d.line, d.code) for d in bdoc.diagnostics()[1:]] != [(d.line, d.code) for d in bplain.diagnostics()]:
				raise SystemExit(f"load, from_ {bname!r}: diagnostics")
			if bst != shcl.FileStatus.HadErrors or bdoc.to_canonical() != bplain.to_canonical():
				raise SystemExit(f"load, from_ {bname!r}: {bst!r}")
			bstrict = None
			try:
				shcl.Document.load_file_opts(bf, shcl.Strictness.Strict, bopts)
			except shcl.LoadError as e:
				bstrict = e
			if bstrict is None:
				raise SystemExit(f"strict load, from_ {bname!r}: no error")
			boff, _ = shcl.Document.load_file_opts(bf, shcl.Strictness.Standard, shcl.LoadOptions(from_=bname))
			if any(d.code == "E030" for d in boff.diagnostics()):
				raise SystemExit(f"load without migrate, from_ {bname!r}: E030")

	test_id("ddrnd", "default_fills_what_does_not_read")
	# A default form writes where the field is missing, empty or does not read
	# as its type, and keeps a value it replaces above the field as a comment
	# with a note. A raw block stays (RawBlock), an array on a field with lines
	# under it is refused as from the plain setter, and the value is judged
	# first. The typed read decides, at the document's strictness, so `$5` is
	# an int only when loose. A second call writes nothing, and the canonical
	# text is a fixpoint. Same table in every runner.
	dtext = "port: abc  # the port\nempty:\ngood: 8080\nlist: [80, 443]\nflag: maybe\nports: 80\nwords: a\nscript:\n\t```sh\n\techo hi\n\t```\nsrv:\n\tk: 1\nn: $5\n"

	def dnote(line, path, what):
		return f"# {line}  ## replaced by shcl when setting a default for {path}, 2026-10-04 00:15:00 PDT: not {what}"
	drows = [
		("int-default\tport\t9", "Ok", dnote("port: abc", "port", "an int"), True),
		("int-default\tempty\t3", "Ok", "", True),
		("int-default\tgood\t1", "Ok", "", False),
		("int-default\tlist\t1", "Ok", dnote("list: [80, 443]", "list", "an int"), True),
		("float-default\tlist\t1.5", "Ok", dnote("list: [80, 443]", "list", "a float"), True),
		("bool-default\tflag\ttrue", "Ok", dnote("flag: maybe", "flag", "a bool"), True),
		("datetime-default\tport\t2026-01-02", "Ok", dnote("port: abc", "port", "a datetime"), True),
		("int-array-default\tports\t1", "Ok", "", False),
		("int-array-default\twords\t1\t2", "Ok", dnote("words: a", "words", "an int array"), True),
		("raw-default\tport\tsh\techo", "Ok", dnote("port: abc", "port", "a raw block"), True),
		("int-default\tscript\t1", "RawBlock", "", False),
		("int-array-default\tscript\t1", "RawBlock", "", False),
		("string-default\tscript\tx", "Ok", "", False),
		("string-default\tempty\tx", "Ok", "", True),
		("literal-default\tport\t[1, 2]", "Ok", "", False),
		("int-default\tsrv\t5", "Ok", "", True),
		("int-array-default\tsrv\t1", "HasChildren", "", False),
		("int-default\tn\t1", "Ok", dnote("n: $5", "n", "an int"), True),
	]
	for dop, dwant, dwant_note, dwrites in drows:
		ddoc = shcl.Document.parse(dtext)
		dbefore = ddoc.to_canonical()
		dpath = dop.split("\t")[1]
		dhad = len(ddoc.comments(dpath))
		derr = try_apply_op(ddoc, dop)
		dgot = "Ok" if derr is None else derr.rsplit(": ", 1)[1]
		if dgot != dwant:
			raise SystemExit(f"{dop!r}: got {dgot}, want {dwant}")
		dafter = ddoc.to_canonical()
		if (dafter != dbefore) != dwrites:
			raise SystemExit(f"{dop!r}: wrote {dafter != dbefore}:\n{dafter}")
		dnotes = ddoc.comments(dpath)
		if not dwant_note:
			if len(dnotes) != dhad:
				raise SystemExit(f"{dop!r}: comments {dnotes}")
		elif len(dnotes) != dhad + 1 or dnotes[dhad] != dwant_note or dnotes[dhad] + "\n" not in dafter:
			raise SystemExit(f"{dop!r}: comments {dnotes}, want {dwant_note!r}")
		if shcl.Document.parse(dafter).to_canonical() != dafter:
			raise SystemExit(f"{dop!r}: not a fixpoint")
		dagain = shcl.Document.parse(dafter)
		try_apply_op(ddoc, dop)
		try_apply_op(dagain, dop)
		if ddoc.to_canonical() != dafter or dagain.to_canonical() != dafter:
			raise SystemExit(f"{dop!r}: a second call wrote")
	dnan = shcl.Document.parse(dtext)
	if dnan.set_float_default("port", float("nan")) is not shcl.SetStatus.NotFinite or dnan.to_canonical() != shcl.Document.parse(dtext).to_canonical():
		raise SystemExit("NaN over a bad value")
	dloose = shcl.Document.parse_with(dtext, shcl.Strictness.Loose)
	dbefore = dloose.to_canonical()
	if dloose.set_int_default("n", 1) is not shcl.SetStatus.Ok or dloose.to_canonical() != dbefore or dloose.read_int("n").status is not shcl.Status.Good:
		raise SystemExit(f"loose $5: {dloose.to_canonical()!r}")

	test_id("ddrnh", "default_replace_round_trips")
	# A replaced line kept as a comment goes through the save that keeps
	# lines, `fmt` and a reload unchanged, and a run of the same defaults on
	# the saved text writes nothing. Same fixture in every runner.
	rtext = "srv:\n    Port:   abc     # keep\n    other: 1\nlist:\n  - 80\n  - x  # ex\nn: 5\n"
	rops = ["int-default\tsrv.port\t9", "int-array-default\tlist\t1\t2", "int-default\tn\t7"]
	rwant = "srv:\n    # port: abc  ## replaced by shcl when setting a default for srv.port, 2026-10-04 00:15:00 PDT: not an int\n    Port:   9     # keep\n    other: 1\n# ex\n# list: [80, x]  ## replaced by shcl when setting a default for list, 2026-10-04 00:15:00 PDT: not an int array\nlist:\n    - 1\n    - 2\nn: 5\n## SHCL format 3.0\n"
	rdoc = shcl.Document.parse_keep_lines(rtext, shcl.Strictness.Standard)
	for rop in rops:
		apply_op(rdoc, rop, rop)
	rsaved, rkept = rdoc.to_text_keep_lines()
	if not rkept or rsaved != rwant:
		raise SystemExit(f"kept {rkept}: {rsaved!r}")
	rcanon = rdoc.to_canonical()
	if shcl.Document.parse(rsaved).to_canonical() != rcanon or shcl.Document.parse(rcanon).to_canonical() != rcanon:
		raise SystemExit(f"reload or fmt changed it: {rcanon!r}")
	rback = shcl.Document.parse_keep_lines(rsaved, shcl.Strictness.Standard)
	for rop in rops:
		apply_op(rback, rop, rop)
	if rback.to_text_keep_lines() != (rsaved, True):
		raise SystemExit(f"a second run wrote: {rback.to_text_keep_lines()!r}")
	rnotes = rback.comments("srv.port")
	if len(rnotes) != 1 or rnotes[0] not in rsaved:
		raise SystemExit(f"comments {rnotes}")
	if rback.get_int_or("srv.port", 0) != 9 or rback.get_int_array_or("list", []) != [1, 2]:
		raise SystemExit("reads after the round trip")

	# read_named_schema reads a Schema line by check's rules: from the
	# config's directory, or the working directory when the path has none; a
	# URL is never fetched; only a regular file is read, and none over 16 MiB.
	# The CLI's check is this call, so its rows in cli-regress pin the same
	# rules. Same fixture in every runner.
	test_id("ddrn9", "read_named_schema_follows_check_rules")
	SS = shcl.SchemaStatus
	with tempfile.TemporaryDirectory() as nd:
		ns_cfg = nd + "/cfg.shcl"
		os.mkdir(nd + "/sub")
		with open(nd + "/s.shcl", "wb") as nf:
			nf.write(b"field: port\n")
		with open(nd + "/bad.shcl", "wb") as nf:
			nf.write(b"a: \xff\n")
		with open(nd + "/big.shcl", "wb") as nf:
			nf.write(b"a" * ((16 << 20) + 1))

		def ns_line(r: str) -> str:
			return "a: 1\n##    Schema   " + r + "\n"

		nr = shcl.read_named_schema(ns_line("s.shcl"), ns_cfg)
		if (nr.status, nr.text, nr.path, nr.line, nr.message) != (SS.Good, "field: port\n", nd + "/s.shcl", 2, ""):
			raise SystemExit(f"named good: {nr.status} {nr.path!r} {nr.line} {nr.message!r}")
		ns_abs = nd + "/s.shcl"
		nr = shcl.read_named_schema(ns_line(ns_abs), "cfg.shcl")
		if nr.path != ns_abs or nr.status is not SS.Good or not nr.status:
			raise SystemExit(f"named absolute: {nr.status} {nr.path!r}")
		nr = shcl.read_named_schema("a: 1\n", ns_cfg)
		if (nr.status, nr.path, nr.line) != (SS.NotFound, "", 0) or nr.status:
			raise SystemExit(f"named no line: {nr.status}")
		nr = shcl.read_named_schema("##    Schema\na: 1\n", ns_cfg)
		if (nr.status, nr.path, nr.line) != (SS.Empty, "", 1):
			raise SystemExit(f"named empty: {nr.status}")
		nr = shcl.read_named_schema(ns_line("https://example.com/s.shcl"), ns_cfg)
		if (nr.status, nr.path, nr.text) != (SS.Url, "https://example.com/s.shcl", "") or not nr.message:
			raise SystemExit(f"named url: {nr.status} {nr.path!r}")
		for ns_file in ("cfg.shcl", "-", ""):
			nr = shcl.read_named_schema(ns_line("gone.shcl"), ns_file)
			if (nr.status, nr.path) != (SS.FileNotFound, "./gone.shcl"):
				raise SystemExit(f"named {ns_file!r}: {nr.status} {nr.path!r}")
		nr = shcl.read_named_schema(ns_line("gone.shcl"), ns_cfg)
		if nr.status is not SS.FileNotFound or not nr.message.startswith(nd + "/gone.shcl: "):
			raise SystemExit(f"named gone: {nr.status} {nr.message!r}")

		def ns_named(r: str) -> shcl.SchemaStatus:
			return shcl.read_named_schema(ns_line(r), ns_cfg).status

		ns_cases = [("sub", SS.IsDirectory), ("big.shcl", SS.TooLarge), ("bad.shcl", SS.Unreadable), ("s.shcl\0x", SS.Unreadable)]
		if os.name == "nt":
			ns_cases.append(("NUL", SS.NotRegular))
			for ns_n in ("//host/share/s.shcl", "\\\\host\\share\\s.shcl", "\\??\\C:\\s.shcl"):
				nr = shcl.read_named_schema(ns_line(ns_n), ns_cfg)
				if (nr.status, nr.path) != (SS.NetworkPath, ns_n):
					raise SystemExit(f"named {ns_n!r}: {nr.status} {nr.path!r}")
		else:
			os.mkfifo(nd + "/fifo")
			ns_cases += [("/dev/null", SS.NotRegular), ("fifo", SS.NotRegular), ("//host/share/s.shcl", SS.FileNotFound)]
		for ns_r, ns_want in ns_cases:
			if ns_named(ns_r) is not ns_want:
				raise SystemExit(f"named {ns_r!r}: {ns_named(ns_r)}, want {ns_want}")
		if SS.FileNotFound.name != "FileNotFound" or SS.FileNotFound.value != 5:
			raise SystemExit("named: names")
	test_id("ddrn5", "kind_reads_say_what_is_there")
	# kind() and read_kind(): what the value at a path is, from the stored
	# form, with the status read_line() gives. Same fixture in every runner.
	ktext = "name: demo\nquoted: \"\"\ntags: [a, b]\none: [80]\nnone: []\nlist:\n\t- x\n\t- y\nnotes:\n\t~~~sql\n\tselect 1\n\t~~~\nblank:\nsite: a\n\tport: 1\nsite: b\nsrv:\n\thost: h\nlog: [x] y\n\tlevel: 1\n"
	kdoc = shcl.Document.parse(ktext)
	kgood = shcl.Status.Good
	kempty, kscalar, karray, kraw = shcl.ValueKind.Empty, shcl.ValueKind.Scalar, shcl.ValueKind.Array, shcl.ValueKind.Raw
	kr = kdoc.read_kind("name")
	if (kr.value, kr.status, kr.line) != (kscalar, kgood, 1):
		raise SystemExit(f"read_kind(name) {kr!r}")
	# `[80]` and `[]` are arrays though a scalar read takes them, and a
	# section header or a line kept for its value is empty.
	for kpath, kwant in (
		("quoted", kscalar),
		("tags", karray),
		("one", karray),
		("none", karray),
		("list", karray),
		("notes", kraw),
		("blank", kempty),
		("srv", kempty),
		("srv.host", kscalar),
		("site(0)", kscalar),
		("site(0).port", kscalar),
		("log", kempty),
		("log.level", kscalar),
	):
		kr = kdoc.read_kind(kpath)
		if (kr.value, kr.status) != (kwant, kgood):
			raise SystemExit(f"read_kind({kpath!r}) {kr!r}")
		if kdoc.kind(kpath) is not kwant:
			raise SystemExit(f"kind({kpath!r}) {kdoc.kind(kpath)!r}")
	if kdoc.read_kind("notes").line != 9:
		raise SystemExit(f"read_kind(notes) {kdoc.read_kind('notes')!r}")
	for kpath, kst in (
		("site", shcl.Status.Multiple),
		("site(*)", shcl.Status.Multiple),
		("site(*).port", shcl.Status.Multiple),
		("*", shcl.Status.Multiple),
		("nope", shcl.Status.NotFound),
		("site(1).port", shcl.Status.NotFound),
		("site(2)", shcl.Status.NotFound),
		("site[0].port", shcl.Status.BadPath),
		("site(.port", shcl.Status.BadPath),
		("site..port", shcl.Status.BadPath),
		("", shcl.Status.BadPath),
		("user name", shcl.Status.BadPath),
		("site.port: 1", shcl.Status.BadPath),
		("h:p", shcl.Status.BadPath),
	):
		kr = kdoc.read_kind(kpath)
		if (kr.value, kr.status, kr.line) != (kempty, kst, 0):
			raise SystemExit(f"read_kind({kpath!r}) {kr!r}")
		if kdoc.kind(kpath) is not kempty:
			raise SystemExit(f"kind({kpath!r}) {kdoc.kind(kpath)!r}")
	if [k.name for k in shcl.ValueKind] != ["Empty", "Scalar", "Array", "Raw"]:
		raise SystemExit(f"ValueKind names {list(shcl.ValueKind)!r}")
	if [k.value for k in shcl.ValueKind] != [0, 1, 2, 3]:
		raise SystemExit(f"ValueKind values {list(shcl.ValueKind)!r}")
	if kdoc.to_canonical() != shcl.Document.parse(ktext).to_canonical():
		raise SystemExit("a kind read changed the document")
	# A node a setter built has the kind its setter wrote, and no line.
	for kst2 in (
		kdoc.set_int("built", 1),
		kdoc.set_int_array("arr", [1]),
		kdoc.set_raw("body", "x", ""),
		kdoc.set_comment("note", "# c"),
		kdoc.set_int("blank", 2),
	):
		if kst2 is not shcl.SetStatus.Ok:
			raise SystemExit(f"setter {kst2!r}")
	for kpath, kwant in (("built", kscalar), ("arr", karray), ("body", kraw), ("note", kempty), ("blank", kscalar)):
		kr = kdoc.read_kind(kpath)
		if (kr.value, kr.status) != (kwant, kgood):
			raise SystemExit(f"read_kind({kpath!r}) after setters {kr!r}")
	if kdoc.read_kind("built").line != 0:
		raise SystemExit(f"read_kind(built) {kdoc.read_kind('built')!r}")
	test_id("ddyeh", "format_diagnostic_is_the_cli_line")
	# format_diagnostic gives the CLI's stderr line, and str() is the same.
	# Same fixture in every runner; the prose is each binding's own.
	fd = shcl.Document.parse("a: 1\nb: [x\n").diagnostics()[0]
	if not fd.message or shcl.format_diagnostic(fd) != f"line 2: Error: E019 {fd.message}":
		raise SystemExit(f"format_diagnostic {shcl.format_diagnostic(fd)!r}")
	if str(fd) != shcl.format_diagnostic(fd) or f"{fd}" != str(fd):
		raise SystemExit(f"str {str(fd)!r}")
	fdE, fdH = shcl.Severity.Error, shcl.Severity.Hint
	for fdd, fdwant in (
		(shcl.Diagnostic(4, fdH, "", "H001"), "line 4: Hint: H001"),
		(shcl.Diagnostic(1, fdE, "z", "V090"), "schema line 1: Error: V090 z"),
		(shcl.Diagnostic(3, fdE, "x y", "V091"), "schema line 3: Error: V091 x y"),
		(shcl.Diagnostic(2, fdE, "z", "V092"), "schema line 2: Error: V092 z"),
		(shcl.Diagnostic(6, fdE, "z", "V093"), "schema line 6: Error: V093 z"),
		(shcl.Diagnostic(8, fdE, "z", "V094"), "schema line 8: Error: V094 z"),
		(shcl.Diagnostic(7, fdE, "z", "V095"), "schema line 7: Error: V095 z"),
		(shcl.Diagnostic(0, fdE, "z", "V096"), "line 0: Error: V096 z"),
		(shcl.Diagnostic(0, fdE, "z", "V097"), "line 0: Error: V097 z"),
		(shcl.Diagnostic(0, fdE, "z", "V099"), "line 0: Error: V099 z"),
		(shcl.Diagnostic(5, fdE, "z", "V001"), "line 5: Error: V001 z"),
	):
		if shcl.format_diagnostic(fdd) != fdwant:
			raise SystemExit(f"format_diagnostic {shcl.format_diagnostic(fdd)!r}, want {fdwant!r}")
	if (fdE.name, fdH.name) != ("Error", "Hint"):
		raise SystemExit("severity names")
	test_id("ddyfp", "format_value_is_the_setters_text")
	# format_value is the text set_string writes after `k: ` in a fresh
	# document, None exactly where set_string refuses, and it reads back as the
	# text it was handed. Over the setter soup, the review's examples and the
	# typed setters' texts. Same fixture in every runner, plus a lone
	# surrogate, which only a Python string can hold.
	for fvs in soup_inputs() + list(FORMAT_VALUE_EXTRA) + ["\ud800"]:
		fvdoc = shcl.Document.parse("")
		fvst = fvdoc.set_string("k", fvs)
		fvtext = shcl.format_value(fvs)
		if not fvst:
			if fvtext is not None:
				raise SystemExit(f"set_string refused {fvs!r} ({fvst}), format_value gave {fvtext!r}")
			continue
		if fvtext is None:
			raise SystemExit(f"no text for {fvs!r}, which set_string took")
		if fvdoc.to_canonical() != with_stamp(f"k: {fvtext}\n"):
			raise SystemExit(f"{fvs!r}: canonical {fvdoc.to_canonical()!r}, format_value {fvtext!r}")
		if shcl.Document.parse(f"k: {fvtext}\n").read_string("k").value != fvs:
			raise SystemExit(f"{fvs!r} did not read back")
	# Bare where quote_segment quotes them.
	for fvs in ("2020", "@null", "1,200", "a.b", "-x"):
		if shcl.format_value(fvs) != fvs or shcl.quote_segment(fvs) == fvs:
			raise SystemExit(f"{fvs!r}: format_value {shcl.format_value(fvs)!r}")
	fvq = shcl.format_value("He said \"hi\", it's")
	if fvq != "\"He said \u25c9DOUBLE_QUOTE\u25c9hi\u25c9DOUBLE_QUOTE\u25c9, it's\"":
		raise SystemExit(f"both quotes {fvq!r}")
	fvq = shcl.format_value("`#FF8800`")
	if fvq != "\"`#FF8800`\"":
		raise SystemExit(f"backticks {fvq!r}")
	try:
		shcl.format_value(5)
		raise SystemExit("format_value took an int")
	except TypeError:
		pass

	# The typed setters write their value's text the way set_string would.
	def fv_one(set_k):
		d = shcl.Document.parse("")
		if not set_k(d):
			raise SystemExit("typed setter refused")
		return d.to_canonical()

	def fv_want(t):
		return with_stamp(f"k: {shcl.format_value(t)}\n")

	fvdt = shcl.parse_datetime("2026-07-12T14:30")
	if fvdt is None:
		raise SystemExit("parse_datetime")
	for fvgot, fvwant in (
		(fv_one(lambda d: d.set_int("k", -2020)), fv_want("-2020")),
		(fv_one(lambda d: d.set_float("k", 0.1)), fv_want(shcl.format_float(0.1))),
		(fv_one(lambda d: d.set_bool("k", True)), fv_want("true")),
		(fv_one(lambda d: d.set_datetime("k", fvdt)), fv_want(str(fvdt))),
		(fv_want(str(fvdt)), with_stamp('k: "2026-07-12T14:30"\n')),
	):
		if fvgot != fvwant:
			raise SystemExit(f"typed setter wrote {fvgot!r}, want {fvwant!r}")
	test_id("de18t", "reads_from_several_threads")
	# spec.md says threads can share a document for reads, since the lookup
	# index is built whole before it's put in place. Every read call over every
	# corpus case, split across 8 threads on a document nothing has read yet,
	# so they race to build the index, and each answer has to be the one a
	# single thread got. The short switch interval makes the threads trade
	# places mid-build, which is what sees an index put in place half built
	# (2026101514324720).
	import threading
	rt_interval = sys.getswitchinterval()
	sys.setswitchinterval(1e-6)
	rt_bad: list[str] = []
	for rt_case in cases:
		rt_one = shcl.Document.parse(rt_case["input"])
		rt_qs = [""] + rt_one.paths()
		for rt_n, rt_line in enumerate(rt_case["reads"].split("\n")):
			rt_q = rt_line.split("\t")[0]
			if rt_n and "\t" in rt_line and rt_q != "-":
				rt_qs.append(rt_q)
		rt_calls = [
			lambda d: d.to_canonical(),
			lambda d: (d.paths(), d.instance_paths(), d.fields()),
			lambda d: (d.diagnostics(), d.lost_count(), d.error_count()),
			keep_text,
		]
		if rt_case["schema"] is not None:
			rt_schema = shcl.Document.parse(rt_case["schema"])
			rt_calls.append(lambda d, s=rt_schema: d.validate(s))
		for rt_q in rt_qs:
			rt_calls += [
				lambda d, q=rt_q: (d.read_string(q), d.read_raw(q), d.read_raw_info(q)),
				lambda d, q=rt_q: (d.read_int(q), d.read_float(q), d.read_bool(q), d.read_datetime(q)),
				lambda d, q=rt_q: (d.read_string_array(q), d.read_int_array(q), d.read_float_array(q), d.read_bool_array(q), d.read_datetime_array(q)),
				lambda d, q=rt_q: (d.read_duration(q), d.read_size(q), d.get_int_or(q, 7), d.get_string_or(q, "x")),
				lambda d, q=rt_q: (d.read_count(q), d.read_instances(q), d.read_children(q), d.read_child_fields(q)),
				lambda d, q=rt_q: (d.read_line(q), d.read_lines(q), d.read_kind(q), d.read_exists(q), d.read_authored_name(q)),
				lambda d, q=rt_q: (d.read_comments(q), d.check_set_path(q)),
			]
		rt_want = [repr(c(rt_one)) for c in rt_calls]
		rt_shared = shcl.Document.parse(rt_case["input"])
		rt_start = threading.Barrier(8)

		def rt_run(g, calls=rt_calls, want=rt_want, doc=rt_shared, start=rt_start, name=rt_case["name"]):
			start.wait()
			for k in range(0, len(calls), 8):
				i = (k + g * len(calls) // 8) % len(calls)
				got = repr(calls[i](doc))
				if got != want[i]:
					rt_bad.append(f"{name}: thread {g}, call {i}: got {got!r} want {want[i]!r}")
					return

		rt_threads = [threading.Thread(target=rt_run, args=(g,)) for g in range(8)]
		for rt_t in rt_threads:
			rt_t.start()
		for rt_t in rt_threads:
			rt_t.join()
	sys.setswitchinterval(rt_interval)
	if rt_bad:
		raise SystemExit("\n".join(rt_bad[:5]))
	test_id("de18p", "quote_segment_selects_a_held_value")
	# spec.md: "name(" + quote_segment(value) + ")" picks the instance holding
	# that value, numbers included, where site(0) is the first instance. Over
	# the spec's examples and the setter soup, each value written with
	# format_value under one name (2026101514324720). Same fixture in every
	# runner.
	qsheld: list[str] = []
	qstext = ""
	for qsv in ["first", "0", "2020", "@null", "a.b", "1,200", "-x", "a b", "x)", "(y", "a=b", "*", "true", "1.5", "2026-07-12"] + soup_inputs():
		qsf = shcl.format_value(qsv)
		if qsv in qsheld or qsf is None:
			continue
		qstext += f"site: {qsf}\n"
		qsheld.append(qsv)
	qsdoc = shcl.Document.parse(qstext)
	if qsdoc.count("site") != len(qsheld):
		raise SystemExit(f"site count {qsdoc.count('site')}, want {len(qsheld)}:\n{qstext}")
	if qsdoc.read_string("site(0)").value != "first":
		raise SystemExit("site(0) is not the first instance")
	for qsv in qsheld:
		qspath = f"site({shcl.quote_segment(qsv)})"
		qsr = qsdoc.read_string(qspath)
		if qsdoc.count(qspath) != 1 or qsr.value != qsv or qsr.status != shcl.Status.Good:
			raise SystemExit(f"{qsv!r} as {qspath!r}: count {qsdoc.count(qspath)}, read {qsr.value!r} {qsr.status}")
	test_id("ddykx", "format_array_is_the_setters_text")
	# format_array is the text set_string_array writes after `k: ` in a fresh
	# document, None exactly where set_string_array refuses, and it reads back
	# as the texts it was handed. Each text of the format_value fixture alone
	# and after another element, all of them at once, and none; an element is
	# format_value's text but for a thousands number, which brackets quote; and
	# the typed array setters' texts. Same fixture in every runner, plus a lone
	# surrogate, which only a Python string can hold.
	fatexts = soup_inputs() + list(FORMAT_VALUE_EXTRA) + ["\ud800"]
	faarrays = [[s] for s in fatexts] + [["x", s] for s in fatexts] + [list(FORMAT_VALUE_EXTRA), []]
	for faa in faarrays:
		fadoc = shcl.Document.parse("")
		fast = fadoc.set_string_array("k", faa)
		fatext = shcl.format_array(faa)
		if not fast:
			if fatext is not None:
				raise SystemExit(f"set_string_array refused {faa!r} ({fast}), format_array gave {fatext!r}")
			continue
		if fatext is None:
			raise SystemExit(f"no text for {faa!r}, which set_string_array took")
		if fadoc.to_canonical() != with_stamp(f"k: {fatext}\n"):
			raise SystemExit(f"{faa!r}: canonical {fadoc.to_canonical()!r}, format_array {fatext!r}")
		if shcl.Document.parse(f"k: {fatext}\n").read_string_array("k").value != faa:
			raise SystemExit(f"{faa!r} did not read back")
	# One element is format_value's text in brackets, but for a thousands
	# number.
	for fas in fatexts:
		fael, faone = shcl.format_array([fas]), shcl.format_value(fas)
		if fael is None or faone is None:
			continue
		if fas in ("1,200", "$1,200", "1,200.50", "-1,200", "80,443"):
			if faone != fas or fael != f'["{fas}"]':
				raise SystemExit(f"thousands {fas!r}: format_value {faone!r}, format_array {fael!r}")
		elif fael != f"[{faone}]":
			raise SystemExit(f"{fas!r}: format_value {faone!r}, format_array {fael!r}")
	for fain, fawant in (([], "[]"), (["80"], "[80]"), (["80", "a b", "1,200", "@null"], '[80, "a b", "1,200", @null]')):
		if shcl.format_array(fain) != fawant:
			raise SystemExit(f"{fain!r}: format_array {shcl.format_array(fain)!r}, want {fawant!r}")
	for fabad in ("abc", [5]):
		try:
			shcl.format_array(fabad)
			raise SystemExit(f"format_array took {fabad!r}")
		except TypeError:
			pass

	# The typed array setters write their values' texts the way
	# set_string_array would.
	def fa_want(*t):
		return with_stamp(f"k: {shcl.format_array(list(t))}\n")

	for fagot, fawant in (
		(fv_one(lambda d: d.set_int_array("k", [-2020, 80])), fa_want("-2020", "80")),
		(fv_one(lambda d: d.set_float_array("k", [0.1])), fa_want(shcl.format_float(0.1))),
		(fv_one(lambda d: d.set_bool_array("k", [True, False])), fa_want("true", "false")),
		(fv_one(lambda d: d.set_datetime_array("k", [fvdt])), fa_want(str(fvdt))),
		(fa_want(str(fvdt)), with_stamp('k: ["2026-07-12T14:30"]\n')),
	):
		if fagot != fawant:
			raise SystemExit(f"typed array setter wrote {fagot!r}, want {fawant!r}")

	test_id("dfya4", "set_stacked_beside_an_e028_line_keeps_its_fields")
	# set_stacked on the first of 2 same-valued array siblings, when the
	# second has fields under it (an E028 line), leaves the list in
	# brackets, so the text reloads with the same paths. Same fixture in
	# every runner.
	e28 = shcl.Document.parse_keep_lines("dup: [v]\ndup: [v]\n\tx: 1\n\tq: 1\n", shcl.Strictness.Standard)
	if e28.set_stacked("dup(0)", True) != shcl.SetStatus.Ok:
		raise SystemExit("set_stacked beside an E028 line")
	e28want = e28.paths()
	if e28want != ["dup", "dup.x", "dup.q"]:
		raise SystemExit(f"paths {e28want!r}")
	e28canon = e28.to_canonical()
	e28kept = e28.to_text_keep_lines()[0]
	for e28text in (e28canon, e28kept):
		if shcl.Document.parse(e28text).paths() != e28want:
			raise SystemExit(f"{e28text!r} reloads as another tree")
	if "dup:\n\t- v" in e28canon:
		raise SystemExit(f"stacked: {e28canon!r}")

	test_id("dftx9", "set_stacked_writes_the_list_stacked")
	# set_stacked writes a list one `- ` item per line, later array setters
	# keep it, and off, an empty list, a merge and an empty binding of its
	# name put it in brackets. A path with no list changes nothing. Same
	# fixture in every runner, plus a non-bool, which only Python can pass.
	sk = shcl.SetStatus
	skd = shcl.Document.parse("state:\n\tfirst-run-done: true\n")
	skfavs = ["/home/me/a long folder", "C:\\dir, with a comma", "x # not a comment", "[brackets]"]
	sksteps = [
		("set favorites", skd.set_string_array("state.favorites", skfavs) == sk.Ok),
		("stack favorites", skd.set_stacked("state.favorites", True) == sk.Ok),
	]
	sktext = skd.to_canonical()
	skback = shcl.Document.parse(sktext)
	sksteps += [
		("stacked text", sktext == with_stamp("state:\n\tfirst-run-done: true\n\tfavorites:\n\t\t- \"/home/me/a long folder\"\n\t\t- \"C:\\dir, with a comma\"\n\t\t- \"x # not a comment\"\n\t\t- \"[brackets]\"\n")),
		("read back", skback.read_string_array("state.favorites").value == skfavs),
		("fixpoint", skback.to_canonical() == sktext),
		# A later set keeps it stacked, one element and another type too.
		("set 80", skd.set_int_array("state.favorites", [80]) == sk.Ok),
		("still stacked", "\tfavorites:\n\t\t- 80\n" in skd.to_canonical()),
		("off", skd.set_stacked("state.favorites", False) == sk.Ok),
		("bracketed", "\tfavorites: [80]\n" in skd.to_canonical()),
		# An empty list writes as [] either way, and the next set is in brackets.
		("on again", skd.set_stacked("state.favorites", True) == sk.Ok),
		("set empty", skd.set_int_array("state.favorites", []) == sk.Ok),
		("on empty", skd.set_stacked("state.favorites", True) == sk.Ok),
		("set 1 2", skd.set_int_array("state.favorites", [1, 2]) == sk.Ok),
		("bracketed after empty", "\tfavorites: [1, 2]\n" in skd.to_canonical()),
	]
	# No list there: Ok, and nothing changes. A wildcard is refused.
	skbefore = skd.to_canonical()
	sksteps += [
		("scalar", skd.set_stacked("state.first-run-done", True) == sk.Ok),
		("missing", skd.set_stacked("nope", True) == sk.Ok),
		("not made", not skd.exists("nope")),
		("unchanged", skd.to_canonical() == skbefore),
		("wildcard", skd.set_stacked("state(*)", True) == sk.Wildcard),
	]
	with contextlib.suppress(TypeError):
		skd.set_stacked("state.favorites", 1)
		sksteps.append(("non-bool on", False))
	# A list after an empty binding of its name stays in brackets.
	ske = shcl.Document.parse("a:\na: [1, 2]\nb: [3, 4]\nb:\n")
	sksteps += [("a(1)", ske.set_stacked("a(1)", True) == sk.Ok), ("b(0)", ske.set_stacked("b(0)", True) == sk.Ok)]
	sktext = ske.to_canonical()
	sksteps += [
		("empty binding text", sktext == with_stamp("a:\na: [1, 2]\nb:\n\t- 3\n\t- 4\nb:\n")),
		("empty binding fixpoint", shcl.Document.parse(sktext).to_canonical() == sktext),
	]
	# A merge puts it back in brackets, after an earlier merge too.
	skm = shcl.Document.parse("k: [1, 2]\n")
	skm.merge(shcl.Document.parse("j: 1\n"))
	sksteps += [("stack merged", skm.set_stacked("k", True) == sk.Ok), ("merged stacked", skm.to_canonical().startswith("k:\n\t- 1\n\t- 2\n"))]
	skm.merge(shcl.Document.parse("j: 2\n"))
	sksteps.append(("merge brackets", skm.to_canonical().startswith("k: [1, 2]\n")))
	# Off for a list the file stacked: the comment among its items goes above.
	sks = shcl.Document.parse("k:\n\t- 1\n\t# note\n\t- 2\n")
	sksteps += [("off loaded", sks.set_stacked("k", False) == sk.Ok), ("off loaded text", sks.to_canonical() == with_stamp("# note\nk: [1, 2]\n"))]
	skbad = [what for what, ok in sksteps if not ok]
	if skbad:
		raise SystemExit(f"set_stacked: {skbad}")
	test_id("dfe64", "a_save_names_this_format")
	# Every text a save writes names this format: a stamp is rewritten where
	# it is, with its own head, and a text with none gets one as its last
	# line. A newer format's stamp stays, and so does a kept text that ends in
	# a raw block left open, which has nowhere to put one. A merge leaves a
	# layer's stamp out and keeps the base's last. Same fixture in every
	# runner.
	ns, nf = shcl.STAMP_LINE, shcl.FORMAT_LINE
	for ntext, ncanon, nkept in (
		("", f"{ns}\n", f"{ns}\n"),
		("a: 1\n", f"a: 1\n{ns}\n", f"a: 1\n{ns}\n"),
		("a:  1", f"a: 1\n{ns}\n", f"a:  1\n{ns}\n"),
		("a: 1\r\nb: 2\r\n", f"a: 1\nb: 2\n{ns}\n", f"a: 1\r\nb: 2\r\n{ns}\r\n"),
		("a: 1\n\n", f"a: 1\n{ns}\n", f"a: 1\n\n{ns}\n"),
		("##    Format   3\na: 1\n", f"{nf}\na: 1\n", f"{nf}\na: 1\n"),
		# A 2.0 stamp is ignored since 2026120908123388.
		# ("a: 1\n\t## SHCL format 2.0\n", f"a: 1\n\t{ns}\n", f"a: 1\n\t{ns}\n"),
		# A stamp shcl never wrote, as a pin's, stays as typed and the save adds this format's (2026120908123388).
		("## SHCL format 3.0-a37\na: 1\n", f"## SHCL format 3.0-a37\na: 1\n{ns}\n", f"## SHCL format 3.0-a37\na: 1\n{ns}\n"),
		(f"a: 1\n{ns}\n", f"a: 1\n{ns}\n", f"a: 1\n{ns}\n"),
		("a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 3.1\n"),
		("a: 1\n##    Format   4\n", "a: 1\n##    Format   4\n", "a: 1\n##    Format   4\n"),
		("a: ~~~\n\tx\n", f"a:\n\t~~~\n\t\tx\n\t~~~\n{ns}\n", "a: ~~~\n\tx\n"),
		("a: ~~~\n\t##    Format   3\n\t~~~\n", f"a:\n\t~~~\n\t##    Format   3\n\t~~~\n{ns}\n", f"a: ~~~\n\t##    Format   3\n\t~~~\n{ns}\n"),
		# The parser reads past a carriage return before a Format line, so the
		# save does too, and keeps it (2026111809400100).
		("a: 1\n\r##    Format   4\n", "a: 1\n##    Format   4\n", "a: 1\n\r##    Format   4\n"),
		("a: 1\n\r##    Format   3\n", f"a: 1\n{nf}\n", f"a: 1\n\r{nf}\n"),
	):
		ndoc = shcl.Document.parse_keep_lines(ntext, shcl.Strictness.Standard)
		if ndoc.to_canonical() != ncanon:
			fails.append(f"stamp: canonical {ntext!r}: {ndoc.to_canonical()!r}, want {ncanon!r}")
		# A newer format's text call refuses, as its save does
		# (2026111708542868); its canonical form still leaves the stamp.
		if ndoc.newer_format():
			if keep_text(ndoc) is not None:
				fails.append(f"stamp: kept {ntext!r} gave text")
			continue
		if ndoc.to_text_keep_lines() != (nkept, True):
			fails.append(f"stamp: kept {ntext!r}: {ndoc.to_text_keep_lines()!r}, want {nkept!r}")
		# Saved again, nothing changes.
		nback = shcl.Document.parse_keep_lines(nkept, shcl.Strictness.Standard)
		if nback.to_text_keep_lines()[0] != nkept or shcl.Document.parse(ncanon).to_canonical() != ncanon:
			fails.append(f"stamp: saved again, {ntext!r} changed")
	# A layer's stamp stays out of the merge, and the base's stays last.
	ndoc = shcl.Document.parse(f"a: 1\n{ns}\n")
	ndoc.merge(shcl.Document.parse(f"b: 2\n# end\n{ns}\n"))
	if ndoc.to_canonical() != f"a: 1\nb: 2\n# end\n{ns}\n":
		fails.append(f"stamp: merge wrote {ndoc.to_canonical()!r}")
	ndoc = shcl.Document.parse("a: 1\n##    Format   3\n")
	ndoc.merge(shcl.Document.parse(f"b: 2\n{ns}\n"))
	if ndoc.to_canonical() != f"a: 1\nb: 2\n{nf}\n":
		fails.append(f"stamp: merge over a Format line wrote {ndoc.to_canonical()!r}")
	if fails:
		raise SystemExit("\n".join(f"FAIL {f}" for f in fails))

	## A layer's Format line repeats the base's whatever format each names, so
	## a layer saved since and a base that wasn't merge to one line, at the top
	## and in the footer. Same fixture in every runner.
	test_id("dfe98", "a_merge_keeps_one_format_line")

	def nblock(n):
		return f"\n##\n## This config file format is SHCL.\n##    Format   {n}\n##\n"

	for nbase, nlayer, nwant in (
		(f"a: 1\n{nblock('3')}", f"b: 2\n{nblock('3.0')}", f"a: 1\nb: 2\n{nblock('3.0')}"),
		(f"a: 1\n{nblock('3.0')}", f"b: 2\n{nblock('3')}", f"a: 1\nb: 2\n{nblock('3.0')}"),
		("##    Format   3\n\na: 1\n", f"{nf}\n\nb: 2\n", f"{nf}\n\na: 1\n\nb: 2\n"),
	):
		ndoc = shcl.Document.parse(nbase)
		ndoc.merge(shcl.Document.parse(nlayer))
		if ndoc.to_canonical() != nwant:
			fails.append(f"merge: {nbase!r} under {nlayer!r} wrote {ndoc.to_canonical()!r}")
	if fails:
		raise SystemExit("\n".join(f"FAIL {f}" for f in fails))

	test_id("dgbyd", "a_verbatim_path_with_a_dot_part_names_no_file")
	# A \\?\ path with a `.` or `..` part names no file on windows, which folds neither there, so a load finds nothing and every save to it fails, with the file beside it left as it was, as in Rust. Go and C folded them for the write and wrote over that file (2026120813202613, 2026120813203719). Elsewhere the kernel folds them too.
	if os.name == "nt":
		was = "a: 1\nb: x\n"
		for sp in ("\\.\\", "\\sub\\..\\"):
			with tempfile.TemporaryDirectory() as vd:
				os.mkdir(os.path.join(vd, "sub"))
				vf = os.path.join(vd, "a.shcl")
				with open(vf, "w", encoding="utf-8", newline="") as fh:
					fh.write(was)
				vp = "\\\\?\\" + os.path.abspath(vd) + sp + "a.shcl"
				vdoc, vst = shcl.Document.load_file(vp)
				if vst == shcl.FileStatus.Clean:
					raise SystemExit(f"{sp}: load read a file")
				vdoc.set_string("c", "2")
				vcalls = (
					("parse", lambda vp=vp: shcl.Document.parse("c: 2\n").save_file(vp)),
					("load", lambda vp=vp, vdoc=vdoc: vdoc.save_file(vp)),
					("force", lambda vp=vp: shcl.Document.parse("c: 2\n").save_file_with(vp, shcl.SaveOptions(force=True))),
					("create", lambda vp=vp: shcl.Document.parse("c: 2\n").save_file_with(vp, shcl.SaveOptions(create=True))),
					("keep lines", lambda vp=vp: shcl.Document.parse("c: 2\n").save_file_keep_lines(vp)),
					("atomic", lambda vp=vp: shcl.write_file_atomic(vp, "c: 2\n")),
					("upgrade", lambda vp=vp: shcl.upgrade_file(vp, None, True)),
				)
				for vname, vcall in vcalls:
					try:
						vcall()
					except (shcl.SaveError, shcl.UpgradeError, shcl.WriteError, OSError):
						pass
					else:
						FAILS.append(f"dgbyd {sp} {vname}: no error")
					with open(vf, encoding="utf-8", newline="") as fh:
						if fh.read() != was:
							raise SystemExit(f"{sp} {vname}: a.shcl changed")
				if sorted(os.listdir(vd)) != ["a.shcl", "sub"]:
					FAILS.append(f"dgbyd {sp}: left {sorted(os.listdir(vd))}")
	else:
		test_skip()

	test_id("de60c", "windows_calls_build_their_ctypes_once")
	windows_calls_build_their_ctypes_once()

	test_id("de2w2", "nothing_unraisable_or_uncollectable")
	# Since 3.4 a cycle with __del__ is collected, so only what the collector
	# can't free at all lands in gc.garbage, such as a C type with tp_del.
	gc.collect()
	if gc.garbage:
		raise SystemExit(f"{len(gc.garbage)} uncollectable object(s) after the tests, such as {gc.garbage[:3]!r}")
	# The checks above exit on their own failures, so anything here came from
	# the hook.
	if FAILS:
		raise SystemExit("\n".join(f"FAIL {f}" for f in FAILS))
	test_id_end()
	print(f"conformance: {len(cases)} case(s) pass")
	return 0


if __name__ == "__main__":
	## An exit or an exception fails the test that was open, and any corpus
	## case it names.
	sys.unraisablehook = _unraisable
	try:
		rc = main()
	except SystemExit as e:
		if e.code not in (None, 0):
			if _corpus:
				corpus_lines(str(e.code))
			test_id_end("FAIL")
		raise
	except BaseException as e:
		if _corpus:
			corpus_lines(str(e))
		test_id_end("FAIL")
		raise
	test_id_end("FAIL" if rc else None)
	sys.exit(rc)
