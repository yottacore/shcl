#!/usr/bin/env bash

##	Purpose:
##		Float handling must not follow the host program's locale. The C library
##		converts both directions through calls that do - strtod and printf -
##		and under a comma-decimal locale it once wrote 1.5 as "1" and read every
##		float back as a bad type. No corpus case can ask for a locale, so the
##		fix went in with nothing pinning it.
##
##		This builds a comma-decimal locale from a definition of its own (no
##		system locale is guaranteed to have one, and generating one needs no
##		privileges) and runs the whole C corpus under it, then the CLI end to
##		end on the same document.
##
##		Then the Python CLI under Latin-1, EUC-JP, Big5 and GB18030 locales,
##		which must still read every argument as UTF-8 and refuse one that isn't.
##	Syntax:
##		check-locale.bash [ROOT]
##	Exit: 0 = clean or skipped, 1 = a check failed, 2 = usage or missing input.
##	History: At bottom of script.

##	Copyright (c) 2026 Bubbles
##	Licensed under The MIT License (MIT). Full text at:
##		https://mit-license.org/
##	SPDX-License-Identifier: MIT


set -Eeuo pipefail

# shellcheck source-path=SCRIPTDIR
source "$(dirname -- "${BASH_SOURCE[0]}")/include/test-id.bash"
# shellcheck source-path=SCRIPTDIR
source "$(dirname -- "${BASH_SOURCE[0]}")/include/safe-rm.bash"
testWhere=check-locale; testCounter=nBad

repoDir="${1:-$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)}"
[[ -d "${repoDir}" ]] || { echo "check-locale: no such directory: ${repoDir}" >&2; exit 2 ;}

##	Both come from libc's own packaging, so a machine missing them is one where
##	no locale could be built at all. Loud rather than silent: a gate nobody
##	notices has stopped running is worse than one that fails.
if ! command -v localedef >/dev/null 2>&1 || [[ ! -e /usr/share/i18n/locales/POSIX ]]; then
	## Under the gate a skip is a failure: a runner that loses a tool would
	## otherwise report OK forever. Locally it stays a skip.
	if [[ -n "${SHCL_GATE_STRICT:-}" ]]; then
		echo "check-locale: localedef or the POSIX locale source is missing, and the gate requires it" >&2
		exit 1
	fi
	echo "check-locale: SKIPPED - localedef or the POSIX locale source is missing"
	echo check-locale >> "${SHCL_GATE_SKIPS:-/dev/null}"
	exit 0
fi

work=''; fSafeTmpDir work; trap 'fSafeRm "${work}"' EXIT

##	POSIX for every category except the numeric one, which is the whole point.
##	A real locale (de_DE and friends) would do, but none is guaranteed present.
{
	printf 'LC_NUMERIC\ndecimal_point "<U002C>"\nthousands_sep "<U002E>"\ngrouping 3;3\nEND LC_NUMERIC\n\n'
	for cat in LC_CTYPE LC_COLLATE LC_TIME LC_MONETARY LC_MESSAGES LC_PAPER; do
		printf '%s\ncopy "POSIX"\nEND %s\n\n' "${cat}" "${cat}"
	done
} > "${work}/commadec"
mkdir -p "${work}/loc"
##	-c to write the locale anyway: POSIX defines none of the address-book
##	categories, so it warns about each missing one and exits nonzero. Whether it
##	worked is decided by reading the locale back, not by the exit status.
localedef -c -i "${work}/commadec" -f UTF-8 "${work}/loc/commadec.UTF-8" >"${work}/localedef.log" 2>&1 || true
export LOCPATH="${work}/loc"
point="$(LC_ALL=commadec.UTF-8 locale decimal_point 2>/dev/null || true)"
if [[ "${point}" != "," ]]; then
	echo "check-locale: the built locale's decimal point is '${point}', not a comma:" >&2
	tail -n 5 "${work}/localedef.log" >&2
	exit 2
fi

declare -i nBad=0
fBad(){ echo "check-locale: $1" >&2; nBad+=1 ;}

##	The library, through the corpus runner. SHCL_TEST_LC_NUMERIC is what tells
##	it to take the numeric category from the environment instead of pinning C.
##	Its own per-test lines stay in its log; the tail on a failure leaves them
##	out, so what shows is the failure.
fTest dc117 the C corpus under a comma-decimal locale
cc -std=c11 -O2 -Wall -Wextra -Werror -I"${repoDir}/source/c" \
	"${repoDir}/source/c/tests/conformance.c" -o "${work}/conformance" -lm -lpthread \
	|| { echo "check-locale: the corpus runner did not build" >&2; exit 2 ;}
