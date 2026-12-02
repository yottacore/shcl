#!/usr/bin/env bash

##	Purpose:
##		The hosted Ubuntu runners send apt to a mirror list, with the cloud's own
##		mirror first and archive.ubuntu.com behind it. apt moves down that list
##		only when a fetch fails, never when it's slow, and on some runs the
##		first mirror gave 110 kB/s, so the tool install took 40 minutes where
##		it usually takes 2 (2026112314544545). This times a ranged fetch from
##		the first mirror, and when that's under the floor and the next one is
##		faster, takes the first out of the list. It prints what it measured
##		either way, so a slow install's log says which mirror it used.
##		A mirror can pass the probe and still trickle once apt fetches from it:
##		on 46744239874 the first one probed at 3860 kB/s, then gave apt 74 kB/s
##		for an hour (2026120114180013). So --install also runs apt-get update
##		and the package fetch, each under a time limit, and when either runs
##		past it or fails, takes the first mirror out and fetches once more
##		before it installs.
##	Syntax:
##		apt-mirror.bash [MIRRORS]
##		apt-mirror.bash --install PACKAGE...
##		  MIRRORS  apt's mirror list (default APT_MIRRORS, or else /etc/apt/apt-mirrors.txt)
##		APT_MIN_BPS is the floor in bytes a second (default 2000000), and
##		APT_PROBE_SECONDS how long each probe may take (default 15).
##		APT_FETCH_SECONDS is how long apt-get update, and then the package
##		fetch, may each take in --install (default 600).
##		APT_CODENAME overrides the release named in /etc/os-release.
##	Exit: 0 = the list was left as it was, or the slow mirror was taken out,
##	          and with --install the packages are in;
##	      2 = usage, or the list has to change and can't be written;
##	      3 = with --install, the fetch failed or ran long on both tries;
##	      or apt-get's own exit code from the install after the fetch.
##	History: At bottom of script.

##	Copyright (c) 2026 Bubbles
##	Licensed under The MIT License (MIT). Full text at:
##		https://mit-license.org/
##	SPDX-License-Identifier: MIT


set -Eeuo pipefail

