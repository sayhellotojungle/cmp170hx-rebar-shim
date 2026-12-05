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
bridge window has to contain everything behind it. Two rules follow from that, and
the whole saving of this project comes from applying them in the right order:

1. **The BAR1s go back to back.** Because a BAR1 is placed on a boundary of its
   own size, the space between one BAR1's end and the next boundary is the *only*
   free space the aperture has, and the next BAR1 has to wait for that boundary
   anyway. Nothing else may stand in that queue.
2. **A BAR3 never stands in it.** A card's 32 MiB BAR3 goes into the alignment gap
   that its *own* BAR1 leaves empty - below the BAR1 when the gap can hold it,
   otherwise immediately above - so the pair costs one alignment step instead of
   two, and the following card's BAR1 still lands on the next boundary.

Firmware, and the stock allocator, do the opposite: BAR3 lands behind BAR1 and the
next card's BAR1 has to step over it, which pays a full alignment step for 32 MiB.
The same three cards from the validated mixed box, both ways:

```text
end to end (what the kernel's ordering costs)          window: 640 GiB

  0x2000000000  [BAR1 A100#1   128 GiB  ][BAR3]  . . .
  0x6000000000  [BAR1 A100#2   128 GiB  ][BAR3]  . . .
  0xc000000000  [BAR1 CMP       64 GiB  ][BAR3]  .
                each gap below a BAR1 is paid for by the BAR above it

packed (what mode 5 writes)                     window: 384 GiB + 32 MiB

  0x1ffe000000  [BAR3]              <- the gap BAR1#1's 128 GiB alignment leaves
  0x2000000000  [BAR1 A100#1  128 GiB]
  0x4000000000  [BAR1 A100#2  128 GiB][BAR3]        <- in its own slot, above BAR1
  0x6ffe000000  [BAR3]              <- the gap BAR1#3's 64 GiB alignment leaves
  0x7000000000  [BAR1 CMP      64 GiB]
```

| Cards | End to end | Packed | The BARs really are |
|---|---:|---:|---:|
| 3x CMP, 64 GiB BAR1 | 384 GiB | 256 GiB + 32 MiB | 192 GiB + 96 MiB |
| 2x A100 + 1x CMP, 128/128/64 GiB | 640 GiB | 384 GiB + 32 MiB | 320 GiB + 96 MiB |

Servers have aperture to spare for the first row of each pair; a consumer host
bridge often has neither the space nor the alignment, and the resize fails with the
aperture two alignment steps short. `mode=0` prints both numbers on any machine, so
you can see the bill before buying it.

## Who gets how much

Nothing in the module knows that a CMP "is" 64 GiB or an A100 "is" 128 GiB:

- **Every card asks for its own maximum.** `bar1_gib=0` and `peer_bar1_gib=0` (the
  defaults) mean "the largest BAR1 size *this* card advertises in its ReBAR
  capability", read per device at load time, so a tree of different models needs no
  size per model. A number named on the command line overrides, per class.
- **A CMP that is still locked is not believed.** Closed behind its vendor lock the
  card answers with one size, the one it happens to sit at - `64MB` where the same
  card unlocked advertises eleven sizes up to 64 GiB, both readings measured on the
  tested box with the module having written nothing. Taking the locked answer
  literally lays a card out at 64 MiB, so `rebar_answer_locked()` refuses it (a
  single-entry mask on a CMP whose PCFG capability does not show the lock open, and
  a mask that cannot be inspected at all is refused too, because guessing wrong
  that way costs the machine its GPU) and the card is sized from the framebuffer it
  has to map instead. The committed path unlocks the card and asks it again, so the
  number that ends up in hardware is the card's own; a dry run cannot unlock
  anything and says in the log whose number it is showing. That floor is also the
  smallest BAR1 a CMP can be given, so on a card whose own maximum equals its
  framebuffer - a 64 GB CMP at 64 GiB - the shim hands out a BAR1 with nothing to
  spare, which one driver mode cannot use: see "A BAR1 exactly the size of the
  framebuffer" below.
- **When the aperture disagrees, the weakest BAR gives way first.** The packer
  starts with every card at the size it asked for; on `ENOSPC` it steps down *one*
  card - the one with the smallest advertised BAR1 (ties settled by the later
  enumeration slot) - by one supported size, and retries. The biggest card is
  therefore the last to lose anything, which is the shape of a box where the A100
  earning its 128 GiB matters more than a peer keeping all of its 32.
- **A card can be pinned.** A CMP's BAR1 is the window onto its framebuffer: half
  of it is a card whose driver cannot initialise, so a CMP's floor is its own ask
  and the packer routes *around* it rather than making it useless. Peers, whose big
  BAR1 only buys P2P bandwidth, have no floor beyond the card's own minimum.
  `bar1_min_gib` / `peer_bar1_min_gib` move either.
- **Every candidate block is tried at every step.** A plan that keeps the full sizes
  in a higher block beats a degraded plan that fits lower down; "gave up the least"
  is the ordering, and the lowest address only breaks the tie.
