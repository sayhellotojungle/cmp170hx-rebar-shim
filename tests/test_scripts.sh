#!/usr/bin/env bash
#
# Off-hardware tests for scripts/verify.sh and scripts/shim-common.sh. The two
# environment overrides the helpers honour (CMP_REBAR_SYSFS_DEVS and
# CMP_REBAR_PARAMS, plus CMP_REBAR_DMESG and friends) let a whole box be
# described by files, so the checks that read sysfs and dmesg get tested the
# same way the address packer does: without a GPU in sight.
#
# Each case builds a fixture, runs verify.sh against it and asserts the exit
# status. A check that stops failing because the script stopped looking is
# supposed to be caught here.
#
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
VERIFY="$REPO/scripts/verify.sh"
TROOT="${TMPDIR:-/tmp}/cmp-rebar-script-tests.$$"
failures=0
checks=0

CHECK() {
    checks=$((checks + 1))
    if [ "$1" != "$2" ]; then
        failures=$((failures + 1))
        printf '  FAIL %s: %s (want %s, got %s)\n' "$3" "$4" "$1" "$2"
        return 1
    fi
    return 0
}

cleanup() {
    rm -rf "$TROOT"
}
trap cleanup EXIT

# one PCI device directory: mkdev ROOT BDF vendor device class bar0 bar1 bar3
# BAR1 and BAR3 are "start end"; use "-" for a BAR that is not implemented.

# eight little-endian bytes, the way a 64-bit BAR register pair reads back
le64() {
    local v=$(( $1 )) i out=""
    for i in 0 1 2 3 4 5 6 7; do
        out="$out\\x$(printf '%02x' $(( (v >> (i * 8)) & 0xff )))"
    done
    printf "$out"
}

# Say what a fake device's BAR register answers, which is not necessarily what
# its resource file says: that disagreement is a real failure mode, and the only
# way to test the check for it is to be able to draw one.
set_bar_reg() {
    local dir="$1" bar="$2"
    [ -f "$dir/config" ] || : > "$dir/config"
    le64 "$3" | dd of="$dir/config" bs=1 seek=$(( 0x10 + bar * 4 )) \
        conv=notrunc status=none
}

mkdev() {
    local root="$1" bdf="$2" vendor="$3" device="$4" class="$5" bar0="$6" bar1="$7" bar3="$8"
    local d="$root/$bdf" pair rn addr
    mkdir -p "$d"
    printf '%s\n' "$vendor" > "$d/vendor"
    printf '%s\n' "$device" > "$d/device"
    printf '%s\n' "$class" > "$d/class"
    {
        # sysfs prints one line per BAR, starting with BAR0
        if [ "$bar0" = "-" ]; then
            printf '0x0000000000000000 0x0000000000000000 0x0000000000000000\n'
        else
            printf '%s %s 0x0000000000000200\n' "${bar0%%-*}" "${bar0##*-}"
        fi
        if [ "$bar1" = "-" ]; then
            printf '0x0000000000000000 0x0000000000000000 0x0000000000000000\n'
        else
            printf '%s %s 0x000000000014220c\n' "${bar1%%-*}" "${bar1##*-}"
        fi
        printf '0x0000000000000000 0x0000000000000000 0x0000000000000000\n'
        if [ "$bar3" = "-" ]; then
            printf '0x0000000000000000 0x0000000000000000 0x0000000000000000\n'
        else
            printf '%s %s 0x000000000014220c\n' "${bar3%%-*}" "${bar3##*-}"
        fi
        printf '0x0000000000000000 0x0000000000000000 0x0000000000000000\n'
        printf '0x0000000000000000 0x0000000000000000 0x0000000000000000\n'
    } > "$d/resource"
    # the same addresses in config space, so that a fixture that is healthy
    # passes the register check and only a deliberately patched one trips it
    : > "$d/config"
    for pair in "0 $bar0" "1 $bar1" "3 $bar3"; do
        rn="${pair%% *}"
        addr="${pair#* }"
        [ "$addr" = "-" ] && continue
        set_bar_reg "$d" "$rn" "${addr%%-*}"
    done
}

