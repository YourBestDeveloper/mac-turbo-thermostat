#!/bin/sh
# Install a DisableTurboBoost kext to a standard location and ask macOS to load it.
# Nothing is downloaded: you supply a copy, or one already on this Mac is found.
#
# Usage: sudo ./scripts/install-kext.sh [--dest PATH] [--no-load] [--any] [SOURCE.kext]
#
#   SOURCE.kext  the bundle to install. Without it, a kext that is already loaded
#                is copied, or else common folders are searched for a
#                DisableTurboBoost*.kext that matches the exempted build.
#   --dest PATH  where to install (default /Library/Extensions/DisableTurboBoost.kext)
#   --no-load    install only; do not ask macOS to load (approve) it now
#   --any        accept a build that does not match the exempted one (for
#                example one you built yourself); it loads with SIP enabled only
#                if it is signed, or with kext signing checks turned off
#
# The bundle is copied unmodified: changing any byte would drop it from Apple's
# unsigned-kext exception list (see README, "About the kext").
set -eu

DEST=/Library/Extensions/DisableTurboBoost.kext
LOAD=1
ANY=0
SOURCE=

while [ $# -gt 0 ]; do
    case $1 in
        --dest) [ $# -ge 2 ] || { echo "--dest needs a path" >&2; exit 2; }; DEST=$2; shift 2 ;;
        --dest=*) DEST=${1#--dest=}; shift ;;
        --no-load) LOAD=0; shift ;;
        --any) ANY=1; shift ;;
        -*) echo "unknown option: $1" >&2; exit 2 ;;
        *) [ -z "$SOURCE" ] || { echo "only one SOURCE allowed" >&2; exit 2; }; SOURCE=$1; shift ;;
    esac
