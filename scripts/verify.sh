#!/usr/bin/env bash
#
# Verify the shim and the BAR layout it asked for: module state, the sizes and
# addresses the packer planned, what the bridges actually decode, and a real
# CUDA P2P transfer.
#
# Nothing here is keyed to a bus number or a card count. Expected sizes come
# from the module's own parameters and the expected addresses from the plan the
# module printed when it loaded, so the same script checks a box with three
# CMPs, two A100s and a CMP, or anything else the shim recognises.
#
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=shim-common.sh
. "$HERE/scripts/shim-common.sh"
fail=0

shim_init_expected

echo "== shim module =="
if ! shim_loaded; then
    echo "NOT loaded (nothing was programmed this boot)"
    fail=1
else
    echo "loaded: mode=$SHIM_MODE commit=$SHIM_COMMIT fit_auto=$SHIM_FIT force=$(param force N)"
    echo "        cmp_devices=${SHIM_CMP_TXT:-none} peer_devices=${SHIM_PEER_TXT:-none} peer_class=$SHIM_PEER_CLASS"
    echo "        BAR1: $((SHIM_WANT_CMP >> 30)) GiB per CMP, $((SHIM_WANT_PEER >> 30)) GiB per peer; BAR3 $((SHIM_WANT_BAR3 >> 20)) MiB"
    case "$SHIM_MODE:$SHIM_COMMIT" in
        5:Y) echo "        mode 5 with commit: the packed layout should be in the registers" ;;
        1:Y) echo "        mode 1 with commit: the PCI core placed the BARs, sizes are what matter" ;;
        :*) ;;
        *) echo "        mode $SHIM_MODE without commit=1: the shim only reported a plan" ;;
    esac
fi
echo

