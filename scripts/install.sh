#!/bin/sh
# Install the LaunchDaemon that turns Intel Turbo Boost OFF at boot and then
# switches it automatically by CPU temperature / fan speed / CPU power.
# Usage: sudo ./scripts/install.sh [--kext /path/to/DisableTurboBoost.kext] [--mode auto|off|lpm] [--no-menu | --menu]
#   --mode     write this mode into the config (lpm: Low Power Mode, no kext needed)
#   --no-menu  no menu bar icon (and remove one an earlier install added); later installs keep it off
#   --menu     install the menu bar icon again after --no-menu
set -eu

LABEL=io.github.yourbestdeveloper.mac-turbo-thermostat
BIN_DST=/usr/local/libexec/mac-turbo-thermostatd
PLIST_DST=/Library/LaunchDaemons/$LABEL.plist
CONF_DST=/usr/local/etc/mac-turbo-thermostat.conf
DEFAULT_KEXT=/Library/Extensions/DisableTurboBoost.kext
MENU_LABEL=io.github.yourbestdeveloper.mac-turbo-thermostat.menu
MENU_BIN_DST=/usr/local/libexec/mac-turbo-thermostat-menu
MENU_PLIST_DST=/Library/LaunchAgents/$MENU_LABEL.plist
NOMENU_MARK=/usr/local/etc/mac-turbo-thermostat.nomenu  # --no-menu was chosen
KEXT=
MODE_ARG=
MODE_SET=0
MENU_ARG=

# Parse arguments before changing directory so relative paths mean what the caller meant.
while [ $# -gt 0 ]; do
    case $1 in
        --kext) [ $# -ge 2 ] || { echo "--kext needs a path" >&2; exit 2; }; KEXT=$2; shift 2 ;;
        --kext=*) KEXT=${1#--kext=}; shift ;;
        --mode) [ $# -ge 2 ] || { echo "--mode needs auto, off or lpm" >&2; exit 2; }; MODE_ARG=$2; MODE_SET=1; shift 2 ;;
        --mode=*) MODE_ARG=${1#--mode=}; MODE_SET=1; shift ;;
        --no-menu) MENU_ARG=0; shift ;;
        --menu) MENU_ARG=1; shift ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done
case $MODE_SET:$MODE_ARG in
    0:|1:auto|1:off|1:lpm) ;;
    *) echo "--mode must be auto, off or lpm" >&2; exit 2 ;;
esac
if [ -n "$KEXT" ]; then
    [ -d "$KEXT" ] || { echo "kext not found: $KEXT" >&2; exit 1; }
    KEXT=$(cd "$KEXT" && pwd -P)
fi

[ "$(id -u)" -eq 0 ] || { echo "run with sudo: sudo $0" >&2; exit 1; }
[ "$(uname -m)" = x86_64 ] || { echo "Intel Macs only (this is $(uname -m))" >&2; exit 1; }

cd "$(dirname "$0")/.."
NEW_BIN=build/mac-turbo-thermostatd
[ -x "$NEW_BIN" ] || { echo "$NEW_BIN missing: run 'make' as your normal user first" >&2; exit 1; }
NEW_MENU=build/mac-turbo-thermostat-menu
# Without --menu / --no-menu, keep the earlier choice.
MENU=${MENU_ARG:-1}
if [ -z "$MENU_ARG" ] && [ -e "$NOMENU_MARK" ]; then MENU=0; fi
if [ $MENU -eq 1 ] && [ ! -x "$NEW_MENU" ]; then
    echo "$NEW_MENU missing: run 'make' as your normal user first (or pass --no-menu)" >&2; exit 1
fi

conf_value() { # key file -> last value, comments stripped
    sed -n "s/#.*//; s/^[[:space:]]*$1[[:space:]]*=[[:space:]]*//p" "$2" | sed 's/[[:space:]]*$//' | tail -n 1
}

# Early versions used the launchd label "local.mac-turbo-thermostat"; same files otherwise.
OLD_LABEL=local.mac-turbo-thermostat
OLD_PLIST=/Library/LaunchDaemons/$OLD_LABEL.plist
OLD_MENU_LABEL=$OLD_LABEL.menu
OLD_MENU_PLIST=/Library/LaunchAgents/$OLD_MENU_LABEL.plist

