# How it works

## Topology (tested)

```text
00:01.1  AMD root port                 (bus 01-15)
 01:00.0  PEX88096 upstream port       (bus 02-15)
  02:00.0  downstream port             (bus 03-06)
   03:00.0  downstream port            (bus 04-06)
    04:00.0 -> 05:00.0  CMP 170HX (GPU0)
    04:10.0 -> 06:00.0  CMP 170HX (GPU1)
  02:04.0  downstream port             (bus 07-0a)
   07:00.0  downstream port            (bus 08-0a)
    08:00.0 -> 09:00.0  CMP 170HX (GPU2)
    08:10.0 -> 0a:00.0  NVMe (untouched)
```

Nothing walks this tree by bus number: the shim finds its targets by vendor/device
ID (`cmp_devices`, `peer_devices`, `peer_class`) and walks each one up to the host
bridge. The sizes come from parameters (`bar1_gib`, `peer_bar1_gib`, `bar3_mib`)
and from each card's own ReBAR capability. The NVMe is safe twice over: the shim
only re-lays *prefetchable* windows, and it records a device it does not move as a
range its BARs must avoid.

## Why the stock kernel cannot do it

A 64 GB framebuffer needs a 64 GiB BAR1, covered by every parent bridge window and
contained in the root prefetchable window. `pci_resize_resource()` is not enough:

- bridge-window sizing under-counts a 64 GiB BAR aligned at 64 GiB (the
  `size += max(r_size, align)` issue); the shim uses `ALIGN(child_size, align)`;
- `pbus_reassign_bridge_resources()` recomputes child windows but never re-runs the
  root-window allocation, so an undersized top window fails with `-ENOSPC`;
- in 6.18, once a bridge resource has a parent, `pbus_size_mem()` returns early -
  useful here, since after the shim sizes the windows the kernel writes the
  registers without overwriting the chosen sizes.

So the shim does the root allocation and bridge sizing itself. `mode=5` also picks
the addresses; `mode=1` hands the sizes to `pci_bus_assign_resources()` and lets
the core place them.

## The alignment bill

A 64-bit prefetchable BAR must start at an address aligned to its own size, and a
bridge window must contain everything behind it. Putting BAR3 end to end behind
BAR1 therefore costs **two** alignment steps per card:

```text
BAR1 128 GiB, BAR3 32 MiB, end to end   ->  the next BAR1 has to start on the next
                                             128 GiB boundary: 256 GiB of window
                                             for 128 GiB + 32 MiB of BAR
```

Servers can afford that; a consumer host bridge frequently cannot, and the resize
fails with the aperture two alignment steps short. The packer instead puts BAR3
*below* its BAR1, into the gap that BAR1's own alignment leaves empty anyway, so
the pair costs one step. It places the largest BAR1 first (best-fit-decreasing,
which is the right order for alignment-constrained placement), and if the aperture
still disagrees it walks a card's BAR1 down the sizes that card's ReBAR capability
advertises - largest card first - rather than giving up.

| Cards | End to end | Packed |
|---|---:|---:|
| 3x CMP, 64 GiB BAR1 | 384 GiB | 256 GiB + 32 MiB |
| 2x A100 + 1x CMP, 128/128/64 GiB | 640 GiB | 384 GiB + 32 MiB |

## The packer (`shim_plan.h`)

Pure arithmetic: no `pci_dev`, no kernel headers, no I/O, which is why
[`tests/test_plan.c`](../tests/test_plan.c) can check it on a laptop. The module
collects the topology, calls `shim_pack_fit()`, and writes what comes back.

Input is a bus table (parents before children, index 0 is the top window), one
`shim_dev_req` per endpoint (which bus it sits on, the BAR sizes it wants, the size
ladder it supports), and constraints:

| Constraint | Meaning |
|---|---|
| `hold{bus, range}` | a range that one specific window we program has to contain |
| `foreign{bus, range}` | somebody else's range; no BAR may touch it, and only the window at `bus` (or its ancestors) may cover it. `bus = -1` means no window of ours may cover it at all |
| `foreign{..., must_cover}` | in addition, the window at `bus` and everything above it must keep reaching over it - how a bridge subtree we do not reprogram survives |
| `outside{range}` | no window may touch this; it also splits the candidate space |

