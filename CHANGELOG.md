# Changelog

## 0.2.0 - unreleased

Merges the code that had been running on the second (mixed A100 + CMP) machine
since 2026-11-04, then rewrites what it does with the addresses.

- Discovery: targets are matched by `cmp_devices` / `peer_devices` /
  `peer_class` (NVIDIA 3D controllers whose BAR1 is already 1 GiB or larger),
  the bridge tree is recorded by `pci_dev` pointer, and every decision is
  derived from BAR sizes and the cards' own ReBAR capabilities. The bus numbers
  of the tested machine are gone from the logic; bus `01`/`02`/`03`/`04`/`07`/
  `08` were previously hard-coded, and the device IDs were fixed at three.
  Targets under two host bridges are refused rather than half handled.
- `mode=5` now *packs* rather than stacking. BAR3 goes into the alignment gap its
  own BAR1 leaves anyway (below it when the gap fits, otherwise immediately
  above), so a BAR3 never sits between two BAR1s and a pair costs one alignment
  step instead of two: 384 GiB + 32 MiB of window on the mixed tree, where
  end-to-end placement needs 640 GiB - more than that box's root prefetchable
  window has.
- Layout arithmetic moved to [`shim_plan.h`](shim_plan.h): no kernel headers,
  no `pci_dev`, no I/O, positive error codes. It is checked off hardware by
  [`tests/test_plan.c`](../tests/test_plan.c) (`make test`), including both
  validated trees, the fragmented production aperture, and the cases that must
  return no plan.
- Sizing is per card, not per model: `bar1_gib=0` / `peer_bar1_gib=0` (the new
  defaults) take the largest BAR1 **that card** advertises in its ReBAR
  capability, so an A100 beside a CMP beside a card this source has never heard
  of needs no size in the configuration. A named size still overrides.
- **But a locked CMP is not believed.** Cold, before anybody opens its vendor
  lock, the tested card's ReBAR capability reports exactly one BAR1 size - mask
  `0x40`, the 64 MiB it happens to sit at, with the PCFG copy reading `0x400` -
  while the same card unlocked reports mask `0x1ffc0`, eleven sizes up to 64 GiB
  (its PCFG copy then reads `0x1ffc00`, the same mask shifted by four). Laying a
  card out at what the locked answer says gives it a BAR1 its driver cannot
  initialise against. `rebar_answer_locked()` now spots that answer - one entry,
  a CMP, and a PCFG capability that does not show the lock open, with "cannot
  inspect it" counted as locked, since guessing the other way costs the GPU - and
  the card is sized from `CMP_FB_BAR1`, its framebuffer's own view, floored there
  so the packer cannot shrink it. `unlock_rebar()` was split into `unlock_cap()`
  and `write_size_index` so the commit path can open the lock while it is still
  collecting sizes, ask the card again, and then program what it said; a dry run
  cannot unlock anything and logs whose number it is showing.
- Degradation follows capability: when the aperture cannot hold what every card
  asked for, the packer steps the **smallest** advertised BAR1 down first, one
  supported size at a time, and the biggest card is the last to lose anything.
  Every candidate block is tried at each step, so a plan that kept the full
  sizes in a higher block beats a degraded plan that fit lower down.
- Each card has a floor. A CMP's is its own ask - a CMP with half a BAR1 is a
  card whose driver cannot initialise - so the packer routes around it instead
  of making it useless; peers, whose big BAR1 only buys P2P, are floored at what
  the card itself supports. `bar1_min_gib` / `peer_bar1_min_gib` move them, and
  `check_plan()` refuses a plan that broke a floor. `shim_pack_fit()` no longer
  stops after `SHIM_MAX_TRIES` per-block attempts: the step budget
  (`SHIM_MAX_STEPS`) now covers the whole descent.
- `bus_direct_align()` derives a bridge's alignment from the BAR1 sizes of the
  endpoints behind it instead of asking for 64 GiB whatever the card is. On the
  3x-CMP box that is the same 64 GiB as before; a 128 GiB card now gets the
  128 GiB-aligned window it needs on the `mode=1` path too, which is what had
  forced that box onto `mode=5`.
- What the firmware left behind becomes constraints: another owner's range
  routes the BARs around it, a switch port we do not reprogram keeps its window
  covered by the window at *its own* bus (folding it into the top window alone
  validated and still broke the device below), and a range outside the usable
  aperture is dropped instead of demanded - a 32-bit prefetch window at
  `0x9c000000` beside a 56 GiB aperture was turning a workable box into
  `ENOSPC`.
- Ranges no window may cover now split the candidate space into blocks, so
  first fit cannot straddle a sibling root port's window and make the window in
  front of it decode somebody else's addresses.
- The planned layout is re-derived and checked against the live resource tree
  before any register is touched, and a failure after the windows come down
  calls `restore_windows()` instead of leaving a subtree that decodes nothing.