# Menu bar icon: a LaunchAgent in each user's login session.
menu_uids() { # users with a login session (each has its own loginwindow) or a running icon
    { stat -f %u /dev/console 2>/dev/null
      ps -axo uid=,comm= | awk '$2 ~ /\/loginwindow$/ || $2 ~ /mac-turbo-thermostat-menu$/ { print $1 }'
    } | awk '$1 != 0' | sort -un
}
menu_stop() { # label
    for uid in $(menu_uids); do launchctl bootout "gui/$uid/$1" 2>/dev/null || true; done
}

# Validate an existing config with the NEW binary before touching anything.
if [ -f "$CONF_DST" ]; then
    if ! "$NEW_BIN" --check-config --config "$CONF_DST" >/dev/null; then
        echo "existing $CONF_DST is not valid for this version (see above); fix or remove it and re-run" >&2
        exit 1
    fi
    # The config's kext setting is used when --kext was not given.
    if [ -z "$KEXT" ]; then
        KEXT=$(conf_value kext "$CONF_DST")
        if [ -n "$KEXT" ]; then echo "==> using kext from $CONF_DST: $KEXT"; fi
    fi
fi
# The config to install: the existing one (or the default), with --mode applied.
tmpdir=$(mktemp -d)
trap 'rm -rf "$tmpdir"' EXIT
NEW_CONF=
if [ -n "$MODE_ARG" ]; then
    CONF_SRC=config/mac-turbo-thermostat.conf
    [ -f "$CONF_DST" ] && CONF_SRC=$CONF_DST
    NEW_CONF=$tmpdir/conf
    if grep -Eq '^[[:space:]]*mode[[:space:]]*=' "$CONF_SRC"; then
        sed -E "s/^([[:space:]]*mode[[:space:]]*=[[:space:]]*)[^#[:space:]]*/\1$MODE_ARG/" "$CONF_SRC" > "$NEW_CONF"
    else
        # add a line break first if the file does not end with one
        { cat "$CONF_SRC"; [ -z "$(tail -c 1 "$CONF_SRC")" ] || echo; echo "mode = $MODE_ARG"; } > "$NEW_CONF"
    fi
    if ! "$NEW_BIN" --check-config --config "$NEW_CONF" >/dev/null 2>&1 ||
       [ "$(conf_value mode "$NEW_CONF")" != "$MODE_ARG" ]; then
        echo "could not set mode = $MODE_ARG in the config" >&2; exit 1
    fi
fi
for f in "$NEW_CONF" "$CONF_DST" config/mac-turbo-thermostat.conf; do
    if [ -n "$f" ] && [ -f "$f" ]; then MODE=$(conf_value mode "$f"); break; fi
done
MODE=${MODE:-auto}

# Then the kext an earlier install passed to the daemon (it may be unloaded while Turbo is ON).
PREV_PLIST=$PLIST_DST
[ -f "$PREV_PLIST" ] || PREV_PLIST=$OLD_PLIST
if [ -z "$KEXT" ] && [ -f "$PREV_PLIST" ] &&
   [ "$(/usr/libexec/PlistBuddy -c 'Print :ProgramArguments:1' "$PREV_PLIST" 2>/dev/null)" = --kext ]; then
    KEXT=$(/usr/libexec/PlistBuddy -c 'Print :ProgramArguments:2' "$PREV_PLIST" 2>/dev/null || true)
    if [ -n "$KEXT" ]; then echo "==> using kext from the installed LaunchDaemon: $KEXT"; fi
fi
if [ "$MODE" = lpm ]; then
    if ! /usr/bin/pmset -g custom 2>/dev/null | grep -Eq '^[[:space:]]*lowpowermode[[:space:]]'; then
        echo "this macOS has no Low Power Mode setting (pmset lowpowermode): mode = lpm cannot work here" >&2
        exit 1
    fi
    echo "==> mode = lpm: the daemon uses Low Power Mode instead of the kext (no kext needed)"
    # Keep a kext path for a later change of mode: the daemon unloads the kext in lpm,
    # after which it could no longer be found as "the loaded kext".
    [ -z "$KEXT" ] || [ -d "$KEXT" ] || KEXT=
    if [ -z "$KEXT" ] && [ ! -d "$DEFAULT_KEXT" ] && LOADED=$("$NEW_BIN" --find-kext 2>/dev/null) && [ -n "$LOADED" ]; then
        echo "==> remembering the loaded kext at $LOADED for a later change of mode"
        KEXT=$LOADED
    fi