# params the module would have exported for the mixed box
mkparams() {
    local root="$1"
    mkdir -p "$root"
    echo 5 > "$root/mode"
    echo Y > "$root/commit"
    echo Y > "$root/fit_auto"
    echo N > "$root/force"
    echo Y > "$root/read_mmio"
    echo 64 > "$root/bar1_gib"
    echo 128 > "$root/peer_bar1_gib"
    echo 32 > "$root/bar3_mib"
    echo 0x20c2,0x2082 > "$root/cmp_devices"
    echo 0x20b5,0x20b0,0x20b2,0x20b7 > "$root/peer_devices"
    echo 0 > "$root/peer_class"
    echo 0 > "$root/top_start"
    echo 0 > "$root/top_end"
}

# the layout the packer produces for 2x A100 + 1x CMP from 0xe20000000, which
# tests/test_plan.c asserts as well: change one, change the other
mkplan_dmesg() {
    local root="$1"
    cat > "$root/dmesg" <<'EOF'
cmp_rebar_shim: 3 target(s), 9 bridge window(s), host bridge window 0xe20000000-0x7fffffffff, usable 0xe20000000-0x7fffffffff
cmp_rebar_shim: packed top window 0x1ffe000000-0x7fffffffff (393248 MiB); BAR1 then BAR3 would need 655392 MiB, the BARs themselves are 393216 MiB
cmp_rebar_shim: window 0000:00:01.1 0x1ffe000000-0x7fffffffff
cmp_rebar_shim: window 0000:01:00.0 0x1ffe000000-0x7fffffffff
cmp_rebar_shim: window 0000:08:00.0 0x6ffe000000-0x7fffffffff
cmp_rebar_shim: 0000:05:00.0 BAR1 0x2000000000+131072 MiB BAR3 0x1ffe000000+32 MiB
cmp_rebar_shim: 0000:06:00.0 BAR1 0x4000000000+131072 MiB BAR3 0x6000000000+32 MiB
cmp_rebar_shim: 0000:09:00.0 BAR1 0x7000000000+65536 MiB BAR3 0x6ffe000000+32 MiB
EOF
}

mkdriver_params() {
    local root="$1"
    cat > "$root/nvidia_params" <<'EOF'
EnableResizableBar: 1
RegistryDwords: "RMPcieP2PType=1;RMForceStaticBar1=1;"
EOF
}

mklspci() {
    local root="$1"
    cat > "$root/lspci" <<'EOF'
00:01.1 PCI bridge: Advanced Micro Devices, Inc. [Device f162] (prog-if 00 [Normal decode])
		Memory behind bridge: f8000000-fc3fffff
		Prefetchable memory behind bridge: 0000001ffe000000-0000007fffffffff
01:00.0 PCI bridge: PLX Technology, Inc. PEX880xx (prog-if 00 [Normal decode])
		Prefetchable memory behind bridge: 0000001ffe000000-0000007fffffffff
02:03.0 PCI bridge: PLX Technology, Inc. PEX880xx (prog-if 00 [Normal decode])
		Prefetchable memory behind bridge: 000000009c000000-000000009dffffff
EOF
}

# a complete, correct box
mkgood() {
    local root="$1"

    mkdir -p "$root/dev"
    mkdev "$root/dev" 0000:05:00.0 0x10de 0x20b5 0x030200 \
        0xf9000000-0xf9ffffff \
        0x0000002000000000-0x0000003fffffffff \
        0x0000001ffe000000-0x0000001fffffffff
    mkdev "$root/dev" 0000:06:00.0 0x10de 0x20b5 0x030200 \
        0xfa000000-0xfaffffff \
        0x0000004000000000-0x0000005fffffffff \
        0x0000006000000000-0x0000006001ffffff
    mkdev "$root/dev" 0000:09:00.0 0x10de 0x20c2 0x030200 \
        0xfb000000-0xfbffffff \
        0x0000007000000000-0x0000007fffffffff \
        0x0000006ffe000000-0x0000006fffffffff
    # something the shim must leave alone
    mkdev "$root/dev" 0000:03:00.0 0x8086 0x2701 0x010802 \
        0xfc000000-0xfc007fff - -
    mkparams "$root/params"
    mkplan_dmesg "$root"
    mkdriver_params "$root"
    mklspci "$root"
}