`shim_pack()` makes one first-fit attempt inside a block: BAR3 below BAR1 where the
gap fits it, the cursor stepping past whatever is in the way, each placed pair
folded into its leaf window and every ancestor. `shim_pack_fit()` wraps that: it
splits the aperture into blocks on the ranges no window may cover, tries the blocks
lowest-first, and shrinks along the way. `shim_plan_validate()` re-checks the answer
from scratch - alignment, containment, granularity, no BAR on a foreign range, no
two unrelated windows overlapping - and the module refuses to write hardware unless
it passes. The error codes are positive on purpose, so that they mean the same thing
in userspace and in the kernel: `SHIM_EINVAL` is an inconsistent request or plan
(our bug), `SHIM_ENOSPC` is a well formed request with no room.

What the module feeds it is where the bugs hide, and three rules came out of the
production probe log rather than out of the hardware:

- A sibling root port's prefetchable window is `foreign` with `bus = -1`. Treating
  it as merely "keep the BARs off it" was not enough: the first-fit pass placed
  BARs on both sides of it, and the window in front of them then decoded somebody
  else's addresses. It splits the candidate space instead.
- The prefetch window of a switch port we do not reprogram is `must_cover`, so the
  window for *that* bus keeps covering it. Folding it only into the top window
  passes validation and still breaks the device below.
- A range outside the aperture the module may use is not a constraint at all.
  Requiring a window to reach over a 32-bit prefetch window at `0x9c000000` when the
  aperture starts at `0xe20000000` turns a workable box into `ENOSPC`. `add_avoid()`
  drops what cannot be touched and warns about what sticks out.

## `mode=5`: collect, pack, pin

1. `collect_tree()` finds the targets, walks each to the host bridge (refusing two
   host bridges), records the bridge chain in `bus[]`/`parent[]`, and reads each
   card's ReBAR capability into a size ladder with the requested size first
   (`target_ladder()`). It logs the tree it found: one `bus %02x idx %d parent %d`
   line per bridge, one line per target.
2. `plan_bridges()` builds the constraints from the live resource tree, as above.
3. `shim_pack_fit()` answers. On `SHIM_ENOSPC` the log says what it was worth
   trying: each card's ladder, what the BARs would weigh at the bottom of every
   ladder, and the widest block the reserved ranges leave (`shim_largest_gap()`).
4. `print_plan()` logs the top window, every bridge window and every BAR pair, next
   to what end-to-end placement would have cost (`naive_span()`) - that line is what
   `scripts/verify.sh` compares the hardware against.
5. `check_plan()` re-derives the plan against the live tree: BARs inside their leaf
   window, leaf windows inside their parent, everything inside the host bridge
   window and inside `top_start`/`top_end`, windows 1 MiB granular
   (`SHIM_WIN_GRAN`, what the bridge registers can express).
6. `refuse_bound()` stops if a target's driver is still bound, unless `force=1`.

The writes after that, in order, with `stage` recording how far it got:

7. force D0 and clear memory decode (`gpu_decode`), settle 20 ms;
8. `resize_target()`: the ReBAR control write, then the BAR size fields;
9. save each bridge window into `old_win[]` children-first and `release_resource()`
   them, `pci_release_resource()` the planned BARs;
