#!/bin/sh

set -e

VARIANT=diag
if [ "${1:-}" = "--normal" ]; then
    VARIANT=normal
    shift
elif [ "${1:-}" = "--diag" ]; then
    VARIANT=diag
    shift
fi

case "$VARIANT" in
    normal) MOD=scsilink ;;
    diag) MOD=scsilink_diag ;;
    *)
        echo "ERROR: unknown variant '$VARIANT' (use normal or diag)" >&2
        exit 1
        ;;
esac

modprobe -r scsilink_diag scsilink 2>/dev/null || true
modprobe "$MOD" "$@"

echo "Loaded $MOD."
echo "Capture the session with: dmesg -wH or journalctl -kf"
