# Tested configuration

Two machines. The values below are what those boxes do, not a standard: your bus
numbers, addresses, free space, kernel, flags and BIOS layout will differ.

| | Config A | Config B |
|---|---|---|
| Cards | 3x CMP 170HX | 2x A100 + 1x CMP 170HX |
| Mode at boot | `mode=1 commit=1` | `mode=5 commit=1` |
| Top window | `0x1000000000-0x6fffffffff` (384 GiB, fixed start) | `0x1ffe000000-0x7fffffffff` (384 GiB + 32 MiB, packed) |
| Verified | cold boot + CUDA P2P all pairs | cold boot + CUDA P2P all pairs |

Both were validated with 0.1.x. Config A runs the `mode=1` path, which the
refactor left untouched. Config B runs `mode=5`, whose 0.1.x form placed the
BARs from a hand-written address table; the packer added in 0.2.0 reproduces
that exact layout for that tree ([`tests/test_plan.c`](../tests/test_plan.c)'s
`test_prod_box_constrained` is that tree, with the real reserved ranges). The
refactored module has been compiled and probed (`mode=0`) on that box, not
committed from - see the note at the bottom.

## Hardware (Config A)

| Item | Value |
|---|---|
| GPUs | 3x NVIDIA CMP 170HX (`10de:20c2`), 64 GB framebuffer unlock |
| PCIe switch | Broadcom PEX88096 |
| Root port | AMD `00:01.1` |
| GPU BDFs | `05:00.0`, `06:00.0`, `09:00.0` |

## Software

Same for both boxes unless noted.

| Item | Value |
|---|---|
| OS | fnOS (Debian-based) |
| Kernel | `6.18.18.c1107-trim` x86_64 |
| Compiler | gcc 12.2.0 (Debian 12.2.0-14) |
| NVIDIA driver | cmpunlocker `--p2p` build, 610.57.04 |
| cmpunlocker `--p2p` flags | `--p2p --profile=8gb --no-passthrough --no-iommu` |
| IOMMU | `amd_iommu=on iommu=pt` |
| Other cmdline | `pcie_aspm=off`, `modprobe.blacklist=pcspkr` (unrelated) |
| initramfs | `initramfs-tools` |
| shim version | 0.1.2 (boot logs below captured on 0.1.1; the successful commit path is identical) |

## NVIDIA registry dwords

```text
EnableResizableBar: 1
RegistryDwords: "RmForceEnableGen2=1;RMPcieLinkSpeed=0x1;RMForceStaticBar1=1;RMPcieP2PType=1"
```

`/etc/modprobe.d/cmp-pcie-gen2.conf`:

```ini
options nvidia NVreg_RegistryDwords="RmForceEnableGen2=1;RMPcieLinkSpeed=0x1;RMForceStaticBar1=1;RMPcieP2PType=1"
```

`/etc/modprobe.d/cmp-rebar-shim.conf`, Config A:

```ini
options cmp_rebar_shim mode=1 commit=1
```

Config B:

```ini
options cmp_rebar_shim mode=5 commit=1 peer_devices=20b5 bar1_gib=64 peer_bar1_gib=128
```

That is what the box was booted with, sizes named explicitly. With today's
defaults the same layout comes out of

```ini
options cmp_rebar_shim mode=5 commit=1 peer_devices=20b5
```

because `bar1_gib` and `peer_bar1_gib` are both 0: the CMP is asked for the 64 GiB
and each A100 for the 128 GiB their own ReBAR capability advertises. Naming sizes
is now the override, not the requirement.

## Window layout (Config A, `mode=1`)

Root prefetchable window: `0xe40000000-0x7fffffffff`. The iGPU aperture
`0x7fd0000000-0x7fe01fffff` is already occupied.

| Switch bus | Planned size | Notes |
|---|---:|---|
| 01 / 02 | 384 GiB | top of the CMP switch |
| 03 / 04 | 256 GiB | GPU 05/06 branch |
| 07 / 08 | 128 GiB | GPU 09 branch |
| 05 / 06 / 09 | 64 GiB + 32 MiB | one CMP per bus |

Top window: `0x1000000000-0x6fffffffff` (384 GiB, 64 GiB aligned).

Final BARs:

| GPU | BAR1 | BAR3 |
|---|---|---|
| `05:00.0` | `0x1000000000-0x1fffffffff` | `0x2000000000-0x2001ffffff` |
| `06:00.0` | `0x3000000000-0x3fffffffff` | `0x4000000000-0x4001ffffff` |
| `09:00.0` | `0x5000000000-0x5fffffffff` | `0x6000000000-0x6001ffffff` |

Flags: `0x14220c` (`MEM | PREFETCH | MEM_64 | SIZEALIGN`, plus the resource
flags set by the PCI core).

## Hardware (Config B)

