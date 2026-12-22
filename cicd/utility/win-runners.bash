#!/usr/bin/env bash

##	Purpose:
##		Run every binding's conformance runner on whatever host this is invoked
##		on. The pipeline's own test stage is defined in cicd/config.bash and is
##		wired into the engine, which is bash plus Linux tooling all the way down,
##		so none of it runs on windows. That left the file tier - the one part of
##		the library with real per-platform code - covered only where the
##		platform-specific half never executes, and the python binding threw on
##		every windows overwrite for a release without anything noticing. This is
##		the smaller gate that does run there: the runners, the veneer smoke and,
##		on a real windows host, the installers' registry PATH handling.
##	Syntax:
##		win-runners.bash [ROOT]
##		  ROOT   repo root (default: two levels up from this script)
##		CC, CXX and PYTHON override the tools it reaches for. WINRUN_PARTIAL
##		runs the rows a box has the tools for instead of refusing the lot, and
##		takes the registry row through a sandbox rather than this box's own
##		registry; it is for a developer machine, and the hosted job does not
##		set it.
##	Exit: 0 = every runner passed, 1 = at least one did not, 2 = a tool is missing.
##	History: At bottom of script.

##	Copyright (c) 2026 Bubbles
##	Licensed under The MIT License (MIT). Full text at:
##		https://mit-license.org/
##	SPDX-License-Identifier: MIT


set -Eeuo pipefail

meDir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source-path=SCRIPTDIR
source "${meDir}/include/safe-rm.bash"
root="${1:-$(cd -- "${meDir}/../.." && pwd)}"
cd -- "${root}"

cc="${CC:-gcc}"
cxx="${CXX:-g++}"
py="${PYTHON:-}"
if [[ -z "${py}" ]]; then
	if command -v python3 >/dev/null 2>&1; then py=python3; else py=python; fi
fi

## Without the suffix the link succeeds and the run cannot find what it wrote.
exe=""
case "$(uname -s 2>/dev/null || true)" in MINGW*|MSYS*|CYGWIN*) exe=".exe" ;; esac

## A missing compiler otherwise surfaces as an unreadable build error three
## stages later; say which tool and stop. WINRUN_PARTIAL runs what the box does
## have instead, for a developer machine missing one toolchain - the hosted job
## never sets it, and a skipped row is named in the summary either way.
missing=()
for tool in cargo go "${py}" "${cc}" "${cxx}"; do
	command -v "${tool}" >/dev/null 2>&1 || missing+=("${tool}")
