#!/usr/bin/env bash

##	Purpose:
##		Pin the tooling surface: the installers, the one-liner's scope hygiene,
##		the packaging script's version handling, and the comparison worker's
##		argument handling. None of it is reachable from the corpus or the CLI
##		gate, and every row here is a defect a review round found.
##
##		Also scans the repo's own errexit scripts for the trap that has now bit
##		four times: a `grep` inside a command substitution whose result is
##		assigned. When it matches nothing the assignment fails, errexit kills
##		the script, and the check that would have printed the reason never runs.
##		A substitution ending in `|| true` is fine, which is the fix each time.
##	Syntax:
##		shell-regress.bash [--cli PATH]
##		  --cli PATH  the shcl binary the rows run
##		              (default source/rust/target/debug/shcl)
##	Exit: 0 = clean, 1 = a check failed, 2 = usage or missing input.
##	History: At bottom of script.

##	Copyright (c) 2026 Bubbles
##	Licensed under The MIT License (MIT). Full text at:
##		https://mit-license.org/
##	SPDX-License-Identifier: MIT


set -Eeuo pipefail

## With GIT_DIR set, every scratch repo built below acts on the real one. The
## blocks that build one clear it again, so a block lifted out stays safe.
for gitVar in $(git rev-parse --local-env-vars 2>/dev/null || true); do unset "${gitVar}"; done

repoDir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
cli="${repoDir}/source/rust/target/debug/shcl"
while (($#)); do case "$1" in
	--cli)     cli="${2:-}"; shift 2 ;;
	-h|--help) grep -E '^##' "$0" | sed 's/^##\t\?//'; exit 0 ;;
	*)         echo "shell-regress: unknown argument: $1" >&2; exit 2 ;;
esac; done
[[ -x "${cli}" ]] || { echo "shell-regress: no shcl binary at ${cli}" >&2; exit 2; }

# shellcheck source-path=SCRIPTDIR
source "$(dirname -- "${BASH_SOURCE[0]}")/include/safe-rm.bash"
tmpDir=''; fSafeTmpDir tmpDir; trap 'fSafeRm "${tmpDir}"' EXIT
printf 'a: 1\n' > "${tmpDir}/t.shcl"
declare -i nBad=0
fBad(){ echo "shell-regress: $1" >&2; nBad+=1 ;}
testWhere=shell-regress; testCounter=nBad
# shellcheck source-path=SCRIPTDIR
source "$(dirname -- "${BASH_SOURCE[0]}")/include/test-id.bash"

##	Is tool $1 here? Under the gate a missing one is a failure rather than a
##	skipped block: a runner that loses a tool would otherwise report OK forever.
##	Locally it stays a skip, since a working copy need not have every tool, and
##	is noted in SHCL_GATE_SKIPS so the run is not taken for a full gate.
fHave(){
	command -v "$1" > /dev/null 2>&1 && return 0
	[[ -n "${SHCL_GATE_STRICT:-}" ]] && fBad "$1 is missing and the gate requires it"
	echo "$1" >> "${SHCL_GATE_SKIPS:-/dev/null}"
	return 1
}
##	fHave for a file the rows read rather than a tool they run: $1 is the path,
##	$2 the package that ships it. A bare `[[ -r ]] && rows+=()` dropped half the
##	completion rows with nothing said, under the gate too (20260918b item 43).
fHaveFile(){
	[[ -r "$1" ]] && return 0
	[[ -n "${SHCL_GATE_STRICT:-}" ]] && fBad "$2 is missing ($1) and the gate requires it"
	echo "shell-regress: skipping the $2 rows (no $1)" >&2
	echo "$2" >> "${SHCL_GATE_SKIPS:-/dev/null}"
	return 1
}
##	Start a running image at path $1 for up to 60 s, its PID in $!. It's a copy
##	of bash, not of sleep: uutils coreutils (Ubuntu 26.04) is one multicall
##	binary that picks its program by its own name, so a copied sleep under any
##	other name only says "unknown program" and quits.
fRunningCopy(){
	cp -- "${BASH}" "$1"; chmod 755 "$1"
	[[ -p "${tmpDir}/running-copy.fifo" ]] || mkfifo "${tmpDir}/running-copy.fifo"
	"$1" -c 'read -rt 60' <> "${tmpDir}/running-copy.fifo" &
}

fTest dc7f3 20260904-10-11-bash-completion-value-options
##	20260904 items 10 and 11: bash cuts `--opt=value` at the `=` before a
##	completion function runs, and the three value options added in 20260830b
##	were missing from the lists that skip a value, so the FILE slot went to
##	the value. Driven the way readline hands the words over, both with
##	bash-completion's word joining and with the completion's own fallback.
mkdir -p "${tmpDir}/comp" && touch "${tmpDir}/comp/alpha.shcl" "${tmpDir}/comp/beta.txt"
## The break characters readline splits a completion word at, which is bash's
## own default for COMP_WORDBREAKS less the whitespace.
compBreaks=$'"\'><=;|&(:'
fComplete(){
	## $1 = lib|bare, $2 = the command line as typed (a trailing space means a
	## fresh word). Prints COMPREPLY space-joined.
	## With the library, its file completer is replaced by a plain compgen: what
	## the lib half tests is the word joining, and _filedir's answer outside a
	## live readline session differs between bash-completion releases. The
	## words come back sorted, since compgen -f follows directory order.
	local setup=":"
	# shellcheck disable=SC2016  ## the ${cur} is for the inner bash
	[[ "$1" == lib ]] && setup='source /usr/share/bash-completion/bash_completion; _filedir(){ mapfile -t COMPREPLY < <(compgen -f -- "${cur}"); }'
	bash -c '
		'"${setup}"'; source '"'${repoDir}/source/completions/shcl.bash'"'
		line="$1"; brk="$2"; COMP_WORDS=()
		## Readline cuts every word at each character of COMP_WORDBREAKS and
		## hands the break over as a word of its own. Splitting at the first
		## `=` only, as this did, made `--set url=http://x` look like two words
		## where the shell gives six, and the row passed on code that lost the
		## FILE slot (20260918b item 15).
		for t in ${line}; do
			piece=""
			for (( k = 0; k < ${#t}; k++ )); do
				c="${t:k:1}"
				if [[ "${brk}" == *"${c}"* ]]; then
					[[ -n "${piece}" ]] && COMP_WORDS+=("${piece}")
					piece=""; COMP_WORDS+=("${c}")
				else
					piece+="${c}"
				fi
			done
			[[ -n "${piece}" ]] && COMP_WORDS+=("${piece}")
		done
		[[ "${line}" == *" " ]] && COMP_WORDS+=("")
		COMP_CWORD=$(( ${#COMP_WORDS[@]} - 1 )); COMP_LINE="${line}"; COMP_POINT=${#line}
		cd '"'${tmpDir}/comp'"'; COMPREPLY=(); _shcl; printf "%s\n" "${COMPREPLY[@]}" | sort | paste -sd" " | sed "s/^ $//"
	' _ "$2" "${compBreaks}" 2>/dev/null || true
}
compModes=(bare)
if fHaveFile /usr/share/bash-completion/bash_completion bash-completion; then compModes+=(lib); fi
for mode in "${compModes[@]}"; do
	out="$(fComplete "${mode}" "shcl check --strictness=st")"
	[[ "${out}" == "standard strict" ]] || fBad "bash completion (${mode}) on --strictness=st: ${out@Q}"
	out="$(fComplete "${mode}" "shcl check --strictness=")"
	[[ "${out}" == *standard* ]] || fBad "bash completion (${mode}) on --strictness=: ${out@Q}"
	out="$(fComplete "${mode}" "shcl check --strictness=standard al")"
	[[ "${out}" == "alpha.shcl" ]] || fBad "bash completion (${mode}) lost the FILE slot after --strictness=standard: ${out@Q}"
	out="$(fComplete "${mode}" "shcl get --on-bad=fl")"
	[[ "${out}" == "flag" ]] || fBad "bash completion (${mode}) on --on-bad=fl: ${out@Q}"
	out="$(fComplete "${mode}" "shcl fmt --schema=al")"
	[[ "${out}" == "alpha.shcl" ]] || fBad "bash completion (${mode}) on --schema=al: ${out@Q}"
	out="$(fComplete "${mode}" "shcl fmt --remove ")"
	[[ -z "${out}" ]] || fBad "bash completion (${mode}) offered files where --remove takes a PATH: ${out@Q}"
	out="$(fComplete "${mode}" "shcl fmt --remove x ")"
	[[ "${out}" == "alpha.shcl beta.txt" ]] || fBad "bash completion (${mode}) lost the FILE slot after --remove x: ${out@Q}"
	out="$(fComplete "${mode}" "shcl fmt --set-default=x=1 ")"
	[[ "${out}" == "alpha.shcl beta.txt" ]] || fBad "bash completion (${mode}) lost the FILE slot after --set-default=x=1: ${out@Q}"
	out="$(fComplete "${mode}" "shcl check --strictness st")"
	[[ "${out}" == "standard strict" ]] || fBad "bash completion (${mode}) on the space form: ${out@Q}"
	## 20260918b item 15: a value holding another `=` or a `:` is still one
	## word to the shell, and the FILE slot has to survive it.
	out="$(fComplete "${mode}" "shcl set --set a=1 ")"
	[[ "${out}" == "alpha.shcl beta.txt" ]] || fBad "bash completion (${mode}) lost the FILE slot after --set a=1: ${out@Q}"
	out="$(fComplete "${mode}" "shcl set --set url=http://x ")"
	[[ "${out}" == "alpha.shcl beta.txt" ]] || fBad "bash completion (${mode}) lost the FILE slot after a value holding a colon: ${out@Q}"
	out="$(fComplete "${mode}" "shcl get --default=a:b alpha.shcl ")"
	[[ -z "${out}" ]] || fBad "bash completion (${mode}) offered files for the PATH after --default=a:b: ${out@Q}"
	## A FILE of `-` fills the slot, and everything after `--` is a positional.
	out="$(fComplete "${mode}" "shcl fmt - ")"
	[[ -z "${out}" ]] || fBad "bash completion (${mode}) offered a second FILE after a FILE of -: ${out@Q}"
	out="$(fComplete "${mode}" "shcl fmt -- al")"
	[[ "${out}" == "alpha.shcl" ]] || fBad "bash completion (${mode}) lost the FILE slot after --: ${out@Q}"
done

fTest dcbcs 20260904-35-zsh-completion
##	20260904 item 35: the zsh completion had never been run by anything - only
##	its option table was diffed - and it did not parse at all. An apostrophe
##	inside a single-quoted description left a quote open for the rest of the
##	file, so every zsh user got a parse error instead of a completion. Driven
##	here with the completion helpers stubbed, so the answers are assertable.
if fHave zsh; then
	## Stubs record what each helper was offered rather than completing it.
	#  shellcheck disable=2016  ## zsh's own $variables, quoted so bash leaves them alone.
	cat > "${tmpDir}/zdrv.zsh" <<'ZEOF'
emulate -L zsh
typeset -ga OFFERED=()
_describe() { local -a a; eval "a=(\"\${${4:-cmds}[@]}\")"; local e; for e in "${a[@]}"; do OFFERED+=("${e%%:*}"); done }
_values()   { shift; OFFERED+=("$@") }
_files()    { OFFERED+=("<files>") }
compadd()   { local a; for a in "$@"; do [[ "$a" == -- ]] && continue; OFFERED+=("$a"); done }
compset()   { [[ "${words[CURRENT]}" == "${2}"* ]] }
typeset -ga words=(${=1})
[[ "$1" == *" " ]] && words+=("")
typeset -gi CURRENT=${#words}
source "${ZDRV_FILE}"
print -r -- "${(o)OFFERED[@]}"
ZEOF
	fZComplete(){ ZDRV_FILE="${repoDir}/source/completions/_shcl" zsh -f "${tmpDir}/zdrv.zsh" "$1" 2>&1 || true ;}

	##	It has to parse before any of the answers below mean anything.
	if ! out="$(zsh -n "${repoDir}/source/completions/_shcl" 2>&1)"; then
		fBad "the zsh completion does not parse: ${out@Q}"
	else
		out="$(fZComplete "shcl ")"
		[[ " ${out} " == *" get "* && " ${out} " == *" --donate "* ]] || fBad "zsh completion word 2: ${out@Q}"
		out="$(fZComplete "shcl check --strictness ")"
		[[ "${out}" == "1 2 3 loose standard strict" ]] || fBad "zsh completion on --strictness: ${out@Q}"
		out="$(fZComplete "shcl get --on-bad=")"
		[[ "${out}" == "default error flag" ]] || fBad "zsh completion on --on-bad=: ${out@Q}"
		out="$(fZComplete "shcl check --schema ")"
		[[ "${out}" == "<files>" ]] || fBad "zsh completion on --schema: ${out@Q}"
		out="$(fZComplete "shcl check ")"
		[[ "${out}" == "<files>" ]] || fBad "zsh completion lost the FILE slot: ${out@Q}"
		out="$(fZComplete "shcl fmt --set x=1 ")"
		[[ "${out}" == "<files>" ]] || fBad "zsh completion gave the FILE slot to a --set value: ${out@Q}"
		out="$(fZComplete "shcl check a.shcl ")"
		[[ -z "${out}" ]] || fBad "zsh completion offered files where a PATH goes: ${out@Q}"
		##	20260918b item 15: `-` is a FILE, and everything after `--` is a
		##	positional whatever it looks like.
		out="$(fZComplete "shcl check - ")"
		[[ -z "${out}" ]] || fBad "zsh completion offered a second FILE after a FILE of -: ${out@Q}"
		out="$(fZComplete "shcl check -- ")"
		[[ "${out}" == "<files>" ]] || fBad "zsh completion lost the FILE slot after --: ${out@Q}"
		##	`-w` is the only short option the CLI takes on a subcommand, and the
		##	comment in both completions says so. Offered where --write is and
		##	nowhere else; -h is informational and rides along everywhere.
		out="$(fZComplete "shcl fmt -")"
		[[ " ${out} " == *" -w "* ]] || fBad "zsh completion did not offer -w on fmt: ${out@Q}"
		for sub in get check init count instances children paths; do
			out="$(fZComplete "shcl ${sub} -")"
			[[ " ${out} " != *" -w "* ]] || fBad "zsh completion offered -w on ${sub}, which takes no --write"
			bad="$(tr ' ' '\n' <<<"${out}" | { grep -xE -- '-[A-Za-z]' || true ;} | { grep -vx -- '-h' || true ;})"
			[[ -z "${bad}" ]] || fBad "zsh completion offers a short option other than -w on ${sub}: ${bad@Q}"
		done
	fi
else
	echo "shell-regress: zsh not installed - zsh completion rows skipped"
	fTestSkip
fi

fTest dbzbs 20260829-16-install-ps1-help-leaves-the-caller-alone
if fHave pwsh; then
	##	20260829 item 16 and 20260830 item 8: the script used to end the caller's
	##	shell, and then to leave strict mode and its functions behind in it.
	##	Through a file rather than -Command, so the PowerShell keeps its own
	##	quoting instead of fighting bash's.
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo '$ErrorActionPreference = "Continue"'
		echo "& ([scriptblock]::Create((Get-Content '${repoDir}/install.ps1' -Raw))) -Help | Out-Null"
		echo 'Write-Output "eap=$ErrorActionPreference"'
		echo 'Write-Output ("fn=" + [bool](Get-Command Exit-Install -ErrorAction SilentlyContinue))'
		echo 'try { $null = @(1)[5]; Write-Output "strict=off" } catch { Write-Output "strict=on" }'
		echo 'Write-Output "alive"'
	} > "${tmpDir}/scope.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/scope.ps1" 2>&1 || true)"
	[[ "${out}" == *"alive"* ]]        || fBad "install.ps1 -Help did not return to the caller: ${out@Q}"
	[[ "${out}" == *"eap=Continue"* ]] || fBad "install.ps1 changed the caller's error preference: ${out@Q}"
	[[ "${out}" == *"fn=False"* ]]     || fBad "install.ps1 left its functions in the caller: ${out@Q}"
	[[ "${out}" == *"strict=off"* ]]   || fBad "install.ps1 left strict mode on in the caller: ${out@Q}"

	fTest dd5gt 20260819-21-install-ps1-help-version-refusal
	##	20260819 item 21 and 20260924c ideas 1 and 2: -Help prints the options
	##	itself, since the one-liner leaves no file for Get-Help to read; -Version
	##	names the installer; each run opens and ends on a blank line, a refusal
	##	included. The refusal is the not-Windows gate, which comes before any
	##	download.
	iver="$(sed -n "s/^\t\$installerVersion = '\(.*\)'$/\1/p" "${repoDir}/install.ps1")"
	fPs1(){ env -u DISPLAY LOCALAPPDATA="${tmpDir}/lad" pwsh -NoProfile -NonInteractive -File "${repoDir}/install.ps1" "$@" >"${tmpDir}/ps.out" 2>"${tmpDir}/ps.err" </dev/null ;}
	rc=0; fPs1 -Version || rc=$?
	if ! { [[ "${rc}" == 0 && -n "${iver}" ]] && cmp -s "${tmpDir}/ps.out" <(printf '\ninstall.ps1 %s\n\n' "${iver}"); }; then
		fBad "install.ps1 -Version (exit ${rc}): $(od -c "${tmpDir}/ps.out" | head -n 3)"
	fi
	rc=0; fPs1 -Help || rc=$?
	[[ "${rc}" == 0 && "$(head -c 60 "${tmpDir}/ps.out")" == $'\n'"install.ps1 ${iver} - shcl installer for Windows"* ]] \
		|| fBad "install.ps1 -Help does not open with its name and a blank line above (exit ${rc}): $(head -n 3 "${tmpDir}/ps.out")"
	for o in Release Target Uninstall Yes Version Help; do
		grep -qE "^    -${o} " "${tmpDir}/ps.out" || fBad "install.ps1 -Help does not list -${o}"
	done
	[[ "$(tail -c 2 "${tmpDir}/ps.out" | od -An -c | tr -d ' ')" == '\n\n' ]] || fBad "install.ps1 -Help does not end on a blank line"
	rc=0; fPs1 -Target user -Yes || rc=$?
	if ! { [[ "${rc}" == 1 ]] && cmp -s "${tmpDir}/ps.out" <(printf '\n') \
		&& cmp -s "${tmpDir}/ps.err" <(printf 'install.ps1: this installer is for Windows - on Linux, macOS, or FreeBSD use install.bash, and elsewhere build from source, as described in https://github.com/yottacore/shcl/blob/main/project/install.md#diy-install\n\n'); }; then
		fBad "install.ps1 does not open and end a refusal on a blank line (exit ${rc}): $(od -c "${tmpDir}/ps.out" "${tmpDir}/ps.err" | head -n 5)"
	fi

	fTest dcr5w 20260909-38-install-ps1-smoke-test-exit
	##	20260909 item 38: a smoke test binary that never started left
	##	$LASTEXITCODE at the 0 the last native command set, and the install went
	##	ahead. The stand-in cannot start because its interpreter is missing. It
	##	has the exec bit, since pwsh hands a file without one to the desktop
	##	opener.
	printf '#!/nonexistent/interp\n' > "${tmpDir}/nostart.exe"
	printf '#!/bin/sh\necho oops >&2\nexit 3\n' > "${tmpDir}/three.exe"
	printf '#!/bin/sh\necho "shcl 9.9.9"\n' > "${tmpDir}/good.exe"
	chmod 755 "${tmpDir}/nostart.exe" "${tmpDir}/three.exe" "${tmpDir}/good.exe"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Invoke-ShclSmoke/,/^\t}/p' "${repoDir}/install.ps1"
		echo "foreach (\$exe in 'nostart', 'three', 'good') {"
		echo '	& sh -c "exit 0"'
		echo "	\$r = Invoke-ShclSmoke \"${tmpDir}/\$exe.exe\""
		echo '	Write-Output "$exe=$($r.Code)"'
		echo '}'
	} > "${tmpDir}/smoke.ps1"
	out="$(env -u DISPLAY -u WAYLAND_DISPLAY pwsh -NoProfile -File "${tmpDir}/smoke.ps1" 2>&1 || true)"
	[[ "${out}" == *"nostart=-1"* ]] || fBad "install.ps1 smoke test passed a binary that never started: ${out@Q}"
	[[ "${out}" == *"three=3"* ]]    || fBad "install.ps1 smoke test lost a nonzero exit: ${out@Q}"
	[[ "${out}" == *"good=0"* ]]     || fBad "install.ps1 smoke test failed a working binary: ${out@Q}"

	fTest des49 install-ps1-receipt-reads-utf-8
	##	2026102416250100: Windows PowerShell 5.1 decoded the receipt's
	##	copyright line with the console's 437 code page, so its sign and
	##	the ID read as box-drawing junk. A Latin-1 console stands in for 437
	##	here, and the caller's encoding has to come back after.
	printf '#!/bin/sh\nprintf "shcl v9.9.9\\nCopyright \\302\\251 2026\\n"\n' > "${tmpDir}/utf8.exe"
	chmod 755 "${tmpDir}/utf8.exe"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Invoke-ShclSmoke/,/^\t}/p' "${repoDir}/install.ps1"
		echo '[Console]::OutputEncoding = [Text.Encoding]::GetEncoding(28591)'
		echo "\$r = Invoke-ShclSmoke \"${tmpDir}/utf8.exe\""
		echo '$cps = ((@($r.Out)[1]).ToCharArray() | ForEach-Object { "{0:X4}" -f [int]$_ }) -join " "'
		echo '$enc = [Console]::OutputEncoding.CodePage'
		echo '[Console]::OutputEncoding = [Text.Encoding]::UTF8'
		echo 'Write-Output "code=$($r.Code) cps=$cps enc=$enc"'
	} > "${tmpDir}/smoke-utf8.ps1"
	out="$(env -u DISPLAY -u WAYLAND_DISPLAY pwsh -NoProfile -File "${tmpDir}/smoke-utf8.ps1" 2>&1 || true)"
	[[ "${out}" == *"code=0 cps=0043 006F 0070 0079 0072 0069 0067 0068 0074 0020 00A9 0020 0032 0030 0032 0036 enc=28591"* ]] \
		|| fBad "install.ps1 smoke test did not read shcl's UTF-8, or left the console's encoding changed: ${out@Q}"

	fTest dcv6a 20260918b-5-install-ps1-shadow-check
	##	20260918b item 5: on a first install nothing named shcl is on the
	##	session's PATH yet, and reading .Source off that nothing threw under
	##	strict mode after a good install, at exit 1. The three answers the
	##	bash twin gives: none, our own copy, someone else's copy first.
	mkdir -p "${tmpDir}/pshadow/ours" "${tmpDir}/pshadow/theirs" "${tmpDir}/pshadow/none"
	printf '#!/bin/sh\n' > "${tmpDir}/pshadow/ours/shcl"; printf '#!/bin/sh\n' > "${tmpDir}/pshadow/theirs/shcl"
	chmod 755 "${tmpDir}/pshadow/ours/shcl" "${tmpDir}/pshadow/theirs/shcl"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Get-ShclShadow/,/^\t}/p' "${repoDir}/install.ps1"
		echo "\$ours = '${tmpDir}/pshadow/ours/shcl'"
		echo "foreach (\$dirs in 'none', 'ours', 'theirs:ours') {"
		echo "	\$env:PATH = ((\$dirs -split ':') | ForEach-Object { '${tmpDir}/pshadow/' + \$_ }) -join ':'"
		echo '	try { $r = Get-ShclShadow $ours; Write-Output "$dirs=[$r]" } catch { Write-Output "$dirs=threw $_" }'
		echo '}'
	} > "${tmpDir}/shadow.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/shadow.ps1" 2>&1 || true)"
	[[ "${out}" == *"none=[]"* ]] || fBad "install.ps1 fails when no shcl is on PATH yet: ${out@Q}"
	[[ "${out}" == *"ours=[]"* ]] || fBad "install.ps1 called its own copy a shadow: ${out@Q}"
	[[ "${out}" == *"theirs:ours=[${tmpDir}/pshadow/theirs/shcl]"* ]] || fBad "install.ps1 did not see the copy shadowing it: ${out@Q}"

	fTest dcv69 20260918b-36-install-ps1-no-response-status
	##	20260918b item 36: a request with no response at all (DNS, a refused
	##	port, a proxy) has no status, and reading one threw under strict mode,
	##	so the network-down message was never printed. A 403 still has to read
	##	as 403, or a rate limit goes back to looking like a dead network.
	python3 - "${tmpDir}/httpport" <<'SRVEOF' &
import http.server, sys
class H(http.server.BaseHTTPRequestHandler):
	def do_GET(self):
		self.send_response(403); self.send_header('Content-Length', '0'); self.end_headers()
	def log_message(self, *a):
		pass
s = http.server.HTTPServer(('127.0.0.1', 0), H)
open(sys.argv[1], 'w').write(str(s.server_address[1]))
s.serve_forever()
SRVEOF
	httpPid=$!
	for _ in {1..50}; do [[ -s "${tmpDir}/httpport" ]] && break; sleep 0.1; done
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Get-HttpStatus/,/^\t}/p' "${repoDir}/install.ps1"
		echo "foreach (\$url in 'http://127.0.0.1:9/', 'http://127.0.0.1:$(cat "${tmpDir}/httpport" 2>/dev/null || true)/') {"
		echo '	try { $null = Invoke-RestMethod -Uri $url -UseBasicParsing; Write-Output "no error" } catch { try { Write-Output ("status=" + (Get-HttpStatus $_)) } catch { Write-Output "threw $_" } }'
		echo '}'
	} > "${tmpDir}/status.ps1"
	out="$(env -u HTTP_PROXY -u http_proxy -u HTTPS_PROXY -u https_proxy -u ALL_PROXY -u all_proxy pwsh -NoProfile -File "${tmpDir}/status.ps1" 2>&1 || true)"
	kill "${httpPid}" 2>/dev/null || true
	[[ "${out}" == *"status=0"* ]]   || fBad "install.ps1 cannot read a request that got no response: ${out@Q}"
	[[ "${out}" == *"status=403"* ]] || fBad "install.ps1 lost the status of a refused request: ${out@Q}"

	fTest dcv68 20260918b-11-36-install-ps1-network-down
	##	20260918b items 11 and 36, end to end: the real script with only its
	##	Windows refusal cut out, every request sent to a proxy that is not
	##	there. An uninstall needs no release and must not wait on the API, and
	##	an install with the network down has to say so. The uninstall's PATH
	##	edit then fails for want of a registry; the rows are about what comes
	##	before it.
	#  shellcheck disable=2016  ## PowerShell's own $IsWindows, matched literally.
	sed '/-and -not \$IsWindows) {$/,/^\t}$/d' "${repoDir}/install.ps1" > "${tmpDir}/nogate.ps1"
	if (($(wc -l < "${repoDir}/install.ps1") - $(wc -l < "${tmpDir}/nogate.ps1") != 3)) || grep -q 'IsWindows' "${tmpDir}/nogate.ps1"; then
		fBad "install.ps1's Windows refusal is not the three-line block these rows cut out"
	fi
	fNoNetFile(){ local file="$1"; shift; env -u DISPLAY -u GITHUB_TOKEN -u NO_PROXY -u no_proxy PROCESSOR_ARCHITECTURE=AMD64 LOCALAPPDATA="${tmpDir}/lad" \
		HTTPS_PROXY=http://127.0.0.1:9 HTTP_PROXY=http://127.0.0.1:9 https_proxy=http://127.0.0.1:9 http_proxy=http://127.0.0.1:9 \
		pwsh -NoProfile -NonInteractive -File "${file}" "$@" 2>&1 </dev/null ;}
	fNoNet(){ fNoNetFile "${tmpDir}/nogate.ps1" "$@" ;}
	mkdir -p "${tmpDir}/lad/Programs/Shcl/code"
	printf 'x\n' > "${tmpDir}/lad/Programs/Shcl/shcl.exe"; printf 'x\n' > "${tmpDir}/lad/Programs/Shcl/code/lib.rs"
	out="$(fNoNet -Uninstall -Target user -Yes || true)"
	[[ "${out}" == *"removing shcl:"* ]] || fBad "install.ps1 -Uninstall needed the network before removing anything: ${out@Q}"
	[[ -e "${tmpDir}/lad/Programs/Shcl/shcl.exe" || -e "${tmpDir}/lad/Programs/Shcl/code/lib.rs" ]] \
		&& fBad "install.ps1 -Uninstall left its files with the network down"
	out="$(fNoNet -Target user -Yes || true)"
	[[ "${out}" == *"can't fetch the stable release (none published yet, or network down)"* ]] \
		|| fBad "install.ps1 does not say the network is down: ${out@Q}"
	fTest dd51h 20260830-8-install-ps1-under-iex
	##	20260830 item 8 and 20260829 item 16 under the documented `irm | iex`.
	##	The scriptblock row above is a child scope, which passed without the
	##	body's own scope, and it runs only -Help. Here the install fails on the
	##	network, and the caller keeps its session, its error preference and its
	##	strict mode, and gets none of the installer's functions. All in one
	##	block: at a file's top level iex sees the file as its caller, which a
	##	prompt does not.
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo '& {'
		echo '$ErrorActionPreference = "Continue"'
		echo "try { Get-Content -Raw -LiteralPath '${tmpDir}/nogate.ps1' | Invoke-Expression; Write-Output 'threw=no' } catch { Write-Output \"threw=\$_\" }"
		echo 'Write-Output "eap=$ErrorActionPreference"'
		echo 'Write-Output ("fn=" + [bool](Get-Command Exit-Install -ErrorAction SilentlyContinue))'
		echo 'try { $null = @(1)[5]; Write-Output "strict=off" } catch { Write-Output "strict=on" }'
		echo 'Write-Output "alive"'
		echo '}'
	} > "${tmpDir}/iex.ps1"
	out="$(fNoNetFile "${tmpDir}/iex.ps1" || true)"
	[[ "${out}" == *"alive"* ]]        || fBad "install.ps1 under iex ended the caller's session on a failure: ${out@Q}"
	[[ "${out}" == *"threw=install.ps1: can't fetch the stable release"* ]] \
		|| fBad "install.ps1 under iex did not throw its failure to the caller: ${out@Q}"
	[[ "${out}" == *"eap=Continue"* ]] || fBad "install.ps1 under iex changed the caller's error preference: ${out@Q}"
	[[ "${out}" == *"fn=False"* ]]     || fBad "install.ps1 under iex left its functions in the caller: ${out@Q}"
	[[ "${out}" == *"strict=off"* ]]   || fBad "install.ps1 under iex left strict mode on in the caller: ${out@Q}"

	fTest dd2rm 20260924d-1-3-install-ps1-plan-line
	##	20260924d items 1 and 3: the plan line, from a fixed release list in
	##	place of the API. An inner [bool]$Version once took the release's
	##	$version, since names ignore case, and every install asked for
	##	shcl-True. Stable keeps the full release while dev takes the beta.
	printf '[{"tag_name":"v2.0.0","prerelease":false,"draft":false},{"tag_name":"v3.0.0-beta1","prerelease":true,"draft":false}]\n' > "${tmpDir}/rel.json"
	#  shellcheck disable=2016  ## PowerShell's own $Release, matched literally.
	sed "/^\tparam(\[string\]\$Release, /a\\
\tfunction Invoke-RestMethod { Get-Content -Raw -LiteralPath '${tmpDir}/rel.json' | ConvertFrom-Json }" "${tmpDir}/nogate.ps1" > "${tmpDir}/fakeapi.ps1"
	grep -q '^	function Invoke-RestMethod' "${tmpDir}/fakeapi.ps1" || fBad "install.ps1's inner param line moved; the fake API row found nowhere to go"
	##	The plan comes after the check for Windows' own tar, so SystemRoot holds
	##	a stand-in for it.
	mkdir -p "${tmpDir}/sysroot/System32"; : > "${tmpDir}/sysroot/System32/tar.exe"
	for release in stable dev; do
		out="$(env -u DISPLAY PROCESSOR_ARCHITECTURE=AMD64 SystemRoot="${tmpDir}/sysroot" LOCALAPPDATA="${tmpDir}/lad" pwsh -NoProfile -NonInteractive -File "${tmpDir}/fakeapi.ps1" -Release "${release}" < /dev/null 2>&1 || true)"
		want="shcl 2.0.0 (stable, windows-x86_64)"; [[ "${release}" == dev ]] && want="shcl 3.0.0-beta1 (dev, windows-x86_64)"
		[[ "${out}" == *"${want}"* ]] || fBad "install.ps1 -Release ${release} planned the wrong install: ${out@Q}"
		##	20260924c idea 4: the plan names the release page it installs from.
		want="  from     https://github.com/yottacore/shcl/releases/tag/v2.0.0"; [[ "${release}" == dev ]] && want="${want%/*}/v3.0.0-beta1"
		[[ "${out}" == *"${want}"* ]] || fBad "install.ps1 -Release ${release} plan does not name its release page: ${out@Q}"
	done

	fTest df38n 2026110613470322-install-ps1-back-to-stable
	##	2026110613470322: a plain run over a beta install planned 2.0.0 as
	##	"updates the existing install". The installed copy is asked its
	##	version. Same fake API as the plan-line row.
	mkdir -p "${tmpDir}/ladback/Programs/Shcl"
	printf '#!/bin/sh\necho "shcl v3.0.0-beta1"\n' > "${tmpDir}/ladback/Programs/Shcl/shcl.exe"
	chmod 755 "${tmpDir}/ladback/Programs/Shcl/shcl.exe"
	for release in stable dev; do
		out="$(env -u DISPLAY PROCESSOR_ARCHITECTURE=AMD64 SystemRoot="${tmpDir}/sysroot" LOCALAPPDATA="${tmpDir}/ladback" pwsh -NoProfile -NonInteractive -File "${tmpDir}/fakeapi.ps1" -Release "${release}" < /dev/null 2>&1 || true)"
		if [[ "${release}" == stable ]]; then
			[[ "${out}" == *"shcl 2.0.0 (stable, windows-x86_64) -> "*" (replaces the newer 3.0.0-beta1 with an older release)"$'\n'* ]] \
				|| fBad "install.ps1 does not plan the move back to stable as one: ${out@Q}"
			[[ "${out}" == *$'\n'"  note     to keep 3.0.0-beta1, re-run with -Release dev"$'\n'* ]] || fBad "install.ps1 does not say how to keep the beta: ${out@Q}"
		else
			[[ "${out}" == *"shcl 3.0.0-beta1 (dev, windows-x86_64) -> "*" (updates the existing install)"$'\n'* && "${out}" != *"older"* ]] \
				|| fBad "install.ps1 calls a rerun of the installed version a move back: ${out@Q}"
		fi
	done

	fTest dfmdh 2026110915493402-install-ps1-plan-without-drop-ins
	##	2026110915493402: the plan listed drop-ins for a release that has none,
	##	since it was printed before the sums were read. The release's asset
	##	list decides it now. Over a newer install with code\ the plan names
	##	the removal, and a release that has the payload still plans it.
	printf '[{"tag_name":"v1.2.0","prerelease":false,"draft":false,"assets":[{"name":"shcl-1.2.0-windows-x86_64.exe"}]},{"tag_name":"v3.0.0-beta1","prerelease":true,"draft":false,"assets":[{"name":"shcl-3.0.0-beta1-dropins.tar.gz"}]}]\n' > "${tmpDir}/reldrop.json"
	sed "s|${tmpDir}/rel.json|${tmpDir}/reldrop.json|" "${tmpDir}/fakeapi.ps1" > "${tmpDir}/fakedrop.ps1"
	mkdir -p "${tmpDir}/laddrop/Programs/Shcl/code"
	printf '#!/bin/sh\necho "shcl v2.0.0"\n' > "${tmpDir}/laddrop/Programs/Shcl/shcl.exe"; printf 'x\n' > "${tmpDir}/laddrop/Programs/Shcl/code/lib.rs"
	chmod 755 "${tmpDir}/laddrop/Programs/Shcl/shcl.exe"
	for release in stable dev; do
		out="$(env -u DISPLAY PROCESSOR_ARCHITECTURE=AMD64 SystemRoot="${tmpDir}/sysroot" LOCALAPPDATA="${tmpDir}/laddrop" pwsh -NoProfile -NonInteractive -File "${tmpDir}/fakedrop.ps1" -Release "${release}" < /dev/null 2>&1 || true)"
		if [[ "${release}" == stable ]]; then
			[[ "${out}" == *"shcl 1.2.0 (stable, windows-x86_64)"* && "${out}" != *"  drop-ins "* \
				&& "${out}" == *$'\n'"  removes  the drop-ins in ${tmpDir}/laddrop/Programs/Shcl\\code\\, since this release doesn't include them"$'\n'* ]] \
				|| fBad "install.ps1 plans drop-ins for a release without them, or not their removal: ${out@Q}"
		else
			[[ "${out}" == *"shcl 3.0.0-beta1 (dev, windows-x86_64)"* && "${out}" == *$'\n'"  drop-ins ${tmpDir}/laddrop/Programs/Shcl\\code\\"$'\n'* && "${out}" != *"  removes "* ]] \
				|| fBad "install.ps1 does not plan the drop-ins its release has: ${out@Q}"
		fi
	done
	[[ -f "${tmpDir}/laddrop/Programs/Shcl/code/lib.rs" ]] || fBad "install.ps1 removed drop-ins at the plan"

	fTest dfmdj 2026110215285718-install-ps1-ui-text-off-the-pipeline
	##	2026110215285718: the plan, notes and receipt went down the output
	##	stream, so a caller that captured the script block got them as data.
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo "\$sb = [scriptblock]::Create((Get-Content '${repoDir}/install.ps1' -Raw))"
		echo '$v = & $sb -Version'
		echo '$h = & $sb -Help'
		echo 'Write-Output ("captured=" + @($v).Count + "," + @($h).Count)'
	} > "${tmpDir}/capture.ps1"
	out="$(pwsh -NoProfile -NonInteractive -File "${tmpDir}/capture.ps1" 2>&1 || true)"
	[[ "${out}" == *"captured=0,0"* && "${out}" == *"install.ps1 "* ]] || fBad "install.ps1 sends its UI text down the pipeline: ${out@Q}"

	fTest dfmdk 2026110215285718-install-ps1-registry-refusal
	##	2026110215285718: a registry that refuses the PATH edit, as a policy
	##	lock on HKCU\Environment does, threw a raw error after the files were
	##	written. Linux pwsh has no registry at all, which takes the same path
	##	to the note. Linux has no ProgramFiles either, which the empty
	##	uninstall reads.
	mkdir -p "${tmpDir}/lad/Programs/Shcl/code"
	printf 'x\n' > "${tmpDir}/lad/Programs/Shcl/shcl.exe"; printf 'x\n' > "${tmpDir}/lad/Programs/Shcl/code/lib.rs"
	rc=0; out="$(fNoNet -Uninstall -Target user -Yes)" || rc=$?
	[[ "${rc}" == 0 && "${out}" == *$'\n'"removed"$'\n'"note: couldn't take "*" out of the User PATH, since the registry refused the change ("*") - remove it by hand" ]] \
		|| fBad "install.ps1 -Uninstall does not turn a registry refusal into a note (exit ${rc}): ${out@Q}"
	rc=0; out="$(ProgramFiles="${tmpDir}/pf" fNoNet -Uninstall -Target user -Yes)" || rc=$?
	[[ "${rc}" == 0 && "${out}" == *"nothing to remove"*$'\n'"note: couldn't check the User PATH for "*", since the registry refused the change ("* ]] \
		|| fBad "install.ps1 -Uninstall with nothing there does not turn a registry refusal into a note (exit ${rc}): ${out@Q}"
	# shellcheck disable=SC2016  ## install.ps1's own text, matched literally
	grep -qF 'try { $pathAdded = Update-ShclPath -Scope $pathScope -Dir $pathDir } catch' "${repoDir}/install.ps1" \
		|| fBad "install.ps1's install no longer catches a registry refusal"

	fTest dfmdm 2026110215285718-install-ps1-sums-before-binary
	##	2026110215285718: the binary came down before the sums, so a release
	##	without a windows-arm64 build failed as an HTTP 404. install.bash's
	##	order: the signed sums, then the check that the binary is listed, then
	##	the download.
	# shellcheck disable=SC2016  ## install.ps1's own text, matched literally
	{
		sumsLine="$( { grep -n 'Save-ReleaseAsset -Uri "$base/shcl-$version-sha256sums.txt" ' "${repoDir}/install.ps1" || true; } | head -n1 | cut -d: -f1)"
		listLine="$( { grep -n 'binary - pick a newer release' "${repoDir}/install.ps1" || true; } | head -n1 | cut -d: -f1)"
		binLine="$( { grep -n 'Save-ReleaseAsset -Uri "$base/$asset"' "${repoDir}/install.ps1" || true; } | head -n1 | cut -d: -f1)"
	}
	if [[ -z "${sumsLine}" || -z "${listLine}" || -z "${binLine}" ]] || (( sumsLine > listLine || listLine > binLine )); then
		fBad "install.ps1 fetches the binary before it knows the release has one (${sumsLine:-?} ${listLine:-?} ${binLine:-?})"
	fi

	fTest dcz7z 20260921-idea6-install-ps1-uninstall-held-file
	##	20260921 idea 6: a file the uninstall could not remove, which a running
	##	shcl.exe causes on Windows, went unsaid, and the dir it kept was blamed
	##	on files the installer never wrote. A read-only dir stands in for the
	##	lock. The PATH entry waits for a clean second run, so this run gets as
	##	far as the message.
	mkdir -p "${tmpDir}/lad/Programs/Shcl/code"
	printf 'x\n' > "${tmpDir}/lad/Programs/Shcl/shcl.exe"; printf 'x\n' > "${tmpDir}/lad/Programs/Shcl/code/lib.rs"
	chmod 555 "${tmpDir}/lad/Programs/Shcl/code"
	out="$(fNoNet -Uninstall -Target user -Yes || true)"
	chmod 755 "${tmpDir}/lad/Programs/Shcl/code"
	[[ "${out}" == *"couldn't remove ${tmpDir}/lad/Programs/Shcl/code/lib.rs"* ]] \
		|| fBad "install.ps1 -Uninstall hid a file it could not remove: ${out@Q}"
	[[ "${out}" == *"didn't put there"* ]] && fBad "install.ps1 -Uninstall blamed its own file on someone else: ${out@Q}"
	##	The other answers, from the function itself: a clean removal takes the
	##	dir, and a file nobody installed keeps it and says so. The dirs are
	##	named relative, which reads back written differently from the path
	##	given, as a short 8.3 name does on windows. A file that would not go
	##	was then counted as someone else's.
	mkdir -p "${tmpDir}/rmfile/clean/code" "${tmpDir}/rmfile/other/scripts" "${tmpDir}/rmfile/held/code"
	printf 'x\n' > "${tmpDir}/rmfile/clean/shcl.exe"; printf 'x\n' > "${tmpDir}/rmfile/clean/code/lib.rs"
	printf 'x\n' > "${tmpDir}/rmfile/other/shcl.exe"; printf 'x\n' > "${tmpDir}/rmfile/other/scripts/mine.txt"
	printf 'x\n' > "${tmpDir}/rmfile/held/shcl.exe"; printf 'x\n' > "${tmpDir}/rmfile/held/code/lib.rs"
	chmod 555 "${tmpDir}/rmfile/held/code"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Remove-ShclFile/,/^\t}/p' "${repoDir}/install.ps1"
		echo "Set-Location -LiteralPath '${tmpDir}/rmfile'"
		echo "foreach (\$dir in 'clean', 'other', 'held') {"
		echo '	$r = Remove-ShclFile -Dest $dir'
		echo '	Write-Output ("{0}: stuck=[{1}] foreign={2}" -f $dir, ($r.Stuck -join ","), $r.Foreign)'
		echo '}'
	} > "${tmpDir}/rmfile.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/rmfile.ps1" 2>&1 || true)"
	chmod 755 "${tmpDir}/rmfile/held/code"
	[[ "${out}" == *"held: stuck=[held/code/lib.rs] foreign=False"* ]] \
		|| fBad "install.ps1 -Uninstall called its own locked file someone else's: ${out@Q}"
	[[ "${out}" == *"clean: stuck=[] foreign=False"* && ! -e "${tmpDir}/rmfile/clean" ]] \
		|| fBad "install.ps1 -Uninstall did not remove a clean install whole: ${out@Q}"
	[[ "${out}" == *"other: stuck=[] foreign=True"* && -e "${tmpDir}/rmfile/other/scripts/mine.txt" && ! -e "${tmpDir}/rmfile/other/shcl.exe" ]] \
		|| fBad "install.ps1 -Uninstall mishandled a file it did not install: ${out@Q}"

	fTest ddpcy 2026100818251401-install-ps1-update-drops-wrappers
	##	The wrappers are retired, so an update takes out an older install's
	##	scripts\shcl.ps1 and shcl.bash, and scripts\ once that empties it. The
	##	function is lifted, since the script stops anywhere but Windows.
	ow="${tmpDir}/oldwrap"
	mkdir -p "${ow}/clean/scripts" "${ow}/kept/scripts" "${ow}/none"
	for d in clean kept; do printf 'x\n' > "${ow}/${d}/scripts/shcl.ps1"; printf 'x\n' > "${ow}/${d}/scripts/shcl.bash"; done
	printf 'mine\n' > "${ow}/kept/scripts/mine.txt"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Remove-OldWrapper/,/^\t}/p' "${repoDir}/install.ps1"
		echo "foreach (\$dir in 'clean', 'kept', 'none') { Remove-OldWrapper -Dest (Join-Path -Path '${ow}' -ChildPath \$dir) }"
		echo 'Write-Output "done"'
	} > "${tmpDir}/oldwrap.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/oldwrap.ps1" 2>&1 || true)"
	[[ "${out}" == "done" ]] || fBad "install.ps1's Remove-OldWrapper did not run: ${out@Q}"
	[[ -e "${ow}/clean/scripts" ]] && fBad "install.ps1 update left an empty scripts dir behind"
	[[ -f "${ow}/kept/scripts/mine.txt" && ! -e "${ow}/kept/scripts/shcl.ps1" && ! -e "${ow}/kept/scripts/shcl.bash" ]] \
		|| fBad "install.ps1 update mishandled a scripts dir holding a file it never installed"
	[[ -e "${ow}/none/scripts" ]] && fBad "install.ps1 update made a scripts dir where there was none"
	# shellcheck disable=SC2016  ## install.ps1's own $dest, matched literally
	grep -qF 'Remove-OldWrapper -Dest $dest' "${repoDir}/install.ps1" || fBad "install.ps1 no longer calls Remove-OldWrapper on an install"

	fTest dfz39 2026112812091225-install-ps1-whole-or-nothing
	##	2026112812091225: install.ps1 moved the binary in before it copied the
	##	drop-ins, so a failure partway left the new binary beside the old
	##	version's files. A file where code\ goes fails before anything moves,
	##	and so does a code\ it can't write into. The function is lifted, since
	##	the script stops anywhere but Windows.
	iw="${tmpDir}/instwhole"
	mkdir -p "${iw}/src" "${iw}/file" "${iw}/ro/code" "${iw}/clean/code"
	printf 'new\n' > "${iw}/src/shcl.exe"; printf 'new\n' > "${iw}/src/lib.rs"; printf 'new\n' > "${iw}/src/shcl.go"
	for d in file ro clean; do printf 'old\n' > "${iw}/${d}/shcl.exe"; done
	printf 'old\n' > "${iw}/file/code"; printf 'old\n' > "${iw}/ro/code/lib.rs"; printf 'old\n' > "${iw}/clean/code/lib.rs"
	chmod 555 "${iw}/ro/code"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Install-ShclFile/,/^\t}/p' "${repoDir}/install.ps1"
		echo "\$src = '${iw}/src'"
		echo '$files = @(@{ Src = "$src/shcl.exe"; Dir = ""; Name = "shcl.exe" }, @{ Src = "$src/lib.rs"; Dir = "code"; Name = "lib.rs" }, @{ Src = "$src/shcl.go"; Dir = "code"; Name = "shcl.go" })'
		echo "foreach (\$d in 'file', 'ro', 'clean') {"
		echo "	try { Install-ShclFile -Dest (Join-Path -Path '${iw}' -ChildPath \$d) -File \$files; Write-Output \"\${d}: ok\" } catch { Write-Output \"\${d}: \$(\$_.Exception.Message)\" }"
		echo '}'
	} > "${tmpDir}/instwhole.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/instwhole.ps1" 2>&1 || true)"
	chmod 755 "${iw}/ro/code"
	for d in file ro; do
		[[ "${out}" == *"${d}: nothing there was replaced: "* ]] || fBad "install.ps1 stopped partway (${d}) without saying nothing was replaced: ${out@Q}"
		[[ "$(cat "${iw}/${d}/shcl.exe")" == old ]] || fBad "install.ps1 stopped partway (${d}) and left the new binary beside the old files"
		[[ -z "$(find "${iw}/${d}" -name '.*.new')" ]] || fBad "install.ps1 stopped partway (${d}) and left staged files: $(find "${iw}/${d}" -name '.*.new' | tr '\n' ' ')"
	done
	[[ "$(cat "${iw}/ro/code/lib.rs")" == old && ! -e "${iw}/ro/code/shcl.go" ]] || fBad "install.ps1 stopped partway and left the drop-ins mixed"
	[[ "${out}" == *"clean: ok"* && "$(cat "${iw}/clean/shcl.exe" "${iw}/clean/code/lib.rs" "${iw}/clean/code/shcl.go")" == $'new\nnew\nnew' && -z "$(find "${iw}/clean" -name '.*.new')" ]] \
		|| fBad "install.ps1 did not lay down every file of a clean install: ${out@Q}"
	# shellcheck disable=SC2016  ## install.ps1's own $dest, matched literally
	grep -qF 'Install-ShclFile -Dest $dest -File $files' "${repoDir}/install.ps1" || fBad "install.ps1 no longer installs through Install-ShclFile"

	fTest df0aj 2026110613470317-install-ps1-tar-by-full-path
	##	2026110613470317: the payload went to whatever `tar` came first on PATH,
	##	and a GNU tar there reads C:\... as a remote host. A stand-in System32
	##	under SystemRoot holds a tar that unpacks, and a tar ahead of it on PATH
	##	only records the call. win-runners holds the same on Windows.
	pt="${tmpDir}/ptar"
	mkdir -p "${pt}/root/System32" "${pt}/path" "${pt}/x/source" "${pt}/out"
	printf 'x\n' > "${pt}/x/source/lib.rs"
	( cd "${pt}/x" && tar -czf "${pt}/payload.tgz" source )
	printf '#!/bin/sh\necho system >> "%s/calls"\nexec "%s" "$@"\n' "${pt}" "$(command -v tar)" > "${pt}/root/System32/tar.exe"
	printf '#!/bin/sh\necho path >> "%s/calls"\nexit 1\n' "${pt}" > "${pt}/path/tar"
	chmod 755 "${pt}/root/System32/tar.exe" "${pt}/path/tar"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Get-ShclTar/,/^\t}/p;/^\tfunction Expand-ShclPayload/,/^\t}/p' "${repoDir}/install.ps1"
		echo "\$env:SystemRoot = '${pt}/root'"
		echo "\$env:PATH = '${pt}/path' + [IO.Path]::PathSeparator + \$env:PATH"
		echo "Expand-ShclPayload -Archive '${pt}/payload.tgz' -Dest '${pt}/out'"
		echo 'Write-Output "exit=$LASTEXITCODE"'
	} > "${tmpDir}/ptar.ps1"
	out="$(env -u DISPLAY pwsh -NoProfile -File "${tmpDir}/ptar.ps1" 2>&1 || true)"
	[[ "${out}" == "exit=0" && -f "${pt}/out/source/lib.rs" && "$(cat "${pt}/calls" 2>/dev/null)" == "system" ]] \
		|| fBad "install.ps1 did not unpack through the System32 tar: ${out@Q}, calls: $(tr '\n' ' ' 2>/dev/null < "${pt}/calls")"
	grep -qF 'Expand-ShclPayload -Archive' "${repoDir}/install.ps1" || fBad "install.ps1 no longer unpacks through Expand-ShclPayload"
	grep -nE '^[[:space:]]*tar[[:space:]]' "${repoDir}/install.ps1" && fBad "install.ps1 calls tar by name"

	fTest depm0 2026103114555334-ps1-safe-remove
	##	The PowerShell scripts take a folder down only through Remove-SafeTree,
	##	install.ps1's copy is the include's text, and the guard refuses what
	##	fSafeRmUnder refuses and never follows a link inside.
	sr="${tmpDir}/psrm"
	mkdir -p "${sr}/par/a/b" "${sr}/par/ro" "${sr}/out/sub"
	printf 'keep\n' > "${sr}/out/keep"; printf 'x\n' > "${sr}/par/a/b/f"; printf 'r\n' > "${sr}/par/ro/r"
	ln -s "${sr}/out" "${sr}/par/a/dl"; ln -s "${sr}/out/keep" "${sr}/par/a/fl"; ln -s "${sr}/out" "${sr}/par/L"
	chmod 444 "${sr}/par/ro/r"; chmod 555 "${sr}/par/ro"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		echo ". '${repoDir}/cicd/utility/include/safe-rm.ps1'"
		echo "\$par = '${sr}/par'"
		echo "foreach (\$c in '', \$par, '${sr}/out', \"\$par/../out\", \"\$par//a\", \"\$par/./a\", 'par/a', \"\$par/L\", \"\$par/L/sub\", \"\$par/nope\", \"\$par/a\`nb\") {"
		echo '	$e = $null'
		echo '	Remove-SafeTree -Parent $par -Path $c -ErrorAction SilentlyContinue -ErrorVariable e'
		echo '	if (-not $e) { Write-Output "took [$c]" }'
		echo '}'
		echo 'Remove-SafeTree -Parent "$par/" -Path "$par/a" -ErrorAction Continue'
		echo 'Remove-SafeTree -Parent $par -Path "$par/ro/" -ErrorAction Continue'
		echo 'Write-Output "done"'
	} > "${tmpDir}/psrm.ps1"
	out="$(cd "${sr}" && pwsh -NoProfile -File "${tmpDir}/psrm.ps1" 2>&1 || true)"
	[[ -d "${sr}/par/ro" ]] && chmod 755 "${sr}/par/ro"
	[[ "${out}" == "done" ]] || fBad "Remove-SafeTree took or refused the wrong path: ${out@Q}"
	[[ ! -e "${sr}/par/a" && ! -e "${sr}/par/ro" && -L "${sr}/par/L" && -f "${sr}/out/keep" && -d "${sr}/out/sub" ]] \
		|| fBad "Remove-SafeTree removed the wrong things, or followed a link"
	if ! diff <(sed -n '/^function Remove-SafeTree/,/^}/p' "${repoDir}/cicd/utility/include/safe-rm.ps1") \
		<(sed -n '/^\tfunction Remove-SafeTree/,/^\t}/p' "${repoDir}/install.ps1" | sed 's/^\t//') > /dev/null; then
		fBad "install.ps1's Remove-SafeTree is not the include's"
	fi
	[[ -n "$(sed -n '/^function Remove-SafeTree/p' "${repoDir}/cicd/utility/include/safe-rm.ps1")" ]] || fBad "the include has no Remove-SafeTree"
	psRm="$(git -C "${repoDir}" ls-files -z -- '*.ps1' ':!project/legacy' | (cd "${repoDir}" && xargs -0 grep -niE 'Remove-Item[^#]*-Recurse|\]::Delete\([^)]*,|rmdir|\brd[[:space:]]+/s' --) || true)"
	[[ -z "${psRm}" ]] || fBad "a bare recursive removal in PowerShell: ${psRm//$'\n'/; }"
	for f in install.ps1 cicd/utility/winpath-regress.ps1 cicd/utility/winpath-sandbox.ps1; do
		# shellcheck disable=SC2016  ## the scripts' own $tmpParent, matched literally
		grep -qF 'Remove-SafeTree -Parent $tmpParent -Path' "${repoDir}/${f}" || fBad "${f} no longer removes its scratch through Remove-SafeTree"
	done

	fTest dcr5x 20260909-38-shclpath-fails-without-registry
	##	20260909 item 38: the setup's PATH script exited 0 when it could not
	##	write, so the setup's fallback message never showed. There is no
	##	registry here at all, which is a failure it must report.
	pwsh -NoProfile -File "${repoDir}/cicd/packaging/shclpath.ps1" -Dir /shcl-regress >/dev/null 2>&1 \
		&& fBad "shclpath.ps1 exited 0 with no registry to write"

	fTest df0ah 2026110613470316-shclpath-writes-only-its-segment
	##	2026110613470316: -Remove of a folder that wasn't there rewrote a machine
	##	PATH ending in ';' without it, and an add rebuilt the value without its
	##	empty segments. The shipped script runs against a stand-in for the
	##	registry key, since there is none here. Each case prints the value and
	##	how many writes it took.
	cat > "${tmpDir}/shclpath-logic.ps1" <<-'PSEOF'
		Set-StrictMode -Version Latest
		$global:fakeKey = [pscustomobject]@{ Value = ''; Writes = 0 }
		$global:fakeKey | Add-Member -MemberType ScriptMethod -Name GetValue -Value { param($n, $d, $o) $this.Value }
		$global:fakeKey | Add-Member -MemberType ScriptMethod -Name SetValue -Value { param($n, $v, $k) $this.Value = $v; $this.Writes++ }
		$global:fakeKey | Add-Member -MemberType ScriptMethod -Name Close -Value { }
		$text = [IO.File]::ReadAllText($args[0])
		$open = "[Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Control\Session Manager\Environment', `$true)"
		if (-not $text.Contains($open)) { Write-Output 'shclpath.ps1 no longer opens the key as expected'; exit 0 }
		$sb = [scriptblock]::Create($text.Replace($open, '$global:fakeKey'))
		foreach ($c in @(
				@('C:\a;C:\b;', $true), @('C:\a;;C:\b', $true), @('C:\a;C:\shcl;;C:\b;', $true),
				@('C:\a;;C:\b;', $false), @('C:\a;;C:\b', $false), @('C:\a;C:\SHCL', $false), @('', $false))) {
			$global:fakeKey.Value = $c[0]; $global:fakeKey.Writes = 0
			if ($c[1]) { & $sb -Dir 'C:\shcl' -Remove } else { & $sb -Dir 'C:\shcl' }
			Write-Output ('[{0}] {1}' -f $global:fakeKey.Value, $global:fakeKey.Writes)
		}
	PSEOF
	out="$(env -u DISPLAY pwsh -NoProfile -File "${tmpDir}/shclpath-logic.ps1" "${repoDir}/cicd/packaging/shclpath.ps1" 2>&1 || true)"
	want='[C:\a;C:\b;] 0
[C:\a;;C:\b] 0
[C:\a;C:\b] 1
[C:\a;;C:\b;C:\shcl] 1
[C:\a;;C:\b;C:\shcl] 1
[C:\a;C:\SHCL] 0
[C:\shcl] 1'
	[[ "${out}" == "${want}" ]] || fBad "shclpath.ps1 wrote more than its own segment: ${out@Q}"
else
	echo "shell-regress: pwsh not installed - PowerShell rows skipped"
	fTestSkipBlock
fi

fTest dc3b5 20260830b-12-system-install-modes
##	20260830b item 12: nothing set the modes on a system install, and sudo keeps
##	the caller's umask, so under 077 the tree and the launcher came out 0700 and
##	only root could run what had just been installed for everyone. 20260901b
##	item 16: the widening covered the install root alone, and a man1 directory
##	the installer had to create stayed root-only. The installer's own lay-down
##	step runs here on a staged payload, under that umask, into a sandbox whose
##	bin and man1 directories do not exist yet.
eval "$(sed -n '/^fWidenModes()/,/^}/p;/^fTopMissing()/,/^}/p;/^fLinkOwner()/,/^}/p;/^fLayDown()/,/^}/p' "${repoDir}/install.bash")"
(
	umask 077
	mkdir -p "${tmpDir}/stage/code" "${tmpDir}/stage/man" "${tmpDir}/stage/completions" "${tmpDir}/sys/usr/local/share"
	printf 'bin\n'  > "${tmpDir}/stage/shcl";      chmod 700 "${tmpDir}/stage/shcl"
	printf 'data\n' > "${tmpDir}/stage/code/lib.rs"
	printf 'man\n'  > "${tmpDir}/stage/man/shcl.1"
	printf 'comp\n' > "${tmpDir}/stage/completions/shcl.bash"
	## The installer's own globals, as the lifted function reads them.
	# shellcheck disable=SC2034
	asroot="" tmp="${tmpDir}/stage" dest="${tmpDir}/sys/opt/shcl" link="${tmpDir}/sys/usr/local/bin/shcl"
	# shellcheck disable=SC2034
	manlink="${tmpDir}/sys/usr/local/share/man/man1/shcl.1" target=system have_dropins=1 have_docs=1
	fLayDown
)
while IFS= read -r row; do
	case "${row}" in
		"755 d "*|"755 f ${tmpDir}/sys/opt/shcl/shcl"|"644 f "*|"777 l "*) ;;
		*) fBad "install.bash left a system install unreadable: ${row}" ;;
	esac
done < <(find "${tmpDir}/sys/opt" "${tmpDir}/sys/usr/local/bin" "${tmpDir}/sys/usr/local/share/man" -printf '%m %y %p\n' | sort)
[[ -L "${tmpDir}/sys/usr/local/share/man/man1/shcl.1" ]] || fBad "install.bash did not link the man page"

fTest dgwym 2026121915322817-system-install-folder-a-link
##	2026121915322817: BSD and macOS chmod -R don't follow a link named on the command line, so a system install whose folder was a link to a real one stayed 700 and 600 under umask 077, and only root could run shcl. GNU chmod follows it, so asroot here runs chmod -P, which acts as BSD's does. A chmod without -P, such as coreutils before 9.5, can't stand in, and the row skips.
lp="${tmpDir}/linkprobe"; mkdir -p "${lp}/real"; ln -s "${lp}/real" "${lp}/to"
if chmod -R -P u+r "${lp}/to" 2>/dev/null; then
	eval "$(sed -n '/^fWidenModes()/,/^}/p;/^fTopMissing()/,/^}/p;/^fLinkOwner()/,/^}/p;/^fLayDown()/,/^}/p' "${repoDir}/install.bash")"
	fBsdRoot(){ if [[ "${1}" == chmod ]]; then shift; command chmod -P "$@"; else "$@"; fi; }
	lsys="${tmpDir}/linksys"
	(
		umask 077
		mkdir -p "${lsys}/stage/code" "${lsys}/stage/man" "${lsys}/stage/completions" "${lsys}/disk2/shcl" "${lsys}/usr/local/bin" "${lsys}/usr/local/share/man/man1"
		printf 'bin\n' > "${lsys}/stage/shcl"; printf 'data\n' > "${lsys}/stage/code/lib.rs"; printf 'man\n' > "${lsys}/stage/man/shcl.1"; printf 'comp\n' > "${lsys}/stage/completions/shcl.bash"
		chmod 700 "${lsys}/stage/shcl"
		ln -s "${lsys}/disk2/shcl" "${lsys}/usr/local/shcl"
		# shellcheck disable=SC2034  ## the installer's own globals, as the lifted function reads them
		asroot=fBsdRoot tmp="${lsys}/stage" dest="${lsys}/usr/local/shcl" link="${lsys}/usr/local/bin/shcl"
		# shellcheck disable=SC2034
		manlink="${lsys}/usr/local/share/man/man1/shcl.1" target=system have_dropins=1 have_docs=1
		fLayDown
	)
	while IFS= read -r row; do
		case "${row}" in
			"755 d "*|"755 f ${lsys}/disk2/shcl/shcl"|"644 f "*) ;;
			*) fBad "install.bash left a system install through a linked folder unreadable: ${row}" ;;
		esac
	done < <(find "${lsys}/disk2/shcl" -printf '%m %y %p\n' | sort)
	[[ -f "${lsys}/disk2/shcl/code/lib.rs" ]] || fBad "install.bash did not lay down through a linked install folder"
else
	echo "shell-regress: chmod has no -P - linked install folder row skipped"
	fTestSkip
fi

fTest dgy1p 2026122018212791-system-install-rerun-after-failed-mkdir
##	2026122018212791: a system install under umask 077 that stopped after its mkdir, such as on a full disk, left /opt, the bin folder and the man folder 700, and the rerun widened only the folders it found missing, so they stayed 700 and only root could run shcl. asroot fails every cp in the first run here.
nBadBefore="${nBad}"
(
	eval "$(sed -n '/^fDie()/p;/^fWidenModes()/,/^}/p;/^fTopMissing()/,/^}/p;/^fLinkOwner()/,/^}/p;/^fLayDown()/,/^}/p' "${repoDir}/install.bash")"
	fs="${tmpDir}/failsys"
	umask 077
	mkdir -p "${fs}/stage/code" "${fs}/stage/man" "${fs}/stage/completions" "${fs}/sys/usr/local/share"
	printf 'bin\n' > "${fs}/stage/shcl"; printf 'data\n' > "${fs}/stage/code/lib.rs"; printf 'man\n' > "${fs}/stage/man/shcl.1"; printf 'comp\n' > "${fs}/stage/completions/shcl.bash"
	chmod 700 "${fs}/stage/shcl"
	# shellcheck disable=SC2329  ## asroot runs it
	fNoSpace(){ if [[ "${1}" == cp ]]; then echo 'cp: No space left on device' >&2; return 1; fi; "$@"; }
	# shellcheck disable=SC2034  ## the installer's own globals, as the lifted function reads them
	asroot=fNoSpace tmp="${fs}/stage" dest="${fs}/sys/opt/shcl" olddest="" link="${fs}/sys/usr/local/bin/shcl"
	# shellcheck disable=SC2034
	manlink="${fs}/sys/usr/local/share/man/man1/shcl.1" target=system have_dropins=1 have_docs=1
	rc=0; out="$(fLayDown 2>&1)" || rc=$?
	[[ "${rc}" == 1 && "${out}" == *"No space left"* ]] || fBad "install.bash's first run didn't stop on the failed copy: exit ${rc}: ${out@Q}"
	rm -f "${dest}/.shcl.lock"
	asroot=""
	rc=0; out="$(fLayDown 2>&1)" || rc=$?
	[[ "${rc}" == 0 ]] || fBad "install.bash's rerun failed: exit ${rc}: ${out@Q}"
	while IFS= read -r row; do
		case "${row}" in
			"755 d "*|"755 f ${fs}/sys/opt/shcl/shcl"|"644 f "*|"777 l "*) ;;
			*) fBad "install.bash's rerun left a system install unreadable: ${row}" ;;
		esac
	done < <(find "${fs}/sys/opt" "${fs}/sys/usr/local/bin" "${fs}/sys/usr/local/share/man" -printf '%m %y %p\n' | sort)
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))

fTest dfz3a 2026110215285717-install-bash-freebsd-move
##	2026110215285717: a FreeBSD system install moves from /opt/shcl to
##	/usr/local/shcl, and the old one goes, so nobody ends up with 2. The
##	lay-down runs on a staged payload in a sandbox, over an old install whose
##	links point into it. One old dir has a file of someone else's, and stays.
eval "$(sed -n '/^fWidenModes()/,/^}/p;/^fTopMissing()/,/^}/p;/^fLinkOwner()/,/^}/p;/^fRemoveLaidDown()/,/^}/p;/^fLayDown()/,/^}/p' "${repoDir}/install.bash")"
for how in clean kept; do
	fb="${tmpDir}/fbmove-${how}"
	mkdir -p "${fb}/stage/code" "${fb}/stage/man" "${fb}/stage/completions" "${fb}/opt/shcl/code" "${fb}/opt/shcl/man" "${fb}/usr/local/bin" "${fb}/usr/local/share/man/man1"
	printf 'new\n' > "${fb}/stage/shcl"; printf 'new\n' > "${fb}/stage/code/lib.rs"; printf 'new\n' > "${fb}/stage/man/shcl.1"; printf 'new\n' > "${fb}/stage/completions/_shcl"
	printf 'old\n' > "${fb}/opt/shcl/shcl"; printf 'old\n' > "${fb}/opt/shcl/code/lib.rs"; printf 'old\n' > "${fb}/opt/shcl/man/shcl.1"
	[[ "${how}" == kept ]] && printf 'mine\n' > "${fb}/opt/shcl/notes.txt"
	ln -s "${fb}/opt/shcl/shcl" "${fb}/usr/local/bin/shcl"; ln -s "${fb}/opt/shcl/man/shcl.1" "${fb}/usr/local/share/man/man1/shcl.1"
	out="$(
		# shellcheck disable=SC2034  ## the installer's own globals, as the lifted functions read them
		asroot="" tmp="${fb}/stage" dest="${fb}/usr/local/shcl" olddest="${fb}/opt/shcl" link="${fb}/usr/local/bin/shcl"
		# shellcheck disable=SC2034
		manlink="${fb}/usr/local/share/man/man1/shcl.1" target=system have_dropins=1 have_docs=1 installed=3.0.0-beta1 version=3.0.0-beta.2
		[[ "$(fLinkOwner "${link}" "${dest}" "${olddest}")" == ours ]] || echo "old link not ours"
		fLayDown
		printf '%s\n' "${moved_note:-}"
	)"
	[[ "$(readlink "${fb}/usr/local/bin/shcl")" == "${fb}/usr/local/shcl/shcl" && "$(readlink "${fb}/usr/local/share/man/man1/shcl.1")" == "${fb}/usr/local/shcl/man/shcl.1" ]] \
		|| fBad "install.bash left a link into /opt/shcl after the FreeBSD move (${how})"
	[[ "$(cat "${fb}/usr/local/shcl/shcl" "${fb}/usr/local/shcl/code/lib.rs")" == $'new\nnew' ]] || fBad "install.bash did not lay the FreeBSD move down in /usr/local/shcl (${how})"
	if [[ "${how}" == clean ]]; then
		[[ ! -e "${fb}/opt/shcl" && "${out}" == "removed the install in ${fb}/opt/shcl" ]] || fBad "install.bash left the old /opt/shcl after the FreeBSD move: ${out@Q}"
	else
		[[ -f "${fb}/opt/shcl/notes.txt" && ! -e "${fb}/opt/shcl/shcl" && ! -e "${fb}/opt/shcl/code" && "${out}" == *", and left the folder, since it has files this installer didn't put there" ]] \
			|| fBad "install.bash mishandled an old /opt/shcl with a file of someone else's in it: ${out@Q}"
	fi
done
##	The uninstall takes an old /opt/shcl too, with or without a new install
##	beside it. Its block is lifted and run on the same kind of sandbox.
# shellcheck disable=SC2016  ## install.bash's own text, matched literally
unCode="$(sed -n '/^fDie() /p;/^if (( uninstall )); then$/,/^fi$/p' "${repoDir}/install.bash")"
for how in alone both; do
	fb="${tmpDir}/fbun-${how}"
	mkdir -p "${fb}/opt/shcl/code" "${fb}/usr/local/bin"
	printf 'old\n' > "${fb}/opt/shcl/shcl"; printf 'old\n' > "${fb}/opt/shcl/code/lib.rs"
	ln -s "${fb}/opt/shcl/shcl" "${fb}/usr/local/bin/shcl"
	[[ "${how}" == both ]] && { mkdir -p "${fb}/usr/local/shcl"; printf 'new\n' > "${fb}/usr/local/shcl/shcl"; ln -sfn "${fb}/usr/local/shcl/shcl" "${fb}/usr/local/bin/shcl"; }
	out="$(
		# shellcheck disable=SC2034  ## the installer's own globals, as the lifted block reads them
		uninstall=1 assume_yes=1 asroot="" target=system dest="${fb}/usr/local/shcl" olddest="${fb}/opt/shcl" sysdest="${fb}/usr/local/shcl" sysold="${fb}/opt/shcl"
		# shellcheck disable=SC2034
		link="${fb}/usr/local/bin/shcl" manlink="${fb}/usr/local/share/man/man1/shcl.1"
		eval "${unCode}"
		echo "fell through"
	)"
	[[ ! -e "${fb}/opt/shcl" && ! -e "${fb}/usr/local/shcl" && ! -L "${fb}/usr/local/bin/shcl" && "${out}" == *$'\nremoved' && "${out}" == *"${fb}/opt/shcl"* ]] \
		|| fBad "install.bash --uninstall left part of an old /opt/shcl install (${how}): ${out@Q}"
done

fTest dcv6j 20260918b-41-man-link-not-ours
##	20260918b item 41: the man link kept the older test, a symlink or nothing,
##	so a man1/shcl.1 linking to a stow or hand-built copy was repointed at ours
##	and the uninstall then deleted it as ours. A user install into a scratch
##	HOME, laid down by the lifted step, then removed by the real script, which
##	needs no network to uninstall.
nBadBefore="${nBad}"
(
	uhome="${tmpDir}/manhome"; mkdir -p "${uhome}/.local/share/man/man1" "${uhome}/stow"
	printf 'theirs\n' > "${uhome}/stow/shcl.1"
	ln -s "${uhome}/stow/shcl.1" "${uhome}/.local/share/man/man1/shcl.1"
	# shellcheck disable=SC2034
	asroot="" tmp="${tmpDir}/stage" dest="${uhome}/.local/share/shcl" link="${uhome}/.local/bin/shcl"
	# shellcheck disable=SC2034
	manlink="${uhome}/.local/share/man/man1/shcl.1" target=user have_dropins=1 have_docs=1
	man_note=""
	fLayDown
	[[ "$(readlink -- "${manlink}")" == "${uhome}/stow/shcl.1" ]] || fBad "install.bash repointed a man link that was not its own"
	[[ "${man_note:-}" == *"links to ${uhome}/stow/shcl.1"* ]] || fBad "install.bash left someone else's man link without saying so: ${man_note@Q}"
	HOME="${uhome}" bash "${repoDir}/install.bash" --uninstall --target=user --yes >/dev/null 2>&1 || fBad "install.bash --uninstall failed"
	[[ -L "${manlink}" && -e "${uhome}/stow/shcl.1" ]] || fBad "install.bash --uninstall removed a man link that was not its own"
	[[ -e "${dest}/shcl" ]] && fBad "install.bash --uninstall left its own binary"
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))

fTest dd70b 20260924d-idea2-uninstall-nothing-there
##	20260924d idea 2: --uninstall said "removed" in a home with no install.
nh="${tmpDir}/nothinghome"; mkdir -p "${nh}"
out="$(HOME="${nh}" bash "${repoDir}/install.bash" --uninstall --target=user --yes 2>&1 || true)"
[[ "${out}" == *"nothing to remove"* && "${out}" != *removed* ]] || fBad "install.bash --uninstall with nothing installed said: ${out@Q}"

fTest dc47a 20260901b-34-uninstall-globs-as-root
##	20260901b item 34: the uninstall's payload globs used to expand in the
##	unprivileged shell that called sudo, so a system tree only root could list
##	left them unexpanded - nothing was removed and the run then reported the
##	install directory as holding files it had not put there. The stand-in below
##	is what privilege buys: a directory the calling shell cannot read and the
##	command it runs can.
eval "$(sed -n '/^fRemoveLaidDown()/,/^}/p' "${repoDir}/install.bash")"
nBadBefore="${nBad}"
(
	udir="${tmpDir}/uninst"
	mkdir -p "${udir}/code" "${udir}/scripts" "${udir}/man" "${udir}/completions"
	printf 'x\n' > "${udir}/code/lib.rs"
	printf 'x\n' > "${udir}/scripts/shcl.bash"
	printf 'x\n' > "${udir}/man/shcl.1"
	printf 'x\n' > "${udir}/completions/shcl.bash"
	export SHCL_TEST_LOCKED="${udir}/code"
	cat > "${tmpDir}/asroot" <<-'EOS'
		#!/bin/bash
		chmod 700 "${SHCL_TEST_LOCKED}"
		"$@"; rc=$?
		[[ -d "${SHCL_TEST_LOCKED}" ]] && chmod 000 "${SHCL_TEST_LOCKED}"
		exit "${rc}"
	EOS
	chmod 755 "${tmpDir}/asroot"
	chmod 000 "${udir}/code"
	# shellcheck disable=SC2034  ## the lifted function's own global
	asroot="${tmpDir}/asroot"
	fRemoveLaidDown "${udir}"
	chmod 700 "${udir}/code" 2>/dev/null || true
	for d in code scripts man completions; do
		[[ -e "${udir}/${d}" ]] && fBad "install.bash uninstall left ${d} behind"
	done
	rmdir "${udir}" 2>/dev/null || fBad "install.bash uninstall did not empty the install directory"
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))

fTest dcr5y 20260909-38-uninstall-removes-only-its-files
##	20260909 item 38: the uninstall emptied code/ and scripts/ by glob, taking
##	files the installer never wrote, and left the staging file an interrupted
##	install drops.
nBadBefore="${nBad}"
(
	udir="${tmpDir}/uninst-mine"
	mkdir -p "${udir}/code" "${udir}/scripts" "${udir}/man" "${udir}/completions"
	for f in code/lib.rs code/shcl.go code/shcl.py code/shcl.h code/shcl.hpp scripts/shcl.bash scripts/shcl.ps1 man/shcl.1 completions/shcl.bash completions/_shcl .shcl.new; do
		printf 'x\n' > "${udir}/${f}"
		##	2026112812091225: an install stops partway with each file staged
		##	under a hidden name beside its own.
		[[ "${f}" == code/* || "${f}" == man/* || "${f}" == completions/* ]] && printf 'x\n' > "${udir}/${f%/*}/.${f##*/}.new"
	done
	printf 'mine\n' > "${udir}/code/local.rs"
	# shellcheck disable=SC2034  ## the lifted function's own global
	asroot=""
	fRemoveLaidDown "${udir}"
	[[ -f "${udir}/code/local.rs" ]] || fBad "install.bash uninstall deleted a file it never installed"
	[[ -e "${udir}/code/lib.rs" ]] && fBad "install.bash uninstall left an installed file behind"
	[[ -e "${udir}/.shcl.new" ]] && fBad "install.bash uninstall left the staging file behind"
	[[ -z "$(find "${udir}" -name '.*.new')" ]] || fBad "install.bash uninstall left staged files behind: $(find "${udir}" -name '.*.new' | tr '\n' ' ')"
	for d in scripts man completions; do
		[[ -e "${udir}/${d}" ]] && fBad "install.bash uninstall left ${d} behind"
	done
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))

fTest dgc02 2026120709562818-install-bash-lock-read-as-root
##	2026120709562818: sudo under umask 077 makes a new DEST 700 root, and the lock was read as the caller, so the EXIT trap and the end of fLayDown left it, and the next run, finding no owner, never took it over and stopped on "(it just started)". The stand-in is the one dc47a uses: a DEST the calling shell can't enter and the command asroot runs can. Root enters it anyway, so the row needs a plain user.
if ((EUID != 0)); then
	nBadBefore="${nBad}"
	(
		eval "$(sed -n '/^fDie()/p;/^fUnlock()/p;/^fWidenModes()/,/^}/p;/^fTopMissing()/,/^}/p;/^fLinkOwner()/,/^}/p;/^fLayDown()/,/^}/p' "${repoDir}/install.bash")"
		lk="${tmpDir}/lockroot"; mkdir -p "${lk}/stage" "${lk}/usr/local/bin"
		printf 'bin\n' > "${lk}/stage/shcl"; chmod 755 "${lk}/stage/shcl"
		export SHCL_TEST_LOCKDEST="${lk}/opt/shcl"
		cat > "${lk}/asroot" <<-'EOS'
			#!/bin/bash
			[[ -d "${SHCL_TEST_LOCKDEST}" ]] && chmod 700 "${SHCL_TEST_LOCKDEST}"
			"$@"; rc=$?
			[[ -d "${SHCL_TEST_LOCKDEST}" ]] && chmod 000 "${SHCL_TEST_LOCKDEST}"
			exit "${rc}"
		EOS
		chmod 755 "${lk}/asroot"
		trap 'chmod 700 "${SHCL_TEST_LOCKDEST}" 2>/dev/null || true' EXIT
		# shellcheck disable=SC2034  ## the lifted functions' own globals
		asroot="${lk}/asroot" tmp="${lk}/stage" dest="${SHCL_TEST_LOCKDEST}" olddest="" link="${lk}/usr/local/bin/shcl" manlink="${lk}/man1/shcl.1" target=system have_dropins=0 have_docs=0
		host="$(uname -n)"
		fLocked(){ mkdir -p "${dest}"; chmod 700 "${dest}"; rm -f "${dest}/shcl" "${dest}/.shcl.lock"; [[ -z "${1:-}" ]] || ln -s "$1" "${dest}/.shcl.lock"; chmod 000 "${dest}"; }
		fLockNow(){ chmod 700 "${dest}"; readlink -- "${dest}/.shcl.lock" || true; chmod 000 "${dest}"; }
		##	A dead run's lock is taken over, and the run's own end removes the lock it took.
		sleep 0 & deadPid=$!; wait "${deadPid}" || true
		fLocked "pid ${deadPid} on ${host}"
		rc=0; out="$(fLayDown 2>&1)" || rc=$?
		[[ "${rc}" == 0 ]] || fBad "install.bash did not take over a dead run's lock in a DEST only root can read: exit ${rc}: ${out@Q}"
		[[ -z "$(fLockNow)" ]] || fBad "install.bash left a lock in a DEST only root can read: $(fLockNow)"
		##	A live run's lock stops the run, and the line names its owner.
		sleep 60 & livePid=$!
		fLocked "pid ${livePid} on ${host}"
		rc=0; out="$(fLayDown 2>&1)" || rc=$?
		[[ "${rc}" == 1 && "${out}" == *"another install into ${dest} is running (pid ${livePid} on ${host})"* ]] \
			|| fBad "install.bash did not name the live run that holds a lock in a DEST only root can read: exit ${rc}: ${out@Q}"
		[[ "$(fLockNow)" == "pid ${livePid} on ${host}" ]] || fBad "install.bash took a live run's lock: $(fLockNow)"
		kill "${livePid}" 2>/dev/null || true; wait "${livePid}" 2>/dev/null || true
		##	A run that fails after it took the lock leaves none, through the EXIT trap.
		fLocked ""
		chmod 000 "${tmp}/shcl"
		rc=0
		# shellcheck disable=SC2034  ## fUnlock's own global, set here as install.bash sets it before its trap
		out="$(held_lock=""; trap fUnlock EXIT; fLayDown 2>&1)" || rc=$?
		chmod 755 "${tmp}/shcl"
		[[ "${rc}" == 1 && "${out}" == *"couldn't install into ${dest}, so nothing there was replaced"* ]] || fBad "install.bash did not stop on an unreadable staged file: exit ${rc}: ${out@Q}"
		[[ -z "$(fLockNow)" ]] || fBad "install.bash's EXIT trap left the lock in a DEST only root can read: $(fLockNow)"
		exit $((nBad - nBadBefore))
	) || nBad=$((nBad + 1))
else
	fTestSkipBlock
fi

fTest dc47f 20260901b-36-bin-link-owner
##	20260901b item 36: only a real file at the bin path was refused, so a
##	symlink to a cargo-built or hand-built copy was replaced with nothing said.
eval "$(sed -n '/^fLinkOwner()/,/^}/p' "${repoDir}/install.bash")"
nBadBefore="${nBad}"
(
	odir="${tmpDir}/owner"; mkdir -p "${odir}/dest" "${odir}/bin" "${odir}/other"
	printf 'x\n' > "${odir}/dest/shcl"; printf 'x\n' > "${odir}/other/shcl"
	[[ "$(fLinkOwner "${odir}/bin/shcl" "${odir}/dest")" == "free" ]] \
		|| fBad "install.bash refused a bin path with nothing at it"
	ln -s "${odir}/dest/shcl" "${odir}/bin/shcl"
	[[ "$(fLinkOwner "${odir}/bin/shcl" "${odir}/dest")" == "ours" ]] \
		|| fBad "install.bash refused its own link"
	ln -sfn "${odir}/other/shcl" "${odir}/bin/shcl"
	[[ "$(fLinkOwner "${odir}/bin/shcl" "${odir}/dest")" == "elsewhere ${odir}/other/shcl" ]] \
		|| fBad "install.bash would replace a symlink pointing somewhere else"
	rm -f "${odir}/bin/shcl"; printf 'x\n' > "${odir}/bin/shcl"
	[[ "$(fLinkOwner "${odir}/bin/shcl" "${odir}/dest")" == "file" ]] \
		|| fBad "install.bash would replace a real file at the bin path"
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))

fTest dc47g 20260901b-37-shadowing-copy-seen
##	20260901b item 37: the receipt ran the link the installer had just written,
##	so another shcl earlier on PATH was invisible and the next one the user
##	typed was someone else's.
eval "$(sed -n '/^fShadowedBy()/,/^}/p' "${repoDir}/install.bash")"
nBadBefore="${nBad}"
(
	sdir="${tmpDir}/shadow"; mkdir -p "${sdir}/ours" "${sdir}/theirs"
	printf '#!/bin/sh\necho ours\n' > "${sdir}/ours/shcl"; chmod 755 "${sdir}/ours/shcl"
	printf '#!/bin/sh\necho theirs\n' > "${sdir}/theirs/shcl"; chmod 755 "${sdir}/theirs/shcl"
	PATH="${sdir}/ours:${PATH}" fShadowedBy "${sdir}/ours/shcl" >/dev/null \
		&& fBad "install.bash called its own copy a shadow"
	out="$(PATH="${sdir}/theirs:${sdir}/ours:${PATH}" fShadowedBy "${sdir}/ours/shcl" || true)"
	[[ "${out}" == "${sdir}/theirs/shcl" ]] \
		|| fBad "install.bash did not see the copy shadowing it: ${out@Q}"
	PATH="${sdir}/nowhere:/nonexistent" fShadowedBy "${sdir}/ours/shcl" >/dev/null \
		&& fBad "install.bash reported a shadow where there is no shcl at all"
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))
##	The install.ps1 half was a source grep, and it passed while the check it
##	looked for threw on every first install (20260918b item 5). The pwsh block
##	runs Get-ShclShadow over the same three answers instead.
# grep -q 'Get-Command shcl -ErrorAction SilentlyContinue' "${repoDir}/install.ps1" \
# 	|| fBad "install.ps1 never asks what shcl resolves to on PATH"

fTest dc47j 20260901b-39-read-only-home-probed-first
##	20260901b item 39: a read-only HOME got through both downloads and then
##	failed on a raw mkdir error. The destinations are probed first, and the
##	probe has to walk up to whatever exists.
eval "$(sed -n '/^fNearestExisting()/,/^}/p' "${repoDir}/install.bash")"
nBadBefore="${nBad}"
(
	wdir="${tmpDir}/writable"; mkdir -p "${wdir}/home"
	[[ "$(fNearestExisting "${wdir}/home/.local/share/shcl")" == "${wdir}/home" ]] \
		|| fBad "install.bash did not walk up to the nearest existing directory"
	[[ "$(fNearestExisting "${wdir}/home")" == "${wdir}/home" ]] \
		|| fBad "install.bash did not accept a directory that is already there"
	chmod 500 "${wdir}/home"
	near="$(fNearestExisting "${wdir}/home/.local/share/shcl")"
	[[ -w "${near}" ]] && fBad "install.bash would have downloaded into a read-only home"
	chmod 700 "${wdir}/home"
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))
# shellcheck disable=SC2016  ## install.bash's own $variable, matched literally
downloadLine="$( { grep -n 'downloading \${asset}' "${repoDir}/install.bash" || true; } | head -n1 | cut -d: -f1)"
probeLine="$( { grep -n "isn't writable" "${repoDir}/install.bash" || true; } | head -n1 | cut -d: -f1)"
if [[ -z "${downloadLine}" || -z "${probeLine}" ]] || ((probeLine >= downloadLine)); then
	fBad "install.bash downloads before it knows the destination can be written"
fi

fTest dd51j 20260829-17-smoke-test-and-glibc-floors
##	20260829 item 17: the binary first ran after it was installed, so a box
##	below its glibc floor got a raw loader error over a broken install. The
##	lifted smoke step, on a stand-in failing the way the loader does, one the
##	temp dir cannot execute, and one that runs. It has to come before the
##	lay-down, which is the rest of the fix.
# shellcheck disable=SC2016  ## install.bash's own text, matched literally
smokeCode="$(sed -n '/^fDie() /p;/^case "\${osname}-\${arch}" in$/,/^esac$/p;/^smoke_status=0$/,/^fi$/p' "${repoDir}/install.bash")"
mkdir -p "${tmpDir}/smoke"
fSmoke(){   ## fSmoke EXIT [ARCH [OS]]: the lifted step on a stand-in that exits EXIT
	printf '#!/bin/sh\necho "shcl: version GLIBC_2.34 not found" >&2\nexit %s\n' "$1" > "${tmpDir}/smoke/shcl"
	chmod 755 "${tmpDir}/smoke/shcl"
	# shellcheck disable=SC2034  ## the lifted step's own globals
	( tmp="${tmpDir}/smoke" arch="${2:-x86_64}" osname="${3:-linux}"; eval "${smokeCode}"; echo "smoke passed" ) 2>&1 || true
}
out="$(fSmoke 127)"
[[ "${out}" == *"needs glibc 2.34 or newer"*"cargo install shcl"* && "${out}" != *"smoke passed"* ]] \
	|| fBad "install.bash does not stop on a binary below its glibc floor, naming the floor and cargo install: ${out@Q}"
##	20260830 item 42: the arm64 binary is built against an older glibc, and the
##	message named the x86_64 floor for both.
out="$(fSmoke 127 arm64)"
line="$(grep -F "doesn't run here" <<<"${out}" || true)"
[[ "${line}" == *"needs glibc 2.30 or newer"* && "${line}" != *"2.34"* && "${out}" != *"smoke passed"* ]] \
	|| fBad "install.bash names the wrong glibc floor for arm64: ${out@Q}"
out="$(fSmoke 1 x86_64 freebsd)"
line="$(grep -F "doesn't run here" <<<"${out}" || true)"
[[ "${line}" == *"freebsd-x86_64 binary"*"FreeBSD 14 or newer"* && "${line}" != *glibc* && "${line}" != *musl* ]] \
	|| fBad "install.bash names a Linux floor for the FreeBSD binary: ${out@Q}"
out="$(fSmoke 126)"
[[ "${out}" == *"noexec"* && "${out}" != *"smoke passed"* ]] || fBad "install.bash does not name a temp dir it cannot execute from: ${out@Q}"
out="$(fSmoke 0)"
[[ "${out}" == "smoke passed" ]] || fBad "install.bash stopped on a binary that runs: ${out@Q}"
smokeLine="$( { grep -n '^smoke_status=0$' "${repoDir}/install.bash" || true; } | head -n1 | cut -d: -f1)"
layLine="$( { grep -n '^fLayDown$' "${repoDir}/install.bash" || true; } | head -n1 | cut -d: -f1)"
if [[ -z "${smokeLine}" || -z "${layLine}" ]] || ((smokeLine >= layLine)); then
	fBad "install.bash does not run the binary before laying it down"
fi

fTest ddkck 2026100313461652-install-bash-macos-floor
##	The universal binary is built for macOS 13 and up, and dyld refuses it
##	below that with a raw abort. The lifted smoke step names that floor.
out="$(fSmoke 134 universal macos)"
line="$(grep -F "doesn't run here" <<<"${out}" || true)"
[[ "${line}" == *"macos-universal binary"*"macOS 13 or newer"* && "${line}" != *glibc* && "${line}" != *musl* && "${out}" != *"smoke passed"* ]] \
	|| fBad "install.bash does not name the macOS floor for the macOS binary: ${out@Q}"

fTest dd51k 20260829-19-uninstall-hint-under-one-liner
##	20260829 item 19: the uninstall hint printed $0, which under the one-liner
##	is a descriptor or `bash`. The three lifted lines, run each way a script
##	reaches bash: the pipe form and the stdin form get the documented one-liner,
##	and a file gets its own path.
rerunCode="$(grep -F -e 'rerun=' -e 'to remove it again: ' "${repoDir}/install.bash" || true)"
if [[ "$(grep -c . <<<"${rerunCode}")" != 3 ]]; then
	fBad "install.bash's uninstall hint is not the three lines this row lifts: ${rerunCode@Q}"
else
	printf 'target=user\n%s\n' "${rerunCode}" > "${tmpDir}/rerun.bash"
	oneLiner="bash <(curl -fsSL https://raw.githubusercontent.com/yottacore/shcl/main/install.bash)"
	grep -qF -- "${oneLiner}" "${repoDir}/project/install.md" || fBad "project/install.md no longer documents the one-liner install.bash names: ${oneLiner}"
	out="$(bash <(cat "${tmpDir}/rerun.bash"))"
	[[ "${out}" == "to remove it again: ${oneLiner} --uninstall --target=user" ]] || fBad "install.bash's uninstall hint under the one-liner: ${out@Q}"
	out="$(cd "${tmpDir}" && bash < "${tmpDir}/rerun.bash")"
	[[ "${out}" == "to remove it again: ${oneLiner} --uninstall --target=user" ]] || fBad "install.bash's uninstall hint when piped: ${out@Q}"
	out="$(bash "${tmpDir}/rerun.bash")"
	[[ "${out}" == "to remove it again: ${tmpDir}/rerun.bash --uninstall --target=user" ]] || fBad "install.bash's uninstall hint from a file: ${out@Q}"
fi

fTest dd51m 20260803-21-system-link-in-a-bin-dir
##	20260803 item 21: a system install linked into an administrator's sbin,
##	which the user who ran the installer does not have on PATH.
# shellcheck disable=SC2016  ## install.bash's own text, matched literally
sysLink="$(sed -n '/^if \[\[ "\${target}" == "system" \]\]; then$/,/^else$/{s/^[[:space:]]*link="\(.*\)"$/\1/p}' "${repoDir}/install.bash")"
[[ "${sysLink}" == /*/bin/shcl ]] || fBad "install.bash links a system install at ${sysLink@Q}, not in a bin dir"

fTest dc47n 20260901b-40-fresh-clone-starts-on-dev
##	20260901b item 40: a fresh clone was left on main while contributing.md says
##	to branch from dev. The lifted function decides; an existing checkout or an
##	edited tree is left where it is.
eval "$(sed -n '/^fStartOnDev()/,/^}/p' "${repoDir}/install-dev.bash")"
nBadBefore="${nBad}"
(
	unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_COMMON_DIR GIT_PREFIX GIT_CONFIG_COUNT
	gdir="${tmpDir}/devclone"; mkdir -p "${gdir}/origin"
	git -C "${gdir}/origin" init -q --initial-branch=main
	git -C "${gdir}/origin" -c user.email=t@t -c user.name=t commit -q --allow-empty -m first
	git -C "${gdir}/origin" branch dev
	git clone -q --no-hardlinks "${gdir}/origin" "${gdir}/a" 2>/dev/null
	fStartOnDev "${gdir}/a"
	[[ "$(git -C "${gdir}/a" branch --show-current)" == "dev" ]] \
		|| fBad "install-dev.bash left a fresh clone on main"
	git clone -q --no-hardlinks "${gdir}/origin" "${gdir}/b" 2>/dev/null
	printf 'x\n' > "${gdir}/b/edited"
	git -C "${gdir}/b" add edited
	fStartOnDev "${gdir}/b"
	[[ "$(git -C "${gdir}/b" branch --show-current)" == "main" ]] \
		|| fBad "install-dev.bash moved a clone with work already in it"
	mkdir -p "${gdir}/mainonly"
	git -C "${gdir}/mainonly" init -q --initial-branch=main
	git -C "${gdir}/mainonly" -c user.email=t@t -c user.name=t commit -q --allow-empty -m first
	git clone -q --no-hardlinks "${gdir}/mainonly" "${gdir}/c" 2>/dev/null
	fStartOnDev "${gdir}/c"
	[[ "$(git -C "${gdir}/c" branch --show-current)" == "main" ]] \
		|| fBad "install-dev.bash moved a clone of a repo with no dev branch"
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))

fTest dc47p 20260901b-41-rate-limit-named
##	20260901b item 41: an unauthenticated 403 is the API's rate limit and both
##	installers called it "none published yet, or network down". The status
##	itself comes from curl; what is checked here is what each status is called.
eval "$(sed -n '/^fApiFailure()/,/^}/p' "${repoDir}/install.bash")"
[[ "$(fApiFailure 403 stable)" == *"rate limit"* ]] || fBad "install.bash does not call a 403 a rate limit"
[[ "$(fApiFailure 429 stable)" == *"rate limit"* ]] || fBad "install.bash does not call a 429 a rate limit"
[[ "$(fApiFailure 401 stable)" == *"GITHUB_TOKEN"* ]] || fBad "install.bash does not blame the token for a 401"
[[ "$(fApiFailure 404 stable)" == *"none published yet"* ]] || fBad "install.bash calls a 404 a rate limit"
[[ "$(fApiFailure 000 dev)" == *"dev release"* ]] || fBad "install.bash does not name the channel when it cannot reach the API"
grep -q 'rate limit' "${repoDir}/install.bash" || fBad "install.bash does not name a rate limit"
grep -q 'rate limit' "${repoDir}/install.ps1"  || fBad "install.ps1 does not name a rate limit"
grep -q 'GITHUB_TOKEN' "${repoDir}/install.bash" || fBad "install.bash ignores GITHUB_TOKEN"
grep -q 'GITHUB_TOKEN' "${repoDir}/install.ps1"  || fBad "install.ps1 ignores GITHUB_TOKEN"

fTest dcv6g 20260918b-37-token-not-sent-on-downloads
##	20260918b item 37: the token rode on every download, and each release
##	download redirects to another host. curl drops the header there and wget
##	1.x sends it on. Two local https listeners, the first redirecting to the
##	second under another name, and install.bash's own fetch lines for each
##	tool: a download sends no token anywhere, the API calls send it.
if fHave openssl && fHave wget && fHave curl; then
	tdir="${tmpDir}/token"; mkdir -p "${tdir}"
	openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost -addext 'subjectAltName=IP:127.0.0.1,DNS:localhost' \
		-keyout "${tdir}/key.pem" -out "${tdir}/cert.pem" 2>/dev/null
	python3 - "${tdir}" <<'SRVEOF' &
import http.server, ssl, sys, threading
d = sys.argv[1]
def serve(name, redirect_to):
	class H(http.server.BaseHTTPRequestHandler):
		def do_GET(self):
			open(f'{d}/{name}.log', 'a').write(f'{self.path} auth={self.headers.get("Authorization")}\n')
			if redirect_to and self.path.startswith('/download'):
				self.send_response(302); self.send_header('Location', redirect_to() + self.path)
				self.send_header('Content-Length', '0'); self.end_headers()
				return
			if redirect_to and self.path.startswith('/tohttp'):
				self.send_response(302); self.send_header('Location', f'http://127.0.0.1:{plain.server_address[1]}' + self.path)
				self.send_header('Content-Length', '0'); self.end_headers()
				return
			self.send_response(200); self.send_header('Content-Length', '2'); self.end_headers(); self.wfile.write(b'ok')
		def log_message(self, *a):
			pass
	srv = http.server.HTTPServer(('127.0.0.1', 0), H)
	if name != 'plain':
		ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(f'{d}/cert.pem', f'{d}/key.pem')
		srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
	return srv
plain = serve('plain', None)
threading.Thread(target=plain.serve_forever, daemon=True).start()
asset = serve('asset', None)
origin = serve('origin', lambda: f'https://localhost:{asset.server_address[1]}')
threading.Thread(target=asset.serve_forever, daemon=True).start()
open(f'{d}/port', 'w').write(str(origin.server_address[1]))
origin.serve_forever()
SRVEOF
	tokenPid=$!
	for _ in {1..50}; do [[ -s "${tdir}/port" ]] && break; sleep 0.1; done
	printf 'ca_certificate = %s\n' "${tdir}/cert.pem" > "${tdir}/wgetrc"
	##	2026112812091131: the token rode on the API calls' command line, where
	##	any local user reads it from ps. A function in front of each tool logs
	##	every argv the arm passes.
	for tool in curl wget; do
		if [[ "${tool}" == curl ]]; then
			defs="$(sed -n '/^if command -v curl >\/dev\/null; then$/,/^elif /{/^\tf/p;}' "${repoDir}/install.bash")"
		else
			defs="$(sed -n '/^elif command -v wget >\/dev\/null; then$/,/^else$/{/^\tf/p;}' "${repoDir}/install.bash")"
		fi
		(
			eval "${defs}"
			# shellcheck disable=SC2329  ## the eval'd install.bash lines call it
			curl(){ printf '%s\n' "$*" >> "${tdir}/argv-curl.log"; command curl "$@"; }
			# shellcheck disable=SC2329  ## the eval'd install.bash lines call it
			wget(){ printf '%s\n' "$*" >> "${tdir}/argv-wget.log"; command wget "$@"; }
			export GITHUB_TOKEN=regress-token CURL_CA_BUNDLE="${tdir}/cert.pem" WGETRC="${tdir}/wgetrc"
			tmp="${tdir}/tmp-${tool}"; mkdir -m 700 "${tmp}"
			url="https://127.0.0.1:$(cat "${tdir}/port")"
			fFetch "${url}/download/${tool}" "${tdir}/out-${tool}" || echo "fFetch failed" >> "${tdir}/${tool}.err"
			fFetchApi "${url}/api/${tool}" "${tdir}/api-${tool}" || echo "fFetchApi failed" >> "${tdir}/${tool}.err"
			[[ "$(fApiStatus "${url}/api/${tool}")" == "200" ]] || echo "fApiStatus failed" >> "${tdir}/${tool}.err"
		) 2>/dev/null
		[[ -s "${tdir}/${tool}.err" ]] && fBad "install.bash ${tool} arm did not complete its requests: $(tr '\n' ' ' < "${tdir}/${tool}.err")"
		grep -q "^/download/${tool} auth=None$" "${tdir}/asset.log" 2>/dev/null \
			|| fBad "install.bash's ${tool} download sent GITHUB_TOKEN to the host it was redirected to"
		grep -q "^/download/${tool} auth=None$" "${tdir}/origin.log" 2>/dev/null \
			|| fBad "install.bash's ${tool} download sent GITHUB_TOKEN"
		[[ "$(grep -c "^/api/${tool} auth=Bearer regress-token$" "${tdir}/origin.log" 2>/dev/null || true)" == "2" ]] \
			|| fBad "install.bash's ${tool} API calls did not both pass GITHUB_TOKEN"
		[[ "$(grep -c . "${tdir}/argv-${tool}.log" 2>/dev/null || true)" -ge 3 ]] || fBad "install.bash's ${tool} arm ran past the argv wrapper"
		grep -q 'regress-token' "${tdir}/argv-${tool}.log" 2>/dev/null && fBad "install.bash's ${tool} arm put GITHUB_TOKEN on a command line"
		for f in "${tdir}/tmp-${tool}"/*; do
			[[ -e "${f}" ]] || continue
			[[ "$(stat -c %a "${f}")" == 600 ]] || fBad "install.bash's ${tool} arm left the token in a file others can read: ${f}"
		done
	done
else
	fTestSkip
fi

fTest dd702 20260923-15-no-plain-http-redirect
##	20260923 item 15: wget's --https-only covers recursive downloads only, so
##	a download the server redirected to plain http went through at exit 0. The
##	same listeners, with the https one redirecting to a plain one: every fetch
##	line in both installers refuses it and leaves no file.
if [[ -n "${tokenPid:-}" ]]; then
	for inst in install.bash install-dev.bash; do
		for tool in curl wget; do
			defs="$(sed -n "/^\tfWget() { local /p;/^\tfFetch() { /p;/^\tfFetchApi() { /p" "${repoDir}/${inst}" | { if [[ "${tool}" == curl ]]; then grep -v 'fWget\|() { wget '; else grep -v '() { curl '; fi; } || true)"
			rc=0
			(
				eval "${defs}"
				CURL_CA_BUNDLE="${tdir}/cert.pem" WGETRC="${tdir}/wgetrc" fFetch "https://127.0.0.1:$(cat "${tdir}/port")/tohttp/${tool}" "${tdir}/http-${tool}"
			) 2>/dev/null || rc=$?
			((rc != 0)) || fBad "${inst}'s ${tool} fetch followed a redirect to plain http at exit 0"
			[[ ! -e "${tdir}/http-${tool}" ]] || fBad "${inst}'s ${tool} fetch left the plain-http download behind"
			rm -f "${tdir}/http-${tool}"
		done
	done
	kill "${tokenPid}" 2>/dev/null || true
else
	fTestSkip
fi

fTest dd70a 20260926-install-ps1-iex-in-a-script
##	Test-gap audit: install.ps1 piped into iex from inside a script took the
##	caller for its own file, so a failure ran `exit` and ended the caller. On
##	Linux it refuses at once, which is the failure used here.
if fHave pwsh; then
	printf '%s\n' "try { Get-Content '${repoDir}/install.ps1' -Raw | iex } catch { 'caught' }" "'after'" > "${tmpDir}/iexcaller.ps1"
	out="$(env -u DISPLAY -u WAYLAND_DISPLAY pwsh -NoProfile -File "${tmpDir}/iexcaller.ps1" 2>/dev/null || true)"
	[[ "${out}" == *caught*after* ]] || fBad "install.ps1 under iex in a script ended the caller: ${out@Q}"
else
	fTestSkip
fi

fTest dcwqe 20260920-idea8-install-ps1-sums-line-anchored
##	20260920 idea 8: install.ps1 matched the asset name anywhere in a sums line
##	and took the first hit, where install.bash anchors it at the end. No name a
##	cut produces today contains another, but a per-asset sidecar would, and the
##	answer would then be a hash off the wrong line. Both lines are lifted from
##	the shipped file so the check cannot drift from it.
if fHave pwsh; then
	sdir="${tmpDir}/psums"; mkdir -p "${sdir}"
	{
		printf '%064d  shcl-9.9.9-windows-x86_64.exe.sha256\n' 1
		printf '%064d  shcl-9.9.9-windows-x86_64.exe\n' 2
		printf '%064d  shcl-9.9.9-dropins.tar.gz.sha256\n' 3
		printf '%064d  shcl-9.9.9-dropins.tar.gz\n' 4
	} > "${sdir}/sums.txt"
	# shellcheck disable=SC2016  ## PowerShell variable names, matched literally
	sumLines="$(sed -n '/\$want = (Get-Content/p;/\$wantSrc = (Get-Content/p' "${repoDir}/install.ps1")"
	sumCount="$(grep -c . <<<"${sumLines}" || true)"
	[[ "${sumCount}" == 2 ]] || fBad "install.ps1's two sums lines could not be lifted: got ${sumCount}"
	out="$(pwsh -NoProfile -Command "\$sums = '${sdir}/sums.txt'; \$asset = 'shcl-9.9.9-windows-x86_64.exe'; \$dropins = 'shcl-9.9.9-dropins.tar.gz'
${sumLines}
Write-Output \"\$want \$wantSrc\"" 2>&1 || true)"
	[[ "${out}" == "$(printf '%064d %064d' 2 4)" ]] \
		|| fBad "install.ps1 takes a checksum off a sums line that merely contains the asset name: ${out@Q}"
else
	fTestSkip
fi

fTest dcv6q 20260918b-42-publish-flags-not-read-in-message
##	20260918b item 42: the publish script matched -h and -v anywhere in its
##	joined arguments, so `--message "pass -v through to rar"` printed the
##	banner and exited 0 having published nothing. Run from a directory that is
##	not a repo, so the run can only reach the refusal that comes before any
##	write. A stub rar stands in, since the script checks for one first.
nBadBefore="${nBad}"
(
	pdir="${tmpDir}/publish"; mkdir -p "${pdir}/bin" "${pdir}/work"
	printf '#!/bin/sh\nexit 0\n' > "${pdir}/bin/rar"; chmod 755 "${pdir}/bin/rar"
	fPublish(){ (cd "${pdir}/work" && PATH="${pdir}/bin:${PATH}" bash "${repoDir}/cicd/utility/n8git_backup-and-publish" "$@" 2>&1) ;}
	rc=0; out="$(fPublish --quiet --message "pass -v through to rar")" || rc=$?
	[[ "${rc}" != 0 && "${out}" == *"Not in git project base directory"* ]] \
		|| fBad "n8git_backup-and-publish took a -v inside --message for a version request: rc=${rc} ${out@Q}"
	rc=0; out="$(fPublish -m "document the -h flag")" || rc=$?
	[[ "${rc}" != 0 && "${out}" == *"Not in git project base directory"* ]] \
		|| fBad "n8git_backup-and-publish took a -h inside -m for a help request: rc=${rc} ${out@Q}"
	rc=0; out="$(fPublish --message x -v)" || rc=$?
	[[ "${rc}" == 0 && "${out}" == *"Copyright"* ]] || fBad "n8git_backup-and-publish no longer answers a real -v: rc=${rc} ${out@Q}"
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))

fTest desdr 2026110215202335-publish-rar-only-for-backup
##	The publish script wanted rar with the backup off, so a box without rar
##	could not publish at all. A stub `which` hides rar, since the script looks
##	for it that way. Run from a directory that is not a repo, so the run stops
##	at the refusal that comes right after the dependency checks.
nBadBefore="${nBad}"
(
	pdir="${tmpDir}/publish-norar"; mkdir -p "${pdir}/bin" "${pdir}/work"
	realWhich="$(command -v which)"
	# shellcheck disable=SC2016  ## the $1 and $@ are for the stub
	printf '#!/bin/sh\n[ "$1" = rar ] && exit 1\nexec %q "$@"\n' "${realWhich}" > "${pdir}/bin/which"; chmod 755 "${pdir}/bin/which"
	fPublish(){ (cd "${pdir}/work" && GIT_BACKUP_AND_PUBLISH_NOBACKUP="$1" PATH="${pdir}/bin:${PATH}" bash "${repoDir}/cicd/utility/n8git_backup-and-publish" --quiet 2>&1) ;}
	rc=0; out="$(fPublish 1)" || rc=$?
	[[ "${rc}" != 0 && "${out}" == *"Not in git project base directory"* ]] \
		|| fBad "n8git_backup-and-publish wants rar with the backup off: rc=${rc} ${out@Q}"
	rc=0; out="$(fPublish 0)" || rc=$?
	[[ "${rc}" != 0 && "${out}" == *"Not found in path: rar"* ]] \
		|| fBad "n8git_backup-and-publish no longer wants rar with the backup on: rc=${rc} ${out@Q}"
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))

fTest depgq 20260920b-18-publish-keeps-quotes-in-message
##	20260920b item 18: fParseArgs ran every argument through two quote
##	substitutions, so `--message "it's done"` committed `it's done` with a prime.
##	The function is cut out of the script and run alone, since the message only
##	shows at a real commit. dcnmr checks the same through a scratch commit.
nBadBefore="${nBad}"
(
	pubFn="$(sed -n '/^fParseArgs(){$/,/^:;}/p' "${repoDir}/cicd/utility/n8git_backup-and-publish")"
	[[ "${pubFn}" == *$'\n:;}'* ]] || fBad "n8git_backup-and-publish: fParseArgs not found to cut out"
	## Read by the eval'd function, which shellcheck can't see.
	# shellcheck disable=SC2329
	fThrowError(){ echo "fThrowError: $*" >&2; exit 9 ;}
	eval "${pubFn}"
	# shellcheck disable=SC2034
	declare -i parseArgs_maxPositionalArgCount=0 doQuietly=0 doPromptToContinue=1
	commitMessage=""
	fMsg(){ commitMessage=""; fParseArgs "$@"; printf '%s' "${commitMessage}" ;}
	for want in "it's done" "it's \"done\"" "a \`b\` \$c \\d" "'quoted' and ' alone" "pass -v through"; do
		[[ "$(fMsg --message "${want}")" == "${want}" ]] || fBad "n8git_backup-and-publish changed --message ${want@Q}"
		[[ "$(fMsg -m "${want}")" == "${want}" ]] || fBad "n8git_backup-and-publish changed -m ${want@Q}"
		[[ "$(fMsg --msg="${want}")" == "${want}" ]] || fBad "n8git_backup-and-publish changed --msg=${want@Q}"
		[[ "$(fMsg -q --message "${want}")" == "${want}" ]] || fBad "n8git_backup-and-publish changed --message ${want@Q} after -q"
	done
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))

fTest dd51n 20260901b-18-on-path-trailing-slash
##	20260901b item 18: the "not on your PATH" note compared strings against
##	`:dir:`, so a PATH element written with a trailing slash was not seen. Both
##	installers have the helper; install-dev.bash's reads the PATH as it was
##	before the script put its tool dirs in front.
for inst in install.bash install-dev.bash; do
	eval "$(sed -n '/^fOnPath()/,/^}/p' "${repoDir}/${inst}")"
	nBadBefore="${nBad}"
	(
		# shellcheck disable=SC2030,SC2034  ## the subshell keeps this PATH to itself; orig_path is install-dev.bash's
		PATH="/usr/bin:${tmpDir}/pbin/:/bin" orig_path="/usr/bin:${tmpDir}/pbin/:/bin"
		fOnPath "${tmpDir}/pbin"  || fBad "${inst}: a PATH element with a trailing slash was not seen"
		fOnPath "${tmpDir}/pbin/" || fBad "${inst}: a directory asked for with a trailing slash was not seen"
		fOnPath "${tmpDir}/pbi"   && fBad "${inst}: a PATH prefix was taken for the directory"
		fOnPath "${tmpDir}/pbin/x" && fBad "${inst}: a deeper directory was taken for a PATH element"
		exit $((nBad - nBadBefore))
	) || nBad=$((nBad + 1))
done

fTest dc3b6 20260901b-17-sign-release-refusals
##	20260901b item 17: sign-release.bash wrote the signature first and checked
##	the key after, so a run with the wrong key failed and left a .sig behind
##	that looked finished; and nothing checked the sums file's name against the
##	version, or its entries against the files. A throwaway key stands in for
##	the wrong one, and every refusal must leave no .sig.
if fHave openssl; then
	sver="$(sed -n '/^version *= *"/{ s/^version *= *"\(.*\)".*/\1/p; q; }' "${repoDir}/source/rust/Cargo.toml")"
	openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "${tmpDir}/wrong.pem" 2>/dev/null
	fSignRun(){   ## fSignRun DIR: run the signer on DIR with the throwaway key; stderr in signOut
		signOut="$(bash "${repoDir}/cicd/utility/sign-release.bash" --key "${tmpDir}/wrong.pem" --dir "$1" --no-tag-check 2>&1 || true)"
	}
	## The signer asks the binary this box can run for its version
	## (2026110613470321), so the stand-in is named for this box and prints an
	## undated release line, which it also holds as bytes.
	case "$(uname -s)-$(uname -m)" in
		Darwin-*)                        signBin="shcl-${sver}-macos-universal" ;;
		Linux-aarch64|Linux-arm64)       signBin="shcl-${sver}-linux-arm64" ;;
		FreeBSD-amd64|FreeBSD-x86_64)    signBin="shcl-${sver}-freebsd-x86_64" ;;
		*)                               signBin="shcl-${sver}-linux-x86_64" ;;
	esac
	fSignStub(){ printf '#!/bin/sh\necho %s\necho Copyright\n' "'$2'" > "$1"; chmod +x "$1" ;}   ## fSignStub FILE VERSIONLINE
	## Right name, right sums, wrong key: refused on the key, nothing written.
	mkdir -p "${tmpDir}/sign1"; fSignStub "${tmpDir}/sign1/${signBin}" "shcl v${sver} build abcde"
	(cd "${tmpDir}/sign1" && sha256sum "${signBin}" > "shcl-${sver}-sha256sums.txt")
	fSignRun "${tmpDir}/sign1"
	[[ "${signOut}" == *"not this key"* ]] || fBad "sign-release.bash did not refuse the wrong key: ${signOut@Q}"
	[[ ! -e "${tmpDir}/sign1/shcl-${sver}-sha256sums.txt.sig" ]] || fBad "sign-release.bash left a .sig behind after refusing the key"
	## Stale sums: an entry that no longer matches its file.
	mkdir -p "${tmpDir}/sign2"; cp "${tmpDir}/sign1/"* "${tmpDir}/sign2/"; printf 'rebuilt\n' > "${tmpDir}/sign2/${signBin}"
	fSignRun "${tmpDir}/sign2"
	[[ "${signOut}" == *"does not match the files"* ]] || fBad "sign-release.bash signed a stale sums file: ${signOut@Q}"
	[[ ! -e "${tmpDir}/sign2/shcl-${sver}-sha256sums.txt.sig" ]] || fBad "sign-release.bash left a .sig behind after a stale sums file"
	## A sums file from another version.
	mkdir -p "${tmpDir}/sign3"; printf 'bin\n' > "${tmpDir}/sign3/shcl-0.0.1-linux-x86_64"
	(cd "${tmpDir}/sign3" && sha256sum "shcl-0.0.1-linux-x86_64" > "shcl-0.0.1-sha256sums.txt")
	fSignRun "${tmpDir}/sign3"
	[[ "${signOut}" == *"is not the sums file for ${sver}"* ]] || fBad "sign-release.bash signed a sums file for another version: ${signOut@Q}"
	[[ ! -e "${tmpDir}/sign3/shcl-0.0.1-sha256sums.txt.sig" ]] || fBad "sign-release.bash left a .sig behind after a misnamed sums file"
	## 20260909 item 26: each key copy was checked only if it could be read, so
	## a tree with none of them signed at rc 0. The script is copied into a tree
	## holding only the version, and the key is then the right one by default.
	mkdir -p "${tmpDir}/signtree/cicd/utility" "${tmpDir}/signtree/source/rust" "${tmpDir}/sign4"
	cp "${repoDir}/cicd/utility/sign-release.bash" "${tmpDir}/signtree/cicd/utility/"
	cp "${repoDir}/source/rust/Cargo.toml" "${tmpDir}/signtree/source/rust/"
	cp "${tmpDir}/sign1/"* "${tmpDir}/sign4/"
	signOut="$(bash "${tmpDir}/signtree/cicd/utility/sign-release.bash" --key "${tmpDir}/wrong.pem" --dir "${tmpDir}/sign4" --no-tag-check 2>&1 || true)"
	[[ "${signOut}" == *"cannot read shcl-signing.pub"* ]] || fBad "sign-release.bash signed with no key copy to check against: ${signOut@Q}"
	[[ ! -e "${tmpDir}/sign4/shcl-${sver}-sha256sums.txt.sig" ]] || fBad "sign-release.bash left a .sig behind with no key copy to check against"
	fTest dd5hb 20260829-34-sign-release-tag-check
	##	20260829 item 34: nothing held the tag against the crate version, so a
	##	mistyped tag signed assets no download URL names. The same tree as a
	##	repository: untagged and wrongly tagged are refused on the tag, and the
	##	right tag beside the Go module's gets past it to the key copies.
	git -C "${tmpDir}/signtree" init -q -b main
	git -C "${tmpDir}/signtree" add -A
	git -C "${tmpDir}/signtree" -c user.name=t -c user.email=t@t commit -q -m t
	fSignTag(){   ## fSignTag: run the signer in that tree with the tag check on; stderr in signOut
		signOut="$(bash "${tmpDir}/signtree/cicd/utility/sign-release.bash" --key "${tmpDir}/wrong.pem" --dir "${tmpDir}/sign4" 2>&1 || true)"
	}
	fSignTag
	[[ "${signOut}" == *"HEAD is not tagged v${sver} "* ]] || fBad "sign-release.bash signed off an untagged HEAD: ${signOut@Q}"
	git -C "${tmpDir}/signtree" tag "v${sver}.1"
	fSignTag
	[[ "${signOut}" == *"HEAD is not tagged v${sver} "* ]] || fBad "sign-release.bash took v${sver}.1 for v${sver}: ${signOut@Q}"
	git -C "${tmpDir}/signtree" tag "source/go/v${sver}"; git -C "${tmpDir}/signtree" tag "v${sver}"
	fSignTag
	[[ "${signOut}" == *"cannot read shcl-signing.pub"* ]] || fBad "sign-release.bash refused HEAD at its v${sver} tag: ${signOut@Q}"
	[[ ! -e "${tmpDir}/sign4/shcl-${sver}-sha256sums.txt.sig" ]] || fBad "sign-release.bash left a .sig behind after a tag refusal"
	fTest dd51p 20260829-24-sign-release-without-xxd
	##	20260829 item 24: the modulus check piped through xxd, and a box
	##	without it ended the run with nothing said. Every key copy in this tree
	##	holds the throwaway key, so the run gets past them to the signature, on
	##	a PATH with every tool here but xxd. The modulus is written without
	##	the script's own round trip, and a wrong one still has to be refused.
	skey="${tmpDir}/signkey"
	mkdir -p "${skey}/cicd/utility" "${skey}/source/rust" "${tmpDir}/sign5" "${tmpDir}/noxxd"
	cp "${repoDir}/cicd/utility/sign-release.bash" "${skey}/cicd/utility/"
	cp "${repoDir}/source/rust/Cargo.toml" "${skey}/source/rust/"
	cp "${tmpDir}/sign1/"* "${tmpDir}/sign5/"
	openssl pkey -in "${tmpDir}/wrong.pem" -pubout -out "${skey}/shcl-signing.pub" 2>/dev/null
	printf "readonly SIGNING_KEY='%s'\n" "$(cat "${skey}/shcl-signing.pub")" > "${skey}/install.bash"
	smod="$(openssl rsa -pubin -in "${skey}/shcl-signing.pub" -modulus -noout 2>/dev/null | sed 's/^Modulus=//' || true)"
	smod="$(python3 -c 'import base64, sys; print(base64.b64encode(bytes.fromhex(sys.argv[1])).decode())' "${smod}" || true)"
	for f in /usr/bin/* /bin/*; do
		if [[ -x "${f}" && "${f##*/}" != xxd ]]; then ln -sf "${f}" "${tmpDir}/noxxd/" 2>/dev/null || true; fi
	done
	fSignNoXxd(){ signOut="$(PATH="${tmpDir}/noxxd" "${BASH}" "${skey}/cicd/utility/sign-release.bash" --key "${tmpDir}/wrong.pem" --dir "${tmpDir}/sign5" --no-tag-check 2>&1 || true)" ;}
	# shellcheck disable=SC2016  ## install.ps1's own variable name
	printf '$signingModulus = '"'%s'"'\n' "${smod}" > "${skey}/install.ps1"
	fSignNoXxd
	[[ "${signOut}" == *"signed  shcl-${sver}-sha256sums.txt"* && -e "${tmpDir}/sign5/shcl-${sver}-sha256sums.txt.sig" ]] \
		|| fBad "sign-release.bash did not sign with xxd off the PATH: ${signOut@Q}"
	# shellcheck disable=SC2016  ## install.ps1's own variable name
	printf '$signingModulus = '"'%s'"'\n' "x${smod}" > "${skey}/install.ps1"
	fSignNoXxd
	[[ "${signOut}" == *"install.ps1 has a different key"* ]] || fBad "sign-release.bash with xxd off the PATH did not refuse a wrong modulus: ${signOut@Q}"
	fTest deyk6 2026110607341200-sign-release-real-installers
	##	2026110607341200: install.ps1's modulus moved into an indented block,
	##	and the signer's pattern wanted it at the line start, so the 3.0.0-beta1
	##	cut was refused with the right key. dd51p writes its own one-line
	##	installers, so it never saw the real layout. Here the real installers
	##	and key file get the throwaway key in place of the real one, as written,
	##	and the run has to sign.
	sreal="${tmpDir}/signreal"
	mkdir -p "${sreal}/cicd/utility" "${sreal}/source/rust" "${tmpDir}/sign6"
	cp "${repoDir}/cicd/utility/sign-release.bash" "${sreal}/cicd/utility/"
	cp "${repoDir}/source/rust/Cargo.toml" "${sreal}/source/rust/"
	cp "${tmpDir}/sign1/"* "${tmpDir}/sign6/"
	cp "${skey}/shcl-signing.pub" "${sreal}/shcl-signing.pub"
	rmod="$(openssl rsa -pubin -in "${repoDir}/shcl-signing.pub" -modulus -noout 2>/dev/null | sed 's/^Modulus=//' || true)"
	rmod="$(python3 -c 'import base64, sys; print(base64.b64encode(bytes.fromhex(sys.argv[1])).decode())' "${rmod}" || true)"
	## Swap each body once, or the copy no longer holds the real layout and the run proves nothing.
	if python3 - "${repoDir}" "${sreal}" "${rmod}" "${smod}" <<-'EOF'
		import sys
		repo, out, rmod, smod = sys.argv[1:]
		def body(p):
		    lines = open(p).read().split('\n')
		    return '\n'.join(l for l in lines if l and not l.startswith('-----'))
		swaps = {'install.bash': (body(repo + '/shcl-signing.pub'), body(out + '/shcl-signing.pub')), 'install.ps1': (rmod, smod)}
		for name, (old, new) in swaps.items():
		    text = open(repo + '/' + name).read()
		    if not old or text.count(old) != 1:
		        sys.exit(name + ': the real key is not there exactly once')
		    open(out + '/' + name, 'w').write(text.replace(old, new))
		EOF
	then
		signOut="$(bash "${sreal}/cicd/utility/sign-release.bash" --key "${tmpDir}/wrong.pem" --dir "${tmpDir}/sign6" --no-tag-check 2>&1 || true)"
		[[ "${signOut}" == *"signed  shcl-${sver}-sha256sums.txt"* && -e "${tmpDir}/sign6/shcl-${sver}-sha256sums.txt.sig" ]] \
			|| fBad "sign-release.bash did not sign with the key in the real installers' layout: ${signOut@Q}"
	else
		fBad "could not put the throwaway key into copies of the real installers"
	fi
	fTest dez7n 2026110613470319-sign-release-unreadable-key
	##	2026110613470319: the fingerprint pipe ended in sha256sum, which hashes
	##	empty input too, so a key openssl could not read had the same print as
	##	every copy it was checked against. An openssl that fails every DER
	##	read stands in for that, in dd51p's tree, where the key copies agree.
	# shellcheck disable=SC2016  ## install.ps1's own variable name
	printf '$signingModulus = '"'%s'"'\n' "${smod}" > "${skey}/install.ps1"
	mkdir -p "${tmpDir}/nodersl" "${tmpDir}/sign7"; cp "${tmpDir}/sign1/"* "${tmpDir}/sign7/"
	# shellcheck disable=SC2016  ## the stand-in's own $@ and $a
	printf '#!/bin/sh\nfor a in "$@"; do [ "$a" = DER ] && exit 1; done\nexec %s "$@"\n' "'$(command -v openssl)'" > "${tmpDir}/nodersl/openssl"
	chmod +x "${tmpDir}/nodersl/openssl"
	signOut="$(PATH="${tmpDir}/nodersl:${tmpDir}/noxxd" "${BASH}" "${skey}/cicd/utility/sign-release.bash" --key "${tmpDir}/wrong.pem" --dir "${tmpDir}/sign7" --no-tag-check 2>&1 || true)"
	[[ "${signOut}" == *"cannot fingerprint the signing key"* ]] || fBad "sign-release.bash took a key it could not fingerprint: ${signOut@Q}"
	[[ ! -e "${tmpDir}/sign7/shcl-${sver}-sha256sums.txt.sig" ]] || fBad "sign-release.bash signed with a key it could not fingerprint"
	fTest dez7p 2026110613470321-sign-release-refuses-a-dated-build
	##	2026110613470321: the signer checked the sums against the files and
	##	signed, and every pipeline run writes that dir. A dated build, and a
	##	binary of another version beside a right one, are refused with no .sig;
	##	an undated build of the version signs. dd51p's tree, as above.
	fSignDir(){ signOut="$(bash "${skey}/cicd/utility/sign-release.bash" --key "${tmpDir}/wrong.pem" --dir "$1" --no-tag-check 2>&1 || true)" ;}
	mkdir -p "${tmpDir}/sign8"; fSignStub "${tmpDir}/sign8/${signBin}" "shcl v${sver} build abcde (2026-11-06)"
	(cd "${tmpDir}/sign8" && sha256sum "${signBin}" > "shcl-${sver}-sha256sums.txt")
	fSignDir "${tmpDir}/sign8"
	[[ "${signOut}" == *"is not a ${sver} release build"* ]] || fBad "sign-release.bash signed a dated build: ${signOut@Q}"
	[[ ! -e "${tmpDir}/sign8/shcl-${sver}-sha256sums.txt.sig" ]] || fBad "sign-release.bash left a .sig behind for a dated build"
	mkdir -p "${tmpDir}/sign9"; cp "${tmpDir}/sign1/${signBin}" "${tmpDir}/sign9/"
	fSignStub "${tmpDir}/sign9/shcl-${sver}-windows-x86_64.exe" "shcl v0.0.1 build abcde"
	printf 'setup\n' > "${tmpDir}/sign9/shcl-${sver}-windows-x86_64-setup.exe"
	(cd "${tmpDir}/sign9" && sha256sum -- * > "${tmpDir}/sign9.sums" && mv "${tmpDir}/sign9.sums" "shcl-${sver}-sha256sums.txt")
	fSignDir "${tmpDir}/sign9"
	[[ "${signOut}" == *"shcl-${sver}-windows-x86_64.exe is not the same build"* ]] || fBad "sign-release.bash signed beside a binary of another version: ${signOut@Q}"
	[[ ! -e "${tmpDir}/sign9/shcl-${sver}-sha256sums.txt.sig" ]] || fBad "sign-release.bash left a .sig behind for a binary of another version"
	fSignStub "${tmpDir}/sign9/shcl-${sver}-windows-x86_64.exe" "shcl v${sver} build abcde"
	(cd "${tmpDir}/sign9" && sha256sum -- shcl-*[!t] > "${tmpDir}/sign9.sums" && mv "${tmpDir}/sign9.sums" "shcl-${sver}-sha256sums.txt")
	fSignDir "${tmpDir}/sign9"
	[[ "${signOut}" == *"signed  shcl-${sver}-sha256sums.txt"* && -e "${tmpDir}/sign9/shcl-${sver}-sha256sums.txt.sig" ]] \
		|| fBad "sign-release.bash refused an undated build of ${sver}: ${signOut@Q}"
	fTest dd5gv 20260725-37-installers-check-the-signature
	##	20260725 item 37: nothing in the sums file is trusted until its signature
	##	checks out against the key the installer has. Each installer's check,
	##	lifted by text and given the throwaway key: the file it signed passes, and
	##	the same file with one byte changed is refused.
	mkdir -p "${tmpDir}/sigchk"
	printf 'abc  shcl-9.9.9-linux-x86_64\n' > "${tmpDir}/sigchk/sums"
	openssl dgst -sha256 -sign "${tmpDir}/wrong.pem" -out "${tmpDir}/sigchk/sums.sig" "${tmpDir}/sigchk/sums"
	printf 'abd  shcl-9.9.9-linux-x86_64\n' > "${tmpDir}/sigchk/forged"
	# shellcheck disable=SC2016  ## install.bash's own text, matched literally
	sigCode="$(sed -n '/^fDie() /p;/^printf .%s\\n. "\${SIGNING_KEY}" > /,/refusing to install"$/p' "${repoDir}/install.bash")"
	fSigBash(){   ## fSigBash SUMS: the lifted check on SUMS against the throwaway signature
		cp "$1" "${tmpDir}/sigchk/sums.in"
		# shellcheck disable=SC2034  ## the lifted step's own globals
		( SIGNING_KEY="$(openssl pkey -in "${tmpDir}/wrong.pem" -pubout)" tmp="${tmpDir}/sigchk/run"; mkdir -p "${tmp}"
			cp "${tmpDir}/sigchk/sums.in" "${tmp}/sums"; cp "${tmpDir}/sigchk/sums.sig" "${tmp}/sums.sig"
			eval "${sigCode}"; echo "verified" ) 2>&1 || true
	}
	if [[ "$(grep -c . <<<"${sigCode}")" != 4 ]]; then
		fBad "install.bash's signature check is not the lines this row lifts: ${sigCode@Q}"
	else
		out="$(fSigBash "${tmpDir}/sigchk/sums")"
		[[ "${out}" == "verified" ]] || fBad "install.bash refused a sums file its key signed: ${out@Q}"
		out="$(fSigBash "${tmpDir}/sigchk/forged")"
		[[ "${out}" == *"signature check failed on sha256sums - refusing to install"* && "${out}" != *verified* ]] \
			|| fBad "install.bash took a sums file its signature does not cover: ${out@Q}"
	fi
	if fHave pwsh; then
		#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
		{
			echo "\$signingModulus = '${smod}'"
			echo "\$signingExponent = 'AQAB'"
			sed -n '/^\tfunction Test-ReleaseSignature/,/^\t}/p' "${repoDir}/install.ps1"
			echo "Write-Output ('good=' + (Test-ReleaseSignature -Path '${tmpDir}/sigchk/sums' -SignaturePath '${tmpDir}/sigchk/sums.sig'))"
			echo "Write-Output ('forged=' + (Test-ReleaseSignature -Path '${tmpDir}/sigchk/forged' -SignaturePath '${tmpDir}/sigchk/sums.sig'))"
		} > "${tmpDir}/sigchk/check.ps1"
		out="$(pwsh -NoProfile -File "${tmpDir}/sigchk/check.ps1" 2>&1 || true)"
		[[ "${out}" == *"good=True"* ]]    || fBad "install.ps1 refused a sums file its key signed: ${out@Q}"
		[[ "${out}" == *"forged=False"* ]] || fBad "install.ps1 took a sums file its signature does not cover: ${out@Q}"
	fi
else
	echo "shell-regress: openssl not installed - signing rows skipped"
	fTestSkipBlock
fi

fTest ddj7s 2026100411093274-release-table-from-names
##	2026100411093274: the downloads table for a release's notes. OS rows in a
##	fixed order, arch columns, an empty cell where nothing was built, one
##	universal macOS build in both columns, and anything else under the table.
rtUrl="https://github.com/yottacore/shcl/releases/download/v3.0.0-beta1"
rtOut="$(printf '%s\n' shcl-3.0.0-beta1-windows-x86_64-setup.exe shcl-3.0.0-beta1-linux-x86_64.rpm \
	shcl-3.0.0-beta1-linux-x86_64 shcl-3.0.0-beta1-linux-x86_64.deb shcl-3.0.0-beta1-windows-x86_64.exe \
	shcl-3.0.0-beta1-freebsd-x86_64 shcl-3.0.0-beta1-macos-universal shcl-3.0.0-beta1-linux-arm64 \
	shcl-3.0.0-beta1-sha256sums.txt shcl-3.0.0-beta1-sha256sums.txt.sig shcl-3.0.0-beta1-plan9-x86_64 '' \
	| bash "${repoDir}/cicd/utility/release-table.bash" v3.0.0-beta1 --names - 2>&1 || true)"
rtWant="$(cat <<EOF
| OS      | x86_64                                                                     | arm64
| :---    | :---                                                                       | :---
| Linux   | [binary][linux-x86_64], [.deb][linux-x86_64.deb], [.rpm][linux-x86_64.rpm] | [binary][linux-arm64]
| Windows | [binary][windows-x86_64.exe], [installer][windows-x86_64-setup.exe]        |
| macOS   | [binary][macos-universal]                                                  | [binary][macos-universal]
| FreeBSD | [binary][freebsd-x86_64]                                                   |

Other files: [shcl-3.0.0-beta1-sha256sums.txt], [shcl-3.0.0-beta1-sha256sums.txt.sig], [shcl-3.0.0-beta1-plan9-x86_64]

[windows-x86_64-setup.exe]: ${rtUrl}/shcl-3.0.0-beta1-windows-x86_64-setup.exe
[linux-x86_64.rpm]: ${rtUrl}/shcl-3.0.0-beta1-linux-x86_64.rpm
[linux-x86_64]: ${rtUrl}/shcl-3.0.0-beta1-linux-x86_64
[linux-x86_64.deb]: ${rtUrl}/shcl-3.0.0-beta1-linux-x86_64.deb
[windows-x86_64.exe]: ${rtUrl}/shcl-3.0.0-beta1-windows-x86_64.exe
[freebsd-x86_64]: ${rtUrl}/shcl-3.0.0-beta1-freebsd-x86_64
[macos-universal]: ${rtUrl}/shcl-3.0.0-beta1-macos-universal
[linux-arm64]: ${rtUrl}/shcl-3.0.0-beta1-linux-arm64
[shcl-3.0.0-beta1-sha256sums.txt]: ${rtUrl}/shcl-3.0.0-beta1-sha256sums.txt
[shcl-3.0.0-beta1-sha256sums.txt.sig]: ${rtUrl}/shcl-3.0.0-beta1-sha256sums.txt.sig
[shcl-3.0.0-beta1-plan9-x86_64]: ${rtUrl}/shcl-3.0.0-beta1-plan9-x86_64
EOF
)"
[[ "${rtOut}" == "${rtWant}" ]] || fBad "release-table.bash table differs from the fixture: $(diff <(printf '%s\n' "${rtWant}") <(printf '%s\n' "${rtOut}") || true)"

fTest ddj7t 2026100411093274-release-table-upload-names
##	A local name with a character GitHub rewrites links to the name the upload
##	gets. Two names that upload as one, a list with no platform build, and a
##	missing tag are refused.
mkdir -p "${tmpDir}/rt1" "${tmpDir}/rt2"
: > "${tmpDir}/rt1/shcl-3.0.0+b1-linux-x86_64"; : > "${tmpDir}/rt1/shcl-3.0.0+b1-sha256sums.txt"
rtOut="$(bash "${repoDir}/cicd/utility/release-table.bash" 'v3.0.0+b1' --dir "${tmpDir}/rt1" 2>&1 || true)"
[[ "${rtOut}" == *"[linux-x86_64]: https://github.com/yottacore/shcl/releases/download/v3.0.0+b1/shcl-3.0.0.b1-linux-x86_64"* ]] \
	|| fBad "release-table.bash did not link a rewritten local name as uploaded: ${rtOut@Q}"
[[ "${rtOut}" == *"Other files: [shcl-3.0.0.b1-sha256sums.txt]"* ]] || fBad "release-table.bash left the sums file out: ${rtOut@Q}"
: > "${tmpDir}/rt2/shcl-3.0.0-linux-x86_64"; : > "${tmpDir}/rt2/shcl-3.0.0-linux-x86_64~"; : > "${tmpDir}/rt2/shcl-3.0.0-linux-x86_64+"
rtRc=0; rtOut="$(bash "${repoDir}/cicd/utility/release-table.bash" v3.0.0 --dir "${tmpDir}/rt2" 2>&1)" || rtRc=$?
[[ "${rtRc}" == "1" && "${rtOut}" == *"two assets upload as shcl-3.0.0-linux-x86_64."* ]] || fBad "release-table.bash took two names that upload as one (rc ${rtRc}): ${rtOut@Q}"
rtRc=0; rtOut="$(printf 'shcl-3.0.0-sha256sums.txt\n' | bash "${repoDir}/cicd/utility/release-table.bash" v3.0.0 --names - 2>&1)" || rtRc=$?
[[ "${rtRc}" == "1" && "${rtOut}" == *"no platform downloads"* ]] || fBad "release-table.bash wrote a table with no platform build (rc ${rtRc}): ${rtOut@Q}"
rtRc=0; rtOut="$(bash "${repoDir}/cicd/utility/release-table.bash" --names /dev/null 2>&1)" || rtRc=$?
[[ "${rtRc}" == "2" ]] || fBad "release-table.bash ran with no tag (rc ${rtRc}): ${rtOut@Q}"

fTest der1e 2026102416250100-release-notes-version-line
##	The notes open with the release build's version line and copyright line,
##	two lines in markdown. A dated build, another version or a lone version
##	line is not the release's.
mkdir -p "${tmpDir}/rtv"
printf '#!/bin/sh\nprintf "shcl v3.0.0 build dd2f6\\nCopyright X.\\n"\n' > "${tmpDir}/rtv/ok"
printf '#!/bin/sh\nprintf "shcl v3.0.0 build dd2f6 (2026-10-23)\\nCopyright X.\\n"\n' > "${tmpDir}/rtv/dated"
printf '#!/bin/sh\nprintf "shcl v2.9.9 build dd2f6\\nCopyright X.\\n"\n' > "${tmpDir}/rtv/other"
printf '#!/bin/sh\nprintf "shcl v3.0.0 build dd2f6\\n"\n' > "${tmpDir}/rtv/one"
chmod +x "${tmpDir}/rtv/ok" "${tmpDir}/rtv/dated" "${tmpDir}/rtv/other" "${tmpDir}/rtv/one"
rtOut="$(printf 'shcl-3.0.0-linux-x86_64\n' | bash "${repoDir}/cicd/utility/release-table.bash" v3.0.0 --names - --version-of "${tmpDir}/rtv/ok" 2>&1 || true)"
[[ "${rtOut}" == "shcl v3.0.0 build dd2f6\\"$'\n'"Copyright X."$'\n\n'"| OS "* ]] || fBad "release-table.bash --version-of did not open with the two lines: ${rtOut@Q}"
for bad in dated other one; do
	rtRc=0; rtOut="$(printf 'shcl-3.0.0-linux-x86_64\n' | bash "${repoDir}/cicd/utility/release-table.bash" v3.0.0 --names - --version-of "${tmpDir}/rtv/${bad}" 2>&1)" || rtRc=$?
	[[ "${rtRc}" == "1" && "${rtOut}" != *"| OS "* ]] || fBad "release-table.bash --version-of took the ${bad} build (rc ${rtRc}): ${rtOut@Q}"
done

fTest ddkcm 2026100313461652-release-table-stage6-names
##	Every binary stage 6 builds gets a cell, named the way stage 6 names it,
##	so a new target cannot drop to the "Other files" line unnoticed. macOS is
##	the universal binary, in both columns.
# shellcheck disable=SC2016  ## the inner shell's own variables
rtNames="$(CPU_CAP=1 bash -c 'set +u; source "$1"
	printf "shcl-3.0.0-%s\n" "${RELEASE_NATIVE_OSARCH}"
	for t in "${CROSS_TARGETS[@]}"; do
		rest="${t#*|}"; osarch="${rest%%|*}"; rest="${rest#*|}"; art="${rest%%|*}"
		ext=""; [[ "${art}" == *.exe ]] && ext=".exe"
		printf "shcl-3.0.0-%s%s\n" "${osarch}" "${ext}"
	done' _ "${repoDir}/cicd/config.bash")"
rtOut="$(bash "${repoDir}/cicd/utility/release-table.bash" v3.0.0 --names - <<<"${rtNames}" 2>&1 || true)"
[[ "$(grep -c . <<<"${rtNames}")" -ge 6 ]] || fBad "stage 6 lists fewer targets than it did: ${rtNames@Q}"
[[ "${rtOut}" != *"Other files"* ]] || fBad "release-table.bash left a stage 6 binary out of the table: ${rtOut@Q}"
macRow="$(grep -F '| macOS ' <<<"${rtOut}" || true)"
[[ "${macRow}" == "| macOS "*"| [binary][macos-universal] "*"| [binary][macos-universal]" ]] \
	|| fBad "release-table.bash has no macOS row with the universal binary in both columns: ${rtOut@Q}"

fTest ddmcy 2026100708240546-macos-build-names-the-sdk
##	2026100708240546: with no xcrun, rustc warned once per half that it found
##	no Apple SDK. The macOS command now hands it zig's darwin stubs through
##	SDKROOT, leaves it empty where xcrun exists, and keeps one already set.
##	cargo is a stub here that prints the SDKROOT it was given.
mkdir -p "${tmpDir}/macsdk/bin" "${tmpDir}/macsdk/xc"
cat > "${tmpDir}/macsdk/bin/zig" <<'EOF'
#!/bin/sh
echo '.{'
echo '    .lib_dir = "/zz/lib",'
EOF
printf '#!/bin/sh\nexit 0\n' > "${tmpDir}/macsdk/xc/xcrun"
chmod +x "${tmpDir}/macsdk/bin/zig" "${tmpDir}/macsdk/xc/xcrun"
# shellcheck disable=SC2016  ## the inner shell's own variables
macSdkRun='set +u; source "$1"; cargo(){ printf "[%s]" "${SDKROOT:-}"; }
	for t in "${CROSS_TARGETS[@]}"; do [[ "${t}" == *"|macos-universal|"* ]] || continue; eval "${t#*|*|*|}"; done'
macSdkOut="$(env -u SDKROOT PATH="${tmpDir}/macsdk/bin" CPU_CAP=1 "${BASH}" -c "${macSdkRun}" _ "${repoDir}/cicd/config.bash" 2>&1 || true)"
[[ "${macSdkOut}" == "[/zz/lib/libc/darwin]" ]] || fBad "the macOS build did not name zig's darwin stubs as SDKROOT with no xcrun: ${macSdkOut@Q}"
macSdkOut="$(env -u SDKROOT PATH="${tmpDir}/macsdk/bin:${tmpDir}/macsdk/xc" CPU_CAP=1 "${BASH}" -c "${macSdkRun}" _ "${repoDir}/cicd/config.bash" 2>&1 || true)"
[[ "${macSdkOut}" == "[]" ]] || fBad "the macOS build set SDKROOT where xcrun exists: ${macSdkOut@Q}"
macSdkOut="$(SDKROOT=/my/sdk PATH="${tmpDir}/macsdk/bin" CPU_CAP=1 "${BASH}" -c "${macSdkRun}" _ "${repoDir}/cicd/config.bash" 2>&1 || true)"
[[ "${macSdkOut}" == "[/my/sdk]" ]] || fBad "the macOS build dropped an SDKROOT already set: ${macSdkOut@Q}"

fTest dc3ba 20260901b-20-flame-report-partial-graphs
##	20260901b item 20: flame-report.py took any file with a sample count and one
##	frame for a whole flamegraph, so a profile cut off mid-write reported a
##	fraction of itself at exit 0 and recorded the marker; a row height other
##	than the constant it assumed double-counted; a non-UTF-8 file was a
##	traceback. Three frames are a whole graph; a graph missing the frame
##	between a leaf and the root, one cut off before its closing tag, and
##	random bytes must each skip at 2.
fFlame(){   ## fFlame FILE STEP FRAMES...: a flamegraph of 100 samples with rows STEP apart
	local file="$1" step="$2"; shift 2
	{
		printf '<svg total_samples="100">\n'
		printf '<title>all (100 samples, 100%%)</title><rect x="0" y="%s" fg:x="0" fg:w="100"/>\n' "$((step * 3))"
		for fr in "$@"; do
			IFS='|' read -r fname fx fy fw <<<"${fr}"
			printf '<title>%s (%s samples)</title><rect x="0" y="%s" fg:x="%s" fg:w="%s"/>\n' "${fname}" "${fw}" "$((step * fy))" "${fx}" "${fw}"
		done
		printf '</svg>\n'
	} > "${file}"
}
mkdir -p "${tmpDir}/flame"
fFlame "${tmpDir}/flame/flame_20260101-000000_whole.svg" 16 'shcl::Parser::parse|0|2|60' 'shcl::Document::to_canonical|60|2|40' 'shcl::scan_path|0|1|10'
fFlame "${tmpDir}/flame/flame_20260101-000000_tall.svg"  24 'shcl::Parser::parse|0|2|60' 'shcl::Document::to_canonical|60|2|40' 'shcl::scan_path|0|1|10'
fFlame "${tmpDir}/flame/flame_20260101-000000_gap.svg"   16 'shcl::Document::to_canonical|60|2|40' 'shcl::scan_path|0|1|10'
head -c 200 "${tmpDir}/flame/flame_20260101-000000_whole.svg" > "${tmpDir}/flame/flame_20260101-000000_cut.svg"
head -c 1000 /dev/urandom > "${tmpDir}/flame/flame_20260101-000000_junk.svg"
fFlameRun(){ flameRc=0; flameOut="$(python3 "${repoDir}/cicd/utility/flame-report.py" --file "$1" 2>&1)" || flameRc=$?; }
fFlameRun "${tmpDir}/flame/flame_20260101-000000_whole.svg"
[[ "${flameRc}" == 0 && "${flameOut}" == *"parse (tokenize/merge/diags) .:  60.0%"* ]] || fBad "flame-report.py misread a whole graph (rc ${flameRc}): ${flameOut@Q}"
fFlameRun "${tmpDir}/flame/flame_20260101-000000_tall.svg"
[[ "${flameRc}" == 0 && "${flameOut}" == *"parse (tokenize/merge/diags) .:  60.0%"* && "${flameOut}" == *"other ........................:   0.0%"* ]] || fBad "flame-report.py misread a graph with a different row height (rc ${flameRc}): ${flameOut@Q}"
for bad in gap cut junk; do
	fFlameRun "${tmpDir}/flame/flame_20260101-000000_${bad}.svg"
	[[ "${flameRc}" == 2 ]] || fBad "flame-report.py accepted a ${bad} graph (rc ${flameRc}): ${flameOut@Q}"
	[[ "${flameOut}" != *Traceback* ]] || fBad "flame-report.py tracebacked on a ${bad} graph"
done
fTest dc47s 20260901b-43-flame-report-dropped-samples
##	20260901b item 43: the sampler drops a sample whose leaf is inside libc
##	rather than truncating it, so a third to half the profiled time never
##	reaches the graph and every percentage in the report is a share of what
##	survived. The profiler writes the two counts beside the SVG; the report has
##	to say them, and has to stay quiet where an older graph has no such file.
printf '640 1600\n' > "${tmpDir}/flame/flame_20260101-000000_whole.svg.samples"
fFlameRun "${tmpDir}/flame/flame_20260101-000000_whole.svg"
[[ "${flameOut}" == *"640 of about 1600 samples reached the graph (40%)"* ]] \
	|| fBad "flame-report.py does not say how much of the profile the graph is missing: ${flameOut@Q}"
rm -f "${tmpDir}/flame/flame_20260101-000000_whole.svg.samples"
fFlameRun "${tmpDir}/flame/flame_20260101-000000_whole.svg"
[[ "${flameOut}" != *"reached the graph"* ]] \
	|| fBad "flame-report.py invented a sample count for a graph that has none"
grep -q '{}.samples' "${repoDir}/source/rust/src/main.rs" \
	|| fBad "the profiler does not record how many samples reached the graph"
fTest dczss 20260922-1-flame-report-recursion
##	20260922 item 1: a name inside itself on one stack, a recursive call or one
##	helper inlined at two depths, was counted once per depth, so recursive
##	emit_node read twice the whole emit share. 60 samples of it, 40 nested.
fFlame "${tmpDir}/flame/flame_20260101-000000_nest.svg" 16 'shcl::Document::emit_node|0|2|60' 'shcl::Parser::parse|60|2|40' 'shcl::Document::emit_node|0|1|40' 'shcl::emit_cell|0|0|20'
fFlameRun "${tmpDir}/flame/flame_20260101-000000_nest.svg"
[[ "${flameRc}" == 0 && "${flameOut}" == *" 60.0%   60  shcl::Document::emit_node"* ]] \
	|| fBad "flame-report.py counted a recursive call more than once (rc ${flameRc}): ${flameOut@Q}"
fTest dcqgv c-runner-needs-reads-tsv
##	The C corpus runner counted a case with no reads.tsv as passing, where the
##	other three runners stop on it. One real case, minus that file.
if fHave cc; then
	mkdir -p "${tmpDir}/corpus-noreads"
	cp -r "${repoDir}/project/conformance/001-messy-cities" "${tmpDir}/corpus-noreads/"
	rm -f "${tmpDir}/corpus-noreads/001-messy-cities/reads.tsv"
	if cc -std=c11 -O2 -I"${repoDir}/source/c" "${repoDir}/source/c/tests/conformance.c" -o "${tmpDir}/cconf" -lm -lpthread; then
		"${tmpDir}/cconf" "${tmpDir}/corpus-noreads" >/dev/null 2>&1 && fBad "the C corpus runner passed a case with no reads.tsv"
		fTest dd5hc 20260920-idea4-c-runner-needs-input
		##	20260920 idea 4: a directory with no input.shcl was not a case at all,
		##	so it asserted nothing while looking present. One good case beside it,
		##	so the only thing wrong is the missing file.
		mkdir -p "${tmpDir}/corpus-noinput/002-b"
		cp -r "${repoDir}/project/conformance/001-messy-cities" "${tmpDir}/corpus-noinput/"
		printf 'query\ttype\texpected\tstatus\n' > "${tmpDir}/corpus-noinput/002-b/reads.tsv"
		noInput="$("${tmpDir}/cconf" "${tmpDir}/corpus-noinput" 2>&1 >/dev/null || true)"
		[[ "${noInput}" == *"002-b: missing input.shcl"* ]] || fBad "the C corpus runner skipped a case directory with no input.shcl"
	else
		fBad "the C corpus runner did not build"
	fi
else
	fTestSkipBlock
fi
fTest dcqgm 20260909-28-largedoc-empty-reference
##	20260909 item 28: largedoc.bash skipped its invariants when the reference
##	wrote nothing, and empty output agrees with empty output, so it said OK.
printf '#!/bin/sh\nexit 0\n' > "${tmpDir}/emptycli"; chmod +x "${tmpDir}/emptycli"
bash "${repoDir}/cicd/utility/largedoc.bash" --mib 1 "a|${tmpDir}/emptycli" "b|${tmpDir}/emptycli" >/dev/null 2>&1 \
	&& fBad "largedoc.bash passed a reference that wrote nothing"
fTest dcqgf 20260909-27-check-pins-fetch-forms
##	20260909 item 27: check-pins.bash saw only `curl -o /absolute/path`, so any
##	other fetch passed with no hash, and so did a commented-out check. Each
##	variant is a copy of the real workflow with one change; the unchanged copy
##	has to pass first, or the refusals prove nothing.
mkdir -p "${tmpDir}/pins/cicd/utility/include" "${tmpDir}/pins/.github/workflows"
cp "${repoDir}/cicd/utility/check-pins.bash" "${tmpDir}/pins/cicd/utility/"
cp "${repoDir}/cicd/utility/include/test-id.bash" "${tmpDir}/pins/cicd/utility/include/"
cp "${repoDir}/cicd/config.bash" "${tmpDir}/pins/cicd/"
cp -r "${repoDir}/cicd/container" "${tmpDir}/pins/cicd/"
pinsYml="${tmpDir}/pins/.github/workflows/ci.yml"
fPinsRun(){   ## fPinsRun SED-EXPR: run check-pins on ci.yml edited by SED-EXPR; 0 if it passed
	sed -E "$1" "${repoDir}/.github/workflows/ci.yml" > "${pinsYml}"
	bash "${tmpDir}/pins/cicd/utility/check-pins.bash" >/dev/null 2>&1
}
fPinsRun 's/^//' || fBad "check-pins.bash failed on an unchanged copy of ci.yml"
fTest dcqgg 20260830-43-check-pins-exact-names
##	20260830 item 43: pins matched by substring, so `build` found itself inside
##	other names and a version inside a longer one. And the cppcheck wheel was
##	written in three places with only two compared.
fPinsRun 's#staticcheck@2026\.1$#staticcheck@2026.10#' && fBad "check-pins.bash took 2026.10 for a pin of 2026.1"
fPinsRun 's# build==# pybuild==#' || true
pinsOut="$(bash "${tmpDir}/pins/cicd/utility/check-pins.bash" 2>&1 || true)"
[[ "${pinsOut}" == *"build is pinned at "*" and no line of ci.yml names build"* ]] \
	|| fBad "check-pins.bash took pybuild for the build pin: $(tail -n 3 <<<"${pinsOut}")"
fPinsRun 's#cppcheck==#cppcheck==9#' && fBad "check-pins.bash passed a cppcheck wheel off CPPCHECK_WHEEL"
fPinsRun 's#-o /tmp/shellcheck\.tar\.xz#-o shellcheck.tar.xz#' && fBad "check-pins.bash passed a relative curl -o"
fPinsRun 's#^([[:space:]]*)(echo "8c3be12b)#\1\# \2#' && fBad "check-pins.bash passed a commented-out sha256 check"
fPinsRun 's#^([[:space:]]*)(echo "8c3be12b.*)$#\1\2\n\1curl -fsSL https://example.com/x.tgz | tar xz#' && fBad "check-pins.bash passed curl piped to tar"
fPinsRun 's#^([[:space:]]*)(echo "8c3be12b.*)$#\1\2\n\1wget -O x.tgz https://example.com/x.tgz#' && fBad "check-pins.bash passed wget -O"
fPinsRun 's#^([[:space:]]*)(echo "8c3be12b.*)$#\1\2\n\1gh release download v1 -R a/b#' && fBad "check-pins.bash passed gh release download"
##	2026101514324712's sweep: a check that can't fail, and a second fetch to a
##	file after its check.
fPinsRun 's#^([[:space:]]*echo "8c3be12b.*sha256sum -c -)$#\1 || true#' && fBad "check-pins.bash passed a sha256 check in ci.yml that can't fail"
fPinsRun 's#^([[:space:]]*)(echo "8c3be12b.*)$#\1\2\n\1curl -fsSL -o /tmp/shellcheck.tar.xz https://example.com/x.tgz#' && fBad "check-pins.bash passed a second fetch in ci.yml to a file it had checked"
fTest dcv6p 20260918b-45-check-pins-install-families
##	20260918b item 45: the reverse check read its three install families in one
##	group under errexit, so with no pip or npm line the go and PowerShell ones
##	were never read and an unpinned `go install` passed. The run fails anyway
##	here, since the pip pins lose their line; the message is what is checked.
sed -E -e '/(pip|npm) install/d' -e 's#^([[:space:]]*)(go install honnef\.co.*)$#\1\2\n\1go install example.com/x/cmd/unpinnedtool@v1.0.0#' \
	"${repoDir}/.github/workflows/ci.yml" > "${pinsYml}"
pinsOut="$(bash "${tmpDir}/pins/cicd/utility/check-pins.bash" 2>&1 || true)"
[[ "${pinsOut}" == *"installs unpinnedtool at a pinned version"* ]] \
	|| fBad "check-pins.bash missed an unpinned go install once ci.yml had no pip line: $(tail -n 3 <<<"${pinsOut}")"
##	And a family whose line is there but written so its pattern reads no name
##	has gone blind; that is a failure too, not an empty list.
fPinsRun 's#pip install ruff==.*$#pip install -r requirements.txt#' || true
pinsOut="$(bash "${tmpDir}/pins/cicd/utility/check-pins.bash" 2>&1 || true)"
[[ "${pinsOut}" == *"has a pip install line and no pinned name was read"* ]] \
	|| fBad "check-pins.bash read no pip pins from a pip line and said nothing: $(tail -n 3 <<<"${pinsOut}")"
fTest ddwkm 2026101011200000-hosted-jobs-cover-the-gate
##	2026101011200000: the ubuntu gate split into parallel jobs, each leaving a
##	stage out. A job list that drops a stage everywhere, or a flag that drops
##	more than one, must fail the check, or a stage stops running hosted.
fPinsRun 's/args: --merge-gate --no-tests --no-release --no-remote$/args: --merge-gate --no-lint --no-remote/' && fBad "check-pins.bash passed hosted jobs that all leave lint out"
fPinsRun 's/--no-cross --no-remote --skip/--no-largedoc --no-remote --skip/' && fBad "check-pins.bash passed a hosted job run with --no-largedoc"
fPinsRun 's/args: --merge-gate --no-tests/args: --no-tests/' && fBad "check-pins.bash passed a hosted job run without --merge-gate"
fPinsRun 's#cicd/cicd\.bash#cicd/other.bash#' && fBad "check-pins.bash passed a workflow with no job running cicd.bash"
##	2026101514324719: the single job the split replaced, and a third job that
##	runs everything beside the 2 halves.
fPinsRun '/^[[:space:]]*- part: tests$/,/args:/d; s/args: --merge-gate --no-tests --no-release --no-remote$/args: --merge-gate --no-remote/' && fBad "check-pins.bash passed one hosted job running lint and tests together"
fPinsRun 's/^([[:space:]]*)(- part: tests)$/\1- part: all\n\1  args: --merge-gate --no-remote --skip=codeql-scan.bash\n\1\2/' && fBad "check-pins.bash passed a hosted job running lint and tests beside the 2 halves"
fTest dej8g 2026102813104371-hosted-jobs-run-the-merge-gate
##	2026102813104371: the hosted jobs run --merge-gate, not the shorter --gate.
##	The native release runs in one of them, and the leak check whose tool ci.yml
##	leaves out is skipped by name, and nothing else is.
fPinsRun 's/args: --merge-gate --no-lint/args: --gate --no-lint/' && fBad "check-pins.bash passed a hosted job run with --gate"
fPinsRun 's/--no-tests --no-cross --no-remote$/--no-tests --no-cross --no-release --no-remote/' && fBad "check-pins.bash passed hosted jobs that all leave the release out"
fPinsRun 's/ --skip=codeql-scan\.bash//' && fBad "check-pins.bash passed a hosted job that runs CodeQL, which ci.yml doesn't install"
fPinsRun 's/--skip=codeql-scan\.bash/--skip=codeql-scan.bash --skip=cli-regress.bash/' && fBad "check-pins.bash passed a hosted job that skips a step it can run"
fTest dektk 2026102915235852-hosted-tests-and-release-apart
##	2026102915235852: tests then the release in one hosted job ran out its hour.
fPinsRun '/^[[:space:]]*- part: release$/,/args:/d; s/--no-lint --no-release --no-cross/--no-lint --no-cross/' && fBad "check-pins.bash passed a hosted job running tests and the release together"
fTest dfpxn 2026112311213741-hosted-gate-stops-before-the-job
##	2026112311213741: the lint part was cut off at its timeout-minutes and kept
##	no log. The gate has to stop itself first, from the job's own minutes.
fPinsRun 's# timeout --kill-after=60 "\$\{left\}" cicd/cicd\.bash# cicd/cicd.bash#' && fBad "check-pins.bash passed a hosted gate run without timeout"
fPinsRun 's/timeout-minutes: \$\{\{ matrix\.minutes \}\}/timeout-minutes: 80/' && fBad "check-pins.bash passed a job whose timeout-minutes isn't where the gate's limit comes from"
fTest dfsfy 2026112509394522-hosted-runners-pinned
##	2026112509394522: ubuntu-latest moved to 26.04 with no change here and
##	turned the hosted gate red. Every job names a fixed image, in runs-on or
##	in the matrix value it reads.
fPinsRun 's/runner: ubuntu-24\.04$/runner: ubuntu-latest/' && fBad "check-pins.bash passed a matrix runner of ubuntu-latest"
fPinsRun 's/runs-on: windows-2025$/runs-on: windows-latest/' && fBad "check-pins.bash passed runs-on: windows-latest"
# shellcheck disable=SC2016  ## a workflow expression, written into the copy as is
fPinsRun 's/runs-on: \$\{\{ matrix\.runner \}\}/runs-on: ${{ inputs.os }}/' && fBad "check-pins.bash passed a runs-on it can't follow to a label"
fTest ddx1w 2026101303344553-check-pins-container-recipes
##	2026101303344553: the --container recipes are a third copy of the pins, and
##	fetch toolchains of their own. Each case edits one recipe file and has to
##	fail; the unchanged copy passed above.
fCtrPinsRun(){   ## fCtrPinsRun FILE SED-EXPR: check-pins with cicd/container/FILE edited; 0 if it passed
	sed -E "${2}" "${repoDir}/cicd/container/${1}" > "${tmpDir}/pins/cicd/container/${1}"
	fPinsRun 's/^//'; local rc=$?
	cp "${repoDir}/cicd/container/${1}" "${tmpDir}/pins/cicd/container/${1}"
	return "${rc}"
}
fCtrPinsRun requirements.txt 's/^ruff==[0-9.]+/ruff==0.0.1/' && fBad "check-pins.bash passed the main image installing ruff off its pin"
fCtrPinsRun package.json 's/"markdownlint-cli2": "[^"]*"/"markdownlint-cli2": "0.0.1"/' && fBad "check-pins.bash passed the main image installing markdownlint-cli2 off its pin"
fCtrPinsRun Dockerfile 's/^ARG ZIG_VER=.*/ARG ZIG_VER=0.15.2/' && fBad "check-pins.bash passed the main image fetching zig off its pin"
fCtrPinsRun ubuntu.Dockerfile 's/^ARG GO_VER=.*/ARG GO_VER=1.25.9/' && fBad "check-pins.bash passed an extra image pinning go on its own"
fCtrPinsRun Dockerfile '/ZIG_SHA256\}  zig\.txz/d' && fBad "check-pins.bash passed a download the recipe never checks"
fCtrPinsRun Dockerfile 's/^ARG ZIG_SHA256=.*/ARG ZIG_SHA256=fill-me-in/' && fBad "check-pins.bash passed a check against something other than a sha256"
fCtrPinsRun alpine.Dockerfile 's#curl -fsSLo go\.tgz#curl -fsSL -o go.tgz#' && fBad "check-pins.bash passed a fetch it cannot follow"
fCtrPinsRun Dockerfile 's/ --require-hashes//' && fBad "check-pins.bash passed pip without --require-hashes"
fCtrPinsRun Dockerfile 's/npm ci /npm install /' && fBad "check-pins.bash passed npm install in place of npm ci"
##	2026101514324712: forms the first version passed. The URL ahead of the
##	options, a second fetch to a name that's checked once, a check commented out
##	(Docker drops that line from the RUN), a version typed into the RUN line,
##	a bare wget, a check that can't fail, and a base image with no digest.
fCtrPinsRun alpine.Dockerfile 's#curl -fsSLo go\.tgz ("[^"]*")#curl \1 -o go.tgz#' && fBad "check-pins.bash passed a fetch with its URL ahead of the options"
fCtrPinsRun alpine.Dockerfile 's#(GO_SHA256\}  go\.tgz" \| sha256sum -c -)#\1 \&\& curl -fsSLo go.tgz "https://example.com/other.tgz"#' && fBad "check-pins.bash passed a second fetch to a name it had checked once"
fCtrPinsRun Dockerfile 's/^([[:space:]]*\&\& echo "\$\{ZIG_SHA256\})/#\1/' && fBad "check-pins.bash passed a sha256 check commented out inside a RUN"
fCtrPinsRun ubuntu.Dockerfile 's/staticcheck@\$\{STATICCHECK_VER\}/staticcheck@2025.1/' && fBad "check-pins.bash passed a version written into the RUN line around the ARG"
fCtrPinsRun alpine.Dockerfile 's#(GO_SHA256\}  go\.tgz" \| sha256sum -c -)#\1 \&\& wget https://example.com/x.tgz#' && fBad "check-pins.bash passed a bare wget"
fCtrPinsRun alpine.Dockerfile 's/sha256sum -c - \\$/sha256sum -c - || true \\/' && fBad "check-pins.bash passed a sha256 check that can't fail"
fCtrPinsRun alpine.Dockerfile 's/^FROM ([^@]*)@sha256:[0-9a-f]+/FROM \1/' && fBad "check-pins.bash passed a base image with no digest"
fTest de61s 2026101920461174-hosted-gate-skips-the-image
##	2026101920461174: a run goes to the build image when docker answers, and the
##	hosted runner has docker. Its gate has to pass --no-container.
fPinsRun 's#cicd/cicd\.bash --no-container #cicd/cicd.bash #' && fBad "check-pins.bash passed a hosted gate run without --no-container"
fTest de61t 2026101920461174-docker-asked-one-way
##	2026101920461174: an installed docker whose daemon doesn't answer is no
##	docker, and the images are x86_64 only. fCtrWhyNot is the one place that
##	asks, so a script that runs the image without it, or looks for the docker
##	command itself, fails here.
mapfile -t ctrRunners < <(git -C "${repoDir}" ls-files -z -- cicd | (cd "${repoDir}" && xargs -0 grep -lE 'fCtrRunSelf "|^[[:space:]]*fRunContainer( |$)' --) | grep -vF -e include/ctr-image.bash -e shell-regress.bash || true)
[[ " ${ctrRunners[*]} " == *" cicd/cicd.bash "* ]] || fBad "the docker scan doesn't find cicd.bash running the image, so it finds nothing: ${ctrRunners[*]}"
for f in "${ctrRunners[@]}"; do
	grep -qF fCtrWhyNot "${repoDir}/${f}" || fBad "${f} runs the build image without asking fCtrWhyNot whether it can"
done
# shellcheck disable=SC2016  ## the scripts' own text, matched literally
dockerAsks="$(git -C "${repoDir}" ls-files -z -- cicd | (cd "${repoDir}" && xargs -0 grep -nF -e 'command -v "${SHCL_DOCKER' -e 'command -v docker' --) | grep -vF shell-regress.bash || true)"
[[ -z "${dockerAsks}" ]] || fBad "these look for docker themselves, not through fCtrWhyNot: ${dockerAsks}"
fTest de8k2 2026102114300000-engine-settings-read-once
##	2026102114300000: cicd.bash reads SHCL_IN_CONTAINER and its siblings, then
##	unsets them, so a gate that runs a stub engine can't take itself for the
##	run. check-freebsd keyed its cache path off SHCL_IN_CONTAINER, never saw
##	it, and kept a second 2.6 GB image under the image's HOME. Only cicd.bash
##	and config.bash, sourced before the unset, may read one.
mapfile -t engVars < <(sed -n 's/^unset \(SHCL_[A-Z_ ]*\)$/\1/p' "${repoDir}/cicd/cicd.bash" | tr ' ' '\n' | grep -v '^$' || true)
((${#engVars[@]} >= 4)) || fBad "found ${#engVars[@]} of the settings cicd.bash unsets, so the scan checks nothing: ${engVars[*]}"
# shellcheck disable=SC2016  ## cicd.bash's own text, matched literally
cfgAt="$(grep -nF 'source "${here}/config.bash"' "${repoDir}/cicd/cicd.bash" | head -1 | cut -d: -f1 || true)"
unsetAt="$(grep -nE '^unset SHCL_' "${repoDir}/cicd/cicd.bash" | head -1 | cut -d: -f1 || true)"
if [[ -z "${cfgAt}" || -z "${unsetAt}" ]] || ((cfgAt > unsetAt)); then fBad "cicd.bash unsets its settings before it sources config.bash, which reads one"; fi
if ((${#engVars[@]})); then
	engReads="$(git -C "${repoDir}" ls-files -z -- cicd .github | (cd "${repoDir}" && xargs -0 grep -nE "\\\$\\{?($(IFS='|'; echo "${engVars[*]}"))\\b" --) \
		| grep -vE '^cicd/(cicd|config)\.bash:' || true)"
	[[ -z "${engReads}" ]] || fBad "these read a setting cicd.bash has already unset, so they never see it: ${engReads}"
fi
fTest dcmpf 20260909-24-flame-report-marker
##	20260909 item 24: rotation retagged a graph and left its sidecar under the
##	old role, so the caveat vanished. And --check --file wrote the named graph's
##	stamp into the shared marker, so one dated ahead left the gate at SEEN for
##	good. SEEN needs the marker to name the newest graph; --file never moves it.
mkdir -p "${tmpDir}/flameseen"
cp "${tmpDir}/flame/flame_20260101-000000_whole.svg" "${tmpDir}/flameseen/flame_20260103-000000_latest.svg"
printf '640 1600\n' > "${tmpDir}/flameseen/flame_20260103-000000_frequent.svg.samples"
fFlameRun "${tmpDir}/flameseen/flame_20260103-000000_latest.svg"
[[ "${flameOut}" == *"640 of about 1600 samples reached the graph"* ]] \
	|| fBad "flame-report.py lost the sample count of a graph rotation retagged: ${flameOut@Q}"
cp "${tmpDir}/flame/flame_20260101-000000_whole.svg" "${tmpDir}/flame_20991231-000000_ahead.svg"
python3 "${repoDir}/cicd/utility/flame-report.py" --check --dir "${tmpDir}/flameseen" >/dev/null 2>&1 || true
python3 "${repoDir}/cicd/utility/flame-report.py" --check --dir "${tmpDir}/flameseen" --file "${tmpDir}/flame_20991231-000000_ahead.svg" >/dev/null 2>&1 || true
cp "${tmpDir}/flame/flame_20260101-000000_whole.svg" "${tmpDir}/flameseen/flame_20260104-000000_frequent.svg"
flameOut="$(python3 "${repoDir}/cicd/utility/flame-report.py" --check --dir "${tmpDir}/flameseen" 2>&1 || true)"
[[ "${flameOut}" == "NEW flame_20260104-000000_frequent.svg"* ]] \
	|| fBad "flame-report.py stayed SEEN past a marker a --file run moved: ${flameOut@Q}"
flameOut="$(python3 "${repoDir}/cicd/utility/flame-report.py" --check --dir "${tmpDir}/flameseen" 2>&1 || true)"
[[ "${flameOut}" == "SEEN "* ]] || fBad "flame-report.py reported a graph it had already seen: ${flameOut@Q}"
fTest dcvfg 20260918b-63-flame-report-age
##	20260918b item 63: the line named the graph and said nothing about when it
##	was profiled, so a startup look standing on a fortnight-old artifact read
##	exactly like one standing on this morning's. Both gates say the age now.
touch -d '16 days ago' "${tmpDir}/flameseen/flame_20260104-000000_frequent.svg"
flameOut="$(python3 "${repoDir}/cicd/utility/flame-report.py" --check --dir "${tmpDir}/flameseen" 2>&1 || true)"
[[ "${flameOut}" == *"16d old"* ]] || fBad "flame-report.py does not say how old the graph behind its report is: ${flameOut@Q}"

fTest dc3bb 20260901b-21-lint-report-echoed-commands
##	20260901b item 21: lint-report.bash counted the `-D warnings` in the clippy
##	command line the pre-push gate's nested run echoes as a warning, so every
##	run that pushed to dev read as one finding. A real clippy warning and a
##	cppcheck one still count; the two echoed command lines do not.
lintDone=$'\n[ shcl CI/CD: done. ]\n'
printf 'Lint ...........: cargo clippy --all-targets -- -D warnings\nLint ...........: cppcheck --enable=warning,portability src.c\nOK: lint\n%s' "${lintDone}" > "${tmpDir}/run_20260101-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260101-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "CLEAN "* ]] || fBad "lint-report.bash counted an echoed command line as a warning: ${lintOut@Q}"
fTest dd5hd 20260829-30-lint-report-govulncheck-note
##	20260829 item 30: govulncheck's note about vulnerabilities in code this
##	project does not call is informational, and it flagged every run.
printf 'OK: lint\nYour code is affected by 0 vulnerabilities.\nThis scan also found 1 vulnerability in packages you import and 2 vulnerabilities in modules you\nrequire, but your code doesn'"'"'t appear to call these vulnerabilities.\n%s' "${lintDone}" > "${tmpDir}/run_20260101-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260101-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "CLEAN "* ]] || fBad "lint-report.bash counted govulncheck's informational block as a warning: ${lintOut@Q}"
printf 'Lint ...........: cargo clippy --all-targets -- -D warnings\nLint ...........: cppcheck --enable=warning,portability src.c\nOK: lint\n%s' "${lintDone}" > "${tmpDir}/run_20260101-000000.log"
printf 'warning: unused variable: x\n --> src/main.rs:1:1\nsrc.c:12:3: warning: uninitialized variable [uninitvar]\n%s' "${lintDone}" >> "${tmpDir}/run_20260101-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260101-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "FLAG "*"(2 warning line(s), "* ]] || fBad "lint-report.bash missed a real warning: ${lintOut@Q}"
fTest dej69 2026102520122882-lint-report-wrapped-govulncheck-and-git-hint
##	2026102520122882: govulncheck wraps its note so "vulnerabilities." is a line
##	of its own, and git's default branch hint says "warning". Neither is one.
printf 'OK: lint\nYour code is affected by 0 vulnerabilities.\nThis scan also found 0 vulnerabilities in packages you import and 1\nvulnerability in modules you require, but your code doesn'"'"'t appear to call these\nvulnerabilities.\n' > "${tmpDir}/run_20260101-000000.log"
printf 'hint: is subject to change. To configure the initial branch name to use in all\nhint: of your new repositories, which will suppress this warning, call:\nhint:\n%s' "${lintDone}" >> "${tmpDir}/run_20260101-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260101-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "CLEAN "* ]] || fBad "lint-report.bash counted govulncheck's wrapped note or a git hint as a warning: ${lintOut@Q}"
printf 'Your code is affected by 1 vulnerability from 1 module.\nVulnerability #1: GO-2026-0001\nwarning: in the working copy of x, LF will be replaced by CRLF\n%s' "${lintDone}" > "${tmpDir}/run_20260101-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260101-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "FLAG "*"(3 warning line(s), "* ]] || fBad "lint-report.bash missed a govulncheck finding or a git warning: ${lintOut@Q}"
fTest dcmpg 20260909-23-lint-report-failed-runs
##	20260909 item 23: a failed run printed CLEAN, since only rustc's `error[`
##	counted as a failure. Each spelling on its own must report FAILED.
for failLine in 'src.c:3:5: error: conflicting types for x' 'SC2086 (info): Double quote to prevent globbing.' \
	'test result: FAILED. 3 passed; 8 failed' '--- FAIL: TestX (0.00s)' "thread 'main' panicked at src/lib.rs:1:1:" \
	'Traceback (most recent call last):' '[ CICD ABORTED (exit 1) at line 5: false ]' '[ FAILED: tests failed ]'; do
	printf 'OK: lint\n%s\n' "${failLine}" > "${tmpDir}/run_20260102-000000.log"
	lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260102-000000.log" 2>&1 || true)"
	[[ "${lintOut}" == "FAILED "* ]] || fBad "lint-report.bash called a failed run clean (${failLine}): ${lintOut@Q}"
done
fTest de7a1 2026102019120000-lint-report-extra-echo
##	2026102019120000: the `extra:` echo of a python step run with
##	`-W error::ResourceWarning` read as an error and a warning, so a passing
##	run said FAILED. The same text from a tool still counts.
printf 'OK: lint\nextra: python3 -X dev -W error::ResourceWarning tests/x.py\nextra: tool --warning-is-fatal\n%s' "${lintDone}" > "${tmpDir}/run_20260101-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260101-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "CLEAN "* ]] || fBad "lint-report.bash counted the pipeline's extra: echo: ${lintOut@Q}"
printf 'OK: lint\nx.py:1: ResourceWarning: unclosed file\nsrc.c:3:5: error: conflicting types for x\n%s' "${lintDone}" > "${tmpDir}/run_20260101-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260101-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "FAILED "*"(1 error line(s), 1 warning line(s), "* ]] || fBad "lint-report.bash missed tool output beside the extra: filter: ${lintOut@Q}"
fTest dfrf0 2026112409544731-lint-report-any-echo
##	2026112409544731: the fs property step names its python command under its
##	own prefix, so the `extra:` filter missed it and a passing run said FAILED.
##	A python `-W` option is taken out of every line, whatever its prefix, and
##	the rest of the line is still read.
printf 'fs property: python: python3 -X dev -W error::ResourceWarning source/python/tests/fs_property.py\nsoak: python3 -W "ignore::DeprecationWarning" x.py\nlint: cc -Werror -Wl,-z,now x.c\n%s' "${lintDone}" > "${tmpDir}/run_20260101-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260101-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "CLEAN "* ]] || fBad "lint-report.bash counted a step naming its python command: ${lintOut@Q}"
printf 'fs property: python: python3 -W error::ResourceWarning x.py\nx.py:1: ResourceWarning: unclosed file\nfs property: x.py: error: no rows from python3 -W error::ResourceWarning\n%s' "${lintDone}" > "${tmpDir}/run_20260101-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260101-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "FAILED "*"(1 error line(s), 1 warning line(s), "* ]] || fBad "lint-report.bash missed tool output beside the -W filter: ${lintOut@Q}"
fTest dcmph 20260909-24-lint-report-marker
##	20260909 item 24: --check --file wrote the named log's stamp into the shared
##	marker, so a name that sorts high left the gate at SEEN for good.
mkdir -p "${tmpDir}/lintseen"
printf 'OK: lint\n%s' "${lintDone}" > "${tmpDir}/lintseen/run_20260101-000000.log"
printf 'OK: lint\n%s' "${lintDone}" > "${tmpDir}/zzz.log"
bash "${repoDir}/cicd/utility/lint-report.bash" --check --dir "${tmpDir}/lintseen" >/dev/null 2>&1 || true
bash "${repoDir}/cicd/utility/lint-report.bash" --check --dir "${tmpDir}/lintseen" --file "${tmpDir}/zzz.log" >/dev/null 2>&1 || true
printf 'OK: lint\n%s' "${lintDone}" > "${tmpDir}/lintseen/run_20260102-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --check --dir "${tmpDir}/lintseen" 2>&1 || true)"
[[ "${lintOut}" == "CLEAN run_20260102-000000.log"* ]] || fBad "lint-report.bash stayed SEEN past a marker a --file run moved: ${lintOut@Q}"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --check --dir "${tmpDir}/lintseen" 2>&1 || true)"
[[ "${lintOut}" == "SEEN "* ]] || fBad "lint-report.bash reported a log it had already seen: ${lintOut@Q}"
fTest dcv67 20260918b-13-lint-report-incomplete-run
##	20260918b item 13: a log read while its run was still going, or after the run
##	was killed, said CLEAN and took the marker, so the warnings and the abort that
##	came after were never shown. A nested run's done line, echoed by a publish
##	before the outer run ends, does not finish the outer one either.
printf '[ 2/9  Build (debug) ]\n   Compiling shcl v2.0.0\n' > "${tmpDir}/lintseen/run_20260103-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --check --dir "${tmpDir}/lintseen" 2>&1 || true)"
[[ "${lintOut}" == "INCOMPLETE run_20260103-000000.log"* ]] || fBad "lint-report.bash did not call an unfinished run INCOMPLETE: ${lintOut@Q}"
printf 'warning: unused variable: x\n' >> "${tmpDir}/lintseen/run_20260103-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --check --dir "${tmpDir}/lintseen" 2>&1 || true)"
[[ "${lintOut}" == "INCOMPLETE run_20260103-000000.log"*"1 warning line(s)"* ]] || fBad "lint-report.bash marked an unfinished run seen: ${lintOut@Q}"
printf '[ shcl CI/CD: done. ]\n[ 9/9  Publish ]\n' >> "${tmpDir}/lintseen/run_20260103-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --check --dir "${tmpDir}/lintseen" 2>&1 || true)"
[[ "${lintOut}" == "INCOMPLETE "* ]] || fBad "lint-report.bash took a nested run's done line for the end of the run: ${lintOut@Q}"
printf '\n[ FAILED: the installers differ from origin/main ]\n' >> "${tmpDir}/lintseen/run_20260103-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --check --dir "${tmpDir}/lintseen" 2>&1 || true)"
[[ "${lintOut}" == "FAILED run_20260103-000000.log"* ]] || fBad "lint-report.bash did not report the run once it failed: ${lintOut@Q}"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --check --dir "${tmpDir}/lintseen" 2>&1 || true)"
[[ "${lintOut}" == "SEEN "* ]] || fBad "lint-report.bash did not mark a finished failed run seen: ${lintOut@Q}"
fTest deqyq 2026103109184125-lint-report-skips-after-done
##	2026103109184125: cicd.bash recapped the box skips after its done line, so
##	lint-report read every run that skipped a box as INCOMPLETE. The recap now
##	comes first, and a done line followed only by SKIP lines still finishes a run.
printf 'OK: lint\n[ shcl CI/CD: done. ]\nSKIP vm925w: not taken or not up\nSKIP den85 check-boxes x\n\n' > "${tmpDir}/run_20260104-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260104-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "CLEAN "* ]] || fBad "lint-report.bash read a done line followed by SKIP lines as unfinished: ${lintOut@Q}"
printf '[ 9/9  Publish ]\n' >> "${tmpDir}/run_20260104-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --file "${tmpDir}/run_20260104-000000.log" 2>&1 || true)"
[[ "${lintOut}" == "INCOMPLETE "* ]] || fBad "lint-report.bash took a done line with more steps after its SKIP lines for the end: ${lintOut@Q}"
doneBlock="$(sed -n '/^if ((! inner_run)); then$/,/^fi$/p' "${repoDir}/cicd/cicd.bash")"
if [[ "${doneBlock}" != *'CI/CD: done.'* ]]; then
	fBad "cicd.bash's done block is not where this row lifts it from"
else
	out="$(
		# shellcheck disable=SC2329  ## called by the lifted block
		fSection() { echo "[ ${1} ]"; }
		# shellcheck disable=SC2329  ## called by the lifted block
		fEcho_Clean() { echo "${1:-}"; }
		# shellcheck disable=SC2034  ## read by the lifted block
		inner_run=0 APP_NAME=shcl remote_skips=('SKIP vm925w: x' 'SKIP den85 y')
		eval "${doneBlock}"
	)"
	[[ "$(grep -v '^$' <<< "${out}" | tail -n 1)" == '[ shcl CI/CD: done. ]' ]] || fBad "cicd.bash printed something after its done line: ${out@Q}"
	[[ "${out}" == *'SKIP den85 y'* ]] || fBad "cicd.bash dropped the box skip recap: ${out@Q}"
fi
fTest dcvfh 20260918b-63-lint-report-age
##	20260918b item 63, the other half: same silence about the log's age.
touch -d '16 days ago' "${tmpDir}/lintseen/run_20260103-000000.log"
lintOut="$(bash "${repoDir}/cicd/utility/lint-report.bash" --check --dir "${tmpDir}/lintseen" 2>&1 || true)"
[[ "${lintOut}" == "SEEN "*"16d old)"* ]] || fBad "lint-report.bash does not say how old the log behind its report is: ${lintOut@Q}"

fTest dbzq8 20260830b-9-stable-channel-pick
##	20260830b item 9: the stable channel took GitHub's date-ordered "latest
##	release" verbatim, so a patch back-ported to an older line after a newer one
##	shipped was handed out as stable. The fixture is in publish order, newest
##	first, and the answer must not be the first row.
##	20260924c idea 3: install.bash ranked any tag, and `vnext` sorts above every
##	version under sort -V.
cat > "${tmpDir}/rel.json" <<'JSON'
[
  {
    "tag_name": "vnext",
    "draft": false,
    "prerelease": false
  },
  {
    "tag_name": "v1.2.1",
    "draft": false,
    "prerelease": false
  },
  {
    "tag_name": "v2.1.0-alpha.1",
    "draft": false,
    "prerelease": true
  },
  {
    "tag_name": "v2.2.0",
    "draft": true,
    "prerelease": false
  },
  {
    "tag_name": "v2.0.0",
    "draft": false,
    "prerelease": false
  },
  {
    "tag_name": "v2.1.0-alpha.10",
    "draft": false,
    "prerelease": true
  },
  {
    "tag_name": "v2.1.0-alpha.2",
    "draft": false,
    "prerelease": true
  }
]
JSON
##	The function comes out of the shipped installer by name, so the gate runs
##	the real text rather than a copy that can drift.
eval "$(sed -n '/^fPickTag()/,/^}/p' "${repoDir}/install.bash")"
out="$(fPickTag stable "${tmpDir}/rel.json")"
[[ "${out}" == "v2.0.0" ]] || fBad "install.bash stable channel picked ${out@Q}, want v2.0.0"
##	20260829 item 21: a pre-release suffix compared as text, so alpha.10 sorted
##	below alpha.2. Both installers order the digit runs numerically.
out="$(fPickTag dev "${tmpDir}/rel.json")"
[[ "${out}" == "v2.1.0-alpha.10" ]] || fBad "install.bash dev channel picked ${out@Q}, want v2.1.0-alpha.10"

fTest dc47b 20260901b-34-compact-release-json
##	20260901b item 34: the same list with no whitespace. The API is documented
##	as pretty-printing, and a proxy that does not left the picker reading one
##	field per release, so it answered nothing and the run said no release was
##	published at all.
tr -d ' \t\n' < "${tmpDir}/rel.json" > "${tmpDir}/rel-compact.json"
out="$(fPickTag stable "${tmpDir}/rel-compact.json")"
[[ "${out}" == "v2.0.0" ]] || fBad "install.bash stable channel on compact json picked ${out@Q}, want v2.0.0"
out="$(fPickTag dev "${tmpDir}/rel-compact.json")"
[[ "${out}" == "v2.1.0-alpha.10" ]] || fBad "install.bash dev channel on compact json picked ${out@Q}, want v2.1.0-alpha.10"

fTest dd5gw 20260924c-idea4-install-bash-plan-page
##	20260924c idea 4: the plan names the release page it installs from. The
##	whole script runs, with a curl on PATH that answers the release list and
##	nothing else. setsid leaves no terminal, so the run stops at the prompt,
##	after the plan and before any download.
if fHave setsid && fHave openssl; then
	mkdir -p "${tmpDir}/apibin" "${tmpDir}/planhome"
	printf '[{"tag_name":"v2.0.0","prerelease":false,"draft":false},{"tag_name":"v3.0.0-beta1","prerelease":true,"draft":false}]\n' > "${tmpDir}/planrel.json"
	cat > "${tmpDir}/apibin/curl" <<-STUB
		#!/bin/sh
		out=""; url=""
		while [ \$# -gt 0 ]; do case "\$1" in -o) out="\$2"; shift 2 ;; -*) shift ;; *) url="\$1"; shift ;; esac; done
		case "\${url}" in https://api.github.com/repos/yottacore/shcl/releases*) cp '${tmpDir}/planrel.json' "\${out}" ;; *) exit 22 ;; esac
	STUB
	chmod 755 "${tmpDir}/apibin/curl"
	for release in stable dev; do
		tag=v2.0.0; [[ "${release}" == dev ]] && tag=v3.0.0-beta1
		# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
		out="$(HOME="${tmpDir}/planhome" PATH="${tmpDir}/apibin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release "${release}" </dev/null 2>&1 || true)"
		[[ "${out}" == *"shcl ${tag#v} (${release}, linux-"*"  from     https://github.com/yottacore/shcl/releases/tag/${tag}"$'\n'* ]] \
			|| fBad "install.bash --release ${release} plan does not name its release page: ${out@Q}"
	done
else
	fTestSkip
fi

fTest ddgev 20261004-install-bash-freebsd-plan
##	FreeBSD x86_64 has its own binary, so a FreeBSD uname plans that asset, and
##	FreeBSD on arm64 is refused before any fetch. Same run as the plan-page
##	row, with a uname on PATH.
if fHave setsid && fHave openssl; then
	mkdir -p "${tmpDir}/bsdbin" "${tmpDir}/bsdhome"
	cp "${tmpDir}/apibin/curl" "${tmpDir}/bsdbin/curl"
	for bsdArch in amd64 arm64; do
		# shellcheck disable=SC2016  ## the stub's own $1
		printf '#!/bin/sh\ncase "$1" in -s) echo FreeBSD ;; -m) echo %s ;; *) echo FreeBSD ;; esac\n' "${bsdArch}" > "${tmpDir}/bsdbin/uname"
		chmod 755 "${tmpDir}/bsdbin/uname"
		# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
		out="$(HOME="${tmpDir}/bsdhome" PATH="${tmpDir}/bsdbin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev </dev/null 2>&1 || true)"
		if [[ "${bsdArch}" == amd64 ]]; then
			[[ "${out}" == *"shcl 3.0.0-beta1 (dev, freebsd-x86_64)"* ]] || fBad "install.bash on FreeBSD amd64 does not plan the freebsd-x86_64 binary: ${out@Q}"
		else
			[[ "${out}" == *"no prebuilt FreeBSD arm64 binary"* && "${out}" != *"shcl 3.0.0"* ]] || fBad "install.bash on FreeBSD arm64 got past the platform gate: ${out@Q}"
		fi
	done
	##	2026110215285717: a FreeBSD system install plans /usr/local/shcl, and
	##	Linux keeps /opt/shcl. Only the plan runs, which reads those paths and
	##	writes nothing. sudo is a stub, and never gets as far as being called.
	printf '#!/bin/sh\nexit 1\n' > "${tmpDir}/bsdbin/sudo"; chmod 755 "${tmpDir}/bsdbin/sudo"
	# shellcheck disable=SC2016  ## the stub's own $1
	printf '#!/bin/sh\ncase "$1" in -s) echo FreeBSD ;; -m) echo amd64 ;; *) echo FreeBSD ;; esac\n' > "${tmpDir}/bsdbin/uname"
	for os in FreeBSD Linux; do
		[[ "${os}" == Linux ]] && sed -i 's/FreeBSD/Linux/g; s/amd64/x86_64/' "${tmpDir}/bsdbin/uname"
		want="/usr/local/shcl"; [[ "${os}" == Linux ]] && want="/opt/shcl"
		# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
		out="$(HOME="${tmpDir}/bsdhome" PATH="${tmpDir}/bsdbin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --target=system </dev/null 2>&1 || true)"
		[[ "${out}" == *") -> ${want} ("*$'\n'"  binary   ${want}/shcl (symlink /usr/local/bin/shcl)"$'\n'* ]] \
			|| fBad "install.bash on ${os} does not plan a system install in ${want}: ${out@Q}"
	done
	rm -f "${tmpDir}/bsdbin/sudo"
else
	fTestSkip
fi

fTest ddkch 2026100313461652-install-bash-macos-plan
##	macOS has one universal binary, so a Darwin uname plans that asset on an
##	Intel Mac and on Apple silicon alike, never a per-arch one. Same run as the
##	plan-page row.
if fHave setsid && fHave openssl; then
	mkdir -p "${tmpDir}/macbin" "${tmpDir}/machome"
	cp "${tmpDir}/apibin/curl" "${tmpDir}/macbin/curl"
	for macArch in x86_64 arm64; do
		# shellcheck disable=SC2016  ## the stub's own $1
		printf '#!/bin/sh\ncase "$1" in -s) echo Darwin ;; -m) echo %s ;; *) echo Darwin ;; esac\n' "${macArch}" > "${tmpDir}/macbin/uname"
		chmod 755 "${tmpDir}/macbin/uname"
		# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
		out="$(HOME="${tmpDir}/machome" PATH="${tmpDir}/macbin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev </dev/null 2>&1 || true)"
		[[ "${out}" == *"shcl 3.0.0-beta1 (dev, macos-universal)"* ]] || fBad "install.bash on macOS ${macArch} does not plan the macos-universal binary: ${out@Q}"
	done
else
	fTestSkip
fi

fTest ddkcj 2026100313461652-install-bash-macos-install
##	The whole install on a Darwin uname, from a stand-in release: the signed
##	sums are read, the universal binary is the one fetched and checked, and it
##	is what the user target gets. openssl verifies nothing here, since the
##	real signing key is not here, and also does the checksums for real.
if fHave setsid && fHave openssl; then
	mi="${tmpDir}/macinst"
	mkdir -p "${mi}/bin" "${mi}/home" "${mi}/rel"
	realOpenssl="$(command -v openssl)"
	printf '[{"tag_name":"v3.0.0-beta1","prerelease":true,"draft":false}]\n' > "${mi}/rel.json"
	printf '#!/bin/sh\necho "shcl v3.0.0-beta1"\n' > "${mi}/rel/shcl-3.0.0-beta1-macos-universal"
	printf '#!/bin/sh\nexit 9\n' > "${mi}/rel/shcl-3.0.0-beta1-linux-x86_64"
	( cd "${mi}/rel" && sha256sum shcl-3.0.0-beta1-linux-x86_64 shcl-3.0.0-beta1-macos-universal > "${mi}/sums" )
	: > "${mi}/fetched"
	cat > "${mi}/bin/curl" <<-STUB
		#!/bin/sh
		out=""; url=""
		while [ \$# -gt 0 ]; do case "\$1" in -o) out="\$2"; shift 2 ;; -*) shift ;; *) url="\$1"; shift ;; esac; done
		echo "\${url}" >> '${mi}/fetched'
		case "\${url}" in
			https://api.github.com/repos/yottacore/shcl/releases*) cp '${mi}/rel.json' "\${out}" ;;
			*/shcl-3.0.0-beta1-sha256sums.txt) cp '${mi}/sums' "\${out}" ;;
			*/shcl-3.0.0-beta1-sha256sums.txt.sig) : > "\${out}" ;;
			*/shcl-3.0.0-beta1-macos-universal) cp '${mi}/rel/shcl-3.0.0-beta1-macos-universal' "\${out}" ;;
			*) exit 22 ;;
		esac
	STUB
	cat > "${mi}/bin/openssl" <<-STUB
		#!/bin/sh
		for a in "\$@"; do [ "\${a}" = -verify ] && exit 0; done
		exec '${realOpenssl}' "\$@"
	STUB
	# shellcheck disable=SC2016  ## the stub's own $1
	printf '#!/bin/sh\ncase "$1" in -s) echo Darwin ;; -m) echo arm64 ;; *) echo Darwin ;; esac\n' > "${mi}/bin/uname"
	chmod 755 "${mi}/bin/curl" "${mi}/bin/openssl" "${mi}/bin/uname"
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${mi}/home" PATH="${mi}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null 2>&1 || true)"
	[[ "${out}" == *"installed shcl 3.0.0-beta1"* ]] || fBad "install.bash on macOS did not install the universal binary: ${out@Q}"
	cmp -s "${mi}/home/.local/share/shcl/shcl" "${mi}/rel/shcl-3.0.0-beta1-macos-universal" \
		|| fBad "install.bash on macOS laid down something other than the universal binary"
	grep -q 'macos-universal$' "${mi}/fetched" || fBad "install.bash on macOS never fetched the universal binary: $(cat "${mi}/fetched")"
	grep -qE -- '-(x86_64|arm64)$' "${mi}/fetched" && fBad "install.bash on macOS fetched a per-arch binary: $(cat "${mi}/fetched")"
else
	fTestSkip
fi

fTest ddpcx 2026100818251401-install-bash-update-drops-wrappers
##	The wrappers are retired, so an update over an older install takes out
##	scripts/shcl.bash and scripts/shcl.ps1, and scripts/ once that empties it.
##	The whole install on Linux, from a stand-in release with a drop-ins
##	payload, over two older installs: one with only the wrappers in scripts/,
##	one with somebody's own file there too. openssl is stubbed for the verify
##	step alone, as in the macOS row.
if fHave setsid && fHave openssl; then
	ui="${tmpDir}/updinst"
	mkdir -p "${ui}/bin" "${ui}/rel" "${ui}/x/source/rust/src" "${ui}/x/source/go" "${ui}/x/source/python" "${ui}/x/source/c" "${ui}/x/source/man" "${ui}/x/source/completions"
	for f in rust/src/lib.rs go/shcl.go python/shcl.py c/shcl.h c/shcl.hpp man/shcl.1 completions/shcl.bash completions/_shcl; do
		printf 'x\n' > "${ui}/x/source/${f}"
	done
	( cd "${ui}/x" && tar -czf "${ui}/rel/shcl-3.0.0-beta1-dropins.tar.gz" source )
	printf '#!/bin/sh\necho "shcl v3.0.0-beta1"\n' > "${ui}/rel/shcl-3.0.0-beta1-linux-x86_64"
	( cd "${ui}/rel" && sha256sum shcl-3.0.0-beta1-linux-x86_64 shcl-3.0.0-beta1-dropins.tar.gz > "${ui}/sums" )
	printf '[{"tag_name":"v3.0.0-beta1","prerelease":true,"draft":false,"assets":[{"name":"shcl-3.0.0-beta1-dropins.tar.gz"}]}]\n' > "${ui}/rel.json"
	cat > "${ui}/bin/curl" <<-STUB
		#!/bin/sh
		out=""; url=""
		while [ \$# -gt 0 ]; do case "\$1" in -o) out="\$2"; shift 2 ;; -*) shift ;; *) url="\$1"; shift ;; esac; done
		case "\${url}" in
			https://api.github.com/repos/yottacore/shcl/releases*) cp '${ui}/rel.json' "\${out}" ;;
			*/shcl-3.0.0-beta1-sha256sums.txt) cp '${ui}/sums' "\${out}" ;;
			*/shcl-3.0.0-beta1-sha256sums.txt.sig) : > "\${out}" ;;
			*/shcl-3.0.0-beta1-linux-x86_64) cp '${ui}/rel/shcl-3.0.0-beta1-linux-x86_64' "\${out}" ;;
			*/shcl-3.0.0-beta1-dropins.tar.gz) cp '${ui}/rel/shcl-3.0.0-beta1-dropins.tar.gz' "\${out}" ;;
			*) exit 22 ;;
		esac
	STUB
	cat > "${ui}/bin/openssl" <<-STUB
		#!/bin/sh
		for a in "\$@"; do [ "\${a}" = -verify ] && exit 0; done
		exec '$(command -v openssl)' "\$@"
	STUB
	# shellcheck disable=SC2016  ## the stub's own $1
	printf '#!/bin/sh\ncase "$1" in -s) echo Linux ;; -m) echo x86_64 ;; *) echo Linux ;; esac\n' > "${ui}/bin/uname"
	chmod 755 "${ui}/bin/curl" "${ui}/bin/openssl" "${ui}/bin/uname"
	for kind in clean kept; do
		uh="${ui}/home-${kind}"; ud="${uh}/.local/share/shcl"
		mkdir -p "${ud}/scripts" "${uh}/.local/bin"
		printf 'old\n' > "${ud}/shcl"; chmod 755 "${ud}/shcl"
		ln -s "${ud}/shcl" "${uh}/.local/bin/shcl"
		printf 'old\n' > "${ud}/scripts/shcl.bash"; printf 'old\n' > "${ud}/scripts/shcl.ps1"
		[[ "${kind}" == kept ]] && printf 'mine\n' > "${ud}/scripts/mine.sh"
		# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
		out="$(HOME="${uh}" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null 2>&1 || true)"
		[[ "${out}" == *"removes  the retired wrappers in ${ud}/scripts/"* && "${out}" == *"installed shcl 3.0.0-beta1"* ]] \
			|| fBad "install.bash update over an older install (${kind}): ${out@Q}"
		[[ -e "${ud}/scripts/shcl.bash" || -e "${ud}/scripts/shcl.ps1" ]] && fBad "install.bash update left the retired wrappers in ${ud}/scripts (${kind})"
		[[ -f "${ud}/code/lib.rs" && -f "${ud}/man/shcl.1" ]] || fBad "install.bash update did not lay down the drop-ins (${kind})"
		cmp -s "${ud}/shcl" "${ui}/rel/shcl-3.0.0-beta1-linux-x86_64" || fBad "install.bash update did not replace the binary (${kind})"
		if [[ "${kind}" == clean ]]; then
			[[ -e "${ud}/scripts" ]] && fBad "install.bash update left an empty scripts/ behind"
		else
			[[ -f "${ud}/scripts/mine.sh" ]] || fBad "install.bash update took a file in scripts/ it never installed"
		fi
	done
	## A fresh install plans no removal and makes no scripts/.
	uh="${ui}/home-new"; mkdir -p "${uh}"
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${uh}" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null 2>&1 || true)"
	[[ "${out}" == *"installed shcl 3.0.0-beta1"* && "${out}" != *"retired wrappers"* && ! -e "${uh}/.local/share/shcl/scripts" ]] \
		|| fBad "install.bash fresh install: ${out@Q}"
	##	2026110915493402: a release whose asset list has the payload plans it.
	[[ "${out}" == *$'\n'"  drop-ins ${uh}/.local/share/shcl/code/"$'\n'* && "${out}" != *"removes "* ]] \
		|| fBad "install.bash fresh install does not plan the drop-ins its release has: ${out@Q}"

	fTest df0ak 2026110613470318-install-bash-dots-in-tmpdir
	##	2026110613470318: the guard refused any `..` in the temp folder's path, so
	##	under a TMPDIR named `tmp sp..x` the install finished, then said
	##	"refused, bad path", exited 1 and left the binary and payload behind.
	uh="${ui}/home-dots"; ut="${ui}/tmp sp..x"; mkdir -p "${uh}" "${ut}"
	rc=0
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${uh}" TMPDIR="${ut}" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null 2>&1)" || rc=$?
	[[ "${rc}" == 0 && "${out}" == *"installed shcl 3.0.0-beta1"* && "${out}" != *"safe-rm"* ]] \
		|| fBad "install.bash under a TMPDIR with .. in its name: exit ${rc}: ${out@Q}"
	[[ -z "$(find "${ut}" -mindepth 1 -maxdepth 1 2>/dev/null)" ]] || fBad "install.bash left its temp folder in a TMPDIR with .. in its name"

	fTest dfz37 2026112812091178-install-bash-home-trailing-slash
	##	2026112812091178: with a trailing slash on HOME, the update took its own
	##	link for someone else's, and the uninstall left it dangling. The link
	##	from an install under HOME=x/ has a doubled slash, and counts as ours too.
	uh="${ui}/home-slash"; mkdir -p "${uh}"
	for step in "${uh}" "${uh}/" "${uh}//"; do
		rc=0
		# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
		out="$(HOME="${step}" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null 2>&1)" || rc=$?
		[[ "${rc}" == 0 && "${out}" == *"installed shcl 3.0.0-beta1"* && "${out}" != *"${uh}//"* ]] \
			|| fBad "install.bash with HOME=${step@Q} did not update its own install: exit ${rc}: ${out@Q}"
	done
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${uh}/" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --uninstall --yes </dev/null 2>&1 || true)"
	[[ ! -e "${uh}/.local/bin/shcl" && ! -L "${uh}/.local/bin/shcl" && ! -L "${uh}/.local/share/man/man1/shcl.1" && ! -e "${uh}/.local/share/shcl" ]] \
		|| fBad "install.bash --uninstall with HOME=x/ left its links or files: ${out@Q}"
	mkdir -p "${uh}/.local/share/shcl" "${uh}/.local/bin"; printf 'old\n' > "${uh}/.local/share/shcl/shcl"
	ln -sfn "${uh}//.local/share/shcl/shcl" "${uh}/.local/bin/shcl"
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${uh}" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --uninstall --yes </dev/null 2>&1 || true)"
	[[ ! -L "${uh}/.local/bin/shcl" ]] || fBad "install.bash --uninstall left a link with a doubled slash in it: ${out@Q}"
	eval "$(sed -n '/^fOnPath()/,/^}/p' "${repoDir}/install.bash")"
	PATH="/x/home//.local/bin/:/usr/bin" fOnPath /x/home/.local/bin || fBad "install.bash calls a PATH entry with a doubled slash off the PATH"
	PATH="/x/home/.local/bin:/usr/bin:/bin" fOnPath /x/home//.local/bin/ || fBad "install.bash calls the link dir off the PATH when HOME has a trailing slash"

	fTest dfz38 2026112812091225-install-bash-whole-or-nothing
	##	2026112812091225: the binary was swapped before the drop-ins, so a
	##	failure partway left the new binary beside the old version's files, on
	##	a raw mkdir error. A file where code/ goes fails the mkdir, and a
	##	read-only completions/ fails the last copy, after the others are staged.
	for how in file readonly; do
		uh="${ui}/home-half-${how}"; ud="${uh}/.local/share/shcl"
		mkdir -p "${ud}/man" "${ud}/completions" "${uh}/.local/bin"
		printf '#!/bin/sh\necho "shcl v2.0.0"\n' > "${ud}/shcl"; chmod 755 "${ud}/shcl"; ln -s "${ud}/shcl" "${uh}/.local/bin/shcl"
		printf 'old\n' > "${ud}/man/shcl.1"; printf 'old\n' > "${ud}/completions/_shcl"
		if [[ "${how}" == file ]]; then printf 'old\n' > "${ud}/code"; else mkdir "${ud}/code"; printf 'old\n' > "${ud}/code/lib.rs"; chmod 555 "${ud}/completions"; fi
		rc=0
		# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
		out="$(HOME="${uh}" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null 2>&1)" || rc=$?
		chmod 755 "${ud}/completions"
		[[ "${rc}" == 1 && "$(grep -c '^install.bash: ' <<<"${out}")" == 1 && "${out}" == *"install.bash: couldn't install into ${ud}, so nothing there was replaced: "* ]] \
			|| fBad "install.bash stopped partway (${how}) without one plain line: exit ${rc}: ${out@Q}"
		[[ "$("${ud}/shcl" --version)" == "shcl v2.0.0" && "$(cat "${ud}/man/shcl.1" "${ud}/completions/_shcl")" == $'old\nold' ]] \
			|| fBad "install.bash stopped partway (${how}) and left the old install mixed with the new one"
		[[ -z "$(find "${ud}" -name '.*.new')" ]] || fBad "install.bash stopped partway (${how}) and left staged files: $(find "${ud}" -name '.*.new' | tr '\n' ' ')"
		[[ ! -L "${ud}/.shcl.lock" ]] || fBad "install.bash stopped partway (${how}) and left its lock (2026120416572529)"
	done
	uh="${ui}/home-half-file"; ud="${uh}/.local/share/shcl"
	rm -f "${ud}/code"
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${uh}" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null 2>&1 || true)"
	{ cmp -s "${ud}/shcl" "${ui}/rel/shcl-3.0.0-beta1-linux-x86_64" && cmp -s "${ud}/code/lib.rs" "${ui}/x/source/rust/src/lib.rs" && cmp -s "${ud}/completions/_shcl" "${ui}/x/source/completions/_shcl"; } \
		|| fBad "install.bash did not lay down the whole release once the cause was fixed: ${out@Q}"

	fTest dg6n5 2026120416572529-install-bash-one-run-at-a-time
	##	2026120416572529: 2 runs into one target staged under the same names, so one's cp wrote into the file the other was copying or had just moved in, and a binary spliced from 2 releases could stay, at exit 0. A run lays down only while it holds the lock in DEST. A lock naming a live run, or one on another host, stops it before it writes. A killed run's lock, whose PID is gone, is taken over, and a finished run leaves none. The race itself is too slow to run here.
	uh="${ui}/home-lock"; ud="${uh}/.local/share/shcl"
	mkdir -p "${ud}" "${uh}/.local/bin"
	printf '#!/bin/sh\necho "shcl v2.0.0"\n' > "${ud}/shcl"; chmod 755 "${ud}/shcl"; ln -s "${ud}/shcl" "${uh}/.local/bin/shcl"
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	lockHost="$(PATH="${ui}/bin:${PATH}" uname -n)"
	sleep 60 & lockPid=$!
	for who in "pid ${lockPid} on ${lockHost}" "pid ${lockPid} on not-${lockHost}"; do
		ln -sfn "${who}" "${ud}/.shcl.lock"
		rc=0
		# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
		out="$(HOME="${uh}" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null 2>&1)" || rc=$?
		[[ "${rc}" == 1 && "${out}" == *"install.bash: another install into ${ud} is running (${who}), so nothing there was replaced - re-run once it's done, or remove ${ud}/.shcl.lock if nothing is"* ]] \
			|| fBad "install.bash did not stop on a lock naming ${who}: exit ${rc}: ${out@Q}"
		[[ "$("${ud}/shcl" --version)" == "shcl v2.0.0" && ! -e "${ud}/code" && -z "$(find "${ud}" -name '.*.new')" && "$(readlink "${ud}/.shcl.lock")" == "${who}" ]] \
			|| fBad "install.bash wrote into ${ud} or took the lock while another run held it (${who})"
	done
	kill "${lockPid}" 2>/dev/null || true; wait "${lockPid}" 2>/dev/null || true
	ln -sfn "pid ${lockPid} on ${lockHost}" "${ud}/.shcl.lock"
	rc=0
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${uh}" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null 2>&1)" || rc=$?
	{ [[ "${rc}" == 0 ]] && cmp -s "${ud}/shcl" "${ui}/rel/shcl-3.0.0-beta1-linux-x86_64" && cmp -s "${ud}/code/lib.rs" "${ui}/x/source/rust/src/lib.rs"; } \
		|| fBad "install.bash did not take over a lock whose run is gone: exit ${rc}: ${out@Q}"
	[[ ! -e "${ud}/.shcl.lock" && ! -L "${ud}/.shcl.lock" ]] || fBad "install.bash left its lock behind: $(readlink "${ud}/.shcl.lock")"

	fTest df38m 2026110613470322-install-bash-back-to-stable
	##	2026110613470322: after `--release dev`, a plain run put 2.0.0 over the
	##	beta as "updates the existing install", and left the beta's drop-ins,
	##	man page and completions beside it. The stand-in 2.0.0 ships the binary
	##	alone, as the real one does.
	bk="${tmpDir}/backinst"; bh="${bk}/home"; bd="${bh}/.local/share/shcl"
	mkdir -p "${bk}/bin" "${bk}/rel" "${bh}"
	cp "${ui}/bin/openssl" "${ui}/bin/uname" "${bk}/bin/"
	printf '#!/bin/sh\necho "shcl v2.0.0"\n' > "${bk}/rel/shcl-2.0.0-linux-x86_64"
	( cd "${bk}/rel" && sha256sum shcl-2.0.0-linux-x86_64 > "${bk}/sums" )
	printf '[{"tag_name":"v2.0.0","prerelease":false,"draft":false},{"tag_name":"v3.0.0-beta1","prerelease":true,"draft":false}]\n' > "${bk}/rel.json"
	cat > "${bk}/bin/curl" <<-STUB
		#!/bin/sh
		out=""; url=""
		while [ \$# -gt 0 ]; do case "\$1" in -o) out="\$2"; shift 2 ;; -*) shift ;; *) url="\$1"; shift ;; esac; done
		case "\${url}" in
			https://api.github.com/repos/yottacore/shcl/releases*) cp '${bk}/rel.json' "\${out}" ;;
			*/shcl-2.0.0-sha256sums.txt) cp '${bk}/sums' "\${out}" ;;
			*/shcl-2.0.0-sha256sums.txt.sig) : > "\${out}" ;;
			*/shcl-2.0.0-linux-x86_64) cp '${bk}/rel/shcl-2.0.0-linux-x86_64' "\${out}" ;;
			*) exit 22 ;;
		esac
	STUB
	chmod 755 "${bk}/bin/curl"
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	HOME="${bh}" PATH="${ui}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null >/dev/null 2>&1 || true
	[[ -f "${bd}/code/lib.rs" && -f "${bd}/man/shcl.1" ]] || fBad "install.bash --release dev did not lay down the beta to go back from"
	rc=0
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${bh}" PATH="${bk}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --yes </dev/null 2>&1)" || rc=$?
	[[ "${rc}" == 0 && "${out}" == *"shcl 2.0.0 (stable, linux-x86_64) -> ${bd} (replaces the newer 3.0.0-beta1 with an older release)"$'\n'* ]] \
		|| fBad "install.bash does not plan the move back to stable as one: exit ${rc}: ${out@Q}"
	[[ "${out}" == *$'\n'"  note     to keep 3.0.0-beta1, re-run with --release dev"$'\n'* ]] || fBad "install.bash does not say how to keep the beta: ${out@Q}"
	[[ "${out}" == *$'\n'"installed shcl 2.0.0 -> ${bh}/.local/bin/shcl (older than the 3.0.0-beta1 it replaced)"$'\n'* ]] \
		|| fBad "install.bash's receipt does not name the move back: ${out@Q}"
	[[ "${out}" == *$'\n'"note: removed the drop-ins, the man page and completions the 3.0.0-beta1 install had, since this release doesn't include them"$'\n'* ]] \
		|| fBad "install.bash does not say what it removed: ${out@Q}"
	##	2026110915493402: the plan listed the drop-ins, man page and completions
	##	this release doesn't have, and the receipt added the no-payload note to
	##	the one above. The plan names the removal instead.
	[[ "${out}" != *"  drop-ins "* && "${out}" != *"  man page "* && "${out}" != *"  compl. "* && "${out}" != *"signed drop-in payload"* ]] \
		|| fBad "install.bash plans drop-ins for a release without them, or says so twice: ${out@Q}"
	[[ "${out}" == *$'\n'"  removes  the drop-ins in ${bd}/code/, the man page and completions, since this release doesn't include them"$'\n'* ]] \
		|| fBad "install.bash does not plan the removal of the beta's drop-ins: ${out@Q}"
	[[ -e "${bd}/code" || -e "${bd}/man" || -e "${bd}/completions" || -e "${bh}/.local/share/man/man1/shcl.1" || -L "${bh}/.local/share/man/man1/shcl.1" ]] \
		&& fBad "install.bash left the beta's drop-ins, man page or completions beside 2.0.0"
	cmp -s "${bd}/shcl" "${bk}/rel/shcl-2.0.0-linux-x86_64" || fBad "install.bash did not put 2.0.0 in place"
	##	The same run again is an update, with nothing to remove.
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${bh}" PATH="${bk}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --yes </dev/null 2>&1 || true)"
	[[ "${out}" == *"(updates the existing install)"* && "${out}" != *"older"* && "${out}" != *"removed"* ]] \
		|| fBad "install.bash calls a rerun of the same version a move back: ${out@Q}"
	[[ "${out}" != *"  removes "* && "${out}" == *$'\n'"note: this release doesn't have a signed drop-in payload, so ${bd}/code was skipped"* ]] \
		|| fBad "install.bash rerun without drop-ins plans a removal, or doesn't say the payload is missing: ${out@Q}"

	fTest dgabn 2026120709560170-install-bash-stale-reading
	##	2026120709560170: a reinstall of 2.0.0 read 2.0.0 installed before its download, and a dev run finished inside that download. The reinstall then kept beta1's drop-ins, man page and completions beside its 2.0.0 binary as files of its own version, said the drop-ins were skipped, at exit 0, and a plain rerun kept them too. A run whose reading no longer holds once it has the lock stops before it writes. The stand-in curl runs the dev install whole while it hands over the 2.0.0 binary, so the overlap needs no timing.
	mkdir -p "${bk}/slow"
	cp "${bk}/bin/openssl" "${bk}/bin/uname" "${bk}/slow/"
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	cat > "${bk}/slow/curl" <<-STUB
		#!/bin/sh
		for a in "\$@"; do case "\${a}" in */shcl-2.0.0-linux-x86_64) HOME='${bh}' PATH='${ui}/bin:${PATH}' bash '${repoDir}/install.bash' --release dev --yes </dev/null >/dev/null 2>&1 ;; esac; done
		exec '${bk}/bin/curl' "\$@"
	STUB
	chmod 755 "${bk}/slow/curl"
	cmp -s "${bd}/shcl" "${bk}/rel/shcl-2.0.0-linux-x86_64" && [[ ! -e "${bd}/code" ]] || fBad "the row above did not leave 2.0.0 alone to start from"
	rc=0
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${bh}" PATH="${bk}/slow:${PATH}" setsid -w bash "${repoDir}/install.bash" --yes </dev/null 2>&1)" || rc=$?
	[[ "${rc}" == 1 && "${out}" == *"install.bash: the install in ${bd} changed after this run read it (2.0.0 then, 3.0.0-beta1 now), so nothing there was replaced - re-run for a plan that matches what's there"* ]] \
		|| fBad "install.bash did not stop on an install that changed after it read it: exit ${rc}: ${out@Q}"
	{ cmp -s "${bd}/shcl" "${ui}/rel/shcl-3.0.0-beta1-linux-x86_64" && cmp -s "${bd}/code/lib.rs" "${ui}/x/source/rust/src/lib.rs" && [[ -f "${bd}/man/shcl.1" ]]; } \
		|| fBad "install.bash did not leave the dev run's release whole: $(cat "${bd}/shcl"; ls -A "${bd}")"
	[[ ! -e "${bd}/.shcl.lock" && ! -L "${bd}/.shcl.lock" && -z "$(find "${bd}" -name '.*.new')" ]] || fBad "install.bash left its lock or a staged file after stopping"
	##	The rerun reads beta1 and goes back to 2.0.0, as when the 2 runs go one after the other.
	rc=0
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${bh}" PATH="${bk}/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --yes </dev/null 2>&1)" || rc=$?
	{ [[ "${rc}" == 0 ]] && cmp -s "${bd}/shcl" "${bk}/rel/shcl-2.0.0-linux-x86_64" && [[ ! -e "${bd}/code" && ! -e "${bd}/man" && ! -e "${bd}/completions" ]]; } \
		|| fBad "install.bash's rerun after the stop did not end on 2.0.0 whole: exit ${rc}: ${out@Q}"
else
	fTestSkipBlock
fi

fTest ddgew 20261004-install-bash-release-without-platform
##	A release from before a platform got its binary is named as such, from the
##	signed sums, and the binary is never fetched. openssl is stubbed, since the
##	real signing key is not here, and only the verify step reaches it.
if fHave setsid; then
	mkdir -p "${tmpDir}/nobin/bin" "${tmpDir}/nobin/home"
	printf '[{"tag_name":"v3.0.0-beta1","prerelease":true,"draft":false}]\n' > "${tmpDir}/nobin/rel.json"
	printf 'abc  shcl-3.0.0-beta1-linux-x86_64\n' > "${tmpDir}/nobin/sums"
	: > "${tmpDir}/nobin/fetched"
	cat > "${tmpDir}/nobin/bin/curl" <<-STUB
		#!/bin/sh
		out=""; url=""
		while [ \$# -gt 0 ]; do case "\$1" in -o) out="\$2"; shift 2 ;; -*) shift ;; *) url="\$1"; shift ;; esac; done
		echo "\${url}" >> '${tmpDir}/nobin/fetched'
		case "\${url}" in
			https://api.github.com/repos/yottacore/shcl/releases*) cp '${tmpDir}/nobin/rel.json' "\${out}" ;;
			*/shcl-3.0.0-beta1-sha256sums.txt) cp '${tmpDir}/nobin/sums' "\${out}" ;;
			*/shcl-3.0.0-beta1-sha256sums.txt.sig) : > "\${out}" ;;
			*) exit 22 ;;
		esac
	STUB
	printf '#!/bin/sh\nexit 0\n' > "${tmpDir}/nobin/bin/openssl"
	# shellcheck disable=SC2016  ## the stub's own $1
	printf '#!/bin/sh\ncase "$1" in -s) echo FreeBSD ;; -m) echo amd64 ;; *) echo FreeBSD ;; esac\n' > "${tmpDir}/nobin/bin/uname"
	chmod 755 "${tmpDir}/nobin/bin/curl" "${tmpDir}/nobin/bin/openssl" "${tmpDir}/nobin/bin/uname"
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	out="$(HOME="${tmpDir}/nobin/home" PATH="${tmpDir}/nobin/bin:${PATH}" setsid -w bash "${repoDir}/install.bash" --release dev --yes </dev/null 2>&1 || true)"
	[[ "${out}" == *"release v3.0.0-beta1 doesn't have a freebsd-x86_64 binary"* ]] || fBad "install.bash does not say the release lacks this platform's binary: ${out@Q}"
	grep -q 'freebsd-x86_64$' "${tmpDir}/nobin/fetched" && fBad "install.bash fetched a binary the sums file does not list: $(cat "${tmpDir}/nobin/fetched")"
	[[ -e "${tmpDir}/nobin/home/.local/share/shcl" ]] && fBad "install.bash laid something down for a release with no binary"
else
	fTestSkip
fi

fTest dd5gx 20260830-7-sums-lookup-missing-entry
##	20260830 item 7: a lookup in the sums file that matched nothing failed its
##	substitution under pipefail, and the script ended with no message before
##	the check that says what is missing. A release with no drop-ins has to get
##	as far as its binary-only note. The two lookups are lifted by text. The
##	unguarded-grep scan further down holds every other one.
lookups="$(grep -E '^want(_src)?="\$\(grep ' "${repoDir}/install.bash" || true)"
if [[ "$(grep -c . <<<"${lookups}")" != 2 ]]; then
	fBad "install.bash's sums lookups are not the two lines this row lifts: ${lookups@Q}"
else
	mkdir -p "${tmpDir}/lookup"; printf 'abc  shcl-9.9.9-other\n' > "${tmpDir}/lookup/sums"
	# shellcheck disable=SC2016  ## the inner shell's own variables
	out="$(tmp="${tmpDir}/lookup" asset=shcl-9.9.9-linux-x86_64 dropins=shcl-9.9.9-dropins.tar.gz bash -c 'set -euo pipefail; eval "$1"; echo "reached [${want}] [${want_src}]"' _ "${lookups}" 2>&1 || true)"
	[[ "${out}" == "reached [] []" ]] || fBad "install.bash ends with no message on a sums file missing an entry: ${out@Q}"
fi

fTest dbzq9 install-ps1-channel-pick
if fHave pwsh; then
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		sed -n '/^\tfunction Select-ReleaseTag/,/^\t}/p' "${repoDir}/install.ps1"
		echo "\$rel = Get-Content '${tmpDir}/rel.json' -Raw | ConvertFrom-Json"
		echo 'Write-Output ("stable=" + (Select-ReleaseTag stable $rel).tag_name)'
		echo 'Write-Output ("dev=" + (Select-ReleaseTag dev $rel).tag_name)'
	} > "${tmpDir}/pick.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/pick.ps1" 2>&1 || true)"
	[[ "${out}" == *"stable=v2.0.0"* ]]        || fBad "install.ps1 stable channel: ${out@Q}"
	[[ "${out}" == *"dev=v2.1.0-alpha.10"* ]]  || fBad "install.ps1 dev channel: ${out@Q}"
else
	fTestSkip
fi
##	2026112812083260: install.ps1 compared the suffix as culture text, where '.' sorts before a digit, so v3.0.0-beta1 outranked the dotted v3.0.0-beta.2 and beta.10, and Test-OlderVersion called beta.2 the older. Both installers must give sort -V's order, beta1 < beta.2 < beta.10 < rc1 < the final, with the dotted and undotted forms side by side.
printf '[{"tag_name":"v3.0.0-beta.10","prerelease":true,"draft":false},{"tag_name":"v3.0.0-beta1","prerelease":true,"draft":false},{"tag_name":"v2.0.0","prerelease":false,"draft":false},{"tag_name":"v3.0.0-beta.2","prerelease":true,"draft":false}]\n' > "${tmpDir}/rel-dot.json"
sed 's/"v3.0.0-beta.10"/"v3.0.0-rc1"/' "${tmpDir}/rel-dot.json" > "${tmpDir}/rel-rc.json"
printf '[{"tag_name":"v3.0.0-beta1","prerelease":true,"draft":false},{"tag_name":"v3.0.0-beta.2","prerelease":true,"draft":false}]\n' > "${tmpDir}/rel-two.json"
dotWant="dev=v3.0.0-beta.10 rc=v3.0.0-rc1 two=v3.0.0-beta.2 stable=v2.0.0 older"
dotOrder=(3.0.0-beta1 3.0.0-beta.2 3.0.0-beta.10 3.0.0-rc1 3.0.0)
eval "$(sed -n '/^fPickTag()/,/^}/p;/^fIsOlder()/,/^}/p' "${repoDir}/install.bash")"
out="dev=$(fPickTag dev "${tmpDir}/rel-dot.json") rc=$(fPickTag dev "${tmpDir}/rel-rc.json") two=$(fPickTag stable "${tmpDir}/rel-two.json") stable=$(fPickTag stable "${tmpDir}/rel-dot.json") older"
for ((i = 0; i < ${#dotOrder[@]}; i++)); do for ((j = 0; j < ${#dotOrder[@]}; j++)); do
	fIsOlder "${dotOrder[i]}" "${dotOrder[j]}" && out+=" ${i}<${j}"
done; done
dotOlder=""; for ((i = 0; i < ${#dotOrder[@]}; i++)); do for ((j = i + 1; j < ${#dotOrder[@]}; j++)); do dotOlder+=" ${i}<${j}"; done; done
[[ "${out}" == "${dotWant}${dotOlder}" ]] || fBad "install.bash ranks dotted and undotted pre-releases out of order: ${out@Q}"
if fHave pwsh; then
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Select-ReleaseTag/,/^\t}/p;/^\tfunction Test-OlderVersion/,/^\t}/p' "${repoDir}/install.ps1"
		echo "function Get-Rel([string]\$f) { Get-Content \$f -Raw | ConvertFrom-Json }"
		echo "\$out = 'dev=' + (Select-ReleaseTag dev (Get-Rel '${tmpDir}/rel-dot.json')).tag_name + ' rc=' + (Select-ReleaseTag dev (Get-Rel '${tmpDir}/rel-rc.json')).tag_name + ' two=' + (Select-ReleaseTag stable (Get-Rel '${tmpDir}/rel-two.json')).tag_name + ' stable=' + (Select-ReleaseTag stable (Get-Rel '${tmpDir}/rel-dot.json')).tag_name + ' older'"
		echo "\$order = '${dotOrder[*]}' -split ' '"
		echo 'for ($i = 0; $i -lt $order.Count; $i++) { for ($j = 0; $j -lt $order.Count; $j++) { if (Test-OlderVersion -Older $order[$i] -Newer $order[$j]) { $out += " $i<$j" } } }'
		echo 'Write-Output $out'
	} > "${tmpDir}/pickdot.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/pickdot.ps1" 2>&1 || true)"
	[[ "${out}" == "${dotWant}${dotOlder}" ]] || fBad "install.ps1 ranks dotted and undotted pre-releases out of order: ${out@Q}"
fi

fTest df0am 2026110613470318-tag-filter-anchored
##	2026110613470318: the vX.Y.Z filter wasn't anchored at the end, so
##	install.bash took `v2.0.0x` over v2.0.0 and install.ps1 threw on it. A
##	longer tag holding the wanted one, and junk after a pre-release, both drop.
cat > "${tmpDir}/rel-tail.json" <<'JSON'
[
  { "tag_name": "v2.0.0x", "draft": false, "prerelease": false },
  { "tag_name": "v2.0.0", "draft": false, "prerelease": false },
  { "tag_name": "v2.0.1.4", "draft": false, "prerelease": false },
  { "tag_name": "v2.0.1+build", "draft": false, "prerelease": false },
  { "tag_name": "v3.0.0-beta1 x", "draft": false, "prerelease": true },
  { "tag_name": "v3.0.0-beta1", "draft": false, "prerelease": true }
]
JSON
out="$(fPickTag stable "${tmpDir}/rel-tail.json")"
[[ "${out}" == "v2.0.0" ]] || fBad "install.bash stable channel took an unanchored tag: ${out@Q}, want v2.0.0"
out="$(fPickTag dev "${tmpDir}/rel-tail.json")"
[[ "${out}" == "v3.0.0-beta1" ]] || fBad "install.bash dev channel took an unanchored tag: ${out@Q}, want v3.0.0-beta1"
if fHave pwsh; then
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Select-ReleaseTag/,/^\t}/p' "${repoDir}/install.ps1"
		echo "\$rel = Get-Content '${tmpDir}/rel-tail.json' -Raw | ConvertFrom-Json"
		echo 'Write-Output ("stable=" + (Select-ReleaseTag stable $rel).tag_name)'
		echo 'Write-Output ("dev=" + (Select-ReleaseTag dev $rel).tag_name)'
	} > "${tmpDir}/picktail.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/picktail.ps1" 2>&1 || true)"
	[[ "${out}" == "stable=v2.0.0"$'\n'"dev=v3.0.0-beta1" ]] || fBad "install.ps1 took an unanchored tag: ${out@Q}"
fi

fTest dd2f5 20260924c-idea7-stable-falls-back-to-prerelease
##	20260924c idea 7: stable is the default channel, so with no full release at
##	all it takes the newest pre-release rather than finding nothing.
cat > "${tmpDir}/rel-pre.json" <<'JSON'
[
  { "tag_name": "v3.0.0-beta2", "draft": true, "prerelease": true },
  { "tag_name": "v3.0.0-beta1", "draft": false, "prerelease": true },
  { "tag_name": "v3.0.0-alpha.9", "draft": false, "prerelease": true }
]
JSON
out="$(fPickTag stable "${tmpDir}/rel-pre.json")"
[[ "${out}" == "v3.0.0-beta1" ]] || fBad "install.bash stable channel with no full release picked ${out@Q}, want v3.0.0-beta1"
if fHave pwsh; then
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		sed -n '/^\tfunction Select-ReleaseTag/,/^\t}/p' "${repoDir}/install.ps1"
		echo "\$rel = Get-Content '${tmpDir}/rel-pre.json' -Raw | ConvertFrom-Json"
		echo 'Write-Output ("stable=" + (Select-ReleaseTag stable $rel).tag_name)'
	} > "${tmpDir}/pickpre.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/pickpre.ps1" 2>&1 || true)"
	[[ "${out}" == *"stable=v3.0.0-beta1"* ]] || fBad "install.ps1 stable channel with no full release: ${out@Q}"

	fTest dd2f6 20260924c-idea5-install-ps1-target-probe
	##	20260924c idea 5: a read-only target, or a shcl.exe held open, failed
	##	after the download with raw exception text. Both are asked first now.
	mkdir -p "${tmpDir}/itarget/ro" "${tmpDir}/itarget/rw"
	: > "${tmpDir}/itarget/rw/shcl.exe"
	chmod 555 "${tmpDir}/itarget/ro"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		sed -n '/^\tfunction Test-InstallTarget/,/^\t}/p' "${repoDir}/install.ps1"
		echo "Write-Output (\"rw=[\" + (Test-InstallTarget -Dest '${tmpDir}/itarget/rw') + ']')"
		echo "Write-Output (\"ro=[\" + (Test-InstallTarget -Dest '${tmpDir}/itarget/ro/Shcl') + ']')"
		echo "\$held = [IO.File]::Open('${tmpDir}/itarget/rw/shcl.exe', 'Open', 'ReadWrite', 'None')"
		echo "Write-Output (\"held=[\" + (Test-InstallTarget -Dest '${tmpDir}/itarget/rw') + ']')"
		echo '$held.Dispose()'
	} > "${tmpDir}/itarget.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/itarget.ps1" 2>&1 || true)"
	chmod 755 "${tmpDir}/itarget/ro"
	[[ "${out}" == *"rw=[]"* ]] || fBad "install.ps1 refused a writable target: ${out@Q}"
	if ((EUID != 0)); then
		[[ "${out}" == *"ro=[can't write"*"isn't writable]"* ]] || fBad "install.ps1 did not see a read-only target before the download: ${out@Q}"
	fi
	[[ "${out}" == *"held=[can't replace"*"in use"* ]] || fBad "install.ps1 did not see a shcl.exe held open: ${out@Q}"
else
	fTestSkipBlock
fi

fTest dc47c 20260901b-34-install-ps1-windows-only-paths
##	20260901b item 34, both windows-only and neither reachable from a linux
##	pwsh: a 32-bit host reads Program Files (x86) out of ProgramFiles, and
##	Windows PowerShell 5.1 turns a native command's stderr into error records
##	under `2>&1`, which the script's own Stop preference then throws on. The
##	first is an expression a linux pwsh can evaluate; the second is source
##	order, the way the smoke-run placement below is.
# shellcheck disable=SC2016  ## PowerShell's own $variable, matched literally
pfLine="$( { grep -F 'programFiles = if ($env:ProgramW6432)' "${repoDir}/install.ps1" || true; } | head -n1)"
if [[ -z "${pfLine}" ]]; then
	fBad "install.ps1 reads ProgramFiles without asking for the 64-bit one"
elif fHave pwsh; then
	#  shellcheck disable=2016  ## PowerShell's own $variables.
	{
		echo '$env:ProgramFiles = "C:\Program Files (x86)"'
		echo '$env:ProgramW6432 = "C:\Program Files"'
		printf '%s\n' "${pfLine}"
		echo 'Write-Output ("wow=" + $programFiles)'
		echo 'Remove-Item Env:ProgramW6432'
		printf '%s\n' "${pfLine}"
		echo 'Write-Output ("plain=" + $programFiles)'
	} > "${tmpDir}/pf.ps1"
	out="$(pwsh -NoProfile -File "${tmpDir}/pf.ps1" 2>&1 || true)"
	[[ "${out}" == *'wow=C:\Program Files'* && "${out}" != *'wow=C:\Program Files (x86)'* ]] \
		|| fBad "install.ps1 puts a 64-bit install under the x86 program files: ${out@Q}"
	[[ "${out}" == *'plain=C:\Program Files (x86)'* ]] \
		|| fBad "install.ps1 ignores ProgramFiles where there is no 64-bit one: ${out@Q}"
fi
fTest dc47h 20260901b-38-setup-uninstaller-first
##	20260901b item 38: the setup .exe writes the same directory and registers
##	itself with Add/Remove Programs, so deleting its files from here left that
##	entry pointing at nothing. Windows-only, so the check is source order.
setupTest="$( { grep -n "uninstall.exe'" "${repoDir}/install.ps1" || true; } | head -n1 | cut -d: -f1)"
setupWipe="$( { grep -n "Remove-ShclFile -Dest \$dest" "${repoDir}/install.ps1" || true; } | head -n1 | cut -d: -f1)"
if [[ -z "${setupTest}" || -z "${setupWipe}" ]] || ((setupTest >= setupWipe)); then
	fBad "install.ps1 removes a setup install's files without deferring to its uninstaller"
fi
grep -q 'Add/Remove Programs entry still shows the version it installed' "${repoDir}/install.ps1" \
	|| fBad "install.ps1 does not say a setup install's Add/Remove entry goes stale when it writes over one"

fTest dc47d install-ps1-smoke-runs-under-continue
## The preference is set inside Invoke-ShclSmoke, so the function's own scope
## puts it back.
smokeFn="$(sed -n '/^\tfunction Invoke-ShclSmoke/,/^\t}/p' "${repoDir}/install.ps1")"
eapLine="$( { grep -n "ErrorActionPreference = 'Continue'" <<<"${smokeFn}" || true; } | head -n1 | cut -d: -f1)"
smokeRun="$( { grep -n 'version 2>&1' <<<"${smokeFn}" || true; } | head -n1 | cut -d: -f1)"
if [[ -z "${eapLine}" || -z "${smokeRun}" ]] || ((eapLine >= smokeRun)); then
	fBad "install.ps1 runs the smoke test under its own Stop preference, which 5.1 throws on"
fi

fTest dc47e 20260901b-35-rpm-owns-its-directories
##	20260901b item 35: the rpm listed the payload's subdirectories and not their
##	parent, so removing the package left /usr/share/shcl behind. The package
##	read-back lives in package.bash, which only runs at release time; building a
##	stub package here gives it something to fail on every run.
## Through fHave like every other tool here: two defects are pinned by this
## block alone, and a skip nobody saw left the hosted gate without them.
if fHave nfpm && fHave dpkg-deb && fHave rpm; then
	pDir="${tmpDir}/nfpm"
	mkdir -p "${pDir}/payload/code" "${pDir}/payload/man" "${pDir}/payload/doc" "${pDir}/payload/completions"
	printf 'x\n' > "${pDir}/payload/code/lib.rs"
	printf 'x\n' > "${pDir}/payload/doc/copyright"
	printf 'x\n' > "${pDir}/payload/completions/shcl.bash"
	printf 'x\n' > "${pDir}/payload/completions/_shcl"
	printf 'x\n' | gzip -9nc > "${pDir}/payload/man/shcl.1.gz"
	printf 'x\n' | gzip -9nc > "${pDir}/payload/doc/changelog.gz"
	##	20260918b item 40: the rpm required a package named libgcc, which
	##	openSUSE does not have. The stub has a real binary linked to
	##	libgcc_s, the way the x86_64 build is, with the names package.bash
	##	uses, so the read-back can hold them against what rpm generates.
	cp "${cli}" "${pDir}/p"
	eval "$(grep -E '^(deb|rpm)GccDep=' "${repoDir}/cicd/utility/package.bash")"
	[[ -n "${rpmGccDep:-}" ]] || fBad "package.bash names no rpm libgcc dependency"
	sed -e "s|\${SHCL_VERSION}|9.9.9|g" -e "s|\${SHCL_ARCH}|amd64|g" \
	    -e "s|\${SHCL_BIN}|${pDir}/p|g" -e "s|\${SHCL_PAYLOAD}|${pDir}/payload|g" \
	    -e "s|\${SHCL_GLIBC}|2.34|g" -e "s|\${SHCL_DEB_LIBGCC}|\\n      - ${debGccDep:-}|g" -e "s|\${SHCL_RPM_LIBGCC}|\\n      - ${rpmGccDep:-}|g" \
	    "${repoDir}/cicd/packaging/nfpm.yaml" > "${pDir}/nfpm.yaml"
	if nfpm package -f "${pDir}/nfpm.yaml" -p deb -t "${pDir}/p.deb" >/dev/null 2>&1 \
	   && nfpm package -f "${pDir}/nfpm.yaml" -p rpm -t "${pDir}/p.rpm" >/dev/null 2>&1; then
		##	The shipped read-back, run on the stub packages.
		eval "$(sed -n '/^fCheckDeps()/,/^}/p' "${repoDir}/cicd/utility/package.bash")"
		# shellcheck disable=SC2329  ## called from the lifted fCheckDeps
		( fDie(){ echo "shell-regress: $*" >&2; exit 1; }; fCheckDeps "${pDir}/p" 2.34 1 ) \
			|| fBad "the packages do not read back the way package.bash requires"
	else
		fBad "nfpm could not build a package from cicd/packaging/nfpm.yaml"
	fi
	fTest dd5he 20260829-26-packages-reproducible
	##	20260829 item 26: two builds seconds apart gave different packages, from
	##	the staged payload's mtimes and the rpm's build stamp. The shipped script,
	##	twice, a second apart, on a small stand-in binary.
	for r in r1 r2; do
		mkdir -p "${pDir}/${r}"; cp /bin/true "${pDir}/${r}/shcl-9.9.9-linux-x86_64"
		"${repoDir}/cicd/utility/package.bash" "${repoDir}" "${pDir}/${r}" 9.9.9 > "${pDir}/${r}.log" 2>&1 \
			|| fBad "package.bash failed on a stand-in binary: $(tail -n 3 "${pDir}/${r}.log")"
		[[ "${r}" == r1 ]] && sleep 1
	done
	for f in deb rpm; do
		[[ -f "${pDir}/r1/shcl-9.9.9-linux-x86_64.${f}" ]] || { fBad "package.bash built no .${f}"; continue; }
		cmp -s "${pDir}/r1/shcl-9.9.9-linux-x86_64.${f}" "${pDir}/r2/shcl-9.9.9-linux-x86_64.${f}" \
			|| fBad "two builds of the same .${f} a second apart differ"
	done
else
	fTestSkip
fi

fTest der2e 2026110116125875-freebsd-pkg
##	The FreeBSD package is written by package.bash itself, not by a packager,
##	so its layout is held here: two builds a second apart under umask 077 give
##	the same bytes, every file is root's at 644 or the binary at 755, the
##	version has no hyphen, and the read-back refuses a package whose
##	manifests aren't first.
if fHave xz; then
	fbDir="${tmpDir}/fbpkg"
	for r in r1 r2; do
		mkdir -p "${fbDir}/${r}"; cp /bin/true "${fbDir}/${r}/shcl-9.9.9-rc1-freebsd-x86_64"
		( umask 077; "${repoDir}/cicd/utility/package.bash" "${repoDir}" "${fbDir}/${r}" 9.9.9-rc1 ) > "${fbDir}/${r}.log" 2>&1 \
			|| fBad "package.bash failed on a FreeBSD stand-in: $(tail -n 3 "${fbDir}/${r}.log")"
		[[ "${r}" == r1 ]] && sleep 1
	done
	fbPkg="${fbDir}/r1/shcl-9.9.9-rc1-freebsd-x86_64.pkg"
	if [[ -f "${fbPkg}" ]]; then
		cmp -s "${fbPkg}" "${fbDir}/r2/shcl-9.9.9-rc1-freebsd-x86_64.pkg" || fBad "two builds of the same FreeBSD .pkg a second apart differ"
		while read -r perm owner _ _ _ name; do
			want="-rw-r--r--"; [[ "${name}" == /usr/local/bin/shcl ]] && want="-rwxr-xr-x"
			[[ "${perm} ${owner}" == "${want} root/wheel" ]] || fBad "the FreeBSD .pkg has ${name} as ${perm} ${owner}"
		done < <(xz -dc "${fbPkg}" | tar -P -tvf -)
		grep -qF '"version":"9.9.9.rc1"' <(xz -dc "${fbPkg}" | tar -P -xOf - +COMPACT_MANIFEST) \
			|| fBad "the FreeBSD .pkg's version is not 9.9.9.rc1"
		eval "$(sed -n '/^fCheckFreebsdPkg()/,/^}/p' "${repoDir}/cicd/utility/package.bash")"
		# shellcheck disable=SC2329  ## called from the lifted fCheckFreebsdPkg
		( fDie(){ echo "shell-regress: $*" >&2; exit 1; }; fCheckFreebsdPkg "${fbPkg}" ) \
			|| fBad "the shipped FreeBSD .pkg does not read back"
		mkdir -p "${fbDir}/x"; xz -dc "${fbPkg}" | tar -C "${fbDir}/x" -xf - 2>/dev/null
		(cd "${fbDir}/x" && tar -P --transform 's|^usr/|/usr/|' --format=ustar -cf - usr +COMPACT_MANIFEST +MANIFEST) | xz -c > "${fbDir}/late.pkg"
		# shellcheck disable=SC2329  ## called from the lifted fCheckFreebsdPkg
		if ( fDie(){ exit 1; }; fCheckFreebsdPkg "${fbDir}/late.pkg" ); then
			fBad "the FreeBSD .pkg read-back passed a package with its manifests last"
		fi
	else
		fBad "package.bash built no FreeBSD .pkg"
	fi
else
	fTestSkip
fi

fTest dd5hf 20260829-26-dropins-tarball-reproducible
##	The same item's other half: the drop-ins tarball recorded the checkout's
##	mtimes and the local owner, so a fresh clone gave another sum. The tar line
##	comes out of cicd.bash, run once on this tree and once on a copy with new
##	mtimes and the modes a checkout under umask 077 gets (20260926 item 12);
##	the two have to match and name no owner but 0.
tarLine="$(sed -n '/tar --sort=name/,/dropins\.tar\.gz/p' "${repoDir}/cicd/cicd.bash")"
if [[ "${tarLine}" == *"dropins.tar.gz"* ]]; then
	dropFiles="$(sed -n 's/^[[:space:]]*\(source\/[^|]*\)\\$/\1/p' <<<"${tarLine}")"
	mkdir -p "${tmpDir}/dropins/copy" "${tmpDir}/dropins/a" "${tmpDir}/dropins/b"
	# shellcheck disable=SC2086  ## the file list splits on purpose
	(cd "${repoDir}" && cp --parents ${dropFiles} "${tmpDir}/dropins/copy/")
	chmod -R go-rwx "${tmpDir}/dropins/copy"
	fDropins(){   ## fDropins ROOT OUTDIR: the lifted tar line, in a subshell
		# shellcheck disable=SC2034  ## read by the lifted line
		( EXE_NAME=shcl; ver=9.9.9; root="$1"; art_dir="$2"
		  SOURCE_DATE_EPOCH="$(git -C "${repoDir}" log -1 --format=%ct)"; eval "${tarLine}" )
	}
	fDropins "${repoDir}" "${tmpDir}/dropins/a"
	fDropins "${tmpDir}/dropins/copy" "${tmpDir}/dropins/b"
	cmp -s "${tmpDir}/dropins/a/shcl-9.9.9-dropins.tar.gz" "${tmpDir}/dropins/b/shcl-9.9.9-dropins.tar.gz" \
		|| fBad "the drop-ins tarball differs between two checkouts of the same files"
	tarOwners="$(tar -tvzf "${tmpDir}/dropins/a/shcl-9.9.9-dropins.tar.gz" | awk '{print $2}' | sort -u)"
	[[ "${tarOwners}" == "0/0" ]] || fBad "the drop-ins tarball records an owner: ${tarOwners}"
	##	20260928 idea 7: the two builds match under the old tar line too when
	##	this checkout was itself made under umask 077, so the modes are checked
	##	as well: 644, or 755 where git records the file executable.
	while read -r perm _ _ _ _ name; do
		want="-rw-r--r--"
		[[ "$(git -C "${repoDir}" ls-files -s -- "${name}" | cut -c1-6)" == 100755 ]] && want="-rwxr-xr-x"
		[[ "${perm}" == "${want}" ]] || fBad "the drop-ins tarball has ${name} at ${perm}, not ${want}"
	done < <(tar -tvzf "${tmpDir}/dropins/a/shcl-9.9.9-dropins.tar.gz")
else
	fBad "cicd.bash no longer builds the drop-ins tarball with a tar --sort=name line"
fi

fTest dd5hg 20260904-40-no-profiler-in-artifacts
##	20260904 item 40: the profiler never shipping rested on the release command
##	not including the feature flag. package.bash checks the files now, and it
##	runs only at release, so its check runs here on a stub artifact with one of
##	the crate names in it, and on a clean one.
eval "$(sed -n '/^fCheckNoProfiler()/,/^}/p' "${repoDir}/cicd/utility/package.bash")"
if declare -F fCheckNoProfiler >/dev/null; then
	mkdir -p "${tmpDir}/noprof/art" "${tmpDir}/noprof/payload/code"
	printf 'x\n' > "${tmpDir}/noprof/payload/code/lib.rs"
	printf 'ELF\0clean\0' > "${tmpDir}/noprof/art/shcl-1.0.0-linux-x86_64"
	# shellcheck disable=SC2034,SC2329  ## read by, and called from, the lifted fCheckNoProfiler
	( artDir="${tmpDir}/noprof/art"; payload="${tmpDir}/noprof/payload"
	  fDie(){ echo "$*"; exit 1; }; fCheckNoProfiler ) >/dev/null \
		|| fBad "package.bash's profiler check refused a clean artifact"
	printf 'ELF\0%s::ProfilerGuard\0' "ppr""of" > "${tmpDir}/noprof/art/shcl-1.0.0-linux-x86_64"
	# shellcheck disable=SC2034,SC2329
	profOut="$( artDir="${tmpDir}/noprof/art"; payload="${tmpDir}/noprof/payload"
	  fDie(){ echo "$*"; exit 1; }; fCheckNoProfiler )" || true
	[[ "${profOut}" == "shcl-1.0.0-linux-x86_64: has the profiler dependency, which must never ship" ]] \
		|| fBad "package.bash packaged a binary with the profiler: ${profOut@Q}"
else
	fBad "package.bash no longer has fCheckNoProfiler"
fi

fTest dbzq4 20260830b-8-prerelease-nsis-version
##	20260830b item 8: a prerelease version reached NSIS's four-integer version
##	field verbatim, and makensis rejected it under errexit, so the release stage
##	died on the first prerelease cut. A fake .exe is enough - the setup never
##	runs, it only has to build.
if fHave makensis; then
	pkgDir="${tmpDir}/pkg"; mkdir -p "${pkgDir}"
	: > "${pkgDir}/shcl-2.1.0-alpha.1-windows-x86_64.exe"
	if "${repoDir}/cicd/utility/package.bash" "${repoDir}" "${pkgDir}" "2.1.0-alpha.1" > "${tmpDir}/pkg.log" 2>&1; then
		[[ -f "${pkgDir}/shcl-2.1.0-alpha.1-windows-x86_64-setup.exe" ]] \
			|| fBad "packaging a prerelease built no setup: $(cat "${tmpDir}/pkg.log")"
	else
		fBad "packaging a prerelease failed: $(cat "${tmpDir}/pkg.log")"
	fi
	fTest dct5b 20260918-13-nsis-uninstall-names-files
	##	20260918 item 13: the uninstaller deleted code\*.* and scripts\*.*, so a
	##	file someone else kept there went too. What makensis compiles into it
	##	has to name each payload file, through the list package.bash writes,
	##	and hold no wildcard. The retired wrappers an older setup left in
	##	scripts\ are named outright.
	nsiPay="${tmpDir}/nsipay"; mkdir -p "${nsiPay}/code"
	: > "${nsiPay}/code/lib.rs"; : > "${tmpDir}/fake.exe"
	eval "$(sed -n '/^fUninstallList()/,/^}/p' "${repoDir}/cicd/utility/package.bash")"
	if declare -F fUninstallList >/dev/null; then
		fUninstallList "${nsiPay}" > "${tmpDir}/uninstall.nsh"
		nsiOut="$(makensis -V4 -DVERSION=1.0.0 -DVERQUAD=1.0.0.0 -DSRCEXE="${tmpDir}/fake.exe" -DPAYLOAD="${nsiPay}" \
			-DOUTFILE="${tmpDir}/un-setup.exe" -DUNINSTLIST="${tmpDir}/uninstall.nsh" "${repoDir}/cicd/packaging/shcl.nsi" 2>&1 || true)"
		# shellcheck disable=SC2016  ## $INSTDIR is NSIS's, not the shell's
		if ! grep -qF 'Delete: "$INSTDIR\code\lib.rs"' <<<"${nsiOut}" || ! grep -qF 'Delete: "$INSTDIR\scripts\shcl.ps1"' <<<"${nsiOut}"; then
			fBad "the setup's uninstaller does not name each payload file: $(grep -E '^Delete' <<<"${nsiOut}" | tr '\n' ' ' || true)"
		fi
		if grep -qE '^Delete: .*\*' <<<"${nsiOut}"; then
			fBad "the setup's uninstaller deletes by wildcard: $(grep -E '^Delete: .*\*' <<<"${nsiOut}" | tr '\n' ' ' || true)"
		fi
	else
		fBad "package.bash no longer has fUninstallList, which the setup's uninstall list comes from"
	fi
else
	echo "shell-regress: makensis not installed - packaging row skipped"
	fTestSkipBlock
fi

fTest dc0an comparison-worker-arguments
##	The comparison worker: a bad ITERS used to be a traceback, and a zero one
##	raised while formatting a time that was never taken. The listing must also
##	survive a loader failing some way other than a missing import, and must not
##	grow a duplicate search-path entry per call.
worker="${repoDir}/cicd/utility/comparison/pyworker.py"
if [[ -f "${worker}" ]]; then
	: > "${tmpDir}/w.shcl"
	printf 'a: 1\n' > "${tmpDir}/w.shcl"
	for bad in abc 0 -1; do
		out="$(python3 "${worker}" shcl "${tmpDir}/w.shcl" "${bad}" 2>&1)" && rc=0 || rc=$?
		((rc == 2)) || fBad "pyworker.py ITERS=${bad}: exit ${rc}, expected 2"
		[[ "${out}" == usage:* ]] || fBad "pyworker.py ITERS=${bad} did not print the usage line: ${out}"
	done
	## Its own loader is called once per listed entry, so a path pushed per call
	## shows up as a duplicate after two.
	dups="$(python3 - "${worker}" <<'PYEOF'
import runpy, sys
path = sys.argv[1]
mod = runpy.run_path(path)
before = list(sys.path)
mod["load_shcl"](); mod["load_shcl"]()
print(len(sys.path) - len(before))
PYEOF
)"
	[[ "${dups}" == "1" ]] || fBad "pyworker.py load_shcl added ${dups} path entries over two calls, expected 1"
	## 20260909 item 61: lxml's parser wants bytes where every other loader here
	## wants text, and the encode used to sit inside the timed parse - about 28%
	## on a 7 MB document, charged to lxml. A loader's fourth element prepares the
	## source once, before the clock starts, and the parse must see that.
	prep="$(python3 - "${worker}" "${tmpDir}/w.shcl" <<'PYEOF'
import contextlib, io, runpy, sys
mod = runpy.run_path(sys.argv[1])
seen = []
def parse(x):
	seen.append(x)
	return x
mod["ENTRIES"]["probe"] = (lambda: ("v", parse, None, lambda t: ("PREPARED", t)), "x", "x", "x", "x")
with contextlib.redirect_stdout(io.StringIO()):
	mod["run"]("probe", sys.argv[2], 2)
ok = bool(seen) and all(isinstance(x, tuple) and x[0] == "PREPARED" for x in seen)
print("ok" if ok else "raw")
PYEOF
)"
	[[ "${prep}" == "ok" ]] || fBad "pyworker.py run() hands the parser the file text, not what the loader prepared"
	## 20260920b item 17: a document with a line the parse could not take was
	## timed as though it had read whole, where the Rust half refuses it.
	printf 'a: 1\nb\nc: 2\n' > "${tmpDir}/wbad.shcl"
	rc=0; out="$(python3 "${worker}" shcl "${tmpDir}/wbad.shcl" 1 2>&1)" || rc=$?
	[[ "${rc}" == 0 && "${out}" == "failed=1 diagnostics, 0 lines lost" ]] || fBad "pyworker.py timed a partial parse (exit ${rc}): ${out@Q}"
else
	fBad "cicd/utility/comparison/pyworker.py is gone, so its rows check nothing"
fi

fTest dcrtj 20260909-61-demo-output-order
##	20260909 item 61: the demo captured stdout and stderr separately and stuck
##	one after the other, so every stderr line ended up under every stdout line -
##	an order no terminal produces. The two share a pipe now.
gif="${repoDir}/cicd/utility/gen-demo-gif.py"
if [[ -f "${gif}" ]] && python3 -c 'import PIL' 2>/dev/null; then
	merged="$(python3 - "${gif}" <<'PYEOF'
import runpy, sys
mod = runpy.run_path(sys.argv[1])
step = {"show": "x", "run": "echo one; echo TWO >&2; echo three"}
print("|".join(mod["fRunStep"](step, "shcl", "/bin/true")))
PYEOF
)"
	[[ "${merged}" == "one|TWO|three" ]] || fBad "gen-demo-gif.py does not render a step's output in emission order: ${merged}"

	fTest dd5hh 20260718-17-demo-stops-on-step-exit
	##	20260718 item 17: a step that failed rendered its error text into the gif,
	##	and the pipeline published it. An unexpected exit has to stop the render,
	##	and one the step asks for with expect_exit has to go through.
	stepExit="$(python3 - "${gif}" 2>&1 <<'PYEOF'
import runpy, sys
mod = runpy.run_path(sys.argv[1])
try:
	mod["fRunStep"]({"show": "x", "run": "echo oops; exit 3"}, "shcl", "/bin/true")
	print("rendered")
except SystemExit as e:
	print(f"exit {e.code}")
print("|".join(mod["fRunStep"]({"show": "x", "run": "echo oops; exit 3", "expect_exit": 3}, "shcl", "/bin/true")))
PYEOF
)" || true
	[[ "${stepExit}" == *"step exited 3, expected 0"*$'\n'"exit 2"$'\n'"oops" ]] \
		|| fBad "gen-demo-gif.py did not stop on an unexpected step exit, or refused an expected one: ${stepExit@Q}"

	fTest dcvej 20260918b-62-demo-matches-the-gif
	##	20260918b item 62: the committed gif showed output the CLI no longer
	##	printed - an E014 wording two rounds old, and a `check` missing its
	##	explain line - because the gif stage is the one the release gate skips
	##	(--no-gif), so nothing held the two together. The gif shows whatever
	##	fRunStep captures, so capturing it here and comparing it with a golden
	##	says the gif is stale the day the output changes.
	demoGot="$(cd "${repoDir}" && python3 - "${gif}" "${repoDir}/cicd/demo-scenario.toml" "${cli}" <<'DEMOEOF'
import runpy, sys, tomllib
mod = runpy.run_path(sys.argv[1])
with open(sys.argv[2], "rb") as fh:
	sc = tomllib.load(fh)
prog = sc.get("prog", "shcl")
lines = []
for step in sc.get("step", []):
	lines.append("$ " + step["show"].replace("{prog}", prog))
	lines += mod["fRunStep"](step, prog, sys.argv[3])
print("\n".join(lines))
DEMOEOF
)"
	if [[ "${demoGot}" != "$(cat "${repoDir}/cicd/demo/expected.txt")" ]]; then
		fBad "the demo steps no longer print what assets/demo.gif shows; rerender the gif (cicd.bash gif stage, or gen-demo-gif.py) and refresh cicd/demo/expected.txt"
	fi
elif [[ -n "${SHCL_GATE_STRICT:-}" ]]; then
	fBad "the demo output order cannot be checked here, and the gate requires it"
else
	echo "shell-regress: skipping the demo output order (no Pillow here)"
	echo shell-regress >> "${SHCL_GATE_SKIPS:-/dev/null}"
	fTestSkipBlock
fi

fTest dc7gq 20260904-26-perf-gate-stub-clis
##	20260904 item 26: perf-gate's exit-code and line-count checks had never been
##	fed a CLI that does no work, so deleting them changed nothing. Two stubs:
##	one that prints nothing and one that exits wrong.
mkdir -p "${tmpDir}/stubs"
printf '#!/usr/bin/env bash\nexit 0\n' > "${tmpDir}/stubs/quiet"
printf '#!/usr/bin/env bash\necho x\nexit 1\n' > "${tmpDir}/stubs/wrong"
chmod +x "${tmpDir}/stubs/quiet" "${tmpDir}/stubs/wrong"
out="$(bash "${repoDir}/cicd/utility/perf-gate.bash" --keys 500 "quiet|${tmpDir}/stubs/quiet" 2>&1 || true)"
[[ "${out}" == *"printed 0 line(s)"* ]] || fBad "perf-gate accepted a CLI that printed nothing: $(tail -n 2 <<<"${out}")"
out="$(bash "${repoDir}/cicd/utility/perf-gate.bash" --keys 500 "wrong|${tmpDir}/stubs/wrong" 2>&1 || true)"
[[ "${out}" == *"did not do the work"* ]] || fBad "perf-gate accepted a CLI that exited wrong: $(tail -n 2 <<<"${out}")"

fTest dcwg7 20260920-2-gate-runs-the-cross-checks
##	20260920 item 2: the cross checks sat inside the release-build branch, and
##	the gate empties the release command, so the one run that decides whether a
##	commit reaches main compiled none of them for a month. Driven rather than
##	grepped: a throwaway repo holding the real engine, a config with every stage
##	empty, and a cross check that touches a marker file.
stubDir="${tmpDir}/cicd-stub"
mkdir -p "${stubDir}/cicd/utility/include"
cp "${repoDir}/cicd/cicd.bash" "${stubDir}/cicd/"
cp "${repoDir}/cicd/utility/include/gfs-rotate.bash" "${repoDir}/cicd/utility/include/frozen-tree.bash" "${repoDir}/cicd/utility/include/stop-descendants.bash" "${repoDir}/cicd/utility/include/safe-rm.bash" "${repoDir}/cicd/utility/include/cpu-cap.bash" "${repoDir}/cicd/utility/include/mem-cap.bash" "${stubDir}/cicd/utility/include/"
cp "${repoDir}/cicd/utility/green-tree.bash" "${stubDir}/cicd/utility/"
cat > "${stubDir}/cicd/config.bash" <<'EOF'
APP_NAME="stub"; EXE_NAME="stub"; VERSION_MANIFEST="Cargo.toml"; LINT_LOG_DIR=""
FMT_CMD=(); FMT_CHECK_CMD=(); BUILD_CMD=(); LINT_CMD=(); TEST_CMD=()
SHELLCHECK_TARGETS=(); BINDING_CLIS=(); LARGEDOC_MIB=0
PROFILE_ENABLE=0; GIF_ENABLE=0; GIT_PUBLISH=(); DOGFOOD_FIXED_DESTS=()
RELEASE_NATIVE_CMD=(); RELEASE_NATIVE_BIN=""; RELEASE_NATIVE_OSARCH="x"
CROSS_TARGETS=(); RELEASE_ARTIFACT_DIR=""
CROSS_CHECKS=( "marker|touch \"${SHCL_STUB_MARKER}\"${SHCL_STUB_FAIL:+; false}" )
EOF
(
	cd "${stubDir}"
	git init -q -b main .
	printf 'x\n' > f
	git add -A
	git -c user.email=stub@example.invalid -c user.name=stub commit -qm stub
) || fBad "could not stand up the cicd stub repo"
export SHCL_STUB_MARKER="${stubDir}/marker"
##	The gate run has to compile them.
rm -f "${SHCL_STUB_MARKER}"
if ( cd "${stubDir}" && bash cicd/cicd.bash --merge-gate --no-container ) > "${tmpDir}/stub-ci.log" 2>&1; then
	[[ -f "${SHCL_STUB_MARKER}" ]] || fBad "cicd.bash --merge-gate ran no cross check"
else
	fBad "cicd.bash --merge-gate failed on the stub repo: $(tail -n 3 "${tmpDir}/stub-ci.log")"
fi
##	And a failing one has to stop the run, or running them buys nothing.
rm -f "${SHCL_STUB_MARKER}"
if ( export SHCL_STUB_FAIL=1; cd "${stubDir}" && bash cicd/cicd.bash --merge-gate --no-container ) > "${tmpDir}/stub-fail.log" 2>&1; then
	fBad "cicd.bash --merge-gate passed with a failing cross check"
fi
grep -q 'cross check failed: marker' "${tmpDir}/stub-fail.log" \
	|| fBad "cicd.bash did not name the cross check that failed"
##	--no-cross drops the checks with the targets: it is what a box without the
##	cross toolchains passes, and mingw is one of them.
rm -f "${SHCL_STUB_MARKER}"
( cd "${stubDir}" && bash cicd/cicd.bash --merge-gate --no-cross --no-container ) > "${tmpDir}/stub-nocross.log" 2>&1 \
	|| fBad "cicd.bash --merge-gate --no-cross failed on the stub repo"
if [[ -f "${SHCL_STUB_MARKER}" ]]; then fBad "--no-cross ran a cross check anyway"; fi
unset SHCL_STUB_MARKER

fTest dc7gr 20260904-26-installers-compared-after-publish
##	20260904 item 26: the installers ship from main, so cicd.bash compares them
##	against origin/main after a dev publish. The line has to be there.
grep -qF -- 'git diff --stat origin/main -- install.bash install.ps1 install-dev.bash' "${repoDir}/cicd/cicd.bash" || fBad "cicd.bash no longer compares the installers against origin/main after a publish"

fTest dd51q pin-drift-quoted-commands
##	The pin drift warning ran each pin's command from an unquoted expansion, so
##	a quoted argument arrived with its quotes as text and the PSScriptAnalyzer
##	pin reported drift on every run. The lifted loop, on a pin whose tool
##	answers with its version only when the quoting survives.
driftLoop="$(sed -n '/^fToolPins()/,/^}$/p' "${repoDir}/cicd/cicd.bash")"
# shellcheck disable=SC2016  ## cicd.bash's own text, matched literally
if [[ "${driftLoop}" != *'for pin in "${TOOL_PINS[@]}"'* ]]; then
	fBad "cicd.bash's pin drift loop is not where this row lifts it from"
else
	mkdir -p "${tmpDir}/driftbin"
	# shellcheck disable=SC2016  ## the stand-in's own parameters
	printf '#!/bin/sh\nif [ "$#" = 2 ] && [ "$2" = "(Get-Thing).Version" ]; then echo 1.2.3; else echo confused; fi\n' > "${tmpDir}/driftbin/quotedtool"
	chmod +x "${tmpDir}/driftbin/quotedtool"
	# shellcheck disable=SC2031  ## this is the script's own PATH; the subshell above keeps its change
	out="$(
		# shellcheck disable=SC2030  ## the substitution keeps this PATH to itself
		PATH="${tmpDir}/driftbin:${PATH}"
		# shellcheck disable=SC2034  ## read by the lifted loop
		TOOL_PINS=("quotedtool|1.2.3|quotedtool -Command \"(Get-Thing).Version\"")
		# shellcheck disable=SC2329  ## called from the lifted loop
		fEcho(){ printf '%s\n' "$*" ;}
		eval "${driftLoop}"
		fToolPins
	)"
	[[ -z "${out}" ]] || fBad "cicd.bash's pin drift check misreads a pin whose command is quoted: ${out@Q}"
fi

fTest dd2fp 20260924c-idea13-build-number
##	20260924c idea 13: the release binaries print a build number, minutes from
##	2000 to the commit in Crockford base32. The rows pin the encoding and that
##	the release build is the one handed it.
eval "$(sed -n '/^fBuildNumber()/,/^}/p' "${repoDir}/cicd/cicd.bash")"
if declare -F fBuildNumber >/dev/null; then
	for row in "946684800 0" "946684829 0" "946684830 1" "946686720 10" "946746240 100" "2052828780 hjkmn" "2959950660 zzzzz" "2959950690 100000"; do
		got="$(fBuildNumber "${row% *}")"
		[[ "${got}" == "${row#* }" ]] || fBad "cicd.bash build number for ${row% *} is ${got@Q}, want ${row#* }"
	done
	##	20260924d idea 3: a time that is not one gives no build and fails, and
	##	the argument never reaches arithmetic.
	marker="${tmpDir}/build-number-ran"
	for bad in "" "abc" "946684799" "-5" "1.5" " 946684800" "x[\$(touch ${marker})]"; do
		if got="$(fBuildNumber "${bad}" 2>/dev/null)"; then fBad "cicd.bash build number took ${bad@Q} and gave ${got@Q}"; fi
	done
	if [[ -e "${marker}" ]]; then fBad "cicd.bash build number ran a command from its argument"; fi
else
	fBad "cicd.bash no longer has fBuildNumber"
fi
buildLine="$( { grep -n '^[[:space:]]*export SHCL_BUILD$' "${repoDir}/cicd/cicd.bash" || true; } | head -n1 | cut -d: -f1)"
# shellcheck disable=SC2016  ## cicd.bash's own text, matched literally
releaseLine="$( { grep -nE '^[[:space:]]*(fStep )?"\$\{RELEASE_NATIVE_CMD\[@\]\}"$' "${repoDir}/cicd/cicd.bash" || true; } | head -n1 | cut -d: -f1)"
if [[ -z "${buildLine}" || -z "${releaseLine}" ]] || ((buildLine > releaseLine)); then
	fBad "cicd.bash does not hand SHCL_BUILD to the native release build"
fi

fTest debjb 2026102319560000-dev-builds-show-the-date
##	A stamped build of a version that already has its tag is a dev build and
##	shows its date. The bump commit's build, before the tag, is the release.
# shellcheck disable=SC2016  ## cicd.bash's own text, matched literally
datedLine="$( { grep -m1 -F 'refs/tags/v$(fVersion)' "${repoDir}/cicd/cicd.bash" || true; } )"
exportLine="$( { grep -n '^[[:space:]]*export SHCL_BUILD_DATED$' "${repoDir}/cicd/cicd.bash" || true; } | head -n1 | cut -d: -f1)"
if [[ -z "${datedLine}" || -z "${exportLine}" || -z "${releaseLine}" ]] || ((exportLine > releaseLine)); then
	fBad "cicd.bash does not hand SHCL_BUILD_DATED to the native release build"
elif command -v git >/dev/null 2>&1; then
	out="$(
		unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_COMMON_DIR GIT_PREFIX GIT_CONFIG_COUNT
		root="${tmpDir}/dated"
		git init -q -b main "${root}" && cd "${root}" || exit
		git config user.name t; git config user.email t@t.invalid
		echo x > f; git add f; git commit -qm one
		# shellcheck disable=SC2329  ## called by the lifted line
		fVersion(){ echo 1.2.3; }
		eval "SHCL_BUILD_DATED=''; ${datedLine}"; printf 'untagged=%s ' "${SHCL_BUILD_DATED}"
		eval "SHCL_BUILD_DATED=1; ${datedLine}"; printf 'cut=%s ' "${SHCL_BUILD_DATED}"
		git tag v1.2.3
		eval "SHCL_BUILD_DATED=''; ${datedLine}"; printf 'tagged=%s' "${SHCL_BUILD_DATED}"
	)"
	[[ "${out}" == "untagged= cut= tagged=1" ]] || fBad "cicd.bash's dated-build test gave ${out@Q}, want 'untagged= cut= tagged=1'"
fi

fTest der1d 2026102416250100-every-build-is-stamped
##	The pipeline stamps every build, not only the release ones: the stamp is
##	exported before the debug build, after the sync, and the image is handed
##	it. Dated unless a cut's release build takes the date off.
buildLine="$( { grep -n '^[[:space:]]*export SHCL_BUILD$' "${repoDir}/cicd/cicd.bash" || true; } | head -n1 | cut -d: -f1)"
debugLine="$( { grep -n '^[[:space:]]*fStepStart build$' "${repoDir}/cicd/cicd.bash" || true; } | head -n1 | cut -d: -f1)"
syncLine="$( { grep -n '^[[:space:]]*fStepStart sync$' "${repoDir}/cicd/cicd.bash" || true; } | head -n1 | cut -d: -f1)"
if [[ -z "${buildLine}" || -z "${debugLine}" || -z "${syncLine}" ]] || ((buildLine > debugLine || buildLine < syncLine)); then
	fBad "cicd.bash does not export SHCL_BUILD after the sync and before the debug build"
fi
# shellcheck disable=SC2016  ## cicd.bash's own text, matched literally
grep -qF 'env+=(-e "SHCL_BUILD=${SHCL_BUILD:-}" -e "SHCL_BUILD_DATED=${SHCL_BUILD_DATED:-}")' "${repoDir}/cicd/cicd.bash" \
	|| fBad "cicd.bash does not hand SHCL_BUILD and SHCL_BUILD_DATED to the image"
# shellcheck disable=SC2016  ## cicd.bash's own text, matched literally
stampBlock="$(sed -n '/^if ((inner_run)) && \[\[ -n "${SHCL_BUILD:-}" \]\]; then$/,/^fi$/p' "${repoDir}/cicd/cicd.bash")"
if [[ -z "${stampBlock}" ]] || ! declare -F fBuildNumber >/dev/null; then
	fBad "cicd.bash has no run-start stamp block"
elif command -v git >/dev/null 2>&1; then
	out="$(
		unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_COMMON_DIR GIT_PREFIX GIT_CONFIG_COUNT
		# shellcheck disable=SC2329  ## called by the lifted block
		fEcho(){ :; }
		root="${tmpDir}/stamped"
		git init -q -b main "${root}" || exit
		inner_run=0; SHCL_BUILD=""; eval "${stampBlock}"; printf 'empty=%s|%s ' "${SHCL_BUILD}" "${SHCL_BUILD_DATED}"
		git -C "${root}" config user.name t; git -C "${root}" config user.email t@t.invalid
		echo x > "${root}/f"; git -C "${root}" add f
		GIT_COMMITTER_DATE='@2052828780 +0000' git -C "${root}" commit -qm one
		inner_run=0; SHCL_BUILD=zz; SHCL_BUILD_DATED=""; eval "${stampBlock}"; printf 'outer=%s|%s ' "${SHCL_BUILD}" "${SHCL_BUILD_DATED}"
		# shellcheck disable=SC2034  ## read by the lifted block
		inner_run=1; SHCL_BUILD=abc; SHCL_BUILD_DATED=""; eval "${stampBlock}"; printf 'inner=%s|%s' "${SHCL_BUILD}" "${SHCL_BUILD_DATED}"
	)"
	[[ "${out}" == "empty=| outer=hjkmn|1 inner=abc|" ]] || fBad "cicd.bash's run-start stamp gave ${out@Q}, want 'empty=| outer=hjkmn|1 inner=abc|'"
fi

fTest dc7gs 20260904-28-gates-read-the-strict-flag
##	20260904 item 28: SHCL_GATE_STRICT is armed by one line in cicd.bash and read
##	by the gates; deleting the line disarmed every skip-as-failure silently.
grep -qE '^\s*export SHCL_GATE_STRICT=1' "${repoDir}/cicd/cicd.bash" || fBad "cicd.bash no longer exports SHCL_GATE_STRICT under --gate"
##	The grep is for the expansion, not the name: a history line or a comment
##	mentioning the flag satisfied the old pattern, so a gate could lose its
##	guard and stay on the list. -F because the pattern has braces.
# shellcheck disable=SC2016  ## the literal expansion is the pattern
for g in check-c-compilers.bash check-locale.bash check-docs.bash check-readme.bash package.bash shell-regress.bash cli-regress.bash; do
	grep -qF '${SHCL_GATE_STRICT' "${repoDir}/cicd/utility/${g}" || fBad "${g} no longer reads SHCL_GATE_STRICT"
done
fTest dcmcq 20260909-53-every-tool-skip-reads-the-strict-flag
##	20260909 item 53: the list above was five gates of fourteen, and every skip
##	the round found was outside it. A hand list drifts, so the rule is derived:
##	a gate that says it is skipping because a tool is not here has to be able to
##	call that a failure. Input-shaped skips (crosscheck's NUL cases,
##	check-migrate's untrimmable documents) are not environment and stay out.
for g in "${repoDir}"/cicd/utility/*.bash; do
	grep -qE 'skipping .*\(no ' "${g}" || continue
	# shellcheck disable=SC2016  ## the literal expansion is the pattern
	grep -qF '${SHCL_GATE_STRICT' "${g}" || fBad "${g##*/} skips over a missing tool without reading SHCL_GATE_STRICT"
done
##	The same skips outside the gate have to be noted, or a local run that
##	skipped one records its tree as though it ran everything. This file is not
##	in the list, since the grep below would find its own pattern; the fHave
##	self-test further down covers it.
for g in check-c-compilers.bash check-locale.bash check-docs.bash cli-regress.bash; do
	grep -qF 'SHCL_GATE_SKIPS:-/dev/null' "${repoDir}/cicd/utility/${g}" || fBad "${g} no longer notes a local skip in SHCL_GATE_SKIPS"
done
fTest dct57 20260918-11-each-skip-reads-and-notes
##	20260918 item 11: both rules above are per file, so a second skip in a file
##	that guards its first went out bare, and cli-regress's man page check did.
##	Each skip over a missing tool has to read the strict flag in the lines just
##	above it and note itself in SHCL_GATE_SKIPS in the lines just after.
for g in "${repoDir}"/cicd/utility/*.bash; do
	while IFS=: read -r n _; do
		from=$((n > 6 ? n - 6 : 1))
		# shellcheck disable=SC2016  ## the literal expansion is the pattern
		sed -n "${from},$((n - 1))p" "${g}" | grep -qF '${SHCL_GATE_STRICT' \
			|| fBad "${g##*/}:${n} skips over a missing tool without reading SHCL_GATE_STRICT just above"
		sed -n "$((n + 1)),$((n + 2))p" "${g}" | grep -qF 'SHCL_GATE_SKIPS:-/dev/null' \
			|| fBad "${g##*/}:${n} skips over a missing tool without noting it in SHCL_GATE_SKIPS"
	done < <(grep -nE '^[[:space:]]*echo ".*skipping .*\(no ' "${g}" || true)
done
fTest dcv6d 20260918b-43-bare-list-growth
##	20260918b item 43: the rules above key on a skip message, so a skip that
##	prints none passes them. This one keys on the defect instead: a list of rows
##	or modes grown only when a tool or a system file is here. Each one has to
##	read the strict flag within the next lines, or go through fHave or fHaveFile.
fBareGrowth(){  ## fBareGrowth FILE: prints "LINE" per bare conditional growth
	local n
	while IFS=: read -r n _; do
		# shellcheck disable=SC2016  ## the literal expansion is the pattern
		sed -n "${n},$((n + 20))p" "$1" | grep -qF '${SHCL_GATE_STRICT' || echo "${n}"
	done < <(grep -nE '(command -v [^;|]*|\[\[ -[rxefds] "?/[^]]*\]\])[[:space:]]*(&&|; then)[[:space:]]*[A-Za-z_]+\+=\(' "$1" || true)
}
for g in "${repoDir}"/cicd/utility/*.bash; do
	for n in $(fBareGrowth "${g}"); do
		fBad "${g##*/}:${n} grows a list only when a tool or file is here, and never reads SHCL_GATE_STRICT"
	done
done
## Assembled, so the bait does not trip the scan when it sweeps this file.
amp='&&'; thn='; then'
printf '%s\n' "[[ -r /usr/share/x/y ]] ${amp} modes+=(lib)" "command -v zz >/dev/null 2>&1 ${amp} tools+=(zz)" "if [[ -x /opt/t ]]${thn} rows+=(t); fi" > "${tmpDir}/growth-bait"
[[ "$(fBareGrowth "${tmpDir}/growth-bait" | paste -sd' ')" == "1 2 3" ]] || fBad "the bare list-growth scan missed its bait: $(fBareGrowth "${tmpDir}/growth-bait" | paste -sd' ')"
grep -q 'record_green=0' "${repoDir}/cicd/cicd.bash" || fBad "cicd.bash no longer holds back a partial run from recording its tree"

fTest dc7gt 20260904-29-sanitize-c-arms-every-type
##	20260904 item 29: sanitize-c.bash replays every reads.tsv row type through
##	its own case arms; a type with no arm is an error there now, but a corpus
##	type the arms forgot would only show once the sanitizer run hit it. Every
##	type the corpus uses has to have an arm.
# shellcheck disable=SC2016  ## the \$ is for sed, not the shell
arms="$(sed -n '/^	case "\$type" in/,/^	esac/p' "${repoDir}/cicd/utility/sanitize-c.bash" | grep -oE "^[[:space:]]*[][a-z_'|*]+\)" | tr -d " \t')" | tr '|' '\n' | sort -u || true)"
## An arm with a `*` is a pattern, as `duration*` for `duration@s`; the rest
## are exact, since `int[]` read as a pattern is a bracket expression. The
## bare `*` is the arm that refuses an unknown type, so it counts for none.
fHasArm(){
	local arm
	grep -qxF -- "$1" <<<"${arms}" && return 0
	while IFS= read -r arm; do
		# shellcheck disable=SC2053  ## the arm is meant as a pattern
		if [[ "${arm}" != '*' && "${arm}" == *'*'* && "$1" == ${arm} ]]; then return 0; fi
	done <<<"${arms}"
	return 1
}
while IFS= read -r t; do
	[[ -n "${t}" && "${t}" != "type" ]] || continue
	fHasArm "${t}" || fBad "sanitize-c.bash has no arm for reads.tsv type ${t}"
done < <(cut -f2 "${repoDir}"/project/conformance/*/reads.tsv | sort -u)

fTest dc7gv 20260904-32-no-readelf-into-grep-q
##	20260904 item 32: `cmd | grep -q` under pipefail reads a SIGPIPE'd writer as
##	"no match"; package.bash states the rule at its deb listing and broke it at
##	the libgcc probe. No readelf may feed grep -q directly.
grep -nE 'readelf[^|]*\|\s*grep -q' "${repoDir}/cicd/utility/package.bash" && fBad "package.bash pipes readelf into grep -q"

fTest dc7ga 20260904-23-check-c-compilers-needs-three
##	20260904 item 23: check-c-compilers.bash reported OK with one compiler and
##	never read the gate flag, so a runner that lost its compilers would have
##	kept passing. Under the flag a thin sweep has to fail before it builds.
##	The PATH keeps every tool but the compilers, with one gcc put back.
mkdir -p "${tmpDir}/onecc"
for f in /usr/bin/* /bin/*; do
	if [[ -x "${f}" ]]; then ln -sf "${f}" "${tmpDir}/onecc/" 2>/dev/null || true; fi
done
rm -f "${tmpDir}"/onecc/gcc-* "${tmpDir}/onecc/clang" "${tmpDir}/onecc/cc" "${tmpDir}/onecc/gcc"
ln -sf "$(command -v gcc || command -v cc)" "${tmpDir}/onecc/gcc"
out="$(PATH="${tmpDir}/onecc" SHCL_GATE_STRICT=1 "${BASH}" "${repoDir}/cicd/utility/check-c-compilers.bash" "${repoDir}" 2>&1 || true)"
[[ "${out}" == *"needs two versioned gccs and clang"* ]] || fBad "check-c-compilers passed the gate with one compiler: ${out@Q}"
fTest dd51r 20260909-39-check-c-compilers-long-cascade
##	20260909 item 39: a failed build's output reached `head` through a pipe,
##	and on a long cascade the writer's SIGPIPE under pipefail ended the sweep
##	at 141 instead of counting the build and going on. Both lifted steps, each
##	in a shell of its own under the script's options, since errexit does not
##	act inside a || list, on a compiler stand-in that fails with about a
##	megabyte of errors.
cccFns="$(sed -n '/^fBuild()/,/^}/p;/^fRefuse()/,/^}/p' "${repoDir}/cicd/utility/check-c-compilers.bash")"
if [[ "${cccFns}" == *"fBuild()"*"fRefuse()"* ]]; then
	printf '#!/bin/sh\nyes "x.c:1:1: error: stand-in" | head -c 1000000\nexit 1\n' > "${tmpDir}/loudcc"; chmod +x "${tmpDir}/loudcc"
	# shellcheck disable=SC2016  ## the inner shell's own parameters
	for call in 'fBuild "$1" -O2 x.c' 'fRefuse "$1" x.c "never said"'; do
		rc=0
		# shellcheck disable=SC2016  ## the inner shell's own parameters
		"${BASH}" -c 'set -Eeuo pipefail; repoDir="$3" tmpDir="$4"; eval "$2"; '"${call}" _ "${tmpDir}/loudcc" "${cccFns}" "${repoDir}" "${tmpDir}" 2>/dev/null || rc=$?
		[[ "${rc}" == 1 ]] || fBad "check-c-compilers.bash's ${call%% *} on a long error cascade returned ${rc}, not 1"
	done
else
	fBad "check-c-compilers.bash no longer has fBuild and fRefuse"
fi

fTest dct58 20260918-12-check-migrate-empty-dump
##	20260918 item 12: check-migrate reported OK on the corpus alone when its fuzz
##	dump wrote nothing, which is what a test filter matching no test does. The
##	cargo here passes a build through and writes nothing for a test.
if realCargo="$(command -v cargo)"; then
	mkdir -p "${tmpDir}/nodump"
	printf '#!/bin/sh\ncase " $* " in *" test "*) exit 0 ;; esac\nexec "%s" "$@"\n' "${realCargo}" > "${tmpDir}/nodump/cargo"
	chmod +x "${tmpDir}/nodump/cargo"
	rc=0
	# shellcheck disable=SC2031  ## this is the script's own PATH; the subshell above keeps its change
	out="$(PATH="${tmpDir}/nodump:${PATH}" "${BASH}" "${repoDir}/cicd/utility/check-migrate.bash" 2>&1)" || rc=$?
	[[ "${rc}" == 2 && "${out}" == *"the fuzz dump wrote no documents"* ]] \
		|| fBad "check-migrate passed with an empty fuzz dump (exit ${rc}): $(tail -c 200 <<<"${out}")"
else
	fHave cargo || true
	fTestSkip
fi

fTest dc7gb 20260904-24-publish-identity-fallbacks
##	20260904 item 24: the publish script ran `git config user.name` as a bare
##	statement under set -e, so a repository with no identity died in the trap
##	before doing anything; and its ssh-host probe assigned from a pipeline
##	whose failure killed the script ahead of the fallback on the next line.
##	Both lines need their fallback.
pub="${repoDir}/cicd/utility/n8git_backup-and-publish"
[[ "$(grep -cE 'git config user\.(name|email)[^|]*\|\|' "${pub}" || true)" == 2 ]] || fBad "n8git_backup-and-publish reads the git identity without a fallback"
grep -qE 'originUrl="\$\(git remote get-url origin[^)]*\|\| true\)"' "${pub}" || fBad "n8git_backup-and-publish reads the origin URL without a fallback"

fTest dfmez 2026111011285666-publish-ssh-host-of-remote
##	2026111011285666: the ssh key check read no host from a local-path or
##	file:// origin and fell back to git@github.com, and read '..' from a
##	relative path. The host parse is cut out of the script and run on each
##	form. An empty answer means no probe. dfmf0 checks the call site.
nBadBefore="${nBad}"
(
	hostFn="$(sed -n '/^fSshHostOf(){$/,/^}$/p' "${pub}")"
	[[ "${hostFn}" == *$'\n}' ]] || { fBad "n8git_backup-and-publish: fSshHostOf not found to cut out"; exit 1; }
	eval "${hostFn}"
	while IFS='|' read -r url want; do
		got="$(fSshHostOf "${url}")"
		[[ "${got}" == "${want}" ]] || fBad "n8git_backup-and-publish read ssh host ${got@Q} from ${url@Q}, not ${want@Q}"
	done <<-'EOF'
		git@github.com:a/b.git|github.com
		gh-work:a/b.git|gh-work
		ssh://git@example.com/a/b.git|example.com
		ssh://git@example.com:2222/a/b.git|example.com
		ssh://example.com/a/b.git|example.com
		git+ssh://git@example.com/a.git|example.com
		/mnt/x/origin.git|
		file:///mnt/x/origin.git|
		../origin.git|
		./origin.git|
		origin.git|
		dir/with:colon.git|
		https://github.com/a/b.git|
		git://example.com/a.git|
		|
	EOF
	exit $((nBad - nBadBefore))
) || nBad=$((nBad + 1))

fTest dcnmq 20260909-29-gfs-keep-values-not-run
##	20260909 item 29: a GFS_KEEP_* value reached arithmetic, where bash runs a
##	command substitution hidden in an array subscript. The payload has no space,
##	since the period counts are word-split before they reach arithmetic, and the
##	subshell drops nounset, which stops the substitution at an unbound name. A
##	file from 2024 gives every period, the year included, one that has ended.
gfsLib="${repoDir}/cicd/utility/include/gfs-rotate.bash"
mkdir -p "${tmpDir}/gfs"
for n in 20240101 20260101 20260102 20260103; do : > "${tmpDir}/gfs/log_${n}-120000.txt"; done
for v in GFS_KEEP_FREQUENT GFS_KEEP_HOURLY GFS_KEEP_DAILY GFS_KEEP_WEEKLY GFS_KEEP_MONTHLY GFS_KEEP_YEARLY; do
	# shellcheck source=/dev/null
	( set +u; source "${gfsLib}"; export "${v}=x[\$(>${tmpDir}/gfs-ran-${v})]"; gfs_rotate "${tmpDir}/gfs" log txt ) >/dev/null 2>&1 || true
	[[ ! -e "${tmpDir}/gfs-ran-${v}" ]] || fBad "gfs-rotate ran a command held in ${v}"
done

fTest dcnmr 20260909-21-publish-keeps-work-after-failed-pull
##	20260909 item 21: a failed pull left the uncommitted work in a stash, and the
##	next run found a clean tree and published without it at exit 0. Runs in a
##	scratch remote with a stub rar; the gate's own git environment is cleared
##	first, or the sandbox commands would reach the real repository.
if command -v git >/dev/null 2>&1; then
	out="$(
		unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_COMMON_DIR GIT_PREFIX GIT_CONFIG_COUNT
		export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
		sb="${tmpDir}/publish"
		mkdir -p "${sb}/bin" "${sb}/a" "${sb}/b"
		printf '#!/bin/sh\nexit 0\n' > "${sb}/bin/rar"; chmod +x "${sb}/bin/rar"
		fClone(){ git clone -q "${sb}/remote.git" "$1" 2>/dev/null; git -C "$1" config user.name t; git -C "$1" config user.email t@t.invalid ;}
		fCommit(){ echo "$3" > "$1/$2"; git -C "$1" add "$2"; git -C "$1" commit -qm "$2" ;}
		## The stub rar first, then the system dirs and git's own. PATH itself is
		## not read here: an earlier row sets it in a subshell, and shellcheck
		## flags any later read.
		gitBin="$(dirname "$(command -v git)")"
		fPublish(){ (cd "$1" && PATH="${sb}/bin:${gitBin}:/usr/bin:/bin" GIT_BACKUP_AND_PUBLISH_QUIET=1 GIT_BACKUP_AND_PUBLISH_NOBACKUP=1 "${BASH}" "${pub}" "${@:2}" >/dev/null 2>&1) && echo 0 || echo 1 ;}
		git init -q --bare -b main "${sb}/remote.git"
		fClone "${sb}/a/github"; fCommit "${sb}/a/github" f 1; git -C "${sb}/a/github" push -q -u origin HEAD 2>/dev/null
		fClone "${sb}/other"; fCommit "${sb}/other" g 2; git -C "${sb}/other" push -q 2>/dev/null
		## Diverged from upstream, with an uncommitted edit on top.
		fCommit "${sb}/a/github" h 3; echo dirty >> "${sb}/a/github/f"
		rc="$(fPublish "${sb}/a/github")"
		stashed="$(git -C "${sb}/a/github" stash list | wc -l)"
		git -C "${sb}/a/github" diff --quiet && dirty=0 || dirty=1
		## Up to date, clean, with an earlier run's stash still held.
		fClone "${sb}/b/github"; echo x >> "${sb}/b/github/f"; git -C "${sb}/b/github" stash push -q -m auto-stash
		rc2="$(fPublish "${sb}/b/github")"
		## 20260920b item 18: every quote in a message was swapped for a prime
		## before the commit. The message has to reach the remote as typed.
		fClone "${sb}/c/github"; echo y >> "${sb}/c/github/f"
		rc3="$(fPublish "${sb}/c/github" --message "it's \"done\"")"
		echo "${rc} ${stashed// /} ${dirty} ${rc2} ${rc3}"
		git -C "${sb}/remote.git" log -1 --format=%s 2>/dev/null || true
	)" || true
	read -r pullRc pullStashed pullDirty leftRc msgRc <<< "${out:-x x x x x}"
	[[ "${msgRc}" == 0 && "${out#*$'\n'}" == "it's \"done\"" ]] \
		|| fBad "n8git_backup-and-publish did not commit a message as given (exit ${msgRc}): ${out#*$'\n'}"
	[[ "${pullRc}" == 1 ]] || fBad "n8git_backup-and-publish exited ${pullRc} after a failed pull"
	[[ "${pullStashed}" == 0 && "${pullDirty}" == 1 ]] || fBad "n8git_backup-and-publish left the work in a stash after a failed pull (stashes ${pullStashed}, tree dirty ${pullDirty})"
	[[ "${leftRc}" == 1 ]] || fBad "n8git_backup-and-publish published over an earlier run's auto-stash"
fi

fTest dez7m 2026110613470303-publish-keeps-stash-of-untracked
##	2026110613470303: an untracked file whose name the pull brings in can't be
##	popped back, and the advice was to drop the stash, its only copy. The same
##	scratch remote and stub rar as dcnmr. The tracked edit conflicts too, as it
##	would in a busy tree.
if command -v git >/dev/null 2>&1; then
	out="$(
		unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_COMMON_DIR GIT_PREFIX GIT_CONFIG_COUNT
		git(){ GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 command git "$@" ;}
		sb="${tmpDir}/publish-untracked"
		mkdir -p "${sb}/bin"
		printf '#!/bin/sh\nexit 0\n' > "${sb}/bin/rar"; chmod +x "${sb}/bin/rar"
		fClone(){ git clone -q "${sb}/remote.git" "$1" 2>/dev/null; git -C "$1" config user.name t; git -C "$1" config user.email t@t.invalid ;}
		fCommit(){ echo "$3" > "$1/$2"; git -C "$1" add "$2"; git -C "$1" commit -qm "$2" ;}
		gitBin="$(dirname "$(type -P git)")"
		git init -q --bare -b main "${sb}/remote.git"
		fClone "${sb}/a/github"; fCommit "${sb}/a/github" f 1; git -C "${sb}/a/github" push -q -u origin HEAD 2>/dev/null
		fClone "${sb}/other"; fCommit "${sb}/other" notes.txt theirs; fCommit "${sb}/other" f 2; git -C "${sb}/other" push -q 2>/dev/null
		echo mine > "${sb}/a/github/notes.txt"; echo kept > "${sb}/a/github/also.txt"; echo 3 > "${sb}/a/github/f"
		rc=0; (cd "${sb}/a/github" && GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 PATH="${sb}/bin:${gitBin}:/usr/bin:/bin" GIT_BACKUP_AND_PUBLISH_QUIET=1 GIT_BACKUP_AND_PUBLISH_NOBACKUP=1 "${BASH}" "${pub}" > "${sb}/out.txt" 2>&1) || rc=$?
		printf '%s %s %s\n' "${rc}" "$(git -C "${sb}/a/github" stash list | wc -l)" "$(git -C "${sb}/a/github" show 'stash@{0}^3:notes.txt' 2>/dev/null || echo none)"
		cat "${sb}/out.txt"
	)" || true
	read -r popRc popStashes popNotes <<< "${out%%$'\n'*}"
	popOut="${out#*$'\n'}"
	[[ "${popRc}" == 1 ]] || fBad "n8git_backup-and-publish exited ${popRc} after a pop that left an untracked file out"
	[[ "${popStashes}" == 1 && "${popNotes}" == mine ]] || fBad "n8git_backup-and-publish lost the stash holding the untracked file (stashes ${popStashes}, notes ${popNotes})"
	if grep -qiE 'stash drop|drop it' <<< "${popOut}"; then fBad "n8git_backup-and-publish said to drop the only copy of an untracked file: ${popOut@Q}"; fi
	grep -qE '^  notes\.txt$' <<< "${popOut}" || fBad "n8git_backup-and-publish did not name the untracked file it left in the stash: ${popOut@Q}"
	if grep -qE '^  also\.txt$' <<< "${popOut}"; then fBad "n8git_backup-and-publish named an untracked file that was put back: ${popOut@Q}"; fi
fi

fTest dfmf0 2026111011285679-publish-from-linked-worktree
##	2026111011285679: the publish script looked only for .git/HEAD, and a
##	linked worktree's .git is a file, so it refused to run there. A publish from
##	a worktree of a scratch remote, with the prompts off but not quiet, so the
##	ssh key check runs too. Its origin is a local path, so the stub ssh must not
##	be called (2026111011285666).
if command -v git >/dev/null 2>&1; then
	out="$(
		unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_COMMON_DIR GIT_PREFIX GIT_CONFIG_COUNT
		git(){ GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 command git "$@" ;}
		sb="${tmpDir}/publish-worktree"
		mkdir -p "${sb}/bin"
		printf '#!/bin/sh\nexit 0\n' > "${sb}/bin/rar"; chmod +x "${sb}/bin/rar"
		# shellcheck disable=SC2016  ## the $* is for the stub
		printf '#!/bin/sh\necho "$*" >> %q\n' "${sb}/ssh-called" > "${sb}/bin/ssh"; chmod +x "${sb}/bin/ssh"
		gitBin="$(dirname "$(type -P git)")"
		git init -q --bare -b main "${sb}/remote.git"
		git clone -q "${sb}/remote.git" "${sb}/a/github" 2>/dev/null
		git -C "${sb}/a/github" config user.name t; git -C "${sb}/a/github" config user.email t@t.invalid
		echo 1 > "${sb}/a/github/f"; git -C "${sb}/a/github" add f; git -C "${sb}/a/github" commit -qm f; git -C "${sb}/a/github" push -q -u origin HEAD 2>/dev/null
		git -C "${sb}/a/github" worktree add -q -b side "${sb}/a/wt" 2>/dev/null
		echo 2 > "${sb}/a/wt/f"
		rc=0; (cd "${sb}/a/wt" && GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 PATH="${sb}/bin:${gitBin}:/usr/bin:/bin" GIT_BACKUP_AND_PUBLISH_NOBACKUP=1 "${BASH}" "${pub}" --no-prompt --message from-wt > "${sb}/out.txt" 2>&1 < /dev/null) || rc=$?
		printf '%s %s %s\n' "${rc}" "$(git -C "${sb}/remote.git" log -1 --format=%s side 2>/dev/null || echo none)" "$([[ -e "${sb}/ssh-called" ]] && echo called || echo skipped)"
		cat "${sb}/out.txt"
	)" || true
	read -r wtRc wtMsg wtSsh <<< "${out%%$'\n'*}"
	wtOut="${out#*$'\n'}"
	[[ "${wtRc}" == 0 && "${wtMsg}" == from-wt ]] || fBad "n8git_backup-and-publish did not publish from a linked worktree (exit ${wtRc}, remote has ${wtMsg}): ${wtOut@Q}"
	[[ "${wtSsh}" == skipped ]] || fBad "n8git_backup-and-publish probed ssh for a local-path origin"
	[[ "${wtOut}" == *"(origin isn't an ssh remote)"* ]] || fBad "n8git_backup-and-publish did not say the origin isn't an ssh remote: ${wtOut@Q}"
fi

fTest dd5hj 20260819-1-remote-sync-stage
##	20260819 item 1: the only pull was in the publish stage, after the tests,
##	so upstream work went out never built here. Stage 0 comes out of cicd.bash
##	by text and runs on clones of a scratch remote: diverged stops, behind
##	fast-forwards around a stashed edit, and a stash that will not go back
##	stops with the work kept. An untracked file upstream also adds is stashed
##	too, so the fast-forward goes through (20260923 item 14).
syncBlock="$(sed -n '/^if fStepOn sync; then$/,/^fi$/p' "${repoDir}/cicd/cicd.bash")"
if [[ "${syncBlock}" == *"fStepStart sync"* && "${syncBlock}" == *"merge --ff-only"* ]]; then
	out="$(
		## The lifted block calls git too, so the user's own config is kept out here.
		git(){ GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 command git "$@" ;}
		sb="${tmpDir}/sync"; mkdir -p "${sb}"
		fClone(){ git clone -q "${sb}/remote.git" "$1" 2>/dev/null; git -C "$1" config user.name t; git -C "$1" config user.email t@t.invalid ;}
		fCommit(){ echo "$3" > "$1/$2"; git -C "$1" add "$2"; git -C "$1" commit -qm "$2" ;}
		fSync(){   ## fSync CLONE: the lifted stage on CLONE; prints its last line
			# shellcheck disable=SC2034,SC2329  ## read by, and called from, the lifted block
			( root="$1"; sync_enable=1; stamp=t
			  fStepOn(){ :; }; fStepStart(){ :; }; fStepEnd(){ :; }; fEcho(){ echo "$*"; }; fDie(){ echo "DIE: $*"; exit 1; }
			  eval "${syncBlock}" ) 2>&1 | tail -n 1 || true
		}
		git init -q --bare -b main "${sb}/remote.git"
		fClone "${sb}/up"; fCommit "${sb}/up" f 1; fCommit "${sb}/up" g 1; git -C "${sb}/up" push -q -u origin HEAD 2>/dev/null
		for c in div conflict other untracked clash; do fClone "${sb}/${c}"; done
		fCommit "${sb}/up" f 2; fCommit "${sb}/up" h 2; git -C "${sb}/up" push -q 2>/dev/null
		fCommit "${sb}/div" g 3
		echo 9 > "${sb}/conflict/f"
		echo 9 > "${sb}/other/g"
		echo 9 > "${sb}/untracked/new"
		fSync "${sb}/div"
		fSync "${sb}/conflict"; git -C "${sb}/conflict" stash list | wc -l
		fSync "${sb}/other"; cat "${sb}/other/f" "${sb}/other/g"
		fSync "${sb}/untracked"
		echo 9 > "${sb}/clash/h"
		fSync "${sb}/clash"; git -C "${sb}/clash" stash list | wc -l; cat "${sb}/clash/f"
	)" || true
	syncWant="DIE: main and origin/main have diverged (1 local, 2 remote); reconcile by hand
DIE: the local changes conflict with origin/main; they are safe in the stash - resolve, then 'git stash drop'
1
OK: fast-forwarded 2 commit(s) from origin/main
2
9
OK: fast-forwarded 2 commit(s) from origin/main
DIE: the local changes conflict with origin/main; they are safe in the stash - resolve, then 'git stash drop'
1
2"
	[[ "${out}" == "${syncWant}" ]] || fBad "cicd.bash's remote sync did not stop, fast-forward and keep the work as it should: ${out@Q}"
else
	fBad "cicd.bash no longer has its remote sync stage as one if-block"
fi

fTest dcr9x 20260909-39-git-auto-msg-empty-messages
##	20260909 item 39: git-auto-msg.bash judged "empty" by `#` alone and wrote
##	the message as given, so git threw the commit away as empty under another
##	comment char, commit.verbose, an unedited template, or a message whose line
##	starts with the comment char. The last one has to fail by name instead.
if command -v git >/dev/null 2>&1; then
	out="$(
		unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_COMMON_DIR GIT_PREFIX GIT_CONFIG_COUNT
		sb="${tmpDir}/automsg"
		git init -q -b main "${sb}"; cd "${sb}" || exit
		git config user.name t; git config user.email t@t.invalid
		printf 'template text\n' > "${sb}/tmpl"
		fTry(){   ## fTry MESSAGE [CONFIG=VALUE]: prints the subject git stored, or "rc N"
			local rc=0
			echo "$RANDOM" >> f; git add f
			env GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 GIT_EDITOR="${repoDir}/cicd/utility/git-auto-msg.bash" GIT_AUTO_MESSAGE="$1" \
				git ${2:+-c "$2"} commit -q >/dev/null 2>"${sb}/err" || rc=$?
			((rc == 0)) && git log -1 --format=%s || echo "rc ${rc}"
		}
		fTry plain
		fTry semi core.commentChar=';'
		fTry verbose commit.verbose=true
		fTry tmpl commit.template="${sb}/tmpl"
		fTry '   '
		fTry '#12 fix'
		grep -c 'drops as a comment' "${sb}/err" || true
	)" || true
	want=$'plain\nsemi\nverbose\ntmpl\nCI/CD automated commit\nrc 1\n1'
	[[ "${out}" == "${want}" ]] || fBad "git-auto-msg.bash: commits came out as ${out@Q}"
fi

fTest dd2gn 20260924c-idea11-dogfood-runner
##	20260924c idea 11: dogfood_shcl.ps1 replaced n8runshcl.ps1 and keeps its
##	lessons: a file with some other name in the pool is not a version, the build
##	about to run is never pruned, and a failed removal says so. Plus its own: the
##	pipe sees only what shcl printed, `-v` reaches shcl, a running version stays,
##	and a regular file at the fixed name is someone else's.
if fHave pwsh; then
	dh="${tmpDir}/dfhome"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	dpool="${dh}/.local/bin/shcl_versions"
	mkdir -p "${dsrc}" "${dh}/.local/bin"
	printf '#!/bin/sh\necho "one: $*"\nexit 3\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
	touch -d '2026-09-20 10:00 UTC' "${dsrc}/shcl"
	fDogfood(){ env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" TZ=UTC pwsh -NoProfile -File "${repoDir}/utility/dogfood_shcl.ps1" "$@" 2>"${tmpDir}/df.err" ;}
	rc=0; out="$(fDogfood -v a)" || rc=$?
	[[ "${out}" == "one: -v a" && "${rc}" == 3 ]] || fBad "dogfood_shcl.ps1 did not run the build with its arguments and exit code: ${out@Q} rc ${rc}"
	[[ "$(readlink "${dh}/.local/bin/shcl")" == "${dpool}/shcl_20260920-100000_newest" ]] || fBad "dogfood_shcl.ps1 did not point the fixed name at the new version"
	grep -q 'new build 20260920-100000' "${tmpDir}/df.err" || fBad "dogfood_shcl.ps1 said nothing on stderr about the build it took"
	out="$(fDogfood x)" || true
	[[ "${out}" == "one: x" && ! -s "${tmpDir}/df.err" ]] || fBad "dogfood_shcl.ps1 spoke up on a run that changed nothing: $(cat "${tmpDir}/df.err")"
	for d in 01 02 03 04 05 06 07 08 09 10 11 12; do : > "${dpool}/shcl_202608${d}-120000"; done
	: > "${dpool}/shcl_junk"
	fRunningCopy "${dpool}/shcl_20260805-120000"; sleeper=$!
	out="$(fDogfood y)" || true
	kill "${sleeper}" 2>/dev/null || true; wait "${sleeper}" 2>/dev/null || true
	n="$(find "${dpool}" -name 'shcl_2026*' | wc -l)"
	[[ "${out}" == "one: y" ]] || fBad "dogfood_shcl.ps1 ran something other than the newest build: ${out@Q}"
	((n >= 5 && n <= 11)) || fBad "dogfood_shcl.ps1 kept ${n} versions, outside the budget"
	[[ -e "${dpool}/shcl_junk" ]] || fBad "dogfood_shcl.ps1 deleted a file that is not a version"
	[[ -e "${dpool}/shcl_20260805-120000" ]] || fBad "dogfood_shcl.ps1 deleted a version that was running"
	[[ -e "${dpool}/shcl_20260920-100000_newest" && -e "${dpool}/shcl_20260801-120000_oldest" ]] || fBad "dogfood_shcl.ps1 lost the newest or the oldest version: $(find "${dpool}" -mindepth 1 -printf '%f ')"
	for d in 01 02 03 04 05 06 07 08 09; do : > "${dpool}/shcl_202607${d}-120000"; done
	if ((EUID != 0)); then
		chmod 555 "${dpool}"
		out="$(fDogfood z)" || true
		chmod 755 "${dpool}"
		grep -q "couldn't remove shcl_202607" "${tmpDir}/df.err" || fBad "dogfood_shcl.ps1 said nothing about a version it failed to remove: $(cat "${tmpDir}/df.err")"
	fi
	rm -f "${dh}/.local/bin/shcl"; echo mine > "${dh}/.local/bin/shcl"
	out="$(fDogfood w)" || true
	[[ "$(cat "${dh}/.local/bin/shcl")" == mine && "${out}" == "one: w" ]] || fBad "dogfood_shcl.ps1 replaced a regular file at the fixed name, or did not run the newest: ${out@Q}"
else
	fTestSkip
fi

fTest dd6yq 20260926-item11-dogfood-stamp-culture
##	20260926 item 11: the runner wrote a build's stamp in the current culture and
##	read it back as invariant, so under th-TH the held name moved 543 years each
##	run and a newer build was never taken. Stamps are local time (reopened
##	20260928), so the zone is pinned away from UTC.
if fHave pwsh; then
	dh="${tmpDir}/dfculture"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	mkdir -p "${dsrc}" "${dh}/.local/bin"
	printf '#!/bin/sh\necho one\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
	touch -d '2026-09-20 10:00 UTC' "${dsrc}/shcl"
	fDogfoodTh(){ env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" TZ=Asia/Bangkok LC_ALL=th_TH.UTF-8 LANG=th_TH.UTF-8 pwsh -NoProfile -File "${repoDir}/utility/dogfood_shcl.ps1" "$@" 2>"${tmpDir}/df.err" ;}
	fDogfoodTh x >/dev/null || true
	fDogfoodTh x >/dev/null || true
	held="$(find "${dh}/.local/bin/shcl_versions" -mindepth 1 -printf '%f ')"
	[[ "${held}" == "shcl_20260920-170000_newest " ]] || fBad "dogfood_shcl.ps1 under th-TH held ${held@Q}"
	printf '#!/bin/sh\necho two\n' > "${dsrc}/shcl"
	touch -d '2026-09-21 10:00 UTC' "${dsrc}/shcl"
	out="$(fDogfoodTh x)" || true
	[[ "${out}" == two ]] || fBad "dogfood_shcl.ps1 under th-TH did not take the newer build: ${out@Q}"
else
	fTestSkip
fi

fTest dd6yr 20260924d-item4-dogfood-no-update-target
##	20260924d item 4: --no-update ran whatever the fixed name pointed at, an
##	installed release included, not only the newest held build.
if fHave pwsh; then
	dh="${tmpDir}/dfnoupdate"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	mkdir -p "${dsrc}" "${dh}/.local/bin" "${dh}/other"
	printf '#!/bin/sh\necho held\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
	fDogfoodN(){ env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" pwsh -NoProfile -File "${repoDir}/utility/dogfood_shcl.ps1" "$@" 2>"${tmpDir}/df.err" ;}
	fDogfoodN x >/dev/null || true
	printf '#!/bin/sh\necho installed\n' > "${dh}/other/shcl"; chmod +x "${dh}/other/shcl"
	ln -sfn "${dh}/other/shcl" "${dh}/.local/bin/shcl"
	out="$(fDogfoodN --no-update)" || true
	[[ "${out}" == held ]] || fBad "dogfood_shcl.ps1 --no-update ran what the fixed name pointed at: ${out@Q}"
else
	fTestSkip
fi

fTest dd85m 20260928-item16-dogfood-impossible-date
##	20260928 item 16: a pool file named for a date that cannot be, a 13th month,
##	stopped every run before shcl started, --no-update included. It is not one
##	of the runner's, so it is left alone.
if fHave pwsh; then
	dh="${tmpDir}/dfbaddate"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	mkdir -p "${dsrc}" "${dh}/.local/bin"
	printf '#!/bin/sh\necho held\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
	fDogfoodB(){ env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" pwsh -NoProfile -File "${repoDir}/utility/dogfood_shcl.ps1" "$@" 2>"${tmpDir}/df.err" ;}
	fDogfoodB x >/dev/null || true
	: > "${dh}/.local/bin/shcl_versions/shcl_20261399-000000"
	rc=0; out="$(fDogfoodB --no-update)" || rc=$?
	[[ "${out}" == held && "${rc}" == 0 ]] || fBad "dogfood_shcl.ps1 --no-update with an impossible pool date: ${out@Q} rc ${rc}: $(head -c 200 "${tmpDir}/df.err")"
	rc=0; out="$(fDogfoodB x)" || rc=$?
	[[ "${out}" == held && "${rc}" == 0 && -e "${dh}/.local/bin/shcl_versions/shcl_20261399-000000" ]] || fBad "dogfood_shcl.ps1 with an impossible pool date: ${out@Q} rc ${rc}, or the file went"
else
	fTestSkip
fi

fTest ddg6j 20261003-item5-dogfood-file-colon-args
##	Code review 20261003 item 5: the launchers start the runner with -File, so
##	a `-`-led argument with a colon reached shcl in two pieces. Through the
##	bash launcher, the way it is typed.
if fHave pwsh; then
	dh="${tmpDir}/dfcolon"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	mkdir -p "${dsrc}" "${dh}/.local/bin"
	#  shellcheck disable=2016  ## the stub's own $@ and $a.
	printf '#!/bin/sh\nfor a in "$@"; do printf "[%%s]\\n" "$a"; done\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
	#  shellcheck disable=2016  ## PowerShell's own $true, passed as typed.
	colonArgs=(get '--set=url=http://x' '-x:y' '-b:' c '-k:$true' '--z=1:2' -- '' 'a b')
	want="$(printf '[%s]\n' "${colonArgs[@]}")"
	got="$(env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" bash "${repoDir}/utility/dogfood_shcl" "${colonArgs[@]}" 2>/dev/null </dev/null || true)"
	[[ "${got}" == "${want}" ]] || fBad "dogfood_shcl changed its arguments on the way to shcl: ${got@Q} against ${want@Q}"
else
	fTestSkip
fi

fTest ddgt5 2026100408550401-dogfood-session-colon-args
##	Called from a session, an unquoted `-x:y` reached shcl as `y`. It wants
##	what a direct call passes, where `-x: y` is two arguments.
if fHave pwsh; then
	dh="${tmpDir}/dfsesscolon"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	mkdir -p "${dsrc}" "${dh}/.local/bin"
	#  shellcheck disable=2016  ## the stub's own $@ and $a.
	printf '#!/bin/sh\nfor a in "$@"; do printf "[%%s]\\n" "$a"; done\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
	cat > "${tmpDir}/dfsesscolon.ps1" <<'PSEOF'
Set-StrictMode -Version Latest
$o = @(& $args[0] --no-update a -x:y -x: y '-x:' y -k:$true)
$want = @('[a]', '[-x:y]', '[-x:]', '[y]', '[-x:]', '[y]', '[-k:True]')
if (($o -join '|') -cne ($want -join '|')) { "lost: came back [$($o -join '|')]" } else { 'done' }
PSEOF
	env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" pwsh -NoProfile -File "${repoDir}/utility/dogfood_shcl.ps1" x >/dev/null 2>&1 </dev/null || true
	out="$(env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" pwsh -NoProfile -File "${tmpDir}/dfsesscolon.ps1" "${repoDir}/utility/dogfood_shcl.ps1" 2>&1 </dev/null || true)"
	[[ "${out}" == "done" ]] || fBad "dogfood_shcl.ps1 from a session changed a colon argument: ${out@Q}"
else
	fTestSkip
fi

fTest ddg6k 20261003-item8-dogfood-legacy-quotes
##	Code review 20261003 item 8: the runner called shcl with its arguments as
##	they came, so under Windows PowerShell 5.1 an embedded quote never reached
##	shcl and an empty argument was left out. `zip="02134"` saved as a number at
##	exit 0. The Legacy mode of 7 builds the command line the same way, so it
##	stands in for 5.1. Same values as the retired shcl.ps1 wrapper's row
##	(20260928 item 4).
if fHave pwsh; then
	dh="${tmpDir}/dflegacy"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	mkdir -p "${dsrc}" "${dh}/.local/bin"
	#  shellcheck disable=2016  ## the stub's own $@ and $a.
	printf '#!/bin/sh\nfor a in "$@"; do printf "[%%s]\\n" "$a"; done\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
	#  shellcheck disable=2016,2028  ## PowerShell's own $variables and backslashes, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$PSNativeCommandArgumentPassing = "Legacy"'
		echo '$q = [string][char]34'
		echo '$vals = @(("zip=" + $q + "02134" + $q), ($q + "q" + $q), ("a" + $q + "b"), "", "C:\a b\", ("p\" + $q + "q"), ("x " + $q + "y" + $q + " z"))'
		echo '$o = @(& $args[0] --no-update @vals)'
		echo '$want = @($vals | ForEach-Object { "[" + $_ + "]" })'
		echo 'if (($o -join "|") -cne ($want -join "|")) { "lost: came back [$($o -join "|")]" } else { "done" }'
	} > "${tmpDir}/dflegacy.ps1"
	env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" pwsh -NoProfile -File "${repoDir}/utility/dogfood_shcl.ps1" x >/dev/null 2>&1 </dev/null || true
	out="$(env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" pwsh -NoProfile -File "${tmpDir}/dflegacy.ps1" "${repoDir}/utility/dogfood_shcl.ps1" 2>&1 </dev/null || true)"
	[[ "${out}" == "done" ]] || fBad "dogfood_shcl.ps1 under legacy argument passing: ${out@Q}"
else
	fTestSkip
fi

fTest dd6ys 20260924d-item6-dogfood-quiet-notes
##	20260924d item 6: the note that the fixed name was left alone came on every
##	run. It comes with the build that could not be linked, and not again.
if fHave pwsh; then
	dh="${tmpDir}/dfquiet"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	mkdir -p "${dsrc}" "${dh}/.local/bin"
	printf '#!/bin/sh\necho one\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
	echo mine > "${dh}/.local/bin/shcl"
	fDogfoodQ(){ env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" pwsh -NoProfile -File "${repoDir}/utility/dogfood_shcl.ps1" "$@" 2>"${tmpDir}/df.err" ;}
	fDogfoodQ x >/dev/null || true
	grep -q 'left alone' "${tmpDir}/df.err" || fBad "dogfood_shcl.ps1 did not say the fixed name was left alone when it took a build"
	fDogfoodQ x >/dev/null || true
	[[ ! -s "${tmpDir}/df.err" ]] || fBad "dogfood_shcl.ps1 repeated a note on a run that changed nothing: $(cat "${tmpDir}/df.err")"
else
	fTestSkip
fi

fTest desp5 2026110215202340-dogfood-literal-args-and-int
##	2026110215202340: pwsh on Linux and macOS expanded wildcards and ~ in what
##	the runner passed to shcl, through the bash launcher and from a session
##	alike. And on a terminal, the launcher said 0 after a Ctrl+C stopped shcl.
if fHave pwsh; then
	dh="${tmpDir}/dfliteral"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	dwork="${tmpDir}/dfliteral-work"
	mkdir -p "${dsrc}" "${dh}/.local/bin" "${dwork}"
	touch "${dwork}/a1" "${dwork}/a[1]" "${dwork}/b2"
	#  shellcheck disable=2016  ## the stub's own $@ and $a.
	printf '#!/bin/sh\nfor a in "$@"; do printf "[%%s]\\n" "$a"; done\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
	#  shellcheck disable=2088  ## a ~ that stays a ~ is the point.
	litArgs=('a[1]' 'a?' '*' '~' '~/x' 'x y' '' "it's" -- '--%')
	want="$(printf '[%s]\n' "${litArgs[@]}")"
	got="$(cd "${dwork}" && env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" bash "${repoDir}/utility/dogfood_shcl" "${litArgs[@]}" 2>/dev/null </dev/null || true)"
	[[ "${got}" == "${want}" ]] || fBad "dogfood_shcl changed its arguments on the way to shcl: ${got@Q} against ${want@Q}"
	cat > "${tmpDir}/dfliteral.ps1" <<'PSEOF'
Set-StrictMode -Version Latest
Set-Location -LiteralPath $args[1]
$o = @(& $args[0] --no-update 'a[1]' 'a?' '*' '~' "it's" a,b)
$want = @('[a[1]]', '[a?]', '[*]', '[~]', "[it's]", '[a]', '[b]')
if (($o -join '|') -cne ($want -join '|')) { "lost: came back [$($o -join '|')]" } else { 'done' }
PSEOF
	out="$(env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" pwsh -NoProfile -File "${tmpDir}/dfliteral.ps1" "${repoDir}/utility/dogfood_shcl.ps1" "${dwork}" 2>&1 </dev/null || true)"
	[[ "${out}" == "done" ]] || fBad "dogfood_shcl.ps1 from a session changed an argument: ${out@Q}"
	out="$(env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" pwsh -NoProfile -File "${repoDir}/utility/dogfood_shcl.ps1" --print-path --no-update 2>/dev/null </dev/null || true)"
	## The newest version by its own path, which the fixed name links to.
	[[ "${out}" == "${dh}/.local/bin/shcl_versions/"* && "${out}" -ef "${dh}/.local/bin/shcl" ]] || fBad "dogfood_shcl.ps1 --print-path gave ${out@Q}"
	rc=0; out="$(env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" pwsh -NoProfile -File "${repoDir}/utility/dogfood_shcl.ps1" --print-path get 2>&1 </dev/null)" || rc=$?
	[[ "${rc}" == 1 && "${out}" == *"doesn't take an argument"* ]] || fBad "dogfood_shcl.ps1 --print-path took an argument for shcl: ${out@Q} rc ${rc}"

	## pwsh's own Ctrl+C handling needs a terminal, so script gives it one. A
	## background job starts with INT ignored, which the helper puts back.
	if script --version 2>&1 | grep -q util-linux && fHave python3; then
		dh="${tmpDir}/dfint"
		dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
		mkdir -p "${dsrc}" "${dh}/.local/bin"
		#  shellcheck disable=2016  ## the stub's own $1.
		printf '#!/bin/sh\ntrap "exit 6" INT\n: > "$1"\nsleep 60\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
		cat > "${tmpDir}/dfint.py" <<'PYEOF'
import os, signal, subprocess, sys
pgidFile, home, launcher, marker, rcFile = sys.argv[1:6]
open(pgidFile, 'w').write(str(os.getpgrp()))
os.environ['HOME'] = home
signal.signal(signal.SIGINT, signal.SIG_IGN)
rc = subprocess.call(['bash', launcher, marker], preexec_fn=lambda: signal.signal(signal.SIGINT, signal.SIG_DFL))
open(rcFile, 'w').write(str(rc))
PYEOF
		env -u DISPLAY -u WAYLAND_DISPLAY script -qec "python3 -I '${tmpDir}/dfint.py' '${tmpDir}/dfint.pgid' '${dh}' '${repoDir}/utility/dogfood_shcl' '${tmpDir}/dfint.up' '${tmpDir}/dfint.rc'" /dev/null </dev/null >/dev/null 2>&1 &
		scriptPid=$!
		for ((i = 0; i < 600; i++)); do [[ -e "${tmpDir}/dfint.up" ]] && break; sleep 0.2; done
		if [[ -e "${tmpDir}/dfint.up" && -s "${tmpDir}/dfint.pgid" ]]; then
			kill -INT -- "-$(cat "${tmpDir}/dfint.pgid")" 2>/dev/null || true
			wait "${scriptPid}" || true
			[[ "$(cat "${tmpDir}/dfint.rc" 2>/dev/null)" == 6 ]] || fBad "dogfood_shcl did not give back shcl's exit code after an INT: $(cat "${tmpDir}/dfint.rc" 2>/dev/null)"
		else
			kill -- "${scriptPid}" 2>/dev/null || true
			wait "${scriptPid}" || true
			fBad "dogfood_shcl never started the build for the INT row"
		fi
	fi
else
	fTestSkip
fi

fTest dez7q 2026110613470326-dogfood-two-runs-one-build
##	2026110613470326: two runs as a build arrived copied it through one temp
##	name, so the second cut the file the first was about to rename, and the
##	fixed name was taken away before the new one was made. A Copy-Item stand-in
##	holds each copy at a gate, so the order is fixed: the first run has all but
##	its last piece written when the second starts its own copy, and the first
##	then finishes while the second still holds. The fixed name has to name a
##	whole build at every look.
if fHave pwsh; then
	dh="${tmpDir}/dfrace"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	dlink="${dh}/.local/bin/shcl"
	dgate="${tmpDir}/dfgate"
	mkdir -p "${dsrc}" "${dh}/.local/bin" "${dgate}"
	printf '#!/bin/sh\necho old\n' > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"; cp "${dsrc}/shcl" "${tmpDir}/dfrace-old"
	touch -d '2026-09-20 10:00 UTC' "${dsrc}/shcl"
	cat > "${tmpDir}/dfslow.ps1" <<'PSEOF'
function global:Copy-Item {
	[CmdletBinding()]
	param([string]$LiteralPath, [string]$Destination, [switch]$Force)
	$gate = $env:DFSLOW_GATE
	$role = $env:DFSLOW_ROLE
	$bytes = [IO.File]::ReadAllBytes($LiteralPath)
	$out = [IO.File]::Open($Destination, 'Create', 'Write', 'ReadWrite')
	try {
		if ($role -eq 'b') {
			$null = New-Item -ItemType File -Path "$gate/b-open" -Force
			while (-not (Test-Path -LiteralPath "$gate/go-b")) { Start-Sleep -Milliseconds 50 }
		}
		$cut = if ($role -eq 'a') { $bytes.Length - 65536 } else { $bytes.Length }
		$out.Write($bytes, 0, $cut)
		$out.Flush()
		if ($role -eq 'a') {
			$null = New-Item -ItemType File -Path "$gate/a-waiting" -Force
			while (-not (Test-Path -LiteralPath "$gate/go-a")) { Start-Sleep -Milliseconds 50 }
			$out.Write($bytes, $cut, $bytes.Length - $cut)
		}
	} finally { $out.Dispose() }
}
& $args[0] --print-path
PSEOF
	## fSlowRun HOME ROLE: role a holds before its last piece, b before its first.
	fSlowRun(){ env -u DISPLAY -u WAYLAND_DISPLAY HOME="$1" TZ=UTC DFSLOW_ROLE="$2" DFSLOW_GATE="${dgate}" pwsh -NoProfile -File "${tmpDir}/dfslow.ps1" "${repoDir}/utility/dogfood_shcl.ps1" </dev/null >/dev/null 2>&1 ;}
	fGateWait(){ local i; for ((i = 0; i < 600; i++)); do [[ -e "${dgate}/$1" ]] && return 0; sleep 0.1; done; return 1 ;}
	fSlowRun "${dh}" none
	[[ -L "${dlink}" ]] || fBad "dogfood_shcl.ps1 made no fixed name for the first build"
	head -c 1048576 /dev/urandom > "${dsrc}/shcl"; cp "${dsrc}/shcl" "${tmpDir}/dfrace-new"
	touch -d '2026-09-21 10:00 UTC' "${dsrc}/shcl"
	looks=''
	fLook(){
		local t; t="$(readlink "${dlink}" 2>/dev/null || true)"
		if [[ -z "${t}" ]]; then looks+=' none'
		elif ! cmp -s "${t}" "${tmpDir}/dfrace-new" && ! cmp -s "${t}" "${tmpDir}/dfrace-old"; then looks+=" ${t##*/}"
		fi
	}
	fSlowRun "${dh}" a & race1=$!
	if fGateWait a-waiting; then
		fSlowRun "${dh}" b & race2=$!
		fGateWait b-open || fBad "dogfood_shcl.ps1's second run never started its copy"
		: > "${dgate}/go-a"
		while kill -0 "${race1}" 2>/dev/null; do fLook; sleep 0.05; done
		for ((i = 0; i < 20; i++)); do fLook; sleep 0.05; done
		: > "${dgate}/go-b"
		while kill -0 "${race2}" 2>/dev/null; do fLook; sleep 0.05; done
		wait "${race2}" || true
	else
		fBad "dogfood_shcl.ps1's first run never reached its copy"
		: > "${dgate}/go-a"
	fi
	wait "${race1}" || true
	fLook
	[[ -z "${looks}" ]] || fBad "dogfood_shcl.ps1's fixed name did not name a whole build at every look:${looks}"
	cmp -s "$(readlink "${dlink}")" "${tmpDir}/dfrace-new" || fBad "dogfood_shcl.ps1 ended on something other than the whole new build"
	left="$(find "${dh}/.local/bin" \( -name '*.partial' -o -name '*.new' \) -printf '%f ')"
	[[ -z "${left}" ]] || fBad "dogfood_shcl.ps1 left temp files behind: ${left}"
	fTest dez7r 2026110613470326-dogfood-killed-copy-leaves-nothing
	##	2026110613470326: each run copies through a temp name of its own, so a
	##	run killed mid-copy leaves one that no later run would reuse. The next
	##	run clears it, and still takes the build whole.
	dh="${tmpDir}/dfkill"
	dsrc="${dh}/synced/0-0/common/exec/util/linux/bin"
	dgate="${tmpDir}/dfgate-kill"
	mkdir -p "${dsrc}" "${dh}/.local/bin" "${dgate}"
	head -c 1048576 /dev/urandom > "${dsrc}/shcl"; chmod +x "${dsrc}/shcl"
	touch -d '2026-09-21 10:00 UTC' "${dsrc}/shcl"
	env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" TZ=UTC DFSLOW_ROLE=a DFSLOW_GATE="${dgate}" pwsh -NoProfile -File "${tmpDir}/dfslow.ps1" "${repoDir}/utility/dogfood_shcl.ps1" </dev/null >/dev/null 2>&1 &
	killed=$!
	fGateWait a-waiting || fBad "dogfood_shcl.ps1 was never seen mid-copy"
	compgen -G "${dh}/.local/bin/shcl_versions/*.partial" > /dev/null || fBad "dogfood_shcl.ps1 mid-copy had no temp file to leave"
	kill -KILL "${killed}" 2>/dev/null || true
	{ wait "${killed}"; } 2>/dev/null || true
	out="$(env -u DISPLAY -u WAYLAND_DISPLAY HOME="${dh}" TZ=UTC pwsh -NoProfile -File "${repoDir}/utility/dogfood_shcl.ps1" --print-path </dev/null 2>/dev/null || true)"
	left="$(find "${dh}/.local/bin" \( -name '*.partial' -o -name '*.new' \) -printf '%f ')"
	[[ -z "${left}" ]] || fBad "dogfood_shcl.ps1 left a killed run's temp file: ${left}"
	cmp -s "${out}" "${dsrc}/shcl" || fBad "dogfood_shcl.ps1 did not take the build whole after a killed run: ${out@Q}"
else
	fTestSkipBlock
fi

fTest dd6yz 20260924d-idea1-dogfood-dests
##	20260924d idea 1: stage 7 fell back to ~/.local/bin, where shcl is the
##	dogfood runner's link and the installer's, and a copy there replaced the
##	link with a regular file both then refused.
# shellcheck disable=SC2016  ## expands in the child shell
dests="$(HOME=/h bash -c 'set +u; source "$1"; printf "%s\n" "${DOGFOOD_FIXED_DESTS[@]}"' _ "${repoDir}/cicd/config.bash")"
if grep -qxF '/h/.local/bin' <<< "${dests}"; then fBad "stage 7 can drop the binary over the dogfood runner's link: ${dests//$'\n'/ }"; fi

fTest dd2gp 20260924c-idea9-dogfood-binary-in-use
##	20260924c idea 9: the dogfood stage copied over a binary that was running.
##	It asks /proc first now.
eval "$(sed -n '/^fInUse()/,/^}/p' "${repoDir}/cicd/cicd.bash")"
if ! declare -F fInUse >/dev/null; then
	fBad "cicd.bash no longer has fInUse"
elif [[ -d /proc/self ]]; then
	fRunningCopy "${tmpDir}/inuse-bin"; inusePid=$!
	sleep 0.3
	fInUse "${tmpDir}/inuse-bin" || fBad "cicd.bash did not see a running dogfood binary"
	kill "${inusePid}" 2>/dev/null || true; wait "${inusePid}" 2>/dev/null || true
	fInUse "${tmpDir}/inuse-bin" && fBad "cicd.bash called an idle dogfood binary running"
	# shellcheck disable=SC2016  ## cicd.bash's own text, matched literally
	grep -qF 'fInUse "${dogfood_dest}/${EXE_NAME}"' "${repoDir}/cicd/cicd.bash" || fBad "cicd.bash no longer asks whether the dogfood binary is running"
	# shellcheck disable=SC2016  ## cicd.bash's own text, matched literally
	grep -qF 'fInUse "${x_dest}/${EXE_NAME}${x_ext}"' "${repoDir}/cicd/cicd.bash" || fBad "cicd.bash no longer asks whether a cross-built dogfood binary is running"
fi

fTest dc7gc 20260904-25-largedoc-small-size
##	20260904 item 25: largedoc's memory ceilings were strictly per input MiB, so
##	at one MiB the runtime's own footprint failed a healthy tree. Run the gate
##	small, which is exactly the size a developer shrinks it to.
if [[ -x "${cli}" && -x "${repoDir}/source/go/shcl" && -x "${repoDir}/source/c/shcl" ]]; then
	out="$(bash "${repoDir}/cicd/utility/largedoc.bash" --mib 1 "rust|${cli}" "go|${repoDir}/source/go/shcl" "python|${repoDir}/source/python/cmd/shcl/main.py" "c|${repoDir}/source/c/shcl" 2>&1 || true)"
	[[ "${out}" == *"OK"* && "${out}" != *"TOO BIG"* ]] || fBad "largedoc --mib 1 fails on a healthy tree: $(tail -n 3 <<<"${out}")"
else
	fTestSkip
fi

fTest dd86e 20260928-item18-closed-items-test-parent
##	20260928 item 18: check-docs' closed-items check took the nearest closed item
##	above as the parent, so an item under a review round's heading bullet passed
##	on a Test line from an item above the round. The check's Python is lifted
##	out by text and run on a small backlog: one borrowed line must be named,
##	and an item inside a closed item with a Test line, or under a plain bullet
##	inside one, must not.
docs="${repoDir}/cicd/utility/check-docs.bash"
awk -v id=dd72g '$1 == "fTest" && $2 == id {on = 1} on && /<<.PYEOF.$/ {py = 1; next} py && /^PYEOF$/ {exit} py' "${docs}" > "${tmpDir}/closed.py"
{
	printf '## Done\n\n'
	printf -- '- \u2705 Earlier item.\n\t- Test case: t0.\n\n'
	printf -- '- Code review X:\n\n\t- \u2705 Borrowed item.\n\t\t- Opened: 1\n\n'
	printf -- '- \u2705 Parent item.\n\t- Test case: t1.\n\t- \u2705 Child item.\n\t- Languages:\n\t\t- \u2705 Grandchild item.\n'
} > "${tmpDir}/closed.md"
if [[ ! -s "${tmpDir}/closed.py" ]]; then
	fBad "the closed-items check was not found in check-docs.bash"
else
	out="$(python3 "${tmpDir}/closed.py" "${tmpDir}/closed.md" 2>&1 || true)"
	[[ "${out}" == *"Borrowed item"* && "${out}" != *"Child item"* && "${out}" != *"Grandchild"* && "${out}" != *"Traceback"* ]] \
		|| fBad "closed-items check on a fixture backlog said: ${out@Q}"
fi

fTest ddzwm 20261014b-2-check-docs-feeds-keep-their-exit
##	20261014b item 2: a check-docs loop fed by `done < <(...)` passed when the
##	script feeding it crashed, since its exit status went nowhere. Each feed is
##	captured first now, as `hits="$(...)" || fFeedBad $?`. A copy with every
##	feed made to exit 3 after its output has to fail each test holding one, by
##	name, and the old form may not come back.
cdFeed="${tmpDir}/cdfeed"
mkdir -p "${cdFeed}/include"
cp "${repoDir}/cicd/utility/include/test-id.bash" "${repoDir}/cicd/utility/include/safe-rm.bash" "${cdFeed}/include/"
: > "${cdFeed}/sites"
awk -v sites="${cdFeed}/sites" '
	$1 == "fTest" { name = $3 }
	sub(/\)" \|\| fFeedBad \$\?$/, "\nexit 3)\" || fFeedBad $?") { print name > sites }
	{ print }' "${docs}" > "${cdFeed}/check-docs.bash"
nFeeds="$(wc -l < "${cdFeed}/sites")"
((nFeeds >= 30)) || fBad "found ${nFeeds} fFeedBad feeds in check-docs.bash, too few to trust; has the form changed?"
nOld="$(grep -v '^[[:space:]]*#' "${docs}" | grep -c 'done < <(' || true)"
((nOld == 0)) || fBad "check-docs.bash has ${nOld} loop(s) fed by done < <(...), which drops the feed's exit status"
out="$(env -u SHCL_GATE_STRICT SHCL_GATE_SKIPS=/dev/null bash "${cdFeed}/check-docs.bash" "${repoDir}" 2>&1 || true)"
feedNames="$(sort -u "${cdFeed}/sites")"
while IFS= read -r name; do
	[[ -n "${name}" ]] || continue
	grep -qE "^SKIP [^ ]+ check-docs ${name}$" <<<"${out}" && continue
	grep -qF "check-docs: ${name}: the step feeding this check exited 3" <<<"${out}" \
		|| fBad "check-docs' ${name} did not fail with its feed exiting 3"
done <<<"${feedNames}"

fTest ddzwn 20261014b-2-check-docs-python-crash-fails
##	The same the way it happened: python3 prints what it found and exits 1, as
##	a traceback does. The checks a script feeds have to fail.
mkdir -p "${tmpDir}/pycrash"
printf '#!/bin/sh\n"%s" "$@"\nexit 1\n' "$(command -v python3)" > "${tmpDir}/pycrash/python3"
chmod +x "${tmpDir}/pycrash/python3"
# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
out="$(PATH="${tmpDir}/pycrash:${PATH}" env -u SHCL_GATE_STRICT SHCL_GATE_SKIPS=/dev/null bash "${docs}" 2>&1 || true)"
for id in ddydt dd72g ddymm ddzx2; do
	grep -qE "^FAIL ${id} check-docs " <<<"${out}" || fBad "check-docs' ${id} passed with python3 exiting 1 after its output"
done

fTest de1a8 2026101514324719-check-docs-feeds-stay-guarded
##	Code review 20261015 item 19: ddzwm finds the feeds by their guard, so one
##	whose `|| fFeedBad $?` turned into `|| true` dropped out of its count and
##	passed, and that's the form that hid real git errors. So every loop check-docs
##	feeds from a variable has to fill it through fFeedBad, and no capture may end
##	in `)" || true`. The listed ones were `<<<` loops before that item, over sed,
##	grep or git, and were left with the `|| true` inside.
feedOld="defaultOps drifted editOpts exitRows flameKeys noted retiredCodes"
out="$(FEED_OLD="${feedOld}" awk '
	BEGIN { n = split(ENVIRON["FEED_OLD"], o, " "); for (i = 1; i <= n; i++) old[o[i]] = 1 }
	/^[[:space:]]*#/ { next }
	/^[[:space:]]*(local[[:space:]]+)?[A-Za-z_][A-Za-z0-9_]*="\$\(/ {
		v = $0; sub(/^[[:space:]]*(local[[:space:]]+)?/, "", v); sub(/=.*/, "", v); open = v
	}
	open != "" && /\)"([[:space:]]*\|\|.*)?$/ {
		if ($0 ~ /\)"[[:space:]]*\|\|[[:space:]]*true/) print FNR ": " open "=\"$(...)\" || true hides the feed exit"
		guarded[open] = ($0 ~ /\)" \|\| fFeedBad \$\?$/); open = ""
	}
	match($0, /done <<<"\$\{[A-Za-z_][A-Za-z0-9_]*\}"/) {
		v = substr($0, RSTART + 11, RLENGTH - 13); loops++
		if (!(v in old) && !guarded[v]) print FNR ": the loop over " v " reads a capture that skips fFeedBad"
	}
	END { print "loops " loops + 0 }' "${docs}")"
nLoops="$(sed -n 's/^loops //p' <<<"${out}")"
((nLoops >= 30)) || fBad "found ${nLoops} loops fed from a variable in check-docs.bash, too few to trust; has the form changed?"
while IFS= read -r hit; do
	[[ -z "${hit}" || "${hit}" == "loops "* ]] || fBad "check-docs.bash:${hit}"
done <<<"${out}"

fTest de113 20261015-15-fenced-hash-is-no-heading
##	Code review 20261015 item 15: installer-doc-pointers took a `#` line in a
##	code fence for a heading, so an installer link to a typo passed. Both link
##	checks are lifted out with check-docs' opening lines and run on a fixture
##	repo, where a fenced `# typo anchor` has to make no anchor for either.
cdAnc="${tmpDir}/cdanchor"
mkdir -p "${cdAnc}/include" "${cdAnc}/repo/project"
cp "${repoDir}/cicd/utility/include/test-id.bash" "${repoDir}/cicd/utility/include/safe-rm.bash" "${cdAnc}/include/"
awk 'BEGIN {on = 1} $1 == "fTest" {on = ($2 == "ddzx2" || $2 == "ddymm")} on' "${docs}" > "${cdAnc}/check-docs.bash"
printf '\nfTestEnd\n((nBad == 0))\n' >> "${cdAnc}/check-docs.bash"
ancUrl="https://github.com/yottacore/shcl/blob/main/project/install.md"
printf '#!/usr/bin/env bash\n# see %s#typo-anchor\n# see %s#real-heading\n' "${ancUrl}" "${ancUrl}" > "${cdAnc}/repo/install.bash"
printf '# see %s#real-heading\n' "${ancUrl}" > "${cdAnc}/repo/install.ps1"
printf '# Install\n\n## Real heading\n\n~~~bash\n# typo anchor\n~~~\n' > "${cdAnc}/repo/project/install.md"
printf -- '- [a](project/install.md#typo-anchor)\n- [b](project/install.md#real-heading)\n' > "${cdAnc}/repo/links.md"
(unset GIT_DIR GIT_WORK_TREE; git init -q -b main "${cdAnc}/repo" && git -C "${cdAnc}/repo" add install.bash install.ps1 project/install.md links.md)
out="$(env -u SHCL_GATE_STRICT SHCL_GATE_SKIPS=/dev/null bash "${cdAnc}/check-docs.bash" "${cdAnc}/repo" 2>&1)" && ancRc=0 || ancRc=$?
[[ "${ancRc}" == 1 && "${out}" == *"install.bash: links to ${ancUrl}#typo-anchor, and no heading in project/install.md makes #typo-anchor"* \
	&& "${out}" == *"links.md:1: links to project/install.md#typo-anchor, and no heading there makes #typo-anchor"* \
	&& "${out}" != *"#real-heading,"* && "${out}" != *"exited"* && "${out}" != *"Traceback"* ]] \
	|| fBad "check-docs' link checks on a fenced # line said (exit ${ancRc}): ${out@Q}"

fTest dd86p 20260928-item19-skipped-block-names-its-tests
##	20260928 item 19: a block skipped for a missing tool printed a skip line for
##	the test opened before it and nothing for the tests inside it. The helper
##	reads the block out of the calling script, so it is run on a script here,
##	nested blocks, a one-line else and a function included.
{
	printf '%s\n' 'testWhere=t testCounter=nBad; nBad=0' "source '${repoDir}/cicd/utility/include/test-id.bash'"
	printf '%s\n' 'fTest A1 first' 'if false; then' '	fTest B2 nested' '	if true; then' '		fTest C3 deeper' '	fi' 'else' '	fTestSkipBlock' 'fi'
	printf '%s\n' 'fTest D4 after' 'fg(){' '	fTest E5 in-function' '	if false; then' '		fTest F6 fn-nested' '	else fTestSkipBlock; fi' '}' 'fg' 'fTestEnd'
} > "${tmpDir}/skipblock.bash"
out="$(bash "${tmpDir}/skipblock.bash" 2>&1 | tr '\n' ' ' || true)"
[[ "${out}" == "SKIP A1 t first SKIP B2 t nested SKIP C3 t deeper PASS D4 t after SKIP E5 t in-function SKIP F6 t fn-nested " ]] \
	|| fBad "fTestSkipBlock on a fixture script printed: ${out@Q}"

fTest dd86w 20260928-idea6-test-ids-strays
##	20260928 idea 6: a Rust test outside lib.rs and tests/, a Go test whose
##	parameter is not t, and one under the Go CLI's module ran with no ID, and
##	test-ids.py said nothing. A fake tree holds one of each, and a placed one.
ti="${tmpDir}/tids"
mkdir -p "${ti}/cicd/utility" "${ti}/project/conformance" "${ti}/source/rust/src" "${ti}/source/go/cmd/shcl"
cp "${repoDir}/cicd/utility/test-ids.py" "${ti}/cicd/utility/"
printf 'rows=(\n)\nsaveCases=(\n)\n' > "${ti}/cicd/utility/cli-regress.bash"
printf 'workloads=(\n)\n' > "${ti}/cicd/utility/perf-gate.bash"
printf '#[cfg(test)]\nmod t {\n\t#[test]\n\tfn x() {}\n}\n' > "${ti}/source/rust/src/other.rs"
printf 'package shcl\n\nfunc TestTT(tt *testing.T) {\n}\n\nfunc TestOk(t *testing.T) {\n\tdefer testID(t, "d9eyd")\n}\n' > "${ti}/source/go/x_test.go"
printf 'package main\n\nfunc TestCmd(t *testing.T) {\n}\n' > "${ti}/source/go/cmd/shcl/main_test.go"
if git -C "${ti}" init -q -b main 2>/dev/null && git -C "${ti}" add -A 2>/dev/null; then
	out="$(python3 "${ti}/cicd/utility/test-ids.py" check 2>&1 || true)"
	n="$(grep -c 'a test in a place the tables here do not know' <<<"${out}" || true)"
	[[ "${n}" == 3 && "${out}" == *"other.rs:3:"* && "${out}" == *"x_test.go:3:"* && "${out}" == *"main_test.go:3:"* ]] \
		|| fBad "test-ids.py on three misplaced tests said: ${out@Q}"
else
	fBad "could not make the fake tree for test-ids.py"
fi
fTest de115 20261015-17-test-ids-commented-marker
##	Code review 20261015 item 17: a commented-out Python, C or Bash marker
##	read as a live test, where a commented-out Rust or Go test is none. Each
##	language's live marker has to be found and its commented ones not.
mkdir -p "${ti}/source/python/tests" "${ti}/source/c/tests"
printf '\ttest_id("tpy01", "live")\n\t# test_id("tpy02", "gone")\n#\ttest_id("tpy01", "gone_twin")\n' > "${ti}/source/python/tests/t.py"
printf '\ttest_id("tc001", "live");\n\t// test_id("tc002", "gone");\n/*\n\ttest_id("tc003", "gone");\n*/ test_id("tc004", "live_after");\n\tf(); /* x */ test_id("tc005", "live_mid");\n' > "${ti}/source/c/tests/t.c"
## The IDs go in through %s, or this line would read as 3 tests here.
printf 'fTest %s live\n# fTest %s gone\n\t#fTest %s gone\n' tsh01 tsh02 tsh03 > "${ti}/cicd/utility/t.bash"
out="$(python3 "${ti}/cicd/utility/test-ids.py" find tpy01 tpy02 tc001 tc002 tc003 tc004 tc005 tsh01 tsh02 tsh03 2>&1 || true)"
want="tpy01  source/python/tests/t.py:1
tpy02  not found
tc001  source/c/tests/t.c:1
tc002  not found
tc003  not found
tc004  source/c/tests/t.c:5
tc005  source/c/tests/t.c:6
tsh01  cicd/utility/t.bash:1
tsh02  not found
tsh03  not found"
[[ "$(sort <<<"${out}")" == "$(sort <<<"${want}")" ]] || fBad "test-ids.py find on commented-out markers said: ${out@Q}"
fTest demvq 2026102416250080-crockford-minute-ids
##	IDs are Crockford base 32 minutes since 2000, per the shared CICD rules,
##	and a marker left on an old base 62 ID fails the check rather than run
##	unlisted.
out="$(python3 "${ti}/cicd/utility/test-ids.py" when decp8 2>&1 || true)"
[[ "${out}" == "decp8  2026-10-24 22:00 UTC" ]] || fBad "test-ids.py when decp8 said: ${out@Q}"
out="$(python3 "${ti}/cicd/utility/test-ids.py" new 2 2>&1 || true)"
[[ "${out}" =~ ^[0-9a-hjkmnp-tv-z]{5}$'\n'[0-9a-hjkmnp-tv-z]{5}$ ]] || fBad "test-ids.py new 2 said: ${out@Q}"
printf 'fTest %s old\n' EtDCDE7 > "${ti}/cicd/utility/t2.bash"
out="$(python3 "${ti}/cicd/utility/test-ids.py" check 2>&1 || true)"
[[ "${out}" == *"t2.bash:1: an ID in the old base 62 form: EtDCDE7"* ]] || fBad "test-ids.py check on an old base 62 ID said: ${out@Q}"

fTest dep9x 2026102416250070-closed-items-name-a-test-id
##	Each closed bug, feature or enhancement names its test's ID, or says why it
##	has none, or names children that do. A row named only by its test's name
##	is listed with the ID it could give. Tasks, open items and a Test
##	environment row don't count, and --since leaves out what closed before.
bl="${tmpDir}/idgaps.md"
# shellcheck disable=SC2016  ## the backticks are markdown
{
	printf '## Issues\n\n'
	printf -- '- Named\n\t- ID: 1000000000000001\n\t- Type: Bug\n\t- Status: Closed\n\t- Closed reason: Done\n\t- Test case: shell-regress `demvq`.\n\t- Closed: 20261102\n\n'
	printf -- '- Unnamed\n\t- ID: 1000000000000002\n\t- Type: Feature\n\t- Status: Closed\n\t- Closed reason: Done\n\t- Test environment: `demvq` box\n\t- Test case: the corpus case.\n\t- Closed: 20261102\n\n'
	printf -- '- Reasoned\n\t- ID: 1000000000000003\n\t- Type: Enhancement\n\t- Status: Closed\n\t- Closed reason: Done\n\t- Test case: none, a comment.\n\t- Closed: 20261102\n\n'
	printf -- '- Good parent\n\t- Type: Enhancement\n\t- Status: Closed\n\t- Closed reason: Done\n\t- Test case: the children'"'"'s, 1000000000000001 and 1000000000000003.\n\t- Closed: 20261102\n\n'
	printf -- '- Bad parent\n\t- Type: Enhancement\n\t- Status: Closed\n\t- Closed reason: Done\n\t- Test case: the children'"'"'s, 1000000000000002.\n\t- Closed: 20261102\n\n'
	printf -- '- A task\n\t- Type: Task\n\t- Status: Closed\n\t- Closed reason: Done\n\t- Test case: the rest.\n\n'
	printf -- '- Still open\n\t- Type: Bug\n\t- Status: Queued\n\n'
	printf -- '- Closed early\n\t- Type: Bug\n\t- Status: Closed\n\t- Closed reason: Done\n\t- Test case: the old one.\n\t- Closed: 20261001-120000\n\n'
	printf -- '- Moot one\n\t- Type: Bug\n\t- Status: Closed\n\t- Closed reason: Moot\n\t- Closed: 20261102\n\n'
	printf -- '- Old spelling\n\t- Type: Bug\n\t- Status: Done\n\t- Test case: the old one.\n\t- Closed: 20261001-120000\n\n'
	printf '## Old format\n\n#### Done - Bugs\n\n'
	printf -- '- \u2705 Legacy by name.\n\t- Pinned by: corpus `001-messy-cities`.\n\n'
	printf -- '- \u2705 Legacy by ID.\n\t- Test: `demvq`.\n\t- \u2705 Legacy child.\n\n'
	printf -- '- \u2705 Legacy none.\n\t- Test case: None, docs only.\n'
} > "${bl}"
out="$(python3 "${repoDir}/cicd/utility/test-ids.py" backlog "${bl}" 2>&1)" && rc=0 || rc=$?
got="$(sed -n 's/^idgaps\.md:[0-9]*: //p' <<<"${out}" | tr '\n' '|')"
[[ "${rc}" == 1 && "${got}" == "Unnamed|Bad parent|Closed early|Old spelling|"*" Legacy by name.|" && "${out}" == *$'\tcould name: d9s1g (001-messy-cities)'* && "${out}" == *"5 closed item(s) name no test ID"* ]] \
	|| fBad "test-ids.py backlog on a fixture said (exit ${rc}): ${out@Q}"
out="$(python3 "${repoDir}/cicd/utility/test-ids.py" backlog --since=20261101 "${bl}" 2>&1)" && rc=0 || rc=$?
got="$(sed -n 's/^idgaps\.md:[0-9]*: //p' <<<"${out}" | tr '\n' '|')"
[[ "${rc}" == 1 && "${got}" == "Unnamed|Bad parent|" ]] || fBad "test-ids.py backlog --since on a fixture said (exit ${rc}): ${out@Q}"
out="$(python3 "${repoDir}/cicd/utility/test-ids.py" backlog --since=20991231 "${bl}" 2>&1)" && rc=0 || rc=$?
[[ "${rc}" == 0 && "${out}" == "test-ids: OK ("*")" ]] || fBad "test-ids.py backlog with nothing in range said (exit ${rc}): ${out@Q}"

fTest dc0b5 check-completions-option-less-subcommand
##	The completions check against a subcommand that takes no options. One side
##	emitted a row for it and the other dropped any row with an empty option
##	list, so the two could never agree however the completions wrote it - a
##	lint failure blaming the completions on the day such a subcommand is added.
##	The fixture is the real files with one added, so the check runs against the
##	extractors as shipped rather than a hand-written stand-in.
gate="${repoDir}/cicd/utility/check-completions.bash"
if [[ -x "${gate}" ]]; then
	fix="${tmpDir}/optless"
	mkdir -p "${fix}/source/rust/src" "${fix}/source/completions"
	##	20260920 idea 7: a replace whose anchor has moved does nothing and says
	##	nothing. One broken anchor leaves the row failing for the wrong reason,
	##	and all six broken leaves it comparing the real files with each other
	##	and passing. Every replace is checked and names the anchor it wanted.
	fixRc=0
	python3 - "${repoDir}" "${fix}" > "${tmpDir}/optless.log" 2>&1 <<'PYEOF' || fixRc=$?
import sys
repo, fix = sys.argv[1], sys.argv[2]
TAB = chr(9)
NL = chr(10)

def sub(text, old, new, what):
    out = text.replace(old, new, 1)
    if out == text:
        sys.exit("anchor not found: " + what)
    return out

s = open(repo + "/source/rust/src/main.rs").read()
arm = TAB * 2 + '"count" => &['
s = sub(s, arm, TAB * 2 + '"ping" => &[],' + NL + arm, "main.rs: the option-less arm of allowed_opts")
s = sub(s, TAB + '"explain",' + NL + "];", TAB + '"explain",' + NL + TAB + '"ping",' + NL + "];", "main.rs: the end of COMMANDS")
disp = TAB * 2 + '"paths" => do_paths(o),'
hl = "  shcl paths [options] FILE "
s = sub(s, hl, "  shcl ping                              say nothing" + NL + hl, "main.rs: the paths line of the help")
s = sub(s, disp, disp + NL + TAB * 2 + '"ping" => 0,', "main.rs: the paths line of the dispatch")
open(fix + "/source/rust/src/main.rs", "w").write(s)
for name in ("shcl.bash", "_shcl"):
    c = open(repo + "/source/completions/" + name).read()
    row = TAB * 2 + "count)           echo '--strictness"
    c = sub(c, row, TAB * 2 + "ping)            echo '' ;;" + NL + row, name + ": the option row for count")
    if name == "shcl.bash":
        c = sub(c, "paths migrate upgrade tokens explain help", "paths migrate upgrade tokens explain ping help", name + ": the command list")
    else:
        pl = TAB * 2 + "'paths:print every field path in the document'"
        c = sub(c, pl, pl + NL + TAB * 2 + "'ping:say nothing'", name + ": the paths description")
    open(fix + "/source/completions/" + name, "w").write(c)
PYEOF
	if ((fixRc != 0)); then
		fBad "the check-completions fixture did not build: $(cat "${tmpDir}/optless.log")"
	elif ! out="$("${gate}" "${fix}" 2>&1)"; then
		fBad "check-completions rejects an option-less subcommand the completions list correctly: ${out}"
	fi
else
	fBad "cicd/utility/check-completions.bash is gone or not executable, so its row checks nothing"
fi

fTest dc0bt installers-help-version-refusals
##	Both bash installers used to heredoc their own source header, so the help
##	opened with the file name as a comment and every wrapped line had a `##`
##	and a hard tab. The PowerShell installer printed clean prose, so the two
##	documented installers spoke in different registers.
for inst in install.bash install-dev.bash; do
	[[ -f "${repoDir}/${inst}" ]] || continue
	help="$(bash "${repoDir}/${inst}" --help 2>&1 || true)"
	if grep -q '^##' <<<"${help}"; then
		fBad "${inst} --help prints comment markup"
	fi
	if grep -qP '\t' <<<"${help}"; then
		fBad "${inst} --help prints hard tabs, which render raggedly off tab width 8"
	fi
	[[ -n "${help}" ]] || fBad "${inst} --help printed nothing"
	##	2026110215285718: --help was missing from both option lists. Every long
	##	option the argument loop takes is listed.
	while IFS= read -r opt; do
		grep -qE -- "^  ${opt}[ ,]" <<<"${help}" || fBad "${inst} --help does not list ${opt}"
	done < <(grep -oE '^		(-[a-z]\|)?--[a-z-]+' "${repoDir}/${inst}" | grep -oE -- '--[a-z-]+$' | sort -u)
	##	20260803 item 24: the help was read back out of the script's own file,
	##	which the one-liner's pipe does not leave, so it printed nothing at exit
	##	0. And an option given no value ended the run with nothing said.
	help="$(bash <(cat "${repoDir}/${inst}") --help 2>&1 || true)"
	[[ "${help}" == *"Usage (one-liner):"* ]] || fBad "${inst} --help through the one-liner's pipe: $(head -n 4 <<<"${help}")"
	opt=--dir; [[ "${inst}" == install.bash ]] && opt=--target
	rc=0; out="$(bash "${repoDir}/${inst}" "${opt}" 2>&1 </dev/null)" || rc=$?
	[[ "${rc}" != 0 && "${out}" == *"missing value for ${opt}"* ]] || fBad "${inst} ${opt} with no value (exit ${rc}): ${out@Q}"
	##	20260924c ideas 1 and 2: the installer names its own version, and every
	##	run opens and ends on a blank line, a refusal included. Byte for byte,
	##	since a substitution would eat the blank lines this is about.
	ver="$(sed -n 's/^installer_version="\(.*\)"$/\1/p' "${repoDir}/${inst}")"
	rc=0; bash "${repoDir}/${inst}" --version >"${tmpDir}/iv.out" 2>"${tmpDir}/iv.err" </dev/null || rc=$?
	if ! { [[ "${rc}" == 0 && -n "${ver}" && ! -s "${tmpDir}/iv.err" ]] && cmp -s "${tmpDir}/iv.out" <(printf '\n%s %s\n\n' "${inst}" "${ver}"); }; then
		fBad "${inst} --version (exit ${rc}): $(od -c "${tmpDir}/iv.out" | head -n 3)"
	fi
	rc=0; bash "${repoDir}/${inst}" --bogus >"${tmpDir}/iv.out" 2>"${tmpDir}/iv.err" </dev/null || rc=$?
	if ! { [[ "${rc}" == 1 ]] && cmp -s "${tmpDir}/iv.out" <(printf '\n') && cmp -s "${tmpDir}/iv.err" <(printf '%s: unknown option: --bogus\n\n' "${inst}"); }; then
		fBad "${inst} does not open and end a refusal on a blank line (exit ${rc}): $(od -c "${tmpDir}/iv.out" "${tmpDir}/iv.err" | head -n 5)"
	fi
	[[ "${help}" == $'\n'* ]] || fBad "${inst} --help does not open on a blank line"
	[[ "$(tail -c 2 < <(bash "${repoDir}/${inst}" --help 2>&1 </dev/null) | od -An -c | tr -d ' ')" == '\n\n' ]] \
		|| fBad "${inst} --help does not end on a blank line"
done

fTest dc0bv install-bash-uninstall-names-leftovers
##	The bash uninstall reported "removed" while leaving a directory full of files
##	it had not installed. The PowerShell installer already said so; this is the
##	same wording on the bash side.
if [[ -f "${repoDir}/install.bash" ]]; then
	fake="${tmpDir}/fakehome"
	mkdir -p "${fake}/.local/share/shcl"
	out="$(HOME="${fake}" bash "${repoDir}/install.bash" --target user --uninstall --yes 2>&1 || true)"
	grep -q '^removed$' <<<"${out}" || fBad "install.bash --uninstall of an empty dir did not report a clean removal: ${out}"
	mkdir -p "${fake}/.local/share/shcl"
	printf 'x\n' > "${fake}/.local/share/shcl/not-ours.txt"
	out="$(HOME="${fake}" bash "${repoDir}/install.bash" --target user --uninstall --yes 2>&1 || true)"
	grep -q "didn't put there" <<<"${out}" || fBad "install.bash --uninstall said nothing about the files it left behind: ${out}"
	[[ -f "${fake}/.local/share/shcl/not-ours.txt" ]] || fBad "install.bash --uninstall removed a file it did not install"
else
	fBad "install.bash is gone, so its uninstall row checks nothing"
fi

fTest dd51s 20260829-20-no-terminal-prompt
##	20260829 item 20: with no terminal, the prompt's open of /dev/tty failed
##	out loud ahead of the message saying so. setsid leaves no terminal, and the
##	uninstall asks before it touches anything. install-dev.bash's prompt is run
##	the same way in check-install-dev.bash; the install prompt waits on the
##	network, so every site is also held to the order.
if fHave setsid; then
	## An install dir to remove, or the uninstall says there is nothing to do
	## before it asks.
	mkdir -p "${tmpDir}/ttyhome/.local/share/shcl"
	rc=0; HOME="${tmpDir}/ttyhome" setsid -w bash "${repoDir}/install.bash" --uninstall --target=user >/dev/null 2>"${tmpDir}/tty.err" </dev/null || rc=$?
	[[ "${rc}" == 1 && "$(head -n1 "${tmpDir}/tty.err")" == "install.bash: no terminal to confirm on - pass --yes" ]] \
		|| fBad "install.bash with no terminal does not say so first (exit ${rc}): $(head -n1 "${tmpDir}/tty.err")"
else
	fTestSkip
fi
ttyReads="$(grep -n -F '</dev/tty' "${repoDir}/install.bash" "${repoDir}/install-dev.bash" || true)"
n="$(grep -c . <<<"${ttyReads}" || true)"
((n >= 3)) || fBad "found ${n} of the three terminal prompts in install.bash and install-dev.bash"
while IFS= read -r h; do
	[[ -z "${h}" || "${h}" == *'2>/dev/null </dev/tty'* ]] || fBad "a terminal prompt opens /dev/tty before its errors are silenced: ${h}"
done <<<"${ttyReads}"

fTest dc0bx install-ps1-smoke-before-publish
##	install.ps1 used to run the binary only after writing it into place, where
##	the Linux installer runs it from the temp dir first so one that will not
##	start never becomes an install. Order in the source is the whole assertion;
##	running the real thing needs a network and a release.
ps1="${repoDir}/install.ps1"
if [[ -f "${ps1}" ]]; then
	smokeLine="$({ grep -n "Invoke-ShclSmoke -Exe \$tmpExe" "${ps1}" || true ;} | head -n1 | cut -d: -f1)"
	publishLine="$({ grep -n "Install-ShclFile -Dest \$dest" "${ps1}" || true ;} | head -n1 | cut -d: -f1)"
	if [[ -z "${smokeLine}" ]]; then
		fBad "install.ps1 never runs the downloaded binary from the temp dir"
	elif [[ -z "${publishLine}" ]]; then
		fBad "install.ps1: cannot find where the binary is published"
	elif ((smokeLine >= publishLine)); then
		fBad "install.ps1 runs the binary at line ${smokeLine}, after publishing it at ${publishLine}"
	fi
	## A bare native call throws under this script's error preference on 7.4+,
	## which turned a failing binary into an exception after the success message.
	grep -q 'smoke.Code -ne 0' <<<"$(sed -n "${smokeLine:-1},+4p" "${ps1}")" \
		|| fBad "install.ps1 does not test the smoke run's exit status"

	fTest dd51t 20260829-22-install-ps1-basic-parsing-and-tar
	##	20260829 item 22: Windows PowerShell 5.1 needs -UseBasicParsing on a
	##	web call wherever the IE engine is missing, Server Core among them. And
	##	a Windows older than 10 1803 has no tar, which has to be found out before
	##	the first download rather than after it.
	webCalls="$(grep -nE '(^|[^A-Za-z-])(Invoke-WebRequest|Invoke-RestMethod)([^A-Za-z-]|$)' "${ps1}" | grep -vE '^[0-9]+:[[:space:]]*#' || true)"
	n="$(grep -c . <<<"${webCalls}" || true)"
	((n >= 2)) || fBad "install.ps1: found ${n} web calls to check for -UseBasicParsing"
	while IFS= read -r h; do
		[[ -z "${h}" || "${h}" == *"-UseBasicParsing"* ]] || fBad "install.ps1 makes a web call without -UseBasicParsing: ${h}"
	done <<<"${webCalls}"
	tarLine="$( { grep -n 'Test-Path -LiteralPath (Get-ShclTar) ' "${ps1}" || true ;} | head -n1 | cut -d: -f1)"
	getLine="$( { grep -n '^[[:space:]]*Save-ReleaseAsset -Uri ' "${ps1}" || true ;} | head -n1 | cut -d: -f1)"
	if [[ -z "${tarLine}" || -z "${getLine}" ]] || ((tarLine >= getLine)); then
		fBad "install.ps1 does not look for tar before its first download"
	fi

	fTest dd51v 20260829-19-install-ps1-uninstall-hint
	##	20260829 item 19: the uninstall hint named a script file the one-liner
	##	user never had. The lifted line, both ways the script can be run.
	# shellcheck disable=SC2016  ## PowerShell's own $variable, matched literally
	rerunLine="$( { grep -F '$rerun = if ($invokedAsFile)' "${ps1}" || true ;} | head -n1)"
	if [[ -z "${rerunLine}" ]]; then
		fBad "install.ps1's uninstall hint is not the line this row lifts"
	elif fHave pwsh; then
		#  shellcheck disable=2016  ## PowerShell's own $variables.
		{
			echo '$scriptPath = "C:\x\install.ps1"'
			echo 'foreach ($invokedAsFile in $false, $true) {'
			printf '%s\n' "${rerunLine}"
			echo 'Write-Output "file=$invokedAsFile $rerun"'
			echo '}'
		} > "${tmpDir}/rerun.ps1"
		out="$(pwsh -NoProfile -File "${tmpDir}/rerun.ps1" 2>&1 </dev/null || true)"
		[[ "${out}" == *"file=False & ([scriptblock]::Create((irm https://raw.githubusercontent.com/yottacore/shcl/main/install.ps1)))"* ]] \
			|| fBad "install.ps1's uninstall hint under the one-liner: ${out@Q}"
		[[ "${out}" == *"file=True & 'C:\x\install.ps1'"* ]] || fBad "install.ps1's uninstall hint from a file: ${out@Q}"
		grep -qF '& ([scriptblock]::Create((irm https://raw.githubusercontent.com/yottacore/shcl/main/install.ps1)))' "${repoDir}/project/install.md" \
			|| fBad "project/install.md no longer documents the one-liner install.ps1 names"
	fi
else
	fTestSkipBlock
fi

fTest dc3zv flame-report-names-a-missing-dir
##	The profiler stage's hot-spot report. Its only diagnostics go to stderr, and
##	the stage used to discard them, so the log recorded the failure with no cause.
report="${repoDir}/cicd/utility/flame-report.py"
if [[ -f "${report}" ]]; then
	out="$(python3 "${report}" --dir "${tmpDir}/no-such-profile-dir" 2>&1 || true)"
	[[ "${out}" == *"no profiling dir"* ]] || fBad "flame-report.py says nothing usable about a missing directory: ${out}"
	if grep -qE 'flame-report\.py[^|]*2>/dev/null' "${repoDir}/cicd/cicd.bash"; then
		fBad "cicd.bash discards the hot-spot report's stderr, which is its only diagnostic"
	fi
else
	fBad "cicd/utility/flame-report.py is gone, so its row checks nothing"
fi

##	Every tracked shell script, whether or not it is named `*.bash`: the
##	pre-push hook and the publish script have no extension, and both are
##	`set -e` scripts the scans below are about. Untracked-but-not-ignored files
##	are in, so a script written and not yet added is still scanned; build output
##	is out, because it is ignored. Built once, since it reads the start of every
##	file in the tree. Read with builtins: a head and a grep per file were most
##	of this script's time. Two bytes first, so a binary is never read as a line.
fShellFiles(){
	local f magic line
	while IFS= read -r f; do
		case "${f}" in
			project/legacy/*) ;;
			*.bash) printf '%s\n' "${repoDir}/${f}" ;;
			*)
				[[ -f "${repoDir}/${f}" ]] || continue
				magic=""; IFS= read -r -n 2 magic <"${repoDir}/${f}" || true
				[[ "${magic}" == '#!' ]] || continue
				line=""; IFS= read -r line <"${repoDir}/${f}" || true
				if [[ "${line}" =~ [^[:alnum:]_](bash|sh)([^[:alnum:]_]|$) ]]; then printf '%s\n' "${repoDir}/${f}"; fi
				;;
		esac
	done < <(git -C "${repoDir}" ls-files --cached --others --exclude-standard | sort -u)
}
mapfile -t shellFileList < <(fShellFiles)

##	The two static scans, as functions so the self-test below can run them over a
##	file holding every spelling they are meant to catch. Both were written for
##	one spelling each and missed the ordinary ones.
##
##	`\t` in a grep -E pattern: POSIX ERE has no such escape, so the pattern
##	matches nothing under the grep a script gets, while matching fine under the
##	interactive one on this box. Either quote style, either option spelling.
fScanTabEre(){
	grep -nE "grep [^|;]*(-[A-Za-z]*E[A-Za-z]*|--extended-regexp)[^|;]*['\"][^'\"]*\\\\t" "$1" || true
}

##	A `grep` inside an assigned command substitution with no `|| true`: when it
##	matches nothing the assignment fails, errexit kills the script, and the
##	check that would have printed the reason never runs. Every way to write an
##	assignment counts - a keyword prefix, an array element, `+=`, backticks.
##	Line continuations are joined first, so a substitution that ends in
##	`|| true` several lines down is read as guarded. check-docs' fGrepOrNone
##	guards the one grep it runs, so only a grep outside one counts.
fScanUnguardedGrep(){
	sed -e :a -e '/\\$/N; s/\\\n//; ta' "$1" \
		| grep -nE '^[[:space:]]*(local|declare|typeset|export|readonly)?[[:space:]]*[A-Za-z_][A-Za-z0-9_]*(\[[^]]*\])?\+?=.*(\$\(|`).*\bgrep\b' \
		| grep -vE '\|\|[[:space:]]*(true|:)' \
		| awk '{ s = $0; gsub(/fGrepOrNone (git -C "[^"]*" )?grep/, "", s); if (s ~ /(^|[^A-Za-z0-9_])grep([^A-Za-z0-9_]|$)/) print }' || true
}

fTest dcv6e fhave-strict-and-skip
##	The self-test: one file with every spelling, so a scan that stops seeing
##	one of them fails here rather than going quiet over the repo.
##	The strict switch itself: under the gate a missing tool has to be a failure,
##	or a runner that loses one reports OK forever. Locally it stays a skip.
{
	## The tool is missing on purpose, so neither probe may note it in the list
	## of the run this is part of: that would hold back the run's own record.
	runSkips="${SHCL_GATE_SKIPS:-}"
	strictBad=0
	( SHCL_GATE_STRICT=1; SHCL_GATE_SKIPS=/dev/null; fBad(){ exit 7 ;}; fHave definitely-not-a-tool ) 2>/dev/null || strictBad=$?
	((strictBad == 7)) || fBad "fHave did not fail on a missing tool under the gate"
	laxBad=0
	( unset SHCL_GATE_STRICT; SHCL_GATE_SKIPS=/dev/null; fBad(){ exit 7 ;}; fHave definitely-not-a-tool ) 2>/dev/null || laxBad=$?
	((laxBad == 1)) || fBad "fHave did not skip a missing tool outside the gate (exit ${laxBad})"
	## A skip nobody notes lets the run record its tree, and the pre-push hook
	## then waves through a commit whose gate never ran that row.
	: > "${tmpDir}/skips"
	( unset SHCL_GATE_STRICT; SHCL_GATE_SKIPS="${tmpDir}/skips"; fBad(){ exit 7 ;}; fHave definitely-not-a-tool ) 2>/dev/null || true
	grep -qx definitely-not-a-tool "${tmpDir}/skips" || fBad "fHave skipped a missing tool without noting it in SHCL_GATE_SKIPS"
	[[ -z "${runSkips}" ]] || ! grep -qx definitely-not-a-tool "${runSkips}" \
		|| fBad "the fHave self-test noted its made-up tool in the run's own skip list"
	## 20260918b item 43: the same three answers for a missing file, and the
	## local skip says so, since a skip nobody sees is what the item was.
	strictBad=0
	( SHCL_GATE_STRICT=1; SHCL_GATE_SKIPS=/dev/null; fBad(){ exit 7 ;}; fHaveFile "${tmpDir}/no-such-file" made-up-package ) 2>/dev/null || strictBad=$?
	((strictBad == 7)) || fBad "fHaveFile did not fail on a missing file under the gate"
	laxBad=0
	laxOut="$( ( unset SHCL_GATE_STRICT; SHCL_GATE_SKIPS="${tmpDir}/skips"; fBad(){ exit 7 ;}; fHaveFile "${tmpDir}/no-such-file" made-up-package ) 2>&1)" || laxBad=$?
	((laxBad == 1)) || fBad "fHaveFile did not skip a missing file outside the gate (exit ${laxBad})"
	[[ "${laxOut}" == *"skipping the made-up-package rows"* ]] || fBad "fHaveFile skipped a missing file with nothing said: ${laxOut@Q}"
	grep -qx made-up-package "${tmpDir}/skips" || fBad "fHaveFile skipped a missing file without noting it in SHCL_GATE_SKIPS"
}

fTest dc3zw static-scan-self-test
##	The escape is assembled rather than written, so the bait for the second scan
##	does not trip that scan when it sweeps this file.
bs=$'\\'
#  shellcheck disable=2016  ## the bait is the literal text of the shapes being scanned for.
{
	printf '%s\n' '#!/usr/bin/env bash' 'set -Eeuo pipefail' \
		'local x="$(grep -c a f)"' 'declare y="$(grep -c a f)"' 'export Z="$(grep -c a f)"' \
		'readonly W="$(grep -c a f)"' 'arr[0]="$(grep -c a f)"' 'acc+="$(grep -c a f)"' \
		'bt="`grep -c a f`"' 'ok="$(grep -c a f || true)"' \
		'g1="$(fGrepOrNone grep -c a f)"' 'g2="$(fGrepOrNone git -C "d" grep -c a)"' 'g3="$(fGrepOrNone grep a f | grep -c b)"' \
		"grep --extended-regexp \"x${bs}ty\" f" "grep -E 'a${bs}tb' f" 'grep -E "[[:space:]]" f'
} > "${tmpDir}/scanbait.bash"
n="$(fScanUnguardedGrep "${tmpDir}/scanbait.bash" | wc -l)"
((n == 8)) || fBad "the unguarded-grep scan found ${n} of 8 spellings"
n="$(fScanTabEre "${tmpDir}/scanbait.bash" | wc -l)"
((n == 2)) || fBad "the backslash-t scan found ${n} of 2 spellings"

fTest dcavz funnel-scan
##	The parser's lost count and its dead-level push have one home, the funnel (`refuse` in each binding). An arm that counted or pushed by hand is the shape nine review items took, one arm at a time, so no arm may. The scan lifts the funnel by its first line and the next function start, wants every increment and dead push inside it, and allows five outside. The merge's sums a layer's count into the base. Migrate's `st.lost` counts 2.x bindings in a text rewrite. The load's `mig.lost` sums that count into the document parsed from the rewrite, whose parse never sees those lines. The load's `apart`, in `kept_2_ways` and its twins, counts the lines a load with `migrate` keeps as typed since the upgrade with the same `from` reads them another way. Those lines come from that upgrade, after the parse, so its funnel never meets them. The emitter's `tail`, its model of the stack a reload will build, pushes where that reload's funnel will.
##	The patterns ride the environment: awk's -v unescapes its value, so `\(` would reach the regex as a bare `(`.
fScanFunnel(){   ## fScanFunnel FILE FUNNEL-REGEX NEXT-FN-REGEX WRITE-REGEX -> "inside outside"
	fn="$2" nx="$3" wr="$4" awk '
		$0 ~ ENVIRON["fn"] { in_fn = 1; next }
		in_fn && $0 ~ ENVIRON["nx"] { in_fn = 0 }
		$0 ~ ENVIRON["wr"] && $0 !~ /(over|st|mig)(\.|->)_?[Ll]ost/ && $0 !~ /lost \+= (len\()?n?apart/ && $0 !~ /tail/ { if (in_fn) ni++; else { no++; print FILENAME ":" NR ": " $0 > "/dev/stderr" } }
		END { print ni + 0, no + 0 }
	' "$1"
}
fCheckFunnel(){  ## fCheckFunnel LABEL FILE FUNNEL-REGEX NEXT-FN-REGEX WRITE-REGEX
	local counts
	counts="$(fScanFunnel "$2" "$3" "$4" "$5" 2>&1 || echo "scan failed 0 0")"
	local inside="${counts##*$'\n'}"; inside="${inside%% *}"
	local outside="${counts##* }"
	((inside >= 2)) || fBad "$1: the funnel holds ${inside} of the two writes (scan blind?)"
	((outside == 0)) || fBad "$1: ${outside} lost-count or dead-level write(s) outside the funnel:"$'\n'"${counts%$'\n'*}"
}
fCheckFunnel rust   "${repoDir}/source/rust/src/lib.rs"  '^\tfn refuse\('              '^\tfn |^}'          'lost \+=|lost\+=|DEAD\)\)'
fCheckFunnel go     "${repoDir}/source/go/shcl.go"       '^func \(p \*parser\) refuse\(' '^func '            'lost\+\+|lost \+=|node: dead}'
fCheckFunnel python "${repoDir}/source/python/shcl.py"   '^\tdef _refuse\('            '^\tdef |^class |^def ' 'lost \+=|, DEAD\)\)'
fCheckFunnel c      "${repoDir}/source/c/shcl.h"         '^static void p_refuse\('      '^static |^}'         'lost\+\+|lost \+=|node = DEAD'
##	Bait: a funnel holding both writes, a model push, a migrated sum and a count of lines read apart past it, and one stray increment past it.
{
	printf '%s\n' 'static void p_refuse(void) {' '	P->d->lost += n;' '	se.node = DEAD;' '}' \
		'static void other(void) {' '	d->lost += over->lost;' '	d->lost += mig.lost;' '	d->lost += napart;' '	se.node = DEAD; push(&e->tail, se);' '	P->d->lost++;' '}'
} > "${tmpDir}/funnelbait.h"
counts="$(fScanFunnel "${tmpDir}/funnelbait.h" '^static void p_refuse\(' '^static |^}' 'lost\+\+|lost \+=|node = DEAD' 2>/dev/null)"
[[ "$counts" == "2 1" ]] || fBad "the funnel scan counted '${counts}' on the bait, wanted '2 1'"

fTest dcb0e tokenizer-scan
##	The tokenizer is the one place the lexical rules live, so no binding may
##	have a second quote state machine. The scan lifts each binding's
##	tokenizer section by its header and refuses a quote-state variable or the
##	close-finder anywhere outside it; inside it wants at least two hits, or
##	the scan is blind.
fScanTokenizer(){   ## fScanTokenizer FILE START-REGEX END-REGEX STATE-REGEX -> "inside outside"
	st="$2" en="$3" qs="$4" awk '
		$0 ~ ENVIRON["st"] { in_sec = 1; next }
		in_sec && $0 ~ ENVIRON["en"] { in_sec = 0 }
		$0 ~ ENVIRON["qs"] { if (in_sec) ni++; else { no++; print FILENAME ":" NR ": " $0 > "/dev/stderr" } }
		END { print ni + 0, no + 0 }
	' "$1"
}
fCheckTokenizer(){  ## fCheckTokenizer LABEL FILE START-REGEX END-REGEX STATE-REGEX
	local counts
	counts="$(fScanTokenizer "$2" "$3" "$4" "$5" 2>&1 || echo "scan failed 0 0")"
	local inside="${counts##*$'\n'}"; inside="${inside%% *}"
	local outside="${counts##* }"
	((inside >= 2)) || fBad "$1: the tokenizer section holds ${inside} quote-state site(s) (scan blind?)"
	((outside == 0)) || fBad "$1: ${outside} quote state machine(s) outside the tokenizer:"$'\n'"${counts%$'\n'*}"
}
tokState='in_quote|inQuote|in_q\b|quote_close\(|quoteClose\('
fCheckTokenizer rust   "${repoDir}/source/rust/src/lib.rs" 'Tokenizer - the one place the lexical rules live' '^// Path scanner' "${tokState}"
fCheckTokenizer go     "${repoDir}/source/go/shcl.go"      'Tokenizer - the one place the lexical rules live' '^// Path scanner' "${tokState}"
fCheckTokenizer python "${repoDir}/source/python/shcl.py"  'Tokenizer - the one place the lexical rules live' '^# Path scanner'  "${tokState}"
fCheckTokenizer c      "${repoDir}/source/c/shcl.h"        'Tokenizer - the one place the lexical rules live' 'Path scanner'     "${tokState}"
##	Bait: a tokenizer holding two sites and one quote loop past it.
{
	printf '%s\n' '// Tokenizer - the one place the lexical rules live' 'let c = quote_close(s, 0);' 'let d = quote_close(s, 1);' \
		'// Path scanner' 'let mut in_quote = None;'
} > "${tmpDir}/tokbait.rs"
counts="$(fScanTokenizer "${tmpDir}/tokbait.rs" 'Tokenizer - the one place the lexical rules live' '^// Path scanner' "${tokState}" 2>/dev/null)"
[[ "$counts" == "2 1" ]] || fBad "the tokenizer scan counted '${counts}' on the bait, wanted '2 1'"

fTest dc0b0 no-failed-test-loop-bodies
##	A one-line loop body that is a `[[ ... ]] && ...` list. When the test fails
##	on the last iteration the loop returns 1, which is harmless at statement
##	level on this bash but kills the caller the moment the loop becomes the last
##	command in a function. Unmatched globs are the usual way in. `|| continue`
##	or an `if` is the fix.
while IFS= read -r f; do
	grep -qE '^set -[A-Za-z]*e' "${f}" || continue
	hits="$(grep -nE 'do[[:space:]]+\[\[[^]]*\]\][[:space:]]*&&[^;]*;[[:space:]]*done' "${f}" || true)"
	if [[ -n "${hits}" ]]; then
		while IFS= read -r h; do fBad "${f#"${repoDir}/"}: loop body ends on a failed-test && list: ${h}"; done <<<"${hits}"
	fi
done < <(printf '%s\n' "${shellFileList[@]}")

fTest dc0c9 no-tab-escape-in-ere
##	`\t` in a grep -E pattern. POSIX ERE has no such escape, so the pattern
##	matches nothing under the grep a script gets, while matching fine under the
##	interactive one on this box - a check that looks like it works and asserts
##	nothing. Twice in one round. Use a literal tab or `[[:space:]]`.
while IFS= read -r f; do
	hits="$(fScanTabEre "${f}")"
	if [[ -n "${hits}" ]]; then
		while IFS= read -r h; do fBad "${f#"${repoDir}/"}: backslash-t in a grep -E pattern, which POSIX ERE does not read as a tab: ${h}"; done <<<"${hits}"
	fi
done < <(printf '%s\n' "${shellFileList[@]}")

fTest dbzbt no-unguarded-grep
##	The static half. Line continuations are joined first, so a substitution that
##	ends in `|| true` several lines down is read as guarded.
while IFS= read -r f; do
	grep -qE '^set -[A-Za-z]*e' "${f}" || continue
	hits="$(fScanUnguardedGrep "${f}")"
	if [[ -n "${hits}" ]]; then
		while IFS= read -r h; do fBad "${f#"${repoDir}/"}: unguarded grep in an assigned substitution: ${h}"; done <<<"${hits}"
	fi
done < <(printf '%s\n' "${shellFileList[@]}")

fTest de7cy 2026102021300000-no-worktree-prune
##	2026102021300000: check-migrate pruned worktrees from inside the image,
##	where only its own tree is mounted, so every other worktree lost its entry.
while IFS= read -r f; do
	hits="$(grep -nE 'worktree[[:space:]]+prune' "${f}" | grep -vE '^[0-9]+:[[:space:]]*#' || true)"
	[[ -z "${hits}" ]] || fBad "${f#"${repoDir}/"}: a prune drops the worktrees an image can't see: ${hits}"
done < <(printf '%s\n' "${shellFileList[@]}")

fTest de82q 2026102106592600-miri-test-time-limit
##	2026102106592600: 5 scale tests sat under Miri for 39 hours and the run
##	never ended. A stub cargo lists 2 tests and sleeps on one; that one has to
##	fail by name, soon, and the other not at all.
miriT="${tmpDir}/miri-limit"
mkdir -p "${miriT}/cicd/utility/include" "${miriT}/source/rust/tests" "${miriT}/bin"
cp "${repoDir}/cicd/utility/sanitize-rust.bash" "${miriT}/cicd/utility/"
cp "${repoDir}/cicd/utility/include/test-id.bash" "${repoDir}/cicd/utility/include/safe-rm.bash" "${miriT}/cicd/utility/include/"
: > "${miriT}/source/rust/tests/lone.rs"
printf '[nightly]\nchannel = "nightly-stub"\n' > "${miriT}/rust-toolchain.toml"
printf '#!/usr/bin/env bash\necho nightly-stub-x86_64-unknown-linux-gnu\n' > "${miriT}/bin/rustup"
cat > "${miriT}/bin/cargo" <<'EOF'
#!/usr/bin/env bash
case " $* " in
	*" --no-run "*) exit 0 ;;
	*" --list "*) printf 'brisk: test\nslowpoke: test\n' ;;
	*" --exact slowpoke "*) exec sleep 30 ;;
esac
EOF
chmod +x "${miriT}/bin/rustup" "${miriT}/bin/cargo"
miriRc=0; t0=${SECONDS}
# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
PATH="${miriT}/bin:${PATH}" SHCL_MIRI_TEST_SECS=1 CPU_CAP=2 SHCL_GATE_STRICT='' \
	bash "${miriT}/cicd/utility/sanitize-rust.bash" --miri >"${miriT}/out" 2>"${miriT}/err" || miriRc=$?
((miriRc == 1)) || fBad "sanitize-rust with a stuck Miri test exited ${miriRc}, not 1: $(cat "${miriT}/err")"
((SECONDS - t0 < 20)) || fBad "sanitize-rust took $((SECONDS - t0)) s to stop a test held to 1 s"
[[ "$(grep -c 'slowpoke .* ran past 1 s under Miri' "${miriT}/err" || true)" == 2 ]] || fBad "the stuck Miri test isn't named once per binary: $(cat "${miriT}/err")"
! grep -q brisk "${miriT}/err" || fBad "a Miri test that passed was reported: $(cat "${miriT}/err")"

fTest de4bg 2026101816034794-quick-skips-name-one-step-each
##	2026101816034794: --quick drops a step by plain text. A name that matches
##	nothing goes stale after a rename with no failure, and one that matches 2
##	steps drops more than it says. The engine's crosscheck counts as a step.
grep -qF 'fQuickSkips crosscheck.bash' "${repoDir}/cicd/cicd.bash" || fBad "cicd.bash no longer asks QUICK_SKIP about the crosscheck"
# shellcheck disable=SC2016  ## the inner shell's own variables
quickOut="$(CPU_CAP=1 bash -c 'set +u; source "$1"
	for pat in "${QUICK_SKIP[@]}"; do
		n=0
		for step in "${LINT_EXTRA[@]}" "${TEST_EXTRA[@]}" "${CROSS_CHECKS[@]}" "${CROSS_TARGETS[@]}" "${RELEASE_CHECKS[@]}" crosscheck.bash; do
			if [[ "${step}" == *"${pat}"* ]]; then n=$((n + 1)); fi
		done
		printf "%s\t%s\n" "${n}" "${pat}"
	done' _ "${repoDir}/cicd/config.bash")"
[[ -n "${quickOut}" ]] || fBad "config.bash names no step for --quick to leave out"
while IFS=$'\t' read -r n pat; do
	if [[ -n "${pat}" && "${n}" != 1 ]]; then fBad "QUICK_SKIP entry ${pat@Q} matches ${n} steps, not 1"; fi
done <<<"${quickOut}"

fTest de54m 2026101816034794-quick-keeps-floor-scan
##	--quick still dogfoods its cross builds, so it keeps the floor scan and drops
##	only the emulated boot. A stub stands in for the script and prints its args.
mkdir -p "${tmpDir}/floor/cicd/utility"
printf '#!/usr/bin/env bash\necho "$*"\n' > "${tmpDir}/floor/cicd/utility/check-cpu-floor.bash"
chmod +x "${tmpDir}/floor/cicd/utility/check-cpu-floor.bash"
for q in 0 1; do
	# shellcheck disable=SC2016  ## the inner shell's own variables
	floorArgs="$(cd "${tmpDir}/floor" && CPU_CAP=1 bash -c 'set +u; source "$1"; quick=$2
		built_arts=("linux-x86_64|lin" "windows-x86_64|win.exe" "linux-arm64|arm"); RELEASE_NATIVE_BIN=lin
		for c in "${RELEASE_CHECKS[@]}"; do
			[[ "${c}" == *check-cpu-floor.bash* ]] || continue
			if ((quick)); then for pat in "${QUICK_SKIP[@]}"; do if [[ "${c}" == *"${pat}"* ]]; then continue 2; fi; done; fi
			eval "${c#*|}"
		done' _ "${repoDir}/cicd/config.bash" "${q}")"
	want="--run lin lin win.exe"; ((q)) && want="lin win.exe"
	[[ "${floorArgs}" == "${want}" ]] || fBad "quick=${q}: floor check got ${floorArgs@Q}, wanted ${want@Q}"
done

fTest dfph5 2026112307465471-floor-isa-note
##	glibc won't load a binary whose ISA note asks for more than the CPU has,
##	and a toolchain built for Ubuntu's amd64v3 writes v3 there through its
##	startup files. The floor scan reads the note, so a build marked v3 fails
##	it and an unmarked one doesn't. Neither stand-in has startup files.
if command -v cc >/dev/null 2>&1 && command -v readelf >/dev/null 2>&1 && command -v objdump >/dev/null 2>&1; then
	mkdir -p "${tmpDir}/isa"
	printf 'void _start(void) { for (;;) {} }\n' > "${tmpDir}/isa/s.c"
	for lvl in v1 v3; do
		zArg=(); if [[ "${lvl}" == v3 ]]; then zArg=('-Wl,-z,x86-64-v3'); fi
		cc -O0 -march=x86-64 -static -nostdlib "${zArg[@]}" -o "${tmpDir}/isa/${lvl}" "${tmpDir}/isa/s.c" || fBad "the ${lvl} stand-in did not build"
		isaOut="$("${repoDir}/cicd/utility/check-cpu-floor.bash" "${tmpDir}/isa/${lvl}" 2>&1 || true)"
		if [[ "${lvl}" == v1 && "${isaOut}" == *"ISA note"* ]]; then fBad "an unmarked build failed on its ISA note: ${isaOut}"; fi
		if [[ "${lvl}" == v3 && "${isaOut}" != *"ISA note asks for"*x86-64-v3* ]]; then fBad "a build marked x86-64-v3 passed the ISA note check: ${isaOut}"; fi
	done
else
	fTestSkip
fi

fTest dcv6h 20260918b-44-shellcheck-list-complete
##	20260918b item 44: green-tree.bash went in with no line in the shellcheck
##	list, and nothing noticed. The list is compared with the shell files the
##	scans above walk, both ways, so a new script cannot miss the lint stage and
##	a renamed one cannot leave a dead entry.
# shellcheck source=/dev/null
scTargets="$( ( set +u; source "${repoDir}/cicd/config.bash"; printf '%s\n' "${SHELLCHECK_TARGETS[@]}" ) | LC_ALL=C sort -u)"
shFiles="$(while IFS= read -r f; do printf '%s\n' "${f#"${repoDir}/"}"; done < <(printf '%s\n' "${shellFileList[@]}") | LC_ALL=C sort -u)"
while IFS= read -r f; do
	if [[ -n "${f}" ]]; then fBad "${f}: a shell script the lint stage does not shellcheck; add it to SHELLCHECK_TARGETS"; fi
done < <(LC_ALL=C comm -23 <(printf '%s\n' "${shFiles}") <(printf '%s\n' "${scTargets}"))
while IFS= read -r f; do
	if [[ -n "${f}" ]]; then fBad "${f}: in SHELLCHECK_TARGETS and not a tracked shell script"; fi
done < <(LC_ALL=C comm -13 <(printf '%s\n' "${shFiles}") <(printf '%s\n' "${scTargets}"))
((${#shFiles} > 0 && ${#scTargets} > 0)) || fBad "the shellcheck list comparison read an empty side"

fTest dcwqf 20260920-idea5-powershell-lint-list
##	20260920 idea 5: the list above is derived and its two siblings were not, so
##	a new `.ps1` or `.py` would be linted by nothing and no gate would say so.
##	The same comparison, once per kind.
# shellcheck source=/dev/null
lintExtra="$( set +u; source "${repoDir}/cicd/config.bash"; printf '%s\n' "${LINT_EXTRA[@]}" )"

##	PowerShell: one PSScriptAnalyzer line per tracked file, both ways.
psTargets="$(grep -oE 'Invoke-ScriptAnalyzer -Path [^ ]+' <<<"${lintExtra}" | awk '{print $3}' | LC_ALL=C sort -u || true)"
psFiles="$(git -C "${repoDir}" ls-files --cached --others --exclude-standard -- '*.ps1' ':!project/legacy/' | LC_ALL=C sort -u)"
while IFS= read -r f; do
	if [[ -n "${f}" ]]; then fBad "${f}: a PowerShell script the lint stage does not analyze; add a line to LINT_EXTRA"; fi
done < <(LC_ALL=C comm -23 <(printf '%s\n' "${psFiles}") <(printf '%s\n' "${psTargets}"))
while IFS= read -r f; do
	if [[ -n "${f}" ]]; then fBad "${f}: analyzed by LINT_EXTRA and not a tracked PowerShell script"; fi
done < <(LC_ALL=C comm -13 <(printf '%s\n' "${psFiles}") <(printf '%s\n' "${psTargets}"))
((${#psFiles} > 0 && ${#psTargets} > 0)) || fBad "the PowerShell list comparison read an empty side"

fTest dcwqg 20260920-idea5-python-lint-lists
##	Python has two lists. The binding's own files are named in its project file,
##	which is what mypy reads; ruff there is pointed at the whole directory, so it
##	needs no list. Everything else is on the pipeline's own ruff line.
pyMypy="$(sed -n 's/^files = \[\(.*\)\]$/\1/p' "${repoDir}/source/python/pyproject.toml" \
	| tr ',' '\n' | tr -d ' "' | sed '/^$/d' | sed 's|^|source/python/|' | LC_ALL=C sort -u)"
pyRuffLine="$(grep -F 'ruff check' <<<"${lintExtra}" | grep -vF 'cd source/python' || true)"
pyRuff="$(grep -oE '[^ ]+\.py' <<<"${pyRuffLine}" | LC_ALL=C sort -u || true)"
pyTargets="$(printf '%s\n%s\n' "${pyMypy}" "${pyRuff}" | sed '/^$/d' | LC_ALL=C sort -u)"
pyFiles="$(git -C "${repoDir}" ls-files --cached --others --exclude-standard -- '*.py' | LC_ALL=C sort -u)"
while IFS= read -r f; do
	if [[ -n "${f}" ]]; then fBad "${f}: a Python file no lint list names; add it to the pipeline's ruff line or to source/python/pyproject.toml"; fi
done < <(LC_ALL=C comm -23 <(printf '%s\n' "${pyFiles}") <(printf '%s\n' "${pyTargets}"))
while IFS= read -r f; do
	if [[ -n "${f}" ]]; then fBad "${f}: named by a lint list and not a tracked Python file"; fi
done < <(LC_ALL=C comm -13 <(printf '%s\n' "${pyFiles}") <(printf '%s\n' "${pyTargets}"))
((${#pyMypy} > 0 && ${#pyRuff} > 0)) || fBad "the Python list comparison read an empty side"

fTest dc3tn 20260902-18-split-tabs-keeps-empty-fields
##	20260902 item 18: the two corpus replays split a reads.tsv row with
##	`IFS=$'\t' read`, which drops a leading or doubled tab because tab is IFS
##	whitespace whatever IFS is set to - so the top-level `children` row arrived
##	as a type nothing had an arm for and ran nothing. Lifted out of
##	crosscheck.bash by name so the check cannot drift from the shipped text.
eval "$(sed -n '/^fSplitTabs()/,/^}/p' "${repoDir}/cicd/utility/crosscheck.bash")"
cols=()
fSplitTabs "$(printf '\tchildren\tdb|web\t-')"
[[ "${#cols[@]}" == 4 && -z "${cols[0]}" && "${cols[1]}" == "children" ]] \
	|| fBad "fSplitTabs dropped a leading empty field: ${cols[*]@Q}"
fSplitTabs "$(printf 'nope\tchildren\t\t-')"
[[ "${#cols[@]}" == 4 && "${cols[2]}" == "" && "${cols[3]}" == "-" ]] \
	|| fBad "fSplitTabs dropped a middle empty field: ${cols[*]@Q}"
fSplitTabs "one"
[[ "${#cols[@]}" == 1 && "${cols[0]}" == "one" ]] || fBad "fSplitTabs mangled a single field: ${cols[*]@Q}"

fTest dc3te 20260902-17-float-generator
##	20260902 item 17: the crosscheck's float-spelling dimension built its powers
##	of two as `2 ^ e`, which gawk computes as 1/(2^1074) for a subnormal - so 52
##	of its rows were the value zero and tested nothing - and drew its "fixed"
##	random set from srand()/rand(), whose sequence differs between awks. The
##	shipped generator is lifted out of crosscheck.bash by name so the check
##	cannot drift from it. It sits inside a function, so the indent is allowed for.
gen="$(sed -n "/^[[:space:]]*awk 'BEGIN{/,/^[[:space:]]*}' > /p" "${repoDir}/cicd/utility/crosscheck.bash" | sed "1s/^[[:space:]]*awk '//; \$s/}' > .*/}/")"
[[ -n "${gen}" ]] || fBad "could not lift the float generator out of crosscheck.bash"
printf '%s
' "${gen}" > "${tmpDir}/floats.awk"
first=""
for a in gawk mawk "busybox awk" awk; do
	read -r -a acmd <<<"${a}"
	command -v "${acmd[0]}" > /dev/null 2>&1 || continue
	"${acmd[@]}" -f "${tmpDir}/floats.awk" > "${tmpDir}/floats.out" 2>/dev/null || { fBad "float generator failed under ${a}"; continue; }
	zeros="$(grep -cE $'^float	p[0-9]+	-?0$' "${tmpDir}/floats.out" || true)"
	((zeros == 0)) || fBad "float generator wrote ${zeros} zero-valued power row(s) under ${a}"
	sum="$(sha256sum < "${tmpDir}/floats.out")"
	if [[ -z "${first}" ]]; then first="${sum}"
	elif [[ "${sum}" != "${first}" ]]; then fBad "float generator differs under ${a}"; fi
done
[[ -n "${first}" ]] || fBad "no awk found to run the float generator"

fTest dd51b crosscheck-failure-paths
##	The crosscheck's own failure paths, which a real run reaches only on the day
##	two bindings disagree. Stub CLIs answer every call with its words, paths cut
##	to the base name since each binding writes under its own root, and the
##	stub's file name picks the one place it breaks. 20260726 item 4: a second
##	divergence and the summary were lost to the diff pipeline's status.
##	20260716 items 15, 16 and 27: a dropped final newline compared equal, a run
##	with too few comparisons passed, and a last reads.tsv row with no newline
##	after it was never read. The usage block always compares, so an empty
##	corpus has a check of its own.
xcDir="${tmpDir}/xc"
mkdir -p "${xcDir}/corpus/001-a" "${xcDir}/empty" "${xcDir}/nodump"
cat > "${xcDir}/ref" <<'EOF'
#!/usr/bin/env bash
line=""; for a in "$@"; do line+="${a##*/} "; done
case "${0##*/}:${line}" in
	two:version\ |two:about\ ) echo "other" ;;
	abrt:version\ ) echo "Fatal Python error: stub abort" >&2; exit 134 ;;
	abrt:about\ ) echo "stub about refused" >&2; exit 3 ;;
	nonl:version\ ) printf '%s' "${line}" ;;
	tsv:count\ *zz\ ) echo "other" ;;
	crlf:set\ --write\ c.shcl\ ) sed 's/$/\r/' >>"${@: -1}" ;;
	*:set\ --write\ c.shcl\ ) cat >>"${@: -1}" ;;
	nogate:fmt\ --write\ c.shcl\ ) printf '%s\n' "${line}" ;;
	*:fmt\ --write\ c.shcl\ |*:set\ --write\ --remove\ a\ c.shcl\ )
		[[ "$(cat "${@: -1}" 2>/dev/null)" != *$'\xef\xbb\xbf'* ]] || exit 7
		printf '%s\n' "${line}" ;;
	*:fmt\ --write\ --lossy\ c.shcl\ ) printf 'a: 1\n## SHCL format 3.0\n' >"${@: -1}" ;;
	*:set\ --write\ --set\ a=2\ c.shcl\ ) sed -i 's/^a:  1$/a:  2/' "${@: -1}"; printf '## SHCL format 3.0\n' >>"${@: -1}" ;;
	*:set\ --write\ --lossy\ --remove\ a\ c.shcl\ ) printf '## SHCL format 3.0\n' >"${@: -1}" ;;
	*) printf '%s\n' "${line}" ;;
esac
EOF
chmod +x "${xcDir}/ref"
for m in two nonl tsv crlf abrt nogate; do cp "${xcDir}/ref" "${xcDir}/${m}"; done
printf 'a: 1\n' > "${xcDir}/corpus/001-a/input.shcl"
printf 'query\ttype\texpected\tstatus\na\tint\t1\tok\nzz\tcount\t0\tok' > "${xcDir}/corpus/001-a/reads.tsv"
## The run's strict flag and skip list stay out, since these dumps leave out
## folders on purpose; a row that wants either sets it in xcEnv.
xcEnv=()
fCrosscheck(){  ## fCrosscheck ARGS...: crosscheck's stdout and stderr in xcOut, its exit in xcRc
	xcRc=0
	xcOut="$(cd "${repoDir}" && env -u SHCL_GATE_STRICT SHCL_GATE_SKIPS=/dev/null CPU_CAP=2 ${xcEnv[@]+"${xcEnv[@]}"} bash cicd/utility/crosscheck.bash "$@" 2>&1)" || xcRc=$?
}
fCrosscheck --corpus "${xcDir}/corpus" "ref|${xcDir}/ref" "other|${xcDir}/ref"
[[ "${xcRc}" == 0 && "${xcOut}" == *"bindings agree on"* ]] || fBad "crosscheck self-test: two identical stubs did not agree (exit ${xcRc}): ${xcOut@Q}"
fCrosscheck --corpus "${xcDir}/corpus" "ref|${xcDir}/ref" "two|${xcDir}/two"
[[ "${xcRc}" == 1 && "${xcOut}" == *"DIVERGE usage version:"* && "${xcOut}" == *"DIVERGE usage about:"* \
	&& "${xcOut}" =~ crosscheck:\ 2/[0-9]+\ comparison ]] \
	|| fBad "crosscheck did not report both divergences and the count (exit ${xcRc}): ${xcOut@Q}"
fCrosscheck --corpus "${xcDir}/corpus" "ref|${xcDir}/ref" "nonl|${xcDir}/nonl"
[[ "${xcRc}" == 1 && "${xcOut}" == *"DIVERGE usage version:"* ]] || fBad "crosscheck missed a dropped final newline (exit ${xcRc})"
fCrosscheck --corpus "${xcDir}/corpus" "ref|${xcDir}/ref" "tsv|${xcDir}/tsv"
[[ "${xcRc}" == 1 && "${xcOut}" == *"DIVERGE count zz:"* ]] || fBad "crosscheck skipped a last reads.tsv row with no final newline (exit ${xcRc})"
fTest dd51c 20260920-idea4-crosscheck-needs-input
##	20260920 idea 4: a case directory with no input.shcl was skipped without a
##	word, so it looked present and asserted nothing.
mkdir -p "${xcDir}/noinput/002-b"
cp -r "${xcDir}/corpus/001-a" "${xcDir}/noinput/"
cp "${xcDir}/corpus/001-a/reads.tsv" "${xcDir}/noinput/002-b/"
fCrosscheck --corpus "${xcDir}/noinput" "ref|${xcDir}/ref" "other|${xcDir}/ref"
[[ "${xcRc}" == 2 && "${xcOut}" == *"002-b/ has no input.shcl"* ]] || fBad "crosscheck skipped a case directory with no input.shcl (exit ${xcRc}): ${xcOut@Q}"
fCrosscheck --corpus "${xcDir}/empty" "ref|${xcDir}/ref" "other|${xcDir}/ref"
[[ "${xcRc}" == 2 && "${xcOut}" == *"no case directories"* ]] || fBad "crosscheck took an empty corpus (exit ${xcRc})"
fCrosscheck --corpus "${xcDir}/corpus" --extra "${xcDir}/nodump" "ref|${xcDir}/ref" "other|${xcDir}/ref"
[[ "${xcRc}" == 2 ]] || fBad "crosscheck took an --extra directory with no *.shcl (exit ${xcRc})"
fCrosscheck --corpus "${xcDir}/corpus" --min 1000000 "ref|${xcDir}/ref" "other|${xcDir}/ref"
[[ "${xcRc}" == 2 && "${xcOut}" == *"need at least 1000000"* ]] || fBad "crosscheck passed below its --min floor (exit ${xcRc})"
fTest ddca8 2026100114175701-crosscheck-eol-keep-saves
##	2026100114175701: the dump's eol/ inputs go through each binding's keep
##	save with their ops on stdin, and the bytes on disk are compared, CRs and
##	all. An input with no ops, or an eol/ with no input, is a broken dump.
mkdir -p "${xcDir}/eoldump/eol"
printf 'a: 1\n' > "${xcDir}/eoldump/fuzz_00000.shcl"
printf 'a :  1 \r\nb :  2 \n' > "${xcDir}/eoldump/eol/00000.shcl"
printf 'int\tz0\t7\n' > "${xcDir}/eoldump/eol/00000.ops"
fCrosscheck --corpus "${xcDir}/corpus" --extra "${xcDir}/eoldump" "ref|${xcDir}/ref" "other|${xcDir}/ref"
[[ "${xcRc}" == 0 && "${xcOut}" == *"PASS ddca7 "* ]] || fBad "crosscheck: two identical keep saves did not agree (exit ${xcRc}): ${xcOut@Q}"
fCrosscheck --corpus "${xcDir}/corpus" --extra "${xcDir}/eoldump" "ref|${xcDir}/ref" "crlf|${xcDir}/crlf"
[[ "${xcRc}" == 1 && "${xcOut}" == *"DIVERGE keep save 00000.shcl: crlf vs ref"* && "${xcOut}" == *"FAIL ddca7 "* ]] \
	|| fBad "crosscheck missed a keep save that ends its lines in CRLF (exit ${xcRc}): ${xcOut@Q}"
mkdir -p "${xcDir}/eolnoops/eol"
cp "${xcDir}/eoldump/fuzz_00000.shcl" "${xcDir}/eolnoops/"
cp "${xcDir}/eoldump/eol/00000.shcl" "${xcDir}/eolnoops/eol/"
fCrosscheck --corpus "${xcDir}/corpus" --extra "${xcDir}/eolnoops" "ref|${xcDir}/ref" "other|${xcDir}/ref"
[[ "${xcRc}" == 2 && "${xcOut}" == *"has no .ops beside it"* ]] || fBad "crosscheck took an eol/ input with no ops (exit ${xcRc}): ${xcOut@Q}"
mkdir -p "${xcDir}/eolempty/eol"
cp "${xcDir}/eoldump/fuzz_00000.shcl" "${xcDir}/eolempty/"
fCrosscheck --corpus "${xcDir}/corpus" --extra "${xcDir}/eolempty" "ref|${xcDir}/ref" "other|${xcDir}/ref"
[[ "${xcRc}" == 2 && "${xcOut}" == *"empty keep-save dump"* ]] || fBad "crosscheck took an empty eol/ (exit ${xcRc})"
fTest ddg86 2026100307163912-crosscheck-dump-folder-missing
##	2026100307163912: a dump with no eol/ folder turned the keep-save replay
##	off without a word, strict or not.
mkdir -p "${xcDir}/noeol/kept"
cp "${xcDir}/eoldump/fuzz_00000.shcl" "${xcDir}/noeol/"
cp "${xcDir}/eoldump/eol/00000.shcl" "${xcDir}/eoldump/eol/00000.ops" "${xcDir}/noeol/kept/"
xcEnv=(SHCL_GATE_STRICT=1)
fCrosscheck --corpus "${xcDir}/corpus" --extra "${xcDir}/noeol" "ref|${xcDir}/ref" "other|${xcDir}/ref"
[[ "${xcRc}" == 2 && "${xcOut}" == *"has no eol/ folder"* ]] || fBad "a strict crosscheck took a dump with no eol/ (exit ${xcRc}): ${xcOut@Q}"
: > "${xcDir}/skips"
xcEnv=(SHCL_GATE_SKIPS="${xcDir}/skips")
fCrosscheck --corpus "${xcDir}/corpus" --extra "${xcDir}/noeol" "ref|${xcDir}/ref" "other|${xcDir}/ref"
[[ "${xcRc}" == 0 && "${xcOut}" == *"SKIP ddca7 "* && "${xcOut}" == *"PASS ddesf "* && "$(cat "${xcDir}/skips")" == "crosscheck eol" ]] \
	|| fBad "crosscheck did not note a dump with no eol/ as a skip (exit ${xcRc}, skips $(cat "${xcDir}/skips")): ${xcOut@Q}"
xcEnv=()
fTest ddgtp 2026100313174976-crosscheck-shows-a-crash
##	2026100313174976: a Python CLI killed by SIGABRT under load showed only as
##	exit 134 in the diff, and its stderr was thrown away. The stub exits 134
##	rather than raising the signal, since crosscheck sees only the status and a
##	real abort would leave a core behind on every run.
fCrosscheck --corpus "${xcDir}/corpus" "ref|${xcDir}/ref" "abrt|${xcDir}/abrt"
[[ "${xcRc}" == 1 && "${xcOut}" == *"abrt was killed by signal 6 (SIGABRT, exit 134)"* && "${xcOut}" == *"| Fatal Python error: stub abort"* \
	&& "${xcOut}" == *"| stub about refused"* ]] || fBad "crosscheck did not show a crashed binding's signal and stderr (exit ${xcRc}): ${xcOut@Q}"
fCrosscheck --corpus "${xcDir}/corpus" "ref|${xcDir}/ref" "two|${xcDir}/two"
[[ "${xcRc}" == 1 && "${xcOut}" != *"stderr:"* && "${xcOut}" != *"killed by signal"* ]] || fBad "crosscheck showed stderr or a signal for a binding that had neither (exit ${xcRc}): ${xcOut@Q}"
fTest de114 20261015-16-crosscheck-bad-op-must-fail
##	Code review 20261015 item 16: the bad-op dimension only compared the
##	bindings, so a write-bad.ops line every binding took passed. The CLI as
##	two bindings has to fail on a good line there, and pass on a refused one.
for d in badop badok; do
	mkdir -p "${xcDir}/${d}/001-a"
	cp "${xcDir}/corpus/001-a/input.shcl" "${xcDir}/corpus/001-a/reads.tsv" "${xcDir}/${d}/001-a/"
done
printf '# a good line\nint\tb\t2\n' > "${xcDir}/badop/001-a/write-bad.ops"
printf 'int\tb\n' > "${xcDir}/badok/001-a/write-bad.ops"
fCrosscheck --corpus "${xcDir}/badop" "rust|${cli}" "again|${cli}"
[[ "${xcRc}" == 1 && "${xcOut}" == *"NOT REFUSED set-bad 001-a line 1: rust exited 0 with 30 byte(s) on stdout"* ]] \
	|| fBad "crosscheck passed a write-bad.ops line the CLI took (exit ${xcRc}): ${xcOut@Q}"
fCrosscheck --corpus "${xcDir}/badok" "rust|${cli}" "again|${cli}"
[[ "${xcRc}" == 0 && "${xcOut}" != *"NOT REFUSED"* ]] || fBad "crosscheck failed a write-bad.ops line the CLI refused (exit ${xcRc}): ${xcOut@Q}"
fTest de18s 2026101609320201-crosscheck-save-gate-answers
##	2026101609320201: the save gate's write rows, the corpus one and the 4 on
##	a file whose load dropped a line, only compared the bindings. Now the
##	reference has to give each row's answer. A stub that writes where it has
##	to refuse, a case whose lost row says it can't be written, and a case
##	whose expected.shcl isn't what the write left each have to fail.
mkdir -p "${xcDir}/gate/001-a" "${xcDir}/gate/002-b"
cp "${xcDir}/corpus/001-a/input.shcl" "${xcDir}/gate/001-a/"
printf 'query\ttype\texpected\tstatus\n-\tlost\t1\t-\n' > "${xcDir}/gate/001-a/reads.tsv"
cp "${xcDir}/corpus/001-a/input.shcl" "${xcDir}/corpus/001-a/reads.tsv" "${xcDir}/gate/002-b/"
printf 'b: 2\n' > "${xcDir}/gate/002-b/expected.shcl"
fCrosscheck --corpus "${xcDir}/gate" "nogate|${xcDir}/nogate" "ref|${xcDir}/ref"
[[ "${xcRc}" == 1 && "${xcOut}" == *"WRONG ANSWER write refuses to drop a line: nogate exited 0, and the call has to exit 7"* \
	&& "${xcOut}" == *"WRONG ANSWER fmt --write 001-a: nogate exited 0, and the call has to exit 7"* \
	&& "${xcOut}" == *"WRONG ANSWER fmt --write 002-b: nogate left the file different from expected.shcl"* ]] \
	|| fBad "crosscheck passed a save gate answer the reference got wrong (exit ${xcRc}): ${xcOut@Q}"

fTest de89c 2026102108300000-run-from-a-frozen-copy
##	2026102108300000: a run of hours read the checkout, so nothing could merge
##	or check out there until it ended, and an edit to cicd.bash took the run on
##	into the new text. Stages 2-6 now run from a locked worktree holding the
##	tree the format stage left, uncommitted work included. A stub repo's tests
##	stage looks around the copy, then edits the checkout and the engine in place.
frz="${tmpDir}/frozen"; frzLive="${frz}/live"; frzOut="${frz}/out"
mkdir -p "${frzLive}/cicd/utility/include" "${frzLive}/cicd/artifacts" "${frz}/tmp" "${frzOut}"
cp "${repoDir}/cicd/cicd.bash" "${frzLive}/cicd/"
cp "${repoDir}/cicd/utility/green-tree.bash" "${frzLive}/cicd/utility/"
cp "${repoDir}/cicd/utility/include/gfs-rotate.bash" "${repoDir}/cicd/utility/include/frozen-tree.bash" "${repoDir}/cicd/utility/include/stop-descendants.bash" "${repoDir}/cicd/utility/include/safe-rm.bash" "${repoDir}/cicd/utility/include/cpu-cap.bash" "${repoDir}/cicd/utility/include/mem-cap.bash" "${frzLive}/cicd/utility/include/"
cp "${repoDir}/.gitignore" "${frzLive}/"
cat > "${frzLive}/cicd/config.bash" <<'EOF'
APP_NAME="stub"; EXE_NAME="stub"; VERSION_MANIFEST="Cargo.toml"; LINT_LOG_DIR=""
FMT_CMD=(touch formatted); FMT_CHECK_CMD=(); BUILD_CMD=(); LINT_CMD=()
TEST_CMD=(bash "${STUB_PROBE}")
SHELLCHECK_TARGETS=(); BINDING_CLIS=(); LARGEDOC_MIB=0
PROFILE_ENABLE=0; GIF_ENABLE=0; GIT_PUBLISH=(); DOGFOOD_FIXED_DESTS=()
RELEASE_NATIVE_CMD=(); RELEASE_NATIVE_BIN=""; RELEASE_NATIVE_OSARCH="x"
CROSS_TARGETS=(); RELEASE_ARTIFACT_DIR=""; CROSS_CHECKS=()
FROZEN_LINKS=(cicd/artifacts)
EOF
cat > "${frz}/probe.bash" <<'EOF'
set -e
o="${STUB_OUT}"
pwd -P > "${o}/where"
cat edited > "${o}/edited-before"
if [[ -f untracked ]]; then echo yes > "${o}/untracked"; fi
if [[ -f formatted ]]; then echo yes > "${o}/formatted"; fi
if [[ -e gone ]]; then echo yes > "${o}/gone"; fi
git worktree list --porcelain > "${o}/worktrees"
echo art > cicd/artifacts/made
echo late > "${STUB_LIVE}/edited"
echo late > "${STUB_LIVE}/late"
## In place, the way an editor saves, and longer at the top.
{ printf '#%.0s' {1..400}; echo; cat "${STUB_LIVE}/cicd/cicd.bash"; } > "${o}/eng.new"
cat "${o}/eng.new" > "${STUB_LIVE}/cicd/cicd.bash"
cat edited > "${o}/edited-after"
EOF
cp "${frzLive}/cicd/cicd.bash" "${frz}/eng.orig"
if (
	cd "${frzLive}" && git init -q -b main . && printf 'clean\n' > edited && printf 'x\n' > gone \
		&& git add .gitignore cicd edited gone \
		&& git -c user.email=stub@example.invalid -c user.name=stub commit -qm stub \
		&& printf 'dirty\n' > edited && printf 'u\n' > untracked && rm gone
); then
	frzHeadTree="$(git -C "${frzLive}" rev-parse 'HEAD^{tree}')"
	frzRc=0
	( cd "${frzLive}" && env -u SHCL_FROZEN -u SHCL_RUN_PART -u SHCL_GATE_STRICT TMPDIR="${frz}/tmp" HOST_TEMP="${frz}/tmp" STUB_PROBE="${frz}/probe.bash" STUB_OUT="${frzOut}" STUB_LIVE="${frzLive}" \
		bash cicd/cicd.bash -y --no-sync --no-container ) > "${frz}/run.log" 2>&1 || frzRc=$?
	if ((frzRc)) || ! grep -qF 'CI/CD: done.' "${frz}/run.log"; then fBad "a run whose checkout and engine were edited mid-run failed (exit ${frzRc}): $(tail -n 5 "${frz}/run.log")"; fi
	frzWhere="$(cat "${frzOut}/where" 2>/dev/null || true)"
	[[ "${frzWhere}" == "${frz}/tmp/stub/"[0-9]*_[0-9][0-9][0-9]/tree ]] || fBad "the tests stage ran in ${frzWhere@Q}, not a frozen copy in the run's folder"
	[[ "$(cat "${frzOut}/edited-before" 2>/dev/null || true)" == dirty ]] || fBad "the frozen copy lacks the checkout's uncommitted edit"
	[[ "$(cat "${frzOut}/edited-after" 2>/dev/null || true)" == dirty ]] || fBad "an edit to the checkout mid-run reached the frozen copy"
	[[ -f "${frzOut}/untracked" ]] || fBad "the frozen copy lacks the checkout's untracked file"
	[[ -f "${frzOut}/formatted" ]] || fBad "the frozen copy was taken before the format stage"
	[[ ! -e "${frzOut}/gone" ]] || fBad "the frozen copy holds a file deleted in the checkout"
	grep -qF 'locked' "${frzOut}/worktrees" 2>/dev/null || fBad "the frozen copy's worktree wasn't locked, so a prune could drop it"
	[[ -f "${frzLive}/cicd/artifacts/made" ]] || fBad "what the copy wrote to a FROZEN_LINKS dir isn't in the checkout"
	if ! { grep -qE 'plus 4 uncommitted file\(s\)' "${frz}/run.log" && grep -qE '^[[:space:]]+D[[:space:]]+gone$' "${frz}/run.log"; }; then
		fBad "the run doesn't say what it copied: $(grep -A5 'Frozen copy' "${frz}/run.log" || true)"
	fi
	[[ "$(git -C "${frzLive}" worktree list --porcelain | grep -c '^worktree ')" == 1 ]] || fBad "the frozen copy is still registered after the run: $(git -C "${frzLive}" worktree list)"
	if compgen -G "${frz}/tmp/stub/*/tree" >/dev/null; then fBad "the frozen copy's folder is still there after the run"; fi
	##	The record names the tree that was tested: the checkout as the format
	##	stage left it, never HEAD's, and never what it held at the end.
	cp "${frz}/eng.orig" "${frzLive}/cicd/cicd.bash"; printf 'dirty\n' > "${frzLive}/edited"; rm -f "${frzLive}/late"
	frzTree="$(bash "${repoDir}/cicd/utility/green-tree.bash" tree "${frzLive}" || true)"
	bash "${repoDir}/cicd/utility/green-tree.bash" passed "${frzLive}" "${frzTree}" || fBad "the tree the frozen copy tested wasn't recorded in the checkout's git dir"
	if bash "${repoDir}/cicd/utility/green-tree.bash" passed "${frzLive}" "${frzHeadTree}"; then fBad "HEAD's tree was recorded for a run that tested uncommitted work"; fi
	##	--no-freeze runs in place, as before.
	: > "${frzOut}/where"
	( cd "${frzLive}" && env -u SHCL_FROZEN -u SHCL_RUN_PART -u SHCL_GATE_STRICT TMPDIR="${frz}/tmp" HOST_TEMP="${frz}/tmp" STUB_PROBE="${frz}/probe.bash" STUB_OUT="${frzOut}" STUB_LIVE="${frzLive}" \
		bash cicd/cicd.bash -y --no-sync --no-container --no-freeze ) > "${frz}/run2.log" 2>&1 || true
	[[ "$(cat "${frzOut}/where")" == "$(cd "${frzLive}" && pwd -P)" ]] || fBad "a --no-freeze run's tests ran in $(cat "${frzOut}/where"), not the checkout"
else
	fBad "could not stand up the frozen-copy stub repo"
fi

fTest debqj 2026102322233656-check-migrate-errors-past-a-missing-schema
##	2026102322233656: check-migrate read a file's errors from `check`, which
##	exits 8 with no diagnostics when the Schema line names a missing file, so
##	such a file counted 0 errors and upgrade looked wrong for leaving it.
eval "$(sed -n '/^fCheckNew()/p;/^fErrors()/p' "${repoDir}/cicd/utility/check-migrate.bash")"
cmDir="${tmpDir}/cm-schema"; mkdir -p "${cmDir}"
printf 'a: 1\nno colon here\n##    Schema   missing.shcl\n' > "${cmDir}/cfg.shcl"
cmN="$(newCli="${cli}" fErrors "${cmDir}/cfg.shcl")"
[[ "${cmN}" == 1 ]] || fBad "check-migrate counted ${cmN} error(s) in a file naming a missing schema, not 1"
cmOut="$(newCli="${cli}" fCheckNew - < "${cmDir}/cfg.shcl")"
[[ "${cmOut}" == *"line 2: Error: E014"* ]] || fBad "check-migrate's read of stdin naming a missing schema had no E014: ${cmOut@Q}"

fTest ded1s 2026102421025778-cpu-cap-half-quarter-busy
##	2026102421025778: half the CPUs, a quarter for a hard step or when the
##	1-minute load is over half the CPU count, never under 1, and a count the
##	caller gave holds over all of it. nproc and the load are stand-ins.
ccDir="${tmpDir}/cpucap"; mkdir -p "${ccDir}/bin"
# shellcheck disable=SC2016  ## the stub's own variable
printf '#!/bin/sh\necho "${CC_CPUS}"\n' > "${ccDir}/bin/nproc"; chmod +x "${ccDir}/bin/nproc"
fCcRun(){  ## fCcRun CPUS LOAD FIXED [hard] -> "CPU_CAP|why|CARGO_BUILD_JOBS|RUST_TEST_THREADS|GOMAXPROCS|RAYON_NUM_THREADS"
	printf '%s 1.00 1.00 1/100 1\n' "$2" > "${ccDir}/loadavg"
	# shellcheck disable=SC2016,SC2031  ## the inner shell's own variables; the gate's own PATH, which no subshell above changed for this one
	CC_CPUS="$1" SHCL_CPU_FIXED="$3" PATH="${ccDir}/bin:${PATH}" cpuLoadFile="${ccDir}/loadavg" "${BASH}" -c 'set -euo pipefail; source "$1"; fCpuCap "${2:-}"
		printf "%s|%s|%s|%s|%s|%s" "${CPU_CAP}" "${cpuWhy}" "${CARGO_BUILD_JOBS}" "${RUST_TEST_THREADS}" "${GOMAXPROCS}" "${RAYON_NUM_THREADS}"' _ \
		"${repoDir}/cicd/utility/include/cpu-cap.bash" "${4:-}" 2>&1 || true
}
for ccRow in '32|1.53||-|16|' '32|16.00||-|16|' '32|16.01||-|8|busy' '32|40.5||-|8|busy' '32|0.10||hard|8|hard step' \
	'32|40.5|4|-|4|given' '32|0.10|4|hard|4|given' '1|0.00||-|1|' '1|9.00||-|1|busy' '3|0.00||hard|1|hard step' '2|1.01||-|1|busy'; do
	IFS='|' read -r ccCpus ccLoad ccFixed ccHard ccCap ccWhy <<< "${ccRow}"
	[[ "${ccHard}" == - ]] && ccHard=''
	ccOut="$(fCcRun "${ccCpus}" "${ccLoad}" "${ccFixed}" "${ccHard}")"
	[[ "${ccOut}" == "${ccCap}|${ccWhy}|${ccCap}|${ccCap}|${ccCap}|${ccCap}" ]] \
		|| fBad "cpu-cap at ${ccCpus} CPUs, load ${ccLoad}, fixed '${ccFixed}', '${ccHard}' gave ${ccOut@Q}, not ${ccCap} (${ccWhy:-plain}) on every knob"
done

fTest ded1t 2026102421025778-each-step-checks-the-cap
##	cicd.bash works the cap out again before each step: a HARD_STEPS match and
##	every leak check get a quarter, and the jobs line prints only when the cap
##	changes. A run it starts gets the caller's count, not the step's.
eval "$(sed -n '/^fCpuStep(){/,/^}/p;/^fRunExtras(){/,/^}/p;/^fStep(){/p' "${repoDir}/cicd/cicd.bash")"
declare -F fCpuStep fRunExtras fStep > /dev/null || fBad "fCpuStep, fRunExtras or fStep is no longer where this test lifts it from in cicd.bash"
# shellcheck disable=SC2016,SC2031  ## the inner shell's own variables; the gate's own PATH, which no subshell above changed for this one
ccOut="$(CC_CPUS=32 PATH="${ccDir}/bin:${PATH}" cpuLoadFile="${ccDir}/loadavg" SHCL_CPU_FIXED='' "${BASH}" -c 'set -euo pipefail
	source "$1"; eval "$2"
	fEcho_Clean(){ echo "$*"; }
	printf "0.50 0 0 1/1 1\n" > "${cpuLoadFile}"
	HARD_STEPS=(sanitize-c.bash); cpu_said=""
	fStep true; fRunExtras true "echo cap=\${CPU_CAP}"
	fRunExtras ": sanitize-c.bash; echo cap=\${CPU_CAP}"
	fRunExtras --hard "echo cap=\${CPU_CAP}"
	printf "20.00 0 0 1/1 1\n" > "${cpuLoadFile}"
	fStep echo cap=busy' _ "${repoDir}/cicd/utility/include/cpu-cap.bash" \
	"$(declare -f fCpuStep fRunExtras fStep)" 2>&1 || true)"
# shellcheck disable=SC2016  ## the steps' own text, printed as is
ccWant='jobs: 16 of 32 CPUs
extra: true
extra: echo cap=${CPU_CAP}
cap=16
jobs: 8 of 32 CPUs (hard step)
extra: : sanitize-c.bash; echo cap=${CPU_CAP}
cap=8
extra: echo cap=${CPU_CAP}
cap=8
jobs: 8 of 32 CPUs (busy, load 20.00)
cap=busy'
[[ "${ccOut}" == "${ccWant}" ]] || fBad "cicd.bash's per-step cap went wrong: ${ccOut@Q}"
# shellcheck disable=SC2016  ## cicd.bash's own text, matched literally
grep -qF 'fRunExtras --hard "${LEAKCHECK_STEPS[@]}"' "${repoDir}/cicd/cicd.bash" || fBad "cicd.bash no longer runs the leak checks as hard steps"
# shellcheck disable=SC2016  ## cicd.bash's own text, matched literally
grep -qF -- '-e "SHCL_CPU_FIXED=${SHCL_CPU_FIXED}"' "${repoDir}/cicd/cicd.bash" || fBad "the run in the image no longer gets the caller's CPU count"
## The run's own priority, which every child takes.
ccPri="$(grep -E '^renice -n 19 -p |^if command -v ionice ' "${repoDir}/cicd/cicd.bash" || true)"
# shellcheck disable=SC2016  ## the inner shell's own variables
ccOut="$("${BASH}" -c 'eval "$1"; printf "%s|" "$(nice)"; if command -v ionice > /dev/null; then ionice -p $$; else echo idle; fi' _ "${ccPri}" 2>&1 || true)"
[[ "${ccOut}" == "19|idle" ]] || fBad "cicd.bash no longer runs at nice 19 and idle I/O: ${ccOut@Q}"

fTest ded1v 2026102421025778-config-arrays-name-no-count
##	A plain array in config.bash expands while it loads, so a count in one
##	would stay at the run's first cap. The engine exports the knobs instead.
# shellcheck disable=SC2016  ## the inner shell's own variables
ccOut="$(CPU_CAP=777 "${BASH}" -c 'set +u; source "$1"
	for a in FMT_CMD FMT_CHECK_CMD BUILD_CMD LINT_CMD TEST_CMD TEST_QUICK_CMD PROFILE_BUILD_CMD PROFILE_CHECK_BUILD_CMD RELEASE_NATIVE_CMD; do
		declare -n arr="${a}"; if [[ " ${arr[*]-} " == *777* ]]; then echo "${a}"; fi; unset -n arr
	done; true' _ "${repoDir}/cicd/config.bash" 2>&1 || true)"
[[ -z "${ccOut}" ]] || fBad "config.bash arrays fixed a CPU count at load: ${ccOut@Q}"
## HARD_STEPS takes the sanitizer, race and soak runs, and no build or lint step.
# shellcheck disable=SC2016  ## the inner shell's own variables
ccOut="$(CPU_CAP=1 "${BASH}" -c 'set +u; source "$1"
	fHard(){ local p; for p in "${HARD_STEPS[@]}"; do if [[ "$1" == *"${p}"* ]]; then return 0; fi; done; return 1; }
	for s in "${BUILD_CMD[*]}" "${BUILD_EXTRA[@]}" "${LINT_CMD[*]}" "${LINT_EXTRA[@]}" "${TEST_QUICK_CMD[*]}"; do if fHard "${s}"; then echo "hard: ${s}"; fi; done
	for s in "${TEST_CMD[*]}" "${TEST_EXTRA[@]}"; do
		case "${s}" in *sanitize-c.bash*|*sanitize-rust.bash*|*" -race "*|*tests/soak.py*|*SHCL_FUZZ_ITERS=200000*) fHard "${s}" || echo "not hard: ${s}" ;; esac
	done; true' _ "${repoDir}/cicd/config.bash" 2>&1 || true)"
[[ -z "${ccOut}" ]] || fBad "config.bash's HARD_STEPS took the wrong steps: ${ccOut@Q}"

fTest dee4s 2026102421543041-sizes-printed-are-apparent
##	du counts allocated blocks, and ZFS gives a new file its blocks only at
##	the next sync, so a release build just written read 1.0K.
duPlain="$(grep -nE 'du -h( |$)' "${repoDir}/cicd/cicd.bash" "${repoDir}/cicd/utility/package.bash" | grep -vF -e '--apparent-size' || true)"
[[ -z "${duPlain}" ]] || fBad "a file size printed from allocated blocks: ${duPlain}"

fTest demx9 2026103011015050-profile-check-reads-its-own-status
##	PROFILE_CHECK printed PASS and then compared against the old word, so a
##	passing calibration returned 1. check-push-gate's stand-in engine replaces
##	PROFILE_CHECK, so this runs config.bash's own string.
# shellcheck disable=SC2016  ## the inner shell's own variables
pcRun='set +u; source "$1"; PROFILE_BIN="$2"; eval "${PROFILE_CHECK}"'
mkdir -p "${tmpDir}/profcheck"
printf '#!/bin/sh\nexit 0\n' > "${tmpDir}/profcheck/pass.sh"
printf '#!/bin/sh\nexit 1\n' > "${tmpDir}/profcheck/fail.sh"
chmod +x "${tmpDir}/profcheck/pass.sh" "${tmpDir}/profcheck/fail.sh"
pcRc=0; pcOut="$("${BASH}" -c "${pcRun}" _ "${repoDir}/cicd/config.bash" "${tmpDir}/profcheck/pass.sh" 2>&1)" || pcRc=$?
[[ "${pcRc}" == 0 && "${pcOut}" == "PASS dczst profiler attribution-calibration" ]] || fBad "PROFILE_CHECK on a passing profiler: exit ${pcRc}, ${pcOut@Q}"
pcRc=0; pcOut="$("${BASH}" -c "${pcRun}" _ "${repoDir}/cicd/config.bash" "${tmpDir}/profcheck/fail.sh" 2>&1)" || pcRc=$?
[[ "${pcRc}" == 1 && "${pcOut}" == "FAIL dczst profiler attribution-calibration" ]] || fBad "PROFILE_CHECK on a failing profiler: exit ${pcRc}, ${pcOut@Q}"

fTest demzb 2026102419263422-box-rows-suites-long
##	vmDebARM64 runs under TCG, where its suites took far longer than a full run
##	can give, so its row says suites=go|suites-long: Go every run, about 3
##	minutes, and the rest only with --long. fBoxRow makes the words one, which
##	check-boxes.bash's own pattern has to take, and passes on a word it doesn't
##	know for check-boxes.bash to refuse.
# shellcheck disable=SC2016  ## the inner shell's own variables
brOut="$("${BASH}" -c 'set -Eeuo pipefail; eval "$1"; eval "$2"
	built_arts=("linux-arm64|/r/arm" "freebsd-x86_64|/r/bsd")
	fArtOf(){ local a; for a in "${built_arts[@]}"; do if [[ "${a%%|*}" == "$1" ]]; then printf "%s\n" "${a#*|}"; fi; done; }
	for long_run in 0 1; do
		for r in "a|u@a|linux-arm64|suites-long" "b|u@b|freebsd-x86_64|suites" "c|u@c|linux-arm64" "d|u@d|linux-arm64|suites=go|suites-long" \
			"e|u@e|freebsd-x86_64|suites-long=c,go|suites=go" "f|u@f|linux-arm64|suites-long=go"; do
			o="$(fBoxRow "${r}")"; printf "%s " "${o}"
			IFS="|" read -r _ _ _ s <<< "${o}"; [[ -z "${s}" || "${s}" =~ ${suitesRe} ]] || printf "(refused) "
		done
		printf "%s " "$(fBoxRow "g|u@g|linux-arm64|suites=go|bogus")"
	done' _ "$(sed -n '/^fBoxRow()/,/^}/p' "${repoDir}/cicd/cicd.bash")" "$(grep '^suitesRe=' "${repoDir}/cicd/utility/check-boxes.bash")" 2>&1 || true)"
brWant="a|u@a|/r/arm b|u@b|/r/bsd|suites c|u@c|/r/arm d|u@d|/r/arm|suites=go e|u@e|/r/bsd|suites=go f|u@f|/r/arm g|u@g|/r/arm|suites=go|bogus "
brWant+="a|u@a|/r/arm|suites b|u@b|/r/bsd|suites c|u@c|/r/arm d|u@d|/r/arm|suites e|u@e|/r/bsd|suites=c,go f|u@f|/r/arm|suites=go g|u@g|/r/arm|suites=go|bogus "
[[ "${brOut}" == "${brWant}" ]] || fBad "cicd.bash's REMOTE_BOXES rows: ${brOut@Q}"
## check-boxes.bash refuses a suite it has no name for.
brRc=0; "${repoDir}/cicd/utility/check-boxes.bash" /bin/true "x|u@x||suites=go,perl" > /dev/null 2>&1 || brRc=$?
[[ "${brRc}" == 2 ]] || fBad "check-boxes.bash took suites=go,perl: exit ${brRc}"

fTest desjj 2026110215285701-boxes-helper-from-path
##	The VM state helper is SHCL_VM_STATE or vm-state on PATH, never a path
##	from one machine's private setup. With neither, a box is a SKIP.
mkdir -p "${tmpDir}/vms/none" "${tmpDir}/vms/bin"
# shellcheck disable=SC2016  ## the stand-in's own arguments
printf '#!/bin/sh\necho "vm-state ran: $1 $2" >&2\nexit 1\n' > "${tmpDir}/vms/bin/vm-state"
chmod +x "${tmpDir}/vms/bin/vm-state"; : > "${tmpDir}/vms/box.bin"
for vmsDir in none bin; do
	vmsOut="$(env -u SHCL_VM_STATE HOME="${tmpDir}/vms" PATH="${tmpDir}/vms/${vmsDir}:/usr/bin:/bin" \
		"${repoDir}/cicd/utility/check-boxes.bash" /bin/true "x|u@x|${tmpDir}/vms/box.bin" 2>&1 || true)"
	case "${vmsDir}" in
		none) [[ "${vmsOut}" == *"SKIP x: no VM state helper"* ]] || fBad "check-boxes.bash found a VM state helper off PATH: ${vmsOut##*$'\n'}" ;;
		bin)  [[ "${vmsOut}" == *"vm-state ran: wrap x"* ]] || fBad "check-boxes.bash didn't run vm-state from PATH: ${vmsOut##*$'\n'}" ;;
	esac
done

fTest den87 2026103016433943-winbox-suites
##	A Windows box's suites are win-runners.bash, run whole: check-boxes.bash
##	refuses a LIST on one, and --list puts win-runners.bash beside
##	check-boxes.bash only for a Windows row with suites, suites-long under
##	--long only.
brRc=0; "${repoDir}/cicd/utility/check-boxes.bash" /bin/true "x|u@x|/r/shcl.exe|suites=go" > /dev/null 2>&1 || brRc=$?
[[ "${brRc}" == 2 ]] || fBad "check-boxes.bash took suites=go on a Windows box: exit ${brRc}"
# shellcheck disable=SC2016  ## the inner shell's own variables
brOut="$("${BASH}" -c 'set -Eeuo pipefail; eval "$1"
	for long_run in 0 1; do
		for r in "w|u@w|windows-x86_64|suites" "v|u@v|windows-x86_64|suites-long" "u|u@u|windows-x86_64" "f|u@f|freebsd-x86_64|suites"; do
			fBoxListStep "${r}" | tr "\037" "^"
		done
	done' _ "$(sed -n '/^fBoxListStep()/,/^}/p' "${repoDir}/cicd/cicd.bash")" 2>&1 || true)"
brWant="w^check-boxes.bash && win-runners.bash v^check-boxes.bash u^check-boxes.bash f^check-boxes.bash "
brWant+="w^check-boxes.bash && win-runners.bash v^check-boxes.bash && win-runners.bash u^check-boxes.bash f^check-boxes.bash"
[[ "${brOut//$'\n'/ }" == "${brWant}" ]] || fBad "--list's box steps: ${brOut@Q}"
## Every row's words are ones fBoxRow takes, and the TCG box runs only Go in a
## run without --long.
# shellcheck disable=SC2016  ## the inner shell's own variables
brOut="$("${BASH}" -c 'set +u; source "$1"; l="(rust|go|python|c|cli|fs)(,(rust|go|python|c|cli|fs))*"
	for r in "${REMOTE_BOXES[@]}"; do IFS="|" read -r b _ _ s <<< "${r}"; IFS="|" read -ra ws <<< "${s}"
		for w in "${ws[@]}"; do [[ "${w}" =~ ^suites(-long)?(=${l})?$ || "${w}" == perf ]] || echo "${b}: ${w}"; done; done
	for r in "${REMOTE_BOXES[@]}"; do case "${r}" in vmDebARM64\|*) [[ "${r}" == *"|suites=go|suites-long" ]] || echo "vmDebARM64 not suites=go|suites-long: ${r}" ;; esac; done; true' _ "${repoDir}/cicd/config.bash" 2>&1 || true)"
[[ -z "${brOut}" ]] || fBad "config.bash's REMOTE_BOXES: ${brOut@Q}"

fTest dep89 2026103016433965-box-perf
##	Timed work goes to vm925w: a Windows row's perf runs perf-gate.bash there.
##	check-boxes.bash takes perf beside a suites word and refuses it on a row
##	that isn't Windows, fBoxRow passes it on, --list puts perf-gate.bash beside
##	check-boxes.bash for it, and config.bash's vm925w row has it.
# shellcheck disable=SC2016  ## the inner shell's own variables
brOut="$("${BASH}" -c 'set -Eeuo pipefail; eval "$1"; eval "$2"
	for r in "w|u@w|/r/s.exe|perf" "w|u@w|/r/s.exe|suites|perf" "w|u@w|/r/s|perf|suites=go" "w|u@w|/r/s|suites|suites" "w|u@w|/r/s|perfx"; do
		if fRowWords "${r}"; then printf "%s,%s,%s " "${bin}" "${suites:--}" "${perf}"; else printf "refused "; fi
	done' _ "$(grep '^suitesRe=' "${repoDir}/cicd/utility/check-boxes.bash")" "$(sed -n '/^fRowWords()/,/^}/p' "${repoDir}/cicd/utility/check-boxes.bash")" 2>&1 || true)"
[[ "${brOut}" == "/r/s.exe,-,1 /r/s.exe,suites,1 /r/s,suites=go,1 refused refused " ]] || fBad "check-boxes.bash's row words: ${brOut@Q}"
brRc=0; "${repoDir}/cicd/utility/check-boxes.bash" /bin/true "x|u@x|/r/shcl|perf" > /dev/null 2>&1 || brRc=$?
[[ "${brRc}" == 2 ]] || fBad "check-boxes.bash took perf on a box that isn't Windows: exit ${brRc}"
# shellcheck disable=SC2016  ## the inner shell's own variables
brOut="$("${BASH}" -c 'set -Eeuo pipefail; eval "$1"; eval "$2"
	built_arts=("windows-x86_64|/r/win.exe")
	fArtOf(){ local a; for a in "${built_arts[@]}"; do if [[ "${a%%|*}" == "$1" ]]; then printf "%s\n" "${a#*|}"; fi; done; }
	for long_run in 0 1; do
		for r in "v|u@v|windows-x86_64|perf" "w|u@w|windows-x86_64|suites-long|perf" "f|u@f|freebsd-x86_64|perf"; do
			printf "%s %s " "$(fBoxRow "${r}")" "$(fBoxListStep "${r}" | tr "\037" "^")"
		done
	done' _ "$(sed -n '/^fBoxRow()/,/^}/p' "${repoDir}/cicd/cicd.bash")" "$(sed -n '/^fBoxListStep()/,/^}/p' "${repoDir}/cicd/cicd.bash")" 2>&1 || true)"
brWant="v|u@v|/r/win.exe|perf v^check-boxes.bash && perf-gate.bash w|u@w|/r/win.exe|perf w^check-boxes.bash && perf-gate.bash f|u@f||perf f^check-boxes.bash "
brWant+="v|u@v|/r/win.exe|perf v^check-boxes.bash && perf-gate.bash w|u@w|/r/win.exe|suites|perf w^check-boxes.bash && win-runners.bash && perf-gate.bash f|u@f||perf f^check-boxes.bash "
[[ "${brOut}" == "${brWant}" ]] || fBad "perf rows through fBoxRow and --list: ${brOut@Q}"
grep -qxF '	"vm925w|collierjr@vm925w|windows-x86_64|perf"' "${repoDir}/cicd/config.bash" || fBad "config.bash has no vm925w perf row"

fTest df4cq 2026111010012287-fs-property-compare
##	fs-property.bash holds each binding's filesystem dump to the reference's:
##	the fixed rows whole, the drawn cases over the lines both wrote. A failed
##	command fails it, a SHCL_FS_TMPFS that isn't a tmpfs is said, and the
##	cases go under the temp folder, never the tree or /dev/shm.
fsFake(){  ## fsFake NAME ROWS DRAWN -> a binding command that dumps them
	# shellcheck disable=SC2016  ## the binding command's own variables
	printf 'mkdir -p "${SHCL_FUZZ_DUMP}/fs" && printf "%s" > "${SHCL_FUZZ_DUMP}/fs/%s-rows.tsv" && printf "%s" > "${SHCL_FUZZ_DUMP}/fs/%s-drawn.tsv" && echo "${SHCL_FS_DIR}" > "%s/fs-%s.dir"' \
		"$2" "$1" "$3" "$1" "${tmpDir}" "$1"
}
fsRun(){  ## fsRun [VAR=VALUE ...] -- NAME|COMMAND ... -> fsRc, fsOut
	local -a envs=()
	while [[ "$1" != -- ]]; do envs+=("$1"); shift; done; shift
	## A pipeline run sets SHCL_FS_TMPFS for its own fs step; a row gets it only when it names it.
	fsRc=0; fsOut="$(env -u SHCL_FS_TMPFS ${envs[@]+"${envs[@]}"} "${BASH}" "${repoDir}/cicd/utility/fs-property.bash" "$@" 2>&1)" || fsRc=$?
}
fsRun -- "a|$(fsFake a 'r1\nr2\n' 's0\ns1\ns2\n')" "b|$(fsFake b 'r1\nr2\n' 's0\ns1\n')"
[[ "${fsRc}" == 0 && "${fsOut}" == *"PASS df4cf "* && "${fsOut}" == *"PASS df4cg "* && "${fsOut}" == *"b agrees with a on 2 drawn cases"* ]] || fBad "fs-property.bash on 2 dumps that agree: exit ${fsRc}: ${fsOut@Q}"
fsDir="$(cat "${tmpDir}/fs-a.dir" 2> /dev/null || true)"
[[ "${fsDir}" == "${TMPDIR}"/?* && "${fsDir}" != "${repoDir}"/* ]] || fBad "fs-property.bash put the cases in ${fsDir@Q}, not under ${TMPDIR}"
fsRun -- "a|$(fsFake a 'r1\nr2\n' 's0\ns1\ns2\n')" "b|$(fsFake b 'r1\nr2\n' 's0\nsX\n')"
[[ "${fsRc}" == 1 && "${fsOut}" == *"FAIL df4cg "* && "${fsOut}" == *"PASS df4cf "* ]] || fBad "fs-property.bash on a drawn case that differs: exit ${fsRc}: ${fsOut@Q}"
fsRun -- "a|$(fsFake a 'r1\nr2\n' 's0\ns1\n')" "b|$(fsFake b 'r1\nrX\n' 's0\ns1\n')"
[[ "${fsRc}" == 1 && "${fsOut}" == *"FAIL df4cf "* && "${fsOut}" == *"PASS df4cg "* ]] || fBad "fs-property.bash on a fixed row that differs: exit ${fsRc}: ${fsOut@Q}"
fsRun -- "a|$(fsFake a 'r1\n' 's0\n')" "b|false"
[[ "${fsRc}" == 1 && "${fsOut}" == *"b failed, exit 1"* ]] || fBad "fs-property.bash with a binding whose tests fail: exit ${fsRc}: ${fsOut@Q}"
fsRun SHCL_FS_TMPFS="${tmpDir}" -- "a|$(fsFake a 'r1\n' 's0\n')"
[[ "${fsRc}" == 0 && "${fsOut}" == *"names ${tmpDir}, which isn't a tmpfs here"* ]] || fBad "fs-property.bash took a SHCL_FS_TMPFS that isn't a tmpfs without a word: exit ${fsRc}: ${fsOut@Q}"
fsDir="$(cat "${tmpDir}/fs-a.dir" 2> /dev/null || true)"
[[ "${fsDir}" != "${tmpDir}" ]] || fBad "fs-property.bash used a SHCL_FS_TMPFS that isn't a tmpfs"
## No user namespace: a plain folder, a note: line saying why, and a SKIP.
mkdir -p "${tmpDir}/no-userns"
printf '#!/bin/sh\necho "unshare: Operation not permitted" >&2\nexit 1\n' > "${tmpDir}/no-userns/unshare"; chmod +x "${tmpDir}/no-userns/unshare"
# shellcheck disable=SC2031  ## the PATH a subshell above set was its own
fsRun PATH="${tmpDir}/no-userns:${PATH}" -- "a|$(fsFake a 'r1\n' 's0\n')"
[[ "${fsRc}" == 0 && "${fsOut}" == *"note: no tmpfs for the filesystem cases (a user namespace with a tmpfs failed: unshare: Operation not permitted)"* && "${fsOut}" == *"SKIP df4ch "* ]] || fBad "fs-property.bash with no user namespace: exit ${fsRc}: ${fsOut@Q}"
fsDir="$(cat "${tmpDir}/fs-a.dir" 2> /dev/null || true)"
[[ "${fsDir}" == "${TMPDIR}"/?*/plain ]] || fBad "fs-property.bash's plain folder is ${fsDir@Q}, not under ${TMPDIR}"

fTest df4xc 2026111010331517-fs-property-box-routes
##	The routes on the other platforms, with stand-ins for their tools: macOS
##	mounts a RAM disk on the work folder and takes it down, unmount then
##	detach; FreeBSD mounts a tmpfs where it may and says why where it can't;
##	Windows makes the folder in TEMP as spelled and hands it on in Windows form,
##	then removes it.
fsStub(){  ## fsStub DIR NAME BODY -> an executable DIR/NAME running BODY in sh
	mkdir -p "$1"; printf '#!/bin/sh\n%s\n' "$3" > "$1/$2"; chmod +x "$1/$2"
}
fsMock="${tmpDir}/fs-mock"; fsLog="${tmpDir}/fs-mock.log"; fsState="${tmpDir}/fs-mock.on"
fsStub "${fsMock}/mac" uname 'echo Darwin'
fsStub "${fsMock}/mac" stat 'exit 1'
fsStub "${fsMock}/mac" hdiutil "echo \"hdiutil \$*\" >> '${fsLog}'; case \"\$1\" in attach) printf '/dev/disk9          \\t  \\t\\n' ;; esac"
fsStub "${fsMock}/mac" newfs_hfs "echo \"newfs_hfs \$*\" >> '${fsLog}'"
fsStub "${fsMock}/mac" mount "if [ \$# -eq 0 ]; then [ -f '${fsState}' ] && echo \"/dev/disk9 on \$(cat '${fsState}') (\${FS_MOCK_TYPE:-hfs}, local, nodev, nosuid)\"; exit 0; fi
[ -z \"\${FS_MOCK_FAIL:-}\" ] || { echo \"mount: shcl-fs: Operation not permitted\" >&2; exit 1; }
echo \"mount \$*\" >> '${fsLog}'; for a in \"\$@\"; do d=\"\$a\"; done; echo \"\$d\" > '${fsState}'"
fsStub "${fsMock}/mac" umount "echo \"umount \$*\" >> '${fsLog}'; rm -f '${fsState}'"
: > "${fsLog}"
# shellcheck disable=SC2031  ## the PATH a subshell above set was its own
fsRun PATH="${fsMock}/mac:${PATH}" -- "a|$(fsFake a 'r1\n' 's0\n')"
fsDir="$(cat "${tmpDir}/fs-a.dir" 2> /dev/null || true)"
[[ "${fsRc}" == 0 && "${fsOut}" == *"cases on a RAM disk, 256m, at ${fsDir}"* && "${fsDir}" == */fs && "${fsOut}" == *"PASS df4ch "* ]] || fBad "fs-property.bash on macOS: exit ${fsRc}: ${fsOut@Q}"
fsWant="hdiutil attach -nomount ram://524288"$'\n'"newfs_hfs -v shcl-fs /dev/disk9"$'\n'"mount -t hfs /dev/disk9 ${fsDir}"$'\n'"umount ${fsDir}"$'\n'"hdiutil detach /dev/disk9"
[[ "$(cat "${fsLog}")" == "${fsWant}" && ! -e "${fsState}" ]] || fBad "fs-property.bash's RAM disk steps: $(cat "${fsLog}")"
fsStub "${fsMock}/bsd" uname 'echo FreeBSD'
for t in stat mount umount; do cp "${fsMock}/mac/${t}" "${fsMock}/bsd/"; done
: > "${fsLog}"
# shellcheck disable=SC2031  ## the PATH a subshell above set was its own
fsRun PATH="${fsMock}/bsd:${PATH}" FS_MOCK_TYPE=tmpfs -- "a|$(fsFake a 'r1\n' 's0\n')"
fsDir="$(cat "${tmpDir}/fs-a.dir" 2> /dev/null || true)"
[[ "${fsRc}" == 0 && "${fsOut}" == *"cases on a tmpfs, 256m, at ${fsDir}"* && "${fsOut}" == *"PASS df4ch "* ]] || fBad "fs-property.bash on FreeBSD: exit ${fsRc}: ${fsOut@Q}"
[[ "$(cat "${fsLog}")" == "mount -t tmpfs -o size=256m shcl-fs ${fsDir}"$'\n'"umount ${fsDir}" && ! -e "${fsState}" ]] || fBad "fs-property.bash's FreeBSD tmpfs steps: $(cat "${fsLog}")"
# shellcheck disable=SC2031  ## the PATH a subshell above set was its own
fsRun PATH="${fsMock}/bsd:${PATH}" FS_MOCK_FAIL=1 -- "a|$(fsFake a 'r1\n' 's0\n')"
fsDir="$(cat "${tmpDir}/fs-a.dir" 2> /dev/null || true)"
[[ "${fsRc}" == 0 && "${fsOut}" == *"note: no tmpfs for the filesystem cases (mount -t tmpfs failed: mount: shcl-fs: Operation not permitted)"* && "${fsDir}" == */plain && "${fsOut}" == *"SKIP df4ch "* ]] || fBad "fs-property.bash on FreeBSD with no user mounts: exit ${fsRc}: ${fsOut@Q}"
fsStub "${fsMock}/win" uname 'echo MINGW64_NT-10.0-26100'
# shellcheck disable=SC2016  ## the stand-in's own arguments
fsStub "${fsMock}/win" cygpath 'case "$1" in -w) echo "W:$2" ;; *) echo "$2" ;; esac'
mkdir -p "${tmpDir}/win temp"
# shellcheck disable=SC2031  ## the PATH a subshell above set was its own
fsRun PATH="${fsMock}/win:${PATH}" TEMP="${tmpDir}/win temp/" -- "a|$(fsFake a 'r1\n' 's0\n')"
fsDir="$(cat "${tmpDir}/fs-a.dir" 2> /dev/null || true)"
[[ "${fsRc}" == 0 && "${fsOut}" == *"cases on the temp folder, at ${tmpDir}/win temp/shcl-fs."* && "${fsDir}" == "W:${tmpDir}/win temp/shcl-fs."?* && "${fsOut}" == *"SKIP df4ch "* && "${fsOut}" != *note:* ]] || fBad "fs-property.bash on Windows: exit ${fsRc}: ${fsOut@Q}, dir ${fsDir@Q}"
[[ -z "$(ls -A "${tmpDir}/win temp")" ]] || fBad "fs-property.bash left $(ls -A "${tmpDir}/win temp") in TEMP"

fTest dfme4 2026110218511914-box-stale-work-folders
##	A dropped ssh skips the box half's trap, so its work folder stayed on the
##	box. Each box run writes run.pid, and in plain sh removes the box's work
##	folders over 2 days old whose run.pid names no live process. A live one, a
##	new one, one with no run.pid, a link and a folder of another shape stay.
bxTemp="${tmpDir}/box-temp"; bxBase="${bxTemp}/shcl"; bxDead=2147483646
mkdir -p "${bxBase}/20200101-000000_001/ro" "${bxBase}/20200101-000000_002" "${bxBase}/20200101-000000_003" "${bxBase}/20200101-000000_005" "${bxBase}/old-shape" "${tmpDir}/box-elsewhere" "${tmpDir}/box-in"
echo "${bxDead}" > "${bxBase}/20200101-000000_001/run.pid"; : > "${bxBase}/20200101-000000_001/ro/f"; chmod 555 "${bxBase}/20200101-000000_001/ro"
echo "$$" > "${bxBase}/20200101-000000_002/run.pid"
echo none > "${bxBase}/20200101-000000_005/run.pid"
echo "${bxDead}" > "${tmpDir}/box-elsewhere/run.pid"; ln -s "${tmpDir}/box-elsewhere" "${bxBase}/20200101-000000_004"
echo "${bxDead}" > "${bxBase}/old-shape/run.pid"
bxNew="$(date -d '-1 hour' +%Y%m%d-%H%M%S)_001"; mkdir "${bxBase}/${bxNew}"; echo "${bxDead}" > "${bxBase}/${bxNew}/run.pid"
printf 'mkdir o; cat run.pid\n' > "${tmpDir}/box-in/run.sh"
tar -cf "${tmpDir}/box-in.tar" -C "${tmpDir}/box-in" run.sh
bxRc=0; bxPid="$(eval "$(sed -n '/^fBoxScript()/,/^EOF$/p' "${repoDir}/cicd/utility/check-boxes.bash")"$'\n}'
	HOST_TEMP="${bxTemp}" sh -c "$(fBoxScript)" < "${tmpDir}/box-in.tar" | tar -xOf - rc.lst)" || bxRc=$?
bxLeft="$(find "${bxBase}" -mindepth 1 -maxdepth 1 -printf '%f\n' | LC_ALL=C sort | paste -sd' ')"
bxWant="$(printf '%s\n' 20200101-000000_002 20200101-000000_003 20200101-000000_004 "${bxNew}" old-shape | LC_ALL=C sort | paste -sd' ')"
[[ "${bxRc}" == 0 && "${bxPid}" =~ ^[0-9]+$ && "${bxLeft}" == "${bxWant}" && -f "${tmpDir}/box-elsewhere/run.pid" ]] || fBad "the box half's stale sweep: exit ${bxRc}, run.pid ${bxPid@Q}, left ${bxLeft@Q}, wanted ${bxWant@Q}"
chmod -R u+rwX -- "${bxTemp}" 2> /dev/null || true
## A Windows box's work folder is made and swept by fWinMkdir, in PowerShell.
# shellcheck disable=SC2016  ## PowerShell's own text, matched literally
for bxText in '-ChildPath '\''run.pid'\'') -Value $PID' 'AddDays(-2)' 'Get-Process -Id $id' 'ReparsePoint)) { continue }'; do
	sed -n '/^fWinMkdir()/,/^EOF$/p' "${repoDir}/cicd/utility/check-boxes.bash" | grep -qF -- "${bxText}" || fBad "fWinMkdir no longer has ${bxText@Q}"
done
grep -qF -- "-ChildPath 'run.pid') -Value \$PID" "${repoDir}/cicd/utility/box-cases.ps1" || fBad "box-cases.ps1 no longer puts its PID in run.pid"

fTest dfme5 2026110215285705-soaks-are-leak-checks
##	The Rust and Go heap soaks ran inside their suites and Python's was a test
##	step, so --no-leakcheck kept all 3. Each soak in the tree is a fast leak
##	check, and no test step runs it.
mapfile -t skRust < <(sed -n '/#\[test\]/{n;s/^fn \([a-z_0-9]*\).*/\1/p}' "${repoDir}"/source/rust/tests/soak*.rs)
mapfile -t skGo < <(grep -ho '^func Test[A-Za-z0-9_]*Soak[A-Za-z0-9_]*' "${repoDir}"/source/go/*_test.go | sed 's/^func //')
mapfile -t skPy < <(cd "${repoDir}" && ls source/python/tests/soak*.py)
((${#skRust[@]} && ${#skGo[@]} && ${#skPy[@]})) || fBad "found no soak: rust ${skRust[*]}, go ${skGo[*]}, python ${skPy[*]}"
# shellcheck disable=SC2016  ## the inner shell's own variables
skOut="$(cd "${repoDir}" && CPU_CAP=1 bash -c 'set +u; source cicd/config.bash
	for x in "${TEST_CMD[*]}" "${TEST_QUICK_CMD[*]}"; do printf "cmd\t%s\n" "${x}"; done
	for x in "${TEST_EXTRA[@]}"; do printf "extra\t%s\n" "${x}"; done
	for x in "${LEAKCHECK_FAST[@]}"; do printf "fast\t%s\n" "${x}"; done' 2>&1)"
skHas(){ grep -qF -- "$2" <<< "$(grep "^$1"$'\t' <<< "${skOut}" || true)"; }
skNot(){ ! skHas "$@"; }
for t in "${skRust[@]}"; do
	while IFS=$'\t' read -r _ x; do [[ "${x}" == *" --skip ${t}"* ]] || fBad "a Rust suite runs the soak ${t}: ${x}"; done < <(grep '^cmd'$'\t' <<< "${skOut}")
done
if ! skHas fast 'cargo test' || ! skHas fast '--test soak'; then fBad "no fast leak check runs the Rust soak"; fi
for t in "${skGo[@]}"; do
	while IFS=$'\t' read -r _ x; do
		[[ "${x}" == *'go -C source/go test'* && "${x}" != *' -race '* ]] || continue
		[[ "${x}" =~ -skip\ \"[^\"]*${t} ]] || fBad "a Go suite runs the soak ${t}: ${x}"
	done < <(grep '^extra'$'\t' <<< "${skOut}")
	skHas fast "-run ${t}" || fBad "no fast leak check runs the Go soak ${t}"
done
for t in "${skPy[@]}"; do
	skNot extra "${t}" || fBad "a test step runs the soak ${t}"
	skHas fast "${t}" || fBad "no fast leak check runs the soak ${t}"
done

fTest dfpk1 2026112120314617-list-follows-suite-filters
##	--list put every test ID of a suite's files under the suite step, the soaks
##	and filesystem property tests its own skip filter leaves out included. The
##	steps here are config.bash's, plus 2 name filters.
idsIn(){ local pat="$1"; shift; grep -ho "${pat}" "$@" 2> /dev/null | grep -o '"[0-9a-z]\{5\}"' | tr -d '"' | paste -sd' ' || true; }
lfSoakRs="$(idsIn 'test_id("[0-9a-z]*")' "${repoDir}/source/rust/tests/soak.rs")"
lfSoakGo="$(idsIn 'testID(t, "[0-9a-z]*")' "${repoDir}/source/go/soak_test.go")"
lfFsRs="$(idsIn 'test_id("[0-9a-z]*")' "${repoDir}/source/rust/tests/fs_property.rs")"
lfFsGo="$(idsIn 'testID(t, "[0-9a-z]*")' "${repoDir}/source/go/fs_property_test.go")"
# shellcheck disable=SC2016  ## the inner shell's own variables
lfOut="$(cd "${repoDir}" && CPU_CAP=1 bash -c 'set +u; source cicd/config.bash
	printf "Tests\n"
	for x in "${TEST_CMD[*]}" "${TEST_QUICK_CMD[*]}" "${TEST_EXTRA[@]}" "${LEAKCHECK_FAST[@]}"; do printf "\t%s\n" "${x}"; done
	printf "\t%s\n" "cargo test --manifest-path source/rust/Cargo.toml -- heap_holds" "go -C source/go test -count=1 -run=TestSoak"' \
	| python3 cicd/utility/test-ids.py list 2>&1 | awk '/^\t[^\t]/{s=substr($0,2)} /^\t\t/{print s "\t" $1 "\t" $2}' || true)"
lfIds(){ awk -F'\t' -v p="$1" 'index($1, p) {print $2}' <<< "${lfOut}" | paste -sd' ' || true; }
lfCorpus(){ awk -F'\t' -v p="$1" 'index($1, p) && $3 ~ /^project\/conformance\// {n++} END {print n + 0}' <<< "${lfOut}"; }
[[ -n "${lfSoakRs}" && -n "${lfSoakGo}" && -n "${lfFsRs}" && -n "${lfFsGo}" ]] || fBad "found no soak or filesystem property IDs: ${lfSoakRs@Q} ${lfSoakGo@Q} ${lfFsRs@Q} ${lfFsGo@Q}"
[[ "$(lfCorpus 'SHCL_FUZZ_ITERS=200000 cargo test')" -gt 0 ]] || fBad "--list put no corpus case under the Rust suite: ${lfOut@Q}"
for lfStep in 'SHCL_FUZZ_ITERS=200000 cargo test' 'SHCL_FUZZ_ITERS=20000 cargo test' 'test -count=1 -skip "TestTheSaveChecksHold' 'test -race'; do
	lfGot=" $(lfIds "${lfStep}") "
	[[ "${lfGot}" != "  " ]] || fBad "--list put no test under ${lfStep@Q}"
	for t in ${lfSoakRs} ${lfSoakGo} ${lfFsRs} ${lfFsGo}; do
		[[ "${lfGot}" != *" ${t} "* ]] || fBad "--list put ${t} under ${lfStep@Q}, which skips it"
	done
done
[[ "$(lfIds '--test soak')" == "${lfSoakRs}" && "$(lfCorpus '--test soak')" == 0 ]] || fBad "--list under the Rust soak step: $(lfIds '--test soak')"
[[ " $(lfIds '-run TestSoakHeapSettles') " == *" ${lfSoakGo} "* && "$(lfCorpus '-run TestSoakHeapSettles')" == 0 ]] || fBad "--list under the Go soak step: $(lfIds '-run TestSoakHeapSettles')"
[[ "$(lfIds '-- heap_holds')" == "${lfSoakRs}" ]] || fBad "--list under a libtest name filter: $(lfIds '-- heap_holds')"
[[ " $(lfIds '-run=TestSoak') " == *" ${lfSoakGo} "* && "$(lfCorpus '-run=TestSoak')" == 0 ]] || fBad "--list under -run=TestSoak: $(lfIds '-run=TestSoak')"
lfGot=" $(lfIds 'fs-property.bash') "
for t in ${lfFsRs} ${lfFsGo}; do [[ "${lfGot}" == *" ${t} "* ]] || fBad "--list left ${t} out of fs-property.bash's step"; done

fTest dfq00 2026110119584589-box-suite-fail-lines
##	A failed box suite showed only its last 20 lines, so FAIL lines above them
##	were cut off. It shows every FAIL line too, up to 40, and counts the rest.
ftDir="${tmpDir}/fail-tail"; mkdir -p "${ftDir}/b_bx/back/s"
{ for i in $(seq 1 100); do echo "PASS a${i} x"; done
  printf 'FAIL der1c rust x\n--- FAIL: TestA\ntest t ... FAILED\nFAILURE is not one\n'
  for i in $(seq 1 30); do echo "PASS b${i} x"; done; } > "${ftDir}/b_bx/back/s/cli.log"
{ for i in $(seq 1 45); do echo "FAIL c${i} x"; done; for i in $(seq 1 25); do echo "PASS d${i} x"; done; } > "${ftDir}/b_bx/back/s/go.log"
printf 'bx fail cli exit 1, 5 s\nbx fail go exit 1, 5 s\n' > "${ftDir}/suites.all"
# shellcheck disable=SC2329  ## called by the lifted fSuiteRows
ftOut="$(cd "${ftDir}" && eval "$(sed -n '/^fFailTail()/,/^}/p;/^fSuiteRows()/,/^}/p' "${repoDir}/cicd/utility/check-boxes.bash")"
	fBad(){ echo "check-boxes: $1" >&2 ;}; fTestSkip(){ :;}; { fSuiteRows cli; fSuiteRows go; } 2>&1)" || true
ftWant=$'    FAIL der1c rust x\n    --- FAIL: TestA\n    test t ... FAILED\n    ...\n    PASS b11 x'
[[ "${ftOut}" == *"${ftWant}"* && "${ftOut}" == *"    PASS b30 x"* && "${ftOut}" != *FAILURE* && "${ftOut}" != *"PASS b10 "* ]] || fBad "a failed box suite's FAIL lines: ${ftOut@Q}"
[[ "${ftOut}" == *"    FAIL c40 x"$'\n'"    (5 more FAIL lines here, in b_bx/back/s/go.log)"$'\n'"    PASS d6 x"* && "${ftOut}" != *"FAIL c41 "* ]] || fBad "a failed box suite past 40 FAIL lines: ${ftOut@Q}"
fTest dfrfn 2026112314544545-apt-drops-a-slow-mirror
##	The hosted install spent 40 minutes on a first mirror at 110 kB/s, which apt
##	never leaves for being slow. A stub curl gives each host a speed; the list
##	loses its first mirror only when that one is under the floor and the next is
##	faster, and a dead first mirror counts as slow.
amDir="${tmpDir}/apt-mirror"; mkdir -p "${amDir}/bin"
# shellcheck disable=SC2016  ## the stub's own $1
printf '#!/bin/sh\nfor a in "$@"; do u="$a"; done\ncase "$u" in http://slow.x/*) printf 110000.000 ;; http://fast.x/*|http://trickle.x/*) printf 30000000 ;; http://slower.x/*) printf 9000 ;; *) printf 0; exit 28 ;; esac\n' > "${amDir}/bin/curl"
chmod 755 "${amDir}/bin/curl"
fAmRun(){   ## fAmRun FIRST NEXT: the mirror list after apt-mirror.bash ran over FIRST, NEXT and a third
	printf '%s\tpriority:1\n%s\tpriority:2\nhttps://security.x/ubuntu/\tpriority:3\n' "${1}" "${2}" > "${amDir}/list"
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	PATH="${amDir}/bin:${PATH}" APT_CODENAME=noble bash "${repoDir}/cicd/utility/apt-mirror.bash" "${amDir}/list" > "${amDir}/out" 2>&1 || echo "exit $?" >> "${amDir}/out"
	cut -f1 "${amDir}/list" | tr '\n' ' '
}
amList="$(fAmRun http://slow.x/ubuntu/ http://fast.x/ubuntu/)"; amOut="$(cat "${amDir}/out")"
[[ "${amList}" == "http://fast.x/ubuntu/ https://security.x/ubuntu/ " && "${amOut}" == *"at 110 kB/s, under the 2000 kB/s floor"*"so apt uses http://fast.x/ubuntu/ first" ]] \
	|| fBad "apt-mirror.bash kept a slow first mirror ahead of a fast one: ${amList@Q} ${amOut@Q}"
amList="$(fAmRun http://fast.x/ubuntu/ http://slow.x/ubuntu/)"
[[ "${amList}" == "http://fast.x/ubuntu/ http://slow.x/ubuntu/ https://security.x/ubuntu/ " ]] || fBad "apt-mirror.bash changed the list with a fast first mirror: ${amList@Q}"
amList="$(fAmRun http://slow.x/ubuntu/ http://slower.x/ubuntu/)"
[[ "${amList}" == "http://slow.x/ubuntu/ http://slower.x/ubuntu/ https://security.x/ubuntu/ " ]] || fBad "apt-mirror.bash moved to a slower mirror: ${amList@Q}"
amList="$(fAmRun http://dead.x/ubuntu/ http://fast.x/ubuntu/)"
[[ "${amList}" == "http://fast.x/ubuntu/ https://security.x/ubuntu/ " ]] || fBad "apt-mirror.bash kept a first mirror that timed out: ${amList@Q}"
amOut="$(bash "${repoDir}/cicd/utility/apt-mirror.bash" "${amDir}/none" 2>&1)" && [[ "${amOut}" == *"no ${amDir}/none"* ]] || fBad "apt-mirror.bash with no mirror list: ${amOut@Q}"
fTest dg2c2 2026120114180013-apt-fetch-moves-off-a-trickling-mirror
##	On 46744239874 the first mirror passed the probe, then gave apt 74 kB/s for
##	an hour. A stub apt-get stalls the package fetch while trickle.x is first,
##	and fails it on trickle.x/broken. --install takes the first mirror out and fetches
##	once more, installs only after a fetch that finished, and stops with exit 3
##	when the second try goes the same way.
# shellcheck disable=SC2016  ## the stub's own variables
printf '#!/bin/sh\nm="$(head -n 1 "$APT_MIRRORS" | cut -f1)"\necho "$* @ $m" >> "$AM_LOG"\ncase "$*:$m" in *download-only*:http://trickle.x/broken/*) exit 100 ;; *download-only*:http://trickle.x/*) sleep 5 ;; esac\nexit 0\n' > "${amDir}/bin/apt-get"
chmod 755 "${amDir}/bin/apt-get"
fAmInstall(){   ## fAmInstall FIRST NEXT: the mirror list after apt-mirror.bash --install over FIRST, NEXT and a third
	printf '%s\tpriority:1\n%s\tpriority:2\nhttps://security.x/ubuntu/\tpriority:3\n' "${1}" "${2}" > "${amDir}/list"
	: > "${amDir}/apt.log"
	# shellcheck disable=SC2031  ## the gate's own PATH, which no subshell above changed for this one
	PATH="${amDir}/bin:${PATH}" APT_CODENAME=noble APT_MIRRORS="${amDir}/list" AM_LOG="${amDir}/apt.log" APT_FETCH_SECONDS=1 \
		bash "${repoDir}/cicd/utility/apt-mirror.bash" --install pkg-a pkg-b > "${amDir}/out" 2>&1 || echo "exit $?" >> "${amDir}/out"
	cut -f1 "${amDir}/list" | tr '\n' ' '
}
amList="$(fAmInstall http://trickle.x/ubuntu/ http://fast.x/ubuntu/)"; amOut="$(cat "${amDir}/out")"; amLog="$(cat "${amDir}/apt.log")"
[[ "${amList}" == "http://fast.x/ubuntu/ https://security.x/ubuntu/ " && "${amOut}" == *"the package fetch from http://trickle.x/ubuntu/ ran past 1 s, so apt tries http://fast.x/ubuntu/ first"* && "${amOut}" != *exit* \
	&& "${amLog}" == *"install -y -q --download-only pkg-a pkg-b @ http://fast.x/ubuntu/"$'\n'"install -y -q pkg-a pkg-b @ http://fast.x/ubuntu/" ]] \
	|| fBad "apt-mirror.bash --install stayed on a mirror whose fetch ran long: ${amList@Q} ${amOut@Q} ${amLog@Q}"
amList="$(fAmInstall http://trickle.x/broken/ http://fast.x/ubuntu/)"; amOut="$(cat "${amDir}/out")"
[[ "${amList}" == "http://fast.x/ubuntu/ https://security.x/ubuntu/ " && "${amOut}" == *"from http://trickle.x/broken/ failed with exit 100, so apt tries"* && "${amOut}" != *$'\n'"exit "* ]] \
	|| fBad "apt-mirror.bash --install stayed on a mirror whose fetch failed: ${amList@Q} ${amOut@Q}"
amList="$(fAmInstall http://fast.x/ubuntu/ http://slow.x/ubuntu/)"; amOut="$(cat "${amDir}/out")"; amLog="$(cat "${amDir}/apt.log")"
[[ "${amList}" == "http://fast.x/ubuntu/ http://slow.x/ubuntu/ https://security.x/ubuntu/ " && "${amOut}" != *exit* \
	&& "${amLog}" == "update -q @ http://fast.x/ubuntu/"$'\n'"install -y -q --download-only pkg-a pkg-b @ http://fast.x/ubuntu/"$'\n'"install -y -q pkg-a pkg-b @ http://fast.x/ubuntu/" ]] \
	|| fBad "apt-mirror.bash --install with a fetch that finished: ${amList@Q} ${amOut@Q} ${amLog@Q}"
amList="$(fAmInstall http://trickle.x/ubuntu/ http://trickle.x/other/)"; amOut="$(cat "${amDir}/out")"; amLog="$(cat "${amDir}/apt.log")"
[[ "${amOut}" == *"the package fetch from http://trickle.x/other/ ran past 1 s, on the second mirror tried too"*"exit 3" && "${amLog}" != *"install -y -q pkg-a"* ]] \
	|| fBad "apt-mirror.bash --install with 2 mirrors that ran long: ${amOut@Q} ${amLog@Q}"

fTestEnd

if ((nBad)); then
	echo "shell-regress: ${nBad} check(s) failed" >&2
	exit 1
fi
echo "shell-regress: OK: installers, one-liner scope, packaging, comparison worker, and no unguarded greps, failed-test loop bodies or tab escapes in an ERE"

##	History:
##		2026-08-30  Created, pinning the wrapper and installer defects from the
##		            20260829 and 20260830 rounds.
##		2026-09-19  Clears git's local environment at the top.
##		2026-09-19  fHaveFile, and a scan for a list grown only when a tool or file
##		            is here. The lint-report rows cover an unfinished run.
##		2026-09-19  The shellcheck list is compared with the tracked shell files.
##		2026-09-19  check-pins: an empty pip family, and a pip line read blind.
##		2026-09-20  The PowerShell and Python lint lists get the same comparison.
##		2026-10-08  The shell wrappers are retired, and their rows with them. An
##		            install update over an older one drops its scripts/.
##		2026-10-13  check-pins over the cicd/container recipes.
##		2026-10-14  The install one-liners are looked for in project/install.md.
##		2026-10-15  check-docs' loop feeds fail their test when they crash.
##		2026-10-16  A fenced `#` line makes no anchor for check-docs' link checks.
##		2026-10-16  crosscheck's save gate rows have to give the right answer.
##		2026-10-19  Each QUICK_SKIP name matches one step.
##		2026-10-19  Hosted gate runs pass --no-container, and only fCtrWhyNot asks for docker.
##		2026-10-23  check-migrate counts errors past a Schema line naming a missing file.
##		2026-10-24  The pyworker, uninstall, flame-report and check-completions rows fail by name when their file is gone.
##		2026-10-28  The hosted job rows read --merge-gate, and the release and the skipped leak check are held.
##		2026-10-30  A REMOTE_BOXES row's suites-long runs its suites only under --long.
##		2026-10-30  suites=LIST rows, and check-boxes.bash's pattern takes what fBoxRow makes.
##		2026-10-31  A Windows box's suites are win-runners.bash, in check-boxes.bash and --list.
##		2026-10-31  A Windows row's perf runs perf-gate.bash, in check-boxes.bash, fBoxRow and --list.
##		2026-10-31  The PowerShell safe removal guard, for 2026103114555334.
##		2026-11-01  cicd.bash stamps every build before the debug build and hands the stamp to the image; a cut drops the date.
##		2026-11-07  shclpath.ps1 writes only its segment, install.ps1 unpacks through the System32 tar, install.bash under a TMPDIR with .. in its name, anchored tag filters.
##		2026-11-22  A box run sweeps the box's stale work folders, and the soaks are leak checks.
##		2026-11-23  --list follows a suite step's own test filter.
##		2026-11-23  A failed box suite shows its FAIL lines as well as its tail.
