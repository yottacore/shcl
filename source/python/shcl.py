# SPDX-License-Identifier: MIT
# Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

"""SHCL binding for Python: parser, accessor, writer/formatter.

Single file on purpose - the drop-in story is "copy this file into your tree".
Behavior tracks the Rust reference (source/rust/src/lib.rs) byte for byte; the
conformance corpus in project/conformance/ pins every behavior here, and the
cicd cross-binding check compares this against the reference on every run.
Structure deliberately mirrors the reference over Python idiom, so a fix there
ports here by mechanical diff (parity over idiom - see
project/style-guide_code.md).
"""

# The type gate, turned on here rather than left at its default: without this the
# checker skips every unannotated body, which in a module with no annotations is
# the whole file - a gate that cannot fail. `assignment` stays off because the
# structures mirrored from the reference are tagged tuples and index-or-None
# locals, which read as type changes to a checker and are not; everything that
# catches a real misuse (a None reaching an operator, a wrong argument, a bad
# return) is live.
# mypy: check-untyped-defs, disable-error-code="assignment"

from __future__ import annotations

import bisect
import errno
import functools
import itertools
import math
import os
import re
import stat
import sys
import time
import types
from collections.abc import Callable
from datetime import timedelta
from decimal import Decimal
from enum import Enum, IntEnum
from typing import Any, Generic, NamedTuple, TypeVar

# The public surface, stated rather than inferred: without this `from shcl
# import *` hands out this module's own imports (math, os, stat, Decimal, Enum)
# alongside the real API. Anything else at module level starts with `_`, and
# check-docs holds this list to the reference's pub items.
__all__ = [
	"DateTime",
	"Diagnostic",
	"Document",
	"Field",
	"FORMAT_LINE",
	"DurationUnit",
	"FORMAT_LINE_HEAD",
	"FORMAT_MAJOR",
	"FORMAT_MINOR",
	"FORMAT_NAMES",
	"FileStatus",
	"GEN_BANNER",
	"LoadError",
	"LoadOptions",
	"MAX_DEPTH",
	"MIGRATED_LINE",
	"Migration",
	"NamedSchema",
	"Piece",
	"Quote",
	"Read",
	"Rules",
	"SCHEMA_LINE_HEAD",
	"STAMP_HEAD",
	"STAMP_LINE",
	"SaveChanged",
	"SaveExists",
	"SaveError",
	"SaveFailed",
	"SaveOptions",
	"SaveRefused",
	"SaveTooNew",
	"SaveOldFormat",
	"SchemaStatus",
	"SegTok",
	"SetStatus",
	"Severity",
	"ShclDateTime",
	"SizeUnit",
	"Status",
	"StatusError",
	"Strictness",
	"Tokens",
	"Upgrade",
	"UpgradeAmbiguous",
	"UpgradeBackupTaken",
	"UpgradeBadFrom",
	"UpgradeError",
	"UpgradeErrorsLeft",
	"UpgradeFailed",
	"UpgradeNotFound",
	"ValueKind",
	"WriteError",
	"WriteStatus",
	"backup_file_name",
	"find_format",
	"format_array",
	"format_diagnostic",
	"format_float",
	"format_value",
	"format_version",
	"generate",
	"known_format",
	"migrate",
	"migrate_unstamped",
	"parse_datetime",
	"quote_segment",
	"read_file",
	"read_format_version",
	"read_named_schema",
	"read_schema_ref",
	"schema_ref",
	"suppress_declared_reopens",
	"suppress_declared_repeats",
	"tokenize",
	"tokenize_value",
	"unconverted_line",
	"upgrade",
	"upgrade_dated",
	"upgrade_file",
	"write_backup",
	"write_file_atomic",
]

# ---------------------------------------------------------------------------
# Public surface
# ---------------------------------------------------------------------------


class Strictness(Enum):
	Loose = 1
	Standard = 2
	Strict = 3

	@staticmethod
	def from_arg(s: str) -> Strictness | None:
		"""Accepts the CLI spellings: loose|standard|strict or 1|2|3."""
		return {
			"loose": Strictness.Loose, "1": Strictness.Loose,
			"standard": Strictness.Standard, "2": Strictness.Standard,
			"strict": Strictness.Strict, "3": Strictness.Strict,
		}.get(_ascii_lower(s))


class Severity(Enum):
	# .name renders "Error"/"Hint" - that spelling is the `check` output contract.
	Error = 1
	Hint = 2


class Status(Enum):
	# Values are the CLI exit codes, so status_code is just Status.value. The
	# order is severity, so a worst-of aggregate takes the last; BadPath is
	# last, with the usage exit 1. BadPath is a path the scanner refused or one
	# with a `: value` part; NotFound is a usable path that matched nothing.
	Good = 0
	Empty = 2
	NotFound = 3
	BadType = 4
	Multiple = 5
	BadPath = 1


# Severity, for a worst-of aggregate: the values are exit codes, not an order.
_STATUS_ORDER = {s: i for i, s in enumerate(Status)}


class SetStatus(Enum):
	"""What a setter did: Ok when the write applied, or why it wrote nothing.
	check_set_path() gives the path's half of it, the reasons up to
	UnderArray, without writing. The rest are about the value, so only a
	setter gives them. When both halves are wrong the path's reason wins.
	New values go on the end; every binding numbers them in this order.

	Only Ok is true, so `if not doc.set_int(...)` still means refused. A
	plain IntEnum would make Ok the false one (style guide, Python)."""
	Ok = 0
	BadPath = 1       # empty, scanner-refused, or a name or `(value)` it would create that does not read back
	ValueInPath = 2   # the path has a `: value` part; a write takes its value separately
	Wildcard = 3      # wildcards are query-only
	NoSuchIndex = 4   # a `(k)` instance that is not there, and a write never creates one
	TooDeep = 5       # deeper than the nesting cap; the writer never creates past it
	Multiple = 6      # a step matches more than one field; `(k)` or `(value)` picks one
	UnderArray = 7    # a field it would create under one holding an array (E028)
	HasChildren = 8   # an array on a field with lines under it (E028)
	NotFinite = 9     # a NaN or infinite float
	BadDateTime = 10  # a datetime the reader would refuse, such as month 13
	BadRawInfo = 11   # a raw block's info string holds a `#` or a line break
	BadRawBody = 12   # a raw block's body has a line ending in a carriage return
	BadComment = 13   # comment text holding a line break
	NotOneValue = 14  # set_literal text that is not one value
	NotUtf8 = 15      # text with no UTF-8 spelling, such as a lone surrogate
	OutOfRange = 16   # an int past the 64-bit range the other bindings hold
	NoReadBack = 17   # any other value that would not read back; none is known
	RawBlock = 18     # a default of another type at a raw block, whose body a replace would lose

	def __bool__(self) -> bool:
		return self is SetStatus.Ok


class ValueKind(Enum):
	"""What the value at a path is, as kind() and read_kind() give it. Empty
	is a field with nothing after the colon, a section's header included;
	`x: []` is an Array with no elements. The order is every binding's."""
	Empty = 0
	Scalar = 1
	Array = 2
	Raw = 3


_VALUE_KINDS = {"empty": ValueKind.Empty, "cell": ValueKind.Scalar, "array": ValueKind.Array, "raw": ValueKind.Raw}


class Diagnostic:
	__slots__ = ("line", "severity", "message", "code")
	line: int
	severity: Severity
	message: str
	code: str

	def __init__(self, line: int, severity: Severity, message: str, code: str):
		self.line = line          # 1-based
		self.severity = severity
		self.message = message
		self.code = code          # stable machine code (E001.., H001..); the contract

	# The reference derives Debug, and repr() is that.
	def __repr__(self) -> str:
		return f"Diagnostic(line={self.line}, severity={self.severity}, message={self.message!r}, code={self.code!r})"

	# The reference's Display: the line format_diagnostic gives.
	def __str__(self) -> str:
		return format_diagnostic(self)


class Field:
	"""One field as a listing shows it: the path that reads exactly that
	field, written the way instance_paths() writes it, the name as stored,
	the value as instances() gives it, and the 1-based source line (0 for a
	node a setter built)."""
	__slots__ = ("path", "name", "value", "line")
	path: str
	name: str
	value: str
	line: int

	def __init__(self, path: str = "", name: str = "", value: str = "", line: int = 0):
		self.path = path
		self.name = name
		self.value = value
		self.line = line

	# The reference derives PartialEq and Debug.
	def __eq__(self, other: object) -> bool:
		if not isinstance(other, Field):
			return NotImplemented
		return (self.path, self.name, self.value, self.line) == (other.path, other.name, other.value, other.line)

	def __hash__(self) -> int:
		return hash((self.path, self.name, self.value, self.line))

	def __repr__(self) -> str:
		return f"Field(path={self.path!r}, name={self.name!r}, value={self.value!r}, line={self.line})"


_T = TypeVar("_T")


class Read(Generic[_T]):
	"""Value plus status plus the original raw text (when the path resolved).
	Array reads also give one status per slot (element, or wildcard instance)
	in .slots; .status is then the worst slot. Scalar reads and the status
	twins of the plain calls (read_count, read_lines, try_remove and the rest)
	leave .slots empty.
	.line is the 1-based source line of the resolved binding (0 when the path
	did not resolve to one node, or the node was writer-built), so a consumer
	check the schema cannot express can still cite the line. .quoted is True
	when the read's single scalar element was quoted in the source - the escape
	hatch that lets a downstream language reserve @null while "@null" stays a
	plain string. Arrays, raw blocks, and empties leave it False. A written
	value counts as quoted when a save would quote it. .backtick is True when
	that element was a backtick value: raw text the program decodes itself,
	which SHCL hands back as written. A backtick value counts as quoted too."""
	__slots__ = ("value", "status", "raw", "slots", "line", "quoted", "backtick")
	value: _T
	status: Status
	raw: str | None
	slots: list[Status]
	line: int
	quoted: bool
	backtick: bool

	def __init__(self, value: _T, status: Status, raw: str | None, slots: list[Status] | None = None):
		self.value = value
		self.status = status
		self.raw = raw
		self.slots = slots if slots is not None else []
		self.line = 0
		self.quoted = False
		self.backtick = False

	# The reference derives Debug. Enum members are written with str(), since a
	# list's repr would print the slots as <Status.Good: 0> beside a plain
	# Status.Good for .status.
	def __repr__(self) -> str:
		slots = ", ".join(str(x) for x in self.slots)
		return (f"Read(value={self.value!r}, status={self.status}, raw={self.raw!r}, "
			f"slots=[{slots}], line={self.line}, quoted={self.quoted}, backtick={self.backtick})")

	def _at(self, line: int, el: _Element | None) -> Read[_T]:
		self.line = line
		self.quoted = el is not None and el.quoted
		self.backtick = el is not None and el.mark is _Mark.BACKTICK
		return self

	def ok(self) -> bool:
		"""Whether the author addressed this field at all: Good or Empty. Note
		this deliberately answers differently from the convenience tier, which
		falls back on Empty like any other non-Good read - ok() asks "is this
		field spoken for", get_*_or() asks "do I have a usable value", and an
		explicitly emptied field is the case where those two diverge."""
		return self.status in (Status.Good, Status.Empty)


class LoadError(Exception):
	"""A failed strict load. Includes the full diagnostics list AND the document
	the parse produced anyway - recover-and-continue means the diagnostics are
	the point, and the tree is what a Standard load would have kept."""
	diagnostics: list[Diagnostic]
	document: Document | None

	def __init__(self, diagnostics: list[Diagnostic], document: Document | None = None):
		self.diagnostics = diagnostics
		self.document = document
		# Name the first few failures right in the message; the bare count made
		# callers dig for information the error was already holding.
		errs = [d for d in diagnostics if d.severity == Severity.Error]
		msg = f"strict load failed: {len(errs)} error diagnostic(s)"
		for d in errs[:3]:
			msg += f"; line {d.line}: {d.code} {d.message}"
		if len(errs) > 3:
			msg += f"; +{len(errs) - 3} more"
		super().__init__(msg)


class SaveError(Exception):
	"""Base for the ways a save does not happen. They are separate classes
	so a caller can tell them apart with `except` rather than by matching on the
	message: a refusal or another program's edit is theirs to reverse, a write
	failure is not."""


class SaveRefused(SaveError):
	"""The lost-content gate fired: this save would delete content from the
	file (see lost_count). save_file_lossy is the override."""
	path: str | os.PathLike[str]
	lost: int

	def __init__(self, path: str | os.PathLike[str], lost: int):
		self.path = path
		self.lost = lost
		super().__init__(f"{path}: refusing to save: this write would delete {lost} line(s) or value(s) from the file; the diagnostics say which, and save_file_lossy writes anyway")


class SaveFailed(SaveError):
	"""The write itself failed; the message is what the system reported, and
	status says why."""
	status: WriteStatus

	def __init__(self, message: str, status: WriteStatus):
		self.status = status
		super().__init__(message)


class SaveChanged(SaveError):
	"""What is at the path now is neither what the load read nor what this
	document's last save wrote: another program's edit, or a file this
	document never read. Nothing at the path is no change. Nothing was
	written; SaveOptions.force is the override."""
	path: str | os.PathLike[str]

	def __init__(self, path: str | os.PathLike[str]):
		self.path = path
		super().__init__(f"{path}: refusing to save: what's there isn't what this document read or wrote; nothing written, and force writes over it")


class SaveExists(SaveError):
	"""SaveOptions.create found a file already there, or another save made it
	first. Nothing was written."""
	path: str | os.PathLike[str]

	def __init__(self, path: str | os.PathLike[str]):
		self.path = path
		super().__init__(f"{path}: refusing to save: a file is already there, but create asks for a new one; nothing written")


class SaveTooNew(SaveError):
	"""The document was read from a newer format (see newer_format), so a save
	would write its lines by these rules. Nothing was written, and no option
	overrides it. From to_text_keep_lines the path is empty."""
	path: str | os.PathLike[str]

	def __init__(self, path: str | os.PathLike[str]):
		self.path = path
		# A text call refuses with no path, since it writes nothing itself.
		head = f"{path}: " if str(path) else ""
		super().__init__(f"{head}refusing to save: the document has lines from a newer format than this reader's; nothing written")


class SaveOldFormat(SaveError):
	"""The file the document was loaded from, or a layer merged into it, is an older format, and line of that file
	reads differently in this one, so a save would put this format's stamp
	over lines it never converted (see unconverted_line). upgrade_file
	converts it. Nothing was written, and no option overrides it. From
	to_text_keep_lines the path is empty."""
	path: str | os.PathLike[str]
	line: int

	def __init__(self, path: str | os.PathLike[str], line: int):
		self.path = path
		self.line = line
		head = f"{path}: " if str(path) else ""
		super().__init__(f"{head}refusing to save: line {line} was written for an older format and reads differently in this one, so the file needs upgrade first; nothing written")


class SaveOptions:
	"""How save_file_with saves. The default is save_file. lossy writes even
	when the save deletes content from the file, as save_file_lossy does.
	keep_lines keeps the lines no edit touched, as save_file_keep_lines does.
	force writes over whatever is at the path, even a file this document never
	read or one changed since, for a caller that means to replace it.
	create only makes a new file, and raises SaveExists when one is there, even
	one another save makes at the same time. mode is the permission bits
	(0o777) a file this save makes gets, exactly, whatever the umask; 0 is an
	ordinary create's. A file already there keeps its own, and windows has no
	such bits. banner gives the document the info block before the save, as
	set_banner(True) does, so the file ends with it and its Format line is the
	stamp. Off, the save adds no block, only the stamp."""
	__slots__ = ("lossy", "keep_lines", "force", "create", "mode", "banner")

	def __init__(self, lossy: bool = False, keep_lines: bool = False, force: bool = False,
			create: bool = False, mode: int = 0, banner: bool = False) -> None:
		self.lossy = lossy
		self.keep_lines = keep_lines
		self.force = force
		self.create = create
		self.mode = mode
		self.banner = banner


class LoadOptions:
	"""How Document.load_file_opts loads. The default is load_file_with. The
	level is its own argument, since it is the one choice every load makes,
	and an all-zero options struct in Go and C would be Loose. keep_lines keeps
	the text for to_text_keep_lines, as load_file_keep_lines does; with
	migrate, the text kept is the migrated one. migrate parses the file
	converted to this format, from the format its text and mtime give, rather
	than the file itself. Only the document changes: the file is not written,
	and a save checks the path against the bytes the load read, so a save over
	the file gets every check a plain load's does. from_ is the format the
	file was written in, by a name in FORMAT_NAMES or a major alone, as
	upgrade()'s from_. It overrides the file's stamp and what find_format()
	reads off it. It is ignored without migrate. A name known_format()
	refuses converts nothing: the file is read as it is, with an E030 at
	line 0."""
	__slots__ = ("keep_lines", "migrate", "from_")

	def __init__(self, keep_lines: bool = False, migrate: bool = False, from_: str | None = None) -> None:
		self.keep_lines = keep_lines
		self.migrate = migrate
		self.from_ = from_


class _Seen:
	"""What a save checks the bytes at its path against: what the load read,
	and what this document's last save wrote. No path is kept, since a path
	taken at the load names another file by the save once a folder or a link
	on it changes, and every spelling of one file reads the same bytes."""
	__slots__ = ("read", "saved", "mtime", "migrated", "older", "layer")

	def __init__(self) -> None:
		# None when the load found nothing there, or no load read a file.
		self.read: str | None = None
		self.saved: str | None = None
		# The mtime of the file read came from, for find_format.
		self.mtime: float | None = None
		# A load with migrate read it: (from_,), else None.
		self.migrated: tuple[str | None] | None = None
		# What unconverted gives, worked out on the first save.
		self.older: int | None = None
		# The first merged layer's unconverted answer, since its lines are in the document now (2026121611320932).
		self.layer = 0

	def unconverted(self) -> int:
		"""The line a save names when it refuses to put this format's stamp over a file found to be an older format and not converted, as unconverted_line gives it. After a load with migrate, which converted it, the first line the upgrade with the same from_ names in errors_left, since that load keeps such a line as typed, or the first piece it counts as reading 2 ways, which the load gives E031 (2026120219214186), else the first line _kept_by_stamp gives (2026120116172612). 0 from a parse, which read no file (2026120215010501). Then a merged layer's line, which names a line of that layer's file (2026121611320932)."""
		return self._own_unconverted() or self.layer

	def _own_unconverted(self) -> int:
		if self.read is None:
			return 0
		if self.older is None:
			if self.migrated is None:
				self.older = unconverted_line(self.read, self.mtime) or 0
			else:
				apart: list[int] = []
				left = _upgrade_at(self.read, self.mtime, self.migrated[0], False, apart).errors_left or apart
				if not left:
					left = _kept_by_stamp(self.read, self.mtime, self.migrated[0])
				self.older = left[0] if left else 0
		return self.older

	def expects(self, path: str | os.PathLike[str]) -> _Expect | None:
		"""What the write may find at path, as given and read now, or None
		when its bytes are neither what the load read nor what the last save
		wrote. Nothing there means no bytes to lose, so a save-as to a new
		name and a file removed since the load are written, as an editor
		writes them, but only as a new file. Content only, so a touch alone is
		no change.
		Something that isn't a regular file is left to the write, which
		refuses it, and so is a path the write can't reach a file through:
		part of it a file, a folder not there, or a link cycle. A file that
		can't be read is a change, since the rename that replaces it needs no
		read access."""
		try:
			now = _read_regular(os.fspath(path))
		except FileNotFoundError:
			return _Expect.NO_FILE
		except (NotADirectoryError, ValueError):
			# ValueError is a NUL in the path, which the write refuses the
			# same way.
			return _Expect.NO_FILE
		except OSError as e:
			return _Expect.NO_FILE if e.errno == errno.ELOOP else None
		if now is None:
			return _Expect.NO_FILE
		if any(t is not None and t.encode("utf-8") == now for t in (self.read, self.saved)):
			return _Expect.ANY
		return None


class _Expect(Enum):
	"""What _write_file_how may find at its path. It looks again for itself,
	and a file another save had moved out for a moment can be back by then
	(2026122118092602)."""
	# A regular file is replaced.
	ANY = 0
	# The changed check found no file, so one there now is SaveChanged.
	NO_FILE = 1
	# A create-only save: anything there is SaveExists, a link to nowhere too.
	NOTHING = 2


def _read_regular(path: str) -> bytes | None:
	"""The bytes of the regular file at path, for a check that it didn't
	change. None when something else is there, such as a FIFO swapped in,
	which the open doesn't wait on. Raises OSError as the open or read does."""
	if not stat.S_ISREG(os.stat(path).st_mode):
		return None
	no_wait = getattr(os, "O_NONBLOCK", 0)
	# codeql[py/file-not-closed] the with just below owns the descriptor and closes it
	fd = os.open(path, os.O_RDONLY | getattr(os, "O_BINARY", 0) | no_wait)
	with open(fd, "rb") as f:
		if no_wait:
			os.set_blocking(fd, True)
		if not stat.S_ISREG(os.fstat(fd).st_mode):
			return None
		return f.read()


class ShclDateTime:
	"""Local (floating) date/time unless a zone suffix was present. Fields mirror
	what was written: a date-only value has no time, and vice versa."""
	__slots__ = ("date", "time", "frac", "zone")
	date: tuple[int, int, int] | None            # (year, month, day)
	time: tuple[int, int, int | None] | None     # (hour, minute, seconds-if-written)
	frac: str | None                             # fractional-second digits as typed
	zone: tuple[str, int | None] | None          # ("utc", None) | ("offset", minutes)

	def __init__(
		self,
		date: tuple[int, int, int] | None = None,
		time: tuple[int, int, int | None] | None = None,
		frac: str | None = None,
		zone: tuple[str, int | None] | None = None,
	):
		self.date = date
		self.time = time
		self.frac = frac
		self.zone = zone

	# Field by field, as the reference derives it. Same-moment comparison is a
	# different question and lives in the value code: `12:00:00Z` and
	# `12:00:00+00:00` are one moment and two values.
	def __eq__(self, other: object) -> bool:
		if not isinstance(other, ShclDateTime):
			return NotImplemented
		return (self.date, self.time, self.frac, self.zone) == (
			other.date, other.time, other.frac, other.zone)

	def __hash__(self) -> int:
		return hash((self.date, self.time, self.frac, self.zone))

	def __repr__(self) -> str:
		return (f"ShclDateTime(date={self.date!r}, time={self.time!r}, "
			f"frac={self.frac!r}, zone={self.zone!r})")

	def __str__(self) -> str:
		out = []
		if self.date is not None:
			y, m, d = self.date
			out.append(f"{y:04d}-{m:02d}-{d:02d}")
			if self.time is not None:
				out.append("T")
		if self.time is not None:
			h, mi, s = self.time
			out.append(f"{h:02d}:{mi:02d}")
			if s is not None:
				out.append(f":{s:02d}")
			if self.frac is not None:
				out.append("." + self.frac)
		if self.zone is not None:
			if self.zone[0] == "utc":
				out.append("Z")
			else:
				off = self.zone[1] or 0   # ("offset", minutes); the None slot is utc's
				sign = "-" if off < 0 else "+"
				a = abs(off)
				out.append(f"{sign}{a // 60:02d}:{a % 60:02d}")
		return "".join(out)


# The name the Go binding uses for the same type; either spelling works.
DateTime = ShclDateTime


def format_float(v: float) -> str:
	"""Float -> string, matching the reference: positional, shortest round-trip,
	never scientific. inf/NaN written as the reference writes them."""
	if math.isnan(v):
		return "NaN"
	if v == math.inf:
		return "inf"
	if v == -math.inf:
		return "-inf"
	# Don't use Decimal arithmetic here, not even normalize(). It rounds to the program's own decimal context, so a low precision there cut the digits (2026122700363311).
	digits = format(Decimal(_num_text(v)), "f")
	return digits.rstrip("0").rstrip(".") if "." in digits else digits


def _num_text(v):
	# The digits of the number v holds. A subclass of int or float can spell itself otherwise: an (int, Enum) member's str is its name, and an IntEnum's was too before 3.11, so set_int wrote `m: M.FAST` at Ok (2026120920324282). A bool keeps its own repr.
	if isinstance(v, float):
		return float.__repr__(v)
	if isinstance(v, int) and not isinstance(v, bool):
		return int.__repr__(v)
	return repr(v)


def format_value(text: str) -> str | None:
	"""One value the way set_string writes it after the colon of a field it
	makes, so `k: 2020`, `k: "a b"`, `k: 1,200`. Every scalar setter writes
	its value's text the same way, so format_value(format_float(v)) is what
	set_float writes, and the same goes for an int, a bool or a datetime's
	text. An overwrite can keep the old value's quote kind instead. None when
	set_string would refuse the text (NotUtf8, NoReadBack); a non-str is a
	TypeError, as there."""
	_want("format_value", text, "str")
	# The setter's own path: the same element, emitter and read-back check.
	v = _cell_of(text)
	if not _value_reads_back(v):
		return None
	return _emit_value_text(v)


def format_array(texts: list[str]) -> str | None:
	"""An array the way set_string_array writes it after the colon of a field
	it makes, brackets and all, so `k: [80, "a b", "1,200"]`. One element is
	`[80]` and none is `[]`. An element is quoted where format_value would
	leave it bare only for a thousands number, whose comma would split it in
	brackets. Every typed array setter writes its values' texts the same way.
	None when set_string_array would refuse the texts (NotUtf8, NoReadBack); a
	str or a non-str element is a TypeError, as there."""
	texts = _want_all("format_array", texts, "str")
	# The array setter's own path, as format_value is the scalar one's.
	v = _array_cell(texts)
	if not _value_reads_back(v):
		return None
	return _emit_value_text(v)


# ---------------------------------------------------------------------------
# In-memory model
# ---------------------------------------------------------------------------
# One rule covers everything: a node is (field-name, value, children); nodes
# merge when (name, value) matches; empty values merge into the wrapper node.


class _Mark(Enum):
	"""How an element was written. The writer keeps the author's quote kind
	where the text allows it, and a backtick value stays in backticks."""
	BARE = 0
	SINGLE = 1
	DOUBLE = 2
	BACKTICK = 3


class _Element:
	__slots__ = ("text", "mark")   # text: the logical string - quotes stripped, escapes resolved
	# Declared, not assigned - __slots__ forbids class attributes. The point is
	# the type gate: without a type here every field is Any and the checker has
	# nothing to check.
	text: str
	mark: _Mark

	def __init__(self, text, mark):
		self.text = text
		self.mark = mark

	@property
	def quoted(self) -> bool:
		return self.mark is not _Mark.BARE


class _Lead:
	"""One whole-line comment held as trivia, plus whether a blank line preceded
	it - so a blank between comment-only regions survives the round-trip
	(blank runs collapse to one, same as nodes)."""
	__slots__ = ("text", "blank_before", "depth", "line", "kept")

	def __init__(self, text, blank_before, depth=0, line=0, kept=False):
		self.text = text
		self.blank_before = blank_before
		# Levels deeper than the place it is emitted at. A comment written
		# under the one before it keeps that nesting, so a commented-out block
		# comes back in its shape.
		self.depth = depth
		# The source line it was read from, for the save that keeps lines; 0
		# for one a write made or moved.
		self.line = line
		# A misplaced line kept as written that the settle turned into a
		# comment, since as written it would bind. It is still the user's line,
		# not a comment, so clear_comments and comments leave it alone.
		self.kept = kept

	def is_kept_line(self):
		"""A line the load kept as written, settled or not. The save gate
		counts these (design.md, Kept lines under edits)."""
		return self.kept or not self.text.startswith("#")


def _comment_depth(chain, held, base, text, indent):
	"""How many levels past its place a pending line is written: the place's
	own level for a comment no deeper than `base`, the place's own indent,
	which also starts a new chain; for a deeper one, one level under the
	nearest comment before it whose indent its own extends, level with one it
	equals, or at the place's level when there is none. `chain` holds those
	comments' indents with their depths, innermost last. A field line kept
	for its value or name goes by the same rule over `held`, the kept lines
	before it: it holds its level on a reload, so it goes deeper only under
	one of those, which a reload holds open for it. That line then takes its
	place in `chain` at its own level, so a comment nests under it too
	(2026100218185700). A misplaced line, which has its own indent, sits at
	the place's level and leaves both alone."""
	if text.startswith((" ", "\t")):
		return 0
	if text.startswith("#"):
		return _chain_depth(chain, base, indent)
	depth = _chain_depth(held, base, indent)
	# It is written at its own level, so on a reload nothing at that level or
	# deeper is left for a comment after it to nest under.
	while chain and not (chain[-1][1] < depth and len(indent) > len(chain[-1][0]) and indent.startswith(chain[-1][0])):
		chain.pop()
	chain.append((indent, depth))
	return depth


def _chain_depth(chain, base, indent):
	"""_comment_depth() over one chain."""
	if not (len(indent) > len(base) and indent.startswith(base)):
		chain[:] = [(indent, 0)]
		return 0
	while chain:
		ind, depth = chain[-1]
		if ind == indent:
			return depth
		if len(indent) > len(ind) and indent.startswith(ind):
			break
		chain.pop()
	depth = chain[-1][1] + 1 if chain else 0
	chain.append((indent, depth))
	return depth


def _is_field(text):
	"""A pending line kept for what it says, not for where it sits: neither a
	comment nor a misplaced line, which has its own indent."""
	return not text.startswith(("#", " ", "\t"))


class _Pend:
	"""A pending whole-line comment during parse: text, source indent (used only
	to decide whether it hangs on a deeper block), and the blank it consumed.
	`ceiling` is the shortest incoming indent already checked against it: a
	later check can only hang it from a shorter one, so a longer one skips it."""
	__slots__ = ("text", "indent", "blank_before", "ceiling", "line")

	def __init__(self, text, indent, blank_before, line):
		self.text = text
		self.indent = indent
		self.blank_before = blank_before
		self.ceiling = len(indent)
		self.line = line


# Shared empty element list for the kinds that have none: only "array" ever
# mutates els (the stacked-list append checks kind first), so "empty" and
# "raw" values all point at this one tuple instead of a list each.
_EMPTY_ELS: tuple = ()


class _Value:
	# kind: "empty" | "cell" (one scalar, in els[0]) | "array" (els: `[a, b]`
	# or a stacked list; `[]` is the empty array) | "raw"
	# (content/info/fence_char/fence_len)
	__slots__ = ("kind", "els", "content", "info", "fence_char", "fence_len")
	kind: str
	els: list     # _EMPTY_ELS when the kind has no elements; a list for "cell" and "array"
	content: str
	info: str
	fence_char: str
	fence_len: int

	def __init__(self, kind):
		# Empty rather than None for the fields the kind decides: a kind never
		# reads the fields it does not use, and an empty value of the declared
		# type means no guard at each use.
		self.kind = kind
		self.els = _EMPTY_ELS
		self.content = ""
		self.info = ""
		self.fence_char = ""
		self.fence_len = 0

	def is_empty(self):
		return self.kind == "empty"

	def copy(self):
		"""Independent copy, element list included - a clone or a merged-in value
		has to survive the document it came from being released."""
		v = _Value(self.kind)
		if self.kind == "cell" or self.kind == "array":
			v.els = [_Element(e.text, e.mark) for e in self.els]
		v.content = self.content
		v.info = self.info
		v.fence_char = self.fence_char
		v.fence_len = self.fence_len
		return v

	def display(self):
		"""Human/display form; also what selectors match against (case-sensitive).
		An array is its canonical bracket form, so `x: 80` and `x: [80]` never
		display alike."""
		if self.kind == "empty":
			return ""
		if self.kind == "cell":
			return self.els[0].text
		if self.kind == "array":
			return _emit_array(self.els)
		return self.content


def _empty():
	return _Value("empty")


def _cell(els):
	v = _Value("cell")
	v.els = els
	return v


def _array(els):
	v = _Value("array")
	v.els = els
	return v


def _raw(content, info, fence_char, fence_len):
	v = _Value("raw")
	v.content = content
	v.info = info
	v.fence_char = fence_char
	v.fence_len = fence_len
	return v


def _literal_value(text):
	# Read text as the value half of a line, for the setters that take value
	# syntax rather than data: whatever a file line means with this text is
	# what gets stored, so a trailing blank comes off as it would in a file.
	# What is refused is what a file reports as an error, since a setter has no
	# diagnostic to report it with: a line break, which no file line can hold,
	# a malformed bracket array (E019), and whatever a value is refused for on
	# a line: a loose comma (E026), an unterminated quote (E017), a bad escape
	# (E023), or what bare text may not hold (E025). A `#` outside quotes is
	# refused too. In a file it opens a comment and the value ends there, so
	# the text after it would be dropped with nothing to say so. A bracket
	# array is stored as an array.
	if "\n" in text:
		return None
	tok = Tokens()
	s = _value_half(text, tok)
	# A fence opener has no body here, so it is stored as the text it is, as
	# before backtick values.
	fence = _fence_open(s[tok.value[0]:tok.value[1]].decode("utf-8", "surrogatepass")) is not None
	if (tok.comment is not None
			or _array_fault(tok) is not None
			or (len(tok.elements) > 1 and tok.array is None)
			or (not fence and _value_fault(tok, s) is not None)):
		return None
	# No source wrote it either, so bare text the save quotes counts as
	# quoted, as from the other setters. The author's quotes stay.
	v = _cell_of_tokens(tok, s)
	for i, e in enumerate(v.els):
		if e.mark is _Mark.BARE:
			v.els[i] = _new_scalar(e.text) if v.kind == "cell" else _new_element(e.text)
	return v


def _keep_mark(old, new):
	# An overwrite keeps the quote kind the old value was written in, when the
	# new text can be written that way (value-syntax.md, Canonical output). The
	# kind is the one a save writes, so the answer is the same after a reload.
	# A thousands number stays bare whatever it replaces, since in quotes Loose
	# would read it as a number (spec.md).
	if old.kind != "cell" or new.kind != "cell":
		return
	was, now = old.els[0], new.els[0]
	if _thousands_number(now.text) is not None:
		return
	first = _emit_scalar(was)[:1]
	if first == "'":
		written = _Mark.SINGLE
		fits = "'" not in now.text
	elif first == '"':
		written = _Mark.DOUBLE
		fits = '"' not in now.text
	elif first == "`" and was.mark is _Mark.BACKTICK:
		written = _Mark.BACKTICK
		fits = _backtick_holds(now.text)
	else:
		return
	if fits:
		before = now.mark
		now.mark = written
		if not _value_reads_back(new):
			now.mark = before


def _fits_i64(v):
	# Python's int is unbounded, the other three bindings' are 64-bit. Text for a
	# value outside that range reads back bad-type in every binding, python
	# included, so a setter refuses it rather than writing a value nothing can
	# read. Same range-check the CLI already does on its side.
	return -(1 << 63) <= v <= (1 << 63) - 1


def _cell_of(text):
	return _cell([_new_scalar(text)])


def _want(setter, v, kind):
	# A typed setter takes exactly the type its name says; anything else is a
	# programming error and raises, rather than writing text every reader of
	# that type would call bad-type (set_int of 3.5 wrote `3.5`). bool is a
	# subclass of int in Python, so it is carved out of int and float by hand.
	if kind == "int":
		ok = isinstance(v, int) and not isinstance(v, bool)
	elif kind == "float":
		ok = isinstance(v, (int, float)) and not isinstance(v, bool)
	elif kind == "bool":
		ok = isinstance(v, bool)
	elif kind == "str":
		ok = isinstance(v, str)
	else:
		ok = isinstance(v, ShclDateTime)
	if not ok:
		raise TypeError(f"{setter}: want {kind}, got {type(v).__name__}")


def _want_count(call, name, v):
	# Rust and C take these unsigned, so a negative can't be passed there. Here it was read as a count anyway: a mode of -1 made a file anyone can write, and a cap of -1 dropped every line (2026112812433082).
	_want(call, v, "int")
	if v < 0:
		raise ValueError(f"{call}: {name} can't be negative, got {v}")


def _want_all(setter, v, kind):
	# A sequence, not any iterable. A str is a sequence of one-character strings,
	# so set_string_array("abc") wrote three elements; a generator is consumed by
	# the check and the setter then reads an empty one and reports success.
	if isinstance(v, (str, bytes, bytearray)):
		raise TypeError(f"{setter}: want a list of {kind}, got {type(v).__name__}")
	items = list(v)
	for x in items:
		_want(setter, x, kind)
	return items


def _as_float(v):
	# An int is written as the f64 the other bindings would hold, so
	# 9007199254740993 reads as 9007199254740992 and not its exact digits. One
	# past the float range has no f64 but inf, which is what a caller of the
	# reference would have been holding.
	try:
		return float(v)
	except OverflowError:
		return math.inf if v > 0 else -math.inf


def _array_cell(texts):
	# An array setter's value: written in brackets whatever its length, so one
	# element is `[80]` and none is `[]`.
	return _array([_new_element(t) for t in texts])


def _choose_fence(content):
	"""Pick a backtick fence long enough that no content line closes it early."""
	maxrun = 0
	for line in content.split("\n"):
		t = line.strip(" \t")
		if t and all(ch == "`" for ch in t):
			maxrun = max(maxrun, len(t))
	return ("`", max(3, maxrun + 1))


class _Trivia:
	"""Comment trivia, boxed off to the side: most nodes have none, and the
	four empty containers were a third of every node. Verbatim from `#` to end
	of line. Never part of identity or reads; merged instances concatenate
	leading, first trailing wins (later ones demote to leading - a canonical
	line has room for one)."""
	__slots__ = ("leading", "trailing", "after", "inside", "head", "among", "notes")

	def __init__(self):
		self.leading = []
		self.trailing = ""        # empty = none
		# Whole-line comments that followed this node's subtree at a deeper
		# indent than the next binding - they belong to this block, not the next
		# node, so a run trailing a block's last child stays put instead of
		# re-attaching dedented. Emitted after the subtree at this node's depth.
		self.after = []
		# Whole-line comments written inside this node's block when no bound
		# child could take them - a header whose children are all commented
		# still owns those lines. Emitted after the subtree one level deeper
		# than this node.
		self.inside = []
		# The comments that open this node's block: above its first child and
		# set off from it by a blank, so they are the block's, not the child's.
		# The root's are the top of the file. Emitted after the node's line,
		# one level deeper. Never a kept line but one the settle wrote as a
		# comment, since a run stops at one.
		self.head = []
		# Kept lines that sat among this node's stacked list elements, each
		# with the number of elements before it. They keep the list stacked on
		# output, so a line fixed by hand is still inside the list.
		self.among = []
		# The comment trailing a stacked list item, with the item's index.
		# Like the lines among the items, they keep the list stacked on output.
		self.notes = []


class _Node:
	__slots__ = (
		"name", "value", "children", "parent", "line", "star_list",
		"trivia", "blank_before", "src_set", "src", "name_src",
	)

	def __init__(self, name: str, value, parent, line: int, name_src: str = "") -> None:
		# ASCII-folded to lower; non-ASCII never folds. Interned: siblings and
		# repeated sections share one string object instead of one per node.
		self.name = sys.intern(name)
		# The name as the author wrote it (case unfolded, quotes and escapes
		# resolved) - what authored_name() hands back. Merged instances keep the
		# first binding's spelling, like line() and comments. The same object as
		# `name` when the spellings match (the overwhelmingly common case), so
		# the duplicate per-node string never allocates.
		self.name_src = self.name if name_src == name else sys.intern(name_src)
		self.value = value
		self.children: list[int] = []
		self.parent = parent
		self.line = line
		self.star_list = False    # value built from stacked "- " lines, and written that way
		# Comment trivia sidecar (_Trivia): None until the first write, so the
		# common comment-free node never allocates the four containers.
		self.trivia = None
		# Blank-line grouping is the other half of hand-authored layout: set
		# when a blank line preceded this node's binding line (runs collapse).
		self.blank_before = False
		# This node has decided its `src` - set by the first source line whose
		# value the node holds, whether or not a string was worth keeping.
		self.src_set = False
		# Verbatim value text from the source line (after the colon, comment
		# stripped, trimmed) - what a read's `raw` hands back. None when the
		# value was synthesized (writer, stacked list, fence) OR when the
		# spelling is exactly the display form; raw falls back to the display
		# form either way.
		self.src = None

	# Trivia reads hand back the empty shape when no sidecar exists; _triv()
	# allocates one on first write.
	def leading(self):
		t = self.trivia
		return t.leading if t is not None else ()

	def trailing(self):
		t = self.trivia
		return t.trailing if t is not None else ""

	def after(self):
		t = self.trivia
		return t.after if t is not None else ()

	def inside(self):
		t = self.trivia
		return t.inside if t is not None else ()

	def head(self):
		t = self.trivia
		return t.head if t is not None else ()

	def among(self):
		t = self.trivia
		return t.among if t is not None else ()

	def notes(self):
		t = self.trivia
		return t.notes if t is not None else ()

	def _triv(self):
		t = self.trivia
		if t is None:
			t = self.trivia = _Trivia()
		return t


_ROOT = 0
# Stack entry for a binding line that was skipped: it still owns its indent
# level, so the lines written under it are skipped with it instead of
# re-parenting one level up. sys.maxsize so an arena index through it fails
# loudly rather than reading a real node.
_DEAD = sys.maxsize
# Stack entry for a line whose indent matched no open level (E012): never a
# level a sibling can bind at, but deeper lines are still under it. It sits
# on top of the levels open before it without closing any of them.
_UNOPENED = sys.maxsize - 1
# Stack entry for a field line refused for its value alone (E017, E019,
# E023, E025) or for a bare name that still reads (E014): it binds nothing,
# but its path is fine, so the first line that binds under it opens the path
# as `name:` would and binds there.
_LAZY = sys.maxsize - 2
# Ends a name-index chain (see _NameIndex).
_NIL = sys.maxsize


def _fold_node_into(arena, survivor, loser):
	"""Merge a later instance into an earlier one under the in-file merge rule:
	children and trivia move over, first trailing wins (a second demotes to a
	leading line), first spelling stays. The caller drops the loser from the
	parent's child list; it keeps its arena slot, unreferenced. It also calls
	_sort_item_lines before anything reads those lines in order: the parser once,
	after its last fold, since a list repeated 80,000 times was sorted each time (2026122215024809)."""
	# Lists are references: after each move, point the loser at a fresh empty
	# list so the two nodes never share one.
	kids = arena[loser].children
	arena[loser].children = []
	for k in kids:
		arena[k].parent = survivor
	# The lines that opened the loser's block sit right above its first
	# child, which now follows the survivor's last one.
	sk = arena[survivor].children
	lt = arena[loser].trivia
	if sk and lt is not None and lt.head:
		# Set off, or they'd read as that last child's own.
		lt.head[0].blank_before = True
		arena[sk[-1]]._triv().after.extend(lt.head)
		lt.head = []
	arena[survivor].children.extend(kids)
	if lt is not None:
		arena[loser].trivia = None
		st = arena[survivor]._triv()
		st.leading.extend(lt.leading)
		_open_again(lt.head)
		st.head.extend(lt.head)
		if lt.trailing:
			if not st.trailing:
				st.trailing = lt.trailing
			else:
				st.leading.append(_Lead(lt.trailing, False))
		st.after.extend(lt.after)
		_open_again(lt.inside)
		st.inside.extend(lt.inside)
		st.among.extend(lt.among)
		st.notes.extend(lt.notes)


def _open_again(lines):
	"""A blank above the comments that open a block again, whether a field follows them or not. It keeps them apart from what the block has already, and a field that a set adds there then reads the same as in a load of the kept lines (2026122423040256). Beside a kept line they stay as built."""
	if lines and not any(x.is_kept_line() for x in lines):
		lines[0].blank_before = True


def _own_blank(nd):
	"""A fold's comments go right above the node's line, so the node's blank goes above them, or it would set them off as the field above's (2026122412513590). Kept lines stay as built."""
	if nd.blank_before and nd.leading() and not any(x.is_kept_line() for x in nd.leading()):
		nd.trivia.leading[0].blank_before = True
		nd.blank_before = False


def _own_run(nd):
	"""Comments between a header and its raw block go above the header, so neither the header's blank nor one among them may set any of them off (2026122420095423). Kept lines stay as built."""
	if nd.value.kind != "raw" or any(x.is_kept_line() for x in nd.leading()):
		return
	at = next((k for k, x in enumerate(nd.leading()) if x.line == 0 or x.line > nd.line), None)
	if at is None:
		return
	for x in nd.trivia.leading[max(at, 1):]:
		x.blank_before = False
	_own_blank(nd)


def _sort_item_lines(nd):
	"""The lines among a list's items and the comments on them, back in item order after another list's went on the end."""
	if nd.trivia is not None:
		nd.trivia.among.sort(key=lambda a: a[0])
		nd.trivia.notes.sort(key=lambda a: a[0])


def _settle_block(arena, n, start):
	"""File a block's comments where a reload does, in place. A block's inside
	comments are written after its last child's block, at that child's level,
	so a reload files them as the last child's own. A child's comments at its
	own level sit right above the next sibling, so a reload files them as that
	sibling's leading ones, from the first one at that level on. The load runs
	this once the tree is final; a merge, a new child and the writer's fold run
	it where they change a child list, or the next step comes out differently
	depending on whether the file was saved in between. The text does not move.
	start is the first child whose leading list may gain, so a new last child
	costs one pair; it cannot put a fence after an empty binding either, so only
	a full pass looks for one. True when a list joined an empty binding, which
	moves fields under another parent, so a caller holding the name index has
	to drop it."""
	joined = start <= 1 and _settle_fence_trailing(arena, n)
	_settle_pairs(arena, n, start)
	# A line the pass above moved off an empty binding no longer holds its
	# join off, and a reload joins it (2026100520243961).
	if start <= 1 and _settle_fence_trailing(arena, n):
		joined = True
		_settle_pairs(arena, n, 1)
	# After the join, which can take the last child.
	_settle_head(arena, n)
	_settle_inside(arena, n, start)
	_settle_tail(arena, n)
	return joined


def _settle_tail(arena, n):
	"""A block's lines after its last field, up to the last kept line, are
	restepped from the cut _set_off gives, as _settle_first_blank does for the
	footer: that is the cut and the restep a new child's settle makes
	(2026111702420992)."""
	if n == _ROOT:
		return
	kids = arena[n].children
	at = kids[-1] if kids else n
	t = arena[at].trivia
	if t is None:
		return
	if at == n:
		_restep_set_off(t.inside)
		return
	start = next((k for k, c in enumerate(t.after) if c.depth == 0), None)
	if start is not None:
		tail = t.after[start:]
		_restep_set_off(tail)
		t.after[start:] = tail


def _settle_head(arena, n):
	"""A block with no child left has no first child for its opening lines to
	sit above, and a reload files them as the lines inside it. The root's go to
	the footer, in _settle_first_blank."""
	if n == _ROOT or arena[n].children:
		return
	t = arena[n].trivia
	if t is not None and t.head:
		t.inside[:0] = t.head
		t.head = []


def _set_off(n, blank, at):
	"""How many of a run of lines above a field line are set off from it: the
	comments before the first kept line, up to the last one a blank sets off
	from the line below it. Those are the node above's, or the parent's
	(design.md, Lines an edit takes from their node). at gives each line's
	(is a comment, has a blank above), and blank is the field line's blank."""
	cut = 0
	for i in range(n):
		comment, above = at(i)
		if above and i > 0:
			cut = i
		if not comment:
			return cut
	if blank and n > 0:
		cut = n
	return cut


def _settle_inside(arena, n, start):
	"""A block's inside comments go to its last child's own, where a reload
	files them. A no-op with no children."""
	kids = arena[n].children
	if not kids:
		return
	t = arena[n].trivia
	if t is not None and t.inside:
		# Comments alone in an instance of the block are the block's own, and a blank keeps them off that child (2026122423040256). Beside a kept line they stay as built, and start is 0 for a setter's first field under one.
		if start and all(ln.text.startswith("#") for ln in t.inside):
			t.inside[0].blank_before = True
		arena[kids[-1]]._triv().after.extend(t.inside)
		t.inside = []


def _settle_pairs(arena, n, start):
	"""The lines between 2 children are filed as a reload files them, from
	child start on: a child's comments at its own level go above the next
	sibling, but for a run set off from it by a blank, which stays the
	child's. The first child does the same with the lines that open the
	block."""
	kids = arena[n].children
	owner = n if start <= 1 else kids[start - 1]
	for i in range(0 if start <= 1 else start, len(kids)):
		_refile_pair(arena, owner, kids[i])
		owner = kids[i]


def _refile_pair(arena, owner, nxt):
	"""_settle_pairs() for the lines above child nxt alone. owner is what comes
	before it, the previous child or else the parent: the run is the lines that
	open the parent's block, or the previous child's trailing lines from the
	first at its own level, then the child's leading lines. Only lines that
	change sides move."""
	opens = arena[nxt].parent == owner
	t = arena[owner].trivia
	at = 0
	up = []
	if t is not None:
		if opens:
			up = t.head
		else:
			at = next((k for k, c in enumerate(t.after) if c.depth == 0), len(t.after))
			up = t.after[at:]
	plen = len(up)
	ld = arena[nxt].leading()
	if plen + len(ld) == 0:
		return
	# A kept line the settle wrote as a comment is set off as the comment a
	# reload reads it as.
	run = [*up, *ld]
	cut = _set_off(len(run), arena[nxt].blank_before, lambda k: (run[k].text.startswith("#"), run[k].blank_before))
	if cut == plen:
		return
	ot = arena[owner]._triv()
	lst = ot.head if opens else ot.after
	nt = arena[nxt]._triv()
	if cut < plen:
		nt.leading = lst[at + cut:] + nt.leading
		del lst[at + cut:]
		return
	lst.extend(nt.leading[:cut - plen])
	nt.leading = nt.leading[cut - plen:]
	_restep(nt.leading)


def _set_off_tail(arena, kids, pos, below):
	"""True when child `pos` of `kids` has lines under its block at its own level that a blank sets off from what follows, so they are its own."""
	nd = arena[kids[pos]]
	if not _own_tail(nd):
		return False
	return _blank_under(arena, kids, pos, below) or (pos + 1 >= len(kids) and any(ln.blank_before for ln in nd.after()))


def _blank_under(arena, kids, pos, below):
	"""True when child `pos` of `kids` has a blank under it. `below` is the answer for the block they're in, which the last one takes."""
	if pos + 1 >= len(kids):
		return below
	nd = arena[kids[pos + 1]]
	lead = nd.leading()
	return lead[0].blank_before if lead else nd.blank_before


def _blank_inside(arena, n):
	"""True when a blank is right under a node's header, or under its first field's, and so on down."""
	nd = arena[n]
	while nd.children and not nd.leading() and not (nd.trivia is not None and nd.trivia.head):
		nd = arena[nd.children[0]]
		lead = nd.leading()
		if lead[0].blank_before if lead else nd.blank_before:
			return True
	return False


def _blank_footer(orphans):
	"""_blank_under() for the last top-level field. A stamp doesn't count, since a save adds it."""
	return bool(orphans) and orphans[0].blank_before and not orphans[0].text.startswith(STAMP_HEAD)


def _set_off_tails(arena, parent, tails):
	"""A blank under each child in `tails`, whose own lines another field now follows, so they stay its own."""
	kids = arena[parent].children
	for i in range(len(kids) - 1):
		if kids[i] in tails:
			_blank_over(arena[kids[i + 1]])


def _own_tail(nd):
	"""True when a node has lines under its block at its own level."""
	return any(ln.depth == 0 for ln in nd.after())


def _blank_over(nd):
	"""A blank above the node's comments, else above its line."""
	if nd.trivia is not None and nd.trivia.leading:
		nd.trivia.leading[0].blank_before = True
	else:
		nd.blank_before = True


def _settle_fence_trailing(arena, n):
	"""A raw block after an empty binding of its name is written with the fence
	on the binding's line, where no comment can follow it, so the emitter writes
	its trailing comment on a line of its own above, after the node's blank. A
	reload files that line as a leading comment, so file it there now. True when
	a list joined an empty binding."""
	kids = arena[n].children
	if not any((arena[c].value.kind == "raw" and arena[c].trivia is not None and arena[c].trivia.trailing)
			or _stacks(arena[c]) for c in kids):
		return False
	empties: dict[str, int] = {}
	lists: dict[str, list[int]] = {}
	folded = set()
	for c in kids:
		_unstack_joined(arena, lists.get(arena[c].name, ()), c)
		nd = arena[c]
		if _stacks(nd):
			lists.setdefault(nd.name, []).append(c)
		t = nd.trivia
		e = empties.get(nd.name)
		if nd.value.kind == "raw" and t is not None and t.trailing and e is not None:
			_trailing_to_leading(nd)
		elif _stacks(nd) and e is not None:
			if _fold_list_into_empty(arena, e, c):
				folded.add(c)
		elif nd.value.is_empty():
			if e is None:
				empties[nd.name] = c
	if not folded:
		return False
	arena[n].children = [c for c in kids if c not in folded]
	return True


def _unstack_joined(arena, earlier, c):
	"""A field written from its kept array line (E028) after a stacked list of that value: a reload joins the line to the list and puts the fields under it among the items, so the list goes in brackets, which the line joins and opens a field of its own beside (2026112818381427). `earlier` holds the stacked lists of its name before `c`."""
	if not earlier:
		return
	v = _kept_head_value(arena[c])
	if v is None:
		return
	key = _merge_key(arena[c].name, v)
	for k in earlier:
		if _stacks(arena[k]) and _merge_key(arena[k].name, arena[k].value) == key:
			_unstack(arena[k])


def _kept_head_value(nd):
	"""The array a field's kept line written in place of its own line binds on a reload, before the lines under it open the field."""
	if not _heads_block(nd):
		return None
	text = nd.leading()[-1].text
	tok = Tokens()
	tokenize(text, ":", False, Rules.Current, tok)
	if tok.array is None:
		return None
	return _cell_of_tokens(tok, tok.src)


def _fold_list_into_empty(arena, empty, lst):
	"""A list after an empty binding of its name, which a stacked header would
	join on a reload. In brackets when it can be. A list with fields under it
	cannot, so it joins that binding here, as a reload joins it, when that
	binding has no field the items would land after. True when it joined, and
	the caller drops it from its parent's children."""
	_unstack(arena[lst])
	e = arena[empty]
	if not _stacks(arena[lst]) or not e.value.is_empty() or e.children or e.after():
		return False
	e.value = arena[lst].value
	arena[lst].value = _empty()
	e.star_list = True
	_fold_node_into(arena, empty, lst)
	# The binding's lines inside its block now follow the list's fields,
	# where a reload files them. No merge or remove settles this block
	# after the join.
	_settle_inside(arena, empty, 1)
	return True


def _stacks(nd):
	"""Written stacked: a list the file wrote one `- ` item per line, kept that
	way like an author's quotes, or one holding a kept line among its items or
	a comment on one."""
	if nd.value.kind != "array" or not nd.value.els:
		return False
	return nd.star_list or bool(nd.among()) or bool(nd.notes())


def _unstack(nd):
	"""A list after an empty binding of its name cannot be written stacked: its
	bare header would merge into that binding on a reload. It goes in brackets,
	and the lines among its elements and the comments on them go above it, in
	order, where a reload files what sits there. True when it moved any line."""
	nd.star_list = False
	# An item the brackets will quote counts as quoted now, as a setter's
	# does, so a read gives the same answer before the save as after it.
	if nd.value.kind == "array":
		for el in nd.value.els:
			if not el.quoted:
				el.mark = _writer_mark(el.text)
	t = nd.trivia
	if t is None:
		return False
	notes = t.notes
	k = 0
	orphans = []
	for before, lead in t.among:
		while k < len(notes) and notes[k][0] < before:
			orphans.append(_Lead(notes[k][1], False))
			k += 1
		orphans.append(lead)
	for _, text in notes[k:]:
		orphans.append(_Lead(text, False))
	t.among = []
	t.notes = []
	_adopt_heir(nd, orphans)
	return bool(orphans)


# Who gets the lines of something an edit took away, with a node, for
# _adopt() (design.md, Lines an edit takes from their node): what takes its
# place, such as a list for its items; else the next sibling; else the
# parent's trailing lines, or the footer at the top, with the parent. The
# next sibling comes with what's before it now, for _refile_pair(), or _DEAD
# while its parent's list is rebuilt, which files the lines itself.
_HEIR_TAKES, _HEIR_NEXT, _HEIR_LAST = 0, 1, 2

# The lead lists something can be taken out of. The footer's node is the
# root.
_SPOT_LEADING, _SPOT_AFTER, _SPOT_HEAD, _SPOT_INSIDE, _SPOT_FOOTER = 0, 1, 2, 3, 4


class _Places:
	"""Where nodes sit in their parents' lists, for a loop that asks about many: a walk of the list for each made a load or a remove quadratic (2026122219521686). Walks until that costs as much as the table, so one question stays cheap."""
	__slots__ = ("at", "seen", "walked")

	def __init__(self) -> None:
		self.at: dict[int, int] = {}
		self.seen: set[int] = set()
		self.walked = 0

	def slot(self, arena: list[_Node], node: int) -> int:
		"""The node's slot, or -1 when it's not in its parent's list."""
		p = arena[node].parent
		if not 0 <= p < len(arena):
			return -1
		kids = arena[p].children
		if not self.seen:
			self.walked += len(kids)
			if self.walked < len(arena):
				return kids.index(node) if node in kids else -1
		self.index(arena, p)
		k = self.at.get(node, -1)
		return k if 0 <= k < len(kids) and kids[k] == node else -1

	def index(self, arena: list[_Node], p: int) -> None:
		if p not in self.seen:
			self.seen.add(p)
			self.at.update((c, k) for k, c in enumerate(arena[p].children))

	def next_kept(self, arena: list[_Node], p: int, k: int) -> int:
		"""The first slot of p's list from k on that try_remove() hasn't
		emptied. A slot it did has the next one to look at in `at`."""
		kids = arena[p].children
		while k < len(kids) and arena[kids[k]].parent == _DEAD:
			k = max(self.at.get(kids[k], 0), k + 1)
		return k


# The ends of the lead lists try_remove() is putting lines above, by node and spot, last part first. Only a list's first lines can still change, so the rest waits here rather than move again for each block that goes (2026122220441168).
_Held = dict[tuple[int, int], list[list[_Lead]]]


def _still_from(leads: list[_Lead], block: bool) -> int:
	"""Where the lines start that nothing put above the list can change: past
	the first that isn't a comment, which ends what _set_off() reads, and where
	_restep() gives them the levels they have whatever comes before. `block` is
	for the lines at the end of a block, which _adopt() also reads for misplaced
	ones: those start past a field line and have none. It's the length when
	there's no such place."""
	first = next((k for k, c in enumerate(leads) if not c.text.startswith("#")), len(leads))
	at, room = first + 1, 0
	for k in range(first, len(leads)):
		if _is_field(leads[k].text):
			at, room = k + 1, leads[k].depth + 1
			break
		if block:
			return len(leads)
		if leads[k].text.startswith("#"):
			at = k
			break
	for k in range(at, len(leads)):
		c = leads[k]
		if c.text.startswith("#"):
			if c.depth > room:
				return len(leads)
			room = c.depth + 1
		elif _is_field(c.text):
			room = c.depth + 1
		elif block:
			return len(leads)
	return min(at, len(leads))


def _adopt_heir(nd, lines):
	"""_adopt() for what takes the place of what went, which a list's settle
	needs outside a document: right above its line, after its own comments,
	with its blank above them. A blank above a comment among them goes,
	since it would set the heir's own comments off from its line
	(2026112017363707). One above a kept line stays, as kept lines do."""
	if not lines:
		return
	for ln in lines:
		if not ln.is_kept_line():
			ln.blank_before = False
	lines[0].blank_before = nd.blank_before
	nd.blank_before = False
	nd._triv().leading.extend(lines)


def _bracket(nd):
	"""A merge writes a list in brackets."""
	if nd.star_list or nd.trivia is not None:
		_unstack(nd)


def _trailing_to_leading(nd):
	"""The trailing comment becomes the last leading line, taking the node's
	blank with it, which is the order the emitter writes them in."""
	t = nd.trivia
	t.leading.append(_Lead(t.trailing, nd.blank_before))
	t.trailing = ""
	nd.blank_before = False


def _restep_set_off(leads):
	"""A field written after the footer's last kept line takes the lines up to
	it, and the run a blank sets off from it starts again at that field's
	level, as _refile_pair files it. A reload of the footer files it so too
	(2026111111560900)."""
	k = len(leads) - 1
	while k >= 0 and leads[k].text.startswith("#"):
		k -= 1
	if k < 0:
		return
	cut = _set_off(k + 1, False, lambda i: (leads[i].text.startswith("#"), leads[i].blank_before))
	if cut > 0:
		tail = leads[cut:]
		_restep(tail)
		leads[cut:] = tail


def _settle_first_blank(arena, orphans):
	"""The emitter drops a blank before the first thing it prints, so a document
	that kept one there would not survive its own canonical form, and a merge or
	a new first line - where it is no longer first - would place a blank nobody
	wrote. Clear it wherever output starts. The lines at the ends are filed as
	a reload files them first: the last top-level field's trailing lines at its
	own level, and the top of the file with no field under it, are the
	footer."""
	kids = arena[_ROOT].children
	last = kids[-1] if kids else _ROOT
	t = arena[last].trivia
	if t is not None:
		if last == _ROOT:
			lst, at = t.head, 0
		else:
			lst = t.after
			at = next((k for k, c in enumerate(lst) if c.depth == 0), len(lst))
		if at < len(lst):
			orphans[:0] = lst[at:]
			del lst[at:]
	_restep_set_off(orphans)
	rt = arena[_ROOT].trivia
	if rt is not None and rt.head:
		rt.head[0].blank_before = False
	elif kids:
		n = arena[kids[0]]
		if n.trivia is not None and n.trivia.leading:
			n.trivia.leading[0].blank_before = False
		else:
			n.blank_before = False
	elif orphans:
		orphans[0].blank_before = False


# Maximum nesting depth (levels below the document root), enforced at load and
# by the Writer. Deeper lines are skipped with an E016 error. The cap is what
# keeps the recursive tree walks (emit, merge, clone) safely inside every
# binding's stack, so a hostile or machine-generated document can make a load
# fail but never crash the consumer.
MAX_DEPTH = 512

# How much of a file's own name the temporary file beside it borrows, in bytes.
_TMP_NAME_BYTES = 64


# ---------------------------------------------------------------------------
# Tokenizer - the one place the lexical rules live
# ---------------------------------------------------------------------------
#
# Every reading of a line's parts goes through tokenize: the parser's line
# dispatch, the path scanner behind every lookup and setter, the comment and
# comma splits, the element cap, the unterminated-quote check, set_literal
# and the CLI's --set split. Seven scanners used to have their own copy of
# these rules, and every scanner defect since July was two of them
# disagreeing. The rules, one sentence each:
#
# - A piece (a name, a selector body, a value element) is quoted only when
#   its first character is a quote and the next matching quote is the last
#   thing before the piece ends. A backtick quotes a value element the same
#   way, as a raw value. A backslash is plain text everywhere. A piece that
#   began with a quote it never closed is kept literally, and the parser
#   refuses its line (E017).
# - `◉NAME◉` escapes are read in bare and quoted value text, quoted names
#   and selector bodies, never in a backtick value, a bare name, a comment
#   or a raw block (_resolve_marks).
# - `#` outside quotes and backticks opens a comment, wherever it sits.
# - A space, a tab and a carriage return are blanks: trimmed at a piece's
#   edge. A bare value or list item may hold spaces; any other whitespace in
#   it, and any at all in an array element or selector body, the parser
#   refuses (E025), along with a quote, a bracket, and a colon with a blank
#   or the end after it.
# - A bare name is an ASCII letter, then ASCII letters, digits, `-` and `_`.
#   A file line's name that breaks only that rule still reads, up to the
#   separator, a dot, a bracket or a comment, and is marked `misspelled`
#   (E014). A `(` right after a name opens a selector, whose bare body runs
#   to the first `)`. A `[` there is the old selector spelling: read the
#   same way, to its `]`, and noted, so the parser refuses it (E029).
# - A value is split on unquoted commas with a blank, a comment or the end
#   after them, each piece trimmed; any other comma is text (`rw,noatime`).
#   More than one piece outside brackets is a bare comma, which the parser
#   refuses (E026). Inside brackets every comma splits.
# - A value that starts with `[` is a bracket array: its pieces run to the
#   `]` that closes it, and nothing but a comment may follow. A bare `[` or
#   `]` inside, an empty piece, or no `]` on the line is malformed, which the
#   parser refuses (E019). `[]` is the empty array.
#
# Under Rules.V2 the tokenizer reads the 2.x spellings instead, for migrate:
# every comma splits, a backslash shields the next character in bare and
# single-quoted value text, a bare selector body still runs to its first `]`,
# a separator followed by `[` is the selector sugar, and an open quote
# swallows the rest of the line.
# A quote left open in a line's name half, as in `a[b'c]`, keeps a `#`
# after it as text up to that quote's close. Under the private _Lex.Pin it reads the
# spellings of the pins from 3.0-1f8 to 3.0-a37, for their conversion step:
# every comma splits, a backslash escapes in double quotes only, a selector is
# in brackets, and a `[` after the separator is plain text.
#
# The scan runs over the UTF-8 bytes of the text, so every offset it records
# is a byte offset - the offsets the other bindings record, and what the
# CLI's `tokens` output compares across them. tokenize keeps those bytes on
# the Tokens as `src`, and the helpers that read a piece back take them; a
# caller slices `src` and decodes, never the str it passed in.

# White_Space set, matching Rust char::is_whitespace exactly (so trims agree on
# exotic input - e.g. U+001C-1F are NOT whitespace here, unlike Python's default).
#
# The characters are written out rather than escaped, which is why the noqa is
# here: a linter reads them as typos for a plain space. Do not "fix" them, and do
# not add or drop one without changing the C, Go and Rust sets in the same pass -
# the four have to agree or the bindings stop trimming alike.
_WS = (
	"\t\n\x0b\x0c\r\x20\x85\xa0 "  # noqa: RUF001
	"           "  # noqa: RUF001
	"    　"  # noqa: RUF001
)
_WS_SET = set(_WS)

_ASCII_UPPER_MAP = {ord(c): ord(c) + 32 for c in "ABCDEFGHIJKLMNOPQRSTUVWXYZ"}


def _ascii_lower(s):
	# Folds A-Z only; non-ASCII passes through untouched (matches to_ascii_lowercase).
	return s.translate(_ASCII_UPPER_MAP)


def _trim(s):
	return s.strip(_WS)


# The grammar's wsp: a space, a tab or a carriage return. The parser trims with
# this and nothing wider - a no-break space or a line separator after a value is
# content, and a Unicode trim used to delete it with no diagnostic.
_WSP = " \t\r"


def _trim_wsp(s):
	return s.strip(_WSP)


def _trim_wsp_end(s):
	return s.rstrip(_WSP)


def _trim_end(s):
	return s.rstrip(_WS)


def _split_ws(s):
	# Like Rust split_whitespace: split on White_Space runs, no empty tokens.
	out = []
	cur: list = []
	for c in s:
		if c in _WS_SET:
			if cur:
				out.append("".join(cur))
				cur = []
		else:
			cur.append(c)
	if cur:
		out.append("".join(cur))
	return out


def _is_ascii_digit(c):
	return "0" <= c <= "9"


def _all_ascii_digits(s):
	# Every char is 0-9; the empty string passes, as an all() over it would.
	# isdigit alone admits every Unicode Nd digit, so the ASCII test rides on it.
	return not s or (s.isascii() and s.isdigit())


_ASCII_DIGITS = frozenset("0123456789")


def _fold_name(s):
	return _ascii_lower(s)


# A closed 64-character set, so membership is one C-level lookup rather than
# two method calls and two comparisons per character. The scanner and the name
# emitter both run this over every character they touch.
_BARE_NAME_CHARS = frozenset(
	"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_"
)


class Quote(Enum):
	"""How a piece was quoted. Open is a piece that began with a quote and
	never closed with the matching quote as its last character: the whole
	piece is kept literally, quotes and all. Backtick is a raw value, read as
	written: value elements only. None_ has PEP 8's trailing underscore, since
	None is a keyword."""
	None_ = 0
	Single = 1
	Double = 2
	Backtick = 3
	Open = 4


class Piece:
	"""One piece of the text: byte offsets of its content. For a quoted piece
	the quotes sit just outside the span; for an open or bare piece the span
	is the trimmed text itself."""
	__slots__ = ("start", "end", "quote")
	start: int
	end: int
	quote: Quote

	def __init__(self, start: int, end: int, quote: Quote):
		self.start = start
		self.end = end
		self.quote = quote

	def __eq__(self, other: object) -> bool:
		return isinstance(other, Piece) and (self.start, self.end, self.quote) == (other.start, other.end, other.quote)

	def __repr__(self) -> str:
		return f"Piece({self.start}, {self.end}, {self.quote.name})"


class SegTok:
	"""One path segment: its name, an optional `[selector]` body, and whether
	the name was the bare `*` wildcard (lookups only)."""
	__slots__ = ("name", "selector", "star")
	name: Piece
	selector: Piece | None
	star: bool

	def __init__(self, name: Piece, selector: Piece | None, star: bool):
		self.name = name
		self.selector = selector
		self.star = star


class Rules(Enum):
	"""Which spelling the tokenizer reads: the current rules, listed at the top
	of this section, or the 2.x rules, for migrate only."""
	Current = 0
	V2 = 1


class _Lex(Enum):
	"""Rules, and the rules the pins from 3.0-1f8 to 3.0-a37 read by, which
	only their conversion step asks for, so they aren't public. Pin: every
	comma splits, a backslash escapes in double quotes and nowhere else, a
	selector is in brackets, and a `[` after the separator is bracket text,
	which they refused."""
	Current = 0
	V2 = 1
	Pin = 2


_LEX_OF = {Rules.Current: _Lex.Current, Rules.V2: _Lex.V2}


class Tokens:
	"""The spans of one line, or of one lookup path. Nothing is copied: every
	field is a byte offset into `src`, the UTF-8 bytes of the text that was
	tokenized."""
	__slots__ = (
		"segments", "sep", "value", "elements", "array", "array_fault", "comment", "fault", "misspelled",
		"bracket_selector", "cap", "capped", "glued", "src",
	)
	segments: list[SegTok]
	# Offset of the separator (`:` on a line, `=` in --set); None when the
	# path ran to the end of the text or into a comment.
	sep: int | None
	# The value: everything after the separator up to the comment, trimmed.
	value: tuple[int, int]
	# The value's comma-separated pieces, empty ones included, each trimmed.
	# For a bracket array, the pieces between the brackets.
	elements: list[Piece]
	# Offset of the `[` that opens a bracket array, when the value is one.
	array: int | None
	# Where a bracket array stops being well formed, and why (E019).
	array_fault: tuple[int, str] | None
	# Offset of the `#` that opens a trailing comment.
	comment: int | None
	# Where the path stopped making sense, and why. A faulted line is
	# malformed as a whole (E014).
	fault: tuple[int, str] | None
	# Offset of the first bare name that breaks the spelling rule but still
	# reads, such as `404` or `user name` (E014, with the level held open).
	misspelled: int | None
	# Offset of the first selector written in brackets, `x[a]`, the old
	# spelling (E029). Its body is read as a selector all the same.
	bracket_selector: int | None
	# The caller's element cap (0 = none): the scan stops as soon as the
	# value holds more elements than this, so a capped parse never builds the
	# array it is going to refuse. Kept across tokenize calls.
	cap: int
	# True when the cap stopped the scan; `elements` is then incomplete.
	capped: bool
	# Offset of a `#` that opened a comment against a bare piece's text
	# (H008): `http://h/#frag`, or `#fff` where the piece is empty.
	glued: int | None
	src: bytes

	def __init__(self, cap: int = 0):
		self.segments = []
		self.sep = None
		self.value = (0, 0)
		self.elements = []
		self.array = None
		self.array_fault = None
		self.comment = None
		self.fault = None
		self.misspelled = None
		self.bracket_selector = None
		self.cap = cap
		self.capped = False
		self.glued = None
		self.src = b""

	def _clear(self):
		self.segments = []
		self.sep = None
		self.value = (0, 0)
		self.elements = []
		self.array = None
		self.array_fault = None
		self.comment = None
		self.fault = None
		self.misspelled = None
		self.bracket_selector = None
		self.capped = False
		self.glued = None

	def element_count(self) -> int:
		"""How many elements the value holds: a quoted piece counts even when
		empty (`""` is a real element), an empty bare slot does not."""
		return sum(1 for p in self.elements if p.quote is not Quote.None_ or p.end > p.start)


# The structure bytes the scan compares against. All ASCII, which UTF-8
# guarantees cannot appear inside a multibyte sequence.
_B_TAB = 0x09
_B_CR = 0x0D
_B_SPACE = 0x20
_B_DQUOTE = 0x22
_B_HASH = 0x23
_B_SQUOTE = 0x27
_B_LPAREN = 0x28
_B_RPAREN = 0x29
_B_STAR = 0x2A
_B_COMMA = 0x2C
_B_DOT = 0x2E
_B_LBRACKET = 0x5B
_B_BACKSLASH = 0x5C
_B_RBRACKET = 0x5D
_B_BACKTICK = 0x60
_B_COMMA_BYTES = b","
_WSP_BYTES = b" \t\r"
_BOM_BYTES = "\ufeff".encode()
_BARE_NAME_RUN = re.compile(rb"[A-Za-z0-9_-]*")
# A byte the value fast path cannot take: a quote, a backtick, or a `#`.
_VALUE_SLOW = re.compile(rb"[\"'`#]")
# The bytes a file line's misspelled bare name stops at, besides the
# separator (_name_stop).
_NAME_STOPS = frozenset(b".()[]#,\"'`\n")


def _is_wsp_byte(b):
	"""A blank: space, tab, or a carriage return, which is trimmed wherever a
	blank is and content in the middle of a piece."""
	return b in (_B_SPACE, _B_TAB, _B_CR)


def _skip_wsp(s, pos):
	n = len(s)
	while pos < n and (s[pos] == _B_SPACE or s[pos] == _B_TAB or s[pos] == _B_CR):
		pos += 1
	return pos


def _blank_len(s, i, rules):
	"""Byte length of the blank at s[i], or 0. 2.x trimmed every Unicode
	White_Space character at a piece's edges, a no-break space and a vertical
	tab included, so its rules count those as blanks too."""
	b = s[i]
	if b in (_B_SPACE, _B_TAB, _B_CR):
		return 1
	if rules is not _Lex.V2 or b < 0x0B or 0x0C < b < 0x80:
		return 0
	n = _utf8_len(b) if b >= 0x80 else 1
	try:
		c = s[i : i + n].decode("utf-8")
	except UnicodeDecodeError:
		return 0
	return n if len(c) == 1 and _white_space(c) else 0


def _skip_blank(s, pos, rules):
	n = len(s)
	while pos < n:
		k = _blank_len(s, pos, rules)
		if not k:
			break
		pos += k
	return pos


def _utf8_len(b):
	"""Byte length of the UTF-8 character that starts with b. The scan only
	ever compares against ASCII structure bytes, which UTF-8 guarantees cannot
	appear inside a multibyte sequence, so it advances by whole characters and
	every offset it records is a character boundary."""
	if b <= 0x7F:
		return 1
	if 0xC0 <= b <= 0xDF:
		return 2
	if 0xE0 <= b <= 0xEF:
		return 3
	return 4


def _name_stop(b, sep):
	"""Where a file line's bare name that breaks the spelling rule stops."""
	return b == sep or b in _NAME_STOPS


def _quote_close(s, pos, rules):
	"""Offset of the quote that closes the one at pos, or None. 2.x read a
	backslash as an escape inside quotes; now it is text."""
	q = s[pos]
	escapes = rules is _Lex.V2 or (rules is _Lex.Pin and q == _B_DQUOTE)
	i = pos + 1
	n = len(s)
	while i < n:
		if escapes and s[i] == _B_BACKSLASH and i + 1 < n:
			i += 1 + _utf8_len(s[i + 1])
			continue
		if s[i] == q:
			return i
		i += 1 if s[i] < 0x80 else _utf8_len(s[i])
	return None


def _comment_at(s, i):
	"""True when the byte at i opens a comment. Being outside quotes is the
	caller's business."""
	return s[i] == _B_HASH


_GLUED_HINT = "a '#' against text opens a comment; quote the value if the '#' is part of it"


def _glued_comment(s, p, at):
	"""Whether the comment a bare piece ended at, the `#` at `at`, is against
	text: the piece's last character sits right before it, or the piece is
	empty and a character other than a blank or `#` follows (H008).
	`port: 80  # main` and `a: # note` are plain comments."""
	if p.quote is Quote.Single or p.quote is Quote.Double or p.quote is Quote.Backtick:
		return False
	if p.end > p.start:
		return p.end == at
	return at + 1 < len(s) and s[at + 1] not in (_B_SPACE, _B_TAB, _B_CR, _B_HASH)


def _loose_comma(s, at):
	"""A comma at `at` with a blank, a comment or the end after it. Only that
	one splits a value outside brackets; `rw,noatime` is one piece."""
	return at + 1 >= len(s) or s[at + 1] in (_B_SPACE, _B_TAB, _B_CR, _B_HASH)


def _scan_piece(s, pos, term, rules, comments, array=False):
	"""One piece from pos: a value element up to an unquoted comma or comment,
	or a selector body up to an unquoted `)` or `]` (term). Returns the
	trimmed piece and the offset of what ended it: the terminator, a comment's
	`#`, or the end of the text. comments is False only for a selector body in
	a lookup path, where a `#` opens nothing. In a bracket array (array) the
	`]` that closes it ends a value element too, and every comma does;
	elsewhere only a loose one does, 2.x aside."""
	n = len(s)
	# 2.x's wider trim is taken for a value piece only. The selector arm of
	# migrate cuts a body by its own offsets.
	edges = rules if term == _B_COMMA else _Lex.Current
	pos = _skip_blank(s, pos, edges)
	start = pos
	quote = Quote.None_
	every_comma = term != _B_COMMA or array or rules is not _Lex.Current
	v2 = edges is _Lex.V2
	# A backtick quotes a raw value element. 2.x had none, a selector body
	# takes none, and a run of three opens a raw block instead.
	tick = rules is _Lex.Current and term == _B_COMMA and not s.startswith(b"```", min(pos, n))
	if pos < n and (s[pos] == _B_DQUOTE or s[pos] == _B_SQUOTE or (tick and s[pos] == _B_BACKTICK)):
		close = _quote_close(s, pos, rules)
		if close is not None:
			# A value piece may also end at a comment or the line end; a
			# selector body ends at its bracket and nowhere else.
			i = _skip_blank(s, close + 1, edges)
			if i < n:
				c = s[i]
				ended = ((c == term and (every_comma or _loose_comma(s, i)))
					or (array and c == _B_RBRACKET)
					or (term == _B_COMMA and comments and _comment_at(s, i)))
			else:
				ended = term == _B_COMMA
			if ended:
				if s[pos] == _B_DQUOTE:
					q = Quote.Double
				elif s[pos] == _B_BACKTICK:
					q = Quote.Backtick
				else:
					q = Quote.Single
				return Piece(pos + 1, close, q), i
			# Text after the closing quote: the quote was a character after
			# all, and the scan restarts at it. 2.x went on from the close
			# with the quotes read as a pair.
			quote = Quote.Open
			if rules is _Lex.V2:
				pos = close + 1
		else:
			quote = Quote.Open
			if rules is _Lex.V2:
				# 2.x: an open quote swallowed the rest of the line.
				end = start
				i = start
				while i < n:
					k = _blank_len(s, i, edges)
					if k:
						i += k
					else:
						i += 1 if s[i] < 0x80 else _utf8_len(s[i])
						end = min(i, n)
				return Piece(start, end, quote), n
	# 2.x shielded a backslash in value text only. A bare selector body ran to its first `]`, the same as now, so shielding one here would hide the `]`. Now a backslash is text.
	shield = rules is _Lex.V2 and term == _B_COMMA
	content_end = start
	# The text came off str.encode, so it is valid UTF-8 and a whole-character
	# step never passes the end: pos stays at most n without a clamp per byte.
	# An ASCII byte, which is nearly every byte, steps by one without a call.
	while pos < n:
		b = s[pos]
		if shield and b == _B_BACKSLASH and pos + 1 < n:
			# It trimmed a piece before it read the escapes, so a blank after the backslash is an edge until more text follows.
			edge = pos + 1
			pos = edge + _utf8_len(s[edge])
			content_end = edge if _blank_len(s, edge, edges) else pos
			continue
		# 2.0 read a quote inside a piece as text, but a comma or a `#`
		# before its close did not end the piece. One that never closes is
		# text too, as `don't` is, and so is the rest of the line after it.
		if shield and b in (_B_DQUOTE, _B_SQUOTE):
			close = _quote_close(s, pos, rules)
			if close is not None:
				pos = close + 1
				content_end = pos
				continue
			while pos < n:
				k = _blank_len(s, pos, edges)
				if k:
					pos += k
				else:
					pos += 1 if s[pos] < 0x80 else _utf8_len(s[pos])
					content_end = min(pos, n)
			break
		if b == term:
			if every_comma or _loose_comma(s, pos):
				break
		elif (array and b == _B_RBRACKET) or (comments and b == _B_HASH):
			break
		blank = b in (_B_SPACE, _B_TAB, _B_CR) or (v2 and _blank_len(s, pos, edges))
		pos += 1 if b < 0x80 else _utf8_len(b)
		if not blank:
			content_end = pos
	# 2.x judged a value piece quoted by its shape after the scan: a quote at
	# both ends, the last one not escaped, however many closes sat between. A
	# selector body had to close right before its `]`, or the line was E014.
	if rules is _Lex.V2 and term == _B_COMMA and quote is Quote.Open and content_end - start >= 2 and s[content_end - 1] == s[start]:
		run = 0
		k = content_end - 2
		while k >= start and s[k] == _B_BACKSLASH:
			run += 1
			k -= 1
		if run % 2 == 0:
			q = Quote.Double if s[start] == _B_DQUOTE else Quote.Single
			return Piece(start + 1, content_end - 1, q), min(pos, n)
	return Piece(start, content_end, quote), min(pos, n)


def tokenize_value(text: str, from_: int, rules: Rules, out: Tokens) -> None:
	"""The value half: everything from the byte offset from_ on, split into
	pieces, with the comment found on the way. A negative offset reads as 0:
	the reference's offset is unsigned, so there is nothing else one can mean,
	and Python read it as an offset from the end (20260918b item 31)."""
	_lex_value(text, from_, _LEX_OF[rules], out)


def _lex_value(text: str, from_: int, rules: _Lex, out: Tokens) -> None:
	out._clear()
	if from_ < 0:
		from_ = 0
	# A Python string can hold a lone surrogate (os.listdir, sys.argv and
	# os.environ hand them out), and a strict encode raised from a parse that
	# promises never to. Passed through, it is one more non-ASCII character,
	# as it was before the tokenizer read bytes; every decode here matches.
	# The save is where text with no UTF-8 spelling fails.
	s = text.encode("utf-8", "surrogatepass")
	out.src = s
	_scan_value(s, from_, rules, True, out)


def _v2_quotes(s, pos, end, open_):
	"""2.0's comment strip from pos to end, with the quote open_ already open
	(None for none): a backslash shields the next character, and a quote opens
	until the same quote. Gives the quote still open at end, and the first `#`
	outside quotes, where the strip stopped."""
	while pos < end:
		b = s[pos]
		if b == _B_BACKSLASH:
			pos += 1 + (_utf8_len(s[pos + 1]) if pos + 1 < end else 0)
			continue
		if open_ is not None:
			if b == open_:
				open_ = None
		elif b in (_B_DQUOTE, _B_SQUOTE):
			open_ = b
		elif b == _B_HASH:
			return None, pos
		pos += _utf8_len(b)
	return open_, None


def _scan_value(s, from_, rules, comments, out):
	n = len(s)
	if rules is _Lex.Current:
		pos = _skip_wsp(s, from_)
		if pos < n and s[pos] == _B_LBRACKET:
			_scan_array(s, from_, pos, out)
			return
	# A from_ that is not a character boundary is not a place the byte loop
	# would ever stop: it strides whole characters, so a comma inside a stride
	# never splits there, while bytes.find would split on it. No in-tree caller
	# does that, but tokenize_value is public, so fall through to the loop.
	if rules is _Lex.Current and (from_ >= n or s[from_] & 0xC0 != 0x80) and not _VALUE_SLOW.search(s, from_):
		# Fast path: with no quote, no backtick and no `#` after the
		# separator, every piece is bare and a comma splits when a blank or
		# the end follows it, so the scan would only ever trim. bytes.find
		# and strip run at C speed; the byte loop is the cost, and such values
		# dominate real documents. Same pieces, same cap, same spans as the
		# loop below - one piece at a time, so a capped parse stops where the
		# loop would and never holds the array it refuses.
		count = 0
		at = from_
		look = at
		while True:
			cut = s.find(_B_COMMA_BYTES, look)
			if cut >= 0 and not _loose_comma(s, cut):
				look = cut + 1
				continue
			chunk = s[at:n if cut < 0 else cut]
			a = at + len(chunk) - len(chunk.lstrip(_WSP_BYTES))
			b = a + len(chunk.strip(_WSP_BYTES))
			out.elements.append(Piece(a, b, Quote.None_))
			if b > a:
				count += 1
				if out.cap and count > out.cap:
					out.capped = True
					out.value = (from_, from_)
					return
			if cut < 0:
				break
			at = look = cut + 1
		_end_value(s, from_, n, out)
		return
	pos = from_
	count = 0
	while True:
		piece, stop = _scan_piece(s, pos, _B_COMMA, rules, comments)
		out.elements.append(piece)
		if piece.quote is not Quote.None_ or piece.end > piece.start:
			count += 1
			if out.cap and count > out.cap:
				out.capped = True
				out.value = (from_, from_)
				return
		if stop < n and s[stop] == _B_COMMA:
			pos = stop + 1
			continue
		if stop < n:
			out.comment = stop
			if _glued_comment(s, piece, stop):
				out.glued = stop
		stop_at = stop
		break
	_end_value(s, from_, stop_at, out)


def _end_value(s: bytes, from_: int, stop_at: int, out: Tokens) -> None:
	a = _skip_wsp(s, from_)
	b = stop_at
	while b > a and _is_wsp_byte(s[b - 1]):
		b -= 1
	out.value = (min(a, b), b)
	if out.elements:
		last = out.elements[-1]
		if last.quote is not Quote.Single and last.quote is not Quote.Double and last.quote is not Quote.Backtick and last.end > b:
			out.elements[-1] = Piece(last.start, max(b, last.start), last.quote)


def _scan_array(s, from_, open_at, out):
	"""A bracket array from the `[` at open_at: its pieces, each up to an
	unquoted comma or the `]` that closes it, then nothing but a comment. A
	fault is noted and the scan goes on, so the comment is still found. Past
	the element cap the scan stops, as a bare value's does: the line is
	refused for that whatever else is wrong with it."""
	n = len(s)
	out.array = open_at
	pos = open_at + 1
	count = 0
	close = None
	while True:
		piece, stop = _scan_piece(s, pos, _B_COMMA, _Lex.Current, True, True)
		out.elements.append(piece)
		if piece.quote is Quote.None_ and piece.end == piece.start:
			# `[]`, blanks or not, is the empty array; any other empty piece
			# is a slip.
			only = len(out.elements) == 1 and stop < n and s[stop] == _B_RBRACKET
			if not only and out.array_fault is None:
				out.array_fault = (piece.start, "an empty element")
		else:
			count += 1
			if out.cap and count > out.cap:
				out.capped = True
				out.value = (from_, from_)
				return
			if piece.quote is Quote.None_ and out.array_fault is None:
				k = s.find(b"[", piece.start, piece.end)
				if k >= 0:
					out.array_fault = (k, "a '[' inside an array")
		if stop < n and s[stop] == _B_COMMA:
			pos = stop + 1
			continue
		if stop < n and s[stop] == _B_RBRACKET:
			close = stop
		elif stop < n and _glued_comment(s, piece, stop):
			out.glued = stop
		stop_at = stop
		break
	end = stop_at
	if close is not None:
		after = _skip_wsp(s, close + 1)
		end = after
		if after < n and not _comment_at(s, after):
			if out.array_fault is None:
				out.array_fault = (after, "text after ']'")
			# The comment past the stray text, found the way a value finds it.
			while True:
				piece, stop = _scan_piece(s, after, _B_COMMA, _Lex.Current, True)
				if stop < n and s[stop] == _B_COMMA:
					after = stop + 1
					continue
				if stop < n and _glued_comment(s, piece, stop):
					out.glued = stop
				end = stop
				break
	else:
		# The one fault a reader can see from the outside, so it wins.
		out.array_fault = (open_at, "no closing ']' on the line")
	if end < n:
		out.comment = end
	if len(out.elements) == 1 and out.elements[0].quote is Quote.None_ and out.elements[0].end == out.elements[0].start:
		out.elements = []
	b = end
	while b > open_at and _is_wsp_byte(s[b - 1]):
		b -= 1
	out.value = (open_at, b)


def tokenize(text: str, sep: str, path: bool, rules: Rules, out: Tokens) -> None:
	"""Tokenize one line (sep = ":") or one lookup path (path: the bare `*`
	name wildcard is admitted, and a `#` in a selector body opens no comment);
	the CLI's --set passes "=". out is cleared and
	reused, so a parse allocates once per document rather than once per line.
	text is the line after its indent, or the path."""
	_lex_line(text, sep, path, _LEX_OF[rules], out)


def _lex_line(text: str, sep: str, path: bool, rules: _Lex, out: Tokens) -> None:
	out._clear()
	s = text.encode("utf-8", "surrogatepass")
	out.src = s
	sep_b = ord(sep)
	n = len(s)
	pos = 0
	while True:
		pos = _skip_wsp(s, pos)
		if pos >= n:
			out.fault = (pos, "expected a field name")
			return
		star = False
		b = s[pos]
		if b in (_B_DQUOTE, _B_SQUOTE):
			close = _quote_close(s, pos, rules)
			if close is None:
				out.fault = (pos, "unterminated quote in a field name")
				return
			name = Piece(pos + 1, close, Quote.Double if b == _B_DQUOTE else Quote.Single)
			pos = close + 1
		elif path and b == _B_STAR:
			star = True
			pos += 1
			name = Piece(pos - 1, pos, Quote.None_)
		else:
			start = pos
			# The bare-name run, matched at C speed rather than a byte at a
			# time; the class is the same closed ASCII set. A `*` pattern
			# always matches, so the None arm only satisfies the type gate.
			m = _BARE_NAME_RUN.match(s, pos)
			pos = m.end() if m is not None else start
			# A file line's name that breaks only the spelling rule still
			# reads, so the lines under it can load under it (E014). A lookup
			# path takes the old bare run, any first character. A name led by
			# a byte order mark does not read: at the start of a file the
			# load strips the mark, so the line would bind as something else.
			# One led by a `*` is a list item's line, which never gets here.
			if not path and rules is _Lex.Current and s[start] != _B_STAR and not s.startswith(_BOM_BYTES, start):
				run = pos
				end = pos
				while pos < n and not _name_stop(s[pos], sep_b):
					b = s[pos]
					pos += 1 if b < 0x80 else _utf8_len(b)
					if b != _B_SPACE and b != _B_TAB and b != _B_CR:
						end = min(pos, n)
				pos = end
				if end > start and out.misspelled is None and (run < end or not (0x41 <= s[start] <= 0x5A or 0x61 <= s[start] <= 0x7A)):
					out.misspelled = start
			if pos == start:
				out.fault = (pos, "expected a field name")
				return
			name = Piece(start, pos, Quote.None_)
		pos = _skip_wsp(s, pos)
		selector = None
		# 2.x wrote a selector in brackets only. Now it is parens, and a
		# bracket one still reads, to its `]`, so the parser can say why.
		open_at = None
		close_b = _B_RBRACKET
		if pos < n:
			if s[pos] == _B_LPAREN and rules is _Lex.Current:
				open_at, close_b = pos, _B_RPAREN
			elif s[pos] == _B_LBRACKET:
				if rules is _Lex.Current and out.bracket_selector is None:
					out.bracket_selector = pos
				open_at = pos
		if open_at is None and rules is _Lex.V2 and pos < n and s[pos] == sep_b:
			q = _skip_wsp(s, pos + 1)
			if q < n and s[q] == _B_LBRACKET:
				open_at = q
		if open_at is not None:
			if star:
				out.fault = (open_at, "selector on a name wildcard")
				return
			piece, stop = _scan_piece(s, open_at + 1, close_b, rules, not path)
			if not path and stop < n and _comment_at(s, stop) and _glued_comment(s, piece, stop):
				out.glued = stop
			if stop >= n or s[stop] != close_b:
				out.fault = (open_at, "unterminated selector")
				return
			if piece.end == piece.start and piece.quote is Quote.None_:
				out.fault = (open_at, "empty selector")
				return
			if piece.quote is Quote.Open and rules is _Lex.V2:
				out.fault = (open_at, "unterminated quote in a selector")
				return
			selector = piece
			pos = _skip_wsp(s, stop + 1)
		out.segments.append(SegTok(name, selector, star))
		if pos >= n:
			return
		b = s[pos]
		if b == _B_DOT:
			pos += 1
			continue
		# 2.0 stripped a comment off the whole line before reading its path,
		# so a quote left open in the name half, as in `a[b'c]`, kept a `#`
		# after it as text up to that quote's close. Commas split the value
		# alone, so only where the comment starts moves.
		carried = _v2_quotes(s, 0, pos, None)[0] if rules is _Lex.V2 and not path else None
		if b == sep_b:
			out.sep = pos
			if carried is None:
				_scan_value(s, pos + 1, rules, True, out)
				return
			comment = _v2_quotes(s, pos + 1, n, carried)[1]
			_scan_value(s[:n if comment is None else comment], pos + 1, rules, False, out)
			out.comment = comment
			return
		# 2.0 read that `#` as text after the path, and refused the line.
		if _comment_at(s, pos) and carried is not None:
			out.fault = (pos, "unexpected character after the path")
			return
		if _comment_at(s, pos):
			out.comment = pos
			return
		out.fault = (pos, "unexpected character after the path")
		return


# The quote kinds whose `◉` escapes are read (the reference's decodes()):
# bare and quoted text. A backtick value is raw, and an open piece is refused
# before anything reads it.
_DECODES = frozenset((Quote.None_, Quote.Single, Quote.Double))
_MARK_BYTES = "\u25c9".encode()
_MARK_OF = {
	Quote.None_: _Mark.BARE,
	Quote.Single: _Mark.SINGLE,
	Quote.Double: _Mark.DOUBLE,
	Quote.Backtick: _Mark.BACKTICK,
	Quote.Open: _Mark.BARE,
}


def _piece_text(p, s):
	"""The text of a piece as the reader sees it: escapes applied, except in a
	backtick value, which is as written. A bare field name takes no escapes
	either; _path_of reads those. s is the tokenized text's bytes."""
	raw = s[p.start:p.end].decode("utf-8", "surrogatepass")
	if p.quote in _DECODES and _ESCAPE_MARK in raw:
		text, _ = _resolve_marks(raw)
		return raw if text is None else text
	return raw


def _piece_is(p, s, want):
	"""True when a piece reads as this exact text, without building it."""
	raw = s[p.start:p.end]
	if p.quote in _DECODES and _MARK_BYTES in raw:
		text, _ = _resolve_marks(raw.decode("utf-8", "surrogatepass"))
		return text == want
	return raw == want.encode("utf-8", "surrogatepass")


def _element_of(p, s):
	"""The element a value piece makes, or None for an empty bare slot
	(dropped, never an error)."""
	if p.quote is Quote.None_ and p.end == p.start:
		return None
	return _Element(_piece_text(p, s), _MARK_OF[p.quote])


def _cell_of_tokens(tok, s):
	"""The value the tokenized pieces give: an array for a bracket array, else
	the one element, or Empty. A second piece outside brackets is a bare comma,
	which every caller refuses first (E026)."""
	if tok.array is not None:
		els = []
		for p in tok.elements:
			e = _element_of(p, s)
			if e is not None:
				els.append(e)
		return _array(els)
	for p in tok.elements:
		e = _element_of(p, s)
		if e is not None:
			return _cell([e])
	return _empty()


def _one_line(s):
	# Value text for a diagnostic message. See _one_line_in.
	return _one_line_in(s, "", "")


# How many characters of a value a message shows. A 5 MB value made a 5 MB
# stderr line.
_DIAG_TEXT_MAX = 200


def _one_line_in(s, open_, close):
	# Value text for a diagnostic message, between open_ and close. It stays one
	# line, and each character shows the way fmt writes it in quotes (see
	# _shown), so nothing in it reads as a 2.x backslash escape. A raw block's
	# body is the value that made this necessary - it holds its own line breaks.
	# Past _DIAG_TEXT_MAX characters the middle is cut, and the length goes
	# after close.
	total = len(s)
	if total <= _DIAG_TEXT_MAX:
		return f"{open_}{_shown(s, _SHOWN_MARK)}{close}"
	head, tail = _cut_ends(s, total)
	return f"{open_}{_shown(f'{head}...{tail}', _SHOWN_MARK)}{close} ({total} chars)"


# A real escape mark in a message's value text. ◉ESCAPE_CHAR◉ reads oddly in an
# E023 message about that very mark.
_SHOWN_MARK = "\u25c9 (U+25C9)"


def _cut_ends(s, total):
	# The first and last _DIAG_TEXT_MAX // 2 characters of s, which has total of
	# them.
	half = _DIAG_TEXT_MAX // 2
	return s[:half], s[total - half:]


def _shown(s, mark):
	# s the way fmt writes it in quotes, less the quotes, with two changes: a
	# `"` is itself, and a real escape mark is mark. The writer's own output is
	# taken apart rather than a second list kept here, so a message can't drift
	# from fmt.
	# Walked by index, since a slice of the rest at each escape went with the
	# square of their count (2026110613470306).
	m = _ESCAPE_MARK
	text_in = _quote_with(s, '"')
	stop = len(text_in) - 1
	out = []
	pos = 1
	while True:
		at = text_in.find(m, pos, stop)
		if at < 0:
			break
		out.append(text_in[pos:at])
		# The writer closes every escape it opens.
		end = text_in.find(m, at + 1, stop)
		if end < 0:
			end = stop
		name = text_in[at + 1:end]
		text = _ESCAPE_TEXT_OF.get(name)
		if text == '"':
			out.append('"')
		elif text == m:
			out.append(mark)
		else:
			out.append(f"{m}{name}{m}")
		pos = end + 1
	out.append(text_in[pos:stop])
	return "".join(out)


def _schema_text(s):
	# Schema text for a diagnostic or a generated comment: a path or a type as
	# the schema wrote it, kept to one line, with what fmt escapes shown its
	# way. A ◉ stays as written, since in a path it is the path's own escape.
	return _shown(s, _ESCAPE_MARK)


def _first_where(xs, pred):
	# The reference's Iterator::position, so a range diagnostic can name the
	# value that broke the bound.
	for i, x in enumerate(xs):
		if pred(x):
			return i
	return -1


def _resolve_marks(raw):
	"""The text of a piece with its `◉NAME◉` escapes resolved, as (text, None).
	The marks pair up left to right, and the text between each pair must be a
	name on the list or a code point. (None, message) for the first one that
	is not (E023)."""
	# Walked by index, since a slice of the rest at each escape went with the
	# square of their count (2026110613470306).
	m = _ESCAPE_MARK
	out = []
	pos = 0
	at = raw.find(m)
	while at >= 0:
		out.append(raw[pos:at])
		close = raw.find(m, at + 1)
		if close < 0:
			return None, f"a '{m}' with no partner; an escape is {m}NAME{m}, and a real {m} is {m}ESCAPE_CHAR{m}"
		text, why = _escape_text(raw[at + 1:close])
		if text is None:
			return None, why
		out.append(text)
		pos = close + 1
		at = raw.find(m, pos)
	out.append(raw[pos:])
	return "".join(out), None


# What an escape name may be spelled with.
_ESCAPE_NAME_CHARS = frozenset("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-+")


def _escape_text(name):
	"""The text one escape name stands for, as (text, None): a name from the
	list, either case, or a code point prefix and one to six hex digits.
	(None, message) when it is neither."""
	m = _ESCAPE_MARK
	if name and _ESCAPE_NAME_CHARS.issuperset(name):
		upper = name.upper()
		for n, text in _ESCAPE_NAMES:
			if n == upper:
				return text, None
		for prefix in _CODE_PREFIXES:
			digits = name[len(prefix):]
			if (upper[:len(prefix)] != prefix or not digits or len(digits) > 6
					or not _HEX_CHARS.issuperset(digits)):
				continue
			v = int(digits, 16)
			if v > 0x10FFFF or 0xD800 <= v <= 0xDFFF:
				return None, f"escape {_escape_name_shown(name)} names no Unicode character"
			return chr(v), None
	return None, f"unknown escape {_escape_name_shown(name)}; an escape is a name from the escape list, and a real {m} is {m}ESCAPE_CHAR{m}"


def _escape_name_shown(name):
	# An escape name for an E023 message, built only for the error, since a
	# good escape never reads it (2026110613470306).
	return _one_line_in(name, f"'{_ESCAPE_MARK}", f"{_ESCAPE_MARK}'")


_HEX_CHARS = frozenset("0123456789abcdefABCDEF")


# gen-escapes.py: begin
# Generated from Unicode 18.0 by cicd/utility/gen-escapes.py. Edit the script, not this block.
_INVISIBLE_RANGES = (
	(0x0000, 0x0008),
	(0x000B, 0x001F),
	(0x007F, 0x009F),
	(0x00AD, 0x00AD),
	(0x034F, 0x034F),
	(0x061C, 0x061C),
	(0x115F, 0x1160),
	(0x17B4, 0x17B5),
	(0x180B, 0x180F),
	(0x200B, 0x200B),
	(0x200E, 0x200F),
	(0x2028, 0x202E),
	(0x2060, 0x206F),
	(0x3164, 0x3164),
	(0xFE00, 0xFE0F),
	(0xFEFF, 0xFEFF),
	(0xFFA0, 0xFFA0),
	(0xFFF0, 0xFFFB),
	(0x1BCA0, 0x1BCA3),
	(0x1D173, 0x1D17A),
	(0xE0000, 0xE0FFF),
)
_SELECTOR_RANGES = (
	(0x180B, 0x180D),
	(0x180F, 0x180F),
	(0xFE00, 0xFE0F),
	(0xE0100, 0xE01EF),
)
_WHITE_SPACE_RANGES = (
	(0x0009, 0x000D),
	(0x0020, 0x0020),
	(0x0085, 0x0085),
	(0x00A0, 0x00A0),
	(0x1680, 0x1680),
	(0x2000, 0x200A),
	(0x2028, 0x2029),
	(0x202F, 0x202F),
	(0x205F, 0x205F),
	(0x3000, 0x3000),
)
_ESCAPE_MARK = "\u25C9"
_ESCAPE_NAMES = (
	("NUL", "\u0000"),
	("NULL", "\u0000"),
	("BEL", "\u0007"),
	("BELL", "\u0007"),
	("BACKSPACE", "\u0008"),
	("BS", "\u0008"),
	("TAB", "\u0009"),
	("HT", "\u0009"),
	("HORIZONTAL_TAB", "\u0009"),
	("NEWLINE", "\u000A"),
	("LF", "\u000A"),
	("LINEFEED", "\u000A"),
	("LINE_FEED", "\u000A"),
	("NEW_LINE", "\u000A"),
	("VT", "\u000B"),
	("VERTICAL_TAB", "\u000B"),
	("VERTICALTAB", "\u000B"),
	("FF", "\u000C"),
	("FORM_FEED", "\u000C"),
	("FORMFEED", "\u000C"),
	("CR", "\u000D"),
	("CARRIAGERETURN", "\u000D"),
	("CARRIAGE_RETURN", "\u000D"),
	("CRLF", "\u000D\u000A"),
	("CARRIAGERETURN_LINEFEED", "\u000D\u000A"),
	("CARRIAGE_RETURN_LINE_FEED", "\u000D\u000A"),
	("ESC", "\u001B"),
	("ESCAPE", "\u001B"),
	("DEL", "\u007F"),
	("DELETE", "\u007F"),
	("SPACE", "\u0020"),
	("SINGLE_QUOTE", "\u0027"),
	("SQUOTE", "\u0027"),
	("S_QUOTE", "\u0027"),
	("SINGLEQUOTE", "\u0027"),
	("DOUBLE_QUOTE", "\u0022"),
	("DQUOTE", "\u0022"),
	("D_QUOTE", "\u0022"),
	("DOUBLEQUOTE", "\u0022"),
	("BACK_TICK", "\u0060"),
	("BACKTICK", "\u0060"),
	("TICK", "\u0060"),
	("ESCAPE_CHAR", "\u25C9"),
	("FISHEYE", "\u25C9"),
)
_CODE_PREFIXES = (
	"U+",
	"UNICODE+",
	"UNICODE-",
	"UNICODE_",
	"UNICODE",
	"U-",
	"U_",
	"U",
)
# gen-escapes.py: end

_WHITE_SPACE = frozenset(chr(c) for lo, hi in _WHITE_SPACE_RANGES for c in range(lo, hi + 1))


def _white_space(c):
	"""Unicode's White_Space, which a bare value or selector body cannot hold."""
	return c in _WHITE_SPACE


# Characters canonical output writes as an escape, so a reader of the file
# sees every character that is there: the controls, the line and paragraph
# separators, the interlinear annotation marks, and what Unicode calls
# default-ignorable, such as zero-width spaces, direction marks and tag
# characters. The zero-width joiner and non-joiner are not in the list, since
# emoji and several scripts need them, and _invisible_at keeps two more kinds
# where text needs them.
_INVISIBLE = frozenset(chr(c) for lo, hi in _INVISIBLE_RANGES for c in range(lo, hi + 1))
_SELECTORS = frozenset(chr(c) for lo, hi in _SELECTOR_RANGES for c in range(lo, hi + 1))


def _invisible_at(t, i):
	"""Whether t[i] is written as an escape. A variation selector stays as
	written directly after a visible character, and the tags of a subdivision
	flag stay too; anywhere else they hide text."""
	c = t[i]
	if c not in _INVISIBLE:
		return False
	if c in _SELECTORS:
		return not (i > 0 and _selector_base(t[i - 1]))
	if "\U000E0020" <= c <= "\U000E007F":
		return not _flag_tag(t, i)
	return True


def _selector_base(c):
	"""A character a variation selector can modify: one written as itself that
	is not a blank or a joiner. Another selector is not one, so a run of them
	cannot contain hidden text."""
	return c > " " and c != "\u200c" and c != "\u200d" and c not in _INVISIBLE


def _flag_spec(c):
	return "\U000E0030" <= c <= "\U000E0039" or "\U000E0061" <= c <= "\U000E007A"


def _flag_tag(t, i):
	"""Whether the tag at t[i] is part of a subdivision flag, as UTS #51
	defines one: U+1F3F4, three to seven tag digits or lowercase tag letters,
	and the cancel tag."""
	start = i
	while start > 0 and _flag_spec(t[start - 1]):
		start -= 1
		if i - start > 7:
			return False
	if start == 0 or t[start - 1] != "\U0001F3F4":
		return False
	end = start
	while end < len(t) and _flag_spec(t[end]):
		end += 1
		if end - start > 7:
			return False
	return end < len(t) and t[end] == "\U000E007F" and end - start >= 3


def _has_invisible(t):
	"""Whether the text holds a character _invisible_at escapes."""
	return not _INVISIBLE.isdisjoint(t) and any(_invisible_at(t, i) for i, c in enumerate(t) if c in _INVISIBLE)


# The name the writer uses for each text: the first one listed, so the walk
# goes backward and an earlier name overwrites a later one.
_ESCAPE_NAME_OF = {text: name for name, text in reversed(_ESCAPE_NAMES)}
_ESCAPE_TEXT_OF = dict(_ESCAPE_NAMES)


def _escape_of(c):
	"""A character the writer escapes: by its first name when the list has
	one, otherwise as a code point with at least four hex digits."""
	name = _ESCAPE_NAME_OF.get(c)
	if name is None:
		name = f"{_CODE_PREFIXES[0]}{ord(c):04X}"
	return f"{_ESCAPE_MARK}{name}{_ESCAPE_MARK}"


def _single_scalar(v):
	"""A selector matches one plain value, quoted or not, never an array or a
	raw block (value-syntax.md, Selectors and discriminators)."""
	return v.kind == "cell"


def _disp_key(v):
	"""The predicate a `(value)` selector matches with: the display form, which
	is built from logical strings, so `("q◉DQUOTE◉uote")` finds `'q"uote'` -
	a logical-string match, not spelling against spelling."""
	return v.display()


# codeql[py/mixed-tuple-returns] the tuple's length is part of the key
def _merge_key(name, v):
	"""The (name, merge-key) accelerator key: nodes with equal keys collapse
	into one. An exact tuple reusing the value's own strings, so it is
	injective with no key text built or copied - `[a, b]` never meets the
	single element "a\0b". Info-string is part of identity (a `sql` and a
	`python` block are different values even with equal bodies); fence style
	is not. Where the reference streams these fields through an FNV hash and
	verifies hits, tuples keep the lookup exact - dict and tuple machinery
	here is C-speed, a hand-rolled hash loop is not."""
	k = v.kind
	if k == "cell":
		return (name, "c", v.els[0].text)
	# Brackets are part of the value, so `[80]` is not the scalar 80.
	if k == "array":
		return (name, "a", tuple(e.text for e in v.els))
	if k == "empty":
		return (name, "e")
	return (name, "r", v.info, v.content)


def _value_key(v):
	"""The value's merge key alone (no name part) - the src-attach guard's
	compare."""
	return _merge_key("", v)


def _src_matches_display(v, s):
	"""True when a source value spelling is exactly the display form - the case
	where `src` need not be stored, since raw's fallback reproduces it. The
	single-scalar display() is the element text itself, so the common compare
	builds nothing."""
	return s == v.display()


def _child_fence(rest, tok):
	"""The fence a line opens under the field above it, read as a value."""
	tokenize_value(rest, 0, Rules.Current, tok)
	# A capped scan zeroed the value, and a fence is told by its leading run
	# alone.
	if tok.capped:
		return _fence_open(rest)
	return _fence_open(tok.src[tok.value[0]:tok.value[1]].decode("utf-8", "surrogatepass"))


def _fence_open(rest):
	"""Opening fence: a run of >=3 backticks or tildes, then an optional info-string."""
	if not rest:
		return None
	first = rest[0]
	if first != "`" and first != "~":
		return None
	run = 0
	for c in rest:
		if c == first:
			run += 1
		else:
			break
	if run < 3:
		return None
	return (first, run, _trim_wsp(rest[run:]))


def _line_fence(tok):
	"""The fence a field line's value opens, if it opens one. A line that did
	not tokenize opens one too when a fence follows its first colon past
	where it stopped making sense, with no comment before that colon. Read as
	lines, such a body would bind, and its closing fence would open a block
	of its own."""
	if tok.fault is not None:
		s = tok.src
		sep = next((k for k in range(tok.fault[0], len(s)) if s[k] == 0x3A or _comment_at(s, k)), None)
		if sep is None or s[sep] != 0x3A:
			return None
		value = Tokens()
		value.src = s
		_scan_value(s, sep + 1, _Lex.Current, True, value)
		return _fence_open(s[value.value[0]:value.value[1]].decode("utf-8", "surrogatepass"))
	if tok.sep is None:
		return None
	# A capped scan zeroed the value, and a fence is told by its leading run
	# alone.
	if tok.capped:
		return _fence_open(_trim_wsp(tok.src[tok.value[0]:].decode("utf-8", "surrogatepass")))
	return _fence_open(tok.src[tok.value[0]:tok.value[1]].decode("utf-8", "surrogatepass"))


def _is_fence_close(line, ch, min_len):
	# min_len is the opening fence's length, which the grammar puts at three or
	# more, so the length test already rules out the empty line all() would
	# otherwise accept.
	# A raw body keeps its carriage returns, so only a space or tab is trimmed.
	t = line.strip(" \t")
	return len(t) >= min_len and all(c == ch for c in t)


def _leading_ws(line):
	"""The leading space/tab run of a line (the indent)."""
	return line[:len(line) - len(line.lstrip(" \t"))]


def _strip_common(line, common):
	"""Remove a raw block's nesting indent from one content line: only what the
	line actually shares with it, so a shallower line (whitespace-only, or
	written flush left) keeps its own spacing rather than being blanked."""
	k = 0
	while k < len(common) and k < len(line) and common[k] == line[k]:
		k += 1
	return line[k:]


# ---------------------------------------------------------------------------
# Migration: a 2.x document rewritten for the current lexical rules
# ---------------------------------------------------------------------------


class Migration:
	r"""What migrate produced, and what it could not keep.

	current: the file already names its format, so there was nothing to migrate
	and text is the input. ambiguous: pieces both rule sets read cleanly and
	differently, such as `a,b` or an escape, runs of lines one rule set reads
	as a raw body and the other as fields, and a raw body 1.0 to 2.0 read with
	its shared indent taken off or closed early, which nothing can decide
	between, left as written. A backslash pair 2.x resolved is one of them, as
	in `"C:\\new"`. Also a comma list whose commas cut a backtick, paren,
	bracket or brace pair in 2, such as `sma(close, 10)`, which 2.x split and
	nobody meant split. That is the only kind when the caller said the file is 2.x,
	and then text is the input. lost:
	lines 2.x bound a value on that nothing binds now, since there is no 3.0
	spelling to move to: bracket text after the colon, a selector holding a
	comma, which matched an array value, and a comma list with lines under it
	(E028 in brackets). Also a quoted name with a backslash pair, which 1.2
	read as typed and 2.0 resolved, so it is kept as written where the format
	isn't found, as in migrate, and a selector 1.0 or 1.1 matched otherwise.
	unfinished: the migration couldn't finish, so migrate left the version line
	off: ambiguous is nonzero, or a raw block never closes under either rule
	set, where the line would be one more line of its content. A program that
	writes the version line itself after migrate_unstamped leaves it off too,
	or the next run takes the file as current. bad_from: from_ names no
	format known_format() takes, such as `1.2` or `2.0.0`, so nothing was
	converted: text is the input, and unfinished is set."""

	__slots__ = ("text", "current", "ambiguous", "lost", "unfinished", "bad_from")

	def __init__(
		self,
		text: str,
		current: bool = False,
		ambiguous: int = 0,
		lost: int = 0,
		unfinished: bool = False,
		bad_from: bool = False,
	) -> None:
		self.text = text
		self.current = current
		self.ambiguous = ambiguous
		self.lost = lost
		self.unfinished = unfinished
		self.bad_from = bad_from


class _Migrating:
	"""The counters a line rewrite reports back, and the one thing it asks."""

	__slots__ = ("rules", "pin", "v2", "from_v2", "ambiguous", "lost", "bracketed", "refused_now", "either_way")

	def __init__(
		self, from_v2: bool, rules: _Lex = _Lex.V2, pin: _Pin | None = None, v2: _V2Read | None = None
	) -> None:
		# The old rules the text is read by, V2 or Pin.
		self.rules = rules
		# Under Pin, which pinned rules, so which escapes they read and refused.
		self.pin = _Pin.FROM_A37 if pin is None else pin
		# Under V2, which of 1.0 to 2.0, if the format was found.
		self.v2 = _V2Read.EITHER if v2 is None else v2
		# Which rules wrote the text is known, from a caller's from_, the
		# file's Format line or its format, so every rewrite is made.
		self.from_v2 = from_v2
		self.ambiguous = 0
		self.lost = 0
		# The line just rewritten put a 2.x comma list in brackets.
		self.bracketed = False
		# These rules refuse the line about to be rewritten, so it is not a
		# correct 3.0 line, whatever the file is.
		self.refused_now = False
		# Under FROM_F8E_OR_A37, the line just read opens a raw block under
		# 3.0-a37's rules and not under the older pins'.
		self.either_way = False


def format_version(text: str) -> int | None:
	"""The format major a document's `##    Format   N` line names, read the way
	migrate reads it. None when no line names one, which is every 2.x file and
	a current one written without the info block, and when the line names no
	number; read_format_version() tells those apart. migrate hands a file back
	untouched exactly when this is FORMAT_MAJOR or more, so a program can ask
	before it rewrites anything."""
	r = read_format_version(text)
	return r.value if r.status is Status.Good else None


def read_format_version(text: str) -> Read[int]:
	"""format_version() with a status: Good with the major, NotFound when no
	line names a format, Empty for a Format line with nothing after the word,
	or BadType for one whose number does not read, such as
	`##    Format   3x`, so an unstamped file and a damaged stamp read apart.
	.raw is the text after the head, and .line the line it is on. The load's
	H006 hint comes from this same reading, and quotes .raw. Only a stamp shcl
	has written, or one naming a newer format, counts (2026120908123388)."""
	return _format_line_read(text[1:] if text.startswith("\ufeff") else text)


# The Format line's head without the blanks before the number. A line that is
# only this names no number.
_FORMAT_WORD = "##    Format"

# The stamp's head without the blank before the format, as _FORMAT_WORD is.
_STAMP_WORD = "## SHCL format"


def _stamp_format(n: str) -> tuple[int, int] | None:
	"""The major and minor a stamp's format names: `3` as beta1 wrote it,
	which is minor 0, `3.0`, or a pin such as `3.0-a37`. None when it is none
	of those. A number too big for 32 bits reads as the largest that fits, a
	format newer than this one."""
	k = 0
	while k < len(n) and "0" <= n[k] <= "9":
		k += 1
	if k == 0:
		return None
	rest = n[k:]
	minor = "0"
	if rest:
		if rest[0] != ".":
			return None
		digits, has_pin, pin = rest[1:].partition("-")
		if not digits or not all("0" <= c <= "9" for c in digits):
			return None
		if has_pin and (not pin or not all("0" <= c <= "9" or "a" <= c <= "z" for c in pin)):
			return None
		minor = digits
	return _stamp_number(n[:k]), _stamp_number(minor)


def _stamp_number(digits: str) -> int:
	"""A stamp's number, capped at 32 bits. A number too long for int() -
	CPython refuses past 4300 digits - is one no format will ever have
	(20260918b item 30). Read as this major, a number that doesn't fit would
	make a file `upgrade --from=2.0` takes for a beta one."""
	v = digits.lstrip("0") or "0"
	return 0xFFFFFFFF if len(v) > 10 or int(v) > 0xFFFFFFFF else int(v)


def _names_newer(stamp: Read[int]) -> bool:
	"""The stamp names a newer format than this reader's: a newer major, or a
	newer minor of this one, whose added syntax these rules don't know. A save
	of it would write those lines by these rules, so none does."""
	if stamp.status is not Status.Good:
		return False
	f = _stamp_format(stamp.raw or "")
	return f is not None and f > (FORMAT_MAJOR, FORMAT_MINOR)


# Each format in FORMAT_NAMES, oldest first, with the day it was first
# written, in days since 1970-01-01 UTC: a release's publish date, or a pin's
# commit date.
_FORMAT_DAYS: tuple[tuple[str, int], ...] = (
	("1.0", 20649),  # 2026-07-15
	("1.1", 20669),  # 2026-08-04
	("2.0", 20691),  # 2026-08-26
	("3.0-1f8", 20720),  # 2026-09-24
	("3.0-30d", 20721),  # 2026-09-25
	("3.0-b10", 20727),  # 2026-10-01
	("3.0-f8e", 20729),  # 2026-10-03
	("3.0-a37", 20730),  # 2026-10-04
	("3.0-9ef", 20740),  # 2026-10-14
	("3.0-a65", 20751),  # 2026-10-25
	("3.0", 20762),  # 2026-11-05
)


def find_format(text: str, mtime: float | None = None) -> str | None:
	"""The format a text was written in, by its stamp, mtime in Unix seconds,
	and its tells, as the 4 steps of the format versions design doc's Finding
	a file's format give it. None for a stamp naming a newer format than this
	reader's.

	Only a stamp shcl has written counts (2026120908123388). `3.0` settles
	it, and beta1's `Format 3` names only a major, and leaves every format of
	that major. Any other stamp, such as `2.0` or `3.0-a37`, is no stamp. The mtime
	then takes off every format first written after it, counted from the day
	before, so the writer's time zone doesn't matter. It doesn't take off an
	older format, since a program pinned to an old shcl still writes one. An
	mtime that would take off every format is ignored, which covers one before
	any format existed and one older than the stamp. Of the formats left, the
	one whose rules refuse the fewest of the text's tells is the answer, and a
	tie goes to the newest, so a text without tells reads as the newest format
	left. Text from no file passes None."""
	stamp = read_format_version(text)
	if _names_newer(stamp):
		return None
	by_stamp = _named_formats(stamp.raw or "") if stamp.status is Status.Good else 0
	return _pick_format(text, mtime, by_stamp)


def _named_formats(name: str) -> int:
	"""The formats of _FORMAT_DAYS a stamp or from naming name leaves, as bits: the one a whole format's or a pin's name gives, or every format of a major named alone, as beta1's `3`. 0 for any other name, such as `1.2`."""
	for fname, fformat in FORMAT_NAMES:
		if fname == name:
			at = next((i for i, (d, _) in enumerate(_FORMAT_DAYS) if d == fformat), None)
			if at is not None:
				return 1 << at
			break
	if not name or name.strip("0123456789"):
		return 0
	named = _stamp_format(name)
	left = 0
	for i, (f, _) in enumerate(_FORMAT_DAYS):
		fv = _stamp_format(f)
		if fv is not None and named is not None and fv[0] == named[0]:
			left |= 1 << i
	return left


def known_format(name: str) -> bool:
	"""Whether from_ takes name: a name in FORMAT_NAMES, or the major of one
	alone, such as `2`. Every call that takes from_ refuses any other name,
	a newer format's and a pin no row has included, and converts nothing,
	since a mistyped name read as no from_ would quietly do something else."""
	return any(n == name or n.split(".")[0] == name for n, _ in FORMAT_NAMES)


def _from_format(text: str, mtime: float | None, from_: str | None) -> tuple[bool, str | None]:
	"""What a caller's from_ names, read as a stamp naming it would be, in
	place of the text's own stamp, and whether it was taken. Not taken when
	there's no from_, or it names no format shcl knows, so the text's stamp
	and the scan decide. A caller checks known_format() first. None for a newer format than this reader's, which
	leaves nothing to do. A major alone, such as `1`, leaves its formats to
	the mtime and the tells."""
	if from_ is None:
		return False, None
	f = _stamp_format(from_)
	if f is not None and f > (FORMAT_MAJOR, FORMAT_MINOR):
		return True, None
	left = _named_formats(from_)
	if left == 0:
		return False, None
	return True, _pick_format(text, mtime, left)


def _pick_format(text: str, mtime: float | None, by_stamp: int) -> str:
	"""find_format()'s last 3 steps over the formats by_stamp leaves, every
	one when it's 0."""
	left = _dated_formats(mtime, by_stamp)
	if left & (left - 1):
		left = _most_legal(text[1:] if text.startswith("\ufeff") else text, left)
	return _FORMAT_DAYS[left.bit_length() - 1][0]


def _dated_formats(mtime: float | None, by_stamp: int) -> int:
	"""The formats of _FORMAT_DAYS the stamp's by_stamp and mtime leave, as bits, before the tells: the first 2 of find_format()'s steps."""
	left = (1 << len(_FORMAT_DAYS)) - 1
	if by_stamp:
		left = by_stamp
	if mtime is not None:
		by_mtime = 0
		for i, (_, day) in enumerate(_FORMAT_DAYS):
			if mtime >= (day - 1) * 86400:
				by_mtime |= 1 << i
		if left & by_mtime:
			left &= by_mtime
	return left


# The runs of _FORMAT_DAYS the design doc's Tells table counts each tell
# against, by their first and last format. A footer's run is the formats
# whose `init` wrote it, and it counts against the rest. A spelling 2 formats
# both read clean, such as an escape, isn't a tell here.
_TELL_RUNS = (
	# Refused from the format 3 value syntax on: a comma list, `*` items, a
	# bracket selector, a bare name led by a digit, a quote, a tab, a CR, a
	# bracket or a loose colon in a bare value, an open backtick, a quoted
	# value with a backslash pair the older formats read as an escape.
	("3.0-9ef", "3.0"),
	# A bracketed value, which binds nothing.
	("3.0-1f8", "3.0-a37"),
	# `-` items and a paren selector.
	("1.0", "3.0-a37"),
	# An apostrophe inside a bare word.
	("3.0-9ef", "3.0-9ef"),
	# The footers, by their Syntax line.
	("1.1", "2.0"),
	("3.0-1f8", "3.0-1f8"),
	("3.0-30d", "3.0"),
	# A value a quote opens and closes with text between 2 runs, such as
	# `"x" "y"`, which 1.0 to 2.0 read whole.
	("3.0-1f8", "3.0"),
)

_TELL_REFUSED_NOW = 0
_TELL_BRACKETS = 1
_TELL_NEW_SPELLING = 2
_TELL_APOSTROPHE = 3
_TELL_FOOTER_2 = 4
_TELL_FOOTER_1F8 = 5
_TELL_FOOTER_3 = 6
_TELL_QUOTE_RUNS = 7

# The Syntax line of each footer, and the tell it is.
_TELL_FOOTERS = (
	("#    Syntax   ", "", _TELL_FOOTER_2),
	("##    Syntax   ", "/v3.0.0/", _TELL_FOOTER_1F8),
	("##    Syntax   ", "/v3.0.0-beta1/", _TELL_FOOTER_3),
)


def _tell_run(tell: int) -> int:
	"""A tell's run as bits of _FORMAT_DAYS."""
	first, last = _TELL_RUNS[tell]
	names = [f for f, _ in _FORMAT_DAYS]
	a, b = names.index(first), names.index(last)
	return ((1 << (b + 1)) - 1) & ~((1 << a) - 1)


def _most_legal(text: str, left: int) -> int:
	"""The one format of `left` that reads the text most legally, as the last
	2 steps of the design doc's Finding a file's format give it. Each counts
	the lines with a tell it refuses or reads as binding nothing, plus each
	footer its `init` didn't write. The lowest count wins, and a tie goes to
	the newest, so a format the tells take off loses to any they leave."""
	refused: dict[int, list[str]] = {}
	for d in Document.parse(text).diagnostics():
		if d.severity is Severity.Error:
			refused.setdefault(d.line, []).append(d.code)
	against = [0] * len(_FORMAT_DAYS)
	footers = 0
	raw = _RawLines(_Lex.Current)
	tok = Tokens()
	for i, line in enumerate(text.split("\n")):
		rest = raw.step(line)
		if rest is None:
			continue
		if rest.startswith("#"):
			for head, tag, tell in _TELL_FOOTERS:
				if rest.startswith(head) and tag in rest:
					footers |= 1 << tell
			continue
		run = _line_tells(rest, refused.get(i + 1, []), tok)
		for f in range(len(against)):
			against[f] += run >> f & 1
	for tell in (_TELL_FOOTER_2, _TELL_FOOTER_1F8, _TELL_FOOTER_3):
		if footers >> tell & 1:
			wrote = _tell_run(tell)
			for f in range(len(against)):
				against[f] += (wrote >> f & 1) ^ 1
	best = None
	for f, n in enumerate(against):
		if left >> f & 1 and (best is None or n <= against[best]):
			best = f
	return left if best is None else 1 << best


def _line_tells(rest: str, codes: list[str], tok: Tokens) -> int:
	"""The formats a line's tells count against, as bits of _FORMAT_DAYS.
	`codes` are the errors these rules give the line. What these rules refuse
	is told by its code, and what they read clean by its tokens. A line these
	rules refuse for another reason has no tell, since the other formats
	refuse it too."""
	if rest.startswith("*"):
		if "E013" not in codes:
			return 0
		return _tell_run(_TELL_REFUSED_NOW) | _quote_tells(rest, 1, tok)
	if _is_item(rest):
		return 0 if codes else _tell_run(_TELL_NEW_SPELLING)
	tokenize(rest, ":", False, Rules.Current, tok)
	src = tok.src
	led_by_digit = tok.misspelled is not None and tok.misspelled < len(src) and 0x30 <= src[tok.misspelled] <= 0x39
	run = 0
	if (
		"E026" in codes
		or "E029" in codes
		or ("E025" in codes and "\r" in rest)
		or ("E014" in codes and led_by_digit)
		or _value_told(codes, tok)
	):
		run |= _tell_run(_TELL_REFUSED_NOW)
	if codes:
		plain = tok.fault is None and tok.array is None and all(s.selector is None for s in tok.segments)
		sep = tok.sep
		if plain and "E017" in codes and sep is not None:
			run |= _quote_tells(rest, sep + 1, tok)
		return run
	if tok.array is not None:
		run |= _tell_run(_TELL_BRACKETS)
	if any(s.selector is not None for s in tok.segments):
		run |= _tell_run(_TELL_NEW_SPELLING)

	def inner(p: Piece) -> bool:
		b = src[p.start:p.end]
		return p.quote is Quote.None_ and any(
			b[k] == 0x27 and not _is_wsp_byte(b[k - 1]) and not _is_wsp_byte(b[k + 1]) for k in range(1, len(b) - 1)
		)

	if any(inner(p) for p in tok.elements):
		run |= _tell_run(_TELL_APOSTROPHE)
	return run


def _value_told(codes: list[str], tok: Tokens) -> bool:
	"""A field value the format 3 value syntax refuses and every format before
	it read clean as text: a bare value with a quote, a tab, a bracket or a
	loose colon inside it (E025), or one a backtick opens and doesn't close
	(E017). A quote or an apostrophe that opens a value and never closes is
	E017 in every format, so it isn't one. A bracketed value or a selector in
	the line is refused by the older formats too."""
	if tok.array is not None or any(s.selector is not None for s in tok.segments):
		return False
	src = tok.src
	for p in tok.elements:
		if p.quote is Quote.None_:
			if "E025" in codes and _bare_trouble(src[p.start : p.end].decode("utf-8", "surrogatepass"), _BARE_VALUE) is not None:
				return True
		elif p.quote is Quote.Open and "E017" in codes and src[p.start : p.start + 1] == b"`":
			return True
	return False


def _quote_tells(rest: str, from_: int, tok: Tokens) -> int:
	"""The formats that refuse a value from the byte offset from_ the format 3
	value syntax refuses with E017, where 1.0 to 2.0 close every quote in it.
	A piece a quote opens and the same quote ends, with text between 2 quoted
	runs, such as `"x" "y"` or `'x' 'y'`, is refused by the pins from 3.0-1f8
	to 3.0-a37 too, which keep the text as typed. 1.0 to 2.0 read it whole,
	without its outer quotes. A backslash pair the pins and 1.0 to 2.0 read as
	an escape, such as `"t\\"wo"`, is read clean by every format to 3.0-a37,
	and only 3.0-9ef on refuse it. A piece the 2.x rules leave open was
	refused by 1.0 to 2.0 as well, so it isn't one. Leaves tok holding the 2.x
	reading."""
	_lex_value(rest, from_, _Lex.Pin, tok)
	pins_open = any(p.quote is Quote.Open for p in tok.elements)
	_lex_value(rest, from_, _Lex.V2, tok)
	if any(p.quote is Quote.Open for p in tok.elements):
		return 0
	return _tell_run(_TELL_QUOTE_RUNS if pins_open else _TELL_REFUSED_NOW)


class _StepKind(Enum):
	"""SAME: the 2 formats read every line the same, but for lines the older
	one refuses, which stay as typed. Nothing changes. V2: migrate's rewrite
	from the 2.x rules, which lands on the current format, with the reads of
	the format of 1.0 to 2.0 it starts from. PIN: the
	rewrite from the rules of a pin from 3.0-1f8 to 3.0-a37 into the format 3
	value syntax, where a backslash is text. It ends at the current format. A
	line those rules refused stays as typed."""
	SAME = 0
	V2 = 1
	PIN = 2


class _Pin(IntEnum):
	r"""Which escapes a pin from 3.0-1f8 to 3.0-a37 read in double quotes, the
	only place it read any, and which it refused. Later ones refuse more, so
	the order counts. FROM_30D: 3.0-1f8 and 3.0-30d: `\t`, `\n`, `\\`,
	`\"` and `\'`. Any other backslash is text. FROM_B10: 3.0-b10: also `\u`
	with 4 hex digits and `\U` with 8. Any other pair is refused (E023).
	FROM_F8E: 3.0-f8e: also refused is a value that starts like a Windows
	path, a drive or a share, and holds `\t` or `\n` (E024). FROM_A37:
	3.0-a37: as 3.0-f8e, and a line that doesn't tokenize opens a raw block
	when a fence follows the first colon past where it stopped, with no
	comment before that colon. FROM_F8E_OR_A37: 3.0-a37 or an older pin,
	where neither from_ nor the stamp named 3.0-a37 alone, since no text
	tells them apart. A line the 2 read a block apart on can't be read either
	way (2026112919211598)."""
	FROM_30D = 0
	FROM_B10 = 1
	FROM_F8E = 2
	FROM_A37 = 3
	FROM_F8E_OR_A37 = 4


class _V2Read(Enum):
	r"""Which of 1.0 to 2.0 a text read by the 2.x rules was written in, where
	they read a line otherwise. Their values and line syntax are the same.
	EITHER: migrate's own, with no format found: 1.2 keyed a quoted name by
	its text as typed, and 2.0 resolved its backslash pairs, so a name with
	one stays as typed and counts as lost. FROM_10: 1.0: as 1.1, and it also
	matched a selector by its text as typed, so one with a backslash pair
	could miss the instance 1.1 finds. FROM_11: 1.1 and 1.2 keyed a quoted
	name by its text as typed, so `"a\"b"` and `'a"b'` were 2 fields, and
	matched a quoted selector against an array's display form too, so
	`x["a, b"]` found `x: a, b`. FROM_20: 2.0 resolved a quoted name's
	backslash pairs."""
	EITHER = 0
	FROM_10 = 1
	FROM_11 = 2
	FROM_20 = 3


class _Step(NamedTuple):
	"""What turns a text in one format of _FORMAT_DAYS into the next one's, as
	the design doc's Reading and converting says. A new format adds a row to
	_FORMAT_STEPS, and a kind here only when no step yet does what it needs.
	pin is set for PIN only, and v2 for V2."""
	kind: _StepKind
	pin: _Pin | None = None
	v2: _V2Read = _V2Read.EITHER


# The step out of each format of _FORMAT_DAYS but the current one, in the
# same order.
_FORMAT_STEPS: tuple[_Step, ...] = (
	_Step(_StepKind.V2, v2=_V2Read.FROM_10),  # 1.0, read as 1.1 but where a fold was late
	_Step(_StepKind.V2, v2=_V2Read.FROM_11),  # 1.1
	_Step(_StepKind.V2, v2=_V2Read.FROM_20),  # 2.0
	_Step(_StepKind.PIN, _Pin.FROM_30D),  # 3.0-1f8, read as 3.0-30d but where a line has an error
	_Step(_StepKind.PIN, _Pin.FROM_30D),  # 3.0-30d
	_Step(_StepKind.PIN, _Pin.FROM_B10),  # 3.0-b10
	_Step(_StepKind.PIN, _Pin.FROM_F8E),  # 3.0-f8e
	_Step(_StepKind.PIN, _Pin.FROM_A37),  # 3.0-a37
	_Step(_StepKind.SAME),  # 3.0-9ef, which refused an apostrophe inside a bare word
	_Step(_StepKind.SAME),  # 3.0-a65
)


def _first_rewrite(fmt: str | None) -> _Step | None:
	"""The first step of the run from fmt to the current one that changes
	anything. None when every step from there is SAME, as from the current
	format, or for None, a newer format's."""
	at = next((i for i, (f, _) in enumerate(_FORMAT_DAYS) if f == fmt), len(_FORMAT_STEPS))
	return next((s for s in _FORMAT_STEPS[at:] if s.kind is not _StepKind.SAME), None)


def _step_of(text: str, from_: str | None, fmt: str | None) -> _Step | None:
	"""_first_rewrite for the format from_ or the text's stamp and the mtime
	gave. A file found to be 3.0-a37 may be from an older pin, since the mtime
	doesn't rule those out and no text tells them apart, so its step is
	3.0-a37's only where from_, else the stamp, names that format alone."""
	step = _first_rewrite(fmt)
	if step is None or step.kind is not _StepKind.PIN or step.pin is not _Pin.FROM_A37:
		return step
	if from_ is not None:
		named = _named_formats(from_)
	else:
		stamp = read_format_version(text)
		named = _named_formats(stamp.raw or "") if stamp.status is Status.Good else 0
	a37 = next(i for i, (f, _) in enumerate(_FORMAT_DAYS) if f == "3.0-a37")
	if named == 1 << a37:
		return step
	return _Step(_StepKind.PIN, _Pin.FROM_F8E_OR_A37)


def _convert(text: str, from_: str | None, fmt: str | None, told: bool) -> Migration:
	"""The text, written in fmt, as the current format reads it, one step per
	format in order, in memory. None, a newer format's, comes back as it is.
	told says a caller named the format, so every rewrite is made. from_ is
	the caller's, for _step_of."""
	step = _step_of(text, from_, fmt)
	if step is not None and _told_and_left(text, told, step):
		return Migration(text, True)
	if step is not None:
		return _migrate_text(text, told, False, False, step, False)
	return Migration(text, True, 0, len(_kept_by_9ef(text, fmt)))


def _told_and_left(text: str, told: bool, step: _Step) -> bool:
	"""A pin's step on a file stamped this format whole that loads clean, which the upgrade with the same from_ leaves as it is, since a told upgrade writes such a file, so the load reads it as it is too (2026120321351036)."""
	return told and step.kind is _StepKind.PIN and _names_this(read_format_version(text)) and Document.parse(text).error_count() == 0


def _kept_by_9ef(text: str, fmt: str | None) -> list[int]:
	"""In a file found to be 3.0-9ef, the field lines these rules give E001, which bind nothing now. 3.0-9ef kept each such field, with one E001 for its parent, as `srv(0).tls: on` after a `- ` item, and its step changes no text, so they count lost and the upgrade names them (2026120118015517)."""
	return _fields_beside_items(text) if fmt == "3.0-9ef" else []


# The stamp lines shcl has written, head and format: `## SHCL format 3.0`, the info block's `##    Format   3.0`, and beta1's `##    Format   3`. Of the stamp lines, only these and one naming a newer format decide a file's format. Any other, as `2.0`, `1.1`, `3.0-a37` or `3.00`, is ignored and kept as typed, since shcl never wrote it (2026120908123388).
_WRITTEN_STAMPS = ("## SHCL format 3.0", "##    Format   3.0", "##    Format   3")


def _format_line_read(text: str) -> Read[int]:
	"""read_format_version() on text with the BOM already off. Digits that do
	not fit 32 bits read as the largest number that does: a format newer than
	this one, so the file is left alone like any other newer one.

	A Format line pasted into a raw body is that block's content, and taking
	it as the file's would rewrite a current file, or leave an old one alone. A
	stamp counts outside the blocks the parser finds. A line that names no
	number counts where these rules or 2.x's read it outside a block, and only
	when no stamp counts, and it never decides the format.

	Only a stamp line in _WRITTEN_STAMPS, or one naming a newer format, counts, and every other is ignored. Of those, the newest decides, `3.0` over beta1's `3`, and the first of equals (2026120908123388)."""
	# Most documents have no Format line, and every load asks.
	if _FORMAT_WORD not in text and _STAMP_WORD not in text:
		return Read(0, Status.NotFound, None)
	now = _RawLines(_Lex.Current)
	then = _RawLines(_Lex.V2)
	newest: tuple[tuple[tuple[int, int], bool], Read[int]] | None = None
	unread: Read[int] | None = None
	for i, line in enumerate(text.split("\n")):
		current = now.step(line)
		old = then.step(line)
		rest = current if current is not None else old
		if rest is None:
			continue
		if rest.startswith(FORMAT_LINE_HEAD):
			n = rest[len(FORMAT_LINE_HEAD):]
		elif rest.startswith(STAMP_HEAD):
			n = rest[len(STAMP_HEAD):]
		elif rest in (_FORMAT_WORD, _STAMP_WORD):
			n = ""
		else:
			continue
		v = _stamp_format(n)
		if v is None:
			if unread is None:
				unread = Read(0, Status.BadType if n else Status.Empty, n)._at(i + 1, None)
			continue
		if current is None or not (v > (FORMAT_MAJOR, FORMAT_MINOR) or rest in _WRITTEN_STAMPS):
			continue
		k = (v, "." in n)
		if newest is None or k > newest[0]:
			newest = (k, Read(v[0], Status.Good, n)._at(i + 1, None))
	if newest is not None:
		return newest[1]
	if unread is not None:
		return unread
	return Read(0, Status.NotFound, None)


def _restamp(text: str, line: int) -> str | None:
	"""The text with the Format line read_format_version() found on line
	naming this format instead, indent and line end kept. None when the new
	line would not read as the file's stamp, as when a rewrite left it in a
	raw body, so a caller adds the line rather than lose it."""
	return _restamp_as(text, line, FORMAT_LINE)


def _restamp_as(text: str, line: int, stamp: str) -> str | None:
	"""_restamp() writing `stamp` on the line."""
	bom = "\ufeff" if text.startswith("\ufeff") else ""
	lines = text[len(bom):].split("\n")
	if 0 < line <= len(lines):
		was = lines[line - 1]
		# The indent and any carriage return after it stay, as step() skips
		# them.
		lead = was[:len(was) - len(was.lstrip(_WSP))]
		rest = _trim_wsp_end(was[len(lead):].rstrip("\r"))
		lines[line - 1] = lead + stamp + was[len(lead) + len(rest):]
	body = "\n".join(lines)
	now = _format_line_read(body)
	if now.status is not Status.Good or now.value != FORMAT_MAJOR or now.line != line:
		return None
	return bom + body


def _restamped_lead(t: str) -> str | None:
	"""The line a save writes for a Format line or stamp `t`, when that is
	another line."""
	if t.startswith(FORMAT_LINE_HEAD):
		line = FORMAT_LINE
	elif t.startswith(STAMP_HEAD):
		line = STAMP_LINE
	else:
		return None
	return line if t != line else None


def _repeats(here: list[_Lead], over: list[_Lead]) -> list[bool]:
	"""Which of a merge's lines repeat one of `here`: the same depth and text,
	or a Format line or stamp with the same head, whatever format each names. A
	save rewrites the line it reads to name this format, so a layer saved since
	and a base that wasn't would otherwise write the line twice."""
	def key(e: _Lead) -> tuple[str, int]:
		return next((h for h in (FORMAT_LINE_HEAD, STAMP_HEAD) if e.text.startswith(h)), e.text), e.depth

	had = {key(e) for e in here} if over else set()
	return [key(o) in had for o in over]


def _names_this(stamp: Read[int]) -> bool:
	"""The stamp read names this format whole, as `3.0`, rather than beta1's
	major alone or a pin."""
	return stamp.status is Status.Good and stamp.raw == f"{FORMAT_MAJOR}.{FORMAT_MINOR}"


def _stamped(text: str, eol: str | None = None) -> str | None:
	"""The text a save writes: its stamp names this format. The line
	read_format_version() finds is rewritten where it is, with its own head,
	and a text with none gets STAMP_LINE at the end, ending with `eol`, or by
	the text's majority. A text naming a newer format keeps its line, so the
	next load still sees it. None when the added line would not read as the
	stamp, as after a raw block left open."""
	if eol is None:
		eol = _majority_eol(text)
	body = text[1:] if text.startswith("\ufeff") else text
	found = _format_line_read(body)
	if _names_newer(found) or _names_this(found):
		return text
	if found.status is Status.Good:
		lines = body.split("\n")
		head = lines[found.line - 1] if found.line - 1 < len(lines) else ""
		line = STAMP_LINE if head.lstrip(" \t").startswith(_STAMP_WORD) else FORMAT_LINE
		t = _restamp_as(text, found.line, line)
		if t is not None:
			return t
	out = text
	if body and not body.endswith("\n"):
		out += eol
	out += STAMP_LINE + eol
	now = _format_line_read(out[1:] if out.startswith("\ufeff") else out)
	return out if _names_this(now) else None


def _stamp_hint(stamp: Read[int]) -> Diagnostic | None:
	"""The load's hint for a file whose stamp names a newer format than this one, a newer minor of this major included: H006. It reads the line the way read_format_version() does, so the two never disagree. The number is quoted as written, leading zeros and all, since the read caps one too big for 32 bits. Only a stamp shcl wrote or a newer one counts, so no stamp names an older format, and H007, which named one, is no longer given (2026120908123388)."""
	if not _names_newer(stamp):
		return None
	written = _one_line(stamp.raw or "")
	return Diagnostic(stamp.line, Severity.Hint,
		f"the file names format {written}, newer than this reader's format {FORMAT_MAJOR}.{FORMAT_MINOR}, "
		"so some lines may read differently than written", "H006")


def schema_ref(text: str) -> str | None:
	"""The schema a document's `##    Schema   REF` line names: a path, or a
	URL for an editor to fetch. None when no line names one, and when the only
	Schema line names nothing; read_schema_ref() tells those apart. The first
	line naming one wins, and one inside a raw body is that block's content,
	as with the Format line. Either line may be indented, since the formatter
	indents a comment to the field below it. A relative path is the caller's
	to resolve, from the config file's directory."""
	r = read_schema_ref(text)
	return r.value if r.status is Status.Good else None


def read_schema_ref(text: str) -> Read[str]:
	"""schema_ref() with a status: Good with the reference, NotFound when no
	line names a schema, or Empty when a Schema line has nothing after the
	word, so an unstamped file and a damaged line read apart. Any other text is
	a reference, whether or not it leads anywhere. .line is the line it is
	on."""
	if text.startswith("\ufeff"):
		text = text[1:]
	word = _trim_wsp_end(SCHEMA_LINE_HEAD)
	if word not in text:
		return Read("", Status.NotFound, None)
	# The Schema line is new in this format, so the blocks are the parser's.
	lines = _RawLines(_Lex.Current)
	empty = 0
	for i, line in enumerate(text.split("\n")):
		rest = lines.step(line)
		if rest is None:
			continue
		if rest == word:
			if not empty:
				empty = i + 1
			continue
		if not rest.startswith(SCHEMA_LINE_HEAD):
			continue
		r = _trim_wsp(rest[len(SCHEMA_LINE_HEAD):])
		if r:
			return Read(r, Status.Good, r)._at(i + 1, None)
	if not empty:
		return Read("", Status.NotFound, None)
	return Read("", Status.Empty, "")._at(empty, None)


class _RawLines:
	"""Walks a document's lines and tells raw-body content from the rest, the
	way one rule set reads the file: the current rules find a block where the
	parser does, and the 2.x rules where the rewrite does."""

	def __init__(self, rules: _Lex) -> None:
		self.rules = rules
		self.tok = Tokens()
		self.fence: tuple[str, int] | None = None
		# Only the blocks a line opens are wanted, not what the rewrite counts.
		self.dry = _Migrating(True, rules)

	def step(self, line: str) -> str | None:
		"""The next line's text past its indent and the blanks after it, as
		the parser reads a comment, or None when it is part of a raw block,
		fences included."""
		body = line.rstrip("\r")
		if self.fence is not None:
			if _is_fence_close(body, self.fence[0], self.fence[1]):
				self.fence = None
			return None
		rest = _trim_wsp_end(body[len(_leading_ws(body)):])
		# Only a line with a run of three backticks or tildes can open a
		# block, so the rest skip the tokenizer.
		if "```" in rest or "~~~" in rest:
			if self.rules == _Lex.Current:
				self.fence = _opens_raw(rest, self.tok)
			else:
				_, self.fence = _migrate_line(rest, self.tok, self.fence, self.dry)
		# A carriage return is a blank but never indent, so the parser takes
		# `\r##    Format   4` as the comment `##    Format   4`, and so does
		# the canonical form.
		return rest.lstrip(_WSP)


def _opens_raw(rest: str, tok: Tokens) -> tuple[str, int] | None:
	"""The raw block a line opens under the current rules: a fence line under a
	field, or a field line whose value is a fence, read as the parser reads
	them. A line refused for where it sits or for its text still takes its
	body. A line led by a fence character that opens no fence is a field line
	to the parser, as `~x: ~~~` is."""
	rest = rest.lstrip(_WSP)
	fence = None
	if rest[0] == "`" or rest[0] == "~":
		fence = _child_fence(rest, tok)
	if fence is None and _is_field_text(rest):
		tokenize(rest, ":", False, Rules.Current, tok)
		fence = _line_fence(tok)
	return None if fence is None else (fence[0], fence[1])


def migrate(text: str, from_: str | None) -> Migration:
	r"""Rewrite a document written under the 2.x rules so this parser reads the
	same tree. Each line is read with the 2.x tokenizer and rewritten only
	where the two rule sets disagree (value-syntax.md, Migration). A piece
	is written another way only where these rules would read it as other
	text than 2.x did: a backslash pair 2.x resolved, such as `\\` or `\t`,
	a real `◉`, a quote, tab or bracket in bare text, an open quote, which
	is quoted whole. A comma list goes in brackets, a `*` item becomes `- `,
	a bare name not led by a letter is quoted, and a selector goes from
	brackets to parens, its body quoted where these rules would refuse it
	bare. The `name:[disc]` selector sugar loses its colon, and on a last
	segment becomes `name: disc`, with `disc` written the way the formatter
	writes a value.
	Everything else - comments, blank lines, raw bodies, layout, a line 2.x
	could not read - comes through as written. One shape has no spelling
	here at all: a fence label holding a `#`, which 2.x ran to the end of the
	line and which now ends at the `#`. A quoted name with a backslash pair
	reads as from_'s format read it, and without from_ stays as written and
	counts in lost, since 1.2 read it as typed and 2.0 resolved it. With
	from_ naming 1.0, 1.1 or 2.0, a raw body is written to read as that
	format read it, with the indent its lines shared taken off. Without from_
	or a Format line, a body any of those formats read otherwise stays as
	typed and counts in ambiguous. A file taken as 3.0-a37 or older, by from_
	or its Format line, gets `[x]` for a scalar `x` beside a stacked list of
	`x` alone, since those were one instance then and a list isn't a scalar
	now.

	Which file this is cannot always be read off the text: `p: a,b` is an
	array under 2.x and one string under these rules, and a raw block can open
	where only one rule set sees it, so rewriting a 3.0 file changes what it
	says. So the version line decides. A file that names this format is
	returned untouched; one that names an older format, or a caller passing
	from_, gets every rewrite. Anything else leaves those pieces alone where
	these rules read the line cleanly, counted in ambiguous for the caller to
	refuse over. A rewritten file is stamped with the version line, so the
	second run has an answer the first one did not. An older Format line
	becomes that line where it is; a file with none gets it at the end.

	from_ names the format the file was written in, read as upgrade() reads
	it, and the rewrite is that format's step: from 1.0 to 2.0, the 2.x
	rewrite with that format's reads of a quoted name and a selector, and from
	3.0-1f8 to 3.0-a37, that pin's. Without it, a quoted name with a backslash
	pair stays as typed and counts in lost. A name known_format() refuses,
	such as `1.2`, converts nothing and sets bad_from. A format whose steps
	rewrite nothing leaves the file untouched, and so does a pin's when the file's stamp names
	this format whole, which is what a rewrite from a pin names. A stamp naming
	a newer format leaves it untouched too, whatever from_ names."""
	return _migrate_from(text, from_, True)


def migrate_unstamped(text: str, from_: str | None) -> Migration:
	"""migrate() without the version line or the migrated note, for a program
	that writes GEN_BANNER itself, which includes the version line. The next
	run can tell the result is current only once that is written."""
	return _migrate_from(text, from_, False)


def _migrate_from(text: str, from_: str | None, stamp: bool) -> Migration:
	"""migrate's reading of from_, as upgrade's with no mtime, into the step
	the rewrite takes."""
	if from_ is not None and not known_format(from_):
		return Migration(text, unfinished=True, bad_from=True)
	told, fmt = _from_format(text, None, from_)
	step: _Step | None = _Step(_StepKind.V2, v2=_V2Read.EITHER)
	if told:
		step = _step_of(text, from_, fmt)
		if step is None:
			return _convert(text, None, None, True)
	assert step is not None
	if step.kind is _StepKind.PIN and _names_this(read_format_version(text)):
		return _convert(text, None, None, True)
	return _migrate_text(text, told, stamp, False, step, True)


def _majority_eol(text):
	"""The line ending most of the text's lines end with. A tie goes to LF."""
	crlf = text.count("\r\n")
	lf = text.count("\n") - crlf
	return "\r\n" if crlf > lf else "\n"


def _v2_fence_close(line, ch, length):
	"""The fence run of a line that closed a raw block under 1.0 to 2.0,
	which trimmed every White_Space character off its edges, where now only a
	space or a tab comes off. None when it closed nothing then."""
	t = _trim(line)
	return t if len(t) >= length and all(c == ch for c in t) else None


def _v2_raw_body(lines, start, ch, length, v2):
	"""A raw body as 1.0 to 2.0 read it, for the lines after its opening
	fence, which begin at start: a slice for each block copied the rest of the
	file (2026122300393437). Those formats took the indent shared by the body's lines that hold
	more than blanks off each line. 1.x blanked a line of blanks, and 2.0 took
	off what such a line shares with that indent. Now only the closing fence's
	indent comes off. So when a line would read otherwise now, each line that
	holds more than blanks is written as that indent and the text it read
	then, which a second run reads the same, and a line of blanks only where
	it reads otherwise. The rest stay as typed (None). A block that never
	closes stays as typed, since 2.x read it with an error and it is
	unfinished here. migrate's own read, with no format found, keeps them all
	too, since the 2.x dev builds after 2.0 read a body as it reads now, and
	counts a body 1.0 to 2.0 read otherwise as ambiguous."""
	if v2 is _V2Read.EITHER:
		return []
	body = []
	nest = None
	for k in range(start, len(lines)):
		b = lines[k].rstrip("\r")
		if _v2_fence_close(b, ch, length) is not None:
			nest = _leading_ws(b)
			break
		body.append(b)
	if nest is None:
		return []
	common = None
	for b in body:
		if not _trim(b):
			continue
		lead = _leading_ws(b)
		if common is None:
			common = lead
		else:
			k = 0
			while k < len(common) and k < len(lead) and common[k] == lead[k]:
				k += 1
			common = common[:k]
	common = common or ""
	if v2 is _V2Read.FROM_20:
		then = [_strip_common(b, common) for b in body]
	else:
		then = [b[len(common):] if _trim(b) else "" for b in body]
	if all(_strip_common(b, nest) == then[k] for k, b in enumerate(body)):
		return []
	out = []
	for k, b in enumerate(body):
		t = then[k]
		want = nest + t if t else ""
		keep = _strip_common(b, nest) == t if not _trim(b) else b == want
		out.append(None if keep else want)
	return out


def _v2_reads_body_otherwise(lines, start, ch, length):
	"""Whether 1.0, 1.1 or 2.0 read a raw body, for the lines after its
	opening fence, from start on, otherwise than these rules do: with the indent its lines
	shared taken off, or closed on a line only they took as its closing
	fence."""
	for k in range(start, len(lines)):
		b = lines[k].rstrip("\r")
		if _v2_fence_close(b, ch, length) is not None:
			if not _is_fence_close(b, ch, length):
				return True
			break
	return any(
		r is not None
		for v in (_V2Read.FROM_11, _V2Read.FROM_20)
		for r in _v2_raw_body(lines, start, ch, length, v)
	)


class _Pairs:
	"""What the pass before read, for a parse in _v2_fold_scalars() that takes each scalar beside a list of it alone as that list. So a run of them, or one under another, is one pass rather than one each (2026122212024581)."""

	def __init__(self, was):
		# (parent, merge key) -> child, for each list of one and each node with children.
		self.kids: dict[tuple[int, tuple], int] = {}
		for p, nd in enumerate(was.arena):
			for c in nd.children:
				kid = was.arena[c]
				if kid.children or (kid.value.kind == "array" and len(kid.value.els) == 1):
					self.kids.setdefault((p, _merge_key(kid.name, kid.value)), c)
		# A node of this parse, to where its parent was and where it was. Its value changing takes it out.
		self.at: dict[int, tuple[int, int | None]] = {}
		# The line at hand has one plain value.
		self.plain = False
		# The lines read as a list, to its parent, name and text, and what the value is written as.
		self.wrote: dict[int, tuple[int, str, str, str]] = {}
		self.first = 0
		# How many lines that were a list already each list has, and where a folded node went.
		self.lists: dict[int, int] = {}
		self.into: dict[int, int] = {}
		# An index line picked an instance after one of them, or none, which could differ pass by pass.
		self.index = False

	def end(self, n):
		while n in self.into:
			n = self.into[n]
		return n

	def kept(self, doc):
		"""Whether each line read as a list still has one beside it that was a list already. A list can go once the lines under a scalar move, and passes one at a time would have stopped there."""
		if self.index:
			return False
		there = set()
		nodes = [n for n, nd in enumerate(doc.arena) if nd.star_list]
		nodes += [n for n, lines in self.lists.items() if lines > 0]
		for n in nodes:
			nd = doc.arena[self.end(n)]
			if nd.value.kind == "array" and len(nd.value.els) == 1:
				there.add((self.end(nd.parent), nd.name, nd.value.els[0].text))
		return all((self.end(parent), name, text) in there for parent, name, text, _ in self.wrote.values())


def _one_plain(tok):
	"""Whether a line's value is one the fold can write in brackets."""
	return tok.fault is None and tok.sep is not None and tok.array is None and len(tok.elements) == 1


# The first passes read the text alone, so what they settle comes out as it always did. After them each reads what the one before found too. With lines left after the last, those count as lost, and the upgrade writes nothing.
_FOLD_PLAIN = 8
_FOLD_PASSES = 16


def _v2_fold_scalars(text):
	"""1.0 to 3.0-a37 keyed an instance by its strings alone, so `k: x` and a
	list of `x` alone under the same parent were one instance, which a fold made
	where the list closed. A list isn't a scalar now, so they read as 2. Each
	such scalar is written as an array of one, and the text read again, since a
	line of the same scalar that folded into it reads apart then, and the lines
	under it can make a new pair. None when nothing changes, else the text, the
	lines written, and the lines of each such scalar left as it was because its
	line holds a child's value, as `k[x].c: 1` does (2026120111534761), or
	because _FOLD_PASSES ran out."""
	# Only a stacked list or brackets make an array.
	if "-" not in text and "[" not in text:
		return None
	lines = text.split("\n")
	tok = Tokens()
	wrote_at: list[int] = []
	held: set[int] = set()
	was = None
	for turn in range(1, _FOLD_PASSES + 1):
		joined = "\n".join(lines)
		doc = None
		folded: list[tuple[int, str]] = []
		if was is not None and turn > _FOLD_PLAIN:
			parser = _Parser()
			pairs = parser.pairs = _Pairs(was)
			doc = parser.parse(joined, Strictness.Standard)
			if pairs.kept(doc):
				folded = [(line, w[3]) for line, w in pairs.wrote.items()]
			else:
				doc = None
		if doc is None:
			doc = Document.parse(joined)
		arena = doc.arena
		hits = []
		stack = [_ROOT]
		while stack:
			kids = arena[stack.pop()].children
			stack.extend(kids)
			lists = {
				(arena[c].name, arena[c].value.els[0].text)
				for c in kids
				if arena[c].value.kind == "array" and len(arena[c].value.els) == 1
			}
			if not lists:
				continue
			for c in kids:
				nd = arena[c]
				if nd.value.kind == "cell" and nd.line > 0 and (nd.name, nd.value.els[0].text) in lists:
					# A selector line made the instance, and the value on it is a child's.
					if any(arena[k].line == nd.line for k in nd.children):
						held.add(nd.line)
					else:
						hits.append((nd.line, _emit_array(nd.value.els[:1])))
		# The parse read these as written already, so only a hit needs another.
		for at, with_ in folded:
			if _write_folded(lines, at, with_, tok, True):
				wrote_at.append(at)
		again = False
		last = turn == _FOLD_PASSES
		for at, with_ in hits:
			if _write_folded(lines, at, with_, tok, not last):
				again = True
				if last:
					held.add(at)
				else:
					wrote_at.append(at)
		if not again:
			break
		was = doc
	return ("\n".join(lines), wrote_at, sorted(held)) if wrote_at or held else None


def _write_folded(lines, at, with_, tok, write):
	"""Writes with_ as the value of line at, or with write False only says whether it can be."""
	if at < 1 or at > len(lines):
		return False
	line = lines[at - 1]
	bom = "\ufeff" if at == 1 and line.startswith("\ufeff") else ""
	body = line[len(bom):].rstrip("\r")
	indent = _leading_ws(body)
	rest = _trim_wsp_end(body[len(indent):])
	_lex_line(rest, ":", False, _Lex.Current, tok)
	if not _one_plain(tok):
		return False
	if write:
		b = rest.encode("utf-8", "surrogatepass")
		new = b[:tok.value[0]] + with_.encode("utf-8", "surrogatepass") + b[tok.value[1]:]
		lines[at - 1] = bom + indent + new.decode("utf-8", "surrogatepass") + line[len(bom) + len(indent) + len(rest):]
	return True


def _migrate_text(text, from_v2, stamp, beta, step, keep_whole, split_at=None, ambiguous_at=None):
	"""beta takes a file naming this format as 2.x too, which only upgrade()
	asks for, once the caller has said so. step is the one the text's format
	starts with, and says which rules it was written by: a pin's, for a file
	found to be in one of those formats, whatever its Format line says, or
	2.x's. SAME doesn't come here. split_at gets each line after which the old
	rules and these read a raw block apart, in a file known to be old, where the
	lines that follow count as lost, and in a 1.0 to 2.0 file nothing named old, each scalar the rewrite gives a list of it alone, which then counts as lost. ambiguous_at gets the line of each piece counted in ambiguous, in order, each once: for a raw body or a run of lines read apart, the line that opens it."""
	amb_at: list[int] = []
	pin = step.pin if step.kind is _StepKind.PIN else None
	v2 = step.v2 if step.kind is _StepKind.V2 else _V2Read.EITHER
	whole = text
	bom = ""
	if text.startswith("\ufeff"):
		bom = "\ufeff"
		text = text[1:]
	named = _format_line_read(text)
	version = named.value if named.status is Status.Good else None
	# A newer stamp leaves the file alone whatever the step, as _upgrade_at's early return does, so a pin's from can't rewrite it either (2026120414400080).
	if _names_newer(named) or (pin is None and version is not None and (version > FORMAT_MAJOR or (version == FORMAT_MAJOR and not beta))):
		return Migration(whole, current=True)
	st = _Migrating(from_v2 or version is not None or pin is not None, _Lex.V2 if pin is None else _Lex.Pin, pin, v2)
	bracketed = []
	# Where a file that does not say it is 2.x might be a 3.0 one, the lines
	# these rules already refuse are safe to rewrite.
	refused: set[int] = set()
	if not st.from_v2:
		refused = {d.line for d in Document.parse(text).diagnostics() if d.severity is Severity.Error}
	out = [bom]
	tok = Tokens()
	fence = None
	changed = False
	# The output as the parser will read it, for where its raw blocks are.
	now = _RawLines(_Lex.Current)
	split = False
	lines = text.split("\n")
	# A raw body's lines as the format read them, from its opening line on.
	raw_body = iter(())
	for i, line in enumerate(lines):
		if i > 0:
			out.append("\n")
		raw_then = fence is not None
		body = line.rstrip("\r")
		cr = line[len(body):]
		if fence is not None:
			# Only where the current rules read the same block.
			run = None
			if st.v2 is not _V2Read.EITHER and now.fence == fence:
				run = _v2_fence_close(body, fence[0], fence[1])
			then = next(raw_body, None)
			if _is_fence_close(body, fence[0], fence[1]):
				fence = None
				line_out = line
			elif run is not None:
				# A close only 1.0 to 2.0 read goes without the blanks that
				# hid it now.
				fence = None
				line_out = _leading_ws(body) + run + cr
				changed = True
			elif then is not None:
				line_out = then + cr
				changed = True
			else:
				line_out = line
		else:
			indent = _leading_ws(body)
			rest_full = body[len(indent):]
			rest = _trim_wsp_end(rest_full)
			# lost counts lines, and one line can lose several values.
			lost_before = st.lost
			st.bracketed = False
			st.either_way = False
			st.refused_now = i + 1 in refused
			ambiguous_before = st.ambiguous
			migrated, fence = _migrate_line(rest, tok, fence, st)
			st.lost = min(st.lost, lost_before + 1)
			if st.ambiguous > ambiguous_before:
				amb_at.append(i + 1)
			if st.bracketed:
				bracketed.append(i + 1)
			if migrated != rest:
				changed = True
			line_out = indent + migrated + rest_full[len(rest):] + cr
		out.append(line_out)
		# Lines one rule set reads as a raw body and the other as fields are
		# one more thing that reads two ways, counted once per run of them.
		differs = (now.step(line_out) is None) != raw_then
		if differs and not split and not st.from_v2:
			st.ambiguous += 1
			amb_at.append(max(i, 1))
		# Known to be old, a line the old rules refused stays as typed, and
		# where that opens or closes a block they didn't, the lines after it
		# read as another value (2026112913584407). A 1.0 to 2.0 file found
		# by its mtime is known to be old here too (2026112919212852).
		if differs and (st.from_v2 or st.v2 is not _V2Read.EITHER):
			st.lost += 1
			if not split and split_at is not None and split_at[-1:] != [i]:
				split_at.append(i)
		split = differs
		# Where the line opens a block under 3.0-a37 and not under the pins
		# before it, and nothing said which, it reads apart under one of them
		# whatever the current rules read.
		if st.either_way:
			st.either_way = False
			st.lost += 1
			if split_at is not None:
				split_at.append(i + 1)
		# A body is written to read as it did only where the current rules
		# open the same block on the same line.
		if fence is not None and not raw_then and now.fence == fence:
			raw_body = iter(_v2_raw_body(lines, i + 1, fence[0], fence[1], st.v2))
			# A file that may be 3.0 keeps the body as typed, and one 1.0 to
			# 2.0 read otherwise reads two ways.
			if (
				st.v2 is _V2Read.EITHER
				and not st.from_v2
				and _v2_reads_body_otherwise(lines, i + 1, fence[0], fence[1])
			):
				st.ambiguous += 1
				amb_at.append(i + 1)
	# A scalar written as an array to fold as it did is E028 too where it heads lines of its own.
	if st.from_v2:
		folded = _v2_fold_scalars("".join(out))
		if folded is not None:
			out = [folded[0]]
			# It can put back what the line's own rewrite took off.
			changed = folded[0] != whole
			bracketed.extend(folded[1])
			# A scalar the fold can't write was one instance with its list then and is 2 now, so its line is named and counted lost, and the upgrade writes nothing, since the fresh text can load clean (2026120111534761).
			st.lost += len(folded[2])
			if split_at is not None and folded[2]:
				split_at[:] = sorted(set(split_at) | set(folded[2]))
	elif st.v2 is not _V2Read.EITHER:
		# Found to be 1.0 to 2.0 with nothing that says so, a scalar beside a list of it that the rewrite made, as of a `*` list, was one instance then and is 2 now. The fold is left to a caller that names the format (2026112008173368), so the scalar's line is named and counted lost, and the upgrade writes nothing (2026112914012958). A pair the input already has was 2 then too, since those rules refused its `- ` line, so it stays.
		folded = _v2_fold_scalars("".join(out))
		if folded is not None:
			had = _v2_fold_scalars(text)
			had_at = set(had[1]) | set(had[2]) if had is not None else set()
			for line in folded[1] + folded[2]:
				if line not in had_at:
					st.lost += 1
					if split_at is not None:
						split_at.append(line)
			if split_at is not None:
				split_at[:] = sorted(set(split_at))
	# A field beside a `- ` item under one parent is E001 now and binds nothing, and so is one indented under the item, or reaching the items through an index, as `srv(0).tls` (2026120110525687). Every format before 3.0-9ef refused a `- ` line and read the fields beside it, and read the fields beside a `*` item, which the rewrite makes a `- ` one. So in a file known to be old, each such field line counts lost and is named, and the upgrade writes nothing, as with `from`, whose own check names them (2026113008502166). One that may be 3.0 counts only the lines the rewrite gave the E001.
	beside = _fields_beside_items("".join(out))
	if beside:
		had = set(_fields_beside_items(text)) if not st.from_v2 and st.v2 is _V2Read.EITHER else set()
		for line in beside:
			if line in had:
				continue
			st.lost += 1
			if split_at is not None and not from_v2:
				split_at.append(line)
		if split_at is not None:
			split_at[:] = sorted(set(split_at))
	# An index line that counted 2 equal instances as 2, or a line between them, reads otherwise now, so it counts lost and is named, and the upgrade writes nothing (2026122212024657). The text can load clean.
	apart = _folds_apart("".join(out))
	if apart:
		# One that may be 3.0 counts only what the rewrite gave.
		had = set(_folds_apart(text)) if not st.from_v2 and st.v2 is _V2Read.EITHER else set()
		for line in apart:
			if line in had:
				continue
			st.lost += 1
			if split_at is not None:
				split_at.append(line)
		if split_at is not None:
			split_at[:] = sorted(set(split_at))
	# 2.x let a comma list head lines of its own, and nothing spells that
	# now: in brackets it is E028, and as one string it reads as another
	# value.
	if bracketed:
		heads = set(bracketed)
		st.lost += sum(1 for d in Document.parse("".join(out)).diagnostics() if d.code == "E028" and d.line in heads)
	if ambiguous_at is not None:
		ambiguous_at[:] = sorted(set(amb_at))
	# Stamping a file whose ambiguous pieces were left alone would claim a
	# migration that did not finish, and the next run would then skip it. A
	# document that never closes its raw block has nowhere to put the line
	# either, under either rule set: appended, it would be another line of the
	# block's content. The lines end the way most of the file's do. An older
	# Format line becomes this one where it is, so the file names one format.
	unfinished = st.ambiguous > 0 or fence is not None or now.fence is not None
	# Told the file is 2.x, only a comma inside a pair is left for a look,
	# and the rest rewritten without a stamp would be rewritten again on the
	# next run. So nothing is. A load reads the rest converted.
	if keep_whole and st.from_v2 and st.ambiguous > 0:
		return Migration(whole, ambiguous=st.ambiguous, lost=st.lost, unfinished=True)
	if stamp and not unfinished:
		eol = _majority_eol(text)
		s = "".join(out)
		restamped = _restamp(s, named.line) if version is not None else None
		add_format = restamped is None
		if restamped is not None:
			s = restamped
			out = [s]
		if (add_format or changed) and s and not s.endswith("\n"):
			out.append(eol)
		if add_format:
			out.append(FORMAT_LINE)
			out.append(eol)
		# The note names 2.x, so a pin's rewrite goes without it.
		if changed and pin is None:
			out.append(MIGRATED_LINE)
			out.append(eol)
	return Migration("".join(out), ambiguous=st.ambiguous, lost=st.lost, unfinished=unfinished)


def _fields_beside_items(text):
	"""The field lines the text's parse gives E001, in order. That code is only for a field line where a parent holds `- ` items, whatever its column or path."""
	if "-" not in text:
		return []
	return sorted({d.line for d in Document.parse(text).diagnostics() if d.code == "E001"})


def _folds_apart(text):
	"""The lines that read otherwise now that 2 equal blocks or lists of one name are one instance from the line that makes them equal. 1.1 to 3.0-a37 joined them at the end of the parse, and 1.0 never did, so an index on a line before that counted both, and a line between put its fields ahead of the second one's."""
	# A fence or a stacked list under its field's line is what joins late.
	if "~~~" not in text and "```" not in text and "-" not in text:
		return []
	parser = _Parser()
	parser.late = True
	then = parser.parse(text, Strictness.Standard)
	if not parser.late_twins:
		return []
	now = Document.parse(text)

	def by_name(doc, n):
		# By name, since the order of 2 names is nothing a read sees.
		names: dict[str, list[int]] = {}
		for c in doc.arena[n].children:
			names.setdefault(doc.arena[c].name, []).append(c)
		return names

	at = set()
	todo = [(_ROOT, _ROOT)]
	while todo:
		a, b = todo.pop()
		was, now_has = by_name(then, a), by_name(now, b)
		for name in was.keys() | now_has.keys():
			olds, news = was.get(name, []), now_has.get(name, [])
			for k in range(max(len(olds), len(news))):
				w = then.arena[olds[k]] if k < len(olds) else None
				n = now.arena[news[k]] if k < len(news) else None
				if w is not None and n is not None and _merge_key(name, w.value) == _merge_key(name, n.value):
					todo.append((olds[k], news[k]))
					continue
				# The first of a name says it.
				first = w or n
				if first is not None:
					at.add(first.line)
				break
	return sorted(at)


class Upgrade:
	"""What upgrade() made of a document, and upgrade_file() of a file.

	text: the fresh file's text, or the input when current, ambiguous or
	errors_left. current: the input loads with no error under these rules
	and, with from_, migrates to the same text and names no older format,
	or its stamp names this format whole, so it is left as it is. A file
	stamped beta1's `Format 3` is current when find_format() finds it to be
	3.0-9ef or later, unless from_ names an older format and it loads with
	an error.
	format: the format the input was written for, which goes
	in the backup's name: what its Format line names,
	else 2. ambiguous: as Migration.ambiguous; nonzero means the text reads
	two ways and nothing is written. lost: lines and values of the input the
	fresh text does not carry over, the ones 2.x bound that nothing binds now
	and the ones the load of the migrated text drops. The backup still has
	them. diagnostics: what loading the input found, which is why it needed
	the upgrade unless it loaded clean and from_ said it reads otherwise;
	empty when current. backup: where upgrade_file() put the original; empty
	from upgrade(), and when nothing was written. errors_left: with from_, the
	input's lines still in error once converted, and with from_ or without, a
	line the old format refused, where these rules open or close a raw block
	on it and that format didn't, or the other way, alone, and without from_ or a Format line, in a file found to be 1.0 to 2.0, a scalar's line where the rewrite gives it a list of it alone under the same parent, as a `*` list of `x` beside `k: x`, since those formats read the 2 as one instance, and in a file found to be older than 3.0-9ef, with or without from_, an index line that counted 2 equal blocks or lists as 2, which are one from the line that makes them equal now, and a field line beside a `- ` item under one parent that these rules give E001 and that format read, as `c: 1` after `* a`, and in a file found to be 3.0-9ef, every line these rules give E001, since 3.0-9ef kept its field, as `srv(0).tls: on` after `- web`; nonempty means nothing is
	written and text is the input, since the next run with from_ would take
	the fresh text for that format again. bad_from: from_ names no format
	known_format() takes, such as `1.2` or `2.0.0`, so nothing was converted
	and text is the input; current is False, since nothing said the file
	needs nothing."""

	__slots__ = ("text", "current", "format", "ambiguous", "lost", "diagnostics", "backup", "errors_left", "bad_from")

	def __init__(self, text: str, current: bool, format: int) -> None:
		self.text = text
		self.current = current
		self.format = format
		self.ambiguous = 0
		self.lost = 0
		self.diagnostics: list[Diagnostic] = []
		self.backup = ""
		self.errors_left: list[int] = []
		self.bad_from = False


def upgrade(text: str, from_: str | None, banner: bool) -> Upgrade:
	"""A config file written for an older format, made over for this one: the
	input run through migrate_unstamped(), then saved keeping its lines, so
	each line, blank ones included, stays where it was. With banner, the info
	block `init` writes goes at the end in place of an old one there. Without,
	an old one comes off as set_banner(False) takes it, and the text ends with
	the stamp every save writes. Where the lines
	can't be kept, or keeping them keeps an error, it is written the way `fmt`
	writes it. A whole block above the first field stays, so a file with its block
	at the top comes out with 2, both naming this format. This and a save with
	SaveOptions.banner are the library calls that write the block. A file whose
	stamp names this format whole comes back
	current and untouched, and so does one that loads with no error under these
	rules, since a program calling this on every start must never rewrite a good
	file. from_ names the format the file was written in, by a name in
	FORMAT_NAMES or a major alone, read as a stamp naming it would be, in place
	of the file's stamp and what find_format() reads off it. `from` is a
	keyword, hence the underscore. A name known_format() refuses, such as
	`1.2`, a newer format's or a pin no row has, converts nothing and sets
	bad_from. A stamp naming a newer format leaves the file alone. With a
	2.x or older format, a file that loads clean is still made over when
	migrate would change it, as it would `p: a,b`, an array
	under 2.x and one string now. One it would not change that names an older
	format gets this format on that Format line, and nothing else. A file
	naming this major that loads with an error is taken as that format, as
	with a beta of 3.0 that wrote 2.x lines, and one that loads clean is left
	alone. With a pin, a file that loads clean is made over too, unless its
	stamp names this format whole, which is what the made-over file names.
	With from_, any file is made over only when the fresh text loads clean;
	when it wouldn't, errors_left names the lines still in error. Pass from_
	only for a file known to be old, never on every start: a file this format
	wrote that picks up an error later would be read by the old rules too.

	Without from_, the file's format is find_format()'s, from the text alone,
	and only a format whose steps to this one rewrite anything gets made over:
	one from 3.0-9ef on is current, its errors kept as typed, as a load with
	migrate keeps them, but for an E001 line in one from 3.0-9ef, which errors_left names. One from 3.0-1f8 to 3.0-a37 goes through that format's
	step rather than migrate_unstamped(), and is made over even when it loads
	clean, since `"x\\ty"` loads clean now and held a tab then. One from 1.0
	to 2.0 goes through the 2.x rewrite with that format's reads of a quoted
	name and a selector. A file stamped
	beta1's `Format 3` or a pin is read the same way, and the made-over file's
	Format line names this format whole.
	upgrade_dated() takes the file's mtime too."""
	return upgrade_dated(text, None, from_, banner)


# E031's message, on a load with migrate.
_READS_2_WAYS = "the line reads one way under the format the file was written in and another under these rules, so it was kept as typed; upgrade with --from, or an edit of the line, settles it"


def upgrade_dated(text: str, mtime: float | None, from_: str | None, banner: bool) -> Upgrade:
	"""upgrade(), with mtime for find_format(): the file's, in Unix seconds, or
	None for text from no file. upgrade_file() passes the file's."""
	return _upgrade_at(text, mtime, from_, banner, None)


def _upgrade_at(text: str, mtime: float | None, from_: str | None, banner: bool, ambiguous_at: list[int] | None) -> Upgrade:
	"""upgrade_dated(), and ambiguous_at gets the line of each piece its ambiguous counts, empty when that is 0."""
	named = read_format_version(text)
	version = named.value if named.status is Status.Good else None
	up = Upgrade(text, True, version if version is not None else 2)
	if from_ is not None and not known_format(from_):
		up.current = False
		up.bad_from = True
		return up
	if _names_newer(named):
		return up
	# The load's step table, in its upgrade form, so a format whose run is
	# all SAME has nothing to do. beta1's `Format 3` names only a major, so
	# find_format reads it as the load does, with the mtime and the tells.
	told, fmt = _from_format(text, mtime, from_)
	if not told:
		fmt = find_format(text, mtime)
	step = _step_of(text, from_, fmt)
	if step is None or step.kind is _StepKind.SAME:
		kept = _kept_by_9ef(text, fmt)
		if kept:
			up.current = False
			up.diagnostics = Document.parse(text).diagnostics()
			up.errors_left = kept
		return up
	pin = step.pin if step.kind is _StepKind.PIN else None
	before = Document.parse(text)
	clean = before.error_count() == 0
	# A beta of 3.0 wrote this format's line too, so only the caller can say
	# a 2.x build wrote the file. One that loads clean is what an upgrade
	# leaves, so a second run over its output leaves it alone. A file found
	# to be from 3.0-1f8 to 3.0-a37 can load clean and still read otherwise,
	# as `"x\ty"` does, so it is made over as the load makes it over. One
	# stamped this format whole is what a told upgrade writes, so a second
	# run over it with the same from_ leaves it alone.
	if clean and ((pin is None and (not told or version == FORMAT_MAJOR)) or (told and _names_this(named))):
		# But a line 1.0 to 2.0 refused, which opens a raw block now and
		# opened none then, still turns the lines after it into a body. The
		# line is named, as with from_ (2026112919212852).
		if pin is None and not told:
			split_at0: list[int] = []
			_migrate_text(text, False, False, True, step, False, split_at0)
			if split_at0:
				up.current = False
				up.diagnostics = before.diagnostics()
				up.errors_left = split_at0
		return up
	split_at: list[int] = []
	m = _migrate_text(text, told, False, True, step, False, split_at, ambiguous_at)
	# A line the old rules refused, kept as typed, where these rules open or
	# close a raw block on it and those didn't, or the other way, turns the
	# lines after it into another value. Nothing is written, with or without
	# from, clean or not, and the line is named, since a canonical form that
	# closes the block can still load clean (2026112913584407).
	if m.ambiguous == 0 and split_at:
		up.current = False
		up.diagnostics = before.diagnostics()
		up.errors_left = split_at
		return up
	# A 2.x file can load clean and still read differently now, as `a,b`
	# does. One migrate leaves as it was has nothing to do, but an older
	# Format line, which would keep the load's H007 hint, becomes this one.
	# One it left for a look isn't done.
	if clean and m.text == text and m.ambiguous == 0:
		restamped = (
			_restamp(text, named.line) if version is not None and version < FORMAT_MAJOR else None
		)
		if restamped is not None:
			up.current = False
			up.diagnostics = before.diagnostics()
			up.text = restamped
		return up
	up.current = False
	up.diagnostics = before.diagnostics()
	up.ambiguous = m.ambiguous
	if m.ambiguous != 0:
		return up
	fresh = Document.parse(m.text)
	fresh._keep_source(m.text)
	lost = m.lost + fresh.lost_count()
	# migrate keeps every line where it was, so these are the input's.
	left = _error_lines(fresh.diagnostics())
	# Only 2.x's block is in `#` comments.
	fresh._swap_banner(banner, pin is None)
	made = _upgrade_text(fresh, banner)
	# The block names this format, but a beta1 `Format 3` line above it is
	# the one read, and would send the next run to find_format again, so it
	# names this format too, as the stamp a save without the block writes.
	read = read_format_version(made)
	if read.status is Status.Good and not _names_this(read) and not _names_newer(read):
		made = _restamp(made, read.line) or made
	# With from_ it goes only when that leaves it loading clean, or the next
	# run with it would read the result by the old rules again
	# (2026101515372401). Without, a line in error stays as typed, as on load.
	if told:
		check = Document.parse(made)
		if check.error_count() != 0:
			# Empty only if a clean text formats to one with an error, and then
			# the fresh text's own lines are better than none.
			up.errors_left = left or _error_lines(check.diagnostics())
			return up
	up.lost = lost
	up.text = made
	return up


def _upgrade_text(fresh: Document, banner: bool) -> str:
	"""The fresh file's text, saved the way `set` saves, so each line of the
	input is on the same line here, blank ones included (2026102620591101).
	Where the lines can't be kept, or keeping them keeps an error the
	canonical form repairs, such as a missing colon, it is the canonical
	form. Without the info block, whose Format line names this format, both
	get the stamp a save writes."""
	if banner:
		canonical = fresh._canonical_text()
		kept, ok = fresh._keep_lines_text()
	else:
		canonical = fresh.to_canonical()
		kept, ok = fresh._keep_lines_stamped()
	if ok and Document.parse(kept).error_count() <= Document.parse(canonical).error_count():
		return kept
	return canonical


def unconverted_line(text: str, mtime: float | None = None) -> int | None:
	"""The first line of text, read from a file with mtime in Unix seconds, that was written for an older format and reads differently in this one, so a save that stamps the file as this format without converting it would change what it says. Only a file whose stamp or mtime rules this format out counts as older here, as the first 2 of find_format()'s steps do, so a file with no stamp and a recent mtime, whose tells alone point at an older format, has none. None too when upgrade_dated without from_ leaves the text as it is, or changes only its stamp, block or layout. That covers a file found to be 3.0-9ef or later with no line it names, and a 1.x or 2.0 file that loads clean. A line errors_left names is the answer, else the first line the load with migrate rewrites. A text that reads 2 ways names the first line the conversion with its format given as from_ rewrites, or line 1. A save of a document loaded from such a file raises SaveOldFormat, as to_text_keep_lines does, and `shcl` refuses its --write (2026120215010501)."""
	# The tells alone don't make a file older: one typed today with a slip is this format's.
	stamp = read_format_version(text)
	by_stamp = _named_formats(stamp.raw or "") if stamp.status is Status.Good else 0
	if _names_newer(stamp) or _dated_formats(mtime, by_stamp) >> (len(_FORMAT_DAYS) - 1):
		return None
	up = upgrade_dated(text, mtime, None, False)
	if up.current or up.bad_from:
		return None
	if up.errors_left:
		return up.errors_left[0]
	fmt = find_format(text, mtime)
	at = _first_line_apart(text, _convert(text, None, fmt, False).text)
	if at or not up.ambiguous:
		return at
	return _first_line_apart(text, _convert(text, fmt, fmt, True).text) or 1


def _first_line_apart(a: str, b: str) -> int | None:
	"""The first line, counted from 1, where 2 texts with the same lines in the same places differ, line ends aside. The Format line or stamp read_format_version finds in each is skipped, since a save rewrites it anyway. Any other line that looks like one, as in a raw body, is a value no save rewrites, so it counts (2026120415341996)."""
	apart = _lines_apart(a, b, True)
	return apart[0] if apart else None


def _lines_apart(a: str, b: str, first: bool) -> list[int]:
	"""_first_line_apart for every such line in order, or only the first with first."""
	sa, sb = read_format_version(a).line, read_format_version(b).line
	al = a.removeprefix("\ufeff").split("\n")
	bl = b.removeprefix("\ufeff").split("\n")
	apart: list[int] = []
	for i in range(max(len(al), len(bl))):
		if i < len(al) and i < len(bl):
			x, y = al[i].rstrip("\r"), bl[i].rstrip("\r")
			differ = x != y and not (i + 1 == sa and i + 1 == sb)
		else:
			x = (al[i] if i < len(al) else bl[i]).rstrip("\r")
			differ = bool(x) and i + 1 != (sa if i < len(al) else sb)
		if differ:
			apart.append(i + 1)
			if first:
				break
	return apart


def _kept_by_stamp(text: str, mtime: float | None, from_: str | None) -> list[int]:
	"""With a from_ before this major, the lines of a file whose stamp names this major, as `3.0`, a pin or beta1's `Format 3`, that the upgrade with the same from_ rewrites, or refuses over as reading 2 ways or splitting a raw block, where the load with migrate reads the file as it is, since the stamp says it was converted. Only a file that loads with an error has any, as the upgrade leaves a clean one. A load with migrate gives each an E031 and counts it lost, and the save refuses (2026120116172612)."""
	if from_ is None or not known_format(from_):
		return []
	named = read_format_version(text)
	if named.status is not Status.Good or named.value != FORMAT_MAJOR or _names_newer(named):
		return []
	_, fmt = _from_format(text, mtime, from_)
	step = _step_of(text, from_, fmt)
	if step is None or step.kind is not _StepKind.V2 or Document.parse(text).error_count() == 0:
		return []
	split_at: list[int] = []
	ambiguous_at: list[int] = []
	m = _migrate_text(text, True, False, True, step, False, split_at, ambiguous_at)
	return sorted(set(_lines_apart(text, m.text, False)) | set(split_at) | set(ambiguous_at))


def _error_lines(diags: list[Diagnostic]) -> list[int]:
	"""The lines with an error on them, in order, each once."""
	return sorted({d.line for d in diags if d.severity is Severity.Error})


def _splice(s, edits):
	"""Apply edits, each (start, end, replacement) in bytes, to the line's
	bytes."""
	out = []
	at = 0
	for start, end, with_ in sorted(edits, key=lambda e: e[0]):
		out.append(s[at:start])
		out.append(with_)
		at = end
	out.append(s[at:])
	return b"".join(out)


def _reads_same(spelling, quoted, logical):
	"""True when the current tokenizer reads this spelling as one whole piece,
	quoted the same way, with exactly this text, so nothing has to change."""
	tok = Tokens()
	tokenize_value(spelling, 0, Rules.Current, tok)
	if len(tok.elements) != 1 or tok.value != (0, len(tok.src)):
		return False
	p = tok.elements[0]
	return (
		(p.quote is Quote.Single or p.quote is Quote.Double) == quoted
		and _piece_fault(p, tok.src, _BARE_VALUE) is None
		and _piece_text(p, tok.src) == logical
	)


def _migrate_spelling(logical, bare):
	"""How a changed piece is written: the way the writer writes its text, so
	it reads back as that text. The text is the one 2.x read (_v2_text)."""
	if bare and not _needs_quotes(logical):
		return logical
	return _quote_text(logical)


def _v2_text(raw):
	r"""The text 2.x read for a piece as written: `\t`, `\n`, `\\`, `\"` and
	`\'` resolved, in a value, an element and a selector body, bare or quoted.
	Any other backslash stays, and so does one at the end."""
	out = []
	it = iter(raw)
	for c in it:
		if c != "\\":
			out.append(c)
			continue
		nxt = next(it, None)
		if nxt == "t":
			out.append("\t")
		elif nxt == "n":
			out.append("\n")
		elif nxt in ("\\", '"', "'"):
			out.append(nxt)
		elif nxt is not None:
			out.append("\\" + nxt)
		else:
			out.append("\\")
	return "".join(out)


def _old_text(raw, quote, st):
	"""The text the old rules read for a piece as written, quoted as quote
	says: _v2_text under 2.x, and under the rules of 3.0-1f8 to 3.0-a37 the
	escapes in double quotes only."""
	if st.rules is _Lex.Pin:
		if quote is Quote.Double:
			return _pin_escapes(raw, st.pin >= _Pin.FROM_B10)
		return raw
	return _v2_text(raw)


def _pin_escapes(raw, codepoints):
	r"""What 3.0-1f8 to 3.0-a37 read in double quotes: `\t`, `\n`, `\\`, `\"`
	and `\'` resolved, and with codepoints, from 3.0-b10, `\u` with 4 hex
	digits and `\U` with 8. Any other backslash stays."""
	out = []
	i = 0
	n = len(raw)
	while i < n:
		c = raw[i]
		i += 1
		if c != "\\":
			out.append(c)
			continue
		if i >= n:
			out.append("\\")
			break
		nxt = raw[i]
		i += 1
		if nxt == "t":
			out.append("\t")
		elif nxt == "n":
			out.append("\n")
		elif nxt in ("\\", '"', "'"):
			out.append(nxt)
		elif nxt in ("u", "U") and codepoints and (cp := _pin_codepoint(nxt, raw[i:])) is not None:
			out.append(cp[0])
			i += cp[1]
		else:
			out.append("\\" + nxt)
	return "".join(out)


_HEX_DIGITS = frozenset("0123456789abcdefABCDEF")


def _pin_codepoint(kind, after):
	r"""The character a `\u` or `\U` escape names under 3.0-b10 to 3.0-a37, and
	how many hex digits it takes: 4 after `u`, 8 after `U`. None for a short
	run, a surrogate or a value past U+10FFFF."""
	n = 4 if kind == "u" else 8
	digits = after[:n]
	if len(digits) != n or any(c not in _HEX_DIGITS for c in digits):
		return None
	v = int(digits, 16)
	if v > 0x10FFFF or 0xD800 <= v <= 0xDFFF:
		return None
	return chr(v), n


def _pin_bad_quoted(raw, value, pin):
	r"""True when the pin refused this double-quoted text: from 3.0-b10 a
	backslash pair it didn't know (E023), and from 3.0-f8e, in a value, `\t`
	or `\n` in text that starts like a Windows path, a drive or a share
	(E024)."""
	if pin is _Pin.FROM_30D:
		return False
	tab = False
	i = 0
	n = len(raw)
	while i < n:
		c = raw[i]
		i += 1
		if c != "\\":
			continue
		nxt = raw[i] if i < n else None
		i += 1
		if nxt in ("t", "n"):
			tab = True
		elif nxt in ("u", "U"):
			cp = _pin_codepoint(nxt, raw[i:])
			if cp is None:
				return True
			i += cp[1]
		elif nxt not in ("\\", '"', "'"):
			return True
	drive = len(raw) >= 3 and ("a" <= raw[0] <= "z" or "A" <= raw[0] <= "Z") and raw[1] == ":" and raw[2] == "\\"
	return pin >= _Pin.FROM_F8E and value and tab and (drive or raw.startswith("\\\\"))


def _old_refused(s, tok, item, st):
	"""True when the old rules refused a line, as tokenized by them, so it has
	no reading to keep and stays as typed. Only the rules of 3.0-1f8 to 3.0-a37
	are asked: a quote that never closes as a piece's last character (E017), a
	`[` first after the separator (E019), and from 3.0-b10 a bad escape in
	double quotes. The 2.x rewrite judges its lines itself."""
	if st.rules is not _Lex.Pin:
		return False

	def quoted(p, value):
		if p.quote is Quote.Open:
			return True
		return p.quote is Quote.Double and _pin_bad_quoted(s[p.start:p.end].decode("utf-8", "surrogatepass"), value, st.pin)

	if any(quoted(seg.name, False) or (seg.selector is not None and quoted(seg.selector, False)) for seg in tok.segments):
		return True
	if tok.sep is None and not item:
		return False
	# A raw block's info string is not escape text.
	fenced = not item and _fence_open(s[tok.value[0]:].decode("utf-8", "surrogatepass")) is not None
	first = tok.elements[0] if tok.elements else None
	bracket = not item and first is not None and first.quote is Quote.None_ and first.end > first.start and s[first.start] == _B_LBRACKET
	return bracket or (not fenced and any(quoted(p, True) for p in tok.elements))


def _v2_bracket_array(body, rules):
	"""True when the old rules read this bare `[...]` body as the JSON-habit
	array rather than a discriminator: more than one element, where under 2.x
	a comma behind a backslash was not one."""
	tok = Tokens()
	_lex_value(body, 0, rules, tok)
	return len(tok.elements) > 1


def _value_edits(s, tok, edits, st):
	r"""The re-spellings a value's pieces need. Each piece is cut the 2.x way
	(a backslash shields the next character, an open quote is kept whole, a
	quote at both ends makes it quoted) and rewritten only where the current
	rules would read it as other text than 2.x did. 2.x resolved a backslash
	pair, so `"C:\\new"` is written `"C:\new"` and `C:\temp` gets the tab
	escape."""
	for p in tok.elements:
		raw = s[p.start:p.end].decode("utf-8", "surrogatepass")
		quoted = p.quote is Quote.Single or p.quote is Quote.Double
		if quoted:
			a, b = p.start - 1, p.end + 1
		else:
			a, b = p.start, p.end
		if st.rules is _Lex.V2:
			_v2_edge_edits(s, a, b, edits)
		# A comma or a `#` in a bare piece sat inside a quote 2.0 paired.
		if (
			p.quote is Quote.None_
			and "\\" not in raw
			and "," not in raw
			and "#" not in raw
			and _ESCAPE_MARK not in raw
			and raw
			and _bare_trouble(raw, _BARE_VALUE) is None
		):
			continue
		logical = _old_text(raw, p.quote, st)
		if _reads_same(s[a:b].decode("utf-8", "surrogatepass"), quoted, logical):
			continue
		spelling = _migrate_spelling(logical, not (quoted or p.quote is Quote.Open))
		edits.append((a, b, spelling.encode("utf-8", "surrogatepass")))


def _v2_edge_edits(s, a, b, edits):
	"""2.x trimmed a blank the current rules keep, such as a no-break space or
	a vertical tab, at a piece's edges. A run of blanks on either side of the
	piece from a to b that holds one becomes a space, or nothing at the end of
	the line."""
	before = s[:a].decode("utf-8", "surrogatepass")
	i = len(before)
	while i > 0 and _white_space(before[i - 1]):
		i -= 1
	run = before[i:]
	if any(c not in _WSP for c in run):
		edits.append((a - len(run.encode("utf-8", "surrogatepass")), a, b"" if a == len(s) else b" "))
	after = s[b:].decode("utf-8", "surrogatepass")
	j = 0
	while j < len(after) and _white_space(after[j]):
		j += 1
	run = after[:j]
	if any(c not in _WSP for c in run):
		edits.append((b, b + len(run.encode("utf-8", "surrogatepass")), b"" if j == len(after) else b" "))


def _v2_array_text(s, tok, st):
	"""A 2.x value with a comma in brackets, since 2.x read every comma as an
	array. Its empty elements go, as 2.x dropped them. Each element is written
	the way the writer writes one inside `[]`, unless its quoted spelling
	already reads the same."""
	out = ["["]
	for p in tok.elements:
		if p.quote is Quote.None_ and p.end <= p.start:
			continue
		if len(out) > 1:
			out.append(", ")
		out.append(_v2_element_text(s, p, st))
	out.append("]")
	return "".join(out)


_PAIR_OPEN = {ord("("): 1, ord("["): 2, ord("{"): 3}
_PAIR_SHUT = {ord(")"): 1, ord("]"): 2, ord("}"): 3}


def _v2_split_cuts_pair(s, tok):
	"""True when a 2.x comma list's commas cut a backtick pair, or a paren,
	bracket or brace pair, in 2, as in `` `select a, b` `` or `sma(close, 10)`.
	Only bare elements count, and a quoted one between keeps the pair open."""
	# The element each open mark sits in.
	tick = -1
	opened: list = []
	for k, p in enumerate(tok.elements):
		if p.quote is not Quote.None_:
			continue
		for b in s[p.start : p.end]:
			if b == 0x60:
				if tick < 0:
					tick = k
				elif tick < k:
					return True
				else:
					tick = -1
			elif b in _PAIR_OPEN:
				opened.append((_PAIR_OPEN[b], k))
			elif b in _PAIR_SHUT and opened and opened[-1][0] == _PAIR_SHUT[b]:
				if opened[-1][1] < k:
					return True
				opened.pop()
	return False


def _v2_lone_backslash(s, p, st):
	"""True for a 2.x item that ends in a lone backslash with a blank and a comma after it. Bare, 2.x would read `a\\,` as an escaped comma, so it goes in quotes."""
	raw = s[p.start:p.end]
	run = len(raw) - len(raw.rstrip(b"\\"))
	after = _skip_blank(s, p.end, _Lex.V2)
	return st.rules is _Lex.V2 and run % 2 == 1 and s[after:after + 1] == b","


def _v2_element_text(s, p, st):
	"""One 2.x element, as the text 2.x read, the way the writer writes it, unless its quoted spelling already reads the same."""
	logical = _old_text(s[p.start:p.end].decode("utf-8", "surrogatepass"), p.quote, st)
	quoted = p.quote is Quote.Single or p.quote is Quote.Double
	if quoted and _reads_same(s[p.start - 1:p.end + 1].decode("utf-8", "surrogatepass"), True, logical):
		return s[p.start - 1:p.end + 1].decode("utf-8", "surrogatepass")
	if p.quote is Quote.None_ and not _needs_quotes(logical) and not _v2_lone_backslash(s, p, st):
		return logical
	return _quote_text(logical)


def _reads_clean_now(text, from_):
	"""True when the current rules read a value with no fault, as one piece:
	then `a,b` is a string now and was an array under 2.x."""
	tok = Tokens()
	tokenize_value(text, from_, Rules.Current, tok)
	return tok.array is None and len(tok.elements) == 1 and _value_fault(tok, tok.src) is None


def _quoted_name_now(spelled):
	"""The name a quoted field name, quotes included, reads as under the
	current rules, or None when it does not read as one clean name."""
	line = spelled + ":"
	tok = Tokens()
	tokenize(line, ":", False, Rules.Current, tok)
	if tok.fault is not None or tok.misspelled is not None or len(tok.segments) != 1:
		return None
	seg = tok.segments[0]
	if seg.selector is not None or not (seg.name.quote is Quote.Single or seg.name.quote is Quote.Double):
		return None
	name, _ = _resolve_marks(tok.src[seg.name.start:seg.name.end].decode("utf-8", "surrogatepass"))
	return name


def _migrate_line(rest, tok, fence, st):
	"""One line's content after its indent, rewritten. Returns the text and
	the fence a raw block it opened is closed by (None when it opened none)."""
	if not rest or rest.startswith("#"):
		return rest, fence
	# A child-indent fence: 2.x read the info string to the end of the line.
	fo = _fence_open(rest)
	if fo is not None:
		return rest, (fo[0], fo[1])
	edits: list = []
	s = rest.encode("utf-8", "surrogatepass")
	if rest.startswith("*") and len(s) > 1 and _is_wsp_byte(s[1]):
		_lex_value(rest, 1, st.rules, tok)
		if _old_refused(s, tok, True, st):
			return rest, fence
		edits.append((0, 1, b"-"))
		# A bare comma was refused (E010), so there is nothing to convert.
		# A value's rules are an item's, and stricter about a colon, so
		# what reads clean as one reads clean as the other.
		if len(tok.elements) == 1:
			_value_edits(s, tok, edits, st)
	else:
		_lex_line(rest, ":", False, st.rules, tok)
		# 3.0-a37 let a line that doesn't tokenize take a fence after its
		# colon, as the current rules do, and the older pins didn't. A `- `
		# line was a field line then, and is an item now, which takes none
		# (2026112919211598).
		if tok.fault is not None and st.rules is _Lex.Pin and st.pin >= _Pin.FROM_A37:
			lf = _line_fence(tok)
			if lf is not None:
				fence = (lf[0], lf[1])
				st.either_way = st.pin is _Pin.FROM_F8E_OR_A37
		if tok.fault is not None or _old_refused(s, tok, False, st):
			return rest, fence
		# A quote in the name half moved the comment for 1.0 to 2.0, and not
		# for the 2.x builds after them, so a file that doesn't say which it
		# was written for reads 2 ways.
		if tok.sep is not None and st.rules is _Lex.V2 and not st.from_v2 and _v2_quotes(s, 0, tok.sep, None)[0] is not None:
			plain = Tokens()
			_lex_value(rest, tok.sep + 1, _Lex.V2, plain)
			if plain.elements != tok.elements or plain.comment != tok.comment:
				st.ambiguous += 1
				return rest, fence
		last = len(tok.segments) - 1
		# A selector in brackets is E029 now, so its line never reads clean
		# and is rewritten whatever the file says it is. Only `name:[disc]`
		# ending the line is a value here.
		if any(seg.selector is not None and not (i == last and tok.sep is None) for i, seg in enumerate(tok.segments)):
			st.refused_now = True
		for i, seg in enumerate(tok.segments):
			name = s[seg.name.start:seg.name.end].decode("utf-8", "surrogatepass")
			# A quoted name with a backslash pair read as typed under 1.2 and
			# resolved under 2.0, so unless the format was found the file
			# can't say which name it meant. It stays as written and counts
			# as lost. Any other backslash is text either way. Only a real
			# escape mark needs another spelling. A bare name not led by a
			# letter goes in quotes, since `-` then a blank would start a list
			# item now.
			# A file that does not say it is 2.x could be a 3.0 one. Where it
			# reads clean under these rules as well, it is left and counted.
			# Under the rules of 3.0-1f8 to 3.0-a37 a double-quoted name
			# resolved its escapes, and 2 spellings of one name were one, so
			# it gets the spelling of the name it read, as under 2.0. 1.x
			# keyed it by its text as typed, so it gets a spelling of that.
			logical = name
			respell = clean_now = False
			found = st.rules is _Lex.Pin or (
				st.v2 is not _V2Read.EITHER and (seg.name.quote is Quote.Single or seg.name.quote is Quote.Double)
			)
			if found and seg.name.quote is not Quote.None_:
				if "\\" in name or _ESCAPE_MARK in name:
					if st.v2 is not _V2Read.FROM_10 and st.v2 is not _V2Read.FROM_11:
						logical = _old_text(name, seg.name.quote, st)
					now = _quoted_name_now(s[seg.name.start - 1:seg.name.end + 1].decode("utf-8", "surrogatepass"))
					respell = now != logical
					clean_now = now is not None
			elif seg.name.quote is Quote.Single or seg.name.quote is Quote.Double:
				pair = _v2_text(name) != name
				if pair:
					st.lost += 1
				if not pair and ("\\" in name or _ESCAPE_MARK in name):
					now = _quoted_name_now(s[seg.name.start - 1:seg.name.end + 1].decode("utf-8", "surrogatepass"))
					respell = now != name
					clean_now = now is not None
			else:
				# `-` then a blank is a list item now.
				clean_now = name == "-" and (seg.name.end >= len(s) or _is_wsp_byte(s[seg.name.end]))
				lead = name[:1]
				respell = not ("a" <= lead <= "z" or "A" <= lead <= "Z")
			if respell and clean_now and not st.from_v2 and not st.refused_now:
				st.ambiguous += 1
			elif respell:
				if seg.name.quote is Quote.None_:
					a, b = seg.name.start, seg.name.end
				else:
					a, b = seg.name.start - 1, seg.name.end + 1
				edits.append((a, b, _escape_name(logical).encode("utf-8", "surrogatepass")))
			sel = seg.selector
			if sel is None:
				continue
			quoted = sel.quote is Quote.Single or sel.quote is Quote.Double
			# Back from the body to the `[`, and forward to the `]`.
			open_at = sel.start - 1 if quoted else sel.start
			while open_at > 0 and _is_wsp_byte(s[open_at - 1]):
				open_at -= 1
			open_at -= 1
			close = sel.end + 1 if quoted else sel.end
			while s[close] != _B_RBRACKET:
				close += 1
			colon = None
			k = open_at
			while k > 0 and _is_wsp_byte(s[k - 1]):
				k -= 1
			if k > 0 and s[k - 1] == 0x3A:
				colon = k - 1
			body = s[sel.start:sel.end].decode("utf-8", "surrogatepass")
			spelled = s[sel.start - 1:sel.end + 1].decode("utf-8", "surrogatepass") if quoted else body
			# 2.x matched a selector by its text with the backslash pairs
			# resolved, as it read a value.
			logical = _old_text(body, sel.quote, st)
			if i == last and tok.sep is None:
				if colon is not None:
					# `name:[disc]` with nothing after it: 2.x read it as
					# `name: disc`. Two or more elements in there was refused
					# as a bracket array - a comma behind a backslash was not
					# one - and an index or the wildcard was refused as a
					# selector, so those stay as written. A bare body moves
					# into a value, where a fence run opens a raw block and a
					# leading `[` opens an array, so the emitter writes it.
					if not quoted and (_index_shape(body) or body == "*"):
						return rest, fence
					# 2.x bound the bracket array, as one folded string. There
					# is no spelling to move that to - in brackets it is an
					# array of several now - so the binding goes, and the
					# caller hears about it rather than reading exit 0.
					if not quoted and _v2_bracket_array(body, st.rules):
						st.lost += 1
						return rest, fence
					# `[a]` is a one-element array now.
					if not st.from_v2 and not st.refused_now:
						now_tok = Tokens()
						tokenize_value(rest, colon + 1, Rules.Current, now_tok)
						if now_tok.array is not None and now_tok.array_fault is None and _value_fault(now_tok, now_tok.src) is None:
							st.ambiguous += 1
							return rest, fence
					if not quoted:
						spelling = _migrate_spelling(logical, True)
					elif _reads_same(spelled, True, logical):
						spelling = spelled
					else:
						spelling = _migrate_spelling(logical, False)
					edits.append((colon, close + 1, (": " + spelling).encode("utf-8", "surrogatepass")))
					continue
			elif colon is not None:
				# The colon goes, and one space after it when the author
				# spaced both sides, so `base : [x]` comes out `base (x)`.
				spaced = colon > 0 and _is_wsp_byte(s[colon - 1]) and _is_wsp_byte(s[colon + 1])
				edits.append((colon, colon + 1 + int(spaced), b""))
			index = not quoted and (_index_shape(body) or body == "*")
			# 2.x matched an array value by its display form, and a selector
			# matches one plain value now, so nothing spells this. 1.x did
			# that for a quoted one too, and 1.0 matched a backslash pair as
			# typed, so the line can't say which instance it meant.
			v1_miss = False
			if not index:
				if st.v2 is _V2Read.FROM_10:
					v1_miss = (quoted and ", " in logical) or logical != body
				elif st.v2 is _V2Read.FROM_11:
					v1_miss = quoted and ", " in logical
			if v1_miss or (not index and not quoted and _v2_bracket_array(body, st.rules)):
				st.lost += 1
				return rest, fence
			edits.append((open_at, open_at + 1, b"("))
			edits.append((close, close + 1, b")"))
			# A backslash pair 2.x resolved, a quote or a blank the body has
			# bare, a paren, or a real escape mark needs another spelling.
			if not index and not _selector_reads_back(spelled, logical, quoted):
				spelling = _migrate_spelling(logical, False)
				# Nothing reads back as that body, so there is no way to
				# write it in parens.
				if not _selector_reads_back(spelling, logical, True):
					st.lost += 1
					return rest, fence
				if quoted:
					a, b = sel.start - 1, sel.end + 1
				else:
					a, b = sel.start, sel.end
				edits.append((a, b, spelling.encode("utf-8", "surrogatepass")))
		if tok.sep is not None:
			# A same-line fence: the info string ran to the end of the line.
			fo = _fence_open(s[tok.value[0]:].decode("utf-8", "surrogatepass"))
			if fo is not None:
				return _splice(s, edits).decode("utf-8", "surrogatepass"), (fo[0], fo[1])
			sep = tok.sep
			if len(tok.elements) > 1:
				# 2.x split `sma(close, 10)` in 2, but nobody means half a
				# pair, so it waits for a look whatever the file is. A file
				# that does not say it is 2.x could be a 3.0 one, where `a,b`
				# is a string. `a, b` is an error there, so it is safe.
				if _v2_split_cuts_pair(s, tok):
					st.ambiguous += 1
				elif st.from_v2 or not _reads_clean_now(rest, sep + 1):
					kept = tok.element_count()
					# Only empty slots, which 2.x dropped: an empty value.
					if kept == 0:
						edits.append((sep + 1, tok.value[1], b""))
					elif kept == 1:
						# One left, which 2.x read as the plain value: `s,`
						# is `s`, and joins a `k: s` beside it, which `[s]`
						# would not.
						p = next(p for p in tok.elements if p.quote is not Quote.None_ or p.end > p.start)
						edits.append((tok.value[0], tok.value[1], _v2_element_text(s, p, st).encode("utf-8", "surrogatepass")))
					else:
						st.bracketed = True
						edits.append((tok.value[0], tok.value[1], _v2_array_text(s, tok, st).encode("utf-8", "surrogatepass")))
				else:
					st.ambiguous += 1
			else:
				before = len(edits)
				_value_edits(s, tok, edits, st)
				if not st.from_v2 and not st.refused_now and len(edits) > before and _reads_clean_now(rest, sep + 1):
					del edits[before:]
					st.ambiguous += 1
	return _splice(s, edits).decode("utf-8", "surrogatepass"), fence


# ---------------------------------------------------------------------------
# Path scanner (shared by file lines and accessor queries)
# ---------------------------------------------------------------------------
# Selector is a tuple: ("val", str, quoted) | ("idx", int) | ("wild", None).
# quoted: the selector text was quoted in the path. A quoted selector is
# scalar-only - it matches a single-element value whose logical string equals
# the text - so quoting distinguishes the scalar "a, b" from the two-element
# list a, b, the same way quoting escapes elsewhere.


class _Segment:
	# name folded, escapes resolved; name_src as authored (unfolded, quotes
	# stripped, escapes as written); selector None or tuple; star = bare `*`
	# name wildcard (quoted "*" stays a literal name).
	__slots__ = ("name", "name_src", "selector", "star")

	def __init__(self, name, name_src, selector, star=False):
		self.name = name
		self.name_src = name_src
		self.selector = selector
		self.star = star


class _PathError(Exception):
	pass


def _index_shape(body):
	# The spelling of an index selector - an optional `+`, then digits - whatever
	# its size. The grammar says 1*DIGIT, with no upper bound.
	b = body[1:] if body[:1] == "+" else body
	return bool(b) and _all_ascii_digits(b)


def _parse_uint(s):
	# Rust usize::from_str: an optional leading '+', then ASCII digits, no underscores.
	if not s:
		return None
	body = s[1:] if s[0] == "+" else s
	if not body or not _all_ascii_digits(body):
		return None
	# Length-gate before int(): CPython 3.11+ refuses >4300 decimal digits, but the
	# reference just overflows. Leading zeros are legal and don't count toward range.
	digits = body.lstrip("0") or "0"
	if len(digits) > 20:
		return None
	n = int(digits)
	if n > 2 ** 64 - 1:
		return None
	return n


# codeql[py/mixed-tuple-returns] a tagged tuple, for the Rust twin's enum
def _selector_of(p, s):
	"""What a selector body means: `*` the wildcard, an index shape an index,
	a quoted body a value match, anything else a bare value match."""
	body = _piece_text(p, s)
	if p.quote is Quote.Single or p.quote is Quote.Double:
		# quotes force a value match, even numeric - and scalar-only
		return ("val", body, True)
	if body == "*":
		return ("wild", None)
	n = _parse_uint(body)
	if n is not None:
		return ("idx", n)
	if _index_shape(body):
		# All digits but past u64: an index no instance can have, not a
		# value selector that would create one on a write.
		return ("idx", 2**64 - 1)
	return ("val", body, False)


class _Fault:
	"""Why a line is refused, and whether its name still reads (opens): then
	the line holds its level open, so what is written under it loads under
	that name. `at` is where on the line it went wrong, as a byte offset into
	the text after the indent, for a message that names the column."""
	__slots__ = ("code", "msg", "opens", "at")

	def __init__(self, code, msg, opens):
		self.code = code
		self.msg = msg
		self.opens = opens
		self.at = None


# Where a bare piece sits, which sets what it may hold (value-syntax.md,
# Specification). A field value: spaces are fine, and a loose comma splits
# it. A list item: as a value, but a loose colon is judged later. An element
# in `[]`: no whitespace, and every comma splits. A selector body: no
# whitespace, colon, comma, bracket or paren either, and no `#` to start it.
_BARE_VALUE = "value"
_BARE_ITEM = "list item"
_BARE_ELEMENT = "array element"
_BARE_SELECTOR = "selector"


def _loose_colon(raw, i):
	"""A colon at i of raw with whitespace or the end after it: what a field
	line run into the one before it looks like."""
	return raw[i] == ":" and (i + 1 == len(raw) or raw[i + 1] in _WHITE_SPACE)


def _in_word(raw, i):
	"""The apostrophe at i of raw has text right before and after it, such as
	O'Brien: bare text in a value or item, since only a first character opens
	a quote."""
	return 0 < i < len(raw) - 1 and raw[i - 1] not in _WHITE_SPACE and raw[i + 1] not in _WHITE_SPACE


def _bare_trouble(raw, kind):
	"""What a bare piece may not hold (E025): the first such character, named
	with the fix for the message, or None."""
	strict = kind in (_BARE_ELEMENT, _BARE_SELECTOR)
	# The old `[#N]` index. A file line reads that `#` as a comment, so only
	# a lookup path gets here with one.
	if kind == _BARE_SELECTOR and raw.startswith("#"):
		return "a '#' at the start of a bare selector; an index is a bare number as in x(0), and a value that starts with '#' is quoted"
	for i, c in enumerate(raw):
		if c == "'" and not strict and _in_word(raw, i):
			continue
		if c == "'" or c == '"' or c == "`":
			trouble = "a quote"
		elif c == "[" or c == "]":
			trouble = "a bracket"
		elif (c == "(" or c == ")") and kind == _BARE_SELECTOR:
			trouble = "a paren"
		elif c == "\t" and not strict:
			trouble = "a tab"
		elif c == " " and strict:
			trouble = "a space"
		elif c in _WHITE_SPACE and strict:
			trouble = "whitespace"
		elif c in _WHITE_SPACE and c != " ":
			trouble = "whitespace other than a space"
		elif (c == ":" or c == ",") and kind == _BARE_SELECTOR:
			return f"{'a colon' if c == ':' else 'a comma'} in a bare selector; quote it"
		elif c == ":" and kind != _BARE_ITEM and _loose_colon(raw, i):
			if i + 1 == len(raw):
				return f"a colon at the end of a bare {kind}; quote it"
			if kind == _BARE_VALUE:
				return "a colon then a space in a bare value; put each field on its own line, or quote the value"
			return f"a colon then a space in a bare {kind}; quote it"
		else:
			continue
		return f"{trouble} in a bare {kind}; quote it"
	return None


def _piece_fault(p, s, kind):
	"""What is wrong with one piece of value text, as (code, message): an open
	quote (E017), a bad escape (E023), or what a bare piece of its kind may not
	hold (E025). A backtick value is raw, so only an open one is wrong."""
	if p.quote is Quote.Open:
		return ("E017", f"unterminated quote in {kind}")
	if p.quote is Quote.Backtick:
		return None
	raw = s[p.start:p.end].decode("utf-8", "surrogatepass")
	if _ESCAPE_MARK in raw:
		_, why = _resolve_marks(raw)
		if why is not None:
			return ("E023", why)
	if p.quote is Quote.None_:
		why = _bare_trouble(raw, kind)
		if why is not None:
			return ("E025", why)
	return None


def _array_fault(tok):
	"""A malformed bracket array (E019). Only the value is wrong, so the name
	still reads."""
	if tok.array_fault is None:
		return None
	return _Fault("E019", f"malformed array, {tok.array_fault[1]}; quote the value if it is text", True)


def _value_fault(tok, s):
	"""The first fault in a value: one of its pieces, then a loose comma
	outside brackets (E026). A piece first, since an open quote or a space is
	what a comma beside it most often means. Only the value is wrong, so the
	name still reads."""
	kind = _BARE_VALUE if tok.array is None else _BARE_ELEMENT
	for p in tok.elements:
		f = _piece_fault(p, s, kind)
		if f is not None:
			return _Fault(f[0], f[1], True)
	if tok.array is None and len(tok.elements) > 1:
		return _Fault("E026", "a comma then a space or the end in a bare value; write an array in brackets as [a, b], or quote the text", True)
	return None


def _item_fault(tok, s):
	"""Why a stacked item's value is refused: an array, since arrays do not
	nest (E019), what a value is refused for, a loose comma (E026), or a colon
	with whitespace or the end after it, the way YAML starts an object in a
	list (E027)."""
	if tok.array is not None:
		return _Fault("E019", "a list item is one value, and arrays don't nest; quote the item if it is text", True)
	for p in tok.elements:
		f = _piece_fault(p, s, _BARE_ITEM)
		if f is not None:
			return _Fault(f[0], f[1], True)
	if len(tok.elements) > 1:
		return _Fault("E026", "a comma then a space or the end in a list item; an item is one value, so quote the text", True)
	if tok.elements and _element_of(tok.elements[0], s) is None:
		return _Fault("E009", "empty list element", True)
	if len(tok.elements) == 1 and tok.elements[0].quote is Quote.None_:
		p = tok.elements[0]
		raw = s[p.start:p.end].decode("utf-8", "surrogatepass")
		if any(_loose_colon(raw, i) for i in range(len(raw))):
			return _Fault("E027", "a list item with a colon then a space or the end; write a list of objects as instances, or quote the item if it is text", True)
	return None


def _path_fault(tok, s):
	"""A fault in a path that leaves its name unread: a bad escape in a quoted
	name, or anything a value could have wrong in a selector body. The line
	takes its block with it, since there is no name to hold open."""
	for seg in tok.segments:
		name = seg.name
		if name.quote is Quote.Single or name.quote is Quote.Double:
			raw = s[name.start:name.end]
			if _MARK_BYTES in raw:
				_, why = _resolve_marks(raw.decode("utf-8", "surrogatepass"))
				if why is not None:
					return _Fault("E023", why, False)
		if seg.selector is not None:
			f = _piece_fault(seg.selector, s, _BARE_SELECTOR)
			if f is not None:
				return _Fault(f[0], f[1], False)
	return None


def _line_fault(tok):
	"""Why a field line that scanned is refused: a path that does not read, a
	bare name that breaks the spelling rule, a malformed bracket array, a bare
	comma, or a value with an open quote, a bad escape, or whitespace or a
	quote in bare text. A raw block's info string is not value text, so a
	fence line's value is not judged."""
	f = _name_fault(tok)
	return f if f is not None else _value_side_fault(tok)


def _name_fault(tok):
	"""The half of _line_fault judged before the element cap: the path and
	the name. A line with no colon that is one name or path, `404` included,
	is the missing colon (E015), so the name rule asks only of a line that has
	one. A blank in a bare name with no colon could be a name and a value, so
	that line is not guessed at (spec.md, Error handling philosophy). A
	selector in brackets comes first, since it is what most often makes the
	rest look wrong. Its line is kept, and holds its level open as the path it
	would read as in parens, when that reads."""
	s = tok.src
	if tok.bracket_selector is not None:
		f = _Fault("E029", "selector in brackets; write it in parens as name(value), since brackets are only for arrays", _path_fault(tok, s) is None)
		f.at = tok.bracket_selector
		return f
	f = _path_fault(tok, s)
	if f is not None:
		return f
	if tok.misspelled is None:
		return _wildcard_fault(tok, s)
	if tok.sep is not None:
		return _Fault("E014", "field name needs quotes; a bare name is a letter, then letters, digits, '-', and '_'", True)
	blank = None
	for seg in tok.segments:
		if seg.name.quote is not Quote.None_:
			continue
		blank = next((k for k in range(seg.name.start, seg.name.end) if _is_wsp_byte(s[k])), None)
		if blank is not None:
			break
	if blank is None:
		return _wildcard_fault(tok, s)
	f = _Fault("E014", "malformed line skipped: unexpected character after the path", True)
	f.at = next((k for k in range(blank, len(s)) if not _is_wsp_byte(s[k])), None)
	return f


def _wildcard_fault(tok, s):
	"""A wildcard selector on a line that would bind (E004). Wrong wherever
	the line sits, so it is kept and re-diagnoses the same on a reload."""
	if any(seg.selector is not None and _selector_of(seg.selector, s)[0] == "wild" for seg in tok.segments):
		return _Fault("E004", "wildcard selector is query-only", False)
	return None


def _value_side_fault(tok):
	"""The half of _line_fault judged after the element cap: the value. A
	line past the cap is refused for that whatever its value (E021)."""
	f = _array_fault(tok)
	if f is not None:
		return f
	if _line_fence(tok) is not None:
		return None
	return _value_fault(tok, tok.src)


def _opens_as_written(seg):
	"""A path segment a _LAZY level can open: no index or wildcard selector,
	which could fail to place it."""
	return seg.selector is None or seg.selector[0] == "val"


def _opens_later(text):
	"""True when a reload holds this kept line's level open (_LAZY): a field
	line refused for its value alone, or a bare name that still reads, with a
	path that opens."""
	if not _is_field_text(text):
		return False
	tok = Tokens()
	tokenize(text, ":", False, Rules.Current, tok)
	try:
		segments, _ = _path_of(tok, tok.src)
	except _PathError:
		return False
	if not all(_opens_as_written(g) for g in segments):
		return False
	f = _line_fault(tok)
	return f.opens if f is not None else tok.array is not None


def _kept_for_place(text):
	"""A kept line that reads clean, so only where it sat refused it: True for
	a field line (E001), False for a `- ` item (E008), else None."""
	tok = Tokens()
	if _is_item(text):
		tokenize_value(text, 1, Rules.Current, tok)
		return False if _item_fault(tok, tok.src) is None else None
	if not _is_field_text(text):
		return None
	tokenize(text, ":", False, Rules.Current, tok)
	# An array line is _settle_arrays()'s.
	if tok.array is not None:
		return None
	try:
		_path_of(tok, tok.src)
	except _PathError:
		return None
	return True if _line_fault(tok) is None else None


def _indexed_path(text):
	"""The path of a kept field line that reads clean and has an index in it,
	array or not, else None. A reload walks it over the instances written
	before it."""
	if not _is_field_text(text):
		return None
	tok = Tokens()
	tokenize(text, ":", False, Rules.Current, tok)
	if _line_fault(tok) is not None:
		return None
	try:
		segments, _ = _path_of(tok, tok.src)
	except _PathError:
		return None
	return segments if any(_by_index(g) for g in segments) else None


def _by_index(seg):
	return seg.selector is not None and seg.selector[0] == "idx"


def _is_item(text):
	"""A stacked list item's line: `-` then a blank or the end. The blank is
	what keeps `-x: y` a field line (E014) and `- -5` the item `-5`."""
	return text[:1] == "-" and (len(text) == 1 or text[1] in _WSP)


def _is_field_text(text):
	"""A line's text after its indent that is read as a field line: not a
	comment, a list item, or an old `*` item (E013)."""
	return not text.startswith(("#", "*")) and not _is_item(text)


def _path_of(tok, s):
	"""The path the tokens give: (segments, value_text), value_text None when
	there was no separator. Raises _PathError with the tokenizer's fault:
	input that is not a path at all, which the caller skips with a
	diagnostic."""
	if tok.fault is not None:
		raise _PathError(tok.fault[1])
	segments = []
	for seg in tok.segments:
		raw = s[seg.name.start:seg.name.end].decode("utf-8", "surrogatepass")
		# Names resolve escapes, the same rule values follow when they are
		# compared: two spellings of one name are one name. name_src keeps
		# the source spelling, which is what authored_name hands back.
		#
		# A name with nothing to resolve and no upper case is already its own
		# resolved, folded spelling, so the source text becomes the name and
		# nothing else is built. That is nearly every name in a document, and
		# this runs once per segment per line. A bare name takes no escapes,
		# so only a quoted one resolves them.
		if (seg.name.quote is Quote.Single or seg.name.quote is Quote.Double) and _ESCAPE_MARK in raw:
			name = _fold_name(_piece_text(seg.name, s))
		else:
			name = _fold_name(raw)
		selector = _selector_of(seg.selector, s) if seg.selector is not None else None
		segments.append(_Segment(name, raw, selector, seg.star))
	if tok.sep is None:
		return segments, None
	return segments, s[tok.value[0]:tok.value[1]].decode("utf-8", "surrogatepass")


def _index_not_value(n, name):
	"""The H010 text: an index picked an instance by position where another
	instance has the index as its value (2026110217340701)."""
	return f"index {n} picks a '{_diag_name(name)}' by position, not the one whose value is {n}; write (\"{n}\") to pick that one by value"


def _no_instance(tok, segs, at):
	"""The E003 text for the index segment at `at`: the index as written, as
	H006 quotes a Format number, since one past u64 reads as the largest."""
	sel = tok.segments[at].selector
	digits = "" if sel is None else tok.src[sel.start:sel.end].decode("utf-8", "surrogatepass")
	return f"no instance {_one_line(digits)} of '{_diag_name(segs[at].name)}'"


# Why a lookup path with a selector in brackets is refused.
_BRACKET_LOOKUP = "selector in brackets; write it in parens as name(value)"

# Why a lookup path with a `#` outside quotes and selectors is refused.
_COMMENT_LOOKUP = "a '#' opens a comment; quote a name that contains one"


def _scan_lookup(inp):
	"""Scan a lookup path `a . b (sel) . c`: the document-line spelling plus
	the bare `*` segment (the name wildcard - any child name), which document
	lines never take; only lookups (reads, the writer probe, schema paths)
	do. Whitespace around dots, colons and parens is insignificant. A path
	a file line could not hold is refused the same: a selector in brackets
	(E029), a bad escape, or a bare selector body with whitespace, a quote, a
	colon, a comma, a bracket, a paren or a leading `#` in it (E025). A `#`
	anywhere else opens a comment, as it does on a file line, where `a#b: 1`
	binds nothing; a path cut there would name the field above."""
	tok = Tokens()
	tokenize(inp, ":", True, Rules.Current, tok)
	if tok.bracket_selector is not None:
		raise _PathError(_BRACKET_LOOKUP)
	if tok.sep is None and tok.comment is not None:
		raise _PathError(_COMMENT_LOOKUP)
	f = _path_fault(tok, tok.src)
	if f is not None:
		raise _PathError(f.msg)
	return _path_of(tok, tok.src)


# ---------------------------------------------------------------------------
# Parser
# ---------------------------------------------------------------------------


def _locate_in(stack, indent):
	"""_resolve_parent() on a level stack, without moving anything: the parent
	it hands back (None for a line matching no level), the length it cuts the
	stack to, and whether it then pushes this line's column as a skipped
	line's. The emitter runs it on its model of the stack a reload will have."""
	hold = None
	for i in range(len(stack) - 1, -1, -1):
		ind, node = stack[i]
		if ind == indent:
			if node == _UNOPENED:
				# Back at a skipped line's column: refused the same way.
				return (None, i + 1, False)
			# Sibling of stack[i]: its parent is the entry below it.
			parent = _ROOT if i == 0 else stack[i - 1][1]
			# Keep the sentinel; a top-level line resolves to _ROOT.
			return (_DEAD if parent == _UNOPENED else parent, max(i, 1), False)
		if len(indent) > len(ind) and indent.startswith(ind):
			# A skipped line's unopened level sits on top without opening
			# anything, so it does not count as a level in between.
			if i + 1 < len(stack) and stack[i + 1][1] != _UNOPENED:
				break
			return (_DEAD if node == _UNOPENED else node, i + 1, False)
		if node == _UNOPENED:
			hold = i
	# Skipped, but it holds its own column: whatever is written deeper is
	# skipped with it, and a line back at it is refused the same way instead of
	# binding one level up. It closes nothing, so a later line that matches a
	# level open before it still binds there, as in 2.0.0. The hold ends at the
	# first line neither under it nor at it, this one included, which keeps one
	# on the stack at most.
	return (None, len(stack) if hold is None else hold, True)


class _Outcome:
	"""What became of a line the parser did not bind whole. Only the funnel
	(`_Parser._refuse`) reads it; the count and the level follow from it."""

	__slots__ = ("kind", "text", "blank_before", "rest")

	def __init__(self, kind, text="", blank_before=False, rest=()):
		self.kind = kind
		self.text = text  # retained: the line, kept verbatim
		self.blank_before = blank_before  # retained: a blank line preceded it
		self.rest = rest  # stopped: the lines never read


# The line binds; a value on it has nowhere to go and is gone.
_OUT_VALUE_DROPPED = _Outcome("value_dropped")
# Read but not applicable here; re-emitted it could bind elsewhere, so it is
# gone and counts.
_OUT_DROPPED = _Outcome("dropped")


def _out_retained(text, blank_before):
	"""Content-malformed: kept verbatim as trivia and written back in place,
	where it re-diagnoses identically and never reads as a binding."""
	return _Outcome("retained", text, blank_before)


def _out_stopped(rest):
	"""The parse stopped before this line; the rest was never read."""
	return _Outcome("stopped", rest=rest)


class _Parser:
	def __init__(self):
		self.arena = [_Node("", _empty(), 0, 0)]
		self.diags = []
		# (indent string, node) for each open level; [0] is the virtual root.
		self.stack = [("", _ROOT)]
		# Per-node (name, value-key) -> first matching child, parallel to arena
		# and None until a parent's first insert, so leaves never allocate one.
		# Pure lookup accelerator for _select_or_create; children keeps the
		# order. Keys are _merge_key tuples, so no key text is built or stored.
		self.child_map: list = [None]
		# Per-node (name, display) -> first matching child: the `(value)` selector
		# accelerator (its predicate is display(), a different and non-injective
		# key from child_map's). Same first-wins discipline, same mutation sites,
		# same lazy allocation.
		self.disp_map: list = [None]
		# Whole-line comments waiting for the next line that binds a node. The
		# source indent is kept only to decide after-attachment (a comment
		# deeper than the next binding hangs on the block it sits in).
		self.pending = []
		# (end index, indent length): every pending entry before end has a
		# ceiling at or under that length. Lengths rise along the stack, so a
		# hang check pops the marks above its own indent and walks only what
		# they covered. Without it a run of retained bad lines is rewalked per
		# line and a plain text file parses in quadratic time.
		self.pend_marks = []
		self.saw_blank = False  # a blank line waits to become the next bound node's blank_before
		# An open stacked list, with its map and display keys from before its first item. _close_list() rekeys it once no more items can join, since the key of a list half read could match another's.
		self.star_open = None
		# The node the last field, item or fence line bound, which the comments after it were read under.
		self.last_bound = _ROOT
		# Nodes whose own lines need a blank under them once another field follows, for _set_off_tails().
		self.tails: set[int] = set()
		# Each fold or re-mention, for _adopt_folded(): the node a later line
		# joined, that line, and the blank above it.
		self.folded: list[list] = []
		# Node -> line of the re-open that H002-hinted it. A merge under a hinted
		# container combines the same two textual regions, so it hints too even
		# when it ends up on the newest child at its own scope - that is how every
		# merged level reports, not just the outermost. The stored line splits old
		# children (hint) from ones the re-opened region itself created (silent).
		self.reentered = {}
		# Dropped lines/values canonical output cannot re-emit.
		self.lost = 0
		# Lines kept as written, one per retained outcome.
		self.kept_owed = 0
		# Indent of the last E012 line kept as written, while the lines after
		# it sit under it; those are E018 and are kept as written too.
		self.kept_hold = None
		self.kept_any = False
		self.kept_arrays = False
		# The text's lines, and the last array line each node's level was
		# opened by, for one found to have a field under it after it bound
		# (E028): (line, leading line count, note, blank, upto, rec). The note is None when the node had no trailing comment before the line, so the line's own is that one. Else it's where the line's own comment is among the leading lines, if it has one.
		# rec is where the line's own record is in folded, None for a line that made its node. Looking for it took a walk per array line (2026122215024774).
		self.src: list[str] = []
		self.array_lines: dict[int, tuple[int, int, int | None, bool, int | None, int | None]] = {}
		# Nodes a bracket line made that a stacked list joined. The list still gives them their value once an E028 took the bracket line.
		self.listed: set[int] = set()
		# Each child's neighbors in its parent's list and when it was put there, kept from the first fold on. Finding the child there, and moving the rest down over it, each took a walk of the list per fold (2026122210391128). The last rises along every list, since a child only ever goes at the end of one, and it's _NIL once a fold took the child.
		self.kin_prev: list[int] = []
		self.kin_next: list[int] = []
		self.kin_seq: list[int] = []
		self.kin_made = 0
		# Parent -> how many children a fold took that are still in its list.
		self.holes: dict[int, int] = {}
		# Set to join equal blocks and lists at the end, as 1.1 to beta1 did, for _folds_apart(). late_twins has the ones left to join.
		self.late = False
		self.late_twins: list[int] = []
		# Set for _v2_fold_scalars(), to read a scalar beside a list of it as that list.
		self.pairs: _Pairs | None = None
		# parse_limited's caps, 0 = uncapped: nodes counted against the arena
		# (root excluded) plus held, elements against a single value's cell,
		# diagnostics against the list. Past the diagnostic cap nothing is
		# listed, only counted (errors, hints), for the one tail entry the
		# parse ends with.
		self.max_nodes = 0
		# Comment lines and kept lines taken so far. They cost about what a
		# node does and build none, so a file of nothing else would pass the
		# node cap untouched.
		self.held = 0
		self.max_elements = 0
		self.max_diags = 0
		self.unlisted_errors = 0
		self.unlisted_hints = 0
		# A raw block's or a stacked list's binding line and the last line it
		# took, for the save that keeps lines.
		self.ends: list[tuple[int, int]] = []
		# Each line counted in lost, kept only for the save that keeps lines,
		# since a capped parse of a huge bad file would hold one per line.
		self.track_dropped = False
		self.dropped: list[int] = []
		# A _LAZY level's line, for opening it: [stack index it sits at, path,
		# line, indent, how many pending lines go with it (its own included),
		# depth it opens to].
		self.lazies: list[list] = []

	def _hint_glued(self, line, tok):
		"""H008, from the scan that found the comment. It changes nothing the
		load reads, so it comes first among its line's diagnostics."""
		if tok.glued is not None:
			self._diag(Diagnostic(line, Severity.Hint, _GLUED_HINT, "H008"))

	def _err(self, line, code, msg):
		self._diag(Diagnostic(line, Severity.Error, msg, code))

	def _diag(self, d):
		# Every parse diagnostic goes through here, so the cap sees them all.
		if self.max_diags and len(self.diags) >= self.max_diags:
			if d.severity == Severity.Error:
				self.unlisted_errors += 1
			else:
				self.unlisted_hints += 1
			return
		self.diags.append(d)

	def _array_under(self, node):
		"""A field binds under an array line, which a field with lines under it
		cannot take (E028). The line is kept as written, written in place of
		the field's own, and the field is open with no value, as a line refused
		for its value alone opens it. When the line joined an earlier binding of
		the same value, that one keeps its value and the field opens on its
		own. Returns the field, which takes the level."""
		mark = self.array_lines.pop(node, None)
		if self.pairs is not None and mark is not None and self.pairs.lists.get(node) and mark[0] not in self.pairs.wrote:
			self.pairs.lists[node] -= 1
		if mark is None and node in self.listed:
			# An earlier line under it took the bracket line, and what is left is the list's (2026122209534733).
			return self._open_beside(node, self.arena[node].line)
		line = mark[0] if mark is not None else self.arena[node].line
		if line < 1 or line > len(self.src):
			return node
		text = _trim_wsp_end(self.src[line - 1]).lstrip(_WSP)
		self._err(line, "E028", "an array on a field with lines under it; the field takes one plain value or none")
		self.kept_owed += 1
		self.kept_arrays = True
		ttok = Tokens()
		tokenize(text, ":", False, Rules.Current, ttok)
		noted = ttok.comment is not None
		if mark is not None and self._beside(mark, self.arena[node]):
			_, leads, note, blank, upto, rec = mark
			nd = self.arena[node]
			# The lines this one brought to the binding it joined go with it,
			# and so do its blank and its comment, which its kept text has.
			blank_before = blank and mark[0] != nd.line
			if rec is not None:
				self.folded[rec][2] = False
			t = nd._triv()
			end = len(t.leading) if upto is None else min(upto, len(t.leading))
			at = min(leads, end)
			moved = t.leading[at:end]
			del t.leading[at:end]
			if noted:
				if note is None:
					t.trailing = ""
				elif at <= note < end:
					del moved[note - at]
			elif note is None and upto is None and t.trailing:
				# A later line's, and that line opened this field.
				moved.append(_Lead(t.trailing, False))
				t.trailing = ""
			opened = self._open_beside(node, line)
			moved.append(_Lead(text, blank_before, 0, line))
			self.arena[opened]._triv().leading.extend(moved)
			return opened
		nd = self.arena[node]
		old_key = _merge_key(nd.name, nd.value)
		old_disp = (nd.name, _disp_key(nd.value))
		nd.value = _empty()
		nd.src = None
		nd.src_set = False
		blank_before = nd.blank_before
		nd.blank_before = False
		t = nd._triv()
		# The first line's own comment is always the trailing one. With none of its own, that's a later line's (2026122209534589).
		if t.trailing and not noted:
			t.leading.append(_Lead(t.trailing, False))
		t.trailing = ""
		t.leading.append(_Lead(text, blank_before, 0, line))
		return self._remap_child(node, old_key, old_disp)

	def _open_beside(self, node, line):
		"""Open the field beside an array that keeps its value, and give it the array's level."""
		nd = self.arena[node]
		opened = self._select_or_create(nd.parent, nd.name, nd.name_src, _empty(), line)
		for k in range(len(self.stack) - 1, -1, -1):
			if self.stack[k][1] == node:
				self.stack[k] = (self.stack[k][0], opened)
				break
		return opened

	def _select_or_create(self, parent, name, name_src, value, line):
		"""Find (or create by merge rule) the child of `parent` with this (name, value)."""
		self._close_list()
		map_key = _merge_key(name, value)
		cmap = self.child_map[parent]
		if cmap is not None:
			found = cmap.get(map_key)
			if found is not None:
				return found
		idx = len(self.arena)
		node = _Node(name, value, parent, line, name_src)
		self.arena.append(node)
		self._link_kid(parent, idx)
		self.arena[parent].children.append(idx)
		self.child_map.append(None)
		self.disp_map.append(None)
		if cmap is None:
			cmap = self.child_map[parent] = {}
		cmap[map_key] = idx
		dmap = self.disp_map[parent]
		if dmap is None:
			dmap = self.disp_map[parent] = {}
		dmap.setdefault((name, _disp_key(node.value)), idx)
		return idx

	@staticmethod
	def _beside(mark, nd):
		"""True when another line gave `nd` the array line's value too, so a field under that one opens beside it. The mark's fifth part is how many leading lines the node had when a stacked list of the same value joined it, None with none."""
		return mark[0] != nd.line or mark[4] is not None

	def _close_list(self):
		"""Rekey the open stacked list once its level is closed, so no more items can join it. Runs before anything looks a sibling up, and at the end of the parse. A list whose level is still open keeps its old key: only a fence under it looks anything up then, for a raw value."""
		if self.star_open is None:
			return
		node, key, disp = self.star_open
		if any(n == node for _, n in self.stack):
			return
		self.star_open = None
		self._remap_child(node, key, disp)

	def _key_child(self, parent, key, node):
		"""Enter a child in its parent's maps. First-wins, so lookups keep
		matching the earliest sibling, like the scan did."""
		cmap = self.child_map[parent]
		if cmap is None:
			cmap = self.child_map[parent] = {}
		cmap[key] = node
		dmap = self.disp_map[parent]
		if dmap is None:
			dmap = self.disp_map[parent] = {}
		dmap.setdefault((self.arena[node].name, _disp_key(self.arena[node].value)), node)

	def _unkey_child(self, parent, key, disp, node):
		"""Take a child out of its parent's maps, under the keys it has there."""
		cmap = self.child_map[parent]
		if cmap is not None and cmap.get(key) == node:
			del cmap[key]
		dmap = self.disp_map[parent]
		if dmap is not None and dmap.get(disp) == node:
			del dmap[disp]

	def _remap_child(self, node, old_key, old_disp):
		"""A node's value changed in place (an empty field filled by a fence, a
		stacked list closed, an array line emptied): move its map entries from
		the old key to the new one. A sibling that holds the new one already is
		the same instance from here on, so the 2 fold now and not at the end of
		the parse, or a later index would count both (2026122123101355).
		Returns the node that stays."""
		nd = self.arena[node]
		parent = nd.parent
		if self.pairs is not None:
			self.pairs.at.pop(node, None)
		self._unkey_child(parent, old_key, old_disp, node)
		key = _merge_key(nd.name, nd.value)
		cmap = self.child_map[parent]
		twin = None if cmap is None else cmap.get(key)
		if twin is None:
			self._key_child(parent, key, node)
			return node
		if self.late:
			self.late_twins.append(node)
			return node
		# The later of the 2 goes.
		self._track_kin()
		kept, gone = (node, twin) if self.kin_seq[node] < self.kin_seq[twin] else (twin, node)
		apart = self.kin_prev[gone] != kept
		self._take_kid(parent, gone)
		if kept == node:
			self._unkey_child(parent, key, (nd.name, _disp_key(nd.value)), twin)
			self._key_child(parent, key, node)
		for i, (ind, n) in enumerate(self.stack):
			if n == gone:
				self.stack[i] = (ind, kept)
		# Only into nodes that stay: a fold moves the loser's children up to
		# join the survivor's, where they can pair. An explicit stack, so depth
		# can't blow Python's recursion limit.
		grown = [(kept, self._fold_pair(parent, kept, gone, apart))]
		opened = {kept}
		while grown:
			up, first = grown.pop()
			opened.discard(up)
			keep = self.arena[up].children
			moved = keep[first:]
			del keep[first:]
			for c in moved:
				key = _merge_key(self.arena[c].name, self.arena[c].value)
				cmap = self.child_map[up]
				t = None if cmap is None else cmap.get(key)
				if t is not None:
					start = self._fold_pair(up, t, c, not keep or keep[-1] != t)
					# Two late twins can go into one node, whose first turn takes both's children (2026122213403175).
					if t not in opened:
						opened.add(t)
						grown.append((t, start))
				else:
					self._link_kid(up, c)
					keep.append(c)
					self._key_child(up, key, c)
		return kept

	def _track_kin(self):
		"""Fill the kin lists for the tree so far, at the first fold. Most files have none, and pay nothing for it."""
		if self.kin_seq:
			return
		n = len(self.arena)
		self.kin_prev, self.kin_next, self.kin_seq = [_NIL] * n, [_NIL] * n, [_NIL] * n
		for nd in self.arena:
			prev = _NIL
			for c in nd.children:
				self.kin_prev[c] = prev
				self.kin_seq[c] = self.kin_made
				self.kin_made += 1
				if prev != _NIL:
					self.kin_next[prev] = c
				prev = c

	def _link_kid(self, parent, node):
		"""A child about to go at the end of its parent's list. The last one there is never a hole."""
		if not self.kin_seq:
			return
		while len(self.kin_seq) <= node:
			self.kin_prev.append(_NIL)
			self.kin_next.append(_NIL)
			self.kin_seq.append(_NIL)
		kids = self.arena[parent].children
		prev = kids[-1] if kids else _NIL
		if prev != _NIL:
			self.kin_next[prev] = node
		self.kin_prev[node], self.kin_next[node], self.kin_seq[node] = prev, _NIL, self.kin_made
		self.kin_made += 1

	def _take_kid(self, parent, node):
		"""Take a child out of its parent's list. It stays there as a hole until the holes are half the list, so a fold doesn't move the rest each time."""
		prev, after = self.kin_prev[node], self.kin_next[node]
		if prev != _NIL:
			self.kin_next[prev] = after
		if after != _NIL:
			self.kin_prev[after] = prev
		self.kin_seq[node] = _NIL
		kids = self.arena[parent].children
		holes = self.holes.get(parent, 0) + 1
		while kids and self.kin_seq[kids[-1]] == _NIL:
			kids.pop()
			holes -= 1
		self.holes[parent] = holes
		if holes > len(kids) // 2:
			self._close_holes(parent)

	def _close_holes(self, parent):
		if self.holes.pop(parent, 0):
			kids = self.arena[parent].children
			kids[:] = [c for c in kids if self.kin_seq[c] != _NIL]

	def _kids(self, parent):
		"""A node's children but for the holes."""
		kids = self.arena[parent].children
		return [c for c in kids if self.kin_seq[c] != _NIL] if self.holes.get(parent) else kids

	def _fold_pair(self, parent, kept, gone, apart):
		"""Fold one pair, hinting the way a merge at parse time does
		(_select_or_create): when the 2 were not next to each other, or sit
		under a hinted re-open (20260923 item 11). Returns where the loser's
		children start among the survivor's, not keyed there yet."""
		self._hint_fold(parent, kept, gone, apart)
		if self.pairs is not None:
			self.pairs.into[gone] = kept
			self.pairs.lists[kept] = self.pairs.lists.get(kept, 0) + self.pairs.lists.pop(gone, 0)
		line = self.reentered.pop(gone, None)
		if line is not None:
			self.reentered.setdefault(kept, line)
		self.folded.append([kept, self.arena[gone].line, self.arena[gone].blank_before])
		leads = len(self.arena[kept].leading())
		mark = self.array_lines.pop(gone, None)
		if mark is not None:
			at, before, note, blank, upto, _ = mark
			if note is not None:
				note += leads
			elif self.arena[kept].trailing():
				# The fold puts it after the later one's leading lines.
				note = leads + len(self.arena[gone].leading())
			rec = len(self.folded) - 1 if at == self.arena[gone].line else None
			self.array_lines[kept] = (at, before + leads, note, blank, None if upto is None else upto + leads, rec)
		else:
			mark = self.array_lines.get(kept)
			if mark is not None and mark[4] is None:
				self.array_lines[kept] = (*mark[:4], leads, mark[5])
		if (self.arena[gone].star_list or gone in self.listed) and not self.arena[kept].star_list:
			self.listed.add(kept)
		if self.last_bound == gone:
			self.last_bound = kept
		if _own_tail(self.arena[gone]):
			self.tails.add(kept)
		self.child_map[gone] = None
		self.disp_map[gone] = None
		self.kin_seq[gone] = _NIL
		self._close_holes(gone)
		first = len(self.arena[kept].children)
		_fold_node_into(self.arena, kept, gone)
		return first

	def _hint_fold(self, parent, kept, gone, apart):
		at, line = self.arena[kept].line, self.arena[gone].line
		reopen_line = self.reentered.get(parent)
		cross_region = reopen_line is not None and at < reopen_line
		if at != line and (apart or cross_region):
			self._diag(Diagnostic(
				line, Severity.Hint,
				f"{_h002_head(self.arena[kept].name)}line {at}, since lines with the same name and value combine",
				"H002"))
			self.reentered[kept] = line

	def _attach_trivia(self, node, indent, trailing):
		"""Hand pending leading comments (and this line's trailing one) to a node.
		First trailing wins; a later one demotes to leading so nothing is lost."""
		self.last_bound = node
		if self.pending:
			t = self.arena[node]._triv()
			chain: list[tuple[str, int]] = []
			held: list[tuple[str, int]] = []
			for p in self.pending:
				t.leading.append(_Lead(p.text, p.blank_before, _comment_depth(chain, held, indent, p.text, p.indent), p.line))
			self.pending = []
			self.pend_marks = []
		if trailing:
			t = self.arena[node]._triv()
			if not t.trailing:
				t.trailing = trailing
			else:
				t.leading.append(_Lead(trailing, False))

	def _hang_deeper_pending(self, new_indent, blank):
		"""Comments written deeper than the incoming line belong to the block
		they sit in, not to the next binding: hang each on the deepest node
		whose bound indent prefixes the comment's, among the levels the
		incoming line is closing. Written at that node's own level the comment
		trails it (`after`); written deeper it sits inside the node's block
		(`inside`) - so a header whose children are all commented still owns
		them at their depth. Runs before the incoming line resolves (and at
		end of parse with the empty indent, so tail comments keep their block)."""
		if not self.pending:
			return
		new_len = len(new_indent)
		# Only entries above the last mark at or under this indent can hang.
		while self.pend_marks and self.pend_marks[-1][1] > new_len:
			self.pend_marks.pop()
		start = self.pend_marks[-1][0] if self.pend_marks else 0
		taken = self.pending[start:]
		del self.pending[start:]
		# A comment never goes ahead of the one written before it. Once one
		# stays for the incoming line every later one stays too, and one whose
		# block would be written out before the last one's goes there with it
		# instead. What sits before `start` stays, so no comment after it can
		# hang. A kept field line is the exception below.
		kept = start > 0
		fields = any(_is_field(p.text) for p in taken)
		# Where the last comment went: (stack index, node, at its own level).
		last = None
		last_field = None
		chain: list[tuple[str, int]] = []
		held: list[tuple[str, int]] = []
		again = not fields and self._opened_again()
		for i, p in enumerate(taken):
			# A kept field line goes to the block it sits in whatever stays
			# before it, since that block is its parent on a reload. Comments
			# give way to it.
			field = _is_field(p.text)
			if (not kept or field) and p.ceiling > new_len:
				# A level shallower than the incoming line stays open and may
				# still gain children, so a comment must not hang there - it
				# would emit below the child; keep it pending instead.
				at = None
				for si in range(len(self.stack) - 1, -1, -1):
					ind, node = self.stack[si]
					if node != _ROOT and node != _DEAD and node != _UNOPENED and node != _LAZY and len(ind) >= len(new_indent) and p.indent.startswith(ind):
						# A list element's column is an entry with the list's
						# node on the list's own entry. It is inside the list,
						# not its level.
						column = si > 0 and self.stack[si - 1][1] == node
						at = (si, node, len(ind) == len(p.indent) and not column)
						break
				# A root node's trailing comment emits at column zero, which is
				# exactly how the document's own trailing comment is written, so
				# keeping the two apart here made a merge depend on whether the
				# layer had been formatted first. Let it orphan, the way a
				# reload of this document's own output reads it. A comment
				# deeper than the node keeps an indent of its own and comes back
				# where it was, so it still hangs.
				if at is not None and (not at[2] or self.arena[at[1]].parent != _ROOT):
					# A deeper block is written out first, and a block's inside
					# comments before its after ones.
					if last is not None and not field and (at[0], not at[2]) > (last[0], not last[2]):
						at = last
					if at != last:
						chain.clear()
					last = at
					# A kept line's parent goes to the same block it does,
					# whatever block the comments between them went to.
					if field and at != last_field:
						held.clear()
						last_field = at
					base = self.stack[at[0]][0]
					leads = []
					# The comments that stayed right above it go along, so the
					# two keep their order and a save can keep both lines.
					if field:
						frm = len(self.pending)
						while frm > start and self.pending[frm - 1].text.startswith("#"):
							frm -= 1
						for c in self.pending[frm:]:
							leads.append(_Lead(c.text, c.blank_before, _comment_depth(chain, held, base, c.text, c.indent), c.line))
						del self.pending[frm:]
						kept = len(self.pending) > 0
					leads.append(_Lead(p.text, p.blank_before, _comment_depth(chain, held, base, p.text, p.indent), p.line))
					# Under a field but a level up, they're that field's all the same. Not in a run with a kept line, or 2 of those could change places.
					under = at[1] if at[2] else _ROOT if fields else self._read_under(at[1])
					if under != _ROOT:
						self.arena[under]._triv().after.extend(leads)
						# The last one in the list is never a hole.
						if p.blank_before or (taken[i + 1].blank_before if i + 1 < len(taken) else blank) or self.arena[self.arena[under].parent].children[-1] != under:
							self.tails.add(under)
					else:
						t = self.arena[at[1]]._triv()
						if again and at[1] == self.last_bound:
							_open_again(leads)
							again = False
						t.inside.extend(leads)
					continue
			kept = True
			p.ceiling = min(p.ceiling, new_len)
			self.pending.append(p)
		if self.pend_marks and self.pend_marks[-1][1] == new_len:
			self.pend_marks[-1] = (len(self.pending), new_len)
		else:
			self.pend_marks.append((len(self.pending), new_len))

	def _resolve_parent(self, indent, found):
		"""Resolve which open level this indent belongs to, walking down from
		the top. Equal to a level is its sibling. Deeper than a level is its
		child, unless a level opened under that one is still open, in which case
		the line falls between the two. Anything else is a recoverable error.
		`found` is _locate_in() on the same indent, which the line loop has
		already asked."""
		parent, cut, push = found
		del self.stack[cut:]
		if push:
			self.stack.append((indent, _UNOPENED))
		return parent

	def _refuse(self, line, code, msg, outcome, indent):
		"""The one exit for a line the parser does not bind whole. An arm says
		what became of the line and nothing else: the lost count and the level
		the line holds follow from the outcome here, so no arm can forget
		either. design.md's outcome table gives each code its row."""
		self._err(line, code, msg)
		holds = outcome.kind in ("retained", "dropped")
		if outcome.kind in ("value_dropped", "dropped"):
			self.lost += 1
		elif outcome.kind == "stopped":
			self.lost += sum(1 for ln in outcome.rest if _trim_wsp(ln))
		# Which line that was, for the save that keeps lines. Its parse has no
		# node cap, so it never stops early.
		if self.track_dropped and outcome.kind in ("value_dropped", "dropped"):
			self.dropped.append(line)
		if outcome.kind == "retained":
			# One retained outcome makes one _Pend, and each _Pend becomes one
			# _Lead, so right after a load _kept_lines() equals this. An arm
			# that files a retained line nowhere breaks that, and the save gate
			# then refuses even a plain fmt --write, as it should.
			self.kept_owed += 1
			self.held += 1
			p = _Pend(outcome.text, indent, outcome.blank_before, line)
			# A line kept as written never hangs on a block: its indent is not
			# one the output's levels are written with, so the block it would
			# match here is not the one it matches on a reload. It waits for
			# the next binding line, as do the pending lines after it.
			if outcome.text.startswith((" ", "\t")):
				p.ceiling = 0
			self.pending.append(p)
		# A refused line owns its indent, so what is written deeper is skipped
		# with it (E018). An indent that matched no level already holds an
		# unopened one, which refuses a sibling the same way; that one stays.
		if holds and not (self.stack and self.stack[-1] == (indent, _UNOPENED)):
			self.stack.append((indent, _DEAD))

	def _misplaced(self, line, code, indent, rest, had_blank, raw):
		"""A line refused for where it sits rather than for what it says: E012,
		or E018 under one. Written back exactly as it was, it sits the same way
		on a reload, as long as its indent holds a space, since no level the
		emitter opens is written with one. A tab-only indent would bind there,
		and a line opening a raw block would take its body along, so those are
		dropped. An E018 line is kept only under a kept E012 one."""
		if raw:
			keep = False
		elif code == "E012":
			keep = " " in indent
		else:
			h = self.kept_hold
			keep = h is not None and len(indent) > len(h) and indent.startswith(h)
		if keep:
			self.kept_any = True
		if code == "E012":
			self.kept_hold = indent if keep else None
			msg = "indentation matches no open level"
		else:
			msg = "parent line was skipped; line skipped"
		self._refuse(line, code, msg, _out_retained(indent + _trim_wsp_end(rest), had_blank) if keep else _OUT_DROPPED, indent)

	def _skip_under_dead(self, line, indent):
		"""Diagnose a line written under a skipped line, and skip it too. Its own
		level stays dead so deeper lines go the same way."""
		self._refuse(line, "E018", "parent line was skipped; line skipped", _OUT_DROPPED, indent)

	def _hold_open(self, parent, segs, line, indent):
		"""A field line refused for its value alone holds its level open for
		what is written under it. Called right after the refusal pushed the
		line's level. A path that could not open, or would open past the
		nesting cap, leaves the level dead."""
		at = len(self.stack) - 1
		if self.stack[at] != (indent, _DEAD) or not all(_opens_as_written(g) for g in segs):
			return
		self.lazies = [lz for lz in self.lazies if lz[0] < at]
		depth = 0
		if parent == _LAZY:
			if self.lazies:
				depth = self.lazies[-1][5]
		else:
			up = parent
			while up != _ROOT:
				depth += 1
				up = self.arena[up].parent
		if depth + len(segs) > MAX_DEPTH:
			return
		self.stack[at] = (indent, _LAZY)
		self.lazies.append([at, segs, line, indent, len(self.pending), depth + len(segs)])

	def _open_lazy(self, parent):
		"""The node a line binds under: a _LAZY level, and any _LAZY one it sits
		under, opens here as an empty field, the way its line would have bound
		with nothing after the colon. Its own line and the comments before it
		go with it."""
		if parent != _LAZY:
			return parent
		top = len(self.stack) - 1
		start = top
		while start > 1 and self.stack[start - 1][1] == _LAZY:
			start -= 1
		node = self.stack[start - 1][1]
		for at in range(start, top + 1):
			k = next((j for j in range(len(self.lazies) - 1, -1, -1) if self.lazies[j][0] == at), None)
			if k is None:
				break
			_, segs, line, indent, pend, _ = self.lazies.pop(k)
			# _hold_open let through only a path that opens.
			opened = self._attach_path(node, segs, _empty(), line, indent)
			if opened is not None:
				node = opened
			self.stack[at] = (self.stack[at][0], node)
			count = min(pend, len(self.pending))
			self._give_pending(self._head_of(node, len(segs)), indent, count, "leading")
		return node

	def _under_items(self, parent):
		"""True when a line binding at parent would put a field under stacked
		items: the parent is a list, or a _LAZY level held open under one."""
		node = parent
		if parent == _LAZY:
			start = len(self.stack) - 1
			while start > 1 and self.stack[start - 1][1] == _LAZY:
				start -= 1
			node = self.stack[start - 1][1]
		return 0 <= node < len(self.arena) and self.arena[node].star_list

	def _through_items(self, parent, segs):
		"""True when a dotted path reaches stacked items through an index before
		its last segment, as `srv(0).tls: on` does after `srv:` and `- a`. Its
		field would go under the list, as the line under `srv(0):` would. Only
		an index selects a list, and it never creates, so a step that finds
		nothing ends the walk."""
		steps = segs[:-1]
		if not any(s.selector is not None and s.selector[0] == "idx" for s in steps):
			return False
		node = self._held_node(parent)
		if node is not None:
			node = self._array_opens(node)
		for seg in steps:
			if node is not None:
				node = self._found_step(node, seg)
			if node is None:
				return False
			if self.arena[node].star_list:
				return True
			node = self._array_opens(node)
		return False

	def _held_node(self, parent):
		"""The node a line binds under, found without opening it: a _LAZY level,
		and any _LAZY one it sits under, as _open_lazy() would open them. None
		when that would create one."""
		if parent != _LAZY:
			return parent
		start = len(self.stack) - 1
		while start > 1 and self.stack[start - 1][1] == _LAZY:
			start -= 1
		node = self._array_opens(self.stack[start - 1][1])
		for lz in self.lazies:
			if lz[0] < start:
				continue
			for seg in lz[1]:
				if node is not None:
					node = self._found_step(node, seg)
				if node is not None:
					node = self._array_opens(node)
		return node

	def _index_miss(self, parent, segs):
		"""The index segment of a line's path that selects no instance among
		those bound before it (E003), walked as _attach_path() will walk it,
		creating nothing, as its position. A step that would create a field
		leaves every index after it nothing to select. Judged before anything
		opens, so a kept line opens none of its path's fields."""
		if not any(_by_index(s) for s in segs):
			return None
		node = self._held_node(parent)
		if node is not None:
			node = self._array_opens(node)
		for i, seg in enumerate(segs):
			found = None if node is None else self._found_step(node, seg)
			if not _by_index(seg):
				node = found
				continue
			if found is None:
				return i
			node = self._array_opens(found) if i + 1 < len(segs) else found
		return None

	def _array_opens(self, node):
		"""The node _array_under() leaves a field under `node` to bind in, found
		without moving anything. None when it would create one."""
		nd = self.arena[node]
		if node == _ROOT or nd.star_list or nd.value.kind != "array":
			return node
		empty = self._empty_child(nd.parent, nd.name)
		mark = self.array_lines.get(node)
		if empty is not None or (mark is None and node in self.listed):
			return empty
		if mark is not None and self._beside(mark, nd) and 1 <= mark[0] <= len(self.src):
			return None
		return node

	def _found_step(self, cur, seg):
		"""The child one path step selects under `cur` without creating it."""
		if not 0 <= cur < len(self.arena):
			return None
		sel = seg.selector
		if sel is None:
			return self._empty_child(cur, seg.name)
		if sel[0] == "val":
			return self._find_by_value(cur, seg.name, sel[1])
		if sel[0] == "idx":
			seen = 0
			for c in self._kids(cur):
				if self.arena[c].name == seg.name:
					if seen == sel[1]:
						return c
					seen += 1
		return None

	def _empty_child(self, cur, name):
		"""The child named `name` with no value that _select_or_create() would
		select for a path step, without creating it."""
		cmap = self.child_map[cur]
		return cmap.get(_merge_key(name, _empty())) if cmap is not None else None

	def _head_of(self, node, nsegs):
		"""The node a path's first segment bound, from the one its last did."""
		head = node
		for _ in range(1, nsegs):
			head = self.arena[head].parent
		return head

	def _new_ground(self, node, nsegs):
		"""The node of the first name on a path whose block the last bound line isn't in. `node` is the one the path's last name bound, and it's returned when there's no such name."""
		n = self.last_bound
		at = self._depth_of(node)
		deep = self._depth_of(n)
		top = name = node
		for _ in range(nsegs):
			while deep > at:
				n = self.arena[n].parent
				deep -= 1
			if n == name:
				break
			top = name
			name = self.arena[name].parent
			at -= 1
		return top

	def _depth_of(self, node):
		"""How many levels down from the root the node is."""
		deep = 0
		while node != _ROOT:
			node = self.arena[node].parent
			deep += 1
		return deep

	def _read_under(self, parent):
		"""The child of `parent` that the pending comments were read under, or _ROOT when the last bound line isn't in its block."""
		n = self.last_bound
		while n != _ROOT and self.arena[n].parent != parent:
			n = self.arena[n].parent
		return n

	def _opened_again(self):
		"""True when the last bound line named a node an earlier line made, so it opened that one's block again."""
		return bool(self.folded) and self.folded[-1][0] == self.last_bound

	def _child_above(self, node, line):
		"""The last child that the node's parent had before the line that bound the node, or _NIL."""
		kids = self.arena[self.arena[node].parent].children
		if self.arena[node].line != line:
			return kids[-1]
		if self.kin_seq:
			return self.kin_prev[node]
		return kids[-2] if len(kids) > 1 else _NIL

	def _give_set_off(self, node, nsegs, line, indent, blank):
		"""The pending comments a blank sets off from the field line that just bound node go to the field they were read under, as its trailing lines, or with none in the block, to the parent as the lines that open it. For a dotted line, the block is the one with the first name whose own block the line above isn't in (2026122416312715). Returns the blank the line still has: one that sets a run off from a new name goes above that name."""
		p = self.pending
		if p and nsegs == 1 and self.arena[node].line == line and self.arena[node].parent == self.last_bound and self._opened_again() and all(pn.text.startswith("#") for pn in p):
			p[0].blank_before = True
		cut = _set_off(len(p), blank, lambda k: (p[k].text.startswith("#"), p[k].blank_before))
		if cut == 0:
			return blank
		top = self._new_ground(node, nsegs)
		parent = self.arena[top].parent
		above = self._child_above(top, line)
		if above != _NIL:
			under = self._read_under(parent)
			if under == _ROOT:
				# The block was opened again, so they open it a second time, under the last child it has.
				p[0].blank_before = True
				under = above
			self._give_pending(under, indent, cut, "after")
			self.tails.add(under)
		else:
			self._give_pending(parent, indent, cut, "head")
		if top == node or self.arena[top].line != line:
			return blank
		# A kept field line goes above that name with the blank it has.
		if any(_is_field(pn.text) for pn in p):
			return blank
		self.arena[top].blank_before = True
		if not p:
			return False
		p[0].blank_before = False
		return blank

	def _give_pending(self, node, indent, count, site):
		"""The first `count` pending lines become the node's leading lines, the
		lines inside its block after its children, its trailing lines, or the
		lines that open its block."""
		if count == 0:
			return
		t = self.arena[node]._triv()
		target = {"inside": t.inside, "after": t.after, "head": t.head}.get(site, t.leading)
		chain: list[tuple[str, int]] = []
		held: list[tuple[str, int]] = []
		for pn in self.pending[:count]:
			target.append(_Lead(pn.text, pn.blank_before, _comment_depth(chain, held, indent, pn.text, pn.indent), pn.line))
		del self.pending[:count]
		self.pend_marks = [(max(m[0] - count, 0), m[1]) for m in self.pend_marks]
		for lz in self.lazies:
			lz[4] = max(lz[4] - count, 0)

	def _skip_field_line(self, lines, i, indent, tok):
		"""Where the parse resumes after a refused field line. Every arm that
		skips one comes through here, so a skipped line whose value opens a raw
		block takes the body with it: read as lines, the body would bind or be
		refused line by line, and its closing fence would open a block that runs
		to the end of the file. A line whose path did not parse takes it too,
		when a fence follows its colon (_line_fence)."""
		fence = _line_fence(tok)
		if fence is None:
			return i + 1
		return self._consume_raw(lines, i + 1, i + 1, indent, fence)[1]

	def _keep_body(self, lines, i, indent, tok):
		"""_skip_field_line() for a line the refusal just kept: the body is kept
		too, on the end of the line's text, so a save writes it back under its
		line and the load still holds one kept line for it. As in a field's
		block, the closing fence's indent comes off each body line, and the
		body goes one level under the line when it is written. A block that
		never closed gets its closing fence, or whatever a save writes after it
		would read as its body."""
		fence = _line_fence(tok)
		if fence is None:
			return i + 1
		ch, length = fence[0], fence[1]
		nxt = self._consume_raw(lines, i + 1, i + 1, indent, fence)[1]
		closed = nxt > i + 1 and _is_fence_close(lines[nxt - 1], ch, length)
		if closed:
			fence_line = lines[nxt - 1]
			body, nest, close = lines[i + 1:nxt - 1], _leading_ws(fence_line), fence_line.strip(" \t")
		else:
			body, nest, close = lines[i + 1:nxt], indent, ch * length
		if not self.pending:
			return nxt
		p = self.pending[-1]
		p.text = "\n".join([p.text, *(_strip_common(ln, nest) for ln in body), close])
		if nxt > i + 1:
			self.ends.append((i + 1, nxt))
		return nxt

	def _attach_path(self, parent, segs, value, line, indent):
		"""Walk path segments under `parent`, select-or-creating; returns the node
		for the last segment with `value`. None aborts the line (diagnosed)."""
		self._close_list()
		if parent != _ROOT and not self.arena[parent].star_list and self.arena[parent].value.kind == "array":
			parent = self._array_under(parent)
		# Nesting cap: parent depth plus the segments this line adds. Checked
		# before any node is created so a rejected line leaves nothing behind.
		parent_depth = 0
		up = parent
		while up != _ROOT:
			parent_depth += 1
			up = self.arena[up].parent
		if parent_depth + len(segs) > MAX_DEPTH:
			self._refuse(line, "E016", f"nesting deeper than {MAX_DEPTH} levels; line skipped", _OUT_DROPPED, indent)
			return None
		cur = parent
		last = len(segs) - 1
		for i, seg in enumerate(segs):
			is_last = i == last
			sel = seg.selector
			if sel is not None and sel[0] == "val":
				# Same escape-applied display predicate resolution uses, so a
				# selector also selects an array-valued instance instead of
				# creating a spurious second one - via the disp_map accelerator
				# (the inline spelling was quadratic in siblings without it).
				# Create only when nothing matches.
				# A quoted selector is scalar-only, so it is the one that needs
				# the fallback scan: the accelerator keeps just the first same-
				# display child, which may be the non-scalar one. An unquoted
				# selector takes whatever the accelerator holds and does not scan,
				# so it can bind a raw block where a quoted selector picks the
				# scalar sibling.
				found = self._find_by_value(cur, seg.name, sel[1])
				if found is not None:
					cur = found
				else:
					disc = _cell([_new_scalar(sel[1])])
					cur = self._select_or_create(cur, seg.name, seg.name_src, disc, line)
				if is_last and not value.is_empty():
					# `a.b(X): v` - the discriminator is the value; a second
					# value has nowhere unambiguous to go.
					self._refuse(line, "E002", f"value after selector on '{_diag_name(seg.name)}' ignored", _OUT_VALUE_DROPPED, indent)
			elif sel is not None and sel[0] == "idx":
				k = sel[1]
				found = None
				seen = 0
				for c in self._kids(cur):
					if self.arena[c].name == seg.name:
						if seen == k:
							found = c
							break
						seen += 1
				if found is not None:
					if self.pairs is not None and self.pairs.wrote and self.arena[found].line >= self.pairs.first:
						self.pairs.index = True
					# A bare number picks by position, so where another instance
					# has it as its value, that may be the one meant (H010).
					named = self._find_by_value(cur, seg.name, str(k))
					if named is not None and named != found:
						self._diag(Diagnostic(line, Severity.Hint, _index_not_value(k, seg.name), "H010"))
					cur = found
					# A field through an index onto an array line goes as one on
					# the line under `srv(0):` does (E028).
					if not is_last and not self.arena[cur].star_list and self.arena[cur].value.kind == "array":
						cur = self._array_under(cur)
				else:
					# _index_miss() keeps a parsed line with one first (E003).
					self._refuse(line, "E003", f"no instance {k} of '{_diag_name(seg.name)}'", _OUT_DROPPED, indent)
					return None
				if is_last and not value.is_empty():
					# Same as the value selector: the instance is already chosen,
					# so a trailing value has nowhere to bind.
					self._refuse(line, "E002", f"value after selector on '{_diag_name(seg.name)}' ignored", _OUT_VALUE_DROPPED, indent)
			elif sel is not None and sel[0] == "wild":
				# _name_fault keeps a parsed line with one first (E004).
				self._refuse(line, "E004", "wildcard selector is query-only", _OUT_DROPPED, indent)
				return None
			elif not is_last:
				cur = self._select_or_create(cur, seg.name, seg.name_src, _empty(), line)
			else:
				parent = cur
				before = len(self.arena)
				if self.pairs is not None:
					value = self._paired(cur, seg.name, value, line)
				cur = self._select_or_create(cur, seg.name, seg.name_src, value, line)
				# Two separately-written bindings just combined: legal (the
				# merge rule), but only the parser can see it happened, so
				# say so. Adjacent re-mentions (still the newest binding at
				# this scope) and selector/path-intermediate merges stay
				# silent - those are the deliberate redundant-path idiom.
				# Under a hinted container the newest-child pass does not
				# apply to children the earlier region wrote: those merges
				# combine the same two regions, so every level reports.
				if cur < before and self.arena[cur].line != line:
					non_last = self.arena[parent].children[-1] != cur
					reopen_line = self.reentered.get(parent)
					cross_region = reopen_line is not None and self.arena[cur].line < reopen_line
					if non_last or cross_region:
						at = self.arena[cur].line
						self._diag(Diagnostic(
							line, Severity.Hint,
							f"{_h002_head(seg.name)}line {at}, since lines with the same name and value combine",
							"H002"))
						self.reentered[cur] = line
		return cur

	def _paired(self, parent, name, value, line):
		"""The list a scalar line is read as, where the pass before had a list of it alone at the same path, else the value as it is. A scalar there already is one the fold can't write, and the line is part of it."""
		pairs = self.pairs
		if pairs is None or value.kind != "cell" or not pairs.plain:
			return value
		cmap = self.child_map[parent]
		if cmap is not None and _merge_key(name, value) in cmap:
			return value
		path = []
		up = parent
		while up != _ROOT:
			path.append(up)
			up = self.arena[up].parent
		at = _ROOT
		for n in reversed(path):
			was = pairs.at.get(n)
			if was is None or was[0] != at:
				was = pairs.at[n] = (at, pairs.kids.get((at, _merge_key(self.arena[n].name, self.arena[n].value))))
			at = was[1]
			if at is None:
				return value
		text = value.els[0].text
		listed = _array(value.els[:1])
		if (at, _merge_key(name, listed)) not in pairs.kids:
			return value
		if not pairs.wrote:
			pairs.first = line
		pairs.wrote[line] = (parent, name, text, _emit_array(value.els[:1]))
		return listed

	def _find_by_value(self, cur, name, text):
		"""The child of `cur` named `name` whose one plain value is the selector
		text (escapes applied), or None."""
		want = text
		dmap = self.disp_map[cur]
		found = dmap.get((name, want)) if dmap is not None else None
		if found is not None and not _single_scalar(self.arena[found].value):
			found = None
		if found is None:
			# The display map keeps only the first same-display child, which may
			# be a raw block where the selector wants the scalar. A scalar child
			# with this text is exactly the one-element value the merge map is
			# keyed on, so ask that map: a scan of every sibling was the same
			# answer, quadratic on the create path.
			cmap = self.child_map[cur]
			if cmap is not None:
				return cmap.get(_merge_key(name, _cell([_new_scalar(want)])))
		return found

	def _consume_raw(self, lines, i, open_line, open_indent, fence):
		"""Consume raw-block content after an opening fence. Returns (value, next
		line index). The closing fence's indent is stripped from each content
		line (the opening line's when the block never closes); the rest is
		content."""
		ch, length, info = fence
		content = []
		nest = open_indent
		closed = False
		while i < len(lines):
			if _is_fence_close(lines[i], ch, length):
				# The closing fence's indent is the nesting; everything a content
				# line has past it is content, so a body whose lines all
				# share an indent keeps it (a writer-built block depends on that).
				nest = _leading_ws(lines[i])
				closed = True
				i += 1
				break
			content.append(lines[i])
			i += 1
		if not closed:
			self._err(open_line, "E005", "unterminated raw block")
		stripped = [_strip_common(ln, nest) for ln in content]
		return _raw("\n".join(stripped), info, ch, length), i

	def _bind_block(self, parent, value, line, indent):
		"""A bare fence line is a value line for its parent field: fills an empty
		value, else creates a new instance of that field (the repeated-leaf rule).
		Returns the node the block ended up on (None = no parent, diagnosed)."""
		if parent == _ROOT:
			self._refuse(line, "E006", "raw block with no parent field", _OUT_DROPPED, indent)
			return None
		self._close_list()
		if self.arena[parent].value.is_empty():
			pnode = self.arena[parent]
			old_key = _merge_key(pnode.name, pnode.value)
			old_disp = (pnode.name, _disp_key(pnode.value))
			pnode.value = value
			return self._remap_child(parent, old_key, old_disp)
		name = self.arena[parent].name
		name_src = self.arena[parent].name_src
		grandparent = self.arena[parent].parent
		return self._select_or_create(grandparent, name, name_src, value, line)

	def _list_full(self, parent):
		"""True when the parent's stacked list already holds as many items as
		the caller's element cap allows, so another item line is refused
		(E021)."""
		# A held-open level has no node yet, and its index is past the arena.
		if not self.max_elements or parent == _ROOT or parent >= len(self.arena):
			return False
		nd = self.arena[parent]
		return not nd.children and nd.star_list and nd.value.kind == "array" and len(nd.value.els) >= self.max_elements

	def _refuse_capped(self, line, indent):
		self._refuse(line, "E021", f"array longer than {self.max_elements} elements; line skipped", _OUT_DROPPED, indent)

	def _add_star_element(self, parent, tok, s, line, indent):
		"""One stacked-list item (`- scalar`) appends to the parent's array.
		True when it joined the list."""
		piece = tok.elements[0]
		# _item_fault kept an empty one (E009).
		el = _element_of(piece, s)
		if el is None:
			return False
		clash = _unit_clash(self.arena[parent].name, el.text)
		# Element cap: each element line past it is refused on its own, the way
		# any other bad element line is. Only a line that would join the list:
		# the item arm kept one under a field with a value (E011), cap or not.
		if self._list_full(parent):
			self._refuse_capped(line, indent)
			return False
		node = self.arena[parent]
		if node.value.kind == "empty":
			self._close_list()
			self.star_open = (parent, _merge_key(node.name, node.value), (node.name, _disp_key(node.value)))
			node.value = _array([el])
			node.star_list = True
		else:
			# The item arm kept any other value's item (E011).
			if self.star_open is None or self.star_open[0] != parent:
				self._close_list()
				old_key = _merge_key(node.name, node.value)
				old_disp = (node.name, _disp_key(node.value))
				self.star_open = (parent, old_key, old_disp)
			node.value.els.append(el)
		if clash is not None:
			self._diag(Diagnostic(line, Severity.Hint, clash, "H005"))
		# A kept element holds its column as a dropped one does, with the field
		# as that level's node: a line written deeper binds where it always did,
		# and a line back at the element's column is its sibling, where no level
		# had been opened there and every later sibling was E012 (20260918b
		# item 28).
		self.stack.append((indent, parent))
		return True

	def _keep_among(self, parent, indent):
		"""Lines waiting for the list item that just joined sat among the
		list's items, so they stay there, comments and kept lines alike."""
		if not self.pending:
			return
		node = self.arena[parent]
		if node.value.kind != "array":
			return
		before = len(node.value.els) - 1
		among = node._triv().among
		chain: list[tuple[str, int]] = []
		held: list[tuple[str, int]] = []
		for p in self.pending:
			among.append((before, _Lead(p.text, p.blank_before, _comment_depth(chain, held, indent, p.text, p.indent))))
		self.pending = []
		self.pend_marks = []

	def _emit_repeated_leaf_hints(self):
		"""Legal input that looks like a common mistake: a field repeating as a bare
		scalar leaf. Mandatory hint per spec (never fails a load). A block opened
		again by a line with no value, whose children then repeat ones from
		before it, gets H009 on that line too: 2 plain blocks became one."""
		hints = []
		# Node -> the later lines that opened it again, each with no value.
		reopens: dict = {}
		for n, line, _ in self.folded:
			if line != self.arena[n].line and self.arena[n].value.kind == "empty":
				reopens.setdefault(n, []).append(line)
		for parent in range(len(self.arena)):
			children = self.arena[parent].children
			if len(children) < 2:
				continue
			opens = sorted(set(reopens.pop(parent, ())))
			# Per re-open line: the repeating names under it, and the value of
			# the first one's earliest line, for the example.
			joined: list = [[[], ""] for _ in opens]
			# Group by name in first-appearance order: hint order must be
			# deterministic or the cross-binding check can't compare `check` output.
			# The member list is made only when a name repeats. Nearly every
			# name is seen once, and a list per child was most of what this
			# pass allocated.
			by_name: list = []
			group_of: dict = {}
			for c in children:
				name = self.arena[c].name
				g = group_of.get(name)
				if g is None:
					group_of[name] = len(by_name)
					by_name.append([name, c, None])
				elif by_name[g][2] is None:
					by_name[g][2] = [by_name[g][1], c]
				else:
					by_name[g][2].append(c)
			for name, _, group in by_name:
				if group is None:
					continue
				all_scalar_leaves = all(
					not self.arena[c].children
					and self.arena[c].value.kind == "cell"
					for c in group
				)
				if not all_scalar_leaves:
					continue
				line = max(self.arena[c].line for c in group)
				shown = _diag_list((_diag_value(self.arena[c].value) for c in group), len(group))
				message = f"{_h001_head(name)}[{shown}]'?{_diag_more(len(group))}"
				spellings = list(dict.fromkeys(self.arena[c].name_src for c in group))
				if len(spellings) > 1:
					names = _diag_list((f"'{_diag_name(a)}'" for a in spellings), len(spellings))
					message += f" - {names}{_diag_more(len(spellings))} are spellings of one name, since names ignore case"
				hints.append((line, message, "H001"))
				if not opens:
					continue
				# A member past re-open k, with one before it: the block that
				# line opened repeats a child from before.
				first = min(group, key=lambda c: self.arena[c].line)
				earliest = self.arena[first].line
				for c in group:
					k = bisect.bisect_left(opens, self.arena[c].line)
					if k == 0 or earliest >= opens[k - 1]:
						continue
					j = joined[k - 1]
					if not j[0] or j[0][-1] != name:
						if not j[0]:
							j[1] = _diag_value(self.arena[first].value)
						j[0].append(name)
			for k, (names, example) in enumerate(joined):
				if not names:
					continue
				shown = _diag_list((_h009_item(n) for n in names), len(names))
				verb = "repeats" if len(names) == 1 else "repeat"
				block = _diag_name(self.arena[parent].name)
				hints.append((opens[k], (
					f"{shown}{_diag_more(len(names))} {verb} in '{block}', since this line and line "
					f"{self.arena[parent].line} both open it with no value, so they are one block - "
					f"for separate blocks, give each a value, as in '{block}: {example}'"
				), "H009"))
		for line, message, code in hints:
			self._diag(Diagnostic(line, Severity.Hint, message, code))

	def parse(self, text: str, strictness: Strictness) -> Document:
		# UTF-8 BOM strip, then split keeping raw lines (CR stripped per line).
		if text.startswith("﻿"):
			text = text[1:]
		# Read before the text is cut into lines, as the reference does.
		stamp = _format_line_read(text)
		newer = _names_newer(stamp)
		hint = _stamp_hint(stamp)
		if hint is not None:
			self._diag(hint)
		# The whole trailing CR run goes, not just one: a raw block keeps its
		# content untrimmed, so a line left ending in CR would be written back as
		# CRLF and read as neither - the one shape where the count is visible.
		# No cap counts a blank line, so this list is what a file of them
		# costs. Trimmed in place, as a second list beside it doubled that.
		lines = text.split("\n")
		if "\r" in text:
			for k, ln in enumerate(lines):
				if ln.endswith("\r"):
					lines[k] = ln.rstrip("\r")
		# A newline-terminated text splits into one more piece than it has
		# lines. An unterminated raw block took that empty tail as a body line,
		# so the same last line read differently with and without its newline,
		# which the grammar says are one document.
		if text.endswith("\n"):
			lines.pop()
		self.src = lines
		i = 0
		nlines = len(lines)
		tok = Tokens(self.max_elements)
		locate = _locate_in  # a local, once per line
		while i < nlines:
			# Node cap: reported at the first line not parsed, so the count can
			# overshoot by at most one line's path. The unparsed remainder
			# counts as lost, which is what keeps save_file from writing a
			# silently truncated document. With only blanks left nothing
			# stopped, so nothing reports.
			if self.max_nodes and len(self.arena) - 1 + self.held > self.max_nodes:
				if any(_trim_wsp(rl) for rl in lines[i:]):
					self._refuse(i + 1, "E020", f"node cap of {self.max_nodes} exceeded; parse stopped", _out_stopped(lines[i:]), "")
				break
			lineno = i + 1
			line = _trim_wsp_end(lines[i])
			rest = line.lstrip(" \t")
			indent = line[:len(line) - len(rest)]
			# A carriage return is a blank but never indent, so a run of blanks
			# holding one comes off the front of the rest instead.
			rest = rest.lstrip(_WSP)
			lead = len(line) - len(indent) - len(rest)
			if not rest:
				self.saw_blank = True
				i += 1
				continue
			# Whole-line comment: hold it for the next line that binds a node.
			# It consumes a pending blank into its own flag, so a blank between
			# comment-only regions survives the round-trip.
			if rest.startswith("#"):
				self.held += 1
				self.pending.append(_Pend(rest, indent, self.saw_blank, lineno))
				self.saw_blank = False
				i += 1
				continue
			# A kept misplaced line holds only the lines written under it.
			h = self.kept_hold
			if h is not None and not (len(indent) > len(h) and indent.startswith(h)):
				self.kept_hold = None
			# Any other line consumes the pending blank; only a field line that
			# binds turns it into grouping.
			had_blank = self.saw_blank
			self.saw_blank = False
			# A binding line claims the pending comments - but deeper-written
			# ones hang on their own block first. A line refused for where it
			# sits closes nothing, so it leaves them for the next line: kept,
			# its indent would measure the levels differently on a reload, and
			# dropped, a reload never sees it.
			found = locate(self.stack, indent)
			if found[0] is not None and found[0] != _DEAD:
				self._hang_deeper_pending(indent, had_blank)
			# Child-indent fence: a value line for its parent field. The fence
			# and its info string are the value; a comment may follow them.
			fence = None
			if rest[0] == "`" or rest[0] == "~":
				fence = _child_fence(rest, tok)
			if fence is not None:
				self._hint_glued(lineno, tok)
				comment = tok.src[tok.comment:].decode("utf-8", "surrogatepass") if tok.comment is not None else ""
				parent = self._resolve_parent(indent, found)
				value, nxt = self._consume_raw(lines, i + 1, lineno, indent, fence)
				if parent is None:
					# The body goes with its fence: parsed live, it would read as
					# root bindings and the closing fence would open a second block.
					self._refuse(lineno, "E012", "indentation matches no open level", _OUT_DROPPED, indent)
					i = nxt
					continue
				if parent == _DEAD:
					self._skip_under_dead(lineno, indent)
				elif tok.capped:
					# The block goes with its line, or the body would read as live
					# lines.
					self._refuse(lineno, "E021", f"array longer than {self.max_elements} elements; line skipped", _OUT_DROPPED, indent)
				elif parent == _LAZY and self._under_items(parent):
					# It would open a field under the list. The block goes with
					# it, as with a field line there.
					self._refuse(lineno, "E001", "field mixed with list elements", _OUT_DROPPED, indent)
				else:
					parent = self._open_lazy(parent)
					# The fence binds its field again, so a kept field line
					# before it, which sits under that field, stays in the
					# block, with the comments before it. A misplaced line
					# never hangs on a block, so it waits for the next line.
					# The root goes first: with no field over the block, every line before it still waits (2026122300393384).
					k = None if parent == _ROOT else next((j for j in range(len(self.pending) - 1, -1, -1) if _is_field(self.pending[j].text)), None)
					base = next((ind for ind, n in reversed(self.stack) if n == parent), None)
					if parent != _ROOT and k is not None and base is not None:
						moved = [p for p in self.pending[:k + 1] if not p.text.startswith((" ", "\t"))]
						misplaced = [p for p in self.pending[:k + 1] if p.text.startswith((" ", "\t"))]
						self.pending[:k + 1] = moved + misplaced
						self._give_pending(parent, base, len(moved), "inside")
					# The line the block belongs to, which a fold of the filled field leaves.
					filled = self.arena[parent].line if parent != _ROOT and self.arena[parent].value.is_empty() else None
					node = self._bind_block(parent, value, lineno, indent)
					if node is not None:
						self.ends.append((self.arena[node].line if filled is None else filled, nxt))
						self._attach_trivia(node, indent, comment)
				i = nxt
				continue
			# Stacked-list item: `-` then a blank or the end. A bare name
			# starts with a letter, so no field line starts that way. A `-`
			# alone is an empty item (E009), so a kept one, written back with
			# its blank trimmed, reloads as the same line.
			item = _is_item(rest)
			if item or rest.startswith("*"):
				if item:
					tokenize_value(rest, 1, Rules.Current, tok)
					self._hint_glued(lineno, tok)
					parent = self._resolve_parent(indent, found)
					if parent is None:
						self._misplaced(lineno, "E012", indent, rest, had_blank, False)
						i += 1
						continue
					if parent == _DEAD:
						self._misplaced(lineno, "E018", indent, rest, had_blank, False)
						i += 1
						continue
					# An item past the cap is refused for that, whatever its
					# value. A good one finds out where it would join.
					f = _item_fault(tok, tok.src)
					if f is not None:
						if self._list_full(parent):
							self._refuse_capped(lineno, indent)
						else:
							self._refuse(lineno, f.code, f.msg, _out_retained(_trim_wsp_end(rest), had_blank), indent)
						i += 1
						continue
					# Opened here, a line held open under stacked items would be a
					# field under the list.
					if parent == _LAZY and self._under_items(parent):
						self.kept_any = True
						self._refuse(lineno, "E001", "field mixed with list elements", _out_retained(_trim_wsp_end(rest), had_blank), indent)
						i += 1
						continue
					parent = self._open_lazy(parent)
					# Uniform-or-nothing (spec): an item after field children is
					# kept, as a field after items is (E001).
					if parent != _ROOT and self.arena[parent].children:
						self.kept_any = True
						self._refuse(lineno, "E008", "list element mixed with field children", _out_retained(_trim_wsp_end(rest), had_blank), indent)
						i += 1
						continue
					# No field above it, or one with a value already: kept the same
					# way. Nothing the item says is wrong, so the emitter asks the
					# reload before it writes one.
					code = None
					if parent == _ROOT:
						code, msg = "E007", "list element with no parent field"
					else:
						nd = self.arena[parent]
						if nd.value.kind != "empty" and not (nd.star_list and nd.value.kind == "array"):
							code, msg = "E011", "field already has a value; list element ignored"
					if code is not None:
						self.kept_any = True
						self._refuse(lineno, code, msg, _out_retained(_trim_wsp_end(rest), had_blank), indent)
						i += 1
						continue
					# Elements have no node of their own; trivia rides the field.
					comment = tok.src[tok.comment:].decode("utf-8", "surrogatepass") if tok.comment is not None else ""
					if self._add_star_element(parent, tok, tok.src, lineno, indent):
						self._keep_among(parent, indent)
						# A comment on an item stays on its item.
						if comment and self.arena[parent].value.kind == "array":
							self.arena[parent]._triv().notes.append((len(self.arena[parent].value.els) - 1, comment))
							comment = ""
					head = self.arena[parent].line
					if self.ends and self.ends[-1][0] == head:
						self.ends[-1] = (head, lineno)
					else:
						self.ends.append((head, lineno))
					self._attach_trivia(parent, indent, comment)
					i += 1
					continue
				parent = self._resolve_parent(indent, found)
				if parent is None:
					self._misplaced(lineno, "E012", indent, rest, had_blank, False)
					i += 1
					continue
				if parent == _DEAD:
					self._misplaced(lineno, "E018", indent, rest, had_blank, False)
					i += 1
					continue
				# The old item marker. Content-malformed at any position, so safe
				# to retain, and the items around it still load. The BOM
				# exception the field arm makes cannot apply here: this line
				# starts with the '*' that brought us in.
				self._refuse(lineno, "E013", "a list item is written '- ' now rather than '*'", _out_retained(_trim_wsp_end(rest), had_blank), indent)
				i += 1
				continue
			# Field line.
			tokenize(rest, ":", False, Rules.Current, tok)
			self._hint_glued(lineno, tok)
			s = tok.src
			comment = s[tok.comment:].decode("utf-8", "surrogatepass") if tok.comment is not None else ""
			parent = self._resolve_parent(indent, found)
			if parent is None:
				self._misplaced(lineno, "E012", indent, rest, had_blank, _line_fence(tok) is not None)
				i = self._skip_field_line(lines, i, indent, tok)
				continue
			if parent == _DEAD:
				self._misplaced(lineno, "E018", indent, rest, had_blank, _line_fence(tok) is not None)
				i = self._skip_field_line(lines, i, indent, tok)
				continue
			try:
				segments, value_text = _path_of(tok, s)
			except _PathError as e:
				# Content-malformed at any position, so retained - except a line
				# led by a BOM, which the file-start strip would rewrite into
				# something that can bind.
				bom = rest.startswith("\ufeff")
				out = _OUT_DROPPED if bom else _out_retained(_trim_wsp_end(rest), had_blank)
				# The column counts bytes from the line start, so all four
				# bindings report it the same on non-ASCII text. The indent
				# and the blank run after it are blanks only, so their lengths
				# are their byte counts.
				col = len(indent) + lead + (tok.fault[0] if tok.fault else 0) + 1
				self._refuse(lineno, "E014", f"malformed line skipped: {e.args[0]}, at column {col}", out, indent)
				i = self._skip_field_line(lines, i, indent, tok) if bom else self._keep_body(lines, i, indent, tok)
				continue
			nxt = i + 1
			# A line that reads only one way, or no way, is kept verbatim
			# rather than read with a guess: a malformed array, an open quote, a
			# bad escape, a tab, a quote or a loose colon, a bare comma, or a
			# bare name that breaks the spelling rule. The path and the name are
			# judged before the cap, and the value after it, so a line past the
			# cap is E021 whatever its value. When the name still reads, the
			# lines under it still load, under the path opened empty.
			f = _name_fault(tok)
			if f is None and not tok.capped:
				f = _value_side_fault(tok)
			self._close_list()
			listed = self._under_items(parent) or self._through_items(parent, segments)
			if f is not None:
				msg = f.msg if f.at is None else f"{f.msg}, at column {len(indent) + lead + f.at + 1}"
				self._refuse(lineno, f.code, msg, _out_retained(_trim_wsp_end(rest), had_blank), indent)
				if f.opens:
					self._hold_open(parent, segments, lineno, indent)
				# Only a fault in the name leaves a fence to read here.
				i = self._keep_body(lines, i, indent, tok)
				continue
			# Element cap: the whole line is refused, so a capped load never
			# holds a truncated array that would read as the document's
			# value. The scan stopped at the cap, so nothing past it was
			# built either, and the value span is empty: this has to come
			# before the value is read, or the line would bind as empty.
			if tok.capped:
				self._refuse(lineno, "E021", f"array longer than {self.max_elements} elements; line skipped", _OUT_DROPPED, indent)
				i = self._skip_field_line(lines, i, indent, tok)
				continue
			# A field under stacked items, or one that would open a field there
			# through a line held open: kept, so a list never has a field
			# under it. One that opens a raw block is dropped with it, as a
			# misplaced one is: moved where it binds, it could not be written
			# as a comment.
			if listed:
				if _line_fence(tok) is not None:
					self._refuse(lineno, "E001", "field mixed with list elements", _OUT_DROPPED, indent)
					i = self._skip_field_line(lines, i, indent, tok)
					continue
				self.kept_any = True
				if tok.array is not None:
					self.kept_arrays = True
				self._refuse(lineno, "E001", "field mixed with list elements", _out_retained(_trim_wsp_end(rest), had_blank), indent)
				i += 1
				continue
			# An index that selects no instance bound before it: kept the same
			# way, since an instance written above it later would make it bind.
			miss = self._index_miss(parent, segments)
			if miss is not None:
				if self.pairs is not None and self.pairs.wrote:
					self.pairs.index = True
				msg = _no_instance(tok, segments, miss)
				if _line_fence(tok) is not None:
					self._refuse(lineno, "E003", msg, _OUT_DROPPED, indent)
					i = self._skip_field_line(lines, i, indent, tok)
					continue
				self.kept_any = True
				self._refuse(lineno, "E003", msg, _out_retained(_trim_wsp_end(rest), had_blank), indent)
				i += 1
				continue
			# The verbatim value span, kept for reads' `raw` (only the plain
			# scalar/inline-array case has a one-line source spelling).
			src_text = None
			if value_text is None:
				# A clean path with no colon is the one defined repair: the
				# obvious intent is that path with an empty value.
				self._err(lineno, "E015", "missing colon; repaired as an empty value")
				value = _empty()
			elif value_text == "":
				value = _empty()
			else:
				fence = _fence_open(value_text)
				if fence is not None:
					# Same-line fence spelling.
					value, nxt = self._consume_raw(lines, i + 1, lineno, indent, fence)
				else:
					src_text = value_text
					value = _cell_of_tokens(tok, s)
			# Record only when the bound node holds exactly this line's value
			# (a merge into an equal-valued node keeps the first line's span;
			# a value dropped after a last-segment selector records nothing).
			# A line held open by a kept line keeps its lines as built.
			held_open = parent == _LAZY
			parent = self._open_lazy(parent)
			nsegs = len(segments)
			if self.pairs is not None:
				self.pairs.plain = _one_plain(tok)
			node = self._attach_path(parent, segments, value, lineno, indent)
			if node is not None:
				if not held_open:
					had_blank = self._give_set_off(node, nsegs, lineno, indent, had_blank)
				if src_text is not None and _unit_named(self.arena[node].name):
					for p in tok.elements:
						clash = _unit_clash(self.arena[node].name, _piece_text(p, tok.src))
						if clash is not None:
							self._diag(Diagnostic(lineno, Severity.Hint, clash, "H005"))
							break
				# The bound node usually holds the very object just parsed, so
				# identity settles it and neither key gets built. The key
				# compare is only needed when a merge ended up on an equal-valued
				# node that already existed.
				if src_text is not None and not self.arena[node].src_set and (
					self.arena[node].value is value
					or _value_key(self.arena[node].value) == _value_key(value)
				):
					self.arena[node].src_set = True
					if not _src_matches_display(self.arena[node].value, src_text):
						self.arena[node].src = src_text
				# What the node had before this line, for an array line that
				# turns out to have a field under it.
				# Its blank is the blank above the line, which a re-mention owes
				# the line after it.
				leads, second = len(self.arena[node].leading()), self.arena[node].trailing() != ""
				# A re-mention's blank goes on with what it leaves, in
				# _adopt_folded().
				again = self.arena[node].line != lineno
				if had_blank and not again:
					self.arena[node].blank_before = True
				if nxt > i + 1:
					self.ends.append((lineno, nxt))
				# A kept line before a dotted line sits level with its first
				# segment, so it goes there with the comments before it. Under
				# the last one it would be written deeper and read as a child.
				if nsegs > 1:
					k = next((j for j in range(len(self.pending) - 1, -1, -1) if _is_field(self.pending[j].text)), None)
					if k is not None:
						self._give_pending(self._head_of(node, nsegs), indent, k + 1, "leading")
				rec = len(self.folded) if again else None
				if again:
					self.folded.append([node, lineno, had_blank])
				self._attach_trivia(node, indent, comment)
				self.stack.append((indent, node))
				if self.pairs is not None and tok.array is not None:
					self.pairs.lists[node] = self.pairs.lists.get(node, 0) + 1
				if tok.array is not None or (self.pairs is not None and lineno in self.pairs.wrote):
					note = max(len(self.arena[node].leading()) - 1, 0) if second else None
					self.array_lines[node] = (lineno, leads, note, had_blank, None, rec)
			i = nxt
		# Indented tail comments keep their block; only top-level ones orphan.
		# Before the last list closes, which can fold it into an earlier one:
		# its own comments come first there.
		self._hang_deeper_pending("", False)
		del self.stack[1:]
		self._close_list()
		self.late = False
		for n in self.late_twins:
			# An earlier one of these can have taken it along.
			if not self.kin_seq or self.kin_seq[n] != _NIL:
				nd = self.arena[n]
				self._remap_child(n, _merge_key(nd.name, nd.value), (nd.name, _disp_key(nd.value)))
		for n in list(self.holes):
			self._close_holes(n)
		# Every node, if anything folded. The settle below reads the lines in order.
		if self.kin_seq:
			for nd in self.arena:
				_sort_item_lines(nd)
		self._emit_repeated_leaf_hints()
		# Line order, so a hint found only after the pass (a fold, a repeated
		# leaf) sits with its line. Stable, so two on one line keep the order
		# they were found in. Before the cap entry, which ends the list.
		self.diags.sort(key=lambda d: d.line)
		chain: list[tuple[str, int]] = []
		held: list[tuple[str, int]] = []
		orphans = [_Lead(p.text, p.blank_before, _comment_depth(chain, held, "", p.text, p.indent), p.line) for p in self.pending]
		self.pending = []
		# The one entry past the cap: what was not listed, and whether any of
		# it was an error, so a consumer scanning the list for errors still
		# finds one and a Strict load still fails.
		more = self.unlisted_errors + self.unlisted_hints
		if more:
			self.diags.append(Diagnostic(
				0,  # about the list, not a line
				Severity.Error if self.unlisted_errors else Severity.Hint,
				f"diagnostic cap of {self.max_diags} reached; {more} more not listed, {self.unlisted_errors} of them errors",
				"E022"))
		doc = Document(self.arena, self.diags, strictness, orphans, self.lost)
		doc._ends = self.ends
		doc._dropped = self.dropped
		doc._kept = self.kept_any
		doc._arrays = self.kept_arrays
		doc._kept_owed = self.kept_owed
		doc._newer = newer
		# First, since it moves a blank between 2 fields' comments down, and the ones after it have to put one back there (2026122419225984).
		doc._adopt_folded(self.folded)
		for nd in doc.arena:
			_own_run(nd)
		for p in {doc.arena[t].parent for t in self.tails}:
			_set_off_tails(doc.arena, p, self.tails)
		# After the fold hands on the later lines' blanks, or a run one of those sets off is filed as the next field's.
		for n in range(len(doc.arena)):
			_settle_block(doc.arena, n, 1)
		# After the fold, which can give the first node a blank from a later
		# line and the footer lines read before the ones there.
		_settle_first_blank(doc.arena, doc.orphans)
		doc._settle_kept()
		return doc


# ---------------------------------------------------------------------------
# Document: load, diagnostics, formatter
# ---------------------------------------------------------------------------

_NO_DEFAULT = object()  # get_* sentinel: no call-site default -> must-exist (raises)


class _NameIndex:
	"""The first child of each (parent, name), chained on to the next same-named
	sibling, plus the chain tail so an append is O(1). The key is the exact
	(parent, name) tuple, the same deviation the parser's maps take (see
	_merge_key), so nothing but a same-named sibling can ever be on a chain;
	the lookup still checks the name, as the reference does over its hash."""
	__slots__ = ("first", "last", "next_same")

	def __init__(self, first, last, next_same):
		self.first = first            # (parent, name) -> first child
		self.last = last              # (parent, name) -> last child
		self.next_same = next_same    # per node; _NIL ends the chain

	def append(self, key, node):
		if len(self.next_same) <= node:
			self.next_same.extend([_NIL] * (node + 1 - len(self.next_same)))
		self.next_same[node] = _NIL
		prev = self.last.get(key)
		self.last[key] = node
		if prev is not None:
			self.next_same[prev] = node
		else:
			self.first[key] = node

	# Walks the chain to find the predecessor; a chain is one name's siblings.
	def unlink(self, key, node):
		head = self.first.get(key)
		if head is None:
			return
		nxt = self.next_same[node]
		if head == node:
			if nxt == _NIL:
				del self.first[key]
				del self.last[key]
			else:
				self.first[key] = nxt
		else:
			c = head
			while c != _NIL and self.next_same[c] != node:
				c = self.next_same[c]
			if c == _NIL:
				return
			self.next_same[c] = nxt
			if nxt == _NIL:
				self.last[key] = c
		self.next_same[node] = _NIL


def _name_key(parent, name):
	return (parent, name)


class _Emit:
	"""Canonical text on its way out, with a model of the level stack a reload
	of it will have at this point: the sentinel and one level per tab up to
	`open`, which the last binding line leaves, then what the lines refused
	since then pushed, and the indent of a kept misplaced line that the lines
	under it are kept with."""
	__slots__ = ("out", "open", "tail", "hold", "record", "fell", "verbatim", "near", "flushed", "kept_near", "lv", "lazies", "walked", "lines", "marks", "bodies", "spans", "sites")

	def __init__(self, record):
		self.out: list[str] = []
		self.open = -1
		self.tail: list[tuple[str, int]] = []
		self.hold = None
		# _settle_kept() only: the lines written as comments, where they sit
		# and at what depth, and how many went out as written. Then the nodes
		# the lines since the last binding line came from, each with its place
		# in its parent's list, and those a kept line was modeled through.
		self.record = record
		self.fell: list[tuple[int, str, int, int]] = []
		self.verbatim = 0
		self.near: list[tuple[int, int]] = []
		self.flushed = 0
		self.kept_near: list[tuple[int, int]] = []
		# Per binding depth, whether that node has a `- ` item written yet, a
		# field line under it, and a value an item cannot join, for a kept
		# line refused only for where it sits, and the node with its place in
		# its parent's list. Then the text of each kept line held open since
		# the last binding line, by its indent, and whether a kept line was
		# asked about the instances written before it.
		self.lv: list[list] = []
		self.lazies: list[tuple[str, str]] = []
		self.walked = False
		# to_text_keep_lines() only: where the lines from each source line
		# start (0 for none), each raw body with the tabs its lines are padded
		# with, and where each value is written on its binding line. Positions
		# are indexes into `out`; _emit_marked() makes them offsets.
		self.lines = False
		self.marks: list[tuple[int, int]] = []
		self.bodies: list[tuple[int, int, int]] = []
		self.spans: list[tuple[int, int]] = []
		# _restamp_leads() only: where each comment line starts, as an index
		# into `out`, and its list and place there.
		self.sites: list[tuple[int, int, str, int]] | None = None

	def mark(self, line):
		if self.lines:
			self.marks.append((len(self.out), line))

	def span(self, at):
		"""A value written from `at` to here, the space before it included."""
		if self.lines:
			self.spans.append((at, len(self.out)))

	def resolve(self, indent):
		"""A line at this indent through the reload's _resolve_parent(): the
		parent it finds, and the model as it leaves it, not yet taken."""
		levels = self.open + 2
		stack = [("", _ROOT)]
		stack.extend(("\t" * d, _ROOT) for d in range(levels - 1))
		stack.extend(self.tail)
		parent, cut, push = _locate_in(stack, indent)
		del stack[cut:]
		if push:
			stack.append((indent, _UNOPENED))
		if len(stack) <= levels:
			return parent, len(stack) - 2, []
		return parent, self.open, stack[levels:]

	def refused(self, indent, open_, tail):
		"""Take a resolve, then the refusal's push: a refused line holds its
		own column unless it already sits there as a skipped line's."""
		self.open = open_
		self.tail = tail
		if not (tail and tail[-1] == (indent, _UNOPENED)):
			tail.append((indent, _DEAD))

	def bound(self, depth, node, pos):
		"""A binding line at this depth: the levels under it are gone, and its
		parent has a field line written under it."""
		del self.lv[depth:]
		if self.lv:
			self.lv[-1][1] = True
		self.lv.append([False, False, False, node, pos])
		self.lazies.clear()

	def placed(self, indent):
		"""A line a reload binds, such as a list element: it resolves, then
		holds its column with a live node."""
		_, self.open, self.tail = self.resolve(indent)
		self.tail.append((indent, _ROOT))
		self.hold = None


def _kept_in(leads):
	return sum(1 for lead in leads if lead.is_kept_line())


def _own_span(nd):
	"""A node's own comments among its leading lines, the ones
	clear_comments takes and comments reads, as a range: those after its last
	kept line, as a remove takes them, up to the kept line written in place of
	its `name:` line. A comment on the far side of a kept line is that line's
	(2026111021095858)."""
	lead = nd.leading()
	end = len(lead) - 1 if _heads_block(nd) else len(lead)
	start = next((k + 1 for k in range(end - 1, -1, -1) if lead[k].is_kept_line()), 0)
	return start, end


def _own_comments(nd):
	start, end = _own_span(nd)
	return nd.leading()[start:end]


def _kept_in_lists(nd):
	"""Kept lines in all of one node's trivia lists."""
	return (_kept_in(nd.leading()) + _kept_in(nd.after()) + _kept_in(nd.inside()) + _kept_in(nd.head())
		+ _kept_in(a[1] for a in nd.among()))


def _restep(leads):
	"""A reload starts a comment run at 0 and steps one level at a time past
	the comment or kept field line before it, so a comment left after the
	line it sat under went is pulled back to fit."""
	room = 0
	for c in leads:
		if c.text.startswith("#"):
			c.depth = min(c.depth, room)
			room = c.depth + 1
		elif _is_field(c.text):
			room = c.depth + 1


def _folded_from(nd):
	"""The range of lines a load's fold or re-mention gave this node from a
	later line: its leading lines from the first read after its own line, but
	the kept line written in place of its line. None with none there."""
	t = nd.trivia
	if t is None:
		return None
	lead = t.leading
	start = next((k for k, c in enumerate(lead) if c.line > nd.line), None)
	if start is None:
		return None
	end = len(lead) - 1 if _heads_block(nd) else len(lead)
	return (start, end) if end > start else None


def _place_folded(arena, moves):
	"""For each move of _adopt_folded(), [parent, first child, line, ...],
	the child the lines go above: the first at or past that one read after
	the line, or past the last. One sweep per parent from its end,
	keeping only the children no earlier one hides, so a fold far from its
	later instance doesn't walk every sibling between them."""
	order = sorted(range(len(moves)), key=lambda m: (moves[m][0], -moves[m][1]))
	k = 0
	while k < len(order):
		p = moves[order[k]][0]
		kids = arena[p].children
		# Child places, their lines rising toward the bottom.
		seen: list[int] = []
		nxt = len(kids)
		while k < len(order) and moves[order[k]][0] == p:
			m = moves[order[k]]
			while nxt > m[1]:
				nxt -= 1
				line = arena[kids[nxt]].line
				while seen and arena[kids[seen[-1]]].line <= line:
					seen.pop()
				seen.append(nxt)
			lo, hi = 0, len(seen)
			while lo < hi:
				mid = (lo + hi) // 2
				if arena[kids[seen[mid]]].line > m[2]:
					lo = mid + 1
				else:
					hi = mid
			m[1] = seen[lo - 1] if lo else len(kids)
			k += 1


def _beside_kept(nd, owed):
	"""What a remove of this node leaves of its lines, by design.md's
	kept-lines table: the kept lines beside it, with the comments that sit
	with them, and the comments a blank sets off from it below. Above it that
	is everything up to its last kept line, below it everything from its first
	kept line or blank, so a comment written against the node goes with it.
	The kept line written in place of its `name:` line goes too. What goes
	stays on the node, where a fold of two instances still wants it.
	The blank above the node goes on the first line left under it, else it is
	still owed, and the bool says so. owed is a blank from a node just above
	that went too."""
	heads = _heads_block(nd)
	blank = owed or nd.blank_before
	nd.blank_before = False
	t = nd.trivia
	if t is None:
		return [], blank
	left = t.leading
	last = len(left) - 1 if heads else len(left)
	end = next((k + 1 for k in range(last - 1, -1, -1) if left[k].is_kept_line()), 0)
	t.leading = left[end:]
	if t.leading and t.leading[0].blank_before:
		blank = True
		t.leading[0].blank_before = False
	del left[end:]
	start = next((k for k, c in enumerate(t.after) if c.is_kept_line() or c.blank_before), len(t.after))
	under = len(left)
	left.extend(t.after[start:])
	del t.after[start:]
	if under < len(left):
		left[under].blank_before = left[under].blank_before or blank
		blank = False
	return left, blank


def _heads_block(node):
	"""True when a field's last leading line is one kept for its value alone,
	naming just this field, so that line is written in place of the bare
	`name:` line: a reload opens the field from it the same way. An empty
	block keeps its own line, since nothing would open the field. Only what a
	reload restores counts, so a document and its reload agree."""
	return bool(node.children) and _opened_by_kept(node)


def _opened_by_kept(node):
	"""_heads_block() but for the children: a field a reload would open only
	from the lines under it, so it goes with the last of them."""
	if not node.value.is_empty() or node.blank_before or node.trailing():
		return False
	leading = node.leading()
	if not leading:
		return False
	lead = leading[-1]
	if lead.depth != 0 or lead.text.startswith((" ", "\t")) or not _opens_later(lead.text):
		return False
	tok = Tokens()
	tokenize(lead.text, ":", False, Rules.Current, tok)
	try:
		segments, _ = _path_of(tok, tok.src)
	except _PathError:
		return False
	return len(segments) == 1 and segments[0].selector is None and segments[0].name == node.name


def _commented(text):
	"""A misplaced line's text as the comment it falls back to."""
	return "# " + text[len(_leading_ws(text)):]


def _commented_body(lead):
	"""The raw body and fence a kept line took, as the comments they fall back
	to with it, one level under it, where _push_kept() writes them. A body
	line keeps its own indent past that level."""
	out = []
	for b in lead.text.split("\n")[1:]:
		b = _trim_wsp_end(b)
		out.append(_Lead("# " + b if b else "#", False, lead.depth + 1, 0, True))
	return out


def _settle_array_run(run, heads, added):
	"""Comment out each kept array line in a run but one written in place of
	the line of a field with fields under it, the run's last when heads says
	so. Anywhere else no field binds under it on a reload, so it would bind
	itself. What sat under it goes the same way, since a comment holds no
	level. A raw body and fence under a line go as comments one level under
	it, or a reload reads the body as fields; added[0] counts those lines.
	True when it wrote any."""
	if all(c.text.startswith("#") for c in run):
		return False
	settled = False
	# The level of the array line this one is under, or -1.
	under = -1
	# Into a new list, since each body put in the middle moved the rest over (2026122220441124).
	out = []
	for k, lead in enumerate(run):
		out.append(lead)
		if lead.text.startswith("#"):
			continue
		if lead.depth <= under:
			under = -1
		if under < 0 and lead.text and _is_field(lead.text) and _array_kept(lead.text) and not (heads and k + 1 == len(run)):
			under = lead.depth
			settled = True
		if under >= 0:
			body = _commented_body(lead)
			lead.text = _commented(lead.text.split("\n", 1)[0])
			lead.kept = True
			out.extend(body)
			added[0] += len(body)
	if settled:
		run[:] = out
		_restep(run)
	return settled


def _array_kept(text):
	"""A field line kept only for the lines under it: a whole array, and
	nothing else wrong with it (E028)."""
	if not _is_field(text) or not _is_field_text(text):
		return False
	tok = Tokens()
	tokenize(text, ":", False, Rules.Current, tok)
	if tok.array is None:
		return False
	try:
		segments, _ = _path_of(tok, tok.src)
	except _PathError:
		return False
	# One with an index in its path is the emitter's, which asks the
	# instances written before it.
	if any(_by_index(g) for g in segments):
		return False
	return _line_fault(tok) is None


def _note_text(s):
	"""A path in a note, kept to one line, the way _schema_text shows one."""
	return _schema_text(s)


def _kept_naming(lead, name):
	"""The code and message the load gave a kept line that names just `name`,
	at the level of the block it sits in: a field line refused for its value
	alone, which a reload would read as another `name` once fixed by hand. A
	line with a raw body could not be commented out as one line."""
	if lead.depth != 0 or not _is_field_text(lead.text) or lead.text.startswith((" ", "\t")) or "\n" in lead.text:
		return None
	tok = Tokens()
	tokenize(lead.text, ":", False, Rules.Current, tok)
	try:
		segments, _ = _path_of(tok, tok.src)
	except _PathError:
		return None
	if len(segments) != 1 or segments[0].selector is not None or segments[0].name != name:
		return None
	f = _line_fault(tok)
	return (f.code, f.msg) if f is not None and f.opens else None


def _note_lead(lead, path, code, msg):
	"""A kept line a setter writes as a comment, with the note giving why and
	when. It is a plain comment from here on, as a reload reads it."""
	# The reason, without the advice after it.
	why = msg.split(";", 1)[0]
	lead.text = f"{_commented(lead.text)}  ## commented out by shcl when setting {_note_text(path)}, {_note_stamp()}: {code} {why}"
	lead.line = 0
	lead.kept = False


def _run_under(leads, k):
	"""How many lines after leads[k] are written under it: each line deeper
	than it up to the next field line that is not, with the comments and
	misplaced lines among them, since neither ends the lines it holds open."""
	depth = leads[k].depth
	last = k
	for i in range(k + 1, len(leads)):
		lead = leads[i]
		# A misplaced line is at depth 0, whatever its own indent.
		if lead.depth > depth:
			last = i
		elif not lead.text.startswith(("#", " ", "\t")):
			break
	return last - k


def _note_stamp():
	"""Local time to the second, with the zone, for a setter's note on a line
	it commented out. SHCL_TEST_CLOCK stands in for the system clock and zone,
	so tests can pin the text: "YYYY-mm-DD HH:MM:SS OFFSET_MINUTES [NAME]"."""
	when, offset, name = _clock_now()
	return f"{when} {_zone_label(offset, name)}"


def _clock_now():
	"""The local time, its offset and zone name, or SHCL_TEST_CLOCK's."""
	clock = _test_clock(os.environ.get("SHCL_TEST_CLOCK", ""))
	return clock if clock is not None else _local_clock()


def _test_clock(spec):
	f = spec.split()
	if len(f) not in (3, 4):
		return None
	try:
		offset = int(f[2])
	except ValueError:
		return None
	return (f"{f[0]} {f[1]}", offset, f[3] if len(f) == 4 else "")


def _zone_label(offset, name):
	"""The zone's short name, such as PDT, or its offset when it has none:
	Windows gives only long names, and some zones a number such as `+03`."""
	if name and all("A" <= c <= "Z" or "a" <= c <= "z" for c in name):
		return name
	sign = "-" if offset < 0 else "+"
	m = abs(offset)
	return f"UTC{sign}{m // 60:02d}:{m % 60:02d}"


def _local_clock():
	"""The local time, its offset from UTC in minutes, and the zone's short
	name. Windows names a zone only in full, such as "Pacific Daylight Time",
	so there the label is always the offset."""
	now = time.localtime()
	name = "" if os.name == "nt" else (now.tm_zone or "")
	return (time.strftime("%Y-%m-%d %H:%M:%S", now), int((now.tm_gmtoff or 0) / 60), name)


def _push_leads(d, e, leads, base, at):
	"""Write a run of comments and kept lines, `base` levels deep. A misplaced
	line kept as written (its text has its own indent, a comment's never
	does) goes back as it was only where a reload keeps it again, which the
	model of the reload's stack answers the way the parser will: refused for
	its indent, or under the kept line before it. A merge or an edit can leave
	it where it would bind, and there it is written as a comment, which reads
	the same. `at` names the list and the index of its first line, for
	_settle_kept()."""
	out = e.out
	last_comment = 0
	for i, c in enumerate(leads):
		if c.blank_before and out:
			out.append("\n")
		# A kept line among list elements is part of the list's run.
		if at[1] != "among":
			e.mark(c.line)
			if e.sites is not None:
				e.sites.append((len(out), at[0], at[1], at[2] + i))
		text = c.text
		if text.startswith((" ", "\t")):
			indent = _leading_ws(text)
			parent, open_, tail = e.resolve(indent)
			h = e.hold
			under = h is not None and len(indent) > len(h) and indent.startswith(h)
			if parent is None:
				keep = " " in indent
			elif parent == _DEAD:
				keep = under
			else:
				keep = False
			if keep:
				if parent is None:
					e.hold = indent
				e.refused(indent, open_, tail)
				e.verbatim += 1
				if e.record:
					e.kept_near.extend(e.near[e.flushed:])
					e.flushed = len(e.near)
				out.append(text)
				out.append("\n")
			else:
				# Level with the comment or kept field line before it, so the
				# run's nesting reads back the same.
				if e.record:
					e.fell.append((at[0], at[1], at[2] + i, last_comment))
				out.append("\t" * (base + last_comment))
				out.append(_commented(text))
				out.append("\n")
			continue
		pad = base + c.depth
		before = last_comment
		last_comment = c.depth
		if not text.startswith("#"):
			# A kept malformed line resolves and holds its column on a reload,
			# open for the lines under it when only its value was wrong.
			indent = "\t" * pad
			parent, open_, tail = e.resolve(indent)
			# One kept only for where it sat reloads kept only as E001 under a
			# list with an item written, or under lines held open on one, and
			# an item only as E008 under a field with a field line written,
			# E011 under one with a value, or E007 at the root. Anywhere else
			# it would bind: a comment then.
			segs = _indexed_path(text)
			kind = _kept_for_place(text)
			if kind is None and segs is not None:
				kind = True
			if kind is not None:
				stays = not kind and parent == _ROOT and open_ == -1 and not tail
				if pad > 0 and not tail and open_ == pad - 1 and pad - 1 < len(e.lv) and parent is not None and parent not in (_DEAD, _UNOPENED):
					up = e.lv[pad - 1]
					stays = up[0] if kind else up[1] or up[2]
				if parent == _LAZY and 0 <= open_ < len(e.lv) and e.lv[open_][0] and all(t[1] == _LAZY for t in tail):
					stays = True
				# One with an index in its path is kept too where the index
				# selects none of the instances written before it (E003), or
				# reaches stacked items through one (E001).
				if segs is not None and not stays and parent is not None and parent not in (_DEAD, _UNOPENED):
					stays = d._index_refuses(e, open_, tail, segs)
					e.walked = e.walked or stays
				if not stays and "\n" not in text:
					# A comment nests at most one level past the line before it,
					# or a reload reads it shallower.
					depth = min(c.depth, before + 1)
					last_comment = depth
					if e.record:
						e.fell.append((at[0], at[1], at[2] + i, depth))
					out.append("\t" * (base + depth))
					out.append(_commented(text))
					out.append("\n")
					continue
				e.verbatim += 1
				if e.record:
					e.kept_near.extend(e.near[e.flushed:])
					e.flushed = len(e.near)
			e.hold = None
			if parent is not None and parent != _DEAD and _opens_later(text):
				e.open = open_
				e.tail = tail
				e.lazies.append((indent, text))
				tail.append((indent, _LAZY))
			else:
				e.refused(indent, open_, tail)
		out.append("\t" * pad)
		_push_kept(e, text, pad)


def _push_kept(e, text, pad):
	"""A kept line, and the raw body and fence it took, if any, which go one
	level under it, as a field's block does. The body moves with its line."""
	out = e.out
	line, nl, block = text.partition("\n")
	out.append(line)
	out.append("\n")
	if not nl:
		return
	body_pad = "\t" * (pad + 1)
	body = len(out)
	lines, nl, fence = block.rpartition("\n")
	if nl:
		for ln in lines.split("\n"):
			if ln:
				out.append(body_pad)
			out.append(ln)
			out.append("\n")
	if e.lines:
		e.bodies.append((body, len(out), pad + 1))
	out.append(body_pad)
	out.append(fence)
	out.append("\n")


class _Marked:
	"""Canonical text with what the save that keeps lines needs to line it up
	against the source: _Emit's marks, bodies and spans as offsets."""
	__slots__ = ("text", "marks", "bodies", "starts", "spans")

	def __init__(self, text, marks, bodies, spans):
		self.text = text
		self.marks = marks
		self.bodies = bodies
		self.starts = [b[0] for b in bodies]
		self.spans = spans


class _Unit:
	"""A run of canonical lines from one source line on (0: from none), with
	the blank lines written before it and the spans of its values. As a group,
	`line` is the first source line of its runs and `parts` the runs."""
	__slots__ = ("line", "start", "end", "blanks", "spans", "parts")

	def __init__(self, line, start, end, blanks):
		self.line = line
		self.start = start
		self.end = end
		self.blanks = blanks
		self.spans = (0, 0)
		self.parts = (0, 0)


def _units_of(m):
	text = m.text
	marks, bodies = m.marks, m.bodies
	units: list[_Unit] = []
	mi = bi = tag = blanks = 0
	open_ = False
	pos = 0
	n = len(text)
	while pos < n:
		nxt = _line_end(text, pos)
		while mi < len(marks) and marks[mi][0] <= pos:
			tag = marks[mi][1]
			mi += 1
		while bi < len(bodies) and bodies[bi][1] <= pos:
			bi += 1
		in_body = bi < len(bodies) and bodies[bi][0] <= pos
		if text[pos] == "\n" and not in_body:
			blanks += 1
			open_ = False
		elif open_ and units and units[-1].line == tag:
			units[-1].end = nxt
		else:
			units.append(_Unit(tag, pos, nxt, blanks))
			blanks = 0
			open_ = True
		pos = nxt
	spans = m.spans
	si = 0
	for u in units:
		while si < len(spans) and spans[si][0] < u.start:
			si += 1
		frm = si
		while si < len(spans) and spans[si][0] < u.end:
			si += 1
		u.spans = (frm, si)
	for i, u in enumerate(units):
		u.parts = (i, i + 1)
	return units


def _group_units(units, owner):
	"""The runs one source line wrote, and every run between them, as one
	group, with a line inside a raw block or a stacked list counted as the
	binding line's. A comment the canonical form writes between a dotted
	line's block and its child sits inside such a group, and the group is kept
	or rewritten whole (20260925b item 2)."""
	def of(u):
		return owner[u.line] if u.line < len(owner) else u.line

	last = [0] * max(len(owner), max((u.line + 1 for u in units), default=0))
	for i, u in enumerate(units):
		last[of(u)] = i
	groups = []
	i = 0
	while i < len(units):
		j, line, k = i, 0, i
		while k <= j:
			o = of(units[k])
			if o != 0:
				j = max(j, last[o])
				line = o if line == 0 else min(line, o)
			k += 1
		g = _Unit(line, units[i].start, units[j].end, units[i].blanks)
		g.spans = (units[i].spans[0], units[j].spans[1])
		g.parts = (i, j + 1)
		groups.append(g)
		i = j + 1
	return groups


def _line_end(text, pos):
	"""Where the line starting at `pos` ends, past its newline."""
	i = text.find("\n", pos)
	return len(text) if i < 0 else i + 1


def _eol_of(t):
	"""The line ending `t` ends with: CRLF, LF or none."""
	if t.endswith("\r\n"):
		return "\r\n"
	if t.endswith("\n"):
		return "\n"
	return ""


def _tabs(s, pos=0):
	k = pos
	while k < len(s) and s[k] == "\t":
		k += 1
	return k - pos


def _indent_for(indents, depth, step):
	"""The indent a new line `depth` levels down gets: the last one written
	there, or the nearest shallower one plus a level."""
	j = depth
	while j > 0 and (j >= len(indents) or indents[j] is None):
		j -= 1
	base = indents[j] if j < len(indents) and indents[j] is not None else ""
	return base + step * (depth - j)


def _resize(indents, n):
	if len(indents) > n:
		del indents[n:]
	else:
		indents.extend([None] * (n - len(indents)))


def _note_indent(indents, depth, indent):
	"""A source line written at `depth`. One whose indent does not nest under
	the level above it, a dotted path for one, says nothing about the levels
	after it."""
	if depth == 0:
		fits = indent == ""
	else:
		up = indents[depth - 1] if depth - 1 < len(indents) else None
		fits = indent != "" and (up is None or (len(indent) > len(up) and indent.startswith(up)))
	if fits:
		_resize(indents, depth + 1)
		indents[depth] = indent
	else:
		del indents[1:]


def _last_piece(out):
	return next((p for p in reversed(out) if p), "")


def _write_run(out, m, pos, end, indents, step, eol):
	"""A run the edits wrote, indented the way the lines around it are. A raw
	body keeps its own tabs past the pad, and a kept line its indent."""
	text = m.text
	while pos < end:
		nxt = _line_end(text, pos)
		line = text[pos:nxt - 1]
		b = bisect.bisect_right(m.starts, pos)
		if b > 0 and pos < m.bodies[b - 1][1]:
			pad = m.bodies[b - 1][2]
			if line:
				out.append(_indent_for(indents, pad, step))
				out.append(line[pad:])
		else:
			depth = _tabs(line)
			if line[depth:].startswith(" "):
				out.append(line)
			else:
				indent = _indent_for(indents, depth, step)
				out.append(indent)
				out.append(line[depth:])
				_resize(indents, depth + 1)
				indents[depth] = indent
		out.append(eol)
		pos = nxt


def _authored_head(src, canon):
	"""A binding line the edits rewrote, with the name written the way the
	source line wrote it. None unless both lines bind one plain name."""
	t = _trim_wsp_end(src[:-1] if src.endswith("\n") else src)
	ilen = len(t) - len(t.lstrip(" \t"))
	rest = t[ilen:].lstrip(_WSP)
	head = len(t) - len(rest)
	c = canon[_tabs(canon):]
	tok = Tokens()
	cut = []
	for text in (rest, c):
		if not _is_field_text(text):
			return None
		tokenize(text, ":", False, Rules.Current, tok)
		if len(tok.segments) != 1 or tok.segments[0].selector is not None or tok.fault is not None:
			return None
		if tok.sep is None:
			return None
		cut.append((tok.src, tok.sep))
	(sb, s0), (cb, s1) = cut
	return t[:head] + sb[:s0 + 1].decode("utf-8", "surrogatepass") + cb[s1 + 1:].decode("utf-8", "surrogatepass")


def _splice_value(line, was, w, now, u):
	"""A run whose only change is its last value, written into the source
	line in place of the old one, so the name, spacing and comment stay as
	they were. None when anything else changed or the line is not a plain
	field."""
	s0 = was.spans[w.spans[0]:w.spans[1]]
	s1 = now.spans[u.spans[0]:u.spans[1]]
	if not s0 or len(s0) != len(s1):
		return None
	t0, t1 = was.text, now.text
	p0, p1 = w.start, u.start
	for k, (a, b) in enumerate(zip(s0, s1)):
		if t0[p0:a[0]] != t1[p1:b[0]] or (k + 1 < len(s0) and t0[a[0]:a[1]] != t1[b[0]:b[1]]):
			return None
		p0, p1 = a[1], b[1]
	if t0[p0:w.end] != t1[p1:u.end]:
		return None
	last = s1[-1]
	value = t1[last[0]:last[1]]
	t = _trim_wsp_end(line[:-1] if line.endswith("\n") else line)
	tail = line[len(t):]
	ilen = len(t) - len(t.lstrip(" \t"))
	rest = t[ilen:].lstrip(_WSP)
	head = len(t) - len(rest)
	if not _is_field_text(rest):
		return None
	tok = Tokens()
	tokenize(rest, ":", False, Rules.Current, tok)
	colon = tok.sep
	if colon is None or tok.fault is not None:
		return None
	a, b = tok.value
	sb = tok.src
	if _fence_open(sb[a:b].decode("utf-8", "surrogatepass")) is not None or tok.array_fault is not None:
		return None
	# The blanks after the colon stay as they were when there was a value and
	# still is one; the canonical value comes with one space.
	gap = ""
	if a == b:
		frm = colon + 1
	else:
		frm = b
		if value.startswith(" "):
			gap, value = sb[colon + 1:a].decode("utf-8", "surrogatepass"), value[1:]
	return (t[:head] + sb[:colon + 1].decode("utf-8", "surrogatepass") + gap + value
		+ sb[frm:].decode("utf-8", "surrogatepass") + tail)


def _splice_group(lines, was, wr, w, now, ur, u):
	"""_splice_value() for a group: the runs line up one for one and differ in
	one, the last its source line wrote, so the line's last value is its value.
	The line and its new text."""
	a, b = wr[w.parts[0]:w.parts[1]], ur[u.parts[0]:u.parts[1]]
	if len(a) != len(b):
		return None
	hit = None
	for k, (x, y) in enumerate(zip(a, b)):
		if x.line != y.line or x.blanks != y.blanks:
			return None
		if was.text[x.start:x.end] != now.text[y.start:y.end]:
			if hit is not None:
				return None
			hit = k
	if hit is None or any(x.line == a[hit].line for x in a[hit + 1:]):
		return None
	k = a[hit].line
	if not 1 <= k <= len(lines):
		return None
	t = _splice_value(lines[k - 1], was, a[hit], now, b[hit])
	return None if t is None else (k, t)


def _keep_lines(src, doc):
	"""to_text_keep_lines() on a loaded text: the loaded document's canonical
	runs line up with the text by the source line each came from, and the
	edited document's runs that match one exactly take that line's text.
	None when the result would not reload as `doc`."""
	bare = [False]
	t = _keep_lines_as(src, doc, True, bare)
	if t is not None or not bare[0]:
		return t
	# Names left out that no later line named again are written.
	return _keep_lines_as(src, doc, False, bare)


def _heads_only(out, start, end):
	"""Whether every line from `start` to `end` of canonical `out` heads a
	block, a name alone or an instance's: the next line not blank sits deeper,
	and it is no comment."""
	own = [ln for ln in out[start:end].split("\n") if ln]
	# Line by line, since a split of the rest of out for each group is
	# quadratic in the file.
	after = None
	pos = end
	while pos < len(out):
		nl = out.find("\n", pos)
		if nl < 0:
			nl = len(out)
		if nl > pos:
			after = out[pos:nl]
			break
		pos = nl + 1
	for k, ln in enumerate(own):
		nx = own[k + 1] if k + 1 < len(own) else after
		t = ln.lstrip("\t")
		if t.startswith("#") or nx is None or len(nx) - len(nx.lstrip("\t")) <= len(ln) - len(t):
			return False
	return bool(own)


def _keep_lines_as(src, doc, drop_bare, bare):
	"""_keep_lines(), and with `drop_bare` the names a dotted line opened go
	with the line when what is under them now comes from the next line, which
	names them again. `bare[0]` says whether any went. A reload that differs,
	as when the names had a comment, has _keep_lines() write them."""
	no = -1
	# A text that was canonical keeps its lines as the canonical form.
	if not src:
		return doc._canonical_text()
	now = doc._emit_marked()
	p = _Parser()
	p.track_dropped = True
	loaded_doc = p.parse(src, doc._strictness)
	loaded = loaded_doc._emit_marked()
	if now.text == loaded.text:
		return src
	if src.startswith("\ufeff"):
		bom, body = "\ufeff", src[1:]
	else:
		bom, body = "", src
	parts = body.split("\n")
	lines = [p + "\n" for p in parts[:-1]]
	if parts[-1]:
		lines.append(parts[-1])
	n = len(lines)

	def line(k):
		return lines[k - 1]

	def blank(k):
		return not _trim_wsp(lines[k - 1].rstrip("\n"))

	def indent(k):
		t = lines[k - 1]
		return t[:len(t) - len(t.lstrip(" \t"))]

	# The lines each source line stands for: its own, through the end of a raw
	# block or a stacked list. Ranges that overlap, as a list taken up again
	# further down, run together, and each line in a run counts as the run's
	# first line, which stands for the whole run.
	own = list(range(n + 2))
	for k, e in loaded_doc._ends:
		if k <= n:
			own[k] = max(own[k], min(e, n))
	owner = list(range(n + 2))
	end = list(own)
	first = reach = 0
	for k in range(1, n + 1):
		if k <= reach:
			owner[k] = first
		else:
			first = k
		reach = max(reach, own[k])
		end[first] = reach
	was_runs, is_runs = _units_of(loaded), _units_of(now)
	was, is_ = _group_units(was_runs, owner), _group_units(is_runs, owner)
	# Each source line's group in the loaded text, and the lines it stands for,
	# through its last run's.
	at = [no] * (n + 2)
	# The group each source line's runs are in, by its first line.
	group_of = [0] * (n + 2)
	for i, g in enumerate(was):
		if g.line != 0 and g.line <= n:
			at[g.line] = i
			for r in was_runs[g.parts[0]:g.parts[1]]:
				if r.line != 0 and r.line <= n:
					end[g.line] = max(end[g.line], end[owner[r.line]])
					group_of[r.line] = g.line
	claimed = [k for k in range(1, n + 1) if at[k] != no]
	# The first group after each one's lines, for telling two that sat next to
	# each other.
	nxt = [0] * (n + 2)
	for k in claimed:
		j = bisect.bisect_right(claimed, end[k])
		nxt[k] = claimed[j] if j < len(claimed) else n + 1
	# A line no group stands for, as a repeat the load folded away, goes out
	# only as it was written, between two kept groups or at either end. One
	# that is not blank and is left out makes the save fall back, since every
	# line no edit touched has to come back (20260925c item 1).
	left = [0 < k <= n and not blank(k) for k in range(n + 2)]
	for k in claimed:
		left[k:min(end[k], n) + 1] = [False] * (min(end[k], n) + 1 - k)
	# A repeat the load folded away goes when the edits took every line under
	# it, and the blank lines above it go along: the field is still written
	# where it first was. A remove writes no line the document did not write
	# before (2026100115323232).
	present = [False] * (n + 2)
	for r in is_runs:
		if r.line != 0 and r.line <= n:
			present[owner[r.line]] = True
	tagged = [False] * (n + 2)
	for r in was_runs:
		if r.line != 0 and r.line <= n:
			tagged[owner[r.line]] = True
	dropped = [False] * (n + 2)
	for g in loaded_doc._dropped:
		if g <= n:
			dropped[g] = True
	released = [False] * (n + 2)
	for h in range(n, 0, -1):
		if not left[h] or dropped[h]:
			continue
		any_under, all_gone = False, True
		for g in range(h + 1, n + 1):
			if blank(g):
				continue
			# A line in a raw body or a stacked list is under h when the line
			# it belongs to is, whatever its own indent.
			o = owner[g]
			ind = indent(g)
			if o == g and not (len(ind) > len(indent(h)) and ind.startswith(indent(h))):
				break
			any_under = True
			gone = released[g] or (tagged[o] and not present[o])
			if not gone:
				all_gone = False
				break
		if any_under and all_gone:
			left[h] = False
			released[h] = True
	# New lines end the way most of the file's lines do.
	eol = _majority_eol(body)
	# One level of the source's indent: the one most blocks use for a line one
	# level in, each block counted once, by its first such line. A tie goes to
	# one tab when that is among them, else to the block first in the file, so
	# one odd block does not set it (2026100115403386). Failing that, the first
	# indented line, a list element or a fence.
	firsts = sorted(u.line for u in was_runs if u.line != 0 and u.line <= n and _tabs(loaded.text, u.start) == 1 and indent(u.line))
	steps: dict[str, int] = {}
	top, block, g = 0, -1, 1
	for ln in firsts:
		while g <= ln:
			if owner[g] == g and not blank(g) and not indent(g) and not line(g).startswith("#"):
				top = g
			g += 1
		if block == top:
			continue
		block = top
		steps[indent(ln)] = steps.get(indent(ln), 0) + 1
	most = max(steps.values(), default=0)
	if steps.get("\t") == most:
		step = "\t"
	else:
		step = next((st for st, c in steps.items() if c == most), "")
	if not step:
		step = next((indent(k) for k in range(1, n + 1) if not blank(k) and indent(k)), "\t")
	out: list[str] = []

	def break_line():
		last_piece = _last_piece(out)
		if last_piece and not last_piece.endswith("\n"):
			out.append(eol)

	# Which source lines went out as written. Every line the load dropped has
	# to, or the save falls back: a rewritten group can span one, as a stacked
	# list over a refused element (20260926 item 1).
	wrote = [False] * (n + 2)

	# The lines no group stands for that sat right after a kept group, when the
	# group that followed it then does not follow it now. They go out before
	# the next source group, a new line not indented past them, or the end. A
	# new line indented past them goes first, since one written under a
	# dropped line would be dropped with it. A line the load dropped comes
	# back this way.
	def flush(frm, to):
		# The blank lines among them stay, up to the last one written.
		last = next((g for g in range(min(to, n + 1) - 1, frm - 1, -1) if left[g]), 0)
		for g in range(frm, to):
			if left[g]:
				out.append(line(g))
				wrote[g] = True
				left[g] = False
			elif g < last and blank(g):
				out.append(line(g))

	indents: list[str | None] = [""]
	# The line of the group just written while it is a source one, and the end
	# of the last source group met, kept or not.
	prev = reach = 0
	# The last kept group whose following lines are still to go out.
	owed = 0
	# The first group written, and the source line of names left out, whose
	# place the next group takes.
	lead = gone = 0
	for i, u in enumerate(is_):
		k = u.line
		known = k != 0 and k <= n and at[k] != no
		took, gone = gone, 0
		if known:
			# The canonical form writes this above a source line that sat above
			# it: blocks folded together from two places, or a selector's child
			# under an earlier block. Keeping some of the lines would move the
			# others, so the save falls back.
			if k <= reach:
				return None
			reach = end[k]
		w = was[at[k]] if known else None
		same = w is not None and loaded.text[w.start:w.end] == now.text[u.start:u.end]
		# An edit that takes a dotted line's last name leaves the names
		# before it with nothing of their own. When the next source line is
		# what is under them now, it names them again, so the names go with
		# the line, from the group it was in: a remove writes no line the
		# document did not write.
		names = 0
		if (
			drop_bare
			and not same
			and took == 0
			and 0 < k <= n
			and _heads_only(now.text, u.start, u.end)
		):
			names = group_of[k]
			if names != 0 and not (i + 1 < len(is_) and is_[i + 1].line != 0 and is_[i + 1].line == nxt[names]):
				names = 0
		if names != 0:
			gone = names
			bare[0] = True
			if lead == i:
				lead = i + 1
			continue
		# The next group stands where the names' line was. The blank lines
		# above that line stay, since the remove handed its blank to the
		# next line.
		at_k = took or k

		def skip(g, took=took):
			return took != 0 and took <= g <= end[took]

		spliced = _splice_group(lines, loaded, was_runs, w, now, is_runs, u) if w is not None and not same else None
		kept = same or spliced is not None
		# The blank lines above a group stay while it has a blank before it.
		# The canonical form can write that blank inside a kept group, as a
		# dotted line's child's, while the source has it above.
		blanks_stay = u.blanks > 0 or (kept and any(r.blanks > 0 for r in is_runs[u.parts[0] + 1:u.parts[1]]))
		# Between two groups that stay next to each other, the source's own
		# lines: a repeat the load folded away stays, and so do the blank lines.
		# The same before the first group. Before any other group from the
		# source, its own blank lines.
		break_line()
		depth = _tabs(now.text, u.start)
		if owed != 0:
			if known:
				due = not (kept and prev == owed and nxt[prev] == at_k)
			else:
				ind = _indent_for(indents, depth, step)
				g = next((g for g in range(end[owed] + 1, nxt[owed]) if left[g]), 0)
				due = g != 0 and (len(ind) <= len(indent(g)) or not ind.startswith(indent(g)))
			if due:
				flush(end[owed] + 1, nxt[owed])
				break_line()
				owed = 0
		if known:
			owed = 0
		if i == lead:
			if kept and claimed and claimed[0] == at_k:
				for g in range(1, k):
					if not skip(g):
						out.append(line(g))
						wrote[g] = True
						left[g] = False
		elif kept and prev != 0 and nxt[prev] == at_k:
			gap = [g for g in range(end[prev] + 1, k) if not skip(g)]
			blanks = any(blank(g) for g in gap)
			# A blank line above a source line written here stays with it.
			last = next((g for g in reversed(gap) if not blank(g)), 0)
			for g in gap:
				if blanks_stay or not blank(g) or g < last:
					out.append(line(g))
					wrote[g] = True
					left[g] = False
			# The load made this blank itself, and a load of the kept lines makes it again.
			made = w is not None and w.blanks > 0 and at[k] > 0 and was[at[k] - 1].line == prev
			if not blanks and not made:
				out.extend([eol] * u.blanks)
		elif known and blanks_stay and k > 1 and blank(k - 1) and not skip(k - 1):
			g = k - 1
			while g > 1 and blank(g - 1):
				g -= 1
			out.extend(lines[g - 1:k - 1])
		else:
			out.extend([eol] * u.blanks)
		if kept:
			# A spliced line's value replaces the lines it took, as a stacked
			# list's elements.
			g = k
			while g <= end[k]:
				if spliced is not None and spliced[0] == g:
					out.append(spliced[1])
					g = own[g]
				else:
					out.append(line(g))
					wrote[g] = True
				g += 1
			# A line kept as written holds no level's indent.
			if w is not None and not now.text.startswith(" ", u.start + depth):
				_note_indent(indents, depth, indent(was_runs[w.parts[0]].line))
			prev = k
			owed = k
		else:
			# A binding the edits rewrote keeps its line's indent and name.
			frm = u.start
			if known and u.parts[1] - u.parts[0] == 1:
				first = _line_end(now.text, u.start)
				t = _authored_head(line(k), now.text[u.start:first - 1])
				if t is not None:
					out.append(t)
					# A changed line keeps its own line ending.
					out.append(_eol_of(line(k)) or eol)
					_note_indent(indents, depth, indent(k))
					frm = first
			_write_run(out, now, frm, u.end, indents, step, eol)
			prev = 0
	if owed != 0:
		break_line()
		flush(end[owed] + 1, n + 1)
	# The blank lines the source ends with stay at the end.
	break_line()
	tail = max((end[k] + 1 for k in claimed), default=1)
	if _last_piece(out) and all(blank(g) for g in range(tail, n + 1)):
		out.extend(lines[tail - 1:])
	if any(left) or not all(wrote[g] for g in loaded_doc._dropped):
		return None
	text = "".join(out)
	# So does a last line with no newline. The line that ends the text now
	# can be one kept with the other line ending.
	if body and not body.endswith("\n"):
		text = text[:len(text) - len(_eol_of(text))]
	text = bom + text
	# The reload has to be the document, and it may not load with an error the
	# source did not have: a child the edits gave an element list that stayed
	# stacked reads back the same and is E001 (20260925b item 1). A line the
	# load dropped went out as written, and the reload has to drop each one
	# again: one that now binds, even to the same document, reads differently
	# from how the file had it.
	back = _Parser().parse(text, doc._strictness)
	if back._lost == loaded_doc._lost and back._canonical_text() == now.text and _errors_within(back, loaded_doc):
		return text
	return None


def _banner_own(t, mark):
	"""Whether `t` is a line the info block writes, in `mark` comments: a
	lone mark, the block's two text lines, one of its named lines, the note
	migrate writes under the Format line, or a stamp. Any other line in a
	block is the author's."""
	if not t.startswith(mark):
		return False
	r = t[len(mark):]
	if r in ("", _BANNER_TITLE[2:], _BANNER_NAME[2:]) or t == MIGRATED_LINE or t.startswith(STAMP_HEAD):
		return True
	if not r.startswith("    "):
		return False
	r = r[4:]
	return any(r.startswith(f) and r[len(f):len(f) + 1] in ("", " ") for f in _BANNER_FIELDS)


def _current_footer(leads):
	"""Where the info block starts in `leads` when it ends them and reads as
	this release writes it, the author's lines in it aside, else -1."""
	t = next((k for k in range(len(leads) - 1, -1, -1) if leads[k].text == _BANNER_TITLE), -1)
	if t < 1 or leads[t - 1].text != "##":
		return -1
	if any(not c.text.startswith("##") or c.blank_before for c in leads[t:]):
		return -1
	own = [c.text for c in leads[t - 1:] if _banner_own(c.text, "##")]
	return t - 1 if own == GEN_BANNER.rstrip("\n").split("\n") else -1


def _banner_spans(leads, mark, blocks):
	"""Where the info block is in `leads`, from the lone "##" above its "This
	config file format is SHCL." line to the next lone "##", and each version
	line migrate stamped or stamp outside one, with the note under it, as (start, end) pairs. A
	block with no closing "##" ends after its last line written the block's
	way. A "##" comment around one stays out of it, even written right
	against it. A `mark` of "#" finds 2.x's block instead, which had no
	version line. With `blocks` false a block is left whole, and only a
	Format line or stamp outside one counts."""
	def in_run(c):
		return c.text.startswith(mark) and not c.blank_before

	title = mark + _BANNER_TITLE[2:]
	name = mark + _BANNER_NAME[2:]
	field = mark + "    "
	spans: list[tuple[int, int]] = []
	prev_kept = False
	# Where the run from the last title closes or ends, which holds for the titles in it.
	close = 0
	i = 0
	while i < len(leads):
		start, end = i, i + 1
		if leads[i].text == title:
			close = max(close, end)
			while close < len(leads) and in_run(leads[close]) and leads[close].text != mark:
				close += 1
			if close < len(leads) and in_run(leads[close]):
				end = close + 1
			else:
				while end < close and (leads[end].text.startswith(field) or leads[end].text == name):
					end += 1
			if not blocks:
				prev_kept = True
				i = end
				continue
			if prev_kept and not leads[i].blank_before and leads[i - 1].text == mark:
				start = i - 1
		elif mark == "##" and leads[i].text.startswith((FORMAT_LINE_HEAD, STAMP_HEAD)):
			if end < len(leads) and in_run(leads[end]) and leads[end].text == MIGRATED_LINE:
				end += 1
		else:
			prev_kept = True
			i += 1
			continue
		spans.append((start, end))
		prev_kept = False
		i = end
	return spans


def _errors_within(d, of):
	"""Each error code `d` loads with, `of` loaded with at least as often."""
	def codes(doc):
		return sorted(x.code for x in doc.diags if x.severity == Severity.Error)

	mine, theirs = codes(d), codes(of)
	j = 0
	for c in mine:
		while j < len(theirs) and theirs[j] < c:
			j += 1
		if j == len(theirs) or theirs[j] != c:
			return False
		j += 1
	return True


class Document:
	"""A parsed SHCL document: the tree, its diagnostics, and its strictness level."""
	__slots__ = ("arena", "diags", "_strictness", "orphans", "_lost", "_kept_owed", "_index", "_probe", "_probe_doc", "_kept", "_arrays", "_bracketed", "_kept_near", "_kept_sum", "_walked", "_ends", "_dropped", "_source", "_file", "_newer")

	def __init__(
		self,
		arena: list[_Node] | None = None,
		diags: list[Diagnostic] | None = None,
		strictness: Strictness = Strictness.Standard,
		orphans: list[_Lead] | None = None,
		lost: int = 0,
	) -> None:
		"""Document() is an empty document, the same as Document.new(). The
		arguments are the parser's."""
		self.arena = arena if arena is not None else [_Node("", _empty(), 0, 0)]
		self.diags = diags if diags is not None else []
		self._strictness = strictness
		self.orphans = orphans if orphans is not None else []
		# Lines or values parsing dropped that canonical output cannot re-emit
		# (bad indentation, an unusable selector, past the depth cap, ...).
		# Content-malformed lines are NOT counted - they are retained as trivia
		# and survive a save. lost_count() serves it; save_file() gates on it.
		self._lost = lost
		# How many kept lines the document must still write: the load's, plus
		# a merged layer's, less those design.md's kept-lines table lets an
		# edit take. Fewer in the tree than this counts as lost.
		self._kept_owed = 0
		# Built on the first path lookup and kept current by the writer (a new
		# child appends, a removed one unlinks); only a merge drops it. Without
		# it every lookup scans the parent's children, so a flat document read
		# or written key by key was quadratic.
		self._index: _NameIndex | None = None
		# Set only on the document a default form checks values against, never
		# on one a caller holds: _set_value stops once the value is judged, so a
		# probe is never written. Built on the first default form that finds its
		# path already there.
		self._probe = False
		self._probe_doc: Document | None = None
		# Holds a misplaced line kept as written, so edits have to settle it.
		self._kept = False
		# Holds an array line kept for the lines under it (E028), which an
		# edit can leave with none.
		self._arrays = False
		# Every list has been put in brackets by a merge, so the next one only
		# has the nodes it brings or visits to do.
		self._bracketed = False
		# What the last settle's kept lines were modeled through, and a sum of
		# it, so an edit that changes none of it skips the settle. Removing a
		# block above all of it goes unseen, which leaves _kept set with no
		# such line left: the next check costs the same, and nothing is wrong.
		self._kept_near: list[tuple[int, int]] = []
		self._kept_sum: tuple = ()
		# A kept line with an index in its path was judged by the instances
		# written before it, which can sit anywhere above it, so every edit
		# settles while one is held.
		self._walked = False
		# The parse's multi-line bindings, from the binding line to the last
		# line each took. Edits leave it alone; only a reparse reads it.
		self._ends: list[tuple[int, int]] = []
		# Each line counted in _lost, once per count, when the parse was asked
		# for them. Only a reparse reads it.
		self._dropped: list[int] = []
		# The text a load kept for to_text_keep_lines(), and empty when that
		# text was already canonical, since the canonical form is then the one
		# that keeps its lines. A merge drops it: the layer's lines are not
		# this text's.
		self._source: str | None = None
		# What a save checks the bytes at its path against. A merge keeps it,
		# since the file under the merged document is still the one the load
		# read.
		self._file = _Seen()
		# The text named a newer format than this one (H006), so its lines may
		# read differently there, and a save refuses. A merge takes a layer's.
		self._newer = False

	@staticmethod
	def parse(text: str) -> Document:
		"""Parse at Standard strictness. Never fails: bad lines are skipped and
		diagnosed, good values stay readable."""
		return _Parser().parse(text, Strictness.Standard)

	@staticmethod
	def parse_with(text: str, strictness: Strictness) -> Document:
		"""Parse at a chosen strictness. Only Strict can fail (any error
		diagnostic); the raised LoadError still includes the parsed document
		alongside the diagnostics."""
		return _Parser().parse(text, strictness)._strict_gate()

	def _strict_gate(self) -> Document:
		"""The one place Strict fails a load: any error diagnostic on the
		document an entry point is about to hand back. Every entry point that
		takes a strictness goes through here, so moving from one to another
		never loses the failure (2026100717500012)."""
		if self._strictness == Strictness.Strict and self.error_count() > 0:
			raise LoadError(list(self.diags), self)
		return self

	@staticmethod
	def parse_limited(
		text: str, strictness: Strictness, max_nodes: int = 0, max_elements: int = 0, max_diags: int = 0
	) -> Document:
		"""Parse with resource caps beside the strictness, for input the
		consumer does not control: a document amplifies to many times its byte
		size in memory, so a size cap alone cannot bound what a load
		allocates. max_nodes stops the parse once a line takes the count past
		it - one E020 error on the first line not parsed, and the unparsed
		remainder counts as lost so a save cannot silently truncate. The count
		is the nodes built plus the comment lines and kept lines held, since
		each costs about what a node does. max_elements refuses any line whose
		array would hold more elements (E021, that line alone is skipped).
		max_diags bounds the diagnostics list itself - a document of nothing
		but bad lines costs a diagnostic per line - by listing the first that
		many and ending with one E022 that counts the rest; error_count and
		the Strict gate see that tail as an error whenever an unlisted one
		was. 0 disables a cap, making this parse_with. The caps are parse-time
		only; the write API is the consumer's own arithmetic. As everywhere,
		the raised LoadError fires only at Strict, and a cap diagnostic is an
		error, so a capped Strict load fails; at other levels the parsed part
		stays readable. A negative cap is a ValueError."""
		_want_count("parse_limited", "max_nodes", max_nodes)
		_want_count("parse_limited", "max_elements", max_elements)
		_want_count("parse_limited", "max_diags", max_diags)
		p = _Parser()
		p.max_nodes = max_nodes
		p.max_elements = max_elements
		p.max_diags = max_diags
		return p.parse(text, strictness)._strict_gate()

	@staticmethod
	def load_file(path: str | os.PathLike[str]) -> tuple[Document, FileStatus]:
		"""File tier, load half: read and parse path at Standard. Never fails -
		the document always comes back usable (empty when the file could not be
		read), and the returned (document, FileStatus) pair separates the four
		cases consumers otherwise confuse: absent, present-but-unreadable,
		parsed with errors, clean."""
		return Document._load_file_any(path, Strictness.Standard, False, None)

	@staticmethod
	def load_file_with(path: str | os.PathLike[str], strictness: Strictness) -> tuple[Document, FileStatus]:
		"""load_file at a chosen strictness. As parse_with, only Strict can
		fail: a file that read and parsed with an error diagnostic raises
		LoadError, holding the recover-and-continue document. A file that
		could not be read has no diagnostics, so it gives its status at every
		level."""
		return Document._load_file_gated(path, strictness, False)

	@staticmethod
	def load_file_opts(
		path: str | os.PathLike[str], strictness: Strictness, opts: LoadOptions
	) -> tuple[Document, FileStatus]:
		"""load_file_with, as the options describe. With migrate, the document
		is the file converted to this format in memory, for a program whose
		files may be older: find_format works out its format from its text and
		its mtime, and it goes through one step per format from there, as the
		format versions design doc's Reading and converting says. Its save
		goes through every check a save of a plain load does, over the file it
		read. The lines a step counts in lost count in lost_count, so a save
		that would write them canonical refuses as for any lost line. A file
		naming a newer format is parsed as it is, so its save raises
		SaveTooNew."""
		migrate = (opts.from_,) if opts.migrate else None
		doc, st = Document._load_file_any(path, strictness, opts.keep_lines, migrate)
		return doc._strict_gate(), st

	@staticmethod
	def _load_file_gated(
		path: str | os.PathLike[str], strictness: Strictness, keep: bool
	) -> tuple[Document, FileStatus]:
		doc, st = Document._load_file_any(path, strictness, keep, None)
		return doc._strict_gate(), st

	def _kept_2_ways(self, apart: list[int]) -> None:
		"""An E031 error on each line, kept as typed since it reads 2 ways, and each counts lost."""
		# Counted here rather than in the funnel, since these lines come from the upgrade with the same from, after the parse.
		self._lost += len(apart)
		if not apart:
			return
		# One merge, each after the diagnostics on its line, since an insert per line went quadratic on a file with many (2026121611225671).
		merged: list[Diagnostic] = []
		lines = sorted(apart)
		j = 0
		for d in self.diags:
			while j < len(lines) and lines[j] < d.line:
				merged.append(Diagnostic(lines[j], Severity.Error, _READS_2_WAYS, "E031"))
				j += 1
			merged.append(d)
		merged.extend(Diagnostic(line, Severity.Error, _READS_2_WAYS, "E031") for line in lines[j:])
		self.diags[:] = merged

	@staticmethod
	def _load_file_any(
		path: str | os.PathLike[str], strictness: Strictness, keep: bool, migrate: tuple[str | None] | None
	) -> tuple[Document, FileStatus]:
		"""migrate is (from_,), to parse the migrated text, or None."""
		text, st = read_file(path, 0)
		if text is None:
			doc = _Parser().parse("", strictness)
			# A file that could not be read gives a save nothing to compare,
			# so its bytes are as unread as a parsed document's.
			return doc, st
		parsed, mig = text, None
		# A name no format has converts nothing, and the load says so, as a
		# schema that doesn't load is a V099 at line 0.
		bad_from = migrate[0] if migrate is not None and migrate[0] is not None and not known_format(migrate[0]) else None
		if bad_from is not None:
			migrate = None
		mtime = _file_mtime(path)
		if migrate is not None:
			# from_ names the format, whatever the stamp and the mtime say.
			told, fmt = _from_format(text, mtime, migrate[0])
			if not told:
				fmt = find_format(text, mtime)
			mig = _convert(text, migrate[0], fmt, told)
			parsed = mig.text
		doc = _Parser().parse(parsed, strictness)
		# migrate's count, summed as a merge sums a layer's. Its lines are gone
		# before the parse sees the text, so the funnel never meets them.
		if mig is not None:
			doc._lost += mig.lost
		# A piece that reads 2 ways stays as typed, which the upgrade refuses over, so each line is lost and said (2026120219214186).
		if mig is not None and migrate is not None and mig.ambiguous > 0:
			apart: list[int] = []
			_upgrade_at(text, mtime, migrate[0], False, apart)
			doc._kept_2_ways(apart)
		# A stamp naming this major keeps an older from_ from the conversion, where the upgrade with it takes the file as that format, so each line it would rewrite is kept as typed, said and lost (2026120116172612).
		if migrate is not None:
			doc._kept_2_ways(_kept_by_stamp(text, mtime, migrate[0]))
		if bad_from is not None:
			shown = _one_line_in(bad_from, "'", "'")
			msg = f"no format has the name {shown} given as from, so the file was read as it is"
			doc.diags.insert(0, Diagnostic(0, Severity.Error, msg, "E030"))
		if keep:
			doc._keep_source(parsed)
		# The file's own bytes, so a save over it is no change.
		doc._file.read = text
		doc._file.mtime = mtime
		doc._file.migrated = migrate
		if doc.error_count() > 0:
			return doc, FileStatus.HadErrors
		return doc, FileStatus.Clean

	def save_file(self, path: str | os.PathLike[str]) -> None:
		"""File tier, save half: write this document's canonical text to path
		through a temp file in the same directory plus a rename, so an
		interrupted save can never truncate the config it rewrites - the same
		mechanics the CLI's --write uses. Refuses when the write would delete
		content from the file (see lost_count); save_file_lossy writes
		anyway. Over the file a load read, refuses when that file no longer
		holds what the load read, or what this document's last save there
		wrote, so another program's edit is not lost; SaveOptions.force writes
		anyway. Raises SaveRefused for the gate, SaveChanged for the other
		program's edit, SaveTooNew for a document from a newer format (see
		newer_format) and SaveFailed for a failed write: returning the message
		instead would let the obvious spelling - the call on a line of its own -
		report success while doing nothing."""
		self.save_file_with(path, SaveOptions())

	def save_file_lossy(self, path: str | os.PathLike[str]) -> None:
		"""save_file without the lost-content gate: writes even when the
		write deletes content from the file. The caller owns that choice. Never
		raises SaveRefused - the gate is the one thing it skips. The changed
		check still applies."""
		self.save_file_with(path, SaveOptions(lossy=True))

	def save_file_with(self, path: str | os.PathLike[str], opts: SaveOptions) -> bool:
		"""The save the options describe: True when it kept the lines, as
		save_file_keep_lines says. All the save calls come here. A negative
		mode is a ValueError."""
		_want_count("save_file_with", "mode", opts.mode)
		# First, and no option overrides it: whatever else is true, the save
		# would write a newer format's lines by these rules.
		if self._newer:
			raise SaveTooNew(path)
		# Then the stamp this save writes would say lines an older format wrote were this one's.
		line = self._file.unconverted()
		if line:
			raise SaveOldFormat(path, line)
		# The document keeps the block whether or not the write goes, so the
		# next save, with the option or not, writes it again.
		if opts.banner:
			self.set_banner(True)
		lost = self.lost_count()
		if opts.keep_lines:
			text, kept = self._keep_lines_stamped()
		else:
			text, kept = self.to_canonical(), False
		if not opts.lossy and not kept and lost > 0:
			raise SaveRefused(path, lost)
		# The is-a-directory rows of Save outcomes answer before the checks,
		# which would read such a path as a change or as something there.
		if _names_a_directory(os.fspath(path)):
			raise SaveFailed(f"{os.fspath(path)}: is a directory", WriteStatus.IsDirectory)
		# Before the changed check, so a create that loses to another program
		# is told the file is there.
		if opts.create:
			if _something_at(path):
				raise SaveExists(path)
			_after_create_check(path)
		# The bytes at the path have to be ones this document has seen there,
		# whatever file the path names now. That's a check and not a lock: an
		# edit between it and the rename is still lost.
		want = _Expect.ANY if opts.force else self._file.expects(path)
		if want is None:
			# A create whose check found nothing, meeting a file here, lost the race to whatever made it, so it gets the create's refusal, as the order above says (2026113010332686).
			if opts.create and _something_at(path):
				raise SaveExists(path)
			raise SaveChanged(path)
		if opts.create:
			want = _Expect.NOTHING
		elif want is _Expect.NO_FILE:
			_after_create_check(path)
		_save_text(path, text, want, opts.mode, self._file if want is _Expect.ANY and not opts.force else None)
		self._file.saved = text
		return kept

	def diagnostics(self) -> list[Diagnostic]:
		# A copy: the reference hands out a borrowed view nobody can append to,
		# and the document's own list would let a caller's edit and the
		# document's next append overwrite each other.
		return list(self.diags)

	def lost_count(self) -> int:
		"""How many lines or values parsing dropped that canonical output cannot
		re-emit - bad indentation, an unusable selector, a line past the depth
		cap. Content-malformed lines do NOT count: those are retained as trivia
		and survive a save. Nonzero means a save_file would delete hand-written
		content, so save_file refuses then (save_file_lossy overrides), and
		save_file_keep_lines does when it cannot keep the lines. It also counts
		lines the load kept as written that an edit took and design.md's
		kept-lines table does not let it take."""
		return self._lost + self._kept_shortfall()

	def newer_format(self) -> bool:
		"""The text named a newer format than this reader's, the one H006
		hints at, from a load or a parse, or a merged layer's did. Reads work
		as usual, and so do edits, but every save raises SaveTooNew, since it
		would write the lines by these rules."""
		return self._newer

	def _kept_shortfall(self) -> int:
		"""Kept lines the document owes and no longer holds. Free on a
		document that never had one."""
		if self._kept_owed == 0:
			return 0
		return max(self._kept_owed - self._kept_lines(), 0)

	def _kept_lines(self) -> int:
		"""Kept lines in the live tree and the orphans. From _ROOT, since a
		removed node stays in the arena; a stack, since a recursive walk
		overflowed Windows' 1 MB main stack on the deepest legal document."""
		n = _kept_in(self.orphans)
		stack = [_ROOT]
		while stack:
			nd = self.arena[stack.pop()]
			n += _kept_in_lists(nd)
			stack.extend(nd.children)
		return n

	def _taken(self, node: int) -> int:
		"""The kept lines a remove of node takes, by design.md's table: every
		one written inside its block, and the one written as its own line. Read
		from where the lines sit before the edit, so a remove that drops one
		beside its target is caught by the gate rather than allowed."""
		nd = self.arena[node]
		n = _kept_in(nd.inside()) + _kept_in(nd.head()) + _kept_in(a[1] for a in nd.among())
		if _heads_block(nd) and nd.leading()[-1].is_kept_line():
			n += 1
		stack = list(nd.children)
		while stack:
			c = self.arena[stack.pop()]
			n += _kept_in_lists(c)
			stack.extend(c.children)
		return n

	def error_count(self) -> int:
		"""How many error-severity diagnostics the document has - the "did
		this file have errors?" predicate, so recover-and-continue can't read
		as success by accident. Counts whatever diagnostics() holds (after
		load_and_validate, that includes validation errors)."""
		return sum(1 for d in self.diags if d.severity == Severity.Error)

	@staticmethod
	def load_and_validate(text: str, schema_text: str, strictness: Strictness) -> Document:
		"""One-shot load-and-validate: parse at a strictness, validate against a
		schema, and hand back the document with ONE combined diagnostics
		list (parse first, then validation - the order `check --schema`
		prints), so half the errors can't vanish because a caller forgot one
		of the two lists. As parse_with, only Strict can fail, raising
		LoadError on any error in that combined list, a schema finding
		included; it holds the validated document. Below Strict,
		error_count() answers "did it fail". An empty schema text skips
		validation entirely, and one that does not load adds a lone V099, as
		validate() does. H001 hints the schema disavows (a declared repeat
		upper bound above 1) are dropped. The schema text is parsed and handed
		to load_and_validate_with."""
		if not _trim(schema_text):
			return _Parser().parse(text, strictness)._strict_gate()
		return Document.load_and_validate_with(text, Document.parse(schema_text), strictness)

	@staticmethod
	def load_and_validate_with(text: str, schema: Document, strictness: Strictness) -> Document:
		"""load_and_validate with a schema already parsed, so a program that
		validates on every start parses its schema once. Same combined list,
		same strict rule, same lone V099 for a schema that did not load, and
		the same hints dropped. The schema is always validated against, as
		validate() does; only the text form skips an empty one. parse_with
		then validate() is not the same: diagnostics() and error_count() keep
		the load's values, the disavowed hints stay, and Strict fails only on
		a load error."""
		doc = _Parser().parse(text, strictness)
		# validate() would give the same lone V099; a broken schema disavows
		# no hints either, so nothing is suppressed.
		fault = _schema_load_fault(schema)
		if fault is not None:
			doc.diags.append(fault)
			return doc._strict_gate()
		vdiags = doc.validate(schema)
		doc.diags.extend(vdiags)
		suppress_declared_repeats(schema, doc.diags)
		suppress_declared_reopens(schema, doc.diags)
		return doc._strict_gate()

	def strictness(self) -> Strictness:
		return self._strictness

	# Formatter

	def to_canonical(self) -> str:
		"""Canonical form: block layout, tabs, insertion order, minimal quoting,
		redundancy collapsed, comments re-emitted as attached trivia. Scalar
		text is never rewritten.

		The text names this format: its stamp is rewritten to say so, or
		STAMP_LINE is added at the end, as every save does. A document naming
		a newer format keeps its stamp."""
		text = self._canonical_text()
		t = _stamped(text)
		return text if t is None else t

	def _canonical_text(self) -> str:
		"""to_canonical() as the document has it, with no stamp step."""
		e = _Emit(False)
		self._emit_all(e)
		return "".join(e.out)

	@staticmethod
	def parse_keep_lines(text: str, strictness: Strictness) -> Document:
		"""parse_with, keeping the text for to_text_keep_lines(). The document
		is the same one parse_with gives; only the save differs."""
		doc = _Parser().parse(text, strictness)
		doc._keep_source(text)
		return doc._strict_gate()

	@staticmethod
	def load_file_keep_lines(path: str | os.PathLike[str], strictness: Strictness) -> tuple[Document, FileStatus]:
		"""load_file_with, keeping the text for to_text_keep_lines()."""
		return Document._load_file_gated(path, strictness, True)

	def _keep_source(self, text):
		self._source = "" if self._canonical_text() == text else text

	def to_text_keep_lines(self) -> tuple[str, bool]:
		"""The text a save that keeps lines writes, and whether it kept them.
		Each line the edits did not touch is the loaded text's own line, byte
		for byte; a changed value is written into its line; new lines are
		indented the way the lines around them are. The result has to reload
		as this document. When it does not, or the document was not loaded
		with parse_keep_lines or load_file_keep_lines, or it took a merge, or
		an edit took a kept line it should not have, this is to_canonical()
		and False. Its stamp names this format, as to_canonical()'s does, so
		a kept file without one gets STAMP_LINE as a new last line. A kept
		text that ends in a raw block left open has nowhere to put one, as in
		`migrate`, so it goes without. The line ends the way new lines do.
		A document from a newer format (see newer_format) raises SaveTooNew
		with an empty path, as its save does, since a program that writes this
		text would write its lines by these rules."""
		if self._newer:
			raise SaveTooNew("")
		line = self._file.unconverted()
		if line:
			raise SaveOldFormat("", line)
		return self._keep_lines_stamped()

	def _keep_lines_stamped(self) -> tuple[str, bool]:
		"""to_text_keep_lines() past its newer-format refusal."""
		t, ok = self._keep_lines_text()
		if not ok:
			return self.to_canonical(), False
		eol = _majority_eol(self._source or t)
		s = _stamped(t, eol)
		return (t if s is None else s), True

	def _keep_lines_text(self) -> tuple[str, bool]:
		"""to_text_keep_lines() with no stamp step, the canonical side
		included."""
		# The reparse check cannot see a kept line gone from both the tree and
		# the text, so falling back leaves it to the lost-count gate.
		if self._source is not None and self._kept_shortfall() == 0:
			t = _keep_lines(self._source, self)
			if t is not None:
				return t, True
		return self._canonical_text(), False

	def save_file_keep_lines(self, path: str | os.PathLike[str]) -> bool:
		"""save_file with to_text_keep_lines(): True when it kept the lines,
		False when it wrote the canonical form instead. A line the load dropped
		comes back as written when the lines are kept, so this refuses the way
		save_file does only when it would write canonical."""
		return self.save_file_with(path, SaveOptions(keep_lines=True))

	def _emit_marked(self):
		e = _Emit(False)
		e.lines = True
		self._emit_all(e)
		# Piece indexes to offsets in the joined text.
		offs = [0]
		for piece in e.out:
			offs.append(offs[-1] + len(piece))
		return _Marked(
			"".join(e.out),
			[(offs[at], line) for at, line in e.marks],
			[(offs[a], offs[b], pad) for a, b, pad in e.bodies],
			[(offs[a], offs[b]) for a, b in e.spans],
		)

	def _index_refuses(self, e, open_, tail, segs):
		"""True when a reload keeps a clean field line with an index in its
		path where the emit model stands, after its resolve found a live
		parent: an index selects none of the instances written before it
		(E003), or one reaches stacked items before the last segment (E001).
		Lines held open since the last binding line are walked first, as the
		reload opens them."""
		if any(t[1] != _LAZY for t in tail):
			return False
		if open_ < 0:
			node = _ROOT
		elif open_ < len(e.lv):
			node = e.lv[open_][3]
		else:
			return False
		# Of the first node's children, only those written so far.
		upto = e.lv[open_ + 1][4] + 1 if open_ + 1 < len(e.lv) else 0
		if open_ >= 0:
			node = self._written_opens(node, e.lv[open_][4] + 1)
			if node != e.lv[open_][3]:
				upto = -1
		held = []
		for indent, _ in tail:
			text = next((lz[1] for lz in reversed(e.lazies) if lz[0] == indent), None)
			if text is None:
				return False
			tok = Tokens()
			tokenize(text, ":", False, Rules.Current, tok)
			try:
				segments, _ = _path_of(tok, tok.src)
			except _PathError:
				return False
			held.extend(segments)
		for seg in held:
			node = self._written_step(node, upto, seg)
			if node is None:
				# Opening it creates a field, with no instance under it.
				return True
			node = self._written_opens(node, upto)
			upto = -1
		through = any(_by_index(g) for g in segs[:-1])
		for i, seg in enumerate(segs):
			found = self._written_step(node, upto, seg)
			among, upto = upto, -1
			if found is not None:
				if through and i + 1 < len(segs) and _stacks(self.arena[found]):
					return True
				node = self._written_opens(found, among)
			elif _by_index(seg):
				return True
			else:
				# Created, so every index after it selects nothing.
				return any(_by_index(g) for g in segs[i + 1:])
		return False

	def _written_opens(self, node, upto):
		"""The node a field under `node` binds in on a reload, as the parser's _array_opens() finds it: under a bracket array, the instance of its name with no value among the parent's first `upto` children (all of them for -1)."""
		nd = self.arena[node]
		if nd.value.kind != "array" or _stacks(nd):
			return node
		kids = self.arena[nd.parent].children
		if upto >= 0:
			kids = kids[:upto]
		return next((c for c in kids if self.arena[c].value.kind == "empty" and self.arena[c].name == nd.name), node)

	def _written_step(self, cur, upto, seg):
		"""The child a reload's path step selects under `cur` among its first
		`upto` children (all of them for -1), as the parser's _found_step()
		does."""
		kids = self.arena[cur].children
		if upto >= 0:
			kids = kids[:upto]
		sel = seg.selector
		nth = 0
		for c in kids:
			nd = self.arena[c]
			if nd.name != seg.name:
				continue
			if sel is None:
				if nd.value.kind == "empty":
					return c
			elif sel[0] == "val":
				if nd.value.kind == "cell" and nd.value.els[0].text == sel[1]:
					return c
			elif sel[0] == "idx":
				if nth == sel[1]:
					return c
				nth += 1
		return None

	def _emit_all(self, e):
		# Explicit stack, children pushed in reverse: the reference handles depths
		# far past Python's recursion limit, so emit must not recurse.
		stack: list = []
		# The top of the file, set off from the first field.
		_push_leads(self, e, self.arena[_ROOT].head(), 0, (_ROOT, "head", 0))
		self._emit_children(self.arena[_ROOT].children, 0, stack)
		while stack:
			idx, depth, would_merge, pos = stack.pop()
			if would_merge is None:
				# Post-children marker. Comments this block owns with no child
				# to take them re-emit one deeper, then the ones that hung on
				# this block after its last child at the block's own depth.
				nd = self.arena[idx]
				if e.record:
					e.near.append((idx, pos))
				_push_leads(self, e, nd.inside(), depth + 1, (idx, "inside", 0))
				_push_leads(self, e, nd.after(), depth, (idx, "after", 0))
				continue
			self._emit_line(idx, pos, depth, would_merge, e)
			# The comments that open this block, above its first child.
			_push_leads(self, e, self.arena[idx].head(), depth + 1, (idx, "head", 0))
			if e.record or self.arena[idx].after() or self.arena[idx].inside():
				# The marker sits under the children, so it pops after them.
				stack.append((idx, depth, None, pos))
			self._emit_children(self.arena[idx].children, depth + 1, stack)
		# Comments that never found a following line re-emit at the end.
		if e.record:
			e.near.append((_ROOT, 0))
		_push_leads(self, e, self.orphans, 0, (_ROOT, "orphans", 0))

	def _settle_kept(self):
		"""Make a misplaced line kept as written into the comment the emitter
		writes it as, wherever it would now bind as written, so the document is
		the one its saved text reloads as and the next edit comes out the same
		either way. One among a list's elements goes above the list, as a
		reload files a comment there. Runs after a load and after each edit,
		and only while the document holds such a line."""
		self._settle_arrays()
		# A line moved out of a list can leave it written inline, which changes
		# what the lines after it sit under, so go again until nothing moves.
		was = self._kept
		while self._kept and self._settle_kept_once():
			pass
		if self._kept:
			self._kept_sum = self._near_sum()
		# One of those may have been the line under a kept array.
		if was:
			self._settle_arrays()

	def _settle_arrays(self):
		"""A kept array line stays kept only while it heads a field with fields
		under it (E028). One a merge or an edit leaves anywhere else would bind
		on a reload, so it is written as a comment, the way the settle writes a
		misplaced line that would read differently."""
		if not self._arrays:
			return
		if self._settle_arrays_once():
			self._refile_all()

	def _refile_all(self):
		"""The lines between every 2 children filed again as a reload files
		them, once the settle wrote kept lines as comments, which a run a blank
		sets off can now take in."""
		stack = [_ROOT]
		while stack:
			n = stack.pop()
			_settle_pairs(self.arena, n, 0)
			stack.extend(self.arena[n].children)
		_settle_first_blank(self.arena, self.orphans)

	def _settle_arrays_once(self):
		"""_settle_arrays(), True when it wrote any line as a comment."""
		any_new = False
		# Lines a raw body adds once written as comments, each one kept.
		added = [0]
		arena = self.arena
		stack = list(arena[_ROOT].children)
		while stack:
			n = stack.pop()
			stack.extend(arena[n].children)
			heads = _heads_block(arena[n])
			t = arena[n].trivia
			if t is None:
				continue
			any_new = _settle_array_run(t.leading, heads, added) or any_new
			# Among a stacked list's items and after them, an array line is
			# kept for where it sits (E001), and a reload keeps it again.
			if _stacks(arena[n]):
				any_new = _settle_array_run(t.after, False, added) or any_new
				continue
			any_new = _settle_array_run(t.inside, False, added) or any_new
			any_new = _settle_array_run(t.after, False, added) or any_new
			among = []
			for at, group in itertools.groupby(t.among, key=lambda a: a[0]):
				run = [a[1] for a in group]
				any_new = _settle_array_run(run, False, added) or any_new
				among.extend((at, lead) for lead in run)
			t.among = among
		any_new = _settle_array_run(self.orphans, False, added) or any_new
		if self._kept_owed > 0:
			self._kept_owed += added[0]
		return any_new

	def _resettle_kept(self):
		"""After an edit. A kept line binds or not by the lines between it and
		the binding line above, so an edit that changed none of the nodes those
		came from cannot move it, and the whole-document emit is skipped
		(20260924d item 2)."""
		if self._kept and (self._walked or self._near_sum() != self._kept_sum):
			self._settle_kept()
		else:
			self._settle_arrays()

	def _near_sum(self):
		"""Everything the emit model reads from the nodes in `_kept_near`: each
		one still at its place in its parent's list, its child count, its
		value's form and its comment lines. A kept line's parent chain needs no
		entry, since a binding line resets the model to its own depth. An exact
		tuple where the reference streams an FNV hash."""
		arena = self.arena
		parts: list[tuple] = []
		for n, pos in self._kept_near:
			nd = arena[n]
			if n == _ROOT:
				parts.append((n, len(nd.children), tuple((c.depth, c.text) for c in self.orphans),
					tuple((c.depth, c.text) for c in nd.head())))
				continue
			kids = arena[nd.parent].children if 0 <= nd.parent < len(arena) else ()
			v = nd.value
			t = nd.trivia
			parts.append((
				n, len(nd.children), pos < len(kids) and kids[pos] == n, _stacks(nd),
				v.kind, len(v.els) if v.kind == "array" else 0,
				None if t is None else (
					tuple((c.depth, c.text) for c in t.leading),
					tuple((c.depth, c.text) for c in t.inside),
					tuple((c.depth, c.text) for c in t.after),
					tuple((c.depth, c.text) for c in t.head),
					tuple((b, c.depth, c.text) for b, c in t.among))))
		return tuple(parts)

	def _settle_kept_once(self):
		e = _Emit(True)
		self._emit_all(e)
		self._kept = e.verbatim > 0
		self._walked = e.walked
		self._kept_near = e.kept_near
		among = []
		for node, site, i, depth in e.fell:
			if site == "among":
				among.append((node, i))
				continue
			if site == "orphans":
				lst = self.orphans
			else:
				t = self.arena[node]._triv()
				lst = {"leading": t.leading, "inside": t.inside, "head": t.head}.get(site, t.after)
			lead = lst[i]
			lead.text = _commented(lead.text)
			lead.depth = depth
			lead.kept = True
		if any(f[1] != "among" for f in e.fell):
			self._refile_all()
		# Out of each list, then onto the end of the leading lines in order.
		moved_any = bool(among)
		places = _Places()
		while among:
			node = among[-1][0]
			out = set()
			while among and among[-1][0] == node:
				out.add(among.pop()[1])
			t = self.arena[node]._triv()
			lines = [a[1] for i, a in enumerate(t.among) if i in out]
			t.among = [a for i, a in enumerate(t.among) if i not in out]
			depth = next((c.depth for c in reversed(t.leading) if not c.text.startswith((" ", "\t"))), 0)
			for lead in lines:
				lead.text = _commented(lead.text)
				lead.depth = depth
				lead.line = 0
				lead.kept = True
			# Right above the line, with its blank above them, as a reload
			# files them.
			self._adopt((_HEIR_TAKES, node), lines, False)
			self._refile_by(node, places)
		# A line moved above the first list in the file is now the first
		# thing written, so its blank goes the way the load's did.
		if moved_any:
			_settle_first_blank(self.arena, self.orphans)
		return moved_any

	def _emit_children(self, kids, depth, stack):
		"""Emit a sibling run. The parent walk already knows whether an earlier
		same-name sibling is empty (the raw same-line-fence hazard), so one
		seen-empties set here replaces a per-child rescan of the whole run.
		Iterative shape: the flags are computed per run and ride the stack."""
		entries = []
		empties = set()
		for pos, c in enumerate(kids):
			n = self.arena[c]
			wm = n.value.kind == "raw" and n.name in empties
			if n.value.is_empty():
				empties.add(n.name)
			entries.append((c, depth, wm, pos))
		stack.extend(reversed(entries))

	def _emit_line(self, idx, pos, depth, would_merge, e):
		node = self.arena[idx]
		if e.record:
			e.near.append((idx, pos))
		pad = "\t" * depth
		v = node.value
		# Same-line fence spelling can't have an inline comment (an unbalanced
		# quote in the info-string could hide the `#` on reparse), so its
		# trailing comment joins the leading lines instead; the flag comes from
		# the parent's walk. Each blank rides its own comment (or the binding
		# line), never as the first output line.
		trailing = node.trailing()
		leading = node.leading()
		if leading:
			_push_leads(self, e, leading, depth, (idx, "leading", 0))
		out = e.out
		# The kept line just written opens this block on a reload.
		if _heads_block(node):
			e.bound(depth, idx, pos)
			e.open = depth
			e.tail = []
			e.hold = None
			if e.record:
				e.near = [(idx, pos)]
				e.flushed = 0
			return
		if node.blank_before and out:
			out.append("\n")
		e.mark(node.line)
		if would_merge and trailing:
			out.append(pad)
			out.append(trailing)
			out.append("\n")
		out.append(pad)
		out.append(_emit_name(node.name))
		out.append(":")
		# A binding line: a reload's stack is its levels and nothing else.
		e.bound(depth, idx, pos)
		e.open = depth
		if e.tail:
			e.tail = []
		e.hold = None
		if e.record:
			e.near = [(idx, pos)]
			e.flushed = 0
		if depth < len(e.lv):
			e.lv[depth][2] = v.kind != "empty" and not _stacks(node)
		if v.kind == "empty":
			e.span(len(out))
			if trailing:
				out.append("  ")
				out.append(trailing)
			out.append("\n")
		elif v.kind == "array" and _stacks(node):
			# Stacked, with the kept lines where they sat.
			if trailing:
				out.append("  ")
				out.append(trailing)
			out.append("\n")
			among = node.among()
			notes = node.notes()
			column = "\t" * (depth + 1)
			nxt = noted = 0
			for i, el in enumerate(v.els):
				while nxt < len(among) and among[nxt][0] <= i:
					_push_leads(self, e, (among[nxt][1],), depth + 1, (idx, "among", nxt))
					nxt += 1
				out.append(column)
				out.append("- ")
				out.append(_emit_scalar(el))
				while noted < len(notes) and notes[noted][0] == i:
					out.append("  ")
					out.append(notes[noted][1])
					noted += 1
				out.append("\n")
				e.placed(column)
				if depth < len(e.lv):
					e.lv[depth][0] = True
			while nxt < len(among):
				_push_leads(self, e, (among[nxt][1],), depth + 1, (idx, "among", nxt))
				nxt += 1
		elif v.kind == "cell":
			at = len(out)
			out.append(" ")
			out.append(_emit_scalar(v.els[0]))
			e.span(at)
			if trailing:
				out.append("  ")
				out.append(trailing)
			out.append("\n")
		elif v.kind == "array":
			at = len(out)
			out.append(" ")
			out.append(_emit_array(v.els))
			e.span(at)
			if trailing:
				out.append("  ")
				out.append(trailing)
			out.append("\n")
		else:
			# Child-indent spelling is canonical: bare name line, fenced block one
			# level deeper, verbatim content. Exception: if an earlier same-name
			# sibling is empty, the bare `name:` header would merge into it on
			# reparse and the fence would fill that instance instead - so use the
			# same-line spelling there.
			if would_merge:
				out.append(" ")
			else:
				if trailing:
					out.append("  ")
					out.append(trailing)
				out.append("\n")
			body_pad = "\t" * (depth + 1)
			fence = v.fence_char * v.fence_len
			if not would_merge:
				out.append(body_pad)
			out.append(_emit_fence_line(v))
			out.append("\n")
			body = len(out)
			if v.content:
				for ln in v.content.split("\n"):
					if ln:
						out.append(body_pad)
					out.append(ln)
					out.append("\n")
			if e.lines:
				e.bodies.append((body, len(out), depth + 1))
			out.append(body_pad)
			out.append(fence)
			out.append("\n")

	# Accessor: path resolution

	def _name_index(self):
		idx = self._index
		if idx is None:
			idx = _NameIndex({}, {}, [_NIL] * len(self.arena))
			# From the root, not across the arena: a removed subtree's nodes are
			# still there with their child lists intact, so an arena walk
			# indexes every node the document ever held. Chains stay in file
			# order - a chain is one parent's same-named children, and each
			# parent's are appended in order.
			stack = [_ROOT]
			while stack:
				p = stack.pop()
				for c in self.arena[p].children:
					idx.append(_name_key(p, self.arena[c].name), c)
					stack.append(c)
			self._index = idx
		return idx

	def _children_named(self, parent, name):
		idx = self._name_index()
		out = []
		c = idx.first.get(_name_key(parent, name), _NIL)
		while c != _NIL:
			if self.arena[c].name == name and self.arena[c].parent == parent:
				out.append(c)
			c = idx.next_same[c]
		return out

	# codeql[py/mixed-tuple-returns] a tagged tuple, for the Rust twin's enum, as listed below
	def _resolve_from(self, start, segs, group=False):
		# Returns ("none",) | ("one", idx) | ("many", [idx]) | ("slots", [entry]).
		# A slots entry is a node idx, or the Status saying why the sub-path did
		# not reach one node (NotFound missing, Multiple ambiguous).
		# The per-instance sub-resolution behind a wildcard is the same walk
		# over the remaining segments, run flat (_resolve_slots) rather than one
		# frame per wildcard: a path can have a wildcard per document level,
		# and the frame budget is small. A wildcard inside the sub-walk widens
		# the run rather than ending it, so the two compose.
		# group: a sub-path reaching several nodes joins the slot list instead
		# of becoming one Multiple slot. Reads want the slot per instance, so
		# they leave it off; remove and exists want every node behind the
		# wildcard.
		cur = list(start)
		for i, seg in enumerate(segs):
			nxt = []
			for node in cur:
				if seg.star:
					nxt.extend(self.arena[node].children)
				else:
					nxt.extend(self._children_named(node, seg.name))
			if seg.star:
				# Name wildcard: same per-slot split as `(*)`, over every child.
				rest = segs[i + 1:]
				slots = []
				for inst in nxt:
					if not rest:
						slots.append(inst)
					else:
						slots.extend(self._resolve_slots(inst, rest, group))
				return ("slots", slots)
			sel = seg.selector
			if sel is None:
				cur = nxt
			elif sel[0] == "val":
				want = sel[1]
				cur = [c for c in nxt if _single_scalar(self.arena[c].value) and _disp_key(self.arena[c].value) == want]
			elif sel[0] == "idx":
				k = sel[1]
				cur = [nxt[k]] if k < len(nxt) else []
			else:
				# Wildcard: remaining path resolves per-instance; slots stay aligned.
				rest = segs[i + 1:]
				slots = []
				for inst in nxt:
					if not rest:
						slots.append(inst)
					else:
						slots.extend(self._resolve_slots(inst, rest, group))
				return ("slots", slots)
		if len(cur) == 0:
			return ("none",)
		if len(cur) == 1:
			return ("one", cur[0])
		return ("many", cur)

	def _resolve_slots(self, inst, rest, group=False):
		# The slots one wildcard instance contributes: normally one - a node
		# index, or the Status saying why the sub-path did not reach one node
		# (NotFound missing, Multiple ambiguous) - but a further wildcard in
		# `rest` contributes its own slots to the same flat run. Walked with an
		# explicit stack rather than one frame per wildcard: a path can have a
		# wildcard per document level, and the frame budget is small. The stack
		# is depth-first with children pushed in reverse, so slots come out in
		# file order.
		out = []
		stack = [([inst], rest)]
		while stack:
			cur, segs = stack.pop()
			split = False
			for i, seg in enumerate(segs):
				sel = seg.selector
				nxt = []
				for node in cur:
					if seg.star:
						nxt.extend(self.arena[node].children)
					else:
						nxt.extend(self._children_named(node, seg.name))
				if seg.star or (sel is not None and sel[0] == "wild"):
					tail = segs[i + 1:]
					if not tail:
						out.extend(nxt)
					else:
						stack.extend(([c], tail) for c in reversed(nxt))
					split = True
					break
				if sel is None:
					cur = nxt
				elif sel[0] == "val":
					want = sel[1]
					cur = [c for c in nxt if _single_scalar(self.arena[c].value) and _disp_key(self.arena[c].value) == want]
				else:
					k = sel[1]
					cur = [nxt[k]] if k < len(nxt) else []
			if split:
				continue
			if len(cur) == 0:
				out.append(Status.NotFound)
			elif len(cur) == 1:
				out.append(cur[0])
			elif group:
				out.extend(cur)
			else:
				out.append(Status.Multiple)
		return out

	def _resolve(self, path, group=False):
		# Returns a _resolve_from result, or ("err", Status). group puts every
		# node behind a wildcard slot in the list, for the callers that act on
		# the whole match rather than read one value per instance.
		# The same paths check_set_path calls BadPath or ValueInPath: a query has
		# no value part, and an empty one names nothing.
		try:
			segments, value_text = _scan_lookup(path)
		except _PathError:
			return ("err", Status.BadPath)
		if value_text is not None or not segments:
			return ("err", Status.BadPath)
		return self._resolve_from([_ROOT], segments, group)

	def count(self, path: str) -> int:
		"""Instance count at a path (0 when nothing matches)."""
		return self.read_count(path).value

	def read_count(self, path: str) -> Read[int]:
		"""count() with a status: Good, NotFound when the path matches
		nothing, or BadPath when it cannot be read as a path. A wildcard with
		no slots matches nothing, as in read_int_array(). .line is set when
		the path reaches one node."""
		r = self._resolve(path)
		tag = r[0]
		if tag == "err":
			return Read(0, r[1], None)
		if tag == "none" or (tag == "slots" and not r[1]):
			return Read(0, Status.NotFound, None)
		if tag == "one":
			return Read(1, Status.Good, None)._at(self.arena[r[1]].line, None)
		return Read(len(r[1]), Status.Good, None)

	def paths(self) -> list[str]:
		"""Every field path in the document, in file order, deduplicated - a
		query recipe for tooling. A segment that is not bare-name-safe is
		emitted quoted and escaped - the form the path scanner accepts - so
		each path is a well-formed lookup path and nothing in the document is
		hidden. The instances of a repeated field share one path here, and
		instance_paths gives each its own, with an index."""
		out = []
		seen = set()
		stack = [(c, "") for c in reversed(self.arena[_ROOT].children)]
		while stack:
			node, prefix = stack.pop()
			seg = _emit_name(self.arena[node].name)
			path = seg if not prefix else prefix + "." + seg
			if path not in seen:
				seen.add(path)
				out.append(path)
			stack.extend((c, path) for c in reversed(self.arena[node].children))
		return out

	def line(self, path: str) -> int:
		"""1-based source line of the binding at a path, for consumer checks the
		schema cannot express. 0 when the path does not resolve to exactly one
		node, or the node was writer-built. Merged instances cite the first
		binding's line, matching diagnostics."""
		return self.read_line(path).value

	def read_line(self, path: str) -> Read[int]:
		"""line() with a status: Good, NotFound when the path matches
		nothing, Multiple when it matches more than one node, as the typed
		reads say, or BadPath when it cannot be read as a path. A writer-built
		node is Good with 0. .line is set too."""
		tag, n = self._node_at(path)
		if tag == "err":
			return Read(0, n, None)
		return Read(self.arena[n].line, Status.Good, None)._at(self.arena[n].line, None)

	def authored_name(self, path: str) -> str:
		"""The field name at a path exactly as the author wrote it (case
		unfolded, outer quotes stripped), so a message can echo `SYMBOLS` when
		the file said SYMBOLS. Escape sequences stay as written too: a name is
		stored, compared and emitted with its escapes RESOLVED, so this is the
		one call that hands the source spelling back - which is what an
		as-authored accessor is for. Resolution mirrors line(): empty when the path
		does not resolve to exactly one node. Merged instances keep the first
		binding's spelling; a writer-built node keeps the spelling the setter's
		path used."""
		return self.read_authored_name(path).value

	def read_authored_name(self, path: str) -> Read[str]:
		"""authored_name() with a status, the way read_line() has them:
		Multiple for a repeated field, NotFound or BadPath otherwise."""
		tag, n = self._node_at(path)
		if tag == "err":
			return Read("", n, None)
		return Read(self.arena[n].name_src, Status.Good, None)._at(self.arena[n].line, None)

	def kind(self, path: str) -> ValueKind:
		"""What the value at a path is: scalar, array, raw block or empty, so a
		generic tool can pick its read without trying each. It answers from
		the stored form, so `x: [80]` is an array though a scalar read takes
		it. Empty when the path does not resolve to exactly one node, as
		line() gives 0; read_kind() says which miss it was."""
		return self.read_kind(path).value

	def read_kind(self, path: str) -> Read[ValueKind]:
		"""kind() with a status, the way read_line() has them: Good,
		NotFound, Multiple for a repeated field, or BadPath. An empty value is
		Good with ValueKind.Empty, so a written `x:` and a missing field read
		apart. .line is set too."""
		tag, n = self._node_at(path)
		if tag == "err":
			return Read(ValueKind.Empty, n, None)
		return Read(_VALUE_KINDS[self.arena[n].value.kind], Status.Good, None)._at(self.arena[n].line, None)

	def lines(self, path: str) -> list[int]:
		"""The plural line(): 1-based source lines at a path, one per instance in file order, so a repeated field - the case that most wants a citable line - yields each instance's. An instance's line is the first that bound it, since a later line with the same name and value merges into it (H002) and adds no entry. Wildcard slots that did not resolve stay in the list as 0, and a writer-built node is 0, so indices keep matching count()."""
		return self.read_lines(path).value

	def read_lines(self, path: str) -> Read[list[int]]:
		"""lines() with a status: Good, NotFound when the path matches
		nothing, or BadPath when it cannot be read as a path, the way
		read_count() has them. Unresolved wildcard slots stay 0 as in
		lines(), and still count as a match. .line is set when the path
		reaches one node."""
		r = self._resolve(path)
		tag = r[0]
		if tag == "err":
			return Read([], r[1], None)
		if tag == "none" or (tag == "slots" and not r[1]):
			return Read([], Status.NotFound, None)
		if tag == "one":
			return Read([self.arena[r[1]].line], Status.Good, None)._at(self.arena[r[1]].line, None)
		if tag == "many":
			return Read([self.arena[n].line for n in r[1]], Status.Good, None)
		return Read([self.arena[n].line if isinstance(n, int) else 0
			for n in r[1]], Status.Good, None)

	def children(self, path: str) -> list[str]:
		"""Child field names under a path, in file order, duplicates included -
		the "what keys are in this section?" question paths() (deduplicated,
		path-shaped) cannot answer. "" enumerates the top level. A path with
		several instances lists the children of each in turn, the way a dotted
		path reaches all of them. Names come back as stored; quote_segment()
		makes one splice-safe in a path."""
		return self.read_children(path).value

	def read_children(self, path: str) -> Read[list[str]]:
		"""children() with a status: Good, NotFound when the path matches
		nothing, or BadPath when it cannot be read as a path, the way
		read_count() has them. A node with no children is Good with an empty
		list, so an empty section and a missing one read differently. .line is
		set when the path reaches one node."""
		line = 0
		if not _trim(path):
			nodes = [_ROOT]
		else:
			r = self._resolve(path)
			tag = r[0]
			if tag == "err":
				return Read([], r[1], None)
			if tag == "none" or (tag == "slots" and not r[1]):
				return Read([], Status.NotFound, None)
			if tag == "one":
				nodes = [r[1]]
				line = self.arena[r[1]].line
			elif tag == "many":
				nodes = r[1]
			else:
				nodes = [n for n in r[1] if isinstance(n, int)]
		names = [self.arena[c].name for n in nodes for c in self.arena[n].children]
		return Read(names, Status.Good, None)._at(line, None)

	def instance_paths(self) -> list[str]:
		"""paths() one instance at a time: every binding's path in file order,
		with `(i)` on each segment whose name repeats under its parent, so
		each path reads exactly one node and a repeated block is walked
		instance by instance. Segments are written as paths() writes them."""
		return [p for _, p in self._instance_walk()]

	def fields(self) -> list[Field]:
		"""instance_paths() as a field list: each binding's path, name, value
		and line, in the same order."""
		return [self._field_of(n, p) for n, p in self._instance_walk()]

	def read_fields(self, path: str) -> Read[list[Field]]:
		"""read_instances() with each instance's path, name and line beside its
		value. The path is the one instance_paths() writes for that node, so
		two instances with one value still get paths that read one each. An
		unresolved wildcard slot is an all-empty Field, line 0."""
		r = self._resolve(path)
		tag = r[0]
		if tag == "err":
			return Read([], r[1], None)
		if tag == "none" or (tag == "slots" and not r[1]):
			return Read([], Status.NotFound, None)
		line = 0
		if tag == "one":
			nodes = [r[1]]
			line = self.arena[r[1]].line
		else:
			nodes = r[1]
		_, places = self._instance_places()
		out = [self._field_of(n, self._instance_path_of(places, n)) if isinstance(n, int) else Field() for n in nodes]
		return Read(out, Status.Good, None)._at(line, None)

	def read_child_fields(self, path: str) -> Read[list[Field]]:
		"""read_children() with each child's path, value and line beside its
		name, paths written as instance_paths() writes them. "" is the top
		level."""
		line = 0
		if not _trim(path):
			nodes = [_ROOT]
		else:
			r = self._resolve(path)
			tag = r[0]
			if tag == "err":
				return Read([], r[1], None)
			if tag == "none" or (tag == "slots" and not r[1]):
				return Read([], Status.NotFound, None)
			if tag == "one":
				nodes = [r[1]]
				line = self.arena[r[1]].line
			elif tag == "many":
				nodes = r[1]
			else:
				nodes = [n for n in r[1] if isinstance(n, int)]
		_, places = self._instance_places()
		out = [self._field_of(c, self._instance_path_of(places, c)) for n in nodes for c in self.arena[n].children]
		return Read(out, Status.Good, None)._at(line, None)

	def _field_of(self, node: int, path: str) -> Field:
		n = self.arena[node]
		return Field(path, n.name, n.value.display(), n.line)

	def _instance_places(self) -> tuple[list[int], list[tuple[int, int | None] | None]]:
		# Where each node sits for instance_paths(), by arena index: the node
		# above it, and its (i) where its name repeats there. Also the nodes in
		# file order. A node no longer in the tree has no place. Numbers only,
		# so a read builds the paths of the nodes it names and no others: every
		# node's path under a 1 MB name is 1 MB each (2026121521013629). One
		# walk, so a field list costs the same however wide its parent is; a
		# lookup per path would scan every sibling each time.
		order: list[int] = []
		places: list[tuple[int, int | None] | None] = [None] * len(self.arena)
		stack = [_ROOT]
		while stack:
			node = stack.pop()
			kids = self.arena[node].children
			total: dict[str, int] = {}
			for c in kids:
				name = self.arena[c].name
				total[name] = total.get(name, 0) + 1
			at: dict[str, int] = {}
			for c in kids:
				name = self.arena[c].name
				nth = None
				if total[name] > 1:
					nth = at.get(name, 0)
					at[name] = nth + 1
				places[c] = (node, nth)
			if node != _ROOT:
				order.append(node)
			stack.extend(reversed(kids))
		return order, places

	def _instance_segment(self, node: int, nth: int | None) -> str:
		seg = _emit_name(self.arena[node].name)
		if nth is not None:
			seg += f"({nth})"
		return seg

	def _instance_path_of(self, places: list[tuple[int, int | None] | None], node: int) -> str:
		# One node's instance_paths() path, from _instance_places(). "" for a
		# node no longer in the tree.
		segs = []
		n = node
		while n != _ROOT:
			place = places[n]
			if place is None:
				return ""
			segs.append(self._instance_segment(n, place[1]))
			n = place[0]
		segs.reverse()
		return ".".join(segs)

	def _instance_walk(self) -> list[tuple[int, str]]:
		# Every node under the root with its instance path, in file order. A
		# parent comes before its children, so each path is its parent's plus
		# one segment.
		order, places = self._instance_places()
		row = [0] * len(self.arena)
		out: list[tuple[int, str]] = []
		for n in order:
			place = places[n]
			if place is None:
				continue
			up, nth = place
			path = self._instance_segment(n, nth)
			if up != _ROOT:
				path = out[row[up]][1] + "." + path
			row[n] = len(out)
			out.append((n, path))
		return out

	def instances(self, path: str) -> list[str]:
		"""Instance values at a path, in file order. Wildcard slots that did not
		resolve stay in the list as "" so indices keep matching count()."""
		return self.read_instances(path).value

	def read_instances(self, path: str) -> Read[list[str]]:
		"""instances() with a status: Good, NotFound when the path matches
		nothing, or BadPath when it cannot be read as a path, the way
		read_count() has them. Unresolved wildcard slots stay "" as in
		instances(), and still count as a match, as they do in read_count().
		.line is set when the path reaches one node."""
		r = self._resolve(path)
		tag = r[0]
		if tag == "err":
			return Read([], r[1], None)
		if tag == "none" or (tag == "slots" and not r[1]):
			return Read([], Status.NotFound, None)
		if tag == "one":
			return Read([self.arena[r[1]].value.display()], Status.Good, None)._at(self.arena[r[1]].line, None)
		if tag == "many":
			return Read([self.arena[n].value.display() for n in r[1]], Status.Good, None)
		return Read([self.arena[n].value.display() if isinstance(n, int) else ""
			for n in r[1]], Status.Good, None)

	# Writer: typed emit, defaults, comments, structural edits
	# The reverse of the Accessor. A setter builds the canonical stored text for a
	# typed value (the inverse of the matching read) and places it at a path,
	# creating intermediate nodes on the way. Reads and to_canonical walk the
	# children lists, so mutating the arena directly is enough.

	@staticmethod
	def new() -> Document:
		"""A fresh document with no bindings - the start point for schema-driven
		generation. Set values, then to_canonical()."""
		return Document.parse("")

	def _new_child(self, parent, name, name_src, value):
		# A list written stacked would get the child after its elements, which
		# reloads as E001, so it goes inline.
		if _stacks(self.arena[parent]) and _unstack(self.arena[parent]):
			self._refile(parent)
		idx = len(self.arena)
		node = _Node(name, value, parent, 0, name_src)
		# Hand-written files separate top-level sections with a blank line;
		# writer-built ones do the same (the emitter never blanks line 1).
		node.blank_before = parent == _ROOT
		self.arena.append(node)
		self.arena[parent].children.append(idx)
		if self._index is not None:
			self._index.append(_name_key(parent, name), idx)
		# Kept lines that end the block stay where they were, so the new field goes after the last of them, as a reload files them. The comments after it stay at the end, and so does a kept line the settle wrote as a comment, since a reload reads it as one.
		if parent == _ROOT:
			tail = self.orphans
		else:
			t = self.arena[parent].trivia
			tail = t.inside if t is not None else []
		k = next((k for k in range(len(tail) - 1, -1, -1) if not tail[k].text.startswith("#")), -1)
		if k >= 0:
			node._triv().leading = tail[:k + 1]
			del tail[:k + 1]
			_restep(tail)
		last = len(self.arena[parent].children) - 1
		above = self.arena[self.arena[parent].children[last - 1]] if last > 0 else None
		# _own_tail() first, since _blank_after_block() can walk a long child list. A kept line under the field above leaves it all as built too.
		if above is not None and _own_tail(above) and all(ln.text.startswith("#") for ln in above.after()) and _set_off_tail(self.arena, self.arena[parent].children[:-1], last - 1, self._blank_after_block(parent)):
			_blank_over(node)
		# Kept lines went above the field, so what's under them stays as built.
		self._settle(parent, last if k >= 0 else max(last, 1))
		return idx

	def _blank_after_block(self, n):
		"""_blank_under() for a node's whole block, read from the tree."""
		while n != _ROOT:
			if any(ln.blank_before for ln in self.arena[n].after()):
				return True
			kids = self.arena[self.arena[n].parent].children
			if kids[-1] != n:
				pos = kids.index(n)
				# A blank above a dotted line is on its last name by now, so a header with one right under it counts, or the answer would change with a save (2026122615410347).
				return _blank_under(self.arena, kids, pos, False) or _blank_inside(self.arena, kids[pos + 1])
			n = self.arena[n].parent
		return _blank_footer(self.orphans)

	def check_set_path(self, path: str) -> SetStatus:
		"""Whether a setter could write at this path, and why not when it could
		not, so a consumer's error message need not guess. Ok means the same
		validation _place() runs would pass; nothing is created. It gives only
		the path reasons, BadPath to UnderArray. A setter can still refuse its
		value on an Ok path, and its own status says why."""
		try:
			segments, value_text = _scan_lookup(path)
		except _PathError:
			return SetStatus.BadPath
		return self._probe_write(segments, value_text, [])

	def _probe_write(self, segments, value_text, trail: list) -> SetStatus:
		"""The validation walk check_set_path and _place share. `trail`
		collects where each segment ended up - None from the point the path
		falls off the existing tree - so _place can create from exactly there
		instead of scanning the path and walking the tree a second time."""
		trail.clear()
		if value_text is not None:
			return SetStatus.ValueInPath
		if not segments:
			return SetStatus.BadPath
		# Writer side of the load-time nesting cap: never create deeper.
		if len(segments) > MAX_DEPTH:
			return SetStatus.TooDeep
		# The probe walk _place() validates with: once it falls off the existing
		# tree, a later `(k)` can never match (fresh intermediates are created
		# childless), so an index segment past that point is unresolvable.
		probe = _ROOT
		for seg in segments:
			if seg.star:
				return SetStatus.Wildcard
			sel = seg.selector
			if sel is not None and sel[0] == "wild":
				return SetStatus.Wildcard
			if sel is not None and sel[0] == "idx":
				if probe is None:
					return SetStatus.NoSuchIndex
				matches = self._children_named(probe, seg.name)
				if sel[1] >= len(matches):
					return SetStatus.NoSuchIndex
				probe = matches[sel[1]]
			elif sel is not None and sel[0] == "val":
				if probe is not None:
					want = sel[1]
					matches = [c for c in self._children_named(probe, seg.name)
						if _single_scalar(self.arena[c].value) and _disp_key(self.arena[c].value) == want]
					if len(matches) > 1:
						return SetStatus.Multiple
					probe = matches[0] if matches else None
			else:
				if probe is not None:
					# A write agrees with the read after it, which would say
					# Multiple, so it never picks one instance for the caller.
					matches = self._children_named(probe, seg.name)
					if len(matches) > 1:
						return SetStatus.Multiple
					probe = matches[0] if matches else None
			trail.append(probe)
		# Nothing is created until every segment the write would create is known
		# to read back: the name through the name escaper, an instance selector
		# as the value it binds, and the first under a field that takes a field
		# under it, which an array does not (E028). These come after the walk,
		# so a reason it finds further on still wins.
		for i, seg in enumerate(segments):
			if trail[i] is not None:
				continue
			if i > 0 and trail[i - 1] is not None and self.arena[trail[i - 1]].value.kind == "array":
				return SetStatus.UnderArray
			if not _name_reads_back(seg.name):
				return SetStatus.BadPath
			sel = seg.selector
			if sel is not None and sel[0] == "val" and not _value_reads_back(_cell_of(sel[1])):
				return SetStatus.BadPath
		return SetStatus.Ok

	def _write_target(self, path):
		"""The node a write at this path lands on when it is already there."""
		try:
			segments, value_text = _scan_lookup(path)
		except _PathError:
			return None
		trail: list = []
		if self._probe_write(segments, value_text, trail) != SetStatus.Ok or not trail:
			return None
		return trail[-1]

	def _place(self, path, setter) -> tuple[int, SetStatus]:
		"""Walk (creating as needed) to the node a write targets. A name with no
		selector hits its one instance (or a new one); a `(value)` selector
		selects the matching instance or creates it; `(k)` must already exist. A
		step that matches more than one instance is refused (Multiple). A status
		other than Ok = path unusable for a write, with the reason
		check_set_path gives. Validation runs first, so a doomed path leaves no
		half-created intermediates behind. A setter creating a field deals with
		the kept lines of its name, as _set_child() says."""
		try:
			segments, value_text = _scan_lookup(path)
		except _PathError:
			return (-1, SetStatus.BadPath)
		trail: list = []
		checked = self._probe_write(segments, value_text, trail)
		if checked != SetStatus.Ok:
			return (-1, checked)
		cur = _ROOT
		for i, seg in enumerate(segments):
			# The probe already resolved every segment that exists; only the
			# tail it fell off has anything to create.
			if trail[i] is not None:
				cur = trail[i]
				continue
			sel = seg.selector
			if sel is None:
				value = _empty()
			elif sel[0] == "val":
				value = _cell_of(sel[1])
			elif sel[0] == "idx":
				# Both are unreachable: _probe_write refuses a wildcard outright
				# and an unresolvable index, so neither reaches an empty trail
				# slot. Belt only.
				return (-1, SetStatus.NoSuchIndex)
			else:
				return (-1, SetStatus.Wildcard)
			if setter:
				cur = self._set_child(cur, seg.name, seg.name_src, value, path)
			else:
				cur = self._new_child(cur, seg.name, seg.name_src, value)
		return (cur, SetStatus.Ok)

	def _set_child(self, parent, name, name_src, value, path):
		"""A setter creating a field writes the kept lines of its name in the
		block as comments, and with no other field of that name the new one
		goes right under the first of them (design.md, Kept lines under
		edits)."""
		alone = not self._children_named(parent, name)
		owed = self._kept_owed
		at = self._comment_out_kept(parent, name, path, alone)
		if at is not None:
			node = self._new_child_under(parent, name, name_src, value, at)
		else:
			node = self._new_child(parent, name, name_src, value)
		self._refile_noted(parent, owed)
		return node

	def _refile_noted(self, parent, owed):
		"""A kept line a setter wrote as a comment is filed as the comment a
		reload reads it as, so a run a blank sets off from the field below is
		the line above's, not the field's (2026111623445822)."""
		if self._kept_owed != owed:
			_settle_pairs(self.arena, parent, 0)

	def _set_value(self, path: str, value) -> SetStatus:
		return self._set_value_as(path, value, True)

	def _refuse(self, path: str, why: SetStatus) -> SetStatus:
		"""A refused value still answers with the path's reason when the path
		is wrong too, as check_set_path would. Asked only once a write has
		failed, so one that applies walks the path once."""
		bad = self.check_set_path(path)
		return why if bad is SetStatus.Ok else bad

	def _set_value_as(self, path, value, keep_quotes) -> SetStatus:
		"""_set_value(), saying whether an overwrite keeps the old value's
		quote kind. A literal says its own quotes, so it does not."""
		if not _value_reads_back(value):
			if not _value_encodable(value):
				why = SetStatus.NotUtf8
			elif value.kind == "raw" and not _fence_reads_back(value):
				why = SetStatus.BadRawInfo
			elif value.kind == "raw":
				why = SetStatus.BadRawBody
			else:
				why = SetStatus.NoReadBack
			return self._refuse(path, why)
		if self._probe:
			return SetStatus.Ok
		fresh = len(self.arena)
		# A field with lines under it takes one plain value or none (E028).
		# _write_target finds it only on a path that checks Ok.
		if value.kind == "array":
			n = self._write_target(path)
			if n is not None and self.arena[n].children:
				return SetStatus.HasChildren
		# A new instance with a value one already has would fold into that
		# one, so the set is a set of that one, which leaves its lines be.
		idx, why = self._same_instance(path, value), SetStatus.Ok
		if idx < 0:
			idx, why = self._place(path, True)
		if why is not SetStatus.Ok:
			return why
		if keep_quotes:
			_keep_mark(self.arena[idx].value, value)
		# A list written stacked stays stacked, as an overwrite keeps quotes,
		# unless there is nothing left to stack.
		stacked = _stacks(self.arena[idx]) and value.kind == "array" and bool(value.els)
		self.arena[idx].value = value
		self.arena[idx].src = None   # written value has no source spelling
		# No longer the list the lines among its elements sat in.
		if _unstack(self.arena[idx]):
			self._refile(idx)
		self.arena[idx].star_list = stacked
		# _place() has already done it for a field it created. After the
		# unstack, so a line of its name from among the items, now above it,
		# is a comment too.
		if idx < fresh and self._kept_owed > 0:
			owed = self._kept_owed
			self._comment_out_kept(self.arena[idx].parent, self.arena[idx].name, path, False)
			self._refile_noted(self.arena[idx].parent, owed)
		# An empty binding or a raw block can put a fence after an empty sibling of its name, and a stacked list can take a later sibling's kept array line on a reload.
		fence_side = value.kind == "raw" or value.is_empty() or _stacks(self.arena[idx])
		parent, name = self.arena[idx].parent, self.arena[idx].name
		self._collapse_dup(idx)
		if fence_side:
			self._settle_fence_name(parent, name)
		_settle_first_blank(self.arena, self.orphans)
		self._resettle_kept()
		return SetStatus.Ok

	def _same_instance(self, path, value) -> int:
		"""The instance a write of `value` at `path` would fold into: one with
		that value, beside the one a `(value)` selector at the end of the path
		would make. -1 when the selector finds one, or the path is not Ok."""
		try:
			segments, value_text = _scan_lookup(path)
		except _PathError:
			return -1
		if not segments or segments[-1].selector is None or segments[-1].selector[0] != "val":
			return -1
		trail: list = []
		if self._probe_write(segments, value_text, trail) != SetStatus.Ok or trail[-1] is not None:
			return -1
		parent = _ROOT if len(trail) == 1 else trail[-2]
		if parent is None:
			return -1
		name = segments[-1].name
		key = _merge_key(name, value)
		for c in self._children_named(parent, name):
			if _merge_key(self.arena[c].name, self.arena[c].value) == key:
				return c
		return -1

	def _comment_out_kept(self, parent, name, path, anchor):
		"""A setter writing a field writes every kept line of its name in the
		block as a comment with a note, the one heading the field included, so
		a hand fix of one later never gives Multiple (design.md, Kept lines
		under edits). Each is no longer owed. With `anchor`, the first one is
		where a new field goes, and is returned, and the kept lines under it go
		under that field. Any other with a kept line under it stays, since as a
		comment it would leave that line under the field above."""
		if self._kept_owed == 0:
			return None
		first = None
		for site, owner, k, code, msg in self._kept_named(parent, name):
			leads = self._leads_mut(site, owner)
			under = leads[k + 1:k + 1 + _run_under(leads, k)]
			# A misplaced line under it is filed by its own text, so it cannot
			# move with it either.
			if any(lead.text.startswith((" ", "\t")) for lead in under):
				continue
			if anchor and first is None:
				first = (site, owner, k)
			elif any(not lead.text.startswith("#") for lead in under):
				continue
			_note_lead(leads[k], path, code, msg)
			self._kept_owed = max(self._kept_owed - 1, 0)
		return first

	def _kept_named(self, parent, name):
		"""The kept lines naming just `name` in the block under `parent`, in
		the order they are written, each with the fault the load gave it."""
		out = []

		def scan(site, owner, leads):
			for k, lead in enumerate(leads):
				fault = _kept_naming(lead, name)
				if fault is not None:
					out.append((site, owner, k, fault[0], fault[1]))

		for c in self.arena[parent].children:
			scan("leading", c, self.arena[c].leading())
			scan("after", c, self.arena[c].after())
		scan("inside", parent, self.arena[parent].inside())
		if parent == _ROOT:
			scan("orphans", _ROOT, self.orphans)
		return out

	def _leads_mut(self, site, owner):
		if site == "orphans":
			return self.orphans
		t = self.arena[owner]._triv()
		return {"leading": t.leading, "inside": t.inside, "head": t.head}.get(site, t.after)

	def _new_child_under(self, parent, name, name_src, value, at):
		"""A new field right under the kept line at `at`, which a setter just
		wrote as a comment. The lines written under that line go under the
		field, where a reload files them."""
		if _stacks(self.arena[parent]) and _unstack(self.arena[parent]):
			self._refile(parent)
		site, owner, k = at
		leads = self._leads_mut(site, owner)
		end = k + 1 + _run_under(leads, k)
		head, line, under, rest = leads[:k], [leads[k]], leads[k + 1:end], leads[end:]
		for lead in under:
			lead.depth = max(lead.depth - 1, 0)
		_restep(under)
		# Above the field, what was written before the line. After a sibling,
		# that stays with the sibling and the settle below moves it.
		if site == "after":
			leads[:] = head
			leading, after = line, rest
		else:
			leading, after = head + line, []
			if site == "leading":
				_restep(rest)
			leads[:] = rest
		kids = self.arena[parent].children
		pos = len(kids)
		if site in ("leading", "after") and owner in kids:
			pos = kids.index(owner)
			if site == "after":
				pos += 1
		idx = len(self.arena)
		node = _Node(name, value, parent, 0, name_src)
		t = node._triv()
		t.leading, t.after, t.inside = leading, after, under
		self.arena.append(node)
		kids.insert(pos, idx)
		# No other field of this name, so the index order holds.
		if self._index is not None:
			self._index.append(_name_key(parent, name), idx)
		self._settle(parent, pos)
		return idx

	def _collapse_dup(self, node):
		# A written value may now collide with a same-named sibling under the
		# in-file merge rule; fold the pair the way a reparse would (earlier
		# sibling survives, later one folds children and trivia in) so Writer
		# output stays a formatter fixpoint.
		parent = self.arena[node].parent
		me = self.arena[node]
		key = _merge_key(me.name, me.value)
		other = None
		for c in self._children_named(parent, me.name):
			o = self.arena[c]
			if c != node and _merge_key(o.name, o.value) == key:
				other = c
				break
		if other is None:
			return
		siblings = self.arena[parent].children
		if siblings.index(other) < siblings.index(node):
			survivor, loser = other, node
		else:
			survivor, loser = node, other
		at = siblings.index(loser)
		# The data does not change, so the kept lines beside the loser stay
		# where they were, as a remove leaves them. Only the comments written
		# against it go with it.
		below = _blank_under(self.arena, siblings, siblings.index(survivor), False)
		cut = len(self.arena[survivor].children)
		left, blank = _beside_kept(self.arena[loser], False)
		tail = _own_tail(self.arena[loser])
		moved = list(self.arena[loser].children)
		_fold_node_into(self.arena, survivor, loser)
		_sort_item_lines(self.arena[survivor])
		_own_blank(self.arena[survivor])
		keep = [c for c in self.arena[parent].children if c != loser]
		self.arena[parent].children = keep
		if tail:
			_set_off_tails(self.arena, parent, {survivor})
		self._adopt(self._heir_at(parent, at), left, blank)
		self._settle(parent, 1)
		ix = self._index
		if ix is not None:
			ix.unlink(_name_key(parent, self.arena[loser].name), loser)
			for k in moved:
				name = self.arena[k].name
				ix.unlink(_name_key(loser, name), k)
				ix.append(_name_key(survivor, name), k)
		self._fold_dups_below(survivor, cut, below)

	def _settle_fence_name(self, parent, name):
		"""The write-side twin of _settle_fence_trailing: only the written name's
		instances can change, and walking them off the index keeps a write off
		the rest of the block."""
		joined = self._join_fence_name(parent, name)
		if joined >= 0:
			self.arena[parent].children.remove(joined)

	def _join_fence_name(self, parent: int, name: str) -> int:
		"""_settle_fence_name(), but for a list that joined an empty binding:
		the caller takes that one out of the parent's list. There's one at most,
		since the binding isn't empty after it, and -1 is none."""
		joined = -1
		empty = -1
		lists: list[int] = []
		for c in self._children_named(parent, name):
			_unstack_joined(self.arena, lists, c)
			if _stacks(self.arena[c]):
				lists.append(c)
			nd = self.arena[c]
			t = nd.trivia
			if empty >= 0 and nd.value.kind == "raw" and t is not None and t.trailing:
				_trailing_to_leading(nd)
			elif empty >= 0 and _stacks(nd):
				if not _fold_list_into_empty(self.arena, empty, c):
					continue
				joined = c
				ix = self._index
				if ix is not None:
					ix.unlink(_name_key(parent, name), c)
					# The binding had no fields, so all of them came over.
					for k in self.arena[empty].children:
						kn = self.arena[k].name
						ix.unlink(_name_key(c, kn), k)
						ix.append(_name_key(empty, kn), k)
			elif nd.value.is_empty() and empty < 0:
				empty = c
		return joined

	def _settle(self, n, start):
		"""_settle_block, dropping the name index when a list joined an empty
		binding, since that moves fields to another parent."""
		if _settle_block(self.arena, n, start):
			self._index = None

	def _fold_dups_below(self, start, cut, below):
		"""Folding moves the loser's children up a level, where they can collide
		with the survivor's own. The parser's fold is depth-first for the same
		reason; only a node that just received children can hold a new pair.
		The children from `cut` on are the loser's, and `below` is whether a blank was under the survivor's own, which the load knows from the lines (2026122423582462)."""
		stack = [(start, cut, below)]
		while stack:
			parent, cut, below = stack.pop()
			kids = self.arena[parent].children
			# The settle above can have joined a list away.
			mine = kids[:cut]
			ends = {k for j, k in enumerate(mine) if _blank_under(self.arena, mine, j, below)}
			# Off the parent while it is rebuilt, as in Rust, so _adopt()
			# finds no place to file at; the settle below files the whole list.
			self.arena[parent].children = []
			first: dict = {}
			keep = []
			# What a folded node leaves, as in _collapse_dup(), for the next
			# node that stays.
			left: list[_Lead] = []
			blank = False
			tails: set[int] = set()
			if mine and _set_off_tail(self.arena, mine, len(mine) - 1, below):
				tails.add(mine[-1])
			for at, c in enumerate(kids):
				key = _merge_key(self.arena[c].name, self.arena[c].value)
				survivor = first.get(key)
				if survivor is not None:
					lines, blank = _beside_kept(self.arena[c], blank)
					left.extend(lines)
					if _own_tail(self.arena[c]):
						tails.add(survivor)
					moved = list(self.arena[c].children)
					had = len(self.arena[survivor].children)
					_fold_node_into(self.arena, survivor, c)
					_sort_item_lines(self.arena[survivor])
					_own_blank(self.arena[survivor])
					ix = self._index
					if ix is not None:
						ix.unlink(_name_key(parent, self.arena[c].name), c)
						for k in moved:
							name = self.arena[k].name
							ix.unlink(_name_key(c, name), k)
							ix.append(_name_key(survivor, name), k)
					stack.append((survivor, had, survivor in ends))
				else:
					first[key] = c
					if at == cut:
						_open_again(self.arena[c].leading())
					self._adopt((_HEIR_NEXT, c, _DEAD), left, blank)
					left, blank = [], False
					keep.append(c)
			self.arena[parent].children = keep
			_set_off_tails(self.arena, parent, tails)
			self._adopt((_HEIR_LAST, parent), left, blank)
			self._settle(parent, 1)

	def _targets_at(self, path):
		# The real nodes a path reaches, every node behind a wildcard slot
		# included, for the calls that act on the whole match: ("ok", list) or
		# ("err", Status). NotFound when there are none, so a wildcard whose
		# slots all miss is NotFound here, unlike read_count().
		r = self._resolve(path, True)
		tag = r[0]
		if tag == "err":
			return ("err", r[1])
		if tag == "one":
			found = [r[1]]
		elif tag == "many":
			found = list(r[1])
		elif tag == "slots":
			found = [n for n in r[1] if isinstance(n, int)]
		else:
			found = []
		if not found:
			return ("err", Status.NotFound)
		return ("ok", found)

	def _line_of_one(self, targets: list[int]) -> int:
		# A read's .line for a target list: set when it is one node.
		return self.arena[targets[0]].line if len(targets) == 1 else 0

	def exists(self, path: str) -> bool:
		"""True when the path resolves to at least one real node."""
		return self.read_exists(path).value

	def read_exists(self, path: str) -> Read[bool]:
		"""exists() with a status: Good when it is true, NotFound when the
		path reaches no real node, or BadPath when it cannot be read as a
		path. .line is set when the path reaches one node."""
		tag, t = self._targets_at(path)
		if tag == "err":
			return Read(False, t, None)
		return Read(True, Status.Good, None)._at(self._line_of_one(t), None)

	def remove(self, path: str) -> int:
		"""Delete the node(s) at a path (with their subtrees); returns how many.
		Lines kept as written beside a node stay where they were, and a field
		opened only by the lines under it goes with the last of them.

		A removed node's storage is not reclaimed, so a process that adds and removes in a loop grows by a few hundred bytes a pair. Reloading the canonical text gives it back.
		"""
		return self.try_remove(path).value

	def try_remove(self, path: str) -> Read[int]:
		"""remove() with a status: Good, NotFound when the path reaches no
		real node, or BadPath when it cannot be read as a path, which removes
		nothing. .line is set when the path reached one node."""
		tag, found = self._targets_at(path)
		status = Status.Good
		if tag == "err":
			if found is not Status.NotFound:
				return Read(0, found, None)
			# A miss still settles below, as it always has.
			status, found = found, []
		targets: list[int] = found
		line = self._line_of_one(targets)
		# Mark first, rebuild each touched child list once. Dropping one target
		# at a time rebuilt the same list once per target, which is quadratic
		# when a path matches many siblings.
		pairs: list[tuple[int, int]] = []
		for t in targets:
			p = self.arena[t].parent
			# A node already marked would pass _DEAD into the rebuild below as
			# an index, so skip it rather than trust resolve never to name one
			# twice.
			if p == _DEAD:
				continue
			if self._kept_owed > 0:
				self._kept_owed = max(self._kept_owed - self._taken(t), 0)
			if self._index is not None:
				self._index.unlink(_name_key(p, self.arena[t].name), t)
			self.arena[t].parent = _DEAD
			pairs.append((t, p))
		# Rebuilding a list puts back the parent of every node it drops, so a
		# mark still standing is also the answer to "has this parent been done
		# yet" - no separate pass to dedupe the parents.
		places = _Places()
		for t, p in pairs:
			if self.arena[t].parent != _DEAD:
				continue
			# A list written stacked for the fields under it stays stacked: a
			# remove only takes lines away.
			stacked = _stacks(self.arena[p])
			keep: list[int] = []
			left: list[_Lead] = []
			# Off the parent while it is rebuilt, as in Rust, so _adopt()
			# finds no place to file at; the settle below files the whole list.
			old = self.arena[p].children
			self.arena[p].children = []
			# The blank above what went, for the next line left in its place.
			blank = False
			for c in old:
				if self.arena[c].parent == _DEAD:
					self.arena[c].parent = p
					mine, blank = _beside_kept(self.arena[c], blank)
					left.extend(mine)
				else:
					self._adopt((_HEIR_NEXT, c, _DEAD), left, blank)
					left, blank = [], False
					keep.append(c)
			self.arena[p].children = keep
			self.arena[p].star_list = self.arena[p].star_list or stacked
			# The next merge has a stacked list to put in brackets.
			self._bracketed = self._bracketed and not stacked
			self._adopt_by((_HEIR_LAST, p), left, blank, places)
			# The lines around what went are filed as a reload files them.
			_settle_pairs(self.arena, p, 0)
			_settle_head(self.arena, p)
		# A field opened only by the lines under it goes with the last of
		# them, and its own kept line stays where it was (escblock).
		open_ = [p for _, p in pairs]
		emptied = list(open_)
		# Marked as above, and out of the lists in one pass at the end. One at
		# the end of its list comes off at once, so the last child is a real one.
		gone: list[tuple[int, int]] = []
		holed: list[int] = []
		held: _Held = {}
		while open_:
			p = open_.pop()
			pp = self.arena[p].parent
			if p == _ROOT or pp == _DEAD or self.arena[p].children:
				continue
			self._unhold((p, _SPOT_LEADING), held)
			if not _opened_by_kept(self.arena[p]):
				continue
			at = places.slot(self.arena, p)
			if at < 0:
				continue
			self._unhold((p, _SPOT_INSIDE), held)
			tr = self.arena[p]._triv()
			left = tr.leading
			for lead in tr.head + tr.inside:
				lead.depth += 1
			left.extend(tr.head)
			left.extend(tr.inside)
			left.extend(tr.after)
			tr.leading, tr.head, tr.inside, tr.after = [], [], [], []
			if self._index is not None:
				self._index.unlink(_name_key(pp, self.arena[p].name), p)
			stacked = _stacks(self.arena[pp])
			self.arena[pp].star_list = self.arena[pp].star_list or stacked
			self._bracketed = self._bracketed and not stacked
			self.arena[p].parent = _DEAD
			gone.append((p, pp))
			nxt = places.next_kept(self.arena, pp, at + 1)
			if places.seen:
				places.at[p] = nxt
			kids = self.arena[pp].children
			while kids and self.arena[kids[-1]].parent == _DEAD:
				kids.pop()
			to: tuple[int, ...] = (_HEIR_LAST, pp)
			if nxt < len(kids):
				holed.append(pp)
				above = next((kids[k] for k in range(at - 1, -1, -1) if self.arena[kids[k]].parent != _DEAD), pp)
				to = (_HEIR_NEXT, kids[nxt], above)
			self._hand_on(to, left, held.pop((p, _SPOT_AFTER), []), bool(open_), held, places)
			open_.append(pp)
			emptied.append(pp)
		for spot in list(held):
			self._unhold(spot, held)
		self._drop_dead(holed)
		# An empty binding that lost its last field takes a stacked list of its
		# name after it, and a list that lost its last field goes in brackets
		# there, as a reload reads them (2026100520243961).
		holed = []
		# A second look at one name finds nothing new, unless a list joined.
		done: set[tuple[int, str]] = set()
		for p in sorted(set(emptied)):
			nd = self.arena[p]
			if p == _ROOT or nd.parent == _DEAD or nd.children or nd.value.kind not in ("empty", "array"):
				continue
			key = (nd.parent, nd.name)
			if key in done:
				continue
			c = self._join_fence_name(*key)
			if c < 0:
				done.add(key)
				continue
			self.arena[c].parent = _DEAD
			gone.append((c, key[0]))
			holed.append(key[0])
		self._drop_dead(holed)
		for n, p in gone:
			self.arena[n].parent = p
		_settle_first_blank(self.arena, self.orphans)
		self._resettle_kept()
		return Read(len(targets), status, None)._at(line, None)

	def _drop_dead(self, parents: list[int]) -> None:
		"""Take what try_remove() marked out of the child lists of `parents`."""
		for p in set(parents):
			self.arena[p].children = [c for c in self.arena[p].children if self.arena[c].parent != _DEAD]

	def _hand_on(self, to: tuple[int, ...], lines: list[_Lead], tail: list[list[_Lead]], more: bool, held: _Held, places: _Places) -> None:
		"""_adopt() for try_remove(), where the blocks that go one after
		another hand their lines to one place. `tail` is what was held of the
		last list in `lines`, and `more` says that others may go."""
		node = to[1]
		spot = (node, _SPOT_LEADING)
		if to[0] == _HEIR_NEXT:
			self._unhold((to[2], _SPOT_AFTER), held)
		elif node == _ROOT:
			spot = (node, _SPOT_FOOTER)
		elif self.arena[node].children:
			spot = (self.arena[node].children[-1], _SPOT_AFTER)
		else:
			spot = (node, _SPOT_INSIDE)
		# The tail can stay held only at the end of the list it goes to. The
		# comments that end it go below with a misplaced line.
		stays = bool(tail) and spot[1] in (_SPOT_AFTER, _SPOT_INSIDE)
		if stays and tail[0][-1].text.startswith("#") and any(c.text.startswith((" ", "\t")) for c in lines):
			stays = False
		if stays:
			self._unhold(spot, held)
		else:
			for part in reversed(tail):
				lines.extend(part)
		below = self._adopt_here(to, lines, False)
		if stays:
			held[spot] = tail
		if more:
			self._hold(spot, held)
		if below:
			self._hand_on(self._heir_below(node, places), below, [], more, held, places)

	def _hold(self, spot: tuple[int, int], held: _Held) -> None:
		"""Set aside the end of a lead list that no line put above it can
		change."""
		ls = self._spot_list(*spot)
		at = _still_from(ls, spot[1] in (_SPOT_AFTER, _SPOT_INSIDE))
		if at < len(ls):
			held.setdefault(spot, []).append(ls[at:])
			del ls[at:]

	def _unhold(self, spot: tuple[int, int], held: _Held) -> None:
		"""Put back what _hold() set aside."""
		if spot in held:
			ls = self._spot_list(*spot)
			for part in reversed(held.pop(spot)):
				ls.extend(part)

	def _adopt_folded(self, folded: list[list]) -> None:
		"""A load's fold hands on what the later instance leaves, as a
		setter's fold does (_collapse_dup()): the kept lines read beside it,
		with the comments before them, and the blank above it go to the next
		sibling read after them, or the end of the block, through _adopt().
		The comments written against it stay with the node it joined.
		The load settles every block after this.
		`folded` holds the node each fold or re-mention joined, its line, and
		its blank."""
		folded.sort(key=lambda f: (f[0], f[1]))
		places = _Places()
		# Parent, the child they go above (past the last, the block's end),
		# line, the lines, the blank. All first, since 2 folds can fill one
		# place.
		moves: list[list] = []
		for c, run in itertools.groupby(folded, key=lambda f: f[0]):
			each = list(run)
			# Every line that binds to a node already there is here, so a
			# file that re-opens many blocks has many with nothing to hand
			# on, and those may cost no more than this test.
			span = _folded_from(self.arena[c])
			lines = self.arena[c].trivia.leading[span[0]:span[1]] if span else []
			if not any(f[2] for f in each) and not any(x.is_kept_line() or x.blank_before for x in lines):
				_own_blank(self.arena[c])
				continue
			p = self.arena[c].parent
			at = places.slot(self.arena, c)
			if at < 0:
				continue
			# What the later lines leave, as _beside_kept() splits a node's
			# lines: up to the last kept line among them. The rest are the
			# comments written against a later line, which stay, but for the
			# blank above them.
			if span:
				a, b = span
				lead = self.arena[c].trivia.leading
				end = next((k + 1 for k in range(b - 1, a - 1, -1) if lead[k].is_kept_line()), a)
				line = 0
				for x in lead[a:end]:
					line = max(line, x.line)
					moves.append([p, at + 1, line, [x], False])
				del lead[a:end]
				# The first comment each later line left owes its blank.
				r, first = 0, -1
				for x in lead[a:b - (end - a)]:
					while r < len(each) and each[r][1] < x.line:
						r += 1
					if x.line == 0 or r == first:
						continue
					first = r
					if x.blank_before:
						x.blank_before = False
						moves.append([p, at + 1, x.line, [], True])
				_restep(lead)
			_own_blank(self.arena[c])
			for _, line, blank in each:
				if blank:
					moves.append([p, at + 1, line, [], True])
		if not moves:
			return
		_place_folded(self.arena, moves)
		# Stable, so the lines of one fold keep their order.
		moves.sort(key=lambda m: m[:3])
		for (p, j), run in itertools.groupby(moves, key=lambda m: m[:2]):
			group: list[_Lead] = []
			blank = False
			for m in run:
				group.extend(m[3])
				blank = blank or m[4]
			self._adopt_by(self._heir_at(p, j), group, blank, places)

	def _adopt(self, to: tuple[int, ...], lines: list[_Lead], blank: bool) -> None:
		"""Lines an edit took off a node that went, and the blank above it
		when blank is set, go to `to` (design.md, Lines an edit takes from
		their node). What takes its place keeps its comments against its
		line, and the lines go after them. A next sibling gets them above its
		comments, since a kept line beside what went stays above them. Past
		the last child they go after it, or inside the block, or to the footer
		at the top, and the blank goes to the first of the parent's trailing
		lines. With none of those it goes, since nothing under it is left to
		set off. A misplaced line has no level at the end of a block, so it
		goes to the next binding line, as a reload files it, with the
		comments after it that come before another misplaced line or the
		end."""
		self._adopt_by(to, lines, blank, _Places())

	def _adopt_by(self, to: tuple[int, ...], lines: list[_Lead], blank: bool, places: _Places) -> None:
		"""_adopt() in a loop, which looks its nodes up in `places`."""
		below = self._adopt_here(to, lines, blank)
		if below:
			self._adopt_here(self._heir_below(to[1], places), below, False)

	def _heir_below(self, p: int, places: _Places) -> tuple[int, ...]:
		"""Right after block p: the next binding line, or the footer."""
		at = p
		while at != _ROOT:
			up = self.arena[at].parent
			k = places.slot(self.arena, at)
			if k >= 0:
				k = places.next_kept(self.arena, up, k + 1)
				if k < len(self.arena[up].children):
					return (_HEIR_NEXT, self.arena[up].children[k], at)
			at = up
		return (_HEIR_LAST, _ROOT)

	def _adopt_here(self, to: tuple[int, ...], lines: list[_Lead], blank: bool) -> list[_Lead]:
		"""_adopt(), but for the lines that go below the block `to` ends, which
		it returns."""
		below: list[_Lead] = []
		kind, node = to[0], to[1]
		if blank and kind in (_HEIR_TAKES, _HEIR_NEXT):
			# Above the node's comments, else above its line.
			nd = self.arena[node]
			if nd.trivia is not None and nd.trivia.leading:
				nd.trivia.leading[0].blank_before = True
			else:
				nd.blank_before = True
		if kind == _HEIR_TAKES:
			_adopt_heir(self.arena[node], lines)
			return below
		if kind == _HEIR_NEXT:
			if not lines:
				return below
			t = self.arena[node]._triv()
			t.leading = lines + t.leading
			_restep(t.leading)
			if to[2] != _DEAD:
				_refile_pair(self.arena, to[2], node)
			return below
		if node == _ROOT:
			if blank and self.orphans:
				self.orphans[0].blank_before = True
			if not lines:
				return below
			self.orphans[:0] = lines
			_restep(self.orphans)
			return below
		nd = self.arena[node]
		if blank and nd.trivia is not None and nd.trivia.after:
			nd.trivia.after[0].blank_before = True
		at = next((k for k, c in enumerate(lines) if c.text.startswith((" ", "\t"))), None)
		if at is not None:
			# A comment goes with the line after it, as a reload files it: it
			# stays above a kept field line, and goes down before a misplaced
			# line or past the last line (2026111109022600).
			rest = lines[at:]
			lines = lines[:at]
			nxt = 0
			for k, c in enumerate(rest):
				nxt = max(nxt, k)
				while nxt < len(rest) and rest[nxt].text.startswith("#"):
					nxt += 1
				if nxt < len(rest) and _is_field(rest[nxt].text):
					lines.append(c)
				else:
					below.append(c)
		if lines:
			# Stacked with no kept line among the elements is gone on a reload,
			# so it may not decide how these lines are written.
			nd.star_list = _stacks(nd)
			if nd.children:
				t = self.arena[nd.children[-1]]._triv()
				t.after.extend(lines)
				_restep(t.after)
			else:
				t = nd._triv()
				t.inside.extend(lines)
				_restep(t.inside)
		return below

	def _spot_list(self, node: int, spot: int) -> list[_Lead]:
		"""The lead list `spot` names on `node`."""
		if spot == _SPOT_FOOTER:
			return self.orphans
		t = self.arena[node]._triv()
		if spot == _SPOT_AFTER:
			return t.after
		if spot == _SPOT_HEAD:
			return t.head
		if spot == _SPOT_INSIDE:
			return t.inside
		return t.leading

	def _take_banners(self, node: int, spot: int, mark: str, blocks: bool) -> int:
		"""Take the info block out of the lead list `spot` names on `node`,
		where _banner_spans() finds it. A line in a block that the block does
		not write is the author's, as a Schema line or an "##    Owner" line
		is, and stays where the block was. The blank that set a block off goes
		on the first line left, else on the line that followed, else on the
		line the list is above. Returns how many came off."""
		ls = self._spot_list(node, spot)
		spans = _banner_spans(ls, mark, blocks)
		if not spans:
			return 0
		ends = dict(spans)
		left, end, owed = [], 0, False
		for i, c in enumerate(ls):
			if i in ends:
				end = ends[i]
				owed = owed or c.blank_before
			if i < end and _banner_own(c.text, mark):
				continue
			c.blank_before = c.blank_before or owed
			owed = False
			left.append(c)
		ls[:] = left
		# What followed a block steps up to fit the run.
		_restep(ls)
		if owed and spot == _SPOT_LEADING:
			self.arena[node].blank_before = True
		return len(spans)

	def _heir_at(self, parent: int, at: int) -> tuple[int, ...]:
		"""The heir of what left slot at in parent's list: the sibling now
		there, else the parent."""
		kids = self.arena[parent].children
		if at < len(kids):
			return (_HEIR_NEXT, kids[at], kids[at - 1] if at else parent)
		return (_HEIR_LAST, parent)

	def _refile(self, node: int) -> None:
		"""The lines above a node filed as a reload files them: a run a blank
		sets off from it is the one above's. A no-op for a node not in its
		parent's list."""
		self._refile_by(node, _Places())

	def _refile_by(self, node: int, places: _Places) -> None:
		"""_refile() in a loop, which looks its nodes up in `places`."""
		k = places.slot(self.arena, node)
		if k >= 0:
			p = self.arena[node].parent
			_refile_pair(self.arena, self.arena[p].children[k - 1] if k else p, node)

	def set_comment(self, path: str, text: str) -> SetStatus:
		"""Attach a leading comment line to the node at a path (creating an empty
		node if absent). A missing '#' is added, and trailing whitespace comes
		off the way the load takes it, so text that is blank leaves a bare '#'.
		Text holding a line break is refused (BadComment): a comment is one
		line, and keeping only the first would drop the rest with nothing to
		say so. Text with no UTF-8 spelling is NotUtf8."""
		_want("set_comment", text, "str")
		c = _comment_line(text)
		if c is None:
			return self._refuse(path, SetStatus.BadComment if _encodable(text) else SetStatus.NotUtf8)
		idx, why = self._place(path, False)
		if why is not SetStatus.Ok:
			return why
		self._push_comment(idx, c)
		return SetStatus.Ok

	def _push_comment(self, idx, text):
		"""A comment line right above a node, after any already there."""
		# The node's own blank moves above the new comment; otherwise the
		# blank would separate the comment from what it annotates. The lines
		# already above the node are written above its blank, so they stay
		# there, a kept line's comments included (2026111022100191).
		nd = self.arena[idx]
		lead = _Lead(text, nd.blank_before)
		nd.blank_before = False
		t = nd._triv()
		t.leading.append(lead)
		_settle_first_blank(self.arena, self.orphans)
		self._resettle_kept()

	def comments(self, path: str) -> list[str]:
		"""The comment lines above the node(s) at a path, the ones
		clear_comments takes, in file order, each from its "#" on. A program
		can tell its own comment from one a user wrote there, and set_comment
		puts a line it gave back as it was. Empty when the path reaches
		nothing."""
		return self.read_comments(path).value

	def read_comments(self, path: str) -> Read[list[str]]:
		"""comments() with a status: Good, NotFound when the path reaches no
		real node, or BadPath when it cannot be read as a path. A node with no
		comment above it is Good with an empty list. .line is set when the
		path reaches one node."""
		tag, targets = self._targets_at(path)
		if tag == "err":
			return Read([], targets, None)
		found = [c.text for t in targets for c in _own_comments(self.arena[t])]
		return Read(found, Status.Good, None)._at(self._line_of_one(targets), None)

	def clear_comments(self, path: str) -> int:
		"""Take off the comment lines above the node(s) at a path, the lines
		set_comment adds to, so a program can replace a comment rather than
		stack another one on it. Which lines those are is where the load put
		them: everything between the node and the binding line before it, so a
		heading written for a group of fields goes too, back to a line kept as
		written for being malformed. That line stays, and so do the comments
		above it, which are its own. A comment on the node's own line stays
		too. Returns how many lines came off, 0 when the path reaches
		nothing."""
		return self.try_clear_comments(path).value

	def try_clear_comments(self, path: str) -> Read[int]:
		"""clear_comments() with a status: Good, NotFound when the path
		reaches no real node, or BadPath when it cannot be read as a path. A
		node with no comment above it is Good with 0. .line is set when the
		path reaches one node."""
		tag, targets = self._targets_at(path)
		if tag == "err":
			return Read(0, targets, None)
		line = self._line_of_one(targets)
		cleared = 0
		for t in targets:
			nd = self.arena[t]
			start, end = _own_span(nd)
			if start == end:
				continue
			cleared += end - start
			tr = nd.trivia
			# The blank above the run is the one that separates it from what
			# comes before, so it stays with whatever is now in its place.
			blank = tr.leading[start].blank_before
			del tr.leading[start:end]
			# The kept line heading the node may have sat under a comment
			# that went.
			_restep(tr.leading)
			if start < len(tr.leading):
				tr.leading[start].blank_before = tr.leading[start].blank_before or blank
			else:
				nd.blank_before = nd.blank_before or blank
		if cleared:
			_settle_first_blank(self.arena, self.orphans)
			self._resettle_kept()
		return Read(cleared, Status.Good, None)._at(line, None)

	def set_banner(self, on: bool) -> int:
		"""Put the info block (GEN_BANNER) at the end of the document, or with
		on False just take it off. An old block comes off first, found by its
		"This config file format is SHCL." line, never by its links or Legal
		line, which a later release may word differently. It runs from the
		lone "##" above that line to the next one, so a "##" comment of the
		file's own stays, even written right against it. A version line
		migrate stamped, or a stamp outside a block, comes off too, with the note under it. Both are looked
		for in the footer and above every field but the first one and its
		first child down, since a field added below one by hand takes it as
		its comment, and among the lines indented under a field that no
		field below takes. A line in an old block that the block does not write is
		the author's, such as a Schema line, and stays where the block was.
		With on, a block that already ends the file as this release writes it
		stays as it is, the author's lines in it too. A block at the top of
		the file is left alone. A dotted first line hangs it on its last name,
		which a saved file writes as the first field's first child, so a block
		there is left alone too, however it got there. A lone Format line or stamp there
		comes off with on, since the new block names the format. A kept block's Format line or stamp is set to
		this format too, since it reads first. A save adds the block only when
		SaveOptions.banner asks; this is for a program that wants it in a file
		it writes. Returns how many old blocks came off."""
		_want("set_banner", on, "bool")
		return self._swap_banner(on, False)

	def _restamp_leads(self) -> None:
		"""The Format line or stamp the save rewrites to name this format, set
		to name it in the document too, so banner on judges the line the save
		writes, as it does on a reload of that save. A beta1 block at the end
		that the save makes current is current here too. The emit says which
		lead the line came from."""
		e = _Emit(False)
		e.sites = []
		self._emit_all(e)
		text = "".join(e.out)
		found = _format_line_read(text)
		if found.status is not Status.Good or _names_newer(found) or _names_this(found):
			return
		start = sum(len(t) + 1 for t in text.split("\n")[:found.line - 1])
		pos = k = 0
		for at, n, site, i in e.sites:
			pos += sum(map(len, e.out[k:at]))
			k = at
			if pos < start:
				continue
			lead = self._leads_mut(site, n)[i]
			line = _restamped_lead(lead.text)
			if pos == start and line is not None:
				lead.text, lead.line = line, 0
			return

	def _swap_banner(self, on, v2):
		"""set_banner(), and with v2 the block 2.x's `init` wrote, in `#`
		comments, comes off too. Only upgrade() asks for that: under these
		rules the old block is a comment of the file's own."""
		marks = ("##", "#") if v2 else ("##",)
		removed = 0
		if on:
			self._restamp_leads()
		# The first line's comments are the top of the file, on the first node
		# down, as a dotted line puts them on its last name.
		top = [_ROOT]
		n = _ROOT
		while self.arena[n].children:
			n = self.arena[n].children[0]
			top.append(n)
		stack = list(self.arena[_ROOT].children)
		while stack:
			n = stack.pop()
			nd = self.arena[n]
			stack.extend(nd.children)
			at_top = n in top
			for mark in marks:
				if nd.trivia is None:
					continue
				# A block set off from the lines around it is filed as the
				# trailing lines of the field above, or as the lines that open a
				# block. A blank it leaves is the next line's, which has one.
				removed += self._take_banners(n, _SPOT_AFTER, mark, True)
				removed += self._take_banners(n, _SPOT_HEAD, mark, True)
				# So is one under a field that no field below could take.
				removed += self._take_banners(n, _SPOT_INSIDE, mark, True)
				if at_top and not on:
					continue
				removed += self._take_banners(n, _SPOT_LEADING, mark, not at_top)
		# The top of the file set off from the first field is the root's.
		if on and self.arena[_ROOT].trivia is not None:
			for mark in marks:
				removed += self._take_banners(_ROOT, _SPOT_HEAD, mark, False)
		# A block that already ends the file as this release writes it stays
		# as it is, and so do the author's lines in it.
		current = _current_footer(self.orphans) if on else -1
		block = self.orphans[current:] if current >= 0 else []
		if current >= 0:
			self.orphans = self.orphans[:current]
		for mark in marks:
			removed += self._take_banners(_ROOT, _SPOT_FOOTER, mark, True)
		self.orphans = self.orphans + block
		if on:
			# A block kept at the top reads before the new one, so it names this
			# format too (2026102309053667).
			for n in top:
				tr = self.arena[n].trivia
				if tr is None:
					continue
				for c in tr.head if n == _ROOT else tr.leading:
					if c.text.startswith(FORMAT_LINE_HEAD):
						line = FORMAT_LINE
					elif c.text.startswith(STAMP_HEAD):
						line = STAMP_LINE
					else:
						continue
					if c.text != line:
						c.text, c.line = line, 0
		if on and current < 0:
			open_ = bool(self.orphans) or bool(self.arena[_ROOT].children)
			for n, line in enumerate(GEN_BANNER.rstrip("\n").split("\n")):
				self.orphans.append(_Lead(line, n == 0 and open_))
		_settle_first_blank(self.arena, self.orphans)
		self._resettle_kept()
		return removed

	def set_int(self, path: str, v: int) -> SetStatus:
		"""Bind an integer at path, creating the path as needed. A step of the path
		that matches more than one field fails the path check (Multiple), since
		the read after the write would; `port(0)` or `site(1).root` picks one.
		Every setter returns SetStatus.Ok when the write applied. Any other
		value means nothing was written, and names why: the path's reason when
		the path is wrong, as check_set_path gives it, else the value's. An int
		outside the 64-bit range the other bindings hold is OutOfRange, and text
		with no UTF-8 spelling (a lone surrogate) is NotUtf8. Only Ok is true,
		so `if not doc.set_int(...)` reads as refused. Worth checking rather
		than assuming: an ignored refusal means the save that follows writes a
		document missing the edit, and reports success doing it. A value of the
		wrong type is a TypeError (same for every typed setter): int here, and
		a bool is not one."""
		_want("set_int", v, "int")
		if not _fits_i64(v):
			return self._refuse(path, SetStatus.OutOfRange)
		return self._set_value(path, _cell_of(_num_text(v)))

	def set_float(self, path: str, v: float) -> SetStatus:
		"""Bind a float; an int is accepted and written as the float it converts
		to, a bool is a TypeError. An infinity or a NaN (one past the float
		range included) has no spelling the reader accepts, so it fails the
		write (NotFinite) rather than binding a value that cannot read back."""
		_want("set_float", v, "float")
		x = _as_float(v)
		if not math.isfinite(x):
			return self._refuse(path, SetStatus.NotFinite)
		return self._set_value(path, _cell_of(format_float(x)))

	def set_bool(self, path: str, v: bool) -> SetStatus:
		"""Bind a bool; anything else, 0/1 included, is a TypeError."""
		_want("set_bool", v, "bool")
		return self._set_value(path, _cell_of("true" if v else "false"))

	def set_string(self, path: str, v: str) -> SetStatus:
		"""Bind a string; a non-str is a TypeError."""
		_want("set_string", v, "str")
		return self._set_value(path, _cell_of(v))

	def set_datetime(self, path: str, v: ShclDateTime) -> SetStatus:
		"""Bind a ShclDateTime; anything else is a TypeError. Its fields have
		no invariant, so a value the reader would refuse (month 13, a fraction
		with no seconds, an empty one) fails the write (BadDateTime) rather
		than binding text that cannot read back."""
		_want("set_datetime", v, "datetime")
		if not _datetime_reads_back(v):
			return self._refuse(path, SetStatus.BadDateTime)
		return self._set_value(path, _cell_of(str(v)))

	def set_raw(self, path: str, content: str, info: str) -> SetStatus:
		"""Bind a raw block at a path, picking a fence longer than any content
		line. The info-string is stored as a fence line would read it back
		(trimmed the way the load trims one); one that would not read back whole
		- it holds a line break, or a `#`, which reads as a comment - fails the
		write (BadRawInfo), as does a body line ending in CR (BadRawBody), since
		the load takes the trailing CR run off every line."""
		_want("set_raw", content, "str")
		_want("set_raw", info, "str")
		info = _trim_wsp(info)
		fc, fl = _choose_fence(content)
		return self._set_value(path, _raw(content, info, fc, fl))

	def set_empty(self, path: str) -> SetStatus:
		return self._set_value(path, _empty())

	def set_int_array(self, path: str, v: list[int]) -> SetStatus:
		"""Bind an inline int array; every element is checked as set_int does.
		An array on a field with lines under it fails the write (HasChildren),
		from every array setter."""
		v = _want_all("set_int_array", v, "int")
		if not all(_fits_i64(x) for x in v):
			return self._refuse(path, SetStatus.OutOfRange)
		return self._set_value(path, _array_cell([_num_text(x) for x in v]))

	def set_float_array(self, path: str, v: list[float]) -> SetStatus:
		"""Bind an inline float array; every element is converted as set_float does."""
		v = _want_all("set_float_array", v, "float")
		xs = [_as_float(x) for x in v]
		if not all(math.isfinite(x) for x in xs):
			return self._refuse(path, SetStatus.NotFinite)
		return self._set_value(path, _array_cell([format_float(x) for x in xs]))

	def set_bool_array(self, path: str, v: list[bool]) -> SetStatus:
		v = _want_all("set_bool_array", v, "bool")
		return self._set_value(path, _array_cell(["true" if x else "false" for x in v]))

	def set_string_array(self, path: str, v: list[str]) -> SetStatus:
		v = _want_all("set_string_array", v, "str")
		return self._set_value(path, _array_cell(list(v)))

	def set_datetime_array(self, path: str, v: list[ShclDateTime]) -> SetStatus:
		v = _want_all("set_datetime_array", v, "datetime")
		if not all(_datetime_reads_back(x) for x in v):
			return self._refuse(path, SetStatus.BadDateTime)
		return self._set_value(path, _array_cell([str(x) for x in v]))

	def set_stacked(self, path: str, on: bool) -> SetStatus:
		"""How the list at a path is written: with on, one "- " item per line,
		and without it in brackets. It lasts through later array setters on
		that field until one writes an empty list, and a merge puts every list
		in brackets. A path with no list, an empty one, or a list with fields
		under it is Ok and changes nothing, and so is on for a list after an
		empty binding of its name, since a stacked header there would join that
		binding on a reload. A non-bool on is a TypeError."""
		_want("set_stacked", on, "bool")
		why = self.check_set_path(path)
		if why != SetStatus.Ok:
			return why
		idx = self._write_target(path)
		if idx is None:
			return SetStatus.Ok
		nd = self.arena[idx]
		if nd.value.kind != "array" or not nd.value.els or nd.children or _stacks(nd) == on:
			return SetStatus.Ok
		if on:
			nd.star_list = True
			nd.src = None
			# The next merge has a stacked list to put in brackets.
			self._bracketed = False
			self._settle_fence_name(nd.parent, nd.name)
		elif _unstack(nd):
			self._refile(idx)
		_settle_first_blank(self.arena, self.orphans)
		self._resettle_kept()
		return SetStatus.Ok

	# Default forms - the "emit defaults" half of the Writer. Each one makes
	# sure the field has a usable value of its type: it writes where the path
	# is missing, where the field is empty, and where its value does not read
	# as that type by the typed read at the document's strictness. A value it
	# replaces stays above the field as a comment with a note (design.md,
	# Default forms). The type gate runs whether or not the path exists, so a
	# wrong-typed call fails the same way on every document. Where the value
	# reads, nothing is written, and the call still reports what a write there
	# would: the path's verdict, so a wildcard is refused whether or not its
	# slots happen to resolve, and the value's, which the same setter gives on
	# the probe document.
	def _set_default(self, path: str, what: str, reads: Callable[[Document, str], Status], set_: Callable[[Document, str], SetStatus]) -> SetStatus:
		if not self.exists(path):
			return set_(self, path)
		checked = self.check_set_path(path)
		if checked is not SetStatus.Ok:
			return checked
		if self._probe_doc is None:
			self._probe_doc = Document.new()
			self._probe_doc._probe = True
		judged = set_(self._probe_doc, "v")
		if judged is not SetStatus.Ok:
			return judged
		st = reads(self, path)
		if st is Status.Good:
			return SetStatus.Ok
		if st is Status.BadType:
			return self._replace_default(path, what, set_)
		return set_(self, path)

	def _replace_default(self, path: str, what: str, set_: Callable[[Document, str], SetStatus]) -> SetStatus:
		"""A default written over a value that does not read as its type. The
		old line goes above the field as a comment, so nothing typed by hand is
		lost. A raw block stays, since its body has no one-line comment."""
		idx = self._write_target(path)
		if idx is None:
			return set_(self, path)
		nd = self.arena[idx]
		if nd.value.kind == "raw":
			return SetStatus.RawBlock
		# Written the way the canonical text writes the line, so the note is
		# the same on a document and on a reload of its text.
		val = _emit_value_text(nd.value) or ""
		was = f"# {_emit_name(nd.name)}: {val}  ## replaced by shcl when setting a default for {_note_text(path)}, {_note_stamp()}: not {what}"
		parent, name = nd.parent, nd.name
		st = set_(self, path)
		if st is not SetStatus.Ok:
			return st
		# A value equal to another instance's folds the two, and the earlier
		# one stays. Asked of the name's instances, not every sibling, or N
		# defaults under one parent cost N squared.
		at = idx
		named = self._children_named(parent, name)
		if idx not in named:
			key = _merge_key(name, self.arena[idx].value)
			for c in named:
				if _merge_key(self.arena[c].name, self.arena[c].value) == key:
					at = c
					break
		self._push_comment(at, was)
		return SetStatus.Ok

	def set_int_default(self, path: str, v: int) -> SetStatus:
		_want("set_int_default", v, "int")
		return self._set_default(path, "an int", lambda d, p: d.read_int(p).status, lambda d, p: d.set_int(p, v))

	def set_float_default(self, path: str, v: float) -> SetStatus:
		_want("set_float_default", v, "float")
		return self._set_default(path, "a float", lambda d, p: d.read_float(p).status, lambda d, p: d.set_float(p, v))

	def set_bool_default(self, path: str, v: bool) -> SetStatus:
		_want("set_bool_default", v, "bool")
		return self._set_default(path, "a bool", lambda d, p: d.read_bool(p).status, lambda d, p: d.set_bool(p, v))

	def set_literal(self, path: str, text: str) -> SetStatus:
		"""Bind text at path as value syntax rather than as data.

		"[80, 443]" becomes a two-element array where set_string would store one
		string that has to be quoted. This is how a caller holding value text -
		a config line, a user's --set argument - writes it without knowing its
		shape first. Fails on text that could not be one line's value, and on
		text holding a `#` outside quotes, which a file would read as a comment
		(NotOneValue), and on text with no UTF-8 spelling (NotUtf8). An array
		on a field with lines under it is HasChildren, as from the array
		setters.
		"""
		_want("set_literal", text, "str")
		v = _literal_value(text)
		if v is None:
			return self._refuse(path, SetStatus.NotOneValue if _encodable(text) else SetStatus.NotUtf8)
		# Text that parsed as one value and still has no line that reads back
		# is still not one value, as far as the caller can tell.
		st = self._set_value_as(path, v, False)
		return SetStatus.NotOneValue if st is SetStatus.NoReadBack else st

	def set_literal_default(self, path: str, text: str) -> SetStatus:
		return self._set_default(path, "a string", lambda d, p: d.read_string(p).status, lambda d, p: d.set_literal(p, text))

	def set_string_default(self, path: str, v: str) -> SetStatus:
		_want("set_string_default", v, "str")
		return self._set_default(path, "a string", lambda d, p: d.read_string(p).status, lambda d, p: d.set_string(p, v))

	def set_datetime_default(self, path: str, v: ShclDateTime) -> SetStatus:
		_want("set_datetime_default", v, "datetime")
		return self._set_default(path, "a datetime", lambda d, p: d.read_datetime(p).status, lambda d, p: d.set_datetime(p, v))

	def set_raw_default(self, path: str, content: str, info: str) -> SetStatus:
		return self._set_default(path, "a raw block", lambda d, p: d.read_raw(p).status, lambda d, p: d.set_raw(p, content, info))

	def set_int_array_default(self, path: str, v: list[int]) -> SetStatus:
		_want_all("set_int_array_default", v, "int")
		return self._set_default(path, "an int array", lambda d, p: d.read_int_array(p).status, lambda d, p: d.set_int_array(p, v))

	def set_float_array_default(self, path: str, v: list[float]) -> SetStatus:
		_want_all("set_float_array_default", v, "float")
		return self._set_default(path, "a float array", lambda d, p: d.read_float_array(p).status, lambda d, p: d.set_float_array(p, v))

	def set_bool_array_default(self, path: str, v: list[bool]) -> SetStatus:
		_want_all("set_bool_array_default", v, "bool")
		return self._set_default(path, "a bool array", lambda d, p: d.read_bool_array(p).status, lambda d, p: d.set_bool_array(p, v))

	def set_string_array_default(self, path: str, v: list[str]) -> SetStatus:
		_want_all("set_string_array_default", v, "str")
		return self._set_default(path, "a string array", lambda d, p: d.read_string_array(p).status, lambda d, p: d.set_string_array(p, v))

	def set_datetime_array_default(self, path: str, v: list[ShclDateTime]) -> SetStatus:
		_want_all("set_datetime_array_default", v, "datetime")
		return self._set_default(path, "a datetime array", lambda d, p: d.read_datetime_array(p).status, lambda d, p: d.set_datetime_array(p, v))

	# Layered loading: overlay a higher-priority document

	def merge(self, over: Document) -> None:
		"""Overlay `over` (a higher-priority layer) onto self (the lower one).
		Container instances merge by (name, value) exactly like the in-file rule;
		a leaf name present in `over` replaces self's same-named children at that
		scope - provided those base children are leaves too - so scalars, arrays,
		and raw blocks get real override while a bare section header merges
		instead of wiping. over-only nodes are appended. Comment trivia rides
		with each node. Load(defaults, site, user) is a left fold of this: each
		later file overlaid on the earlier ones.

		The fold is not associative: (A+B)+C and A+(B+C) differ where a bare
		header meets an overridden leaf, so a cached upper pair is not the same
		document the CLI's left fold produces. self keeps its own strictness, so
		a value from a stricter layer reads with self's coercion. And a replaced
		node is kept until the document is dropped: this costs a pass over the
		touched scopes plus an index rebuild on the next read.

		A document merged onto itself is left as it is. The walk reads over
		while it writes self, so the same document on both sides grew without
		end."""
		if over is self:
			return
		self._index = None
		self._source = None
		self._lost += over._lost
		# The layer's lines are in the document now, read by these rules.
		self._newer = self._newer or over._newer
		# And a layer's save refusing its unconverted lines refuses them here too, or they'd go out under this format's stamp.
		if not self._file.layer:
			self._file.layer = over._file.unconverted()
		self._kept_owed += over._kept_owed
		# The layer's own kept lines were modeled against its own tree.
		fresh = over._kept
		self._kept = self._kept or over._kept
		self._arrays = self._arrays or over._arrays
		# Only a block the overlay visited can have a changed child list or
		# comments; the rest was settled when it was built. Settling the whole
		# tree made every merge cost the document (20260924 item 6). A block's
		# settle writes only below it, so the order does not matter.
		# Every list goes in brackets, whatever form its layers used, so a merge
		# of the merged text gives the same text. After the first, only what the
		# overlay brings or visits can be stacked.
		if not self._bracketed:
			moved: list[int] = []
			for n in range(1, len(self.arena)):
				t = self.arena[n].trivia
				if t is not None and (t.among or t.notes):
					moved.append(n)
				_bracket(self.arena[n])
			# The lines a list's items had are filed as a reload files them.
			places = _Places()
			for n in moved:
				self._refile_by(n, places)
			self._bracketed = True
		# A stamp at the end stays the last line, so a merge over the saved
		# text gives what one over the document does.
		stamp = []
		if self.orphans and self.orphans[-1].depth == 0 and self.orphans[-1].text.startswith(STAMP_HEAD):
			stamp.append(self.orphans.pop())
		touched = self._overlay(_ROOT, over, _ROOT)
		self._merge_top(over)
		for n in touched:
			self._settle(n, 1)
		# Layers commonly share a footer; keeping one copy of each keeps a
		# stack of files from repeating it once per layer. Only the lines
		# already here count: a layer's own repeats are its content.
		dup = _repeats(self.orphans, over.orphans)
		# A repeat skipped here may be the line the next one sat under, and a
		# reload puts a comment at most one level past the comment or kept
		# field line before it, so none goes deeper than that.
		room = next((e.depth + 1 for e in reversed(self.orphans) if not e.text.startswith((" ", "\t"))), 0)
		# A kept line with kept lines under it goes in whole, so none of them
		# lands under some other line.
		whole = [False] * len(over.orphans)
		fields = [i for i, o in enumerate(over.orphans) if _is_field(o.text)]
		for a, b in zip(fields, fields[1:]):
			if over.orphans[b].depth > 0:
				whole[a] = whole[b] = True
		for i, o in enumerate(over.orphans):
			# A layer's stamp names the layer's file, and the merged text gets
			# its own when it is written.
			if o.text.startswith(STAMP_HEAD):
				continue
			if whole[i] or not dup[i]:
				depth = o.depth
				if o.text.startswith("#"):
					depth = min(depth, room)
					room = depth + 1
				elif _is_field(o.text):
					room = depth + 1
				self.orphans.append(_Lead(o.text, o.blank_before, depth, kept=o.kept))
			elif o.is_kept_line():
				# The table lets the dedup skip a footer line the base has.
				self._kept_owed = max(self._kept_owed - 1, 0)
		self.orphans.extend(stamp)
		_settle_first_blank(self.arena, self.orphans)
		if fresh:
			self._settle_kept()
		else:
			self._resettle_kept()

	# One grouping pass over each side, then a single children rebuild: the
	# old shape re-filtered the over side per distinct name and re-scanned
	# (and re-keyed) the base side per over node - three O(K^2) terms at one
	# parent, plus a full list rebuild per replaced name.
	def _merge_top(self, over):
		"""The top of a layer's file joins the top of this one, as its footer
		joins the footer: a line already here is not written twice. A blank sets
		it off from the lines above it and the first field."""
		had = len(self.arena[_ROOT].head())
		added = False
		over_head = over.arena[_ROOT].head()
		for o, dup in zip(over_head, _repeats(self.arena[_ROOT].head(), over_head)):
			if o.text.startswith(STAMP_HEAD):
				continue
			t = self.arena[_ROOT]._triv()
			if dup:
				continue
			c = _Lead(o.text, o.blank_before, o.depth, o.line, o.kept)
			if not added:
				c.blank_before = had > 0
			t.head.append(c)
			added = True
		kids = self.arena[_ROOT].children
		if added and kids:
			nd = self.arena[kids[0]]
			if nd.trivia is not None and nd.trivia.leading:
				nd.trivia.leading[0].blank_before = True
			else:
				nd.blank_before = True

	def _adopt_trivia(self, base, over, ok):
		"""A matched instance keeps the base node, so the over side's comments have
		to move onto it or they are lost. Same rule as an in-file merge: leading
		concatenates in layer order, first trailing wins."""
		# Per-element copies: the merged document must not share list objects
		# with `over`, which the caller may still use.
		st = over.arena[ok].trivia
		if st is None:
			return
		bt = self.arena[base]._triv()
		lines = [_Lead(c.text, c.blank_before, c.depth, kept=c.kept) for c in st.leading]
		if st.trailing:
			if not bt.trailing:
				bt.trailing = st.trailing
			else:
				lines.append(_Lead(st.trailing, False))
		_adopt_heir(self.arena[base], lines)
		bt.after.extend(_Lead(c.text, c.blank_before, c.depth, kept=c.kept) for c in st.after)
		bt.inside.extend(_Lead(c.text, c.blank_before, c.depth, kept=c.kept) for c in st.inside)
		# As at the top of the file: a blank sets the layer's opening lines off
		# from the base's, and a line already there isn't written twice.
		had = len(bt.head)
		for c, dup in zip(st.head, _repeats(bt.head, st.head)):
			if dup:
				continue
			n = _Lead(c.text, c.blank_before, c.depth, kept=c.kept)
			if had and len(bt.head) == had:
				n.blank_before = True
			bt.head.append(n)
		bt.among.extend((pos, _Lead(c.text, c.blank_before, c.depth, kept=c.kept)) for pos, c in st.among)
		bt.notes.extend(st.notes)
		_sort_item_lines(self.arena[base])

	def _overlay(self, base_parent, over, over_parent):
		"""Explicit stack rather than recursion, for the same reason _clone_subtree
		uses one. Each level's rebuild depends on nothing the deeper levels do, so
		deferring them changes no result; the walk stays depth-first and in order.
		Returns the base blocks it visited, which are the ones a merge settles."""
		touched = []
		stack = [(base_parent, over_parent, _blank_footer(self.orphans), _blank_footer(over.orphans))]
		while stack:
			bp, op, blank, over_blank = stack.pop()
			touched.append(bp)
			stack.extend(reversed(self._overlay_level(bp, over, op, blank, over_blank)))
			# Its child list is final once its own level is done.
			if bp != base_parent:
				_bracket(self.arena[bp])
		return touched

	def _overlay_level(self, base_parent, over, over_parent, blank, over_blank):
		"""One level of the overlay. Returns the (base, over) pairs whose subtrees
		still have to be merged, in order."""
		over_kids = over.arena[over_parent].children
		# A child's lines under its block, which a blank set off from the next
		# line in its own file, keep a blank under them: the base's, the ones
		# the layer gives a matched child, and a copied child's.
		tails: set[int] = set()
		# Over side: name -> node bucket, in first-appearance order.
		order = []
		groups: dict = {}
		for pos, k in enumerate(over_kids):
			n = over.arena[k].name
			g = groups.get(n)
			if g is None:
				order.append(n)
				g = []
				groups[n] = g
			g.append((pos, k))
		# Base side, one pass: does the name have a container instance, and
		# which child has each (name, key) - every key computed once. The
		# list is copied because the splices below rewrite it as they go.
		base_kids = list(self.arena[base_parent].children)
		has_container: dict = {}
		by_name: dict = {}
		by_key: dict = {}
		for b in base_kids:
			name = self.arena[b].name
			has_container[name] = has_container.get(name, False) or bool(self.arena[b].children)
			by_name.setdefault(name, []).append(b)
			by_key.setdefault(_merge_key(name, self.arena[b].value), b)
		tails.update(b for j, b in enumerate(base_kids) if _set_off_tail(self.arena, base_kids, j, blank))
		# The ones with a blank under them, asked before the list below changes.
		ends = {b for j, b in enumerate(base_kids) if _blank_under(self.arena, base_kids, j, blank)}
		# Decide per name. A name whose over-side nodes are all leaves is an
		# override - but only when the base side of the group is leaf-shaped
		# too. Against a base container, a childless over-node is a wrapper
		# mention, not a leaf, so it falls through to the instance merge: a
		# bare section header in a higher layer never wipes the subtree below.
		# Replaced groups splice in the rebuild; everything appended (unmatched
		# instances, and replaced names base never had) keeps the over file's
		# order, which the per-name pass here would otherwise regroup.
		replace = {}
		appended = []
		pending = []
		for name in order:
			group = groups[name]
			over_leafy = all(not over.arena[k].children for _, k in group)
			in_base = name in has_container
			base_container = has_container.get(name, False)
			if over_leafy and not base_container:
				clones = [(pos, self._clone_subtree(over, ok, base_parent)) for pos, ok in group]
				tails.update(c for pos, c in clones if _set_off_tail(over.arena, over_kids, pos, over_blank))
				if in_base:
					# The replaced leaf's comments go with it, which the spec
					# allows; a content-malformed line retained on it is content
					# the parser promised to keep, so those move onto the
					# replacement. A comment starts with `#`, a retained line
					# never does.
					# Off the index, not a scan of every base child: N leaves
					# overridden by the same N names made this quadratic
					# (20260918b item 58).
					kept: list[_Lead] = []
					inside: list[_Lead] = []
					under: list[_Lead] = []
					last = clones[-1][1]
					for b in by_name.get(name, ()):
						nd = self.arena[b]
						# The leaf's own comments are the ones a remove would
						# take: above it those after its last kept line, below
						# it those before its first kept line or blank. The rest
						# sit with a kept line beside it, or a blank sets them
						# off, and stay. A settled line counts as the comment a
						# reload reads it as.
						leading = nd.leading()
						above = next((k + 1 for k in range(len(leading) - 1, -1, -1) if not leading[k].text.startswith("#")), 0)
						after = nd.after()
						below = next((k for k, c in enumerate(after) if not c.text.startswith("#") or c.blank_before), len(after))
						kept.extend(_Lead(c.text, c.blank_before, c.depth, c.line, c.kept) for c in leading[:above])
						lines = [*leading[above:], *(a[1] for a in nd.among()), *after[:below]]
						kept.extend(_Lead(lead.text, lead.blank_before, lead.depth) for lead in lines if not lead.text.startswith("#"))
						# A line kept inside its block stays there, as when a
						# setter changes the leaf in place.
						inside.extend(_Lead(lead.text, lead.blank_before, lead.depth) for lead in nd.inside() if not lead.text.startswith("#"))
						lines.extend(nd.inside())
						# A settled one goes with the leaf's comments (decided
						# 2026-09-28), so it is no longer owed.
						settled = sum(1 for lead in lines if lead.kept and lead.text.startswith("#"))
						self._kept_owed = max(self._kept_owed - settled, 0)
						rest = [_Lead(c.text, c.blank_before, c.depth, c.line, c.kept) for c in after[below:]]
						if rest and rest[0].text.startswith("#"):
							# A blank set them off from the leaf, so they stay below it.
							under.extend(rest)
							if b in tails:
								tails.add(last)
						else:
							kept.extend(rest)
					if under:
						t = self.arena[last]._triv()
						t.after.extend(under)
						_restep(t.after)
					if kept:
						t = self.arena[clones[0][1]]._triv()
						t.leading = kept + t.leading
						# Comments from two sources now share one run.
						_restep(t.leading)
					if inside:
						t = self.arena[clones[0][1]]._triv()
						t.inside = inside + t.inside
						_restep(t.inside)
					replace[name] = [c for _, c in clones]
				else:
					appended.extend(clones)
			else:
				for pos, ok in group:
					okey = _merge_key(name, over.arena[ok].value)
					b = by_key.get(okey)
					# A raw block in the higher layer fills a same-named empty
					# binding below, exactly as a fence line fills one inside a
					# single file. Without it, merging two documents and parsing
					# them run together disagree: both bindings survive here and
					# fold there, so merged output is not a formatter fixpoint.
					if b is None and over.arena[ok].value.kind == "raw":
						empty = _merge_key(name, _Value("empty"))
						hit = by_key.get(empty)
						if hit is not None:
							self.arena[hit].value = over.arena[ok].value.copy()
							del by_key[empty]
							by_key.setdefault(okey, hit)
							b = hit
					if b is not None:
						if _set_off_tail(over.arena, over_kids, pos, over_blank):
							tails.add(b)
						self._adopt_trivia(b, over, ok)
						# A name that reaches here is never in `replace`, so `b`
						# survives the rebuild below and can wait for it.
						pending.append((b, ok, b in ends, _blank_under(over.arena, over_kids, pos, over_blank)))
					else:
						c = self._clone_subtree(over, ok, base_parent)
						if _set_off_tail(over.arena, over_kids, pos, over_blank):
							tails.add(c)
						appended.append((pos, c))
		if replace or appended:
			# Rebuild once: each replaced group goes to its name's first original
			# position (dropped nodes stay in the arena, unreferenced - reads and
			# emit walk children from the root), appends go at the end.
			new_kids = []
			spliced = set()
			for b in base_kids:
				name = self.arena[b].name
				clones = replace.get(name)
				if clones is None:
					new_kids.append(b)
				elif name not in spliced:
					spliced.add(name)
					new_kids.extend(clones)
			appended.sort(key=lambda pc: pc[0])
			if base_parent != _ROOT and base_kids and appended and appended[0][0] == 0:
				_open_again(self.arena[appended[0][1]].leading())
			new_kids.extend(c for _, c in appended)
			self.arena[base_parent].children = new_kids
		# The block's opening lines, and the lines under a child in `tails`, keep the blank under them. Else the settle files them as the next child's comments, which is where a reload of the text without the blank puts them (2026112112314153). The layer's at the top of the file are _merge_top's.
		kids = self.arena[base_parent].children
		if kids and self.arena[base_parent].head():
			_blank_over(self.arena[kids[0]])
		if tails:
			_set_off_tails(self.arena, base_parent, tails)
		return pending

	def _clone_subtree(self, over, oi, parent):
		"""Deep-copy `over`'s subtree at `oi` into self's arena under `parent`.
		Explicit stack rather than recursion, for the same reason the parse and
		emit walks are iterative: python's frame budget is small enough that a
		document at the documented depth cap can exhaust it from an already-deep
		caller, and a raise part-way through leaves the base document mutated."""
		root = self._clone_node(over, oi, parent)
		stack = [(oi, root)]
		while stack:
			si, di = stack.pop()
			# Children are pushed reversed so they pop in source order; each
			# appends to its own parent, so sibling order is preserved.
			kids = []
			for ok in over.arena[si].children:
				ci = self._clone_node(over, ok, di)
				self.arena[di].children.append(ci)
				kids.append((ok, ci))
			stack.extend(reversed(kids))
			# A merge writes a list in brackets.
			_bracket(self.arena[di])
		return root

	def _clone_node(self, over, oi, parent):
		"""One node of _clone_subtree: everything but the children."""
		src = over.arena[oi]
		# Copy the value too - sharing the object (and its element list) with
		# `over` would break the promise that the clone survives its release.
		cv = src.value.copy()
		node = _Node(src.name, cv, parent, src.line, src.name_src)
		node.star_list = src.star_list
		st = src.trivia
		if st is not None:
			t = node._triv()
			t.leading = [_Lead(c.text, c.blank_before, c.depth, kept=c.kept) for c in st.leading]
			t.trailing = st.trailing
			t.after = [_Lead(c.text, c.blank_before, c.depth, kept=c.kept) for c in st.after]
			t.inside = [_Lead(c.text, c.blank_before, c.depth, kept=c.kept) for c in st.inside]
			t.head = [_Lead(c.text, c.blank_before, c.depth, kept=c.kept) for c in st.head]
			t.among = [(pos, _Lead(c.text, c.blank_before, c.depth, kept=c.kept)) for pos, c in st.among]
			t.notes = list(st.notes)
		node.blank_before = src.blank_before
		node.src_set = src.src_set
		node.src = src.src
		idx = len(self.arena)
		self.arena.append(node)
		return idx

	# Accessor: typed reads

	def _node_at(self, path):
		# Returns ("ok", node index) or ("err", Status).
		r = self._resolve(path)
		tag = r[0]
		if tag == "err":
			return ("err", r[1])
		if tag == "none":
			return ("err", Status.NotFound)
		if tag == "many" or tag == "slots":
			return ("err", Status.Multiple)
		return ("ok", r[1])

	def _raw_of(self, n):
		"""A read's `raw`: the verbatim source value text when the value came from
		one source line, else the display form (writer-built, stacked list, raw
		block - shapes with no one-line source spelling)."""
		src = self.arena[n].src
		return src if src is not None else self.arena[n].value.display()

	def _scalar_element(self, v):
		# Returns ("ok", element) or ("err", Status). The one element a scalar
		# read takes: `[80]` reads as 80 and `[]` as empty, while two elements
		# are not one scalar.
		if v.kind == "empty":
			return ("err", Status.Empty)
		if v.kind == "raw":
			return ("err", Status.BadType)
		if len(v.els) == 1:
			return ("ok", v.els[0])
		if not v.els:
			return ("err", Status.Empty)
		return ("err", Status.BadType)

	def _read_scalar(self, path: str, coerce: Callable[[Any], _T | None], default: _T) -> Read[_T]:
		na = self._node_at(path)
		if na[0] == "err":
			return Read(default, na[1], None)
		value = self.arena[na[1]].value
		raw = self._raw_of(na[1])
		line = self.arena[na[1]].line
		se = self._scalar_element(value)
		if se[0] == "err":
			return Read(default, se[1], raw)._at(line, None)
		v = coerce(se[1])
		if v is None:
			return Read(default, Status.BadType, raw)._at(line, se[1])
		return Read(v, Status.Good, raw)._at(line, se[1])

	def read_int(self, path: str) -> Read[int]:
		lvl = self._strictness
		return self._read_scalar(path, lambda e: _parse_int_text(e, lvl), 0)

	def read_float(self, path: str) -> Read[float]:
		lvl = self._strictness
		return self._read_scalar(path, lambda e: _parse_float_text(e, lvl), 0.0)

	def read_bool(self, path: str) -> Read[bool]:
		lvl = self._strictness
		return self._read_scalar(path, lambda e: _parse_bool_text(e.text, lvl), False)

	def read_datetime(self, path: str) -> Read[ShclDateTime]:
		return self._read_scalar(path, lambda e: parse_datetime(e.text), ShclDateTime())

	def _read_named(self, path: str, coerce: Callable[[Any, str], _T | None], default: _T) -> Read[_T]:
		"""_read_scalar with the node's name, for the reads whose bare number
		takes its unit from the name."""
		na = self._node_at(path)
		if na[0] == "err":
			return Read(default, na[1], None)
		name = self.arena[na[1]].name
		return self._read_scalar(path, lambda e: coerce(e, name), default)

	def read_duration(self, path: str, unit: DurationUnit | None = None) -> Read[timedelta]:
		"""Duration read at a path, in whole milliseconds: `500ms`, `30s`, `1h
		30m`, `2d`. A bare number takes its unit from the field name when the
		name ends in one (`timeout-ms`, `delay_seconds`), else from unit, and is
		BadType with neither."""

		def coerce(e, name):
			bare = _name_unit(name, _DURATION_NAMES) or unit
			d = _parse_duration_text(e.text, bare)
			return None if d is None else timedelta(milliseconds=d[0])

		return self._read_named(path, coerce, timedelta(0))

	def read_size(self, path: str, unit: SizeUnit | None = None, decimal: bool = False) -> Read[int]:
		"""Size read at a path, in whole bytes: `512MB`, `1.5 GiB`. A bare number
		takes its unit the way a duration does. KB to TB are powers of 1024
		unless decimal is set."""

		def coerce(e, name):
			bare = _name_unit(name, _SIZE_NAMES) or unit
			z = _parse_size_text(e.text, bare, decimal)
			return None if z is None else z[0]

		return self._read_named(path, coerce, 0)

	def read_string(self, path: str) -> Read[str]:
		"""Any value reads as a string: a raw block yields its content, an array its
		canonical bracket form. Escapes are applied."""
		na = self._node_at(path)
		if na[0] == "err":
			return Read("", na[1], None)
		value = self.arena[na[1]].value
		raw = self._raw_of(na[1])
		line = self.arena[na[1]].line
		if value.kind == "empty":
			return Read("", Status.Empty, raw)._at(line, None)
		if value.kind == "raw":
			return Read(value.content, Status.Good, raw)._at(line, None)
		if value.kind == "cell":
			return Read(value.els[0].text, Status.Good, raw)._at(line, value.els[0])
		# Canonical bracket form (quoting + escapes intact), so the string
		# re-parses to the same array, and `[80]` never reads as `80`.
		return Read(_emit_array(value.els), Status.Good, raw)._at(line, None)

	def read_raw(self, path: str) -> Read[str]:
		"""Raw-block content (verbatim). Non-block values are BadType."""
		na = self._node_at(path)
		if na[0] == "err":
			return Read("", na[1], None)
		value = self.arena[na[1]].value
		raw = self._raw_of(na[1])
		line = self.arena[na[1]].line
		if value.kind == "raw":
			return Read(value.content, Status.Good, raw)._at(line, None)
		if value.kind == "empty":
			return Read("", Status.Empty, raw)._at(line, None)
		return Read("", Status.BadType, raw)._at(line, None)

	def read_raw_info(self, path: str) -> Read[str]:
		"""The advisory info-string of a raw block ("" when absent)."""
		na = self._node_at(path)
		if na[0] == "err":
			return Read("", na[1], None)
		raw = self._raw_of(na[1])
		line = self.arena[na[1]].line
		value = self.arena[na[1]].value
		# An empty binding has no block, so no info string: `Empty`, the same as a `read_raw` on it. Only a value that is there and is not a block is a type mismatch.
		if value.kind == "raw":
			return Read(value.info, Status.Good, raw)._at(line, None)
		if value.kind == "empty":
			return Read("", Status.Empty, raw)._at(line, None)
		return Read("", Status.BadType, raw)._at(line, None)

	def _read_array(self, path: str, coerce: Callable[[Any], _T | None], default: _T) -> Read[list[_T]]:
		r = self._resolve(path)
		tag = r[0]
		if tag == "err":
			return Read([], r[1], None)
		if tag == "slots":
			# Each slot reads like a scalar of the target type and records its
			# own status; the aggregate is the worst one (never silently Good).
			out = []
			sts = []
			for slot in r[1]:
				if not isinstance(slot, int):
					out.append(default)
					sts.append(slot)
					continue
				se = self._scalar_element(self.arena[slot].value)
				if se[0] == "err":
					out.append(default)
					sts.append(se[1])
					continue
				v, st = _coerced(coerce, se[1], default)
				out.append(v)
				sts.append(st)
			# No slots at all means the wildcard's parent is not there, so the
			# path did not resolve - Empty is for a node that is.
			status = max(sts, key=_STATUS_ORDER.__getitem__) if sts else Status.NotFound
			return Read(out, status, None, sts)
		if tag == "none":
			return Read([], Status.NotFound, None)
		if tag == "many":
			return Read([], Status.Multiple, None)
		# one
		value = self.arena[r[1]].value
		raw = self._raw_of(r[1])
		line = self.arena[r[1]].line
		nothing: list[_T] = []
		if value.kind == "empty":
			return Read(nothing, Status.Empty, raw)._at(line, None)
		if value.kind == "raw":
			return Read(nothing, Status.BadType, raw)._at(line, None)
		out = []
		sts = []
		for el in value.els:
			v, st = _coerced(coerce, el, default)
			out.append(v)
			sts.append(st)
		status = max(sts, key=_STATUS_ORDER.__getitem__) if sts else Status.Good
		# A one-element value has a single scalar element, so the flag means
		# the same thing here as on the scalar read of the same node. `[]` is an
		# empty array, which is Good, where an empty value is Empty.
		return Read(out, status, raw, sts)._at(line, value.els[0] if len(value.els) == 1 else None)

	def read_int_array(self, path: str) -> Read[list[int]]:
		lvl = self._strictness
		return self._read_array(path, lambda e: _parse_int_text(e, lvl), 0)

	def read_float_array(self, path: str) -> Read[list[float]]:
		lvl = self._strictness
		return self._read_array(path, lambda e: _parse_float_text(e, lvl), 0.0)

	def read_bool_array(self, path: str) -> Read[list[bool]]:
		lvl = self._strictness
		return self._read_array(path, lambda e: _parse_bool_text(e.text, lvl), False)

	def read_datetime_array(self, path: str) -> Read[list[ShclDateTime]]:
		return self._read_array(path, lambda e: parse_datetime(e.text), ShclDateTime())

	def read_string_array(self, path: str) -> Read[list[str]]:
		return self._read_array(path, lambda e: e.text, "")

	# Convenience/get tier: value on Good, else the call-site default. Pass a
	# `default` to make the read forgiving (Default mode - the call a beginner
	# writes 90% of the time; a missing/empty/bad/ambiguous read can't sneak in
	# as a real zero). With no default it must-exist, raising the Status. Array
	# forms fall back to the whole default list; per-slot substitution is the
	# read_*_array tier or the CLI --default.

	def _get(self, r: Read[_T], default: Any) -> _T:
		if r.status == Status.Good:
			return r.value
		if default is _NO_DEFAULT:
			raise StatusError(r.status)
		return default

	def get_int(self, path: str, default: Any = _NO_DEFAULT) -> int:
		return self._get(self.read_int(path), default)

	def get_float(self, path: str, default: Any = _NO_DEFAULT) -> float:
		return self._get(self.read_float(path), default)

	def get_bool(self, path: str, default: Any = _NO_DEFAULT) -> bool:
		return self._get(self.read_bool(path), default)

	def get_string(self, path: str, default: Any = _NO_DEFAULT) -> str:
		return self._get(self.read_string(path), default)

	def get_raw(self, path: str, default: Any = _NO_DEFAULT) -> str:
		return self._get(self.read_raw(path), default)

	def get_raw_info(self, path: str, default: Any = _NO_DEFAULT) -> str:
		return self._get(self.read_raw_info(path), default)

	def get_datetime(self, path: str, default: Any = _NO_DEFAULT) -> ShclDateTime:
		return self._get(self.read_datetime(path), default)

	def get_duration(self, path: str, unit: DurationUnit | None = None, default: Any = _NO_DEFAULT) -> timedelta:
		return self._get(self.read_duration(path, unit), default)

	def get_size(self, path: str, unit: SizeUnit | None = None, decimal: bool = False, default: Any = _NO_DEFAULT) -> int:
		return self._get(self.read_size(path, unit, decimal), default)

	def get_int_array(self, path: str, default: Any = _NO_DEFAULT) -> list[int]:
		return self._get(self.read_int_array(path), default)

	def get_float_array(self, path: str, default: Any = _NO_DEFAULT) -> list[float]:
		return self._get(self.read_float_array(path), default)

	def get_bool_array(self, path: str, default: Any = _NO_DEFAULT) -> list[bool]:
		return self._get(self.read_bool_array(path), default)

	def get_string_array(self, path: str, default: Any = _NO_DEFAULT) -> list[str]:
		return self._get(self.read_string_array(path), default)

	def get_datetime_array(self, path: str, default: Any = _NO_DEFAULT) -> list[ShclDateTime]:
		return self._get(self.read_datetime_array(path), default)

	# The same convenience reads with the fallback required rather than optional.
	# get_*(path, default) says the same thing and still works; these exist so
	# the spelling that means "with a fallback" is `_or` in every binding, and a
	# routine ported between two of them cannot keep the call name while changing
	# which tier it uses.

	def get_int_or(self, path: str, default: int) -> int:
		return self._get(self.read_int(path), default)

	def get_float_or(self, path: str, default: float) -> float:
		return self._get(self.read_float(path), default)

	def get_bool_or(self, path: str, default: bool) -> bool:
		return self._get(self.read_bool(path), default)

	def get_string_or(self, path: str, default: str) -> str:
		return self._get(self.read_string(path), default)

	def get_raw_or(self, path: str, default: str) -> str:
		return self._get(self.read_raw(path), default)

	def get_raw_info_or(self, path: str, default: str) -> str:
		return self._get(self.read_raw_info(path), default)

	def get_datetime_or(self, path: str, default: ShclDateTime) -> ShclDateTime:
		return self._get(self.read_datetime(path), default)

	def get_duration_or(self, path: str, unit: DurationUnit | None, default: timedelta) -> timedelta:
		return self._get(self.read_duration(path, unit), default)

	def get_size_or(self, path: str, unit: SizeUnit | None, decimal: bool, default: int) -> int:
		return self._get(self.read_size(path, unit, decimal), default)

	def get_int_array_or(self, path: str, default: list[int]) -> list[int]:
		return self._get(self.read_int_array(path), default)

	def get_float_array_or(self, path: str, default: list[float]) -> list[float]:
		return self._get(self.read_float_array(path), default)

	def get_bool_array_or(self, path: str, default: list[bool]) -> list[bool]:
		return self._get(self.read_bool_array(path), default)

	def get_string_array_or(self, path: str, default: list[str]) -> list[str]:
		return self._get(self.read_string_array(path), default)

	def get_datetime_array_or(self, path: str, default: list[ShclDateTime]) -> list[ShclDateTime]:
		return self._get(self.read_datetime_array(path), default)

	# --- Validator: schema-as-SHCL (see spec.md "Schema validation") ---------
	# The schema is an ordinary parsed document: a flat list of `field: <path>`
	# instances whose children are the constraints (closed vocabulary).
	# Validation reuses the accessor's path scan and the typed coercions, so
	# document strictness composes for free. Schema faults (V09x) come first
	# and the surviving constraints still check the document; the unknown-field
	# sweep skips only when a fault cost a path spelling. One line-number space
	# per result. The H001/H002 hints a schema disavows are NOT dropped here:
	# they live on the parse's diagnostics, which validation does not touch.
	# Parse then validate and they are still there - call
	# suppress_declared_repeats/suppress_declared_reopens yourself, or use
	# load_and_validate, which runs both for you.

	def validate(self, schema: Document) -> list[Diagnostic]:
		"""Validate against a schema document (itself plain SHCL). Empty result
		= the document conforms. A schema with a load error of its own gives a
		lone V099 and checks nothing, the same answer as load_and_validate and
		`check --schema`. Diagnostic lines are document lines (0 =
		document scope); schema faults (V09x, schema-file lines) come first,
		and the surviving constraints still check the document. The
		unknown-field sweep runs too, unless a fault cost the schema a path
		spelling (an unreadable `field:` path, or a mount naming no declared
		fragment) - only those can turn declared fields into false unknowns;
		a key-level fault keeps its entry's chain."""
		# A schema that did not load would drop the constraints on its broken
		# lines, or report every field as unknown - either way blaming the
		# document for the schema.
		fault = _schema_load_fault(schema)
		if fault is not None:
			return [fault]
		sdef, faults = _build_schema(schema)
		out = faults
		# One mount set for the whole schema: two top-level paths can resolve
		# to the same node and mount the same fragment there, and the spec
		# says each fragment runs once per node.
		mounted: set = set()
		for c in sdef.cons:
			self._v_check_from(c, sdef, _ROOT, 0, out, mounted)
		if sdef.paths_complete:
			self._v_unknown(sdef, out)
		return out

	def _v_contexts(self, start, segs, anchor, out):
		# Resolution contexts: the whole document for a plain path; each
		# enclosing instance for the part of a path after a wildcard. required/
		# repeat evaluate per context (anchor line 0 = document scope), so
		# `server(*).port` + required means a port under EACH server -
		# vacuously true with no servers.
		# Explicit stack of (start, segment offset, anchor), children pushed in
		# reverse so contexts come out in the recursive order: one frame per
		# wildcard let a path with one per document level outrun the frame
		# budget.
		stack = [(list(start), 0, anchor)]
		while stack:
			cur, at, anchor = stack.pop()
			done = False
			for i in range(at, len(segs)):
				seg = segs[i]
				nxt = []
				for n in cur:
					if seg.star:
						nxt.extend(self.arena[n].children)
					else:
						nxt.extend(self._children_named(n, seg.name))
				sel = seg.selector
				if seg.star or (sel is not None and sel[0] == "wild"):
					# Wildcard, or the name wildcard (the same per-instance
					# split, over any child name): the rest resolves per instance.
					if i + 1 == len(segs):
						out.append((anchor, nxt))
					else:
						stack.extend(([inst], i + 1, self.arena[inst].line) for inst in reversed(nxt))
					done = True
					break
				if sel is None:
					cur = nxt
				elif sel[0] == "val":
					want = sel[1]
					cur = [c for c in nxt if _single_scalar(self.arena[c].value) and _disp_key(self.arena[c].value) == want]
				else:
					cur = [nxt[sel[1]]] if sel[1] < len(nxt) else []
			if not done:
				out.append((anchor, cur))

	# A mounted fragment's fields run per resolved node, right after that
	# node's own checks, in fragment order - depth-first, so diagnostic order
	# stays derivable. Termination is structural: every mount descends at
	# least one document level, and the document is finite.
	# Explicit stack rather than recursion through the mounts: a fragment
	# mounting itself descends one frame per document level, past the frame
	# budget from a deep caller. Three job kinds keep the diagnostics in the
	# recursive order - a constraint resolves to contexts, a context checks
	# its count and then each node, a node runs its own check and then the
	# mounted fragment's fields; each pushes its followers reversed.
	def _v_check_from(self, c, sdef, start, anchor0, out, mounted):
		stack: list = [("check", c, start, anchor0)]
		while stack:
			job = stack.pop()
			if job[0] == "check":
				_, c, start, anchor0 = job
				ctxs: list = []
				self._v_contexts([start], c.segs, anchor0, ctxs)
				for anchor, found in reversed(ctxs):
					stack.append(("ctx", c, anchor, found))
			elif job[0] == "ctx":
				_, c, anchor, found = job
				if c.required and not found:
					_vdiag(out, anchor, "V002", f"required path missing: {_schema_text(c.path)}")
				if c.repeat is not None:
					lo, hi = c.repeat
					n = len(found)
					if n < lo or n > hi:
						_vdiag(out, anchor, "V007", f"instance count out of bounds at '{_schema_text(c.path)}': {n} not in {lo}..{hi}")
				else:
					self._v_repeated(c, found, out)
				stack.extend(("node", c, n) for n in reversed(found))
			else:
				_, c, n = job
				self._v_node(c, n, out)
				if c.inherits is not None:
					fcs = sdef.frags.get(c.inherits)
					if fcs is not None:
						# Two constraints can resolve to the same node and mount the
						# same fragment there. The second mount would repeat the
						# first's work and its diagnostics, and repeating it per
						# level is what makes a recursive schema cost double per
						# document level, so each pair is done once.
						if (c.inherits, n) not in mounted:
							mounted.add((c.inherits, n))
							stack.extend(("check", fc, n, self.arena[n].line) for fc in reversed(fcs))

	# A field the schema gives no `repeat` reads as one value, so the same
	# leaf written twice under one parent (H001's shape, or a merged block's
	# children) passes every per-node check and then reads Multiple. Instances
	# with children are the table idiom and stay legal, and a `(*)` leaf names
	# its instances. A `*` leaf has no one name. Same-parent nodes are
	# adjacent in `found`, one run per parent.
	def _v_repeated(self, c, found, out):
		if not c.segs or c.segs[-1].star or (c.segs[-1].selector is not None and c.segs[-1].selector[0] == "wild"):
			return
		arena = self.arena
		i = 0
		while i < len(found):
			parent = arena[found[i]].parent
			j, leaves = i, True
			while j < len(found) and arena[found[j]].parent == parent:
				leaves = leaves and not arena[found[j]].children
				j += 1
			if j - i > 1 and leaves:
				_vdiag(out, arena[found[i + 1]].line, "V008", f"repeated field at '{_schema_text(c.path)}': {j - i} lines, and the schema has no repeat for it")
			i = j

	def _v_node(self, c, n, out):
		node = self.arena[n]
		line = node.line
		base = c.ty[:-6] if c.ty is not None and c.ty.endswith("-array") else c.ty
		is_array = c.ty is not None and c.ty.endswith("-array")

		def wrong():
			_vdiag(out, line, "V003", f"wrong type at '{_schema_text(c.path)}': value isn't a valid {c.ty}")

		if node.value.kind == "empty":
			# Empty passes everything; required already counted it as present.
			return
		if node.value.kind == "raw":
			# A raw block satisfies `raw` and scalar `string` (any value reads
			# as a string); every other kind is a type miss.
			if c.ty is not None and ((base != "raw" and base != "string") or is_array):
				wrong()
				return
			if c.allowed is not None and c.allowed[0] == "strings":
				if node.value.content not in c.allowed[1]:
					_vdiag(out, line, "V004", f"value not allowed at '{_schema_text(c.path)}': {_one_line(node.value.content)}")
			return
		els = node.value.els
		if base == "raw":
			wrong()
			return
		# A string read of an array is its bracket form, so that is the text
		# the allowed set sees: `x: 80` and `x: [80]` are two values.
		if not is_array and (base == "string" or base is None) and node.value.kind == "array":
			text = node.value.display()
			if c.allowed is not None and c.allowed[0] == "strings" and text not in c.allowed[1]:
				# The bracket form, cut short like any list in a message.
				# The emitter's text is one line already.
				brief = f"[{_diag_list((_diag_element(e) for e in els), len(els))}]{_diag_more(len(els))}"
				_vdiag(out, line, "V004", f"value not allowed at '{_schema_text(c.path)}': {brief}")
			return
		# A scalar kind on a multi-element value is the array-where-one-scalar-
		# expected miss.
		if not is_array and len(els) > 1:
			wrong()
			return
		# Each typed kind parses every element and bails on the first miss.
		if base == "int":
			vals = [_parse_int_text(e, self._strictness) for e in els]
			if any(v is None for v in vals):
				wrong()
				return
			if c.allowed is not None and c.allowed[0] == "ints":
				for i, v in enumerate(vals):
					if v not in c.allowed[1]:
						_vdiag(out, line, "V004", f"value not allowed at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
						break
			if c.min_i is not None:
				i = _first_where(vals, lambda v: v < c.min_i)
				if i >= 0:
					_vdiag(out, line, "V005", f"value below min {c.min_i} at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
			if c.max_i is not None:
				i = _first_where(vals, lambda v: v > c.max_i)
				if i >= 0:
					_vdiag(out, line, "V006", f"value above max {c.max_i} at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
		elif base == "float":
			vals = [_parse_float_text(e, self._strictness) for e in els]
			if any(v is None for v in vals):
				wrong()
				return
			if c.allowed is not None and c.allowed[0] == "floats":
				for i, v in enumerate(vals):
					if v not in c.allowed[1]:
						_vdiag(out, line, "V004", f"value not allowed at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
						break
			if c.min_f is not None:
				i = _first_where(vals, lambda v: v < c.min_f)
				if i >= 0:
					_vdiag(out, line, "V005", f"value below min {format_float(c.min_f)} at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
			if c.max_f is not None:
				i = _first_where(vals, lambda v: v > c.max_f)
				if i >= 0:
					_vdiag(out, line, "V006", f"value above max {format_float(c.max_f)} at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
		elif base == "bool":
			vals = [_parse_bool_text(e.text, self._strictness) for e in els]
			if any(v is None for v in vals):
				wrong()
				return
			if c.allowed is not None and c.allowed[0] == "bools":
				for i, v in enumerate(vals):
					if v not in c.allowed[1]:
						_vdiag(out, line, "V004", f"value not allowed at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
						break
		elif base == "datetime":
			vals = [parse_datetime(e.text) for e in els]
			if any(v is None for v in vals):
				wrong()
				return
			if c.allowed is not None and c.allowed[0] == "dates":
				for i, v in enumerate(vals):
					if not any(_same_moment(v, a) for a in c.allowed[1]):
						_vdiag(out, line, "V004", f"value not allowed at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
						break
		elif base in ("duration", "size"):
			# A bare number takes its unit from the field name first, as the
			# read does, then the schema's `unit`.
			vals = []
			for e in els:
				if base == "duration":
					d = _parse_duration_text(e.text, _name_unit(node.name, _DURATION_NAMES) or c.unit_d)
					v = None if d is None else d[0]
				else:
					z = _parse_size_text(e.text, _name_unit(node.name, _SIZE_NAMES) or c.unit_s, c.decimal)
					v = None if z is None else z[0]
				if v is None:
					wrong()
					return
				vals.append(v)
			if c.allowed is not None and c.allowed[0] == "ints":
				for i, v in enumerate(vals):
					if v not in c.allowed[1]:
						_vdiag(out, line, "V004", f"value not allowed at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
						break
			if c.min_i is not None and c.min_text is not None:
				for i, v in enumerate(vals):
					if v < c.min_i:
						_vdiag(out, line, "V005", f"value below min {_one_line(c.min_text)} at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
						break
			if c.max_i is not None and c.max_text is not None:
				for i, v in enumerate(vals):
					if v > c.max_i:
						_vdiag(out, line, "V006", f"value above max {_one_line(c.max_text)} at '{_schema_text(c.path)}': {_one_line(els[i].text)}")
						break
		else:
			# string kind or untyped: every element coerces; only the allowed
			# set can fail, in logical-string space.
			if c.allowed is not None and c.allowed[0] == "strings":
				for e in els:
					s = e.text
					if s not in c.allowed[1]:
						_vdiag(out, line, "V004", f"value not allowed at '{_schema_text(c.path)}': {_one_line(s)}")
						break

	def _v_unknown(self, sdef, out):
		# Unknown-field sweep: a schema path legalizes its name chain and every
		# prefix (selectors ignored). Only the topmost unknown node is
		# reported; its subtree is implied unknown and skipped.
		trie = _PathTrie(sdef)
		stamp = [0] * len(trie.nodes)
		pass_ = 0
		# Trie nodes each pending node's parent reached, as a range of pool.
		# The document's root reaches the top-level root.
		pool = [0]
		# The document nodes down to the current one, for the message only,
		# and the shown names of the first few, each made once.
		path: list[int] = []
		segs: list[str] = []
		# (node, depth, parent's range in pool, the top-level trie node the
		# parent's chain spells by names alone, which holds its siblings)
		stack: list[tuple[int, int, int, int, int | None]] = [(c, 0, 0, 1, 0) for c in reversed(self.arena[_ROOT].children)]
		while stack:
			n, depth, lo, hi, pnamed = stack.pop()
			node = self.arena[n]
			del path[depth:]
			del segs[depth:]
			path.append(n)
			pass_ += 1
			at = len(pool)
			trie.step(pool, lo, hi, node.name, stamp, pass_)
			if len(pool) == at:
				hint = _v_suggest(trie.nodes[pnamed].sibs if pnamed is not None else None, node.name)
				segs.extend(_diag_name(self.arena[p].name) for p in path[len(segs):])
				_vdiag(out, node.line, "V001", f"unknown field {_diag_path(segs)}{hint}")
				continue
			if not node.children:
				del pool[at:]
				continue
			named = trie.nodes[pnamed].names.get(node.name) if pnamed is not None else None
			end = len(pool)
			stack.extend((k, depth + 1, at, end, named) for k in reversed(node.children))


class StatusError(Exception):
	"""Raised by the must-exist convenience reads (get_* with no default): a
	public name a caller can actually catch. The Status is in .status."""
	status: Status

	def __init__(self, status: Status):
		self.status = status
		super().__init__(status.name)


def _escape_name(name: str) -> str:
	"""Emit a stored (escape-resolved) name in a spelling that reads back as the
	same name: bare when the spelling rule allows it, else quoted the way a
	value is, escapes and all."""
	# issuperset iterates the name in C; the generator this replaced made one
	# Python call per character of every name emitted.
	if name and ("a" <= name[0] <= "z" or "A" <= name[0] <= "Z") and _BARE_NAME_CHARS.issuperset(name):
		return name
	return _quote_text(name)


def _emit_name(name: str) -> str:
	return _escape_name(name)


def _diag_name(name):
	# A field name for a diagnostic message: put the way the emitter would
	# write it, so a name with a line break, a dot or a quote cannot pose as
	# something it is not - a raw `a.b` reads exactly like `a` nesting `b`, and a
	# raw line break splits one diagnostic across two.
	return _emit_name(name)


def _diag_path(segs):
	# A document path in quotes for a V001 message, from each node's shown name.
	# Past _DIAG_TEXT_MAX characters the middle is cut and the length goes after
	# the quote, as _one_line_in does for a value. Every unknown child of a 1 MB
	# name made its own 1 MB message (2026121521425694).
	total = sum(len(sg) for sg in segs) + len(segs) - 1
	if total <= _DIAG_TEXT_MAX:
		return "'" + ".".join(segs) + "'"
	half = _DIAG_TEXT_MAX // 2
	head: list[str] = []
	need = half
	for i, sg in enumerate(segs):
		if i > 0 and need > 0:
			head.append(".")
			need -= 1
		if need == 0:
			break
		head.append(sg[:need])
		need -= min(need, len(sg))
	tail: list[str] = []
	need = half
	for i in range(len(segs) - 1, -1, -1):
		sg = segs[i]
		# From the end, so a long name costs only what is kept.
		tail.append(sg[len(sg) - min(need, len(sg)):])
		need -= min(need, len(sg))
		if i > 0 and need > 0:
			tail.append(".")
			need -= 1
		if need == 0:
			break
	return f"'{''.join(head)}...{''.join(reversed(tail))}' ({total} chars)"


def _diag_element(e):
	# One element of a value, written for a diagnostic message: the emitter's
	# spelling inside `[]`, the only place a message puts one, so a value with
	# a line break cannot split one diagnostic across two. A long one is cut
	# like any value in a message, with its length after it.
	total = len(e.text)
	if total <= _DIAG_TEXT_MAX:
		return _emit_element(e)
	head, tail = _cut_ends(e.text, total)
	return f"{_emit_element(_Element(head + '...' + tail, e.mark))} ({total} chars)"


def _diag_value(v):
	# A value for a diagnostic message. Only a scalar reaches this today, from
	# the H001 hint; a raw block has no one-line form worth suggesting.
	if v.kind != "cell":
		return v.display()
	return _diag_element(v.els[0])


# How many values a diagnostic lists before it only counts the rest. H001 once
# listed all 400,000 lines of a repeated field on one stderr line.
_DIAG_LIST_MAX = 3


def _diag_list(items, total):
	# The first few of total values, comma-separated, with ", ..." when some are
	# left out. _diag_more is the count that goes after.
	out = ", ".join(itertools.islice(items, _DIAG_LIST_MAX))
	return out + ", ..." if total > _DIAG_LIST_MAX else out


def _diag_more(total):
	return f" (and {total - _DIAG_LIST_MAX} more)" if total > _DIAG_LIST_MAX else ""


def format_diagnostic(d: Diagnostic) -> str:
	"""One diagnostic the way the CLI prints it on stderr: `line N: Error:
	CODE message`. V090 to V095 count lines in the schema file, so theirs
	reads `schema line N`. The message is this binding's own prose, and only
	the code is the same in all four. With no message the line ends at the
	code."""
	# V096 and V097 are about generation as a whole and V099 a schema that did
	# not load, all line 0, which is no schema line.
	space = "schema line" if d.code.startswith("V09") and d.code not in ("V096", "V097", "V099") else "line"
	if not d.message:
		return f"{space} {d.line}: {d.severity.name}: {d.code}"
	return f"{space} {d.line}: {d.severity.name}: {d.code} {d.message}"


def quote_segment(name: str) -> str:
	"""Quote one path segment so it can be spliced into a lookup path: a bare
	name passes through, anything else comes back quoted and escaped in the
	form the path scanner accepts. Splicing user-typed text into a path
	without this is path injection - a dotted name silently reads as nesting.
	Same spelling paths() and the canonical emitter produce."""
	return _emit_name(name)


def _h001_head(name):
	"""The single H001 wording site: the hint builder and the schema suppressor
	both come here, so the suppressor matches the exact head the builder
	emitted - never a re-parse of free prose. (The leaf name cannot ride on
	Diagnostic itself: consumers build Diagnostic literals, so its field set
	is frozen.)"""
	shown = _diag_name(name)
	return f"'{shown}' repeats as a bare leaf - did you mean '{shown}: "


def suppress_declared_repeats(schema: Document, diags: list[Diagnostic]) -> None:
	"""Drop the H001 hints a schema disavows: a field whose declared repeat upper
	bound is above 1 repeats BY DESIGN (repetition is its instance mechanism),
	so the repeated-bare-leaf hint is structurally a false positive there and
	trains users to ignore hints. Matching is by leaf name - the filter
	consumers were hand-rolling - which errs toward quiet, for a hint. Used by
	`check --schema` and load_and_validate; call it wherever doc diagnostics
	and a schema meet. Mutates diags in place."""
	names = _disavowed_names(schema, lambda c: c.repeat is not None and c.repeat[1] > 1)
	if not names:
		return
	heads = [_h001_head(n) for n in names]
	# H009 goes with the H001s of the children it names, so it goes when
	# every one it shows is disavowed.
	items = [_h009_item(n) for n in names]
	kept = []
	for d in diags:
		if d.code == "H001" and any(d.message.startswith(h) for h in heads):
			continue
		if d.code == "H009" and _h009_disavowed(d.message, items):
			continue
		kept.append(d)
	diags[:] = kept


def _h009_item(name):
	"""The single H009 wording site for one child name, as the hint lists it
	and the suppressor matches it."""
	return f"'{_diag_name(name)}'"


def _h009_disavowed(message, items):
	"""Whether every child an H009 message lists, which it does first, is one
	of items. Matched against the builder's own pieces, never re-parsed."""
	rest = message
	while True:
		item = next((i for i in items if rest.startswith(i)), None)
		if item is None:
			return False
		rest = rest[len(item):]
		if not rest.startswith(", '"):
			return True
		rest = rest[2:]


class FileStatus(Enum):
	"""What load_file found: the four cases a consumer's own load path
	otherwise confuses. Clean and HadErrors both have a usable document;
	NotFound and Unreadable come back with an empty one."""
	Clean = 0        # read and parsed, no error diagnostics (hints allowed)
	HadErrors = 1    # read and parsed, but error diagnostics are present
	NotFound = 2     # no file at the path
	Unreadable = 3   # exists but could not be read (permissions, a directory, bad encoding, past a read_file cap)


class WriteStatus(Enum):
	"""Why a write failed, so a program can tell a missing folder from no
	permission or a full disk without parsing the message. NotFound and
	Unreadable are FileStatus's names. Ok is a write that went through, which
	only C hands back; here a failure raises an error holding one of the
	rest. New values go on the end; every binding numbers them in this order.

	Only Ok is true, as with SetStatus."""
	Ok = 0                 # the write went through
	NotFound = 1           # the folder it goes in is not there, or part of the path is a file
	Unreadable = 2         # upgrade_file could not read the file as UTF-8 text
	PermissionDenied = 3   # no permission to write there, or for upgrade_file to read the file; on windows, also a file another process holds open
	DiskFull = 4           # the disk is full, or the user's quota is
	ReadOnly = 5           # a read-only filesystem, or write-protected media
	IsDirectory = 6        # the path names a directory
	NotRegular = 7         # something at the path that is not a regular file, such as a FIFO or a device
	Other = 8              # anything else; the message says what

	def __bool__(self) -> bool:
		return self is WriteStatus.Ok


class WriteError(Exception):
	"""A failed write_file_atomic(): status says why, and the message names
	the file and says what the system reported."""
	status: WriteStatus

	def __init__(self, message: str, status: WriteStatus):
		self.status = status
		super().__init__(message)


# The windows system codes first, from one table all four bindings share,
# since each language files a held file or a missing network path somewhere
# different.
_WIN_WRITE_STATUS = {
	2: WriteStatus.NotFound, 3: WriteStatus.NotFound, 15: WriteStatus.NotFound,
	53: WriteStatus.NotFound, 67: WriteStatus.NotFound, 267: WriteStatus.NotFound,
	5: WriteStatus.PermissionDenied, 32: WriteStatus.PermissionDenied,
	33: WriteStatus.PermissionDenied, 1224: WriteStatus.PermissionDenied,
	39: WriteStatus.DiskFull, 112: WriteStatus.DiskFull, 1295: WriteStatus.DiskFull,
	19: WriteStatus.ReadOnly,
}


def _write_status_of(e: BaseException) -> WriteStatus:
	"""The reason for a failed write's exception. A ValueError (a NUL in the
	path, text the encoder refuses) is Other."""
	st = _WIN_WRITE_STATUS.get(getattr(e, "winerror", None) or 0)
	if st is not None:
		return st
	if isinstance(e, (FileNotFoundError, NotADirectoryError)):
		return WriteStatus.NotFound
	if isinstance(e, PermissionError):
		return WriteStatus.PermissionDenied
	if isinstance(e, IsADirectoryError):
		return WriteStatus.IsDirectory
	code = getattr(e, "errno", None)
	if code is not None and code in (errno.ENOSPC, getattr(errno, "EDQUOT", errno.ENOSPC)):
		return WriteStatus.DiskFull
	if code is not None and code == errno.EROFS:
		return WriteStatus.ReadOnly
	return WriteStatus.Other


# FILE: and the system's own message, as the other three say it. str() of an
# OSError adds [Errno N] and the file names as reprs, which doubles every
# backslash in a windows path.
def _failed(file, e: BaseException) -> WriteError:
	return WriteError(f"{file}: {getattr(e, 'strerror', None) or e}", _write_status_of(e))


def _save_text(path, text, want=_Expect.ANY, mode=0, seen=None):
	"""write_file_atomic for a save, which raises SaveFailed, or what want
	says."""
	try:
		_write_file_how(path, text, want, mode, seen)
	except WriteError as e:
		raise SaveFailed(str(e), e.status) from None


def _link_at(path) -> bool:
	"""A link at the path as given, which a create-only save refuses. The
	resolve follows a link to nowhere and finds nothing where it points
	(2026110312163207, and on Windows 2026110408432594)."""
	return os.path.islink(path)


def _after_create_check(path) -> None:
	"""Runs when a save's check finds nothing at the path, a create-only save's create check or another's changed check, so a test can make the file there as a racing save would."""


def _something_at(path) -> bool:
	try:
		return _link_at(path) or os.path.lexists(path)
	except (OSError, ValueError):
		return False


# The attribute bits a publish will not keep by itself - hidden and
# system on windows, nothing anywhere else. ReplaceFile's documented preserve
# list is creation time, short name, object id, DACLs, security attributes,
# encryption, compression and named streams, and the os.replace fallback keeps
# nothing at all. Read-only is handled separately: it has to come OFF first.
_CARRIED_ATTRS = 0x2 | 0x4   # FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM


def _carried_attrs(st):
	return getattr(st, "st_file_attributes", 0) & _CARRIED_ATTRS if os.name == "nt" else 0


@functools.cache
def _win32():
	# Built once. Each WinDLL and Structure makes a class, which is a reference
	# cycle, and a set per save piled up for the collector (2026101711273980).
	import ctypes

	class SecurityAttributes(ctypes.Structure):
		_fields_ = [("length", ctypes.c_ulong), ("descriptor", ctypes.c_void_p), ("inherit", ctypes.c_int)]

	# WinDLL exists only on windows, and mypy checks this file against the
	# POSIX stubs, where the name is simply absent.
	adv = ctypes.WinDLL("advapi32", use_last_error=True)  # type: ignore[attr-defined]
	k32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
	adv.GetFileSecurityW.restype = ctypes.c_int
	adv.GetFileSecurityW.argtypes = [ctypes.c_wchar_p, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong)]
	adv.SetFileSecurityW.restype = ctypes.c_int
	adv.SetFileSecurityW.argtypes = [ctypes.c_wchar_p, ctypes.c_ulong, ctypes.c_void_p]
	adv.GetSecurityDescriptorControl.restype = ctypes.c_int
	adv.GetSecurityDescriptorControl.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_ushort), ctypes.POINTER(ctypes.c_ulong)]
	adv.SetSecurityDescriptorControl.restype = ctypes.c_int
	adv.SetSecurityDescriptorControl.argtypes = [ctypes.c_void_p, ctypes.c_ushort, ctypes.c_ushort]
	k32.GetFileAttributesW.restype = ctypes.c_ulong
	k32.GetFileAttributesW.argtypes = [ctypes.c_wchar_p]
	k32.SetFileAttributesW.restype = ctypes.c_int
	k32.SetFileAttributesW.argtypes = [ctypes.c_wchar_p, ctypes.c_ulong]
	k32.CreateFileW.restype = ctypes.c_void_p
	k32.CreateFileW.argtypes = [ctypes.c_wchar_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_void_p]
	k32.CloseHandle.argtypes = [ctypes.c_void_p]
	k32.DeleteFileW.argtypes = [ctypes.c_wchar_p]
	k32.ReplaceFileW.restype = ctypes.c_int
	k32.ReplaceFileW.argtypes = [
		ctypes.c_wchar_p,
		ctypes.c_wchar_p,
		ctypes.c_wchar_p,
		ctypes.c_ulong,
		ctypes.c_void_p,
		ctypes.c_void_p,
	]
	return types.SimpleNamespace(adv=adv, k32=k32, SecurityAttributes=SecurityAttributes)


def _restore_attrs(target, bits):
	k32 = _win32().k32
	now = k32.GetFileAttributesW(str(target))
	if now != 0xFFFFFFFF:
		k32.SetFileAttributesW(str(target), now | bits)


def _create_like(src, tmp):
	# The exclusive create of a save's temp file over an existing file, on
	# windows. A plain create takes the directory's ACL, so the new text of a
	# private config sat where others could read it until the replace, and a
	# fallback move published that wider ACL. The temp is born with the file's
	# DACL instead. Best effort: when that cannot be read, the directory's it
	# is, as for a new file.
	import ctypes
	import msvcrt

	DACL_SECURITY_INFORMATION = 0x4
	SE_DACL_AUTO_INHERIT_REQ = 0x0100
	SE_DACL_AUTO_INHERITED = 0x0400
	GENERIC_WRITE = 0x40000000
	FILE_SHARE_ALL = 0x7
	CREATE_NEW = 1
	FILE_ATTRIBUTE_NORMAL = 0x80

	api = _win32()
	adv, k32 = api.adv, api.k32
	sd = None
	need = ctypes.c_ulong(0)
	adv.GetFileSecurityW(src, DACL_SECURITY_INFORMATION, None, 0, ctypes.byref(need))
	if need.value:
		# Rounded up to 8 bytes, since a security descriptor wants more than
		# byte alignment. A bytearray rather than a ctypes array, whose type
		# would be made again on each call.
		raw = bytearray(need.value + 7)
		sd = (ctypes.addressof(ctypes.c_char.from_buffer(raw)) + 7) & ~7
		if not adv.GetFileSecurityW(src, DACL_SECURITY_INFORMATION, sd, need.value, ctypes.byref(need)):
			sd = None
	sa = api.SecurityAttributes(ctypes.sizeof(api.SecurityAttributes), sd, 0)
	h = k32.CreateFileW(tmp, GENERIC_WRITE, FILE_SHARE_ALL, ctypes.byref(sa) if sd is not None else None, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, None)
	if h is None or h == ctypes.c_void_p(-1).value:
		# In errno's words, the way os.open said it.
		e = ctypes.WinError(ctypes.get_last_error())  # type: ignore[attr-defined]
		raise OSError(e.errno, os.strerror(e.errno), tmp, e.winerror)
	# A create takes the ACEs but drops the auto-inherited mark, and without it
	# a later change to the directory's ACL does not reach the file once a
	# fallback move makes the temp the config. Setting the same DACL again with
	# the request bit puts it back.
	if sd is not None:
		control = ctypes.c_ushort(0)
		revision = ctypes.c_ulong(0)
		if (
			adv.GetSecurityDescriptorControl(sd, ctypes.byref(control), ctypes.byref(revision))
			and control.value & SE_DACL_AUTO_INHERITED
			and adv.SetSecurityDescriptorControl(sd, SE_DACL_AUTO_INHERIT_REQ, SE_DACL_AUTO_INHERIT_REQ)
		):
			adv.SetFileSecurityW(tmp, DACL_SECURITY_INFORMATION, sd)
	try:
		return msvcrt.open_osfhandle(h, os.O_WRONLY | os.O_BINARY)  # type: ignore[attr-defined]
	except OSError:
		k32.CloseHandle(h)
		k32.DeleteFileW(tmp)
		raise


def _publish_file(tmp, target):
	# Move the finished temp file over the target. On windows that means
	# ReplaceFile rather than a rename: a rename publishes a brand-new file and
	# leaves the destination's ACLs, security attributes and named streams
	# behind, which ReplaceFile copies onto the replacement instead. What it
	# does not copy is the basic attributes - hidden and system - which the save
	# re-applies by hand. It needs the destination to exist, and it fails rather
	# than skip a merge it cannot do (no WRITE_DAC, say), so a create and any
	# failure fall back to os.replace. WRITE_THROUGH is asked for and documented
	# as unsupported by ReplaceFile, so durability rests on the file's own
	# fsync.
	#
	# A failure removes the temp file, except where nothing is left at the
	# target.
	if os.name == "nt":
		_windows_publish_file(tmp, target)
		return
	try:
		os.replace(tmp, target)
	except OSError:
		_remove_quietly(tmp)
		raise


# A scanner or an indexer that opens the fresh temp file blocks the replace and
# the rename both, for a moment, and one try made that a failed save.
_PUBLISH_TRIES = 5
_PUBLISH_PAUSE_MS = 50


def _tmp_base(name):
	raw = os.fsencode(name)
	cut = min(len(raw), _TMP_NAME_BYTES)
	while 0 < cut < len(raw) and (raw[cut] & 0xC0) == 0x80:
		cut -= 1
	return os.fsdecode(raw[:cut])


# How long a save waits for the others publishing the same file, how long a load does, and the pause between looks, in seconds. Windows only.
_SAVE_WAIT = 10
_LOAD_WAIT = 1
_LOCK_PAUSE = 0.005
_ERROR_ACCESS_DENIED = 5
_ERROR_SHARING_VIOLATION = 32


def _save_lock_name(target):
	# The file a save holds open while it publishes. Every binding uses this name. Windows drops a trailing dot or blank and takes what's after a `:` as a stream, so those come off, and each spelling of a file has the one lock.
	d, name = os.path.split(target)
	name = _tmp_base(name.split(":", 1)[0].rstrip(" ."))
	return os.path.join(d, f".{name}.tmplock")


def _hold_save_lock(target):
	# ReplaceFile moves the old file out before the new one goes in, so a save that makes a new file could publish in between, and the one with the file out then wrote over it, or lost to it (2026122121253805). So one save at a time publishes a file. The lock is a file nobody else can open, and windows removes it when the handle closes, a killed process's too. Taken once the temp file is written, which shows the folder takes files, so a refusal here is another save's lock. The handle to close, or None where the volume can't do this, and the save goes on without, as it did before there was a lock. POSIX needs none, since a rename never has the file out.
	if os.name != "nt":
		return None
	import ctypes

	GENERIC_WRITE = 0x40000000
	OPEN_ALWAYS = 4
	FILE_FLAG_DELETE_ON_CLOSE = 0x04000000
	# a link someone put there is opened itself, never what it points to
	FILE_FLAG_OPEN_REPARSE_POINT = 0x00200000
	k32 = _win32().k32
	lock = _save_lock_name(target)
	end = time.monotonic() + _SAVE_WAIT
	while True:
		h = k32.CreateFileW(lock, GENERIC_WRITE, 0, None, OPEN_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT, None)
		if h is not None and h != ctypes.c_void_p(-1).value:
			return h
		code = ctypes.get_last_error()  # type: ignore[attr-defined]
		if code not in (_ERROR_ACCESS_DENIED, _ERROR_SHARING_VIOLATION):
			return None
		if time.monotonic() >= end:
			raise PermissionError(errno.EACCES, f"another save still has it locked, at {lock}")
		time.sleep(_LOCK_PAUSE)


def _being_saved(path):
	# A save is publishing the file at path now. A lock file nobody holds, left by a power cut, opens, and isn't one. Not through open(), whose error doesn't say a sharing violation from any other refusal.
	import ctypes

	GENERIC_READ = 0x80000000
	FILE_SHARE_ALL = 0x7
	OPEN_EXISTING = 3
	try:
		lock = _save_lock_name(_resolve_target(path))
	except (OSError, ValueError):
		return False
	k32 = _win32().k32
	h = k32.CreateFileW(lock, GENERIC_READ, FILE_SHARE_ALL, None, OPEN_EXISTING, 0, None)
	if h is None or h == ctypes.c_void_p(-1).value:
		return ctypes.get_last_error() == _ERROR_SHARING_VIOLATION  # type: ignore[attr-defined]
	k32.CloseHandle(h)
	return False


def _open_to_load(path):
	# A save on windows has the file out of its path for a moment, and then the open finds nothing, or is refused. Neither is the answer while that save holds its lock, so wait for it and look again (2026122121253805). 2 looks with no lock held settle it, since the save can finish between a look and the one at its lock.
	if os.name != "nt":
		return open(path, "rb")
	end = time.monotonic() + _LOAD_WAIT
	quiet = 0
	while True:
		try:
			return open(path, "rb")
		except OSError:
			if time.monotonic() >= end:
				raise
			if _being_saved(path):
				quiet = 0
			else:
				quiet += 1
				if quiet == 2:
					raise
		if not quiet:
			time.sleep(_LOCK_PAUSE)


def _windows_publish_file(tmp, target):
	# ReplaceFile is given a backup name, because without one a failure between
	# its two moves deletes the old file (1176) or leaves it under a name nobody
	# is told (1177). With one, 1177 leaves it at the backup and nothing at the
	# target, so the old file is put back. If even that fails, neither file is
	# removed and the error says where they are.
	import time

	REPLACEFILE_WRITE_THROUGH = 0x1
	k32 = _win32().k32
	backup = _backup_name(tmp)
	moved_away = False
	tries = 0
	while True:
		if not moved_away and os.path.exists(target):
			# The save has gone through, so a backup that will not come off is
			# left rather than failing it.
			if k32.ReplaceFileW(target, tmp, backup, REPLACEFILE_WRITE_THROUGH, None, None):
				_remove_quietly(backup)
				return
			moved_away = not os.path.exists(target) and os.path.exists(backup)
		try:
			os.replace(tmp, target)
			if moved_away:
				_remove_quietly(backup)
			return
		except OSError as e:
			# Without its traceback, which holds this frame: kept whole, the
			# two are a cycle until the next collection.
			err = e.with_traceback(None)
		tries += 1
		if tries == _PUBLISH_TRIES:
			break
		time.sleep(_PUBLISH_PAUSE_MS / 1000)
	if os.path.exists(target) or (moved_away and _moved_back(backup, target)):
		_remove_quietly(tmp)
		raise err
	if moved_away:
		raise OSError(f"{err.strerror or err}; the old file is left at {backup} and the new text at {tmp}") from err
	raise OSError(f"{err.strerror or err}; the new text is left at {tmp}") from err


def _moved_back(backup, target):
	try:
		_publish_new_file(backup, target)
	except OSError:
		return False
	return True


def _backup_name(tmp):
	# The temp name with its `.tmp` swapped for `.bak`, so the two sit side by
	# side and are the same length. The last `.tmp` is the one the save added.
	d, name = os.path.split(tmp)
	at = name.rfind(".tmp")
	if at < 0:
		return tmp + ".bak"
	return os.path.join(d, name[:at] + ".bak" + name[at + 4 :])


def _remove_quietly(path):
	try:
		os.remove(path)
	except OSError:
		# Already gone, or not ours to remove.
		pass


def _publish_new_file(tmp, target):
	# The publish for a save that found nothing at the path, which must not
	# replace a file that turned up since. A hard link fails on anything at the
	# target, so the check and the publish are one step, and the temp name comes
	# off after. The save has gone through by then, so a temp name that will not
	# come off is left rather than failing it. A filesystem with no hard links
	# gets a check and a rename, which leaves only that short gap. On windows a
	# rename already refuses an existing target and needs no hard links.
	if os.name == "nt":
		os.rename(tmp, target)
		return
	try:
		os.link(tmp, target)
	except FileExistsError:
		raise FileExistsError("File exists") from None
	except OSError:
		try:
			os.lstat(target)
		except FileNotFoundError:
			# Any other answer isn't a free name, so no rename.
			os.rename(tmp, target)
			return
		raise FileExistsError("File exists") from None
	_remove_quietly(tmp)


def _sync_dir(d):
	# The rename is a directory change, and the fsync on the file only covered
	# the file: without this a power cut right after a save can lose the publish
	# and leave the old content. Best effort - windows has no directory fsync,
	# and a filesystem that refuses one is not a reason to fail a write that
	# already succeeded.
	try:
		fd = os.open(d, os.O_RDONLY)
	except OSError:
		return
	try:
		os.fsync(fd)
	except OSError:
		# A filesystem that refuses the fsync doesn't fail the save.
		pass
	finally:
		os.close(fd)


def _read_capped(f, limit):
	# At most `limit` bytes, in bounded pieces: f.read(n) allocates n bytes up
	# front, so a cap given as the type maximum failed on the allocation
	# instead of reading.
	chunks = []
	got = 0
	while got < limit:
		piece = f.read(min(limit - got, 1 << 20))
		if not piece:
			break
		chunks.append(piece)
		got += len(piece)
	return b"".join(chunks)


def _file_mtime(path: str | os.PathLike[str]) -> int | None:
	"""path's mtime in Unix seconds, or None when it can't be read or is before
	1970, which find_format would ignore anyway."""
	try:
		t = os.stat(path).st_mtime_ns // 1_000_000_000
	except (OSError, ValueError):
		return None
	return t if t >= 0 else None


def read_file(path: str | os.PathLike[str], max_bytes: int = 0) -> tuple[str | None, FileStatus]:
	"""The file tier's read half on its own: (text, FileStatus.Clean), or
	(None, status) saying why not - NotFound, or Unreadable for everything
	else (permissions, a directory, bad encoding, or a file past max_bytes;
	0 is no cap). load_file is this plus a parse. A consumer that needs the
	exact bytes it last saw - to tell its own save coming back as a change
	notification from somebody else's edit - or a bound on how much it will
	read before a parse, calls this and parses the text itself. A negative
	max_bytes is a ValueError."""
	_want_count("read_file", "max_bytes", max_bytes)
	# A path is a str or a PathLike, and fspath says so with a TypeError: open()
	# takes an int as a file descriptor, so read_file(0) read stdin and closed
	# it.
	path = os.fspath(path)
	try:
		with _open_to_load(path) as f:
			# One byte past the cap is read, so a file exactly at it passes and
			# one over is caught without trusting a length from stat.
			data = _read_capped(f, max_bytes + 1) if max_bytes > 0 else f.read()
	except FileNotFoundError:
		return None, FileStatus.NotFound
	except (OSError, ValueError):
		# ValueError is not decorative: a NUL in the path raises it rather
		# than an OSError, and this call promises a status, never a throw.
		return None, FileStatus.Unreadable
	if max_bytes > 0 and len(data) > max_bytes:
		return None, FileStatus.Unreadable
	try:
		return data.decode("utf-8"), FileStatus.Clean
	except UnicodeDecodeError:
		return None, FileStatus.Unreadable


class SchemaStatus(Enum):
	"""What read_named_schema() found. NotFound and Empty are
	read_schema_ref()'s answers; the rest say why a named schema was not
	read. New values go on the end; every binding numbers them in this order.

	Only Good is true, as with WriteStatus."""
	Good = 0           # the schema's text was read
	NotFound = 1       # no line names a schema
	Empty = 2          # a Schema line with nothing after the word
	Url = 3            # the line names a URL, which is not fetched
	NetworkPath = 4    # on windows, a path starting with two slashes or backslashes, or with \??\, which names a network share or a device
	FileNotFound = 5   # nothing at the path
	IsDirectory = 6    # the path names a directory
	NotRegular = 7     # something at the path that is not a regular file, such as a FIFO or a device
	TooLarge = 8       # a file over 16 MiB
	Unreadable = 9     # no permission, text that is not UTF-8, or another read error

	def __bool__(self) -> bool:
		return self is SchemaStatus.Good


class NamedSchema:
	"""What read_named_schema() gives back. text is the schema's text when
	status is Good, else empty. path is where the line points: the path
	resolved from the config file's directory, or the URL or network path as
	written; empty when no line names one. line is the Schema line's number,
	0 with none. message says why nothing was read, naming the path, and is
	empty for Good, NotFound and Empty."""

	__slots__ = ("status", "text", "path", "line", "message")

	def __init__(self, status: SchemaStatus, text: str = "", path: str = "", line: int = 0, message: str = "") -> None:
		self.status = status
		self.text = text
		self.path = path
		self.line = line
		self.message = message


# The most a Schema line's file may hold. A regular file can still read
# without end: the kernel's page map has size 0 and reads as hundreds of GiB.
_SCHEMA_LINE_MAX = 16 << 20


def read_named_schema(text: str, file: str) -> NamedSchema:
	"""The schema a config file names on its Schema line, read the way
	`check` reads it. text is the config's text and file its path, which only
	says where a relative path starts: the config file's directory, or the
	working directory when file has none, such as "-" for stdin. A URL is not
	fetched, and on windows neither is a network share or a device path. Only
	a regular file is read, and none over 16 MiB, so a line in a file someone
	else wrote cannot make a program wait on a FIFO or read a device until
	memory runs out."""
	r = read_schema_ref(text)
	out = NamedSchema(SchemaStatus.NotFound, line=r.line)
	if r.status is Status.Empty:
		out.status = SchemaStatus.Empty
		return out
	if r.status is not Status.Good:
		return out
	named = r.value
	if "://" in named:
		out.status = SchemaStatus.Url
		out.message = f"{named}: a schema named by URL is not fetched"
		out.path = named
		return out
	# Two separators, or the NT prefix, name a share or a device on windows,
	# and a line in a file someone else wrote must not reach another host.
	if os.name == "nt" and len(named) >= 2 and ((named[0] in "/\\" and named[1] in "/\\") or named.startswith("\\??\\")):
		out.status = SchemaStatus.NetworkPath
		out.message = f"{named}: a Schema line can't name a network or device path"
		out.path = named
		return out
	c = named[0]
	if c == "/" or (os.name == "nt" and (c == "\\" or (len(named) >= 2 and named[1] == ":" and c.isascii() and c.isalpha()))):
		out.path = named
	else:
		start = _file_name_start(file)
		out.path = file[:start] + named if start else "./" + named
	out.status, out.text, out.message = _read_schema_file(out.path)
	return out


def _read_schema_file(path: str) -> tuple[SchemaStatus, str, str]:
	"""read_named_schema()'s read: only a regular file, and no more of it than
	_SCHEMA_LINE_MAX. The status, the text, and why there is none."""
	if _not_a_disk_file(path):
		return SchemaStatus.NotRegular, "", f"{path}: not a regular file"

	def regular(st: os.stat_result) -> tuple[SchemaStatus, str, str] | None:
		if stat.S_ISDIR(st.st_mode):
			return SchemaStatus.IsDirectory, "", f"{path}: Is a directory"
		if not stat.S_ISREG(st.st_mode):
			return SchemaStatus.NotRegular, "", f"{path}: not a regular file"
		return None

	try:
		# Asked before the open too, since opening a FIFO waits for a writer.
		bad = regular(os.stat(path))
		if bad:
			return bad
		# The path can turn into a FIFO between the stat and the open, so on
		# POSIX the open does not wait, and the flag comes straight back off:
		# only the open waits, and the fstat refuses a FIFO before any read.
		no_wait = getattr(os, "O_NONBLOCK", 0)
		# codeql[py/file-not-closed] the with just below owns the descriptor and closes it
		fd = os.open(path, os.O_RDONLY | getattr(os, "O_BINARY", 0) | no_wait)
		# Unbuffered fixed reads, since the page map refuses one that is not a
		# multiple of 8. One read past the cap is what tells a file at it from
		# one over it.
		with open(fd, "rb", buffering=0) as f:
			if no_wait:
				os.set_blocking(fd, True)
			bad = regular(os.fstat(f.fileno()))
			if bad:
				return bad
			data = bytearray()
			while chunk := f.read(1 << 16):
				data += chunk
				if len(data) > _SCHEMA_LINE_MAX:
					return SchemaStatus.TooLarge, "", f"{path}: too large for a schema, which can't be over 16 MiB"
	except FileNotFoundError as e:
		return SchemaStatus.FileNotFound, "", f"{path}: {e.strerror or e}"
	except ValueError as e:
		# A NUL in the path raises this rather than an OSError.
		return SchemaStatus.Unreadable, "", f"{path}: {e}"
	except OSError as e:
		return SchemaStatus.Unreadable, "", f"{path}: {e.strerror or e}"
	try:
		return SchemaStatus.Good, data.decode("utf-8"), ""
	except UnicodeDecodeError:
		return SchemaStatus.Unreadable, "", f"{path}: stream did not contain valid UTF-8"


def _not_a_disk_file(path):
	# Something is at the path and is not a disk file: a windows device name.
	# POSIX has no such thing at a path, so this answers False there. os.stat
	# reports a device it can open, which covers CON and NUL, but a reserved
	# name with no device behind it - COM1 on a box with no serial port - is not
	# there to stat, and a save must still refuse it rather than leave the
	# answer to the publish. A reserved name resolves into the device namespace
	# from whatever directory it is typed in, and the full path is where that
	# shows: abspath goes through GetFullPathName, so `\\.\COM1` against a drive
	# path for an ordinary name.
	if sys.platform != "win32":
		return False
	try:
		st = os.stat(path)
	except (OSError, ValueError):
		try:
			full = os.path.abspath(path)
		except (OSError, ValueError):
			return False
		# A drive after the prefix is a volume path to a file that is not
		# there yet, which a create has to be let through (20260926 item 8).
		drive = len(full) >= 6 and full[4].isascii() and full[4].isalpha() and full[5] == ":"
		return full.startswith("\\\\.\\") and not drive
	return not stat.S_ISREG(st.st_mode) and not stat.S_ISDIR(st.st_mode)


def write_file_atomic(file: str | os.PathLike[str], data: str) -> None:
	"""The file tier's write mechanism, also what the CLI's --write uses: a
	temp file in the same dir, then a rename over the target, so an
	interrupted write can never truncate the config it rewrites. Raises
	WriteError, whose status says why, as the saves raise: a returned message
	would let the call on a line of its own report success."""
	_write_file_how(file, data, _Expect.ANY, 0)


def _write_file_how(file, data, want, mode, seen=None):
	"""write_file_atomic, plus what may be at the path, SaveOptions' mode, and
	what the save's changed check went by, when it made one."""
	# The data is synced before the rename so a crash cannot publish an empty
	# file.
	#
	# A rename publishes a new inode, so the target is resolved through symlinks
	# first (otherwise a linked-in config gets replaced by a regular file and the
	# real one is left stale) and the original's mode is copied onto the temp file
	# (otherwise a 600 config comes back at whatever the umask allows). Other hard
	# links to the old inode cannot survive a rename and keep the old content.
	# A NUL in the path raises ValueError rather than OSError, and this call
	# promises a WriteError, never anything else. POSIX raises it here, at the
	# resolve; windows resolves such a path happily and raises at the first call
	# that touches the filesystem instead, so every one of them below has to
	# have the same guard.
	file = os.fspath(file)   # an int is a TypeError here, not a descriptor (see read_file)
	# A path that names a directory rather than a file: it ends in a separator,
	# or its last component is `.` or `..`. The OS refuses to open such a path as
	# a regular file, but a path cleanup drops the trailing separator first, so a
	# save through `f/.` used to rewrite `f` in some bindings.
	if _names_a_directory(file):
		raise WriteError(f"{file}: is a directory", WriteStatus.IsDirectory)
	try:
		target = _resolve_target(file)
	except (OSError, ValueError) as e:
		raise _failed(file, e) from None
	d = os.path.dirname(target)
	if d == "":
		d = "."
	base = os.path.basename(target)
	if base == "":
		base = target
	# At most the first 64 bytes of the name, cut where a character starts, so the
	# temp's own length is fixed. Keeping the whole name put the temp over the
	# filesystem's 255 bytes at a target name in the low 240s - and the exact
	# cut-off moved with the width of the process id, so the same file saved on one
	# machine and failed on another. Bytes, not characters: 64 characters of four
	# bytes each put it back over. A truncated name can collide; the exclusive
	# create and the eight attempts already answer that.
	# A cut that backs off to nothing leaves nothing, as in the other three: the
	# empty-name fallback above is for a name that was never there.
	base = _tmp_base(base)
	# Exclusive create: the name is predictable, so anything already sitting
	# there - including a symlink someone else planted - must make this fail
	# rather than be written through. Retry past a stale collision, then give
	# up; refusing to write beats writing somewhere unintended.
	# A file that already exists keeps its own mode, so its temp is born private
	# and the real mode goes on below - the copy is never briefly readable to
	# anyone the original was not. A file that does not exist yet has no mode to
	# preserve, so it takes the one an ordinary create would: 0666 narrowed by
	# the umask, like every other file the user's tools produce, unless the
	# caller gave one.
	try:
		existing = os.stat(target)
	except (OSError, ValueError):
		existing = None
	if want is _Expect.NOTHING and (existing is not None or _link_at(file) or os.path.lexists(target)):
		raise SaveExists(file)
	mode &= 0o777
	# Only a regular file is replaced. A rename over a FIFO or a device node
	# swaps it for a regular file at exit 0. Save outcomes in design.md is the
	# rule for what a save does with each thing it can find at the path.
	if existing is not None and not stat.S_ISREG(existing.st_mode):
		if stat.S_ISDIR(existing.st_mode):
			raise WriteError(f"{file}: is a directory", WriteStatus.IsDirectory)
		raise WriteError(f"{file}: not a regular file", WriteStatus.NotRegular)
	# os.stat cannot see a reserved name with no device behind it.
	if _not_a_disk_file(target):
		raise WriteError(f"{file}: not a regular file", WriteStatus.NotRegular)
	if want is _Expect.NO_FILE and existing is not None:
		raise SaveChanged(file)
	# Windows: a read-only file cannot be replaced, and a read-only temp cannot
	# be removed after a failure, so the attribute comes off the target for the
	# publish and goes back on the new file after it - the same outcome as
	# POSIX, where the rename never needed the file writable.
	read_only = os.name == "nt" and existing is not None and not existing.st_mode & stat.S_IWRITE
	# Hidden and system ride back the same way: ReplaceFile's documented preserve
	# list does not include the basic attributes, and the os.replace fallback
	# keeps nothing, so a hidden config came back visible.
	carried = _carried_attrs(existing) if existing is not None else 0
	born = 0o600 if existing is not None or mode else 0o666
	f = None
	tmp = ""
	last: OSError | ValueError | None = None
	for attempt in range(8):
		tmp = os.path.join(d, f".{base}.tmp{os.getpid()}.{attempt}")
		try:
			if os.name == "nt" and existing is not None:
				fd = _create_like(target, tmp)
			else:
				# codeql[py/overly-permissive-file] a new file gets 0o666 less the umask, as open() would give it
				fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0), born)
			# fdopen puts a windows fd in binary mode as well, so no LF becomes CRLF.
			f = os.fdopen(fd, "w", encoding="utf-8", newline="")
			break
		except (OSError, ValueError) as e:
			last = e.with_traceback(None)  # as err in _windows_publish_file
	if f is None:
		raise WriteError(f"{file}: can't create a temporary file: {(getattr(last, 'strerror', None) or last) if last is not None else ''}",
			_write_status_of(last) if last is not None else WriteStatus.Other)
	try:
		try:
			f.write(data)
			f.flush()
			os.fsync(f.fileno())
			# On the handle, so umask cannot narrow it the way it narrows a
			# create mode, and after the data, because a write by anyone but
			# root clears setuid/setgid. Best effort: a filesystem that cannot
			# store the mode is not a reason to fail a write that otherwise
			# succeeded. The whole mode goes, setuid/setgid/sticky included, as
			# an editor's rewrite would keep it. The mode is a POSIX concept -
			# on windows the destination's attributes come across in the publish
			# step instead, and a 3.13 fchmod there would only touch the
			# read-only bit the publish handles itself.
			if existing is not None and os.name != "nt" and hasattr(os, "fchmod"):
				try:
					# The group first, because a chown clears setuid/setgid on
					# most systems. Best effort like the mode: a caller who is
					# not in the old group keeps its own, which is what it had
					# before this. The owner is not copied - see the file tier
					# in spec.md.
					if hasattr(os, "fchown"):
						try:
							os.fchown(f.fileno(), -1, existing.st_gid)
						except OSError:
							# Best effort, as above.
							pass
					os.fchmod(f.fileno(), stat.S_IMODE(existing.st_mode))
				except OSError:
					# Best effort, as above.
					pass
			if existing is None and mode and os.name != "nt" and hasattr(os, "fchmod"):
				try:
					os.fchmod(f.fileno(), mode)
				except OSError:
					# Best effort, and the temp was born private.
					pass
		finally:
			f.close()
	# ValueError alongside: text the encoder refuses (a lone surrogate) raises
	# one from write(), and it is a failed save like any other - the same
	# message shape, and no temp file left behind.
	except (OSError, ValueError) as e:
		_remove_quietly(tmp)
		raise _failed(file, e) from None
	lock = None
	try:
		try:
			lock = _hold_save_lock(target)
		except OSError as e:
			_remove_quietly(tmp)
			raise _failed(file, e) from None
		# The wait for the lock can be long, and the save it waited for put its own text there, so the changed check is made again under the lock.
		if os.name == "nt" and seen is not None and seen.expects(file) is None:
			_remove_quietly(tmp)
			raise SaveChanged(file)
		if read_only:
			_set_read_only(target, False)
		try:
			# Nothing was at the path when the save started, so nothing that turns up before the publish is written over. A failed replace decides for itself whether the temp file can go, since on windows it may be all that is left.
			if existing is None:
				_publish_new_file(tmp, target)
			else:
				_publish_file(tmp, target)
		except OSError as e:
			if carried:
				_restore_attrs(target, carried)
			if read_only:
				_set_read_only(target, True)
			if existing is None:
				_remove_quietly(tmp)
			if want is _Expect.NOTHING and isinstance(e, FileExistsError):
				raise SaveExists(file) from None
			if want is _Expect.NO_FILE and isinstance(e, FileExistsError):
				raise SaveChanged(file) from None
			raise _failed(file, e) from None
		if carried:
			_restore_attrs(target, carried)
		if read_only:
			_set_read_only(target, True)
	finally:
		if lock is not None:
			_win32().k32.CloseHandle(lock)
	_sync_dir(d)


class UpgradeError(Exception):
	"""Why upgrade_file() or write_backup() wrote nothing, or not all of it.
	One subclass per case, so a caller can tell them apart with `except`."""


class UpgradeNotFound(UpgradeError):
	"""Nothing at the path."""
	path: str

	def __init__(self, path: str):
		self.path = path
		super().__init__(f"{path}: no such file")


class UpgradeAmbiguous(UpgradeError):
	"""The file does not say which rules it was written for, and some of it
	reads two ways (Upgrade.ambiguous); from_ settles it. Or a comma sits
	inside a backtick, paren, bracket or brace pair, which 2.x split there,
	and only a look settles that."""
	path: str
	count: int

	def __init__(self, path: str, count: int):
		self.path = path
		self.count = count
		super().__init__(f"{path}: {count} value(s) read one way under 2.x and another under these rules, and the file doesn't say which it was written for, or have a comma inside a backtick, paren, bracket or brace pair; nothing written")


class UpgradeBackupTaken(UpgradeError):
	"""Something is already at the backup's name. It is never written over."""
	name: str

	def __init__(self, name: str):
		self.name = name
		super().__init__(f"{name}: already exists; the original would be kept there, so nothing was written")


class UpgradeErrorsLeft(UpgradeError):
	"""With from_, the fresh text would still have an error on these lines
	of the input, or a line the old format refused opens or closes a raw
	block it didn't (Upgrade.errors_left)."""
	path: str
	lines: list[int]

	def __init__(self, path: str, lines: list[int]):
		self.path = path
		self.lines = lines
		super().__init__(f"{path}: line(s) {', '.join(str(n) for n in lines)} would still have an error once converted from 2.x; nothing written")


class UpgradeBadFrom(UpgradeError):
	"""from_ names no format known_format() takes (Upgrade.bad_from)."""
	path: str
	from_: str

	def __init__(self, path: str, from_: str):
		self.path = path
		self.from_ = from_
		shown = _one_line_in(from_, "'", "'")
		super().__init__(f"{path}: no format has the name {shown} given as from; nothing written")


class UpgradeFailed(UpgradeError):
	"""A read or write failed; the message is what was reported, and status
	says why."""
	status: WriteStatus

	def __init__(self, message: str, status: WriteStatus):
		self.status = status
		super().__init__(message)


def backup_file_name(file: str, format: int) -> str:
	"""The name a config file's backup gets:
	`NAME_backup_YYYYmmDD-HHMMSS_format-vN.EXT`, in local time, with N the
	format the file was written for. The tag goes before the last dot of the
	file name, or on the end when it has none, and a leading dot is part of
	the name. SHCL_TEST_CLOCK stands in for the clock, as in a setter's
	note. A negative format is a ValueError."""
	_want_count("backup_file_name", "format", format)
	stamp = "".join("-" if c == " " else c for c in _clock_now()[0] if c not in "-:")
	tag = f"_backup_{stamp}_format-v{format}"
	start = _file_name_start(file)
	dot = file.rfind(".", start)
	if dot > start:
		return file[:dot] + tag + file[dot:]
	return file + tag


def _file_name_start(file):
	"""Where the file name starts in a path: after the last separator, or on
	windows after a drive with no separator (C:cfg.shcl). A backslash is a
	separator only on windows."""
	start = file.rfind("/") + 1
	if os.name != "nt":
		return start
	start = max(start, file.rfind("\\") + 1)
	if start == 0 and len(file) >= 2 and file[1] == ":" and file[0].isascii() and file[0].isalpha():
		start = 2
	return start


def write_backup(file: str, text: str, format: int) -> str:
	"""Keep `text`, the bytes last read from `file`, under backup_file_name(),
	before something replaces them. The create is exclusive, so an earlier
	backup or anything else at the name is never written over, and the copy is
	synced before this returns. It is born private, then given the original's
	group and mode (on windows its DACL), so a private config never has a
	readable copy. Returns the backup's name; raises UpgradeBackupTaken or
	UpgradeFailed. A file that isn't there raises UpgradeNotFound, and a
	directory or a FIFO UpgradeFailed, as from upgrade_file(). A negative
	format is a ValueError."""
	_want_count("write_backup", "format", format)
	name = backup_file_name(file, format)
	_check_kept_file(file)
	try:
		fd = _create_backup(file, name)
	except FileExistsError:
		raise UpgradeBackupTaken(name) from None
	except (OSError, ValueError) as e:
		raise UpgradeFailed(f"{name}: {getattr(e, 'strerror', None) or e}", _write_status_of(e)) from None
	try:
		with os.fdopen(fd, "wb") as fh:
			fh.write(text.encode("utf-8"))
			# Out before the mode goes on, since a write clears setuid/setgid.
			fh.flush()
			# The group first, since a chown clears setuid/setgid. Best effort,
			# the way the save keeps both. The mode is POSIX only: a 3.13 fchmod
			# on windows would set the read-only bit, and a failed write could
			# not remove the copy.
			if os.name != "nt" and hasattr(os, "fchmod"):
				try:
					st = os.stat(file)
					if hasattr(os, "fchown"):
						try:
							os.fchown(fh.fileno(), -1, st.st_gid)
						except OSError:
							# Best effort, as above.
							pass
					os.fchmod(fh.fileno(), stat.S_IMODE(st.st_mode))
				except (OSError, ValueError):
					# Best effort, as above.
					pass
			os.fsync(fh.fileno())
	# ValueError alongside: a lone surrogate in the text fails the encode.
	except (OSError, ValueError) as e:
		_remove_quietly(name)
		raise UpgradeFailed(f"{name}: {getattr(e, 'strerror', None) or e}", _write_status_of(e)) from None
	return name


def _check_kept_file(path):
	"""The file write_backup() or upgrade_file() keeps is there and is a
	regular file. A FIFO or a device would block the read or be replaced by a
	file, and text passed where the file goes got a backup named after it
	(2026101807501110). Any other failure is left to the read or the create,
	whose path shares every folder with this one."""
	try:
		st = os.stat(path)
	except FileNotFoundError:
		raise UpgradeNotFound(path) from None
	except (OSError, ValueError):
		return
	if not stat.S_ISREG(st.st_mode):
		raise UpgradeFailed(f"{path}: not a regular file",
			WriteStatus.IsDirectory if stat.S_ISDIR(st.st_mode) else WriteStatus.NotRegular)


def _create_backup(file, name):
	# The exclusive create, born private. On windows a new file takes the
	# directory's ACL, so the backup is born with the original's DACL instead
	# (_create_like).
	if os.name != "nt":
		return os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0), 0o600)
	# A NUL would end the name early there, where os.open refuses it.
	if "\0" in name:
		raise ValueError("embedded null character in path")
	return _create_like(file, name)


def upgrade_file(path: str | os.PathLike[str], from_: str | None, banner: bool) -> Upgrade:
	"""upgrade() on a file, for a program to call when it starts, before its
	load. A file that needs it is kept under backup_file_name() by
	write_backup(), then the fresh text replaces it through
	write_file_atomic(), so the path always holds one or the other. A file
	upgrade() finds current is not written at all, and also neither is one
	that changed after it was read, that reads two ways, or that errors_left
	says would still have an error. Opt-in on purpose: a program that keeps
	its own backups has no need of it. On success backup names the copy when
	one was made, and text is what the path now holds.
	Raises an UpgradeError subclass for what it could not do."""
	path = os.fspath(path)   # an int is a TypeError here, not a descriptor (see read_file)
	if from_ is not None and not known_format(from_):
		raise UpgradeBadFrom(path, from_)
	_check_kept_file(path)
	# Not read_file, whose one status for every failure would hide the
	# system's reason (2026101514324707).
	try:
		with open(path, "rb") as f:
			data = f.read()
	except FileNotFoundError:
		raise UpgradeNotFound(path) from None
	except (OSError, ValueError) as e:
		raise UpgradeFailed(f"{path}: {getattr(e, 'strerror', None) or e}", _write_status_of(e)) from None
	try:
		text = data.decode("utf-8")
	except UnicodeDecodeError:
		raise UpgradeFailed(f"{path}: can't be read as UTF-8 text", WriteStatus.Unreadable) from None
	up = upgrade_dated(text, _file_mtime(path), from_, banner)
	if up.current:
		return up
	if up.ambiguous != 0:
		raise UpgradeAmbiguous(path, up.ambiguous)
	if up.errors_left:
		raise UpgradeErrorsLeft(path, up.errors_left)
	raw = text.encode("utf-8")

	def same():
		try:
			return _read_regular(path) == raw
		except (OSError, ValueError):
			return False

	if not same():
		raise UpgradeFailed(f"{path}: changed since it was read; nothing written", WriteStatus.Other)
	up.backup = write_backup(path, text, up.format)
	try:
		write_file_atomic(path, up.text)
	except WriteError as e:
		# With the original still in place the backup would only stand in the
		# way of the next run. A replace that fails part way on windows can
		# leave nothing at the path, and then the backup is all there is.
		if same():
			_remove_quietly(up.backup)
			raise UpgradeFailed(str(e), e.status) from None
		raise UpgradeFailed(f"{e}; the original is {up.backup}", e.status) from None
	return up


def _names_a_directory(path):
	last = path.replace("\\", "/").rsplit("/", 1)[-1] if os.name == "nt" else path.rsplit("/", 1)[-1]
	return bool(path) and (path[-1] in ("/", "\\" if os.name == "nt" else "/") or last in (".", ".."))


def _resolve_target(file):
	"""The path a save actually rewrites. A symlink is followed so the write goes
	through it; realpath does that but only a path that exists resolves whole,
	so a dangling link is walked by hand and the file is created where it
	points. A path that is no link at all is a plain create at the path as
	given. A link cycle is an error (raised as OSError, the caller reports it):
	silently creating a regular file in its place would be the exact
	replacement the symlink walk exists to avoid."""
	# exists() is False on a NUL, a dangling link and a cycle alike; the calls
	# below raise on the NUL, so the caller sees the same ValueError as before.
	if os.path.exists(file):
		return os.path.realpath(file)
	p = file
	for _ in range(40):
		try:
			nxt = os.readlink(p)
		except OSError:
			break
		# A link whose text ends in a separator, `.` or `..` can only reach a
		# directory, and the kernel refuses to create a file through it.
		if _names_a_directory(nxt):
			raise IsADirectoryError("is a directory")
		if os.path.isabs(nxt):
			p = nxt
		else:
			p = os.path.join(os.path.dirname(p) or ".", nxt)
	if os.path.islink(p):
		raise OSError("too many levels of symbolic links")
	return p


def _set_read_only(path, on):
	# Windows only: the read-only attribute is the one mode bit chmod sees.
	try:
		mode = os.stat(path).st_mode
		os.chmod(path, (mode & ~stat.S_IWRITE) if on else (mode | stat.S_IWRITE))
	except OSError:
		# A mode that won't change leaves the file as it was.
		pass


def _disavowed_names(schema, pick):
	"""Leaf names of the schema entries `pick` accepts, top-level fields and
	every fragment's fields alike. Read through the built schema, so the names
	are the ones validation will use (escapes resolved) and an entry whose key
	faulted disavows nothing."""
	sdef, _ = _build_schema(schema)
	names = []
	lists = [sdef.cons] + list(sdef.frags.values())
	for cons in lists:
		for c in cons:
			if not pick(c) or not c.segs:
				continue
			# Name wildcard: no single leaf name to disavow.
			seg = c.segs[-1]
			if not seg.star:
				names.append(seg.name)
	return names


def _h002_head(name):
	"""The single H002 wording site: the merge hint and the schema suppressor
	both come here, same discipline as _h001_head."""
	return f"merged with '{_diag_name(name)}' at "


def suppress_declared_reopens(schema: Document, diags: list[Diagnostic]) -> None:
	"""Drop the H002 hints a schema disavows: a section whose entry declares
	`reopen: true` is MEANT to be written in parts, so the merge hint is
	structurally a false positive there. Matching is by leaf name, same as the
	H001 suppressor, and it errs toward quiet, for a hint. Used by
	`check --schema` and load_and_validate; call it wherever doc diagnostics
	and a schema meet. Mutates diags in place."""
	names = _disavowed_names(schema, lambda c: c.reopen)
	if not names:
		return
	heads = [_h002_head(n) for n in names]
	kept = []
	for d in diags:
		if d.code == "H002" and any(d.message.startswith(h) for h in heads):
			continue
		kept.append(d)
	diags[:] = kept


# What the writer always quotes, besides whitespace: the characters that
# open, quote, split or escape a piece.
_QUOTE_CHARS = frozenset("#\"'`:,()[]\u25c9")


def _needs_quotes(t):
	"""Quoting for a value, list item or array element (value-syntax.md,
	Canonical output): bare only when the text has no whitespace, none of the
	characters that open, split or escape a piece, and needs no escape. The
	reader takes spaces and an inner colon or comma bare, as in `2:30PM` or
	`rw,noatime`, but the writer quotes them so nobody has to know that."""
	# isdisjoint iterates the text in C and stops at the first hit; the generator
	# it replaced made one Python call per character of every element emitted.
	return (
		not t
		or not _QUOTE_CHARS.isdisjoint(t)
		or not _WHITE_SPACE.isdisjoint(t)
		or _has_invisible(t)
		or _fence_open(t) is not None
	)


def _emit_element(e):
	"""A value, list item or array element as written: bare when it can be,
	else in the author's quote kind when the text allows it, else the quotes
	the writer picks. Quotes are never dropped, a quoted number included, since
	quoting it is how a file says it is text. A backtick value stays in
	backticks whatever it holds."""
	t = e.text
	mark = e.mark
	if mark is _Mark.BACKTICK and _backtick_holds(t):
		return "`" + t + "`"
	if mark is _Mark.BARE and not _needs_quotes(t):
		return t
	if mark is _Mark.SINGLE and "'" not in t:
		return _quote_with(t, "'")
	if mark is _Mark.DOUBLE and '"' not in t:
		return _quote_with(t, '"')
	return _quote_text(t)


def _emit_scalar(e):
	"""A value or `- ` item as written. The same as an array element, but a
	bare thousands number stays bare: there is no bracket for its comma to
	split, and in quotes Loose would read it as a number (spec.md)."""
	if not e.quoted and _thousands_number(e.text) is not None:
		return e.text
	return _emit_element(e)


def _backtick_holds(t):
	"""Whether text can be a backtick value: no backtick, which would end it,
	and nothing the writer would have to escape, since a backtick value has no
	escapes."""
	return "`" not in t and "\n" not in t and "\r" not in t and not _has_invisible(t)


def _new_element(text):
	"""An element no source wrote. It counts as quoted when canonical output will
	quote it, so the read's quoted flag gives the same answer before a save as
	after one."""
	return _Element(text, _writer_mark(text))


def _writer_mark(t):
	"""How the writer marks text it quotes itself: bare when it can be, else in
	the quotes it picks."""
	if not _needs_quotes(t):
		return _Mark.BARE
	return _Mark.SINGLE if _picks_single(t) else _Mark.DOUBLE


def _new_scalar(text):
	"""A value no source wrote, quoted the way _emit_scalar writes it."""
	if _thousands_number(text) is not None:
		return _Element(text, _Mark.BARE)
	return _new_element(text)


def _picks_single(t):
	"""The quotes the writer picks: double, or single when the text has a `"`
	and no `'`. A backslash plays no part."""
	return '"' in t and "'" not in t


def _quote_text(t):
	"""Quote a logical string so the tokenizer reads it back as the same
	string, in the quotes the writer picks."""
	return _quote_with(t, "'" if _picks_single(t) else '"')


def _quote_with(t, q):
	"""The text in quote q, with every character a reader could not see or
	that would end the piece written as an escape: a line break, a carriage
	return or the pair of them, a tab, the other controls on the list by
	name, a hidden character by code point, a real escape mark, and q
	itself."""
	m = _ESCAPE_MARK
	# Nearly every quoted string needs none of that, and the walk below is a
	# Python call per character.
	if q not in t and m not in t and "\t" not in t and "\n" not in t and not _has_invisible(t):
		return q + t + q
	out = [q]
	i = 0
	n = len(t)
	while i < n:
		c = t[i]
		if c == "\r" and i + 1 < n and t[i + 1] == "\n":
			out.append(f"{m}CRLF{m}")
			i += 2
			continue
		if c in (q, m, "\t", "\n") or (c in _INVISIBLE and _invisible_at(t, i)):
			out.append(_escape_of(c))
		else:
			out.append(c)
		i += 1
	out.append(q)
	return "".join(out)


# ---------------------------------------------------------------------------
# The write side's one rule: what is written has to read back
# ---------------------------------------------------------------------------
#
# A setter builds its text through the emitter and reads it back with the
# tokenizer before the document is touched. If the read does not give the value
# it was handed, the write is refused and nothing changes. No setter decides for
# itself what a quote, a `#`, a comma or a carriage return means: twelve review
# items were one setter's private rule disagreeing with the parser's. The typed
# setters keep their own render-and-parse-back on top, since a float or a
# datetime has to read back as that type and not merely as the same text.


def _encodable(text):
	"""True when the text has a UTF-8 spelling. A Python string can hold a
	lone surrogate, which has none, so a document holding one fails its save.
	The read-back checks refuse such text, as Go's refuse bytes that are not
	UTF-8, so a setter never puts one in. A parse still keeps one (see
	tokenize_value)."""
	try:
		text.encode("utf-8")
	except UnicodeEncodeError:
		return False
	return True


def _emit_array(els):
	"""An array the way _emit_line writes it: `[a, b]`, and `[]` for none."""
	return "[" + ", ".join(_emit_element(e) for e in els) + "]"


def _emit_value_text(v):
	"""The value half of a binding line, the way _emit_line writes it, or None
	for a value with no one-line form."""
	if v.kind == "cell":
		return _emit_scalar(v.els[0])
	if v.kind == "array":
		return _emit_array(v.els)
	return None


def _emit_fence_line(v):
	"""The opening fence line of a raw block: the fence run, then the info
	string behind a space when it would otherwise extend the run."""
	out = v.fence_char * v.fence_len
	if v.info:
		if v.info[0] == v.fence_char:
			out += " "
		out += v.info
	return out


def _value_half(text, tok):
	# Scan text as a line's value half, behind the colon a field line puts
	# there. Returns the line the token spans index into.
	tokenize_value(":" + text, 1, Rules.Current, tok)
	return tok.src


def _value_reads_back(v):
	"""True when a value comes back off the page as itself."""
	if v.kind == "empty":
		return True
	if v.kind == "cell" or v.kind == "array":
		text = _emit_value_text(v)
		if "\n" in text or not _encodable(text):
			return False
		tok = Tokens()
		s = _value_half(text, tok)
		if (tok.comment is not None
				or (tok.array is not None) != (v.kind == "array")
				or _array_fault(tok) is not None
				or _value_fault(tok, s) is not None):
			return False
		# Compared against the pieces rather than against a rebuilt value: a
		# bulk write runs this per set, and the text is right there.
		back = [p for p in tok.elements if p.quote is not Quote.None_ or p.end > p.start]
		if len(back) != len(v.els):
			return False
		return all(_piece_is(p, tok.src, e.text) for p, e in zip(back, v.els))
	# A body line ending in a carriage return loses it to the load's line-end
	# trim, and one spelling the closing fence would end the block early.
	return _fence_reads_back(v) and _encodable(v.content) and all(
		not ln.endswith("\r") and not _is_fence_close(ln, v.fence_char, v.fence_len)
		for ln in v.content.split("\n")
	)


def _fence_reads_back(v):
	"""True when a raw block's opening fence line, its info string with it,
	comes back off the page as itself."""
	line = _emit_fence_line(v)
	if "\n" in line or not _encodable(line):
		return False
	tok = Tokens()
	tokenize_value(line, 0, Rules.Current, tok)
	return _fence_open(tok.src[tok.value[0]:tok.value[1]].decode("utf-8", "surrogatepass")) == (v.fence_char, v.fence_len, v.info)


def _value_encodable(v):
	"""True when every text a value holds has a UTF-8 spelling, so a refusal
	can say NotUtf8 rather than blame the value's form."""
	if v.kind == "raw":
		return _encodable(v.info) and _encodable(v.content)
	return all(_encodable(e.text) for e in v.els)


def _name_reads_back(name):
	"""True when a field name comes back off a line as itself."""
	text = _escape_name(name)
	if "\n" in text or not _encodable(text):
		return False
	tok = Tokens()
	tokenize(text, ":", False, Rules.Current, tok)
	return (
		tok.fault is None
		and len(tok.segments) == 1
		and tok.segments[0].selector is None
		and _piece_is(tok.segments[0].name, tok.src, name)
	)


def _comment_line(text):
	"""The comment line this text is written as, or None when it has no
	spelling. A `#` is added when the text has none. The load trims every
	line's end, so the trimmed text is what gets written; text holding a line
	break is refused rather than cut down to its first line."""
	if "\n" in text:
		return None
	t = _trim_wsp_end(text)
	if t.startswith("#"):
		line = t
	elif not t:
		line = "#"
	else:
		line = "# " + t
	if not _encodable(line):
		return None
	tok = Tokens()
	tokenize_value(line, 0, Rules.Current, tok)
	if tok.comment == 0 and _trim_wsp_end(line) == line:
		return line
	return None


# ---------------------------------------------------------------------------
# Coercion ("intelligent but safe"; Loose re-admits a closed list of tricks)
# ---------------------------------------------------------------------------

_CURRENCY = set("$¢£¤¥₩₪₫€₭₮₱₲₴₹₺₼₽₾₿")

_I64_MIN = -(2 ** 63)
_I64_MAX = 2 ** 63 - 1


def _strip_currency(t):
	# The remainder after a leading currency symbol, with the space a person
	# writes after one taken off, so `$ 1200` reads the same as `$1200` in both
	# the int path and the float path's shape test.
	if t and t[0] in _CURRENCY:
		return t[1:].lstrip(_WS)
	return t


def _parse_i64(t):
	# Rust t.parse::<i64>(): optional +/- then ASCII digits, range-checked.
	body = t[1:] if t[:1] in ("+", "-") else t
	if not body or not _all_ascii_digits(body):
		return None
	# Length-gate before int(): CPython 3.11+ refuses >4300 decimal digits, but the
	# reference just overflows. Leading zeros are legal and don't count toward range.
	digits = body.lstrip("0") or "0"
	if len(digits) > 19:
		return None
	n = -int(digits) if t[:1] == "-" else int(digits)
	if n < _I64_MIN or n > _I64_MAX:
		return None
	return n


def _rust_round(f):
	# Nearest integer, ties away from zero (matches Rust f64::round). Returns int.
	fl = math.floor(f)
	diff = f - fl
	if diff < 0.5:
		return fl
	if diff > 0.5:
		return fl + 1
	return fl + 1 if f > 0 else fl


def _thousands_number(t):
	"""A thousands number the way Loose reads one in quotes (spec.md): a
	currency sign, a sign, 1 to 3 digits then groups of exactly 3 behind
	commas, a `.` and any digits, and a `%`, all optional but the digits and
	one comma. No blanks anywhere, so the writer can keep a bare one bare.
	Gives the number with the commas, the currency and the `%` off, and
	whether the `%` was there, or None."""
	if "," not in t:
		return None
	if t[:1] in _CURRENCY:
		t = t[1:]
	percent = t.endswith("%")
	if percent:
		t = t[:-1]
	body = t[1:] if t[:1] in ("+", "-") else t
	whole, dot, frac = body.partition(".")
	groups = whole.split(",")
	head = groups[0]
	# A bare trailing `.` is fine, as on a plain number.
	if (len(groups) < 2 or not head or len(head) > 3 or not _all_ascii_digits(head)
			or not all(len(g) == 3 and _all_ascii_digits(g) for g in groups[1:])
			or (dot and not _all_ascii_digits(frac))):
		return None
	return t.replace(",", ""), percent


def _parse_int_text(e, level):
	t = _trim(e.text)
	if level == Strictness.Loose:
		# A whole thousands number goes in exact. One with a decimal part or
		# a `%` takes the Loose path below and rounds.
		if e.quoted:
			tn = _thousands_number(t)
			if tn is not None and not tn[1] and "." not in tn[0]:
				return _parse_i64(tn[0])
		t = _strip_currency(t)
	# Plain decimal.
	body = t[1:] if t[:1] in ("+", "-") else t
	if body and _all_ascii_digits(body):
		# `0644` means octal to whoever wrote it, so it isn't read as 644
		# outside Loose.
		if level != Strictness.Loose and len(body) > 1 and body[0] == "0":
			return None
		return _parse_i64(t)
	# Hex, octal and binary.
	if t[:1] == "-":
		neg = True
		prefixed = t[1:]
	else:
		neg = False
		prefixed = t[1:] if t[:1] == "+" else t
	rb = _radix_body(prefixed)
	if rb is not None:
		# Range-check the magnitude against the sign, so the negative i64-min
		# magnitude (0x8000000000000000) reads like its decimal spelling.
		mag = int(rb[1], rb[0])
		if mag > (_I64_MAX + 1 if neg else _I64_MAX):
			return None
		return -mag if neg else mag
	# Loose: a float (including %) rounds, half away from zero. A decimal
	# rounds from its digits, since a double has already rounded one past 2^53.
	if level == Strictness.Loose:
		num, percent = _loose_number_text(e)
		if _float_shape_ok(num):
			return _round_decimal_text(num, percent)
		f = _parse_float_text(e, level)
		if f is not None and not math.isnan(f) and not math.isinf(f):
			r = _rust_round(f)
			# The top bound is 2^63 itself, exclusively: i64 max has no exact
			# double, so a `.0` spelling of it ends up above the range.
			if -(2 ** 63) <= r < 2 ** 63:
				return r
	return None


def _float_shape_ok(t):
	body = t[1:] if t[:1] in ("+", "-") else t
	if not body:
		return False
	epos = -1
	for i, c in enumerate(body):
		if c == "e" or c == "E":
			epos = i
			break
	if epos >= 0:
		mantissa = body[:epos]
		exp = body[epos + 1:]
	else:
		mantissa = body
		exp = None
	if exp is not None:
		xb = exp[1:] if exp[:1] in ("+", "-") else exp
		if not xb or not _all_ascii_digits(xb):
			return False
	dot = mantissa.find(".")
	if dot >= 0:
		int_part = mantissa[:dot]
		frac_part = mantissa[dot + 1:]
	else:
		int_part = mantissa
		frac_part = ""
	if int_part == "" and frac_part == "":
		return False
	return _all_ascii_digits(int_part) and _all_ascii_digits(frac_part)


def _loose_number_text(e):
	"""The number a Loose read sees, with the thousands commas, the currency
	and a `%` taken off, and whether the `%` was there."""
	t = _trim(e.text)
	tn = _thousands_number(t) if e.quoted else None
	if tn is not None:
		return tn
	t = _strip_currency(t)
	if t.endswith("%"):
		return _trim_end(t[:-1]), True
	return t, False


def _round_decimal_text(t, percent):
	"""A Loose decimal, in the shape _float_shape_ok takes, as the integer it
	names, rounded half away from zero from its own digits. None past the i64
	range."""
	neg = t[:1] == "-"
	body = t[1:] if t[:1] in ("+", "-") else t
	epos = -1
	for i, c in enumerate(body):
		if c == "e" or c == "E":
			epos = i
			break
	mantissa, exp = (body[:epos], body[epos + 1:]) if epos >= 0 else (body, "0")
	dot = mantissa.find(".")
	whole, frac = (mantissa[:dot], mantissa[dot + 1:]) if dot >= 0 else (mantissa, "")
	digits = (whole + frac).lstrip("0")
	if not digits:
		return 0
	# An exponent past i64 leaves 0 or a value out of range, whatever the digits. The length check keeps a long one off int()'s digit limit, which counts leading zeros too.
	xb = exp.lstrip("+-").lstrip("0")
	x = int(xb or "0") if len(xb) <= 18 else _I64_MAX
	if exp[:1] == "-":
		x = -x
	# How many of the digits come before the point.
	k = len(digits) + x - len(frac) - (2 if percent else 0)
	if k > 19:
		return None
	m = int((digits[:k] + "0" * (k - len(digits))) or "0") if k > 0 else 0
	if 0 <= k < len(digits) and digits[k] >= "5":
		m += 1
	if m > (_I64_MAX + 1 if neg else _I64_MAX):
		return None
	return -m if neg else m


def _parse_float_text(e, level):
	t = _trim(e.text)
	percent = False
	if level == Strictness.Loose:
		t, percent = _loose_number_text(e)
	if _float_shape_ok(t):
		try:
			v = float(t)
		except ValueError:
			return None
		# A literal past the double range is an infinity, which no double
		# holds and no setter can write back: BadType, like a text that is not
		# a number at all.
		if not math.isfinite(v):
			return None
	else:
		# An integer is a valid float on read (incl. hex, octal and binary).
		iv = _parse_int_text_no_loose(_Element(t, e.mark))
		if iv is not None:
			v = float(iv)
		else:
			w = _parse_int_text_wide(_Element(t, e.mark))
			if w is None:
				return None
			v = w
	return v / 100.0 if percent else v


_RADIXES = {"x": 16, "X": 16, "o": 8, "O": 8, "b": 2, "B": 2}


def _radix_body(t):
	"""The digits after a `0x`, `0o` or `0b` prefix, either case, with their
	radix, or None. A bare leading zero is BadType outside Loose, so `0o` is
	the one way to write an octal mode."""
	if len(t) < 3 or t[0] != "0" or t[1] not in _RADIXES:
		return None
	radix = _RADIXES[t[1]]
	digits = t[2:]
	allowed = "0123456789abcdefABCDEF"[: radix if radix <= 10 else 22]
	if not all(c in allowed for c in digits):
		return None
	return radix, digits


def _parse_int_text_wide(e):
	# The integer spellings the plain float parse does not read - hex, octal
	# and binary - past the i64 range, as a double: a float read is bounded by
	# the double, not by the integer type. The number goes in digit by digit in
	# the double, so every binding rounds the same way; the spellings mirror
	# _parse_int_text.
	t = _trim(e.text)
	neg = t.startswith("-")
	body = t[1:] if t[:1] in ("-", "+") else t
	rb = _radix_body(body)
	if rb is None:
		return None
	radix, digits = rb
	v = 0.0
	for c in digits:
		v = v * float(radix) + float(int(c, 16))
	if not math.isfinite(v):
		return None
	return -v if neg else v


def _parse_int_text_no_loose(e):
	# Integer forms only (no Loose float fallback) - used by the float path.
	return _parse_int_text(e, Strictness.Standard)


def _parse_bool_text(t, level):
	s = _ascii_lower(_trim(t))
	if s == "true":
		return True
	if s == "false":
		return False
	if level == Strictness.Strict:
		return None
	if s in ("yes", "on", "1"):
		return True
	if s in ("no", "off", "0"):
		return False
	if level == Strictness.Loose:
		if s in ("t", "y", "enable", "enabled"):
			return True
		if s in ("f", "n", "disable", "disabled"):
			return False
	return None


# ---------------------------------------------------------------------------
# Durations and sizes: a number with a unit, or a bare number whose unit the
# field name or the caller gives
# ---------------------------------------------------------------------------


class DurationUnit(Enum):
	"""The unit a duration read gives a bare number, when the field name gives
	none. Smallest first; the value is the spelling."""

	Millis = "ms"
	Seconds = "s"
	Minutes = "m"
	Hours = "h"
	Days = "d"

	def spelling(self) -> str:
		return self.value

	@staticmethod
	def from_spelling(s: str) -> DurationUnit | None:
		"""The unit a value spelling names, lower case only."""
		for u in DurationUnit:
			if u.value == s:
				return u
		return None


_DURATION_MILLIS = {
	DurationUnit.Millis: 1,
	DurationUnit.Seconds: 1_000,
	DurationUnit.Minutes: 60_000,
	DurationUnit.Hours: 3_600_000,
	DurationUnit.Days: 86_400_000,
}


class SizeUnit(Enum):
	"""The unit a size read gives a bare number, when the field name gives none.
	Kilo to Tera are powers of 1024 unless the read asks for decimal; Kibi to
	Tebi always are. The value is the spelling."""

	Bytes = "B"
	Kilo = "KB"
	Mega = "MB"
	Giga = "GB"
	Tera = "TB"
	Kibi = "KiB"
	Mebi = "MiB"
	Gibi = "GiB"
	Tebi = "TiB"

	def spelling(self) -> str:
		return self.value

	@staticmethod
	def from_spelling(s: str) -> SizeUnit | None:
		"""The unit a value spelling names. Letter case is read, since Mb is
		megabits to most readers; kB is the one other spelling taken."""
		if s == "kB":
			return SizeUnit.Kilo
		for u in SizeUnit:
			if u.value == s:
				return u
		return None


def _size_bytes(u, decimal):
	k = 1000 if decimal else 1024
	return {
		SizeUnit.Bytes: 1,
		SizeUnit.Kilo: k,
		SizeUnit.Mega: k**2,
		SizeUnit.Giga: k**3,
		SizeUnit.Tera: k**4,
		SizeUnit.Kibi: 1 << 10,
		SizeUnit.Mebi: 1 << 20,
		SizeUnit.Gibi: 1 << 30,
		SizeUnit.Tebi: 1 << 40,
	}[u]


# The longest duration a read gives, in milliseconds: Go's time.Duration range,
# so every binding holds every duration another one reads.
_DURATION_MAX_MS = 9_223_372_036_854
_U64_MAX = (1 << 64) - 1
_I64_MAX_U = (1 << 63) - 1

# Field name endings that give a bare number its unit, after a `-` or `_`.
# min, m and s are left out: `retries-min` is a minimum, and a trailing s is
# usually a plural. A capitalized word (`timeoutMs`) is not a boundary, since
# names fold to lower case and fmt writes them folded.
_DURATION_NAMES = (
	("ms", DurationUnit.Millis),
	("sec", DurationUnit.Seconds),
	("seconds", DurationUnit.Seconds),
	("minutes", DurationUnit.Minutes),
	("hours", DurationUnit.Hours),
	("days", DurationUnit.Days),
)

_SIZE_NAMES = (
	("bytes", SizeUnit.Bytes),
	("kb", SizeUnit.Kilo),
	("mb", SizeUnit.Mega),
	("gb", SizeUnit.Giga),
	("tb", SizeUnit.Tera),
	("kib", SizeUnit.Kibi),
	("mib", SizeUnit.Mebi),
	("gib", SizeUnit.Gibi),
	("tib", SizeUnit.Tebi),
)

_DURATION_RANK = {u: i for i, u in enumerate(DurationUnit)}


def _name_unit(name, table):
	"""The unit a field name ends in, from table: the ending, in any letter case,
	after a `-` or `_`."""
	for end, unit in table:
		at = len(name) - len(end)
		if at > 0 and name[at - 1] in "-_" and _ascii_lower(name[at:]) == end:
			return unit
	return None


def _decimal_at(s):
	"""A decimal number at the start of s: digits, then a point and more digits
	if there is a point. The two digit runs and where it ended, or None."""
	i = 0
	while i < len(s) and s[i] in _ASCII_DIGITS:
		i += 1
	if i == 0:
		return None
	if i >= len(s) or s[i] != ".":
		return s[:i], "", i
	j = i + 1
	while j < len(s) and s[j] in _ASCII_DIGITS:
		j += 1
	if j == i + 1:
		return None
	return s[:i], s[i + 1:j], j


def _scaled(int_digits, frac_digits, scale):
	"""int.frac times scale, exactly, or None when that is not a whole number or
	does not fit, so 1.5s is 1500 ms and 0.0001s is refused. At most 18 digits
	after the point count, and the sum stays in 64 bits, as in the reference."""
	int_digits = int_digits.lstrip("0")
	frac_digits = frac_digits.rstrip("0")
	if len(int_digits) > 19 or len(frac_digits) > 18:
		return None
	total = (int(int_digits) if int_digits else 0) * scale
	if total > _U64_MAX:
		return None
	if frac_digits:
		part = int(frac_digits)
		den = 10 ** len(frac_digits)
		g = math.gcd(scale, den)
		step = den // g
		if part % step:
			return None
		total += part // step * (scale // g)
		if total > _U64_MAX:
			return None
	return total


def _parse_duration_text(t, bare):
	"""A duration in whole milliseconds and the units the text used, or None:
	parts such as `1h 30m`, largest unit first and each once, with blanks
	allowed between a number and its unit and between parts. A bare number
	takes bare, and is None without one. No sign."""
	t = _trim_wsp(t)
	d = _decimal_at(t)
	if d is not None and d[2] == len(t):
		if bare is None:
			return None
		ms = _scaled(d[0], d[1], _DURATION_MILLIS[bare])
		if ms is None or ms > _DURATION_MAX_MS:
			return None
		return ms, []
	rest = t
	total = 0
	units: list[DurationUnit] = []
	while rest:
		d = _decimal_at(rest)
		if d is None:
			return None
		rest = rest[d[2]:].lstrip(_WSP)
		n = 0
		while n < len(rest) and rest[n].isascii() and rest[n].isalpha():
			n += 1
		unit = DurationUnit.from_spelling(rest[:n])
		if unit is None or (units and _DURATION_RANK[units[-1]] <= _DURATION_RANK[unit]):
			return None
		v = _scaled(d[0], d[1], _DURATION_MILLIS[unit])
		if v is None:
			return None
		total += v
		if total > _U64_MAX:
			return None
		units.append(unit)
		rest = rest[n:].lstrip(_WSP)
	if not units or total > _DURATION_MAX_MS:
		return None
	return total, units


def _parse_size_text(t, bare, decimal):
	"""A size in whole bytes and the unit the text used, or None: a number,
	blanks allowed, then a unit. A bare number takes bare, and is None without
	one. No sign."""
	t = _trim_wsp(t)
	d = _decimal_at(t)
	if d is None:
		return None
	rest = t[d[2]:].lstrip(_WSP)
	unit = None
	if rest:
		unit = SizeUnit.from_spelling(rest)
		if unit is None:
			return None
	use = unit if unit is not None else bare
	if use is None:
		return None
	n = _scaled(d[0], d[1], _size_bytes(use, decimal))
	if n is None or n > _I64_MAX_U:
		return None
	return n, unit


def _unit_named(name):
	"""Whether a name ends in a duration or size unit. Asked before a value's
	text is built for _unit_clash, since most names do not."""
	if "-" not in name and "_" not in name:
		return False
	return _name_unit(name, _DURATION_NAMES) is not None or _name_unit(name, _SIZE_NAMES) is not None


def _unit_clash(name, text):
	"""A value in another unit than the one its field name ends in (H005), as
	`timeout-ms: 5s`. The value's unit is the one read, so this is a hint."""

	def said(v, n):
		return "value is in " + v + " but the name says " + n + "; the value's unit is the one read"

	nu = _name_unit(name, _DURATION_NAMES)
	if nu is not None:
		d = _parse_duration_text(text, None)
		if d is not None and nu not in d[1]:
			return said(d[1][0].value, nu.value)
	su = _name_unit(name, _SIZE_NAMES)
	if su is not None:
		z = _parse_size_text(text, None, False)
		if z is not None and z[1] is not None and z[1] != su:
			return said(z[1].value, su.value)
	return None


# ---------------------------------------------------------------------------
# Date/time (closed whitelist; shape match, then calendar validation)
# ---------------------------------------------------------------------------

_MONTHS = {
	"jan": 1, "feb": 2, "mar": 3, "apr": 4, "may": 5, "jun": 6,
	"jul": 7, "aug": 8, "sep": 9, "oct": 10, "nov": 11, "dec": 12,
	"january": 1, "february": 2, "march": 3, "april": 4, "june": 6,
	"july": 7, "august": 8, "september": 9, "october": 10,
	"november": 11, "december": 12,
}


def _month_from_name(s):
	return _MONTHS.get(_ascii_lower(s))


def _days_in_month(y, m):
	if m in (1, 3, 5, 7, 8, 10, 12):
		return 31
	if m in (4, 6, 9, 11):
		return 30
	if m == 2:
		return 29 if (y % 4 == 0 and y % 100 != 0) or y % 400 == 0 else 28
	return 0


def _valid_date(y, m, d):
	return 1 <= m <= 12 and d >= 1 and d <= _days_in_month(y, m)


def _parse_year4(s):
	if len(s) == 4 and _all_ascii_digits(s):
		return int(s)
	return None


def _parse_num2(s):
	if (len(s) == 1 or len(s) == 2) and _all_ascii_digits(s):
		return int(s)
	return None


def _parse_date_part(s):
	s = _trim(s)
	# Compact 8-digit YYYYMMDD.
	if len(s) == 8 and _all_ascii_digits(s):
		y = int(s[:4])
		m = int(s[4:6])
		d = int(s[6:8])
		return (y, m, d) if _valid_date(y, m, d) else None
	# Space-separated named-month forms; a comma may follow the day in "Mon DD, YYYY".
	toks = _split_ws(s)
	if len(toks) == 3:
		m = _month_from_name(toks[0])
		if m is not None:
			day_tok = toks[1][:-1] if toks[1].endswith(",") else toks[1]
			# The day is DD, like every other form's: a plain integer parse takes
			# a leading '+' and any number of leading zeros, which the whitelist
			# does not list and the delimited spellings refuse.
			d = _parse_num2(day_tok)
			y = _parse_year4(toks[2])
			if d is None or y is None:
				return None
			return (y, m, d) if _valid_date(y, m, d) else None
		m = _month_from_name(toks[1])
		if m is not None:
			d = _parse_num2(toks[0])
			y = _parse_year4(toks[2])
			if d is None or y is None:
				return None
			return (y, m, d) if _valid_date(y, m, d) else None
		return None
	if len(toks) != 1:
		return None
	# Delimited forms: one of - / . used uniformly.
	delim = None
	for c in s:
		if c == "-" or c == "/" or c == ".":
			delim = c
			break
	if delim is None:
		return None
	parts = s.split(delim)
	if len(parts) != 3 or any(p == "" for p in parts):
		return None
	# The delimiter must be uniform: no other delimiter chars anywhere.
	if sum(1 for c in s if c == "-" or c == "/" or c == ".") != 2:
		return None
	if len(parts[0]) == 4 and _all_ascii_digits(parts[0]):
		y = int(parts[0])
		m = _parse_num2(parts[1])
		d = _parse_num2(parts[2])
		if m is None or d is None:
			return None
		return (y, m, d) if _valid_date(y, m, d) else None
	m = _month_from_name(parts[0])
	if m is not None:
		d = _parse_num2(parts[1])
		y = _parse_year4(parts[2])
		if d is None or y is None:
			return None
		return (y, m, d) if _valid_date(y, m, d) else None
	m = _month_from_name(parts[1])
	if m is not None:
		d = _parse_num2(parts[0])
		y = _parse_year4(parts[2])
		if d is None or y is None:
			return None
		return (y, m, d) if _valid_date(y, m, d) else None
	return None   # everything else (MM/DD/YYYY, 2-digit years, epoch) is rejected


def _parse_time_part(s):
	"""Time with optional meridiem, fraction, zone: `H:MM[:SS[.f+]][ AM|PM][Z|+HH:MM]`.
	Returns ((h, mi, sec-if-written), frac-or-None, zone-or-None) or None."""
	t = _trim(s)
	# Zone suffix first (only valid after a time).
	zone = None
	if t and (t[-1] == "Z" or t[-1] == "z"):
		zone = ("utc", None)
		t = _trim_end(t[:-1])
	elif len(t) >= 6:
		tail = t[-6:]
		sign = tail[0]
		if (sign == "+" or sign == "-") and _is_ascii_digit(tail[1]) and _is_ascii_digit(tail[2]) \
				and tail[3] == ":" and _is_ascii_digit(tail[4]) and _is_ascii_digit(tail[5]):
			hh = int(tail[1:3])
			mm = int(tail[4:6])
			if hh <= 23 and mm <= 59:
				off = hh * 60 + mm
				if sign == "-":
					off = -off
				zone = ("offset", off)
				t = _trim_end(t[:-6])
	# Meridiem: dotted a.m. is rejected (the '.' fails the digit checks below).
	meridiem = None   # True = PM
	lower = _ascii_lower(t)
	if lower.endswith("am"):
		meridiem = False
		t = t[:len(_trim_end(lower[:-2]))]
	elif lower.endswith("pm"):
		meridiem = True
		t = t[:len(_trim_end(lower[:-2]))]
	t = _trim_end(t)
	# Fraction: only after seconds, '.' delimiter, 1-9 digits.
	dot = t.find(".")
	if dot >= 0:
		hms = t[:dot]
		f = t[dot + 1:]
		if f == "" or len(f) > 9 or not _all_ascii_digits(f):
			return None
		frac = f
	else:
		hms = t
		frac = None
	parts = hms.split(":")
	if len(parts) < 2 or len(parts) > 3:
		return None
	if frac is not None and len(parts) != 3:
		return None   # fraction can only follow HH:MM:SS
	h_raw = _parse_num2(parts[0])
	if h_raw is None:
		return None
	if len(parts[1]) != 2:
		return None
	mi = _parse_num2(parts[1])
	if mi is None:
		return None
	if len(parts) == 3:
		if len(parts[2]) != 2:
			return None
		sec = _parse_num2(parts[2])
		if sec is None:
			return None
	else:
		sec = None
	if mi > 59 or (sec is not None and sec > 59):
		return None
	if meridiem is None:
		if h_raw > 23:
			return None
		h = h_raw
	else:
		if not (1 <= h_raw <= 12):
			return None
		if not meridiem and h_raw == 12:
			h = 0
		elif not meridiem:
			h = h_raw
		elif h_raw == 12:
			h = 12
		else:
			h = h_raw + 12
	return ((h, mi, sec), frac, zone)


def _datetime_reads_back(v: ShclDateTime) -> bool:
	"""Whether a datetime's canonical spelling reads back as the same value:
	the setter's inverse-of-the-read promise, checked by making the round trip."""
	back = parse_datetime(str(v))
	return back is not None and (back.date, back.time, back.frac, back.zone) == (v.date, v.time, v.frac, v.zone)


def parse_datetime(text: str) -> ShclDateTime | None:
	"""Whole-value date/time parse per the whitelist. None = BadType."""
	t = _trim(text)
	if not t:
		return None
	colon = t.find(":")
	if colon != -1:
		# Scan back over the 1-2 hour digits to find where the time starts.
		k = colon
		while k > 0 and _is_ascii_digit(t[k - 1]) and colon - k < 2:
			k -= 1
		if k == colon:
			return None   # ':' with no hour digits before it
		if k == 0:
			# Time-only value.
			tp = _parse_time_part(t)
			if tp is None:
				return None
			(h, mi, s), frac, zone = tp
			return ShclDateTime(date=None, time=(h, mi, s), frac=frac, zone=zone)
		# Combined: one separator char between date and time.
		sep = t[k - 1]
		if sep not in ("T", "t", " ", "_", "-", "/", "."):
			return None
		date = _parse_date_part(t[:k - 1])
		if date is None:
			return None
		tp = _parse_time_part(t[k:])
		if tp is None:
			return None
		(h, mi, s), frac, zone = tp
		return ShclDateTime(date=date, time=(h, mi, s), frac=frac, zone=zone)
	# Date-only.
	date = _parse_date_part(t)
	if date is None:
		return None
	return ShclDateTime(date=date, time=None, frac=None, zone=None)


# ---------------------------------------------------------------------------
# Validator: schema build helpers (module level; methods live on Document)
# ---------------------------------------------------------------------------

_SCHEMA_TYPES = (
	"int", "float", "bool", "string", "datetime", "raw", "duration", "size",
	"int-array", "float-array", "bool-array", "string-array", "datetime-array",
)


class _Constraint:
	__slots__ = (
		"path", "segs", "ty", "required", "allowed",
		"min_i", "max_i", "min_f", "max_f",
		"unit_d", "unit_s", "decimal", "min_text", "max_text",
		"repeat", "reopen",
		"inherits", "inherits_line",
		"desc", "default_text",
	)

	def __init__(self, path, segs):
		self.path = path          # as written in the schema; message text only
		self.segs = segs
		self.ty = None            # member of _SCHEMA_TYPES
		self.required = False
		self.allowed = None       # ("ints"|"floats"|"bools"|"dates"|"strings", list)
		self.min_i = None
		self.max_i = None
		self.min_f = None
		self.max_f = None
		# duration and size: the unit a bare number takes when the field name
		# gives none, base 10 for KB to TB, and the bounds as the schema
		# wrote them, since min_i and max_i hold them in ms or bytes.
		self.unit_d = None
		self.unit_s = None
		self.decimal = False
		self.min_text = None
		self.max_text = None
		self.repeat = None        # (lo, hi)
		self.reopen = False       # H002 suppressor only; validation ignores it
		self.inherits = None      # fragment mounted at this path (subtree shape)
		self.inherits_line = 0    # schema line of the `inherits` key, for V095
		# Generator-only (`shcl init`): validation ignores both.
		self.desc = None          # `desc`, a one-line description
		self.default_text = None  # `default`, emitted as an inline value

	def clone(self):
		cc = _Constraint(self.path, list(self.segs))
		cc.ty = self.ty
		cc.required = self.required
		cc.allowed = self.allowed
		cc.min_i = self.min_i
		cc.max_i = self.max_i
		cc.min_f = self.min_f
		cc.max_f = self.max_f
		cc.unit_d = self.unit_d
		cc.unit_s = self.unit_s
		cc.decimal = self.decimal
		cc.min_text = self.min_text
		cc.max_text = self.max_text
		cc.repeat = self.repeat
		cc.reopen = self.reopen
		cc.inherits = self.inherits
		cc.inherits_line = self.inherits_line
		cc.desc = self.desc
		cc.default_text = self.default_text
		return cc


class _SchemaDef:
	# An interpreted schema: the top-level constraints plus the named fragments
	# their `inherits` keys can mount. paths_complete is False when a fault
	# cost the schema a path spelling (unreadable `field:` path, or a mount
	# naming no declared fragment); key-level faults keep their entry's chain,
	# so only those two classes can turn declared fields into false unknowns -
	# the sweep runs unless one of them happened.
	__slots__ = ("cons", "frags", "paths_complete")

	def __init__(self, cons, frags, paths_complete):
		self.cons = cons
		self.frags = frags        # name -> list of _Constraint
		self.paths_complete = paths_complete


def _coerced(coerce, el, default):
	"""One slot of an array read: the coerced value, or the type's default with
	BadType."""
	v = coerce(el)
	if v is None:
		return default, Status.BadType
	return v, Status.Good


def _vdiag(out, line, code, msg):
	out.append(Diagnostic(line, Severity.Error, msg, code))


def _schema_load_fault(schema: Document) -> Diagnostic | None:
	# The lone V099 that every schema entry point gives a schema with load
	# errors of its own. Validation's own codes are V and are not load errors: a
	# document that came through load_and_validate holds some.
	if any(d.severity == Severity.Error and not d.code.startswith("V") for d in schema.diags):
		return Diagnostic(0, Severity.Error, "schema failed to load", "V099")
	return None


def _single_text(v):
	# One scalar constraint value (escapes applied), or None for anything else.
	if v.kind == "cell":
		return v.els[0].text
	return None


def _elements_of(v):
	# A schema value's elements: a scalar's one, or an array's.
	if v.kind == "cell" or v.kind == "array":
		return v.els
	return _EMPTY_ELS


def _same_moment(a, b):
	# Two datetimes naming the same moment, whatever the spelling. The struct
	# mirrors what was written, so 12:00:00Z and 12:00:00+00:00 are different
	# values field by field while naming one time, and 12:00:00 and 12:00:00.0
	# differ only in written precision. A (value) selector matches on text, but
	# an allowed set is about the value, so it compares here. An absent zone is
	# local and matches no zone at all - that is the one spelling difference
	# that is a real difference.
	def offset(z):
		if z is None:
			return None
		return 0 if z[0] == "utc" else z[1]

	ao, bo = offset(a.zone), offset(b.zone)
	if (ao is None) != (bo is None) or (a.date is None) != (b.date is None) or (a.time is None) != (b.time is None):
		return False
	if (a.time[2] if a.time else None) != (b.time[2] if b.time else None):
		return False
	if (a.frac or "").rstrip("0") != (b.frac or "").rstrip("0"):
		return False
	if ao is None:
		return a.date == b.date and a.time == b.time

	# Zoned values are instants: the written clock less its offset, the date
	# carrying the day wrap. A time alone lives on a 24-hour cycle.
	def minutes(dt, off):
		hm = (dt.time[0] * 60 + dt.time[1] if dt.time else 0) - off
		if dt.date:
			return _days_from_civil(*dt.date) * 1440 + hm
		return hm % 1440

	return minutes(a, ao) == minutes(b, bo)


def _days_from_civil(y, m, d):
	# Days since 1970-01-01, negative before it.
	if m <= 2:
		y -= 1
	era = y // 400
	yoe = y - era * 400
	doy = (153 * ((m + 9) % 12) + 2) // 5 + d - 1
	doe = yoe * 365 + yoe // 4 - yoe // 100 + doy
	return era * 146097 + doe - 719468


def _build_schema(schema: Document) -> tuple[_SchemaDef, list]:
	"""Interpret a parsed schema document into constraints and fragments, plus
	any schema faults (V09x, schema-file lines). Whatever parsed cleanly is
	kept even when faults are present - a broken key drops that key, a broken
	field drops that field - so a caller can still check the document against
	the surviving constraints."""
	faults: list = []
	cons = []
	frags = {}
	paths_complete = True
	for f in schema.arena[_ROOT].children:
		node = schema.arena[f]
		if node.name == "field":
			c = _parse_field(schema, f, faults)
			if c is not None:
				cons.append(c)
			else:
				paths_complete = False
		elif node.name == "fragment":
			name = _single_text(node.value)
			if not name:
				_vdiag(faults, node.line, "V094", "bad schema fragment")
				continue
			# Two `fragment` blocks of one name never reach here: the parse
			# merges them into one node and reports H002. Kept as a guard in
			# case that changes, which is why no case pins it.
			if name in frags:
				_vdiag(faults, node.line, "V094", f"bad schema fragment '{_diag_name(name)}': duplicate")
				continue
			fcs = []
			for k in schema.arena[f].children:
				kid = schema.arena[k]
				if kid.name == "field":
					c = _parse_field(schema, k, faults)
					if c is not None:
						fcs.append(c)
					else:
						paths_complete = False
				else:
					_vdiag(faults, kid.line, "V094", f"bad schema fragment '{_diag_name(name)}': unknown key '{_diag_name(kid.name)}'")
			frags[name] = fcs
		else:
			_vdiag(faults, node.line, "V090", f"unknown schema key '{_diag_name(node.name)}'{_META_HINT}")
	# Every mount must name a declared fragment; cycles (self or mutual) are
	# legal - expansion is demand-driven against a finite document.
	for c in cons + [fc for fcs in frags.values() for fc in fcs]:
		if c.inherits is not None and c.inherits not in frags:
			_vdiag(faults, c.inherits_line, "V095", f"unknown schema fragment '{_diag_name(c.inherits)}'")
			paths_complete = False
	# One constraint per line in practice, so line order = file order.
	faults.sort(key=lambda d: d.line)
	return _SchemaDef(cons, frags, paths_complete), faults


# The tail of every V090, which points a program's own key at `meta`.
_META_HINT = "; a program's own keys go under a field's 'meta'"


def _parse_field(schema, f, faults):
	"""One `field:` instance (top-level or inside a fragment) -> a _Constraint.
	None = faults were reported and the constraint is dropped."""
	node = schema.arena[f]
	path = _single_text(node.value)
	if path is None:
		_vdiag(faults, node.line, "V093", "bad schema path")
		return None
	try:
		segs, value_text = _scan_lookup(path)
	except _PathError as e:
		if e.args[0] == _BRACKET_LOOKUP:
			_vdiag(faults, node.line, "V093", f"bad schema path: {_schema_text(path)}; {_BRACKET_LOOKUP}")
			return None
		segs, value_text = None, None
	if segs is None or value_text is not None:
		_vdiag(faults, node.line, "V093", f"bad schema path: {_schema_text(path)}")
		return None
	c = _Constraint(path, segs)
	# Deferred so `min: 1` may precede `type: int` in the file.
	required = None
	reopen_seen = False
	allowed_at = None
	default_at = None
	min_at = None
	max_at = None
	unit_at = None
	decimal_key_at = None
	for k in schema.arena[f].children:
		kid = schema.arena[k]
		if kid.value.is_empty():
			continue  # dangling key: treated as absent
		if kid.name == "type":
			t = _single_text(kid.value)
			if t is not None:
				t = _ascii_lower(t)
			if t in _SCHEMA_TYPES:
				if c.ty is not None:
					_vdiag(faults, kid.line, "V092", "bad schema constraint 'type'")
				else:
					c.ty = t
			elif t is not None:
				_vdiag(faults, kid.line, "V091", f"unknown schema type '{_schema_text(t)}'")
			else:
				_vdiag(faults, kid.line, "V092", "bad schema constraint 'type'")
		elif kid.name == "required":
			t = _single_text(kid.value)
			b = _parse_bool_text(t, Strictness.Standard) if t is not None else None
			if b is not None and required is None:
				required = b
			else:
				_vdiag(faults, kid.line, "V092", "bad schema constraint 'required'")
		elif kid.name == "reopen":
			# Consumed by the H002 suppressor; validation itself ignores it,
			# but a bad value still faults so a typo cannot silently disavow
			# nothing.
			t = _single_text(kid.value)
			b = _parse_bool_text(t, Strictness.Standard) if t is not None else None
			if b is not None and not reopen_seen:
				reopen_seen = True
				c.reopen = b
			else:
				_vdiag(faults, kid.line, "V092", "bad schema constraint 'reopen'")
		elif kid.name == "allowed":
			if (kid.value.kind == "cell" or (kid.value.kind == "array" and kid.value.els)) and allowed_at is None:
				allowed_at = k
			else:
				_vdiag(faults, kid.line, "V092", "bad schema constraint 'allowed'")
		elif kid.name == "min":
			if kid.value.kind == "cell" and min_at is None:
				min_at = k
			else:
				_vdiag(faults, kid.line, "V092", "bad schema constraint 'min'")
		elif kid.name == "max":
			if kid.value.kind == "cell" and max_at is None:
				max_at = k
			else:
				_vdiag(faults, kid.line, "V092", "bad schema constraint 'max'")
		elif kid.name == "unit":
			if kid.value.kind == "cell" and unit_at is None:
				unit_at = k
			else:
				_vdiag(faults, kid.line, "V092", "bad schema constraint 'unit'")
		elif kid.name == "decimal":
			t = _single_text(kid.value)
			b = _parse_bool_text(t, Strictness.Standard) if t is not None else None
			if b is not None and decimal_key_at is None:
				decimal_key_at = k
				c.decimal = b
			else:
				_vdiag(faults, kid.line, "V092", "bad schema constraint 'decimal'")
		elif kid.name == "repeat":
			els = _elements_of(kid.value)
			if c.repeat is None and len(els) in (1, 2):
				lo = _parse_uint(els[0].text)
				hi = _parse_uint(els[-1].text)
				if lo is not None and hi is not None and lo <= hi:
					c.repeat = (lo, hi)
				else:
					_vdiag(faults, kid.line, "V092", "bad schema constraint 'repeat'")
			else:
				_vdiag(faults, kid.line, "V092", "bad schema constraint 'repeat'")
		elif kid.name == "inherits":
			t = _single_text(kid.value)
			if t and c.inherits is None:
				c.inherits = t
				c.inherits_line = kid.line
			else:
				_vdiag(faults, kid.line, "V092", "bad schema constraint 'inherits'")
		elif kid.name == "desc":
			# Generator-only (`shcl init`); validation ignores it. First wins.
			# The comment is prose, so an array's elements are all taken, kept
			# as written.
			if c.desc is None and (kid.value.kind == "cell" or kid.value.kind == "array"):
				c.desc = ", ".join(e.text for e in kid.value.els)
		elif kid.name == "default":
			if c.default_text is None:
				c.default_text = _emit_value_inline(kid.value)
				default_at = k
		elif kid.name == "meta":
			# A program's own data. shcl reads none of it, the lines under it
			# included.
			pass
		else:
			_vdiag(faults, kid.line, "V090", f"unknown schema key '{_diag_name(kid.name)}'{_META_HINT}")
	if required is not None:
		c.required = required
	# A raw block has no inline spelling, so a `default` that is one cannot reach
	# a generated line - it used to be dropped and the field emitted with no
	# value at all - and a `default` under `type: raw` goes out inline and then
	# fails its own type check.
	if default_at is not None:
		dkid = schema.arena[default_at]
		if dkid.value.kind == "raw" or (c.ty == "raw" and c.default_text is not None):
			_vdiag(faults, dkid.line, "V092", "bad schema constraint 'default'")
	base = c.ty[:-6] if c.ty is not None and c.ty.endswith("-array") else c.ty
	if base is None:
		base = "string"
	# `unit` and `decimal` belong to the types that read a bare number in one,
	# and a unit has to be one that type takes.
	if unit_at is not None:
		ukid = schema.arena[unit_at]
		t = _single_text(ukid.value) or ""
		if base == "duration":
			c.unit_d = DurationUnit.from_spelling(t)
		elif base == "size":
			c.unit_s = SizeUnit.from_spelling(t)
		if c.unit_d is None and c.unit_s is None:
			_vdiag(faults, ukid.line, "V092", "bad schema constraint 'unit'")
	if decimal_key_at is not None and base != "size":
		_vdiag(faults, schema.arena[decimal_key_at].line, "V092", "bad schema constraint 'decimal'")
		c.decimal = False

	# A duration or size bound is read the way the document's value is: its
	# own unit, then the field name's, then the schema's `unit`. A path that
	# ends in `*` has no one name to give it.
	name = c.segs[-1].name if c.segs and not c.segs[-1].star else ""

	def quantity(e):
		if base == "duration":
			d = _parse_duration_text(e.text, _name_unit(name, _DURATION_NAMES) or c.unit_d)
			return None if d is None else d[0]
		if base == "size":
			z = _parse_size_text(e.text, _name_unit(name, _SIZE_NAMES) or c.unit_s, c.decimal)
			return None if z is None else z[0]
		return None

	if allowed_at is not None:
		kid = schema.arena[allowed_at]
		els = kid.value.els
		# Schema values are read at Standard; only the document's values
		# coerce at the document's strictness.
		ok = True
		if base == "int":
			vals = [_parse_int_text(e, Strictness.Standard) for e in els]
			ok = all(v is not None for v in vals)
			setv = ("ints", vals)
		elif base == "float":
			vals = [_parse_float_text(e, Strictness.Standard) for e in els]
			ok = all(v is not None for v in vals)
			setv = ("floats", vals)
		elif base == "bool":
			vals = [_parse_bool_text(e.text, Strictness.Standard) for e in els]
			ok = all(v is not None for v in vals)
			setv = ("bools", vals)
		elif base == "datetime":
			vals = [parse_datetime(e.text) for e in els]
			ok = all(v is not None for v in vals)
			setv = ("dates", vals)
		elif base in ("raw", "duration", "size"):
			# A raw body has no element space to enumerate, and a duration or
			# size is bounded with min and max rather than listed.
			ok = False
			setv = None
		else:
			setv = ("strings", [e.text for e in els])
		if ok:
			c.allowed = setv
		else:
			_vdiag(faults, kid.line, "V092", "bad schema constraint 'allowed'")
	for at, is_min in ((min_at, True), (max_at, False)):
		if at is None:
			continue
		kid = schema.arena[at]
		el = kid.value.els[0]
		key = "min" if is_min else "max"
		if base == "int":
			v = _parse_int_text(el, Strictness.Standard)
			if v is None:
				_vdiag(faults, kid.line, "V092", f"bad schema constraint '{key}'")
			elif is_min:
				c.min_i = v
			else:
				c.max_i = v
		elif base == "float":
			v = _parse_float_text(el, Strictness.Standard)
			if v is None:
				_vdiag(faults, kid.line, "V092", f"bad schema constraint '{key}'")
			elif is_min:
				c.min_f = v
			else:
				c.max_f = v
		elif base in ("duration", "size"):
			v = quantity(el)
			if v is None:
				_vdiag(faults, kid.line, "V092", f"bad schema constraint '{key}'")
			elif is_min:
				c.min_i, c.min_text = v, el.text
			else:
				c.max_i, c.max_text = v, el.text
		else:
			_vdiag(faults, kid.line, "V092", f"bad schema constraint '{key}'")
	# A lower bound above the upper one admits nothing, so every value fails
	# twice and the schema, not the config, is what has to change. Reported at
	# the max line. The range goes, not the field: a key-level fault keeps its
	# entry, so the path still legalizes its name chain for the unknown-field
	# sweep, and the document is not told off twice per value for a range it
	# could never have satisfied.
	crossed = (c.min_i is not None and c.max_i is not None and c.min_i > c.max_i) or (
		c.min_f is not None and c.max_f is not None and c.min_f > c.max_f
	)
	if crossed:
		line = schema.arena[max_at].line if max_at is not None else schema.arena[f].line
		_vdiag(faults, line, "V092", "bad schema constraint 'max'")
		c.min_i = c.max_i = c.min_f = c.max_f = None
		c.min_text = c.max_text = None
	return c


def _emit_value_inline(v):
	# Re-emit a schema `default`/`allowed` value as an inline value (minimal
	# quoting, an array in brackets). None for empty or raw - neither has a
	# usable one-line form. Used by the generator, not the validator.
	return _emit_value_text(v)


def _allowed_join(a):
	kind, items = a
	if kind == "ints":
		return ", ".join(str(x) for x in items)
	if kind == "floats":
		return ", ".join(format_float(x) for x in items)
	if kind == "bools":
		return ", ".join("true" if x else "false" for x in items)
	if kind == "dates":
		return ", ".join(str(x) for x in items)
	return ", ".join(items)  # strings


def _gen_annotation(c, tyname):
	# The `## type, ...` line summarizing a constraint. Values keep their
	# text, with a line break written as its escape.
	parts = [tyname]
	if c.unit_d is not None:
		parts[0] = tyname + " in " + c.unit_d.value
	elif c.unit_s is not None:
		parts[0] = tyname + " in " + c.unit_s.value
	if c.decimal:
		parts.append("KB to TB in powers of 1000")
	if c.allowed is not None:
		parts.append("one of: " + _allowed_join(c.allowed))
	# The bounds are their own part of the annotation line, not an alternative
	# to `allowed`. A field can have both, and the validator enforces both. A
	# duration or size bound reads the way the schema wrote it.
	if c.min_text is not None or c.max_text is not None:
		if c.min_text is not None and c.max_text is not None:
			parts.append(c.min_text + "-" + c.max_text)
		elif c.min_text is not None:
			parts.append(">= " + c.min_text)
		else:
			parts.append("<= " + c.max_text)
	elif c.min_i is not None or c.max_i is not None:
		if c.min_i is not None and c.max_i is not None:
			parts.append(f"{c.min_i}-{c.max_i}")
		elif c.min_i is not None:
			parts.append(f">= {c.min_i}")
		else:
			parts.append(f"<= {c.max_i}")
	elif c.min_f is not None or c.max_f is not None:
		if c.min_f is not None and c.max_f is not None:
			parts.append(format_float(c.min_f) + "-" + format_float(c.max_f))
		elif c.min_f is not None:
			parts.append(">= " + format_float(c.min_f))
		else:
			parts.append("<= " + format_float(c.max_f))
	if c.repeat is not None:
		lo, hi = c.repeat
		parts.append(f"repeat {lo}" if lo == hi else f"repeat {lo}-{hi}")
	if c.required:
		parts.append("required")
	return ", ".join(parts)


def _gen_default_text(v):
	# A default with a literal newline cannot sit on a value line; the
	# quoted escaped spelling reads back to the same string.
	if "\n" not in v:
		return v
	return _quote_text(v)


def generate(schema: Document, no_banner: bool = False) -> tuple[str, list[Diagnostic]]:
	"""Emit a commented, typed starter config from a schema (`shcl init
	--schema`). Paths that must exist (required, or a repeat lower bound of 1+)
	are live (their `default`, or an empty value); optional paths are commented
	out so the file is valid and minimal as-is. Prose the generator writes is
	`##` and a commented-out setting is `# `, so the two read apart; both are
	ordinary comments to the language, and nothing reads them back. A
	must-exist wildcard path
	whose parent gets materialized by another live line is generated too, in
	dotted form - otherwise the file would fail the very schema that produced
	it - and remaining wildcard or index paths (which cannot be materialized)
	are listed in a trailing comment block. A path whose last segment selects by
	value is written without that selector when it has a `default`, since a
	value after the selector would be ignored: `env(prod)` with `default: prod`
	is `env: prod`. The output always loads clean and
	validates clean against its schema, except a repeat lower bound of 2+
	(identical generated lines would merge, so the shortfall is reported). The
	promise is checked against the finished text, both its load and its
	validation, so a line that does not load, or a schema whose own `default`
	breaks its field's constraints, is a fault (V097) instead of a starter config
	that fails the first time it is checked. A
	footer naming the format and pointing at the spec is written last unless
	no_banner; the flag is negative so leaving it alone writes the footer.
	Returns (text, faults): a non-empty fault list (V09x) means the schema is
	broken and text is empty. A schema with a load error of its own is a lone
	V099, as `init` refuses it."""
	# A starter config from what survived a broken load would leave out the
	# fields on the broken lines with no word about them.
	fault = _schema_load_fault(schema)
	if fault is not None:
		return "", [fault]
	# Generation lays the whole schema out, so unlike validation it has no
	# safe partial mode: any fault fails it.
	sdef, faults = _build_schema(schema)
	if faults:
		return "", faults
	cons, cuts = _expand_mounts(sdef)
	if len(cons) > _GEN_MAX_FIELDS:
		faults = []
		_vdiag(faults, 0, "V096", f"schema expands past {_GEN_MAX_FIELDS} fields; fragments mounted at more than one path multiply")
		return "", faults

	def must_exist(c):
		return c.required or (c.repeat is not None and c.repeat[0] >= 1)

	def has_wild(c):
		return any(s.selector is not None and s.selector[0] == "wild" for s in c.segs)

	# An index selector needs a pre-existing instance, which a starter config
	# has none of. A path deeper than a document may nest cannot be generated
	# either: the line would draw E016 on the way back in. A newline in a name or
	# a by-value selector is writable, since both are written escaped.
	# The reason doubles as the predicate, so the refusal below can never name a
	# path for a reason generation did not act on.
	def why_unwritable(c):
		if len(c.segs) > MAX_DEPTH:
			return "it nests past the depth cap"
		for s in c.segs:
			if s.selector is not None and s.selector[0] == "idx":
				return "an index selector needs an instance that doesn't exist yet"
			if s.star:
				return "a * name segment has no name to write"
		return ""

	def unwritable(c):
		return why_unwritable(c) != ""

	# Live concrete paths materialize instances; decide which must-exist
	# wildcards get filled (their first-wildcard parent chain is a prefix of
	# some live path). Fixpoint: a fill can materialize another's parent.
	def names_of(segs):
		return [s.name for s in segs]

	live = [names_of(c.segs) for c in cons if not has_wild(c) and not unwritable(c) and must_exist(c)]
	fill = [False] * len(cons)
	while True:
		changed = False
		for i, c in enumerate(cons):
			if fill[i] or not has_wild(c) or unwritable(c) or not must_exist(c):
				continue
			k = next(j for j, s in enumerate(c.segs) if s.selector is not None and s.selector[0] == "wild")
			parent = names_of(c.segs[: k + 1])
			# A wildcard in the last segment needs no other line to materialize
			# its parent: the line generated from it is that instance.
			if k + 1 == len(c.segs) or any(len(p) >= len(parent) and p[: len(parent)] == parent for p in live):
				fill[i] = True
				live.append(names_of(c.segs))
				changed = True
		if not changed:
			break
	# A live line with a value materializes an instance with that value,
	# and a dotted child names the empty-valued instance instead - so `srv:
	# web` followed by `srv.port:` is two `srv` nodes, and the child never
	# ends up where the schema looks. Any line under such a parent selects it by
	# its value: `srv(web).port:`.
	# A filled wildcard emits a valued line of its own, so it belongs here too.
	# First wins, as the line it selects does: of two lines on one path the
	# first spelling is the one written, and its value is the instance.
	parent_values: dict = {}
	for i, c in enumerate(cons):
		if (not has_wild(c) or fill[i]) and not unwritable(c) and must_exist(c) and c.default_text is not None:
			parent_values.setdefault(tuple(names_of(c.segs)), c.default_text)
	# A commented line under a commented valued parent has the same problem
	# once both are uncommented, so it selects the parent's default too. A
	# live line keeps the dotted form under a commented parent: selecting by
	# value would make the optional parent exist.
	commented_values = dict(parent_values)
	for c in cons:
		if not has_wild(c) and not unwritable(c) and not must_exist(c) and c.default_text is not None:
			commented_values.setdefault(tuple(names_of(c.segs)), c.default_text)
	# A path that cannot be written at all belongs in the trailing note, but one
	# that must exist can never be satisfied from there: the self-check would
	# then report the document as missing a path, which points at the config
	# rather than at the schema line that cannot be generated. A repeat lower
	# bound of 2 or more is the one documented shortfall - the line is emitted
	# once and the count reported - so it is not this fault.
	# Every such path is named, not just the first: fixing one only to be refused
	# over the next tells nobody how much is wrong.
	blocked: list[Diagnostic] = []
	for c in cons:
		cannot_satisfy = c.required or (c.repeat is not None and c.repeat[0] == 1)
		if cannot_satisfy and unwritable(c) and not has_wild(c):
			_vdiag(
				blocked,
				0,
				"V097",
				"required path can't be generated: "
				+ _schema_text(c.path)
				+ ", because "
				+ why_unwritable(c),
			)
	if blocked:
		return "", blocked
	out = []
	wild = []
	# Dropping a trailing `(*)` can render the same line a concrete sibling
	# already wrote; the first spelling wins. A line from a dropped `(value)`
	# selector is its own instance, so two of them with different values are
	# both written: `env(prod)` and `env(dev)` are two `env` lines. Each path
	# maps to None once a plain line wrote it, or to the values written so far.
	emitted: dict = {}
	# A child whose valued parent has no selector spelling cannot be written.
	unspellable: list[Diagnostic] = []
	# One block per generated line - its desc, annotation and binding - with
	# the path's names, so the blocks can be laid out in tree order below.
	blocks = []
	# An optional field's line goes out commented, with the constraint it came
	# from, since the self-check below cannot see a comment.
	commented = []
	for i, c in enumerate(cons):
		tyname = c.ty if c.ty is not None else "any"
		if unwritable(c) or (has_wild(c) and not fill[i]):
			wild.append((_schema_text(c.path), tyname))
			continue
		# A filled wildcard emits in dotted form, targeting the materialized
		# instance - by its value when the materializing line has one.
		# Rebuilt from the parsed segments, not by cutting text out of the
		# path: the same path can be written several ways, and only the
		# segments say what it means. Otherwise the schema's own spelling.
		values = parent_values if must_exist(c) else commented_values
		under_valued_parent = any(
			c.segs[k - 1].selector is None and tuple(names_of(c.segs[:k])) in values
			for k in range(1, len(c.segs))
		)
		# A name with a newline has no verbatim spelling on a binding line;
		# the segment renderer escapes it, so such a path goes through there
		# whether or not it was filled.
		# A value after a last-segment selector is ignored, so a default there
		# goes on the bare path: the line materializes the instance, and
		# validation below decides whether the default names the one selected.
		# The schema's own spelling is kept when a file line reads it back as
		# the same path. A selector body holding a `#` is fine in a lookup and
		# opens a comment on a file line, so that one goes through the renderer.
		last = c.segs[-1]
		selects_by_value = c.default_text is not None and last.selector is not None and last.selector[0] == "val"
		if selects_by_value:
			path = _gen_path_text(c.segs[:-1] + [_Segment(last.name, last.name_src, None, last.star)], values)
		elif fill[i] or under_valued_parent or not _path_reads_back(c.path, c.segs):
			path = _gen_path_text(c.segs, values)
		else:
			path = c.path
		if path is None:
			_vdiag(
				unspellable,
				0,
				"V097",
				"required path can't be generated: " + _schema_text(c.path) + ", because its parent's value has no selector spelling",
			)
			continue
		dval = c.default_text if c.default_text is not None else ""
		if path not in emitted:
			emitted[path] = {dval} if selects_by_value else None
		elif emitted[path] is None or not selects_by_value or dval in emitted[path]:
			continue
		else:
			emitted[path].add(dval)
		block: list[str] = []
		if c.desc is not None:
			block.extend(("## " if line else "##") + line + "\n" for line in c.desc.split("\n"))
		# The annotation is a comment: a newline smuggled in via an allowed
		# string value must not break out of it.
		block.append("## " + _schema_text(_gen_annotation(c, tyname)) + "\n")
		prefix = "" if must_exist(c) else "# "
		if c.default_text is not None:
			line = f"{path}: {_gen_default_text(c.default_text)}\n"
			block.append(prefix + line)
			if not must_exist(c):
				commented.append((i, line))
		else:
			line = f"{path}:\n"
			block.append(prefix + line)
			if not must_exist(c):
				commented.append((i, line))
		blocks.append((tuple(names_of(c.segs)), "".join(block)))
	# Tree order, first appearance first. A schema may list `a.host.srv`
	# before `a`, and emitted as listed with another field between them,
	# `a: x` re-opens `a` and the load hints it (H002) - in the one file meant
	# to show the format at its cleanest. Every prefix is ranked by where it
	# first appears, so a parent's block comes before its children's, siblings
	# keep schema order, and a schema already in tree order is unchanged.
	rank: dict[tuple[str, ...], int] = {}
	for names, _ in blocks:
		for k in range(1, len(names) + 1):
			rank.setdefault(names[:k], len(rank))
	# A parent's key is a prefix of its children's, and a shorter key sorts
	# first; the sort is stable, so two blocks on one path keep their order.
	blocks.sort(key=lambda b: tuple(rank[b[0][:k]] for k in range(1, len(b[0]) + 1)))
	for n, (_, text) in enumerate(blocks):
		if n > 0:
			out.append("\n")
		out.append(text)
	# Cycle-cut mounts last: their "type" column names the fragment that
	# belongs at the path.
	wild.extend(cuts)
	if wild:
		if blocks:
			out.append("\n")
		out.append("## These paths need an instance name, so they weren't generated:\n")
		for path, tyname in wild:
			out.append(f"##   {path}   {tyname}\n")
	if unspellable:
		return "", unspellable
	text = "".join(out)
	if not no_banner:
		if text:
			text += "\n"
		text += GEN_BANNER
	# The output promises to validate clean against the schema that produced it,
	# so check that here rather than trusting each branch above. A `default`
	# outside its own field's constraints is the schema's fault, and the author
	# should hear about it instead of getting a starter config that fails the
	# first time it is checked. The one sanctioned shortfall is a V007 for a
	# repeat lower bound of 2+: generating that many identical lines merges
	# them into one. A lower bound of 1 is a must-exist path like any other,
	# so its V007 is a fault.
	# The load comes first, in the order `check --schema` prints: a line that
	# does not load is refused even when validation happens to pass without it.
	gdoc = Document.parse(text)
	bad = [
		Diagnostic(0, Severity.Error, f"generated text doesn't load: {d.code} {d.message}", "V097")
		for d in gdoc.diagnostics()
		if d.severity == Severity.Error
	]
	bad += [
		Diagnostic(0, Severity.Error, "generated value fails the schema that produced it: " + d.message, "V097")
		for d in gdoc.validate(schema)
		if d.severity == Severity.Error and not (d.code == "V007" and _v007_sanctioned(d.message))
	]
	# A commented default fails the same check once someone uncomments it. Each
	# line is read back alone and only its value is checked: uncommenting every
	# line at once would pair a valued parent with a dotted child, which names
	# a second instance, and fault a schema whose lines each work. The value is
	# found through the field's own path, the way validation finds it, so a
	# default naming another instance than the path selects is caught here as
	# it is for a required field.
	for i, line in commented:
		one = Document.parse(line)
		bad += [
			Diagnostic(0, Severity.Error, f"generated text doesn't load: {d.code} {d.message}", "V097")
			for d in one.diagnostics()
			if d.severity == Severity.Error
		]
		if not one.arena[_ROOT].children:
			continue
		ctxs: list = []
		one._v_contexts([_ROOT], cons[i].segs, 0, ctxs)
		nodes = [n for _, f in ctxs for n in f]
		if not nodes:
			path = _schema_text(cons[i].path)
			bad.append(Diagnostic(0, Severity.Error, "generated value fails the schema that produced it: default doesn't name the instance its path selects: " + path, "V097"))
			continue
		found: list[Diagnostic] = []
		for n in nodes:
			one._v_node(cons[i], n, found)
		bad += [
			Diagnostic(0, Severity.Error, "generated value fails the schema that produced it: " + d.message, "V097")
			for d in found
			if d.severity == Severity.Error
		]
	if bad:
		return "", bad
	return text, []


# Ceiling on how many fields one schema may expand to. Fragments that mount
# each other at more than one path multiply, so a short schema can otherwise
# ask for more output than the machine can hold; past this the generator
# reports a schema fault rather than running until something breaks.
_GEN_MAX_FIELDS = 10000

# Footer telling whoever opens the generated file what the format is and where
# its spec lives. It is output, so every binding emits these bytes exactly; the
# Legal line names SHCL as its subject so it cannot be read as a claim over the
# config it sits in. Public because a program that creates a config file of its
# own writes the same block, and a second copy of a byte-for-byte contract
# drifts.
GEN_BANNER = (
	"##\n"
	'## This config file format is SHCL.\n'
	'## "Simple Hierarchical Config Language"\n'
	"##    Format   3.0\n"
	"##    Home     https://github.com/yottacore/shcl\n"
	"##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n"
	"##    Legal    SHCL is Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]. License: MIT. No warranty.\n"
	"##\n"
)

# The format major the info block names. It moves with the format, not with the
# package: a file says which rule set it was written for, and nothing else does.
# The banner's Syntax link names the tag that opened this major, and moves with
# it.
FORMAT_MAJOR = 3

# The format minor. A minor adds syntax, and a file of an older minor of the
# same major reads the same under it.
FORMAT_MINOR = 0

# Every format shcl knows, oldest first, as (name, format) rows. A format's own
# row comes first, and the rows after it name the other spellings it goes by:
# each dev snapshot a consumer pinned, by its commit's first 3 characters,
# reads as the pin format it falls in. The order is the order the formats were
# published in. A release before 3.0 is named for the earliest version that
# read it, and pre-releases fold into their release.
FORMAT_NAMES: tuple[tuple[str, str], ...] = (
	("1.0", "1.0"),
	("1.1", "1.1"),
	("2.0", "2.0"),
	("3.0-1f8", "3.0-1f8"),
	("3.0-871", "3.0-1f8"),
	("3.0-30d", "3.0-30d"),
	("3.0-0c9", "3.0-30d"),
	("3.0-00f", "3.0-30d"),
	("3.0-f2a", "3.0-30d"),
	("3.0-b10", "3.0-b10"),
	("3.0-f8e", "3.0-f8e"),
	("3.0-a37", "3.0-a37"),
	("3.0-231", "3.0-a37"),
	("3.0-9ef", "3.0-9ef"),
	("3.0-ea0", "3.0-9ef"),
	("3.0-a65", "3.0-a65"),
	("3.0-217", "3.0-a65"),
	("3.0-a01", "3.0-a65"),
	("3.0", "3.0"),
)

# The start of the stamp a save writes, up to the format's name. Its read takes
# `3` as beta1's row wrote it, `3.0`, and a pin such as `3.0-a37`, as it does
# after FORMAT_LINE_HEAD.
STAMP_HEAD = "## SHCL format "

# The whole stamp for this format.
STAMP_LINE = "## SHCL format 3.0"

# The start of the block's version line, up to the number. migrate matches on
# this and reads the digits after it, so a later major can still tell an older
# file from one of its own.
FORMAT_LINE_HEAD = "##    Format   "

# The whole version line, as the block has it. A program writing a config of
# its own emits GEN_BANNER, which includes this; migrate appends this line on
# its own to a file it rewrote, since that file has no block to add it to and
# inventing one would write bytes the document does not hold.
FORMAT_LINE = "##    Format   3.0"

# The start of a line naming the file's schema, written like the Format line,
# for check and for editors: `##    Schema   ./app.schema.shcl`.
SCHEMA_LINE_HEAD = "##    Schema   "

# Written under FORMAT_LINE on a file migrate actually changed. It is a note for
# whoever opens the file; nothing reads it back.
MIGRATED_LINE = "##    Migrated from SHCL 2.x."

# The info block's first two text lines. set_banner finds an old block by the
# first, which no release has worded differently.
_BANNER_TITLE = "## This config file format is SHCL."
_BANNER_NAME = '## "Simple Hierarchical Config Language"'

# The names on the info block's own lines, in any release. set_banner keeps
# every other line it finds in a block.
_BANNER_FIELDS = ("Format", "Home", "Syntax", "Legal")


def _v007_sanctioned(message):
	"""Whether a V007 from the self-check is the sanctioned kind: its message
	ends `: N not in LO..HI`, and LO is 2 or more."""
	_, sep, rest = message.rpartition(" not in ")
	lo = rest.split("..", 1)[0]
	return bool(sep) and lo.isdigit() and int(lo) >= 2


def _gen_selector_text(v):
	"""The selector body that picks out the instance a line `name: v` makes, or
	None when no body can. It is built from the element the reader takes out
	of that line's value, and each candidate is scanned back the way a file
	line is scanned, so none of the scanner's rules is copied here to go stale.
	That copy was the cause twice: an all-digit body past 64 bits, and a
	quoted array element written as the body. The spelling the value was
	written in goes first. A selector matches one plain value, never an array,
	so an array has no body."""
	spelled = _gen_default_text(v)
	tok = Tokens()
	tokenize_value(spelled, 0, Rules.Current, tok)
	if len(tok.elements) != 1 or tok.array is not None:
		return None
	only = tok.elements[0]
	text = _piece_text(only, tok.src)
	tries = []
	if only.quote is Quote.Single or only.quote is Quote.Double:
		tries.append((tok.src[tok.value[0]:tok.value[1]].decode("utf-8", "surrogatepass"), True))
	tries += [(text, False), (_quote_text(text), True)]
	for body, quoted in tries:
		if _selector_reads_back(body, text, quoted):
			return body
	return None


def _selector_reads_back(body, text, quoted):
	"""Whether body between parens on a file line reads back as a value
	selector for text, quoted or bare as asked."""
	# The tokenizer reads one line and never sees a line end, so text with a
	# real line break would read back here and then be written across two lines,
	# which is not the same path. A file line cannot hold one, so refuse and let
	# the escaped spelling be tried instead.
	line = f"x({body}):"
	if "\n" in line or "\r" in line:
		return False
	tok = Tokens()
	tokenize(line, ":", False, Rules.Current, tok)
	if tok.comment is not None or tok.misspelled is not None or _path_fault(tok, tok.src) is not None:
		return False
	try:
		segs, _ = _path_of(tok, tok.src)
	except _PathError:
		return False
	return len(segs) == 1 and segs[0].selector == ("val", text, quoted)


def _path_reads_back(path, segs):
	"""Whether a schema path written on a file line reads back as the same
	segments. A lookup path takes spellings a file line does not."""
	# The tokenizer reads one line and never sees a line end, so text with a
	# real line break would read back here and then be written across two lines,
	# which is not the same path. A file line cannot hold one, so refuse and let
	# the escaped spelling be tried instead.
	line = path + ":"
	if "\n" in line or "\r" in line:
		return False
	tok = Tokens()
	tokenize(line, ":", False, Rules.Current, tok)
	if tok.comment is not None or tok.misspelled is not None or _path_fault(tok, tok.src) is not None:
		return False
	try:
		got, _ = _path_of(tok, tok.src)
	except _PathError:
		return False
	return len(got) == len(segs) and all(
		a.name == b.name and a.star == b.star and a.selector == b.selector for a, b in zip(got, segs)
	)


def _gen_path_text(segs, parent_values):
	"""Render parsed segments back as a dotted path, dropping wildcard selectors
	(a generated line targets the one instance it materializes) and quoting a
	name that needs it, so the result is a path the scanner reads back the same.
	A segment whose prefix names a live line with a value selects that
	instance by the value, in place of a wildcard or a bare name. None when a
	selector has no spelling a file line reads back."""
	out = []
	names = []
	for i, s in enumerate(segs):
		if i > 0:
			out.append(".")
		if s.star:
			out.append("*")
		else:
			out.append(_emit_name(s.name))
		names.append(s.name)
		v = parent_values.get(tuple(names))
		if v is not None and i + 1 < len(segs) and (s.selector is None or s.selector[0] != "val"):
			body = _gen_selector_text(v)
			if body is None:
				return None
			out.append(f"({body})")
			continue
		if s.selector is not None:
			if s.selector[0] == "val":
				# The body as the schema meant it: a quoted one stays quoted,
				# and a bare one goes bare when a file line reads it back.
				text = s.selector[1]
				quoted_body = _quote_text(text)
				if not s.selector[2] and _selector_reads_back(text, text, False):
					out.append(f"({text})")
				elif _selector_reads_back(quoted_body, text, True):
					out.append(f"({quoted_body})")
				else:
					return None
			elif s.selector[0] == "idx":
				out.append(f"({s.selector[1]})")
			# a wildcard selector is dropped
	return "".join(out)


def _expand_mounts(sdef):
	"""Inline every fragment mount into a flat constraint list, depth-first in
	schema order, each field's path and segments prefixed by its mount's. A
	mount whose fragment is already expanding (a cycle) stops there and is
	returned as (path, fragment name) for the trailing not-generated block."""
	out: list = []
	cuts = []
	# Work stack of (constraint, mount prefix or None, chain of fragment names
	# being expanded), fields pushed in reverse so they pop in schema order.
	# One frame per mount level recursed to the depth cap, past the frame
	# budget from a deep caller; the chain each job has is what the
	# recursion kept on the call stack.
	work: list = [(c, None, ()) for c in reversed(sdef.cons)]
	while work:
		c, at, chain = work.pop()
		cc = c.clone()
		if at is not None:
			p, s = at
			cc.path = f"{p}.{c.path}"
			cc.segs = list(s) + list(c.segs)
		path = cc.path
		segs = cc.segs
		if len(out) > _GEN_MAX_FIELDS:
			break
		out.append(cc)
		if c.inherits is not None:
			# A chain long enough to outrun the stack, or a mount that
			# re-enters, stops here and is noted instead of expanded.
			if c.inherits in chain or len(chain) >= MAX_DEPTH:
				cuts.append((_schema_text(path), _schema_text(c.inherits)))
			else:
				fcs = sdef.frags.get(c.inherits)
				if fcs is not None:
					below = chain + (c.inherits,)
					work.extend((fc, (path, segs), below) for fc in reversed(fcs))
	return out, cuts


def _edit_distance(a, b, cap):
	# Levenshtein distance capped at `cap`, for the "did you mean" prose (never
	# the code): anything past the cap comes back as cap + 1. Only the band
	# |i - j| <= cap of the table is computed, so a pair costs linear time in
	# the names' length, and a length gap past the cap needs no table at all.
	inf = cap + 1
	if abs(len(a) - len(b)) > cap:
		return inf
	prev = [min(j, inf) for j in range(len(b) + 1)]
	cur = [inf] * (len(b) + 1)
	for i in range(1, len(a) + 1):
		cur[0] = min(i, inf)
		lo = max(i - cap, 1)
		hi = min(i + cap, len(b))
		if lo > 1:
			cur[lo - 1] = inf
		row_min = cur[0]
		for j in range(lo, hi + 1):
			cost = 0 if a[i - 1] == b[j - 1] else 1
			cur[j] = min(prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost, inf)
			if cur[j] < row_min:
				row_min = cur[j]
		if hi < len(b):
			cur[hi + 1] = inf
		# No cell in a later row can come back under this row's minimum.
		if row_min > cap:
			return inf
		prev, cur = cur, prev
	return prev[len(b)]


class _PathNode:
	__slots__ = ("names", "star", "mounts", "sibs")

	def __init__(self):
		self.names = {}
		self.star = None
		# Roots of the fragments that the paths ending here inherit.
		self.mounts = []
		# Legal names under this chain, for "did you mean". Only the top-level
		# nodes reached by names alone have any, since a star or a mount has no
		# one parent chain to suggest under.
		self.sibs = None


class _PathTrie:
	"""The schema's paths as one trie per constraint list - the top-level list
	and each fragment's - in one node list, with node 0 the top-level root. A
	document node is known when its chain reaches any trie node: stars match
	any one name, every prefix of a path is legal, and a chain that goes on
	past a path that inherits a fragment goes on in that fragment's trie. Each
	document node's set comes from its parent's set and its own name, so a
	node costs its name and not its depth. Building every node's chain from
	the root and matching it from the top made the check the square of the
	depth (2026110711492228)."""

	def __init__(self, sdef):
		self.nodes = [_PathNode()]
		# A fragment is only reached through a mount, and only a top-level
		# path can start a chain of them.
		roots = {}
		if any(c.inherits is not None for c in sdef.cons):
			for name in sdef.frags:
				roots[name] = len(self.nodes)
				self.nodes.append(_PathNode())
		self._add(0, sdef.cons, roots, True)
		for name, fcs in sdef.frags.items():
			r = roots.get(name)
			if r is not None:
				self._add(r, fcs, roots, False)

	def _add(self, root, cons, roots, top):
		nodes = self.nodes
		for c in cons:
			at = root
			# No sibling entry for '*' or below it; deeper names are reached
			# through the star.
			named = top
			for s in c.segs:
				named = named and not s.star
				if named:
					if nodes[at].sibs is None:
						nodes[at].sibs = _SuggestNames()
					nodes[at].sibs.push(s.name)
				nxt = nodes[at].star if s.star else nodes[at].names.get(s.name)
				if nxt is None:
					nxt = len(nodes)
					nodes.append(_PathNode())
					if s.star:
						nodes[at].star = nxt
					else:
						nodes[at].names[s.name] = nxt
				at = nxt
			if c.inherits is not None:
				r = roots.get(c.inherits)
				if r is not None:
					nodes[at].mounts.append(r)

	def step(self, pool, lo, hi, name, stamp, pass_):
		"""Append to pool the trie nodes a chain reaches when name follows a
		chain that reached pool[lo:hi]. stamp keeps a node to one entry per
		pass, as two mounts of one fragment reach the same nodes."""
		nodes = self.nodes
		for i in range(lo, hi):
			t = nodes[pool[i]]
			for m in (t, *(nodes[r] for r in t.mounts)) if t.mounts else (t,):
				for k in (m.names.get(name), m.star):
					if k is not None and stamp[k] != pass_:
						stamp[k] = pass_
						pool.append(k)


def _v_suggest(names, name):
	"""Closest legal sibling name (same parent chain, schema order, edit
	distance <= 2) as "; did you mean 'x'?" - or nothing. Prose only, never
	contract. The sibling lists are prebuilt once per validate."""
	best = names.closest(name) if names is not None else None
	if best is None:
		return ""
	return f"; did you mean '{_diag_name(best)}'?"


# How many queries the scan answers before a chain gets its index. A few typos
# in a large section should not pay for indexing it.
_SUGGEST_INDEXED = 16
_SUGGEST_SCANS = 16


class _SuggestNames:
	"""The legal names under one parent chain, each once, in schema order.
	Every unknown field used to be compared with every sibling, and the list
	held one copy per schema field, so a document whose names all miss cost
	the schema times the document (20260918b item 10). Past the first few
	queries on a chain, each name of up to _SUGGEST_INDEXED characters is filed
	under every spelling it has with up to two characters deleted. Two names
	within edit distance 2 share such a spelling, so a query checks only the
	names its own spellings find. A longer name keeps the scan, filtered by
	length. The spellings are the dict keys themselves here, where the other
	bindings key on a hash of them: a hash written in Python costs more than
	the dict's own."""

	__slots__ = ("names", "seen", "queries", "index", "long", "stamp")

	def __init__(self):
		self.names = []
		self.seen = set()
		self.queries = 0
		self.index = None
		self.long = []
		# The query that last looked at each name, so a name found under
		# several spellings is measured once.
		self.stamp = []

	def push(self, name):
		if name not in self.seen:
			self.seen.add(name)
			self.names.append(name)

	def closest(self, name):
		self.queries += 1
		best = None
		names = self.names

		def consider(i):
			nonlocal best
			dist = _edit_distance(name, names[i], 2)
			if dist <= 2 and (best is None or (dist, i) < best):
				best = (dist, i)

		if self.queries <= _SUGGEST_SCANS:
			for i in range(len(names)):
				consider(i)
		else:
			if self.index is None:
				index: dict = {}
				for i, n in enumerate(names):
					if len(n) > _SUGGEST_INDEXED:
						self.long.append(i)
						continue
					for sp in _deletion_spellings(n):
						lst = index.setdefault(sp, [])
						if not lst or lst[-1] != i:
							lst.append(i)
				self.index = index
				self.stamp = [0] * len(names)
			stamp = self.stamp
			if len(name) <= _SUGGEST_INDEXED + 2:
				for sp in _deletion_spellings(name):
					for i in self.index.get(sp, ()):
						if stamp[i] != self.queries:
							stamp[i] = self.queries
							consider(i)
			for i in self.long:
				if abs(len(names[i]) - len(name)) <= 2:
					consider(i)
		return None if best is None else names[best[1]]


def _deletion_spellings(s):
	"""Each spelling of s with none, one or two of its characters deleted. The
	same spelling can come up more than once."""
	yield s
	for a in range(len(s)):
		one = s[:a] + s[a + 1:]
		yield one
		for b in range(a, len(one)):
			yield one[:b] + one[b + 1:]
