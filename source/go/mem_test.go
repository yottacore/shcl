// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

package shcl

// Allocation bounds the corpus cannot see: a capped parse must not hold what
// it is about to refuse.

import (
	"runtime"
	"strconv"
	"strings"
	"testing"
)

// heldBy returns the heap bytes still live after f ran, with what f returned
// kept alive across the measurement: what the document holds, not what the
// parse allocated on the way (a per-line message the cap drops is garbage
// the collector takes back, not growth).
func heldBy(f func() any) uint64 {
	var before, after runtime.MemStats
	runtime.GC()
	runtime.ReadMemStats(&before)
	keep := f()
	runtime.GC()
	runtime.ReadMemStats(&after)
	runtime.KeepAlive(keep)
	if after.HeapAlloc < before.HeapAlloc {
		return 0 // the second collection also took back something older
	}
	return after.HeapAlloc - before.HeapAlloc
}

// allocatedBy returns the heap bytes f allocated in total, freed or not - what
// the parse built on the way rather than what it kept. A line built in full and
// then refused is garbage by the time heldBy reads the heap, which is exactly
// the defect the element cap exists for. Rust measures the peak, C the total
// allocated, Python the tracemalloc peak; this is Go's spelling of the same.
func allocatedBy(f func() any) uint64 {
	var before, after runtime.MemStats
	runtime.GC()
	runtime.ReadMemStats(&before)
	keep := f()
	runtime.ReadMemStats(&after)
	runtime.KeepAlive(keep)
	return after.TotalAlloc - before.TotalAlloc
}

// A file of comment lines and kept lines builds no node, so the node cap never
// fired and each line was held: 100 times the file at 4 MB. Set against the
// same number of field lines, which stop at the cap and cost only the
// per-line split.
func TestNodeCapBoundsCommentAndKeptLines(t *testing.T) {
	defer testID(t, "df008")
	const lines, capAt = 200000, 1000
	var held, fields strings.Builder
	for i := 0; i < lines; i++ {
		if i%2 == 0 {
			held.WriteString("# a comment line\n")
		} else {
			held.WriteString("kept line\n")
		}
		fields.WriteString("k" + strconv.Itoa(i) + ": 1\n")
	}
	ht, ft := held.String(), fields.String()
	base := allocatedBy(func() any {
		doc, _ := ParseLimited(ft, Standard, capAt, 0, 0)
		return doc
	})
	var at []int
	lost := 0
	capped := allocatedBy(func() any {
		doc, _ := ParseLimited(ht, Standard, capAt, 0, 0)
		for _, g := range doc.Diagnostics() {
			if g.Code == "E020" {
				at = append(at, g.Line)
			}
		}
		lost = doc.LostCount()
		return doc
	})
	if capped >= base*2 {
		t.Fatalf("a capped parse held its comment and kept lines: %d bytes against %d for as many field lines", capped, base)
	}
	if len(at) != 1 || at[0] != capAt+2 || lost != lines-capAt-1 {
		t.Fatalf("E020 at %v, lost %d", at, lost)
	}
}

// No cap counts a blank line, so the parse walks them all. What it holds for
// each is its place in the list of lines, 16 bytes, which a 1-byte line makes
// 16 times the file (2026110707441368). Under a stamp, as a saved file has one,
// since the stamp's reading walks the lines too.
func TestBlankLinesCostOneListOfLines(t *testing.T) {
	defer testID(t, "dfrg7")
	text := "## SHCL format 3.0\n" + strings.Repeat("\n", 200000)
	capped := allocatedBy(func() any {
		doc, _ := ParseLimited(text, Standard, 1000, 1000, 100)
		return doc
	})
	if capped >= uint64(len(text))*20 {
		t.Fatalf("a capped parse of blank lines took %d bytes for %d of text", capped, len(text))
	}
}

func TestElementCapBoundsTheParse(t *testing.T) {
	defer testID(t, "dc25f")
	text := "arr: " + strings.Repeat("1, ", 200000) + "\nok: 5\n"
	capped := allocatedBy(func() any {
		doc, _ := ParseLimited(text, Standard, 0, 8, 0) // only Strict returns an error
		if doc.LostCount() != 1 {
			t.Fatalf("lost %d", doc.LostCount())
		}
		return doc
	})
	// The refused line used to be built in full first (78x the text), so the
	// cap saved nothing. What a capped parse holds is the text and its lines.
	if capped > uint64(len(text))*8 {
		t.Fatalf("a capped parse held the array it refused: %d bytes for %d of text", capped, len(text))
	}
}