run_verify() {
    local root="$1"
    local rc
    CMP_REBAR_SYSFS_DEVS="$root/dev" \
    CMP_REBAR_PARAMS="$root/params" \
    CMP_REBAR_DMESG="$root/dmesg" \
    CMP_REBAR_NVIDIA_PARAMS="$root/nvidia_params" \
    CMP_REBAR_LSPCI="$root/lspci" \
    CMP_REBAR_SKIP_P2P=1 \
        bash "$VERIFY" > "$root/out" 2>&1
    rc=$?
    # VERBOSE_TESTS=1 shows each fixture's report as it is checked
    if [ -n "${VERBOSE_TESTS:-}" ]; then
        printf '  .. output of %s\n' "${root##*/}" >&2
        sed 's/^/  | /' "$root/out" >&2
    fi
    echo "$rc"
}

show_on_failure() {
    local want="$1" got="$2" name="$3" root="$4"
    [ "$want" = "$got" ] && return 0
    echo "  ---- output of $name ----"
    sed 's/^/  | /' "$root/out"
    echo "  -------------------------"
}

# the lines verify.sh printed about one card: its own line plus whatever is
# indented under it, up to the next card. Needed to say that a note appeared for
# this card and not for that one, which a whole-file grep cannot.
under_card() {
    local bdf="$1" file="$2"
    awk -v want="$bdf (" '
        {
            head = substr($0, 1, 1)
            if (head != " " && head != "\t")
                on = (substr($0, 1, length(want)) == want)
            if (on) print
        }
    ' "$file"
}

echo "verify.sh against a described box"
echo "================================="

# 1. the packed layout, exactly as the packer planned it
T="$TROOT/good"; mkdir -p "$T"; mkgood "$T"
got="$(run_verify "$T")"
CHECK 0 "$got" "well packed box" "verify.sh exit status" || show_on_failure 0 "$got" good "$T"
grep -q 'VERIFY: PASS' "$T/out"
CHECK 0 "$?" "well packed box" "says PASS"
grep -q '3 target BAR pair(s) checked, 3 against the logged plan' "$T/out"
CHECK 0 "$?" "well packed box" "checked three cards against the plan"

# 2. a card left at the wrong size
T="$TROOT/size"; mkdir -p "$T"; mkgood "$T"
mkdev "$T/dev" 0000:09:00.0 0x10de 0x20c2 0x030200 0xfb000000-0xfbffffff \
    0x0000007000000000-0x000000703fffffff 0x0000006ffe000000-0x0000006fffffffff
got="$(run_verify "$T")"
CHECK 1 "$got" "BAR1 shrunk to 1 GiB" "verify.sh exit status" || show_on_failure 1 "$got" size "$T"
grep -q 'the module was told 64 GiB' "$T/out"
CHECK 0 "$?" "BAR1 shrunk to 1 GiB" "names the expected size"

# 3. the register disagrees with the plan: the pin did not take
T="$TROOT/pin"; mkdir -p "$T"; mkgood "$T"
mkdev "$T/dev" 0000:05:00.0 0x10de 0x20b5 0x030200 0xf9000000-0xf9ffffff \
    0x0000006000000000-0x0000007fffffffff 0x0000001ffe000000-0x0000001fffffffff
got="$(run_verify "$T")"
CHECK 1 "$got" "BAR1 not where the plan put it" "verify.sh exit status" || show_on_failure 1 "$got" pin "$T"
grep -q 'the plan said 0x2000000000' "$T/out"
CHECK 0 "$?" "BAR1 not where the plan put it" "quotes the planned address"

# 4. a BAR3 that is not there although the plan placed one
T="$TROOT/nobar3"; mkdir -p "$T"; mkgood "$T"
mkdev "$T/dev" 0000:09:00.0 0x10de 0x20c2 0x030200 0xfb000000-0xfbffffff \
    0x0000007000000000-0x0000007fffffffff -
got="$(run_verify "$T")"
CHECK 1 "$got" "BAR3 gone" "verify.sh exit status" || show_on_failure 1 "$got" nobar3 "$T"
grep -q 'the card has no BAR3' "$T/out"
CHECK 0 "$?" "BAR3 gone" "says which BAR is missing"

# 5. a bridge window that straddles the planned range
T="$TROOT/straddle"; mkdir -p "$T"; mkgood "$T"
cat >> "$T/lspci" <<'EOF'
03:00.0 PCI bridge: PLX Technology, Inc. PEX880xx (prog-if 00 [Normal decode])
		Prefetchable memory behind bridge: 0000007f00000000-0000008fffffffff
