#!/usr/bin/env bash
#
# Read-only boot diagnostics: what the shim said, what it left behind, and what
# the cards look like now. Nothing is written and nvidia-smi is not called, so
# it is safe on a box that is already misbehaving.
#
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=shim-common.sh
. "$HERE/scripts/shim-common.sh"

shim_init_expected

echo "== kernel / uptime =="
uname -r
uptime
echo

echo "== modules =="
lsmod | grep -iE 'nvidia|cmp_rebar' || echo none
echo

echo "== shim configuration =="
if shim_loaded; then
    echo "mode=$SHIM_MODE commit=$SHIM_COMMIT fit_auto=$SHIM_FIT force=$(param force N) read_mmio=$(param read_mmio Y)"
    echo "cmp_devices=${SHIM_CMP_TXT:-none} peer_devices=${SHIM_PEER_TXT:-none} peer_class=$SHIM_PEER_CLASS"
    echo "bar1_gib=$((SHIM_WANT_CMP >> 30)) peer_bar1_gib=$((SHIM_WANT_PEER >> 30)) bar3_mib=$((SHIM_WANT_BAR3 >> 20))"
    echo "top_start=$(param top_start 0) top_end=$(param top_end 0)"
    case "$SHIM_MODE" in
        0) echo "mode 0: looks only; the plan below is what mode 5 would have written" ;;
        1) echo "mode 1: BAR1 through ReBAR, the PCI core places everything else" ;;
        5) echo "mode 5: the packed layout is written by the shim itself" ;;
        *) echo "mode $SHIM_MODE: see etc/cmp-rebar-shim.conf" ;;
    esac
    case "$SHIM_COMMIT" in
        N|n|0) echo "commit=0: the shim reported a plan and changed nothing" ;;
    esac
else
    echo "cmp_rebar_shim is not loaded"
fi
echo

echo "== D-state processes =="
ps -eo pid,ppid,stat,wchan:32,comm | awk '$3 ~ /D/'
echo

echo "== shim: the layout =="
if shim_loaded; then
    shim_plan_lines | sed 's/^\[[^]]*\] //' || true
    echo "-- what it complained about --"
    dmesg 2>/dev/null | grep -iE 'cmp_rebar_shim:.*(fail|error|no layout|refus|cannot|could not|warn|outside|not )' \
        | sed 's/^\[[^]]*\] //' | tail -n 20 || true
else
    dmesg 2>/dev/null | grep 'cmp_rebar_shim' | tail -n 40 || echo "(module not loaded, no dmesg to show)"
fi
echo

echo "== target BARs =="
found=0
for d in "$SYSFS_DEVS"/*; do
    [ -r "$d/vendor" ] || continue
    [ "$(cat "$d/vendor" 2>/dev/null)" = "0x10de" ] || continue
    dev_id="$(cat "$d/device" 2>/dev/null)"
    cls="$(cat "$d/class" 2>/dev/null)"
    read -r s1 e1 size1 < <(pci_bar "$d" 1) || continue
    kind="$(shim_kind "$dev_id" "$cls" "$size1")"
    [ -n "$kind" ] || continue
    found=1
    printf '%s (%s, %s): BAR1 %#x-%#x=%d GiB' "$(basename "$d")" "$dev_id" \
        "$kind" "$s1" "$e1" "$((size1 >> 30))"
    if read -r s3 e3 size3 < <(pci_bar "$d" 3); then
        printf '  BAR3 %#x-%#x=%d MiB' "$s3" "$e3" "$((size3 >> 20))"
    fi
    printf '\n'
done
if [ "$found" -eq 0 ]; then
    echo "no CMP or peer matched by cmp_devices/peer_devices/peer_class"
fi
echo

echo "== NVRM critical =="
dmesg | grep -iE 'NVRM.*(RmInitAdapter|CMP BAR1|Xid|fallen off|normal BooterLoad status)' | tail -n 40
echo

echo "== nvidia params =="
shim_nvidia_params | grep -E 'EnableResizableBar|RegistryDwords' \
    || echo "no driver params (driver not loaded, or unreadable)"
echo

echo "== journal warnings =="
if command -v journalctl >/dev/null 2>&1; then
    timeout 20s journalctl -b -p warning --no-pager | tail -n 40
else
    echo "journalctl not available"
fi
