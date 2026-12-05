# cmp-rebar-shim

Out-of-tree Linux kernel module that re-lays the PCIe prefetchable windows in
front of NVIDIA CMP 170HX GPUs and gives each card a **64 GiB BAR1 + 32 MiB
BAR3 before `nvidia.ko` probes** - one module in the initramfs, no kernel
patch and no custom kernel image.

The windows are *packed*, not stacked. Because a 64-bit prefetchable BAR must start
on a boundary of its own size anyway, the BAR1s are laid back to back and each
card's BAR3 is tucked into the alignment gap its own BAR1 leaves empty - a BAR3
never sits between two BAR1s and never buys an alignment step of its own. Ranges
the firmware already gave somebody else are routed around, and every card asks for
the largest BAR1 *it* advertises - and a locked CMP, which advertises only the
size it happens to sit at, is sized from its framebuffer instead of being believed;
when the aperture disagrees the weakest card gives way first, never past a floor a
card cannot live below. Which cards are there, how
many and where they hang is worked out at load time, so the same module has been
used on 3x CMP 170HX and on a mixed tree of 2x A100 + 1x CMP 170HX.

Experimental; it rewrites PCI bridge windows and vendor GPU registers - see
[Safety and limitations](#safety-and-limitations). AI-assisted, validated on real hardware
([`docs/TESTED-CONFIG.md`](docs/TESTED-CONFIG.md)). Addresses, bus numbers,
sizes and flags in this repo are from one tested machine - examples, not
requirements. Not affiliated with NVIDIA. GPL-2.0.

## Problem

GPUs behind a PCIe switch (tested: PEX88096) are enumerated with a 64 MiB
BAR1. Resizing it means resizing every parent bridge window, and the stock
kernel cannot: bridge-window sizing ignores the 64 GiB BAR alignment, and the
root prefetchable window is never recomputed. The resize fails, so a driver
that *requires* the big BAR hangs at probe:

| Symptom | Cause |
|---|---|
| `NVRM: ... failed to execute Booter: status 0x65`, `RmInitAdapter failed!`, `nvidia-smi` stuck in `D` | [cmpunlocker](docs/CMPUNLOCKER.md) `--p2p` driver probed with a 64 MiB BAR1; GSP init failed |
| `cuDeviceCanAccessPeer()` = 0, `nvidia-smi topo -p2p` = `GNS` | driver kept the 64 MiB dynamic BAR1; P2P off |

A kernel patch would fix this at the source, but it means maintaining a custom
kernel per update - impossible on trimmed, prebuilt appliance kernels (fnOS /
飞牛OS, where this project started).

The shim reaches the same end state from outside: one module loaded from the
initramfs before the driver probes, using only the stock kernel's exported PCI
resource APIs. Afterwards each GPU has BAR1 = 64 GiB / BAR3 = 32 MiB, the
driver logs `NVRM: CMP BAR1: final size = 65536 MB`, and P2P is verified with
real 64 MiB `cuMemcpyPeer` transfers ([`tools/p2p_test.py`](tools/p2p_test.py)).

The shim does **not**: unlock the framebuffer, implement BAR1-P2P (both
cmpunlocker's job), or handle 32-bit BARs and non-prefetchable windows - the
PCFG register offsets are for the CMP 170HX (TU102) and need verifying on other
cards.

## Install (with cmpunlocker `--p2p`)

Install the shim **after** cmpunlocker (its installer rebuilds the initramfs).
At boot the shim must load before NVIDIA; the installer refuses if `nvidia` is
listed before it in `/etc/initramfs-tools/modules`.

```bash
# 1. cmpunlocker --p2p first (which repo, flag meanings: docs/CMPUNLOCKER.md)
cd /path/to/cmpunlocker
sudo ./install.sh --p2p --profile=8gb --no-passthrough --no-iommu

# 2. this shim
cd cmp-rebar-shim
make && make test                 # the module, plus the packer checked off hardware
sudo ./scripts/install.sh --mode=1   # the released path (what Config A boots)
sudo ./scripts/install.sh --mode=5   # ...or the packed layout: peer cards, or
                                     # an aperture too tight for the fixed window

# 3. cold reboot (power cycle, not a warm reboot)
# 4. verify
sudo ./scripts/verify.sh
```

Step 2 copies the `.ko` to `/lib/modules/$(uname -r)/extra/`, writes
`options cmp_rebar_shim mode=N commit=1` to `/etc/modprobe.d/`, appends the
module to `/etc/initramfs-tools/modules`, and runs `depmod` + `update-initramfs`.
`--mode=1` is the released behaviour (resize BAR1 through ReBAR, then let the
PCI core place everything inside the fixed 64 GiB top window), and it is what
the 3x-CMP box has been cold-booted with. `--mode=5` is the packer: the mixed
A100 + CMP box boots that layout, packed from the same algorithm, and the
refactored commit path itself is new - probe it with `mode=0` first.
`--opt KEY=VALUE` adds any other module parameter, repeatable, and is checked
against the `.ko` so a typo cannot cost you a boot. Everything the parameters
take is listed in [`etc/cmp-rebar-shim.conf`](etc/cmp-rebar-shim.conf). Manual
and dracut equivalents: [`docs/INSTALL.md`](docs/INSTALL.md).

If you installed the shim before cmpunlocker, re-run `sudo ./scripts/install.sh`
after it. If NVIDIA is already loaded with a 64 MiB BAR1, load the shim on the
*next* boot via the initramfs, not on top of the running driver.

## Try it first (no hardware writes)

```bash
make                                # the module, for the running kernel
make test                           # packer + scripts, off hardware, no root

sudo insmod ./cmp_rebar_shim.ko mode=0    # probe + the layout mode 5 would write
dmesg | tail -80
sudo rmmod cmp_rebar_shim
```

`mode=0` writes nothing at all, and it is the way to look at a machine nobody
has run this on before. The lines that decide whether to go on:

```text
cmp_rebar_shim: 3 target(s), 9 bridge window(s), host bridge window 0xe20000000-0x7fffffffff, usable 0xe20000000-0x7fffffffff
cmp_rebar_shim: keep 0x1000000000-0x1fffffffff out of the BARs (PCI Bus 0000:00:01.2, window none)
cmp_rebar_shim: packed top window 0x1ffe000000-0x7fffffffff (393248 MiB); BAR1 then BAR3 would need 655360 MiB, the BARs themselves are 327776 MiB
cmp_rebar_shim: 0000:05:00.0 BAR1 0x2000000000+131072 MiB BAR3 0x1ffe000000+32 MiB
```

The third line is the whole argument: the same three cards cost 384 GiB of
window packed, against 640 GiB laid out end to end. `0 target(s)` means the PCI
IDs did not match anything (`cmp_devices`/`peer_devices`), and `no layout fits
...` says the aperture disagrees ([`docs/TROUBLESHOOTING.md`](docs/TROUBLESHOOTING.md)).

Manual live commit, only when NVIDIA is unloaded:

```bash
sudo rmmod nvidia_uvm nvidia_drm nvidia_modeset nvidia 2>/dev/null || true
sudo insmod ./cmp_rebar_shim.ko mode=5 commit=1   # expect "REBAR ctrl now ..." + big BARs
sudo modprobe nvidia && sudo modprobe nvidia-uvm
```

If the shim fails, do not load NVIDIA - cold reboot.

## Verify

```bash
sudo ./scripts/check_boot_logs.sh   # log-only, no nvidia-smi
python3 tools/p2p_test.py           # real CUDA P2P copies
```

Healthy cold boot: `cmp_rebar_shim` lines appear **before** `NVRM`, then
`NVRM: CMP BAR1: final size = 65536 MB`. Your addresses differ; the **sizes**
and that order are what matter. `CMP BAR1: keeping stock size` is benign with
`RMForceStaticBar1=1` - the `final size` line is authoritative. Full expected
output: [`docs/VERIFY.md`](docs/VERIFY.md).

## How it works

On `mode=5 commit=1`, before root is mounted and NVIDIA probes, the shim:

1. finds the targets (`cmp_devices` / `peer_devices` / `peer_class`) and walks
   each one up to the host bridge, recording the bridge chain by pointer - bus
   numbers appear in the log, never in a decision;
2. reads each card's ReBAR capability, so the sizes it offers are the sizes the
   shim may use;
3. turns what the firmware left into constraints: the ranges another root port
   owns, the window of a switch port it does not reprogram, the prefetchable BAR
   of a device it does not move;
4. packs it all with `shim_plan.h`: BAR1s back to back on their own alignment
   boundaries, each BAR3 in the gap its own BAR1 leaves, largest first, first fit
   over the space that is actually free; when the aperture disagrees, the smallest
   advertised BAR1 gives way first, one supported size at a time, never below a
   card's floor;
5. re-checks the answer against the live resource tree, then per GPU forces D0,
   unlocks ReBAR over BAR0 MMIO (`CYA=0x30`, `BAR1_CONFIG=0x8000000a`), resizes
   BAR1/BAR3, writes the bridge windows and reads everything back; a failure
   part-way restores the old windows.

`mode=1` is the released behaviour: resize BAR1 through ReBAR, hand the sizes to
`pci_bus_assign_resources()` and let the PCI core place the BARs inside a top
window at the fixed 64 GiB start. It is kept so that the configuration that has
been running keeps running; the packer is not involved.

It only touches prefetchable windows and the cards it was told about, and does
not modify the kernel, distro modules, or the NVIDIA driver. Details:
[`docs/HOW-IT-WORKS.md`](docs/HOW-IT-WORKS.md).

## What the packing buys

```text
end to end, what firmware does                      window: 640 GiB

  0x2000000000  [BAR1 A100#1   128 GiB  ][BAR3]  . . .
  0x6000000000  [BAR1 A100#2   128 GiB  ][BAR3]  . . .
  0xc000000000  [BAR1 CMP       64 GiB  ][BAR3]  .
                each ". " is a whole alignment step paid for 32 MiB of BAR3

packed, mode 5                                      window: 384 GiB + 32 MiB

  0x1ffe000000  [BAR3]              <- the gap BAR1#1's own alignment leaves empty
  0x2000000000  [BAR1 A100#1  128 GiB]
  0x4000000000  [BAR1 A100#2  128 GiB][BAR3]     <- inside its own aligned slot
  0x6ffe000000  [BAR3]              <- the gap BAR1#3's own alignment leaves empty
  0x7000000000  [BAR1 CMP      64 GiB]
```

| Cards | End to end | Packed | The BARs really are |
|---|---:|---:|---:|
| 3x CMP 170HX, 64 GiB BAR1 | 384 GiB | 256 GiB + 32 MiB | 192 GiB + 96 MiB |
| 2x A100 + 1x CMP, 128/128/64 GiB BAR1 | 640 GiB | 384 GiB + 32 MiB | 320 GiB + 96 MiB |

Both rows come from the unit tests (`make test`) on the two trees this project has
been validated on, and `mode=0` prints the same two numbers for your machine.
Sizes are per card and read from the card: `bar1_gib=0` (default) means "the largest
BAR1 this card advertises", so an A100 next to a CMP next to something nobody has
added to the source yet needs no parameter. One answer is refused rather than
trusted: a CMP whose vendor lock is still closed reports exactly one BAR1 size, the
one it sits at (64 MB on the tested card, where unlocked it advertises eleven sizes
up to 64 GiB), which would be a card no driver can initialise - so the locked card is
sized from the framebuffer it has to map, its floor pins it there, and the committed
path unlocks it and asks it again, so the number that reaches hardware is the card's
own. When the aperture cannot hold what every
card asked for, the packer steps the *smallest* advertised BAR1 down first, one size
the card itself supports at a time - a CMP never goes below its framebuffer view
unless you say it may (`bar1_min_gib`), because a CMP with half a BAR1 is a card
whose driver cannot initialise. The whole layout is then re-derived and checked
before a single register is written.

## Layout (tested tree, `mode=1`)

Root prefetchable window `0xe40000000-0x7fffffffff`; the shim uses the top
window `0x1000000000-0x6fffffffff` (384 GiB), below the iGPU aperture at
`0x7fd0000000-0x7fe01fffff`.

| Bus | Window |
|---|---:|
| 01 / 02 | 384 GiB (top of the CMP switch) |
| 03 / 04 | 256 GiB (GPU 05/06 branch) |
| 07 / 08 | 128 GiB (GPU 09 branch) |
| 05 / 06 / 09 | 64 GiB + 32 MiB (one CMP each) |

Final BARs:

| GPU | BAR1 | BAR3 |
|---|---|---|
| `05:00.0` | `0x1000000000-0x1fffffffff` | `0x2000000000-0x2001ffffff` |
| `06:00.0` | `0x3000000000-0x3fffffffff` | `0x4000000000-0x4001ffffff` |
| `09:00.0` | `0x5000000000-0x5fffffffff` | `0x6000000000-0x6001ffffff` |

Validated on: 3x CMP 170HX (`10de:20c2`), PEX88096, fnOS `6.18.18.c1107-trim`
(x86_64, gcc 12.2.0), cmpunlocker `--p2p` `nvidia.ko` 610.57.04,
`amd_iommu=on iommu=pt pcie_aspm=off`. Full config and logs:
[`docs/TESTED-CONFIG.md`](docs/TESTED-CONFIG.md).

## Layout (mixed tree, `mode=5`)

2x A100 (`10de:20b5`, 128 GiB BAR1) + 1x CMP 170HX (`10de:20c2`, 64 GiB) behind
the same PEX88096, host bridge window `0xe20000000-0x7fffffffff`:

| Device | BAR1 | BAR3 |
|---|---|---|
| `05:00.0` (A100) | `0x2000000000-0x3fffffffff` | `0x1ffe000000-0x1fffffffff` |
| `06:00.0` (A100) | `0x4000000000-0x5fffffffff` | `0x6000000000-0x6001ffffff` |
| `09:00.0` (CMP) | `0x7000000000-0x7fffffffff` | `0x6ffe000000-0x6fffffffff` |

Every BAR1 is aligned to its own size and each is placed back to back with the
next, every BAR3 sits in the alignment gap its own BAR1 leaves rather than between
two BAR1s, and the top window is the 384 GiB + 32 MiB those six ranges actually
need. That box was configured with `bar1_gib=64 peer_bar1_gib=128`; leaving both at
0 - the default - takes 128 GiB and 64 GiB from the two cards' own ReBAR
advertisements and comes to the same layout with no size in the configuration.

## Safety and limitations

- Rewrites bridge windows and GPU BARs. A wrong topology, an occupied top
  window, or wrong PCFG offsets can hang the box until a cold reboot. Test on
  non-production hardware and keep a recovery path (older GRUB kernel, live
  USB, or removal from the initramfs).
- Run the probe (`mode=0`) first, on every box, before committing anything.
- Still hardware-specific: the CMP 170HX (TU102) PCFG offsets, and ReBAR must be
  implemented by the card. 32-bit BARs and non-prefetchable windows are out of
  scope; `mode=1` keeps its fixed 64 GiB start.
- A CMP's BAR1 comes out exactly the size of its framebuffer - 64 GiB for 64 GB,
  which is that card's own maximum - so a driver has no room to keep anything
  inside BAR1 for itself. A build that reaches the framebuffer through the BAR1
  *mailbox* does keep something there (512 MiB, in `kern_bus_gm107.c`), so its view
  ends up 512 MiB short of the memory it has to map and it refuses the card while
  every address in the log is correct. Cards with slack do not notice: an A100 takes
  128 GiB of BAR1 for 80 GiB of framebuffer. Nothing here can widen a BAR1 past what
  the card advertises; the fix is that 512 MiB becoming 2 MiB in the driver source
  ([`docs/HOW-IT-WORKS.md`](docs/HOW-IT-WORKS.md#a-bar1-exactly-the-size-of-the-framebuffer)).
- One host bridge: targets hanging off two root ports is refused, not handled.
- No DKMS - rebuild for each kernel update. Tested with `initramfs-tools`.

## Repo layout

```text
cmp_rebar_shim.c       module: discovery, constraints, hardware writes
shim_plan.h            the packer: pure address arithmetic, no kernel, no PCI
tests/test_plan.c      packer unit tests (host gcc, `make test`)
tests/test_scripts.sh  verify.sh checked against a box made of files
Makefile               kbuild wrapper; `make test`, `make check`
scripts/shim-common.sh sysfs/dmesg/modprobe helpers the checks share
scripts/install.sh     install module + modprobe options + initramfs
scripts/uninstall.sh   remove the above
scripts/check_boot_logs.sh  log-only boot diagnostics
scripts/verify.sh      BARs against the logged plan + CUDA P2P test
tools/p2p_test.py      CUDA P2P test (ctypes, no nvcc)
docs/                  install, ordering, internals, verify, troubleshooting
etc/                   the module parameters, documented
```

## Contributing

AI-assisted project; if it breaks on your setup, hand an AI assistant this repo
plus your logs (`dmesg`, `lspci -tv`, `/proc/iomem`, `mode=0` probe) to adapt it,
then open a PR with the diff and before/after logs. `make test` runs the packer
and the scripts off hardware, which is where an address-arithmetic bug belongs.
See [`CONTRIBUTING.md`](CONTRIBUTING.md) and [`CHANGELOG.md`](CHANGELOG.md).

## License

GPL-2.0 - see [`LICENSE`](LICENSE). NVIDIA, CMP and related marks are
trademarks of NVIDIA Corporation; this project is not affiliated with or
endorsed by NVIDIA.