done
if ((${#missing[@]} > 0)); then
	echo "win-runners: not found: ${missing[*]}" >&2
	[[ -n "${WINRUN_PARTIAL:-}" ]] || exit 2
	echo "win-runners: WINRUN_PARTIAL set; the rows needing those are skipped" >&2
fi
fHave() {   ## fHave TOOL [TOOL ...] - false if any is in the missing list
	local want have
	for want in "$@"; do
		for have in ${missing[@]+"${missing[@]}"}; do
			[[ "${want}" == "${have}" ]] && return 1
		done
	done
	return 0
}

work=''; fSafeTmpDir work
trap 'fSafeRm "${work}"' EXIT

echo "win-runners: root ${root}"
echo "win-runners: $(uname -s 2>/dev/null || echo unknown), cc=${cc} cxx=${cxx} py=${py}"

failed=()
skipped=()
##	A step that is a test itself, rather than a runner printing its own, takes
##	--id with its test ID and gets a status line in place of the OK line.
fRun() {   ## fRun [--id ID] NAME TOOLS COMMAND [ARG ...]   TOOLS is space-separated
	local id=""
	if [[ "$1" == --id ]]; then id="$2"; shift 2; fi
	local name="$1" tools="$2"; shift 2
	echo
	echo "[ ${name} ]"
	# shellcheck disable=2086  ## the tool list is meant to split
	if ! fHave ${tools}; then
		fStepLine SKIP "${id}" "${name}" SKIPPED; skipped+=("${name}"); return 0
	fi
	if "$@"; then fStepLine PASS "${id}" "${name}" OK
	else fStepLine FAIL "${id}" "${name}" FAILED >&2; failed+=("${name}"); fi
}
fStepLine() {   ## fStepLine STATUS ID NAME WORD
	if [[ -n "$2" ]]; then printf '%-4s %s win-runners %s\n' "$1" "$2" "$3"
	else echo "win-runners: $3: $4"; fi
}

## The C pair build into the temp dir rather than the tree, so a run leaves
## nothing behind for the next one to pick up stale.
fRunC() {
	"${cc}" -std=c11 -O2 -Wall -Wextra -Werror -Isource/c \
		source/c/tests/conformance.c -o "${work}/conformance${exe}" -lm \
		&& "${work}/conformance${exe}" project/conformance
}
## A mingw build finds libstdc++ and its kin by PATH. Git's bash puts its own
## copies first, and a bare windows PATH can reach a link the loader refuses
## before it reaches the compiler's, which kills the run at start with
## 0xC00004BC (b29w, 2026110710374327). So the compiler's own copies go first.
fRunCxx() {
	"${cxx}" -std=c++17 -O2 -Wall -Wextra -Werror -Isource/c \
		source/c/tests/veneer_smoke.cpp -o "${work}/veneer${exe}" -lm -pthread \
		|| return 1
	local bin=""
	if [[ -n "${exe}" ]] && bin="$(command -v "${cxx}")"; then bin="$(dirname -- "${bin}")"; fi
	PATH="${bin:+${bin}:}${PATH}" "${work}/veneer${exe}"
}
## Both oom tests end up at a setjmp recovery point, which unwinds through SEH on
## this host and through nothing much on linux or under wine, so windows is the
## only place the arrival can be judged. It also has to hold at every
## optimization level: the shape that broke it needs both a frame pointer and
## saved xmm registers, which is a decision gcc makes per level, so -O2 alone
## would have missed -O1.
fRunOomSweep() {   ## fRunOomSweep NAME
	local name="$1" opt
	for opt in -O0 -O1 -O2 -O3 -Os; do
		"${cc}" -std=c11 "${opt}" -Wall -Wextra -Werror -Isource/c \
			"source/c/tests/${name}.c" -o "${work}/${name}${exe}" -lm || return 1
		"${work}/${name}${exe}" || { echo "win-runners: ${name}: ${opt}: exit $?" >&2; return 1; }
	done
}
## The allocation bounds move with the allocator, so they belong here rather
## than on linux alone.
fRunMemBounds() {
	"${cc}" -std=c11 -O2 -Wall -Wextra -Werror -Isource/c \
		source/c/tests/mem_bounds.c -o "${work}/mem_bounds${exe}" -lm \
		&& "${work}/mem_bounds${exe}"
}
## The C CLI, built once for the five rows that run it; a compile is several
## seconds, more under mingw. A failed build is remembered, so each of those
## rows fails on it rather than compiling again.
cliBuilt=""
fBuildCcli() {
	if [[ -z "${cliBuilt}" ]]; then
		cliBuilt=1
		"${cc}" -std=c11 -O2 -Wall -Wextra -Werror -Isource/c \
			source/c/cmd/shcl/main.c -o "${work}/shcl-c${exe}" -lm || cliBuilt=0
	fi
	[[ "${cliBuilt}" == 1 ]]
}

## The C CLI's argv: the narrow one arrives in the active code page, best-fit
## mapped, so a name the page cannot encode reached a different file. The two
## names here are the shapes that went wrong: one outside the page, one the
## page maps onto a plain letter.
fRunCcli() {
	fBuildCcli || return 1
	local dir="${work}/argv"
	mkdir -p "${dir}"
	printf 'a: 1\n' > "${dir}/a.shcl"
	printf 'b: 1\n' > "${dir}/ā.shcl"
	printf 'c: 1\n' > "${dir}/café.shcl"
	local got
	got="$("${work}/shcl-c${exe}" get "${dir}/café.shcl" c 2>&1)" || { echo "win-runners: c cli: café.shcl: ${got}" >&2; return 1; }
	[[ "${got}" == "1" ]] || { echo "win-runners: c cli: café.shcl read ${got@Q}" >&2; return 1; }
	"${work}/shcl-c${exe}" set --write --set x=1 "${dir}/ā.shcl" > /dev/null || return 1
	[[ "$(cat "${dir}/a.shcl")" == "a: 1" ]] || { echo "win-runners: c cli: a.shcl was rewritten in place of ā.shcl" >&2; return 1; }
	grep -q '^x: 1$' "${dir}/ā.shcl" || { echo "win-runners: c cli: ā.shcl was not written" >&2; return 1; }
}

## A path past MAX_PATH, which needs the `\\?\` prefix a caller has to add
## itself. The C save prefixed an already-prefixed path again and built
## `\\?\UNC\?\C:\...`, which no create opens; under MAX_PATH the strip that
## follows undid it, so only a long path showed it. Nothing on linux has the
## limit and nothing under wine reaches this code, so the row lives here.
fRunLongPath() {
	fBuildCcli || return 1
	## Two segments of 100, so the whole path is past 260 with room for the
	## temp file's own suffix.
	local deep
	deep="${work}/$(printf 'd%.0s' {1..100})/$(printf 'e%.0s' {1..100})"
	mkdir -p "${deep}" || return 1
	local win
	win="$(cygpath -w "${deep}" 2>/dev/null)" || return 1
	## cygpath gives the prefix back on a path this long; the test is about the
	## prefixed spelling, so put it on either way.
	[[ "${win:0:4}" == "\\\\?\\" ]] || win="\\\\?\\${win}"
	"${work}/shcl-c${exe}" set --write --set a=1 "${win}\\new.shcl" || return 1
	[[ -f "${deep}/new.shcl" ]] || { echo "win-runners: long path: the file was not written" >&2; return 1; }
	grep -q '^a: 1$' "${deep}/new.shcl"
}

## A stdin nothing is attached to reads as an empty document, exit 0, and fmt
## prints it as a save does, which is the format stamp alone. POSIX reports
## that as EOF and every binding already agreed there (cli-regress dbzbg);
## windows answers with an invalid handle or an invalid function instead,
## which each runtime reports its own way, so this is the only place the rule
## can be judged.
fRunClosedStdin() {
	local bad=0
	local clis=()
	fBuildCcli || return 1
	clis+=("c|${work}/shcl-c${exe}")
	## Each CLI drops out on its own rather than taking the row with it, so a box
	## short one toolchain still judges the other three.
	if fHave cargo; then
		cargo build --quiet --manifest-path source/rust/Cargo.toml || return 1
		clis+=("rust|source/rust/target/debug/shcl${exe}")
	fi
	if fHave go; then
		go -C source/go/cmd build -o "${work}/shcl-go${exe}" ./shcl || return 1
		clis+=("go|${work}/shcl-go${exe}")
	fi
	if fHave "${py}"; then clis+=("python|${py} source/python/cmd/shcl/main.py"); fi
	local want=$'## SHCL format 3.0\n'
	local entry name cmd out err rc
	for entry in "${clis[@]}"; do
		name="${entry%%|*}"; cmd="${entry#*|}"
		## Split on purpose: the python entry is an interpreter plus a script.
		## The exit code trails stdout behind an x, which also keeps the newline
		## the stamp must end with.
		out="$(${cmd} fmt - 0<&- 2>"${work}/closedin.err" && echo x0 || echo "x$?")"
		rc="${out##*x}"; out="${out%x*}"
		err=""; IFS= read -r -d '' err <"${work}/closedin.err" || true
		if ((rc != 0)) || [[ "${out}" != "${want}" || -n "${err}" ]]; then
			echo "win-runners: closed stdin: ${name} exited ${rc} with stdout ${out@Q} and stderr ${err@Q}" >&2
			bad=1
		fi
	done
	((bad == 0))
}

## 2026122118380600: a parent can hand down a stdin pipe it set PIPE_NOWAIT on, the Windows form of O_NONBLOCK, and the Python, Rust and C CLIs acted on the part that had arrived at exit 0. Reading it all or exit 8 with nothing done both pass, as in cli-regress dgy20. The rest is written once the CLI has quit or had 2 s to read the first part.
fRunNowaitStdin() {
	fBuildCcli || return 1
	local dir="${work}"
	if command -v cygpath >/dev/null 2>&1; then dir="$(cygpath -m "${work}")"; fi
	local clis=("c=${dir}/shcl-c${exe}" "python=source/python/cmd/shcl/main.py")
	if fHave cargo; then
		cargo build --quiet --manifest-path source/rust/Cargo.toml || return 1
		clis+=("rust=source/rust/target/debug/shcl${exe}")
	fi
	if fHave go; then
		go -C source/go/cmd build -o "${work}/shcl-go${exe}" ./shcl || return 1
		clis+=("go=${dir}/shcl-go${exe}")
	fi
	cat > "${work}/nowait.py" <<'PYEOF'
import os, subprocess, sys
f = sys.argv[1]
old = b"a: 1\nb: 2\n"
if os.name == "nt":
	import ctypes, msvcrt
	k32 = ctypes.WinDLL("kernel32", use_last_error=True)
	def nowait(fd):
		if not k32.SetNamedPipeHandleState(ctypes.c_void_p(msvcrt.get_osfhandle(fd)), ctypes.byref(ctypes.c_ulong(1)), None, None):
			raise ctypes.WinError(ctypes.get_last_error())
else:
	def nowait(fd):
		os.set_blocking(fd, False)
bad = 0
for cli in sys.argv[2:]:
	name, exe = cli.split("=", 1)
	run = [sys.executable, exe] if exe.endswith(".py") else [exe]
	for case, argv, first, rest in (
		("fmt", ["fmt", "-"], b"a: 1\n", b"z: two\n"),
		("fmt-late", ["fmt", "-"], b"", b"a: 1\nz: two\n"),
		("layer", ["fmt", "--layer=-", f], b"c: 1\n", b"z: two\n"),
		("set-doc", ["set", "-", "--set", "c=1"], b"a: 1\n", b"z: two\n"),
		("set-write", ["set", "--write", f], b"int\ta\t5\n", b"int\tb\t6\n"),
		("set-write-late", ["set", "--write", f], b"", b"int\ta\t5\nint\tb\t6\n"),
	):
		with open(f, "wb") as h:
			h.write(old)
		r, w = os.pipe()
		nowait(r)
		if first:
			os.write(w, first)
		p = subprocess.Popen(run + argv, stdin=r, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
		os.close(r)
		try:
			p.wait(timeout=2)
		except subprocess.TimeoutExpired:
			pass
		try:
			os.write(w, rest)
		except OSError:
			pass
		os.close(w)
		try:
			out, err = p.communicate(timeout=60)
		except subprocess.TimeoutExpired:
			p.kill()
			out, err = p.communicate()
		with open(f, "rb") as h:
			got = h.read()
		whole = b"a: 5" in got and b"b: 6" in got if "--write" in argv else b"z: two" in out
		refused = p.returncode == 8 and got == old and not out and err.startswith(b"stdin: ")
		if not (p.returncode == 0 and whole or refused):
			print("win-runners: nowait stdin: %s %s: exit %s, stdout %r, file %r, stderr %r" % (name, case, p.returncode, out[:80], got, err[-200:]), file=sys.stderr)
			bad = 1
sys.exit(bad)
PYEOF
	"${py}" "${work}/nowait.py" "${dir}/nowait.shcl" "${clis[@]}"
}

## The CLI rows the corpus cannot reach - closed streams, a bare CR ending an
## ops line, the message a failed write names. One of them pins a windows-only
## fix, and until now no cli-regress ran here at all. Python's CLI is a script
## with no executable bit on windows, and cli-regress runs each CLI as one
## path, so it goes through a wrapper; msys counts a file opening with #! as
## executable. Its CRLF and locale-encoding fixes were windows fixes too.
fRunCliRegress() {
	local clis=()
	fBuildCcli || return 1
	clis+=("c|${work}/shcl-c${exe}")
	if fHave cargo; then
		cargo build --quiet --manifest-path source/rust/Cargo.toml || return 1
		clis+=("rust|source/rust/target/debug/shcl${exe}")
	fi
	if fHave go; then
		go -C source/go/cmd build -o "${work}/shcl-go${exe}" ./shcl || return 1
		clis+=("go|${work}/shcl-go${exe}")
	fi
	if fHave "${py}"; then
		printf '#!/usr/bin/env bash\nexec %q %q "$@"\n' "${py}" "${root}/source/python/cmd/shcl/main.py" > "${work}/shcl-py"
		chmod +x "${work}/shcl-py"
		clis+=("python|${work}/shcl-py")
	fi
	bash cicd/utility/cli-regress.bash "${clis[@]}"
}

## Its own row rather than an fRun one, because a host that cannot give us a
## sandbox is a skip and not a failure - no feature installed, or somebody's own
## sandbox already up. Exit 2 from the wrapper is that case; 0 and 1 are a result.
fRunWinpathSandbox() {
	local status=0
	echo
	echo "[ windows path (sandbox) ]"
	powershell -NoProfile -ExecutionPolicy Bypass -File cicd/utility/winpath-sandbox.ps1 || status=$?
	case "${status}" in
		0) echo "win-runners: windows path (sandbox): OK" ;;
		2) echo "win-runners: windows path (sandbox): SKIPPED"; skipped+=("windows path (sandbox)") ;;
		*) echo "win-runners: windows path (sandbox): FAILED" >&2; failed+=("windows path (sandbox)") ;;
	esac
}

## install.ps1's uninstall skipped a file it could not delete in silence, then
## blamed the dir it kept on files it never installed. A running shcl.exe is
## what holds one; a handle opened with no sharing stops a delete the same way
## and needs no process to manage. Under 5.1, where the one-liner runs.
fRunUninstallLock() {
	local dir="${work}/lockdest" ps="${work}/lock.ps1" win out
	mkdir -p "${dir}/code"
	printf 'x\n' > "${dir}/shcl.exe"; printf 'x\n' > "${dir}/code/lib.rs"
	win="$(cygpath -w "${dir}")" || return 1
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Remove-ShclFile/,/^\t}/p' install.ps1
		echo "\$exe = Join-Path -Path '${win}' -ChildPath 'shcl.exe'"
		echo '$held = [System.IO.File]::Open($exe, "Open", "Read", "None")'
		echo "try { \$r = Remove-ShclFile -Dest '${win}' } finally { \$held.Dispose() }"
		echo 'Write-Output ("stuck=[{0}] foreign={1}" -f ($r.Stuck -join ","), $r.Foreign)'
	} > "${ps}"
	out="$(powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "${ps}")" 2>&1)" \
		|| { echo "win-runners: uninstall lock: ${out}" >&2; return 1; }
	[[ "${out}" == *"stuck=[${win}\\shcl.exe] foreign=False"* ]] \
		|| { echo "win-runners: uninstall lock: ${out@Q}" >&2; return 1; }
	[[ ! -e "${dir}/code" ]] || { echo "win-runners: uninstall lock: the emptied code dir was left" >&2; return 1; }
}

