// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

// shcl CLI - the Go binding's command surface. Flags, output, and exit codes
// mirror the Rust reference exactly; the cicd cross-binding check compares the
// two byte for byte, so any drift here fails the pipeline.
package main

import (
	"errors"
	"fmt"
	"io"
	"io/fs"
	"math"
	"os"
	"runtime"
	"strconv"
	"strings"
	"syscall"
	"unicode/utf8"

	shcl "github.com/yottacore/shcl/source/go/v3"
)

// Every stdout write goes through these. A reader that closed early is not an
// error worth reporting - nobody is there to read one - so that leaves
// quietly; anything else lost the output, which is the same failure as a file
// that could not be written.
func outf(format string, a ...any) {
	if _, err := fmt.Fprintf(os.Stdout, format, a...); err != nil {
		writeFailed(err)
	}
}

func outln(a ...any) {
	if _, err := fmt.Fprintln(os.Stdout, a...); err != nil {
		writeFailed(err)
	}
}

func outs(a ...any) {
	if _, err := fmt.Fprint(os.Stdout, a...); err != nil {
		writeFailed(err)
	}
}

// EPIPE on unix, where the SIGPIPE default usually ends the process before the
// error is seen at all; on windows a closed reader arrives as
// ERROR_BROKEN_PIPE, which Go surfaces as errno 109 rather than mapping it.
func brokenPipe(err error) bool {
	if errors.Is(err, syscall.EPIPE) {
		return true
	}
	var errno syscall.Errno
	return runtime.GOOS == "windows" && errors.As(err, &errno) && errno == 109
}

func writeFailed(err error) {
	if brokenPipe(err) {
		os.Exit(0)
	}
	fmt.Fprintf(os.Stderr, "stdout: %v\n", err)
	os.Exit(8)
}

// Keep in step with source/rust/Cargo.toml, the canonical version source.
const version = "3.0.0-beta1"

// The build number, set only for a stamped build (-ldflags "-X main.build=ID").
// The Rust CLI is the one the pipeline stamps; see its build.rs.
var build = ""

var versionLine = "shcl v" + version + buildSuffix()

func buildSuffix() string {
	if build == "" {
		return ""
	}
	return " build " + build
}

const help = `shcl - Simple Hierarchical Config Language (reference CLI)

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
                                         'title="My App"' a string, and
                                         'color=` + "`#FF8800`" + `' a backtick value.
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
  "path"    the path that reads that one field, with (N) on a name that its
            parent repeats
  "name"    on children only
  "value"   always a string. On get it's the value read, or the --default in
            its place. Elsewhere it's the field's value. An array comes in
            brackets, a raw block gives its content, and a field without a
            value gives an empty string
  "line"    the field's line in the file it came from, or 0 when an edit made
            the field
  "status"  on get --slots only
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
`

// About and donate are stdout, so they are byte-for-byte contracts across the
// bindings the same way the help text and the init banner are. The version
// concatenates from the const above so it cannot drift from `shcl --version`.
// copyrightLine is the second line of --version and --about.
const copyrightLine = "Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]."

// versionText is what --version prints, and what --about opens with.
var versionText = versionLine + "\n" + copyrightLine + "\n"

var about = versionText + `Project: https://github.com/yottacore/shcl
Licensed under the MIT License. Full text at:
  https://spdx.org/licenses/MIT.html
No warranty.

Simple Hierarchical Config Language. Forgiving to write, predictable to read.
Types live in your code, not in the file, so nothing is guessed at parse time.
One broken line is skipped with a note instead of taking down the whole file.
`

const donate = `shcl is free software under the MIT License, and stays that way.

If it saves you time and you want to give something back:
  https://github.com/sponsors/jim-collier
  https://ko-fi.com/jimcollier

A star on the project, a clear bug report, or a mention to someone who needs it
are worth just as much.
`

// The diagnostic code table behind `shcl explain`. One entry per code: a
// `CODE|severity|summary` head line, then its detail indented two spaces.
// spec.md's diagnostic tables are the long form; this is the same rules cut to
// what a terminal shows. Like the help text it is byte-for-byte across the
// bindings, and crosscheck compares every code.
const codes = `E001|error|field line under a parent that has stacked '- ' list items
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
  log: "[INFO] started". A list item that is an array is E019 too, since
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
  - "name: a". The line is kept as written, and the other items still load.
E028|error|an array on a field with lines under it
  A field with fields under it takes one plain value or none, so
  route: [GET, POST] with lines under it is an error. Give the field one
  value, and put the list in a field under it, such as methods: [GET, POST].
  The line is kept verbatim, and the lines under it load under the field
  with no value.
E029|error|a selector in brackets, the old spelling
  Selectors are written in parens, as in person(Bucky).city,
  person("New York"), person(0), and person(*). Brackets are only for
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
  lang: c# reads c. Quote the value to keep the '#', as in color: "#fff".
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
  number, as in node("2"), to pick the instance whose value is 2. Keep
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
`

// retired is the codes no load reports any more: `CODE|severity it had|
// replacement`, with the replacement empty when nothing took its rule. An old
// log can still name one, so explain says where it went rather than calling
// it unknown.
const retired = `E010|error|E026
E024|error|
H003|hint|
H004|hint|
H007|hint|
`

func statusCode(st shcl.Status) int {
	switch st {
	case shcl.Good:
		return 0
	case shcl.Empty:
		return 2
	case shcl.NotFound:
		return 3
	case shcl.BadType:
		return 4
	case shcl.Multiple:
		return 5
	case shcl.BadPath:
		return 1
	}
	return 0
}

// setKind is which spelling produced one edit. They share a single ordered
// list, so two options touching the same path resolve in the order given.
type setKind int

const (
	setData setKind = iota
	setLiteral
	setDataDefault
	setLiteralDefault
	setRemove
)

// setOpt is one --set/--set-literal override. Both spellings share a list so
// they apply in the order given, which is what decides the winner when two
// target the same path.
type setOpt struct {
	path  string
	value string
	kind  setKind
}

func (s setOpt) apply(doc *shcl.Document) shcl.SetStatus {
	switch s.kind {
	case setLiteral:
		return doc.SetLiteral(s.path, s.value)
	case setDataDefault:
		return doc.SetStringDefault(s.path, s.value)
	case setLiteralDefault:
		return doc.SetLiteralDefault(s.path, s.value)
	case setRemove:
		// Removing nothing is not a failure, the same as the ops script's
		// `remove`: the point of the option is the path's absence after.
		doc.Remove(s.path)
		return shcl.SetOk
	}
	return doc.SetString(s.path, s.value)
}

func (s setOpt) opt() string {
	switch s.kind {
	case setLiteral:
		return "--set-literal"
	case setDataDefault:
		return "--set-default"
	case setLiteralDefault:
		return "--set-literal-default"
	case setRemove:
		return "--remove"
	}
	return "--set"
}

type kind int

const (
	kindInt kind = iota
	kindFloat
	kindBool
	kindDatetime
	kindString
	kindRaw
	kindRawInfo
	kindDuration
	kindSize
)

// The type options, as one list. kindFromOpt is still the reader; this is for
// the places that need the spellings themselves - the did-you-mean on a typo,
// and the per-subcommand help.
var typeOpts = [...]string{"--int", "--float", "--bool", "--datetime", "--string", "--raw", "--rawinfo", "--duration", "--size"}

func kindFromOpt(opt string) (kind, bool) {
	switch opt {
	case "--int":
		return kindInt, true
	case "--float":
		return kindFloat, true
	case "--bool":
		return kindBool, true
	case "--datetime":
		return kindDatetime, true
	case "--string":
		return kindString, true
	case "--raw":
		return kindRaw, true
	case "--rawinfo":
		return kindRawInfo, true
	case "--duration":
		return kindDuration, true
	case "--size":
		return kindSize, true
	}
	return kindString, false
}

func (k kind) name() string {
	switch k {
	case kindInt:
		return "int"
	case kindFloat:
		return "float"
	case kindBool:
		return "bool"
	case kindDatetime:
		return "datetime"
	case kindRaw:
		return "raw"
	case kindRawInfo:
		return "rawinfo"
	case kindDuration:
		return "duration"
	case kindSize:
		return "size"
	}
	return "string"
}

type onBad int

// was reports whether an option was given at all, which is not the same as its
// value being non-empty: `--default=` is a legitimate empty default.
func (o *opts) was(name string) bool {
	for _, s := range o.seen {
		if s == name {
			return true
		}
	}
	return false
}

func (b onBad) name() string {
	switch b {
	case onBadError:
		return "error"
	case onBadDefault:
		return "default"
	}
	return "flag"
}

const (
	onBadError onBad = iota
	onBadDefault
	onBadFlag
)

type opts struct {
	kind kind
	// Which type option was given, if any. kind cannot answer that, since it
	// starts at the default type.
	kindSet  bool
	kindOpt  kind
	kindText string // as it was typed, for the competing-pair message
	// The first competing pair the line held. Two options that ask for different
	// answers are a usage error whichever order they came in, so the pair is
	// recorded here rather than refused on the spot and the "not valid for this
	// subcommand" answer still comes first. clashOpt is set when the pair is one
	// option repeated with a different value, in which case a and b are the two
	// values; otherwise a and b are whole option spellings.
	clash    bool
	clashOpt string
	clashA   string
	clashB   string
	array    bool
	slots    bool
	json     bool
	paths    bool
	def      string
	onBad    onBad
	// What an explicit --on-bad asked for, whatever the order. --default sets
	// onBad too, so without this the two options silently overwrote each other
	// and which one survived depended on which came last.
	onBadSet    bool
	onBadWanted onBad
	onBadText   string
	strictness  shcl.Strictness
	strictText  string
	write       bool
	lossy       bool
	from        string
	check       bool
	noBanner    bool
	// schemaSet, not an empty schema path: `--schema=` is a path the command
	// line gave, and the other three read it and fail at exit 8 (20260918b
	// item 33, the class of 20260918 item 9).
	schema    string
	schemaSet bool
	unit      string // --unit, read against the type at check time
	unitSet   bool
	decimal   bool
	layers    []string // lower-priority layers, in listed order
	sets      []setOpt // final override layer, in the order given
	args      []string // positional: FILE [PATH]
	seen      []string // canonical names of options given, for per-command validation
	// A value option in space form that took the LAST word on the line. That
	// word is usually the FILE, and the usage line alone never says so.
	swallowedOpt   string
	swallowedValue string
}

// askedFor is the informational outputs the command line asks for, each once,
// in the order first asked. Only tokens in option position count: the value of
// a value-taking option and anything after `--` are data (a FILE or PATH
// written `-h` needs the `--` anyway, since the option parser would refuse it).
// Scanning values too once let a read of a missing path answer with the help
// text and exit 0. `--about` opens with the version line, so it covers
// `--version`.
func askedFor(argv []string) []string {
	var asked []string
	add := func(w string) {
		for _, a := range asked {
			if a == w {
				return
			}
		}
		asked = append(asked, w)
	}
scan:
	for i := 0; i < len(argv); i++ {
		a := argv[i]
		switch {
		case a == "-h" || a == "--help":
			add("help")
		case a == "-v" || a == "-V" || a == "--version":
			add("version")
		case a == "--about":
			add("about")
		case a == "--donate":
			add("donate")
		case a == "--":
			break scan
		case a == "--default" || a == "--on-bad" || a == "--strictness" || a == "--schema" ||
			a == "--from" || a == "--unit" || a == "--layer" || a == "--set" || a == "--set-literal" ||
			a == "--set-default" || a == "--set-literal-default" || a == "--remove":
			i++
		}
	}
	hasAbout := false
	for _, a := range asked {
		hasAbout = hasAbout || a == "about"
	}
	if hasAbout {
		kept := asked[:0]
		for _, a := range asked {
			if a != "version" {
				kept = append(kept, a)
			}
		}
		asked = kept
	}
	return asked
}

// infoFlags are the flags that ask for an informational output.
var infoFlags = [...]string{"-h", "--help", "-v", "-V", "--version", "--about", "--donate"}

// unusablePath: a path no document can hold, which a remove would take as a
// miss and exit 0: one the scanner rejects, or one with a value part. A
// missing path or a wildcard is still fine.
func unusablePath(doc *shcl.Document, path string) bool {
	r := doc.CheckSetPath(path)
	return r == shcl.SetBadPath || r == shcl.SetValueInPath
}

// bracketPath: a path with a selector in brackets, the old spelling (E029).
// A 2.x habit still types it, so a refusal names it.
func bracketPath(path string) bool {
	var tok shcl.Tokens
	shcl.Tokenize(path, ':', true, shcl.RulesCurrent, &tok)
	return tok.BracketSelector >= 0
}

const bracketPathMsg = "a selector is written in parens now, name(value)"

// badPath is what a path the scanner refused is called.
func badPath(path string) string {
	if bracketPath(path) {
		return bracketPathMsg
	}
	return "not a usable path"
}

// refuseReadPath: a read's PATH that cannot parse is a usage error, the same
// as --remove's. The library's _or reads give their default for it, so `get
// --default` would print the default at exit 0 and a 2.x script would never
// hear about it.
func refuseReadPath(path string) bool {
	if !unusablePath(shcl.New(), path) {
		return false
	}
	fmt.Fprintf(os.Stderr, "bad PATH (%s): %s (see --help)\n", badPath(path), path)
	return true
}

// sayIndexHints: H010 for a lookup path, a bare number in a selector that
// picks an instance by position where another instance has the number as its
// value. A library lookup has nowhere to say so, so the CLI does
// (2026110217340701).
func sayIndexHints(doc *shcl.Document, path string) {
	var tok shcl.Tokens
	shcl.Tokenize(path, ':', true, shcl.RulesCurrent, &tok)
	for _, seg := range tok.Segments {
		sel := seg.Selector
		if sel == nil || sel.Quote != shcl.QuoteNone {
			continue
		}
		digits := strings.TrimPrefix(path[sel.Start:sel.End], "+")
		if digits == "" || strings.Trim(digits, "0123456789") != "" {
			continue
		}
		n, err := strconv.ParseUint(digits, 10, 64)
		k := strings.IndexByte(path[sel.End:], ')')
		if err != nil || k < 0 {
			continue
		}
		end := sel.End + k + 1
		byValue := path[:sel.Start] + "\"" + strconv.FormatUint(n, 10) + "\"" + path[sel.End:end]
		a, b := doc.ReadLine(path[:end]), doc.ReadLine(byValue)
		if a.Status == shcl.Good && b.Status == shcl.Good && a.Value != b.Value {
			fmt.Fprintf(os.Stderr, "%s: Hint: H010 index %d picks a '%s' by position, not the one whose value is %d; "+
				"write (\"%d\") to pick that one by value\n", path, n, path[seg.Name.Start:seg.Name.End], n, n)
		}
	}
}