EOF
got="$(run_verify "$T")"
CHECK 1 "$got" "window straddling the plan" "verify.sh exit status" || show_on_failure 1 "$got" straddle "$T"
grep -q 'straddles the planned range' "$T/out"
CHECK 0 "$?" "window straddling the plan" "reports the offending window"

# 6. the driver would resize BAR1 again behind our back
T="$TROOT/driver"; mkdir -p "$T"; mkgood "$T"
cat > "$T/nvidia_params" <<'EOF'
EnableResizableBar: 1
RegistryDwords: "RMPcieP2PType=1;"
EOF
got="$(run_verify "$T")"
CHECK 1 "$got" "RMForceStaticBar1 missing" "verify.sh exit status" || show_on_failure 1 "$got" driver "$T"
grep -q 'RMForceStaticBar1=1 not set' "$T/out"
CHECK 0 "$?" "RMForceStaticBar1 missing" "names the missing registry dword"

# 7. the module never loaded
T="$TROOT/nomod"; mkdir -p "$T"; mkgood "$T"; rm -rf "$T/params"
got="$(run_verify "$T")"
CHECK 1 "$got" "module not loaded" "verify.sh exit status" || show_on_failure 1 "$got" nomod "$T"
grep -q 'NOT loaded' "$T/out"
CHECK 0 "$?" "module not loaded" "says the module is not loaded"

# 8. three CMPs and no peer: the same script, different box
T="$TROOT/onlycmp"; mkdir -p "$T"; mkgood "$T"
rm -f "$T/dev/0000:05:00.0/resource" "$T/dev/0000:06:00.0/resource"
echo 0 > "$T/params/peer_bar1_gib"
echo > "$T/params/peer_devices"
cat > "$T/lspci" <<'EOF'
00:01.1 PCI bridge: Advanced Micro Devices, Inc.
		Prefetchable memory behind bridge: 0000006ffe000000-0000007fffffffff
01:00.0 PCI bridge: PLX Technology, Inc. PEX880xx
		Prefetchable memory behind bridge: 0000006ffe000000-0000007fffffffff
EOF
cat > "$T/dmesg" <<'EOF'
cmp_rebar_shim: packed top window 0x6ffe000000-0x7fffffffff (262176 MiB); BAR1 then BAR3 would need 131104 MiB, the BARs themselves are 65568 MiB
cmp_rebar_shim: window 0000:00:01.1 0x6ffe000000-0x7fffffffff
cmp_rebar_shim: 0000:09:00.0 BAR1 0x7000000000+65536 MiB BAR3 0x6ffe000000+32 MiB
EOF
got="$(run_verify "$T")"
CHECK 0 "$got" "CMP-only box" "verify.sh exit status" || show_on_failure 0 "$got" onlycmp "$T"
grep -q '1 target BAR pair(s) checked' "$T/out"
CHECK 0 "$?" "CMP-only box" "counted the cards it was told about"

# 9. peer_class=1 pulls in a card whose ID nobody has added yet
T="$TROOT/byclass"; mkdir -p "$T"; mkgood "$T"
echo 1 > "$T/params/peer_class"
echo > "$T/params/peer_devices"
mkdev "$T/dev" 0000:0a:00.0 0x10de 0x2236 0x030200 0xfd000000-0xfdffffff \
    0x0000006002000000-0x0000006101ffffff 0x0000006000000000-0x0000006001ffffff
got="$(run_verify "$T")"
CHECK 1 "$got" "peer by class" "verify.sh exit status" || show_on_failure 1 "$got" byclass "$T"
grep -q '4 target BAR pair(s) checked' "$T/out"
CHECK 0 "$?" "peer by class" "also looked at the unknown device ID"
grep -q 'BAR1 is 4 GiB, the module was told 128 GiB' "$T/out"
CHECK 0 "$?" "peer by class" "expected a peer-sized BAR1 for it"

# 10. a probe-only boot has no plan; sizes still have to be right
T="$TROOT/probe"; mkdir -p "$T"; mkgood "$T"
echo 0 > "$T/params/mode"
echo N > "$T/params/commit"
cat > "$T/dmesg" <<'EOF'
cmp_rebar_shim: probe mode, read_mmio=1
cmp_rebar_shim: 3 target(s), 9 bridge window(s), host bridge window 0xe20000000-0x7fffffffff, usable 0xe20000000-0x7fffffffff
EOF
got="$(run_verify "$T")"
CHECK 0 "$got" "probe boot" "verify.sh exit status" || show_on_failure 0 "$got" probe "$T"
grep -q 'no packed layout in dmesg' "$T/out"
CHECK 0 "$?" "probe boot" "says there is no plan to compare with"
grep -q 'only reported a plan' "$T/out" || grep -q 'looks only' "$T/out"
CHECK 0 "$?" "probe boot" "explains that mode 0 changes nothing"