## 2026103114555334: install.ps1's Remove-SafeTree, the include's twin, under
## 5.1, where the one-liner runs. A junction inside is removed and its target
## kept, a read-only file goes, and a path through a junction is refused.
fRunSafeRm51() {
	local top="${work}/saferm" ps="${work}/saferm.ps1" win out
	mkdir -p "${top}/par/w/d" "${top}/out/sub"
	printf 'keep\n' > "${top}/out/keep"; printf 'x\n' > "${top}/par/w/d/locked"
	win="$(cygpath -w "${top}")" || return 1
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Remove-SafeTree/,/^\t}/p' install.ps1
		echo "\$top = '${win}'"
		echo '$par = Join-Path -Path $top -ChildPath "par"'
		echo '$out = Join-Path -Path $top -ChildPath "out"'
		echo 'cmd /c mklink /J "$par\w\j" "$out" | Out-Null'
		echo 'cmd /c mklink /J "$par\jt" "$out" | Out-Null'
		echo 'Set-ItemProperty -LiteralPath "$par\w\d\locked" -Name IsReadOnly -Value $true'
		echo '$e = $null'
		echo 'Remove-SafeTree -Parent $par -Path "$par\jt\sub" -ErrorAction SilentlyContinue -ErrorVariable e'
		echo 'if (-not $e) { Write-Output "took a path through a junction" }'
		echo 'Remove-SafeTree -Parent $par -Path "$par\w" -ErrorAction Continue'
		echo 'if (Test-Path -LiteralPath "$par\w") { Write-Output "left the folder" }'
		echo 'if (-not (Test-Path -LiteralPath "$out\keep") -or -not (Test-Path -LiteralPath "$out\sub")) { Write-Output "went into the junction" }'
		echo 'Write-Output "done"'
	} > "${ps}"
	out="$(powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "${ps}")" 2>&1)" \
		|| { echo "win-runners: safe remove 5.1: ${out}" >&2; return 1; }
	[[ "${out//$'\r'/}" == "done" ]] || { echo "win-runners: safe remove 5.1: ${out@Q}" >&2; return 1; }
}

