#!/usr/bin/env bash
#
# Helpers shared by verify.sh, check_boot_logs.sh and install.sh. Nothing here
# decides pass or fail on a machine's layout; it only turns the module's own
# state into shell variables, so that the checks never hard-code a card count, a
# device ID or a bus number. The one exception is shim_check_initramfs(), the
# installer's own self-check, which lives here so that its three answers can be
# tested without a box to install on.
#
# The paths below can be pointed somewhere else for testing: the checks
# run against a fake sysfs tree in tests/, off any GPU at all.
#
PARAMS="${CMP_REBAR_PARAMS:-/sys/module/cmp_rebar_shim/parameters}"
SYSFS_DEVS="${CMP_REBAR_SYSFS_DEVS:-/sys/bus/pci/devices}"
DMESG_FILE="${CMP_REBAR_DMESG:-}"
NVIDIA_PARAMS="${CMP_REBAR_NVIDIA_PARAMS:-}"
LSPCI_OUT="${CMP_REBAR_LSPCI:-}"

shim_loaded() {
    [ -d "$PARAMS" ]
}

# The kernel log, or the file it was pointed at. Everything the checks compare
# against comes from what the module said at load time.
shim_dmesg() {
    if [ -n "$DMESG_FILE" ]; then
        cat "$DMESG_FILE" 2>/dev/null
    else
        dmesg 2>/dev/null
    fi
}

# /proc/driver/nvidia/params, or the file it was pointed at.
shim_nvidia_params() {
    if [ -n "$NVIDIA_PARAMS" ]; then
        cat "$NVIDIA_PARAMS" 2>/dev/null
    elif [ -r /proc/driver/nvidia/params ]; then
        timeout 5s cat /proc/driver/nvidia/params 2>/dev/null
    fi
}

# Every prefetchable window the bridges decode, one "start end" pair per line.
# Returns 2 when there is no way to ask.
shim_pref_windows() {
    local src=""
    if [ -n "$LSPCI_OUT" ]; then
        [ -r "$LSPCI_OUT" ] || return 2
        src="$(cat "$LSPCI_OUT")"
    elif command -v lspci >/dev/null 2>&1; then
        src="$(lspci -vv 2>/dev/null)"
    else
        return 2
    fi
    printf '%s\n' "$src" \
        | sed -n 's/.*[Pp]refetchable memory behind bridge: *\([0-9a-f]*\)-\([0-9a-f]*\).*/0x\1 0x\2/p'
}

# param NAME DEFAULT
param() {
    local name="$1" def="${2-}"
    if [ -r "$PARAMS/$name" ]; then
        cat "$PARAMS/$name" 2>/dev/null || printf '%s' "$def"
    else
        printf '%s' "$def"
    fi
}

# "0x20c2,0x2082" -> "0x20c2 0x2082". Accepts decimal or hex, because that is
# what the module parameters accept, and prints everything as hex so that the
# sysfs files can be compared with =. A case pattern built by expansion would
# not work: bash only reads | as alternation in the source text, not in the
# value of a variable, so the lists are matched one ID at a time instead.
id_list() {
    local list="${1//,/ }" out="" id
    for id in $list; do
        case "$id" in
            "") ;;
            0x*) ;;
            *) id="$(printf '0x%04x' "$id" 2>/dev/null || printf '0x%s' "$id")" ;;
        esac
        out="${out:+$out }$id"
    done
    printf '%s' "$out"
}

# Is $2 in the space separated list $1?
in_list() {
    local needle="$1" item
    shift
    for item in "$@"; do
        [ "$item" = "$needle" ] && return 0
    done
    return 1
}

