# Install

For the required order with cmpunlocker `--p2p`, read
[`CMPUNLOCKER.md`](CMPUNLOCKER.md) first.

## Requirements

- A recent x86_64 kernel (tested on fnOS `6.18.18`; the probe log reads two
  host-bridge fields that only exist on 6.12+, guarded otherwise).
- Kernel headers for the **running** kernel (`/lib/modules/$(uname -r)/build`),
  `make`, a C compiler, `depmod`.
- `initramfs-tools` for the tested path; dracut below for other distros.
- root, and a recovery path (older GRUB kernel or live USB).

Rebuild the module after every kernel update.

## Build

```bash
make                       # builds cmp_rebar_shim.ko for the running kernel
make KDIR=/lib/modules/<ver>/build   # or a specific tree
make test                  # the address packer and the scripts, no hardware needed
make check                 # bash -n on the scripts, py_compile on the tool
```

`make test` does not need the kernel headers and does not need a GPU: the packing
arithmetic and the verify scripts are both checked against machines made of
directories. Run it before you install anything on a machine you care about.

## Probe first (writes nothing)

```bash
sudo insmod ./cmp_rebar_shim.ko mode=0   # GPUs, BARs, ReBAR caps, bridge windows,
                                         # and the layout mode 5 would write
dmesg | tail -80
sudo rmmod cmp_rebar_shim
```

Check that the target list, the tree and the plan look like your machine:

```text
cmp_rebar_shim: 3 target(s), 9 bridge window(s), host bridge window 0xe20000000-0x7fffffffff, usable 0xe20000000-0x7fffffffff
cmp_rebar_shim: ask bus idx 4 for 131072 MiB BAR1 + 32 MiB BAR3, 12 size(s) 131072 MiB..64 MiB, asked for #0, floor 131072 MiB
cmp_rebar_shim: keep 0x1000000000-0x1fffffffff out of the BARs (PCI Bus 0000:00:01.2, window none)
cmp_rebar_shim: packed top window 0x1ffe000000-0x7fffffffff (393248 MiB); BAR1 then BAR3 would need 655360 MiB, the BARs themselves are 327776 MiB
cmp_rebar_shim: window 0000:08:00.0 0x6ffe000000-0x7fffffffff
cmp_rebar_shim: 0000:09:00.0 BAR1 0x7000000000+65536 MiB BAR3 0x6ffe000000+32 MiB
```

`0 target(s)` means no PCI ID matched (adjust `cmp_devices` / `peer_devices` /
`peer_class`), and `no layout fits` means the aperture disagrees - both are
documented in [`TROUBLESHOOTING.md`](TROUBLESHOOTING.md). Nothing was written;
`mode=0` is safe on a production box.

The two other read-only looks, if you want them:

```bash
sudo insmod ./cmp_rebar_shim.ko mode=5   # the same plan again, with the per-bridge windows
sudo insmod ./cmp_rebar_shim.ko mode=2   # resource test only, no PCI writes
sudo insmod ./cmp_rebar_shim.ko mode=1   # the released path's dry-run: fixed window + fit check
dmesg | tail -120
sudo rmmod cmp_rebar_shim
```

## Install for the next boot

```bash
sudo ./scripts/install.sh --mode=5 --dry-run    # preview: prints the modprobe line
sudo ./scripts/install.sh --mode=5
```

| Flag | Effect |
|---|---|
| `--mode=N` | what the module does at boot: 5 is the packed layout, 1 the released path, 0 the probe; default 1 |
| `--opt KEY=VALUE` | an extra module parameter (`--opt bar1_gib=64`), repeatable |
| `--no-commit` | boot with `commit=0`: the shim works the layout out and prints it, and writes nothing. The step between the probe and trusting a machine with `--mode=5` |
| `--dry-run` | print the actions, change nothing (works unprivileged) |
| `--no-initramfs` | module and modprobe config only, no `update-initramfs` |

Which mode: `--mode=1` is the path the 3x-CMP box has been cold-booted with, and
it needs the fixed top window starting at 64 GiB to be free. Use `--mode=5` when
the cards are not all CMPs (`peer_devices` names them; each card's BAR1 size comes
from its own ReBAR advertisement unless you name one with `peer_bar1_gib`) or when
that range is occupied - it searches the aperture the firmware left instead of
assuming an address. Either way, read the `mode=0` probe first; see
[`docs/TESTED-CONFIG.md`](TESTED-CONFIG.md) for what has actually been booted.

It writes:

| Path | Content |
|---|---|
| `/lib/modules/$(uname -r)/extra/cmp_rebar_shim.ko` | module |
| `/etc/modprobe.d/cmp-rebar-shim.conf` | `options cmp_rebar_shim mode=5 commit=1 ...` |
| `/etc/initramfs-tools/modules` | one line `cmp_rebar_shim options=...` |
| initramfs | rebuilt with `update-initramfs -u -k $(uname -r)` |