## 2026110613470317: install.ps1 ran whatever `tar` came first on PATH, and a
## GNU tar from Git for Windows, MSYS2 or Cygwin reads C:\... as a remote host.
## A tar ahead of System32 here only records that it ran. Under 5.1, where the
## one-liner runs.
fRunTarPath() {
	local top="${work}/tarpath" ps="${work}/tarpath.ps1" win out
	mkdir -p "${top}/x/source" "${top}/out" "${top}/path"
	printf 'x\n' > "${top}/x/source/lib.rs"
	(cd "${top}/x" && tar -czf ../payload.tgz source) || return 1
	win="$(cygpath -w "${top}")" || return 1
	printf '@echo off\r\n>>"%s\\calls" echo path\r\nexit /b 1\r\n' "${win}" > "${top}/path/tar.cmd"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo 'Set-StrictMode -Version Latest'
		echo '$ErrorActionPreference = "Stop"'
		sed -n '/^\tfunction Get-ShclTar/,/^\t}/p;/^\tfunction Expand-ShclPayload/,/^\t}/p' install.ps1
		echo "\$env:PATH = '${win}\\path;' + \$env:PATH"
		echo "Expand-ShclPayload -Archive '${win}\\payload.tgz' -Dest '${win}\\out'"
		echo 'Write-Output "exit=$LASTEXITCODE"'
	} > "${ps}"
	out="$(powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "${ps}")" 2>&1)" \
		|| { echo "win-runners: tar path: ${out}" >&2; return 1; }
	[[ "${out//$'\r'/}" == "exit=0" && -f "${top}/out/source/lib.rs" && ! -e "${top}/calls" ]] \
		|| { echo "win-runners: tar path: ${out@Q}, calls: $(cat "${top}/calls" 2>/dev/null)" >&2; return 1; }
}