| Item | Value |
|---|---|
| Cards | 2x NVIDIA A100 80GB (`10de:20b5`) + 1x NVIDIA CMP 170HX (`10de:20c2`) |
| PCIe switch | Broadcom PEX880xx, same tree as Config A |
| Root port | AMD `00:01.1` (AMD Renoir/Cezanne host bridge) |
| GPU BDFs | `05:00.0`, `06:00.0` (A100), `09:00.0` (CMP) |
| BAR1 requested | 128 GiB / 128 GiB / 64 GiB (`peer_bar1_gib=128 bar1_gib=64`; both default to 0 now, which reads those two numbers out of the cards' own ReBAR masks) |
| ReBAR capability | 12 sizes on the A100s, 11 on the CMP (`mask 0x1ffc0`) |

## Layout (Config B, `mode=5`)

Root prefetchable window `0xe20000000-0x7fffffffff` - the host bridge gets
roughly 56 GiB to 1 TiB, with the iGPU aperture below it and a sibling root
port's own window (`0x1000000000-0x1fffffffff`) inside it. Four ranges are
recorded as keep-out constraints from the probe log, including that sibling
window and the firmware's 32-bit prefetchable window at `0x9c000000`; the
switch port `02:04.0` is deliberately not in the tree, so its window is folded
into bus 02's rather than recomputed.

| Device | BAR1 | BAR3 |
|---|---|---|
| `05:00.0` (A100) | `0x2000000000-0x3fffffffff` | `0x1ffe000000-0x1fffffffff` |
| `06:00.0` (A100) | `0x4000000000-0x5fffffffff` | `0x6000000000-0x6001ffffff` |
| `09:00.0` (CMP) | `0x7000000000-0x7fffffffff` | `0x6ffe000000-0x6fffffffff` |

Top window `0x1ffe000000-0x7fffffffff` = 384 GiB + 32 MiB, where laying BAR3
out end to end would need 640 GiB; the BARs themselves are 320 GiB + 96 MiB.
Every BAR1 is aligned to its own size, and each BAR3 sits in the gap its own
BAR1 leaves - that difference is what made this box possible at all.

### The same plan with no size named anywhere

`mode=0` on the live box, module parameters at their defaults, and the machine
in the state a cold boot leaves it - nobody had unlocked anything that boot, and
no size was named anywhere:

```text
cmp_rebar_shim: 0000:09:00.0: BAR1 sizes unreadable, its ReBAR capability is locked (mask 0x40): this 65536 MiB is the size its framebuffer needs, not an answer from the card. The committed path unlocks it and asks it again
cmp_rebar_shim: target 0000:05:00.0 peer: want BAR1 131072 MiB (the card's own maximum), floor 0 MiB (none: down to the bottom of its ladder), BAR3 32 MiB, bus idx pending
cmp_rebar_shim: target 0000:09:00.0 cmp: want BAR1 65536 MiB (the card's own maximum), floor 65536 MiB, BAR3 32 MiB, bus idx pending
cmp_rebar_shim: ask bus idx 8 for 65536 MiB BAR1 + 32 MiB BAR3, 2 size(s) 65536 MiB..64 MiB, asked for #0, floor 65536 MiB
cmp_rebar_shim: ask bus idx 4 for 131072 MiB BAR1 + 32 MiB BAR3, 12 size(s) 131072 MiB..64 MiB, asked for #0, floor 64 MiB
cmp_rebar_shim: packed top window 0x1ffe000000-0x7fffffffff (393248 MiB); BAR1 then BAR3 would need 655360 MiB, the BARs themselves are 327776 MiB
```

Each A100 read its own maximum out of its ReBAR capability, every card was
`asked for #0` (nothing shrunk), the CMP's floor was its own 64 GiB while the
peers could go to the bottom of their ladders, and the window that came out is
the one in the table above. A `floor 0 MiB` on a peer means no floor of its own,
which the `ask` line spells out as its ladder's bottom.

The line about the locked capability is why that floor matters. A CMP whose
vendor lock is closed reports exactly one BAR1 size, the one it is sitting at -
`64MB` on this box, where the same card once unlocked advertises eleven sizes up
to 64 GiB. Believing that answer would have laid the card out at 64 MiB, a BAR1
its driver cannot initialise against, so the shim refuses it and uses the size
the framebuffer needs, with the floor pinning it there. The committed path
unlocks the card first and then asks it for real, which is also why a `2 size(s)`
ladder in a dry run and an `11 size(s)` ladder after a committed boot are the
same card in two states, not a change of hardware.

Two things this probe does *not* prove: it is a dry run, so no register was
written, and the machine's tree was still in the firmware's arrangement at the
time, so nothing had to be kept out (`0 range(s) to keep out`). The four
keep-out ranges of the table above are the state this box is normally booted
in, and that case is what `tests/test_plan.c` drives.

## Boot log (Config A, trimmed)

```text
[    5.234229] cmp_rebar_shim: loading out-of-tree module taints kernel.
[    5.234444] cmp_rebar_shim: apply commit=1 top bus 01 bridge 0000:00:01.1
[    5.234449] cmp_rebar_shim: root window 0xe40000000-0x7fffffffff, top needs 0x6000000000
...
[    5.234490] cmp_rebar_shim: top allocation test: ret=0 0x1000000000-0x6fffffffff
[    5.260249] cmp_rebar_shim: 0000:05:00.0: REBAR cap locked (0x400), unlocking
[    5.260257] cmp_rebar_shim: 0000:05:00.0: REBAR ctrl now 0x1001 (size=16)
[    5.288244] cmp_rebar_shim: 0000:06:00.0: REBAR cap locked (0x400), unlocking
[    5.288251] cmp_rebar_shim: 0000:06:00.0: REBAR ctrl now 0x1001 (size=16)
[    5.312244] cmp_rebar_shim: 0000:09:00.0: REBAR cap locked (0x400), unlocking
[    5.312251] cmp_rebar_shim: 0000:09:00.0: REBAR ctrl now 0x1001 (size=16)
[    5.312270] cmp_rebar_shim: top insert 0x1000000000-0x6fffffffff -> 0
[    5.312391] cmp_rebar_shim: pci_bus_assign_resources done
[    5.444273] cmp_rebar_shim: bridge registers written
[    5.444284] cmp_rebar_shim: verify 0000:05:00.0 BAR1 0x1000000000-0x1fffffffff len=0x1000000000 flags=0x14220c BAR3 0x2000000000-0x2001ffffff len=0x2000000
[    5.444290] cmp_rebar_shim: verify 0000:06:00.0 BAR1 0x3000000000-0x3fffffffff len=0x1000000000 flags=0x14220c BAR3 0x4000000000-0x4001ffffff len=0x2000000
[    5.444297] cmp_rebar_shim: verify 0000:09:00.0 BAR1 0x5000000000-0x5fffffffff len=0x1000000000 flags=0x14220c BAR3 0x6000000000-0x6001ffffff len=0x2000000
...
[   14.590864] NVRM: GPU2 kgspExecuteBooterLoad_TU102: failed to execute Booter Load: 0xffff
[   15.063670] NVRM: GPU2 kgspBootstrap_TU102: SEC2_DEBUG: normal BooterLoad status=0x0
[   15.632899] NVRM: GPU2 _kgspInitGpuProperties: SEC2_DEBUG: static-info BEFORE: fb_length=0x1000000000 numRegions=5
[   15.827526] NVRM: GPU2 RmInitAdapter: SEC2_DEBUG: late PMA extension status=0x0
```

Note the **order**: shim at ~5 s, NVIDIA at ~14 s. The early GPU2 booter retries
are normal; the final `normal BooterLoad status=0x0` and `RmInitAdapter`
completion are what matter.

## P2P transfer result (Config A)

`python3 tools/p2p_test.py`:

```text
CUDA devices: 3
  dev 0: NVIDIA CMP 170HX         0000:05:00.0  64910 MiB
  dev 1: NVIDIA CMP 170HX         0000:06:00.0  64910 MiB
  dev 2: NVIDIA CMP 170HX         0000:09:00.0  64910 MiB
self-check (each device holds its own pattern):
  dev 0: OK
  dev 1: OK
  dev 2: OK
pair 0 -> 1: PASS  64 MiB copied and verified
pair 0 -> 2: PASS  64 MiB copied and verified
pair 1 -> 0: PASS  64 MiB copied and verified
pair 1 -> 2: PASS  64 MiB copied and verified
pair 2 -> 0: PASS  64 MiB copied and verified
pair 2 -> 1: PASS  64 MiB copied and verified
RESULT: PASS
```

`nvidia-smi topo -p2p r` and `-p2p w` report `OK` for all pairs.
`nvidia-smi topo -m` reports `PIX` between GPU0/GPU1 and `PXB` between GPU0/1 and
GPU2.

Config B was checked the same way: 3 CUDA devices (2x A100 80GB + 1x CMP 170HX),
`tools/p2p_test.py` passes all six ordered pairs.

## Notes

- What is *not* hardware-tested: the 0.2.0 module code. The packer reproduces
  Config B's validated addresses and `make test` checks that, but the refactor
  has only been compiled and probed (`mode=0`) on the box, never committed from.
  `mode=1` on Config A is the released, boot-validated path.
- The driver logs `CMP BAR1: keeping stock size ... set NVreg_EnableResizableBar=1
  to resize` even with `EnableResizableBar: 1`; with `RMForceStaticBar1=1` it
  keeps the shim's 64 GiB static window. The `final size = 65536 MB` line is
  authoritative.
- The tested initramfs did **not** include `nvidia.ko`; NVIDIA was loaded by udev
  after root. Verify this on your system (`lsinitramfs` / `lsinitrd`).
- The shim's `REBAR cap locked (0x400), unlocking` line appears only on a cold
  boot (or after the GPU has lost power); after the NVIDIA driver has run, the
  capability is already unlocked and the line is omitted.