- **Where the aperture comes from is now a decision with three answers.** The
  range used to be `top_res->parent`, and a box whose BIOS gave no 64-bit MMIO at
  all - a power cycle that left `Above 4G Decoding` off, an MMIOH aperture too
  small for these cards - has that pointer null and the module answered
  `prefetchable window has no parent` with `-ENODEV`: it did not load, so
  `/sys/module/cmp_rebar_shim/parameters`, the mode 0 probe and
  `scripts/verify.sh`'s comparison all disappeared with it, and three lines of
  dmesg was all anyone had. Now: the root bus's own prefetchable resource is
  tried when the parent pointer is missing; if the firmware really gave nothing,
  `top_start=` with `top_end=` names the range, and that range is claimed from
  `iomem_resource` so it cannot sit on RAM or another driver's region (keeping
  the claim after unload if a commit came up under it, so the allocator cannot
  hand out what the bridges decode). Anything the module refuses still leaves it
  loaded, and the log says what it would have needed.
- **A BAR register has to agree with the resource tree, and proving that takes
  two readings.** The manual BAR write that `mode=5` grew was handed the BAR3
  *size* where the address belonged: 32 MiB went into the address register, the
  register was read back, it said 32 MiB, and the pin was reported good. The
  kernel mapped that BAR where the plan said, the card decoded it at
  `0x02000000`, and the driver's first probe died in `kbusVerifyBar2_GM107` -
  which writes its test pattern through the virtual BAR2 that BAR3 is - reading
  back zero, `NV_ERR_MEMORY_ERROR`, `RmInitAdapter failed! (0x24:0x72:1281)`,
  and then a `WPR2 already up` storm from every retry that inherited the half
  initialisation the first attempt abandoned. Nothing in the log looked wrong,
  because the check that should have caught it compared the register with the
  value it had just been told to write. `pin_bar_pair()` now takes the addresses
  it writes from the resource tree - the thing the driver maps - warns if a
  caller disagrees with the tree, refuses to write an address the tree does not
  have, and the verify step compares register against tree for every pinned
  BAR. `scripts/verify.sh` gained the same comparison from outside, reading the
  registers out of the device's `config` file: until then every address it
  checked came from the kernel's copy, so both sides of the comparison were
  witnesses to the same bookkeeping. Its note about a BAR3 outside the alignment
  gap was wrong in the other direction: it fired on a BAR3 sitting *directly
  above* its BAR1, which is a layout the packer is proud of, and stayed quiet
  about nothing - it now only speaks when the BAR3 is adjacent to neither end.
- `verify.sh` on that same box said `no target GPU matched`, which is a different
  machine's problem: it skipped a card whose BAR1 read as unassigned, so the one
  failure worth reporting looked like an empty box. Matched cards are now
  reported as `BAR1 unassigned` and fail the check.
- `mode=0` prints the full plan `mode=5` would write, including what end-to-end
  placement would have cost, so a new machine can be assessed without writing
  anything. On no plan it logs each card's size ladder, what the BARs weigh at
  the bottom of every ladder, and the widest block the reserved ranges leave.
- New parameters: `bar1_gib`, `peer_bar1_gib`, `bar1_min_gib`,
  `peer_bar1_min_gib`, `bar3_mib`, `top_start`, `top_end`, `fit_auto`,
  `rebar_ctrl_off`, `pcfg_offset`, `pcfg_len`,
  `read_mmio`. `scripts/install.sh --mode=N --opt KEY=VALUE` passes them, with
  the names validated against the `.ko`; `--no-commit` installs a mode but
  leaves the box booting dry, which is the step the documentation tells you to
  take before letting a machine be written at boot.
- `scripts/install.sh` fixes found by installing on the second machine, where
  they were invisible from a development box: kmod 30 has no `modinfo -P`, and
  the `-F parm` fallback was parsing *descriptions* as parameter names, so the
  validation refused a legitimate `--opt bar1_gib=64` on that box. The initramfs
  self-check then reported `module not found` for an image that certainly
  contained it: it piped `lsinitramfs` into `grep -q`, `grep -q` left as soon as
  it matched, the lister died of SIGPIPE with 141, and `set -o pipefail` passed
  that death through as the result of the search - so the check could only ever
  fail on a correctly installed box. It reads the listing into a variable and
  matches it without a pipe now, keeps "could not read the image" separate from
  "the module is not in it", waits for the file to stop changing rather than
  guessing at how long `update-initramfs` takes, and lives in
  `scripts/shim-common.sh` so that `tests/test_scripts.sh` can drive all three
  answers with a stubbed `lsinitramfs`.
- The commit path's own read-back was wrong, and it rejected the first committed
  boot of the packer on the mixed machine: a bridge's prefetchable window is
  **four** registers - base and limit words holding bits 31:20, plus two dwords
  holding bits 63:32 - and `check_bridge_windows()` compared only the two dwords
  against the plan. That is the window with its low 32 bits removed, so it agreed
  only when a window began on a 4 GiB boundary: true of every window the fixed
  `mode=1` layout ever made, and of no window the packer makes. All nine bridges
  had accepted their writes, `lspci` agreed with the plan, and the module called
  it a failed write and rolled the tree back. The encoding and decoding of the
  quartet now live in [`shim_plan.h`](shim_plan.h) as
  `shim_pref_window_encode()` / `shim_pref_window_decode()`, used by the writer
  and the checker alike and round-tripped by `make test` over the windows this box
  really used (267 checks at 0.2.0). `check_plan()` asks the same header whether a
  window is writable at all before the module touches hardware.