## 20260924 item 7: Windows PowerShell 5.1 puts a BOM in front of text it pipes
## to a program when $OutputEncoding has one, as it does on a UTF-8 console,
## and `set` then read the first op as unknown. Piped the way a user types it.
fRunOpsBom51() {
	local f="${work}/bom51.shcl" ps="${work}/bom51.ps1" out
	cargo build --quiet --manifest-path source/rust/Cargo.toml || return 1
	printf 'a: 1\n' > "${f}"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo '$OutputEncoding = [System.Text.Encoding]::UTF8'
		echo "\"int\`tk\`t5\" | & '$(cygpath -w source/rust/target/debug/shcl.exe)' set --write '$(cygpath -w "${f}")'"
		echo 'exit $LASTEXITCODE'
	} > "${ps}"
	out="$(powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "${ps}")" 2>&1)" \
		|| { echo "win-runners: ops bom 5.1: ${out}" >&2; fOpsBytes51; return 1; }
	grep -q '^k: 5' "${f}" || { echo "win-runners: ops bom 5.1: the op did not apply: $(cat "${f}")" >&2; return 1; }
}
## What 5.1 sent, byte by byte, for a failure to name.
fOpsBytes51() {
	local ps="${work}/bom51od.ps1"
	#  shellcheck disable=2016  ## PowerShell's own $variables, quoted so bash leaves them alone.
	{
		echo '$OutputEncoding = [System.Text.Encoding]::UTF8'
		echo "\"int\`tk\`t5\" | & '$(cygpath -w "$(command -v od)")' -A x -t x1 | Select-Object -First 2"
	} > "${ps}"
	powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "${ps}")" >&2 2>&1 || true
}