elif [ -z "$KEXT" ]; then
    KEXT=$DEFAULT_KEXT  # where scripts/install-kext.sh installs it
    # Otherwise reuse a DisableTurboBoost kext that is already loaded (and approved).
    if [ ! -d "$KEXT" ] && LOADED=$("$NEW_BIN" --find-kext 2>/dev/null) && [ -n "$LOADED" ]; then
        echo "==> using the loaded kext at $LOADED"
        KEXT=$LOADED
    fi
fi
if [ "$MODE" != lpm ] && [ ! -d "$KEXT" ]; then
    echo "kext not found: $KEXT" >&2
    cat >&2 <<MSG

DisableTurboBoost.kext is required. To find a copy of the build that loads
with SIP enabled on this Mac (or use one you give it), verify it and install it:
    sudo ./scripts/install-kext.sh [/path/to/DisableTurboBoost.kext]
then approve it in System Settings > Privacy & Security, restart, and run this
installer again. To use a kext where it is, pass --kext PATH.
Without the kext, --mode lpm caps the CPU with Low Power Mode instead
(see README, 'Low Power Mode').
MSG
    if [ -t 0 ] && [ "$KEXT" = "$DEFAULT_KEXT" ]; then
        printf 'Run install-kext.sh now? [y/N] ' >&2
        read -r ans || ans=
        case $ans in [yY]*) rm -rf "$tmpdir"; trap - EXIT; exec ./scripts/install-kext.sh ;; esac
    fi
    exit 1
fi

# Unsigned kexts load with SIP on only if Apple's AppleKextExcludeList allows
# their exact bytes. Compare with the allowlisted DisableTurboBoost build.
kext_fingerprint() {
    (cd "$1" && find . -type f ! -path './Contents/_CodeSignature/*' | LC_ALL=C sort | while read -r f; do
        printf '%s %s\n' "$(shasum -a 256 "$f" | cut -d' ' -f1)" "$f"
    done)
}
EXPECTED='1de21bfa5521f32055f6b91a56552aa062e412ba517f9968a9bd2076cc1eee28 ./Contents/Info.plist
a8aac919a47fb74339ac09366161efb90cc22dba0926d23413bd0ec615ffff06 ./Contents/Info.plist~
f81f003ccd5827122a41c39bddb78e4ffff37d84718a647dbd5fc3c6a92f987c ./Contents/MacOS/DisableTurboBoost'
if [ -z "$KEXT" ] || [ "$MODE" = lpm ]; then
    :
elif [ "$(kext_fingerprint "$KEXT")" = "$EXPECTED" ]; then
    echo "==> kext matches the build on Apple's unsigned-kext exception list"
else
    echo "WARNING: $KEXT differs from the allowlisted DisableTurboBoost build." >&2
    echo "         With SIP enabled it loads only if it is signed or already approved (see README, 'About the kext')." >&2
fi

# Create directories only if missing: /usr/local/* may belong to Homebrew.
[ -d /usr/local/libexec ] || install -d -o root -g wheel -m 755 /usr/local/libexec
[ -d /usr/local/etc ] || install -d -o root -g wheel -m 755 /usr/local/etc

echo "==> installing $BIN_DST"
install -o root -g wheel -m 755 "$NEW_BIN" "$BIN_DST"

if [ -n "$NEW_CONF" ]; then
    echo "==> installing $CONF_DST (mode = $MODE_ARG)"
    install -o root -g wheel -m 644 "$NEW_CONF" "$CONF_DST"
elif [ -f "$CONF_DST" ]; then
    echo "==> keeping existing $CONF_DST (new defaults: config/mac-turbo-thermostat.conf)"
else
    echo "==> installing $CONF_DST"
    install -o root -g wheel -m 644 config/mac-turbo-thermostat.conf "$CONF_DST"
fi