usage="usage: apt-mirror.bash [MIRRORS] | --install PACKAGE..."
install=0; pkgs=()
if [[ "${1:-}" == --install ]]; then
	install=1; shift; pkgs=("$@")
	((${#pkgs[@]})) || { echo "${usage}" >&2; exit 2 ;}
	mirrors="${APT_MIRRORS:-/etc/apt/apt-mirrors.txt}"
else
	(($# <= 1)) || { echo "${usage}" >&2; exit 2 ;}
	mirrors="${1:-${APT_MIRRORS:-/etc/apt/apt-mirrors.txt}}"
fi
minBps="${APT_MIN_BPS:-2000000}"
probeSecs="${APT_PROBE_SECONDS:-15}"
fetchSecs="${APT_FETCH_SECONDS:-600}"
fSay(){ echo "apt-mirror: $*" ;}
[[ "${minBps}" =~ ^[0-9]+$ && "${probeSecs}" =~ ^[0-9]+$ && "${fetchSecs}" =~ ^[1-9][0-9]*$ ]] \
	|| { echo "apt-mirror: APT_MIN_BPS, APT_PROBE_SECONDS and APT_FETCH_SECONDS take whole numbers" >&2; exit 2 ;}

## fUrls: the mirror list's URLs, in order, into urls.
fUrls(){
	local url
	urls=()
	[[ -f "${mirrors}" ]] || return 0
	while read -r url _; do
		[[ -z "${url}" || "${url}" == \#* ]] && continue
		urls+=("${url}")
	done < "${mirrors}"
}

## fDrop URL: takes URL out of the mirror list.
fDrop(){
	local kept
	[[ -w "${mirrors}" ]] || { echo "apt-mirror: ${1} is slow, and ${mirrors} can't be written to take it out" >&2; exit 2 ;}
	kept="$(URL="${1}" awk '$1 != ENVIRON["URL"]' "${mirrors}")"
	printf '%s\n' "${kept}" > "${mirrors}"
}

## fProbe URL: bytes a second for the first 4 MiB of the release's Contents
## file, which every Ubuntu mirror carries and which takes ranges. A fetch that
## fails or times out still reports what it got, so a dead mirror reads as 0.
fProbe(){
	local bps
	bps="$(curl -sS -o /dev/null -r 0-4194303 --max-time "${probeSecs}" -w '%{speed_download}' "${1%/}/dists/${codename}/Contents-${arch}.gz" 2>/dev/null || true)"
	bps="${bps%%.*}"
	[[ "${bps}" =~ ^[0-9]+$ ]] || bps=0
	echo "${bps}"
}

## fCheck: the probe, which takes a slow first mirror out of the list.
fCheck(){
	local codename arch first next firstBps nextBps
	[[ -f "${mirrors}" ]] || { fSay "no ${mirrors}, so apt's sources are left as they are"; return 0 ;}
	codename="${APT_CODENAME:-}"
	if [[ -z "${codename}" && -r /etc/os-release ]]; then
		codename="$(sed -n 's/^VERSION_CODENAME=//p' /etc/os-release | tr -d '"' | head -n 1)"
	fi
	[[ -n "${codename}" ]] || { fSay "no release codename to probe with, so ${mirrors} is left as it is"; return 0 ;}
	arch="$(dpkg --print-architecture 2>/dev/null || true)"; arch="${arch:-amd64}"
	fUrls
	((${#urls[@]} >= 2)) || { fSay "${mirrors} lists ${#urls[@]} mirror(s), so there is none to move to"; return 0 ;}
	first="${urls[0]}"; next="${urls[1]}"
	firstBps="$(fProbe "${first}")"
	if ((firstBps >= minBps)); then
		fSay "${first} at $((firstBps / 1000)) kB/s, so apt keeps it first"
		return 0
	fi
	nextBps="$(fProbe "${next}")"
	if ((nextBps <= firstBps)); then
		fSay "${first} at $((firstBps / 1000)) kB/s, under the $((minBps / 1000)) kB/s floor, and ${next} no faster at $((nextBps / 1000)) kB/s, so apt keeps the list as it is"
		return 0
	fi
	fDrop "${first}"
	fSay "${first} at $((firstBps / 1000)) kB/s, under the $((minBps / 1000)) kB/s floor, and ${next} at $((nextBps / 1000)) kB/s, so apt uses ${next} first"
}

## fFetch: apt-get update, then the package fetch, each under the time limit.
## Sets fetchWhat to the one that failed or ran long. timeout ends apt's own
## fetch processes too, and what was fetched stays in apt's cache for the
## next try.
fFetch(){
	local rc=0
	fetchWhat="apt-get update"
	timeout --kill-after=30 "${fetchSecs}" apt-get update -q || return $?
	fetchWhat="the package fetch"
	timeout --kill-after=30 "${fetchSecs}" apt-get install -y -q --download-only "${pkgs[@]}" || rc=$?
	return "${rc}"
}

fCheck
((install)) || exit 0
fetchWhat=""
for try in 1 2; do
	rc=0; fUrls
	fFetch || rc=$?
	((rc)) || break
	if ((rc == 124 || rc == 137)); then why="ran past ${fetchSecs} s"; else why="failed with exit ${rc}"; fi
	src="${urls[0]:-}"; src="${src:-the sources apt has}"
	if ((try == 2)); then echo "apt-mirror: ${fetchWhat} from ${src} ${why}, on the second mirror tried too" >&2; exit 3; fi
	if ((${#urls[@]} < 2)); then echo "apt-mirror: ${fetchWhat} from ${src} ${why}, and there is no other mirror to try" >&2; exit 3; fi
	fDrop "${urls[0]}"
	fSay "${fetchWhat} from ${urls[0]} ${why}, so apt tries ${urls[1]} first"
done
apt-get install -y -q "${pkgs[@]}"


##	History:
##		- 2026-11-24 JC: Created, for 2026112314544545.
##		- 2026-12-01 JC: --install, which fetches under a time limit and moves to the next mirror when the fetch runs long or fails (2026120114180013).