## 20260924d idea 4 and item 5: the dogfood runner stopped at once under
## Windows PowerShell 5.1, and on Windows put its fixed name where no install
## puts shcl and no PATH looks. A scratch profile under both shells: the build
## comes in, runs, and the fixed name is install.ps1's user folder.
fRunDogfood() {
	local sh prof app src out
	cargo build --quiet --manifest-path source/rust/Cargo.toml || return 1
	for sh in powershell pwsh; do
		command -v "${sh}" >/dev/null 2>&1 || continue
		prof="${work}/df-${sh}/profile"; app="${work}/df-${sh}/app"
		src="${prof}/Dropbox/0-0/common/exec/util/mswin/cli/by-self/win64"
		mkdir -p "${src}" "${app}"
		cp source/rust/target/debug/shcl.exe "${src}/shcl.exe"
		out="$(USERPROFILE="$(cygpath -w "${prof}")" LOCALAPPDATA="$(cygpath -w "${app}")" \
			"${sh}" -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w utility/dogfood_shcl.ps1)" --version 2>&1)" \
			|| { echo "win-runners: dogfood (${sh}): ${out}" >&2; return 1; }
		[[ "${out}" == *"shcl v"* ]] || { echo "win-runners: dogfood (${sh}) did not run the build: ${out@Q}" >&2; return 1; }
		[[ -e "${app}/Programs/Shcl/shcl.exe" ]] || { echo "win-runners: dogfood (${sh}) left no fixed name in Programs\\Shcl" >&2; return 1; }
	done
}

