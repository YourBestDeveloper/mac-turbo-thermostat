#!/bin/sh
# Config parser regression tests: each case must be accepted or rejected.
set -u
BIN=${1:-build/mac-turbo-thermostatd}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail=0

check() { # name expect(ok|bad) content
    printf '%b' "$3" > "$T/$1.conf"
    if "$BIN" --check-config --config "$T/$1.conf" >/dev/null 2>&1; then got=ok; else got=bad; fi
    if [ "$got" = "$2" ]; then echo "PASS config $1"; else echo "FAIL config $1 (want $2, got $got)"; fail=1; fi
}

long=$(printf 'x%.0s' $(seq 600))
check shipped   ok  "$(cat config/mac-turbo-thermostat.conf)\n"
check empty     ok  ""
check nan       bad "off_temp = nan\n"
check nan-ema   bad "ema_seconds = NaN\n"
check inf       bad "interval = inf\n"
check range     bad "off_temp = 200\n"
check gap       bad "off_temp = 80\non_temp = 85\n"
check idle-gap  bad "idle_on_temp = 80\n"
check crit      bad "critical_temp = 90\n"
check unknown   bad "foo = 1\n"
check noeq      bad "mode auto\n"
check mode      bad "mode = maybe\n"
check lpm       ok  "mode = lpm\n"
check relkext   bad "kext = relative/path.kext\n"
check longcomm  ok  "# ${long} mode = off\n"
check longval   bad "temp_keys = TCXC # ${long}\nmode = sideways\n"
check crlf      ok  "mode = auto\r\noff_temp = 90\r\n"
check comment   ok  "mode = off   # keep it off\n"

# mode = lpm must parse as lpm, also with a trailing comment.
printf 'mode = lpm # no kext\n' > "$T/lpm.conf"
"$BIN" --check-config --config "$T/lpm.conf" 2>&1 | grep -q "mode=lpm" \
    && echo "PASS config lpm-parsed" || { echo "FAIL config lpm-parsed"; fail=1; }

# The long comment must not have switched the mode.
printf '# %s mode = off\n' "$long" > "$T/lc.conf"
"$BIN" --check-config --config "$T/lc.conf" 2>&1 | grep -q "mode=auto" \
    && echo "PASS config long-comment-ignored" || { echo "FAIL config long-comment-ignored"; fail=1; }
exit $fail