- `fit_auto=0` disables the descent entirely: the module reports that the request
  does not fit instead of quietly resizing a card.
- Whatever comes back is re-checked before a register is touched, including that no
  card landed below its floor (`check_plan()`).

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

`shim_pack()` makes one first-fit attempt inside a block: the BAR1s in order of
size, largest first, each on its own alignment boundary; BAR3 below its BAR1 where
the alignment gap fits it and otherwise immediately above, so a BAR3 is never
between two BAR1s; the cursor stepping past whatever is in the way; each placed
pair folded into its leaf window and every ancestor.

`shim_pack_fit()` wraps that with the two searches. Outside, the aperture is split
into blocks on the ranges no window may cover; inside, the size vector walks down
the ladders in order of preference (`shim_shrink_next()`: the smallest advertised
BAR1 first, never past `shim_floor_index()`, the card's floor). At each step *every*
block is tried, lowest first, so the first plan that comes back is the one that gave
up the least, and the lowest address only breaks a tie. A block whose usable span is
smaller than the BARs total is skipped without packing it at all.

`shim_plan_validate()` re-checks the answer from scratch - alignment, containment,
granularity, no BAR on a foreign range, no two unrelated windows overlapping - and
the module refuses to write hardware unless it passes; `check_plan()` in the module
additionally refuses a card below its floor. The error codes are positive on
purpose, so that they mean the same thing in userspace and in the kernel:
`SHIM_EINVAL` is an inconsistent request or plan (our bug), `SHIM_ENOSPC` is a well
formed request with no room.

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
   `pick_aperture()` then decides what range any of it may live in. The normal
   answer is the window the host bridge gave the top bridge, read through that
   window's `parent` pointer, because that is the range the firmware said the
   chipset decodes. When the pointer is missing the root bus's own prefetchable
   resource still says the same thing, so it is used and the log says so; when the
   BIOS gave the box no 64-bit window at all (Above 4G Decoding off, MMIOH too
   small) there is nothing in the kernel to read that from, and the range has to be
   named with `top_start=` and `top_end=` together - that range is claimed from
   `iomem_resource` first, so it cannot sit on RAM or another driver's region, but
   whether the chipset decodes it stays the operator's claim, and the log says that
   too. Refusing here used to take the module down with it, which left no
   `/sys/module/cmp_rebar_shim/parameters` for `scripts/verify.sh` to read; it now
   stays loaded and says what it could not do.
2. `plan_bridges()` builds the constraints from the live resource tree, as above.
   With an operator-named range there is no host bridge resource to walk for the
   other root ports' windows, so nothing but the warning keeps them out.
3. `shim_pack_fit()` answers. On `SHIM_ENOSPC` the log says what it was worth
   trying: each card's ladder, what the BARs would weigh at the bottom of every
   ladder, and the widest block the reserved ranges leave (`shim_largest_gap()`).
4. `print_plan()` logs the top window, every bridge window and every BAR pair, next
   to what end-to-end placement would have cost (`naive_span()`) - that line is what
   `scripts/verify.sh` compares the hardware against.
5. `check_plan()` re-derives the plan against the live tree: BARs inside their leaf
   window, leaf windows inside their parent, everything inside the aperture from
   step 1 (`top_start`/`top_end` when those named it), windows 1 MiB granular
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
14. `pin_bar_pair()` writes each BAR pair into config space and **reads it back**.
    It writes what the *resource tree* says, not what its caller hands it: the
    tree is what the driver will map, so a caller holding a different number is
    wrong and gets a warning, and a BAR with no address in the tree stops the
    commit rather than being written. A register read-back that only agrees with
    the value just written proves the write landed and nothing else - see the
    0.2.0 entry on the BAR3 that was programmed with its own size.
    `write_bridge_pref_window()` / `write_bridge_mem_window()` program the window
    registers (the memory ones by hand, because the core skips the register write
    for a window that still has a parent);
15. decode on, log `verify <bdf> BAR1 ... reg ... BAR3 ... reg ... cmd` - both the
    tree's range and what the register answers, and a difference between them is
    a failed commit - and `check_bridge_windows()` confirms the window registers
    say what the plan said.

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
then programs the bridge registers. A bus whose children are endpoints is sized for
the alignment those endpoints need, which `bus_direct_align()` now derives from each
card's own BAR1 size: on the validated 3x-CMP box that is the same 64 GiB it always
used, and on a box with a 128 GiB card it is 128 GiB rather than the 64 GiB an
earlier version asked for regardless of the card (which is why that box could only
be laid out by `mode=5` at all). The A100 branch additionally re-lays the 32-bit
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

### A BAR1 exactly the size of the framebuffer

The floor of a CMP is the view its framebuffer needs, and the card cannot go above
its own advertised maximum. So on a 64 GB CMP - whose maximum *is* 64 GiB - the BAR1
the shim lays out is exactly the framebuffer, byte for byte, with no address space
in front of it or behind it. That is a legal BAR and a legal plan; it is also the
tightest thing this project can produce, and a driver that maps the framebuffer
through the BAR1 **mailbox** path does not fit inside it.

That path puts a buffer region at the bottom of BAR1, in front of the framebuffer
view - 512 MiB in `kern_bus_gm107.c` at the time of writing. The usable aperture is
then 64 GiB minus 512 MiB, which is *smaller than the framebuffer it has to map*, and
the driver refuses to register the card. What makes this confusing from the logs is
that every check the shim has passes at that moment: the BAR is 64 GiB, the registers
match the plan, `lspci` says `size=64G`, `scripts/verify.sh` is green. The refusal
happens one level above the layout.

An A100 does not run into it: 80 GiB of framebuffer inside the 128 GiB BAR1 it asks
for leaves 48 GiB of slack, and the 512 MiB comes out of that. Nothing in the shim is
wrong and nothing in the shim can fix it - there is no larger BAR1 for a CMP to ask
for, and shrinking is refused by the floor. The fix is one number on the driver side:
in `kern_bus_gm107.c`, where the mailbox BAR1 setup reserves that buffer in front of
the framebuffer view, 512 MiB becomes 2 MiB - the granularity that aperture works at
anyway - and the driver behaves the same in every other case. The general rule to
take from it is that a BAR1 strictly larger than the framebuffer is worth having
where the card and the aperture allow it; on a CMP whose maximum equals its
framebuffer, that leaves the driver patch.

Neither validated box went through this: both log `final size = 65536 MB` against a
64 GiB BAR1, i.e. that driver used the whole BAR1 as the framebuffer view. The
mailbox offset is therefore documented rather than reproduced here - see
[`TROUBLESHOOTING.md`](TROUBLESHOOTING.md) for how it shows up.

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
| `card_max_bar1` / `bar1_want` / `bar1_floor` | a card's own advertised maximum, the size to ask it for, how far it may be shrunk |
| `rebar_answer_locked` / `ask_bar1` | whether a card's ReBAR answer can be trusted, and the one place that unlocks a card in order to ask it |
| `target_ladder` | a card's ReBAR sizes, requested size first |
| `collect_tree` | walk targets to the host bridge, record the chain, log the tree |
| `plan_bridges` / `add_avoid` | turn the live resource tree into constraints |
| `shim_pack_fit` / `shim_pack` | the layout: size vector outer, blocks inner |
| `shim_shrink_next` / `shim_floor_index` | who gives way next, and how far a card may go |
| `shim_plan_validate` | the independent re-check of the answer |
| `print_plan` / `naive_span` / `asked_bytes` | log the plan next to what end to end cost |
| `check_plan` | re-derive the plan against the live tree, before any write |
| `shim_pref_window_encode` / `shim_pref_window_decode` / `shim_pref_window_representable` | the four registers a bridge window is made of, as one tested pair instead of two hand-written shift sequences |
| `refuse_bound` | a target whose driver is bound stays untouched (`force=1`) |
| `prepare_gpu` / `enable_gpu` / `gpu_decode` | D0, decode off and on, unlock |
| `unlock_rebar` / `resize_target` | PCFG unlock, ReBAR control and BAR size fields |
| `pin_one_bar` / `pin_bar_pair` | write a BAR pair into config space, read it back |
| `pin_resource` / `restore_windows` | re-parent resources; put the old windows back on failure |
| `write_bridge_pref_window` / `write_bridge_mem_window` | program the window registers |
| `read_bridge_pref_window` / `check_bridge_windows` | read all four window registers back and confirm them; the encoding and the decoding are the same pair of functions in `shim_plan.h`, so a window cannot be written one way and checked another |
| `apply` | `mode=1`: released fixed-window path + PCI core allocation |
| `apply5` | `mode=5`: pack, check, pin |
| `probe_one` / `resource_test` | `mode=0` / `mode=2` |

## Checking it without hardware

`make test` builds [`tests/test_plan.c`](../tests/test_plan.c) with the host
compiler and runs the packer against both validated trees, a fragmented aperture, a
shared bus, two GPUs behind one port, an unmoved sibling port, the descent when the
aperture is too small (who gives way, in what order, and where a floor stops it), the
choice between a low block that needs a degraded plan and a high block that does not,
the cases that must *not* produce a plan, and the four registers a bridge window is
written into - every window the packer produces must survive being encoded into them
and read back out, which is the comparison the module then makes against hardware, and
the one it got wrong until a real bridge caught it ([`docs/TESTED-CONFIG.md`](TESTED-CONFIG.md)).
[`tests/test_scripts.sh`](../tests/test_scripts.sh)
builds a whole machine out of directories (fake sysfs, fake dmesg, fake module
parameters) and checks `verify.sh` against it, including that each failure mode
fails with the message that names it. The environment overrides in
`scripts/shim-common.sh` (`CMP_REBAR_SYSFS_DEVS`, `CMP_REBAR_PARAMS`,
`CMP_REBAR_DMESG`, `CMP_REBAR_NVIDIA_PARAMS`, `CMP_REBAR_LSPCI`) are what make that
possible, and are useful on their own when you want to replay a machine's logs.