# Read one BAR out of /sys/bus/pci/devices/NNNN:BB:DD.F/resource. Prints
# "start end size" in decimal, which is what the arithmetic comparisons want;
# render with printf '%#x'. Fails when the BAR is absent or reads as nothing,
# which is how an unimplemented BAR shows up (start == end == 0, size 1).
pci_bar() {
    local dir="$1" bar="$2" line s e
    [ -r "$dir/resource" ] || return 1
    line="$(sed -n "$((bar + 1))p" "$dir/resource")"
    set -- $line
    [ $# -ge 2 ] || return 1
    s="$1"
    e="$2"
    [ $((e)) -gt $((s)) ] || return 1
    printf '%d %d %d\n' "$((s))" "$((e))" "$((e - s + 1))"
}

# What the BAR register itself answers, as a decimal address with the type bits
# masked off. The resource file is the kernel's copy of a BAR and a driver maps
# that copy, so a register that disagrees with it means nothing decodes the
# address the driver was told to use, and every read there comes up zero - a
# build that handed the BAR3 *size* to the code that writes the BAR3 *address*
# looked entirely healthy, because everything comparing the two read the tree.
# The config file is raw and is readable even while a driver owns the BAR, which
# is the whole reason not to use setpci and stay dependent on pciutils.
pci_bar_reg() {
    local dir="$1" bar="$2" off=$(( 0x10 + $2 * 4 )) lo hi
    [ -r "$dir/config" ] || return 2
    lo="$(dd if="$dir/config" bs=1 skip="$off" count=4 2>/dev/null | od -An -tx4 | tr -d ' \n')"
    hi="$(dd if="$dir/config" bs=1 skip=$(( off + 4 )) count=4 2>/dev/null | od -An -tx4 | tr -d ' \n')"
    [ -n "$lo" ] && [ -n "$hi" ] || return 2
    printf '%d\n' "$(( (0x$hi << 32) | (0x$lo & 0xfffffff0) ))"
}

# What the module asked for, in bytes.
shim_init_expected() {
    SHIM_MODE="$(param mode 0)"
    SHIM_COMMIT="$(param commit N)"
    SHIM_FIT="$(param fit_auto Y)"
    SHIM_WANT_CMP="$(( $(param bar1_gib 0) << 30 ))"
    SHIM_WANT_PEER="$(( $(param peer_bar1_gib 0) << 30 ))"
    SHIM_WANT_BAR3="$(( $(param bar3_mib 0) << 20 ))"
    SHIM_PEER_CLASS="$(param peer_class 0)"
    # shellcheck disable=SC2206
    SHIM_CMP_IDS=($(id_list "$(param cmp_devices 0x20c2,0x2082)"))
    # shellcheck disable=SC2206
    SHIM_PEER_IDS=($(id_list "$(param peer_devices 0x20b5,0x20b0,0x20b2,0x20b7)"))
    SHIM_CMP_TXT="${SHIM_CMP_IDS[*]:-none}"
    SHIM_PEER_TXT="${SHIM_PEER_IDS[*]:-none}"
}

# Is this vendor/device/class one of the GPUs the shim lays out? Echoes "cmp",
# "peer" or nothing.
shim_kind() {
    local dev_id="$1" cls="$2" size1="${3-0}"

    if in_list "$dev_id" ${SHIM_CMP_IDS[@]+"${SHIM_CMP_IDS[@]}"}; then
        printf 'cmp'
        return
    fi
    if in_list "$dev_id" ${SHIM_PEER_IDS[@]+"${SHIM_PEER_IDS[@]}"}; then
        printf 'peer'
        return
    fi
    # The module matches a class peer by class and BAR1 size alone, so this
    # must not ask whether a size was named: `peer_bar1_gib=0`, which means
    # "whatever the card advertises", is the default.
    if [ "$SHIM_PEER_CLASS" = "1" ] && [ "${size1:-0}" -ge $((1 << 30)) ]; then
        case "$cls" in
            0x0302*) printf 'peer' ;;
        esac
    fi
}

# The layout the module logged: "packed top window 0x..-0x.." and one
# "BAR1 0x..+.. MiB BAR3 0x..+.. MiB" line per card.
shim_plan_lines() {
    shim_dmesg | grep -E 'cmp_rebar_shim: (packed top window|window |.*BAR1 0x)' \
        | tail -n 40
}