// splitSet: PATH=VALUE at the first `=` outside quotes and parens, so a
// selector holding one (`x(a=b).c=1`) still addresses its instance. The
// tokenizer reads the path half with `=` as its separator, so quotes and
// parens mean here exactly what they mean in a file; an argument whose
// path half is not a path at all has no `=` to split at.
func splitSet(arg string) (string, string, bool) {
	var tok shcl.Tokens
	shcl.Tokenize(arg, '=', true, shcl.RulesCurrent, &tok)
	if tok.Sep < 0 {
		return "", "", false
	}
	return arg[:tok.Sep], arg[tok.Sep+1:], true
}

// asciiUpper folds a-z only. strings.ToUpper folds by Unicode, which turns a
// long s into S, so a word that is not ASCII could look up or suggest a code.
func asciiUpper(s string) string {
	b := []byte(s)
	for i := range b {
		if b[i] >= 'a' && b[i] <= 'z' {
			b[i] -= 'a' - 'A'
		}
	}
	return string(b)
}

// asciiLower folds A-Z only, mirroring the library helper the strictness option
// already goes through. strings.ToLower folds by Unicode, which is a different
// question from "is this one of three ASCII words".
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

// Record the first competing pair. Only the first is kept: the line is already
// a usage error, and a second pair would just change which one gets named.
func (o *opts) noteClash(opt, a, b string) {
	if !o.clash {
		o.clash, o.clashOpt, o.clashA, o.clashB = true, opt, a, b
	}
}

func setValueOpt(o *opts, name, v string) error {
	switch name {
	case "--default":
		if o.was("--default") && o.def != v {
			o.noteClash("--default", o.def, v)
		}
		o.def = v
		o.onBad = onBadDefault
		o.seen = append(o.seen, "--default")
	case "--on-bad":
		var mode onBad
		switch asciiLower(v) {
		case "error":
			mode = onBadError
		case "default":
			mode = onBadDefault
		case "flag":
			mode = onBadFlag
		default:
			return fmt.Errorf("bad --on-bad value: %s (see --help)", v)
		}
		if o.onBadSet && o.onBadWanted != mode {
			o.noteClash("--on-bad", o.onBadText, v)
		}
		o.onBad = mode
		o.seen = append(o.seen, "--on-bad")
		o.onBadSet, o.onBadWanted, o.onBadText = true, mode, v
	case "--strictness":
		s, ok := shcl.StrictnessFromArg(v)
		if !ok {
			return fmt.Errorf("bad --strictness value: %s (see --help)", v)
		}
		if o.was("--strictness") && o.strictness != s {
			o.noteClash("--strictness", o.strictText, v)
		}
		o.strictness = s
		o.strictText = v
		o.seen = append(o.seen, "--strictness")
	case "--schema":
		if o.schemaSet && o.schema != v {
			o.noteClash("--schema", o.schema, v)
		}
		o.schema = v
		o.schemaSet = true
		o.seen = append(o.seen, "--schema")
	case "--from":
		if !shcl.KnownFormat(v) {
			return fmt.Errorf("bad --from value (no format has that name): %s (see --help)", v)
		}
		if o.from != "" && o.from != v {
			o.noteClash("--from", o.from, v)
		}
		o.from = v
		o.seen = append(o.seen, "--from")
	case "--unit":
		if o.unitSet && o.unit != v {
			o.noteClash("--unit", o.unit, v)
		}
		o.unit = v
		o.unitSet = true
		o.seen = append(o.seen, "--unit")
	case "--layer":
		o.layers = append(o.layers, v)
		o.seen = append(o.seen, "--layer")
	case "--remove":
		if v == "" {
			return fmt.Errorf("bad --remove value (want PATH) (see --help)")
		}
		if unusablePath(shcl.New(), v) {
			return fmt.Errorf("bad --remove value (%s): %s (see --help)", badPath(v), v)
		}
		o.sets = append(o.sets, setOpt{path: v, kind: setRemove})
		o.seen = append(o.seen, "--remove")
	case "--set", "--set-literal", "--set-default", "--set-literal-default":
		p, val, ok := splitSet(v)
		if !ok || p == "" {
			return fmt.Errorf("bad %s value (want PATH=VALUE, quotes and parens balanced): %s (see --help)", name, v)
		}
		k := setData
		switch name {
		case "--set-literal":
			k = setLiteral
		case "--set-default":
			k = setDataDefault
		case "--set-literal-default":
			k = setLiteralDefault
		}
		o.sets = append(o.sets, setOpt{path: p, value: val, kind: k})
		o.seen = append(o.seen, name)
	}
	return nil
}

// editDistance is the Levenshtein distance capped at cap; past it, cap + 1.
// The validator has one of these for schema field names, but it is not
// exported and the CLI's lists are a dozen short words, so the CLI computes
// its own.
func editDistance(a, b string, cap int) int {
	ar, br := []rune(a), []rune(b)
	inf := cap + 1
	gap := len(ar) - len(br)
	if gap < 0 {
		gap = -gap
	}
	if gap > cap {
		return inf
	}
	prev := make([]int, len(br)+1)
	cur := make([]int, len(br)+1)
	for j := range prev {
		prev[j] = j
	}
	for i := 1; i <= len(ar); i++ {
		cur[0] = i
		for j := 1; j <= len(br); j++ {
			cost := 1
			if ar[i-1] == br[j-1] {
				cost = 0
			}
			cur[j] = prev[j] + 1
			if cur[j-1]+1 < cur[j] {
				cur[j] = cur[j-1] + 1
			}
			if prev[j-1]+cost < cur[j] {
				cur[j] = prev[j-1] + cost
			}
		}
		prev, cur = cur, prev
	}
	if prev[len(br)] > inf {
		return inf
	}
	return prev[len(br)]
}

// suggest is "; did you mean 'x'?" for the nearest candidate within two edits,
// or nothing. Same wording the validator's unknown-field suggestion uses, and
// prose either way - a typo's exit code is 1 whether or not this has an idea.
func suggest(cands []string, word string) string {
	// Every candidate is ASCII, and C counts distance in bytes where the other
	// three count characters, so a word that is not ASCII gets no suggestion
	// rather than one the four bindings could disagree on.
	for i := 0; i < len(word); i++ {
		if word[i] >= 0x80 {
			return ""
		}
	}
	w := asciiLower(word)
	best, bestDist := "", 3
	for _, c := range cands {
		if d := editDistance(w, asciiLower(c), 2); d <= 2 && d < bestDist {
			best, bestDist = c, d
		}
	}
	if best == "" {
		return ""
	}
	return "; did you mean '" + best + "'?"
}

// commandNames is every command word, for the same. The informational flags
// are in the list too, so a word left over from 2.x, such as `version`, points
// at its flag.
func commandNames() []string {
	return append(commands[:], "help", "--version", "--about", "--donate")
}

// optionNames is every option spelling some subcommand takes. Built from the
// table checkOpts judges against, so a new option becomes suggestable the
// moment it is accepted somewhere.
func optionNames() []string {
	// The informational flags are in no subcommand's table but are options to
	// anyone typing one.
	v := []string{"--help", "--version", "--about", "--donate"}
	has := func(name string) bool {
		for _, x := range v {
			if x == name {
				return true
			}
		}
		return false
	}
	for _, cmd := range commands {
		for _, o := range allowedOpts(cmd) {
			if o == "--<type>" {
				for _, t := range typeOpts {
					if !has(t) {
						v = append(v, t)
					}
				}
			} else if !has(o) {
				v = append(v, o)
			}
		}
	}
	return v
}

// renamedOpts is the options a release took that a later one renamed, with the
// spelling that took over. beta1's own hint names --from-2x, so a program built
// on it keeps sending people to a flag that's gone.
var renamedOpts = [][2]string{{"--from-2x", "--from=2.0"}}

// optionHint is what an unknown option's message adds: where a renamed one
// went, or the nearest real one.
func optionHint(name string) string {
	for _, r := range renamedOpts {
		if r[0] == name {
			return "; it's '" + r[1] + "' now"
		}
	}
	return suggest(optionNames(), name)
}

// knownOption is a real option by any spelling, -w included. The suggestions
// draw on optionNames alone, which leaves the short form out.
func knownOption(name string) bool {
	if name == "-w" {
		return true
	}
	for _, n := range optionNames() {
		if n == name {
			return true
		}
	}
	return false
}