echo "==> installing $PLIST_DST"
tmp=$tmpdir/plist
cp launchd/$LABEL.plist "$tmp"
# Pass --kext only when it differs from what the daemon would use anyway
# (the config's kext setting, or else the default).
CONF_KEXT=$(conf_value kext "$CONF_DST")
if [ -n "$KEXT" ] && [ "$KEXT" != "${CONF_KEXT:-$DEFAULT_KEXT}" ]; then
    # plutil takes the value as an argument, so quotes in the path are safe.
    plutil -insert ProgramArguments.1 -string --kext "$tmp"
    plutil -insert ProgramArguments.2 -string "$KEXT" "$tmp"
    [ "$(plutil -extract ProgramArguments.2 raw -o - "$tmp")" = "$KEXT" ] || { echo "failed to write --kext into the plist" >&2; exit 1; }
fi
plutil -lint "$tmp" >/dev/null
install -o root -g wheel -m 644 "$tmp" "$PLIST_DST"

# Stop and remove the jobs of the old label, so two daemons never run at once.
if [ -f "$OLD_PLIST" ] || [ -f "$OLD_MENU_PLIST" ]; then
    echo "==> removing the jobs of the old label $OLD_LABEL (files, config and log are kept)"
    menu_stop "$OLD_MENU_LABEL"
    launchctl bootout system/$OLD_LABEL 2>/dev/null || true
    rm -f "$OLD_PLIST" "$OLD_MENU_PLIST"
fi

if [ $MENU -eq 1 ]; then
    echo "==> installing the menu bar icon ($MENU_BIN_DST)"
    menu_stop "$MENU_LABEL"
    install -o root -g wheel -m 755 "$NEW_MENU" "$MENU_BIN_DST"
    [ -d /Library/LaunchAgents ] || install -d -o root -g wheel -m 755 /Library/LaunchAgents
    install -o root -g wheel -m 644 launchd/$MENU_LABEL.plist "$MENU_PLIST_DST"
    rm -f "$NOMENU_MARK"
    # Start it in every session that is logged in now; others get it at login.
    for uid in $(menu_uids); do
        launchctl enable "gui/$uid/$MENU_LABEL" 2>/dev/null || true
        launchctl bootstrap "gui/$uid" "$MENU_PLIST_DST" 2>/dev/null ||
            echo "WARNING: could not start the menu bar icon for user $uid now; it starts at their next login" >&2
    done
else
    if [ -f "$MENU_PLIST_DST" ] || [ -e "$MENU_BIN_DST" ]; then
        echo "==> removing the menu bar icon (--no-menu)"
        menu_stop "$MENU_LABEL"
        rm -f "$MENU_PLIST_DST" "$MENU_BIN_DST"
    fi
    touch "$NOMENU_MARK" # later installs keep it off unless --menu is given
fi

echo "==> (re)loading LaunchDaemon"
launchctl bootout system/$LABEL 2>/dev/null || true
launchctl enable system/$LABEL   # must precede bootstrap: a disabled label refuses to bootstrap
if ! launchctl bootstrap system "$PLIST_DST"; then
    echo "bootstrap failed. Check 'launchctl print-disabled system' and" >&2
    echo "System Settings > General > Login Items > Allow in the Background (mac-turbo-thermostatd)." >&2
    exit 1
fi

# Ready: Turbo OFF, or for mode = lpm, Low Power Mode on.
ready() {
    if [ "$MODE" = lpm ]; then "$BIN_DST" --status 2>/dev/null | grep -q '^Low Power Mode ON'
    else "$BIN_DST" --status >/dev/null 2>&1; fi
}
i=0
while [ $i -lt 60 ] && ! ready; do sleep 1; i=$((i + 1)); done
sleep 3 # let an immediate crash show up
if ! launchctl print system/$LABEL 2>/dev/null | grep -q "state = running"; then
    echo "daemon is not running; see /var/log/mac-turbo-thermostat.log" >&2
    exit 1
fi
"$BIN_DST" --status || true
if ! ready; then
    if [ "$MODE" = lpm ]; then echo "Low Power Mode not on yet; see /var/log/mac-turbo-thermostat.log" >&2
    else echo "Turbo not OFF yet; see /var/log/mac-turbo-thermostat.log" >&2; fi
    exit 1
fi

echo "done. Settings: $CONF_DST (apply changes: sudo launchctl kill HUP system/$LABEL)"
