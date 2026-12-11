#!/bin/sh
# Show Turbo / daemon state and current sensor readings. With sudo, also
# measure the real CPU frequency under full load.
# Usage: ./scripts/status.sh  |  sudo ./scripts/status.sh
LABEL=io.github.yourbestdeveloper.mac-turbo-thermostat
BIN=/usr/local/libexec/mac-turbo-thermostatd
[ -x "$BIN" ] || BIN="$(dirname "$0")/../build/mac-turbo-thermostatd"

echo "== Turbo"
"$BIN" --status

echo "== LaunchDaemon"
if [ -f /Library/LaunchDaemons/$LABEL.plist ]; then
    launchctl print system/$LABEL 2>/dev/null | grep -E "^\s*(state|pid|last exit code) =" || echo "installed, not running"
    launchctl print-disabled system 2>/dev/null | grep -q "\"$LABEL\" => disabled" && echo "WARNING: label is disabled"
elif [ -f /Library/LaunchDaemons/local.mac-turbo-thermostat.plist ]; then
    echo "installed under the old label local.mac-turbo-thermostat: run 'sudo ./scripts/install.sh' to update"
else
    echo "not installed"
fi

echo "== sensors (3 samples)"
"$BIN" --monitor 1 2>/dev/null | head -n 4

echo "== recent log"
tail -n 8 /var/log/mac-turbo-thermostat.log 2>/dev/null || echo "(no log yet)"

if [ "$(id -u)" -eq 0 ]; then
    n=$(sysctl -n hw.logicalcpu)
    echo "== frequency under full load ($n threads; nominal $(($(sysctl -n hw.cpufrequency) / 1000000)) MHz)"
    pids=""
    trap 'kill $pids 2>/dev/null' EXIT
    trap 'exit 130' INT TERM HUP
    for _ in $(seq "$n"); do yes >/dev/null & pids="$pids $!"; done
    sleep 1
    powermetrics -n 1 -i 2000 --samplers cpu_power 2>/dev/null | grep -i "average frequency"
    echo "(<= ~100% of nominal: Turbo OFF; well above 100%: Turbo ON)"
else
    echo "(run with sudo to measure actual CPU frequency under load)"
fi
