#!/usr/bin/env bash
#
# Install cmp_rebar_shim for the running kernel and add it to the initramfs.
#
#   sudo ./scripts/install.sh [--dry-run] [--mode=N] [--opt KEY=VALUE]...
#
# The arguments choose what the module will do at boot, so that the box that
# gets rebooted is the box that was asked for. --dry-run prints the actions and
# changes nothing.
#
set -euo pipefail

DRY_RUN=0
MODE=1
NO_COMMIT=0
OPTS=()

usage() {
    cat >&2 <<EOF
usage: $0 [--dry-run] [--mode=N] [--opt KEY=VALUE]... [--no-commit] [--no-initramfs]

  --mode=N     0 probe, 1 PCI core, 2/3/4 tests, 5 packed layout (default 1)
  --opt        an extra module parameter, e.g. --opt bar1_gib=64; repeatable
  --no-commit  write commit=0 into the boot configuration: the box boots, the
               shim works out and prints the layout, and no register is
               written. This is the step before trusting a machine with 5.
  --dry-run    show what would happen
  --no-initramfs  install the module and modprobe config only

See etc/cmp-rebar-shim.conf for the parameters and docs/INSTALL.md.
EOF
    exit 2
}

while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) DRY_RUN=1 ;;
        --no-initramfs) NO_INITRAMFS=1 ;;
        --no-commit) NO_COMMIT=1 ;;
        --mode) MODE="${2:-}"; [ -n "$MODE" ] || usage; shift ;;
        --mode=*) MODE="${1#*=}" ;;
        --opt) OPTS+=("${2:-}"); [ -n "${2:-}" ] || usage; shift ;;
        --opt=*) OPTS+=("${1#*=}") ;;
        -h|--help) usage ;;
        *) usage ;;
    esac
    shift
done

case "$MODE" in
    0|1|2|3|4|5) ;;
    *) echo "error: --mode=$MODE is not a mode this module knows (0..5)" >&2; exit 2 ;;
esac

if [ "$NO_COMMIT" = 1 ] && [ "$MODE" = "0" ]; then
    # mode=0 never writes anything, so a commit flag next to it would be a
    # second, contradictory way of saying the same thing
    echo "error: --no-commit is meaningless with --mode=0, which commits nothing anyway" >&2
    exit 2
fi

KVER="$(uname -r)"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MOD="$HERE/cmp_rebar_shim.ko"
DEST="/lib/modules/$KVER/extra/cmp_rebar_shim.ko"
CONF="/etc/modprobe.d/cmp-rebar-shim.conf"
INITRAMS="/etc/initramfs-tools/modules"

if [ "$DRY_RUN" -eq 0 ] && [ "$(id -u)" -ne 0 ]; then
    echo "error: run as root (sudo $0)" >&2
    exit 1
fi

if [ ! -f "$MOD" ]; then
    echo "error: $MOD not found; run 'make' first" >&2
    exit 1
fi

if [ ! -d "/lib/modules/$KVER/build" ]; then
    if [ "$DRY_RUN" -eq 1 ]; then
        # a dry run is a preview: it should say what it would do, not refuse
        # to look because this box is not the box that will build the module
        echo "warning: kernel headers missing for $KVER; a real install needs them" >&2
    else
        echo "error: kernel headers missing for $KVER" >&2
        echo "       install the headers for your running kernel and rebuild" >&2
        exit 1
    fi
fi

# A parameter the module does not know is not a warning: modprobe fails, the
# module never loads, and on a headless box that is a long walk to a console.
if [ "${#OPTS[@]}" -gt 0 ]; then
    # "parm:           mode:int:..." from modinfo -P. A box without modinfo, or
    # a module built somewhere else, skips the check rather than failing it.
    known=""
    if command -v modinfo >/dev/null 2>&1; then
        known="$(modinfo -P "$MOD" 2>/dev/null | sed -n 's/^parm: *\([^ :]*\):.*/\1/p' \
            | sort | tr '\n' ' ')" || known=""
        if [ -z "$known" ]; then
            # kmod 30 (Debian 12) has no -P at all, and its -F parm prints the
            # whole "name:description (type)" line: the name is everything up
            # to the first colon. Splitting that line on commas instead, as an
            # earlier version did, produced descriptions, so every genuine
            # parameter looked unknown and --opt was refused for a valid name.
            known="$(modinfo -F parm "$MOD" 2>/dev/null |
                sed -n 's/^[[:space:]]*\([^ :]*\).*/\1/p' | sort | tr '\n' ' ')" || known=""
        fi
    fi
    for o in "${OPTS[@]}"; do
        key="${o%%=*}"
        case "$o" in
            *=*) ;;
            *) echo "error: --opt $o is not KEY=VALUE" >&2; exit 2 ;;
        esac
        case "$key" in
            mode|commit)
                echo "error: --opt $o is set by --mode and by the commit flag" >&2
                exit 2
                ;;
        esac
        if [ -n "$known" ] && ! printf ' %s ' "$known" | grep -q " $key "; then
            echo "error: $MOD does not have a parameter called $key" >&2
            echo "       known: $known" >&2
            exit 2
        fi
    done
fi

OPT_LINE="mode=$MODE commit=1"
if [ "$MODE" = "0" ]; then
    # nothing to commit, and saying commit=1 next to a probe-only mode reads
    # like the box is being programmed when it is not
    OPT_LINE="mode=0"
elif [ "$NO_COMMIT" = "1" ]; then
    OPT_LINE="mode=$MODE commit=0"
