#!/bin/bash
#
# FastAPI against BlackSheep, each served by uvicorn + uvloop and by the uWSGI asgi engine +
# uvloop: one worker pinned to one CPU, the client straight to the server (no nginx).
#
#   t/asgi/bench/frameworks.sh [seconds per case] [rounds]     (default: 6 s, 2 rounds)
#
# fastapi_app.py and blacksheep_app.py serve the same routes; the FastAPI application uses
# no Pydantic (see starlette_app.py). The cases are bench.sh's (CASES to choose, default
# below); bench.sh's environment applies (OUT, PIN, ACCESS_LOG...).
#
# After bench.sh's own summary (uvicorn against the engine, per application), the summary of
# this benchmark: per server, FastAPI against BlackSheep, in requests or messages per second
# and in the worker's CPU time per request.

set -u
cd "$(dirname "$0")"
export APPS="fastapi blacksheep" SERVERS="uvicorn engine" VIA=direct
export CASES=${CASES:-get post stream ws ws1 ws16k asset bundle spa}
# uvloop or nothing: "auto" would fall back to asyncio without a word
export UWSGI_ARGS="--asgi-loop uvloop ${UWSGI_ARGS:-}"
keep=${OUT:-}
export OUT=${OUT:-$(mktemp)}

./bench.sh "${1:-6}" "${2:-2}" || exit

echo
echo "FastAPI against BlackSheep: mean per case, rate (requests or messages per second) and worker CPU (us per request)"
awk -F'\t' -v cases="$CASES" '
	{
		k = $3 SUBSEP $2 SUBSEP $4
		rate[k] += $5; cpu[k] += $8; n[k]++
		if ($11 != "-") flag[k] = "!"
	}
	function r(c, a, s) { k = c SUBSEP a SUBSEP s; return n[k] ? rate[k] / n[k] : 0 }
	function u(c, a, s) { k = c SUBSEP a SUBSEP s; return n[k] ? cpu[k] / n[k] : 0 }
	function f(c, a, s) { k = c SUBSEP a SUBSEP s; return (k in flag) ? flag[k] : " " }
	function x(a, b) { return b ? sprintf("%5.2fx", a / b) : "     -" }
	END {
		printf "%-8s | %-34s | %-34s | %s\n", "", "uvicorn + uvloop", "engine + uvloop", "engine / uvicorn"
		printf "%-8s | %10s %10s %7s %4s | %10s %10s %7s %4s | %7s %7s\n", "case",
			"FastAPI", "BlackSheep", "BS/FA", "", "FastAPI", "BlackSheep", "BS/FA", "", "FastAPI", "BSheep"
		m = split(cases, cs, " ")
		for (i = 1; i <= m; i++) {
			c = cs[i]
			fu = r(c, "fastapi", "uvicorn"); bu = r(c, "blacksheep", "uvicorn")
			fe = r(c, "fastapi", "engine"); be = r(c, "blacksheep", "engine")
			if (!fu && !bu && !fe && !be) continue
			printf "%-8s | %9d%s %9d%s %7s %4s | %9d%s %9d%s %7s %4s | %7s %7s\n", c,
				fu, f(c, "fastapi", "uvicorn"), bu, f(c, "blacksheep", "uvicorn"), x(bu, fu), "",
				fe, f(c, "fastapi", "engine"), be, f(c, "blacksheep", "engine"), x(be, fe), "", x(fe, fu), x(be, bu)
		}
		printf "\n%-8s | %-34s | %-34s\n", "us/req", "uvicorn + uvloop", "engine + uvloop"
		for (i = 1; i <= m; i++) {
			c = cs[i]
			if (!n[c SUBSEP "fastapi" SUBSEP "uvicorn"] && !n[c SUBSEP "fastapi" SUBSEP "engine"]) continue
			printf "%-8s | %10.1f %10.1f %7s %4s | %10.1f %10.1f %7s\n", c,
				u(c, "fastapi", "uvicorn"), u(c, "blacksheep", "uvicorn"), x(u(c, "blacksheep", "uvicorn"), u(c, "fastapi", "uvicorn")), "",
				u(c, "fastapi", "engine"), u(c, "blacksheep", "engine"), x(u(c, "blacksheep", "engine"), u(c, "fastapi", "engine"))
		}
		print "\n! = errors (non-2xx responses or socket errors) in at least one round"
	}' "$OUT"
if [ -z "$keep" ]; then
	rm -f "$OUT"
fi