echo "== target BARs =="
found=0
checked=0
planned=0
for d in "$SYSFS_DEVS"/*; do
    [ -r "$d/vendor" ] || continue
    [ "$(cat "$d/vendor" 2>/dev/null)" = "0x10de" ] || continue
    dev_id="$(cat "$d/device" 2>/dev/null)"
    cls="$(cat "$d/class" 2>/dev/null)"

    read -r s1 e1 size1 < <(pci_bar "$d" 1) || continue
    kind="$(shim_kind "$dev_id" "$cls" "$size1")"
    [ -n "$kind" ] || continue
    found=1

    bdf="$(basename "$d")"
    size3=0
    s3=""
    e3=""
    if read -r s3 e3 size3 < <(pci_bar "$d" 3); then
        :
    else
        size3=0
        s3=""
        e3=""
    fi

    want=$SHIM_WANT_CMP
    [ "$kind" = peer ] && want=$SHIM_WANT_PEER

    if [ "$size3" -gt 0 ]; then
        printf '%s (%s, %s): BAR1 %#x-%#x=%d GiB  BAR3 %#x-%#x=%d MiB\n' \
            "$bdf" "$dev_id" "$kind" "$s1" "$e1" "$((size1 >> 30))" \
            "$s3" "$e3" "$((size3 >> 20))"
    else
        printf '%s (%s, %s): BAR1 %#x-%#x=%d GiB  no BAR3\n' \
            "$bdf" "$dev_id" "$kind" "$s1" "$e1" "$((size1 >> 30))"
    fi
    checked=$((checked + 1))

    if [ "$want" -gt 0 ] && [ "$size1" -ne "$want" ]; then
        echo "  FAIL BAR1 is $((size1 >> 30)) GiB, the module was told $((want >> 30)) GiB"
        fail=1
    fi
    if [ "$SHIM_WANT_BAR3" -gt 0 ] && [ "$size3" -ne "$SHIM_WANT_BAR3" ]; then
        echo "  FAIL BAR3 is $((size3 >> 20)) MiB, the module was told $((SHIM_WANT_BAR3 >> 20)) MiB"
        fail=1
    fi

    # against the plan the module logged for this exact card, when it has one
    if read -r p1 p1mib p3 p3mib < <(shim_planned_bar "$bdf"); then
        planned=$((planned + 1))
        if [ "$((p1))" -ne "$s1" ]; then
            echo "  FAIL BAR1 is $(printf '%#x' "$s1"), the plan said $p1"
            fail=1
        fi
        if [ "$((p1mib))" -gt 0 ] && [ "$size1" -ne $((p1mib * 1024 * 1024)) ]; then
            echo "  FAIL BAR1 is $((size1 >> 20)) MiB, the plan said ${p1mib} MiB"
            fail=1
        fi
        if [ -n "${p3:-}" ]; then
            if [ "$size3" -eq 0 ]; then
                echo "  FAIL the plan placed BAR3 at $p3, the card has no BAR3"
                fail=1
            elif [ "$((p3))" -ne "$s3" ]; then
                echo "  FAIL BAR3 is $(printf '%#x' "$s3"), the plan said $p3"
                fail=1
            fi
        fi
        # the point of packing: BAR3 sits in the gap BAR1 leaves anyway
        if [ "$size3" -gt 0 ] && [ "$s3" -ge "$((s1 + size1))" ] \
           && [ "$((s3 + size3))" -ne "$s1" ]; then
            echo "  note BAR3 is neither above nor directly below BAR1"
        fi
    fi
done
if [ "$found" -eq 0 ]; then
    echo "no target GPU matched (cmp_devices=${SHIM_CMP_TXT:-none} peer_devices=${SHIM_PEER_TXT:-none} peer_class=$SHIM_PEER_CLASS)"
    fail=1
else
    echo "$checked target BAR pair(s) checked, $planned against the logged plan"
    if [ "$planned" -eq 0 ]; then
        echo "  (no plan lines in dmesg: a probe boot, a dry-run, or mode 1)"
        if [ "$SHIM_WANT_CMP" -eq 0 ]; then
            echo "  note bar1_gib=0, so the size came from each card itself: nothing here could compare it"
        fi
    fi
fi
echo

echo "== prefetchable windows =="
if read -r lo hi < <(shim_planned_range); then
    lo=$((lo)); hi=$((hi))
    echo "planned top window $(printf '%#x-%#x (%d MiB)' "$lo" "$hi" "$(((hi - lo + 1) >> 20))")"
    shim_plan_lines | sed 's/^\[[^]]*\] //' | grep -E '(window |BAR1 0x)' | tail -n 14
    if command -v lspci >/dev/null 2>&1 || [ -n "$LSPCI_OUT" ]; then
        bad=0
        # every prefetchable window the bridges report has to be inside the
        # plan or clear of it; one that straddles the edge splits the aperture
        while read -r a b; do
            [ -n "${a:-}" ] || continue
            a=$((a)); b=$((b))
            [ "$b" -le "$a" ] && continue
            if [ "$a" -lt "$hi" ] && [ "$b" -gt "$lo" ] \
               && ! { [ "$a" -ge "$lo" ] && [ "$b" -le "$hi" ]; }; then
                echo "  FAIL window $(printf '%#x-%#x' "$a" "$b") straddles the planned range"
                bad=1
            fi
        done < <(shim_pref_windows)
        if [ "$bad" -eq 0 ]; then
            echo "every bridge prefetchable window is inside the plan or clear of it"
        else
            fail=1
        fi
    else
        echo "no lspci and no CMP_REBAR_LSPCI, skipped the window cross-check"
    fi
else
    echo "no packed layout in dmesg: a mode=0 probe, a dry-run, or the mode 1 path"
fi
echo

echo "== NVIDIA parameters =="
params="$(shim_nvidia_params | grep -E 'EnableResizableBar|RegistryDwords')" || params=""
if [ -z "$params" ]; then
    # the shim runs from the initramfs, before the driver exists: a box that
    # has no /proc/driver/nvidia yet is not a failure, it is early boot
    if [ -n "$NVIDIA_PARAMS" ] || [ -d /proc/driver/nvidia ]; then
        echo "  FAIL driver params unreadable, RMForceStaticBar1/RMPcieP2PType unchecked"
        fail=1
    else
        echo "the NVIDIA driver is not loaded yet, nothing to check"
    fi
else
    printf '%s\n' "$params"
    case "$params" in
        *RMForceStaticBar1=1*) ;;
        *) echo "  FAIL RMForceStaticBar1=1 not set: the driver may resize BAR1 again"; fail=1 ;;
    esac
    case "$params" in
        *RMPcieP2PType=1*) ;;
        *) echo "  FAIL RMPcieP2PType=1 not set: BAR1 P2P will not work"; fail=1 ;;
    esac
fi
echo

echo "== CUDA P2P transfer =="
if [ -n "${CMP_REBAR_SKIP_P2P:-}" ]; then
    echo "skipped (CMP_REBAR_SKIP_P2P is set)"
elif [ -f "$HERE/tools/p2p_test.py" ]; then
    timeout 300 python3 "$HERE/tools/p2p_test.py"
    rc=$?
    [ "$rc" -eq 0 ] || fail=1
else
    echo "tools/p2p_test.py not found"
    fail=1
fi

echo
if [ "$fail" -eq 0 ]; then
    echo "VERIFY: PASS"
else
    echo "VERIFY: FAIL"
fi
exit "$fail"