fi
for o in ${OPTS[@]+"${OPTS[@]}"}; do
    OPT_LINE="$OPT_LINE $o"
done

if [ ! -f "$INITRAMS" ] && [ -z "${NO_INITRAMFS:-}" ]; then
    echo "warning: $INITRAMS not found" >&2
    echo "         this installer targets initramfs-tools; see docs/INSTALL.md" >&2
fi

run() {
    if [ "$DRY_RUN" -eq 1 ]; then
        printf '  + %s\n' "$*"
    else
        "$@"
    fi
}

# Refuse an initramfs that would load NVIDIA before the shim.
if [ -f "$INITRAMS" ] && [ -z "${NO_INITRAMFS:-}" ]; then
    shim_line="$(grep -nE '^[[:space:]]*cmp_rebar_shim([[:space:]]|$)' "$INITRAMS" \
        | head -n1 | cut -d: -f1 || true)"
    nvidia_line="$(grep -nE '^[[:space:]]*nvidia([[:space:]]|$)' "$INITRAMS" \
        | head -n1 | cut -d: -f1 || true)"
    if [ -n "$nvidia_line" ] \
       && { [ -z "$shim_line" ] || [ "$nvidia_line" -lt "$shim_line" ]; }; then
        echo "error: $INITRAMS lists nvidia before cmp_rebar_shim." >&2
        echo "       Remove nvidia from the initramfs (recommended); the shim" >&2
        echo "       must load before NVIDIA probes the GPUs." >&2
        exit 1
    fi
fi

echo "kernel: $KVER"
echo "module: $MOD"
echo "at boot: options cmp_rebar_shim $OPT_LINE"
echo

run install -D -m 0644 "$MOD" "$DEST"

if [ "$DRY_RUN" -eq 1 ]; then
    echo "  + write $CONF"
else
    if [ -f "$CONF" ] \
       && ! grep -q "^options cmp_rebar_shim $OPT_LINE\$" "$CONF" 2>/dev/null; then
        cp -a "$CONF" "$CONF.bak-$(date +%Y%m%d-%H%M%S)"
        echo "kept the previous $CONF as $CONF.bak-*"
    fi
    {
        echo "# written by scripts/install.sh on $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
        echo "# modes and parameters: etc/cmp-rebar-shim.conf, docs/INSTALL.md"
        echo "options cmp_rebar_shim $OPT_LINE"
    } > "$CONF"
fi

if [ -z "${NO_INITRAMFS:-}" ] && [ -f "$INITRAMS" ]; then
    if grep -qE '^[[:space:]]*cmp_rebar_shim([[:space:]]|$)' "$INITRAMS"; then
        echo "initramfs: cmp_rebar_shim already listed"
    elif [ "$DRY_RUN" -eq 1 ]; then
        echo "  + append cmp_rebar_shim to $INITRAMS"
    else
        printf '\ncmp_rebar_shim\n' >> "$INITRAMS"
        echo "initramfs: appended cmp_rebar_shim to $INITRAMS"
    fi
fi

run depmod -a "$KVER"

if [ -z "${NO_INITRAMFS:-}" ] \
   && command -v update-initramfs >/dev/null 2>&1; then
    run update-initramfs -u -k "$KVER"
elif [ -z "${NO_INITRAMFS:-}" ]; then
    echo "warning: update-initramfs not found; integrate the module manually" >&2
    echo "         (docs/INSTALL.md, dracut section)" >&2
fi

if [ "$DRY_RUN" -eq 1 ]; then
    echo
    echo "dry-run: no changes made"
    exit 0
fi

echo
if command -v lsinitramfs >/dev/null 2>&1 \
   && [ -f "/boot/initrd.img-$KVER" ]; then
    # update-initramfs is still putting the new image into place around the
    # time it returns: reading it once, immediately, has reported a module that
    # was certainly in there. Give it a few seconds before accusing somebody's
    # bootloader, but do not wait forever over something this fast.
    in_initramfs=""
    for _ in 1 2 3 4 5; do
        if lsinitramfs "/boot/initrd.img-$KVER" 2>/dev/null |
               grep -q 'cmp_rebar_shim\.ko'; then
            in_initramfs=1
            break
        fi
        sleep 1
    done
    if [ -n "$in_initramfs" ]; then
        echo "initramfs check: OK (cmp_rebar_shim.ko present)"
    else
        echo "initramfs check: WARNING: module not found in /boot/initrd.img-$KVER" >&2
        echo "check your bootloader/initramfs configuration" >&2
    fi
fi

if grep -Rqs 'RMPcieP2PType=1' /etc/modprobe.d/; then
    echo "P2P check: RMPcieP2PType=1 found in /etc/modprobe.d"
else
    echo "P2P check: no RMPcieP2PType=1 found"
    echo "           the shim works without P2P, but BAR1-P2P needs the"
    echo "           cmpunlocker --p2p driver (see docs/CMPUNLOCKER.md)"
fi

if [ "$MODE" = "0" ]; then
    echo
    echo "mode=0 only looks: after the reboot, dmesg will show the layout the"
    echo "packer would have chosen and nothing else changes."
fi

if [ "$NO_COMMIT" = "1" ]; then
    echo
    echo "commit=0: the box will work the layout out at boot and print it, and"
    echo "write no register. Read that plan with scripts/verify.sh, then install"
    echo "again without --no-commit once the plan is the one you want."
fi

echo
echo "Installed for the next boot. A cold reboot is required so the shim"
echo "runs from the initramfs before the NVIDIA driver probes the GPUs."
echo "After reboot run: sudo ./scripts/verify.sh"