# 11. the new default: nobody named a size, every card asked for its own maximum
T="$TROOT/autosize"; mkdir -p "$T"; mkgood "$T"
echo 0 > "$T/params/bar1_gib"
echo 0 > "$T/params/peer_bar1_gib"
got="$(run_verify "$T")"
CHECK 0 "$got" "auto sizes" "verify.sh exit status" || show_on_failure 0 "$got" autosize "$T"
grep -q '3 target BAR pair(s) checked, 3 against the logged plan' "$T/out"
CHECK 0 "$?" "auto sizes" "takes the expectation from the plan, not a parameter"
grep -q 'BAR1 is 0 GiB' "$T/out"
CHECK 1 "$?" "auto sizes" "does not compare against a size nobody asked for"
grep -q 'BAR1 0x2000000000-0x3fffffffff=128 GiB' "$T/out"
CHECK 0 "$?" "auto sizes" "reports the 128 GiB the A100 advertised for itself"

# 12. auto sizes and no plan: there is genuinely nothing to compare, and the
#     report has to say so instead of looking like everything was checked
T="$TROOT/autosize-probe"; mkdir -p "$T"; mkgood "$T"
echo 0 > "$T/params/bar1_gib"
echo 0 > "$T/params/peer_bar1_gib"
echo 0 > "$T/params/mode"
echo N > "$T/params/commit"
cat > "$T/dmesg" <<'EOF'
cmp_rebar_shim: probe mode, read_mmio=1
cmp_rebar_shim: 3 target(s), 9 bridge window(s), host bridge window 0xe20000000-0x7fffffffff, usable 0xe20000000-0x7fffffffff
EOF
got="$(run_verify "$T")"
CHECK 0 "$got" "auto sizes, probe boot" "verify.sh exit status" || show_on_failure 0 "$got" autosize-probe "$T"
grep -q 'nothing here could compare it' "$T/out"
CHECK 0 "$?" "auto sizes, probe boot" "says the size came from the cards themselves"