LC_ALL=commadec.UTF-8 SHCL_TEST_LC_NUMERIC=1 "${work}/conformance" "${repoDir}/project/conformance" \
	> "${work}/corpus.out" 2>&1 || { fBad "the corpus fails under a comma-decimal locale:"
		{ grep -vE '^(PASS|SKIP) [0-9a-z-]{5} c ' "${work}/corpus.out" || true; } | tail -n 5 >&2 ;}

##	A C program built here has to take the comma from the environment, or every
##	check below passes whether or not the library handles it.
printf '#include <locale.h>\n#include <stdio.h>\nint main(void) { setlocale(LC_ALL, ""); printf("%%.1f\\n", 1.5); return 0; }\n' > "${work}/probe.c"
cc -std=c11 -O2 "${work}/probe.c" -o "${work}/probe" || { echo "check-locale: the locale probe did not build" >&2; exit 2 ;}
probed="$(LC_ALL=commadec.UTF-8 "${work}/probe" || true)"
[[ "${probed}" == "1,5" ]] || { echo "check-locale: a C program here does not adopt the built locale (printed '${probed}')" >&2; exit 2 ;}

##	And the same property end to end, which is what a user sees. The shipped CLI
##	pins its own locale at startup, so it cannot fail here by itself. A copy
##	with the pin turned into adopting the environment is what reaches the
##	library's own handling.
cc -std=c11 -O2 -Wall -Wextra -Werror -I"${repoDir}/source/c" \
	"${repoDir}/source/c/cmd/shcl/main.c" -o "${work}/shcl" -lm \
	|| { echo "check-locale: the C CLI did not build" >&2; exit 2 ;}
pin='setlocale(LC_ALL, "C");'
grep -qF -- "${pin}" "${repoDir}/source/c/cmd/shcl/main.c" || { echo "check-locale: main.c no longer pins its locale with ${pin}" >&2; exit 2 ;}
mkdir -p "${work}/envcli"
sed 's/setlocale(LC_ALL, "C");/setlocale(LC_ALL, "");/' "${repoDir}/source/c/cmd/shcl/main.c" > "${work}/envcli/main.c"
cc -std=c11 -O2 -Wall -Wextra -Werror -I"${repoDir}/source/c" -I"${repoDir}/source/c/cmd/shcl" \
	"${work}/envcli/main.c" -o "${work}/shcl-env" -lm \
	|| { echo "check-locale: the C CLI did not build with its locale unpinned" >&2; exit 2 ;}
printf 'ratio: 3.5\ntiny: 0.125\nbig: 1.5e300\nneg: -0.5\n' > "${work}/floats.shcl"
LC_ALL=C "${work}/shcl" fmt "${work}/floats.shcl" > "${work}/plain.out" 2>&1 || true
for cli in shcl shcl-env; do
	if [[ "${cli}" == shcl ]]; then fTest dcqgj the C CLI with its locale pinned under a comma-decimal locale
	else fTest dcqgk the C CLI adopting a comma-decimal locale; fi
	LC_ALL=commadec.UTF-8 "${work}/${cli}" fmt "${work}/floats.shcl" > "${work}/comma.out" 2>&1 || true
	if ! cmp -s "${work}/plain.out" "${work}/comma.out"; then
		fBad "${cli} formats floats differently under a comma-decimal locale:"
		diff "${work}/plain.out" "${work}/comma.out" | head -n 6 >&2 || true
	fi
	grep -q '^ratio: 3\.5$' "${work}/comma.out" || fBad "${cli} did not write 3.5 under a comma-decimal locale"
	## fmt passes the text through; a typed read is what converts it.
	got="$(LC_ALL=commadec.UTF-8 "${work}/${cli}" get --float "${work}/floats.shcl" ratio 2>&1 || true)"
	[[ "${got}" == "3.5" ]] || fBad "${cli} read ratio as '${got}' under a comma-decimal locale, not 3.5"
done

