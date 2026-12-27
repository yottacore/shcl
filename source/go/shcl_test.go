// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

// Conformance-corpus runner. Every shipped binding must pass this corpus; the
// Go binding runs it natively here. Case layout and reads.tsv column meanings
// are documented in project/conformance/README.md.

package shcl

import (
	"errors"
	"fmt"
	"io/fs"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"regexp"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"
)

// withStamp is what a save writes for s, which names no format.
func withStamp(s string) string {
	return s + StampLine + "\n"
}

// tidyStamp: a blank line a save that keeps lines kept above an added stamp
// is one the canonical form drops.
func tidyStamp(t string) string {
	return strings.ReplaceAll(t, "\n\n"+StampLine+"\n", "\n"+StampLine+"\n")
}

// keepText is ToTextKeepLines() on a current document, failing the test on
// a refusal.
func keepText(t *testing.T, d *Document) (string, bool) {
	t.Helper()
	s, kept, err := d.ToTextKeepLines()
	if err != nil {
		t.Fatalf("a current document's text call refused: %v", err)
	}
	return s, kept
}

// refusesText says whether the text call refuses as a newer format's should:
// a *SaveTooNew with no path, and no text.
func refusesText(d *Document) bool {
	s, kept, err := d.ToTextKeepLines()
	var tn *SaveTooNew
	return errors.As(err, &tn) && tn.Path == "" && s == "" && !kept
}

// onlyTheStampDiffers says saved is text with the stamp a save writes: the
// same text, when it names this format, a newer one, or ends in a raw block
// left open, or one stamp line rewritten in place, or StampLine added as the
// last line.
func onlyTheStampDiffers(text, saved string) bool {
	if saved == text {
		return true
	}
	eol := "\n"
	if strings.Contains(text, "\r\n") {
		eol = "\r\n"
	}
	if tail, ok := strings.CutPrefix(saved, text); ok {
		if text != "" && !strings.HasSuffix(text, "\n") {
			if tail, ok = strings.CutPrefix(tail, eol); !ok {
				return false
			}
		}
		return tail == StampLine+eol
	}
	a, b := strings.Split(text, "\n"), strings.Split(saved, "\n")
	if len(a) != len(b) {
		return false
	}
	at := -1
	for i := range a {
		if a[i] != b[i] {
			if at >= 0 {
				return false
			}
			at = i
		}
	}
	was, now := strings.TrimLeft(a[at], " \t"), strings.TrimLeft(b[at], " \t")
	return (strings.HasPrefix(was, FormatLineHead) || strings.HasPrefix(was, StampHead)) &&
		(strings.HasPrefix(now, FormatLine) || strings.HasPrefix(now, StampLine))
}

func corpusDir() string {
	return filepath.Join("..", "..", "project", "conformance")
}

// tsvEscape gives the TSV-safe form: real newlines/tabs in a value are
// written \n / \t.
func tsvEscape(s string) string {
	return strings.ReplaceAll(strings.ReplaceAll(s, "\n", "\\n"), "\t", "\\t")
}

func parseLevel(t *testing.T, s string) Strictness {
	switch s {
	case "", "standard":
		return Standard
	case "loose":
		return Loose
	case "strict":
		return Strict
	}
	t.Fatalf("unknown level '%s' in reads.tsv", s)
	return Standard
}

type corpusCase struct {
	name        string
	id          string // the case's test ID, from its test-id file
	input       string
	expectedFmt string
	reads       string
	// Golden `check` stdout at Standard: diag lines (line/severity/code) + summary.
	expectedDiags string
	// Write dimension (optional): an ops script and its golden canonical output.
	writeOps      string
	expectedWrite string
	hasWrite      bool
	// The same ops through the save that keeps lines.
	expectedKeep string
	// Bad-op dimension (optional): ops that must each be rejected, applied alone.
	writeBadOps string
	hasWriteBad bool
	// Schema dimension (optional): a schema and the golden `check --schema` stdout.
	schema           string
	expectedValidate string
	hasSchema        bool
	// Layered-load dimension (optional): lower-priority layer files (in filename
	// order), optional `path=value` overrides, and the golden merged canonical.
	layers         []string
	mergeSets      string
	expectedMerged string
	hasMerge       bool
	// Generation dimension (optional): a schema and the golden `init` output.
	initSchema   string
	expectedInit string
	hasInit      bool
	// Migration dimension (optional): the golden `migrate` output of the input
	// and the load diagnostics of that output.
	expectedMigrate      string
	expectedMigrateDiags string
	hasMigrate           bool
}

func loadCases(t *testing.T) []corpusCase {
	dir := corpusDir()
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatalf("corpus dir %s: %v", dir, err)
	}
	var cases []corpusCase
	for _, entry := range entries {
		if !entry.IsDir() {
			continue
		}
		caseDir := filepath.Join(dir, entry.Name())
		// A case directory with no input.shcl is a mistake, not a non-case: it
		// used to be skipped without a word while check-docs still wanted its
		// README note, so the case read as present and asserted nothing.
		input, err := os.ReadFile(filepath.Join(caseDir, "input.shcl"))
		if err != nil {
			t.Fatalf("%s: %v", entry.Name(), err)
		}
		expected, err := os.ReadFile(filepath.Join(caseDir, "expected.shcl"))
		if err != nil {
			t.Fatalf("%s: %v", entry.Name(), err)
		}
		reads, err := os.ReadFile(filepath.Join(caseDir, "reads.tsv"))
		if err != nil {
			t.Fatalf("%s: %v", entry.Name(), err)
		}
		diags, err := os.ReadFile(filepath.Join(caseDir, "expected-diags.txt"))
		if err != nil {
			t.Fatalf("%s: %v", entry.Name(), err)
		}
		id := "-----"
		if b, err := os.ReadFile(filepath.Join(caseDir, "test-id")); err == nil {
			id = strings.TrimSpace(string(b))
		}
		cc := corpusCase{
			name:          entry.Name(),
			id:            id,
			input:         string(input),
			expectedFmt:   string(expected),
			reads:         string(reads),
			expectedDiags: string(diags),
		}
		ops, errOps := os.ReadFile(filepath.Join(caseDir, "write.ops"))
		ew, errWrite := os.ReadFile(filepath.Join(caseDir, "expected-write.shcl"))
		ek, errKeep := os.ReadFile(filepath.Join(caseDir, "expected-keep.shcl"))
		if (errOps == nil) != (errWrite == nil) || (errOps == nil) != (errKeep == nil) {
			t.Fatalf("%s: write.ops, expected-write.shcl and expected-keep.shcl come together", entry.Name())
		}
		if errOps == nil {
			cc.writeOps, cc.expectedWrite, cc.expectedKeep, cc.hasWrite = string(ops), string(ew), string(ek), true
		}
		if bad, err := os.ReadFile(filepath.Join(caseDir, "write-bad.ops")); err == nil {
			cc.writeBadOps, cc.hasWriteBad = string(bad), true
		}
		if sch, err := os.ReadFile(filepath.Join(caseDir, "schema.shcl")); err == nil {
			ev, err2 := os.ReadFile(filepath.Join(caseDir, "expected-validate.txt"))
			if err2 != nil {
				t.Fatalf("%s: schema.shcl without expected-validate.txt", entry.Name())
			}
			cc.schema, cc.expectedValidate, cc.hasSchema = string(sch), string(ev), true
		}
		if em, err := os.ReadFile(filepath.Join(caseDir, "expected-merged.shcl")); err == nil {
			// Layer files: every layer*.shcl, in filename (= priority) order.
			// The directory was just read for the case files, so a failure here
			// would mean it vanished mid-run; the case then has no layers and
			// the merge assertion below reports it.
			dirEntries, _ := os.ReadDir(caseDir)
			var layerNames []string
			for _, de := range dirEntries {
				n := de.Name()
				if strings.HasPrefix(n, "layer") && strings.HasSuffix(n, ".shcl") {
					layerNames = append(layerNames, n)
				}
			}
			sort.Strings(layerNames)
			for _, n := range layerNames {
				lb, lerr := os.ReadFile(filepath.Join(caseDir, n))
				if lerr != nil {
					t.Fatalf("%s: %v", entry.Name(), lerr)
				}
				cc.layers = append(cc.layers, string(lb))
			}
			if ms, err2 := os.ReadFile(filepath.Join(caseDir, "merge.sets")); err2 == nil {
				cc.mergeSets = string(ms)
			}
			cc.expectedMerged, cc.hasMerge = string(em), true
		}
		if is, err := os.ReadFile(filepath.Join(caseDir, "init-schema.shcl")); err == nil {
			ei, err2 := os.ReadFile(filepath.Join(caseDir, "expected-init.shcl"))
			if err2 != nil {
				t.Fatalf("%s: init-schema.shcl without expected-init.shcl", entry.Name())
			}
			cc.initSchema, cc.expectedInit, cc.hasInit = string(is), string(ei), true
		}
		em, emErr := os.ReadFile(filepath.Join(caseDir, "expected-migrate.shcl"))
		emd, emdErr := os.ReadFile(filepath.Join(caseDir, "expected-migrate-diags.txt"))
		if (emErr == nil) != (emdErr == nil) {
			t.Fatalf("%s: expected-migrate.shcl and expected-migrate-diags.txt must come as a pair", entry.Name())
		}
		if emErr == nil {
			cc.expectedMigrate, cc.expectedMigrateDiags, cc.hasMigrate = string(em), string(emd), true
		}
		cases = append(cases, cc)
	}
	sort.Slice(cases, func(i, j int) bool { return cases[i].name < cases[j].name })
	if len(cases) == 0 {
		t.Fatalf("no corpus cases found under %s", dir)
	}
	return cases
}

// A fixture compared two notes made on the real clock, and failed when the
// second came a second later (2026101912125490). Same check in every runner.
func TestTheClockIsPinnedForEveryTest(t *testing.T) {
	defer testID(t, "de5g5")
	doc := Parse("a: x\n")
	took := doc.SetIntDefault("a", 1)
	if got := os.Getenv("SHCL_TEST_CLOCK"); got != pinnedClock || took != SetOk || !strings.Contains(doc.ToCanonical(), ", 2026-10-04 00:15:00 PDT: not an int\n") {
		t.Fatalf("SHCL_TEST_CLOCK is %q and a note reads %q", got, doc.ToCanonical())
	}
}

// testID prints the test's status line with its test ID. Every test defers it
// first thing, so it runs last and sees a failure, a skip or a panic.
func testID(t *testing.T, id string) {
	r := recover()
	status := "PASS"
	if r != nil || t.Failed() {
		status = "FAIL"
	} else if t.Skipped() {
		status = "SKIP"
	}
	statusLine(status, id, t.Name())
	if r != nil {
		panic(r)
	}
}

func statusLine(status, id, name string) {
	fmt.Printf("%-4s %s go %s\n", status, id, name)
}

// Every corpus case some test ran, in order, and the ones any test failed.
// TestMain prints a line for each after the run.
var (
	corpusRan    []corpusCase
	corpusFailed = map[string]bool{}
)

// eachCase runs check on every case as its own subtest, so one failing case
// leaves the rest checked.
func eachCase(t *testing.T, check func(t *testing.T, c corpusCase)) {
	cases := loadCases(t)
	if corpusRan == nil {
		corpusRan = cases
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			defer func() {
				if t.Failed() {
					corpusFailed[c.name] = true
				}
			}()
			check(t, c)
		})
	}
}

// pinnedClock is the clock every test runs on, set once before the first. A
// setter's note and a backup's name read it, and two of them made a second
// apart differ. A test that needs the real clock calls localClock.
const pinnedClock = "2026-10-04 00:15:00 -420 PDT"

func TestMain(m *testing.M) {
	if err := os.Setenv("SHCL_TEST_CLOCK", pinnedClock); err != nil {
		panic(err)
	}
	before := runtime.NumGoroutine()
	code := m.Run()
	for _, c := range corpusRan {
		status := "PASS"
		if corpusFailed[c.name] {
			status = "FAIL"
		}
		statusLine(status, c.id, "corpus/"+c.name)
	}
	status := "PASS"
	if !goroutinesSettle(before) {
		status = "FAIL"
		code = 1
	}
	statusLine(status, "de2vz", "goroutines_settle")
	os.Exit(code)
}

// goroutinesSettle gives the goroutines the tests started a second to end.
// The library starts none, so one still running is stuck: blocked on a
// channel or a lock nothing will ever release.
func goroutinesSettle(before int) bool {
	for i := 0; i < 50 && runtime.NumGoroutine() > before; i++ {
		time.Sleep(20 * time.Millisecond)
	}
	after := runtime.NumGoroutine()
	if after <= before {
		return true
	}
	buf := make([]byte, 1<<20)
	buf = buf[:runtime.Stack(buf, true)]
	fmt.Fprintf(os.Stderr, "goroutines: %d before the tests, %d after\n%s\n", before, after, buf)
	return false
}

// unitType splits a `duration[@UNIT]` or `size[@UNIT][+decimal]` row type:
// the read, the unit a bare number takes, and whether KB to TB are powers of
// 1000.
func unitType(kind string) (string, string, bool) {
	rest, decimal := strings.CutSuffix(kind, "+decimal")
	base, unit, _ := strings.Cut(rest, "@")
	return base, unit, decimal
}

func docFor(t *testing.T, c *corpusCase, level Strictness) *Document {
	doc, err := ParseWith(c.input, level)
	if err != nil {
		t.Fatalf("%s: load failed at level %d but reads.tsv has reads there: %v", c.name, level, err)
	}
	return doc
}

func TestCanonicalFormatMatchesExpected(t *testing.T) {
	defer testID(t, "d9tva")
	eachCase(t, func(t *testing.T, c corpusCase) {
		got := Parse(c.input).ToCanonical()
		if got != c.expectedFmt {
			t.Errorf("%s: canonical output differs from expected.shcl\ngot:\n%s\nwant:\n%s", c.name, got, c.expectedFmt)
			return
		}
		// The formatter must be a fixpoint: canonicalizing its own output changes nothing.
		if again := Parse(got).ToCanonical(); again != got {
			t.Errorf("%s: formatter is not idempotent", c.name)
		}
	})
}

// opTextTest resolves an ops value's escapes with the file's reader; a
// backslash is text (mirrors the CLI's opText).
func opTextTest(s string) (string, error) {
	if !strings.Contains(s, "◉") {
		return s, nil
	}
	var text string
	if strings.Contains(s, `"`) && !strings.Contains(s, "'") {
		text = "v: '" + s + "'\n"
	} else {
		text = "v: \"" + strings.ReplaceAll(s, `"`, "◉DOUBLE_QUOTE◉") + "\"\n"
	}
	doc := Parse(text)
	for _, d := range doc.Diagnostics() {
		if d.Severity == SeverityError {
			return "", errors.New(d.Message)
		}
	}
	return doc.ReadString("v").Value, nil
}

// Value gates mirror the CLI's exactly: grammar first (reference FromStr
// shape), then range; float overflow yields +/-Inf, not an error.
func intGrammarTest(s string) bool {
	if s != "" && (s[0] == '+' || s[0] == '-') {
		s = s[1:]
	}
	if s == "" {
		return false
	}
	for i := 0; i < len(s); i++ {
		if s[i] < '0' || s[i] > '9' {
			return false
		}
	}
	return true
}

func floatGrammarTest(s string) bool {
	if s != "" && (s[0] == '+' || s[0] == '-') {
		s = s[1:]
	}
	if s == "" {
		return false
	}
	low := strings.ToLower(s)
	if low == "inf" || low == "infinity" || low == "nan" {
		return true
	}
	i := 0
	digits := func() int {
		n := 0
		for i < len(s) && s[i] >= '0' && s[i] <= '9' {
			i++
			n++
		}
		return n
	}
	if digits() > 0 {
		if i < len(s) && s[i] == '.' {
			i++
			digits()
		}
	} else {
		if s[i] != '.' {
			return false
		}
		i++
		if digits() == 0 {
			return false
		}
	}
	if i < len(s) && (s[i] == 'e' || s[i] == 'E') {
		i++
		if i < len(s) && (s[i] == '+' || s[i] == '-') {
			i++
		}
		if digits() == 0 {
			return false
		}
	}
	return i == len(s)
}

// errUnknownOp is what an op name this runner does not have comes back as. A
// write-bad.ops row spelled wrong is a fixture mistake, and without telling it
// apart it counted as exactly the refusal the row exists to assert.
var errUnknownOp = errors.New("unknown op")

// isBlankOpTest says a line holds only blanks, which is skipped like an empty
// one, as the CLI does (2026101407100005).
func isBlankOpTest(line string) bool {
	return strings.Trim(line, " \t\r") == ""
}

// isCommentOpTest says a line is a comment, blanks before its `#` allowed, as
// the CLI reads it (2026101419280004).
func isCommentOpTest(line string) bool {
	return strings.HasPrefix(strings.TrimLeft(line, " \t\r"), "#")
}

// tryApplyOpTest applies one write-ops line via the library Writer, with the
// same value gates the CLI applies. A non-nil error = the op must be rejected
// (bad value or unusable path).
func tryApplyOpTest(doc *Document, line string) error {
	f := strings.Split(line, "\t")
	// The CLI's field count, both ways (2026101407100003).
	want, atLeast := 0, false
	switch f[0] {
	case "empty", "remove", "clear-comments", "banner":
		want = 2
	case "raw", "raw-default":
		want = 4
	case "int", "float", "bool", "string", "datetime", "literal", "comment",
		"int-default", "float-default", "bool-default", "string-default",
		"datetime-default", "literal-default":
		want = 3
	case "int-array", "float-array", "bool-array", "string-array", "datetime-array",
		"int-array-default", "float-array-default", "bool-array-default",
		"string-array-default", "datetime-array-default":
		want, atLeast = 2, true
	}
	if want != 0 && (len(f) < want || (!atLeast && len(f) > want)) {
		least := ""
		if atLeast {
			least = "at least "
		}
		return fmt.Errorf("%s takes %s%d tab-separated field(s), got %d", f[0], least, want, len(f))
	}
	get := func(i int) string {
		if i < len(f) {
			return f[i]
		}
		return ""
	}
	path, v := get(1), get(2)
	arr := []string{}
	if len(f) > 2 {
		arr = f[2:]
	}
	pint := func(s string) (int64, error) {
		if !intGrammarTest(s) {
			return 0, fmt.Errorf("bad int: %s", s)
		}
		n, err := strconv.ParseInt(s, 10, 64)
		if err != nil {
			return 0, fmt.Errorf("bad int: %s", s)
		}
		return n, nil
	}
	pflt := func(s string) (float64, error) {
		if !floatGrammarTest(s) {
			return 0, fmt.Errorf("bad float: %s", s)
		}
		n, err := strconv.ParseFloat(s, 64)
		if err != nil || math.IsInf(n, 0) || math.IsNaN(n) {
			return 0, fmt.Errorf("bad float: %s", s)
		}
		return n, nil
	}
	ints := func(xs []string) ([]int64, error) {
		o := make([]int64, len(xs))
		for i, s := range xs {
			n, err := pint(s)
			if err != nil {
				return nil, err
			}
			o[i] = n
		}
		return o, nil
	}
	flts := func(xs []string) ([]float64, error) {
		o := make([]float64, len(xs))
		for i, s := range xs {
			n, err := pflt(s)
			if err != nil {
				return nil, err
			}
			o[i] = n
		}
		return o, nil
	}
	pbool := func(s string) (bool, error) {
		switch s {
		case "true":
			return true, nil
		case "false":
			return false, nil
		}
		return false, fmt.Errorf("bad bool: %s", s)
	}
	bools := func(xs []string) ([]bool, error) {
		o := make([]bool, len(xs))
		for i, s := range xs {
			b, err := pbool(s)
			if err != nil {
				return nil, err
			}
			o[i] = b
		}
		return o, nil
	}
	strs := func(xs []string) ([]string, error) {
		o := make([]string, len(xs))
		for i, s := range xs {
			t, err := opTextTest(s)
			if err != nil {
				return nil, err
			}
			o[i] = t
		}
		return o, nil
	}
	dt := func(s string) (DateTime, error) {
		x, ok := ParseDateTime(s)
		if !ok {
			return x, fmt.Errorf("bad datetime: %s", s)
		}
		return x, nil
	}
	dts := func(xs []string) ([]DateTime, error) {
		o := make([]DateTime, len(xs))
		for i, s := range xs {
			x, err := dt(s)
			if err != nil {
				return nil, err
			}
			o[i] = x
		}
		return o, nil
	}
	wrote := SetOk
	switch f[0] {
	case "int":
		n, err := pint(v)
		if err != nil {
			return err
		}
		wrote = doc.SetInt(path, n)
	case "float":
		n, err := pflt(v)
		if err != nil {
			return err
		}
		wrote = doc.SetFloat(path, n)
	case "bool":
		b, err := pbool(v)
		if err != nil {
			return err
		}
		wrote = doc.SetBool(path, b)
	case "string":
		t, err := opTextTest(v)
		if err != nil {
			return err
		}
		wrote = doc.SetString(path, t)
	case "datetime":
		x, err := dt(v)
		if err != nil {
			return err
		}
		wrote = doc.SetDateTime(path, x)
	case "literal":
		wrote = doc.SetLiteral(path, v)
	case "literal-default":
		wrote = doc.SetLiteralDefault(path, v)
	case "int-default":
		n, err := pint(v)
		if err != nil {
			return err
		}
		wrote = doc.SetIntDefault(path, n)
	case "float-default":
		n, err := pflt(v)
		if err != nil {
			return err
		}
		wrote = doc.SetFloatDefault(path, n)
	case "bool-default":
		b, err := pbool(v)
		if err != nil {
			return err
		}
		wrote = doc.SetBoolDefault(path, b)
	case "string-default":
		t, err := opTextTest(v)
		if err != nil {
			return err
		}
		wrote = doc.SetStringDefault(path, t)
	case "datetime-default":
		x, err := dt(v)
		if err != nil {
			return err
		}
		wrote = doc.SetDateTimeDefault(path, x)
	case "int-array":
		xs, err := ints(arr)
		if err != nil {
			return err
		}
		wrote = doc.SetIntArray(path, xs)
	case "float-array":
		xs, err := flts(arr)
		if err != nil {
			return err
		}
		wrote = doc.SetFloatArray(path, xs)
	case "bool-array":
		xs, err := bools(arr)
		if err != nil {
			return err
		}
		wrote = doc.SetBoolArray(path, xs)
	case "string-array":
		xs, err := strs(arr)
		if err != nil {
			return err
		}
		wrote = doc.SetStringArray(path, xs)
	case "datetime-array":
		xs, err := dts(arr)
		if err != nil {
			return err
		}
		wrote = doc.SetDateTimeArray(path, xs)
	case "int-array-default":
		xs, err := ints(arr)
		if err != nil {
			return err
		}
		wrote = doc.SetIntArrayDefault(path, xs)
	case "float-array-default":
		xs, err := flts(arr)
		if err != nil {
			return err
		}
		wrote = doc.SetFloatArrayDefault(path, xs)
	case "bool-array-default":
		xs, err := bools(arr)
		if err != nil {
			return err
		}
		wrote = doc.SetBoolArrayDefault(path, xs)
	case "string-array-default":
		xs, err := strs(arr)
		if err != nil {
			return err
		}
		wrote = doc.SetStringArrayDefault(path, xs)
	case "datetime-array-default":
		xs, err := dts(arr)
		if err != nil {
			return err
		}
		wrote = doc.SetDateTimeArrayDefault(path, xs)
	case "raw":
		t, err := opTextTest(get(3))
		if err != nil {
			return err
		}
		wrote = doc.SetRaw(path, t, v)
	case "raw-default":
		t, err := opTextTest(get(3))
		if err != nil {
			return err
		}
		wrote = doc.SetRawDefault(path, t, v)
	case "empty":
		wrote = doc.SetEmpty(path)
	case "comment":
		t, err := opTextTest(v)
		if err != nil {
			return err
		}
		wrote = doc.SetComment(path, t)
	case "remove":
		doc.Remove(path)
		wrote = SetOk
	case "clear-comments":
		doc.ClearComments(path)
		wrote = SetOk
	case "banner":
		if path != "on" && path != "off" {
			return fmt.Errorf("bad banner: %s", path)
		}
		doc.SetBanner(path == "on")
		wrote = SetOk
	default:
		return fmt.Errorf("%w: %s", errUnknownOp, f[0])
	}
	if wrote != SetOk {
		return fmt.Errorf("cannot write %s: %v", path, wrote)
	}
	return nil
}

// applyOpTest is the good-path wrapper: the op must apply.
func applyOpTest(t *testing.T, doc *Document, line, at string) {
	if err := tryApplyOpTest(doc, line); err != nil {
		t.Fatalf("%s: %s", at, err)
	}
}

// diagText is the load diagnostics of text at Standard, written the way
// `check` prints them: one line per diagnostic, then the summary.
func diagText(text string) string {
	diags := Parse(text).Diagnostics()
	var got strings.Builder
	errors := 0
	for _, d := range diags {
		fmt.Fprintf(&got, "line %d: %s: %s\n", d.Line, d.Severity, d.Code)
		if d.Severity == SeverityError {
			errors++
		}
	}
	if errors > 0 {
		fmt.Fprintf(&got, "failed: %d diagnostic(s), %d error(s)\n", len(diags), errors)
	} else {
		fmt.Fprintf(&got, "ok (%d diagnostic(s))\n", len(diags))
	}
	return got.String()
}

func TestDiagnosticsMatchExpected(t *testing.T) {
	defer testID(t, "da8s2")
	// Pins count, line, severity, and stable code per case - the same shape
	// `check` prints to stdout at Standard (its cross-binding contract).
	eachCase(t, func(t *testing.T, c corpusCase) {
		got := diagText(c.input)
		if got != c.expectedDiags {
			t.Errorf("%s: diagnostics differ from expected-diags.txt\ngot:\n%s\nwant:\n%s", c.name, got, c.expectedDiags)
		}
	})
}

func TestMigrateMatchesExpected(t *testing.T) {
	defer testID(t, "dcmf2")
	// Migration dimension: Migrate on the input must reproduce the golden byte
	// for byte, and the golden's load diagnostics are pinned beside it, so a
	// rewrite that no longer loads cannot pass. A fmt fixpoint is not required,
	// since migrate keeps the author's layout; the migrate fixpoint is checked
	// next.
	eachCase(t, func(t *testing.T, c corpusCase) {
		if !c.hasMigrate {
			return
		}
		got := Migrate(c.input, "2.0").Text
		if got != c.expectedMigrate {
			t.Errorf("%s: migrate output differs from expected-migrate.shcl\ngot:\n%s\nwant:\n%s", c.name, got, c.expectedMigrate)
		}
		if d := diagText(got); d != c.expectedMigrateDiags {
			t.Errorf("%s: migrated text's diagnostics differ from expected-migrate-diags.txt\ngot:\n%s\nwant:\n%s", c.name, d, c.expectedMigrateDiags)
		}
	})
}

func TestMigrateIsAFixpoint(t *testing.T) {
	defer testID(t, "dcns6")
	eachCase(t, func(t *testing.T, c corpusCase) {
		once := Migrate(c.input, "2.0").Text
		if again := Migrate(once, "2.0").Text; again != once {
			t.Errorf("%s: migrate changes its own output\ngot:\n%s\nwant:\n%s", c.name, again, once)
		}
	})
}

// stampedInPlace is the text with line naming this format, indent and line
// end kept, when that reads as the file's stamp. Migrate writes its stamp
// there when the input names an older format on that line (2026100916475300).
func stampedInPlace(text string, line int) (string, bool) {
	bom := ""
	if strings.HasPrefix(text, "\ufeff") {
		bom = "\ufeff"
	}
	lines := strings.Split(text[len(bom):], "\n")
	if line < 1 || line > len(lines) {
		return "", false
	}
	was := lines[line-1]
	indent := len(was) - len(strings.TrimLeft(was, " \t"))
	body := strings.TrimRight(was[indent:], " \t\r")
	lines[line-1] = was[:indent] + FormatLine + was[indent+len(body):]
	out := bom + strings.Join(lines, "\n")
	now := ReadFormatVersion(out)
	return out, now.Status == Good && now.Value == FormatMajor && now.Line == line
}

func TestMigrateUnstampedIsMigrateWithoutTheStamp(t *testing.T) {
	defer testID(t, "dd2mg")
	// Over every input, not only the migrate cases: the stamp is the one
	// difference, and a file is current exactly when its Format line says so.
	eachCase(t, func(t *testing.T, c corpusCase) {
		for _, fromV2 := range []bool{true, false} {
			full := Migrate(c.input, v2From(fromV2))
			bare := MigrateUnstamped(c.input, v2From(fromV2))
			if bare.Current != full.Current || bare.Ambiguous != full.Ambiguous || bare.Lost != full.Lost || bare.Unfinished != full.Unfinished {
				t.Errorf("%s: counts differ without the stamp", c.name)
			}
			if strings.Contains(bare.Text, FormatLineHead) && !strings.Contains(c.input, FormatLineHead) {
				t.Errorf("%s: MigrateUnstamped wrote a Format line", c.name)
			}
			// The stamp's lines end the way most of the input's lines do.
			eol := "\n"
			if crlf := strings.Count(c.input, "\r\n"); crlf > strings.Count(c.input, "\n")-crlf {
				eol = "\r\n"
			}
			want := bare.Text
			if !full.Current && full.Text != bare.Text {
				add := true
				if old := ReadFormatVersion(c.input); old.Status == Good {
					if in, ok := stampedInPlace(bare.Text, old.Line); ok {
						want, add = in, false
					}
				}
				changed := bare.Text != c.input
				if (add || changed) && want != "" && !strings.HasSuffix(want, "\n") {
					want += eol
				}
				if add {
					want += FormatLine + eol
				}
				if changed {
					want += MigratedLine + eol
				}
			}
			if full.Text != want {
				t.Errorf("%s: the stamp is not the only difference", c.name)
			}
			v, ok := FormatVersion(c.input)
			if full.Current != (ok && v >= FormatMajor) {
				t.Errorf("%s: current disagrees with FormatVersion", c.name)
			}
		}
	})
}

func TestValidationMatchesExpected(t *testing.T) {
	defer testID(t, "da9w2")
	// Schema dimension: golden = the exact `check --schema` stdout at Standard
	// (doc parse diags, then validation diags, then the summary). A schema that
	// does not load cleanly is a single V099, mirroring the CLI. It comes from
	// Validate itself, and LoadAndValidate has to give the same list, so every
	// entry point is held to the one golden.
	eachCase(t, func(t *testing.T, c corpusCase) {
		if !c.hasSchema {
			return
		}
		doc := Parse(c.input)
		diags := append([]Diagnostic{}, doc.Diagnostics()...)
		sdoc := Parse(c.schema)
		diags = append(diags, doc.Validate(sdoc)...)
		bad := false
		for _, sd := range sdoc.Diagnostics() {
			if sd.Severity == SeverityError {
				bad = true
			}
		}
		if !bad {
			diags = SuppressDeclaredRepeats(sdoc, diags)
			diags = SuppressDeclaredReopens(sdoc, diags)
		}
		var got strings.Builder
		errors := 0
		for _, d := range diags {
			fmt.Fprintf(&got, "line %d: %s: %s\n", d.Line, d.Severity, d.Code)
			if d.Severity == SeverityError {
				errors++
			}
		}
		var lv strings.Builder
		for _, d := range lvStandard(t, c.input, c.schema).Diagnostics() {
			fmt.Fprintf(&lv, "line %d: %s: %s\n", d.Line, d.Severity, d.Code)
		}
		if lv.String() != got.String() {
			t.Errorf("%s: LoadAndValidate disagrees with parse then validate\ngot:\n%s\nwant:\n%s", c.name, lv.String(), got.String())
		}
		if errors > 0 {
			fmt.Fprintf(&got, "failed: %d diagnostic(s), %d error(s)\n", len(diags), errors)
		} else {
			fmt.Fprintf(&got, "ok (%d diagnostic(s))\n", len(diags))
		}
		if got.String() != c.expectedValidate {
			t.Errorf("%s: validation output differs from expected-validate.txt\ngot:\n%s\nwant:\n%s", c.name, got.String(), c.expectedValidate)
		}
	})
}

func TestWriteOpsMatchExpected(t *testing.T) {
	defer testID(t, "da6rm")
	eachCase(t, func(t *testing.T, c corpusCase) {
		if !c.hasWrite {
			return
		}
		// The one that keeps lines is the same document.
		doc := Parse(c.input)
		kept, err := ParseKeepLines(c.input, Standard)
		if err != nil {
			t.Fatalf("%s: %v", c.name, err)
		}
		for n, line := range strings.Split(c.writeOps, "\n") {
			line = strings.TrimSuffix(line, "\r")
			if isBlankOpTest(line) || isCommentOpTest(line) {
				continue
			}
			at := fmt.Sprintf("%s: write.ops line %d", c.name, n+1)
			applyOpTest(t, doc, line, at)
			applyOpTest(t, kept, line, at)
		}
		got := doc.ToCanonical()
		text, lines := keepText(t, kept)
		if text != c.expectedKeep {
			t.Errorf("%s: output differs from expected-keep.shcl\ngot:\n%s\nwant:\n%s", c.name, text, c.expectedKeep)
		}
		if !lines && text != got {
			t.Errorf("%s: a save that kept no lines is not canonical", c.name)
		}
		if Parse(text).ToCanonical() != got {
			t.Errorf("%s: expected-keep.shcl reloads as another document", c.name)
		}
		if got != c.expectedWrite {
			t.Errorf("%s: writer output differs from expected-write.shcl\ngot:\n%s\nwant:\n%s", c.name, got, c.expectedWrite)
			return
		}
		if again := Parse(got).ToCanonical(); again != got {
			t.Errorf("%s: written output is not a fmt fixpoint", c.name)
		}
	})
}

// placementRow is one row of placement.txt: a text, the edits made to it in
// file order, and what the saves must write after them.
type placementRow struct {
	name, before, expected, keep string
	hasKeep                      bool
	edits                        [][2]string
}

// placementText drops a section's trailing blank lines, so rows can be spaced
// apart, and ends each line left with a newline.
func placementText(lines []string) string {
	end := len(lines)
	for end > 0 && lines[end-1] == "" {
		end--
	}
	var b strings.Builder
	for _, l := range lines[:end] {
		b.WriteString(l)
		b.WriteByte('\n')
	}
	return b.String()
}

func placementRows(t *testing.T) []placementRow {
	data, err := os.ReadFile(filepath.Join(corpusDir(), "placement.txt"))
	if err != nil {
		t.Fatal(err)
	}
	var rows []placementRow
	kind := ""
	var lines []string
	flush := func() {
		if kind == "" {
			return
		}
		if len(rows) == 0 {
			t.Fatal("placement.txt: a section before the first row")
		}
		row := &rows[len(rows)-1]
		body := placementText(lines)
		switch kind {
		case "before":
			row.before = body
		case "ops", "merge":
			row.edits = append(row.edits, [2]string{kind, body})
		case "expected":
			row.expected = body
		case "keep":
			row.keep, row.hasKeep = body, true
		default:
			t.Fatalf("placement.txt: %s: unknown section '%s'", row.name, kind)
		}
	}
	text := strings.TrimSuffix(string(data), "\n")
	for _, line := range strings.Split(text, "\n") {
		marker, ok := strings.CutPrefix(line, ":: ")
		if !ok {
			if kind != "" {
				lines = append(lines, line)
			}
			continue
		}
		flush()
		kind, lines = "", nil
		if name, isRow := strings.CutPrefix(marker, "row "); isRow {
			rows = append(rows, placementRow{name: name})
		} else {
			kind = marker
		}
	}
	flush()
	if len(rows) == 0 {
		t.Fatal("placement.txt: no rows")
	}
	return rows
}

// TestPlacementTableRowsMatch: every past case of a comment an edit put in
// the wrong place, as a fixed text (2026110616475903).
func TestPlacementTableRowsMatch(t *testing.T) {
	defer testID(t, "df4g2")
	for _, row := range placementRows(t) {
		merges := false
		for _, e := range row.edits {
			merges = merges || e[0] == "merge"
		}
		if merges && row.hasKeep {
			t.Errorf("%s: a merge row has no keep text", row.name)
			continue
		}
		doc := Parse(row.before)
		kept, _ := ParseKeepLines(row.before, Standard)
		for _, e := range row.edits {
			if e[0] == "merge" {
				doc.Merge(Parse(e[1]))
				continue
			}
			for n, line := range strings.Split(e[1], "\n") {
				if isBlankOpTest(line) || isCommentOpTest(line) {
					continue
				}
				at := fmt.Sprintf("%s: op %d", row.name, n+1)
				applyOpTest(t, doc, line, at)
				applyOpTest(t, kept, line, at)
			}
		}
		got := doc.ToCanonical()
		if got != row.expected {
			t.Errorf("%s: canonical text\ngot:\n%s\nwant:\n%s", row.name, got, row.expected)
			continue
		}
		if Parse(got).ToCanonical() != got {
			t.Errorf("%s: expected text is not a fmt fixpoint", row.name)
		}
		if text, _ := keepText(t, kept); row.hasKeep && text != row.keep {
			t.Errorf("%s: kept text\ngot:\n%s\nwant:\n%s", row.name, text, row.keep)
		}
	}
}

// TestAFoldedLineKeepsItsComment: a comment on a line that folds into an earlier field is that field's, from a load, a merge and an upgrade, though a blank sits above the field (2026122412513590). Same fixture in every runner.
func TestAFoldedLineKeepsItsComment(t *testing.T) {
	defer testID(t, "dh2mt")
	text := "a: 1\n\nsrv:\n\tport: 80\n# extra\nsrv:\n\ttls: true\n"
	want := []string{"# extra"}
	doc := Parse(text)
	if c := doc.Comments("srv"); !reflect.DeepEqual(c, want) {
		t.Errorf("load: %q", c)
	}
	if c := doc.ToCanonical(); !strings.Contains(c, "a: 1\n\n# extra\nsrv:\n") {
		t.Errorf("load wrote %q", c)
	}
	base := Parse("a: 1\n\nsrv:\n\tport: 80\n")
	base.Merge(Parse("# extra\nsrv:\n\ttls: true\n"))
	if c := base.Comments("srv"); !reflect.DeepEqual(c, want) {
		t.Errorf("merge: %q", c)
	}
	up := Upgrade(strings.Replace(text, "a: 1", "a: 1, 2", 1), "2.0", false)
	if c := Parse(up.Text).Comments("srv"); !reflect.DeepEqual(c, want) {
		t.Errorf("upgrade: %q in %q", c, up.Text)
	}
	// 2 of them in turns, each with a comment (2026122419225984).
	up = Upgrade("z: 1, 2\na: 1\nb: 2\na: 1\n# c1\n\n# c2\nb: 2\n", "2.0", false)
	if c := Parse(up.Text).Comments("b"); !reflect.DeepEqual(c, []string{"# c2"}) {
		t.Errorf("upgrade in turns: %q in %q", c, up.Text)
	}
}

// TestACommentAboveARawBlockIsItsFields: a comment between a header and its raw block is the field's right after the load, and is written right above the header (2026122420095423). Same fixture in every runner.
func TestACommentAboveARawBlockIsItsFields(t *testing.T) {
	defer testID(t, "dh2vc")
	doc := Parse("port: 80\n\nmotd:\n\t# shown\n\t~~~\n\thi\n\t~~~\n")
	if c := doc.Comments("motd"); !reflect.DeepEqual(c, []string{"# shown"}) {
		t.Errorf("motd: %q", c)
	}
	if c := doc.Comments("port"); len(c) != 0 {
		t.Errorf("port: %q", c)
	}
	if got := doc.ToCanonical(); !strings.Contains(got, "port: 80\n\n# shown\nmotd:\n") {
		t.Errorf("wrote %q", got)
	}
}

// TestANewFieldLeavesASetOffComment: a field set under a section's last comment and removed after a save leaves the comment, when a blank sets it off (2026122423582727). The blank that ends a file isn't kept, so the last text's comment goes. Same fixture in every runner.
func TestANewFieldLeavesASetOffComment(t *testing.T) {
	defer testID(t, "dh5bp")
	texts := []string{
		"srv:\n\tport: 80\n\t# tls: true\n\ndb: 1\n",
		"srv:\n\tport: 80\n\n\t# tls: true\ndb: 1\n",
		"srv:\n\t# tls: true\n\ndb: 1\n",
		"srv:\n\tport: 80\n\t# tls: true\n\n",
	}
	for i, text := range texts {
		for _, note := range []bool{false, true} {
			doc, _ := ParseKeepLines(text, Standard)
			if note {
				doc.SetComment("srv.host", "note")
			} else {
				doc.SetString("srv.host", "x")
			}
			saved, kept, err := doc.ToTextKeepLines()
			if !kept || err != nil {
				t.Errorf("kept %v, %v: %q", kept, err, saved)
			}
			back, _ := ParseKeepLines(saved, Standard)
			if n := back.Remove("srv.host"); n != 1 {
				t.Errorf("removed %d from %q", n, saved)
			}
			if got := back.ToCanonical(); strings.Contains(got, "# tls: true\n") != (i < 3) {
				t.Errorf("%q: saved %q, left %q", text, saved, got)
			}
		}
	}
}

// TestASetInAnInitFileKeepsItsLines: a set in a file straight from init changes that line only, though init writes an optional key as a comment between 2 lines of its block (2026122416312715). Same fixture in every runner.
func TestASetInAnInitFileKeepsItsLines(t *testing.T) {
	defer testID(t, "dh2q7")
	text, _ := Generate(Parse("field: srv.host\n\ttype: string\n\trequired: yes\nfield: srv.size\n\ttype: int\nfield: srv.port\n\ttype: int\n\trequired: yes\n"), false)
	doc, _ := ParseKeepLines(text, Standard)
	doc.SetInt("srv.port", 80)
	got, kept, err := doc.ToTextKeepLines()
	if !strings.Contains(text, "# srv.size:\n") || !kept || err != nil || got != strings.Replace(text, "srv.port:\n", "srv.port: 80\n", 1) {
		t.Errorf("kept %v, %v: %q", kept, err, got)
	}
}

// TestKeepingLinesWithoutEditsWritesTheInput: loaded to keep its lines and
// saved with no edits, every input is its own text again, byte for byte, but
// for the stamp a save writes.
func TestKeepingLinesWithoutEditsWritesTheInput(t *testing.T) {
	defer testID(t, "dd3w7")
	eachCase(t, func(t *testing.T, c corpusCase) {
		doc, _ := ParseKeepLines(c.input, Standard)
		// A newer format's text call refuses, as its save does.
		if doc.NewerFormat() {
			if !refusesText(doc) {
				t.Errorf("%s: a newer format's text call gave text", c.name)
			}
			return
		}
		if text, kept := keepText(t, doc); !onlyTheStampDiffers(c.input, text) || !kept {
			t.Errorf("%s: an unedited save changed more than the stamp: %q", c.name, text)
		}
	})
}

func TestWriteBadOpsAreRejected(t *testing.T) {
	defer testID(t, "dacva")
	// Bad-op dimension: each write-bad.ops line, applied alone to the case
	// input, must be rejected (bad value, bad datetime, or unusable path) and
	// leave the document unchanged.
	// The names-no-op guard below is only worth something while a misspelled
	// op still comes back told apart from an ordinary refusal.
	probe := Parse("a: 1\n")
	if err := tryApplyOpTest(probe, "itn\ta\t1"); !errors.Is(err, errUnknownOp) {
		t.Errorf("a misspelled op read as a refusal: %v", err)
	}
	if err := tryApplyOpTest(probe, "int\ta\tx"); err == nil || errors.Is(err, errUnknownOp) {
		t.Errorf("a refusal read as a misspelled op: %v", err)
	}
	eachCase(t, func(t *testing.T, c corpusCase) {
		if !c.hasWriteBad {
			return
		}
		for n, line := range strings.Split(c.writeBadOps, "\n") {
			line = strings.TrimSuffix(line, "\r")
			if isBlankOpTest(line) || isCommentOpTest(line) {
				continue
			}
			doc := Parse(c.input)
			before := doc.ToCanonical()
			switch err := tryApplyOpTest(doc, line); {
			case err == nil:
				t.Errorf("%s: write-bad.ops line %d was accepted: %s", c.name, n+1, line)
				continue
			case errors.Is(err, errUnknownOp):
				t.Errorf("%s: write-bad.ops line %d names no op: %s", c.name, n+1, line)
				continue
			}
			if got := doc.ToCanonical(); got != before {
				t.Errorf("%s: write-bad.ops line %d changed the document: %s", c.name, n+1, line)
			}
		}
	})
}

// lvStandard is LoadAndValidate at Standard, which never errs.
func lvStandard(t *testing.T, text, schema string) *Document {
	t.Helper()
	doc, err := LoadAndValidate(text, schema, Standard)
	if err != nil {
		t.Fatalf("LoadAndValidate at Standard: %v", err)
	}
	return doc
}

func TestOneShotLoadAndValidate(t *testing.T) {
	defer testID(t, "daqvj")
	// One combined diagnostics list (parse first, then validation) and an
	// error predicate, so recover-and-continue can't read as success by
	// accident. Same fixture in every runner.
	text := ": nope\nport: x\n"
	schema := "field: port\n\ttype: int\n"
	doc := lvStandard(t, text, schema)
	var codes []string
	for _, d := range doc.Diagnostics() {
		codes = append(codes, d.Code)
	}
	if strings.Join(codes, ",") != "E014,V003" {
		t.Errorf("codes: got %v, want [E014 V003]", codes)
	}
	if got := doc.ErrorCount(); got != 2 {
		t.Errorf("error count: got %d, want 2", got)
	}
	if got := doc.ReadString("port").Value; got != "x" { // doc still usable
		t.Errorf("port: got %q, want \"x\"", got)
	}
	// Commented out 2026-10-08: Strict fails here as it does in ParseWith
	// (2026100717500012); TestStrictFailsTheSameFromEveryEntryPoint has it.
	// // Strict never errors out here; the diagnostics are the answer.
	// strict := LoadAndValidate(text, schema, Strict)
	// if strict.ErrorCount() < 2 {
	// 	t.Errorf("strict error count: got %d, want >= 2", strict.ErrorCount())
	// }
	strict, err := LoadAndValidate(text, schema, Strict)
	if err == nil || strict.ErrorCount() != 2 {
		t.Errorf("strict: got err %v, %d errors, want a LoadError and 2", err, strict.ErrorCount())
	}
	// An empty schema declares nothing and validates nothing.
	plain := lvStandard(t, "a: 1\n", "")
	if plain.ErrorCount() != 0 || len(plain.Diagnostics()) != 0 {
		t.Errorf("plain: got %d errors, %d diags, want 0, 0", plain.ErrorCount(), len(plain.Diagnostics()))
	}
}

func TestStrictFailsTheSameFromEveryEntryPoint(t *testing.T) {
	defer testID(t, "ddp9x")
	// Strict fails the load on any error diagnostic, from every entry point,
	// with the document beside the error. The file tier and the one-shot gave
	// a plain document where ParseWith failed. Same fixture in every runner.
	dir := t.TempDir()
	f := filepath.Join(dir, "t.shcl")
	text := ": nope\nport: 1\n"
	if err := os.WriteFile(f, []byte(text), 0o644); err != nil {
		t.Fatal(err)
	}
	schema := "field: port\n\ttype: int\n"
	type run struct {
		name string
		doc  *Document
		err  error
	}
	var runs []run
	add := func(name string, doc *Document, err error) { runs = append(runs, run{name, doc, err}) }
	doc, err := ParseWith(text, Strict)
	add("ParseWith", doc, err)
	doc, err = ParseLimited(text, Strict, 0, 0, 0)
	add("ParseLimited", doc, err)
	doc, err = ParseKeepLines(text, Strict)
	add("ParseKeepLines", doc, err)
	doc, err = LoadAndValidate(text, schema, Strict)
	add("LoadAndValidate", doc, err)
	doc, err = LoadAndValidateWith(text, Parse(schema), Strict)
	add("LoadAndValidateWith", doc, err)
	doc, _, err = LoadFileWith(f, Strict)
	add("LoadFileWith", doc, err)
	doc, _, err = LoadFileKeepLines(f, Strict)
	add("LoadFileKeepLines", doc, err)
	for _, r := range runs {
		var le *LoadError
		if !errors.As(r.err, &le) {
			t.Errorf("%s: a strict load with an error gave %v, want a *LoadError", r.name, r.err)
			continue
		}
		if len(le.Diagnostics) != 1 || le.Diagnostics[0].Code != "E014" {
			t.Errorf("%s: diagnostics %v, want a lone E014", r.name, le.Diagnostics)
		}
		if v, st := le.Document.GetInt("port"); st != Good || v != 1 || r.doc != le.Document {
			t.Errorf("%s: the document does not come back", r.name)
		}
	}
	// A schema finding is an error in the same list, so it fails the
	// one-shot at Strict too.
	var le *LoadError
	if _, err := LoadAndValidate("port: x\n", schema, Strict); !errors.As(err, &le) || len(le.Diagnostics) != 1 || le.Diagnostics[0].Code != "V003" {
		t.Errorf("schema finding at Strict: got %v, want a LoadError with a lone V003", err)
	}
	// Below Strict nothing fails, and the file status says HadErrors.
	if _, err := ParseWith(text, Standard); err != nil {
		t.Errorf("ParseWith at Standard: %v", err)
	}
	if _, err := ParseLimited(text, Standard, 0, 0, 0); err != nil {
		t.Errorf("ParseLimited at Standard: %v", err)
	}
	if _, err := ParseKeepLines(text, Standard); err != nil {
		t.Errorf("ParseKeepLines at Standard: %v", err)
	}
	if d, err := LoadAndValidate(text, schema, Standard); err != nil || d.ErrorCount() != 1 {
		t.Errorf("LoadAndValidate at Standard: %v", err)
	}
	if _, st, err := LoadFileWith(f, Standard); err != nil || st != FileHadErrors {
		t.Errorf("LoadFileWith at Standard: %v, %v", st, err)
	}
	if _, st, err := LoadFileKeepLines(f, Standard); err != nil || st != FileHadErrors {
		t.Errorf("LoadFileKeepLines at Standard: %v, %v", st, err)
	}
	// A file that could not be read has no diagnostics, so Strict gives its
	// status like any other level.
	none := filepath.Join(dir, "none.shcl")
	if _, st, err := LoadFileWith(none, Strict); err != nil || st != FileNotFound {
		t.Errorf("LoadFileWith on a missing file: %v, %v", st, err)
	}
	if _, st, err := LoadFileKeepLines(none, Strict); err != nil || st != FileNotFound {
		t.Errorf("LoadFileKeepLines on a missing file: %v, %v", st, err)
	}
}

func TestLoadAndValidateWithMatchesTheTextForm(t *testing.T) {
	defer testID(t, "ddyf1")
	// The parsed-schema form gives what the text form gives: the same
	// combined list and the same strict answer, over every corpus schema at
	// every level, with one schema document reused across the loads. Same
	// fixture in every runner.
	answer := func(doc *Document, err error) string {
		var b strings.Builder
		fmt.Fprintf(&b, "failed: %v\n", err != nil)
		for _, d := range doc.Diagnostics() {
			b.WriteString(FormatDiagnostic(d) + "\n")
		}
		return b.String() + doc.ToCanonical()
	}
	levels := []Strictness{Loose, Standard, Strict}
	compared := 0
	for _, c := range loadCases(t) {
		if !c.hasSchema {
			continue
		}
		schema := Parse(c.schema)
		for _, level := range levels {
			want := answer(LoadAndValidate(c.input, c.schema, level))
			got := answer(LoadAndValidateWith(c.input, schema, level))
			if got != want {
				t.Errorf("%s at %v:\ngot:\n%s\nwant:\n%s", c.name, level, got, want)
			}
			compared++
		}
	}
	if compared <= 30 {
		t.Errorf("only %d corpus schema loads compared", compared)
	}
	// A validation error alone fails both at Strict, and a schema that does
	// not load gives both the lone V099.
	schema := "field: port\n\ttype: int\n"
	for _, p := range [][2]string{{"port: x\n", schema}, {": nope\nport: x\n", schema}, {"port: 1\n", "field: \"port\n"}} {
		for _, level := range levels {
			want := answer(LoadAndValidate(p[0], p[1], level))
			got := answer(LoadAndValidateWith(p[0], Parse(p[1]), level))
			if got != want {
				t.Errorf("%q against %q at %v:\ngot:\n%s\nwant:\n%s", p[0], p[1], level, got, want)
			}
		}
	}
	var le *LoadError
	if _, err := LoadAndValidateWith("port: x\n", Parse(schema), Strict); !errors.As(err, &le) || len(le.Diagnostics) != 1 || le.Diagnostics[0].Code != "V003" {
		t.Errorf("schema finding at Strict: got %v, want a LoadError with a lone V003", err)
	}
	// Only the text form skips an empty schema. An empty schema document
	// declares nothing, so Validate and this call find every field unknown.
	if d, err := LoadAndValidateWith("a: 1\n", Parse(""), Standard); err != nil || len(d.Diagnostics()) != 1 || d.Diagnostics()[0].Code != "V001" {
		t.Errorf("empty schema document: %v %v", d.Diagnostics(), err)
	}
}

func TestOneShotLoadReportsABrokenSchema(t *testing.T) {
	defer testID(t, "dd520")
	// A schema that does not load would otherwise drop the constraints on its
	// broken lines, or report every field as unknown - blaming the document.
	// Same fixture in every runner.
	schema := "field: apikey\n\ttype: string\n  required: true\n"
	doc := lvStandard(t, "host: example\n", schema)
	ds := doc.Diagnostics()
	if len(ds) != 1 {
		t.Fatalf("expected only the schema fault, got %v", ds)
	}
	if ds[0].Code != "V099" {
		t.Errorf("code: got %s, want V099", ds[0].Code)
	}
	if got := doc.ErrorCount(); got != 1 {
		t.Errorf("error count: got %d, want 1", got)
	}
	// A schema that loads still validates normally.
	if got := lvStandard(t, "host: example\n", "field: host\n").ErrorCount(); got != 0 {
		t.Errorf("loading schema: got %d errors, want 0", got)
	}
	// An empty schema still means "skip validation", not "everything unknown".
	if got := lvStandard(t, "host: example\n", "").ErrorCount(); got != 0 {
		t.Errorf("empty schema: got %d errors, want 0", got)
	}
}

func TestValidateAndGenerateReportABrokenSchema(t *testing.T) {
	defer testID(t, "ddnz9")
	// The quote never closes, so the max line is lost and a parse then
	// validate passed 99999 with no word. Same fixture in every runner.
	schema := Parse("field: port\n\ttype: int\n\tmax: \"65535\n")
	vs := Parse("port: 99999\n").Validate(schema)
	if len(vs) != 1 || vs[0].Code != "V099" || vs[0].Line != 0 || vs[0].Severity != SeverityError {
		t.Errorf("validate: got %v, want a lone V099", vs)
	}
	text, faults := Generate(schema, true)
	if text != "" || len(faults) != 1 || faults[0].Code != "V099" {
		t.Errorf("generate: got %q, %v, want a lone V099", text, faults)
	}
	// A document that came through LoadAndValidate holds V codes of its own,
	// and they are not load errors when it is used as a schema.
	checked := lvStandard(t, "field: port\n", "field: other\n")
	if ds := checked.Diagnostics(); len(ds) == 0 || ds[0].Code != "V001" {
		t.Fatalf("checked schema: got %v, want V001 first", ds)
	}
	if vs := Parse("port: 1\n").Validate(checked); len(vs) != 0 {
		t.Errorf("checked schema as a schema: got %v, want none", vs)
	}
}

func TestNulNameDoesNotSatisfyADottedSchemaPath(t *testing.T) {
	defer testID(t, "dd521")
	// The unknown-field chain key is length-prefixed, not NUL-joined: a single
	// field whose name literally contains a NUL must not impersonate the
	// two-segment path x.y. Same fixture in every runner.
	schema := Parse("field: x.y\n")
	doc := Parse("\"x\x00y\": 1\n")
	vs := doc.Validate(schema)
	if len(vs) != 1 {
		t.Fatalf("NUL-bearing name slipped past the sweep: %v", vs)
	}
	if vs[0].Code != "V001" {
		t.Errorf("code: got %s, want V001", vs[0].Code)
	}
	if !strings.HasPrefix(vs[0].Message, "unknown field ") {
		t.Errorf("message: got %q", vs[0].Message)
	}
	// The genuinely two-segment spelling still validates clean.
	if vs := Parse("x:\n\ty: 1\n").Validate(schema); len(vs) != 0 {
		t.Errorf("x.y: got %v, want none", vs)
	}
}

// A path the scanner refuses, or one with a value part, is BadPath on every
// read with a status, where a path that parses and finds nothing stays
// NotFound. The no-status calls give their empty answer and Or its default.
// Same fixture in every runner.
func TestBadPathReadsSayBadPath(t *testing.T) {
	defer testID(t, "ddp6a")
	doc := Parse("site: a\n\tport: 1\n")
	if st := doc.ReadInt("site(0).port").Status; st != Good {
		t.Fatalf("site(0).port: %v", st)
	}
	if st := doc.ReadInt("nope").Status; st != NotFound {
		t.Fatalf("nope: %v", st)
	}
	for _, p := range []string{"site[0].port", "site(.port", "site..port", "", "user name", "site.port: 1", "h:p"} {
		r := doc.ReadInt(p)
		if r.Status != BadPath || r.Value != 0 || r.Raw != nil {
			t.Errorf("ReadInt(%q) = %v %v %v", p, r.Status, r.Value, r.Raw)
		}
		sts := []Status{
			doc.ReadFloat(p).Status, doc.ReadBool(p).Status, doc.ReadString(p).Status,
			doc.ReadRaw(p).Status, doc.ReadRawInfo(p).Status, doc.ReadDateTime(p).Status,
			doc.ReadDuration(p, DurationNone).Status, doc.ReadSize(p, SizeNone, false).Status,
			doc.ReadFloatArray(p).Status, doc.ReadBoolArray(p).Status,
			doc.ReadStringArray(p).Status, doc.ReadDateTimeArray(p).Status,
		}
		for i, st := range sts {
			if st != BadPath {
				t.Errorf("read %d of %q: %v", i, p, st)
			}
		}
		if a := doc.ReadIntArray(p); a.Status != BadPath || len(a.Value) != 0 || len(a.Slots) != 0 {
			t.Errorf("ReadIntArray(%q) = %v %v %v", p, a.Status, a.Value, a.Slots)
		}
		if _, st := doc.GetInt(p); st != BadPath {
			t.Errorf("GetInt(%q): %v", p, st)
		}
		if _, st := doc.GetStringArray(p); st != BadPath {
			t.Errorf("GetStringArray(%q): %v", p, st)
		}
		if v := doc.GetIntOr(p, 8); v != 8 {
			t.Errorf("GetIntOr(%q) = %d", p, v)
		}
		if n := doc.Count(p); n != 0 {
			t.Errorf("Count(%q) = %d", p, n)
		}
		if v := doc.Instances(p); len(v) != 0 {
			t.Errorf("Instances(%q) = %v", p, v)
		}
		if v := doc.Children(p); p != "" && len(v) != 0 {
			t.Errorf("Children(%q) = %v", p, v)
		}
	}
	// The empty path is the top level for Children, as documented.
	if v := doc.Children(""); !reflect.DeepEqual(v, []string{"site"}) {
		t.Errorf("Children(\"\") = %v", v)
	}
	// Last in the order, so a worst-of aggregate puts it on top.
	if BadPath <= Multiple || BadPath.String() != "BadPath" {
		t.Errorf("BadPath order or name: %d %q", BadPath, BadPath.String())
	}
}

// The list reads' status twins: BadPath for a path that cannot be read,
// NotFound for one that matches nothing, Good otherwise, with the value the
// plain call gives. Same fixture in every runner.
func TestListReadsSayBadPath(t *testing.T) {
	defer testID(t, "ddq61")
	doc := Parse("site: a\n\tport: 1\nsite: b\n")
	if c := doc.ReadCount("site"); c.Value != 2 || c.Status != Good || c.Line != 0 {
		t.Errorf("ReadCount(site) = %d %v %d", c.Value, c.Status, c.Line)
	}
	if c := doc.ReadCount("site(0)"); c.Value != 1 || c.Status != Good || c.Line != 1 {
		t.Errorf("ReadCount(site(0)) = %d %v %d", c.Value, c.Status, c.Line)
	}
	// An unresolved wildcard slot still counts, as in Count.
	if c := doc.ReadCount("site(*).port"); c.Value != 2 || c.Status != Good {
		t.Errorf("ReadCount(site(*).port) = %d %v", c.Value, c.Status)
	}
	if st := doc.ReadCount("nope").Status; st != NotFound {
		t.Errorf("ReadCount(nope): %v", st)
	}
	if st := doc.ReadCount("nope(*)").Status; st != NotFound {
		t.Errorf("ReadCount(nope(*)): %v", st)
	}
	if i := doc.ReadInstances("site"); !reflect.DeepEqual(i.Value, []string{"a", "b"}) || i.Status != Good {
		t.Errorf("ReadInstances(site) = %q %v", i.Value, i.Status)
	}
	if i := doc.ReadInstances("site(*).port"); !reflect.DeepEqual(i.Value, []string{"1", ""}) || i.Status != Good {
		t.Errorf("ReadInstances(site(*).port) = %q %v", i.Value, i.Status)
	}
	if st := doc.ReadInstances("nope").Status; st != NotFound {
		t.Errorf("ReadInstances(nope): %v", st)
	}
	if k := doc.ReadChildren("site(0)"); !reflect.DeepEqual(k.Value, []string{"port"}) || k.Status != Good || k.Line != 1 {
		t.Errorf("ReadChildren(site(0)) = %q %v %d", k.Value, k.Status, k.Line)
	}
	// An empty section is Good, a missing one NotFound.
	if k := doc.ReadChildren("site(1)"); len(k.Value) != 0 || k.Status != Good {
		t.Errorf("ReadChildren(site(1)) = %q %v", k.Value, k.Status)
	}
	if st := doc.ReadChildren("nope").Status; st != NotFound {
		t.Errorf("ReadChildren(nope): %v", st)
	}
	if k := doc.ReadChildren(""); strings.Join(k.Value, "|") != "site|site" || k.Status != Good {
		t.Errorf("ReadChildren(\"\") = %q %v", k.Value, k.Status)
	}
	for _, p := range []string{"site[0].port", "site(.port", "site..port", "", "user name", "site.port: 1", "h:p"} {
		if c := doc.ReadCount(p); c.Value != 0 || c.Status != BadPath || len(c.Slots) != 0 {
			t.Errorf("ReadCount(%q) = %d %v %v", p, c.Value, c.Status, c.Slots)
		}
		if i := doc.ReadInstances(p); len(i.Value) != 0 || i.Status != BadPath {
			t.Errorf("ReadInstances(%q) = %q %v", p, i.Value, i.Status)
		}
		if k := doc.ReadChildren(p); p != "" && (len(k.Value) != 0 || k.Status != BadPath) {
			t.Errorf("ReadChildren(%q) = %q %v", p, k.Value, k.Status)
		}
	}
}

// The other path calls' status twins: BadPath for a path that cannot be
// read, NotFound for one that reaches nothing, Multiple where a single-node
// call meets several. Same fixture in every runner.
func TestPathTwinsSayBadPath(t *testing.T) {
	defer testID(t, "ddrhb")
	text := "# about site\nsite: a\n\tport: 1\nsite: b\nName: x\n"
	doc := Parse(text)
	if l := doc.ReadLine("site(0)"); l.Value != 2 || l.Status != Good || l.Line != 2 {
		t.Errorf("ReadLine(site(0)) = %d %v %d", l.Value, l.Status, l.Line)
	}
	if l := doc.ReadLine("site"); l.Value != 0 || l.Status != Multiple {
		t.Errorf("ReadLine(site) = %d %v", l.Value, l.Status)
	}
	if st := doc.ReadLine("site(*).port").Status; st != Multiple {
		t.Errorf("ReadLine(site(*).port): %v", st)
	}
	if st := doc.ReadLine("nope").Status; st != NotFound {
		t.Errorf("ReadLine(nope): %v", st)
	}
	if a := doc.ReadAuthoredName("name"); a.Value != "Name" || a.Status != Good || a.Line != 5 {
		t.Errorf("ReadAuthoredName(name) = %q %v %d", a.Value, a.Status, a.Line)
	}
	if a := doc.ReadAuthoredName("site"); a.Value != "" || a.Status != Multiple {
		t.Errorf("ReadAuthoredName(site) = %q %v", a.Value, a.Status)
	}
	if st := doc.ReadAuthoredName("nope").Status; st != NotFound {
		t.Errorf("ReadAuthoredName(nope): %v", st)
	}
	if l := doc.ReadLines("site"); !reflect.DeepEqual(l.Value, []int{2, 4}) || l.Status != Good {
		t.Errorf("ReadLines(site) = %v %v", l.Value, l.Status)
	}
	// An unresolved wildcard slot still counts, as in ReadCount.
	if l := doc.ReadLines("site(*).port"); !reflect.DeepEqual(l.Value, []int{3, 0}) || l.Status != Good {
		t.Errorf("ReadLines(site(*).port) = %v %v", l.Value, l.Status)
	}
	for _, p := range []string{"nope", "nope(*)"} {
		if st := doc.ReadLines(p).Status; st != NotFound {
			t.Errorf("ReadLines(%q): %v", p, st)
		}
	}
	if c := doc.ReadComments("site"); !reflect.DeepEqual(c.Value, []string{"# about site"}) || c.Status != Good {
		t.Errorf("ReadComments(site) = %q %v", c.Value, c.Status)
	}
	// A node with no comment is Good, a missing one NotFound, and so is a
	// wildcard whose slots all miss.
	if c := doc.ReadComments("site(1)"); len(c.Value) != 0 || c.Status != Good || c.Line != 4 {
		t.Errorf("ReadComments(site(1)) = %q %v %d", c.Value, c.Status, c.Line)
	}
	for _, p := range []string{"nope", "site(*).nope"} {
		if st := doc.ReadComments(p).Status; st != NotFound {
			t.Errorf("ReadComments(%q): %v", p, st)
		}
	}
	if e := doc.ReadExists("site(*).port"); !e.Value || e.Status != Good || e.Line != 3 {
		t.Errorf("ReadExists(site(*).port) = %v %v %d", e.Value, e.Status, e.Line)
	}
	if e := doc.ReadExists("site(*).nope"); e.Value || e.Status != NotFound {
		t.Errorf("ReadExists(site(*).nope) = %v %v", e.Value, e.Status)
	}
	if st := doc.ReadExists("nope").Status; st != NotFound {
		t.Errorf("ReadExists(nope): %v", st)
	}
	for _, p := range []string{"site[0].port", "site(.port", "site..port", "", "user name", "site.port: 1", "h:p"} {
		if l := doc.ReadLine(p); l.Value != 0 || l.Status != BadPath || len(l.Slots) != 0 {
			t.Errorf("ReadLine(%q) = %d %v %v", p, l.Value, l.Status, l.Slots)
		}
		if a := doc.ReadAuthoredName(p); a.Value != "" || a.Status != BadPath {
			t.Errorf("ReadAuthoredName(%q) = %q %v", p, a.Value, a.Status)
		}
		if l := doc.ReadLines(p); len(l.Value) != 0 || l.Status != BadPath {
			t.Errorf("ReadLines(%q) = %v %v", p, l.Value, l.Status)
		}
		if c := doc.ReadComments(p); len(c.Value) != 0 || c.Status != BadPath {
			t.Errorf("ReadComments(%q) = %q %v", p, c.Value, c.Status)
		}
		if e := doc.ReadExists(p); e.Value || e.Status != BadPath {
			t.Errorf("ReadExists(%q) = %v %v", p, e.Value, e.Status)
		}
		if r := doc.TryClearComments(p); r.Value != 0 || r.Status != BadPath {
			t.Errorf("TryClearComments(%q) = %d %v", p, r.Value, r.Status)
		}
		if r := doc.TryRemove(p); r.Value != 0 || r.Status != BadPath {
			t.Errorf("TryRemove(%q) = %d %v", p, r.Value, r.Status)
		}
	}
	if doc.ToCanonical() != Parse(text).ToCanonical() {
		t.Errorf("a bad path changed the document:\n%s", doc.ToCanonical())
	}
	// A node a setter built has no source line, and says Good.
	if st := doc.SetInt("built", 1); st != SetOk {
		t.Fatalf("SetInt(built): %v", st)
	}
	if l := doc.ReadLine("built"); l.Value != 0 || l.Status != Good {
		t.Errorf("ReadLine(built) = %d %v", l.Value, l.Status)
	}
	if r := doc.TryClearComments("site(1)"); r.Value != 0 || r.Status != Good || r.Line != 4 {
		t.Errorf("TryClearComments(site(1)) = %d %v %d", r.Value, r.Status, r.Line)
	}
	if st := doc.TryClearComments("nope").Status; st != NotFound {
		t.Errorf("TryClearComments(nope): %v", st)
	}
	if r := doc.TryClearComments("site"); r.Value != 1 || r.Status != Good {
		t.Errorf("TryClearComments(site) = %d %v", r.Value, r.Status)
	}
	if r := doc.TryRemove("site(*).port"); r.Value != 1 || r.Status != Good || r.Line != 3 {
		t.Errorf("TryRemove(site(*).port) = %d %v %d", r.Value, r.Status, r.Line)
	}
	if r := doc.TryRemove("site(*).port"); r.Value != 0 || r.Status != NotFound {
		t.Errorf("second TryRemove(site(*).port) = %d %v", r.Value, r.Status)
	}
	if st := doc.TryRemove("nope").Status; st != NotFound {
		t.Errorf("TryRemove(nope): %v", st)
	}
	if r := doc.TryRemove("site"); r.Value != 2 || r.Status != Good {
		t.Errorf("TryRemove(site) = %d %v", r.Value, r.Status)
	}
}

func TestCheckSetPathNamesTheFailure(t *testing.T) {
	defer testID(t, "daqtb")
	// The path's half of a setter's status. Same fixture in every runner.
	doc := Parse("a:\n\tb: 1\n")
	if got := doc.CheckSetPath("a.b"); got != SetOk {
		t.Errorf("a.b: got %v, want Ok", got)
	}
	if got := doc.CheckSetPath("a.new(Boston).x"); got != SetOk { // creatable
		t.Errorf("a.new(Boston).x: got %v, want Ok", got)
	}
	if got := doc.CheckSetPath(""); got != SetBadPath {
		t.Errorf("empty path: got %v, want BadPath", got)
	}
	if got := doc.CheckSetPath("a..b"); got != SetBadPath {
		t.Errorf("a..b: got %v, want BadPath", got)
	}
	if got := doc.CheckSetPath("a.b: 2"); got != SetValueInPath {
		t.Errorf("a.b: 2: got %v, want ValueInPath", got)
	}
	if got := doc.CheckSetPath("a(*).b"); got != SetWildcard {
		t.Errorf("a(*).b: got %v, want Wildcard", got)
	}
	if got := doc.CheckSetPath("a(5).b"); got != SetNoSuchIndex {
		t.Errorf("a(5).b: got %v, want NoSuchIndex", got)
	}
	if got := doc.CheckSetPath("nope(0).b"); got != SetNoSuchIndex {
		t.Errorf("nope(0).b: got %v, want NoSuchIndex", got)
	}
	deep := strings.TrimSuffix(strings.Repeat("d.", 513), ".")
	if got := doc.CheckSetPath(deep); got != SetTooDeep {
		t.Errorf("deep path: got %v, want TooDeep", got)
	}
	// A literal line break is writable wherever a path can have one: a name
	// emits through the name escaper and a selector value through the value
	// emitter, and both write a break \n and read it back as one. The selector
	// was refused while the value emitter still wrote elements in their source
	// spelling and had nothing to escape with. Not corpus-pinnable - an ops
	// line cannot contain a raw newline.
	if got := doc.CheckSetPath("a(\"p\nq\").b"); got != SetOk {
		t.Errorf("newline in selector: got %v, want Ok", got)
	}
	if got := doc.CheckSetPath("\"x\ny\".b"); got != SetOk {
		t.Errorf("newline in name: got %v, want Ok", got)
	}
	if got := doc.CheckSetPath("\"x\\ny\".b"); got != SetOk {
		t.Errorf("escaped newline in name: got %v, want Ok", got)
	}
	// The probe never creates: the doc is unchanged after all of the above.
	if n := doc.Count("a"); n != 1 {
		t.Errorf("count a: got %d, want 1", n)
	}
	if got := doc.Paths(); strings.Join(got, ",") != "a,a.b" {
		t.Errorf("paths: got %v", got)
	}
}

// The values a setter refuses on a path CheckSetPath passes. Each one here is
// refused, writes nothing, and the path checks SetOk. Same fixture in every
// runner, plus Go's own: text that is not valid UTF-8.
// TestSetterStatusNamesEachRefusal has the status each one gives.
func TestRefusedValuesPassThePathCheck(t *testing.T) {
	defer testID(t, "ddp7c")
	text := "ports: [80, 443]\nsec:\n\tx: 1\n"
	month13 := DateTime{HasDate: true, Year: 2026, Month: 13, Day: 1}
	cases := []struct {
		what, path string
		set        func(d *Document) SetStatus
	}{
		{"NaN float", "f", func(d *Document) SetStatus { return d.SetFloat("f", math.NaN()) }},
		{"infinite float", "f", func(d *Document) SetStatus { return d.SetFloat("f", math.Inf(1)) }},
		{"infinite float in an array", "f", func(d *Document) SetStatus { return d.SetFloatArray("f", []float64{1, math.Inf(-1)}) }},
		{"month 13", "t", func(d *Document) SetStatus { return d.SetDateTime("t", month13) }},
		{"raw info with #", "r", func(d *Document) SetStatus { return d.SetRaw("r", "body", "sh # x") }},
		{"raw info with a line break", "r", func(d *Document) SetStatus { return d.SetRaw("r", "body", "sh\nx") }},
		{"raw body line ending in CR", "r", func(d *Document) SetStatus { return d.SetRaw("r", "a\r\nb", "") }},
		{"comment with a line break", "sec.x", func(d *Document) SetStatus { return d.SetComment("sec.x", "a\nb") }},
		{"literal of two values", "l", func(d *Document) SetStatus { return d.SetLiteral("l", "a, b") }},
		{"literal with an open quote", "l", func(d *Document) SetStatus { return d.SetLiteral("l", "\"abc") }},
		{"literal with a line break", "l", func(d *Document) SetStatus { return d.SetLiteral("l", "a\nb") }},
		{"array on a field with lines under it", "sec", func(d *Document) SetStatus { return d.SetIntArray("sec", []int64{1, 2}) }},
		{"literal array on a field with lines under it", "sec", func(d *Document) SetStatus { return d.SetLiteral("sec", "[1, 2]") }},
		// The path check says UnderArray for this one now (2026100907362300),
		// since no value could go there. TestSetterStatusNamesEachRefusal has
		// it.
		// {"field under an array", "ports.x", func(d *Document) SetStatus { return d.SetInt("ports.x", 1) }},
		{"string that is not UTF-8", "s", func(d *Document) SetStatus { return d.SetString("s", "a\xffb") }},
		{"comment that is not UTF-8", "sec.x", func(d *Document) SetStatus { return d.SetComment("sec.x", "a\xffb") }},
	}
	want := Parse(text).ToCanonical()
	for _, c := range cases {
		doc := Parse(text)
		if c.set(doc) == SetOk {
			t.Errorf("%s: the setter wrote", c.what)
		}
		if got := doc.CheckSetPath(c.path); got != SetOk {
			t.Errorf("%s: CheckSetPath = %v, want Ok", c.what, got)
		}
		if got := doc.ToCanonical(); got != want {
			t.Errorf("%s: wrote %q", c.what, got)
		}
	}
}

// Every status a setter gives, in the order every binding numbers them. The
// other three print the same names. Same fixture in every runner.
func TestSetterStatusValuesInOrder(t *testing.T) {
	defer testID(t, "ddq7n")
	all := []SetStatus{
		SetOk,
		SetBadPath,
		SetValueInPath,
		SetWildcard,
		SetNoSuchIndex,
		SetTooDeep,
		SetMultiple,
		SetUnderArray,
		SetHasChildren,
		SetNotFinite,
		SetBadDateTime,
		SetBadRawInfo,
		SetBadRawBody,
		SetBadComment,
		SetNotOneValue,
		SetNotUtf8,
		SetOutOfRange,
		SetNoReadBack,
		SetRawBlock,
	}
	names := []string{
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
	}
	if len(all) != len(names) {
		t.Fatalf("%d values, %d names", len(all), len(names))
	}
	for i, s := range all {
		if s.String() != names[i] {
			t.Errorf("value %d is %q, want %q", i, s.String(), names[i])
		}
		if int(s) != i {
			t.Errorf("%v is %d, want %d", s, int(s), i)
		}
	}
}

// A setter's status names why it wrote nothing. A path reason is the one
// CheckSetPath gives, and wins over a value reason when both apply, since the
// path is what to fix first; a value reason comes with a path that checks
// Ok. A default form on a path already there writes nothing and gives what
// the plain setter would. Same fixture in every runner, plus Go's own:
// NotUtf8 for value, comment, info and body text, and BadPath for a path that
// is not UTF-8. OutOfRange and NoReadBack have no case: an int64 is in range,
// and no other value is known that fails to read back.
func TestSetterStatusNamesEachRefusal(t *testing.T) {
	defer testID(t, "ddq7p")
	text := "a:\n\tb: 1\nports: [80, 443]\nsec:\n\tx: 1\nport: 1\nport: 2\n"
	month13 := DateTime{HasDate: true, Year: 2026, Month: 13, Day: 1}
	deep := strings.TrimSuffix(strings.Repeat("d.", 513), ".")
	cases := []struct {
		path string
		want SetStatus
		set  func(d *Document) SetStatus
	}{
		{"a.b", SetOk, func(d *Document) SetStatus { return d.SetInt("a.b", 2) }},
		{"a.c", SetOk, func(d *Document) SetStatus { return d.SetFloat("a.c", 2.5) }},
		{"a.b", SetOk, func(d *Document) SetStatus { return d.SetIntDefault("a.b", 9) }},
		{"", SetBadPath, func(d *Document) SetStatus { return d.SetInt("", 1) }},
		{"a..b", SetBadPath, func(d *Document) SetStatus { return d.SetString("a..b", "v") }},
		{"a.b: 2", SetValueInPath, func(d *Document) SetStatus { return d.SetInt("a.b: 2", 1) }},
		{"a(*).b", SetWildcard, func(d *Document) SetStatus { return d.SetInt("a(*).b", 1) }},
		{"a(5).b", SetNoSuchIndex, func(d *Document) SetStatus { return d.SetInt("a(5).b", 1) }},
		{deep, SetTooDeep, func(d *Document) SetStatus { return d.SetInt(deep, 1) }},
		{"port", SetMultiple, func(d *Document) SetStatus { return d.SetInt("port", 9) }},
		{"ports.x", SetUnderArray, func(d *Document) SetStatus { return d.SetInt("ports.x", 1) }},
		{"ports.x.y", SetUnderArray, func(d *Document) SetStatus { return d.SetInt("ports.x.y", 1) }},
		{"ports.x", SetUnderArray, func(d *Document) SetStatus { return d.SetComment("ports.x", "c") }},
		{"ports.x", SetUnderArray, func(d *Document) SetStatus { return d.SetIntDefault("ports.x", 1) }},
		{"sec", SetHasChildren, func(d *Document) SetStatus { return d.SetIntArray("sec", []int64{1, 2}) }},
		{"sec", SetHasChildren, func(d *Document) SetStatus { return d.SetStringArray("sec", []string{"v"}) }},
		{"sec", SetHasChildren, func(d *Document) SetStatus { return d.SetLiteral("sec", "[1, 2]") }},
		{"f", SetNotFinite, func(d *Document) SetStatus { return d.SetFloat("f", math.NaN()) }},
		{"f", SetNotFinite, func(d *Document) SetStatus { return d.SetFloatArray("f", []float64{1, math.Inf(1)}) }},
		{"a.b", SetNotFinite, func(d *Document) SetStatus { return d.SetFloatDefault("a.b", math.NaN()) }},
		{"t", SetBadDateTime, func(d *Document) SetStatus { return d.SetDateTime("t", month13) }},
		{"r", SetBadRawInfo, func(d *Document) SetStatus { return d.SetRaw("r", "body", "sh # x") }},
		{"r", SetBadRawInfo, func(d *Document) SetStatus { return d.SetRaw("r", "body", "sh\nx") }},
		{"a.b", SetBadRawInfo, func(d *Document) SetStatus { return d.SetRawDefault("a.b", "body", "sh # x") }},
		{"r", SetBadRawBody, func(d *Document) SetStatus { return d.SetRaw("r", "a\r\nb", "") }},
		{"sec.x", SetBadComment, func(d *Document) SetStatus { return d.SetComment("sec.x", "a\nb") }},
		{"l", SetNotOneValue, func(d *Document) SetStatus { return d.SetLiteral("l", "a, b") }},
		{"l", SetNotOneValue, func(d *Document) SetStatus { return d.SetLiteral("l", "\"abc") }},
		{"l", SetNotOneValue, func(d *Document) SetStatus { return d.SetLiteral("l", "a\nb") }},
		{"a.b", SetNotOneValue, func(d *Document) SetStatus { return d.SetLiteralDefault("a.b", "a, b") }},
		// Both halves wrong: the path's reason.
		{"a(*).b", SetWildcard, func(d *Document) SetStatus { return d.SetFloat("a(*).b", math.NaN()) }},
		{"ports.x", SetUnderArray, func(d *Document) SetStatus { return d.SetLiteral("ports.x", "a, b") }},
		{"a..b", SetBadPath, func(d *Document) SetStatus { return d.SetComment("a..b", "a\nb") }},
		{"a(5).b", SetNoSuchIndex, func(d *Document) SetStatus { return d.SetRaw("a(5).b", "x", "#") }},
		{"port", SetMultiple, func(d *Document) SetStatus { return d.SetIntArray("port", []int64{1}) }},
		{"port", SetMultiple, func(d *Document) SetStatus { return d.SetFloatDefault("port", math.NaN()) }},
		// Go's own: text that is not UTF-8. It wins over the other value
		// reasons, and a path's reason still wins over it.
		{"s", SetNotUtf8, func(d *Document) SetStatus { return d.SetString("s", "a\xffb") }},
		{"s", SetNotUtf8, func(d *Document) SetStatus { return d.SetStringArray("s", []string{"x", "a\xffb"}) }},
		{"s", SetNotUtf8, func(d *Document) SetStatus { return d.SetLiteral("s", "a\xffb") }},
		{"s", SetNotUtf8, func(d *Document) SetStatus { return d.SetLiteral("s", "a\xff, b") }},
		{"sec.x", SetNotUtf8, func(d *Document) SetStatus { return d.SetComment("sec.x", "a\xffb") }},
		{"sec.x", SetNotUtf8, func(d *Document) SetStatus { return d.SetComment("sec.x", "a\xff\nb") }},
		{"r", SetNotUtf8, func(d *Document) SetStatus { return d.SetRaw("r", "a\xffb", "") }},
		{"r", SetNotUtf8, func(d *Document) SetStatus { return d.SetRaw("r", "body", "sh\xff") }},
		{"r", SetNotUtf8, func(d *Document) SetStatus { return d.SetRaw("r", "a\xff\r\nb", "#") }},
		{"a.b", SetNotUtf8, func(d *Document) SetStatus { return d.SetStringDefault("a.b", "a\xffb") }},
		{"port", SetMultiple, func(d *Document) SetStatus { return d.SetString("port", "a\xffb") }},
		{"a\xff.b", SetBadPath, func(d *Document) SetStatus { return d.SetInt("a\xff.b", 1) }},
		{"a\xff.b", SetBadPath, func(d *Document) SetStatus { return d.SetString("a\xff.b", "a\xffb") }},
	}
	pathReasons := map[SetStatus]bool{
		SetBadPath:     true,
		SetValueInPath: true,
		SetWildcard:    true,
		SetNoSuchIndex: true,
		SetTooDeep:     true,
		SetMultiple:    true,
		SetUnderArray:  true,
	}
	for _, c := range cases {
		doc := Parse(text)
		before := doc.ToCanonical()
		got := c.set(doc)
		if got != c.want {
			t.Errorf("%q: got %v, want %v", c.path, got, c.want)
		}
		checked := Parse(text).CheckSetPath(c.path)
		if pathReasons[c.want] && checked != c.want {
			t.Errorf("%q: CheckSetPath = %v, want %v", c.path, checked, c.want)
		}
		if !pathReasons[c.want] && checked != SetOk {
			t.Errorf("%q: CheckSetPath = %v, want Ok", c.path, checked)
		}
		if got != SetOk && doc.ToCanonical() != before {
			t.Errorf("%q: wrote something", c.path)
		}
	}
}

// A setter on a path that matches more than one field at any step writes
// nothing and the path checks Multiple, so a write never says Ok where the
// read after it would say Multiple. An index or value selector picks one.
// Same fixture in every runner.
func TestRepeatedPathRefusesASetter(t *testing.T) {
	defer testID(t, "ddp8f")
	text := "port: 1\nport: 2\nsite: a\n\troot: /x\nsite: b\n\troot: /y\nsec:\n\tk: 1\n\tk: 2\n"
	cases := []struct {
		path string
		set  func(d *Document) SetStatus
	}{
		{"port", func(d *Document) SetStatus { return d.SetInt("port", 9) }},
		{"port", func(d *Document) SetStatus { return d.SetString("port", "9") }},
		{"port", func(d *Document) SetStatus { return d.SetLiteral("port", "9") }},
		{"port", func(d *Document) SetStatus { return d.SetIntArray("port", []int64{9}) }},
		{"port", func(d *Document) SetStatus { return d.SetEmpty("port") }},
		{"port", func(d *Document) SetStatus { return d.SetRaw("port", "x", "") }},
		{"port", func(d *Document) SetStatus { return d.SetComment("port", "c") }},
		{"port", func(d *Document) SetStatus { return d.SetIntDefault("port", 9) }},
		{"port", func(d *Document) SetStatus { return d.SetLiteralDefault("port", "9") }},
		{"site.root", func(d *Document) SetStatus { return d.SetString("site.root", "/z") }},
		{"site.new", func(d *Document) SetStatus { return d.SetString("site.new", "v") }},
		{"site.new", func(d *Document) SetStatus { return d.SetStringDefault("site.new", "v") }},
		{"sec.k", func(d *Document) SetStatus { return d.SetInt("sec.k", 9) }},
		{"sec.k.x", func(d *Document) SetStatus { return d.SetInt("sec.k.x", 9) }},
	}
	want := Parse(text).ToCanonical()
	for _, c := range cases {
		doc := Parse(text)
		if got := c.set(doc); got != SetMultiple {
			t.Errorf("%s: the setter gave %v, want Multiple", c.path, got)
		}
		if got := doc.CheckSetPath(c.path); got != SetMultiple {
			t.Errorf("%s: CheckSetPath = %v, want Multiple", c.path, got)
		}
		if got := doc.ToCanonical(); got != want {
			t.Errorf("%s: wrote %q", c.path, got)
		}
	}
	doc := Parse(text)
	if doc.SetInt("port(1)", 9) != SetOk || doc.SetString("site(1).root", "/z") != SetOk || doc.SetString("site(a).root", "/w") != SetOk || doc.SetInt("sec.k(0)", 7) != SetOk {
		t.Fatalf("a setter naming one instance was refused")
	}
	if doc.GetIntOr("port(0)", 0) != 1 || doc.GetIntOr("port(1)", 0) != 9 || doc.GetStringOr("site(b).root", "") != "/z" || doc.GetStringOr("site(a).root", "") != "/w" || doc.GetIntOr("sec.k(0)", 0) != 7 {
		t.Fatalf("wrote the wrong instance: %q", doc.ToCanonical())
	}
	// A remove takes every instance it matches, as a read sees them.
	if n := doc.Remove("port"); n != 2 {
		t.Fatalf("Remove(port) = %d, want 2", n)
	}
	if got := doc.CheckSetPath("port"); got != SetOk {
		t.Fatalf("CheckSetPath(port) after the remove = %v", got)
	}
}

func TestSettersRefuseAValueTheReaderRefuses(t *testing.T) {
	defer testID(t, "dc25v")
	// Each setter is the inverse of its read, so a value with no spelling the
	// reader accepts fails the write and leaves the document alone. Same
	// fixture in every runner.
	doc := Parse("z: 0\n")
	for _, v := range []float64{math.Inf(1), math.Inf(-1), math.NaN()} {
		if doc.SetFloat("f", v) != SetNotFinite || doc.SetFloatDefault("f", v) != SetNotFinite || doc.SetFloatArray("f", []float64{1, v}) != SetNotFinite {
			t.Fatalf("float %v was written, or not as NotFinite", v)
		}
		// A default form on a path that is already there writes nothing, and
		// still refuses what the plain setter would.
		if doc.SetFloatDefault("z", v) != SetNotFinite || doc.SetFloatArrayDefault("z", []float64{1, v}) != SetNotFinite {
			t.Fatalf("float %v passed a default form on a present path", v)
		}
	}
	if v, st := 2.5, Good; doc.SetFloat("f", v) != SetOk || func() bool { g, s := doc.GetFloat("f"); return g != v || s != st }() {
		t.Fatalf("a finite float was refused")
	}
	if doc.SetFloatDefault("z", 2.5) != SetOk || func() bool { g, _ := doc.GetFloat("z"); return g != 0 }() {
		t.Fatalf("a finite float default on a present path was refused or written")
	}
	date := func(y, m, d int) DateTime { return DateTime{HasDate: true, Year: y, Month: m, Day: d} }
	clock := func(h, mi int, sec int, hasSec bool, frac string) DateTime {
		return DateTime{HasTime: true, Hour: h, Minute: mi, HasSeconds: hasSec, Second: sec, Frac: frac}
	}
	offset := func(dt DateTime, min int) DateTime { dt.Zone = &Zone{Kind: ZoneOffset, OffsetMinutes: min}; return dt }
	utc := func(dt DateTime) DateTime { dt.Zone = &Zone{Kind: ZoneUTC}; return dt }
	bad := []DateTime{
		{},                                      // nothing written
		date(2026, 13, 1),                       // month 13
		date(2026, 2, 30),                       // February 30
		date(-1, 1, 1),                          // negative year
		clock(24, 0, 0, false, ""),              // hour 24
		clock(1, 2, 0, false, "5"),              // fraction with no seconds
		clock(1, 2, 3, true, "12345678901"),     // 11 digits
		offset(clock(1, 2, 0, false, ""), 9999), // +166:39
		utc(date(2026, 1, 1)),                   // zone on a date alone
	}
	for _, dt := range bad {
		if doc.SetDateTime("d", dt) != SetBadDateTime || doc.SetDateTimeDefault("d", dt) != SetBadDateTime || doc.SetDateTimeArray("d", []DateTime{date(2026, 1, 1), dt}) != SetBadDateTime {
			t.Fatalf("datetime %q was written, or not as BadDateTime", dt.String())
		}
		if doc.SetDateTimeDefault("z", dt) != SetBadDateTime || doc.SetDateTimeArrayDefault("z", []DateTime{date(2026, 1, 1), dt}) != SetBadDateTime {
			t.Fatalf("datetime %q passed a default form on a present path", dt.String())
		}
	}
	ok := offset(DateTime{HasDate: true, Year: 2026, Month: 1, Day: 2, HasTime: true, Hour: 3, Minute: 4, HasSeconds: true, Second: 5, Frac: "60"}, -90)
	if doc.SetDateTime("d", ok) != SetOk {
		t.Fatalf("a valid datetime was refused")
	}
	if got, st := doc.GetDateTime("d"); st != Good || got.String() != ok.String() {
		t.Fatalf("datetime read back as %q %v", got.String(), st)
	}
	if got := doc.ToCanonical(); got != "z: 0\n\nf: 2.5\n\nd: \"2026-01-02T03:04:05.60-01:30\"\n## SHCL format 3.0\n" {
		t.Fatalf("document after the refusals: %q", got)
	}
}

// A backtick value is raw text the program decodes itself: read as written,
// with its own flag beside Quoted. A setter keeps the backticks when the new
// text can be written that way. Same fixture in every runner.
func TestABacktickValueReadsRawWithItsFlag(t *testing.T) {
	defer testID(t, "ddkg9")
	doc := Parse("c: `#FF8800`\nq: \"x\"\nb: x\na: [`1`, b]\nn: `7`\n")
	if r := doc.ReadString("c"); r.Value != "#FF8800" || !r.Quoted || !r.Backtick {
		t.Fatalf("c: %q %v %v", r.Value, r.Quoted, r.Backtick)
	}
	if r := doc.ReadString("q"); !r.Quoted || r.Backtick {
		t.Fatalf("q: %v %v", r.Quoted, r.Backtick)
	}
	if r := doc.ReadString("b"); r.Quoted || r.Backtick {
		t.Fatalf("b: %v %v", r.Quoted, r.Backtick)
	}
	if r := doc.ReadStringArray("a"); len(r.Value) != 2 || r.Quoted || r.Backtick {
		t.Fatalf("a: %v %v %v", r.Value, r.Quoted, r.Backtick)
	}
	if r := doc.ReadInt("n"); r.Value != 7 || !r.Backtick {
		t.Fatalf("n: %d %v", r.Value, r.Backtick)
	}
	if doc.SetString("c", "#00FF00") != SetOk || !doc.ReadString("c").Backtick {
		t.Fatal("an overwrite lost the backticks")
	}
	if doc.SetString("c", "a`b") != SetOk || doc.ReadString("c").Backtick {
		t.Fatal("a backtick value holding a backtick")
	}
	if got := doc.ToCanonical(); !strings.HasPrefix(got, "c: \"a`b\"\n") {
		t.Fatalf("wrote %q", got)
	}
}

func TestRawBlockLineEndingsNormalizeAndRoundTrip(t *testing.T) {
	defer testID(t, "dbep2")
	// A raw body is the only content kept untrimmed, so it is the only place a
	// trailing CR survives the load - and one written back becomes CRLF, which
	// reads as neither. The whole trailing run comes off instead; a CR inside a
	// line is content and stays. Same fixture in every runner: a golden would be
	// rewritten by any platform's line-ending translation.
	doc := Parse("r:\n\t~~~\n\tone\r\r\n\ta\rb\n\t~~~\n")
	if got := doc.ReadRaw("r").Value; got != "one\na\rb" {
		t.Errorf("raw content: got %q", got)
	}
	canon := doc.ToCanonical()
	if again := Parse(canon).ToCanonical(); again != canon {
		t.Errorf("not a fixpoint: %q vs %q", again, canon)
	}
}

func TestChildrenAndInstancePathsWalkARepeatedKey(t *testing.T) {
	defer testID(t, "dd2mh")
	// gitsby's report: Children() on a repeated key answered nothing, and a
	// walk had to know to index each instance.
	doc := Parse("account: w\n\temail: e@x\n\t\tsshkey: k1\n\temail: f@x\n\t\tsshkey: k2\n")
	if got := strings.Join(doc.Children("account(0).email"), "|"); got != "sshkey|sshkey" {
		t.Errorf("children across instances: got %q", got)
	}
	if got := strings.Join(doc.Children("account.email(1)"), "|"); got != "sshkey" {
		t.Errorf("children of one instance: got %q", got)
	}
	want := "account|account.email(0)|account.email(0).sshkey|account.email(1)|account.email(1).sshkey"
	if got := strings.Join(doc.InstancePaths(), "|"); got != want {
		t.Errorf("instance paths: got %q want %q", got, want)
	}
	if v, st := doc.GetString("account.email(1).sshkey"); st != Good || v != "k2" {
		t.Errorf("read through an instance path: %q %v", v, st)
	}
}

func TestFieldsGiveEachInstanceItsOwnPath(t *testing.T) {
	defer testID(t, "ddqh4")
	// The --json listings: each instance, a repeated one included, gets a
	// path that reads that one, with its name, value and line beside it.
	doc := Parse("shard: 1\n\towner: ann\nshard: 0\n\towner: bob\n\towner: cy\n")
	all := doc.Fields()
	want := []Field{
		{"shard(0)", "shard", "1", 1},
		{"shard(0).owner", "owner", "ann", 2},
		{"shard(1)", "shard", "0", 3},
		{"shard(1).owner(0)", "owner", "bob", 4},
		{"shard(1).owner(1)", "owner", "cy", 5},
	}
	if !reflect.DeepEqual(all, want) {
		t.Fatalf("Fields: got %v", all)
	}
	if got := strings.Join(doc.InstancePaths(), "|"); got != "shard(0)|shard(0).owner|shard(1)|shard(1).owner(0)|shard(1).owner(1)" {
		t.Errorf("InstancePaths: got %q", got)
	}
	for _, f := range all {
		if v, st := doc.GetString(f.Path); st != Good || v != f.Value {
			t.Errorf("%s reads %q %v", f.Path, v, st)
		}
	}
	r := doc.ReadFields("shard(1).owner")
	if r.Status != Good || r.Line != 0 || !reflect.DeepEqual(r.Value, all[3:5]) {
		t.Errorf("ReadFields over two: %v", r)
	}
	r = doc.ReadFields("shard(0)")
	if r.Line != 1 || !reflect.DeepEqual(r.Value, all[0:1]) {
		t.Errorf("ReadFields over one: %v", r)
	}
	// One slot per instance, and a slot that reached two is all empty.
	r = doc.ReadFields("shard(*).owner")
	if !reflect.DeepEqual(r.Value, []Field{all[1], {}}) {
		t.Errorf("ReadFields over slots: %v", r)
	}
	if st := doc.ReadFields("nope").Status; st != NotFound {
		t.Errorf("ReadFields nope: %v", st)
	}
	if st := doc.ReadFields("a..b").Status; st != BadPath {
		t.Errorf("ReadFields a..b: %v", st)
	}
	if r := doc.ReadChildFields(""); !reflect.DeepEqual(r.Value, []Field{all[0], all[2]}) {
		t.Errorf("ReadChildFields top: %v", r)
	}
	if r := doc.ReadChildFields("shard"); !reflect.DeepEqual(r.Value, []Field{all[1], all[3], all[4]}) {
		t.Errorf("ReadChildFields shard: %v", r)
	}
	if r := doc.ReadChildFields("shard(1)"); len(r.Value) != 2 || r.Line != 3 {
		t.Errorf("ReadChildFields shard(1): %v", r)
	}
	if st := doc.ReadChildFields("nope").Status; st != NotFound {
		t.Errorf("ReadChildFields nope: %v", st)
	}
	if st := doc.ReadChildFields("a..b").Status; st != BadPath {
		t.Errorf("ReadChildFields a..b: %v", st)
	}
}

// A bare value SetLiteral stores counts as quoted when a save quotes it, as
// from every other setter, so the flag reads the same after a reload
// (2026110613470310). Same fixture in every runner.
func TestSetLiteralQuotedFlagSurvivesASave(t *testing.T) {
	defer testID(t, "df08m")
	cases := []struct {
		path, text string
		quoted     bool
	}{
		{"a", "10:00", true},
		{"b", "(5)", true},
		{"c", "- 5", true},
		{"d", "1 200", true},
		{"e", "1,2", true},
		{"f", "2026-01-01T10:00", true},
		{"g", "abc", false},
		{"h", "1,200", false},
		{"i", "'x'", true},
	}
	doc := Parse("")
	for _, c := range cases {
		if st := doc.SetLiteral(c.path, c.text); st != SetOk {
			t.Fatalf("SetLiteral %q: %v", c.text, st)
		}
	}
	if st := doc.SetLiteral("j", "[10:00]"); st != SetOk {
		t.Fatalf("SetLiteral [10:00]: %v", st)
	}
	back := Parse(doc.ToCanonical())
	for _, d := range []struct {
		name string
		doc  *Document
	}{{"set", doc}, {"reload", back}} {
		for _, c := range cases {
			if got := d.doc.ReadString(c.path).Quoted; got != c.quoted {
				t.Errorf("%s %q: quoted %v", d.name, c.text, got)
			}
		}
		if !d.doc.ReadStringArray("j").Quoted {
			t.Errorf("%s [10:00]: reads unquoted", d.name)
		}
	}
}

func TestReadSurfaceLineQuotedChildren(t *testing.T) {
	defer testID(t, "daqt0")
	// Line/Quoted on the read result, Line(path), Children(path). Same
	// fixture in every runner (C pins the same answers on shcl_quoted and
	// shcl_line; its read structs stay value+status).
	text := "a: @null\nb: \"@null\"\ncode:\n\thook: 1\n\thook: 2\n\tdone: 3\n"
	doc := Parse(text)
	if doc.ReadString("a").Quoted {
		t.Error("a reads quoted")
	}
	if !doc.ReadString("b").Quoted {
		t.Error("b reads unquoted")
	}
	if doc.ReadString("code").Quoted {
		t.Error("a block reads quoted")
	}
	// An array read of the same node answers the same: a one-element cell has a
	// single scalar element, so the flag means what it does on the scalar read.
	// More than one element, and there is no single element to report.
	if !doc.ReadStringArray("b").Quoted {
		t.Error("a one-element quoted cell reads unquoted as an array")
	}
	if doc.ReadStringArray("a").Quoted {
		t.Error("a one-element bare cell reads quoted as an array")
	}
	if Parse("m: [\"x\", \"y\"]\n").ReadStringArray("m").Quoted {
		t.Error("a two-element cell reports a single element's quoting")
	}
	if doc.ReadString("missing").Quoted {
		t.Error("a missing path reads quoted")
	}
	if got := doc.ReadString("b").Line; got != 2 {
		t.Errorf("b line: got %d, want 2", got)
	}
	if got := doc.Line("code.done"); got != 6 {
		t.Errorf("code.done line: got %d, want 6", got)
	}
	if got := doc.Line("code"); got != 3 {
		t.Errorf("code line: got %d, want 3", got)
	}
	if got := doc.Line("missing"); got != 0 {
		t.Errorf("missing line: got %d, want 0", got)
	}
	// Lines(): the plural - a repeated field cites every instance, wildcard slots keep their index (0 = unresolved), a miss is the empty list.
	if got := doc.Line("code.hook"); got != 0 { // Multiple - the singular's gap
		t.Errorf("code.hook line: got %d, want 0", got)
	}
	if got := doc.Lines("code.hook"); fmt.Sprint(got) != "[4 5]" {
		t.Errorf("code.hook lines: got %v", got)
	}
	if got := doc.Lines("code.done"); fmt.Sprint(got) != "[6]" {
		t.Errorf("code.done lines: got %v", got)
	}
	if got := doc.Lines("a"); fmt.Sprint(got) != "[1]" {
		t.Errorf("a lines: got %v", got)
	}
	if got := doc.Lines("code(*).done"); fmt.Sprint(got) != "[6]" {
		t.Errorf("code(*).done lines: got %v", got)
	}
	if got := doc.Lines("code(*).nope"); fmt.Sprint(got) != "[0]" {
		t.Errorf("code(*).nope lines: got %v", got)
	}
	if got := doc.Lines("missing"); len(got) != 0 {
		t.Errorf("missing lines: got %v", got)
	}
	// One line per instance: line 4 repeats line 2's value, so it merges into that instance and adds no line (2026120409422346).
	md := Parse("account: w\n\temail: A\n\temail: B\n\temail: A\n")
	if c, l := md.Count("account.email"), md.Lines("account.email"); c != 2 || fmt.Sprint(l) != "[2 3]" {
		t.Errorf("merged leaf: count %d, lines %v", c, l)
	}
	if ds := md.Diagnostics(); len(ds) != 2 || ds[1].Line != 4 || ds[1].Code != "H002" {
		t.Errorf("merged leaf: want H001 then H002 on line 4: %v", ds)
	}
	if got := doc.Children("code"); strings.Join(got, ",") != "hook,hook,done" {
		t.Errorf("code children: got %v", got)
	}
	if got := doc.Children(""); strings.Join(got, ",") != "a,b,code" {
		t.Errorf("top children: got %v", got)
	}
	if got := doc.Children("missing"); len(got) != 0 {
		t.Errorf("missing children: got %v", got)
	}
	// AuthoredName(): the author's spelling, unfolded; merged instances keep
	// the first binding's; unresolved or Multiple is empty; writer-built
	// keeps the setter path's spelling.
	d2 := Parse("SYMBOLS: 3\nCode:\n\tx: 1\ncode:\n\ty: 2\n")
	if got := d2.AuthoredName("symbols"); got != "SYMBOLS" {
		t.Errorf("AuthoredName(symbols): got %q", got)
	}
	if got := d2.AuthoredName("code"); got != "Code" {
		t.Errorf("AuthoredName(code): got %q", got)
	}
	if got := d2.AuthoredName("missing"); got != "" {
		t.Errorf("AuthoredName(missing): got %q", got)
	}
	if d2.SetInt("NewTop.n", 1) != SetOk {
		t.Errorf("SetInt NewTop.n failed")
	}
	if got := d2.AuthoredName("newtop"); got != "NewTop" {
		t.Errorf("AuthoredName(newtop): got %q", got)
	}
	// Escapes ARE resolved on a name, so both spellings of the path find the
	// same node - while AuthoredName still hands back the source spelling,
	// which is the one thing it is for. Same fixture in every runner.
	d3 := Parse("\"Ab◉TAB◉Cd\": 2\n")
	if got := d3.AuthoredName("\"ab\tcd\""); got != "Ab◉TAB◉Cd" {
		t.Errorf("AuthoredName via the literal spelling: got %q", got)
	}
	if got := d3.ReadInt("\"ab\tcd\"").Value; got != 2 {
		t.Errorf("read via the literal spelling: got %d", got)
	}
	// Canonical output folds the case, as it always has, and escapes the tab.
	if got := d3.ToCanonical(); got != "\"ab◉TAB◉cd\": 2\n## SHCL format 3.0\n" {
		t.Errorf("canonical name spelling: got %q", got)
	}
	if got := d3.AuthoredName("\"ab◉tab◉cd\""); got != "Ab◉TAB◉Cd" {
		t.Errorf("AuthoredName escaped: got %q", got)
	}
}

func TestFileTierLoadSave(t *testing.T) {
	defer testID(t, "dbcww")
	// LoadFile/SaveFile: the status separates absent / unreadable / parsed
	// with errors / clean, and a save round-trips through the atomic write.
	// Same fixture in every runner.
	dir := t.TempDir()
	f := dir + "/t.shcl"

	if _, st := LoadFile(f); st != FileNotFound {
		t.Errorf("missing file: got status %v", st)
	}
	if _, st := LoadFile(dir); st != FileUnreadable { // a directory is not readable
		t.Errorf("directory: got status %v", st)
	}
	// Bad encoding is unreadable too: the parser assumes well-formed text, so a
	// binary file loading clean would read back mangled and a later save would
	// write the mangled version over the original.
	if err := os.WriteFile(f, []byte("a: 1\nb: \xff\xfe bad\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if d, st := LoadFile(f); st != FileUnreadable || d.ToCanonical() != withStamp("") {
		t.Errorf("bad encoding: got status %v canonical %q", st, d.ToCanonical())
	}

	if err := os.WriteFile(f, []byte("a: 1\n: broken\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	doc, st := LoadFile(f)
	if st != FileHadErrors {
		t.Errorf("broken file: got status %v", st)
	}
	if v, vst := doc.GetInt("a"); vst != Good || v != 1 {
		t.Errorf("broken file read: got %v %v", v, vst)
	}

	if err := os.WriteFile(f, []byte("a: 1\nb: x\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	doc, st = LoadFile(f)
	if st != FileClean {
		t.Errorf("clean file: got status %v", st)
	}
	// ReadFile is the load's read half on its own: the exact bytes, or the
	// status. The cap counts bytes, and a file exactly at it passes. Same
	// fixture in every runner.
	if text, rst := ReadFile(f, 0); rst != FileClean || text != "a: 1\nb: x\n" {
		t.Errorf("ReadFile: got %v %q", rst, text)
	}
	if text, rst := ReadFile(f, 10); rst != FileClean || text != "a: 1\nb: x\n" {
		t.Errorf("ReadFile at the cap: got %v %q", rst, text)
	}
	if text, rst := ReadFile(f, 9); rst != FileUnreadable || text != "" {
		t.Errorf("ReadFile past the cap: got %v %q", rst, text)
	}
	if _, rst := ReadFile(dir+"/none.shcl", 0); rst != FileNotFound {
		t.Errorf("ReadFile missing: got %v", rst)
	}
	if doc.SetInt("c", 3) != SetOk {
		t.Fatal("SetInt failed")
	}
	if err := doc.SaveFile(f); err != nil {
		t.Fatal(err)
	}
	back, st := LoadFile(f)
	if st != FileClean {
		t.Errorf("saved file: got status %v", st)
	}
	if back.ToCanonical() != doc.ToCanonical() {
		t.Errorf("save round-trip mismatch")
	}

	// Creating a file and overwriting one are two different code paths in the
	// write - the create picks its own mode, the overwrite copies the target's,
	// and the publish step differs by platform (windows goes through
	// ReplaceFile, with a rename fallback). Both run everywhere: an overwrite
	// used to throw outright on windows in the python binding, which no
	// POSIX-only fixture could ever have caught. Same fixture in every runner.
	fresh := dir + "/fresh.shcl"
	fdoc := Parse("a: 1\n")
	for _, pass := range []string{"new", "overwritten"} {
		if serr := fdoc.SaveFile(fresh); serr != nil {
			t.Fatalf("%s file: %v", pass, serr)
		}
		fback, fst := LoadFile(fresh)
		if fst != FileClean || fback.ToCanonical() != withStamp("a: 1\n") {
			t.Errorf("%s file did not round-trip: status %v", pass, fst)
		}
	}

	// A new file ends up where an ordinary create puts one - 0666 narrowed by the
	// umask - and an existing one keeps the mode it had. Neither is visible on
	// stdout, so no corpus case can see either, and neither is a windows
	// concept, so the mode half is POSIX-only.
	if runtime.GOOS != "windows" {
		modeOf := func(p string) os.FileMode {
			st, serr := os.Stat(p)
			if serr != nil {
				t.Fatal(serr)
			}
			return st.Mode().Perm()
		}
		probe := dir + "/probe"
		h, cerr := os.Create(probe)
		if cerr != nil {
			t.Fatal(cerr)
		}
		if cerr := h.Close(); cerr != nil {
			t.Fatal(cerr)
		}
		born := dir + "/born.shcl"
		if serr := fdoc.SaveFile(born); serr != nil {
			t.Fatal(serr)
		}
		if modeOf(born) != modeOf(probe) {
			t.Errorf("new file: got mode %v, want %v", modeOf(born), modeOf(probe))
		}
		if cerr := os.Chmod(born, 0o640); cerr != nil {
			t.Fatal(cerr)
		}
		if serr := fdoc.SaveFile(born); serr != nil {
			t.Fatal(serr)
		}
		if modeOf(born) != 0o640 {
			t.Errorf("existing file: got mode %v, want -rw-r-----", modeOf(born))
		}
		// setuid and setgid come over too: applying the mode before the data
		// lets the kernel clear them on the write.
		idOf := func(p string) os.FileMode {
			st, serr := os.Stat(p)
			if serr != nil {
				t.Fatal(serr)
			}
			return st.Mode() & (os.ModePerm | os.ModeSetuid | os.ModeSetgid)
		}
		wantID := os.FileMode(0o750) | os.ModeSetuid | os.ModeSetgid
		// BSD gives a new file the directory's group, and refuses setgid on a
		// file whose group the caller is not in. Its own group fixes both.
		_ = os.Chown(born, -1, os.Getegid())
		if cerr := os.Chmod(born, wantID); cerr == nil && idOf(born) == wantID {
			if serr := fdoc.SaveFile(born); serr != nil {
				t.Fatal(serr)
			}
			if idOf(born) != wantID {
				t.Errorf("save dropped a set-id bit: got %v, want %v", idOf(born), wantID)
			}
		} else {
			// Setgid is cleared when the file's group is not one of the caller's,
			// which happens on ordinary boxes. The skip was silent, so this
			// fixture passed wherever it fired.
			t.Logf("skipping the set-id fixture (mode came back %v, want %v)", idOf(born), wantID)
		}
	}
}

func TestSaveFileErrorWrapsTheCause(t *testing.T) {
	defer testID(t, "dd522")
	// A caller tells a missing directory from a full disk with errors.Is, not
	// by matching the message, so the save wraps the i/o error.
	err := Parse("a: 1\n").SaveFile(filepath.Join(t.TempDir(), "missing", "t.shcl"))
	if err == nil {
		t.Fatal("save into a missing directory succeeded")
	}
	if !errors.Is(err, fs.ErrNotExist) {
		t.Errorf("error does not wrap fs.ErrNotExist: %v", err)
	}
}

// Every reason a write gives, in the order every binding numbers them. The
// other three print the same names. Same fixture in every runner.
func TestWriteStatusValuesInOrder(t *testing.T) {
	defer testID(t, "ddqft")
	all := []WriteStatus{
		WriteOk,
		WriteNotFound,
		WriteUnreadable,
		WritePermissionDenied,
		WriteDiskFull,
		WriteReadOnly,
		WriteIsDirectory,
		WriteNotRegular,
		WriteOther,
	}
	names := []string{"Ok", "NotFound", "Unreadable", "PermissionDenied", "DiskFull", "ReadOnly", "IsDirectory", "NotRegular", "Other"}
	for i, s := range all {
		if int(s) != i || s.String() != names[i] {
			t.Errorf("%d: %d %q, want %q", i, int(s), s.String(), names[i])
		}
	}
}

// writeStatusIn is the reason inside a failed write's error, or WriteOk.
func writeStatusIn(t *testing.T, err error) WriteStatus {
	t.Helper()
	if err == nil {
		return WriteOk
	}
	var we *WriteError
	if !errors.As(err, &we) {
		t.Fatalf("not a *WriteError: %T %v", err, err)
	}
	return we.Status
}

// A failed write says why as a value, beside the message it always had: from
// WriteFileAtomic, a save, WriteBackup and UpgradeFile. A full disk and a
// read-only filesystem can't be made here without root; TestWriteStatusOf
// maps those. Same fixture in every runner.
func TestWriteStatusNamesEachFailure(t *testing.T) {
	defer testID(t, "ddqfv")
	dir := t.TempDir()
	if err := os.Mkdir(filepath.Join(dir, "sub"), 0o755); err != nil {
		t.Fatal(err)
	}
	at := func(name string) string { return filepath.Join(dir, name) }
	check := func(what string, err error, want WriteStatus) {
		t.Helper()
		if got := writeStatusIn(t, err); got != want {
			t.Errorf("%s: %v (%v), want %v", what, got, err, want)
		}
	}
	doc := Parse("a: 1\n")
	check("a plain write", WriteFileAtomic(at("ok.shcl"), "a: 1\n"), WriteOk)
	missing := at("nope/t.shcl")
	err := WriteFileAtomic(missing, "a: 1\n")
	check("into a missing folder", err, WriteNotFound)
	if err == nil || !strings.HasPrefix(err.Error(), missing) || !errors.Is(err, fs.ErrNotExist) {
		t.Errorf("into a missing folder: %v", err)
	}
	check("save into a missing folder", doc.SaveFile(missing), WriteNotFound)
	check("lossy save into a missing folder", doc.SaveFileLossy(missing), WriteNotFound)
	kd, kerr := ParseKeepLines("a: 1\n", Standard)
	if kerr != nil {
		t.Fatal(kerr)
	}
	_, err = kd.SaveFileKeepLines(missing)
	check("kept save into a missing folder", err, WriteNotFound)
	// Part of the path is a file: the folder isn't there either.
	check("under a file", WriteFileAtomic(at("ok.shcl/t.shcl"), "a: 1\n"), WriteNotFound)
	check("over a directory", WriteFileAtomic(at("sub"), "a: 1\n"), WriteIsDirectory)
	check("through a trailing separator", WriteFileAtomic(at("ok.shcl")+"/", "a: 1\n"), WriteIsDirectory)
	_, err = UpgradeFile(at("sub"), "", true)
	check("upgrade of a directory", err, WriteIsDirectory)
	if err := os.WriteFile(at("bin.shcl"), []byte("a: \xff\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	_, err = UpgradeFile(at("bin.shcl"), "", true)
	check("upgrade of a file that is not UTF-8", err, WriteUnreadable)
	if err == nil || !strings.Contains(err.Error(), "UTF-8") {
		t.Errorf("upgrade of a file that is not UTF-8: %v", err)
	}
	if runtime.GOOS == "windows" {
		return
	}
	fifo := at("p.shcl")
	if err := exec.Command("mkfifo", fifo).Run(); err != nil {
		t.Fatal(err)
	}
	check("over a FIFO", WriteFileAtomic(fifo, "a: 1\n"), WriteNotRegular)
	_, err = UpgradeFile(fifo, "", true)
	check("upgrade of a FIFO", err, WriteNotRegular)
	// root writes anyway, so the rows wait for a probe that is refused.
	shut := at("shut")
	if err := os.Mkdir(shut, 0o755); err != nil {
		t.Fatal(err)
	}
	v2 := filepath.Join(shut, "v2.shcl")
	if err := os.WriteFile(v2, []byte("x: a,b\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(shut, 0o500); err != nil {
		t.Fatal(err)
	}
	defer os.Chmod(shut, 0o700)
	if os.WriteFile(filepath.Join(shut, "probe"), nil, 0o644) == nil {
		return
	}
	check("into a shut folder", WriteFileAtomic(filepath.Join(shut, "t.shcl"), "a: 1\n"), WritePermissionDenied)
	_, err = WriteBackup(v2, "x: a,b\n", 2)
	check("backup into a shut folder", err, WritePermissionDenied)
	_, err = UpgradeFile(v2, "2.0", true)
	check("upgrade in a shut folder", err, WritePermissionDenied)
	// A file it may not read says so, not that it isn't UTF-8
	// (2026101514324707).
	locked := at("locked.shcl")
	if err := os.WriteFile(locked, []byte("a: 1\nb 2\n"), 0o000); err != nil {
		t.Fatal(err)
	}
	_, err = UpgradeFile(locked, "", true)
	check("upgrade of a file it may not read", err, WritePermissionDenied)
	if err == nil || strings.Contains(err.Error(), "UTF-8") || !errors.Is(err, fs.ErrPermission) {
		t.Errorf("upgrade of a file it may not read: %v", err)
	}
}

// The table from an OS error to a write's reason. Most rows can't be made to
// happen on a test box: a full disk, a read-only mount, a file held open.
func TestWriteStatusOf(t *testing.T) {
	defer testID(t, "ddqfw")
	rows := []struct {
		err  error
		want WriteStatus
	}{
		{fs.ErrNotExist, WriteNotFound},
		{fs.ErrPermission, WritePermissionDenied},
		{fs.ErrExist, WriteOther},
		{errors.New("x"), WriteOther},
		{&WriteError{Status: WriteIsDirectory, Err: errors.New("x")}, WriteIsDirectory},
	}
	if runtime.GOOS != "windows" {
		rows = append(rows, []struct {
			err  error
			want WriteStatus
		}{
			{syscall.EPERM, WritePermissionDenied},
			{syscall.ENOENT, WriteNotFound},
			{syscall.EIO, WriteOther},
			{syscall.EACCES, WritePermissionDenied},
			{syscall.ENOTDIR, WriteNotFound},
			{syscall.EISDIR, WriteIsDirectory},
			{syscall.ENOSPC, WriteDiskFull},
			{syscall.EROFS, WriteReadOnly},
			{syscall.EDQUOT, WriteDiskFull},
			{&fs.PathError{Op: "open", Path: "x", Err: syscall.ENOSPC}, WriteDiskFull},
		}...)
	} else {
		for _, r := range []struct {
			code uintptr
			want WriteStatus
		}{
			{2, WriteNotFound}, {3, WriteNotFound}, {15, WriteNotFound}, {53, WriteNotFound}, {67, WriteNotFound}, {267, WriteNotFound},
			{5, WritePermissionDenied}, {32, WritePermissionDenied}, {33, WritePermissionDenied}, {1224, WritePermissionDenied},
			{39, WriteDiskFull}, {112, WriteDiskFull}, {1295, WriteDiskFull},
			{19, WriteReadOnly}, {1117, WriteOther},
		} {
			rows = append(rows, struct {
				err  error
				want WriteStatus
			}{syscall.Errno(r.code), r.want})
		}
	}
	for _, r := range rows {
		if got := writeStatusOf(r.err); got != r.want {
			t.Errorf("%v: %v, want %v", r.err, got, r.want)
		}
	}
}

// FILE: and the system's own message, as the other three say it. The path
// and link errors named the call and the temp file again (2026100719122102),
// so the errors here carry a windows path on every platform.
func TestWriteFailureNamesNoTempFile(t *testing.T) {
	defer testID(t, "ddwn4")
	target := filepath.Join(t.TempDir(), "reason.shcl")
	tmp := `C:\Users\x\.reason.shcl.tmp1.0`
	oldCreate, oldPublish := createTemp, publishFile
	defer func() { createTemp, publishFile = oldCreate, oldPublish }()
	createTemp = func(_, _ string, _ os.FileMode) (*os.File, error) {
		return nil, &fs.PathError{Op: "open", Path: tmp, Err: fs.ErrPermission}
	}
	err := WriteFileAtomic(target, "a: 1\n")
	if want := target + ": can't create a temporary file: " + fs.ErrPermission.Error(); err == nil || err.Error() != want || !errors.Is(err, fs.ErrPermission) {
		t.Errorf("a failed temp file says %v, want %q", err, want)
	}
	createTemp = oldCreate
	if err := WriteFileAtomic(target, "a: 1\n"); err != nil {
		t.Fatal(err)
	}
	publishFile = func(string, string) error {
		return &os.LinkError{Op: "rename", Old: tmp, New: `C:\Users\x\reason.shcl`, Err: fs.ErrPermission}
	}
	err = WriteFileAtomic(target, "a: 2\n")
	if want := target + ": " + fs.ErrPermission.Error(); err == nil || err.Error() != want || !errors.Is(err, fs.ErrPermission) {
		t.Errorf("a failed publish says %v, want %q", err, want)
	}
}

func TestReadFileAtTheLargestCap(t *testing.T) {
	defer testID(t, "dbxk9")
	// A cap given as the type maximum used to overflow the over-cap probe and
	// read nothing. Same fixture in every runner.
	f := filepath.Join(t.TempDir(), "t.shcl")
	if err := os.WriteFile(f, []byte("a: 1\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if text, st := ReadFile(f, math.MaxInt); st != FileClean || text != "a: 1\n" {
		t.Errorf("ReadFile at the largest cap: got %v %q", st, text)
	}
}

func TestSetRawKeepsASharedIndentAndTrimsTheInfo(t *testing.T) {
	defer testID(t, "dbxka")
	// The body's shared indent survives a reload (the closing fence's indent is
	// what comes off), the info-string is stored as a fence line reads it
	// back, and an info with a line break or a `#` has no spelling and fails
	// the write. Same fixture in every runner.
	doc := New()
	if doc.SetRaw("q", "  a\n  b", " sql ") != SetOk {
		t.Fatal("SetRaw failed")
	}
	back := Parse(doc.ToCanonical())
	if v, st := back.GetRaw("q"); st != Good || v != "  a\n  b" {
		t.Errorf("shared indent: got %q %v", v, st)
	}
	if info := back.ReadRawInfo("q").Value; info != "sql" {
		t.Errorf("info: got %q, want sql", info)
	}
	if doc.SetRaw("q", "x", "a\nb") == SetOk {
		t.Error("info with a newline was accepted")
	}
	// A trailing CR is a blank and comes off, as the load takes it; one
	// mid-info is content.
	if doc.SetRaw("q", "x", "ab\r") != SetOk {
		t.Fatal("info ending in a carriage return was refused")
	}
	if info := Parse(doc.ToCanonical()).ReadRawInfo("q").Value; info != "ab" {
		t.Errorf("trailing CR info: got %q, want ab", info)
	}
	if doc.SetRaw("q", "x", "a\rb") != SetOk {
		t.Fatal("info with a mid-string carriage return was refused")
	}
	if info := Parse(doc.ToCanonical()).ReadRawInfo("q").Value; info != "a\rb" {
		t.Errorf("mid-string CR info: got %q", info)
	}
	if doc.SetRaw("q", "x", "a # b") == SetOk {
		t.Error("info with a spaced # was accepted")
	}
	// An info string has no quoting of its own: quotes are characters in it,
	// so they hide nothing, and a `#` glued to the label opens a comment too.
	if doc.SetRaw("q", "x", "\"a # b\"") == SetOk {
		t.Error("info with a quoted # was accepted")
	}
	if doc.SetRaw("q", "x", "c#") == SetOk {
		t.Error("info with a glued # was accepted")
	}
	// A body line ending in CR has no fence spelling: the load takes the whole
	// trailing CR run off every line, so it is refused rather than lost. A CR
	// mid-line is content and still round-trips.
	if doc.SetRaw("q", "a\r\nb", "") == SetOk {
		t.Error("body with a line-ending carriage return was accepted")
	}
	if doc.SetRaw("q", "\r", "") == SetOk {
		t.Error("body of one carriage return was accepted")
	}
	if doc.SetRaw("q", "a\rb", "") != SetOk {
		t.Fatal("body with a mid-line carriage return was refused")
	}
	back = Parse(doc.ToCanonical())
	if v, st := back.GetRaw("q"); st != Good || v != "a\rb" {
		t.Errorf("mid-line CR: got %q %v", v, st)
	}
}

func TestSaveCreatesTheFileBehindADanglingSymlink(t *testing.T) {
	defer testID(t, "dbxkb")
	// A link to a file that is not there yet is written through like any other
	// link: the file appears where the link points and the link stays a link.
	// Same fixture in every POSIX runner.
	if runtime.GOOS == "windows" {
		t.Skip("POSIX symlink fixture")
	}
	dir := t.TempDir()
	if err := os.Mkdir(filepath.Join(dir, "real"), 0o755); err != nil {
		t.Fatal(err)
	}
	link := filepath.Join(dir, "c.shcl")
	if err := os.Symlink("real/c.shcl", link); err != nil {
		t.Fatal(err)
	}
	if err := Parse("a: 1\n").SaveFile(link); err != nil {
		t.Fatal(err)
	}
	if st, err := os.Lstat(link); err != nil || st.Mode()&os.ModeSymlink == 0 {
		t.Errorf("link was replaced: %v %v", st, err)
	}
	if got, err := os.ReadFile(filepath.Join(dir, "real", "c.shcl")); err != nil || string(got) != withStamp("a: 1\n") {
		t.Errorf("file behind the link: got %q %v", got, err)
	}
}

func TestSaveReportsASymlinkCycleInsteadOfReplacingIt(t *testing.T) {
	defer testID(t, "dbzra")
	// Two links pointing at each other resolve to nothing, so the save fails
	// and says why. It must not "fix" the cycle by dropping a regular file over
	// one of the links. Same fixture in every POSIX runner.
	if runtime.GOOS == "windows" {
		t.Skip("POSIX symlink fixture")
	}
	dir := t.TempDir()
	a, b := filepath.Join(dir, "a.shcl"), filepath.Join(dir, "b.shcl")
	if err := os.Symlink("b.shcl", a); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink("a.shcl", b); err != nil {
		t.Fatal(err)
	}
	if err := Parse("a: 1\n").SaveFile(a); err == nil {
		t.Error("a symlink cycle saved without an error")
	}
	for _, link := range []string{a, b} {
		if st, err := os.Lstat(link); err != nil || st.Mode()&os.ModeSymlink == 0 {
			t.Errorf("a symlink cycle was replaced by a regular file: %v %v", st, err)
		}
	}
}

func TestTokenizeValueTakesANegativeOffsetAsZero(t *testing.T) {
	defer testID(t, "dcvdb")
	// The reference's offset is unsigned, so a negative one has nothing else
	// it can mean. Go panicked inside skipWsp and Python read it as an offset
	// from the end (20260918b item 31). Same fixture in the Python runner.
	var a, b Tokens
	TokenizeValue("x, 'y' # c", -3, RulesCurrent, &a)
	TokenizeValue("x, 'y' # c", 0, RulesCurrent, &b)
	if !reflect.DeepEqual(a.Elements, b.Elements) || a.Value != b.Value || a.Comment != b.Comment {
		t.Errorf("negative offset: %+v, from zero: %+v", a, b)
	}
}

func TestABadUTF8ByteKeepsItsClosingQuote(t *testing.T) {
	defer testID(t, "ddj0v")
	// A stray continuation byte or a cut-short sequence stepped over the
	// closing quote, so the line was E017 (2026100511212359). The value comes
	// back with the byte in it. Same fixture in the C runner.
	values := []string{"a b \x80 c", "\x80", "a\x80 b", "a b \xff c", "x\xe9", "\xf0\x9f\x98", "\xc3", "é"}
	for _, v := range values {
		for _, q := range []string{`"`, "'"} {
			d := Parse("v: " + q + v + q + "\n")
			for _, g := range d.Diagnostics() {
				t.Errorf("%q: %s %s", v, g.Code, g.Message)
			}
			if got, st := d.GetString("v"); st != Good || got != v {
				t.Errorf("%q quoted with %s: got %q, %v", v, q, got, st)
			}
		}
	}
	// A cut-short sequence ending the line must not step past its end.
	for _, v := range []string{"x\xf0", "x\xe9\x80", "\xdf"} {
		d := Parse("v: " + v)
		if got, st := d.GetString("v"); st != Good || got != v {
			t.Errorf("bare %q at the end: got %q, %v", v, got, st)
		}
	}
}

func TestMergeOntoItselfLeavesItAlone(t *testing.T) {
	defer testID(t, "dcvcg")
	// A document merged onto itself is left as it is (20260918b item 19). The
	// walk read over while it wrote d, so Go doubled a retained line, Python
	// grew without end and C ran out of memory. Every corpus input, and the
	// three lines that showed it. Same fixture in every runner.
	texts := []string{"# c\na: 1\nbad line\n"}
	for _, c := range loadCases(t) {
		texts = append(texts, c.input)
	}
	for _, text := range texts {
		d := Parse(text)
		before := d.ToCanonical()
		d.Merge(d)
		if got := d.ToCanonical(); got != before {
			t.Errorf("merge onto itself changed the document:\n%q\nbecame\n%q", before, got)
		}
	}
}

func TestSaveReplacesOnlyARegularFile(t *testing.T) {
	defer testID(t, "dcvak")
	// Save outcomes in design.md, the rows the CLI's own check hides. A FIFO
	// was swapped for a regular file at exit 0, a link whose text names a
	// directory made a file of that name, and Go cleaned `lnk/..` as text where
	// the kernel follows lnk first. Same fixture in every POSIX runner.
	if runtime.GOOS == "windows" {
		t.Skip("POSIX FIFO and symlink fixture")
	}
	dir := t.TempDir()
	for _, d := range []string{"real/sub", "top"} {
		if err := os.MkdirAll(filepath.Join(dir, d), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	doc := Parse("a: 1\n")
	fifo := filepath.Join(dir, "p.shcl")
	if err := exec.Command("mkfifo", fifo).Run(); err != nil {
		t.Fatal(err)
	}
	if err := doc.SaveFile(fifo); err == nil {
		t.Error("a FIFO saved without an error")
	}
	if st, err := os.Lstat(fifo); err != nil || st.Mode()&os.ModeNamedPipe == 0 {
		t.Errorf("a FIFO was replaced by a regular file: %v %v", st, err)
	}
	ldir := filepath.Join(dir, "l.shcl")
	if err := os.Symlink("d/", ldir); err != nil {
		t.Fatal(err)
	}
	if err := doc.SaveFile(ldir); err == nil {
		t.Error("a link naming a directory saved without an error")
	}
	if _, err := os.Lstat(filepath.Join(dir, "d")); err == nil {
		t.Error("a link naming a directory made a file")
	}
	if err := os.Symlink("../real/sub", filepath.Join(dir, "top", "lnkdir")); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink("../x.shcl", filepath.Join(dir, "real", "sub", "f.shcl")); err != nil {
		t.Fatal(err)
	}
	if err := doc.SaveFile(filepath.Join(dir, "top", "lnkdir", "f.shcl")); err != nil {
		t.Fatal(err)
	}
	if got, err := os.ReadFile(filepath.Join(dir, "real", "x.shcl")); err != nil || string(got) != withStamp("a: 1\n") {
		t.Errorf("file behind lnk/..: got %q %v", got, err)
	}
	if _, err := os.Lstat(filepath.Join(dir, "top", "x.shcl")); err == nil {
		t.Error("lnk/.. was cleaned as text")
	}
}

func TestSaveRewritesAReadOnlyFile(t *testing.T) {
	defer testID(t, "dbxkc")
	// A read-only target is rewritten, as it is on POSIX, and comes back
	// read-only; no temp file is left behind. Same fixture in every runner.
	if runtime.GOOS != "windows" {
		t.Skip("windows read-only attribute fixture")
	}
	dir := t.TempDir()
	f := filepath.Join(dir, "ro.shcl")
	if err := os.WriteFile(f, []byte("a: 1\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(f, 0o444); err != nil {
		t.Fatal(err)
	}
	// A parse never read the file there, so the save forces.
	if _, err := Parse("a: 2\n").SaveFileWith(f, SaveOptions{Force: true}); err != nil {
		t.Fatal(err)
	}
	if got, err := os.ReadFile(f); err != nil || string(got) != withStamp("a: 2\n") {
		t.Errorf("read-only file: got %q %v", got, err)
	}
	if st, err := os.Stat(f); err != nil || st.Mode().Perm()&0o200 != 0 {
		t.Errorf("read-only attribute did not come back: %v %v", st, err)
	}
	if left, err := os.ReadDir(dir); err != nil || len(left) != 1 {
		t.Errorf("temp file left behind: %d entries %v", len(left), err)
	}
	if err := os.Chmod(f, 0o666); err != nil {
		t.Fatal(err)
	}
}

// A path that names a directory - it ends in a separator, or its last component
// is `.` or `..` - is not a document. A path cleanup drops the trailing
// separator first, so a save through `f/.` used to rewrite `f`. Same fixture in
// every runner.
func TestSaveRefusesADirectoryShapedPath(t *testing.T) {
	defer testID(t, "dc42k")
	dir := t.TempDir()
	f := filepath.Join(dir, "f.shcl")
	if err := os.WriteFile(f, []byte("a: 1\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	doc, _ := LoadFile(f)
	doc.SetInt("a", 2)
	// Is a directory, before the changed and create checks, which read such a
	// path as a change or as a file there (2026110613470308).
	for _, suffix := range []string{"/", "/.", "/.."} {
		for _, opts := range []SaveOptions{{}, {Create: true}} {
			var we *WriteError
			if _, err := doc.SaveFileWith(f+suffix, opts); !errors.As(err, &we) || we.Status != WriteIsDirectory {
				t.Errorf("save through %q, %+v: %v", f+suffix, opts, err)
			}
		}
	}
	if got, err := os.ReadFile(f); err != nil || string(got) != "a: 1\n" {
		t.Errorf("a refused save changed the file: %q %v", got, err)
	}
	// A folder at the path, made after the load.
	g := filepath.Join(dir, "g.shcl")
	gone, _ := LoadFile(g)
	if err := os.Mkdir(g, 0o755); err != nil {
		t.Fatal(err)
	}
	var we *WriteError
	if err := gone.SaveFile(g); !errors.As(err, &we) || we.Status != WriteIsDirectory {
		t.Errorf("save over a folder: %v", err)
	}
	if err := os.Remove(g); err != nil {
		t.Fatal(err)
	}
	if err := doc.SaveFile(f); err != nil {
		t.Fatal(err)
	}
}

// A Go string can hold any bytes; a document is UTF-8. Text that is not valid
// UTF-8 fails the write rather than storing a replacement character per bad
// byte and reporting success. Go-only: the other three cannot hold such a
// string in the first place.
// Both halves of a path can contain a line break and write it \n: a name through
// the name escaper, a selector value through the value emitter. The selector
// was refused while elements were stored in their source spelling and the
// emitter had nothing to escape with. Same fixture in every runner.
func TestALineBreakInAPathWritesAndReadsBack(t *testing.T) {
	defer testID(t, "dcb7w")
	doc := Parse("z: 0\n")
	if doc.SetInt("x(\"p\nq\").c", 1) != SetOk || doc.SetInt("\"a\nb\".c", 1) != SetOk {
		t.Fatal("a line break in a path was refused")
	}
	text := doc.ToCanonical()
	back := Parse(text)
	if back.ErrorCount() != 0 {
		t.Errorf("the reload has %d error(s):\n%s", back.ErrorCount(), text)
	}
	if got := back.ToCanonical(); got != text {
		t.Errorf("not a fixpoint:\n%s", text)
	}
	for _, p := range []string{"x(\"p◉NEWLINE◉q\").c", "\"a◉NEWLINE◉b\".c", "\"a\nb\".c"} {
		if r := back.ReadInt(p); r.Value != 1 {
			t.Errorf("read %q got %d", p, r.Value)
		}
	}
}

func TestSetStringRefusesInvalidUTF8(t *testing.T) {
	defer testID(t, "dc42m")
	d := Parse("a: 1\n")
	bad := string([]byte{0x61, 0xff, 0x62})
	if got := d.SetString("k", bad); got != SetNotUtf8 {
		t.Errorf("SetString on text that is not UTF-8 gave %v", got)
	}
	if got := d.SetStringArray("k", []string{"ok", bad}); got != SetNotUtf8 {
		t.Errorf("SetStringArray on an element that is not UTF-8 gave %v", got)
	}
	// Every other way text reaches the page. Each used to save and then fail
	// the next load of the whole file. Text in a path is the path's fault.
	for name, c := range map[string]struct {
		want SetStatus
		set  func() SetStatus
	}{
		"SetRaw content":    {SetNotUtf8, func() SetStatus { return d.SetRaw("k", bad, "") }},
		"SetRaw info":       {SetNotUtf8, func() SetStatus { return d.SetRaw("k", "x", bad) }},
		"SetRawDefault":     {SetNotUtf8, func() SetStatus { return d.SetRawDefault("k", bad, "") }},
		"SetComment":        {SetNotUtf8, func() SetStatus { return d.SetComment("a", bad) }},
		"SetLiteral bare":   {SetNotUtf8, func() SetStatus { return d.SetLiteral("k", bad) }},
		"SetLiteral quoted": {SetNotUtf8, func() SetStatus { return d.SetLiteral("k", `"`+bad+`"`) }},
		"SetLiteralDefault": {SetNotUtf8, func() SetStatus { return d.SetLiteralDefault("k", bad) }},
		"SetStringDefault":  {SetNotUtf8, func() SetStatus { return d.SetStringDefault("k", bad) }},
		"a name":            {SetBadPath, func() SetStatus { return d.SetInt(bad, 1) }},
		"a quoted name":     {SetBadPath, func() SetStatus { return d.SetInt(`"`+bad+`"`, 1) }},
		"a selector":        {SetBadPath, func() SetStatus { return d.SetInt("s("+bad+").x", 1) }},
	} {
		if got := c.set(); got != c.want {
			t.Errorf("%s on text that is not UTF-8 gave %v, want %v", name, got, c.want)
		}
	}
	if d.ToCanonical() != withStamp("a: 1\n") {
		t.Errorf("a refused write changed the document: %q", d.ToCanonical())
	}
	if d.SetString("k", "fine") != SetOk {
		t.Error("SetString refused valid text")
	}
}

// A written value with both quote kinds is stored the way its own reload
// stores it, so Instances and a read's raw text agree across a save. The
// emitter escapes the double quotes; the writer used to keep them bare. Same
// fixture in every runner.
func TestWrittenSpellingMatchesItsReload(t *testing.T) {
	defer testID(t, "dc41g")
	d := Parse("x: 1\n")
	if d.SetString("k", "q\"q'") != SetOk {
		t.Fatal("set_string refused")
	}
	back := Parse(d.ToCanonical())
	if got, want := strings.Join(back.Instances("k"), "|"), strings.Join(d.Instances("k"), "|"); got != want {
		t.Errorf("instances after a reload %q, written %q", got, want)
	}
	if got := d.GetStringOr("k", ""); got != "q\"q'" {
		t.Errorf("read back %q", got)
	}
}

// The name index used to be rebuilt by walking the arena, which still holds every node a set-and-remove cycle ever made - so the first read after a merge grew with the number of edits, not with the document. Same fixture in every runner.
// Two documents with the same arena: one churned by leaves, one by subtrees. A removed leaf leaves its parent's list, so neither walk indexes it; a removed subtree keeps its own list, and the old walk indexed every dead child. Three children a subtree, so the dead children the old walk indexed outnumber the dead nodes it only stepped over, which Python pays for the most. A sound rebuild walks from the root and fills a chain array sized by the arena, the same work on both, so the ratio sits near 1, and the old walk put it at 6 or more.
// The two sides take turns, in rounds, so a slow or loaded machine slows both alike. A fixed time term was a machine constant, and it failed under emulation on a loaded host (2026113010333490).
func TestIndexRebuildIgnoresRemovedNodes(t *testing.T) {
	defer testID(t, "dc413")
	if raceOn {
		t.Skip("not timed under -race")
	}
	var docs [2]*Document
	for subtree := 0; subtree < 2; subtree++ {
		d := Parse("g:\n\tk: 1\n")
		// Four nodes a cycle either way, so both arenas end the same size.
		for i := 0; i < 25000; i++ {
			ok := true
			if subtree == 1 {
				ok = d.SetInt("g.tmp.a", int64(i)) == SetOk && d.SetInt("g.tmp.b", int64(i)) == SetOk && d.SetInt("g.tmp.c", int64(i)) == SetOk && d.Remove("g.tmp") == 1
			} else {
				for j := 0; j < 4 && ok; j++ {
					ok = d.SetInt("g.tmp", int64(i)) == SetOk && d.Remove("g.tmp") == 1
				}
			}
			if !ok {
				t.Fatalf("churn cycle %d: set or remove refused", i)
			}
		}
		docs[subtree] = d
	}
	if len(docs[0].arena) != len(docs[1].arena) {
		t.Fatalf("arenas differ: %d leaf-churned, %d subtree-churned", len(docs[0].arena), len(docs[1].arena))
	}
	other := Parse("g:\n\tk: 1\n")
	var ms [2]float64
	for round := 0; round < 20; round++ {
		for turn := 0; turn < 2; turn++ {
			side := (round + turn) % 2
			t0 := time.Now()
			for i := 0; i < 100; i++ {
				docs[side].Merge(other)
				if got := docs[side].GetIntOr("g.k", -1); got != 1 {
					t.Fatalf("index walk: got %d", got)
				}
			}
			ms[side] += float64(time.Since(t0).Microseconds()) / 1000.0
		}
	}
	if ms[0] <= 0 {
		t.Fatalf("the clock saw no time for 2000 rebuilds over a %d-node arena", len(docs[0].arena))
	}
	if ms[1] > ms[0]*3 {
		t.Errorf("index rebuild after subtree churn %.1f ms against %.1f ms after leaf churn of the same arena (bound 3x) - it walks nodes the document no longer holds", ms[1], ms[0])
	}
}

// A merge settles the comments of the blocks it visited, not of the whole tree:
// a whole-tree pass made each small merge cost the document, and a caller
// folding many layers onto a big one paid it every time. Timed against the same
// merges with the big block left out. Same fixture in every runner.
func TestMergeSettlesOnlyWhatItTouched(t *testing.T) {
	defer testID(t, "dd29n")
	var ms [2]float64
	for big := 0; big < 2; big++ {
		var text strings.Builder
		text.WriteString("g:\n\tk: 1\n")
		if big == 1 {
			text.WriteString("big:\n")
			for i := 0; i < 100000; i++ {
				fmt.Fprintf(&text, "\tc%d: %d\n", i, i)
			}
		}
		d := Parse(text.String())
		other := Parse("g:\n\tk: 1\n")
		t0 := time.Now()
		for i := 0; i < 2000; i++ {
			d.Merge(other)
		}
		ms[big] = float64(time.Since(t0).Microseconds()) / 1000.0
		if got := d.GetIntOr("g.k", -1); got != 1 {
			t.Fatalf("merged read: got %d", got)
		}
	}
	// The same bound as the index fixture above: the defect is a walk over a
	// hundred thousand nodes per merge, seconds past the constant term.
	if raceOn {
		t.Skip("not timed under -race")
	}
	bound := ms[0]*25 + 1000
	if ms[0] <= 0 {
		bound = 3000
	}
	if ms[1] > bound {
		t.Errorf("2000 merges beside a big block %.1f ms against %.1f ms without it (bound %.1f ms) - the merge settles blocks it never touched", ms[1], ms[0], bound)
	}
}

// A misplaced line kept as written made every edit and merge re-emit the whole
// document to settle it, even one far from the line. Timed against the same
// steps on the same document without the line. Same fixture in every runner.
func TestAFarKeptLineCostsAnEditNothing(t *testing.T) {
	defer testID(t, "dd2tg")
	var ms [2]float64
	for kept := 0; kept < 2; kept++ {
		var text strings.Builder
		text.WriteString("g:\n\tk: 1\nbig:\n")
		for i := 0; i < 100000; i++ {
			fmt.Fprintf(&text, "\tc%d: %d\n", i, i)
		}
		if kept == 1 {
			text.WriteString(" x: y\n")
		}
		d := Parse(text.String())
		other := Parse("g:\n\tj: 1\n")
		t0 := time.Now()
		// Edits first: a merge drops the name index, and the edit after it
		// would rebuild it over the whole document either way.
		for i := 0; i < 500; i++ {
			if d.SetInt("g.k", int64(i)) != SetOk {
				t.Fatalf("SetInt refused")
			}
		}
		for i := 0; i < 500; i++ {
			d.Merge(other)
		}
		ms[kept] = float64(time.Since(t0).Microseconds()) / 1000.0
		if got := d.GetIntOr("g.k", -1); got != 499 {
			t.Fatalf("edited read: got %d", got)
		}
		if strings.HasSuffix(d.ToCanonical(), withStamp("\n x: y\n")) != (kept == 1) {
			t.Fatalf("the kept line is not where the fixture put it")
		}
	}
	if raceOn {
		t.Skip("not timed under -race")
	}
	bound := ms[0]*25 + 1000
	if ms[0] <= 0 {
		bound = 3000
	}
	if ms[1] > bound {
		t.Errorf("500 edits and merges beside a kept line %.1f ms against %.1f ms without it (bound %.1f ms) - each one settles the whole document", ms[1], ms[0], bound)
	}
}

// A scalar beside a list of it alone in an older file is written as a list, and that can make a new pair below it or on a later line. The text was read again for each, 150 times here, so a small file took minutes (2026122212024581). A file of the same size with no pair is the control, and the 2 take under 24 times each other. They run about 8 times apart in Go, and over 80 on the old code. Same files in the Rust and C runners, and Python counts the parses.
func TestAnOldFilesNestedPairsConvertInAFewParses(t *testing.T) {
	defer testID(t, "dgzn0")
	if raceOn {
		t.Skip("not timed under -race")
	}
	text := func(kind, val string) string {
		var lists, scalars, fill strings.Builder
		for i := 0; i < 150; i++ {
			pad := strings.Repeat("\t", i)
			if kind == "flat" {
				pad = ""
			}
			fmt.Fprintf(&lists, "%sk: [x]\n%sk:\n", pad, pad)
			fmt.Fprintf(&scalars, "%sk: %s\n", pad, val)
		}
		if kind == "flat" {
			lists.Reset()
			lists.WriteString("k: [x]\n")
		}
		for i := 0; i < 3000; i++ {
			fmt.Fprintf(&fill, "f%d: value %d\n", i, i)
		}
		if kind == "scalars first" {
			return scalars.String() + lists.String() + fill.String()
		}
		return lists.String() + scalars.String() + fill.String()
	}
	for _, kind := range []string{"lists first", "scalars first", "flat"} {
		both := []string{text(kind, "x"), text(kind, "y")}
		var tries [][2]time.Duration
		fine := false
		for k := 0; k < 3 && !fine; k++ {
			var took [2]time.Duration
			for i, tx := range both {
				start := time.Now()
				m := Migrate(tx, "3.0-a37")
				took[i] = time.Since(start)
				if strings.Contains(m.Text, "k: x\n") {
					t.Fatalf("%s: a pair is left", kind)
				}
			}
			tries = append(tries, took)
			fine = took[0] < 24*took[1]
		}
		if !fine {
			t.Errorf("%s: pairs and plain took %v", kind, tries)
		}
	}
}

// A load that re-opens every block after a kept line looked for each
// re-opened node in its parent's list, and walked the siblings between it and
// the kept line, so the time went with the square of the blocks
// (2026110613470305). Eight times the blocks has to take under 24 times the
// time, 3 times the linear growth, where the old walk took 40 times and more.
// Best of 3 each, against noise on the small side. Same fixture in every
// runner.
func TestReopenedBlocksLoadInLinearTime(t *testing.T) {
	defer testID(t, "df011")
	if raceOn {
		t.Skip("not timed under -race")
	}
	var ms [2]float64
	for slot, n := range []int{6000, 48000} {
		var text strings.Builder
		for i := 0; i < n; i++ {
			fmt.Fprintf(&text, "srv: v%d\n\ta: 1\n", i)
		}
		for i := 0; i < n; i++ {
			fmt.Fprintf(&text, "q%d: [1\nsrv: v%d\n\tb: 1\n", i, i)
		}
		ms[slot] = math.Inf(1)
		for r := 0; r < 3; r++ {
			t0 := time.Now()
			d := Parse(text.String())
			ms[slot] = math.Min(ms[slot], float64(time.Since(t0).Microseconds())/1000.0)
			if !strings.HasSuffix(d.ToCanonical(), fmt.Sprintf("\nq%d: [1\n%s\n", n-1, StampLine)) {
				t.Fatalf("the kept lines did not go to the end of the file")
			}
		}
	}
	bound := math.Max(ms[0], 1) * 24
	if ms[1] > bound {
		t.Errorf("48000 re-opened blocks %.1f ms against %.1f ms for 6000 (bound %.1f ms) - the load's refile is not linear", ms[1], ms[0], bound)
	}
}

// Decoding a value's escapes cut the rest of the text off at each one in
// Python, so the time went with the square of their count (2026110613470306).
// Eight times the escapes has to take under 24 times the time, 3 times the
// linear growth. Best of 3 each. Same fixture in every runner.
func TestEscapesDecodeInLinearTime(t *testing.T) {
	defer testID(t, "df028")
	if raceOn {
		t.Skip("not timed under -race")
	}
	var ms [2]float64
	for slot, n := range []int{10000, 80000} {
		text := "a: \"" + strings.Repeat("\u25c9TAB\u25c9", n) + "\"\n"
		ms[slot] = math.Inf(1)
		for r := 0; r < 3; r++ {
			t0 := time.Now()
			d := Parse(text)
			got, st := d.GetString("a")
			ms[slot] = math.Min(ms[slot], float64(time.Since(t0).Microseconds())/1000.0)
			if st != Good || got != strings.Repeat("\t", n) || d.ToCanonical() != withStamp(text) {
				t.Fatalf("escape fixture: wrong result")
			}
		}
	}
	bound := math.Max(ms[0], 1) * 24
	if ms[1] > bound {
		t.Errorf("80000 escapes %.1f ms against %.1f ms for 10000 (bound %.1f ms) - escape decoding is not linear", ms[1], ms[0], bound)
	}
}

// The unknown-field check built each node's chain from the root and matched
// it from the top, so a fragment that mounts itself cost the square of the
// document's depth (2026110711492228). Four times the depth has to take under
// 8 times the time, twice the linear growth, where the square took 16 times.
// Best of 7 each, the two depths taken in turn, so a busy spell slows both
// sides rather than only the deep one (2026112419395418). Same fixture in
// every runner.
func TestRecursiveMountCheckIsLinearInDepth(t *testing.T) {
	defer testID(t, "dfjq7")
	if raceOn {
		t.Skip("not timed under -race")
	}
	schema := Parse("fragment: f\n\tfield: a\n\t\tinherits: f\n\tfield: leaf\n\t\ttype: int\nfield: a\n\tinherits: f\n")
	var docs [2]*Document
	for slot, depth := range []int{120, 480} {
		var text strings.Builder
		for ln := 0; ln < 20; ln++ {
			fmt.Fprintf(&text, "a(v%d).%sleaf: 1\n", ln, strings.Repeat("a.", depth))
		}
		docs[slot] = Parse(text.String())
	}
	ms := [2]float64{math.Inf(1), math.Inf(1)}
	for r := 0; r < 7; r++ {
		for slot, d := range docs {
			t0 := time.Now()
			vs := d.Validate(schema)
			ms[slot] = math.Min(ms[slot], float64(time.Since(t0).Microseconds())/1000.0)
			if len(vs) != 0 {
				t.Fatalf("a legal chain was refused: %v", vs)
			}
		}
	}
	bound := math.Max(ms[0], 1) * 8
	if ms[1] > bound {
		t.Errorf("recursive mount check %.1f ms at depth 480 against %.1f ms at depth 120 (bound %.1f ms) - the check is not linear in the depth", ms[1], ms[0], bound)
	}
}

// A good escape built the E023 text it never read, which took 1M escapes from
// 0.19 s to 0.72 s (2026110613470306). Asserted as an allocation count, as
// TestAsciiLowerDoesNotCopyAFoldedName is.
func TestAnEscapeMessageIsBuiltOnlyForAnError(t *testing.T) {
	defer testID(t, "df029")
	var sink string
	// A code point's text is a new string, so only names from the list.
	for _, name := range []string{"TAB", "tab", "ESCAPE_CHAR"} {
		if n := testing.AllocsPerRun(200, func() { sink, _ = escapeText(name) }); n != 0 {
			t.Errorf("escapeText(%q): %v allocations, want 0", name, n)
		}
	}
	_ = sink
	if _, err := escapeText("NOPE"); err == nil || !strings.Contains(err.Error(), "'\u25c9NOPE\u25c9'") {
		t.Errorf("unknown escape: %v", err)
	}
}

func TestLostAndSaveGate(t *testing.T) {
	defer testID(t, "dbcxf")
	// Content-malformed lines are retained as trivia (LostCount 0, the line
	// survives a save); position-dependent drops count as lost and make
	// SaveFile refuse until the caller opts into SaveFileLossy. Same fixture
	// in every runner.
	kept := Parse("a: 1\nsquare-miles 300\nb: 2\n")
	if kept.LostCount() != 0 {
		t.Errorf("kept LostCount: got %d", kept.LostCount())
	}
	if !strings.Contains(kept.ToCanonical(), "square-miles 300\n") {
		t.Errorf("retained line missing from canonical output")
	}
	// An indent matching no level is kept as written when it holds a space,
	// which no level the emitter writes can equal, and lost when it is tabs.
	spaced := Parse("a:\n\tb: 1\n  c: 2\n\td: 3\n")
	if spaced.LostCount() != 0 {
		t.Errorf("spaced LostCount: got %d", spaced.LostCount())
	}
	if got := spaced.ToCanonical(); got != "a:\n\tb: 1\n  c: 2\n\td: 3\n## SHCL format 3.0\n" {
		t.Errorf("spaced line not kept as written: %q", got)
	}
	lost := Parse("a:\n\t\tb: 1\n\tc: 2\n")
	if lost.LostCount() != 1 {
		t.Errorf("lost LostCount: got %d", lost.LostCount())
	}
	f := t.TempDir() + "/t.shcl"
	if err := kept.SaveFile(f); err != nil {
		t.Fatal(err)
	}
	back, _ := LoadFile(f)
	if !strings.Contains(back.ToCanonical(), "square-miles 300\n") {
		t.Errorf("retained line lost through save round-trip")
	}
	if err := lost.SaveFile(f); err == nil {
		t.Errorf("SaveFile did not refuse a lossy save")
	}
	// lost never read what kept wrote there.
	if err := os.Remove(f); err != nil {
		t.Fatal(err)
	}
	if err := lost.SaveFileLossy(f); err != nil {
		t.Fatal(err)
	}
	// A refusal and a failed write are separate values, not two spellings of one
	// message, and the gate answers before any i/o - so an unwritable path still
	// reports the refusal. Same fixture in every runner.
	bad := t.TempDir() + "/nope/t.shcl"
	var refused *SaveRefused
	if err := kept.SaveFile(bad); err == nil || errors.As(err, &refused) {
		t.Errorf("a failed write reported as a refusal: %v", err)
	}
	if err := lost.SaveFile(bad); !errors.As(err, &refused) || refused.Lost != 1 {
		t.Errorf("refusal did not survive an unwritable path: %v", err)
	}
	// A save that keeps lines writes the dropped line back as it was, so it
	// refuses only when it falls back to canonical. Here removing the line
	// above it would make it a child of `a`.
	keep, err := ParseKeepLines("a:\n\t\tb: 1\n\tc: 2\n", Standard)
	if err != nil {
		t.Fatal(err)
	}
	if keep.SetInt("a.b", 5) != SetOk {
		t.Fatal("SetInt a.b refused")
	}
	if err := os.Remove(f); err != nil {
		t.Fatal(err)
	}
	if k, err := keep.SaveFileKeepLines(f); err != nil || !k {
		t.Errorf("keep save with a dropped line: kept %v, err %v", k, err)
	}
	if got, _ := os.ReadFile(f); string(got) != "a:\n\t\tb: 5\n\tc: 2\n## SHCL format 3.0\n" {
		t.Errorf("keep save wrote %q", got)
	}
	if keep.Remove("a.b") != 1 {
		t.Fatal("Remove a.b")
	}
	if _, err := keep.SaveFileKeepLines(f); !errors.As(err, &refused) || refused.Lost != 1 {
		t.Errorf("keep save that fell back did not refuse: %v", err)
	}
}

func TestStrictFailureCarriesDocument(t *testing.T) {
	defer testID(t, "daqsq")
	// A failed strict load hands back the document (non-nil, and on the
	// error too) and names the first failures in the message.
	doc, err := ParseWith("ok: 1\n: nope\n", Strict)
	if err == nil || doc == nil {
		t.Fatalf("want non-nil doc and error, got %v %v", doc, err)
	}
	le := err.(*LoadError)
	if le.Document != doc || len(le.Diagnostics) == 0 {
		t.Fatalf("error does not include the document/diagnostics")
	}
	if r := doc.ReadInt("ok"); r.Value != 1 {
		t.Fatalf("doc unusable: %v", r)
	}
	if !strings.Contains(err.Error(), "; line ") {
		t.Fatalf("message lacks diagnostics: %s", err.Error())
	}
}

// Comment lines and kept lines build no node but cost about what one does, so
// the node cap counts them, and a file of nothing else stops at the cap. E020
// goes on the first line not parsed, and a cap crossed with only blanks left
// stops nothing. Same fixture in every runner.
func TestNodeCapCountsCommentAndKeptLines(t *testing.T) {
	defer testID(t, "df004")
	e020 := func(d *Document) []int {
		var at []int
		for _, g := range d.Diagnostics() {
			if g.Code == "E020" {
				at = append(at, g.Line)
			}
		}
		return at
	}
	// The cap is 3, so the fourth line taken is the one past it, and the
	// parse stops before the fifth.
	for _, c := range []struct{ what, line string }{{"comment", "# c\n"}, {"kept", "a b\n"}, {"mixed", "# c\na b\n"}} {
		text := strings.Repeat(c.line, 1000)
		lines := strings.Count(text, "\n")
		doc, _ := ParseLimited(text, Standard, 3, 0, 100)
		if at := e020(doc); len(at) != 1 || at[0] != 5 {
			t.Fatalf("%s: E020 at %v", c.what, at)
		}
		if doc.LostCount() != lines-4 {
			t.Fatalf("%s: lost %d", c.what, doc.LostCount())
		}
	}
	// Nodes and held lines share the one count.
	doc, _ := ParseLimited("# c\na: 1\nb b\nc: 3\nd: 4\n", Standard, 3, 0, 0)
	if at := e020(doc); len(at) != 1 || at[0] != 5 {
		t.Fatalf("shared count: E020 at %v", at)
	}
	if v, st := doc.GetInt("c"); v != 3 || st != Good {
		t.Fatalf("c: %d %v", v, st)
	}
	// The comment that crosses it on the last line loads, and Strict takes it.
	text := "a: 1\n# b\n# c\n\n\n"
	doc, _ = ParseLimited(text, Standard, 2, 0, 0)
	if len(doc.Diagnostics()) != 0 {
		t.Fatalf("last-line comment: %v", doc.Diagnostics())
	}
	if _, err := ParseLimited(text, Strict, 2, 0, 0); err != nil {
		t.Fatalf("last-line comment under Strict: %v", err)
	}
	// The overshoot line stays, and the next one is the first not parsed.
	doc, _ = ParseLimited("x.y.z: 1\nw: 2\n", Standard, 1, 0, 0)
	if at := e020(doc); len(at) != 1 || at[0] != 2 {
		t.Fatalf("overshoot: E020 at %v", at)
	}
	if v, st := doc.GetInt("x.y.z"); v != 1 || st != Good || doc.LostCount() != 1 {
		t.Fatalf("overshoot: %d %v lost %d", v, st, doc.LostCount())
	}
}

// A bare number takes its unit's scale, and a unit made from a number outside
// the constants has none, so it is BadType as with no unit at all. It read 10
// as 0 with Good. Same fixture in the C runner; Rust and Python can't be
// handed such a unit (2026112818310409).
func TestABareNumberNeedsAUnitWithAScale(t *testing.T) {
	defer testID(t, "dfz2c")
	d := Parse("a: 10\nb: 10s\nc: 10KB\nd-ms: 10\ne-kb: 10\n")
	for _, u := range []DurationUnit{DurationNone, DurationUnit(99), DurationUnit(-1), DurationDays + 1} {
		if r := d.ReadDuration("a", u); r.Status != BadType || r.Value != 0 {
			t.Errorf("duration unit %d: %v %v, want BadType", u, r.Value, r.Status)
		}
		// A unit the text or the name gives wins, as before.
		if r := d.ReadDuration("b", u); r.Status != Good || r.Value != 10*time.Second {
			t.Errorf("duration unit %d over 10s: %v %v", u, r.Value, r.Status)
		}
		if r := d.ReadDuration("d-ms", u); r.Status != Good || r.Value != 10*time.Millisecond {
			t.Errorf("duration unit %d over d-ms: %v %v", u, r.Value, r.Status)
		}
	}
	for _, u := range []SizeUnit{SizeNone, SizeUnit(99), SizeUnit(-1), SizeTebi + 1} {
		for _, decimal := range []bool{false, true} {
			if r := d.ReadSize("a", u, decimal); r.Status != BadType || r.Value != 0 {
				t.Errorf("size unit %d decimal %v: %v %v, want BadType", u, decimal, r.Value, r.Status)
			}
			if r := d.ReadSize("c", u, decimal); r.Status != Good || r.Value == 0 {
				t.Errorf("size unit %d over 10KB: %v %v", u, r.Value, r.Status)
			}
			if r := d.ReadSize("e-kb", u, decimal); r.Status != Good || r.Value == 0 {
				t.Errorf("size unit %d over e-kb: %v %v", u, r.Value, r.Status)
			}
		}
	}
	if r := d.ReadDuration("a", DurationSeconds); r.Status != Good || r.Value != 10*time.Second {
		t.Errorf("seconds: %v %v", r.Value, r.Status)
	}
	if r := d.ReadSize("a", SizeKibi, false); r.Status != Good || r.Value != 10<<10 {
		t.Errorf("KiB: %v %v", r.Value, r.Status)
	}
}

// A count Rust and C take unsigned panics when negative, as strings.Repeat's
// does, rather than being read as a count. A cap of -1 stopped the parse at
// line 1, and a format of -1 named a backup format-v-1. 0 is still no cap.
// Python raises ValueError for the same (2026112812433082).
func TestANegativeCountPanics(t *testing.T) {
	defer testID(t, "dfz2d")
	dir := t.TempDir()
	file := filepath.Join(dir, "c.shcl")
	if err := os.WriteFile(file, []byte("a: 1\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	panics := func(what, want string, call func()) {
		t.Helper()
		defer func() {
			r := recover()
			if msg, _ := r.(string); r == nil || !strings.Contains(msg, want) {
				t.Errorf("%s: recovered %v, want a panic naming %q", what, r, want)
			}
		}()
		call()
	}
	for _, n := range []int{-1, math.MinInt} {
		panics("maxNodes", "ParseLimited: maxNodes", func() { _, _ = ParseLimited("a: 1\n", Standard, n, 0, 0) })
		panics("maxElements", "ParseLimited: maxElements", func() { _, _ = ParseLimited("a: 1\n", Standard, 0, n, 0) })
		panics("maxDiags", "ParseLimited: maxDiags", func() { _, _ = ParseLimited("a: 1\n", Standard, 0, 0, n) })
		panics("maxBytes", "ReadFile: maxBytes", func() { _, _ = ReadFile(file, n) })
		panics("format", "BackupFileName: format", func() { _ = BackupFileName(file, n) })
		panics("backup format", "WriteBackup: format", func() { _, _ = WriteBackup(file, "a: 1\n", n) })
	}
	if left, _ := os.ReadDir(dir); len(left) != 1 {
		t.Errorf("a refused backup left %d files", len(left))
	}
	// The zeros are untouched.
	if doc, err := ParseLimited("a: 1\nb: 2\n", Standard, 0, 0, 0); err != nil || len(doc.Diagnostics()) != 0 || doc.GetIntOr("b", 0) != 2 {
		t.Errorf("uncapped parse: %v", err)
	}
	if text, st := ReadFile(file, 0); st != FileClean || text != "a: 1\n" {
		t.Errorf("uncapped read: %q %v", text, st)
	}
	if name := BackupFileName(file, 0); !strings.HasSuffix(name, "_format-v0.shcl") {
		t.Errorf("format 0: %s", name)
	}
}

func TestParseLimitedCaps(t *testing.T) {
	defer testID(t, "dc1yh")
	// The caps exist because a document amplifies to many times its byte size
	// in memory, so ReadFile's byte cap alone cannot bound a load. Same
	// fixture in every runner.
	codeCount := func(d *Document, code string) (n int, line int) {
		for _, g := range d.Diagnostics() {
			if g.Code == code {
				n++
				line = g.Line
			}
		}
		return
	}
	// Node cap: one E020 at the first line not parsed, the remainder counts
	// as lost, and what parsed before the cap stays readable.
	text := "a: 1\nb: 2\nc: 3\nd: 4\n"
	doc, err := ParseLimited(text, Standard, 2, 0, 0)
	if err != nil {
		t.Fatalf("standard must not fail: %v", err)
	}
	if n, line := codeCount(doc, "E020"); n != 1 || line != 4 {
		t.Fatalf("want one E020 at line 4, got %d at %d", n, line)
	}
	if doc.LostCount() != 1 {
		t.Fatalf("lost: %d", doc.LostCount())
	}
	if v, st := doc.GetInt("a"); v != 1 || st != Good {
		t.Fatalf("a: %d %v", v, st)
	}
	if doc.Exists("d") {
		t.Fatalf("the remainder must not parse")
	}
	// A cap crossed by the document's last content line stops nothing, so
	// nothing reports (2026110613470304; it reported one E020 before). The
	// Standard calls from here on drop the error, which only Strict returns.
	doc, _ = ParseLimited("a: 1\nb: 2\nc: 3", Standard, 2, 0, 0)
	if n, _ := codeCount(doc, "E020"); n != 0 || doc.LostCount() != 0 {
		t.Fatalf("last-line cross: %d E020, lost %d", n, doc.LostCount())
	}
	// One line may overshoot the cap by its own path.
	doc, _ = ParseLimited("x.y.z: 1\n", Standard, 1, 0, 0)
	if n, _ := codeCount(doc, "E020"); n != 0 {
		t.Fatalf("deep line: %d E020", n)
	}
	if v, st := doc.GetInt("x.y.z"); v != 1 || st != Good {
		t.Fatalf("overshot line must still be in the document: %d %v", v, st)
	}
	// 0 is no cap: identical to ParseWith.
	doc, _ = ParseLimited(text, Standard, 0, 0, 0)
	if len(doc.Diagnostics()) != 0 {
		t.Fatalf("uncapped: %v", doc.Diagnostics())
	}
	// A cap near MaxInt is as good as none. Sizing the arena from it used to
	// panic. A negative cap stopped the parse at the first line with one E020
	// until 20261129, when ParseLimited began to refuse it (2026112812433082,
	// TestANegativeCountPanics); arenaWant still sizes it as the root alone.
	for _, capAt := range []int{math.MaxInt, math.MaxInt - 1, math.MaxInt - 2} {
		doc, _ = ParseLimited(text, Standard, capAt, 0, 0)
		if len(doc.Diagnostics()) != 0 {
			t.Fatalf("cap %d: %v", capAt, doc.Diagnostics())
		}
	}
	for _, capAt := range []int{-1, -3, math.MinInt} {
		// doc, _ = ParseLimited(text, Standard, capAt, 0, 0)
		// if n, line := codeCount(doc, "E020"); n != 1 || line != 1 {
		// 	t.Fatalf("cap %d: %d E020 at %d", capAt, n, line)
		// }
		// The arena is trimmed after the parse, so the reserve is read here.
		if w := arenaWant(200000, capAt); w != 1 {
			t.Fatalf("cap %d reserves %d slots for a parse that stops at line 1", capAt, w)
		}
	}
	for _, c := range []struct{ lines, capAt, want int }{{10, 0, 11}, {10, 2, 4}, {10, 9, 11}, {10, math.MaxInt, 11}} {
		if w := arenaWant(c.lines, c.capAt); w != c.want {
			t.Fatalf("%d lines under cap %d reserve %d, want %d", c.lines, c.capAt, w, c.want)
		}
	}
	// Element cap, bracket spelling: the whole line is refused, the rest of
	// the document is untouched.
	doc, _ = ParseLimited("arr: [1, 2, 3]\nok: 5\n", Standard, 0, 2, 0)
	if n, line := codeCount(doc, "E021"); n != 1 || line != 1 {
		t.Fatalf("want one E021 at line 1, got %d at %d", n, line)
	}
	if doc.Exists("arr") {
		t.Fatalf("refused line must not bind")
	}
	if v, st := doc.GetInt("ok"); v != 5 || st != Good {
		t.Fatalf("ok: %d %v", v, st)
	}
	if doc.LostCount() != 1 {
		t.Fatalf("lost: %d", doc.LostCount())
	}
	// Element cap, stacked spelling: each element line past the cap is
	// refused on its own; the array keeps what fit.
	doc, _ = ParseLimited("arr:\n\t- 1\n\t- 2\n\t- 3\n", Standard, 0, 2, 0)
	if n, _ := codeCount(doc, "E021"); n != 1 {
		t.Fatalf("star: %d E021", n)
	}
	if v, st := doc.GetIntArray("arr"); st != Good || !reflect.DeepEqual(v, []int64{1, 2}) {
		t.Fatalf("star array: %v %v", v, st)
	}
	// A malformed array past the cap stayed E019 and kept. Since 2026-10-05
	// the cap wins over a broken value, so this is E021 now: see
	// TestACapWinsOverABrokenValue.
	// doc, _ = ParseLimited("arr: [1,, 2, 3]\nk: x\n\t- 1\n", Standard, 0, 1, 0)
	// got := ""
	// for _, d := range doc.Diagnostics() {
	// 	got += fmt.Sprintf("%d %s;", d.Line, d.Code)
	// }
	// if got != "1 E019;3 E011;" || doc.LostCount() != 1 || !strings.Contains(doc.ToCanonical(), "arr: [1,, 2, 3]") {
	// 	t.Fatalf("cap over a refused line: %q lost %d", got, doc.LostCount())
	// }
	// The count the cap judges is the count the array reads back as, spelling
	// by spelling: quoted commas, a backslash (a character, so it shields
	// nothing), the empty array, a quoted Unicode blank (content: only a space
	// or a tab is blank, and bare it is E025). Refused at one under, kept at
	// exact. A quote that never closes made the comma after it split before
	// the value syntax; that line is E017 now and binds nothing. An empty slot
	// is E019 now, and a bare comma E026.
	counts := []struct {
		spelling string
		n        int
	}{
		{"[1, 2, 3]", 3}, {"[\"a, b\", c]", 2}, {"[a\\, b, c]", 3}, {"[]", 0},
		{"[ ]", 0}, {" a ", 1}, {"[\"\", '']", 2}, {"'a\", b'", 1},
		// {"\"open, b", 2},
		{"\\", 1}, {"[x,\"\u3000\"]", 2}, {"[x, \"\u00a0y\"]", 2}, {"[80]", 1},
	}
	for _, c := range counts {
		text := "v: " + c.spelling + "\n"
		cap := c.n
		if cap == 0 {
			cap = 1
		}
		doc, _ = ParseLimited(text, Standard, 0, cap, 0)
		if n, _ := codeCount(doc, "E021"); n != 0 {
			t.Fatalf("%q at cap %d: E021", c.spelling, c.n)
		}
		if v, st := doc.GetStringArray("v"); c.n == 0 {
			if st != Good || len(v) != 0 {
				t.Fatalf("%q: want empty, got %v %v", c.spelling, v, st)
			}
		} else if st != Good || len(v) != c.n {
			t.Fatalf("%q: want %d elements, got %v %v", c.spelling, c.n, v, st)
		}
		if c.n >= 2 {
			doc, _ = ParseLimited(text, Standard, 0, c.n-1, 0)
			if doc.LostCount() != 1 {
				t.Fatalf("%q at cap %d: not refused", c.spelling, c.n-1)
			}
		}
	}
	// An open quote was judged before the cap and kept the line. Since
	// 2026-10-05 the cap wins: see TestACapWinsOverABrokenValue.
	// doc, _ = ParseLimited("v: [a, \"open, b]\n", Standard, 0, 1, 0)
	// if len(doc.Diagnostics()) != 1 || doc.Diagnostics()[0].Code != "E017" || doc.LostCount() != 0 {
	// 	t.Fatalf("refused line: %v", doc.Diagnostics())
	// }
	// A fence whose info string splits past the cap is refused with its block,
	// in both spellings, so the body never reads as live lines. Same fixture in
	// every runner. Only a comma with a blank after it splits since 20261006.
	for _, text := range []string{
		"secrets:\n\t```a, b, c, d\n\tpassword: hunter2\n\t```\nafter: 1\n",
		"secrets: ```a, b, c, d\n\tpassword: hunter2\n\t```\nafter: 1\n",
	} {
		doc, _ = ParseLimited(text, Standard, 0, 3, 0)
		if len(doc.Diagnostics()) != 1 || doc.Diagnostics()[0].Code != "E021" {
			t.Fatalf("%q: %v", text, doc.Diagnostics())
		}
		if doc.Exists("secrets.password") {
			t.Fatalf("%q: the body bound", text)
		}
		if v, st := doc.GetInt("after"); v != 1 || st != Good {
			t.Fatalf("%q: after: %d %v", text, v, st)
		}
		if doc.LostCount() != 1 {
			t.Fatalf("%q: lost %d", text, doc.LostCount())
		}
	}
	// Diagnostic cap: the first N are listed and one E022 tail counts the
	// rest. Its severity is Error when any unlisted one was, so a scan of the
	// list for errors still finds one and ErrorCount stays nonzero.
	bad := strings.Repeat("no colon\n", 50)
	doc, _ = ParseLimited(bad, Standard, 0, 0, 10)
	if len(doc.Diagnostics()) != 11 {
		t.Fatalf("diag cap: %d listed", len(doc.Diagnostics()))
	}
	for _, d := range doc.Diagnostics()[:10] {
		if d.Code != "E014" {
			t.Fatalf("diag cap: listed %s", d.Code)
		}
	}
	tail := doc.Diagnostics()[10]
	if tail.Code != "E022" || tail.Severity != SeverityError || tail.Line != 0 ||
		tail.Message != "diagnostic cap of 10 reached; 40 more not listed, 40 of them errors" {
		t.Fatalf("diag cap tail: %+v", tail)
	}
	if doc.ErrorCount() != 11 {
		t.Fatalf("diag cap: error count %d", doc.ErrorCount())
	}
	if _, err := ParseLimited(bad, Strict, 0, 0, 10); err == nil {
		t.Fatalf("diag cap: capped strict load must fail")
	}
	// Hints past the cap leave a Hint tail, so a document with no error
	// still loads at Strict.
	hints := "x: 1\nx: 2\ny: 1\ny: 2\n"
	doc, err = ParseLimited(hints, Strict, 0, 0, 1)
	if err != nil || len(doc.Diagnostics()) != 2 || doc.Diagnostics()[0].Code != "H001" ||
		doc.Diagnostics()[1].Code != "E022" || doc.Diagnostics()[1].Severity != SeverityHint ||
		!strings.HasSuffix(doc.Diagnostics()[1].Message, "1 more not listed, 0 of them errors") || doc.ErrorCount() != 0 {
		t.Fatalf("hint tail: %v %+v", err, doc.Diagnostics())
	}
	// At the cap exactly, nothing is unlisted and there is no tail.
	doc, _ = ParseLimited(hints, Standard, 0, 0, 2)
	if len(doc.Diagnostics()) != 2 {
		t.Fatalf("at the cap: %+v", doc.Diagnostics())
	}
	// A cap diagnostic is an error, so a capped Strict load fails - with the
	// parsed part still on the error.
	doc, err = ParseLimited(text, Strict, 2, 0, 0)
	if err == nil {
		t.Fatalf("capped strict load must fail")
	}
	if v, st := doc.GetInt("a"); v != 1 || st != Good {
		t.Fatalf("failed strict doc unusable: %d %v", v, st)
	}
}

// An item or a line past the caller's element cap is E021 and dropped, even
// when its value is broken: the cap wins over a value fault. A fault in the
// path or the name still comes first, and a broken item within the cap is
// still kept. Same fixture in every runner.
func TestACapWinsOverABrokenValue(t *testing.T) {
	defer testID(t, "ddkg7")
	codes := func(text string, capAt int) (string, int, string) {
		doc, _ := ParseLimited(text, Standard, 0, capAt, 0)
		got := ""
		for _, d := range doc.Diagnostics() {
			got += fmt.Sprintf("%d %s;", d.Line, d.Code)
		}
		return got, doc.LostCount(), doc.ToCanonical()
	}
	// Bracket arrays: an empty slot, an open quote, no closing bracket, text
	// after it. Each is E021 at a cap below its length, and its own code at a
	// cap that fits.
	for _, c := range []struct{ text, own string }{
		{"arr: [1,, 2, 3]\n", "E019"},
		{"arr: [a, \"open, b]\n", "E017"},
		{"arr: [a, b, c\n", "E019"},
		{"arr: [a, b] c\n", "E019"},
		{"arr: [a, b c, d]\n", "E025"},
	} {
		got, lost, out := codes(c.text, 1)
		if got != "1 E021;" || lost != 1 || strings.Contains(out, "arr") {
			t.Fatalf("%q at cap 1: %q lost %d out %q", c.text, got, lost, out)
		}
		got, lost, _ = codes(c.text, 9)
		if got != "1 "+c.own+";" || lost != 0 {
			t.Fatalf("%q under the cap: %q lost %d", c.text, got, lost)
		}
	}
	// A bare comma outside brackets counts its pieces the same way.
	if got, _, _ := codes("a: x, y, z\n", 2); got != "1 E021;" {
		t.Fatalf("bare comma past the cap: %q", got)
	}
	if got, _, _ := codes("a: x, y, z\n", 3); got != "1 E026;" {
		t.Fatalf("bare comma within the cap: %q", got)
	}
	// A stacked item past the cap is dropped whatever it holds; within the
	// cap a broken one is kept and the list loads around it.
	got, lost, out := codes("x:\n\t- a\n\t- b\n\t- \"open\n\t- c d\nz: 1\n", 2)
	if got != "4 E021;5 E021;" || lost != 2 || out != withStamp("x:\n\t- a\n\t- b\nz: 1\n") {
		t.Fatalf("items past the cap: %q lost %d out %q", got, lost, out)
	}
	got, lost, out = codes("x:\n\t- a\n\t- \"open\n\t- b\n", 2)
	if got != "3 E017;" || lost != 0 || !strings.Contains(out, "- \"open") {
		t.Fatalf("a broken item within the cap: %q lost %d out %q", got, lost, out)
	}
	// An element under a field with a value is E011, cap or not.
	if got, _, _ := codes("k: x\n\t- 1\n", 1); got != "2 E011;" {
		t.Fatalf("item under a value: %q", got)
	}
	// The path and the name are judged first.
	if got, _, _ := codes("404: [a, b, c]\n", 1); got != "1 E014;" {
		t.Fatalf("a bad name past the cap: %q", got)
	}
}

func TestNoColonRepairStaysNarrow(t *testing.T) {
	defer testID(t, "ddkg8")
	// Only one clean name or path with no colon is repaired (E015), a bad
	// bare name like 404 included. Anything with a blank in a bare name could
	// be a name or a name and a value, so it is E014 and kept as written.
	for _, c := range []struct{ line, quoted string }{
		{"square-miles 300", "\"square-miles 300\""},
		{"this is ! not parseable", "\"this is ! not parseable\""},
		{"user name", "\"user name\""},
		{"user\tname", "\"user◉TAB◉name\""},
		{"a.b c", "a.\"b c\""},
	} {
		doc := Parse("k: 1\n" + c.line + "\nz: 2\n")
		d := doc.Diagnostics()
		if len(d) != 1 || d[0].Code != "E014" {
			t.Fatalf("%q: %v", c.line, d)
		}
		if n := doc.LostCount(); n != 0 {
			t.Fatalf("%q: LostCount %d", c.line, n)
		}
		if got := doc.ToCanonical(); got != withStamp("k: 1\n"+c.line+"\nz: 2\n") {
			t.Fatalf("%q wrote %q", c.line, got)
		}
		if doc.Exists(c.quoted) {
			t.Fatalf("%q bound %s", c.line, c.quoted)
		}
	}
	doc := Parse("a:\n\t  square-miles 300\n")
	if got := doc.Diagnostics()[0].Message; got != "malformed line skipped: unexpected character after the path, at column 17" {
		t.Fatalf("message %q", got)
	}
	for _, c := range []struct{ line, out string }{
		{"404", "\"404\":"},
		{"-x", "\"-x\":"},
		{"a.9b", "a:\n\t\"9b\":"},
	} {
		doc := Parse(c.line + "\n")
		d := doc.Diagnostics()
		if len(d) != 1 || d[0].Code != "E015" {
			t.Fatalf("%q: %v", c.line, d)
		}
		if got := doc.ToCanonical(); got != withStamp(c.out+"\n") {
			t.Fatalf("%q wrote %q", c.line, got)
		}
	}
}

func TestRawIsSourceText(t *testing.T) {
	defer testID(t, "daqsh")
	// Raw: the verbatim value span from the source line - not the display
	// join, which rewrites `{2,3}` to `{2, 3}`. Same fixture in every runner
	// whose read result exposes raw (the C read structs deliberately do not).
	doc := Parse("regex: \"^\\d{2,3}$\"\nlist: [a,  \"b c\"]\n")
	if r := doc.ReadString("regex"); r.Raw == nil || *r.Raw != "\"^\\d{2,3}$\"" {
		t.Errorf("regex raw: got %v", r.Raw)
	}
	if r := doc.ReadStringArray("list"); r.Raw == nil || *r.Raw != "[a,  \"b c\"]" {
		t.Errorf("list raw: got %v", r.Raw)
	}
	// A written value has no source spelling; raw falls back to display. The
	// selector's escaped spelling must reach the existing instance.
	doc2 := Parse("who: 'q\"uote'\n")
	if doc2.SetInt("who(\"q◉DQUOTE◉uote\").n", 5) != SetOk {
		t.Fatal("SetInt with escaped selector failed")
	}
	if n := doc2.Count("who"); n != 1 {
		t.Errorf("who count: got %d, want 1", n)
	}
	r := doc2.ReadInt("who('q\"uote').n")
	if r.Value != 5 || r.Status != Good {
		t.Errorf("read back: got (%d, %v), want (5, Good)", r.Value, r.Status)
	}
	if r.Raw == nil || *r.Raw != "5" {
		t.Errorf("written raw: got %v, want 5", r.Raw)
	}
}

func TestLayeredMergeMatchesExpected(t *testing.T) {
	defer testID(t, "dab73")
	// Layered-load dimension: fold the layer files (lowest first) and input.shcl
	// (highest file layer) via the library Merge, apply the path=value overrides
	// as the top layer, and match the golden merged canonical.
	eachCase(t, func(t *testing.T, c corpusCase) {
		if !c.hasMerge {
			return
		}
		texts := append(append([]string(nil), c.layers...), c.input)
		doc := Parse(texts[0])
		for _, t2 := range texts[1:] {
			doc.Merge(Parse(t2))
		}
		for _, line := range strings.Split(c.mergeSets, "\n") {
			if line == "" || strings.HasPrefix(line, "#") {
				continue
			}
			eq := strings.IndexByte(line, '=')
			if eq < 0 {
				t.Fatalf("%s: bad merge.sets line: %s", c.name, line)
			}
			if doc.SetString(line[:eq], line[eq+1:]) != SetOk {
				t.Fatalf("%s: merge.set did not apply: %s", c.name, line)
			}
		}
		got := doc.ToCanonical()
		// Reads answered by the merged document itself, not just its text: a
		// merged arena holds dropped nodes, a rebuilt index and cloned child
		// lists, and only a read walks those. Instances is left out because it
		// hands back the source spelling, which canonical output may rewrite.
		// Same fixture in every runner.
		back := Parse(got)
		if !reflect.DeepEqual(doc.Paths(), back.Paths()) {
			t.Errorf("%s: merged paths differ from a reparse", c.name)
		}
		for _, p := range doc.Paths() {
			if doc.Count(p) != back.Count(p) {
				t.Errorf("%s: merged count %s", c.name, p)
			}
			if !reflect.DeepEqual(doc.Children(p), back.Children(p)) {
				t.Errorf("%s: merged children %s", c.name, p)
			}
			x, y := doc.ReadString(p), back.ReadString(p)
			if x.Value != y.Value || x.Status != y.Status {
				t.Errorf("%s: merged read %s", c.name, p)
			}
			xa, ya := doc.ReadStringArray(p), back.ReadStringArray(p)
			if !reflect.DeepEqual(xa.Value, ya.Value) || xa.Status != ya.Status || !reflect.DeepEqual(xa.Slots, ya.Slots) {
				t.Errorf("%s: merged array read %s", c.name, p)
			}
		}
		if got != c.expectedMerged {
			t.Errorf("%s: merged output differs from expected-merged.shcl\ngot:\n%s\nwant:\n%s", c.name, got, c.expectedMerged)
			return
		}
		if again := Parse(got).ToCanonical(); again != got {
			t.Errorf("%s: merged output is not a fmt fixpoint", c.name)
		}
	})
}

func TestInitGenerationMatchesExpected(t *testing.T) {
	defer testID(t, "dab7n")
	// Generation dimension: Generate on the schema must reproduce the golden
	// starter config, and that output must itself load cleanly.
	eachCase(t, func(t *testing.T, c corpusCase) {
		if !c.hasInit {
			return
		}
		got, faults := Generate(Parse(c.initSchema), false)
		if faults != nil {
			t.Fatalf("%s: init schema has faults", c.name)
		}
		if got != c.expectedInit {
			t.Errorf("%s: init output differs from expected-init.shcl\ngot:\n%s\nwant:\n%s", c.name, got, c.expectedInit)
			return
		}
		// The footer is the only difference the flag makes: everything before
		// it is byte-for-byte what the default run produced.
		bare, _ := Generate(Parse(c.initSchema), true)
		if bare == "" || !strings.HasPrefix(got, bare) {
			t.Errorf("%s: --no-banner output is not a prefix of the default", c.name)
			return
		}
		if !strings.Contains(got[len(bare):], "This config file format is SHCL.") {
			t.Errorf("%s: default init output is missing the format footer", c.name)
		}
		// Valid SHCL, and not so much as a hint: a starter that hints on its own
		// first lines (H002 from a parent re-opened after another field) teaches
		// a reader to ignore them.
		doc := Parse(got)
		if len(doc.Diagnostics()) > 0 {
			t.Errorf("%s: generated starter does not load cleanly: %v", c.name, doc.Diagnostics())
		}
		// And it must satisfy the very schema that produced it - case 026's
		// golden once failed its own schema (repeat lower bound and a
		// materialized wildcard were ignored).
		vs := doc.Validate(Parse(c.initSchema))
		for _, d := range vs {
			if d.Severity == SeverityError {
				t.Errorf("%s: generated starter fails its own schema: %+v", c.name, vs)
				break
			}
		}
	})
}

// Go-only: nearly every name is already folded, and the helper used to copy the
// whole string into a byte slice before discovering it had nothing to change.
// Asserted as an allocation count rather than a time, since a constant-factor
// win has no wall-clock threshold that both fires and does not flake.
func TestAsciiLowerDoesNotCopyAFoldedName(t *testing.T) {
	defer testID(t, "dc0as")
	var sink string
	folded := strings.Repeat("server-config-name-", 40)
	if n := testing.AllocsPerRun(200, func() { sink = asciiLower(folded) }); n != 0 {
		t.Errorf("asciiLower allocated %v time(s) on an already-folded name, want 0", n)
	}
	if sink != folded {
		t.Errorf("asciiLower changed an already-folded name")
	}
	mixed := strings.Repeat("Server-Config-Name-", 40)
	if got := asciiLower(mixed); got != folded {
		t.Errorf("asciiLower(mixed) = %q", got[:40])
	}
}

func TestSuppressLeavesTheCallersDiagnosticsAlone(t *testing.T) {
	defer testID(t, "dc11d")
	// It returns a new list, which reads as a copy, so filtering the caller's
	// slice in place left the document's own diagnostics shuffled and
	// duplicated. The reference takes its list by reference, so the mutation is
	// expected there and not here.
	doc := Parse("unique: a\nunique: b\nnote: x\nnote: y\n")
	schema := Parse("field: unique\n\ttype: string\n\trepeat: [1, 9]\nfield: note\n\ttype: string\n")
	diags := doc.Diagnostics()
	if len(diags) < 2 {
		t.Fatalf("want two H001 hints to filter, got %d diagnostic(s)", len(diags))
	}
	before := append([]Diagnostic(nil), diags...)
	for _, filter := range []func(*Document, []Diagnostic) []Diagnostic{SuppressDeclaredRepeats, SuppressDeclaredReopens} {
		filter(schema, diags)
		if !reflect.DeepEqual(diags, before) {
			t.Fatalf("the caller's slice changed: %v, want %v", diags, before)
		}
	}
	// The filter has to be doing something, or the check above is vacuous.
	if len(SuppressDeclaredRepeats(schema, diags)) != 1 {
		t.Fatal("the filter dropped no hint, so nothing above was proved")
	}
	// The keep-everything path and Diagnostics() itself have to hand out
	// their own backing array too: shared with the document's, a caller's
	// append and the document's next append end up in the same slot.
	none := Parse("field: other\n")
	for name, kept := range map[string][]Diagnostic{
		"SuppressDeclaredRepeats": SuppressDeclaredRepeats(none, diags),
		"SuppressDeclaredReopens": SuppressDeclaredReopens(none, diags),
		"Diagnostics":             doc.Diagnostics(),
	} {
		if len(kept) != len(diags) {
			t.Fatalf("%s: want %d diagnostics kept, got %d", name, len(diags), len(kept))
		}
		if &kept[0] == &diags[0] || &kept[0] == &doc.diags[0] {
			t.Fatalf("%s: returned the caller's or the document's own backing array", name)
		}
	}
	// A failed strict load hands out the same list, and used to hand out the
	// document's own: writing through it changed what the document reports.
	_, err := ParseWith("a\n", Strict)
	var le *LoadError
	if !errors.As(err, &le) || len(le.Diagnostics) == 0 {
		t.Fatal("want a strict load failure with diagnostics")
	}
	le.Diagnostics[0].Message = "rewritten by the caller"
	if bad := le.Document.Diagnostics(); bad[0].Message == "rewritten by the caller" {
		t.Fatal("LoadError shares the document's diagnostics list")
	}
}

func TestConvenienceTierFallsBackOnlyOnGood(t *testing.T) {
	defer testID(t, "da6yq")
	// Mirror of the reference: the *Or value survives only on Good; Empty,
	// BadType, and NotFound all yield the call-site fallback.
	d := Parse("a: 42\nb: not-a-number\ne:\narr: [1, 2, 3]\nblk:\n\t```html\n\thi\n\t```\n")
	if got := d.GetIntOr("a", 9); got != 42 {
		t.Fatalf("GetIntOr Good = %d, want 42", got)
	}
	for _, p := range []string{"b", "e", "missing"} {
		if got := d.GetIntOr(p, 9); got != 9 {
			t.Fatalf("GetIntOr(%q) = %d, want fallback 9", p, got)
		}
	}
	if got := d.GetIntArrayOr("arr", []int64{7}); len(got) != 3 || got[0] != 1 || got[2] != 3 {
		t.Fatalf("GetIntArrayOr Good = %v, want [1 2 3]", got)
	}
	if got := d.GetIntArrayOr("missing", []int64{7}); len(got) != 1 || got[0] != 7 {
		t.Fatalf("GetIntArrayOr missing = %v, want fallback [7]", got)
	}
	// The array status tier, the reduction the scalars already had: the whole
	// read's status beside the resolved values.
	if got, st := d.GetIntArray("arr"); st != Good || len(got) != 3 {
		t.Fatalf("GetIntArray(arr) = %v, %v", got, st)
	}
	if _, st := d.GetIntArray("missing"); st != NotFound {
		t.Fatalf("GetIntArray(missing) status = %v, want NotFound", st)
	}
	// The raw block's info-string was the one typed read with no convenience
	// tier, so it alone forced a caller down to the status tier.
	if got, st := d.GetRawInfo("blk"); st != Good || got != "html" {
		t.Fatalf("GetRawInfo(blk) = %q, %v", got, st)
	}
	if got := d.GetRawInfoOr("blk", "fb"); got != "html" {
		t.Fatalf("GetRawInfoOr Good = %q, want html", got)
	}
	if got := d.GetRawInfoOr("missing", "fb"); got != "fb" {
		t.Fatalf("GetRawInfoOr missing = %q, want fallback", got)
	}
	// Ok and the convenience tier deliberately disagree on an explicitly
	// emptied field: one asks whether the author spoke for it, the other whether
	// there is a usable value.
	if !d.ReadInt("e").Ok() {
		t.Error("an emptied field is not Ok")
	}
	if d.ReadInt("missing").Ok() {
		t.Error("a missing field is Ok")
	}
}

func TestReadsMatchExpected(t *testing.T) {
	defer testID(t, "d9tvb")
	eachCase(t, func(t *testing.T, c corpusCase) {
		for n, line := range strings.Split(c.reads, "\n") {
			if n == 0 || strings.TrimSpace(line) == "" {
				continue // header
			}
			cols := strings.Split(line, "\t")
			if len(cols) < 4 {
				t.Fatalf("%s: reads.tsv line %d too short", c.name, n+1)
			}
			query, kind, expected, status := cols[0], cols[1], cols[2], cols[3]
			level := Standard
			if len(cols) > 4 {
				level = parseLevel(t, cols[4])
			}
			at := fmt.Sprintf("%s: reads.tsv line %d (%s %s)", c.name, n+1, query, kind)

			if kind == "load" {
				_, err := ParseWith(c.input, level)
				ok := err == nil
				var want bool
				switch expected {
				case "ok":
					want = true
				case "fail":
					want = false
				default:
					t.Fatalf("%s: bad load expectation '%s'", at, expected)
				}
				if ok != want {
					t.Errorf("%s: load outcome: got ok=%t want ok=%t", at, ok, want)
				}
				continue
			}

			doc := docFor(t, &c, level)
			if kind == "schema" {
				got, ok := SchemaRef(c.input)
				if !ok {
					got = "-"
				}
				if got != expected {
					t.Errorf("%s: schema: got %q want %q", at, got, expected)
				}
				continue
			}
			if kind == "lost" {
				want, err := strconv.Atoi(expected)
				if err != nil {
					t.Fatalf("%s: bad lost count", at)
				}
				if got := doc.LostCount(); got != want {
					t.Errorf("%s: lost: got %d want %d", at, got, want)
				}
				continue
			}
			if kind == "count" {
				want, err := strconv.Atoi(expected)
				if err != nil {
					t.Fatalf("%s: bad count", at)
				}
				if got := doc.Count(query); got != want {
					t.Errorf("%s: count: got %d want %d", at, got, want)
				}
				// A status other than `-` pins the Read twin too.
				if r := doc.ReadCount(query); status != "-" && (r.Value != want || r.Status.String() != status) {
					t.Errorf("%s: ReadCount: got %d %v want %d %s", at, r.Value, r.Status, want, status)
				}
				continue
			}
			if kind == "instances" {
				if got := strings.Join(doc.Instances(query), "|"); got != expected {
					t.Errorf("%s: instances: got %q want %q", at, got, expected)
				}
				if r := doc.ReadInstances(query); status != "-" && (strings.Join(r.Value, "|") != expected || r.Status.String() != status) {
					t.Errorf("%s: ReadInstances: got %q %v want %q %s", at, r.Value, r.Status, expected, status)
				}
				continue
			}
			if kind == "children" {
				if got := strings.Join(doc.Children(query), "|"); got != expected {
					t.Errorf("%s: children: got %q want %q", at, got, expected)
				}
				if r := doc.ReadChildren(query); status != "-" && (strings.Join(r.Value, "|") != expected || r.Status.String() != status) {
					t.Errorf("%s: ReadChildren: got %q %v want %q %s", at, r.Value, r.Status, expected, status)
				}
				continue
			}
			if kind == "paths" {
				if got := strings.Join(doc.Paths(), "|"); got != expected {
					t.Errorf("%s: paths: got %q want %q", at, got, expected)
				}
				continue
			}
			if kind == "instance_paths" {
				if got := strings.Join(doc.InstancePaths(), "|"); got != expected {
					t.Errorf("%s: instance_paths: got %q want %q", at, got, expected)
				}
				continue
			}
			if kind == "comments" {
				if got := strings.Join(doc.Comments(query), "|"); got != expected {
					t.Errorf("%s: comments: got %q want %q", at, got, expected)
				}
				// A status other than `-` pins ReadComments too.
				if r := doc.ReadComments(query); status != "-" && (strings.Join(r.Value, "|") != expected || r.Status.String() != status) {
					t.Errorf("%s: ReadComments: got %q %v want %q %s", at, r.Value, r.Status, expected, status)
				}
				continue
			}

			var gotValue string
			var gotStatus Status
			var gotSlots []Status
			switch kind {
			case "int":
				r := doc.ReadInt(query)
				gotValue, gotStatus = strconv.FormatInt(r.Value, 10), r.Status
			case "float":
				r := doc.ReadFloat(query)
				gotValue, gotStatus = FormatFloat(r.Value), r.Status
			case "bool":
				r := doc.ReadBool(query)
				gotValue, gotStatus = strconv.FormatBool(r.Value), r.Status
			case "datetime":
				r := doc.ReadDateTime(query)
				gotValue, gotStatus = r.Value.String(), r.Status
			case "string":
				r := doc.ReadString(query)
				gotValue, gotStatus = tsvEscape(r.Value), r.Status
			case "raw":
				r := doc.ReadRaw(query)
				gotValue, gotStatus = tsvEscape(r.Value), r.Status
			case "rawinfo":
				r := doc.ReadRawInfo(query)
				gotValue, gotStatus = tsvEscape(r.Value), r.Status
			case "int[]":
				r := doc.ReadIntArray(query)
				gotSlots = r.Slots
				parts := make([]string, len(r.Value))
				for i, v := range r.Value {
					parts[i] = strconv.FormatInt(v, 10)
				}
				gotValue, gotStatus = strings.Join(parts, "|"), r.Status
			case "float[]":
				r := doc.ReadFloatArray(query)
				gotSlots = r.Slots
				parts := make([]string, len(r.Value))
				for i, v := range r.Value {
					parts[i] = FormatFloat(v)
				}
				gotValue, gotStatus = strings.Join(parts, "|"), r.Status
			case "bool[]":
				r := doc.ReadBoolArray(query)
				gotSlots = r.Slots
				parts := make([]string, len(r.Value))
				for i, v := range r.Value {
					parts[i] = strconv.FormatBool(v)
				}
				gotValue, gotStatus = strings.Join(parts, "|"), r.Status
			case "datetime[]":
				r := doc.ReadDateTimeArray(query)
				gotSlots = r.Slots
				parts := make([]string, len(r.Value))
				for i, v := range r.Value {
					parts[i] = v.String()
				}
				gotValue, gotStatus = strings.Join(parts, "|"), r.Status
			case "string[]":
				r := doc.ReadStringArray(query)
				gotSlots = r.Slots
				parts := make([]string, len(r.Value))
				for i, v := range r.Value {
					parts[i] = tsvEscape(v)
				}
				gotValue, gotStatus = strings.Join(parts, "|"), r.Status
			default:
				if !strings.HasPrefix(kind, "duration") && !strings.HasPrefix(kind, "size") {
					t.Fatalf("%s: unknown type '%s'", at, kind)
				}
				base, unit, decimal := unitType(kind)
				if base == "duration" {
					u, ok := DurationUnitFromSpelling(unit)
					if unit != "" && !ok {
						t.Fatalf("%s: bad duration unit %q", at, unit)
					}
					r := doc.ReadDuration(query, u)
					gotValue, gotStatus = strconv.FormatInt(r.Value.Milliseconds(), 10), r.Status
				} else {
					u, ok := SizeUnitFromSpelling(unit)
					if unit != "" && !ok {
						t.Fatalf("%s: bad size unit %q", at, unit)
					}
					r := doc.ReadSize(query, u, decimal)
					gotValue, gotStatus = strconv.FormatInt(r.Value, 10), r.Status
				}
			}
			if gotStatus.String() != status {
				t.Errorf("%s: status: got %s want %s", at, gotStatus, status)
			}
			if expected != "-" && gotValue != expected {
				t.Errorf("%s: value: got %q want %q", at, gotValue, expected)
			}
			// Optional 6th column: per-slot statuses, |-joined (needs col 5 set).
			if len(cols) > 5 {
				parts := make([]string, len(gotSlots))
				for i, st := range gotSlots {
					parts[i] = st.String()
				}
				if got := strings.Join(parts, "|"); got != cols[5] {
					t.Errorf("%s: slots: got %q want %q", at, got, cols[5])
				}
			}
		}
	})
}

func TestPathsEnumerationShape(t *testing.T) {
	defer testID(t, "dacx3")
	// Paths(): file order, deduplicated, non-bare segments quoted so every
	// path resolves. Same fixture is pinned in every runner.
	doc := Parse("a: 1\na.b: 2\n\"q n\": 3\nx:\n\tb: 4\nx.b: 5\n")
	got := doc.Paths()
	want := []string{"a", "a.b", "\"q n\"", "x", "x.b"}
	if len(got) != len(want) {
		t.Fatalf("paths: got %v want %v", got, want)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("paths: got %v want %v", got, want)
		}
	}
	for _, p := range got {
		if doc.Count(p) < 1 {
			t.Fatalf("emitted path does not resolve: %s", p)
		}
	}
	// QuoteSegment: same spelling both directions, injection-safe.
	if QuoteSegment("port") != "port" || QuoteSegment("q n") != "\"q n\"" || QuoteSegment("a.b") != "\"a.b\"" {
		t.Fatalf("QuoteSegment spelling drift")
	}
	if r := doc.ReadInt(QuoteSegment("q n")); r.Value != 3 || r.Status != Good {
		t.Fatalf("quoted segment read: %v %v", r.Value, r.Status)
	}
}

// spec.md says reads can run from several goroutines at once. Every read call
// over every corpus case, from 8 goroutines on a document nothing has read yet,
// so they race to build the lookup index, and each has to get the answers one
// goroutine got. The gate runs this one under -race too (2026101514324720),
// which sees an index put in place before it's whole.
func TestReadsFromSeveralGoroutines(t *testing.T) {
	defer testID(t, "de18k")
	type readCall func(d *Document) string
	for _, c := range loadCases(t) {
		one := Parse(c.input)
		queries := append([]string{""}, one.Paths()...)
		for n, line := range strings.Split(c.reads, "\n") {
			if q, _, ok := strings.Cut(line, "\t"); ok && n > 0 && q != "-" {
				queries = append(queries, q)
			}
		}
		var schema *Document
		if c.hasSchema {
			schema = Parse(c.schema)
		}
		calls := []readCall{
			func(d *Document) string { return show(d.ToCanonical()) },
			func(d *Document) string { return show(d.Paths(), d.InstancePaths(), d.Fields()) },
			func(d *Document) string { return show(d.Diagnostics(), d.LostCount(), d.ErrorCount()) },
			func(d *Document) string { s, ok, err := d.ToTextKeepLines(); return show(s, ok, err) },
		}
		if schema != nil {
			calls = append(calls, func(d *Document) string { return show(d.Validate(schema)) })
		}
		for _, q := range queries {
			calls = append(calls,
				func(d *Document) string { return show(d.ReadString(q), d.ReadRaw(q), d.ReadRawInfo(q)) },
				func(d *Document) string { return show(d.ReadInt(q), d.ReadFloat(q), d.ReadBool(q), d.ReadDateTime(q)) },
				func(d *Document) string {
					return show(d.ReadStringArray(q), d.ReadIntArray(q), d.ReadFloatArray(q), d.ReadBoolArray(q), d.ReadDateTimeArray(q))
				},
				func(d *Document) string {
					return show(d.ReadDuration(q, 0), d.ReadSize(q, 0, false), d.GetIntOr(q, 7), d.GetStringOr(q, "x"))
				},
				func(d *Document) string {
					return show(d.ReadCount(q), d.ReadInstances(q), d.ReadChildren(q), d.ReadChildFields(q))
				},
				func(d *Document) string {
					return show(d.ReadLine(q), d.ReadLines(q), d.ReadKind(q), d.ReadExists(q), d.ReadAuthoredName(q))
				},
				func(d *Document) string { return show(d.ReadComments(q), d.CheckSetPath(q)) },
			)
		}
		want := make([]string, len(calls))
		for i, call := range calls {
			want[i] = call(one)
		}
		shared := Parse(c.input)
		var wg sync.WaitGroup
		bad := make(chan string, 8)
		for g := 0; g < 8; g++ {
			wg.Add(1)
			go func(g int) {
				defer wg.Done()
				// Each starts at a different call, so the first reads differ.
				for k := range calls {
					i := (k + g*len(calls)/8) % len(calls)
					if got := calls[i](shared); got != want[i] {
						bad <- fmt.Sprintf("%s: goroutine %d, call %d: got %q want %q", c.name, g, i, got, want[i])
						return
					}
				}
			}(g)
		}
		wg.Wait()
		close(bad)
		for msg := range bad {
			t.Error(msg)
		}
	}
}

// show prints what a read gave, through its pointers, since Read.Raw is one
// and two reads never share an address.
func show(vs ...any) string {
	var b strings.Builder
	for _, v := range vs {
		showValue(&b, reflect.ValueOf(v))
		b.WriteByte(' ')
	}
	return b.String()
}

func showValue(b *strings.Builder, v reflect.Value) {
	switch v.Kind() {
	case reflect.Pointer, reflect.Interface:
		if v.IsNil() {
			b.WriteString("nil")
			return
		}
		b.WriteByte('&')
		showValue(b, v.Elem())
	case reflect.Struct:
		b.WriteByte('{')
		for i := 0; i < v.NumField(); i++ {
			showValue(b, v.Field(i))
			b.WriteByte(' ')
		}
		b.WriteByte('}')
	case reflect.Slice, reflect.Array:
		b.WriteByte('[')
		for i := 0; i < v.Len(); i++ {
			showValue(b, v.Index(i))
			b.WriteByte(' ')
		}
		b.WriteByte(']')
	default:
		fmt.Fprint(b, v)
	}
}

// setterSoup is the alphabet the setter round-trip fixture draws from: every
// character that means something to the tokenizer, plus a blank the load trims
// and a no-break space it does not. Same fixture in every runner, except the
// last entry: a Go string can hold bytes that are not UTF-8, which Rust cannot
// hold, Python refuses at save and C leaves to its caller.
var setterSoup = []string{"\"", "'", "\\", "#", ",", "[", "]", "\r", "\n", " ", "\t", "\u00a0", "a", "\xff"}

// soupInputs is every string of one and two characters over that alphabet, and
// the empty string.
func soupInputs() []string {
	out := []string{""}
	for _, a := range setterSoup {
		out = append(out, a)
		for _, b := range setterSoup {
			out = append(out, a+b)
		}
	}
	return out
}

// Digits past 32 bits read as the largest 32-bit number, a newer format, in
// every binding (20260926 item 9, 2026101514324705).
func TestFormatVersionCapsAt32Bits(t *testing.T) {
	defer testID(t, "dd6yj")
	if v, ok := FormatVersion("##    Format   4294967295\na: 1\n"); !ok || v != 4294967295 {
		t.Errorf("4294967295 read as %d", v)
	}
	// Read as this major until 2026101514324705, which made a file naming one
	// too big a beta file to `upgrade --from=2.0`.
	// if v, ok := FormatVersion("##    Format   4294967296\na: 1\n"); !ok || v != FormatMajor {
	// 	t.Errorf("4294967296 read as %d", v)
	// }
	if v, ok := FormatVersion("##    Format   4294967296\na: 1\n"); !ok || v != math.MaxUint32 {
		t.Errorf("4294967296 read as %d", v)
	}
}

// TestFormatNamesRead: the format constants agree with each other, and every
// name in the format table reads as its major after either stamp head. Rust's
// format_names_read checks the same.
func TestFormatNamesRead(t *testing.T) {
	defer testID(t, "dfdqw")
	current := fmt.Sprintf("%d.%d", FormatMajor, FormatMinor)
	if StampLine != StampHead+current {
		t.Errorf("StampLine %q", StampLine)
	}
	if last := FormatNames[len(FormatNames)-1]; last != [2]string{current, current} {
		t.Errorf("last row %v", last)
	}
	seen := map[string]bool{}
	for _, row := range FormatNames {
		name, format := row[0], row[1]
		if seen[name] {
			t.Errorf("%s twice", name)
		}
		if name != format && !seen[format] {
			t.Errorf("%s names %s before its row", name, format)
		}
		if strings.Split(name, "-")[0] != strings.Split(format, "-")[0] {
			t.Errorf("%s: %s is another number", name, format)
		}
		seen[name] = true
		major, _ := strconv.Atoi(strings.Split(name, ".")[0])
		// Only the stamps shcl wrote read; a pin's or an older format's name is ignored (2026120908123388).
		for _, head := range []string{StampHead, FormatLineHead} {
			text := "a: 1\n" + head + name + "\n"
			r := ReadFormatVersion(text)
			if name != current {
				if r.Status != NotFound {
					t.Errorf("%q: read %d %v line %d", text, r.Value, r.Status, r.Line)
				}
			} else if r.Value != major || r.Status != Good || r.Line != 2 || r.Raw == nil || *r.Raw != name {
				t.Errorf("%q: read %d %v line %d", text, r.Value, r.Status, r.Line)
			}
		}
	}
}

// TestAFileFormatComesFromItsStampAndMtime: a text's format comes from its
// stamp, then its mtime, and the newest format they leave. Rust's
// a_file_format_comes_from_its_stamp_and_mtime has the same rows. The mtimes
// are Unix seconds at UTC.
func TestAFileFormatComesFromItsStampAndMtime(t *testing.T) {
	defer testID(t, "dfgve")
	at := func(n int64) *int64 { return &n }
	plain := "a: 1\n"
	beta1 := "a: 1\n##    Format   3\n"
	cases := []struct {
		text  string
		mtime *int64
		want  string
	}{
		{plain, nil, "3.0"},
		{plain, at(1784505600), "1.0"},     // 2026-07-20
		{plain, at(1785758400), "1.1"},     // 2026-08-03 12:00, the day before
		{plain, at(1785715199), "1.0"},     // 2026-08-02 23:59:59
		{plain, at(1788220800), "2.0"},     // 2026-09-01
		{plain, at(1791590400), "3.0-a37"}, // 2026-10-10
		{plain, at(1793750400), "3.0"},     // 2026-11-04
		{plain, at(1782864000), "3.0"},     // 2026-07-01, before any format
		{plain, at(-1), "3.0"},
		{beta1, nil, "3.0"},
		{beta1, at(1790553600), "3.0-30d"}, // 2026-09-28
		{beta1, at(1792800000), "3.0-a65"}, // 2026-10-24
		{beta1, at(1792796400), "3.0-9ef"}, // 2026-10-23 23:00
		{beta1, at(1788220800), "3.0"},     // 2026-09-01, older than the stamp
		// A pin's or an older format's stamp is ignored, so the mtime decides (2026120908123388).
		{"## SHCL format 3.0-231\n", at(1784505600), "1.0"},
		{"\ufeff## SHCL format 2.0\na: 1\n", at(1794268800), "3.0"},
		{"##    Format   1\n", at(1794268800), "3.0"}, // 2026-11-10
		{"##    Format   1\n", at(1784505600), "1.0"},
		{"## SHCL format 3.0-zzz\n", at(1791158400), "3.0-a37"}, // 2026-10-05
		{"## SHCL format 1.2\n", at(1788220800), "2.0"},
		{"##    Format   3x\n", at(1788220800), "2.0"},
		{"## SHCL format 3.1\n", at(1788220800), ""},
		{"##    Format   4\n", nil, ""},
		{"a: ~~~\n##    Format   3\n~~~\n", at(1788220800), "2.0"},
	}
	for _, c := range cases {
		got, ok := FindFormat(c.text, c.mtime)
		if got != c.want || ok != (c.want != "") {
			t.Errorf("%q at %v: %q %v, want %q", c.text, c.mtime, got, ok, c.want)
		}
	}
	// Of FormatNames, only this format's stamp settles it; any other is ignored and the mtime decides (2026120908123388).
	for _, row := range FormatNames {
		text := "a: 1\n" + StampHead + row[0] + "\n"
		want := "1.0"
		if row[0] == "3.0" {
			want = row[1]
		}
		if got, ok := FindFormat(text, at(1784505600)); !ok || got != want {
			t.Errorf("%s: %q", row[0], got)
		}
	}
	// Day by day, a text without a stamp goes through every format in order.
	var own, seen []string
	for _, row := range FormatNames {
		if row[0] == row[1] {
			own = append(own, row[0])
		}
	}
	for day := int64(20648); day < 20770; day++ {
		f, _ := FindFormat(plain, at(day*86400+43200))
		if len(seen) == 0 || seen[len(seen)-1] != f {
			seen = append(seen, f)
		}
	}
	if !reflect.DeepEqual(seen, own) {
		t.Errorf("by day %v, want %v", seen, own)
	}
}

// TestAFileFormatComesFromItsTells: of the formats a text's stamp and mtime
// leave, the one whose rules refuse the fewest of its tells is its format,
// and a tie goes to the newest. Rust's a_file_format_comes_from_its_tells has
// the same rows. The mtimes are Unix seconds at UTC.
func TestAFileFormatComesFromItsTells(t *testing.T) {
	defer testID(t, "dfgwd")
	at := func(n int64) *int64 { return &n }
	sep1 := at(1788220800)  // 2026-09-01, 1.0 to 2.0
	sep28 := at(1790553600) // 2026-09-28, to 3.0-30d
	oct10 := at(1791590400) // 2026-10-10, to 3.0-a37
	oct20 := at(1792454400) // 2026-10-20, to 3.0-9ef
	nov10 := at(1794268800) // 2026-11-10, every format
	f3 := "a: 1\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n"
	f3b1 := "a: 1\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n"
	f2 := "a: 1\n#    Home     https://example.com/shcl\n#    Syntax   https://example.com/shcl/blob/main/project/spec.md\n"
	cases := []struct {
		text  string
		mtime *int64
		want  string
	}{
		{"a: [1, 2]\n", oct10, "2.0"},
		{"a: [1, 2]\n", nov10, "3.0"},
		{"a: 1, 2\n", nov10, "3.0-a37"},
		{"a: 1, 2\n", nil, "3.0-a37"},
		{"a: x,\n", nil, "3.0-a37"},
		{"a:\n\t* x\n\t* y\n", nov10, "3.0-a37"},
		{"s[\"p\"].h: 1\n", nil, "3.0-a37"},
		{"1a: x\n", nil, "3.0-a37"},
		{"h: x\r y\n", nil, "3.0-a37"},
		{"a: it's ok\n", oct20, "3.0-a37"},
		{"a: it's ok\n", nov10, "3.0"},
		{"a: \"it's\" ok\n", oct20, "3.0-9ef"},
		// Content newer than the mtime: every format left refuses it alike.
		{"a:\n\t- x\n", oct10, "3.0-a37"},
		{"s(p).h: 1\n", sep1, "2.0"},
		{"a: [1, 2]\nb:\n\t- x\n", oct10, "2.0"},
		{"a: 1, 2\nb: [3]\n", nil, "2.0"},
		{"a: 1, 2\nb:\n\t- x\n\t- y\n", nil, "3.0"},
		// The footers.
		{f3, nil, "3.0-1f8"},
		{f3, nov10, "3.0-1f8"},
		{f3b1, nov10, "3.0"},
		{f3b1, sep28, "3.0-30d"},
		{f2, nov10, "2.0"},
		{f2, at(1784505600), "1.0"}, // 2026-07-20
		// Not tells: read clean both ways, refused by every format, or in a
		// raw body.
		{"a: 'C:\\temp'\nb: \"x\\ty\"\nc: `q`\nd: 1,2\ne: 0o17\n", nil, "3.0"},
		{"a: 'C:\\temp'\n", sep1, "2.0"},
		{"b b: 1\ns[#0].h: 1\n- x\n", nil, "3.0"},
		{"c: [1, 2]\n\tx: 1\n", nil, "3.0"},
		{"a: ~~~\nb: 1, 2\n~~~\n", nil, "3.0"},
		// A whole stamp settles it.
		{"a: 1, 2\n## SHCL format 3.0\n", nil, "3.0"},
		{"\ufeffa: 1, 2\n", nov10, "3.0-a37"},
	}
	for _, c := range cases {
		if got, ok := FindFormat(c.text, c.mtime); !ok || got != c.want {
			t.Errorf("%q at %v: %q, want %q", c.text, c.mtime, got, c.want)
		}
	}
}

// TestAValueTheFormat3SyntaxRefusesIsATell: a bare value the format 3 value
// syntax refuses with E025, or one a backtick opens and doesn't close, read
// clean as text in every format to 3.0-a37, so it tells those apart from
// 3.0-9ef on. Rust's a_value_the_format_3_syntax_refuses_is_a_tell has the
// same rows. The mtimes are Unix seconds at UTC.
func TestAValueTheFormat3SyntaxRefusesIsATell(t *testing.T) {
	defer testID(t, "dfje5")
	at := func(n int64) *int64 { return &n }
	sep1 := at(1788220800)  // 2026-09-01, 1.0 to 2.0
	oct20 := at(1792454400) // 2026-10-20, to 3.0-9ef
	nov10 := at(1794268800) // 2026-11-10, every format
	cases := []struct {
		text  string
		mtime *int64
		want  string
	}{
		{"a: x\"y\n", nov10, "3.0-a37"},
		{"a: x\"y\n", nil, "3.0-a37"},
		{"a: x\"y\n", sep1, "2.0"},
		{"a: O' Brien\n", nov10, "3.0-a37"},
		{"a: x\ty\n", nov10, "3.0-a37"},
		{"a: x]y\n", nov10, "3.0-a37"},
		{"a: b c: d\n", nov10, "3.0-a37"},
		{"a: x`y\n", nov10, "3.0-a37"},
		{"a: `q\n", nov10, "3.0-a37"},
		{"s:\n\ta: x\"y # c\n", nov10, "3.0-a37"},
		{"a: z, x\"y\n", nov10, "3.0-a37"},
		{"a: x\"y\nb: it's\n", oct20, "3.0-a37"},
		// One tell each way ties, and the tie goes to the newest.
		{"a: x\"y\nb:\n\t- z\n", nov10, "3.0"},
		// Not tells.
		{"a: \"q\n", nov10, "3.0"},
		{"a: 'q\n", nov10, "3.0"},
		{"a: \"x\" y\n", nov10, "3.0"},
		{"a: [x\"y, z]\n", nov10, "3.0"},
		{"s: p\ns(p).h: x\"y\n", nov10, "3.0"},
		{"a:\n\t- x\"y\n", nov10, "3.0"},
		{"x\"y: 1\n", nov10, "3.0"},
	}
	for _, c := range cases {
		if got, ok := FindFormat(c.text, c.mtime); !ok || got != c.want {
			t.Errorf("%q at %v: %q, want %q", c.text, c.mtime, got, c.want)
		}
	}
}

// TestAValueOf2QuotedRunsIsATell: a value a quote opens and the same quote
// ends, with text between 2 quoted runs, such as `"x" "y"`, read whole in 1.0
// to 2.0, and 3.0-1f8 on refuse it (E017), so it tells them apart. Rust's
// a_value_of_2_quoted_runs_is_a_tell has the same rows. The mtimes are Unix
// seconds at UTC.
func TestAValueOf2QuotedRunsIsATell(t *testing.T) {
	defer testID(t, "dfjsa")
	at := func(n int64) *int64 { return &n }
	sep1 := at(1788220800)  // 2026-09-01, 1.0 to 2.0
	oct20 := at(1792454400) // 2026-10-20, to 3.0-9ef
	nov10 := at(1794268800) // 2026-11-10, every format
	cases := []struct {
		text  string
		mtime *int64
		want  string
	}{
		{"a: \"x\" \"y\"\n", nov10, "2.0"},
		{"a: \"x\" \"y\"\n", nil, "2.0"},
		{"a: \"x\" \"y\"\n", oct20, "2.0"},
		{"a: \"x\" \"y\"\n", sep1, "2.0"},
		{"a: 'x' 'y'\n", nov10, "2.0"},
		{"a: \"x\"\"y\"\n", nov10, "2.0"},
		{"a: \"x\" \"y\" \"z\"\n", nov10, "2.0"},
		{"a: \"x\" \"y #c\"\n", nov10, "2.0"},
		{"a: \"x, y\" \"z\"\n", nov10, "2.0"},
		{"a: \"x\\\" \"y\"\n", nov10, "2.0"},
		{"a: z, \"x\" \"y\"\n", nov10, "2.0"},
		{"s:\n\ta: \"x\" \"y\"  # c\n", nov10, "2.0"},
		{"a:\n\t* \"x\" \"y\"\n", nov10, "2.0"},
		{"a: \"x\" \"y\"\nb: x\"y\n", nov10, "2.0"},
		// An apostrophe the pins read as the close, which 2.x read escaped.
		{"a: 't\\'wo'\n", nov10, "2.0"},
		// One tell each way ties, and the tie goes to the newest.
		{"a: \"x\" \"y\"\nb:\n\t- z\n", nov10, "3.0"},
		// Not tells.
		{"a: \"x\" y\n", nov10, "3.0"},
		{"a: \"x\"y\n", nov10, "3.0"},
		{"a: \"x\" 'y'\n", nov10, "3.0"},
		{"a: \"x\" \"y\n", nov10, "3.0"},
		{"a: \"x\" \"y\\\"\n", nov10, "3.0"},
		{"a: \"x\" \"y\", \"q\n", nov10, "3.0"},
		{"a:\n\t- \"x\" \"y\"\n", nov10, "3.0"},
		{"\"x\" \"y\": 1\n", nov10, "3.0"},
		// The pins read these, so they're the format 3 value syntax's own
		// tells, a backtick and a `*` item.
		{"a: `x` \"y\"\n", nov10, "3.0-a37"},
		{"a:\n\t* \"t\\\"wo\"\n", nov10, "3.0-a37"},
	}
	for _, c := range cases {
		if got, ok := FindFormat(c.text, c.mtime); !ok || got != c.want {
			t.Errorf("%q at %v: %q, want %q", c.text, c.mtime, got, c.want)
		}
	}
}

// TestAQuotedValueWithABackslashPairIsATell: a quoted value with a backslash
// pair that 1.0 to 3.0-a37 read as an escape, such as `"t\"wo"`, read clean
// there, and 3.0-9ef on refuse it (E017), so it tells them apart. Rust's
// a_quoted_value_with_a_backslash_pair_is_a_tell has the same rows. The
// mtimes are Unix seconds at UTC.
func TestAQuotedValueWithABackslashPairIsATell(t *testing.T) {
	defer testID(t, "dfjt6")
	at := func(n int64) *int64 { return &n }
	sep1 := at(1788220800)  // 2026-09-01, 1.0 to 2.0
	oct20 := at(1792454400) // 2026-10-20, to 3.0-9ef
	nov10 := at(1794268800) // 2026-11-10, every format
	cases := []struct {
		text  string
		mtime *int64
		want  string
	}{
		{"a: \"t\\\"wo\"\n", nov10, "3.0-a37"},
		{"a: \"t\\\"wo\"\n", nil, "3.0-a37"},
		{"a: \"t\\\"wo\"\n", oct20, "3.0-a37"},
		{"a: \"t\\\"wo\"\n", sep1, "2.0"},
		{"a: \"a\\\" b\"\n", nov10, "3.0-a37"},
		{"a: \"\\\"\\\"\"\n", nov10, "3.0-a37"},
		{"s:\n\ta: \"t\\\"wo\"  # c\n", nov10, "3.0-a37"},
		{"a:\n\t* \"t\\\"wo\"\n", nov10, "3.0-a37"},
		// 2 tells against 3.0-9ef on and one against 3.0-1f8 on.
		{"a: \"t\\\"wo\"\nb: \"x\" \"y\"\n", nov10, "2.0"},
		// One tell each way ties, and the tie goes to the newest.
		{"a: \"t\\\"wo\"\nb:\n\t- z\n", nov10, "3.0"},
		// Not tells.
		{"a: \"t\\\\\"\n", nov10, "3.0"},
		{"a: \"t\\\"wo\n", nov10, "3.0"},
		{"a: \"t\\\"wo\" x\n", nov10, "3.0"},
		{"a: 't\\'wo\n", nov10, "3.0"},
	}
	for _, c := range cases {
		if got, ok := FindFormat(c.text, c.mtime); !ok || got != c.want {
			t.Errorf("%q at %v: %q, want %q", c.text, c.mtime, got, c.want)
		}
	}
}

// TestAFileFormatReadsThroughAStampMtimeAndBodyThatDisagree: every pairing of
// a stamp, an mtime and a body whose tells disagree reads as the design doc's
// 4 steps give it, from tables written here rather than the library's. Then
// the files a writer could really leave, with the format that wrote each.
// Rust's a_file_format_reads_through_a_stamp_mtime_and_body_that_disagree has
// the same rows. The mtimes are Unix seconds at UTC.
func TestAFileFormatReadsThroughAStampMtimeAndBodyThatDisagree(t *testing.T) {
	defer testID(t, "dfj91")
	at := func(n int64) *int64 { return &n }
	formats := []string{
		"1.0", "1.1", "2.0", "3.0-1f8", "3.0-30d", "3.0-b10", "3.0-f8e", "3.0-a37", "3.0-9ef",
		"3.0-a65", "3.0",
	}
	f2 := "#    Syntax   https://example.com/shcl/blob/main/project/spec.md\n"
	f1f8 := "##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n"
	fb1 := "##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n"
	// The stamp line, and the formats it leaves, oldest first. Empty for a
	// newer format's, which reads as none. A stamp shcl never wrote, as a pin's or an older format's, is ignored, so it leaves them all (2026120908123388).
	stamps := [][2]string{
		{"", "11111111111"},
		{"##    Format   1\n", "11111111111"},
		{"##    Format   2\n", "11111111111"},
		{"##    Format   3\n", "00011111111"},
		{"## SHCL format 2.0\n", "11111111111"},
		{"## SHCL format 3.0-871\n", "11111111111"},
		{"## SHCL format 3.0-a37\n", "11111111111"},
		{"## SHCL format 3.0-ea0\n", "11111111111"},
		{"## SHCL format 3.0\n", "00000000001"},
		{"## SHCL format 3.0-zzz\n", "11111111111"},
		{"## SHCL format 1.2\n", "11111111111"},
		{"##    Format   3x\n", "11111111111"},
		{"## SHCL format 3.1\n", ""},
	}
	// The mtime, and the newest format it leaves. One that would leave none
	// is ignored, so it leaves them all.
	mtimes := []struct {
		mtime  *int64
		newest int
	}{
		{nil, 10},
		{at(-1), 10},
		{at(1783987199), 10}, // 2026-07-13 23:59:59, before any format
		{at(1783987200), 0},  // 2026-07-14, the day before 1.0
		{at(1785715199), 0},
		{at(1785715200), 1}, // 2026-08-03
		{at(1787615999), 1},
		{at(1787616000), 2}, // 2026-08-25
		{at(1790121599), 2},
		{at(1790121600), 3}, // 2026-09-23
		{at(1790207999), 3},
		{at(1790208000), 4}, // 2026-09-24
		{at(1790726400), 5}, // 2026-09-30
		{at(1790899200), 6}, // 2026-10-02
		{at(1790985600), 7}, // 2026-10-03
		{at(1791849599), 7},
		{at(1791849600), 8}, // 2026-10-13
		{at(1792799999), 8},
		{at(1792800000), 9}, // 2026-10-24
		{at(1793750399), 9},
		{at(1793750400), 10}, // 2026-11-04
		{at(4102444800), 10}, // 2100-01-01
	}
	// The body, and how many of its lines each format refuses or reads as
	// binding nothing, plus a footer its init didn't write.
	bodies := [][2]string{
		{"a: 1\n", "00000000000"},
		{"a: 1, 2\n", "00000000111"},
		{"a:\n\t* x\n", "00000000111"},
		{"a: [1, 2]\n", "00011111000"},
		{"a:\n\t- x\n", "11111111000"},
		{"a: it's ok\n", "00000000100"},
		{"a: 1\n" + f2, "10011111111"},
		{"a: 1\n" + f1f8, "11101111111"},
		{"a: 1\n" + fb1, "11110000000"},
		// A tie goes to the newest, and one line more decides it.
		{"a: 1, 2\nb:\n\t- x\n", "11111111111"},
		{"a: 1, 2\nb: 3, 4\nc:\n\t- x\n", "11111111222"},
		{"a:\n\t- x\nb:\n\t- y\nc: 1, 2\n", "22222222111"},
		{"a: [1, 2]\nb: it's\n", "00011111100"},
		{"a: 1, 2\n" + fb1, "11110000111"},
	}
	for _, s := range stamps {
		for _, m := range mtimes {
			for _, b := range bodies {
				text := b[0] + s[0]
				want := ""
				if s[1] != "" {
					var byStamp, byMtime []int
					for f := range formats {
						if s[1][f] == '1' {
							byStamp = append(byStamp, f)
							if f <= m.newest {
								byMtime = append(byMtime, f)
							}
						}
					}
					left := byMtime
					if len(left) == 0 {
						left = byStamp
					}
					best := left[0]
					for _, f := range left[1:] {
						if b[1][f] <= b[1][best] {
							best = f
						}
					}
					want = formats[best]
				}
				if got, ok := FindFormat(text, m.mtime); got != want || ok != (want != "") {
					t.Errorf("%q at %v: %q %v, want %q", text, m.mtime, got, ok, want)
				}
			}
		}
	}
	// What a writer could leave: the text, the mtime, the format that wrote
	// it, and the format it reads as.
	oct10 := at(1791590400) // 2026-10-10
	oct20 := at(1792454400) // 2026-10-20
	nov20 := at(1795132800) // 2026-11-20
	y2020 := at(1577836800) // before any format
	real := []struct {
		text  string
		mtime *int64
		wrote string
		reads string
	}{
		// Read right, by one line or one second.
		{"a: x\nb: 1, 2\nc: y\n", nov20, "3.0-a37", "3.0-a37"},
		{"a: 1\n", at(1791849599), "3.0-a37", "3.0-a37"},
		{"a: 1\n", at(1791849600), "3.0-9ef", "3.0-9ef"},
		{"a: 1\n##    Format   3\n" + fb1, at(1790726399), "3.0-30d", "3.0-30d"},
		{"a: 1\n##    Format   3\n" + f1f8, nov20, "3.0-1f8", "3.0-1f8"},
		{"a: [1, 2]\n" + f2, nov20, "2.0", "2.0"},
		// Read as another format, since nothing in the file tells them apart.
		{"a: 'C:\\temp'\n", nil, "2.0", "3.0"},
		{"a: [1, 2]\n", nov20, "3.0-a37", "3.0"},
		{"a: 1, 2\n", y2020, "2.0", "3.0-a37"},
		{"a: 1\n##    Format   3\n" + fb1, at(1788220800), "3.0-b10", "3.0"},
		// A hand-typed 2.0 stamp is ignored (2026120908123388).
		{"a:\n\t- x\n## SHCL format 2.0\n", nil, "3.0", "3.0"},
		{"a: it's ok\n", oct20, "3.0", "3.0-a37"},
		{"a: 1, 2\n", oct10, "2.0", "3.0-a37"},
	}
	for _, r := range real {
		if got, ok := FindFormat(r.text, r.mtime); !ok || got != r.reads {
			t.Errorf("%q at %v, written in %s: %q, want %q", r.text, r.mtime, r.wrote, got, r.reads)
		}
	}
}

// TestStampReadsSayWhy: the Format and Schema lines read with a status, so an
// unstamped file and a damaged stamp read apart, and the load's H006 and H007
// hints say the same as the Format read on every row. Rust's
// stamp_reads_say_why has the same rows.
func TestStampReadsSayWhy(t *testing.T) {
	defer testID(t, "ddqh9")
	formats := []struct {
		text   string
		value  int
		status Status
		line   int
		hint   string
	}{
		{"a: 1\n", 0, NotFound, 0, ""},
		{"a: 1\n##    Format   3\n", 3, Good, 2, ""},
		{"##    Format   4\na: 1\n", 4, Good, 1, "H006"},
		// A stamp shcl never wrote is ignored, and H007 is no longer given (2026120908123388).
		{"a: 1\n##    Format   2\n", 0, NotFound, 0, ""},
		{"a: 1\n##    Format   3x\n", 0, BadType, 2, ""},
		{"a: 1\n##    Format\n", 0, Empty, 2, ""},
		{"a: 1\n##    Format   \n", 0, Empty, 2, ""},
		{"##    Format   x\n##    Format   2\n", 0, BadType, 1, ""},
		{"note: ~~~\n##    Format   4\n~~~\n", 0, NotFound, 0, ""},
		{"a: 1\n##    Format  3\n", 0, NotFound, 0, ""},
		{"\ufeff##    Format   5\n", 5, Good, 1, "H006"},
		// Was this major and no hint until 2026101514324705.
		// {"##    Format   4294967296\n", FormatMajor, Good, 1, ""},
		{"##    Format   4294967296\n", math.MaxUint32, Good, 1, "H006"},
		{"a:\n\t##    Format   1\n\tb: 1\n", 0, NotFound, 0, ""},
		// A refused line led by a fence character takes its block, as it does
		// in the parser (2026101514324701).
		{"~x: ```\n\tb\n\t```\n##    Format   4\n", 4, Good, 4, "H006"},
		{"`y: ```\n##    Format   4\n```\n", 0, NotFound, 0, ""},
		// The highest of several decides, wherever it is (2026110312163203).
		{"##    Format   3\np: x\n##    Format   4\n", 4, Good, 3, "H006"},
		{"##    Format   5\n##    Format   4\n", 5, Good, 1, "H006"},
		{"##    Format   2\n##    Format   4\n##    Format   3\n", 4, Good, 2, "H006"},
		// The format's MAJOR.MINOR form, the stamp a save writes, and a pin's
		// name read as their major (2026111702033119).
		{"a: 1\n##    Format   3.0\n", 3, Good, 2, ""},
		{"a: 1\n## SHCL format 3.0\n", 3, Good, 2, ""},
		{"## SHCL format 3.0-a37\na: 1\n", 0, NotFound, 0, ""},
		{"## SHCL format 4.2\n", 4, Good, 1, "H006"},
		{"a:\n\t## SHCL format 2.0\n\tb: 1\n", 0, NotFound, 0, ""},
		{"## SHCL format 1.1\n## SHCL format 3.0\n", 3, Good, 2, ""},
		{"## SHCL format 4294967296.0\n", math.MaxUint32, Good, 1, "H006"},
		{"a: 1\n## SHCL format\n", 0, Empty, 2, ""},
		{"a: 1\n## SHCL format 3.\n", 0, BadType, 2, ""},
		// A carriage return after the indent is a blank, as in the parser
		// (2026111809400100).
		{"a: 1\n\r##    Format   4\n", 4, Good, 2, "H006"},
		{"a:\n\t\r## SHCL format 3.0\n\tb: 1\n", 3, Good, 2, ""},
		{"a: 1\n##    Format   3.0-\n", 0, BadType, 2, ""},
		{"a: 1\n## SHCL format 3.0-A37\n", 0, BadType, 2, ""},
		{"a: 1\n## SHCL format .0\n", 0, BadType, 2, ""},
		{"a: 1\n## SHCL format 3-a37\n", 0, BadType, 2, ""},
		{"note: ~~~\n## SHCL format 4.0\n~~~\n", 0, NotFound, 0, ""},
		{"a: 1\n## SHCL Format 3.0\n", 0, NotFound, 0, ""},
		// A newer minor of this major is a newer format, and the highest
		// minor decides (2026111702033137).
		{"a: 1\n## SHCL format 3.1\n", 3, Good, 2, "H006"},
		{"a: 1\n##    Format   3.1-x9\n", 3, Good, 2, "H006"},
		{"## SHCL format 3.0\n## SHCL format 3.1\n", 3, Good, 2, "H006"},
		{"## SHCL format 3.1\n##    Format   3\n", 3, Good, 1, "H006"},
		{"## SHCL format 3.99999999999\n", 3, Good, 1, "H006"},
		{"## SHCL format 3.00\n", 0, NotFound, 0, ""},
	}
	for _, c := range formats {
		r := ReadFormatVersion(c.text)
		if r.Value != c.value || r.Status != c.status || r.Line != c.line {
			t.Errorf("%q: read %d %v line %d", c.text, r.Value, r.Status, r.Line)
		}
		if v, ok := FormatVersion(c.text); ok != (c.status == Good) || v != c.value {
			t.Errorf("%q: FormatVersion gave %d %v", c.text, v, ok)
		}
		var got []string
		for _, d := range Parse(c.text).Diagnostics() {
			if d.Code == "H006" || d.Code == "H007" {
				got = append(got, fmt.Sprintf("%s@%d", d.Code, d.Line))
			}
		}
		want := ""
		if c.hint != "" {
			want = fmt.Sprintf("%s@%d", c.hint, c.line)
		}
		if strings.Join(got, ",") != want {
			t.Errorf("%q: hints %v, want %q", c.text, got, want)
		}
	}
	schemas := []struct {
		text   string
		value  string
		status Status
		line   int
	}{
		{"a: 1\n", "", NotFound, 0},
		{"##    Schema   ./s.shcl\n", "./s.shcl", Good, 1},
		{"##    Schema\na: 1\n", "", Empty, 1},
		{"##    Schema   \n##    Schema   b.shcl\n", "b.shcl", Good, 2},
		{"x: ~~~\n##    Schema   a\n~~~\n", "", NotFound, 0},
		{"`y: ```\n\t##    Schema   a\n\t```\n", "", NotFound, 0},
		{"~x: ```\n\tb\n\t```\n##    Schema   a\n", "a", Good, 4},
		{"a: 1\n \r##    Schema   a\n", "a", Good, 2},
	}
	for _, c := range schemas {
		r := ReadSchemaRef(c.text)
		if r.Value != c.value || r.Status != c.status || r.Line != c.line {
			t.Errorf("%q: read %q %v line %d", c.text, r.Value, r.Status, r.Line)
		}
		if v, ok := SchemaRef(c.text); ok != (c.status == Good) || v != c.value {
			t.Errorf("%q: SchemaRef gave %q %v", c.text, v, ok)
		}
	}
}

// TestStampHintsQuoteDigits: the H006 and H007 hints quote the Format number
// as written, leading zeros and all, while the read keeps its 32-bit cap. A
// long one is cut the way any value in a message is (2026101514324705). Rust's
// stamp_hints_quote_digits has the same rows.
func TestStampHintsQuoteDigits(t *testing.T) {
	defer testID(t, "de0zp")
	zeros := func(n int) string { return strings.Repeat("0", n) }
	rows := []struct {
		text  string
		value int
		code  string
		line  int
		shown string
	}{
		{"##    Format   4\n", 4, "H006", 1, "4"},
		{"##    Format   4294967296\n", math.MaxUint32, "H006", 1, "4294967296"},
		{"##    Format   99999999999\n", math.MaxUint32, "H006", 1, "99999999999"},
		{"##    Format   0004\n", 4, "H006", 1, "0004"},
		// An older format's stamp is ignored and gets no H007 since 2026120908123388.
		// {"a: 1\n##    Format   02\n", 2, "H007", 2, "02"},
		{"##    Format   1" + zeros(200) + "\n", math.MaxUint32, "H006", 1, "1" + zeros(99) + "..." + zeros(100) + " (201 chars)"},
	}
	for _, c := range rows {
		if v := ReadFormatVersion(c.text).Value; v != c.value {
			t.Errorf("%q: read %d", c.text, v)
		}
		word := "newer"
		if c.code == "H007" {
			word = "older"
		}
		want := fmt.Sprintf("the file names format %s, %s than this reader's format %d.%d,", c.shown, word, FormatMajor, FormatMinor)
		var hints []Diagnostic
		for _, d := range Parse(c.text).Diagnostics() {
			if d.Code == "H006" || d.Code == "H007" {
				hints = append(hints, d)
			}
		}
		if len(hints) != 1 || hints[0].Code != c.code || hints[0].Line != c.line || !strings.HasPrefix(hints[0].Message, want) {
			t.Errorf("%q: hints %+v, want %s on line %d starting %q", c.text, hints, c.code, c.line, want)
		}
	}
}

// TestE003QuotesTheIndexAsWritten: E003 names the index as written, leading
// zeros, a sign and all, as the H006 hint quotes a Format number. One past
// u64 reads as the largest, and the message used to name that
// (2026110613470313). Rust's e003_quotes_the_index_as_written has the same
// rows.
func TestE003QuotesTheIndexAsWritten(t *testing.T) {
	defer testID(t, "dez5c")
	long := "1" + strings.Repeat("0", 200)
	rows := []struct{ index, shown string }{
		{"99999999999999999999999", "99999999999999999999999"},
		{"007", "007"},
		{"+1", "+1"},
		{"1", "1"},
		{long, "1" + strings.Repeat("0", 99) + "..." + strings.Repeat("0", 100) + " (201 chars)"},
	}
	for _, c := range rows {
		text := "c: x\nc(" + c.index + ").d: 2\n"
		diags := Parse(text).Diagnostics()
		want := "no instance " + c.shown + " of 'c'"
		if len(diags) != 1 || diags[0].Line != 2 || diags[0].Code != "E003" || diags[0].Message != want {
			t.Errorf("%q: diagnostics %+v, want E003 on line 2 %q", text, diags, want)
		}
	}
}

// TestSettersWriteOnlyWhatReadsBack: a setter writes only what reads back. Each
// one builds its text through the emitter and hands it to the tokenizer before
// the document is touched, so for every input either the call refuses and the
// document is byte-identical, or the canonical text reloads to itself and the
// read gives the value back. Twelve review items were one setter's own trim,
// carriage-return or `#` rule disagreeing with the parser's. Every accepted
// write also goes into one document that is saved and loaded back at the end,
// since the file tier checks what an in-memory reload does not: a setter once
// took bytes the save wrote and the next load refused. Same fixture in every
// runner.
func TestSettersWriteOnlyWhatReadsBack(t *testing.T) {
	defer testID(t, "dcb7x")
	all := Parse("")
	slot := 0
	for _, s := range soupInputs() {
		for kind := 0; kind < 6; kind++ {
			doc := Parse("k: 1\n")
			before := doc.ToCanonical()
			set := func(d *Document, p string) SetStatus {
				switch kind {
				case 0:
					return d.SetString(p, s)
				case 1:
					return d.SetLiteral(p, s)
				case 2:
					return d.SetComment(p, s)
				case 3:
					return d.SetRaw(p, s, "t")
				case 4:
					return d.SetRaw(p, "body", s)
				}
				return d.SetStringArray(p, []string{"x", s})
			}
			applied := set(doc, "k") == SetOk
			if applied {
				slot++
				if set(all, "k"+strconv.Itoa(slot)) != SetOk {
					t.Fatalf("slot %d refused what k took (setter %d, input %q)", slot, kind, s)
				}
			}
			if !applied {
				if doc.ToCanonical() != before {
					t.Fatalf("a refused write changed the document (setter %d, input %q)", kind, s)
				}
				continue
			}
			text := doc.ToCanonical()
			back := Parse(text)
			if back.ToCanonical() != text {
				t.Fatalf("written text is not a fixpoint (setter %d, input %q):\n%s", kind, s, text)
			}
			if !reflect.DeepEqual(back.Instances("k"), doc.Instances("k")) {
				t.Fatalf("the value read differs after a reload (setter %d, input %q):\n%s", kind, s, text)
			}
			switch kind {
			case 0:
				if r := back.ReadString("k"); r.Value != s {
					t.Fatalf("string %q: got %q", s, r.Value)
				}
			case 2:
				// A comment has no accessor of its own, so the oracle is the
				// text: whatever the load would keep of what was handed in has
				// to be in the document, not a shortened form of it.
				if !strings.Contains(text, strings.TrimRight(s, " \t\r")) {
					t.Fatalf("the comment handed in is not in the document (%q):\n%s", s, text)
				}
			case 3, 4:
				bv, bs := back.GetRaw("k")
				dv, ds := doc.GetRaw("k")
				if bv != dv || bs != ds {
					t.Fatalf("raw body %q: got %q %v, want %q %v", s, bv, bs, dv, ds)
				}
				if back.ReadRawInfo("k").Value != doc.ReadRawInfo("k").Value {
					t.Fatalf("raw info %q: got %q", s, back.ReadRawInfo("k").Value)
				}
			case 5:
				if got := back.ReadStringArray("k").Value; !reflect.DeepEqual(got, []string{"x", s}) {
					t.Fatalf("array %q: got %q", s, got)
				}
			}
		}
		// The same rule for a name: whatever QuoteSegment writes has to come
		// back as one segment holding that name, or the write is refused.
		path := QuoteSegment(s)
		doc := Parse("k: 1\n")
		before := doc.ToCanonical()
		applied := doc.SetString(path, "v") == SetOk
		if applied && all.SetString(path, "v") != SetOk {
			t.Fatalf("the name %q was refused the second time", s)
		}
		if !applied {
			if doc.ToCanonical() != before {
				t.Fatalf("a refused name write changed the document (%q)", s)
			}
			continue
		}
		text := doc.ToCanonical()
		back := Parse(text)
		if back.ToCanonical() != text {
			t.Fatalf("name %q is not a fixpoint:\n%s", s, text)
		}
		if r := back.ReadString(path); r.Value != "v" {
			t.Fatalf("name %q did not read back:\n%s", s, text)
		}
	}
	f := filepath.Join(t.TempDir(), "all.shcl")
	if err := all.SaveFile(f); err != nil {
		t.Fatalf("every accepted write together would not save: %v", err)
	}
	back, st := LoadFile(f)
	if st != FileClean {
		t.Fatalf("every accepted write together loaded %v", st)
	}
	if back.ToCanonical() != all.ToCanonical() {
		t.Fatalf("every accepted write together changed on a save and load")
	}
}

// A setter's status agrees with CheckSetPath over the setter soup: a path
// reason is what CheckSetPath gives for that path, a value reason comes with a
// path that checks Ok, and a refusal writes nothing. Rust runs the same
// property over its structural fuzz soup (ddq66); Go has no fuzz harness,
// so the soup is the setter alphabet, through the value and the path both.
func TestSetterStatusAgreesWithThePathCheck(t *testing.T) {
	defer testID(t, "ddq7v")
	text := "a:\n\tb: 1\nports: [80, 443]\nsec:\n\tx: 1\nport: 1\nport: 2\n"
	pathReasons := map[SetStatus]bool{
		SetBadPath:     true,
		SetValueInPath: true,
		SetWildcard:    true,
		SetNoSuchIndex: true,
		SetTooDeep:     true,
		SetMultiple:    true,
		SetUnderArray:  true,
	}
	seen := map[SetStatus]bool{}
	step := 0
	for _, v := range soupInputs() {
		paths := []string{"a.b", "new.k", "a.b.kid", "a(*).b", "a(7).b", "a..x", "port", "ports.x", "sec", "sec.x", "a.b: 1", QuoteSegment(v) + ".k", "a(" + v + ").k"}
		for _, path := range paths {
			doc := Parse(text)
			checked := doc.CheckSetPath(path)
			before := doc.ToCanonical()
			op := step % 10
			step++
			var got SetStatus
			switch op {
			case 0:
				got = doc.SetInt(path, 7)
			case 1:
				got = doc.SetString(path, v)
			case 2:
				got = doc.SetLiteral(path, v)
			case 3:
				got = doc.SetComment(path, v)
			case 4:
				got = doc.SetRaw(path, v, v)
			case 5:
				got = doc.SetIntArray(path, []int64{1, 2})
			case 6:
				f := 1.5
				if len(v)%2 == 0 {
					f = math.NaN()
				}
				got = doc.SetFloat(path, f)
			case 7:
				got = doc.SetLiteralDefault(path, v)
			case 8:
				got = doc.SetIntArrayDefault(path, []int64{3})
			default:
				got = doc.SetEmpty(path)
			}
			seen[got] = true
			want := SetOk
			if pathReasons[got] {
				want = got
			}
			if checked != want {
				t.Fatalf("op %d at %q with %q gave %v, CheckSetPath %v", op, path, v, got, checked)
			}
			if got != SetOk && doc.ToCanonical() != before {
				t.Fatalf("op %d at %q with %q gave %v and wrote", op, path, v, got)
			}
		}
	}
	// Guard: the soup still reaches path and value reasons both.
	for _, want := range []SetStatus{SetOk, SetBadPath, SetValueInPath, SetWildcard, SetNoSuchIndex, SetMultiple, SetUnderArray, SetHasChildren, SetNotFinite, SetBadRawInfo, SetBadRawBody, SetBadComment, SetNotOneValue, SetNotUtf8} {
		if !seen[want] {
			t.Errorf("never saw %v", want)
		}
	}
}

// seqGen is the sequence fixture's generator: xorshift64* on a fixed seed, so
// every runner builds the same documents and the same steps.
type seqGen struct{ s uint64 }

func (g *seqGen) below(n int) int {
	x := g.s
	x ^= x >> 12
	x ^= x << 25
	x ^= x >> 27
	g.s = x
	return int((x * 0x2545F4914F6CDD1D) % uint64(n))
}

var seqNames = []string{"a", "b", "m"}

// doc builds a small document out of the lines that have comments and blanks
// somewhere a later step can move them: comments at every depth, empty and
// reopened blocks, a same-line fence with a comment after an empty binding, and
// misplaced lines kept as written, one of them among a list's elements.
func (g *seqGen) doc() string {
	var out strings.Builder
	depth := 0
	for n := 1 + g.below(10); n > 0; n-- {
		switch g.below(6) {
		case 0:
			depth = 0
		case 1:
			if depth > 0 {
				depth--
			}
		case 2:
			if depth < 3 {
				depth++
			}
		}
		ind := strings.Repeat("\t", depth)
		name := seqNames[g.below(3)]
		switch g.below(10) {
		case 0:
			out.WriteString(ind + "# c" + strconv.Itoa(g.below(3)))
		case 1:
		case 2:
			out.WriteString(ind + name + ":")
		case 3:
			out.WriteString(ind + name + ": " + strconv.Itoa(g.below(3)))
		case 4:
			out.WriteString(ind + name + ": ```x  # t\n" + ind + "\tbody\n" + ind + "\t```")
		case 5:
			out.WriteString(ind + name + ": " + strconv.Itoa(g.below(3)) + "  # t")
		case 6:
			out.WriteString(ind + name + "." + name + ": 1")
		case 7:
			out.WriteString(ind + " " + name + ": " + strconv.Itoa(g.below(3)))
		case 8:
			out.WriteString(ind + name + ":\n" + ind + "\t- 1\n" + ind + " x: 1\n" + ind + "\t- 2")
		default:
			out.WriteString(ind + "\t# deep")
		}
		out.WriteString("\n")
	}
	return out.String()
}

// placed: a line refused only for where it sits, as one code. An edit around
// it can change which it gets, and it stays kept either way. Removing the
// field before an E008 item under a field with a value leaves it E011. A
// misplaced line is the same, as its own code: it's E018 under a kept E012
// line and E012 elsewhere, so moving the line above it changes it.
func placed(code string) string {
	switch code {
	case "E001", "E003", "E007", "E008", "E011":
		return "placed"
	case "E012", "E018":
		return "misplaced"
	}
	return code
}

// noNewErrors: every error code text loads with, base loaded with at least as
// often, with placed's codes as one.
func noNewErrors(text, base string) bool {
	count := map[string]int{}
	for _, d := range Parse(base).Diagnostics() {
		if d.Severity == SeverityError {
			count[placed(d.Code)]++
		}
	}
	for _, d := range Parse(text).Diagnostics() {
		if d.Severity == SeverityError {
			c := placed(d.Code)
			count[c]--
			if count[c] < 0 {
				return false
			}
		}
	}
	return true
}

// The fuzz's base and edits from 2026110714552634: the remove leaves a
// misplaced line below the kept field line after it, where a reload of the
// text without the removed line files it, and the misplaced line under them
// reloads as E018 where it was E012. Same fixture in every runner.
func TestARemoveThatMovesAMisplacedLineAddsNoError(t *testing.T) {
	defer testID(t, "df350")
	base := "window:\n\topacity: 1.0\n    m_argin: 4\n\n\tcol\tmns: 160\n\trows: 48\nfont:\n\tface:\n\t\tsize: 12\n    bad:\t 1\n\t\tfamily: mono\n\thint:\n  ~ bad: 2\n\t\tfist: 1\n\t\tsecond: 2\\a:\n    b: 1\n  c: 2\n     d 3\n    h: 6\nz: 9\n"
	want := "font:\n\tface:\n\t\tsize: 12\n    bad:\t 1\n\t\tfamily: mono\n\t\t\tkid2: 3\n\thint:\n\t\tsecond: 2\\a:\n  ~ bad: 2\n    b: 1\n  c: 2\n     d 3\n    h: 6\nz: 9\n## SHCL format 3.0\n"
	doc, _ := ParseKeepLines(base, Standard)
	if doc.Remove("font.hint.fist") != 1 {
		t.Fatal("remove font.hint.fist")
	}
	if cut := Parse(strings.Replace(base, "\t\tfist: 1\n", "", 1)); doc.ToCanonical() != cut.ToCanonical() {
		t.Fatalf("remove %q, reload of the cut text %q", doc.ToCanonical(), cut.ToCanonical())
	}
	if doc.Remove("window") != 1 || doc.SetInt("font.face.family.kid2", 3) != SetOk {
		t.Fatal("remove window or set kid2")
	}
	text, kept := keepText(t, doc)
	if text != want || !kept {
		t.Fatalf("kept %v %q, want %q", kept, text, want)
	}
	if Parse(text).ToCanonical() != doc.ToCanonical() {
		t.Fatalf("reload differs: %q", text)
	}
	if !noNewErrors(text, base) {
		t.Fatalf("a new error: %q", text)
	}
}

// keepsEveryLine: on a base that loads clean, a new field saved with the lines
// kept writes every line of the base that is not blank, in order. A repeat the
// load folded away comes back too (20260925c item 1). A kept misplaced line is
// left out, since it turns into a comment once a new field above it would take
// it as a child.
func keepsEveryLine(base string) bool {
	doc, _ := ParseKeepLines(base, Standard)
	for _, d := range doc.Diagnostics() {
		if d.Severity == SeverityError {
			return true
		}
	}
	if doc.SetInt("zz_new", 1) != SetOk {
		return true
	}
	text, kept, _ := doc.ToTextKeepLines()
	if !kept {
		return true
	}
	rest := strings.Split(text, "\n")
	for _, l := range strings.Split(base, "\n") {
		if strings.TrimSpace(l) == "" {
			continue
		}
		for len(rest) > 0 && rest[0] != l {
			rest = rest[1:]
		}
		if len(rest) == 0 {
			return false
		}
		rest = rest[1:]
	}
	return true
}

// TestEditsAndMergesMatchAReload: a merge or an edit leaves the document its own
// saved text reloads as, comments included, so the next step comes out the same
// whether or not the file was saved in between. Comments were filed one way by
// a load and another by a merge, a new child or the writer's fold three times
// in three days, and the text fixpoint cannot see it, since both placements
// are fixpoints. Same fixture in every runner.
func TestEditsAndMergesMatchAReload(t *testing.T) {
	defer testID(t, "dd16m")
	g := seqGen{s: 0x5EED0923C0DE0003}
	for i := 0; i < 3000; i++ {
		base := g.doc()
		live, _ := ParseKeepLines(base, Standard)
		log := "base:\n" + base
		if !keepsEveryLine(base) {
			t.Fatalf("a new field moved or dropped a line at iteration %d:\n%s", i, log)
		}
		for steps := 2 + g.below(3); steps > 0; steps-- {
			back := Parse(live.ToCanonical())
			paths := live.Paths()
			var path string
			if len(paths) == 0 || g.below(3) == 0 {
				path = seqNames[g.below(3)] + "." + seqNames[g.below(3)]
			} else {
				path = paths[g.below(len(paths))]
			}
			v := "v" + strconv.Itoa(g.below(3))
			op := g.below(11)
			layer := g.doc()
			for _, d := range []*Document{live, back} {
				switch op {
				case 0, 1:
					d.Merge(Parse(layer))
				case 2:
					d.SetInt(path, 7)
				case 3:
					d.SetString(path, v)
				case 4:
					d.Remove(path)
				case 5:
					d.SetComment(path, v)
				case 6:
					d.SetEmpty(path)
				case 7:
					d.SetRaw(path, "body", v)
				case 8:
					d.SetIntDefault(path, 1)
				case 9:
					d.ClearComments(path)
				default:
					d.SetBanner(v != "v0")
				}
			}
			if op <= 1 {
				log += "merge:\n" + layer
			} else {
				log += fmt.Sprintf("op %d at %q\n", op, path)
			}
			if listWithField(live) {
				t.Fatalf("a list with a field under it at iteration %d:\n%s", i, log)
			}
			if a, b := live.ToCanonical(), back.ToCanonical(); a != b && !((op == 4 || op == 9) && reloadTookOnlyComments(a, b)) {
				t.Fatalf("a step on the document and on its reload differ at iteration %d:\n%s--- live\n%s--- reload\n%s", i, log, a, b)
			}
			// The save that keeps lines reloads as the document with no error
			// the base did not have, or is its canonical form.
			if text, kept, _ := live.ToTextKeepLines(); kept && tidyStamp(Parse(text).ToCanonical()) != live.ToCanonical() {
				t.Fatalf("kept lines reload as another document at iteration %d:\n%s--- wrote\n%s", i, log, text)
			} else if kept && !noNewErrors(text, base) {
				t.Fatalf("kept lines load with a new error at iteration %d:\n%s--- wrote\n%s", i, log, text)
			} else if kept && Parse(text).LostCount() != Parse(base).LostCount() {
				// Every line the load dropped went out as written (20260926
				// item 1).
				t.Fatalf("kept lines lost a dropped line at iteration %d:\n%s--- wrote\n%s", i, log, text)
			} else if !kept && text != live.ToCanonical() {
				t.Fatalf("a save that kept no lines is not canonical at iteration %d:\n%s", i, log)
			}
		}
	}
}

// listWithField: a list with a field under it. No load builds one, since that
// field line is kept and binds nothing (E001), and no edit or merge does
// either. It was the shape no text loaded back after an empty binding of its
// name (2026100511210900).
func listWithField(doc *Document) bool {
	for _, p := range doc.InstancePaths() {
		r := doc.ReadString(p)
		if len(doc.Children(p)) != 0 && r.Status == Good && !r.Quoted && strings.HasPrefix(r.Value, "[") && doc.ReadStringArray(p).Status == Good {
			return true
		}
	}
	return false
}

// reloadTookOnlyComments: a kept line the settle turned into a comment is
// still the user's line, so ClearComments and a remove beside it leave it
// (design.md, Kept lines under edits). The canonical text writes it as a
// comment, and the reload takes it like one, so the two cannot agree
// (20260926 item 2). True when that is all that differs: the reload's comment
// lines are some of the document's, in order, and without comment and blank
// lines the two load as one document. A comment the reload took can also
// take a blank with it, step the comments after it back a level, or leave a
// kept line heading the block below, so the rest is compared as documents. A
// check of the target's comments missed one below the target
// (2026100506223902).
func reloadTookOnlyComments(live, back string) bool {
	comment := func(l string) bool { return strings.HasPrefix(strings.TrimLeft(l, "\t"), "#") }
	var have []string
	for _, l := range strings.Split(live, "\n") {
		if comment(l) {
			have = append(have, strings.TrimLeft(l, "\t"))
		}
	}
	for _, l := range strings.Split(back, "\n") {
		if !comment(l) {
			continue
		}
		for len(have) > 0 && have[0] != strings.TrimLeft(l, "\t") {
			have = have[1:]
		}
		if len(have) == 0 {
			return false
		}
		have = have[1:]
	}
	bare := func(text string) string {
		var rest strings.Builder
		for _, l := range strings.Split(text, "\n") {
			if l != "" && !comment(l) {
				rest.WriteString(l + "\n")
			}
		}
		return Parse(rest.String()).ToCanonical()
	}
	return bare(live) == bare(back)
}

// The issue's steps, which the fuzz reached with the value syntax: the setter
// comments out `a: [1` and makes `a` with the lines under it, and the new `c`
// goes between the kept line and the settled one, so the settled line sits
// below it. The remove leaves it there. The reload reads a plain comment and
// takes it with the field.
func TestARemoveKeepsASettledLineBelowIt(t *testing.T) {
	defer testID(t, "ddhfz")
	live := Parse("a: [1\n\t\t\": \n\t d-: 2\n\te: 3\n")
	if n := live.ClearComments("a.d"); n != 0 {
		t.Fatalf("cleared %d", n)
	}
	if live.SetEmpty("a.c") != SetOk || live.SetRaw("b.c", "body", "v0") != SetOk {
		t.Fatalf("a setter refused")
	}
	back := Parse(live.ToCanonical())
	if live.Remove("a.c") != 1 || back.Remove("a.c") != 1 {
		t.Fatalf("a remove missed")
	}
	a, b := live.ToCanonical(), back.ToCanonical()
	if !strings.Contains(a, "\n\t\":\n\t# d-: 2\n\nb:\n") {
		t.Fatalf("the document wrote %q", a)
	}
	if !strings.Contains(b, "\n\t\":\n\nb:\n") {
		t.Fatalf("the reload wrote %q", b)
	}
	if !reloadTookOnlyComments(a, b) || reloadTookOnlyComments(b, a) {
		t.Fatalf("reloadTookOnlyComments got it wrong:\n%s---\n%s", a, b)
	}
}

// The save gate on kept lines, from inside: once the edits that lose one are
// fixed, no public call reaches the gate, so these take a line out by hand.
const keptGateBase = "x: 1\nr: [1, 2\ny: 3\n"

func childNamed(d *Document, name string) int {
	for _, c := range d.arena[root].children {
		if d.arena[c].name == name {
			return c
		}
	}
	return -1
}

func TestAKeptLineGoneFromTheTreeRefusesTheSave(t *testing.T) {
	defer testID(t, "ddes4")
	doc, err := ParseKeepLines(keptGateBase, Standard)
	if err != nil {
		t.Fatal(err)
	}
	if n := doc.LostCount(); n != 0 {
		t.Fatalf("lost %d before the edit", n)
	}
	tv := doc.arena[childNamed(doc, "y")].trivMut()
	gone := tv.leading[len(tv.leading)-1]
	tv.leading = tv.leading[:len(tv.leading)-1]
	if !gone.isKeptLine() {
		t.Fatalf("not a kept line: %+v", gone)
	}
	if n := doc.LostCount(); n != 1 {
		t.Fatalf("LostCount %d, want 1", n)
	}
	if _, kept := keepText(t, doc); kept {
		t.Fatal("the keep save kept lines with one gone")
	}
	path := filepath.Join(t.TempDir(), "f.shcl")
	if err := os.WriteFile(path, []byte(keptGateBase), 0o644); err != nil {
		t.Fatal(err)
	}
	var refused *SaveRefused
	if err := doc.SaveFile(path); !errors.As(err, &refused) || refused.Lost != 1 {
		t.Fatalf("SaveFile: %v", err)
	}
	if want := path + ": refusing to save: this write would delete 1 line(s) or value(s) from the file; the diagnostics say which, and SaveFileLossy writes anyway"; refused.Error() != want {
		t.Fatalf("SaveFile said %q, want %q", refused.Error(), want)
	}
	if _, err := doc.SaveFileKeepLines(path); !errors.As(err, &refused) || refused.Lost != 1 {
		t.Fatalf("SaveFileKeepLines: %v", err)
	}
	if b, _ := os.ReadFile(path); string(b) != keptGateBase {
		t.Fatalf("file changed: %q", b)
	}
}

// design.md's table: a remove takes the kept line written as the field's own
// line, and nothing beside it.
func TestARemoveTakesTheKeptLineHeadingItsField(t *testing.T) {
	defer testID(t, "ddes5")
	doc := Parse("a: [1\n\tb: 2\ny: 3\n")
	if n := doc.Remove("a"); n != 1 {
		t.Fatalf("removed %d", n)
	}
	if n := doc.LostCount(); n != 0 {
		t.Fatalf("LostCount %d, want 0", n)
	}
	if got := doc.ToCanonical(); got != withStamp("y: 3\n") {
		t.Fatalf("wrote %q", got)
	}
}

type removeCase struct{ text, path, want string }

func checkRemoves(t *testing.T, cases []removeCase) {
	t.Helper()
	for _, c := range cases {
		doc := Parse(c.text)
		if n := doc.Remove(c.path); n != 1 {
			t.Fatalf("%q: removed %d", c.text, n)
		}
		if n := doc.LostCount(); n != 0 {
			t.Fatalf("%q: LostCount %d, want 0", c.text, n)
		}
		out := doc.ToCanonical()
		if out != withStamp(c.want) {
			t.Fatalf("%q: wrote %q, want %q", c.text, out, c.want)
		}
		if back := Parse(out).ToCanonical(); back != out {
			t.Fatalf("%q: reload wrote %q", c.text, back)
		}
	}
}

// design.md's table: a remove leaves the kept lines beside its target, above
// or below it, with the comments above them (2026100307163901).
func TestARemoveLeavesTheKeptLinesBesideIt(t *testing.T) {
	defer testID(t, "ddf8e")
	checkRemoves(t, []removeCase{
		{keptGateBase, "y", "x: 1\nr: [1, 2\n"},
		{"x: 1\nbad name: 1\ny: 3\n", "y", "x: 1\nbad name: 1\n"},
		{"j:\n\tr: [1\n\tq: 1\nz: 2\n", "j.q", "j:\n\tr: [1\nz: 2\n"},
		{"j:\n\tq: 1\n\tr: [1\nz: 2\n", "j.q", "j:\n\tr: [1\nz: 2\n"},
		{"j:\n\tq: 1\n\tr: [1\n\tw: 3\nz: 2\n", "j.q", "j:\n\tr: [1\n\tw: 3\nz: 2\n"},
		{"# on r\nr: [1\n# on y\ny: 3\nz: 1\n", "y", "# on r\nr: [1\nz: 1\n"},
	})
}

// A field opened only by the lines under it goes with the last of them, and
// its kept line stays (escblock; 2026100307163907).
func TestAFieldOpenedByAKeptLineGoesWithItsLastLine(t *testing.T) {
	defer testID(t, "ddf8f")
	checkRemoves(t, []removeCase{
		{"a: [1\n\tb: 2\ny: 3\n", "a.b", "a: [1\ny: 3\n"},
		{"a: [1\n\tb: 2\n\tc: 3\ny: 3\n", "a.b", "a: [1\n\tc: 3\ny: 3\n"},
		{"a: [1\n\tb: 2\n\tr: [3\ny: 3\n", "a.b", "a: [1\n\tr: [3\ny: 3\n"},
		{"o: [9\n\ta: [1\n\t\tb: 2\ny: 3\n", "o.a.b", "o: [9\n\ta: [1\ny: 3\n"},
		{"o:\n\ta: [1\n\t\tb: 2\n", "o.a.b", "o:\n\ta: [1\n"},
	})
}

// A setter on a field a kept line opened writes that line as a comment with
// a note, so the file has one line for the field (2026100307163907).
func TestASetterCommentsOutTheKeptLineHeadingItsTarget(t *testing.T) {
	defer testID(t, "ddgg8")
	for _, c := range []struct{ text, path, want string }{
		{"a: [1\n\tb: 2\ny: 3\n", "a",
			"# a: [1  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing ']' on the line\na: 5\n\tb: 2\ny: 3\n"},
		{"o:\n\ta: \"x◉Q◉\"\n\t\tb: 2\n", "o.a",
			"o:\n\t# a: \"x◉Q◉\"  ## commented out by shcl when setting o.a, 2026-10-04 00:15:00 PDT: E023 unknown escape '◉Q◉'\n\ta: 5\n\t\tb: 2\n"},
		{"p: host: a.com\n\tq: 1\n", "p",
			"# p: host: a.com  ## commented out by shcl when setting p, 2026-10-04 00:15:00 PDT: E025 a colon then a space in a bare value\np: 5\n\tq: 1\n"},
		{"r: \"open\n\tq: 1\n", "r",
			"# r: \"open  ## commented out by shcl when setting r, 2026-10-04 00:15:00 PDT: E017 unterminated quote in value\nr: 5\n\tq: 1\n"},
		{"404: x\n\tq: 1\n", "\"404\"",
			"# 404: x  ## commented out by shcl when setting \"404\", 2026-10-04 00:15:00 PDT: E014 field name needs quotes\n\"404\": 5\n\tq: 1\n"},
	} {
		doc, _ := ParseKeepLines(c.text, Standard)
		if doc.SetInt(c.path, 5) != SetOk {
			t.Fatalf("%q: SetInt refused", c.text)
		}
		if n := doc.LostCount(); n != 0 {
			t.Fatalf("%q: LostCount %d", c.text, n)
		}
		out := doc.ToCanonical()
		if out != withStamp(c.want) {
			t.Fatalf("%q wrote\n%q\nwant\n%q", c.text, out, c.want)
		}
		back := Parse(out)
		if len(back.Diagnostics()) != 0 || back.Count(c.path) != 1 || back.ToCanonical() != out {
			t.Fatalf("%q: reload of %q differs", c.text, out)
		}
		if keep, kept := keepText(t, doc); keep != out || !kept {
			t.Fatalf("%q: keep save %q %v", c.text, keep, kept)
		}
	}
	// Only the field the kept line opened: a child of it, or a field beside
	// a kept line, leaves the line as it was.
	for _, c := range []struct{ path, want string }{
		{"a.c", "a: [1\n\tb: 2\n\tc: 5\n"},
		{"z", "a: [1\n\tb: 2\n\nz: 5\n"},
	} {
		doc := Parse("a: [1\n\tb: 2\n")
		if doc.SetInt(c.path, 5) != SetOk || doc.ToCanonical() != withStamp(c.want) {
			t.Fatalf("%s: wrote %q", c.path, doc.ToCanonical())
		}
	}
}

// A setter writing `a` writes every kept line named `a` in that block as the
// noted comment, and a field it creates goes right under the first of them,
// so a later hand fix never gives Multiple (2026100307163907).
func TestASetterCommentsOutEveryKeptLineOfItsName(t *testing.T) {
	defer testID(t, "ddgq2")
	note := func(path string) string {
		return "  ## commented out by shcl when setting " + path + ", 2026-10-04 00:15:00 PDT: E019 malformed array, no closing ']' on the line"
	}
	na, noa, nac := note("a"), note("o.a"), note("a.c")
	for _, c := range []struct {
		text, path, want string
		count            int
	}{
		// No loaded `a`: the new line goes under the first comment.
		{"a: [1\ny: 3\n", "a", "# a: [1" + na + "\na: 5\ny: 3\n", 1},
		{"x: 1\na: [1\ny: 3\na: [2\n", "a", "x: 1\n# a: [1" + na + "\na: 5\ny: 3\n# a: [2" + na + "\n", 1},
		// What was under the line goes under the new one.
		{"a: [1\n\t# under\n\tb: [2\ny: 3\n", "a", "# a: [1" + na + "\na: 5\n\t# under\n\tb: [2\ny: 3\n", 1},
		// At the end of a block.
		{"o:\n\tx: 1\n\ta: [1\n", "o.a", "o:\n\tx: 1\n\t# a: [1" + noa + "\n\ta: 5\n", 1},
		// A field made on the way writes its line too.
		{"a: [1\ny: 3\n", "a.c", "# a: [1" + nac + "\na:\n\tc: 5\ny: 3\n", 1},
		// A loaded `a` changes in place.
		{"a: 1\nb: [1\na: [2\n", "a", "a: 5\nb: [1\n# a: [2" + na + "\n", 1},
		// A kept line with a kept line under it stays as it is, since as a
		// comment it would leave that line under the field above.
		// Two valid lines wrote the first one here until a setter on a
		// repeated path was refused (2026100717500010); the refusal is
		// checked below.
		// {"a: 1\na: 2\n", "a", "a: 5\na: 2\n", 2},
		{"a: 1\na: [2\n\tc: [3\n", "a", "a: 5\na: [2\n\tc: [3\n", 1},
	} {
		doc, _ := ParseKeepLines(c.text, Standard)
		if doc.SetInt(c.path, 5) != SetOk {
			t.Fatalf("%q: SetInt refused", c.text)
		}
		if n := doc.LostCount(); n != 0 {
			t.Fatalf("%q: LostCount %d", c.text, n)
		}
		out := doc.ToCanonical()
		if out != withStamp(c.want) {
			t.Fatalf("%q wrote\n%q\nwant\n%q", c.text, out, c.want)
		}
		back := Parse(out)
		if back.Count(c.path) != c.count || back.ToCanonical() != out {
			t.Fatalf("%q: reload of %q differs", c.text, out)
		}
		if keep, kept := keepText(t, doc); keep != out || !kept {
			t.Fatalf("%q: keep save %q %v", c.text, keep, kept)
		}
	}
	// Two valid lines stay as they are: the setter refuses the path.
	two, _ := ParseKeepLines("a: 1\na: 2\n", Standard)
	if two.SetInt("a", 5) == SetOk {
		t.Fatalf("SetInt took a repeated path")
	}
	if keep, kept := keepText(t, two); keep != withStamp("a: 1\na: 2\n") || !kept {
		t.Fatalf("two valid lines: keep save %q %v", keep, kept)
	}
	// SetComment makes the field without touching the line.
	doc := Parse("a: [1\ny: 3\n")
	if doc.SetComment("a", "n") != SetOk || doc.ToCanonical() != withStamp("a: [1\ny: 3\n\n# n\na:\n") {
		t.Fatalf("SetComment wrote %q", doc.ToCanonical())
	}
}

// The zone's short name, else its offset; and the test clock's form.
func TestANoteNamesTheZoneOrItsOffset(t *testing.T) {
	defer testID(t, "ddgg9")
	for _, c := range []struct {
		offset     int
		name, want string
	}{
		{-420, "PDT", "PDT"},
		{-420, "", "UTC-07:00"},
		{240, "+04", "UTC+04:00"},
		{330, "IST", "IST"},
		{-150, "-0230", "UTC-02:30"},
		{0, "Pacific Daylight Time", "UTC+00:00"},
		{0, "", "UTC+00:00"},
	} {
		if got := zoneLabel(c.offset, c.name); got != c.want {
			t.Fatalf("zoneLabel(%d, %q) = %q, want %q", c.offset, c.name, got, c.want)
		}
	}
	if w, o, n, ok := testClock("2026-10-04 00:15:00 -420 PDT"); !ok || w != "2026-10-04 00:15:00" || o != -420 || n != "PDT" {
		t.Fatalf("testClock: %q %d %q %v", w, o, n, ok)
	}
	if w, o, n, ok := testClock("2026-10-04 00:15:00 60"); !ok || w != "2026-10-04 00:15:00" || o != 60 || n != "" {
		t.Fatalf("testClock: %q %d %q %v", w, o, n, ok)
	}
	for _, bad := range []string{"2026-10-04 00:15:00", "2026-10-04 00:15:00 x PDT"} {
		if _, _, _, ok := testClock(bad); ok {
			t.Fatalf("testClock(%q) took it", bad)
		}
	}
	when, offset, name := localClock()
	stamp := regexp.MustCompile(`^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d ([A-Za-z]+|UTC[+-]\d\d:\d\d)$`)
	if label := when + " " + zoneLabel(offset, name); !stamp.MatchString(label) || offset < -14*60 || offset > 14*60 {
		t.Fatalf("local clock: %q (%d)", label, offset)
	}
}

func TestAMergedLayerOwesItsKeptLines(t *testing.T) {
	defer testID(t, "ddes6")
	doc := Parse("a: 1\n")
	doc.Merge(Parse(keptGateBase))
	if n := doc.LostCount(); n != 0 {
		t.Fatalf("LostCount %d after the merge", n)
	}
	if !strings.Contains(doc.ToCanonical(), "r: [1, 2\n") {
		t.Fatalf("merged line missing:\n%s", doc.ToCanonical())
	}
	// Owed, not just present: taking it out again is a loss.
	tv := doc.arena[childNamed(doc, "y")].trivMut()
	tv.leading = tv.leading[:len(tv.leading)-1]
	if n := doc.LostCount(); n != 1 {
		t.Fatalf("LostCount %d, want 1", n)
	}
}

// design.md's table: a settled kept line on a leaf the layer replaces goes
// with the leaf's comments, so it is no longer owed.
func TestAReplacedLeafTakesItsSettledKeptLine(t *testing.T) {
	defer testID(t, "ddez4")
	doc := Parse("x: 0\n\tc: 2\n  a: 5\nb: 1\n")
	if n := doc.Remove("x.c"); n != 1 {
		t.Fatalf("removed %d", n)
	}
	if got := doc.ToCanonical(); got != "x: 0\n# a: 5\nb: 1\n## SHCL format 3.0\n" {
		t.Fatalf("after the remove %q", got)
	}
	doc.Merge(Parse("b: 9\n"))
	if got := doc.ToCanonical(); got != "x: 0\nb: 9\n## SHCL format 3.0\n" {
		t.Fatalf("after the merge %q", got)
	}
	if n := doc.LostCount(); n != 0 {
		t.Fatalf("LostCount %d, want 0", n)
	}
}

// design.md's table: the footer dedup skips a layer's kept line the base
// already has, so that copy is not owed.
func TestAFooterLineTheBaseHasIsNotOwedTwice(t *testing.T) {
	defer testID(t, "ddez5")
	doc := Parse("bad name: 1\n")
	doc.Merge(Parse("bad name: 1\n"))
	if got := doc.ToCanonical(); got != withStamp("bad name: 1\n") {
		t.Fatalf("wrote %q", got)
	}
	if n := doc.LostCount(); n != 0 {
		t.Fatalf("LostCount %d, want 0", n)
	}
}

// design.md's table: a replaced leaf takes only its own comments, the ones a
// remove would take. A settled line or a comment past a kept line beside it
// stays with that line.
func TestAReplacedLeafLeavesTheLinesBesideIt(t *testing.T) {
	defer testID(t, "ddg73")
	doc := Parse("    srv: a\n  srv(x): [3\nb(x): [4\n# mine\nq: c\n")
	if got := doc.ToCanonical(); got != "srv: a\n# srv(x): [3\nb(x): [4\n# mine\nq: c\n## SHCL format 3.0\n" {
		t.Fatalf("loaded %q", got)
	}
	doc.Merge(Parse("q: 9\n"))
	if got := doc.ToCanonical(); got != "srv: a\n# srv(x): [3\nb(x): [4\nq: 9\n## SHCL format 3.0\n" {
		t.Fatalf("after the merge %q", got)
	}
	if n := doc.LostCount(); n != 0 {
		t.Fatalf("LostCount %d, want 0", n)
	}
	doc = Parse("p:\n\tq: c\n\t# mine\n\tb(x): [4\n\t# n\n")
	doc.Merge(Parse("p:\n\tq: 9\n"))
	if got := doc.ToCanonical(); got != "p:\n\tb(x): [4\n\t# n\n\tq: 9\n## SHCL format 3.0\n" {
		t.Fatalf("after the block merge %q", got)
	}
	if n := doc.LostCount(); n != 0 {
		t.Fatalf("block LostCount %d, want 0", n)
	}
}

// A comma splits a value outside brackets only with a blank, a comment or
// the end after it; inside brackets every one does (value-syntax.md,
// 20261006). 2.x split on every comma, which migrate still reads.
func TestACommaSplitsABareValueOnlyBeforeABlank(t *testing.T) {
	defer testID(t, "ddkga")
	var tok Tokens
	for _, c := range []struct {
		line   string
		pieces int
	}{
		{"x: rw,noatime", 1},
		{"x: ,a", 1},
		{"x: a,,b", 1},
		{"x: a, b", 2},
		{"x: a,", 2},
		{"x: a,# c", 2},
		{"x: a,\tb", 2},
		{"x: [a,b]", 2},
		{"x: [rw,noatime, c]", 3},
	} {
		Tokenize(c.line, ':', false, RulesCurrent, &tok)
		if len(tok.Elements) != c.pieces {
			t.Fatalf("%q: %d pieces, want %d", c.line, len(tok.Elements), c.pieces)
		}
	}
	Tokenize("x: a,b", ':', false, RulesV2, &tok)
	if len(tok.Elements) != 2 {
		t.Fatalf("2.x: %d pieces", len(tok.Elements))
	}
}

// Spaces in a bare value or item are fine. A tab, a bracket, a quote, or a
// colon or comma with a blank or the end after it is one error, and its
// message says what to do.
func TestBareSpacesColonsAndCommas(t *testing.T) {
	defer testID(t, "ddkgb")
	for _, c := range []struct{ text, code, fix string }{
		{"x: host: a.com port: 80\n", "E025", "put each field on its own line"},
		{"x: done:\n", "E025", "quote it"},
		{"x: a\tb\n", "E025", "quote it"},
		{"x: a[b]c\n", "E025", "quote it"},
		{"x: [New York, Boston]\n", "E025", "quote it"},
		{"x: [a:, b]\n", "E025", "quote it"},
		{"x: a,\n", "E026", "write an array in brackets"},
		{"x: 80, 443\n", "E026", "write an array in brackets"},
		{"x: a: b, c\n", "E025", "put each field on its own line"},
		{"x:\n\t- name: value\n", "E027", "as instances"},
		{"x:\n\t- name:\n", "E027", "as instances"},
		{"x:\n\t- a, b\n", "E026", "quote the text"},
		{"x:\n\t- a\tb\n", "E025", "quote it"},
		{"x:\n\t- [a]\n", "E019", "quote the item"},
		{"x(a:b).y: 1\n", "E025", "quote it"},
		{"x(a,b).y: 1\n", "E025", "quote it"},
		{"x(a[b).y: 1\n", "E025", "quote it"},
		{"x(a(b).y: 1\n", "E025", "quote it"},
	} {
		d := Parse(c.text).Diagnostics()
		if len(d) != 1 || d[0].Code != c.code || !strings.Contains(d[0].Message, c.fix) {
			t.Fatalf("%q: %v", c.text, d)
		}
	}
	for _, c := range []struct{ text, path, want string }{
		{"x: My  App\n", "x", "My  App"},
		{"x: rw,noatime\n", "x", "rw,noatime"},
		{"x: :0\n", "x", ":0"},
		{"x: https://a.com:8080/p?q=1,2\n", "x", "https://a.com:8080/p?q=1,2"},
		{"x: Jul 12 2026  # c\n", "x", "Jul 12 2026"},
		{"x:\n\t- New  York\n\t- :0\n", "x", "[\"New  York\", \":0\"]"},
	} {
		doc := Parse(c.text)
		if d := doc.Diagnostics(); len(d) != 0 {
			t.Fatalf("%q: %v", c.text, d)
		}
		if got, st := doc.GetString(c.path); st != Good || got != c.want {
			t.Fatalf("%q: %q %v", c.text, got, st)
		}
	}
	if _, st := Parse("x: 80,443\n").GetInt("x"); st == Good {
		t.Fatal("80,443 read as a number")
	}
}

// The reader takes a colon or comma bare where it is text, but the writer
// quotes any whitespace, colon, comma, paren or bracket wherever it sits, so
// nobody has to know the reader's rules. A quoted value keeps its quotes and
// its quote kind, a quoted number included.
func TestTheWriterQuotesAColonOrComma(t *testing.T) {
	defer testID(t, "ddkgc")
	doc := New()
	if doc.SetString("opts", "rw,noatime") != SetOk || doc.SetString("display", ":0") != SetOk || doc.SetString("end", "a,") != SetOk ||
		doc.SetString("title", "My App") != SetOk || doc.SetStringArray("tags", []string{"rw,noatime", "b"}) != SetOk ||
		doc.SetString("call", "f(x)") != SetOk || doc.SetString("box", "a[0]") != SetOk || doc.SetString("tabbed", "a\tb") != SetOk ||
		doc.SetString("plain", "a-b.c/d") != SetOk {
		t.Fatal("a setter refused")
	}
	out := doc.ToCanonical()
	for _, want := range []string{
		"opts: \"rw,noatime\"\n",
		"display: \":0\"\n",
		"end: \"a,\"\n",
		"title: \"My App\"\n",
		"tags: [\"rw,noatime\", b]\n",
		"call: \"f(x)\"\n",
		"box: \"a[0]\"\n",
		"tabbed: \"a◉TAB◉b\"\n",
		"plain: a-b.c/d\n",
	} {
		if !strings.Contains(out, want) {
			t.Fatalf("%q not in %q", want, out)
		}
	}
	back := Parse(out)
	if got := back.ToCanonical(); got != out {
		t.Fatalf("reload wrote %q", got)
	}
	if v, st := back.GetStringArray("tags"); st != Good || !reflect.DeepEqual(v, []string{"rw,noatime", "b"}) {
		t.Fatalf("tags: %v %v", v, st)
	}
	doc = Parse("n: \"1,000\"\n")
	if got := doc.ToCanonical(); got != withStamp("n: \"1,000\"\n") {
		t.Fatalf("wrote %q", got)
	}
	// 2026101010054746: a quoted thousands number is text, like a bare one.
	// if v, st := doc.GetInt("n"); st != Good || v != 1000 {
	// 	t.Fatalf("n: %d %v", v, st)
	// }
	if v, st := doc.GetInt("n"); st != BadType {
		t.Fatalf("n: %d %v", v, st)
	}
	doc = Parse("ver: \"8\"\nok: 'true'\nat: 2:30PM\nhost: localhost:8080\n")
	if got := doc.ToCanonical(); got != "ver: \"8\"\nok: 'true'\nat: \"2:30PM\"\nhost: \"localhost:8080\"\n## SHCL format 3.0\n" {
		t.Fatalf("wrote %q", got)
	}
	if v, st := doc.GetInt("ver"); st != Good || v != 8 {
		t.Fatalf("ver: %d %v", v, st)
	}
	if doc.SetInt("ver", 9) != SetOk || !strings.HasPrefix(doc.ToCanonical(), "ver: \"9\"\n") {
		t.Fatalf("ver set wrote %q", doc.ToCanonical())
	}
	hint := Parse("t: a,b\nt: c\n").Diagnostics()[0]
	if hint.Code != "H001" || !strings.Contains(hint.Message, "t: [\"a,b\", c]") {
		t.Fatalf("hint %v", hint)
	}
}

// 2026101309122757: Loose reads a quoted thousands number again, and the
// writer keeps a bare one bare, so this pins what no longer holds.
// // A thousands comma is text quoted or bare, so a typed read gives the same
// // answer before and after the writer quotes it (2026101010054746).
// func TestAThousandsCommaReadsTheSameAfterASave(t *testing.T) {
// 	defer testID(t, "ddwhq")
// 	doc := Parse("p: 80,443\nq: \"1,000\"\nr: '-1,234,567'\n")
// 	if st := doc.SetString("s", "1,000"); st != SetOk {
// 		t.Fatalf("set: %v", st)
// 	}
// 	out := doc.ToCanonical()
// 	if !strings.HasPrefix(out, "p: \"80,443\"\nq: \"1,000\"\nr: '-1,234,567'\n") || !strings.HasSuffix(out, "s: \"1,000\"\n") {
// 		t.Fatalf("wrote %q", out)
// 	}
// 	back := Parse(out)
// 	for _, c := range []struct{ path, text string }{
// 		{"p", "80,443"},
// 		{"q", "1,000"},
// 		{"r", "-1,234,567"},
// 		{"s", "1,000"},
// 	} {
// 		for _, d := range []*Document{doc, back} {
// 			if r := d.ReadInt(c.path); r.Status != BadType {
// 				t.Fatalf("%s int: %v", c.path, r.Status)
// 			}
// 			if r := d.ReadFloat(c.path); r.Status != BadType {
// 				t.Fatalf("%s float: %v", c.path, r.Status)
// 			}
// 			if v, st := d.GetString(c.path); st != Good || v != c.text {
// 				t.Fatalf("%s: %q %v", c.path, v, st)
// 			}
// 		}
// 	}
// 	// The setter's value counts as quoted, as its saved form is.
// 	if !doc.ReadString("s").Quoted || !back.ReadString("s").Quoted {
// 		t.Fatal("s not quoted")
// 	}
// 	loose, err := ParseWith("q: \"1,000\"\nc: \"$1,200\"\n", Loose)
// 	if err != nil {
// 		t.Fatal(err)
// 	}
// 	if r := loose.ReadInt("q"); r.Status != BadType {
// 		t.Fatalf("loose q: %v", r.Status)
// 	}
// 	if r := loose.ReadInt("c"); r.Status != BadType {
// 		t.Fatalf("loose c: %v", r.Status)
// 	}
// }

// Loose reads a quoted thousands number, exact grouping only. Bare stays text
// at every level, Standard and Strict refuse it, and the writer keeps a bare
// one bare, so a typed read is the same after a save (2026101309122757).
// A Loose int read of a decimal rounds from the text's own digits, so one past 2^53 isn't rounded twice through a double first (2026112810190744).
func TestLooseIntRoundsALongDecimalFromItsDigits(t *testing.T) {
	defer testID(t, "dfyb4")
	text := "a: 9007199254740993.0\nb: 4503599627370496.5\nc: 92233720368547758070%\nd: -4503599627370496.5\ne: 9223372036854775807.4\nf: 9223372036854775807.5\ng: -9223372036854775808.4\nh: 0.49999999999999999999\ni: 90071992547409931e-1\nj: \"9,007,199,254,740,993.5\"\nk: $9007199254740993.0\nm: 0.0e99999999999999999999\nn: 1e-99999999999999999999\no: 1e99999999999999999999\np: 250%\nq: .5\nr: -0.4\n"
	// s has more leading zeros in its exponent than Python's int() takes (2026122317203569).
	text += "s: 1e" + strings.Repeat("0", 5000) + "1\n"
	loose, err := ParseWith(text, Loose)
	if err != nil {
		t.Fatal(err)
	}
	for _, c := range []struct {
		path string
		want int64
		good bool
	}{
		{"a", 9007199254740993, true},
		{"b", 4503599627370497, true},
		{"c", 922337203685477581, true},
		{"d", -4503599627370497, true},
		{"e", math.MaxInt64, true},
		{"f", 0, false},
		{"g", math.MinInt64, true},
		{"h", 0, true},
		{"i", 9007199254740993, true},
		{"j", 9007199254740994, true},
		{"k", 9007199254740993, true},
		{"m", 0, true},
		{"n", 0, true},
		{"o", 0, false},
		{"p", 3, true},
		{"q", 1, true},
		{"r", 0, true},
		{"s", 10, true},
	} {
		r := loose.ReadInt(c.path)
		if c.good && (r.Status != Good || r.Value != c.want) {
			t.Fatalf("%s: %v %d", c.path, r.Status, r.Value)
		}
		if !c.good && r.Status != BadType {
			t.Fatalf("%s: %v", c.path, r.Status)
		}
	}
}

func TestLooseReadsAQuotedThousandsNumber(t *testing.T) {
	defer testID(t, "ddwzx")
	text := "a: \"1,200\"\nb: \"$1,200\"\nc: \"1,200.50\"\nd: 1,200\ne: \"1, 200\"\nf: \"1,2,3\"\ng: '-12,345,678'\nh: \"9,007,199,254,740,993\"\ni: \"1,2000\"\nj: \"1234,567\"\nk: \"$ 1,200\"\nm: \".1,200\"\nn: \"1,200%\"\nl:\n\t- 80,443\n"
	loose, err := ParseWith(text, Loose)
	if err != nil {
		t.Fatal(err)
	}
	for _, c := range []struct {
		path string
		want int64
		good bool
	}{
		{"a", 1200, true},
		{"b", 1200, true},
		{"c", 1201, true},
		{"d", 0, false},
		{"e", 0, false},
		{"f", 0, false},
		{"g", -12345678, true},
		{"h", 9007199254740993, true},
		{"i", 0, false},
		{"j", 0, false},
		{"k", 0, false},
		{"m", 0, false},
		{"n", 12, true},
		{"l", 0, false},
	} {
		r := loose.ReadInt(c.path)
		if c.good && (r.Status != Good || r.Value != c.want) {
			t.Fatalf("%s int: %v %d", c.path, r.Status, r.Value)
		}
		if !c.good && r.Status != BadType {
			t.Fatalf("%s int: %v", c.path, r.Status)
		}
		if f := loose.ReadFloat(c.path); !c.good && f.Status != BadType {
			t.Fatalf("%s float: %v", c.path, f.Status)
		}
	}
	if r := loose.ReadFloat("n"); r.Value != 12 {
		t.Fatalf("n float: %v", r.Value)
	}
	if r := loose.ReadFloat("c"); r.Value != 1200.5 {
		t.Fatalf("c float: %v", r.Value)
	}
	if r := loose.ReadFloat("b"); r.Value != 1200 {
		t.Fatalf("b float: %v", r.Value)
	}
	if r := loose.ReadFloat("d"); r.Status != BadType {
		t.Fatalf("d float: %v", r.Status)
	}
	if v, st := loose.GetString("b"); st != Good || v != "$1,200" {
		t.Fatalf("b: %q %v", v, st)
	}
	for _, level := range []Strictness{Standard, Strict} {
		doc, err := ParseWith(text, level)
		if err != nil {
			t.Fatal(err)
		}
		for _, path := range []string{"a", "b", "c", "d", "g", "h", "n"} {
			if r := doc.ReadInt(path); r.Status != BadType {
				t.Fatalf("%s int %v: %v", path, level, r.Status)
			}
			if r := doc.ReadFloat(path); r.Status != BadType {
				t.Fatalf("%s float %v: %v", path, level, r.Status)
			}
		}
		if v, _ := doc.GetString("c"); v != "1,200.50" {
			t.Fatalf("c: %q", v)
		}
	}
	// The bare ones stay bare, so they read as text after a save too.
	out := loose.ToCanonical()
	if !strings.Contains(out, "\nd: 1,200\n") || !strings.Contains(out, "\n\t- 80,443\n") || !strings.HasPrefix(out, "a: \"1,200\"\n") {
		t.Fatalf("wrote %q", out)
	}
	// A setter's value is written bare, and reads as text before the save.
	set, _ := ParseWith("", Loose)
	if st := set.SetString("s", "1,000"); st != SetOk {
		t.Fatalf("set: %v", st)
	}
	if st := set.SetStringArray("t", []string{"$1,000"}); st != SetOk {
		t.Fatalf("set array: %v", st)
	}
	out = set.ToCanonical()
	if !strings.HasPrefix(out, "s: 1,000\n") || !strings.HasSuffix(out, withStamp("t: [\"$1,000\"]\n")) {
		t.Fatalf("wrote %q", out)
	}
	if set.ReadString("s").Quoted || set.ReadInt("s").Status != BadType {
		t.Fatal("s reads as quoted")
	}
	if r := set.ReadIntArray("t"); len(r.Value) != 1 || r.Value[0] != 1000 {
		t.Fatalf("t: %v %v", r.Status, r.Value)
	}
	// Over a quoted value too, whatever its quote kind (2026101514324702).
	over, _ := ParseWith("a: \"x\"\nb: 'x'\nc: `x`\n", Loose)
	for _, c := range [][2]string{{"a", "1,200"}, {"b", "$1,200"}, {"c", "1,200.50"}} {
		if st := over.SetString(c[0], c[1]); st != SetOk {
			t.Fatalf("set %s: %v", c[0], st)
		}
		if over.ReadString(c[0]).Quoted || over.ReadInt(c[0]).Status != BadType {
			t.Fatalf("%s reads as quoted", c[0])
		}
	}
	if out := over.ToCanonical(); out != withStamp("a: 1,200\nb: $1,200\nc: 1,200.50\n") {
		t.Fatalf("over wrote %q", out)
	}
	// A merge puts a stacked list in brackets, which quote its items.
	merged, _ := ParseWith("l:\n\t- 1,200\n", Loose)
	if r := merged.ReadIntArray("l"); r.Status != BadType {
		t.Fatalf("l before: %v", r.Status)
	}
	merged.Merge(Parse("z: 1\n"))
	if out := merged.ToCanonical(); !strings.HasPrefix(out, "l: [\"1,200\"]\n") {
		t.Fatalf("merged %q", out)
	}
	if r := merged.ReadIntArray("l"); len(r.Value) != 1 || r.Value[0] != 1200 {
		t.Fatalf("l merged: %v %v", r.Status, r.Value)
	}
	for _, doc := range []*Document{loose, set, over, merged} {
		back, err := ParseWith(doc.ToCanonical(), Loose)
		if err != nil {
			t.Fatal(err)
		}
		for _, path := range []string{"a", "b", "c", "d", "e", "g", "h", "k", "n", "l", "s", "t"} {
			x, y := doc.ReadInt(path), back.ReadInt(path)
			if x.Status != y.Status || x.Value != y.Value {
				t.Fatalf("%s int: %v %d vs %v %d", path, x.Status, x.Value, y.Status, y.Value)
			}
			xa, ya := doc.ReadIntArray(path), back.ReadIntArray(path)
			if xa.Status != ya.Status || fmt.Sprint(xa.Value) != fmt.Sprint(ya.Value) {
				t.Fatalf("%s int[]: %v %v vs %v %v", path, xa.Status, xa.Value, ya.Status, ya.Value)
			}
			if doc.ReadString(path).Quoted != back.ReadString(path).Quoted {
				t.Fatalf("%s quoted", path)
			}
		}
	}
}

// A trailing `.` is fine on a quoted thousands number, as on a plain one. A
// leading one is not, and a bare one stays bare (2026101318521195).
func TestLooseReadsAQuotedThousandsNumberWithATrailingDot(t *testing.T) {
	defer testID(t, "ddxek")
	text := "a: \"1,200.\"\nb: \"$1,200.\"\nc: \"1,200.%\"\nd: 1,200.\ne: \".1,200\"\nf: \"1,200 .\"\ng: \"1,200..\"\nh: '-1,200.'\nl:\n\t- 9,000.\n"
	loose, err := ParseWith(text, Loose)
	if err != nil {
		t.Fatal(err)
	}
	for _, c := range []struct {
		path string
		want int64
		good bool
	}{
		{"a", 1200, true},
		{"b", 1200, true},
		{"c", 12, true},
		{"d", 0, false},
		{"e", 0, false},
		{"f", 0, false},
		{"g", 0, false},
		{"h", -1200, true},
	} {
		r, f := loose.ReadInt(c.path), loose.ReadFloat(c.path)
		if c.good && (r.Status != Good || r.Value != c.want || f.Status != Good) {
			t.Fatalf("%s: %v %d, float %v", c.path, r.Status, r.Value, f.Status)
		}
		if !c.good && (r.Status != BadType || f.Status != BadType) {
			t.Fatalf("%s: %v, float %v", c.path, r.Status, f.Status)
		}
	}
	if r := loose.ReadFloat("a"); r.Value != 1200 {
		t.Fatalf("a float: %v", r.Value)
	}
	if r := loose.ReadFloat("c"); r.Value != 12 {
		t.Fatalf("c float: %v", r.Value)
	}
	if v, st := loose.GetString("a"); st != Good || v != "1,200." {
		t.Fatalf("a: %q %v", v, st)
	}
	if r := loose.ReadIntArray("l"); r.Status != BadType {
		t.Fatalf("l: %v", r.Status)
	}
	for _, level := range []Strictness{Standard, Strict} {
		doc, err := ParseWith(text, level)
		if err != nil {
			t.Fatal(err)
		}
		for _, path := range []string{"a", "b", "c", "d", "h"} {
			if r := doc.ReadInt(path); r.Status != BadType {
				t.Fatalf("%s int %v: %v", path, level, r.Status)
			}
			if r := doc.ReadFloat(path); r.Status != BadType {
				t.Fatalf("%s float %v: %v", path, level, r.Status)
			}
		}
	}
	out := loose.ToCanonical()
	if !strings.Contains(out, "\nd: 1,200.\n") || !strings.Contains(out, "\n\t- 9,000.\n") || !strings.Contains(out, "\ne: \".1,200\"\n") {
		t.Fatalf("wrote %q", out)
	}
	set, _ := ParseWith("", Loose)
	if st := set.SetString("s", "1,000."); st != SetOk {
		t.Fatalf("set: %v", st)
	}
	if out := set.ToCanonical(); !strings.HasPrefix(out, "s: 1,000.\n") {
		t.Fatalf("wrote %q", out)
	}
	if r := set.ReadInt("s"); r.Status != BadType {
		t.Fatalf("s: %v", r.Status)
	}
	merged, _ := ParseWith(text, Loose)
	merged.Merge(Parse("z: 1\n"))
	if out := merged.ToCanonical(); !strings.Contains(out, "\nl: [\"9,000.\"]\n") {
		t.Fatalf("merged %q", out)
	}
	if r := merged.ReadIntArray("l"); len(r.Value) != 1 || r.Value[0] != 9000 {
		t.Fatalf("l merged: %v %v", r.Status, r.Value)
	}
	for _, doc := range []*Document{loose, set, merged} {
		back, err := ParseWith(doc.ToCanonical(), Loose)
		if err != nil {
			t.Fatal(err)
		}
		for _, path := range []string{"a", "b", "c", "d", "e", "f", "g", "h", "l", "s"} {
			x, y := doc.ReadInt(path), back.ReadInt(path)
			if x.Status != y.Status || x.Value != y.Value {
				t.Fatalf("%s int: %v %d vs %v %d", path, x.Status, x.Value, y.Status, y.Value)
			}
			xf, yf := doc.ReadFloat(path), back.ReadFloat(path)
			if xf.Status != yf.Status || math.Float64bits(xf.Value) != math.Float64bits(yf.Value) {
				t.Fatalf("%s float: %v %v vs %v %v", path, xf.Status, xf.Value, yf.Status, yf.Value)
			}
			xa, ya := doc.ReadIntArray(path), back.ReadIntArray(path)
			if xa.Status != ya.Status || fmt.Sprint(xa.Value) != fmt.Sprint(ya.Value) {
				t.Fatalf("%s int[]: %v %v vs %v %v", path, xa.Status, xa.Value, ya.Status, ya.Value)
			}
		}
	}
}

// migrate writes a 2.x comma list in brackets, with or without a blank
// after the comma, since 2.x read both as arrays. In a file that does not
// say it is 2.x, `a,b` is a string under these rules, so it is left and
// counted; `a, b` is an error here, so it converts either way. A lone bare
// value these rules refuse is quoted.
func TestMigrateBracketsA2xCommaList(t *testing.T) {
	defer testID(t, "ddkn0")
	m := Migrate("x: a, b\ny: a,b\nz: \"q\", r\nw: New York,,b\nv: done:\nu: rw,noatime\n", "2.0")
	if m.Ambiguous != 0 {
		t.Fatalf("ambiguous %d", m.Ambiguous)
	}
	if !strings.HasPrefix(m.Text, "x: [a, b]\ny: [a, b]\nz: [\"q\", r]\nw: [\"New York\", b]\nv: \"done:\"\nu: [rw, noatime]\n") {
		t.Fatalf("%q", m.Text)
	}
	if d := Parse(m.Text).Diagnostics(); len(d) != 0 {
		t.Fatalf("%v", d)
	}
	m = Migrate("x: a, b\ny: a,b\n", "")
	if m.Ambiguous != 1 {
		t.Fatalf("ambiguous %d", m.Ambiguous)
	}
	if !strings.HasPrefix(m.Text, "x: [a, b]\ny: a,b\n") {
		t.Fatalf("%q", m.Text)
	}
}

// A 2.x comma list with one element left once the empty slots go was the
// plain value to 2.x, so `k: s,` and `k: s` were one field. In brackets they
// would be two, and `[s]` reads as that string too.
func TestMigrateWritesALone2xElementPlain(t *testing.T) {
	defer testID(t, "ddrgg")
	m := Migrate("k: s,\nk: s\nq: , \"a b\"\nc: x,\n\td: 1\n", "2.0")
	if m.Ambiguous != 0 || m.Lost != 0 {
		t.Fatalf("ambiguous %d, lost %d", m.Ambiguous, m.Lost)
	}
	if !strings.HasPrefix(m.Text, "k: s\nk: s\nq: \"a b\"\nc: x\n\td: 1\n") {
		t.Fatalf("%q", m.Text)
	}
	back := Parse(m.Text)
	if d := back.Diagnostics(); len(d) != 0 {
		t.Fatalf("%v", d)
	}
	if n := back.Count("k"); n != 1 {
		t.Fatalf("count %d", n)
	}
	if s, st := back.GetString("k"); st != Good || s != "s" {
		t.Fatalf("%q %v", s, st)
	}
}

// A 2.x `*` item becomes `- `, and an item these rules would read as
// something else is quoted, such as one that looks like `- name: value`.
func TestMigrateWritesStarItemsAsDashes(t *testing.T) {
	defer testID(t, "ddkn1")
	m := Migrate("list:\n\t* a\n\t* key: value\n\t* 'c'\n\t* O'Brien\n", "2.0")
	if !strings.HasPrefix(m.Text, "list:\n\t- a\n\t- \"key: value\"\n\t- 'c'\n\t- O'Brien\n") {
		t.Fatalf("%q", m.Text)
	}
	back := Parse(m.Text)
	if d := back.Diagnostics(); len(d) != 0 {
		t.Fatalf("%v", d)
	}
	if v, st := back.GetStringArray("list"); st != Good || !reflect.DeepEqual(v, []string{"a", "key: value", "c", "O'Brien"}) {
		t.Fatalf("list: %q %v", v, st)
	}
}

// A bare 2.x name not led by a letter is quoted, so `-x: y` and `- :0` stay
// fields rather than reading as list items, and `404` stays a name.
func TestMigrateQuotesANameNotLedByALetter(t *testing.T) {
	defer testID(t, "ddkn2")
	m := Migrate("404: a\n-x: y\nl:\n\t- :0\na.9b: 2\n_id: 7\n", "2.0")
	if !strings.HasPrefix(m.Text, "\"404\": a\n\"-x\": y\nl:\n\t\"-\" :0\na.\"9b\": 2\n\"_id\": 7\n") {
		t.Fatalf("%q", m.Text)
	}
	back := Parse(m.Text)
	if d := back.Diagnostics(); len(d) != 0 {
		t.Fatalf("%v", d)
	}
	if v, st := back.GetString("\"-x\""); st != Good || v != "y" {
		t.Fatalf("-x: %q %v", v, st)
	}
	if v, st := back.GetString("l.\"-\""); st != Good || v != "0" {
		t.Fatalf("l.-: %q %v", v, st)
	}
	if v, st := back.GetInt("a.\"9b\""); st != Good || v != 2 {
		t.Fatalf("a.9b: %d %v", v, st)
	}
}

// 2.x read a `◉` as text. A name, a bare value and a selector body holding
// one get the escape for a real mark, so they still read as that text.
func TestMigrateEscapesARealMark(t *testing.T) {
	defer testID(t, "ddkn3")
	m := Migrate("\"a\u25C9q\u25C9\": 1\nbare: My\u25C9SPACE\u25C9App\ns[x\u25C9y].p: 2\n", "2.0")
	back := Parse(m.Text)
	if d := back.Diagnostics(); len(d) != 0 {
		t.Fatalf("%v\n%s", d, m.Text)
	}
	if p := back.Paths(); len(p) < 2 || p[0] != "\"a\u25C9ESCAPE_CHAR\u25C9q\u25C9ESCAPE_CHAR\u25C9\"" || p[1] != "bare" {
		t.Fatalf("%q\n%s", p, m.Text)
	}
	if v, st := back.GetString("bare"); st != Good || v != "My\u25C9SPACE\u25C9App" {
		t.Fatalf("bare: %q %v", v, st)
	}
	if n := back.Count("s"); n != 1 {
		t.Fatalf("count s %d", n)
	}
	if v, st := back.GetString("s(0)"); st != Good || v != "x\u25C9y" {
		t.Fatalf("s(0): %q %v", v, st)
	}
}

// A 2.x selector goes in parens, and a bare body these rules refuse, such
// as one with a quote or a space, is quoted, so its block still loads.
func TestMigrateQuotesABareSelectorTheseRulesRefuse(t *testing.T) {
	defer testID(t, "ddkn4")
	m := Migrate("srv[O'Brien].port: 1\nsrv[New York].port: 2\n", "2.0")
	if !strings.HasPrefix(m.Text, "srv(\"O'Brien\").port: 1\nsrv(\"New York\").port: 2\n") {
		t.Fatalf("%q", m.Text)
	}
	back := Parse(m.Text)
	if d := back.Diagnostics(); len(d) != 0 {
		t.Fatalf("%v", d)
	}
	if n := back.Count("srv"); n != 2 {
		t.Fatalf("count srv %d", n)
	}
}

// Every 2.x selector goes in parens: an index, a value, the sugar on a
// segment before the last, and a body with a paren in it, quoted. A selector
// in brackets is E029 under these rules, so a file that does not say it is
// 2.x gets the same rewrite, with nothing counted.
func TestMigrateWritesSelectorsInParens(t *testing.T) {
	defer testID(t, "ddkn5")
	text := "a[x].k: 1\nb: y\nb[0].k: 2\nc[a(b)].k: 3\ne:[f].g: 4\nr[\"x\"]:\n\ts: 1\n"
	want := "a(x).k: 1\nb: y\nb(0).k: 2\nc(\"a(b)\").k: 3\ne(f).g: 4\nr(\"x\"):\n\ts: 1\n"
	for _, fromV2 := range []bool{true, false} {
		m := Migrate(text, v2From(fromV2))
		if m.Ambiguous != 0 || m.Lost != 0 {
			t.Fatalf("fromV2 %v: ambiguous %d, lost %d\n%s", fromV2, m.Ambiguous, m.Lost, m.Text)
		}
		if !strings.HasPrefix(m.Text, want) {
			t.Fatalf("fromV2 %v: %q", fromV2, m.Text)
		}
	}
	back := Parse(Migrate(text, "2.0").Text)
	if d := back.Diagnostics(); len(d) != 0 {
		t.Fatalf("%v", d)
	}
	for path, want := range map[string]int64{"c(\"a(b)\").k": 3, "e(f).g": 4, "b(y).k": 2, "r(x).s": 1} {
		if v, st := back.GetInt(path); st != Good || v != want {
			t.Errorf("%s: %d %v", path, v, st)
		}
	}
}

// What 2.x bound and nothing spells now is counted lost, so the CLI
// refuses at 7: a selector with a comma, which matched an array value, and
// a comma list with lines under it. A list of only empty slots, which 2.x
// read as empty, is an empty value.
func TestMigrateCountsWhatNothingSpells(t *testing.T) {
	defer testID(t, "ddkn6")
	if m := Migrate("a[x, y].b: 1\n", "2.0"); m.Lost != 1 {
		t.Fatalf("lost %d", m.Lost)
	}
	if m := Migrate("a: 1, 2\n\tb: 1\nc: 3, 4\n", "2.0"); m.Lost != 1 {
		t.Fatalf("lost %d\n%s", m.Lost, m.Text)
	}
	m := Migrate("e: ,\nf: , # c\n", "2.0")
	if m.Lost != 0 {
		t.Fatalf("lost %d", m.Lost)
	}
	if !strings.HasPrefix(m.Text, "e:\nf: # c\n") {
		t.Fatalf("%q", m.Text)
	}
	back := Parse(m.Text)
	if d := back.Diagnostics(); len(d) != 0 {
		t.Fatalf("%v", d)
	}
	if _, st := back.GetString("e"); st != Empty {
		t.Fatalf("e: %v", st)
	}
}

// A file that does not say it is 2.x could be a 3.0 one. A piece that reads
// clean under these rules too, such as an escape, a backtick value, `[a]` or
// a `- ` item, is left as written and counted, so the CLI asks for
// --from=2.0 rather than changing a correct file at exit 0. A selector in
// brackets is E029 now, so its line is rewritten the 2.x way.
func TestMigrateLeavesWhatReadsCleanNow(t *testing.T) {
	defer testID(t, "ddkn7")
	text := "x: \"a\u25C9TAB\u25C9b\"\n\"n\u25C9TAB\u25C9\": 1\nl:\n\t- :0\ns[\"\u25C9TAB\u25C9\"].p: 1\nb: `abc`\nc: [a]\n"
	m := Migrate(text, "")
	if m.Ambiguous != 5 {
		t.Fatalf("ambiguous %d\n%s", m.Ambiguous, m.Text)
	}
	want := strings.Replace(text, "s[\"\u25C9TAB\u25C9\"]", "s(\"\u25C9ESCAPE_CHAR\u25C9TAB\u25C9ESCAPE_CHAR\u25C9\")", 1)
	if m.Text != want {
		t.Fatalf("got %q\nwant %q", m.Text, want)
	}
	if !strings.Contains(Migrate(text, "2.0").Text, "ESCAPE_CHAR") {
		t.Fatal("no ESCAPE_CHAR with fromV2")
	}
}

// 2.x resolved a backslash pair in a value, an element, a `*` item, a
// selector body and the sugar, bare or quoted, so migrate writes the text
// 2.x read (2026101911300000). Any other backslash was text in 2.x too.
func TestMigrateWritesTheText2xRead(t *testing.T) {
	defer testID(t, "de61a")
	text := "p: \"C:\\\\new\"\nt: C:\\temp\nq: a, b\ns: 'it\\'s'\nl: \"C:\\\\a\", x\\ty\nw: C:\\work\nsrv[a\\tb].port: 1\nn:['C:\\\\x']\nlist:\n\t* C:\\new\n"
	m := Migrate(text, "2.0")
	if m.Ambiguous != 0 || m.Lost != 0 {
		t.Fatalf("ambiguous %d lost %d\n%s", m.Ambiguous, m.Lost, m.Text)
	}
	want := "p: \"C:\\new\"\nt: \"C:\u25C9TAB\u25C9emp\"\nq: [a, b]\ns: \"it's\"\nl: [\"C:\\a\", \"x\u25C9TAB\u25C9y\"]\nw: C:\\work\nsrv(\"a\u25C9TAB\u25C9b\").port: 1\nn: \"C:\\x\"\nlist:\n\t- \"C:\u25C9NEWLINE\u25C9ew\"\n"
	if !strings.HasPrefix(m.Text, want) {
		t.Fatalf("got %q\nwant %q", m.Text, want)
	}
	back := Parse(m.Text)
	if d := back.Diagnostics(); len(d) != 0 {
		t.Fatalf("%v", d)
	}
	for _, c := range [][2]string{{"p", "C:\\new"}, {"t", "C:\temp"}, {"s", "it's"}, {"w", "C:\\work"}, {"srv", "a\tb"}, {"n", "C:\\x"}} {
		if got, _ := back.GetString(c[0]); got != c[1] {
			t.Fatalf("%s: %q", c[0], got)
		}
	}
	if got, _ := back.GetStringArray("l"); !reflect.DeepEqual(got, []string{"C:\\a", "x\ty"}) {
		t.Fatalf("l: %q", got)
	}
	if got, _ := back.GetStringArray("list"); !reflect.DeepEqual(got, []string{"C:\new"}) {
		t.Fatalf("list: %q", got)
	}
	// The call from the report. Without fromV2 the file could be a 3.0 one,
	// so the two values are left and counted. Dated 2026-09-01, so it's found
	// to be 2.0 rather than 3.0-a37, which reads the comma list too.
	text = "p: \"C:\\\\new\"\nt: C:\\temp\nq: a, b\n"
	up := UpgradeDated(text, &sep1, "", true)
	if up.Current || up.Ambiguous != 2 || up.Text != text {
		t.Fatalf("%+v", up)
	}
	up = Upgrade(text, "2.0", true)
	if up.Current || up.Ambiguous != 0 || up.Lost != 0 {
		t.Fatalf("%+v", up)
	}
	back = Parse(up.Text)
	if got, _ := back.GetString("p"); got != "C:\\new" {
		t.Fatalf("p: %q", got)
	}
	if got, _ := back.GetString("t"); got != "C:\temp" {
		t.Fatalf("t: %q", got)
	}
}

// 2.x trimmed a piece before it read the escapes, so a blank behind a backslash went at every edge, whichever White_Space character it was (2026120311082264).
func TestMigrateTrimsABlankBehindABackslash(t *testing.T) {
	defer testID(t, "dh1cf")
	for _, c := range " \t\u000b\u000c\u0085\u00a0\u1680\u2003\u2028\u2029\u202f\u205f\u3000" {
		b := string(c)
		text := strings.ReplaceAll("v: x\\@\nh: x\\@# n\nl: a\\@, b\\@@, c\\@\ni:\n\t* x\\@\nk: x\\@y\n", "@", b)
		for _, from := range []string{"1.0", "1.1", "2.0"} {
			m := Migrate(text, from)
			if m.Ambiguous != 0 || m.Lost != 0 {
				t.Fatalf("%U %s: ambiguous %d lost %d", c, from, m.Ambiguous, m.Lost)
			}
			back := Parse(m.Text)
			if d := back.Diagnostics(); len(d) != 0 {
				t.Fatalf("%U: %v in %q", c, d, m.Text)
			}
			for _, w := range [][2]string{{"v", "x\\"}, {"h", "x\\"}, {"k", "x\\" + b + "y"}} {
				if got, _ := back.GetString(w[0]); got != w[1] {
					t.Fatalf("%U %s: %q", c, w[0], got)
				}
			}
			if got, _ := back.GetStringArray("l"); !reflect.DeepEqual(got, []string{"a\\", "b\\", "c\\"}) {
				t.Fatalf("%U l: %q", c, got)
			}
			if got, _ := back.GetStringArray("i"); !reflect.DeepEqual(got, []string{"x\\"}) {
				t.Fatalf("%U i: %q", c, got)
			}
		}
	}
	m := Migrate("dirs: C:\\Logs\\ , D:\\Data\\ , x\ne: a\\ , b\nf: a\\\\ , b\ng: a\\ ,\nh: a\\\\\\ , \"q\" \\ , c\ni: p\\ q\nj: a, b\\ # c\n", "2.0")
	want := "dirs: [\"C:\\Logs\\\", \"D:\\Data\\\", x]\ne: [\"a\\\", b]\nf: [a\\, b]\ng: \"a\\\"\nh: [\"a\\\\\", '\"q\" \\', c]\ni: p\\ q\nj: [a, b\\] # c\n"
	if !strings.HasPrefix(m.Text, want) {
		t.Fatalf("got %q\nwant %q", m.Text, want)
	}
}

// A file that does not say it is 2.x could be a 3.0 one, where a backslash
// is text. A piece that reads clean under these rules too is left and
// counted, so the CLI asks for --from=2.0. A line these rules refuse is 2.x
// either way, and converts, and from naming 2.0 converts it whole. A
// hand-typed `Format 2` line is ignored, as no shcl wrote one
// (2026120908123388), so it no longer stands in for from.
func TestMigrateCountsABackslashPairInAnUnstampedFile(t *testing.T) {
	defer testID(t, "de61b")
	text := "p: \"C:\\\\new\"\nt: C:\\temp\nw: C:\\work\nb: \"say \\\"hi\\\"\"\nl: a\\tb, c\n"
	m := Migrate(text, "")
	if m.Ambiguous != 2 || m.Lost != 0 {
		t.Fatalf("ambiguous %d lost %d\n%s", m.Ambiguous, m.Lost, m.Text)
	}
	if want := "p: \"C:\\\\new\"\nt: C:\\temp\nw: C:\\work\nb: 'say \"hi\"'\nl: [\"a\u25C9TAB\u25C9b\", c]\n"; m.Text != want {
		t.Fatalf("got %q\nwant %q", m.Text, want)
	}
	m = Migrate(text, "2.0")
	if m.Ambiguous != 0 || m.Lost != 0 {
		t.Fatalf("ambiguous %d lost %d\n%s", m.Ambiguous, m.Lost, m.Text)
	}
	if !strings.HasPrefix(m.Text, "p: \"C:\\new\"\nt: \"C:\u25C9TAB\u25C9emp\"\n") {
		t.Fatalf("%q", m.Text)
	}
}

// 1.2 read a quoted name as typed and 2.0 resolved its backslash pairs, so
// a name with one reads two ways across 2.x. Without from it stays as written
// and counts as lost, and the rest of its line still converts. With from, the
// format's step reads it as that format did, so it isn't lost
// (2026111919213927). Any other backslash in a name was text under both.
func TestMigrateCountsAQuotedNameWithABackslashPairLost(t *testing.T) {
	defer testID(t, "de61c")
	text := "'k\\\\x': C:\\temp\n\"n\\ty\".z: 1\n\"a\\b\": 2\nr: 3\n"
	if m := Migrate(text, ""); m.Lost != 2 || m.Ambiguous != 1 {
		t.Fatalf("lost %d, ambiguous %d\n%s", m.Lost, m.Ambiguous, m.Text)
	}
	for _, from := range []string{"2.0", "1.1", "1.0"} {
		if m := Migrate(text, from); m.Lost != 0 || m.Ambiguous != 0 {
			t.Fatalf("from %s: lost %d, ambiguous %d\n%s", from, m.Lost, m.Ambiguous, m.Text)
		}
	}
	// 2.0 resolved a name's backslash pairs, and 1.1 keyed it as typed.
	for _, c := range [][2]string{
		{"2.0", "\"k\\x\": \"C:\u25C9TAB\u25C9emp\"\n\"n\u25C9TAB\u25C9y\".z: 1\n"},
		{"1.1", "'k\\\\x': \"C:\u25C9TAB\u25C9emp\"\n\"n\\ty\".z: 1\n"},
	} {
		m := Migrate(text, c[0])
		if want := c[1] + "\"a\\b\": 2\nr: 3\n"; !strings.HasPrefix(m.Text, want) {
			t.Fatalf("from %s: got %q\nwant %q", c[0], m.Text, want)
		}
	}
	// Upgrade's from takes the file as 2.0 the same way (2026111917071578).
	if up := Upgrade(text, "2.0", true); up.Lost != 0 {
		t.Fatalf("%+v", up)
	}
}

// The 6 tests below built a list with a field under it, which no load, edit
// or merge builds now: the field line is kept and binds nothing (E001,
// 2026102307143752). TestAFieldUnderItemsStaysKept pins what each case does
// now.
// // A list with a field under it (E001) after an empty binding of its name
// // that has fields: no text loads it back, since a reload joins the list's
// // header to that binding and drops its items (E008). The load is left as it
// // is; a save that would write it refuses (2026100511210900). An edit and a
// // merge can each leave one. Same fixture in every runner.
// func TestAListNoTextLoadsBackRefusesToSave(t *testing.T) {
// 	defer testID(t, "ddkgy")
// 	src := "x: v\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n"
// 	doc, _ := ParseKeepLines(src, Standard)
// 	if doc.LostCount() != 0 {
// 		t.Fatalf("load lost %d", doc.LostCount())
// 	}
// 	if doc.SetEmpty("x(v)") != SetOk {
// 		t.Fatal("set empty refused")
// 	}
// 	text := doc.ToCanonical()
// 	if text != "x:\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n" {
// 		t.Fatalf("canonical %q", text)
// 	}
// 	if n := Parse(text).LostCount(); n != 2 {
// 		t.Fatalf("the reload drops both items: %d", n)
// 	}
// 	if doc.LostCount() != 2 {
// 		t.Fatalf("lost %d", doc.LostCount())
// 	}
// 	if _, kept := doc.ToTextKeepLines(); kept {
// 		t.Fatal("the source was canonical, and still no lines are kept")
// 	}
// 	f := filepath.Join(t.TempDir(), "t.shcl")
// 	if err := os.WriteFile(f, []byte(src), 0o644); err != nil {
// 		t.Fatal(err)
// 	}
// 	var refused *SaveRefused
// 	if err := doc.SaveFile(f); !errors.As(err, &refused) || refused.Lost != 2 {
// 		t.Fatalf("save: %v", err)
// 	}
// 	if _, err := doc.SaveFileKeepLines(f); !errors.As(err, &refused) || refused.Lost != 2 {
// 		t.Fatalf("keep save: %v", err)
// 	}
// 	if b, _ := os.ReadFile(f); string(b) != src {
// 		t.Fatalf("file changed: %q", b)
// 	}
// 	if err := doc.SaveFileLossy(f); err != nil {
// 		t.Fatalf("lossy save: %v", err)
// 	}
// 	// The same through a merge: the list arrives over an empty binding.
// 	merged := Parse("x:\n\tf: 1\n")
// 	merged.Merge(Parse("x:\n\t- a\n\t- b\n\tg: 2\n"))
// 	if merged.LostCount() != 2 {
// 		t.Fatalf("merge lost %d: %q", merged.LostCount(), merged.ToCanonical())
// 	}
// 	// An empty binding with no fields takes the list in, so nothing is lost,
// 	// and a list with no field under it goes in brackets.
// 	for _, src := range []string{"x: v\nx:\n\t- a\n\tg: 2\n", "x: v\n\tf: 1\nx:\n\t- a\n\t- b\n"} {
// 		doc := Parse(src)
// 		if doc.SetEmpty("x(v)") != SetOk || doc.LostCount() != 0 {
// 			t.Fatalf("%q: lost %d: %q", src, doc.LostCount(), doc.ToCanonical())
// 		}
// 	}
// }
//
// // A setter that empties a field joins the stacked list after it, fields and
// // all, as a reload would. A read made before the write has the lookup built,
// // and the fields that moved still have to be found through it.
// func TestAListJoiningAnEmptiedFieldKeepsItsFieldsFound(t *testing.T) {
// 	defer testID(t, "ddkgz")
// 	for _, c := range []struct{ src, path, field, want string }{
// 		{"b: x\nb:\n\t- 3\n\tk: 1\n", "b(0)", "b.k", "1"},
// 		{"b: x\nb: y z\n\t- 3\n\tk: 1\n", "b(0)", "b.k", "1"},
// 		{"x: v\nx:\n\t- a\n\tg: 2\n", "x(v)", "x.g", "2"},
// 	} {
// 		doc := Parse(c.src)
// 		if _, st := doc.GetString(c.field); st != Good {
// 			t.Fatalf("%q: before: %v", c.src, st)
// 		}
// 		if doc.SetEmpty(c.path) != SetOk {
// 			t.Fatalf("%q: set empty refused", c.src)
// 		}
// 		back := Parse(doc.ToCanonical())
// 		if v, st := back.GetString(c.field); st != Good || v != c.want {
// 			t.Fatalf("%q: reload: %q %v", c.src, v, st)
// 		}
// 		if v, st := doc.GetString(c.field); st != Good || v != c.want {
// 			t.Fatalf("%q: live: %q %v", c.src, v, st)
// 		}
// 		if !reflect.DeepEqual(doc.Paths(), back.Paths()) {
// 			t.Fatalf("%q: paths %v vs %v", c.src, doc.Paths(), back.Paths())
// 		}
// 	}
// }
//
// // A load can build that list too, under a kept array line (E028). The
// // canonical text writes the line as a comment and cannot load the list back,
// // so that save refuses. The source text does, so with no edits the save that
// // keeps lines writes it as it was.
// func TestAListTheSourceLoadsBackKeepsItsLines(t *testing.T) {
// 	defer testID(t, "ddkh0")
// 	src := "c:\n\ts: 1\nc: [1]\n\tb(*): 1\n\t- 3\n\ta: 2\n"
// 	doc, _ := ParseKeepLines(src, Standard)
// 	if doc.LostCount() != 2 {
// 		t.Fatalf("the wildcard line and the item: lost %d", doc.LostCount())
// 	}
// 	if text, kept := doc.ToTextKeepLines(); !kept || text != src {
// 		t.Fatalf("keep: %v %q", kept, text)
// 	}
// 	f := filepath.Join(t.TempDir(), "t.shcl")
// 	if err := os.WriteFile(f, []byte(src), 0o644); err != nil {
// 		t.Fatal(err)
// 	}
// 	var refused *SaveRefused
// 	if err := doc.SaveFile(f); !errors.As(err, &refused) || refused.Lost != 2 {
// 		t.Fatalf("save: %v", err)
// 	}
// 	if kept, err := doc.SaveFileKeepLines(f); err != nil || !kept {
// 		t.Fatalf("keep save: %v %v", kept, err)
// 	}
// 	if b, _ := os.ReadFile(f); string(b) != src {
// 		t.Fatalf("file changed: %q", b)
// 	}
// }
//
// // A merge adds a list with a field under it as a new instance after an empty
// // binding of its name. A comment or kept line left after the binding held the
// // join off, though a reload joins the two (2026100520243961).
// func TestAMergedListJoinsAnEmptyFieldPastAComment(t *testing.T) {
// 	defer testID(t, "ddkh1")
// 	layer := Parse("p:\n\ts:\n\t\t- 0\n\t\tc: 1\n")
// 	for _, base := range []string{
// 		"p:\n\ts:\n\t# c\n",
// 		"p:\n\ts:\n\tk: [1\n",
// 		"p:\n\ts:\n\t# c\n\t\t# d\n",
// 		"p:\n\ts:\n\t# c\n\tt: 2\n",
// 	} {
// 		doc := Parse(base)
// 		doc.Merge(layer)
// 		text := doc.ToCanonical()
// 		back := Parse(text)
// 		if back.ToCanonical() != text {
// 			t.Fatalf("%q: not a fixpoint: %q", base, text)
// 		}
// 		if !reflect.DeepEqual(doc.Paths(), back.Paths()) {
// 			t.Fatalf("%q: paths %v vs %v", base, doc.Paths(), back.Paths())
// 		}
// 		for _, d := range []*Document{doc, back} {
// 			if v, st := d.GetString("p.s.c"); st != Good || v != "1" {
// 				t.Fatalf("%q: p.s.c %q %v", base, v, st)
// 			}
// 		}
// 		if n := len(doc.Instances("p.s")); n != 1 {
// 			t.Fatalf("%q: %d instances", base, n)
// 		}
// 	}
// }
//
// // A list that joins an empty binding brings its fields, and the binding's
// // own kept line inside its block is written after them. A merge left it
// // filed inside the block, so a remove of the last field wrote it before the
// // kept line among the items, and a reload after it (2026100914525821).
// func TestAJoinedListFilesTheBindingsLinesLikeAReload(t *testing.T) {
// 	defer testID(t, "ddqs2")
// 	layer := Parse("srv:\n\t- 1\n\t*\n\tb: 1\n")
// 	doc := Parse("srv:\n\t[\n")
// 	doc.Merge(layer)
// 	text := doc.ToCanonical()
// 	if want := "srv:\n\t- 1\n\t*\n\tb: 1\n\t[\n"; text != want {
// 		t.Fatalf("merged %q, want %q", text, want)
// 	}
// 	back := Parse(text)
// 	if doc.Remove("srv.b") != 1 || back.Remove("srv.b") != 1 {
// 		t.Fatal("remove srv.b")
// 	}
// 	if got, want := doc.ToCanonical(), "srv:\n\t- 1\n\t*\n\t[\n"; got != want {
// 		t.Fatalf("removed %q, want %q", got, want)
// 	}
// 	if back.ToCanonical() != doc.ToCanonical() {
// 		t.Fatalf("reload %q, document %q", back.ToCanonical(), doc.ToCanonical())
// 	}
// 	// The write side's join, when a remove empties the binding.
// 	doc = Parse("srv:\n\tx: 1\n\t[\n")
// 	doc.Merge(layer)
// 	if doc.Remove("srv.x") != 1 {
// 		t.Fatal("remove srv.x")
// 	}
// 	back = Parse(doc.ToCanonical())
// 	if doc.Remove("srv.b") != 1 || back.Remove("srv.b") != 1 {
// 		t.Fatal("remove srv.b after the join")
// 	}
// 	if back.ToCanonical() != doc.ToCanonical() {
// 		t.Fatalf("after the join: reload %q, document %q", back.ToCanonical(), doc.ToCanonical())
// 	}
// }
//
// // The remove twin: the merge without the gap builds the list no text loads
// // back, after a binding with a field. A remove that takes that field joins
// // the list, and one that takes the list's field puts it in brackets, as a
// // reload reads each.
// func TestARemoveSettlesAListAfterAnEmptyField(t *testing.T) {
// 	defer testID(t, "ddkh8")
// 	for _, c := range []struct{ path, want string }{
// 		{"p.s.x", "p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"},
// 		{"p.s.c", "p:\n\ts:\n\t\tx: 1\n\ts: [0]\n"},
// 	} {
// 		doc := Parse("p:\n\ts:\n\t\tx: 1\n")
// 		doc.Merge(Parse("p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"))
// 		if doc.LostCount() == 0 {
// 			t.Fatalf("%s: the list no text loads back", c.path)
// 		}
// 		if n := doc.Remove(c.path); n != 1 {
// 			t.Fatalf("%s: removed %d", c.path, n)
// 		}
// 		text := doc.ToCanonical()
// 		if text != c.want {
// 			t.Fatalf("%s: %q", c.path, text)
// 		}
// 		back := Parse(text)
// 		if back.ToCanonical() != text || !reflect.DeepEqual(doc.Paths(), back.Paths()) {
// 			t.Fatalf("%s: reload differs", c.path)
// 		}
// 		if doc.LostCount() != 0 {
// 			t.Fatalf("%s: lost %d", c.path, doc.LostCount())
// 		}
// 	}
// }

// A field line under stacked items is kept and binds nothing (E001), and so is
// an item after a field line (E008). Where an edit or a merge leaves one that
// a reload would bind, it is written as a comment. Same fixture in every
// runner.
func TestAFieldUnderItemsStaysKept(t *testing.T) {
	defer testID(t, "deav8")
	check := func(doc *Document, want string) {
		t.Helper()
		text := doc.ToCanonical()
		if text != withStamp(want) {
			t.Fatalf("canonical %q, want %q", text, withStamp(want))
		}
		back := Parse(text)
		if back.ToCanonical() != text || !reflect.DeepEqual(doc.Paths(), back.Paths()) {
			t.Fatalf("reload differs: %q", text)
		}
		if doc.LostCount() != 0 || back.LostCount() != 0 {
			t.Fatalf("lost %d, reload %d: %q", doc.LostCount(), back.LostCount(), text)
		}
	}
	// The load keeps both lines, and the items around them still join.
	src := "a:\n\t- x\n\tb: 1\n\t- y\nc:\n\td: 1\n\t- z\n\te: 2\n"
	doc := Parse(src)
	var codes []string
	for _, d := range doc.Diagnostics() {
		codes = append(codes, fmt.Sprintf("%d %s", d.Line, d.Code))
	}
	if !reflect.DeepEqual(codes, []string{"3 E001", "7 E008"}) {
		t.Fatalf("diagnostics %v", codes)
	}
	if v, st := doc.GetStringArray("a"); st != Good || !reflect.DeepEqual(v, []string{"x", "y"}) {
		t.Fatalf("a: %v %v", v, st)
	}
	if _, st := doc.GetString("a.b"); st == Good {
		t.Fatal("a.b binds")
	}
	if got := doc.Children("c"); !reflect.DeepEqual(got, []string{"d", "e"}) {
		t.Fatalf("c children %v", got)
	}
	check(doc, src)
	// A list after an empty binding of its name goes in brackets, so the field
	// line kept after its items is written as a comment.
	doc = Parse("x: v\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n")
	if doc.SetEmpty("x(v)") != SetOk {
		t.Fatal("set empty refused")
	}
	check(doc, "x:\n\tf: 1\nx: [a, b]\n\t# g: 2\n")
	doc = Parse("p:\n\ts:\n\t\tx: 1\n")
	doc.Merge(Parse("p:\n\ts:\n\t\t- 0\n\t\tc: 1\n"))
	check(doc, "p:\n\ts:\n\t\tx: 1\n\ts: [0]\n\t\t# c: 1\n")
	// A setter that replaces the list moves the kept line above it.
	doc = Parse("a:\n\t- x\n\tb: 1\n\t- y\nd: 1\n")
	if doc.SetStringArray("a", []string{"p", "q"}) != SetOk {
		t.Fatal("set array refused")
	}
	check(doc, "# b: 1\na:\n\t- p\n\t- q\nd: 1\n")
	// A remove of the field before it leaves the item where it would join.
	doc = Parse("a:\n\tb: 1\n\t- x\n\tc: 2\n")
	if doc.Remove("a.b") != 1 {
		t.Fatal("remove a.b")
	}
	check(doc, "a:\n\t# - x\n\tc: 2\n")
	if doc.Remove("a.c") != 1 {
		t.Fatal("remove a.c")
	}
	check(doc, "a:\n\t# - x\n")
	// A line refused for its value still holds its level open under items,
	// for what is kept under it. A line that would bind through it is E001.
	doc = Parse("a:\n\tb: x, , y\n\t\tno colon here\na: 1, , 2\n  - 0\n")
	check(doc, "a: 1, , 2\na:\n\t- 0\n\tb: x, , y\n\t\tno colon here\n")
	src = "a:\n\t- 0\n\tb: x, , y\n\t\tc: 1\n\t\t- 2\n"
	doc = Parse(src)
	codes = nil
	for _, d := range doc.Diagnostics() {
		codes = append(codes, fmt.Sprintf("%d %s", d.Line, d.Code))
	}
	if !reflect.DeepEqual(codes, []string{"3 E026", "4 E001", "5 E001"}) {
		t.Fatalf("diagnostics %v", codes)
	}
	if v, st := doc.GetStringArray("a"); st != Good || !reflect.DeepEqual(v, []string{"0"}) {
		t.Fatalf("a: %v %v", v, st)
	}
	check(doc, src)
	// Once a merge brackets the list, such a line is a comment, at most one
	// level past the comment before it.
	doc = Parse("a:\n\t- 0\n\tb: x, , y\n\t\tc: p, , q\n\t# note\n\t\t\td: 1\n")
	doc.Merge(Parse("z: 1\n"))
	check(doc, "a: [0]\n\tb: x, , y\n\t\tc: p, , q\n\t# note\n\t\t# d: 1\nz: 1\n")
}

// An index can select a list, and a dotted line through it does what the
// same field on the line under `srv(0):` does: an array line is kept for the
// field (E028), and a field after stacked items is kept (E001). So no load or
// merge builds a list with a field under it. Same fixture in every runner.
func TestAnIndexOntoAListTakesNoField(t *testing.T) {
	defer testID(t, "decb3")
	check := func(doc *Document, want string) {
		t.Helper()
		text := doc.ToCanonical()
		if text != withStamp(want) {
			t.Fatalf("canonical %q, want %q", text, withStamp(want))
		}
		back := Parse(text)
		if back.ToCanonical() != text || !reflect.DeepEqual(doc.Paths(), back.Paths()) {
			t.Fatalf("reload differs: %q", text)
		}
		if doc.LostCount() != 0 || back.LostCount() != 0 {
			t.Fatalf("lost %d, reload %d: %q", doc.LostCount(), back.LostCount(), text)
		}
	}
	codes := func(doc *Document) []string {
		var out []string
		for _, d := range doc.Diagnostics() {
			out = append(out, fmt.Sprintf("%d %s", d.Line, d.Code))
		}
		return out
	}
	doc := Parse("srv: [a]\nsrv(0).tls: on\n")
	if got := codes(doc); !reflect.DeepEqual(got, []string{"1 E028"}) {
		t.Fatalf("diagnostics %v", got)
	}
	if v, st := doc.GetString("srv.tls"); st != Good || v != "on" {
		t.Fatalf("srv.tls: %q %v", v, st)
	}
	if got := codes(Parse("srv: [a]\nsrv(0):\n\ttls: on\n")); !reflect.DeepEqual(got, []string{"1 E028"}) {
		t.Fatalf("nested diagnostics %v", got)
	}
	check(doc, "srv: [a]\n\ttls: on\n")
	doc = Parse("srv:\n\t- a\nsrv(0).tls: on\n")
	if got := codes(doc); !reflect.DeepEqual(got, []string{"3 E001"}) {
		t.Fatalf("diagnostics %v", got)
	}
	if v, st := doc.GetStringArray("srv"); st != Good || !reflect.DeepEqual(v, []string{"a"}) {
		t.Fatalf("srv: %v %v", v, st)
	}
	if _, st := doc.GetString("srv.tls"); st == Good {
		t.Fatal("srv.tls binds")
	}
	// The emitter walks the index now, so the line stays as written, where a
	// reload keeps it again (2026102821334970, TestAnIndexWithNoInstanceStaysKept).
	// check(doc, "srv:\n\t- a\n# srv(0).tls: on\n")
	// The 2M merge fuzz's case: the layer brought the list and the field.
	doc = Parse("m: 1\n")
	doc.Merge(Parse("srv: [a]\nsrv(0).tls: on\n"))
	check(doc, "m: 1\nsrv: [a]\n\ttls: on\n")
	doc = Parse("m: 1\n")
	doc.Merge(Parse("srv:\n\t- a\nsrv(0).tls: on\n"))
	check(doc, "m: 1\nsrv: [a]\n# srv(0).tls: on\n")
}

// An index that selects no instance bound before it is kept (E003): the line
// binds nothing, opens none of its path's fields, and nothing is lost. Where a
// merge or an edit puts an instance above it, it is written as a comment. One
// that opens a raw block is dropped with it. Same fixture in every runner.
func TestAnIndexWithNoInstanceStaysKept(t *testing.T) {
	defer testID(t, "deky0")
	check := func(doc *Document, want string) {
		t.Helper()
		text := doc.ToCanonical()
		if text != withStamp(want) {
			t.Fatalf("canonical %q, want %q", text, withStamp(want))
		}
		back := Parse(text)
		if back.ToCanonical() != text || !reflect.DeepEqual(doc.Paths(), back.Paths()) {
			t.Fatalf("reload differs: %q", text)
		}
		if back.LostCount() != 0 {
			t.Fatalf("reload lost %d: %q", back.LostCount(), text)
		}
	}
	codes := func(doc *Document) []string {
		var out []string
		for _, d := range doc.Diagnostics() {
			out = append(out, fmt.Sprintf("%d %s", d.Line, d.Code))
		}
		return out
	}
	src := "a: 1\na(5).b: 2  # c\nx.a(0).b: 1\nh: \"open\n\tb(0).c: 1\na(3).d: [1, 2]\nz: 1\n"
	doc := Parse(src)
	if got := codes(doc); !reflect.DeepEqual(got, []string{"2 E003", "3 E003", "4 E017", "5 E003", "6 E003"}) {
		t.Fatalf("diagnostics %v", got)
	}
	if doc.LostCount() != 0 || !reflect.DeepEqual(doc.Paths(), []string{"a", "z"}) {
		t.Fatalf("lost %d, paths %v", doc.LostCount(), doc.Paths())
	}
	check(doc, src)
	doc = Parse("a: 1\na(5).b: ```\n\tbody: 1\n```\nz: 1\n")
	if got := codes(doc); !reflect.DeepEqual(got, []string{"2 E003"}) || doc.LostCount() != 1 {
		t.Fatalf("raw: diagnostics %v, lost %d", got, doc.LostCount())
	}
	// A dotted line onto stacked items through an index stays as written.
	src = "srv:\n\t- a\nsrv(0).tls: on\n"
	check(Parse(src), src)
	// A merge brings the instance above it.
	doc = Parse("a: 1\na(1).b: 2\nz: 1\n")
	doc.Merge(Parse("a: 1\na: 2\n"))
	check(doc, "a: 1\na: 2\n# a(1).b: 2\nz: 1\n")
	// An edit far above it gives the index one, and the document settles.
	doc = Parse("p:\n\tx: bar\n\t\ty: 1\nw: 1\np.x(foo).y(0).z: 1\nq: 1\n")
	if got := codes(doc); !reflect.DeepEqual(got, []string{"5 E003"}) {
		t.Fatalf("edit: diagnostics %v", got)
	}
	if st := doc.SetString("p.x", "foo"); st != SetOk {
		t.Fatalf("set: %v", st)
	}
	check(doc, "p:\n\tx: foo\n\t\ty: 1\nw: 1\n# p.x(foo).y(0).z: 1\nq: 1\n")
	// It settled to the comment, as a save and a reload would have.
	if st := doc.SetString("p.x", "bar"); st != SetOk {
		t.Fatalf("set back: %v", st)
	}
	check(doc, "p:\n\tx: bar\n\t\ty: 1\nw: 1\n# p.x(foo).y(0).z: 1\nq: 1\n")
}

// A set that makes a second instance with a value one already has folds it
// into that one. The data is as it was, so the text is too: the kept lines
// beside it stay, and only a comment written against it goes along. The lines
// that ended the block went above the old instance, where one read as a
// comment or bound (2026110312163204). A kept line among a stacked list's
// items that names the list goes above it as the noted comment on the first
// set, not the second (2026110312163205). Same fixture in every runner.
func TestASetThatFoldsLeavesKeptLines(t *testing.T) {
	defer testID(t, "detsc")
	set := func(src, path, text string) string {
		t.Helper()
		doc := Parse(src)
		if st := doc.SetLiteral(path, text); st != SetOk {
			t.Fatalf("set %q on %q: %v", path, src, st)
		}
		out := doc.ToCanonical()
		back := Parse(out)
		if back.ToCanonical() != out || !reflect.DeepEqual(doc.Paths(), back.Paths()) {
			t.Fatalf("reload differs: %q", out)
		}
		if back.LostCount() != 0 {
			t.Fatalf("reload lost %d: %q", back.LostCount(), out)
		}
		cut, ok := strings.CutSuffix(out, StampLine+"\n")
		if !ok {
			t.Fatalf("no stamp: %q", out)
		}
		return cut
	}
	expect := func(got, want string) {
		t.Helper()
		if got != want {
			t.Fatalf("got %q, want %q", got, want)
		}
	}
	for _, src := range []string{
		"a:\n\tb: y\n\tc: 1\n\t- 1\n",
		"a: v\n\tb: y\n\tc: 1\n\t- 1\n",
		"a:\n\tb: y\n\tc: 1\n\tx(3).y: 1\n",
		"a:\n\tb: y\n\tc: 1\n\t-\n",
		"a:\n\tb: y\n\tc: 1\n\tq: [1\n",
		"a:\n\tb: y\n\tq: [1\n\t# note\nz: 1\n",
	} {
		expect(set(src, "a.b(z)", "y"), src)
	}
	src := "c: 1\nb: y\n\tq: 1\nd: 1\n- 1\n"
	expect(set(src, "b(a)", "y"), src)
	// An instance set to an earlier one's value.
	expect(set("a:\n\tb: y\n\t# note\n\tq: [1\n\t# against\n\tb: x\n\tz: 1\n", "a.b(x)", "y"),
		"a:\n\t# against\n\tb: y\n\t# note\n\tq: [1\n\tz: 1\n")
	// The two instances' fields fold too. A kept line beside one stays beside
	// it, after the block it folded into.
	expect(set("b: y\n\tk:\n\t\tm: 1\n\t\tq: [1\nb: x\n\tp: [2\n\tk:\n\t\tm: 1\n\t\t- 2\n", "b(x)", "y"),
		"b: y\n\tk:\n\t\tm: 1\n\t\tq: [1\n\t\t- 2\n\tp: [2\n")
	once := set("a:\n\t- 1\n\ta: [1, 2\n\t- 2\n", "a", "1")
	expect(once, "# a: [1, 2  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing ']' on the line\na: 1\n")
	expect(set(once, "a", "1"), once)
}

// A line kept in a leaf's block stays in the merged block when the other layer
// replaces the leaf, as it does when a setter changes the leaf in place. It
// went to the root, above the field, where an item reloaded as E007. Same
// fixture in every runner.
func TestAReplacedLeafKeepsTheLinesKeptInItsBlock(t *testing.T) {
	defer testID(t, "dekz2")
	for _, c := range []struct{ src, want, code string }{
		{"val: 1\n\ta: [1\nz: 2\n", "val: 1\n\ta: [1\n\ta: [1\nz: 2\n", "E019"},
		{"val: 1\n\t- e\nz: 2\n", "val: 1\n\t- e\n\t- e\nz: 2\n", "E011"},
	} {
		doc := Parse(c.src)
		doc.Merge(Parse(c.src))
		text := doc.ToCanonical()
		if text != withStamp(c.want) {
			t.Fatalf("canonical %q, want %q", text, c.want)
		}
		back := Parse(text)
		if back.ToCanonical() != text || back.LostCount() != 0 {
			t.Fatalf("reload differs or loses: %q", text)
		}
		var codes []string
		for _, d := range back.Diagnostics() {
			codes = append(codes, fmt.Sprintf("%d %s", d.Line, d.Code))
		}
		if !reflect.DeepEqual(codes, []string{"2 " + c.code, "3 " + c.code}) {
			t.Fatalf("reload diagnostics %v", codes)
		}
	}
}

// A field with lines under it takes one plain value or none (E028), so a
// setter puts no field under an array and no array over fields. Each used to
// write text that reloads as E028.
func TestASetterKeepsFieldsAndArraysApart(t *testing.T) {
	defer testID(t, "ddkgx")
	src := "l: [a]\nc: 1\n\tk: 2\n"
	doc := Parse(src)
	if doc.SetInt("l.c", 1) == SetOk {
		t.Fatalf("a field under an array: %q", doc.ToCanonical())
	}
	if doc.SetLiteral("c", "[1, 2]") == SetOk || doc.SetStringArray("c", []string{"1"}) == SetOk {
		t.Fatalf("an array over fields: %q", doc.ToCanonical())
	}
	if doc.ToCanonical() != withStamp(src) {
		t.Fatalf("changed: %q", doc.ToCanonical())
	}
	// An array with nothing under it takes a new one, and a stacked list
	// written with '- ' stays stacked.
	doc = Parse("l: [a]\nz:\n\t- a\n\t- b\n")
	if doc.SetStringArray("l", []string{"b", "c"}) != SetOk || doc.SetStringArray("z", []string{"x"}) != SetOk {
		t.Fatal("an array setter refused")
	}
	if got := doc.ToCanonical(); got != withStamp("l: [b, c]\nz:\n\t- x\n") {
		t.Fatalf("got %q", got)
	}
}

// A selector is written in parens. One in brackets is the old spelling: a
// file line is E029 and kept, and a lookup, a setter or a schema path in
// brackets is refused. A body starting with `#`, the old index, is refused
// too. Same fixture in every runner.
func TestBracketSelectorsAreTheOldSpelling(t *testing.T) {
	defer testID(t, "ddkme")
	doc := Parse("srv: web\n\tport: 80\nsrv[web]:\n\thost: h\n")
	d := doc.Diagnostics()
	if len(d) != 1 || d[0].Code != "E029" || d[0].Line != 3 {
		t.Fatalf("diagnostics %v", d)
	}
	if n := doc.LostCount(); n != 0 {
		t.Fatalf("LostCount %d", n)
	}
	if v := doc.ReadString("srv(web).host").Value; v != "h" {
		t.Fatalf("srv(web).host = %q", v)
	}
	if n := doc.Count("srv"); n != 1 {
		t.Fatalf("srv count %d", n)
	}
	// Was NotFound until reads got BadPath (2026100717500001).
	// if st := doc.ReadString("srv[web].host").Status; st != NotFound {
	// 	t.Fatalf("srv[web].host status %v", st)
	// }
	if st := doc.ReadString("srv[web].host").Status; st != BadPath {
		t.Fatalf("srv[web].host status %v", st)
	}
	if n := doc.Count("srv[web]"); n != 0 {
		t.Fatalf("srv[web] count %d", n)
	}
	for path, want := range map[string]SetStatus{"srv[web].x": SetBadPath, "srv(#0).x": SetBadPath, "srv(0).x": SetOk} {
		if got := doc.CheckSetPath(path); got != want {
			t.Errorf("CheckSetPath(%q) = %v, want %v", path, got, want)
		}
	}
	if doc.SetInt("srv[web].x", 1) == SetOk {
		t.Fatal("a setter took a path in brackets")
	}
	if doc.SetInt("srv(web).x", 1) != SetOk {
		t.Fatal("a setter refused srv(web).x")
	}
	if got := doc.ToCanonical(); !strings.HasPrefix(got, "srv[web]:\nsrv: web\n") {
		t.Fatalf("got %q", got)
	}
	var tok Tokens
	Tokenize("a(x).b[y].c: 1", ':', false, RulesCurrent, &tok)
	if tok.BracketSelector != 6 {
		t.Fatalf("BracketSelector %d, want 6", tok.BracketSelector)
	}
	Tokenize("a(x).b(y).c: 1", ':', false, RulesCurrent, &tok)
	if tok.BracketSelector != -1 {
		t.Fatalf("BracketSelector %d, want -1", tok.BracketSelector)
	}
	schema := Parse("field: \"srv[*].port\"\n")
	found := false
	for _, v := range Parse("srv: a\n").Validate(schema) {
		if v.Code == "V093" && strings.Contains(v.Message, "parens") {
			found = true
		}
	}
	if !found {
		t.Fatal("no V093 naming parens")
	}
}

// A parent whose default is an array has no selector a child line can use,
// since a selector matches one plain value. Generation refuses it rather
// than write a child that makes another instance.
func TestInitRefusesAChildOfAnArrayParent(t *testing.T) {
	defer testID(t, "ddkmf")
	schema := Parse("field: tags\n\trequired: yes\n\tdefault: [a]\nfield: tags.k\n\trequired: yes\n")
	text, faults := Generate(schema, true)
	found := false
	for _, d := range faults {
		if d.Code == "V097" && strings.Contains(d.Message, "no selector spelling") {
			found = true
		}
	}
	if !found {
		t.Fatalf("a child of an array parent generated: %q %v", text, faults)
	}
}

const defaultText = "port: abc  # the port\nempty:\ngood: 8080\nlist: [80, 443]\nflag: maybe\nports: 80\nwords: a\nscript:\n\t```sh\n\techo hi\n\t```\nsrv:\n\tk: 1\nn: $5\n"

// A default form writes where the field is missing, empty or does not read
// as its type, and keeps a value it replaces above the field as a comment
// with a note. A raw block stays (RawBlock), an array on a field with lines
// under it is refused as from the plain setter, and the value is judged
// first. The typed read decides, at the document's strictness, so `$5` is an
// int only when loose. A second call writes nothing, and the canonical text
// is a fixpoint. Same table in every runner.
func TestDefaultFillsWhatDoesNotRead(t *testing.T) {
	defer testID(t, "ddrnc")
	note := func(line, path, what string) string {
		return "# " + line + "  ## replaced by shcl when setting a default for " + path + ", 2026-10-04 00:15:00 PDT: not " + what
	}
	rows := []struct {
		op, want, note string
		writes         bool
	}{
		{"int-default\tport\t9", "Ok", note("port: abc", "port", "an int"), true},
		{"int-default\tempty\t3", "Ok", "", true},
		{"int-default\tgood\t1", "Ok", "", false},
		{"int-default\tlist\t1", "Ok", note("list: [80, 443]", "list", "an int"), true},
		{"float-default\tlist\t1.5", "Ok", note("list: [80, 443]", "list", "a float"), true},
		{"bool-default\tflag\ttrue", "Ok", note("flag: maybe", "flag", "a bool"), true},
		{"datetime-default\tport\t2026-01-02", "Ok", note("port: abc", "port", "a datetime"), true},
		{"int-array-default\tports\t1", "Ok", "", false},
		{"int-array-default\twords\t1\t2", "Ok", note("words: a", "words", "an int array"), true},
		{"raw-default\tport\tsh\techo", "Ok", note("port: abc", "port", "a raw block"), true},
		{"int-default\tscript\t1", "RawBlock", "", false},
		{"int-array-default\tscript\t1", "RawBlock", "", false},
		{"string-default\tscript\tx", "Ok", "", false},
		{"string-default\tempty\tx", "Ok", "", true},
		{"literal-default\tport\t[1, 2]", "Ok", "", false},
		{"int-default\tsrv\t5", "Ok", "", true},
		{"int-array-default\tsrv\t1", "HasChildren", "", false},
		{"int-default\tn\t1", "Ok", note("n: $5", "n", "an int"), true},
	}
	for _, r := range rows {
		doc := Parse(defaultText)
		before := doc.ToCanonical()
		path := strings.Split(r.op, "\t")[1]
		had := len(doc.Comments(path))
		got := "Ok"
		if err := tryApplyOpTest(doc, r.op); err != nil {
			got = err.Error()[strings.LastIndex(err.Error(), ": ")+2:]
		}
		if got != r.want {
			t.Fatalf("%q: got %s, want %s", r.op, got, r.want)
		}
		after := doc.ToCanonical()
		if (after != before) != r.writes {
			t.Fatalf("%q: wrote %v:\n%s", r.op, after != before, after)
		}
		notes := doc.Comments(path)
		if r.note == "" {
			if len(notes) != had {
				t.Fatalf("%q: comments %q", r.op, notes)
			}
		} else {
			if len(notes) != had+1 || notes[had] != r.note || !strings.Contains(after, notes[had]+"\n") {
				t.Fatalf("%q: comments %q, want %q:\n%s", r.op, notes, r.note, after)
			}
		}
		if back := Parse(after).ToCanonical(); back != after {
			t.Fatalf("%q: not a fixpoint:\n%s", r.op, back)
		}
		again := Parse(after)
		_ = tryApplyOpTest(doc, r.op)
		_ = tryApplyOpTest(again, r.op)
		if doc.ToCanonical() != after || again.ToCanonical() != after {
			t.Fatalf("%q: a second call wrote", r.op)
		}
	}
	nan := Parse(defaultText)
	if st := nan.SetFloatDefault("port", math.NaN()); st != SetNotFinite || nan.ToCanonical() != Parse(defaultText).ToCanonical() {
		t.Fatalf("NaN over a bad value: %v", st)
	}
	loose, err := ParseWith(defaultText, Loose)
	if err != nil {
		t.Fatal(err)
	}
	before := loose.ToCanonical()
	if st := loose.SetIntDefault("n", 1); st != SetOk || loose.ToCanonical() != before || loose.ReadInt("n").Status != Good {
		t.Fatalf("loose $5: %v\n%s", st, loose.ToCanonical())
	}
}

// A replaced line kept as a comment goes through the save that keeps lines,
// `fmt` and a reload unchanged, and a run of the same defaults on the saved
// text writes nothing. Same fixture in every runner.
func TestDefaultReplaceRoundTrips(t *testing.T) {
	defer testID(t, "ddrng")
	text := "srv:\n    Port:   abc     # keep\n    other: 1\nlist:\n  - 80\n  - x  # ex\nn: 5\n"
	ops := []string{"int-default\tsrv.port\t9", "int-array-default\tlist\t1\t2", "int-default\tn\t7"}
	want := "srv:\n    # port: abc  ## replaced by shcl when setting a default for srv.port, 2026-10-04 00:15:00 PDT: not an int\n    Port:   9     # keep\n    other: 1\n# ex\n# list: [80, x]  ## replaced by shcl when setting a default for list, 2026-10-04 00:15:00 PDT: not an int array\nlist:\n    - 1\n    - 2\nn: 5\n## SHCL format 3.0\n"
	doc, err := ParseKeepLines(text, Standard)
	if err != nil {
		t.Fatal(err)
	}
	for _, op := range ops {
		applyOpTest(t, doc, op, op)
	}
	saved, kept := keepText(t, doc)
	if !kept || saved != want {
		t.Fatalf("kept %v:\n%s", kept, saved)
	}
	canon := doc.ToCanonical()
	if Parse(saved).ToCanonical() != canon || Parse(canon).ToCanonical() != canon {
		t.Fatalf("reload or fmt changed it:\n%s", canon)
	}
	back, err := ParseKeepLines(saved, Standard)
	if err != nil {
		t.Fatal(err)
	}
	for _, op := range ops {
		applyOpTest(t, back, op, op)
	}
	if again, kept := keepText(t, back); again != saved || !kept {
		t.Fatalf("a second run wrote:\n%s", again)
	}
	if notes := back.Comments("srv.port"); len(notes) != 1 || !strings.Contains(saved, notes[0]) {
		t.Fatalf("comments %q", notes)
	}
	if v, st := back.GetInt("srv.port"); st != Good || v != 9 {
		t.Fatalf("srv.port %d %v", v, st)
	}
	if v, st := back.GetIntArray("list"); st != Good || len(v) != 2 || v[0] != 1 || v[1] != 2 {
		t.Fatalf("list %v %v", v, st)
	}
}

// A Schema line reads by check's rules through ReadNamedSchema: from the
// config's directory, or the working directory when the path has none; a URL
// is never fetched; only a regular file is read, and none over 16 MiB. The
// CLI's check is this call, so its rows in cli-regress pin the same rules.
// Same fixture in every runner.
func TestReadNamedSchemaFollowsCheckRules(t *testing.T) {
	defer testID(t, "ddrn8")
	d := t.TempDir()
	cfg := d + "/cfg.shcl"
	must := func(err error) {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
	}
	must(os.Mkdir(d+"/sub", 0o755))
	must(os.WriteFile(d+"/s.shcl", []byte("field: port\n"), 0o644))
	must(os.WriteFile(d+"/bad.shcl", []byte("a: \xff\n"), 0o644))
	must(os.WriteFile(d+"/big.shcl", []byte(strings.Repeat("a", 16<<20+1)), 0o644))
	line := func(r string) string { return "a: 1\n##    Schema   " + r + "\n" }

	r := ReadNamedSchema(line("s.shcl"), cfg)
	if r.Status != SchemaGood || r.Text != "field: port\n" || r.Path != d+"/s.shcl" || r.Line != 2 || r.Message != "" {
		t.Fatalf("good: %+v", r)
	}
	abs := d + "/s.shcl"
	if r := ReadNamedSchema(line(abs), "cfg.shcl"); r.Path != abs || r.Status != SchemaGood {
		t.Fatalf("absolute: %+v", r)
	}

	if r := ReadNamedSchema("a: 1\n", cfg); r.Status != SchemaNotFound || r.Path != "" || r.Line != 0 {
		t.Fatalf("no line: %+v", r)
	}
	if r := ReadNamedSchema("##    Schema\na: 1\n", cfg); r.Status != SchemaEmpty || r.Path != "" || r.Line != 1 {
		t.Fatalf("empty: %+v", r)
	}

	r = ReadNamedSchema(line("https://example.com/s.shcl"), cfg)
	if r.Status != SchemaURL || r.Path != "https://example.com/s.shcl" || r.Text != "" || r.Message == "" {
		t.Fatalf("url: %+v", r)
	}

	for _, file := range []string{"cfg.shcl", "-", ""} {
		if r := ReadNamedSchema(line("gone.shcl"), file); r.Status != SchemaFileNotFound || r.Path != "./gone.shcl" {
			t.Fatalf("%q: %+v", file, r)
		}
	}
	r = ReadNamedSchema(line("gone.shcl"), cfg)
	if r.Status != SchemaFileNotFound || !strings.HasPrefix(r.Message, d+"/gone.shcl: ") {
		t.Fatalf("gone: %+v", r)
	}

	named := func(r string) SchemaStatus { return ReadNamedSchema(line(r), cfg).Status }
	for _, c := range []struct {
		r    string
		want SchemaStatus
	}{
		{"sub", SchemaIsDirectory},
		{"big.shcl", SchemaTooLarge},
		{"bad.shcl", SchemaUnreadable},
		{"s.shcl\x00x", SchemaUnreadable},
	} {
		if got := named(c.r); got != c.want {
			t.Errorf("%q: %v, want %v", c.r, got, c.want)
		}
	}
	if runtime.GOOS == "windows" {
		if got := named("NUL"); got != SchemaNotRegular {
			t.Errorf("NUL: %v", got)
		}
		for _, n := range []string{`//host/share/s.shcl`, `\\host\share\s.shcl`, `\??\C:\s.shcl`} {
			if r := ReadNamedSchema(line(n), cfg); r.Status != SchemaNetworkPath || r.Path != n {
				t.Errorf("%q: %+v", n, r)
			}
		}
	} else {
		if got := named("/dev/null"); got != SchemaNotRegular {
			t.Errorf("/dev/null: %v", got)
		}
		must(exec.Command("mkfifo", d+"/fifo").Run())
		if got := named("fifo"); got != SchemaNotRegular {
			t.Errorf("fifo: %v", got)
		}
		if got := named("//host/share/s.shcl"); got != SchemaFileNotFound {
			t.Errorf("share path on POSIX: %v", got)
		}
	}
	if SchemaFileNotFound.String() != "FileNotFound" || SchemaURL.String() != "Url" {
		t.Error("names")
	}
}

// What the value at a path is, through Kind and ReadKind, from the stored
// form, with the status ReadLine gives. Same fixture in every runner.
func TestKindReadsSayWhatIsThere(t *testing.T) {
	defer testID(t, "ddrn4")
	text := "name: demo\nquoted: \"\"\ntags: [a, b]\none: [80]\nnone: []\nlist:\n\t- x\n\t- y\nnotes:\n\t~~~sql\n\tselect 1\n\t~~~\nblank:\nsite: a\n\tport: 1\nsite: b\nsrv:\n\thost: h\nlog: [x] y\n\tlevel: 1\n"
	doc := Parse(text)
	if k := doc.ReadKind("name"); k.Value != KindScalar || k.Status != Good || k.Line != 1 {
		t.Errorf("ReadKind(name) = %v %v %d", k.Value, k.Status, k.Line)
	}
	// `[80]` and `[]` are arrays though a scalar read takes them, and a
	// section header or a line kept for its value is empty.
	for _, c := range []struct {
		path string
		want ValueKind
	}{
		{"quoted", KindScalar},
		{"tags", KindArray},
		{"one", KindArray},
		{"none", KindArray},
		{"list", KindArray},
		{"notes", KindRaw},
		{"blank", KindEmpty},
		{"srv", KindEmpty},
		{"srv.host", KindScalar},
		{"site(0)", KindScalar},
		{"site(0).port", KindScalar},
		{"log", KindEmpty},
		{"log.level", KindScalar},
	} {
		if k := doc.ReadKind(c.path); k.Value != c.want || k.Status != Good {
			t.Errorf("ReadKind(%q) = %v %v", c.path, k.Value, k.Status)
		}
		if k := doc.Kind(c.path); k != c.want {
			t.Errorf("Kind(%q) = %v", c.path, k)
		}
	}
	if k := doc.ReadKind("notes"); k.Line != 9 {
		t.Errorf("ReadKind(notes) line %d", k.Line)
	}
	for _, c := range []struct {
		path string
		want Status
	}{
		{"site", Multiple},
		{"site(*)", Multiple},
		{"site(*).port", Multiple},
		{"*", Multiple},
		{"nope", NotFound},
		{"site(1).port", NotFound},
		{"site(2)", NotFound},
		{"site[0].port", BadPath},
		{"site(.port", BadPath},
		{"site..port", BadPath},
		{"", BadPath},
		{"user name", BadPath},
		{"site.port: 1", BadPath},
		{"h:p", BadPath},
	} {
		if k := doc.ReadKind(c.path); k.Value != KindEmpty || k.Status != c.want || k.Line != 0 {
			t.Errorf("ReadKind(%q) = %v %v %d", c.path, k.Value, k.Status, k.Line)
		}
		if k := doc.Kind(c.path); k != KindEmpty {
			t.Errorf("Kind(%q) = %v", c.path, k)
		}
	}
	names := []string{KindEmpty.String(), KindScalar.String(), KindArray.String(), KindRaw.String()}
	if !reflect.DeepEqual(names, []string{"Empty", "Scalar", "Array", "Raw"}) {
		t.Errorf("names %q", names)
	}
	if doc.ToCanonical() != Parse(text).ToCanonical() {
		t.Errorf("a kind read changed the document")
	}
	// A node a setter built has the kind its setter wrote, and no line.
	for _, st := range []SetStatus{
		doc.SetInt("built", 1),
		doc.SetIntArray("arr", []int64{1}),
		doc.SetRaw("body", "x", ""),
		doc.SetComment("note", "# c"),
		doc.SetInt("blank", 2),
	} {
		if st != SetOk {
			t.Fatalf("setter: %v", st)
		}
	}
	for _, c := range []struct {
		path string
		want ValueKind
	}{
		{"built", KindScalar},
		{"arr", KindArray},
		{"body", KindRaw},
		{"note", KindEmpty},
		{"blank", KindScalar},
	} {
		if k := doc.ReadKind(c.path); k.Value != c.want || k.Status != Good {
			t.Errorf("ReadKind(%q) after setters = %v %v", c.path, k.Value, k.Status)
		}
	}
	if k := doc.ReadKind("built"); k.Line != 0 {
		t.Errorf("ReadKind(built) line %d", k.Line)
	}
}

// The CLI's stderr line comes from FormatDiagnostic, and String is the same.
// Same fixture in every runner; the prose is each binding's own.
func TestFormatDiagnosticIsTheCLILine(t *testing.T) {
	defer testID(t, "ddyeg")
	doc := Parse("a: 1\nb: [x\n")
	d := doc.Diagnostics()[0]
	if got := FormatDiagnostic(d); got != "line 2: Error: E019 "+d.Message || d.Message == "" {
		t.Errorf("FormatDiagnostic = %q", got)
	}
	if d.String() != FormatDiagnostic(d) || fmt.Sprint(d) != FormatDiagnostic(d) {
		t.Errorf("String = %q", d.String())
	}
	for _, c := range []struct {
		d    Diagnostic
		want string
	}{
		{Diagnostic{Line: 4, Severity: SeverityHint, Code: "H001"}, "line 4: Hint: H001"},
		{Diagnostic{Line: 1, Severity: SeverityError, Code: "V090", Message: "z"}, "schema line 1: Error: V090 z"},
		{Diagnostic{Line: 3, Severity: SeverityError, Code: "V091", Message: "x y"}, "schema line 3: Error: V091 x y"},
		{Diagnostic{Line: 2, Severity: SeverityError, Code: "V092", Message: "z"}, "schema line 2: Error: V092 z"},
		{Diagnostic{Line: 6, Severity: SeverityError, Code: "V093", Message: "z"}, "schema line 6: Error: V093 z"},
		{Diagnostic{Line: 8, Severity: SeverityError, Code: "V094", Message: "z"}, "schema line 8: Error: V094 z"},
		{Diagnostic{Line: 7, Severity: SeverityError, Code: "V095", Message: "z"}, "schema line 7: Error: V095 z"},
		{Diagnostic{Line: 0, Severity: SeverityError, Code: "V096", Message: "z"}, "line 0: Error: V096 z"},
		{Diagnostic{Line: 0, Severity: SeverityError, Code: "V097", Message: "z"}, "line 0: Error: V097 z"},
		{Diagnostic{Line: 0, Severity: SeverityError, Code: "V099", Message: "z"}, "line 0: Error: V099 z"},
		{Diagnostic{Line: 5, Severity: SeverityError, Code: "V001", Message: "z"}, "line 5: Error: V001 z"},
	} {
		if got := FormatDiagnostic(c.d); got != c.want {
			t.Errorf("FormatDiagnostic = %q, want %q", got, c.want)
		}
	}
	if SeverityError.String() != "Error" || SeverityHint.String() != "Hint" {
		t.Errorf("severity names")
	}
}

// The text SetString writes after `k: ` in a fresh document is FormatValue's,
// both refuse the same texts, and it reads back as the text it was handed.
// Over the setter soup, the review's examples and the typed setters' texts.
// Same fixture in every runner.
func TestFormatValueIsTheSettersText(t *testing.T) {
	defer testID(t, "ddyfn")
	inputs := append(soupInputs(), formatValueExtra...)
	for _, s := range inputs {
		doc := New()
		st := doc.SetString("k", s)
		text, ok := FormatValue(s)
		if st != SetOk {
			if ok {
				t.Errorf("SetString refused %q (%v), FormatValue gave %q", s, st, text)
			}
			continue
		}
		if !ok {
			t.Errorf("no text for %q, which SetString took", s)
			continue
		}
		if got := doc.ToCanonical(); got != withStamp("k: "+text+"\n") {
			t.Errorf("%q: canonical %q, FormatValue %q", s, got, text)
		}
		if back := Parse("k: " + text + "\n").ReadString("k").Value; back != s {
			t.Errorf("%q read back as %q", s, back)
		}
	}
	// Bare where QuoteSegment quotes them.
	for _, s := range []string{"2020", "@null", "1,200", "a.b", "-x"} {
		if v, ok := FormatValue(s); !ok || v != s || QuoteSegment(s) == s {
			t.Errorf("%q: FormatValue %q, QuoteSegment %q", s, v, QuoteSegment(s))
		}
	}
	if v, _ := FormatValue("He said \"hi\", it's"); v != "\"He said ◉DOUBLE_QUOTE◉hi◉DOUBLE_QUOTE◉, it's\"" {
		t.Errorf("both quotes: %q", v)
	}
	if v, _ := FormatValue("`#FF8800`"); v != "\"`#FF8800`\"" {
		t.Errorf("backticks: %q", v)
	}
	// The typed setters write their value's text the way SetString would.
	one := func(set func(d *Document) SetStatus) string {
		d := New()
		if st := set(d); st != SetOk {
			t.Errorf("typed setter refused: %v", st)
		}
		return d.ToCanonical()
	}
	want := func(s string) string {
		v, _ := FormatValue(s)
		return withStamp("k: " + v + "\n")
	}
	dt, _ := ParseDateTime("2026-07-12T14:30")
	for _, c := range [][2]string{
		{one(func(d *Document) SetStatus { return d.SetInt("k", -2020) }), want("-2020")},
		{one(func(d *Document) SetStatus { return d.SetFloat("k", 0.1) }), want(FormatFloat(0.1))},
		{one(func(d *Document) SetStatus { return d.SetBool("k", true) }), want("true")},
		{one(func(d *Document) SetStatus { return d.SetDateTime("k", dt) }), want(dt.String())},
		{want(dt.String()), "k: \"2026-07-12T14:30\"\n## SHCL format 3.0\n"},
	} {
		if c[0] != c[1] {
			t.Errorf("typed setter wrote %q, want %q", c[0], c[1])
		}
	}
}

// spec.md: "name(" + QuoteSegment(value) + ")" picks the instance holding that
// value, numbers included, where site(0) is the first instance. Over the
// spec's examples and the setter soup, each value written with FormatValue
// under one name (2026101514324720). Same fixture in every runner.
func TestQuoteSegmentSelectsAHeldValue(t *testing.T) {
	defer testID(t, "de18n")
	values := append([]string{"first", "0", "2020", "@null", "a.b", "1,200", "-x", "a b", "x)", "(y", "a=b", "*", "true", "1.5", "2026-07-12"}, soupInputs()...)
	var text strings.Builder
	var held []string
	seen := map[string]bool{}
	for _, v := range values {
		if seen[v] {
			continue
		}
		seen[v] = true
		if f, ok := FormatValue(v); ok {
			text.WriteString("site: " + f + "\n")
			held = append(held, v)
		}
	}
	doc := Parse(text.String())
	if got := doc.Count("site"); got != len(held) {
		t.Fatalf("site count %d, want %d:\n%s", got, len(held), text.String())
	}
	if r := doc.ReadString("site(0)"); r.Value != "first" {
		t.Fatalf("site(0) read %q, want the first instance", r.Value)
	}
	for _, v := range held {
		path := "site(" + QuoteSegment(v) + ")"
		if got := doc.Count(path); got != 1 {
			t.Errorf("%q as %q: count %d, want 1", v, path, got)
		}
		if r := doc.ReadString(path); r.Value != v || r.Status != Good {
			t.Errorf("%q as %q: read %q %v", v, path, r.Value, r.Status)
		}
	}
}

// formatValueExtra is what the FormatValue fixture adds to the setter soup:
// the review's examples, thousands numbers, and the typed setters' texts.
var formatValueExtra = []string{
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
	"x\u200by",
}

// The text SetStringArray writes after `k: ` in a fresh document is
// FormatArray's, both refuse the same texts, and it reads back as the texts it
// was handed. Each text of the FormatValue fixture alone and after another
// element, all of them at once, and none; an element is FormatValue's text
// but for a thousands number, which brackets quote; and the typed array
// setters' texts. Same fixture in every runner.
func TestFormatArrayIsTheSettersText(t *testing.T) {
	defer testID(t, "ddykw")
	texts := append(soupInputs(), formatValueExtra...)
	var arrays [][]string
	for _, s := range texts {
		arrays = append(arrays, []string{s})
	}
	for _, s := range texts {
		arrays = append(arrays, []string{"x", s})
	}
	arrays = append(arrays, formatValueExtra, []string{})
	for _, a := range arrays {
		doc := New()
		st := doc.SetStringArray("k", a)
		text, ok := FormatArray(a)
		if st != SetOk {
			if ok {
				t.Errorf("SetStringArray refused %q (%v), FormatArray gave %q", a, st, text)
			}
			continue
		}
		if !ok {
			t.Errorf("no text for %q, which SetStringArray took", a)
			continue
		}
		if got := doc.ToCanonical(); got != withStamp("k: "+text+"\n") {
			t.Errorf("%q: canonical %q, FormatArray %q", a, got, text)
		}
		back := Parse("k: " + text + "\n").ReadStringArray("k").Value
		same := len(back) == len(a)
		for i := 0; same && i < len(a); i++ {
			same = back[i] == a[i]
		}
		if !same {
			t.Errorf("%q read back as %q", a, back)
		}
	}
	// One element is FormatValue's text in brackets, but for a thousands
	// number.
	thousands := map[string]bool{"1,200": true, "$1,200": true, "1,200.50": true, "-1,200": true, "80,443": true}
	for _, s := range texts {
		el, ok1 := FormatArray([]string{s})
		one, ok2 := FormatValue(s)
		if !ok1 || !ok2 {
			continue
		}
		if thousands[s] {
			if one != s || el != "[\""+s+"\"]" {
				t.Errorf("thousands %q: FormatValue %q, FormatArray %q", s, one, el)
			}
		} else if el != "["+one+"]" {
			t.Errorf("%q: FormatValue %q, FormatArray %q", s, one, el)
		}
	}
	for _, c := range []struct {
		in   []string
		want string
	}{
		{[]string{}, "[]"},
		{[]string{"80"}, "[80]"},
		{[]string{"80", "a b", "1,200", "@null"}, "[80, \"a b\", \"1,200\", @null]"},
	} {
		if v, ok := FormatArray(c.in); !ok || v != c.want {
			t.Errorf("%q: FormatArray %q, want %q", c.in, v, c.want)
		}
	}
	// The typed array setters write their values' texts the way
	// SetStringArray would.
	one := func(set func(d *Document) SetStatus) string {
		d := New()
		if st := set(d); st != SetOk {
			t.Errorf("typed array setter refused: %v", st)
		}
		return d.ToCanonical()
	}
	want := func(s ...string) string {
		v, _ := FormatArray(s)
		return withStamp("k: " + v + "\n")
	}
	dt, _ := ParseDateTime("2026-07-12T14:30")
	for _, c := range [][2]string{
		{one(func(d *Document) SetStatus { return d.SetIntArray("k", []int64{-2020, 80}) }), want("-2020", "80")},
		{one(func(d *Document) SetStatus { return d.SetFloatArray("k", []float64{0.1}) }), want(FormatFloat(0.1))},
		{one(func(d *Document) SetStatus { return d.SetBoolArray("k", []bool{true, false}) }), want("true", "false")},
		{one(func(d *Document) SetStatus { return d.SetDateTimeArray("k", []DateTime{dt}) }), want(dt.String())},
		{want(dt.String()), "k: [\"2026-07-12T14:30\"]\n## SHCL format 3.0\n"},
	} {
		if c[0] != c[1] {
			t.Errorf("typed array setter wrote %q, want %q", c[0], c[1])
		}
	}
}

// A save over the file a load read refuses when another program changed it
// since, writes nothing, and writes with Force. A save over a file the document
// never read, a Parse's included, is refused the same way, and nothing at the
// path is written (2026102910482342, 2026110613470307, 2026110907535001). Same
// fixture in every runner.
func TestASaveOverAFileChangedSinceTheLoadIsRefused(t *testing.T) {
	defer testID(t, "dekk8")
	dir := t.TempDir()
	at := func(name string) string { return filepath.Join(dir, name) }
	write := func(p, s string) {
		t.Helper()
		if err := os.WriteFile(p, []byte(s), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	has := func(p, want string) {
		t.Helper()
		if got, err := os.ReadFile(p); err != nil || string(got) != want {
			t.Errorf("%s holds %q (%v), want %q", p, got, err, want)
		}
	}
	changed := func(what string, err error, p string) {
		t.Helper()
		var c *SaveChanged
		if !errors.As(err, &c) || c.Path != p {
			t.Errorf("%s: got %v, want *SaveChanged for %s", what, err, p)
		}
	}
	ok := func(what string, err error) {
		t.Helper()
		if err != nil {
			t.Errorf("%s: %v", what, err)
		}
	}
	f := at("f.shcl")
	write(f, "a: 1\n")
	doc, _ := LoadFile(f)
	doc.SetInt("a", 2)
	write(f, "a: 9\n")
	changed("save", doc.SaveFile(f), f)
	changed("lossy save", doc.SaveFileLossy(f), f)
	has(f, "a: 9\n")
	if err := doc.SaveFile(f); err == nil || err.Error() != f+": refusing to save: what's there isn't what this document read or wrote; nothing written, and force writes over it" {
		t.Errorf("message: %v", err)
	}
	if k, err := doc.SaveFileWith(f, SaveOptions{Force: true}); err != nil || k {
		t.Errorf("forced save: kept %v, err %v", k, err)
	}
	has(f, "a: 2\n## SHCL format 3.0\n")
	// The next save is checked against what that one wrote.
	doc.SetInt("a", 3)
	ok("save after own save", doc.SaveFile(f))
	has(f, "a: 3\n## SHCL format 3.0\n")
	// The same bytes written again are no change.
	write(f, "a: 3\n## SHCL format 3.0\n")
	ok("save over the same bytes", doc.SaveFile(f))

	// The line-keeping save, and a link to the file, are checked too.
	write(f, "a: 1 # one\n")
	kept, _, err := LoadFileKeepLines(f, Standard)
	if err != nil {
		t.Fatal(err)
	}
	kept.SetInt("a", 2)
	write(f, "a: 9 # nine\n")
	_, err = kept.SaveFileKeepLines(f)
	changed("keep save", err, f)
	if runtime.GOOS != "windows" {
		link := at("link.shcl")
		if err := os.Symlink(f, link); err != nil {
			t.Fatal(err)
		}
		_, err = kept.SaveFileKeepLines(link)
		changed("keep save through a link", err, link)
	}
	has(f, "a: 9 # nine\n")
	if k, err := kept.SaveFileWith(f, SaveOptions{KeepLines: true, Force: true}); err != nil || !k {
		t.Errorf("forced keep save: kept %v, err %v", k, err)
	}
	has(f, "a: 2 # one\n## SHCL format 3.0\n")

	// Nothing at the path is no bytes to lose, so a file gone since the load
	// is written back, and a save-as to a new name is written, as an editor
	// writes them (2026110907535001). A file made where none was is a change.
	gone, _ := LoadFile(f)
	gone.SetInt("a", 4)
	if err := os.Remove(f); err != nil {
		t.Fatal(err)
	}
	ok("save over a removed file", gone.SaveFile(f))
	has(f, "a: 4  # one\n## SHCL format 3.0\n")
	renamed := at("renamed.shcl")
	ok("save to a new name", gone.SaveFile(renamed))
	has(renamed, "a: 4  # one\n## SHCL format 3.0\n")
	n := at("new.shcl")
	fresh, st := LoadFile(n)
	if st != FileNotFound {
		t.Errorf("status %v, want NotFound", st)
	}
	fresh.SetInt("a", 1)
	write(n, "b: 2\n")
	changed("save over a file made since", fresh.SaveFile(n), n)
	has(n, "b: 2\n")
	if err := os.Remove(n); err != nil {
		t.Fatal(err)
	}
	ok("save where nothing is again", fresh.SaveFile(n))
	has(n, "a: 1\n## SHCL format 3.0\n")

	// A file the document never read is checked too: a save-as over it is
	// refused, and force writes it. The load's file still is.
	other := at("other.shcl")
	write(other, "z: 0\n")
	changed("save over a file never read", gone.SaveFile(other), other)
	has(other, "z: 0\n")
	force := SaveOptions{Force: true}
	_, err = gone.SaveFileWith(other, force)
	ok("forced save over a file never read", err)
	ok("save over what it wrote", gone.SaveFile(other))
	write(f, "a: 8\n")
	changed("save over the load's file after one elsewhere", gone.SaveFile(f), f)
	has(f, "a: 8\n")
	// A parse read no file, so it writes only where nothing is, or over what
	// it wrote itself.
	parsed := Parse("a: 5\n")
	changed("save of a parse", parsed.SaveFile(other), other)
	_, err = parsed.SaveFileWith(other, force)
	ok("forced save of a parse", err)
	has(other, "a: 5\n## SHCL format 3.0\n")
	if err := os.Remove(f); err != nil {
		t.Fatal(err)
	}
	ok("save of a parse where nothing is", parsed.SaveFile(f))
	ok("save of a parse over what it wrote", parsed.SaveFile(f))
	has(f, "a: 5\n## SHCL format 3.0\n")
}

// One file gives one answer however its path is spelled: bare, `./`,
// absolute, through a link, in a folder made after the load, through `..`
// under a folder made after it, or by another hard link. The check reads the
// bytes at the save path, so a file the document never read, such as the same
// name from another working folder, is refused too. A FIFO swapped in gets the
// write's own refusal rather than a wait, and a file the check can't read is a
// change. Nothing at the path is no change, so a file gone since the load is
// written back (2026110312163201, 2026110312163202, 2026110613470307,
// 2026110907535001). Same fixture in every runner.
func TestAChangedCheckKnowsItsFileByAnySpelling(t *testing.T) {
	defer testID(t, "detpq")
	dir := t.TempDir()
	back, err := os.Getwd()
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Chdir(dir); err != nil {
		t.Fatal(err)
	}
	defer func() { _ = os.Chdir(back) }()
	abs := func(name string) string { return filepath.Join(dir, name) }
	write := func(p, s string) {
		t.Helper()
		if err := os.WriteFile(p, []byte(s), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	has := func(p, want string) {
		t.Helper()
		if got, err := os.ReadFile(p); err != nil || string(got) != want {
			t.Errorf("%s holds %q (%v), want %q", p, got, err, want)
		}
	}
	changed := func(what string, err error, p string) {
		t.Helper()
		var c *SaveChanged
		if !errors.As(err, &c) || c.Path != p {
			t.Errorf("%s: got %v, want *SaveChanged for %s", what, err, p)
		}
	}
	if err := os.Mkdir("sub", 0o755); err != nil {
		t.Fatal(err)
	}

	// A bare name, gone since the load, is written back, since nothing there
	// is no bytes to lose (2026110907535001).
	write("i.shcl", "a: 1\n")
	gone, _ := LoadFile("i.shcl")
	_ = os.Remove("i.shcl")
	if err := gone.SaveFile("./i.shcl"); err != nil {
		t.Errorf("bare, gone: %v", err)
	}
	has("i.shcl", "a: 1\n## SHCL format 3.0\n")

	// A bare name made where the load found nothing, by any spelling.
	fresh, st := LoadFile("h.shcl")
	if st != FileNotFound {
		t.Errorf("bare, new: status %v", st)
	}
	fresh.SetInt("a", 1)
	write("h.shcl", "b: 2\n")
	changed("bare, new", fresh.SaveFile("h.shcl"), "h.shcl")
	changed("dot, new", fresh.SaveFile("./h.shcl"), "./h.shcl")
	changed("absolute, new", fresh.SaveFile(abs("h.shcl")), abs("h.shcl"))
	has("h.shcl", "b: 2\n")

	// Relative at the load, absolute at the save, and the other way round.
	write("sub/l.shcl", "a: 1\n")
	rel, _ := LoadFile("sub/l.shcl")
	full, _ := LoadFile(abs("sub/l.shcl"))
	write("sub/l.shcl", "a: 9\n")
	changed("relative then absolute", rel.SaveFile(abs("sub/l.shcl")), abs("sub/l.shcl"))
	changed("absolute then relative", full.SaveFile("sub/l.shcl"), "sub/l.shcl")
	has("sub/l.shcl", "a: 9\n")

	// A folder made after the load.
	later, _ := LoadFile("new/n.shcl")
	if err := os.Mkdir("new", 0o755); err != nil {
		t.Fatal(err)
	}
	write("new/n.shcl", "b: 2\n")
	changed("new folder", later.SaveFile(abs("new/n.shcl")), abs("new/n.shcl"))
	has("new/n.shcl", "b: 2\n")

	// Through a link to the folder, with nothing there at the load.
	if runtime.GOOS != "windows" {
		if err := os.Symlink("sub", "ln"); err != nil {
			t.Fatal(err)
		}
		linked, _ := LoadFile("ln/k.shcl")
		write("sub/k.shcl", "b: 2\n")
		changed("link", linked.SaveFile("sub/k.shcl"), "sub/k.shcl")
		has("sub/k.shcl", "b: 2\n")
	}

	// The same name from another working folder is another file, one the
	// document never read, so a save over it is refused.
	write("m.shcl", "a: 1\n")
	moved, _ := LoadFile("m.shcl")
	if err := os.Chdir("sub"); err != nil {
		t.Fatal(err)
	}
	write("m.shcl", "z: 0\n")
	if err := moved.SaveFile("m.shcl"); !errors.As(err, new(*SaveChanged)) {
		t.Errorf("another folder: %v, want *SaveChanged", err)
	}
	has("m.shcl", "z: 0\n")
	if err := os.Chdir(dir); err != nil {
		t.Fatal(err)
	}

	// `.` and a doubled separator under a folder made after the load name no
	// other file (2026110314240418, on Windows too since 2026110408432594).
	for _, c := range []struct{ dir, load, save string }{
		{"dn", "dn/./d.shcl", "dn/d.shcl"},
		{"dd", "dd//d.shcl", abs("dd/d.shcl")},
	} {
		odd, _ := LoadFile(c.load)
		if err := os.Mkdir(c.dir, 0o755); err != nil {
			t.Fatal(err)
		}
		write(c.dir+"/d.shcl", "b: 2\n")
		if err := odd.SaveFile(c.save); !errors.As(err, new(*SaveChanged)) {
			t.Errorf("%s then %s: %v, want *SaveChanged", c.load, c.save, err)
		}
		has(c.dir+"/d.shcl", "b: 2\n")
	}
	if runtime.GOOS == "windows" {
		return
	}
	// A missing folder named with `..` is refused, as the kernel refuses it,
	// rather than canceled as text. Windows cancels it itself.
	through, _ := LoadFile("q2.shcl")
	if err := through.SaveFile("nodir/../q.shcl"); err == nil {
		t.Error("missing folder: saved")
	}
	if _, err := os.Lstat("q.shcl"); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("missing folder: q.shcl is there (%v)", err)
	}
	// Loaded through it while it's missing, saved through it once another
	// program made the folder and the file.
	upThrough, st := LoadFile("nodir/../q.shcl")
	if st != FileNotFound {
		t.Errorf("up through: status %v", st)
	}
	if err := os.Mkdir("nodir", 0o755); err != nil {
		t.Fatal(err)
	}
	write("q.shcl", "b: 2\n")
	if err := upThrough.SaveFile("nodir/../q.shcl"); !errors.As(err, new(*SaveChanged)) {
		t.Errorf("up through: %v, want *SaveChanged", err)
	}
	has("q.shcl", "b: 2\n")
	// 2 hard links are 2 paths to one set of bytes.
	write("h1.shcl", "a: 1\n")
	if err := os.Link("h1.shcl", "h2.shcl"); err != nil {
		t.Fatal(err)
	}
	hard, _ := LoadFile("h1.shcl")
	write("h2.shcl", "a: 9\n")
	if err := hard.SaveFile("h1.shcl"); !errors.As(err, new(*SaveChanged)) {
		t.Errorf("hard link: %v, want *SaveChanged", err)
	}
	has("h1.shcl", "a: 9\n")
	// A FIFO swapped in is refused as the write refuses it, with no wait.
	write("f.shcl", "a: 1\n")
	fifo, _ := LoadFile("./f.shcl")
	_ = os.Remove("f.shcl")
	if err := exec.Command("mkfifo", "f.shcl").Run(); err != nil {
		t.Fatal(err)
	}
	var we *WriteError
	if err := fifo.SaveFile("./f.shcl"); !errors.As(err, &we) || we.Status != WriteNotRegular {
		t.Errorf("fifo: got %v, want WriteNotRegular", err)
	}

	// A file the check can't read, since another program wrote it and took
	// the read bit off, is a change. Root reads it anyway, so it's only asked
	// where the read fails.
	write("p.shcl", "a: 1\n")
	shut, _ := LoadFile("./p.shcl")
	write("p.shcl", "a: 9\n")
	if err := os.Chmod("p.shcl", 0o200); err != nil {
		t.Fatal(err)
	}
	if fh, err := os.Open("p.shcl"); err == nil {
		_ = fh.Close()
	} else {
		changed("unreadable", shut.SaveFile("./p.shcl"), "./p.shcl")
	}
	if err := os.Chmod("p.shcl", 0o600); err != nil {
		t.Fatal(err)
	}
	has("p.shcl", "a: 9\n")
}

// A create-only save refuses a file that's there, and only one of several
// saves at once makes it. A new file takes the mode asked for, whatever the
// umask, and one already there keeps its own (2026102910482343). Same fixture
// in every runner.
func TestACreateOnlySaveRefusesAFileAlreadyThere(t *testing.T) {
	defer testID(t, "dekmf")
	dir := t.TempDir()
	at := func(name string) string { return filepath.Join(dir, name) }
	has := func(p, want string) {
		t.Helper()
		if got, err := os.ReadFile(p); err != nil || string(got) != want {
			t.Errorf("%s holds %q (%v), want %q", p, got, err, want)
		}
	}
	exists := func(what string, err error, p string) {
		t.Helper()
		var e *SaveExists
		if !errors.As(err, &e) || e.Path != p {
			t.Errorf("%s: got %v, want *SaveExists for %s", what, err, p)
		}
	}
	create := SaveOptions{Create: true}
	f := at("f.shcl")
	doc := Parse("a: 1\n")
	if k, err := doc.SaveFileWith(f, create); err != nil || k {
		t.Errorf("create: kept %v, err %v", k, err)
	}
	has(f, "a: 1\n## SHCL format 3.0\n")
	doc.SetInt("a", 2)
	_, err := doc.SaveFileWith(f, create)
	exists("create over a file", err, f)
	if err == nil || err.Error() != f+": refusing to save: a file is already there, but create asks for a new one; nothing written" {
		t.Errorf("message: %v", err)
	}
	// Force is the changed check's override, not this one's.
	_, err = doc.SaveFileWith(f, SaveOptions{Create: true, Force: true})
	exists("forced create", err, f)
	has(f, "a: 1\n## SHCL format 3.0\n")

	// A load that found nothing, and another program made the file since.
	n := at("n.shcl")
	fresh, _ := LoadFile(n)
	fresh.SetInt("a", 1)
	if err := os.WriteFile(n, []byte("b: 2\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	_, err = fresh.SaveFileWith(n, create)
	exists("made since the load", err, n)
	has(n, "b: 2\n")
	// Windows makes a link only with developer mode or the right to, so the
	// link rows skip there without it (2026110408432594).
	link := at("link.shcl")
	if err := os.Symlink(n, link); err != nil && runtime.GOOS != "windows" {
		t.Fatal(err)
	} else if err != nil {
		t.Logf("link rows skipped: %v", err)
	} else {
		_, err = fresh.SaveFileWith(link, create)
		exists("create through a link", err, link)
		// A link to nowhere is something at the path, so where it points
		// isn't made (2026110312163207).
		dangling, nowhere := at("dangling.shcl"), at("nowhere.shcl")
		if err := os.Symlink(nowhere, dangling); err != nil {
			t.Fatal(err)
		}
		_, err = fresh.SaveFileWith(dangling, create)
		exists("create through a link to nowhere", err, dangling)
		if _, err := os.Lstat(nowhere); err == nil {
			t.Errorf("a refused create made %s", nowhere)
		}
	}

	// Several saves at once: one makes the file and the rest are told it's there.
	race := at("race.shcl")
	var start, done sync.WaitGroup
	start.Add(1)
	errs := make([]error, 8)
	for i := range errs {
		done.Add(1)
		go func(i int) {
			defer done.Done()
			d := Parse(fmt.Sprintf("n: %d\n", i))
			start.Wait()
			_, errs[i] = d.SaveFileWith(race, create)
		}(i)
	}
	start.Done()
	done.Wait()
	made := 0
	for _, err := range errs {
		if err == nil {
			made++
		} else {
			exists("racing create", err, race)
		}
	}
	if made != 1 {
		t.Errorf("%d racing creates made the file, want 1", made)
	}

	if runtime.GOOS != "windows" {
		mode := func(p string) os.FileMode {
			fi, err := os.Stat(p)
			if err != nil {
				t.Fatal(err)
			}
			return fi.Mode() & (os.ModePerm | os.ModeSetuid | os.ModeSetgid | os.ModeSticky)
		}
		for i, want := range []os.FileMode{0o600, 0o604, 0o666} {
			p := at(fmt.Sprintf("m%d.shcl", i))
			if _, err := doc.SaveFileWith(p, SaveOptions{Create: true, Mode: want}); err != nil {
				t.Fatal(err)
			}
			if got := mode(p); got != want {
				t.Errorf("%s: mode %o, want %o", p, got, want)
			}
		}
		// Only the permission bits; a plain save takes them too.
		p := at("m4.shcl")
		if _, err := doc.SaveFileWith(p, SaveOptions{Mode: 0o640 | os.ModeSetuid}); err != nil {
			t.Fatal(err)
		}
		if got := mode(p); got != 0o640 {
			t.Errorf("only the permission bits: mode %o, want 640", got)
		}
		// A file already there keeps its own.
		if err := os.Chmod(p, 0o644); err != nil {
			t.Fatal(err)
		}
		if _, err := doc.SaveFileWith(p, SaveOptions{Mode: 0o600}); err != nil {
			t.Fatal(err)
		}
		if got := mode(p); got != 0o644 {
			t.Errorf("a file already there: mode %o, want 644", got)
		}
	}
}

// A create-only save that loses the race to make its file, at each place the loser can meet the winner's file: another save makes it right after this one's create check, so this one meets it at the changed check, or with force at the write's own check. Every row is Exists, with the winner's file left as it was (2026113010332686). Same rows in every runner.
func TestACreateOnlySaveThatLosesTheRaceIsToldTheFileIsThere(t *testing.T) {
	defer testID(t, "dg0qs")
	defer func() { afterCreateCheck = func(string) {} }()
	dir := t.TempDir()
	at := func(name string) string { return filepath.Join(dir, name) }
	has := func(what, p, want string) {
		t.Helper()
		if got, err := os.ReadFile(p); err != nil || string(got) != want {
			t.Errorf("%s: %s holds %q (%v), want %q", what, p, got, err, want)
		}
	}
	exists := func(what string, err error, p string) {
		t.Helper()
		var e *SaveExists
		if !errors.As(err, &e) || e.Path != p {
			t.Errorf("%s: got %v, want *SaveExists for %s", what, err, p)
		}
	}
	plant := func(text string) {
		afterCreateCheck = func(p string) {
			if err := os.WriteFile(p, []byte(text), 0o644); err != nil {
				t.Fatal(err)
			}
		}
	}
	create := SaveOptions{Create: true}

	// Bytes this document never saw: the changed check is where it meets them.
	for _, row := range []struct {
		name string
		opts SaveOptions
	}{
		{"plain.shcl", create},
		{"forced.shcl", SaveOptions{Create: true, Force: true}},
		{"kept.shcl", SaveOptions{Create: true, KeepLines: true, Lossy: true}},
	} {
		p := at(row.name)
		doc, err := ParseKeepLines("a: 1\n", Standard)
		if err != nil {
			t.Fatal(err)
		}
		plant("b: 2\n")
		_, err = doc.SaveFileWith(p, row.opts)
		exists(row.name, err, p)
		has(row.name, p, "b: 2\n")
	}

	// The bytes this document loaded, from a file removed since: the changed check passes, and the write's own check meets them.
	p := at("seen.shcl")
	if err := os.WriteFile(p, []byte("a: 1\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	doc, _ := LoadFile(p)
	if err := os.Remove(p); err != nil {
		t.Fatal(err)
	}
	plant("a: 1\n")
	_, err := doc.SaveFileWith(p, create)
	exists("seen", err, p)
	has("seen", p, "a: 1\n")

	// A link to nowhere is something at the path too.
	if runtime.GOOS != "windows" {
		p := at("dangling.shcl")
		nowhere := at("nowhere.shcl")
		afterCreateCheck = func(p string) {
			if err := os.Symlink(nowhere, p); err != nil {
				t.Fatal(err)
			}
		}
		_, err := Parse("a: 1\n").SaveFileWith(p, create)
		exists("link to nowhere", err, p)
		if _, err := os.Lstat(nowhere); err == nil {
			t.Errorf("a refused create made the file a link to nowhere names")
		}
	}

	// The control: with nothing made, the same save writes.
	afterCreateCheck = func(string) {}
	if _, err := Parse("a: 1\n").SaveFileWith(at("alone.shcl"), create); err != nil {
		t.Errorf("alone: %v", err)
	}
}

// A save whose changed check found no file only makes a new one: the file another save makes right after the check stays as it is, and the save is Changed. The write's own look used to take it for one to replace (2026122118092602). Same rows in every runner.
func TestASaveThatFoundNoFileDoesNotReplaceOne(t *testing.T) {
	defer testID(t, "dgyng")
	defer func() { afterCreateCheck = func(string) {} }()
	dir := t.TempDir()
	at := func(name string) string { return filepath.Join(dir, name) }
	has := func(what, p, want string) {
		t.Helper()
		if got, err := os.ReadFile(p); err != nil || string(got) != want {
			t.Errorf("%s: %s holds %q (%v), want %q", what, p, got, err, want)
		}
	}
	changed := func(what string, err error, p string) {
		t.Helper()
		var e *SaveChanged
		if !errors.As(err, &e) || e.Path != p {
			t.Errorf("%s: got %v, want *SaveChanged for %s", what, err, p)
		}
	}
	plant := func(text string) {
		afterCreateCheck = func(p string) {
			if err := os.WriteFile(p, []byte(text), 0o644); err != nil {
				t.Fatal(err)
			}
		}
	}
	for _, row := range []struct {
		name string
		opts SaveOptions
	}{
		{"plain.shcl", SaveOptions{}},
		{"kept.shcl", SaveOptions{KeepLines: true, Lossy: true}},
	} {
		p := at(row.name)
		doc, err := ParseKeepLines("a: 1\n", Standard)
		if err != nil {
			t.Fatal(err)
		}
		plant("b: 2\n")
		_, err = doc.SaveFileWith(p, row.opts)
		changed(row.name, err, p)
		has(row.name, p, "b: 2\n")
	}

	// A file removed since the load and back again, with the bytes it had.
	p := at("back.shcl")
	if err := os.WriteFile(p, []byte("a: 1\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	doc, _ := LoadFile(p)
	if err := os.Remove(p); err != nil {
		t.Fatal(err)
	}
	plant("a: 1\n")
	_, err := doc.SaveFileWith(p, SaveOptions{})
	changed("back", err, p)
	has("back", p, "a: 1\n")

	// Through a link to nowhere, which a plain save makes the file for.
	if runtime.GOOS != "windows" {
		p, to := at("link.shcl"), at("to.shcl")
		if err := os.Symlink(to, p); err != nil {
			t.Fatal(err)
		}
		doc := Parse("a: 1\n")
		plant("b: 2\n")
		_, err := doc.SaveFileWith(p, SaveOptions{})
		changed("link", err, p)
		has("link", to, "b: 2\n")
		afterCreateCheck = func(string) {}
		if err := os.Remove(to); err != nil {
			t.Fatal(err)
		}
		if _, err := doc.SaveFileWith(p, SaveOptions{}); err != nil {
			t.Errorf("link: %v", err)
		}
		has("link", to, "a: 1\n"+StampLine+"\n")
	}

	// The control: with nothing made, the same save writes.
	afterCreateCheck = func(string) {}
	if _, err := Parse("a: 1\n").SaveFileWith(at("alone.shcl"), SaveOptions{}); err != nil {
		t.Errorf("alone: %v", err)
	}
}

// TestASaveCanAddTheInfoBlock: a save adds the info block only when its options
// ask, and the document keeps it, so the next save writes it too. Without, the
// file gets only the stamp. The block's Format line is the stamp, so none goes
// under it (2026111016205705).
func TestASaveCanAddTheInfoBlock(t *testing.T) {
	defer testID(t, "dffwv")
	f := filepath.Join(t.TempDir(), "f.shcl")
	read := func() string {
		b, err := os.ReadFile(f)
		if err != nil {
			t.Fatal(err)
		}
		return string(b)
	}
	save := func(doc *Document, opts SaveOptions, wantKept bool) {
		t.Helper()
		if k, err := doc.SaveFileWith(f, opts); err != nil || k != wantKept {
			t.Fatalf("%+v: %v %v", opts, k, err)
		}
	}
	force := SaveOptions{Force: true}
	banner := SaveOptions{Force: true, Banner: true}
	w := Parse("a: 1\n")
	w.SetBanner(true)
	want := w.ToCanonical()
	if !strings.HasPrefix(want, "a: 1\n") || !strings.HasSuffix(want, GenBanner) || strings.Contains(want, StampHead) {
		t.Fatalf("%q", want)
	}

	// Off, the file gets the stamp and no block.
	doc := Parse("a: 1\n")
	save(doc, force, false)
	if got := read(); got != withStamp("a: 1\n") {
		t.Fatalf("%q", got)
	}
	// On, it ends with the block, and the document keeps it. Asked again,
	// the block already there stays the one block.
	for _, opts := range []SaveOptions{banner, force, banner} {
		save(doc, opts, false)
		if got := read(); got != want {
			t.Fatalf("%+v: %q", opts, got)
		}
	}

	// Keeping lines, the file's own lines stay as they were.
	own := "# note\na:   1\n"
	if err := os.WriteFile(f, []byte(own), 0o644); err != nil {
		t.Fatal(err)
	}
	doc, _, err := LoadFileKeepLines(f, Standard)
	if err != nil {
		t.Fatal(err)
	}
	save(doc, SaveOptions{KeepLines: true, Banner: true}, true)
	got := read()
	if !strings.HasPrefix(got, own) || !strings.HasSuffix(got, GenBanner) || strings.Contains(got, StampHead) {
		t.Fatalf("%q", got)
	}
	again, _, err := LoadFileKeepLines(f, Standard)
	if err != nil || again.ToCanonical() != doc.ToCanonical() {
		t.Fatalf("%v %q", err, again.ToCanonical())
	}

	// A newer format's document is refused first, and gets no block.
	doc = Parse("a: 1\n##    Format   4\n")
	before := doc.ToCanonical()
	var tooNew *SaveTooNew
	if _, err := doc.SaveFileWith(f, banner); !errors.As(err, &tooNew) {
		t.Fatalf("%v", err)
	}
	if doc.ToCanonical() != before {
		t.Fatalf("%q", doc.ToCanonical())
	}
}

// TestANewerFormatDocumentGivesNoText: the line-keeping text call refuses a
// document from a newer format, as its save does, so a program that writes
// the text itself can't write a newer format's lines back by these rules. A
// current one gives its text (2026111708542868).
func TestANewerFormatDocumentGivesNoText(t *testing.T) {
	defer testID(t, "dffw0")
	for _, text := range []string{
		"a: 1\n##    Format   4\n",
		"a: 1\n## SHCL format 3.1\n",
		"a: 1\n## SHCL format 4.0\n",
	} {
		doc, _ := ParseKeepLines(text, Standard)
		if !doc.NewerFormat() {
			t.Fatalf("%q: not newer", text)
		}
		if !refusesText(doc) {
			t.Errorf("%q: the text call gave text", text)
		}
		if st := doc.SetInt("a", 2); st != SetOk {
			t.Fatalf("%q: set %v", text, st)
		}
		if !refusesText(doc) {
			t.Errorf("edited %q: the text call gave text", text)
		}
		// Without the kept text too, where it would give the canonical form.
		if !refusesText(Parse(text)) {
			t.Errorf("parsed %q: the text call gave text", text)
		}
	}
	want := "refusing to save: the document has lines from a newer format than this reader's; nothing written"
	if got := (&SaveTooNew{}).Error(); got != want {
		t.Errorf("message %q", got)
	}
	// A merge takes a newer layer's reading, and the text call with it.
	doc, _ := ParseKeepLines("a: 1\n", Standard)
	doc.Merge(Parse("b: 2\n##    Format   4\n"))
	if !refusesText(doc) {
		t.Errorf("merged: the text call gave text")
	}
	// This format, an older one and none give their text.
	for _, text := range []string{"a: 1\n## SHCL format 3.0\n", "a: 1\n##    Format   3\n", "a: 1\n##    Format   2\n", "a: 1\n"} {
		doc, _ := ParseKeepLines(text, Standard)
		if _, _, err := doc.ToTextKeepLines(); err != nil {
			t.Errorf("%q: %v", text, err)
		}
	}
}

// A document from a newer format reads and edits as usual, and every save of
// it is refused with nothing written, whatever the options, before any other
// check. The same reading as H006 decides, and a merge takes a newer layer's
// (2026102910482344). Same fixture in every runner.
func TestANewerFormatDocumentSavesNowhere(t *testing.T) {
	defer testID(t, "dekvw")
	dir := t.TempDir()
	at := func(name string) string { return filepath.Join(dir, name) }
	tooNew := func(what string, err error, p string) {
		t.Helper()
		var e *SaveTooNew
		if !errors.As(err, &e) || e.Path != p {
			t.Errorf("%s: got %v, want *SaveTooNew for %s", what, err, p)
		}
	}
	newer := "a: 1\n\n##    Format   4\n"
	f := at("f.shcl")
	if err := os.WriteFile(f, []byte(newer), 0o644); err != nil {
		t.Fatal(err)
	}
	doc, _ := LoadFile(f)
	if !doc.NewerFormat() {
		t.Errorf("a load: not newer")
	}
	hint := false
	for _, d := range doc.Diagnostics() {
		hint = hint || d.Code == "H006"
	}
	if !hint {
		t.Errorf("no H006")
	}
	if v, st := doc.GetInt("a"); st != Good || v != 1 {
		t.Errorf("read: %d %v", v, st)
	}
	if st := doc.SetInt("a", 2); st != SetOk {
		t.Errorf("set: %v", st)
	}
	if v, _ := doc.GetInt("a"); v != 2 {
		t.Errorf("read after the set: %d", v)
	}
	err := doc.SaveFile(f)
	tooNew("save", err, f)
	if err == nil || err.Error() != f+": refusing to save: the document has lines from a newer format than this reader's; nothing written" {
		t.Errorf("message: %v", err)
	}
	tooNew("lossy", doc.SaveFileLossy(f), f)
	_, err = doc.SaveFileKeepLines(f)
	tooNew("keep lines", err, f)
	// No option overrides it, and it comes before create's check.
	_, err = doc.SaveFileWith(f, SaveOptions{Lossy: true, KeepLines: true, Force: true, Create: true, Mode: 0o600, Banner: true})
	tooNew("every option", err, f)
	if got, _ := os.ReadFile(f); string(got) != newer {
		t.Errorf("written: %q", got)
	}
	// Anywhere else too, and nothing is made there.
	other := at("other.shcl")
	tooNew("elsewhere", doc.SaveFile(other), other)
	if _, err := os.Lstat(other); err == nil {
		t.Errorf("made %s", other)
	}

	// A parse reads the text the same way.
	parsed := Parse(newer)
	if !parsed.NewerFormat() {
		t.Errorf("a parse: not newer")
	}
	tooNew("parse", parsed.SaveFile(other), other)
	// This format, an older one, none, a damaged line, and one in a raw body
	// save as before.
	for _, text := range []string{
		"a: 1\n##    Format   3\n",
		"a: 1\n##    Format   2\n",
		"a: 1\n",
		"a: 1\n##    Format   4x\n",
		"note:\n\t```\n##    Format   4\n\t```\n",
	} {
		d := Parse(text)
		if d.NewerFormat() {
			t.Errorf("%q: newer", text)
		}
		// A parse never read the file the last pass wrote.
		_ = os.Remove(other)
		if err := d.SaveFile(other); err != nil {
			t.Errorf("%q: %v", text, err)
		}
	}
	// A merged layer's lines are the document's now.
	base := Parse("b: 2\n")
	base.Merge(Parse(newer))
	if !base.NewerFormat() {
		t.Errorf("a merge over a newer layer: not newer")
	}
	tooNew("merged", base.SaveFile(other), other)
	under := Parse(newer)
	under.Merge(Parse("b: 2\n"))
	if !under.NewerFormat() {
		t.Errorf("a merge onto a newer document: not newer")
	}
	// A newer minor of this major is refused the same way, and Upgrade
	// leaves it alone (2026111702033137).
	_ = os.Remove(other)
	for _, text := range []string{
		"a: 1\n## SHCL format 3.1\n",
		"a: 1\n##    Format   3.1\n",
		"## SHCL format 3.0\na: 1\n## SHCL format 3.1-x9\n",
	} {
		d := Parse(text)
		if !d.NewerFormat() {
			t.Errorf("%q: not newer", text)
		}
		tooNew(text, d.SaveFile(other), other)
		if _, err := os.Stat(other); err == nil {
			t.Errorf("%q: a file was made", text)
		}
		for _, fromV2 := range []bool{false, true} {
			if up := Upgrade(text, v2From(fromV2), true); !up.Current || up.Text != text {
				t.Errorf("%q: Upgrade(%v) gave %+v", text, fromV2, up)
			}
		}
	}
}

// TestALoadConvertsFromTheFormatItsMtimeGives: a load that migrates converts
// from the format FindFormat gives the file's text and mtime, with the mtime
// pinned on the file. One whose format reads like this one's but for refused
// lines comes back as typed, and an older one goes through the 2.x migration
// that stands in for its steps (2026111908443663). Same rows in every runner.
func TestALoadConvertsFromTheFormatItsMtimeGives(t *testing.T) {
	defer testID(t, "dfgyd")
	f := filepath.Join(t.TempDir(), "f.shcl")
	const (
		aug6  = 1785974400 // 2026-08-06, to 1.1
		oct10 = 1791590400 // 2026-10-10, to 3.0-a37
		oct20 = 1792454400 // 2026-10-20, to 3.0-9ef
		oct30 = 1793318400 // 2026-10-30, to 3.0-a65
		nov10 = 1794268800 // 2026-11-10, every format
		y2020 = 1577836800 // before any format, so ignored
	)
	quote, brackets := "a: \"q\n", "a: [1, 2]\n"
	cases := []struct {
		text     string
		mtime    int64
		fromV2   bool
		migrated bool
	}{
		{quote, nov10, false, false},
		{quote, oct30, false, false},
		{quote, oct20, false, false},
		{quote, y2020, false, false},
		{quote, aug6, false, true},
		{quote, nov10, true, true},
		{brackets, nov10, false, false},
		{brackets, oct10, false, true},
	}
	for _, c := range cases {
		if err := os.WriteFile(f, []byte(c.text), 0o644); err != nil {
			t.Fatal(err)
		}
		at := time.Unix(c.mtime, 0)
		if err := os.Chtimes(f, at, at); err != nil {
			t.Fatal(err)
		}
		opts := LoadOptions{KeepLines: true, Migrate: true, From: v2From(c.fromV2)}
		doc, _, _ := LoadFileOpts(f, Standard, opts)
		want, lost := c.text, 0
		if c.migrated {
			m := MigrateUnstamped(c.text, v2From(c.fromV2))
			want, lost = m.Text, m.Lost
		}
		got, _, err := doc.ToTextKeepLines()
		if err != nil || got != withStamp(want) || doc.LostCount() != lost {
			t.Errorf("%q at %d, fromV2 %v: gave %q, lost %d, %v; want %q, lost %d", c.text, c.mtime, c.fromV2, got, doc.LostCount(), err, withStamp(want), lost)
		}
		if b, err := os.ReadFile(f); err != nil || string(b) != c.text {
			t.Errorf("%q: the load wrote %q, %v", c.text, b, err)
		}
	}
}

// TestALoadConvertsFromAPinnedDevFormat: a file from a pin of 3.0-1f8 to
// 3.0-a37 is rewritten into the format 3 value syntax on load. A backslash
// outside double quotes was text and stays, an escape in double quotes
// becomes its `◉` name, and a line the pin refused stays as typed. Which
// escapes it read and refused goes by the pin: `\u` from 3.0-b10, and a
// Windows path from 3.0-f8e (2026111912004261). UpgradeDated makes over the
// same text. Same rows in every runner.
func TestALoadConvertsFromAPinnedDevFormat(t *testing.T) {
	defer testID(t, "dfh64")
	f := filepath.Join(t.TempDir(), "f.shcl")
	const (
		sep26 = 1790380800 // 2026-09-26, to 3.0-30d
		oct1  = 1790812800 // 2026-10-01, to 3.0-b10
		oct10 = 1791590400 // 2026-10-10, to 3.0-a37
	)
	text := "a: \"x\\ty\"\n" +
		"b: 'C:\\new'\n" +
		"c: C:\\temp\n" +
		"d: 1, 2\n" +
		"e: \"\\u00e9\"\n" +
		"f:\n" +
		"\t* one\n" +
		"\t* \"t\\\"wo\"\n" +
		"s: p\n" +
		"s[\"p\"].h: 1\n" +
		"\"q\\\"r\": 5\n" +
		"p: \"C:\\temp\"\n" +
		"u: \"\\q\"\n" +
		"o: \"open\n"
	common := "a: \"x\u25c9TAB\u25c9y\"\n" +
		"b: 'C:\\new'\n" +
		"c: C:\\temp\n" +
		"d: [1, 2]\n"
	tail := "f:\n" +
		"\t- one\n" +
		"\t- 't\"wo'\n" +
		"s: p\n" +
		"s(\"p\").h: 1\n" +
		"'q\"r': 5\n"
	// 3.0-30d read `\u` and `\q` as text. 3.0-b10 read `\u00e9` as a
	// character and refused `\q`, and 3.0-a37 refused the path too.
	cases := []struct {
		mtime  int64
		e, end string
	}{
		{sep26, "e: \"\\u00e9\"\n", "p: \"C:\u25c9TAB\u25c9emp\"\nu: \"\\q\"\n"},
		{oct1, "e: \"\u00e9\"\n", "p: \"C:\u25c9TAB\u25c9emp\"\nu: \"\\q\"\n"},
		{oct10, "e: \"\u00e9\"\n", "p: \"C:\\temp\"\nu: \"\\q\"\n"},
	}
	for _, c := range cases {
		if err := os.WriteFile(f, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
		at := time.Unix(c.mtime, 0)
		if err := os.Chtimes(f, at, at); err != nil {
			t.Fatal(err)
		}
		opts := LoadOptions{KeepLines: true, Migrate: true}
		doc, _, err := LoadFileOpts(f, Standard, opts)
		if err != nil {
			t.Fatal(err)
		}
		want := withStamp(common + c.e + tail + c.end + "o: \"open\n")
		got, _, err := doc.ToTextKeepLines()
		if err != nil || got != want || doc.LostCount() != 0 {
			t.Errorf("at %d: gave %q, lost %d, %v; want %q", c.mtime, got, doc.LostCount(), err, want)
		}
		mtime := c.mtime
		up := UpgradeDated(text, &mtime, "", false)
		if up.Current || up.Text != want {
			t.Errorf("upgrade at %d: gave %v, %q; want %q", c.mtime, up.Current, up.Text, want)
		}
	}
}

// A line an old format refused, kept as typed, where these rules open a raw
// block on it and that format didn't, turns the fields after it into a body.
// The upgrade writes nothing and names the line, with from and without, clean
// now or not, and a load with Migrate counts the lines as lost
// (2026112913584407). A head every format read takes its block both ways.
// Same rows in every runner.
func TestUpgradeRefusesARefusedLineThatOpensABlockNow(t *testing.T) {
	defer testID(t, "dfzkx")
	b10 := int64(1790856000) // 2026-10-01 12:00, 3.0-b10
	body := "c: 1\nd: 2\n```\ne: 3\n"
	// text, mtime, from, the lines named, and whether the load loses any.
	rows := []struct {
		text  string
		mtime *int64
		from  string
		lines []int
		lost  bool
	}{
		{"a b: ```\n" + body, &b10, "", []int{1}, true},
		{"'C:\\': ```\nc: 1\nd: 2\n", nil, "2.0", []int{1}, true},
		{"s(p).h: ```\n" + body, &b10, "", []int{1}, true},
		{"s(p).h: ```\n" + body, nil, "2.0", []int{1}, true},
		{"x: 1\nit's: ~~~\nc: 1\n~~~\n", nil, "3.0-b10", []int{2}, true},
		{"a: ```\n" + body, &b10, "", nil, false},
		{"a: ```\n" + body, nil, "2.0", nil, false},
	}
	f := filepath.Join(t.TempDir(), "f.shcl")
	for _, r := range rows {
		up := UpgradeDated(r.text, r.mtime, r.from, false)
		if !reflect.DeepEqual(up.ErrorsLeft, r.lines) && !(len(up.ErrorsLeft) == 0 && len(r.lines) == 0) {
			t.Errorf("%q at %v from %q: ErrorsLeft %v, want %v\n%s", r.text, r.mtime, r.from, up.ErrorsLeft, r.lines, up.Text)
		}
		if len(r.lines) != 0 && (up.Current || up.Text != r.text) {
			t.Errorf("%q from %q: current %v, text %q", r.text, r.from, up.Current, up.Text)
		}
		if err := os.WriteFile(f, []byte(r.text), 0o644); err != nil {
			t.Fatal(err)
		}
		at := int64(1794268800) // 2026-11-10 when none
		if r.mtime != nil {
			at = *r.mtime
		}
		if err := os.Chtimes(f, time.Unix(at, 0), time.Unix(at, 0)); err != nil {
			t.Fatal(err)
		}
		doc, _, _ := LoadFileOpts(f, Standard, LoadOptions{Migrate: true, From: r.from})
		if (doc.LostCount() > 0) != r.lost {
			t.Errorf("load of %q from %q: lost %d", r.text, r.from, doc.LostCount())
		}
	}
}

// 3.0-a37 let a line that doesn't tokenize take a fence after its colon, and
// the pins before it didn't, so a file found to be 3.0-a37 by its mtime
// alone, which may be an older pin's, is refused where the 2 read a block
// apart. Named 3.0-a37 by its stamp or from, it reads by 3.0-a37's rules,
// where a `- ` line was a field line. A clean 1.0 to 2.0 file found by its
// mtime is refused too where these rules open a block 2.x didn't
// (2026112919211598, 2026112919212852). Same rows in every runner.
func TestUpgradeRefusesABlockAnA37Or2xFileReadsApart(t *testing.T) {
	defer testID(t, "dfzmy")
	a37 := int64(1791201600) // 2026-10-05 12:00
	f8e := int64(1790942400) // 2026-10-02 12:00, before 3.0-a37 counts
	v20 := int64(1788264000) // 2026-09-01 12:00
	item := "x:\n\t- k: ```\n\tc: 1\n\td: 2\n"
	field := "a b: ```\nc: 1\nd: 2\n```\ne: 3\n"
	stamp := "##    Format   3.0-a37\n"
	// text, mtime, from, the lines named, and whether the load loses any.
	rows := []struct {
		text  string
		mtime int64
		from  string
		lines []int
		lost  bool
	}{
		{item, a37, "", []int{2}, true},
		{stamp + item, a37, "", []int{3}, true},
		{item, a37, "3.0-a37", []int{2}, true},
		{item, f8e, "", nil, false},
		{field, a37, "", []int{1}, true},
		// A pin's stamp is ignored since 2026120908123388, so only from names 3.0-a37 alone.
		// {stamp + field, a37, "", nil, false},
		{field, a37, "3.0-a37", []int{1}, false},
		{field, a37, "3", []int{1}, true},
		{field, f8e, "", []int{1}, true},
		{"s(p).h: ```\nc: 1\nd: 2\n```\ne: 3\n", v20, "", []int{1}, true},
		{"x: 1\n\"C:\\\": ~~~\nc: 1\n~~~\n", v20, "", []int{2}, true},
		{"a: ```\nc: 1\n```\ne: 3\n", v20, "", nil, false},
	}
	f := filepath.Join(t.TempDir(), "f.shcl")
	for _, r := range rows {
		at := r.mtime
		up := UpgradeDated(r.text, &at, r.from, false)
		if !reflect.DeepEqual(up.ErrorsLeft, r.lines) && !(len(up.ErrorsLeft) == 0 && len(r.lines) == 0) {
			t.Errorf("%q at %d from %q: ErrorsLeft %v, want %v\n%s", r.text, r.mtime, r.from, up.ErrorsLeft, r.lines, up.Text)
		}
		if len(r.lines) != 0 && (up.Current || up.Text != r.text) {
			t.Errorf("%q at %d from %q: current %v, text %q", r.text, r.mtime, r.from, up.Current, up.Text)
		}
		if err := os.WriteFile(f, []byte(r.text), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(f, time.Unix(at, 0), time.Unix(at, 0)); err != nil {
			t.Fatal(err)
		}
		doc, _, _ := LoadFileOpts(f, Standard, LoadOptions{Migrate: true, From: r.from})
		if (doc.LostCount() > 0) != r.lost {
			t.Errorf("load of %q at %d from %q: lost %d", r.text, r.mtime, r.from, doc.LostCount())
		}
	}
}

// A 1.0 to 2.0 file found by its mtime, with no from or Format line, where a scalar has a `*` list of it under the same parent, was one instance then and is 2 once the `*` line is a `- ` item. The upgrade writes nothing and names the scalar's line, and a load with Migrate counts it lost. With from or a Format line the scalar is folded into `[x]` as before. A `- ` line those formats refused is no list of it (2026112914012958). Same rows in every runner.
func TestUpgradeRefusesA2xScalarBesideAStarListOfIt(t *testing.T) {
	defer testID(t, "dfzp2")
	v10 := int64(1784548800) // 2026-07-20 12:00
	v11 := int64(1786363200) // 2026-08-10 12:00
	v20 := int64(1788264000) // 2026-09-01 12:00
	pair := "k: v\nk:\n\t* v\n"
	// text, mtime, from, the lines named, whether the load loses any, and a line the upgrade's text has.
	rows := []struct {
		text  string
		mtime int64
		from  string
		lines []int
		lost  bool
		has   string
	}{
		{pair, v20, "", []int{1}, true, ""},
		{pair, v11, "", []int{1}, true, ""},
		{pair, v10, "", []int{1}, true, ""},
		{"k:\n\t* v\nk: v\n", v20, "", []int{3}, true, ""},
		{"p:\n\tk: v\n\tk:\n\t\t* v\n", v20, "", []int{2}, true, ""},
		{"a: 1\na:\n\t* 1\nb: 2\nb:\n\t* 2\n", v20, "", []int{1, 4}, true, ""},
		{pair, v20, "2.0", nil, false, "k: [v]"},
		// A 2.0 stamp is ignored since 2026120908123388, so only from names 2.0.
		// {"##    Format   2.0\n" + pair, v20, "", nil, false, "k: [v]"},
		{"k: v\nk:\n\t* w\n", v20, "", nil, false, "\t- w"},
		{"k: v\nk:\n\t- v\n", v20, "", nil, false, ""},
	}
	f := filepath.Join(t.TempDir(), "f.shcl")
	for _, r := range rows {
		at := r.mtime
		up := UpgradeDated(r.text, &at, r.from, false)
		if !reflect.DeepEqual(up.ErrorsLeft, r.lines) && !(len(up.ErrorsLeft) == 0 && len(r.lines) == 0) {
			t.Errorf("%q at %d from %q: ErrorsLeft %v, want %v\n%s", r.text, r.mtime, r.from, up.ErrorsLeft, r.lines, up.Text)
		}
		if len(r.lines) != 0 && (up.Current || up.Text != r.text) {
			t.Errorf("%q at %d from %q: current %v, text %q", r.text, r.mtime, r.from, up.Current, up.Text)
		}
		if r.has != "" && !strings.Contains("\n"+up.Text+"\n", "\n"+r.has+"\n") {
			t.Errorf("%q at %d from %q: no line %q in %q", r.text, r.mtime, r.from, r.has, up.Text)
		}
		if err := os.WriteFile(f, []byte(r.text), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(f, time.Unix(at, 0), time.Unix(at, 0)); err != nil {
			t.Fatal(err)
		}
		doc, _, _ := LoadFileOpts(f, Standard, LoadOptions{Migrate: true, From: r.from})
		if (doc.LostCount() > 0) != r.lost {
			t.Errorf("load of %q at %d from %q: lost %d", r.text, r.mtime, r.from, doc.LostCount())
		}
	}
}

// Every format before 3.0-9ef refused a `- ` line and read a `*` item, and read the fields beside either under one parent. Now those fields are E001 and bind nothing, so in a file found to be that old the upgrade writes nothing and names each such field line, as with from, and a load with Migrate counts them lost. A field above the item keeps its value. A `- ` item dated from 3.0-a65 on is left, but 3.0-9ef kept the fields beside it with an E001, so one dated then is named too (2026120118015517), and a `*` one, which those formats refuse, is read by an older format whatever the mtime (2026113008502166). Same rows in every runner.
func TestUpgradeRefusesFieldsBesideAnItemAnOldFormatRead(t *testing.T) {
	defer testID(t, "dg0pa")
	v10 := int64(1784548800)  // 2026-07-20 12:00
	v20 := int64(1788264000)  // 2026-09-01 12:00
	f1f8 := int64(1790251200) // 2026-09-24 12:00
	b10 := int64(1790942400)  // 2026-10-02 12:00
	a37 := int64(1791201600)  // 2026-10-05 12:00
	e9ef := int64(1792497600) // 2026-10-20 12:00
	a65 := int64(1793534400)  // 2026-11-01 12:00
	dash := "x:\n\t- a\n\tc: 1\n\td: 2\n"
	star := "x:\n\t* a\n\tc: 1\n\td: 2\n"
	// text, mtime, from, the lines named, and whether the load loses any.
	rows := []struct {
		text  string
		mtime int64
		from  string
		lines []int
		lost  bool
	}{
		{dash, v20, "", []int{3, 4}, true},
		{star, v20, "", []int{3, 4}, true},
		{dash, v10, "", []int{3, 4}, true},
		{star, v10, "", []int{3, 4}, true},
		{dash, f1f8, "", []int{3, 4}, true},
		{star, b10, "", []int{3, 4}, true},
		{dash, a37, "", []int{3, 4}, true},
		{star, a37, "", []int{3, 4}, true},
		{star, v20, "2.0", []int{3, 4}, true},
		{"p:\n\tx:\n\t\t* a\n\t\t# n\n\n\t\tc: 1\n", v20, "", []int{6}, true},
		{"x:\n\tc: 1\n\td: 2\n\t* a\n", v20, "", nil, false},
		{"x:\n\t* a\ny: 1\n", v20, "", nil, false},
		{dash, e9ef, "", []int{3, 4}, true},
		{dash, a65, "", nil, false},
		{star, e9ef, "", []int{3, 4}, true},
	}
	f := filepath.Join(t.TempDir(), "f.shcl")
	for _, r := range rows {
		at := r.mtime
		up := UpgradeDated(r.text, &at, r.from, false)
		if !reflect.DeepEqual(up.ErrorsLeft, r.lines) && !(len(up.ErrorsLeft) == 0 && len(r.lines) == 0) {
			t.Errorf("%q at %d from %q: ErrorsLeft %v, want %v\n%s", r.text, r.mtime, r.from, up.ErrorsLeft, r.lines, up.Text)
		}
		if len(r.lines) != 0 && (up.Current || up.Text != r.text) {
			t.Errorf("%q at %d from %q: current %v, text %q", r.text, r.mtime, r.from, up.Current, up.Text)
		}
		if err := os.WriteFile(f, []byte(r.text), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(f, time.Unix(at, 0), time.Unix(at, 0)); err != nil {
			t.Fatal(err)
		}
		doc, _, _ := LoadFileOpts(f, Standard, LoadOptions{Migrate: true, From: r.from})
		if (doc.LostCount() > 0) != r.lost {
			t.Errorf("load of %q at %d from %q: lost %d", r.text, r.mtime, r.from, doc.LostCount())
		}
	}
	// With no format found the file may be 3.0, so only the fields the `*` rewrite takes count.
	for _, c := range []struct {
		text, from string
		lost       int
	}{{star, "", 2}, {dash, "", 0}, {star, "2.0", 2}} {
		if m := Migrate(c.text, c.from); m.Lost != c.lost {
			t.Errorf("migrate %q from %q: lost %d, want %d", c.text, c.from, m.Lost, c.lost)
		}
	}
}

// A load with Migrate gives E031 on each line holding a piece that reads one way under the file's format and another under these rules, which it keeps as typed, and counts it lost, and the save refuses with *SaveOldFormat naming the first, whatever the options, until UpgradeFile with from settles it. A clean 1.x or 2.0 file without from reads by these rules, as the upgrade leaves it (2026120219214186). Same rows in every runner: text, mtime, from, and the lines given E031.
func TestAMigrateLoadNamesAValueThatReads2WaysAndItsSaveRefuses(t *testing.T) {
	defer testID(t, "dg4kp")
	v11 := int64(1786363200) // 2026-08-10 12:00
	v20 := int64(1788264000) // 2026-09-01 12:00
	rows := []struct {
		text  string
		mtime int64
		from  string
		lines []int
	}{
		{"p: a,b\nk:\n\t* x\n", v11, "", []int{1}},
		{"p: a,b\nk:\n\t* x\n", v20, "", []int{1}},
		{"k:\n\t* x\np: a,b\nq: c,d\n", v20, "", []int{3, 4}},
		{"a: `x`\nk:\n\t* x\n", v20, "", []int{1}},
		{"q: 1\np: sma(close, 10)\n", v20, "2.0", []int{2}},
		{"p: a,b\nq: 1\n", v20, "", nil},
		{"p: a,b\nk:\n\t* x\n", v20, "2.0", nil},
	}
	f := filepath.Join(t.TempDir(), "f.shcl")
	put := func(text string, mtime int64) {
		if err := os.WriteFile(f, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(f, time.Unix(mtime, 0), time.Unix(mtime, 0)); err != nil {
			t.Fatal(err)
		}
	}
	for _, r := range rows {
		for _, keep := range []bool{false, true} {
			at := fmt.Sprintf("%q at %d, from %q, keep %v", r.text, r.mtime, r.from, keep)
			put(r.text, r.mtime)
			opts := LoadOptions{KeepLines: keep, Migrate: true, From: r.from}
			doc, st, err := LoadFileOpts(f, Standard, opts)
			if err != nil {
				t.Fatalf("%s: %v", at, err)
			}
			var named []int
			for _, d := range doc.Diagnostics() {
				if d.Code == "E031" && d.Severity == SeverityError {
					named = append(named, d.Line)
				}
			}
			if fmt.Sprint(named) != fmt.Sprint(r.lines) {
				t.Errorf("%s: E031 on %v, want %v", at, named, r.lines)
				continue
			}
			if len(r.lines) == 0 {
				if _, err := doc.SaveFileWith(f, SaveOptions{KeepLines: keep, Force: true, Lossy: true}); err != nil {
					t.Errorf("%s: save %v", at, err)
				}
				continue
			}
			if st != FileHadErrors || doc.LostCount() < len(r.lines) {
				t.Errorf("%s: status %v, lost %d", at, st, doc.LostCount())
			}
			for _, how := range []SaveOptions{{}, {KeepLines: true}, {Lossy: true, Force: true}} {
				var old *SaveOldFormat
				if _, err := doc.SaveFileWith(f, how); !errors.As(err, &old) || old.Line != r.lines[0] || old.Path != f {
					t.Errorf("%s, %+v: save %v", at, how, err)
				}
			}
			var old *SaveOldFormat
			if _, _, err := doc.ToTextKeepLines(); !errors.As(err, &old) || old.Line != r.lines[0] || old.Path != "" {
				t.Errorf("%s: text call %v", at, err)
			}
			if b, _ := os.ReadFile(f); string(b) != r.text {
				t.Errorf("%s: file now %q", at, b)
			}
			// A Strict load fails on it, as on any error.
			if _, _, err := LoadFileOpts(f, Strict, opts); err == nil {
				t.Errorf("%s: Strict load passed", at)
			}
		}
	}
	// The upgrade the refusal names settles it, and the load reads the 1.1 array.
	put("p: a,b\nk:\n\t* x\n", v11)
	if _, err := UpgradeFile(f, "1.1", false); err != nil {
		t.Fatal(err)
	}
	doc, st, _ := LoadFileOpts(f, Standard, LoadOptions{Migrate: true})
	if got := doc.ReadStringArray("p").Value; st != FileClean || fmt.Sprint(got) != "[a b]" {
		t.Errorf("after upgrade: %v %q", st, got)
	}
	if err := doc.SaveFile(f); err != nil {
		t.Errorf("save after upgrade: %v", err)
	}
}

// Each E031 from kept2Ways goes after the diagnostics on its line, in line order, whatever order the lines come in, and the call costs about the lines plus the diagnostics: 60,000 of each, every one going in ahead of all, took many seconds one insert at a time (2026121611225671). Same rows in every runner.
func TestKept2WaysMergesInLineOrderInNearLinearTime(t *testing.T) {
	defer testID(t, "dgq6d")
	doc := newParser().parse("", Standard)
	for _, l := range []int{1, 2, 2, 5} {
		doc.diags = append(doc.diags, Diagnostic{Line: l, Severity: SeverityError, Code: "E026"})
	}
	doc.kept2Ways([]int{5, 2, 0, 7, 2})
	got := ""
	for _, d := range doc.diags {
		got += fmt.Sprintf("%d%s ", d.Line, d.Code)
	}
	if want := "0E031 1E026 2E026 2E026 2E031 2E031 5E026 5E031 7E031 "; got != want || doc.lost != 5 {
		t.Fatalf("got %q lost %d, want %q lost 5", got, doc.lost, want)
	}
	const many = 60000
	doc = newParser().parse("", Standard)
	apart := make([]int, 0, many)
	for i := 0; i < many; i++ {
		doc.diags = append(doc.diags, Diagnostic{Line: 1000000 + i, Severity: SeverityError, Code: "E026"})
		apart = append(apart, many-1-i)
	}
	start := time.Now()
	doc.kept2Ways(apart)
	took := time.Since(start)
	for i, d := range doc.diags {
		if (i < many && (d.Line != i || d.Code != "E031")) || (i >= many && (d.Line != 1000000+i-many || d.Code != "E026")) {
			t.Fatalf("diag %d is %d %s", i, d.Line, d.Code)
		}
	}
	// The old insert took many seconds here unloaded, and the merge milliseconds, so the bound sits far from both.
	if took > 5*time.Second {
		t.Fatalf("took %v", took)
	}
}

// A fold costs the same however long the list it is in: 80,000 of them took many times what as many plain lines do, since each looked its place up in a list out of order and moved the rest down (2026122210391128). Same file in the Rust and C runners, and Python counts the steps.
func TestManyFoldsInOneBlockCostWhatPlainLinesDo(t *testing.T) {
	defer testID(t, "dgzjn")
	const n = 80000
	text := func(name string) string {
		const key, body = "\t~~~\n\tq\n\t~~~\n", "\t\t~~~\n\t\t~~~\n"
		var b strings.Builder
		b.WriteString("p:\n" + key + "p:\n")
		for i := 0; i < 2*n; i++ {
			fmt.Fprintf(&b, "\ty%d: 1\n", i)
		}
		b.WriteString("p(0):\n")
		for i := 0; i < n; i++ {
			fmt.Fprintf(&b, "\tn%d:\n%s", i, body)
		}
		for i := 0; i < n; i++ {
			fmt.Fprintf(&b, "\tn%d:\n", i)
		}
		b.WriteString("p:\n" + key + "p(0):\n")
		for i := 0; i < n; i++ {
			fmt.Fprintf(&b, "\t%s%d:\n%s", name, i, body)
		}
		return b.String()
	}
	folds, plain := text("n"), text("m")
	run := func(text string, kids int) time.Duration {
		start := time.Now()
		doc := Parse(text)
		took := time.Since(start)
		if got := len(doc.arena[doc.arena[root].children[0]].children); got != kids {
			t.Fatalf("%d fields, want %d", got, kids)
		}
		return took
	}
	var tries []time.Duration
	for k := 0; k < 3; k++ {
		a, b := run(folds, 3*n), run(plain, 5*n)
		if a < 3*b {
			return
		}
		tries = append(tries, a, b)
	}
	t.Fatalf("folds and plain lines took %v", tries)
}

// An array line given a field by index costs the same however many lines joined a field before it: each one looked through all of those for its own (2026122215024774). A stacked list or the same bracket line again gives the field its value too, and in the control it's another value. Same files in the Rust and C runners, and Python counts the steps.
func TestFieldsByIndexUnderManyArrayLinesCostWhatPlainOnesDo(t *testing.T) {
	defer testID(t, "dgzqf")
	const n = 40000
	run := func(second string) time.Duration {
		var b strings.Builder
		for i := 0; i < n; i++ {
			fmt.Fprintf(&b, "p%d:\n\ta: [x]\n\t%s\n", i, second)
		}
		b.WriteString(strings.Repeat("z:\n", 2*n))
		for i := 0; i < n; i++ {
			fmt.Fprintf(&b, "p%d.a(0).c: 1\n", i)
		}
		text := b.String()
		start := time.Now()
		doc := Parse(text)
		took := time.Since(start)
		under := 0
		for _, d := range doc.Diagnostics() {
			if d.Code == "E028" {
				under++
			}
		}
		if under != n {
			t.Fatalf("%q: %d array lines with a field under them, want %d", second, under, n)
		}
		return took
	}
	for _, pair := range [][2]string{{"a:\n\t\t- x", "a:\n\t\t- y"}, {"a: [x]", "a: [y]"}} {
		var tries []time.Duration
		fine := false
		for k := 0; k < 3 && !fine; k++ {
			same, plain := run(pair[0]), run(pair[1])
			fine = same < 3*plain
			tries = append(tries, same, plain)
		}
		if !fine {
			t.Errorf("%q: the 2 took %v", pair[0], tries)
		}
	}
}

// costsUnder holds the first of 2 jobs to so many times what the second takes, in the best of 3 tries.
func costsUnder(t *testing.T, what string, times int, slow, plain func() time.Duration) {
	t.Helper()
	var tries []time.Duration
	for k := 0; k < 3; k++ {
		a, b := slow(), plain()
		if a < time.Duration(times)*b {
			return
		}
		tries = append(tries, a, b)
	}
	t.Errorf("%s: it and the control took %v", what, tries)
}

// A raw block with no field over it leaves the comments above it waiting, and each such block looked through all of those for a kept field line, so 80,000 took 5 s (2026122300393384). Held to comments over fields. Same files in the Rust and C runners, and Python counts the steps.
func TestRawBlocksWithNoFieldCostWhatFieldsDo(t *testing.T) {
	defer testID(t, "dh09e")
	const n = 80000
	load := func(unit string, faults int) func() time.Duration {
		text := strings.Repeat(unit, n)
		return func() time.Duration {
			start := time.Now()
			doc := Parse(text)
			took := time.Since(start)
			if got := len(doc.Diagnostics()); got != faults {
				t.Fatalf("%d diagnostics, want %d", got, faults)
			}
			return took
		}
	}
	costsUnder(t, "raw blocks", 8, load("# c\n~~~\nx\n~~~\n", n), load("# c\na: 1\n# c\n# c\n", 0))
}

// A field repeated with a kept line before it, and a merge of lists with comments, looked for each line's place from the start of the parent's list, so 160,000 of either took 13 s (2026122219521686). Held to the same files without the lines. Same files in the Rust and C runners, and Python counts the steps.
func TestLinesFiledOneByOneInALongBlockCostWhatTheBlockDoes(t *testing.T) {
	defer testID(t, "dh02t")
	const n = 80000
	load := func(kept string) func() time.Duration {
		var b strings.Builder
		for i := 0; i < n; i++ {
			fmt.Fprintf(&b, "%sa: 1\nc%d: 1\n", kept, i)
		}
		return func() time.Duration {
			start := time.Now()
			doc := Parse(b.String())
			took := time.Since(start)
			if got := len(doc.arena[root].children); got != n+1 {
				t.Fatalf("%d fields, want %d", got, n+1)
			}
			return took
		}
	}
	costsUnder(t, "a load", 5, load("* x\n"), load(""))
	merge := func(note string, lines int) func() time.Duration {
		var b strings.Builder
		for i := 0; i < n; i++ {
			fmt.Fprintf(&b, "l%d:\n\t- x%s\n", i, note)
		}
		return func() time.Duration {
			doc, one := Parse(b.String()), Parse("zz: 1\n")
			start := time.Now()
			doc.Merge(one)
			took := time.Since(start)
			if got := strings.Count(doc.ToCanonical(), "# c\nl"); got != lines {
				t.Fatalf("%d comments, want %d", got, lines)
			}
			return took
		}
	}
	costsUnder(t, "a merge", 6, merge(" # c", n), merge("", 0))
}

// A wildcard remove that empties many blocks looked each one up from the start of its parent's list, and moved the lines the blocks before it had left again for each, so 40,000 took 28 s (2026122220441168). Held to blocks that keep a field. Same files in the Rust and C runners, and Python counts the steps.
func TestAWildcardRemoveThatEmptiesBlocksCostsWhatOneThatLeavesAFieldDoes(t *testing.T) {
	defer testID(t, "dh02v")
	// How many, the block's line and fields, the path, and what's left of the line in the text.
	run := func(n int, top, line, path string, left int) func() time.Duration {
		var b strings.Builder
		b.WriteString(top)
		for i := 0; i < n; i++ {
			b.WriteString(strings.Replace(line, "N", strconv.Itoa(i), 1))
		}
		return func() time.Duration {
			doc := Parse(b.String())
			start := time.Now()
			if got := doc.Remove(path); got != n {
				t.Fatalf("%q: removed %d, want %d", line, got, n)
			}
			text := doc.ToCanonical()
			took := time.Since(start)
			if got := strings.Count(text, "# p"); got != left {
				t.Fatalf("%q: %d lines left, want %d", line, got, left)
			}
			return took
		}
	}
	n := 160000
	costsUnder(t, "empty blocks", 4, run(n, "", "pN:\n\tb: 1\n", "*.b", 0), run(n, "", "pN:\n\tb: 1\n\tc: 1\n", "*.b", 0))
	n = 20000
	costsUnder(t, "kept blocks", 8, run(n, "", "pN: [x]\n\tb: 1\n", "*.b", n), run(n, "", "pN:\n\tb: 1\n\tc: 1\n", "*.b", 0))
	costsUnder(t, "kept blocks in a block", 8, run(n, "q:\n", "\tpN: [x]\n\t\tb: 1\n", "*.*.b", n), run(n, "q:\n", "\tpN:\n\t\tb: 1\n\t\tc: 1\n", "*.*.b", 0))
}

// Removing the last field under an array line put each raw body kept there in the middle of one list, so 40,000 took 19 s (2026122220441124). Held to comments in their place. Same files in the Rust and C runners.
func TestRawBodiesThatBecomeCommentsCostWhatCommentsDo(t *testing.T) {
	defer testID(t, "dh02w")
	const n = 40000
	run := func(line string, left int) func() time.Duration {
		text := "a: [x]\n\tb: 1\n" + strings.Repeat(line, n)
		return func() time.Duration {
			doc := Parse(text)
			start := time.Now()
			if got := doc.Remove("a.b"); got != 1 {
				t.Fatalf("removed %d", got)
			}
			took := time.Since(start)
			if got := strings.Count(doc.ToCanonical(), "\t\t# z\n\t\t# ~~~\n"); got != left {
				t.Fatalf("%d bodies, want %d", got, left)
			}
			return took
		}
	}
	costsUnder(t, "raw bodies", 6, run("\tb..c: ~~~\n\t\tz\n\t\t~~~\n", n), run("\tb..c: 1\n\t\t# z\n\t\t# y\n", 0))
}

// A merge looked through all of the lower file's comments for each of the upper one's, at the top, the end and the top of a block, so 40,000 lines in each took 4 to 14 s (2026122219461340). Half the lines are in both files, and those are written once. Held to comments above a field, which a merge keeps all of. Same files in the Rust and C runners, and Python counts the reads.
func TestAMergeOf2LongRunsOfCommentsCostsWhatOneAboveAFieldDoes(t *testing.T) {
	defer testID(t, "dh04v")
	const n = 40000
	run := func(top, pad, end string, left int) func() time.Duration {
		text := func(from int) string {
			var b strings.Builder
			b.WriteString(top)
			for i := from; i < from+n; i++ {
				fmt.Fprintf(&b, "%s# c%d\n", pad, i)
			}
			b.WriteString(end)
			return b.String()
		}
		lower, upper := text(0), Parse(text(n/2))
		return func() time.Duration {
			doc := Parse(lower)
			start := time.Now()
			doc.Merge(upper)
			took := time.Since(start)
			if got := strings.Count(doc.ToCanonical(), "# c"); got != left {
				t.Fatalf("%q: %d comments, want %d", top+pad, got, left)
			}
			return took
		}
	}
	above := run("z: 1\n", "", "a:\n\tb: 1\n", 2*n)
	costsUnder(t, "the top of the file", 20, run("", "", "\na: 1\n", n+n/2), above)
	costsUnder(t, "the end of the file", 20, run("a: 1\n\n", "", "", n+n/2), above)
	costsUnder(t, "the top of a block", 20, run("a:\n", "\t", "\n\tb: 1\n", n+n/2), above)
}

// Adding the info block to a file with many old Format lines or stamps wrote the whole text out once for each, so 16,000 took 32 to 45 s, and taking them out of one list in Go took 21 s more (2026122220441202). The rows are a stamp above each field, stamps among comments at the end, and titles of old blocks there. Held to comments that aren't stamps. Same files in the Rust and C runners, and Python counts the texts.
func TestTheInfoBlockOnAFileOfOldStampsCostsWhatItDoesOnComments(t *testing.T) {
	defer testID(t, "dh04z")
	const n = 16000
	run := func(top, line string, gone int) func() time.Duration {
		var b strings.Builder
		b.WriteString(top)
		for i := 0; i < n; i++ {
			b.WriteString(strings.Replace(line, "N", strconv.Itoa(i), 1))
		}
		return func() time.Duration {
			doc := Parse(b.String())
			start := time.Now()
			if got := doc.SetBanner(true); got != gone {
				t.Fatalf("%q: %d came off, want %d", line, got, gone)
			}
			took := time.Since(start)
			if !strings.HasSuffix(doc.ToCanonical(), GenBanner) {
				t.Fatalf("%q: no info block at the end", line)
			}
			return took
		}
	}
	for _, row := range [][3]string{
		{"", "## SHCL format 2.0\naN: 1\n", "## SHCL formal 2.0\naN: 1\n"},
		{"", "##    Format   3\naN: 1\n", "##    Formal   3\naN: 1\n"},
		{"a: 1\n\n", "## SHCL format 2.0\n# c\n", "## SHCL formal 2.0\n# c\n"},
		{"a: 1\n\n", "##    Format   3\n# c\n", "##    Formal   3\n# c\n"},
		{"a: 1\n\n", "## This config file format is SHCL.\n", "## This config file is.\n"},
	} {
		costsUnder(t, row[1], 12, run(row[0], row[1], n), run(row[0], row[2], 0))
	}
}

// A list repeated under one name with comments on its items and between them costs what as many lists of other names do: every repeat sorted all of the first one's comments again, so 80,000 took seconds here and minutes in Python (2026122215024809). The comments still come out in item order, from a load and from a set that makes 2 fields one. Same files in the Rust and C runners, and Python counts the steps.
func TestRepeatsOfACommentedListCostWhatOtherListsDo(t *testing.T) {
	defer testID(t, "dgzxw")
	const one, two = "a:\n\t- x # 1\n\t# m1\n\t- y # 2\n", "a:\n\t- x # 3\n\t# m2\n\t- y # 4\n"
	const want = "a:\n\t- x  # 1  # 3\n\t# m1\n\t# m2\n\t- y  # 2  # 4\n"
	if got := Parse(one + two).ToCanonical(); !strings.HasPrefix(got, want) {
		t.Fatalf("loaded as %q", got)
	}
	under := func(s string) string {
		return strings.ReplaceAll(strings.ReplaceAll(s, "a:", "\ta:"), "\n\t", "\n\t\t")
	}
	doc := Parse("p: q\n" + under(one) + "p: r\n" + under(two))
	if st := doc.SetString("p(1)", "q"); st != SetOk {
		t.Fatalf("set: %v", st)
	}
	if got := doc.ToCanonical(); !strings.HasPrefix(got, "p: q\n"+under(want)) {
		t.Fatalf("set to %q", got)
	}
	const n = 40000
	var same, others strings.Builder
	for i := 0; i < n; i++ {
		same.WriteString("a:\n\t- x # c\n\t# m\n\t- y # d\n")
		fmt.Fprintf(&others, "a%d:\n\t- x # c\n\t# m\n\t- y # d\n", i)
	}
	run := func(text string, fields int) time.Duration {
		start := time.Now()
		doc := Parse(text)
		took := time.Since(start)
		if got := len(doc.arena[root].children); got != fields {
			t.Fatalf("%d fields, want %d", got, fields)
		}
		return took
	}
	var tries []time.Duration
	for k := 0; k < 3; k++ {
		a, b := run(same.String(), 1), run(others.String(), n)
		if a < 3*b {
			return
		}
		tries = append(tries, a, b)
	}
	t.Fatalf("repeats and other lists took %v", tries)
}

// A list with a comment on every item is written in time linear in its length: each item looked through all of the comments for its own, so 60,000 took over a minute in Python (2026122218393554). Same files in the Rust and C runners, and Python counts the steps.
func TestALongListWithACommentOnEachItemWritesInLinearTime(t *testing.T) {
	defer testID(t, "dgzy1")
	const n = 40000
	run := func(note string) time.Duration {
		var b strings.Builder
		b.WriteString("a:\n")
		for i := 0; i < n; i++ {
			fmt.Fprintf(&b, "\t- x%d%s\n", i, note)
		}
		doc := Parse(b.String())
		start := time.Now()
		text := doc.ToCanonical()
		took := time.Since(start)
		if got := strings.Count(text, "\t- x"); got != n {
			t.Fatalf("%d items, want %d", got, n)
		}
		return took
	}
	var tries []time.Duration
	for k := 0; k < 3; k++ {
		a, b := run(" # c"), run("")
		if a < 5*b {
			return
		}
		tries = append(tries, a, b)
	}
	t.Fatalf("with comments and without took %v", tries)
}

// A load with Migrate and a from before this major, of a file whose stamp names this major and that loads with an error, reads it as it is, where the upgrade with the same from takes it as that format. So each line that upgrade rewrites gets E031 and counts lost, and the save refuses with *SaveOldFormat naming the first, whatever the options. A clean file, which the upgrade leaves, gets none (2026120116172612). Same rows in every runner: text, from, and the lines given E031.
func TestAMigrateLoadFromOlderOfAMajor3StampNamesTheLinesAndItsSaveRefuses(t *testing.T) {
	defer testID(t, "dg5c1")
	rows := []struct {
		text, from string
		lines      []int
	}{
		// A pin's or 2.0's stamp is ignored since 2026120908123388, so the rows holding one are out.
		{"p: a, b\n## SHCL format 3.0\n", "2.0", []int{1}},
		{"p: a, b\n##    Format   3\n", "2.0", []int{1}},
		// {"p: a, b\n## SHCL format 3.0-a37\n", "1.1", []int{1}},
		// {"## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n", "2.0", []int{2, 3}},
		{"## SHCL format 3.0\np: a,b\nk[x].n: 1\n", "2.0", []int{2, 3}},
		// {"## SHCL format 3.0-a37\np: a,b\nk[x].n: 1\n", "2.0", []int{2, 3}},
		{"##    Format   3\np: a,b\nk[x].n: 1\n", "1.1", []int{2, 3}},
		// {"## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n", "1.1", []int{2, 3}},
		{"## SHCL format 3.0\np: a,b\nq: 1\n", "2.0", nil},
		// {"## SHCL format 3.0-9ef\np: a,b\n", "1.1", nil},
		// {"## SHCL format 2.0\np: a,b\nk[x].n: 1\n", "1.1", nil},
		{"p: a, b\n## SHCL format 3.0\n", "3.0", nil},
	}
	f := filepath.Join(t.TempDir(), "m.shcl")
	put := func(text string) {
		if err := os.WriteFile(f, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	for _, r := range rows {
		for _, keep := range []bool{false, true} {
			at := fmt.Sprintf("%q from %q, keep %v", r.text, r.from, keep)
			put(r.text)
			opts := LoadOptions{KeepLines: keep, Migrate: true, From: r.from}
			doc, st, err := LoadFileOpts(f, Standard, opts)
			if err != nil {
				t.Fatalf("%s: %v", at, err)
			}
			var named []int
			for _, d := range doc.Diagnostics() {
				if d.Code == "E031" && d.Severity == SeverityError {
					named = append(named, d.Line)
				}
			}
			if fmt.Sprint(named) != fmt.Sprint(r.lines) {
				t.Errorf("%s: E031 on %v, want %v", at, named, r.lines)
				continue
			}
			if len(r.lines) == 0 {
				if _, err := doc.SaveFileWith(f, SaveOptions{KeepLines: keep, Force: true, Lossy: true}); err != nil {
					t.Errorf("%s: save %v", at, err)
				}
				continue
			}
			if st != FileHadErrors || doc.LostCount() < len(r.lines) {
				t.Errorf("%s: status %v, lost %d", at, st, doc.LostCount())
			}
			for _, how := range []SaveOptions{{}, {KeepLines: true}, {Lossy: true, Force: true}} {
				var old *SaveOldFormat
				if _, err := doc.SaveFileWith(f, how); !errors.As(err, &old) || old.Line != r.lines[0] || old.Path != f {
					t.Errorf("%s, %+v: save %v", at, how, err)
				}
			}
			var old *SaveOldFormat
			if _, _, err := doc.ToTextKeepLines(); !errors.As(err, &old) || old.Line != r.lines[0] || old.Path != "" {
				t.Errorf("%s: text call %v", at, err)
			}
			if b, _ := os.ReadFile(f); string(b) != r.text {
				t.Errorf("%s: file now %q", at, b)
			}
			if _, _, err := LoadFileOpts(f, Strict, opts); err == nil {
				t.Errorf("%s: Strict load passed", at)
			}
		}
	}
	// The upgrade the refusal names settles it, and the load reads the list the upgrade wrote.
	put("## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n")
	if _, err := UpgradeFile(f, "2.0", false); err != nil {
		t.Fatal(err)
	}
	doc, st, _ := LoadFileOpts(f, Standard, LoadOptions{Migrate: true, From: "2.0"})
	if got := doc.ReadStringArray("p").Value; st != FileClean || fmt.Sprint(got) != "[a b]" {
		t.Errorf("after upgrade: %v %q", st, got)
	}
	if err := doc.SaveFile(f); err != nil {
		t.Errorf("save after upgrade: %v", err)
	}
}

// A load with Migrate and a pin's from, of a clean file stamped this format whole, reads it as it is, since the upgrade with the same from leaves such a file, and its save and a second such load read the same. One that loads with an error, or a pin's stamp, both convert (2026120321351036). Same rows in every runner: text, from, path, and whether the upgrade leaves it.
func TestAMigrateLoadWithAPinsFromOfACleanFileStamped30ReadsItAsTheUpgradeLeavesIt(t *testing.T) {
	defer testID(t, "dg682")
	rows := []struct {
		text, from, path string
		left             bool
	}{
		{"## SHCL format 3.0\np: a,b\n", "3.0-a37", "p", true},
		{"## SHCL format 3.0\np: a,b\n", "3.0-f8e", "p", true},
		{"d: \"C:\\\\ok\"\n## SHCL format 3.0\n", "3.0-1f8", "d", true},
		{"t: \"a\\tb\"\n## SHCL format 3.0\n", "3.0-a37", "t", true},
		{"## SHCL format 3.0\np: a,b\nq: x, y\n", "3.0-a37", "p", false},
		{"## SHCL format 3.0-a37\np: a,b\n", "3.0-a37", "p", false},
	}
	f := filepath.Join(t.TempDir(), "m.shcl")
	for _, r := range rows {
		for _, keep := range []bool{false, true} {
			at := fmt.Sprintf("%q from %q, keep %v", r.text, r.from, keep)
			if err := os.WriteFile(f, []byte(r.text), 0o644); err != nil {
				t.Fatal(err)
			}
			fi, err := os.Stat(f)
			if err != nil {
				t.Fatal(err)
			}
			mtime := fi.ModTime().Unix()
			up := UpgradeDated(r.text, &mtime, r.from, false)
			if up.Current != r.left {
				t.Errorf("%s: upgrade current %v", at, up.Current)
			}
			want := Parse(up.Text).ReadString(r.path).Value
			if r.left && want != Parse(r.text).ReadString(r.path).Value {
				t.Errorf("%s: upgrade read %q", at, want)
			}
			opts := LoadOptions{KeepLines: keep, Migrate: true, From: r.from}
			doc, st, err := LoadFileOpts(f, Standard, opts)
			if err != nil {
				t.Fatalf("%s: %v", at, err)
			}
			if got := doc.ReadString(r.path).Value; st != FileClean || got != want {
				t.Errorf("%s: load %v %q, want %q", at, st, got, want)
			}
			if _, err := doc.SaveFileWith(f, SaveOptions{KeepLines: keep}); err != nil {
				t.Errorf("%s: save %v", at, err)
			}
			plain, _ := LoadFile(f)
			again, _, _ := LoadFileOpts(f, Standard, opts)
			if p, a := plain.ReadString(r.path).Value, again.ReadString(r.path).Value; p != want || a != want {
				t.Errorf("%s: after save %q, %q", at, p, a)
			}
		}
	}
}

// Of 2 lines naming one format, the one naming it whole decides, wherever it is: beta1's `Format 3` in an info block above a `## SHCL format 3.0` stamp doesn't make the file a pin's, so the upgrade leaves it at any mtime (2026120517484212). Same rows in every runner: text, the line read, its raw name and what FindFormat gives.
func TestAWholeStampBeatsAMajorAloneOrAPinOfItsFormat(t *testing.T) {
	defer testID(t, "dgab1")
	block := "##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n##\n"
	beta1 := "##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##\n"
	body := "t: \"a\\tb\"\nw: \"C:\\\\x\"\n"
	rows := []struct {
		text      string
		line      int
		raw, want string
	}{
		{body + block + "## SHCL format 3.0\n", 7, "3.0", "3.0"},
		{body + beta1 + "## SHCL format 3.0\n", 7, "3.0", "3.0"},
		{"## SHCL format 3.0\n" + body + block, 1, "3.0", "3.0"},
		{"## SHCL format 3.0-a37\n" + body + "## SHCL format 3.0\n", 4, "3.0", "3.0"},
		// A pin's or 2.0's stamp is ignored since 2026120908123388, so it no longer decides over beta1's block or another line.
		// {block + body + "## SHCL format 3.0-1f8\n", 7, "3.0-1f8", "3.0-1f8"},
		// {"##    Format   3\n## SHCL format 3.0-a37\n" + body, 2, "3.0-a37", "3.0-a37"},
		// {"##    Format   2\nx: 1\n## SHCL format 2.0\n", 3, "2.0", "2.0"},
	}
	at := func(v int64) *int64 { return &v }
	for _, r := range rows {
		st := ReadFormatVersion(r.text)
		if st.Line != r.line || st.Raw == nil || *st.Raw != r.raw {
			t.Fatalf("%q: line %d", r.text, st.Line)
		}
		for _, mtime := range []*int64{nil, at(1790294400), at(1791072000), at(1796428800)} {
			if got, ok := FindFormat(r.text, mtime); !ok || got != r.want {
				t.Fatalf("%q at %v: %q", r.text, mtime, got)
			}
			if r.want == "3.0" {
				up := UpgradeDated(r.text, mtime, "", false)
				if !up.Current || up.Text != r.text {
					t.Fatalf("%q at %v: upgraded", r.text, mtime)
				}
			}
		}
	}
}

// A stamp's number ranks as naming the format whole, or a pin, only spelled as it reads, so `3.00` or `03.0` beside a `3.0` stamp ranks as a major alone, and the order of a file's format lines never decides, but for 2 pins (2026120716044615). A newer format's name still wins either way. Same rows in every runner.
func TestAWholeStampBeatsAnotherSpellingOfItsFormat(t *testing.T) {
	defer testID(t, "dgay2")
	body := "t: \"a\\tb\"\np: \"C:\\\\x\"\n"
	at := func(v int64) *int64 { return &v }
	times := []*int64{nil, at(1790294400), at(1791201600), at(1796428800)}
	for _, odd := range []string{"3.00", "03.0", "3.000", "0003.0", "03.00", "3.00-a37", "03.0-a37"} {
		for _, head := range []string{StampHead, FormatLineHead} {
			for _, below := range []bool{false, true} {
				text, line := body+head+odd+"\n## SHCL format 3.0\n", 4
				if below {
					text, line = body+"## SHCL format 3.0\n"+head+odd+"\n", 3
				}
				st := ReadFormatVersion(text)
				if st.Line != line || st.Raw == nil || *st.Raw != "3.0" {
					t.Fatalf("%q: line %d", text, st.Line)
				}
				for _, m := range times {
					up := UpgradeDated(text, m, "", false)
					if got, ok := FindFormat(text, m); !ok || got != "3.0" || !up.Current || up.Text != text {
						t.Fatalf("%q at %v: %q, upgraded", text, m, got)
					}
				}
			}
		}
	}
	names := []string{"3", "3.0", "3.00", "03.0", "0003.0", "3.0-a37", "03.0-a37", "3.00-a37", "3.0-1f8", "3.1", "03.1", "1", "1.00", "01.0", "1.1", "1.01", "2", "2.0", "02.0"}
	values := func(text string) string {
		out := ""
		for _, l := range strings.Split(text, "\n") {
			if !strings.HasPrefix(l, "#") {
				out += l + "\n"
			}
		}
		return out
	}
	for i, a := range names {
		for _, b := range names[i+1:] {
			if a == "3.0-a37" && b == "3.0-1f8" {
				continue
			}
			x := "## SHCL format " + a + "\n" + body + "## SHCL format " + b + "\n"
			y := "## SHCL format " + b + "\n" + body + "## SHCL format " + a + "\n"
			for _, m := range times {
				fx, okx := FindFormat(x, m)
				fy, oky := FindFormat(y, m)
				ux, uy := UpgradeDated(x, m, "", false), UpgradeDated(y, m, "", false)
				if fx != fy || okx != oky || ux.Current != uy.Current || values(ux.Text) != values(uy.Text) {
					t.Fatalf("%s and %s at %v: %q %q, swapped %q %q", a, b, m, fx, values(ux.Text), fy, values(uy.Text))
				}
			}
		}
	}
	for _, text := range []string{body + "## SHCL format 3.1\n## SHCL format 3.0\n", body + "## SHCL format 3.0\n## SHCL format 3.1\n"} {
		st := ReadFormatVersion(text)
		if _, ok := FindFormat(text, nil); st.Raw == nil || *st.Raw != "3.1" || ok || !Parse(text).NewerFormat() {
			t.Fatalf("%q: not newer", text)
		}
		kept, err := ParseKeepLines(text, Standard)
		if err != nil {
			t.Fatal(err)
		}
		var tooNew *SaveTooNew
		if _, _, err := kept.ToTextKeepLines(); !errors.As(err, &tooNew) {
			t.Fatalf("%q: %v", text, err)
		}
	}
	f := filepath.Join(t.TempDir(), "o.shcl")
	for _, text := range []string{body + "## SHCL format 3.00\n## SHCL format 3.0\n", body + "## SHCL format 3.0\n## SHCL format 3.00\n"} {
		if err := os.WriteFile(f, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
		mt := time.Unix(1791201600, 0)
		if err := os.Chtimes(f, mt, mt); err != nil {
			t.Fatal(err)
		}
		plain, _ := LoadFile(f)
		doc, _, _ := LoadFileOpts(f, Standard, LoadOptions{Migrate: true})
		if plain.ReadString("t").Value != "a\\tb" {
			t.Fatalf("%q: plain %q", text, plain.ReadString("t").Value)
		}
		for _, path := range []string{"t", "p"} {
			if got, want := doc.ReadString(path).Value, plain.ReadString(path).Value; got != want {
				t.Fatalf("%q %s: load with migrate %q, plain %q", text, path, got, want)
			}
		}
	}
}

// TestAWrittenStampDecidesAndAnyOtherIsIgnored: only a stamp shcl has written decides a file's format: `## SHCL format 3.0`, `##    Format   3.0` and beta1's `##    Format   3`, or one naming a newer format. Any other stamp line, as an older format's, a pin's or another spelling, under either head and wherever it is, changes nothing the stamp read decides, beside each written stamp or none, at any mtime. Of written stamps the newest decides, and a newer format's beats them. With a written stamp the content never decides (2026120908123388). Rust's a_written_stamp_decides_and_any_other_is_ignored has the same rows.
func TestAWrittenStampDecidesAndAnyOtherIsIgnored(t *testing.T) {
	defer testID(t, "dgddr")
	body := "l: a, b\nq: a,b\n"
	at := func(v int64) *int64 { return &v }
	times := []*int64{nil, at(1787227200), at(1791201600), at(1796428800)}
	ignored := []string{"2.0", "1.1", "1.0", "2", "1", "2.1", "0", "3.0-a37", "3.0-1f8", "3.0-zzz", "1.1-zzz", "3.00", "03.0"}
	bases := [][2]string{{"", ""}, {"", "## SHCL format 3.0\n"}, {"##    Format   3\n", ""}, {"##    Format   3.0\n", ""}}
	same := func(a, b Read[int]) bool {
		return a.Status == b.Status && a.Line == b.Line && (a.Raw == nil) == (b.Raw == nil) && (a.Raw == nil || *a.Raw == *b.Raw)
	}
	n := 0
	for _, base := range bases {
		top, end := base[0], base[1]
		for _, odd := range ignored {
			for _, head := range []string{StampHead, FormatLineHead} {
				for _, oddFirst := range []bool{true, false} {
					line := head + odd + "\n"
					text, control := top+body+line+end, top+body+"# c\n"+end
					if oddFirst {
						text, control = line+top+body+end, "# c\n"+top+body+end
					}
					if a, b := ReadFormatVersion(text), ReadFormatVersion(control); !same(a, b) {
						t.Errorf("%q: read %v line %d, control %v line %d", text, a.Status, a.Line, b.Status, b.Line)
					}
					for _, m := range times {
						n++
						f1, ok1 := FindFormat(text, m)
						f2, ok2 := FindFormat(control, m)
						l1, k1 := UnconvertedLine(text, m)
						l2, k2 := UnconvertedLine(control, m)
						x, y := UpgradeDated(text, m, "", false), UpgradeDated(control, m, "", false)
						if f1 != f2 || ok1 != ok2 || l1 != l2 || k1 != k2 || x.Current != y.Current || !reflect.DeepEqual(x.ErrorsLeft, y.ErrorsLeft) {
							t.Errorf("%q at %v: %q %d %v, control %q %d %v", text, m, f1, l1, x.Current, f2, l2, y.Current)
						}
					}
				}
			}
		}
	}
	if n != 832 {
		t.Errorf("%d cases", n)
	}
	// 2 ignored lines read as none at all (2026120819370936).
	both := "## SHCL format 1.1-zzz\n" + body + "## SHCL format 2.1\n"
	none := "# c\n" + body + "# c\n"
	if st := ReadFormatVersion(both); st.Status != NotFound {
		t.Errorf("both: %v", st.Status)
	}
	for _, m := range times {
		f1, _ := FindFormat(both, m)
		f2, _ := FindFormat(none, m)
		l1, _ := UnconvertedLine(both, m)
		l2, _ := UnconvertedLine(none, m)
		if f1 != f2 || l1 != l2 {
			t.Errorf("both at %v: %q %d, none %q %d", m, f1, l1, f2, l2)
		}
	}
	// The newest written stamp decides, then the first; a newer format's beats them.
	rows := []struct {
		text string
		line int
		raw  string
	}{
		{"##    Format   3\n" + body + "## SHCL format 3.0\n", 4, "3.0"},
		{"## SHCL format 3.0\n" + body + "##    Format   3\n", 1, "3.0"},
		{"##    Format   3.0\n" + body + "## SHCL format 3.0\n", 1, "3.0"},
		{"##    Format   3\n" + body + "##    Format   3\n", 1, "3"},
		{"## SHCL format 3.0\n" + body + "## SHCL format 3.1\n", 4, "3.1"},
		{"## SHCL format 5.4\n" + body + "##    Format   3.0\n", 1, "5.4"},
		{"##    Format   4\n" + body + "## SHCL format 5.4-x9\n", 4, "5.4-x9"},
		{"## SHCL format 2.0\n" + body + "## SHCL format 4\n", 4, "4"},
	}
	for _, r := range rows {
		st := ReadFormatVersion(r.text)
		if st.Status != Good || st.Line != r.line || st.Raw == nil || *st.Raw != r.raw {
			t.Errorf("%q: read %v line %d", r.text, st.Status, st.Line)
		}
		newer := !strings.HasPrefix(r.raw, "3") || r.raw == "3.1"
		if Parse(r.text).NewerFormat() != newer {
			t.Errorf("%q: newer %v", r.text, !newer)
		}
		for _, m := range times {
			want, wantOK := "", false
			switch {
			case newer:
			case r.raw == "3.0":
				want, wantOK = "3.0", true
			default:
				want, wantOK = FindFormat("##    Format   3\n"+body, m)
			}
			if got, ok := FindFormat(r.text, m); got != want || ok != wantOK {
				t.Errorf("%q at %v: %q, want %q", r.text, m, got, want)
			}
		}
	}
	// With a written stamp, content another format reads is still this format's, with its errors.
	text := "a: 1, 2\nb: \"x\\ty\"\n" + body + "## SHCL format 3.0\n"
	for _, m := range times {
		f, _ := FindFormat(text, m)
		_, older := UnconvertedLine(text, m)
		if f != "3.0" || older || !UpgradeDated(text, m, "", false).Current {
			t.Errorf("content at %v: %q %v", m, f, older)
		}
	}
}

// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. TestAWrittenStampDecidesAndAnyOtherIsIgnored pins the rule.
// // A pin no row has, as `3.0-zzz`, names no format, so beside a real `2.0`, `1.1` or `3.0-a37` stamp it ranks below it in either order, across majors too, and a plain save refuses as older. Alone it still counts (2026120814031676). Same rows in every runner.
// func TestAMajor3StampNamingNoFormatNeverOutranksARealOne(t *testing.T) {
// 	defer testID(t, "dgbzj")
// 	body := "l: a, b\nq: a,b\n"
// 	recent := int64(1796428800)
// 	for _, real := range []string{"2.0", "1.1", "3.0-a37"} {
// 		for _, odd := range []string{"3.0-zzz", "3.0-a99", "3.0-1"} {
// 			for _, realFirst := range []bool{true, false} {
// 				text := "## SHCL format " + odd + "\n" + body + "## SHCL format " + real + "\n"
// 				line := 4
// 				if realFirst {
// 					text = "## SHCL format " + real + "\n" + body + "## SHCL format " + odd + "\n"
// 					line = 1
// 				}
// 				st := ReadFormatVersion(text)
// 				if st.Line != line || st.Raw == nil || *st.Raw != real {
// 					t.Errorf("%q: line %d", text, st.Line)
// 				}
// 				if got, ok := FindFormat(text, &recent); !ok || got != real {
// 					t.Errorf("%q: find %q", text, got)
// 				}
// 				if at, ok := UnconvertedLine(text, &recent); !ok || at != 2 {
// 					t.Errorf("%q: unconverted %d %v", text, at, ok)
// 				}
// 			}
// 		}
// 	}
// 	text := body + "## SHCL format 3.0-zzz\n"
// 	st := ReadFormatVersion(text)
// 	if _, ok := UnconvertedLine(text, &recent); st.Raw == nil || *st.Raw != "3.0-zzz" || ok {
// 		t.Errorf("%q: lone pin no row has", text)
// 	}
// }

// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. TestAWrittenStampDecidesAndAnyOtherIsIgnored pins the rule.
// // The stamp ranking class as a property: a line with a pin suffix that isn't spelled exactly as a row's name, as `3.00-zzz`, `03.0-a37` or `1.0-1`, names no format, so beside a real stamp, in either order and under either head, it changes nothing the stamp read decides: the real line is read, and FindFormat and UnconvertedLine give what they give with a comment there. Alone it still reads (2026120818280604). Same generated rows in every runner.
// func TestAPinSuffixedStampNamingNoFormatIsANoOpBesideARealOne(t *testing.T) {
// 	defer testID(t, "dgc84")
// 	body := "l: a, b\nq: a,b\n"
// 	recent := int64(1796428800)
// 	var odds []string
// 	for _, m := range []string{"1", "2", "3"} {
// 		for _, major := range []string{m, "0" + m} {
// 			for _, minor := range []string{"0", "00", "1"} {
// 				for _, pin := range []string{"zzz", "a99", "1", "a37", "1f8", "231"} {
// 					odd := major + "." + minor + "-" + pin
// 					row := false
// 					for _, r := range FormatNames {
// 						row = row || r[0] == odd
// 					}
// 					if (m == "3" && minor == "1") || row {
// 						continue
// 					}
// 					odds = append(odds, odd)
// 				}
// 			}
// 		}
// 	}
// 	if len(odds) != 93 {
// 		t.Fatalf("%d odd spellings", len(odds))
// 	}
// 	i := 0
// 	for _, odd := range odds {
// 		lone := body + "## SHCL format " + odd + "\n"
// 		if st := ReadFormatVersion(lone); st.Raw == nil || *st.Raw != odd {
// 			t.Errorf("%q: lone", lone)
// 		}
// 		for _, real := range []string{"2.0", "1.1", "1.0", "2", "3.0-a37", "3.0", "3"} {
// 			for _, realFirst := range []bool{true, false} {
// 				head := StampHead
// 				if i%2 != 0 {
// 					head = FormatLineHead
// 				}
// 				var mtime *int64
// 				if i%3 != 0 {
// 					mtime = &recent
// 				}
// 				i++
// 				text := head + odd + "\n" + body + "## SHCL format " + real + "\n"
// 				control := "# c\n" + body + "## SHCL format " + real + "\n"
// 				line := 4
// 				if realFirst {
// 					text = "## SHCL format " + real + "\n" + body + head + odd + "\n"
// 					control = "## SHCL format " + real + "\n" + body + "# c\n"
// 					line = 1
// 				}
// 				st := ReadFormatVersion(text)
// 				if st.Line != line || st.Raw == nil || *st.Raw != real {
// 					t.Errorf("%q: line %d", text, st.Line)
// 				}
// 				got, ok := FindFormat(text, mtime)
// 				want, wantOK := FindFormat(control, mtime)
// 				if got != want || ok != wantOK {
// 					t.Errorf("%q: find %q, want %q", text, got, want)
// 				}
// 				at, ok := UnconvertedLine(text, mtime)
// 				wantAt, wantOK := UnconvertedLine(control, mtime)
// 				if at != wantAt || ok != wantOK {
// 					t.Errorf("%q: unconverted %d, want %d", text, at, wantAt)
// 				}
// 			}
// 		}
// 	}
// 	if i != 1302 {
// 		t.Errorf("%d cases", i)
// 	}
// }

// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. TestAWrittenStampDecidesAndAnyOtherIsIgnored pins the rule.
// // A stamp line naming no format shcl has, as `2.1` beside `2.0` or `1.10` beside `1.0`, ranks below one that names a format, in either order, so the real stamp decides and a plain save of the file refuses as older. Alone it's still no stamp, and a newer format's name still wins (2026120723083867). Same rows in every runner.
// func TestAStampNamingNoFormatNeverOutranksARealOne(t *testing.T) {
// 	defer testID(t, "dgbmz")
// 	body := "l: a, b\nq: a,b\n"
// 	recent := int64(1796428800)
// 	rows := []struct{ real, head, odd, want string }{
// 		{"2.0", StampHead, "2.1", "2.0"},
// 		{"2.0", StampHead, "2.01", "2.0"},
// 		{"2.0", StampHead, "2.5", "2.0"},
// 		{"2.0", StampHead, "02.1", "2.0"},
// 		{"2.0", FormatLineHead, "2.1", "2.0"},
// 		{"2", StampHead, "2.1", "2.0"},
// 		{"1.1", StampHead, "1.2", "1.1"},
// 		{"1.1", FormatLineHead, "1.2", "1.1"},
// 		{"1.0", StampHead, "1.10", "1.0"},
// 		{"1.1", StampHead, "2.1", "1.1"},
// 	}
// 	values := func(text string) string {
// 		out := ""
// 		for _, l := range strings.Split(text, "\n") {
// 			if !strings.HasPrefix(l, "#") {
// 				out += l + "\n"
// 			}
// 		}
// 		return out
// 	}
// 	for _, r := range rows {
// 		control := "## SHCL format " + r.real + "\n" + body
// 		for _, realFirst := range []bool{true, false} {
// 			text, line := "## SHCL format "+r.real+"\n"+body+r.head+r.odd+"\n", 1
// 			if !realFirst {
// 				text, line = r.head+r.odd+"\n"+body+"## SHCL format "+r.real+"\n", 4
// 			}
// 			st := ReadFormatVersion(text)
// 			if st.Line != line || st.Raw == nil || *st.Raw != r.real {
// 				t.Fatalf("%q: line %d", text, st.Line)
// 			}
// 			for _, m := range []*int64{nil, &recent} {
// 				if got, ok := FindFormat(text, m); !ok || got != r.want {
// 					t.Fatalf("%q at %v: %q", text, m, got)
// 				}
// 			}
// 			if at, ok := UnconvertedLine(text, &recent); !ok || at != 2 {
// 				t.Fatalf("%q: unconverted %d %v", text, at, ok)
// 			}
// 			up, was := UpgradeDated(text, &recent, "", false), UpgradeDated(control, &recent, "", false)
// 			if up.Current || values(up.Text) != values(was.Text) {
// 				t.Fatalf("%q: upgraded %q, control %q", text, up.Text, was.Text)
// 			}
// 		}
// 	}
// 	for _, odd := range []string{"2.1", "1.2", "1.10"} {
// 		text := body + "## SHCL format " + odd + "\n"
// 		st := ReadFormatVersion(text)
// 		if _, ok := UnconvertedLine(text, &recent); st.Raw == nil || *st.Raw != odd || ok {
// 			t.Fatalf("%q: alone", text)
// 		}
// 	}
// 	for _, text := range []string{"## SHCL format 2.0\n" + body + "## SHCL format 3.1\n", "## SHCL format 3.1\n" + body + "## SHCL format 2.0\n"} {
// 		st := ReadFormatVersion(text)
// 		if _, ok := FindFormat(text, nil); st.Raw == nil || *st.Raw != "3.1" || ok {
// 			t.Fatalf("%q: not newer", text)
// 		}
// 	}
// 	f := filepath.Join(t.TempDir(), "n.shcl")
// 	text := "## SHCL format 2.0\n" + body + "## SHCL format 2.1\n"
// 	if err := os.WriteFile(f, []byte(text), 0o644); err != nil {
// 		t.Fatal(err)
// 	}
// 	mt := time.Unix(recent, 0)
// 	if err := os.Chtimes(f, mt, mt); err != nil {
// 		t.Fatal(err)
// 	}
// 	doc, _ := LoadFile(f)
// 	var old *SaveOldFormat
// 	if err := doc.SaveFile(f); !errors.As(err, &old) || old.Line != 2 || old.Path != f {
// 		t.Fatalf("save %v", err)
// 	}
// 	if b, _ := os.ReadFile(f); string(b) != text {
// 		t.Fatalf("file now %q", b)
// 	}
// }

// A pin's from leaves a file whose stamp names a newer format as it is, in Migrate and in a load with Migrate, as the upgrade with that from does, so the load reads as a plain load, H006 included (2026120414400080, 2026120414123149). Same rows in every runner: text, from and path.
func TestAPinsFromLeavesAFileStampedNewerAsItIs(t *testing.T) {
	defer testID(t, "dg6ke")
	body := "x: a, b\nt: \"a\\tb\"\n"
	rows := []struct{ text, from, path string }{
		{body + "## SHCL format 4.0\n", "3.0-1f8", "x"},
		{body + "## SHCL format 4.0\n", "3.0-a37", "t"},
		{body + "## SHCL format 3.1\n", "3", "x"},
		{body + "##    Format   4\n", "3.0-30d", "t"},
		{"## SHCL format 4\nx: a, b\n", "3.0-a37", "x"},
		{"## SHCL format 3.1\nx: a,b\n", "3.0-f8e", "x"},
		{"## SHCL format 3.0\np: a,b\n## SHCL format 4.0\n", "3.0-b10", "p"},
		{"##    Format   4\np: a,b\n", "3.0-a37", "p"},
	}
	diags := func(d *Document) string {
		out := ""
		for _, x := range d.Diagnostics() {
			out += fmt.Sprintf("%d %s; ", x.Line, x.Code)
		}
		return out
	}
	f := filepath.Join(t.TempDir(), "n.shcl")
	for _, r := range rows {
		at := fmt.Sprintf("%q from %q", r.text, r.from)
		for _, m := range []Migration{Migrate(r.text, r.from), MigrateUnstamped(r.text, r.from)} {
			if !m.Current || m.Text != r.text {
				t.Errorf("%s: migrate %v %q", at, m.Current, m.Text)
			}
		}
		if !UpgradeDated(r.text, nil, r.from, false).Current {
			t.Errorf("%s: upgrade not current", at)
		}
		if err := os.WriteFile(f, []byte(r.text), 0o644); err != nil {
			t.Fatal(err)
		}
		plain, plainSt := LoadFile(f)
		if !strings.Contains(diags(plain), " H006;") {
			t.Errorf("%s: plain load %s", at, diags(plain))
		}
		for _, keep := range []bool{false, true} {
			doc, st, err := LoadFileOpts(f, Standard, LoadOptions{KeepLines: keep, Migrate: true, From: r.from})
			if err != nil {
				t.Fatalf("%s: %v", at, err)
			}
			got, want := doc.ReadString(r.path), plain.ReadString(r.path)
			if st != plainSt || diags(doc) != diags(plain) || got.Value != want.Value || got.Status != want.Status {
				t.Errorf("%s, keep %v: load %v %s %q %v, want %v %s %q %v", at, keep, st, diags(doc), got.Value, got.Status, plainSt, diags(plain), want.Value, want.Status)
			}
		}
	}
}

// A raw body line that starts like a Format line or stamp is a value no save rewrites, so where the conversion changes it, UnconvertedLine names it and the save refuses, as for any other line. After a load with Migrate and a from before this major, of a file stamped this major, it gets E031 and the save refuses. Only the line ReadFormatVersion finds is skipped as the stamp (2026120415341996). Same rows in every runner: text, mtime, from (empty for a plain load), and the line named.
func TestARawBodyLineLikeAFormatLineThatTheConversionChangesRefusesTheSave(t *testing.T) {
	defer testID(t, "dg6mj")
	nov20 := int64(1795176000) // 2026-11-20 12:00
	rows := []struct {
		text  string
		mtime int64
		from  string
		line  int
	}{
		// A plain load's rows were stamped 2.0, which is ignored since 2026120908123388, so at a recent mtime nothing is older.
		// {"## SHCL format 2.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", nov20, "", 3},
		// {"## SHCL format 2.0\nr: ~~~\n\t## SHCL format 2.0 is the old one\n~~~\n\t~~~\nx: 1\n", nov20, "", 3},
		// {"## SHCL format 2.0\nr: ~~~\n\t# Format 2\n~~~\n\t~~~\nx: 1\n", nov20, "", 3},
		{"## SHCL format 3.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", nov20, "2.0", 3},
		{"## SHCL format 3.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", nov20, "1.0", 3},
	}
	f := filepath.Join(t.TempDir(), "m.shcl")
	for _, r := range rows {
		at := fmt.Sprintf("%q from %q", r.text, r.from)
		if err := os.WriteFile(f, []byte(r.text), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(f, time.Unix(r.mtime, 0), time.Unix(r.mtime, 0)); err != nil {
			t.Fatal(err)
		}
		doc, _, err := LoadFileOpts(f, Standard, LoadOptions{Migrate: r.from != "", From: r.from})
		if err != nil {
			t.Fatalf("%s: %v", at, err)
		}
		if r.from == "" {
			mtime := r.mtime
			if line, ok := UnconvertedLine(r.text, &mtime); line != r.line || !ok {
				t.Errorf("%s: UnconvertedLine %d %v, want %d", at, line, ok, r.line)
			}
		} else {
			var named []int
			for _, d := range doc.Diagnostics() {
				if d.Code == "E031" {
					named = append(named, d.Line)
				}
			}
			if len(named) == 0 || named[0] != r.line {
				t.Errorf("%s: E031 on %v, want %d first", at, named, r.line)
			}
		}
		var old *SaveOldFormat
		if _, err := doc.SaveFileWith(f, SaveOptions{}); !errors.As(err, &old) || old.Line != r.line {
			t.Errorf("%s: save %v", at, err)
		}
		if b, _ := os.ReadFile(f); string(b) != r.text {
			t.Errorf("%s: file now %q", at, b)
		}
	}
}

// A save of a document loaded from a file found to be an older format, one the upgrade without from would convert, refuses with *SaveOldFormat and names the line, rather than putting this format's stamp over lines it never converted. So does ToTextKeepLines, and no save option overrides it. After a load with Migrate, only a line the upgrade with the same from names does. A file the upgrade leaves, or only restamps, saves as before, and so does a parse (2026120215010501). Same rows in every runner: text, mtime, the load (0 plain, 1 KeepLines, 2 Migrate, 3 Migrate and KeepLines), and the line named, 0 for none.
func TestASaveOfAnOlderFormatFileRefusesAndNamesTheLine(t *testing.T) {
	defer testID(t, "dg4h3")
	v20 := int64(1787227200)  // 2026-08-20 12:00
	a37 := int64(1791201600)  // 2026-10-05 12:00
	e9ef := int64(1792497600) // 2026-10-20 12:00
	a65 := int64(1793534400)  // 2026-11-01 12:00
	dec1 := int64(1796126400) // 2026-12-01 12:00
	idx := "srv:\n\t- web\nsrv(0).tls: on\nb: 1\n"
	rows := []struct {
		text  string
		mtime int64
		load  int
		line  int
	}{
		// The rows stamped 2.0 or with a pin are out: such a stamp is ignored since 2026120908123388.
		// {"## SHCL format 2.0\na: x, y\nb: 1\n", dec1, 0, 2},
		// {"## SHCL format 2.0\na: x, y\nb: 1\n", dec1, 1, 2},
		{"a: x, y\nb: 1\n", v20, 0, 1},
		// {"## SHCL format 3.0-a37\na: x, y\nb: 1\n", dec1, 1, 2},
		// {"## SHCL format 2.0\np: a,b\nq: x, y\n", dec1, 0, 2},
		// {"##    Format   2\nb: 1\na: x, y\n", dec1, 1, 3},
		{"b: 1\na: \"x\\ty\"\n", a37, 0, 2},
		{idx, e9ef, 0, 3},
		{idx, e9ef, 2, 3},
		{idx, e9ef, 3, 3},
		{idx, a65, 1, 0},
		// {"## SHCL format 2.0\np: a\nb: 1\n", dec1, 1, 0},
		{"p: a\nb: 1\n", v20, 0, 0},
		{"a: x, y\nb: 1\n## SHCL format 3.0\n", v20, 1, 0},
		{"a: x, y\nb: 1\n", dec1, 0, 0},
		{"##    Format   3\nsrv:\n\t- web\nsrv(0).tls: on\nb: 1\n", dec1, 0, 0},
		{"##    Format   3\nsrv:\n\t- web\nsrv(0).tls: on\nb: 1\n", e9ef, 1, 4},
		{"a: x, y\nb: 1\n", v20, 2, 0},
		{"a: x, y\nb: 1\n", v20, 3, 0},
		// {"## SHCL format 2.0\np: a,b\nb: 1\n", dec1, 3, 0},
	}
	f := filepath.Join(t.TempDir(), "f.shcl")
	put := func(text string, mtime int64) {
		if err := os.WriteFile(f, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(f, time.Unix(mtime, 0), time.Unix(mtime, 0)); err != nil {
			t.Fatal(err)
		}
	}
	for _, r := range rows {
		at := fmt.Sprintf("%q at %d, load %d", r.text, r.mtime, r.load)
		if r.load < 2 {
			mtime := r.mtime
			if line, ok := UnconvertedLine(r.text, &mtime); line != r.line || ok != (r.line != 0) {
				t.Errorf("%s: UnconvertedLine %d %v, want %d", at, line, ok, r.line)
			}
		}
		put(r.text, r.mtime)
		doc, _, _ := LoadFileOpts(f, Standard, LoadOptions{KeepLines: r.load%2 == 1, Migrate: r.load >= 2})
		if st := doc.SetInt("b", 2); st != SetOk {
			t.Fatalf("%s: set %v", at, st)
		}
		if r.line == 0 {
			if _, _, err := doc.ToTextKeepLines(); err != nil {
				t.Errorf("%s: text call %v", at, err)
			}
			if _, err := doc.SaveFileKeepLines(f); err != nil {
				t.Errorf("%s: save %v", at, err)
			}
			if b, _ := os.ReadFile(f); !strings.Contains(string(b), "b: 2") {
				t.Errorf("%s: wrote %q", at, b)
			}
			continue
		}
		var old *SaveOldFormat
		if _, _, err := doc.ToTextKeepLines(); !errors.As(err, &old) || old.Line != r.line || old.Path != "" {
			t.Errorf("%s: text call %v", at, err)
		}
		for _, how := range []SaveOptions{{}, {KeepLines: true}, {Lossy: true, Force: true}, {Banner: true}} {
			old = nil
			if _, err := doc.SaveFileWith(f, how); !errors.As(err, &old) || old.Line != r.line || old.Path != f {
				t.Errorf("%s, %+v: save %v", at, how, err)
			}
		}
		doc.SetBanner(false)
		old = nil
		if err := doc.SaveFile(f); !errors.As(err, &old) || old.Line != r.line {
			t.Errorf("%s: save after banner off %v", at, err)
		}
		if b, _ := os.ReadFile(f); string(b) != r.text {
			t.Errorf("%s: file now %q", at, b)
		}
		// The text holds no file, so its save is the caller's.
		pd, _ := ParseKeepLines(r.text, Loose)
		if _, _, err := pd.ToTextKeepLines(); err != nil {
			t.Errorf("%s: parse's text call %v", at, err)
		}
	}
	// The upgrade the message names converts it, and the save then goes.
	put("## SHCL format 2.0\na: x, y\nb: 1\n", dec1)
	if _, err := UpgradeFile(f, "", false); err != nil {
		t.Fatal(err)
	}
	doc, _, _ := LoadFileKeepLines(f, Standard)
	doc.SetInt("b", 2)
	if kept, err := doc.SaveFileKeepLines(f); !kept || err != nil {
		t.Fatalf("save after upgrade: %v %v", kept, err)
	}
	if b, _ := os.ReadFile(f); !strings.Contains(string(b), "\na: [x, y]\nb: 2\n") {
		t.Errorf("after upgrade: %q", b)
	}
}

// A merged document has its layers' lines, so a save of it refuses as the save of a layer found to be an older format would, naming that layer's line, rather than putting this format's stamp over them. So does ToTextKeepLines, a parse merged with such a layer, and a merge of the merged document. The document's own line comes first. A layer loaded with Migrate saves as before unless its upgrade still names a line, and one this format reads saves as before (2026121611320932). Same rows in every runner: base text and mtime, layer text and mtime, whether the layer loads with Migrate, the line the merged save names, 0 for none, and the line the layer alone names.
func TestAMergeOfAnOlderFormatLayerRefusesItsSave(t *testing.T) {
	defer testID(t, "dgq7b")
	v20 := int64(1787227200)  // 2026-08-20 12:00
	dec1 := int64(1796126400) // 2026-12-01 12:00
	base := "z: 1\n## SHCL format 3.0\n"
	old := "a: x, y\nq: 2\n"
	rows := []struct {
		btext   string
		bmtime  int64
		otext   string
		omtime  int64
		migrate bool
		line    int
		lline   int
	}{
		{base, dec1, old, v20, false, 1, 1},
		{base, dec1, "q: 2\na: x, y\n", v20, false, 2, 2},
		{"b: 1\na: x, y\n", v20, old, v20, false, 2, 1},
		{base, dec1, old, v20, true, 0, 0},
		{base, dec1, old, dec1, false, 0, 0},
		{base, dec1, "srv:\n\t- web\nsrv(0).tls: on\nb: 1\n", 1792497600, true, 3, 3},
	}
	dir := t.TempDir()
	f := filepath.Join(dir, "base.shcl")
	g := filepath.Join(dir, "over.shcl")
	fresh := filepath.Join(dir, "fresh.shcl")
	put := func(path, text string, mtime int64) {
		if err := os.WriteFile(path, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(path, time.Unix(mtime, 0), time.Unix(mtime, 0)); err != nil {
			t.Fatal(err)
		}
	}
	for _, r := range rows {
		at := fmt.Sprintf("%q at %d, %q at %d, migrate %v", r.btext, r.bmtime, r.otext, r.omtime, r.migrate)
		put(f, r.btext, r.bmtime)
		put(g, r.otext, r.omtime)
		os.Remove(fresh)
		doc, _ := LoadFile(f)
		over, _, _ := LoadFileOpts(g, Standard, LoadOptions{Migrate: r.migrate})
		doc.Merge(over)
		parsed := Parse("")
		parsed.Merge(over)
		twice := Parse("")
		twice.Merge(doc)
		if r.line == 0 {
			if _, _, err := doc.ToTextKeepLines(); err != nil {
				t.Errorf("%s: text call %v", at, err)
			}
			if err := doc.SaveFile(f); err != nil {
				t.Errorf("%s: save %v", at, err)
			}
			if err := parsed.SaveFile(fresh); err != nil {
				t.Errorf("%s: parse's save %v", at, err)
			}
			continue
		}
		var old *SaveOldFormat
		if _, _, err := doc.ToTextKeepLines(); !errors.As(err, &old) || old.Line != r.line || old.Path != "" {
			t.Errorf("%s: text call %v", at, err)
		}
		old = nil
		if err := doc.SaveFile(f); !errors.As(err, &old) || old.Line != r.line || old.Path != f {
			t.Errorf("%s: save %v", at, err)
		}
		if b, _ := os.ReadFile(f); string(b) != r.btext {
			t.Errorf("%s: file now %q", at, b)
		}
		for i, d := range []*Document{parsed, twice} {
			want := r.lline
			if i == 1 {
				want = r.line
			}
			old = nil
			if err := d.SaveFile(fresh); !errors.As(err, &old) || old.Line != want {
				t.Errorf("%s, %d: save %v", at, i, err)
			}
			if _, err := os.Lstat(fresh); err == nil {
				t.Errorf("%s, %d: wrote %s", at, i, fresh)
			}
		}
	}
}

// upgradeNames checks each row's text upgraded at its mtime and from names the lines given and writes nothing, and a load with Migrate loses a value exactly when a line is named.
func upgradeNames(t *testing.T, rows []upgradeNamesRow) {
	t.Helper()
	f := filepath.Join(t.TempDir(), "f.shcl")
	for _, r := range rows {
		at := r.mtime
		up := UpgradeDated(r.text, &at, r.from, false)
		if !reflect.DeepEqual(up.ErrorsLeft, r.lines) && !(len(up.ErrorsLeft) == 0 && len(r.lines) == 0) {
			t.Errorf("%q at %d from %q: ErrorsLeft %v, want %v\n%s", r.text, r.mtime, r.from, up.ErrorsLeft, r.lines, up.Text)
		}
		if len(r.lines) != 0 && (up.Current || up.Text != r.text) {
			t.Errorf("%q at %d from %q: current %v, text %q", r.text, r.mtime, r.from, up.Current, up.Text)
		}
		if err := os.WriteFile(f, []byte(r.text), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(f, time.Unix(at, 0), time.Unix(at, 0)); err != nil {
			t.Fatal(err)
		}
		doc, _, _ := LoadFileOpts(f, Standard, LoadOptions{Migrate: true, From: r.from})
		if (doc.LostCount() > 0) != (len(r.lines) != 0) {
			t.Errorf("load of %q at %d from %q: lost %d", r.text, r.mtime, r.from, doc.LostCount())
		}
	}
}

type upgradeNamesRow struct {
	text  string
	mtime int64
	from  string
	lines []int
}

// A field the old formats bound through an index selector after a `*` or `-` list, or indented under the item, is E001 now and binds nothing, at the top level or under a parent. In a file found to be older than 3.0-9ef the upgrade writes nothing and names the line, as with from, and a load with Migrate counts it lost (2026120110525687). The same in a file found to be 3.0-9ef, which kept such a field with an E001, but not in one from 3.0-a65 on (2026120118015517). Same rows in every runner.
func TestUpgradeRefusesAFieldAnIndexOrAnItemHeld(t *testing.T) {
	defer testID(t, "dg2b3")
	v10 := int64(1784548800)  // 2026-07-20 12:00
	v20 := int64(1787227200)  // 2026-08-20 12:00
	a37 := int64(1791201600)  // 2026-10-05 12:00
	e9ef := int64(1792497600) // 2026-10-20 12:00
	a65 := int64(1793534400)  // 2026-11-01 12:00
	idx := "srv:\n\t- web\nsrv(0).tls: on\n"
	under := "x:\n\t* a\n\t\tc: 1\n\t\td: 2\n"
	upgradeNames(t, []upgradeNamesRow{
		{"srv:\n\t* web\nsrv[0].tls: on\n", v20, "", []int{3}},
		{"srv:\n\t- web\nsrv[0].tls: on\n", v20, "", []int{3}},
		{"x:\n\t* a\nx[0].c: 1\n", a37, "", []int{3}},
		{"a:\n\tsrv:\n\t\t* web\n\tsrv[0].tls: on\n", v20, "", []int{4}},
		{"srv:\n\t* web\nsrv[0].tls: on\n", v20, "2.0", []int{3}},
		{under, v20, "", []int{3, 4}},
		{under, v10, "", []int{3, 4}},
		{under, a37, "", []int{3, 4}},
		{"x:\n\t- a\n\t\tc: 1\n\t\td: 2\n", v20, "", []int{3, 4}},
		{"x:\n\t- a\n\t\tc: 1\n\t\t\td: 2\n", v20, "", []int{3}},
		{under, v20, "2.0", []int{3, 4}},
		{"x:\n\t- a\n\t\tc: 1\n", e9ef, "", []int{3}},
		{"x:\n\t* a\ny.c: 1\n", v20, "", nil},
		{idx, e9ef, "", []int{3}},
		{idx, e9ef, "3.0-9ef", []int{3}},
		{idx, a65, "3.0-9ef", []int{3}},
		{"x:\n\t- a\n\tc: 1\n\td: 2\n", e9ef, "", []int{3, 4}},
		{idx, a65, "", nil},
		{idx, a65, "3.0-a65", nil},
		{"x:\n\t- a\ny: 1\n", e9ef, "", nil},
	})
}

// A value selector that makes the instance a scalar folds into, as `servers[web].port: 80` beside `* web`, holds the leaf's value on its line, not the instance's. The fold leaves it, and the upgrade writes nothing and names the line, with from or without, and a load with Migrate counts it lost. A dotted line whose last name is the scalar still folds (2026120111534761). Same rows in every runner.
func TestUpgradeRefusesAFoldOntoASelectorLine(t *testing.T) {
	defer testID(t, "dg2b7")
	v20 := int64(1787227200)  // 2026-08-20 12:00
	a37 := int64(1791201600)  // 2026-10-05 12:00
	dec1 := int64(1796126400) // 2026-12-01 12:00
	sel := "servers:\n\t* web\nservers[web].port: 80\n"
	upgradeNames(t, []upgradeNamesRow{
		{sel, dec1, "", []int{3}},
		{sel, a37, "", []int{3}},
		{sel, dec1, "2.0", []int{3}},
		{sel, v20, "", []int{3}},
		{"servers:\n\t* web\nservers(web).port: 80\n", a37, "3.0-a37", []int{3}},
		{"servers:\n\t* web\nservers[web].port: 80\nservers[web].host: h\n", a37, "", []int{3}},
		{"x:\n\t* a\nx[a].c.d: 7\n", a37, "", []int{3}},
		{"p:\n\tx:\n\t\t* a\np.x[a].c: 7\n", a37, "", []int{4}},
	})
	up := Upgrade("p.x: a\np:\n\tx:\n\t\t* a\n", "2.0", false)
	if len(up.ErrorsLeft) != 0 || !strings.HasPrefix(up.Text, "p.x: [a]\n") {
		t.Errorf("dotted fold: %v %q", up.ErrorsLeft, up.Text)
	}
}

// TestUpgradeFrom1xOr2xKeepsARawBodyAndAnOpenQuoteAsRead: 1.0 to 2.0 took
// the indent shared by a raw body's lines off each line, where now only the
// closing fence's comes off. 1.x blanked a line of blanks, and 2.0 took off
// what such a line shares with that indent. They closed a block on a fence
// run with any White_Space at its edges, and a quote in a piece that never
// closes kept the rest of the line in the piece. The step out of each writes
// the text it read (2026112008173348, 2026112008173388). Same rows in every
// runner.
func TestUpgradeFrom1xOr2xKeepsARawBodyAndAnOpenQuoteAsRead(t *testing.T) {
	defer testID(t, "dfjbh")
	text := "r:\n\t```\n\t  line1\n\t   \n\n\t \n\t  line2\n\t```\nu: ~~~\n\t  x\n\t~~~\u2028\no: don't, stop\n"
	tail := "\tline2\n\t```\nu: ~~~\n\tx\n\t~~~\no: \"don't, stop\"\n"
	for _, c := range []struct{ from, blanks string }{{"1.0", "\n\n\n"}, {"1.1", "\n\n\n"}, {"2.0", "\t \n\n\n"}} {
		up := Upgrade(text, c.from, false)
		want := withStamp("r:\n\t```\n\tline1\n" + c.blanks + tail)
		if up.Text != want || up.Lost != 0 || up.Ambiguous != 0 {
			t.Errorf("from %s: got %q lost %d ambiguous %d, want %q", c.from, up.Text, up.Lost, up.Ambiguous, want)
		}
	}
	// Migrate's own read keeps a body as typed, as the 2.x builds after 2.0
	// read it.
	if m := Migrate(text, ""); !strings.HasPrefix(m.Text, "r:\n\t```\n\t  line1\n\t   \n\n\t \n\t  line2\n") {
		t.Errorf("migrate: %q", m.Text)
	}
}

// TestMigrateCountsARawBody2xReadOtherwise: without from or a Format line, a
// raw body that 1.0, 1.1 or 2.0 read otherwise, with its shared indent taken
// off or closed on a fence run with a Unicode blank at its edge, reads two
// ways, since the 2.x builds after 2.0 read it as these rules do. It stays as
// typed, counts as ambiguous, and the file is unfinished. A body every format
// read alike, as 2.0's fmt wrote it, doesn't count, and from still rewrites it
// (2026112013244228). Same rows in every runner.
func TestMigrateCountsARawBody2xReadOtherwise(t *testing.T) {
	defer testID(t, "dfjnd")
	indented := "q: ~~~sql\n  SELECT 1\n    FROM t\n~~~\nport: 80\n"
	flush := "q: ~~~sql\nSELECT 1\n  FROM t\n~~~\nport: 80\n"
	// Each comes back as typed, and only one that counts nothing is stamped.
	for _, c := range []struct {
		text      string
		ambiguous int
	}{
		{indented, 1},
		{"a:\n\t```\n\t\tx\n\t```\nb: ~~~\n y\n~~~\n", 2},
		{"u: ~~~\n\tx\n~~~\u2028\nport: 80\n", 1},
		{flush, 0},
	} {
		stamped := c.text
		if c.ambiguous == 0 {
			stamped += "##    Format   3.0\n"
		}
		for _, r := range []struct {
			m    Migration
			want string
		}{{Migrate(c.text, ""), stamped}, {MigrateUnstamped(c.text, ""), c.text}} {
			if r.m.Text != r.want || r.m.Ambiguous != c.ambiguous || r.m.Unfinished != (c.ambiguous != 0) || r.m.Lost != 0 {
				t.Errorf("%q: got %q ambiguous %d unfinished %v lost %d, want %q", c.text, r.m.Text, r.m.Ambiguous, r.m.Unfinished, r.m.Lost, r.want)
			}
		}
	}
	if m := Migrate(indented, "2.0"); m.Ambiguous != 0 || m.Unfinished || !strings.HasPrefix(m.Text, flush) {
		t.Errorf("from 2.0: ambiguous %d unfinished %v %q", m.Ambiguous, m.Unfinished, m.Text)
	}
}

// TestUpgradeFrom1xToA37FoldsAScalarWithAListOfIt: 1.0 to 3.0-a37 keyed an
// instance by its strings alone, so `k: x` and a stacked list of `x` alone
// were one instance. The step out of each writes such a scalar as an array of
// one, and one with lines under it is E028 and counts as lost
// (2026112008173368). Same rows in every runner.
func TestUpgradeFrom1xToA37FoldsAScalarWithAListOfIt(t *testing.T) {
	defer testID(t, "dfjcz")
	text := "d: x\nd: x # c\nd:\n\t* x\nb:\n\t* \"y,z\"\nb: \"y,z\"\nc: x\nc:\n\t* y\n"
	want := withStamp("d: [x]\nd: [x] # c\nd:\n\t- x\nb:\n\t- \"y,z\"\nb: [\"y,z\"]\nc: x\nc:\n\t- y\n")
	for _, from := range []string{"1.0", "1.1", "2.0", "3.0-1f8", "3.0-a37"} {
		up := Upgrade(text, from, false)
		if up.Text != want || up.Lost != 0 || up.Ambiguous != 0 {
			t.Errorf("from %s: got %q lost %d ambiguous %d, want %q", from, up.Text, up.Lost, up.Ambiguous, want)
		}
		doc := Parse(up.Text)
		if d, b, c := doc.Count("d"), doc.Count("b"), doc.Count("c"); d != 1 || b != 1 || c != 2 {
			t.Errorf("from %s: counts %d %d %d, want 1 1 2", from, d, b, c)
		}
	}
	if m := Migrate("p: a\n\tq: y\np:\n\t* a\n", "1.1"); m.Lost != 1 || !strings.HasPrefix(m.Text, "p: [a]\n") {
		t.Errorf("lines under it: lost %d, %q", m.Lost, m.Text)
	}
	// Migrate's own read of a file that may be 3.0 leaves it.
	if m := Migrate("d: x\nd:\n\t- x\n", ""); !strings.HasPrefix(m.Text, "d: x\n") {
		t.Errorf("migrate: %q", m.Text)
	}
}

// TestALoadConvertsFromA1xOr2xFormat: a file from 1.0, 1.1 or 2.0 goes
// through the 2.x rewrite on load, with each format's own reads where they
// differ. 1.x keyed a quoted name by its text as typed and 2.0 resolved it,
// 1.x matched a quoted selector against an array's display form too, and 1.0
// matched a selector's backslash pair as typed. A line the step can't be sure
// of stays as typed and counts as lost (2026111917071578). Same rows in every
// runner.
func TestALoadConvertsFromA1xOr2xFormat(t *testing.T) {
	defer testID(t, "dfhes")
	f := filepath.Join(t.TempDir(), "f.shcl")
	const (
		jul20 = 1784505600 // 2026-07-20, to 1.0
		aug6  = 1785974400 // 2026-08-06, to 1.1
		sep1  = 1788220800 // 2026-09-01, to 2.0
	)
	text := "\"a\\\"b\": 1\n" +
		"'a\"b': 2\n" +
		"\"c\\td\": 3\n" +
		"s: q\n" +
		"s[\"q\\\"r\"].h: 1\n" +
		"x: a, b\n" +
		"x[\"a, b\"].h: 1\n"
	mid := "\"c\\td\": 3\ns: q\n"
	// 2.0 read `"c\td"` with a tab, which reads clean as text now, so the
	// file could be a 3.0 one, and it stays, counted lost, and the save refuses (2026120219214186).
	cases := []struct {
		mtime      int64
		head, tail string
		lost       int
	}{
		{jul20, "'a\\\"b': 1\n'a\"b': 2\n", "s[\"q\\\"r\"].h: 1\nx: [a, b]\nx[\"a, b\"].h: 1\n", 2},
		{aug6, "'a\\\"b': 1\n'a\"b': 2\n", "s('q\"r').h: 1\nx: [a, b]\nx[\"a, b\"].h: 1\n", 1},
		{sep1, "'a\"b': 1\n'a\"b': 2\n", "s('q\"r').h: 1\nx: [a, b]\nx(\"a, b\").h: 1\n", 1},
	}
	for _, c := range cases {
		if err := os.WriteFile(f, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
		at := time.Unix(c.mtime, 0)
		if err := os.Chtimes(f, at, at); err != nil {
			t.Fatal(err)
		}
		opts := LoadOptions{KeepLines: true, Migrate: true}
		doc, _, err := LoadFileOpts(f, Standard, opts)
		if err != nil {
			t.Fatal(err)
		}
		want := c.head + mid + c.tail
		got, _, err := doc.ToTextKeepLines()
		var old *SaveOldFormat
		if c.mtime == sep1 && errors.As(err, &old) && old.Line == 3 {
			got, err = withStamp(want), nil
		}
		if err != nil || got != withStamp(want) || doc.LostCount() != c.lost {
			t.Errorf("at %d: gave %q, lost %d, %v; want %q, lost %d", c.mtime, got, doc.LostCount(), err, withStamp(want), c.lost)
		}
		// Upgrade writes nothing over the name that reads 2 ways.
		mtime := c.mtime
		up := UpgradeDated(text, &mtime, "", false)
		madeText, madeLost, madeAmb := withStamp(want), c.lost, 0
		if c.mtime == sep1 {
			madeText, madeLost, madeAmb = text, 0, 1
		}
		if up.Text != madeText || up.Lost != madeLost || up.Ambiguous != madeAmb {
			t.Errorf("upgrade at %d: gave %q, lost %d, ambiguous %d; want %q, %d, %d", c.mtime, up.Text, up.Lost, up.Ambiguous, madeText, madeLost, madeAmb)
		}
		if c.mtime != sep1 {
			continue
		}
		// fromV2 takes it as 2.0 too, and says it isn't a 3.0 one.
		up = UpgradeDated(text, nil, "2.0", false)
		wantV2 := withStamp(strings.Replace(want, "\"c\\td\"", "\"c◉TAB◉d\"", 1))
		if up.Text != wantV2 || up.Lost != 0 {
			t.Errorf("fromV2: gave %q, lost %d; want %q", up.Text, up.Lost, wantV2)
		}
	}
}

// TestAnUpgradeConvertsFromTheFormatItsMtimeGives: Upgrade and UpgradeFile
// find the format as the load does, with the file's mtime, and make over only
// a file whose steps to this format rewrite anything. One from 3.0-9ef on is
// current, its error kept as typed (2026111908444554). Same rows in every
// runner.
func TestAnUpgradeConvertsFromTheFormatItsMtimeGives(t *testing.T) {
	defer testID(t, "dfh0f")
	f := filepath.Join(t.TempDir(), "f.shcl")
	const (
		aug6  = 1785974400 // 2026-08-06, to 1.1
		oct20 = 1792454400 // 2026-10-20, to 3.0-9ef
		nov10 = 1794268800 // 2026-11-10, every format
		y2020 = 1577836800 // before any format, so ignored
	)
	quote, fresh := "a: \"q\n", "a: '\"q'\n## SHCL format 3.0\n"
	// Text from no file reads as the newest format its tells leave.
	if !Upgrade(quote, "", false).Current {
		t.Errorf("Upgrade with no mtime made over %q", quote)
	}
	cases := []struct {
		mtime  int64
		fromV2 bool
		made   bool
	}{
		{nov10, false, false},
		{oct20, false, false},
		{y2020, false, false},
		{aug6, false, true},
		{nov10, true, true},
	}
	for _, c := range cases {
		want := quote
		if c.made {
			want = fresh
		}
		mtime := c.mtime
		up := UpgradeDated(quote, &mtime, v2From(c.fromV2), false)
		if up.Current == c.made || up.Text != want {
			t.Errorf("%d, fromV2 %v: gave %v, %q; want %q", c.mtime, c.fromV2, up.Current, up.Text, want)
		}
		if err := os.WriteFile(f, []byte(quote), 0o644); err != nil {
			t.Fatal(err)
		}
		at := time.Unix(c.mtime, 0)
		if err := os.Chtimes(f, at, at); err != nil {
			t.Fatal(err)
		}
		up, err := UpgradeFile(f, v2From(c.fromV2), false)
		if err != nil || up.Current == c.made {
			t.Errorf("file at %d, fromV2 %v: current %v, %v", c.mtime, c.fromV2, up.Current, err)
		}
		if b, err := os.ReadFile(f); err != nil || string(b) != want {
			t.Errorf("file at %d, fromV2 %v: holds %q, %v; want %q", c.mtime, c.fromV2, b, err, want)
		}
		if c.made {
			_ = os.Remove(up.Backup)
		}
	}
}

// TestAnUpgradeReadsABeta1StampAsTheLoadDoes: a file stamped beta1's
// `Format 3` names only a major, so Upgrade finds its format as the load
// does, with the mtime and the tells, and makes it over by that format's
// steps. `3.0` settles it, and a pin's stamp is ignored (2026120908123388). fromV2 still takes
// the file as 2.x (2026111912330681). Same rows in every runner.
func TestAnUpgradeReadsABeta1StampAsTheLoadDoes(t *testing.T) {
	defer testID(t, "dfh8a")
	const (
		oct10 = int64(1791590400) // 2026-10-10, to 3.0-a37
		nov10 = int64(1794268800) // 2026-11-10, every format
	)
	tab := "a: \"x\\ty\"\n"
	beta := tab + "##    Format   3\n"
	made := "a: \"x\u25c9TAB\u25c9y\"\n" + StampLine + "\n"
	at := func(m int64) *int64 { return &m }
	// The text, the mtime, fromV2, and the text Upgrade gives, which is the
	// input when it's current.
	cases := []struct {
		text   string
		mtime  *int64
		fromV2 bool
		want   string
	}{
		{beta, nil, false, beta},
		{beta, at(nov10), false, beta},
		{beta, at(oct10), false, made},
		{beta, at(oct10), true, beta},
		// A pin's stamp is ignored since 2026120908123388, so it no longer settles the format.
		// {tab + "## SHCL format 3.0-a37\n", nil, false, made},
		{tab + StampLine + "\n", at(oct10), false, tab + StampLine + "\n"},
		{tab + "##    Format   3.0\n", at(oct10), false, tab + "##    Format   3.0\n"},
		// A pin that rewrites nothing leaves the file as it was.
		{"a: 1\n##    Format   3\n", at(oct10), false, "a: 1\n##    Format   3\n"},
		// A line the pin refused stays as typed, as on load.
		{"o: \"open\n##    Format   3\n", at(oct10), false, "o: \"open\n" + StampLine + "\n"},
	}
	for _, c := range cases {
		up := UpgradeDated(c.text, c.mtime, v2From(c.fromV2), false)
		if up.Current != (c.want == c.text) || up.Text != c.want {
			t.Errorf("%q at %v, fromV2 %v: gave %v, %q; want %q", c.text, c.mtime, c.fromV2, up.Current, up.Text, c.want)
		}
	}
	f := filepath.Join(t.TempDir(), "f.shcl")
	for _, c := range []struct {
		mtime int64
		want  string
	}{{nov10, beta}, {oct10, made}} {
		if err := os.WriteFile(f, []byte(beta), 0o644); err != nil {
			t.Fatal(err)
		}
		tm := time.Unix(c.mtime, 0)
		if err := os.Chtimes(f, tm, tm); err != nil {
			t.Fatal(err)
		}
		up, err := UpgradeFile(f, "", false)
		if err != nil || up.Current != (c.want == beta) {
			t.Errorf("file at %d: current %v, %v", c.mtime, up.Current, err)
		}
		if b, err := os.ReadFile(f); err != nil || string(b) != c.want {
			t.Errorf("file at %d: holds %q, %v; want %q", c.mtime, b, err, c.want)
		}
		if !up.Current {
			_ = os.Remove(up.Backup)
		}
	}
}

// TestAFileWhoseStampMtimeAndContentDisagreeLoadsAndUpgradesByItsRead: a file
// whose stamp, mtime and content disagree loads and upgrades by the format
// FindFormat gives it, with the mtime pinned on the file. Rust's
// a_file_whose_stamp_mtime_and_content_disagree_loads_and_upgrades_by_its_read
// has the same rows.
func TestAFileWhoseStampMtimeAndContentDisagreeLoadsAndUpgradesByItsRead(t *testing.T) {
	defer testID(t, "dfj9m")
	dir := t.TempDir()
	const (
		sep1  = 1788220800 // 2026-09-01
		oct10 = 1791590400 // 2026-10-10
		nov20 = 1795132800 // 2026-11-20
		y2020 = 1577836800 // before any format
	)
	ct := "a: 1, 2\nb: \"x\\ty\"\n"
	tab := "b: \"x\\ty\"\n"
	made := "a: [1, 2]\nb: \"x\u25c9TAB\u25c9y\"\n"
	madeTab := "b: \"x\u25c9TAB\u25c9y\"\n"
	f3 := "##    Format   3\n"
	f30 := "##    Format   3.0\n"
	// The text, its mtime, what upgrade gives, which is the text when
	// current, and empty when it refuses, and what the load keeps, with its
	// errors.
	cases := []struct {
		text     string
		mtime    int64
		upgraded string
		loaded   string
		errors   string
	}{
		// 2.0 by one second, so the escape reads 2 ways and upgrade
		// refuses, and from 3.0-1f8 on, a pin's escape. The load says so, and its save refuses (2026120219214186).
		{ct, 1790121599, "", "a: [1, 2]\n" + tab + StampLine + "\n", "E031@2"},
		{ct, 1790121600, withStamp(made), withStamp(made), ""},
		// A whole stamp beats the mtime and the tells. A 2.0 or pin stamp is ignored since 2026120908123388, so its rows are out.
		// {ct + "## SHCL format 2.0\n", nov20, withStamp(made), withStamp(made), ""},
		{withStamp(ct), sep1, withStamp(ct), withStamp(ct), "E026@1"},
		// {"a:\n\t- x\n## SHCL format 2.0\n", nov20, "a:\n\t- x\n## SHCL format 2.0\n", withStamp("a:\n\t- x\n"), ""},
		// {"a: [1, 2]\n## SHCL format 3.0-a37\n", nov20, "a: [1, 2]\n## SHCL format 3.0-a37\n", withStamp("a: [1, 2]\n"), ""},
		// A tie goes to 3.0, and one line more to 3.0-a37.
		{ct + "c:\n\t- x\n", nov20, ct + "c:\n\t- x\n", withStamp(ct + "c:\n\t- x\n"), "E026@1"},
		{ct + "c:\n\t- x\nd: 3, 4\n", nov20, withStamp(made + "c:\n\t- x\nd: [3, 4]\n"), withStamp(made + "c:\n\t- x\nd: [3, 4]\n"), ""},
		// beta1's stamp, then 3.0-a37 or 3.0-9ef by one second, and an mtime
		// older than the stamp, which is ignored.
		{tab + f3, 1791849599, withStamp(madeTab), madeTab + f30, ""},
		{tab + f3, 1791849600, tab + f3, tab + f30, ""},
		{tab + f3, sep1, tab + f3, tab + f30, ""},
		// Brackets read as 3.0, so a tab 3.0-a37 wrote stays a backslash.
		{"a: [1, 2]\n" + tab, nov20, "a: [1, 2]\n" + tab, withStamp("a: [1, 2]\n" + tab), ""},
		// An mtime before any format is ignored.
		{tab, y2020, tab, withStamp(tab), ""},
		{tab, oct10, withStamp(madeTab), withStamp(madeTab), ""},
		// A Format 1 line is ignored since 2026120908123388, so its row is out.
		// {"a: 1, 2\n##    Format   1\n", nov20, withStamp("a: [1, 2]\n"), "a: [1, 2]\n" + f30, ""},
	}
	opts := LoadOptions{KeepLines: true, Migrate: true}
	for i, c := range cases {
		mtime := c.mtime
		want := c.upgraded
		if want == "" {
			want = c.text
		}
		up := UpgradeDated(c.text, &mtime, "", false)
		if up.Current != (c.upgraded == c.text) || up.Text != want {
			t.Errorf("%q at %d: gave %v, %q; want %q", c.text, c.mtime, up.Current, up.Text, want)
		}
		f := filepath.Join(dir, fmt.Sprintf("f%d.shcl", i))
		if err := os.WriteFile(f, []byte(c.text), 0o644); err != nil {
			t.Fatal(err)
		}
		tm := time.Unix(mtime, 0)
		if err := os.Chtimes(f, tm, tm); err != nil {
			t.Fatal(err)
		}
		doc, _, _ := LoadFileOpts(f, Standard, opts)
		var errs []string
		for _, d := range doc.Diagnostics() {
			if d.Severity == SeverityError {
				errs = append(errs, fmt.Sprintf("%s@%d", d.Code, d.Line))
			}
		}
		got, _, err := doc.ToTextKeepLines()
		// A line that reads 2 ways keeps the save from going.
		var old *SaveOldFormat
		if errors.As(err, &old) && c.errors == fmt.Sprintf("E031@%d", old.Line) {
			got, err = c.loaded, nil
		}
		if err != nil || got != c.loaded || strings.Join(errs, " ") != c.errors {
			t.Errorf("load of %q at %d: %q, %v, %v; want %q, %q", c.text, c.mtime, got, errs, err, c.loaded, c.errors)
		}
		// A text that reads 2 ways is refused, and the file stays.
		fu, err := UpgradeFile(f, "", false)
		if (err == nil) != (c.upgraded != "") || (err == nil && fu.Current != (c.upgraded == c.text)) {
			t.Errorf("upgrade_file of %q at %d: current %v, %v", c.text, c.mtime, fu.Current, err)
		}
		if b, err := os.ReadFile(f); err != nil || string(b) != want {
			t.Errorf("upgrade_file of %q at %d: holds %q, %v; want %q", c.text, c.mtime, b, err, want)
		}
	}
}

// TestMigrateReadsFromAsUpgradeDoes: Migrate reads a caller's from as
// Upgrade does, with no mtime, and takes that format's step. A format whose
// steps rewrite nothing leaves the text alone, and a name no format has is
// refused, as dfkss checks. A pin's rewrite
// names this format whole, so a second run with the same pin leaves it alone
// (2026111919213927). Same table in every runner.
func TestMigrateReadsFromAsUpgradeDoes(t *testing.T) {
	defer testID(t, "dfhjd")
	note := "##    Format   3.0\n##    Migrated from SHCL 2.x.\n"
	sq := "b: 'C:\\temp'\n"
	sqMade := "b: \"C:\u25c9TAB\u25c9emp\"\n" + note
	tab := "a: \"x\\ty\"\n"
	tabMade := "a: \"x\u25c9TAB\u25c9y\"\n##    Format   3.0\n"
	// The text, from, and the text Migrate gives, which is the input when
	// it's current.
	cases := [][3]string{
		{sq, "2.0", sqMade},
		{sq, "1", sqMade},
		{sq, "3.0", sq},
		{sq, "3.0-9ef", sq},
		{tab, "3.0-a37", tabMade},
		{tab, "3.0-231", tabMade},
		{tabMade, "3.0-a37", tabMade},
		{sqMade, "2.0", sqMade},
	}
	for _, c := range cases {
		m := Migrate(c[0], c[1])
		if m.Current != (c[2] == c[0]) || m.Text != c[2] {
			t.Errorf("%q, from %s: current %v, got %q, want %q", c[0], c[1], m.Current, m.Text, c[2])
		}
	}
	if got, want := MigrateUnstamped(tab, "3.0-a37").Text, "a: \"x\u25c9TAB\u25c9y\"\n"; got != want {
		t.Errorf("got %q, want %q", got, want)
	}
}

// TestMigrateSaysWhenItCouldNotFinish: Migrate says when the migration
// couldn't finish, so a program that writes the version line itself after
// MigrateUnstamped can leave it off: a raw block that never closes, or
// ambiguous pieces, which is when Migrate leaves its own off
// (2026111014552300). Same rows in every runner.
func TestMigrateSaysWhenItCouldNotFinish(t *testing.T) {
	defer testID(t, "dfj8d")
	open := "notes: ```\nnever closed\n"
	closed := "notes: ```\nclosed\n```\n"
	sq := "b: 'C:\\temp'\n"
	// The text, from, and whether the migration finishes.
	cases := []struct {
		text, from string
		finishes   bool
	}{
		{open, "2.0", false},
		{open, "", false},
		{"p: a,b\n", "", false},
		{closed, "2.0", true},
		{closed, "", true},
		{sq, "2.0", true},
		{sq, "3.0", true},
	}
	for _, c := range cases {
		bare, full := MigrateUnstamped(c.text, c.from), Migrate(c.text, c.from)
		if bare.Unfinished != !c.finishes || full.Unfinished != !c.finishes {
			t.Errorf("%q, from %q: unfinished %v and %v", c.text, c.from, bare.Unfinished, full.Unfinished)
		}
		if strings.Contains(full.Text, FormatLineHead) != (c.finishes && !full.Current) {
			t.Errorf("%q, from %q: %q", c.text, c.from, full.Text)
		}
	}
}

// TestACallerNamesTheFormatWithFrom: a caller's from names the format a file
// was written in, by a name in FormatNames or a major alone, in place of its
// stamp and what FindFormat reads off it, in Upgrade and the load. A name no
// format has is refused, as dfkss checks. A file
// stamped this format whole is what a told upgrade writes, so a second run
// leaves it alone (2026111918111481). Same rows in every runner.
func TestACallerNamesTheFormatWithFrom(t *testing.T) {
	defer testID(t, "dfhh0")
	const (
		oct10 = int64(1791590400) // 2026-10-10, to 3.0-a37
		nov10 = int64(1794268800) // 2026-11-10, every format
	)
	// An escape to 2.0, and text from 3.0-1f8 on.
	sq := "b: 'C:\\temp'\n"
	sqMade := withStamp("b: \"C:\u25c9TAB\u25c9emp\"\n")
	// An escape to 3.0-a37, and text from 3.0-9ef on.
	tab := "a: \"x\\ty\"\n"
	tabMade := withStamp("a: \"x\u25c9TAB\u25c9y\"\n")
	pinned := tab + "## SHCL format 3.0-9ef\n"
	// The text, the mtime, from, and the text Upgrade gives, which is the
	// input when it's current.
	cases := []struct {
		text  string
		mtime int64
		from  string
		want  string
	}{
		{sq, nov10, "", sq},
		{sq, nov10, "2.0", sqMade},
		{sq, nov10, "1", sqMade},
		{sq, nov10, "3.0-a37", sq},
		{tab, nov10, "", tab},
		{tab, nov10, "3.0-a37", tabMade},
		{tab, nov10, "3.0-231", tabMade},
		{tab, nov10, "3.0-9ef", tab},
		{tab, oct10, "", tabMade},
		{tab, oct10, "3.0", tab},
		{pinned, nov10, "", pinned},
		{pinned, nov10, "3.0-a37", tabMade},
		{tabMade, nov10, "3.0-a37", tabMade},
	}
	for _, c := range cases {
		mtime := c.mtime
		up := UpgradeDated(c.text, &mtime, c.from, false)
		if up.Current != (c.want == c.text) || up.Text != c.want {
			t.Errorf("%q at %d, from %q: gave %v, %q; want %q", c.text, c.mtime, c.from, up.Current, up.Text, c.want)
		}
	}
	mtime := nov10
	if !UpgradeDated(tabMade, &mtime, "2.0", false).Current {
		t.Errorf("%q from 2.0 was made over", tabMade)
	}
	f := filepath.Join(t.TempDir(), "f.shcl")
	for _, c := range []struct {
		from string
		want string
	}{
		{"", withStamp(sq)},
		{"2.0", sqMade},
		{"3.0-a37", withStamp(sq)},
		{"1.2", withStamp(sq)},
		{"4", withStamp(sq)},
	} {
		if err := os.WriteFile(f, []byte(sq), 0o644); err != nil {
			t.Fatal(err)
		}
		tm := time.Unix(nov10, 0)
		if err := os.Chtimes(f, tm, tm); err != nil {
			t.Fatal(err)
		}
		doc, _, _ := LoadFileOpts(f, Standard, LoadOptions{KeepLines: true, Migrate: true, From: c.from})
		if got, _, err := doc.ToTextKeepLines(); err != nil || got != c.want {
			t.Errorf("load, from %q: gave %q, %v; want %q", c.from, got, err, c.want)
		}
	}
}

// TestAFromThatNamesNoFormatIsRefused: from takes a name in FormatNames or the
// major of one alone, as KnownFormat says. Any other name converts nothing,
// and each call says so: BadFrom from the text calls, UpgradeBadFrom from
// UpgradeFile, which writes nothing, and an E030 at line 0 from a load with
// Migrate, which reads the file as it is (2026112108444603). Same rows in
// every runner.
func TestAFromThatNamesNoFormatIsRefused(t *testing.T) {
	defer testID(t, "dfkss")
	for _, row := range FormatNames {
		major := strings.SplitN(row[0], ".", 2)[0]
		if !KnownFormat(row[0]) || !KnownFormat(row[1]) || !KnownFormat(major) {
			t.Errorf("KnownFormat(%q)", row[0])
		}
	}
	text := "p: a,b\nq: \"C:\\new\"\n"
	if up := Upgrade(text, "2.0", false); up.BadFrom || up.Current || up.Text == text {
		t.Errorf("from 2.0: %+v", up)
	}
	if Migrate(text, "2").BadFrom {
		t.Errorf("migrate from 2: BadFrom")
	}
	dir := t.TempDir()
	f := filepath.Join(dir, "f.shcl")
	if err := os.WriteFile(f, []byte(text), 0o644); err != nil {
		t.Fatal(err)
	}
	// Not "", which is none here.
	for _, name := range []string{"1.2", "2.0.0", "v2.0", "02", "3.1", "4", "3.0-zzz", " 2.0", "2.0\n"} {
		if KnownFormat(name) {
			t.Errorf("KnownFormat(%q)", name)
		}
		mtime := int64(1794268800)
		up := UpgradeDated(text, &mtime, name, true)
		if up.Text != text || up.Current || !up.BadFrom || up.Ambiguous != 0 || up.Lost != 0 || len(up.Diagnostics) != 0 || len(up.ErrorsLeft) != 0 {
			t.Errorf("upgrade, from %q: %+v", name, up)
		}
		if !Upgrade(text, name, false).BadFrom {
			t.Errorf("upgrade, from %q: not BadFrom", name)
		}
		for _, m := range []Migration{Migrate(text, name), MigrateUnstamped(text, name)} {
			if m.Text != text || m.Current || !m.BadFrom || !m.Unfinished || m.Ambiguous != 0 || m.Lost != 0 {
				t.Errorf("migrate, from %q: %+v", name, m)
			}
		}
		_, err := UpgradeFile(f, name, false)
		var ue *UpgradeError
		if !errors.As(err, &ue) || ue.Kind != UpgradeBadFrom || ue.Path != f || ue.From != name {
			t.Errorf("upgrade_file, from %q: %v", name, err)
		}
		if b, err := os.ReadFile(f); err != nil || string(b) != text {
			t.Errorf("upgrade_file, from %q: holds %q, %v", name, b, err)
		}
		if ents, err := os.ReadDir(dir); err != nil || len(ents) != 1 {
			t.Errorf("upgrade_file, from %q: %d entries, %v", name, len(ents), err)
		}
		opts := LoadOptions{Migrate: true, From: name}
		doc, st, err := LoadFileOpts(f, Standard, opts)
		plain, _ := LoadFile(f)
		ds := doc.Diagnostics()
		if err != nil || len(ds) == 0 || ds[0].Line != 0 || ds[0].Severity != SeverityError || ds[0].Code != "E030" {
			t.Fatalf("load, from %q: %v, %+v", name, err, ds)
		}
		pds := plain.Diagnostics()
		if len(ds[1:]) != len(pds) {
			t.Errorf("load, from %q: %+v, plain %+v", name, ds, pds)
		} else {
			for i, d := range pds {
				if ds[i+1].Line != d.Line || ds[i+1].Code != d.Code {
					t.Errorf("load, from %q: %+v, plain %+v", name, ds[i+1], d)
				}
			}
		}
		if st != FileHadErrors || doc.ToCanonical() != plain.ToCanonical() {
			t.Errorf("load, from %q: %v", name, st)
		}
		if _, _, err := LoadFileOpts(f, Strict, opts); err == nil {
			t.Errorf("strict load, from %q: no error", name)
		}
		off, _, _ := LoadFileOpts(f, Standard, LoadOptions{From: name})
		for _, d := range off.Diagnostics() {
			if d.Code == "E030" {
				t.Errorf("load without Migrate, from %q: E030", name)
			}
		}
	}
}

func TestALoadThatMigratesSavesThroughTheGuards(t *testing.T) {
	defer testID(t, "dfe4r")
	dir := t.TempDir()
	f := filepath.Join(dir, "f.shcl")
	write := func(text string) {
		t.Helper()
		if err := os.WriteFile(f, []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	read := func() string {
		t.Helper()
		b, err := os.ReadFile(f)
		if err != nil {
			t.Fatal(err)
		}
		return string(b)
	}
	load := func(opts LoadOptions) (*Document, FileStatus) {
		t.Helper()
		doc, st, err := LoadFileOpts(f, Standard, opts)
		if err != nil {
			t.Fatal(err)
		}
		return doc, st
	}
	old := "p: a,b\n# kept\nq: 1\n"
	opts := LoadOptions{KeepLines: true, Migrate: true, From: "2.0"}
	migrated := MigrateUnstamped(old, "2.0").Text
	if migrated == old {
		t.Fatalf("migrate left %q as it was", old)
	}

	// The document is the migrated text's, and the load writes nothing.
	write(old)
	doc, st := load(opts)
	if st != FileClean {
		t.Errorf("status %v", st)
	}
	if got, kept := keepText(t, doc); got != withStamp(migrated) || !kept {
		t.Errorf("kept text %q %v, want %q", got, kept, migrated)
	}
	if read() != old {
		t.Errorf("the load wrote the file")
	}
	// A save over the file it read is no change, and keeps its lines.
	if st := doc.SetInt("q", 2); st != SetOk {
		t.Fatalf("set: %v", st)
	}
	if kept, err := doc.SaveFileKeepLines(f); err != nil || !kept {
		t.Errorf("save: %v %v", kept, err)
	}
	if want := strings.Replace(withStamp(migrated), "q: 1", "q: 2", 1); read() != want {
		t.Errorf("saved %q, want %q", read(), want)
	}

	// Another program's edit since the load is refused.
	write(old)
	doc, _ = load(opts)
	write("p: x\n")
	var changed *SaveChanged
	if _, err := doc.SaveFileKeepLines(f); !errors.As(err, &changed) || changed.Path != f {
		t.Errorf("changed: %v", err)
	}
	if read() != "p: x\n" {
		t.Errorf("a refused save wrote the file")
	}

	// A newer format's file is parsed as it is, and refuses every save.
	newer := "a: 1\n\n##    Format   4\n"
	write(newer)
	doc, _ = load(opts)
	if !doc.NewerFormat() {
		t.Errorf("newer: not newer")
	}
	var tooNew *SaveTooNew
	if _, err := doc.SaveFileKeepLines(f); !errors.As(err, &tooNew) || tooNew.Path != f {
		t.Errorf("newer: %v", err)
	}
	if read() != newer {
		t.Errorf("a newer file was written")
	}

	// What Migrate counts lost is lost to a canonical save.
	lossy := "k: [x, y]\n"
	m := MigrateUnstamped(lossy, "2.0")
	if m.Lost == 0 {
		t.Fatalf("migrate lost nothing of %q", lossy)
	}
	write(lossy)
	doc, _ = load(LoadOptions{Migrate: true, From: "2.0"})
	if doc.LostCount() != m.Lost {
		t.Errorf("lost %d, want %d", doc.LostCount(), m.Lost)
	}
	var refused *SaveRefused
	if err := doc.SaveFile(f); !errors.As(err, &refused) || refused.Path != f || refused.Lost != m.Lost {
		t.Errorf("lossy: %v", err)
	}
	if read() != lossy {
		t.Errorf("a refused save wrote the file")
	}

	// Without Migrate it is LoadFile, and with it a missing file is too.
	write(old)
	plain, pst := load(LoadOptions{})
	want, wst := LoadFile(f)
	if plain.ToCanonical() != want.ToCanonical() || pst != wst {
		t.Errorf("no options: not LoadFile")
	}
	if _, st, _ := LoadFileOpts(filepath.Join(dir, "gone.shcl"), Standard, opts); st != FileNotFound {
		t.Errorf("missing: %v", st)
	}
}

// A zero-value Document is New()'s empty document: every exported method on
// one gives what it gives on New(), and none panics. The walk finds the
// methods itself, so a new one that skips ready() fails here
// (2026110613470325).
func TestAZeroValueDocumentActsAsNew(t *testing.T) {
	defer testID(t, "df38b")
	typ := reflect.TypeOf(&Document{})
	for i := 0; i < typ.NumMethod(); i++ {
		m := typ.Method(i)
		call := func(d *Document, dir string) (out []reflect.Value, panicked any) {
			defer func() { panicked = recover() }()
			args := []reflect.Value{reflect.ValueOf(d)}
			for j := 1; j < m.Type.NumIn(); j++ {
				at := m.Type.In(j)
				switch {
				case at.Kind() == reflect.String && strings.HasPrefix(m.Name, "Save") && j == 1:
					args = append(args, reflect.ValueOf(filepath.Join(dir, "x.shcl")))
				case at.Kind() == reflect.String:
					args = append(args, reflect.ValueOf("a"))
				case at == typ:
					args = append(args, reflect.ValueOf(&Document{}))
				default:
					args = append(args, reflect.Zero(at))
				}
			}
			return m.Func.Call(args), nil
		}
		zero, ref := &Document{}, New()
		got, p := call(zero, t.TempDir())
		if p != nil {
			t.Errorf("%s on a zero Document panicked: %v", m.Name, p)
			continue
		}
		want, p := call(ref, t.TempDir())
		if p != nil {
			t.Errorf("%s on New() panicked: %v", m.Name, p)
			continue
		}
		for k := range got {
			g, w := got[k].Interface(), want[k].Interface()
			if strings.HasPrefix(m.Name, "Save") {
				g, w = fmt.Sprint(g == nil), fmt.Sprint(w == nil)
			}
			if !reflect.DeepEqual(g, w) {
				t.Errorf("%s result %d: zero Document %#v, New() %#v", m.Name, k, g, w)
			}
		}
		if a, b := zero.ToCanonical(), ref.ToCanonical(); a != b {
			t.Errorf("after %s: zero Document %q, New() %q", m.Name, a, b)
		}
	}
}

// The calls the review found panicking on a zero value, a merge onto and from
// one, nil merged in, a zero schema, and reads racing on a fresh zero value
// (2026110613470325).
func TestAZeroValueDocumentTakesTheCallsThatPanicked(t *testing.T) {
	defer testID(t, "df38c")
	var d Document
	if st := d.SetString("a", "b"); st != SetOk {
		t.Fatalf("SetString on a zero Document: %v", st)
	}
	if got := d.GetStringOr("a", "x"); got != "b" {
		t.Errorf("GetStringOr after SetString: %q, want b", got)
	}
	if got := d.Strictness(); got != Standard {
		t.Errorf("Strictness: %v, want Standard", got)
	}
	d.Merge(nil)
	var over Document
	over.SetInt("n", 2)
	d.Merge(&over)
	var under Document
	under.Merge(Parse("n: 3\n"))
	if got, want := d.ToCanonical(), "a: b\nn: 2\n## SHCL format 3.0\n"; got != want {
		t.Errorf("merge from a zero Document: %q, want %q", got, want)
	}
	if got := under.GetIntOr("n", 0); got != 3 {
		t.Errorf("merge onto a zero Document: n = %d, want 3", got)
	}
	var schema Document
	if diags := Parse("a: 1\n").Validate(&schema); len(diags) != len(Parse("a: 1\n").Validate(New())) {
		t.Errorf("Validate against a zero schema: %v", diags)
	}
	var fresh Document
	var wg sync.WaitGroup
	for i := 0; i < 4; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			_ = fresh.GetStringOr("a", "")
		}()
	}
	wg.Wait()
	src, err := os.ReadFile("shcl.go")
	if err != nil {
		t.Fatal(err)
	}
	if !regexp.MustCompile(`(?m)^// .*New\(\)\.\ntype Document struct`).Match(src) {
		t.Errorf("the Document doc comment does not name New()")
	}
}

// TestASaveNamesThisFormat: every text a save writes names this format: a
// stamp is rewritten where it is, with its own head, and a text with none gets
// one as its last line. A newer format's stamp stays, and so does a kept text
// that ends in a raw block left open, which has nowhere to put one. A merge
// leaves a layer's stamp out and keeps the base's last. Same fixture in every
// runner.
func TestASaveNamesThisFormat(t *testing.T) {
	defer testID(t, "dfe63")
	s, f := StampLine, FormatLine
	for _, c := range []struct{ text, canonical, kept string }{
		{"", s + "\n", s + "\n"},
		{"a: 1\n", "a: 1\n" + s + "\n", "a: 1\n" + s + "\n"},
		{"a:  1", "a: 1\n" + s + "\n", "a:  1\n" + s + "\n"},
		{"a: 1\r\nb: 2\r\n", "a: 1\nb: 2\n" + s + "\n", "a: 1\r\nb: 2\r\n" + s + "\r\n"},
		{"a: 1\n\n", "a: 1\n" + s + "\n", "a: 1\n\n" + s + "\n"},
		{"##    Format   3\na: 1\n", f + "\na: 1\n", f + "\na: 1\n"},
		// A 2.0 stamp is ignored since 2026120908123388.
		// {"a: 1\n\t## SHCL format 2.0\n", "a: 1\n\t" + s + "\n", "a: 1\n\t" + s + "\n"},
		// A stamp shcl never wrote, as a pin's, stays as typed and the save adds this format's (2026120908123388).
		{"## SHCL format 3.0-a37\na: 1\n", "## SHCL format 3.0-a37\na: 1\n" + s + "\n", "## SHCL format 3.0-a37\na: 1\n" + s + "\n"},
		{"a: 1\n" + s + "\n", "a: 1\n" + s + "\n", "a: 1\n" + s + "\n"},
		{"a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 3.1\n"},
		{"a: 1\n##    Format   4\n", "a: 1\n##    Format   4\n", "a: 1\n##    Format   4\n"},
		{"a: ~~~\n\tx\n", "a:\n\t~~~\n\t\tx\n\t~~~\n" + s + "\n", "a: ~~~\n\tx\n"},
		{"a: ~~~\n\t##    Format   3\n\t~~~\n", "a:\n\t~~~\n\t##    Format   3\n\t~~~\n" + s + "\n", "a: ~~~\n\t##    Format   3\n\t~~~\n" + s + "\n"},
		// The parser reads past a carriage return before a Format line, so the
		// save does too, and keeps it (2026111809400100).
		{"a: 1\n\r##    Format   4\n", "a: 1\n##    Format   4\n", "a: 1\n\r##    Format   4\n"},
		{"a: 1\n\r##    Format   3\n", "a: 1\n" + f + "\n", "a: 1\n\r" + f + "\n"},
	} {
		doc, _ := ParseKeepLines(c.text, Standard)
		if got := doc.ToCanonical(); got != c.canonical {
			t.Errorf("canonical %q: %q, want %q", c.text, got, c.canonical)
		}
		// A newer format's text call refuses, as its save does
		// (2026111708542868); its canonical form still leaves the stamp.
		if doc.NewerFormat() {
			if !refusesText(doc) {
				t.Errorf("kept %q gave text", c.text)
			}
		} else {
			if got, kept := keepText(t, doc); got != c.kept || !kept {
				t.Errorf("kept %q: %q %v, want %q", c.text, got, kept, c.kept)
			}
			// Saved again, nothing changes.
			back, _ := ParseKeepLines(c.kept, Standard)
			if got, _ := keepText(t, back); got != c.kept {
				t.Errorf("again %q: %q", c.text, got)
			}
		}
		if got := Parse(c.canonical).ToCanonical(); got != c.canonical {
			t.Errorf("again %q: %q", c.text, got)
		}
	}
	// A layer's stamp stays out of the merge, and the base's stays last.
	doc := Parse("a: 1\n" + s + "\n")
	doc.Merge(Parse("b: 2\n# end\n" + s + "\n"))
	if got, want := doc.ToCanonical(), "a: 1\nb: 2\n# end\n"+s+"\n"; got != want {
		t.Errorf("merge: %q, want %q", got, want)
	}
	doc = Parse("a: 1\n##    Format   3\n")
	doc.Merge(Parse("b: 2\n" + s + "\n"))
	if got, want := doc.ToCanonical(), "a: 1\nb: 2\n"+f+"\n"; got != want {
		t.Errorf("merge over a Format line: %q, want %q", got, want)
	}
}

// A layer's Format line repeats the base's whatever format each names, so a
// layer saved since and a base that wasn't merge to one line, at the top and
// in the footer. Same fixture in every runner.
func TestAMergeKeepsOneFormatLine(t *testing.T) {
	defer testID(t, "dfe97")
	f := FormatLine
	block := func(n string) string {
		return "\n##\n## This config file format is SHCL.\n##    Format   " + n + "\n##\n"
	}
	for _, c := range []struct{ base, layer, want string }{
		{"a: 1\n" + block("3"), "b: 2\n" + block("3.0"), "a: 1\nb: 2\n" + block("3.0")},
		{"a: 1\n" + block("3.0"), "b: 2\n" + block("3"), "a: 1\nb: 2\n" + block("3.0")},
		{"##    Format   3\n\na: 1\n", f + "\n\nb: 2\n", f + "\n\na: 1\n\nb: 2\n"},
	} {
		doc := Parse(c.base)
		doc.Merge(Parse(c.layer))
		if got := doc.ToCanonical(); got != c.want {
			t.Errorf("%q under %q: %q, want %q", c.base, c.layer, got, c.want)
		}
	}
}

// Stacking the first of 2 same-valued array siblings, when the second has
// fields under it (an E028 line), leaves the list in brackets, so the text
// reloads with the same paths. Same fixture in every runner.
func TestSetStackedBesideAnE028LineKeepsItsFields(t *testing.T) {
	defer testID(t, "dfya3")
	d, _ := ParseKeepLines("dup: [v]\ndup: [v]\n\tx: 1\n\tq: 1\n", Standard)
	if d.SetStacked("dup(0)", true) != SetOk {
		t.Fatal("set_stacked")
	}
	want := d.Paths()
	if !reflect.DeepEqual(want, []string{"dup", "dup.x", "dup.q"}) {
		t.Fatalf("paths %q", want)
	}
	canon := d.ToCanonical()
	if got := Parse(canon).Paths(); !reflect.DeepEqual(got, want) {
		t.Errorf("canonical %q reloads as %q, want %q", canon, got, want)
	}
	kept, _, _ := d.ToTextKeepLines()
	if got := Parse(kept).Paths(); !reflect.DeepEqual(got, want) {
		t.Errorf("kept %q reloads as %q, want %q", kept, got, want)
	}
	if strings.Contains(canon, "dup:\n\t- v") {
		t.Errorf("stacked: %q", canon)
	}
}

// A list SetStacked marks is written one "- " item per line, later array
// setters keep it, and off, an empty list, a merge and an empty binding of its
// name put it in brackets. A path with no list changes nothing. Same fixture
// in every runner.
func TestSetStackedWritesTheListStacked(t *testing.T) {
	defer testID(t, "dftx8")
	expect := func(what string, ok bool) {
		t.Helper()
		if !ok {
			t.Error(what)
		}
	}
	d := Parse("state:\n\tfirst-run-done: true\n")
	favs := []string{"/home/me/a long folder", "C:\\dir, with a comma", "x # not a comment", "[brackets]"}
	expect("set favorites", d.SetStringArray("state.favorites", favs) == SetOk)
	expect("stack favorites", d.SetStacked("state.favorites", true) == SetOk)
	text := d.ToCanonical()
	expect("stacked text: "+text, text == withStamp("state:\n\tfirst-run-done: true\n\tfavorites:\n\t\t- \"/home/me/a long folder\"\n\t\t- \"C:\\dir, with a comma\"\n\t\t- \"x # not a comment\"\n\t\t- \"[brackets]\"\n"))
	back := Parse(text)
	expect("read back", reflect.DeepEqual(back.ReadStringArray("state.favorites").Value, favs))
	expect("fixpoint", back.ToCanonical() == text)
	// A later set keeps it stacked, one element and another type too.
	expect("set 80", d.SetIntArray("state.favorites", []int64{80}) == SetOk)
	expect("still stacked", strings.Contains(d.ToCanonical(), "\tfavorites:\n\t\t- 80\n"))
	expect("off", d.SetStacked("state.favorites", false) == SetOk)
	expect("bracketed", strings.Contains(d.ToCanonical(), "\tfavorites: [80]\n"))
	// An empty list writes as [] either way, and the next set is in brackets.
	expect("on again", d.SetStacked("state.favorites", true) == SetOk)
	expect("set empty", d.SetIntArray("state.favorites", []int64{}) == SetOk)
	expect("on empty", d.SetStacked("state.favorites", true) == SetOk)
	expect("set 1 2", d.SetIntArray("state.favorites", []int64{1, 2}) == SetOk)
	expect("bracketed after empty", strings.Contains(d.ToCanonical(), "\tfavorites: [1, 2]\n"))
	// No list there: Ok, and nothing changes. A wildcard is refused.
	before := d.ToCanonical()
	expect("scalar", d.SetStacked("state.first-run-done", true) == SetOk)
	expect("missing", d.SetStacked("nope", true) == SetOk)
	expect("not made", !d.Exists("nope"))
	expect("unchanged", d.ToCanonical() == before)
	expect("wildcard", d.SetStacked("state(*)", true) == SetWildcard)
	// A list after an empty binding of its name stays in brackets.
	e := Parse("a:\na: [1, 2]\nb: [3, 4]\nb:\n")
	expect("a(1)", e.SetStacked("a(1)", true) == SetOk)
	expect("b(0)", e.SetStacked("b(0)", true) == SetOk)
	text = e.ToCanonical()
	expect("empty binding text: "+text, text == withStamp("a:\na: [1, 2]\nb:\n\t- 3\n\t- 4\nb:\n"))
	expect("empty binding fixpoint", Parse(text).ToCanonical() == text)
	// A merge puts it back in brackets, after an earlier merge too.
	m := Parse("k: [1, 2]\n")
	m.Merge(Parse("j: 1\n"))
	expect("stack merged", m.SetStacked("k", true) == SetOk)
	expect("merged stacked", strings.HasPrefix(m.ToCanonical(), "k:\n\t- 1\n\t- 2\n"))
	m.Merge(Parse("j: 2\n"))
	expect("merge brackets", strings.HasPrefix(m.ToCanonical(), "k: [1, 2]\n"))
	// Off for a list the file stacked: the comment among its items goes above.
	s := Parse("k:\n\t- 1\n\t# note\n\t- 2\n")
	expect("off loaded", s.SetStacked("k", false) == SetOk)
	expect("off loaded text", s.ToCanonical() == withStamp("# note\nk: [1, 2]\n"))
}

// A `\\?\` path with a `.` or `..` part names no file on Windows, which folds neither there, so every save to it fails and the file beside it keeps its bytes, as in Rust. EvalSymlinks folded them as text, so the write went over a file the changed check never saw (2026120813202613). Windows only, since elsewhere the kernel folds them too.
func TestASaveToAVerbatimPathWithADotPartWritesNothing(t *testing.T) {
	defer testID(t, "dgbya")
	if runtime.GOOS != "windows" {
		t.Skip(`a \\?\ path is windows only`)
	}
	const was = "a: 1\nb: x\n"
	for _, sp := range []string{`\.\`, `\sub\..\`} {
		d := t.TempDir()
		if err := os.Mkdir(filepath.Join(d, "sub"), 0o755); err != nil {
			t.Fatal(err)
		}
		f := filepath.Join(d, "a.shcl")
		if err := os.WriteFile(f, []byte(was), 0o644); err != nil {
			t.Fatal(err)
		}
		p := `\\?\` + d + sp + "a.shcl"
		loaded, st := LoadFile(p)
		if st == FileClean {
			t.Fatalf("%s: load read a file", sp)
		}
		loaded.SetString("c", "2")
		saves := map[string]func() error{
			"parse":        func() error { return Parse("c: 2\n").SaveFile(p) },
			"load":         func() error { return loaded.SaveFile(p) },
			"force":        func() error { _, err := Parse("c: 2\n").SaveFileWith(p, SaveOptions{Force: true}); return err },
			"create":       func() error { _, err := Parse("c: 2\n").SaveFileWith(p, SaveOptions{Create: true}); return err },
			"keep lines":   func() error { _, err := Parse("c: 2\n").SaveFileKeepLines(p); return err },
			"atomic":       func() error { return WriteFileAtomic(p, "c: 2\n") },
			"upgrade":      func() error { _, err := UpgradeFile(p, "", true); return err },
			"write backup": func() error { _, err := WriteBackup(p, was, 0); return err },
		}
		for name, save := range saves {
			if err := save(); err == nil {
				t.Errorf("%s %s: no error", sp, name)
			}
			if b, err := os.ReadFile(f); err != nil || string(b) != was {
				t.Fatalf("%s %s: a.shcl now %q", sp, name, b)
			}
		}
		if names, _ := os.ReadDir(d); len(names) != 2 {
			t.Errorf("%s: left %d entries", sp, len(names))
		}
	}
}

// An empty path names no file, so a save to it fails as not found and writes nothing, as in the other 3. The resolve took EvalSymlinks' `.` for it, so a create-only save said a file was there and the CLI's set --write said it was a directory (2026120812405958).
func TestASaveToAnEmptyPathFindsNoFile(t *testing.T) {
	defer testID(t, "dgbyc")
	dir := t.TempDir()
	back, err := os.Getwd()
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Chdir(dir); err != nil {
		t.Fatal(err)
	}
	defer func() { _ = os.Chdir(back) }()
	_, err = Parse("a: 1\n").SaveFileWith("", SaveOptions{Create: true})
	var exists *SaveExists
	if err == nil || errors.As(err, &exists) || !errors.Is(err, fs.ErrNotExist) {
		t.Errorf("create-only: %v", err)
	}
	if _, err := Parse("a: 1\n").SaveFileWith("", SaveOptions{Force: true}); err == nil || !errors.Is(err, fs.ErrNotExist) {
		t.Errorf("force: %v", err)
	}
	if names, _ := os.ReadDir(dir); len(names) != 0 {
		t.Errorf("left %d entries", len(names))
	}
}