done
case $DEST in /*.kext) ;; *) echo "--dest must be an absolute path ending in .kext" >&2; exit 2 ;; esac
if [ -n "$SOURCE" ]; then
    [ -d "$SOURCE" ] || { echo "not a directory: $SOURCE" >&2; exit 1; }
    SOURCE=$(cd "$SOURCE" && pwd -P)   # resolve before changing directory
fi

[ "$(id -u)" -eq 0 ] || { echo "run with sudo: sudo $0" >&2; exit 1; }
[ "$(uname -m)" = x86_64 ] || { echo "Intel Macs only (this is $(uname -m))" >&2; exit 1; }
cd "$(dirname "$0")/.."
BIN=build/mac-turbo-thermostatd
[ -x "$BIN" ] || { echo "$BIN missing: run 'make' as your normal user first" >&2; exit 1; }

# Per-file SHA-256 of the build on Apple's unsigned-kext exception list.
EXPECTED='1de21bfa5521f32055f6b91a56552aa062e412ba517f9968a9bd2076cc1eee28 ./Contents/Info.plist
a8aac919a47fb74339ac09366161efb90cc22dba0926d23413bd0ec615ffff06 ./Contents/Info.plist~
f81f003ccd5827122a41c39bddb78e4ffff37d84718a647dbd5fc3c6a92f987c ./Contents/MacOS/DisableTurboBoost'

fingerprint() { # every file of a bundle with its SHA-256, sorted
    (cd "$1" && find . -type f ! -path './Contents/_CodeSignature/*' | LC_ALL=C sort | while read -r f; do
        printf '%s %s\n' "$(shasum -a 256 "$f" | cut -d' ' -f1)" "$f"
    done)
}
exempted() { [ "$(fingerprint "$1")" = "$EXPECTED" ]; }

# A kext that is already loaded (from any path) is approved and in use. It is
# not loaded again: a copy is installed at DEST (from the loaded one if no
# SOURCE is given), and the daemon loads that copy from its next start on.
ALREADY=0
if LOADED=$("$BIN" --find-kext 2>/dev/null); then rc=0; else rc=$?; fi
if [ $rc -eq 0 ] && [ "$LOADED" = "$DEST" ]; then
    echo "==> $DEST is already installed and loaded (Turbo Boost is OFF)"
    exit 0
elif [ $rc -eq 0 ]; then
    ALREADY=1
    echo "==> a DisableTurboBoost kext is already loaded from $LOADED"
    [ -e "$DEST" ] || [ -n "$SOURCE" ] || SOURCE=$LOADED
elif [ $rc -eq 3 ]; then
    # macOS can keep reporting the folder it first loaded the kext from.
    ALREADY=1
    echo "==> a DisableTurboBoost kext is already loaded (macOS reports a folder that no longer exists)"
fi

if [ -e "$DEST" ] && [ -z "$SOURCE" ]; then
    SOURCE=$DEST
fi

if [ -z "$SOURCE" ]; then
    # Look for a matching copy in the usual places (including the invoking user's home).
    # Whatever is found is only read: the files are copied into a root-only folder
    # and verified there, so a planted bundle cannot change what gets installed.
    UHOME=
    if [ -n "${SUDO_USER:-}" ]; then UHOME=$(dscl . -read "/Users/$SUDO_USER" NFSHomeDirectory 2>/dev/null | awk '{print $2}'); fi
    echo "==> searching for DisableTurboBoost*.kext"
    for dir in /Library/Extensions /Applications "/Library/Application Support" ${UHOME:+"$UHOME/Downloads" "$UHOME/Applications"}; do
        [ -d "$dir" ] || continue
        found=$(find "$dir" -maxdepth 6 -type d -name 'DisableTurboBoost*.kext' -prune 2>/dev/null | while read -r k; do
            if exempted "$k"; then echo "$k"; break; fi
        done)
        if [ -n "$found" ]; then SOURCE=$found; break; fi
    done
    if [ -z "$SOURCE" ]; then
        cat >&2 <<MSG
No copy of the exempted DisableTurboBoost build was found.
Get a copy of the bundle (its files must match the SHA-256 values in README,
"About the kext") and pass its path:
    sudo $0 /path/to/DisableTurboBoost.kext
MSG
        exit 1
    fi
    echo "==> found $SOURCE"
fi

# The destination folder must be root-only, or the bundle could be swapped after the check.
PARENT=$(dirname "$DEST")
[ -d "$PARENT" ] || install -d -o root -g wheel -m 755 "$PARENT"
if [ "$(stat -f %u "$PARENT")" != 0 ] || [ -n "$(find "$PARENT" -maxdepth 0 -perm +022)" ]; then
    echo "$PARENT must be owned by root and not writable by others; choose another --dest." >&2
    exit 1
fi

# Build the bundle in a root-only staging folder next to the destination, verify it there,
# then move it into place. Only the staged copy is trusted, never the source.
STAGE=$(mktemp -d "$PARENT/.DisableTurboBoost-install.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
B=$STAGE/DisableTurboBoost.kext
if [ $ANY -eq 0 ]; then
    # The exempted build is exactly these three files; nothing else is copied.
    mkdir -p "$B/Contents/MacOS"
    for f in Info.plist 'Info.plist~' MacOS/DisableTurboBoost; do
        [ -f "$SOURCE/Contents/$f" ] && cat "$SOURCE/Contents/$f" > "$B/Contents/$f" || {
            echo "$SOURCE does not match the exempted build (Contents/$f missing); refusing." >&2
            echo "Pass --any to install a different build anyway (it will not load unsigned with SIP enabled)." >&2
            exit 1
        }
    done
    if ! exempted "$B"; then
        echo "$SOURCE does not match the exempted build (SHA-256 differs); refusing." >&2
        echo "Pass --any to install a different build anyway (it will not load unsigned with SIP enabled)." >&2
        exit 1
    fi
    echo "==> SHA-256 matches the exempted build"
else
    ditto "$SOURCE" "$B"
    exempted "$B" || echo "WARNING: $SOURCE is not the exempted build; with SIP enabled it loads only if signed." >&2
fi
chown -R root:wheel "$B"
find "$B" -type d -exec chmod 755 {} +
find "$B" -type f -exec chmod 644 {} +
find "$B/Contents/MacOS" -type f -exec chmod 755 {} +

if [ -e "$DEST" ] && [ "$(fingerprint "$DEST")" = "$(fingerprint "$B")" ]; then
    chown -R root:wheel "$DEST"
    echo "==> $DEST already holds the same files"
elif [ -e "$DEST" ]; then
    echo "$DEST already exists and differs from $SOURCE; remove it first or choose --dest." >&2
    exit 1
else
    mv "$B" "$DEST"
    echo "==> installed $DEST"
fi

NEXT="sudo ./scripts/install.sh"
[ "$DEST" = /Library/Extensions/DisableTurboBoost.kext ] || NEXT="$NEXT --kext \"$DEST\""
if [ $ALREADY -eq 1 ]; then
    cat <<MSG
==> not loading it now: a DisableTurboBoost kext is already loaded (Turbo Boost is OFF).
    The daemon loads $DEST from its next start on.
    If an app manages the loaded kext, quit it (and remove it from Login Items) first:
    it may unload the kext when it quits. Then install the daemon:
       $NEXT
MSG
    exit 0
fi
[ $LOAD -eq 1 ] || { echo "Next: sudo kmutil load -p \"$DEST\", approve it, restart, then $NEXT"; exit 0; }

echo "==> asking macOS to load it (the first time needs your approval)"
if kmutil load -p "$DEST"; then
    echo "==> loaded: Turbo Boost is OFF. Now install the daemon:"
    echo "    $NEXT"
    exit 0
fi
cat <<MSG

The kext needs your approval once (normal for a first install):
  1. Open System Settings > Privacy & Security, scroll to the Security section,
     and allow the blocked system software ("Legacy Developer"). Enter your password.
  2. Restart the Mac when macOS asks (it rebuilds the auxiliary kernel collection).
  3. Then install the daemon:
       $NEXT
MSG
exit 3