# 13. the BIOS gave this box no 64-bit window: the module refuses to lay anything
#     out and, since it writes nothing, it stays loaded. The report has to see the
#     module, say what it was told, and say that no plan was applied - the state
#     where the module used to remove itself and take its parameters with it.
T="$TROOT/no-aperture"; mkdir -p "$T"; mkgood "$T"
mkdev "$T/dev" 0000:05:00.0 0x10de 0x20b5 0x030200 - - -
mkdev "$T/dev" 0000:06:00.0 0x10de 0x20b5 0x030200 - - -
mkdev "$T/dev" 0000:09:00.0 0x10de 0x20c2 0x030200 - - -
cat > "$T/dmesg" <<'EOF'
cmp_rebar_shim: 0000:05:00.0 peer: want BAR1 131072 MiB (the card's own maximum), floor 0 MiB (none: down to the bottom of its ladder), BAR3 32 MiB, bus idx pending
cmp_rebar_shim: no 64-bit window to work inside: 0000:00:01.1's prefetchable window has no parent and bus 00 has none either, so the firmware gave this box no 64-bit MMIO at all. The cards ask for 262208 MiB; either give the chipset that much 64-bit decoding (Above 4G Decoding, MMIOH base and size) or name a range you know it decodes with top_start= and top_end= together
cmp_rebar_shim: commit applied nothing (19), staying loaded; the lines above say why
EOF
got="$(run_verify "$T")"
CHECK 1 "$got" "no 64-bit window from firmware" "verify.sh exit status" || show_on_failure 1 "$got" no-aperture "$T"
grep -q 'NOT loaded' "$T/out"
CHECK 1 "$?" "no 64-bit window from firmware" "the module is still there to be asked"
grep -q 'the module was told 128 GiB' "$T/out"
CHECK 0 "$?" "no 64-bit window from firmware" "names the BAR1 the cards did not get"
grep -q '0000:05:00.0 (0x20b5, peer): BAR1 unassigned' "$T/out"
CHECK 0 "$?" "no 64-bit window from firmware" "says the card was matched and got nothing, rather than that no GPU matched"
grep -q 'no packed layout in dmesg' "$T/out"
CHECK 0 "$?" "no 64-bit window from firmware" "says nothing was planned, let alone applied"

# 14. the card decodes something other than where the kernel maps it. Every
#     other comparison in verify.sh reads the kernel's copy of a BAR, so a BAR
#     whose register disagrees is invisible to all of them - and a driver maps
#     the copy, so it reads zero and the GPU never initialises. This is exactly
#     what the box was left in by a build that handed the BAR3 size to the code
#     writing the BAR3 address.
T="$TROOT/reg-vs-tree"; mkdir -p "$T"; mkgood "$T"
set_bar_reg "$T/dev/0000:09:00.0" 3 0x02000000
got="$(run_verify "$T")"
CHECK 1 "$got" "register against tree" "verify.sh exit status" || show_on_failure 1 "$got" reg-vs-tree "$T"
grep -q 'BAR3 decodes 0x2000000, the kernel maps it at 0x6ffe000000' "$T/out"
CHECK 0 "$?" "register against tree" "names the BAR that decodes a size instead of an address"
grep -q 'a driver reads zero there' "$T/out"
CHECK 0 "$?" "register against tree" "says what the disagreement does to the driver"
grep -q '0000:05:00.0.*decodes' "$T/out"
CHECK 1 "$?" "register against tree" "does not blame the cards whose registers agree"

T="$TROOT/reg-agrees"; mkdir -p "$T"; mkgood "$T"
got="$(run_verify "$T")"
CHECK 0 "$got" "register agrees with the tree" "verify.sh exit status" || show_on_failure 0 "$got" reg-agrees "$T"
grep -q 'the kernel maps it at' "$T/out"
CHECK 1 "$?" "register agrees with the tree" "says nothing about a BAR that is fine"

T="$TROOT/no-config"; mkdir -p "$T"; mkgood "$T"
rm -f "$T/dev/0000:09:00.0/config"
got="$(run_verify "$T")"
CHECK 1 "$got" "unreadable config space" "verify.sh exit status" || show_on_failure 1 "$got" no-config "$T"
grep -q 'cannot be read from its config space' "$T/out"
CHECK 0 "$?" "unreadable config space" "reports that it could not look, rather than passing"

# 15. the note about BAR3 outside the alignment gap. The packer calls both "the
#     gap below BAR1" and "directly above BAR1" good layouts, so a BAR3 sitting
#     directly above its BAR1 must not be complained about - the note used to
#     fire on exactly the layout the mixed box boots with.
T="$TROOT/bar3-adjacent"; mkdir -p "$T"; mkgood "$T"
got="$(run_verify "$T")"
CHECK 0 "$got" "BAR3 directly above BAR1" "verify.sh exit status" || show_on_failure 0 "$got" bar3-adjacent "$T"
grep -q 'cost an extra alignment step' "$T/out"
CHECK 1 "$?" "BAR3 directly above BAR1" "does not complain about a BAR3 that is where the packer puts it"

T="$TROOT/bar3-loose"; mkdir -p "$T"; mkgood "$T"
# The same card with its BAR3 parked away from its BAR1 rather than in the gap,
# and the logged plan moved to match so that the note is the only thing left to
# report. The note speaks only when the module logged a plan for the card, which
# is what makes the claim: without our packer having placed that BAR3, a BAR3
# somewhere else is not a cost we incurred.
mkdev "$T/dev" 0000:06:00.0 0x10de 0x20b5 0x030200 0xfa000000-0xfaffffff \
    0x0000004000000000-0x0000005fffffffff 0x0000006800000000-0x0000006801ffffff
sed -i 's|BAR3 0x6000000000+32 MiB|BAR3 0x6800000000+32 MiB|' "$T/dmesg"
got="$(run_verify "$T")"
CHECK 0 "$got" "BAR3 far from BAR1" "verify.sh exit status" || show_on_failure 0 "$got" bar3-loose "$T"
under_card 0000:06:00.0 "$T/out" | grep -q 'cost an extra alignment step'
CHECK 0 "$?" "BAR3 far from BAR1" "says when a BAR3 really did cost an alignment step"
under_card 0000:05:00.0 "$T/out" | grep -q 'cost an extra alignment step'
CHECK 1 "$?" "BAR3 far from BAR1" "keeps quiet about the card whose BAR3 is in the gap"

echo
echo "check_boot_logs.sh runs read-only"
T="$TROOT/logs"; mkdir -p "$T"; mkgood "$T"
CMP_REBAR_SYSFS_DEVS="$T/dev" CMP_REBAR_PARAMS="$T/params" \
CMP_REBAR_DMESG="$T/dmesg" CMP_REBAR_NVIDIA_PARAMS="$T/nvidia_params" \
    bash "$REPO/scripts/check_boot_logs.sh" > "$T/boot.out" 2>&1
CHECK 0 "$?" "check_boot_logs.sh" "exit status"
grep -q '0000:09:00.0 (0x20c2, cmp)' "$T/boot.out"
CHECK 0 "$?" "check_boot_logs.sh" "listed the CMP"
grep -q 'packed top window' "$T/boot.out"
CHECK 0 "$?" "check_boot_logs.sh" "showed the plan"

echo
echo "install.sh and uninstall.sh refuse bad arguments"
bash "$REPO/scripts/install.sh" --mode=9 >/dev/null 2>&1
CHECK 2 "$?" "install.sh --mode=9" "exit status"
bash "$REPO/scripts/install.sh" --help >/dev/null 2>&1
CHECK 2 "$?" "install.sh --help" "exit status"
bash "$REPO/scripts/uninstall.sh" --bogus >/dev/null 2>&1
CHECK 2 "$?" "uninstall.sh --bogus" "exit status"

# a dry run against a directory that looks like a built tree: the point is to
# see the modprobe line the box would boot with, so that the reboot that follows
# this script is the reboot that was asked for
T="$TROOT/install"
mkdir -p "$T"
cp -r "$REPO/scripts" "$T/scripts"
: > "$T/cmp_rebar_shim.ko"
bash "$T/scripts/install.sh" --dry-run --mode=5 --opt bar1_gib=64 --no-initramfs \
    > "$T/out" 2>&1
CHECK 0 "$?" "install.sh --dry-run" "exit status"
grep -q 'options cmp_rebar_shim mode=5 commit=1 bar1_gib=64' "$T/out"
CHECK 0 "$?" "install.sh --dry-run" "prints the modprobe line it will write"
bash "$T/scripts/install.sh" --dry-run --mode=0 --no-initramfs > "$T/out0" 2>&1
CHECK 0 "$?" "install.sh --dry-run mode=0" "exit status"
grep -q 'options cmp_rebar_shim mode=0$' "$T/out0"
CHECK 0 "$?" "install.sh --dry-run mode=0" "leaves commit= out of a probe-only boot"

# the step between the probe and a committed boot: mode 5, printing only
bash "$T/scripts/install.sh" --dry-run --mode=5 --no-commit --no-initramfs > "$T/nc" 2>&1
CHECK 0 "$?" "install.sh --no-commit" "exit status"
grep -q 'options cmp_rebar_shim mode=5 commit=0' "$T/nc"
CHECK 0 "$?" "install.sh --no-commit" "boots the plan without writing it"
bash "$T/scripts/install.sh" --dry-run --mode=0 --no-commit --no-initramfs > "$T/nc0" 2>&1
CHECK 2 "$?" "install.sh --mode=0 --no-commit" "refused: mode 0 commits nothing anyway"

# The production box runs kmod 30, whose modinfo has no -P. The -F parm
# fallback prints "name:description (type)", so a parameter has to be
# recognised from the text before the first colon: when it was split on
# commas instead, --opt bar1_gib=64 was refused on that box as an unknown
# parameter, which is the guard failing shut on the user.
mkdir -p "$T/bin"
cat > "$T/bin/modinfo" <<'EOF'
#!/usr/bin/env bash
case "$1" in
    -P) exit 2 ;;                                  # kmod 30: unknown option
    -F) shift
        [ "$1" = parm ] || exit 1
        printf 'mode:0=probe, 1=apply through the PCI core (int)\n'
        printf 'bar1_gib:BAR1 size wanted for each CMP, in GiB; 0 = the card advertises (ullong)\n'
        printf 'fit_auto:step BAR1 down the sizes the card advertises (bool)\n'
        ;;
    *) printf 'filename:       (builtin)\n' ;;
