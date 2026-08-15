#!/bin/sh
# install.sh - build, install, and (optionally) wire boot-loading for the
# DaynaPORT SCSI/Link driver.  RUN AS ROOT on the target (Linux 7.x).
#
# It drives the Makefile (build + modules_install + depmod), then enables
# autoload at boot via /etc/modules-load.d/scsilink.conf.
#
#   ./install.sh                 build against the running kernel's build tree
#   KDIR=/path ./install.sh      build against a different kernel build tree
#
# Re-runnable: safe to run again after editing scsilink.c.

set -e

HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE"

KDIR="${KDIR:-/lib/modules/$(uname -r)/build}"

VARIANT="${SCSILINK_VARIANT:-normal}"
while [ $# -gt 0 ]; do
    case "$1" in
        --diag|-d) VARIANT=diag ;;
        --normal|-n) VARIANT=normal ;;
        --variant)
            shift
            [ $# -gt 0 ] || {
                echo "ERROR: --variant needs an argument" >&2
                exit 1
            }
            VARIANT="$1"
            ;;
        *)
            echo "Usage: $0 [--normal|--diag] [--variant normal|diag]" >&2
            exit 1
            ;;
    esac
    shift
done

[ -d "$KDIR" ] || {
    echo "ERROR: no kernel build tree at $KDIR (set KDIR=...)" >&2; exit 1; }

case "$VARIANT" in
    normal) MOD=scsilink ;;
    diag) MOD=scsilink_diag ;;
    *)
        echo "ERROR: unknown variant '$VARIANT' (use normal or diag)" >&2
        exit 1
        ;;
esac

echo ">> building (KDIR=$KDIR, variant=$VARIANT)"
make KDIR="$KDIR"

echo ">> installing module + running depmod"
make KDIR="$KDIR" install

# The normal module carries MODULE_ALIAS_SCSI_DEVICE(TYPE_PROCESSOR), so udev
# autoloads it when the adapter is enumerated.  The adapter is usually present
# at boot, so also list the chosen module for modules-load.d as a
# belt-and-suspenders.  Keep only one autoload entry so the normal and
# diagnostic variants do not fight each other.
CONF=/etc/modules-load.d/${MOD}.conf
if [ -d /etc/modules-load.d ]; then
    for other in scsilink scsilink_diag; do
        [ "$other" = "$MOD" ] && continue
        rm -f "/etc/modules-load.d/${other}.conf"
    done

    if [ -f "$CONF" ] && grep -q "^${MOD}$" "$CONF"; then
        echo ">> $CONF already loads $MOD"
    else
        echo "$MOD" > "$CONF"
        echo ">> wrote $CONF (loads at boot)"
    fi
else
    cat <<EOF
>> Module installed.  Load it now with:
       modprobe $MOD
   To load at boot, add '$MOD' to your distro's module list.
EOF
fi

echo ">> done.  modprobe $MOD, then configure the interface as any NIC."