An existing `/etc/modprobe.d/cmp-rebar-shim.conf` is kept as `.bak-<date>` rather
than overwritten. `--opt` names are checked against `modinfo -P` on the `.ko` you
are about to install, and `mode` / `commit` are refused there (use `--mode`, and
note that no mode writes anything at all without `commit=1`, which `--mode=1` and
`--mode=5` add for you): a parameter name misspelled in that file is an initramfs
whose module fails to load at boot, on a headless box.

It does not load the module now - the initramfs loads it before NVIDIA on the next
boot. It refuses if `nvidia` is listed before the shim. Manual equivalent:

```bash
KVER=$(uname -r)
sudo install -D -m 0644 cmp_rebar_shim.ko /lib/modules/$KVER/extra/cmp_rebar_shim.ko
printf 'options cmp_rebar_shim mode=5 commit=1\n' | sudo tee /etc/modprobe.d/cmp-rebar-shim.conf
grep -qxF cmp_rebar_shim /etc/initramfs-tools/modules || printf '\ncmp_rebar_shim\n' | sudo tee -a /etc/initramfs-tools/modules
sudo depmod -a "$KVER" && sudo update-initramfs -u -k "$KVER"
lsinitramfs /boot/initrd.img-$KVER | grep cmp_rebar_shim.ko
```

## Parameters

[`etc/cmp-rebar-shim.conf`](../etc/cmp-rebar-shim.conf) is the annotated list of
everything the module takes; `/sys/module/cmp_rebar_shim/parameters/` shows what a
loaded one was told. The ones that decide the layout:

| Parameter | Meaning |
|---|---|
| `bar1_gib` / `peer_bar1_gib` | BAR1 for the CMPs / for the peer cards; **0 (the default) = the largest BAR1 that card advertises**, so a mixed tree needs no size per model. A CMP whose vendor lock is closed advertises only the size it sits at, and is sized from its framebuffer instead (the commit unlocks it and asks again). A CMP that advertises more than its framebuffer view is asked for that too - name `bar1_gib=64` to pin it to the framebuffer view instead |
| `bar1_min_gib` / `peer_bar1_min_gib` | how far the packer may shrink a CMP / a peer; 0 = a CMP keeps its ask (its BAR1 is the framebuffer view) and a peer goes as small as it will go |
| `bar3_mib` | BAR3 for every target |
| `cmp_devices` / `peer_devices` | comma separated device IDs |
| `peer_class` | 1 = also take any NVIDIA 3D controller whose BAR1 is already >= 1 GiB |
| `top_start` / `top_end` | confine the layout to a range; 0 = the host bridge window. The one case where they are not optional: a BIOS that gave the box no 64-bit window at all leaves no range to read, so both have to be named together (`docs/TROUBLESHOOTING.md`) |
| `fit_auto` | 1 = give way from the smallest advertised BAR1, one supported size at a time, never below a floor; 0 = report no space instead |

## dracut

`initramfs-tools` is what was tested. On dracut the shim must still be in the
initramfs before NVIDIA (not verified here):

```bash
sudo install -D -m 0644 cmp_rebar_shim.ko /lib/modules/$(uname -r)/extra/cmp_rebar_shim.ko
sudo depmod -a
printf 'force_drivers+=" cmp_rebar_shim "\n' | sudo tee /etc/dracut.conf.d/90-cmp-rebar-shim.conf
sudo dracut -f
```

## Cold reboot, then verify

A power cycle (not a warm reboot) is required so the shim runs before NVIDIA. The
shim's `dmesg` lines must precede the `NVRM` lines. Then:

```bash
sudo ./scripts/check_boot_logs.sh   # log-only
sudo ./scripts/verify.sh            # BARs + real CUDA P2P
```

## Kernel updates

For each new kernel rebuild and reinstall, cmpunlocker first if you use `--p2p`:

```bash
make clean && make && sudo ./scripts/install.sh --mode=5
```

Use the same `--mode` and `--opt` set you installed with; `install.sh` prints the
modprobe line it is writing, and `--dry-run` shows it without touching anything.

Do not copy an old `.ko` - vermagic must match.

## Uninstall

```bash
sudo ./scripts/uninstall.sh
```

Removes the modprobe file, the initramfs entry and the `.ko`, and regenerates the
initramfs. The current BAR layout stays until reboot.

## Recovery

If the box hangs after an install: boot an older kernel from GRUB (its initramfs
has no shim); or boot a live USB, remove the shim from `/etc/initramfs-tools/modules`
and `/etc/modprobe.d/cmp-rebar-shim.conf`, and re-run `update-initramfs` in a chroot.
`nvidia-modprobe` may bypass `modprobe.blacklist=nvidia`, so the older-kernel path is
the reliable one.