## Code review 20261003 items 5 and 8: started by -File, the dogfood runner
## saw a `-`-led argument with a colon in two pieces, and under 5.1 it lost an
## embedded quote and an empty argument. Both shells run it, and the .cmd
## launcher runs it under whichever shell it finds. Path conversion is off, so
## every call gets the same bytes. 2026100408550401: called from a session, it
## passed an unquoted `-x:y` on as `y`.
fRunPsArgs() {
	local sh prof app src f out want sess
	cargo build --quiet --manifest-path source/rust/Cargo.toml || return 1
	sess="${work}/pscolon.ps1"
	cat > "${sess}" <<'PSEOF'
$f = $args[0]; $dogfood = $args[1]
$o = & $dogfood --no-update get --default -x:y $f nope
if ("$o" -cne '-x:y') { "dogfood_shcl.ps1 joined: [$o]" }
'done'
PSEOF
	f="${work}/psargs.shcl"; printf 'site: a\nurl: b\n' > "${f}"
	f="$(cygpath -w "${f}")"
	local -x MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*'
	want="$(source/rust/target/debug/shcl.exe children "${f}" --set=url=http://x)"
	[[ "${want}" == $'site\nurl' ]] || { echo "win-runners: psargs: the binary gave ${want@Q}" >&2; return 1; }
	for sh in powershell pwsh; do
		command -v "${sh}" >/dev/null 2>&1 || continue
		prof="${work}/pa-${sh}/profile"; app="${work}/pa-${sh}/app"
		src="${prof}/Dropbox/0-0/common/exec/util/mswin/cli/by-self/win64"
		mkdir -p "${src}" "${app}"
		cp source/rust/target/debug/shcl.exe "${src}/shcl.exe"
		prof="$(cygpath -w "${prof}")"; app="$(cygpath -w "${app}")"
		out="$(USERPROFILE="${prof}" LOCALAPPDATA="${app}" "${sh}" -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w utility/dogfood_shcl.ps1)" children "${f}" --set=url=http://x 2>/dev/null)" || true
		[[ "${out//$'\r'/}" == "${want}" ]] || { echo "win-runners: psargs (${sh}): dogfood_shcl.ps1 gave ${out@Q}" >&2; return 1; }
		out="$(USERPROFILE="${prof}" LOCALAPPDATA="${app}" "${sh}" -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w utility/dogfood_shcl.ps1)" --no-update get '--default=zip="02134"' "${f}" nope 2>&1)" || true
		[[ "${out//$'\r'/}" == 'zip="02134"' ]] || { echo "win-runners: psargs (${sh}): dogfood_shcl.ps1 lost a quote: ${out@Q}" >&2; return 1; }
		out="$(USERPROFILE="${prof}" LOCALAPPDATA="${app}" "${sh}" -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w utility/dogfood_shcl.ps1)" --no-update get --default '' "${f}" nope 2>&1)" || true
		[[ -z "${out//$'\r'/}" ]] || { echo "win-runners: psargs (${sh}): dogfood_shcl.ps1 lost an empty argument: ${out@Q}" >&2; return 1; }
		out="$(USERPROFILE="${prof}" LOCALAPPDATA="${app}" "${sh}" -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "${sess}")" "${f}" "$(cygpath -w utility/dogfood_shcl.ps1)" 2>&1)" || true
		[[ "${out//$'\r'/}" == 'done' ]] || { echo "win-runners: psargs (${sh}): from a session: ${out@Q}" >&2; return 1; }
	done
	[[ -n "${prof:-}" ]] || return 0
	out="$(USERPROFILE="${prof}" LOCALAPPDATA="${app}" cmd /c "$(cygpath -w utility/dogfood_shcl.cmd)" --no-update children "${f}" --set=url=http://x 2>/dev/null)" || true
	[[ "${out//$'\r'/}" == "${want}" ]] || { echo "win-runners: psargs: dogfood_shcl.cmd gave ${out@Q}" >&2; return 1; }
}

## 20260924d idea 2's twin: install.ps1 -Uninstall said "removed" with nothing
## installed. A scratch LOCALAPPDATA, under 5.1, where the one-liner runs.
fRunUninstallNothing() {
	local app="${work}/un-app" out
	mkdir -p "${app}"
	out="$(LOCALAPPDATA="$(cygpath -w "${app}")" powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w install.ps1)" -Uninstall -Target user -Yes 2>&1)" \
		|| { echo "win-runners: uninstall nothing: ${out}" >&2; return 1; }
	[[ "${out}" == *"nothing to remove"* && "${out}" != *"removed"* ]] || { echo "win-runners: uninstall nothing: ${out@Q}" >&2; return 1; }
}

## Fuzz iterations stay at the in-test default: the long soak is the Linux gate's
## job, and nothing about it is platform-dependent.
##	A windows device name is not something a save may replace, and until
##	2026-09-20 every binding refused one only because a later step happened to
##	fail: the C CLI did not return at all on CON, and the other three printed
##	whatever the OS said about the publish. The names are reserved whether or
##	not a device sits behind them, so COM1 belongs in the list on a box with no
##	serial port. Run under a timeout, since the defect this watches for is a
##	read that waits on the console - a gate that hangs reports nothing.
fCheckDevices() {   ## fCheckDevices CLI [ARG ...]
	local d out rc
	for d in CON NUL COM1; do
		rc=0
		out="$(timeout 20 "$@" set --write --set a=1 "${d}" 2>&1 </dev/null)" || rc=$?
		((rc == 8)) || { echo "win-runners: devices: ${d} exited ${rc}, wanted 8: ${out@Q}" >&2; return 1; }
		[[ "${out}" == *"not a regular file"* ]] \
			|| { echo "win-runners: devices: ${d} said ${out@Q}" >&2; return 1; }
	done
	##	An ordinary create still works, or the test above would pass on a CLI
	##	that refuses everything.
	rm -f "${work}/dev-ok.shcl"
	rc=0
	timeout 20 "$@" set --write --set a=1 "${work}/dev-ok.shcl" >/dev/null 2>&1 </dev/null || rc=$?
	((rc == 0)) || { echo "win-runners: devices: an ordinary create exited ${rc}" >&2; return 1; }
	grep -q '^a: 1$' "${work}/dev-ok.shcl"
}

fDevicesC() {
	fBuildCcli || return 1
	fCheckDevices "${work}/shcl-c${exe}"
}

fDevicesRust() {
	cargo build --quiet --manifest-path source/rust/Cargo.toml || return 1
	fCheckDevices "source/rust/target/debug/shcl${exe}"
}