10. set each planned window and `request_resource()` it, parents first (the top one
    under the host bridge's resource);
11. `pin_resource()` each BAR inside its own leaf window;
12. re-lay the 32-bit BAR0 window (`apply_mem_layout()`) when the cards came up
    without one, i.e. at boot rather than on a live tree;
13. `pci_bus_assign_resources()`, so the core claims anything still unassigned - it
    is told nothing about the addresses chosen here, which is why everything above
    has to be consistent before it runs;
14. `pin_bar_pair()` writes each BAR pair into config space and **reads it back**;
    `write_bridge_pref_window()` / `write_bridge_mem_window()` program the window
    registers (the memory ones by hand, because the core skips the register write
    for a window that still has a parent);
15. decode on, log `verify <bdf> BAR1 ... BAR3 ... cmd`, and `check_bridge_windows()`
    confirms the window registers say what the plan said.

A failure from step 9 on lands on `restore_windows()` through `stage`, rather than
on a subtree that decodes nothing.

`mode=0` runs steps 1-5 without the writes and logs the plan it would have written.
That is the whole point of `mode=0`: you see the addresses on a machine nobody has
tried before, before anything can go wrong.

## `mode=1`: the released path

`apply()` finds a CMP, walks to the bus under the root port, totals the prefetch
size with `bus_pref_size()`, checks that the **exact fixed range** starting at
`CMP_TOP_START` (64 GiB) is free under the root window, resizes the BARs through
ReBAR, sets each bridge's size with `set_sizes_walk()`, inserts the top window and
calls `pci_bus_assign_resources()` / `pci_assign_unassigned_bridge_resources()`,
then programs the bridge registers. The A100 branch additionally re-lays the 32-bit
(non-prefetchable) window, because the firmware's 35 MiB window is already full of
CMP/NVMe/NIC BARs and two 16 MiB BAR0s do not fit - see `CMP_MEM_TOP_START` and
`dump_mem_plan()`.

This path keeps its hard-coded top-window start deliberately: it is what the
original release was validated with, and `mode=5` is where the general layout lives.

## The NVIDIA side

The `--p2p` build sets `RMForceStaticBar1=1` (treat BAR1 as static) and
`RMPcieP2PType=1` (enable BAR1-P2P). With the shim BAR1 is already the right size,
so the driver's own resize is skipped and it logs `keeping stock size` /
`final size = 65536 MB`. `tools/p2p_test.py` then verifies real `cuMemcpyPeer`
transfers.

## Constants

```c
#define CMP_PCFG_OFFSET      0x88000  /* BAR0 offset */
#define CMP_CYA_RESIZE_BAR1  0x724
#define CMP_BAR1_CONFIG      0xDCC
#define CMP_REBAR_CAP_BAR1   0xBBC
#define CMP_REBAR_CTRL_BAR1  0xBC0
```

ReBAR control size field = `(ctrl >> 8) & 0x3f`; 16 = 2^16 MiB = 64 GiB. These
offsets and sizes are validated values for the CMP 170HX (TU102) - verify against
your card before adapting. `rebar_ctrl_off` overrides the control offset if your
capability layout differs.

## Source map

| Function | Purpose |
|---|---|
| `is_cmp` / `is_peer` / `is_target` | match `cmp_devices` / `peer_devices` / `peer_class` |
| `target_ladder` | a card's ReBAR sizes, requested size first |
| `collect_tree` | walk targets to the host bridge, record the chain, log the tree |
| `plan_bridges` / `add_avoid` | turn the live resource tree into constraints |
| `shim_pack_fit` / `shim_plan_validate` | the layout, and its independent re-check |
| `print_plan` / `naive_span` / `asked_bytes` | log the plan next to what end to end cost |
| `check_plan` | re-derive the plan against the live tree, before any write |
| `refuse_bound` | a target whose driver is bound stays untouched (`force=1`) |
| `prepare_gpu` / `enable_gpu` / `gpu_decode` | D0, decode off and on, unlock |
| `unlock_rebar` / `resize_target` | PCFG unlock, ReBAR control and BAR size fields |
| `pin_one_bar` / `pin_bar_pair` | write a BAR pair into config space, read it back |
| `pin_resource` / `restore_windows` | re-parent resources; put the old windows back on failure |
| `write_bridge_pref_window` / `write_bridge_mem_window` | program the window registers |
| `check_bridge_windows` | confirm the registers after the writes |
| `apply` | `mode=1`: released fixed-window path + PCI core allocation |
| `apply5` | `mode=5`: pack, check, pin |
| `probe_one` / `resource_test` | `mode=0` / `mode=2` |

## Checking it without hardware

`make test` builds [`tests/test_plan.c`](../tests/test_plan.c) with the host
compiler and runs the packer against both validated trees, a fragmented aperture, a
shared bus, two GPUs behind one port, an unmoved sibling port, and the cases that
must *not* produce a plan. [`tests/test_scripts.sh`](../tests/test_scripts.sh)
builds a whole machine out of directories (fake sysfs, fake dmesg, fake module
parameters) and checks `verify.sh` against it, including that each failure mode
fails with the message that names it. The environment overrides in
`scripts/shim-common.sh` (`CMP_REBAR_SYSFS_DEVS`, `CMP_REBAR_PARAMS`,
`CMP_REBAR_DMESG`, `CMP_REBAR_NVIDIA_PARAMS`, `CMP_REBAR_LSPCI`) are what make that
possible, and are useful on their own when you want to replay a machine's logs.