func parseOpts(argv []string) (*opts, error) {
	o := &opts{kind: kindString, onBad: onBadFlag, strictness: shcl.Standard}
	// Value-taking options accept both --opt=VALUE and the space form --opt VALUE.
	for i := 0; i < len(argv); i++ {
		a := argv[i]
		// Everything after `--` is positional, so a file or path may begin
		// with a dash.
		if a == "--" {
			o.args = append(o.args, argv[i+1:]...)
			return o, nil
		}
		if k, ok := kindFromOpt(a); ok {
			if o.kindSet && o.kindOpt != k {
				o.noteClash("", o.kindText, a)
			}
			o.kind = k
			o.kindSet, o.kindOpt, o.kindText = true, k, a
			o.seen = append(o.seen, "--<type>")
			continue
		}
		switch {
		case a == "--array":
			o.array = true
			o.seen = append(o.seen, "--array")
		case a == "--slots":
			o.slots = true
			o.seen = append(o.seen, "--slots")
		case a == "--json":
			o.json = true
			o.seen = append(o.seen, "--json")
		case a == "--paths":
			o.paths = true
			o.seen = append(o.seen, "--paths")
		case a == "--write" || a == "-w":
			o.write = true
			o.seen = append(o.seen, "--write")
		case a == "--lossy":
			o.lossy = true
			o.seen = append(o.seen, "--lossy")
		case a == "--check":
			o.check = true
			o.seen = append(o.seen, "--check")
		case a == "--no-banner":
			o.noBanner = true
			o.seen = append(o.seen, "--no-banner")
		case a == "--decimal":
			o.decimal = true
			o.seen = append(o.seen, "--decimal")
		case a == "--default" || a == "--on-bad" || a == "--strictness" || a == "--schema" ||
			a == "--from" || a == "--unit" || a == "--layer" || a == "--set" || a == "--set-literal" ||
			a == "--set-default" || a == "--set-literal-default" || a == "--remove":
			i++
			if i >= len(argv) {
				return nil, fmt.Errorf("missing value for %s (try %s=VALUE)", a, a)
			}
			if err := setValueOpt(o, a, argv[i]); err != nil {
				return nil, err
			}
			if i+1 == len(argv) {
				o.swallowedOpt, o.swallowedValue = a, argv[i]
			}
		case strings.HasPrefix(a, "--layer="):
			if err := setValueOpt(o, "--layer", a[len("--layer="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--set-literal-default="):
			if err := setValueOpt(o, "--set-literal-default", a[len("--set-literal-default="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--set-literal="):
			if err := setValueOpt(o, "--set-literal", a[len("--set-literal="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--set-default="):
			if err := setValueOpt(o, "--set-default", a[len("--set-default="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--remove="):
			if err := setValueOpt(o, "--remove", a[len("--remove="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--set="):
			if err := setValueOpt(o, "--set", a[len("--set="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--default="):
			if err := setValueOpt(o, "--default", a[len("--default="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--on-bad="):
			if err := setValueOpt(o, "--on-bad", a[len("--on-bad="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--schema="):
			if err := setValueOpt(o, "--schema", a[len("--schema="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--from="):
			if err := setValueOpt(o, "--from", a[len("--from="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--unit="):
			if err := setValueOpt(o, "--unit", a[len("--unit="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "--strictness="):
			if err := setValueOpt(o, "--strictness", a[len("--strictness="):]); err != nil {
				return nil, err
			}
		case strings.HasPrefix(a, "-") && len(a) > 1:
			// The suggestion is against the name half: `--stricness=1` is a typo
			// in the option, not in a spelling that includes a value.
			name := strings.SplitN(a, "=", 2)[0]
			// Every value option is matched above, so a real name here is a flag
			// given a value. Calling it unknown would suggest it back.
			if knownOption(name) {
				return nil, fmt.Errorf("option %s takes no value (see --help)", name)
			}
			return nil, fmt.Errorf("unknown option: %s%s (see --help)", a,
				optionHint(name))
		default:
			o.args = append(o.args, a)
		}
	}
	return o, nil
}

// allowedOpts is the options each subcommand takes. checkOpts judges against
// it, the per-subcommand help is cut from the full help with it, and the shell
// completions have the same table (check-completions.bash diffs the two).
func allowedOpts(cmd string) []string {
	var allowed []string
	switch cmd {
	case "get":
		allowed = []string{"--<type>", "--array", "--slots", "--json", "--unit", "--decimal", "--default", "--on-bad", "--strictness",
			"--layer", "--set", "--set-literal", "--set-default", "--set-literal-default", "--remove"}
	case "set":
		allowed = []string{"--strictness", "--layer", "--set", "--set-literal", "--set-default",
			"--set-literal-default", "--remove", "--write", "--lossy", "--no-banner"}
	case "fmt":
		allowed = []string{"--write", "--lossy", "--check", "--strictness", "--layer", "--set", "--set-literal",
			"--set-default", "--set-literal-default", "--remove"}
	case "check":
		allowed = []string{"--strictness", "--schema"}
	case "init":
		allowed = []string{"--schema", "--no-banner"}
	case "migrate":
		allowed = []string{"--write", "--lossy", "--from", "--check"}
	case "upgrade":
		allowed = []string{"--write", "--from"}
	case "tokens", "explain":
		allowed = []string{}
	case "count":
		allowed = []string{"--strictness", "--layer", "--set", "--set-literal", "--set-default",
			"--set-literal-default", "--remove"}
	case "instances":
		allowed = []string{"--paths", "--json", "--strictness", "--layer", "--set", "--set-literal", "--set-default",
			"--set-literal-default", "--remove"}
	case "children", "paths":
		allowed = []string{"--json", "--strictness", "--layer", "--set", "--set-literal", "--set-default",
			"--set-literal-default", "--remove"}
	}
	return allowed
}

// helpTopic is the subcommand a help asks about, or "" for none. `shcl help
// CMD` names it after the word, which takes one topic at most and the
// informational flags; `shcl CMD --help` names it first. A help flag after
// `help` asks for the same thing twice, so it is no topic. An empty word is
// still a topic, as it is in the reference: it names no command, which is not
// the same as naming none. A usage error comes back as its exit code.
func helpTopic(argv []string) (string, int) {
	topic, hasTopic := "", false
	if len(argv) == 0 {
		return "", 0
	}
	if argv[0] == "help" {
		var words []string
		for _, w := range argv[1:] {
			flag := false
			for _, f := range infoFlags {
				flag = flag || w == f
			}
			if !flag {
				words = append(words, w)
			}
		}
		if len(words) > 1 {
			fmt.Fprintln(os.Stderr, "usage: shcl help [CMD] (see --help)")
			return "", 1
		}
		if len(words) == 1 {
			topic, hasTopic = words[0], true
		}
	} else if !strings.HasPrefix(argv[0], "-") {
		topic, hasTopic = argv[0], true
	}
	if !hasTopic || topic == "help" {
		return "", 0
	}
	for _, c := range commands {
		if c == topic {
			return topic, 0
		}
	}
	fmt.Fprintf(os.Stderr, "unknown command: %s%s (see --help)\n", topic, suggest(commandNames(), topic))
	return "", 1
}

// helpFor is one subcommand's slice of the help: its usage entry, the type
// block when it takes one, and the option entries allowedOpts lets it have.
// Cut from the full help rather than written out a second time, so the two
// cannot drift and the four bindings stay byte-identical for free. An entry
// keeps the "(get)" style annotation it has there, which still reads true.
func helpFor(cmd string) string {
	var out strings.Builder
	out.WriteString("Usage:\n")
	lines := strings.Split(help, "\n")
	want := "  shcl " + cmd + " "
	taking := false
	for _, l := range lines {
		if strings.HasPrefix(l, "  shcl ") {
			taking = strings.HasPrefix(l, want)
		} else if taking && !strings.HasPrefix(l, "   ") {
			taking = false
		}
		if taking {
			out.WriteString(l + "\n")
		}
	}
	// A paragraph of the full help that opens with the subcommand's own name is
	// that subcommand's - today that is set's write-ops block, which is the
	// half of set a user most needs in front of them. Its first line only: a
	// wrapped line inside one can start with any word.
	lead := cmd + " "
	for _, para := range strings.Split(help, "\n\n") {
		if !strings.HasPrefix(para, lead) {
			continue
		}
		out.WriteString("\n")
		for _, l := range strings.Split(strings.TrimSuffix(para, "\n"), "\n") {
			out.WriteString(l + "\n")
		}
		break
	}
	allowed := allowedOpts(cmd)
	takesType := false
	for _, a := range allowed {
		if a == "--<type>" {
			takesType = true
		}
	}
	if takesType {
		for i, l := range lines {
			if !strings.HasPrefix(l, "Types (") {
				continue
			}
			out.WriteString("\n")
			for _, p := range lines[i:] {
				if p == "" {
					break
				}
				out.WriteString(p + "\n")
			}
			break
		}
	}
	// The option entries, in the order the full help lists them. A head line is
	// `  --name`; the deeper-indented lines under it are its text, and the
	// first line at column zero ends the block.
	var entries strings.Builder
	inBlock, keep := false, false
	for _, l := range lines {
		if !inBlock {
			inBlock = strings.HasPrefix(l, "Options (")
			continue
		}
		if strings.HasPrefix(l, "  --") {
			name := strings.FieldsFunc(l[2:], func(r rune) bool { return r == '=' || r == ' ' })[0]
			keep = false
			for _, a := range allowed {
				if a == name {
					keep = true
				}
			}
		} else if !strings.HasPrefix(l, "   ") {
			break
		}
		if keep {
			entries.WriteString(l + "\n")
		}
	}
	if entries.Len() == 0 {
		out.WriteString("\n" + cmd + " takes no options.\n")
	} else {
		out.WriteString("\nOptions (the subcommands each belongs to are in parentheses):\n")
		out.WriteString(entries.String())
	}
	out.WriteString("\nSee 'shcl help' for the full text, and 'shcl explain CODE' for a code.\n")
	return out.String()
}

// Every option must be meaningful for its subcommand; an option that would be
// silently ignored (`set --write` before it existed, `--schema` on `get`) is a
// usage error instead.
func checkOpts(cmd string, o *opts) int {
	allowed := allowedOpts(cmd)
	for _, s := range o.seen {
		ok := false
		for _, a := range allowed {
			if s == a {
				ok = true
				break
			}
		}
		if !ok {
			if s == "--<type>" {
				fmt.Fprintf(os.Stderr, "type options are not valid for %s (see --help)\n", cmd)
			} else if cmd == "init" && s == "--strictness" {
				// Deliberate, not an oversight: the schema is a program artifact,
				// so it always loads at Standard - the same rule `check --schema`
				// follows for the schema half.
				fmt.Fprintln(os.Stderr, "option --strictness not valid for init: a schema always loads at "+
					"standard strictness, since it's a program artifact rather than user data (see --help)")
			} else if cmd == "check" && (s == "--layer" || s == "--set" || s == "--set-literal" ||
				s == "--set-default" || s == "--set-literal-default" || s == "--remove") {
				// The one refusal a user is likely to want anyway: check reports
				// line numbers, and a merged document has no single file to
				// number against. Naming the pipeline turns a dead end into a
				// one-liner.
				fmt.Fprintf(os.Stderr, "option %s not valid for check: diagnostics cite line numbers, "+
					"which a merged document has none of. Pipe instead: "+
					"shcl fmt %s ... FILE | shcl check --schema=SCHEMA -\n", s, s)
			} else {
				fmt.Fprintf(os.Stderr, "option %s not valid for %s (see --help)\n", s, cmd)
			}
			return 1
		}
	}
	// Options that ask for different answers used to resolve last-wins with
	// nothing said, so which answer you got depended on typing order. Two type
	// options are one case, one value option given two values the other.
	// Repeating an option with the same value competes with nothing and stays
	// allowed, and so do --layer and --set, which are ordered lists.
	if o.clash {
		if o.clashOpt != "" {
			fmt.Fprintf(os.Stderr, "%s=%s cannot be combined with %s=%s (see --help)\n",
				o.clashOpt, o.clashA, o.clashOpt, o.clashB)
		} else {
			fmt.Fprintf(os.Stderr, "%s cannot be combined with %s (see --help)\n", o.clashA, o.clashB)
		}
		return 1
	}
	// --unit and --decimal say how to read a bare number, which only the
	// duration and size reads have.
	if o.unitSet && o.kind != kindDuration && o.kind != kindSize {
		fmt.Fprintln(os.Stderr, "--unit needs --duration or --size (see --help)")
		return 1
	}
	if o.decimal && o.kind != kindSize {
		fmt.Fprintln(os.Stderr, "--decimal needs --size (see --help)")
		return 1
	}
	if o.unitSet {
		known := false
		if o.kind == kindDuration {
			_, known = shcl.DurationUnitFromSpelling(o.unit)
		} else {
			_, known = shcl.SizeUnitFromSpelling(o.unit)
		}
		if !known {
			fmt.Fprintf(os.Stderr, "bad --unit value for --%s: %s (see --help)\n", o.kind.name(), o.unit)
			return 1
		}
	}
	// Writing back the merged document would fold the lower layers permanently
	// into the top file, which is the opposite of what layering is for. On 'set'
	// the --set values are edits to the document rather than a layer over it, so
	// persisting them is the whole point; everywhere else they stay ephemeral.
	if o.write && len(o.layers) > 0 {
		fmt.Fprintln(os.Stderr, "--write cannot be combined with --layer (see --help)")
		return 1
	}
	if o.write && len(o.sets) > 0 && cmd != "set" {
		fmt.Fprintf(os.Stderr, "--write cannot be combined with %s (see --help)\n", o.sets[0].opt())
		return 1
	}
	// --default says "substitute this" and --on-bad=error says "fail instead", so
	// the two together are a contradiction. Each used to overwrite the other's
	// mode, which made the answer depend on the order they were typed in.
	if o.was("--default") && o.onBadSet && o.onBadWanted != onBadDefault {
		fmt.Fprintf(os.Stderr, "--default cannot be combined with --on-bad=%s (see --help)\n", o.onBadWanted.name())
		return 1
	}
	// Without a --default there is nothing to substitute, and a bad read
	// printed an empty line at exit 0 (2026101407100004).
	if o.onBadSet && o.onBadWanted == onBadDefault && !o.was("--default") {
		fmt.Fprintln(os.Stderr, "--on-bad=default needs --default (see --help)")
		return 1
	}
	// --lossy only overrides a refusal, and fmt refuses only in place, so there
	// it would read as protection the command never had. set and migrate ask
	// the gate on stdout too (2026100717500003).
	if o.lossy && !o.write && cmd == "fmt" {
		fmt.Fprintln(os.Stderr, "--lossy is only meaningful with --write (see --help)")
		return 1
	}
	// On set, --no-banner shapes only the file a write creates, so without
	// --write it would be accepted and do nothing.
	if o.noBanner && cmd == "set" && !o.write {
		fmt.Fprintln(os.Stderr, "--no-banner is only meaningful with --write (see --help)")
		return 1
	}
	if o.check && o.write {
		fmt.Fprintln(os.Stderr, "--check cannot be combined with --write (see --help)")
		return 1
	}
	// --check asks whether FILE is canonical, and a merge or an edit is never
	// FILE, so it said "would rewrite" every time (2026101407100002).
	if o.check && len(o.layers) > 0 {
		fmt.Fprintln(os.Stderr, "--check cannot be combined with --layer (see --help)")
		return 1
	}
	if o.check && len(o.sets) > 0 {
		fmt.Fprintf(os.Stderr, "--check cannot be combined with %s (see --help)\n", o.sets[0].opt())
		return 1
	}
	// Both say what a line holds, and a JSON line already has the path.
	if o.paths && o.json {
		fmt.Fprintln(os.Stderr, "--paths cannot be combined with --json (see --help)")
		return 1
	}
	// The ops script already has stdin, so a layer cannot read it too.
	if cmd == "set" {
		for _, l := range o.layers {
			if l == "-" {
				fmt.Fprintln(os.Stderr, "--layer=- is not valid for set: stdin already has the ops script or the document (see --help)")
				return 1
			}
		}
	}
	// Stdin reads once; a second '-' would silently get an empty document.
	stdinUses := 0
	for _, l := range o.layers {
		if l == "-" {
			stdinUses++
		}
	}
	if o.schema == "-" {
		stdinUses++
	}
	if len(o.args) > 0 && o.args[0] == "-" {
		stdinUses++
	}
	if stdinUses > 1 {
		fmt.Fprintln(os.Stderr, "'-' (stdin) can be named only once across FILE, --layer and --schema (see --help)")
		return 1
	}
	return 0
}

// refusal: why a setter wrote nothing, from the status it gave. The library
// knows which rule refused the write, so nothing here works it out again: a
// copy of the rule in the CLI is how the two drift. The text is the same in
// all four CLIs.
func refusal(st shcl.SetStatus, path string) string {
	switch st {
	case shcl.SetOk:
		// Not a refusal; no caller asks.
		return "written"
	case shcl.SetBadPath:
		return badPath(path)
	case shcl.SetValueInPath:
		return "a path with a value part cannot be written"
	case shcl.SetWildcard:
		return "a wildcard path cannot be written"
	case shcl.SetNoSuchIndex:
		return "no instance at that index"
	case shcl.SetTooDeep:
		return "deeper than the nesting cap"
	case shcl.SetMultiple:
		return "the path matches multiple instances; name(0) picks one"
	case shcl.SetUnderArray:
		return "an array takes no lines under it"
	case shcl.SetHasChildren:
		return "a field with lines under it takes one plain value or none"
	case shcl.SetNotFinite:
		return "a float has to be finite"
	case shcl.SetBadDateTime:
		return "the datetime does not read back as the same one"
	case shcl.SetBadRawInfo:
		return "the info string has no spelling that reads back: a '#' in it opens a comment, and a line break has no inline spelling"
	case shcl.SetBadRawBody:
		return "the block body has no spelling that reads back: a line ending in a carriage return is trimmed on the way back in, and a line spelling the closing fence would end the block early"
	case shcl.SetBadComment:
		return "the comment text is not one line"
	case shcl.SetNotOneValue:
		return "the value text is not one value"
	case shcl.SetNotUtf8:
		return "the text is not valid UTF-8"
	case shcl.SetOutOfRange:
		return "the int is outside the 64-bit range"
	case shcl.SetRawBlock:
		return "a raw block is there, and a default of another type would lose its body"
	}
	return "the value has no spelling that reads back" // SetNoReadBack
}

// sayDiagnostics prints the load's diagnostics, one line each, in the shape
// every command uses.
func sayDiagnostics(diags []shcl.Diagnostic) {
	sayDiagnosticsFrom("", diags)
}

// sayDiagnosticsFrom is the same, labeled with the file the diagnostics came
// from. Under --layer several files are loaded and their line numbers share one
// space on the screen, so two layers with a bad line 2 printed the same thing
// twice with nothing to tell them apart.
func sayDiagnosticsFrom(file string, diags []shcl.Diagnostic) {
	for _, d := range diags {
		if file == "" {
			fmt.Fprintln(os.Stderr, shcl.FormatDiagnostic(d))
		} else {
			fmt.Fprintln(os.Stderr, file, shcl.FormatDiagnostic(d))
		}
	}
}

// exitIO is a file or stream that could not be read or written. Its own code
// since a script's remedy - fix the path, the permissions, the disk - has
// nothing to do with the remedy for a usage error, which keeps 1.
const exitIO = 8

// unchangedSinceRead says whether FILE still holds the bytes the load read.
// `set` waits on stdin between the load and the save, and an edit made in that
// wait was reverted at exit 0. A gap is left between this read and the
// publish, the width of one save. Something swapped in that isn't a regular
// file gets the save's own error here, since the write after this may find
// nothing to do.
func unchangedSinceRead(file, before string) bool {
	now, regular, err := readRegular(file)
	if err == nil && !regular {
		// A folder gets the words a folder there from the start gets.
		if st, serr := os.Stat(file); serr == nil && st.IsDir() {
			fmt.Fprintf(os.Stderr, "%s: Is a directory\n", file)
		} else {
			fmt.Fprintf(os.Stderr, "%s: not a regular file\n", file)
		}
		return false
	}
	if err == nil && string(now) == before {
		return true
	}
	fmt.Fprintf(os.Stderr, "%s: changed since it was read; nothing written\n", file)
	return false
}

// goneSinceRead says nothing is at FILE now, so the save writes it as a new
// file.
func goneSinceRead(file string) bool {
	_, err := os.Stat(file)
	return errors.Is(err, fs.ErrNotExist)
}

// readRegular gives the bytes of the regular file at path, with false and no
// error when something else is there, such as a FIFO swapped in, which the
// open doesn't wait on. The library's copy is unexported.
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

// openNoWait opens path to read. Opening a FIFO waits for a writer, and the
// path can turn into one between the stat and the open. So where the system has
// the flag the open does not wait, and the flag comes straight back off.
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
// syscall.O_NONBLOCK. 0 means a plain open: windows, wasm, plan9, and any
// system not listed here.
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
// a Handle on windows, and the type parameter is what lets this build for
// both without a file per platform.
func setBlocking[T ~int | ~uintptr](set func(T, bool) error, fd uintptr) error {
	return set(T(fd), false)
}

// writeTargetOK says whether a --write FILE is a regular file or nothing yet.
// Asked before the read, since reading a FIFO takes what was written to it and
// the save would then refuse it anyway. A directory is left to the read, which
// names it.
func writeTargetOK(file string) bool {
	if st, err := os.Stat(file); err == nil && !st.Mode().IsRegular() && !st.IsDir() {
		fmt.Fprintf(os.Stderr, "%s: not a regular file\n", file)
		return false
	}
	// A windows reserved name with no device behind it is not there to stat.
	if notADiskFile(file) {
		fmt.Fprintf(os.Stderr, "%s: not a regular file\n", file)
		return false
	}
	return true
}

// notADiskFile is the windows device test; the windows build swaps it in
// (main_windows.go), the same way the library does it. POSIX has no device name
// at a path, so the default answers false.
var notADiskFile = func(string) bool { return false }

// No stream on the other end at all, as opposed to one that failed part way
// through. POSIX says EBADF; windows has no single answer - a handle a shell
// closed comes back as an invalid handle or an invalid function depending on
// how it was closed, and the runtimes map those to their own codes.
func stdinUnattached(err error) bool {
	// Windows hands back a handle that is not a handle, and the runtime answers
	// with its own "invalid argument" rather than a system error number.
	if errors.Is(err, os.ErrInvalid) || errors.Is(err, os.ErrClosed) {
		return true
	}
	var errno syscall.Errno
	if !errors.As(err, &errno) {
		return false
	}
	if errno == syscall.EBADF {
		return true
	}
	return runtime.GOOS == "windows" && (errno == 1 || errno == 6 || errno == syscall.EINVAL)
}

// FILE: and the system's own message, as the UI guide has it. The path error
// would name the call and the path a second time, and stdin's names
// /dev/stdin.
func pathErrReason(err error) error {
	var pe *fs.PathError
	if errors.As(err, &pe) {
		return pe.Err
	}
	return err
}

func readInput(file string) (string, error) {
	var b []byte
	var err error
	if file == "-" {
		b, err = io.ReadAll(os.Stdin)
		if err != nil {
			// A stdin that is not attached at all reads as an empty document.
			// POSIX gives EOF for that; windows answers "invalid handle". One
			// that gave some bytes was attached (2026122118380600).
			if len(b) > 0 || !stdinUnattached(err) {
				return "", fmt.Errorf("stdin: %w", pathErrReason(err))
			}
			b = nil
		}
	} else {
		// The message for reading a directory is the platform's, and windows
		// puts it four different ways depending on the binding, so all four
		// print this one instead.
		if fi, serr := os.Stat(file); serr == nil && fi.IsDir() {
			return "", fmt.Errorf("%s: Is a directory", file)
		}
		b, err = os.ReadFile(file)
		if err != nil {
			return "", fmt.Errorf("%s: %w", file, pathErrReason(err))
		}
	}
	// The reference reads as UTF-8 and fails on bad bytes; match its exit path.
	// It names stdin as stdin, as the read error above does.
	if !utf8.Valid(b) {
		who := file
		if file == "-" {
			who = "stdin"
		}
		return "", fmt.Errorf("%s: stream did not contain valid UTF-8", who)
	}
	return string(b), nil
}

// loadDocFrom is a load labeled with the file the text came from, so a strict
// failure in one layer of a fold says which layer.
func loadDocFrom(file, text string, strictness shcl.Strictness, keep bool) (*shcl.Document, int) {
	load := shcl.ParseWith
	if keep {
		load = shcl.ParseKeepLines
	}
	doc, err := load(text, strictness)
	if err != nil {
		// Checked form: this is the top-level error path, so a future error type
		// here has to report rather than panic.
		if le, ok := err.(*shcl.LoadError); ok {
			sayDiagnosticsFrom(file, le.Diagnostics)
			errorCount := 0
			for _, d := range le.Diagnostics {
				if d.Severity == shcl.SeverityError {
					errorCount++
				}
			}
			fmt.Fprintf(os.Stderr, "strict load failed: %d error diagnostic(s)\n", errorCount)
		} else {
			fmt.Fprintln(os.Stderr, err)
		}
		return nil, 6
	}
	return doc, 0
}

// writeBack is the in-place half of fmt/set. Overwriting the source is the one
// place a recovered load turns destructive, so the diagnostics go out even
// though the command succeeded, and the save runs through the library's own
// gate rather than a second copy of the rule - the CLI and a consumer program
// cannot then disagree about which rewrites are safe.
// read is the bytes FILE held when the command read it, and nil when this
// write is creating FILE.
func writeBack(doc *shcl.Document, file string, o *opts, read *string, keep bool) int {
	// A newer format's lines would go back by these rules whatever the bytes
	// say, so this refusal comes first, as in the library's save.
	if doc.NewerFormat() {
		fmt.Fprintf(os.Stderr, "%s: refusing to rewrite: the document has lines from a newer format "+
			"than this reader's (see H006)\n", file)
		return 7
	}
	if read != nil {
		if line := olderLine(file, *read); line != 0 {
			fmt.Fprintf(os.Stderr, "%s: refusing to rewrite: line %d was written for an older format and reads "+
				"differently in this one; shcl upgrade converts the file first\n", file, line)
			return 7
		}
	}
	// A file removed since the read is written as a new one, as the library's
	// save and an editor write it (2026110914412379).
	was := read
	if read != nil && goneSinceRead(file) {
		read = nil
	}
	if read != nil && !unchangedSinceRead(file, *read) {
		return exitIO
	}
	// Nothing to write: what the save would publish is already on disk. A
	// rewrite would give the file a new inode and mtime for nothing, so an
	// idempotent --set-default in a provisioning script reported a change on
	// every run, watchers fired, other hard links broke, and a canonical file
	// in a read-only directory failed. The refusal comes first: a load that
	// dropped content refuses the write whatever the bytes say, unless the
	// lines were kept, which writes the dropped lines back as they were.
	var text string
	kept := false
	if keep {
		var err error
		if text, kept, err = doc.ToTextKeepLines(); err != nil {
			fmt.Fprintf(os.Stderr, "%s: %v\n", file, err)
			return 7
		}
	} else {
		text = doc.ToCanonical()
	}
	if read != nil && (o.lossy || kept || doc.LostCount() == 0) && text == *read {
		return 0
	}
	// The text is already built, so the line-keeping save writes it rather
	// than building it again, with the same refusal SaveFileKeepLines makes
	// (20260926 idea 3). The check above is this write's changed check. The
	// library's would refuse every file, since the parse read none. With
	// nothing at FILE that is what's wanted: one that turns up by now was
	// another save's, moved out for a moment when this command looked
	// (2026122118092602).
	var werr error
	switch {
	case read == nil:
		_, werr = doc.SaveFileWith(file, shcl.SaveOptions{Lossy: o.lossy, KeepLines: keep})
	case o.lossy && keep:
		werr = shcl.WriteFileAtomic(file, text)
	case o.lossy:
		_, werr = doc.SaveFileWith(file, shcl.SaveOptions{Lossy: true, Force: true})
	case keep && !kept && doc.LostCount() > 0:
		werr = &shcl.SaveRefused{Path: file, Lost: doc.LostCount()}
	case keep:
		werr = shcl.WriteFileAtomic(file, text)
	default:
		_, werr = doc.SaveFileWith(file, shcl.SaveOptions{Force: true})
	}
	if werr == nil {
		// A created file is the one write with nothing to compare against
		// afterwards, and a typo in the name used to end at exit 0 with an
		// empty stderr and a new file nobody asked for.
		if read == nil {
			fmt.Fprintf(os.Stderr, "%s: created\n", file)
		}
		// A save meant to keep the lines rewrote the whole file, and that is
		// worth a line (20260926 idea 2).
		if keep && !kept {
			fmt.Fprintf(os.Stderr, "%s: rewritten in the canonical form; the lines could not be kept as they were\n", file)
		}
		return 0
	}
	// The rule stays in the library; only the wording is the CLI's, because the
	// override a user has here is a flag, not a function.
	var refused *shcl.SaveRefused
	if errors.As(werr, &refused) {
		fmt.Fprintf(os.Stderr, "%s: refusing to rewrite: this write would delete %d line(s) or value(s) "+
			"from the file (--lossy overrides)\n", file, refused.Lost)
		return 7
	}
	var changed *shcl.SaveChanged
	if errors.As(werr, &changed) {
		if was != nil {
			fmt.Fprintf(os.Stderr, "%s: changed since it was read; nothing written\n", file)
		} else {
			fmt.Fprintf(os.Stderr, "%s: %s\n", file, appeared)
		}
		return exitIO
	}
	fmt.Fprintln(os.Stderr, werr)
	return exitIO
}

// appeared is what a create says about a FILE that wasn't there when it looked.
const appeared = "file exists (it appeared while the edits were read)"

// pathAbsent says nothing is at FILE, so `set --write` creates it. A look that
// fails any other way isn't an answer, and a disk that failed for a moment got
// a new file written over a good one (2026122118092602).
func pathAbsent(file string) bool {
	_, err := os.Stat(file)
	// 267 is windows' answer for `f/` with a file at f, which ENOTDIR doesn't match there.
	return errors.Is(err, fs.ErrNotExist) || errors.Is(err, syscall.ENOTDIR) || runtime.GOOS == "windows" && errors.Is(err, syscall.Errno(267))
}

// loadLayered loads file with o's lower-priority --layer files underneath and
// its --set overrides on top - the layered-load fold. Every layer parses at the
// requested strictness; a strict-load failure on any layer aborts like a
// single-file strict failure (exit 6). Returns (doc, 0) or (nil, code).
//
// It prints every layer's diagnostics itself, lowest first, before the --set
// overrides run: they belong to the load, and a refused edit used to return
// with nothing said about them. A merge does not pass diagnostics on, so
// reading them off the merged document drops the ones for FILE itself, which
// is the one the caller named.
func loadLayered(o *opts, file string) (*shcl.Document, int) {
	doc, _, code := loadLayeredFrom(o, file, nil, false)
	return doc, code
}

// loadLayeredFrom is the same fold with FILE's text given rather than read,
// which is how `set` creates a file or takes an empty document, and FILE's
// text handed back. `set` kept its own copy of the fold, and twice a fix to
// this one missed it.
func loadLayeredFrom(o *opts, file string, given *string, keep bool) (*shcl.Document, string, int) {
	texts := make([]string, 0, len(o.layers)+1)
	for _, lf := range o.layers {
		t, err := readInput(lf)
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			return nil, "", exitIO
		}
		texts = append(texts, t)
	}
	var base string
	if given != nil {
		base = *given
	} else {
		t, err := readInput(file)
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			return nil, "", exitIO
		}
		base = t
	}
	texts = append(texts, base)
	// Lowest layer first, each labeled with its own file when there is more
	// than one: the line numbers share a space on the screen otherwise, and two
	// layers with a bad line 2 printed the same thing twice.
	names := append(append([]string(nil), o.layers...), file)
	label := func(i int) string {
		if len(names) > 1 {
			return names[i]
		}
		return ""
	}
	// Only a document with no layers under it keeps its lines: a merge drops them.
	doc, code := loadDocFrom(label(0), texts[0], o.strictness, keep && len(texts) == 1)
	if code != 0 {
		return nil, "", code
	}
	sayDiagnosticsFrom(label(0), doc.Diagnostics())
	for i, t := range texts[1:] {
		over, c := loadDocFrom(label(i+1), t, o.strictness, false)
		if c != 0 {
			return nil, "", c
		}
		sayDiagnosticsFrom(label(i+1), over.Diagnostics())
		doc.Merge(over)
	}
	for _, s := range o.sets {
		if st := s.apply(doc); st != shcl.SetOk {
			fmt.Fprintf(os.Stderr, "%s: cannot write %s: %s (see --help)\n", s.opt(), s.path, refusal(st, s.path))
			return nil, "", 1
		}
	}
	return doc, base, 0
}

// doGet: one value read, formatted for the shell: scalars print as one line,
// arrays one element per line.
func doGet(o *opts) int {
	if len(o.args) != 2 {
		fmt.Fprintln(os.Stderr, "usage: shcl get [type] [options] FILE PATH (see --help)")
		return 1
	}
	file, path := o.args[0], o.args[1]
	if refuseReadPath(path) {
		return 1
	}
	doc, code := loadLayered(o, file)
	if doc == nil {
		return code
	}
	sayIndexHints(doc, path)
	var lines []string
	var status shcl.Status
	var slots []shcl.Status
	if o.array {
		switch o.kind {
		case kindInt:
			r := doc.ReadIntArray(path)
			for _, v := range r.Value {
				lines = append(lines, fmt.Sprintf("%d", v))
			}
			status = r.Status
			slots = r.Slots
		case kindFloat:
			r := doc.ReadFloatArray(path)
			for _, v := range r.Value {
				lines = append(lines, shcl.FormatFloat(v))
			}
			status = r.Status
			slots = r.Slots
		case kindBool:
			r := doc.ReadBoolArray(path)
			for _, v := range r.Value {
				lines = append(lines, fmt.Sprintf("%t", v))
			}
			status = r.Status
			slots = r.Slots
		case kindDatetime:
			r := doc.ReadDateTimeArray(path)
			for _, v := range r.Value {
				lines = append(lines, v.String())
			}
			status = r.Status
			slots = r.Slots
		case kindRaw, kindRawInfo, kindDuration, kindSize:
			fmt.Fprintf(os.Stderr, "--%s has no --array form (see --help)\n", o.kind.name())
			return 1
		default:
			r := doc.ReadStringArray(path)
			lines = r.Value
			status = r.Status
			slots = r.Slots
		}
	} else {
		switch o.kind {
		case kindInt:
			r := doc.ReadInt(path)
			lines = []string{fmt.Sprintf("%d", r.Value)}
			status = r.Status
		case kindFloat:
			r := doc.ReadFloat(path)
			lines = []string{shcl.FormatFloat(r.Value)}
			status = r.Status
		case kindBool:
			r := doc.ReadBool(path)
			lines = []string{fmt.Sprintf("%t", r.Value)}
			status = r.Status
		case kindDatetime:
			r := doc.ReadDateTime(path)
			lines = []string{r.Value.String()}
			status = r.Status
		case kindRaw:
			r := doc.ReadRaw(path)
			lines = []string{r.Value}
			status = r.Status
		case kindRawInfo:
			r := doc.ReadRawInfo(path)
			lines = []string{r.Value}
			status = r.Status
		case kindDuration:
			unit, _ := shcl.DurationUnitFromSpelling(o.unit)
			r := doc.ReadDuration(path, unit)
			lines = []string{fmt.Sprintf("%d", r.Value.Milliseconds())}
			status = r.Status
		case kindSize:
			unit, _ := shcl.SizeUnitFromSpelling(o.unit)
			r := doc.ReadSize(path, unit, o.decimal)
			lines = []string{fmt.Sprintf("%d", r.Value)}
			status = r.Status
		default:
			r := doc.ReadString(path)
			lines = []string{r.Value}
			status = r.Status
		}
	}
	// Per-line slot status: falls back to the aggregate for scalar reads.
	slotAt := func(i int) shcl.Status {
		if i < len(slots) {
			return slots[i]
		}
		return status
	}
	// The field each line came from, for --json: one per slot on a wildcard
	// read, else the one field the read reached, else none.
	var fields []shcl.Field
	if o.json {
		fields = doc.ReadFields(path).Value
	}
	jsonAt := func(i int, value string, count int, st shcl.Status) string {
		var f shcl.Field
		switch {
		case len(fields) == count:
			if i < len(fields) {
				f = fields[i]
			}
		case len(fields) == 1:
			f = fields[0]
		}
		var stp *shcl.Status
		if o.slots {
			stp = &st
		}
		return jsonLine(f.Path, nil, value, f.Line, stp)
	}
	// An array or a slot listing is one line per element, so a value holding a
	// line break takes its escaped spelling there. A plain scalar read prints
	// the value as it is, since the whole output is that one value.
	emit := func(lines []string) {
		for i, l := range lines {
			if o.json {
				outln(jsonAt(i, l, len(lines), slotAt(i)))
			} else if o.slots {
				outf("%s\t%s\n", slotAt(i), oneLine(l))
			} else if o.array {
				outln(oneLine(l))
			} else {
				outln(l)
			}
		}
	}
	// Why the read failed is worth saying even when the exit code already
	// shows it: at the default mode the user otherwise gets no output, a
	// nonzero code, and nothing to go on. Stdout is untouched - this only ever
	// goes to stderr. Two silences are deliberate: default mode, because a
	// caller who supplied a fallback has already said the miss is expected, and
	// Empty outside error mode, because an empty value is a legitimate answer
	// here rather than a failure - the same reason Ok counts it as fine.
	if status != shcl.Good && o.onBad != onBadDefault && (status != shcl.Empty || o.onBad == onBadError) {
		typeName := o.kind.name()
		if o.array {
			typeName = o.kind.name() + " array"
		}
		var reason string
		switch status {
		case shcl.BadType:
			// The text the typed read parsed: quotes off and escapes read,
			// so a quoted value is not quoted twice.
			if r := doc.ReadString(path); r.Raw != nil {
				if fix, ok := leadingZeroFix(r.Value); ok && o.kind == kindInt && !o.array {
					reason = fmt.Sprintf("value %s has a leading zero, so write %s", quoted(r.Value), fix)
				} else {
					reason = fmt.Sprintf("value %s is not a valid %s", quoted(r.Value), typeName)
				}
			} else {
				reason = fmt.Sprintf("value is not a valid %s", typeName)
			}
		case shcl.NotFound:
			reason = "no value at that path"
		case shcl.Empty:
			reason = "the value is empty"
		case shcl.Multiple:
			reason = "the path matches multiple instances"
		case shcl.BadPath:
			// Refused before the load, so only a library read meets it.
			reason = "not a usable path"
		}
		fmt.Fprintf(os.Stderr, "cannot read %s as %s: %s (in %s)\n", path, typeName, reason, file)
	}
	switch {
	case status == shcl.Good:
		emit(lines)
		return statusCode(status)
	case o.onBad == onBadDefault || (o.onBad == onBadFlag && (status == shcl.Empty || o.slots) && !(o.array && len(slots) == 0)):
		// Under flag, an empty value and a --slots listing print what
		// --default= would, with the status's exit code, so no type's zero
		// gets out. An array read with no slots, empty or missing, prints no
		// element, as before: one line there would read as one empty element.
		if len(slots) > 0 {
			// Array read: the default substitutes per bad slot; alignment holds.
			subbed := make([]string, len(lines))
			for i, l := range lines {
				if slotAt(i) == shcl.Good {
					subbed[i] = l
				} else {
					subbed[i] = o.def
				}
			}
			emit(subbed)
		} else if o.json {
			outln(jsonAt(0, o.def, len(lines), status))
		} else if o.slots {
			outf("%s\t%s\n", status, oneLine(o.def))
		} else if o.array {
			outln(oneLine(o.def))
		} else {
			outln(o.def)
		}
		if o.onBad == onBadDefault {
			return 0
		}
		return statusCode(status)
	case o.onBad == onBadError:
		// The message already went to stderr above; error mode differs only in
		// printing nothing on stdout.
		return statusCode(status)
	default:
		// Nothing on stdout, so a script that skips the exit code gets no zero
		// to carry on with.
		return statusCode(status)
	}
}

// leadingZeroFix gives what to write instead of an int with a leading zero,
// such as `0o644 for octal or 644 for decimal` for `0644`, or false when v has
// none. A read refuses one outside Loose (parseIntText in the library).
func leadingZeroFix(v string) (string, bool) {
	sign, body := "", strings.TrimPrefix(v, "+")
	if strings.HasPrefix(v, "-") {
		sign, body = "-", v[1:]
	}
	if len(body) < 2 || body[0] != '0' {
		return "", false
	}
	for i := 0; i < len(body); i++ {
		if body[i] < '0' || body[i] > '9' {
			return "", false
		}
	}
	digits := strings.TrimLeft(body, "0")
	if digits == "" {
		digits = "0"
	}
	octal := digits != "0"
	for i := 0; i < len(digits); i++ {
		if digits[i] > '7' {
			octal = false
		}
	}
	if octal {
		return sign + "0o" + digits + " for octal or " + sign + digits + " for decimal", true
	}
	return sign + digits, true
}

// quotedMax is how many characters of a value a message shows (diagTextMax
// in the library).
const quotedMax = 200

// quoted is a value's text, quoted for a message, the way the library shows
// a value: one line whatever it holds, with each character the way fmt writes
// it in quotes (see writeShown). Past quotedMax characters the middle is cut,
// and the length goes after the closing quote.
func quoted(s string) string {
	total := utf8.RuneCountInString(s)
	var b strings.Builder
	b.WriteByte('"')
	if total <= quotedMax {
		writeShown(&b, s)
	} else {
		half := quotedMax / 2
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
		writeShown(&b, s[:head]+"..."+s[tail:])
	}
	b.WriteByte('"')
	if total > quotedMax {
		fmt.Fprintf(&b, " (%d chars)", total)
	}
	return b.String()
}

// writeShown writes s the way fmt writes it in quotes, less the quotes, with
// a `"` as itself and a real escape mark as itself with its code after it, as
// the library's messages show one. The writer's own QuoteSegment does the
// escaping, so a message can't drift from fmt; those two are its first names
// on the escape list.
func writeShown(b *strings.Builder, s string) {
	const m = "\u25C9"
	rest := shcl.QuoteSegment(s)
	if rest != "" && (rest[0] == '"' || rest[0] == '\'') {
		rest = rest[1 : len(rest)-1]
	}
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
		switch name := after[:end]; name {
		case "DOUBLE_QUOTE":
			b.WriteByte('"')
		case "ESCAPE_CHAR":
			b.WriteString(m + " (U+25C9)")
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

func doFmt(o *opts) int {
	if len(o.args) != 1 {
		fmt.Fprintln(os.Stderr, "usage: shcl fmt [--write|-w] [options] FILE (see --help)")
		return 1
	}
	file := o.args[0]
	if o.write && file == "-" {
		fmt.Fprintln(os.Stderr, "fmt --write cannot rewrite stdin; drop --write to print, or pass a FILE")
		return 1
	}
	if o.write && !writeTargetOK(file) {
		return exitIO
	}
	doc, read, code := loadLayeredFrom(o, file, nil, false)
	if doc == nil {
		return code
	}
	// --check is migrate --check's sibling, and the spelling every other
	// formatter has: print nothing, and say by the exit code whether a rewrite
	// would change the file. It was `shcl fmt f | cmp -s - f` before.
	if o.check {
		// The save gate --write goes through is asked first, so 6 never
		// promises a rewrite the same command would refuse to make.
		if doc.NewerFormat() {
			fmt.Fprintf(os.Stderr, "%s: fmt --write would refuse: the document has lines from a newer format "+
				"than this reader's (see H006)\n", file)
			return 7
		}
		if line := olderLine(file, read); line != 0 {
			fmt.Fprintf(os.Stderr, "%s: fmt --write would refuse: line %d was written for an older format and reads "+
				"differently in this one; shcl upgrade converts the file first\n", file, line)
			return 7
		}
		if !o.lossy && doc.LostCount() != 0 {
			fmt.Fprintf(os.Stderr, "%s: fmt --write would refuse: it would delete %d line(s) or value(s) "+
				"from the file (--lossy overrides)\n", file, doc.LostCount())
			return 7
		}
		if doc.ToCanonical() == read {
			return 0
		}
		fmt.Fprintf(os.Stderr, "%s: not canonical; fmt --write would rewrite it\n", file)
		return 6
	}
	if o.write {
		return writeBack(doc, file, o, &read, false)
	}
	outs(doc.ToCanonical())
	return 0
}

// rewrittenLines numbers the lines migrate writes differently, counted from
// 1. The rewrite goes line for line and only appends, so line N of the input
// is line N of the output. It never touches a line's carriage returns, but the
// stamp ends an unterminated last line the way most lines end, which can put a
// CR after it, so those are left out of the compare.
func rewrittenLines(before, after string) []int {
	if before == "" {
		return nil
	}
	b := strings.Split(strings.TrimSuffix(before, "\n"), "\n")
	a := strings.Split(after, "\n")
	var lines []int
	for i := 0; i < len(b) && i < len(a); i++ {
		if strings.TrimRight(b[i], "\r") != strings.TrimRight(a[i], "\r") {
			lines = append(lines, i+1)
		}
	}
	return lines
}

// sayAmbiguous: the Ambiguous count, cut of it comma lists 2.x split inside a
// pair, which --from doesn't rewrite either (2026111016205702). Each kind says
// its own way out (2026112516450897).
func sayAmbiguous(file string, count, cut int, outcome string) {
	if cut > count {
		cut = count
	}
	if count > cut {
		fmt.Fprintf(os.Stderr, "%s: %d value(s) read one way under 2.x and another under these rules, and "+
			"the file doesn't say which it was written for; %s (--from=FORMAT rewrites them)\n", file, count-cut, outcome)
	}
	if cut != 0 {
		fmt.Fprintf(os.Stderr, "%s: %d value(s) have a comma inside a backtick, paren, bracket or brace pair, "+
			"which 2.x split there and nobody means; %s (quote them or split them by hand, then run again)\n",
			file, cut, outcome)
	}
}

// cutPairProbe: the from that counts a file's cut pairs, since told the file
// is 2.x, Ambiguous counts nothing else. The run is in memory and writes
// nothing.
const cutPairProbe = "2.0"

// doMigrate: a 2.x file rewritten for the current rules. The rewrite is text
// to text; the load after it is for the diagnostics and the save gate, the
// same gate `fmt --write` goes through.
func doMigrate(o *opts) int {
	if len(o.args) != 1 {
		fmt.Fprintln(os.Stderr, "usage: shcl migrate [options] FILE (see --help)")
		return 1
	}
	file := o.args[0]
	if o.write && file == "-" {
		fmt.Fprintln(os.Stderr, "migrate --write cannot rewrite stdin; drop --write to print, or pass a FILE")
		return 1
	}
	if o.write && !writeTargetOK(file) {
		return exitIO
	}
	text, err := readInput(file)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return exitIO
	}
	from := o.from
	m := shcl.Migrate(text, from)
	doc, code := loadDocFrom("", m.Text, o.strictness, false)
	if doc == nil {
		return code
	}
	sayDiagnosticsFrom("", doc.Diagnostics())
	// The file says it was written for these rules, so there is nothing to do
	// and nothing to write. Saying so beats printing the input back silently.
	if m.Current {
		// Without --from, only the file's own stamp makes it current. With it,
		// a format whose steps rewrite nothing does too, stamp or not.
		if from != "" && !shcl.Migrate(text, "").Current {
			fmt.Fprintf(os.Stderr, "%s: nothing to migrate: --from=%s reads the same as the current format\n", file, from)
		} else {
			fmt.Fprintf(os.Stderr, "%s: nothing to migrate: the file already names its format\n", file)
		}
		if !o.write && !o.check {
			outs(m.Text)
		}
		return 0
	}
	rc := 0
	if m.Ambiguous != 0 {
		// With --from, the only ones left are commas inside a pair.
		cut := m.Ambiguous
		if o.from == "" {
			cut = shcl.Migrate(text, cutPairProbe).Ambiguous
		}
		sayAmbiguous(file, m.Ambiguous, cut, "left as written")
		rc = 7
	}
	if m.Lost != 0 {
		fmt.Fprintf(os.Stderr, "%s: %d line(s) bound a value under 2.x that nothing binds now: bracket text "+
			"after the colon, a selector with a comma, a comma list with lines under it, or a quoted name "+
			"with a backslash escape (--lossy overrides)\n", file, m.Lost)
		if !o.lossy {
			rc = 7
		}
	}
	// With nothing ambiguous, the stamp is left off only when a raw block runs
	// to the end of the file, where the line would be the block's content.
	// Unstamped, the next run could not tell the file was migrated.
	if v, ok := shcl.FormatVersion(m.Text); m.Ambiguous == 0 && (!ok || v < shcl.FormatMajor) {
		fmt.Fprintf(os.Stderr, "%s: a raw block never closes, so there is nowhere to put the Format line; "+
			"close it and run migrate again\n", file)
		rc = 7
	}
	rewritten := rewrittenLines(text, m.Text)
	// A save keeps a line at an indent no level matches, but 2.x placed some
	// such lines by a looser rule and read them, so a migration that leaves
	// one has not brought the file across. With nothing lost, every one of
	// them is kept.
	misplaced := 0
	for _, d := range doc.Diagnostics() {
		if d.Code == "E012" || d.Code == "E018" {
			misplaced++
		}
	}
	if o.check {
		for _, n := range rewritten {
			fmt.Fprintf(os.Stderr, "%s:%d: migrate would rewrite this line\n", file, n)
		}
		// Same as fmt --check: the save gate --write goes through is asked
		// before 6, so 6 never promises a rewrite that would be refused.
		if rc == 0 {
			rc = migrateWouldRefuse(file, doc, misplaced, o)
		}
		if rc == 0 && len(rewritten) != 0 {
			rc = 6
		}
		return rc
	}
	if o.write {
		if rc != 0 {
			fmt.Fprintf(os.Stderr, "%s: refusing to rewrite; nothing changed\n", file)
			return rc
		}
		if doc.LostCount() != 0 && !o.lossy {
			fmt.Fprintf(os.Stderr, "%s: refusing to rewrite: the migrated text drops %d line(s) or value(s) "+
				"on load (--lossy overrides)\n", file, doc.LostCount())
			return 7
		}
		if misplaced != 0 && !o.lossy {
			fmt.Fprintf(os.Stderr, "%s: refusing to rewrite: the migrated text leaves %d line(s) unread "+
				"at an indent no open level matches (--lossy overrides)\n", file, misplaced)
			return 7
		}
		if !unchangedSinceRead(file, text) {
			return exitIO
		}
		// Only a rewrite leaves a 2.x original to keep. A file that just gains
		// the Format line reads the same either way, and may be a 3.0 file
		// with no stamp.
		old := ""
		if len(rewritten) != 0 {
			var err error
			v, ok := shcl.FormatVersion(text)
			if !ok {
				v = 2
			}
			if old, err = shcl.WriteBackup(file, text, v); err != nil {
				fmt.Fprintln(os.Stderr, err)
				return exitIO
			}
		}
		if err := shcl.WriteFileAtomic(file, m.Text); err != nil {
			fmt.Fprintln(os.Stderr, err)
			// With the original still in place the copy would only stand in
			// the way of the next run. A replace that fails part way on
			// windows can leave nothing at FILE, and then the copy is all
			// there is.
			if old != "" {
				if now, regular, rerr := readRegular(file); rerr == nil && regular && string(now) == text {
					_ = os.Remove(old)
				} else {
					fmt.Fprintf(os.Stderr, "%s: the original is %s\n", file, old)
				}
			}
			return exitIO
		}
		if old != "" {
			fmt.Fprintf(os.Stderr, "%s: migrated, %d line(s) rewritten; the original is %s\n", file, len(rewritten), old)
		} else {
			fmt.Fprintf(os.Stderr, "%s: migrated, %d line(s) rewritten\n", file, len(rewritten))
		}
		return 0
	}
	// The text itself keeps every line, so it prints whatever the gate says,
	// but the exit is the one --write would give, as for the refusals above
	// (2026100717500003).
	if rc == 0 {
		rc = migrateWouldRefuse(file, doc, misplaced, o)
	}
	outs(m.Text)
	return rc
}

// migrateWouldRefuse is the save gate migrate --write goes through, asked
// without writing: 7 with the reason on stderr when the write would refuse,
// else 0.
func migrateWouldRefuse(file string, doc *shcl.Document, misplaced int, o *opts) int {
	if o.lossy {
		return 0
	}
	if doc.LostCount() != 0 {
		fmt.Fprintf(os.Stderr, "%s: migrate --write would refuse: the migrated text drops %d line(s) or value(s) "+
			"on load (--lossy overrides)\n", file, doc.LostCount())
		return 7
	}
	if misplaced != 0 {
		fmt.Fprintf(os.Stderr, "%s: migrate --write would refuse: the migrated text leaves %d line(s) unread "+
			"at an indent no open level matches (--lossy overrides)\n", file, misplaced)
		return 7
	}
	return 0
}

// olderLine is the line a save of file, which held text, would put this format's stamp over unconverted, as the library's save refuses it, or 0. 0 for stdin, which no format is found for by a date (2026120215010501).
func olderLine(file, text string) int {
	if file == "-" {
		return 0
	}
	line, _ := shcl.UnconvertedLine(text, fileMtime(file))
	return line
}

// fileMtime is file's mtime in Unix seconds, as the library's UpgradeFile
// reads it. nil for stdin, and when it can't be read or is before 1970.
func fileMtime(file string) *int64 {
	if file == "-" {
		return nil
	}
	fi, err := os.Stat(file)
	if err != nil {
		return nil
	}
	t := fi.ModTime().Unix()
	if t < 0 {
		return nil
	}
	return &t
}

// cutPairs: the cut pairs among an upgrade's Ambiguous count.
func cutPairs(o *opts, text string, mtime *int64, count int) int {
	// With --from, the only ones left are commas inside a pair.
	if o.from != "" {
		return count
	}
	return shcl.UpgradeDated(text, mtime, cutPairProbe, false).Ambiguous
}

// doUpgrade: a file this shcl cannot load clean, backed up and written fresh:
// the library's UpgradeFile with --write, and its text half without, which
// prints the fresh text and touches nothing.
func doUpgrade(o *opts) int {
	if len(o.args) != 1 {
		fmt.Fprintln(os.Stderr, "usage: shcl upgrade [options] FILE (see --help)")
		return 1
	}
	file := o.args[0]
	if o.write && file == "-" {
		fmt.Fprintln(os.Stderr, "upgrade --write cannot rewrite stdin; drop --write to print, or pass a FILE")
		return 1
	}
	if o.write && !writeTargetOK(file) {
		return exitIO
	}
	// Read here with --write too, so a file that can't be read says why the
	// same way either way, and a refusal or a failed save still has the
	// load's diagnostics to print (2026101514324706).
	text, err := readInput(file)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return exitIO
	}
	// The mtime UpgradeFile reads, so the text half finds the same format.
	mtime := fileMtime(file)
	from := o.from
	var up shcl.Upgraded
	if o.write {
		if up, err = shcl.UpgradeFile(file, from, true); err != nil {
			sayDiagnosticsFrom("", shcl.UpgradeDated(text, mtime, from, true).Diagnostics)
			var ue *shcl.UpgradeError
			if errors.As(err, &ue) && ue.Kind == shcl.UpgradeAmbiguous {
				sayAmbiguous(file, ue.Count, cutPairs(o, text, mtime, ue.Count), "nothing written")
				return 7
			}
			if errors.As(err, &ue) && ue.Kind == shcl.UpgradeErrorsLeft {
				fmt.Fprintln(os.Stderr, err)
				return 7
			}
			fmt.Fprintln(os.Stderr, err)
			return exitIO
		}
	} else {
		up = shcl.UpgradeDated(text, mtime, from, true)
	}
	if up.Current {
		// Diagnostics is empty when current, but the file is still loaded, and
		// every loading subcommand says what its load found (2026101419280005).
		sayDiagnostics(shcl.Parse(up.Text).Diagnostics())
		fmt.Fprintf(os.Stderr, "%s: nothing to upgrade, left as is\n", file)
		if !o.write {
			outs(up.Text)
		}
		return 0
	}
	sayDiagnosticsFrom("", up.Diagnostics)
	if up.Ambiguous != 0 {
		sayAmbiguous(file, up.Ambiguous, cutPairs(o, text, mtime, up.Ambiguous), "nothing written")
		return 7
	}
	if len(up.ErrorsLeft) != 0 {
		fmt.Fprintln(os.Stderr, &shcl.UpgradeError{Kind: shcl.UpgradeErrorsLeft, Path: file, Lines: up.ErrorsLeft})
		return 7
	}
	if up.Lost != 0 {
		kept := ""
		if o.write {
			kept = "; the backup has them"
		}
		fmt.Fprintf(os.Stderr, "%s: %d line(s) or value(s) aren't in the fresh file%s\n", file, up.Lost, kept)
	}
	if o.write {
		fmt.Fprintf(os.Stderr, "%s: upgraded; the original is %s\n", file, up.Backup)
	} else {
		outs(up.Text)
	}
	return 0
}

// codeLine is `CODE  severity  summary` - the one line both explain forms lead
// with.
func codeLine(head string) string {
	f := strings.SplitN(head, "|", 3)
	for len(f) < 3 {
		f = append(f, "")
	}
	return fmt.Sprintf("%s  %-10s  %s", f[0], f[1], f[2])
}

// codeHeads is the head lines of the code table, in table order.
func codeHeads() []string {
	var heads []string
	for _, l := range strings.Split(codes, "\n") {
		if l != "" && !strings.HasPrefix(l, " ") {
			heads = append(heads, l)
		}
	}
	return heads
}

// retiredEntry is the explain entry for a retired code, and false when the
// code was never one.
func retiredEntry(code string) (string, bool) {
	for _, l := range strings.Split(strings.TrimSuffix(retired, "\n"), "\n") {
		f := strings.SplitN(l, "|", 3)
		for len(f) < 3 {
			f = append(f, "")
		}
		if f[0] != code {
			continue
		}
		if f[2] == "" {
			return fmt.Sprintf("%s\n  Loads no longer report %s, and no other code took its rule.\n",
				codeLine(code+"|retired|"+f[1]+", with no replacement"), code), true
		}
		return fmt.Sprintf("%s\n  Loads no longer report %s. 'shcl explain %s' has the rule now.\n",
			codeLine(code+"|retired|"+f[1]+", replaced by "+f[2]), code, f[2]), true
	}
	return "", false
}

func doExplain(o *opts) int {
	if len(o.args) == 0 {
		var body strings.Builder
		body.WriteString("Diagnostic codes:\n\n")
		for _, h := range codeHeads() {
			body.WriteString(codeLine(h) + "\n")
		}
		body.WriteString("\n'shcl explain CODE' has the rule behind one of them.\n")
		outf("\n%s\n", body.String())
		return 0
	}
	if len(o.args) > 1 {
		fmt.Fprintln(os.Stderr, "usage: shcl explain [CODE] (see --help)")
		return 1
	}
	code := asciiUpper(o.args[0])
	// The entry runs from its head line to the next one. Built up first, since
	// a code the table does not have prints nothing at all.
	var body strings.Builder
	found := false
	for _, l := range strings.Split(strings.TrimSuffix(codes, "\n"), "\n") {
		if !strings.HasPrefix(l, " ") {
			if found {
				break
			}
			found = strings.SplitN(l, "|", 2)[0] == code
			if found {
				body.WriteString(codeLine(l) + "\n")
			}
			continue
		}
		if found {
			body.WriteString(l + "\n")
		}
	}
	if !found {
		if entry, ok := retiredEntry(code); ok {
			outf("\n%s\n", entry)
			return 0
		}
		var names []string
		for _, h := range codeHeads() {
			names = append(names, strings.SplitN(h, "|", 2)[0])
		}
		fmt.Fprintf(os.Stderr, "unknown diagnostic code: %s%s (shcl explain lists them all)\n",
			code, suggest(names, code))
		return 1
	}
	outf("\n%s\n", body.String())
	return 0
}

// doTokens prints every line's spans, one line of output per input line: the
// indent length, then each token as kind=start-end with a mark for how it
// was quoted (', ", a backtick, or ? for a quote that never closed),
// offsets counted from the first character after the indent. A blank line
// and a comment line say so; every other line is tokenized on its own, raw
// bodies included, since this is the lexical view and not the parse.
func doTokens(o *opts) int {
	if len(o.args) != 1 {
		fmt.Fprintln(os.Stderr, "usage: shcl tokens FILE (see --help)")
		return 1
	}
	text, err := readInput(o.args[0])
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return exitIO
	}
	text = strings.TrimPrefix(text, "\ufeff")
	lines := strings.Split(text, "\n")
	for i := range lines {
		lines[i] = strings.TrimRight(lines[i], "\r")
	}
	if strings.HasSuffix(text, "\n") {
		lines = lines[:len(lines)-1]
	}
	span := func(p *shcl.Piece) string {
		mark := ""
		switch p.Quote {
		case shcl.QuoteSingle:
			mark = "'"
		case shcl.QuoteDouble:
			mark = "\""
		case shcl.QuoteBacktick:
			mark = "`"
		case shcl.QuoteOpen:
			mark = "?"
		}
		return fmt.Sprintf("%d-%d%s", p.Start, p.End, mark)
	}
	var tok shcl.Tokens
	var out strings.Builder
	for i, line := range lines {
		ilen := 0
		for ilen < len(line) && (line[ilen] == ' ' || line[ilen] == '\t') {
			ilen++
		}
		rest := strings.TrimRight(line[ilen:], " \t\r")
		fmt.Fprintf(&out, "%d:%d", i+1, ilen)
		if rest == "" {
			out.WriteString(" blank\n")
			continue
		}
		// The parser takes a leading carriage return off with the indent's blanks.
		body := strings.TrimLeft(rest, " \t\r")
		lead := len(rest) - len(body)
		if strings.HasPrefix(body, "#") {
			out.WriteString(" comment\n")
			continue
		}
		// A list item and a fence line are value halves on their own. A `-` is
		// an item when a blank or the end follows it (20260923 item 12).
		item := body == "-" || strings.HasPrefix(body, "- ") || strings.HasPrefix(body, "-\t") || strings.HasPrefix(body, "-\r")
		fence := strings.HasPrefix(body, "```") || strings.HasPrefix(body, "~~~")
		if item || fence {
			from := lead
			if item {
				from = lead + 1
			}
			shcl.TokenizeValue(rest, from, shcl.RulesCurrent, &tok)
			if item {
				out.WriteString(" item")
			} else {
				out.WriteString(" fence")
			}
			fmt.Fprintf(&out, " value=%d-%d", tok.Value[0], tok.Value[1])
			pushArray(&out, &tok)
			for k := range tok.Elements {
				fmt.Fprintf(&out, " elem=%s", span(&tok.Elements[k]))
			}
			if tok.Comment >= 0 {
				fmt.Fprintf(&out, " comment=%d", tok.Comment)
			}
			out.WriteByte('\n')
			continue
		}
		shcl.Tokenize(rest, ':', false, shcl.RulesCurrent, &tok)
		for k := range tok.Segments {
			seg := &tok.Segments[k]
			kind := "name"
			if seg.Star {
				kind = "star"
			}
			fmt.Fprintf(&out, " %s=%s", kind, span(&seg.Name))
			if seg.Selector != nil {
				fmt.Fprintf(&out, " sel=%s", span(seg.Selector))
			}
		}
		if tok.Sep >= 0 {
			fmt.Fprintf(&out, " sep=%d value=%d-%d", tok.Sep, tok.Value[0], tok.Value[1])
			pushArray(&out, &tok)
			for k := range tok.Elements {
				fmt.Fprintf(&out, " elem=%s", span(&tok.Elements[k]))
			}
		}
		if tok.Comment >= 0 {
			fmt.Fprintf(&out, " comment=%d", tok.Comment)
		}
		if tok.Fault >= 0 {
			fmt.Fprintf(&out, " fault=%d:%s", tok.Fault, tok.FaultReason)
		}
		out.WriteByte('\n')
	}
	outs(out.String())
	return 0
}

// pushArray writes a bracket array's `[` and, when it is malformed, where and
// why.
func pushArray(out *strings.Builder, tok *shcl.Tokens) {
	if tok.Array >= 0 {
		fmt.Fprintf(out, " array=%d", tok.Array)
	}
	if tok.ArrayFault >= 0 {
		fmt.Fprintf(out, " array-fault=%d:%s", tok.ArrayFault, tok.ArrayFaultReason)
	}
}

// intGrammar matches the reference's i64 FromStr: optional single sign, then
// one or more ASCII digits, nothing else.
func intGrammar(s string) bool {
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

// floatGrammar matches the reference's f64 FromStr: optional sign, then
// inf|infinity|nan (any case) or ASCII-digit decimal with optional fraction
// and exponent. No hex, no underscores, no whitespace.
func floatGrammar(s string) bool {
	if s != "" && (s[0] == '+' || s[0] == '-') {
		s = s[1:]
	}
	if s == "" {
		return false
	}
	low := asciiLower(s)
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

// parseOpInt gates an ops int like the reference: grammar first, then range.
// A leading zero is refused, as a read refuses it: `0644` or a umask's `0022`
// is octal to whoever wrote it.
func parseOpInt(s string) (int64, error) {
	body := s
	if strings.HasPrefix(s, "+") || strings.HasPrefix(s, "-") {
		body = s[1:]
	}
	if !intGrammar(s) || (len(body) > 1 && body[0] == '0') {
		return 0, fmt.Errorf("bad int: %s", s)
	}
	n, err := strconv.ParseInt(s, 10, 64)
	if err != nil {
		return 0, fmt.Errorf("bad int: %s", s)
	}
	return n, nil
}

// parseOpFloat gates an ops float like the reference. The language's own
// float reader takes inf and nan, and overflow ends up on them too; the
// document's reader does not, so they are bad values here, the way a bad
// datetime is.
func parseOpFloat(s string) (float64, error) {
	if !floatGrammar(s) {
		return 0, fmt.Errorf("bad float: %s", s)
	}
	n, err := strconv.ParseFloat(s, 64)
	if err != nil || math.IsInf(n, 0) || math.IsNaN(n) {
		return 0, fmt.Errorf("bad float: %s", s)
	}
	return n, nil
}

// opText resolves an ops-script value's escapes, `◉TAB◉` and `◉NEWLINE◉` and
// the rest of the file's names, so a tab or a line break can sit on one op
// line. A backslash is text, as in a file (2026100717500002). The file's own
// reader does it, on the value in quotes, so the two can't drift.
func opText(s string) (string, error) {
	if !strings.Contains(s, "◉") {
		return s, nil
	}
	var text string
	if strings.Contains(s, `"`) && !strings.Contains(s, "'") {
		text = "v: '" + s + "'\n"
	} else {
		text = "v: \"" + strings.ReplaceAll(s, `"`, "◉DOUBLE_QUOTE◉") + "\"\n"
	}
	doc := shcl.Parse(text)
	for _, d := range doc.Diagnostics() {
		if d.Severity == shcl.SeverityError {
			return "", errors.New(d.Message)
		}
	}
	return doc.ReadString("v").Value, nil
}

func applyOp(doc *shcl.Document, line string) error {
	f := strings.Split(line, "\t")
	// Every op but the array forms takes a fixed number of tab-separated
	// fields. Extra ones used to be dropped, so a `raw` whose content held a
	// literal tab lost everything after it and still reported success; the
	// escape for a tab inside a value is `◉TAB◉`. Missing ones read as empty,
	// so `raw<TAB>n<TAB>info` wrote an empty block (2026101407100003).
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
	// Any number of elements, none included, but always a PATH.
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
	var arr []string
	if len(f) > 2 {
		arr = f[2:]
	}
	pint := parseOpInt
	pflt := parseOpFloat
	pbool := func(s string) (bool, error) {
		switch s {
		case "true":
			return true, nil
		case "false":
			return false, nil
		}
		return false, fmt.Errorf("bad bool: %s", s)
	}
	ints := func(xs []string) ([]int64, error) {
		out := make([]int64, len(xs))
		for i, s := range xs {
			n, err := pint(s)
			if err != nil {
				return nil, err
			}
			out[i] = n
		}
		return out, nil
	}
	flts := func(xs []string) ([]float64, error) {
		out := make([]float64, len(xs))
		for i, s := range xs {
			n, err := pflt(s)
			if err != nil {
				return nil, err
			}
			out[i] = n
		}
		return out, nil
	}
	bools := func(xs []string) ([]bool, error) {
		out := make([]bool, len(xs))
		for i, s := range xs {
			b, err := pbool(s)
			if err != nil {
				return nil, err
			}
			out[i] = b
		}
		return out, nil
	}
	text := func(s string) (string, error) {
		t, err := opText(s)
		if err != nil {
			return "", fmt.Errorf("cannot write %s: %w", path, err)
		}
		return t, nil
	}
	strs := func(xs []string) ([]string, error) {
		out := make([]string, len(xs))
		for i, s := range xs {
			t, err := text(s)
			if err != nil {
				return nil, err
			}
			out[i] = t
		}
		return out, nil
	}
	dt := func(s string) (shcl.DateTime, error) {
		x, ok := shcl.ParseDateTime(s)
		if !ok {
			return x, fmt.Errorf("bad datetime: %s", s)
		}
		return x, nil
	}
	dts := func(xs []string) ([]shcl.DateTime, error) {
		out := make([]shcl.DateTime, len(xs))
		for i, s := range xs {
			x, err := dt(s)
			if err != nil {
				return nil, err
			}
			out[i] = x
		}
		return out, nil
	}
	wrote := shcl.SetOk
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
		t, err := text(v)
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
		t, err := text(v)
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
	case "raw", "raw-default":
		t, err := text(get(3))
		if err != nil {
			return err
		}
		if f[0] == "raw" {
			wrote = doc.SetRaw(path, t, v)
		} else {
			wrote = doc.SetRawDefault(path, t, v)
		}
	case "empty":
		wrote = doc.SetEmpty(path)
	case "comment":
		t, err := text(v)
		if err != nil {
			return err
		}
		wrote = doc.SetComment(path, t)
	case "remove", "clear-comments":
		if unusablePath(doc, path) {
			return fmt.Errorf("cannot %s %s: %s", f[0], path, badPath(path))
		}
		if f[0] == "remove" {
			doc.Remove(path)
		} else {
			doc.ClearComments(path)
		}
		wrote = shcl.SetOk
	case "banner":
		// The second field is on or off, not a path.
		if path != "on" && path != "off" {
			return fmt.Errorf("bad banner: %s (on or off)", path)
		}
		doc.SetBanner(path == "on")
		wrote = shcl.SetOk
	default:
		// An op indented with a tab has nothing before its first tab, and the
		// message used to name nothing (2026101514324709).
		if strings.Trim(f[0], " \r") == "" {
			return errors.New("unknown op: none before the first tab")
		}
		return fmt.Errorf("unknown op: %s", f[0])
	}
	if wrote != shcl.SetOk {
		return fmt.Errorf("cannot write %s: %s", path, refusal(wrote, path))
	}
	return nil
}

func doSet(o *opts) int {
	if len(o.args) != 1 {
		fmt.Fprintln(os.Stderr, "usage: shcl set [--write|-w] [options] FILE (see --help)")
		return 1
	}
	file := o.args[0]
	if o.write && file == "-" {
		fmt.Fprintln(os.Stderr, "set --write cannot rewrite stdin; drop --write to print, or pass a FILE")
		return 1
	}
	if o.write && !writeTargetOK(file) {
		return exitIO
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
	// format it is. Comments in an otherwise empty document are the document's
	// trailing trivia, so the edits go above it and the write still goes
	// through the library's save gate.
	// The --layer files sit under it and --set overrides sit on top, before
	// ops, through the same fold every other subcommand uses.
	creating := o.write && file != "-" && pathAbsent(file)
	var given *string
	if creating {
		banner := ""
		if !o.noBanner {
			banner = shcl.GenBanner
		}
		given = &banner
	} else if file == "-" && len(o.sets) == 0 {
		empty := ""
		given = &empty
	}
	// Lines the edits leave alone are written back as they were, so a
	// hand-kept file stays the way it was kept. A created file has none.
	doc, read, code := loadLayeredFrom(o, file, given, !creating)
	if doc == nil {
		return code
	}
	// --set gives the edits, so stdin is left alone: reading it here would
	// block on the console for anyone who passed edits as options.
	var ops []byte
	if len(o.sets) == 0 {
		var err error
		// Say so before blocking at a terminal, where nothing on stdin used to
		// read as a hang. A pipe gets no note, since a script piping ops in
		// knows (2026100717500018). The program-name prefix marks it as a
		// notice; errors have none.
		if stdinIsTerminal() {
			fmt.Fprintln(os.Stderr, "shcl: reading write-ops from stdin (one op per line, tab-separated; end with EOF)")
		}
		ops, err = io.ReadAll(os.Stdin)
		// Nothing attached is an empty script, as it's an empty document
		// (2026101514324710), but not when some of it came first.
		if err != nil && (len(ops) > 0 || !stdinUnattached(err)) {
			fmt.Fprintf(os.Stderr, "stdin: %s\n", pathErrReason(err))
			return exitIO
		}
		// The reference reads ops via read_to_string; mirror its UTF-8 failure,
		// which is a stream that could not be read, not a usage error.
		if !utf8.Valid(ops) {
			fmt.Fprintln(os.Stderr, "stdin: stream did not contain valid UTF-8")
			return exitIO
		}
	}
	// Byte order marks off the front: Windows PowerShell 5.1 puts one or more
	// before text it pipes to a program (20260924 item 7), and the first op
	// then read as unknown. No op starts with one.
	for n, line := range strings.Split(strings.TrimLeft(string(ops), "\ufeff"), "\n") {
		line = strings.TrimSuffix(line, "\r") // match Rust lines() CRLF handling
		// A line of blanks is skipped like an empty one, and blanks before a
		// `#` still make a comment, so an indented here-doc isn't read as ops
		// with no name (2026101407100005, 2026101419280004).
		lead := strings.TrimLeft(line, " \t\r")
		if lead == "" || strings.HasPrefix(lead, "#") {
			continue
		}
		if aerr := applyOp(doc, line); aerr != nil {
			// Every op error is a usage error, so the pointer goes on here
			// rather than on each message (2026101407100007).
			fmt.Fprintf(os.Stderr, "op line %d: %s (see --help)\n", n+1, aerr)
			return 1
		}
	}
	if o.write {
		// "Create" was decided before the wait on stdin, so a file that turned
		// up meanwhile is refused rather than replaced.
		if creating && !pathAbsent(file) {
			fmt.Fprintf(os.Stderr, "%s: %s\n", file, appeared)
			return exitIO
		}
		// The banner seeded an empty document, so the blank line above it was
		// the document's first and the parse drops those on purpose. Put it
		// back now that the edits sit above it, so a created file reads the
		// way init's output does.
		if creating && !o.noBanner {
			text := doc.ToCanonical()
			if head, ok := strings.CutSuffix(text, shcl.GenBanner); ok && head != "" && !strings.HasSuffix(head, "\n\n") {
				doc = shcl.Parse(head + "\n" + shcl.GenBanner)
			}
		}
		// A file that was there is read again first, for the same wait.
		if creating {
			return writeBack(doc, file, o, nil, false)
		}
		return writeBack(doc, file, o, &read, true)
	}
	// `shcl set f ... > f.new && mv f.new f` is a common edit, so the print
	// answers the way --write would: the same refusal, and the same word when
	// the lines could not be kept. Only a print with no layers tried to keep
	// them (2026100717500003).
	if doc.NewerFormat() {
		fmt.Fprintf(os.Stderr, "%s: refusing to print: the document has lines from a newer format "+
			"than this reader's (see H006)\n", file)
		return 7
	}
	if line := olderLine(file, read); line != 0 {
		fmt.Fprintf(os.Stderr, "%s: refusing to print: line %d was written for an older format and reads "+
			"differently in this one; shcl upgrade converts the file first\n", file, line)
		return 7
	}
	text, kept, err := doc.ToTextKeepLines()
	if err != nil {
		fmt.Fprintf(os.Stderr, "%s: %v\n", file, err)
		return 7
	}
	if !kept && !o.lossy && doc.LostCount() > 0 {
		fmt.Fprintf(os.Stderr, "%s: refusing to print: this result would delete %d line(s) or value(s) "+
			"from the file (--lossy overrides)\n", file, doc.LostCount())
		return 7
	}
	outs(text)
	if !kept && len(o.layers) == 0 {
		fmt.Fprintf(os.Stderr, "%s: printed in the canonical form; the lines could not be kept as they were\n", file)
	}
	return 0
}

// schemaFor is the schema check validates against: --schema, else the one the
// file names on its Schema line, read by the library's rules. A URL is left to
// editors, since a check that reads the network because of a line in a file
// is not one to run unattended. ok is false when there is nothing to validate
// against; an error is a schema that cannot be read.
func schemaFor(o *opts, file, text string) (string, bool, error) {
	if o.schemaSet {
		t, err := readInput(o.schema)
		return t, err == nil, err
	}
	named := shcl.ReadNamedSchema(text, file)
	switch named.Status {
	case shcl.SchemaGood:
		return named.Text, true, nil
	case shcl.SchemaNotFound, shcl.SchemaEmpty:
		return "", false, nil
	case shcl.SchemaURL:
		fmt.Fprintf(os.Stderr, "the file names its schema by URL (%s), which check doesn't fetch; pass --schema=SCHEMA to validate against it\n", named.Path)
		return "", false, nil
	}
	return "", false, errors.New(named.Message)
}

// stdinIsTerminal says whether stdin is a terminal. The platform builds swap in
// an exact test; a character device is the guess elsewhere, /dev/null included.
var stdinIsTerminal = func() bool {
	fi, err := os.Stdin.Stat()
	return err == nil && fi.Mode()&os.ModeCharDevice != 0
}

func doCheck(o *opts) int {
	if len(o.args) != 1 {
		fmt.Fprintln(os.Stderr, "usage: shcl check [options] FILE (see --help)")
		return 1
	}
	text, err := readInput(o.args[0])
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return exitIO
	}
	// A strict load fails and still hands back the document it recovered, which
	// is what the library's one-shot Validate walks. So the schema half runs
	// either way: at strict a user was getting less out of check than at
	// standard on the same file, and check writes nothing, so fmt's refusal to
	// rewrite a strict-failing document does not apply.
	doc, perr := shcl.ParseWith(text, o.strictness)
	strictFailed := perr != nil
	diags := doc.Diagnostics()
	// --schema: append validation diagnostics under the same contract. The
	// schema itself always loads at Standard (a program artifact); one that
	// does not load cleanly is a single V099 schema fault.
	stext, ok, err := schemaFor(o, o.args[0], text)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return exitIO
	}
	if ok {
		sdoc := shcl.Parse(stext)
		bad := false
		for _, sd := range sdoc.Diagnostics() {
			if sd.Severity == shcl.SeverityError {
				bad = true
			}
		}
		if bad {
			for _, sd := range sdoc.Diagnostics() {
				fmt.Fprintln(os.Stderr, "schema", shcl.FormatDiagnostic(sd))
			}
			diags = append(diags, shcl.Diagnostic{
				Line: 0, Severity: shcl.SeverityError, Message: "schema failed to load", Code: "V099",
			})
		} else {
			// The schema's own load has something to say too: an H001 on a
			// repeated `allowed` is what explains the V092 below it. On
			// stderr with the schema's own line numbers, the way a V099's
			// are - stdout is the code contract.
			for _, sd := range sdoc.Diagnostics() {
				fmt.Fprintln(os.Stderr, "schema", shcl.FormatDiagnostic(sd))
			}
			diags = append(diags, doc.Validate(sdoc)...)
			diags = shcl.SuppressDeclaredRepeats(sdoc, diags)
			diags = shcl.SuppressDeclaredReopens(sdoc, diags)
		}
	}
	// stdout gets the stable codes - the cross-binding contract. The prose is
	// per-binding voice and goes to stderr (which the differential check drops).
	// A V090-V095 line number is a SCHEMA line (the code table says so); the
	// prose names the file so the two number spaces cannot be confused.
	errorCount := 0
	for _, d := range diags {
		outf("line %d: %s: %s\n", d.Line, d.Severity, d.Code)
		if d.Severity == shcl.SeverityError {
			errorCount++
		}
	}
	sayDiagnostics(diags)
	// The codes are the portable half of a diagnostic and nothing else on
	// screen says where to look one up.
	if len(diags) > 0 {
		fmt.Fprintln(os.Stderr, "(run 'shcl explain CODE' for the rule behind a code)")
	}
	switch {
	case strictFailed:
		outf("strict load failed: %d diagnostic(s)\n", len(diags))
		return 6
	case errorCount > 0:
		// Loaded, but lines were dropped: nonzero so a CI gate on check catches it.
		outf("failed: %d diagnostic(s), %d error(s)\n", len(diags), errorCount)
		return 6
	default:
		outf("ok (%d diagnostic(s))\n", len(diags))
		return 0
	}
}

func doInit(o *opts) int {
	if len(o.args) != 0 {
		fmt.Fprintln(os.Stderr, "init takes no file argument (see --help)")
		return 1
	}
	if !o.schemaSet {
		fmt.Fprintln(os.Stderr, "init needs --schema=FILE (see --help)")
		return 1
	}
	stext, err := readInput(o.schema)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return exitIO
	}
	// The schema always loads at Standard - a program artifact, not user data.
	sdoc := shcl.Parse(stext)
	bad := false
	for _, d := range sdoc.Diagnostics() {
		if d.Severity == shcl.SeverityError {
			bad = true
		}
	}
	if bad {
		for _, d := range sdoc.Diagnostics() {
			fmt.Fprintln(os.Stderr, "schema", shcl.FormatDiagnostic(d))
		}
		fmt.Fprintln(os.Stderr, "init: schema failed to load")
		// A broken schema is a config-semantics failure, not a usage error:
		// same exit as `check --schema` reporting it.
		return 6
	}
	text, faults := shcl.Generate(sdoc, o.noBanner)
	if faults != nil {
		sayDiagnostics(faults)
		fmt.Fprintln(os.Stderr, "init: schema has faults")
		return 6
	}
	outs(text)
	return 0
}

// The characters a listing quotes as a line break: each one a consumer's line
// split may break at, and each one fmt escapes (2026110613470324).
// gen-escapes.py: begin
// Generated from Unicode 18.0 by cicd/utility/gen-escapes.py. Edit the script, not this block.
const lineBreaks = "\u000A\u000B\u000C\u000D\u001C\u001D\u001E\u0085\u2028\u2029"

// gen-escapes.py: end

// oneLine renders a value for a one-per-line listing. `instances` promises one
// line per instance, and a value holding a line break broke that, so a caller
// splitting on newlines counted more instances than `count` reports. Only such
// a value changes: anything else comes out as it is. It comes out quoted with
// the writer's escapes, `"a◉NEWLINE◉b"`, as `init` writes a default. A line
// break is never bare in a name either, so QuoteSegment gives exactly that.
func oneLine(v string) string {
	if !strings.ContainsAny(v, lineBreaks) {
		return v
	}
	return shcl.QuoteSegment(v)
}

func doEnum(o *opts, wantCount bool) int {
	if len(o.args) != 2 {
		name := "instances"
		if wantCount {
			name = "count"
		}
		fmt.Fprintf(os.Stderr, "usage: shcl %s [options] FILE PATH (see --help)\n", name)
		return 1
	}
	file, path := o.args[0], o.args[1]
	if refuseReadPath(path) {
		return 1
	}
	doc, code := loadLayered(o, file)
	if doc == nil {
		return code
	}
	sayIndexHints(doc, path)
	if wantCount {
		outln(doc.Count(path))
	} else if o.json || o.paths {
		r := doc.ReadFields(path)
		if r.Status != shcl.Good {
			return listMiss(r.Status, path, file)
		}
		for _, f := range r.Value {
			if o.json {
				outln(jsonLine(f.Path, nil, f.Value, f.Line, nil))
			} else {
				outln(f.Path)
			}
		}
	} else {
		r := doc.ReadInstances(path)
		if r.Status != shcl.Good {
			return listMiss(r.Status, path, file)
		}
		for _, v := range r.Value {
			outln(oneLine(v))
		}
	}
	return 0
}

// listMiss: a list that reaches nothing exits 3, as get does, so a script can
// tell a missing section from an empty one, which lists nothing at 0. count
// needs no such exit, since its 0 already says it.
func listMiss(st shcl.Status, path, file string) int {
	reason := "no field at that path"
	if st == shcl.BadPath {
		// Refused before the load, so only a library read meets it.
		reason = "not a usable path"
	}
	fmt.Fprintf(os.Stderr, "cannot list %s: %s (in %s)\n", path, reason, file)
	return statusCode(st)
}

// jsonLine is one line of --json output. The keys always come in this order,
// and only what JSON requires is escaped, the way `jq -c` writes it, so the
// four CLIs agree byte for byte and a line run through `jq -c .` comes back
// the same.
func jsonLine(path string, name *string, value string, line int, st *shcl.Status) string {
	var b strings.Builder
	b.Grow(len(path) + len(value) + 40)
	b.WriteString(`{"path":`)
	pushJSON(&b, path)
	if name != nil {
		b.WriteString(`,"name":`)
		pushJSON(&b, *name)
	}
	b.WriteString(`,"value":`)
	pushJSON(&b, value)
	b.WriteString(`,"line":`)
	b.WriteString(strconv.Itoa(line))
	if st != nil {
		b.WriteString(`,"status":"`)
		b.WriteString(st.String())
		b.WriteByte('"')
	}
	b.WriteByte('}')
	return b.String()
}

func pushJSON(b *strings.Builder, s string) {
	b.WriteByte('"')
	for _, c := range s {
		switch {
		case c == '"':
			b.WriteString(`\"`)
		case c == '\\':
			b.WriteString(`\\`)
		case c == '\n':
			b.WriteString(`\n`)
		case c == '\r':
			b.WriteString(`\r`)
		case c == '\t':
			b.WriteString(`\t`)
		case c == '\b':
			b.WriteString(`\b`)
		case c == '\f':
			b.WriteString(`\f`)
		case c < ' ' || c == 0x7f:
			fmt.Fprintf(b, `\u%04x`, c)
		default:
			b.WriteRune(c)
		}
	}
	b.WriteByte('"')
}

// doChildren: child field names under a path, one per line, in file order and
// with duplicates kept. PATH may be left out to enumerate the top level. Each
// name comes out in the form a path accepts, so one holding a dot or a quote
// splices back into a path with no further work.
func doChildren(o *opts) int {
	var file, path string
	switch len(o.args) {
	case 1:
		file = o.args[0]
	case 2:
		file, path = o.args[0], o.args[1]
	default:
		fmt.Fprintln(os.Stderr, "usage: shcl children [options] FILE [PATH] (see --help)")
		return 1
	}
	// The empty path is the top level here, as the library documents it.
	if path != "" && refuseReadPath(path) {
		return 1
	}
	doc, code := loadLayered(o, file)
	if doc == nil {
		return code
	}
	sayIndexHints(doc, path)
	if o.json {
		r := doc.ReadChildFields(path)
		if r.Status != shcl.Good {
			return listMiss(r.Status, path, file)
		}
		for _, f := range r.Value {
			outln(jsonLine(f.Path, &f.Name, f.Value, f.Line, nil))
		}
		return 0
	}
	r := doc.ReadChildren(path)
	if r.Status != shcl.Good {
		return listMiss(r.Status, path, file)
	}
	for _, name := range r.Value {
		outln(shcl.QuoteSegment(name))
	}
	return 0
}

// doPaths: every field path in the document, one per line, in file order and
// deduplicated - the whole-document counterpart of doChildren.
func doPaths(o *opts) int {
	if len(o.args) != 1 {
		fmt.Fprintln(os.Stderr, "usage: shcl paths [options] FILE (see --help)")
		return 1
	}
	doc, code := loadLayered(o, o.args[0])
	if doc == nil {
		return code
	}
	if o.json {
		for _, f := range doc.Fields() {
			outln(jsonLine(f.Path, nil, f.Value, f.Line, nil))
		}
		return 0
	}
	for _, p := range doc.Paths() {
		outln(p)
	}
	return 0
}

var commands = [...]string{"get", "set", "fmt", "check", "init", "count", "instances", "children", "paths", "migrate", "upgrade", "tokens", "explain"}

func run() int {
	argv := os.Args[1:]
	for _, a := range argv {
		if !utf8.ValidString(a) {
			fmt.Fprintln(os.Stderr, "invalid argument encoding (expected UTF-8)")
			return 1
		}
	}
	asked := askedFor(argv)
	// Asking for nothing at all asks for the help, and so does the `help` word,
	// which comes first on the line when it is there.
	if len(argv) == 0 || argv[0] == "help" {
		has := false
		for _, a := range asked {
			has = has || a == "help"
		}
		if !has {
			asked = append([]string{"help"}, asked...)
		}
	}
	// One convention: each output asked for prints once, in the order asked,
	// and the run succeeds. Blank lines go before, between and after, to set
	// the text off from the prompts around it. A lone `--version` is what a
	// script reads, so it goes out bare.
	if len(asked) > 0 {
		var blocks []string
		for _, want := range asked {
			switch want {
			case "help":
				topic, code := helpTopic(argv)
				if code != 0 {
					return code
				}
				if topic == "" {
					blocks = append(blocks, help)
				} else {
					blocks = append(blocks, helpFor(topic))
				}
			case "version":
				blocks = append(blocks, versionText)
			case "about":
				blocks = append(blocks, about)
			default:
				blocks = append(blocks, donate)
			}
		}
		if len(asked) == 1 && asked[0] == "version" {
			outf("%s", versionText)
		} else {
			outf("\n%s\n", strings.Join(blocks, "\n"))
		}
		return 0
	}
	cmd := argv[0]
	known := false
	for _, c := range commands {
		if c == cmd {
			known = true
			break
		}
	}
	if !known {
		// Before the options are judged, so a typo in the command is reported
		// as that and not as an option the wrong command cannot take.
		if strings.HasPrefix(cmd, "-") && cmd != "--" {
			name := strings.SplitN(cmd, "=", 2)[0]
			if knownOption(name) {
				// It is a real option, just in front of the subcommand. Calling
				// it unknown and then suggesting the same spelling back says
				// nothing about what is actually wrong.
				fmt.Fprintf(os.Stderr, "option %s goes after the subcommand (see --help)\n", name)
			} else {
				fmt.Fprintf(os.Stderr, "unknown option: %s%s (see --help)\n",
					cmd, optionHint(name))
			}
		} else {
			fmt.Fprintf(os.Stderr, "unknown command: %s%s (see --help)\n",
				cmd, suggest(commandNames(), cmd))
		}
		return 1
	}
	o, err := parseOpts(argv[1:])
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return 1
	}
	if code := checkOpts(argv[0], o); code != 0 {
		return code
	}
	// A value option in space form takes the next word, so `check --schema FILE`
	// leaves no FILE and the usage line alone never says where it went. Judged
	// after the options, so an option the command does not take is named as
	// that. init and explain want no FILE.
	if cmd != "init" && cmd != "explain" && len(o.args) == 0 && o.swallowedOpt != "" {
		fmt.Fprintf(os.Stderr, "option %s took '%s' as its value, so no FILE is left; write it %s=VALUE\n",
			o.swallowedOpt, o.swallowedValue, o.swallowedOpt)
		return 1
	}
	// Every command spelled out, and the last arm a refusal rather than a
	// fall-through: with a default arm, adding a name to commands without
	// adding one here quietly ran whichever command the default named, with no
	// compile error and no message. run() gates on commands first, so the arm
	// below is only reachable through that mistake.
	switch argv[0] {
	case "get":
		return doGet(o)
	case "set":
		return doSet(o)
	case "fmt":
		return doFmt(o)
	case "check":
		return doCheck(o)
	case "init":
		return doInit(o)
	case "count":
		return doEnum(o, true)
	case "instances":
		return doEnum(o, false)
	case "children":
		return doChildren(o)
	case "paths":
		return doPaths(o)
	case "migrate":
		return doMigrate(o)
	case "upgrade":
		return doUpgrade(o)
	case "tokens":
		return doTokens(o)
	case "explain":
		return doExplain(o)
	default:
		fmt.Fprintf(os.Stderr, "%s: no dispatch arm (see --help)\n", argv[0])
		return 1
	}
}

func main() {
	os.Exit(run())
}