fDevicesGo() {
	( cd source/go/cmd && go build -o "${work}/shcl-dev-go${exe}" ./shcl ) || return 1
	fCheckDevices "${work}/shcl-dev-go${exe}"
}

fDevicesPython() {
	fCheckDevices "${py}" source/python/cmd/shcl/main.py
}

fRun "rust"        "cargo"          cargo test --manifest-path source/rust/Cargo.toml
fRun "go library"  "go"             go -C source/go test -count=1
fRun "go cli"      "go"             go -C source/go/cmd test -count=1 ./...
fRun "python"      "${py}"          "${py}" -X dev -W error::ResourceWarning source/python/tests/conformance.py
fRun "python soak" "${py}"          "${py}" -X dev -W error::ResourceWarning source/python/tests/soak.py
fRun "c"           "${cc}"          fRunC
fRun --id dfwd8 "c++ veneer"  "${cxx}"         fRunCxx
fRun "c oom hook"  "${cc}"          fRunOomSweep oom_hook
fRun "c oom recover" "${cc}"        fRunOomSweep oom_recover
fRun "c mem bounds" "${cc}"         fRunMemBounds
fRun --id dc3b1 "c cli argv"  "${cc}"          fRunCcli
fRun --id dc477 "closed stdin" "${cc}"         fRunClosedStdin
fRun --id dgypm "nowait stdin" "${cc} ${py}"   fRunNowaitStdin
fRun --id dcvk4 "c long path" "${cc}"          fRunLongPath
fRun "cli regress"  "${cc}"         fRunCliRegress
fRun --id dcwwc "devices c"   "${cc}"          fDevicesC
fRun --id dcwwd "devices rust" "cargo"         fDevicesRust
fRun --id dcwwe "devices go"  "go"             fDevicesGo
fRun --id dcwwf "devices python" "${py}"       fDevicesPython
## The installers' PATH handling needs a real registry, which only exists here.
## It overwrites the machine PATH for the length of the run - fine on a throwaway
## runner, not on a workstation, so a developer box gets the same test inside a
## sandbox, whose registry is thrown away with it. A test box runs it as the
## runner does, as an administrator, and gets both values back after
## (2026103016433943).
case "$(uname -s 2>/dev/null || true)" in
	MINGW*|MSYS*|CYGWIN*)
		fRun --id dcz85 "uninstall lock" "" fRunUninstallLock
		fRun --id dd71z "dogfood runner" "cargo" fRunDogfood
		fRun --id ddg6q "ps args" "cargo" fRunPsArgs
		fRun --id dd720 "uninstall nothing" "" fRunUninstallNothing
		fRun --id depma "safe remove 5.1" "" fRunSafeRm51
		fRun --id df0ap "tar path" "" fRunTarPath
		fRun --id dd71s "ops bom 5.1" "cargo" fRunOpsBom51
		if [[ -n "${WINRUN_PARTIAL:-}" ]]; then fRunWinpathSandbox
		else fRun "windows path" "" powershell -NoProfile -ExecutionPolicy Bypass -File cicd/utility/winpath-regress.ps1
		fi
		;;
esac

echo
((${#skipped[@]} == 0)) || echo "win-runners: SKIPPED: ${skipped[*]}"
if ((${#failed[@]} == 0)); then
	echo "win-runners: OK"
else
	echo "win-runners: FAILED: ${failed[*]}" >&2
	exit 1
fi


##	Script history:
##		- 20260920: A device-name row per binding: CON, NUL and COM1 refuse at
##		            exit 8 saying so, and an ordinary create still works.
##		- 20260821: Created. Nothing in the pipeline ran any binding on windows,
##		  where the file tier's publish step is a different code path in all four.
##		- 20260901: The installers' PATH handling joins, windows hosts only - it
##		  needs a real registry.
##		- 20260903: The allocation-failure recovery joins, and the oom hook it
##		  sits beside now sweeps the same five optimization levels. Their unwind
##		  is a real SEH unwind only here.
##		- 20260903: WINRUN_PARTIAL runs what a developer box has rather than
##		  refusing the lot over one absent toolchain. Skipped rows are named.
##		- 20260903: The registry row runs on a developer box too, inside a
##		  sandbox, instead of being skipped there.
##		- 20261008: The shcl.ps1 rows went with the retired wrapper.
##		- 20261031: Runs on the b29w test box too, through check-boxes.bash.
##		- 20261031: The guard under 5.1, for 2026103114555334.
##		- 20261107: install.ps1 unpacks through the System32 tar, with a tar ahead of it on PATH (2026110613470317).
##		- 20261221: A stdin pipe set PIPE_NOWAIT, through each CLI (2026122118380600).
##		- 20261123: The veneer smoke runs with its compiler's folder first on PATH (2026110710374327).
