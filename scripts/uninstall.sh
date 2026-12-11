#!/bin/sh
# Remove the LaunchDaemon and the menu bar icon. Usage: sudo ./scripts/uninstall.sh [--enable-turbo] [--purge]
#   --enable-turbo  also unload the kext now (Turbo Boost back on immediately)
#   --purge         also delete /usr/local/etc/mac-turbo-thermostat.conf and the log
# If mode = lpm changed Low Power Mode, your own setting is always put back.
set -eu

LABEL=io.github.yourbestdeveloper.mac-turbo-thermostat
BIN=/usr/local/libexec/mac-turbo-thermostatd
LPM_STATE=/var/db/mac-turbo-thermostat.lpm
MENU_LABEL=io.github.yourbestdeveloper.mac-turbo-thermostat.menu
MENU_BIN=/usr/local/libexec/mac-turbo-thermostat-menu
MENU_PLIST=/Library/LaunchAgents/$MENU_LABEL.plist
OLD_LABEL=local.mac-turbo-thermostat  # label of early versions
[ "$(id -u)" -eq 0 ] || { echo "run with sudo: sudo $0" >&2; exit 1; }

ENABLE=0 PURGE=0
for a in "$@"; do
    case $a in
        --enable-turbo) ENABLE=1 ;;
        --purge) PURGE=1 ;;
        *) echo "unknown option: $a" >&2; exit 2 ;;
    esac
done

# Bundle id of the kext in use (read by the daemon from its Info.plist), before the binary goes away.
KEXT_ID=$("$BIN" --status 2>/dev/null | sed -n 's/.*; kext \([^ ]*\) .*/\1/p')
[ "$KEXT_ID" != "(unknown)" ] || KEXT_ID=
# Otherwise any loaded DisableTurboBoost kext (vendor prefix varies).
[ -n "$KEXT_ID" ] || KEXT_ID=$(kmutil showloaded --list-only 2>/dev/null | awk '{for (i = 1; i <= NF; i++) if ($i ~ /[.]DisableTurboBoost$/) { print $i; exit }}')

# Menu bar icon first: in every session where it is loaded or running.
for uid in $({ stat -f %u /dev/console 2>/dev/null
               ps -axo uid=,comm= | awk '$2 ~ /\/loginwindow$/ || $2 ~ /mac-turbo-thermostat-menu$/ { print $1 }'
             } | awk '$1 != 0' | sort -un); do
    launchctl bootout "gui/$uid/$MENU_LABEL" 2>/dev/null || true
    launchctl bootout "gui/$uid/$OLD_LABEL.menu" 2>/dev/null || true
done
rm -f "$MENU_PLIST" "/Library/LaunchAgents/$OLD_LABEL.menu.plist" "$MENU_BIN"
launchctl bootout system/$LABEL 2>/dev/null || true
launchctl bootout system/$OLD_LABEL 2>/dev/null || true
# Low Power Mode as it was before mode = lpm (kept if you changed it since).
if [ -f "$LPM_STATE" ]; then
    if [ -x "$BIN" ] && "$BIN" --restore-lpm; then
        :
    else
        echo "WARNING: could not restore your Low Power Mode setting. It was:" >&2
        sed 's/^/    /' "$LPM_STATE" >&2
        echo "Set it again in System Settings > Battery > Low Power Mode, then: sudo rm $LPM_STATE" >&2
    fi
fi
rm -f /Library/LaunchDaemons/$LABEL.plist "/Library/LaunchDaemons/$OLD_LABEL.plist" "$BIN" /var/run/mac-turbo-thermostat.status
echo "LaunchDaemon and menu bar icon removed."
if [ $PURGE -eq 1 ]; then
    rm -f /usr/local/etc/mac-turbo-thermostat.conf /usr/local/etc/mac-turbo-thermostat.nomenu /var/log/mac-turbo-thermostat.log
    echo "config and log removed."
fi

if [ $ENABLE -eq 1 ] && [ -z "$KEXT_ID" ]; then
    echo "no DisableTurboBoost kext is loaded: Turbo Boost is already ON."
elif [ $ENABLE -eq 1 ]; then
    kextunload -b "$KEXT_ID" 2>/dev/null || kmutil unload -b "$KEXT_ID" 2>/dev/null || true
    if kextstat -l 2>/dev/null | grep -qF "$KEXT_ID"; then
        echo "kext unload FAILED; Turbo Boost is still OFF" >&2
        exit 1
    fi
    echo "kext unloaded: Turbo Boost ON."
else
    echo "Turbo left as it is now (kext state unchanged until reboot)."
fi