func TestDiagnosticCapBoundsTheParse(t *testing.T) {
	defer testID(t, "dc26w")
	// The stacked spelling refuses each element line past the cap on its own,
	// and every refusal is a diagnostic: with the element cap alone, 200k
	// refused lines cost more than the elements they refused. The diagnostic
	// cap is what bounds that.
	text := "arr:\n" + strings.Repeat("\t- 1\n", 200000)
	capped := heldBy(func() any {
		doc, _ := ParseLimited(text, Standard, 0, 8, 100) // only Strict returns an error
		if len(doc.Diagnostics()) != 101 || doc.LostCount() != 200000-8 {
			t.Fatalf("diags %d lost %d", len(doc.Diagnostics()), doc.LostCount())
		}
		return doc
	})
	if capped > uint64(len(text))*8 {
		t.Fatalf("a diagnostic-capped parse held its unlisted diagnostics: %d bytes for %d of text", capped, len(text))
	}
}

func TestRangeFaultsCostTheirMessage(t *testing.T) {
	defer testID(t, "dcygq")
	// Each V004 to V006 message escapes its value, and the escape built a 6 KB
	// replacer table per message until the replacer was shared. The same
	// document with every value in range is the baseline, so what is left is
	// the cost of the faults alone.
	var schema, inRange, outOfRange strings.Builder
	const fields = 2000
	for i := 0; i < fields; i++ {
		schema.WriteString("field: k" + strconv.Itoa(i) + "\n\ttype: int\n\tmax: 10\n")
		inRange.WriteString("k" + strconv.Itoa(i) + ": 5\n")
		outOfRange.WriteString("k" + strconv.Itoa(i) + ": 50\n")
	}
	clean := allocatedBy(func() any { return lvStandard(t, inRange.String(), schema.String()) })
	faulty := allocatedBy(func() any {
		doc := lvStandard(t, outOfRange.String(), schema.String())
		n := 0
		for _, dg := range doc.Diagnostics() {
			if dg.Code == "V006" {
				n++
			}
		}
		if n != fields {
			t.Fatalf("want %d V006, got %d", fields, n)
		}
		return doc
	})
	if faulty > clean && (faulty-clean)/fields > 2048 {
		t.Fatalf("a range fault allocated %d bytes", (faulty-clean)/fields)
	}
}

func TestArenaSizedToTheDocument(t *testing.T) {
	defer testID(t, "dczzb")
	// Grown by append, the arena cost about an eighth of fmt and a sixth of
	// peak memory on a large file. Sized from the line count it has no slack,
	// and lines that make no node must not reserve room the document keeps.
	var flat strings.Builder
	for i := 0; i < 50000; i++ {
		flat.WriteString("k" + strconv.Itoa(i) + ": 1\n")
	}
	doc := Parse(flat.String())
	if len(doc.arena) != 50001 || cap(doc.arena) != len(doc.arena) {
		t.Fatalf("flat: %d nodes in an arena of %d", len(doc.arena), cap(doc.arena))
	}
	sparse := "a: 1\n" + strings.Repeat("# note\n\n", 20000) + "arr:\n" + strings.Repeat("\t- 1\n", 20000)
	doc = Parse(sparse)
	if cap(doc.arena) > 2*len(doc.arena) {
		t.Fatalf("sparse: %d nodes in an arena of %d", len(doc.arena), cap(doc.arena))
	}
	// The sparse case never reaches the trim, since the count already skips
	// its lines. Refused lines are counted and make no node, so these do.
	doc = Parse("a: 1\n" + strings.Repeat(": x\n", 20000))
	if cap(doc.arena) > 2*len(doc.arena) {
		t.Fatalf("refused: %d nodes in an arena of %d", len(doc.arena), cap(doc.arena))
	}
	// A raw body makes no node either, and the trim would hide one counted,
	// since what it costs is the peak before the trim. Exact counts, with a
	// field after each close, so a count that never finds the close fails.
	for _, c := range []struct {
		raw  string
		want int
	}{
		{"a: 1\nb: ```\n" + strings.Repeat("\tbody: x\n", 20000) + "```\nc: 2\n", 3},
		{"a: 1\nb:\n\t~~~~ sql\n" + strings.Repeat("\t~~~\n", 20000) + "\t~~~~\nc: 2\n", 4},
	} {
		if n := trimCountingNodeLines(strings.Split(c.raw, "\n")); n != c.want {
			t.Fatalf("a raw body document counted %d node lines, want %d", n, c.want)
		}
	}
}