shim_planned_range() {
    local line
    line="$(shim_dmesg \
        | grep -o 'packed top window 0x[0-9a-f]*-0x[0-9a-f]*' | tail -n1)"
    [ -n "$line" ] || return 1
    line="${line##* }"
    printf '%s %s\n' "${line%%-*}" "${line##*-}"
}

# The plan the module logged for one device, as
# "bar1_start bar1_mib bar3_start bar3_mib"; bar3 is empty when it asked for
# none. Nothing when the module did not log a plan for this card.
shim_planned_bar() {
    local bdf="$1" line b1 b1sz b3 b3sz
    line="$(shim_dmesg \
        | grep -o "$bdf BAR1 0x[0-9a-f]*+[0-9]* MiB BAR3 0x[0-9a-f]*+[0-9]* MiB" \
        | tail -n1)"
    [ -n "$line" ] || return 1
    if [[ $line =~ BAR1\ (0x[0-9a-f]+)\+([0-9]+)\ MiB\ BAR3\ (0x[0-9a-f]+)\+([0-9]+)\ MiB ]]; then
        b1="${BASH_REMATCH[1]}"
        b1sz="${BASH_REMATCH[2]}"
        b3="${BASH_REMATCH[3]}"
        b3sz="${BASH_REMATCH[4]}"
    else
        return 1
    fi
    [ "$b3sz" -gt 0 ] 2>/dev/null || b3=""
    printf '%s %s %s %s\n' "$b1" "$b1sz" "$b3" "$b3sz"
}

# The initramfs self-check install.sh runs after update-initramfs. It is here so
# that tests/test_scripts.sh can drive its answers with a stubbed lsinitramfs and
# a file that is not in /boot; the installer only ever calls it with the image it
# has just regenerated. Set LSINITRAMFS to something else to replace the tool.
#
# Two ways this was wrong, both learned from the machine rather than from the
# source. It used to pipe the listing into `grep -q`, and grep -q leaves as soon
# as it matches: lsinitramfs then died of SIGPIPE, exit 141, and because
# install.sh runs under `set -o pipefail` the check reported that death as "no
# match". An image containing the module was therefore the image that failed the
# check. Hence the variable and the case below - no pipe may close early here.
#
# The second: update-initramfs has returned before the image it wrote has
# finished being put into place, so the file is waited out by size and mtime
# rather than by a guessed sleep.
#
# And "cannot read it" is kept apart from "the module is not in it", because
# those two have nothing in common as advice.
shim_check_initramfs() {
    local img="$1"
    local lsi="${LSINITRAMFS:-lsinitramfs}"
    local prev="" now="" listing="" waited=0

    if [ ! -f "$img" ]; then
        echo "initramfs check: WARNING: $img does not exist; the module will not load at boot" >&2
        return 1
    fi
    while [ "$waited" -lt 10 ]; do
        now="$(stat -c '%Y %s' "$img" 2>/dev/null)" || now="unreadable"
        if [ "$now" = "$prev" ]; then
            break
        fi
        if [ -n "$prev" ]; then
            if [ "$waited" -eq 0 ]; then
                echo "waiting for $img to settle..."
            fi
            sleep 1
            waited=$((waited + 1))
        fi
        prev="$now"
    done

    # `|| listing=` because install.sh is under `set -e` and an installer that
    # died halfway through over a self-check would be worse than one that warns.
    listing="$("$lsi" "$img" 2>/dev/null)" || listing=""
    if [ -z "$listing" ]; then
        echo "initramfs check: WARNING: could not read $img with $lsi; check by hand" >&2
        echo "  $lsi $img | grep cmp_rebar_shim.ko" >&2
        return 2
    fi
    case "$listing" in
        *cmp_rebar_shim.ko*)
            echo "initramfs check: OK (cmp_rebar_shim.ko present)"
            return 0 ;;
    esac
    echo "initramfs check: WARNING: module not found in $img" >&2
    echo "check your bootloader/initramfs configuration" >&2
    return 1
}