esac
exit 0
EOF
chmod +x "$T/bin/modinfo"
PATH="$T/bin:$PATH" bash "$T/scripts/install.sh" --dry-run --mode=5 \
    --opt bar1_gib=64 --no-initramfs > "$T/kmod30" 2>&1
CHECK 0 "$?" "install.sh --opt, modinfo without -P" "exit status"
grep -q 'options cmp_rebar_shim mode=5 commit=1 bar1_gib=64' "$T/kmod30"
CHECK 0 "$?" "install.sh --opt, modinfo without -P" "accepts a parameter the module really has"
PATH="$T/bin:$PATH" bash "$T/scripts/install.sh" --dry-run --mode=5 \
    --opt nosuchparam=1 --no-initramfs > "$T/kmod30bad" 2>&1
CHECK 2 "$?" "install.sh --opt, modinfo without -P" "still refuses a parameter nobody has"

# The initramfs self-check, which lives in shim-common.sh so that it can be run
# at all: install.sh reaches it only after a real update-initramfs, and a test
# must not rebuild anybody's initrd to check a message.
#
# It used to be `lsinitramfs "$img" | grep -q cmp_rebar_shim.ko`, and grep -q
# walks out the moment it matches: lsinitramfs was then killed by SIGPIPE and
# exited 141, install.sh runs under `set -o pipefail`, and the status the check
# read was that death rather than the search. The image that really did contain
# the module was the one reported as missing it. So the stub below puts the
# module line near the end with lines after it, which is what the real listing
# does and the only arrangement that reproduces it.
mkdir -p "$T/lsi" "$T/bin"
: > "$T/lsi/initrd.img-test"
for name in present absent broken; do
    cat > "$T/bin/lsi_$name" <<EOF