// A field list read built every node's path to pick the few it names, and a
// path is its parent's plus one segment, so a long name with many children
// cost the children times the name: 2 GB for one value of a 1 MB file
// (2026121521013629). Here 100 MB against a bound of 8 times the text.
// Beside it, the property the paths keep: each instance path reads back one
// field with that path, and the child lists cover every field once. Same
// fixture in every runner.
func TestFieldReadsBuildOnlyTheirPaths(t *testing.T) {
	defer testID(t, "dgp80")
	const nameLen, kids = 100000, 1000
	long := strings.Repeat("p", nameLen)
	var b strings.Builder
	b.WriteString("top: 1\n" + long + ":\n")
	for i := 0; i < kids; i++ {
		b.WriteString("\tv" + strconv.Itoa(i) + ": 1\n")
	}
	text := b.String()
	doc, err := ParseLimited(text, Standard, kids+10, 16, 100)
	if err != nil {
		t.Fatal(err)
	}
	for _, c := range []struct {
		what string
		read func() Read[[]Field]
		want string
	}{
		{"one top-level value", func() Read[[]Field] { return doc.ReadFields("top") }, "top"},
		{"one value under the long name", func() Read[[]Field] { return doc.ReadFields(long + ".v999") }, long + ".v999"},
		{"the top level's children", func() Read[[]Field] { return doc.ReadChildFields("") }, "top"},
	} {
		var r Read[[]Field]
		cost := allocatedBy(func() any {
			r = c.read()
			return r
		})
		if r.Status != Good || len(r.Value) == 0 || r.Value[0].Path != c.want {
			t.Fatalf("%s: %v %d field(s)", c.what, r.Status, len(r.Value))
		}
		if cost > uint64(len(text))*8 {
			t.Fatalf("%s allocated %d bytes on %d of text", c.what, cost, len(text))
		}
	}
	prop := Parse("a: 1\na: 2\n\"x y\":\n\tb: 1\n\tb:\n\t\tc: 3\n\t\tc: 4\n\td: 4\nblk:\n\tk: 1\nblk:\n\tk: 2\n\tk: 3\nq.r: 5\n")
	all := prop.Fields()
	paths := prop.InstancePaths()
	if len(all) < 10 || len(paths) != len(all) {
		t.Fatalf("%d fields, %d paths", len(all), len(paths))
	}
	known := map[string]bool{}
	for i, p := range paths {
		known[p] = true
		r := prop.ReadFields(p)
		if r.Status != Good || len(r.Value) != 1 || r.Value[0] != all[i] {
			t.Fatalf("%q reads back as %v %+v, want %+v", p, r.Status, r.Value, all[i])
		}
	}
	listed := len(prop.ReadChildFields("").Value)
	for _, f := range all {
		for _, c := range prop.ReadChildFields(f.Path).Value {
			if !known[c.Path] {
				t.Fatalf("child %q of %q is not an instance path", c.Path, f.Path)
			}
			listed++
		}
	}
	if listed != len(all) {
		t.Fatalf("the child lists name %d fields of %d", listed, len(all))
	}
}

// Each V001 message held the field's whole path, so every unknown child of a
// long name copied the name: 100 MB of messages here, and 50 GB for a 1.3 MB
// file (2026121521425694). A path past 200 characters is cut in the middle,
// with its length after it, as a long value is. Same fixture in every runner.
func TestUnknownFieldMessagesCutALongPath(t *testing.T) {
	defer testID(t, "dgp91")
	const nameLen, kids = 100000, 1000
	var b strings.Builder
	b.WriteString("top: 1\n" + strings.Repeat("p", nameLen) + ":\n")
	for i := 0; i < kids; i++ {
		b.WriteString("\tv" + strconv.Itoa(i) + ": 1\n")
	}
	q198, q199 := strings.Repeat("q", 198), strings.Repeat("q", 199)
	b.WriteString(q198 + ":\n\tr: 1\n" + q199 + ":\n\tr: 1\n")
	text := b.String()
	doc := Parse(text)
	schema := Parse("field: \"*\"\n")
	var got []Diagnostic
	cost := allocatedBy(func() any {
		got = doc.Validate(schema)
		return got
	})
	var msgs []string
	for _, d := range got {
		if d.Code == "V001" {
			msgs = append(msgs, d.Message)
		}
	}
	if len(msgs) != kids+2 {
		t.Fatalf("%d V001 of %d", len(msgs), len(got))
	}
	for i, want := range map[int]string{
		0:        "unknown field '" + strings.Repeat("p", 100) + "..." + strings.Repeat("p", 97) + ".v0' (100003 chars)",
		kids:     "unknown field '" + q198 + ".r'",
		kids + 1: "unknown field '" + strings.Repeat("q", 100) + "..." + strings.Repeat("q", 98) + ".r' (201 chars)",
	} {
		if msgs[i] != want {
			t.Fatalf("V001 %d is %.300q, want %.300q", i, msgs[i], want)
		}
	}
	total := 0
	for _, m := range msgs {
		total += len(m)
	}
	if total > len(text)*4 {
		t.Fatalf("%d bytes of V001 messages on %d of text", total, len(text))
	}
	if cost > uint64(len(text))*16 {
		t.Fatalf("validation allocated %d bytes on %d of text", cost, len(text))
	}
}
