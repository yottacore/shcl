// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

// Package shcl is the Go binding of SHCL: parser, accessor, writer/formatter.
// Single file on purpose - the drop-in story is "copy this file into your tree".
// Behavior is pinned to the Rust reference: the conformance corpus in
// project/conformance/ plus the cicd cross-binding differential check keep the
// two byte-for-byte identical, so any divergence here is a bug by definition.
// Structure deliberately mirrors the reference over Go idiom, so a fix there
// ports here by mechanical diff (parity over idiom - see
// project/style-guide_code.md).
//
// Writing a mapper - the shape of a real consumer that walks a document into
// its own model (the surface is 60+ methods, but a mapper needs about six):
//
//	doc, _ := shcl.LoadAndValidate(text, schemaText, shcl.Standard) // only Strict errs
//	if doc.ErrorCount() > 0 {
//		for _, d := range doc.Diagnostics() { // one combined list: parse + validation
//			log.Printf("line %d: %s: %s", d.Line, d.Code, d.Message)
//		}
//	}
//	// Iterate instances positionally: Count + (i). By-value selectors are
//	// for point lookups; they collapse same-named entities and misread
//	// numeric names, so a mapper walks by index.
//	for i := 0; i < doc.Count("table"); i++ {
//		base := fmt.Sprintf("table(%d)", i)
//		name := doc.ReadString(base).Value // the discriminator
//		// Open (map-shaped) sections: ask what keys exist, in file order.
//		for _, col := range doc.Children(base + ".columns") {
//			path := base + ".columns." + shcl.QuoteSegment(col) // user-typed names are quoted, never spliced bare
//			r := doc.ReadString(path)
//			if r.Status != shcl.Good {
//				log.Printf("line %d: bad column %q", r.Line, col)
//			}
//			_ = r.Value
//		}
//		_ = name
//	}
//	// Verbatim multi-line content (DDL, templates) lives in fenced raw
//	// blocks: ReadRaw returns it byte-for-byte, ReadRawInfo the fence tag.
package shcl

import (
	"errors"
	"fmt"
	"io"
	"math"
	"math/bits"
	"os"
	"path/filepath"
	"reflect"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
	"unicode"
	"unicode/utf8"
)

// ---------------------------------------------------------------------------
// Public surface
// ---------------------------------------------------------------------------

// Strictness is the per-document forgiveness knob. Set once at load.
type Strictness int

const (
	Loose    Strictness = iota // widest read coercions (re-admits currency and friends)
	Standard                   // the default
	Strict                     // any error diagnostic fails the load
)

// StrictnessFromArg accepts the CLI spellings: loose|standard|strict or 1|2|3.
func StrictnessFromArg(s string) (Strictness, bool) {
	switch asciiLower(s) {
	case "loose", "1":
		return Loose, true
	case "standard", "2":
		return Standard, true
	case "strict", "3":
		return Strict, true
	}
	return Standard, false
}

// Severity is how much a diagnostic counts. Only Error fails a strict load; Hint
// flags legal-but-lookalike input.
type Severity int

const (
	SeverityError Severity = iota // fails a strict load
	SeverityHint                  // legal-but-lookalike input
)

// String is the severity as check prints it.
func (s Severity) String() string {
	if s == SeverityHint {
		return "Hint"
	}
	return "Error"
}

// Diagnostic is one parser or validator finding, tied to a source line.
type Diagnostic struct {
	Line     int // 1-based
	Severity Severity
	Message  string
	// Code is the stable machine code (E001.., H001..) identifying the diagnostic
	// kind - the contract; Message is a free, per-binding voice.
	Code string
}

// String is the line FormatDiagnostic gives.
func (d Diagnostic) String() string {
	return FormatDiagnostic(d)
}

// Status is the read sentinel. Empty is informational - the empty value is
// still returned. Ordered by severity so a worst-of aggregate is the largest.
type Status int

const (
	Good     Status = iota // value present and coercible
	Empty                  // path resolved but has no value
	NotFound               // path resolved to no node
	BadType                // value would not coerce to the asked type
	Multiple               // path resolved to more than one node
	BadPath                // the scanner refused the path, or it has a `: value` part
)

// String names the status.
func (s Status) String() string {
	switch s {
	case Good:
		return "Good"
	case Empty:
		return "Empty"
	case NotFound:
		return "NotFound"
	case BadType:
		return "BadType"
	case Multiple:
		return "Multiple"
	case BadPath:
		return "BadPath"
	}
	return "Good"
}

// ValueKind is what the value at a path is, as Kind and ReadKind give it.
// KindEmpty is a field with nothing after the colon, a section's header
// included; `x: []` is a KindArray with no elements. Every value has the Kind
// prefix, since Empty is a read status. The order is every binding's.
type ValueKind int

const (
	KindEmpty ValueKind = iota
	KindScalar
	KindArray
	KindRaw
)

// String names the kind the way the other bindings do, without the prefix.
func (k ValueKind) String() string {
	switch k {
	case KindEmpty:
		return "Empty"
	case KindScalar:
		return "Scalar"
	case KindArray:
		return "Array"
	case KindRaw:
		return "Raw"
	}
	return "ValueKind(" + strconv.Itoa(int(k)) + ")"
}

// SetStatus is what a setter did: SetOk when the write applied, or why it
// wrote nothing. CheckSetPath gives the path's half of it, the reasons up to
// SetUnderArray, without writing. The rest are about the value, so only a
// setter gives them. When both halves are wrong the path's reason wins. New
// values go on the end; the other bindings number them in this order. Every
// value has the Set prefix, since the read statuses share the package and
// BadPath is one of them. Check it rather than assume it: an ignored refusal
// means the save that follows writes a document missing the edit, and reports
// success doing it.
type SetStatus int

const (
	// SetOk: the write applied.
	SetOk SetStatus = iota
	// SetBadPath: an empty path, one the scanner refuses, or one naming a
	// field or instance it would create that has no line reading back as
	// itself. A path that is not valid UTF-8 is one of these.
	SetBadPath
	// SetValueInPath: the path has a `: value` part; a write takes its value
	// separately.
	SetValueInPath
	// SetWildcard: a wildcard; wildcards are query-only.
	SetWildcard
	// SetNoSuchIndex: a `(k)` instance that is not there, and a write never
	// creates one.
	SetNoSuchIndex
	// SetTooDeep: deeper than the nesting cap; the writer never creates past
	// it.
	SetTooDeep
	// SetMultiple: a step matches more than one field; `(k)` or `(value)`
	// picks one.
	SetMultiple
	// SetUnderArray: a field the write would create under one holding an
	// array, which takes no lines under it (E028).
	SetUnderArray
	// SetHasChildren: an array on a field with lines under it, which takes
	// one plain value or none (E028).
	SetHasChildren
	// SetNotFinite: a NaN or infinite float.
	SetNotFinite
	// SetBadDateTime: a datetime the reader would refuse, such as month 13.
	SetBadDateTime
	// SetBadRawInfo: a raw block's info string holds a `#` or a line break.
	SetBadRawInfo
	// SetBadRawBody: a raw block's body has a line ending in a carriage
	// return.
	SetBadRawBody
	// SetBadComment: comment text holding a line break.
	SetBadComment
	// SetNotOneValue: SetLiteral text that is not one value.
	SetNotOneValue
	// SetNotUtf8: value, comment, info or body text that is not valid UTF-8.
	// A Go string can hold any bytes, and a document is UTF-8.
	SetNotUtf8
	// SetOutOfRange: an int past the 64-bit range. Never from Go, whose int64
	// cannot hold one.
	SetOutOfRange
	// SetNoReadBack: any other value that would not read back as itself.
	// None is known.
	SetNoReadBack
	// SetRawBlock: a default of another type at a field holding a raw
	// block. Replacing it would throw the body away, since a body has no
	// one-line comment.
	SetRawBlock
)

// String names the status the way the other bindings do, without the prefix.
func (s SetStatus) String() string {
	switch s {
	case SetOk:
		return "Ok"
	case SetBadPath:
		return "BadPath"
	case SetValueInPath:
		return "ValueInPath"
	case SetWildcard:
		return "Wildcard"
	case SetNoSuchIndex:
		return "NoSuchIndex"
	case SetTooDeep:
		return "TooDeep"
	case SetMultiple:
		return "Multiple"
	case SetUnderArray:
		return "UnderArray"
	case SetHasChildren:
		return "HasChildren"
	case SetNotFinite:
		return "NotFinite"
	case SetBadDateTime:
		return "BadDateTime"
	case SetBadRawInfo:
		return "BadRawInfo"
	case SetBadRawBody:
		return "BadRawBody"
	case SetBadComment:
		return "BadComment"
	case SetNotOneValue:
		return "NotOneValue"
	case SetNotUtf8:
		return "NotUtf8"
	case SetOutOfRange:
		return "OutOfRange"
	case SetNoReadBack:
		return "NoReadBack"
	case SetRawBlock:
		return "RawBlock"
	}
	return "SetStatus(" + strconv.Itoa(int(s)) + ")"
}

// WriteStatus says why a write failed, so a program can tell a missing folder
// from no permission or a full disk without parsing the message. NotFound and
// Unreadable are FileStatus's names. WriteOk is a write that went through,
// which only C hands back; here a failure is a *WriteError holding one of the
// rest. Every value has the Write prefix, as SetStatus's have Set. New values
// go on the end; the other bindings number them in this order.
type WriteStatus int

const (
	// WriteOk: the write went through.
	WriteOk WriteStatus = iota
	// WriteNotFound: the folder it goes in is not there, or part of the path
	// is a file.
	WriteNotFound
	// WriteUnreadable: UpgradeFile could not read the file as UTF-8 text.
	WriteUnreadable
	// WritePermissionDenied: no permission to write there, or for UpgradeFile
	// to read the file. On windows, also a file another process holds open.
	WritePermissionDenied
	// WriteDiskFull: the disk is full, or the user's quota is.
	WriteDiskFull
	// WriteReadOnly: a read-only filesystem, or write-protected media.
	WriteReadOnly
	// WriteIsDirectory: the path names a directory.
	WriteIsDirectory
	// WriteNotRegular: something at the path that is not a regular file, such
	// as a FIFO or a device.
	WriteNotRegular
	// WriteOther: anything else; the message says what.
	WriteOther
)

// String names the status the way the other bindings do, without the prefix.
func (s WriteStatus) String() string {
	switch s {
	case WriteOk:
		return "Ok"
	case WriteNotFound:
		return "NotFound"
	case WriteUnreadable:
		return "Unreadable"
	case WritePermissionDenied:
		return "PermissionDenied"
	case WriteDiskFull:
		return "DiskFull"
	case WriteReadOnly:
		return "ReadOnly"
	case WriteIsDirectory:
		return "IsDirectory"
	case WriteNotRegular:
		return "NotRegular"
	case WriteOther:
		return "Other"
	}
	return "WriteStatus(" + strconv.Itoa(int(s)) + ")"
}

// WriteError is a failed write: WriteFileAtomic's error, a save's when the
// write fails, and the one inside an *UpgradeError of kind UpgradeIO. Status
// is why; Err is the message, which names the file, and wraps the OS error
// when there is one, so errors.Is still reaches it.
type WriteError struct {
	Status WriteStatus
	Err    error
}

// Error is the message, the same text the error had before it had a status.
func (e *WriteError) Error() string { return e.Err.Error() }

// Unwrap gives the error behind the status, for errors.Is.
func (e *WriteError) Unwrap() error { return e.Err }

// writeFailed is a *WriteError for an OS error, with its reason.
func writeFailed(err error, format string, args ...any) *WriteError {
	return &WriteError{Status: writeStatusOf(err), Err: fmt.Errorf(format, args...)}
}

// osReason is the system's own message out of a path or link error. Those name
// the call and the temp file again, in a message that already names the file,
// and the other three print neither. Only the outer error is opened, so a
// message built around one keeps what it adds.
func osReason(err error) error {
	switch e := err.(type) {
	case *os.PathError:
		return e.Err
	case *os.LinkError:
		return e.Err
	}
	return err
}

// writeStatusOf is the OS error's reason. On windows the system's own code
// goes first, from one table all four bindings share, since each language
// files a held file or a missing network path somewhere different.
func writeStatusOf(err error) WriteStatus {
	var we *WriteError
	if errors.As(err, &we) {
		return we.Status
	}
	if st, ok := osWriteStatus(err); ok {
		return st
	}
	switch {
	case errors.Is(err, os.ErrNotExist), errors.Is(err, syscall.ENOTDIR):
		return WriteNotFound
	case errors.Is(err, os.ErrPermission):
		return WritePermissionDenied
	case errors.Is(err, syscall.ENOSPC), errors.Is(err, syscall.EDQUOT):
		return WriteDiskFull
	case errors.Is(err, syscall.EROFS):
		return WriteReadOnly
	case errors.Is(err, syscall.EISDIR):
		return WriteIsDirectory
	}
	return WriteOther
}

// osWriteStatus is the windows half of writeStatusOf, a hook for the reason
// publishFile is one (shcl_windows.go).
var osWriteStatus = func(error) (WriteStatus, bool) { return WriteOk, false }

// Read is the full-tier read result: value plus status plus the original raw
// text (when the path resolved), so a caller can always recover what was
// actually in the file. Array reads also give one status per slot (element,
// or wildcard instance) in Slots; Status is then the worst slot. Scalar reads
// and the list reads (ReadCount, ReadInstances, ReadChildren) leave Slots nil.
// Line is the 1-based source line of the resolved binding (0 when the path
// did not resolve to one node, or the node was writer-built), so a consumer
// check the schema cannot express can still cite the line. Quoted is true
// when the read's single scalar element was quoted in the source - the escape
// hatch that lets a downstream language reserve `@null` while `"@null"` stays
// a plain string. Arrays, raw blocks, and empties leave it false. A written
// value counts as quoted when a save would quote it. Backtick is true when
// that element was a backtick value: raw text the program decodes itself,
// which SHCL hands back as written. A backtick value counts as quoted too.
type Read[T any] struct {
	Value    T
	Status   Status
	Raw      *string
	Slots    []Status
	Line     int
	Quoted   bool
	Backtick bool
}

// Ok reports whether the author addressed this field at all: Good or Empty.
// Note this deliberately answers differently from the *Or tier, which falls
// back on Empty like any other non-Good read - Ok asks "is this field spoken
// for", GetIntOr asks "do I have a usable value", and an explicitly emptied
// field is the case where those two diverge.
func (r Read[T]) Ok() bool { return r.Status == Good || r.Status == Empty }

func (r Read[T]) at(line int, el *element) Read[T] {
	r.Line = line
	r.Quoted = el != nil && el.quoted()
	r.Backtick = el != nil && el.mark == markBacktick
	return r
}

// Field is one field as a listing shows it: the path that reads exactly that
// field, written the way InstancePaths() writes it, the name as stored, the
// value as Instances() gives it, and the 1-based source line (0 for a node a
// setter built).
type Field struct {
	Path  string
	Name  string
	Value string
	Line  int
}

// LoadError is a failed Strict load: the diagnostics that failed it, plus the
// recovered tree.
type LoadError struct {
	Diagnostics []Diagnostic
	// Document is the tree the parse produced anyway. Recover-and-continue
	// means the diagnostics are the point of a failed strict load, and the
	// tree is what a Standard load would have kept.
	Document *Document
}

// Error summarizes the failure, naming the first few error diagnostics.
func (e *LoadError) Error() string {
	// Name the first few failures right in the message; the bare count made
	// callers dig for information the error was already holding.
	var errs []Diagnostic
	for _, d := range e.Diagnostics {
		if d.Severity == SeverityError {
			errs = append(errs, d)
		}
	}
	msg := fmt.Sprintf("strict load failed: %d error diagnostic(s)", len(errs))
	for i, d := range errs {
		if i == 3 {
			msg += fmt.Sprintf("; +%d more", len(errs)-3)
			break
		}
		msg += fmt.Sprintf("; line %d: %s %s", d.Line, d.Code, d.Message)
	}
	return msg
}

// ZoneKind says how a datetime's zone suffix was written.
type ZoneKind int

const (
	ZoneUTC    ZoneKind = iota // trailing Z
	ZoneOffset                 // +hh:mm / -hh:mm
)

// Zone is a datetime's zone suffix as written.
type Zone struct {
	Kind          ZoneKind
	OffsetMinutes int
}

// DateTime is a local (floating) date/time unless a zone suffix was present.
// Fields mirror what was written: a date-only value has no time, and vice versa.
type DateTime struct {
	HasDate          bool
	Year, Month, Day int
	HasTime          bool
	Hour, Minute     int
	HasSeconds       bool
	Second           int
	Frac             string // fractional-second digits as typed ("" = none)
	Zone             *Zone
}

// String is the canonical spelling, mirroring what was written.
func (dt DateTime) String() string {
	var b strings.Builder
	if dt.HasDate {
		fmt.Fprintf(&b, "%04d-%02d-%02d", dt.Year, dt.Month, dt.Day)
		if dt.HasTime {
			b.WriteByte('T')
		}
	}
	if dt.HasTime {
		fmt.Fprintf(&b, "%02d:%02d", dt.Hour, dt.Minute)
		if dt.HasSeconds {
			fmt.Fprintf(&b, ":%02d", dt.Second)
		}
		if dt.Frac != "" {
			b.WriteByte('.')
			b.WriteString(dt.Frac)
		}
	}
	if dt.Zone != nil {
		if dt.Zone.Kind == ZoneUTC {
			b.WriteByte('Z')
		} else {
			off := dt.Zone.OffsetMinutes
			sign := byte('+')
			if off < 0 {
				sign = '-'
				off = -off
			}
			fmt.Fprintf(&b, "%c%02d:%02d", sign, off/60, off%60)
		}
	}
	return b.String()
}

// FormatFloat renders a float the way the reference does (shortest round-trip
// decimal, never scientific notation) - the cross-binding contract for CLI and
// corpus output.
func FormatFloat(v float64) string {
	if math.IsNaN(v) {
		return "NaN"
	}
	if math.IsInf(v, 1) {
		return "inf"
	}
	if math.IsInf(v, -1) {
		return "-inf"
	}
	return strconv.FormatFloat(v, 'f', -1, 64)
}

// FormatValue gives one value the way SetString writes it after the colon of
// a field it makes, so `k: 2020`, `k: "a b"`, `k: 1,200`. Every scalar setter
// writes its value's text the same way, so FormatValue(FormatFloat(v)) is
// what SetFloat writes, and the same goes for an int, a bool or a datetime's
// text. An overwrite can keep the old value's quote kind instead. ok is false
// when SetString would refuse the text (SetNotUtf8, SetNoReadBack).
func FormatValue(text string) (string, bool) {
	// The setter's own path: the same element, emitter and read-back check.
	v := cellOf(text)
	if !valueReadsBack(&v) {
		return "", false
	}
	return emitValueText(&v)
}

// FormatArray gives an array the way SetStringArray writes it after the colon
// of a field it makes, brackets and all, so `k: [80, "a b", "1,200"]`. One
// element is `[80]` and none is `[]`. An element is quoted where FormatValue
// would leave it bare only for a thousands number, whose comma would split it
// in brackets. Every typed array setter writes its values' texts the same
// way. ok is false when SetStringArray would refuse the texts (SetNotUtf8,
// SetNoReadBack).
func FormatArray(texts []string) (string, bool) {
	// The array setter's own path, as FormatValue is the scalar one's.
	v := arrayCell(texts)
	if !valueReadsBack(&v) {
		return "", false
	}
	return emitValueText(&v)
}

// ---------------------------------------------------------------------------
// In-memory model
// ---------------------------------------------------------------------------
// One rule covers everything: a node is (field-name, value, children); nodes
// merge when (name, value) matches; empty values merge into the wrapper node.

type element struct {
	text string // the logical string: quotes stripped, escapes resolved
	mark mark
}

// mark is how an element was written. The writer keeps the author's quote
// kind where the text allows it, and a backtick value stays in backticks.
type mark int

const (
	markBare mark = iota
	markSingle
	markDouble
	markBacktick
)

func (e *element) quoted() bool {
	return e.mark != markBare
}

// lead is one whole-line comment held as trivia, plus whether a blank line
// preceded it - so a blank between comment-only regions survives the
// round-trip (blank runs collapse to one, same as nodes).
type lead struct {
	text        string
	blankBefore bool
	// Levels deeper than the place it is emitted at. A comment written under
	// the one before it keeps that nesting, so a commented-out block comes
	// back in its shape.
	depth int
	// The source line it was read from, for the save that keeps lines; 0 for
	// one a write made or moved.
	line int
	// A misplaced line kept as written that the settle turned into a comment,
	// since as written it would bind. It is still the user's line, not a
	// comment, so ClearComments and Comments leave it alone.
	kept bool
}

func plainLead(text string) lead {
	return lead{text: text}
}

// isKeptLine: a line the load kept as written, settled or not. The save gate
// counts these (design.md, Kept lines under edits).
func (l *lead) isKeptLine() bool {
	return l.kept || !strings.HasPrefix(l.text, "#")
}

// depthEnt is one comment on a commentDepth chain: its indent and depth.
type depthEnt struct {
	indent string
	depth  int
}

// commentDepth says how many levels past its place a pending line is
// written: the place's own level for a comment no deeper than base, the
// place's own indent, which also starts a new chain; for a deeper one, one
// level under the nearest comment before it whose indent its own extends,
// level with one it equals, or at the place's level when there is none. chain
// holds those comments' indents with their depths, innermost last. A field
// line kept for its value or name goes by the same rule over held, the kept
// lines before it: it holds its level on a reload, so it goes deeper only
// under one of those, which a reload holds open for it. That line then takes
// its place in chain at its own level, so a comment nests under it too
// (2026100218185700). A misplaced line, which has its own indent, sits at the
// place's level and leaves both alone.
func commentDepth(chain, held *[]depthEnt, base, text, indent string) int {
	if strings.HasPrefix(text, " ") || strings.HasPrefix(text, "\t") {
		return 0
	}
	if strings.HasPrefix(text, "#") {
		return chainDepth(chain, base, indent)
	}
	depth := chainDepth(held, base, indent)
	// It is written at its own level, so on a reload nothing at that level or
	// deeper is left for a comment after it to nest under.
	for len(*chain) > 0 {
		top := (*chain)[len(*chain)-1]
		if top.depth < depth && len(indent) > len(top.indent) && strings.HasPrefix(indent, top.indent) {
			break
		}
		*chain = (*chain)[:len(*chain)-1]
	}
	*chain = append(*chain, depthEnt{indent: indent, depth: depth})
	return depth
}

// chainDepth is commentDepth over one chain.
func chainDepth(chain *[]depthEnt, base, indent string) int {
	if !(len(indent) > len(base) && strings.HasPrefix(indent, base)) {
		*chain = append((*chain)[:0], depthEnt{indent: indent})
		return 0
	}
	for len(*chain) > 0 {
		top := (*chain)[len(*chain)-1]
		if top.indent == indent {
			return top.depth
		}
		if len(indent) > len(top.indent) && strings.HasPrefix(indent, top.indent) {
			break
		}
		*chain = (*chain)[:len(*chain)-1]
	}
	depth := 0
	if len(*chain) > 0 {
		depth = (*chain)[len(*chain)-1].depth + 1
	}
	*chain = append(*chain, depthEnt{indent: indent, depth: depth})
	return depth
}

// isField: a pending line kept for what it says, not for where it sits:
// neither a comment nor a misplaced line, which has its own indent.
func isField(text string) bool {
	return !strings.HasPrefix(text, "#") && !strings.HasPrefix(text, " ") && !strings.HasPrefix(text, "\t")
}

// pend is a pending whole-line comment during parse: text, source indent (used
// only to decide whether it hangs on a deeper block), and the blank it consumed.
// ceiling is the shortest incoming indent already checked against it: a later
// check can only hang it from a shorter one, so a longer one skips it.
type pend struct {
	text        string
	indent      string
	blankBefore bool
	ceiling     int
	line        int
}

// pendMark: every pending entry before end has a ceiling at or under indentLen.
type pendMark struct {
	end       int
	indentLen int
}

type valueKind int

const (
	vEmpty valueKind = iota
	vCell            // one scalar, in els[0]
	vArray           // `[a, b]` or a stacked list; `[]` is the empty array
	vRaw
)

type rawValue struct {
	content   string
	info      string
	fenceChar byte
	fenceLen  int
}

type value struct {
	kind valueKind
	els  []element
	raw  *rawValue // behind a pointer: inline, its four fields would ride on every node
}

// display is the spelled-out form; also what selectors match against
// (case-sensitive). An array is its canonical bracket form, so `x: 80` and
// `x: [80]` never display alike.
func (v *value) display() string {
	switch v.kind {
	case vEmpty:
		return ""
	case vCell:
		return v.els[0].text
	case vArray:
		return emitArray(v.els)
	}
	return v.raw.content
}

func (v *value) isEmpty() bool {
	return v.kind == vEmpty
}

type nodeData struct {
	name     string // ASCII-folded to lower; non-ASCII never folds
	value    value
	children []int
	parent   int
	line     int
	starList bool // value built from stacked "- " lines, and written that way
	// Blank-line grouping is the other half of hand-authored layout: set when
	// a blank line preceded this node's binding line (runs collapse to one).
	blankBefore bool
	// This node has decided its src - set by the first source line whose
	// value the node holds, whether or not a string was worth keeping.
	srcSet bool
	// Comment trivia, kept off to the side: most nodes have none, and the
	// four empty containers were a third of every node.
	trivia *trivia
	// Verbatim value text from the source line (after the colon, comment
	// stripped, trimmed) - what a read's Raw hands back. nil when the value
	// was synthesized (writer, stacked list, fence) OR when the spelling is
	// exactly the display form; raw falls back to the display form either way.
	src *string
	// The name as the author wrote it (case unfolded, quotes and escapes
	// resolved) - what AuthoredName() hands back, via authored(). Merged
	// instances keep the first binding's spelling, like Line() and comments.
	// Empty = written exactly like name (the overwhelmingly common case).
	nameSrc string
}

// trivia is comment trivia, verbatim from `#` to end of line. Never part of
// identity or reads; merged instances concatenate leading, first trailing
// wins (later ones demote to leading - a canonical line has room for one).
type trivia struct {
	leading  []lead
	trailing string // empty = none
	// Whole-line comments that followed this node's subtree at a deeper indent
	// than the next binding - they belong to this block, not the next node, so
	// a run trailing a block's last child stays put instead of re-attaching
	// dedented. Emitted after the subtree at this node's depth.
	after []lead
	// Whole-line comments written inside this node's block when no bound child
	// could take them - a header whose children are all commented still owns
	// those lines. Emitted after the subtree one level deeper than this node.
	inside []lead
	// The comments that open this node's block: above its first child and
	// set off from it by a blank, so they are the block's, not the child's.
	// The root's are the top of the file. Emitted after the node's line, one
	// level deeper. Never a kept line but one the settle wrote as a comment,
	// since a run stops at one.
	head []lead
	// Kept lines that sat among this node's stacked list elements, each with
	// the number of elements before it. They keep the list stacked on output,
	// so a line fixed by hand is still inside the list.
	among []amongLead
	// The comment trailing a stacked list item, with the item's index. Like
	// the lines among the items, they keep the list stacked on output.
	notes []itemNote
}

// amongLead is a kept line among a list's elements: how many came before it.
type amongLead struct {
	before int
	lead   lead
}

// itemNote is the comment trailing a stacked list item, and the item's index.
type itemNote struct {
	at   int
	text string
}

func (n *nodeData) leading() []lead {
	if n.trivia == nil {
		return nil
	}
	return n.trivia.leading
}

func (n *nodeData) trailing() string {
	if n.trivia == nil {
		return ""
	}
	return n.trivia.trailing
}

func (n *nodeData) after() []lead {
	if n.trivia == nil {
		return nil
	}
	return n.trivia.after
}

func (n *nodeData) inside() []lead {
	if n.trivia == nil {
		return nil
	}
	return n.trivia.inside
}

func (n *nodeData) head() []lead {
	if n.trivia == nil {
		return nil
	}
	return n.trivia.head
}

func (n *nodeData) among() []amongLead {
	if n.trivia == nil {
		return nil
	}
	return n.trivia.among
}

func (n *nodeData) notes() []itemNote {
	if n.trivia == nil {
		return nil
	}
	return n.trivia.notes
}

func (n *nodeData) trivMut() *trivia {
	if n.trivia == nil {
		n.trivia = &trivia{}
	}
	return n.trivia
}

// authored is the as-authored name spelling; empty nameSrc means "same as name".
func (n *nodeData) authored() string {
	if n.nameSrc == "" {
		return n.name
	}
	return n.nameSrc
}

// spelled stores a name's authored spelling: the empty sentinel when it
// matches the folded name, so the duplicate string never gets allocated.
func spelled(name, nameSrc string) string {
	if nameSrc == name {
		return ""
	}
	return nameSrc
}

// srcMatchesDisplay: true when a source value spelling is exactly the display
// form - the case where src need not be stored, since raw's fallback
// reproduces it.
func srcMatchesDisplay(v *value, s string) bool {
	switch v.kind {
	case vEmpty:
		return s == ""
	case vRaw:
		return s == v.raw.content
	case vCell:
		return s == v.els[0].text
	}
	return s == v.display()
}

// Document is a parsed SHCL document: the tree, its diagnostics, and its
// strictness level. The zero value is an empty document at Standard, the same
// as New().
type Document struct {
	arena      []nodeData
	diags      []Diagnostic
	strictness Strictness
	orphans    []lead // top-level comments after the last binding line
	// Lines or values parsing dropped that canonical output cannot re-emit
	// (bad indentation, an unusable selector, past the depth cap, ...).
	// Content-malformed lines are NOT counted - they are retained as trivia
	// and survive a save. LostCount() serves it; SaveFile() gates on it.
	lost int
	// How many kept lines the document must still write: the load's, plus a
	// merged layer's, less those design.md's kept-lines table lets an edit
	// take. Fewer in the tree than this counts as lost.
	keptOwed int
	// Built on the first path lookup and kept current by the writer (a new
	// child appends, a removed one unlinks); only a merge drops it. Without it
	// every lookup scans the parent's children, so a flat document read or
	// written key by key was quadratic. Reads may run concurrently, so the
	// build is guarded and the pointer is atomic; a write is exclusive anyway.
	index   atomic.Pointer[nameIndex]
	indexMu sync.Mutex
	// probe is set only on the document a default form checks values against,
	// never on one a caller holds: setValue stops once the value is judged, so
	// a probe is never written. probeDoc is built on the first default form
	// that finds its path already there.
	probe    bool
	probeDoc *Document
	// kept: holds a misplaced line kept as written, so edits have to settle it.
	kept bool
	// arrays: holds an array line kept for the lines under it (E028), which
	// an edit can leave with none.
	arrays bool
	// bracketed: every list has been put in brackets by a merge, so the next
	// one only has the nodes it brings or visits to do.
	bracketed bool
	// What the last settle's kept lines were modeled through, and a sum of
	// it, so an edit that changes none of it skips the settle. Removing a
	// block above all of it goes unseen, which leaves kept set with no such
	// line left: the next check costs the same, and nothing is wrong.
	keptNear []nearNode
	keptSum  uint64
	// walked: a kept line with an index in its path was judged by the
	// instances written before it, which can sit anywhere above it, so every
	// edit settles while one is held.
	walked bool
	// The parse's multi-line bindings, from the binding line to the last line
	// each took. Edits leave it alone; only a reparse reads it.
	ends [][2]int
	// Each line counted in lost, once per count, when the parse was asked for
	// them. Only a reparse reads it.
	dropped []int
	// The text a load kept for ToTextKeepLines(), and empty when that text was
	// already canonical, since the canonical form is then the one that keeps
	// its lines. A merge drops it: the layer's lines are not this text's. Nil
	// when none was kept.
	source *string
	// What a save checks the bytes at its path against. A merge keeps it,
	// since the file under the merged document is still the one the load
	// read. A save records what it wrote, so a save is a write like any edit.
	// Nil until a load reads a file or a save writes one.
	file *seenBytes
	// newer: the text named a newer format than this one (H006), so its lines
	// may read differently there, and a save refuses. A merge takes a layer's.
	newer bool
	// zero: settles a zero-value Document into New()'s empty tree on the
	// first call, so `var d Document` works. A Once, since reads may run
	// concurrently and the first of them on a zero value writes.
	zero sync.Once
}

// ready makes a zero-value Document what New() returns. Every exported
// method, and every exported call that takes a Document, calls it first. A
// nil one is left to fail where it did.
func (d *Document) ready() {
	if d == nil {
		return
	}
	d.zero.Do(func() {
		if d.arena == nil {
			d.arena = []nodeData{{}}
			d.strictness = Standard
		}
	})
}

// nameIndex is the first child of each (parent, name), chained on to the next
// same-named sibling, plus the chain tail so an append is O(1). A hash
// collision chains a stranger in; the lookup checks the name, so the chain is
// only ever a superset.
type nameIndex struct {
	first    map[uint64]int
	last     map[uint64]int
	nextSame []int // per node; nilNode ends the chain
}

const nilNode = -1

func (ix *nameIndex) append(key uint64, node int) {
	for len(ix.nextSame) <= node {
		ix.nextSame = append(ix.nextSame, nilNode)
	}
	ix.nextSame[node] = nilNode
	if prev, seen := ix.last[key]; seen {
		ix.nextSame[prev] = node
	} else {
		ix.first[key] = node
	}
	ix.last[key] = node
}

// unlink walks the chain to find the predecessor; a chain is one name's
// siblings.
func (ix *nameIndex) unlink(key uint64, node int) {
	head, hit := ix.first[key]
	if !hit {
		return
	}
	next := ix.nextSame[node]
	if head == node {
		if next == nilNode {
			delete(ix.first, key)
			delete(ix.last, key)
		} else {
			ix.first[key] = next
		}
	} else {
		c := head
		for c != nilNode && ix.nextSame[c] != node {
			c = ix.nextSame[c]
		}
		if c == nilNode {
			return
		}
		ix.nextSame[c] = next
		if next == nilNode {
			ix.last[key] = c
		}
	}
	ix.nextSame[node] = nilNode
}

func nameKey(parent int, name string) uint64 {
	h := newFnv()
	h.dec(parent)
	h.byte(0xFF)
	h.bytes(name)
	return h.h
}

const root = 0

// dead is the stack entry for a binding line that was skipped: it still owns
// its indent level, so the lines written under it are skipped with it instead
// of re-parenting one level up.
const dead = -1

// unopened is the stack entry for a line whose indent matched no open level
// (E012): never a level a sibling can bind at, but deeper lines are still
// under it. It sits on top of the levels open before it without closing any
// of them.
const unopened = -2

// lazy is the stack entry for a field line refused for its value alone (E017,
// E019, E023, E025) or for a bare name that still reads (E014): it binds
// nothing, but its path is fine, so the first line that binds under it opens
// the path as `name:` would and binds there.
const lazy = -3

// lazyLevel is a lazy level's line, for opening it: the stack entry it sits
// at, its path, and how many pending lines go with it, its own included.
type lazyLevel struct {
	at     int
	segs   []segment
	line   int
	indent string
	pend   int
	depth  int
}

// foldNodeInto merges a later instance into an earlier one under the in-file
// merge rule: children and trivia move over, first trailing wins (a second
// demotes to a leading line), first spelling stays. The caller drops the loser
// from the parent's child list; it keeps its arena slot, unreferenced. It also
// calls sortItemLines before anything reads those lines in order: the parser once,
// after its last fold, since a list repeated 80,000 times was sorted each time (2026122215024809).
func foldNodeInto(arena []nodeData, survivor, loser int) {
	kids := arena[loser].children
	arena[loser].children = nil
	for _, k := range kids {
		arena[k].parent = survivor
	}
	// The lines that opened the loser's block sit right above its first
	// child, which now follows the survivor's last one.
	if sk := arena[survivor].children; len(sk) > 0 {
		if lt := arena[loser].trivia; lt != nil && len(lt.head) > 0 {
			at := arena[sk[len(sk)-1]].trivMut()
			// Set off, or they'd read as that last child's own.
			lt.head[0].blankBefore = true
			at.after = append(at.after, lt.head...)
			lt.head = nil
		}
	}
	arena[survivor].children = append(arena[survivor].children, kids...)
	if lt := arena[loser].trivia; lt != nil {
		arena[loser].trivia = nil
		st := arena[survivor].trivMut()
		st.leading = append(st.leading, lt.leading...)
		openAgain(lt.head)
		st.head = append(st.head, lt.head...)
		if lt.trailing != "" {
			if st.trailing == "" {
				st.trailing = lt.trailing
			} else {
				st.leading = append(st.leading, plainLead(lt.trailing))
			}
		}
		st.after = append(st.after, lt.after...)
		openAgain(lt.inside)
		st.inside = append(st.inside, lt.inside...)
		st.among = append(st.among, lt.among...)
		st.notes = append(st.notes, lt.notes...)
	}
}

// openAgain puts a blank above the comments that open a block again, whether a field follows them or not. It keeps them apart from what the block has already, and a field that a set adds there then reads the same as in a load of the kept lines (2026122423040256). Beside a kept line they stay as built.
func openAgain(lines []lead) {
	for i := range lines {
		if lines[i].isKeptLine() {
			return
		}
	}
	if len(lines) > 0 {
		lines[0].blankBefore = true
	}
}

// ownBlank: a fold's comments go right above the node's line, so the node's blank goes above them, or it would set them off as the field above's (2026122412513590). Kept lines stay as built.
func ownBlank(nd *nodeData) {
	if !nd.blankBefore || len(nd.leading()) == 0 {
		return
	}
	for k := range nd.trivia.leading {
		if nd.trivia.leading[k].isKeptLine() {
			return
		}
	}
	nd.trivia.leading[0].blankBefore = true
	nd.blankBefore = false
}

// ownRun: comments between a header and its raw block go above the header, so neither the header's blank nor one among them may set any of them off (2026122420095423). Kept lines stay as built.
func ownRun(nd *nodeData) {
	if nd.value.kind != vRaw {
		return
	}
	at := -1
	for k := range nd.leading() {
		l := &nd.trivia.leading[k]
		if l.isKeptLine() {
			return
		}
		if at < 0 && (l.line == 0 || l.line > nd.line) {
			at = k
		}
	}
	if at < 0 {
		return
	}
	for k := at; k < len(nd.trivia.leading); k++ {
		if k > 0 {
			nd.trivia.leading[k].blankBefore = false
		}
	}
	ownBlank(nd)
}

// sortItemLines puts the lines among a list's items and the comments on them back in item order after another list's went on the end.
func sortItemLines(nd *nodeData) {
	if t := nd.trivia; t != nil {
		sort.SliceStable(t.among, func(i, j int) bool { return t.among[i].before < t.among[j].before })
		sort.SliceStable(t.notes, func(i, j int) bool { return t.notes[i].at < t.notes[j].at })
	}
}

// settleBlock files a block's comments where a reload does, in place. A
// block's inside comments are written after its last child's block, at that
// child's level, so a reload files them as the last child's own. A child's
// comments at its own level sit right above the next sibling, so a reload
// files them as that sibling's leading ones, from the first one at that level
// on. The load runs this once the tree is final; a merge, a new child and the
// writer's fold run it where they change a child list, or the next step comes out
// differently depending on whether the file was saved in between. The text
// does not move. from is the first child whose leading list may gain, so a new
// last child costs one pair; it cannot put a fence after an empty binding
// either, so only a full pass looks for one. True when a list joined an empty
// binding, which moves fields under another parent, so a caller holding the
// name index has to drop it.
func settleBlock(arena []nodeData, n, from int) bool {
	joined := from <= 1 && settleFenceTrailing(arena, n)
	settlePairs(arena, n, from)
	// A line the pass above moved off an empty binding no longer holds its
	// join off, and a reload joins it (2026100520243961).
	if from <= 1 && settleFenceTrailing(arena, n) {
		joined = true
		settlePairs(arena, n, 1)
	}
	// After the join, which can take the last child.
	settleHead(arena, n)
	settleInside(arena, n, from)
	settleTail(arena, n)
	return joined
}

// settleTail: a block's lines after its last field, up to the last kept
// line, are restepped from the cut setOff gives, as settleFirstBlank does for
// the footer: that is the cut and the restep a new child's settle makes
// (2026111702420992).
func settleTail(arena []nodeData, n int) {
	if n == root {
		return
	}
	at := n
	if kids := arena[n].children; len(kids) > 0 {
		at = kids[len(kids)-1]
	}
	t := arena[at].trivia
	if t == nil {
		return
	}
	if at == n {
		restepSetOff(t.inside)
		return
	}
	for from, c := range t.after {
		if c.depth == 0 {
			restepSetOff(t.after[from:])
			return
		}
	}
}

// settleHead: a block with no child left has no first child for its opening
// lines to sit above, and a reload files them as the lines inside it. The
// root's go to the footer, in settleFirstBlank.
func settleHead(arena []nodeData, n int) {
	if n == root || len(arena[n].children) > 0 {
		return
	}
	if t := arena[n].trivia; t != nil && len(t.head) > 0 {
		t.inside = append(t.head, t.inside...)
		t.head = nil
	}
}

// setOff gives how many of a run of lines above a field line are set off
// from it: the comments before the first kept line, up to the last one a
// blank sets off from the line below it. Those are the node above's, or the
// parent's (design.md, Lines an edit takes from their node). at gives each
// line's (is a comment, has a blank above), and blank is the field line's
// blank.
func setOff(n int, blank bool, at func(int) (bool, bool)) int {
	cut := 0
	for i := 0; i < n; i++ {
		comment, above := at(i)
		if above && i > 0 {
			cut = i
		}
		if !comment {
			return cut
		}
	}
	if blank && n > 0 {
		cut = n
	}
	return cut
}

// settleInside: a block's inside comments go to its last child's own, where a reload files them. A no-op with no children.
func settleInside(arena []nodeData, n, from int) {
	kids := arena[n].children
	if len(kids) == 0 {
		return
	}
	if t := arena[n].trivia; t != nil && len(t.inside) > 0 {
		// Comments alone in an instance of the block are the block's own, and a blank keeps them off that child (2026122423040256). Beside a kept line they stay as built, and from is 0 for a setter's first field under one.
		if from > 0 && allComments(t.inside) {
			t.inside[0].blankBefore = true
		}
		kt := arena[kids[len(kids)-1]].trivMut()
		kt.after = append(kt.after, t.inside...)
		t.inside = nil
	}
}

func allComments(lines []lead) bool {
	for _, l := range lines {
		if !strings.HasPrefix(l.text, "#") {
			return false
		}
	}
	return true
}

// settlePairs files the lines between 2 children as a reload files them,
// from child from on: a child's comments at its own level go above the next
// sibling, but for a run set off from it by a blank, which stays the child's.
// The first child does the same with the lines that open the block.
func settlePairs(arena []nodeData, n, from int) {
	start := from
	if from <= 1 {
		start = 0
	}
	owner := n
	if start > 0 {
		owner = arena[n].children[start-1]
	}
	for i := start; i < len(arena[n].children); i++ {
		next := arena[n].children[i]
		refilePair(arena, owner, next)
		owner = next
	}
}

// refilePair is settlePairs for the lines above child next alone. owner is
// what comes before it, the previous child or else the parent: the run is the
// lines that open the parent's block, or the previous child's trailing lines
// from the first at its own level, then the child's leading lines. Only lines
// that change sides move.
func refilePair(arena []nodeData, owner, next int) {
	opens := arena[next].parent == owner
	var up []lead
	at := 0
	if t := arena[owner].trivia; t != nil {
		if opens {
			up = t.head
		} else {
			for at < len(t.after) && t.after[at].depth != 0 {
				at++
			}
			up = t.after[at:]
		}
	}
	plen := len(up)
	ld := arena[next].leading()
	if plen+len(ld) == 0 {
		return
	}
	// A kept line the settle wrote as a comment is set off as the comment a
	// reload reads it as.
	cut := setOff(plen+len(ld), arena[next].blankBefore, func(k int) (bool, bool) {
		var l *lead
		if k < plen {
			l = &up[k]
		} else {
			l = &ld[k-plen]
		}
		return strings.HasPrefix(l.text, "#"), l.blankBefore
	})
	if cut == plen {
		return
	}
	ot := arena[owner].trivMut()
	list := &ot.after
	if opens {
		list = &ot.head
	}
	nt := arena[next].trivMut()
	if cut < plen {
		moved := append(append([]lead(nil), (*list)[at+cut:]...), nt.leading...)
		*list = (*list)[: at+cut : at+cut]
		nt.leading = moved
		return
	}
	*list = append(*list, nt.leading[:cut-plen]...)
	nt.leading = append([]lead(nil), nt.leading[cut-plen:]...)
	restep(nt.leading)
}

// setOffTail: true when child pos of kids has lines under its block at its own level that a blank sets off from what follows, so they are its own.
func setOffTail(arena []nodeData, kids []int, pos int, below bool) bool {
	nd := &arena[kids[pos]]
	if !ownTail(nd) {
		return false
	}
	if blankUnder(arena, kids, pos, below) {
		return true
	}
	if pos+1 < len(kids) {
		return false
	}
	for _, l := range nd.after() {
		if l.blankBefore {
			return true
		}
	}
	return false
}

// blankUnder: true when child pos of kids has a blank under it. below is the answer for the block they're in, which the last one takes.
func blankUnder(arena []nodeData, kids []int, pos int, below bool) bool {
	if pos+1 >= len(kids) {
		return below
	}
	nd := &arena[kids[pos+1]]
	if lead := nd.leading(); len(lead) > 0 {
		return lead[0].blankBefore
	}
	return nd.blankBefore
}

// blankInside: true when a blank is right under a node's header, or under its first field's, and so on down.
func blankInside(arena []nodeData, n int) bool {
	nd := &arena[n]
	for len(nd.children) > 0 && len(nd.leading()) == 0 && len(nd.head()) == 0 {
		nd = &arena[nd.children[0]]
		if lead := nd.leading(); len(lead) > 0 && lead[0].blankBefore || len(lead) == 0 && nd.blankBefore {
			return true
		}
	}
	return false
}

// blankFooter is blankUnder for the last top-level field. A stamp doesn't count, since a save adds it.
func blankFooter(orphans []lead) bool {
	return len(orphans) > 0 && orphans[0].blankBefore && !strings.HasPrefix(orphans[0].text, StampHead)
}

// setOffTails puts a blank under each child in tails, whose own lines another field now follows, so they stay its own.
func setOffTails(arena []nodeData, parent int, tails map[int]bool) {
	kids := arena[parent].children
	for i := 0; i+1 < len(kids); i++ {
		if tails[kids[i]] {
			blankOver(&arena[kids[i+1]])
		}
	}
}

// ownTail: true when a node has lines under its block at its own level.
func ownTail(nd *nodeData) bool {
	for _, l := range nd.after() {
		if l.depth == 0 {
			return true
		}
	}
	return false
}

// blankOver: a blank above the node's comments, else above its line.
func blankOver(nd *nodeData) {
	if nd.trivia != nil && len(nd.trivia.leading) > 0 {
		nd.trivia.leading[0].blankBefore = true
	} else {
		nd.blankBefore = true
	}
}

// settleFenceTrailing: a raw block after an empty binding of its name is
// written with the fence on the binding's line, where no comment can follow
// it, so the emitter writes its trailing comment on a line of its own above,
// after the node's blank. A reload files that line as a leading comment, so
// file it there now. True when a list joined an empty binding.
func settleFenceTrailing(arena []nodeData, n int) bool {
	fenced := func(nd *nodeData) bool { return nd.value.kind == vRaw && nd.trailing() != "" }
	hit := false
	for _, c := range arena[n].children {
		if fenced(&arena[c]) || stacks(&arena[c]) {
			hit = true
			break
		}
	}
	if !hit {
		return false
	}
	empties := map[string]int{}
	lists := map[string][]int{}
	var folded []int
	for _, c := range arena[n].children {
		unstackJoined(arena, lists[arena[c].name], c)
		nd := &arena[c]
		if stacks(nd) {
			lists[nd.name] = append(lists[nd.name], c)
		}
		e, seen := empties[nd.name]
		switch {
		case fenced(nd) && seen:
			trailingToLeading(nd)
		case stacks(nd) && seen:
			if foldListIntoEmpty(arena, e, c) {
				folded = append(folded, c)
			}
		case nd.value.isEmpty():
			if !seen {
				empties[nd.name] = c
			}
		}
	}
	if len(folded) == 0 {
		return false
	}
	// In the list's own order, so one pass takes them out.
	keep := arena[n].children[:0]
	for _, c := range arena[n].children {
		if len(folded) > 0 && folded[0] == c {
			folded = folded[1:]
		} else {
			keep = append(keep, c)
		}
	}
	arena[n].children = keep
	return true
}

// unstackJoined: a field written from its kept array line (E028) after a stacked list of that value. A reload joins the line to the list and puts the fields under it among the items, so the list goes in brackets, which the line joins and opens a field of its own beside (2026112818381427). earlier holds the stacked lists of its name before c.
func unstackJoined(arena []nodeData, earlier []int, c int) {
	if len(earlier) == 0 {
		return
	}
	v, ok := keptHeadValue(&arena[c])
	if !ok {
		return
	}
	name := arena[c].name
	for _, l := range earlier {
		if stacks(&arena[l]) && mergeEq(name, &arena[l].value, name, &v) {
			unstack(&arena[l])
		}
	}
}

// keptHeadValue is the array a field's kept line written in place of its own line binds on a reload, before the lines under it open the field.
func keptHeadValue(nd *nodeData) (value, bool) {
	if !headsBlock(nd) {
		return value{}, false
	}
	leads := nd.leading()
	l := leads[len(leads)-1]
	var tok Tokens
	Tokenize(l.text, ':', false, RulesCurrent, &tok)
	if tok.Array < 0 {
		return value{}, false
	}
	return cellOfTokens(&tok, l.text), true
}

// foldListIntoEmpty: a list after an empty binding of its name, which a
// stacked header would join on a reload. In brackets when it can be. A list
// with fields under it cannot, so it joins that binding here, as a reload
// joins it, when that binding has no field the items would land after. True
// when it joined, and the caller drops it from its parent's children.
func foldListIntoEmpty(arena []nodeData, empty, list int) bool {
	unstack(&arena[list])
	e := &arena[empty]
	if !stacks(&arena[list]) || !e.value.isEmpty() || len(e.children) != 0 || len(e.after()) != 0 {
		return false
	}
	arena[empty].value = arena[list].value
	arena[list].value = value{}
	arena[empty].starList = true
	foldNodeInto(arena, empty, list)
	// The binding's lines inside its block now follow the list's fields,
	// where a reload files them. No merge or remove settles this block
	// after the join.
	settleInside(arena, empty, 1)
	return true
}

// stacks: written stacked, a list the file wrote one `- ` item per line, kept
// that way like an author's quotes, or one holding a kept line among its
// items or a comment on one.
func stacks(nd *nodeData) bool {
	if nd.value.kind != vArray || len(nd.value.els) == 0 {
		return false
	}
	return nd.starList || len(nd.among()) > 0 || len(nd.notes()) > 0
}

// unstack: a list after an empty binding of its name cannot be written
// stacked, since its bare header would merge into that binding on a reload.
// It goes in brackets, and the lines among its elements and the comments on
// them go above it, in order, where a reload files what sits there. True when
// it moved any line.
func unstack(nd *nodeData) bool {
	nd.starList = false
	// An item the brackets will quote counts as quoted now, as a setter's
	// does, so a read gives the same answer before the save as after it.
	if nd.value.kind == vArray {
		for i := range nd.value.els {
			if el := &nd.value.els[i]; !el.quoted() {
				el.mark = writerMark(el.text)
			}
		}
	}
	t := nd.trivia
	if t == nil {
		return false
	}
	notes := t.notes
	k := 0
	var orphans []lead
	for _, a := range t.among {
		for k < len(notes) && notes[k].at < a.before {
			orphans = append(orphans, plainLead(notes[k].text))
			k++
		}
		orphans = append(orphans, a.lead)
	}
	for ; k < len(notes); k++ {
		orphans = append(orphans, plainLead(notes[k].text))
	}
	t.among = nil
	t.notes = nil
	adoptHeir(nd, orphans)
	return len(orphans) > 0
}

// heirKind says who gets the lines of something an edit took away
// (design.md, Lines an edit takes from their node).
type heirKind int

const (
	// heirTakes is what takes its place, such as a list for its items.
	heirTakes heirKind = iota
	// heirNext is the next sibling, with none taking its place. Its above is
	// what comes before it now, for refilePair, or dead while its parent's
	// list is rebuilt, which files the lines itself.
	heirNext
	// heirLast is, with neither, the parent's trailing lines, or the footer
	// at the top. Its node is the parent.
	heirLast
)

// spotKind names a lead list something can be taken out of. spotFooter's
// node is the root.
type spotKind int

const (
	spotLeading spotKind = iota
	spotAfter
	spotHead
	spotInside
	spotFooter
)

type heir struct {
	kind  heirKind
	node  int
	above int
}

// places is where nodes sit in their parents' lists, for a loop that asks about many: a walk of the list for each made a load or a remove quadratic (2026122219521686). It walks until that costs as much as the table, so one question stays cheap.
type places struct {
	at     []int
	seen   []bool
	walked int
}

// slot is the node's slot, or -1 when it's not in its parent's list.
func (pl *places) slot(arena []nodeData, node int) int {
	p := arena[node].parent
	if p < 0 || p >= len(arena) {
		return -1
	}
	kids := arena[p].children
	if pl.at == nil {
		pl.walked += len(kids)
		if pl.walked < len(arena) {
			for k, c := range kids {
				if c == node {
					return k
				}
			}
			return -1
		}
	}
	pl.index(arena, p)
	if k := pl.at[node]; k < len(kids) && kids[k] == node {
		return k
	}
	return -1
}

func (pl *places) index(arena []nodeData, p int) {
	if pl.at == nil {
		pl.at, pl.seen = make([]int, len(arena)), make([]bool, len(arena))
	}
	if pl.seen[p] {
		return
	}
	pl.seen[p] = true
	for k, c := range arena[p].children {
		pl.at[c] = k
	}
}

// nextKept is the first slot of p's list from k on that TryRemove hasn't
// emptied. A slot it did has the next one to look at in at.
func (pl *places) nextKept(arena []nodeData, p, k int) int {
	kids := arena[p].children
	for k < len(kids) && arena[kids[k]].parent == dead {
		to := 0
		if pl.at != nil {
			to = pl.at[kids[k]]
		}
		k = maxInt(to, k+1)
	}
	return k
}

type heldSpot struct {
	node int
	spot spotKind
}

// heldLeads is the ends of the lead lists TryRemove is putting lines above, last part first. Only a list's first lines can still change, so the rest waits here rather than move again for each block that goes (2026122220441168).
type heldLeads map[heldSpot][][]lead

// partsInOrder puts what heldLeads has of a list on the end of leads.
func partsInOrder(leads []lead, parts [][]lead) []lead {
	for k := len(parts) - 1; k >= 0; k-- {
		leads = append(leads, parts[k]...)
	}
	return leads
}

// stillFrom is where the lines start that nothing put above the list can
// change: past the first that isn't a comment, which ends what setOff reads,
// and where restep gives them the levels they have whatever comes before.
// block is for the lines at the end of a block, which adopt also reads for
// misplaced ones: those start past a field line and have none. It's the length
// when there's no such place.
func stillFrom(leads []lead, block bool) int {
	first := 0
	for first < len(leads) && strings.HasPrefix(leads[first].text, "#") {
		first++
	}
	at, room := first+1, 0
	for k := first; k < len(leads); k++ {
		if isField(leads[k].text) {
			at, room = k+1, leads[k].depth+1
			break
		}
		if block {
			return len(leads)
		}
		if strings.HasPrefix(leads[k].text, "#") {
			at = k
			break
		}
	}
	for k := at; k < len(leads); k++ {
		l := &leads[k]
		switch {
		case strings.HasPrefix(l.text, "#"):
			if l.depth > room {
				return len(leads)
			}
			room = l.depth + 1
		case isField(l.text):
			room = l.depth + 1
		case block:
			return len(leads)
		}
	}
	return minInt(at, len(leads))
}

// adoptHeir is adopt for what takes the place of what went, which a list's
// settle needs outside a document: right above its line, after its own
// comments, with its blank above them. A blank above a comment among them
// goes, since it would set the heir's own comments off from its line
// (2026112017363707). One above a kept line stays, as kept lines do.
func adoptHeir(nd *nodeData, lines []lead) {
	if len(lines) == 0 {
		return
	}
	for k := range lines {
		if !lines[k].isKeptLine() {
			lines[k].blankBefore = false
		}
	}
	lines[0].blankBefore = nd.blankBefore
	nd.blankBefore = false
	t := nd.trivMut()
	t.leading = append(t.leading, lines...)
}

// bracket: a merge writes a list in brackets.
func bracket(nd *nodeData) {
	if nd.starList || nd.trivia != nil {
		unstack(nd)
	}
}

// trailingToLeading: the trailing comment becomes the last leading line, taking
// the node's blank with it, which is the order the emitter writes them in.
func trailingToLeading(nd *nodeData) {
	t := nd.trivia
	t.leading = append(t.leading, lead{text: t.trailing, blankBefore: nd.blankBefore})
	t.trailing = ""
	nd.blankBefore = false
}

// restepSetOff: a field written after the footer's last kept line takes the
// lines up to it, and the run a blank sets off from it starts again at that
// field's level, as refilePair files it. A reload of the footer files it so
// too (2026111111560900).
func restepSetOff(leads []lead) {
	k := len(leads) - 1
	for k >= 0 && strings.HasPrefix(leads[k].text, "#") {
		k--
	}
	if k < 0 {
		return
	}
	cut := setOff(k+1, false, func(i int) (bool, bool) {
		return strings.HasPrefix(leads[i].text, "#"), leads[i].blankBefore
	})
	if cut > 0 {
		restep(leads[cut:])
	}
}

// settleFirstBlank: the emitter drops a blank before the first thing it
// prints, so a document that kept one there would not survive its own
// canonical form, and a merge or a new first line - where it is no longer
// first - would place a blank nobody wrote. Clear it wherever output starts.
// The lines at the ends are filed as a reload files them first: the last
// top-level field's trailing lines at its own level, and the top of the file
// with no field under it, are the footer.
func settleFirstBlank(arena []nodeData, orphans *[]lead) {
	last := root
	if kids := arena[root].children; len(kids) > 0 {
		last = kids[len(kids)-1]
	}
	if t := arena[last].trivia; t != nil {
		list := &t.after
		at := 0
		if last == root {
			list = &t.head
		} else {
			for at < len(t.after) && t.after[at].depth != 0 {
				at++
			}
		}
		if at < len(*list) {
			moved := append(append([]lead(nil), (*list)[at:]...), *orphans...)
			*list = (*list)[:at:at]
			*orphans = moved
		}
	}
	restepSetOff(*orphans)
	if t := arena[root].trivia; t != nil && len(t.head) > 0 {
		t.head[0].blankBefore = false
	} else if kids := arena[root].children; len(kids) > 0 {
		n := &arena[kids[0]]
		if n.trivia != nil && len(n.trivia.leading) > 0 {
			n.trivia.leading[0].blankBefore = false
		} else {
			n.blankBefore = false
		}
	} else if len(*orphans) > 0 {
		(*orphans)[0].blankBefore = false
	}
}

// MaxDepth is the maximum nesting depth (levels below the document root),
// enforced at load and by the Writer. Deeper lines are skipped with an E016
// error. The cap is what keeps the recursive tree walks (emit, merge, clone)
// safely inside every binding's stack, so a hostile or machine-generated
// document can make a load fail but never crash the consumer.
const MaxDepth = 512

// How much of a file's own name the temporary file beside it borrows, in bytes.
const tmpNameBytes = 64

// ---------------------------------------------------------------------------
// Tokenizer - the one place the lexical rules live
// ---------------------------------------------------------------------------
//
// Every reading of a line's parts goes through Tokenize: the parser's line
// dispatch, the path scanner behind every lookup and setter, the comment and
// comma splits, the element cap, the unterminated-quote check, SetLiteral
// and the CLI's --set split. Seven scanners used to have their own copy of
// these rules, and every scanner defect since July was two of them
// disagreeing. The rules, one sentence each:
//
//   - A piece (a name, a selector body, a value element) is quoted only when
//     its first character is a quote and the next matching quote is the last
//     thing before the piece ends. A backtick quotes a value element the same
//     way, as a raw value. A backslash is plain text everywhere. A piece that
//     began with a quote it never closed is kept literally, and the parser
//     refuses its line (E017).
//   - `◉NAME◉` escapes are read in bare and quoted value text, quoted names
//     and selector bodies, never in a backtick value, a bare name, a comment
//     or a raw block (resolveMarks).
//   - `#` outside quotes and backticks opens a comment, wherever it sits.
//   - A space, a tab and a carriage return are blanks: trimmed at a piece's
//     edge. A bare value or list item may hold spaces; any other whitespace in
//     it, and any at all in an array element or selector body, the parser
//     refuses (E025), along with a quote, a bracket, and a colon with a blank
//     or the end after it.
//   - A bare name is an ASCII letter, then ASCII letters, digits, `-` and `_`.
//     A file line's name that breaks only that rule still reads, up to the
//     separator, a dot, a bracket or a comment, and is marked Misspelled
//     (E014). A `(` right after a name opens a selector, whose bare body runs
//     to the first `)`. A `[` there is the old selector spelling: read the
//     same way, to its `]`, and noted, so the parser refuses it (E029).
//   - A value is split on unquoted commas with a blank, a comment or the end
//     after them, each piece trimmed; any other comma is text (`rw,noatime`).
//     More than one piece outside brackets is a bare comma, which the parser
//     refuses (E026). Inside brackets every comma splits.
//   - A value that starts with `[` is a bracket array: its pieces run to the
//     `]` that closes it, and nothing but a comment may follow. A bare `[` or
//     `]` inside, an empty piece, or no `]` on the line is malformed, which the
//     parser refuses (E019). `[]` is the empty array.
//
// Under RulesV2 the tokenizer reads the 2.x spellings instead, for Migrate:
// every comma splits, a backslash shields the next character in bare and
// single-quoted value text, a bare selector body still runs to its first `]`,
// a separator followed by `[` is the selector sugar, and an open quote
// swallows the rest of the line.
// A quote left open in a line's name half, as in `a[b'c]`, keeps a `#`
// after it as text up to that quote's close. Under the unexported lexPin it reads the
// spellings of the pins from 3.0-1f8 to 3.0-a37, for their conversion step:
// every comma splits, a backslash escapes in double quotes only, a selector
// is in brackets, and a `[` after the separator is plain text.

// Quote is how a piece was quoted. QuoteOpen is a piece that began with a
// quote and never closed with the matching quote as its last character: the
// whole piece is kept literally, quotes and all. QuoteBacktick is a raw
// value, read as written: value elements only.
type Quote int

const (
	QuoteNone Quote = iota
	QuoteSingle
	QuoteDouble
	QuoteBacktick
	QuoteOpen
)

// Piece is one piece of the text: byte offsets of its content. For a quoted
// piece the quotes sit just outside the span; for an open or bare piece the
// span is the trimmed text itself.
type Piece struct {
	Start int
	End   int
	Quote Quote
}

// SegTok is one path segment: its name, an optional (selector) body, and
// whether the name was the bare `*` wildcard (lookups only).
type SegTok struct {
	Name     Piece
	Selector *Piece
	Star     bool
}

// Tokens is the spans of one line, or of one lookup path. Nothing is copied:
// every field is an offset into the text that was tokenized. Tokenize sets
// every field, so a zero Tokens is only a buffer to hand it.
type Tokens struct {
	Segments []SegTok
	// Sep is the offset of the separator (`:` on a line, `=` in --set); -1
	// when the path ran to the end of the text or into a comment.
	Sep int
	// Value is everything after the separator up to the comment, trimmed.
	Value [2]int
	// Elements are the value's comma-separated pieces, empty ones included,
	// each trimmed. For a bracket array, the pieces between the brackets.
	Elements []Piece
	// Array is the offset of the `[` that opens a bracket array, when the
	// value is one; -1 when it is not.
	Array int
	// ArrayFault is where a bracket array stops being well formed (-1 when
	// it does not), and ArrayFaultReason says why (E019).
	ArrayFault       int
	ArrayFaultReason string
	// Comment is the offset of the `#` that opens a trailing comment; -1
	// when there is none.
	Comment int
	// Fault is where the path stopped making sense (-1 when it did not), and
	// FaultReason says why. A faulted line is malformed as a whole (E014).
	Fault       int
	FaultReason string
	// Misspelled is the offset of the first bare name that breaks the
	// spelling rule but still reads, such as `404` or `user name` (E014, with
	// the level held open); -1 when there is none.
	Misspelled int
	// BracketSelector is the offset of the first selector written in
	// brackets, `x[a]`, the old spelling (E029); -1 when there is none. Its
	// body is read as a selector all the same.
	BracketSelector int
	// Cap is the caller's element cap (0 = none): the scan stops as soon as
	// the value holds more elements than this, so a capped parse never builds
	// the array it is going to refuse. Kept across Tokenize calls.
	Cap int
	// Capped is true when the cap stopped the scan; Elements is then
	// incomplete.
	Capped bool
	// Glued is the offset of a `#` that opened a comment against a bare
	// piece's text (H008): `http://h/#frag`, or `#fff` where the piece is
	// empty; -1 when there is none.
	Glued int
}

func (t *Tokens) clear() {
	t.Segments = t.Segments[:0]
	t.Sep = -1
	t.Value = [2]int{0, 0}
	t.Elements = t.Elements[:0]
	t.Array = -1
	t.ArrayFault = -1
	t.ArrayFaultReason = ""
	t.Comment = -1
	t.Fault = -1
	t.FaultReason = ""
	t.Misspelled = -1
	t.BracketSelector = -1
	t.Capped = false
	t.Glued = -1
}

// ElementCount is how many elements the value holds: a quoted piece counts
// even when empty ("" is a real element), an empty bare slot does not.
func (t *Tokens) ElementCount() int {
	n := 0
	for i := range t.Elements {
		if t.Elements[i].Quote != QuoteNone || t.Elements[i].End > t.Elements[i].Start {
			n++
		}
	}
	return n
}

// Rules is which spelling the tokenizer reads.
type Rules int

const (
	// RulesCurrent is the current rules, listed at the top of this section.
	RulesCurrent Rules = iota
	// RulesV2 is the 2.x rules, for Migrate only.
	RulesV2
)

// lex is Rules, and the rules the pins from 3.0-1f8 to 3.0-a37 read by,
// which only their conversion step asks for, so they aren't exported.
type lex int

const (
	lexCurrent = lex(RulesCurrent)
	lexV2      = lex(RulesV2)
	// lexPin: every comma splits, a backslash escapes in double quotes and
	// nowhere else, a selector is in brackets, and a `[` after the separator
	// is bracket text, which they refused.
	lexPin = lexV2 + 1
)

// isWspByte is a blank: space, tab, or a carriage return, which is trimmed
// wherever a blank is and content in the middle of a piece.
func isWspByte(b byte) bool {
	return b == ' ' || b == '\t' || b == '\r'
}

func isBareNameByte(b byte) bool {
	return (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || isASCIIDigit(b) || b == '-' || b == '_'
}

func skipWsp(s string, pos int) int {
	for pos < len(s) && isWspByte(s[pos]) {
		pos++
	}
	return pos
}

// blankLen is the byte length of the blank at s[i], or 0. 2.x trimmed every
// Unicode White_Space character at a piece's edges, a no-break space and a
// vertical tab included, so its rules count those as blanks too.
func blankLen(s string, i int, rules lex) int {
	if isWspByte(s[i]) {
		return 1
	}
	if rules != lexV2 || s[i] < 0x0B || (s[i] > 0x0C && s[i] < 0x80) {
		return 0
	}
	if r, n := utf8.DecodeRuneInString(s[i:]); r != utf8.RuneError && whiteSpace(r) {
		return n
	}
	return 0
}

func skipBlank(s string, pos int, rules lex) int {
	for pos < len(s) {
		n := blankLen(s, pos, rules)
		if n == 0 {
			break
		}
		pos += n
	}
	return pos
}

// utf8Len is the byte length of the UTF-8 character at s[i]. The scan only
// ever compares against ASCII structure characters, which UTF-8 guarantees
// cannot appear inside a multibyte sequence, so it advances by whole
// characters and every offset it records is a character boundary. A byte that
// starts nothing, or a sequence cut short, steps only over the continuation
// bytes really there, so it never hides a quote or runs past the end
// (2026100511212359).
func utf8Len(s string, i int) int {
	want := 1
	switch b := s[i]; {
	case b >= 0xC0 && b <= 0xDF:
		want = 2
	case b >= 0xE0 && b <= 0xEF:
		want = 3
	case b >= 0xF0 && b <= 0xF7:
		want = 4
	}
	n := 1
	for n < want && i+n < len(s) && s[i+n]&0xC0 == 0x80 {
		n++
	}
	return n
}

// nameStop is where a file line's bare name that breaks the spelling rule
// stops.
func nameStop(b, sep byte) bool {
	switch b {
	case sep, '.', '(', ')', '[', ']', '#', ',', '"', '\'', '`', '\n':
		return true
	}
	return false
}

// quoteClose is the offset of the quote that closes the one at pos, or -1.
// 2.x read a backslash as an escape inside quotes; now it is text.
func quoteClose(s string, pos int, rules lex) int {
	q := s[pos]
	escapes := rules == lexV2 || (rules == lexPin && q == '"')
	i := pos + 1
	for i < len(s) {
		if escapes && s[i] == '\\' && i+1 < len(s) {
			i += 1 + utf8Len(s, i+1)
			continue
		}
		if s[i] == q {
			return i
		}
		i += utf8Len(s, i)
	}
	return -1
}

// commentAt is true when the byte at i opens a comment. Being outside quotes
// is the caller's business.
func commentAt(s string, i int) bool {
	return s[i] == '#'
}

const gluedHint = "a '#' against text opens a comment; quote the value if the '#' is part of it"

// gluedComment: whether the comment a bare piece ended at, the `#` at `at`,
// is against text: the piece's last character sits right before it, or the
// piece is empty and a character other than a blank or `#` follows (H008).
// `port: 80  # main` and `a: # note` are plain comments.
func gluedComment(s string, p Piece, at int) bool {
	if p.Quote == QuoteSingle || p.Quote == QuoteDouble || p.Quote == QuoteBacktick {
		return false
	}
	if p.End > p.Start {
		return p.End == at
	}
	return at+1 < len(s) && !isWspByte(s[at+1]) && s[at+1] != '#'
}

// looseComma: a comma at `at` with a blank, a comment or the end after it.
// Only that one splits a value outside brackets; `rw,noatime` is one piece.
func looseComma(s string, at int) bool {
	return at+1 >= len(s) || isWspByte(s[at+1]) || s[at+1] == '#'
}

// scanPiece reads one piece from pos: a value element up to an unquoted comma
// or comment, or a selector body up to an unquoted `)` or `]` (term). Returns
// the trimmed piece and the offset of what ended it: the terminator, a
// comment's `#`, or the end of the text. comments is false only for a selector body in
// a lookup path, where a `#` opens nothing. In a bracket array (array) the
// `]` that closes it ends a value element too, and every comma does;
// elsewhere only a loose one does, 2.x aside.
func scanPiece(s string, pos int, term byte, rules lex, comments, array bool) (Piece, int) {
	// 2.x's wider trim is taken for a value piece only. The selector arm
	// of migrate cuts a body by its own offsets.
	edges := rules
	if term != ',' {
		edges = lexCurrent
	}
	clamp := func(i int) int {
		if i > len(s) {
			return len(s)
		}
		return i
	}
	pos = skipBlank(s, pos, edges)
	start := pos
	quote := QuoteNone
	everyComma := term != ',' || array || rules != lexCurrent
	endsAt := func(i int) bool {
		return s[i] == term && (everyComma || looseComma(s, i))
	}
	// A backtick quotes a raw value element. 2.x had none, a selector body
	// takes none, and a run of three opens a raw block instead.
	tick := rules == lexCurrent && term == ',' && !strings.HasPrefix(s[clamp(pos):], "```")
	if pos < len(s) && (s[pos] == '"' || s[pos] == '\'' || (tick && s[pos] == '`')) {
		if close := quoteClose(s, pos, rules); close >= 0 {
			// A value piece may also end at a comment or the line end;
			// a selector body ends at its bracket and nowhere else.
			i := skipBlank(s, close+1, edges)
			var ended bool
			if i < len(s) {
				ended = endsAt(i) || (array && s[i] == ']') || (term == ',' && comments && commentAt(s, i))
			} else {
				ended = term == ','
			}
			if ended {
				q := QuoteSingle
				switch s[pos] {
				case '"':
					q = QuoteDouble
				case '`':
					q = QuoteBacktick
				}
				return Piece{Start: pos + 1, End: close, Quote: q}, i
			}
			// Text after the closing quote: the quote was a character
			// after all, and the scan restarts at it. 2.x went on from
			// the close with the quotes read as a pair.
			quote = QuoteOpen
			if rules == lexV2 {
				pos = close + 1
			}
		} else {
			quote = QuoteOpen
			if rules == lexV2 {
				// 2.x: an open quote swallowed the rest of the line.
				end := start
				for i := start; i < len(s); {
					if n := blankLen(s, i, edges); n > 0 {
						i += n
					} else {
						i += utf8Len(s, i)
						end = clamp(i)
					}
				}
				return Piece{Start: start, End: end, Quote: quote}, len(s)
			}
		}
	}
	// 2.x shielded a backslash in value text only. A bare selector body ran to its first `]`, the same as now, so shielding one here would hide the `]`. Now a backslash is text.
	shield := rules == lexV2 && term == ','
	contentEnd := start
	for pos < len(s) {
		b := s[pos]
		if shield && b == '\\' && pos+1 < len(s) {
			// It trimmed a piece before it read the escapes, so a blank after the backslash is an edge until more text follows.
			edge := pos + 1
			pos = edge + utf8Len(s, edge)
			contentEnd = clamp(pos)
			if blankLen(s, edge, edges) > 0 {
				contentEnd = edge
			}
			continue
		}
		// 2.0 read a quote inside a piece as text, but a comma or a `#`
		// before its close did not end the piece. One that never closes is
		// text too, as `don't` is, and so is the rest of the line after it.
		if shield && (b == '"' || b == '\'') {
			if close := quoteClose(s, pos, rules); close >= 0 {
				pos = close + 1
				contentEnd = pos
				continue
			}
			for pos < len(s) {
				if n := blankLen(s, pos, edges); n > 0 {
					pos += n
				} else {
					pos += utf8Len(s, pos)
					contentEnd = clamp(pos)
				}
			}
			break
		}
		if endsAt(pos) || (array && b == ']') || (comments && commentAt(s, pos)) {
			break
		}
		blank := blankLen(s, pos, edges) > 0
		pos += utf8Len(s, pos)
		if !blank {
			contentEnd = clamp(pos)
		}
	}
	// 2.x judged a value piece quoted by its shape after the scan: a quote at
	// both ends, the last one not escaped, however many closes sat between. A
	// selector body had to close right before its `]`, or the line was E014.
	if rules == lexV2 && term == ',' && quote == QuoteOpen && contentEnd-start >= 2 && s[contentEnd-1] == s[start] {
		run := 0
		for j := contentEnd - 2; j >= start && s[j] == '\\'; j-- {
			run++
		}
		if run%2 == 0 {
			q := QuoteSingle
			if s[start] == '"' {
				q = QuoteDouble
			}
			return Piece{Start: start + 1, End: contentEnd - 1, Quote: q}, clamp(pos)
		}
	}
	return Piece{Start: start, End: contentEnd, Quote: quote}, clamp(pos)
}

// TokenizeValue reads the value half: everything from the byte offset from on,
// split into pieces, with the comment found on the way. A negative offset
// reads as 0: the reference's offset is unsigned, so there is nothing else one
// can mean, and Go panicked on it (20260918b item 31).
func TokenizeValue(text string, from int, rules Rules, out *Tokens) {
	lexValue(text, from, lex(rules), out)
}

func lexValue(text string, from int, rules lex, out *Tokens) {
	out.clear()
	if from < 0 {
		from = 0
	}
	scanValue(text, from, rules, true, out)
}

// v2Quotes is 2.0's comment strip from pos to end, with the quote open
// already open (0 for none): a backslash shields the next character, and a
// quote opens until the same quote. It gives the quote still open at end, and
// the first `#` outside quotes, where the strip stopped (-1 for none).
func v2Quotes(s string, pos, end int, open byte) (byte, int) {
	for pos < end {
		b := s[pos]
		if b == '\\' {
			pos++
			if pos < end {
				pos += utf8Len(s, pos)
			}
			continue
		}
		switch {
		case open != 0 && b == open:
			open = 0
		case open == 0 && (b == '"' || b == '\''):
			open = b
		case open == 0 && b == '#':
			return 0, pos
		}
		pos += utf8Len(s, pos)
	}
	return open, -1
}

func scanValue(text string, from int, rules lex, comments bool, out *Tokens) {
	s := text
	pos := skipWsp(s, from)
	if rules == lexCurrent && pos < len(s) && s[pos] == '[' {
		scanArray(text, from, pos, out)
		return
	}
	pos = from
	var stopAt int
	count := 0
	for {
		piece, stop := scanPiece(s, pos, ',', rules, comments, false)
		out.Elements = append(out.Elements, piece)
		if piece.Quote != QuoteNone || piece.End > piece.Start {
			count++
			if out.Cap != 0 && count > out.Cap {
				out.Capped = true
				out.Value = [2]int{from, from}
				return
			}
		}
		if stop < len(s) && s[stop] == ',' {
			pos = stop + 1
			continue
		}
		if stop < len(s) {
			out.Comment = stop
			if gluedComment(s, piece, stop) {
				out.Glued = stop
			}
		}
		stopAt = stop
		break
	}
	a := skipWsp(s, from)
	b := stopAt
	for b > a && isWspByte(s[b-1]) {
		b--
	}
	if a > b {
		a = b
	}
	out.Value = [2]int{a, b}
	if n := len(out.Elements); n > 0 {
		last := &out.Elements[n-1]
		if last.Quote != QuoteSingle && last.Quote != QuoteDouble && last.Quote != QuoteBacktick && last.End > b {
			last.End = b
			if last.End < last.Start {
				last.End = last.Start
			}
		}
	}
}

// scanArray reads a bracket array from the `[` at open: its pieces, each up
// to an unquoted comma or the `]` that closes it, then nothing but a comment.
// A fault is noted and the scan goes on, so the comment is still found. Past
// the element cap the scan stops, as a bare value's does: the line is refused
// for that whatever else is wrong with it.
func scanArray(text string, from, open int, out *Tokens) {
	s := text
	out.Array = open
	noteFault := func(at int, why string) {
		if out.ArrayFault < 0 {
			out.ArrayFault, out.ArrayFaultReason = at, why
		}
	}
	pos := open + 1
	count := 0
	closeAt := -1
	var stopAt int
	for {
		piece, stop := scanPiece(s, pos, ',', lexCurrent, true, true)
		out.Elements = append(out.Elements, piece)
		if piece.Quote == QuoteNone && piece.End == piece.Start {
			// `[]`, blanks or not, is the empty array; any other empty piece
			// is a slip.
			only := len(out.Elements) == 1 && stop < len(s) && s[stop] == ']'
			if !only {
				noteFault(piece.Start, "an empty element")
			}
		} else {
			count++
			if out.Cap != 0 && count > out.Cap {
				out.Capped = true
				out.Value = [2]int{from, from}
				return
			}
			if piece.Quote == QuoteNone {
				if k := strings.IndexByte(s[piece.Start:piece.End], '['); k >= 0 {
					noteFault(piece.Start+k, "a '[' inside an array")
				}
			}
		}
		if stop < len(s) && s[stop] == ',' {
			pos = stop + 1
			continue
		}
		if stop < len(s) && s[stop] == ']' {
			closeAt = stop
		} else if stop < len(s) && gluedComment(s, piece, stop) {
			out.Glued = stop
		}
		stopAt = stop
		break
	}
	end := stopAt
	if closeAt >= 0 {
		after := skipWsp(s, closeAt+1)
		end = after
		if after < len(s) && !commentAt(s, after) {
			noteFault(after, "text after ']'")
			// The comment past the stray text, found the way a value finds it.
			for {
				piece, stop := scanPiece(s, after, ',', lexCurrent, true, false)
				if stop < len(s) && s[stop] == ',' {
					after = stop + 1
					continue
				}
				if stop < len(s) && gluedComment(s, piece, stop) {
					out.Glued = stop
				}
				end = stop
				break
			}
		}
	} else {
		// The one fault a reader can see from the outside, so it wins.
		out.ArrayFault, out.ArrayFaultReason = open, "no closing ']' on the line"
	}
	if end < len(s) {
		out.Comment = end
	}
	if len(out.Elements) == 1 && out.Elements[0].Quote == QuoteNone && out.Elements[0].End == out.Elements[0].Start {
		out.Elements = out.Elements[:0]
	}
	b := end
	for b > open && isWspByte(s[b-1]) {
		b--
	}
	out.Value = [2]int{open, b}
}

// Tokenize reads one line (sep = ':') or one lookup path (path: the bare `*`
// name wildcard is admitted, and a `#` in a selector body opens no comment);
// the CLI's --set passes '='. out is cleared and reused, so a parse allocates
// once per document rather than once per line. text is the line after its
// indent, or the path.
func Tokenize(text string, sep byte, path bool, rules Rules, out *Tokens) {
	lexLine(text, sep, path, lex(rules), out)
}

func lexLine(text string, sep byte, path bool, rules lex, out *Tokens) {
	out.clear()
	s := text
	pos := 0
	for {
		pos = skipWsp(s, pos)
		if pos >= len(s) {
			out.Fault, out.FaultReason = pos, "expected a field name"
			return
		}
		star := false
		var name Piece
		if s[pos] == '"' || s[pos] == '\'' {
			close := quoteClose(s, pos, rules)
			if close < 0 {
				out.Fault, out.FaultReason = pos, "unterminated quote in a field name"
				return
			}
			q := QuoteSingle
			if s[pos] == '"' {
				q = QuoteDouble
			}
			name = Piece{Start: pos + 1, End: close, Quote: q}
			pos = close + 1
		} else if path && s[pos] == '*' {
			star = true
			pos++
			name = Piece{Start: pos - 1, End: pos, Quote: QuoteNone}
		} else {
			start := pos
			for pos < len(s) && isBareNameByte(s[pos]) {
				pos++
			}
			// A file line's name that breaks only the spelling rule still
			// reads, so the lines under it can load under it (E014). A lookup
			// path takes the old bare run, any first character. A name led by
			// a byte order mark does not read: at the start of a file the
			// load strips the mark, so the line would bind as something else.
			// One led by a `*` is a list item's line, which never gets here.
			if !path && rules == lexCurrent && !strings.HasPrefix(s[start:], "\uFEFF") && s[start] != '*' {
				end := pos
				for pos < len(s) && !nameStop(s[pos], sep) {
					b := s[pos]
					pos += utf8Len(s, pos)
					if !isWspByte(b) {
						end = pos
					}
				}
				pos = end
				if end > start && (!isASCIIAlpha(s[start]) || !allBareNameBytes(s[start:end])) && out.Misspelled < 0 {
					out.Misspelled = start
				}
			}
			if pos == start {
				out.Fault, out.FaultReason = pos, "expected a field name"
				return
			}
			name = Piece{Start: start, End: pos, Quote: QuoteNone}
		}
		pos = skipWsp(s, pos)
		var selector *Piece
		// 2.x wrote a selector in brackets only. Now it is parens, and a
		// bracket one still reads, to its `]`, so the parser can say why.
		open := -1
		var close byte
		if pos < len(s) {
			switch {
			case s[pos] == '(' && rules == lexCurrent:
				open, close = pos, ')'
			case s[pos] == '[':
				if rules == lexCurrent && out.BracketSelector < 0 {
					out.BracketSelector = pos
				}
				open, close = pos, ']'
			}
		}
		if open < 0 && rules == lexV2 && pos < len(s) && s[pos] == sep {
			q := skipWsp(s, pos+1)
			if q < len(s) && s[q] == '[' {
				open, close = q, ']'
			}
		}
		if open >= 0 {
			if star {
				out.Fault, out.FaultReason = open, "selector on a name wildcard"
				return
			}
			piece, stop := scanPiece(s, open+1, close, rules, !path, false)
			if !path && stop < len(s) && commentAt(s, stop) && gluedComment(s, piece, stop) {
				out.Glued = stop
			}
			if stop >= len(s) || s[stop] != close {
				out.Fault, out.FaultReason = open, "unterminated selector"
				return
			}
			if piece.End == piece.Start && piece.Quote == QuoteNone {
				out.Fault, out.FaultReason = open, "empty selector"
				return
			}
			if piece.Quote == QuoteOpen && rules == lexV2 {
				out.Fault, out.FaultReason = open, "unterminated quote in a selector"
				return
			}
			selector = &piece
			pos = skipWsp(s, stop+1)
		}
		out.Segments = append(out.Segments, SegTok{Name: name, Selector: selector, Star: star})
		if pos >= len(s) {
			return
		}
		b := s[pos]
		if b == '.' {
			pos++
			continue
		}
		// 2.0 stripped a comment off the whole line before reading its path,
		// so a quote left open in the name half, as in `a[b'c]`, kept a `#`
		// after it as text up to that quote's close. Commas split the value
		// alone, so only where the comment starts moves.
		var carried byte
		if rules == lexV2 && !path {
			carried, _ = v2Quotes(s, 0, pos, 0)
		}
		if b == sep {
			out.Sep = pos
			if carried == 0 {
				scanValue(text, pos+1, rules, true, out)
				return
			}
			_, comment := v2Quotes(s, pos+1, len(s), carried)
			end := len(s)
			if comment >= 0 {
				end = comment
			}
			scanValue(text[:end], pos+1, rules, false, out)
			out.Comment = comment
			return
		}
		// 2.0 read that `#` as text after the path, and refused the line.
		if commentAt(s, pos) && carried != 0 {
			out.Fault, out.FaultReason = pos, "unexpected character after the path"
			return
		}
		if commentAt(s, pos) {
			out.Comment = pos
			return
		}
		out.Fault, out.FaultReason = pos, "unexpected character after the path"
		return
	}
}

// allBareNameBytes is true when every byte is one a bare name may hold.
func allBareNameBytes(s string) bool {
	for i := 0; i < len(s); i++ {
		if !isBareNameByte(s[i]) {
			return false
		}
	}
	return true
}

// decodes is whether a piece's `◉` escapes are read: bare and quoted text. A
// backtick value is raw, and an open piece is refused before anything reads
// it.
func decodes(p *Piece) bool {
	return p.Quote == QuoteNone || p.Quote == QuoteSingle || p.Quote == QuoteDouble
}

// pieceText is the text of a piece as the reader sees it: escapes applied,
// except in a backtick value, which is as written. A bare field name takes no
// escapes either; pathOf reads those.
func pieceText(p *Piece, text string) string {
	raw := text[p.Start:p.End]
	if decodes(p) && strings.ContainsRune(raw, escapeMark) {
		if t, err := resolveMarks(raw); err == nil {
			return t
		}
	}
	return raw
}

// pieceIs is true when a piece reads as this exact text, without building it.
func pieceIs(p *Piece, text, want string) bool {
	raw := text[p.Start:p.End]
	if decodes(p) && strings.ContainsRune(raw, escapeMark) {
		t, err := resolveMarks(raw)
		return err == nil && t == want
	}
	return raw == want
}

// elementOf is the element a value piece makes, or ok=false for an empty bare
// slot (dropped, never an error).
func elementOf(p *Piece, text string) (element, bool) {
	if p.Quote == QuoteNone && p.End == p.Start {
		return element{}, false
	}
	m := markBare
	switch p.Quote {
	case QuoteSingle:
		m = markSingle
	case QuoteDouble:
		m = markDouble
	case QuoteBacktick:
		m = markBacktick
	}
	return element{text: pieceText(p, text), mark: m}, true
}

// cellOfTokens is the value the tokenized pieces give: an array for a bracket
// array, else the one element, or Empty. A second piece outside brackets is a
// bare comma, which every caller refuses first (E026).
func cellOfTokens(tok *Tokens, text string) value {
	if tok.Array >= 0 {
		els := make([]element, 0, len(tok.Elements))
		for i := range tok.Elements {
			if e, ok := elementOf(&tok.Elements[i], text); ok {
				els = append(els, e)
			}
		}
		return value{kind: vArray, els: els}
	}
	for i := range tok.Elements {
		if e, ok := elementOf(&tok.Elements[i], text); ok {
			return value{kind: vCell, els: []element{e}}
		}
	}
	return value{kind: vEmpty}
}

// asciiLower folds A-Z only; non-ASCII passes through untouched. Nearly every
// name is already folded, so the scan comes first: copying and then finding
// nothing to change was the whole cost on the common path.
func asciiLower(s string) string {
	i := 0
	for ; i < len(s); i++ {
		if s[i] >= 'A' && s[i] <= 'Z' {
			break
		}
	}
	if i == len(s) {
		return s
	}
	b := []byte(s)
	for ; i < len(b); i++ {
		if b[i] >= 'A' && b[i] <= 'Z' {
			b[i] += 'a' - 'A'
		}
	}
	return string(b)
}

func isASCIIAlpha(b byte) bool { return (b|0x20) >= 'a' && (b|0x20) <= 'z' }

func isASCIIDigit(b byte) bool {
	return b >= '0' && b <= '9'
}

// allDigits reports whether every byte is an ASCII digit (true for "").
func allDigits(s string) bool {
	for i := 0; i < len(s); i++ {
		if !isASCIIDigit(s[i]) {
			return false
		}
	}
	return true
}

// stripSign removes one leading '+' or '-'.
func stripSign(s string) string {
	if s != "" && (s[0] == '+' || s[0] == '-') {
		return s[1:]
	}
	return s
}

func trimEndWS(s string) string {
	return strings.TrimRightFunc(s, isWsp)
}

// isWsp is the grammar's wsp: a space, a tab or a carriage return. The parser
// trims with this and nothing wider - a no-break space or a line separator
// after a value is content, and a Unicode trim used to delete it with no
// diagnostic.
func isWsp(c rune) bool { return c == ' ' || c == '\t' || c == '\r' }

func trimWsp(s string) string { return strings.TrimFunc(s, isWsp) }

// leadingWS is the leading space/tab run of a line (the indent).
func leadingWS(s string) string {
	i := 0
	for i < len(s) && (s[i] == ' ' || s[i] == '\t') {
		i++
	}
	return s[:i]
}

// oneLine is value text for a diagnostic message. See oneLineIn.
func oneLine(s string) string {
	return oneLineIn(s, "", "")
}

// diagTextMax is how many characters of a value a message shows. A 5 MB value
// made a 5 MB stderr line.
const diagTextMax = 200

// oneLineIn is value text for a diagnostic message, between open and close. It
// stays one line, and each character shows the way fmt writes it in quotes
// (see writeShown), so nothing in it reads as a 2.x backslash escape. A raw
// block's body is the value that made this necessary - it holds its own line
// breaks. Past diagTextMax characters the middle is cut, and the length goes
// after close.
func oneLineIn(s, open, close string) string {
	total := utf8.RuneCountInString(s)
	var b strings.Builder
	b.WriteString(open)
	if total <= diagTextMax {
		writeShown(&b, s, shownMark)
	} else {
		head, tail := cutEnds(s, total)
		writeShown(&b, head+"..."+tail, shownMark)
	}
	b.WriteString(close)
	if total > diagTextMax {
		fmt.Fprintf(&b, " (%d chars)", total)
	}
	return b.String()
}

// shownMark is a real escape mark in a message's value text. ◉ESCAPE_CHAR◉
// reads oddly in an E023 message about that very mark.
const shownMark = "\u25C9 (U+25C9)"

// cutEnds is the first and last diagTextMax / 2 characters of s, which has
// total of them. Cut on characters, never inside one.
func cutEnds(s string, total int) (string, string) {
	half := diagTextMax / 2
	head, tail := len(s), len(s)
	n := 0
	for i := range s {
		if n == half {
			head = i
		}
		if n == total-half {
			tail = i
			break
		}
		n++
	}
	return s[:head], s[tail:]
}

// writeShown writes s the way fmt writes it in quotes, less the quotes, with
// two changes: a `"` is itself, and a real escape mark is mark. The writer's
// own output is taken apart rather than a second list kept here, so a message
// can't drift from fmt.
func writeShown(b *strings.Builder, s, mark string) {
	written := quoteWith(s, '"')
	rest := written[1 : len(written)-1]
	m := string(escapeMark)
	for {
		at := strings.Index(rest, m)
		if at < 0 {
			break
		}
		b.WriteString(rest[:at])
		after := rest[at+len(m):]
		// The writer closes every escape it opens.
		end := strings.Index(after, m)
		if end < 0 {
			end = len(after)
		}
		name := after[:end]
		text := ""
		for _, e := range escapeNames {
			if e.name == name {
				text = e.text
				break
			}
		}
		switch text {
		case `"`:
			b.WriteByte('"')
		case m:
			b.WriteString(mark)
		default:
			b.WriteString(m + name + m)
		}
		if end == len(after) {
			rest = ""
		} else {
			rest = after[end+len(m):]
		}
	}
	b.WriteString(rest)
}

// schemaText is schema text for a diagnostic or a generated comment: a path or
// a type as the schema wrote it, kept to one line, with what fmt escapes shown
// its way. A ◉ stays as written, since in a path it is the path's own escape.
func schemaText(s string) string {
	var b strings.Builder
	b.Grow(len(s))
	writeShown(&b, s, string(escapeMark))
	return b.String()
}

// resolveMarks is the text of a piece with its `◉NAME◉` escapes resolved.
// The marks pair up left to right, and the text between each pair must be a
// name on the list or a code point. The error is the message for the first
// one that is not (E023).
func resolveMarks(raw string) (string, error) {
	var out strings.Builder
	out.Grow(len(raw))
	rest := raw
	const ml = len(string(escapeMark))
	for {
		at := strings.IndexRune(rest, escapeMark)
		if at < 0 {
			break
		}
		out.WriteString(rest[:at])
		after := rest[at+ml:]
		close := strings.IndexRune(after, escapeMark)
		if close < 0 {
			m := string(escapeMark)
			return "", errors.New("a '" + m + "' with no partner; an escape is " + m + "NAME" + m + ", and a real " + m + " is " + m + "ESCAPE_CHAR" + m)
		}
		t, err := escapeText(after[:close])
		if err != nil {
			return "", err
		}
		out.WriteString(t)
		rest = after[close+ml:]
	}
	out.WriteString(rest)
	return out.String(), nil
}

// escapeText is the text one escape name stands for: a name from the list,
// either case, or a code point prefix and one to six hex digits.
func escapeText(name string) (string, error) {
	m := string(escapeMark)
	// Built only for an error, since a good escape never reads it
	// (2026110613470306).
	shown := func() string { return oneLineIn(name, "'"+m, m+"'") }
	nameChars := name != ""
	for i := 0; i < len(name) && nameChars; i++ {
		b := name[i]
		nameChars = isASCIIAlpha(b) || isASCIIDigit(b) || b == '_' || b == '-' || b == '+'
	}
	if nameChars {
		for _, e := range escapeNames {
			if strings.EqualFold(e.name, name) {
				return e.text, nil
			}
		}
		for _, prefix := range codePrefixes {
			if len(name) < len(prefix) || !strings.EqualFold(name[:len(prefix)], prefix) {
				continue
			}
			digits := name[len(prefix):]
			if digits == "" || len(digits) > 6 {
				continue
			}
			var v uint32
			hex := true
			for i := 0; i < len(digits) && hex; i++ {
				d := hexDigit(digits[i])
				hex = d >= 0
				v = v<<4 | uint32(d)
			}
			if !hex {
				continue
			}
			if v > unicode.MaxRune || (v >= 0xD800 && v <= 0xDFFF) {
				return "", errors.New("escape " + shown() + " names no Unicode character")
			}
			return string(rune(v)), nil
		}
	}
	return "", errors.New("unknown escape " + shown() + "; an escape is a name from the escape list, and a real " + m + " is " + m + "ESCAPE_CHAR" + m)
}

// gen-escapes.py: begin
// Generated from Unicode 18.0 by cicd/utility/gen-escapes.py. Edit the script, not this block.
var invisibleRanges = [][2]rune{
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
}
var selectorRanges = [][2]rune{
	{0x180B, 0x180D},
	{0x180F, 0x180F},
	{0xFE00, 0xFE0F},
	{0xE0100, 0xE01EF},
}
var whiteSpaceRanges = [][2]rune{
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
}

const escapeMark = '\u25C9'

var escapeNames = [44]struct{ name, text string }{
	{"NUL", "\u0000"},
	{"NULL", "\u0000"},
	{"BEL", "\u0007"},
	{"BELL", "\u0007"},
	{"BACKSPACE", "\u0008"},
	{"BS", "\u0008"},
	{"TAB", "\u0009"},
	{"HT", "\u0009"},
	{"HORIZONTAL_TAB", "\u0009"},
	{"NEWLINE", "\u000A"},
	{"LF", "\u000A"},
	{"LINEFEED", "\u000A"},
	{"LINE_FEED", "\u000A"},
	{"NEW_LINE", "\u000A"},
	{"VT", "\u000B"},
	{"VERTICAL_TAB", "\u000B"},
	{"VERTICALTAB", "\u000B"},
	{"FF", "\u000C"},
	{"FORM_FEED", "\u000C"},
	{"FORMFEED", "\u000C"},
	{"CR", "\u000D"},
	{"CARRIAGERETURN", "\u000D"},
	{"CARRIAGE_RETURN", "\u000D"},
	{"CRLF", "\u000D\u000A"},
	{"CARRIAGERETURN_LINEFEED", "\u000D\u000A"},
	{"CARRIAGE_RETURN_LINE_FEED", "\u000D\u000A"},
	{"ESC", "\u001B"},
	{"ESCAPE", "\u001B"},
	{"DEL", "\u007F"},
	{"DELETE", "\u007F"},
	{"SPACE", "\u0020"},
	{"SINGLE_QUOTE", "\u0027"},
	{"SQUOTE", "\u0027"},
	{"S_QUOTE", "\u0027"},
	{"SINGLEQUOTE", "\u0027"},
	{"DOUBLE_QUOTE", "\u0022"},
	{"DQUOTE", "\u0022"},
	{"D_QUOTE", "\u0022"},
	{"DOUBLEQUOTE", "\u0022"},
	{"BACK_TICK", "\u0060"},
	{"BACKTICK", "\u0060"},
	{"TICK", "\u0060"},
	{"ESCAPE_CHAR", "\u25C9"},
	{"FISHEYE", "\u25C9"},
}
var codePrefixes = [8]string{
	"U+",
	"UNICODE+",
	"UNICODE-",
	"UNICODE_",
	"UNICODE",
	"U-",
	"U_",
	"U",
}

// gen-escapes.py: end

// whiteSpace is Unicode's White_Space, which a bare value or selector body
// cannot hold.
func whiteSpace(r rune) bool {
	return inRanges(whiteSpaceRanges, r)
}

// invisible reports a character canonical output writes as an escape, so a
// reader of the file sees every character that is there: the controls,
// the line and paragraph separators, the interlinear annotation
// marks, and what Unicode calls default-ignorable, such as zero-width spaces,
// direction marks and tag characters. The zero-width joiner and non-joiner are
// not in the list, since emoji and several scripts need them, and invisibleAt
// keeps two more kinds where text needs them.
func invisible(r rune) bool {
	return (r < ' ' || r > '~') && inRanges(invisibleRanges, r)
}

func inRanges(ranges [][2]rune, r rune) bool {
	for _, rg := range ranges {
		if r < rg[0] {
			return false
		}
		if r <= rg[1] {
			return true
		}
	}
	return false
}

// invisibleAt decodes the character at t[i] with its width in bytes, and
// reports whether it is written as an escape. A variation selector stays as
// written directly after a visible character, and the tags of a subdivision
// flag stay too; anywhere else they hide text. Bytes that are not UTF-8 are
// never escaped.
func invisibleAt(t string, i int) (rune, int, bool) {
	r, n := rune(t[i]), 1
	if r >= utf8.RuneSelf {
		r, n = utf8.DecodeRuneInString(t[i:])
		if r == utf8.RuneError {
			return 0, 1, false
		}
	}
	if !invisible(r) {
		return r, n, false
	}
	if inRanges(selectorRanges, r) {
		p, pn := utf8.DecodeLastRuneInString(t[:i])
		return r, n, !(pn > 0 && !(p == utf8.RuneError && pn == 1) && selectorBase(p))
	}
	if r >= 0xE0020 && r <= 0xE007F {
		return r, n, !flagTag(t, i)
	}
	return r, n, true
}

// selectorBase reports a character a variation selector can modify: one
// written as itself that is not a blank or a joiner. Another selector is not
// one, so a run of them cannot contain hidden text.
func selectorBase(r rune) bool {
	return r > ' ' && r != 0x200C && r != 0x200D && !invisible(r)
}

// flagTag reports whether the tag at t[i] is part of a subdivision flag, as
// UTS #51 defines one: U+1F3F4, three to seven tag digits or lowercase tag
// letters, and the cancel tag.
func flagTag(t string, i int) bool {
	spec := func(r rune) bool { return (r >= 0xE0030 && r <= 0xE0039) || (r >= 0xE0061 && r <= 0xE007A) }
	start, count := i, 0
	for start > 0 {
		r, n := utf8.DecodeLastRuneInString(t[:start])
		if !spec(r) {
			break
		}
		count++
		if count > 7 {
			return false
		}
		start -= n
	}
	if !strings.HasSuffix(t[:start], "\U0001F3F4") {
		return false
	}
	count = 0
	for _, r := range t[start:] {
		if !spec(r) {
			return r == 0xE007F && count >= 3
		}
		count++
		if count > 7 {
			return false
		}
	}
	return false
}

// pushEscape writes a character the writer escapes: by its first name when
// the list has one, otherwise as a code point with at least four hex digits.
func pushEscape(out *strings.Builder, r rune) {
	out.WriteRune(escapeMark)
	one := string(r)
	named := false
	for _, e := range escapeNames {
		if e.text == one {
			out.WriteString(e.name)
			named = true
			break
		}
	}
	if !named {
		fmt.Fprintf(out, "%s%04X", codePrefixes[0], r)
	}
	out.WriteRune(escapeMark)
}

// singleScalar: a selector matches one plain value, quoted or not, never an
// array or a raw block (value-syntax.md, Selectors and discriminators).
func singleScalar(v *value) bool {
	return v.kind == vCell
}

// dispKey is the predicate a (value) selector matches with: the display form,
// which is built from logical strings, so ("q◉DQUOTE◉uote") finds 'q"uote' -
// a logical-string match, not spelling against spelling.
func dispKey(v *value) string {
	return v.display()
}

// fnv is FNV-1a, fed the same byte sequence the key strings would contain -
// the accelerator maps key on a uint64 and verify hits against the arena, so
// the strings themselves never get built. The hash only has to be stable
// within one parse, not injective; a collision just chains in the slot.
type fnv struct {
	h uint64
}

func newFnv() fnv {
	return fnv{h: 0xcbf29ce484222325}
}

func (f *fnv) byte(b byte) {
	f.h = (f.h ^ uint64(b)) * 0x100000001b3
}

func (f *fnv) bytes(s string) {
	for i := 0; i < len(s); i++ {
		f.byte(s[i])
	}
}

// dec writes a length prefix in decimal, without allocating.
func (f *fnv) dec(n int) {
	var buf [20]byte
	i := len(buf)
	for {
		i--
		buf[i] = '0' + byte(n%10)
		n /= 10
		if n == 0 {
			break
		}
	}
	for ; i < len(buf); i++ {
		f.byte(buf[i])
	}
}

// mergeHash hashes the (name, merge-key) pair: nodes with equal pairs
// collapse into one. The key is 'e', or each cell element (and the raw
// info-string) length-prefixed so the sequence is injective - a bare NUL
// separator lets `[a, b]` collide with the single element "a\0b". Info-string
// is part of identity (a `sql` and a `python` block are different values even
// with equal bodies); fence style is not.
func mergeHash(name string, v *value) uint64 {
	f := newFnv()
	f.bytes(name)
	f.byte(0xFF) // separator; equality still verifies both parts
	switch v.kind {
	case vEmpty:
		f.byte('e')
	case vCell:
		f.bytes("c:")
		f.dec(len(v.els[0].text))
		f.byte(':')
		f.bytes(v.els[0].text)
	// Brackets are part of the value, so `[80]` is not the scalar 80.
	case vArray:
		f.bytes("a:")
		for i := range v.els {
			f.dec(len(v.els[i].text))
			f.byte(':')
			f.bytes(v.els[i].text)
		}
	default:
		f.bytes("r:")
		f.dec(len(v.raw.info))
		f.byte(':')
		f.bytes(v.raw.info)
		f.bytes(v.raw.content)
	}
	return f.h
}

// valueHash hashes the value's merge key alone (no name part).
func valueHash(v *value) uint64 {
	return mergeHash("", v)
}

// mergeEq is the exact (name, merge-key) equality a hashed hit is verified
// with - compares what the two key strings would hold, element by element.
func mergeEq(nameA string, va *value, nameB string, vb *value) bool {
	if nameA != nameB || va.kind != vb.kind {
		return false
	}
	switch va.kind {
	case vEmpty:
		return true
	case vCell:
		return va.els[0].text == vb.els[0].text
	case vArray:
		if len(va.els) != len(vb.els) {
			return false
		}
		for i := range va.els {
			if va.els[i].text != vb.els[i].text {
				return false
			}
		}
		return true
	}
	return va.raw.info == vb.raw.info && va.raw.content == vb.raw.content
}

// dispHash hashes the (name, display) pair a `(value)` selector matches with -
// what dispKey would give, streamed instead of built. Elements hold the
// logical string, so the bytes feed straight in.
func dispHash(name string, v *value) uint64 {
	f := newFnv()
	f.bytes(name)
	f.byte(0xFF)
	switch v.kind {
	case vEmpty:
	case vCell:
		f.bytes(v.els[0].text)
	case vArray:
		f.bytes(v.display())
	default:
		f.bytes(v.raw.content)
	}
	return f.h
}

// dispHashText is the query-side twin of dispHash: the selector's logical
// text, the same bytes the display would contain.
func dispHashText(name, want string) uint64 {
	f := newFnv()
	f.bytes(name)
	f.byte(0xFF)
	f.bytes(want)
	return f.h
}

// slot is one accelerator bucket: node indices in insertion order. Nearly
// always one entry; a second means two different keys collided in the 64-bit
// hash.
type slot struct {
	one  int
	many []int // nil = the single entry is `one`
}

func (s *slot) push(idx int) {
	if s.many == nil {
		s.many = []int{s.one, idx}
	} else {
		s.many = append(s.many, idx)
	}
}

func (s *slot) firstMatch(f func(int) bool) (int, bool) {
	if s.many == nil {
		if f(s.one) {
			return s.one, true
		}
		return 0, false
	}
	for _, c := range s.many {
		if f(c) {
			return c, true
		}
	}
	return 0, false
}

// remove drops idx if present; true = the slot is now empty and the caller
// should remove the map entry.
func (s *slot) remove(idx int) bool {
	if s.many == nil {
		return s.one == idx
	}
	kept := s.many[:0]
	for _, c := range s.many {
		if c != idx {
			kept = append(kept, c)
		}
	}
	if len(kept) == 1 {
		s.one = kept[0]
		s.many = nil
		return false
	}
	s.many = kept
	return len(kept) == 0
}

// The bucket helpers below do the read-modify-write a map entry needs
// (map values are not addressable), so the call sites stay one line each.

// slotInsert chains idx into the bucket at h, insertion order preserved.
func slotInsert(m map[uint64]slot, h uint64, idx int) {
	if s, ok := m[h]; ok {
		s.push(idx)
		m[h] = s
	} else {
		m[h] = slot{one: idx}
	}
}

// slotFirstMatch: the first index in the bucket at h passing the verify
// callback (nil map = no bucket).
func slotFirstMatch(m map[uint64]slot, h uint64, f func(int) bool) (int, bool) {
	if m == nil {
		return 0, false
	}
	s, ok := m[h]
	if !ok {
		return 0, false
	}
	return s.firstMatch(f)
}

// slotRemove drops idx from the bucket at h, deleting the entry when it empties.
func slotRemove(m map[uint64]slot, h uint64, idx int) {
	s, ok := m[h]
	if !ok {
		return
	}
	if s.remove(idx) {
		delete(m, h)
	} else {
		m[h] = s
	}
}

// childFence is the fence a line opens under the field above it, read as a
// value.
func childFence(rest string, tok *Tokens) (ch byte, length int, info string, ok bool) {
	TokenizeValue(rest, 0, RulesCurrent, tok)
	// A capped scan zeroed the value, and a fence is told by its leading run
	// alone.
	if tok.Capped {
		return fenceOpen(rest)
	}
	return fenceOpen(rest[tok.Value[0]:tok.Value[1]])
}

// fenceOpen matches an opening fence: a run of >=3 backticks or tildes, then
// an optional info-string.
func fenceOpen(rest string) (ch byte, length int, info string, ok bool) {
	if rest == "" {
		return 0, 0, "", false
	}
	first := rest[0]
	if first != '`' && first != '~' {
		return 0, 0, "", false
	}
	run := 0
	for run < len(rest) && rest[run] == first {
		run++
	}
	if run < 3 {
		return 0, 0, "", false
	}
	return first, run, trimWsp(rest[run:]), true
}

// minLen is the opening fence's length, which the grammar puts at three or
// more, so the length test already rules out the empty line the loop below
// would otherwise accept.
func isFenceClose(line string, ch byte, minLen int) bool {
	// A raw body keeps its carriage returns, so only a space or tab is trimmed.
	t := strings.Trim(line, " \t")
	if len(t) < minLen {
		return false
	}
	for i := 0; i < len(t); i++ {
		if t[i] != ch {
			return false
		}
	}
	return true
}

// stripCommon removes a raw block's nesting indent from one content line: only
// what the line actually shares with it, so a shallower line (whitespace-only,
// or written flush left) keeps its own spacing rather than being blanked.
func stripCommon(line, common string) string {
	k := 0
	for k < len(common) && k < len(line) && common[k] == line[k] {
		k++
	}
	return line[k:]
}

// ---------------------------------------------------------------------------
// Migration: a 2.x document rewritten for the current lexical rules
// ---------------------------------------------------------------------------

// openFence is the fence a migration is inside, so its body passes through
// untouched.
type openFence struct {
	ch     byte
	length int
	open   bool
}

// FormatMajor is the format major the info block names. It moves with the
// format, not with the module: a file says which rule set it was written for,
// and nothing else does. The banner's Syntax link names the tag that opened
// this major, and moves with it.
const FormatMajor = 3

// FormatMinor is the format minor. A minor adds syntax, and a file of an
// older minor of the same major reads the same under it.
const FormatMinor = 0

// FormatNames is every format shcl knows, oldest first, as {name, format}
// rows. A format's own row comes first, and the rows after it name the other
// spellings it goes by: each dev snapshot a consumer pinned, by its commit's
// first 3 characters, reads as the pin format it falls in. The order is the
// order the formats were published in. A release before 3.0 is named for the
// earliest version that read it, and pre-releases fold into their release.
var FormatNames = [19][2]string{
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
}

// StampHead is the start of the stamp a save writes, up to the format's
// name. Its read takes `3` as beta1's row wrote it, `3.0`, and a pin such as
// `3.0-a37`, as it does after FormatLineHead.
const StampHead = "## SHCL format "

// StampLine is the whole stamp for this format.
const StampLine = "## SHCL format 3.0"

// FormatLineHead is the start of the block's version line, up to the number.
// Migrate matches on this and reads the digits after it, so a later major can
// still tell an older file from one of its own.
const FormatLineHead = "##    Format   "

// FormatLine is the whole version line, as the block has it. A program
// writing a config of its own emits GenBanner, which includes this; Migrate
// appends this line on its own to a file it rewrote, since that file has no
// block to add it to and inventing one would write bytes the document does
// not hold.
const FormatLine = "##    Format   3.0"

// SchemaLineHead is the start of a line naming the file's schema, written
// like the Format line, for check and for editors:
// `##    Schema   ./app.schema.shcl`.
const SchemaLineHead = "##    Schema   "

// The info block's first two text lines. SetBanner finds an old block by the
// first, which no release has worded differently.
const (
	bannerTitle = "## This config file format is SHCL."
	bannerName  = "## \"Simple Hierarchical Config Language\""
)

// bannerFields are the names on the info block's own lines, in any release.
// SetBanner keeps every other line it finds in a block.
var bannerFields = [...]string{"Format", "Home", "Syntax", "Legal"}

// MigratedLine is written under FormatLine on a file Migrate actually changed.
// It is a note for whoever opens the file; nothing reads it back.
const MigratedLine = "##    Migrated from SHCL 2.x."

// Migration is what Migrate produced, and what it could not keep.
type Migration struct {
	Text string
	// Current: the file already names its format, so there was nothing to
	// migrate and Text is the input.
	Current bool
	// Ambiguous: pieces both rule sets read cleanly and differently, such as
	// `a,b` or an escape, runs of lines one rule set reads as a raw body and
	// the other as fields, and a raw body 1.0 to 2.0 read with its shared
	// indent taken off or closed early, which nothing can decide between, left
	// as written. A backslash pair 2.x resolved is one of them, as in
	// `"C:\\new"`. Also a comma list whose commas cut a backtick, paren,
	// bracket or brace pair in 2, such as `sma(close, 10)`, which 2.x split
	// and nobody meant split. That is the only kind when the caller said the file is 2.x,
	// and then Text is the input.
	Ambiguous int
	// Lost: lines 2.x bound a value on that nothing binds now, since there is
	// no 3.0 spelling to move to: bracket text after the colon, a selector
	// holding a comma, which matched an array value, and a comma list with
	// lines under it (E028 in brackets). Also a quoted name with a backslash
	// pair, which 1.2 read as typed and 2.0 resolved, so it is kept as written
	// where the format isn't found, as in Migrate, and a selector 1.0 or 1.1
	// matched otherwise.
	Lost int
	// Unfinished: the migration couldn't finish, so Migrate left the version
	// line off: Ambiguous is nonzero, or a raw block never closes under either
	// rule set, where the line would be one more line of its content. A
	// program that writes the version line itself after MigrateUnstamped
	// leaves it off too, or the next run takes the file as current.
	Unfinished bool
	// BadFrom: from names no format KnownFormat takes, such as `1.2` or
	// `2.0.0`, so nothing was converted: Text is the input, and Unfinished
	// is set.
	BadFrom bool
}

// migrating keeps the counters a line rewrite reports back, and the one
// thing it asks.
type migrating struct {
	// The old rules the text is read by, lexV2 or lexPin.
	rules lex
	// Under lexPin, which pinned rules, so which escapes they read and
	// refused.
	pin pinRules
	// Under lexV2, which of 1.0 to 2.0, if the format was found.
	v2 v2Read
	// Which rules wrote the text is known, from a caller's from, the file's
	// Format line or its format, so every rewrite is made.
	fromV2    bool
	ambiguous int
	lost      int
	// The line just rewritten put a 2.x comma list in brackets.
	bracketed bool
	// These rules refuse the line about to be rewritten, so it is not a
	// correct 3.0 line, whatever the file is.
	refusedNow bool
	// Under pinFromF8eOrA37, the line just read opens a raw block under
	// 3.0-a37's rules and not under the older pins'.
	eitherWay bool
}

// FormatVersion is the format major a document's `##    Format   N` line
// names, read the way Migrate reads it. ok is false when no line names one,
// which is every 2.x file and a current one written without the info block,
// and when the line names no number; ReadFormatVersion tells those apart.
// Migrate hands a file back untouched exactly when this is FormatMajor or
// more, so a program can ask before it rewrites anything.
func FormatVersion(text string) (int, bool) {
	r := ReadFormatVersion(text)
	return r.Value, r.Status == Good
}

// ReadFormatVersion is FormatVersion with a status: Good with the major,
// NotFound when no line names a format, Empty for a Format line with nothing
// after the word, or BadType for one whose number does not read, such as
// `##    Format   3x`, so an unstamped file and a damaged stamp read apart.
// Raw is the text after the head, and Line the line it is on. The load's
// H006 hint comes from this same reading, and quotes Raw. Only a stamp shcl
// has written, or one naming a newer format, counts (2026120908123388).
func ReadFormatVersion(text string) Read[int] {
	return formatLineRead(strings.TrimPrefix(text, "\ufeff"))
}

// formatWord is the Format line's head without the blanks before the number.
// A line that is only this names no number.
const formatWord = "##    Format"

// stampWord is the stamp's head without the blank before the format, as
// formatWord is.
const stampWord = "## SHCL format"

// stampFormat is the major and minor a stamp's format names: `3` as beta1
// wrote it, which is minor 0, `3.0`, or a pin such as `3.0-a37`. ok is false
// when it is none of those. A number too big for 32 bits reads as the largest
// that fits, a format newer than this one.
func stampFormat(n string) (major, minor int, ok bool) {
	k := 0
	for k < len(n) && n[k] >= '0' && n[k] <= '9' {
		k++
	}
	if k == 0 {
		return 0, 0, false
	}
	if rest := n[k:]; rest != "" {
		after, ok := strings.CutPrefix(rest, ".")
		if !ok {
			return 0, 0, false
		}
		digits, pin, hasPin := strings.Cut(after, "-")
		if digits == "" || (hasPin && pin == "") {
			return 0, 0, false
		}
		for j := 0; j < len(digits); j++ {
			if digits[j] < '0' || digits[j] > '9' {
				return 0, 0, false
			}
		}
		for j := 0; j < len(pin); j++ {
			if (pin[j] < '0' || pin[j] > '9') && (pin[j] < 'a' || pin[j] > 'z') {
				return 0, 0, false
			}
		}
		minor = stampNumber(digits)
	}
	return stampNumber(n[:k]), minor, true
}

// stampNumber is a stamp's number, capped at 32 bits.
func stampNumber(digits string) int {
	v, err := strconv.Atoi(digits)
	if err != nil || v > math.MaxUint32 {
		v = math.MaxUint32
	}
	return v
}

// namesNewer says the stamp names a newer format than this reader's: a newer
// major, or a newer minor of this one, whose added syntax these rules don't
// know. A save of it would write those lines by these rules, so none does.
func namesNewer(stamp Read[int]) bool {
	if stamp.Status != Good || stamp.Raw == nil {
		return false
	}
	major, minor, ok := stampFormat(*stamp.Raw)
	return ok && (major > FormatMajor || (major == FormatMajor && minor > FormatMinor))
}

// formatDay is a format in FormatNames with the day it was first written.
type formatDay struct {
	name string
	day  int64
}

// formatDays is each format in FormatNames, oldest first, with the day it
// was first written, in days since 1970-01-01 UTC: a release's publish date,
// or a pin's commit date.
var formatDays = [11]formatDay{
	{"1.0", 20649},     // 2026-07-15
	{"1.1", 20669},     // 2026-08-04
	{"2.0", 20691},     // 2026-08-26
	{"3.0-1f8", 20720}, // 2026-09-24
	{"3.0-30d", 20721}, // 2026-09-25
	{"3.0-b10", 20727}, // 2026-10-01
	{"3.0-f8e", 20729}, // 2026-10-03
	{"3.0-a37", 20730}, // 2026-10-04
	{"3.0-9ef", 20740}, // 2026-10-14
	{"3.0-a65", 20751}, // 2026-10-25
	{"3.0", 20762},     // 2026-11-05
}

// FindFormat is the format a text was written in, by its stamp, mtime in Unix
// seconds, and its tells, as the 4 steps of the format versions design doc's
// Finding a file's format give it. ok is false for a stamp naming a newer
// format than this reader's.
//
// Only a stamp shcl has written counts (2026120908123388). `3.0` settles
// it, and beta1's `Format 3` names only a major, and leaves every format of
// that major. Any other stamp, such as `2.0` or `3.0-a37`, is no stamp. The mtime
// then takes off every format first written after it, counted from the day
// before, so the writer's time zone doesn't matter. It doesn't take off an
// older format, since a program pinned to an old shcl still writes one. An
// mtime that would take off every format is ignored, which covers one before
// any format existed and one older than the stamp. Of the formats left, the
// one whose rules refuse the fewest of the text's tells is the answer, and a
// tie goes to the newest, so a text without tells reads as the newest format
// left. Text from no file passes nil.
func FindFormat(text string, mtime *int64) (string, bool) {
	stamp := ReadFormatVersion(text)
	if namesNewer(stamp) {
		return "", false
	}
	byStamp := uint32(0)
	if stamp.Status == Good && stamp.Raw != nil {
		byStamp = namedFormats(*stamp.Raw)
	}
	return pickFormat(text, mtime, byStamp), true
}

// namedFormats is the formats of formatDays a stamp or from naming name leaves, as bits: the one a whole format's or a pin's name gives, or every format of a major named alone, as beta1's `3`. 0 for any other name, such as `1.2`.
func namedFormats(name string) uint32 {
	for _, row := range FormatNames {
		if row[0] == name {
			for i, f := range formatDays {
				if f.name == row[1] {
					return 1 << i
				}
			}
		}
	}
	if name == "" || strings.Trim(name, "0123456789") != "" {
		return 0
	}
	major, _, _ := stampFormat(name)
	left := uint32(0)
	for i, f := range formatDays {
		if fmaj, _, fok := stampFormat(f.name); fok && fmaj == major {
			left |= 1 << i
		}
	}
	return left
}

// KnownFormat says whether from takes name: a name in FormatNames, or the
// major of one alone, such as `2`. Every call that takes from refuses any
// other name but "", which is none, a newer format's and a pin no row has
// included, and converts nothing, since a mistyped name read as no from
// would quietly do something else.
func KnownFormat(name string) bool {
	for _, row := range FormatNames {
		if row[0] == name || strings.SplitN(row[0], ".", 2)[0] == name {
			return true
		}
	}
	return false
}

// fromFormat is what a caller's from names, read as a stamp naming it would
// be, in place of the text's own stamp. told is false when from is "" or
// names no format shcl knows, so the text's stamp and the scan decide. A
// caller checks KnownFormat first. ok is
// false for a newer format than this reader's, which leaves nothing to do. A
// major alone, such as `1`, leaves its formats to the mtime and the tells.
func fromFormat(text string, mtime *int64, from string) (format string, ok, told bool) {
	if from == "" {
		return "", false, false
	}
	if major, minor, sok := stampFormat(from); sok && (major > FormatMajor || (major == FormatMajor && minor > FormatMinor)) {
		return "", false, true
	}
	left := namedFormats(from)
	if left == 0 {
		return "", false, false
	}
	return pickFormat(text, mtime, left), true, true
}

// pickFormat is FindFormat's last 3 steps over the formats byStamp leaves,
// every one when it's 0.
func pickFormat(text string, mtime *int64, byStamp uint32) string {
	left := datedFormats(mtime, byStamp)
	if left&(left-1) != 0 {
		left = mostLegal(strings.TrimPrefix(text, "\ufeff"), left)
	}
	return formatDays[bits.Len32(left)-1].name
}

// datedFormats is the formats of formatDays the stamp's byStamp and mtime leave, as bits, before the tells: the first 2 of FindFormat's steps.
func datedFormats(mtime *int64, byStamp uint32) uint32 {
	left := uint32(1)<<len(formatDays) - 1
	if byStamp != 0 {
		left = byStamp
	}
	if mtime != nil {
		byMtime := uint32(0)
		for i, f := range formatDays {
			if *mtime >= (f.day-1)*86400 {
				byMtime |= 1 << i
			}
		}
		if left&byMtime != 0 {
			left &= byMtime
		}
	}
	return left
}

// tellRuns are the runs of formatDays the design doc's Tells table counts
// each tell against, by their first and last format. A footer's run is the
// formats whose `init` wrote it, and it counts against the rest. A spelling 2
// formats both read clean, such as an escape, isn't a tell here.
var tellRuns = [...][2]string{
	// Refused from the format 3 value syntax on: a comma list, `*` items, a
	// bracket selector, a bare name led by a digit, a quote, a tab, a CR, a
	// bracket or a loose colon in a bare value, an open backtick, a quoted
	// value with a backslash pair the older formats read as an escape.
	{"3.0-9ef", "3.0"},
	// A bracketed value, which binds nothing.
	{"3.0-1f8", "3.0-a37"},
	// `-` items and a paren selector.
	{"1.0", "3.0-a37"},
	// An apostrophe inside a bare word.
	{"3.0-9ef", "3.0-9ef"},
	// The footers, by their Syntax line.
	{"1.1", "2.0"},
	{"3.0-1f8", "3.0-1f8"},
	{"3.0-30d", "3.0"},
	// A value a quote opens and closes with text between 2 runs, such as
	// `"x" "y"`, which 1.0 to 2.0 read whole.
	{"3.0-1f8", "3.0"},
}

const (
	tellRefusedNow = iota
	tellBrackets
	tellNewSpelling
	tellApostrophe
	tellFooter2
	tellFooter1f8
	tellFooter3
	tellQuoteRuns
)

// tellFooters are the Syntax line of each footer, and the tell it is.
var tellFooters = [...]struct {
	head, tag string
	tell      int
}{
	{"#    Syntax   ", "", tellFooter2},
	{"##    Syntax   ", "/v3.0.0/", tellFooter1f8},
	{"##    Syntax   ", "/v3.0.0-beta1/", tellFooter3},
}

// tellRun is a tell's run as bits of formatDays.
func tellRun(tell int) uint32 {
	at := func(n string) int {
		for i, f := range formatDays {
			if f.name == n {
				return i
			}
		}
		return 0
	}
	a, b := at(tellRuns[tell][0]), at(tellRuns[tell][1])
	return (uint32(1)<<(b+1) - 1) &^ (uint32(1)<<a - 1)
}

// mostLegal is the one format of left that reads the text most legally, as
// the last 2 steps of the design doc's Finding a file's format give it. Each
// counts the lines with a tell it refuses or reads as binding nothing, plus
// each footer its `init` didn't write. The lowest count wins, and a tie goes
// to the newest, so a format the tells take off loses to any they leave.
func mostLegal(text string, left uint32) uint32 {
	refused := map[int][]string{}
	for _, d := range Parse(text).Diagnostics() {
		if d.Severity == SeverityError {
			refused[d.Line] = append(refused[d.Line], d.Code)
		}
	}
	var against [len(formatDays)]int
	footers := uint32(0)
	raw := newRawLines(lexCurrent)
	var tok Tokens
	for i, line := range strings.Split(text, "\n") {
		rest, ok := raw.step(line)
		if !ok {
			continue
		}
		if strings.HasPrefix(rest, "#") {
			for _, ft := range tellFooters {
				if strings.HasPrefix(rest, ft.head) && strings.Contains(rest, ft.tag) {
					footers |= 1 << ft.tell
				}
			}
			continue
		}
		run := lineTells(rest, refused[i+1], &tok)
		for f := range against {
			against[f] += int(run >> f & 1)
		}
	}
	for _, tell := range [...]int{tellFooter2, tellFooter1f8, tellFooter3} {
		if footers>>tell&1 == 1 {
			wrote := tellRun(tell)
			for f := range against {
				against[f] += int(wrote>>f&1 ^ 1)
			}
		}
	}
	best := -1
	for f, n := range against {
		if left>>f&1 == 1 && (best < 0 || n <= against[best]) {
			best = f
		}
	}
	if best < 0 {
		return left
	}
	return 1 << best
}

// lineTells is the formats a line's tells count against, as bits of
// formatDays. codes are the errors these rules give the line. What these
// rules refuse is told by its code, and what they read clean by its tokens. A
// line these rules refuse for another reason has no tell, since the other
// formats refuse it too.
func lineTells(rest string, codes []string, tok *Tokens) uint32 {
	has := func(c string) bool {
		for _, x := range codes {
			if x == c {
				return true
			}
		}
		return false
	}
	if strings.HasPrefix(rest, "*") {
		if !has("E013") {
			return 0
		}
		return tellRun(tellRefusedNow) | quoteTells(rest, 1, tok)
	}
	if isItem(rest) {
		if len(codes) == 0 {
			return tellRun(tellNewSpelling)
		}
		return 0
	}
	Tokenize(rest, ':', false, RulesCurrent, tok)
	ledByDigit := tok.Misspelled >= 0 && tok.Misspelled < len(rest) && rest[tok.Misspelled] >= '0' && rest[tok.Misspelled] <= '9'
	run := uint32(0)
	if has("E026") || has("E029") || (has("E025") && strings.Contains(rest, "\r")) || (has("E014") && ledByDigit) || valueTold(rest, has, tok) {
		run |= tellRun(tellRefusedNow)
	}
	if len(codes) > 0 {
		plain := tok.Fault < 0 && tok.Array < 0
		for _, seg := range tok.Segments {
			if seg.Selector != nil {
				plain = false
			}
		}
		if sep := tok.Sep; plain && has("E017") && sep >= 0 {
			run |= quoteTells(rest, sep+1, tok)
		}
		return run
	}
	if tok.Array >= 0 {
		run |= tellRun(tellBrackets)
	}
	for _, seg := range tok.Segments {
		if seg.Selector != nil {
			run |= tellRun(tellNewSpelling)
			break
		}
	}
	for _, p := range tok.Elements {
		b := rest[p.Start:p.End]
		if p.Quote != QuoteNone {
			continue
		}
		found := false
		for k := 1; k+1 < len(b); k++ {
			if b[k] == '\'' && !isWspByte(b[k-1]) && !isWspByte(b[k+1]) {
				found = true
				break
			}
		}
		if found {
			run |= tellRun(tellApostrophe)
			break
		}
	}
	return run
}

// valueTold is a field value the format 3 value syntax refuses and every
// format before it read clean as text: a bare value with a quote, a tab, a
// bracket or a loose colon inside it (E025), or one a backtick opens and
// doesn't close (E017). A quote or an apostrophe that opens a value and never
// closes is E017 in every format, so it isn't one. A bracketed value or a
// selector in the line is refused by the older formats too.
func valueTold(rest string, has func(string) bool, tok *Tokens) bool {
	if tok.Array >= 0 {
		return false
	}
	for _, seg := range tok.Segments {
		if seg.Selector != nil {
			return false
		}
	}
	for _, p := range tok.Elements {
		switch p.Quote {
		case QuoteNone:
			if _, bad := bareTrouble(rest[p.Start:p.End], bareValue); bad && has("E025") {
				return true
			}
		case QuoteOpen:
			if p.Start < len(rest) && rest[p.Start] == '`' && has("E017") {
				return true
			}
		}
	}
	return false
}

// quoteTells is the formats that refuse a value from `from` the format 3
// value syntax refuses with E017, where 1.0 to 2.0 close every quote in it. A
// piece a quote opens and the same quote ends, with text between 2 quoted
// runs, such as `"x" "y"` or `'x' 'y'`, is refused by the pins from 3.0-1f8
// to 3.0-a37 too, which keep the text as typed. 1.0 to 2.0 read it whole,
// without its outer quotes. A backslash pair the pins and 1.0 to 2.0 read as
// an escape, such as `"t\"wo"`, is read clean by every format to 3.0-a37,
// and only 3.0-9ef on refuse it. A piece the 2.x rules leave open was refused
// by 1.0 to 2.0 as well, so it isn't one. Leaves tok holding the 2.x reading.
func quoteTells(rest string, from int, tok *Tokens) uint32 {
	opened := func() bool {
		for _, p := range tok.Elements {
			if p.Quote == QuoteOpen {
				return true
			}
		}
		return false
	}
	lexValue(rest, from, lexPin, tok)
	pinsOpen := opened()
	lexValue(rest, from, lexV2, tok)
	switch {
	case opened():
		return 0
	case pinsOpen:
		return tellRun(tellQuoteRuns)
	}
	return tellRun(tellRefusedNow)
}

// SchemaRef is the schema a document's `##    Schema   REF` line names: a
// path, or a URL for an editor to fetch. ok is false when no line names one,
// and when the only Schema line names nothing; ReadSchemaRef tells those
// apart. The first line naming one wins, and one inside a raw body is that
// block's content, as with the Format line. Either line may be indented,
// since the formatter indents a comment to the field below it. A relative
// path is the caller's to resolve, from the config file's directory.
func SchemaRef(text string) (string, bool) {
	r := ReadSchemaRef(text)
	return r.Value, r.Status == Good
}

// ReadSchemaRef is SchemaRef with a status: Good with the reference,
// NotFound when no line names a schema, or Empty when a Schema line has
// nothing after the word, so an unstamped file and a damaged line read
// apart. Any other text is a reference, whether or not it leads anywhere.
// Line is the line it is on.
func ReadSchemaRef(text string) Read[string] {
	text = strings.TrimPrefix(text, "\ufeff")
	word := trimEndWS(SchemaLineHead)
	if !strings.Contains(text, word) {
		return Read[string]{Status: NotFound}
	}
	// The Schema line is new in this format, so the blocks are the parser's.
	lines := newRawLines(lexCurrent)
	empty := 0
	for i, line := range strings.Split(text, "\n") {
		rest, ok := lines.step(line)
		if !ok {
			continue
		}
		if rest == word {
			if empty == 0 {
				empty = i + 1
			}
			continue
		}
		if r, ok := strings.CutPrefix(rest, SchemaLineHead); ok {
			if r = trimWsp(r); r != "" {
				return Read[string]{Value: r, Status: Good, Raw: &r, Line: i + 1}
			}
		}
	}
	if empty == 0 {
		return Read[string]{Status: NotFound}
	}
	none := ""
	return Read[string]{Status: Empty, Raw: &none, Line: empty}
}

// rawLines walks a document's lines and tells raw-body content from the rest,
// the way one rule set reads the file: the current rules find a block where
// the parser does, and the 2.x rules where the rewrite does.
type rawLines struct {
	rules lex
	tok   Tokens
	fence openFence
	// Only the blocks a line opens are wanted, not what the rewrite counts.
	dry migrating
}

func newRawLines(rules lex) *rawLines {
	return &rawLines{rules: rules, dry: migrating{rules: rules, pin: pinFromA37, fromV2: true}}
}

// step reads the next line. ok is false when it is part of a raw block,
// fences included; otherwise rest is its text past the indent and the blanks
// after it, as the parser reads a comment.
func (w *rawLines) step(line string) (rest string, ok bool) {
	body := strings.TrimRight(line, "\r")
	if w.fence.open {
		if isFenceClose(body, w.fence.ch, w.fence.length) {
			w.fence.open = false
		}
		return "", false
	}
	rest = trimEndWS(body[len(leadingWS(body)):])
	// Only a line with a run of three backticks or tildes can open a block,
	// so the rest skip the tokenizer.
	if strings.Contains(rest, "```") || strings.Contains(rest, "~~~") {
		if w.rules == lexCurrent {
			w.fence = opensRaw(rest, &w.tok)
		} else {
			migrateLine(rest, &w.tok, &w.fence, &w.dry)
		}
	}
	// A carriage return is a blank but never indent, so the parser takes
	// `\r##    Format   4` as the comment `##    Format   4`, and so does the
	// canonical form.
	return strings.TrimLeftFunc(rest, isWsp), true
}

// opensRaw is the raw block a line opens under the current rules: a fence
// line under a field, or a field line whose value is a fence, read as the
// parser reads them. A line refused for where it sits or for its text still
// takes its body. A line led by a fence character that opens no fence is a
// field line to the parser, as `~x: ~~~` is.
func opensRaw(rest string, tok *Tokens) openFence {
	rest = strings.TrimLeftFunc(rest, isWsp)
	var ch byte
	var length int
	var ok bool
	if rest[0] == '`' || rest[0] == '~' {
		ch, length, _, ok = childFence(rest, tok)
	}
	if !ok && isFieldText(rest) {
		Tokenize(rest, ':', false, RulesCurrent, tok)
		ch, length, _, ok = lineFence(tok, rest)
	}
	return openFence{ch: ch, length: length, open: ok}
}

// step is what turns a text in one format of formatDays into the next one's,
// as the design doc's Reading and converting says. A new format adds a row to
// formatSteps, and a kind here only when no step yet does what it needs.
// pin is set for stepPin only, and v2 for stepV2.
type step struct {
	kind stepKind
	pin  pinRules
	v2   v2Read
}

type stepKind int

const (
	// stepSame: the 2 formats read every line the same, but for lines the
	// older one refuses, which stay as typed. Nothing changes.
	stepSame stepKind = iota
	// stepV2: Migrate's rewrite from the 2.x rules, which lands on the
	// current format, with the reads of the format of 1.0 to 2.0 it starts
	// from.
	stepV2
	// stepPin: the rewrite from the rules of a pin from 3.0-1f8 to 3.0-a37
	// into the format 3 value syntax, where a backslash is text. It ends at
	// the current format. A line those rules refused stays as typed.
	stepPin
)

// pinRules is which escapes a pin from 3.0-1f8 to 3.0-a37 read in double
// quotes, the only place it read any, and which it refused. Later ones
// refuse more, so the order counts.
type pinRules int

const (
	// pinFrom30d: 3.0-1f8 and 3.0-30d: `\t`, `\n`, `\\`, `\"` and `\'`. Any
	// other backslash is text.
	pinFrom30d pinRules = iota
	// pinFromB10: 3.0-b10: also `\u` with 4 hex digits and `\U` with 8. Any
	// other pair is refused (E023).
	pinFromB10
	// pinFromF8e: 3.0-f8e: also refused is a value that starts like a
	// Windows path, a drive or a share, and holds `\t` or `\n` (E024).
	pinFromF8e
	// pinFromA37: 3.0-a37: as 3.0-f8e, and a line that doesn't tokenize
	// opens a raw block when a fence follows the first colon past where it
	// stopped, with no comment before that colon.
	pinFromA37
	// pinFromF8eOrA37: 3.0-a37 or an older pin, where neither from nor the
	// stamp named 3.0-a37 alone, since no text tells them apart. A line the 2
	// read a block apart on can't be read either way (2026112919211598).
	pinFromF8eOrA37
)

// v2Read is which of 1.0 to 2.0 a text read by the 2.x rules was written
// in, where they read a line otherwise. Their values and line syntax are the
// same.
type v2Read int

const (
	// v2Either: Migrate's own, with no format found: 1.2 keyed a quoted name
	// by its text as typed, and 2.0 resolved its backslash pairs, so a name
	// with one stays as typed and counts as lost.
	v2Either v2Read = iota
	// v2From10: 1.0: as 1.1, and it also matched a selector by its text as
	// typed, so one with a backslash pair could miss the instance 1.1 finds.
	v2From10
	// v2From11: 1.1 and 1.2 keyed a quoted name by its text as typed, so
	// `"a\"b"` and `'a"b'` were 2 fields, and matched a quoted selector
	// against an array's display form too, so `x["a, b"]` found `x: a, b`.
	v2From11
	// v2From20: 2.0 resolved a quoted name's backslash pairs.
	v2From20
)

// formatSteps is the step out of each format of formatDays but the current
// one, in the same order.
var formatSteps = [len(formatDays) - 1]step{
	{kind: stepV2, v2: v2From10},     // 1.0, read as 1.1 but where a fold was late
	{kind: stepV2, v2: v2From11},     // 1.1
	{kind: stepV2, v2: v2From20},     // 2.0
	{kind: stepPin, pin: pinFrom30d}, // 3.0-1f8, read as 3.0-30d but where a line has an error
	{kind: stepPin, pin: pinFrom30d}, // 3.0-30d
	{kind: stepPin, pin: pinFromB10}, // 3.0-b10
	{kind: stepPin, pin: pinFromF8e}, // 3.0-f8e
	{kind: stepPin, pin: pinFromA37}, // 3.0-a37
	{kind: stepSame},                 // 3.0-9ef, which refused an apostrophe inside a bare word
	{kind: stepSame},                 // 3.0-a65
}

// firstRewrite is the first step of the run from format to the current one
// that changes anything. found is false when every step from there is
// stepSame, as from the current format, or for ok false, a newer format's.
func firstRewrite(format string, ok bool) (step, bool) {
	at := len(formatSteps)
	for i, row := range formatDays {
		if ok && row.name == format {
			at = i
			break
		}
	}
	for _, s := range formatSteps[at:] {
		if s.kind != stepSame {
			return s, true
		}
	}
	return step{kind: stepSame}, false
}

// stepOf is firstRewrite for the format from or the text's stamp and the
// mtime gave. A file found to be 3.0-a37 may be from an older pin, since the
// mtime doesn't rule those out and no text tells them apart, so its step is
// 3.0-a37's only where from, else the stamp, names that format alone.
func stepOf(text, from, format string, ok bool) (step, bool) {
	s, found := firstRewrite(format, ok)
	if !found || s.kind != stepPin || s.pin != pinFromA37 {
		return s, found
	}
	var named uint32
	if from != "" {
		named = namedFormats(from)
	} else if stamp := ReadFormatVersion(text); stamp.Status == Good && stamp.Raw != nil {
		named = namedFormats(*stamp.Raw)
	}
	for i, row := range formatDays {
		if row.name == "3.0-a37" && named == 1<<i {
			return s, true
		}
	}
	return step{kind: stepPin, pin: pinFromF8eOrA37}, true
}

// convert is the text, written in format, as the current format reads it, one
// step per format in order, in memory. ok false, a newer format's, comes back
// as it is. told says a caller named the format, so every rewrite is made.
// from is the caller's, for stepOf.
func convert(text, from, format string, ok, told bool) Migration {
	if s, found := stepOf(text, from, format, ok); found {
		if toldAndLeft(text, told, s) {
			return Migration{Text: text, Current: true}
		}
		return migrateText(text, told, false, false, s, false, new([]int), new([]int))
	}
	return Migration{Text: text, Current: true, Lost: len(keptBy9ef(text, format, ok))}
}

// toldAndLeft says a pin's step is on a file stamped this format whole that loads clean, which the upgrade with the same from leaves as it is, since a told upgrade writes such a file, so the load reads it as it is too (2026120321351036).
func toldAndLeft(text string, told bool, s step) bool {
	return told && s.kind == stepPin && namesThis(ReadFormatVersion(text)) && Parse(text).ErrorCount() == 0
}

// keptBy9ef gives, in a file found to be 3.0-9ef, the field lines these rules give E001, which bind nothing now. 3.0-9ef kept each such field, with one E001 for its parent, as `srv(0).tls: on` after a `- ` item, and its step changes no text, so they count lost and the upgrade names them (2026120118015517).
func keptBy9ef(text, format string, ok bool) []int {
	if ok && format == "3.0-9ef" {
		return fieldsBesideItems(text)
	}
	return nil
}

// writtenStamps is the stamp lines shcl has written, head and format: `## SHCL format 3.0`, the info block's `##    Format   3.0`, and beta1's `##    Format   3`. Of the stamp lines, only these and one naming a newer format decide a file's format. Any other, as `2.0`, `1.1`, `3.0-a37` or `3.00`, is ignored and kept as typed, since shcl never wrote it (2026120908123388).
var writtenStamps = [3]string{"## SHCL format 3.0", "##    Format   3.0", "##    Format   3"}

// formatLineRead is ReadFormatVersion on text with the BOM already off.
// Digits that do not fit 32 bits read as the largest number that does: a
// format newer than this one, so the file is left alone like any other newer
// one.
//
// A Format line pasted into a raw body is that block's content, and taking it
// as the file's would rewrite a current file, or leave an old one alone. A
// stamp counts outside the blocks the parser finds. A line that names no
// number counts where these rules or 2.x's read it outside a block, and only
// when no stamp counts, and it never decides the format.
//
// Only a stamp line in writtenStamps, or one naming a newer format, counts, and every other is ignored. Of those, the newest decides, `3.0` over beta1's `3`, and the first of equals (2026120908123388).
func formatLineRead(text string) Read[int] {
	// Most documents have no Format line, and every load asks.
	if !strings.Contains(text, formatWord) && !strings.Contains(text, stampWord) {
		return Read[int]{Status: NotFound}
	}
	now := newRawLines(lexCurrent)
	then := newRawLines(lexV2)
	var newest, unread Read[int]
	// The minor of newest, and whether it has one, which decide between equal majors.
	var newestMinor int
	var newestDot bool
	// Cut a line at a time, as the reference does, and keep n off the heap
	// until a line names a format: a list of the lines, and an n per line,
	// each cost a blank line 16 bytes.
	for i, tail, more := 0, text, true; more; i++ {
		var line string
		line, tail, more = strings.Cut(tail, "\n")
		current, inNow := now.step(line)
		old, inThen := then.step(line)
		if !(inNow || inThen) {
			continue
		}
		rest := current
		if !inNow {
			rest = old
		}
		n, ok := strings.CutPrefix(rest, FormatLineHead)
		if !ok {
			n, ok = strings.CutPrefix(rest, StampHead)
		}
		if !ok {
			if rest != formatWord && rest != stampWord {
				continue
			}
			n = ""
		}
		v, minor, ok := stampFormat(n)
		if !ok {
			if unread.Line == 0 {
				raw := n
				unread = Read[int]{Status: BadType, Raw: &raw, Line: i + 1}
				if n == "" {
					unread.Status = Empty
				}
			}
			continue
		}
		counts := v > FormatMajor || (v == FormatMajor && minor > FormatMinor)
		for _, w := range writtenStamps {
			counts = counts || rest == w
		}
		if !inNow || !counts {
			continue
		}
		dot := strings.Contains(n, ".")
		if newest.Line == 0 || v > newest.Value || (v == newest.Value && (minor > newestMinor || (minor == newestMinor && dot && !newestDot))) {
			raw := n
			newest = Read[int]{Value: v, Status: Good, Raw: &raw, Line: i + 1}
			newestMinor, newestDot = minor, dot
		}
	}
	if newest.Line != 0 {
		return newest
	}
	if unread.Line != 0 {
		return unread
	}
	return Read[int]{Status: NotFound}
}

// restamp is the text with the Format line ReadFormatVersion found on line
// naming this format instead, indent and line end kept. False when the new
// line would not read as the file's stamp, as when a rewrite left it in a
// raw body, so a caller adds the line rather than lose it.
func restamp(text string, line int) (string, bool) {
	return restampAs(text, line, FormatLine)
}

// restampAs is restamp writing stamp on the line.
func restampAs(text string, line int, stamp string) (string, bool) {
	bom := ""
	if strings.HasPrefix(text, "\ufeff") {
		bom = "\ufeff"
	}
	var out strings.Builder
	out.Grow(len(text) + 4)
	out.WriteString(bom)
	for i, l := range strings.Split(text[len(bom):], "\n") {
		if i > 0 {
			out.WriteByte('\n')
		}
		if i+1 != line {
			out.WriteString(l)
			continue
		}
		// The indent and any carriage return after it stay, as step skips them.
		lead := l[:len(l)-len(strings.TrimLeftFunc(l, isWsp))]
		rest := trimEndWS(strings.TrimRight(l[len(lead):], "\r"))
		out.WriteString(lead)
		out.WriteString(stamp)
		out.WriteString(l[len(lead)+len(rest):])
	}
	s := out.String()
	now := formatLineRead(s[len(bom):])
	if now.Status != Good || now.Value != FormatMajor || now.Line != line {
		return "", false
	}
	return s, true
}

// restampedLead is the line a save writes for a Format line or stamp t, when
// that is another line.
func restampedLead(t string) (string, bool) {
	var line string
	switch {
	case strings.HasPrefix(t, FormatLineHead):
		line = FormatLine
	case strings.HasPrefix(t, StampHead):
		line = StampLine
	default:
		return "", false
	}
	return line, t != line
}

// repeats says which of a merge's lines repeat one of here: the same depth and
// text, or a Format line or stamp with the same head, whatever format each
// names. A save rewrites the line it reads to name this format, so a layer
// saved since and a base that wasn't would otherwise write the line twice.
func repeats(here, over []lead) []bool {
	dup := make([]bool, len(over))
	if len(here) == 0 || len(over) == 0 {
		return dup
	}
	type key struct {
		text  string
		depth int
	}
	keyOf := func(l *lead) key {
		for _, h := range [...]string{FormatLineHead, StampHead} {
			if strings.HasPrefix(l.text, h) {
				return key{h, l.depth}
			}
		}
		return key{l.text, l.depth}
	}
	had := make(map[key]bool, len(here))
	for i := range here {
		had[keyOf(&here[i])] = true
	}
	for i := range over {
		dup[i] = had[keyOf(&over[i])]
	}
	return dup
}

// namesThis says the stamp read names this format whole, as `3.0`, rather
// than beta1's major alone or a pin.
func namesThis(stamp Read[int]) bool {
	return stamp.Status == Good && stamp.Raw != nil && *stamp.Raw == fmt.Sprintf("%d.%d", FormatMajor, FormatMinor)
}

// stamped is the text a save writes: its stamp names this format. The line
// ReadFormatVersion finds is rewritten where it is, with its own head, and a
// text with none gets StampLine at the end. A text naming a newer format
// keeps its line, so the next load still sees it. False when the added line
// would not read as the stamp, as after a raw block left open.
func stamped(text string) (string, bool) {
	return stampedEol(text, majorityEol(text))
}

// stampedEol is stamped ending an added line with eol.
func stampedEol(text, eol string) (string, bool) {
	body := strings.TrimPrefix(text, "\ufeff")
	found := formatLineRead(body)
	if namesNewer(found) || namesThis(found) {
		return text, true
	}
	if found.Status == Good {
		head := ""
		if ls := strings.SplitN(body, "\n", found.Line+1); found.Line-1 < len(ls) {
			head = ls[found.Line-1]
		}
		line := FormatLine
		if strings.HasPrefix(strings.TrimLeft(head, " \t"), stampWord) {
			line = StampLine
		}
		if t, ok := restampAs(text, found.Line, line); ok {
			return t, true
		}
	}
	var out strings.Builder
	out.Grow(len(text) + len(StampLine) + 2)
	out.WriteString(text)
	if body != "" && !strings.HasSuffix(body, "\n") {
		out.WriteString(eol)
	}
	out.WriteString(StampLine)
	out.WriteString(eol)
	s := out.String()
	if !namesThis(formatLineRead(strings.TrimPrefix(s, "\ufeff"))) {
		return "", false
	}
	return s, true
}

// stampHint is the load's hint for a file whose stamp names a newer format than this one, a newer minor of this major included: H006. It reads the line the way ReadFormatVersion does, so the two never disagree. The number is quoted as written, leading zeros and all, since the read caps one too big for 32 bits. Only a stamp shcl wrote or a newer one counts, so no stamp names an older format, and H007, which named one, is no longer given (2026120908123388).
func stampHint(stamp Read[int]) (Diagnostic, bool) {
	if !namesNewer(stamp) {
		return Diagnostic{}, false
	}
	written := ""
	if stamp.Raw != nil {
		written = oneLine(*stamp.Raw)
	}
	return Diagnostic{Line: stamp.Line, Severity: SeverityHint, Code: "H006", Message: fmt.Sprintf(
		"the file names format %s, newer than this reader's format %d.%d, so some lines may read differently than written",
		written, FormatMajor, FormatMinor)}, true
}

// Migrate rewrites a document written under the 2.x rules so this parser
// reads the same tree. Each line is read with the 2.x tokenizer and
// rewritten only where the two rule sets disagree (value-syntax.md,
// Migration). A piece is written another way only where these rules would
// read it as other text than 2.x did: a backslash pair 2.x resolved, such as
// `\\` or `\t`, a real `◉`, a quote, tab or bracket in bare text, an open
// quote, which is quoted whole. A comma list goes in brackets, a `*` item
// becomes `- `, a bare name not led by a letter is quoted, and a selector
// goes from brackets to parens, its body quoted where these rules would
// refuse it bare. The `name:[disc]` selector sugar loses its colon, and on a
// last segment becomes `name: disc`, with `disc` written the way the
// formatter writes a value.
// Everything else - comments, blank lines, raw bodies, layout, a line 2.x
// could not read - comes through as written. One shape has no spelling here
// at all: a fence label holding a `#`, which 2.x ran to the end of the line
// and which now ends at the `#`. A quoted name with a backslash pair reads as
// from's format read it, and without from stays as written and counts in
// Lost, since 1.2 read it as typed and 2.0 resolved it. With from naming 1.0,
// 1.1 or 2.0, a raw body is written to read as that format read it, with the
// indent its lines shared taken off. Without from or a Format line, a body any
// of those formats read otherwise stays as typed and counts in Ambiguous. A
// file taken as 3.0-a37 or older, by from or its Format line, gets `[x]` for a
// scalar `x` beside a stacked list of `x` alone, since those were one instance
// then and a list isn't a scalar now.
// Which file this is cannot always be read off the text: `p: a,b` is an array
// under 2.x and one string under these rules, and a raw block can open where
// only one rule set sees it, so rewriting a 3.0 file changes what it says. So
// the version line decides. A file that names this format is returned
// untouched; one that names an older format, or a caller passing from, gets
// every rewrite. Anything else leaves those pieces alone where these rules
// read the line cleanly, counted in Ambiguous for the caller to refuse over.
// A rewritten file is stamped with the version line, so the second run has an
// answer the first one did not. An older Format line becomes that line where
// it is; a file with none gets it at the end.
//
// from names the format the file was written in, read as Upgrade reads it,
// and the rewrite is that format's step: from 1.0 to 2.0, the 2.x rewrite with
// that format's reads of a quoted name and a selector, and from 3.0-1f8 to
// 3.0-a37, that pin's. Without it, "" here, a quoted name with a backslash
// pair stays as typed and counts in Lost. A name KnownFormat refuses, such as
// `1.2`, converts nothing and sets BadFrom. A format whose steps rewrite
// nothing leaves the file untouched, and so does a pin's when the file's stamp names this format
// whole, which is what a rewrite from a pin names. A stamp naming a newer
// format leaves it untouched too, whatever from names.
func Migrate(text string, from string) Migration {
	return migrateFrom(text, from, true)
}

// MigrateUnstamped is Migrate without the version line or the migrated note,
// for a program that writes GenBanner itself, which includes the version line.
// The next run can tell the result is current only once that is written.
func MigrateUnstamped(text string, from string) Migration {
	return migrateFrom(text, from, false)
}

// migrateFrom is Migrate's reading of from, as Upgrade's with no mtime, into
// the step the rewrite takes.
func migrateFrom(text, from string, stamp bool) Migration {
	if from != "" && !KnownFormat(from) {
		return Migration{Text: text, Unfinished: true, BadFrom: true}
	}
	format, ok, told := fromFormat(text, nil, from)
	s := step{kind: stepV2}
	if told {
		var found bool
		if s, found = stepOf(text, from, format, ok); !found {
			return convert(text, "", "", false, true)
		}
	}
	if s.kind == stepPin && namesThis(ReadFormatVersion(text)) {
		return convert(text, "", "", false, true)
	}
	return migrateText(text, told, stamp, false, s, true, new([]int), new([]int))
}

// majorityEol is the line ending most of the text's lines end with. A tie
// goes to LF.
func majorityEol(text string) string {
	crlf := strings.Count(text, "\r\n")
	lf := strings.Count(text, "\n") - crlf
	if crlf > lf {
		return "\r\n"
	}
	return "\n"
}

// v2FenceClose is the fence run of a line that closed a raw block under 1.0
// to 2.0, which trimmed every White_Space character off its edges, where now
// only a space or a tab comes off.
func v2FenceClose(line string, ch byte, length int) (string, bool) {
	t := strings.TrimFunc(line, whiteSpace)
	if len(t) < length {
		return "", false
	}
	for i := 0; i < len(t); i++ {
		if t[i] != ch {
			return "", false
		}
	}
	return t, true
}

// rawLine is one raw body line as v2RawBody would write it: set, or as typed.
type rawLine struct {
	text string
	set  bool
}

// v2RawBody is a raw body as 1.0 to 2.0 read it, for the lines after its
// opening fence. Those formats took the indent shared by the body's lines
// that hold more than blanks off each line. 1.x blanked a line of blanks, and
// 2.0 took off what such a line shares with that indent. Now only the closing
// fence's indent comes off. So when a line would read otherwise now, each
// line that holds more than blanks is written as that indent and the text it
// read then, which a second run reads the same, and a line of blanks only
// where it reads otherwise. The rest stay as typed. A block that never closes
// stays as typed, since 2.x read it with an error and it is unfinished here.
// Migrate's own read, with no format found, keeps them all too, since the 2.x
// dev builds after 2.0 read a body as it reads now, and counts a body 1.0 to
// 2.0 read otherwise as ambiguous.
func v2RawBody(lines []string, ch byte, length int, v2 v2Read) []rawLine {
	if v2 == v2Either {
		return nil
	}
	var body []string
	nest, closed := "", false
	for _, l := range lines {
		b := strings.TrimRight(l, "\r")
		if _, ok := v2FenceClose(b, ch, length); ok {
			nest, closed = leadingWS(b), true
			break
		}
		body = append(body, b)
	}
	if !closed {
		return nil
	}
	blank := func(b string) bool { return strings.TrimFunc(b, whiteSpace) == "" }
	common, seen := "", false
	for _, b := range body {
		if blank(b) {
			continue
		}
		lead := leadingWS(b)
		if !seen {
			common, seen = lead, true
			continue
		}
		n := 0
		for n < len(common) && n < len(lead) && common[n] == lead[n] {
			n++
		}
		common = common[:n]
	}
	then := make([]string, len(body))
	same := true
	for k, b := range body {
		switch {
		case v2 == v2From20:
			then[k] = stripCommon(b, common)
		case blank(b):
			then[k] = ""
		default:
			then[k] = b[len(common):]
		}
		same = same && stripCommon(b, nest) == then[k]
	}
	if same {
		return nil
	}
	out := make([]rawLine, len(body))
	for k, b := range body {
		want := ""
		if then[k] != "" {
			want = nest + then[k]
		}
		keep := b == want
		if blank(b) {
			keep = stripCommon(b, nest) == then[k]
		}
		out[k] = rawLine{text: want, set: !keep}
	}
	return out
}

// v2ReadsBodyOtherwise says whether 1.0, 1.1 or 2.0 read a raw body, for the
// lines after its opening fence, otherwise than these rules do: with the indent
// its lines shared taken off, or closed on a line only they took as its closing
// fence.
func v2ReadsBodyOtherwise(lines []string, ch byte, length int) bool {
	for _, l := range lines {
		b := strings.TrimRight(l, "\r")
		if _, ok := v2FenceClose(b, ch, length); ok {
			if !isFenceClose(b, ch, length) {
				return true
			}
			break
		}
	}
	for _, v := range []v2Read{v2From11, v2From20} {
		for _, r := range v2RawBody(lines, ch, length, v) {
			if r.set {
				return true
			}
		}
	}
	return false
}

// pairs is what the pass before read, for a parse in v2FoldScalars that takes each scalar beside a list of it alone as that list. So a run of them, or one under another, is one pass rather than one each (2026122212024581).
type pairs struct {
	was *Document
	// For each list of one and each node with children.
	kids map[pairStep]int
	// A node of this parse, to where its parent was and where it was, -1 for nowhere. Its value changing takes it out.
	at map[int][2]int
	// The line at hand has one plain value.
	plain bool
	// The lines read as a list, in order.
	wrote []pairLine
	// How many lines that were a list already each list has, and where a folded node went.
	lists map[int]int
	into  map[int]int
	// An index line picked an instance after one of them, or none, which could differ pass by pass.
	index bool
}

type pairStep struct {
	parent int
	hash   uint64
}

// pairLine is a line read as a list, what its value is written as, and where it is, for kept.
type pairLine struct {
	line, parent     int
	name, text, with string
}

func newPairs(was *Document) *pairs {
	q := &pairs{was: was, kids: map[pairStep]int{}, at: map[int][2]int{}, lists: map[int]int{}, into: map[int]int{}}
	for p := range was.arena {
		for _, c := range was.arena[p].children {
			kid := &was.arena[c]
			if len(kid.children) == 0 && (kid.value.kind != vArray || len(kid.value.els) != 1) {
				continue
			}
			k := pairStep{p, mergeHash(kid.name, &kid.value)}
			if _, had := q.kids[k]; !had {
				q.kids[k] = c
			}
		}
	}
	return q
}

// end is where a node is once the folds are done.
func (q *pairs) end(n int) int {
	for {
		m, ok := q.into[n]
		if !ok {
			return n
		}
		n = m
	}
}

// kept says whether each line read as a list still has one beside it that was a list already. A list can go once the lines under a scalar move, and passes one at a time would have stopped there.
func (q *pairs) kept(doc *Document) bool {
	if q.index {
		return false
	}
	type list struct {
		parent     int
		name, text string
	}
	there := map[list]bool{}
	add := func(n int) {
		nd := &doc.arena[q.end(n)]
		if nd.value.kind == vArray && len(nd.value.els) == 1 {
			there[list{q.end(nd.parent), nd.name, nd.value.els[0].text}] = true
		}
	}
	for n := range doc.arena {
		if doc.arena[n].starList {
			add(n)
		}
	}
	for n, lines := range q.lists {
		if lines > 0 {
			add(n)
		}
	}
	for _, w := range q.wrote {
		if !there[list{q.end(w.parent), w.name, w.text}] {
			return false
		}
	}
	return true
}

func (q *pairs) step(at int, name string, v *value) int {
	c, ok := q.kids[pairStep{at, mergeHash(name, v)}]
	if !ok || !mergeEq(q.was.arena[c].name, &q.was.arena[c].value, name, v) {
		return -1
	}
	return c
}

func (q *pairs) has(line int) bool {
	i := sort.Search(len(q.wrote), func(i int) bool { return q.wrote[i].line >= line })
	return i < len(q.wrote) && q.wrote[i].line == line
}

// onePlain says whether a line's value is one the fold can write in brackets.
func onePlain(tok *Tokens) bool {
	return tok.Fault < 0 && tok.Sep >= 0 && tok.Array < 0 && len(tok.Elements) == 1
}

// v2FoldScalars: 1.0 to 3.0-a37 keyed an instance by its strings alone, so `k: x` and a list of `x` alone under the same parent were one instance, which a fold made where the list closed. A list isn't a scalar now, so they read as 2. Each such scalar is written as an array of one, and the text read again, since a line of the same scalar that folded into it reads apart then, and the lines under it can make a new pair. ok is false when nothing changes, else it gives the text, the lines written, and the lines of each such scalar left as it was because its line holds a child's value, as `k[x].c: 1` does (2026120111534761), or because foldPasses ran out.
func v2FoldScalars(text string) (string, []int, []int, bool) {
	// Only a stacked list or brackets make an array.
	if !strings.ContainsAny(text, "-[") {
		return "", nil, nil, false
	}
	lines := strings.Split(text, "\n")
	var tok Tokens
	var wroteAt, held []int
	type key struct{ name, text string }
	type hit struct {
		at   int
		with string
	}
	var was *Document
	for pass := 1; pass <= foldPasses; pass++ {
		joined := strings.Join(lines, "\n")
		var doc *Document
		var folded []pairLine
		if was != nil && pass > foldPlain {
			p := newParser()
			p.pairs = newPairs(was)
			if d := p.parse(joined, Standard); p.pairs.kept(d) {
				doc, folded = d, p.pairs.wrote
			}
		}
		if doc == nil {
			doc = Parse(joined)
		}
		var hits []hit
		stack := []int{root}
		for len(stack) > 0 {
			p := stack[len(stack)-1]
			stack = stack[:len(stack)-1]
			kids := doc.arena[p].children
			stack = append(stack, kids...)
			lists := map[key]bool{}
			for _, c := range kids {
				if v := &doc.arena[c].value; v.kind == vArray && len(v.els) == 1 {
					lists[key{doc.arena[c].name, v.els[0].text}] = true
				}
			}
			if len(lists) == 0 {
				continue
			}
			for _, c := range kids {
				nd := &doc.arena[c]
				if nd.value.kind == vCell && nd.line > 0 && lists[key{nd.name, nd.value.els[0].text}] {
					// A selector line made the instance, and the value on it is a child's.
					ownLine := true
					for _, k := range nd.children {
						if doc.arena[k].line == nd.line {
							ownLine = false
							break
						}
					}
					if ownLine {
						hits = append(hits, hit{nd.line, emitArray(nd.value.els[:1])})
					} else {
						held = append(held, nd.line)
					}
				}
			}
		}
		// The parse read these as written already, so only a hit needs another.
		for _, w := range folded {
			if writeFolded(lines, w.line, w.with, &tok, true) {
				wroteAt = append(wroteAt, w.line)
			}
		}
		again := false
		for _, h := range hits {
			last := pass == foldPasses
			if !writeFolded(lines, h.at, h.with, &tok, !last) {
				continue
			}
			again = true
			if last {
				held = append(held, h.at)
			} else {
				wroteAt = append(wroteAt, h.at)
			}
		}
		if !again {
			break
		}
		was = doc
	}
	if len(wroteAt) == 0 && len(held) == 0 {
		return "", nil, nil, false
	}
	sort.Ints(held)
	n := 0
	for i, l := range held {
		if i == 0 || l != held[i-1] {
			held[n] = l
			n++
		}
	}
	return strings.Join(lines, "\n"), wroteAt, held[:n], true
}

// The first passes read the text alone, so what they settle comes out as it always did. After them each reads what the one before found too. With lines left after the last, those count as lost, and the upgrade writes nothing.
const (
	foldPlain  = 8
	foldPasses = 16
)

// writeFolded writes with as the value of line at, or with write false only says whether it can be.
func writeFolded(lines []string, at int, with string, tok *Tokens, write bool) bool {
	if at < 1 || at > len(lines) {
		return false
	}
	line := lines[at-1]
	bom := ""
	if at == 1 && strings.HasPrefix(line, "\ufeff") {
		bom = "\ufeff"
	}
	body := strings.TrimRight(line[len(bom):], "\r")
	indent := leadingWS(body)
	rest := trimEndWS(body[len(indent):])
	lexLine(rest, ':', false, lexCurrent, tok)
	if !onePlain(tok) {
		return false
	}
	if write {
		start := len(bom) + len(indent)
		lines[at-1] = line[:start+tok.Value[0]] + with + line[start+tok.Value[1]:]
	}
	return true
}

// migrateText: beta takes a file naming this format as 2.x too, which only
// Upgrade asks for, once the caller has said so. s is the step the text's
// format starts with, and says which rules it was written by: a pin's, for a
// file found to be in one of those formats, whatever its Format line says, or
// 2.x's. stepSame doesn't come here. splitAt gets each line after which the
// old rules and these read a raw block apart, in a file known to be old, where
// the lines that follow count as lost, and in a 1.0 to 2.0 file nothing named old, each scalar the rewrite gives a list of it alone, which then counts as lost. ambiguousAt gets the line of each piece counted in ambiguous, in order, each once: for a raw body or a run of lines read apart, the line that opens it.
func migrateText(text string, fromV2, stamp, beta bool, s step, keepWhole bool, splitAt, ambiguousAt *[]int) Migration {
	pin := s.kind == stepPin
	whole := text
	bom := ""
	if strings.HasPrefix(text, "\ufeff") {
		bom = "\ufeff"
		text = text[len(bom):]
	}
	named := formatLineRead(text)
	version, hasVersion := named.Value, named.Status == Good
	// A newer stamp leaves the file alone whatever the step, as upgradeAt's early return does, so a pin's from can't rewrite it either (2026120414400080).
	if namesNewer(named) || (!pin && hasVersion && (version > FormatMajor || (version == FormatMajor && !beta))) {
		return Migration{Text: whole, Current: true}
	}
	st := migrating{rules: lexV2, pin: pinFromA37, fromV2: fromV2 || hasVersion || pin}
	if pin {
		st.rules, st.pin = lexPin, s.pin
	} else {
		st.v2 = s.v2
	}
	var bracketed []int
	// Where a file that does not say it is 2.x might be a 3.0 one, the lines
	// these rules already refuse are safe to rewrite.
	var refused []int
	if !st.fromV2 {
		for _, d := range Parse(text).Diagnostics() {
			if d.Severity == SeverityError {
				refused = append(refused, d.Line)
			}
		}
		sort.Ints(refused)
	}
	var out strings.Builder
	out.Grow(len(text) + 96)
	out.WriteString(bom)
	var tok Tokens
	var fence openFence
	changed := false
	// The output as the parser will read it, for where its raw blocks are.
	now := newRawLines(lexCurrent)
	split := false
	lines := strings.Split(text, "\n")
	// A raw body's lines as the format read them, from its opening line on.
	var rawBody []rawLine
	for i, line := range lines {
		if i > 0 {
			out.WriteByte('\n')
		}
		start := out.Len()
		rawThen := fence.open
		body := strings.TrimRight(line, "\r")
		cr := line[len(body):]
		if fence.open {
			// Only where the current rules read the same block.
			run, closedThen := "", false
			if st.v2 != v2Either && now.fence == fence {
				run, closedThen = v2FenceClose(body, fence.ch, fence.length)
			}
			var then rawLine
			if len(rawBody) > 0 {
				then, rawBody = rawBody[0], rawBody[1:]
			}
			switch {
			case isFenceClose(body, fence.ch, fence.length):
				fence.open = false
				out.WriteString(line)
			case closedThen:
				// A close only 1.0 to 2.0 read goes without the blanks that
				// hid it now.
				fence.open = false
				out.WriteString(leadingWS(body))
				out.WriteString(run)
				out.WriteString(cr)
				changed = true
			case then.set:
				out.WriteString(then.text)
				out.WriteString(cr)
				changed = true
			default:
				out.WriteString(line)
			}
		} else {
			indent := leadingWS(body)
			restFull := body[len(indent):]
			rest := trimEndWS(restFull)
			// lost counts lines, and one line can lose several values.
			lostBefore := st.lost
			st.bracketed = false
			st.eitherWay = false
			st.refusedNow = sortedHas(refused, i+1)
			ambiguousBefore := st.ambiguous
			migrated := migrateLine(rest, &tok, &fence, &st)
			if st.lost > lostBefore {
				st.lost = lostBefore + 1
			}
			if st.ambiguous > ambiguousBefore {
				*ambiguousAt = append(*ambiguousAt, i+1)
			}
			if st.bracketed {
				bracketed = append(bracketed, i+1)
			}
			if migrated != rest {
				changed = true
			}
			out.WriteString(indent)
			out.WriteString(migrated)
			out.WriteString(restFull[len(rest):])
			out.WriteString(cr)
		}
		// Lines one rule set reads as a raw body and the other as fields are
		// one more thing that reads two ways, counted once per run of them.
		_, outside := now.step(out.String()[start:])
		differs := !outside != rawThen
		if differs && !split && !st.fromV2 {
			st.ambiguous++
			if i == 0 {
				*ambiguousAt = append(*ambiguousAt, 1)
			} else {
				*ambiguousAt = append(*ambiguousAt, i)
			}
		}
		// Known to be old, a line the old rules refused stays as typed, and
		// where that opens or closes a block they didn't, the lines after it
		// read as another value (2026112913584407). A 1.0 to 2.0 file found
		// by its mtime is known to be old here too (2026112919212852).
		if differs && (st.fromV2 || st.v2 != v2Either) {
			st.lost++
			if n := len(*splitAt); !split && (n == 0 || (*splitAt)[n-1] != i) {
				*splitAt = append(*splitAt, i)
			}
		}
		split = differs
		// Where the line opens a block under 3.0-a37 and not under the pins
		// before it, and nothing said which, it reads apart under one of them
		// whatever the current rules read.
		if st.eitherWay {
			st.eitherWay = false
			st.lost++
			*splitAt = append(*splitAt, i+1)
		}
		// A body is written to read as it did only where the current rules
		// open the same block on the same line.
		if fence.open && !rawThen && now.fence == fence {
			rawBody = v2RawBody(lines[i+1:], fence.ch, fence.length, st.v2)
			// A file that may be 3.0 keeps the body as typed, and one 1.0 to
			// 2.0 read otherwise reads two ways.
			if st.v2 == v2Either && !st.fromV2 && v2ReadsBodyOtherwise(lines[i+1:], fence.ch, fence.length) {
				st.ambiguous++
				*ambiguousAt = append(*ambiguousAt, i+1)
			}
		}
	}
	// A scalar written as an array to fold as it did is E028 too where it heads lines of its own.
	if st.fromV2 {
		if t, at, held, ok := v2FoldScalars(out.String()); ok {
			out.Reset()
			out.WriteString(t)
			// It can put back what the line's own rewrite took off.
			changed = t != whole
			// sortedHas only asks, so a line twice does no harm.
			bracketed = append(bracketed, at...)
			sort.Ints(bracketed)
			// A scalar the fold can't write was one instance with its list then and is 2 now, so its line is named and counted lost, and the upgrade writes nothing, since the fresh text can load clean (2026120111534761).
			for _, l := range held {
				st.lost++
				*splitAt = append(*splitAt, l)
			}
			sort.Ints(*splitAt)
			u := (*splitAt)[:0]
			for k, l := range *splitAt {
				if k == 0 || l != u[len(u)-1] {
					u = append(u, l)
				}
			}
			*splitAt = u
		}
	} else if st.v2 != v2Either {
		// Found to be 1.0 to 2.0 with nothing that says so, a scalar beside a list of it that the rewrite made, as of a `*` list, was one instance then and is 2 now. The fold is left to a caller that names the format (2026112008173368), so the scalar's line is named and counted lost, and the upgrade writes nothing (2026112914012958). A pair the input already has was 2 then too, since those rules refused its `- ` line, so it stays.
		if _, at, held, ok := v2FoldScalars(out.String()); ok {
			at = append(at, held...)
			_, had, hadHeld, _ := v2FoldScalars(text)
			had = append(had, hadHeld...)
			sort.Ints(had)
			for _, l := range at {
				if !sortedHas(had, l) {
					st.lost++
					*splitAt = append(*splitAt, l)
				}
			}
			sort.Ints(*splitAt)
			u := (*splitAt)[:0]
			for k, l := range *splitAt {
				if k == 0 || l != u[len(u)-1] {
					u = append(u, l)
				}
			}
			*splitAt = u
		}
	}
	// A field beside a `- ` item under one parent is E001 now and binds nothing, and so is one indented under the item, or reaching the items through an index, as `srv(0).tls` (2026120110525687). Every format before 3.0-9ef refused a `- ` line and read the fields beside it, and read the fields beside a `*` item, which the rewrite makes a `- ` one. So in a file known to be old, each such field line counts lost and is named, and the upgrade writes nothing, as with `from`, whose own check names them (2026113008502166). One that may be 3.0 counts only the lines the rewrite gave the E001.
	if beside := fieldsBesideItems(out.String()); len(beside) != 0 {
		var had []int
		if !st.fromV2 && st.v2 == v2Either {
			had = fieldsBesideItems(text)
		}
		for _, l := range beside {
			if sortedHas(had, l) {
				continue
			}
			st.lost++
			if !fromV2 {
				*splitAt = append(*splitAt, l)
			}
		}
		sort.Ints(*splitAt)
		u := (*splitAt)[:0]
		for k, l := range *splitAt {
			if k == 0 || l != u[len(u)-1] {
				u = append(u, l)
			}
		}
		*splitAt = u
	}
	// An index line that counted 2 equal instances as 2, or a line between them, reads otherwise now, so it counts lost and is named, and the upgrade writes nothing (2026122212024657). The text can load clean.
	if apart := foldsApart(out.String()); len(apart) != 0 {
		// One that may be 3.0 counts only what the rewrite gave.
		var had []int
		if !st.fromV2 && st.v2 == v2Either {
			had = foldsApart(text)
		}
		for _, l := range apart {
			if !sortedHas(had, l) {
				st.lost++
				*splitAt = append(*splitAt, l)
			}
		}
		sort.Ints(*splitAt)
		*splitAt = uniqueSorted(*splitAt)
	}
	// 2.x let a comma list head lines of its own, and nothing spells that
	// now: in brackets it is E028, and as one string it reads as another
	// value.
	if len(bracketed) != 0 {
		for _, d := range Parse(out.String()).Diagnostics() {
			if d.Code == "E028" && sortedHas(bracketed, d.Line) {
				st.lost++
			}
		}
	}
	sort.Ints(*ambiguousAt)
	*ambiguousAt = uniqueSorted(*ambiguousAt)
	// Stamping a file whose ambiguous pieces were left alone would claim a
	// migration that did not finish, and the next run would then skip it. A
	// document that never closes its raw block has nowhere to put the line
	// either, under either rule set: appended, it would be another line of the
	// block's content. The lines end the way most of the file's do. An older
	// Format line becomes this one where it is, so the file names one format.
	unfinished := st.ambiguous > 0 || fence.open || now.fence.open
	// Told the file is 2.x, only a comma inside a pair is left for a look,
	// and the rest rewritten without a stamp would be rewritten again on the
	// next run. So nothing is. A load reads the rest converted.
	if keepWhole && st.fromV2 && st.ambiguous > 0 {
		return Migration{Text: whole, Ambiguous: st.ambiguous, Lost: st.lost, Unfinished: true}
	}
	if stamp && !unfinished {
		eol := majorityEol(text)
		addFormat := true
		if hasVersion {
			if t, ok := restamp(out.String(), named.Line); ok {
				out.Reset()
				out.WriteString(t)
				addFormat = false
			}
		}
		s := out.String()
		if (addFormat || changed) && s != "" && !strings.HasSuffix(s, "\n") {
			out.WriteString(eol)
		}
		if addFormat {
			out.WriteString(FormatLine)
			out.WriteString(eol)
		}
		// The note names 2.x, so a pin's rewrite goes without it.
		if changed && !pin {
			out.WriteString(MigratedLine)
			out.WriteString(eol)
		}
	}
	return Migration{Text: out.String(), Ambiguous: st.ambiguous, Lost: st.lost, Unfinished: unfinished}
}

// fieldsBesideItems gives the field lines the text's parse gives E001, in order. That code is only for a field line where a parent holds `- ` items, whatever its column or path.
func fieldsBesideItems(text string) []int {
	if !strings.Contains(text, "-") {
		return nil
	}
	var at []int
	for _, d := range Parse(text).Diagnostics() {
		if d.Code == "E001" {
			at = append(at, d.Line)
		}
	}
	sort.Ints(at)
	u := at[:0]
	for k, l := range at {
		if k == 0 || l != u[len(u)-1] {
			u = append(u, l)
		}
	}
	return u
}

// foldsApart gives the lines that read otherwise now that 2 equal blocks or lists of one name are one instance from the line that makes them equal. 1.1 to 3.0-a37 joined them at the end of the parse, and 1.0 never did, so an index on a line before that counted both, and a line between put its fields ahead of the second one's.
func foldsApart(text string) []int {
	// A fence or a stacked list under its field's line is what joins late.
	if !strings.Contains(text, "~~~") && !strings.Contains(text, "```") && !strings.Contains(text, "-") {
		return nil
	}
	p := newParser()
	p.late = true
	then := p.parse(text, Standard)
	if len(p.lateTwins) == 0 {
		return nil
	}
	now := Parse(text)
	// By name, since the order of 2 names is nothing a read sees.
	byName := func(d *Document, n int) []int {
		kids := append([]int(nil), d.arena[n].children...)
		sort.SliceStable(kids, func(i, j int) bool { return d.arena[kids[i]].name < d.arena[kids[j]].name })
		return kids
	}
	var at []int
	open := [][2]int{{root, root}}
	for len(open) > 0 {
		pair := open[len(open)-1]
		open = open[:len(open)-1]
		was, is := byName(then, pair[0]), byName(now, pair[1])
		for i, j := 0, 0; i < len(was) || j < len(is); {
			var w, n *nodeData
			if i < len(was) {
				w = &then.arena[was[i]]
			}
			if j < len(is) {
				n = &now.arena[is[j]]
			}
			if w != nil && n != nil && mergeEq(w.name, &w.value, n.name, &n.value) {
				open = append(open, [2]int{was[i], is[j]})
				i++
				j++
				continue
			}
			// The first of a name says it, so on to the next name.
			first := w
			if w == nil || n != nil && n.name < w.name {
				first = n
			}
			at = append(at, first.line)
			for i < len(was) && then.arena[was[i]].name == first.name {
				i++
			}
			for j < len(is) && now.arena[is[j]].name == first.name {
				j++
			}
		}
	}
	sort.Ints(at)
	return uniqueSorted(at)
}

// Upgraded is what Upgrade made of a document, and UpgradeFile of a file.
type Upgraded struct {
	// Text is the fresh file's text, or the input when Current, Ambiguous or
	// ErrorsLeft.
	Text string
	// Current: the input loads with no error under these rules and, with
	// from, migrates to the same text and names no older format, or its
	// stamp names this format whole, so it is left as it is. A file stamped
	// beta1's `Format 3` is current when FindFormat finds it to be 3.0-9ef or
	// later, unless from names an older format and it loads with an
	// error.
	Current bool
	// Format is the format the input was written for, which goes in the
	// backup's name: what its Format line names, else 2.
	Format int
	// Ambiguous is as Migration's. Nonzero means the text reads two ways and
	// nothing is written.
	Ambiguous int
	// Lost counts lines and values of the input the fresh text does not
	// carry over: the ones 2.x bound that nothing binds now, and the ones the
	// load of the migrated text drops. The backup still has them.
	Lost int
	// Diagnostics is what loading the input found, which is why it needed the
	// upgrade unless it loaded clean and from said it reads otherwise. Empty
	// when Current.
	Diagnostics []Diagnostic
	// Backup is where UpgradeFile put the original. Empty from Upgrade, and
	// when nothing was written.
	Backup string
	// ErrorsLeft is, with from, the input's lines still in error once
	// converted. With from or without, a line the old format refused, where
	// these rules open or close a raw block on it and that format didn't, or
	// the other way, alone. Without from or a Format line, in a file found to be 1.0 to 2.0, a scalar's line where the rewrite gives it a list of it alone under the same parent, as a `*` list of `x` beside `k: x`, since those formats read the 2 as one instance. In a file found to be older than 3.0-9ef, with or without from, an index line that counted 2 equal blocks or lists as 2, which are one from the line that makes them equal now, and a field line beside a `- ` item under one parent that these rules give E001 and that format read, as `c: 1` after `* a`. In a file found to be 3.0-9ef, every line these rules give E001, since 3.0-9ef kept its field, as `srv(0).tls: on` after `- web`.
	// Nonempty means nothing is written and Text is the input,
	// since the next run with from would take the fresh text for that format
	// again.
	ErrorsLeft []int
	// BadFrom: from names no format KnownFormat takes, such as `1.2` or
	// `2.0.0`, so nothing was converted and Text is the input. Current is
	// false, since nothing said the file needs nothing.
	BadFrom bool
}

// Upgrade is a config file written for an older format, made over for this
// one: the input run through MigrateUnstamped, then saved keeping its lines,
// so each line, blank ones included, stays where it was. With banner, the info
// block `init` writes goes at the end in place of an old one there. Without,
// an old one comes off as SetBanner(false) takes it, and the text ends with
// the stamp every save writes. Where the lines can't
// be kept, or keeping them keeps an error, it is written the way `fmt` writes
// it. A whole block above the first field stays, so a file with its
// block at the top comes out with 2, both naming this format. This and a save
// with SaveOptions.Banner are the library calls that write the block. A file
// whose stamp names this format whole comes back
// Current and untouched, and so does one that loads with no error under these
// rules, since a program calling this on every start must never rewrite a good
// file. from names the format the file was written in, by a name in
// FormatNames or a major alone, read as a stamp naming it would be, in place
// of the file's stamp and what FindFormat reads off it. "" is none. A name
// KnownFormat refuses, such as `1.2`, a newer format's or a pin no row has,
// converts nothing and sets BadFrom. A stamp naming a newer format leaves the
// file alone. With a 2.x or older format, a
// file that loads clean is still made over when Migrate would change it, as
// it would `p: a,b`, an array under 2.x and one string now. One it would not
// change that names an older format gets this format on that Format line, and
// nothing else. A file naming this major that loads with an error is taken as
// that format, as with a beta of 3.0 that wrote 2.x lines, and one that loads
// clean is left alone. With a pin, a file that loads clean is made over too,
// unless its stamp names this format whole, which is what the made-over file
// names. With from, any file is made
// over only when the fresh text loads clean; when it wouldn't, ErrorsLeft names
// the lines still in error. Pass from only for a file known to be old, never
// on every start: a file this format wrote that picks up an error later would
// be read by the old rules too.
//
// Without from, the file's format is FindFormat's, from the text alone, and
// only a format whose steps to this one rewrite anything gets made over: one
// from 3.0-9ef on is Current, its errors kept as typed, as a load with Migrate
// keeps them, but for an E001 line in one from 3.0-9ef, which ErrorsLeft names. One from 3.0-1f8 to 3.0-a37 goes through that format's step
// rather than MigrateUnstamped, and is made over even when it loads clean,
// since `"x\ty"` loads clean now and held a tab then. One from 1.0 to 2.0
// goes through the 2.x rewrite with that format's reads of a quoted name and a
// selector. A file stamped beta1's
// `Format 3` or a pin is read the same way, and the made-over file's Format
// line names this format whole. UpgradeDated takes the
// file's mtime too.
func Upgrade(text, from string, banner bool) Upgraded {
	return UpgradeDated(text, nil, from, banner)
}

// reads2Ways is E031's message, on a load with migrate.
const reads2Ways = "the line reads one way under the format the file was written in and another under these rules, so it was kept as typed; upgrade with --from, or an edit of the line, settles it"

// uniqueSorted drops the repeats from a sorted list.
func uniqueSorted(list []int) []int {
	out := list[:0]
	for _, n := range list {
		if len(out) == 0 || n != out[len(out)-1] {
			out = append(out, n)
		}
	}
	return out
}

// UpgradeDated is Upgrade, with mtime for FindFormat: the file's, in Unix
// seconds, or nil for text from no file. UpgradeFile passes the file's.
func UpgradeDated(text string, mtime *int64, from string, banner bool) Upgraded {
	return upgradeAt(text, mtime, from, banner, new([]int))
}

// upgradeAt is UpgradeDated, and ambiguousAt gets the line of each piece its Ambiguous counts, empty when that is 0.
func upgradeAt(text string, mtime *int64, from string, banner bool, ambiguousAt *[]int) Upgraded {
	named := ReadFormatVersion(text)
	version, hasVersion := named.Value, named.Status == Good
	up := Upgraded{Text: text, Current: true, Format: 2}
	if hasVersion {
		up.Format = version
	}
	if from != "" && !KnownFormat(from) {
		up.Current, up.BadFrom = false, true
		return up
	}
	if namesNewer(named) {
		return up
	}
	// The load's step table, in its upgrade form, so a format whose run is
	// all stepSame has nothing to do. beta1's `Format 3` names only a major,
	// so FindFormat reads it as the load does, with the mtime and the tells.
	format, ok, told := fromFormat(text, mtime, from)
	if !told {
		format, ok = FindFormat(text, mtime)
	}
	s, found := stepOf(text, from, format, ok)
	if !found {
		if kept := keptBy9ef(text, format, ok); len(kept) > 0 {
			up.Current = false
			up.Diagnostics = Parse(text).diags
			up.ErrorsLeft = kept
		}
		return up
	}
	pin := s.kind == stepPin
	before := Parse(text)
	clean := before.ErrorCount() == 0
	// A beta of 3.0 wrote this format's line too, so only the caller can say
	// a 2.x build wrote the file. One that loads clean is what an upgrade
	// leaves, so a second run over its output leaves it alone. A file found
	// to be from 3.0-1f8 to 3.0-a37 can load clean and still read otherwise,
	// as `"x\ty"` does, so it is made over as the load makes it over. One
	// stamped this format whole is what a told upgrade writes, so a second
	// run over it with the same from leaves it alone.
	if clean && ((!pin && (!told || (hasVersion && version == FormatMajor))) || (told && namesThis(named))) {
		// But a line 1.0 to 2.0 refused, which opens a raw block now and
		// opened none then, still turns the lines after it into a body. The
		// line is named, as with from (2026112919212852).
		if !pin && !told {
			var splitAt []int
			migrateText(text, false, false, true, s, false, &splitAt, new([]int))
			if len(splitAt) != 0 {
				up.Current = false
				up.Diagnostics = before.diags
				up.ErrorsLeft = splitAt
			}
		}
		return up
	}
	var splitAt []int
	m := migrateText(text, told, false, true, s, false, &splitAt, ambiguousAt)
	// A line the old rules refused, kept as typed, where these rules open or
	// close a raw block on it and those didn't, or the other way, turns the
	// lines after it into another value. Nothing is written, with or without
	// from, clean or not, and the line is named, since a canonical form that
	// closes the block can still load clean (2026112913584407).
	if m.Ambiguous == 0 && len(splitAt) != 0 {
		up.Current = false
		up.Diagnostics = before.diags
		up.ErrorsLeft = splitAt
		return up
	}
	// A 2.x file can load clean and still read differently now, as `a,b`
	// does. One migrate leaves as it was has nothing to do, but an older
	// Format line, which would keep the load's H007 hint, becomes this one.
	// One it left for a look isn't done.
	if clean && m.Text == text && m.Ambiguous == 0 {
		if !hasVersion || version >= FormatMajor {
			return up
		}
		if t, ok := restamp(text, named.Line); ok {
			up.Current = false
			up.Diagnostics = before.diags
			up.Text = t
		}
		return up
	}
	up.Current = false
	up.Diagnostics = before.diags
	up.Ambiguous = m.Ambiguous
	if m.Ambiguous != 0 {
		return up
	}
	fresh := Parse(m.Text)
	fresh.keepSource(m.Text)
	lost := m.Lost + fresh.LostCount()
	// migrate keeps every line where it was, so these are the input's.
	left := errorLines(fresh.diags)
	// Only 2.x's block is in `#` comments.
	fresh.swapBanner(banner, !pin)
	made := upgradeText(fresh, banner)
	// The block names this format, but a beta1 `Format 3` line above it is
	// the one read, and would send the next run to FindFormat again, so it
	// names this format too, as the stamp a save without the block writes.
	if read := ReadFormatVersion(made); read.Status == Good && !namesThis(read) && !namesNewer(read) {
		if t, ok := restamp(made, read.Line); ok {
			made = t
		}
	}
	// With from it goes only when that leaves it loading clean, or the next
	// run with it would read the result by the old rules again
	// (2026101515372401). Without, a line in error stays as typed, as on load.
	if told {
		if check := Parse(made); check.ErrorCount() != 0 {
			// Empty only if a clean text formats to one with an error, and then
			// the fresh text's own lines are better than none.
			if len(left) == 0 {
				left = errorLines(check.diags)
			}
			up.ErrorsLeft = left
			return up
		}
	}
	up.Lost = lost
	up.Text = made
	return up
}

// upgradeText is the fresh file's text, saved the way `set` saves, so each
// line of the input is on the same line here, blank ones included
// (2026102620591101). Where the lines can't be kept, or keeping them keeps an
// error the canonical form repairs, such as a missing colon, it is the
// canonical form. Without the info block, whose Format line names this format,
// both get the stamp a save writes.
func upgradeText(fresh *Document, banner bool) string {
	canonical := fresh.canonicalText()
	kept, ok := fresh.keepLinesText()
	if !banner {
		canonical = fresh.ToCanonical()
		kept, ok = fresh.keepLinesStamped()
	}
	if ok && Parse(kept).ErrorCount() <= Parse(canonical).ErrorCount() {
		return kept
	}
	return canonical
}

// UnconvertedLine is the first line of text, read from a file with mtime in Unix seconds, that was written for an older format and reads differently in this one, so a save that stamps the file as this format without converting it would change what it says, and true. Only a file whose stamp or mtime rules this format out counts as older here, as the first 2 of FindFormat's steps do, so a file with no stamp and a recent mtime, whose tells alone point at an older format, has none. 0 and false too when UpgradeDated without from leaves the text as it is, or changes only its stamp, block or layout. That covers a file found to be 3.0-9ef or later with no line it names, and a 1.x or 2.0 file that loads clean. A line ErrorsLeft names is the answer, else the first line the load with migrate rewrites. A text that reads 2 ways names the first line the conversion with its format given as from rewrites, or line 1. A save of a document loaded from such a file refuses with *SaveOldFormat, as ToTextKeepLines does, and `shcl` refuses its --write (2026120215010501).
func UnconvertedLine(text string, mtime *int64) (int, bool) {
	// The tells alone don't make a file older: one typed today with a slip is this format's.
	stamp := ReadFormatVersion(text)
	byStamp := uint32(0)
	if stamp.Status == Good && stamp.Raw != nil {
		byStamp = namedFormats(*stamp.Raw)
	}
	if namesNewer(stamp) || datedFormats(mtime, byStamp)>>(len(formatDays)-1) != 0 {
		return 0, false
	}
	up := UpgradeDated(text, mtime, "", false)
	if up.Current || up.BadFrom {
		return 0, false
	}
	if len(up.ErrorsLeft) > 0 {
		return up.ErrorsLeft[0], true
	}
	format, ok := FindFormat(text, mtime)
	if at := firstLineApart(text, convert(text, "", format, ok, false).Text); at != 0 {
		return at, true
	}
	if up.Ambiguous == 0 {
		return 0, false
	}
	if at := firstLineApart(text, convert(text, format, format, ok, true).Text); at != 0 {
		return at, true
	}
	return 1, true
}

// firstLineApart is the first line, counted from 1, where 2 texts with the same lines in the same places differ, line ends aside, or 0. The Format line or stamp ReadFormatVersion finds in each is skipped, since a save rewrites it anyway. Any other line that looks like one, as in a raw body, is a value no save rewrites, so it counts (2026120415341996).
func firstLineApart(a, b string) int {
	if apart := linesApart(a, b, true); len(apart) > 0 {
		return apart[0]
	}
	return 0
}

// linesApart is firstLineApart for every such line in order, or only the first with first.
func linesApart(a, b string, first bool) []int {
	sa, sb := ReadFormatVersion(a).Line, ReadFormatVersion(b).Line
	al := strings.Split(strings.TrimPrefix(a, "\uFEFF"), "\n")
	bl := strings.Split(strings.TrimPrefix(b, "\uFEFF"), "\n")
	var apart []int
	for i := 0; i < len(al) || i < len(bl); i++ {
		differ := false
		switch {
		case i < len(al) && i < len(bl):
			x, y := strings.TrimRight(al[i], "\r"), strings.TrimRight(bl[i], "\r")
			differ = x != y && !(i+1 == sa && i+1 == sb)
		case i < len(al):
			x := strings.TrimRight(al[i], "\r")
			differ = x != "" && i+1 != sa
		default:
			y := strings.TrimRight(bl[i], "\r")
			differ = y != "" && i+1 != sb
		}
		if differ {
			apart = append(apart, i+1)
			if first {
				return apart
			}
		}
	}
	return apart
}

// keptByStamp gives, with a from before this major, the lines of a file whose stamp names this major, as `3.0`, a pin or beta1's `Format 3`, that the upgrade with the same from rewrites, or refuses over as reading 2 ways or splitting a raw block, where the load with migrate reads the file as it is, since the stamp says it was converted. Only a file that loads with an error has any, as the upgrade leaves a clean one. A load with migrate gives each an E031 and counts it lost, and the save refuses (2026120116172612).
func keptByStamp(text string, mtime *int64, from string) []int {
	if from == "" || !KnownFormat(from) {
		return nil
	}
	named := ReadFormatVersion(text)
	if named.Status != Good || named.Value != FormatMajor || namesNewer(named) {
		return nil
	}
	format, ok, _ := fromFormat(text, mtime, from)
	s, found := stepOf(text, from, format, ok)
	if !found || s.kind != stepV2 || Parse(text).ErrorCount() == 0 {
		return nil
	}
	var splitAt, ambiguousAt []int
	m := migrateText(text, true, false, true, s, false, &splitAt, &ambiguousAt)
	lines := append(linesApart(text, m.Text, false), splitAt...)
	lines = append(lines, ambiguousAt...)
	sort.Ints(lines)
	out := lines[:0]
	for i, n := range lines {
		if i == 0 || n != lines[i-1] {
			out = append(out, n)
		}
	}
	return out
}

// errorLines is the lines with an error on them, in order, each once.
func errorLines(diags []Diagnostic) []int {
	var lines []int
	for _, d := range diags {
		if d.Severity == SeverityError {
			lines = append(lines, d.Line)
		}
	}
	sort.Ints(lines)
	n := 0
	for i, line := range lines {
		if i == 0 || line != lines[n-1] {
			lines[n] = line
			n++
		}
	}
	return lines[:n]
}

// sortedHas is true when the ascending list holds n.
func sortedHas(list []int, n int) bool {
	k := sort.SearchInts(list, n)
	return k < len(list) && list[k] == n
}

// edit is one edit to a line: replace start..end with the text.
type edit struct {
	start int
	end   int
	with  string
}

func splice(text string, edits []edit) string {
	sort.SliceStable(edits, func(a, b int) bool { return edits[a].start < edits[b].start })
	var out strings.Builder
	out.Grow(len(text) + 8)
	at := 0
	for _, e := range edits {
		out.WriteString(text[at:e.start])
		out.WriteString(e.with)
		at = e.end
	}
	out.WriteString(text[at:])
	return out.String()
}

// readsSame is true when the current tokenizer reads this spelling as one
// whole piece, quoted the same way, with exactly this text, so nothing has
// to change.
func readsSame(spelling string, quoted bool, logical string) bool {
	var tok Tokens
	TokenizeValue(spelling, 0, RulesCurrent, &tok)
	if len(tok.Elements) != 1 || tok.Value != [2]int{0, len(spelling)} {
		return false
	}
	p := &tok.Elements[0]
	_, _, bad := pieceFault(p, spelling, bareValue)
	return (p.Quote == QuoteSingle || p.Quote == QuoteDouble) == quoted && !bad && pieceText(p, spelling) == logical
}

// migrateSpelling is how a changed piece is written: the way the writer
// writes its text, so it reads back as that text. The text is the one 2.x
// read (v2Text).
func migrateSpelling(logical string, bare bool) string {
	if bare && !needsQuotes(logical) {
		return logical
	}
	return quoteText(logical)
}

// v2Text is the text 2.x read for a piece as written: `\t`, `\n`, `\\`, `\"`
// and `\'` resolved, in a value, an element and a selector body, bare or
// quoted. Any other backslash stays, and so does one at the end.
func v2Text(raw string) string {
	var out strings.Builder
	out.Grow(len(raw))
	for i := 0; i < len(raw); i++ {
		c := raw[i]
		if c != '\\' {
			out.WriteByte(c)
			continue
		}
		if i+1 == len(raw) {
			out.WriteByte('\\')
			continue
		}
		i++
		switch raw[i] {
		case 't':
			out.WriteByte('\t')
		case 'n':
			out.WriteByte('\n')
		case '\\', '"', '\'':
			out.WriteByte(raw[i])
		default:
			out.WriteByte('\\')
			out.WriteByte(raw[i])
		}
	}
	return out.String()
}

// oldText is the text the old rules read for a piece as written, quoted as
// quote says: v2Text under 2.x, and under the rules of 3.0-1f8 to 3.0-a37 the
// escapes in double quotes only.
func oldText(raw string, quote Quote, st *migrating) string {
	switch {
	case st.rules == lexPin && quote == QuoteDouble:
		return pinEscapes(raw, st.pin >= pinFromB10)
	case st.rules == lexPin:
		return raw
	default:
		return v2Text(raw)
	}
}

// pinEscapes is what 3.0-1f8 to 3.0-a37 read in double quotes: `\t`, `\n`,
// `\\`, `\"` and `\'` resolved, and with codepoints, from 3.0-b10, `\u` with
// 4 hex digits and `\U` with 8. Any other backslash stays.
func pinEscapes(raw string, codepoints bool) string {
	var out strings.Builder
	out.Grow(len(raw))
	for i := 0; i < len(raw); {
		if raw[i] != '\\' {
			out.WriteByte(raw[i])
			i++
			continue
		}
		i++
		if i >= len(raw) {
			out.WriteByte('\\')
			break
		}
		switch c := raw[i]; c {
		case 't':
			out.WriteByte('\t')
			i++
		case 'n':
			out.WriteByte('\n')
			i++
		case '\\', '"', '\'':
			out.WriteByte(c)
			i++
		default:
			if r, n, ok := pinCodepoint(c, raw[i+1:]); ok && codepoints {
				out.WriteRune(r)
				i += 1 + n
				continue
			}
			// The character after it is copied on the next pass.
			out.WriteByte('\\')
		}
	}
	return out.String()
}

// pinCodepoint is the character a `\u` or `\U` escape names under 3.0-b10 to
// 3.0-a37, and how many hex digits it takes: 4 after `u`, 8 after `U`. ok is
// false for any other kind, a short run, a surrogate or a value past
// U+10FFFF.
func pinCodepoint(kind byte, after string) (rune, int, bool) {
	var n int
	switch kind {
	case 'u':
		n = 4
	case 'U':
		n = 8
	default:
		return 0, 0, false
	}
	if len(after) < n {
		return 0, 0, false
	}
	var v uint32
	for j := 0; j < n; j++ {
		d := hexDigit(after[j])
		if d < 0 {
			return 0, 0, false
		}
		v = v<<4 | uint32(d)
	}
	if v > utf8.MaxRune || !utf8.ValidRune(rune(v)) {
		return 0, 0, false
	}
	return rune(v), n, true
}

// pinBadQuoted is true when the pin refused this double-quoted text: from
// 3.0-b10 a backslash pair it didn't know (E023), and from 3.0-f8e, in a
// value, `\t` or `\n` in text that starts like a Windows path, a drive or a
// share (E024).
func pinBadQuoted(raw string, value bool, pin pinRules) bool {
	if pin == pinFrom30d {
		return false
	}
	tab := false
	for i := 0; i < len(raw); i++ {
		if raw[i] != '\\' {
			continue
		}
		i++
		if i >= len(raw) {
			return true
		}
		switch c := raw[i]; c {
		case 't', 'n':
			tab = true
		case '\\', '"', '\'':
		case 'u', 'U':
			_, n, ok := pinCodepoint(c, raw[i+1:])
			if !ok {
				return true
			}
			i += n
		default:
			return true
		}
	}
	drive := len(raw) >= 3 && isASCIIAlpha(raw[0]) && raw[1] == ':' && raw[2] == '\\'
	return pin >= pinFromF8e && value && tab && (drive || strings.HasPrefix(raw, `\\`))
}

// oldRefused is true when the old rules refused a line, as tokenized by them,
// so it has no reading to keep and stays as typed. Only the rules of 3.0-1f8
// to 3.0-a37 are asked: a quote that never closes as a piece's last character
// (E017), a `[` first after the separator (E019), and from 3.0-b10 a bad
// escape in double quotes. The 2.x rewrite judges its lines itself.
func oldRefused(rest string, tok *Tokens, item bool, st *migrating) bool {
	if st.rules != lexPin {
		return false
	}
	quoted := func(p *Piece, value bool) bool {
		return p.Quote == QuoteOpen || (p.Quote == QuoteDouble && pinBadQuoted(rest[p.Start:p.End], value, st.pin))
	}
	for i := range tok.Segments {
		seg := &tok.Segments[i]
		if quoted(&seg.Name, false) || (seg.Selector != nil && quoted(seg.Selector, false)) {
			return true
		}
	}
	if tok.Sep < 0 && !item {
		return false
	}
	// A raw block's info string is not escape text.
	fenced := false
	if !item {
		_, _, _, fenced = fenceOpen(rest[tok.Value[0]:])
	}
	bracket := false
	if !item && len(tok.Elements) > 0 {
		p := &tok.Elements[0]
		bracket = p.Quote == QuoteNone && p.End > p.Start && rest[p.Start] == '['
	}
	if bracket {
		return true
	}
	if fenced {
		return false
	}
	for i := range tok.Elements {
		if quoted(&tok.Elements[i], true) {
			return true
		}
	}
	return false
}

// v2BracketArray is true when the old rules read this bare `[...]` body as the
// JSON-habit array rather than a discriminator: more than one element, where
// under 2.x a comma behind a backslash was not one.
func v2BracketArray(body string, rules lex) bool {
	var tok Tokens
	lexValue(body, 0, rules, &tok)
	return len(tok.Elements) > 1
}

// valueEdits collects the re-spellings a value's pieces need. Each piece is
// cut the 2.x way (a backslash shields the next character, an open quote is
// kept whole, a quote at both ends makes it quoted) and rewritten only where
// the current rules would read it as other text than 2.x did. 2.x resolved a
// backslash pair, so `"C:\\new"` is written `"C:\new"` and `C:\temp` gets the
// tab escape.
func valueEdits(text string, tok *Tokens, edits *[]edit, st *migrating) {
	for i := range tok.Elements {
		p := &tok.Elements[i]
		raw := text[p.Start:p.End]
		quoted := p.Quote == QuoteSingle || p.Quote == QuoteDouble
		a, b := p.Start, p.End
		if quoted {
			a, b = p.Start-1, p.End+1
		}
		if st.rules == lexV2 {
			v2EdgeEdits(text, a, b, edits)
		}
		// A comma or a `#` in a bare piece sat inside a quote 2.0 paired.
		if p.Quote == QuoteNone && !strings.ContainsAny(raw, "\\,#") && !strings.ContainsRune(raw, escapeMark) && raw != "" {
			if _, bad := bareTrouble(raw, bareValue); !bad {
				continue
			}
		}
		logical := oldText(raw, p.Quote, st)
		if readsSame(text[a:b], quoted, logical) {
			continue
		}
		spelling := migrateSpelling(logical, !(quoted || p.Quote == QuoteOpen))
		*edits = append(*edits, edit{start: a, end: b, with: spelling})
	}
}

// v2EdgeEdits: 2.x trimmed a blank the current rules keep, such as a no-break
// space or a vertical tab, at a piece's edges. A run of blanks on either side
// of the piece from a to b that holds one becomes a space, or nothing at the
// end of the line.
func v2EdgeEdits(text string, a, b int, edits *[]edit) {
	kept := func(run string) bool { return strings.IndexFunc(run, func(c rune) bool { return !isWsp(c) }) >= 0 }
	i := a
	for i > 0 {
		c, n := utf8.DecodeLastRuneInString(text[:i])
		if c == utf8.RuneError || !whiteSpace(c) {
			break
		}
		i -= n
	}
	if kept(text[i:a]) {
		with := " "
		if a == len(text) {
			with = ""
		}
		*edits = append(*edits, edit{start: i, end: a, with: with})
	}
	j := b
	for j < len(text) {
		c, n := utf8.DecodeRuneInString(text[j:])
		if c == utf8.RuneError || !whiteSpace(c) {
			break
		}
		j += n
	}
	if kept(text[b:j]) {
		with := " "
		if j == len(text) {
			with = ""
		}
		*edits = append(*edits, edit{start: b, end: j, with: with})
	}
}

// v2ArrayText is a 2.x value with a comma in brackets, since 2.x read every
// comma as an array. Its empty elements go, as 2.x dropped them. Each element
// is written the way the writer writes one inside `[]`, unless its quoted
// spelling already reads the same.
func v2ArrayText(text string, tok *Tokens, st *migrating) string {
	var out strings.Builder
	out.WriteByte('[')
	for i := range tok.Elements {
		p := &tok.Elements[i]
		if p.Quote == QuoteNone && p.End <= p.Start {
			continue
		}
		if out.Len() > 1 {
			out.WriteString(", ")
		}
		out.WriteString(v2ElementText(text, p, st))
	}
	out.WriteByte(']')
	return out.String()
}

// v2SplitCutsPair is true when a 2.x comma list's commas cut a backtick pair,
// or a paren, bracket or brace pair, in 2, as in `select a, b` in backticks or
// sma(close, 10). Only bare elements count, and a quoted one between keeps the
// pair open.
func v2SplitCutsPair(text string, tok *Tokens) bool {
	// The element each open mark sits in.
	tick := -1
	type mark struct {
		b  byte
		at int
	}
	var open []mark
	for k := range tok.Elements {
		p := &tok.Elements[k]
		if p.Quote != QuoteNone {
			continue
		}
		for j := p.Start; j < p.End; j++ {
			var shut byte
			switch b := text[j]; b {
			case '`':
				switch {
				case tick < 0:
					tick = k
				case tick < k:
					return true
				default:
					tick = -1
				}
				continue
			case '(', '[', '{':
				open = append(open, mark{b, k})
				continue
			case ')':
				shut = '('
			case ']':
				shut = '['
			case '}':
				shut = '{'
			default:
				continue
			}
			if n := len(open); n > 0 && open[n-1].b == shut {
				if open[n-1].at < k {
					return true
				}
				open = open[:n-1]
			}
		}
	}
	return false
}

// v2LoneBackslash is true for a 2.x item that ends in a lone backslash with a blank and a comma after it. Bare, 2.x would read `a\,` as an escaped comma, so it goes in quotes.
func v2LoneBackslash(text string, p *Piece, st *migrating) bool {
	run := 0
	for run < p.End-p.Start && text[p.End-1-run] == '\\' {
		run++
	}
	after := skipBlank(text, p.End, lexV2)
	return st.rules == lexV2 && run%2 == 1 && after < len(text) && text[after] == ','
}

// v2ElementText is one 2.x element, as the text 2.x read, the way the writer writes it, unless its quoted spelling already reads the same.
func v2ElementText(text string, p *Piece, st *migrating) string {
	logical := oldText(text[p.Start:p.End], p.Quote, st)
	quoted := p.Quote == QuoteSingle || p.Quote == QuoteDouble
	switch {
	case quoted && readsSame(text[p.Start-1:p.End+1], true, logical):
		return text[p.Start-1 : p.End+1]
	case p.Quote == QuoteNone && !needsQuotes(logical) && !v2LoneBackslash(text, p, st):
		return logical
	default:
		return quoteText(logical)
	}
}

// readsCleanNow is true when the current rules read a value with no fault, as
// one piece: then `a,b` is a string now and was an array under 2.x.
func readsCleanNow(text string, from int) bool {
	var tok Tokens
	TokenizeValue(text, from, RulesCurrent, &tok)
	return tok.Array < 0 && len(tok.Elements) == 1 && valueFault(&tok, text) == nil
}

// quotedNameNow is the name a quoted field name, quotes included, reads as
// under the current rules. ok is false when it does not read as one clean
// name.
func quotedNameNow(spelled string) (string, bool) {
	line := spelled + ":"
	var tok Tokens
	Tokenize(line, ':', false, RulesCurrent, &tok)
	if tok.Fault >= 0 || tok.Misspelled >= 0 || len(tok.Segments) != 1 {
		return "", false
	}
	seg := &tok.Segments[0]
	if seg.Selector != nil || (seg.Name.Quote != QuoteSingle && seg.Name.Quote != QuoteDouble) {
		return "", false
	}
	name, err := resolveMarks(line[seg.Name.Start:seg.Name.End])
	if err != nil {
		return "", false
	}
	return name, true
}

func migrateLine(rest string, tok *Tokens, fence *openFence, st *migrating) string {
	if rest == "" || strings.HasPrefix(rest, "#") {
		return rest
	}
	// A child-indent fence: 2.x read the info string to the end of the line.
	if ch, length, _, ok := fenceOpen(rest); ok {
		*fence = openFence{ch: ch, length: length, open: true}
		return rest
	}
	s := rest
	var edits []edit
	if strings.HasPrefix(rest, "*") && len(s) > 1 && isWspByte(s[1]) {
		lexValue(rest, 1, st.rules, tok)
		if oldRefused(rest, tok, true, st) {
			return rest
		}
		edits = append(edits, edit{start: 0, end: 1, with: "-"})
		// A bare comma was refused (E010), so there is nothing to convert.
		// A value's rules are an item's, and stricter about a colon, so
		// what reads clean as one reads clean as the other.
		if len(tok.Elements) == 1 {
			valueEdits(rest, tok, &edits, st)
		}
	} else {
		lexLine(rest, ':', false, st.rules, tok)
		// 3.0-a37 let a line that doesn't tokenize take a fence after its
		// colon, as the current rules do, and the older pins didn't. A `- `
		// line was a field line then, and is an item now, which takes none
		// (2026112919211598).
		if tok.Fault >= 0 && st.rules == lexPin && st.pin >= pinFromA37 {
			if ch, length, _, ok := lineFence(tok, rest); ok {
				*fence = openFence{ch: ch, length: length, open: true}
				st.eitherWay = st.pin == pinFromF8eOrA37
			}
		}
		if tok.Fault >= 0 || oldRefused(rest, tok, false, st) {
			return rest
		}
		// A quote in the name half moved the comment for 1.0 to 2.0, and not
		// for the 2.x builds after them, so a file that doesn't say which it
		// was written for reads 2 ways.
		if tok.Sep >= 0 && st.rules == lexV2 && !st.fromV2 {
			if q, _ := v2Quotes(rest, 0, tok.Sep, 0); q != 0 {
				var plain Tokens
				lexValue(rest, tok.Sep+1, lexV2, &plain)
				same := plain.Comment == tok.Comment && len(plain.Elements) == len(tok.Elements)
				for i := 0; same && i < len(plain.Elements); i++ {
					same = plain.Elements[i] == tok.Elements[i]
				}
				if !same {
					st.ambiguous++
					return rest
				}
			}
		}
		last := len(tok.Segments) - 1
		// A selector in brackets is E029 now, so its line never reads clean and
		// is rewritten whatever the file says it is. Only `name:[disc]` ending
		// the line is a value here.
		for i := range tok.Segments {
			if tok.Segments[i].Selector != nil && !(i == last && tok.Sep < 0) {
				st.refusedNow = true
			}
		}
		for i := range tok.Segments {
			seg := &tok.Segments[i]
			name := rest[seg.Name.Start:seg.Name.End]
			// A quoted name with a backslash pair read as typed under 1.2 and
			// resolved under 2.0, so unless the format was found the file
			// can't say which name it meant. It stays as written and counts
			// as lost. Any other backslash is text either way. Only a real
			// escape mark needs another spelling. A bare name not led by a
			// letter goes in quotes, since `-` then a blank would start a list
			// item now.
			// A file that does not say it is 2.x could be a 3.0 one. Where it
			// reads clean under these rules as well, it is left and counted.
			// Under the rules of 3.0-1f8 to 3.0-a37 a double-quoted name
			// resolved its escapes, and 2 spellings of one name were one, so
			// it gets the spelling of the name it read, as under 2.0. 1.x
			// keyed it by its text as typed, so it gets a spelling of that.
			logical := name
			var respell, cleanNow bool
			found := st.rules == lexPin ||
				(st.v2 != v2Either && (seg.Name.Quote == QuoteSingle || seg.Name.Quote == QuoteDouble))
			if found && seg.Name.Quote != QuoteNone {
				if strings.Contains(name, "\\") || strings.ContainsRune(name, escapeMark) {
					if st.v2 != v2From10 && st.v2 != v2From11 {
						logical = oldText(name, seg.Name.Quote, st)
					}
					now, ok := quotedNameNow(rest[seg.Name.Start-1 : seg.Name.End+1])
					respell = !ok || now != logical
					cleanNow = ok
				} else {
					cleanNow = true
				}
			} else if seg.Name.Quote == QuoteSingle || seg.Name.Quote == QuoteDouble {
				pair := v2Text(name) != name
				if pair {
					st.lost++
				}
				if !pair && (strings.Contains(name, "\\") || strings.ContainsRune(name, escapeMark)) {
					now, ok := quotedNameNow(rest[seg.Name.Start-1 : seg.Name.End+1])
					respell = !ok || now != name
					cleanNow = ok
				}
			} else {
				// `-` then a blank is a list item now.
				cleanNow = name == "-" && (seg.Name.End >= len(s) || isWspByte(s[seg.Name.End]))
				respell = !isASCIIAlpha(name[0])
			}
			if respell && cleanNow && !st.fromV2 && !st.refusedNow {
				st.ambiguous++
			} else if respell {
				a, b := seg.Name.Start, seg.Name.End
				if seg.Name.Quote != QuoteNone {
					a, b = seg.Name.Start-1, seg.Name.End+1
				}
				edits = append(edits, edit{start: a, end: b, with: escapeName(logical)})
			}
			sel := seg.Selector
			if sel == nil {
				continue
			}
			quoted := sel.Quote == QuoteSingle || sel.Quote == QuoteDouble
			// Back from the body to the `[`, and forward to the `]`.
			open := sel.Start
			if quoted {
				open = sel.Start - 1
			}
			for open > 0 && isWspByte(s[open-1]) {
				open--
			}
			open--
			close := sel.End
			if quoted {
				close = sel.End + 1
			}
			for s[close] != ']' {
				close++
			}
			colon := -1
			k := open
			for k > 0 && isWspByte(s[k-1]) {
				k--
			}
			if k > 0 && s[k-1] == ':' {
				colon = k - 1
			}
			body := rest[sel.Start:sel.End]
			spelled := body
			if quoted {
				spelled = rest[sel.Start-1 : sel.End+1]
			}
			// 2.x matched a selector by its text with the backslash pairs
			// resolved, as it read a value.
			logical = oldText(body, sel.Quote, st)
			if i == last && tok.Sep < 0 {
				if colon >= 0 {
					// `name:[disc]` with nothing after it: 2.x read it as
					// `name: disc`. Two or more elements in there was refused
					// as a bracket array - a comma behind a backslash was not
					// one - and an index or the wildcard was refused as a
					// selector, so those stay as written. A bare body moves
					// into a value, where a fence run opens a raw block and a
					// leading `[` opens an array, so the emitter writes it.
					if !quoted && (indexShape(body) || body == "*") {
						return rest
					}
					// 2.x bound the bracket array, as one folded string. There
					// is no spelling to move that to - in brackets it is an
					// array of several now - so the binding goes, and the
					// caller hears about it rather than reading exit 0.
					if !quoted && v2BracketArray(body, st.rules) {
						st.lost++
						return rest
					}
					// `[a]` is a one-element array now.
					if !st.fromV2 && !st.refusedNow {
						var now Tokens
						TokenizeValue(rest, colon+1, RulesCurrent, &now)
						if now.Array >= 0 && now.ArrayFault < 0 && valueFault(&now, rest) == nil {
							st.ambiguous++
							return rest
						}
					}
					var spelling string
					switch {
					case !quoted:
						spelling = migrateSpelling(logical, true)
					case readsSame(spelled, true, logical):
						spelling = spelled
					default:
						spelling = migrateSpelling(logical, false)
					}
					edits = append(edits, edit{start: colon, end: close + 1, with: ": " + spelling})
					continue
				}
			} else if colon >= 0 {
				// The colon goes, and one space after it when the author
				// spaced both sides, so `base : [x]` comes out `base (x)`.
				end := colon + 1
				if colon > 0 && isWspByte(s[colon-1]) && isWspByte(s[colon+1]) {
					end++
				}
				edits = append(edits, edit{start: colon, end: end})
			}
			index := !quoted && (indexShape(body) || body == "*")
			// 2.x matched an array value by its display form, and a selector
			// matches one plain value now, so nothing spells this. 1.x did
			// that for a quoted one too, and 1.0 matched a backslash pair as
			// typed, so the line can't say which instance it meant.
			v1Miss := false
			if !index {
				switch st.v2 {
				case v2From10:
					v1Miss = (quoted && strings.Contains(logical, ", ")) || logical != body
				case v2From11:
					v1Miss = quoted && strings.Contains(logical, ", ")
				}
			}
			if v1Miss || (!index && !quoted && v2BracketArray(body, st.rules)) {
				st.lost++
				return rest
			}
			edits = append(edits, edit{start: open, end: open + 1, with: "("}, edit{start: close, end: close + 1, with: ")"})
			// A backslash pair 2.x resolved, a quote or a blank the body has
			// bare, a paren, or a real escape mark needs another spelling.
			if !index && !selectorReadsBack(spelled, logical, quoted) {
				spelling := migrateSpelling(logical, false)
				// Nothing reads back as that body, so there is no way to
				// write it in parens.
				if !selectorReadsBack(spelling, logical, true) {
					st.lost++
					return rest
				}
				a, b := sel.Start, sel.End
				if quoted {
					a, b = sel.Start-1, sel.End+1
				}
				edits = append(edits, edit{start: a, end: b, with: spelling})
			}
		}
		if tok.Sep >= 0 {
			// A same-line fence: the info string ran to the end of the line.
			if ch, length, _, ok := fenceOpen(rest[tok.Value[0]:]); ok {
				*fence = openFence{ch: ch, length: length, open: true}
				return splice(rest, edits)
			}
			sep := tok.Sep
			if len(tok.Elements) > 1 {
				// 2.x split `sma(close, 10)` in 2, but nobody means half a
				// pair, so it waits for a look whatever the file is. A file
				// that does not say it is 2.x could be a 3.0 one, where `a,b`
				// is a string. `a, b` is an error there, so it is safe.
				if v2SplitCutsPair(rest, tok) {
					st.ambiguous++
				} else if st.fromV2 || !readsCleanNow(rest, sep+1) {
					kept := tok.ElementCount()
					// Only empty slots, which 2.x dropped: an empty value.
					if kept == 0 {
						edits = append(edits, edit{start: sep + 1, end: tok.Value[1]})
					} else if kept == 1 {
						// One left, which 2.x read as the plain value: `s,`
						// is `s`, and joins a `k: s` beside it, which `[s]`
						// would not.
						for i := range tok.Elements {
							p := &tok.Elements[i]
							if p.Quote != QuoteNone || p.End > p.Start {
								edits = append(edits, edit{start: tok.Value[0], end: tok.Value[1], with: v2ElementText(rest, p, st)})
								break
							}
						}
					} else {
						st.bracketed = true
						edits = append(edits, edit{start: tok.Value[0], end: tok.Value[1], with: v2ArrayText(rest, tok, st)})
					}
				} else {
					st.ambiguous++
				}
			} else {
				before := len(edits)
				valueEdits(rest, tok, &edits, st)
				if !st.fromV2 && !st.refusedNow && len(edits) > before && readsCleanNow(rest, sep+1) {
					edits = edits[:before]
					st.ambiguous++
				}
			}
		}
	}
	return splice(rest, edits)
}

// ---------------------------------------------------------------------------
// Path scanner (shared by file lines and accessor queries)
// ---------------------------------------------------------------------------

type selKind int

const (
	selByValue selKind = iota
	selByIndex
	selWildcard
)

type selector struct {
	kind  selKind
	value string
	index uint64
	// quoted: the selector text was quoted in the path. A quoted selector is
	// scalar-only - it matches a single-element value whose logical string
	// equals the text - so quoting distinguishes the scalar "a, b" from the
	// two-element list a, b, the same way quoting escapes elsewhere.
	quoted bool
}

type segment struct {
	name    string // folded, escapes resolved
	nameSrc string // as authored: unfolded, quotes stripped, escapes as written
	sel     *selector
	star    bool // bare `*` name wildcard; quoted "*" stays a literal name
}

type pathScan struct {
	segments  []segment
	valueText string // text after the separator colon, before any comment, trimmed
	hasValue  bool   // there was a separator colon
}

// parseIndex mirrors the reference's unsigned-integer parse: one optional
// leading '+', then ASCII digits, 64-bit range.
func parseIndex(s string) (uint64, bool) {
	t := s
	if t != "" && t[0] == '+' {
		t = t[1:]
	}
	if t == "" || !allDigits(t) {
		return 0, false
	}
	n, err := strconv.ParseUint(t, 10, 64)
	if err != nil {
		return 0, false
	}
	return n, true
}

// selectorOf is what a selector body means: `*` the wildcard, an index shape
// an index, a quoted body a value match, anything else a bare value match.
func selectorOf(p *Piece, text string) selector {
	body := pieceText(p, text)
	if p.Quote == QuoteSingle || p.Quote == QuoteDouble {
		// quotes force a value match, even numeric - and scalar-only
		return selector{kind: selByValue, value: body, quoted: true}
	}
	if body == "*" {
		return selector{kind: selWildcard}
	}
	if n, ok := parseIndex(body); ok {
		return selector{kind: selByIndex, index: n}
	}
	if indexShape(body) {
		// All digits but past uint64: an index no instance can have, not a
		// value selector that would create one on a write.
		return selector{kind: selByIndex, index: math.MaxUint64}
	}
	return selector{kind: selByValue, value: body}
}

// fault is why a line is refused, and whether its name still reads (opens):
// then the line holds its level open, so what is written under it loads under
// that name. at is where on the line it went wrong, as a byte offset into the
// text after the indent, for a message that names the column; -1 when none.
type fault struct {
	code  string
	msg   string
	opens bool
	at    int
}

func newFault(code, msg string, opens bool) *fault {
	return &fault{code: code, msg: msg, opens: opens, at: -1}
}

// bareKind is where a bare piece sits, which sets what it may hold
// (value-syntax.md, Specification).
type bareKind int

const (
	// bareValue is a field value: spaces are fine, and a loose comma splits it.
	bareValue bareKind = iota
	// bareItem is a list item: as a value, but a loose colon is judged later.
	bareItem
	// bareElement is an element in `[]`: no whitespace, and every comma splits.
	bareElement
	// bareSelector is a selector body: no whitespace, colon, comma, bracket
	// or paren either, and no `#` to start it.
	bareSelector
)

func (k bareKind) what() string {
	switch k {
	case bareItem:
		return "list item"
	case bareElement:
		return "array element"
	case bareSelector:
		return "selector"
	}
	return "value"
}

// looseColon: a colon at i of raw with whitespace or the end after it, what a
// field line run into the one before it looks like.
func looseColon(raw string, i int) bool {
	if raw[i] != ':' {
		return false
	}
	if i+1 >= len(raw) {
		return true
	}
	r, _ := utf8.DecodeRuneInString(raw[i+1:])
	return whiteSpace(r)
}

// inWord says the apostrophe at i of raw has text right before and after it,
// such as O'Brien: bare text in a value or item, since only a first character
// opens a quote.
func inWord(raw string, i int) bool {
	before, nb := utf8.DecodeLastRuneInString(raw[:i])
	after, na := utf8.DecodeRuneInString(raw[i+1:])
	return nb > 0 && na > 0 && !whiteSpace(before) && !whiteSpace(after)
}

// bareTrouble is what a bare piece may not hold (E025): the first such
// character, named with the fix for the message.
func bareTrouble(raw string, kind bareKind) (string, bool) {
	what := kind.what()
	strict := kind == bareElement || kind == bareSelector
	// The old `[#N]` index. A file line reads that `#` as a comment, so only
	// a lookup path gets here with one.
	if kind == bareSelector && strings.HasPrefix(raw, "#") {
		return "a '#' at the start of a bare selector; an index is a bare number as in x(0), and a value that starts with '#' is quoted", true
	}
	for i, c := range raw {
		var trouble string
		switch {
		case c == '\'' && !strict && inWord(raw, i):
			continue
		case c == '\'' || c == '"' || c == '`':
			trouble = "a quote"
		case c == '[' || c == ']':
			trouble = "a bracket"
		case (c == '(' || c == ')') && kind == bareSelector:
			trouble = "a paren"
		case c == '\t' && !strict:
			trouble = "a tab"
		case c == ' ' && strict:
			trouble = "a space"
		case whiteSpace(c) && strict:
			trouble = "whitespace"
		case whiteSpace(c) && c != ' ':
			trouble = "whitespace other than a space"
		case (c == ':' || c == ',') && kind == bareSelector:
			if c == ':' {
				return "a colon in a bare selector; quote it", true
			}
			return "a comma in a bare selector; quote it", true
		case c == ':' && kind != bareItem && looseColon(raw, i):
			if i+1 == len(raw) {
				return "a colon at the end of a bare " + what + "; quote it", true
			}
			if kind == bareValue {
				return "a colon then a space in a bare value; put each field on its own line, or quote the value", true
			}
			return "a colon then a space in a bare " + what + "; quote it", true
		default:
			continue
		}
		return trouble + " in a bare " + what + "; quote it", true
	}
	return "", false
}

// pieceFault is what is wrong with one piece of value text: an open quote
// (E017), a bad escape (E023), or what a bare piece of its kind may not hold
// (E025). A backtick value is raw, so only an open one is wrong.
func pieceFault(p *Piece, text string, kind bareKind) (code, msg string, bad bool) {
	raw := text[p.Start:p.End]
	switch p.Quote {
	case QuoteOpen:
		return "E017", "unterminated quote in " + kind.what(), true
	case QuoteBacktick:
		return "", "", false
	}
	if strings.ContainsRune(raw, escapeMark) {
		if _, err := resolveMarks(raw); err != nil {
			return "E023", err.Error(), true
		}
	}
	if p.Quote == QuoteNone {
		if m, ok := bareTrouble(raw, kind); ok {
			return "E025", m, true
		}
	}
	return "", "", false
}

// arrayFault is a malformed bracket array (E019). Only the value is wrong, so
// the name still reads.
func arrayFault(tok *Tokens) *fault {
	if tok.ArrayFault < 0 {
		return nil
	}
	return newFault("E019", "malformed array, "+tok.ArrayFaultReason+"; quote the value if it is text", true)
}

// valueFault is the first fault in a value: one of its pieces, then a loose
// comma outside brackets (E026). A piece first, since an open quote or a
// space is what a comma beside it most often means. Only the value is wrong,
// so the name still reads.
func valueFault(tok *Tokens, text string) *fault {
	kind := bareValue
	if tok.Array >= 0 {
		kind = bareElement
	}
	for i := range tok.Elements {
		if code, msg, bad := pieceFault(&tok.Elements[i], text, kind); bad {
			return newFault(code, msg, true)
		}
	}
	if tok.Array < 0 && len(tok.Elements) > 1 {
		return newFault("E026", "a comma then a space or the end in a bare value; write an array in brackets as [a, b], or quote the text", true)
	}
	return nil
}

// itemFault is why a stacked item's value is refused: an array, since arrays
// do not nest (E019), what a value is refused for, a loose comma (E026), or a
// colon with whitespace or the end after it, the way YAML starts an object in
// a list (E027).
func itemFault(tok *Tokens, text string) *fault {
	if tok.Array >= 0 {
		return newFault("E019", "a list item is one value, and arrays don't nest; quote the item if it is text", true)
	}
	for i := range tok.Elements {
		if code, msg, bad := pieceFault(&tok.Elements[i], text, bareItem); bad {
			return newFault(code, msg, true)
		}
	}
	if len(tok.Elements) > 1 {
		return newFault("E026", "a comma then a space or the end in a list item; an item is one value, so quote the text", true)
	}
	if len(tok.Elements) > 0 {
		if _, ok := elementOf(&tok.Elements[0], text); !ok {
			return newFault("E009", "empty list element", true)
		}
	}
	if len(tok.Elements) == 1 && tok.Elements[0].Quote == QuoteNone {
		p := &tok.Elements[0]
		raw := text[p.Start:p.End]
		for i := range raw {
			if looseColon(raw, i) {
				return newFault("E027", "a list item with a colon then a space or the end; write a list of objects as instances, or quote the item if it is text", true)
			}
		}
	}
	return nil
}

// pathFault is a fault in a path that leaves its name unread: a bad escape in
// a quoted name, or anything a value could have wrong in a selector body. The
// line takes its block with it, since there is no name to hold open.
func pathFault(tok *Tokens, text string) *fault {
	for i := range tok.Segments {
		name := &tok.Segments[i].Name
		if name.Quote == QuoteSingle || name.Quote == QuoteDouble {
			if _, err := resolveMarks(text[name.Start:name.End]); err != nil {
				return newFault("E023", err.Error(), false)
			}
		}
		if sel := tok.Segments[i].Selector; sel != nil {
			if code, msg, bad := pieceFault(sel, text, bareSelector); bad {
				return newFault(code, msg, false)
			}
		}
	}
	return nil
}

// lineFault is why a field line that scanned is refused: a path that does
// not read, a bare name that breaks the spelling rule, a malformed bracket
// array, a bare comma, or a value with an open quote, a bad escape, or
// whitespace or a quote in bare text. A raw block's info string is not value
// text, so a fence line's value is not judged.
func lineFault(tok *Tokens, text string) *fault {
	if f := nameFault(tok, text); f != nil {
		return f
	}
	return valueSideFault(tok, text)
}

// nameFault is the half of lineFault judged before the element cap: the path
// and the name. A line with no colon that is one name or path, `404`
// included, is the missing colon (E015), so the name rule asks only of a line
// that has one. A blank in a bare name with no colon could be a name and a
// value, so that line is not guessed at (spec.md, Error handling philosophy).
// A selector in brackets comes first, since it is what most often makes the
// rest look wrong. Its line is kept, and holds its level open as the path it
// would read as in parens, when that reads.
func nameFault(tok *Tokens, text string) *fault {
	if tok.BracketSelector >= 0 {
		f := newFault("E029", "selector in brackets; write it in parens as name(value), since brackets are only for arrays", pathFault(tok, text) == nil)
		f.at = tok.BracketSelector
		return f
	}
	if f := pathFault(tok, text); f != nil {
		return f
	}
	if tok.Misspelled < 0 {
		return wildcardFault(tok, text)
	}
	if tok.Sep >= 0 {
		return newFault("E014", "field name needs quotes; a bare name is a letter, then letters, digits, '-', and '_'", true)
	}
	blank := -1
	for i := range tok.Segments {
		seg := &tok.Segments[i]
		if seg.Name.Quote != QuoteNone {
			continue
		}
		for k := seg.Name.Start; k < seg.Name.End; k++ {
			if isWspByte(text[k]) {
				blank = k
				break
			}
		}
		if blank >= 0 {
			break
		}
	}
	if blank < 0 {
		return wildcardFault(tok, text)
	}
	f := newFault("E014", "malformed line skipped: unexpected character after the path", true)
	for k := blank; k < len(text); k++ {
		if !isWspByte(text[k]) {
			f.at = k
			break
		}
	}
	return f
}

// wildcardFault is a wildcard selector on a line that would bind (E004).
// Wrong wherever the line sits, so it is kept and re-diagnoses the same on a
// reload.
func wildcardFault(tok *Tokens, text string) *fault {
	for i := range tok.Segments {
		if sel := tok.Segments[i].Selector; sel != nil && selectorOf(sel, text).kind == selWildcard {
			return newFault("E004", "wildcard selector is query-only", false)
		}
	}
	return nil
}

// valueSideFault is the half of lineFault judged after the element cap: the
// value. A line past the cap is refused for that whatever its value (E021).
func valueSideFault(tok *Tokens, text string) *fault {
	if f := arrayFault(tok); f != nil {
		return f
	}
	if _, _, _, fenced := lineFence(tok, text); fenced {
		return nil
	}
	return valueFault(tok, text)
}

// opensAsWritten reports a path segment a lazy level can open: no index or
// wildcard selector, which could fail to place it.
func opensAsWritten(seg *segment) bool {
	return seg.sel == nil || seg.sel.kind == selByValue
}

// opensLater reports a kept line whose level a reload holds open (lazy): a
// field line refused for its value alone, an array kept for the lines under
// it, or a bare name that still reads, with a path that opens.
func opensLater(text string) bool {
	if !isFieldText(text) {
		return false
	}
	var tok Tokens
	Tokenize(text, ':', false, RulesCurrent, &tok)
	scan, err := pathOf(&tok, text)
	if err != nil {
		return false
	}
	for i := range scan.segments {
		if !opensAsWritten(&scan.segments[i]) {
			return false
		}
	}
	if f := lineFault(&tok, text); f != nil {
		return f.opens
	}
	return tok.Array >= 0
}

// What only where a kept line sat refused it for.
const (
	placeNone = iota
	placeField
	placeItem
)

// keptForPlace: a kept line that reads clean, so only where it sat refused
// it, a field line (E001) or a `- ` item (E008).
func keptForPlace(text string) int {
	var tok Tokens
	if isItem(text) {
		TokenizeValue(text, 1, RulesCurrent, &tok)
		if itemFault(&tok, text) == nil {
			return placeItem
		}
		return placeNone
	}
	if !isFieldText(text) {
		return placeNone
	}
	Tokenize(text, ':', false, RulesCurrent, &tok)
	// An array line is settleArrays()'s.
	if _, err := pathOf(&tok, text); tok.Array < 0 && err == nil && lineFault(&tok, text) == nil {
		return placeField
	}
	return placeNone
}

// indexedPath is the path of a kept field line that reads clean and has an
// index in it, array or not. A reload walks it over the instances written
// before it.
func indexedPath(text string) ([]segment, bool) {
	if !isFieldText(text) {
		return nil, false
	}
	var tok Tokens
	Tokenize(text, ':', false, RulesCurrent, &tok)
	if lineFault(&tok, text) != nil {
		return nil, false
	}
	scan, err := pathOf(&tok, text)
	if err != nil {
		return nil, false
	}
	for _, seg := range scan.segments {
		if byIndex(seg) {
			return scan.segments, true
		}
	}
	return nil, false
}

// isItem reports a stacked list item's line: `-` then a blank. The blank is
// what keeps `-x: y` a field line (E014) and `- -5` the item `-5`.
func isItem(text string) bool {
	return text != "" && text[0] == '-' && (len(text) == 1 || isWspByte(text[1]))
}

// isFieldText reports a line's text after its indent that is read as a field
// line: not a comment, a list item, or an old `*` item (E013).
func isFieldText(text string) bool {
	return !strings.HasPrefix(text, "#") && !strings.HasPrefix(text, "*") && !isItem(text)
}

// pathOf is the path the tokens give. An error is the tokenizer's fault:
// input that is not a path at all, which the caller skips with a diagnostic.
func pathOf(tok *Tokens, text string) (pathScan, error) {
	if tok.Fault >= 0 {
		return pathScan{}, errors.New(tok.FaultReason)
	}
	segments := make([]segment, 0, len(tok.Segments))
	for i := range tok.Segments {
		seg := &tok.Segments[i]
		raw := text[seg.Name.Start:seg.Name.End]
		// Names resolve escapes, the same rule values follow when they are
		// compared: two spellings of one name are one name. nameSrc keeps
		// the source spelling, which is what AuthoredName hands back - empty
		// when it matches, the same sentinel nodeData uses.
		//
		// A name with nothing to resolve and no upper case is already its
		// own resolved, folded spelling, so the source text becomes the name
		// and nothing else is allocated. That is nearly every name in a
		// document, and this runs once per segment per line.
		upper := false
		for k := 0; k < len(raw); k++ {
			if raw[k] >= 'A' && raw[k] <= 'Z' {
				upper = true
				break
			}
		}
		// A bare name takes no escapes, so only a quoted one resolves them.
		quoted := seg.Name.Quote == QuoteSingle || seg.Name.Quote == QuoteDouble
		plain := (!quoted || !strings.ContainsRune(raw, escapeMark)) && !upper
		name, nameSrc := raw, ""
		if !plain && quoted {
			name, nameSrc = asciiLower(pieceText(&seg.Name, text)), raw
		} else if !plain {
			name, nameSrc = asciiLower(raw), raw
		}
		var sel *selector
		if seg.Selector != nil {
			s := selectorOf(seg.Selector, text)
			sel = &s
		}
		segments = append(segments, segment{name: name, nameSrc: nameSrc, sel: sel, star: seg.Star})
	}
	scan := pathScan{segments: segments}
	if tok.Sep >= 0 {
		scan.valueText, scan.hasValue = text[tok.Value[0]:tok.Value[1]], true
	}
	return scan, nil
}

// bracketLookup is why a lookup path with a selector in brackets is refused.
const bracketLookup = "selector in brackets; write it in parens as name(value)"

// commentLookup is why a lookup path with a `#` outside quotes and selectors
// is refused.
const commentLookup = "a '#' opens a comment; quote a name that contains one"

// scanLookup scans a lookup path `a . b (sel) . c`: the document-line
// spelling plus the bare `*` segment (the name wildcard - any child name),
// which document lines never take; only lookups (reads, the writer probe,
// schema paths) do. Whitespace around dots, colons and parens is
// insignificant. A path a file line could not hold is refused the same: a
// selector in brackets (E029), a bad escape, or a bare selector body with
// whitespace, a quote, a colon, a comma, a bracket, a paren or a leading `#`
// in it (E025). A `#` anywhere else opens a comment, as it does on a file
// line, where `a#b: 1` binds nothing; a path cut there would name the field
// above.
func scanLookup(input string) (pathScan, error) {
	var tok Tokens
	Tokenize(input, ':', true, RulesCurrent, &tok)
	if tok.BracketSelector >= 0 {
		return pathScan{}, errors.New(bracketLookup)
	}
	if tok.Sep < 0 && tok.Comment >= 0 {
		return pathScan{}, errors.New(commentLookup)
	}
	if f := pathFault(&tok, input); f != nil {
		return pathScan{}, errors.New(f.msg)
	}
	return pathOf(&tok, input)
}

// indexShape is the spelling of an index selector - an optional `+`, then
// digits - whatever its size. The grammar says 1*DIGIT, with no upper bound.
func indexShape(body string) bool {
	b := strings.TrimPrefix(body, "+")
	return b != "" && allDigits(b)
}

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------

type stackEnt struct {
	indent string
	node   int
}

// kin is a child's place in its parent's list, kept once a fold has taken a child out of one. Finding the child there, and moving the rest down over it, each took a walk of the list per fold (2026122210391128).
type kin struct {
	prev, next int
	// Rises along every list, since a child only ever goes at the end of one. -1 once a fold took the child.
	seq int
	// How many of its own children were taken and are still in its list.
	holes int
	// A fold has its new children still to do.
	open bool
}

// arrayLine is the last array line a node's level was opened by, and what the
// node had before it: its leading line count, and the blank above the line,
// which a re-mention owes the line after it.
type arrayLine struct {
	line  int
	leads int
	// -1 when the node had no trailing comment before it, so the line's own is that one. Else where the line's own comment is among the leading lines, if it has one.
	note  int
	blank bool
	// How many leading lines the node had when a stacked list of the same value joined it, which then gives it its value too. -1 with none.
	upto int
	// Where the line's own record is in folded, -1 for a line that made its node. Looking for it took a walk per array line (2026122215024774).
	rec int
}

// beside is true when another line gave nd this line's value too, so a field under this one opens beside it.
func (m *arrayLine) beside(nd *nodeData) bool {
	return m.line != nd.line || m.upto >= 0
}

type parser struct {
	arena []nodeData
	diags []Diagnostic
	// (indent, node) for each open level; [0] is the virtual root.
	stack []stackEnt
	// Per-node hash-of-(name, value-key) -> matching children, parallel to
	// arena and nil until a parent's first insert, so leaves never allocate
	// one. Pure lookup accelerator for selectOrCreate; children keeps the
	// order. No key strings are stored - a hit is verified against the arena
	// with mergeEq.
	childMap []map[uint64]slot
	// Per-node hash-of-(name, display) -> first matching child: the `(value)`
	// selector accelerator (its predicate is display(), a different and
	// non-injective key from childMap's). Same first-wins discipline, same
	// mutation sites; ownership is by hash, and a query verifies its hit.
	dispMap []map[uint64]int
	// Whole-line comments waiting for the next line that binds a node. The
	// source indent is kept only to decide after-attachment (a comment deeper
	// than the next binding hangs on the block it sits in).
	pending []pend
	// Lengths rise along the stack, so a hang check pops the marks above its
	// own indent and walks only what they covered. Without it a run of
	// retained bad lines is rewalked per line and a plain text file parses in
	// quadratic time.
	pendMarks []pendMark
	sawBlank  bool // a blank line waits to become the next bound node's blankBefore
	// An open stacked list, with its key and display hashes from before its first item. closeList() rekeys it once no more items can join, since the key of a list half read could match another's.
	starOpen bool
	starNode int
	starKey  uint64
	starDisp uint64
	// Each fold or re-mention, for adoptFolded(): the node a later line
	// joined, that line, and the blank above it.
	folded []foldRec
	// The node the last field, item or fence line bound, which the comments after it were read under.
	lastBound int
	// Nodes whose own lines need a blank under them once another field follows, for setOffTails().
	tails map[int]bool
	// Node -> line of the re-open that H002-hinted it. A merge under a hinted
	// container combines the same two textual regions, so it hints too even
	// when it ends up on the newest child at its own scope - that is how every
	// merged level reports, not just the outermost. The stored line splits old
	// children (hint) from ones the re-opened region itself created (silent).
	reentered map[int]int
	lost      int // dropped lines/values canonical output cannot re-emit
	keptOwed  int // lines kept as written, one per Retained outcome
	// Indent of the last E012 line kept as written, while the lines after it
	// sit under it; those are E018 and are kept as written too.
	keptHold   string
	keptHeld   bool
	keptAny    bool
	keptArrays bool
	// The text's lines, and the last array line each node's level was opened
	// by, for one found to have a field under it after it bound (E028).
	src        []string
	arrayLines map[int]arrayLine
	// Nodes a bracket line made that a stacked list joined. The list still gives them their value once an E028 took the bracket line.
	listed map[int]bool
	// Empty until the first fold, then one per node.
	kin    []kin
	kinSeq int
	// late joins equal blocks and lists at the end, as 1.1 to beta1 did, for foldsApart. lateTwins has the ones left to join.
	late      bool
	lateTwins []int
	// Set for v2FoldScalars, to read a scalar beside a list of it as that list.
	pairs *pairs
	// ParseLimited's caps, 0 = uncapped: nodes counted against the arena
	// (root excluded) plus held, elements against a single value's cell,
	// diagnostics against the list. Past the diagnostic cap nothing is
	// listed, only counted (errors, hints), for the one tail entry the parse
	// ends with.
	maxNodes int
	// Comment lines and kept lines taken so far. They cost about what a node
	// does and build none, so a file of nothing else would pass the node cap
	// untouched.
	held           int
	maxElements    int
	maxDiags       int
	unlistedErrors int
	unlistedHints  int
	// A raw block's or a stacked list's binding line and the last line it
	// took, for the save that keeps lines.
	ends [][2]int
	// Each line counted in lost, kept only for the save that keeps lines,
	// since a capped parse of a huge bad file would hold one per line.
	trackDropped bool
	dropped      []int
	lazies       []lazyLevel
}

func newParser() *parser {
	return &parser{
		arena:      []nodeData{{}},
		stack:      []stackEnt{{}},
		childMap:   []map[uint64]slot{nil},
		dispMap:    []map[uint64]int{nil},
		reentered:  map[int]int{},
		arrayLines: map[int]arrayLine{},
		listed:     map[int]bool{},
		tails:      map[int]bool{},
	}
}

// hintGlued: H008, from the scan that found the comment. It changes nothing
// the load reads, so it comes first among its line's diagnostics.
func (p *parser) hintGlued(line int, tok *Tokens) {
	if tok.Glued >= 0 {
		p.diag(Diagnostic{Line: line, Severity: SeverityHint, Message: gluedHint, Code: "H008"})
	}
}

func (p *parser) err(line int, code, msg string) {
	p.diag(Diagnostic{Line: line, Severity: SeverityError, Message: msg, Code: code})
}

// diag: every parse diagnostic goes through here, so the cap sees them all.
func (p *parser) diag(d Diagnostic) {
	if p.maxDiags != 0 && len(p.diags) >= p.maxDiags {
		if d.Severity == SeverityError {
			p.unlistedErrors++
		} else {
			p.unlistedHints++
		}
		return
	}
	p.diags = append(p.diags, d)
}

// arrayUnder: a field binds under an array line, which a field with lines
// under it cannot take (E028). The line is kept as written, written in place
// of the field's own, and the field is open with no value, as a line refused
// for its value alone opens it. When the line joined an earlier binding of
// the same value, that one keeps its value and the field opens on its own.
// Returns the field, which takes the level.
func (p *parser) arrayUnder(node int) int {
	mark, marked := p.arrayLines[node]
	delete(p.arrayLines, node)
	if p.pairs != nil && marked && p.pairs.lists[node] > 0 && !p.pairs.has(mark.line) {
		p.pairs.lists[node]--
	}
	line := p.arena[node].line
	if !marked && p.listed[node] {
		// An earlier line under it took the bracket line, and what is left is the list's (2026122209534733).
		return p.openBeside(node, line)
	}
	if marked {
		line = mark.line
	}
	if line < 1 || line > len(p.src) {
		return node
	}
	text := strings.TrimLeftFunc(trimEndWS(p.src[line-1]), isWsp)
	p.err(line, "E028", "an array on a field with lines under it; the field takes one plain value or none")
	p.keptOwed++
	p.keptArrays = true
	var tok Tokens
	Tokenize(text, ':', false, RulesCurrent, &tok)
	noted := tok.Comment >= 0
	if marked && mark.beside(&p.arena[node]) {
		// The lines this one brought to the binding it joined go with it, and
		// so do its blank and its comment, which its kept text has.
		blankBefore := mark.blank && mark.line != p.arena[node].line
		if mark.rec >= 0 {
			p.folded[mark.rec].blank = false
		}
		t := p.arena[node].trivMut()
		end := len(t.leading)
		if mark.upto >= 0 && mark.upto < end {
			end = mark.upto
		}
		at := mark.leads
		if at > end {
			at = end
		}
		moved := append([]lead(nil), t.leading[at:end]...)
		t.leading = append(t.leading[:at:at], t.leading[end:]...)
		switch {
		case noted && mark.note < 0:
			t.trailing = ""
		case noted && mark.note >= at && mark.note < end:
			moved = append(moved[:mark.note-at], moved[mark.note-at+1:]...)
		case !noted && mark.note < 0 && mark.upto < 0 && t.trailing != "":
			// A later line's, and that line opened this field.
			moved = append(moved, plainLead(t.trailing))
			t.trailing = ""
		}
		open := p.openBeside(node, line)
		moved = append(moved, lead{text: text, blankBefore: blankBefore, line: line})
		ot := p.arena[open].trivMut()
		ot.leading = append(ot.leading, moved...)
		return open
	}
	oldKey := mergeHash(p.arena[node].name, &p.arena[node].value)
	oldDisp := dispHash(p.arena[node].name, &p.arena[node].value)
	nd := &p.arena[node]
	nd.value = value{}
	nd.src = nil
	nd.srcSet = false
	blankBefore := nd.blankBefore
	nd.blankBefore = false
	t := nd.trivMut()
	// The first line's own comment is always the trailing one. With none of its own, that's a later line's (2026122209534589).
	if t.trailing != "" && !noted {
		t.leading = append(t.leading, plainLead(t.trailing))
	}
	t.trailing = ""
	t.leading = append(t.leading, lead{text: text, blankBefore: blankBefore, line: line})
	return p.remapChild(node, oldKey, oldDisp)
}

// openBeside opens the field beside an array that keeps its value, and gives it the array's level.
func (p *parser) openBeside(node, line int) int {
	nd := &p.arena[node]
	open := p.selectOrCreate(nd.parent, nd.name, nd.authored(), value{}, line)
	for k := len(p.stack) - 1; k >= 0; k-- {
		if p.stack[k].node == node {
			p.stack[k].node = open
			break
		}
	}
	return open
}

// selectOrCreate finds (or creates by merge rule) the child of parent with
// this (name, value).
func (p *parser) selectOrCreate(parent int, name, nameSrc string, v value, line int) int {
	p.closeList()
	h := mergeHash(name, &v)
	if c, ok := slotFirstMatch(p.childMap[parent], h, func(c int) bool {
		return mergeEq(p.arena[c].name, &p.arena[c].value, name, &v)
	}); ok {
		return c
	}
	idx := len(p.arena)
	hd := dispHash(name, &v)
	p.arena = append(p.arena, nodeData{name: name, nameSrc: spelled(name, nameSrc), value: v, parent: parent, line: line})
	p.linkKid(parent, idx)
	p.arena[parent].children = append(p.arena[parent].children, idx)
	p.childMap = append(p.childMap, nil)
	p.dispMap = append(p.dispMap, nil)
	if p.childMap[parent] == nil {
		p.childMap[parent] = map[uint64]slot{}
	}
	slotInsert(p.childMap[parent], h, idx)
	if p.dispMap[parent] == nil {
		p.dispMap[parent] = map[uint64]int{}
	}
	if _, ok := p.dispMap[parent][hd]; !ok {
		p.dispMap[parent][hd] = idx
	}
	return idx
}

// closeList rekeys the open stacked list once its level is closed, so no more items can join it. Runs before anything looks a sibling up, and at the end of the parse. A list whose level is still open keeps its old key: only a fence under it looks anything up then, for a raw value.
func (p *parser) closeList() {
	if !p.starOpen {
		return
	}
	for i := range p.stack {
		if p.stack[i].node == p.starNode {
			return
		}
	}
	p.starOpen = false
	p.remapChild(p.starNode, p.starKey, p.starDisp)
}

// twinOf is the child of parent with the same name and value as node, itself included.
func (p *parser) twinOf(parent int, key uint64, node int) (int, bool) {
	nd := &p.arena[node]
	return slotFirstMatch(p.childMap[parent], key, func(c int) bool {
		return mergeEq(p.arena[c].name, &p.arena[c].value, nd.name, &nd.value)
	})
}

// keyChild enters a child in its parent's maps. First-wins, so lookups keep
// matching the earliest sibling, like the scan did.
func (p *parser) keyChild(parent int, key uint64, node int) {
	if p.childMap[parent] == nil {
		p.childMap[parent] = map[uint64]slot{}
	}
	slotInsert(p.childMap[parent], key, node)
	disp := dispHash(p.arena[node].name, &p.arena[node].value)
	if p.dispMap[parent] == nil {
		p.dispMap[parent] = map[uint64]int{}
	}
	if _, ok := p.dispMap[parent][disp]; !ok {
		p.dispMap[parent][disp] = node
	}
}

// unkeyChild takes a child out of its parent's maps, under the keys it has
// there.
func (p *parser) unkeyChild(parent int, key, disp uint64, node int) {
	if p.childMap[parent] != nil {
		slotRemove(p.childMap[parent], key, node)
	}
	if m := p.dispMap[parent]; m != nil {
		if c, ok := m[disp]; ok && c == node {
			delete(m, disp)
		}
	}
}

// remapChild: a node's value changed in place (an empty field filled by a
// fence, a stacked list closed, an array line emptied): move its map entries
// from the old key to the new one. A sibling that holds the new one already is
// the same instance from here on, so the 2 fold now and not at the end of the
// parse, or a later index would count both (2026122123101355). Returns the
// node that stays.
func (p *parser) remapChild(node int, oldKey, oldDisp uint64) int {
	parent := p.arena[node].parent
	if p.pairs != nil {
		delete(p.pairs.at, node)
	}
	p.unkeyChild(parent, oldKey, oldDisp, node)
	key := mergeHash(p.arena[node].name, &p.arena[node].value)
	twin, ok := p.twinOf(parent, key, node)
	if !ok {
		p.keyChild(parent, key, node)
		return node
	}
	if p.late {
		p.lateTwins = append(p.lateTwins, node)
		return node
	}
	// The later of the 2 goes.
	p.trackKin()
	kept, gone := twin, node
	if p.kin[node].seq < p.kin[twin].seq {
		kept, gone = node, twin
	}
	apart := p.kin[gone].prev != kept
	p.takeKid(parent, gone)
	if kept == node {
		p.unkeyChild(parent, key, dispHash(p.arena[twin].name, &p.arena[twin].value), twin)
		p.keyChild(parent, key, node)
	}
	for i := range p.stack {
		if p.stack[i].node == gone {
			p.stack[i].node = kept
		}
	}
	// Only into nodes that stay: a fold moves the loser's children up to join the survivor's, where they can pair.
	type grown struct{ node, first int }
	open := []grown{{kept, p.foldPair(parent, kept, gone, apart)}}
	for len(open) > 0 {
		g := open[len(open)-1]
		open = open[:len(open)-1]
		p.kin[g.node].open = false
		all := p.arena[g.node].children
		p.arena[g.node].children = all[:g.first]
		for _, c := range all[g.first:] {
			key := mergeHash(p.arena[c].name, &p.arena[c].value)
			keep := p.arena[g.node].children
			if t, ok := p.twinOf(g.node, key, c); ok {
				first := p.foldPair(g.node, t, c, len(keep) == 0 || keep[len(keep)-1] != t)
				// Two late twins can go into one node, whose first turn takes both's children (2026122213403175).
				if !p.kin[t].open {
					p.kin[t].open = true
					open = append(open, grown{t, first})
				}
			} else {
				p.linkKid(g.node, c)
				p.arena[g.node].children = append(keep, c)
				p.keyChild(g.node, key, c)
			}
		}
	}
	return kept
}

// trackKin fills kin for the tree so far, at the first fold. Most files have none, and pay nothing for it.
func (p *parser) trackKin() {
	if len(p.kin) != 0 {
		return
	}
	p.kin = make([]kin, len(p.arena))
	for n := range p.kin {
		p.kin[n] = kin{prev: nilNode, next: nilNode, seq: -1}
	}
	for n := range p.arena {
		prev := nilNode
		for _, c := range p.arena[n].children {
			p.kin[c].prev, p.kin[c].seq = prev, p.kinSeq
			p.kinSeq++
			if prev != nilNode {
				p.kin[prev].next = c
			}
			prev = c
		}
	}
}

// linkKid is for a child about to go at the end of its parent's list. The last one there is never a hole.
func (p *parser) linkKid(parent, node int) {
	if len(p.kin) == 0 {
		return
	}
	for len(p.kin) <= node {
		p.kin = append(p.kin, kin{prev: nilNode, next: nilNode, seq: -1})
	}
	prev := nilNode
	if kids := p.arena[parent].children; len(kids) > 0 {
		prev = kids[len(kids)-1]
		p.kin[prev].next = node
	}
	k := &p.kin[node]
	k.prev, k.next, k.seq = prev, nilNode, p.kinSeq
	p.kinSeq++
}

// takeKid takes a child out of its parent's list. It stays there as a hole until the holes are half the list, so a fold doesn't move the rest each time.
func (p *parser) takeKid(parent, node int) {
	prev, next := p.kin[node].prev, p.kin[node].next
	if prev != nilNode {
		p.kin[prev].next = next
	}
	if next != nilNode {
		p.kin[next].prev = prev
	}
	p.kin[node].seq = -1
	kids := p.arena[parent].children
	holes := p.kin[parent].holes + 1
	for len(kids) > 0 && p.kin[kids[len(kids)-1]].seq < 0 {
		kids = kids[:len(kids)-1]
		holes--
	}
	p.arena[parent].children = kids
	p.kin[parent].holes = holes
	if holes > len(kids)/2 {
		p.closeHoles(parent)
	}
}

func (p *parser) closeHoles(parent int) {
	if parent < len(p.kin) && p.kin[parent].holes > 0 {
		p.kin[parent].holes = 0
		all := p.arena[parent].children
		live := all[:0]
		for _, c := range all {
			if p.kin[c].seq >= 0 {
				live = append(live, c)
			}
		}
		p.arena[parent].children = live
	}
}

// kids is a node's children but for the holes.
func (p *parser) kids(parent int) []int {
	all := p.arena[parent].children
	if parent >= len(p.kin) || p.kin[parent].holes == 0 {
		return all
	}
	live := make([]int, 0, len(all))
	for _, c := range all {
		if p.kin[c].seq >= 0 {
			live = append(live, c)
		}
	}
	return live
}

// foldPair folds one pair, hinting the way a merge at parse time does
// (selectOrCreate): when the 2 were not next to each other, or sit under a
// hinted re-open (20260923 item 11). Returns where the loser's children start
// among the survivor's, not keyed there yet.
func (p *parser) foldPair(parent, kept, gone int, apart bool) int {
	p.hintFold(parent, kept, gone, apart)
	if q := p.pairs; q != nil {
		q.into[gone] = kept
		q.lists[kept] += q.lists[gone]
		delete(q.lists, gone)
	}
	if line, ok := p.reentered[gone]; ok {
		delete(p.reentered, gone)
		if _, had := p.reentered[kept]; !had {
			p.reentered[kept] = line
		}
	}
	p.folded = append(p.folded, foldRec{kept, p.arena[gone].line, p.arena[gone].blankBefore})
	leads := len(p.arena[kept].leading())
	if m, ok := p.arrayLines[gone]; ok {
		delete(p.arrayLines, gone)
		m.leads += leads
		m.rec = -1
		if m.line == p.arena[gone].line {
			m.rec = len(p.folded) - 1
		}
		if m.upto >= 0 {
			m.upto += leads
		}
		if m.note >= 0 {
			m.note += leads
		} else if p.arena[kept].trailing() != "" {
			// The fold puts it after the later one's leading lines.
			m.note = leads + len(p.arena[gone].leading())
		}
		p.arrayLines[kept] = m
	} else if m, ok := p.arrayLines[kept]; ok && m.upto < 0 {
		m.upto = leads
		p.arrayLines[kept] = m
	}
	if (p.arena[gone].starList || p.listed[gone]) && !p.arena[kept].starList {
		p.listed[kept] = true
	}
	if p.lastBound == gone {
		p.lastBound = kept
	}
	if ownTail(&p.arena[gone]) {
		p.tails[kept] = true
	}
	p.childMap[gone] = nil
	p.dispMap[gone] = nil
	p.kin[gone].seq = -1
	p.closeHoles(gone)
	first := len(p.arena[kept].children)
	foldNodeInto(p.arena, kept, gone)
	return first
}

func (p *parser) hintFold(parent, kept, gone int, apart bool) {
	at, line := p.arena[kept].line, p.arena[gone].line
	rl, ok := p.reentered[parent]
	crossRegion := ok && at < rl
	if at != line && (apart || crossRegion) {
		p.diag(Diagnostic{
			Line:     line,
			Severity: SeverityHint,
			Message:  fmt.Sprintf("%sline %d, since lines with the same name and value combine", h002Head(p.arena[kept].name), at),
			Code:     "H002",
		})
		p.reentered[kept] = line
	}
}

// attachTrivia hands pending leading comments (and this line's trailing one)
// to a node. First trailing wins; a later one demotes to leading so nothing
// is lost.
func (p *parser) attachTrivia(node int, indent, trailing string) {
	p.lastBound = node
	if len(p.pending) > 0 {
		t := p.arena[node].trivMut()
		var chain, held []depthEnt
		for _, pn := range p.pending {
			t.leading = append(t.leading, lead{text: pn.text, blankBefore: pn.blankBefore, depth: commentDepth(&chain, &held, indent, pn.text, pn.indent), line: pn.line})
		}
		p.pending = p.pending[:0]
		p.pendMarks = p.pendMarks[:0]
	}
	if trailing != "" {
		t := p.arena[node].trivMut()
		if t.trailing == "" {
			t.trailing = trailing
		} else {
			t.leading = append(t.leading, plainLead(trailing))
		}
	}
}

// hangDeeperPending: comments written deeper than the incoming line belong to
// the block they sit in, not to the next binding: hang each on the deepest node
// whose bound indent prefixes the comment's, among the levels the incoming
// line is closing. Written at that node's own level the comment trails it
// (after); written deeper it sits inside the node's block (inside) - so a
// header whose children are all commented still owns them at their depth. Runs
// before the incoming line resolves (and at end of parse with the empty
// indent, so tail comments keep their block).
func (p *parser) hangDeeperPending(newIndent string, blank bool) {
	if len(p.pending) == 0 {
		return
	}
	newLen := len(newIndent)
	// Only entries above the last mark at or under this indent can hang.
	for len(p.pendMarks) > 0 && p.pendMarks[len(p.pendMarks)-1].indentLen > newLen {
		p.pendMarks = p.pendMarks[:len(p.pendMarks)-1]
	}
	start := 0
	if len(p.pendMarks) > 0 {
		start = p.pendMarks[len(p.pendMarks)-1].end
	}
	// Filtered in place: a kept entry is written back at or below the one
	// being read, so nothing unread is overwritten.
	taken := p.pending[start:]
	w := start
	// A comment never goes ahead of the one written before it. Once one stays
	// for the incoming line every later one stays too, and one whose block
	// would be written out before the last one's goes there with it instead.
	// What sits before start stays, so no comment after it can hang. A kept
	// field line is the exception below.
	kept := start > 0
	fields := false
	for _, pn := range taken {
		fields = fields || isField(pn.text)
	}
	// Where the last comment went: stack index, node, at its own level.
	lastSi, lastNode, lastOwn := -1, -1, false
	lastFieldSi, lastFieldOwn := -1, false
	var chain, held []depthEnt
	again := !fields && p.openedAgain()
	for r, pn := range taken {
		// A kept field line goes to the block it sits in whatever stays
		// before it, since that block is its parent on a reload. Comments
		// give way to it.
		field := isField(pn.text)
		if (!kept || field) && pn.ceiling > newLen {
			// A level shallower than the incoming line stays open and may
			// still gain children, so a comment must not hang there - it
			// would emit below the child; keep it pending instead.
			si, target := -1, -1
			atOwnLevel := false
			for j := len(p.stack) - 1; j >= 0; j-- {
				ent := p.stack[j]
				if ent.node != root && ent.node != dead && ent.node != unopened && ent.node != lazy && len(ent.indent) >= len(newIndent) &&
					strings.HasPrefix(pn.indent, ent.indent) {
					si, target = j, ent.node
					// A list element's column is an entry with the list's
					// node on the list's own entry. It is inside the list,
					// not its level.
					column := j > 0 && p.stack[j-1].node == ent.node
					atOwnLevel = len(ent.indent) == len(pn.indent) && !column
					break
				}
			}
			// A root node's trailing comment emits at column zero, which is
			// exactly how the document's own trailing comment is written, so
			// keeping the two apart here made a merge depend on whether the
			// layer had been formatted first. Let it orphan, the way a reload
			// of this document's own output reads it. A comment deeper than the
			// node keeps an indent of its own and comes back where it was, so
			// it still hangs.
			if target >= 0 && (!atOwnLevel || p.arena[target].parent != root) {
				// A deeper block is written out first, and a block's inside
				// comments before its after ones.
				if lastSi >= 0 && !field && (si > lastSi || (si == lastSi && !atOwnLevel && lastOwn)) {
					si, target, atOwnLevel = lastSi, lastNode, lastOwn
				}
				if si != lastSi || atOwnLevel != lastOwn {
					chain = chain[:0]
				}
				lastSi, lastNode, lastOwn = si, target, atOwnLevel
				// A kept line's parent goes to the same block it does,
				// whatever block the comments between them went to.
				if field && (si != lastFieldSi || atOwnLevel != lastFieldOwn) {
					held = held[:0]
					lastFieldSi, lastFieldOwn = si, atOwnLevel
				}
				base := p.stack[si].indent
				var leads []lead
				// The comments that stayed right above it go along, so the two
				// keep their order and a save can keep both lines.
				if field {
					from := w
					for from > start && strings.HasPrefix(p.pending[from-1].text, "#") {
						from--
					}
					for _, c := range p.pending[from:w] {
						leads = append(leads, lead{text: c.text, blankBefore: c.blankBefore, depth: commentDepth(&chain, &held, base, c.text, c.indent), line: c.line})
					}
					w = from
					kept = w > 0
				}
				leads = append(leads, lead{text: pn.text, blankBefore: pn.blankBefore, depth: commentDepth(&chain, &held, base, pn.text, pn.indent), line: pn.line})
				// Under a field but a level up, they're that field's all the same. Not in a run with a kept line, or 2 of those could change places.
				under := root
				if atOwnLevel {
					under = target
				} else if !fields {
					under = p.readUnder(target)
				}
				if under != root {
					t := p.arena[under].trivMut()
					t.after = append(t.after, leads...)
					off := blank
					if r+1 < len(taken) {
						off = taken[r+1].blankBefore
					}
					// The last one in the list is never a hole.
					kids := p.arena[p.arena[under].parent].children
					if pn.blankBefore || off || kids[len(kids)-1] != under {
						p.tails[under] = true
					}
				} else {
					if again && target == p.lastBound {
						openAgain(leads)
						again = false
					}
					t := p.arena[target].trivMut()
					t.inside = append(t.inside, leads...)
				}
				continue
			}
		}
		kept = true
		if pn.ceiling > newLen {
			pn.ceiling = newLen
		}
		p.pending[w] = pn
		w++
	}
	p.pending = p.pending[:w]
	if n := len(p.pendMarks); n > 0 && p.pendMarks[n-1].indentLen == newLen {
		p.pendMarks[n-1].end = len(p.pending)
	} else {
		p.pendMarks = append(p.pendMarks, pendMark{end: len(p.pending), indentLen: newLen})
	}
}

// resolveParent resolves which open level this indent belongs to, walking
// down from the top. Equal to a level is its sibling. Deeper than a level is
// its child, unless a level opened under that one is still open, in which case
// the line falls between the two. Anything else is a recoverable error. found
// is locate() on the same indent, which the line loop has already asked.
func (p *parser) resolveParent(indent string, found located) (int, bool) {
	c := found.cut
	if c.push {
		if c.hold >= 0 {
			p.stack = p.stack[:c.hold]
		}
		p.stack = append(p.stack, stackEnt{indent: indent, node: unopened})
	} else {
		p.stack = p.stack[:c.to]
	}
	return found.parent, found.ok
}

// locate is resolveParent() without moving anything.
func (p *parser) locate(indent string) located {
	return locateIn(p.stack, indent)
}

// located is what resolveParent() hands back for an indent, and how it cuts
// the stack to get there.
type located struct {
	parent int
	ok     bool
	cut    cut
}

// cut is how resolveParent() cuts the stack: back to a length, or past a
// skipped line's column (hold, -1 for none) to push this one's.
type cut struct {
	to   int
	push bool
	hold int
}

// locateIn is resolveParent() on a level stack, without moving anything. The
// emitter runs it on its model of the stack a reload will have.
func locateIn(stack []stackEnt, indent string) located {
	hold := -1
	for i := len(stack) - 1; i >= 0; i-- {
		ent := stack[i]
		if ent.indent == indent {
			if ent.node == unopened {
				// Back at a skipped line's column: refused the same way.
				return located{cut: cut{to: i + 1}}
			}
			// Sibling of stack[i]: its parent is the entry below it. Keep the
			// sentinel; a top-level line resolves to root.
			parent := root
			if i > 0 {
				parent = stack[i-1].node
			}
			keep := i
			if keep < 1 {
				keep = 1
			}
			if parent == unopened {
				parent = dead
			}
			return located{parent: parent, ok: true, cut: cut{to: keep}}
		}
		if len(indent) > len(ent.indent) && strings.HasPrefix(indent, ent.indent) {
			// A skipped line's unopened level sits on top without opening
			// anything, so it does not count as a level in between.
			if i+1 < len(stack) && stack[i+1].node != unopened {
				break
			}
			node := ent.node
			if node == unopened {
				node = dead
			}
			return located{parent: node, ok: true, cut: cut{to: i + 1}}
		}
		if ent.node == unopened {
			hold = i
		}
	}
	// Skipped, but it holds its own column: whatever is written deeper is
	// skipped with it, and a line back at it is refused the same way instead
	// of binding one level up. It closes nothing, so a later line that matches
	// a level open before it still binds there, as in 2.0.0. The hold ends at
	// the first line neither under it nor at it, this one included, which
	// keeps one on the stack at most.
	return located{cut: cut{push: true, hold: hold}}
}

// outcome: what became of a line the parser did not bind whole. Only the
// funnel (parser.refuse) reads it; the count and the level follow from it.
type outcome struct {
	kind        int
	text        string   // retained: the line, kept verbatim
	blankBefore bool     // retained: a blank line preceded it
	rest        []string // stopped: the lines never read
}

const (
	// The line binds; a value on it has nowhere to go and is gone.
	outcomeValueDropped = iota
	// Content-malformed: kept verbatim as trivia and written back in place,
	// where it re-diagnoses identically and never reads as a binding.
	outcomeRetained
	// Read but not applicable here; re-emitted it could bind elsewhere, so
	// it is gone and counts.
	outcomeDropped
	// The parse stopped before this line; the rest was never read.
	outcomeStopped
)

var (
	outValueDropped = outcome{kind: outcomeValueDropped}
	outDropped      = outcome{kind: outcomeDropped}
)

func outRetained(text string, blankBefore bool) outcome {
	return outcome{kind: outcomeRetained, text: text, blankBefore: blankBefore}
}

func outStopped(rest []string) outcome { return outcome{kind: outcomeStopped, rest: rest} }

// refuse is the one exit for a line the parser does not bind whole. An arm
// says what became of the line and nothing else: the lost count and the
// level the line holds follow from the outcome here, so no arm can forget
// either. design.md's outcome table gives each code its row.
func (p *parser) refuse(line int, code, msg string, out outcome, indent string) {
	p.err(line, code, msg)
	holds := out.kind == outcomeRetained || out.kind == outcomeDropped
	n := 0
	switch out.kind {
	case outcomeValueDropped, outcomeDropped:
		n = 1
	case outcomeStopped:
		for _, l := range out.rest {
			if trimWsp(l) != "" {
				n++
			}
		}
	}
	p.lost += n
	// Which line that was, for the save that keeps lines. Its parse has no
	// node cap, so it never stops early.
	if p.trackDropped && (out.kind == outcomeValueDropped || out.kind == outcomeDropped) {
		p.dropped = append(p.dropped, line)
	}
	if out.kind == outcomeRetained {
		// One Retained outcome makes one pend, and each pend becomes one
		// lead, so right after a load keptLines() equals this. An arm that
		// files a retained line nowhere breaks that, and the save gate then
		// refuses even a plain fmt --write, as it should.
		p.keptOwed++
		p.held++
		// A line kept as written never hangs on a block: its indent is not
		// one the output's levels are written with, so the block it would
		// match here is not the one it matches on a reload. It waits for the
		// next binding line, as do the pending lines after it.
		ceiling := len(indent)
		if strings.HasPrefix(out.text, " ") || strings.HasPrefix(out.text, "\t") {
			ceiling = 0
		}
		p.pending = append(p.pending, pend{text: out.text, indent: indent, blankBefore: out.blankBefore, ceiling: ceiling, line: line})
	}
	// A refused line owns its indent, so what is written deeper is skipped
	// with it (E018). An indent that matched no level already holds an
	// unopened one, which refuses a sibling the same way; that one stays.
	top := len(p.stack) - 1
	if holds && !(top >= 0 && p.stack[top].indent == indent && p.stack[top].node == unopened) {
		p.stack = append(p.stack, stackEnt{indent: indent, node: dead})
	}
}

// misplaced refuses a line for where it sits rather than for what it says:
// E012, or E018 under one. Written back exactly as it was, it sits the same
// way on a reload, as long as its indent holds a space, since no level the
// emitter opens is written with one. A tab-only indent would bind there, and
// a line opening a raw block would take its body along, so those are
// dropped. An E018 line is kept only under a kept E012 one.
func (p *parser) misplaced(line int, code, indent, rest string, hadBlank, raw bool) {
	keep := false
	if !raw {
		if code == "E012" {
			keep = strings.Contains(indent, " ")
		} else {
			keep = p.keptHeld && len(indent) > len(p.keptHold) && strings.HasPrefix(indent, p.keptHold)
		}
	}
	p.keptAny = p.keptAny || keep
	msg := "parent line was skipped; line skipped"
	if code == "E012" {
		p.keptHeld, p.keptHold = keep, indent
		msg = "indentation matches no open level"
	}
	out := outDropped
	if keep {
		out = outRetained(indent+trimEndWS(rest), hadBlank)
	}
	p.refuse(line, code, msg, out, indent)
}

// skipUnderDead diagnoses a line written under a skipped line, and skips it
// too. Its own level stays dead so deeper lines go the same way.
func (p *parser) skipUnderDead(line int, indent string) {
	p.refuse(line, "E018", "parent line was skipped; line skipped", outDropped, indent)
}

// holdOpen keeps the level of a field line refused for its value alone open
// for what is written under it. Called right after the refusal pushed the
// line's level. A path that could not open, or would open past the nesting
// cap, leaves the level dead.
func (p *parser) holdOpen(parent int, segs []segment, line int, indent string) {
	at := len(p.stack) - 1
	if p.stack[at].node != dead || p.stack[at].indent != indent {
		return
	}
	for i := range segs {
		if !opensAsWritten(&segs[i]) {
			return
		}
	}
	kept := p.lazies[:0]
	for _, l := range p.lazies {
		if l.at < at {
			kept = append(kept, l)
		}
	}
	p.lazies = kept
	depth := 0
	if parent == lazy {
		if n := len(p.lazies); n > 0 {
			depth = p.lazies[n-1].depth
		}
	} else {
		for up := parent; up != root; up = p.arena[up].parent {
			depth++
		}
	}
	if depth+len(segs) > MaxDepth {
		return
	}
	p.stack[at].node = lazy
	p.lazies = append(p.lazies, lazyLevel{at: at, segs: segs, line: line, indent: indent, pend: len(p.pending), depth: depth + len(segs)})
}

// openLazy is the node a line binds under: a lazy level, and any lazy one it
// sits under, opens here as an empty field, the way its line would have bound
// with nothing after the colon. Its own line and the comments before it go
// with it.
func (p *parser) openLazy(parent int) int {
	if parent != lazy {
		return parent
	}
	top := len(p.stack) - 1
	from := top
	for from > 1 && p.stack[from-1].node == lazy {
		from--
	}
	node := p.stack[from-1].node
	for at := from; at <= top; at++ {
		k := -1
		for j := len(p.lazies) - 1; j >= 0; j-- {
			if p.lazies[j].at == at {
				k = j
				break
			}
		}
		if k < 0 {
			break
		}
		l := p.lazies[k]
		p.lazies = append(p.lazies[:k], p.lazies[k+1:]...)
		// holdOpen let through only a path that opens.
		if n, ok := p.attachPath(node, l.segs, value{kind: vEmpty}, l.line, l.indent); ok {
			node = n
		}
		p.stack[at].node = node
		count := l.pend
		if count > len(p.pending) {
			count = len(p.pending)
		}
		p.givePending(p.headOf(node, len(l.segs)), l.indent, count, siteLeading)
	}
	return node
}

// underItems is true when a line binding at parent would put a field under
// stacked items: the parent is a list, or a lazy level held open under one.
func (p *parser) underItems(parent int) bool {
	node := parent
	if parent == lazy {
		from := len(p.stack) - 1
		for from > 1 && p.stack[from-1].node == lazy {
			from--
		}
		node = p.stack[from-1].node
	}
	return node >= 0 && node < len(p.arena) && p.arena[node].starList
}

// throughItems is true when a dotted path reaches stacked items through an
// index before its last segment, as `srv(0).tls: on` does after `srv:` and
// `- a`. Its field would go under the list, as the line under `srv(0):`
// would. Only an index selects a list, and it never creates, so a step that
// finds nothing ends the walk.
func (p *parser) throughItems(parent int, segs []segment) bool {
	if len(segs) == 0 {
		return false
	}
	steps := segs[:len(segs)-1]
	indexed := false
	for _, s := range steps {
		indexed = indexed || (s.sel != nil && s.sel.kind == selByIndex)
	}
	if !indexed {
		return false
	}
	node, ok := p.heldNode(parent)
	if ok {
		node, ok = p.arrayOpens(node)
	}
	if !ok {
		return false
	}
	for _, seg := range steps {
		c, ok := p.foundStep(node, seg)
		if !ok {
			return false
		}
		if p.arena[c].starList {
			return true
		}
		if node, ok = p.arrayOpens(c); !ok {
			return false
		}
	}
	return false
}

// heldNode is the node a line binds under, found without opening it: a lazy
// level, and any lazy one it sits under, as openLazy would open them. False
// when that would create one.
func (p *parser) heldNode(parent int) (int, bool) {
	if parent != lazy {
		return parent, true
	}
	from := len(p.stack) - 1
	for from > 1 && p.stack[from-1].node == lazy {
		from--
	}
	node, ok := p.arrayOpens(p.stack[from-1].node)
	for _, l := range p.lazies {
		if l.at < from {
			continue
		}
		for _, seg := range l.segs {
			if ok {
				node, ok = p.foundStep(node, seg)
			}
			if ok {
				node, ok = p.arrayOpens(node)
			}
		}
	}
	return node, ok
}

// indexMiss is the index segment of a line's path that selects no instance
// among those bound before it (E003), walked as attachPath will walk it,
// creating nothing. A step that would create a field leaves every index
// after it nothing to select. Judged before anything opens, so a kept line
// opens none of its path's fields. The segment's position.
func (p *parser) indexMiss(parent int, segs []segment) (int, bool) {
	indexed := false
	for _, s := range segs {
		indexed = indexed || byIndex(s)
	}
	if !indexed {
		return 0, false
	}
	node, ok := p.heldNode(parent)
	if ok {
		node, ok = p.arrayOpens(node)
	}
	for i, seg := range segs {
		found, hit := 0, false
		if ok {
			found, hit = p.foundStep(node, seg)
		}
		if !byIndex(seg) {
			node, ok = found, hit
			continue
		}
		if !hit {
			return i, true
		}
		node, ok = found, true
		if i+1 < len(segs) {
			node, ok = p.arrayOpens(found)
		}
	}
	return 0, false
}

// indexNotValue is the H010 text: an index picked an instance by position
// where another instance has the index as its value (2026110217340701).
func indexNotValue(n uint64, name string) string {
	return fmt.Sprintf("index %d picks a '%s' by position, not the one whose value is %d; write (\"%d\") to pick that one by value",
		n, diagName(name), n, n)
}

// noInstance is the E003 text for the index segment at `at`: the index as
// written, as H006 quotes a Format number, since one past u64 reads as the
// largest.
func noInstance(tok *Tokens, text string, segs []segment, at int) string {
	digits := ""
	if sel := tok.Segments[at].Selector; sel != nil {
		digits = text[sel.Start:sel.End]
	}
	return fmt.Sprintf("no instance %s of '%s'", oneLine(digits), diagName(segs[at].name))
}

// arrayOpens is the node arrayUnder leaves a field under node to bind in,
// found without moving anything. False when it would create one.
func (p *parser) arrayOpens(node int) (int, bool) {
	nd := &p.arena[node]
	if node == root || nd.starList || nd.value.kind != vArray {
		return node, true
	}
	empty, ok := p.emptyChild(nd.parent, nd.name)
	m, marked := p.arrayLines[node]
	if ok || !marked && p.listed[node] || marked && m.beside(nd) && m.line >= 1 && m.line <= len(p.src) {
		return empty, ok
	}
	return node, true
}

// byIndex is true for a path segment with an index selector.
func byIndex(seg segment) bool {
	return seg.sel != nil && seg.sel.kind == selByIndex
}

// foundStep is the child one path step selects under cur without creating it.
func (p *parser) foundStep(cur int, seg segment) (int, bool) {
	if cur < 0 || cur >= len(p.arena) {
		return 0, false
	}
	switch {
	case seg.sel == nil:
		return p.emptyChild(cur, seg.name)
	case seg.sel.kind == selByValue:
		return p.findByValue(cur, seg.name, seg.sel.value)
	case seg.sel.kind == selByIndex:
		var nth uint64
		for _, c := range p.kids(cur) {
			if p.arena[c].name != seg.name {
				continue
			}
			if nth == seg.sel.index {
				return c, true
			}
			nth++
		}
	}
	return 0, false
}

// emptyChild is the child named name with no value that selectOrCreate would
// select for a path step, without creating it.
func (p *parser) emptyChild(cur int, name string) (int, bool) {
	empty := value{}
	return slotFirstMatch(p.childMap[cur], mergeHash(name, &empty), func(c int) bool {
		return mergeEq(p.arena[c].name, &p.arena[c].value, name, &empty)
	})
}

// headOf is the node a path's first segment bound, from the one its last did.
func (p *parser) headOf(node, nsegs int) int {
	head := node
	for i := 1; i < nsegs; i++ {
		head = p.arena[head].parent
	}
	return head
}

// givePending makes the first count pending lines the node's leading lines,
// or the lines inside its block, after its children.
func (p *parser) givePending(node int, indent string, count int, st site) {
	if count == 0 {
		return
	}
	t := p.arena[node].trivMut()
	list := &t.leading
	switch st {
	case siteInside:
		list = &t.inside
	case siteAfter:
		list = &t.after
	case siteHead:
		list = &t.head
	}
	var chain, held []depthEnt
	for _, pn := range p.pending[:count] {
		*list = append(*list, lead{text: pn.text, blankBefore: pn.blankBefore, depth: commentDepth(&chain, &held, indent, pn.text, pn.indent), line: pn.line})
	}
	p.pending = append(p.pending[:0], p.pending[count:]...)
	for j := range p.pendMarks {
		p.pendMarks[j].end -= count
		if p.pendMarks[j].end < 0 {
			p.pendMarks[j].end = 0
		}
	}
	for j := range p.lazies {
		p.lazies[j].pend -= count
		if p.lazies[j].pend < 0 {
			p.lazies[j].pend = 0
		}
	}
}

// newGround is the node of the first name on a path whose block the last bound line isn't in. node is the one the path's last name bound, and it's returned when there's no such name.
func (p *parser) newGround(node, nsegs int) int {
	n := p.lastBound
	at, deep := p.depthOf(node), p.depthOf(n)
	top, name := node, node
	for k := 0; k < nsegs; k++ {
		for deep > at {
			n = p.arena[n].parent
			deep--
		}
		if n == name {
			break
		}
		top = name
		name = p.arena[name].parent
		at--
	}
	return top
}

// depthOf is how many levels down from the root node is.
func (p *parser) depthOf(node int) int {
	deep := 0
	for node != root {
		node = p.arena[node].parent
		deep++
	}
	return deep
}

// readUnder is the child of parent that the pending comments were read under, or root when the last bound line isn't in its block.
func (p *parser) readUnder(parent int) int {
	n := p.lastBound
	for n != root && p.arena[n].parent != parent {
		n = p.arena[n].parent
	}
	return n
}

// openedAgain is true when the last bound line named a node an earlier line made, so it opened that one's block again.
func (p *parser) openedAgain() bool {
	return len(p.folded) > 0 && p.folded[len(p.folded)-1].node == p.lastBound
}

// childAbove is the last child that node's parent had before the line that bound node, or -1.
func (p *parser) childAbove(node, line int) int {
	kids := p.arena[p.arena[node].parent].children
	if p.arena[node].line != line {
		return kids[len(kids)-1]
	}
	if node < len(p.kin) {
		if p.kin[node].prev != nilNode {
			return p.kin[node].prev
		}
	} else if len(kids) > 1 {
		return kids[len(kids)-2]
	}
	return -1
}

// giveSetOff gives the pending comments a blank sets off from the field line that just bound node to the field they were read under, as its trailing lines, or with none in the block, to the parent as the lines that open it. For a dotted line, the block is the one with the first name whose own block the line above isn't in (2026122416312715). Returns the blank the line still has: one that sets a run off from a new name goes above that name.
func (p *parser) giveSetOff(node, nsegs, line int, indent string, blank bool) bool {
	pend := p.pending
	if nd := &p.arena[node]; len(pend) > 0 && nsegs == 1 && nd.line == line && nd.parent == p.lastBound && p.openedAgain() {
		alone := true
		for k := range pend {
			alone = alone && strings.HasPrefix(pend[k].text, "#")
		}
		pend[0].blankBefore = pend[0].blankBefore || alone
	}
	cut := setOff(len(pend), blank, func(k int) (bool, bool) {
		return strings.HasPrefix(pend[k].text, "#"), pend[k].blankBefore
	})
	if cut == 0 {
		return blank
	}
	top := p.newGround(node, nsegs)
	parent := p.arena[top].parent
	if above := p.childAbove(top, line); above >= 0 {
		under := p.readUnder(parent)
		if under == root {
			// The block was opened again, so they open it a second time, under the last child it has.
			pend[0].blankBefore = true
			under = above
		}
		p.givePending(under, indent, cut, siteAfter)
		p.tails[under] = true
	} else {
		p.givePending(parent, indent, cut, siteHead)
	}
	if top == node || p.arena[top].line != line {
		return blank
	}
	// A kept field line goes above that name with the blank it has.
	for k := range p.pending {
		if isField(p.pending[k].text) {
			return blank
		}
	}
	p.arena[top].blankBefore = true
	if len(p.pending) == 0 {
		return false
	}
	p.pending[0].blankBefore = false
	return blank
}

// skipFieldLine is where the parse resumes after a refused field line. Every
// arm that skips one comes through here, so a skipped line whose value opens a
// raw block takes the body with it: read as lines, the body would bind or be
// refused line by line, and its closing fence would open a block that runs to
// the end of the file. A line whose path did not parse takes it too, when a
// fence follows its colon (lineFence).
func (p *parser) skipFieldLine(lines []string, i int, indent string, tok *Tokens, rest string) int {
	if ch, length, info, ok := lineFence(tok, rest); ok {
		_, next := p.consumeRaw(lines, i+1, i+1, indent, ch, length, info)
		return next
	}
	return i + 1
}

// keepBody is skipFieldLine for a line the refusal just kept: the body is kept
// too, on the end of the line's text, so a save writes it back under its line
// and the load still holds one kept line for it. As in a field's block, the
// closing fence's indent comes off each body line, and the body goes one level
// under the line when it is written. A block that never closed gets its
// closing fence, or whatever a save writes after it would read as its body.
func (p *parser) keepBody(lines []string, i int, indent string, tok *Tokens, rest string) int {
	ch, length, info, ok := lineFence(tok, rest)
	if !ok {
		return i + 1
	}
	_, next := p.consumeRaw(lines, i+1, i+1, indent, ch, length, info)
	closed := next > i+1 && isFenceClose(lines[next-1], ch, length)
	body, nest, closer := lines[i+1:next], indent, strings.Repeat(string(ch), length)
	if closed {
		fenceLine := lines[next-1]
		body, nest, closer = lines[i+1:next-1], leadingWS(fenceLine), strings.Trim(fenceLine, " \t")
	}
	if len(p.pending) == 0 {
		return next
	}
	last := &p.pending[len(p.pending)-1]
	var b strings.Builder
	b.WriteString(last.text)
	for _, l := range body {
		b.WriteByte('\n')
		b.WriteString(stripCommon(l, nest))
	}
	b.WriteByte('\n')
	b.WriteString(closer)
	last.text = b.String()
	if next > i+1 {
		p.ends = append(p.ends, [2]int{i + 1, next})
	}
	return next
}

// lineFence is the fence a field line's value opens, if it opens one. A line
// that did not tokenize opens one too when a fence follows its first colon
// past where it stopped making sense, with no comment before that colon. Read
// as lines, such a body would bind, and its closing fence would open a block
// of its own.
func lineFence(tok *Tokens, rest string) (ch byte, length int, info string, ok bool) {
	if tok.Fault >= 0 {
		sep := -1
		for k := tok.Fault; k < len(rest); k++ {
			if rest[k] == ':' || commentAt(rest, k) {
				sep = k
				break
			}
		}
		if sep < 0 || rest[sep] != ':' {
			return 0, 0, "", false
		}
		var v Tokens
		TokenizeValue(rest, sep+1, RulesCurrent, &v)
		return fenceOpen(rest[v.Value[0]:v.Value[1]])
	}
	if tok.Sep < 0 {
		return 0, 0, "", false
	}
	// A capped scan zeroed the value, and a fence is told by its leading run
	// alone.
	v := rest[tok.Value[0]:tok.Value[1]]
	if tok.Capped {
		v = trimWsp(rest[tok.Value[0]:])
	}
	return fenceOpen(v)
}

// attachPath walks path segments under parent, select-or-creating; returns the
// node for the last segment with v. ok=false aborts the line (diagnosed).
func (p *parser) attachPath(parent int, segs []segment, v value, line int, indent string) (int, bool) {
	p.closeList()
	if parent != root && !p.arena[parent].starList && p.arena[parent].value.kind == vArray {
		parent = p.arrayUnder(parent)
	}
	// Nesting cap: parent depth plus the segments this line adds. Checked
	// before any node is created so a rejected line leaves nothing behind.
	parentDepth := 0
	for up := parent; up != root; up = p.arena[up].parent {
		parentDepth++
	}
	if parentDepth+len(segs) > MaxDepth {
		p.refuse(line, "E016", fmt.Sprintf("nesting deeper than %d levels; line skipped", MaxDepth), outDropped, indent)
		return 0, false
	}
	cur := parent
	for i := range segs {
		seg := &segs[i]
		isLast := i+1 == len(segs)
		switch {
		case seg.sel != nil && seg.sel.kind == selByValue:
			// Same escape-applied display predicate resolution uses, so a
			// selector also selects an array-valued instance instead of creating
			// a spurious second one - via the dispMap accelerator (the inline
			// spelling was quadratic in siblings without it). Create only when
			// nothing matches.
			// A quoted selector is scalar-only, so it is the one that needs the
			// fallback scan: the accelerator keeps just the first same-display
			// child, which may be the non-scalar one. An unquoted selector takes
			// whatever the accelerator holds and does not scan, so it can bind a
			// raw block where a quoted selector picks the scalar sibling.
			if found, ok := p.findByValue(cur, seg.name, seg.sel.value); ok {
				cur = found
			} else {
				disc := value{kind: vCell, els: []element{newScalar(seg.sel.value)}}
				cur = p.selectOrCreate(cur, seg.name, seg.nameSrc, disc, line)
			}
			if isLast && !v.isEmpty() {
				// `a.b(X): v` - the discriminator is the value; a second
				// value has nowhere unambiguous to go.
				p.refuse(line, "E002", fmt.Sprintf("value after selector on '%s' ignored", diagName(seg.name)), outValueDropped, indent)
			}
		case seg.sel != nil && seg.sel.kind == selByIndex:
			found, ok := 0, false
			var nth uint64
			for _, c := range p.kids(cur) {
				if p.arena[c].name != seg.name {
					continue
				}
				if nth == seg.sel.index {
					found, ok = c, true
					break
				}
				nth++
			}
			if ok {
				if q := p.pairs; q != nil && len(q.wrote) > 0 && p.arena[found].line >= q.wrote[0].line {
					q.index = true
				}
				// A bare number picks by position, so where another instance
				// has it as its value, that may be the one meant (H010).
				if named, hit := p.findByValue(cur, seg.name, strconv.FormatUint(seg.sel.index, 10)); hit && named != found {
					p.diag(Diagnostic{Line: line, Severity: SeverityHint, Message: indexNotValue(seg.sel.index, seg.name), Code: "H010"})
				}
				cur = found
				// A field through an index onto an array line goes as one on
				// the line under `srv(0):` does (E028).
				if !isLast && !p.arena[cur].starList && p.arena[cur].value.kind == vArray {
					cur = p.arrayUnder(cur)
				}
			} else {
				// indexMiss keeps a parsed line with one first (E003).
				p.refuse(line, "E003", fmt.Sprintf("no instance %d of '%s'", seg.sel.index, diagName(seg.name)), outDropped, indent)
				return 0, false
			}
			if isLast && !v.isEmpty() {
				// Same as the value selector: the instance is already chosen,
				// so a trailing value has nowhere to bind.
				p.refuse(line, "E002", fmt.Sprintf("value after selector on '%s' ignored", diagName(seg.name)), outValueDropped, indent)
			}
		case seg.sel != nil:
			// nameFault keeps a parsed line with one first (E004).
			p.refuse(line, "E004", "wildcard selector is query-only", outDropped, indent)
			return 0, false
		case !isLast:
			cur = p.selectOrCreate(cur, seg.name, seg.nameSrc, value{kind: vEmpty}, line)
		default:
			parent := cur
			before := len(p.arena)
			if p.pairs != nil {
				if list, ok := p.paired(cur, seg.name, &v, line); ok {
					v = list
				}
			}
			cur = p.selectOrCreate(cur, seg.name, seg.nameSrc, v, line)
			// Two separately-written bindings just combined: legal (the
			// merge rule), but only the parser can see it happened, so
			// say so. Adjacent re-mentions (still the newest binding at
			// this scope) and selector/path-intermediate merges stay
			// silent - those are the deliberate redundant-path idiom.
			// Under a hinted container the newest-child pass does not
			// apply to children the earlier region wrote: those merges
			// combine the same two regions, so every level reports.
			if cur < before && p.arena[cur].line != line {
				kids := p.arena[parent].children
				nonLast := len(kids) == 0 || kids[len(kids)-1] != cur
				rl, ok := p.reentered[parent]
				crossRegion := ok && p.arena[cur].line < rl
				if nonLast || crossRegion {
					p.diag(Diagnostic{
						Line:     line,
						Severity: SeverityHint,
						Message:  fmt.Sprintf("%sline %d, since lines with the same name and value combine", h002Head(seg.name), p.arena[cur].line),
						Code:     "H002",
					})
					p.reentered[cur] = line
				}
			}
		}
	}
	return cur, true
}

// paired is the list a scalar line is read as, where the pass before had a list of it alone at the same path. A scalar there already is one the fold can't write, and the line is part of it.
func (p *parser) paired(parent int, name string, v *value, line int) (value, bool) {
	q := p.pairs
	if v.kind != vCell || !q.plain {
		return value{}, false
	}
	_, twin := slotFirstMatch(p.childMap[parent], mergeHash(name, v), func(c int) bool {
		return mergeEq(p.arena[c].name, &p.arena[c].value, name, v)
	})
	if twin {
		return value{}, false
	}
	var path []int
	for up := parent; up != root; up = p.arena[up].parent {
		path = append(path, up)
	}
	at := root
	for i := len(path) - 1; i >= 0; i-- {
		n := path[i]
		was, seen := q.at[n]
		if !seen || was[0] != at {
			was = [2]int{at, q.step(at, p.arena[n].name, &p.arena[n].value)}
			q.at[n] = was
		}
		if at = was[1]; at < 0 {
			return value{}, false
		}
	}
	list := value{kind: vArray, els: v.els[:1:1]}
	if q.step(at, name, &list) < 0 {
		return value{}, false
	}
	q.wrote = append(q.wrote, pairLine{line, parent, name, v.els[0].text, emitArray(list.els)})
	return list, true
}

// findByValue: the child of cur named name whose one plain value is the
// selector text (escapes applied), or ok=false.
func (p *parser) findByValue(cur int, name, text string) (int, bool) {
	want := text
	found, ok := 0, false
	if m := p.dispMap[cur]; m != nil {
		if c, hit := m[dispHashText(name, want)]; hit && p.arena[c].name == name && dispKey(&p.arena[c].value) == want {
			found, ok = c, true
		}
	}
	if ok && !singleScalar(&p.arena[found].value) {
		ok = false
	}
	if !ok {
		// The display map keeps only the first same-display child, which may
		// be a raw block where the selector wants the scalar. A scalar child
		// with this text is exactly the one-element value the merge map is
		// keyed on, so ask that map: a scan of every sibling was the same
		// answer, quadratic on the create path.
		disc := value{kind: vCell, els: []element{newScalar(want)}}
		found, ok = slotFirstMatch(p.childMap[cur], mergeHash(name, &disc), func(c int) bool {
			return mergeEq(p.arena[c].name, &p.arena[c].value, name, &disc)
		})
	}
	return found, ok
}

// consumeRaw consumes raw-block content after an opening fence. Returns the
// value and the next line index. The closing fence's indent is stripped from
// each content line (the opening line's when the block never closes); the
// rest is content.
func (p *parser) consumeRaw(
	lines []string, i, openLine int, openIndent string, ch byte, length int, info string,
) (value, int) {
	var content []string
	nest := openIndent
	closed := false
	for i < len(lines) {
		if isFenceClose(lines[i], ch, length) {
			// The closing fence's indent is the nesting; everything a content
			// line has past it is content, so a body whose lines all
			// share an indent keeps it (a writer-built block depends on that).
			nest = leadingWS(lines[i])
			closed = true
			i++
			break
		}
		content = append(content, lines[i])
		i++
	}
	if !closed {
		p.err(openLine, "E005", "unterminated raw block")
	}
	stripped := make([]string, len(content))
	for j, l := range content {
		stripped[j] = stripCommon(l, nest)
	}
	return value{
		kind: vRaw,
		raw:  &rawValue{content: strings.Join(stripped, "\n"), info: info, fenceChar: ch, fenceLen: length},
	}, i
}

// bindBlock: a bare fence line is a value line for its parent field: fills an
// empty value, else creates a new instance of that field (the repeated-leaf
// rule). Returns the node the block ended up on (-1 = no parent, diagnosed).
func (p *parser) bindBlock(parent int, v value, line int, indent string) int {
	if parent == root {
		p.refuse(line, "E006", "raw block with no parent field", outDropped, indent)
		return -1
	}
	p.closeList()
	if p.arena[parent].value.isEmpty() {
		oldKey := mergeHash(p.arena[parent].name, &p.arena[parent].value)
		oldDisp := dispHash(p.arena[parent].name, &p.arena[parent].value)
		p.arena[parent].value = v
		return p.remapChild(parent, oldKey, oldDisp)
	}
	name, nameSrc, grand := p.arena[parent].name, p.arena[parent].authored(), p.arena[parent].parent
	return p.selectOrCreate(grand, name, nameSrc, v, line)
}

// listFull reports a parent whose stacked list already holds as many items
// as the caller's element cap allows, so another item line is refused (E021).
func (p *parser) listFull(parent int) bool {
	// A held-open level has no node yet, and its index is past the arena.
	if p.maxElements == 0 || parent == root || parent < 0 || parent >= len(p.arena) {
		return false
	}
	nd := &p.arena[parent]
	return len(nd.children) == 0 && nd.starList && nd.value.kind == vArray && len(nd.value.els) >= p.maxElements
}

func (p *parser) refuseCapped(line int, indent string) {
	p.refuse(line, "E021", fmt.Sprintf("array longer than %d elements; line skipped", p.maxElements), outDropped, indent)
}

// addStarElement: one stacked-list item (`- scalar`) appends to the parent's
// array.
func (p *parser) addStarElement(parent int, tok *Tokens, text string, line int, indent string) bool {
	piece := tok.Elements[0]
	// itemFault kept an empty one (E009).
	el, ok := elementOf(&piece, text)
	if !ok {
		return false
	}
	clash, clashed := unitClash(p.arena[parent].name, el.text)
	// Element cap: each element line past it is refused on its own, the way
	// any other bad element line is. Only a line that would join the list:
	// the item arm kept one under a field with a value (E011), cap or not.
	if p.listFull(parent) {
		p.refuseCapped(line, indent)
		return false
	}
	switch {
	case p.arena[parent].value.isEmpty():
		p.closeList()
		p.starOpen = true
		p.starNode = parent
		p.starKey = mergeHash(p.arena[parent].name, &p.arena[parent].value)
		p.starDisp = dispHash(p.arena[parent].name, &p.arena[parent].value)
		p.arena[parent].value = value{kind: vArray, els: []element{el}}
		p.arena[parent].starList = true
	default:
		// The item arm kept any other value's item (E011).
		if !(p.starOpen && p.starNode == parent) {
			p.closeList()
			p.starOpen = true
			p.starNode = parent
			p.starKey = mergeHash(p.arena[parent].name, &p.arena[parent].value)
			p.starDisp = dispHash(p.arena[parent].name, &p.arena[parent].value)
		}
		p.arena[parent].value.els = append(p.arena[parent].value.els, el)
	}
	if clashed {
		p.diag(Diagnostic{Line: line, Severity: SeverityHint, Message: clash, Code: "H005"})
	}
	// A kept element holds its column as a dropped one does, with the field as
	// that level's node: a line written deeper binds where it always did, and a
	// line back at the element's column is its sibling, where no level had been
	// opened there and every later sibling was E012 (20260918b item 28).
	p.stack = append(p.stack, stackEnt{indent: indent, node: parent})
	return true
}

// keepAmong: lines waiting for the list item that just joined sat among the
// list's items, so they stay there, comments and kept lines alike.
func (p *parser) keepAmong(parent int, indent string) {
	if len(p.pending) == 0 || p.arena[parent].value.kind != vArray {
		return
	}
	before := len(p.arena[parent].value.els) - 1
	var chain, held []depthEnt
	for _, pn := range p.pending {
		t := p.arena[parent].trivMut()
		t.among = append(t.among, amongLead{before: before, lead: lead{text: pn.text, blankBefore: pn.blankBefore, depth: commentDepth(&chain, &held, indent, pn.text, pn.indent)}})
	}
	p.pending = p.pending[:0]
	p.pendMarks = p.pendMarks[:0]
}

// emitRepeatedLeafHints flags legal input that looks like a common mistake: a
// field repeating as a bare scalar leaf. Mandatory hint per spec (never fails
// a load). Groups are in first-appearance order so hint order is deterministic
// across bindings. A block opened again by a line with no value, whose
// children then repeat ones from before it, gets H009 on that line too: 2
// plain blocks became one.
func (p *parser) emitRepeatedLeafHints() {
	// The node list is made only when a name repeats. Nearly every name is
	// seen once, and a list per child was most of what this pass allocated.
	type group struct {
		name  string
		first int
		nodes []int
	}
	type joinRec struct {
		names   []string
		example string
	}
	// Node -> the later lines that opened it again, each with no value.
	reopens := make(map[int][]int)
	for _, f := range p.folded {
		if f.line != p.arena[f.node].line && p.arena[f.node].value.kind == vEmpty {
			reopens[f.node] = append(reopens[f.node], f.line)
		}
	}
	for parent := range p.arena {
		children := p.arena[parent].children
		if len(children) < 2 {
			continue
		}
		opens := reopens[parent]
		if len(opens) > 0 {
			sort.Ints(opens)
			w := 1
			for _, o := range opens[1:] {
				if o != opens[w-1] {
					opens[w] = o
					w++
				}
			}
			opens = opens[:w]
		}
		// Per re-open line: the repeating names under it, and the value of
		// the first one's earliest line, for the example.
		joined := make([]joinRec, len(opens))
		byName := make([]group, 0, len(children))
		groupOf := make(map[string]int)
		for _, c := range children {
			name := p.arena[c].name
			if g, ok := groupOf[name]; ok {
				if byName[g].nodes == nil {
					byName[g].nodes = []int{byName[g].first}
				}
				byName[g].nodes = append(byName[g].nodes, c)
			} else {
				groupOf[name] = len(byName)
				byName = append(byName, group{name: name, first: c})
			}
		}
		for _, g := range byName {
			if len(g.nodes) < 2 {
				continue
			}
			allScalarLeaves := true
			for _, c := range g.nodes {
				n := &p.arena[c]
				if len(n.children) != 0 || n.value.kind != vCell {
					allScalarLeaves = false
					break
				}
			}
			if !allScalarLeaves {
				continue
			}
			line := 0
			vals := make([]string, 0, diagListMax)
			var spellings []string
			var seen map[string]bool
			for _, c := range g.nodes {
				if p.arena[c].line > line {
					line = p.arena[c].line
				}
				if len(vals) < diagListMax {
					vals = append(vals, diagValue(&p.arena[c].value))
				}
				if a := p.arena[c].authored(); !seen[a] {
					if seen == nil {
						seen = make(map[string]bool)
					}
					seen[a] = true
					spellings = append(spellings, a)
				}
			}
			message := fmt.Sprintf("%s[%s]'?%s", h001Head(g.name), diagList(vals, len(g.nodes)), diagMore(len(g.nodes)))
			if len(spellings) > 1 {
				shown := make([]string, 0, diagListMax)
				for _, a := range spellings {
					if len(shown) < diagListMax {
						shown = append(shown, "'"+diagName(a)+"'")
					}
				}
				message += fmt.Sprintf(" - %s%s are spellings of one name, since names ignore case", diagList(shown, len(spellings)), diagMore(len(spellings)))
			}
			p.diag(Diagnostic{
				Line:     line,
				Severity: SeverityHint,
				Message:  message,
				Code:     "H001",
			})
			if len(opens) == 0 {
				continue
			}
			// A member past re-open k, with one before it: the block that
			// line opened repeats a child from before.
			first := g.nodes[0]
			for _, c := range g.nodes {
				if p.arena[c].line < p.arena[first].line {
					first = c
				}
			}
			earliest := p.arena[first].line
			for _, c := range g.nodes {
				k := sort.SearchInts(opens, p.arena[c].line)
				if k == 0 || earliest >= opens[k-1] {
					continue
				}
				j := &joined[k-1]
				if len(j.names) == 0 || j.names[len(j.names)-1] != g.name {
					if len(j.names) == 0 {
						j.example = diagValue(&p.arena[first].value)
					}
					j.names = append(j.names, g.name)
				}
			}
		}
		for k, j := range joined {
			if len(j.names) == 0 {
				continue
			}
			shown := make([]string, 0, diagListMax)
			for _, n := range j.names {
				if len(shown) < diagListMax {
					shown = append(shown, h009Item(n))
				}
			}
			verb := "repeat"
			if len(j.names) == 1 {
				verb = "repeats"
			}
			block := diagName(p.arena[parent].name)
			p.diag(Diagnostic{
				Line:     opens[k],
				Severity: SeverityHint,
				Message: fmt.Sprintf(
					"%s%s %s in '%s', since this line and line %d both open it with no value, so they are one block - for separate blocks, give each a value, as in '%s: %s'",
					diagList(shown, len(j.names)), diagMore(len(j.names)), verb, block, p.arena[parent].line, block, j.example),
				Code: "H009",
			})
		}
	}
}

// trimCountingNodeLines takes the carriage returns off every line and counts
// the lines that can make a node, which sizes the arena. Only a guess, so it
// stays cheap, but a raw body is skipped: a document of embedded blocks
// otherwise reserved half again what it used.
func trimCountingNodeLines(lines []string) int {
	n := 0
	var bodyCh byte
	bodyLen := 0
	for j, l := range lines {
		l = strings.TrimRight(l, "\r")
		lines[j] = l
		if bodyLen > 0 {
			if isFenceClose(l, bodyCh, bodyLen) {
				bodyLen = 0
			}
			continue
		}
		t := strings.TrimLeft(l, " \t")
		if t == "" || !isFieldText(t) {
			continue
		}
		n++
		if k := strings.IndexByte(t, ':'); k >= 0 {
			t = strings.TrimLeft(t[k+1:], " \t")
		}
		if ch, length, _, ok := fenceOpen(t); ok {
			bodyCh, bodyLen = ch, length
		}
	}
	return n
}

// arenaWant is the arena's starting size: the root plus every counted line,
// held to what the node cap lets the parse build. Compared without adding to
// the cap, which may be near MaxInt. A negative cap stops the parse at the
// first line, so it gets the root alone.
func arenaWant(nodeLines, maxNodes int) int {
	if maxNodes < 0 {
		return 1
	}
	want := nodeLines + 1
	if maxNodes > 0 && want-2 > maxNodes {
		want = maxNodes + 2
	}
	return want
}

func (p *parser) parse(text string, strictness Strictness) *Document {
	// UTF-8 BOM strip, then split keeping raw lines (CR stripped per line).
	// The whole trailing CR run goes, not just one: a raw block keeps its content
	// untrimmed, so a line left ending in CR would be written back as CRLF and
	// read as neither - the one shape where the count is visible.
	text = strings.TrimPrefix(text, "\uFEFF")
	// Read before the text is cut into lines, as the reference does.
	stamp := formatLineRead(text)
	newer := namesNewer(stamp)
	if d, ok := stampHint(stamp); ok {
		p.diag(d)
	}
	lines := strings.Split(text, "\n")
	nodeLines := trimCountingNodeLines(lines)
	// A newline-terminated text splits into one more piece than it has lines.
	// An unterminated raw block took that empty tail as a body line, so the
	// same last line read differently with and without its newline, which
	// the grammar says are one document.
	if strings.HasSuffix(text, "\n") {
		lines = lines[:len(lines)-1]
	}
	p.src = lines
	// Growing the arena by append cost about an eighth of fmt on a large
	// file, and more than that in peak memory.
	want := arenaWant(nodeLines, p.maxNodes)
	p.arena = append(make([]nodeData, 0, want), p.arena...)
	p.childMap = append(make([]map[uint64]slot, 0, want), p.childMap...)
	p.dispMap = append(make([]map[uint64]int, 0, want), p.dispMap...)
	i := 0
	tok := Tokens{Cap: p.maxElements}
	for i < len(lines) {
		// Node cap: reported at the first line not parsed, so the count can
		// overshoot by at most one line's path. The unparsed remainder counts
		// as lost, which is what keeps SaveFile from writing a silently
		// truncated document. With only blanks left nothing stopped, so
		// nothing reports.
		if p.maxNodes != 0 && len(p.arena)-1+p.held > p.maxNodes {
			for _, l := range lines[i:] {
				if trimWsp(l) != "" {
					p.refuse(i+1, "E020", fmt.Sprintf("node cap of %d exceeded; parse stopped", p.maxNodes), outStopped(lines[i:]), "")
					break
				}
			}
			break
		}
		lineno := i + 1
		line := trimEndWS(lines[i])
		indent := leadingWS(line)
		// A carriage return is a blank but never indent, so a run of blanks
		// holding one comes off the front of the rest instead.
		rest := strings.TrimLeftFunc(line[len(indent):], isWsp)
		lead := len(line) - len(indent) - len(rest)
		if rest == "" {
			p.sawBlank = true
			i++
			continue
		}
		// Whole-line comment: hold it for the next line that binds a node.
		// It consumes a pending blank into its own flag, so a blank between
		// comment-only regions survives the round-trip.
		if strings.HasPrefix(rest, "#") {
			p.held++
			p.pending = append(p.pending, pend{text: rest, indent: indent, blankBefore: p.sawBlank, ceiling: len(indent), line: lineno})
			p.sawBlank = false
			i++
			continue
		}
		// A kept misplaced line holds only the lines written under it.
		if p.keptHeld && !(len(indent) > len(p.keptHold) && strings.HasPrefix(indent, p.keptHold)) {
			p.keptHeld = false
		}
		// Any other line consumes the pending blank; only a field line that
		// binds turns it into grouping.
		hadBlank := p.sawBlank
		p.sawBlank = false
		// A binding line claims the pending comments - but deeper-written
		// ones hang on their own block first. A line refused for where it
		// sits closes nothing, so it leaves them for the next line: kept, its
		// indent would measure the levels differently on a reload, and
		// dropped, a reload never sees it.
		found := p.locate(indent)
		if found.ok && found.parent != dead {
			p.hangDeeperPending(indent, hadBlank)
		}
		// Child-indent fence: a value line for its parent field. The fence
		// and its info string are the value; a comment may follow them.
		if rest[0] == '`' || rest[0] == '~' {
			if ch, length, info, ok := childFence(rest, &tok); ok {
				p.hintGlued(lineno, &tok)
				comment := ""
				if tok.Comment >= 0 {
					comment = rest[tok.Comment:]
				}
				parent, okp := p.resolveParent(indent, found)
				v, next := p.consumeRaw(lines, i+1, lineno, indent, ch, length, info)
				if !okp {
					// The body goes with its fence: parsed live, it would read as
					// root bindings and the closing fence would open a second block.
					p.refuse(lineno, "E012", "indentation matches no open level", outDropped, indent)
					i = next
					continue
				}
				if parent == dead {
					p.skipUnderDead(lineno, indent)
				} else if tok.Capped {
					// The block goes with its line, or the body would read as live
					// lines.
					p.refuse(lineno, "E021", fmt.Sprintf("array longer than %d elements; line skipped", p.maxElements), outDropped, indent)
				} else if parent == lazy && p.underItems(parent) {
					// It would open a field under the list. The block goes with
					// it, as with a field line there.
					p.refuse(lineno, "E001", "field mixed with list elements", outDropped, indent)
				} else {
					parent = p.openLazy(parent)
					// The fence binds its field again, so a kept field line
					// before it, which sits under that field, stays in the
					// block, with the comments before it. A misplaced line
					// never hangs on a block, so it waits for the next line.
					// The root goes first: with no field over the block, every line before it still waits (2026122300393384).
					k := -1
					for j := len(p.pending) - 1; parent != root && j >= 0; j-- {
						if isField(p.pending[j].text) {
							k = j
							break
						}
					}
					si := len(p.stack) - 1
					for si >= 0 && p.stack[si].node != parent {
						si--
					}
					if parent != root && k >= 0 && si >= 0 {
						moved := make([]pend, 0, len(p.pending))
						var misplaced []pend
						for _, pn := range p.pending[:k+1] {
							if strings.HasPrefix(pn.text, " ") || strings.HasPrefix(pn.text, "\t") {
								misplaced = append(misplaced, pn)
							} else {
								moved = append(moved, pn)
							}
						}
						count := len(moved)
						moved = append(moved, misplaced...)
						p.pending = append(moved, p.pending[k+1:]...)
						p.givePending(parent, p.stack[si].indent, count, siteInside)
					}
					// The line the block belongs to, which a fold of the filled field leaves.
					filled := 0
					if parent != root && p.arena[parent].value.isEmpty() {
						filled = p.arena[parent].line
					}
					if node := p.bindBlock(parent, v, lineno, indent); node >= 0 {
						if filled == 0 {
							filled = p.arena[node].line
						}
						p.ends = append(p.ends, [2]int{filled, next})
						p.attachTrivia(node, indent, comment)
					}
				}
				i = next
				continue
			}
		}
		// Stacked-list item: `-` then a blank or the end. A bare name
		// starts with a letter, so no field line starts that way. A `-`
		// alone is an empty item (E009), so a kept one, written back with
		// its blank trimmed, reloads as the same line.
		item := isItem(rest)
		if item || strings.HasPrefix(rest, "*") {
			if item {
				TokenizeValue(rest, 1, RulesCurrent, &tok)
				p.hintGlued(lineno, &tok)
				parent, okp := p.resolveParent(indent, found)
				if !okp {
					p.misplaced(lineno, "E012", indent, rest, hadBlank, false)
					i++
					continue
				}
				if parent == dead {
					p.misplaced(lineno, "E018", indent, rest, hadBlank, false)
					i++
					continue
				}
				// An item past the cap is refused for that, whatever its
				// value. A good one finds out where it would join.
				if f := itemFault(&tok, rest); f != nil {
					if p.listFull(parent) {
						p.refuseCapped(lineno, indent)
					} else {
						p.refuse(lineno, f.code, f.msg, outRetained(trimEndWS(rest), hadBlank), indent)
					}
					i++
					continue
				}
				// Opened here, a line held open under stacked items would be a
				// field under the list.
				if parent == lazy && p.underItems(parent) {
					p.keptAny = true
					p.refuse(lineno, "E001", "field mixed with list elements", outRetained(trimEndWS(rest), hadBlank), indent)
					i++
					continue
				}
				parent = p.openLazy(parent)
				// Uniform-or-nothing (spec): an item after field children is
				// kept, as a field after items is (E001).
				if parent != root && len(p.arena[parent].children) != 0 {
					p.keptAny = true
					p.refuse(lineno, "E008", "list element mixed with field children", outRetained(trimEndWS(rest), hadBlank), indent)
					i++
					continue
				}
				// No field above it, or one with a value already: kept the same
				// way. Nothing the item says is wrong, so the emitter asks the
				// reload before it writes one.
				code, msg := "", ""
				if parent == root {
					code, msg = "E007", "list element with no parent field"
				} else if nd := &p.arena[parent]; !nd.value.isEmpty() && !(nd.starList && nd.value.kind == vArray) {
					code, msg = "E011", "field already has a value; list element ignored"
				}
				if code != "" {
					p.keptAny = true
					p.refuse(lineno, code, msg, outRetained(trimEndWS(rest), hadBlank), indent)
					i++
					continue
				}
				// Elements have no node of their own; trivia rides the field.
				comment := ""
				if tok.Comment >= 0 {
					comment = rest[tok.Comment:]
				}
				if p.addStarElement(parent, &tok, rest, lineno, indent) {
					p.keepAmong(parent, indent)
					// A comment on an item stays on its item.
					if comment != "" && p.arena[parent].value.kind == vArray {
						t := p.arena[parent].trivMut()
						t.notes = append(t.notes, itemNote{at: len(p.arena[parent].value.els) - 1, text: comment})
						comment = ""
					}
				}
				head := p.arena[parent].line
				if n := len(p.ends); n > 0 && p.ends[n-1][0] == head {
					p.ends[n-1][1] = lineno
				} else {
					p.ends = append(p.ends, [2]int{head, lineno})
				}
				p.attachTrivia(parent, indent, comment)
				i++
				continue
			}
			parent, okp := p.resolveParent(indent, found)
			if !okp {
				p.misplaced(lineno, "E012", indent, rest, hadBlank, false)
				i++
				continue
			}
			if parent == dead {
				p.misplaced(lineno, "E018", indent, rest, hadBlank, false)
				i++
				continue
			}
			// The old item marker. Content-malformed at any position, so safe
			// to retain, and the items around it still load. The BOM
			// exception the field arm makes cannot apply here: this line
			// starts with the '*' that brought us in.
			p.refuse(lineno, "E013", "a list item is written '- ' now rather than '*'", outRetained(trimEndWS(rest), hadBlank), indent)
			i++
			continue
		}
		// Field line.
		Tokenize(rest, ':', false, RulesCurrent, &tok)
		p.hintGlued(lineno, &tok)
		comment := ""
		if tok.Comment >= 0 {
			comment = rest[tok.Comment:]
		}
		parent, okp := p.resolveParent(indent, found)
		if !okp {
			_, _, _, raw := lineFence(&tok, rest)
			p.misplaced(lineno, "E012", indent, rest, hadBlank, raw)
			i = p.skipFieldLine(lines, i, indent, &tok, rest)
			continue
		}
		if parent == dead {
			_, _, _, raw := lineFence(&tok, rest)
			p.misplaced(lineno, "E018", indent, rest, hadBlank, raw)
			i = p.skipFieldLine(lines, i, indent, &tok, rest)
			continue
		}
		scan, serr := pathOf(&tok, rest)
		if serr != nil {
			// Content-malformed at any position, so retained - except a line
			// led by a BOM, which the file-start strip would rewrite into
			// something that can bind.
			bom := strings.HasPrefix(rest, "\ufeff")
			out := outRetained(trimEndWS(rest), hadBlank)
			if bom {
				out = outDropped
			}
			// The column counts bytes from the line start, so all four bindings
			// report it the same on non-ASCII text.
			msg := fmt.Sprintf("malformed line skipped: %s, at column %d", serr.Error(), len(indent)+lead+tok.Fault+1)
			p.refuse(lineno, "E014", msg, out, indent)
			if bom {
				i = p.skipFieldLine(lines, i, indent, &tok, rest)
			} else {
				i = p.keepBody(lines, i, indent, &tok, rest)
			}
			continue
		}
		next := i + 1
		// A line that reads only one way, or no way, is kept verbatim rather
		// than read with a guess: a malformed array, an open quote, a bad
		// escape, a tab, a quote or a loose colon, a bare comma, or a bare
		// name that breaks the spelling rule. The path and the name are judged
		// before the cap, and the value after it, so a line past the cap is
		// E021 whatever its value. When the name still reads, the lines under
		// it still load, under the path opened empty.
		f := nameFault(&tok, rest)
		if f == nil && !tok.Capped {
			f = valueSideFault(&tok, rest)
		}
		p.closeList()
		listed := p.underItems(parent) || p.throughItems(parent, scan.segments)
		if f != nil {
			msg := f.msg
			if f.at >= 0 {
				msg = fmt.Sprintf("%s, at column %d", f.msg, len(indent)+lead+f.at+1)
			}
			p.refuse(lineno, f.code, msg, outRetained(trimEndWS(rest), hadBlank), indent)
			if f.opens {
				p.holdOpen(parent, scan.segments, lineno, indent)
			}
			// Only a fault in the name leaves a fence to read here.
			i = p.keepBody(lines, i, indent, &tok, rest)
			continue
		}
		// Element cap: the whole line is refused, so a capped load never
		// holds a truncated array that would read as the document's value.
		// The scan stopped at the cap, so nothing past it was built either,
		// and the value span is empty: this has to come before the value is
		// read, or the line would bind as empty.
		if tok.Capped {
			p.refuse(lineno, "E021", fmt.Sprintf("array longer than %d elements; line skipped", p.maxElements), outDropped, indent)
			i = p.skipFieldLine(lines, i, indent, &tok, rest)
			continue
		}
		// A field under stacked items, or one that would open a field there
		// through a line held open: kept, so a list never has a field under
		// it.
		if listed {
			// One that opens a raw block is dropped with it, as a misplaced one
			// is: moved where it binds, it could not be written as a comment.
			if _, _, _, raw := lineFence(&tok, rest); raw {
				p.refuse(lineno, "E001", "field mixed with list elements", outDropped, indent)
				i = p.skipFieldLine(lines, i, indent, &tok, rest)
				continue
			}
			p.keptAny = true
			p.keptArrays = p.keptArrays || tok.Array >= 0
			p.refuse(lineno, "E001", "field mixed with list elements", outRetained(trimEndWS(rest), hadBlank), indent)
			i++
			continue
		}
		// An index that selects no instance bound before it: kept the same
		// way, since an instance written above it later would make it bind.
		if at, miss := p.indexMiss(parent, scan.segments); miss {
			if p.pairs != nil && len(p.pairs.wrote) > 0 {
				p.pairs.index = true
			}
			msg := noInstance(&tok, rest, scan.segments, at)
			if _, _, _, raw := lineFence(&tok, rest); raw {
				p.refuse(lineno, "E003", msg, outDropped, indent)
				i = p.skipFieldLine(lines, i, indent, &tok, rest)
				continue
			}
			p.keptAny = true
			p.refuse(lineno, "E003", msg, outRetained(trimEndWS(rest), hadBlank), indent)
			i++
			continue
		}
		// The verbatim value span, kept for reads' Raw (only the plain
		// scalar/inline-array case has a one-line source spelling).
		srcText, haveSrc := "", false
		var v value
		switch {
		case !scan.hasValue:
			// A clean path with no colon is the one defined repair: the
			// obvious intent is that path with an empty value.
			p.err(lineno, "E015", "missing colon; repaired as an empty value")
			v = value{kind: vEmpty}
		case scan.valueText == "":
			v = value{kind: vEmpty}
		default:
			if ch, length, info, ok := fenceOpen(scan.valueText); ok {
				// Same-line fence spelling.
				v, next = p.consumeRaw(lines, i+1, lineno, indent, ch, length, info)
			} else {
				srcText, haveSrc = scan.valueText, true
				v = cellOfTokens(&tok, rest)
			}
		}
		// Record only when the bound node holds exactly this line's value
		// (a merge into an equal-valued node keeps the first line's span;
		// a value dropped after a last-segment selector records nothing).
		var vkey uint64
		if haveSrc {
			vkey = valueHash(&v)
		}
		// A line held open by a kept line keeps its lines as built.
		heldOpen := parent == lazy
		parent = p.openLazy(parent)
		nsegs := len(scan.segments)
		if p.pairs != nil {
			p.pairs.plain = onePlain(&tok)
		}
		if node, ok := p.attachPath(parent, scan.segments, v, lineno, indent); ok {
			if !heldOpen {
				hadBlank = p.giveSetOff(node, nsegs, lineno, indent, hadBlank)
			}
			if haveSrc {
				for i := 0; unitNamed(p.arena[node].name) && i < len(tok.Elements); i++ {
					if m, ok := unitClash(p.arena[node].name, pieceText(&tok.Elements[i], rest)); ok {
						p.diag(Diagnostic{Line: lineno, Severity: SeverityHint, Message: m, Code: "H005"})
						break
					}
				}
			}
			if haveSrc && !p.arena[node].srcSet && valueHash(&p.arena[node].value) == vkey {
				p.arena[node].srcSet = true
				if !srcMatchesDisplay(&p.arena[node].value, srcText) {
					s := srcText
					p.arena[node].src = &s
				}
			}
			// What the node had before this line, for an array line that
			// turns out to have a field under it.
			mark := arrayLine{line: lineno, leads: len(p.arena[node].leading()), note: -1, blank: hadBlank, upto: -1, rec: -1}
			second := p.arena[node].trailing() != ""
			// A re-mention's blank goes on with what it leaves, in
			// adoptFolded().
			again := p.arena[node].line != lineno
			if hadBlank && !again {
				p.arena[node].blankBefore = true
			}
			if next > i+1 {
				p.ends = append(p.ends, [2]int{lineno, next})
			}
			// A kept line before a dotted line sits level with its first
			// segment, so it goes there with the comments before it. Under the
			// last one it would be written deeper and read as a child.
			if nsegs > 1 {
				for k := len(p.pending) - 1; k >= 0; k-- {
					if isField(p.pending[k].text) {
						p.givePending(p.headOf(node, nsegs), indent, k+1, siteLeading)
						break
					}
				}
			}
			if again {
				mark.rec = len(p.folded)
				p.folded = append(p.folded, foldRec{node, lineno, hadBlank})
			}
			p.attachTrivia(node, indent, comment)
			p.stack = append(p.stack, stackEnt{indent: indent, node: node})
			if p.pairs != nil && tok.Array >= 0 {
				p.pairs.lists[node]++
			}
			if tok.Array >= 0 || p.pairs != nil && p.pairs.has(lineno) {
				if second {
					mark.note = len(p.arena[node].leading())
					if mark.note > 0 {
						mark.note--
					}
				}
				p.arrayLines[node] = mark
			}
		}
		i = next
	}
	// Indented tail comments keep their block; only top-level ones orphan.
	// Before the last list closes, which can fold it into an earlier one: its
	// own comments come first there.
	p.hangDeeperPending("", false)
	p.stack = p.stack[:1]
	p.closeList()
	p.late = false
	for _, n := range p.lateTwins {
		// An earlier one of these can have taken it along.
		if len(p.kin) == 0 || p.kin[n].seq >= 0 {
			nd := &p.arena[n]
			p.remapChild(n, mergeHash(nd.name, &nd.value), dispHash(nd.name, &nd.value))
		}
	}
	// Every node, if anything folded. The settle below reads the lines in order.
	for n := range p.kin {
		p.closeHoles(n)
		sortItemLines(&p.arena[n])
	}
	p.emitRepeatedLeafHints()
	// Line order, so a hint found only after the pass (a fold, a repeated
	// leaf) sits with its line. Stable, so two on one line keep the order
	// they were found in. Before the cap entry, which ends the list.
	sort.SliceStable(p.diags, func(i, j int) bool { return p.diags[i].Line < p.diags[j].Line })
	orphans := make([]lead, 0, len(p.pending))
	var chain, held []depthEnt
	for _, pn := range p.pending {
		orphans = append(orphans, lead{text: pn.text, blankBefore: pn.blankBefore, depth: commentDepth(&chain, &held, "", pn.text, pn.indent), line: pn.line})
	}
	p.pending = p.pending[:0]
	// The one entry past the cap: what was not listed, and whether any of it
	// was an error, so a consumer scanning the list for errors still finds
	// one and a Strict load still fails.
	if more := p.unlistedErrors + p.unlistedHints; more > 0 {
		sev := SeverityHint
		if p.unlistedErrors > 0 {
			sev = SeverityError
		}
		p.diags = append(p.diags, Diagnostic{
			Line:     0, // about the list, not a line
			Severity: sev,
			Code:     "E022",
			Message:  fmt.Sprintf("diagnostic cap of %d reached; %d more not listed, %d of them errors", p.maxDiags, more, p.unlistedErrors),
		})
	}
	// The arena was sized to the line count, and comments, blank lines and
	// list elements make no node. The document keeps it, so give back what
	// growing by append would not have left unused.
	if 2*len(p.arena) < cap(p.arena) {
		p.arena = append([]nodeData(nil), p.arena...)
	}
	doc := &Document{arena: p.arena, diags: p.diags, strictness: strictness, orphans: orphans, lost: p.lost, keptOwed: p.keptOwed, kept: p.keptAny, arrays: p.keptArrays, ends: p.ends, dropped: p.dropped, newer: newer}
	blocks := make(map[int]bool, len(p.tails))
	for n := range p.tails {
		blocks[doc.arena[n].parent] = true
	}
	// First, since it moves a blank between 2 fields' comments down, and the ones after it have to put one back there (2026122419225984).
	doc.adoptFolded(p.folded)
	for n := range doc.arena {
		ownRun(&doc.arena[n])
	}
	for n := range blocks {
		setOffTails(doc.arena, n, p.tails)
	}
	// After the fold hands on the later lines' blanks, or a run one of those sets off is filed as the next field's.
	for n := range doc.arena {
		settleBlock(doc.arena, n, 1)
	}
	// After the fold, which can give the first node a blank from a later line
	// and the footer lines read before the ones there.
	settleFirstBlank(doc.arena, &doc.orphans)
	doc.settleKept()
	return doc
}

// ---------------------------------------------------------------------------
// Document: load, diagnostics, formatter
// ---------------------------------------------------------------------------

// Parse parses at Standard strictness. Never fails: bad lines are skipped and
// diagnosed, good values stay readable.
func Parse(text string) *Document {
	return newParser().parse(text, Standard)
}

// ParseWith parses at a chosen strictness. Only Strict can fail (any error
// diagnostic). The Document comes back even then - non-nil alongside the
// error, with the error including it too - so `doc, err :=` callers can
// inspect doc.Diagnostics() without a nil check blowing up.
func ParseWith(text string, strictness Strictness) (*Document, error) {
	return newParser().parse(text, strictness).strictGate()
}

// strictGate is the one place Strict fails a load: any error diagnostic on
// the document an entry point is about to hand back. Every entry point that
// takes a strictness goes through here, so moving from one to another never
// loses the failure (2026100717500012).
func (d *Document) strictGate() (*Document, error) {
	if d.strictness == Strict && d.ErrorCount() > 0 {
		return d, &LoadError{Diagnostics: append([]Diagnostic(nil), d.diags...), Document: d}
	}
	return d, nil
}

// ParseLimited parses with resource caps beside the strictness, for input the
// consumer does not control: a document amplifies to many times its byte size
// in memory, so a size cap alone cannot bound what a load allocates. maxNodes
// stops the parse once a line takes the count past it - one E020 error on the
// first line not parsed, and the unparsed remainder counts as lost so a save
// cannot silently truncate. The count is the nodes built plus the comment
// lines and kept lines held, since each costs about what a node does.
// maxElements refuses any line whose array would hold more elements
// (E021, that line alone is skipped). maxDiags bounds the diagnostics list
// itself - a document of nothing but bad lines costs a diagnostic per line -
// by listing the first that many and ending with one E022 that counts the
// rest; ErrorCount and the Strict gate see that tail as an error whenever an
// unlisted one was. 0 disables a cap, making this ParseWith. The caps are
// parse-time only; the write API is the consumer's own arithmetic. As
// everywhere, the error fires only at Strict, and a cap diagnostic is an
// error, so a capped Strict load fails; at other levels the parsed part stays
// readable. A negative cap panics, as a negative count does in strings.Repeat.
func ParseLimited(text string, strictness Strictness, maxNodes, maxElements, maxDiags int) (*Document, error) {
	mustCount("ParseLimited", "maxNodes", maxNodes)
	mustCount("ParseLimited", "maxElements", maxElements)
	mustCount("ParseLimited", "maxDiags", maxDiags)
	p := newParser()
	p.maxNodes = maxNodes
	p.maxElements = maxElements
	p.maxDiags = maxDiags
	return p.parse(text, strictness).strictGate()
}

// Diagnostics is everything the load recorded (after LoadAndValidate,
// validation findings too).
func (d *Document) Diagnostics() []Diagnostic {
	d.ready()
	// A copy: the reference hands out a borrowed view nobody can append to,
	// and a Go slice sharing the document's backing array would let a
	// caller's append and the document's next one overwrite each other.
	return append([]Diagnostic(nil), d.diags...)
}

// LostCount is how many lines or values parsing dropped that canonical
// output cannot re-emit - bad indentation, an unusable selector, a line past
// the depth cap. Content-malformed lines do NOT count: those are retained as
// trivia and survive a save. Nonzero means a SaveFile would delete
// hand-written content, so SaveFile refuses then (SaveFileLossy overrides),
// and SaveFileKeepLines does when it cannot keep the lines. It also counts
// lines the load kept as written that an edit took and design.md's
// kept-lines table does not let it take.
func (d *Document) LostCount() int {
	d.ready()
	return d.lost + d.keptShortfall()
}

// NewerFormat is whether the text named a newer format than this reader's,
// the one H006 hints at, from a load or a parse, or a merged layer's did.
// Reads work as usual, and so do edits, but every save refuses with
// *SaveTooNew, since it would write the lines by these rules.
func (d *Document) NewerFormat() bool {
	d.ready()
	return d.newer
}

// keptShortfall is the kept lines the document owes and no longer holds. Free
// on a document that never had one.
func (d *Document) keptShortfall() int {
	if d.keptOwed == 0 {
		return 0
	}
	if short := d.keptOwed - d.keptLines(); short > 0 {
		return short
	}
	return 0
}

// keptLines counts kept lines in the live tree and the orphans. From root,
// since a removed node stays in the arena; a stack, since a recursive walk
// overflowed Windows' 1 MB main stack on the deepest legal document.
func (d *Document) keptLines() int {
	n := keptIn(d.orphans)
	stack := []int{root}
	for len(stack) > 0 {
		i := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		n += keptInLists(&d.arena[i])
		stack = append(stack, d.arena[i].children...)
	}
	return n
}

// taken is the kept lines a remove of node takes, by design.md's table:
// every one written inside its block, and the one written as its own line.
// Read from where the lines sit before the edit, so a remove that drops one
// beside its target is caught by the gate rather than allowed.
func (d *Document) taken(node int) int {
	nd := &d.arena[node]
	n := keptIn(nd.inside()) + keptIn(nd.head()) + keptAmong(nd.among())
	if headsBlock(nd) {
		if l := nd.leading(); l[len(l)-1].isKeptLine() {
			n++
		}
	}
	stack := append([]int(nil), nd.children...)
	for len(stack) > 0 {
		i := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		n += keptInLists(&d.arena[i])
		stack = append(stack, d.arena[i].children...)
	}
	return n
}

func keptIn(leads []lead) int {
	n := 0
	for i := range leads {
		if leads[i].isKeptLine() {
			n++
		}
	}
	return n
}

func keptAmong(among []amongLead) int {
	n := 0
	for i := range among {
		if among[i].lead.isKeptLine() {
			n++
		}
	}
	return n
}

// ownComments gives a node's own comments among its leading lines, the ones
// ClearComments takes and Comments reads: those after its last kept line, as a
// remove takes them, up to the kept line written in place of its `name:` line.
// A comment on the far side of a kept line is that line's (2026111021095858).
func ownComments(nd *nodeData) (int, int) {
	lead := nd.leading()
	end := len(lead)
	if headsBlock(nd) {
		end--
	}
	from := 0
	for k := end - 1; k >= 0; k-- {
		if lead[k].isKeptLine() {
			from = k + 1
			break
		}
	}
	return from, end
}

// keptInLists counts kept lines in all of one node's trivia lists.
func keptInLists(nd *nodeData) int {
	return keptIn(nd.leading()) + keptIn(nd.after()) + keptIn(nd.inside()) + keptIn(nd.head()) + keptAmong(nd.among())
}

// restep: a reload starts a comment run at 0 and steps one level at a time
// past the comment or kept field line before it, so a comment left after the
// line it sat under went is pulled back to fit.
func restep(leads []lead) {
	room := 0
	for k := range leads {
		if strings.HasPrefix(leads[k].text, "#") {
			leads[k].depth = minInt(leads[k].depth, room)
			room = leads[k].depth + 1
		} else if isField(leads[k].text) {
			room = leads[k].depth + 1
		}
	}
}

// foldedFrom is the range of lines a load's fold or re-mention gave this
// node from a later line: its leading lines from the first read after its own
// line, but the kept line written in place of its line. ok is false with none
// there.
func foldedFrom(nd *nodeData) (from, end int, ok bool) {
	t := nd.trivia
	if t == nil {
		return 0, 0, false
	}
	from = -1
	for k := range t.leading {
		if t.leading[k].line > nd.line {
			from = k
			break
		}
	}
	if from < 0 {
		return 0, 0, false
	}
	end = len(t.leading)
	if headsBlock(nd) {
		end--
	}
	return from, end, end > from
}

// foldRec is one fold or re-mention at load: the node a later line joined,
// that line, and the blank above it.
type foldRec struct {
	node, line int
	blank      bool
}

// foldMove is what adoptFolded hands on: the parent, the child it goes above
// (past the last, the block's end), the line it was read at, the lines and
// the blank.
type foldMove struct {
	parent, at, line int
	lines            []lead
	blank            bool
}

// placeFolded sets each move's at, which holds the first child it may go
// above, to the child the line goes above: the first at or past that one read
// after the line, or past the last. One sweep per parent from its end,
// keeping only the children no earlier one hides, so a fold far from its
// later instance doesn't walk every sibling between them.
func placeFolded(arena []nodeData, moves []foldMove) {
	order := make([]int, len(moves))
	for m := range order {
		order[m] = m
	}
	sort.Slice(order, func(a, b int) bool {
		x, y := moves[order[a]], moves[order[b]]
		if x.parent != y.parent {
			return x.parent < y.parent
		}
		return x.at > y.at
	})
	// Child places, their lines rising toward the bottom.
	var seen []int
	for k := 0; k < len(order); {
		p := moves[order[k]].parent
		kids := arena[p].children
		seen = seen[:0]
		next := len(kids)
		for ; k < len(order) && moves[order[k]].parent == p; k++ {
			m := order[k]
			for next > moves[m].at {
				next--
				line := arena[kids[next]].line
				for len(seen) > 0 && arena[kids[seen[len(seen)-1]]].line <= line {
					seen = seen[:len(seen)-1]
				}
				seen = append(seen, next)
			}
			line := moves[m].line
			q := sort.Search(len(seen), func(s int) bool { return arena[kids[seen[s]]].line <= line })
			if q == 0 {
				moves[m].at = len(kids)
			} else {
				moves[m].at = seen[q-1]
			}
		}
	}
}

// besideKept is what a remove of this node leaves of its lines, by
// design.md's kept-lines table: the kept lines beside it, with the comments
// that sit with them, and the comments a blank sets off from it below. Above
// it that is everything up to its last kept line, below it everything from its
// first kept line or blank, so a comment written against the node goes with
// it. The kept line written in place of its `name:` line goes too. What goes
// stays on the node, where a fold of two instances still wants it.
// The blank above the node goes on the first line left under it, else it is
// still owed, and the bool says so. owed is a blank from a node just above
// that went too.
func besideKept(nd *nodeData, owed bool) ([]lead, bool) {
	heads := headsBlock(nd)
	blank := owed || nd.blankBefore
	nd.blankBefore = false
	t := nd.trivia
	if t == nil {
		return nil, blank
	}
	left := t.leading
	last := len(left)
	if heads {
		last--
	}
	end := 0
	for k := last - 1; k >= 0; k-- {
		if left[k].isKeptLine() {
			end = k + 1
			break
		}
	}
	// A copy, since the caller appends to what is left.
	t.leading = append([]lead(nil), left[end:]...)
	if len(t.leading) > 0 && t.leading[0].blankBefore {
		blank = true
		t.leading[0].blankBefore = false
	}
	left = left[:end]
	from := len(t.after)
	for k := range t.after {
		if t.after[k].isKeptLine() || t.after[k].blankBefore {
			from = k
			break
		}
	}
	under := len(left)
	left = append(left, t.after[from:]...)
	t.after = t.after[:from]
	if under < len(left) {
		left[under].blankBefore = left[under].blankBefore || blank
		blank = false
	}
	return left, blank
}

// ErrorCount is how many error-severity diagnostics the document has - the
// "did this file have errors?" predicate, so recover-and-continue can't read
// as success by accident. Counts whatever Diagnostics() holds (after
// LoadAndValidate, that includes validation errors).
func (d *Document) ErrorCount() int {
	d.ready()
	n := 0
	for _, dg := range d.diags {
		if dg.Severity == SeverityError {
			n++
		}
	}
	return n
}

// LoadAndValidate is the one-shot load-and-validate: parse at a strictness,
// validate against a schema, and hand back the document with ONE combined
// diagnostics list (parse first, then validation - the order `check --schema`
// prints), so half the errors can't vanish because a caller forgot one of the
// two lists. As ParseWith, only Strict can fail, on any error in that
// combined list, a schema finding included; the document comes back non-nil
// either way. Below Strict, ErrorCount answers "did it fail". An empty schema
// text skips validation entirely, and one that does not load adds a lone
// V099, as Validate does. H001 hints the schema disavows (a declared repeat
// upper bound above 1) are dropped. The schema text is parsed and handed to
// LoadAndValidateWith.
func LoadAndValidate(text, schemaText string, strictness Strictness) (*Document, error) {
	if strings.TrimSpace(schemaText) == "" {
		return newParser().parse(text, strictness).strictGate()
	}
	return LoadAndValidateWith(text, Parse(schemaText), strictness)
}

// LoadAndValidateWith is LoadAndValidate with a schema already parsed, so a
// program that validates on every start parses its schema once. Same combined
// list, same strict rule, same lone V099 for a schema that did not load, and
// the same hints dropped. The schema is always validated against, as Validate
// does; only the text form skips an empty one. ParseWith then Validate is not
// the same: Diagnostics and ErrorCount keep the load's values, the disavowed
// hints stay, and Strict fails only on a load error.
func LoadAndValidateWith(text string, schema *Document, strictness Strictness) (*Document, error) {
	schema.ready()
	doc := newParser().parse(text, strictness)
	// Validate would give the same lone V099; a broken schema disavows no
	// hints either, so nothing is suppressed.
	if fault, ok := schemaLoadFault(schema); ok {
		doc.diags = append(doc.diags, fault)
		return doc.strictGate()
	}
	doc.diags = append(doc.diags, doc.Validate(schema)...)
	doc.diags = SuppressDeclaredRepeats(schema, doc.diags)
	doc.diags = SuppressDeclaredReopens(schema, doc.diags)
	return doc.strictGate()
}

// Strictness is the level the document was loaded at.
func (d *Document) Strictness() Strictness {
	d.ready()
	return d.strictness
}

// writeTabs writes a comment's depth past the place it is emitted at.
func writeTabs(out *strings.Builder, n int) {
	for i := 0; i < n; i++ {
		out.WriteByte('\t')
	}
}

// ToCanonical emits the canonical form: block layout, tabs, insertion order,
// minimal quoting, redundancy collapsed, comments re-emitted as attached
// trivia. Scalar text is never rewritten.
//
// The text names this format: its stamp is rewritten to say so, or StampLine
// is added at the end, as every save does. A document naming a newer format
// keeps its stamp.
func (d *Document) ToCanonical() string {
	d.ready()
	text := d.canonicalText()
	if t, ok := stamped(text); ok {
		return t
	}
	return text
}

// canonicalText is ToCanonical() as the document has it, with no stamp step.
func (d *Document) canonicalText() string {
	e := newEmit(len(d.arena)*24, false)
	d.emitAll(e)
	return e.out.String()
}

// ParseKeepLines is ParseWith, keeping the text for ToTextKeepLines(). The
// document is the same one ParseWith gives; only the save differs.
func ParseKeepLines(text string, strictness Strictness) (*Document, error) {
	doc, err := ParseWith(text, strictness)
	doc.keepSource(text)
	return doc, err
}

func (d *Document) keepSource(text string) {
	if d.canonicalText() == text {
		text = ""
	}
	d.source = &text
}

// LoadFileKeepLines is LoadFileWith, keeping the text for ToTextKeepLines().
func LoadFileKeepLines(path string, level Strictness) (*Document, FileStatus, error) {
	return loadFileGated(path, level, true)
}

// ToTextKeepLines returns the text a save that keeps lines writes, and whether
// it kept them. Each line the edits did not touch is the loaded text's own
// line, byte for byte; a changed value is written into its line; new lines are
// indented the way the lines around them are. The result has to reload as this
// document. When it does not, or the document was not loaded with
// ParseKeepLines or LoadFileKeepLines, or it took a merge, or an edit took a
// kept line it should not have, this is ToCanonical() and false. Its stamp
// names this format, as ToCanonical()'s does, so a kept file without one gets
// StampLine as a new last line. A kept text that ends in a raw block left
// open has nowhere to put one, as in `migrate`, so it goes without. The line
// ends the way new lines do. A document from a newer format (see
// NewerFormat) is a *SaveTooNew with an empty Path, as its save is, since a
// program that writes this text would write its lines by these rules.
func (d *Document) ToTextKeepLines() (string, bool, error) {
	d.ready()
	if d.newer {
		return "", false, &SaveTooNew{}
	}
	if line := d.file.unconverted(); line != 0 {
		return "", false, &SaveOldFormat{Line: line}
	}
	t, kept := d.keepLinesStamped()
	return t, kept, nil
}

// keepLinesStamped is ToTextKeepLines() past its newer-format refusal.
func (d *Document) keepLinesStamped() (string, bool) {
	t, ok := d.keepLinesText()
	if !ok {
		return d.ToCanonical(), false
	}
	src := ""
	if d.source != nil {
		src = *d.source
	}
	if src == "" {
		src = t
	}
	if s, ok := stampedEol(t, majorityEol(src)); ok {
		return s, true
	}
	return t, true
}

// keepLinesText is ToTextKeepLines() with no stamp step, the canonical side
// included.
func (d *Document) keepLinesText() (string, bool) {
	// The reparse check cannot see a kept line gone from both the tree and
	// the text, so falling back leaves it to the lost-count gate.
	if d.source != nil && d.keptShortfall() == 0 {
		if t, ok := keepLines(*d.source, d); ok {
			return t, true
		}
	}
	return d.canonicalText(), false
}

// SaveFileKeepLines is SaveFile with ToTextKeepLines(): true when it kept the
// lines, false when it wrote the canonical form instead. A line the load
// dropped comes back as written when the lines are kept, so this refuses the
// way SaveFile does only when it would write canonical.
func (d *Document) SaveFileKeepLines(path string) (bool, error) {
	d.ready()
	return d.SaveFileWith(path, SaveOptions{KeepLines: true})
}

func (d *Document) emitMarked() *emit {
	e := newEmit(len(d.arena)*24, false)
	e.lines = true
	d.emitAll(e)
	return e
}

// indexRefuses is true when a reload keeps a clean field line with an index
// in its path where the emit model stands, after its resolve found a live
// parent: an index selects none of the instances written before it (E003),
// or one reaches stacked items before the last segment (E001). Lines held
// open since the last binding line are walked first, as the reload opens
// them.
func (d *Document) indexRefuses(e *emit, open int, tail []stackEnt, segs []segment) bool {
	for _, t := range tail {
		if t.node != lazy {
			return false
		}
	}
	node := root
	if open >= 0 {
		if open >= len(e.lv) {
			return false
		}
		node = e.lv[open].node
	}
	// Of the first node's children, only those written so far.
	upto := 0
	if open+1 < len(e.lv) {
		upto = e.lv[open+1].pos + 1
	}
	if open >= 0 {
		if node = d.writtenOpens(node, e.lv[open].pos+1); node != e.lv[open].node {
			upto = -1
		}
	}
	var held []segment
	for _, t := range tail {
		text, ok := "", false
		for k := len(e.lazies) - 1; k >= 0 && !ok; k-- {
			text, ok = e.lazies[k][1], e.lazies[k][0] == t.indent
		}
		if !ok {
			return false
		}
		var tok Tokens
		Tokenize(text, ':', false, RulesCurrent, &tok)
		scan, err := pathOf(&tok, text)
		if err != nil {
			return false
		}
		held = append(held, scan.segments...)
	}
	for _, seg := range held {
		c, ok := d.writtenStep(node, upto, seg)
		if !ok {
			// Opening it creates a field, with no instance under it.
			return true
		}
		node, upto = d.writtenOpens(c, upto), -1
	}
	through := false
	for _, seg := range segs[:len(segs)-1] {
		through = through || byIndex(seg)
	}
	for i, seg := range segs {
		c, ok := d.writtenStep(node, upto, seg)
		among := upto
		upto = -1
		switch {
		case ok && through && i+1 < len(segs) && stacks(&d.arena[c]):
			return true
		case ok:
			node = d.writtenOpens(c, among)
		case byIndex(seg):
			return true
		default:
			// Created, so every index after it selects nothing.
			for _, s := range segs[i+1:] {
				if byIndex(s) {
					return true
				}
			}
			return false
		}
	}
	return false
}

// writtenOpens is the node a field under node binds in on a reload, as the parser's arrayOpens finds it: under a bracket array, the instance of its name with no value among the parent's first upto children (all of them for -1).
func (d *Document) writtenOpens(node, upto int) int {
	nd := &d.arena[node]
	if nd.value.kind != vArray || stacks(nd) {
		return node
	}
	kids := d.arena[nd.parent].children
	if upto >= 0 && upto < len(kids) {
		kids = kids[:upto]
	}
	for _, c := range kids {
		if d.arena[c].value.kind == vEmpty && d.arena[c].name == nd.name {
			return c
		}
	}
	return node
}

// writtenStep is the child a reload's path step selects under cur among its
// first upto children (all of them for -1), as the parser's foundStep does.
func (d *Document) writtenStep(cur, upto int, seg segment) (int, bool) {
	kids := d.arena[cur].children
	if upto >= 0 && upto < len(kids) {
		kids = kids[:upto]
	}
	var nth uint64
	for _, c := range kids {
		nd := &d.arena[c]
		if nd.name != seg.name {
			continue
		}
		switch {
		case seg.sel == nil:
			if nd.value.kind == vEmpty {
				return c, true
			}
		case seg.sel.kind == selByValue:
			if nd.value.kind == vCell && nd.value.els[0].text == seg.sel.value {
				return c, true
			}
		case seg.sel.kind == selByIndex:
			if nth == seg.sel.index {
				return c, true
			}
			nth++
		}
	}
	return 0, false
}

func (d *Document) emitAll(e *emit) {
	// The top of the file, set off from the first field.
	pushLeads(d, e, d.arena[root].head(), 0, root, siteHead, 0)
	d.emitChildren(d.arena[root].children, 0, e)
	// Comments that never found a following line re-emit at the end.
	e.near(root, 0)
	pushLeads(d, e, d.orphans, 0, root, siteOrphans, 0)
}

// settleKept makes a misplaced line kept as written into the comment the
// emitter writes it as, wherever it would now bind as written, so the document
// is the one its saved text reloads as and the next edit comes out the same
// either way. One among a list's elements goes above the list, as a reload
// files a comment there. Runs after a load and after each edit, and only
// while the document holds such a line.
func (d *Document) settleKept() {
	d.settleArrays()
	// A line moved out of a list can leave it written inline, which changes
	// what the lines after it sit under, so go again until nothing moves.
	was := d.kept
	for d.kept && d.settleKeptOnce() {
	}
	if d.kept {
		d.keptSum = d.nearSum()
	}
	// One of those may have been the line under a kept array.
	if was {
		d.settleArrays()
	}
}

// settleArrays: a kept array line stays kept only while it heads a field
// with fields under it (E028). One a merge or an edit leaves anywhere else
// would bind on a reload, so it is written as a comment, the way the settle
// writes a misplaced line that would read differently.
func (d *Document) settleArrays() {
	if !d.arrays {
		return
	}
	if d.settleArraysOnce() {
		d.refileAll()
	}
}

// refileAll files the lines between every 2 children again as a reload files
// them, once the settle wrote kept lines as comments, which a run a blank
// sets off can now take in.
func (d *Document) refileAll() {
	stack := []int{root}
	for len(stack) > 0 {
		n := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		settlePairs(d.arena, n, 0)
		stack = append(stack, d.arena[n].children...)
	}
	settleFirstBlank(d.arena, &d.orphans)
}

// settleArraysOnce is settleArrays, true when it wrote any line as a comment.
func (d *Document) settleArraysOnce() bool {
	anyNew := false
	// Lines a raw body adds once written as comments, each one kept.
	added := 0
	stack := append([]int(nil), d.arena[root].children...)
	for len(stack) > 0 {
		n := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		stack = append(stack, d.arena[n].children...)
		heads := headsBlock(&d.arena[n])
		t := d.arena[n].trivia
		if t == nil {
			continue
		}
		anyNew = settleArrayRun(&t.leading, heads, &added) || anyNew
		// Among a stacked list's items and after them, an array line is kept
		// for where it sits (E001), and a reload keeps it again.
		if stacks(&d.arena[n]) {
			anyNew = settleArrayRun(&t.after, false, &added) || anyNew
			continue
		}
		anyNew = settleArrayRun(&t.inside, false, &added) || anyNew
		anyNew = settleArrayRun(&t.after, false, &added) || anyNew
		among := t.among
		t.among = make([]amongLead, 0, len(among))
		for from := 0; from < len(among); {
			at := among[from].before
			var run []lead
			for ; from < len(among) && among[from].before == at; from++ {
				run = append(run, among[from].lead)
			}
			anyNew = settleArrayRun(&run, false, &added) || anyNew
			for _, l := range run {
				t.among = append(t.among, amongLead{before: at, lead: l})
			}
		}
	}
	anyNew = settleArrayRun(&d.orphans, false, &added) || anyNew
	if d.keptOwed > 0 {
		d.keptOwed += added
	}
	return anyNew
}

// resettleKept runs after an edit. A kept line binds or not by the lines
// between it and the binding line above, so an edit that changed none of the
// nodes those came from cannot move it, and the whole-document emit is
// skipped (20260924d item 2).
func (d *Document) resettleKept() {
	if d.kept && (d.walked || d.nearSum() != d.keptSum) {
		d.settleKept()
	} else {
		d.settleArrays()
	}
}

// nearSum is everything the emit model reads from the nodes in keptNear: each
// one still at its place in its parent's list, its child count, its value's
// form and its comment lines. A kept line's parent chain needs no entry, since
// a binding line resets the model to its own depth.
func (d *Document) nearSum() uint64 {
	h := newFnv()
	addLead := func(l lead) {
		h.dec(l.depth)
		h.dec(len(l.text))
		h.bytes(l.text)
	}
	for _, at := range d.keptNear {
		n := at.node
		nd := &d.arena[n]
		h.dec(n)
		h.dec(len(nd.children))
		if n == root {
			for _, list := range [][]lead{d.orphans, nd.head()} {
				h.dec(len(list))
				for _, l := range list {
					addLead(l)
				}
			}
			continue
		}
		linked := byte(0)
		if nd.parent >= 0 && nd.parent < len(d.arena) {
			if kids := d.arena[nd.parent].children; at.pos < len(kids) && kids[at.pos] == n {
				linked = 1
			}
		}
		h.byte(linked)
		if stacks(nd) {
			h.byte(1)
		} else {
			h.byte(0)
		}
		switch nd.value.kind {
		case vEmpty:
			h.byte(0)
		case vCell:
			h.byte(1)
		case vArray:
			h.byte(3)
			h.dec(len(nd.value.els))
		default:
			h.byte(2)
		}
		t := nd.trivia
		if t == nil {
			h.byte(0)
			continue
		}
		for _, list := range [][]lead{t.leading, t.inside, t.after, t.head} {
			h.dec(len(list))
			for _, l := range list {
				addLead(l)
			}
		}
		h.dec(len(t.among))
		for _, a := range t.among {
			h.dec(a.before)
			addLead(a.lead)
		}
	}
	return h.h
}

func (d *Document) settleKeptOnce() bool {
	e := newEmit(0, true)
	d.emitAll(e)
	d.kept = e.verbatim > 0
	d.walked = e.walked
	d.keptNear = e.keptNear
	var among []fell
	for _, f := range e.fell {
		var list []lead
		switch f.site {
		case siteOrphans:
			list = d.orphans
		case siteAmong:
			among = append(among, f)
			continue
		case siteLeading:
			list = d.arena[f.node].trivia.leading
		case siteInside:
			list = d.arena[f.node].trivia.inside
		case siteHead:
			list = d.arena[f.node].trivia.head
		default:
			list = d.arena[f.node].trivia.after
		}
		list[f.i].text = commented(list[f.i].text)
		list[f.i].depth = f.depth
		list[f.i].kept = true
	}
	for _, f := range e.fell {
		if f.site != siteAmong {
			d.refileAll()
			break
		}
	}
	// Out of each list, then onto the end of the leading lines in order.
	movedAny := len(among) > 0
	var pl places
	for len(among) > 0 {
		f := among[len(among)-1]
		from := len(among) - 1
		for from > 0 && among[from-1].node == f.node {
			from--
		}
		out := among[from:]
		among = among[:from]
		t := d.arena[f.node].trivMut()
		var moved []lead
		stay := t.among[:0]
		for i, a := range t.among {
			if len(out) > 0 && out[0].i == i {
				moved = append(moved, a.lead)
				out = out[1:]
			} else {
				stay = append(stay, a)
			}
		}
		t.among = stay
		depth := 0
		for j := len(t.leading) - 1; j >= 0; j-- {
			if !strings.HasPrefix(t.leading[j].text, " ") && !strings.HasPrefix(t.leading[j].text, "\t") {
				depth = t.leading[j].depth
				break
			}
		}
		for j := range moved {
			l := &moved[j]
			l.text = commented(l.text)
			l.depth = depth
			l.line = 0
			l.kept = true
		}
		// Right above the line, with its blank above them, as a reload files
		// them.
		d.adopt(heir{kind: heirTakes, node: f.node}, moved, false)
		d.refileBy(f.node, &pl)
	}
	// A line moved above the first list in the file is now the first
	// thing written, so its blank goes the way the load's did.
	if movedAny {
		settleFirstBlank(d.arena, &d.orphans)
	}
	return movedAny
}

// emit is canonical text on its way out, with a model of the level stack a
// reload of it will have at this point: the sentinel and one level per tab up
// to open, which the last binding line leaves, then what the lines refused
// since then pushed, and the indent of a kept misplaced line that the lines
// under it are kept with.
type emit struct {
	out  strings.Builder
	open int
	tail []stackEnt
	hold string
	held bool
	// settleKept() only: the lines written as comments, where they sit and at
	// what depth, and how many went out as written. Then the nodes the lines
	// since the last binding line came from, each with its place in its
	// parent's list, and those a kept line was modeled through.
	record   bool
	fell     []fell
	verbatim int
	nearBy   []nearNode
	flushed  int
	keptNear []nearNode
	// Per binding depth, whether that node has a `- ` item written yet, a
	// field line under it, and a value an item cannot join, for a kept line
	// refused only for where it sits, and the node with its place in its
	// parent's list. Then the text of each kept line held open since the
	// last binding line, by its indent, and whether a kept line was asked
	// about the instances written before it.
	lv     []lv
	lazies [][2]string
	walked bool
	// ToTextKeepLines() only: where the lines from each source line start
	// (0 for none), each raw body with the tabs its lines are padded with,
	// and where each value is written on its binding line.
	lines  bool
	marks  [][2]int
	bodies [][3]int
	spans  [][2]int
	// restampLeads() only: where each comment line starts, and its list and
	// place there.
	track bool
	sites []leadSite
}

// leadSite is where a comment line starts in an emit's text, and line i of
// the node's list it came from.
type leadSite struct {
	start int
	node  int
	at    site
	i     int
}

// lv is what an emit wrote under one open binding line.
type lv struct {
	items  bool
	fields bool
	valued bool
	node   int
	pos    int
}

// nearNode is a node an emit passed through and its index in its parent's
// children.
type nearNode struct {
	node int
	pos  int
}

// fell is a kept line written as a comment: its list, its index there and
// the depth it went out at.
type fell struct {
	node  int
	site  site
	i     int
	depth int
}

// site is which trivia list a line sits in.
type site int

const (
	siteLeading site = iota
	siteInside
	siteAfter
	siteAmong
	siteOrphans
	siteHead
)

func newEmit(capacity int, record bool) *emit {
	e := &emit{open: -1, record: record}
	e.out.Grow(capacity)
	return e
}

func (e *emit) mark(line int) {
	if e.lines {
		e.marks = append(e.marks, [2]int{e.out.Len(), line})
	}
}

// span records a value written from at to here, the space before it included.
func (e *emit) span(at int) {
	if e.lines {
		e.spans = append(e.spans, [2]int{at, e.out.Len()})
	}
}

// bound: a binding line at this depth, so the stack is its levels and
// nothing else.
func (e *emit) bound(depth, node, pos int) {
	if len(e.lv) > depth {
		e.lv = e.lv[:depth]
	}
	if len(e.lv) > 0 {
		e.lv[len(e.lv)-1].fields = true
	}
	e.lv = append(e.lv, lv{node: node, pos: pos})
	e.open = depth
	e.tail = e.tail[:0]
	e.lazies = e.lazies[:0]
	e.held = false
	e.nearBy = e.nearBy[:0]
	e.flushed = 0
}

func (e *emit) near(idx, pos int) {
	if e.record {
		e.nearBy = append(e.nearBy, nearNode{node: idx, pos: pos})
	}
}

// resolve runs a line at this indent through the reload's resolveParent():
// the parent it finds, and the model as it leaves it, not yet taken.
func (e *emit) resolve(indent string) (located, int, []stackEnt) {
	levels := e.open + 2
	stack := make([]stackEnt, 0, levels+len(e.tail)+1)
	stack = append(stack, stackEnt{indent: "", node: root})
	for depth := 0; depth < levels-1; depth++ {
		stack = append(stack, stackEnt{indent: strings.Repeat("\t", depth), node: root})
	}
	stack = append(stack, e.tail...)
	found := locateIn(stack, indent)
	c := found.cut
	if c.push {
		if c.hold >= 0 {
			stack = stack[:c.hold]
		}
		stack = append(stack, stackEnt{indent: indent, node: unopened})
	} else {
		stack = stack[:c.to]
	}
	if len(stack) <= levels {
		return found, len(stack) - 2, nil
	}
	return found, e.open, append([]stackEnt(nil), stack[levels:]...)
}

// refused takes a resolve, then the refusal's push: a refused line holds its
// own column unless it already sits there as a skipped line's.
func (e *emit) refused(indent string, open int, tail []stackEnt) {
	e.open = open
	e.tail = tail
	n := len(e.tail)
	if !(n > 0 && e.tail[n-1].indent == indent && e.tail[n-1].node == unopened) {
		e.tail = append(e.tail, stackEnt{indent: indent, node: dead})
	}
}

// placed: a line a reload binds, such as a list element, resolves, then holds
// its column with a live node.
func (e *emit) placed(indent string) {
	_, open, tail := e.resolve(indent)
	e.open = open
	e.tail = append(tail, stackEnt{indent: indent, node: root})
	e.held = false
}

// headsBlock reports a field whose last leading line is one kept for its
// value alone, naming just this field, so that line is written in place of
// the bare `name:` line: a reload opens the field from it the same way. An
// empty block keeps its own line, since nothing would open the field. Only
// what a reload restores counts, so a document and its reload agree.
func headsBlock(node *nodeData) bool {
	return len(node.children) != 0 && openedByKept(node)
}

// openedByKept is headsBlock() but for the children: a field a reload would
// open only from the lines under it, so it goes with the last of them.
func openedByKept(node *nodeData) bool {
	if !node.value.isEmpty() || node.blankBefore || node.trailing() != "" {
		return false
	}
	leads := node.leading()
	if len(leads) == 0 {
		return false
	}
	l := leads[len(leads)-1]
	if l.depth != 0 || strings.HasPrefix(l.text, " ") || strings.HasPrefix(l.text, "\t") || !opensLater(l.text) {
		return false
	}
	var tok Tokens
	Tokenize(l.text, ':', false, RulesCurrent, &tok)
	scan, err := pathOf(&tok, l.text)
	return err == nil && len(scan.segments) == 1 && scan.segments[0].sel == nil && scan.segments[0].name == node.name
}

// commented is a misplaced line's text as the comment it falls back to.
func commented(text string) string {
	return "# " + text[len(leadingWS(text)):]
}

// settleArrayRun comments out each kept array line in a run but one written
// in place of the line of a field with fields under it, the run's last when
// heads says so. Anywhere else no field binds under it on a reload, so it
// would bind itself. What sat under it goes the same way, since a comment
// holds no level. A raw body and fence under a line go as comments one level
// under it, or a reload reads the body as fields; added counts those lines.
// True when it wrote any.
func settleArrayRun(runp *[]lead, heads bool, added *int) bool {
	run := *runp
	settled := false
	// The level of the array line this one is under, or -1.
	under := -1
	// Into a new list from the first body on, since each one put in the middle moved the rest over (2026122220441124).
	var out []lead
	for k := range run {
		l := &run[k]
		var body []lead
		if !strings.HasPrefix(l.text, "#") {
			if l.depth <= under {
				under = -1
			}
			if under < 0 && l.text != "" && isField(l.text) && arrayKept(l.text) && (!heads || k+1 != len(run)) {
				under = l.depth
				settled = true
			}
			if under >= 0 {
				body = commentedBody(*l)
				first, _, _ := strings.Cut(l.text, "\n")
				l.text = commented(first)
				l.kept = true
				*added += len(body)
			}
		}
		if len(body) > 0 && out == nil {
			out = append(make([]lead, 0, len(run)+len(body)), run[:k]...)
		}
		if out != nil {
			out = append(append(out, *l), body...)
		}
	}
	if out != nil {
		*runp = out
	}
	if settled {
		restep(*runp)
	}
	return settled
}

// commentedBody is the raw body and fence a kept line took, as the comments
// they fall back to with it, one level under it, where pushKept writes them.
// A body line keeps its own indent past that level.
func commentedBody(l lead) []lead {
	_, block, ok := strings.Cut(l.text, "\n")
	if !ok {
		return nil
	}
	var out []lead
	for _, b := range strings.Split(block, "\n") {
		b = strings.TrimRightFunc(b, isWsp)
		text := "#"
		if b != "" {
			text = "# " + b
		}
		out = append(out, lead{text: text, depth: l.depth + 1, kept: true})
	}
	return out
}

// arrayKept reports a field line kept only for the lines under it: a whole
// array, and nothing else wrong with it (E028).
func arrayKept(text string) bool {
	if !isField(text) || !isFieldText(text) {
		return false
	}
	var tok Tokens
	Tokenize(text, ':', false, RulesCurrent, &tok)
	if tok.Array < 0 {
		return false
	}
	// One with an index in its path is the emitter's, which asks the
	// instances written before it.
	scan, err := pathOf(&tok, text)
	if err != nil {
		return false
	}
	for _, seg := range scan.segments {
		if byIndex(seg) {
			return false
		}
	}
	return lineFault(&tok, text) == nil
}

// noteText is a path in a note, kept to one line, the way schemaText shows
// one.
func noteText(s string) string {
	return schemaText(s)
}

// keptNaming is the code and message the load gave a kept line that names
// just `name`, at the level of the block it sits in: a field line refused for
// its value alone, which a reload would read as another `name` once fixed by
// hand. A line with a raw body could not be commented out as one line.
func keptNaming(l *lead, name string) (code, msg string, ok bool) {
	if l.depth != 0 || !isFieldText(l.text) || l.text != "" && (l.text[0] == ' ' || l.text[0] == '\t') || strings.Contains(l.text, "\n") {
		return "", "", false
	}
	var tok Tokens
	Tokenize(l.text, ':', false, RulesCurrent, &tok)
	scan, err := pathOf(&tok, l.text)
	if err != nil || len(scan.segments) != 1 {
		return "", "", false
	}
	seg := &scan.segments[0]
	if seg.sel != nil || seg.name != name {
		return "", "", false
	}
	if f := lineFault(&tok, l.text); f != nil && f.opens {
		return f.code, f.msg, true
	}
	return "", "", false
}

// noteLead writes a kept line as a comment, with the note giving why and
// when. It is a plain comment from here on, as a reload reads it.
func noteLead(l *lead, path, code, msg string) {
	// The reason, without the advice after it.
	why, _, _ := strings.Cut(msg, ";")
	l.text = fmt.Sprintf("%s  ## commented out by shcl when setting %s, %s: %s %s",
		commented(l.text), noteText(path), noteStamp(), code, why)
	l.line = 0
	l.kept = false
}

// runUnder is how many lines after leads[k] are written under it: each line
// deeper than it up to the next field line that is not, with the comments and
// misplaced lines among them, since neither ends the lines it holds open.
func runUnder(leads []lead, k int) int {
	depth := leads[k].depth
	last := k
	for i := k + 1; i < len(leads); i++ {
		l := &leads[i]
		// A misplaced line is at depth 0, whatever its own indent.
		if l.depth > depth {
			last = i
		} else if !strings.HasPrefix(l.text, "#") && !strings.HasPrefix(l.text, " ") && !strings.HasPrefix(l.text, "\t") {
			break
		}
	}
	return last - k
}

// noteStamp is the local time to the second, with the zone, for a setter's
// note on a line it commented out. SHCL_TEST_CLOCK stands in for the system
// clock and zone, so tests can pin the text: "YYYY-mm-DD HH:MM:SS
// OFFSET_MINUTES [NAME]".
func noteStamp() string {
	when, offset, name := clockNow()
	return when + " " + zoneLabel(offset, name)
}

// clockNow is the local time, its offset and zone name, or SHCL_TEST_CLOCK's.
func clockNow() (string, int, string) {
	when, offset, name, ok := testClock(os.Getenv("SHCL_TEST_CLOCK"))
	if !ok {
		return localClock()
	}
	return when, offset, name
}

func testClock(spec string) (string, int, string, bool) {
	f := strings.Fields(spec)
	if len(f) != 3 && len(f) != 4 {
		return "", 0, "", false
	}
	offset, err := strconv.ParseInt(f[2], 10, 32)
	if err != nil {
		return "", 0, "", false
	}
	name := ""
	if len(f) == 4 {
		name = f[3]
	}
	return f[0] + " " + f[1], int(offset), name, true
}

// zoneLabel is the zone's short name, such as PDT, or its offset when it has
// none: Windows gives only long names, and some zones a number such as `+03`.
func zoneLabel(offset int, name string) string {
	if name != "" && strings.IndexFunc(name, func(r rune) bool {
		return !(r >= 'A' && r <= 'Z' || r >= 'a' && r <= 'z')
	}) < 0 {
		return name
	}
	sign := '+'
	if offset < 0 {
		sign = '-'
		offset = -offset
	}
	return fmt.Sprintf("UTC%c%02d:%02d", sign, offset/60, offset%60)
}

// localClock is the local time, its offset from UTC in minutes, and the
// zone's short name. Windows names a zone only in full, such as "Pacific
// Daylight Time", so there the label is always the offset.
func localClock() (string, int, string) {
	now := time.Now()
	name, secs := now.Zone()
	if runtime.GOOS == "windows" {
		name = ""
	}
	return now.Format("2006-01-02 15:04:05"), secs / 60, name
}

// pushLeads writes a run of comments and kept lines, base levels deep. A
// misplaced line kept as written (its text has its own indent, a
// comment's never does) goes back as it was only where a reload keeps it
// again, which the model of the reload's stack answers the way the parser
// will: refused for its indent, or under the kept line before it. A merge or
// an edit can leave it where it would bind, and there it is written as a
// comment, which reads the same. node, at and from name the list and the
// index of its first line, for settleKept().
func pushLeads(d *Document, e *emit, leads []lead, base, node int, at site, from int) {
	lastComment := 0
	for i, c := range leads {
		if c.blankBefore && e.out.Len() > 0 {
			e.out.WriteByte('\n')
		}
		// A kept line among list elements is part of the list's run.
		if at != siteAmong {
			e.mark(c.line)
			if e.track {
				e.sites = append(e.sites, leadSite{e.out.Len(), node, at, from + i})
			}
		}
		if strings.HasPrefix(c.text, " ") || strings.HasPrefix(c.text, "\t") {
			indent := leadingWS(c.text)
			found, open, tail := e.resolve(indent)
			under := e.held && len(indent) > len(e.hold) && strings.HasPrefix(indent, e.hold)
			keep := false
			switch {
			case !found.ok:
				keep = strings.Contains(indent, " ")
			case found.parent == dead:
				keep = under
			}
			if keep {
				if !found.ok {
					e.hold, e.held = indent, true
				}
				e.refused(indent, open, tail)
				e.verbatim++
				if e.record {
					e.keptNear = append(e.keptNear, e.nearBy[e.flushed:]...)
					e.flushed = len(e.nearBy)
				}
				e.out.WriteString(c.text)
				e.out.WriteByte('\n')
			} else {
				// Level with the comment or kept field line before it, so the
				// run's nesting reads back the same.
				if e.record {
					e.fell = append(e.fell, fell{node: node, site: at, i: from + i, depth: lastComment})
				}
				writeTabs(&e.out, base+lastComment)
				e.out.WriteString(commented(c.text))
				e.out.WriteByte('\n')
			}
			continue
		}
		pad := base + c.depth
		before := lastComment
		lastComment = c.depth
		if !strings.HasPrefix(c.text, "#") {
			// A kept malformed line resolves and holds its column on a reload,
			// open for the lines under it when only its value was wrong.
			indent := strings.Repeat("\t", pad)
			found, open, tail := e.resolve(indent)
			// One kept only for where it sat reloads kept only as E001 under a
			// list with an item written, or under lines held open on one, and
			// an item only as E008 under a field with a field line written,
			// E011 under one with a value, or E007 at the root. Anywhere else
			// it would bind: a comment then.
			segs, indexed := indexedPath(c.text)
			kind := keptForPlace(c.text)
			if kind == placeNone && indexed {
				kind = placeField
			}
			if kind != placeNone {
				stays := kind == placeItem && found.ok && found.parent == root && open == -1 && len(tail) == 0
				if pad > 0 && len(tail) == 0 && open == pad-1 && pad-1 < len(e.lv) && found.ok && found.parent != dead && found.parent != unopened {
					up := e.lv[pad-1]
					stays = (kind == placeField && up.items) || (kind == placeItem && (up.fields || up.valued))
				}
				if found.ok && found.parent == lazy && open >= 0 && open < len(e.lv) && e.lv[open].items {
					held := true
					for _, t := range tail {
						held = held && t.node == lazy
					}
					stays = stays || held
				}
				// One with an index in its path is kept too where the index
				// selects none of the instances written before it (E003), or
				// reaches stacked items through one (E001).
				if indexed && !stays && found.ok && found.parent != dead && found.parent != unopened {
					stays = d.indexRefuses(e, open, tail, segs)
					e.walked = e.walked || stays
				}
				if !stays && !strings.Contains(c.text, "\n") {
					// A comment nests at most one level past the line before it,
					// or a reload reads it shallower.
					depth := c.depth
					if depth > before+1 {
						depth = before + 1
					}
					lastComment = depth
					if e.record {
						e.fell = append(e.fell, fell{node: node, site: at, i: from + i, depth: depth})
					}
					writeTabs(&e.out, base+depth)
					e.out.WriteString(commented(c.text))
					e.out.WriteByte('\n')
					continue
				}
				e.verbatim++
				if e.record {
					e.keptNear = append(e.keptNear, e.nearBy[e.flushed:]...)
					e.flushed = len(e.nearBy)
				}
			}
			e.held = false
			if found.ok && found.parent != dead && opensLater(c.text) {
				e.open = open
				e.lazies = append(e.lazies, [2]string{indent, c.text})
				e.tail = append(tail, stackEnt{indent: indent, node: lazy})
			} else {
				e.refused(indent, open, tail)
			}
		}
		writeTabs(&e.out, pad)
		pushKept(e, c.text, pad)
	}
}

// pushKept writes a kept line, and the raw body and fence it took, if any,
// which go one level under it, as a field's block does. The body moves with
// its line.
func pushKept(e *emit, text string, pad int) {
	line, block, hasBody := strings.Cut(text, "\n")
	e.out.WriteString(line)
	e.out.WriteByte('\n')
	if !hasBody {
		return
	}
	body := e.out.Len()
	fence := block
	if k := strings.LastIndexByte(block, '\n'); k >= 0 {
		for _, l := range strings.Split(block[:k], "\n") {
			if l != "" {
				writeTabs(&e.out, pad+1)
			}
			e.out.WriteString(l)
			e.out.WriteByte('\n')
		}
		fence = block[k+1:]
	}
	end := e.out.Len()
	writeTabs(&e.out, pad+1)
	e.out.WriteString(fence)
	e.out.WriteByte('\n')
	if e.lines {
		e.bodies = append(e.bodies, [3]int{body, end, pad + 1})
	}
}

// unit is a run of canonical lines from one source line on (0: from none),
// with the blank lines written before it and the spans of its values. As a
// group, line is the first source line of its runs and partFrom..partTo the
// runs.
type unit struct {
	line     int
	start    int
	end      int
	blanks   int
	spanFrom int
	spanTo   int
	partFrom int
	partTo   int
}

func unitsOf(e *emit, text string) []unit {
	var units []unit
	mi, bi, tag, blanks, open := 0, 0, 0, 0, false
	pos := 0
	for pos < len(text) {
		next := lineEnd(text, pos)
		for mi < len(e.marks) && e.marks[mi][0] <= pos {
			tag = e.marks[mi][1]
			mi++
		}
		for bi < len(e.bodies) && e.bodies[bi][1] <= pos {
			bi++
		}
		inBody := bi < len(e.bodies) && e.bodies[bi][0] <= pos
		switch {
		case text[pos] == '\n' && !inBody:
			blanks++
			open = false
		case open && len(units) > 0 && units[len(units)-1].line == tag:
			units[len(units)-1].end = next
		default:
			units = append(units, unit{line: tag, start: pos, end: next, blanks: blanks})
			blanks = 0
			open = true
		}
		pos = next
	}
	si := 0
	for k := range units {
		u := &units[k]
		for si < len(e.spans) && e.spans[si][0] < u.start {
			si++
		}
		from := si
		for si < len(e.spans) && e.spans[si][0] < u.end {
			si++
		}
		u.spanFrom, u.spanTo = from, si
		u.partFrom, u.partTo = k, k+1
	}
	return units
}

// groupUnits: the runs one source line wrote, and every run between them, as
// one group, with a line inside a raw block or a stacked list counted as the
// binding line's. A comment the canonical form writes between a dotted line's
// block and its child sits inside such a group, and the group is kept or
// rewritten whole (20260925b item 2).
func groupUnits(units []unit, owner []int) []unit {
	of := func(u unit) int {
		if u.line < len(owner) {
			return owner[u.line]
		}
		return u.line
	}
	size := len(owner)
	for _, u := range units {
		if u.line+1 > size {
			size = u.line + 1
		}
	}
	last := make([]int, size)
	for i, u := range units {
		last[of(u)] = i
	}
	var groups []unit
	for i := 0; i < len(units); {
		j, line := i, 0
		for k := i; k <= j; k++ {
			if o := of(units[k]); o != 0 {
				j = maxInt(j, last[o])
				if line == 0 || o < line {
					line = o
				}
			}
		}
		groups = append(groups, unit{
			line: line, start: units[i].start, end: units[j].end, blanks: units[i].blanks,
			spanFrom: units[i].spanFrom, spanTo: units[j].spanTo, partFrom: i, partTo: j + 1,
		})
		i = j + 1
	}
	return groups
}

// lineEnd is where the line starting at pos ends, past its newline.
func lineEnd(text string, pos int) int {
	if i := strings.IndexByte(text[pos:], '\n'); i >= 0 {
		return pos + i + 1
	}
	return len(text)
}

// eolOf is the line ending t ends with: CRLF, LF or none.
func eolOf(t string) string {
	if strings.HasSuffix(t, "\r\n") {
		return "\r\n"
	} else if strings.HasSuffix(t, "\n") {
		return "\n"
	}
	return ""
}

func tabs(s string) int {
	n := 0
	for n < len(s) && s[n] == '\t' {
		n++
	}
	return n
}

// indentFor is the indent a new line depth levels down gets: the last one
// written there, or the nearest shallower one plus a level.
func indentFor(indents []*string, depth int, step string) string {
	j := depth
	for j > 0 && (j >= len(indents) || indents[j] == nil) {
		j--
	}
	base := ""
	if j < len(indents) && indents[j] != nil {
		base = *indents[j]
	}
	return base + strings.Repeat(step, depth-j)
}

// setIndent records indent at depth, dropping what was known deeper.
func setIndent(indents []*string, depth int, indent string) []*string {
	for len(indents) < depth+1 {
		indents = append(indents, nil)
	}
	indents = indents[:depth+1]
	indents[depth] = &indent
	return indents
}

// noteIndent: a source line written at depth. One whose indent does not nest
// under the level above it, a dotted path for one, says nothing about the
// levels after it.
func noteIndent(indents []*string, depth int, indent string) []*string {
	fits := false
	if depth == 0 {
		fits = indent == ""
	} else if indent != "" {
		fits = true
		if depth-1 < len(indents) && indents[depth-1] != nil {
			up := *indents[depth-1]
			fits = len(indent) > len(up) && strings.HasPrefix(indent, up)
		}
	}
	if fits {
		return setIndent(indents, depth, indent)
	}
	return indents[:1]
}

// writeRun writes a run the edits wrote, indented the way the lines around it
// are. A raw body keeps its own tabs past the pad, and a kept line its indent.
func writeRun(out *strings.Builder, e *emit, text string, pos, end int, indents []*string, step, eol string) []*string {
	for pos < end {
		next := lineEnd(text, pos)
		line := text[pos : next-1]
		b := sort.Search(len(e.bodies), func(k int) bool { return e.bodies[k][0] > pos })
		if b > 0 && pos < e.bodies[b-1][1] {
			pad := e.bodies[b-1][2]
			if line != "" {
				out.WriteString(indentFor(indents, pad, step))
				out.WriteString(line[pad:])
			}
		} else {
			depth := tabs(line)
			if strings.HasPrefix(line[depth:], " ") {
				out.WriteString(line)
			} else {
				indent := indentFor(indents, depth, step)
				out.WriteString(indent)
				out.WriteString(line[depth:])
				indents = setIndent(indents, depth, indent)
			}
		}
		out.WriteString(eol)
		pos = next
	}
	return indents
}

// authoredHead is a binding line the edits rewrote, with the name written the
// way the source line wrote it. False unless both lines bind one plain name.
func authoredHead(src, canon string) (string, bool) {
	t := trimEndWS(strings.TrimSuffix(src, "\n"))
	ilen := len(leadingWS(t))
	rest := strings.TrimLeftFunc(t[ilen:], isWsp)
	head := len(t) - len(rest)
	c := canon[tabs(canon):]
	var tok Tokens
	var sep [2]int
	for k, text := range []string{rest, c} {
		if !isFieldText(text) {
			return "", false
		}
		Tokenize(text, ':', false, RulesCurrent, &tok)
		if len(tok.Segments) != 1 || tok.Segments[0].Selector != nil || tok.Fault >= 0 || tok.Sep < 0 {
			return "", false
		}
		sep[k] = tok.Sep
	}
	return t[:head+sep[0]+1] + c[sep[1]+1:], true
}

// spliceValue: a run whose only change is its last value, written into the
// source line in place of the old one, so the name, spacing and comment stay
// as they were. False when anything else changed or the line is not a plain
// field.
func spliceValue(line string, was *emit, t0 string, w unit, now *emit, t1 string, u unit) (string, bool) {
	s0, s1 := was.spans[w.spanFrom:w.spanTo], now.spans[u.spanFrom:u.spanTo]
	if len(s0) == 0 || len(s0) != len(s1) {
		return "", false
	}
	p0, p1 := w.start, u.start
	for k := range s0 {
		a, b := s0[k], s1[k]
		if t0[p0:a[0]] != t1[p1:b[0]] || (k+1 < len(s0) && t0[a[0]:a[1]] != t1[b[0]:b[1]]) {
			return "", false
		}
		p0, p1 = a[1], b[1]
	}
	if t0[p0:w.end] != t1[p1:u.end] {
		return "", false
	}
	last := s1[len(s1)-1]
	value := t1[last[0]:last[1]]
	t := trimEndWS(strings.TrimSuffix(line, "\n"))
	tail := line[len(t):]
	ilen := len(leadingWS(t))
	rest := strings.TrimLeftFunc(t[ilen:], isWsp)
	head := len(t) - len(rest)
	if !isFieldText(rest) {
		return "", false
	}
	var tok Tokens
	Tokenize(rest, ':', false, RulesCurrent, &tok)
	colon := tok.Sep
	if colon < 0 {
		return "", false
	}
	scan, err := pathOf(&tok, rest)
	if err != nil || !scan.hasValue {
		return "", false
	}
	a, b := tok.Value[0], tok.Value[1]
	if _, _, _, ok := fenceOpen(rest[a:b]); ok || tok.ArrayFault >= 0 {
		return "", false
	}
	// The blanks after the colon stay as they were when there was a value and
	// still is one; the canonical value comes with one space.
	gap, from := "", b
	if a == b {
		from = colon + 1
	} else if v, ok := strings.CutPrefix(value, " "); ok {
		gap, value = rest[colon+1:a], v
	}
	return t[:head+colon+1] + gap + value + rest[from:] + tail, true
}

// spliceGroup is spliceValue for a group: the runs line up one for one and
// differ in one, the last its source line wrote, so the line's last value is
// its value. The line and its new text.
func spliceGroup(lines []string, was *emit, t0 string, wr []unit, w unit, now *emit, t1 string, ur []unit, u unit) (int, string, bool) {
	a, b := wr[w.partFrom:w.partTo], ur[u.partFrom:u.partTo]
	if len(a) != len(b) {
		return 0, "", false
	}
	hit := -1
	for k := range a {
		x, y := a[k], b[k]
		if x.line != y.line || x.blanks != y.blanks {
			return 0, "", false
		}
		if t0[x.start:x.end] != t1[y.start:y.end] {
			if hit >= 0 {
				return 0, "", false
			}
			hit = k
		}
	}
	if hit < 0 {
		return 0, "", false
	}
	for _, x := range a[hit+1:] {
		if x.line == a[hit].line {
			return 0, "", false
		}
	}
	l := a[hit].line
	if l < 1 || l > len(lines) {
		return 0, "", false
	}
	t, ok := spliceValue(lines[l-1], was, t0, a[hit], now, t1, b[hit])
	return l, t, ok
}

// keepLines is ToTextKeepLines() on a loaded text: the loaded document's
// canonical runs line up with the text by the source line each came from, and
// the edited document's runs that match one exactly take that line's text.
// False when the result would not reload as doc.
func keepLines(src string, doc *Document) (string, bool) {
	bare := false
	if t, ok := keepLinesAs(src, doc, true, &bare); ok || !bare {
		return t, ok
	}
	// Names left out that no later line named again are written.
	return keepLinesAs(src, doc, false, &bare)
}

// headsOnly says whether every line from start to end of canonical out heads a
// block, a name alone or an instance's: the next line not blank sits deeper,
// and it is no comment.
func headsOnly(out string, start, end int) bool {
	depth := func(l string) int { return len(l) - len(strings.TrimLeft(l, "\t")) }
	var own []string
	for _, l := range strings.Split(out[start:end], "\n") {
		if l != "" {
			own = append(own, l)
		}
	}
	// Line by line, since a split of the rest of out for each group is
	// quadratic in the file.
	after, found := "", false
	for rest := out[end:]; rest != ""; {
		l, r, _ := strings.Cut(rest, "\n")
		if l != "" {
			after, found = l, true
			break
		}
		rest = r
	}
	for k, l := range own {
		if strings.HasPrefix(strings.TrimLeft(l, "\t"), "#") {
			return false
		}
		if k+1 < len(own) {
			if depth(own[k+1]) <= depth(l) {
				return false
			}
		} else if !found || depth(after) <= depth(l) {
			return false
		}
	}
	return len(own) > 0
}

// keepLinesAs is keepLines, and with dropBare the names a dotted line opened
// go with the line when what is under them now comes from the next line,
// which names them again. bare says whether any went. A reload that differs,
// as when the names had a comment, has keepLines write them.
func keepLinesAs(src string, doc *Document, dropBare bool, bare *bool) (string, bool) {
	const none = -1
	// A text that was canonical keeps its lines as the canonical form.
	if src == "" {
		return doc.canonicalText(), true
	}
	now := doc.emitMarked()
	nowText := now.out.String()
	p := newParser()
	p.trackDropped = true
	loadedDoc := p.parse(src, doc.strictness)
	loaded := loadedDoc.emitMarked()
	loadedText := loaded.out.String()
	if nowText == loadedText {
		return src, true
	}
	bom, body := "", src
	if strings.HasPrefix(src, "\ufeff") {
		bom, body = "\ufeff", src[len("\ufeff"):]
	}
	var lines []string
	for pos := 0; pos < len(body); {
		next := lineEnd(body, pos)
		lines = append(lines, body[pos:next])
		pos = next
	}
	n := len(lines)
	line := func(l int) string { return lines[l-1] }
	blank := func(l int) bool { return trimWsp(strings.TrimRight(line(l), "\n")) == "" }
	indent := func(l int) string { return leadingWS(line(l)) }
	// The lines each source line stands for: its own, through the end of a raw
	// block or a stacked list. Ranges that overlap, as a list taken up again
	// further down, run together, and each line in a run counts as the run's
	// first line, which stands for the whole run.
	own := make([]int, n+2)
	owner := make([]int, n+2)
	for k := range own {
		own[k], owner[k] = k, k
	}
	for _, e := range loadedDoc.ends {
		if l := e[0]; l <= n {
			own[l] = maxInt(own[l], minInt(e[1], n))
		}
	}
	end := append([]int(nil), own...)
	first, reach := 0, 0
	for k := 1; k <= n; k++ {
		if k <= reach {
			owner[k] = first
		} else {
			first = k
		}
		reach = maxInt(reach, own[k])
		end[first] = reach
	}
	wasRuns, isRuns := unitsOf(loaded, loadedText), unitsOf(now, nowText)
	was, is := groupUnits(wasRuns, owner), groupUnits(isRuns, owner)
	// Each source line's group in the loaded text, and the lines it stands for,
	// through its last run's.
	at := make([]int, n+2)
	for k := range at {
		at[k] = none
	}
	// The group each source line's runs are in, by its first line.
	groupOf := make([]int, n+2)
	for i, g := range was {
		if g.line != 0 && g.line <= n {
			at[g.line] = i
			for _, r := range wasRuns[g.partFrom:g.partTo] {
				if r.line != 0 && r.line <= n {
					end[g.line] = maxInt(end[g.line], end[owner[r.line]])
					groupOf[r.line] = g.line
				}
			}
		}
	}
	var claimed []int
	for l := 1; l <= n; l++ {
		if at[l] != none {
			claimed = append(claimed, l)
		}
	}
	// The first group after each one's lines, for telling two that sat next to
	// each other.
	next := make([]int, n+2)
	for _, l := range claimed {
		k := sort.Search(len(claimed), func(c int) bool { return claimed[c] > end[l] })
		next[l] = n + 1
		if k < len(claimed) {
			next[l] = claimed[k]
		}
	}
	// A line no group stands for, as a repeat the load folded away, goes out
	// only as it was written, between two kept groups or at either end. One
	// that is not blank and is left out makes the save fall back, since every
	// line no edit touched has to come back (20260925c item 1).
	left := make([]bool, n+2)
	for k := 1; k <= n; k++ {
		left[k] = !blank(k)
	}
	for _, l := range claimed {
		for k := l; k <= minInt(end[l], n); k++ {
			left[k] = false
		}
	}
	// A repeat the load folded away goes when the edits took every line under
	// it, and the blank lines above it go along: the field is still written
	// where it first was. A remove writes no line the document did not write
	// before (2026100115323232).
	present := make([]bool, n+2)
	for _, r := range isRuns {
		if r.line != 0 && r.line <= n {
			present[owner[r.line]] = true
		}
	}
	tagged := make([]bool, n+2)
	for _, r := range wasRuns {
		if r.line != 0 && r.line <= n {
			tagged[owner[r.line]] = true
		}
	}
	dropped := make([]bool, n+2)
	for _, k := range loadedDoc.dropped {
		if k <= n {
			dropped[k] = true
		}
	}
	released := make([]bool, n+2)
	for h := n; h >= 1; h-- {
		if !left[h] || dropped[h] {
			continue
		}
		anyUnder, allGone := false, true
		for k := h + 1; k <= n; k++ {
			if blank(k) {
				continue
			}
			// A line in a raw body or a stacked list is under h when the line
			// it belongs to is, whatever its own indent.
			o := owner[k]
			i := indent(k)
			if o == k && !(len(i) > len(indent(h)) && strings.HasPrefix(i, indent(h))) {
				break
			}
			anyUnder = true
			gone := released[k] || (tagged[o] && !present[o])
			if !gone {
				allGone = false
				break
			}
		}
		if anyUnder && allGone {
			left[h] = false
			released[h] = true
		}
	}
	// New lines end the way most of the file's lines do.
	eol := majorityEol(body)
	// One level of the source's indent: the one most blocks use for a line
	// one level in, each block counted once, by its first such line. A tie
	// goes to one tab when that is among them, else to the block first in the
	// file, so one odd block does not set it (2026100115403386). Failing that,
	// the first indented line, a list element or a fence.
	var firsts []int
	for _, u := range wasRuns {
		if u.line != 0 && u.line <= n && tabs(loadedText[u.start:]) == 1 && indent(u.line) != "" {
			firsts = append(firsts, u.line)
		}
	}
	sort.Ints(firsts)
	type stepCount struct {
		step  string
		count int
	}
	var steps []stepCount
	top, block, k := 0, -1, 1
	for _, l := range firsts {
		for ; k <= l; k++ {
			if owner[k] == k && !blank(k) && indent(k) == "" && !strings.HasPrefix(line(k), "#") {
				top = k
			}
		}
		if block == top {
			continue
		}
		block = top
		found := false
		for i := range steps {
			if steps[i].step == indent(l) {
				steps[i].count++
				found = true
				break
			}
		}
		if !found {
			steps = append(steps, stepCount{indent(l), 1})
		}
	}
	most := 0
	for _, sc := range steps {
		most = maxInt(most, sc.count)
	}
	step := ""
	for _, sc := range steps {
		if sc.count == most && sc.step == "\t" {
			step = "\t"
		}
	}
	for _, sc := range steps {
		if step == "" && sc.count == most {
			step = sc.step
		}
	}
	for l := 1; step == "" && l <= n; l++ {
		if !blank(l) {
			step = indent(l)
		}
	}
	if step == "" {
		step = "\t"
	}
	var out strings.Builder
	out.Grow(len(src) + len(nowText)/8)
	out.WriteString(bom)
	breakLine := func() {
		if out.Len() > len(bom) && !strings.HasSuffix(out.String(), "\n") {
			out.WriteString(eol)
		}
	}
	// Which source lines went out as written. Every line the load dropped
	// has to, or the save falls back: a rewritten group can span one, as a
	// stacked list over a refused element (20260926 item 1).
	wrote := make([]bool, n+2)
	// The lines no group stands for that sat right after a kept group, when
	// the group that followed it then does not follow it now. They go out
	// before the next source group, a new line not indented past them, or the
	// end. A new line indented past them goes first, since one written under
	// a dropped line would be dropped with it. A line the load dropped comes
	// back this way.
	flush := func(from, to int) {
		// The blank lines among them stay, up to the last one written.
		last := 0
		for k := minInt(to, n+1) - 1; k >= from; k-- {
			if left[k] {
				last = k
				break
			}
		}
		for k := from; k < to; k++ {
			if left[k] {
				out.WriteString(line(k))
				wrote[k] = true
				left[k] = false
			} else if k < last && blank(k) {
				out.WriteString(line(k))
			}
		}
	}
	indents := []*string{new(string)}
	// The line of the group just written while it is a source one, and the end
	// of the last source group met, kept or not.
	prev, reach := 0, 0
	// The last kept group whose following lines are still to go out.
	owed := 0
	// The first group written, and the source line of names left out, whose
	// place the next group takes.
	lead, gone := 0, 0
	for i, u := range is {
		l := u.line
		known := l != 0 && l <= n && at[l] != none
		took := gone
		gone = 0
		if known {
			// The canonical form writes this above a source line that sat above
			// it: blocks folded together from two places, or a selector's child
			// under an earlier block. Keeping some of the lines would move the
			// others, so the save falls back.
			if l <= reach {
				return "", false
			}
			reach = end[l]
		}
		same := known && loadedText[was[at[l]].start:was[at[l]].end] == nowText[u.start:u.end]
		// An edit that takes a dotted line's last name leaves the names
		// before it with nothing of their own. When the next source line is
		// what is under them now, it names them again, so the names go with
		// the line, from the group it was in: a remove writes no line the
		// document did not write.
		names := 0
		if dropBare && !same && took == 0 && l != 0 && l <= n && headsOnly(nowText, u.start, u.end) {
			names = groupOf[l]
			if names != 0 && (i+1 >= len(is) || is[i+1].line == 0 || is[i+1].line != next[names]) {
				names = 0
			}
		}
		if names != 0 {
			gone = names
			*bare = true
			if lead == i {
				lead = i + 1
			}
			continue
		}
		// The next group stands where the names' line was. The blank lines
		// above that line stay, since the remove handed its blank to the
		// next line.
		atL := l
		if took != 0 {
			atL = took
		}
		skip := func(k int) bool { return took != 0 && k >= took && k <= end[took] }
		splicedAt, spliced, didSplice := 0, "", false
		if known && !same {
			splicedAt, spliced, didSplice = spliceGroup(lines, loaded, loadedText, wasRuns, was[at[l]], now, nowText, isRuns, u)
		}
		kept := same || didSplice
		// The blank lines above a group stay while it has a blank before it.
		// The canonical form can write that blank inside a kept group, as a
		// dotted line's child's, while the source has it above.
		blanksStay := u.blanks > 0
		for _, r := range isRuns[u.partFrom+1 : u.partTo] {
			blanksStay = blanksStay || (kept && r.blanks > 0)
		}
		// Between two groups that stay next to each other, the source's own
		// lines: a repeat the load folded away stays, and so do the blank lines.
		// The same before the first group. Before any other group from the
		// source, its own blank lines.
		breakLine()
		depth := tabs(nowText[u.start:u.end])
		pay := false
		if owed != 0 {
			if known {
				pay = !(kept && prev == owed && next[prev] == atL)
			} else {
				ind := indentFor(indents, depth, step)
				for k := end[owed] + 1; k < next[owed]; k++ {
					if left[k] {
						pay = len(ind) <= len(indent(k)) || !strings.HasPrefix(ind, indent(k))
						break
					}
				}
			}
		}
		if pay {
			flush(end[owed]+1, next[owed])
			breakLine()
			owed = 0
		}
		if known {
			owed = 0
		}
		switch {
		case i == lead:
			if kept && len(claimed) > 0 && claimed[0] == atL {
				for k := 1; k < l; k++ {
					if skip(k) {
						continue
					}
					out.WriteString(line(k))
					wrote[k] = true
					left[k] = false
				}
			}
		case kept && prev != 0 && next[prev] == atL:
			blanks := false
			// A blank line above a source line written here stays with it.
			last := 0
			for k := end[prev] + 1; k < l; k++ {
				if skip(k) {
					continue
				}
				blanks = blanks || blank(k)
				if !blank(k) {
					last = k
				}
			}
			for k := end[prev] + 1; k < l; k++ {
				if skip(k) {
					continue
				}
				if blanksStay || !blank(k) || k < last {
					out.WriteString(line(k))
					wrote[k] = true
					left[k] = false
				}
			}
			// The load made this blank itself, and a load of the kept lines makes it again.
			made := known && was[at[l]].blanks > 0 && at[l] > 0 && was[at[l]-1].line == prev
			if !blanks && !made {
				for k := 0; k < u.blanks; k++ {
					out.WriteString(eol)
				}
			}
		case known && blanksStay && l > 1 && blank(l-1) && !skip(l-1):
			k := l - 1
			for k > 1 && blank(k-1) {
				k--
			}
			for ; k < l; k++ {
				out.WriteString(line(k))
			}
		default:
			for k := 0; k < u.blanks; k++ {
				out.WriteString(eol)
			}
		}
		if kept {
			// A spliced line's value replaces the lines it took, as a stacked
			// list's elements.
			for k := l; k <= end[l]; k++ {
				if didSplice && k == splicedAt {
					out.WriteString(spliced)
					k = own[k]
				} else {
					out.WriteString(line(k))
					wrote[k] = true
				}
			}
			// A line kept as written holds no level's indent.
			if !strings.HasPrefix(nowText[u.start+depth:], " ") {
				indents = noteIndent(indents, depth, indent(wasRuns[was[at[l]].partFrom].line))
			}
			prev = l
			owed = l
		} else {
			// A binding the edits rewrote keeps its line's indent and name.
			from := u.start
			if known && u.partTo-u.partFrom == 1 {
				first := lineEnd(nowText, u.start)
				if t, ok := authoredHead(line(l), nowText[u.start:first-1]); ok {
					out.WriteString(t)
					// A changed line keeps its own line ending.
					ownEol := eolOf(line(l))
					if ownEol == "" {
						ownEol = eol
					}
					out.WriteString(ownEol)
					indents = noteIndent(indents, depth, indent(l))
					from = first
				}
			}
			indents = writeRun(&out, now, nowText, from, u.end, indents, step, eol)
			prev = 0
		}
	}
	if owed != 0 {
		breakLine()
		flush(end[owed]+1, n+1)
	}
	// The blank lines the source ends with stay at the end.
	breakLine()
	tail := 1
	for _, l := range claimed {
		tail = maxInt(tail, end[l]+1)
	}
	allBlank := true
	for k := tail; k <= n; k++ {
		allBlank = allBlank && blank(k)
	}
	if out.Len() > len(bom) && allBlank {
		for k := tail; k <= n; k++ {
			out.WriteString(line(k))
		}
	}
	for _, missed := range left {
		if missed {
			return "", false
		}
	}
	for _, k := range loadedDoc.dropped {
		if !wrote[k] {
			return "", false
		}
	}
	text := out.String()
	// So does a last line with no newline. The line that ends the text now
	// can be one kept with the other line ending.
	if body != "" && !strings.HasSuffix(body, "\n") {
		text = text[:len(text)-len(eolOf(text))]
	}
	// The reload has to be the document, and it may not load with an error the
	// source did not have: a child the edits gave an element list that stayed
	// stacked reads back the same and is E001 (20260925b item 1). A line the
	// load dropped went out as written, and the reload has to drop each one
	// again: one that now binds, even to the same document, reads differently
	// from how the file had it.
	back := newParser().parse(text, doc.strictness)
	if back.lost == loadedDoc.lost && back.canonicalText() == nowText && errorsWithin(back, loadedDoc) {
		return text, true
	}
	return "", false
}

// bannerSpans says where the info block is in leads, from the lone "##"
// above its "This config file format is SHCL." line to the next lone "##",
// and each version line Migrate stamped or stamp outside one, with the note under it, as start
// and end pairs. A block with no closing "##" ends after its last line
// written the block's way. A "##" comment around one stays out of it, even
// written right against it. A mark of "#" finds 2.x's block instead, which
// had no version line. With blocks false a block is left whole, and only a
// Format line or stamp outside one counts.
func bannerSpans(ls []lead, mark string, blocks bool) [][2]int {
	inRun := func(l lead) bool { return strings.HasPrefix(l.text, mark) && !l.blankBefore }
	title := mark + bannerTitle[2:]
	name := mark + bannerName[2:]
	field := mark + "    "
	var spans [][2]int
	prevKept := false
	// Where the run from the last title closes or ends, which holds for the titles in it.
	shut := 0
	for i := 0; i < len(ls); {
		start, end := i, i+1
		switch {
		case ls[i].text == title:
			if shut < end {
				shut = end
			}
			for shut < len(ls) && inRun(ls[shut]) && ls[shut].text != mark {
				shut++
			}
			if shut < len(ls) && inRun(ls[shut]) {
				end = shut + 1
			} else {
				for end < shut && (strings.HasPrefix(ls[end].text, field) || ls[end].text == name) {
					end++
				}
			}
			if !blocks {
				prevKept = true
				i = end
				continue
			}
			if prevKept && !ls[i].blankBefore && ls[i-1].text == mark {
				start = i - 1
			}
		case mark == "##" && (strings.HasPrefix(ls[i].text, FormatLineHead) || strings.HasPrefix(ls[i].text, StampHead)):
			if end < len(ls) && inRun(ls[end]) && ls[end].text == MigratedLine {
				end++
			}
		default:
			prevKept = true
			i++
			continue
		}
		spans = append(spans, [2]int{start, end})
		prevKept = false
		i = end
	}
	return spans
}

// bannerOwn says whether t is a line the info block writes, in mark comments:
// a lone mark, the block's two text lines, one of its named lines, the note
// Migrate writes under the Format line, or a stamp. Any other line in a block
// is the author's.
func bannerOwn(t, mark string) bool {
	r, ok := strings.CutPrefix(t, mark)
	if !ok {
		return false
	}
	if r == "" || r == bannerTitle[2:] || r == bannerName[2:] || t == MigratedLine || strings.HasPrefix(t, StampHead) {
		return true
	}
	if r, ok = strings.CutPrefix(r, "    "); !ok {
		return false
	}
	for _, f := range bannerFields {
		if rest, ok := strings.CutPrefix(r, f); ok && (rest == "" || rest[0] == ' ') {
			return true
		}
	}
	return false
}

// currentFooter gives where the info block starts in leads when it ends them
// and reads as this release writes it, the author's lines in it aside, else
// -1.
func currentFooter(leads []lead) int {
	t := -1
	for k := len(leads) - 1; k >= 0 && t < 0; k-- {
		if leads[k].text == bannerTitle {
			t = k
		}
	}
	if t < 1 || leads[t-1].text != "##" {
		return -1
	}
	for _, l := range leads[t:] {
		if !strings.HasPrefix(l.text, "##") || l.blankBefore {
			return -1
		}
	}
	gen := strings.Split(strings.TrimSuffix(GenBanner, "\n"), "\n")
	k := 0
	for _, l := range leads[t-1:] {
		if !bannerOwn(l.text, "##") {
			continue
		}
		if k == len(gen) || l.text != gen[k] {
			return -1
		}
		k++
	}
	if k != len(gen) {
		return -1
	}
	return t - 1
}

// errorsWithin: each error code d loads with, of loaded with at least as
// often.
func errorsWithin(d, of *Document) bool {
	codes := func(d *Document) []string {
		var c []string
		for _, x := range d.diags {
			if x.Severity == SeverityError {
				c = append(c, x.Code)
			}
		}
		sort.Strings(c)
		return c
	}
	mine, theirs := codes(d), codes(of)
	j := 0
	for _, c := range mine {
		for j < len(theirs) && theirs[j] < c {
			j++
		}
		if j == len(theirs) || theirs[j] != c {
			return false
		}
		j++
	}
	return true
}

// writeTrailing writes an inline comment, canonically two spaces before the `#`.
func writeTrailing(out *strings.Builder, trailing string) {
	if trailing != "" {
		out.WriteString("  ")
		out.WriteString(trailing)
	}
}

// emitChildren emits a sibling run. The parent walk already knows whether an
// earlier same-name sibling is empty (the raw same-line-fence hazard), so one
// seen-empties set here replaces a per-child rescan of the whole run.
func (d *Document) emitChildren(kids []int, depth int, e *emit) {
	empties := map[string]bool{}
	for pos, c := range kids {
		n := &d.arena[c]
		wm := n.value.kind == vRaw && empties[n.name]
		if n.value.isEmpty() {
			empties[n.name] = true
		}
		d.emitNode(c, pos, depth, wm, e)
	}
}

func (d *Document) emitNode(idx, pos, depth int, wouldMerge bool, e *emit) {
	d.emitLine(idx, pos, depth, wouldMerge, e)
	// The comments that open this block, above its first child.
	pushLeads(d, e, d.arena[idx].head(), depth+1, idx, siteHead, 0)
	d.emitChildren(d.arena[idx].children, depth+1, e)
	e.near(idx, pos)
	// Comments this block owns with no child to take them, one deeper.
	pushLeads(d, e, d.arena[idx].inside(), depth+1, idx, siteInside, 0)
	// Comments that hung on this block after its last child.
	pushLeads(d, e, d.arena[idx].after(), depth, idx, siteAfter, 0)
}

func (d *Document) emitLine(idx, pos, depth int, wouldMerge bool, e *emit) {
	node := &d.arena[idx]
	e.near(idx, pos)
	pad := strings.Repeat("\t", depth)
	out := &e.out
	// Same-line fence spelling can't have an inline comment (an unbalanced
	// quote in the info-string could hide the `#` on reparse), so its trailing
	// comment joins the leading lines instead; the flag comes from the parent's
	// walk. Each blank rides its own comment (or the binding line), never as
	// the first output line.
	pushLeads(d, e, node.leading(), depth, idx, siteLeading, 0)
	// The kept line just written opens this block on a reload.
	if headsBlock(node) {
		e.bound(depth, idx, pos)
		e.near(idx, pos)
		return
	}
	if node.blankBefore && out.Len() > 0 {
		out.WriteByte('\n')
	}
	e.mark(node.line)
	if wouldMerge && node.trailing() != "" {
		out.WriteString(pad)
		out.WriteString(node.trailing())
		out.WriteByte('\n')
	}
	out.WriteString(pad)
	out.WriteString(emitName(node.name))
	out.WriteByte(':')
	e.bound(depth, idx, pos)
	e.near(idx, pos)
	if depth < len(e.lv) {
		e.lv[depth].valued = !node.value.isEmpty() && !stacks(node)
	}
	switch {
	case node.value.kind == vEmpty:
		e.span(out.Len())
		writeTrailing(out, node.trailing())
		out.WriteByte('\n')
	case node.value.kind == vArray && stacks(node):
		// Stacked, with the kept lines where they sat.
		writeTrailing(out, node.trailing())
		out.WriteByte('\n')
		among, notes := node.among(), node.notes()
		next := 0
		for i := range node.value.els {
			from := next
			for next < len(among) && among[next].before <= i {
				next++
			}
			for j := from; j < next; j++ {
				pushLeads(d, e, []lead{among[j].lead}, depth+1, idx, siteAmong, j)
			}
			column := pad + "\t"
			out.WriteString(column)
			out.WriteString("- ")
			out.WriteString(emitScalar(&node.value.els[i]))
			for len(notes) > 0 && notes[0].at == i {
				writeTrailing(out, notes[0].text)
				notes = notes[1:]
			}
			out.WriteByte('\n')
			e.placed(column)
			if depth < len(e.lv) {
				e.lv[depth].items = true
			}
		}
		for j := next; j < len(among); j++ {
			pushLeads(d, e, []lead{among[j].lead}, depth+1, idx, siteAmong, j)
		}
	case node.value.kind == vCell:
		at := out.Len()
		out.WriteByte(' ')
		out.WriteString(emitScalar(&node.value.els[0]))
		e.span(at)
		writeTrailing(out, node.trailing())
		out.WriteByte('\n')
	case node.value.kind == vArray:
		at := out.Len()
		out.WriteByte(' ')
		emitArrayInto(out, node.value.els)
		e.span(at)
		writeTrailing(out, node.trailing())
		out.WriteByte('\n')
	default:
		// Child-indent spelling is canonical: bare name line, fenced block one
		// level deeper, verbatim content. Exception: if an earlier same-name
		// sibling is empty, the bare `name:` header would merge into it on
		// reparse and the fence would fill that instance instead - so use the
		// same-line spelling there.
		r := node.value.raw
		if wouldMerge {
			out.WriteByte(' ')
		} else {
			writeTrailing(out, node.trailing())
			out.WriteByte('\n')
		}
		bodyPad := pad + "\t"
		fence := strings.Repeat(string(rune(r.fenceChar)), r.fenceLen)
		if !wouldMerge {
			out.WriteString(bodyPad)
		}
		out.WriteString(emitFenceLine(r))
		out.WriteByte('\n')
		body := out.Len()
		if r.content != "" {
			for _, l := range strings.Split(r.content, "\n") {
				if l != "" {
					out.WriteString(bodyPad)
				}
				out.WriteString(l)
				out.WriteByte('\n')
			}
		}
		end := out.Len()
		out.WriteString(bodyPad)
		out.WriteString(fence)
		out.WriteByte('\n')
		if e.lines {
			e.bodies = append(e.bodies, [3]int{body, end, depth + 1})
		}
	}
}

// escapeName emits a stored (escape-resolved) name in a spelling that reads
// back as the same name: bare when the spelling rule allows it, else quoted
// the way a value is, escapes and all.
func escapeName(name string) string {
	if name != "" && isASCIIAlpha(name[0]) && allBareNameBytes(name) {
		return name
	}
	return quoteText(name)
}

func emitName(name string) string {
	return escapeName(name)
}

// FormatDiagnostic gives one diagnostic the way the CLI prints it on stderr:
// `line N: Error: CODE message`. V090 to V095 count lines in the schema file,
// so theirs reads `schema line N`. The message is this binding's own prose,
// and only the code is the same in all four. With no message the line ends at
// the code.
func FormatDiagnostic(d Diagnostic) string {
	// V096 and V097 are about generation as a whole and V099 a schema that did
	// not load, all line 0, which is no schema line.
	space := "line"
	if strings.HasPrefix(d.Code, "V09") && d.Code != "V096" && d.Code != "V097" && d.Code != "V099" {
		space = "schema line"
	}
	if d.Message == "" {
		return fmt.Sprintf("%s %d: %s: %s", space, d.Line, d.Severity, d.Code)
	}
	return fmt.Sprintf("%s %d: %s: %s %s", space, d.Line, d.Severity, d.Code, d.Message)
}

// QuoteSegment quotes one path segment so it can be spliced into a lookup
// path: a bare name passes through, anything else comes back quoted and
// escaped in the form the path scanner accepts. Splicing user-typed text into
// a path without this is path injection - a dotted name silently reads as
// nesting. Same spelling Paths and the canonical emitter produce.
func QuoteSegment(name string) string {
	return emitName(name)
}

// diagName is a field name for a diagnostic message: put the way the
// emitter would write it, so a name with a line break, a dot or a quote
// cannot pose as something it is not - a raw `a.b` reads exactly like `a`
// nesting `b`, and a raw line break splits one diagnostic across two.
func diagName(name string) string {
	return emitName(name)
}

// diagElement is one element of a value, written for a diagnostic message:
// the emitter's spelling inside `[]`, the only place a message puts one, so a
// value with a line break cannot split one diagnostic across two. A long one
// is cut like any value in a message, with its length after it.
func diagElement(e *element) string {
	total := utf8.RuneCountInString(e.text)
	if total <= diagTextMax {
		return emitElement(e)
	}
	head, tail := cutEnds(e.text, total)
	cut := element{text: head + "..." + tail, mark: e.mark}
	return fmt.Sprintf("%s (%d chars)", emitElement(&cut), total)
}

// diagValue is a value for a diagnostic message. Only a scalar reaches this
// today, from the H001 hint; a raw block has no one-line form worth
// suggesting.
func diagValue(v *value) string {
	if v.kind != vCell {
		return v.display()
	}
	return diagElement(&v.els[0])
}

// diagListMax is how many values a diagnostic lists before it only counts the
// rest. H001 once listed all 400,000 lines of a repeated field on one stderr
// line.
const diagListMax = 3

// diagList is the first few of total values, comma-separated, with ", ..."
// when some are left out. diagMore is the count that goes after.
func diagList(shown []string, total int) string {
	if len(shown) > diagListMax {
		shown = shown[:diagListMax]
	}
	out := strings.Join(shown, ", ")
	if total > diagListMax {
		out += ", ..."
	}
	return out
}

func diagMore(total int) string {
	if total > diagListMax {
		return fmt.Sprintf(" (and %d more)", total-diagListMax)
	}
	return ""
}

// h001Head is the single H001 wording site: the hint builder and the schema
// suppressor both come here, so the suppressor matches the exact head the
// builder emitted - never a re-parse of free prose. (The leaf name cannot
// ride on Diagnostic itself: consumers build Diagnostic literals, so its
// field set is frozen.)
func h001Head(name string) string {
	shown := diagName(name)
	return fmt.Sprintf("'%s' repeats as a bare leaf - did you mean '%s: ", shown, shown)
}

// SuppressDeclaredRepeats drops the H001 hints a schema disavows: a field
// whose declared repeat upper bound is above 1 repeats BY DESIGN (repetition
// is its instance mechanism), so the repeated-bare-leaf hint is structurally a
// false positive there and trains users to ignore hints. Matching is by leaf
// name - the filter consumers were hand-rolling - which errs toward quiet, for
// a hint. Used by `check --schema` and LoadAndValidate; call it wherever doc
// diagnostics and a schema meet. Returns the filtered slice as a fresh
// allocation and never disturbs the input (the reference filters its list in
// place behind &mut; a Go return reads as a copy, so it must behave as one).
func SuppressDeclaredRepeats(schema *Document, diags []Diagnostic) []Diagnostic {
	schema.ready()
	names := disavowedNames(schema, func(c *constraint) bool { return c.repeat != nil && c.repeat[1] > 1 })
	if len(names) == 0 {
		return append([]Diagnostic(nil), diags...)
	}
	heads := make([]string, len(names))
	items := make([]string, len(names))
	for i, n := range names {
		heads[i] = h001Head(n)
		items[i] = h009Item(n)
	}
	// Filter into a fresh slice: the input commonly IS the document's own
	// diagnostics list, so filtering in place would corrupt the caller's data.
	kept := make([]Diagnostic, 0, len(diags))
	for _, d := range diags {
		if d.Code == "H001" {
			drop := false
			for _, h := range heads {
				if strings.HasPrefix(d.Message, h) {
					drop = true
					break
				}
			}
			if drop {
				continue
			}
		}
		if d.Code == "H009" && h009Disavowed(d.Message, items) {
			continue
		}
		kept = append(kept, d)
	}
	return kept
}

// h009Item is the single H009 wording site for one child name, as the hint
// lists it and the suppressor matches it.
func h009Item(name string) string {
	return "'" + diagName(name) + "'"
}

// h009Disavowed says whether every child an H009 message lists, which it
// does first, is one of items. Matched against the builder's own pieces,
// never re-parsed.
func h009Disavowed(message string, items []string) bool {
	rest := message
	for {
		found := ""
		for _, it := range items {
			if strings.HasPrefix(rest, it) {
				found = it
				break
			}
		}
		if found == "" {
			return false
		}
		rest = rest[len(found):]
		r, ok := strings.CutPrefix(rest, ", ")
		if !ok || !strings.HasPrefix(r, "'") {
			return true
		}
		rest = r
	}
}

// fileMtime is path's mtime in Unix seconds, or nil when it can't be read or
// is before 1970, which FindFormat would ignore anyway.
func fileMtime(path string) *int64 {
	fi, err := os.Stat(path)
	if err != nil {
		return nil
	}
	t := fi.ModTime().Unix()
	if t < 0 {
		return nil
	}
	return &t
}

// ReadFile is the file tier's read half on its own: the text of path with
// FileClean, or "" with the status that says why not - FileNotFound, or
// FileUnreadable for everything else (permissions, a directory, bad encoding,
// or a file past maxBytes; 0 is no cap). LoadFile is this plus a parse. A
// consumer that needs the exact bytes it last saw - to tell its own save coming
// back as a change notification from somebody else's edit - or a bound on how
// much it will read before a parse, calls this and parses the text itself. A
// negative maxBytes panics, as ParseLimited's caps do.
func ReadFile(path string, maxBytes int) (string, FileStatus) {
	mustCount("ReadFile", "maxBytes", maxBytes)
	f, err := openToLoad(path)
	if err != nil {
		if os.IsNotExist(err) {
			return "", FileNotFound
		}
		return "", FileUnreadable
	}
	defer f.Close()
	// One byte past the cap is read, so a file exactly at it passes and one
	// over is caught without trusting a length from Stat.
	var r io.Reader = f
	if maxBytes > 0 {
		// Saturating: a cap given as the type maximum must not wrap to a
		// negative limit and read nothing.
		limit := int64(maxBytes)
		if limit < math.MaxInt64 {
			limit++
		}
		r = io.LimitReader(f, limit)
	}
	data, err := io.ReadAll(r)
	if err != nil || (maxBytes > 0 && len(data) > maxBytes) {
		return "", FileUnreadable
	}
	// Reading succeeds on any bytes here, unlike the reference's read-to-string
	// and python's decoding open - so bad encoding needs its own test, or a
	// binary file loads Clean, reads back mangled, and a later save writes the
	// mangled version over the original.
	if !utf8.Valid(data) {
		return "", FileUnreadable
	}
	return string(data), FileClean
}

// SchemaStatus is what ReadNamedSchema found. SchemaNotFound and SchemaEmpty
// are ReadSchemaRef's answers; the rest say why a named schema was not read.
// Every value has the Schema prefix, as WriteStatus's have Write. New values
// go on the end; the other bindings number them in this order.
type SchemaStatus int

const (
	// SchemaGood: the schema's text was read.
	SchemaGood SchemaStatus = iota
	// SchemaNotFound: no line names a schema.
	SchemaNotFound
	// SchemaEmpty: a Schema line with nothing after the word.
	SchemaEmpty
	// SchemaURL: the line names a URL, which is not fetched.
	SchemaURL
	// SchemaNetworkPath: on windows, a path starting with two slashes or
	// backslashes, or with `\??\`, which names a network share or a device.
	SchemaNetworkPath
	// SchemaFileNotFound: nothing at the path.
	SchemaFileNotFound
	// SchemaIsDirectory: the path names a directory.
	SchemaIsDirectory
	// SchemaNotRegular: something at the path that is not a regular file,
	// such as a FIFO or a device.
	SchemaNotRegular
	// SchemaTooLarge: a file over 16 MiB.
	SchemaTooLarge
	// SchemaUnreadable: the file could not be read: no permission, text that
	// is not UTF-8, or another read error.
	SchemaUnreadable
)

// String gives the names the other bindings print, without the prefix.
func (s SchemaStatus) String() string {
	switch s {
	case SchemaGood:
		return "Good"
	case SchemaNotFound:
		return "NotFound"
	case SchemaEmpty:
		return "Empty"
	case SchemaURL:
		return "Url"
	case SchemaNetworkPath:
		return "NetworkPath"
	case SchemaFileNotFound:
		return "FileNotFound"
	case SchemaIsDirectory:
		return "IsDirectory"
	case SchemaNotRegular:
		return "NotRegular"
	case SchemaTooLarge:
		return "TooLarge"
	case SchemaUnreadable:
		return "Unreadable"
	}
	return "SchemaStatus(" + strconv.Itoa(int(s)) + ")"
}

// NamedSchema is what ReadNamedSchema gives back. Text is the schema's text
// when Status is SchemaGood, else empty. Path is where the line points: the
// path resolved from the config file's directory, or the URL or network path
// as written; empty when no line names one. Line is the Schema line's number,
// 0 with none. Message says why nothing was read, naming the path, and is
// empty for SchemaGood, SchemaNotFound and SchemaEmpty.
type NamedSchema struct {
	Status  SchemaStatus
	Text    string
	Path    string
	Line    int
	Message string
}

// schemaLineMax is the most a Schema line's file may hold. A regular file can
// still read without end: the kernel's page map has size 0 and reads as
// hundreds of GiB.
const schemaLineMax = 16 << 20

// ReadNamedSchema is the schema a config file names on its Schema line, read
// the way `check` reads it. text is the config's text and file its path,
// which only says where a relative path starts: the config file's directory,
// or the working directory when file has none, such as "-" for stdin. A URL
// is not fetched, and on windows neither is a network share or a device path.
// Only a regular file is read, and none over 16 MiB, so a line in a file
// someone else wrote cannot make a program wait on a FIFO or read a device
// until memory runs out.
func ReadNamedSchema(text, file string) NamedSchema {
	r := ReadSchemaRef(text)
	out := NamedSchema{Status: SchemaNotFound, Line: r.Line}
	switch r.Status {
	case Good:
	case Empty:
		out.Status = SchemaEmpty
		return out
	default:
		return out
	}
	named := r.Value
	if strings.Contains(named, "://") {
		out.Status = SchemaURL
		out.Message = named + ": a schema named by URL is not fetched"
		out.Path = named
		return out
	}
	// Two separators, or the NT prefix, name a share or a device on windows,
	// and a line in a file someone else wrote must not reach another host.
	isSep := func(c byte) bool { return c == '/' || c == '\\' }
	if runtime.GOOS == "windows" && len(named) >= 2 && ((isSep(named[0]) && isSep(named[1])) || strings.HasPrefix(named, `\??\`)) {
		out.Status = SchemaNetworkPath
		out.Message = named + ": a Schema line can't name a network or device path"
		out.Path = named
		return out
	}
	absolute := named[0] == '/' || (runtime.GOOS == "windows" && (named[0] == '\\' ||
		(len(named) >= 2 && named[1] == ':' && (named[0]|0x20) >= 'a' && (named[0]|0x20) <= 'z')))
	switch start := fileNameStart(file); {
	case absolute:
		out.Path = named
	case start == 0:
		out.Path = "./" + named
	default:
		out.Path = file[:start] + named
	}
	t, status, err := readSchemaFile(out.Path)
	if err != nil {
		out.Status = status
		out.Message = err.Error()
		return out
	}
	out.Status = SchemaGood
	out.Text = t
	return out
}

// openNoWait opens a Schema line's file. The path can turn into a FIFO between
// the stat and the open, and opening a FIFO waits for a writer. So where the
// system has the flag the open does not wait, and the flag comes straight back
// off: only the open waits, and the caller's fstat refuses a FIFO before any
// read.
func openNoWait(path string) (*os.File, error) {
	flag := noWaitFlag()
	if flag == 0 {
		return os.Open(path)
	}
	f, err := os.OpenFile(path, os.O_RDONLY|flag, 0)
	if err != nil {
		return nil, err
	}
	rc, err := f.SyscallConn()
	if err == nil {
		if cerr := rc.Control(func(fd uintptr) { err = setBlocking(syscall.SetNonblock, fd) }); cerr != nil {
			err = cerr
		}
	}
	if err != nil {
		_ = f.Close() // nothing was read, so nothing is lost
		return nil, &os.PathError{Op: "open", Path: path, Err: err}
	}
	return f, nil
}

// noWaitFlag is O_NONBLOCK, written out because js and wasip1 have no
// syscall.O_NONBLOCK and shcl.go has to build alone. 0 means a plain open:
// windows, wasm, plan9, and any system not listed here.
func noWaitFlag() int {
	switch runtime.GOOS {
	case "linux", "android":
		if strings.HasPrefix(runtime.GOARCH, "mips") {
			return 0x80
		}
		return 0x800
	case "solaris", "illumos":
		return 0x80
	case "darwin", "ios", "freebsd", "netbsd", "openbsd", "dragonfly", "aix":
		return 0x4
	}
	return 0
}

// setBlocking clears the flag. syscall.SetNonblock takes an int on POSIX and
// a Handle on windows, and the type parameter is what lets shcl.go build for
// both without a file per platform.
func setBlocking[T ~int | ~uintptr](set func(T, bool) error, fd uintptr) error {
	return set(T(fd), false)
}

// readSchemaFile is ReadNamedSchema's read: only a regular file, and no more
// of it than schemaLineMax.
func readSchemaFile(path string) (string, SchemaStatus, error) {
	if notADiskFile(path) {
		return "", SchemaNotRegular, fmt.Errorf("%s: not a regular file", path)
	}
	failed := func(err error) (SchemaStatus, error) {
		status := SchemaUnreadable
		if errors.Is(err, os.ErrNotExist) {
			status = SchemaFileNotFound
		}
		var pe *os.PathError
		if errors.As(err, &pe) {
			return status, fmt.Errorf("%s: %w", path, pe.Err)
		}
		return status, fmt.Errorf("%s: %w", path, err)
	}
	regular := func(fi os.FileInfo, err error) (SchemaStatus, error) {
		switch {
		case err != nil:
			return failed(err)
		case fi.IsDir():
			return SchemaIsDirectory, fmt.Errorf("%s: Is a directory", path)
		case !fi.Mode().IsRegular():
			return SchemaNotRegular, fmt.Errorf("%s: not a regular file", path)
		}
		return SchemaGood, nil
	}
	// Asked before the open too, since opening a FIFO waits for a writer.
	if status, err := regular(os.Stat(path)); err != nil {
		return "", status, err
	}
	f, err := openNoWait(path)
	if err != nil {
		status, ferr := failed(err)
		return "", status, ferr
	}
	defer f.Close()
	if status, err := regular(f.Stat()); err != nil {
		return "", status, err
	}
	// Fixed reads, since the page map refuses one that is not a multiple of 8.
	// One read past the cap is what tells a file at it from one over it.
	var b []byte
	chunk := make([]byte, 1<<16)
	for {
		n, err := f.Read(chunk)
		b = append(b, chunk[:n]...)
		if len(b) > schemaLineMax {
			return "", SchemaTooLarge, fmt.Errorf("%s: too large for a schema, which can't be over 16 MiB", path)
		}
		if err == io.EOF {
			break
		}
		if err != nil {
			status, ferr := failed(err)
			return "", status, ferr
		}
	}
	if !utf8.Valid(b) {
		return "", SchemaUnreadable, fmt.Errorf("%s: stream did not contain valid UTF-8", path)
	}
	return string(b), SchemaGood, nil
}

// WriteFileAtomic is the file tier's write mechanism (also what the CLI's
// `--write` uses): a temp file in the same dir, then a rename over the
// target, so an interrupted write can never truncate the config it rewrites.
// The data is synced before the rename so a crash cannot publish an empty file.
//
// A rename publishes a new inode, so the target is resolved through symlinks
// first (otherwise a linked-in config gets replaced by a regular file and the
// real one is left stale) and the original's mode is copied onto the temp file
// (otherwise a 600 config comes back at whatever the umask allows). Other hard
// links to the old inode cannot survive a rename and keep the old content.
// A failure is a *WriteError, whose Status says why. The i/o failures wrap
// rather than flatten, so errors.Is still reaches the OS error.
func WriteFileAtomic(file, data string) error {
	return writeFileHow(file, data, expectAny, 0, nil)
}

// writeFileHow is WriteFileAtomic, plus what may be at the path, SaveOptions' Mode, and what the save's changed check went by, when it made one.
func writeFileHow(file, data string, want expect, mode os.FileMode, seen *seenBytes) error {
	if namesADirectory(file) {
		return &WriteError{Status: WriteIsDirectory, Err: fmt.Errorf("%s: is a directory", file)}
	}
	target, terr := resolveTarget(file)
	if terr != nil {
		return writeFailed(terr, "%s: %w", file, terr)
	}
	// As written, since a clean would put the temp beside `nodir/..` rather
	// than in the missing folder the kernel refuses.
	dir := rawDir(target)
	base := filepath.Base(target)
	// At most the first 64 bytes of the name, cut where a character starts, so the
	// temp's own length is fixed. Keeping the whole name put the temp over the
	// filesystem's 255 bytes at a target name in the low 240s - and the exact
	// cut-off moved with the width of the process id, so the same file saved on one
	// machine and failed on another. Bytes, not characters: 64 characters of four
	// bytes each put it back over. A truncated name can collide; the exclusive
	// create and the eight attempts already answer that.
	base = tmpBase(base)
	// Exclusive create: the name is predictable, so anything already sitting
	// there - including a symlink someone else planted - must make this fail
	// rather than be written through. Retry past a stale collision, then give
	// up; refusing to write beats writing somewhere unintended.
	// A file that already exists keeps its own mode, so its temp is born private
	// and the real mode goes on below - the copy is never briefly readable to
	// anyone the original was not. A file that does not exist yet has no mode to
	// preserve, so it takes the one an ordinary create would: 0666 narrowed by
	// the umask, like every other file the user's tools produce, unless the
	// caller gave one.
	existing, existErr := os.Stat(target)
	if want == expectNothing {
		if _, lerr := os.Lstat(target); existErr == nil || lerr == nil || linkAt(file) {
			return &SaveExists{Path: file}
		}
	}
	mode = mode.Perm()
	// Only a regular file is replaced. A rename over a FIFO or a device node
	// swaps it for a regular file at exit 0. Save outcomes in design.md is the
	// rule for what a save does with each thing it can find at the path.
	if existErr == nil && !existing.Mode().IsRegular() {
		if existing.IsDir() {
			return &WriteError{Status: WriteIsDirectory, Err: fmt.Errorf("%s: is a directory", file)}
		}
		return notRegular(file)
	}
	// os.Stat cannot see a reserved name with no device behind it; see
	// notADiskFile.
	if notADiskFile(target) {
		return notRegular(file)
	}
	if want == expectNoFile && existErr == nil {
		return &SaveChanged{Path: file}
	}
	born := os.FileMode(0o600)
	if existErr != nil && mode == 0 {
		born = 0o666
	}
	// Windows: a read-only file cannot be replaced, and a read-only temp cannot
	// be removed after a failure, so the attribute comes off the target for the
	// publish and goes back on the new file after it - the same outcome as
	// POSIX, where the rename never needed the file writable. Hidden and system
	// ride back the same way: ReplaceFile's documented preserve list does not
	// include the basic attributes, and the rename fallback keeps nothing, so
	// a hidden config came back visible.
	readOnly := runtime.GOOS == "windows" && existErr == nil && existing.Mode().Perm()&0o200 == 0
	var carried uint32
	if existErr == nil {
		carried = carriedAttrs(existing)
	}
	var f *os.File
	var tmp string
	var last error
	for attempt := 0; attempt < 8; attempt++ {
		tmp = rawJoin(dir, "."+base+".tmp"+strconv.Itoa(os.Getpid())+"."+strconv.Itoa(attempt))
		from := ""
		if existErr == nil {
			from = target
		}
		h, oerr := createTemp(from, tmp, born)
		if oerr == nil {
			f = h
			break
		}
		last = oerr
	}
	if f == nil {
		return writeFailed(last, "%s: can't create a temporary file: %w", file, osReason(last))
	}
	var err error
	if _, werr := f.WriteString(data); werr != nil {
		err = werr
	} else {
		err = f.Sync()
	}
	// On the handle, so umask cannot narrow it the way it narrows a create
	// mode, and after the data, because a write by anyone but root clears
	// setuid/setgid. Best effort: a filesystem that cannot store the mode is
	// not a reason to fail a write that otherwise succeeded. The whole mode
	// goes, setuid/setgid/sticky included, as an editor's rewrite would keep
	// it.
	if err == nil && existErr == nil && runtime.GOOS != "windows" {
		// The group first, because a chown clears setuid/setgid on most
		// systems. Best effort like the mode: a caller who is not in the old
		// group keeps its own, which is what it had before this. The owner is
		// not copied - see the file tier in spec.md.
		if gid, ok := statGID(existing); ok {
			_ = f.Chown(-1, gid)
		}
		_ = f.Chmod(existing.Mode())
	}
	if err == nil && existErr != nil && mode != 0 && runtime.GOOS != "windows" {
		_ = f.Chmod(mode) // best effort, and the temp was born private
	}
	// The sync above is what forces the data out, so a close error here is the
	// unlikely tail of it - but a write error that only surfaces on close would
	// otherwise publish a truncated temp file over the target.
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		_ = os.Remove(tmp) // the write error is the one to report
		return writeFailed(err, "%s: %w", file, osReason(err))
	}
	// Held until this returns, so past the publish and the attributes after it.
	unlock, lerr := holdSaveLock(target)
	if lerr != nil {
		_ = os.Remove(tmp) // the lock error is the one to report
		return writeFailed(lerr, "%s: %w", file, osReason(lerr))
	}
	defer unlock()
	// The wait for the lock can be long, and the save it waited for put its own text there, so the changed check is made again under the lock.
	if runtime.GOOS == "windows" && seen != nil {
		if _, same := seen.expects(file); !same {
			_ = os.Remove(tmp) // Changed is the one to report
			return &SaveChanged{Path: file}
		}
	}
	if readOnly {
		setReadOnly(target, false)
	}
	// Nothing was at the path when the save started, so nothing that turns up
	// before the publish is written over. A failed replace decides for itself
	// whether the temp file can go, since on windows it may be all that is left.
	publish := publishFile
	if existErr != nil {
		publish = publishNewFile
	}
	rerr := publish(tmp, target)
	if carried != 0 {
		restoreAttrs(target, carried) // whether or not the publish went through
	}
	if readOnly {
		setReadOnly(target, true) // whether or not the publish went through
	}
	if rerr != nil {
		if existErr != nil {
			_ = os.Remove(tmp) // the publish error is the one to report
		}
		if want == expectNothing && errors.Is(rerr, os.ErrExist) {
			return &SaveExists{Path: file}
		}
		if want == expectNoFile && errors.Is(rerr, os.ErrExist) {
			return &SaveChanged{Path: file}
		}
		return writeFailed(rerr, "%s: %w", file, osReason(rerr))
	}
	syncDir(dir)
	return nil
}

func notRegular(file string) *WriteError {
	return &WriteError{Status: WriteNotRegular, Err: fmt.Errorf("%s: not a regular file", file)}
}

// UpgradeErrorKind says why UpgradeFile or WriteBackup wrote nothing, or not
// all of it.
type UpgradeErrorKind int

const (
	// UpgradeNotFound: nothing at the path.
	UpgradeNotFound UpgradeErrorKind = iota
	// UpgradeAmbiguous: the file does not say which rules it was written for,
	// and some of it reads two ways (Upgraded.Ambiguous); from settles it. Or
	// a comma sits inside a backtick, paren, bracket or brace pair, which 2.x
	// split there, and only a look settles that.
	UpgradeAmbiguous
	// UpgradeBackupTaken: something is already at the backup's name. It is
	// never written over.
	UpgradeBackupTaken
	// UpgradeIO: a read or write failed; Err is a *WriteError saying why.
	UpgradeIO
	// UpgradeErrorsLeft: with from, the fresh text would still have an
	// error on the input's Lines, or a line the old format refused opens or
	// closes a raw block it didn't (Upgraded.ErrorsLeft).
	UpgradeErrorsLeft
	// UpgradeBadFrom: From names no format KnownFormat takes
	// (Upgraded.BadFrom).
	UpgradeBadFrom
)

// UpgradeError is the error UpgradeFile and WriteBackup return, so a caller
// can tell the cases apart with errors.As rather than by the message.
type UpgradeError struct {
	Kind UpgradeErrorKind
	// Path is the file for UpgradeNotFound, UpgradeAmbiguous,
	// UpgradeErrorsLeft and UpgradeBadFrom, and the backup's name for
	// UpgradeBackupTaken.
	Path string
	// From is the name given, for UpgradeBadFrom.
	From string
	// Count is Upgraded.Ambiguous, for UpgradeAmbiguous.
	Count int
	// Lines is Upgraded.ErrorsLeft, for UpgradeErrorsLeft.
	Lines []int
	// Err is the failure for UpgradeIO, a *WriteError with the path in its
	// message.
	Err error
}

// Error says what went wrong and that nothing was written over.
func (e *UpgradeError) Error() string {
	switch e.Kind {
	case UpgradeNotFound:
		return e.Path + ": no such file"
	case UpgradeAmbiguous:
		return fmt.Sprintf("%s: %d value(s) read one way under 2.x and another under these rules, and "+
			"the file doesn't say which it was written for, or have a comma inside a backtick, paren, "+
			"bracket or brace pair; nothing written", e.Path, e.Count)
	case UpgradeBackupTaken:
		return e.Path + ": already exists; the original would be kept there, so nothing was written"
	case UpgradeErrorsLeft:
		lines := make([]string, len(e.Lines))
		for i, n := range e.Lines {
			lines[i] = strconv.Itoa(n)
		}
		return fmt.Sprintf("%s: line(s) %s would still have an error once converted from 2.x; nothing written",
			e.Path, strings.Join(lines, ", "))
	case UpgradeBadFrom:
		return fmt.Sprintf("%s: no format has the name %s given as from; nothing written", e.Path, oneLineIn(e.From, "'", "'"))
	}
	return e.Err.Error()
}

// Unwrap gives the i/o failure behind UpgradeIO, for errors.Is.
func (e *UpgradeError) Unwrap() error { return e.Err }

// BackupFileName is the name a config file's backup gets:
// `NAME_backup_YYYYmmDD-HHMMSS_format-vN.EXT`, in local time, with N the
// format the file was written for. The tag goes before the last dot of the
// file name, or on the end when it has none, and a leading dot is part of the
// name. SHCL_TEST_CLOCK stands in for the clock, as in a setter's note. A
// negative format panics, as ParseLimited's caps do.
func BackupFileName(file string, format int) string {
	mustCount("BackupFileName", "format", format)
	when, _, _ := clockNow()
	stamp := strings.Map(func(r rune) rune {
		switch r {
		case '-', ':':
			return -1
		case ' ':
			return '-'
		}
		return r
	}, when)
	tag := "_backup_" + stamp + "_format-v" + strconv.Itoa(format)
	start := fileNameStart(file)
	if dot := strings.LastIndex(file[start:], "."); dot > 0 {
		at := start + dot
		return file[:at] + tag + file[at:]
	}
	return file + tag
}

// mustCount refuses a negative count. Rust and C take these unsigned, so one can't be passed there, and here it was read as a count anyway: a cap of -1 stopped the parse at the first line, and a format of -1 named a backup format-v-1 (2026112812433082). Python raises ValueError for the same.
func mustCount(call, name string, n int) {
	if n < 0 {
		panic(fmt.Sprintf("shcl.%s: %s can't be negative, got %d", call, name, n))
	}
}

// fileNameStart says where the file name starts in a path: after the last
// separator, or on windows after a drive with no separator (`C:cfg.shcl`). A
// backslash is a separator only on windows.
func fileNameStart(file string) int {
	start := strings.LastIndex(file, "/") + 1
	if runtime.GOOS != "windows" {
		return start
	}
	if bs := strings.LastIndex(file, "\\") + 1; bs > start {
		start = bs
	}
	if start == 0 && len(file) >= 2 && file[1] == ':' && (file[0]|0x20) >= 'a' && (file[0]|0x20) <= 'z' {
		start = 2
	}
	return start
}

// WriteBackup keeps text, the bytes last read from file, under
// BackupFileName, before something replaces them. The create is exclusive, so
// an earlier backup or anything else at the name is never written over, and
// the copy is synced before this returns. It is born private, then given the
// original's group and mode (on windows its DACL), so a private config never
// has a readable copy. Returns the backup's name; a failure is an
// *UpgradeError. A file that isn't there is UpgradeNotFound, and a directory or
// a FIFO is UpgradeIO, as from UpgradeFile. A negative format panics.
func WriteBackup(file, text string, format int) (string, error) {
	mustCount("WriteBackup", "format", format)
	name := BackupFileName(file, format)
	if err := checkKeptFile(file); err != nil {
		return "", err
	}
	// NAME: and the system's own message, as the CLI says it. The path error
	// would name the call and the path a second time.
	failed := func(err error) error {
		var pe *os.PathError
		if errors.As(err, &pe) {
			err = pe.Err
		}
		return &UpgradeError{Kind: UpgradeIO, Err: writeFailed(err, "%s: %w", name, err)}
	}
	// On windows the backup is born with the original's DACL, since a new file
	// takes the directory's ACL (createTemp).
	f, err := createTemp(file, name, 0o600)
	if err != nil {
		if errors.Is(err, os.ErrExist) {
			return "", &UpgradeError{Kind: UpgradeBackupTaken, Path: name}
		}
		return "", failed(err)
	}
	_, err = f.WriteString(text)
	// The group first, since a chown clears setuid/setgid. Best effort, the
	// way the save keeps both.
	if fi, serr := os.Stat(file); err == nil && serr == nil && runtime.GOOS != "windows" {
		if gid, ok := statGID(fi); ok {
			_ = f.Chown(-1, gid)
		}
		_ = f.Chmod(fi.Mode())
	}
	if err == nil {
		err = f.Sync()
	}
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		_ = os.Remove(name) // the write error is the one to report
		return "", failed(err)
	}
	return name, nil
}

// checkKeptFile says the file WriteBackup or UpgradeFile keeps is there and
// is a regular file. A FIFO or a device would block the read or be replaced by
// a file, and text passed where the file goes got a backup named after it
// (2026101807501110). Any other failure is left to the read or the create,
// whose path shares every folder with this one.
func checkKeptFile(path string) error {
	fi, err := os.Stat(path)
	switch {
	case err == nil && !fi.Mode().IsRegular():
		st := WriteNotRegular
		if fi.IsDir() {
			st = WriteIsDirectory
		}
		return &UpgradeError{Kind: UpgradeIO, Err: &WriteError{Status: st, Err: fmt.Errorf("%s: not a regular file", path)}}
	case errors.Is(err, os.ErrNotExist):
		return &UpgradeError{Kind: UpgradeNotFound, Path: path}
	}
	return nil
}

// UpgradeFile is Upgrade on a file, for a program to call when it starts,
// before its load. A file that needs it is kept under BackupFileName by
// WriteBackup, then the fresh text replaces it through WriteFileAtomic, so the
// path always holds one or the other. A file Upgrade finds Current is not
// written at all, and also neither is one that changed after it was read,
// that reads two ways, or that ErrorsLeft says would still have an error.
// Opt-in on purpose: a program that keeps its own backups has no need of it.
// On success Backup names the copy when one was made, and Text is what the
// path now holds. A failure is an *UpgradeError.
func UpgradeFile(path, from string, banner bool) (Upgraded, error) {
	if from != "" && !KnownFormat(from) {
		return Upgraded{}, &UpgradeError{Kind: UpgradeBadFrom, Path: path, From: from}
	}
	if err := checkKeptFile(path); err != nil {
		return Upgraded{}, err
	}
	// Not ReadFile, whose one status for every failure would hide the
	// system's reason (2026101514324707).
	data, err := os.ReadFile(path)
	switch {
	case errors.Is(err, os.ErrNotExist):
		return Upgraded{}, &UpgradeError{Kind: UpgradeNotFound, Path: path}
	case err != nil:
		return Upgraded{}, &UpgradeError{Kind: UpgradeIO, Err: writeFailed(err, "%s: %w", path, osReason(err))}
	case !utf8.Valid(data):
		return Upgraded{}, &UpgradeError{Kind: UpgradeIO, Err: &WriteError{Status: WriteUnreadable, Err: fmt.Errorf("%s: can't be read as UTF-8 text", path)}}
	}
	text := string(data)
	up := UpgradeDated(text, fileMtime(path), from, banner)
	if up.Current {
		return up, nil
	}
	if up.Ambiguous != 0 {
		return Upgraded{}, &UpgradeError{Kind: UpgradeAmbiguous, Path: path, Count: up.Ambiguous}
	}
	if len(up.ErrorsLeft) != 0 {
		return Upgraded{}, &UpgradeError{Kind: UpgradeErrorsLeft, Path: path, Lines: up.ErrorsLeft}
	}
	same := func() bool {
		now, regular, rerr := readRegular(path)
		return rerr == nil && regular && string(now) == text
	}
	if !same() {
		return Upgraded{}, &UpgradeError{Kind: UpgradeIO, Err: &WriteError{Status: WriteOther, Err: fmt.Errorf("%s: changed since it was read; nothing written", path)}}
	}
	if up.Backup, err = WriteBackup(path, text, up.Format); err != nil {
		return Upgraded{}, err
	}
	if werr := WriteFileAtomic(path, up.Text); werr != nil {
		// With the original still in place the backup would only stand in the
		// way of the next run. A replace that fails part way on windows can
		// leave nothing at the path, and then the backup is all there is.
		if same() {
			_ = os.Remove(up.Backup)
			return Upgraded{}, &UpgradeError{Kind: UpgradeIO, Err: werr}
		}
		return Upgraded{}, &UpgradeError{Kind: UpgradeIO, Err: &WriteError{Status: writeStatusOf(werr), Err: fmt.Errorf("%w; the original is %s", werr, up.Backup)}}
	}
	return up, nil
}

// namesADirectory reports a path that names a directory rather than a file: it
// ends in a separator, or its last component is `.` or `..`. The OS refuses to
// open such a path as a regular file, but a path cleanup drops the trailing
// separator first, so a save through `f/.` used to rewrite `f`.
func namesADirectory(file string) bool {
	if file == "" {
		return false
	}
	sep := func(c byte) bool { return c == '/' || (runtime.GOOS == "windows" && c == '\\') }
	if sep(file[len(file)-1]) {
		return true
	}
	i := len(file)
	for i > 0 && !sep(file[i-1]) {
		i--
	}
	last := file[i:]
	return last == "." || last == ".."
}

// linkAt reports a link at the path as given, which a create-only save
// refuses. The resolve follows a link to nowhere and finds nothing where it
// points (2026110312163207, and on Windows 2026110408432594).
func linkAt(file string) bool {
	fi, err := os.Lstat(file)
	return err == nil && fi.Mode()&os.ModeSymlink != 0
}

// resolveTarget is the path a save actually rewrites. A symlink is followed so
// the write goes through it; EvalSymlinks does that but needs the target to
// exist, so a dangling link is walked by hand and the file is created where it
// points. A path that is no link at all is a plain create at the path as given.
// A link cycle is an error: silently creating a regular file in its place
// would be the exact replacement the symlink walk exists to avoid.
// EvalSymlinks only when the path as given is there: it folds `.` and `..` as text, and Windows doesn't in a `\\?\` path, so the changed check found nothing where the write found a file and wrote over it (2026120813202613). It turns an empty path into `.` too (2026120812405958).
func resolveTarget(file string) (string, error) {
	if _, serr := os.Stat(file); serr == nil {
		if p, err := filepath.EvalSymlinks(file); err == nil {
			return p, nil
		}
	}
	p := file
	for hop := 0; hop < 40; hop++ {
		next, err := os.Readlink(p)
		if err != nil {
			break
		}
		// A link whose text ends in a separator, `.` or `..` can only reach a
		// directory, and the kernel refuses to create a file through it.
		if namesADirectory(next) {
			return "", &WriteError{Status: WriteIsDirectory, Err: errors.New("is a directory")}
		}
		if filepath.IsAbs(next) {
			p = next
		} else {
			p = rawJoin(rawDir(p), next)
		}
	}
	if _, err := os.Readlink(p); err == nil {
		return "", errors.New("too many levels of symbolic links")
	}
	return p, nil
}

// rawDir is the directory half of p as written. filepath.Dir cleans it, and a
// clean cancels `lnk/..` as text where the kernel follows lnk first, so a link
// holding `..` reached through a linked directory was created somewhere else.
func rawDir(p string) string {
	vol := filepath.VolumeName(p)
	i := len(p)
	for i > len(vol) && !os.IsPathSeparator(p[i-1]) {
		i--
	}
	switch {
	case i == len(vol) && vol == "":
		return "."
	case i == len(vol):
		return vol
	case i == len(vol)+1:
		return p[:i] // the root keeps its separator
	}
	return p[:i-1]
}

// rawJoin is name in dir, as written, with no clean. A bare drive such as `C:` is that drive's current folder, so a separator after it would put name in the drive's root instead (2026112818302349).
func rawJoin(dir, name string) string {
	if os.IsPathSeparator(dir[len(dir)-1]) || (len(dir) == 2 && dir[1] == ':' && filepath.VolumeName(dir) == dir) {
		return dir + name
	}
	return dir + string(filepath.Separator) + name
}

// statGID reads the group off a stat result. syscall.Stat_t does not exist on
// windows, and this file has to compile there, so the field is read through
// reflect rather than splitting the file per platform.
func statGID(fi os.FileInfo) (int, bool) {
	v := reflect.ValueOf(fi.Sys())
	if v.Kind() == reflect.Ptr {
		if v.IsNil() {
			return 0, false
		}
		v = v.Elem()
	}
	if v.Kind() != reflect.Struct {
		return 0, false
	}
	g := v.FieldByName("Gid")
	if !g.IsValid() || !g.CanUint() {
		return 0, false
	}
	return int(g.Uint()), true
}

// setReadOnly toggles the windows read-only attribute, which is all Chmod
// controls there.
func setReadOnly(path string, on bool) {
	if m, err := os.Stat(path); err == nil {
		mode := m.Mode().Perm() | 0o200
		if on {
			mode &^= 0o222
		}
		// Best effort, like the mode on POSIX. The caller has nothing better to
		// do with a file whose attribute will not move.
		_ = os.Chmod(path, mode)
	}
}

func tmpBase(name string) string {
	if len(name) <= tmpNameBytes {
		return name
	}
	cut := tmpNameBytes
	for cut > 0 && !utf8.RuneStart(name[cut]) {
		cut--
	}
	return name[:cut]
}

// holdSaveLock keeps another save from publishing target until the func it gives is called, and openToLoad opens a file to load. Only windows needs either: its replace has the file out of its path for a moment, where a rename never does (shcl_windows.go).
var holdSaveLock = func(string) (func(), error) { return func() {}, nil }

var openToLoad = os.Open

// publishFile moves the finished temp file over the target. Rename is atomic
// within a filesystem, which is all POSIX needs. The windows build swaps this
// out for one that goes through ReplaceFile (shcl_windows.go): a rename there
// publishes a brand-new file and leaves the destination's ACLs, attributes and
// named streams behind.
//
// A hook rather than a build-tagged pair so that this file still compiles and
// works on its own - the drop-in story is the whole point of the single file,
// and a tree that took the module gets the better windows publish anyway.
//
// A failure removes the temp file, except where nothing is left at the target.
var publishFile = func(tmp, target string) error {
	err := os.Rename(tmp, target)
	if err != nil {
		_ = os.Remove(tmp) // the rename error is the one to report
	}
	return err
}

// publishNewFile is the publish for a save that found nothing at the path, which
// must not replace a file that turned up since. A hard link fails on anything at
// the target, so the check and the publish are one step, and the temp name comes
// off after. The save has gone through by then, so a temp name that will not
// come off is left rather than failing it. A filesystem with no hard links gets
// a check and a rename, which leaves only that short gap. The windows build
// moves without the replace flag instead.
var publishNewFile = func(tmp, target string) error {
	lerr := os.Link(tmp, target)
	if lerr == nil {
		_ = os.Remove(tmp)
		return nil
	}
	if errors.Is(lerr, os.ErrExist) {
		return os.ErrExist
	}
	// Any other answer from the look isn't a free name, so no rename.
	if _, serr := os.Lstat(target); serr == nil {
		return os.ErrExist
	} else if !errors.Is(serr, os.ErrNotExist) {
		return serr
	}
	return os.Rename(tmp, target)
}

// carriedAttrs is the attribute bits a publish will not keep by itself
// - hidden and system on windows, nothing anywhere else - and restoreAttrs
// turns them back on afterwards. Hooks for the same reason publishFile is.
var carriedAttrs = func(os.FileInfo) uint32 { return 0 }

var restoreAttrs = func(string, uint32) {}

// createTemp is the exclusive create of a save's temp file. The windows build
// swaps in one that gives the temp the DACL of the file at from
// (shcl_windows.go).
var createTemp = func(_, tmp string, perm os.FileMode) (*os.File, error) {
	return os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_EXCL, perm)
}

// notADiskFile says whether something is at the path and is not a disk file: a
// windows device name. POSIX has no such thing at a path, so the default answers
// false and the windows build swaps this out. os.Stat already reports a device
// it can open, which covers CON and NUL, but a reserved name with no device
// behind it - COM1 on a box with no serial port - is not there to stat, and a
// save must still refuse it rather than leave the answer to the publish.
var notADiskFile = func(string) bool { return false }

// syncDir fsyncs the directory a save published into. The Sync on the file only
// covered the file; the rename is a directory change, so without this a power
// cut right after a save can lose the publish and leave the old content. Best
// effort - windows has no directory fsync, and a filesystem that refuses one is
// not a reason to fail a write that already succeeded.
func syncDir(dir string) {
	if d, derr := os.Open(dir); derr == nil {
		_ = d.Sync()
		_ = d.Close()
	}
}

// FileStatus is what LoadFile found: the four cases a consumer's own load
// path otherwise confuses. FileClean and FileHadErrors both have a usable
// document; FileNotFound and FileUnreadable come back with an empty one.
type FileStatus int

const (
	FileClean     FileStatus = iota // read and parsed, no error diagnostics (hints allowed)
	FileHadErrors                   // read and parsed, but error diagnostics are present
	FileNotFound                    // no file at the path
	// exists but could not be read (permissions, a directory, bad encoding,
	// past a ReadFile cap)
	FileUnreadable
)

// String names the file status, so logging one reads as a case rather than a
// number.
func (s FileStatus) String() string {
	switch s {
	case FileClean:
		return "Clean"
	case FileHadErrors:
		return "HadErrors"
	case FileNotFound:
		return "NotFound"
	case FileUnreadable:
		return "Unreadable"
	}
	return "Clean"
}

// LoadFile is the file tier's load half: read and parse path at Standard.
// Never fails - the document always comes back usable (empty when the file
// could not be read), and the status separates the four cases consumers
// otherwise confuse: absent, present-but-unreadable, parsed with errors,
// clean.
func LoadFile(path string) (*Document, FileStatus) {
	return loadFileAny(path, Standard, false, false, "")
}

// LoadFileWith is LoadFile at a chosen strictness. As ParseWith, only Strict
// can fail: a file that read and parsed with an error diagnostic gives a
// *LoadError beside the recover-and-continue document and FileHadErrors. A
// file that could not be read has no diagnostics, so it gives its status and
// a nil error at every level.
func LoadFileWith(path string, level Strictness) (*Document, FileStatus, error) {
	return loadFileGated(path, level, false)
}

// LoadOptions is how LoadFileOpts loads. The zero value is LoadFileWith.
// The level is its own argument, since it is the one choice every load makes,
// and a zero Strictness is Loose.
type LoadOptions struct {
	// KeepLines keeps the text for ToTextKeepLines, as LoadFileKeepLines
	// does. With Migrate, the text kept is the migrated one.
	KeepLines bool
	// Migrate parses the file converted to this format, from the format its
	// text and mtime give, rather than the file itself. Only the document changes: the file is not written, and a
	// save checks the path against the bytes the load read, so a save over
	// the file gets every check a plain load's does.
	Migrate bool
	// From is the format the file was written in, by a name in FormatNames
	// or a major alone, as Upgrade's from. It overrides the file's stamp and
	// what FindFormat reads off it. "" is none. Ignored without Migrate. A
	// name KnownFormat refuses converts nothing: the file is read as it is,
	// with an E030 at line 0.
	From string
}

// LoadFileOpts is LoadFileWith, as the options describe. With Migrate, the
// document is the file converted to this format in memory, for a program
// whose files may be older: FindFormat works out its format from its text and
// its mtime, and it goes through one step per format from there, as the
// format versions design doc's Reading and converting says. Its save goes
// through every check a save of a plain load does, over the file it read. The
// lines a step counts in Lost count in LostCount, so a save that would write
// them canonical refuses as for any lost line. A file naming a newer format is
// parsed as it is, so its save is *SaveTooNew.
func LoadFileOpts(path string, level Strictness, opts LoadOptions) (*Document, FileStatus, error) {
	doc, st := loadFileAny(path, level, opts.KeepLines, opts.Migrate, opts.From)
	_, err := doc.strictGate()
	return doc, st, err
}

func loadFileGated(path string, level Strictness, keep bool) (*Document, FileStatus, error) {
	doc, st := loadFileAny(path, level, keep, false, "")
	_, err := doc.strictGate()
	return doc, st, err
}

// kept2Ways gives each line an E031 error, kept as typed since it reads 2 ways, and counts each lost.
func (d *Document) kept2Ways(apart []int) {
	// Counted here rather than in the funnel, since these lines come from the upgrade with the same from, after the parse.
	d.lost += len(apart)
	if len(apart) == 0 {
		return
	}
	// One merge, each after the diagnostics on its line, since an insert per line went quadratic on a file with many (2026121611225671).
	sort.Ints(apart)
	merged := make([]Diagnostic, 0, len(d.diags)+len(apart))
	j := 0
	for _, dg := range d.diags {
		for ; j < len(apart) && apart[j] < dg.Line; j++ {
			merged = append(merged, Diagnostic{Line: apart[j], Severity: SeverityError, Message: reads2Ways, Code: "E031"})
		}
		merged = append(merged, dg)
	}
	for ; j < len(apart); j++ {
		merged = append(merged, Diagnostic{Line: apart[j], Severity: SeverityError, Message: reads2Ways, Code: "E031"})
	}
	d.diags = merged
}

// loadFileAny parses the migrated text when migrate is set.
func loadFileAny(path string, level Strictness, keep, migrate bool, from string) (*Document, FileStatus) {
	text, st := ReadFile(path, 0)
	if st != FileClean {
		doc := newParser().parse("", level)
		// A file that could not be read gives a save nothing to compare, so
		// its bytes are as unread as a parsed document's.
		return doc, st
	}
	parsed, mig := text, Migration{}
	mtime := fileMtime(path)
	// A name no format has converts nothing, and the load says so, as a
	// schema that doesn't load is a V099 at line 0.
	badFrom := migrate && from != "" && !KnownFormat(from)
	if migrate && !badFrom {
		// from names the format, whatever the stamp and the mtime say.
		format, ok, told := fromFormat(text, mtime, from)
		if !told {
			format, ok = FindFormat(text, mtime)
		}
		mig = convert(text, from, format, ok, told)
		parsed = mig.Text
	}
	doc := newParser().parse(parsed, level)
	// migrate's count, summed as a merge sums a layer's. Its lines are gone
	// before the parse sees the text, so the funnel never meets them.
	doc.lost += mig.Lost
	// A piece that reads 2 ways stays as typed, which the upgrade refuses over, so each line is lost and said (2026120219214186).
	if migrate && !badFrom && mig.Ambiguous > 0 {
		var apart []int
		upgradeAt(text, mtime, from, false, &apart)
		doc.kept2Ways(apart)
	}
	// A stamp naming this major keeps an older from from the conversion, where the upgrade with it takes the file as that format, so each line it would rewrite is kept as typed, said and lost (2026120116172612).
	if migrate && !badFrom {
		doc.kept2Ways(keptByStamp(text, mtime, from))
	}
	if badFrom {
		msg := "no format has the name " + oneLineIn(from, "'", "'") + " given as from, so the file was read as it is"
		doc.diags = append([]Diagnostic{{Line: 0, Severity: SeverityError, Message: msg, Code: "E030"}}, doc.diags...)
	}
	if keep {
		doc.keepSource(parsed)
	}
	// The file's own bytes, so a save over it is no change.
	doc.file = &seenBytes{read: &text, mtime: mtime, migrated: migrate && !badFrom, migrateFrom: from}
	if doc.ErrorCount() > 0 {
		return doc, FileHadErrors
	}
	return doc, FileClean
}

// SaveRefused is the error SaveFile returns when the lost-content gate fires.
// It is its own type so a caller can tell a refusal from a write failure with
// errors.As rather than by matching on the message: a refusal is the caller's
// to reverse (SaveFileLossy is the override), a write failure is the disk's
// answer.
type SaveRefused struct {
	Path string
	Lost int // lines/values the save would delete (see LostCount)
}

// Error states the refusal with the path and the count, so a log line says
// which file and how much a lossy save would drop.
func (e *SaveRefused) Error() string {
	return fmt.Sprintf("%s: refusing to save: this write would delete %d line(s) or value(s) "+
		"from the file; the diagnostics say which, and SaveFileLossy writes anyway", e.Path, e.Lost)
}

// SaveChanged is the error a save returns when what is at the path now is
// neither what the load read nor what this document's last save wrote:
// another program's edit, or a file this document never read. Nothing at the
// path is no change. Nothing is written. Those bytes are not the caller's to
// undo by accident, so SaveOptions.Force is the override.
type SaveChanged struct {
	Path string
}

// Error names the file and the override.
func (e *SaveChanged) Error() string {
	return e.Path + ": refusing to save: what's there isn't what this document read or wrote; nothing written, and force writes over it"
}

// SaveExists is the error a save returns when SaveOptions.Create found a file
// already there, or another save made it first. Nothing is written.
type SaveExists struct {
	Path string
}

// Error names the file and the option.
func (e *SaveExists) Error() string {
	return e.Path + ": refusing to save: a file is already there, but create asks for a new one; nothing written"
}

// SaveTooNew is the error every save returns for a document read from a newer
// format (see NewerFormat), since it would write the lines by these rules.
// Nothing is written, and no option overrides it.
type SaveTooNew struct {
	Path string
}

// Error names the file and the reason. A text call refuses with no path,
// since it writes nothing itself.
func (e *SaveTooNew) Error() string {
	head := ""
	if e.Path != "" {
		head = e.Path + ": "
	}
	return head + "refusing to save: the document has lines from a newer format than this reader's; nothing written"
}

// SaveOldFormat is the error every save returns for a document loaded from a
// file found to be an older format, or merged with a layer that was, whose Line of that file reads differently in this one,
// so a save would put this format's stamp over lines it never converted (see
// UnconvertedLine). UpgradeFile converts it. Nothing is written, and no option
// overrides it.
type SaveOldFormat struct {
	Path string
	Line int
}

// Error names the file, the line and the way out. A text call refuses with no
// path, since it writes nothing itself.
func (e *SaveOldFormat) Error() string {
	head := ""
	if e.Path != "" {
		head = e.Path + ": "
	}
	return fmt.Sprintf("%srefusing to save: line %d was written for an older format and reads differently in this one, so the file needs upgrade first; nothing written", head, e.Line)
}

// SaveOptions is how SaveFileWith saves. The zero value is SaveFile.
type SaveOptions struct {
	// Lossy writes even when the save deletes content from the file, as
	// SaveFileLossy does.
	Lossy bool
	// KeepLines keeps the lines no edit touched, as SaveFileKeepLines does.
	KeepLines bool
	// Force writes over whatever is at the path, even a file this document
	// never read or one changed since, for a caller that means to replace it.
	Force bool
	// Create only makes a new file: *SaveExists when one is there, even one
	// another save makes at the same time.
	Create bool
	// Mode is the permission bits (0o777) a file this save makes gets,
	// exactly, whatever the umask. 0 is an ordinary create's. A file already
	// there keeps its own, and windows has no such bits.
	Mode os.FileMode
	// Banner gives the document the info block before the save, as
	// SetBanner(true) does, so the file ends with it and its Format line is
	// the stamp. Off, the save adds no block, only the stamp.
	Banner bool
}

// seenBytes is what a save checks the bytes at its path against: what the
// load read, nil when it found nothing there or no load read a file, and what
// this document's last save wrote. No path is kept, since a path taken at the
// load names another file by the save once a folder or a link on it changes,
// and every spelling of one file reads the same bytes.
type seenBytes struct {
	read  *string
	saved *string
	// The mtime of the file read came from, for FindFormat.
	mtime *int64
	// A load with migrate read read, with migrateFrom as its from.
	migrated    bool
	migrateFrom string
	// What unconverted gives, worked out once, on the first save.
	olderOnce sync.Once
	older     int
	// The first merged layer's unconverted answer, since its lines are in the document now (2026121611320932).
	layer int
}

// unconverted is the line a save names when it refuses to put this format's stamp over a file found to be an older format and not converted, as UnconvertedLine gives it. After a load with migrate, which converted it, the first line the upgrade with the same from names in ErrorsLeft, since that load keeps such a line as typed, or the first piece it counts as reading 2 ways, which the load gives E031 (2026120219214186), else the first line keptByStamp gives (2026120116172612). 0 from a parse, which read no file (2026120215010501). Then a merged layer's line, which names a line of that layer's file (2026121611320932).
func (s *seenBytes) unconverted() int {
	if s == nil {
		return 0
	}
	if line := s.ownUnconverted(); line != 0 {
		return line
	}
	return s.layer
}

func (s *seenBytes) ownUnconverted() int {
	if s.read == nil {
		return 0
	}
	s.olderOnce.Do(func() {
		if !s.migrated {
			s.older, _ = UnconvertedLine(*s.read, s.mtime)
		} else {
			var apart []int
			if left := upgradeAt(*s.read, s.mtime, s.migrateFrom, false, &apart).ErrorsLeft; len(left) > 0 {
				s.older = left[0]
			} else if len(apart) > 0 {
				s.older = apart[0]
			} else if kept := keptByStamp(*s.read, s.mtime, s.migrateFrom); len(kept) > 0 {
				s.older = kept[0]
			}
		}
	})
	return s.older
}

// expects is what the write may find at path, as given and read now, and false
// when its bytes are neither what the load read nor what the last save wrote.
// Nothing there means no bytes to lose, so a save-as to a new name and a file
// removed since the load are written, as an editor writes them, but only as a
// new file. Content only, so a touch alone is no change. Something that isn't
// a regular file is left to the write, which refuses it, and so is a path the
// write can't reach a file through: part of it a file, a folder not there, or
// a link cycle. A file that can't be read is a change, since the rename that
// replaces it needs no read access.
func (s *seenBytes) expects(path string) (expect, bool) {
	now, regular, err := readRegular(path)
	switch {
	case err == nil && !regular:
		return expectNoFile, true
	case err == nil:
		return expectAny, (s.read != nil && *s.read == string(now)) || (s.saved != nil && *s.saved == string(now))
	case errors.Is(err, os.ErrNotExist), errors.Is(err, syscall.ENOTDIR), errors.Is(err, syscall.ELOOP):
		return expectNoFile, true
	}
	return expectAny, false
}

// expect is what writeFileHow may find at its path. It looks again for itself,
// and a file another save had moved out for a moment can be back by then
// (2026122118092602).
type expect int

const (
	// expectAny: a regular file is replaced.
	expectAny expect = iota
	// expectNoFile: the changed check found no file, so one there now is a
	// *SaveChanged.
	expectNoFile
	// expectNothing: a create-only save, so anything there is a *SaveExists, a
	// link to nowhere too.
	expectNothing
)

// readRegular gives the bytes of the regular file at path, for a check that it
// didn't change, and false when something else is there, such as a FIFO
// swapped in, which the open doesn't wait on.
func readRegular(path string) ([]byte, bool, error) {
	if st, err := os.Stat(path); err != nil || !st.Mode().IsRegular() {
		return nil, false, err
	}
	fh, err := openNoWait(path)
	if err != nil {
		return nil, false, err
	}
	defer fh.Close()
	if st, err := fh.Stat(); err != nil || !st.Mode().IsRegular() {
		return nil, false, err
	}
	now, err := io.ReadAll(fh)
	return now, err == nil, err
}

// SaveFile is the file tier's save half: write this document's canonical text
// to path through WriteFileAtomic, so an interrupted save can never truncate
// the config it rewrites - the same mechanics the CLI's `--write` uses.
// Refuses when the write would delete content from the file (see
// LostCount); SaveFileLossy writes anyway. Refuses when what is at path now is
// neither what the load read nor what this document's last save wrote, so
// another program's edit, or a file nobody read, is not lost;
// SaveOptions.Force writes anyway. A refusal comes back as *SaveRefused,
// another program's edit as *SaveChanged, a document from a newer format as
// *SaveTooNew (see NewerFormat), a write failure as
// WriteFileAtomic's *WriteError. A save records what it wrote, so it is a
// write: not concurrent with another call on the document.
func (d *Document) SaveFile(path string) error {
	d.ready()
	_, err := d.SaveFileWith(path, SaveOptions{})
	return err
}

// SaveFileLossy is SaveFile without the lost-content gate: writes even when
// the write deletes content from the file. The caller owns that choice. It
// never returns *SaveRefused - the gate is the one thing it skips. The changed
// check still applies.
func (d *Document) SaveFileLossy(path string) error {
	d.ready()
	_, err := d.SaveFileWith(path, SaveOptions{Lossy: true})
	return err
}

// afterCreateCheck runs when a save's check finds nothing at the path, a create-only save's create check or another's changed check, so a test can make the file there as a racing save would.
var afterCreateCheck = func(string) {}

// SaveFileWith is the save the options describe: true when it kept the lines,
// as SaveFileKeepLines says. All the save calls come here.
func (d *Document) SaveFileWith(path string, opts SaveOptions) (bool, error) {
	d.ready()
	// First, and no option overrides it: whatever else is true, the save would
	// write a newer format's lines by these rules.
	if d.newer {
		return false, &SaveTooNew{Path: path}
	}
	// Then the stamp this save writes would say lines an older format wrote were this one's.
	if line := d.file.unconverted(); line != 0 {
		return false, &SaveOldFormat{Path: path, Line: line}
	}
	// The document keeps the block whether or not the write goes, so the next
	// save, with the option or not, writes it again.
	if opts.Banner {
		d.SetBanner(true)
	}
	lost := d.LostCount()
	var text string
	kept := false
	if opts.KeepLines {
		text, kept = d.keepLinesStamped()
	} else {
		text = d.ToCanonical()
	}
	if !opts.Lossy && !kept && lost > 0 {
		return false, &SaveRefused{Path: path, Lost: lost}
	}
	// The is-a-directory rows of Save outcomes answer before the checks,
	// which would read such a path as a change or as something there.
	if namesADirectory(path) {
		return false, &WriteError{Status: WriteIsDirectory, Err: fmt.Errorf("%s: is a directory", path)}
	}
	somethingAt := func() bool {
		_, err := os.Lstat(path)
		return err == nil || linkAt(path)
	}
	// Before the changed check, so a create that loses to another program is
	// told the file is there.
	if opts.Create {
		if somethingAt() {
			return false, &SaveExists{Path: path}
		}
		afterCreateCheck(path)
	}
	if d.file == nil {
		d.file = &seenBytes{}
	}
	// The bytes at the path have to be ones this document has seen there,
	// whatever file the path names now. That's a check and not a lock: an
	// edit between it and the rename is still lost.
	want, same := expectAny, true
	if !opts.Force {
		want, same = d.file.expects(path)
	}
	if !same {
		// A create whose check found nothing, meeting a file here, lost the race to whatever made it, so it gets the create's refusal, as the order above says (2026113010332686).
		if opts.Create && somethingAt() {
			return false, &SaveExists{Path: path}
		}
		return false, &SaveChanged{Path: path}
	}
	if opts.Create {
		want = expectNothing
	} else if want == expectNoFile {
		afterCreateCheck(path)
	}
	var seen *seenBytes
	if want == expectAny && !opts.Force {
		seen = d.file
	}
	if err := writeFileHow(path, text, want, opts.Mode, seen); err != nil {
		return false, err
	}
	d.file.saved = &text
	return kept, nil
}

// disavowedNames returns the leaf names of the schema entries pick accepts,
// top-level fields and every fragment's fields alike. Read through the built
// schema, so the names are the ones validation will use (escapes resolved)
// and an entry whose key faulted disavows nothing.
func disavowedNames(schema *Document, pick func(*constraint) bool) []string {
	def, _ := buildSchema(schema)
	var names []string
	all := [][]constraint{def.cons}
	for _, fcs := range def.frags {
		all = append(all, fcs)
	}
	for _, list := range all {
		for i := range list {
			c := &list[i]
			if !pick(c) || len(c.segs) == 0 {
				continue
			}
			// Name wildcard: no single leaf name to disavow.
			if seg := c.segs[len(c.segs)-1]; !seg.star {
				names = append(names, seg.name)
			}
		}
	}
	return names
}

// h002Head is the single H002 wording site: the merge hint and the schema
// suppressor both come here, same discipline as h001Head.
func h002Head(name string) string {
	return fmt.Sprintf("merged with '%s' at ", diagName(name))
}

// SuppressDeclaredReopens drops the H002 hints a schema disavows: a section
// whose entry declares `reopen: true` is MEANT to be written in parts, so the
// merge hint is structurally a false positive there. Matching is by leaf
// name, same as the H001 suppressor, and it errs toward quiet, for a hint.
// Used by `check --schema` and LoadAndValidate; call it wherever doc
// diagnostics and a schema meet. Returns a fresh slice like the H001 one.
func SuppressDeclaredReopens(schema *Document, diags []Diagnostic) []Diagnostic {
	schema.ready()
	names := disavowedNames(schema, func(c *constraint) bool { return c.reopen })
	if len(names) == 0 {
		return append([]Diagnostic(nil), diags...)
	}
	heads := make([]string, len(names))
	for i, n := range names {
		heads[i] = h002Head(n)
	}
	kept := make([]Diagnostic, 0, len(diags))
	for _, d := range diags {
		if d.Code == "H002" {
			drop := false
			for _, h := range heads {
				if strings.HasPrefix(d.Message, h) {
					drop = true
					break
				}
			}
			if drop {
				continue
			}
		}
		kept = append(kept, d)
	}
	return kept
}

// needsQuotes is quoting for a value, list item or array element
// (value-syntax.md, Canonical output): bare only when the text has no
// whitespace, none of the characters that open, split or escape a piece, and
// needs no escape. The reader takes spaces and an inner colon or comma bare,
// as in `2:30PM` or `rw,noatime`, but the writer quotes them so nobody has to
// know that.
func needsQuotes(t string) bool {
	if t == "" {
		return true
	}
	for i, c := range t {
		switch c {
		case '#', '"', '\'', '`', ':', ',', '(', ')', '[', ']', escapeMark:
			return true
		}
		if whiteSpace(c) {
			return true
		}
		if _, _, ok := invisibleAt(t, i); ok {
			return true
		}
	}
	_, _, _, ok := fenceOpen(t)
	return ok
}

// emitElement is a value, list item or array element as written: bare when
// it can be, else in the author's quote kind when the text allows it, else
// the quotes the writer picks. Quotes are never dropped, a quoted number
// included, since quoting it is how a file says it is text. A backtick value
// stays in backticks whatever it holds.
func emitElement(e *element) string {
	t := e.text
	if e.mark == markBacktick && backtickHolds(t) {
		return "`" + t + "`"
	}
	if !e.quoted() && !needsQuotes(t) {
		return t
	}
	switch {
	case e.mark == markSingle && !strings.Contains(t, "'"):
		return quoteWith(t, '\'')
	case e.mark == markDouble && !strings.Contains(t, "\""):
		return quoteWith(t, '"')
	}
	return quoteText(t)
}

// emitScalar is a value or `- ` item as written. The same as an array
// element, but a bare thousands number stays bare: there is no bracket for
// its comma to split, and in quotes Loose would read it as a number
// (spec.md).
func emitScalar(e *element) string {
	if !e.quoted() {
		if _, _, ok := thousandsNumber(e.text); ok {
			return e.text
		}
	}
	return emitElement(e)
}

// backtickHolds reports text that can be a backtick value: no backtick, which
// would end it, and nothing the writer would have to escape, since a backtick
// value has no escapes.
func backtickHolds(t string) bool {
	for i := 0; i < len(t); i++ {
		if t[i] == '`' || t[i] == '\n' || t[i] == '\r' {
			return false
		}
		if _, _, ok := invisibleAt(t, i); ok {
			return false
		}
	}
	return true
}

// newElement builds an element no source wrote. It counts as quoted when
// canonical output will quote it, so the read's Quoted flag gives the same
// answer before a save as after one.
func newElement(text string) element {
	return element{text: text, mark: writerMark(text)}
}

// writerMark is how the writer marks text it quotes itself: bare when it can
// be, else in the quotes it picks.
func writerMark(t string) mark {
	switch {
	case !needsQuotes(t):
		return markBare
	case picksSingle(t):
		return markSingle
	}
	return markDouble
}

// newScalar builds a value no source wrote, quoted the way emitScalar writes
// it.
func newScalar(text string) element {
	if _, _, ok := thousandsNumber(text); ok {
		return element{text: text, mark: markBare}
	}
	return newElement(text)
}

// picksSingle is the quotes the writer picks: double, or single when the
// text has a `"` and no `'`. A backslash plays no part.
func picksSingle(t string) bool {
	return strings.Contains(t, "\"") && !strings.Contains(t, "'")
}

// quoteText quotes a logical string so the tokenizer reads it back as the
// same string, in the quotes the writer picks.
func quoteText(t string) string {
	if picksSingle(t) {
		return quoteWith(t, '\'')
	}
	return quoteWith(t, '"')
}

// quoteWith is the text in quote q, with every character a reader could not
// see or that would end the piece written as an escape: a line break, a
// carriage return or the pair of them, a tab, the other controls on the list
// by name, a hidden character by code point, a real escape mark, and q
// itself.
func quoteWith(t string, q byte) string {
	// Bytes: every escape written here is ASCII or the mark, and a
	// continuation byte is none of them, so the rest of the text copies
	// through untouched. A character invisibleAt names is decoded first.
	var out strings.Builder
	out.Grow(len(t) + 2)
	out.WriteByte(q)
	for i := 0; i < len(t); i++ {
		c := t[i]
		switch {
		case c == '\r' && i+1 < len(t) && t[i+1] == '\n':
			out.WriteRune(escapeMark)
			out.WriteString("CRLF")
			out.WriteRune(escapeMark)
			i++
		case c == q || c == '\t' || c == '\n':
			pushEscape(&out, rune(c))
		case strings.HasPrefix(t[i:], string(escapeMark)):
			pushEscape(&out, escapeMark)
			i += len(string(escapeMark)) - 1
		default:
			if r, n, ok := invisibleAt(t, i); ok {
				pushEscape(&out, r)
				i += n - 1
			} else {
				out.WriteByte(c)
			}
		}
	}
	out.WriteByte(q)
	return out.String()
}

// ---------------------------------------------------------------------------
// The write side's one rule: what is written has to read back
// ---------------------------------------------------------------------------
//
// A setter builds its text through the emitter and reads it back with the
// tokenizer before the document is touched. If the read does not give the
// value it was handed, the write is refused and nothing changes. No setter
// decides for itself what a quote, a `#`, a comma or a carriage return means:
// twelve review items were one setter's private rule disagreeing with the
// parser's. The typed setters keep their own render-and-parse-back on top,
// since a float or a datetime has to read back as that type and not merely as
// the same text.

// emitArray is an array the way emitLine writes it: `[a, b]`, and `[]` for
// none.
func emitArray(els []element) string {
	var out strings.Builder
	emitArrayInto(&out, els)
	return out.String()
}

func emitArrayInto(out *strings.Builder, els []element) {
	out.WriteByte('[')
	for i := range els {
		if i > 0 {
			out.WriteString(", ")
		}
		out.WriteString(emitElement(&els[i]))
	}
	out.WriteByte(']')
}

// emitValueText is the value half of a binding line, the way emitLine writes
// it, or ok=false for a value with no one-line form.
func emitValueText(v *value) (string, bool) {
	switch v.kind {
	case vCell:
		return emitScalar(&v.els[0]), true
	case vArray:
		return emitArray(v.els), true
	}
	return "", false
}

// emitFenceLine is the opening fence line of a raw block: the fence run, then
// the info string behind a space when it would otherwise extend the run.
func emitFenceLine(r *rawValue) string {
	var out strings.Builder
	out.WriteString(strings.Repeat(string(rune(r.fenceChar)), r.fenceLen))
	if r.info != "" {
		if r.info[0] == r.fenceChar {
			out.WriteByte(' ')
		}
		out.WriteString(r.info)
	}
	return out.String()
}

// nextElement is the next piece of a tokenized value the load would keep,
// from *i: an empty bare slot is dropped, so it is skipped here too.
func nextElement(els []Piece, i *int) *Piece {
	for *i < len(els) {
		p := &els[*i]
		*i++
		if p.Quote != QuoteNone || p.End > p.Start {
			return p
		}
	}
	return nil
}

// valueHalf scans text as a line's value half, behind the colon a field line
// puts there. It returns the line the token spans index into.
func valueHalf(text string, out *Tokens) string {
	line := ":" + text
	TokenizeValue(line, 1, RulesCurrent, out)
	return line
}

// valueReadsBack is true when a value comes back off the page as itself. A Go
// string can hold any bytes and a document is UTF-8, so text that is not valid
// UTF-8 is refused here, the one gate every setter passes through: saved, it
// would fail the next load of the whole file.
func valueReadsBack(v *value) bool {
	switch v.kind {
	case vEmpty:
		return true
	case vCell, vArray:
		text, _ := emitValueText(v)
		if strings.Contains(text, "\n") || !utf8.ValidString(text) {
			return false
		}
		var tok Tokens
		line := valueHalf(text, &tok)
		if tok.Comment >= 0 || (tok.Array >= 0) != (v.kind == vArray) || arrayFault(&tok) != nil || valueFault(&tok, line) != nil {
			return false
		}
		// Compared against the pieces rather than against a rebuilt value: a
		// bulk write runs this per set, and the text is right there.
		at := 0
		for i := range v.els {
			p := nextElement(tok.Elements, &at)
			if p == nil || !pieceIs(p, line, v.els[i].text) {
				return false
			}
		}
		return nextElement(tok.Elements, &at) == nil
	default:
		r := v.raw
		if !fenceReadsBack(r) || !utf8.ValidString(r.content) {
			return false
		}
		// A body line ending in a carriage return loses it to the load's
		// line-end trim, and one spelling the closing fence would end the
		// block early.
		for _, l := range strings.Split(r.content, "\n") {
			if strings.HasSuffix(l, "\r") || isFenceClose(l, r.fenceChar, r.fenceLen) {
				return false
			}
		}
		return true
	}
}

// fenceReadsBack is true when a raw block's opening fence line, its info
// string with it, comes back off the page as itself.
func fenceReadsBack(r *rawValue) bool {
	line := emitFenceLine(r)
	if strings.Contains(line, "\n") || !utf8.ValidString(line) {
		return false
	}
	var tok Tokens
	TokenizeValue(line, 0, RulesCurrent, &tok)
	ch, length, info, ok := fenceOpen(line[tok.Value[0]:tok.Value[1]])
	return ok && ch == r.fenceChar && length == r.fenceLen && info == r.info
}

// valueIsUtf8 is false when any text a value holds is not valid UTF-8, which
// is the first thing a refused value is asked, so a setter names the bytes
// rather than what they broke.
func valueIsUtf8(v *value) bool {
	for i := range v.els {
		if !utf8.ValidString(v.els[i].text) {
			return false
		}
	}
	return v.raw == nil || (utf8.ValidString(v.raw.info) && utf8.ValidString(v.raw.content))
}

// nameReadsBack is true when a field name comes back off a line as itself.
func nameReadsBack(name string) bool {
	text := escapeName(name)
	if strings.Contains(text, "\n") || !utf8.ValidString(text) {
		return false
	}
	var tok Tokens
	Tokenize(text, ':', false, RulesCurrent, &tok)
	return tok.Fault < 0 && len(tok.Segments) == 1 && tok.Segments[0].Selector == nil &&
		pieceIs(&tok.Segments[0].Name, text, name)
}

// commentLine is the comment line this text is written as, or ok=false when it
// has no spelling. A `#` is added when the text has none. The load trims
// every line's end, so the trimmed text is what gets written; text holding a
// line break is refused rather than cut down to its first line.
func commentLine(text string) (string, bool) {
	if strings.Contains(text, "\n") || !utf8.ValidString(text) {
		return "", false
	}
	t := trimEndWS(text)
	var line string
	switch {
	case strings.HasPrefix(t, "#"):
		line = t
	case t == "":
		line = "#"
	default:
		line = "# " + t
	}
	var tok Tokens
	TokenizeValue(line, 0, RulesCurrent, &tok)
	if tok.Comment != 0 || trimEndWS(line) != line {
		return "", false
	}
	return line, true
}

// ---------------------------------------------------------------------------
// Accessor: path resolution
// ---------------------------------------------------------------------------

type resolvedKind int

const (
	resNone resolvedKind = iota
	resOne
	resMany
	// resSlots (wildcard): one slot per instance, in file order; negative =
	// the sub-path did not reach one node (-1 missing, -2 ambiguous).
	resSlots
)

type resolved struct {
	kind  resolvedKind
	one   int
	many  []int
	slots []int
}

func (d *Document) nameIndex() *nameIndex {
	if idx := d.index.Load(); idx != nil {
		return idx
	}
	d.indexMu.Lock()
	defer d.indexMu.Unlock()
	if idx := d.index.Load(); idx != nil {
		return idx
	}
	idx := &nameIndex{
		first:    map[uint64]int{},
		last:     map[uint64]int{},
		nextSame: make([]int, len(d.arena)),
	}
	for i := range idx.nextSame {
		idx.nextSame[i] = nilNode
	}
	// From the root, not across the arena: a removed subtree's nodes are still
	// there with their child lists intact, so an arena walk indexes every node
	// the document ever held. Chains stay in file order - a chain is one
	// parent's same-named children, and each parent's are appended in order.
	stack := []int{root}
	for len(stack) > 0 {
		p := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		for _, c := range d.arena[p].children {
			idx.append(nameKey(p, d.arena[c].name), c)
			stack = append(stack, c)
		}
	}
	d.index.Store(idx)
	return idx
}

func (d *Document) childrenNamed(parent int, name string) []int {
	idx := d.nameIndex()
	var out []int
	c, hit := idx.first[nameKey(parent, name)]
	if !hit {
		c = nilNode
	}
	for c != nilNode {
		if d.arena[c].name == name && d.arena[c].parent == parent {
			out = append(out, c)
		}
		c = idx.nextSame[c]
	}
	return out
}

// group: a sub-path reaching several nodes joins the slot list instead of
// becoming one ambiguous slot. Reads want the slot per instance, so they leave
// it off; Remove and Exists want every node behind the wildcard.
func (d *Document) resolveFrom(start []int, segs []segment, group bool) resolved {
	cur := append([]int(nil), start...)
	for i := range segs {
		seg := &segs[i]
		var next []int
		for _, n := range cur {
			if seg.star {
				next = append(next, d.arena[n].children...)
			} else {
				next = append(next, d.childrenNamed(n, seg.name)...)
			}
		}
		if seg.star {
			// Name wildcard: same per-slot split as `(*)`, over every child.
			rest := segs[i+1:]
			slots := make([]int, 0, len(next))
			for _, inst := range next {
				if len(rest) == 0 {
					slots = append(slots, inst)
					continue
				}
				r := d.resolveFrom([]int{inst}, rest, group)
				switch {
				case r.kind == resOne:
					slots = append(slots, r.one)
				case r.kind == resNone:
					slots = append(slots, -1)
				case r.kind == resSlots:
					// A wildcard after a wildcard: the inner slots join the
					// outer list, so the two compose into one flat run of
					// leaves rather than one unreadable slot.
					slots = append(slots, r.slots...)
				case r.kind == resMany && group:
					slots = append(slots, r.many...)
				default:
					slots = append(slots, -2)
				}
			}
			return resolved{kind: resSlots, slots: slots}
		}
		switch {
		case seg.sel == nil:
			cur = next
		case seg.sel.kind == selByValue:
			want := seg.sel.value
			var filtered []int
			for _, c := range next {
				if singleScalar(&d.arena[c].value) && dispKey(&d.arena[c].value) == want {
					filtered = append(filtered, c)
				}
			}
			cur = filtered
		case seg.sel.kind == selByIndex:
			if seg.sel.index < uint64(len(next)) {
				cur = []int{next[seg.sel.index]}
			} else {
				cur = nil
			}
		default:
			// Wildcard: remaining path resolves per-instance; slots stay aligned.
			rest := segs[i+1:]
			slots := make([]int, 0, len(next))
			for _, inst := range next {
				if len(rest) == 0 {
					slots = append(slots, inst)
					continue
				}
				r := d.resolveFrom([]int{inst}, rest, group)
				switch {
				case r.kind == resOne:
					slots = append(slots, r.one)
				case r.kind == resNone:
					slots = append(slots, -1)
				case r.kind == resSlots:
					// A wildcard after a wildcard: the inner slots join the
					// outer list, so the two compose into one flat run of
					// leaves rather than one unreadable slot.
					slots = append(slots, r.slots...)
				case r.kind == resMany && group:
					slots = append(slots, r.many...)
				default:
					slots = append(slots, -2)
				}
			}
			return resolved{kind: resSlots, slots: slots}
		}
	}
	switch len(cur) {
	case 0:
		return resolved{kind: resNone}
	case 1:
		return resolved{kind: resOne, one: cur[0]}
	}
	return resolved{kind: resMany, many: cur}
}

func (d *Document) resolve(path string) (resolved, bool) {
	return d.resolveMode(path, false)
}

// resolveGroup is resolve with every node behind a wildcard slot in the list,
// for the callers that act on the whole match rather than read one value per
// instance.
func (d *Document) resolveGroup(path string) (resolved, bool) {
	return d.resolveMode(path, true)
}

// resolveMode's false is a BadPath read: the same paths CheckSetPath calls
// BadPath or ValueInPath, since a query has no value part and an empty one
// names nothing.
func (d *Document) resolveMode(path string, group bool) (resolved, bool) {
	scan, err := scanLookup(path)
	if err != nil || scan.hasValue || len(scan.segments) == 0 {
		return resolved{}, false
	}
	return d.resolveFrom([]int{root}, scan.segments, group), true
}

// Count returns the instance count at a path (0 when nothing matches).
func (d *Document) Count(path string) int {
	d.ready()
	return d.ReadCount(path).Value
}

// ReadCount is Count with a status: Good, NotFound when the path matches
// nothing, or BadPath when it cannot be read as a path. A wildcard with no
// slots matches nothing, as in ReadIntArray. Line is set when the path
// reaches one node.
func (d *Document) ReadCount(path string) Read[int] {
	d.ready()
	r, ok := d.resolve(path)
	if !ok {
		return Read[int]{Status: BadPath}
	}
	switch {
	case r.kind == resNone:
		return Read[int]{Status: NotFound}
	case r.kind == resSlots && len(r.slots) == 0:
		return Read[int]{Status: NotFound}
	case r.kind == resOne:
		return Read[int]{Value: 1, Status: Good}.at(d.arena[r.one].line, nil)
	case r.kind == resMany:
		return Read[int]{Value: len(r.many), Status: Good}
	}
	return Read[int]{Value: len(r.slots), Status: Good}
}

// Paths returns every field path in the document, in file order, deduplicated -
// a query recipe for tooling. A segment that is not bare-name-safe is emitted
// quoted and escaped - the form the path scanner accepts - so each path is a
// well-formed lookup path and nothing in the document is hidden. The
// instances of a repeated field share one path here, and InstancePaths gives
// each its own, with an index.
func (d *Document) Paths() []string {
	d.ready()
	var out []string
	seen := map[string]bool{}
	type ent struct {
		node   int
		prefix string
	}
	var stack []ent
	top := d.arena[root].children
	for i := len(top) - 1; i >= 0; i-- {
		stack = append(stack, ent{top[i], ""})
	}
	for len(stack) > 0 {
		e := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		seg := emitName(d.arena[e.node].name)
		path := seg
		if e.prefix != "" {
			path = e.prefix + "." + seg
		}
		if !seen[path] {
			seen[path] = true
			out = append(out, path)
		}
		kids := d.arena[e.node].children
		for i := len(kids) - 1; i >= 0; i-- {
			stack = append(stack, ent{kids[i], path})
		}
	}
	return out
}

// Line returns the 1-based source line of the binding at a path, for consumer
// checks the schema cannot express. 0 when the path does not resolve to
// exactly one node, or the node was writer-built. Merged instances cite the
// first binding's line, matching diagnostics.
func (d *Document) Line(path string) int {
	d.ready()
	return d.ReadLine(path).Value
}

// ReadLine is Line with a status: Good, NotFound when the path matches
// nothing, Multiple when it matches more than one node, as the typed reads
// say, or BadPath when it cannot be read as a path. A writer-built node is
// Good with 0. Line is set too.
func (d *Document) ReadLine(path string) Read[int] {
	d.ready()
	n, st := d.nodeAt(path)
	if st != Good {
		return Read[int]{Status: st}
	}
	return Read[int]{Value: d.arena[n].line, Status: Good}.at(d.arena[n].line, nil)
}

// AuthoredName is the field name at a path exactly as the author wrote it
// (case unfolded, outer quotes stripped), so a message can echo `SYMBOLS` when
// the file said SYMBOLS. Escape sequences stay as written too: a name is
// stored, compared and emitted with its escapes RESOLVED, so this is the one
// call that hands the source spelling back - which is what an as-authored
// accessor is for. Resolution mirrors Line(): empty when the path does not resolve to
// exactly one node. Merged instances keep the first binding's spelling; a
// writer-built node keeps the spelling the setter's path used.
func (d *Document) AuthoredName(path string) string {
	d.ready()
	return d.ReadAuthoredName(path).Value
}

// ReadAuthoredName is AuthoredName with a status, the way ReadLine has them:
// Multiple for a repeated field, NotFound or BadPath otherwise.
func (d *Document) ReadAuthoredName(path string) Read[string] {
	d.ready()
	n, st := d.nodeAt(path)
	if st != Good {
		return Read[string]{Status: st}
	}
	return Read[string]{Value: d.arena[n].authored(), Status: Good}.at(d.arena[n].line, nil)
}

// Kind is what the value at a path is: scalar, array, raw block or empty, so
// a generic tool can pick its read without trying each. It answers from the
// stored form, so `x: [80]` is an array though a scalar read takes it.
// KindEmpty when the path does not resolve to exactly one node, as Line gives
// 0; ReadKind says which miss it was.
func (d *Document) Kind(path string) ValueKind {
	d.ready()
	return d.ReadKind(path).Value
}

// ReadKind is Kind with a status, the way ReadLine has them: Good, NotFound,
// Multiple for a repeated field, or BadPath. An empty value is Good with
// KindEmpty, so a written `x:` and a missing field read apart. Line is set
// too.
func (d *Document) ReadKind(path string) Read[ValueKind] {
	d.ready()
	n, st := d.nodeAt(path)
	if st != Good {
		return Read[ValueKind]{Value: KindEmpty, Status: st}
	}
	kind := KindEmpty
	switch d.arena[n].value.kind {
	case vCell:
		kind = KindScalar
	case vArray:
		kind = KindArray
	case vRaw:
		kind = KindRaw
	}
	return Read[ValueKind]{Value: kind, Status: Good}.at(d.arena[n].line, nil)
}

// Lines is the plural Line(): 1-based source lines at a path, one per instance in file order, so a repeated field - the case that most wants a citable line - yields each instance's. An instance's line is the first that bound it, since a later line with the same name and value merges into it (H002) and adds no entry. Wildcard slots that did not resolve stay in the list as 0, and a writer-built node is 0, so indices keep matching Count().
func (d *Document) Lines(path string) []int {
	d.ready()
	return d.ReadLines(path).Value
}

// ReadLines is Lines with a status: Good, NotFound when the path matches
// nothing, or BadPath when it cannot be read as a path, the way ReadCount has
// them. Unresolved wildcard slots stay 0 as in Lines, and still count as a
// match. Line is set when the path reaches one node.
func (d *Document) ReadLines(path string) Read[[]int] {
	d.ready()
	r, ok := d.resolve(path)
	if !ok {
		return Read[[]int]{Value: []int{}, Status: BadPath}
	}
	switch {
	case r.kind == resNone:
		return Read[[]int]{Value: []int{}, Status: NotFound}
	case r.kind == resSlots && len(r.slots) == 0:
		return Read[[]int]{Value: []int{}, Status: NotFound}
	case r.kind == resOne:
		return Read[[]int]{Value: []int{d.arena[r.one].line}, Status: Good}.at(d.arena[r.one].line, nil)
	case r.kind == resMany:
		out := make([]int, 0, len(r.many))
		for _, n := range r.many {
			out = append(out, d.arena[n].line)
		}
		return Read[[]int]{Value: out, Status: Good}
	}
	out := make([]int, 0, len(r.slots))
	for _, s := range r.slots {
		if s >= 0 {
			out = append(out, d.arena[s].line)
		} else {
			out = append(out, 0)
		}
	}
	return Read[[]int]{Value: out, Status: Good}
}

// Children returns the child field names under a path, in file order,
// duplicates included - the "what keys are in this section?" question Paths()
// (deduplicated, path-shaped) cannot answer. "" enumerates the top level. A
// path with several instances lists the children of each in turn, the way a
// dotted path reaches all of them. Names come back as stored; QuoteSegment()
// makes one splice-safe in a path.
func (d *Document) Children(path string) []string {
	d.ready()
	return d.ReadChildren(path).Value
}

// ReadChildren is Children with a status: Good, NotFound when the path
// matches nothing, or BadPath when it cannot be read as a path, the way
// ReadCount has them. A node with no children is Good with an empty list, so
// an empty section and a missing one read differently. Line is set when the
// path reaches one node.
func (d *Document) ReadChildren(path string) Read[[]string] {
	d.ready()
	nodes := []int{root}
	line := 0
	if strings.TrimSpace(path) != "" {
		r, ok := d.resolve(path)
		if !ok {
			return Read[[]string]{Value: []string{}, Status: BadPath}
		}
		switch {
		case r.kind == resNone:
			return Read[[]string]{Value: []string{}, Status: NotFound}
		case r.kind == resSlots && len(r.slots) == 0:
			return Read[[]string]{Value: []string{}, Status: NotFound}
		case r.kind == resOne:
			nodes = []int{r.one}
			line = d.arena[r.one].line
		case r.kind == resMany:
			nodes = r.many
		default:
			nodes = nodes[:0]
			for _, n := range r.slots {
				if n >= 0 {
					nodes = append(nodes, n)
				}
			}
		}
	}
	out := []string{}
	for _, n := range nodes {
		for _, c := range d.arena[n].children {
			out = append(out, d.arena[c].name)
		}
	}
	return Read[[]string]{Value: out, Status: Good}.at(line, nil)
}

// InstancePaths is Paths() one instance at a time: every binding's path in
// file order, with `(i)` on each segment whose name repeats under its
// parent, so each path reads exactly one node and a repeated block is walked
// instance by instance. Segments are written as Paths() writes them.
func (d *Document) InstancePaths() []string {
	d.ready()
	walk := d.instanceWalk()
	out := make([]string, 0, len(walk))
	for _, w := range walk {
		out = append(out, w.path)
	}
	return out
}

// Fields is InstancePaths() as a field list: each binding's path, name, value
// and line, in the same order.
func (d *Document) Fields() []Field {
	d.ready()
	walk := d.instanceWalk()
	out := make([]Field, 0, len(walk))
	for _, w := range walk {
		out = append(out, d.fieldOf(w.node, w.path))
	}
	return out
}

// ReadFields is ReadInstances() with each instance's path, name and line
// beside its value. The path is the one InstancePaths() writes for that node,
// so two instances with one value still get paths that read one each. An
// unresolved wildcard slot is an all-empty Field, line 0.
func (d *Document) ReadFields(path string) Read[[]Field] {
	d.ready()
	r, ok := d.resolve(path)
	if !ok {
		return Read[[]Field]{Value: []Field{}, Status: BadPath}
	}
	var nodes []int
	line := 0
	switch {
	case r.kind == resNone:
		return Read[[]Field]{Value: []Field{}, Status: NotFound}
	case r.kind == resSlots && len(r.slots) == 0:
		return Read[[]Field]{Value: []Field{}, Status: NotFound}
	case r.kind == resOne:
		nodes = []int{r.one}
		line = d.arena[r.one].line
	case r.kind == resMany:
		nodes = r.many
	default:
		nodes = r.slots
	}
	_, places := d.instancePlaces()
	out := make([]Field, 0, len(nodes))
	for _, n := range nodes {
		if n < 0 {
			out = append(out, Field{})
		} else {
			out = append(out, d.fieldOf(n, d.instancePathOf(places, n)))
		}
	}
	return Read[[]Field]{Value: out, Status: Good}.at(line, nil)
}

// ReadChildFields is ReadChildren() with each child's path, value and line
// beside its name, paths written as InstancePaths() writes them. "" is the
// top level.
func (d *Document) ReadChildFields(path string) Read[[]Field] {
	d.ready()
	nodes := []int{root}
	line := 0
	if strings.TrimSpace(path) != "" {
		r, ok := d.resolve(path)
		if !ok {
			return Read[[]Field]{Value: []Field{}, Status: BadPath}
		}
		switch {
		case r.kind == resNone:
			return Read[[]Field]{Value: []Field{}, Status: NotFound}
		case r.kind == resSlots && len(r.slots) == 0:
			return Read[[]Field]{Value: []Field{}, Status: NotFound}
		case r.kind == resOne:
			nodes = []int{r.one}
			line = d.arena[r.one].line
		case r.kind == resMany:
			nodes = r.many
		default:
			nodes = nodes[:0]
			for _, n := range r.slots {
				if n >= 0 {
					nodes = append(nodes, n)
				}
			}
		}
	}
	_, places := d.instancePlaces()
	out := []Field{}
	for _, n := range nodes {
		for _, c := range d.arena[n].children {
			out = append(out, d.fieldOf(c, d.instancePathOf(places, c)))
		}
	}
	return Read[[]Field]{Value: out, Status: Good}.at(line, nil)
}

func (d *Document) fieldOf(node int, path string) Field {
	n := &d.arena[node]
	return Field{Path: path, Name: n.name, Value: n.value.display(), Line: n.line}
}

// instancePlace is where a node sits for InstancePaths(): the node above it,
// and its (i) where its name repeats there, else -1. up is -1 for a node no
// longer in the tree.
type instancePlace struct {
	up, nth int
}

// instancePlaces is each node's instancePlace by arena index, and the nodes in
// file order. Numbers only, so a read builds the paths of the nodes it names
// and no others: every node's path under a 1 MB name is 1 MB each
// (2026121521013629). One walk, so a field list costs the same however wide
// its parent is; a lookup per path would scan every sibling each time.
func (d *Document) instancePlaces() ([]int, []instancePlace) {
	var order []int
	places := make([]instancePlace, len(d.arena))
	for i := range places {
		places[i] = instancePlace{-1, -1}
	}
	stack := []int{root}
	for len(stack) > 0 {
		node := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		kids := d.arena[node].children
		total := map[string]int{}
		for _, c := range kids {
			total[d.arena[c].name]++
		}
		at := map[string]int{}
		for _, c := range kids {
			name := d.arena[c].name
			nth := -1
			if total[name] > 1 {
				nth = at[name]
				at[name]++
			}
			places[c] = instancePlace{node, nth}
		}
		if node != root {
			order = append(order, node)
		}
		for i := len(kids) - 1; i >= 0; i-- {
			stack = append(stack, kids[i])
		}
	}
	return order, places
}

func (d *Document) instanceSegment(node, nth int) string {
	seg := emitName(d.arena[node].name)
	if nth >= 0 {
		seg += "(" + strconv.Itoa(nth) + ")"
	}
	return seg
}

// instancePathOf is one node's InstancePaths() path, from instancePlaces(). ""
// for a node no longer in the tree.
func (d *Document) instancePathOf(places []instancePlace, node int) string {
	var segs []string
	for n := node; n != root; n = places[n].up {
		if places[n].up < 0 {
			return ""
		}
		segs = append(segs, d.instanceSegment(n, places[n].nth))
	}
	for i, j := 0, len(segs)-1; i < j; i, j = i+1, j-1 {
		segs[i], segs[j] = segs[j], segs[i]
	}
	return strings.Join(segs, ".")
}

type walked struct {
	node int
	path string
}

// instanceWalk is every node under the root with its instance path, in file
// order. A parent comes before its children, so each path is its parent's
// plus one segment.
func (d *Document) instanceWalk() []walked {
	order, places := d.instancePlaces()
	row := make([]int, len(d.arena))
	out := make([]walked, 0, len(order))
	for _, n := range order {
		pl := places[n]
		if pl.up < 0 {
			continue
		}
		path := d.instanceSegment(n, pl.nth)
		if pl.up != root {
			path = out[row[pl.up]].path + "." + path
		}
		row[n] = len(out)
		out = append(out, walked{n, path})
	}
	return out
}

// Instances returns the instance values at a path, in file order. Wildcard
// slots that did not resolve stay in the list as "" so indices keep matching
// Count().
func (d *Document) Instances(path string) []string {
	d.ready()
	return d.ReadInstances(path).Value
}

// ReadInstances is Instances with a status: Good, NotFound when the path
// matches nothing, or BadPath when it cannot be read as a path, the way
// ReadCount has them. Unresolved wildcard slots stay "" as in Instances, and
// still count as a match, as they do in ReadCount. Line is set when the path
// reaches one node.
func (d *Document) ReadInstances(path string) Read[[]string] {
	d.ready()
	r, ok := d.resolve(path)
	if !ok {
		return Read[[]string]{Value: []string{}, Status: BadPath}
	}
	switch {
	case r.kind == resNone:
		return Read[[]string]{Value: []string{}, Status: NotFound}
	case r.kind == resSlots && len(r.slots) == 0:
		return Read[[]string]{Value: []string{}, Status: NotFound}
	case r.kind == resOne:
		return Read[[]string]{Value: []string{d.arena[r.one].value.display()}, Status: Good}.at(d.arena[r.one].line, nil)
	case r.kind == resMany:
		out := make([]string, 0, len(r.many))
		for _, n := range r.many {
			out = append(out, d.arena[n].value.display())
		}
		return Read[[]string]{Value: out, Status: Good}
	}
	out := make([]string, 0, len(r.slots))
	for _, s := range r.slots {
		if s >= 0 {
			out = append(out, d.arena[s].value.display())
		} else {
			out = append(out, "")
		}
	}
	return Read[[]string]{Value: out, Status: Good}
}

// ---------------------------------------------------------------------------
// Writer: typed emit, defaults, comments, structural edits
// ---------------------------------------------------------------------------
// The reverse of the Accessor. A setter builds the canonical stored text for a
// typed value (the inverse of the matching read) and places it at a path,
// creating intermediate nodes on the way. Reads and ToCanonical walk children
// slices, so mutating the arena directly is enough - the parser's child map is
// already gone and is not maintained here.

func boolText(v bool) string {
	if v {
		return "true"
	}
	return "false"
}

// literalValue reads text as the value half of a line, for the setters that
// take value syntax rather than data: whatever a file line means with this
// text is what gets stored, so a trailing blank comes off as it would in a
// file. What is refused is what a file reports as an error, since a setter
// has no diagnostic to report it with: a line break, which no file line can
// hold, a malformed bracket array (E019), and whatever a value is refused for
// on a line: a loose comma (E026), an unterminated quote (E017), a bad escape
// (E023), or what bare text may not hold (E025). A # outside quotes is
// refused too. In a file it opens a comment and the value ends there, so the
// text after it would be dropped with nothing to say so. A bracket array is
// stored as an array.
func literalValue(text string) (value, bool) {
	if strings.Contains(text, "\n") {
		return value{}, false
	}
	var tok Tokens
	line := valueHalf(text, &tok)
	// A fence opener has no body here, so it is stored as the text it is, as
	// before backtick values.
	_, _, _, fence := fenceOpen(line[tok.Value[0]:tok.Value[1]])
	if tok.Comment >= 0 || arrayFault(&tok) != nil || (len(tok.Elements) > 1 && tok.Array < 0) || (!fence && valueFault(&tok, line) != nil) {
		return value{}, false
	}
	// No source wrote it either, so bare text the save quotes counts as
	// quoted, as from the other setters. The author's quotes stay.
	v := cellOfTokens(&tok, line)
	for i, e := range v.els {
		switch {
		case e.mark != markBare:
		case v.kind == vCell:
			v.els[i] = newScalar(e.text)
		default:
			v.els[i] = newElement(e.text)
		}
	}
	return v, true
}

// keepMark: an overwrite keeps the quote kind the old value was written in,
// when the new text can be written that way (value-syntax.md, Canonical
// output). The kind is the one a save writes, so the answer is the same after
// a reload. A thousands number stays bare whatever it replaces, since in
// quotes Loose would read it as a number (spec.md).
func keepMark(old, now *value) {
	if old.kind != vCell || now.kind != vCell {
		return
	}
	was, el := &old.els[0], &now.els[0]
	if _, _, ok := thousandsNumber(el.text); ok {
		return
	}
	written := markBare
	if t := emitScalar(was); t != "" {
		switch {
		case t[0] == '\'':
			written = markSingle
		case t[0] == '"':
			written = markDouble
		case t[0] == '`' && was.mark == markBacktick:
			written = markBacktick
		}
	}
	var fits bool
	switch written {
	case markBare:
		return
	case markSingle:
		fits = !strings.Contains(el.text, "'")
	case markDouble:
		fits = !strings.Contains(el.text, "\"")
	default:
		fits = backtickHolds(el.text)
	}
	if fits {
		before := el.mark
		el.mark = written
		if !valueReadsBack(now) {
			el.mark = before
		}
	}
}

func cellOf(text string) value {
	return value{kind: vCell, els: []element{newScalar(text)}}
}

// chooseFence picks a backtick fence long enough that no content line closes it.
func chooseFence(content string) (byte, int) {
	maxrun := 0
	for _, line := range strings.Split(content, "\n") {
		t := strings.Trim(line, " \t")
		if t != "" && strings.Trim(t, "`") == "" && len(t) > maxrun {
			maxrun = len(t)
		}
	}
	if maxrun+1 < 3 {
		return '`', 3
	}
	return '`', maxrun + 1
}

// arrayCell is an array setter's value: written in brackets whatever its
// length, so one element is `[80]` and none is `[]`.
func arrayCell(texts []string) value {
	els := make([]element, len(texts))
	for i, t := range texts {
		els[i] = newElement(t)
	}
	return value{kind: vArray, els: els}
}

// New returns a fresh document with no bindings - the start point for
// schema-driven generation. Set values, then ToCanonical().
func New() *Document {
	return Parse("")
}

func (d *Document) newChild(parent int, name, nameSrc string, v value) int {
	// A list written stacked would get the child after its elements, which
	// reloads as E001, so it goes inline.
	if stacks(&d.arena[parent]) && unstack(&d.arena[parent]) {
		d.refile(parent)
	}
	idx := len(d.arena)
	// Hand-written files separate top-level sections with a blank line;
	// writer-built ones do the same (the emitter never blanks line 1).
	d.arena = append(d.arena, nodeData{
		name: name, nameSrc: spelled(name, nameSrc), value: v, parent: parent,
		blankBefore: parent == root,
	})
	d.arena[parent].children = append(d.arena[parent].children, idx)
	if ix := d.index.Load(); ix != nil {
		ix.append(nameKey(parent, name), idx)
	}
	// Kept lines that end the block stay where they were, so the new field goes after the last of them, as a reload files them. The comments after it stay at the end, and so does a kept line the settle wrote as a comment, since a reload reads it as one.
	var tail *[]lead
	if parent == root {
		tail = &d.orphans
	} else if t := d.arena[parent].trivia; t != nil {
		tail = &t.inside
	}
	if tail != nil {
		k := len(*tail) - 1
		for k >= 0 && strings.HasPrefix((*tail)[k].text, "#") {
			k--
		}
		if k >= 0 {
			lines := append([]lead(nil), (*tail)[:k+1]...)
			*tail = append([]lead(nil), (*tail)[k+1:]...)
			restep(*tail)
			d.arena[idx].trivMut().leading = lines
		}
	}
	// Kept lines went above the field, so what's under them stays as built.
	kept := d.arena[idx].trivia != nil
	kids := d.arena[parent].children
	last := len(kids) - 1
	// ownTail first, since blankAfterBlock can walk a long child list. A kept line under the field above leaves it all as built too.
	if last > 0 && ownTail(&d.arena[kids[last-1]]) && allComments(d.arena[kids[last-1]].after()) && setOffTail(d.arena, kids[:last], last-1, d.blankAfterBlock(parent)) {
		blankOver(&d.arena[idx])
	}
	if !kept && last < 1 {
		last = 1
	}
	d.settle(parent, last)
	return idx
}

// blankAfterBlock is blankUnder for a node's whole block, read from the tree.
func (d *Document) blankAfterBlock(n int) bool {
	for n != root {
		for _, l := range d.arena[n].after() {
			if l.blankBefore {
				return true
			}
		}
		kids := d.arena[d.arena[n].parent].children
		if kids[len(kids)-1] != n {
			pos := 0
			for pos < len(kids)-1 && kids[pos] != n {
				pos++
			}
			// A blank above a dotted line is on its last name by now, so a header with one right under it counts, or the answer would change with a save (2026122615410347).
			return blankUnder(d.arena, kids, pos, false) || blankInside(d.arena, kids[pos+1])
		}
		n = d.arena[n].parent
	}
	return blankFooter(d.orphans)
}

// CheckSetPath reports whether a setter could write at this path, and why not
// when it could not, so a consumer's error message need not guess. SetOk
// means the same validation place() runs would pass; nothing is created. It
// gives only the path reasons, SetBadPath to SetUnderArray. A setter can still
// refuse its value on a SetOk path, and its own status says why.
func (d *Document) CheckSetPath(path string) SetStatus {
	d.ready()
	scan, err := scanLookup(path)
	if err != nil {
		return SetBadPath
	}
	r, _ := d.probeWrite(scan)
	return r
}

// probeWrite is the validation walk CheckSetPath and place share. The returned
// trail records where each segment ended up - -1 from the point the path falls
// off the existing tree - so place can create from exactly there instead of
// scanning the path and walking the tree a second time.
func (d *Document) probeWrite(scan pathScan) (SetStatus, []int) {
	if scan.hasValue {
		return SetValueInPath, nil
	}
	if len(scan.segments) == 0 {
		return SetBadPath, nil
	}
	// Writer side of the load-time nesting cap: never create deeper.
	if len(scan.segments) > MaxDepth {
		return SetTooDeep, nil
	}
	// The probe walk place() validates with: once it falls off the existing
	// tree, a later `(k)` can never match (fresh intermediates are created
	// childless), so an index segment past that point is unresolvable.
	trail := make([]int, 0, len(scan.segments))
	probe, alive := root, true
	for i := range scan.segments {
		seg := &scan.segments[i]
		if seg.star {
			return SetWildcard, nil
		}
		switch {
		case seg.sel == nil:
			if alive {
				// A write agrees with the read after it, which would say
				// Multiple, so it never picks one instance for the caller.
				m := d.childrenNamed(probe, seg.name)
				if len(m) > 1 {
					return SetMultiple, nil
				}
				alive = false
				if len(m) > 0 {
					probe, alive = m[0], true
				}
			}
		case seg.sel.kind == selByValue:
			if alive {
				want := seg.sel.value
				alive = false
				found := 0
				for _, c := range d.childrenNamed(probe, seg.name) {
					if singleScalar(&d.arena[c].value) && dispKey(&d.arena[c].value) == want {
						if found++; found > 1 {
							return SetMultiple, nil
						}
						probe, alive = c, true
					}
				}
			}
		case seg.sel.kind == selByIndex:
			if !alive {
				return SetNoSuchIndex, nil
			}
			matches := d.childrenNamed(probe, seg.name)
			if seg.sel.index >= uint64(len(matches)) {
				return SetNoSuchIndex, nil
			}
			probe = matches[seg.sel.index]
		default:
			return SetWildcard, nil
		}
		if alive {
			trail = append(trail, probe)
		} else {
			trail = append(trail, -1)
		}
	}
	// Nothing is created until every segment the write would create is known
	// to read back: the name through the name escaper, an instance selector
	// as the value it binds, and the first under a field that takes a field
	// under it, which an array does not (E028). These come after the walk, so
	// a reason it finds further on still wins.
	for i := range scan.segments {
		if trail[i] >= 0 {
			continue
		}
		if i > 0 && trail[i-1] >= 0 && d.arena[trail[i-1]].value.kind == vArray {
			return SetUnderArray, nil
		}
		seg := &scan.segments[i]
		if !nameReadsBack(seg.name) {
			return SetBadPath, nil
		}
		if seg.sel != nil && seg.sel.kind == selByValue {
			v := cellOf(seg.sel.value)
			if !valueReadsBack(&v) {
				return SetBadPath, nil
			}
		}
	}
	return SetOk, trail
}

// writeTarget is the node a write at this path lands on when it is already
// there.
func (d *Document) writeTarget(path string) (int, bool) {
	scan, err := scanLookup(path)
	if err != nil {
		return 0, false
	}
	reason, trail := d.probeWrite(scan)
	if reason != SetOk || len(trail) == 0 || trail[len(trail)-1] < 0 {
		return 0, false
	}
	return trail[len(trail)-1], true
}

// place walks (creating as needed) to the node a write targets. A name with no
// selector hits its one instance (or a new one); a (value) selector selects the
// matching instance or creates it; (k) must already exist. A step that matches
// more than one instance is refused (SetMultiple). A status other than SetOk
// means the path is unusable for a write, with the reason CheckSetPath gives.
// Validation runs first, so a doomed path leaves no half-created
// intermediates behind. A setter creating a field deals with the kept lines
// of its name, as setChild says.
func (d *Document) place(path string, setter bool) (int, SetStatus) {
	scan, err := scanLookup(path)
	if err != nil {
		return 0, SetBadPath
	}
	checked, trail := d.probeWrite(scan)
	if checked != SetOk {
		return 0, checked
	}
	cur := root
	for i := range scan.segments {
		seg := &scan.segments[i]
		// The probe already resolved every segment that exists; only the tail
		// it fell off has anything to create.
		if trail[i] >= 0 {
			cur = trail[i]
			continue
		}
		var v value
		switch {
		case seg.sel == nil:
			v = value{kind: vEmpty}
		case seg.sel.kind == selByValue:
			v = cellOf(seg.sel.value)
		case seg.sel.kind == selByIndex:
			// Unreachable: probeWrite refuses a wildcard outright and an
			// unresolvable index, so neither reaches an empty trail slot.
			// Belt only.
			return 0, SetNoSuchIndex
		default:
			return 0, SetWildcard
		}
		if setter {
			cur = d.setChild(cur, seg.name, seg.nameSrc, v, path)
		} else {
			cur = d.newChild(cur, seg.name, seg.nameSrc, v)
		}
	}
	return cur, SetOk
}

// setChild: a setter creating a field writes the kept lines of its name in
// the block as comments, and with no other field of that name the new one
// goes right under the first of them (design.md, Kept lines under edits).
func (d *Document) setChild(parent int, name, nameSrc string, v value, path string) int {
	alone := len(d.childrenNamed(parent, name)) == 0
	owed := d.keptOwed
	var node int
	if at, ok := d.commentOutKept(parent, name, path, alone); ok {
		node = d.newChildUnder(parent, name, nameSrc, v, at)
	} else {
		node = d.newChild(parent, name, nameSrc, v)
	}
	d.refileNoted(parent, owed)
	return node
}

// refileNoted: a kept line a setter wrote as a comment is filed as the
// comment a reload reads it as, so a run a blank sets off from the field
// below is the line above's, not the field's (2026111623445822).
func (d *Document) refileNoted(parent, owed int) {
	if d.keptOwed != owed {
		settlePairs(d.arena, parent, 0)
	}
}

func (d *Document) setValue(path string, v value) SetStatus {
	return d.setValueAs(path, v, true)
}

// refuse: a refused value still answers with the path's reason when the path
// is wrong too, as CheckSetPath would. Asked only once a write has failed, so
// one that applies walks the path once.
func (d *Document) refuse(path string, why SetStatus) SetStatus {
	if bad := d.CheckSetPath(path); bad != SetOk {
		return bad
	}
	return why
}

// setValueAs is setValue, saying whether an overwrite keeps the old value's
// quote kind. A literal says its own quotes, so it does not.
func (d *Document) setValueAs(path string, v value, keepQuotes bool) SetStatus {
	if !valueReadsBack(&v) {
		why := SetNoReadBack
		switch {
		case !valueIsUtf8(&v):
			why = SetNotUtf8
		case v.kind == vRaw && !fenceReadsBack(v.raw):
			why = SetBadRawInfo
		case v.kind == vRaw:
			why = SetBadRawBody
		}
		return d.refuse(path, why)
	}
	if d.probe {
		return SetOk
	}
	fresh := len(d.arena)
	// A field with lines under it takes one plain value or none (E028).
	// writeTarget finds it only on a path that checks Ok.
	if v.kind == vArray {
		if n, ok := d.writeTarget(path); ok && len(d.arena[n].children) != 0 {
			return SetHasChildren
		}
	}
	// A new instance with a value one already has would fold into that one,
	// so the set is a set of that one, which leaves its lines be.
	idx, st := d.sameInstance(path, &v), SetOk
	if idx < 0 {
		idx, st = d.place(path, true)
	}
	if st != SetOk {
		return st
	}
	if keepQuotes {
		keepMark(&d.arena[idx].value, &v)
	}
	// A list written stacked stays stacked, as an overwrite keeps quotes,
	// unless there is nothing left to stack.
	stacked := stacks(&d.arena[idx]) && v.kind == vArray && len(v.els) != 0
	d.arena[idx].value = v
	d.arena[idx].src = nil // written value has no source spelling
	// No longer the list the lines among its elements sat in.
	if unstack(&d.arena[idx]) {
		d.refile(idx)
	}
	d.arena[idx].starList = stacked
	// place has already done it for a field it created. After the unstack,
	// so a line of its name from among the items, now above it, is a
	// comment too.
	if idx < fresh && d.keptOwed > 0 {
		owed := d.keptOwed
		d.commentOutKept(d.arena[idx].parent, d.arena[idx].name, path, false)
		d.refileNoted(d.arena[idx].parent, owed)
	}
	// An empty binding or a raw block can put a fence after an empty sibling of its name, and a stacked list can take a later sibling's kept array line on a reload.
	fenceSide := v.kind == vEmpty || v.kind == vRaw || stacks(&d.arena[idx])
	parent, name := d.arena[idx].parent, d.arena[idx].name
	d.collapseDup(idx)
	if fenceSide {
		d.settleFenceName(parent, name)
	}
	settleFirstBlank(d.arena, &d.orphans)
	d.resettleKept()
	return SetOk
}

// sameInstance is the instance a write of v at path would fold into: one with
// that value, beside the one a (value) selector at the end of the path would
// make. -1 when the selector finds one, or the path is not Ok.
func (d *Document) sameInstance(path string, v *value) int {
	scan, err := scanLookup(path)
	if err != nil || len(scan.segments) == 0 {
		return -1
	}
	last := &scan.segments[len(scan.segments)-1]
	if last.sel == nil || last.sel.kind != selByValue {
		return -1
	}
	st, trail := d.probeWrite(scan)
	if st != SetOk || trail[len(trail)-1] >= 0 {
		return -1
	}
	parent := root
	if n := len(trail); n > 1 {
		if parent = trail[n-2]; parent < 0 {
			return -1
		}
	}
	for _, c := range d.childrenNamed(parent, last.name) {
		if mergeEq(d.arena[c].name, &d.arena[c].value, last.name, v) {
			return c
		}
	}
	return -1
}

// keptAt is where a lead sits: its list, the node that list is on, and its
// place in it.
type keptAt struct {
	site  site
	owner int
	k     int
}

// commentOutKept: a setter writing a field writes every kept line of its
// name in the block as a comment with a note, the one heading the field
// included, so a hand fix of one later never gives Multiple (design.md, Kept
// lines under edits). Each is no longer owed. With anchor, the first one is
// where a new field goes, and is returned, and the kept lines under it go
// under that field. Any other with a kept line under it stays, since as a
// comment it would leave that line under the field above.
func (d *Document) commentOutKept(parent int, name, path string, anchor bool) (keptAt, bool) {
	var first keptAt
	found := false
	if d.keptOwed == 0 {
		return first, false
	}
	for _, kn := range d.keptNamed(parent, name) {
		leads := *d.leadsMut(kn.at.site, kn.at.owner)
		k := kn.at.k
		misplaced, fields := false, false
		for _, l := range leads[k+1 : k+1+runUnder(leads, k)] {
			if strings.HasPrefix(l.text, " ") || strings.HasPrefix(l.text, "\t") {
				misplaced = true
			} else if !strings.HasPrefix(l.text, "#") {
				fields = true
			}
		}
		// A misplaced line under it is filed by its own text, so it cannot
		// move with it either.
		if misplaced {
			continue
		}
		if anchor && !found {
			first, found = kn.at, true
		} else if fields {
			continue
		}
		noteLead(&leads[k], path, kn.code, kn.msg)
		if d.keptOwed > 0 {
			d.keptOwed--
		}
	}
	return first, found
}

type keptName struct {
	at        keptAt
	code, msg string
}

// keptNamed is the kept lines naming just `name` in the block under parent,
// in the order they are written, each with the fault the load gave it.
func (d *Document) keptNamed(parent int, name string) []keptName {
	var out []keptName
	scan := func(st site, owner int, leads []lead) {
		for k := range leads {
			if code, msg, ok := keptNaming(&leads[k], name); ok {
				out = append(out, keptName{keptAt{st, owner, k}, code, msg})
			}
		}
	}
	for _, c := range d.arena[parent].children {
		scan(siteLeading, c, d.arena[c].leading())
		scan(siteAfter, c, d.arena[c].after())
	}
	scan(siteInside, parent, d.arena[parent].inside())
	if parent == root {
		scan(siteOrphans, root, d.orphans)
	}
	return out
}

func (d *Document) leadsMut(st site, owner int) *[]lead {
	if st == siteOrphans {
		return &d.orphans
	}
	t := d.arena[owner].trivMut()
	switch st {
	case siteLeading:
		return &t.leading
	case siteInside:
		return &t.inside
	case siteHead:
		return &t.head
	default:
		return &t.after
	}
}

// newChildUnder is a new field right under the kept line at `at`, which a
// setter just wrote as a comment. The lines written under that line go under
// the field, where a reload files them.
func (d *Document) newChildUnder(parent int, name, nameSrc string, v value, at keptAt) int {
	if stacks(&d.arena[parent]) && unstack(&d.arena[parent]) {
		d.refile(parent)
	}
	leads := d.leadsMut(at.site, at.owner)
	all := *leads
	k := at.k
	end := k + 1 + runUnder(all, k)
	line := []lead{all[k]}
	under := append([]lead(nil), all[k+1:end]...)
	rest := append([]lead(nil), all[end:]...)
	head := append([]lead(nil), all[:k]...)
	for i := range under {
		if under[i].depth > 0 {
			under[i].depth--
		}
	}
	restep(under)
	// Above the field, what was written before the line. After a sibling,
	// that stays with the sibling and the settle below moves it.
	var leading, after []lead
	if at.site == siteAfter {
		*leads = head
		leading, after = line, rest
	} else {
		leading = append(head, line...)
		if at.site == siteLeading {
			restep(rest)
		}
		*leads = rest
	}
	kids := d.arena[parent].children
	pos := len(kids)
	if at.site == siteLeading || at.site == siteAfter {
		for p, c := range kids {
			if c != at.owner {
				continue
			}
			pos = p
			if at.site == siteAfter {
				pos++
			}
			break
		}
	}
	idx := len(d.arena)
	d.arena = append(d.arena, nodeData{
		name: name, nameSrc: spelled(name, nameSrc), value: v, parent: parent,
		trivia: &trivia{leading: leading, after: after, inside: under},
	})
	kids = append(kids, 0)
	copy(kids[pos+1:], kids[pos:])
	kids[pos] = idx
	d.arena[parent].children = kids
	// No other field of this name, so the index order holds.
	if ix := d.index.Load(); ix != nil {
		ix.append(nameKey(parent, name), idx)
	}
	d.settle(parent, pos)
	return idx
}

// collapseDup: a written value may now collide with a same-named sibling under
// the in-file merge rule; fold the pair the way a reparse would (earlier
// sibling survives, later one folds children and trivia in) so Writer output
// stays a formatter fixpoint.
func (d *Document) collapseDup(node int) {
	parent := d.arena[node].parent
	me := &d.arena[node]
	other := -1
	for _, c := range d.childrenNamed(parent, me.name) {
		o := &d.arena[c]
		if c != node && mergeEq(o.name, &o.value, me.name, &me.value) {
			other = c
			break
		}
	}
	if other < 0 {
		return
	}
	pos := func(n int) int {
		for i, c := range d.arena[parent].children {
			if c == n {
				return i
			}
		}
		return int(^uint(0) >> 1)
	}
	survivor, loser := other, node
	if pos(node) < pos(other) {
		survivor, loser = node, other
	}
	at := pos(loser)
	// The data does not change, so the kept lines beside the loser stay
	// where they were, as a remove leaves them. Only the comments written
	// against it go with it.
	below := blankUnder(d.arena, d.arena[parent].children, pos(survivor), false)
	left, blank := besideKept(&d.arena[loser], false)
	tail := ownTail(&d.arena[loser])
	moved := append([]int(nil), d.arena[loser].children...)
	cut := len(d.arena[survivor].children)
	foldNodeInto(d.arena, survivor, loser)
	sortItemLines(&d.arena[survivor])
	ownBlank(&d.arena[survivor])
	keep := d.arena[parent].children[:0]
	for _, c := range d.arena[parent].children {
		if c != loser {
			keep = append(keep, c)
		}
	}
	d.arena[parent].children = keep
	if tail {
		setOffTails(d.arena, parent, map[int]bool{survivor: true})
	}
	d.adopt(d.heirAt(parent, at), left, blank)
	d.settle(parent, 1)
	if ix := d.index.Load(); ix != nil {
		ix.unlink(nameKey(parent, d.arena[loser].name), loser)
		for _, k := range moved {
			name := d.arena[k].name
			ix.unlink(nameKey(loser, name), k)
			ix.append(nameKey(survivor, name), k)
		}
	}
	d.foldDupsBelow(survivor, cut, below)
}

// settleFenceName is the write-side twin of settleFenceTrailing: only the
// written name's instances can change, and walking them off the index keeps a
// write off the rest of the block.
func (d *Document) settleFenceName(parent int, name string) {
	joined := d.joinFenceName(parent, name)
	if joined < 0 {
		return
	}
	keep := d.arena[parent].children[:0]
	for _, k := range d.arena[parent].children {
		if k != joined {
			keep = append(keep, k)
		}
	}
	d.arena[parent].children = keep
}

// joinFenceName is settleFenceName, but for a list that joined an empty
// binding: the caller takes that one out of the parent's list. There's one at
// most, since the binding isn't empty after it, and -1 is none.
func (d *Document) joinFenceName(parent int, name string) int {
	joined := -1
	empty := -1
	var lists []int
	for _, c := range d.childrenNamed(parent, name) {
		unstackJoined(d.arena, lists, c)
		if stacks(&d.arena[c]) {
			lists = append(lists, c)
		}
		nd := &d.arena[c]
		switch {
		case empty >= 0 && nd.value.kind == vRaw && nd.trailing() != "":
			trailingToLeading(nd)
		case empty >= 0 && stacks(nd):
			if !foldListIntoEmpty(d.arena, empty, c) {
				continue
			}
			joined = c
			if ix := d.index.Load(); ix != nil {
				ix.unlink(nameKey(parent, name), c)
				// The binding had no fields, so all of them came over.
				for _, k := range d.arena[empty].children {
					kn := d.arena[k].name
					ix.unlink(nameKey(c, kn), k)
					ix.append(nameKey(empty, kn), k)
				}
			}
		case nd.value.isEmpty() && empty < 0:
			empty = c
		}
	}
	return joined
}

// settle is settleBlock, dropping the name index when a list joined an empty
// binding, since that moves fields to another parent.
func (d *Document) settle(n, from int) {
	if settleBlock(d.arena, n, from) {
		d.index.Store(nil)
	}
}

// foldDupsBelow: folding moves the loser's children up a level, where they can
// collide with the survivor's own. The parser's fold is depth-first for the
// same reason; only a node that just received children can hold a new pair.
//
// The children from cut on are the loser's, and below is whether a blank was under the survivor's own, which the load knows from the lines (2026122423582462).
func (d *Document) foldDupsBelow(start, cut int, below bool) {
	type joined struct {
		node, cut int
		below     bool
	}
	stack := []joined{{start, cut, below}}
	for len(stack) > 0 {
		at := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		parent := at.node
		kids := d.arena[parent].children
		// The settle above can have joined a list away.
		mine := kids
		if at.cut < len(mine) {
			mine = kids[:at.cut]
		}
		ends := map[int]bool{}
		for j, k := range mine {
			if blankUnder(d.arena, mine, j, at.below) {
				ends[k] = true
			}
		}
		d.arena[parent].children = nil
		first := make(map[uint64]slot, len(kids))
		keep := make([]int, 0, len(kids))
		// What a folded node leaves, as in collapseDup, for the next node
		// that stays.
		var left []lead
		blank := false
		tails := map[int]bool{}
		if n := len(mine); n > 0 && setOffTail(d.arena, mine, n-1, at.below) {
			tails[mine[n-1]] = true
		}
		for k, c := range kids {
			h := mergeHash(d.arena[c].name, &d.arena[c].value)
			if survivor, ok := slotFirstMatch(first, h, func(x int) bool {
				return mergeEq(d.arena[x].name, &d.arena[x].value, d.arena[c].name, &d.arena[c].value)
			}); ok {
				var lines []lead
				lines, blank = besideKept(&d.arena[c], blank)
				left = append(left, lines...)
				if ownTail(&d.arena[c]) {
					tails[survivor] = true
				}
				moved := append([]int(nil), d.arena[c].children...)
				had := len(d.arena[survivor].children)
				foldNodeInto(d.arena, survivor, c)
				sortItemLines(&d.arena[survivor])
				ownBlank(&d.arena[survivor])
				if ix := d.index.Load(); ix != nil {
					ix.unlink(nameKey(parent, d.arena[c].name), c)
					for _, k := range moved {
						name := d.arena[k].name
						ix.unlink(nameKey(c, name), k)
						ix.append(nameKey(survivor, name), k)
					}
				}
				stack = append(stack, joined{survivor, had, ends[survivor]})
			} else {
				slotInsert(first, h, c)
				if k == at.cut {
					openAgain(d.arena[c].leading())
				}
				d.adopt(heir{kind: heirNext, node: c, above: dead}, left, blank)
				left, blank = nil, false
				keep = append(keep, c)
			}
		}
		d.arena[parent].children = keep
		setOffTails(d.arena, parent, tails)
		d.adopt(heir{kind: heirLast, node: parent}, left, blank)
		d.settle(parent, 1)
	}
}

// targetsAt returns the real nodes a path reaches, every node behind a
// wildcard slot included, for the calls that act on the whole match. NotFound
// when there are none, so a wildcard whose slots all miss is NotFound here,
// unlike ReadCount.
func (d *Document) targetsAt(path string) ([]int, Status) {
	r, ok := d.resolveGroup(path)
	if !ok {
		return nil, BadPath
	}
	var found []int
	switch r.kind {
	case resOne:
		found = []int{r.one}
	case resMany:
		found = r.many
	case resSlots:
		for _, s := range r.slots {
			if s >= 0 {
				found = append(found, s)
			}
		}
	}
	if len(found) == 0 {
		return nil, NotFound
	}
	return found, Good
}

// lineOfOne is a read's Line for a target list: set when it is one node.
func (d *Document) lineOfOne(targets []int) int {
	if len(targets) != 1 {
		return 0
	}
	return d.arena[targets[0]].line
}

// Exists is true when the path resolves to at least one real node.
func (d *Document) Exists(path string) bool {
	d.ready()
	return d.ReadExists(path).Value
}

// ReadExists is Exists with a status: Good when it is true, NotFound when the
// path reaches no real node, or BadPath when it cannot be read as a path.
// Line is set when the path reaches one node.
func (d *Document) ReadExists(path string) Read[bool] {
	d.ready()
	t, st := d.targetsAt(path)
	if st != Good {
		return Read[bool]{Status: st}
	}
	return Read[bool]{Value: true, Status: Good}.at(d.lineOfOne(t), nil)
}

// Remove deletes the node(s) at a path (with their subtrees); returns how many.
// Lines kept as written beside a node stay where they were, and a field opened
// only by the lines under it goes with the last of them.
// A removed node's storage is not reclaimed, so a process that adds and removes in a loop grows by a few hundred bytes a pair. Reloading the canonical text gives it back.
func (d *Document) Remove(path string) int {
	d.ready()
	return d.TryRemove(path).Value
}

// TryRemove is Remove with a status: Good, NotFound when the path reaches no
// real node, or BadPath when it cannot be read as a path, which removes
// nothing. Line is set when the path reached one node.
func (d *Document) TryRemove(path string) Read[int] {
	d.ready()
	targets, status := d.targetsAt(path)
	// A miss still settles below, as it always has.
	if status == BadPath {
		return Read[int]{Status: status}
	}
	line := d.lineOfOne(targets)
	// Mark first, rebuild each touched child list once. Dropping one target at
	// a time rebuilt the same list once per target, which is quadratic when a
	// path matches many siblings.
	type pair struct{ node, parent int }
	pairs := make([]pair, 0, len(targets))
	for _, t := range targets {
		p := d.arena[t].parent
		// A node already marked would pass dead into the rebuild below as an
		// index, so skip it rather than trust resolve never to name one twice.
		if p == dead {
			continue
		}
		if d.keptOwed > 0 {
			d.keptOwed -= d.taken(t)
			if d.keptOwed < 0 {
				d.keptOwed = 0
			}
		}
		if ix := d.index.Load(); ix != nil {
			ix.unlink(nameKey(p, d.arena[t].name), t)
		}
		d.arena[t].parent = dead
		pairs = append(pairs, pair{t, p})
	}
	// Rebuilding a list puts back the parent of every node it drops, so a mark
	// still standing is also the answer to "has this parent been done yet" -
	// no separate pass to dedupe the parents.
	var pl places
	for _, pr := range pairs {
		if d.arena[pr.node].parent != dead {
			continue
		}
		// A list written stacked for the fields under it stays stacked: a
		// remove only takes lines away.
		stacked := stacks(&d.arena[pr.parent])
		// Off the parent while it is rebuilt, as in Rust, so adopt finds
		// no place to file at; the settle below files the whole list.
		old := d.arena[pr.parent].children
		d.arena[pr.parent].children = nil
		kids := old[:0]
		var left []lead
		// The blank above what went, for the next line left in its place.
		blank := false
		for _, c := range old {
			if d.arena[c].parent == dead {
				d.arena[c].parent = pr.parent
				var mine []lead
				mine, blank = besideKept(&d.arena[c], blank)
				left = append(left, mine...)
			} else {
				d.adopt(heir{kind: heirNext, node: c, above: dead}, left, blank)
				left, blank = nil, false
				kids = append(kids, c)
			}
		}
		d.arena[pr.parent].children = kids
		d.arena[pr.parent].starList = d.arena[pr.parent].starList || stacked
		// The next merge has a stacked list to put in brackets.
		d.bracketed = d.bracketed && !stacked
		d.adoptBy(heir{kind: heirLast, node: pr.parent}, left, blank, &pl)
		// The lines around what went are filed as a reload files them.
		settlePairs(d.arena, pr.parent, 0)
		settleHead(d.arena, pr.parent)
	}
	// A field opened only by the lines under it goes with the last of them,
	// and its own kept line stays where it was (escblock).
	open := make([]int, 0, len(pairs))
	for _, pr := range pairs {
		open = append(open, pr.parent)
	}
	emptied := append([]int(nil), open...)
	// Marked as above, and out of the lists in one pass at the end. One at the
	// end of its list comes off at once, so that way the last child is a real one.
	var gone []pair
	var holed []int
	held := heldLeads{}
	for len(open) > 0 {
		p := open[len(open)-1]
		open = open[:len(open)-1]
		pp := d.arena[p].parent
		if p == root || pp == dead || len(d.arena[p].children) != 0 {
			continue
		}
		d.unhold(heldSpot{p, spotLeading}, held)
		if !openedByKept(&d.arena[p]) {
			continue
		}
		at := pl.slot(d.arena, p)
		if at < 0 {
			continue
		}
		d.unhold(heldSpot{p, spotInside}, held)
		t := d.arena[p].trivMut()
		left := t.leading
		for _, l := range append(t.head, t.inside...) {
			l.depth++
			left = append(left, l)
		}
		left = append(left, t.after...)
		t.leading, t.head, t.inside, t.after = nil, nil, nil, nil
		if ix := d.index.Load(); ix != nil {
			ix.unlink(nameKey(pp, d.arena[p].name), p)
		}
		stacked := stacks(&d.arena[pp])
		d.arena[pp].starList = d.arena[pp].starList || stacked
		d.bracketed = d.bracketed && !stacked
		d.arena[p].parent = dead
		gone = append(gone, pair{p, pp})
		next := pl.nextKept(d.arena, pp, at+1)
		if pl.at != nil {
			pl.at[p] = next
		}
		kids := d.arena[pp].children
		for len(kids) > 0 && d.arena[kids[len(kids)-1]].parent == dead {
			kids = kids[:len(kids)-1]
		}
		d.arena[pp].children = kids
		to := heir{kind: heirLast, node: pp}
		if next < len(kids) {
			holed = append(holed, pp)
			to = heir{kind: heirNext, node: kids[next], above: pp}
			for k := at - 1; k >= 0; k-- {
				if d.arena[kids[k]].parent != dead {
					to.above = kids[k]
					break
				}
			}
		}
		tail := held[heldSpot{p, spotAfter}]
		delete(held, heldSpot{p, spotAfter})
		d.handOn(to, left, tail, len(open) > 0, held, &pl)
		open = append(open, pp)
		emptied = append(emptied, pp)
	}
	for spot := range held {
		d.unhold(spot, held)
	}
	d.dropDead(holed)
	// An empty binding that lost its last field takes a stacked list of its
	// name after it, and a list that lost its last field goes in brackets
	// there, as a reload reads them (2026100520243961).
	sort.Ints(emptied)
	holed = nil
	// A second look at one name finds nothing new, unless a list joined.
	type named struct {
		parent int
		name   string
	}
	done := map[named]bool{}
	for k, p := range emptied {
		if k > 0 && emptied[k-1] == p {
			continue
		}
		nd := &d.arena[p]
		if p == root || nd.parent == dead || len(nd.children) != 0 || (nd.value.kind != vEmpty && nd.value.kind != vArray) {
			continue
		}
		key := named{nd.parent, nd.name}
		if done[key] {
			continue
		}
		if c := d.joinFenceName(key.parent, key.name); c >= 0 {
			d.arena[c].parent = dead
			gone = append(gone, pair{c, key.parent})
			holed = append(holed, key.parent)
		} else {
			done[key] = true
		}
	}
	d.dropDead(holed)
	for _, g := range gone {
		d.arena[g.node].parent = g.parent
	}
	settleFirstBlank(d.arena, &d.orphans)
	d.resettleKept()
	return Read[int]{Value: len(targets), Status: status}.at(line, nil)
}

// dropDead takes what TryRemove marked out of the child lists of parents.
func (d *Document) dropDead(parents []int) {
	sort.Ints(parents)
	for i, p := range parents {
		if i > 0 && parents[i-1] == p {
			continue
		}
		keep := d.arena[p].children[:0]
		for _, c := range d.arena[p].children {
			if d.arena[c].parent != dead {
				keep = append(keep, c)
			}
		}
		d.arena[p].children = keep
	}
}

// handOn is adopt for TryRemove, where the blocks that go one after another
// hand their lines to one place. tail is what was held of the last list in
// lines, and more says that others may go.
func (d *Document) handOn(to heir, lines []lead, tail [][]lead, more bool, held heldLeads, pl *places) {
	spot := heldSpot{to.node, spotLeading}
	switch {
	case to.kind == heirNext:
		if to.above != dead {
			d.unhold(heldSpot{to.above, spotAfter}, held)
		}
	case to.node == root:
		spot.spot = spotFooter
	default:
		spot.spot = spotInside
		if kids := d.arena[to.node].children; len(kids) > 0 {
			spot = heldSpot{kids[len(kids)-1], spotAfter}
		}
	}
	// The tail can stay held only at the end of the list it goes to. The
	// comments that end it go below with a misplaced line.
	stays := len(tail) > 0 && (spot.spot == spotAfter || spot.spot == spotInside)
	if stays && strings.HasPrefix(tail[0][len(tail[0])-1].text, "#") {
		for k := range lines {
			if strings.HasPrefix(lines[k].text, " ") || strings.HasPrefix(lines[k].text, "\t") {
				stays = false
				break
			}
		}
	}
	if stays {
		d.unhold(spot, held)
	} else {
		lines = partsInOrder(lines, tail)
	}
	below := d.adoptHere(to, lines, false)
	if stays {
		held[spot] = tail
	}
	if more {
		d.hold(spot, held)
	}
	if len(below) > 0 {
		d.handOn(d.heirBelow(to.node, pl), below, nil, more, held, pl)
	}
}

// hold sets aside the end of a lead list that no line put above it can change.
func (d *Document) hold(spot heldSpot, held heldLeads) {
	list := d.spotList(spot.node, spot.spot)
	if at := stillFrom(*list, spot.spot == spotAfter || spot.spot == spotInside); at < len(*list) {
		held[spot] = append(held[spot], (*list)[at:])
		*list = (*list)[:at:at]
	}
}

// unhold puts back what hold set aside.
func (d *Document) unhold(spot heldSpot, held heldLeads) {
	if parts, ok := held[spot]; ok {
		delete(held, spot)
		list := d.spotList(spot.node, spot.spot)
		*list = partsInOrder(*list, parts)
	}
}

// adoptFolded: a load's fold hands on what the later instance leaves, as a
// setter's fold does (collapseDup): the kept lines read beside it, with the
// comments before them, and the blank above it go to the next sibling read
// after them, or the end of the block, through adopt. The comments written
// against it stay with the node it joined. The load settles every block after
// this. folded holds the node each fold or re-mention joined, its line, and
// its blank.
func (d *Document) adoptFolded(folded []foldRec) {
	sort.Slice(folded, func(a, b int) bool {
		x, y := folded[a], folded[b]
		if x.node != y.node {
			return x.node < y.node
		}
		return x.line < y.line
	})
	var pl places
	// All first, since 2 folds can fill one place.
	var moves []foldMove
	for x := 0; x < len(folded); {
		c := folded[x].node
		y := x
		for y < len(folded) && folded[y].node == c {
			y++
		}
		each := folded[x:y]
		x = y
		// Every line that binds to a node already there is here, so a file
		// that re-opens many blocks has many with nothing to hand on, and
		// those may cost no more than this test.
		a, b, ok := foldedFrom(&d.arena[c])
		owes := false
		for _, f := range each {
			owes = owes || f.blank
		}
		if ok && !owes {
			for _, l := range d.arena[c].trivia.leading[a:b] {
				if l.isKeptLine() || l.blankBefore {
					owes = true
					break
				}
			}
		}
		if !owes {
			ownBlank(&d.arena[c])
			continue
		}
		p := d.arena[c].parent
		at := pl.slot(d.arena, c)
		if at < 0 {
			continue
		}
		// What the later lines leave, as besideKept splits a node's lines: up
		// to the last kept line among them. The rest are the comments written
		// against a later line, which stay, but for the blank above them.
		if ok {
			t := d.arena[c].trivia
			end := a
			for k := b - 1; k >= a; k-- {
				if t.leading[k].isKeptLine() {
					end = k + 1
					break
				}
			}
			line := 0
			for _, l := range t.leading[a:end] {
				line = maxInt(line, l.line)
				moves = append(moves, foldMove{p, at + 1, line, []lead{l}, false})
			}
			t.leading = append(t.leading[:a], t.leading[end:]...)
			// The first comment each later line left owes its blank.
			r, first := 0, -1
			for k := a; k < b-(end-a); k++ {
				l := &t.leading[k]
				for r < len(each) && each[r].line < l.line {
					r++
				}
				if l.line == 0 || r == first {
					continue
				}
				first = r
				if l.blankBefore {
					l.blankBefore = false
					moves = append(moves, foldMove{p, at + 1, l.line, nil, true})
				}
			}
			restep(t.leading)
		}
		ownBlank(&d.arena[c])
		for _, f := range each {
			if f.blank {
				moves = append(moves, foldMove{p, at + 1, f.line, nil, true})
			}
		}
	}
	if len(moves) == 0 {
		return
	}
	placeFolded(d.arena, moves)
	// Stable, so the lines of one fold keep their order.
	sort.SliceStable(moves, func(a, b int) bool {
		if moves[a].parent != moves[b].parent {
			return moves[a].parent < moves[b].parent
		}
		if moves[a].at != moves[b].at {
			return moves[a].at < moves[b].at
		}
		return moves[a].line < moves[b].line
	})
	for k := 0; k < len(moves); {
		p, j := moves[k].parent, moves[k].at
		var group []lead
		blank := false
		for ; k < len(moves) && moves[k].parent == p && moves[k].at == j; k++ {
			group = append(group, moves[k].lines...)
			blank = blank || moves[k].blank
		}
		d.adoptBy(d.heirAt(p, j), group, blank, &pl)
	}
}

// adopt gives to the lines an edit took off a node that went, and the blank
// above it when blank is set (design.md, Lines an edit takes from their
// node). What takes its place keeps its comments against its line, and the
// lines go after them. A next sibling gets them above its comments, since a
// kept line beside what went stays above them. Past the last child they go
// after it, or inside the block, or to the footer at the top, and the blank
// goes to the first of the parent's trailing lines. With none of those it
// goes, since nothing under it is left to set off. A misplaced line has no
// level at the end of a block, so it goes to the next binding line, as a
// reload files it, with the comments after it that come before another
// misplaced line or the end.
func (d *Document) adopt(to heir, lines []lead, blank bool) {
	d.adoptBy(to, lines, blank, &places{})
}

// adoptBy is adopt in a loop, which looks its nodes up in pl.
func (d *Document) adoptBy(to heir, lines []lead, blank bool, pl *places) {
	if below := d.adoptHere(to, lines, blank); len(below) > 0 {
		d.adoptHere(d.heirBelow(to.node, pl), below, false)
	}
}

// heirBelow is what comes right after block p: the next binding line, or the
// footer.
func (d *Document) heirBelow(p int, pl *places) heir {
	for at := p; at != root; at = d.arena[at].parent {
		if k := pl.slot(d.arena, at); k >= 0 {
			up := d.arena[at].parent
			next := pl.nextKept(d.arena, up, k+1)
			if kids := d.arena[up].children; next < len(kids) {
				return heir{kind: heirNext, node: kids[next], above: at}
			}
		}
	}
	return heir{kind: heirLast, node: root}
}

// adoptHere is adopt, but for the lines that go below the block to ends, which
// it returns.
func (d *Document) adoptHere(to heir, lines []lead, blank bool) (below []lead) {
	// Above the node's comments, else above its line.
	if blank && (to.kind == heirTakes || to.kind == heirNext) {
		nd := &d.arena[to.node]
		if nd.trivia != nil && len(nd.trivia.leading) > 0 {
			nd.trivia.leading[0].blankBefore = true
		} else {
			nd.blankBefore = true
		}
	}
	switch {
	case to.kind == heirTakes:
		adoptHeir(&d.arena[to.node], lines)
	case to.kind == heirNext:
		if len(lines) == 0 {
			return nil
		}
		t := d.arena[to.node].trivMut()
		t.leading = append(lines, t.leading...)
		restep(t.leading)
		if to.above != dead {
			refilePair(d.arena, to.above, to.node)
		}
	case to.node == root:
		if blank && len(d.orphans) > 0 {
			d.orphans[0].blankBefore = true
		}
		if len(lines) == 0 {
			return nil
		}
		d.orphans = append(lines, d.orphans...)
		restep(d.orphans)
	default:
		parent := to.node
		if t := d.arena[parent].trivia; blank && t != nil && len(t.after) > 0 {
			t.after[0].blankBefore = true
		}
		for at := range lines {
			if strings.HasPrefix(lines[at].text, " ") || strings.HasPrefix(lines[at].text, "\t") {
				// A comment goes with the line after it, as a reload files
				// it: it stays above a kept field line, and goes down before
				// a misplaced line or past the last line (2026111109022600).
				rest := append([]lead(nil), lines[at:]...)
				lines = lines[:at:at]
				next := 0
				for k, l := range rest {
					if next < k {
						next = k
					}
					for next < len(rest) && strings.HasPrefix(rest[next].text, "#") {
						next++
					}
					if next < len(rest) && isField(rest[next].text) {
						lines = append(lines, l)
					} else {
						below = append(below, l)
					}
				}
				break
			}
		}
		if len(lines) > 0 {
			// Stacked with no kept line among the elements is gone on a reload,
			// so it may not decide how these lines are written.
			d.arena[parent].starList = stacks(&d.arena[parent])
			var t *trivia
			if kids := d.arena[parent].children; len(kids) > 0 {
				t = d.arena[kids[len(kids)-1]].trivMut()
				t.after = append(t.after, lines...)
				restep(t.after)
			} else {
				t = d.arena[parent].trivMut()
				t.inside = append(t.inside, lines...)
				restep(t.inside)
			}
		}
	}
	return below
}

// spotList is the lead list spot names on node n.
func (d *Document) spotList(n int, spot spotKind) *[]lead {
	if spot == spotFooter {
		return &d.orphans
	}
	t := d.arena[n].trivMut()
	switch spot {
	case spotAfter:
		return &t.after
	case spotHead:
		return &t.head
	case spotInside:
		return &t.inside
	default:
		return &t.leading
	}
}

// takeBanners takes the info block out of the lead list spot names on node
// n, where bannerSpans finds it. A line in a block that the block does not
// write is the author's, as a Schema line or an "##    Owner" line is, and
// stays where the block was. The blank that set a block off goes on the first
// line left, else on the line that followed, else on the line the list is
// above. It returns how many came off.
func (d *Document) takeBanners(n int, spot spotKind, mark string, blocks bool) int {
	list := d.spotList(n, spot)
	spans := bannerSpans(*list, mark, blocks)
	if len(spans) == 0 {
		return 0
	}
	left := make([]lead, 0, len(*list))
	k, end, owed := 0, 0, false
	for i, l := range *list {
		if k < len(spans) && spans[k][0] == i {
			end = spans[k][1]
			k++
			owed = owed || l.blankBefore
		}
		if i < end && bannerOwn(l.text, mark) {
			continue
		}
		l.blankBefore = l.blankBefore || owed
		owed = false
		left = append(left, l)
	}
	*list = left
	// What followed a block steps up to fit the run.
	restep(left)
	if owed && spot == spotLeading {
		d.arena[n].blankBefore = true
	}
	return len(spans)
}

// heirAt is the heir of what left slot at in parent's list: the sibling now
// there, else the parent.
func (d *Document) heirAt(parent, at int) heir {
	if kids := d.arena[parent].children; at < len(kids) {
		above := parent
		if at > 0 {
			above = kids[at-1]
		}
		return heir{kind: heirNext, node: kids[at], above: above}
	}
	return heir{kind: heirLast, node: parent}
}

// refile files the lines above a node as a reload files them: a run a blank
// sets off from it is the one above's. A no-op for a node not in its
// parent's list.
func (d *Document) refile(node int) {
	d.refileBy(node, &places{})
}

// refileBy is refile in a loop, which looks its nodes up in pl.
func (d *Document) refileBy(node int, pl *places) {
	k := pl.slot(d.arena, node)
	if k < 0 {
		return
	}
	above := d.arena[node].parent
	if k > 0 {
		above = d.arena[above].children[k-1]
	}
	refilePair(d.arena, above, node)
}

// SetComment attaches a leading comment line to the node at a path (creating an
// empty node if absent, so a section can be annotated). A missing '#' is added,
// and trailing whitespace comes off the way the load takes it, so text that is
// blank leaves a bare '#'. Text holding a line break is refused
// (SetBadComment): a comment is one line, and keeping only the first would
// drop the rest with nothing to say so. Text that is not valid UTF-8 is
// SetNotUtf8.
func (d *Document) SetComment(path, text string) SetStatus {
	d.ready()
	line, ok := commentLine(text)
	if !ok {
		why := SetBadComment
		if !utf8.ValidString(text) {
			why = SetNotUtf8
		}
		return d.refuse(path, why)
	}
	idx, st := d.place(path, false)
	if st != SetOk {
		return st
	}
	d.pushComment(idx, line)
	return SetOk
}

// pushComment puts a comment line right above a node, after any already
// there.
func (d *Document) pushComment(idx int, text string) {
	// The node's own blank moves above the new comment; otherwise the blank
	// would separate the comment from what it annotates. The lines already
	// above the node are written above its blank, so they stay there, a kept
	// line's comments included (2026111022100191).
	nd := &d.arena[idx]
	l := plainLead(text)
	t := nd.trivMut()
	l.blankBefore = nd.blankBefore
	nd.blankBefore = false
	t.leading = append(t.leading, l)
	settleFirstBlank(d.arena, &d.orphans)
	d.resettleKept()
}

// Comments returns the comment lines above the node(s) at a path, the ones
// ClearComments takes, in file order, each from its '#' on. A program can tell
// its own comment from one a user wrote there, and SetComment puts a line it
// gave back as it was. Empty when the path reaches nothing.
func (d *Document) Comments(path string) []string {
	d.ready()
	return d.ReadComments(path).Value
}

// ReadComments is Comments with a status: Good, NotFound when the path reaches
// no real node, or BadPath when it cannot be read as a path. A node with no
// comment above it is Good with an empty list. Line is set when the path
// reaches one node.
func (d *Document) ReadComments(path string) Read[[]string] {
	d.ready()
	targets, st := d.targetsAt(path)
	if st != Good {
		return Read[[]string]{Value: []string{}, Status: st}
	}
	out := []string{}
	for _, t := range targets {
		nd := &d.arena[t]
		from, end := ownComments(nd)
		for _, l := range nd.leading()[from:end] {
			out = append(out, l.text)
		}
	}
	return Read[[]string]{Value: out, Status: Good}.at(d.lineOfOne(targets), nil)
}

// ClearComments takes off the comment lines above the node(s) at a path, the
// lines SetComment adds to, so a program can replace a comment rather than
// stack another one on it. Which lines those are is where the load put them:
// everything between the node and the binding line before it, so a heading
// written for a group of fields goes too, back to a line kept as written for
// being malformed. That line stays, and so do the comments above it, which are
// its own. A comment on the node's own line stays too. Returns how many lines
// came off, 0 when the path reaches nothing.
func (d *Document) ClearComments(path string) int {
	d.ready()
	return d.TryClearComments(path).Value
}

// TryClearComments is ClearComments with a status: Good, NotFound when the
// path reaches no real node, or BadPath when it cannot be read as a path. A
// node with no comment above it is Good with 0. Line is set when the path
// reaches one node.
func (d *Document) TryClearComments(path string) Read[int] {
	d.ready()
	targets, st := d.targetsAt(path)
	if st != Good {
		return Read[int]{Status: st}
	}
	line := d.lineOfOne(targets)
	cleared := 0
	for _, t := range targets {
		nd := &d.arena[t]
		from, end := ownComments(nd)
		if from == end {
			continue
		}
		cleared += end - from
		tr := nd.trivia
		// The blank above the run is the one that separates it from what comes
		// before, so it stays with whatever is now in its place.
		blank := tr.leading[from].blankBefore
		tr.leading = append(tr.leading[:from], tr.leading[end:]...)
		// The kept line heading the node may have sat under a comment that
		// went.
		restep(tr.leading)
		if from < len(tr.leading) {
			tr.leading[from].blankBefore = tr.leading[from].blankBefore || blank
		} else {
			nd.blankBefore = nd.blankBefore || blank
		}
	}
	if cleared > 0 {
		settleFirstBlank(d.arena, &d.orphans)
		d.resettleKept()
	}
	return Read[int]{Value: cleared, Status: Good}.at(line, nil)
}

// SetBanner puts the info block (GenBanner) at the end of the document, or
// with on false just takes it off. An old block comes off first, found by its
// "This config file format is SHCL." line, never by its links or Legal line,
// which a later release may word differently. It runs from the lone "##"
// above that line to the next one, so a "##" comment of the file's own stays,
// even written right against it. A version line Migrate stamped, or a stamp outside a block, comes off
// too, with the note under it. Both are looked for in the footer and above
// every field but the first one and its first child down, since a field added
// below one by hand takes it as its comment, and among the lines indented
// under a field that no field below takes. A line in an old block that the
// block does not write is the author's, such as a Schema line, and stays where
// the block was. With on, a block that already ends the file as this release
// writes it stays as it is, the author's lines in it too. A block at the top
// of the file is left alone. A dotted first line hangs it on its last name,
// which a saved file writes as the first field's first child, so a block there
// is left alone too, however it got there. A lone Format line or stamp there comes off
// with on, since the new block names the format. A kept block's Format line or stamp is set to this format
// too, since it reads first. A save adds the block only when
// SaveOptions.Banner asks; this is for a program that wants it in a file it
// writes. Returns how many old
// blocks came off.
func (d *Document) SetBanner(on bool) int {
	d.ready()
	return d.swapBanner(on, false)
}

// restampLeads sets the Format line or stamp the save rewrites to name this
// format to name it in the document too, so banner on judges the line the
// save writes, as it does on a reload of that save. A beta1 block at the end
// that the save makes current is current here too. The emit says which lead
// the line came from.
func (d *Document) restampLeads() {
	e := newEmit(len(d.arena)*24, false)
	e.track = true
	d.emitAll(e)
	text := e.out.String()
	found := formatLineRead(text)
	if found.Status != Good || namesNewer(found) || namesThis(found) {
		return
	}
	start := 0
	for k := 1; k < found.Line; k++ {
		start += strings.IndexByte(text[start:], '\n') + 1
	}
	for _, s := range e.sites {
		if s.start != start {
			continue
		}
		l := &(*d.leadsMut(s.at, s.node))[s.i]
		if line, ok := restampedLead(l.text); ok {
			l.text, l.line = line, 0
		}
		return
	}
}

// swapBanner is SetBanner, and with v2 the block 2.x's `init` wrote, in `#`
// comments, comes off too. Only Upgrade asks for that: under these rules the
// old block is a comment of the file's own.
func (d *Document) swapBanner(on, v2 bool) int {
	marks := []string{"##"}
	if v2 {
		marks = append(marks, "#")
	}
	removed := 0
	if on {
		d.restampLeads()
	}
	// The first line's comments are the top of the file, on the first node
	// down, as a dotted line puts them on its last name.
	top := []int{root}
	for n := root; len(d.arena[n].children) > 0; {
		n = d.arena[n].children[0]
		top = append(top, n)
	}
	stack := append([]int(nil), d.arena[root].children...)
	for len(stack) > 0 {
		n := stack[len(stack)-1]
		stack = append(stack[:len(stack)-1], d.arena[n].children...)
		first := false
		for _, t := range top {
			first = first || t == n
		}
		if d.arena[n].trivia == nil {
			continue
		}
		for _, mark := range marks {
			// A block set off from the lines around it is filed as the
			// trailing lines of the field above, or as the lines that open a
			// block. A blank it leaves is the next line's, which has one.
			removed += d.takeBanners(n, spotAfter, mark, true)
			removed += d.takeBanners(n, spotHead, mark, true)
			// So is one under a field that no field below could take.
			removed += d.takeBanners(n, spotInside, mark, true)
			if first && !on {
				continue
			}
			removed += d.takeBanners(n, spotLeading, mark, !first)
		}
	}
	// The top of the file set off from the first field is the root's.
	if on && d.arena[root].trivia != nil {
		for _, mark := range marks {
			removed += d.takeBanners(root, spotHead, mark, false)
		}
	}
	// A block that already ends the file as this release writes it stays as
	// it is, and so do the author's lines in it.
	current := -1
	if on {
		current = currentFooter(d.orphans)
	}
	var block []lead
	if current >= 0 {
		block = append(block, d.orphans[current:]...)
		d.orphans = d.orphans[:current:current]
	}
	for _, mark := range marks {
		removed += d.takeBanners(root, spotFooter, mark, true)
	}
	d.orphans = append(d.orphans, block...)
	if on {
		// A block kept at the top reads before the new one, so it names this
		// format too (2026102309053667).
		for _, n := range top {
			if tr := d.arena[n].trivia; tr != nil {
				list := tr.leading
				if n == root {
					list = tr.head
				}
				for k := range list {
					l := &list[k]
					line := ""
					switch {
					case strings.HasPrefix(l.text, FormatLineHead):
						line = FormatLine
					case strings.HasPrefix(l.text, StampHead):
						line = StampLine
					}
					if line != "" && l.text != line {
						l.text, l.line = line, 0
					}
				}
			}
		}
	}
	if on && current < 0 {
		open := len(d.orphans) > 0 || len(d.arena[root].children) > 0
		for n, line := range strings.Split(strings.TrimSuffix(GenBanner, "\n"), "\n") {
			l := plainLead(line)
			l.blankBefore = n == 0 && open
			d.orphans = append(d.orphans, l)
		}
	}
	settleFirstBlank(d.arena, &d.orphans)
	d.resettleKept()
	return removed
}

// SetInt binds an integer at path, creating the path as needed. A step of the
// path that matches more than one field fails the path check (Multiple), since
// the read after the write would; `port(0)` or `site(1).root` picks one. Every
// setter returns SetOk when the write applied. Any other value means nothing
// was written, and names why: the path's reason when the path is wrong, as
// CheckSetPath gives it, else the value's. Worth checking rather than
// assuming: an ignored refusal means the save that follows writes a document
// missing the edit, and reports success doing it.
func (d *Document) SetInt(path string, v int64) SetStatus {
	d.ready()
	return d.setValue(path, cellOf(strconv.FormatInt(v, 10)))
}

// SetFloat binds a float at path, in the canonical shortest spelling. An
// infinity or a NaN has no spelling the reader accepts, so it fails the write
// (SetNotFinite) rather than binding a value that cannot read back.
func (d *Document) SetFloat(path string, v float64) SetStatus {
	d.ready()
	if math.IsInf(v, 0) || math.IsNaN(v) {
		return d.refuse(path, SetNotFinite)
	}
	return d.setValue(path, cellOf(FormatFloat(v)))
}

// SetBool binds true/false at path.
func (d *Document) SetBool(path string, v bool) SetStatus {
	d.ready()
	return d.setValue(path, cellOf(boolText(v)))
}

// SetString binds a string at path, escaped so it reads back exactly. A Go
// string can hold any bytes, and a document is UTF-8, so text that is not
// valid UTF-8 fails the write (SetNotUtf8) rather than being stored with a
// replacement character per bad byte and reported as written - the same
// refusal SetFloat gives an infinity and SetDateTime a month of 13.
func (d *Document) SetString(path, v string) SetStatus {
	d.ready()
	return d.setValue(path, cellOf(v))
}

// SetDateTime binds a datetime at path, in its canonical spelling. The
// struct's fields are public and have no invariant, so a value the reader
// would refuse (month 13, a fraction with no seconds, an empty struct) fails
// the write (SetBadDateTime) rather than binding text that cannot read back.
func (d *Document) SetDateTime(path string, v DateTime) SetStatus {
	d.ready()
	if !datetimeReadsBack(v) {
		return d.refuse(path, SetBadDateTime)
	}
	return d.setValue(path, cellOf(v.String()))
}

// SetEmpty binds an empty value at path (distinct from the empty string).
func (d *Document) SetEmpty(path string) SetStatus {
	d.ready()
	return d.setValue(path, value{kind: vEmpty})
}

// SetRaw binds a raw block at path, picking a fence longer than any content line.
// The info-string is stored as a fence line would read it back (trimmed the way
// the load trims one); one that would not read back whole - it holds a line
// break, or a `#`, which reads as a comment - fails the write (SetBadRawInfo),
// as does a body line ending in CR (SetBadRawBody), since the load takes the
// trailing CR run off every line.
func (d *Document) SetRaw(path, content, info string) SetStatus {
	d.ready()
	info = trimWsp(info)
	fc, fl := chooseFence(content)
	return d.setValue(path, value{kind: vRaw, raw: &rawValue{content: content, info: info, fenceChar: fc, fenceLen: fl}})
}

// SetIntArray binds an inline integer array at path. An array on a field with
// lines under it fails the write (SetHasChildren), from every array setter.
func (d *Document) SetIntArray(path string, v []int64) SetStatus {
	d.ready()
	texts := make([]string, len(v))
	for i, x := range v {
		texts[i] = strconv.FormatInt(x, 10)
	}
	return d.setValue(path, arrayCell(texts))
}

// SetFloatArray binds an inline float array at path.
func (d *Document) SetFloatArray(path string, v []float64) SetStatus {
	d.ready()
	for _, x := range v {
		if math.IsInf(x, 0) || math.IsNaN(x) {
			return d.refuse(path, SetNotFinite)
		}
	}
	texts := make([]string, len(v))
	for i, x := range v {
		texts[i] = FormatFloat(x)
	}
	return d.setValue(path, arrayCell(texts))
}

// SetBoolArray binds an inline bool array at path.
func (d *Document) SetBoolArray(path string, v []bool) SetStatus {
	d.ready()
	texts := make([]string, len(v))
	for i, x := range v {
		texts[i] = boolText(x)
	}
	return d.setValue(path, arrayCell(texts))
}

// SetStringArray binds an inline string array at path, per-element escaped.
func (d *Document) SetStringArray(path string, v []string) SetStatus {
	d.ready()
	texts := make([]string, len(v))
	copy(texts, v)
	return d.setValue(path, arrayCell(texts))
}

// SetDateTimeArray binds an inline datetime array at path.
func (d *Document) SetDateTimeArray(path string, v []DateTime) SetStatus {
	d.ready()
	for _, x := range v {
		if !datetimeReadsBack(x) {
			return d.refuse(path, SetBadDateTime)
		}
	}
	texts := make([]string, len(v))
	for i, x := range v {
		texts[i] = x.String()
	}
	return d.setValue(path, arrayCell(texts))
}

// SetStacked sets how the list at path is written: with on, one "- " item
// per line, and without it in brackets. It lasts through later array setters
// on that field until one writes an empty list, and a merge puts every list
// in brackets. A path with no list, an empty one, or a list with fields under
// it is Ok and changes nothing, and so is on for a list after an empty binding
// of its name, since a stacked header there would join that binding on a
// reload.
func (d *Document) SetStacked(path string, on bool) SetStatus {
	d.ready()
	if why := d.CheckSetPath(path); why != SetOk {
		return why
	}
	idx, ok := d.writeTarget(path)
	if !ok {
		return SetOk
	}
	nd := &d.arena[idx]
	if nd.value.kind != vArray || len(nd.value.els) == 0 || len(nd.children) != 0 || stacks(nd) == on {
		return SetOk
	}
	if on {
		nd.starList = true
		nd.src = nil
		// The next merge has a stacked list to put in brackets.
		d.bracketed = false
		d.settleFenceName(nd.parent, nd.name)
	} else if unstack(nd) {
		d.refile(idx)
	}
	settleFirstBlank(d.arena, &d.orphans)
	d.resettleKept()
	return SetOk
}

// Default forms - the "emit defaults" half of the Writer. Each one makes sure
// the field has a usable value of its type: it writes where the path is
// missing, where the field is empty, and where its value does not read as
// that type by the typed read at the document's strictness. A value it
// replaces stays above the field as a comment with a note (design.md, Default
// forms). Where the value reads, nothing is written, and the call still
// reports what a write there would: the path's verdict, so a wildcard is
// refused whether or not its slots happen to resolve, and the value's, which
// the same setter gives on the probe document.

func (d *Document) setDefault(path, what string, reads func(*Document, string) Status, set func(*Document, string) SetStatus) SetStatus {
	if !d.Exists(path) {
		return set(d, path)
	}
	if checked := d.CheckSetPath(path); checked != SetOk {
		return checked
	}
	if d.probeDoc == nil {
		d.probeDoc = New()
		d.probeDoc.probe = true
	}
	if judged := set(d.probeDoc, "v"); judged != SetOk {
		return judged
	}
	switch reads(d, path) {
	case Good:
		return SetOk
	case BadType:
		return d.replaceDefault(path, what, set)
	}
	return set(d, path)
}

// replaceDefault writes a default over a value that does not read as its
// type. The old line goes above the field as a comment, so nothing typed by
// hand is lost. A raw block stays, since its body has no one-line comment.
func (d *Document) replaceDefault(path, what string, set func(*Document, string) SetStatus) SetStatus {
	idx, ok := d.writeTarget(path)
	if !ok {
		return set(d, path)
	}
	nd := &d.arena[idx]
	if nd.value.kind == vRaw {
		return SetRawBlock
	}
	// Written the way the canonical text writes the line, so the note is the
	// same on a document and on a reload of its text.
	val, _ := emitValueText(&nd.value)
	was := fmt.Sprintf("# %s: %s  ## replaced by shcl when setting a default for %s, %s: not %s",
		emitName(nd.name), val, noteText(path), noteStamp(), what)
	parent, name := nd.parent, nd.name
	if st := set(d, path); st != SetOk {
		return st
	}
	// A value equal to another instance's folds the two, and the earlier one
	// stays. Asked of the name's instances, not every sibling, or N defaults
	// under one parent cost N squared.
	at := idx
	named := d.childrenNamed(parent, name)
	if !containsIndex(named, idx) {
		v := &d.arena[idx].value
		for _, c := range named {
			if mergeEq(d.arena[c].name, &d.arena[c].value, name, v) {
				at = c
				break
			}
		}
	}
	d.pushComment(at, was)
	return SetOk
}

func containsIndex(xs []int, v int) bool {
	for _, x := range xs {
		if x == v {
			return true
		}
	}
	return false
}

// SetIntDefault is SetInt unless the field already reads as an int. Missing,
// empty or not an int, it gets v, and an old value stays above it as a
// comment. A raw block there stays and gives SetRawBlock. The other default
// forms work the same way with their own type.
func (d *Document) SetIntDefault(path string, v int64) SetStatus {
	d.ready()
	return d.setDefault(path, "an int", func(e *Document, p string) Status { return e.ReadInt(p).Status }, func(e *Document, p string) SetStatus { return e.SetInt(p, v) })
}

// SetFloatDefault is SetFloat unless the field already reads as that type.
func (d *Document) SetFloatDefault(path string, v float64) SetStatus {
	d.ready()
	return d.setDefault(path, "a float", func(e *Document, p string) Status { return e.ReadFloat(p).Status }, func(e *Document, p string) SetStatus { return e.SetFloat(p, v) })
}

// SetBoolDefault is SetBool unless the field already reads as that type.
func (d *Document) SetBoolDefault(path string, v bool) SetStatus {
	d.ready()
	return d.setDefault(path, "a bool", func(e *Document, p string) Status { return e.ReadBool(p).Status }, func(e *Document, p string) SetStatus { return e.SetBool(p, v) })
}

// SetLiteral binds text at path as value syntax rather than as data: "[80, 443]"
// becomes a two-element array where SetString would store one string that has
// to be quoted. This is how a caller holding value text - a config line, a
// user's --set argument - writes it without knowing its shape first. Fails on
// text that could not be one line's value, and on text holding a # outside
// quotes, which a file would read as a comment (SetNotOneValue, see
// literalValue). An array on a field with lines under it is SetHasChildren, as from the
// array setters, and text that is not valid UTF-8 is SetNotUtf8.
func (d *Document) SetLiteral(path, text string) SetStatus {
	d.ready()
	// Text that parsed as one value and still has no line that reads back is
	// still not one value, as far as the caller can tell.
	v, ok := literalValue(text)
	if !ok {
		why := SetNotOneValue
		if !utf8.ValidString(text) {
			why = SetNotUtf8
		}
		return d.refuse(path, why)
	}
	st := d.setValueAs(path, v, false)
	if st == SetNoReadBack {
		return SetNotOneValue
	}
	return st
}

// SetLiteralDefault is SetLiteral unless the field already has a value.
// Literal text names no type, so any value counts.
func (d *Document) SetLiteralDefault(path, text string) SetStatus {
	d.ready()
	return d.setDefault(path, "a string", func(e *Document, p string) Status { return e.ReadString(p).Status }, func(e *Document, p string) SetStatus { return e.SetLiteral(p, text) })
}

// SetStringDefault is SetString unless the field already has a value, since
// any value reads as a string.
func (d *Document) SetStringDefault(path, v string) SetStatus {
	d.ready()
	return d.setDefault(path, "a string", func(e *Document, p string) Status { return e.ReadString(p).Status }, func(e *Document, p string) SetStatus { return e.SetString(p, v) })
}

// SetDateTimeDefault is SetDateTime unless the field already reads as that type.
func (d *Document) SetDateTimeDefault(path string, v DateTime) SetStatus {
	d.ready()
	return d.setDefault(path, "a datetime", func(e *Document, p string) Status { return e.ReadDateTime(p).Status }, func(e *Document, p string) SetStatus { return e.SetDateTime(p, v) })
}

// SetRawDefault is SetRaw unless the field already reads as that type.
func (d *Document) SetRawDefault(path, content, info string) SetStatus {
	d.ready()
	return d.setDefault(path, "a raw block", func(e *Document, p string) Status { return e.ReadRaw(p).Status }, func(e *Document, p string) SetStatus { return e.SetRaw(p, content, info) })
}

// SetIntArrayDefault is SetIntArray unless the field already reads as that type.
func (d *Document) SetIntArrayDefault(path string, v []int64) SetStatus {
	d.ready()
	return d.setDefault(path, "an int array", func(e *Document, p string) Status { return e.ReadIntArray(p).Status }, func(e *Document, p string) SetStatus { return e.SetIntArray(p, v) })
}

// SetFloatArrayDefault is SetFloatArray unless the field already reads as that type.
func (d *Document) SetFloatArrayDefault(path string, v []float64) SetStatus {
	d.ready()
	return d.setDefault(path, "a float array", func(e *Document, p string) Status { return e.ReadFloatArray(p).Status }, func(e *Document, p string) SetStatus { return e.SetFloatArray(p, v) })
}

// SetBoolArrayDefault is SetBoolArray unless the field already reads as that type.
func (d *Document) SetBoolArrayDefault(path string, v []bool) SetStatus {
	d.ready()
	return d.setDefault(path, "a bool array", func(e *Document, p string) Status { return e.ReadBoolArray(p).Status }, func(e *Document, p string) SetStatus { return e.SetBoolArray(p, v) })
}

// SetStringArrayDefault is SetStringArray unless the field already reads as that type.
func (d *Document) SetStringArrayDefault(path string, v []string) SetStatus {
	d.ready()
	return d.setDefault(path, "a string array", func(e *Document, p string) Status { return e.ReadStringArray(p).Status }, func(e *Document, p string) SetStatus { return e.SetStringArray(p, v) })
}

// SetDateTimeArrayDefault is SetDateTimeArray unless the field already reads as that type.
func (d *Document) SetDateTimeArrayDefault(path string, v []DateTime) SetStatus {
	d.ready()
	return d.setDefault(path, "a datetime array", func(e *Document, p string) Status { return e.ReadDateTimeArray(p).Status }, func(e *Document, p string) SetStatus { return e.SetDateTimeArray(p, v) })
}

// ---------------------------------------------------------------------------
// Layered loading: overlay a higher-priority document onto a lower one.
// ---------------------------------------------------------------------------

// Merge overlays over (a higher-priority layer) onto d (the lower one).
// Container instances merge by (name, value) exactly like the in-file rule; a
// leaf name present in over replaces d's same-named children at that scope -
// provided those base children are leaves too - so scalars, arrays, and raw
// blocks get real override while a bare section header merges instead of
// wiping. over-only nodes are appended. Comment trivia rides with each node.
// Load(defaults, site, user) is a left fold of this: each later file overlaid
// on the earlier ones.
//
// The fold is not associative: (A+B)+C and A+(B+C) differ where a bare header
// meets an overridden leaf, so a cached upper pair is not the same document the
// CLI's left fold produces. d keeps its own strictness, so a value from a
// stricter layer reads with d's coercion. And a replaced node is kept until the
// document is dropped: this costs a pass over the touched scopes plus an index
// rebuild on the next read.
//
// A document merged onto itself is left as it is. The walk reads over while it
// writes d, so the same document on both sides duplicated lines. A nil one
// adds nothing, as an empty one does.
func (d *Document) Merge(over *Document) {
	d.ready()
	if over == nil || over == d {
		return
	}
	over.ready()
	d.index.Store(nil)
	d.source = nil
	d.lost += over.lost
	// The layer's lines are in the document now, read by these rules.
	d.newer = d.newer || over.newer
	// And a layer's save refusing its unconverted lines refuses them here too, or they'd go out under this format's stamp.
	if d.file == nil {
		d.file = &seenBytes{}
	}
	if d.file.layer == 0 {
		d.file.layer = over.file.unconverted()
	}
	d.keptOwed += over.keptOwed
	// The layer's own kept lines were modeled against its own tree.
	fresh := over.kept
	d.kept = d.kept || over.kept
	d.arrays = d.arrays || over.arrays
	// Only a block the overlay visited can have a changed child list or
	// comments; the rest was settled when it was built. Settling the whole
	// tree made every merge cost the document (20260924 item 6). A block's
	// settle writes only below it, so the order does not matter.
	// Every list goes in brackets, whatever form its layers used, so a merge
	// of the merged text gives the same text. After the first, only what the
	// overlay brings or visits can be stacked.
	if !d.bracketed {
		var moved []int
		for n := 1; n < len(d.arena); n++ {
			if t := d.arena[n].trivia; t != nil && (len(t.among) > 0 || len(t.notes) > 0) {
				moved = append(moved, n)
			}
			bracket(&d.arena[n])
		}
		// The lines a list's items had are filed as a reload files them.
		var pl places
		for _, n := range moved {
			d.refileBy(n, &pl)
		}
		d.bracketed = true
	}
	// A stamp at the end stays the last line, so a merge over the saved text
	// gives what one over the document does.
	var stamp []lead
	if k := len(d.orphans) - 1; k >= 0 && d.orphans[k].depth == 0 && strings.HasPrefix(d.orphans[k].text, StampHead) {
		stamp = append(stamp, d.orphans[k])
		d.orphans = d.orphans[:k]
	}
	var touched []int
	d.overlay(root, over, root, blankFooter(d.orphans), blankFooter(over.orphans), &touched)
	d.mergeTop(over)
	for _, n := range touched {
		d.settle(n, 1)
	}
	// Layers commonly share a footer; keeping one copy of each keeps a
	// stack of files from repeating it once per layer. Only the lines
	// already here count: a layer's own repeats are its content.
	dup := repeats(d.orphans, over.orphans)
	// A repeat skipped here may be the line the next one sat under, and a
	// reload puts a comment at most one level past the comment or kept field
	// line before it, so none goes deeper than that.
	room := 0
	for k := len(d.orphans) - 1; k >= 0; k-- {
		if !strings.HasPrefix(d.orphans[k].text, " ") && !strings.HasPrefix(d.orphans[k].text, "\t") {
			room = d.orphans[k].depth + 1
			break
		}
	}
	// A kept line with kept lines under it goes in whole, so none of them
	// lands under some other line.
	whole := make([]bool, len(over.orphans))
	prev := -1
	for i := range over.orphans {
		if !isField(over.orphans[i].text) {
			continue
		}
		if prev >= 0 && over.orphans[i].depth > 0 {
			whole[prev] = true
			whole[i] = true
		}
		prev = i
	}
	for i, o := range over.orphans {
		// A layer's stamp names the layer's file, and the merged text gets
		// its own when it is written.
		if strings.HasPrefix(o.text, StampHead) {
			continue
		}
		if whole[i] || !dup[i] {
			if strings.HasPrefix(o.text, "#") {
				if o.depth > room {
					o.depth = room
				}
				room = o.depth + 1
			} else if isField(o.text) {
				room = o.depth + 1
			}
			d.orphans = append(d.orphans, o)
		} else if o.isKeptLine() {
			// The table lets the dedup skip a footer line the base has.
			if d.keptOwed > 0 {
				d.keptOwed--
			}
		}
	}
	d.orphans = append(d.orphans, stamp...)
	settleFirstBlank(d.arena, &d.orphans)
	if fresh {
		d.settleKept()
	} else {
		d.resettleKept()
	}
}

// One grouping pass over each side, then a single children rebuild: the old
// shape re-filtered the over side per distinct name and re-scanned (and
// re-keyed) the base side per over node - three O(K^2) terms at one parent,
// plus a full vector rebuild per replaced name.

// adoptTrivia: a matched instance keeps the base node, so the over side's
// comments have to move onto it or they are lost. Same rule as an in-file
// merge: leading concatenates in layer order, first trailing wins.
func (d *Document) adoptTrivia(base int, over *Document, ok int) {
	st := over.arena[ok].trivia
	if st == nil {
		return
	}
	bt := d.arena[base].trivMut()
	// append copies the lead values, so the merged doc never shares a
	// backing array with over, which the caller may still mutate.
	lines := append([]lead(nil), st.leading...)
	if st.trailing != "" {
		if bt.trailing == "" {
			bt.trailing = st.trailing
		} else {
			lines = append(lines, plainLead(st.trailing))
		}
	}
	adoptHeir(&d.arena[base], lines)
	bt.after = append(bt.after, st.after...)
	bt.inside = append(bt.inside, st.inside...)
	// As at the top of the file: a blank sets the layer's opening lines off
	// from the base's, and a line already there isn't written twice.
	had := len(bt.head)
	dup := repeats(bt.head, st.head)
	for i, o := range st.head {
		if dup[i] {
			continue
		}
		if had > 0 && len(bt.head) == had {
			o.blankBefore = true
		}
		bt.head = append(bt.head, o)
	}
	bt.among = append(bt.among, st.among...)
	bt.notes = append(bt.notes, st.notes...)
	sortItemLines(&d.arena[base])
}

// mergeTop: the top of a layer's file joins the top of this one, as its
// footer joins the footer: a line already here is not written twice. A blank
// sets it off from the lines above it and the first field.
func (d *Document) mergeTop(over *Document) {
	had := len(d.arena[root].head())
	dup := repeats(d.arena[root].head(), over.arena[root].head())
	added := false
	for i, o := range over.arena[root].head() {
		if strings.HasPrefix(o.text, StampHead) {
			continue
		}
		t := d.arena[root].trivMut()
		if dup[i] {
			continue
		}
		if !added {
			o.blankBefore = had > 0
		}
		t.head = append(t.head, o)
		added = true
	}
	if kids := d.arena[root].children; added && len(kids) > 0 {
		nd := &d.arena[kids[0]]
		if nd.trivia != nil && len(nd.trivia.leading) > 0 {
			nd.trivia.leading[0].blankBefore = true
		} else {
			nd.blankBefore = true
		}
	}
}

func (d *Document) overlay(baseParent int, over *Document, overParent int, blank, overBlank bool, touched *[]int) {
	*touched = append(*touched, baseParent)
	overKids := over.arena[overParent].children
	// A child's lines under its block, which a blank set off from the next
	// line in its own file, keep a blank under them: the base's, the ones
	// the layer gives a matched child, and a copied child's.
	tails := map[int]bool{}
	// Over side: name -> node bucket, in first-appearance order.
	var order []string
	type overKid struct{ pos, node int }
	groups := map[string][]overKid{}
	for pos, k := range overKids {
		n := over.arena[k].name
		if _, seen := groups[n]; !seen {
			order = append(order, n)
		}
		groups[n] = append(groups[n], overKid{pos, k})
	}
	// Base side, one pass: does the name have a container instance, and
	// which child has each (name, key) - every key computed once. The
	// list is cloned because the splices below rewrite it as they go.
	baseKids := append([]int(nil), d.arena[baseParent].children...)
	hasContainer := map[string]bool{}
	byName := map[string][]int{}
	// Keyed on the hash of (name, merge key) and verified on a hit, so no
	// key text is built per child on either side.
	byKey := make(map[uint64]slot, len(baseKids))
	find := func(h uint64, name string, v *value) (int, bool) {
		return slotFirstMatch(byKey, h, func(x int) bool {
			return mergeEq(d.arena[x].name, &d.arena[x].value, name, v)
		})
	}
	for _, b := range baseKids {
		name := d.arena[b].name
		hasContainer[name] = hasContainer[name] || len(d.arena[b].children) > 0
		byName[name] = append(byName[name], b)
		h := mergeHash(name, &d.arena[b].value)
		if _, dup := find(h, name, &d.arena[b].value); !dup {
			slotInsert(byKey, h, b)
		}
	}
	// The ones with a blank under them, asked before the list below changes.
	ends := map[int]bool{}
	for j := range baseKids {
		if setOffTail(d.arena, baseKids, j, blank) {
			tails[baseKids[j]] = true
		}
		if blankUnder(d.arena, baseKids, j, blank) {
			ends[baseKids[j]] = true
		}
	}
	// Decide per name. A name whose over-side nodes are all leaves is an
	// override - but only when the base side of the group is leaf-shaped
	// too. Against a base container, a childless over-node is a wrapper
	// mention, not a leaf, so it falls through to the instance merge: a
	// bare section header in a higher layer never wipes the subtree below.
	// Replaced groups splice in the rebuild; everything appended (unmatched
	// instances, and replaced names base never had) keeps the over file's
	// order, which the per-name pass here would otherwise regroup.
	replace := map[string][]int{}
	var appended []overKid
	emptyVal := &value{kind: vEmpty}
	for _, name := range order {
		group := groups[name]
		overLeafy := true
		for _, k := range group {
			if len(over.arena[k.node].children) > 0 {
				overLeafy = false
				break
			}
		}
		baseContainer, inBase := hasContainer[name]
		if overLeafy && !baseContainer {
			clones := make([]int, len(group))
			for i, ok := range group {
				clones[i] = d.cloneSubtree(over, ok.node, baseParent)
				if setOffTail(over.arena, overKids, ok.pos, overBlank) {
					tails[clones[i]] = true
				}
			}
			if inBase {
				// The replaced leaf's comments go with it, which the spec
				// allows; a content-malformed line retained on it is content
				// the parser promised to keep, so those move onto the
				// replacement. A comment starts with `#`, a retained line
				// never does.
				// Off the index, not a scan of every base child: N leaves
				// overridden by the same N names made this quadratic
				// (20260918b item 58).
				var kept, inside, under []lead
				for _, b := range byName[name] {
					nd := &d.arena[b]
					// The leaf's own comments are the ones a remove would
					// take: above it those after its last kept line, below
					// it those before its first kept line or blank. The
					// rest sit with a kept line beside it, or a blank sets
					// them off, and stay. A settled line counts as the
					// comment a reload reads it as.
					leading := nd.leading()
					above := 0
					for k := len(leading) - 1; k >= 0; k-- {
						if !strings.HasPrefix(leading[k].text, "#") {
							above = k + 1
							break
						}
					}
					after := nd.after()
					below := len(after)
					for k, l := range after {
						if !strings.HasPrefix(l.text, "#") || l.blankBefore {
							below = k
							break
						}
					}
					kept = append(kept, leading[:above]...)
					among := make([]lead, 0, len(nd.among()))
					for _, a := range nd.among() {
						among = append(among, a.lead)
					}
					// A line kept inside its block stays there, as when a
					// setter changes the leaf in place.
					for li, list := range [][]lead{leading[above:], among, nd.inside(), after[:below]} {
						for _, l := range list {
							if !strings.HasPrefix(l.text, "#") {
								if li == 2 {
									inside = append(inside, l)
								} else {
									kept = append(kept, l)
								}
							} else if l.kept {
								// A settled one goes with the leaf's comments
								// (decided 2026-09-28), so it is no longer owed.
								if d.keptOwed > 0 {
									d.keptOwed--
								}
							}
						}
					}
					if rest := after[below:]; len(rest) > 0 && strings.HasPrefix(rest[0].text, "#") {
						// A blank set them off from the leaf, so they stay below it.
						under = append(under, rest...)
						if tails[b] {
							tails[clones[len(clones)-1]] = true
						}
					} else {
						kept = append(kept, rest...)
					}
				}
				if len(under) > 0 {
					t := d.arena[clones[len(clones)-1]].trivMut()
					t.after = append(t.after, under...)
					restep(t.after)
				}
				if len(kept) > 0 {
					t := d.arena[clones[0]].trivMut()
					t.leading = append(kept, t.leading...)
					// Comments from two sources now share one run.
					restep(t.leading)
				}
				if len(inside) > 0 {
					t := d.arena[clones[0]].trivMut()
					t.inside = append(inside, t.inside...)
					restep(t.inside)
				}
				replace[name] = clones
			} else {
				for i, ok := range group {
					appended = append(appended, overKid{ok.pos, clones[i]})
				}
			}
		} else {
			for _, k := range group {
				ok := k.node
				ov := &over.arena[ok].value
				hk := mergeHash(name, ov)
				target, found := find(hk, name, ov)
				// A raw block in the higher layer fills a same-named empty
				// binding below, exactly as a fence line fills one inside a
				// single file. Without it, merging two documents and parsing
				// them run together disagree: both bindings survive here and
				// fold there, so the merged output is not a formatter fixpoint.
				if !found && ov.kind == vRaw {
					he := mergeHash(name, emptyVal)
					if b, hit := find(he, name, emptyVal); hit {
						d.arena[b].value = cloneValue(ov)
						slotRemove(byKey, he, b)
						slotInsert(byKey, hk, b)
						target, found = b, true
					}
				}
				if found {
					// A stacked spelling no kept line holds is gone on a reload,
					// so it may not decide how the lines the other layer brings
					// are written (20260926 item 4).
					if setOffTail(over.arena, overKids, k.pos, overBlank) {
						tails[target] = true
					}
					d.adoptTrivia(target, over, ok)
					d.overlay(target, over, ok, ends[target], blankUnder(over.arena, overKids, k.pos, overBlank), touched)
					bracket(&d.arena[target])
				} else {
					c := d.cloneSubtree(over, ok, baseParent)
					if setOffTail(over.arena, overKids, k.pos, overBlank) {
						tails[c] = true
					}
					appended = append(appended, overKid{k.pos, c})
				}
			}
		}
	}
	if len(replace) != 0 || len(appended) != 0 {
		// Rebuild once: each replaced group goes to its name's first original
		// position (dropped nodes stay in the arena, unreferenced - reads and
		// emit walk children from the root), appends go at the end.
		newKids := make([]int, 0, len(baseKids)+len(appended))
		spliced := map[string]bool{}
		for _, b := range baseKids {
			name := d.arena[b].name
			if clones, rep := replace[name]; rep {
				if !spliced[name] {
					spliced[name] = true
					newKids = append(newKids, clones...)
				}
			} else {
				newKids = append(newKids, b)
			}
		}
		sort.Slice(appended, func(i, j int) bool { return appended[i].pos < appended[j].pos })
		if baseParent != root && len(baseKids) > 0 && len(appended) > 0 && appended[0].pos == 0 {
			openAgain(d.arena[appended[0].node].leading())
		}
		for _, k := range appended {
			newKids = append(newKids, k.node)
		}
		d.arena[baseParent].children = newKids
	}
	// The block's opening lines, and the lines under a child in `tails`, keep the blank under them. Else the settle files them as the next child's comments, which is where a reload of the text without the blank puts them (2026112112314153). The layer's at the top of the file are mergeTop's.
	kids := d.arena[baseParent].children
	if len(kids) > 0 && len(d.arena[baseParent].head()) > 0 {
		blankOver(&d.arena[kids[0]])
	}
	if len(tails) > 0 {
		setOffTails(d.arena, baseParent, tails)
	}
}

// cloneValue copies the value's storage too - a struct copy would share the
// els backing array (and the raw block) with `over`, and the clone must
// survive `over` being released.
func cloneValue(v *value) value {
	cv := *v
	cv.els = append([]element(nil), cv.els...)
	if cv.raw != nil {
		r := *cv.raw
		cv.raw = &r
	}
	return cv
}

// cloneTrivia deep-copies a trivia sidecar (nil stays nil).
func cloneTrivia(t *trivia) *trivia {
	if t == nil {
		return nil
	}
	c := trivia{
		leading:  append([]lead(nil), t.leading...),
		trailing: t.trailing,
		after:    append([]lead(nil), t.after...),
		inside:   append([]lead(nil), t.inside...),
		head:     append([]lead(nil), t.head...),
		among:    append([]amongLead(nil), t.among...),
		notes:    append([]itemNote(nil), t.notes...),
	}
	return &c
}

// cloneSubtree deep-copies over's subtree at oi into d's arena under parent.
func (d *Document) cloneSubtree(over *Document, oi, parent int) int {
	src := over.arena[oi]
	cv := cloneValue(&src.value)
	var srcCopy *string
	if src.src != nil {
		s := *src.src
		srcCopy = &s
	}
	nd := nodeData{
		name:        src.name,
		nameSrc:     src.nameSrc,
		value:       cv,
		parent:      parent,
		line:        src.line,
		starList:    src.starList,
		trivia:      cloneTrivia(src.trivia),
		blankBefore: src.blankBefore,
		srcSet:      src.srcSet,
		src:         srcCopy,
	}
	idx := len(d.arena)
	d.arena = append(d.arena, nd)
	for _, ok := range over.arena[oi].children {
		c := d.cloneSubtree(over, ok, idx)
		d.arena[idx].children = append(d.arena[idx].children, c)
	}
	bracket(&d.arena[idx])
	return idx
}

// ---------------------------------------------------------------------------
// Coercion ("intelligent but safe"; Loose re-admits a closed list of tricks)
// ---------------------------------------------------------------------------

var currencyRunes = []rune{
	'$', '¢', '£', '¤', '¥', '₩', '₪', '₫', '€', '₭', '₮', '₱', '₲', '₴', '₹', '₺', '₼', '₽', '₾', '₿',
}

// stripCurrency is the remainder after a leading currency symbol, with the
// space a person writes after one taken off, so `$ 1200` reads the same as
// `$1200` in both the int path and the float path's shape test.
func stripCurrency(t string) string {
	r, size := utf8.DecodeRuneInString(t)
	for _, c := range currencyRunes {
		if r == c {
			return strings.TrimLeftFunc(t[size:], unicode.IsSpace)
		}
	}
	return t
}

// thousandsNumber is a thousands number the way Loose reads one in quotes
// (spec.md): a currency sign, a sign, 1 to 3 digits then groups of exactly 3
// behind commas, a `.` and any digits, and a `%`, all optional but the digits
// and one comma. No blanks anywhere, so the writer can keep a bare one bare.
// Gives the number with the commas, the currency and the `%` off, and
// whether the `%` was there.
func thousandsNumber(t string) (string, bool, bool) {
	if !strings.Contains(t, ",") {
		return "", false, false
	}
	r, size := utf8.DecodeRuneInString(t)
	for _, c := range currencyRunes {
		if r == c {
			t = t[size:]
			break
		}
	}
	t, percent := strings.CutSuffix(t, "%")
	body := stripSign(t)
	whole, frac, hasFrac := strings.Cut(body, ".")
	digits := func(g string) bool { return g != "" && allDigits(g) }
	groups := strings.Split(whole, ",")
	if len(groups) < 2 || len(groups[0]) > 3 || !digits(groups[0]) {
		return "", false, false
	}
	for _, g := range groups[1:] {
		if len(g) != 3 || !digits(g) {
			return "", false, false
		}
	}
	// A bare trailing `.` is fine, as on a plain number.
	if hasFrac && !allDigits(frac) {
		return "", false, false
	}
	return strings.ReplaceAll(t, ",", ""), percent, true
}

func parseIntText(e *element, level Strictness) (int64, bool) {
	t := strings.TrimSpace(e.text)
	if level == Loose {
		// A whole thousands number goes in exact. One with a decimal part or
		// a `%` takes the Loose path below and rounds.
		if e.quoted() {
			if plain, pct, ok := thousandsNumber(t); ok && !pct && !strings.Contains(plain, ".") {
				v, err := strconv.ParseInt(plain, 10, 64)
				return v, err == nil
			}
		}
		t = stripCurrency(t)
	}
	// Plain decimal.
	body := stripSign(t)
	if body != "" && allDigits(body) {
		// `0644` means octal to whoever wrote it, so it isn't read as 644
		// outside Loose.
		if level != Loose && len(body) > 1 && body[0] == '0' {
			return 0, false
		}
		v, err := strconv.ParseInt(t, 10, 64)
		return v, err == nil
	}
	// Hex, octal and binary.
	neg := false
	var prefixed string
	if strings.HasPrefix(t, "-") {
		neg = true
		prefixed = t[1:]
	} else {
		prefixed = strings.TrimPrefix(t, "+")
	}
	if radix, digits, ok := radixBody(prefixed); ok {
		// Parse the magnitude as u64, then range-check against the sign, so the
		// negative math.MinInt64 magnitude (0x8000000000000000) reads like its
		// decimal spelling instead of overflowing a signed parse.
		m, err := strconv.ParseUint(digits, radix, 64)
		if err != nil {
			return 0, false
		}
		if neg {
			if m == uint64(math.MaxInt64)+1 {
				return math.MinInt64, true
			}
			if m <= uint64(math.MaxInt64) {
				return -int64(m), true
			}
			return 0, false
		}
		if m <= uint64(math.MaxInt64) {
			return int64(m), true
		}
		return 0, false
	}
	// Loose: a float (including %) rounds, half away from zero. A decimal
	// rounds from its digits, since a double has already rounded one past 2^53.
	if level == Loose {
		if num, percent := looseNumberText(e); floatShapeOK(num) {
			return roundDecimalText(num, percent)
		}
		if f, ok := parseFloatText(e, level); ok {
			r := math.Round(f)
			// math.MaxInt64 has no exact float64 - it rounds up to 2^63 - so
			// the top bound is 2^63 itself, exclusively. MinInt64 is exact.
			if r >= float64(math.MinInt64) && r < 9223372036854775808.0 {
				return int64(r), true
			}
		}
	}
	return 0, false
}

func floatShapeOK(t string) bool {
	body := stripSign(t)
	if body == "" {
		return false
	}
	mantissa := body
	if idx := strings.IndexAny(body, "eE"); idx >= 0 {
		mantissa = body[:idx]
		xb := stripSign(body[idx+1:])
		if xb == "" || !allDigits(xb) {
			return false
		}
	}
	intPart, fracPart := mantissa, ""
	if d := strings.IndexByte(mantissa, '.'); d >= 0 {
		intPart, fracPart = mantissa[:d], mantissa[d+1:]
	}
	if intPart == "" && fracPart == "" {
		return false
	}
	return allDigits(intPart) && allDigits(fracPart)
}

// looseNumberText gives the number a Loose read sees, with the thousands
// commas, the currency and a `%` taken off, and whether the `%` was there.
func looseNumberText(e *element) (string, bool) {
	t := strings.TrimSpace(e.text)
	if e.quoted() {
		if plain, pct, ok := thousandsNumber(t); ok {
			return plain, pct
		}
	}
	t = stripCurrency(t)
	if inner, ok := strings.CutSuffix(t, "%"); ok {
		return trimEndWS(inner), true
	}
	return t, false
}

// roundDecimalText gives a Loose decimal, in the shape floatShapeOK takes, as
// the integer it names, rounded half away from zero from its own digits.
// False past the int64 range.
func roundDecimalText(t string, percent bool) (int64, bool) {
	neg := strings.HasPrefix(t, "-")
	body := stripSign(t)
	mantissa, exp := body, "0"
	if idx := strings.IndexAny(body, "eE"); idx >= 0 {
		mantissa, exp = body[:idx], body[idx+1:]
	}
	whole, frac := mantissa, ""
	if d := strings.IndexByte(mantissa, '.'); d >= 0 {
		whole, frac = mantissa[:d], mantissa[d+1:]
	}
	digits := strings.TrimLeft(whole+frac, "0")
	if digits == "" {
		return 0, true
	}
	// An exponent past int64 leaves 0 or a value out of range, whatever the digits.
	x, err := strconv.ParseInt(exp, 10, 64)
	if err != nil {
		x = math.MaxInt64
		if strings.HasPrefix(exp, "-") {
			x = math.MinInt64
		}
	}
	// How many of the digits come before the point.
	shift := int64(len(frac))
	if percent {
		shift += 2
	}
	k := satAdd(satAdd(int64(len(digits)), x), -shift)
	if k > 19 {
		return 0, false
	}
	var m uint64
	for i := int64(0); i < k; i++ {
		d := uint64(0)
		if i < int64(len(digits)) {
			d = uint64(digits[i] - '0')
		}
		if m > (math.MaxUint64-d)/10 {
			return 0, false
		}
		m = m*10 + d
	}
	if k >= 0 && k < int64(len(digits)) && digits[k] >= '5' {
		if m == math.MaxUint64 {
			return 0, false
		}
		m++
	}
	if neg {
		if m == uint64(math.MaxInt64)+1 {
			return math.MinInt64, true
		}
		if m <= uint64(math.MaxInt64) {
			return -int64(m), true
		}
		return 0, false
	}
	if m <= uint64(math.MaxInt64) {
		return int64(m), true
	}
	return 0, false
}

// satAdd adds, pinned at the int64 bounds.
func satAdd(a, b int64) int64 {
	if b > 0 && a > math.MaxInt64-b {
		return math.MaxInt64
	}
	if b < 0 && a < math.MinInt64-b {
		return math.MinInt64
	}
	return a + b
}

func parseFloatText(e *element, level Strictness) (float64, bool) {
	t := strings.TrimSpace(e.text)
	percent := false
	if level == Loose {
		t, percent = looseNumberText(e)
	}
	var v float64
	if floatShapeOK(t) {
		f, err := strconv.ParseFloat(t, 64)
		if err != nil {
			// Underflow keeps the reference's parse result (0). Overflow is an
			// infinity, which no double holds and no setter can write back:
			// BadType, like a text that is not a number at all.
			var ne *strconv.NumError
			if !errors.As(err, &ne) || ne.Err != strconv.ErrRange || math.IsInf(f, 0) {
				return 0, false
			}
		}
		v = f
	} else {
		// An integer is a valid float on read (incl. hex, octal and binary).
		el := element{text: t, mark: e.mark}
		if n, ok := parseIntTextNoLoose(&el); ok {
			v = float64(n)
		} else if w, ok := parseIntTextWide(&el); ok {
			v = w
		} else {
			return 0, false
		}
	}
	if percent {
		v /= 100.0
	}
	return v, true
}

// parseIntTextNoLoose: integer forms only (no Loose float fallback) - used by
// the float path so the two can't recurse into each other.
func parseIntTextNoLoose(e *element) (int64, bool) {
	return parseIntText(e, Standard)
}

// radixBody returns the digits after a `0x`, `0o` or `0b` prefix, either
// case, with their radix. A bare leading zero is BadType outside Loose, so
// `0o` is the one way to write an octal mode.
func radixBody(t string) (int, string, bool) {
	if len(t) < 3 || t[0] != '0' {
		return 0, "", false
	}
	var radix int
	switch t[1] {
	case 'x', 'X':
		radix = 16
	case 'o', 'O':
		radix = 8
	case 'b', 'B':
		radix = 2
	default:
		return 0, "", false
	}
	digits := t[2:]
	for i := 0; i < len(digits); i++ {
		if d := hexDigit(digits[i]); d < 0 || d >= radix {
			return 0, "", false
		}
	}
	return radix, digits, true
}

// parseIntTextWide reads the integer spellings the plain float parse does not -
// hex, octal and binary - past the int64 range, as a double: a float read is
// bounded by the double, not by the integer type. The number goes in digit by
// digit in the double, so every binding rounds the same way; the spellings
// mirror parseIntText.
func parseIntTextWide(e *element) (float64, bool) {
	t := strings.TrimSpace(e.text)
	neg := false
	body := t
	if strings.HasPrefix(t, "-") {
		neg = true
		body = t[1:]
	} else if strings.HasPrefix(t, "+") {
		body = t[1:]
	}
	radix, digits, ok := radixBody(body)
	if !ok {
		return 0, false
	}
	var v float64
	for i := 0; i < len(digits); i++ {
		v = v*float64(radix) + float64(hexDigit(digits[i]))
	}
	if math.IsInf(v, 0) || math.IsNaN(v) {
		return 0, false
	}
	if neg {
		v = -v
	}
	return v, true
}

// hexDigit is the value of one ASCII hex digit, or -1.
func hexDigit(b byte) int {
	switch {
	case b >= '0' && b <= '9':
		return int(b - '0')
	case b >= 'a' && b <= 'f':
		return int(b-'a') + 10
	case b >= 'A' && b <= 'F':
		return int(b-'A') + 10
	}
	return -1
}

func parseBoolText(t string, level Strictness) (bool, bool) {
	s := asciiLower(strings.TrimSpace(t))
	switch s {
	case "true":
		return true, true
	case "false":
		return false, true
	}
	if level == Strict {
		return false, false
	}
	switch s {
	case "yes", "on", "1":
		return true, true
	case "no", "off", "0":
		return false, true
	}
	if level == Loose {
		switch s {
		case "t", "y", "enable", "enabled":
			return true, true
		case "f", "n", "disable", "disabled":
			return false, true
		}
	}
	return false, false
}

// ---------------------------------------------------------------------------
// Durations and sizes: a number with a unit, or a bare number whose unit the
// field name or the caller gives
// ---------------------------------------------------------------------------

// DurationUnit is the unit a duration read gives a bare number, when the
// field name gives none. DurationNone asks for none. Smallest first.
type DurationUnit int

const (
	DurationNone DurationUnit = iota
	DurationMillis
	DurationSeconds
	DurationMinutes
	DurationHours
	DurationDays
)

func (u DurationUnit) millis() uint64 {
	switch u {
	case DurationMillis:
		return 1
	case DurationSeconds:
		return 1_000
	case DurationMinutes:
		return 60_000
	case DurationHours:
		return 3_600_000
	case DurationDays:
		return 86_400_000
	}
	return 0
}

// Spelling is the unit as a value has it: ms, s, m, h or d.
func (u DurationUnit) Spelling() string {
	switch u {
	case DurationMillis:
		return "ms"
	case DurationSeconds:
		return "s"
	case DurationMinutes:
		return "m"
	case DurationHours:
		return "h"
	case DurationDays:
		return "d"
	}
	return ""
}

// DurationUnitFromSpelling is the unit a value spelling names, lower case
// only; ok is false for anything else.
func DurationUnitFromSpelling(s string) (DurationUnit, bool) {
	switch s {
	case "ms":
		return DurationMillis, true
	case "s":
		return DurationSeconds, true
	case "m":
		return DurationMinutes, true
	case "h":
		return DurationHours, true
	case "d":
		return DurationDays, true
	}
	return DurationNone, false
}

// SizeUnit is the unit a size read gives a bare number, when the field name
// gives none. SizeNone asks for none. SizeKilo to SizeTera are powers of 1024
// unless the read asks for decimal; SizeKibi to SizeTebi always are.
type SizeUnit int

const (
	SizeNone SizeUnit = iota
	SizeBytes
	SizeKilo
	SizeMega
	SizeGiga
	SizeTera
	SizeKibi
	SizeMebi
	SizeGibi
	SizeTebi
)

func (u SizeUnit) bytes(decimal bool) uint64 {
	k := uint64(1024)
	if decimal {
		k = 1000
	}
	switch u {
	case SizeBytes:
		return 1
	case SizeKilo:
		return k
	case SizeMega:
		return k * k
	case SizeGiga:
		return k * k * k
	case SizeTera:
		return k * k * k * k
	case SizeKibi:
		return 1 << 10
	case SizeMebi:
		return 1 << 20
	case SizeGibi:
		return 1 << 30
	case SizeTebi:
		return 1 << 40
	}
	return 0
}

// Spelling is the unit as a value has it: B, KB, MB, GB, TB, KiB, MiB, GiB
// or TiB.
func (u SizeUnit) Spelling() string {
	switch u {
	case SizeBytes:
		return "B"
	case SizeKilo:
		return "KB"
	case SizeMega:
		return "MB"
	case SizeGiga:
		return "GB"
	case SizeTera:
		return "TB"
	case SizeKibi:
		return "KiB"
	case SizeMebi:
		return "MiB"
	case SizeGibi:
		return "GiB"
	case SizeTebi:
		return "TiB"
	}
	return ""
}

// SizeUnitFromSpelling is the unit a value spelling names. Letter case is
// read, since Mb is megabits to most readers; kB is the one other spelling
// taken.
func SizeUnitFromSpelling(s string) (SizeUnit, bool) {
	switch s {
	case "B":
		return SizeBytes, true
	case "KB", "kB":
		return SizeKilo, true
	case "MB":
		return SizeMega, true
	case "GB":
		return SizeGiga, true
	case "TB":
		return SizeTera, true
	case "KiB":
		return SizeKibi, true
	case "MiB":
		return SizeMebi, true
	case "GiB":
		return SizeGibi, true
	case "TiB":
		return SizeTebi, true
	}
	return SizeNone, false
}

// durationMaxMs is the longest duration a read gives, in milliseconds: Go's
// time.Duration range, so every binding holds every duration another reads.
const durationMaxMs = 9_223_372_036_854

// unitName is a field name ending and the unit it gives.
type unitName[U any] struct {
	end  string
	unit U
}

// durationNames are the field name endings that give a bare number its
// unit, after a `-` or `_`. min, m and s are left out: `retries-min` is a
// minimum, and a trailing s is usually a plural. A capitalized word
// (`timeoutMs`) is not a boundary, since names fold to lower case and fmt
// writes them folded.
var durationNames = []unitName[DurationUnit]{
	{"ms", DurationMillis}, {"sec", DurationSeconds}, {"seconds", DurationSeconds},
	{"minutes", DurationMinutes}, {"hours", DurationHours}, {"days", DurationDays},
}

var sizeNames = []unitName[SizeUnit]{
	{"bytes", SizeBytes}, {"kb", SizeKilo}, {"mb", SizeMega}, {"gb", SizeGiga}, {"tb", SizeTera},
	{"kib", SizeKibi}, {"mib", SizeMebi}, {"gib", SizeGibi}, {"tib", SizeTebi},
}

// nameUnit is the unit a field name ends in, from table: the ending, in any
// letter case, after a `-` or `_`. The zero unit, DurationNone or SizeNone,
// when it ends in none.
func nameUnit[U any](name string, table []unitName[U]) U {
	for _, e := range table {
		at := len(name) - len(e.end)
		if at > 0 && strings.EqualFold(name[at:], e.end) && (name[at-1] == '-' || name[at-1] == '_') {
			return e.unit
		}
	}
	var none U
	return none
}

// decimalAt reads a decimal number at the start of s: digits, then a point
// and more digits if there is a point. It returns the two digit runs and
// where the number ended.
func decimalAt(s string) (string, string, int, bool) {
	i := 0
	for i < len(s) && isASCIIDigit(s[i]) {
		i++
	}
	if i == 0 {
		return "", "", 0, false
	}
	if i >= len(s) || s[i] != '.' {
		return s[:i], "", i, true
	}
	j := i + 1
	for j < len(s) && isASCIIDigit(s[j]) {
		j++
	}
	if j == i+1 {
		return "", "", 0, false
	}
	return s[:i], s[i+1 : j], j, true
}

// scaled is int.frac times scale, exactly. ok is false when that is not a
// whole number or does not fit, so 1.5s is 1500 ms and 0.0001s is refused.
// At most 18 digits after the point count, which keeps the sum in 64 bits:
// the fraction's share is below scale, and dividing out their common factor
// first gets it without a wider product.
func scaled(intDigits, fracDigits string, scale uint64) (uint64, bool) {
	intDigits = strings.TrimLeft(intDigits, "0")
	fracDigits = strings.TrimRight(fracDigits, "0")
	if len(intDigits) > 19 || len(fracDigits) > 18 {
		return 0, false
	}
	var whole uint64
	if intDigits != "" {
		w, err := strconv.ParseUint(intDigits, 10, 64)
		if err != nil {
			return 0, false
		}
		whole = w
	}
	hi, total := bits.Mul64(whole, scale)
	if hi != 0 {
		return 0, false
	}
	if fracDigits != "" {
		part, err := strconv.ParseUint(fracDigits, 10, 64)
		if err != nil {
			return 0, false
		}
		den := uint64(1)
		for range fracDigits {
			den *= 10
		}
		a, b := scale, den
		for b != 0 {
			a, b = b, a%b
		}
		step := den / a
		if part%step != 0 {
			return 0, false
		}
		sum, carry := bits.Add64(total, part/step*(scale/a), 0)
		if carry != 0 {
			return 0, false
		}
		total = sum
	}
	return total, true
}

// parseDurationText is a duration in whole milliseconds, and the units the
// text used: parts such as `1h 30m`, largest unit first and each once,
// with blanks allowed between a number and its unit and between parts. A
// bare number takes bare, and is not ok without one. No sign.
func parseDurationText(t string, bare DurationUnit) (int64, []DurationUnit, bool) {
	t = trimWsp(t)
	if i, f, end, ok := decimalAt(t); ok && end == len(t) {
		// By its scale, not by DurationNone: a unit made from a number outside the constants has none either, and read 10 as 0 (2026112818310409).
		if bare.millis() == 0 {
			return 0, nil, false
		}
		ms, ok := scaled(i, f, bare.millis())
		if !ok || ms > durationMaxMs {
			return 0, nil, false
		}
		return int64(ms), nil, true
	}
	rest := t
	var total uint64
	var units []DurationUnit
	for rest != "" {
		i, f, end, ok := decimalAt(rest)
		if !ok {
			return 0, nil, false
		}
		rest = strings.TrimLeftFunc(rest[end:], isWsp)
		n := 0
		for n < len(rest) && isASCIIAlpha(rest[n]) {
			n++
		}
		unit, ok := DurationUnitFromSpelling(rest[:n])
		if !ok || (len(units) > 0 && units[len(units)-1] <= unit) {
			return 0, nil, false
		}
		v, ok := scaled(i, f, unit.millis())
		if !ok {
			return 0, nil, false
		}
		sum, carry := bits.Add64(total, v, 0)
		if carry != 0 {
			return 0, nil, false
		}
		total = sum
		units = append(units, unit)
		rest = strings.TrimLeftFunc(rest[n:], isWsp)
	}
	if len(units) == 0 || total > durationMaxMs {
		return 0, nil, false
	}
	return int64(total), units, true
}

// parseSizeText is a size in whole bytes, and the unit the text used: a
// number, blanks allowed, then a unit. A bare number takes bare, and is not
// ok without one. No sign.
func parseSizeText(t string, bare SizeUnit, decimal bool) (int64, SizeUnit, bool) {
	t = trimWsp(t)
	i, f, end, ok := decimalAt(t)
	if !ok {
		return 0, SizeNone, false
	}
	rest := strings.TrimLeftFunc(t[end:], isWsp)
	unit := SizeNone
	if rest != "" {
		if unit, ok = SizeUnitFromSpelling(rest); !ok {
			return 0, SizeNone, false
		}
	}
	use := unit
	if use == SizeNone {
		use = bare
	}
	// By its scale, as parseDurationText's bare number.
	if use.bytes(decimal) == 0 {
		return 0, SizeNone, false
	}
	n, ok := scaled(i, f, use.bytes(decimal))
	if !ok || n > math.MaxInt64 {
		return 0, SizeNone, false
	}
	return int64(n), unit, true
}

// unitNamed says whether a name ends in a duration or size unit. Asked before
// a value's text is built for unitClash, since most names do not.
func unitNamed(name string) bool {
	return nameUnit(name, durationNames) != DurationNone || nameUnit(name, sizeNames) != SizeNone
}

// unitClash is a value in another unit than the one its field name ends in
// (H005), as `timeout-ms: 5s`. The value's unit is the one read, so this is a
// hint.
func unitClash(name, text string) (string, bool) {
	said := func(v, n string) string {
		return "value is in " + v + " but the name says " + n + "; the value's unit is the one read"
	}
	if nu := nameUnit(name, durationNames); nu != DurationNone {
		if _, units, ok := parseDurationText(text, DurationNone); ok {
			has := false
			for _, u := range units {
				if u == nu {
					has = true
				}
			}
			if !has {
				return said(units[0].Spelling(), nu.Spelling()), true
			}
		}
	}
	if nu := nameUnit(name, sizeNames); nu != SizeNone {
		if _, vu, ok := parseSizeText(text, SizeNone, false); ok && vu != SizeNone && vu != nu {
			return said(vu.Spelling(), nu.Spelling()), true
		}
	}
	return "", false
}

// ---------------------------------------------------------------------------
// Date/time (closed whitelist; shape match, then calendar validation)
// ---------------------------------------------------------------------------

var months = map[string]int{
	"jan": 1, "feb": 2, "mar": 3, "apr": 4, "may": 5, "jun": 6,
	"jul": 7, "aug": 8, "sep": 9, "oct": 10, "nov": 11, "dec": 12,
	"january": 1, "february": 2, "march": 3, "april": 4, "june": 6,
	"july": 7, "august": 8, "september": 9, "october": 10, "november": 11, "december": 12,
}

func monthFromName(s string) (int, bool) {
	m, ok := months[asciiLower(s)]
	return m, ok
}

func daysInMonth(y, m int) int {
	switch m {
	case 1, 3, 5, 7, 8, 10, 12:
		return 31
	case 4, 6, 9, 11:
		return 30
	case 2:
		if (y%4 == 0 && y%100 != 0) || y%400 == 0 {
			return 29
		}
		return 28
	}
	return 0
}

func validDate(y, m, d int) bool {
	return m >= 1 && m <= 12 && d >= 1 && d <= daysInMonth(y, m)
}

// The Atoi error discards through this date cluster are safe: every input is
// length-bounded and allDigits-checked first, so Atoi cannot fail on it.
func parseYear4(s string) (int, bool) {
	if len(s) != 4 || !allDigits(s) {
		return 0, false
	}
	y, _ := strconv.Atoi(s)
	return y, true
}

func parseNum2(s string) (int, bool) {
	if (len(s) != 1 && len(s) != 2) || !allDigits(s) {
		return 0, false
	}
	n, _ := strconv.Atoi(s)
	return n, true
}

func parseDatePart(s string) (y, m, d int, ok bool) {
	s = strings.TrimSpace(s)
	// Compact 8-digit YYYYMMDD.
	if len(s) == 8 && allDigits(s) {
		y, _ = strconv.Atoi(s[:4])
		m, _ = strconv.Atoi(s[4:6])
		d, _ = strconv.Atoi(s[6:8])
		if validDate(y, m, d) {
			return y, m, d, true
		}
		return 0, 0, 0, false
	}
	// Space-separated named-month forms; a comma may follow the day in "Mon DD, YYYY".
	toks := strings.Fields(s)
	if len(toks) == 3 {
		if mo, found := monthFromName(toks[0]); found {
			// The day is DD, like every other form's: a plain integer parse
			// takes a leading '+' and any number of leading zeros, which the
			// whitelist does not list and the delimited spellings refuse.
			dv, ok1 := parseNum2(strings.TrimSuffix(toks[1], ","))
			yv, ok2 := parseYear4(toks[2])
			if ok1 && ok2 && validDate(yv, mo, dv) {
				return yv, mo, dv, true
			}
			return 0, 0, 0, false
		}
		if mo, found := monthFromName(toks[1]); found {
			dv, ok1 := parseNum2(toks[0])
			yv, ok2 := parseYear4(toks[2])
			if ok1 && ok2 && validDate(yv, mo, dv) {
				return yv, mo, dv, true
			}
			return 0, 0, 0, false
		}
		return 0, 0, 0, false
	}
	if len(toks) != 1 {
		return 0, 0, 0, false
	}
	// Delimited forms: one of - / . used uniformly.
	var delim byte
	nDelims := 0
	for i := 0; i < len(s); i++ {
		if s[i] == '-' || s[i] == '/' || s[i] == '.' {
			if delim == 0 {
				delim = s[i]
			}
			nDelims++
		}
	}
	if delim == 0 {
		return 0, 0, 0, false
	}
	parts := strings.Split(s, string(rune(delim)))
	if len(parts) != 3 || parts[0] == "" || parts[1] == "" || parts[2] == "" {
		return 0, 0, 0, false
	}
	// The delimiter must be uniform: no other delimiter chars anywhere.
	if nDelims != 2 {
		return 0, 0, 0, false
	}
	if len(parts[0]) == 4 && allDigits(parts[0]) {
		// Year-first all-numeric.
		y, _ = strconv.Atoi(parts[0])
		mv, ok1 := parseNum2(parts[1])
		dv, ok2 := parseNum2(parts[2])
		if ok1 && ok2 && validDate(y, mv, dv) {
			return y, mv, dv, true
		}
		return 0, 0, 0, false
	}
	if mo, found := monthFromName(parts[0]); found {
		dv, ok1 := parseNum2(parts[1])
		yv, ok2 := parseYear4(parts[2])
		if ok1 && ok2 && validDate(yv, mo, dv) {
			return yv, mo, dv, true
		}
		return 0, 0, 0, false
	}
	if mo, found := monthFromName(parts[1]); found {
		dv, ok1 := parseNum2(parts[0])
		yv, ok2 := parseYear4(parts[2])
		if ok1 && ok2 && validDate(yv, mo, dv) {
			return yv, mo, dv, true
		}
		return 0, 0, 0, false
	}
	return 0, 0, 0, false // everything else (MM/DD/YYYY, 2-digit years, epoch) is rejected by decision
}

// parseTimePart: time with optional meridiem, fraction, zone:
// `H:MM[:SS[.f+]][ AM|PM][Z|+HH:MM]`.
func parseTimePart(s string) (h, mi, sec int, hasSec bool, frac string, zone *Zone, ok bool) {
	t := strings.TrimSpace(s)
	// Zone suffix first (only valid after a time).
	if rest, cut := strings.CutSuffix(t, "Z"); cut {
		zone = &Zone{Kind: ZoneUTC}
		t = trimEndWS(rest)
	} else if rest, cut := strings.CutSuffix(t, "z"); cut {
		zone = &Zone{Kind: ZoneUTC}
		t = trimEndWS(rest)
	} else if len(t) >= 6 {
		tail := t[len(t)-6:]
		sign := tail[0]
		if (sign == '+' || sign == '-') &&
			isASCIIDigit(tail[1]) && isASCIIDigit(tail[2]) && tail[3] == ':' &&
			isASCIIDigit(tail[4]) && isASCIIDigit(tail[5]) {
			hh := int(tail[1]-'0')*10 + int(tail[2]-'0')
			mm := int(tail[4]-'0')*10 + int(tail[5]-'0')
			if hh <= 23 && mm <= 59 {
				off := hh*60 + mm
				if sign == '-' {
					off = -off
				}
				zone = &Zone{Kind: ZoneOffset, OffsetMinutes: off}
				t = trimEndWS(t[:len(t)-6])
			}
		}
	}
	// Meridiem: mandatory minutes already implied by the H:MM shape; dotted
	// a.m. is rejected (the '.' fails the digit checks below).
	var meridiem *bool // nil = none, otherwise true = PM
	lower := asciiLower(t)
	if rest, cut := strings.CutSuffix(lower, "am"); cut {
		am := false
		meridiem = &am
		t = t[:len(trimEndWS(rest))]
	} else if rest, cut := strings.CutSuffix(lower, "pm"); cut {
		pm := true
		meridiem = &pm
		t = t[:len(trimEndWS(rest))]
	}
	t = trimEndWS(t)
	// Fraction: only after seconds, '.' delimiter, 1-9 digits.
	hms := t
	if idx := strings.IndexByte(t, '.'); idx >= 0 {
		f := t[idx+1:]
		if f == "" || len(f) > 9 || !allDigits(f) {
			return 0, 0, 0, false, "", nil, false
		}
		frac = f
		hms = t[:idx]
	}
	parts := strings.Split(hms, ":")
	if len(parts) < 2 || len(parts) > 3 {
		return 0, 0, 0, false, "", nil, false
	}
	if frac != "" && len(parts) != 3 {
		return 0, 0, 0, false, "", nil, false // fraction can only follow HH:MM:SS
	}
	hRaw, ok1 := parseNum2(parts[0])
	if !ok1 {
		return 0, 0, 0, false, "", nil, false
	}
	if len(parts[1]) != 2 {
		return 0, 0, 0, false, "", nil, false
	}
	mi, ok1 = parseNum2(parts[1])
	if !ok1 {
		return 0, 0, 0, false, "", nil, false
	}
	if len(parts) == 3 {
		if len(parts[2]) != 2 {
			return 0, 0, 0, false, "", nil, false
		}
		sec, ok1 = parseNum2(parts[2])
		if !ok1 {
			return 0, 0, 0, false, "", nil, false
		}
		hasSec = true
	}
	if mi > 59 || (hasSec && sec > 59) {
		return 0, 0, 0, false, "", nil, false
	}
	if meridiem == nil {
		if hRaw > 23 {
			return 0, 0, 0, false, "", nil, false
		}
		h = hRaw
	} else {
		if hRaw < 1 || hRaw > 12 {
			return 0, 0, 0, false, "", nil, false
		}
		switch {
		case !*meridiem && hRaw == 12:
			h = 0
		case !*meridiem:
			h = hRaw
		case hRaw == 12:
			h = 12
		default:
			h = hRaw + 12
		}
	}
	return h, mi, sec, hasSec, frac, zone, true
}

// datetimeReadsBack reports whether a datetime's canonical spelling reads
// back as the same value: the setter's inverse-of-the-read promise, checked
// by making the round trip.
func datetimeReadsBack(v DateTime) bool {
	back, ok := ParseDateTime(v.String())
	if !ok || (v.Zone == nil) != (back.Zone == nil) || (v.Zone != nil && *v.Zone != *back.Zone) {
		return false
	}
	v.Zone, back.Zone = nil, nil
	return v == back
}

// ParseDateTime is the whole-value date/time parse per the whitelist.
// ok=false means BadType.
func ParseDateTime(text string) (DateTime, bool) {
	t := strings.TrimSpace(text)
	if t == "" {
		return DateTime{}, false
	}
	if colon := strings.IndexByte(t, ':'); colon >= 0 {
		// Scan back over the 1-2 hour digits to find where the time starts.
		k := colon
		for k > 0 && isASCIIDigit(t[k-1]) && colon-k < 2 {
			k--
		}
		if k == colon {
			return DateTime{}, false // ':' with no hour digits before it
		}
		if k == 0 {
			// Time-only value.
			h, mi, sec, hasSec, frac, zone, ok := parseTimePart(t)
			if !ok {
				return DateTime{}, false
			}
			return DateTime{HasTime: true, Hour: h, Minute: mi, HasSeconds: hasSec, Second: sec, Frac: frac, Zone: zone}, true
		}
		// Combined: one separator char between date and time.
		sep, sepLen := utf8.DecodeLastRuneInString(t[:k])
		switch sep {
		case 'T', 't', ' ', '_', '-', '/', '.':
		default:
			return DateTime{}, false
		}
		y, mo, d, okd := parseDatePart(t[:k-sepLen])
		if !okd {
			return DateTime{}, false
		}
		h, mi, sec, hasSec, frac, zone, ok := parseTimePart(t[k:])
		if !ok {
			return DateTime{}, false
		}
		return DateTime{
			HasDate: true, Year: y, Month: mo, Day: d,
			HasTime: true, Hour: h, Minute: mi, HasSeconds: hasSec, Second: sec,
			Frac: frac, Zone: zone,
		}, true
	}
	// Date-only.
	y, mo, d, ok := parseDatePart(t)
	if !ok {
		return DateTime{}, false
	}
	return DateTime{HasDate: true, Year: y, Month: mo, Day: d}, true
}

// ---------------------------------------------------------------------------
// Accessor: typed reads
// ---------------------------------------------------------------------------

// nodeAt returns the single node at a path, or the failing status.
func (d *Document) nodeAt(path string) (int, Status) {
	r, ok := d.resolve(path)
	if !ok {
		return -1, BadPath
	}
	switch r.kind {
	case resNone:
		return -1, NotFound
	case resMany, resSlots:
		return -1, Multiple
	}
	return r.one, Good
}

// rawOf is a read's Raw: the verbatim source value text when the value came
// from one source line, else the display form (writer-built, stacked list, raw
// block - shapes with no one-line source spelling).
func (d *Document) rawOf(n int) string {
	if s := d.arena[n].src; s != nil {
		return *s
	}
	return d.arena[n].value.display()
}

// scalarElement is the one element a scalar read takes: `[80]` reads as 80
// and `[]` as empty, while two elements are not one scalar.
func scalarElement(v *value) (*element, Status) {
	switch {
	case v.kind == vEmpty:
		return nil, Empty
	case v.kind == vRaw:
		return nil, BadType
	case len(v.els) == 1:
		return &v.els[0], Good
	case len(v.els) == 0:
		return nil, Empty
	}
	return nil, BadType // an array is not one scalar
}

func readScalar[T any](d *Document, path string, coerce func(*element) (T, bool)) Read[T] {
	var zero T
	n, st := d.nodeAt(path)
	if n < 0 {
		return Read[T]{Value: zero, Status: st}
	}
	v := &d.arena[n].value
	raw := d.rawOf(n)
	line := d.arena[n].line
	el, est := scalarElement(v)
	if el == nil {
		return Read[T]{Value: zero, Status: est, Raw: &raw}.at(line, nil)
	}
	if val, ok := coerce(el); ok {
		return Read[T]{Value: val, Status: Good, Raw: &raw}.at(line, el)
	}
	return Read[T]{Value: zero, Status: BadType, Raw: &raw}.at(line, el)
}

// ReadInt is the full-tier integer read at path, coerced per the document's strictness.
func (d *Document) ReadInt(path string) Read[int64] {
	d.ready()
	lvl := d.strictness
	return readScalar(d, path, func(e *element) (int64, bool) { return parseIntText(e, lvl) })
}

// ReadFloat is the full-tier float read at path, coerced per the document's strictness.
func (d *Document) ReadFloat(path string) Read[float64] {
	d.ready()
	lvl := d.strictness
	return readScalar(d, path, func(e *element) (float64, bool) { return parseFloatText(e, lvl) })
}

// ReadBool is the full-tier bool read at path, coerced per the document's strictness.
func (d *Document) ReadBool(path string) Read[bool] {
	d.ready()
	lvl := d.strictness
	return readScalar(d, path, func(e *element) (bool, bool) { return parseBoolText(e.text, lvl) })
}

// ReadDateTime is the full-tier datetime read at path.
func (d *Document) ReadDateTime(path string) Read[DateTime] {
	d.ready()
	return readScalar(d, path, func(e *element) (DateTime, bool) { return ParseDateTime(e.text) })
}

// readNamed is readScalar with the node's name, for the reads whose bare
// number takes its unit from the name.
func readNamed[T any](d *Document, path string, coerce func(*element, string) (T, bool)) Read[T] {
	n, st := d.nodeAt(path)
	if n < 0 {
		var zero T
		return Read[T]{Value: zero, Status: st}
	}
	name := d.arena[n].name
	return readScalar(d, path, func(e *element) (T, bool) { return coerce(e, name) })
}

// ReadDuration is the full-tier duration read at path, in whole milliseconds:
// `500ms`, `30s`, `1h 30m`, `2d`. A bare number takes its unit from the field
// name when the name ends in one (`timeout-ms`, `delay_seconds`), else from
// unit, and is BadType with neither.
func (d *Document) ReadDuration(path string, unit DurationUnit) Read[time.Duration] {
	d.ready()
	return readNamed(d, path, func(e *element, name string) (time.Duration, bool) {
		bare := nameUnit(name, durationNames)
		if bare == DurationNone {
			bare = unit
		}
		ms, _, ok := parseDurationText(e.text, bare)
		return time.Duration(ms) * time.Millisecond, ok
	})
}

// ReadSize is the full-tier size read at path, in whole bytes: `512MB`,
// `1.5 GiB`. A bare number takes its unit the way a duration does. KB to TB
// are powers of 1024 unless decimal is set.
func (d *Document) ReadSize(path string, unit SizeUnit, decimal bool) Read[int64] {
	d.ready()
	return readNamed(d, path, func(e *element, name string) (int64, bool) {
		bare := nameUnit(name, sizeNames)
		if bare == SizeNone {
			bare = unit
		}
		n, _, ok := parseSizeText(e.text, bare, decimal)
		return n, ok
	})
}

// ReadString reads any value as a string: a raw block yields its content, an
// array its canonical bracket form. Escapes are applied.
func (d *Document) ReadString(path string) Read[string] {
	d.ready()
	n, st := d.nodeAt(path)
	if n < 0 {
		return Read[string]{Status: st}
	}
	v := &d.arena[n].value
	raw := d.rawOf(n)
	line := d.arena[n].line
	switch v.kind {
	case vEmpty:
		return Read[string]{Status: Empty, Raw: &raw}.at(line, nil)
	case vRaw:
		return Read[string]{Value: v.raw.content, Status: Good, Raw: &raw}.at(line, nil)
	case vCell:
		return Read[string]{Value: v.els[0].text, Status: Good, Raw: &raw}.at(line, &v.els[0])
	}
	// Canonical bracket form (quoting + escapes intact), so the string
	// re-parses to the same array, and `[80]` never reads as `80`.
	return Read[string]{Value: emitArray(v.els), Status: Good, Raw: &raw}.at(line, nil)
}

// ReadRaw reads raw-block content verbatim. Non-block values are BadType.
func (d *Document) ReadRaw(path string) Read[string] {
	d.ready()
	n, st := d.nodeAt(path)
	if n < 0 {
		return Read[string]{Status: st}
	}
	v := &d.arena[n].value
	raw := d.rawOf(n)
	line := d.arena[n].line
	switch v.kind {
	case vRaw:
		return Read[string]{Value: v.raw.content, Status: Good, Raw: &raw}.at(line, nil)
	case vEmpty:
		return Read[string]{Status: Empty, Raw: &raw}.at(line, nil)
	}
	return Read[string]{Status: BadType, Raw: &raw}.at(line, nil)
}

// ReadRawInfo reads the advisory info-string of a raw block ("" when absent).
func (d *Document) ReadRawInfo(path string) Read[string] {
	d.ready()
	n, st := d.nodeAt(path)
	if n < 0 {
		return Read[string]{Status: st}
	}
	v := &d.arena[n].value
	raw := d.rawOf(n)
	line := d.arena[n].line
	// An empty binding has no block, so no info string: `Empty`, the same as a `read_raw` on it. Only a value that is there and is not a block is a type mismatch.
	if v.kind == vRaw {
		return Read[string]{Value: v.raw.info, Status: Good, Raw: &raw}.at(line, nil)
	}
	if v.kind == vEmpty {
		return Read[string]{Status: Empty, Raw: &raw}.at(line, nil)
	}
	return Read[string]{Status: BadType, Raw: &raw}.at(line, nil)
}

func readArray[T any](d *Document, path string, coerce func(*element) (T, bool)) Read[[]T] {
	var zero T
	// Wildcard paths: one slot per instance, missing sub-paths keep their slot
	// (spec: never silently dropped). Each slot reads like a scalar of the
	// target type and records its own status; the aggregate is the worst one.
	r, ok := d.resolve(path)
	if !ok {
		return Read[[]T]{Value: []T{}, Status: BadPath}
	}
	switch r.kind {
	case resSlots:
		out := make([]T, 0, len(r.slots))
		sts := make([]Status, 0, len(r.slots))
		for _, slot := range r.slots {
			if slot == -1 {
				out = append(out, zero)
				sts = append(sts, NotFound)
				continue
			}
			if slot < 0 {
				out = append(out, zero)
				sts = append(sts, Multiple)
				continue
			}
			el, est := scalarElement(&d.arena[slot].value)
			if el == nil {
				out = append(out, zero)
				sts = append(sts, est)
				continue
			}
			val, cst := coerced(coerce, el)
			out = append(out, val)
			sts = append(sts, cst)
		}
		// No slots at all means the wildcard's parent is not there, so the
		// path did not resolve - Empty is for a node that is.
		status := NotFound
		if len(sts) > 0 {
			status = Good
			for _, s := range sts {
				if s > status {
					status = s
				}
			}
		}
		return Read[[]T]{Value: out, Status: status, Slots: sts}
	case resNone:
		return Read[[]T]{Value: []T{}, Status: NotFound}
	case resMany:
		return Read[[]T]{Value: []T{}, Status: Multiple}
	}
	v := &d.arena[r.one].value
	raw := d.rawOf(r.one)
	line := d.arena[r.one].line
	switch v.kind {
	case vEmpty:
		return Read[[]T]{Value: []T{}, Status: Empty, Raw: &raw}.at(line, nil)
	case vRaw:
		return Read[[]T]{Value: []T{}, Status: BadType, Raw: &raw}.at(line, nil)
	}
	out := make([]T, 0, len(v.els))
	sts := make([]Status, 0, len(v.els))
	status := Good
	for i := range v.els {
		val, cst := coerced(coerce, &v.els[i])
		out = append(out, val)
		sts = append(sts, cst)
		if cst > status {
			status = cst
		}
	}
	// A one-element value has a single scalar element, so the flag means the
	// same thing here as on the scalar read of the same node. `[]` is an empty
	// array, which is Good, where an empty value is Empty.
	var only *element
	if len(v.els) == 1 {
		only = &v.els[0]
	}
	return Read[[]T]{Value: out, Status: status, Raw: &raw, Slots: sts}.at(line, only)
}

// ReadIntArray is the full-tier integer-array read at path (per-slot statuses in Slots).
func (d *Document) ReadIntArray(path string) Read[[]int64] {
	d.ready()
	lvl := d.strictness
	return readArray(d, path, func(e *element) (int64, bool) { return parseIntText(e, lvl) })
}

// ReadFloatArray is the full-tier float-array read at path.
func (d *Document) ReadFloatArray(path string) Read[[]float64] {
	d.ready()
	lvl := d.strictness
	return readArray(d, path, func(e *element) (float64, bool) { return parseFloatText(e, lvl) })
}

// ReadBoolArray is the full-tier bool-array read at path.
func (d *Document) ReadBoolArray(path string) Read[[]bool] {
	d.ready()
	lvl := d.strictness
	return readArray(d, path, func(e *element) (bool, bool) { return parseBoolText(e.text, lvl) })
}

// ReadDateTimeArray is the full-tier datetime-array read at path.
func (d *Document) ReadDateTimeArray(path string) Read[[]DateTime] {
	d.ready()
	return readArray(d, path, func(e *element) (DateTime, bool) { return ParseDateTime(e.text) })
}

// ReadStringArray is the full-tier string-array read at path, escapes applied per element.
func (d *Document) ReadStringArray(path string) Read[[]string] {
	d.ready()
	return readArray(d, path, func(e *element) (string, bool) { return e.text, true })
}

// Full tier, status form: the value is only meaningful when the status is
// Good. Empty still comes back as non-Good here; use Read* to also get the
// empty value.

// GetInt is ReadInt reduced to (value, status).
func (d *Document) GetInt(path string) (int64, Status) {
	d.ready()
	r := d.ReadInt(path)
	return r.Value, r.Status
}

// GetFloat is ReadFloat reduced to (value, status).
func (d *Document) GetFloat(path string) (float64, Status) {
	d.ready()
	r := d.ReadFloat(path)
	return r.Value, r.Status
}

// GetBool is ReadBool reduced to (value, status).
func (d *Document) GetBool(path string) (bool, Status) {
	d.ready()
	r := d.ReadBool(path)
	return r.Value, r.Status
}

// GetString is ReadString reduced to (value, status).
func (d *Document) GetString(path string) (string, Status) {
	d.ready()
	r := d.ReadString(path)
	return r.Value, r.Status
}

// GetRaw is ReadRaw reduced to (value, status).
func (d *Document) GetRaw(path string) (string, Status) {
	d.ready()
	r := d.ReadRaw(path)
	return r.Value, r.Status
}

// GetRawInfo is ReadRawInfo reduced to (value, status).
func (d *Document) GetRawInfo(path string) (string, Status) {
	d.ready()
	r := d.ReadRawInfo(path)
	return r.Value, r.Status
}

// GetDateTime is ReadDateTime reduced to (value, status).
func (d *Document) GetDateTime(path string) (DateTime, Status) {
	d.ready()
	r := d.ReadDateTime(path)
	return r.Value, r.Status
}

// GetDuration is ReadDuration reduced to (value, status).
func (d *Document) GetDuration(path string, unit DurationUnit) (time.Duration, Status) {
	d.ready()
	r := d.ReadDuration(path, unit)
	return r.Value, r.Status
}

// GetSize is ReadSize reduced to (value, status).
func (d *Document) GetSize(path string, unit SizeUnit, decimal bool) (int64, Status) {
	d.ready()
	r := d.ReadSize(path, unit, decimal)
	return r.Value, r.Status
}

// The array forms of the same reduction. The status is the whole read's, so a
// partially-resolved array reports non-Good with the resolved slots still in
// the value; the per-slot statuses are the Read*Array tier's Slots.

// GetIntArray is ReadIntArray reduced to (value, status).
func (d *Document) GetIntArray(path string) ([]int64, Status) {
	d.ready()
	r := d.ReadIntArray(path)
	return r.Value, r.Status
}

// GetFloatArray is ReadFloatArray reduced to (value, status).
func (d *Document) GetFloatArray(path string) ([]float64, Status) {
	d.ready()
	r := d.ReadFloatArray(path)
	return r.Value, r.Status
}

// GetBoolArray is ReadBoolArray reduced to (value, status).
func (d *Document) GetBoolArray(path string) ([]bool, Status) {
	d.ready()
	r := d.ReadBoolArray(path)
	return r.Value, r.Status
}

// GetStringArray is ReadStringArray reduced to (value, status).
func (d *Document) GetStringArray(path string) ([]string, Status) {
	d.ready()
	r := d.ReadStringArray(path)
	return r.Value, r.Status
}

// GetDateTimeArray is ReadDateTimeArray reduced to (value, status).
func (d *Document) GetDateTimeArray(path string) ([]DateTime, Status) {
	d.ready()
	r := d.ReadDateTimeArray(path)
	return r.Value, r.Status
}

// Convenience tier: one value, one call-site fallback, no status to inspect.
// The fallback is returned unless the read is Good (matching the reference's
// get_int(path).unwrap_or(def)), so an empty/missing/bad/ambiguous read can
// never masquerade as a real zero. Array forms fall back to the whole default
// array; per-slot substitution is the ReadIntArray tier or the CLI --default.

// GetIntOr is the integer at path, or def when the read is not Good.
func (d *Document) GetIntOr(path string, def int64) int64 {
	d.ready()
	if r := d.ReadInt(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetFloatOr is the float at path, or def when the read is not Good.
func (d *Document) GetFloatOr(path string, def float64) float64 {
	d.ready()
	if r := d.ReadFloat(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetBoolOr is the bool at path, or def when the read is not Good.
func (d *Document) GetBoolOr(path string, def bool) bool {
	d.ready()
	if r := d.ReadBool(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetStringOr is the string at path, or def when the read is not Good.
func (d *Document) GetStringOr(path string, def string) string {
	d.ready()
	if r := d.ReadString(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetRawOr is the raw-block content at path, or def when the read is not Good.
func (d *Document) GetRawOr(path string, def string) string {
	d.ready()
	if r := d.ReadRaw(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetRawInfoOr is the raw block's info-string at path, or def when the read is
// not Good.
func (d *Document) GetRawInfoOr(path string, def string) string {
	d.ready()
	if r := d.ReadRawInfo(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetDateTimeOr is the datetime at path, or def when the read is not Good.
func (d *Document) GetDateTimeOr(path string, def DateTime) DateTime {
	d.ready()
	if r := d.ReadDateTime(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetDurationOr is the duration at path, or def when the read is not Good.
func (d *Document) GetDurationOr(path string, unit DurationUnit, def time.Duration) time.Duration {
	d.ready()
	if r := d.ReadDuration(path, unit); r.Status == Good {
		return r.Value
	}
	return def
}

// GetSizeOr is the size at path, or def when the read is not Good.
func (d *Document) GetSizeOr(path string, unit SizeUnit, decimal bool, def int64) int64 {
	d.ready()
	if r := d.ReadSize(path, unit, decimal); r.Status == Good {
		return r.Value
	}
	return def
}

// GetIntArrayOr is the integer array at path, or def when the read is not Good.
func (d *Document) GetIntArrayOr(path string, def []int64) []int64 {
	d.ready()
	if r := d.ReadIntArray(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetFloatArrayOr is the float array at path, or def when the read is not Good.
func (d *Document) GetFloatArrayOr(path string, def []float64) []float64 {
	d.ready()
	if r := d.ReadFloatArray(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetBoolArrayOr is the bool array at path, or def when the read is not Good.
func (d *Document) GetBoolArrayOr(path string, def []bool) []bool {
	d.ready()
	if r := d.ReadBoolArray(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetStringArrayOr is the string array at path, or def when the read is not Good.
func (d *Document) GetStringArrayOr(path string, def []string) []string {
	d.ready()
	if r := d.ReadStringArray(path); r.Status == Good {
		return r.Value
	}
	return def
}

// GetDateTimeArrayOr is the datetime array at path, or def when the read is not Good.
func (d *Document) GetDateTimeArrayOr(path string, def []DateTime) []DateTime {
	d.ready()
	if r := d.ReadDateTimeArray(path); r.Status == Good {
		return r.Value
	}
	return def
}

// ---------------------------------------------------------------------------
// Validator: schema-as-SHCL
// ---------------------------------------------------------------------------
// The schema is an ordinary parsed document: a flat list of `field: <path>`
// instances whose children are the constraints (closed vocabulary - see
// spec.md "Schema validation"). Validation reuses the accessor's path scan and
// the typed coercions, so document strictness composes for free. Schema faults
// (V09x) come first and the surviving constraints still check the document;
// the unknown-field sweep skips only when a fault cost a path spelling. One
// line-number space per result.

var schemaTypes = []string{
	"int",
	"float",
	"bool",
	"string",
	"datetime",
	"raw",
	"duration",
	"size",
	"int-array",
	"float-array",
	"bool-array",
	"string-array",
	"datetime-array",
}

type allowedKind int

const (
	allowInts allowedKind = iota
	allowFloats
	allowBools
	allowDates
	allowStrings
)

// The allowed set, pre-coerced at schema-build time into the constraint's type
// space so per-node checks are a plain contains.
type allowedSet struct {
	kind   allowedKind
	ints   []int64
	floats []float64
	bools  []bool
	dates  []DateTime
	strs   []string
}

type constraint struct {
	path     string // as written in the schema; message text only
	segs     []segment
	ty       string // member of schemaTypes; "" = untyped
	required bool
	allowed  *allowedSet
	minI     *int64
	maxI     *int64
	minF     *float64
	maxF     *float64
	// duration and size: the unit a bare number takes when the field name
	// gives none, base 10 for KB to TB, and the bounds as the schema wrote
	// them, since minI and maxI hold them in milliseconds or bytes.
	unitD        DurationUnit
	unitS        SizeUnit
	decimal      bool
	minText      *string
	maxText      *string
	repeat       *[2]uint64
	reopen       bool   // H002 suppressor only; validation ignores it
	inherits     string // fragment mounted at this path (subtree shape); "" = none
	inheritsLine int    // schema line of the `inherits` key, for V095
	// Generator-only (`shcl init`): validation ignores both.
	desc        *string // `desc`, a one-line description
	defaultText *string // `default`, emitted as an inline value
}

// An interpreted schema: the top-level constraints plus the named fragments
// their `inherits` keys can mount.
type schemaDef struct {
	cons  []constraint
	frags map[string][]constraint
	// False when a fault cost the schema a path spelling (unreadable `field:`
	// path, or a mount naming no declared fragment). Key-level faults keep
	// their entry's chain, so only these two classes can turn declared fields
	// into false unknowns - the sweep runs unless one of them happened.
	pathsComplete bool
}

// coerced is one slot of an array read: the coerced value, or the type's zero
// with BadType.
func coerced[T any](coerce func(*element) (T, bool), el *element) (T, Status) {
	if v, ok := coerce(el); ok {
		return v, Good
	}
	var zero T
	return zero, BadType
}

func vdiag(out *[]Diagnostic, line int, code, msg string) {
	*out = append(*out, Diagnostic{Line: line, Severity: SeverityError, Message: msg, Code: code})
}

// singleText is one scalar constraint value (escapes applied), or not.
func singleText(v *value) (string, bool) {
	if v.kind == vCell {
		return v.els[0].text, true
	}
	return "", false
}

// elementsOf is a schema value's elements: a scalar's one, or an array's.
func elementsOf(v *value) []element {
	if v.kind == vCell || v.kind == vArray {
		return v.els
	}
	return nil
}

// sameMoment reports two datetimes naming the same moment, whatever the
// spelling. The struct mirrors what was written, so 12:00:00Z and
// 12:00:00+00:00 are different values field by field while naming one time, and
// 12:00:00 and 12:00:00.0 differ only in written precision. A (value) selector
// matches on text, but an allowed set is about the value, so it compares here.
// An absent zone is local and matches no zone at all - that is the one spelling
// difference that is a real difference.
func sameMoment(a, b DateTime) bool {
	offset := func(z *Zone) (int, bool) {
		if z == nil {
			return 0, false
		}
		if z.Kind == ZoneUTC {
			return 0, true
		}
		return z.OffsetMinutes, true
	}
	ao, ahas := offset(a.Zone)
	bo, bhas := offset(b.Zone)
	if ahas != bhas || a.HasDate != b.HasDate || a.HasTime != b.HasTime {
		return false
	}
	if a.HasSeconds != b.HasSeconds || a.Second != b.Second {
		return false
	}
	if strings.TrimRight(a.Frac, "0") != strings.TrimRight(b.Frac, "0") {
		return false
	}
	if !ahas {
		a.Zone, b.Zone = nil, nil
		a.Frac, b.Frac = "", ""
		return a == b
	}
	// Zoned values are instants: the written clock less its offset, the date
	// carrying the day wrap. A time alone lives on a 24-hour cycle.
	minutes := func(dt DateTime, off int) int64 {
		hm := int64(dt.Hour*60 + dt.Minute - off)
		if dt.HasDate {
			return daysFromCivil(dt.Year, dt.Month, dt.Day)*1440 + hm
		}
		return ((hm % 1440) + 1440) % 1440
	}
	return minutes(a, ao) == minutes(b, bo)
}

// daysFromCivil is the day count since 1970-01-01, negative before it.
func daysFromCivil(y, m, d int) int64 {
	if m <= 2 {
		y--
	}
	yy := int64(y)
	era := yy / 400
	if yy < 0 && yy%400 != 0 {
		era--
	}
	yoe := yy - era*400
	doy := (153*int64((m+9)%12)+2)/5 + int64(d) - 1
	doe := yoe*365 + yoe/4 - yoe/100 + doy
	return era*146097 + doe - 719468
}

// buildSchema interprets a parsed schema document into constraints and
// fragments, plus any schema faults (V09x, schema-file lines). Whatever parsed
// cleanly is kept even when faults are present - a broken key drops that key,
// a broken field drops that field - so a caller can still check the document
// against the surviving constraints.
func buildSchema(schema *Document) (schemaDef, []Diagnostic) {
	var faults []Diagnostic
	var cons []constraint
	frags := map[string][]constraint{}
	pathsComplete := true
	for _, f := range schema.arena[root].children {
		node := &schema.arena[f]
		switch node.name {
		case "field":
			if c, ok := parseField(schema, f, &faults); ok {
				cons = append(cons, c)
			} else {
				pathsComplete = false
			}
		case "fragment":
			name, ok := singleText(&node.value)
			if !ok || name == "" {
				vdiag(&faults, node.line, "V094", "bad schema fragment")
				continue
			}
			// Two `fragment` blocks of one name never reach here: the parse
			// merges them into one node and reports H002. Kept as a guard in
			// case that changes, which is why no case pins it.
			if _, dup := frags[name]; dup {
				vdiag(&faults, node.line, "V094", fmt.Sprintf("bad schema fragment '%s': duplicate", diagName(name)))
				continue
			}
			var fcs []constraint
			for _, k := range schema.arena[f].children {
				kid := &schema.arena[k]
				if kid.name == "field" {
					if c, ok := parseField(schema, k, &faults); ok {
						fcs = append(fcs, c)
					} else {
						pathsComplete = false
					}
				} else {
					vdiag(&faults, kid.line, "V094", fmt.Sprintf("bad schema fragment '%s': unknown key '%s'", diagName(name), diagName(kid.name)))
				}
			}
			frags[name] = fcs
		default:
			vdiag(&faults, node.line, "V090", fmt.Sprintf("unknown schema key '%s'%s", diagName(node.name), metaHint))
		}
	}
	// Every mount must name a declared fragment; cycles (self or mutual) are
	// legal - expansion is demand-driven against a finite document.
	checkMount := func(c *constraint) {
		if c.inherits == "" {
			return
		}
		if _, ok := frags[c.inherits]; !ok {
			vdiag(&faults, c.inheritsLine, "V095", fmt.Sprintf("unknown schema fragment '%s'", diagName(c.inherits)))
			pathsComplete = false
		}
	}
	for i := range cons {
		checkMount(&cons[i])
	}
	for _, fcs := range frags {
		for i := range fcs {
			checkMount(&fcs[i])
		}
	}
	// One constraint per line in practice, so line order = file order.
	sort.SliceStable(faults, func(i, j int) bool { return faults[i].Line < faults[j].Line })
	return schemaDef{cons: cons, frags: frags, pathsComplete: pathsComplete}, faults
}

// metaHint is the tail of every V090, which points a program's own key at
// `meta`.
const metaHint = "; a program's own keys go under a field's 'meta'"

// parseField turns one `field:` instance (top-level or inside a fragment) into
// a constraint. ok=false = faults were reported and the constraint is dropped.
func parseField(schema *Document, f int, faults *[]Diagnostic) (constraint, bool) {
	node := &schema.arena[f]
	path, ok := singleText(&node.value)
	if !ok {
		vdiag(faults, node.line, "V093", "bad schema path")
		return constraint{}, false
	}
	scan, err := scanLookup(path)
	if err != nil && err.Error() == bracketLookup {
		vdiag(faults, node.line, "V093", fmt.Sprintf("bad schema path: %s; %s", schemaText(path), bracketLookup))
		return constraint{}, false
	}
	if err != nil || scan.hasValue {
		vdiag(faults, node.line, "V093", fmt.Sprintf("bad schema path: %s", schemaText(path)))
		return constraint{}, false
	}
	c := constraint{path: path, segs: scan.segments}
	// Deferred so `min: 1` may precede `type: int` in the file.
	var required *bool
	reopenSeen := false
	allowedAt := -1
	defaultAt := -1
	minAt := -1
	maxAt := -1
	unitAt := -1
	decimalKeyAt := -1
	for _, k := range schema.arena[f].children {
		kid := &schema.arena[k]
		if kid.value.isEmpty() {
			continue // dangling key: treated as absent
		}
		switch kid.name {
		case "type":
			t, ok := singleText(&kid.value)
			if ok {
				t = asciiLower(t)
			}
			switch {
			case ok && containsString(schemaTypes, t):
				if c.ty != "" {
					vdiag(faults, kid.line, "V092", "bad schema constraint 'type'")
				} else {
					c.ty = t
				}
			case ok:
				vdiag(faults, kid.line, "V091", fmt.Sprintf("unknown schema type '%s'", schemaText(t)))
			default:
				vdiag(faults, kid.line, "V092", "bad schema constraint 'type'")
			}
		case "required":
			t, ok := singleText(&kid.value)
			var b bool
			if ok {
				b, ok = parseBoolText(t, Standard)
			}
			if ok && required == nil {
				required = &b
			} else {
				vdiag(faults, kid.line, "V092", "bad schema constraint 'required'")
			}
		// Consumed by the H002 suppressor; validation itself ignores it, but
		// a bad value still faults so a typo cannot silently disavow nothing.
		case "reopen":
			t, ok := singleText(&kid.value)
			var b bool
			if ok {
				b, ok = parseBoolText(t, Standard)
			}
			if ok && !reopenSeen {
				reopenSeen = true
				c.reopen = b
			} else {
				vdiag(faults, kid.line, "V092", "bad schema constraint 'reopen'")
			}
		case "allowed":
			if (kid.value.kind == vCell || (kid.value.kind == vArray && len(kid.value.els) > 0)) && allowedAt < 0 {
				allowedAt = k
			} else {
				vdiag(faults, kid.line, "V092", "bad schema constraint 'allowed'")
			}
		case "min":
			if kid.value.kind == vCell && minAt < 0 {
				minAt = k
			} else {
				vdiag(faults, kid.line, "V092", "bad schema constraint 'min'")
			}
		case "max":
			if kid.value.kind == vCell && maxAt < 0 {
				maxAt = k
			} else {
				vdiag(faults, kid.line, "V092", "bad schema constraint 'max'")
			}
		case "unit":
			if kid.value.kind == vCell && unitAt < 0 {
				unitAt = k
			} else {
				vdiag(faults, kid.line, "V092", "bad schema constraint 'unit'")
			}
		case "decimal":
			t, ok := singleText(&kid.value)
			var b bool
			if ok {
				b, ok = parseBoolText(t, Standard)
			}
			if ok && decimalKeyAt < 0 {
				decimalKeyAt = k
				c.decimal = b
			} else {
				vdiag(faults, kid.line, "V092", "bad schema constraint 'decimal'")
			}
		case "repeat":
			if els := elementsOf(&kid.value); c.repeat == nil && (len(els) == 1 || len(els) == 2) {
				lo, okLo := parseIndex(els[0].text)
				hi, okHi := parseIndex(els[len(els)-1].text)
				if okLo && okHi && lo <= hi {
					c.repeat = &[2]uint64{lo, hi}
				} else {
					vdiag(faults, kid.line, "V092", "bad schema constraint 'repeat'")
				}
			} else {
				vdiag(faults, kid.line, "V092", "bad schema constraint 'repeat'")
			}
		case "inherits":
			t, ok := singleText(&kid.value)
			if ok && t != "" && c.inherits == "" {
				c.inherits = t
				c.inheritsLine = kid.line
			} else {
				vdiag(faults, kid.line, "V092", "bad schema constraint 'inherits'")
			}
		// Generator-only (`shcl init`); validation ignores both. First
		// occurrence wins (a merged schema could have two).
		case "desc":
			// The comment is prose, so an array's elements are all taken,
			// kept as written.
			if c.desc == nil && (kid.value.kind == vCell || kid.value.kind == vArray) {
				els := elementsOf(&kid.value)
				parts := make([]string, len(els))
				for i := range els {
					parts[i] = els[i].text
				}
				t := strings.Join(parts, ", ")
				c.desc = &t
			}
		case "default":
			if c.defaultText == nil {
				if t, ok := emitValueInline(&kid.value); ok {
					c.defaultText = &t
				}
				defaultAt = k
			}
		case "meta":
			// A program's own data. shcl reads none of it, the lines under it
			// included.
		default:
			vdiag(faults, kid.line, "V090", fmt.Sprintf("unknown schema key '%s'%s", diagName(kid.name), metaHint))
		}
	}
	// A raw block has no inline spelling, so a `default` that is one cannot reach
	// a generated line - it used to be dropped and the field emitted with no
	// value at all - and a `default` under `type: raw` goes out inline and then
	// fails its own type check.
	if defaultAt >= 0 {
		kid := &schema.arena[defaultAt]
		rawTyped := c.ty == "raw"
		if kid.value.kind == vRaw || (rawTyped && c.defaultText != nil) {
			vdiag(faults, kid.line, "V092", "bad schema constraint 'default'")
		}
	}
	if required != nil {
		c.required = *required
	}
	base := strings.TrimSuffix(c.ty, "-array")
	if base == "" {
		base = "string"
	}
	// `unit` and `decimal` belong to the types that read a bare number in one,
	// and a unit has to be one that type takes.
	if unitAt >= 0 {
		kid := &schema.arena[unitAt]
		t, _ := singleText(&kid.value)
		switch base {
		case "duration":
			c.unitD, _ = DurationUnitFromSpelling(t)
		case "size":
			c.unitS, _ = SizeUnitFromSpelling(t)
		}
		if c.unitD == DurationNone && c.unitS == SizeNone {
			vdiag(faults, kid.line, "V092", "bad schema constraint 'unit'")
		}
	}
	if decimalKeyAt >= 0 && base != "size" {
		vdiag(faults, schema.arena[decimalKeyAt].line, "V092", "bad schema constraint 'decimal'")
		c.decimal = false
	}
	// A duration or size bound is read the way the document's value is: its
	// own unit, then the field name's, then the schema's `unit`. A path that
	// ends in `*` has no one name to give it.
	name := ""
	if n := len(c.segs); n > 0 && !c.segs[n-1].star {
		name = c.segs[n-1].name
	}
	quantity := func(e *element) (int64, bool) {
		switch base {
		case "duration":
			bare := nameUnit(name, durationNames)
			if bare == DurationNone {
				bare = c.unitD
			}
			v, _, ok := parseDurationText(e.text, bare)
			return v, ok
		case "size":
			bare := nameUnit(name, sizeNames)
			if bare == SizeNone {
				bare = c.unitS
			}
			v, _, ok := parseSizeText(e.text, bare, c.decimal)
			return v, ok
		}
		return 0, false
	}
	if allowedAt >= 0 {
		kid := &schema.arena[allowedAt]
		els := kid.value.els
		// Schema values are read at Standard; only the document's values
		// coerce at the document's strictness.
		set := &allowedSet{}
		ok := true
		switch base {
		case "int":
			set.kind = allowInts
			for i := range els {
				v, o := parseIntText(&els[i], Standard)
				if !o {
					ok = false
					break
				}
				set.ints = append(set.ints, v)
			}
		case "float":
			set.kind = allowFloats
			for i := range els {
				v, o := parseFloatText(&els[i], Standard)
				if !o {
					ok = false
					break
				}
				set.floats = append(set.floats, v)
			}
		case "bool":
			set.kind = allowBools
			for i := range els {
				v, o := parseBoolText(els[i].text, Standard)
				if !o {
					ok = false
					break
				}
				set.bools = append(set.bools, v)
			}
		case "datetime":
			set.kind = allowDates
			for i := range els {
				v, o := ParseDateTime(els[i].text)
				if !o {
					ok = false
					break
				}
				set.dates = append(set.dates, v)
			}
		// A raw body has no element space to enumerate, and a duration or
		// size is bounded with min and max rather than listed.
		case "raw", "duration", "size":
			ok = false
		default:
			set.kind = allowStrings
			for i := range els {
				set.strs = append(set.strs, els[i].text)
			}
		}
		if ok {
			c.allowed = set
		} else {
			vdiag(faults, kid.line, "V092", "bad schema constraint 'allowed'")
		}
	}
	for _, mm := range []struct {
		at    int
		isMin bool
	}{{minAt, true}, {maxAt, false}} {
		if mm.at < 0 {
			continue
		}
		kid := &schema.arena[mm.at]
		el := &kid.value.els[0]
		key := "max"
		if mm.isMin {
			key = "min"
		}
		switch base {
		case "int":
			if v, ok := parseIntText(el, Standard); ok {
				if mm.isMin {
					c.minI = &v
				} else {
					c.maxI = &v
				}
			} else {
				vdiag(faults, kid.line, "V092", fmt.Sprintf("bad schema constraint '%s'", key))
			}
		case "float":
			if v, ok := parseFloatText(el, Standard); ok {
				if mm.isMin {
					c.minF = &v
				} else {
					c.maxF = &v
				}
			} else {
				vdiag(faults, kid.line, "V092", fmt.Sprintf("bad schema constraint '%s'", key))
			}
		case "duration", "size":
			if v, ok := quantity(el); ok {
				t := el.text
				if mm.isMin {
					c.minI, c.minText = &v, &t
				} else {
					c.maxI, c.maxText = &v, &t
				}
			} else {
				vdiag(faults, kid.line, "V092", fmt.Sprintf("bad schema constraint '%s'", key))
			}
		default:
			vdiag(faults, kid.line, "V092", fmt.Sprintf("bad schema constraint '%s'", key))
		}
	}
	// A lower bound above the upper one admits nothing, so every value fails
	// twice and the schema, not the config, is what has to change. Reported at
	// the max line. The range goes, not the field: a key-level fault keeps its
	// entry, so the path still legalizes its name chain for the unknown-field
	// sweep, and the document is not told off twice per value for a range it
	// could never have satisfied.
	crossed := (c.minI != nil && c.maxI != nil && *c.minI > *c.maxI) ||
		(c.minF != nil && c.maxF != nil && *c.minF > *c.maxF)
	if crossed {
		line := schema.arena[f].line
		if maxAt >= 0 {
			line = schema.arena[maxAt].line
		}
		vdiag(faults, line, "V092", "bad schema constraint 'max'")
		c.minI, c.maxI, c.minF, c.maxF = nil, nil, nil, nil
		c.minText, c.maxText = nil, nil
	}
	return c, true
}

func containsString(xs []string, s string) bool {
	for _, x := range xs {
		if x == s {
			return true
		}
	}
	return false
}

// emitValueInline re-emits a schema `default`/`allowed` value as an inline value
// (minimal quoting, an array in brackets). ok=false for empty or raw - neither
// has a usable one-line form. Used by the generator, not the validator.
func emitValueInline(v *value) (string, bool) {
	return emitValueText(v)
}

// ---------------------------------------------------------------------------
// Schema-driven generation: a schema + the Writer -> a commented starter config.
// ---------------------------------------------------------------------------

func allowedJoin(a *allowedSet) string {
	var parts []string
	switch a.kind {
	case allowInts:
		for _, x := range a.ints {
			parts = append(parts, strconv.FormatInt(x, 10))
		}
	case allowFloats:
		for _, x := range a.floats {
			parts = append(parts, FormatFloat(x))
		}
	case allowBools:
		for _, x := range a.bools {
			if x {
				parts = append(parts, "true")
			} else {
				parts = append(parts, "false")
			}
		}
	case allowDates:
		for _, x := range a.dates {
			parts = append(parts, x.String())
		}
	case allowStrings:
		parts = append(parts, a.strs...)
	}
	return strings.Join(parts, ", ")
}

// genAnnotation is the `## type, ...` line summarizing a constraint. Values
// keep their text, with a line break written as its escape.
func genAnnotation(c *constraint, tyname string) string {
	parts := []string{tyname}
	if c.unitD != DurationNone {
		parts[0] = tyname + " in " + c.unitD.Spelling()
	} else if c.unitS != SizeNone {
		parts[0] = tyname + " in " + c.unitS.Spelling()
	}
	if c.decimal {
		parts = append(parts, "KB to TB in powers of 1000")
	}
	if c.allowed != nil {
		parts = append(parts, "one of: "+allowedJoin(c.allowed))
	}
	// The bounds are their own part of the annotation line, not an alternative
	// to `allowed`. A field can have both, and the validator enforces both. A
	// duration or size bound reads the way the schema wrote it.
	switch {
	case c.minText != nil || c.maxText != nil:
		switch {
		case c.minText != nil && c.maxText != nil:
			parts = append(parts, *c.minText+"-"+*c.maxText)
		case c.minText != nil:
			parts = append(parts, ">= "+*c.minText)
		default:
			parts = append(parts, "<= "+*c.maxText)
		}
	case c.minI != nil || c.maxI != nil:
		switch {
		case c.minI != nil && c.maxI != nil:
			parts = append(parts, fmt.Sprintf("%d-%d", *c.minI, *c.maxI))
		case c.minI != nil:
			parts = append(parts, fmt.Sprintf(">= %d", *c.minI))
		default:
			parts = append(parts, fmt.Sprintf("<= %d", *c.maxI))
		}
	case c.minF != nil || c.maxF != nil:
		switch {
		case c.minF != nil && c.maxF != nil:
			parts = append(parts, FormatFloat(*c.minF)+"-"+FormatFloat(*c.maxF))
		case c.minF != nil:
			parts = append(parts, ">= "+FormatFloat(*c.minF))
		default:
			parts = append(parts, "<= "+FormatFloat(*c.maxF))
		}
	}
	if c.repeat != nil {
		if c.repeat[0] == c.repeat[1] {
			parts = append(parts, fmt.Sprintf("repeat %d", c.repeat[0]))
		} else {
			parts = append(parts, fmt.Sprintf("repeat %d-%d", c.repeat[0], c.repeat[1]))
		}
	}
	if c.required {
		parts = append(parts, "required")
	}
	return strings.Join(parts, ", ")
}

// genDefaultText: a default with a literal newline cannot sit on a value
// line; the quoted escaped spelling reads back to the same string.
func genDefaultText(v string) string {
	if !strings.Contains(v, "\n") {
		return v
	}
	return quoteText(v)
}

// Generate emits a commented, typed starter config from a schema (`shcl init
// --schema`). Paths that must exist (required, or a repeat lower bound of 1+)
// are live (their `default`, or an empty value); optional paths are commented
// out so the file is valid and minimal as-is. Prose the generator writes is
// `##` and a commented-out setting is `# `, so the two read apart; both are
// ordinary comments to the language, and nothing reads them back.
// A must-exist wildcard path whose
// parent gets materialized by another live line is generated too, in dotted
// form - otherwise the file would fail the very schema that produced it - and
// remaining wildcard or index paths (which cannot be materialized) are listed
// in a trailing comment block. A path whose last segment selects by value is
// written without that selector when it has a `default`, since a value after
// the selector would be ignored: `env(prod)` with `default: prod` is
// `env: prod`. The output always loads clean and validates
// clean against its schema, except a repeat lower bound of 2+ (identical
// generated lines would merge, so the shortfall is reported). The promise is
// checked against the finished text, both its load and its validation, so a
// line that does not load, or a schema whose own `default` breaks its field's
// constraints, is a fault (V097) instead of a starter config that fails the
// first time it is checked. A footer naming
// the format and pointing at the spec is written last unless noBanner; the
// flag is negative so leaving it alone writes the footer. faults != nil =
// schema faults (V09x), same as Validate / check --schema; a schema with a
// load error of its own is a lone V099, as `init` refuses it.
func Generate(schema *Document, noBanner bool) (string, []Diagnostic) {
	schema.ready()
	// A starter config from what survived a broken load would leave out the
	// fields on the broken lines with no word about them.
	if fault, ok := schemaLoadFault(schema); ok {
		return "", []Diagnostic{fault}
	}
	// Generation lays the whole schema out, so unlike validation it has no
	// safe partial mode: any fault fails it.
	def, faults := buildSchema(schema)
	if len(faults) > 0 {
		return "", faults
	}
	cons, cuts := expandMounts(&def)
	if len(cons) > genMaxFields {
		msg := fmt.Sprintf("schema expands past %d fields; fragments mounted at more than one path multiply", genMaxFields)
		return "", []Diagnostic{{Line: 0, Severity: SeverityError, Message: msg, Code: "V096"}}
	}
	mustExist := func(c *constraint) bool {
		return c.required || (c.repeat != nil && c.repeat[0] >= 1)
	}
	hasWild := func(c *constraint) bool {
		for _, s := range c.segs {
			if s.sel != nil && s.sel.kind == selWildcard {
				return true
			}
		}
		return false
	}
	// An index selector needs a pre-existing instance, which a starter config
	// has none of. A path deeper than a document may nest cannot be generated
	// either: the line would draw E016 on the way back in. A newline in a name
	// or a by-value selector is writable, since both are written escaped.
	// The reason doubles as the predicate, so the refusal below can never name a
	// path for a reason generation did not act on.
	whyUnwritable := func(c *constraint) string {
		if len(c.segs) > MaxDepth {
			return "it nests past the depth cap"
		}
		for _, s := range c.segs {
			if s.sel != nil && s.sel.kind == selByIndex {
				return "an index selector needs an instance that doesn't exist yet"
			}
			if s.star {
				return "a * name segment has no name to write"
			}
		}
		return ""
	}
	unwritable := func(c *constraint) bool { return whyUnwritable(c) != "" }
	// Live concrete paths materialize instances; decide which must-exist
	// wildcards get filled (their first-wildcard parent chain is a prefix of
	// some live path). Fixpoint: a fill can materialize another's parent.
	namesOf := func(segs []segment) []string {
		names := make([]string, len(segs))
		for j, s := range segs {
			names[j] = s.name
		}
		return names
	}
	isPrefix := func(p, parent []string) bool {
		if len(p) < len(parent) {
			return false
		}
		for j := range parent {
			if p[j] != parent[j] {
				return false
			}
		}
		return true
	}
	var live [][]string
	for i := range cons {
		c := &cons[i]
		if !hasWild(c) && !unwritable(c) && mustExist(c) {
			live = append(live, namesOf(c.segs))
		}
	}
	fill := make([]bool, len(cons))
	for {
		changed := false
		for i := range cons {
			c := &cons[i]
			if fill[i] || !hasWild(c) || unwritable(c) || !mustExist(c) {
				continue
			}
			k := 0
			for j, s := range c.segs {
				if s.sel != nil && s.sel.kind == selWildcard {
					k = j
					break
				}
			}
			parent := namesOf(c.segs[:k+1])
			// A wildcard in the last segment needs no other line to
			// materialize its parent: the line generated from it is that
			// instance.
			if k+1 == len(c.segs) {
				fill[i] = true
				live = append(live, namesOf(c.segs))
				changed = true
				continue
			}
			for _, p := range live {
				if isPrefix(p, parent) {
					fill[i] = true
					live = append(live, namesOf(c.segs))
					changed = true
					break
				}
			}
		}
		if !changed {
			break
		}
	}
	// A live line with a value materializes an instance with that value,
	// and a dotted child names the empty-valued instance instead - so `srv:
	// web` followed by `srv.port:` is two `srv` nodes, and the child never
	// ends up where the schema looks. Any line under such a parent selects it
	// by its value: `srv(web).port:`.
	// A filled wildcard emits a valued line of its own, so it belongs here too.
	// First wins, as the line it selects does: of two lines on one path the
	// first spelling is the one written, and its value is the instance.
	parentValues := map[string]string{}
	for i := range cons {
		c := &cons[i]
		if (!hasWild(c) || fill[i]) && !unwritable(c) && mustExist(c) && c.defaultText != nil {
			key := namesKey(namesOf(c.segs))
			if _, ok := parentValues[key]; !ok {
				parentValues[key] = *c.defaultText
			}
		}
	}
	// A commented line under a commented valued parent has the same problem
	// once both are uncommented, so it selects the parent's default too. A
	// live line keeps the dotted form under a commented parent: selecting by
	// value would make the optional parent exist.
	commentedValues := make(map[string]string, len(parentValues))
	for k, v := range parentValues {
		commentedValues[k] = v
	}
	for i := range cons {
		c := &cons[i]
		if !hasWild(c) && !unwritable(c) && !mustExist(c) && c.defaultText != nil {
			key := namesKey(namesOf(c.segs))
			if _, ok := commentedValues[key]; !ok {
				commentedValues[key] = *c.defaultText
			}
		}
	}
	// A path that cannot be written at all belongs in the trailing note, but one
	// that must exist can never be satisfied from there: the self-check would
	// then report the document as missing a path, which points at the config
	// rather than at the schema line that cannot be generated. A repeat lower
	// bound of 2 or more is the one documented shortfall - the line is emitted
	// once and the count reported - so it is not this fault.
	// Every such path is named, not just the first: fixing one only to be
	// refused over the next tells nobody how much is wrong.
	var blocked []Diagnostic
	for i := range cons {
		c := &cons[i]
		cannotSatisfy := c.required || (c.repeat != nil && c.repeat[0] == 1)
		if cannotSatisfy && unwritable(c) && !hasWild(c) {
			msg := "required path can't be generated: " + schemaText(c.path) +
				", because " + whyUnwritable(c)
			blocked = append(blocked, Diagnostic{Line: 0, Severity: SeverityError, Message: msg, Code: "V097"})
		}
	}
	if len(blocked) > 0 {
		return "", blocked
	}
	var b strings.Builder
	var wild [][2]string
	// Dropping a trailing `(*)` can render the same line a concrete sibling
	// already wrote; the first spelling wins. A line from a dropped `(value)`
	// selector is its own instance, so two of them with different values are
	// both written: `env(prod)` and `env(dev)` are two `env` lines. Each path
	// maps to nil once a plain line wrote it, or to the values written so far.
	emitted := map[string]map[string]bool{}
	// A child whose valued parent has no selector spelling cannot be written.
	var unspellable []Diagnostic
	// One block per generated line - its desc, annotation and binding - with
	// the path's names, so the blocks can be laid out in tree order below.
	type genBlock struct {
		names []string
		text  string
	}
	var blocks []genBlock
	// An optional field's line goes out commented, with the constraint it came
	// from, since the self-check below cannot see a comment.
	type genCommented struct {
		cons int
		line string
	}
	var commented []genCommented
	for i := range cons {
		c := &cons[i]
		tyname := c.ty
		if tyname == "" {
			tyname = "any"
		}
		if unwritable(c) || (hasWild(c) && !fill[i]) {
			wild = append(wild, [2]string{schemaText(c.path), tyname})
			continue
		}
		// A filled wildcard emits in dotted form, targeting the materialized
		// instance - by its value when the materializing line has one.
		// Rebuilt from the parsed segments, not by cutting text out of the
		// path: the same path can be written several ways, and only the
		// segments say what it means. Otherwise the schema's own spelling.
		values := parentValues
		if !mustExist(c) {
			values = commentedValues
		}
		underValuedParent := false
		for k := 1; k < len(c.segs); k++ {
			if _, ok := values[namesKey(namesOf(c.segs[:k]))]; ok && c.segs[k-1].sel == nil {
				underValuedParent = true
				break
			}
		}
		// A name with a newline has no verbatim spelling on a binding line;
		// the segment renderer escapes it, so such a path goes through there
		// whether or not it was filled.
		// A value after a last-segment selector is ignored, so a default there
		// goes on the bare path: the line materializes the instance, and
		// validation below decides whether the default names the one selected.
		last := c.segs[len(c.segs)-1].sel
		selectsByValue := c.defaultText != nil && last != nil && last.kind == selByValue
		// The schema's own spelling is kept when a file line reads it back as
		// the same path. A selector body holding a `#` is fine in a lookup and
		// opens a comment on a file line, so that one goes through the renderer.
		path, spelled := c.path, true
		if selectsByValue {
			segs := append([]segment(nil), c.segs...)
			segs[len(segs)-1].sel = nil
			path, spelled = genPathText(segs, values)
		} else if fill[i] || underValuedParent || !pathReadsBack(c.path, c.segs) {
			path, spelled = genPathText(c.segs, values)
		}
		if !spelled {
			unspellable = append(unspellable, Diagnostic{Line: 0, Severity: SeverityError, Code: "V097",
				Message: "required path can't be generated: " + schemaText(c.path) + ", because its parent's value has no selector spelling"})
			continue
		}
		dval := ""
		if c.defaultText != nil {
			dval = *c.defaultText
		}
		if vals, ok := emitted[path]; !ok {
			if selectsByValue {
				emitted[path] = map[string]bool{dval: true}
			} else {
				emitted[path] = nil
			}
		} else if vals == nil || !selectsByValue || vals[dval] {
			continue
		} else {
			vals[dval] = true
		}
		var block strings.Builder
		if c.desc != nil {
			for _, line := range strings.Split(*c.desc, "\n") {
				if line == "" {
					block.WriteString("##")
				} else {
					block.WriteString("## ")
				}
				block.WriteString(line)
				block.WriteByte('\n')
			}
		}
		block.WriteString("## ")
		// The annotation is a comment: a newline smuggled in via an allowed
		// string value must not break out of it.
		block.WriteString(schemaText(genAnnotation(c, tyname)))
		block.WriteByte('\n')
		prefix := "# "
		if mustExist(c) {
			prefix = ""
		}
		if c.defaultText != nil {
			line := path + ": " + genDefaultText(*c.defaultText) + "\n"
			block.WriteString(prefix)
			block.WriteString(line)
			if !mustExist(c) {
				commented = append(commented, genCommented{i, line})
			}
		} else {
			line := path + ":\n"
			block.WriteString(prefix)
			block.WriteString(line)
			if !mustExist(c) {
				commented = append(commented, genCommented{i, line})
			}
		}
		blocks = append(blocks, genBlock{namesOf(c.segs), block.String()})
	}
	// Tree order, first appearance first. A schema may list `a.host.srv`
	// before `a`, and emitted as listed with another field between them,
	// `a: x` re-opens `a` and the load hints it (H002) - in the one file meant
	// to show the format at its cleanest. Every prefix is ranked by where it
	// first appears, so a parent's block comes before its children's, siblings
	// keep schema order, and a schema already in tree order is unchanged.
	rank := map[string]int{}
	for _, bl := range blocks {
		for k := 1; k <= len(bl.names); k++ {
			key := namesKey(bl.names[:k])
			if _, ok := rank[key]; !ok {
				rank[key] = len(rank)
			}
		}
	}
	// A parent's key is a prefix of its children's, and a shorter key sorts
	// first; the sort is stable, so two blocks on one path keep their order.
	keys := make([][]int, len(blocks))
	for i, bl := range blocks {
		for k := 1; k <= len(bl.names); k++ {
			keys[i] = append(keys[i], rank[namesKey(bl.names[:k])])
		}
	}
	order := make([]int, len(blocks))
	for i := range order {
		order[i] = i
	}
	sort.SliceStable(order, func(x, y int) bool {
		kx, ky := keys[order[x]], keys[order[y]]
		for j := 0; j < len(kx) && j < len(ky); j++ {
			if kx[j] != ky[j] {
				return kx[j] < ky[j]
			}
		}
		return len(kx) < len(ky)
	})
	for n, i := range order {
		if n > 0 {
			b.WriteByte('\n')
		}
		b.WriteString(blocks[i].text)
	}
	// Cycle-cut mounts last: their "type" column names the fragment that
	// belongs at the path.
	wild = append(wild, cuts...)
	if len(wild) > 0 {
		if len(blocks) > 0 {
			b.WriteByte('\n')
		}
		b.WriteString("## These paths need an instance name, so they weren't generated:\n")
		for _, w := range wild {
			fmt.Fprintf(&b, "##   %s   %s\n", w[0], w[1])
		}
	}
	if len(unspellable) > 0 {
		return "", unspellable
	}
	if !noBanner {
		if b.Len() > 0 {
			b.WriteByte('\n')
		}
		b.WriteString(GenBanner)
	}
	// The output promises to validate clean against the schema that produced
	// it, so check that here rather than trusting each branch above. A
	// `default` outside its own field's constraints is the schema's fault, and
	// the author should hear about it instead of getting a starter config that
	// fails the first time it is checked. The one sanctioned shortfall is a
	// V007 for a repeat lower bound of 2+: generating that many identical
	// lines merges them into one. A lower bound of 1 is a must-exist path
	// like any other, so its V007 is a fault.
	// The load comes first, in the order check --schema prints: a line that
	// does not load is refused even when validation happens to pass without it.
	text := b.String()
	gdoc := Parse(text)
	var bad []Diagnostic
	for _, d := range gdoc.diags {
		if d.Severity == SeverityError {
			bad = append(bad, Diagnostic{
				Line:     0,
				Severity: SeverityError,
				Code:     "V097",
				Message:  "generated text doesn't load: " + d.Code + " " + d.Message,
			})
		}
	}
	for _, d := range gdoc.Validate(schema) {
		if d.Severity == SeverityError && !(d.Code == "V007" && v007Sanctioned(d.Message)) {
			bad = append(bad, Diagnostic{
				Line:     0,
				Severity: SeverityError,
				Code:     "V097",
				Message:  "generated value fails the schema that produced it: " + d.Message,
			})
		}
	}
	// A commented default fails the same check once someone uncomments it. Each
	// line is read back alone and only its value is checked: uncommenting every
	// line at once would pair a valued parent with a dotted child, which names
	// a second instance, and fault a schema whose lines each work. The value is
	// found through the field's own path, the way validation finds it, so a
	// default naming another instance than the path selects is caught here
	// as it is for a required field.
	for _, cm := range commented {
		one := Parse(cm.line)
		for _, d := range one.diags {
			if d.Severity == SeverityError {
				bad = append(bad, Diagnostic{
					Line:     0,
					Severity: SeverityError,
					Code:     "V097",
					Message:  "generated text doesn't load: " + d.Code + " " + d.Message,
				})
			}
		}
		if len(one.arena[root].children) == 0 {
			continue
		}
		var ctxs []vContext
		one.vContexts([]int{root}, cons[cm.cons].segs, 0, &ctxs)
		var nodes []int
		for _, cx := range ctxs {
			nodes = append(nodes, cx.found...)
		}
		if len(nodes) == 0 {
			bad = append(bad, Diagnostic{
				Line:     0,
				Severity: SeverityError,
				Code:     "V097",
				Message:  "generated value fails the schema that produced it: default doesn't name the instance its path selects: " + schemaText(cons[cm.cons].path),
			})
			continue
		}
		var found []Diagnostic
		for _, n := range nodes {
			one.vNode(&cons[cm.cons], n, &found)
		}
		for _, d := range found {
			if d.Severity == SeverityError {
				bad = append(bad, Diagnostic{
					Line:     0,
					Severity: SeverityError,
					Code:     "V097",
					Message:  "generated value fails the schema that produced it: " + d.Message,
				})
			}
		}
	}
	if len(bad) > 0 {
		return "", bad
	}
	return text, nil
}

// genMaxFields is the ceiling on how many fields one schema may expand to.
// Fragments that mount each other at more than one path multiply, so a short
// schema can otherwise ask for more output than the machine can hold; past
// this the generator reports a schema fault rather than running until
// something breaks.
const genMaxFields = 10000

// GenBanner is the footer telling whoever opens the generated file what the
// format is and where its spec lives. It is output, so every binding emits
// these bytes exactly; the Legal line names SHCL as its subject so it cannot
// be read as a claim over the config it sits in. Exported because a program
// that creates a config file of its own writes the same block, and a second
// copy of a byte-for-byte contract drifts.
const GenBanner = "##\n" +
	"## This config file format is SHCL.\n" +
	"## \"Simple Hierarchical Config Language\"\n" +
	"##    Format   3.0\n" +
	"##    Home     https://github.com/yottacore/shcl\n" +
	"##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n" +
	"##    Legal    SHCL is Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]. License: MIT. No warranty.\n" +
	"##\n"

// v007Sanctioned reports whether a V007 from the self-check is the sanctioned
// kind: its message ends `: N not in LO..HI`, and LO is 2 or more.
func v007Sanctioned(message string) bool {
	i := strings.LastIndex(message, " not in ")
	if i < 0 {
		return false
	}
	lo, _, _ := strings.Cut(message[i+len(" not in "):], "..")
	n, err := strconv.ParseUint(lo, 10, 64)
	return err == nil && n >= 2
}

// namesKey joins segment names for the parent-value map, each length-prefixed
// so no name content can make two different prefixes read the same.
func namesKey(names []string) string {
	var b strings.Builder
	for _, n := range names {
		b.WriteString(strconv.Itoa(len(n)))
		b.WriteByte(':')
		b.WriteString(n)
	}
	return b.String()
}

// genSelectorText is the selector body that picks out the instance a line
// `name: v` makes, or false when no body can. It is built from the element
// the reader takes out of that line's value, and each candidate is scanned
// back the way a file line is scanned, so none of the scanner's rules is
// copied here to go stale. That copy was the cause twice: an all-digit body
// past 64 bits, and a quoted array element written as the body. The spelling
// the value was written in goes first. A selector matches one plain value,
// never an array, so an array has no body.
func genSelectorText(v string) (string, bool) {
	spelled := genDefaultText(v)
	var tok Tokens
	TokenizeValue(spelled, 0, RulesCurrent, &tok)
	if len(tok.Elements) != 1 || tok.Array >= 0 {
		return "", false
	}
	only := &tok.Elements[0]
	text := pieceText(only, spelled)
	type try struct {
		body   string
		quoted bool
	}
	var tries []try
	if only.Quote == QuoteSingle || only.Quote == QuoteDouble {
		tries = append(tries, try{spelled[tok.Value[0]:tok.Value[1]], true})
	}
	tries = append(tries, try{text, false}, try{quoteText(text), true})
	for _, t := range tries {
		if selectorReadsBack(t.body, text, t.quoted) {
			return t.body, true
		}
	}
	return "", false
}

// selectorReadsBack reports whether body between parens on a file line
// reads back as a value selector for text, quoted or bare as asked.
func selectorReadsBack(body, text string, quoted bool) bool {
	line := "x(" + body + "):"
	// The tokenizer reads one line and never sees a line end, so text with a
	// real line break would read back here and then be written across two lines,
	// which is not the same path. A file line cannot hold one, so refuse and let
	// the escaped spelling be tried instead.
	if strings.ContainsAny(line, "\n\r") {
		return false
	}
	var tok Tokens
	Tokenize(line, ':', false, RulesCurrent, &tok)
	if tok.Comment >= 0 || tok.Misspelled >= 0 || pathFault(&tok, line) != nil {
		return false
	}
	ps, err := pathOf(&tok, line)
	if err != nil || len(ps.segments) != 1 {
		return false
	}
	sel := ps.segments[0].sel
	return sel != nil && sel.kind == selByValue && sel.value == text && sel.quoted == quoted
}

// pathReadsBack reports whether a schema path written on a file line reads
// back as the same segments. A lookup path takes spellings a file line does
// not.
func pathReadsBack(path string, segs []segment) bool {
	line := path + ":"
	// The tokenizer reads one line and never sees a line end, so text with a
	// real line break would read back here and then be written across two lines,
	// which is not the same path. A file line cannot hold one, so refuse and let
	// the escaped spelling be tried instead.
	if strings.ContainsAny(line, "\n\r") {
		return false
	}
	var tok Tokens
	Tokenize(line, ':', false, RulesCurrent, &tok)
	if tok.Comment >= 0 || tok.Misspelled >= 0 || pathFault(&tok, line) != nil {
		return false
	}
	ps, err := pathOf(&tok, line)
	if err != nil || len(ps.segments) != len(segs) {
		return false
	}
	for k, a := range ps.segments {
		b := segs[k]
		if a.name != b.name || a.star != b.star || (a.sel == nil) != (b.sel == nil) {
			return false
		}
		if a.sel != nil && *a.sel != *b.sel {
			return false
		}
	}
	return true
}

// genPathText renders parsed segments back as a dotted path, dropping
// wildcard selectors (a generated line targets the one instance it
// materializes) and quoting a name that needs it, so the result is a path the
// scanner reads back the same. A segment whose prefix names a live line
// with a value selects that instance by the value, in place of a wildcard
// or a bare name. False when a selector has no spelling a file line reads
// back.
func genPathText(segs []segment, parentValues map[string]string) (string, bool) {
	var out strings.Builder
	names := make([]string, 0, len(segs))
	for i, s := range segs {
		if i > 0 {
			out.WriteByte('.')
		}
		if s.star {
			out.WriteByte('*')
		} else {
			out.WriteString(emitName(s.name))
		}
		names = append(names, s.name)
		if v, ok := parentValues[namesKey(names)]; ok && i+1 < len(segs) && (s.sel == nil || s.sel.kind != selByValue) {
			body, ok := genSelectorText(v)
			if !ok {
				return "", false
			}
			out.WriteByte('(')
			out.WriteString(body)
			out.WriteByte(')')
			continue
		}
		if s.sel != nil {
			switch s.sel.kind {
			case selByValue:
				// The body as the schema meant it: a quoted one stays quoted,
				// and a bare one goes bare when a file line reads it back.
				text, quotedBody := s.sel.value, quoteText(s.sel.value)
				var body string
				switch {
				case !s.sel.quoted && selectorReadsBack(text, text, false):
					body = text
				case selectorReadsBack(quotedBody, text, true):
					body = quotedBody
				default:
					return "", false
				}
				out.WriteByte('(')
				out.WriteString(body)
				out.WriteByte(')')
			case selByIndex:
				fmt.Fprintf(&out, "(%d)", s.sel.index)
			case selWildcard:
			}
		}
	}
	return out.String(), true
}

// expandMounts inlines every fragment mount into a flat constraint list,
// depth-first in schema order, each field's path and segments prefixed by its
// mount's. A mount whose fragment is already expanding (a cycle) stops there
// and is returned as (path, fragment name) for the trailing not-generated
// block.
func expandMounts(def *schemaDef) ([]constraint, [][2]string) {
	var out []constraint
	var cuts [][2]string
	var stack []string
	var walk func(list []constraint, atPath string, atSegs []segment, mounted bool)
	walk = func(list []constraint, atPath string, atSegs []segment, mounted bool) {
		for i := range list {
			cc := list[i]
			if mounted {
				cc.path = atPath + "." + list[i].path
				// Fresh backing array per clone: appending to a shared one
				// would let sibling clones stomp each other's segments.
				segs := make([]segment, 0, len(atSegs)+len(list[i].segs))
				segs = append(segs, atSegs...)
				segs = append(segs, list[i].segs...)
				cc.segs = segs
			}
			path := cc.path
			segs := cc.segs
			if len(out) > genMaxFields {
				return
			}
			out = append(out, cc)
			if fr := list[i].inherits; fr != "" {
				onStack := false
				for _, x := range stack {
					if x == fr {
						onStack = true
						break
					}
				}
				// A chain long enough to outrun the stack, or a mount that
				// re-enters, stops here and is noted instead of expanded.
				if onStack || len(stack) >= MaxDepth {
					cuts = append(cuts, [2]string{schemaText(path), schemaText(fr)})
				} else if fcs, ok := def.frags[fr]; ok {
					stack = append(stack, fr)
					walk(fcs, path, segs, true)
					stack = stack[:len(stack)-1]
				}
			}
		}
	}
	walk(def.cons, "", nil, false)
	return out, cuts
}

// editDistance is the Levenshtein distance capped at cap, for the "did you
// mean" prose (never the code): anything past the cap comes back as cap + 1.
// Only the band |i - j| <= cap of the table is computed, so a pair costs
// linear time in the names' length, and a length gap past the cap needs no
// table at all.
func editDistance(a, b string, cap int) int {
	ar := []rune(a)
	br := []rune(b)
	inf := cap + 1
	if absDiff(len(ar), len(br)) > cap {
		return inf
	}
	prev := make([]int, len(br)+1)
	cur := make([]int, len(br)+1)
	for j := range prev {
		prev[j] = minInt(j, inf)
		cur[j] = inf
	}
	for i := 1; i <= len(ar); i++ {
		cur[0] = minInt(i, inf)
		lo := maxInt(i-cap, 1)
		hi := minInt(i+cap, len(br))
		if lo > 1 {
			cur[lo-1] = inf
		}
		rowMin := cur[0]
		for j := lo; j <= hi; j++ {
			cost := 1
			if ar[i-1] == br[j-1] {
				cost = 0
			}
			cur[j] = minInt(min3(prev[j]+1, cur[j-1]+1, prev[j-1]+cost), inf)
			rowMin = minInt(rowMin, cur[j])
		}
		if hi < len(br) {
			cur[hi+1] = inf
		}
		// No cell in a later row can come back under this row's minimum.
		if rowMin > cap {
			return inf
		}
		prev, cur = cur, prev
	}
	return prev[len(br)]
}

func absDiff(a, b int) int {
	if a > b {
		return a - b
	}
	return b - a
}

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
}

func maxInt(a, b int) int {
	if a > b {
		return a
	}
	return b
}

func min3(a, b, c int) int {
	if b < a {
		a = b
	}
	if c < a {
		a = c
	}
	return a
}

// schemaLoadFault is the lone V099 that every schema entry point gives a
// schema with load errors of its own. Validation's own codes are V and are not
// load errors: a document that came through LoadAndValidate holds some.
func schemaLoadFault(schema *Document) (Diagnostic, bool) {
	for _, d := range schema.diags {
		if d.Severity == SeverityError && !strings.HasPrefix(d.Code, "V") {
			return Diagnostic{Line: 0, Severity: SeverityError, Message: "schema failed to load", Code: "V099"}, true
		}
	}
	return Diagnostic{}, false
}

// Validate checks this document against a schema document (itself plain SHCL -
// spec.md "Schema validation"). An empty result means the document conforms.
// A schema with a load error of its own gives a lone V099 and checks nothing,
// the same answer as LoadAndValidate and `check --schema`.
// Diagnostic lines are document lines (0 = document scope); schema faults
// (V09x, schema-file lines) come first, and the surviving constraints still
// check the document. The unknown-field sweep runs too, unless a fault cost
// the schema a path spelling (an unreadable `field:` path, or a mount naming
// no declared fragment) - only those can turn declared fields into false
// unknowns; a key-level fault keeps its entry's chain.
// The H001/H002 hints a schema disavows are NOT dropped by this call: they
// live on the parse's diagnostics, which validation does not touch. Parse then
// validate and they are still there - apply SuppressDeclaredRepeats /
// SuppressDeclaredReopens yourself, or use LoadAndValidate, which runs both
// for you.
func (d *Document) Validate(schema *Document) []Diagnostic {
	d.ready()
	schema.ready()
	// A schema that did not load would drop the constraints on its broken
	// lines, or report every field as unknown - either way blaming the
	// document for the schema.
	if fault, ok := schemaLoadFault(schema); ok {
		return []Diagnostic{fault}
	}
	def, faults := buildSchema(schema)
	out := faults
	// One mount set for the whole schema: two top-level paths can resolve to
	// the same node and mount the same fragment there, and the spec says each
	// fragment runs once per node.
	mounted := make(map[fragMount]bool)
	for i := range def.cons {
		d.vCheckFrom(&def.cons[i], &def, root, 0, &out, mounted)
	}
	if def.pathsComplete {
		d.vUnknown(&def, &out)
	}
	return out
}

type vContext struct {
	anchor int
	found  []int
}

// vContexts collects resolution contexts: the whole document for a plain path;
// each enclosing instance for the part of a path after a wildcard. required/
// repeat evaluate per context (anchor line 0 = document scope), so
// `server(*).port` + required means a port under EACH server - vacuously true
// with no servers.
func (d *Document) vContexts(start []int, segs []segment, anchor int, out *[]vContext) {
	cur := start
	for i, seg := range segs {
		var next []int
		for _, n := range cur {
			if seg.star {
				next = append(next, d.arena[n].children...)
			} else {
				next = append(next, d.childrenNamed(n, seg.name)...)
			}
		}
		if seg.star {
			// Name wildcard: same per-instance split as `(*)`, any child name.
			rest := segs[i+1:]
			if len(rest) == 0 {
				*out = append(*out, vContext{anchor: anchor, found: next})
			} else {
				for _, inst := range next {
					d.vContexts([]int{inst}, rest, d.arena[inst].line, out)
				}
			}
			return
		}
		if seg.sel == nil {
			cur = next
			continue
		}
		switch seg.sel.kind {
		case selByValue:
			want := seg.sel.value
			cur = nil
			for _, c := range next {
				if singleScalar(&d.arena[c].value) && dispKey(&d.arena[c].value) == want {
					cur = append(cur, c)
				}
			}
		case selByIndex:
			// Compare in uint64 like the sibling sites: int() of a huge index
			// wraps negative and the bounds check would pass straight into a panic.
			if seg.sel.index < uint64(len(next)) {
				cur = []int{next[seg.sel.index]}
			} else {
				cur = nil
			}
		case selWildcard:
			rest := segs[i+1:]
			if len(rest) == 0 {
				*out = append(*out, vContext{anchor: anchor, found: next})
			} else {
				for _, inst := range next {
					d.vContexts([]int{inst}, rest, d.arena[inst].line, out)
				}
			}
			return
		}
	}
	*out = append(*out, vContext{anchor: anchor, found: cur})
}

// fragMount keys one (fragment, node) pair; a struct key, not a joined
// string, so a fragment name containing the separator cannot collide.
type fragMount struct {
	fr string
	n  int
}

// A mounted fragment's fields run per resolved node, right after that node's
// own checks, in fragment order - depth-first, so diagnostic order stays
// derivable. Termination is structural: every mount descends at least one
// document level, and the document is finite.
func (d *Document) vCheckFrom(
	c *constraint, def *schemaDef, start, anchor0 int, out *[]Diagnostic, mounted map[fragMount]bool,
) {
	var ctxs []vContext
	d.vContexts([]int{start}, c.segs, anchor0, &ctxs)
	for _, ctx := range ctxs {
		if c.required && len(ctx.found) == 0 {
			vdiag(out, ctx.anchor, "V002", fmt.Sprintf("required path missing: %s", schemaText(c.path)))
		}
		if c.repeat != nil {
			n := uint64(len(ctx.found))
			if n < c.repeat[0] || n > c.repeat[1] {
				vdiag(out, ctx.anchor, "V007", fmt.Sprintf("instance count out of bounds at '%s': %d not in %d..%d",
					schemaText(c.path), n, c.repeat[0], c.repeat[1]))
			}
		} else {
			d.vRepeated(c, ctx.found, out)
		}
		for _, n := range ctx.found {
			d.vNode(c, n, out)
			if c.inherits != "" {
				if fcs, ok := def.frags[c.inherits]; ok {
					// Two constraints can resolve to the same node and mount the
					// same fragment there. The second mount would repeat the
					// first's work and its diagnostics, and repeating it per
					// level is what makes a recursive schema cost double per
					// document level, so each pair is done once.
					key := fragMount{fr: c.inherits, n: n}
					if !mounted[key] {
						mounted[key] = true
						for i := range fcs {
							d.vCheckFrom(&fcs[i], def, n, d.arena[n].line, out, mounted)
						}
					}
				}
			}
		}
	}
}

// A field the schema gives no `repeat` reads as one value, so the same
// leaf written twice under one parent (H001's shape, or a merged block's
// children) passes every per-node check and then reads Multiple. Instances
// with children are the table idiom and stay legal, and a `(*)` leaf names
// its instances. A `*` leaf has no one name. Same-parent nodes are
// adjacent in `found`, one run per parent.
func (d *Document) vRepeated(c *constraint, found []int, out *[]Diagnostic) {
	if len(c.segs) == 0 {
		return
	}
	if last := c.segs[len(c.segs)-1]; last.star || last.sel != nil && last.sel.kind == selWildcard {
		return
	}
	for i := 0; i < len(found); {
		j, leaves := i, true
		for j < len(found) && d.arena[found[j]].parent == d.arena[found[i]].parent {
			leaves = leaves && len(d.arena[found[j]].children) == 0
			j++
		}
		if j-i > 1 && leaves {
			vdiag(out, d.arena[found[i+1]].line, "V008", fmt.Sprintf("repeated field at '%s': %d lines, and the schema has no repeat for it",
				schemaText(c.path), j-i))
		}
		i = j
	}
}

func (d *Document) vNode(c *constraint, n int, out *[]Diagnostic) {
	node := &d.arena[n]
	line := node.line
	base := strings.TrimSuffix(c.ty, "-array")
	isArray := strings.HasSuffix(c.ty, "-array")
	wrong := func() {
		vdiag(out, line, "V003", fmt.Sprintf("wrong type at '%s': value isn't a valid %s", schemaText(c.path), c.ty))
	}
	switch node.value.kind {
	// Empty passes everything; required already counted it as present.
	case vEmpty:
	case vRaw:
		// A raw block satisfies `raw` and scalar `string` (any value reads as a
		// string); every other kind is a type miss.
		if c.ty != "" && (base != "raw" && base != "string" || isArray) {
			wrong()
			return
		}
		if c.allowed != nil && c.allowed.kind == allowStrings {
			if !containsString(c.allowed.strs, node.value.raw.content) {
				vdiag(out, line, "V004", fmt.Sprintf("value not allowed at '%s': %s", schemaText(c.path), oneLine(node.value.raw.content)))
			}
		}
	case vCell, vArray:
		els := node.value.els
		if base == "raw" {
			wrong()
			return
		}
		// A string read of an array is its bracket form, so that is the text
		// the allowed set sees: `x: 80` and `x: [80]` are two values.
		if !isArray && (base == "string" || base == "") && node.value.kind == vArray {
			text := node.value.display()
			if c.allowed != nil && c.allowed.kind == allowStrings && !containsString(c.allowed.strs, text) {
				// The bracket form, cut short like any list in a message.
				// The emitter's text is one line already.
				shown := make([]string, 0, diagListMax)
				for i := 0; i < len(els) && i < diagListMax; i++ {
					shown = append(shown, diagElement(&els[i]))
				}
				brief := "[" + diagList(shown, len(els)) + "]" + diagMore(len(els))
				vdiag(out, line, "V004", fmt.Sprintf("value not allowed at '%s': %s", schemaText(c.path), brief))
			}
			return
		}
		// A scalar kind on a multi-element value is the array-where-one-scalar-
		// expected miss.
		if !isArray && len(els) > 1 {
			wrong()
			return
		}
		switch base {
		case "int":
			vals := make([]int64, 0, len(els))
			for i := range els {
				v, ok := parseIntText(&els[i], d.strictness)
				if !ok {
					wrong()
					return
				}
				vals = append(vals, v)
			}
			if c.allowed != nil && c.allowed.kind == allowInts {
				for i, v := range vals {
					if !containsInt(c.allowed.ints, v) {
						vdiag(out, line, "V004", fmt.Sprintf("value not allowed at '%s': %s", schemaText(c.path), oneLine(els[i].text)))
						break
					}
				}
			}
			if c.minI != nil {
				if i := firstIntBelow(vals, *c.minI); i >= 0 {
					vdiag(out, line, "V005", fmt.Sprintf("value below min %d at '%s': %s", *c.minI, schemaText(c.path), oneLine(els[i].text)))
				}
			}
			if c.maxI != nil {
				if i := firstIntAbove(vals, *c.maxI); i >= 0 {
					vdiag(out, line, "V006", fmt.Sprintf("value above max %d at '%s': %s", *c.maxI, schemaText(c.path), oneLine(els[i].text)))
				}
			}
		case "float":
			vals := make([]float64, 0, len(els))
			for i := range els {
				v, ok := parseFloatText(&els[i], d.strictness)
				if !ok {
					wrong()
					return
				}
				vals = append(vals, v)
			}
			if c.allowed != nil && c.allowed.kind == allowFloats {
				for i, v := range vals {
					if !containsFloat(c.allowed.floats, v) {
						vdiag(out, line, "V004", fmt.Sprintf("value not allowed at '%s': %s", schemaText(c.path), oneLine(els[i].text)))
						break
					}
				}
			}
			if c.minF != nil {
				if i := firstFloatBelow(vals, *c.minF); i >= 0 {
					vdiag(out, line, "V005", fmt.Sprintf("value below min %s at '%s': %s", FormatFloat(*c.minF), schemaText(c.path), oneLine(els[i].text)))
				}
			}
			if c.maxF != nil {
				if i := firstFloatAbove(vals, *c.maxF); i >= 0 {
					vdiag(out, line, "V006", fmt.Sprintf("value above max %s at '%s': %s", FormatFloat(*c.maxF), schemaText(c.path), oneLine(els[i].text)))
				}
			}
		case "bool":
			vals := make([]bool, 0, len(els))
			for i := range els {
				v, ok := parseBoolText(els[i].text, d.strictness)
				if !ok {
					wrong()
					return
				}
				vals = append(vals, v)
			}
			if c.allowed != nil && c.allowed.kind == allowBools {
				for i, v := range vals {
					if !containsBool(c.allowed.bools, v) {
						vdiag(out, line, "V004", fmt.Sprintf("value not allowed at '%s': %s", schemaText(c.path), oneLine(els[i].text)))
						break
					}
				}
			}
		case "datetime":
			vals := make([]DateTime, 0, len(els))
			for i := range els {
				v, ok := ParseDateTime(els[i].text)
				if !ok {
					wrong()
					return
				}
				vals = append(vals, v)
			}
			if c.allowed != nil && c.allowed.kind == allowDates {
				for i, v := range vals {
					if !containsDate(c.allowed.dates, v) {
						vdiag(out, line, "V004", fmt.Sprintf("value not allowed at '%s': %s", schemaText(c.path), oneLine(els[i].text)))
						break
					}
				}
			}
		// A bare number takes its unit from the field name first, as the read
		// does, then the schema's `unit`.
		case "duration", "size":
			vals := make([]int64, 0, len(els))
			for i := range els {
				var v int64
				var ok bool
				if base == "duration" {
					bare := nameUnit(node.name, durationNames)
					if bare == DurationNone {
						bare = c.unitD
					}
					v, _, ok = parseDurationText(els[i].text, bare)
				} else {
					bare := nameUnit(node.name, sizeNames)
					if bare == SizeNone {
						bare = c.unitS
					}
					v, _, ok = parseSizeText(els[i].text, bare, c.decimal)
				}
				if !ok {
					wrong()
					return
				}
				vals = append(vals, v)
			}
			if c.allowed != nil && c.allowed.kind == allowInts {
				for i, v := range vals {
					if !containsInt(c.allowed.ints, v) {
						vdiag(out, line, "V004", fmt.Sprintf("value not allowed at '%s': %s", schemaText(c.path), oneLine(els[i].text)))
						break
					}
				}
			}
			if c.minI != nil && c.minText != nil {
				for i, v := range vals {
					if v < *c.minI {
						vdiag(out, line, "V005", fmt.Sprintf("value below min %s at '%s': %s", oneLine(*c.minText), schemaText(c.path), oneLine(els[i].text)))
						break
					}
				}
			}
			if c.maxI != nil && c.maxText != nil {
				for i, v := range vals {
					if v > *c.maxI {
						vdiag(out, line, "V006", fmt.Sprintf("value above max %s at '%s': %s", oneLine(*c.maxText), schemaText(c.path), oneLine(els[i].text)))
						break
					}
				}
			}
		default:
			// string kind or untyped: every element coerces; only the allowed
			// set can fail, in logical-string space.
			if c.allowed != nil && c.allowed.kind == allowStrings {
				for i := range els {
					s := els[i].text
					if !containsString(c.allowed.strs, s) {
						vdiag(out, line, "V004", fmt.Sprintf("value not allowed at '%s': %s", schemaText(c.path), oneLine(s)))
						break
					}
				}
			}
		}
	}
}

func containsInt(xs []int64, v int64) bool {
	for _, x := range xs {
		if x == v {
			return true
		}
	}
	return false
}

func containsFloat(xs []float64, v float64) bool {
	for _, x := range xs {
		if x == v {
			return true
		}
	}
	return false
}

func containsBool(xs []bool, v bool) bool {
	for _, x := range xs {
		if x == v {
			return true
		}
	}
	return false
}

func containsDate(xs []DateTime, v DateTime) bool {
	for _, x := range xs {
		if sameMoment(x, v) {
			return true
		}
	}
	return false
}

// The four range scans return the offending index, or -1, so the diagnostic can
// name the value the reference's position() names.

func firstIntBelow(xs []int64, lo int64) int {
	for i, x := range xs {
		if x < lo {
			return i
		}
	}
	return -1
}

func firstIntAbove(xs []int64, hi int64) int {
	for i, x := range xs {
		if x > hi {
			return i
		}
	}
	return -1
}

func firstFloatBelow(xs []float64, lo float64) int {
	for i, x := range xs {
		if x < lo {
			return i
		}
	}
	return -1
}

func firstFloatAbove(xs []float64, hi float64) int {
	for i, x := range xs {
		if x > hi {
			return i
		}
	}
	return -1
}

// diagSeg is one node's shown name in a V001 path and its length in
// characters.
type diagSeg struct {
	text  string
	count int
}

// diagPath is a document path in quotes for a V001 message. Past diagTextMax
// characters the middle is cut and the length goes after the quote, as
// oneLineIn does for a value. Every unknown child of a 1 MB name made its own
// 1 MB message (2026121521425694).
func diagPath(segs []diagSeg) string {
	total := len(segs) - 1
	for _, sg := range segs {
		total += sg.count
	}
	var b strings.Builder
	b.WriteByte('\'')
	if total <= diagTextMax {
		for i, sg := range segs {
			if i > 0 {
				b.WriteByte('.')
			}
			b.WriteString(sg.text)
		}
		b.WriteByte('\'')
		return b.String()
	}
	half := diagTextMax / 2
	need := half
	for i, sg := range segs {
		if i > 0 && need > 0 {
			b.WriteByte('.')
			need--
		}
		if need == 0 {
			break
		}
		if sg.count <= need {
			b.WriteString(sg.text)
			need -= sg.count
		} else {
			cut := len(sg.text)
			n := 0
			for k := range sg.text {
				if n == need {
					cut = k
					break
				}
				n++
			}
			b.WriteString(sg.text[:cut])
			need = 0
		}
	}
	b.WriteString("...")
	var tail []string
	need = half
	for i := len(segs) - 1; i >= 0; i-- {
		sg := segs[i]
		if sg.count <= need {
			tail = append(tail, sg.text)
			need -= sg.count
		} else {
			// From the end, so a long name costs only what is kept.
			at := len(sg.text)
			for n := 0; n < need; n++ {
				_, w := utf8.DecodeLastRuneInString(sg.text[:at])
				at -= w
			}
			tail = append(tail, sg.text[at:])
			need = 0
		}
		if i > 0 && need > 0 {
			tail = append(tail, ".")
			need--
		}
		if need == 0 {
			break
		}
	}
	for i := len(tail) - 1; i >= 0; i-- {
		b.WriteString(tail[i])
	}
	fmt.Fprintf(&b, "' (%d chars)", total)
	return b.String()
}

// vUnknown is the unknown-field sweep: a schema path legalizes its name chain
// and every prefix (selectors ignored). Only the topmost unknown node is
// reported; its subtree is implied unknown and skipped.
func (d *Document) vUnknown(def *schemaDef, out *[]Diagnostic) {
	trie := newPathTrie(def)
	stamp := make([]int, len(trie.nodes))
	pass := 0
	// Trie nodes each pending node's parent reached, as a range of pool. The
	// document's root reaches the top-level root.
	pool := []int{0}
	// The document nodes down to the current one, for the message only, and
	// the shown names of the first few, each made once.
	var path []int
	var segs []diagSeg
	type frame struct {
		node, depth int
		from, to    int // the parent's range in pool
		// The top-level trie node the parent's chain spells by names alone,
		// which holds its siblings, or -1.
		named int
	}
	var stack []frame
	kids := d.arena[root].children
	for i := len(kids) - 1; i >= 0; i-- {
		stack = append(stack, frame{node: kids[i], from: 0, to: 1, named: 0})
	}
	for len(stack) > 0 {
		fr := stack[len(stack)-1]
		stack = stack[:len(stack)-1]
		node := &d.arena[fr.node]
		path = append(path[:fr.depth], fr.node)
		if len(segs) > fr.depth {
			segs = segs[:fr.depth]
		}
		pass++
		at := len(pool)
		pool = trie.step(pool, fr.from, fr.to, node.name, stamp, pass)
		if len(pool) == at {
			var sibs *suggestNames
			if fr.named >= 0 {
				sibs = trie.nodes[fr.named].sibs
			}
			hint := vSuggest(sibs, node.name)
			for _, p := range path[len(segs):] {
				seg := diagName(d.arena[p].name)
				segs = append(segs, diagSeg{seg, utf8.RuneCountInString(seg)})
			}
			vdiag(out, node.line, "V001", fmt.Sprintf("unknown field %s%s", diagPath(segs), hint))
			continue
		}
		if len(node.children) == 0 {
			pool = pool[:at]
			continue
		}
		named := -1
		if fr.named >= 0 {
			if k, ok := trie.nodes[fr.named].names[node.name]; ok {
				named = k
			}
		}
		end := len(pool)
		for i := len(node.children) - 1; i >= 0; i-- {
			stack = append(stack, frame{node: node.children[i], depth: fr.depth + 1, from: at, to: end, named: named})
		}
	}
}

// pathTrie is the schema's paths as one trie per constraint list - the
// top-level list and each fragment's - in one node list, with node 0 the
// top-level root. A document node is known when its chain reaches any trie
// node: stars match any one name, every prefix of a path is legal, and a chain
// that goes on past a path that inherits a fragment goes on in that fragment's
// trie. Each document node's set comes from its parent's set and its own name,
// so a node costs its name and not its depth. Building every node's chain from
// the root and matching it from the top made the check the square of the depth
// (2026110711492228).
type pathTrie struct {
	nodes []pathNode
}

type pathNode struct {
	names map[string]int
	star  int // -1 for none
	// Roots of the fragments that the paths ending here inherit.
	mounts []int
	// Legal names under this chain, for "did you mean". Only the top-level
	// nodes reached by names alone have any, since a star or a mount has no
	// one parent chain to suggest under.
	sibs *suggestNames
}

func (t *pathTrie) newNode() int {
	t.nodes = append(t.nodes, pathNode{names: map[string]int{}, star: -1})
	return len(t.nodes) - 1
}

func newPathTrie(def *schemaDef) *pathTrie {
	t := &pathTrie{}
	t.newNode()
	// A fragment is only reached through a mount, and only a top-level path
	// can start a chain of them.
	roots := map[string]int{}
	for i := range def.cons {
		if def.cons[i].inherits != "" {
			for name := range def.frags {
				roots[name] = t.newNode()
			}
			break
		}
	}
	t.add(0, def.cons, roots, true)
	for name, fcs := range def.frags {
		if r, ok := roots[name]; ok {
			t.add(r, fcs, roots, false)
		}
	}
	return t
}

func (t *pathTrie) add(root int, cons []constraint, roots map[string]int, top bool) {
	for i := range cons {
		c := &cons[i]
		at := root
		// No sibling entry for '*' or below it; deeper names are reached
		// through the star.
		named := top
		for _, s := range c.segs {
			named = named && !s.star
			if named {
				if t.nodes[at].sibs == nil {
					t.nodes[at].sibs = &suggestNames{seen: map[string]bool{}}
				}
				t.nodes[at].sibs.push(s.name)
			}
			next, ok := t.nodes[at].star, t.nodes[at].star >= 0
			if !s.star {
				next, ok = t.nodes[at].names[s.name]
			}
			if !ok {
				next = t.newNode()
				if s.star {
					t.nodes[at].star = next
				} else {
					t.nodes[at].names[s.name] = next
				}
			}
			at = next
		}
		if c.inherits != "" {
			if r, ok := roots[c.inherits]; ok {
				t.nodes[at].mounts = append(t.nodes[at].mounts, r)
			}
		}
	}
}

// step appends to pool the trie nodes a chain reaches when name follows a
// chain that reached pool[from:to]. stamp keeps a node to one entry per pass,
// as two mounts of one fragment reach the same nodes.
func (t *pathTrie) step(pool []int, from, to int, name string, stamp []int, pass int) []int {
	add := func(k int) {
		if k >= 0 && stamp[k] != pass {
			stamp[k] = pass
			pool = append(pool, k)
		}
	}
	look := func(n *pathNode) {
		if k, ok := n.names[name]; ok {
			add(k)
		}
		add(n.star)
	}
	for i := from; i < to; i++ {
		n := &t.nodes[pool[i]]
		look(n)
		for _, r := range n.mounts {
			look(&t.nodes[r])
		}
	}
	return pool
}

// vSuggest finds the closest legal sibling name (same parent chain, schema
// order, edit distance <= 2) as "; did you mean 'x'?" - or nothing. Prose
// only, never contract.
func vSuggest(names *suggestNames, name string) string {
	if names == nil {
		return ""
	}
	best, ok := names.closest(name)
	if !ok {
		return ""
	}
	return fmt.Sprintf("; did you mean '%s'?", diagName(best))
}

// suggestNames is the legal names under one parent chain, each once, in
// schema order. Every unknown field used to be compared with every sibling,
// and the list held one copy per schema field, so a document whose names all
// miss cost the schema times the document (20260918b item 10). Past the first
// few queries on a chain, each name of up to suggestIndexed characters is
// filed under every spelling it has with up to two characters deleted. Two
// names within edit distance 2 share such a spelling, so a query checks only
// the names its own spellings find. A longer name keeps the scan, filtered by
// length.
type suggestNames struct {
	names   []string
	seen    map[string]bool
	queries int
	index   map[uint64][]int
	long    []int
	// The query that last looked at each name, so a name found under several
	// spellings is measured once.
	stamp []int
}

const suggestIndexed = 16

// suggestScans is how many queries the scan answers before a chain gets its
// index. A few typos in a large section should not pay for indexing it.
const suggestScans = 16

func (sn *suggestNames) push(name string) {
	if !sn.seen[name] {
		sn.seen[name] = true
		sn.names = append(sn.names, name)
	}
}

func (sn *suggestNames) closest(name string) (string, bool) {
	sn.queries++
	bestDist, bestIdx := -1, -1
	consider := func(i int) {
		dist := editDistance(name, sn.names[i], 2)
		if dist <= 2 && (bestDist < 0 || dist < bestDist || (dist == bestDist && i < bestIdx)) {
			bestDist, bestIdx = dist, i
		}
	}
	if sn.queries <= suggestScans {
		for i := range sn.names {
			consider(i)
		}
	} else {
		if sn.index == nil {
			sn.index = map[uint64][]int{}
			for i, n := range sn.names {
				cs := []rune(n)
				if len(cs) > suggestIndexed {
					sn.long = append(sn.long, i)
					continue
				}
				deletionSpellings(cs, func(h uint64) {
					list := sn.index[h]
					if len(list) == 0 || list[len(list)-1] != i {
						sn.index[h] = append(list, i)
					}
				})
			}
			sn.stamp = make([]int, len(sn.names))
		}
		q := []rune(name)
		if len(q) <= suggestIndexed+2 {
			deletionSpellings(q, func(h uint64) {
				for _, i := range sn.index[h] {
					if sn.stamp[i] != sn.queries {
						sn.stamp[i] = sn.queries
						consider(i)
					}
				}
			})
		}
		for _, i := range sn.long {
			if absDiff(utf8.RuneCountInString(sn.names[i]), len(q)) <= 2 {
				consider(i)
			}
		}
	}
	if bestIdx < 0 {
		return "", false
	}
	return sn.names[bestIdx], true
}

// deletionSpellings calls f with the hash of each spelling of cs with none,
// one or two of its characters deleted. The same spelling can come up more
// than once.
func deletionSpellings(cs []rune, f func(uint64)) {
	hash := func(skipA, skipB int) uint64 {
		h := newFnv()
		var buf [utf8.UTFMax]byte
		for k, c := range cs {
			if k != skipA && k != skipB {
				n := utf8.EncodeRune(buf[:], c)
				for _, b := range buf[:n] {
					h.byte(b)
				}
			}
		}
		return h.h
	}
	f(hash(-1, -1))
	for a := range cs {
		f(hash(a, -1))
		for b := a + 1; b < len(cs); b++ {
			f(hash(a, b))
		}
	}
}