##	Arguments are UTF-8 whatever the locale, as the reference reads them. Python
##	decodes argv and encodes paths by the locale, so under Latin-1 a UTF-8 "u
##	umlaut" was saved as 4 bytes at exit 0, and a path holding one missed.
localedef -c -i POSIX -f ISO-8859-1 "${work}/loc/latin.ISO-8859-1" >"${work}/localedef-latin.log" 2>&1 || true
charmap="$(LC_ALL=latin.ISO-8859-1 locale charmap 2>/dev/null || true)"
[[ "${charmap}" == "ISO-8859-1" ]] || { echo "check-locale: the built Latin-1 locale reads as '${charmap}'" >&2; exit 2 ;}
pyCli="${repoDir}/source/python/cmd/shcl/main.py"
uml="$(printf '\xc3\xbc')"
fTest dfyap the Python CLI writes a set value as UTF-8 under a Latin-1 locale
LC_ALL=latin.ISO-8859-1 python3 "${pyCli}" set --write --set "city=Z${uml}rich" "${work}/latin.shcl" >/dev/null 2>&1 || fBad "python set --write failed under a Latin-1 locale"
line="$(head -n 1 "${work}/latin.shcl" 2>/dev/null | od -An -tx1 | tr -d ' \n' || true)"
[[ "${line}" == "636974793a205ac3bc726963680a" ]] || fBad "python wrote 'city: Z(u umlaut)rich' as bytes ${line} under a Latin-1 locale"
fTest dfyaq the Python CLI opens a path and finds a query with UTF-8 text under a Latin-1 locale
cp "${work}/latin.shcl" "${work}/Z${uml}.shcl"
printf '"Z%s": 1\n' "${uml}" > "${work}/key.shcl"
got="$(LC_ALL=latin.ISO-8859-1 python3 "${pyCli}" get "${work}/Z${uml}.shcl" city 2>&1 || true)"
[[ "${got}" == "Z${uml}rich" ]] || fBad "python read city from a UTF-8 path as '${got}' under a Latin-1 locale"
got="$(LC_ALL=latin.ISO-8859-1 python3 "${pyCli}" get "${work}/key.shcl" "\"Z${uml}\"" 2>&1 || true)"
[[ "${got}" == "1" ]] || fBad "python read a UTF-8 key as '${got}' under a Latin-1 locale"
fTest dfyar the Python CLI refuses an argument that is not UTF-8 under a Latin-1 locale
rc=0; got="$(LC_ALL=latin.ISO-8859-1 python3 "${pyCli}" get "${work}/key.shcl" "Z$(printf '\xff')" 2>&1)" || rc=$?
[[ "${rc}" == 1 && "${got}" == "invalid argument encoding (expected UTF-8)" ]] || fBad "python took a non-UTF-8 argument under a Latin-1 locale (exit ${rc}: ${got})"

##	The rerun took argv's bytes back through Python's codec, which isn't the C library's under EUC-JP, Big5 or GB18030, so U+4E00 was saved as other text at exit 0, and GB18030 lost a trailing partial sequence (2026121619112986).
for cs in EUC-JP BIG5 GB18030; do
	localedef -c -i POSIX -f "${cs}" "${work}/loc/cjk.${cs}" >"${work}/localedef-${cs}.log" 2>&1 || true
	charmap="$(LC_ALL="cjk.${cs}" locale charmap 2>/dev/null || true)"
	[[ "${charmap}" == "${cs}" ]] || { echo "check-locale: the built ${cs} locale reads as '${charmap}'" >&2; exit 2 ;}