- `restore_windows()` on that same failed boot put the registers back and left the
  kernel's resource tree describing the rejected plan, because it re-attached a
  window only if it had come unattached - and after a full commit it never had.
  Tree and hardware then disagreed, and the tree won. It restores both, parents
  before children, and reads them back to make sure the rollback it announced is
  the rollback that happened.
- `mode=1` (the released behaviour: ReBAR resize plus the PCI core's allocator
  and the fixed 64 GiB top window) is deliberately unchanged, so the
  configuration that has been running keeps running.
- Scripts: `verify.sh` checks the BARs and bridge windows against the plan the
  module logged and the parameters it was given, for however many targets there
  are, instead of against hard-coded addresses; `check_boot_logs.sh` is mode-
  aware; shared sysfs/dmesg/modprobe readers in `scripts/shim-common.sh` with
  file overrides so [`tests/test_scripts.sh`](../tests/test_scripts.sh) can test
  them against a machine made of directories (53 checks at 0.2.0, incl. that each failure
  mode reports the message that names it). `etc/cmp-rebar-shim.conf` documents
  every parameter.
- Docs: the packing arithmetic, the two validated configurations, what each
  mode does, and how to read a `no layout fits`.
- Docs: the one case where a correct layout is still not enough. A CMP's BAR1 is
  exactly its framebuffer - 64 GiB for 64 GB, which is that card's own maximum and
  what the aperture gives when there is nothing left above it - so a driver that
  reaches the framebuffer through the BAR1 **mailbox**, and keeps a 512 MiB buffer
  at the bottom of BAR1 while it does, ends up with a view 512 MiB smaller than the
  memory it has to map and refuses the card with every address in the log correct.
  A peer with slack never sees it (an A100 takes 128 GiB of BAR1 for 80 GiB of
  framebuffer). The shim has no parameter for it and no way around it; the fix is
  that 512 MiB becoming 2 MiB in `kern_bus_gm107.c`.

## 0.1.2 - 2026-10-30

- Docs: point at a `--p2p`-capable cmpunlocker - recommend
  `github.com/bayley/cmpunlocker` first, with the maintained fork
  `github.com/sayhellotojungle/cmpunlocker` as a fallback when the upstream
  does not build against a newer NVIDIA driver.
- Docs: removed `--no-gen2-service` from the cmpunlocker examples and tested flags.
- `apply()` now verifies that the **exact fixed top window** (`CMP_TOP_START`,
  384 GiB) is free in the root prefetchable window before touching any GPU or
  bridge. Previously the allocation test accepted any 64 GiB-aligned hole while
  the commit always inserted at the fixed address, so a machine with free
  space elsewhere could pass the dry-run and then fail mid-commit, after the
  GPUs' BARs had already been released and re-sized.
- Kernel compat: the `probe_one()` log that reads
  `pci_host_bridge.preserve_config` / `size_windows` (host-bridge fields present
  since 6.12) is now guarded with `LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)`,
  so the module also builds on pre-6.12 kernels (the line is compiled out there).
- Docs: fix the tested topology (`04:00.0`/`04:10.0`, `08:00.0`/`08:10.0`, and
  the NVMe port behind bus `0a`); rewrite the problem/usage sections of both
  READMEs; add a kernel-compat note and the `mode=0` probe step to
  `docs/INSTALL.md`.
- README: lead with the core problem - on PCIe-switch topologies BAR1 is
  enumerated at 64 MiB, the ReBAR resize fails because the bridge window tree
  cannot grow, and a driver that requires the large BAR hangs at probe - and
  the rationale for a shim over a kernel patch (too heavy to maintain;
  impossible on prebuilt-trimmed-kernel systems such as fnOS).
- Docs: explicitly mark every machine-specific value (addresses, bus numbers,
  log samples, cmpunlocker flags, PCFG offsets, top-window placement) as an
  example from the tested machine, not a standard; de-brand distro-specific
  wording.

## 0.1.1 - 2026-10-30

- Fix cold-boot/initramfs failure: `unlock_rebar()` now writes the ReBAR unlock
  sequence (`CYA=0x30`, `BAR1_CONFIG=0x8000000a`) even when the capability is
  still at the stock `0x400` value. The previous version aborted before
  unlocking when NVIDIA had not run yet, leaving BAR1 at 64 MiB and causing GSP
  initialization to fail.
- Add a 20 ms settle delay after forcing the GPU to D0, for initramfs-time
  access to the PCFG block.
- Validate the initramfs load order (shim before NVIDIA) across a cold reboot.
- Add the `tools/p2p_test.py` real CUDA peer-copy test, `scripts/verify.sh`,
  and log-only `scripts/check_boot_logs.sh`.
- Add install/uninstall scripts, documentation, and license.

## 0.1.0

- Initial runtime shim: manual bridge-window sizing, 384 GiB top window, 64 GiB
  BAR1 / 32 MiB BAR3 per CMP 170HX, PCFG ReBAR unlock, dry-run and resource-test
  modes.
