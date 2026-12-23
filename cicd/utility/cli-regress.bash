#!/usr/bin/env bash

##	Purpose:
##		Pin CLI behavior the conformance corpus structurally cannot reach: a
##		closed stdin or stdout, '-' named twice on one command line, a carriage
##		return at the end of an ops line, the shape of an op-script error, and
##		whether a read failure still names its cause. Plus the one thing about
##		the help text a diff between bindings cannot see: how wide it is. Every
##		row runs against every binding and is checked against a fixed
##		expectation, not against the other bindings - four-way agreement proves
##		parity, not correctness, and each of these was a defect all four shared.
##
##		stdout and the exit code are contract and are matched exactly. stderr
##		wording is per-binding voice, so a row matches it with a regex that has
##		to hold for all four, or exactly where all four say the same thing.
##	Syntax:
##		cli-regress.bash NAME|CLI [NAME|CLI ...]
##	Exit: 0 = every row passes everywhere, 1 = a row failed, 2 = usage.
##	History: At bottom of script.

##	Copyright (c) 2026 Bubbles
##	Licensed under The MIT License (MIT). Full text at:
##		https://mit-license.org/
##	SPDX-License-Identifier: MIT


set -Eeuo pipefail

repoDir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
## Read by the include: one status line per test, with its test ID.
# shellcheck disable=SC2034
testWhere="cli-regress" testCounter="nBad"
# shellcheck disable=SC1091
source "${repoDir}/cicd/utility/include/test-id.bash"
# shellcheck disable=SC1091
source "${repoDir}/cicd/utility/include/safe-rm.bash"
bindings=()
while (($#)); do case "$1" in
	-h|--help) grep -E '^##' "$0" | sed 's/^##\t\?//'; exit 0 ;;
	*)         bindings+=("$1"); shift ;;
esac; done
((${#bindings[@]})) || { echo "cli-regress: no bindings given" >&2; exit 2; }
for b in "${bindings[@]}"; do
	cli="${b#*|}"
	[[ -x "${cli}" ]] || { echo "cli-regress: binding CLI not executable: ${cli}" >&2; exit 2; }
done

case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) onWindows=1 ;; *) onWindows=0 ;; esac
## Stock macOS has no timeout, adn every row then failed at 127.
command -v timeout >/dev/null 2>&1 || { echo "cli-regress: needs timeout (GNU coreutils on macOS)" >&2; exit 2; }
## GNU stat on Linux and msys, BSD stat on macOS and FreeBSD. %a is the mode as
## GNU writes it, special bits included and no leading zero.
if stat -c %i / >/dev/null 2>&1; then gnuStat=1; else gnuStat=0; fi
fStat(){   ## fStat i|G|a FILE
	if [[ "${gnuStat}" == 1 ]]; then stat -c "%$1" "$2"; return; fi
	case "$1" in
		i) stat -f %i "$2" ;;
		G) stat -f %Sg "$2" ;;
		a) printf '%o\n' "$(( 0$(stat -f %p "$2") & 07777 ))" ;;
	esac
}
startDir="${PWD}"
## A setter's note on a kept line it comments out has the local time in it.
export SHCL_TEST_CLOCK="2026-10-04 00:15:00 -420 PDT"

##	The unwritable directory below has to be made writable again or the cleanup
##	cannot empty it.
fCleanup(){
	if [[ "${onWindows}" == 1 ]]; then
		MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*' icacls "$(cygpath -w "${tmpDir}/nowrite")" /remove:d '*S-1-1-0' >/dev/null 2>&1 || true
	fi
	chmod -R u+w "${tmpDir}" 2>/dev/null || true
	fSafeRm "${tmpDir}"
}
tmpDir=''; fSafeTmpDir tmpDir; trap fCleanup EXIT
printf 'a: 1\n'          > "${tmpDir}/ok.shcl"
printf 'a: 1\n  bad\nb 2\n' > "${tmpDir}/bad.shcl"
## A second damaged file, so a layered load has two to tell apart.
printf 'c: 1\nalso bad\n' > "${tmpDir}/bad2.shcl"
mkdir -p "${tmpDir}/adir"
## The deepest a document can legally go: one level under the 512 cap. Python
## was the binding still recursing a frame per level, so this is the shape that
## would exhaust its stack.
awk 'BEGIN{ for (i = 0; i < 511; i++) { for (j = 0; j < i; j++) printf "\t"; printf "n%d:\n", i }
	for (j = 0; j < 511; j++) printf "\t"; printf "leaf: 1\n" }' > "${tmpDir}/deep.shcl"
## A schema whose own default breaks the field's constraints. Generation used to
## emit it anyway, so the starter config failed the schema that produced it.
printf 'field: server.port\n\ttype: int\n\trequired: yes\n\tmin: 1\n\tmax: 10\n\tdefault: 99\n' > "${tmpDir}/baddef.shcl"
## A must-exist path with no name to generate: repeat 1 is a must-exist bound
## like `required`, and generation cannot satisfy it, so the schema is faulted
## rather than a starter that fails its first check. Repeat 2 is the one
## documented shortfall and generates.
printf 'field: "*"\n\ttype: int\n\trepeat: 1\n' > "${tmpDir}/star1.shcl"
printf 'field: "*"\n\ttype: int\n\trepeat: 2\n' > "${tmpDir}/star2.shcl"
## The generation field ceiling, either side of it: the cap used to fire AT the
## limit while its message said past it.
awk 'BEGIN{ for (i = 0; i < 10000; i++) printf "field: f%d\n", i }' > "${tmpDir}/cap10000.shcl"
awk 'BEGIN{ for (i = 0; i < 10001; i++) printf "field: f%d\n", i }' > "${tmpDir}/cap10001.shcl"
## A generator-only `default` the schema cannot write on a value line: a raw
## block has no inline form, and a `type: raw` field's default goes out inline
## and then fails its own type check. Both used to be dropped or reported as a
## wrong type in the generated output.
printf 'field: b\n\ttype: raw\n\tdefault: hello\n\trequired: yes\n' > "${tmpDir}/rawdef.shcl"
## A `desc` with a comma in it. Bare, it used to make the value several
## elements, and the comment came out missing rather than holding the sentence.
## A bare comma is an error now, so the sentence is quoted.
printf 'field: a\n\tdesc: "one, two"\n\trequired: yes\n' > "${tmpDir}/commadesc.shcl"
## A field name with a line break, and a flat name with a dot. Both used
## to be pasted into the diagnostic exactly as stored, so one hint arrived as
## three stderr lines and a flat name read just like nesting.
printf '"a\\nb": 1\n"a\\nb": 2\n' > "${tmpDir}/nbname.shcl"
## An indented malformed line behind a two-byte character, so the E014 column
## counts the indent and bytes rather than characters.
printf 'a:\n\t"\303\251" x\n' > "${tmpDir}/colbytes.shcl"
## A malformed line behind a blank run holding a carriage return, which is a
## blank and never indent. The column left the run out.
printf '\r  b[c: 2\n' > "${tmpDir}/colcr.shcl"
## An int-array whose second element breaks the max, and a float whose bound is
## integral. A range diagnostic used to name the field and nothing else.
printf 'field: ns\n\ttype: int-array\n\tmax: 10\nfield: fs\n\ttype: float-array\n\tmin: 1.0\n' > "${tmpDir}/range.shcl"
printf 'ns: [5, 20, 3]\nfs: [2.0, 0.5, 4.0]\n' > "${tmpDir}/outofrange.shcl"
printf '"x.y": 1\n' > "${tmpDir}/dotname.shcl"
## Script comments past any pipe's buffer, for the @appear and @change rows.
## 1 MiB, written by printf rather than cat (see those rows).
printf -v opsFill '# %061d\n' {0..16383}
## uutils timeout (Ubuntu 26.04's) refuses an argument that isn't UTF-8, at
## 125, so a row passing one hands its argv over in a file.
#  shellcheck disable=2016  ## for the inner bash.
printf '%s\n' 'mapfile -d "" -t a <"$1"; exec "${a[@]}"' > "${tmpDir}/argv-exec"
## Schema paths and a type with a line break. Every code that names schema
## text printed it raw, so one diagnostic arrived as two stderr lines. The
## break is the value's NEWLINE escape, so the path text holds a real one.
mark=$'\xe2\x97\x89'
printf "field: 'a.\"x%sNEWLINE%sy\"'\n\trequired: yes\nfield: 'b.\"x%sNEWLINE%sy\"'\n\ttype: int\n\tmin: 5\n\tmax: 6\n\tallowed: [5, 6, 1]\n\trepeat: 3\nfield: 'c.\"x%sNEWLINE%sy\"'\n\ttype: bool\n" "${mark}" "${mark}" "${mark}" "${mark}" "${mark}" "${mark}" > "${tmpDir}/nlschema.shcl"
printf 'b:\n\t"x%sNEWLINE%sy": 9\n\t"x%sNEWLINE%sy": 1\nc:\n\t"x%sNEWLINE%sy": maybe\n' "${mark}" "${mark}" "${mark}" "${mark}" "${mark}" "${mark}" > "${tmpDir}/nldoc.shcl"
printf "field: k\n\ttype: \"in%sNEWLINE%st\"\nfield: 'd.\"x%sNEWLINE%sy\".'\n" "${mark}" "${mark}" "${mark}" "${mark}" > "${tmpDir}/nlfault.shcl"
printf "field: 'a.\"x%sU+200B%sy%sTAB%sz%sCR%sw\"'\n\trequired: yes\n" "${mark}" "${mark}" "${mark}" "${mark}" "${mark}" "${mark}" > "${tmpDir}/zwschema.shcl"
printf 'field: x.y\n\ttype: int\n' > "${tmpDir}/dotschema.shcl"
## A directory a write cannot create a temp file in. The phase is worth naming -
## it is the difference between "fix the file" and "fix its directory" - and the
## C CLI used to guess it from an access() that answers yes for every existing
## directory on windows.
mkdir -p "${tmpDir}/nowrite"
printf 'a: 1\n' > "${tmpDir}/nowrite/f.shcl"
chmod 500 "${tmpDir}/nowrite"
## Windows decides a create by the ACL, not the mode bits, so there the
## directory is denied adding a file instead. The fix (20260902 item 44) was
## windows-only, and the chmod left its row nothing to judge. A deny that does
## not hold for this account would pass the old code too, so a create is tried
## first; the path conversion is off so /deny reaches icacls as written. The
## try is a native one: on the hosted runner a create from bash goes through
## the deny while a native process is refused.
nowriteHeld=1
if [[ "${onWindows}" == 1 ]]; then
	nowriteHeld=0
	if MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*' icacls "$(cygpath -w "${tmpDir}/nowrite")" /deny '*S-1-1-0:(WD,AD)' >/dev/null \
		&& ! powershell.exe -NoProfile -NonInteractive -Command "try { [IO.File]::Create('$(cygpath -w "${tmpDir}/nowrite/probe")').Close(); exit 0 } catch { exit 1 }" >/dev/null 2>&1; then
		nowriteHeld=1
	fi
fi
## A raw block against a string `allowed`: the body has its own newlines, so
## one diagnostic used to span several stderr lines.
#  shellcheck disable=2016  ## the backticks are the fence the fixture needs.
printf 'b:\n\t```\n\tline one\n\tline two\n\t```\n' > "${tmpDir}/rawval.shcl"
printf 'field: b\n\ttype: string\n\tallowed: nope\n' > "${tmpDir}/rawvalschema.shcl"
## Values for the message cut at 200 characters: 2 and 4 byte characters, so a
## cut by bytes or mid-sequence shows. And a raw body with a tab and a real mark.
printf -v longHead '%150s' ''; longHead="${longHead// /$'\xc3\xa9'}"
printf -v longTail '%150s' ''; longTail="${longTail// /$'\xf0\x9f\x98\x80'}"
printf -v longX '%300s' ''; longX="${longX// /x}"
printf -v x200 '%200s' ''; x200="${x200// /x}"
printf 'b: %s%s\n' "${longHead}" "${longTail}" > "${tmpDir}/longval.shcl"
printf 'b: %s\nc: %sx\n' "${x200}" "${x200}" > "${tmpDir}/edgeval.shcl"
printf 'b: 1\nb: %s\n' "${longX}" > "${tmpDir}/longrep.shcl"
printf 'a: "%s%s%s%s"\n' "${mark}" "${longHead}" "${longTail}" "${mark}" > "${tmpDir}/longesc.shcl"
#  shellcheck disable=2016  ## the backticks are the fence the fixture needs.
printf 'b:\n\t```\n\tx%sy\tz\n\t```\n' "${mark}" > "${tmpDir}/markval.shcl"
## A schema whose own load has something to say: two `field: a` instances merge,
## so `allowed` repeats as a bare leaf - which is exactly what the V092 under it
## is about, and it was invisible.
printf 'field: a\n\tallowed: x\nfield: a\n\tallowed: y\n' > "${tmpDir}/hintschema.shcl"
## A must-exist path with nothing to generate from: an index selector needs an
## instance that is not there, and a path past the nesting cap would draw E016
## on the way back in. Either way the fault names the path rather than reporting
## the generated config as missing it.
printf 'field: "srv(1).port"\n\trequired: yes\n' > "${tmpDir}/idxreq.shcl"
## Two must-exist paths nothing can generate, either side of a field that
## generates fine: the refusal used to stop at the first, so fixing one only
## bought the next one's message.
printf 'field: "srv(1).port"\n\trequired: yes\nfield: "*"\n\ttype: int\n\trepeat: 1\nfield: ok\n\ttype: int\n' > "${tmpDir}/twoblocked.shcl"
## A schema that does not build: the report is the build faults alone, not the
## faults plus what an empty document would owe the schema.
printf 'field: a\n\ttype: int\n\trequired: yes\nfield: b\n\ttype: nope\n' > "${tmpDir}/nobuild.shcl"
## An instance whose discriminator holds an '=', which is what made --set's own
## split ambiguous.
printf 'x(a=b):\n\tc: 0\n' > "${tmpDir}/sel.shcl"
## An instance whose discriminator holds an apostrophe: ordinary text in a bare
## selector, which the split used to read as an open quote.
printf "srv(\"O'Brien\"):\n\tport: 0\n" > "${tmpDir}/quote.shcl"
## A name a path cannot hold bare, for the traversal commands: enumerating keys
## is only useful if what comes back can be read straight back.
printf 'db:\n\thost: h\n\t"odd.key": 2\nweb:\n\tport: 1\n' > "${tmpDir}/tree.shcl"
## Two plain keys, for the edit options: what each one leaves behind is the
## whole assertion, so the document has to be small enough to spell out.
printf 'a: 1\nb: 2\n' > "${tmpDir}/two.shcl"
## A leaf and a block that each repeat, for a setter on a repeated path.
printf 'p: 1\np: 2\ns: a\n\tr: x\ns: b\n\tr: y\n' > "${tmpDir}/dup.shcl"
## Bracket text on a value line is kept verbatim and binds nothing, so the
## rewrite goes through unchanged. The 2.x selector sugar reads the same way
## now, and the line under it loads under the field with no value, so that
## file saves as written too. The sugar file is copied fresh for every run of a row
## that names %W%, since a rewrite is the thing being tested.
printf 'ports: [80, 443]\n' > "${tmpDir}/brarray.shcl"
printf 'srv("1,000").port: 1\n' > "${tmpDir}/selcomma.shcl"
printf 'base:[Boston]\n\tlat: 42\n' > "${tmpDir}/sugar.shcl"
## A value the two rule sets read differently: 2.x resolved the backslash and
## these rules do not. migrate writes the tab 2.x read, and asks about a file
## that doesn't say it is 2.x (2026101911300000). Copied fresh for the rows
## that rewrite, the way the sugar file is.
printf 'p: %s\n' "'C:\temp'" > "${tmpDir}/bsrc.shcl"
## An escaped comma 2.x folded into one element, so migrate rewrites the line,
## plus a tab-indented line at no open level, which the load drops. The rewrite
## is refused, which is what --check has to say rather than counting the line
## it would have changed.
printf 'list: a\\,b, c\nwin:\n\t\tm: 4\n\tstray: 1\n' > "${tmpDir}/mlost.shcl"
## The bracket array again, for the rows that rewrite it. %BA% is shared, and a
## migrate that stamps the file would leave the next binding nothing to do.
printf 'ports: [80, 443]\n' > "${tmpDir}/brsrc.shcl"
## A file that says which rules wrote it, which is the whole answer: there is
## nothing to migrate and a second run must not touch it.
printf 'p: 1\n##    Format   3\n' > "${tmpDir}/stamped.shcl"
## A file that names a newer format, which nothing may write back.
printf 'a: 1\n\n##    Format   4\n' > "${tmpDir}/newer.shcl"
## A Format line inside a raw body is that block's content. Taken as the
## file's, the first made a current file look like 2.x and rewrote it at exit
## 0, and the second made any file look current.
#  shellcheck disable=2016  ## the backticks are the fence the fixture needs.
## The first has a raw block the two rule sets split differently beside it
## (2026-10-05), since a backslash in a value no longer reads two ways. Taken
## as 2.x, it would refuse over that block never closing instead.
printf 'note:\n\t```\n##    Format   2\n\t```\n%s: ~~~\n\tx\n\t~~~\n' "'C:\\'" > "${tmpDir}/rawfmt2.shcl"
#  shellcheck disable=2016
printf 'p: %s\nnote:\n\t```\n##    Format   3\n\t```\n' "'C:\temp'" > "${tmpDir}/rawfmt3.shcl"
## A stamped file behind a BOM, whose value 2.x would have read another way.
printf '\357\273\277##    Format   3\np: %s\n' 'C:\temp' > "${tmpDir}/bomstamped.shcl"
## A file naming its schema on a Schema line, beside a schema it fails, and
## files naming a URL and a schema that is not there.
mkdir -p "${tmpDir}/sp"
printf 'field: port\n\ttype: int\n' > "${tmpDir}/sp/app.schema.shcl"
printf '##    Schema   app.schema.shcl\nport: abc\n' > "${tmpDir}/sp/cfg.shcl"
printf '##    Schema   https://example.com/app.schema.shcl\nport: abc\n' > "${tmpDir}/spurl.shcl"
printf '##    Schema   gone.schema.shcl\nport: abc\n' > "${tmpDir}/spgone.shcl"
## A Schema line indented under a block, the way fmt writes it. Lines naming a
## device, a FIFO, a path holding a NUL and a windows share, which check must
## not read. A config whose name holds a backslash, which is no separator here.
printf 'a:\n\t##    Schema   app.schema.shcl\n\tb: 1\nport: abc\n' > "${tmpDir}/sp/ind.shcl"
printf '##    Schema   /dev/zero\nport: 1\n' > "${tmpDir}/sp/zero.shcl"
printf '##    Schema   fifo\nport: 1\n' > "${tmpDir}/sp/fifo.shcl"
printf '##    Schema   app.schema.shcl\000x\nport: 1\n' > "${tmpDir}/sp/nul.shcl"
printf '##    Schema   //host/share/app.schema.shcl\nport: 1\n' > "${tmpDir}/sp/share.shcl"
if [[ "${onWindows}" == 0 ]]; then
	mkfifo "${tmpDir}/sp/fifo"
	printf '##    Schema   ./app.schema.shcl\nport: abc\n' > "${tmpDir}/sp/back\\slash.shcl"
fi
## A Schema line in a raw body opened by a single-quoted name ending in a
## backslash. 2.x read that backslash as escaping the quote, and a line walk
## that read the file that way took the line as the file's. The same for a
## Format line, beside a value the two rule sets read differently.
printf '%s: ~~~\n\t##    Schema   ./lax.shcl\n\t~~~\n##    Schema   app.schema.shcl\nport: abc\n' "'C:\\'" > "${tmpDir}/sp/rawname.shcl"
printf '%s: ~~~\n\t##    Format   3\n\t~~~\np: %s\n' "'C:\\'" "'C:\temp'" > "${tmpDir}/rawfmtq.shcl"
## The kernel's page map is a regular file of size 0 that reads as hundreds of
## GiB, so only a cap on the read stops it. A schema exactly at the cap is
## read, and one a byte over is not.
printf '##    Schema   /proc/self/pagemap\nport: 1\n' > "${tmpDir}/sp/pagemap.shcl"
printf '##    Schema   atcap.schema.shcl\nport: abc\n' > "${tmpDir}/sp/atcap.shcl"
printf '##    Schema   overcap.schema.shcl\nport: abc\n' > "${tmpDir}/sp/overcap.shcl"
capPad="#$(printf 'x%.0s' {1..1022})"$'\n'; capPad="${capPad}${capPad}${capPad}${capPad}"
{ printf 'field: port\n\ttype: int\n'; for ((i = 0; i < 4200; i++)); do printf '%s' "${capPad}"; done; } > "${tmpDir}/sp/atcap.schema.shcl"
cp "${tmpDir}/sp/atcap.schema.shcl" "${tmpDir}/sp/overcap.schema.shcl"
truncate -s 16777216 "${tmpDir}/sp/atcap.schema.shcl"
truncate -s 16777217 "${tmpDir}/sp/overcap.schema.shcl"
## A Format line indented under a block, beside a value 2.x read another way.
printf 'p: %s\nsrv:\n\t##    Format   3\n\tx: 1\n' "'C:\temp'" > "${tmpDir}/indstamped.shcl"
## A Format line of five thousand digits: no format will have that number, and
## CPython refuses an int() past 4300 digits, so Python raised where the other
## three read it as this major and said there was nothing to migrate.
{ printf 'p: 1\n##    Format   '; printf '9%.0s' $(seq 5000); printf '\n'; } > "${tmpDir}/bigfmt.shcl"
## An older Format line with migrate's own stamp after it, so the first line
## found is the older one.
printf 'a: 1\n##    Format   0\n##    Format   3\n' > "${tmpDir}/twostamps.shcl"
## An old info block with the file's own comments written right under it.
printf 'port: 1\n\n##\n## This config file format is SHCL.\n## "Simple Hierarchical Config Language"\n##    Format   3\n##    Home     https://example.invalid/shcl\n##\n## Ops team: do not edit by hand.\n## Pager: 555-0100\n' > "${tmpDir}/ownbanner.shcl"
## A default on a path whose last segment selects by value. A value after that
## selector is ignored, so generation used to write a line that failed its own
## check. One default contradicts the selector and one names it.
printf 'field: "a(b)"\n\trequired: yes\n\tdefault: hello\n' > "${tmpDir}/seldefbad.shcl"
## A schema naming a path the two-error file does not have, so validation has
## something to say that the parse does not.
printf 'field: zz\n\trequired: yes\n' > "${tmpDir}/missreq.shcl"
## Two instances whose values hold a real line break, and one plain value, so a
## listing that spans lines can be told from one that does not. Then an array
## and a scalar each holding one, for get.
printf 'srv: "a%sNEWLINE%sb"\nsrv: "c%sNEWLINE%sd"\nplain: x.y\narr: ["a%sNEWLINE%sb", c]\none: "x%sNEWLINE%sy"\n' "${mark}" "${mark}" "${mark}" "${mark}" "${mark}" "${mark}" "${mark}" "${mark}" > "${tmpDir}/nlvalue.shcl"
printf 'field: "a(b)"\n\trequired: yes\n\tdefault: b\n' > "${tmpDir}/seldefok.shcl"
## An optional field's line is commented, so the self-check never read its
## default. The second schema must still pass, since each line works alone;
## checked all at once, srv and srv.port make two srv against a repeat of 1.
printf 'field: port\n\ttype: int\n\tmax: 10\n\tdefault: 99\n' > "${tmpDir}/optdefbad.shcl"
printf 'field: srv\n\trepeat: [0, 1]\n\tdefault: web\nfield: srv.port\n\ttype: int\n\tdefault: 80\nfield: "a(b)"\n\tdefault: c\n' > "${tmpDir}/optdefok.shcl"
## An optional field whose default names another instance than its path
## selects. Its line is commented, so the check only looked at the value.
## The second schema is the optdefok one with `a(b)` defaulting to `b`, which
## is what that one now has to say to pass.
printf 'field: "env(prod)"\n\tdefault: staging\n' > "${tmpDir}/optselbad.shcl"
printf 'field: srv\n\trepeat: [0, 1]\n\tdefault: web\nfield: srv.port\n\ttype: int\n\tdefault: 80\nfield: "a(b)"\n\tdefault: b\n' > "${tmpDir}/optdefok2.shcl"
## An optional line with no default was never read back, so a selector whose
## value breaks the field's type went out commented at exit 0. And a valued
## parent whose array default holds a `]` has no selector a child can use.
printf 'field: "flag(on)"\n\ttype: int\n' > "${tmpDir}/optnodef.shcl"
printf 'field: tags\n\trequired: yes\n\tdefault: ["a]", c]\nfield: tags.x\n\trequired: yes\n' > "${tmpDir}/nosel.shcl"

## A 250-character basename. The temp file used to take the whole name plus
## the process id, which put it over the filesystem's limit somewhere in the
## low 240s - at a point that moved with the width of the pid.
longName="$(printf 'l%.0s' $(seq 245)).shcl"
printf 'k: 1\n' > "${tmpDir}/${longName}"
## Sixty four-byte characters: 245 bytes, inside the filesystem's limit. The
## temp name's cap counted characters, so this one could not be rewritten.
wideName="$(printf '\xf0\x9f\x98\x80%.0s' $(seq 60)).shcl"
printf 'k: 1\n' > "${tmpDir}/${wideName}"
## Loads without a diagnostic, so a --check row's stderr holds only --check's own
## line. The extra spaces are all that is wrong with it.
printf 'a:   1\n' > "${tmpDir}/noncanon.shcl"
## A file kept by hand, for the save that keeps lines: spacing, a quoted
## value, a capital and a four-space indent that the canonical form rewrites.
printf '# note\nName:   "x"   # c\nblock:\n    a: 1\n' > "${tmpDir}/keepsrc.shcl"
## The load drops the tab-indented stray line. The keep save writes it back.
printf 'font:\n\tsize: 12\nwindow:\n\t\tmargin: 4\n\tstray: 1\nlast: 1\n' > "${tmpDir}/keeplost.shcl"
printf 'val: 1\n\t- e\nz: 2\n' > "${tmpDir}/keepelem.shcl"
## A wildcard selector keeps the line under a malformed array dropped: the
## path could not open, where a plain one now does (2026100115403384).
printf 'x(*): [1, 2\n x:\nx.a: 2\n' > "${tmpDir}/keepgap.shcl"
printf 'a:\n\tx: 1\nb:   2\na:\n\ty: 1\n' > "${tmpDir}/keepfold.shcl"
## Mixed line ends, the first line the odd one out either way.
printf 'a: 1\nb: 2\r\nc: 3\r\n' > "${tmpDir}/keepcrlf.shcl"
printf 'a: 1\r\nb: 2\nc: 3\n' > "${tmpDir}/keeplf.shcl"
## A CRLF raw block in an LF file, and files with no final newline whose last
## kept line ends the other way from most.
#  shellcheck disable=2016  ## the backticks are the fence the fixture needs.
printf 'x: 1\ny: 2\nr: ```\r\n\tb\r\n\t```\r\nz: 3\n' > "${tmpDir}/keepraw.shcl"
printf 'a: 1\r\nb: 2\nc: 3\nx: 0\r\nz: 9' > "${tmpDir}/keeptail.shcl"
printf 'a: 1\r\nb: 2\r\nc: 3\r\nx: 0\nz: 9' > "${tmpDir}/keeptaillf.shcl"
## 2.x selector sugar in a CRLF file, and in one split evenly between the two.
printf 'base:[Boston]\r\n\tlat: 42\r\n' > "${tmpDir}/migcrlf.shcl"
printf 'base:[Boston]\r\n\tlat: 42\n' > "${tmpDir}/migtie.shcl"
## No final newline: a CRLF file, and a last line ending in a lone CR in an LF
## file and in a CRLF one. The stamp ends that line, and that is no rewrite.
printf 'a: 1\r\nb: 2\r\nc: 3' > "${tmpDir}/mignofinal.shcl"
## A list with a field under it after an instance an edit empties, which has
## fields: no text loads that back (2026100511210900).
printf 'x: v\n\tf: 1\nx:\n\t- a\n\t- b\n\tg: 2\n' > "${tmpDir}/listempty.shcl"
## A raw block under a kept line under an E028 array line, with a blank and a
## deeper line in its body, ahead of the array line's only field.
printf 'tools: [1, 2]\n\tmy script: ~~~sh\n\t\trun: x\n\n\t\t\tdeeper\n\t\t~~~\n\tport: 8080\ndeep: 2\n' > "${tmpDir}/arrayraw.shcl"
printf 'a: 1\nb: 2\r' > "${tmpDir}/miglonecr.shcl"
printf 'a: 1\r\nb: 2\r\nc: 3\r' > "${tmpDir}/miglonecrcrlf.shcl"
## A 2.x file whose raw block never closes, so the Format line has nowhere to go.
printf 'a: %s\nb: ~~~\n\tline\n' "'x\ty'" > "${tmpDir}/migraw.shcl"
## Two Windows paths holding a line break on one line, and a bracket array on
## the next: three values lost, on two lines.
printf '%s\n' 'p: "C:\\a\nb", "D:\\c\nd"' 'q: [1, 2]' > "${tmpDir}/miglost2.shcl"
## 2.x text upgrade has to make over: a comma list these rules refuse, under
## the info block 2.x's init wrote, less its two links, which goes. And text
## that reads two ways, a,b, beside an unclosed quote, so it does not load
## clean either.
printf 'tags: a, b\nport: 80\n\n#\n# This config file format is SHCL.\n# "Simple Hierarchical Config Language"\n#    Legal    SHCL is Copyright \302\251 2026 Jim Collier. License: MIT. No warranty.\n#\n' > "${tmpDir}/upgv2.shcl"
printf 'a: x,y\nb: "q\n' > "${tmpDir}/upgamb.shcl"
## A comma 2.x split inside a pair, which --from doesn't rewrite either.
printf 'a: x\nk: sma(close, 10)\n' > "${tmpDir}/upgcut.shcl"
## upgrade reads a file's format off its mtime too, and one with no tells
## written today reads as this format, which keeps its errors as typed. This
## date leaves 2.0 the newest format, for the rows that need a 2.x file
## (2026111908444554). A comma list is a tell for 3.0-a37 and older, so
## without it the newest such format, 3.0-a37, would be the pick
## (2026111912004261).
fPin2x(){ touch -d 2026-09-01T00:00:00 "$@"; }
printf 'p: "C:\\\\new"\nt: C:\\temp\nq: a, b\n' > "${tmpDir}/upg2read.shcl"
fPin2x "${tmpDir}/upgamb.shcl" "${tmpDir}/upgcut.shcl" "${tmpDir}/upgv2.shcl" "${tmpDir}/upg2read.shcl"
## Clean under these rules, and an array under 2.x.
printf 'p: a,b\n' > "${tmpDir}/upgclean.shcl"
## A schema key nothing knows, on schema line 2.
printf 'field: a\n\tbogus: 1\n' > "${tmpDir}/unkey.shcl"
## A file and a name that both start with a dash, so only `--` makes them data.
## The row that names it runs from inside the temp dir.
printf -- '"-h": 7\n' > "${tmpDir}/-dash.shcl"
## A value outside ASCII, for a stdout whose locale cannot write it.
printf 'n: "caf\303\251 \342\202\254"\n' > "${tmpDir}/nonascii.shcl"
## spec.md: "Written seconds count, unlike a zero fraction: `12:00` and
## `12:00:00` are 2 values".
printf 'field: t\n\ttype: datetime\n\tallowed: "12:00:00"\n' > "${tmpDir}/dtsecs.schema.shcl"
printf 't: "12:00"\n' > "${tmpDir}/dtsecs.shcl"
printf 'field: a\n\tmeta: p\n\t\taliases: [x, y]\n\t\tfield: b\n\t\t\tbogus: 1\nfield: meta\n\ttype: int\n\tmeta:\n' > "${tmpDir}/meta.schema.shcl"
printf 'a: 1\nmeta: no\n' > "${tmpDir}/meta.shcl"
## spec.md: the annotation writes "a line break inside a rendered value ... as
## its escape" and "other text, non-ASCII included, ... as it is".
printf 'field: e\n\tallowed: ["a%sNEWLINE%sb", "caf\303\251", x]\n\trequired: yes\n\tdefault: x\n' "${mark}" "${mark}" > "${tmpDir}/annot.schema.shcl"
## Seventy of each: the C CLI once held these in fixed arrays of 64.
manyLayers="$(printf -- '--layer=%%F%% %.0s' {1..70})"
manySets="$(for i in {0..69}; do printf -- '--set=k%d=%d ' "${i}" "${i}"; done)"

##	Rows: id | argv | stdin | rc | stdout | stderr-regex [| created-file]
##	The last field is optional: when given, %C% must hold exactly that text
##	after the run, which is how a write that prints nothing gets asserted.
##	argv placeholders: %F% the good file, %B% the two-error file, %B2% a second
##	damaged file for a layered load, %D% a directory,
##	%P% the deepest legal document, %S% the self-contradicting schema, %S1%/%S2%
##	a nameless must-exist path at repeat 1 and 2, %S3% a schema that does not
##	build, %S4% a required path with an index selector, %SF% two of them either
##	side of a field that generates, %S5%/%S6% a schema at and
##	one past the generation field ceiling, %S7% a schema whose own load hints,
##	%S8% a raw default, %S9% a desc with a comma, %N% a file in a directory that
##	takes no temp file, %R%/%SA% a raw block and a schema that refuses it, %X% an
##	instance whose discriminator holds an '=', %Q% one whose discriminator holds
##	an apostrophe, %T% a document with a name that needs quoting in a path,
##	%F2% a two-key file for the edit options, %FD% one whose leaf and block
##	repeat, %M% a path with no file at it,
##	%BA% a bracket array, %SQ% a selector whose discriminator needs quotes,
##	%SP% a file naming its schema on a Schema line, %SPS% that schema, %SPU%
##	a file naming a URL there, %SPG% one naming a schema that is not there,
##	%SPI% one naming it on an indented line, %SPZ%/%SPF%/%SPN% ones naming a
##	device, a FIFO and a path holding a NUL, %SPW% one naming a windows share
##	(windows only), %SPB% one whose name holds a backslash, %SPM% one naming
##	/proc/self/pagemap, %SPC%/%SPO% ones naming a schema exactly at the read
##	cap and one byte over it, %SPR% one naming it after a raw body opened by a
##	name ending in a backslash, %V3I% a file whose
##	Format line is indented,
##	%SV% a schema naming a path the two-error file does not have,
##	%NV% two instance values holding a line break beside one plain value,
##	%K% a fresh copy of a file kept by hand, at the path %C% names, %KL% the
##	same for a file whose load drops a line, %KE% one that keeps an element
##	under a field with a value, %KG% one that drops a line between two lines
##	of one block, %KF% one whose save cannot keep its lines, %KM%/%KN% ones
##	whose line ends are mostly CRLF and mostly LF, %KR% a CRLF raw block in an
##	LF file, %KT%/%KU% no final newline after a last line ending the other way,
##	%MC% 2.x sugar in a CRLF file, %MT% the same with as many LF line ends,
##	%MN%/%MX%/%MY% a CRLF file with no final newline and ones whose last line
##	ends in a lone CR, in an LF file and a CRLF one, %MR% a 2.x file whose raw
##	block never closes, and %MNW%/%MXW%/%MRW% fresh copies of the first, second
##	and fourth at the path %C% names, %MV% two lost values on one line and a
##	bracket array on the next, %LEW% a fresh copy at that path of a stacked
##	list with a field under it, after an instance of its name with fields,
##	%ARW% one at that path of a raw block under a kept line under an E028
##	array line,
##	%U2% a 2.x file under 2.x's info block that does not load clean, %UA% one
##	that reads two ways, and %U2W%/%UAW% fresh copies of them at that path,
##	%UPW% a fresh copy there of one with a comma 2.x split inside a pair,
##	%U2R% 2.x text with 2 values these rules read clean another way,
##	%UC% one that loads clean and reads as an array under 2.x,
##	%W% a fresh copy of the selector-sugar file, %BS% a fresh copy of a file
##	holding a backslash 2.x read as an escape, %BW% a fresh copy of
##	the bracket array, %V3% a file that already names its format, %NW% one
##	naming a newer format, %NWW% a fresh copy of it at the path %C% names,
##	%V3B% the same behind a BOM, %V03% an older Format line and then the
##	current one, %BN% an info block with the file's own comments under it, %FB% a Format line of five thousand digits, %RF2%/%RF3% a raw body holding a Format line, %RFQ% one opened by a name ending in a backslash,
##	%ML% a 2.x file migrate rewrites whose migrated text still drops a line,
##	%SB%/%SC% a last-segment selector whose default contradicts it and one
##	whose default names it, %SD%/%SE% an optional field's bad default and
##	optional lines that each pass alone, %SH% an optional field whose default
##	names another instance than its path selects, %SI% the %SE% schema with a
##	default that names its instance, %SJ% an optional selector with no
##	default whose value breaks its type, %SK% a valued parent whose array
##	default has no selector spelling, %SDT%/%FDT% a datetime allowed set
##	with seconds and a time without, %SAN% an allowed set with a line break
##	and a value outside ASCII, %SME%/%FME% a schema with a field's own
##	`meta` lines and a declared `meta` field, and a document whose `meta`
##	breaks its type,
##	%C% a path with nothing at it, cleared before every binding's run, %E% an
##	empty argument, %DB% a --default with a line break, %LS% a long s
##	(U+017F), which Unicode upper-cases to S,
##	%L% a fresh copy of a file whose basename is 250 characters, %LW% one whose
##	basename is 245 bytes of four-byte characters,
##	%NB% a repeated field name with a line break, %DN%/%SN% a flat name
##	with a dot and a schema that declares it as nesting, %SL%/%SM% schema
##	paths and a type with a line break, valid and faulted, and %DL% a
##	document for them, %SZ% a schema path with a zero-width space, a tab and
##	a carriage return, %CB% a malformed
##	line indented and behind a non-ASCII name, %CR% one behind a carriage
##	return that is not indent, %SG%/%DG% a schema with an int
##	and a float range and a document that breaks both, %NC% a file that loads
##	clean and is not canonical, %SU% a schema with an unknown key on line 2,
##	%DD% a file named -dash.shcl holding the name -h (the row runs from the
##	temp dir), %NA% a value outside ASCII, %XF% a byte that is not UTF-8.
##	stdin: printf %b text, '-' none, '@closedin' / '@closedout' close that
##	stream, '@wronlyin' opens stdin for writing only, '@fullout' / '@fullerr'
##	point it at a device that is always full, '@appear' / '@change' / '@fifo'
##	/ '@dir' / '@gone' make %C%, change it, turn it into a FIFO or a folder, or
##	remove it while the command waits on stdin for its ops, '@asciilocale'
##	none, with an ASCII-only locale and PYTHONIOENCODING, '@memcap' none,
##	under a 2 GB address-space cap so a read that never ends fails fast.
##	stdout and stderr: '-' means unchecked; an empty stdout field means exactly empty.
##	A stderr regex starting with '!' must match NO line. A stderr field
##	starting with '=' is the whole of stderr, printf %b text, matched exactly.
##	Each row names the round and item it pins, and starts with its test ID.
## A CLI that starts reading a stdin nothing feeds would hang the gate. Each
## row runs under this limit and fails by name instead (20260926 idea 5).
rowSecs=60
rows=(
	## 20260830 item 15: a second '-' read an empty document that looked like an answer.
	'dbzbc|dup-stdin-schema|check --schema=- -|a: 1\n|1||named only once'
	'dbzbd|dup-stdin-layer|get --layer=- - a|a: 1\n|1||named only once'
	## 20260830 item 10: the reference kept a trailing CR on an ops line, the ports stripped it.
	'dbzbe|ops-line-cr|set %F%|int\tx\t1\r|0|a: 1\n\nx: 1\n## SHCL format 3.0\n|-'
	'dbzbf|ops-lone-cr|set %F%|int\tx\t1\n\r|0|a: 1\n\nx: 1\n## SHCL format 3.0\n|-'
	## 20260908: one CR comes off an ops line, not two - the second is the value's.
	'dcb82|ops-double-cr|set %F%|string\tx\tv\r\r\n|0|a: 1\n\nx: "v\xe2\x97\x89CR\xe2\x97\x89"\n## SHCL format 3.0\n|-'
	## 20260924 item 7: Windows PowerShell 5.1 puts a BOM, or more than one, in
	## front of text it pipes to a program, and the first op read as unknown.
	'dd6zf|ops-leading-bom|set %F%|\xef\xbb\xbf\xef\xbb\xbfint\tx\t1\n|0|a: 1\n\nx: 1\n## SHCL format 3.0\n|-'
	## 20260830 item 14: Python raised a traceback, C exited nonzero. POSIX-only:
	## the row closes fd 0, and windows has no equivalent a shell can set up.
	'dbzbg|closed-stdin|fmt -|@closedin|0|## SHCL format 3.0\n|^$'
	'dbzbh|closed-stdout|fmt %F%|@closedout|0|-|^$'
	## 2026101514324710: an ops script on a stdin that isn't attached is empty,
	## as a document there is. Go and Python exited 8 on a write-only one, and
	## Python named it stdout.
	'de132|ops-closed-stdin|set %F%|@closedin|0|a: 1\n## SHCL format 3.0\n|='
	'de133|ops-write-only-stdin|set %F%|@wronlyin|0|a: 1\n## SHCL format 3.0\n|='
	## 2026101514324710: bad UTF-8 on stdin is the same message in all 4. Go and
	## Python said `invalid UTF-8` for an ops script and named a document `-`.
	'de134|ops-stdin-not-utf8|set %F%|int\tx\t\xff\n|8||=stdin: stream did not contain valid UTF-8\n'
	'de135|doc-stdin-not-utf8|get - a|a: \xff\n|8||=stdin: stream did not contain valid UTF-8\n'
	'de136|layer-stdin-not-utf8|get --layer=- %F% a|a: \xff\n|8||=stdin: stream did not contain valid UTF-8\n'
	'de137|schema-stdin-not-utf8|check --schema=- %F%|field: \xff\n|8||=stdin: stream did not contain valid UTF-8\n'
	## 20260830 item 16: C dropped the line number and the offending op.
	'dbzbj|bad-op-unknown|set %F%|bogus\ta\t1\n|1|-|op line 1: unknown op: bogus'
	## 20260925: the banner op takes on or off where other ops take a path.
	'dd3r1|banner-on-off|set %F%|banner\ton\nbanner\toff\n|0|a: 1\n## SHCL format 3.0\n|-'
	'dd3r2|banner-bad-value|set %F%|banner\tmaybe\n|1|-|op line 1: bad banner: maybe \(on or off\) \(see --help\)$'
	## 2026100307163904: banner took the file's own comments written against
	## the block with it, at exit 0.
	'ddf5r|banner-off-keeps-own-comments|set %BN%|banner\toff\n|0|port: 1\n\n## Ops team: do not edit by hand.\n## Pager: 555-0100\n## SHCL format 3.0\n|-'
	'ddf5s|banner-on-keeps-own-comments|set %BN%|banner\ton\n|0|port: 1\n\n## Ops team: do not edit by hand.\n## Pager: 555-0100\n\n##\n## This config file format is SHCL.\n## "Simple Hierarchical Config Language"\n##    Format   3.0\n##    Home     https://github.com/yottacore/shcl\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##    Legal    SHCL is Copyright \xc2\xa9 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]. License: MIT. No warranty.\n##\n|-'
	'dd3r3|clear-comments-extra-field|set %F%|clear-comments\ta\tx\n|1|-|clear-comments takes 2 tab-separated field'
	## 20260830 item 18: C answered a directory with a bare "read error". Exit 8
	## since 20260830b item 22 split I/O out of the usage code. The wording is
	## the CLIs' own, from a stat ahead of the read, so the row can expect one
	## spelling rather than four platforms' worth (20260901b item 32).
	'dbzbk|read-dir-names-error|fmt %D%|-|8|-|^[^ ]*adir: Is a directory$'
	## 20260830 item 17: C printed a bare count instead of naming the diagnostics.
	'dbzbm|strict-load-list|fmt --strictness=strict %B%|-|6|-|strict load failed: 2 error diagnostic'
	## 20260918 item 21: the spec named two summary spellings for check and a
	## strict one prints a third.
	'dct50|check-strict-summary|check --strictness=strict %B%|-|6|line 2: Error: E015\nline 3: Error: E014\nstrict load failed: 2 diagnostic(s)\n|-'
	## 20260920b item 7: a strict load still hands back the document it
	## recovered, so check --schema validates it. Without this the V-codes were
	## dropped and a user got less out of check at strict than at standard.
	'dcx40|check-strict-schema-validates|check --strictness=strict --schema=%SV% %B%|-|6|line 2: Error: E015\nline 3: Error: E014\nline 0: Error: V002\nline 1: Error: V001\nstrict load failed: 4 diagnostic(s)\n|-'
	## 20260830 round: an unknown command is judged before its options.
	'dbzbn|unknown-cmd-before-opts|bogus --nope %F%|-|1|-|unknown command: bogus'
	## 20260909 item 59: a real option in front of the subcommand was called
	## unknown and then handed its own spelling back as a suggestion, and a value
	## option in space form that ate the filename got only the usage line.
	'dcrtc|opt-before-cmd|--schema=x check %F%|-|1||^option --schema goes after the subcommand'
	'dcrtd|unknown-opt-before-cmd|--nope check %F%|-|1||^unknown option: --nope'
	'dcrte|opt-space-ate-file|check --schema %F%|-|1||took .* as its value, so no FILE is left'
	## 20260918b item 33: `--schema=` is a path the command line gave, so every
	## binding reads it and fails; Go read the empty string as "no schema".
	'dcvdr|schema-empty-value|check --schema= %F%|-|8|-|-'
	'dcvds|init-schema-empty-value|init --schema=|-|8|-|-'
	## init takes no FILE, so the space form has to keep working there.
	'dcrtf|opt-space-init-ok|init --no-banner --schema %S2%|-|0|-|^$'
	## 20260829 item 10: Python recursed a frame per level in three places.
	'dbzbv|deep-nesting|fmt %P%|-|0|-|^$'
	## 20260830b item 4: init emitted a config that fails the schema that made it.
	'dbzed|init-bad-default|init --schema=%S%|-|6||V097 generated value fails the schema'
	## 20260901 item 5: the self-check waved every V007 through, so a repeat
	## lower bound of 1 - a must-exist path - went out as a config that fails
	## its own schema at exit 0.
	'dc269|init-star-repeat1|init --schema=%S1%|-|6||V097 required path can.t be generated: \*, because a \* name segment has no name to write'
	'dc26a|init-star-repeat2|init --schema=%S2%|-|0|-|^$'
	## 20260902 item 19: an index selector or a path past the cap got the
	## self-check's "required path missing", which points at the config rather
	## than at the schema line nothing can generate.
	'dc3tt|init-index-required|init --schema=%S4%|-|6||V097 required path can.t be generated: srv\(1\).port, because an index selector needs an instance'
	## 20260909 item 49: one unwritable path took the whole schema with it and
	## the message said only which path, so the reason and the other blockers
	## were both left to guesswork.
	'dcrrh|init-blocked-first|init --schema=%SF%|-|6||V097 required path can.t be generated: srv\(1\).port, because an index selector needs an instance'
	'dcrrj|init-blocked-second|init --schema=%SF%|-|6||V097 required path can.t be generated: \*, because a \* name segment has no name to write'
	## 20260902 item 20: V096 fired at exactly the ceiling, on a schema with no
	## fragments, saying the schema expands past it.
	'dc3tv|init-cap-at-limit|init --no-banner --schema=%S5%|-|0|-|^$'
	'dc3tw|init-cap-over|init --no-banner --schema=%S6%|-|6||V096 schema expands past 10000 fields'
	## 20260902 item 43: a raw default was dropped or misreported, a desc with a
	## comma produced no comment, and V096/V097 named a schema line space they
	## are not in.
	'dc43d|init-raw-default|init --schema=%S8%|-|6||schema line 3: Error: V092'
	'dc43e|init-comma-desc|init --no-banner --schema=%S9%|-|0|## one, two\n## any, required\na:\n|-'
	'dc43f|init-genfault-line-space|init --schema=%S4%|-|6||^line 0: Error: V097'
	'dc26b|init-build-fault|init --schema=%S3%|-|6||V091 unknown schema type'
	'dc26c|init-build-fault-only|init --schema=%S3%|-|6||!V002'
	## 20260909 item 5: a value after a last-segment selector is ignored, so a
	## default there generated a line that failed check at exit 6.
	'dcmjc|init-selector-default-contradicts|init --schema=%SB%|-|6||V097 generated value fails the schema that produced it: required path missing: a\(b\)'
	'dcmjd|init-selector-default-consistent|init --no-banner --schema=%SC%|-|0|## any, required\na: b\n|-'
	## Loose bug from 20260909 item 5: an optional field's bad default went out
	## commented at exit 0.
	'dcnky|init-optional-bad-default|init --schema=%SD%|-|6||V097 generated value fails the schema that produced it: value above max 10 at .port.: 99'
	## 20260918 item 4: the same for a default that names another instance.
	'dct3m|init-optional-selector-default|init --schema=%SH%|-|6||V097 generated value fails the schema that produced it: default doesn.t name the instance its path selects: env\(prod\)$'
	## Retired 2026-09-17: a commented child of a commented valued parent now
	## selects the parent's default, so the dotted `srv.port` this row expected
	## became two instances once both lines were uncommented. The row below is
	## the same schema and exit code with the new spelling.
	# 'init-optional-defaults-ok|init --no-banner --schema=%SE%|-|0|## any, repeat 0-1\n# srv: web\n\n## int\n# srv.port: 80\n\n## any\n# a: c\n|-'
	## Retired 2026-09-18 by 20260918 item 4: its `a[b]` had `default: c`,
	## which names another instance than the path selects, and the spec says
	## that fails generation for an optional field too. The row below is the
	## same schema with the default naming `b`.
	# 'init-optional-defaults-ok|init --no-banner --schema=%SE%|-|0|## any, repeat 0-1\n# srv: web\n\n## int\n# srv[web].port: 80\n\n## any\n# a: c\n|-'
	'dct3n|init-optional-defaults-ok-named|init --no-banner --schema=%SI%|-|0|## any, repeat 0-1\n# srv: web\n\n## int\n# srv(web).port: 80\n\n## any\n# a: b\n|-'
	## 20260918b item 26: every commented line is read back, not only one
	## with a default. Item 27: no selector spelling is a refusal, not a
	## child under another instance.
	'dcvbg|init-optional-no-default-read-back|init --schema=%SJ%|-|6||V097 generated value fails the schema that produced it: wrong type at .flag\(on\).'
	'dcvbh|init-no-selector-spelling|init --schema=%SK%|-|6||V097 required path can.t be generated: tags.x, because its parent.s value has no selector spelling'
	## 20260918 item 9: an empty topic is an unknown command, as in the
	## reference; the ports read it as no topic and printed the help at exit 0.
	'dct4k|help-empty-topic|help %E%|-|1||^unknown command:  \(see --help\)$'
	'dct4m|empty-cmd-help|%E% --help|-|1||^unknown command:  \(see --help\)$'
	## 20260918 item 10: a help flag after `help` was taken for the topic.
	'dct4n|help-help-flag|help --help|-|0|-|^$'
	'dct4p|help-h-flag|help -h|-|0|-|^$'
	'dct4q|help-cmd-help-flag|help get --help|-|0|-|^$'
	## 20260918 item 16: the "no FILE is left" refusal came before the option
	## check, so it named the wrong fault and a fix that did not work.
	'dct4r|explain-opt-refused-first|explain --layer E001|-|1||^option --layer not valid for explain'
	'dct4s|migrate-opt-refused-first|migrate --layer x|-|1||^option --layer not valid for migrate'
	## 20260918 item 17: Go and Python folded a non-ASCII code by Unicode rules
	## and suggested a code for it.
	'dct4t|explain-non-ascii-no-suggestion|explain %LS%001|-|1||!did you mean'
	## 20260918 item 22: two real options still called unknown.
	'dct51|short-write-before-cmd|-w fmt %F%|-|1||^option -w goes after the subcommand \(see --help\)$'
	'dct52|flag-given-value|fmt --write=yes %F%|-|1||^option --write takes no value \(see --help\)$'
	'dct53|type-flag-given-value|get --int=5 %F% a|-|1||^option --int takes no value \(see --help\)$'
	## 20260918 item 23: three usage errors that neither said the fix nor
	## pointed at the help.
	'dct54|raw-array-see-help|get --raw --array %F% a|-|1||has no --array form \(see --help\)$'
	'dct55|layer-stdin-set-see-help|set --layer=- %F%|-|1||^--layer=- is not valid for set: .*\(see --help\)$'
	'dct56|init-strictness-see-help|init --strictness=1 --schema=%S2%|-|1||^option --strictness not valid for init: .*\(see --help\)$'
	## 20260918 items 19 and 20: explain gave a file spelling that is a comment,
	## and left out the V097 a user meets most.
	'dct4v|explain-e003|explain E003|-|0|\nE003  error       selector names an instance that doesn\x27t exist\n  This happens with a(5).b when there\x27s only one a. An index selects an\n  existing instance by position and never creates one, so a binding line\n  should select by value instead.\n\n|-'
	'dct4w|explain-v097|explain V097|-|0|\nV097  error       generated output doesn\x27t load, or fails its own schema\n  init checks its own output before returning it, so a starter config that\n  would fail its first check is a fault instead. A default outside its\n  field\x27s constraints is one cause. A required path nothing can generate is\n  the other, such as one with an index selector, a(0), or a * name. The\n  line number is 0.\n\n|-'
	## 20260830 item 35: -h and --help after FILE were an unknown option, though
	## every other option is read there.
	'dbzrd|help-after-file|get %F% -h|-|0|-|-'
	'dbzre|help-after-file-long|get %F% --help|-|0|-|-'
	## 20260830 item 47: at the default strictness a recovered-from typo was
	## silent unless --write was passed, so stdout had the repair with
	## nothing said about it.
	'dbzrf|fmt-diags-without-write|fmt %B%|-|0|-|E015 missing colon'
	'dbzrg|set-diags-without-write|set --set=a=2 %B%|-|0|-|E015 missing colon'
	## 20260804: given a --set, set takes its edits from the options and leaves
	## stdin alone, or a set run from a terminal would sit waiting on it.
	'dd5gy|set-option-skips-stdin|set --set=a=2 %F%|int\tx\t7\n|0|a: 2\n## SHCL format 3.0\n|-'
	## 20260829 item 6: --set split PATH from VALUE at the first '=' anywhere, so
	## a selector holding one could not be addressed at all.
	'dbzrh|set-eq-in-selector|set --set=x(a=b).c=1 %X%|-|0|x(a=b):\n\tc: 1\n## SHCL format 3.0\n|-'
	## 20260905 item 3: a quote anywhere in the path was read as opening a quoted
	## piece, so an apostrophe in a bare selector left every later '=' looking
	## quoted and the option was refused while get on the same path worked.
	## A quote in a bare selector body is E025 now (2026100207032800), so these
	## two are refused; the quoted rows below take their place.
	#"dc81c|set-quote-in-selector|set --set=srv[O'Brien].port=9 %Q%|-|0|srv[\"O'Brien\"]:\n\tport: 9\n|-"
	#"dc81d|set-default-quote-in-selector|set --set-default=srv[O'Brien].port=9 %Q%|-|0|srv[\"O'Brien\"]:\n\tport: 0\n|-"
	"ddhwp|set-quoted-quote-in-selector|set --set=srv(\"O'Brien\").port=9 %Q%|-|0|srv(\"O'Brien\"):\n\tport: 9\n## SHCL format 3.0\n|-"
	"ddhwq|set-default-quoted-quote-in-selector|set --set-default=srv(\"O'Brien\").port=9 %Q%|-|0|srv(\"O'Brien\"):\n\tport: 0\n## SHCL format 3.0\n|-"
	"ddhwr|set-bare-quote-in-selector-refused|set --set=srv(O'Brien).port=9 %Q%|-|1||not a usable path"
	"dc81a|set-quoted-selector-eq|set --set=x(\"k)=v\").d=2 %X%|-|0|x(a=b):\n\tc: 0\n\nx: \"k)=v\"\n\td: 2\n## SHCL format 3.0\n|-"
	## set writes back the lines its edits leave alone, printing or in place,
	## where fmt writes the canonical form.
	'dd3ta|set-keeps-lines|set %K% --set=block.a=2|-|0|# note\nName:   "x"   # c\nblock:\n    a: 2\n## SHCL format 3.0\n|-'
	'dd3tb|set-write-keeps-lines|set --write %K% --set=block.b=3|-|0|-|-|# note\nName:   "x"   # c\nblock:\n    a: 1\n    b: 3\n## SHCL format 3.0\n'
	'dd3tc|fmt-write-rewrites-all|fmt --write %K%|-|0|-|-|# note\nname: "x"  # c\nblock:\n\ta: 1\n## SHCL format 3.0\n'
	## A new line ends the way most of the file's lines do, not its first.
	'ddb4v|set-write-eol-mostly-crlf|set --write %KM% --set=d=4|-|0|-|-|a: 1\nb: 2\r\nc: 3\r\n\r\nd: 4\r\n## SHCL format 3.0\r\n'
	'ddb4w|set-write-eol-mostly-lf|set --write %KN% --set=d=4|-|0|-|-|a: 1\r\nb: 2\nc: 3\n\nd: 4\n## SHCL format 3.0\n'
	## A changed line keeps its own, a raw block turned scalar too.
	'ddc5p|set-write-eol-raw-to-scalar|set --write %KR% --set=r=9|-|0|-|-|x: 1\ny: 2\nr: 9\r\nz: 3\n## SHCL format 3.0\n'
	## No final newline stays none, whichever way the new last line ended.
	'ddc5q|set-write-eol-no-final-crlf|set --write %KT% --remove=z|-|0|-|-|a: 1\r\nb: 2\nc: 3\nx: 0\n## SHCL format 3.0\n'
	'ddc5r|set-write-eol-no-final-lf|set --write %KU% --remove=z|-|0|-|-|a: 1\r\nb: 2\r\nc: 3\r\nx: 0\r\n## SHCL format 3.0\r\n'
	## A dropped line refuses the write only when the save falls back to
	## canonical. Removing margin would put stray under window, so that one does.
	'dd4xj|set-write-keeps-dropped|set --write %KL% --set=font.size=13|-|0|-|E012|font:\n\tsize: 13\nwindow:\n\t\tmargin: 4\n\tstray: 1\nlast: 1\n## SHCL format 3.0\n'
	'dd4xk|set-write-fallback-refused|set --write %KL% --remove=window.margin|-|7|-|would delete 1 line|font:\n\tsize: 12\nwindow:\n\t\tmargin: 4\n\tstray: 1\nlast: 1\n'
	## 20260926 item 1: a rewritten line took a dropped line with it at exit
	## 0, an element under a field with a value or an E018 line between two
	## lines of one block. The element is kept now (E011, 2026102821334870),
	## so the rewrite keeps it too.
	'dd6wm|set-write-keeps-dropped-element|set --write %KE% --set=val=9|-|0|-|!would delete|val: 9\n\t- e\nz: 2\n## SHCL format 3.0\n'
	## 2026102820592074: an E011 item after a kept line under an E028 array line
	## moved that line to the root, above the array line.
	'dektp|fmt-keeps-line-under-array-line|fmt -|srv.srv: 2\nsrv: [v1]\n\t* 7\n\t- 0\n\tc: 1\n|0|srv: [v1]\n\tsrv: 2\n\t* 7\n\t- 0\n\tc: 1\n## SHCL format 3.0\n|E028'
	## 2026102821334970: an index that selects no instance is kept (E003), so a
	## save loses nothing. A dotted line onto items through an index stays as
	## written, where it used to go out as a comment.
	'deky3|fmt-keeps-index-no-instance|fmt -|a: 1\na(5).b: 2\nz: 1\n|0|a: 1\na(5).b: 2\nz: 1\n## SHCL format 3.0\n|E003'
	'deky4|fmt-check-keeps-index-no-instance|fmt --check -|a: 1\na(5).b: 2\nz: 1\n## SHCL format 3.0\n|0||!would refuse'
	'deky5|fmt-keeps-dotted-line-onto-items|fmt -|srv:\n\t- a\nsrv(0).tls: on\n|0|srv:\n\t- a\nsrv(0).tls: on\n## SHCL format 3.0\n|E001'
	## 20260926 idea 2: a save meant to keep the lines that rewrote the whole
	## file said nothing.
	'dd71c|set-write-says-canonical|set --write %KF% --set=b=3|-|0|-|rewritten in the canonical form|a:\n\tx: 1\n\ty: 1\nb: 3\n## SHCL format 3.0\n'
	## The kept line before a dotted line now sits level with its first name
	## (2026100213205957), so this save keeps its lines, the dropped one too.
	#'dd6wn|set-write-keeps-dropped-between|set --write %KG% --set=x=v|-|7|-|would delete 1 line|x[*]: [1, 2\n x:\nx.a: 2\n'
	'dddqs|set-write-keeps-dropped-gap|set --write %KG% --set=x=v|-|0|-|-|x(*): [1, 2\n x:\nx: v\n a: 2\n## SHCL format 3.0\n'
	'dddqt|set-write-gap-fallback-refused|set --write %KG% --set=x.b=1|-|7|-|would delete 1 line|x(*): [1, 2\n x:\nx.a: 2\n'
	## 2026100717500003: without --write, set printed the canonical text with
	## the dropped line gone, at exit 0, where --write refused. The print now
	## answers as --write does, so `set f ... > f.new && mv f.new f` is safe.
	'ddp0q|set-print-refused-element|set %KE% --set=val=9|-|0|val: 9\n\t- e\nz: 2\n## SHCL format 3.0\n|!refusing## SHCL format 3.0\n|val: 1\n\t- e\nz: 2\n'
	'ddp0r|set-print-fallback-refused|set %KL% --remove=window.margin|-|7||refusing to print: this result would delete 1 line|font:\n\tsize: 12\nwindow:\n\t\tmargin: 4\n\tstray: 1\nlast: 1\n'
	'ddp0s|set-print-lossy|set --lossy %KE% --set=val=9|-|0|val: 9\n\t- e\nz: 2\n## SHCL format 3.0\n|!canonical form## SHCL format 3.0\n|val: 1\n\t- e\nz: 2\n'
	'ddp0t|set-print-keeps-dropped|set %KL% --set=font.size=13|-|0|font:\n\tsize: 13\nwindow:\n\t\tmargin: 4\n\tstray: 1\nlast: 1\n## SHCL format 3.0\n|!canonical## SHCL format 3.0\n|-'
	'ddp0v|set-print-says-canonical|set %KF% --set=b=3|-|0|a:\n\tx: 1\n\ty: 1\nb: 3\n## SHCL format 3.0\n|printed in the canonical form|-'
	## A layer under FILE is a merge, which keeps no lines, so a lost line
	## anywhere refuses, and --lossy prints with no word about keeping them.
	'ddp0w|set-print-layer-refused|set --set=q=1 --layer=%F% %KL%|-|7||refusing to print|-'
	'ddp0x|set-print-layer-lossy|set --lossy --set=q=1 --layer=%F% %KL%|-|0|-|!canonical form|-'
	## 2026102821530643: the layer's kept item stays in the block it sat in,
	## where it went to the root, above the field.
	'dekz5|set-layer-keeps-kept-line-in-block|set --set=q=1 --layer=%KE% %KE%|-|0|val: 1\n\t- e\n\t- e\nz: 2\n\nq: 1\n## SHCL format 3.0\n|-'
	"dc81b|set-open-quote-refused|set --set=a(\"open=1 %X%|-|1|-|bad --set value"
	## 20260909 item 13: a value built by a setter or a selector read as
	## unquoted, so quoted thousands were BadType until a save and reload.
	## 2026101010054746: a quoted thousands number is text now, so these read
	## BadType before a save and after one, like the bare form.
	# 'dcntn|set-quoted-thousands|get --int --set=a=1,000 %F% a|-|0|1000\n|-'
	# "dcntp|set-selector-thousands|get --int --set=x(\"1,000\").y=1 %F% x|-|0|1000\n|-"
	# 'dcntq|selector-thousands|get --int %SQ% srv|-|0|1000\n|-'
	'ddwhj|set-quoted-thousands-text|get --int --set=a=1,000 %F% a|-|4||not a valid int'
	"ddwhk|set-selector-thousands-text|get --int --set=x(\"1,000\").y=1 %F% x|-|4||not a valid int"
	'ddwhm|selector-thousands-text|get --int %SQ% srv|-|4||not a valid int'
	## A quoted one is still not a number at Standard.
	'ddwhh|quoted-thousands-int|get --int - p|p: "80,443"\n|4||not a valid int'
	## 2026101309122757: Loose reads a quoted thousands number again.
	# "ddwht|quoted-thousands-float|get --float --strictness=loose - p|p: '1,000'\n|4|0\n|not a valid float"
	"ddx00|loose-quoted-thousands-float|get --float --strictness=loose - p|p: '1,000'\n|0|1000\n|-"
	"ddx01|loose-quoted-money-int|get --int --strictness=loose - p|p: \"\$1,200.50\"\n|0|1201\n|-"
	'ddx02|loose-bare-thousands-text|get --int --strictness=loose - p|p: 1,200\n|4||not a valid int'
	'ddx03|strict-quoted-thousands-text|get --int --strictness=strict - p|p: "1,200"\n|4||not a valid int'
	## A bare one stays bare through fmt and a setter, so it reads as text after a save too.
	"ddx04|fmt-keeps-bare-thousands|fmt -|p: 80,443\nq: \$1,200.50\n|0|p: 80,443\nq: \$1,200.50\n## SHCL format 3.0\n|-"
	'ddx05|set-keeps-bare-thousands|set --set=p=1,200 -|a: 1\n|0|a: 1\n\np: 1,200\n## SHCL format 3.0\n|-'
	'ddx07|loose-set-thousands-text|get --int --strictness=loose --set=a=1,000 %F% a|-|4||not a valid int'
	## 2026101514324702: over a quoted value too, whatever its quote kind.
	"de033|set-thousands-over-quoted|set --set=p=1,200 --set=q=\$1,200 -|p: \"x\"\nq: \`x\`\n|0|p: 1,200\nq: \$1,200\n## SHCL format 3.0\n|-"
	'de034|loose-set-thousands-over-quoted|get --int --strictness=loose --set=p=1,200 - p|p: "x"\n|4||not a valid int'
	## 2026101318521195: a trailing `.` is fine on one, a leading one is not.
	'ddxep|loose-quoted-thousands-dot-int|get --int --strictness=loose - p|p: "1,200."\n|0|1200\n|-'
	"ddxeq|loose-quoted-money-dot-pct|get --float --strictness=loose - p|p: \"\$1,200.%\"\n|0|12\n|-"
	'ddxer|fmt-keeps-bare-thousands-dot|fmt -|p: 1,200.\n|0|p: 1,200.\n## SHCL format 3.0\n|-'
	'ddxes|standard-quoted-thousands-dot|get --float - p|p: "1,200."\n|4||not a valid float'
	'ddxet|loose-leading-dot-thousands-text|get --float --strictness=loose - p|p: ".1,200"\n|4||not a valid float'
	## 3.0: bracket text after the colon is one outcome, kept verbatim. The
	## 2.x selector sugar is that shape now too, and migrate is what brings
	## a file written with it across.
	## One diagnostic is one line, and a name is printed the way the emitter
	## would write it. A line break in a name used to split one hint across
	## three stderr lines, and a flat `x.y` printed the same as `x` nesting `y`.
	'dcq4e|diag-name-line-break|check %NB%|-|0|line 2: Hint: H001\nok (1 diagnostic(s))\n|^line 2: Hint: H001 ."a\\nb". repeats'
	## The value half of the same rule: the H001 hint splices the repeated
	## values into its suggestion, and a value with a line break used to go
	## in raw, so the hint arrived as four stderr lines.
	'dcx6q|diag-value-line-break|check %NV%|-|0|line 2: Hint: H001\nok (1 diagnostic(s))\n|^line 2: Hint: H001 .srv. repeats as a bare leaf - did you mean .srv: \["a◉NEWLINE◉b", "c◉NEWLINE◉d"\].\?$'
	'dcq4f|diag-name-dotted|check --schema=%SN% %DN%|-|6|line 1: Error: V001\nfailed: 1 diagnostic(s), 1 error(s)\n|unknown field ."x\.y".'
	## 20260918 item 14: the same for schema text, which every code below printed raw.
	'dct3y|schema-text-v002|check --schema=%SL% %DL%|-|6|-|V002 required path missing: a\."x◉NEWLINE◉y"$'
	'dct3z|schema-text-v003|check --schema=%SL% %DL%|-|6|-|V003 wrong type at .c\."x◉NEWLINE◉y".: value isn.t a valid bool$'
	'dct40|schema-text-v004|check --schema=%SL% %DL%|-|6|-|V004 value not allowed at .b\."x◉NEWLINE◉y".: 9$'
	'dct41|schema-text-v005|check --schema=%SL% %DL%|-|6|-|V005 value below min 5 at .b\."x◉NEWLINE◉y".: 1$'
	'dct42|schema-text-v006|check --schema=%SL% %DL%|-|6|-|V006 value above max 6 at .b\."x◉NEWLINE◉y".: 9$'
	'dct43|schema-text-v007|check --schema=%SL% %DL%|-|6|-|V007 instance count out of bounds at .b\."x◉NEWLINE◉y".: 2 not in 3\.\.3$'
	'dct44|schema-text-v091|check --schema=%SM% %DL%|-|6|-|V091 unknown schema type .in◉NEWLINE◉t.$'
	'dct45|schema-text-v093|check --schema=%SM% %DL%|-|6|-|V093 bad schema path: d\."x◉NEWLINE◉y"\.$'
	## A bracket array is the array spelling now, not E019 (2026100207032800).
	'dc81j|bracket-array-check|check %BA%|-|0|ok (0 diagnostic(s))\n|-'
	'dcb0f|bracket-array-write-kept|fmt --write %BW%|-|0||-'
	## The line under bracket text loads now (2026100115403384), so these two
	## no longer hold: no E018, nothing lost, and the write goes through.
	#'dc81m|sugar-check|check %W%|-|6|line 1: Error: E019\nline 2: Error: E018\nfailed: 2 diagnostic(s), 2 error(s)\n|-'
	## The sugar is an array on a field with a line under it now (E028): the
	## line is kept, and the line under it loads under the field with no value.
	'dc81k|sugar-check-strict|check --strictness=strict %W%|-|6|-|-'
	#'dcb0n|sugar-write-refused|fmt --write %W%|-|7|-|would delete 1 line'
	'ddceb|sugar-check-block|check %W%|-|6|line 1: Error: E028\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E028 an array on a field with lines under it; the field takes one plain value or none$'
	'ddcec|sugar-block-read|get %W% base.lat|-|0|42\n|-'
	'ddced|sugar-write-kept|fmt --write %W%|-|0||-'
	'dddqq|kept-under-kept-fmt|fmt -|a: [1\n\tb: [2\n|0|a: [1\n\tb: [2\n## SHCL format 3.0\n|-'
	'dddqr|kept-before-dotted-fmt|fmt -|k: [3\nm.n: 2\n|0|k: [3\nm:\n\tn: 2\n## SHCL format 3.0\n|-'
	## A comment between nested kept lines nests with them (2026100218185700).
	'ddgj2|comment-under-kept-fmt|fmt -|a: [1\n\t# note\n\tb: [2\n|0|a: [1\n\t# note\n\tb: [2\n## SHCL format 3.0\n|-'
	'ddgj3|comment-under-kept-in-block-fmt|fmt -|x:\n  a: [1\n    # note\n    b: [2\n  c: 1\n|0|x:\n\ta: [1\n\t\t# note\n\t\tb: [2\n\tc: 1\n## SHCL format 3.0\n|-'
	## A new field at the end of a block goes after the kept lines that end it,
	## not above them (2026100117214802).
	'ddghw|set-new-key-after-kept-end|set --set=b=1 -|x: 1\na:   [1\n# end\n|0|x: 1\na:   [1\n\nb: 1\n# end\n## SHCL format 3.0\n|-'
	'ddghx|set-new-key-after-kept-in-block|set --set=s.b=1 -|s:\n    a:   [1\n    # c\n|0|s:\n    a:   [1\n    b: 1\n    # c\n## SHCL format 3.0\n|-'
	## A set whose new instance folds into an old one leaves the kept lines
	## where they were, and a kept line of a stacked list's name among its
	## items is commented out on the first set (2026110312163204, 05).
	'detsf|set-fold-keeps-kept-lines|set --set=a.b(z)=y -|a:\n\tb: y\n\tc: 1\n\t- 1\n|0|a:\n\tb: y\n\tc: 1\n\t- 1\n## SHCL format 3.0\n|-'
	'detsg|set-stacked-kept-name-once|set --set=a=1 -|a:\n\t- 1\n\ta: [1, 2\n\t- 2\n|0|# a: [1, 2  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing \x27]\x27 on the line\na: 1\n## SHCL format 3.0\n|-'
	## A load that folds 2 instances of one name and value leaves the kept
	## lines read beside the later one where they were (2026110315051536).
	'devrb|fmt-fold-keeps-kept-lines|fmt -|a:\n\tb: y\n\tc: 1\n\t- 1\n\tb: y\n\td: 2\nb: y\nc: 1\nq: [1\nb: y\n|0|a:\n\tb: y\n\tc: 1\n\t- 1\n\td: 2\nb: y\nc: 1\nq: [1\n## SHCL format 3.0\n|-'
	## Arrays are written in brackets, and a list item is `- ` then one value
	## (2026100207032800). Each error names what is wrong.
	'ddhny|array-e019-text-after|check -|log: [INFO] started\n|6|line 1: Error: E019\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E019 malformed array, text after .\].; quote the value if it is text$'
	'ddhnz|array-e019-nested|check -|n: [[1, 2], 3]\n|6|line 1: Error: E019\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E019 malformed array, a .\[. inside an array; quote the value if it is text$'
	'ddhp0|array-e019-empty-element|check -|g: [a,, b]\n|6|line 1: Error: E019\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E019 malformed array, an empty element; quote the value if it is text$'
	'ddhp1|array-e019-unclosed|check -|o: [a, b\n|6|line 1: Error: E019\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E019 malformed array, no closing .\]. on the line; quote the value if it is text$'
	'ddhp2|array-e026-bare-comma|check -|ports: 80, 443\n|6|line 1: Error: E026\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E026 a comma then a space or the end in a bare value; write an array in brackets as \[a, b\], or quote the text$'
	'ddhp3|list-e013-old-marker|check -|a:\n\t* x\n|6|line 2: Error: E013\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 2: Error: E013 a list item is written .- . now rather than .\*.$'
	'ddhp4|list-e027-name|check -|a:\n\t- name:\n|6|line 2: Error: E027\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 2: Error: E027 a list item with a colon then a space or the end; write a list of objects as instances, or quote the item if it is text$'
	'ddhp5|list-e019-nested|check -|a:\n\t- [x]\n|6|line 2: Error: E019\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 2: Error: E019 a list item is one value, and arrays don.t nest; quote the item if it is text$'
	'ddhp9|h001-suggests-brackets|check -|x: a\nx: b\n|0|line 2: Hint: H001\nok (1 diagnostic(s))\n|did you mean .x: \[a, b\].\?$'
	'ddhpa|fmt-keeps-stacked|fmt -|a:\n  - x\n  - "y z"\nb: [1,2]\n|0|a:\n\t- x\n\t- "y z"\nb: [1, 2]\n## SHCL format 3.0\n|-'
	## An array on a field with fields under it is E028: the line is kept and
	## written in place of the field's, and the fields under it load under the
	## field with no value. One that joined an earlier binding of its value
	## leaves that one its value.
	'ddhwv|array-e028-check|check -|route: [GET, POST]\n\tpath: /x\n|6|line 1: Error: E028\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E028 an array on a field with lines under it; the field takes one plain value or none$'
	'ddhww|array-e028-read-under|get - route.path|route: [GET, POST]\n\tpath: /x\n|0|/x\n|-'
	'ddhwx|array-e028-read-field|get - route|route: [GET, POST]\n\tpath: /x\n|2|\n|-'
	'ddhwy|array-e028-fmt-kept|fmt -|route:   [GET, POST]\n  path: /x\n|0|route:   [GET, POST]\n\tpath: /x\n## SHCL format 3.0\n|-'
	'ddhwz|array-e028-joined-binding|fmt -|c: [v2]\nc:[v2]\n\tq: 1\n|0|c: [v2]\nc:[v2]\n\tq: 1\n## SHCL format 3.0\n|^line 2: Error: E028'
	## A list item with a bare comma is E026, kept among the items (it was
	## E010 and dropped).
	'ddhx0|list-e026-item-check|check -|a:\n\t- x, y\n\t- z\n|6|line 2: Error: E026\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 2: Error: E026 a comma then a space or the end in a list item; an item is one value, so quote the text$'
	'ddhx1|list-e026-item-kept|fmt -|a:\n\t- x, y\n\t- z\n|0|a:\n\t- x, y\n\t- z\n## SHCL format 3.0\n|-'
	## A bare value or list item may hold spaces, and a colon or comma with
	## text right after it is text. One with a blank or the end after it is an
	## error that says what to do (2026100207032800, 20261006).
	'ddjyc|bare-spaces-read|get - t|t: My  App  # c\n|0|My  App\n|-'
	'ddjyd|bare-spaces-fmt|fmt -|t: My  App\nl:\n\t- New York\n|0|t: "My  App"\nl:\n\t- "New York"\n## SHCL format 3.0\n|-'
	'ddjye|bare-comma-text-read|get - o|o: rw,noatime\n|0|rw,noatime\n|-'
	'ddjyf|bare-colon-text-fmt|fmt -|d: :0\nu: http://h:80/p\n|0|d: ":0"\nu: "http://h:80/p"\n## SHCL format 3.0\n|-'
	'ddjyg|e025-loose-colon-check|check -|host: a.com port: 80\n|6|line 1: Error: E025\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E025 a colon then a space in a bare value; put each field on its own line, or quote the value$'
	'ddjyh|e025-tab-check|check -|t: a\tb\n|6|line 1: Error: E025\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E025 a tab in a bare value; quote it$'
	'ddjyj|e026-trailing-comma-check|check -|x: a,\n|6|line 1: Error: E026\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E026 a comma then a space or the end in a bare value'
	'ddjyk|e027-name-value-check|check -|a:\n\t- name: value\n\t- b\n|6|line 2: Error: E027\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 2: Error: E027 a list item with a colon then a space or the end'
	'ddjym|e025-selector-colon-check|check -|srv(a:b).p: 1\n|6|line 1: Error: E025\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E025 a colon in a bare selector; quote it$'
	## An apostrophe with text on both sides is text in a bare value or item,
	## and still E025 next to a blank or in an element (2026102307035781).
	'debp8|apostrophe-in-word-read|get - n|n: O\x27Brien\n|0|O\x27Brien\n|-'
	'debp9|apostrophe-in-word-fmt|fmt -|t: Jim\x27s Server\nl:\n\t- rock\x27n\x27roll\n|0|t: "Jim\x27s Server"\nl:\n\t- "rock\x27n\x27roll"\n## SHCL format 3.0\n|-'
	'debpa|e025-apostrophe-blank-check|check -|n: O\x27 Brien\n|6|line 1: Error: E025\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E025 a quote in a bare value; quote it$'
	'debpb|e025-apostrophe-element-check|check -|a: [O\x27Brien]\n|6|line 1: Error: E025\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E025 a quote in a bare array element; quote it$'
	'ddjyn|array-tight-comma-splits|set --set-literal=t=[a,b] -|t: 1\n|0|t: [a, b]\n## SHCL format 3.0\n|-'
	'ddjyp|set-literal-comma-text|set --set-literal=o=rw,noatime --set=e=a, -|o: 1\n|0|o: "rw,noatime"\n\ne: "a,"\n## SHCL format 3.0\n|-'
	'ddjyq|migrate-comma-list|migrate --from=2.0 -|x: a,b\ny: a, b\n|0|x: [a, b]\ny: [a, b]\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	'ddjyr|migrate-comma-ambiguous|migrate -|y: a,b\n|7|y: a,b\n|read one way under 2.x and another'
	## 1.0 to 2.0 took a raw body's shared indent off, and the 2.x builds after
	## 2.0 read it as typed, so without --from the body reads two ways
	## (2026112013244228).
	'dfjng|migrate-raw-body-ambiguous|migrate -|q: ~~~sql\n  SELECT 1\n    FROM t\n~~~\nport: 80\n|7|q: ~~~sql\n  SELECT 1\n    FROM t\n~~~\nport: 80\n|doesn.t say which it was written for.*--from=FORMAT'
	## 2.x read `k: s,` as `k: s`, one field with the line after it.
	'ddrgk|migrate-lone-element|migrate --from=2.0 -|k: s,\nk: s\n|0|k: s\nk: s\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	## A bare number in a selector picks by position, so where another
	## instance has it as its value, the line gets H010 naming the quoted
	## spelling. Where the instance it picks has that value, or the body is
	## quoted, there's nothing to say (2026110217340701).
	'dfsj2|h010-index-not-value|check -|node: 1\n\tip: a\nnode: 2\n\tip: b\nnode: 3\n\tip: c\nnode(2).role: primary\n|0|line 7: Hint: H010\nok (1 diagnostic(s))\n|^line 7: Hint: H010 index 2 picks a .node. by position, not the one whose value is 2; write [(]"2"[)] to pick that one by value$'
	## A lookup path says the same on stderr, since a library lookup can't.
	'dfsj4|h010-lookup-get|get - node(2).ip|node: 1\n\tip: a\nnode: 2\n\tip: b\nnode: 3\n\tip: c\n|0|c\n|^node[(]2[)].ip: Hint: H010 index 2 picks a .node. by position, not the one whose value is 2; write [(]"2"[)] to pick that one by value$'
	'dfsj5|h010-lookup-count-children|count - node(+02)|node: 1\n\tip: a\nnode: 2\n\tip: b\nnode: 3\n\tip: c\n|0|1\n|^node[(][+]02[)]: Hint: H010 index 2 picks'
	'dfsj6|h010-lookup-quiet|get - node("2").ip|node: 1\n\tip: a\nnode: 2\n\tip: b\nnode: 3\n\tip: c\n|0|b\n|!H010'
	'dfsj3|h010-quiet-when-they-agree|check -|node: 0\n\tip: a\nnode: 1\n\tip: b\nnode: 2\n\tip: c\nnode(2).x: 1\nnode("1").y: 2\nnode(1).z: 3\n|0|ok (0 diagnostic(s))\n|!H010'
	## 2.x split these at the comma, but nobody meant half a pair, so --from
	## rewrites nothing, the lines around it included (2026111016205702).
	'dfsj0|migrate-from-comma-in-parens|migrate --from=2.0 -|a: x,y\nk: sma(close, 10)\n|7|a: x,y\nk: sma(close, 10)\n|^-: 1 value.s. have a comma inside a backtick, paren, bracket or brace pair, which 2.x split there and nobody means; left as written [(]quote them or split them by hand, then run again[)]$'
	'dfsj1|upgrade-from-comma-in-backticks|upgrade --from=2.0 -|q: \x60a, b\x60\n|7||^-: 1 value.s. have a comma inside a backtick, paren, bracket or brace pair, which 2.x split there and nobody means; nothing written [(]quote them or split them by hand, then run again[)]$'
	## Without --from, a cut pair isn't one --from rewrites, so it gets its own
	## line with the way out, and the rest keep the --from pointer
	## (2026112516450897).
	'dfty8|upgrade-cut-pair-alone|upgrade -|a: x\nk: sma(close, 10)\n|7||=line 2: Error: E026 a comma then a space or the end in a bare value; write an array in brackets as [a, b], or quote the text\n-: 1 value(s) have a comma inside a backtick, paren, bracket or brace pair, which 2.x split there and nobody means; nothing written (quote them or split them by hand, then run again)\n'
	'dfty9|migrate-cut-pair-apart|migrate -|a: x,y\nk: {p, q}\n|7|a: x,y\nk: {p, q}\n|=line 2: Error: E026 a comma then a space or the end in a bare value; write an array in brackets as [a, b], or quote the text\n-: 1 value(s) read one way under 2.x and another under these rules, and the file doesn\x27t say which it was written for; left as written (--from=FORMAT rewrites them)\n-: 1 value(s) have a comma inside a backtick, paren, bracket or brace pair, which 2.x split there and nobody means; left as written (quote them or split them by hand, then run again)\n'
	'dftya|upgrade-write-cut-pair|upgrade --write %UPW%|-|7||^.*created[.]shcl: 1 value.s. have a comma inside a backtick, paren, bracket or brace pair, which 2.x split there and nobody means; nothing written [(]quote them or split them by hand, then run again[)]$|a: x\nk: sma(close, 10)\n'
	## A comment on a stacked item stays on it, and one among the items stays
	## among them.
	'ddhx2|list-item-comment-fmt|fmt -|l:\n\t# first\n\t- a  # one\n\t- b\n|0|l:\n\t# first\n\t- a  # one\n\t- b\n## SHCL format 3.0\n|-'
	## An array setter keeps a stacked list stacked, as an overwrite keeps
	## quotes, and a backtick value goes in through --set-literal.
	'ddhx3|set-stacked-stays-stacked|set --set-literal=l=[1,2] -|l:\n\t- a\n|0|l:\n\t- 1\n\t- 2\n## SHCL format 3.0\n|-'
	"ddhx4|set-literal-backtick|set --set-literal=c=\`#FF8800\` -|c: 1\n|0|c: \`#FF8800\`\n## SHCL format 3.0\n|-"
	"ddhx5|set-keeps-backtick-kind|set --set=c=y -|c: \`x\`\n|0|c: \`y\`\n## SHCL format 3.0\n|-"
	## A setter that would put a field under an array, or an array over
	## fields, is refused (E028 on a reload).
	'ddhx6|set-field-under-array-refused|set --set=l.c=1 -|l: [a]\n|1||^--set: cannot write l.c: an array takes no lines under it \(see --help\)$'
	'ddhx7|set-array-over-fields-refused|set --set-literal=c=[1,2] -|c: 1\n\tk: 2\n|1||^--set-literal: cannot write c: a field with lines under it takes one plain value or none \(see --help\)$'
	## A selector matches one plain value. A bare body with a space or a quote
	## is E025 in a lookup too, and an array value is never selected.
	'ddhx8|get-bare-space-selector|get - base(New◉SPACE◉York).lat|base: "New York"\n\tlat: 1\n|0|1\n|-'
	'ddhx9|count-selector-skips-array|count - x(a)|x: [a]\nx: a\n|0|1\n|-'
	## A read's PATH that cannot parse is a usage error since 2026100717500001,
	## so this one is exit 1 now; ddnzg below takes its place.
	#"ddhxc|get-bare-quote-selector-refused|get %Q% srv(O'Brien).port|-|3|\n|no value at that path"
	## 2026100610073400: a selector is written in parens. One in brackets is
	## E029, kept as written, and a path in brackets is refused with a reason.
	'ddkcr|e029-check|check -|a[x].b: 1\n|6|line 1: Error: E029\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E029 selector in brackets; write it in parens as name\(value\), since brackets are only for arrays, at column 2$'
	'ddkcs|e029-lines-under-load|get - srv(web).host|srv: web\n\tport: 80\nsrv[web]:\n\thost: h\n|0|h\n|E029'
	'ddkct|e029-fmt-keeps-line|fmt -|srv: web\n\tport: 80\nsrv[web]:\n\thost: h\n|0|srv[web]:\nsrv: web\n\tport: 80\n\thost: h\n## SHCL format 3.0\n|E029'
	## Exit 1 since 2026100717500001, with the same reason; ddnzc below.
	#'ddkd6|get-bracket-path-named|get %F% a[0]|-|3|\n|a selector is written in parens now, name\(value\)'
	'ddkcv|set-bracket-path-named|set --set=a[0].b=1 %F%|-|1||^--set: cannot write a\[0\]\.b: a selector is written in parens now, name\(value\) \(see --help\)$'
	'ddkcw|remove-bracket-path-named|set --remove=a[0] %F2%|-|1||^bad --remove value \(a selector is written in parens now, name\(value\)\): a\[0\] \(see --help\)$'
	'ddkcx|ops-remove-bracket-path-named|set %F2%|remove\ta[0]\n|1||^op line 1: cannot remove a\[0\]: a selector is written in parens now, name\(value\) \(see --help\)$'
	'ddkcy|schema-bracket-path-named|check --schema=- %F%|field: "a[*].b"\n|6|line 1: Error: V093\nfailed: 1 diagnostic(s), 1 error(s)\n|V093 bad schema path: a\[\*\]\.b; selector in brackets; write it in parens'
	## 2026110613470301: a '#' outside quotes in a path opens a comment, as on a
	## file line, so the path is refused. Cut at the '#', --remove used to take
	## out the whole section above at exit 0.
	'dez5f|remove-hash-path-refused|set --remove=colors#primary -|colors:\n\tprimary: red\n\tsecondary: blue\n"colors#primary": x\n|1||^bad --remove value \(not a usable path\): colors#primary \(see --help\)$'
	'dez5g|remove-quoted-hash-path|set --remove="colors#primary" -|colors:\n\tprimary: red\n\tsecondary: blue\n"colors#primary": x\n|0|colors:\n\tprimary: red\n\tsecondary: blue\n## SHCL format 3.0\n|-'
	'dez5h|ops-set-hash-path-refused|set %F2%|string\tcolors#primary\tz\n|1||^op line 1: cannot write colors#primary: not a usable path \(see --help\)$'
	## 2026110613470313: E003 names the index as written, not the u64 cap.
	'dez5j|e003-index-as-written|check -|c: x\nc(99999999999999999999999).d: 2\n|6|line 2: Error: E003\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 2: Error: E003 no instance 99999999999999999999999 of .c.$'
	## Exit 1 since 2026100717500001; ddnzf below.
	#'ddkd7|get-hash-index-refused|get %F% a(#0)|-|3|\n|no value at that path'
	'ddkd3|set-hash-index-refused|set --set=a(#0)=2 %F%|-|1||not a usable path'
	'ddkcz|get-paren-index|get %F% a(0)|-|0|1\n|-'
	'ddkd0|e025-paren-in-selector|check -|a(x(y).b: 1\n|6|line 1: Error: E025\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 1: Error: E025 a paren in a bare selector; quote it$'
	'ddkd1|get-quoted-paren-selector|get - a("x)y")|a: "x)y"\n|0|x)y\n|-'
	'ddkd2|explain-e029|explain E029|-|0|\nE029  error       a selector in brackets, the old spelling\n  Selectors are written in parens, as in person(Bucky).city,\n  person("New York"), person(0), and person(*). Brackets are only for\n  arrays. The line is kept as written and binds nothing. When it selects by\n  value, the lines under it still load, under the instance it names. On a\n  command line, quote the path, since a bare ( is a syntax error in most\n  shells.\n\n|-'
	## 2026100717500001: a read took a PATH that cannot parse as not found, so
	## get --default printed the default at exit 0 and count printed 0. Every
	## read's PATH is refused at 1 now, as --remove's is, before the load. A
	## missing path still reads as not found, and children takes the empty
	## path as the top level.
	'ddnzc|get-bracket-path-usage|get %F% a[0]|-|1||=bad PATH (a selector is written in parens now, name(value)): a[0] (see --help)\n'
	'ddnzd|get-default-bad-path|get --int --default=8 %F% a[0].port|-|1||=bad PATH (a selector is written in parens now, name(value)): a[0].port (see --help)\n'
	'ddnze|get-default-unparsable|get --default=8 %F% a..b|-|1||=bad PATH (not a usable path): a..b (see --help)\n'
	'ddnzf|get-hash-index-usage|get %F% a(#0)|-|1||=bad PATH (not a usable path): a(#0) (see --help)\n'
	"ddnzg|get-bare-quote-selector-usage|get %Q% srv(O'Brien).port|-|1||=bad PATH (not a usable path): srv(O'Brien).port (see --help)\n"
	'ddnzh|get-empty-path-usage|get --default=8 %F% %E%|-|1||=bad PATH (not a usable path):  (see --help)\n'
	'ddnzj|get-value-in-path-usage|get --on-bad=error %F% a:1|-|1||=bad PATH (not a usable path): a:1 (see --help)\n'
	'ddnzk|count-bad-path-usage|count %F% a[0]|-|1||=bad PATH (a selector is written in parens now, name(value)): a[0] (see --help)\n'
	'ddnzm|instances-bad-path-usage|instances %F% a(|-|1||=bad PATH (not a usable path): a( (see --help)\n'
	'ddnzn|children-bad-path-usage|children %F% .a|-|1||=bad PATH (not a usable path): .a (see --help)\n'
	'ddnzp|children-empty-path-top|children %F2% %E%|-|0|a\nb\n|^$'
	'ddnzq|get-default-missing-path|get --default=8 %F% nope|-|0|8\n|^$'
	'ddhpb|tokens-array|tokens -|p: [a, b] # c\nq: [x\n- y\n|0|1:0 name=0-1 sep=1 value=3-9 array=3 elem=4-5 elem=7-8 comment=10\n2:0 name=0-1 sep=1 value=3-5 array=3 array-fault=3:no closing \x27]\x27 on the line elem=4-5\n3:0 item value=2-3 elem=2-3\n|-'
	'ddhpe|get-one-element-string|get - p|p: [80]\n|0|[80]\n|-'
	'ddhpf|get-one-element-int|get --int - p|p: [80]\n|0|80\n|-'
	'ddhpg|get-empty-array-good|get --array - p|p: []\n|0||-'
	## A repeat header the load folded away goes with the last line under it,
	## blank line and all, and stays with its blank line while anything under
	## it does (2026100115323232).
	'ddghy|remove-emptied-repeat-header|set --remove=account(0).name -|account: w\n\temail: a@x\n\naccount: w\n\tname: W\n\nz: 1\n|0|account: w\n\temail: a@x\n\nz: 1\n## SHCL format 3.0\n|-'
	'ddghz|set-keeps-blank-above-repeat|set --set=s.a=5 -|s:\n\ta: 1\n\ns:\n\tb: 2\n|0|s:\n\ta: 5\n\ns:\n\tb: 2\n## SHCL format 3.0\n|-'
	## New lines take the indent step most blocks use, not the first block's
	## (2026100115403386).
	'ddgj0|set-new-block-majority-step|set --set=shell.list.bash.command=bash -|window:\n\t\topacity: 1.0\nwindow:\n\tcolumns: 80\n|0|window:\n\t\topacity: 1.0\nwindow:\n\tcolumns: 80\n\nshell:\n\tlist:\n\t\tbash:\n\t\t\tcommand: bash\n## SHCL format 3.0\n|-'
	'ddgj1|set-new-block-space-step|set --set=d.e.f=1 -|a:\n  x: 1\nb:\n    y: 1\nc:\n    z: 1\n|0|a:\n  x: 1\nb:\n    y: 1\nc:\n    z: 1\n\nd:\n    e:\n        f: 1\n## SHCL format 3.0\n|-'
	'dcb0g|sugar-migrate|migrate %W%|-|0|base: Boston\n\tlat: 42\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	'dcb0h|sugar-migrate-write|migrate --write %W%|-|0||-'
	## An unknown escape in double quotes was refused and kept as written, not
	## read with the pair kept after its `\n` already turned into a newline. A
	## backslash is text since 2026100207032800, so these three read clean and
	## the rows after them pin the escape mark instead.
	#'dd5ds|escape-unknown-check|check -|a: "C:\\work\\new"\n|6|line 1: Error: E023\nfailed: 1 diagnostic(s), 1 error(s)\n|E023 unknown escape .\\w. in double quotes; write a backslash as .\\\\. or use single quotes$'
	#'dd5dt|escape-unknown-read|get - a|a: "C:\\work"\n|3|\n|no value at that path'
	#'dd5dv|escape-unknown-literal|set %F2%|literal\tx\t"C:\\work"\n|1||^op line 1: cannot write x'
	'ddhed|escape-mark-unknown-check|check -|a: "say \xe2\x97\x89HELLO\xe2\x97\x89"\n|6|line 1: Error: E023\nfailed: 1 diagnostic(s), 1 error(s)\n|E023 unknown escape'
	'ddhee|escape-mark-unknown-read|get - a|a: "\xe2\x97\x89NOPE\xe2\x97\x89"\n|3||no value at that path'
	'ddhef|escape-mark-unknown-literal|set %F2%|literal\tx\t"\xe2\x97\x89NOPE\xe2\x97\x89"\n|1||^op line 1: cannot write x'
	'ddheg|backslash-is-text-read|get - a|a: "C:\\work\\new"\n|0|C:\\work\\new\n|-'
	'dd5dq|escape-unknown-path|get - "a\w"|"a\\\\w": 1\n|3||no value at that path'
	'dd5dr|escape-doubled-path|get - "a\\w"|"a\\\\w": 1\n|0|1\n|-'
	## \u and \U named a character by its code point, and one that named none
	## was E023. 2.x kept the pair as written, so migrate needed to be told
	## which rules wrote the file. Since 2026100207032800 a backslash is text,
	## the code point escape is U+XXXX between two marks, and the two rule sets
	## read the pair alike. Canonical output writes an invisible character as
	## a code point escape.
	## Raw UTF-8 bytes rather than \u in the printf text: msys bash leaves a \u
	## as written under the windows runner's locale.
	#'dd5qd|escape-unicode-read|get - a|a: "caf\\u00E9 \\U0001F600"\n|0|caf\xc3\xa9 \xf0\x9f\x98\x80\n|-'
	#'dd5qe|escape-unicode-bad|check -|a: "\\uD800"\n|6|line 1: Error: E023\nfailed: 1 diagnostic(s), 1 error(s)\n|E023 bad escape .\\u. in double quotes'
	'dd5qc|escape-unicode-fmt|fmt -|a: x\xe2\x80\x8by\n|0|a: "x\xe2\x97\x89U+200B\xe2\x97\x89y"\n## SHCL format 3.0\n|-'
	#'dd5qf|escape-unicode-name|paths -|"a\\u202Eb": 1\n|0|"a\\u202Eb"\n|-'
	#'dd5qg|escape-unicode-migrate-refused|migrate -|q: "\\u0041"\n|7|q: "\\u0041"\n|doesn.t say which it was written for'
	#'dd5qh|escape-unicode-migrate-2x|migrate --from=2.0 -|q: "\\u0041"\n|0|q: "\\\\u0041"\n##    Format   3\n##    Migrated from SHCL 2.x.\n|-'
	'ddheh|escape-mark-code-read|get - a|a: "caf\xe2\x97\x89U+00E9\xe2\x97\x89 \xe2\x97\x89u+1f600\xe2\x97\x89"\n|0|caf\xc3\xa9 \xf0\x9f\x98\x80\n|-'
	'ddhej|escape-mark-surrogate|check -|a: "\xe2\x97\x89U+D800\xe2\x97\x89"\n|6|line 1: Error: E023\nfailed: 1 diagnostic(s), 1 error(s)\n|E023 escape .* names no Unicode character'
	'ddhek|escape-mark-code-name|paths -|"a\xe2\x97\x89U+202E\xe2\x97\x89b": 1\n|0|"a\xe2\x97\x89U+202E\xe2\x97\x89b"\n|-'
	'ddhem|backslash-u-migrate|migrate -|q: "\\u0041"\n|0|q: "\\u0041"\n##    Format   3.0\n|-'
	## Every default-ignorable character is escaped, by its code point with at
	## least four digits. A variation selector after a visible character
	## stays, and so do a subdivision flag's tags.
	'dd8ek|escape-ignorable-fmt|fmt -|a: soft\xc2\xadhyphen\n|0|a: "soft\xe2\x97\x89U+00AD\xe2\x97\x89hyphen"\n## SHCL format 3.0\n|-'
	'dd8em|escape-tags-fmt|fmt -|a: ok\xf3\xa0\x81\xa8\xf3\xa0\x81\xa9\n|0|a: "ok\xe2\x97\x89U+E0068\xe2\x97\x89\xe2\x97\x89U+E0069\xe2\x97\x89"\n## SHCL format 3.0\n|-'
	'dd8en|escape-tags-set|set -|string\ta\tok\xf3\xa0\x81\xa8\xf3\xa0\x81\xa9\n|0|a: "ok\xe2\x97\x89U+E0068\xe2\x97\x89\xe2\x97\x89U+E0069\xe2\x97\x89"\n## SHCL format 3.0\n|-'
	'dd8ep|escape-flag-kept|fmt -|a: \xf0\x9f\x8f\xb4\xf3\xa0\x81\xa7\xf3\xa0\x81\xa2\xf3\xa0\x81\xa5\xf3\xa0\x81\xae\xf3\xa0\x81\xa7\xf3\xa0\x81\xbf\n|0|a: \xf0\x9f\x8f\xb4\xf3\xa0\x81\xa7\xf3\xa0\x81\xa2\xf3\xa0\x81\xa5\xf3\xa0\x81\xae\xf3\xa0\x81\xa7\xf3\xa0\x81\xbf\n## SHCL format 3.0\n|-'
	'dd8eq|escape-selector-kept|fmt -|a: \xe2\x9d\xa4\xef\xb8\x8f\n|0|a: \xe2\x9d\xa4\xef\xb8\x8f\n## SHCL format 3.0\n|-'
	'dd8er|escape-selector-run|fmt -|a: x\xef\xb8\x8f\xef\xb8\x8f\n|0|a: "x\xef\xb8\x8f\xe2\x97\x89U+FE0F\xe2\x97\x89"\n## SHCL format 3.0\n|-'
	## A path in double quotes with a \t or \n escape was a hint, H004, and
	## reads, loads strict and saves as written. It is E024 now
	## (2026100115323227), so these three no longer hold.
	#'dd5ep|path-hint-read|get - a|a: "C:\\temp"\n|0|C:\temp\n|H004 value looks like a Windows path'
	#'dd5eq|path-hint-strict|check --strictness=strict -|a: "C:\\temp"\n|0|line 1: Hint: H004\nok (1 diagnostic(s))\n|-'
	#'dd5er|path-hint-set|set - --set b=1|a: "C:\\temp"\n|0|a: "C:\\temp"\n\nb: 1\n|-'
	## It was refused like E023: kept as written, read as nothing, and the
	## lines under it still load. A tab or line break a setter wrote into such
	## a value went out as a \u escape, and SetLiteral text holding one was
	## refused. E024 is retired since 2026100207032800: the path is text, and
	## a tab goes out as the TAB escape.
	#'ddcej|path-escape-read|get - a|a: "C:\\temp"\n|3|\n|E024 value starts like a Windows path'
	#'ddcek|path-escape-strict|check -|a: "C:\\temp"\n|6|line 1: Error: E024\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	'ddcee|path-escape-block|get - a.b|a: "C:\\temp"\n\tb: 1\n|0|1\n|-'
	#'ddcem|path-escape-set|set -|string\ta\tC:\\temp\n|0|a: "C:\\u0009emp"\n|-'
	#'ddcen|path-escape-literal|set %F2%|literal\tx\t"C:\\temp"\n|1||^op line 1: cannot write x'
	#'ddcep|path-escape-migrate-lost|migrate -|q: "\\\\\\\\srv\\new"\n|7|-|line break in a Windows path'
	#'dd5dw|escape-unknown-migrate|migrate -|q: "C:\\work"\n|0|q: "C:\\\\work"\n##    Format   3\n##    Migrated from SHCL 2.x.\n|-'
	'ddhen|path-text-read|get - a|a: "C:\\temp"\n|0|C:\\temp\n|-'
	## The ops script kept 2.x's \n, \t and \\ in a string value until
	## 2026100717500002, so a Windows path lost its \t there alone. Op values
	## read the file's escape names now, and a backslash is text.
	#'ddhev|path-tab-set|set -|string\ta\tC:\\temp\n|0|a: "C:\xe2\x97\x89TAB\xe2\x97\x89emp"\n|-'
	'ddhep|path-text-literal|set -|literal\tx\t"C:\\temp"\n|0|x: "C:\\temp"\n## SHCL format 3.0\n|-'
	'ddheq|backslash-migrate-same|migrate -|q: "C:\\work"\n|0|q: "C:\\work"\n##    Format   3.0\n|-'
	## 2026101911300000: a backslash pair 2.x resolved, in a file that doesn't
	## say it is 2.x, is left and asked about.
	'de60r|backslash-migrate-ambiguous|migrate -|q: "C:\\\\work"\n|7|q: "C:\\\\work"\n|doesn.t say which it was written for'
	## 2026102016593100: a value ending in a backslash is written as \" before
	## the closing quote. The backslash is text, so it reads back as written.
	'de79q|backslash-before-quote-migrate|migrate --from=2.0 -|a: x\\ty\\\\z\\q\\\n|0|a: "x\xe2\x97\x89TAB\xe2\x97\x89y\\z\\q\\"\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	'de79r|backslash-before-quote-read|get - a|a: "C:\\temp\\"\n|0|C:\\temp\\\n|-'
	'de79s|backslash-before-quote-fmt|fmt -|a: "C:\\temp\\"\n|0|a: "C:\\temp\\"\n## SHCL format 3.0\n|-'
	## 2026100717500002: an op value reads the file's escape names, a tab or a
	## line break included, and a backslash pair is text, the same as in --set.
	'ddp12|ops-backslash-text|set -|string\ta\tC:\\temp\\new\n|0|a: "C:\\temp\\new"\n## SHCL format 3.0\n|-'
	'ddp13|ops-escape-names|set -|string\ta\tx\xe2\x97\x89TAB\xe2\x97\x89y\xe2\x97\x89NEWLINE\xe2\x97\x89z\n|0|a: "x\xe2\x97\x89TAB\xe2\x97\x89y\xe2\x97\x89NEWLINE\xe2\x97\x89z"\n## SHCL format 3.0\n|-'
	'ddp14|ops-raw-line-break|set -|raw\tr\tsh\techo hi\xe2\x97\x89NEWLINE\xe2\x97\x89echo bye\n|0|r:\n\t\x60\x60\x60sh\n\techo hi\n\techo bye\n\t\x60\x60\x60\n## SHCL format 3.0\n|-'
	'ddp15|ops-array-escapes|set -|string-array\ta\tC:\\new\tx\xe2\x97\x89TAB\xe2\x97\x89y\n|0|a: ["C:\\new", "x\xe2\x97\x89TAB\xe2\x97\x89y"]\n## SHCL format 3.0\n|-'
	'ddp16|ops-comment-escape|set -|comment\ta\tC:\\new \xe2\x97\x89ESCAPE_CHAR\xe2\x97\x89\nstring\ta\tv\n|0|# C:\\new \xe2\x97\x89\na: v\n## SHCL format 3.0\n|-'
	'ddp1a|ops-default-escape|set -|string-default\ta\tx\xe2\x97\x89TAB\xe2\x97\x89\n|0|a: "x\xe2\x97\x89TAB\xe2\x97\x89"\n## SHCL format 3.0\n|-'
	## The value is read in quotes, so a quote in it stays text whichever kind.
	'ddp19|ops-escape-quotes|set -|string\ta\tsay "hi" it\x27s\xe2\x97\x89TAB\xe2\x97\x89ok\nstring\tb\tsay "hi"\xe2\x97\x89TAB\xe2\x97\x89\n|0|a: "say \xe2\x97\x89DOUBLE_QUOTE\xe2\x97\x89hi\xe2\x97\x89DOUBLE_QUOTE\xe2\x97\x89 it\x27s\xe2\x97\x89TAB\xe2\x97\x89ok"\n\nb: \x27say "hi"\xe2\x97\x89TAB\xe2\x97\x89\x27\n## SHCL format 3.0\n|-'
	'ddp17|ops-escape-unknown|set -|string\ta\tx\xe2\x97\x89NOPE\xe2\x97\x89\n|1||^op line 1: cannot write a: .*NOPE'
	## 2026100307163914: a field line kept for its value alone reads NotFound with
	## nothing under it and Empty once a line under it loads, and explain says so.
	'ddghs|kept-value-e019-empty|get - a|a: [1\n\tb: 1\n|2|\n|E019'
	'ddght|kept-value-e023-empty|get - a|a: "x\xe2\x97\x89Q\xe2\x97\x89"\n\tb: 1\n|2|\n|E023'
	## E024 is retired; a bare value with a space is the common case now.
	#ddgj5|kept-value-e024-empty|get - a|a: "C:\\temp"\n\tb: 1\n|2|\n|E024'
	## A bare value may hold spaces since 20261006, so this line binds now.
	#ddhew|kept-value-e025-empty|get - a|a: My App\n\tb: 1\n|2|\n|E025'
	'ddjyb|kept-value-e025-colon-empty|get - a|a: host: a.com port: 80\n\tb: 1\n|2|\n|E025'
	'ddghr|explain-e019-read|explain E019|-|0|\nE019  error       a bracket array that isn\x27t well formed\n  An array is one line, ports: [80, 443], and [] is the empty array. Text\n  after the closing \x27]\x27, a bare \x27[\x27 or \x27]\x27 inside, an empty element, or no\n  closing \x27]\x27 on the line is malformed. Quote the value if it\x27s text, as in\n  log: "[INFO] started". A list item that is an array is E019 too, since\n  arrays don\x27t nest. The line is kept verbatim. It binds nothing, and\n  nothing counts as lost. The lines under it still load, under the field\n  with no value, so a read on the field is Empty when one of them loads and\n  NotFound when none does.\n\n|-'
	'ddhp6|explain-e013|explain E013|-|0|\nE013  error       a line starting with \x27*\x27, the old list item marker\n  A list item is written \x27- value\x27 now. The line is kept as written and\n  binds nothing, and the other items still load. What\x27s written under it\n  goes with it.\n\n|-'
	'ddhp7|explain-e026|explain E026|-|0|\nE026  error       a bare comma with a space or the end after it\n  ports: 80, 443 is an error. Write the array in brackets, ports: [80, 443],\n  or quote text that has a comma. A comma with text right after it is text,\n  so opts: rw,noatime is one string. The line is kept verbatim and binds\n  nothing. The lines under it still load, under the field with no value. A\n  list item with a bare comma, such as - a, b, is kept the same way, and the\n  other items still load.\n\n|-'
	'ddhws|explain-e028|explain E028|-|0|\nE028  error       an array on a field with lines under it\n  A field with fields under it takes one plain value or none, so\n  route: [GET, POST] with lines under it is an error. Give the field one\n  value, and put the list in a field under it, such as methods: [GET, POST].\n  The line is kept verbatim, and the lines under it load under the field\n  with no value.\n\n|-'
	'ddhwt|explain-e010-retired|explain E010|-|0|\nE010  retired     error, replaced by E026\n  Loads no longer report E010. \x27shcl explain E026\x27 has the rule now.\n\n|-'
	'depcx|explain-e008|explain E008|-|0|\nE008  error       stacked \x27- \x27 list item under a parent with field children\n  The parent already has named children, so the item is kept as written\n  and binds nothing. What\x27s written under it goes with it (E018).\n\n|-'
	'depcy|explain-e011|explain E011|-|0|\nE011  error       stacked \x27- \x27 item for a field that already has a value\n  The field\x27s value is kept. The item is kept as written and binds\n  nothing. A field is written one way or the other, not both.\n\n|-'
	'ddhp8|explain-e027|explain E027|-|0|\nE027  error       a list item like - name: or - name: value\n  A colon with a space or the end after it is how YAML starts an object in\n  a list, and SHCL writes one as an instance. A colon with text after it is\n  fine, as in - localhost:8080. Quote the item if it\x27s text, as in\n  - "name: a". The line is kept as written, and the other items still load.\n\n|-'
	'ddjys|explain-e025|explain E025|-|0|\nE025  error       a tab, a quote, a bracket, or a loose colon in bare text\n  A bare value or list item may contain spaces, which are kept as typed. A\n  tab or other whitespace, a quote, a bracket, or a colon with a space or\n  the end after it is an error. For example, host: a.com port: 80 is two\n  fields on one line. Put each field on its own line, or quote the value.\n  An apostrophe inside a word, as in O\x27Brien, is text. An array element or\n  a selector body takes no whitespace or quote, and a selector body takes\n  no colon, comma, or paren either. Whitespace at either end is trimmed\n  first. The line is kept verbatim and binds nothing. In a value, the lines\n  under it still load, under the field with no value.\n\n|-'
	## 2026-10-05: explain E023 prints the mark itself, not the text U+25C9.
	#'ddghv|explain-e023-read|explain E023|-|0|\nE023  error       a bad escape\n  An escape is a name from the escape list between two U+25C9 marks, such as\n  TAB, NEWLINE or U+200B, and a real U+25C9 is the name ESCAPE_CHAR. Anything\n  else between two marks is an error, and so is a mark with no partner. A\n  backslash is plain text. The line is kept verbatim: it binds nothing and a\n  read on it is NotFound. When only the value is wrong, the lines under it\n  still load, under the field with no value, and a read on the field is Empty\n  once one of them loads. When the name is, a raw block the line opens is kept\n  with it.\n\n|-'
	'ddj1d|explain-e023-mark|explain E023|-|0|\nE023  error       a bad escape\n  An escape is a name from the escape list between a pair of \xe2\x97\x89 marks, such\n  as \xe2\x97\x89TAB\xe2\x97\x89, \xe2\x97\x89NEWLINE\xe2\x97\x89, or \xe2\x97\x89U+200B\xe2\x97\x89, and a real \xe2\x97\x89 is written \xe2\x97\x89ESCAPE_CHAR\xe2\x97\x89.\n  Anything else between two marks is an error, and so is a mark with no\n  partner. A backslash is plain text. The line is kept verbatim. It binds\n  nothing, and a read on it is NotFound. When only the value is wrong, the\n  lines under it still load, under the field with no value, and a read on\n  the field is Empty once one of them loads. When the name is wrong, a raw\n  block the line opens is kept with it.\n\n|-'
	## E024 is retired (2026100207032800), so explain says so.
	#'ddgj4|explain-e024-read|explain E024|-|0|\nE024  error       a Windows path in double quotes with a \\t or \\n escape\n  "C:\\temp" would read as C:, a tab, then emp, which a path almost never\n  means. The line is kept verbatim like E023: it binds nothing, and the\n  lines under it still load. A read on the field is Empty when one of them\n  loads and NotFound when none does. Use single quotes or no quotes, or\n  double each backslash.\n\n|-'
	'ddher|explain-e024-retired|explain E024|-|0|\nE024  retired     error, with no replacement\n  Loads no longer report E024, and no other code took its rule.\n\n|-'
	'ddhes|explain-h003-retired|explain H003|-|0|\nH003  retired     hint, with no replacement\n  Loads no longer report H003, and no other code took its rule.\n\n|-'
	## H007 is retired since 2026120908123388: no stamp that counts names an older format.
	'dgdee|explain-h007-retired|explain H007|-|0|\nH007  retired     hint, with no replacement\n  Loads no longer report H007, and no other code took its rule.\n\n|-'
	## 20260909 item 4: a 3.0 file writes a backslash value the same way a 2.x
	## one does, so migrating on a guess changed a correct file at exit 0. The
	## file has to say which rules wrote it, or the caller has to.
	## Durations and sizes print whole milliseconds and bytes. --unit gives a bare
	## number its unit, --decimal makes KB to TB powers of 1000, and each is
	## refused where it cannot mean anything.
	'dd5s9|duration-read|get --duration - t|t: "1h 30m"\n|0|5400000\n|-'
	'dd5sa|duration-name-unit|get --duration - wait-ms|wait-ms: 250\n|0|250\n|-'
	'dd5sb|duration-bare|get --duration - t|t: 90\n|4||not a valid duration'
	'dd5sc|duration-unit|get --duration --unit=s - t|t: 90\n|0|90000\n|-'
	'dd5sd|size-decimal|get --size --decimal - c|c: 2MB\n|0|2000000\n|-'
	'dd5se|size-unit-space|get --size --unit KiB - c|c: 64\n|0|65536\n|-'
	'dd5sf|unit-needs-type|get --unit=s - t|t: 1\n|1||^--unit needs --duration or --size'
	'dd5sg|decimal-needs-size|get --duration --decimal - t|t: 1s\n|1||^--decimal needs --size'
	'dd5sh|unit-bad|get --size --unit=Mb - c|c: 1\n|1||^bad --unit value for --size: Mb'
	'dd5sj|unit-clash|get --duration --unit=s --unit=m - t|t: 1\n|1||^--unit=s cannot be combined with --unit=m'
	'dd5sk|duration-no-array|get --duration --array - t|t: 1s\n|1||^--duration has no --array form'
	'dd5sm|unit-hint|check -|t-ms: 5s\n|0|line 1: Hint: H005\nok (1 diagnostic(s))\n|H005 value is in s but the name says ms'
	## 2026100717500017: a Format line naming another major than this one gets
	## a hint, H006 newer and H007 older, on every loading command. A hint
	## changes no outcome, so Strict still passes. A line whose number does
	## not read gets none (2026100912352401 gives it a status instead).
	"ddqhe|stamp-newer-hint|check -|a: 1\n##    Format   4\n|0|line 2: Hint: H006\nok (1 diagnostic(s))\n|=line 2: Hint: H006 the file names format 4, newer than this reader's format 3.0, so some lines may read differently than written\n(run 'shcl explain CODE' for the rule behind a code)\n"
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'ddqhf|stamp-older-hint|get - p|p: a,b\n##    Format   2\n|0|a,b\n|^line 2: Hint: H007 .*; shcl upgrade --from=FORMAT rewrites it$'
	## 2026120908123388: only a stamp shcl wrote counts, so a Format line naming an older format is ignored, with no hint.
	'dgded|stamp-older-ignored|check -|p: a,b\n##    Format   2\n|0|ok (0 diagnostic(s))\n|-'
	## 2026100717500017: with --from=2.0, a file whose only change is its stamp
	## gets this format on that line, so H007's advice does something. Without
	## it nothing changes. 2026100916475300: migrate writes its stamp there too.
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'ddqrv|upgrade-restamp|upgrade --from=2.0 -|p: 1\n##    Format   2\n|0|p: 1\n##    Format   3.0\n|!nothing to upgrade'
	'ddqrw|upgrade-restamp-unsaid|upgrade -|p: 1\n##    Format   2\n|0|p: 1\n##    Format   2\n|nothing to upgrade'
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'ddqrt|migrate-restamp|migrate -|port: 80\n##    Format   2\n|0|port: 80\n##    Format   3.0\n|-'
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'ddqrz|migrate-restamp-changed|migrate -|x: a,b\n##    Format   2\ny: 1\n|0|x: [a, b]\n##    Format   3.0\ny: 1\n##    Migrated from SHCL 2.x.\n|-'
	## 2026101407100010: a file naming this format is taken as 2.x only by an
	## upgrade told --from=2.0, and only when it loads with an error. migrate
	## leaves it, since its text can keep such a line and a second run would
	## convert it again. 2026111912330681: upgrade reads beta1's `Format 3` by
	## the mtime and the tells, as the load does, so the comma list, a tell of
	## 3.0-a37 and older, makes it over without --from=2.0.
	'ddy87|upgrade-beta-unsaid|upgrade -|tags: a, b\n##    Format   3\n|0|tags: [a, b]\n\n##\n## This config file format is SHCL.\n## "Simple Hierarchical Config Language"\n##    Format   3.0\n##    Home     https://github.com/yottacore/shcl\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##    Legal    SHCL is Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]. License: MIT. No warranty.\n##\n|E026'
	'ddy88|migrate-beta-left|migrate --from=2.0 -|tags: a, b\n##    Format   3\n|0|tags: a, b\n##    Format   3\n|nothing to migrate'
	## 2026101419280005: a file upgrade leaves alone was still loaded, so its
	## diagnostics are printed once, with or without --from=2.0, and for a file
	## naming a newer format.
	'ddzwd|upgrade-left-diags|upgrade -|a: 1\nb 2\n##    Format   3\n|0|a: 1\nb 2\n##    Format   3\n|=line 2: Error: E014 malformed line skipped: unexpected character after the path, at column 3\n-: nothing to upgrade, left as is\n'
	## Wrong since 2026101515372401: with --from=2.0 a fresh text that keeps an
	## error is refused at 7, not left at 0. de031 has the new rule. Don't
	## uncomment.
	# 'ddzwf|upgrade-left-diags-from-2x|upgrade --from=2.0 -|a: 1\nb 2\n##    Format   3\n|0|a: 1\nb 2\n##    Format   3\n|=line 2: Error: E014 malformed line skipped: unexpected character after the path, at column 3\n-: nothing to upgrade, left as is\n'
	'de031|upgrade-left-diags-from-2x|upgrade --from=2.0 -|a: 1\nb 2\n##    Format   3\n|7||=line 2: Error: E014 malformed line skipped: unexpected character after the path, at column 3\n-: line(s) 2 would still have an error once converted from 2.x; nothing written\n'
	## 2026101515372401: --from=2.0 converts a file with no Format line only
	## when the fresh text loads clean, as for a beta file, so a later run
	## never reads its own output by 2.x rules.
	'de02y|upgrade-from-2x-left|upgrade --from=2.0 -|a: 1\nb 2\n|7||=line 2: Error: E014 malformed line skipped: unexpected character after the path, at column 3\n-: line(s) 2 would still have an error once converted from 2.x; nothing written\n'
	'ddzwe|upgrade-newer-diags|upgrade -|a: 1\n##    Format   4\n|0|a: 1\n##    Format   4\n|=line 2: Hint: H006 the file names format 4, newer than this reader\x27s format 3.0, so some lines may read differently than written\n-: nothing to upgrade, left as is\n'
	## 2026101514324701: a refused line led by a tilde or backtick still takes
	## its raw block, so the Format and Schema reads find the lines after the
	## block, and none inside it. The block's closing fence opened one that ran
	## to the end, and upgrade --write made a backup every run.
	'de02p|upgrade-odd-name-block|upgrade -|~x: \x60\x60\x60\n\tbody\n\t\x60\x60\x60\n##    Format   3\n|0|~x: \x60\x60\x60\n\tbody\n\t\x60\x60\x60\n##    Format   3\n|=line 1: Error: E014 field name needs quotes; a bare name is a letter, then letters, digits, \x27-\x27, and \x27_\x27\n-: nothing to upgrade, left as is\n'
	'de02q|check-odd-name-newer|check -|~x: \x60\x60\x60\n\tbody\n\t\x60\x60\x60\n##    Format   4\n|6|line 1: Error: E014\nline 4: Hint: H006\nfailed: 2 diagnostic(s), 1 error(s)\n|-'
	'de02r|check-backtick-schema-body|check -|\x60y: \x60\x60\x60\n\t##    Schema   mark.shcl\n\t\x60\x60\x60\n|6|line 1: Error: E014\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	## 2026101514324705: a Format number too big for 32 bits names a newer
	## format, not this one, so --from=2.0 doesn't take it for a beta file.
	## Wrong since JC's signoff on 2026-10-16: the hint quotes the digits as
	## written, not the 32-bit cap the read gives. de0zj has the new text.
	## Don't uncomment.
	# 'de035|upgrade-format-overflow|upgrade --from=2.0 -|##    Format   99999999999\nname: x\nrange: 0, 100\n|0|##    Format   99999999999\nname: x\nrange: 0, 100\n|^line 1: Hint: H006 the file names format 4294967295, newer'
	'de0zj|upgrade-format-overflow|upgrade --from=2.0 -|##    Format   99999999999\nname: x\nrange: 0, 100\n|0|##    Format   99999999999\nname: x\nrange: 0, 100\n|^line 1: Hint: H006 the file names format 99999999999, newer'
	## H006 and H007 quote the number as written, leading zeros too, and cut a
	## long one the way any value in a message is cut.
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'de0zk|stamp-hint-leading-zeros|check -|a: 1\n##    Format   0002\n|0|line 2: Hint: H007\nok (1 diagnostic(s))\n|^line 2: Hint: H007 the file names format 0002, older'
	"de0zm|stamp-hint-long-number|check -|##    Format   1$(printf '%0200d' 0)\n|0|line 1: Hint: H006\nok (1 diagnostic(s))\n|^line 1: Hint: H006 the file names format 10{99}[.]{3}0{100} [(]201 chars[)], newer"
	'ddqhg|stamp-garbled-quiet|check -|a: 1\n##    Format   3x\n|0|ok (0 diagnostic(s))\n|-'
	'ddqhh|stamp-hint-strict-passes|check --strictness=strict -|a: 1\n##    Format   4\n|0|line 2: Hint: H006\nok (1 diagnostic(s))\n|-'
	"ddqhj|explain-h006|explain H006|-|0|\nH006  hint        the file names a newer format than this reader\n  The info block's Format line names a format past the one this shcl reads,\n  so the file may use rules it doesn't know, and a line can read\n  differently than its author meant. The load goes on as usual, but a save\n  is refused, since it would write each line by these rules. A shcl made\n  for that format reads it as written.\n\n|-"
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# "ddqhk|explain-h007|explain H007|-|0|\nH007  hint        the file names an older format than this reader\n  The info block's Format line names a format before the one this shcl\n  reads, and some lines read differently now. For example, p: a,b was an\n  array in 2.x and is one string here.\n  'shcl upgrade FILE --from=FORMAT --write', with the format the Format line\n  names, rewrites the file for these rules and saves the original beside\n  it. A file with nothing else to change gets this format on its Format\n  line.\n\n|-"
	## 2026102910482344: a file naming a newer format reads as usual, and
	## nothing writes it back. --write and set's print refuse at 7, --lossy
	## or not, and fmt --check says so. fmt still prints. A newer layer under
	## FILE refuses the print too, since the merge holds its lines.
	'dekvz|set-write-newer-refused|set --write %NWW% --set=a=2|-|7|-|refusing to rewrite: the document has lines from a newer format|a: 1\n\n##    Format   4\n'
	'dekw0|fmt-write-newer-refused|fmt --write %NWW%|-|7|-|refusing to rewrite: the document has lines from a newer format|a: 1\n\n##    Format   4\n'
	'dekw5|set-write-newer-lossy-refused|set --write --lossy %NWW% --set=a=2|-|7|-|refusing to rewrite|a: 1\n\n##    Format   4\n'
	'dekw4|set-print-newer-layer-refused|set --set=q=1 --layer=%NW% %F%|-|7||refusing to print: the document has lines from a newer format'
	'dekw1|set-print-newer-refused|set --set=a=2 -|a: 1\n##    Format   4\n|7||refusing to print: the document has lines from a newer format'
	'dekw2|fmt-check-newer-refused|fmt --check -|a: 1\n##    Format   4\n|7||fmt --write would refuse: the document has lines from a newer format'
	'dekw3|fmt-print-newer|fmt -|a: 1\n##    Format   4\n|0|a: 1\n##    Format   4\n|!refus'
	## 2026110312163203: the highest Format line decides, so a newer one
	## after a current one still makes the file newer.
	'detr1|check-newer-after-current|check -|##    Format   3\np: x\n##    Format   4\n|0|line 3: Hint: H006\nok (1 diagnostic(s))\n|-'
	'detr2|set-print-newer-after-current|set --set=p=y -|##    Format   3\np: x\n##    Format   4\n|7||refusing to print: the document has lines from a newer format'
	'detr3|fmt-check-newer-after-current|fmt --check -|##    Format   3\np: x\n##    Format   4\n|7||fmt --write would refuse: the document has lines from a newer format'
	'detr4|upgrade-newer-after-current|upgrade --from=2.0 -|##    Format   3\np: a, b\n##    Format   4\n|0|##    Format   3\np: a, b\n##    Format   4\n|^line 3: Hint: H006 the file names format 4, newer'
	## 2026111702033137: a newer minor of this major is a newer format: the
	## load hints H006, and every write and print that would save refuses.
	"dfe2v|check-newer-minor|check -|a: 1\n## SHCL format 3.1\n|0|line 2: Hint: H006\nok (1 diagnostic(s))\n|=line 2: Hint: H006 the file names format 3.1, newer than this reader's format 3.0, so some lines may read differently than written\n(run 'shcl explain CODE' for the rule behind a code)\n"
	'dfe2w|set-print-newer-minor|set --set=a=2 -|a: 1\n## SHCL format 3.1\n|7||refusing to print: the document has lines from a newer format'
	'dfe2x|fmt-check-newer-minor|fmt --check -|a: 1\n##    Format   3.1\n|7||fmt --write would refuse: the document has lines from a newer format'
	'dfe2y|upgrade-newer-minor|upgrade --from=2.0 -|p: a, b\n## SHCL format 3.1\n|0|p: a, b\n## SHCL format 3.1\n|^line 2: Hint: H006 the file names format 3.1, newer'
	## 2026102307035776: a '#' against text opens a comment as any other does,
	## and the load hints H008 so the cut is not silent. A blank before it gets
	## none, and Strict still passes. The prose is the same in all four.
	"deawt|glued-hash-hint|check -|url: http://h/#frag\ncolor: #fff\nport: 80   # main\n|0|line 1: Hint: H008\nline 2: Hint: H008\nok (2 diagnostic(s))\n|=line 1: Hint: H008 a '#' against text opens a comment; quote the value if the '#' is part of it\nline 2: Hint: H008 a '#' against text opens a comment; quote the value if the '#' is part of it\n(run 'shcl explain CODE' for the rule behind a code)\n"
	'deaww|glued-hash-strict-passes|check --strictness=strict -|tags:\n\t- c#\n|0|line 2: Hint: H008\nok (1 diagnostic(s))\n|-'
	"deawv|explain-h008|explain H008|-|0|\nH008  hint        a '#' against text opens a comment\n  A '#' outside quotes opens a comment wherever it sits, so\n  url: http://h/#frag reads http://h/, color: #fff reads nothing, and\n  lang: c# reads c. Quote the value to keep the '#', as in color: \"#fff\".\n  The hint comes when text sits right before the '#' in a bare value, an\n  array element, a selector body, or a fence label, or right after it where\n  that piece is empty. A blank before it, as in port: 80  # main, makes a\n  plain comment. A fence label can't contain a '#'.\n\n|-"
	## 20260928 idea 4: a hint found after the parse's pass, here a late fold,
	## was listed after every other diagnostic. The prose is the same in all
	## four, so stderr is pinned whole.
	"dd9p5|diag-line-order|check -|a: [1, 2]\nb: 0\na:\n\t- 1\n\t- 2\nc: [x\n|6|line 3: Hint: H002\nline 6: Error: E019\nfailed: 2 diagnostic(s), 1 error(s)\n|=line 3: Hint: H002 merged with 'a' at line 1, since lines with the same name and value combine\nline 6: Error: E019 malformed array, no closing ']' on the line; quote the value if it is text\n(run 'shcl explain CODE' for the rule behind a code)\n"
	## A Schema line names the schema check uses when --schema is not given,
	## read from the config file's directory. A URL is left to editors.
	'dd5qs|schema-line-check|check %SP%|-|6|line 2: Error: V003\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	'dd5qt|schema-line-url|check %SPU%|-|0|ok (0 diagnostic(s))\n|doesn.t fetch'
	'dd5qv|schema-line-gone|check %SPG%|-|8||gone\.schema\.shcl'
	'dd5qw|schema-line-overridden|check --schema=%SPS% %SPU%|-|6|line 2: Error: V003\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	## An indented line counts, or fmt would turn the check off. Only a regular
	## file is read, and a backslash in the file name is part of the name.
	'dd83k|schema-line-indented|check %SPI%|-|6|line 4: Error: V003\nline 1: Error: V001\nfailed: 2 diagnostic(s), 2 error(s)\n|-'
	'dd83m|schema-line-device|check %SPZ%|-|8||not a regular file'
	'dd83n|schema-line-fifo|check %SPF%|-|8||not a regular file'
	'dd83p|schema-line-nul|check %SPN%|-|8||-'
	'dd83q|schema-line-backslash-name|check %SPB%|-|6|line 2: Error: V003\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	'dd83s|schema-line-share|check %SPW%|-|8||network or device path'
	## 20260930 item 3: a regular file can still read without end.
	'ddc52|schema-line-pagemap|check %SPM%|@memcap|8||too large for a schema'
	'ddc53|schema-line-at-cap|check %SPC%|-|6|line 2: Error: V003\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	'ddc54|schema-line-over-cap|check %SPO%|-|8||too large for a schema'
	## 20261003 item 3: the walk read raw blocks the 2.x way.
	'ddf42|schema-line-raw-after-backslash|check %SPR%|-|6|line 5: Error: V003\nline 1: Error: V001\nfailed: 2 diagnostic(s), 2 error(s)\n|-'
	## 2026-10-05: migrate leaves a 2.x backslash as written, and it reads as
	## text under these rules, so this file reads one way and nothing is left
	## to refuse over.
	## Back since 2026101911300000: migrate writes the text 2.x read, so the
	## file reads two ways again.
	'dcq6h|migrate-ambiguous-refused|migrate %BS%|-|7|-|doesn.t say which it was written for'
	"dcq6j|migrate-ambiguous-kept|migrate %BS%|-|7|p: 'C:\\\\temp'\n|-"
	'dcq6k|migrate-ambiguous-write-refused|migrate --write %BS%|-|7|-|refusing to rewrite'
	## Wrong since 2026101911300000, as above. Don't uncomment.
	#'ddj1m|migrate-backslash-as-text|migrate %BS%|-|0|p: \x27C:\\temp\x27\n##    Format   3\n|!.'
	#'ddj1n|migrate-backslash-write|migrate --write %BS%|-|0|-|migrated, 0 line\(s\) rewritten'
	#'ddj1p|migrate-backslash-pairs|migrate -|a: "C:\\\\work"\nb: "say \\"hi\\""\nc: C:\\new\n|0|a: "C:\\\\work"\nb: \x27say \\"hi\\"\x27\nc: C:\\new\n##    Format   3\n##    Migrated from SHCL 2.x.\n|-'
	'de60q|migrate-backslash-pairs-2x|migrate --from=2.0 -|a: "C:\\\\work"\nb: "say \\"hi\\""\nc: C:\\new\n|0|a: "C:\\work"\nb: \x27say "hi"\x27\nc: "C:\xe2\x97\x89NEWLINE\xe2\x97\x89ew"\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	## 2026101911300000: the two lines of the report, as 2.x read them, and the
	## same file refused without --from=2.0, since it could be a 3.0 one.
	'de60n|migrate-2x-read|migrate --from=2.0 -|p: "C:\\\\new"\nt: C:\\temp\nq: a, b\n|0|p: "C:\\new"\nt: "C:\xe2\x97\x89TAB\xe2\x97\x89emp"\nq: [a, b]\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	'de60p|upgrade-2x-read-ambiguous|upgrade %U2R%|-|7||2 value\(s\) read one way under 2\.x'
	## A quoted name with a backslash pair read as typed under 1.2 and resolved
	## under 2.0, so where the file doesn't say which, it is kept and counted
	## lost, and the rest still converts. --from=2.0 reads it as 2.0 did
	## (2026111919213927).
	'de60s|migrate-lost-quoted-name|migrate --from=2.0 -|"n\\ty": 1\nt: C:\\temp\n|0|"n\xe2\x97\x89TAB\xe2\x97\x89y": 1\nt: "C:\xe2\x97\x89TAB\xe2\x97\x89emp"\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|!bound a value under 2\.x'
	'de60t|migrate-lost-quoted-name-lossy|migrate --from=2.0 --lossy -|"n\\ty": 1\n|0|"n\xe2\x97\x89TAB\xe2\x97\x89y": 1\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|!bound a value under 2\.x'
	'dfhk1|migrate-lost-quoted-name-unsaid|migrate -|"n\\ty": 1\n|7|"n\\ty": 1\n##    Format   3.0\n|1 line\(s\) bound a value under 2\.x.*quoted name'
	'dfhk2|migrate-lost-quoted-name-unsaid-lossy|migrate --lossy -|"n\\ty": 1\n|0|"n\\ty": 1\n##    Format   3.0\n|bound a value under 2\.x'
	## 2026111919213947: --from=FORMAT takes a name from the format list or a
	## major alone, in either spelling, and anything else is a usage error.
	## --from=2.0 is gone. A pin's rewrite gets the Format line and no 2.x note.
	'dfhkt|migrate-from-unknown|migrate --from=1.2 -|p: 1\n|1||^bad --from value \(no format has that name\): 1\.2 \(see --help\)$'
	'dfhkv|upgrade-from-empty|upgrade --from= -|p: 1\n|1||^bad --from value \(no format has that name\):  \(see --help\)$'
	'dfhkw|migrate-from-clash|migrate --from=2.0 --from=1.1 -|p: 1\n|1||--from=2\.0 cannot be combined with --from=1\.1'
	'dfhkx|get-from-refused|get --from=2.0 - p|p: 1\n|1||^option --from not valid for get'
	'dfhky|migrate-from-2x-gone|migrate --from-2x -|p: 1\n|1||^unknown option: --from-2x'
	'dfhkz|migrate-from-major|migrate --from 2 -|x: a,b\n|0|x: [a, b]\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	'dfhm0|migrate-from-pin|migrate --from=3.0-a37 -|x: "a\\tb"\n|0|x: "a\xe2\x97\x89TAB\xe2\x97\x89b"\n##    Format   3.0\n|-'
	## 2026112108444472: beta1's H007 hint names --from-2x, so the refusal says
	## what took its place. 2026111920301167: a file with no stamp is current
	## under a --from whose steps rewrite nothing, and that's what's said.
	'dfkvt|migrate-from-2x-pointer|migrate --from-2x -|p: 1\n|1||^unknown option: --from-2x; it.s .--from=2\.0. now \(see --help\)$'
	'dfkvv|upgrade-from-2x-pointer|upgrade --from-2x -|p: 1\n|1||^unknown option: --from-2x; it.s .--from=2\.0. now \(see --help\)$'
	'dfkvw|migrate-from-same-format|migrate --from=3.0 -|x: "a\\tb"\n|0|x: "a\\tb"\n|^-: nothing to migrate: --from=3\.0 reads the same as the current format$'
	'dfkvx|migrate-from-pin-stamped|migrate --from=3.0-a37 -|x: 1\n##    Format   3.0\n|0|x: 1\n##    Format   3.0\n|^-: nothing to migrate: the file already names its format$'
	## 2026120414400080: a stamp naming a newer format leaves the file as it is whatever --from names, a pin's included.
	'dg6kp|migrate-from-pin-newer|migrate --from=3.0-1f8 -|x: a, b\nt: "a\\tb"\n## SHCL format 4.0\n|0|x: a, b\nt: "a\\tb"\n## SHCL format 4.0\n|^-: nothing to migrate: the file already names its format$'
	'dg6kq|migrate-from-pin-newer-minor|migrate --from=3.0-a37 -|## SHCL format 3.1\nx: a,b\n|0|## SHCL format 3.1\nx: a,b\n|^-: nothing to migrate: the file already names its format$'
	## 2026120517484212: a stamp naming 3.0 whole settles the format below beta1's Format 3 line too, so the upgrade leaves the file.
	'dgab5|upgrade-whole-stamp-below-format-3|upgrade -|t: "a\\tb"\n##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n##\n## SHCL format 3.0\n|0|t: "a\\tb"\n##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n##\n## SHCL format 3.0\n|^-: nothing to upgrade, left as is$'
	## 2026120716044615: a `03.0` stamp above `3.0` ranks as a major alone, so the `3.0` line decides and the upgrade leaves the file.
	'dgay6|upgrade-whole-stamp-below-odd-spelling|upgrade -|t: "a\\tb"\n##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n##\n## SHCL format 03.0\n## SHCL format 3.0\n|0|t: "a\\tb"\n##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n##\n## SHCL format 03.0\n## SHCL format 3.0\n|^-: nothing to upgrade, left as is$'
	## The 2.x tab went in as it was, since "C:\temp" was E024 (2026100115323227).
	## It is the TAB escape since 2026100207032800.
	#'dcq6r|migrate-from-2x|migrate --from=2.0 %BS%|-|0|p: "C:\\temp"\n##    Format   3\n##    Migrated from SHCL 2.x.\n|-'
	## 2026-10-05: the backslash stays, and reads as text.
	## Back since 2026101911300000: the tab 2.x read is written.
	'ddcef|migrate-from-2x-tab|migrate --from=2.0 %BS%|-|0|p: "C:\xe2\x97\x89TAB\xe2\x97\x89emp"\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	## Wrong since 2026101911300000. Don't uncomment.
	#'ddj1q|migrate-from-2x-backslash|migrate --from=2.0 %BS%|-|0|p: \x27C:\\temp\x27\n##    Format   3\n|-'
	## A file that names its format has nothing to migrate, which is what stops
	## the second run from rewriting the first run's output.
	'dcq6m|migrate-stamped-noop|migrate %V3%|-|0|p: 1\n##    Format   3\n|nothing to migrate'
	"dd83r|migrate-indented-stamp-noop|migrate %V3I%|-|0|p: 'C:\\\\temp'\nsrv:\n\t##    Format   3\n\tx: 1\n|nothing to migrate"
	## 20260918 item 1: the version scan read raw bodies the rewrite skips.
	'dct37|migrate-format-in-raw-old|migrate %RF2%|-|7|-|doesn.t say which it was written for'
	## The value beside it is no longer read two ways (2026-10-05), so this
	## pins the scan by the stamp migrate adds; ddf43 holds the refusal.
	## Back since 2026101911300000: the value reads two ways again. The stamp
	## row below is wrong since then. Don't uncomment it.
	'dct38|migrate-format-in-raw-new|migrate %RF3%|-|7|-|doesn.t say which it was written for'
	#'ddj1r|migrate-format-in-raw-stamps|migrate %RF3%|-|0|p: \x27C:\\temp\x27\nnote:\n\t\x60\x60\x60\n##    Format   3\n\t\x60\x60\x60\n##    Format   3\n|!nothing to migrate'
	'ddf43|migrate-format-in-raw-after-backslash|migrate %RFQ%|-|7|-|doesn.t say which it was written for'
	## 20260918 item 2: C looked for the version line before taking off a BOM.
	'dct39|migrate-bom-stamped|migrate %V3B%|-|0|-|nothing to migrate'
	'dct3a|migrate-bom-stamped-from-2x|migrate --from=2.0 %V3B%|-|0|-|nothing to migrate'
	## Found by the fuzz in the 20260918 fix round: the first Format line decided,
	## so a file naming an older format was stamped again on every run.
	'dct3j|migrate-two-stamps|migrate %V03%|-|0|-|nothing to migrate'
	## 20260918b item 30: Python raised on a Format line past 4300 digits.
	'dcvdd|migrate-huge-format|migrate %FB%|-|0|-|nothing to migrate'
	## 20260909 item 10: 2.x bound the bracket array and nothing binds it now.
	## Leaving the line is the decision; exiting 0 was the defect, since a
	## scripted migration could not tell "migrated" from "gave up".
	'dcq6n|migrate-lost-binding|migrate %BA%|-|7|-|bound a value under 2.x that nothing binds now'
	'dcq6p|migrate-lost-write-refused|migrate --write %BW%|-|7|-|refusing to rewrite'
	'dcq6q|migrate-lost-write-lossy|migrate --write --lossy %BW%|-|0|-|bound a value under 2.x'
	## 2026100410055748: the count was values, so this said 3 line(s).
	## A line break in a Windows path has a spelling since 2026100207032800, so
	## only the bracket line is lost and the count can no longer tell lines
	## from values.
	#'ddg9e|migrate-lost-counts-lines|migrate --from=2.0 %MV%|-|7|-|: 2 line\(s\) bound a value under 2\.x'
	'ddhet|migrate-lost-one-line|migrate --from=2.0 %MV%|-|7|-|: 1 line\(s\) bound a value under 2\.x'
	## 2026100207032800: 2.x matched a selector with a comma against an array
	## value, and let a comma list head lines of its own. Neither has a
	## spelling now, so both are lost, not rewritten at exit 0.
	'ddk52|migrate-lost-array-selector|migrate --from=2.0 -|a[x, y].b: 1\n|7|-|: 1 line\(s\) bound a value under 2\.x'
	'ddk53|migrate-lost-list-over-lines|migrate --from=2.0 -|a: 1, 2\n\tb: 1\n|7|-|: 1 line\(s\) bound a value under 2\.x'
	## 2026100610073400: a selector goes in parens. One in brackets is E029, so
	## the line is rewritten without --from=2.0 too.
	'ddkep|migrate-selector-parens|migrate -|a[x].k: 1\nb[New York].k: 2\n|0|a(x).k: 1\nb("New York").k: 2\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	## 20260909 item 41: telling a file that needs migrating from one that does
	## not took a diff of the output, and --write said nothing either way.
	'dcqaa|migrate-check-names|migrate --check %W%|-|6||w\.shcl:1: migrate would rewrite this line'
	## 20260918b item 54: fmt --check, migrate --check's sibling.
	'dcvgm|fmt-check-noncanonical|fmt --check %NC%|-|6||noncanon\.shcl: not canonical; fmt --write would rewrite it'
	'dcvgn|fmt-check-canonical|fmt --check -|a: 1\n## SHCL format 3.0\n|0||!.'
	'dcvgp|fmt-check-write|fmt --check --write %NC%|-|1|-|--check cannot be combined with --write'
	## 2026101407100002: with a layer or an edit, fmt --check said "would
	## rewrite" every time, since the merge is never FILE. A usage error now.
	'ddycd|fmt-check-layer|fmt --check --layer=%F% %F%|-|1||=--check cannot be combined with --layer (see --help)\n'
	'ddyce|fmt-check-set|fmt --check --set=a=1 %F%|-|1||=--check cannot be combined with --set (see --help)\n'
	'ddycf|fmt-check-remove|fmt --check --remove=a %F%|-|1||=--check cannot be combined with --remove (see --help)\n'
	## 20260920 item 1: --check promised a rewrite --write then refused. The
	## sugar file's --write row two dozen lines up is the other half of the pair.
	## The sugar file loses nothing now (2026100115403384), so the pair moved
	## to a file whose load drops a line.
	#'dcwg1|fmt-check-refused|fmt --check %W%|-|7||fmt --write would refuse: it would delete 1 line'
	'ddceg|fmt-check-refused-dropped|fmt --check %KL%|-|7||fmt --write would refuse: it would delete 1 line'
	'dcwfz|migrate-check-refused|migrate --check %ML%|-|7||migrate --write would refuse: the migrated text drops 1 line'
	'dcwg0|migrate-write-refused-lost|migrate --write %ML%|-|7|-|refusing to rewrite: the migrated text drops 1 line'
	## 2026100717500003: printed, the same file exited 0. The text still
	## prints, since it keeps every line; the exit is what --write gives.
	## --lossy works without --write on migrate and set now, not on fmt.
	'ddp0y|migrate-print-refused-lost|migrate %ML%|-|7|list: ["a\\,b", c]\nwin:\n\t\tm: 4\n\tstray: 1\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|migrate --write would refuse: the migrated text drops 1 line'
	'ddp0z|migrate-print-lossy|migrate --lossy %ML%|-|0|-|!would refuse'
	'ddp10|migrate-check-lossy|migrate --check --lossy %ML%|-|6||mlost\.shcl:1: migrate would rewrite this line'
	'ddp11|fmt-lossy-without-write|fmt --lossy %F%|-|1||only meaningful with --write'
	## 20260918b item 55: a created file says so, since nothing else does.
	'dcvgq|create-says|set --write --no-banner %C% --set=a=1|-|0|-|created\.shcl: created|a: 1\n## SHCL format 3.0\n'
	## The sugar file's write goes through now (2026100115403384).
	#'dcvgw|write-existing-quiet|fmt --write %W%|-|7|-|!created'
	'ddceh|write-existing-quiet-kept|fmt --write %W%|-|0|-|!created'
	'dcqab|migrate-check-clean|migrate --check %F%|-|0||!.'
	'dcqac|migrate-check-stamped|migrate --check %V3%|-|0||nothing to migrate'
	## 2026-10-05: nothing in the backslash file is rewritten now.
	## Back since 2026101911300000: the tab 2.x read is written. The row after
	## them is wrong since then. Don't uncomment it.
	'dcqad|migrate-check-ambiguous|migrate --check %BS%|-|7||doesn.t say which it was written for'
	'dcqae|migrate-check-from-2x|migrate --check --from=2.0 %BS%|-|6||bs\.shcl:1: migrate would rewrite'
	#'ddj1s|migrate-check-backslash|migrate --check --from=2.0 %BS%|-|0||!.'
	'dcqaf|migrate-check-write|migrate --check --write %W%|-|1|-|--check cannot be combined with --write'
	'dcqag|migrate-write-says|migrate --write %W%|-|0||migrated, 1 line\(s\) rewritten'
	## The Format and Migrated lines end the way most of the file's lines do.
	'ddc5s|migrate-write-eol-crlf|migrate --write %MC%|-|0||-|base: Boston\r\n\tlat: 42\r\n##    Format   3.0\r\n##    Migrated from SHCL 2.x.\r\n'
	'ddc5t|migrate-eol-tie-lf|migrate %MT%|-|0|base: Boston\r\n\tlat: 42\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	## 20261003 item 6: an unterminated last line compared unequal to itself
	## once the stamp ended it, so --check said 6 and --write kept a copy.
	'ddg89|migrate-check-no-final-crlf|migrate --check %MN%|-|0||!.'
	'ddg8a|migrate-write-no-final-crlf|migrate --write %MNW%|-|0||migrated, 0 line\(s\) rewritten$|a: 1\r\nb: 2\r\nc: 3\r\n##    Format   3.0\r\n'
	'ddg8b|migrate-check-lone-cr-lf|migrate --check %MX%|-|0||!.'
	'ddg8c|migrate-write-lone-cr-lf|migrate --write %MXW%|-|0||migrated, 0 line\(s\) rewritten$|a: 1\nb: 2\r\n##    Format   3.0\n'
	'ddg8d|migrate-check-lone-cr-crlf|migrate --check %MY%|-|0||!.'
	## 2026100316275800: a raw block that never closes left the file
	## unstamped at exit 0, so the next run could not tell it was migrated.
	'ddg87|migrate-check-raw-open|migrate --check --from=2.0 %MR%|-|7||nowhere to put the Format line'
	"ddg88|migrate-write-raw-open|migrate --write --from=2.0 %MRW%|-|7|-|nowhere to put the Format line|a: 'x\\\\ty'\nb: ~~~\n\tline\n"
	## The kept original, named. The save cases below check the file itself,
	## but they are POSIX fixtures, so this is the one windows runs.
	'dd6ee|migrate-write-keeps|migrate --write %W%|-|0||migrated, 1 line\(s\) rewritten; the original is .*w_backup_20261004-001500_format-v2\.shcl$'
	## 2026100313461649: upgrade makes over a file that does not load clean,
	## keeps the original under the timestamped name, and leaves a clean one
	## alone. Text that reads two ways is refused at 7 with nothing written.
	'ddmhh|upgrade-print|upgrade %U2%|-|0|tags: [a, b]\nport: 80\n\n##\n## This config file format is SHCL.\n## "Simple Hierarchical Config Language"\n##    Format   3.0\n##    Home     https://github.com/yottacore/shcl\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##    Legal    SHCL is Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]. License: MIT. No warranty.\n##\n|E026'
	'ddmhj|upgrade-write|upgrade --write %U2W%|-|0|-|upgraded; the original is .*created_backup_20261004-001500_format-v2\.shcl$|tags: [a, b]\nport: 80\n\n##\n## This config file format is SHCL.\n## "Simple Hierarchical Config Language"\n##    Format   3.0\n##    Home     https://github.com/yottacore/shcl\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##    Legal    SHCL is Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]. License: MIT. No warranty.\n##\n'
	'ddmhk|upgrade-write-ambiguous|upgrade --write %UAW%|-|7|-|read one way under 2\.x and another.*--from=FORMAT|a: x,y\nb: "q\n'
	'ddmhm|upgrade-clean|upgrade --write %NC%|-|0|-|nothing to upgrade'
	'ddmhn|upgrade-usage-line|upgrade|-|1||^usage: shcl upgrade \[options\] FILE \(see --help\)$'
	'ddmhp|upgrade-stdin-write|upgrade --write -|-|1||cannot rewrite stdin'
	'ddmhq|upgrade-check-refused|upgrade --check %UA%|-|1||--check'
	## With --from=2.0 a clean file that reads differently once migrated is
	## made over too; without it, it is left alone.
	'ddmjg|upgrade-from-2x-clean|upgrade --from=2.0 %UC%|-|0|p: [a, b]\n\n##\n## This config file format is SHCL.\n## "Simple Hierarchical Config Language"\n##    Format   3.0\n##    Home     https://github.com/yottacore/shcl\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##    Legal    SHCL is Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]. License: MIT. No warranty.\n##\n|!.'
	'ddmjh|upgrade-clean-unsaid|upgrade %UC%|-|0|p: a,b\n|nothing to upgrade'
	## 20260918 item 18: the usage line said [--write|-w] where the help line
	## says [options].
	'dct4x|migrate-usage-line|migrate|-|1||^usage: shcl migrate \[options\] FILE \(see --help\)$'
	## 20260904 item 47: the temp beside a long-named file ran past the name limit.
	'dcbbr|long-name-write|fmt --write %L%|-|0||-'
	## 20260909 item 16.
	'dcnvc|wide-name-write|fmt --write %LW%|-|0||-'
	'dcb0j|sugar-migrate-write-stdin|migrate --write -|-|1|-|cannot rewrite stdin'
	## 20260918b item 34: the same refusal on the other two, which the help's
	## "Also refused" list now names.
	'dcvdt|write-stdin-fmt|fmt --write -|-|1|-|cannot rewrite stdin'
	'dcvdv|write-stdin-set|set --write -|-|1|-|cannot rewrite stdin'
	## 20260802 item 11: --write with a lower layer wrote the merge into FILE, so
	## the layer's lines stayed there for good. The file is left as it was.
	'dd5gz|write-layer-fmt|fmt --write --layer=%F% %K%|-|1||^--write cannot be combined with --layer \(see --help\)$|# note\nName:   "x"   # c\nblock:\n    a: 1\n'
	'dd5h0|write-layer-set|set --write --layer=%F% --set=b=2 %K%|-|1||^--write cannot be combined with --layer \(see --help\)$|# note\nName:   "x"   # c\nblock:\n    a: 1\n'
	'dcb0k|tokens-line|tokens %F%|-|0|1:0 name=0-1 sep=1 value=3-4 elem=3-4\n|-'
	'dcb0m|tokens-fault|tokens %B%|-|0|1:0 name=0-1 sep=1 value=3-4 elem=3-4\n2:2 name=0-3\n3:0 name=0-3\n|-'
	## 20260923 item 20: the help and man page say each line is read on its own,
	## so a raw body line comes out as a field line.
	## 20260923 item 12: a `*` with only a blank after it is an empty element
	## to the parser (E009), and tokens called it a name fault. A `-` alone is
	## one too since 2026102820320485.
	'dd6zj|tokens-star-trailing-blank|tokens -|a:\n\t- \n\t-\t\n\t-\n|0|1:0 name=0-1 sep=1 value=2-2 elem=2-2\n2:1 item value=1-1 elem=1-1\n3:1 item value=1-1 elem=1-1\n4:1 item value=1-1 elem=1-1\n|-'
	'dd15d|tokens-raw-body|tokens %R%|-|0|1:0 name=0-1 sep=1 value=2-2 elem=2-2\n2:1 fence value=0-3 elem=0-3\n3:1 name=0-8\n4:1 name=0-8\n5:1 fence value=0-3 elem=0-3\n|-'
	## 20260830b item 18: a read below strict returned the value and said nothing
	## about a line the load had dropped, so a damaged file read clean at exit 0.
	'dc09d|get-diags|get %B% a|-|0|1\n|E015 missing colon'
	'dc09e|count-diags|count %B% a|-|0|1\n|E015 missing colon'
	'dc09f|instances-diags|instances %B% a|-|0|1\n|E015 missing colon'
	## 20260920b item 26: a value holding a line break printed across two lines,
	## so `instances` gave four lines where `count` said two. Only such a value
	## is escaped; a plain one with a dot in it comes out as written.
	## The escaped form was 2.x's `\n` until 2026100717500006. It is the
	## writer's now, as `init` writes it, so the rows that pinned `\n` give way
	## to the ones after them.
	#'dcx42|instances-one-per-line|instances %NV% srv|-|0|"a\\nb"\n"c\\nd"\n|-'
	'ddp1b|instances-one-per-line-mark|instances %NV% srv|-|0|"a\xe2\x97\x89NEWLINE\xe2\x97\x89b"\n"c\xe2\x97\x89NEWLINE\xe2\x97\x89d"\n|-'
	'dcx41|instances-plain-unescaped|instances %NV% plain|-|0|x.y\n|-'
	## 20260923 item 4: the same for get's array and slot listings, one line per
	## element. A plain scalar read is the whole output, so it stays as it is.
	#'dd24r|get-array-one-per-line|get --array %NV% arr|-|0|"a\\nb"\nc\n|-'
	#'dd24s|get-slots-one-per-line|get --array --slots %NV% arr|-|0|Good\t"a\\nb"\nGood\tc\n|-'
	#'dd24t|get-slots-scalar-escaped|get --slots %NV% one|-|0|Good\t"x\\ny"\n|-'
	'ddp1c|get-array-one-per-line-mark|get --array %NV% arr|-|0|"a\xe2\x97\x89NEWLINE\xe2\x97\x89b"\nc\n|-'
	'ddp1d|get-slots-one-per-line-mark|get --array --slots %NV% arr|-|0|Good\t"a\xe2\x97\x89NEWLINE\xe2\x97\x89b"\nGood\tc\n|-'
	'ddp1e|get-slots-scalar-mark|get --slots %NV% one|-|0|Good\t"x\xe2\x97\x89NEWLINE\xe2\x97\x89y"\n|-'
	'dd24p|get-scalar-unescaped|get %NV% one|-|0|x\ny\n|-'
	#'dd28j|get-array-default-missing|get --array %DB% %NV% nope|-|0|"q\\nr"\n|-'
	#'dd28k|get-array-default-slots|get --array --int %DB% %NV% arr|-|0|"q\\nr"\n"q\\nr"\n|-'
	'ddp1f|get-array-default-missing-mark|get --array %DB% %NV% nope|-|0|"q\xe2\x97\x89NEWLINE\xe2\x97\x89r"\n|-'
	'ddp1g|get-array-default-slots-mark|get --array --int %DB% %NV% arr|-|0|"q\xe2\x97\x89NEWLINE\xe2\x97\x89r"\n"q\xe2\x97\x89NEWLINE\xe2\x97\x89r"\n|-'
	## A backslash pair is text, so it is printed as written beside a real line
	## break, and a lone carriage return takes its own name.
	'ddp1h|get-array-backslash-text|get --array - x|x: ["a\xe2\x97\x89NEWLINE\xe2\x97\x89b", \x27a\\nb\x27]\n|0|"a\xe2\x97\x89NEWLINE\xe2\x97\x89b"\na\\nb\n|-'
	'ddp1j|instances-lone-cr|instances - x|x: "a\xe2\x97\x89CR\xe2\x97\x89b"\n|0|"a\xe2\x97\x89CR\xe2\x97\x89b"\n|-'
	## 2026110613470324: the other line breaks a consumer's split breaks at
	## printed bare, so 3 values came out as 5 lines. A tab is not one.
	'df5rr|instances-line-separators|instances - x|x: "a\xe2\x97\x89U+2028\xe2\x97\x89b"\nx: "c\xe2\x97\x89U+2029\xe2\x97\x89d"\nx: "e\xe2\x97\x89U+0085\xe2\x97\x89f"\n|0|"a\xe2\x97\x89U+2028\xe2\x97\x89b"\n"c\xe2\x97\x89U+2029\xe2\x97\x89d"\n"e\xe2\x97\x89U+0085\xe2\x97\x89f"\n|-'
	'df5rs|instances-vt-ff-record-sep|instances - x|x: "a\xe2\x97\x89VT\xe2\x97\x89b"\nx: "c\xe2\x97\x89FF\xe2\x97\x89d"\nx: "e\xe2\x97\x89U+001E\xe2\x97\x89f"\nx: "g\xe2\x97\x89TAB\xe2\x97\x89h"\n|0|"a\xe2\x97\x89VT\xe2\x97\x89b"\n"c\xe2\x97\x89FF\xe2\x97\x89d"\n"e\xe2\x97\x89U+001E\xe2\x97\x89f"\ng\th\n|-'
	'df5rt|get-array-line-separators|get --array - a|a: ["a\xe2\x97\x89U+2028\xe2\x97\x89b", "c\xe2\x97\x89U+2029\xe2\x97\x89d", "e\xe2\x97\x89U+0085\xe2\x97\x89f", g]\n|0|"a\xe2\x97\x89U+2028\xe2\x97\x89b"\n"c\xe2\x97\x89U+2029\xe2\x97\x89d"\n"e\xe2\x97\x89U+0085\xe2\x97\x89f"\ng\n|-'
	'df5rv|get-slots-line-separators|get --array --slots - a|a: ["a\xe2\x97\x89U+2028\xe2\x97\x89b", "c\xe2\x97\x89U+2029\xe2\x97\x89d", "e\xe2\x97\x89U+0085\xe2\x97\x89f", g]\n|0|Good\t"a\xe2\x97\x89U+2028\xe2\x97\x89b"\nGood\t"c\xe2\x97\x89U+2029\xe2\x97\x89d"\nGood\t"e\xe2\x97\x89U+0085\xe2\x97\x89f"\nGood\tg\n|-'
	'dd28h|get-scalar-default-missing|get %DB% %NV% nope|-|0|q\nr\n|-'
	## 2026100717500016 and 2026100814455655: a value is not a selector, since
	## a number in parens is an index, so --paths prints the path that reads
	## each instance. --json prints one object per line: path, name on children,
	## value as a string, line, and status on get --slots. The path is "" where a
	## wildcard slot or a get reached no field.
	'ddqhm|instances-paths|instances --paths - shard|shard: 1\n\towner: ann\nshard: 0\n\towner: bob\n|0|shard(0)\nshard(1)\n|-'
	'ddqhn|instances-json|instances --json - shard|shard: 1\n\towner: ann\nshard: 0\n\towner: bob\n|0|{"path":"shard(0)","value":"1","line":1}\n{"path":"shard(1)","value":"0","line":3}\n|-'
	'ddqhp|instances-paths-slot-miss|instances --paths - a(*).b|a: x\n\tb: 1\na: y\n|0|a(0).b\n\n|-'
	'ddqhq|instances-json-slot-miss|instances --json - a(*).b|a: x\n\tb: 1\na: y\n|0|{"path":"a(0).b","value":"1","line":2}\n{"path":"","value":"","line":0}\n|-'
	'ddqhr|instances-paths-shared-value|instances --paths - a.b|a: x\n\tb: 1\na: y\n\tb: 1\n|0|a(0).b\na(1).b\n|-'
	'ddqhs|paths-json-every-field|paths --json -|k: 1\nk: 2\nhdr:\n\tq: \x27say "hi" \\\x27\nr:\n\t\x60\x60\x60\n\ta\n\tb\n\t\x60\x60\x60\narr: [1, 2]\n"a.b": x\n|0|{"path":"k(0)","value":"1","line":1}\n{"path":"k(1)","value":"2","line":2}\n{"path":"hdr","value":"","line":3}\n{"path":"hdr.q","value":"say \\"hi\\" \\\\","line":4}\n{"path":"r","value":"a\\nb","line":5}\n{"path":"arr","value":"[1, 2]","line":10}\n{"path":"\\"a.b\\"","value":"x","line":11}\n|-'
	'ddqht|paths-plain-once-each|paths -|k: 1\nk: 2\nhdr:\n\tq: \x27say "hi" \\\x27\nr:\n\t\x60\x60\x60\n\ta\n\tb\n\t\x60\x60\x60\narr: [1, 2]\n"a.b": x\n|0|k\nhdr\nhdr.q\nr\narr\n"a.b"\n|-'
	'ddqhv|children-json|children --json -|k: 1\nk: 2\nhdr:\n\tq: \x27say "hi" \\\x27\nr:\n\t\x60\x60\x60\n\ta\n\tb\n\t\x60\x60\x60\narr: [1, 2]\n"a.b": x\n|0|{"path":"k(0)","name":"k","value":"1","line":1}\n{"path":"k(1)","name":"k","value":"2","line":2}\n{"path":"hdr","name":"hdr","value":"","line":3}\n{"path":"r","name":"r","value":"a\\nb","line":5}\n{"path":"arr","name":"arr","value":"[1, 2]","line":10}\n{"path":"\\"a.b\\"","name":"a.b","value":"x","line":11}\n|-'
	'ddqhw|children-json-raw-block|children --json - r|k: 1\nk: 2\nhdr:\n\tq: \x27say "hi" \\\x27\nr:\n\t\x60\x60\x60\n\ta\n\tb\n\t\x60\x60\x60\narr: [1, 2]\n"a.b": x\n|0||-'
	'ddqhx|get-json-escapes|get --json - t|t: "x\xe2\x97\x89TAB\xe2\x97\x89y\xe2\x97\x89U+0001\xe2\x97\x89\xe2\x97\x89U+007F\xe2\x97\x89\xc3\xa9"\n|0|{"path":"t","value":"x\\ty\\u0001\\u007f\xc3\xa9","line":1}\n|-'
	'ddqhy|get-json-raw|get --json --raw - r|k: 1\nk: 2\nhdr:\n\tq: \x27say "hi" \\\x27\nr:\n\t\x60\x60\x60\n\ta\n\tb\n\t\x60\x60\x60\narr: [1, 2]\n"a.b": x\n|0|{"path":"r","value":"a\\nb","line":5}\n|-'
	'ddqhz|get-array-json|get --array --json --int - arr|k: 1\nk: 2\nhdr:\n\tq: \x27say "hi" \\\x27\nr:\n\t\x60\x60\x60\n\ta\n\tb\n\t\x60\x60\x60\narr: [1, 2]\n"a.b": x\n|0|{"path":"arr","value":"1","line":10}\n{"path":"arr","value":"2","line":10}\n|-'
	'ddqj0|get-array-json-slots-default|get --array --json --slots --default=q - a(*).b|a: x\n\tb: 1\na: y\n|0|{"path":"a(0).b","value":"1","line":2,"status":"Good"}\n{"path":"","value":"q","line":0,"status":"NotFound"}\n|-'
	'ddqj1|get-json-not-found|get --json - nope|shard: 1\n\towner: ann\nshard: 0\n\towner: bob\n|3||-'
	'ddqj2|get-json-default-bad-type|get --json --int --default=7 - t|t: "x\xe2\x97\x89TAB\xe2\x97\x89y\xe2\x97\x89U+0001\xe2\x97\x89\xe2\x97\x89U+007F\xe2\x97\x89\xc3\xa9"\n|0|{"path":"t","value":"7","line":1}\n|-'
	'ddqj3|json-edit-line-zero|paths --json --set=n=1 -|a: 1\n|0|{"path":"a","value":"1","line":1}\n{"path":"n","value":"1","line":0}\n|-'
	'ddqj4|paths-with-json-refused|instances --paths --json - a|a: 1\n|1||^--paths cannot be combined with --json \(see --help\)$'
	'ddqj5|json-not-on-count|count --json - a|a: 1\n|1||^option --json not valid for count \(see --help\)$'
	'ddqj6|paths-not-on-children|children --paths -|a: 1\n|1||^option --paths not valid for children \(see --help\)$'
	## 20260830b item 22: usage and I/O shared exit 1, so a script could not
	## tell "the command line is wrong" from "that file is not there".
	'dc0ac|io-missing-file|get %M% a|-|8|-|-'
	## 20260923 item 16: the UI guide's form is FILE: and the system's own
	## message, "No such file" here or "The system cannot find" on windows. Go
	## named the call and the path again, Python printed [Errno 2].
	'dd6zm|io-missing-file-form|get %M% a|-|8|-|^[^ ]*not-there\.shcl: [NnT][a-z]'
	'dc0ad|io-missing-layer|fmt --layer=%M% %F%|-|8|-|-'
	'dc0ae|io-missing-check|check %M%|-|8|-|-'
	'dc0af|io-missing-schema|init --schema=%M%|-|8|-|-'
	'dc0ag|usage-unknown-option|get --nope %F% a|-|1|-|unknown option'
	'dc0ah|usage-bad-write-path|set --set=a(*)=1 %F%|-|1|-|wildcard path cannot be written'
	## 20260830b item 21: removal and the set-if-absent family had no option
	## form, so a one-key edit meant a printf with a literal tab piped into set.
	## The five spellings share one ordered list, so the last one on a path wins.
	'dc0a4|remove-option|set --remove=b %F2%|-|0|a: 1\n## SHCL format 3.0\n|-'
	'dc0a5|set-default-absent|set --set-default=c=3 %F2%|-|0|a: 1\nb: 2\n\nc: 3\n## SHCL format 3.0\n|-'
	'dc0a6|set-default-present|set --set-default=a=9 %F2%|-|0|a: 1\nb: 2\n## SHCL format 3.0\n|-'
	'dc0a7|set-literal-default|set --set-literal-default=p=[1,2] %F2%|-|0|a: 1\nb: 2\n\np: [1, 2]\n## SHCL format 3.0\n|-'
	'dc0a8|set-family-order|set --set=a=5 --remove=a %F2%|-|0|b: 2\n## SHCL format 3.0\n|-'
	'dc0a9|remove-ephemeral|get --remove=a %F2% a|-|3|-|-'
	'dc0aa|remove-write-refused|fmt --write --remove=a %F2%|-|1|-|cannot be combined with --remove'
	'dc0ab|remove-empty-path|set --remove= %F2%|-|1|-|bad --remove value'
	##	20260923 idea 2: a path that can never parse was taken as a miss and
	##	exited 0. It is refused now, while a missing path or a wildcard still
	##	removes nothing at exit 0. The ops script's remove and clear-comments
	##	refuse the same way.
	'dd3zd|remove-bad-path|set --remove=b( %F2%|-|1||^bad --remove value \(not a usable path\): b\( \(see --help\)$'
	'dd3ze|remove-value-in-path|set --remove=a:1 %F2%|-|1||^bad --remove value \(not a usable path\): a:1 \(see --help\)$'
	'dd3zf|remove-bad-path-on-get|get --remove=a..b %F2% a|-|1||^bad --remove value \(not a usable path\)'
	'dd3zg|remove-missing-ok|set --remove=nope %F2%|-|0|a: 1\nb: 2\n## SHCL format 3.0\n|-'
	'dd3zh|remove-wildcard-ok|set --remove=a.* %F2%|-|0|a: 1\nb: 2\n## SHCL format 3.0\n|-'
	'dd3zj|ops-remove-bad-path|set %F2%|remove\tb(|1||^op line 1: cannot remove b\(: not a usable path \(see --help\)$'
	'dd3zk|ops-clear-comments-bad-path|set %F2%|clear-comments\ta..b|1||^op line 1: cannot clear-comments a\.\.b: not a usable path \(see --help\)$'
	## 2026100717500010: a setter on a path that matches more than one field
	## wrote the first and said yes, and the read after it said Multiple. It is
	## a usage error now, the default forms and ops lines too. An index or a
	## value picks one, and a remove still takes every instance.
	'ddp8m|set-repeated-path|set --set=p=9 %FD%|-|1||^--set: cannot write p: the path matches multiple instances; name\(0\) picks one \(see --help\)$'
	'ddp8n|set-repeated-parent|set --set=s.r=z %FD%|-|1||^--set: cannot write s\.r: the path matches multiple instances'
	'ddp8p|get-set-repeated-path|get --set=p=9 %FD% p(0)|-|1||^--set: cannot write p: the path matches multiple instances'
	'ddp8q|set-default-repeated-path|set --set-literal-default=p=9 %FD%|-|1||^--set-literal-default: cannot write p: the path matches multiple instances'
	'ddp8r|ops-set-repeated-path|set %FD%|int\tp\t9\n|1||^op line 1: cannot write p: the path matches multiple instances; name\(0\) picks one \(see --help\)$'
	'ddp8s|set-index-picks-one|set --set=p(1)=9 --set=s(b).r=z %FD%|-|0|p: 1\np: 9\ns: a\n\tr: x\ns: b\n\tr: z\n## SHCL format 3.0\n|-'
	'ddp8t|remove-repeated-takes-all|set --remove=p %FD%|-|0|s: a\n\tr: x\ns: b\n\tr: y\n## SHCL format 3.0\n|-'
	## 2026101407100006: and so does a wildcard, as the help says now.
	'ddyd9|remove-wildcard-takes-all|set --remove=s(*).r %FD%|-|0|p: 1\np: 2\ns: a\ns: b\n## SHCL format 3.0\n|-'
	'ddyda|ops-remove-wildcard-takes-all|set %FD%|remove\ts(*)\n|0|p: 1\np: 2\n## SHCL format 3.0\n|-'
	## 2026100907362300: a setter says why it wrote nothing, and the CLI
	## prints the reason from that. Same text in all four.
	'ddq67|set-no-such-index|set --set=a(5).b=1 %F%|-|1||^--set: cannot write a\(5\)\.b: no instance at that index \(see --help\)$'
	"ddq68|set-too-deep|set --set=$(printf 'd.%.0s' {1..512})d=1 %F%|-|1||: deeper than the nesting cap \\(see --help\\)\$"
	'ddq69|ops-value-in-path|set %F%|int\ta: 2\t1\n|1||^op line 1: cannot write a: 2: a path with a value part cannot be written \(see --help\)$'
	'ddq6a|ops-comment-not-one-line|set %F%|comment\ta\tx\xe2\x97\x89NEWLINE\xe2\x97\x89y\n|1||^op line 1: cannot write a: the comment text is not one line \(see --help\)$'
	'ddq6b|ops-literal-not-one-value|set %F%|literal\ta\tx, y\n|1||^op line 1: cannot write a: the value text is not one value \(see --help\)$'
	'ddq6c|ops-comment-under-array|set %F%|literal\ta\t[1, 2]\ncomment\ta.x\tc\n|1||^op line 2: cannot write a\.x: an array takes no lines under it \(see --help\)$'
	'ddq6d|ops-raw-bad-info-whole|set %F%|raw\tk\tc#x\tbody\n|1||^op line 1: cannot write k: the info string has no spelling that reads back: a .#. in it opens a comment, and a line break has no inline spelling \(see --help\)$'
	## 2026101407100006: the content reads escapes and the info is taken as
	## written, since a fence label has none.
	'ddydb|ops-raw-info-as-written|set %F%|raw\tn\tmd\xe2\x97\x89NEWLINE\xe2\x97\x89x\tl1\xe2\x97\x89NEWLINE\xe2\x97\x89l2\n|0|a: 1\n\nn:\n\t\x60\x60\x60md\xe2\x97\x89NEWLINE\xe2\x97\x89x\n\tl1\n\tl2\n\t\x60\x60\x60\n## SHCL format 3.0\n|-'
	## Flag mode, the default, printed the type's zero where there was no value,
	## so a script without set -e went on with it (2026110217340702). It prints
	## nothing now, except under --slots, which names each slot's status.
	'ddydc|flag-nothing-missing-int|get --int %F% nope|-|3||no value at that path'
	'ddydd|flag-nothing-missing-bool|get --bool %F% nope|-|3||no value at that path'
	'dfsh3|flag-nothing-bad-type|get --int - a|a: x\n|4||value "x" is not a valid int'
	'dfsh4|flag-slots-no-zero|get --int --slots - nope|a: 1\n|3|NotFound\t\n|no value at that path'
	'dfsh9|flag-slots-array-no-zero|get --int --array --slots - a(*).b|a: x\n\tb: 1\na: y\n\tb: z\n|4|Good\t1\nBadType\t\n|not a valid int array'
	'dfsh5|flag-empty-no-zero|get --int - a|a:\n|2|\n|^$'
	## An array read with no slots prints no element, --slots or not: a line
	## there would read as one empty element.
	'dfsmq|flag-empty-array-no-element|get --array - a|a:\n|2||^$'
	'dfsmr|flag-slots-empty-array-no-element|get --array --slots - a|a:\n|2||^$'
	'dfsms|flag-slots-missing-array-no-element|get --array --slots - nope|a: 1\n|3||no value at that path'
	## 2026110217340703: a leading zero is octal to whoever wrote it, so an int
	## read refuses it outside Loose and the message gives both spellings.
	'dfsh6|leading-zero-names-octal|get --int - mode|mode: 0644\n|4||=cannot read mode as int: value "0644" has a leading zero, so write 0o644 for octal or 644 for decimal (in -)\n'
	'dfsh7|leading-zero-not-octal|get --int - zip|zip: "-0899"\n|4||=cannot read zip as int: value "-0899" has a leading zero, so write -899 (in -)\n'
	'dfsh8|leading-zero-loose-reads|get --int --strictness=loose - mode|mode: 0644\n|0|644\n|^$'
	'dfsha|ops-int-leading-zero|set %F%|int\tumask\t0022\n|1||^op line 1: bad int: 0022 \(see --help\)$'
	'dfshb|ops-int-array-leading-zero|set %F%|int-array\tm\t1\t-007\n|1||^op line 1: bad int: -007 \(see --help\)$'
	'dfshc|ops-int-zero-reads|set %F%|int\tz\t-0\n|0|a: 1\n\nz: 0\n## SHCL format 3.0\n|-'
	## 20260830b item 19: a script could read an open section's values but never
	## learn its keys, so the only route was parsing fmt output in shell. A name
	## needing quotes comes back path-ready, or enumerating it buys nothing.
	'dc09q|children-top|children %T%|-|0|db\nweb\n|-'
	'dc09r|children-quoted|children %T% db|-|0|host\n"odd.key"\n|-'
	'dc09s|children-missing|children %T% nope|-|3||^cannot list nope: no field at that path \(in .*tree\.shcl\)$'
	'dc09t|paths-all|paths %T%|-|0|db\ndb.host\ndb."odd.key"\nweb\nweb.port\n|-'
	## 2026110613470323: children and instances exited 0 with no output both for
	## a missing path and an empty section. A miss exits 3 now, as get does;
	## count's 0 already says it, so count stays at 0.
	'df4hf|children-missing-exit-3|children - nope|a:\n\tb: 1\nc:\n|3||=cannot list nope: no field at that path (in -)\n'
	'df4hg|children-empty-section-good|children - c|a:\n\tb: 1\nc:\n|0||^$'
	'df4hh|children-json-missing-exit-3|children --json - nope|a:\n\tb: 1\nc:\n|3||=cannot list nope: no field at that path (in -)\n'
	'df4hj|instances-missing-exit-3|instances - a.nope|a:\n\tb: 1\nc:\n|3||=cannot list a.nope: no field at that path (in -)\n'
	'df4hk|instances-paths-missing-exit-3|instances --paths - x(*).b|a:\n\tb: 1\nc:\n|3||=cannot list x(*).b: no field at that path (in -)\n'
	'df4hm|count-missing-zero|count - nope|a:\n\tb: 1\nc:\n|0|0\n|^$'
	## 20260901b item 28: a value with newlines in it stays on one line.
	'dc45p|diag-value-one-line|check --schema=%SA% %R%|-|6|-|not allowed at .b.: line one◉NEWLINE◉line two$'
	## 20260901b item 24: two layers with a bad line 2 printed the same thing
	## twice, with nothing to say which file each came from.
	'dc449|layer-diags-named|fmt --layer=%B% %B2%|-|0|-|bad2.shcl line 2: Error: E014'
	## 20260918b item 14: `set` kept its own copy of the fold and missed it.
	'dcvb2|layer-diags-named-set|set --set=q=1 --layer=%B% %B2%|-|0|-|bad2.shcl line 2: Error: E014'
	## 2026100511210900: emptying an instance left a list after it that the
	## reload drops, and the write went through at exit 0. Since
	## 2026102307143752 the field under the items is kept, binds nothing
	## (E001), and goes out as a comment once the list is in brackets, so the
	## save writes and nothing is lost.
	'ddj1f|list-after-empty-refused|set --write %LEW%|empty\tx(v)\n|0|-|E001|x:\n\tf: 1\nx: [a, b]\n\t# g: 2\n## SHCL format 3.0\n'
	'ddj1g|list-after-empty-lossy|set --write --lossy %LEW%|empty\tx(v)\n|0|-|E001|x:\n\tf: 1\nx: [a, b]\n\t# g: 2\n## SHCL format 3.0\n'
	## 2026112818455533: removing the last field under an E028 array line wrote
	## the array line and a kept line under it as comments but not that line's
	## raw body, so the body loaded as fields and the fence opened a block that
	## took the rest of the file, at exit 0. The body and fence go as comments
	## too, one level under their line.
	'dfy6m|array-line-raw-body-remove|set --remove=tools.port -|tools: [1, 2]\n\tmy script: ~~~sh\n\t\trun: x\n\t\t~~~\n\tport: 8080\ndeep: 2\n|0|# tools: [1, 2]\n\t# my script: ~~~sh\n\t\t# run: x\n\t\t# ~~~\ndeep: 2\n## SHCL format 3.0\n|E028'
	'dfy6n|array-line-raw-body-remove-write|set --write --remove=tools.port %ARW%|-|0|-|E028|# tools: [1, 2]\n\t# my script: ~~~sh\n\t\t# run: x\n\t\t#\n\t\t# \tdeeper\n\t\t# ~~~\ndeep: 2\n## SHCL format 3.0\n'
	## 2026-11-28: a stacked list written before a field's E028 array line of
	## the same value took the line on a reload, so the fields under it landed
	## among the items and stopped loading, at exit 0. The list goes in
	## brackets there, after a setter too. Another value keeps it stacked.
	## 2026-12-22: the E028 field joins the empty one at its own line now, so in these 2 the item comes after a field (E008).
	'dfy7k|array-line-after-folded-list|fmt -|a:\na: [1]\n\tb: 0\na:\n\t- 1\n|0|a: [1]\n\tb: 0\n\t- 1\n## SHCL format 3.0\n|E028'
	'dfy7m|array-line-after-folded-list-other-value|fmt -|a:\na: [2]\n\tb: 0\na:\n\t- 1\n|0|a: [2]\n\tb: 0\n\t- 1\n## SHCL format 3.0\n|E028'
	'dfy7x|array-line-after-set-stacked-list|set --set-literal=dup(0)=[v] -|dup:\n\t- w\ndup: [v]\n\tq: 1\n|0|dup: [v]\ndup: [v]\n\tq: 1\n## SHCL format 3.0\n|E028'
	## 2026-12-22: a field that a fence, a closed list or an E028 line makes equal to an earlier instance joins it there, so an index on a later line counts one of them, not both. The fields went to another instance at exit 0. dgzap and dgzas are the other spelling, which always read right.
	'dgzam|late-fold-index-after-fence|fmt -|q:\n\t~~~\n\tbody\n\t~~~\n\tport: 1\nq:\n\t~~~\n\tbody\n\t~~~\n\tport: 2\nq: other\n\tport: 3\nq(1).extra: 5\n|0|q:\n\t~~~\n\tbody\n\t~~~\n\tport: 1\n\tport: 2\nq: other\n\tport: 3\n\textra: 5\n## SHCL format 3.0\n|^line 10: Hint: H001'
	'dgzap|late-fold-index-after-same-line-fence|fmt -|q: ~~~\nbody\n~~~\n\tport: 1\nq: ~~~\nbody\n~~~\n\tport: 2\nq: other\n\tport: 3\nq(1).extra: 5\n|0|q:\n\t~~~\n\tbody\n\t~~~\n\tport: 1\n\tport: 2\nq: other\n\tport: 3\n\textra: 5\n## SHCL format 3.0\n|^line 8: Hint: H001'
	'dgzaq|late-fold-order-after-fence|fmt -|q:\n\t~~~\n\tbody\n\t~~~\n\tport: 1\nq:\n\t~~~\n\tbody\n\t~~~\n\tport: 2\nq: ~~~\nbody\n~~~\n\tport: 3\n|0|q:\n\t~~~\n\tbody\n\t~~~\n\tport: 1\n\tport: 2\n\tport: 3\n## SHCL format 3.0\n|^line 14: Hint: H001'
	'dgzar|late-fold-index-after-list|fmt -|a:\n\t- x\na:\n\t- x\na: y\na(1).b: 1\n|0|a:\n\t- x\na: y\n\tb: 1\n## SHCL format 3.0\n|-'
	'dgzas|late-fold-index-after-bracket-list|fmt -|a: [x]\na: [x]\na: y\na(1).b: 1\n|0|a: [x]\na: y\n\tb: 1\n## SHCL format 3.0\n|-'
	'dgzat|late-fold-index-past-list|check -|a:\n\t- x\na:\n\t- x\na: y\na(2).b: 1\n|6|line 6: Error: E003\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	'dgzav|late-fold-order-after-array-line|fmt -|srv:\n\tport: 1\nsrv: [x]\n\tport: 2\nsrv:\n\tport: 3\n|0|srv: [x]\n\tport: 1\n\tport: 2\n\tport: 3\n## SHCL format 3.0\n|^line 3: Error: E028'
	## The index on a line under an array is looked up where its field goes, the instance with no value.
	'dgzaw|index-under-array-line|check -|a:\n\tb: 1\na: []\n\tb(0).c: 2\n|6|line 3: Error: E028\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	'dgzax|index-under-array-line-refused-line|check -|a:\n\tb:\n\t\tc: 1\na: []\n\tb: [1\n\t\tc(0).d: 2\n|6|line 4: Error: E028\nline 5: Error: E019\nfailed: 2 diagnostic(s), 2 error(s)\n|-'
	'dgzay|index-under-array-line-to-items|check -|a:\n\tb:\n\t\t- 1\na: [2]\n\tb(0).c: 2\n|6|line 5: Error: E001\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	## A save writes such a line as a comment once the instance is above it, or the next load would bind it.
	'dgzaz|index-under-array-line-kept|fmt -|b:\nb: [0]\n\ta(0)\nb.a: 1\n|0|b:\n\ta: 1\nb: [0]\n\t# a(0)\n## SHCL format 3.0\n|^line 3: Error: E003'
	## The bracket line goes, and the list that joined it keeps the value, with the comments of both.
	'dgzb0|list-joined-array-line|fmt -|a: [x] # one\na: # two\n\t- x\na(0).b: 1\n|0|# two\na: [x]\na: [x] # one\n\tb: 1\n## SHCL format 3.0\n|^line 1: Error: E028'
	## A list with a fence among its items is still open, so it doesn't join an earlier one half read.
	'dgzb1|open-list-not-folded|fmt -|a: [x]\na:\n\t- x\n\t~~~\n\tb\n\t~~~\n\t- y\n|0|a: [x]\na:\n\t- x\n\t- y\na:\n\t~~~\n\tb\n\t~~~\n## SHCL format 3.0\n|-'
	## 2026-12-22: a comment on or above an index line onto an array line went with the array line's own, at exit 0.
	'dgzj9|array-under-index-comment|fmt -|route: [GET, POST]\nroute(0):  # the api\n\tpath: /v1\n|0|# the api\nroute: [GET, POST]\n\tpath: /v1\n## SHCL format 3.0\n|^line 1: Error: E028'
	'dgzja|array-under-index-comments-2-arrays|fmt -|a: [1] # one\na: [1] # two\n# lead\na(0): # three\n\tb: 1\n|0|a: [1]  # one\n# lead\n# three\na: [1] # two\n\tb: 1\n## SHCL format 3.0\n|^line 2: Error: E028'
	'dgzjb|array-under-3-arrays-comment|fmt -|a: [1]\na: [1] # note\na: [1]\n\tb: 1\na(0).c: 2\n|0|# note\n# a: [1]\na: [1]\n\tb: 1\n\tc: 2\n## SHCL format 3.0\n|^line 3: Error: E028'
	## The list that joined an array line keeps its value however many index lines follow, and the E028 is reported once.
	'dgzjc|list-joined-array-line-2-index-lines|fmt -|tags: [web]\ntags:\n\t- web\ntags(0).x: 1\ntags(0).y: 2\n|0|tags: [web]\ntags: [web]\n\tx: 1\n\ty: 2\n## SHCL format 3.0\n|^line 1: Error: E028'
	'dgzjd|list-joined-array-line-once|check -|tags: [web]\ntags:\n\t- web\ntags(0).x: 1\ntags(0).y: 2\n|6|line 1: Error: E028\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	## 1.1 to 3.0-a37 counted 2 equal blocks or lists as 2 until the end of the file, so an index line that picks another instance now is named and nothing is written. One that picks the same goes through.
	'dgzje|upgrade-index-past-equal-blocks|upgrade --from=2.0 -|q:\n\t~~~\n\tx\n\t~~~\nq:\n\t~~~\n\tx\n\t~~~\nq: other\nq[1].extra: 5\n|7||line\(s\) 10 would still have an error'
	'dgzjf|upgrade-index-past-equal-lists|upgrade --from=1.1 -|q: x\nq:\n\t* x\nq: other\nq[1].extra: 5\n|7||line\(s\) 5 would still have an error'
	'dgzjg|upgrade-index-past-equal-blocks-pin|upgrade --from=3.0-a37 -|q:\n\t~~~\n\tx\n\t~~~\nq:\n\t~~~\n\tx\n\t~~~\nq: other\nq[1].extra: 5\n|7||line\(s\) 10 would still have an error'
	'dgzjh|migrate-index-past-equal-blocks|migrate -|q:\n\t~~~\n\tx\n\t~~~\nq:\n\t~~~\n\tx\n\t~~~\nq: other\nq[1].extra: 5\n|7|q:\n\t~~~\n\tx\n\t~~~\nq:\n\t~~~\n\tx\n\t~~~\nq: other\nq(1).extra: 5\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|^-: 1 line'
	'dgzjj|migrate-index-of-first-equal-block|migrate --from=2.0 -|q:\n\t~~~\n\tx\n\t~~~\nq:\n\t~~~\n\tx\n\t~~~\nq: other\nq[0].extra: 5\n|0|q:\n\t~~~\n\tx\n\t~~~\nq:\n\t~~~\n\tx\n\t~~~\nq: other\nq(0).extra: 5\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n|-'
	'dgzjk|upgrade-order-of-equal-blocks|upgrade --from=2.0 -|q:\n\t~~~\n\tx\n\t~~~\n\tport: 1\nq:\n\t~~~\n\tx\n\t~~~\n\tport: 2\nq: ~~~\nx\n~~~\n\tport: 3\n|7||line\(s\) 14 would still have an error'
	## Two late twins that fold into one node crashed Python and Go, and the other 2 named a line that reads the same.
	'dgzn4|upgrade-2-late-twins-into-one|upgrade --from=3.0-a37 -|a.k: x\n\tk:\na: [x]\n\tk(x):\n\t\tk:\n\t\tk: [x]\n\t\t\tk:\n\t\t\t\t~~~\n|7||line\(s\) 3, 6, 8 would still have an error'
	'dc44a|single-file-diags-unnamed|fmt %B%|-|0|-|^line 3: Error: E014'
	## 2026-10-05: a line with no colon that is one name is E015 whatever its
	## name, and binds the name it reads as. With a colon, the name rule still
	## holds.
	## A blank in the name is E014 again, kept as written (2026-10-05), so the
	## user name line in these two moved to ddj7p and ddj7q.
	#'ddj1j|no-colon-bad-name-e015|check -|404\n-x\nuser name\n|6|line 1: Error: E015\nline 2: Error: E015\nline 3: Error: E015\nfailed: 3 diagnostic(s), 3 error(s)\n|-'
	#'ddj1k|no-colon-bad-name-repaired|fmt -|404\n-x\nuser name\n|0|"404":\n"-x":\n"user name":\n|-'
	'ddj7p|no-colon-bad-name-narrow|check -|404\n-x\nuser name\nsquare-miles 300\n|6|line 1: Error: E015\nline 2: Error: E015\nline 3: Error: E014\nline 4: Error: E014\nfailed: 4 diagnostic(s), 4 error(s)\n|-'
	'ddj7q|no-colon-bad-name-narrow-fmt|fmt -|404\n-x\nuser name\nsquare-miles 300\n|0|"404":\n"-x":\nuser name\nsquare-miles 300\n## SHCL format 3.0\n|-'
	'ddj1e|colon-bad-name-e014|check -|404: x\n|6|line 1: Error: E014\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	## 20260909 item 34: E014 says where on the line the path went wrong, as
	## a byte column, which the tokenizer computed and the message dropped.
	'dcr3w|e014-column|check -|a: 1\n  bad\nab]\n|6|-|^line 3: Error: E014 malformed line skipped: unexpected character after the path, at column 3$'
	'dcr3x|e014-column-bytes|check %CB%|-|6|-|^line 2: Error: E014 malformed line skipped: unexpected character after the path, at column 7$'
	## 20260918 item 15: the blank run between the indent and the text counts.
	'dct46|e014-column-cr-lead|check %CR%|-|6|-|E014 .*, at column 5$'
	## 20260901b item 26: a strict failure in a lower layer ends the fold there,
	## and says which layer it was.
	'dc451|layer-strict-names-the-layer|fmt --strictness=strict --layer=%B% %B2%|-|6|-|bad.shcl line 2: Error: E015'
	'dcvb3|layer-strict-names-the-layer-set|set --set=q=1 --strictness=strict --layer=%B% %B2%|-|6|-|bad.shcl line 2: Error: E015'
	## 20261003 item 13: every file is read before any is loaded, so a missing
	## layer above a strict failure is 8, not 6. C read and loaded in turn.
	'ddgfx|layer-strict-then-missing|paths --strictness=strict --layer=%B% --layer=%M% %F%|-|8|-|not-there\.shcl'
	'ddgfy|layer-strict-then-missing-set|set --set=q=1 --strictness=strict --layer=%B% --layer=%M% %F%|-|8|-|not-there\.shcl'
	## 20260902 item 44: the failing phase is named, not guessed.
	'dc43q|write-names-the-phase|set --write --set=a=2 %N%|-|8|-|can.t create a temporary file'
	## FILE: and the system's own message, without the temp file's name. Python
	## printed that name as a repr, which doubles every backslash on windows,
	## and Go named the call and the name again (2026100719122102).
	'ddwmy|write-temp-reason-only|set --write --set=a=2 %N%|-|8|-|^[^ ]*nowrite.f\.shcl: can.t create a temporary file: [^/\\]+$'
	'ddwmz|write-temp-reason-no-dir|set --write --set=a=2 %D%/gone/f.shcl|-|8|-|^[^ ]*gone.f\.shcl: can.t create a temporary file: [^/\\]+$'
	## 20260902 item 41: the schema's own diagnostics were never printed, so the
	## hint that explains a schema fault could not be seen.
	'dc431|schema-own-hints|check --schema=%S7% %F%|-|6|-|schema line 4: Hint: H001'
	## 20260902 item 41: extra tab-separated fields were dropped, so a raw whose
	## content held a literal tab lost everything after it at exit 0.
	'dc432|ops-extra-fields-raw|set %F%|raw\tk\t\tbody\twith\ttabs\n|1|-|raw takes 4 tab-separated'
	## 20260909 item 60: one message covered four causes across both halves of
	## the op, so a refusal never said which half to look at.
	'dcrtg|ops-raw-bad-info|set %F%|raw\tk\tc#x\tbody\n|1|-|the info string has no spelling that reads back'
	## The body's line break was \n until 2026100717500002; a backslash is text
	## now, so that body has a mid-line CR, which reads back.
	#'dcrth|ops-raw-bad-body|set %F%|raw\tk\tc\tbody\r\\nmore\n|1|-|the block body has no spelling that reads back'
	'ddp18|ops-raw-bad-body-mark|set %F%|raw\tk\tc\tbody\r\xe2\x97\x89NEWLINE\xe2\x97\x89more\n|1|-|the block body has no spelling that reads back'
	'dc433|ops-extra-fields-int|set %F%|int\tk\t1\textra\n|1|-|int takes 3 tab-separated'
	'dc434|ops-array-takes-any|set %F%|int-array\tk\t1\t2\t3\n|0|a: 1\n\nk: [1, 2, 3]\n## SHCL format 3.0\n|-'
	## An array setter writes brackets whatever the length (2026100207032800).
	'ddhpc|ops-array-one-keeps-brackets|set %F%|int-array\tk\t80\n|0|a: 1\n\nk: [80]\n## SHCL format 3.0\n|-'
	'ddhpd|ops-array-none-is-empty-brackets|set %F%|int-array\tk\n|0|a: 1\n\nk: []\n## SHCL format 3.0\n|-'
	## 2026101407100003: too few fields read as empty, so a raw op with no
	## content wrote an empty block at exit 0. Refused like too many, per shape.
	'ddy7d|ops-too-few-scalar|set %F%|string\tk\n|1||=op line 1: string takes 3 tab-separated field(s), got 2 (see --help)\n'
	'ddy7e|ops-too-few-raw|set %F%|raw\tk\tinfo\n|1||=op line 1: raw takes 4 tab-separated field(s), got 3 (see --help)\n'
	'ddy7f|ops-too-few-default|set %F%|raw-default\tk\n|1||=op line 1: raw-default takes 4 tab-separated field(s), got 2 (see --help)\n'
	'ddy7g|ops-too-few-op-alone|set %F%|int\n|1||=op line 1: int takes 3 tab-separated field(s), got 1 (see --help)\n'
	'ddy7h|ops-too-few-remove|set %F%|remove\n|1||=op line 1: remove takes 2 tab-separated field(s), got 1 (see --help)\n'
	'ddy7j|ops-too-few-empty|set %F%|empty\n|1||=op line 1: empty takes 2 tab-separated field(s), got 1 (see --help)\n'
	'ddy7k|ops-too-few-clear-comments|set %F%|clear-comments\n|1||=op line 1: clear-comments takes 2 tab-separated field(s), got 1 (see --help)\n'
	'ddy7m|ops-too-few-banner|set %F%|banner\n|1||=op line 1: banner takes 2 tab-separated field(s), got 1 (see --help)\n'
	'ddy7n|ops-too-few-array|set %F%|int-array\n|1||=op line 1: int-array takes at least 2 tab-separated field(s), got 1 (see --help)\n'
	'ddy7p|ops-too-few-later-line|set %F%|int\tx\t1\ncomment\tx\n|1||=op line 2: comment takes 3 tab-separated field(s), got 2 (see --help)\n'
	## 2026101407100005: a line of blanks was an op with no name.
	'ddy7q|ops-tab-only-line|set %F%|\t\nint\tx\t1\n|0|a: 1\n\nx: 1\n## SHCL format 3.0\n|='
	'ddy7r|ops-blanks-only-line|set %F%|int\tx\t1\n  \t \r\r\n \n|0|a: 1\n\nx: 1\n## SHCL format 3.0\n|='
	## 2026101419280004: blanks before a `#` still make a comment. An indented op
	## is still unknown.
	'ddzwa|ops-indented-comment|set %F%|  # set x\nint\tx\t1\n|0|a: 1\n\nx: 1\n## SHCL format 3.0\n|='
	'ddzwb|ops-tab-indented-comment|set %F%|\t# set x\nint\tx\t1\n\t \t# again\n|0|a: 1\n\nx: 1\n## SHCL format 3.0\n|='
	'ddzwc|ops-indented-op-unknown|set %F%|  int\tx\t1\n|1||=op line 1: unknown op:   int (see --help)\n'
	## 2026101514324709: indented with a tab, the op before it is empty, and the
	## message named nothing.
	'de12q|ops-tab-indented-op-unknown|set %F%|\tint\tx\t1\n|1||=op line 1: unknown op: none before the first tab (see --help)\n'
	'de12r|ops-blank-tab-indented-op-unknown|set %F%|int\tx\t1\n  \r\tint\ty\t2\n|1||=op line 2: unknown op: none before the first tab (see --help)\n'
	## 20260902 item 41: --default and --on-bad=error each overwrote the other's
	## mode, so which one applied depended on which was typed last.
	'dc435|default-vs-onbad|get --int --default=7 --on-bad=error %F% nope|-|1|-|--default cannot be combined with --on-bad=error'
	'dc436|onbad-vs-default|get --int --on-bad=error --default=7 %F% nope|-|1|-|--default cannot be combined with --on-bad=error'
	'dc437|default-with-onbad-default|get --int --default=7 --on-bad=default %F% nope|-|0|7\n|-'
	'dc439|default-alone|get --int --default=7 %F% nope|-|0|7\n|-'
	## 2026101407100004: --on-bad=default with no --default printed an empty
	## line at exit 0. Refused whatever the read would give.
	'ddycg|onbad-default-needs-default|get --int --on-bad=default %F% nope|-|1||=--on-bad=default needs --default (see --help)\n'
	'ddych|onbad-default-needs-default-good|get --int --on-bad=default %F% a|-|1||=--on-bad=default needs --default (see --help)\n'
	## 20260920 idea 2, the same disease one step wider: two options asking for
	## different answers resolved last-wins and said nothing, so the answer
	## depended on typing order. Both orders refuse, and a repeat with the same
	## value still goes through.
	'dcwyr|type-clash|get --int --raw %F% a|-|1|-|^--int cannot be combined with --raw \(see --help\)$'
	'dcwys|type-clash-other-order|get --raw --int %F% a|-|1|-|^--raw cannot be combined with --int \(see --help\)$'
	'dcwyt|type-clash-first-pair-named|get --float --float --bool %F% a|-|1|-|^--float cannot be combined with --bool \(see --help\)$'
	'dcwyv|type-repeat-ok|get --int --int %F% a|-|0|1\n|-'
	'dcwyw|type-clash-after-cmd-refusal|check --int --raw %F%|-|1|-|^type options are not valid for check \(see --help\)$'
	##	20260923 idea 1: every edit option that shares --set's list gets the
	##	pipeline hint on check, not only the first three.
	'dd3z7|check-layer-hint|check --layer %F% %F%|-|1|-|^option --layer not valid for check: .*Pipe instead: shcl fmt --layer \.\.\. FILE '
	'dd3z8|check-set-hint|check --set a=1 %F%|-|1|-|^option --set not valid for check: .*Pipe instead: shcl fmt --set '
	'dd3z9|check-set-literal-hint|check --set-literal a=1 %F%|-|1|-|^option --set-literal not valid for check: .*Pipe instead: shcl fmt --set-literal '
	'dd3za|check-set-default-hint|check --set-default a=1 %F%|-|1|-|^option --set-default not valid for check: .*Pipe instead: shcl fmt --set-default '
	'dd3zb|check-set-literal-default-hint|check --set-literal-default a=1 %F%|-|1|-|^option --set-literal-default not valid for check: .*Pipe instead: shcl fmt --set-literal-default '
	'dd3zc|check-remove-hint|check --remove a %F%|-|1|-|^option --remove not valid for check: .*Pipe instead: shcl fmt --remove '
	'dcwyx|strictness-clash|get --int --strictness=1 --strictness=3 %F% a|-|1|-|^--strictness=1 cannot be combined with --strictness=3 \(see --help\)$'
	'dcwyy|strictness-same-level-ok|get --int --strictness=1 --strictness=loose %F% a|-|0|1\n|-'
	'dcwyz|onbad-clash|get --int --on-bad=error --on-bad=flag %F% nope|-|1|-|^--on-bad=error cannot be combined with --on-bad=flag \(see --help\)$'
	'dcwz0|onbad-same-mode-ok|get --int --on-bad=ERROR --on-bad=error %F% nope|-|3|-|no value at that path'
	## 20260716 item 22: the error mode printed a bare BadType, with no value, type
	## or file. 20260830 item 34: C printed a raw body as it stood, so the one
	## line ran over three, and the four CLIs each quoted the value their own way.
	'dd5h1|onbad-error-names-value|get --int --on-bad=error - a|a: 12cats\n|4||^cannot read a as int: value "12cats" is not a valid int \(in -\)$'
	'dd5h2|bad-int-raw-one-line|get --int %R% b|-|4||^cannot read b as int: value "line one◉NEWLINE◉line two" is not a valid int \(in [^)]*rawval\.shcl\)$'
	## 2026100812323841: a message showed value text with 2.x backslash escapes,
	## so C:\temp read as two backslashes. A line break, carriage return or tab
	## shows by its escape name, another control as a code point, a real mark
	## as itself with its code.
	'ddqg6|msg-backslash-as-text|get --int --on-bad=error - a|a: C:\\temp\n|4||=cannot read a as int: value "C:\\temp" is not a valid int (in -)\n'
	'ddqg7|msg-escape-unknown-backslash|check -|a: "◉C:\\x◉"\n|6|line 1: Error: E023\nfailed: 1 diagnostic(s), 1 error(s)\n|E023 unknown escape .◉C:\\x◉.; an escape'
	"ddqg8|msg-controls-and-mark|get --int --on-bad=error - a|a: 'say \"hi\" x◉TAB◉y◉BEL◉z◉ESCAPE_CHAR◉◉CR◉'\n|4||=cannot read a as int: value \"say \"hi\" x◉TAB◉y◉BEL◉z◉ (U+25C9)◉CR◉\" is not a valid int (in -)\n"
	'ddqg9|msg-library-mark-tab|check --schema=%SA% %MK%|-|6|-|V004 value not allowed at .b.: x◉ \(U\+25C9\)y◉TAB◉z$'
	## 2026100812323841 rework: a message shows a character the way fmt writes
	## it, so a named control is not a code point, and a C1 control, a
	## zero-width space or a direction override does not print raw.
	'ddrjf|msg-get-hidden-chars|get --int --on-bad=error - a|a: "x◉BEL◉y◉U+0085◉z◉U+200B◉w◉U+202E◉v"\n|4||=cannot read a as int: value "x◉BEL◉y◉U+0085◉z◉U+200B◉w◉U+202E◉v" is not a valid int (in -)\n'
	'ddrjg|msg-get-named-controls|get --int --on-bad=error - a|a: "◉NUL◉◉ESC◉◉DEL◉◉CRLF◉"\n|4||=cannot read a as int: value "◉NUL◉◉ESC◉◉DEL◉◉CRLF◉" is not a valid int (in -)\n'
	'ddrjh|msg-escape-hidden-chars|check -|a: "◉x\x07y\xc2\x85z\xe2\x80\x8bw\xe2\x80\xaev◉"\n|6|line 1: Error: E023\nfailed: 1 diagnostic(s), 1 error(s)\n|E023 unknown escape .◉x◉BEL◉y◉U\+0085◉z◉U\+200B◉w◉U\+202E◉v◉.; an escape'
	'ddrjj|msg-schema-path-hidden-chars|check --schema=%SZ% %F%|-|6|-|V002 required path missing: a\."x◉U\+200B◉y◉TAB◉z◉CR◉w"$'
	## 2026100818251400: a long value made a message as long as the value. Past
	## 200 characters the middle is cut and the length follows.
	'ddqga|msg-long-value-get|get --int --on-bad=error %LV% b|-|4||^cannot read b as int: value "(é){100}\.\.\.(😀){100}" \(300 chars\) is not a valid int \(in [^)]*longval\.shcl\)$'
	'ddqgb|msg-long-value-edge|get --int --on-bad=error %LE% b|-|4||^cannot read b as int: value "x{200}" is not a valid int '
	'ddqgc|msg-long-value-edge-cut|get --int --on-bad=error %LE% c|-|4||^cannot read c as int: value "x{100}\.\.\.x{100}" \(201 chars\) is not a valid int '
	'ddqgd|msg-long-value-schema|check --schema=%SA% %LV%|-|6|-|V004 value not allowed at .b.: (é){100}\.\.\.(😀){100} \(300 chars\)$'
	'ddqge|msg-long-escape|check %LS%|-|6|-|E023 unknown escape .◉(é){100}\.\.\.(😀){100}◉. \(300 chars\); an escape'
	'ddqgf|msg-long-hint|check %LR%|-|0|-|H001 .b. repeats as a bare leaf - did you mean .b: \[1, x{100}\.\.\.x{100} \(300 chars\)\].\?$'
	## A setter's note named a path with a line break as \n. A path with a real
	## line break in a quoted name now shows it by its escape name.
	'ddqgg|msg-note-path-line-break|set - %NLSET%|"x◉NEWLINE◉y": "◉NOPE◉"\n|0|# "x◉NEWLINE◉y": "◉NOPE◉"  ## commented out by shcl when setting "x◉NEWLINE◉y", 2026-10-04 00:15:00 PDT: E023 unknown escape \x27◉NOPE◉\x27\n"x◉NEWLINE◉y": 5\n## SHCL format 3.0\n|-'
	'dcwz1|default-clash|get --int --default=7 --default=8 %F% nope|-|1|-|^--default=7 cannot be combined with --default=8 \(see --help\)$'
	'dcwz2|default-repeat-ok|get --int --default=7 --default=7 %F% nope|-|0|7\n|-'
	'dcwz3|schema-clash|check --schema=%S% --schema=%S2% %F%|-|1|-|^--schema=.* cannot be combined with --schema=.* \(see --help\)$'
	'dcwz4|layer-repeats|get --int --layer=%F% --layer=%F% %F% a|-|0|1\n|-'
	'dcwz5|set-repeats-last-wins|get --int --set=a=1 --set=a=2 %F% a|-|0|2\n|-'
	## 20260902 item 15: a refused edit returned before the load's diagnostics
	## were printed, so a damaged file said nothing about the damage.
	'dc3sz|refused-set-still-reports|get --set=a(*)=1 %B% a|-|1|-|E015 missing colon'
	'dc3t0|refused-op-still-reports|set %B%|int\ta(*)\t1\n|1|-|E015 missing colon'
	## 20260902 item 14: Go read a non-UTF-8 ops script as a usage error.
	'dc3sr|ops-not-utf8|set %F%|\xff\n|8|-|-'
	## 20260902 items 8 and 9: a stdout that could not be written was reported
	## as success by three CLIs, and a stderr that could not be written aborted
	## the reference with nothing on stdout at all.
	'dc3s5|full-stdout-fmt|fmt %F%|@fullout|8|-|[Nn]o space left'
	'dc3s6|full-stdout-check|check %F%|@fullout|8|-|-'
	'dc3s7|full-stdout-get|get %F% a|@fullout|8|-|-'
	'dc3s8|full-stdout-set|set --set=a=2 %F%|@fullout|8|-|-'
	'dc3s9|full-stderr-keeps-stdout|fmt %B%|@fullerr|0|a: 1\n\tbad:\nb 2\n## SHCL format 3.0\n|-'
	## Found working 20260830b item 18: a merge does not keep diagnostics, so
	## reading them off the merged doc reported the lowest layer and stayed
	## silent about FILE - the one file the caller actually named.
	'dc09b|layer-base-diags|fmt --layer=%F% %B%|-|0|-|E015 missing colon'
	'dc09c|layer-base-diags-set|set --set=q=1 --layer=%F% %B%|-|0|-|E015 missing colon'
	## A created file says what format it is. The block goes at the bottom, the
	## edits above it, and --no-banner leaves it out. A file that is already
	## there is never given one. 20260909 item 56: the blank line above the
	## block, which init's output has and this one used to be missing.
	'dcc9t|create-info-block|set --write %C% --set=srv.port=8080|-|0|-|-|srv:\n\tport: 8080\n\n##\n## This config file format is SHCL.\n## "Simple Hierarchical Config Language"\n##    Format   3.0\n##    Home     https://github.com/yottacore/shcl\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##    Legal    SHCL is Copyright \xc2\xa9 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]. License: MIT. No warranty.\n##\n'
	'dcc9v|create-no-banner|set --write --no-banner %C% --set=srv.port=8080|-|0|-|-|srv:\n\tport: 8080\n## SHCL format 3.0\n'
	## 20260909 item 35: set without --write took --no-banner and did nothing with
	## it, where --lossy in the same spot was refused.
	'dcqgq|no-banner-without-write|set --no-banner --set=a=2 %F%|-|1|-|only meaningful with --write'
	## 20260909 item 33: the help put migrate and tokens among the subcommands
	## that take --strictness, --layer and --set. They refuse all three.
	'dcqgr|migrate-no-strictness|migrate --strictness=strict %F%|-|1|-|not valid for migrate'
	'dcqgs|tokens-no-layer|tokens --layer=%F% %F%|-|1|-|not valid for tokens'
	'dcqgt|migrate-no-set|migrate --set=a=2 %F%|-|1|-|not valid for migrate'
	## 20260909 item 6: the create was decided before the wait on stdin, so a
	## file made during the wait was replaced by the edits at exit 0.
	'dcnpd|create-appeared|set --write %C%|@appear|8|-|exists|b: 2\n'
	## 20260918b item 16: the same wait on a file that was there. Another edit
	## made meanwhile was reverted at exit 0.
	'dcvb4|write-changed-during-wait|set --write %C%|@change|8|-|changed since it was read|a: 1\nb: 2\n'
	## 2026110313211991: a FIFO swapped in during the wait. The check read it
	## with a plain open, which waits for a writer, before the save could
	## refuse it.
	## 2026110914412379: a file removed during the wait is written back as a
	## new one, as the library's save writes it. It was refused as changed.
	'df5rw|write-gone-during-wait|set --write %C%|@gone|0|-|created\.shcl: created$|a: 1\n\nk: 1\n## SHCL format 3.0\n'
	'devy8|write-fifo-during-wait|set --write %C%|@fifo|8|-|created\.shcl: not a regular file$|-'
	## 2026110613470308: a folder swapped in during the wait got the FIFO's
	## words, where a folder there from the start is a directory. And a path
	## that names a directory is the save's is-a-directory refusal, where C
	## gave the read's "Not a directory".
	'df03q|write-dir-during-wait|set --write %C%|@dir|8|-|created\.shcl: [Ii]s a directory$|-'
	'df03r|write-dir-shaped|set --write --set=a=2 %F%/|-|8|-|/: [Ii]s a directory$'
	'df03s|write-dir-shaped-dot|set --write --set=a=2 %F%/.|-|8|-|/\.: [Ii]s a directory$'
	## Literal text is read the way a file line is, so a # opens a comment
	## there too. Only what came before it would be written, so it is refused
	## and the file is left alone (2026111016205700).
	'dcegf|literal-hash|set --write --no-banner %C% --set-literal=color=red#ff0000|-|1|-|^--set-literal: cannot write color: the value text is not one value \(see --help\)$|-'
	## 20260909 item 42: explain. A code is looked up whatever its case, an
	## unknown one is a usage error that says where the list is, and the
	## subcommand takes no options and no second code.
	'dcrh2|explain-code|explain E019|-|0|-|-'
	'dcrh3|explain-lower|explain e019|-|0|-|-'
	'dcrh4|explain-unknown|explain E999|-|1|-|unknown diagnostic code: E999'
	'dcrh5|explain-two|explain E019 E020|-|1|-|usage: shcl explain'
	'dcrh6|explain-no-options|explain --strictness=strict E019|-|1|-|not valid for explain'
	## Review 20261003 idea 1: a retired code was an unknown one, and H004
	## suggested the unrelated E004. It says it was retired and what replaced
	## it, at exit 0 on stdout like any code explain knows. E024, which had
	## replaced it, is retired too since 2026100207032800.
	'ddgv5|explain-retired|explain H004|-|0|\nH004  retired     hint, with no replacement\n  Loads no longer report H004, and no other code took its rule.\n\n|='
	'ddgv6|explain-retired-lower|explain h004|-|0|\nH004  retired     hint, with no replacement\n  Loads no longer report H004, and no other code took its rule.\n\n|-'
	## 20260909 item 43: a near miss on a command, an option or a code says what
	## was probably meant. A word nothing is near says nothing.
	'dcrh7|suggest-command|frmt %F%|-|1|-|did you mean .fmt.'
	'dcrh8|suggest-option|get --stricness=1 %F% a|-|1|-|did you mean .--strictness.'
	'dcrh9|suggest-option-space|get --slot %F% a|-|1|-|did you mean .--slots.'
	'dcrha|suggest-code|explain E19|-|1|-|did you mean .E019.'
	'dcrhb|suggest-none|zzzzzzzz %F%|-|1|-|!did you mean'
	## An unknown option and a bad option value end with the help pointer, like
	## the other usage errors that do not name their own fix.
	'dcs04|help-ptr-unknown-option|get --nope %F% a|-|1|-|^unknown option: --nope \(see --help\)$'
	'dcs05|help-ptr-suggest-option|get --stricness=1 %F% a|-|1|-|did you mean .--strictness..? \(see --help\)$'
	'dcs06|help-ptr-on-bad|get --on-bad=zz %F% a|-|1|-|^bad --on-bad value: zz \(see --help\)$'
	'dcs07|help-ptr-strictness|get --strictness=9 %F% a|-|1|-|^bad --strictness value: 9 \(see --help\)$'
	'dcs08|help-ptr-remove|set --remove= %F2%|-|1|-|^bad --remove value \(want PATH\) \(see --help\)$'
	'dcs09|help-ptr-set|set --set==1 %F2%|-|1|-|^bad --set value .*: =1 \(see --help\)$'
	## 20260909 item 44: help narrows to one subcommand, by name or by the flag
	## after it, and refuses a name that is not one.
	'dcrhc|help-subcommand|help get|-|0|-|-'
	'dcrhd|help-subcommand-flag|fmt --help|-|0|-|-'
	'dcrhe|help-subcommand-unknown|help frmt|-|1|-|unknown command: frmt'
	'dcrhf|help-too-many|help get set|-|1|-|usage: shcl help'
	## 20260909 item 48: V005 and V006 named the field alone, so a long report
	## made you open the schema for every range failure. The int row also pins
	## that the element named is the one that broke the bound, not the first;
	## the float row pins that the bound is printed the way the annotation line
	## writes it, so `min: 1.0` reads as 1.
	'dcrnt|range-max-names-value|check --schema=%SG% %DG%|-|6|line 1: Error: V006\nline 2: Error: V005\nfailed: 2 diagnostic(s), 2 error(s)\n|V006 value above max 10 at .ns.: 20$'
	'dcrnv|range-min-names-bound|check --schema=%SG% %DG%|-|6|-|V005 value below min 1 at .fs.: 0\.5$'
	## 20260802 item 12: the whole command line was scanned for help and version
	## flags, so a value written like one printed the help at exit 0.
	'dd50r|help-flag-as-default|get --default -h %F% nope|-|0|-h\n|-'
	'dd50s|version-flag-as-default|get --default --version %F% nope|-|0|--version\n|-'
	## 20260923 item 17: the word forms ignored whatever came after them. An
	## option a command does not use is a usage error; the flags still work
	## anywhere. The word forms went on 2026-09-28 (item 9 of that review, a
	## decision), so these three no longer apply and the four rows below them
	## take their place.
	# 'dd6zs|version-word-refuses-extra|version --int|-|1||^usage: shcl version '
	# 'dd6zt|about-word-refuses-extra|about extra|-|1||^usage: shcl about '
	# 'dd6zv|donate-word-refuses-extra|donate --int|-|1||^usage: shcl donate '
	## 20260928 item 9: a word left over from 2.x is an unknown command, and the
	## hint names its flag. help takes one topic and the informational flags.
	"dd850|version-word-gone|version|-|1||^unknown command: version; did you mean '--version'\\? \\(see --help\\)$"
	"dd851|about-word-gone|about extra|-|1||^unknown command: about; did you mean '--about'\\?"
	"dd852|donate-word-gone|donate --int|-|1||^unknown command: donate; did you mean '--donate'\\?"
	"dd855|help-topic-version-word|help version|-|1||^unknown command: version; did you mean '--version'\\?"
	## 20260802 item 25: `--` ends the options, so a FILE and a PATH that start
	## with a dash are data, and init refuses a FILE.
	'dd50t|double-dash-ends-options|get -- %DD% -h|-|0|7\n|-'
	'dd50v|init-extra-arg|init --schema=%S2% extra|-|1||^init takes no file argument \(see --help\)$'
	## 20260725 item 14: past 64 of either, the C CLI exited 1 with nothing on
	## stdout.
	"dd50w|many-layers|get --int ${manyLayers}%F% a|-|0|1\n|-"
	"dd50x|many-sets|get --int ${manySets}%F% k69|-|0|69\n|-"
	## 20260725 item 17: check --schema numbered a schema fault as a document
	## line. stderr names the schema; stdout keeps the one form.
	'dd50y|check-schema-line-v090|check --schema=%SU% %F%|-|6|line 2: Error: V090\nfailed: 1 diagnostic(s), 1 error(s)\n|^schema line 2: Error: V090 unknown schema key .bogus.; a program.s own keys go under a field.s .meta.$'
	## 2026112315300920: a field's `meta` and the lines under it are the
	## program's, and a document's own `meta` field is still checked.
	'dfrk4|check-schema-meta|check --schema=%SME% %FME%|-|6|line 2: Error: V003\nfailed: 1 diagnostic(s), 1 error(s)\n|^line 2: Error: V003 wrong type at .meta.'
	'dd50z|check-schema-line-v091|check --schema=%S3% %F%|-|6|line 5: Error: V091\nfailed: 1 diagnostic(s), 1 error(s)\n|^schema line 5: Error: V091 unknown schema type .nope.$'
	'dd510|check-schema-line-v092|check --schema=%S8% %F%|-|6|-|^schema line 3: Error: V092 bad schema constraint .default.$'
	'dd511|check-schema-line-v093|check --schema=%SM% %F%|-|6|-|^schema line 3: Error: V093 bad schema path'
	## 2026110613470314: allowed on a datetime counts written seconds, and the
	## init annotation writes a line break as its escape and non-ASCII as is.
	'df0bt|allowed-datetime-seconds|check --schema=%SDT% %FDT%|-|6|line 1: Error: V004\nfailed: 1 diagnostic(s), 1 error(s)\n|-'
	'df0bv|init-annotation-escape|init --no-banner --schema=%SAN%|-|0|## any, one of: a◉NEWLINE◉b, café, x, required\ne: x\n|-'
	## 2026101514324711: V094 and V095 count schema lines too.
	'de13a|check-schema-line-v094|check --schema=- %F%|field: a\nfragment:\n\tfield: y\n|6|line 2: Error: V094\nfailed: 1 diagnostic(s), 1 error(s)\n|^schema line 2: Error: V094 bad schema fragment$'
	'de13b|check-schema-line-v095|check --schema=- %F%|field: a\nfield: x\n\tinherits: nosuch\n|6|line 3: Error: V095\nfailed: 1 diagnostic(s), 1 error(s)\n|^schema line 3: Error: V095 unknown schema fragment .nosuch.$'
	## 20260716 item 24: an argument that is not UTF-8 panicked the reference at
	## 134 while the ports exited 3. POSIX-only: windows hands a program UTF-16.
	'dd512|argv-not-utf8|get %F% %XF%|-|1||^invalid argument encoding \(expected UTF-8\)$'
	'dd513|argv-not-utf8-value|get --default=a%XF% %F% nope|-|1||^invalid argument encoding \(expected UTF-8\)$'
	## 20260830 item 12: Python wrote stdout in the locale's encoding, which
	## raised on a non-ASCII value wherever that was not UTF-8.
	'dd514|ascii-locale-get|get %NA% n|@asciilocale|0|caf\xc3\xa9 \xe2\x82\xac\n|^$'
	'dd515|ascii-locale-fmt|fmt %NA%|@asciilocale|0|n: "caf\xc3\xa9 \xe2\x82\xac"\n## SHCL format 3.0\n|^$'
	## 2026100717500020: a default op replaces a value that does not read as
	## its type and keeps the old line as a comment, refuses over a raw block,
	## and the data options fill only a missing or empty field.
	'ddrnm|default-op-replaces|set -|string\tport\tabc\nint-default\tport\t9\n|0|# port: abc  ## replaced by shcl when setting a default for port, 2026-10-04 00:15:00 PDT: not an int\nport: 9\n## SHCL format 3.0\n|-'
	'ddrnn|default-op-raw-block|set -|raw\tscript\tsh\techo hi\nint-default\tscript\t1\n|1||^op line 2: cannot write script: a raw block is there, and a default of another type would lose its body \(see --help\)$'
	'ddrnp|set-default-fills-empty|set --set-default=e=3 -|e:\n|0|e: 3\n## SHCL format 3.0\n|-'
	'ddrnq|set-default-keeps-any-value|set --set-default=p=9 -|p: abc\n|0|p: abc\n## SHCL format 3.0\n|-'
	'ddwpa|set-literal-default-keeps-any-value|set --set-literal-default=p=9 -|p: abc\n|0|p: abc\n## SHCL format 3.0\n|-'
	## 2026101514324721: a default equal to another instance folds the two,
	## and the note goes on whichever one stays, earlier or later.
	'de18x|default-op-folds-into-earlier|set -|int\tsite("9").host\t1\nint\tsite("abc").port\t2\nint-default\tsite("abc")\t9\n|0|# site: abc  ## replaced by shcl when setting a default for site("abc"), 2026-10-04 00:15:00 PDT: not an int\nsite: 9\n\thost: 1\n\tport: 2\n## SHCL format 3.0\n|-'
	'de18y|default-op-folds-later-in|set -|int\tsite("abc").port\t2\nint\tsite("9").host\t1\nint-default\tsite("abc")\t9\n|0|# site: abc  ## replaced by shcl when setting a default for site("abc"), 2026-10-04 00:15:00 PDT: not an int\nsite: 9\n\tport: 2\n\thost: 1\n## SHCL format 3.0\n|-'
)

declare -i nRun=0 nBad=0 n2x=0 nUsage=0

##	Review 20261014 item 7: a usage error ends with (see --help), unless it
##	says the fix itself (style-guide_ui-ux.md, Messages). Exit 1 is usage only,
##	so every exit 1 a row gets is checked, whatever the row itself pins, and a
##	new message can't slip past by having no row of its own. The rest say
##	their fix, each in its own words.
usageFixes=(
	'\(see --help\)$'
	'\(try --[a-z-]+=VALUE\)$'
	'; write it --[a-z-]+=VALUE$'
	'; drop --write to print, or pass a FILE$'
	'\. Pipe instead: shcl fmt '
	'\(expected UTF-8\)$'
	## explain points at itself, where the answer is.
	'\(shcl explain lists them all\)$'
)
fFindNoHelp(){   ## fFindNoHelp HITFILE WHAT STDERR: notes a last line naming no fix
	local last="${3%$'\n'}" re
	last="${last##*$'\n'}"
	for re in "${usageFixes[@]}"; do if [[ "${last}" =~ ${re} ]]; then return 0; fi; done
	printf '%s: %s\n' "$2" "${last}" >> "$1"
}

##	2.x wrote a line break as \n, a tab as \t and a backslash as \\. Since 3.0
##	a backslash is plain text, and the old forms still turned up in help and
##	output text that no gate read (review 20261007). A backslash then n or t
##	with no letter or digit after it, or two backslashes, reads as one of them,
##	while a path such as C:\temp\new does not. Output that holds one on purpose
##	is let through by content, each with its reason.
re2x='\\[nt]([^[:alnum:]]|$)|\\{2}'
allow2x=(
	## migrate keeps a 2.x backslash pair as written when the file doesn't say
	## it is 2.x (value-syntax.md, Migration).
	'"C:\\work"'
	'"C:\\a\nb", "D:\\c\nd"'
)
fFind2x(){   ## fFind2x HITFILE WHAT TEXT: notes each line of TEXT with a 2.x escape
	local line a
	[[ "$3" =~ ${re2x} ]] || return 0
	while IFS= read -r line; do
		## --json output, where these are JSON's own escapes.
		if [[ "${line}" == '{"'*'}' ]]; then continue; fi
		for a in "${allow2x[@]}"; do line="${line//"${a}"/}"; done
		if [[ "${line}" =~ ${re2x} ]]; then printf '%s: %s\n' "$2" "${line}" >> "$1"; fi
	done <<<"$3"
}

##	A row's status line goes out when the next row opens, so it covers every
##	binding.
for row in "${rows[@]}"; do
	IFS='|' read -r tid id argv stdinSpec wantRc wantOut wantErr wantFile <<<"${row}"
	fTest "${tid}" "${id}"
	argv="${argv//%F%/${tmpDir}/ok.shcl}"
	argv="${argv//%B2%/${tmpDir}/bad2.shcl}"
	argv="${argv//%B%/${tmpDir}/bad.shcl}"
	argv="${argv//%D%/${tmpDir}/adir}"
	argv="${argv//%P%/${tmpDir}/deep.shcl}"
	argv="${argv//%S%/${tmpDir}/baddef.shcl}"
	argv="${argv//%S1%/${tmpDir}/star1.shcl}"
	argv="${argv//%S2%/${tmpDir}/star2.shcl}"
	argv="${argv//%S3%/${tmpDir}/nobuild.shcl}"
	argv="${argv//%S4%/${tmpDir}/idxreq.shcl}"
	argv="${argv//%SF%/${tmpDir}/twoblocked.shcl}"
	argv="${argv//%S5%/${tmpDir}/cap10000.shcl}"
	argv="${argv//%S6%/${tmpDir}/cap10001.shcl}"
	argv="${argv//%S7%/${tmpDir}/hintschema.shcl}"
	argv="${argv//%S8%/${tmpDir}/rawdef.shcl}"
	argv="${argv//%S9%/${tmpDir}/commadesc.shcl}"
	argv="${argv//%SA%/${tmpDir}/rawvalschema.shcl}"
	argv="${argv//%SB%/${tmpDir}/seldefbad.shcl}"
	argv="${argv//%SC%/${tmpDir}/seldefok.shcl}"
	argv="${argv//%SD%/${tmpDir}/optdefbad.shcl}"
	argv="${argv//%SDT%/${tmpDir}/dtsecs.schema.shcl}"
	argv="${argv//%SME%/${tmpDir}/meta.schema.shcl}"
	argv="${argv//%FME%/${tmpDir}/meta.shcl}"
	argv="${argv//%FDT%/${tmpDir}/dtsecs.shcl}"
	argv="${argv//%SAN%/${tmpDir}/annot.schema.shcl}"
	argv="${argv//%SE%/${tmpDir}/optdefok.shcl}"
	argv="${argv//%SH%/${tmpDir}/optselbad.shcl}"
	argv="${argv//%SI%/${tmpDir}/optdefok2.shcl}"
	argv="${argv//%SJ%/${tmpDir}/optnodef.shcl}"
	argv="${argv//%SK%/${tmpDir}/nosel.shcl}"
	argv="${argv//%R%/${tmpDir}/rawval.shcl}"
	argv="${argv//%LV%/${tmpDir}/longval.shcl}"
	argv="${argv//%LE%/${tmpDir}/edgeval.shcl}"
	argv="${argv//%LR%/${tmpDir}/longrep.shcl}"
	argv="${argv//%LS%/${tmpDir}/longesc.shcl}"
	argv="${argv//%MK%/${tmpDir}/markval.shcl}"
	argv="${argv//%N%/${tmpDir}/nowrite/f.shcl}"
	argv="${argv//%X%/${tmpDir}/sel.shcl}"
	argv="${argv//%Q%/${tmpDir}/quote.shcl}"
	argv="${argv//%BA%/${tmpDir}/brarray.shcl}"
	argv="${argv//%SQ%/${tmpDir}/selcomma.shcl}"
	argv="${argv//%SPS%/${tmpDir}/sp/app.schema.shcl}"
	argv="${argv//%SPI%/${tmpDir}/sp/ind.shcl}"
	argv="${argv//%SPZ%/${tmpDir}/sp/zero.shcl}"
	argv="${argv//%SPF%/${tmpDir}/sp/fifo.shcl}"
	argv="${argv//%SPN%/${tmpDir}/sp/nul.shcl}"
	argv="${argv//%SPB%/${tmpDir}/sp/back\\slash.shcl}"
	argv="${argv//%SPW%/${tmpDir}/sp/share.shcl}"
	argv="${argv//%SPM%/${tmpDir}/sp/pagemap.shcl}"
	argv="${argv//%SPC%/${tmpDir}/sp/atcap.shcl}"
	argv="${argv//%SPO%/${tmpDir}/sp/overcap.shcl}"
	argv="${argv//%SPR%/${tmpDir}/sp/rawname.shcl}"
	argv="${argv//%SPU%/${tmpDir}/spurl.shcl}"
	argv="${argv//%SPG%/${tmpDir}/spgone.shcl}"
	argv="${argv//%SP%/${tmpDir}/sp/cfg.shcl}"
	argv="${argv//%SV%/${tmpDir}/missreq.shcl}"
	argv="${argv//%NV%/${tmpDir}/nlvalue.shcl}"
	argv="${argv//%NB%/${tmpDir}/nbname.shcl}"
	argv="${argv//%DN%/${tmpDir}/dotname.shcl}"
	argv="${argv//%SN%/${tmpDir}/dotschema.shcl}"
	argv="${argv//%SL%/${tmpDir}/nlschema.shcl}"
	argv="${argv//%SM%/${tmpDir}/nlfault.shcl}"
	argv="${argv//%SZ%/${tmpDir}/zwschema.shcl}"
	argv="${argv//%DL%/${tmpDir}/nldoc.shcl}"
	argv="${argv//%CB%/${tmpDir}/colbytes.shcl}"
	argv="${argv//%CR%/${tmpDir}/colcr.shcl}"
	argv="${argv//%SG%/${tmpDir}/range.shcl}"
	argv="${argv//%NC%/${tmpDir}/noncanon.shcl}"
	argv="${argv//%DG%/${tmpDir}/outofrange.shcl}"
	## %W% and %L% are rewritten in place, so each binding gets its own fresh
	## copy below.
	argv="${argv//%V3%/${tmpDir}/stamped.shcl}"
	argv="${argv//%NW%/${tmpDir}/newer.shcl}"
	argv="${argv//%V3I%/${tmpDir}/indstamped.shcl}"
	argv="${argv//%V3B%/${tmpDir}/bomstamped.shcl}"
	argv="${argv//%V03%/${tmpDir}/twostamps.shcl}"
	argv="${argv//%BN%/${tmpDir}/ownbanner.shcl}"
	argv="${argv//%FB%/${tmpDir}/bigfmt.shcl}"
	argv="${argv//%RF2%/${tmpDir}/rawfmt2.shcl}"
	argv="${argv//%RF3%/${tmpDir}/rawfmt3.shcl}"
	argv="${argv//%RFQ%/${tmpDir}/rawfmtq.shcl}"
	argv="${argv//%ML%/${tmpDir}/mlost.shcl}"
	argv="${argv//%MT%/${tmpDir}/migtie.shcl}"
	argv="${argv//%MN%/${tmpDir}/mignofinal.shcl}"
	argv="${argv//%MX%/${tmpDir}/miglonecr.shcl}"
	argv="${argv//%MY%/${tmpDir}/miglonecrcrlf.shcl}"
	argv="${argv//%MR%/${tmpDir}/migraw.shcl}"
	argv="${argv//%MV%/${tmpDir}/miglost2.shcl}"
	argv="${argv//%U2%/${tmpDir}/upgv2.shcl}"
	argv="${argv//%U2R%/${tmpDir}/upg2read.shcl}"
	argv="${argv//%UA%/${tmpDir}/upgamb.shcl}"
	argv="${argv//%UC%/${tmpDir}/upgclean.shcl}"
	argv="${argv//%SU%/${tmpDir}/unkey.shcl}"
	argv="${argv//%NA%/${tmpDir}/nonascii.shcl}"
	runIn=""
	if [[ "${argv}" == *%DD%* ]]; then
		runIn="${tmpDir}"
		argv="${argv//%DD%/-dash.shcl}"
	fi
	freshCopy=0
	if [[ "${argv}" == *%W%* ]]; then
		freshCopy=1
		argv="${argv//%W%/${tmpDir}/w.shcl}"
	fi
	freshBs=0
	if [[ "${argv}" == *%BS%* ]]; then
		freshBs=1
		argv="${argv//%BS%/${tmpDir}/bs.shcl}"
	fi
	freshBw=0
	if [[ "${argv}" == *%BW%* ]]; then
		freshBw=1
		argv="${argv//%BW%/${tmpDir}/bw.shcl}"
	fi
	freshKeep=0
	if [[ "${argv}" == *%K%* ]]; then
		freshKeep=1
		argv="${argv//%K%/${tmpDir}/created.shcl}"
	fi
	freshKeepLost=0
	if [[ "${argv}" == *%KL%* ]]; then
		freshKeepLost=1
		argv="${argv//%KL%/${tmpDir}/created.shcl}"
	fi
	freshKeepElem=0
	if [[ "${argv}" == *%KE%* ]]; then
		freshKeepElem=1
		argv="${argv//%KE%/${tmpDir}/created.shcl}"
	fi
	freshKeepGap=0
	if [[ "${argv}" == *%KG%* ]]; then
		freshKeepGap=1
		argv="${argv//%KG%/${tmpDir}/created.shcl}"
	fi
	freshKeepFold=0
	if [[ "${argv}" == *%KF%* ]]; then
		freshKeepFold=1
		argv="${argv//%KF%/${tmpDir}/created.shcl}"
	fi
	freshKeepCrlf=0
	if [[ "${argv}" == *%KM%* ]]; then
		freshKeepCrlf=1
		argv="${argv//%KM%/${tmpDir}/created.shcl}"
	fi
	freshKeepLf=0
	if [[ "${argv}" == *%KN%* ]]; then
		freshKeepLf=1
		argv="${argv//%KN%/${tmpDir}/created.shcl}"
	fi
	freshKeepRaw=0
	if [[ "${argv}" == *%KR%* ]]; then
		freshKeepRaw=1
		argv="${argv//%KR%/${tmpDir}/created.shcl}"
	fi
	freshKeepTail=0
	if [[ "${argv}" == *%KT%* ]]; then
		freshKeepTail=1
		argv="${argv//%KT%/${tmpDir}/created.shcl}"
	fi
	freshKeepTailLf=0
	if [[ "${argv}" == *%KU%* ]]; then
		freshKeepTailLf=1
		argv="${argv//%KU%/${tmpDir}/created.shcl}"
	fi
	freshMigCrlf=0
	if [[ "${argv}" == *%MC%* ]]; then
		freshMigCrlf=1
		argv="${argv//%MC%/${tmpDir}/created.shcl}"
	fi
	freshMigSrc=""
	if [[ "${argv}" == *%MNW%* ]]; then
		freshMigSrc=mignofinal
		argv="${argv//%MNW%/${tmpDir}/created.shcl}"
	elif [[ "${argv}" == *%MXW%* ]]; then
		freshMigSrc=miglonecr
		argv="${argv//%MXW%/${tmpDir}/created.shcl}"
	elif [[ "${argv}" == *%MRW%* ]]; then
		freshMigSrc=migraw
		argv="${argv//%MRW%/${tmpDir}/created.shcl}"
	elif [[ "${argv}" == *%LEW%* ]]; then
		freshMigSrc=listempty
		argv="${argv//%LEW%/${tmpDir}/created.shcl}"
	elif [[ "${argv}" == *%ARW%* ]]; then
		freshMigSrc=arrayraw
		argv="${argv//%ARW%/${tmpDir}/created.shcl}"
	elif [[ "${argv}" == *%U2W%* ]]; then
		freshMigSrc=upgv2
		argv="${argv//%U2W%/${tmpDir}/created.shcl}"
	elif [[ "${argv}" == *%UAW%* ]]; then
		freshMigSrc=upgamb
		argv="${argv//%UAW%/${tmpDir}/created.shcl}"
	elif [[ "${argv}" == *%UPW%* ]]; then
		freshMigSrc=upgcut
		argv="${argv//%UPW%/${tmpDir}/created.shcl}"
	elif [[ "${argv}" == *%NWW%* ]]; then
		freshMigSrc=newer
		argv="${argv//%NWW%/${tmpDir}/created.shcl}"
	fi
	freshCreate=0
	if [[ "${argv}" == *%C%* ]]; then
		freshCreate=1
		argv="${argv//%C%/${tmpDir}/created.shcl}"
	fi
	freshLong=0
	if [[ "${argv}" == *%L%* ]]; then
		freshLong=1
		argv="${argv//%L%/${tmpDir}/${longName}}"
	fi
	freshWide=0
	if [[ "${argv}" == *%LW%* ]]; then
		freshWide=1
		argv="${argv//%LW%/${tmpDir}/${wideName}}"
	fi
	argv="${argv//%T%/${tmpDir}/tree.shcl}"
	argv="${argv//%LS%/$'\xc5\xbf'}"
	argv="${argv//%F2%/${tmpDir}/two.shcl}"
	argv="${argv//%FD%/${tmpDir}/dup.shcl}"
	argv="${argv//%M%/${tmpDir}/not-there.shcl}"
	## A device that is always full exists on linux and not on windows; the
	## rows that need one are skipped out loud rather than passing vacuously.
	## On windows the msys layer answers for /dev/full and takes the write, and
	## a closed stdout is an invalid handle each runtime reports its own way, so
	## those rows are POSIX rows and say so there. The unwritable directory is
	## an ACL deny there instead of a chmod.
	if [[ "${stdinSpec}" == @full* && ! -w /dev/full ]]; then
		##	Under the gate a skip is a failure, the way the other gates read it:
		##	these rows are the only cover a full-disk write has, and a runner
		##	that quietly loses /dev/full would report OK forever. On windows the
		##	row is skipped a line further down, which is a platform fact rather
		##	than a missing device.
		if [[ -n "${SHCL_GATE_STRICT:-}" && "${onWindows}" == 0 ]]; then
			echo "cli-regress: ${id}: no /dev/full here and the gate requires it" >&2; nBad+=1; continue
		fi
		echo "cli-regress: skipping ${id} (no /dev/full here)"
		echo "cli-regress ${id}" >> "${SHCL_GATE_SKIPS:-/dev/null}"
		fTestSkip; continue
	fi
	if [[ "${onWindows}" == 1 && ( "${stdinSpec}" == @full* || "${stdinSpec}" == @memcap || "${stdinSpec}" == @closedout || "${stdinSpec}" == @wronlyin || "${stdinSpec}" == @appear || "${stdinSpec}" == @change || "${stdinSpec}" == @fifo || "${stdinSpec}" == @dir || "${stdinSpec}" == @gone || "${argv}" == *%XF%* || "${argv}" == *"${tmpDir}/sp/zero"* || "${argv}" == *"${tmpDir}/sp/fifo"* || "${argv}" == *"${tmpDir}/sp/back"* ) ]]; then
		echo "cli-regress: skipping ${id} (POSIX fixture; not judged on windows)"
		fTestSkip; continue
	fi
	##	Linux has the page map; another POSIX system may not.
	if [[ "${onWindows}" == 0 && "${argv}" == *"${tmpDir}/sp/pagemap"* && ! -r /proc/self/pagemap ]]; then
		if [[ -n "${SHCL_GATE_STRICT:-}" && "$(uname -s)" == Linux ]]; then
			echo "cli-regress: ${id}: no /proc/self/pagemap here and the gate requires it" >&2; nBad+=1; continue
		fi
		echo "cli-regress: skipping ${id} (no /proc/self/pagemap here)"
		echo "cli-regress ${id}" >> "${SHCL_GATE_SKIPS:-/dev/null}"
		fTestSkip; continue
	fi
	if [[ "${onWindows}" == 0 && "${argv}" == *"${tmpDir}/sp/share.shcl"* ]]; then
		echo "cli-regress: skipping ${id} (windows fixture; not judged here)"
		fTestSkip; continue
	fi
	##	A developer box may run as an account the deny does not bind; the hosted
	##	job may not, since the row is the only cover the windows fix has.
	if [[ "${argv}" == *"${tmpDir}/nowrite/"* && "${nowriteHeld}" == 0 ]]; then
		if [[ -z "${WINRUN_PARTIAL:-}" ]]; then
			echo "cli-regress: ${id}: the directory deny did not hold, so the row cannot be judged" >&2; nBad+=1; continue
		fi
		echo "cli-regress: skipping ${id} (the directory deny does not bind this account)"
		fTestSkip; continue
	fi
	xfArgv=0; [[ "${argv}" == *%XF%* ]] && xfArgv=1
	argv="${argv//%XF%/$'\xff'}"
	read -r -a args <<<"${argv}"
	for k in "${!args[@]}"; do
		if [[ "${args[k]}" == "%E%" ]]; then args[k]=""; fi
		if [[ "${args[k]}" == "%DB%" ]]; then args[k]=$'--default=q\nr'; fi
		if [[ "${args[k]}" == "%NLSET%" ]]; then args[k]=$'--set="x\ny"=5'; fi
	done
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		## migrate and upgrade --write keep the original beside the file, and
		## refuse when a backup from the last binding's run is still there.
		rm -f "${tmpDir}"/{w,bs,bw,created}_backup_*
		((freshCopy)) && cp "${tmpDir}/sugar.shcl" "${tmpDir}/w.shcl"
		((freshBs)) && cp "${tmpDir}/bsrc.shcl" "${tmpDir}/bs.shcl"
		((freshBw)) && cp "${tmpDir}/brsrc.shcl" "${tmpDir}/bw.shcl"
		((freshLong)) && printf 'k: 1\n' > "${tmpDir}/${longName}"
		((freshWide)) && printf 'k: 1\n' > "${tmpDir}/${wideName}"
		((freshCreate)) && rm -f "${tmpDir}/created.shcl"
		((freshKeep)) && cp "${tmpDir}/keepsrc.shcl" "${tmpDir}/created.shcl"
		((freshKeepLost)) && cp "${tmpDir}/keeplost.shcl" "${tmpDir}/created.shcl"
		((freshKeepElem)) && cp "${tmpDir}/keepelem.shcl" "${tmpDir}/created.shcl"
		((freshKeepGap)) && cp "${tmpDir}/keepgap.shcl" "${tmpDir}/created.shcl"
		((freshKeepFold)) && cp "${tmpDir}/keepfold.shcl" "${tmpDir}/created.shcl"
		((freshKeepCrlf)) && cp "${tmpDir}/keepcrlf.shcl" "${tmpDir}/created.shcl"
		((freshKeepLf)) && cp "${tmpDir}/keeplf.shcl" "${tmpDir}/created.shcl"
		((freshKeepRaw)) && cp "${tmpDir}/keepraw.shcl" "${tmpDir}/created.shcl"
		((freshKeepTail)) && cp "${tmpDir}/keeptail.shcl" "${tmpDir}/created.shcl"
		((freshKeepTailLf)) && cp "${tmpDir}/keeptaillf.shcl" "${tmpDir}/created.shcl"
		((freshMigCrlf)) && cp "${tmpDir}/migcrlf.shcl" "${tmpDir}/created.shcl"
		[[ -n "${freshMigSrc}" ]] && cp "${tmpDir}/${freshMigSrc}.shcl" "${tmpDir}/created.shcl"
		[[ "${freshMigSrc}" == upg* ]] && fPin2x "${tmpDir}/created.shcl"
		if [[ -n "${runIn}" ]]; then cli="$(realpath -- "${cli}")"; cd -- "${runIn}"; fi
		run=("${cli}" "${args[@]}")
		if ((xfArgv)); then printf '%s\0' "${run[@]}" >"${tmpDir}/argv"; run=("${BASH}" "${tmpDir}/argv-exec" "${tmpDir}/argv"); fi
		rc=0
		case "${stdinSpec}" in
			@closedin)  timeout "${rowSecs}" "${run[@]}" >"${tmpDir}/out" 2>"${tmpDir}/err" 0<&- || rc=$? ;;
			@wronlyin)  timeout "${rowSecs}" "${run[@]}" >"${tmpDir}/out" 2>"${tmpDir}/err" 0>>"${tmpDir}/wronly" || rc=$? ;;
			@closedout) timeout "${rowSecs}" "${run[@]}" 2>"${tmpDir}/err" >&- || rc=$?; : >"${tmpDir}/out" ;;
			@fullout)   timeout "${rowSecs}" "${run[@]}" 2>"${tmpDir}/err" >/dev/full || rc=$?; : >"${tmpDir}/out" ;;
			@fullerr)   timeout "${rowSecs}" "${run[@]}" >"${tmpDir}/out" 2>/dev/full || rc=$?; : >"${tmpDir}/err" ;;
			-)          timeout "${rowSecs}" "${run[@]}" >"${tmpDir}/out" 2>"${tmpDir}/err" </dev/null || rc=$? ;;
			@asciilocale) PYTHONIOENCODING=ascii LC_ALL=C timeout "${rowSecs}" "${run[@]}" >"${tmpDir}/out" 2>"${tmpDir}/err" </dev/null || rc=$? ;;
			@memcap)    (ulimit -v 2000000; exec timeout "${rowSecs}" "${run[@]}") >"${tmpDir}/out" 2>"${tmpDir}/err" </dev/null || rc=$? ;;
			## The file turns up while the command waits on stdin: once it is
			## reading the ops, so the create has already been decided.
			## @change: the file is there first and changes during the wait.
			## The notice used to say when; a pipe gets none since
			## 2026100717500018. A write of more script comments than any pipe
			## holds returns only once the command is reading them. It goes by
			## printf: uutils cat (Ubuntu 26.04's cat) grows the pipe to
			## pipe-max-size first, 1 MiB, so the whole fill sat in the pipe and
			## the change beat the command's read of the file. @fifo: the
			## file is there first and turns into a FIFO during the wait, which
			## nothing writes to, and it goes before the next row. @dir: the
			## same with a folder. @gone: the file is there first and is removed.
			@appear|@change|@fifo|@dir|@gone)
				[[ "${stdinSpec}" != @appear ]] && printf 'a: 1\n' >"${tmpDir}/created.shcl"
				rm -f "${tmpDir}/in.fifo"; mkfifo "${tmpDir}/in.fifo"
				timeout "${rowSecs}" "${run[@]}" >"${tmpDir}/out" 2>"${tmpDir}/err" <"${tmpDir}/in.fifo" &
				appearPid=$!
				exec {fifoFd}>"${tmpDir}/in.fifo"
				## A subshell, so a command that quits early can't SIGPIPE this one.
				( printf '%s' "${opsFill}" >&"${fifoFd}" ) || true
				if [[ "${stdinSpec}" == @change ]]; then
					printf 'a: 1\nb: 2\n' >"${tmpDir}/created.shcl"
				elif [[ "${stdinSpec}" == @fifo ]]; then
					rm -f "${tmpDir}/created.shcl"; mkfifo "${tmpDir}/created.shcl"
				elif [[ "${stdinSpec}" == @dir ]]; then
					rm -f "${tmpDir}/created.shcl"; mkdir "${tmpDir}/created.shcl"
				elif [[ "${stdinSpec}" == @gone ]]; then
					rm -f "${tmpDir}/created.shcl"
				else
					printf 'b: 2\n' >"${tmpDir}/created.shcl"
				fi
				( printf 'int\tk\t1\n' >&"${fifoFd}" ) || true
				exec {fifoFd}>&-
				wait "${appearPid}" || rc=$?
				[[ "${stdinSpec}" == @fifo ]] && rm -f "${tmpDir}/created.shcl"
				[[ "${stdinSpec}" == @dir ]] && { rmdir "${tmpDir}/created.shcl" || true; }
				;;
			*)          printf '%b' "${stdinSpec}" | timeout "${rowSecs}" "${run[@]}" >"${tmpDir}/out" 2>"${tmpDir}/err" || rc=$? ;;
		esac
		cd -- "${startDir}"
		nRun+=1
		scanOut=""; IFS= read -r -d '' scanOut <"${tmpDir}/out" || true
		scanErr=""; IFS= read -r -d '' scanErr <"${tmpDir}/err" || true
		fFind2x "${tmpDir}/esc2x-out" "${tid} ${id} [${name}] stdout" "${scanOut}"
		fFind2x "${tmpDir}/esc2x-out" "${tid} ${id} [${name}] stderr" "${scanErr}"
		n2x+=1
		if ((rc == 1)) && [[ "${stdinSpec}" != @fullerr ]]; then
			fFindNoHelp "${tmpDir}/nohelp-out" "${tid} ${id} [${name}]" "${scanErr}"
			usageLast="${scanErr%$'\n'}"; printf '%s %s\t%s\n' "${tid}" "${id}" "${usageLast##*$'\n'}" >> "${tmpDir}/usage-${name}"
			nUsage+=1
		fi
		if ((rc == 124 && wantRc != 124)); then
			echo "cli-regress: ${id} [${name}]: timed out after ${rowSecs} s" >&2; nBad+=1; continue
		fi
		if ((rc != wantRc)); then
			echo "cli-regress: ${id} [${name}]: exit ${rc}, expected ${wantRc}" >&2; nBad+=1; continue
		fi
		##	read -d '' and printf -v keep every byte, trailing newlines included,
		##	which $(...) would drop on both sides.
		if [[ "${wantOut}" != "-" ]]; then
			gotOut=""; IFS= read -r -d '' gotOut <"${tmpDir}/out" || true
			printf -v expOut '%b' "${wantOut}"
			if [[ "${gotOut}" != "${expOut}" ]]; then
				echo "cli-regress: ${id} [${name}]: stdout ${gotOut@Q}, expected ${expOut@Q}" >&2; nBad+=1; continue
			fi
		fi
		if [[ -n "${wantFile}" && "${wantFile}" != "-" ]]; then
			gotFile=""
			if [[ -e "${tmpDir}/created.shcl" ]]; then IFS= read -r -d '' gotFile <"${tmpDir}/created.shcl" || true; fi
			printf -v expFile '%b' "${wantFile}"
			if [[ "${gotFile}" != "${expFile}" ]]; then
				echo "cli-regress: ${id} [${name}]: created file ${gotFile@Q}, expected ${expFile@Q}" >&2; nBad+=1; continue
			fi
		fi
		if [[ "${wantErr}" != "-" ]]; then
			gotErr="$(cat -- "${tmpDir}/err")"
			if [[ "${wantErr}" == =* ]]; then
				IFS= read -r -d '' gotErr <"${tmpDir}/err" || true
				printf -v expErr '%b' "${wantErr#=}"
				if [[ "${gotErr}" != "${expErr}" ]]; then
					echo "cli-regress: ${id} [${name}]: stderr ${gotErr@Q}, expected ${expErr@Q}" >&2; nBad+=1
				fi
			elif [[ "${wantErr}" == !* ]]; then
				if grep -qE -- "${wantErr#!}" <<<"${gotErr}"; then
					echo "cli-regress: ${id} [${name}]: stderr ${gotErr@Q} matches /${wantErr#!}/" >&2; nBad+=1
				fi
			elif ! grep -qE -- "${wantErr}" <<<"${gotErr}"; then
				echo "cli-regress: ${id} [${name}]: stderr ${gotErr@Q} does not match /${wantErr}/" >&2; nBad+=1
			fi
		fi
	done
done

## Review 20261007: 2.x escape forms in what the rows print, every binding,
## stdout and stderr, whatever the row itself checks.
## Rows a platform cannot judge are skipped before they run, so the floor is
## half the rows rather than all of them.
fTest ddrkm output-no-2x-escapes
if ((n2x * 2 < ${#rows[@]})); then
	echo "cli-regress: output-no-2x-escapes: only ${n2x} row run(s) scanned for ${#rows[@]} row(s)" >&2; nBad+=1
fi
if [[ -s "${tmpDir}/esc2x-out" ]]; then
	while IFS= read -r hit; do
		echo "cli-regress: output-no-2x-escapes: ${hit}" >&2; nBad+=1
	done <"${tmpDir}/esc2x-out"
fi

## Review 20261014 item 7, over the rows above.
fTest ddycc usage-errors-name-a-fix
if ((nUsage == 0)); then
	echo "cli-regress: usage-errors-name-a-fix: no row exited 1" >&2; nBad+=1
fi
if [[ -s "${tmpDir}/nohelp-out" ]]; then
	while IFS= read -r hit; do
		echo "cli-regress: usage-errors-name-a-fix: ${hit}" >&2; nBad+=1
	done <"${tmpDir}/nohelp-out"
fi

## 2026101407100006: the style guide says the help lists every refused
## combination, and --unit and --decimal were refused without being listed.
## Each refusal a row gets that names two options has to be an entry in the
## help's "Also refused" list naming them all. Two type options, or one option
## given two values, are the general sentence after the list. The five edit
## options share one list, which the entries call --set.
fTest ddyde help-lists-refusals
typeOpts=' --int --float --bool --datetime --string --raw --rawinfo --duration --size '
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	refused="$("${cli}" help 2>/dev/null </dev/null | sed -n '/also refused:$/,/^Two options that ask/p' | sed -n 's/^  //p' || true)"
	mapfile -t entries <<<"${refused}"
	if ((${#entries[@]} < 10)) || [[ ! -s "${tmpDir}/usage-${name}" ]]; then
		echo "cli-regress: help-lists-refusals [${name}]: ${#entries[@]} refused entries, or no row exited 1" >&2; nBad+=1; continue
	fi
	nPairs=0
	while IFS=$'\t' read -r where msg; do
		msg="${msg% (see --help)}"
		[[ "${msg}" =~ ^--[a-z0-9-]+(=[a-z0-9]+)?\ (needs|is\ only\ meaningful\ with|cannot\ be\ combined\ with|has\ no)\  ]] || continue
		mapfile -t toks < <(grep -oE -- '--[a-z0-9-]+(=[a-z0-9]+)?' <<<"${msg}" | sed -E 's/^--(set-literal-default|set-literal|set-default|remove)$/--set/')
		((${#toks[@]} >= 2)) || continue
		if [[ "${toks[0]%%=*}" == "${toks[1]%%=*}" ]]; then continue; fi
		if [[ "${typeOpts}" == *" ${toks[0]} "* && "${typeOpts}" == *" ${toks[1]} "* ]]; then continue; fi
		nPairs=$((nPairs + 1)); nRun+=1
		found=0
		for e in "${entries[@]}"; do
			have=" $(grep -oE -- '--[a-z0-9-]+(=[a-z0-9]+)?' <<<"${e}" | xargs || true) "
			all=1
			for t in "${toks[@]}"; do [[ "${have}" == *" ${t} "* ]] || all=0; done
			if ((all)); then found=1; break; fi
		done
		if ((found == 0)); then
			echo "cli-regress: help-lists-refusals [${name}]: ${where}: '${msg}' is refused and no entry in the help's refused list names ${toks[*]}" >&2; nBad+=1
		fi
	done < "${tmpDir}/usage-${name}"
	if ((nPairs < 8)); then
		echo "cli-regress: help-lists-refusals [${name}]: only ${nPairs} refused pair(s) found in the rows" >&2; nBad+=1
	fi
done

## 2026101407100006: what the help says these do, each run by a row:
## remove-wildcard-takes-all, ops-raw-info-as-written, migrate-taken,
## set-print-says-canonical and flag-nothing-missing-int.
fTest ddydf help-says
helpSays=(
	'--remove=PATH (same) delete every field the path matches'
	"A raw op's INFO is taken as written"
	'When that name is taken, they write nothing and exit 8'
	'Without --layer, a note on stderr says so'
	'flag prints the value when the read is Good, an empty line when it is Empty'
)
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	text="$("${cli}" help 2>/dev/null </dev/null | tr -s ' \n' '  ' || true)"
	for s in "${helpSays[@]}"; do
		nRun+=1
		[[ "${text}" == *"${s}"* ]] || { echo "cli-regress: help-says [${name}]: the help does not say: ${s}" >&2; nBad+=1; }
	done
done

## 20260817 item 28: a bare run printed the help and exited 1, -v was refused
## while -V worked, and set sat on stdin saying nothing. Checked against help
## and -V rather than a spelling, since the version moves every release. The
## stdin notice is checked after these.
fTest dd5h3 bare-and-short-v
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	for pair in "|help" "-v|-V"; do
		IFS='|' read -r mine ref <<<"${pair}"
		rc=0; "${cli}" ${mine:+"${mine}"} >"${tmpDir}/out" 2>"${tmpDir}/err" </dev/null || rc=$?
		"${cli}" "${ref}" >"${tmpDir}/ref" 2>/dev/null </dev/null || true
		nRun+=1
		if [[ "${rc}" != 0 || -s "${tmpDir}/err" ]] || ! cmp -s "${tmpDir}/out" "${tmpDir}/ref"; then
			echo "cli-regress: bare-and-short-v [${name}]: 'shcl ${mine}' exit ${rc}, expected 0 and the stdout of 'shcl ${ref}'" >&2; nBad+=1
		fi
	done
done
## 20260928 item 9: several informational flags in one run each print once,
## in the order asked, with one blank line before, between and after. The
## first one used to win and the rest were dropped. --about opens with the
## version line, so it covers --version, and a repeat prints once. Built from
## each flag's own output, since the version moves every release.
fTest dd853 info-flags-in-order
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	"${cli}" --version >"${tmpDir}/v" 2>/dev/null </dev/null || true
	"${cli}" --donate >"${tmpDir}/d" 2>/dev/null </dev/null || true
	"${cli}" help get >"${tmpDir}/g" 2>/dev/null </dev/null || true
	{ printf '\n'; cat "${tmpDir}/v" "${tmpDir}/d"; } >"${tmpDir}/want1"
	## Help less its last byte. BSD head has no -c -1.
	g="$(cat "${tmpDir}/g"; echo .)"
	{ printf '%s' "${g%?.}"; cat "${tmpDir}/d"; } >"${tmpDir}/want2"
	for pair in "--version --donate|want1" "help get --donate|want2" "get --help --donate|want2"; do
		IFS='|' read -r argv want <<<"${pair}"
		read -r -a args <<<"${argv}"
		rc=0; "${cli}" "${args[@]}" >"${tmpDir}/out" 2>"${tmpDir}/err" </dev/null || rc=$?
		nRun+=1
		if [[ "${rc}" != 0 || -s "${tmpDir}/err" ]] || ! cmp -s "${tmpDir}/out" "${tmpDir}/${want}"; then
			echo "cli-regress: info-flags-in-order [${name}]: 'shcl ${argv}' exit ${rc}, or its stdout is not each output once, in order" >&2; nBad+=1
		fi
	done
done
fTest dd854 info-about-covers-version
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	"${cli}" --about >"${tmpDir}/a" 2>/dev/null </dev/null || true
	"${cli}" --donate >"${tmpDir}/d" 2>/dev/null </dev/null || true
	for pair in "--about --version|a" "--version --about|a" "-V --about -v|a" "--donate --donate|d"; do
		IFS='|' read -r argv want <<<"${pair}"
		read -r -a args <<<"${argv}"
		rc=0; "${cli}" "${args[@]}" >"${tmpDir}/out" 2>"${tmpDir}/err" </dev/null || rc=$?
		nRun+=1
		if [[ "${rc}" != 0 || -s "${tmpDir}/err" ]] || ! cmp -s "${tmpDir}/out" "${tmpDir}/${want}"; then
			echo "cli-regress: info-about-covers-version [${name}]: 'shcl ${argv}' exit ${rc}, expected the stdout of one '${want}' output" >&2; nBad+=1
		fi
	done
done
## 2026102416250100: --version is the version line, then the copyright line,
## and --about opens with the same two. It was the version line alone.
fTest der1c version-then-copyright
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	rc=0; "${cli}" --version >"${tmpDir}/v" 2>"${tmpDir}/err" </dev/null || rc=$?
	"${cli}" --about >"${tmpDir}/a" 2>/dev/null </dev/null || true
	nRun+=1
	if [[ "${rc}" != 0 || -s "${tmpDir}/err" ]] \
		|| [[ "$(wc -l <"${tmpDir}/v" | tr -d ' ')" != 2 ]] \
		|| ! sed -n 1p "${tmpDir}/v" | grep -Eq '^shcl v[0-9][^ ]*( build [0-9a-z]+( \([0-9]{4}-[0-9]{2}-[0-9]{2}\))?)?$' \
		|| [[ "$(sed -n 2p "${tmpDir}/v")" != "Copyright © "* ]] \
		|| [[ "$(sed -n 2,3p "${tmpDir}/a")" != "$(cat "${tmpDir}/v")" ]]; then
		echo "cli-regress: version-then-copyright [${name}]: 'shcl --version' exit ${rc}, expected the version line, then the copyright line that --about opens with" >&2; nBad+=1
	fi
done
## The notice went out whatever stdin was until 2026100717500018, so a script
## piping ops in got it on every run. Only a terminal gets it now.
#fTest dd52a set-stdin-notice
#for b in "${bindings[@]}"; do
#	name="${b%%|*}"; cli="${b#*|}"
#	rc=0; "${cli}" set "${tmpDir}/ok.shcl" >/dev/null 2>"${tmpDir}/err" </dev/null || rc=$?
#	nRun+=1
#	gotErr=""; IFS= read -r -d '' gotErr <"${tmpDir}/err" || true
#	if [[ "${rc}" != 0 || "${gotErr}" != $'shcl: reading write-ops from stdin (one op per line, tab-separated; end with EOF)\n' ]]; then
#		echo "cli-regress: set-stdin-notice [${name}]: exit ${rc}, stderr ${gotErr@Q}" >&2; nBad+=1
#	fi
#done
fTest ddp1k set-stdin-no-notice
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	for how in null pipe; do
		rc=0
		if [[ "${how}" == null ]]; then "${cli}" set "${tmpDir}/ok.shcl" >/dev/null 2>"${tmpDir}/err" </dev/null || rc=$?
		else printf 'int\tx\t1\n' | "${cli}" set "${tmpDir}/ok.shcl" >/dev/null 2>"${tmpDir}/err" || rc=$?; fi
		nRun+=1
		if [[ "${rc}" != 0 || -s "${tmpDir}/err" ]]; then
			echo "cli-regress: set-stdin-no-notice [${name}]: stdin from ${how}, exit ${rc}, stderr $(cat -- "${tmpDir}/err")" >&2; nBad+=1
		fi
	done
done
## At a terminal the notice is what keeps the wait from reading as a hang. The
## terminal gets EOF before the command starts, so the ops script is empty.
fTest ddp1m set-stdin-notice-terminal
if [[ "${onWindows}" == 1 ]] || ! command -v python3 >/dev/null 2>&1; then
	echo "cli-regress: skipping set-stdin-notice-terminal (needs python3 and a POSIX terminal)"
	fTestSkip
else
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		rc=0
		python3 -c '
import os, subprocess, sys
master, slave = os.openpty()
os.write(master, b"\x04")
sys.exit(subprocess.run(sys.argv[1:], stdin=slave, stdout=subprocess.DEVNULL, timeout=60).returncode)
' "${cli}" set "${tmpDir}/ok.shcl" 2>"${tmpDir}/err" </dev/null || rc=$?
		nRun+=1
		gotErr=""; IFS= read -r -d '' gotErr <"${tmpDir}/err" || true
		if [[ "${rc}" != 0 || "${gotErr}" != $'shcl: reading write-ops from stdin (one op per line, tab-separated; end with EOF)\n' ]]; then
			echo "cli-regress: set-stdin-notice-terminal [${name}]: exit ${rc}, stderr ${gotErr@Q}" >&2; nBad+=1
		fi
	done
fi

## 2026122017440803: a parent can hand down a stdin pipe it set O_NONBLOCK on, and Python acted on the part that had arrived at exit 0, or threw a traceback when nothing had. Reading it all or exit 8 with nothing done both pass, since Rust and C refuse (2026122017441720). The rest is written once the CLI has taken the first part, so a CLI that stops at its first read always fails here.
fTest dgy20 stdin-nonblocking-pipe
if [[ "${onWindows}" == 1 ]] || ! command -v python3 >/dev/null 2>&1; then
	echo "cli-regress: skipping stdin-nonblocking-pipe (needs python3 and POSIX pipes)"
	fTestSkip
else
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		rc=0
		python3 -c '
import fcntl, os, subprocess, sys, termios, threading, time, array
cli, f = sys.argv[1], sys.argv[2]
for case, argv, first, rest in (
	("fmt", ["fmt", "-"], b"a: 1\n", b"b: two\n"),
	("fmt-late", ["fmt", "-"], b"", b"a: 1\nb: two\n"),
	("set-write", ["set", "--write", f], b"int\ta\t5\n", b"int\tb\t6\n"),
):
	with open(f, "wb") as h:
		h.write(b"a: 1\nb: 2\n")
	r, w = os.pipe()
	fcntl.fcntl(r, fcntl.F_SETFL, fcntl.fcntl(r, fcntl.F_GETFL) | os.O_NONBLOCK)
	os.write(w, first)
	p = subprocess.Popen([cli] + argv, stdin=r, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
	def feed():
		left = array.array("i", [1])
		end = time.monotonic() + 20
		while first and left[0] and time.monotonic() < end:
			fcntl.ioctl(r, termios.FIONREAD, left)
			time.sleep(0.02)
		time.sleep(0.3)
		try:
			os.write(w, rest)
		except BrokenPipeError:
			pass
		os.close(w)
	t = threading.Thread(target=feed)
	t.start()
	try:
		out, err = p.communicate(timeout=60)
	except subprocess.TimeoutExpired:
		p.kill()
		out, err = p.communicate()
	t.join()
	os.close(r)
	got = open(f, "rb").read()
	whole = b"a: 5" in got and b"b: 6" in got if case == "set-write" else b"b: two" in out
	refused = p.returncode == 8 and got == b"a: 1\nb: 2\n" and not out and err and b"Traceback" not in err
	if not (p.returncode == 0 and whole or refused):
		print("%s: exit %s, stdout %r, file %r, stderr %r" % (case, p.returncode, out[:80], got, err[-200:]))
		sys.exit(1)
' "${cli}" "${tmpDir}/nb.shcl" >"${tmpDir}/out" 2>&1 </dev/null || rc=$?
		nRun+=1
		if [[ "${rc}" != 0 ]]; then
			echo "cli-regress: stdin-nonblocking-pipe [${name}]: $(head -c 400 "${tmpDir}/out")" >&2; nBad+=1
		fi
	done
fi

## 2026122118380600: a stdin that gave some bytes was attached, so an error after them is a failed read, exit 8 with nothing done. EBADF there read as the end or as an empty document, at exit 0. EBADF on the first read is still a stdin that was never attached, and EINVAL never is.
fTest dgypk stdin-error-midway
if [[ "${onWindows}" == 1 ]]; then
	echo "cli-regress: skipping stdin-error-midway (strace fixture)"
	fTestSkip
elif ! command -v strace >/dev/null 2>&1; then
	if [[ -n "${SHCL_GATE_STRICT:-}" && "$(uname -s)" == Linux ]]; then
		echo "cli-regress: stdin-error-midway: no strace here and the gate requires it" >&2; nBad+=1
	fi
	echo "cli-regress: skipping stdin-error-midway (no strace here)"
	echo "cli-regress stdin-error-midway" >> "${SHCL_GATE_SKIPS:-/dev/null}"
	fTestSkip
else
	midDir="${tmpDir}/midway"; mkdir "${midDir}"
	for ((i = 0; i < 9000; i++)); do printf 'key_%05d: value_%05d\n' "${i}" "${i}"; done > "${midDir}/doc"
	for ((i = 0; i < 9000; i++)); do printf 'int\tkey_%05d\t%d\n' "${i}" "${i}"; done > "${midDir}/ops"
	## fMidway STDIN ERROR WHEN ARG...   strace fails that read of stdin. musl's stdio reads through readv.
	fMidway(){
		local in="$1" err="$2" when="$3"; shift 3
		printf 'a: 1\n' > "${midDir}/f.shcl"
		rc=0
		# shellcheck disable=SC2094  ## -P names the file for strace, which doesn't write it
		(cd -- "${midDir}" && strace -f -qq -o /dev/null -P "${midDir}/${in}" -e trace=read,readv -e inject="read,readv:error=${err}:when=${when}" \
			timeout -s KILL 60 "${cli}" "$@" < "${midDir}/${in}" > "${midDir}/out" 2> "${midDir}/err") || rc=$?
	}
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="$(realpath -- "${b#*|}")"
		for run in "doc EBADF 2 fmt -" "doc EBADF 2 fmt --layer=- f.shcl" "ops EBADF 2 set --write f.shcl" "doc EINVAL 1 fmt -" "ops EINVAL 1 set --write f.shcl"; do
			# shellcheck disable=SC2086  ## the words are meant to split
			fMidway ${run}
			nRun+=1
			if [[ "${rc}" != 8 || -s "${midDir}/out" || "$(cat -- "${midDir}/f.shcl")" != "a: 1" || "$(head -c 7 "${midDir}/err")" != "stdin: " ]]; then
				echo "cli-regress: stdin-error-midway [${name}]: ${run}: exit ${rc}, $(wc -c < "${midDir}/out") bytes out, stderr $(head -c 200 "${midDir}/err")" >&2; nBad+=1
			fi
		done
		fMidway doc EBADF 1+ fmt -
		nRun+=1
		if [[ "${rc}" != 0 || "$(cat -- "${midDir}/out")" != "## SHCL format 3.0" || -s "${midDir}/err" ]]; then
			echo "cli-regress: stdin-error-midway [${name}]: a stdin that was never attached: exit ${rc}, stderr $(head -c 200 "${midDir}/err")" >&2; nBad+=1
		fi
	done
fi

## 2026122111521502: unbuffered, Python dropped what a short stdout write left over, at exit 0. A pipe a parent set O_NONBLOCK on cuts a write short, and so does a full disk, which the size limit stands in for. Writing it all or exit 8 with a reason both pass on the pipe, since Rust and C refuse (2026122111483743). The limit may kill the others by signal.
fTest dgydv stdout-short-write
if [[ "${onWindows}" == 1 ]] || ! command -v python3 >/dev/null 2>&1; then
	echo "cli-regress: skipping stdout-short-write (needs python3 and POSIX pipes)"
	fTestSkip
else
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		rc=0
		python3 -c '
import array, fcntl, os, resource, subprocess, sys, termios, time
cli, f = sys.argv[1], sys.argv[2]
with open(f, "w") as h:
	h.writelines("k%d: some text for line %d\n" % (i, i) for i in range(10000))
argv = [cli, "fmt", f]
want = subprocess.run(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, timeout=60).stdout
if len(want) < 200000:
	sys.exit("plain pipe: only %d bytes" % len(want))
for unbuffered in ("", "1"):
	env = dict(os.environ, PYTHONUNBUFFERED=unbuffered)
	r, w = os.pipe()
	fcntl.fcntl(w, fcntl.F_SETFL, fcntl.fcntl(w, fcntl.F_GETFL) | os.O_NONBLOCK)
	with open(f + ".err", "w+b") as e:
		p = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=w, stderr=e, env=env)
		os.close(w)
		held = array.array("i", [0])
		end = time.monotonic() + 60
		while not held[0] and p.poll() is None and time.monotonic() < end:
			fcntl.ioctl(r, termios.FIONREAD, held)
			time.sleep(0.02)
		time.sleep(0.3)
		with open(r, "rb") as h:
			got = h.read()
		code = p.wait(timeout=60)
		e.seek(0)
		err = e.read()
	if not (code == 0 and got == want or code == 8 and err and b"Traceback" not in err):
		sys.exit("pipe, PYTHONUNBUFFERED=%s: exit %s, %d of %d bytes, stderr %r" % (unbuffered, code, len(got), len(want), err[-200:]))
	with open(f + ".out", "wb") as h:
		code = subprocess.run(argv, stdin=subprocess.DEVNULL, stdout=h, stderr=subprocess.DEVNULL, env=env, timeout=60, preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_FSIZE, (65536, 65536))).returncode
	if code == 0:
		sys.exit("size limit, PYTHONUNBUFFERED=%s: exit 0 with %d of %d bytes" % (unbuffered, os.path.getsize(f + ".out"), len(want)))
' "${cli}" "${tmpDir}/short.shcl" >"${tmpDir}/out" 2>&1 </dev/null || rc=$?
		nRun+=1
		if [[ "${rc}" != 0 ]]; then
			echo "cli-regress: stdout-short-write [${name}]: $(head -c 400 "${tmpDir}/out")" >&2; nBad+=1
		fi
	done
fi

## 20260716 item 25: a reader that leaves early got three exit codes, 134 from
## the reference's abort, 141 from Go and 0 from Python. Settled as dying of
## SIGPIPE the way cat and head do, with nothing on stderr. The document has to
## outlast the pipe buffer, or the write is done before the reader goes. An
## ignored SIGPIPE survives exec and would let Go and C exit quietly, so
## the default goes back on first. Not a closed stdout: that is EBADF, and the
## closed-stdout row above already pins it.
awk 'BEGIN{ for (i = 0; i < 40000; i++) printf "k%d: %d\n", i, i }' > "${tmpDir}/big.shcl"
## BSD env has no --default-signal, so perl puts the default back there. With
## neither, a SIGPIPE nobody ignored needs nothing put back; yes shows which.
pipeDfl=()
#  shellcheck disable=2016  ## perl's own variables.
if env --default-signal=PIPE true 2>/dev/null; then pipeDfl=(env --default-signal=PIPE)
elif command -v perl >/dev/null 2>&1; then pipeDfl=(perl -e '$SIG{PIPE} = "DEFAULT"; exec { $ARGV[0] } @ARGV or exit 127')
else yesRc="$( { { yes 2>/dev/null; echo "$?" >&3; } | head -c1 >/dev/null; } 3>&1 || true)"; fi
fTest dd516 broken-pipe
if [[ "${onWindows}" == 1 ]]; then
	echo "cli-regress: skipping broken-pipe (POSIX signal; not judged on windows)"
	fTestSkip
elif [[ -n "${yesRc:-}" && "${yesRc}" != 141 ]]; then
	echo "cli-regress: skipping broken-pipe (SIGPIPE is ignored here, with no env --default-signal or perl to undo it)"
	fTestSkip
else
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		##	The status is kept from inside the pipeline: under pipefail a 141 there
		##	would end this script, and the || that stops that also resets PIPESTATUS.
		{ rc=0; "${pipeDfl[@]}" "${cli}" fmt "${tmpDir}/big.shcl" 2>"${tmpDir}/err" </dev/null || rc=$?; echo "${rc}" >"${tmpDir}/rc"; } | head -c1 >/dev/null
		rc="$(<"${tmpDir}/rc")"; nRun+=1
		gotErr=""; IFS= read -r -d '' gotErr <"${tmpDir}/err" || true
		if [[ "${rc}" != 141 || -n "${gotErr}" ]]; then
			echo "cli-regress: broken-pipe [${name}]: exit ${rc}, expected 141 with nothing on stderr; stderr ${gotErr@Q}" >&2; nBad+=1
		fi
	done
fi

## 20260926 item 8: a new file named through a volume path, \\.\C:\dir\new,
## was refused as not a regular file: with nothing there to open, the check fell
## to the full path, and any \\.\ there read as a device.
fTest dd71r windows-volume-path-create
if [[ "${onWindows}" == 1 ]]; then
	winTmp="$(cygpath -w "${tmpDir}")"
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		rm -f "${tmpDir}/volnew.shcl"
		rc=0; timeout "${rowSecs}" "${cli}" set --write "\\\\.\\${winTmp}\\volnew.shcl" --set=a=2 >/dev/null 2>"${tmpDir}/err" </dev/null || rc=$?
		nRun+=1
		if [[ "${rc}" != 0 || "$(cat "${tmpDir}/volnew.shcl" 2>/dev/null || true)" != *"a: 2"* ]]; then
			echo "cli-regress: windows-volume-path-create [${name}]: exit ${rc}: $(head -c 200 "${tmpDir}/err")" >&2; nBad+=1
		fi
	done
else
	fTestSkip
fi

## 2026092815155546: the old copy was a new file, so it took the directory's
## ACL, while the migrated file keeps the original's. A config readable by its
## owner only got a copy the directory's readers could open. The copy's DACL
## has to match the original's as it was before the run.
fDacl(){
	MSYS_NO_PATHCONV=1 powershell.exe -NoProfile -NonInteractive -Command "(Get-Acl -LiteralPath '$1').GetSecurityDescriptorSddlForm('Access')" 2>/dev/null | tr -d '\r' || true
}
fTest ddaj0 windows-migrate-acl
if [[ "${onWindows}" == 1 ]]; then
	aclDir="${tmpDir}/migacl"
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="$(realpath -- "${b#*|}")"
		fSafeRmUnder_IfThere "${tmpDir}" "${aclDir}"; mkdir -p "${aclDir}"
		printf 'base:[Boston]\n\tlat: 42\n' > "${aclDir}/f.shcl"
		winDir="$(cygpath -w "${aclDir}")"
		MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*' icacls "${winDir}" /grant '*S-1-5-32-545:(OI)(CI)(R)' >/dev/null
		MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*' icacls "${winDir}\\f.shcl" /inheritance:r /grant:r "${USERNAME}:(F)" >/dev/null
		want="$(fDacl "${winDir}\\f.shcl")"
		rc=0; (cd "${aclDir}" && timeout "${rowSecs}" "${cli}" migrate --write f.shcl >/dev/null 2>"${tmpDir}/err" </dev/null) || rc=$?
		got="$(fDacl "${winDir}\\f_backup_20261004-001500_format-v2.shcl")"
		nRun+=1
		if [[ "${rc}" != 0 || "${want}" != D:P* || "${got}" != "${want}" ]]; then
			echo "cli-regress: windows-migrate-acl [${name}]: exit ${rc}, copy ${got@Q}, original ${want@Q}: $(head -c 200 "${tmpDir}/err")" >&2; nBad+=1
		fi
	done
else
	fTestSkip
fi

## 20260928 item 12: Python 3.13 and later has os.fchmod on windows, which put
## the read-only bit on the copy of a read-only file. A failed save could not
## remove that copy, and the next run refused the taken name.
fTest ddaj3 windows-migrate-readonly
if [[ "${onWindows}" == 1 ]]; then
	roDir="${tmpDir}/migro"
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="$(realpath -- "${b#*|}")"
		fSafeRmUnder_IfThere "${tmpDir}" "${roDir}"; mkdir -p "${roDir}"
		printf 'base:[Boston]\n\tlat: 42\n' > "${roDir}/f.shcl"
		winDir="$(cygpath -w "${roDir}")"
		MSYS_NO_PATHCONV=1 attrib +r "${winDir}\\f.shcl" >/dev/null
		rc=0; (cd "${roDir}" && timeout "${rowSecs}" "${cli}" migrate --write f.shcl >/dev/null 2>"${tmpDir}/err" </dev/null) || rc=$?
		got="$(MSYS_NO_PATHCONV=1 powershell.exe -NoProfile -NonInteractive -Command "(Get-Item -LiteralPath '${winDir}\\f_backup_20261004-001500_format-v2.shcl').IsReadOnly" 2>/dev/null | tr -d '\r' || true)"
		MSYS_NO_PATHCONV=1 attrib -r "${winDir}\\*" >/dev/null || true
		nRun+=1
		if [[ "${rc}" != 0 || "${got}" != False ]]; then
			echo "cli-regress: windows-migrate-readonly [${name}]: exit ${rc}, copy read-only ${got@Q}: $(head -c 200 "${tmpDir}/err")" >&2; nBad+=1
		fi
	done
else
	fTestSkip
fi

## 20260928 item 13: the name starts after a drive with no separator, so the
## copy of C:.shclrc is C:.shclrc_backup_..., not C:_backup_....shclrc. The drive is
## the fixture's own, whose current directory is the fixture. Only that argument
## is kept from path conversion, since the python wrapper's own path needs it.
fTest ddaj4 windows-migrate-drive-relative
if [[ "${onWindows}" == 1 ]]; then
	drelDir="${tmpDir}/migdrel"
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="$(realpath -- "${b#*|}")"
		fSafeRmUnder_IfThere "${tmpDir}" "${drelDir}"; mkdir -p "${drelDir}"
		printf 'base:[Boston]\n\tlat: 42\n' > "${drelDir}/.shclrc"
		drive="$(cygpath -w "${drelDir}")"; drive="${drive:0:2}"
		rc=0; (cd "${drelDir}" && MSYS2_ARG_CONV_EXCL="${drive}" timeout "${rowSecs}" "${cli}" migrate --write "${drive}.shclrc" >/dev/null 2>"${tmpDir}/err" </dev/null) || rc=$?
		nRun+=1
		if [[ "${rc}" != 0 || ! -f "${drelDir}/.shclrc_backup_20261004-001500_format-v2" || -e "${drelDir}/_backup_20261004-001500_format-v2.shclrc" ]]; then
			echo "cli-regress: windows-migrate-drive-relative [${name}]: exit ${rc}, left $(find "${drelDir}" -mindepth 1 -printf '%f '): $(head -c 200 "${tmpDir}/err")" >&2; nBad+=1
		fi
	done
else
	fTestSkip
fi

## 20260716 item 26: the C CLI's own allocations went unchecked, so running out
## of memory was a segfault where the library's path exits 70. Two inputs under
## an address-space cap: one too big to read, which is the CLI's own buffer, and
## the pipe document above, which reads in about a megabyte and parses in over
## twenty, which is the library handing back NULL. The first is sparse and costs
## no disk. Only the C CLI makes this promise, and ulimit -v is POSIX.
## FreeBSD's own echo segfaults under 12 MiB, before main.
oomCapKb=12288
[[ "$(uname -s)" == FreeBSD ]] && oomCapKb=16384
fOom(){
	local doc="$1"
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		[[ "${name}" == c ]] || continue
		rc=0
		(ulimit -v "${oomCapKb}"; exec "${cli}" fmt "${tmpDir}/${doc}.shcl" >/dev/null 2>"${tmpDir}/err" </dev/null) || rc=$?
		nRun+=1
		gotErr=""; IFS= read -r -d '' gotErr <"${tmpDir}/err" || true
		if [[ "${rc}" != 70 || "${gotErr}" != $'shcl: out of memory\n' ]]; then
			echo "cli-regress: out-of-memory-${doc} [${name}]: exit ${rc}, expected 70; stderr ${gotErr@Q}" >&2; nBad+=1
		fi
	done
}
if [[ "${onWindows}" == 1 ]]; then
	echo "cli-regress: skipping out-of-memory (POSIX fixture; not judged on windows)"
else
	truncate -s 64M "${tmpDir}/huge.shcl"
fi
fTest dd517 out-of-memory-huge
if [[ "${onWindows}" == 1 ]]; then fTestSkip; else fOom huge; fi
fTest dd518 out-of-memory-big
if [[ "${onWindows}" == 1 ]]; then fTestSkip; else fOom big; fi

## The deepest legal document inside the stack windows gives a main thread,
## 1 MB. The reference emits one frame per level, and a debug build of it grew
## past that while linux, at 8 MB, never noticed: only the windows job ran it
## (deep-nesting). fmt, and a set that keeps lines, which emits twice.
fSmallStack(){
	local cmd="$1"
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		args=(fmt "${tmpDir}/deep.shcl")
		[[ "${cmd}" == set ]] && args=(set "--set=${deepPath}=2" "${tmpDir}/deep.shcl")
		rc=0
		(ulimit -s 1024; exec "${cli}" "${args[@]}" >/dev/null 2>"${tmpDir}/err" </dev/null) || rc=$?
		nRun+=1
		gotErr=""; IFS= read -r -d '' gotErr <"${tmpDir}/err" || true
		if [[ "${rc}" != 0 || -n "${gotErr}" ]]; then
			echo "cli-regress: small-stack-${cmd} [${name}]: exit ${rc}, expected 0; stderr ${gotErr@Q}" >&2; nBad+=1
		fi
	done
}
if [[ "${onWindows}" == 1 ]]; then
	echo "cli-regress: skipping small-stack (POSIX fixture; the windows stack is the deep-nesting row)"
fi
deepPath="n0"; for i in {1..510}; do deepPath+=".n${i}"; done; deepPath+=".leaf"
fTest dd531 small-stack-fmt
if [[ "${onWindows}" == 1 ]]; then fTestSkip; else fSmallStack fmt; fi
fTest dd532 small-stack-set
if [[ "${onWindows}" == 1 ]]; then fTestSkip; else fSmallStack set; fi

## 20261003 item 11: a Schema line's file swapped for a FIFO after the stat and
## before the open hung check, since the open waited for a writer. The stat on
## that path is held up while the swap runs, so the open meets the FIFO every
## time rather than once in a few hundred runs. The open has to meet the FIFO,
## or the swap came too early or too late and the row tested nothing; it tries
## again with more time before calling that a failure.
fSchemaSwap(){
	local d log rc gotErr hit try swapAt holdUs
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		d="${tmpDir}/swap-${name}"; log="${d}.trace"
		hit=0
		for try in "0.25 600000" "1.5 4000000"; do
			swapAt="${try% *}"; holdUs="${try#* }"
			mkdir -p "${d}"
			printf 'a: 1\n##    Schema   s.schema\n' > "${d}/cfg.shcl"
			## The last try left a FIFO here, and a write to it would wait.
			rm -f "${d}/fifo" "${d}/s.schema"; mkfifo "${d}/fifo"
			printf 'a: int\n' > "${d}/s.schema"
			( sleep "${swapAt}"; mv -f "${d}/fifo" "${d}/s.schema" ) &
			rc=0
			strace -f -qq -o "${log}" -P "${d}/s.schema" -e trace='%%stat,openat,open' \
				-e inject="%%stat:delay_exit=${holdUs}:when=1" \
				timeout -s KILL 10 "${cli}" check "${d}/cfg.shcl" >/dev/null 2>"${tmpDir}/err" </dev/null || rc=$?
			wait "$!" || true
			gotErr=""; IFS= read -r -d '' gotErr <"${tmpDir}/err" || true
			## The open met the FIFO: it hung until killed, or an fstat after it
			## saw one.
			if [[ "${rc}" == 137 ]] || awk -v p="\"${d}/s.schema\", O_RDONLY" \
				'index($0, p) { opened = 1 } opened && /S_IFIFO/ { hit = 1 } END { exit !hit }' "${log}"; then
				hit=1; break
			fi
		done
		nRun+=1
		if [[ "${hit}" == 0 ]]; then
			echo "cli-regress: schema-line-fifo-swap [${name}]: the swap never landed between the stat and the open" >&2; nBad+=1
		elif [[ "${rc}" != 8 || "${gotErr}" != *"not a regular file"* ]]; then
			echo "cli-regress: schema-line-fifo-swap [${name}]: exit ${rc}, expected 8; stderr ${gotErr@Q}" >&2; nBad+=1
		fi
	done
}
fTest ddggf schema-line-fifo-swap
if [[ "${onWindows}" == 1 ]]; then
	echo "cli-regress: skipping schema-line-fifo-swap (POSIX fixture; windows has no FIFO at a path)"
	fTestSkip
elif ! command -v strace >/dev/null 2>&1; then
	if [[ -n "${SHCL_GATE_STRICT:-}" && "$(uname -s)" == Linux ]]; then
		echo "cli-regress: schema-line-fifo-swap: no strace here and the gate requires it" >&2; nBad+=1
	fi
	echo "cli-regress: skipping schema-line-fifo-swap (no strace here)"
	echo "cli-regress schema-line-fifo-swap" >> "${SHCL_GATE_SKIPS:-/dev/null}"
	fTestSkip
else
	fSchemaSwap
fi

## 2026122118092602: on Windows a file being saved is gone from its path for a
## moment, and a disk can fail a look too. A `set --write` whose looks hit that
## took FILE for a new one and wrote only its own edit over it, at exit 0. Each
## run of looks fails here in turn. At exit 0 every key has to be there, the one
## written during the wait on stdin too, and at any other the file is as it was.
## strace counts when= for each call by itself, so the opens go apart from the
## stats: C asks with an open.
fLookFault(){
	local mode="$1" d calls err lo hi rc was got fifoFd pid
	local -i nLost nRefused
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="$(realpath -- "${b#*|}")"
		d="${tmpDir}/look-${mode}-${name}"; mkdir -p "${d}"; mkfifo "${d}/in"
		nLost=0; nRefused=0
		for calls in '%%stat' 'openat,open'; do for err in ENOENT EIO; do for lo in {1..7}; do for hi in {1..7}; do
			((hi >= lo && hi <= lo + 2)) || continue
			## The wait's own looks come after the read, and only a missing file is let through there.
			if [[ "${mode}" == wait ]]; then [[ "${err}" == ENOENT && "${lo}" -ge 3 ]] || continue; else ((lo <= 3)) || continue; fi
			was=$'a:   1\nb: 2\n'; printf '%s' "${was}" > "${d}/f.shcl"
			local run=(strace -f -qq -o /dev/null -P f.shcl -e trace="${calls}" -e inject="${calls}:error=${err}:when=${lo}..${hi}" timeout -s KILL "${rowSecs}" "${cli}" set f.shcl --write)
			rc=0
			if [[ "${mode}" == wait ]]; then
				(cd "${d}" && exec "${run[@]}" >/dev/null 2>"${tmpDir}/err" <"${d}/in") & pid=$!
				exec {fifoFd}>"${d}/in"
				## As @change does: the write returns once the ops are being read.
				if ( printf '%s' "${opsFill}" >&"${fifoFd}" ) 2>/dev/null; then was+=$'c: 3\n'; printf '%s' "${was}" > "${d}/f.shcl"; fi
				( printf 'int\td\t4\n' >&"${fifoFd}" ) 2>/dev/null || true
				exec {fifoFd}>&-
				wait "${pid}" || rc=$?
			else
				(cd "${d}" && "${run[@]}" --set=d=4 >/dev/null 2>"${tmpDir}/err" </dev/null) || rc=$?
			fi
			got=""; IFS= read -r -d '' got < "${d}/f.shcl" || true
			if [[ "${rc}" == 0 ]]; then
				[[ $'\n'"${got}" == *$'\n'a:* && "${got}" == *$'\n'b:* && ( "${was}" != *c:* || "${got}" == *$'\n'c:* ) ]] || nLost+=1
			elif [[ "${rc}" == 8 ]]; then
				[[ "${got}" == "${was}" ]] || nLost+=1
				nRefused+=1
			else
				nLost+=1
			fi
		done; done; done; done
		nRun+=1
		if ((nLost)); then
			echo "cli-regress: look-fault-${mode} [${name}]: ${nLost} run(s) lost what FILE had" >&2; nBad+=1
		elif ((nRefused == 0)); then
			echo "cli-regress: look-fault-${mode} [${name}]: no look failed, so nothing was tested" >&2; nBad+=1
		fi
	done
}
fLookRow(){
	if [[ "${onWindows}" == 1 ]]; then
		echo "cli-regress: skipping look-fault-$1 (strace fixture)"
		fTestSkip
	elif ! command -v strace >/dev/null 2>&1; then
		if [[ -n "${SHCL_GATE_STRICT:-}" && "$(uname -s)" == Linux ]]; then
			echo "cli-regress: look-fault-$1: no strace here and the gate requires it" >&2; nBad+=1
		fi
		echo "cli-regress: skipping look-fault-$1 (no strace here)"
		echo "cli-regress look-fault-$1" >> "${SHCL_GATE_SKIPS:-/dev/null}"
		fTestSkip
	else
		fLookFault "$1"
	fi
}
fTest dgynm look-fault-set
fLookRow set
fTest dgynn look-fault-wait
fLookRow wait

## What a save does with each thing it can find at the path, one case per row of
## the Save outcomes table in design.md, which is the rule. A FIFO, a link whose
## text names a directory and a clean of `lnk/..` were each a site fix away from
## the last one (20260918b items 3, 17 and 18). Each binding gets a fresh
## directory, since the save is what is under test, and a timeout, since the old
## code blocked reading a FIFO. POSIX fixtures: links and FIFOs.
saveDir="${tmpDir}/save"
## A group the caller is in that is not its own, for the kept-group cases.
altGroup="$(id -Gn | tr ' ' '\n' | grep -vx "$(id -gn)" | head -1 || true)"
fSaveSetup() {
	case "$1" in
		regular)  printf 'a: 1\n' > f.shcl ;;
		same)     printf 'a: 1\n## SHCL format 3.0\n' > f.shcl; fStat i f.shcl > ino ;;
		differs)  printf 'a:   1\n' > f.shcl; fStat i f.shcl > ino ;;
		group)    printf 'a:   1\n' > f.shcl; chgrp "${altGroup}" f.shcl; chmod 0640 f.shcl ;;
		nothing|missdir) : ;;
		link)     printf 'a: 1\n' > real.shcl; ln -s real.shcl f.shcl ;;
		dangling) mkdir sub; ln -s sub/x.shcl f.shcl ;;
		dangling-nodir) ln -s sub/x.shcl f.shcl ;;
		dotdot)   mkdir -p real/sub top; ln -s ../real/sub top/lnkdir; ln -s ../x.shcl real/sub/f.shcl ;;
		linkdir)  ln -s d/ f.shcl ;;
		cycle)    ln -s g.shcl f.shcl; ln -s f.shcl g.shcl ;;
		slash)    printf 'a: 1\n' > f.shcl ;;
		dir)      mkdir f.shcl ;;
		fifo*)    mkfifo f.shcl ;;
		device)   ln -s /dev/null f.shcl ;;
		## `base:[Boston]` alone reads clean as a one-element array now, so a
		## file that does not say it is 2.x keeps it (exit 7). A line under it
		## makes it E028 here, so these rewrite at exit 0 as they did.
		migrate)  printf 'base:[Boston]\n\tlat: 42\n' > f.shcl; chmod 0640 f.shcl ;;
		migrate-taken) printf 'base:[Boston]\n\tlat: 42\n' > f.shcl; printf 'x\n' > f_backup_20261004-001500_format-v2.shcl ;;
		migrate-stamp) printf 'a: 1\n' > f.shcl ;;
		kept-remove) printf 'x: 1\nr: [1, 2\ny: 3\n' > f.shcl ;;
		kept-lazy) printf 'a: [1\n\tb: 2\ny: 3\n' > f.shcl ;;
		kept-set)  printf 'a: [1\n\tb: 2\ny: 3\n' > f.shcl ;;
		kept-create) printf 'x: 1\na: [1\ny: 3\na: [2\n' > f.shcl ;;
		migrate-dotname) printf 'base:[Boston]\n\tlat: 42\n' > .f ;;
		migrate-dotdir) mkdir d.x; printf 'base:[Boston]\n\tlat: 42\n' > d.x/f ;;
		migrate-link) mkdir real; printf 'base:[Boston]\n\tlat: 42\n' > real/c.shcl; ln -s real/c.shcl f.shcl ;;
		migrate-setgid) mkdir sg; chgrp "${altGroup}" sg; chmod 2775 sg; printf 'base:[Boston]\n\tlat: 42\n' > sg/f.shcl; chgrp "$(id -gn)" sg/f.shcl; chmod 0640 sg/f.shcl ;;
		## BSD gives a new file the directory's group, and refuses setgid on a
		## file whose group the caller is not in.
		migrate-setid) printf 'base:[Boston]\n\tlat: 42\n' > f.shcl; chgrp "$(id -gn)" f.shcl; chmod 6755 f.shcl ;;
		migrate-rodir) mkdir ro; printf 'base:[Boston]\n\tlat: 42\n' > ro/g.shcl; chmod 0555 ro ;;
		upgrade)  printf 'base:[Boston]\n\tlat: 42\n' > f.shcl; chmod 0640 f.shcl; fPin2x f.shcl ;;
		upgrade-taken) printf 'base:[Boston]\n\tlat: 42\n' > f.shcl; fPin2x f.shcl; printf 'x\n' > f_backup_20261004-001500_format-v2.shcl ;;
		upgrade-link) mkdir real; printf 'base:[Boston]\n\tlat: 42\n' > real/c.shcl; fPin2x real/c.shcl; ln -s real/c.shcl f.shcl ;;
		upgrade-rodir) mkdir ro; printf 'base:[Boston]\n\tlat: 42\n' > ro/g.shcl; fPin2x ro/g.shcl; chmod 0555 ro ;;
		upgrade-restamp) printf 'p: 1\n##    Format   2\n' > f.shcl ;;
		migrate-restamp) printf 'port: 80\n##    Format   2\n' > f.shcl ;;
		upgrade-top-format) printf '##    Format   2\nname: x\nq: a,b\n' > f.shcl ;;
		upgrade-beta) printf 'tags: a, b\n##    Format   3\n' > f.shcl ;;
		upgrade-beta-left) printf 'a: 1\nb 2\n##    Format   3\n' > f.shcl ;;
		upgrade-odd-name) printf '~x: \x60\x60\x60\n\tbody\n\t\x60\x60\x60\n##    Format   3\n' > f.shcl ;;
		upgrade-a37-item) printf 'x:\n\t- k: \x60\x60\x60\n\tc: 1\n\td: 2\n' > f.shcl; touch -d 2026-10-05T12:00:00 f.shcl; cp f.shcl ../a37item.shcl ;;
		upgrade-2x-clean-block) printf 's(p).h: \x60\x60\x60\nc: 1\nd: 2\n\x60\x60\x60\ne: 3\n' > f.shcl; fPin2x f.shcl; cp f.shcl ../cleanblock.shcl ;;
		upgrade-2x-star-fold) printf 'k: v\nk:\n\t* v\n' > f.shcl; fPin2x f.shcl; cp f.shcl ../starfold.shcl ;;
		upgrade-index-held) printf 'srv:\n\t* web\nsrv[0].tls: on\n' > f.shcl; touch -d 2026-08-20T12:00:00 f.shcl; cp f.shcl ../indexheld.shcl ;;
		upgrade-9ef-index-held) printf 'srv:\n\t- web\nsrv(0).tls: on\n' > f.shcl; touch -d 2026-10-20T12:00:00 f.shcl; cp f.shcl ../indexheld9ef.shcl ;;
		upgrade-fold-selector) printf 'servers:\n\t* web\nservers[web].port: 80\n' > f.shcl; touch -d 2026-10-05T12:00:00 f.shcl; cp f.shcl ../foldsel.shcl ;;
		set-old-format) printf '## SHCL format 2.0\na: x, y\nb: 1\n' > f.shcl; cp f.shcl ../oldfmt.shcl ;;
		fmt-old-format-dated) printf 'a: x, y\nb: 1\n' > f.shcl; touch -d 2026-08-20T12:00:00 f.shcl; cp f.shcl ../oldfmtdated.shcl ;;
		set-9ef-old-format) printf 'srv:\n\t- web\nsrv(0).tls: on\nb: 1\n' > f.shcl; touch -d 2026-10-20T12:00:00 f.shcl; cp f.shcl ../oldfmt9ef.shcl ;;
		set-old-format-clean) printf '## SHCL format 2.0\na: x\nb: 1\n' > f.shcl ;;
		fmt-no-format-stamp) printf '## SHCL format 2.0\nl: a, b\nq: a,b\n## SHCL format 2.1\n' > f.shcl; cp f.shcl ../nostamp.shcl ;;
		fmt-major3-no-format-stamp) printf '## SHCL format 2.0\nl: a, b\nq: a,b\n## SHCL format 3.0-zzz\n' > f.shcl; cp f.shcl ../nostamp3.shcl ;;
		fmt-odd-pin-no-format-stamp) printf '## SHCL format 2.0\nl: a, b\nq: a,b\n## SHCL format 3.00-zzz\n' > f.shcl; touch -d 2026-12-01T12:00:00 f.shcl; cp f.shcl ../nostamp3odd.shcl ;;
		upgrade-from-2x-left) printf '"k\xe2\x97\x89Q\xe2\x97\x89": 1\n\x27C:\\\x27: ~~~\n\tx\n\t~~~\nport: 8\xe3\x80\x80080\n' > f.shcl; cp f.shcl ../left.shcl ;;
	esac
}
## id | argv | exit | what must hold afterwards, as a bash test run in the directory
## The last field is eval'd after the run, so its substitutions stay unexpanded.
# shellcheck disable=SC2016
saveCases=(
	'dcvam|regular|set --write --set b=2 f.shcl|0|[[ -f f.shcl && ! -L f.shcl ]] && grep -qx "b: 2" f.shcl'
	'dcvan|nothing|set --write --set b=2 f.shcl|0|[[ -f f.shcl && ! -L f.shcl ]] && grep -qx "b: 2" f.shcl'
	'dcvap|link|set --write --set b=2 f.shcl|0|[[ -L f.shcl ]] && grep -qx "b: 2" real.shcl'
	'dcvaq|dangling|set --write --set b=2 f.shcl|0|[[ -L f.shcl ]] && grep -qx "b: 2" sub/x.shcl'
	## 2026101514324710: into a folder that isn't there, the temp create is what
	## failed. C asked the link's folder, which takes one, and left the phase out.
	'de138|dangling-nodir|set --write --set b=2 f.shcl|8|[[ -L f.shcl && ! -e sub ]] && grep -qE "^f\.shcl: can.t create a temporary file: [^/]+$" "${tmpDir}/err"'
	'dcvar|dotdot|set --write --set b=2 top/lnkdir/f.shcl|0|[[ -L real/sub/f.shcl && ! -e top/x.shcl ]] && grep -qx "b: 2" real/x.shcl'
	## 20260830 item 32: Python cleaned the `..` against a directory that is not
	## there and created f.shcl here at exit 0. The kernel refuses the path.
	'dd5h4|missdir|set --write --set b=2 nodir/../f.shcl|8|[[ -z "$(ls -A)" ]]'
	'dcvas|linkdir|set --write --set b=2 f.shcl|8|[[ -L f.shcl && ! -e d ]]'
	'dcvat|cycle|set --write --set b=2 f.shcl|8|[[ -L f.shcl && -L g.shcl ]]'
	'dcvav|slash|set --write --set b=2 f.shcl/|8|[[ -f f.shcl ]] && ! grep -q b f.shcl'
	'dcvaw|dir|set --write --set b=2 f.shcl|8|[[ -d f.shcl ]]'
	'dcvax|fifo|set --write --set b=2 f.shcl|8|[[ -p f.shcl ]]'
	'dcvay|fifo-fmt|fmt --write f.shcl|8|[[ -p f.shcl ]]'
	'dcvaz|device|set --write --set b=2 f.shcl|8|[[ -L f.shcl && -c /dev/null ]]'
	## 20260918b item 56: a write with nothing to write leaves the file alone,
	## inode and all, and one with something to write still replaces it.
	'dcvgr|same|fmt --write f.shcl|0|[[ "$(fStat i f.shcl)" == "$(cat ino)" ]]'
	'dcvgs|differs|fmt --write f.shcl|0|[[ "$(fStat i f.shcl)" != "$(cat ino)" ]] && grep -qx "a: 1" f.shcl'
	## 20260918b item 57: the group comes over with the mode, so a config a
	## service reads by group keeps that read.
	'dcvgt|group|fmt --write f.shcl|0|[[ "$(fStat G f.shcl)" == "${altGroup}" && "$(fStat a f.shcl)" == 640 ]]'
	## migrate --write ends with the new file and the original beside it, at the
	## original's mode. An earlier copy is never written over, and a file that
	## only gains the Format line gets no copy.
	'dd6dg|migrate|migrate --write f.shcl|0|grep -qx "base: Boston" f.shcl && cmp -s f_backup_20261004-001500_format-v2.shcl <(printf "base:[Boston]\n\tlat: 42\n") && [[ "$(fStat a f_backup_20261004-001500_format-v2.shcl)" == 640 ]]'
	'dd6dh|migrate-taken|migrate --write f.shcl|8|grep -qx "base:\[Boston\]" f.shcl && [[ "$(cat f_backup_20261004-001500_format-v2.shcl)" == x && "$(ls -A | wc -l | tr -d " ")" == 2 ]]'
	'dd6dj|migrate-stamp|migrate --write f.shcl|0|[[ "$(ls -A)" == f.shcl ]]'
	'dd6dk|migrate-dotname|migrate --write .f|0|[[ -f .f_backup_20261004-001500_format-v2 ]]'
	'dd6dm|migrate-dotdir|migrate --write d.x/f|0|[[ -f d.x/f_backup_20261004-001500_format-v2 ]]'
	## Through a link: the target gets the new text, and the copy sits beside
	## the link as a plain file.
	'dd6ef|migrate-link|migrate --write f.shcl|0|[[ -L f.shcl && -f f_backup_20261004-001500_format-v2.shcl && ! -L f_backup_20261004-001500_format-v2.shcl && ! -e real/c_backup_20261004-001500_format-v2.shcl ]] && grep -qx "base: Boston" real/c.shcl && grep -qx "base:\[Boston\]" f_backup_20261004-001500_format-v2.shcl'
	## 20260928 items 3, 6 and 11: in a setgid directory the copy takes the
	## original's group, not the directory's. Setuid, setgid and sticky come
	## over too. A copy that cannot be made names its path once.
	'dd84g|migrate-setgid|migrate --write sg/f.shcl|0|[[ "$(fStat G sg/f_backup_20261004-001500_format-v2.shcl)" == "$(id -gn)" && "$(fStat a sg/f_backup_20261004-001500_format-v2.shcl)" == 640 ]]'
	'dd84h|migrate-setid|migrate --write f.shcl|0|[[ "$(fStat a f_backup_20261004-001500_format-v2.shcl)" == 6755 ]]'
	## A remove leaves the kept line beside its target (2026100307163901). Until
	## that fix the save gate refused this at 7 and left the file alone.
	'ddesk|kept-remove|set --write --remove y f.shcl|0|cmp -s f.shcl <(printf "x: 1\nr: [1, 2\n## SHCL format 3.0\n") && ! grep -q "refusing" "${tmpDir}/err"'
	## A field opened only by the line under it goes with that line, and its own
	## kept line stays, with no bare `a:` left behind (2026100307163907).
	'ddf8j|kept-lazy|set --write --remove a.b f.shcl|0|cmp -s f.shcl <(printf "a: [1\ny: 3\n## SHCL format 3.0\n")'
	## A setter on that field writes its kept line as a comment with a note, so
	## the file has one `a` (2026100307163907).
	'ddgge|kept-set|set --write --set a=5 f.shcl|0|cmp -s f.shcl <(printf "# a: [1  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing \x27]\x27 on the line\na: 5\n\tb: 2\ny: 3\n## SHCL format 3.0\n")'
	## A setter making `a` writes every kept `a` in the block as that comment
	## and puts the new line under the first (2026100307163907).
	'ddgq5|kept-create|set --write --set a=5 f.shcl|0|cmp -s f.shcl <(printf "x: 1\n# a: [1  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing \x27]\x27 on the line\na: 5\ny: 3\n# a: [2  ## commented out by shcl when setting a, 2026-10-04 00:15:00 PDT: E019 malformed array, no closing \x27]\x27 on the line\n## SHCL format 3.0\n")'
	## upgrade --write backs up and writes the same way (2026100313461649).
	'ddmhr|upgrade|upgrade --write f.shcl|0|grep -qx "base: Boston" f.shcl && grep -qx "##    Format   3.0" f.shcl && cmp -s f_backup_20261004-001500_format-v2.shcl <(printf "base:[Boston]\n\tlat: 42\n") && [[ "$(fStat a f_backup_20261004-001500_format-v2.shcl)" == 640 && "$(ls -A | wc -l | tr -d " ")" == 2 ]]'
	'ddmhs|upgrade-taken|upgrade --write f.shcl|8|grep -qx "base:\[Boston\]" f.shcl && [[ "$(cat f_backup_20261004-001500_format-v2.shcl)" == x && "$(ls -A | wc -l | tr -d " ")" == 2 ]]'
	'ddmht|upgrade-link|upgrade --write f.shcl|0|[[ -L f.shcl && -f f_backup_20261004-001500_format-v2.shcl && ! -L f_backup_20261004-001500_format-v2.shcl && ! -e real/c_backup_20261004-001500_format-v2.shcl ]] && grep -qx "base: Boston" real/c.shcl && grep -qx "base:\[Boston\]" f_backup_20261004-001500_format-v2.shcl'
	'ddmhv|fifo-upgrade|upgrade --write f.shcl|8|[[ -p f.shcl ]]'
	'ddmhw|upgrade-rodir|upgrade --write ro/g.shcl|8|grep -qx "base:\[Boston\]" ro/g.shcl && grep -qiE "^ro/g_backup_20261004-001500_format-v2\.shcl: permission denied" "${tmpDir}/err"'
	## An older Format line becomes this one, backed up like any upgrade
	## (2026100717500017) and any migrate that rewrites a line (2026100916475300).
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'ddqrx|upgrade-restamp|upgrade --write --from=2.0 f.shcl|0|cmp -s f.shcl <(printf "p: 1\n##    Format   3.0\n") && cmp -s f_backup_20261004-001500_format-v2.shcl <(printf "p: 1\n##    Format   2\n") && [[ "$(ls -A | wc -l | tr -d " ")" == 2 ]]'
	## The fresh file names one format, and the old line goes even from the top
	## of the file (2026101407100001).
	'ddy7x|upgrade-top-format|upgrade --write --from=2.0 f.shcl|0|[[ "$(grep -c "^##    Format" f.shcl)" == 1 ]] && grep -qx "##    Format   3.0" f.shcl && grep -qx "q: \[a, b\]" f.shcl && cmp -s f_backup_20261004-001500_format-v2.shcl <(printf "##    Format   2\nname: x\nq: a,b\n") && [[ "$(ls -A | wc -l | tr -d " ")" == 2 ]]'
	## A file naming this format that loads with an error is taken as 2.x when
	## the caller says so, backed up under the format it names, and a second
	## run leaves the fresh file alone (2026101407100010).
	'ddy89|upgrade-beta|upgrade --write --from=2.0 f.shcl|0|[[ "$(grep -c "^##    Format" f.shcl)" == 1 ]] && grep -qx "tags: \[a, b\]" f.shcl && cmp -s f_backup_20261004-001500_format-v3.shcl <(printf "tags: a, b\n##    Format   3\n") && [[ "$(ls -A | wc -l | tr -d " ")" == 2 ]] && cp f.shcl ../beta-again.shcl && "${cli}" upgrade --write --from=2.0 f.shcl 2>/dev/null && cmp -s f.shcl ../beta-again.shcl && [[ "$(ls -A | wc -l | tr -d " ")" == 2 ]]'
	## A file it leaves alone still has its load's diagnostics said once, and
	## nothing is written (2026101419280005).
	## Wrong since 2026101515372401: a fresh text that keeps an error is
	## refused at 7, not left at 0. de030 has the new rule. Don't uncomment.
	# 'ddzwg|upgrade-beta-left|upgrade --write --from=2.0 f.shcl|0|cmp -s f.shcl <(printf "a: 1\nb 2\n##    Format   3\n") && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && cmp -s "${tmpDir}/err" <(printf "line 2: Error: E014 malformed line skipped: unexpected character after the path, at column 3\nf.shcl: nothing to upgrade, left as is\n")'
	## With --from=2.0 a fresh text that would keep an error is refused, for a
	## file with no Format line as for a beta file, and nothing is written. The
	## 2.x escape on line 1 grew on each run before (2026101515372401). With
	## line 5 quoted it converts, and the next run leaves it alone.
	'de030|upgrade-beta-left|upgrade --write --from=2.0 f.shcl|7|cmp -s f.shcl <(printf "a: 1\nb 2\n##    Format   3\n") && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && grep -qxF "f.shcl: line(s) 2 would still have an error once converted from 2.x; nothing written" "${tmpDir}/err"'
	## 3.0-a37 let the `- k:` line, which didn't tokenize then, take its fence,
	## and the older pins didn't. Found by its mtime alone, the file may be
	## either, so nothing is written and the line is named (2026112919211598).
	'dfzn1|upgrade-a37-item|upgrade --write f.shcl|7|cmp -s f.shcl ../a37item.shcl && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && grep -qxF "f.shcl: line(s) 2 would still have an error once converted from 2.x; nothing written" "${tmpDir}/err"'
	## A clean file dated in 2.0's era whose paren selector line 2.0 refused
	## opens a block now, which 2.0 read as fields, so nothing is written and
	## the line is named, as with --from (2026112919212852).
	'dfzn7|upgrade-2x-clean-block|upgrade --write f.shcl|7|cmp -s f.shcl ../cleanblock.shcl && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && grep -qxF "f.shcl: line(s) 1 would still have an error once converted from 2.x; nothing written" "${tmpDir}/err"'
	## A scalar beside a `*` list of it was one instance in 2.0 and is 2 once the `*` line is a `- ` item, so a file dated in 2.0's era with no --from or Format line is left as it is and the scalar's line named (2026112914012958).
	'dfzp5|upgrade-2x-star-fold|upgrade --write f.shcl|7|cmp -s f.shcl ../starfold.shcl && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && grep -qxF "f.shcl: line(s) 1 would still have an error once converted from 2.x; nothing written" "${tmpDir}/err"'
	'dg2bd|upgrade-index-held|upgrade --write f.shcl|7|cmp -s f.shcl ../indexheld.shcl && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && grep -qxF "f.shcl: line(s) 3 would still have an error once converted from 2.x; nothing written" "${tmpDir}/err"'
	## 3.0-9ef kept a field reached through an index after `- ` items, with an E001 for its parent, and it binds nothing now, so a file dated in that era is left as it is and the line named (2026120118015517).
	'dg3pv|upgrade-9ef-index-held|upgrade --write f.shcl|7|cmp -s f.shcl ../indexheld9ef.shcl && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && grep -qxF "f.shcl: line(s) 3 would still have an error once converted from 2.x; nothing written" "${tmpDir}/err"'
	## A save of a file found to be an older format, which upgrade would convert, refuses and names the line, rather than stamp this format over lines it never converted. The print answers the same. One that loads clean is restamped as before (2026120215010501).
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'dg4hh|set-old-format|set --write --set b=2 f.shcl|7|cmp -s f.shcl ../oldfmt.shcl && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && grep -qxF "f.shcl: refusing to rewrite: line 2 was written for an older format and reads differently in this one; shcl upgrade converts the file first" "${tmpDir}/err" && ! "${cli}" set --set b=2 f.shcl > ../print.out 2>/dev/null && [[ ! -s ../print.out ]]'
	'dg4hj|fmt-old-format-dated|fmt --write f.shcl|7|cmp -s f.shcl ../oldfmtdated.shcl && grep -qxF "f.shcl: refusing to rewrite: line 1 was written for an older format and reads differently in this one; shcl upgrade converts the file first" "${tmpDir}/err" && { "${cli}" fmt --check f.shcl 2>/dev/null; [[ $? == 7 ]]; }'
	'dg4hk|set-9ef-old-format|set --write --set b=2 f.shcl|7|cmp -s f.shcl ../oldfmt9ef.shcl && grep -qxF "f.shcl: refusing to rewrite: line 3 was written for an older format and reads differently in this one; shcl upgrade converts the file first" "${tmpDir}/err"'
	## A stamp line naming no format, as 2.1 beside the file's 2.0, ranks below the real stamp, so the save still refuses and upgrade still converts (2026120723083867).
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'dgbn3|fmt-no-format-stamp|fmt --write f.shcl|7|cmp -s f.shcl ../nostamp.shcl && grep -qxF "f.shcl: refusing to rewrite: line 2 was written for an older format and reads differently in this one; shcl upgrade converts the file first" "${tmpDir}/err" && "${cli}" upgrade f.shcl 2>/dev/null | grep -qx "q: \[a, b\]"'
	## A pin no row has, as 3.0-zzz beside the file's 2.0, ranks below the real stamp across majors too (2026120814031676).
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'dgbzn|fmt-major3-no-format-stamp|fmt --write f.shcl|7|cmp -s f.shcl ../nostamp3.shcl && grep -qxF "f.shcl: refusing to rewrite: line 2 was written for an older format and reads differently in this one; shcl upgrade converts the file first" "${tmpDir}/err" && "${cli}" upgrade f.shcl 2>/dev/null | grep -qx "q: \[a, b\]"'
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'dgc8g|fmt-odd-pin-no-format-stamp|fmt --write f.shcl|7|cmp -s f.shcl ../nostamp3odd.shcl && grep -qxF "f.shcl: refusing to rewrite: line 2 was written for an older format and reads differently in this one; shcl upgrade converts the file first" "${tmpDir}/err" && "${cli}" upgrade f.shcl 2>/dev/null | grep -qx "q: \[a, b\]"'
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'dg4hm|set-old-format-clean|set --write --set b=2 f.shcl|0|cmp -s f.shcl <(printf "## SHCL format 3.0\na: x\nb: 2\n")'
	'dg2be|upgrade-fold-selector|upgrade --write f.shcl|7|cmp -s f.shcl ../foldsel.shcl && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && grep -qxF "f.shcl: line(s) 3 would still have an error once converted from 2.x; nothing written" "${tmpDir}/err"'
	'de02z|upgrade-from-2x-left|upgrade --write --from=2.0 f.shcl|7|cmp -s f.shcl ../left.shcl && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && grep -qxF "f.shcl: line(s) 2 would still have an error once converted from 2.x; nothing written" "${tmpDir}/err" && sed -e "s/^port: \(.*\)\$/port: \"\1\"/" -e "2s/\\\\/&&/" ../left.shcl > f.shcl && "${cli}" upgrade --write --from=2.0 f.shcl 2>/dev/null && "${cli}" check f.shcl >/dev/null 2>&1 && cp f.shcl ../left-again.shcl && "${cli}" upgrade --write --from=2.0 f.shcl 2>/dev/null && cmp -s f.shcl ../left-again.shcl && [[ "$(ls -A | wc -l | tr -d " ")" == 2 ]]'
	## The Format line after the block of a refused line led by a tilde is
	## found, so upgrade leaves the file alone rather than back it up again on
	## every run (2026101514324701).
	'de02s|upgrade-odd-name|upgrade --write f.shcl|0|cmp -s f.shcl <(printf "~x: \x60\x60\x60\n\tbody\n\t\x60\x60\x60\n##    Format   3\n") && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]] && "${cli}" upgrade --write f.shcl 2>/dev/null && [[ "$(ls -A | wc -l | tr -d " ")" == 1 ]]'
	## Taken out by 2026120908123388: a stamp line of an older format or a pin is ignored and kept as typed, so it no longer decides the format, gets a restamp or a hint, and H007 is retired.
	# 'ddqry|migrate-restamp|migrate --write f.shcl|0|cmp -s f.shcl <(printf "port: 80\n##    Format   3.0\n") && cmp -s f_backup_20261004-001500_format-v2.shcl <(printf "port: 80\n##    Format   2\n") && [[ "$(ls -A | wc -l | tr -d " ")" == 2 ]]'
	'dd84j|migrate-rodir|migrate --write ro/g.shcl|8|grep -qx "base:\[Boston\]" ro/g.shcl && grep -qiE "^ro/g_backup_20261004-001500_format-v2\.shcl: permission denied" "${tmpDir}/err" && ! grep -q "open " "${tmpDir}/err"'
)
if [[ "${onWindows}" == 1 ]]; then
	echo "cli-regress: skipping the save-target cases (POSIX fixtures; not judged on windows)"
fi
for sc in "${saveCases[@]}"; do
	IFS='|' read -r tid id argv wantRc holds <<<"${sc}"
	fTest "${tid}" "save-${id}"
	if [[ "${onWindows}" == 1 ]]; then
		fTestSkip; continue
	fi
	##	A caller in one group has nothing to tell apart. Under the gate that is a
	##	failure, as the /dev/full rows are: these two rows are the only cover the
	##	kept group has. The hosted ubuntu runner's user is in several groups.
	if [[ ( "${id}" == group || "${id}" == migrate-setgid ) && -z "${altGroup}" ]]; then
		if [[ -n "${SHCL_GATE_STRICT:-}" ]]; then
			echo "cli-regress: save-${id}: no second group for the caller and the gate requires one" >&2; nBad+=1; continue
		fi
		echo "cli-regress: skipping save-${id} (no second group for the caller)"
		echo "cli-regress save-${id}" >> "${SHCL_GATE_SKIPS:-/dev/null}"
		fTestSkip; continue
	fi
	## Root writes through a read-only directory.
	if [[ "${id}" == migrate-rodir && "$(id -u)" == 0 ]]; then
		fTestSkip; continue
	fi
	read -r -a args <<<"${argv}"
	for b in "${bindings[@]}"; do
		## Absolute, since the run is from inside the fixture directory.
		name="${b%%|*}"; cli="$(realpath -- "${b#*|}")"
		if [[ -d "${saveDir}" ]]; then chmod -R u+w "${saveDir}"; fi
		fSafeRmUnder_IfThere "${tmpDir}" "${saveDir}"; mkdir -p "${saveDir}"
		(cd "${saveDir}" && fSaveSetup "${id}")
		rc=0
		(cd "${saveDir}" && timeout 20 "${cli}" "${args[@]}" >"${tmpDir}/out" 2>"${tmpDir}/err" </dev/null) || rc=$?
		nRun+=1
		if ((rc != wantRc)); then
			echo "cli-regress: save-${id} [${name}]: exit ${rc}, expected ${wantRc}: $(head -c 200 "${tmpDir}/err")" >&2; nBad+=1; continue
		fi
		if ! (cd "${saveDir}" && eval "${holds}"); then
			echo "cli-regress: save-${id} [${name}]: afterwards, not true: ${holds}" >&2; nBad+=1
		fi
	done
done

## 2026101514324706: every loading subcommand prints the load's diagnostics
## once, on its error exits too. upgrade --write printed none when it refused,
## or when the backup or the save failed after the load. Each row's file has
## one E014 line, and it has to show up exactly once.
diagExits=(
	'de117|get-not-found|read|-|get f.shcl nope|3'
	'de118|get-bad-type|read|-|get --int f.shcl a|4'
	'de119|get-empty|read|-|get f.shcl e|2'
	'de11a|get-multiple|read|-|get f.shcl m|5'
	'de11b|get-strict|read|-|get --strictness=strict f.shcl a|6'
	'de11c|count-strict|read|-|count --strictness=strict f.shcl m|6'
	'de11d|instances-strict|read|-|instances --strictness=strict f.shcl m|6'
	'de11e|children-strict|read|-|children --strictness=strict f.shcl|6'
	'de11f|paths-strict|read|-|paths --strictness=strict f.shcl|6'
	'de11g|check|read|-|check f.shcl|6'
	'de11h|fmt-check|read|-|fmt --check f.shcl|6'
	'de11j|fmt-write-lost|lost|-|fmt --write f.shcl|7'
	'de11k|fmt-write-rodir|read|ro|fmt --write ro/f.shcl|8'
	'de11m|set-lost|lost|-|set --remove=val.m f.shcl|7'
	'de11n|set-write-lost|lost|-|set --write --remove=val.m f.shcl|7'
	'de11p|set-write-rodir|read|ro|set --write --set=d=1 ro/f.shcl|8'
	'de11q|migrate-two-way|twoway|-|migrate f.shcl|7'
	'de11r|migrate-write-two-way|twoway|-|migrate --write f.shcl|7'
	'de11s|migrate-check-lost|lost|-|migrate --check f.shcl|7'
	'de11t|migrate-write-taken|old|taken|migrate --write --from=2.0 f.shcl|8'
	'de11v|migrate-write-rodir|old|ro|migrate --write --from=2.0 ro/f.shcl|8'
	'de11w|upgrade-two-way|twoway|-|upgrade f.shcl|7'
	'de11x|upgrade-write-two-way|twoway|-|upgrade --write f.shcl|7'
	'de11y|upgrade-errors-left|left|-|upgrade --from=2.0 f.shcl|7'
	'de11z|upgrade-write-errors-left|left|-|upgrade --write --from=2.0 f.shcl|7'
	'de120|upgrade-write-taken|old|taken|upgrade --write f.shcl|8'
	'de121|upgrade-write-rodir|old|ro|upgrade --write ro/f.shcl|8'
)
fDiagFixture(){   ## fDiagFixture NAME: sets diagText and the E014 line's number
	case "$1" in
		read)   diagText='a:  x\nc 3\nm: 1\nm: 2\ne:\n'; diagLine=2 ;;
		lost)   diagText='val:\n\t\tm: 4\n\ts: 1\nc 3\n'; diagLine=4 ;;
		twoway) diagText='tags: a,b\nc 3\n'; diagLine=2 ;;
		old)    diagText='base:[Boston]\n\tlat: 42\nc 3\n'; diagLine=3 ;;
		left)   diagText='a: 1\nc 3\n'; diagLine=2 ;;
	esac
}
diagDir="${tmpDir}/diagexit"
for de in "${diagExits[@]}"; do
	IFS='|' read -r tid id fixture setup argv wantRc <<<"${de}"
	fTest "${tid}" "diag-exit-${id}"
	## A POSIX fixture, and root writes through a read-only directory.
	if [[ "${setup}" == ro && ( "${onWindows}" == 1 || "$(id -u)" == 0 ) ]]; then
		fTestSkip; continue
	fi
	fDiagFixture "${fixture}"
	want="line ${diagLine}: Error: E014 malformed line skipped: unexpected character after the path, at column 3"
	read -r -a args <<<"${argv}"
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="$(realpath -- "${b#*|}")"
		if [[ -d "${diagDir}" ]]; then chmod -R u+w "${diagDir}"; fi
		fSafeRmUnder_IfThere "${tmpDir}" "${diagDir}"; mkdir -p "${diagDir}/ro"
		case "${setup}" in
			ro)    printf '%b' "${diagText}" > "${diagDir}/ro/f.shcl"; chmod 0555 "${diagDir}/ro" ;;
			taken) printf '%b' "${diagText}" > "${diagDir}/f.shcl"; printf 'x\n' > "${diagDir}/f_backup_20261004-001500_format-v2.shcl" ;;
			*)     printf '%b' "${diagText}" > "${diagDir}/f.shcl" ;;
		esac
		if [[ "${argv}" == upgrade* ]]; then
			if [[ "${setup}" == ro ]]; then fPin2x "${diagDir}/ro/f.shcl"; else fPin2x "${diagDir}/f.shcl"; fi
		fi
		rc=0
		(cd "${diagDir}" && timeout 20 "${cli}" "${args[@]}" >/dev/null 2>"${tmpDir}/err" </dev/null) || rc=$?
		nRun+=1
		seen="$(tr -d '\r' < "${tmpDir}/err" | grep -cxF -- "${want}" || true)"
		if ((rc != wantRc)) || [[ "${seen}" != 1 ]]; then
			echo "cli-regress: diag-exit-${id} [${name}]: exit ${rc}, expected ${wantRc}; the E014 line ${seen} time(s), expected once: $(head -c 300 "${tmpDir}/err")" >&2; nBad+=1
		fi
	done
done

## 2026100307163904: migrate stamps a file right under its last comment, and a
## later banner on took the comment with the stamp. Run as a user would, one
## command after the other on the file, once with the migrated note and once
## without it.
infoBlock="$(printf '%b' '##\n## This config file format is SHCL.\n## "Simple Hierarchical Config Language"\n##    Format   3.0\n##    Home     https://github.com/yottacore/shcl\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##    Legal    SHCL is Copyright \xc2\xa9 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]. License: MIT. No warranty.\n##\n')"
banDir="${tmpDir}/banner"
for bc in 'ddf5t|stamp|p: 1\n## Owner: ops team\n' 'ddf5v|stamp-note|base:[Boston]\n## Owner: ops team\n'; do
	IFS='|' read -r tid id text <<<"${bc}"
	fTest "${tid}" "migrate-then-banner-${id}"
	want="$(printf '%b' "${text}" | sed 's/:\[Boston\]/: Boston/')"
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		fSafeRmUnder_IfThere "${tmpDir}" "${banDir}"; mkdir -p "${banDir}"
		printf '%b' "${text}" > "${banDir}/f.shcl"
		rc=0
		"${cli}" migrate --from=2.0 --write "${banDir}/f.shcl" >/dev/null 2>"${tmpDir}/err" </dev/null || rc=$?
		if ((rc == 0)); then
			printf 'banner\ton\n' | "${cli}" set --write "${banDir}/f.shcl" >/dev/null 2>"${tmpDir}/err" || rc=$?
		fi
		nRun+=1
		if ((rc != 0)); then
			echo "cli-regress: migrate-then-banner-${id} [${name}]: exit ${rc}: $(head -c 200 "${tmpDir}/err")" >&2; nBad+=1
		elif [[ "$(cat "${banDir}/f.shcl"; echo .)" != "${want}"$'\n\n'"${infoBlock}"$'\n.' ]]; then
			echo "cli-regress: migrate-then-banner-${id} [${name}]: the file afterwards: $(head -c 300 "${banDir}/f.shcl")" >&2; nBad+=1
		fi
	done
done

## 2026110613470302: upgrade took a line an author added inside 2.x's info
## block along with the block. The line stays where the block was.
fTest "dez6e" "upgrade-keeps-author-line"
upText='key: a, b\n\n#\n# This config file format is SHCL.\n# "Simple Hierarchical Config Language"\n#    Home     https://example.invalid/shcl\n#    Owner    ops team, call x1234 before changing\n#    Syntax   https://example.invalid/shcl/spec.md\n#    Legal    SHCL is Copyright \xc2\xa9 2026 Jim Collier. License: MIT. No warranty.\n#\n'
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	fSafeRmUnder_IfThere "${tmpDir}" "${banDir}"; mkdir -p "${banDir}"
	printf '%b' "${upText}" > "${banDir}/f.shcl"
	rc=0
	"${cli}" upgrade --from=2.0 --write "${banDir}/f.shcl" >/dev/null 2>"${tmpDir}/err" </dev/null || rc=$?
	nRun+=1
	if ((rc != 0)); then
		echo "cli-regress: upgrade-keeps-author-line [${name}]: exit ${rc}: $(head -c 200 "${tmpDir}/err")" >&2; nBad+=1
	elif [[ "$(cat "${banDir}/f.shcl"; echo .)" != "key: [a, b]"$'\n\n'"#    Owner    ops team, call x1234 before changing"$'\n\n'"${infoBlock}"$'\n.' ]]; then
		echo "cli-regress: upgrade-keeps-author-line [${name}]: the file afterwards: $(head -c 300 "${banDir}/f.shcl")" >&2; nBad+=1
	fi
done

## 2026110613470312: a remove of one field of a dotted pair wrote a bare line
## for the names the pair shared. The line left names them again.
fTest "dez6f" "remove-dotted-pair-write"
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	fSafeRmUnder_IfThere "${tmpDir}" "${banDir}"; mkdir -p "${banDir}"
	printf 'x: 0\na.b: 1\na.c: 2\nsrv.web.port: 1\nsrv.web.host: h\n' > "${banDir}/f.shcl"
	rc=0
	"${cli}" set --write --remove=a.b --remove=srv.web.port "${banDir}/f.shcl" >/dev/null 2>"${tmpDir}/err" </dev/null || rc=$?
	nRun+=1
	if ((rc != 0)); then
		echo "cli-regress: remove-dotted-pair-write [${name}]: exit ${rc}: $(head -c 200 "${tmpDir}/err")" >&2; nBad+=1
	elif [[ "$(cat "${banDir}/f.shcl"; echo .)" != $'x: 0\na.c: 2\nsrv.web.host: h\n## SHCL format 3.0\n.' ]]; then
		echo "cli-regress: remove-dotted-pair-write [${name}]: the file afterwards: $(head -c 300 "${banDir}/f.shcl")" >&2; nBad+=1
	fi
done

## migrate --write makes its copy, then the save fails. The file still holds
## the original, so the copy goes too, or it would refuse the next run at 8.
## The copy fits under a 1 KiB file-size cap and the migrated text, two stamp
## lines longer, does not, so the temp file's write fails with EFBIG. SIGXFSZ
## is ignored so it is an error and not a kill. POSIX only.
fTest dd6eg migrate-failed-save
if [[ "${onWindows}" == 1 ]]; then
	echo "cli-regress: skipping migrate-failed-save (POSIX file-size limit)"
	fTestSkip
else
	failDir="${tmpDir}/migfail"
	pad="$(printf '#%.0s' {1..980})"
	printf 'base:[Boston]\n\tlat: 42\n%s\n' "${pad}" > "${tmpDir}/migfail.src"
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		fSafeRmUnder_IfThere "${tmpDir}" "${failDir}"; mkdir -p "${failDir}"
		cp "${tmpDir}/migfail.src" "${failDir}/f.shcl"
		rc=0
		(trap '' XFSZ; ulimit -f 1; exec "${cli}" migrate --write "${failDir}/f.shcl" >/dev/null 2>"${tmpDir}/err" </dev/null) || rc=$?
		nRun+=1
		## An error naming the copy means the cap broke the copy, not the save.
		if [[ "${rc}" != 8 ]] || grep -q _backup_ "${tmpDir}/err"; then
			echo "cli-regress: migrate-failed-save [${name}]: exit ${rc}, expected 8 from the save: $(head -c 200 "${tmpDir}/err")" >&2; nBad+=1
		elif ! cmp -s "${failDir}/f.shcl" "${tmpDir}/migfail.src" || [[ -e "${failDir}/f_backup_20261004-001500_format-v2.shcl" ]]; then
			echo "cli-regress: migrate-failed-save [${name}]: afterwards: $(find "${failDir}" -mindepth 1 -printf '%f ')" >&2; nBad+=1
		fi
	done
fi

## The same for upgrade --write, whose fresh text, the info block added, is
## further over the cap (2026100313461649).
fTest ddmhx upgrade-failed-save
if [[ "${onWindows}" == 1 ]]; then
	echo "cli-regress: skipping upgrade-failed-save (POSIX file-size limit)"
	fTestSkip
else
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		fSafeRmUnder_IfThere "${tmpDir}" "${failDir}"; mkdir -p "${failDir}"
		cp "${tmpDir}/migfail.src" "${failDir}/f.shcl"
		fPin2x "${failDir}/f.shcl"
		rc=0
		(trap '' XFSZ; ulimit -f 1; exec "${cli}" upgrade --write "${failDir}/f.shcl" >/dev/null 2>"${tmpDir}/err" </dev/null) || rc=$?
		nRun+=1
		if [[ "${rc}" != 8 ]] || grep -q _backup_ "${tmpDir}/err"; then
			echo "cli-regress: upgrade-failed-save [${name}]: exit ${rc}, expected 8 from the save: $(head -c 200 "${tmpDir}/err")" >&2; nBad+=1
		elif ! cmp -s "${failDir}/f.shcl" "${tmpDir}/migfail.src" || [[ -n "$(find "${failDir}" -name '*_backup_*')" ]]; then
			echo "cli-regress: upgrade-failed-save [${name}]: afterwards: $(find "${failDir}" -mindepth 1 -printf '%f ')" >&2; nBad+=1
		fi
	done
fi

## A list in a diagnostic shows its first 3 values and counts the rest
## (20261007 item 13). The H001 hint on a field repeated over 400,000 lines was
## one 3.4 MB stderr line, every run. V004 on an array read as a string printed
## the whole array the same way.
fTest ddp8d diag-list-cap
awk 'BEGIN{ for (i = 0; i < 20000; i++) printf "item: v%d\n", i }' > "${tmpDir}/rep20k.shcl"
printf 'field: x\n\ttype: string\n\tallowed: [a]\n' > "${tmpDir}/allowa.shcl"
printf 'x: [p, q, r, s, t]\n' > "${tmpDir}/arr5.shcl"
printf 'x: [p, q, r]\n' > "${tmpDir}/arr3.shcl"
capWant=(
	"rep20k|get ${tmpDir}/rep20k.shcl item|line 20000: Hint: H001 'item' repeats as a bare leaf - did you mean 'item: [v0, v1, v2, ...]'? (and 19997 more)"
	"rep4|check -|line 4: Hint: H001 'x' repeats as a bare leaf - did you mean 'x: [a, b, c, ...]'? (and 1 more)"
	"rep3|check -|line 3: Hint: H001 'x' repeats as a bare leaf - did you mean 'x: [a, b, c]'?"
	"v004-arr5|check --schema=${tmpDir}/allowa.shcl ${tmpDir}/arr5.shcl|line 1: Error: V004 value not allowed at 'x': [p, q, r, ...] (and 2 more)"
	"v004-arr3|check --schema=${tmpDir}/allowa.shcl ${tmpDir}/arr3.shcl|line 1: Error: V004 value not allowed at 'x': [p, q, r]"
)
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	for w in "${capWant[@]}"; do
		IFS='|' read -r what cmd want <<<"${w}"
		read -r -a cmdArgv <<<"${cmd}"
		case "${what}" in
			rep4) stdinText=$'x: a\nx: b\nx: c\nx: d\n' ;;
			rep3) stdinText=$'x: a\nx: b\nx: c\n' ;;
			*)    stdinText="" ;;
		esac
		nRun+=1
		"${cli}" "${cmdArgv[@]}" <<<"${stdinText}" >/dev/null 2>"${tmpDir}/caperr" || true
		got="$(grep -E ' (H001|V004) ' "${tmpDir}/caperr" || true)"
		size="$(wc -c <"${tmpDir}/caperr")"
		if [[ "${got}" != "${want}" ]]; then
			echo "cli-regress: diag-list-cap [${name}]: ${what}: got: $(head -c 200 <<<"${got}")" >&2; nBad+=1
		elif ((size > 1000)); then
			echo "cli-regress: diag-list-cap [${name}]: ${what}: stderr is ${size} bytes" >&2; nBad+=1
		fi
	done
done

## 2 plain blocks that merge, so their children repeat, get H009 on the later
## block's line, naming the earlier one and the children, with the same bytes
## in all 4 (2026112015385902). A schema drops it once every child it lists
## is disavowed, and keeps it while one isn't.
fTest dfkwe merged-block-hint
printf 'planet:\n\tname: Earth\n\tr: 6371\nplanet:\n\tname: Mars\n\tr: 3389\n' > "${tmpDir}/twoblocks.shcl"
printf 'field: planet\nfield: planet.name\n\trepeat: [1, 2]\nfield: planet.r\n\trepeat: [1, 2]\n' > "${tmpDir}/twoblocks-all.shcl"
printf 'field: planet\nfield: planet.name\n\trepeat: [1, 2]\nfield: planet.r\n' > "${tmpDir}/twoblocks-one.shcl"
blockHint="line 4: Hint: H009 'name', 'r' repeat in 'planet', since this line and line 1 both open it with no value, so they are one block - for separate blocks, give each a value, as in 'planet: Earth'"
blockWant=(
	"plain|check ${tmpDir}/twoblocks.shcl|${blockHint}"
	"all-disavowed|check --schema=${tmpDir}/twoblocks-all.shcl ${tmpDir}/twoblocks.shcl|"
	"one-disavowed|check --schema=${tmpDir}/twoblocks-one.shcl ${tmpDir}/twoblocks.shcl|${blockHint}"
)
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	for w in "${blockWant[@]}"; do
		IFS='|' read -r what cmd want <<<"${w}"
		read -r -a cmdArgv <<<"${cmd}"
		nRun+=1
		"${cli}" "${cmdArgv[@]}" >/dev/null 2>"${tmpDir}/blockerr" || true
		got="$(grep -E ' H009 ' "${tmpDir}/blockerr" || true)"
		if [[ "${got}" != "${want}" ]]; then
			echo "cli-regress: merged-block-hint [${name}]: ${what}: got: $(head -c 300 <<<"${got}")" >&2; nBad+=1
		fi
	done
done

## Names ignore case, so a repeat spelled 2 ways is one H001, and the hint
## lists each spelling (2026111217560122).
fTest dfkwf h001-case-spellings
spellWant=(
	"two|Order: a\norder: b\n|line 2: Hint: H001 'order' repeats as a bare leaf - did you mean 'order: [a, b]'? - 'Order', 'order' are spellings of one name, since names ignore case"
	"same|order: a\norder: b\n|line 2: Hint: H001 'order' repeats as a bare leaf - did you mean 'order: [a, b]'?"
	"many|Aa: 1\naA: 2\nAA: 3\naa: 4\nAa: 5\n|line 5: Hint: H001 'aa' repeats as a bare leaf - did you mean 'aa: [1, 2, 3, ...]'? (and 2 more) - 'Aa', 'aA', 'AA', ... (and 1 more) are spellings of one name, since names ignore case"
)
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	for w in "${spellWant[@]}"; do
		IFS='|' read -r what text want <<<"${w}"
		nRun+=1
		# shellcheck disable=SC2059  ## the row's text is the format, for its \n
		printf "${text}" | "${cli}" check - >/dev/null 2>"${tmpDir}/spellerr" || true
		got="$(grep -E ' H001 ' "${tmpDir}/spellerr" | head -n 1 || true)"
		if [[ "${got}" != "${want}" ]]; then
			echo "cli-regress: h001-case-spellings [${name}]: ${what}: got: $(head -c 300 <<<"${got}")" >&2; nBad+=1
		fi
	done
done

##	2026100814455655: --json has to read back through the two readers the help
##	names. jq -c . writes each line back byte for byte, which pins the escaping
##	to jq's, and jq and PowerShell's ConvertFrom-Json have to decode the same
##	path, value and line, compared as base64 so a line break or a control
##	character in a value cannot hide. Every corpus input and a file holding
##	every control character, through paths, children and instances. PowerShell
##	before 7.5 has no -DateKind and turns a value that looks like a date into
##	a DateTime, so there only the path and line are compared. A newer pwsh runs
##	that way too, so the 7.4 path gets checked on any host (2026101905321200).
fTest ddqj7 json-reads-back
if command -v jq >/dev/null 2>&1; then
	jsonCtl=""
	for code in $(seq 1 31) 127; do jsonCtl+="$(printf '\xe2\x97\x89U+%04X\xe2\x97\x89' "${code}")"; done
	{
		printf 'ctl: "%s"\n' "${jsonCtl}"
		printf 'q: \x27say "hi" \\ / \xe2\x80\xa8 \xf0\x9f\x98\x80 \xc3\xa9\x27\n'
		printf 'when: 2026-10-09T10:00:00Z\n"a.b(c)": x\nr:\n\t\x60\x60\x60\n\tline\\one\n\t"two"\n\t\x60\x60\x60\ne:\nk: 1\nk: 2\n'
	} > "${tmpDir}/jsonctl.shcl"
	cat > "${tmpDir}/json-back.ps1" <<'PSEOF'
$enc = [Text.UTF8Encoding]::new($false)
$dateKind = (Get-Command -Name ConvertFrom-Json).Parameters.ContainsKey('DateKind') -and $args[1] -ne 'nodate'
foreach ($line in [IO.File]::ReadAllLines($args[0], $enc)) {
	if ($dateKind) { $o = ConvertFrom-Json -InputObject $line -DateKind String } else { $o = ConvertFrom-Json -InputObject $line }
	$value = '-'
	if ($dateKind) { $value = [Convert]::ToBase64String($enc.GetBytes([string]$o.value)) }
	'{0} {1} {2}' -f [Convert]::ToBase64String($enc.GetBytes([string]$o.path)), $value, $o.line
}
PSEOF
	havePwsh=0; command -v pwsh >/dev/null 2>&1 && havePwsh=1
	for b in "${bindings[@]}"; do
		name="${b%%|*}"; cli="${b#*|}"
		: > "${tmpDir}/json.lines"
		for f in "${repoDir}"/project/conformance/*/input.shcl "${tmpDir}/jsonctl.shcl"; do
			"${cli}" paths --json "${f}" >> "${tmpDir}/json.lines" 2>/dev/null || true
			"${cli}" children --json "${f}" >> "${tmpDir}/json.lines" 2>/dev/null || true
		done
		"${cli}" instances --json "${tmpDir}/jsonctl.shcl" k >> "${tmpDir}/json.lines" 2>/dev/null || true
		nRun+=1
		nLines="$(wc -l < "${tmpDir}/json.lines")"
		if ((nLines < 500)); then
			echo "cli-regress: json-reads-back [${name}]: only ${nLines} line(s) of --json output" >&2; nBad+=1; continue
		fi
		## jq on windows ends its lines with CR LF. It escapes a CR inside a
		## string, so a bare one can only be a line end, and the CLI's side
		## keeps its own so a CR from the CLI still fails.
		if ! jq -c . < "${tmpDir}/json.lines" > "${tmpDir}/json.crlf" 2>"${tmpDir}/json.err"; then
			echo "cli-regress: json-reads-back [${name}]: jq refused a line: $(head -c 300 "${tmpDir}/json.err")" >&2; nBad+=1; continue
		fi
		tr -d '\r' < "${tmpDir}/json.crlf" > "${tmpDir}/json.back"
		if ! cmp -s "${tmpDir}/json.lines" "${tmpDir}/json.back"; then
			echo "cli-regress: json-reads-back [${name}]: jq -c . writes a line back differently:" >&2
			diff "${tmpDir}/json.lines" "${tmpDir}/json.back" | head -n 4 >&2 || true
			nBad+=1; continue
		fi
		((havePwsh)) || continue
		for psMode in full nodate; do
			if ! env -u DISPLAY pwsh -NoProfile -NonInteractive -File "${tmpDir}/json-back.ps1" "${tmpDir}/json.lines" "${psMode}" > "${tmpDir}/json.ps" 2>"${tmpDir}/json.err" </dev/null; then
				echo "cli-regress: json-reads-back [${name}]: ConvertFrom-Json refused a line: $(head -c 300 "${tmpDir}/json.err")" >&2; nBad+=1; break
			fi
			## Without -DateKind the value column is '-' on that side, so jq
			## writes the '-' too. An empty value leaves 2 spaces, and blanking
			## it after with a field split took the line number instead.
			blankValue=0
			[[ "$(head -n 1 "${tmpDir}/json.ps" | cut -d ' ' -f 2)" == - ]] && blankValue=1
			jq -r --argjson blank "${blankValue}" '"\(.path | @base64) \(if $blank == 1 then "-" else (.value | @base64) end) \(.line)"' < "${tmpDir}/json.lines" | tr -d '\r' > "${tmpDir}/json.jq"
			if ! diff <(tr -d '\r' < "${tmpDir}/json.ps") "${tmpDir}/json.jq" > "${tmpDir}/json.diff"; then
				echo "cli-regress: json-reads-back [${name}]: ConvertFrom-Json (${psMode}) and jq decode a line differently:" >&2
				head -n 4 "${tmpDir}/json.diff" >&2
				nBad+=1; break
			fi
			## A pwsh with no -DateKind already ran the nodate path.
			if ((blankValue)); then break; fi
		done
	done
	if ((havePwsh == 0)); then
		if [[ -n "${SHCL_GATE_STRICT:-}" && "$(uname -s)" == Linux ]]; then
			echo "cli-regress: json-reads-back: no pwsh here and the gate requires it" >&2; nBad+=1
		fi
		echo "cli-regress: json-reads-back: skipping the ConvertFrom-Json half (no pwsh here)"
		echo "cli-regress json-reads-back pwsh" >> "${SHCL_GATE_SKIPS:-/dev/null}"
	fi
else
	if [[ -n "${SHCL_GATE_STRICT:-}" && "$(uname -s)" == Linux ]]; then
		echo "cli-regress: json-reads-back: no jq here and the gate requires it" >&2; nBad+=1
	fi
	echo "cli-regress: skipping json-reads-back (no jq here)"
	fTestSkip
	echo "cli-regress json-reads-back" >> "${SHCL_GATE_SKIPS:-/dev/null}"
fi
fTestEnd

## The help text is a column-aligned table sitting at exactly 80 wide, and it is
## hand-duplicated in four CLIs, so one added word wraps it in every terminal at
## once and nothing else here would notice. Only help is checked: about and
## donate include the copyright symbol and the author ID by design, so a byte
## count is not a column count there, and neither is aligned anyway.
maxCols=80
## The narrowed helps and the code table are cut from the same text and make
## the same 80-column promise, and there are far too many of them to eyeball.
## Both lists come from the CLI under test, so a new code or subcommand is
## covered without a second list to keep in step.
fHelpTexts(){   ## fHelpTexts CLI: every help and code text, one command line each
	local sub code
	printf '%s\n' help --help explain
	while read -r sub; do
		if [[ -n "${sub}" ]]; then echo "help ${sub}"; fi
	done < <("$1" help 2>/dev/null </dev/null | { grep -oE '^  shcl [a-z]+' || true ;} | awk '{print $2}' | sort -u)
	while read -r code; do
		if [[ -n "${code}" ]]; then echo "explain ${code}"; fi
	done < <("$1" explain 2>/dev/null </dev/null | { grep -oE '^[EHV][0-9]+' || true ;})
	## Retired codes are not in the listing; the reference's table names them.
	while read -r code; do
		if [[ -n "${code}" ]]; then echo "explain ${code}"; fi
	done < <(sed -n '/^const RETIRED: &str = "/,/^";$/p' "${repoDir}/source/rust/src/main.rs" | { grep -oE '^[EHV][0-9]+' || true ;})
}
fTest dcrhg help-width
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	mapfile -t checks < <(fHelpTexts "${cli}")
	for cmd in "${checks[@]}"; do
		read -r -a cmdArgv <<<"${cmd}"
		text="$("${cli}" "${cmdArgv[@]}" 2>/dev/null </dev/null || true)"
		nRun+=1
		## explain E023 shows the escape mark, U+25C9, which is one column wide.
		## It stands in as one ASCII byte, so anything else outside ASCII still
		## fails.
		if [[ "${cmd}" == explain* ]]; then text="${text//$'\xe2\x97\x89'/@}"; fi
		if [[ -z "${text}" ]]; then
			echo "cli-regress: help-width [${name}]: ${cmd} printed nothing" >&2; nBad+=1; continue
		fi
		## ASCII first: it is what makes the byte count a column count. One awk
		## for the three checks, since this runs for every help and code.
		while IFS= read -r wide; do
			echo "cli-regress: help-width [${name}]: ${cmd} ${wide}" >&2; nBad+=1
		done < <(LC_ALL=C awk -v m="${maxCols}" '
			/[^ -~]/ { ascii = 1 }
			/\t/ { tab = 1 }
			length($0) > m { print "line " NR " is " length($0) " columns: " substr($0, 1, 40) }
			END { if (ascii) print "is not plain ASCII"; if (tab) print "prints hard tabs" }' <<<"${text}")
	done
done

## Each option names in parentheses the subcommands it belongs to, and three of
## them used to say "all but" a list, so each new subcommand that took none of
## those options joined them unseen - three times over. What a subcommand takes
## is asked of the CLI itself, since an option it does not use is refused as
## "not valid for CMD", and the parentheses have to name exactly that set.
## "(same)", or no parentheses at all, repeats the entry above.
fTest dcvdw option-entries
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	helpText="$("${cli}" help 2>/dev/null </dev/null)"
	## Every option the completions offer must have an entry in the help. The
	## scope check below walks the entries the help prints, so an option with no
	## entry at all was invisible to it - `--write` had none for three rounds
	## (20260918b item 34). The completion table is the list check-completions
	## holds against the CLI's own.
	mapfile -t offered < <(grep -oE "echo '[^']*'" "${repoDir}/source/completions/shcl.bash" | grep -oE -e '--[a-z0-9-]+' | sort -u)
	((${#offered[@]} >= 10)) || { echo "cli-regress: option-entries [${name}]: only ${#offered[@]} option(s) found in the completions" >&2; nBad+=1; }
	for o in "${offered[@]}"; do
		nRun+=1
		grep -qE "^  ${o}([=,[:space:]]|$)" <<<"${helpText}" || {
			echo "cli-regress: option-entries [${name}]: ${o} is offered by the completions and has no entry in the help" >&2; nBad+=1
		}
	done
done
fTest dct4y option-scopes
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	helpText="$("${cli}" help 2>/dev/null </dev/null)"
	mapfile -t cmds < <(printf '%s\n' "${helpText}" | { grep -oE '^  shcl [a-z]+' || true ;} | awk '{print $2}' | { grep -vxE 'help|about' || true ;} | sort -u)
	nOpts=0
	claim=""
	while IFS=$'\t' read -r spell par; do
		opt="${spell%%=*}"
		if [[ -n "${par}" && "${par}" != "(same"* ]]; then
			claim=""
			for w in ${par//[^a-z]/ }; do
				for c in "${cmds[@]}"; do
					if [[ "${w}" == "${c}" ]]; then claim+="${c} "; fi
				done
			done
			claim="$(tr ' ' '\n' <<<"${claim}" | sort -u | xargs)"
		fi
		probe="${opt}"
		if [[ "${spell}" == *=* ]]; then
			v="${spell#*=}"
			case "${v}" in
				*'|'*) v="${v%%|*}" ;;
				*=*)   v="a=1" ;;
				FORMAT) v="2.0" ;;
				*)     v="x" ;;
			esac
			probe="${opt}=${v}"
		fi
		takes=""
		for c in "${cmds[@]}"; do
			## Through a file, not a pipe into grep: under pipefail the refusal's
			## own exit 1 would fail the pipe whatever grep found. And matched with
			## a builtin, since this runs once per option per subcommand.
			"${cli}" "${c}" "${probe}" </dev/null >/dev/null 2>"${tmpDir}/said" || true
			said=""; IFS= read -r -d '' said <"${tmpDir}/said" || true
			[[ "${said}" == *"not valid for ${c}"* ]] || takes+="${c} "
		done
		takes="$(tr ' ' '\n' <<<"${takes}" | sort -u | xargs)"
		nOpts=$((nOpts + 1)); nRun+=1
		if [[ "${claim}" != "${takes}" ]]; then
			echo "cli-regress: option-scopes [${name}]: ${opt}: the help names (${claim}), the CLI takes it on (${takes})" >&2; nBad+=1
		fi
	done < <(printf '%s\n' "${helpText}" | awk '
		/^Options \(/ { on = 1; next }
		on && /^[^ ]/ { on = 0 }
		!on { next }
		/^  --/ {
			if (spell != "") print spell "\t" par
			spell = $1; par = ""; inpar = 0
			d = substr($0, 42)
			if (substr(d, 1, 1) == "(") { inpar = 1 }
			if (inpar) { par = d; if (index(d, ")")) { par = substr(d, 1, index(d, ")")); inpar = 0 } }
			next
		}
		inpar {
			d = substr($0, 42)
			if (index(d, ")")) { par = par substr(d, 1, index(d, ")")); inpar = 0 } else { par = par d }
		}
		END { if (spell != "") print spell "\t" par }')
	if ((nOpts < 10)); then
		echo "cli-regress: option-scopes [${name}]: only ${nOpts} option(s) found in the help" >&2; nBad+=1
	fi
done

## `help CMD` takes the full help's paragraphs that open with CMD's name. It
## took any line starting with it, so set's paragraph, rewrapped to start a line
## with "fmt writes it.", showed up as fmt's help (20261007 item 7). Every prose
## line in a narrowed help has to come from a paragraph opening with that
## command, and every such paragraph has to be there whole. The usage, type and
## option blocks are cut by their own rules and checked above.
fTest ddp8c help-own-paragraphs
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	"${cli}" help </dev/null >"${tmpDir}/fullhelp" 2>/dev/null || true
	## `help help` is the full text.
	mapfile -t cmds < <({ grep -oE '^  shcl [a-z]+' "${tmpDir}/fullhelp" || true ;} | awk '{print $2}' | { grep -vx help || true ;} | sort -u)
	((${#cmds[@]} >= 10)) || { echo "cli-regress: help-own-paragraphs [${name}]: only ${#cmds[@]} subcommand(s) found in the help" >&2; nBad+=1; }
	for c in "${cmds[@]}"; do
		nRun+=1
		"${cli}" help "${c}" </dev/null >"${tmpDir}/cmdhelp" 2>/dev/null || true
		while IFS= read -r stray; do
			echo "cli-regress: help-own-paragraphs [${name}]: help ${c}: ${stray}" >&2; nBad+=1
		done < <(awk -v cmd="${c} " '
			BEGIN { start = 1 }
			FNR == NR {
				if ($0 == "") { start = 1; next }
				if (start) { head = $0; start = 0; n++ }
				if (head ~ /^(shcl - |Usage:|Types \(|Options \()/) next
				whose[$0] = head; para[n] = para[n] $0 "\n"; first[n] = head
				next
			}
			{ got = got $0 "\n" }
			($0 in whose) && index(whose[$0], cmd) != 1 {
				print "line " FNR " is from the paragraph opening \"" substr(whose[$0], 1, 30) "\""
			}
			END {
				for (i = 1; i <= n; i++)
					if (index(first[i], cmd) == 1 && !index(got, para[i]))
						print "leaves out its own paragraph opening \"" substr(first[i], 1, 30) "\""
			}' "${tmpDir}/fullhelp" "${tmpDir}/cmdhelp")
	done
done

## The man page sits next to that help and had nothing holding it to the same
## width; rendered at 80 it already had one 81-column line, from an example
## block nroff does not fill. Rendered rather than read, because the source's
## line lengths are not the page's. The overstrike sequences nroff writes for
## bold come off first, or every emphasized line reads as double its width.
## Only man-db's man takes a file and these options. macOS and the BSDs have
## mandoc instead, and its width option means the same.
manPage="${repoDir}/source/man/shcl.1"
if [[ "$(man --version 2>/dev/null || true)" == "man "[0-9]* ]]; then manCmd=(env MANWIDTH=80 MAN_KEEP_FORMATTING='' man --nh --nj -l)
elif command -v mandoc >/dev/null 2>&1; then manCmd=(mandoc -T ascii -O width=80)
else manCmd=(); fi
fTest dcbc4 man-width
if [[ -f "${manPage}" ]] && ((${#manCmd[@]})); then
	rendered="$("${manCmd[@]}" "${manPage}" 2>/dev/null | sed $'s/.\b//g' || true)"
	nRun+=1
	if [[ -z "${rendered}" ]]; then
		echo "cli-regress: man-width: the page rendered to nothing" >&2; nBad+=1
	else
		while IFS= read -r wide; do
			echo "cli-regress: man-width: line ${wide}" >&2; nBad+=1
		done < <(LC_ALL=C awk -v m="${maxCols}" 'length($0) > m { print NR " is " length($0) " columns: " substr($0, 1, 40) }' <<<"${rendered}")
	fi
else
	##	Under the gate a missing man is a failure, as the /dev/full rows are: this
	##	is the only check holding the page to 80 columns. Git Bash on windows has
	##	no man, which is a fact of the platform rather than a missing tool.
	if [[ -n "${SHCL_GATE_STRICT:-}" && "${onWindows}" == 0 ]]; then
		echo "cli-regress: man-width: no man-db or mandoc here and the gate requires it" >&2; nBad+=1
	fi
	echo "cli-regress: skipping the man page width check (no man-db or mandoc here)"
	fTestSkip
	echo "cli-regress man-width" >> "${SHCL_GATE_SKIPS:-/dev/null}"
fi

## Review 20261007: 2.x escape forms in the help, the code texts, the about
## text and the man page as rendered above, which no row prints whole.
fTest ddrkk help-no-2x-escapes
for b in "${bindings[@]}"; do
	name="${b%%|*}"; cli="${b#*|}"
	mapfile -t checks < <(fHelpTexts "${cli}")
	checks+=(--about --donate)
	if ((${#checks[@]} < 20)); then
		echo "cli-regress: help-no-2x-escapes [${name}]: only ${#checks[@]} help text(s) found" >&2; nBad+=1
	fi
	for cmd in "${checks[@]}"; do
		read -r -a cmdArgv <<<"${cmd}"
		text="$("${cli}" "${cmdArgv[@]}" 2>/dev/null </dev/null || true)"
		nRun+=1
		fFind2x "${tmpDir}/esc2x-help" "[${name}] ${cmd}" "${text}"
	done
done
fFind2x "${tmpDir}/esc2x-help" "man page" "${rendered:-}"
if [[ -s "${tmpDir}/esc2x-help" ]]; then
	while IFS= read -r hit; do
		echo "cli-regress: help-no-2x-escapes: ${hit}" >&2; nBad+=1
	done <"${tmpDir}/esc2x-help"
fi
fTestEnd

if ((nBad)); then
	echo "cli-regress: ${nBad} of ${nRun} check(s) failed" >&2
	exit 1
fi
echo "cli-regress: OK: ${#rows[@]} row(s) across ${#bindings[@]} binding(s), ${nRun} check(s)"

##	History:
##		2026-08-30  Created, pinning the CLI defects from the 20260829 and
##		            20260830 rounds that no corpus case can express.
##		2026-08-31  Help width, after the help text was found sitting at exactly
##		            80 columns with nothing to fail on.
##		2026-09-08  Man page width, rendered at 80, after the page next to that
##		            help was found with an 81-column example line.
##		2026-09-29  Exact stderr ('=' field), for diagnostic order.
##		2026-10-06  Takes BSD stat and head, and stops with a message when there
##		            is no timeout.
##		2026-10-06  broken-pipe, migrate-taken and man-width run on BSD tools.
##		2026-10-10  2.x escape forms (\n, \t, two backslashes) fail in the help,
##		            the code texts, the man page and every row's output.
##		2026-11-01  --version is the version line, then the copyright line.
##		2026-11-01  version-then-copyright counts lines on BSD wc, which pads.
##		2026-11-07  @dir, and set --write to a folder or a directory-shaped path.
##		2026-11-20  --from=FORMAT, in place of --from-2x, which is a usage error now.
##		2026-11-21  --from-2x points at --from=2.0, and migrate says when --from made a file current.
##		2026-11-23  The wait rows write their fill with printf, since uutils cat
##		            grows the pipe to hold all of it.
##		2026-11-23  A row with an argument that isn't UTF-8 passes its argv to
##		            timeout in a file, since uutils timeout refuses it.
##		2026-12-21  stdin-error-midway, an error after part of stdin was read.
##		2026-12-21  look-fault-set and look-fault-wait, set --write with its looks
##		            at FILE failing for a moment.
##		2026-12-22  dgzam to dgzb1, an index and the order after equal blocks and lists.
##		2026-12-22  dgzj9 to dgzjk, comments and lists at an array line with fields, and old formats' index lines past equal blocks.
##		2026-12-22  dgzn4, 2 late twins that fold into one node.