done
fsEnc="$(LC_ALL=cjk.EUC-JP PYTHONUTF8=0 python3 -c 'import sys; print(sys.getfilesystemencoding())')"
[[ "${fsEnc}" == euc_jp ]] || { echo "check-locale: python reads the EUC-JP locale as '${fsEnc}'" >&2; exit 2 ;}
fPySetHex(){ local loc="$1" val="$2"; shift 2; printf 'name: x\n' > "${work}/cjk.shcl"; LC_ALL="${loc}" PYTHONUTF8=0 python3 "$@" set --write --set "name=${val}" "${work}/cjk.shcl" >/dev/null 2>&1 || echo "exit $?"; head -n 1 "${work}/cjk.shcl" | od -An -tx1 | tr -d ' \n' ;}
fTest dgrhw the Python CLI writes a CJK ideograph as UTF-8 under an EUC-JP locale
got="$(fPySetHex cjk.EUC-JP "$(printf '\xe4\xb8\x80')" "${pyCli}")"
[[ "${got}" == "6e616d653a20e4b8800a" ]] || fBad "python wrote 'name: U+4E00' as ${got} under an EUC-JP locale"
fTest dgrhx the Python CLI writes U+01A1 as UTF-8 under a Big5 locale
got="$(fPySetHex cjk.BIG5 "$(printf '\xc6\xa1')" "${pyCli}")"
[[ "${got}" == "6e616d653a20c6a10a" ]] || fBad "python wrote 'name: U+01A1' as ${got} under a Big5 locale"
fTest dgrhy the Python CLI takes a UTF-8 argument whose tail looks like a partial sequence under a GB18030 locale
rc=0; got="$(printf 'x: 1\n' | LC_ALL=cjk.GB18030 PYTHONUTF8=0 python3 "${pyCli}" set - "--set=a=$(printf '\xe2\x80\x8d')1" 2>&1 | od -An -tx1 | tr -d ' \n')" || rc=$?
[[ "${rc}" == 0 && "${got}" == *"613a20e2808d310a"* ]] || fBad "python under a GB18030 locale gave exit ${rc} and bytes ${got}"
##	Where the kernel's copy of argv can't be read, only ASCII, or Latin-1's identity table, can be trusted back through Python's codec. Anything else is refused rather than saved as other text.
fTest dgrhz the Python CLI without a kernel copy of argv refuses non-ASCII under EUC-JP and still reads Latin-1
printf 'import importlib.util, sys\nspec = importlib.util.spec_from_file_location("shcl_cli", sys.argv[1])\nm = importlib.util.module_from_spec(spec)\nspec.loader.exec_module(m)\nm.argv_as_typed = lambda: None\nsys.argv = sys.argv[1:]\nsys.exit(m.main())\n' > "${work}/nokernel.py"
rc=0; got="$(printf 'name: x\n' | LC_ALL=cjk.EUC-JP PYTHONUTF8=0 python3 "${work}/nokernel.py" "${pyCli}" set - --set "name=$(printf '\xe4\xb8\x80')" 2>&1)" || rc=$?
[[ "${rc}" == 1 && "${got}" == "can't read the arguments as UTF-8 under this locale; run with python3 -X utf8" ]] || fBad "python without the kernel's argv took U+4E00 under an EUC-JP locale (exit ${rc}: ${got})"
got="$(fPySetHex latin.ISO-8859-1 "${uml}" "${work}/nokernel.py" "${pyCli}")"
[[ "${got}" == "6e616d653a20c3bc0a" ]] || fBad "python without the kernel's argv wrote 'name: u umlaut' as ${got} under a Latin-1 locale"
##	The rerun took the interpreter's path back through Python's codec too, so from a folder with some characters in its name it couldn't rerun, and went on in the locale's reading (2026121714072027). The names are the review's: U+4E00 in UTF-8, the Big5 bytes a2 46, and GB18030 bytes that fsencode gives back as other bytes.
fTest dgrtv the Python CLI reruns in UTF-8 mode from an interpreter in a folder whose name fsencode gets wrong under EUC-JP, Big5 and GB18030
fUnhex(){ local esc="" i; for ((i=0; i<${#1}; i+=2)); do esc+="\\x${1:i:2}"; done; printf '%b' "${esc}" ;}
for spec in "cjk.EUC-JP e4b880 e4b880" "cjk.BIG5 a246 e4b880" "cjk.GB18030 8135f437 c3bc"; do
	read -r loc dirHex valHex <<< "${spec}"
	pyDir="${work}/py-${loc}-$(fUnhex "${dirHex}")/bin"
	mkdir -p "${pyDir}"; ln -sfn "$(command -v python3)" "${pyDir}/python3"
	printf 'name: x\n' > "${work}/cjk.shcl"
	got="$(LC_ALL="${loc}" PYTHONUTF8=0 "${pyDir}/python3" "${pyCli}" set --write --set "name=$(fUnhex "${valHex}")" "${work}/cjk.shcl" >/dev/null 2>&1 || echo "exit $?"; head -n 1 "${work}/cjk.shcl" | od -An -tx1 | tr -d ' \n')"
	[[ "${got}" == "6e616d653a20${valHex}0a" ]] || fBad "python run from a folder named ${dirHex} wrote 'name: ${valHex}' as ${got} under ${loc}"
done
##	With no interpreter to rerun, a non-ASCII argument would be read in the locale's reading and saved as other text, so it's refused, and an ASCII one goes on (2026121712580413). An empty sys.executable and a failing exec stand in for an embedded interpreter and one removed mid-run.
fTest dgrtw the Python CLI with no interpreter to rerun refuses non-ASCII under EUC-JP and still takes ASCII
for how in 'sys.executable = ""' 'm.os.execv = lambda *a: m.os.stat("/nonexistent/python3")'; do
	printf 'import importlib.util, sys\nspec = importlib.util.spec_from_file_location("shcl_cli", sys.argv[1])\nm = importlib.util.module_from_spec(spec)\nspec.loader.exec_module(m)\n%s\nsys.argv = sys.argv[1:]\nsys.exit(m.main())\n' "${how}" > "${work}/norerun.py"
	rc=0; got="$(printf 'name: x\n' | LC_ALL=cjk.EUC-JP PYTHONUTF8=0 python3 "${work}/norerun.py" "${pyCli}" set - --set "name=$(printf '\xe4\xb8\x80')" 2>&1)" || rc=$?
	[[ "${rc}" == 1 && "${got}" == "can't read the arguments as UTF-8 under this locale; run with python3 -X utf8" ]] || fBad "python with no rerun (${how}) took U+4E00 under an EUC-JP locale (exit ${rc}: ${got})"
	rc=0; got="$(printf 'name: x\n' | LC_ALL=cjk.EUC-JP PYTHONUTF8=0 python3 "${work}/norerun.py" "${pyCli}" set - --set "name=abc" 2>&1)" || rc=$?
	[[ "${rc}" == 0 && "${got}" == "name: abc"* ]] || fBad "python with no rerun (${how}) refused ASCII under an EUC-JP locale (exit ${rc}: ${got})"
done
##	3.9 has no orig_argv to count the kernel's copy against, so started through the dynamic loader the copy passed with the loader's word in it, and the rerun ran the loader with -X as its program, at exit 127 (2026121718513989). Hiding orig_argv puts this Python on 3.9's path. Without the loader it still reruns from the kernel's copy, so U+4E00 goes through under EUC-JP.
fTest dgrxt the Python CLI with no orig_argv, started through the dynamic loader, does what it does with one
ldso=""
for f in /lib64/ld-linux-x86-64.so.2 /lib/ld-linux-aarch64.so.1; do [[ -e "${f}" ]] && { ldso="${f}"; break ;}; done
if [[ -z "${ldso}" ]]; then
	fTestSkip
else
	printf 'import importlib.util, sys\nvars(sys).pop("orig_argv", None)\nspec = importlib.util.spec_from_file_location("shcl_cli", sys.argv[1])\nm = importlib.util.module_from_spec(spec)\nspec.loader.exec_module(m)\nsys.argv = sys.argv[1:]\nsys.exit(m.main())\n' > "${work}/noorig.py"
	py3="$(command -v python3)"
	for spec in "latin.ISO-8859-1 ldso c3bc 0" "cjk.EUC-JP ldso 616263 0" "cjk.EUC-JP ldso e4b880 1" "cjk.EUC-JP plain e4b880 0"; do
		read -r loc how valHex want <<< "${spec}"
		launch=("${py3}"); [[ "${how}" == ldso ]] && launch=("${ldso}" "${py3}")
		printf 'name: x\n' > "${work}/cjk.shcl"
		rc=0; out="$(LC_ALL="${loc}" PYTHONUTF8=0 "${launch[@]}" "${work}/noorig.py" "${pyCli}" set --write --set "name=$(fUnhex "${valHex}")" "${work}/cjk.shcl" 2>&1)" || rc=$?
		got="$(head -n 1 "${work}/cjk.shcl" | od -An -tx1 | tr -d ' \n')"
		if [[ "${want}" == 0 ]]; then
			[[ "${rc}" == 0 && "${got}" == "6e616d653a20${valHex}0a" ]] || fBad "python with no orig_argv (${how}) wrote 'name: ${valHex}' as ${got} under ${loc} (exit ${rc}: ${out})"
		else
			[[ "${rc}" == 1 && "${out}" == "can't read the arguments as UTF-8 under this locale; run with python3 -X utf8" ]] || fBad "python with no orig_argv (${how}) took 'name: ${valHex}' under ${loc} (exit ${rc}: ${out})"
		fi
	done
fi
fTestEnd

if ((nBad)); then
	echo "check-locale: ${nBad} check(s) failed" >&2
	exit 1
fi
echo "check-locale: OK: corpus and CLI unchanged under a comma-decimal locale, Python CLI arguments UTF-8 under Latin-1 and CJK locales"

##	History:
##		2026-08-31  Created. The locale fix from the 20260817 round went in with
##		            nothing pinning it, on the reading that a corpus case cannot
##		            set a locale - which is true of the corpus and not of a gate.
##		2026-09-16  A failed CLI compare no longer ends the run before its summary.
##		            A probe proves the locale is adopted, and an unpinned CLI copy
##		            gives the CLI half something that can fail.
##		2026-11-28  The Python CLI's arguments under a Latin-1 locale.
##		2026-12-17  And under EUC-JP, Big5 and GB18030, with and without the
##		            kernel's copy of argv.
##		2026-12-17  The interpreter's own path, and no interpreter to rerun.
##		2026-12-18  Started through the dynamic loader with no orig_argv, as 3.9.
