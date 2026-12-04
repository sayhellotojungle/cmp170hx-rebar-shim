# Contributing

Hardware-specific kernel module: changes to the PCI window layout or the PCFG unlock
sequence must be validated on real hardware.

## Before sending a change

- `make test` first: the layout arithmetic lives in `shim_plan.h` and is checked
  with the host compiler, no hardware and no kernel headers needed. Any change to
  how addresses are chosen belongs in `tests/test_plan.c` as a case before it
  belongs in the module.
- `make clean && make` against the target kernel headers; `make check`.
- Run the probe (`insmod ./cmp_rebar_shim.ko mode=0`) and include its whole
  `dmesg`: the tree it found, the keep-out ranges, and the plan it would write.
  It writes nothing, so it is safe to run on a box you care about.
- For layout/register changes, also include: kernel version + compiler; GPU PCI
  IDs and topology (`lspci -tv`); host bridge prefetch window and what occupies
  the address space (`/proc/iomem`); before/after `dmesg` and BAR sizes; P2P
  output if BAR1 is affected.
- `commit=1` paths need real hardware, on a machine you can afford to power-cycle.
  Where the hardware is somebody's working box, compile in a temporary directory
  and load only `mode=0`: never overwrite `/lib/modules/.../extra`, the initramfs,
  or `/etc/modprobe.d` without the owner agreeing to it.
- No vendor firmware, NVIDIA blobs, or cmpunlocker code.

## Style

- Kernel C style, tabs, no unrelated reformatting; keep it buildable out-of-tree with
  the existing Makefile.
- Log messages prefixed `cmp_rebar_shim:`.
- Derive bus numbers/paths from the PCI tree; do not hard-code a machine's values.

## Fixing it on your machine

If it does not work on your setup, give an AI assistant this repo plus your logs
(`dmesg`, `lspci -tv`, `/proc/iomem`, the `mode=0` probe output) and have it adapt
the parameters (`bar1_gib`, `peer_devices`, `top_start`/`top_end`) or, if the layout
itself is wrong, `shim_plan.h` - reproducing your address situation as a case in
`tests/test_plan.c` is usually enough to find it without a machine at all. Send the
result as a PR with before/after boot logs.

`commit=1` rewrites PCI resources and can hang a machine - test on non-production
hardware with a recovery path.