#!/usr/bin/env bash
EOF
done
cat >> "$T/bin/lsi_present" <<'EOF'
i=0; while [ "$i" -lt 2300 ]; do echo "usr/lib/modules/6.18.18.c1107-trim/kernel/drivers/other/stuff_$i.ko"; i=$((i + 1)); done
echo 'usr/lib/modules/6.18.18.c1107-trim/extra/cmp_rebar_shim.ko'
i=0; while [ "$i" -lt 500 ]; do echo "usr/lib/modules/6.18.18.c1107-trim/kernel/drivers/more/other_$i.ko"; i=$((i + 1)); done
exit 0
EOF
cat >> "$T/bin/lsi_absent" <<'EOF'
i=0; while [ "$i" -lt 2000 ]; do echo "usr/lib/modules/6.18.18.c1107-trim/kernel/drivers/other/stuff_$i.ko"; i=$((i + 1)); done
exit 0
EOF
cat >> "$T/bin/lsi_broken" <<'EOF'
echo 'uncompress failed' >&2
exit 3
EOF
chmod +x "$T/bin/lsi_present" "$T/bin/lsi_absent" "$T/bin/lsi_broken"

run_lsi_check() {
    ( export LSINITRAMFS="$T/bin/lsi_$1"
      . "$REPO/scripts/shim-common.sh"
      shim_check_initramfs "$T/lsi/initrd.img-test" 2>&1 )
}

out="$(run_lsi_check present)"; got=$?
CHECK 0 "$got" "initramfs check" "says OK for an image that has the module"
grep -q 'cmp_rebar_shim.ko present' <<<"$out"
CHECK 0 "$?" "initramfs check" "the OK message, and not: $out"
out="$(run_lsi_check absent)"; got=$?
CHECK 1 "$got" "initramfs check" "says not found for an image without it"
grep -q 'module not found' <<<"$out"
CHECK 0 "$?" "initramfs check" "the not-found message, and not: $out"
out="$(run_lsi_check broken)"; got=$?
CHECK 2 "$got" "initramfs check" "a separate answer for an image it cannot read"
grep -q 'could not read' <<<"$out"
CHECK 0 "$?" "initramfs check" "the cannot-read message, and not: $out"
out="$( ( export LSINITRAMFS="$T/bin/lsi_present"
          . "$REPO/scripts/shim-common.sh"
          shim_check_initramfs "$T/lsi/no-such-image" 2>&1 ) )"
CHECK 1 "$?" "initramfs check" "a missing image is said to be missing"
grep -q 'does not exist' <<<"$out"
CHECK 0 "$?" "initramfs check" "the missing-image message, and not: $out"

echo
echo "================================="
echo "$checks checks, $failures failures"
[ "$failures" -eq 0 ] || exit 1
exit 0
