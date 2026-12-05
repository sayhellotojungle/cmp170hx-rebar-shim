# Troubleshooting

Start with the probe, which writes nothing and says what the module believes about
the machine:

```bash
sudo insmod ./cmp_rebar_shim.ko mode=0 && dmesg | tail -80 && sudo rmmod cmp_rebar_shim
sudo ./scripts/check_boot_logs.sh          # read-only, no nvidia-smi
```

Collect `dmesg`, `lspci -vv`, `/proc/iomem`, `/proc/driver/nvidia/params` and the BAR
lines from `/sys/bus/pci/devices/*/resource`. Don't loop `nvidia-smi` if the driver is
stuck in `D`.

| Symptom | Likely cause | Fix |
|---|---|---|
| `cmp_rebar_shim` not in `lsmod` / no log | not loaded from initramfs, or `insmod` rejected a parameter. A layout that does not close does *not* remove the module: it stays loaded and logs why | `lsinitramfs`, check GRUB `initrd` path, rebuild, cold reboot; `dmesg \| grep cmp_rebar_shim` for the parameter that failed |
| `no target GPU found (cmp_devices=... peer_devices=... peer_class=0)` | the ID lists match nothing on this box | `lspci -nd 10de:`, set `cmp_devices` / `peer_devices`, or `peer_class=1` |
| `no device IDs given (cmp_devices= peer_devices=)` | both lists emptied and `peer_class=0` | give it something to look for |
| `bar1_gib=...: each CMP needs a power-of-two BAR1 in GiB` | typo in a size, or `peer_bar1_gib` set on a CMP-only box | powers of two; `peer_bar1_gib=0` with `peer_devices=` and `peer_class=0` |
| `no layout fits ... with the smallest supported sizes` | the aperture is genuinely too small for what was asked | read the three lines that follow, below |
| `%s BAR1 ... is below its floor of ... MiB` | the packer returned a card smaller than it may be | our bug or a parameter conflict (`bar1_min_gib` above what the layout can give); report it with the `mode=0` log |
| `no BAR1 size to ask for: the card advertises none and ... is 0` | auto sizes with a card whose ReBAR mask reads 0 | name the size (`bar1_gib=` / `peer_bar1_gib=`), or check the ReBAR capability (`lspci -vv -s <bdf>`) |
| `BAR1 sizes unreadable, its ReBAR capability is locked (mask 0x40)` | a CMP whose vendor lock is closed answers with the one size it sits at, so the card cannot be asked how big it gets | expected in a dry run, which will not unlock the card: it sizes from the framebuffer and the floor pins it. If it appears with `commit=1` the unlock itself failed - check `pcfg_offset`/`pcfg_len`, and that BAR0 is assigned |
| `no layout fits ... with the requested sizes` | `fit_auto=0`, so shrinking was refused | lower `bar1_gib` / `peer_bar1_gib`, or `fit_auto=1` |
| `the ... reserved range(s) leave nothing at all inside ...` | the whole usable range is occupied | free it in the BIOS (above-4G decoding, MMIO size), or aim elsewhere with `top_start`/`top_end` |
| `... sticks out of the usable ...: no window of ours can reach over it` | a bridge window of a subtree we do not move lies outside the aperture | benign warning; if *that* device's MMIO is broken afterwards, this is why |
| `plan ... is outside the allowed ...` | `top_start`/`top_end` narrower than the cards need | widen them or lower the BAR sizes |
| `requested range ... is not inside the host bridge window` | `top_start`/`top_end` outside what firmware gave the host bridge | fix the parameters |
| `no 64-bit window to work inside: ... has no parent and bus 00 has none either` | the BIOS gave this box no 64-bit MMIO at all this boot, so the kernel has no range to offer. Compare `pci_bus 0000:00: root bus resource [mem ...]` with a boot that worked: warm reboots can keep an aperture a power cycle did not re-grant | set Above 4G Decoding / MMIOH base+size to at least the MiB the line names, or run once with `top_start=` and `top_end=` set together to prove the layout closes |
| `... prefetchable window ... is not in the resource tree, working inside bus 00's prefetchable window instead` | the top window exists but the kernel never inserted it, so the parent pointer is gone; the root bus still knows the firmware aperture | benign warning as long as the range on it is the one you expect; check `/proc/iomem` for who took it |
| `laying out inside ... because you said so: nothing in the kernel confirms the chipset decodes it` | you are using `top_start`/`top_end` where firmware named no range. The claim against `iomem_resource` passed, so it is not RAM and not another driver's - it does not say the chipset decodes it | if MMIO to the cards hangs or reads back `0xffffffff` after a commit from here, the chipset does not decode that range: fix the BIOS instead |
| `... is not free in the system memory map (-..): something else owns it` | an operator-named `top_start`/`top_end` range overlaps RAM or a registered region | `cat /proc/iomem`, move the range |
| `commit applied nothing (..)` / `dry run applied nothing (..)`, module still in `lsmod` | the layout did not close; nothing was written and the module stayed put so `scripts/verify.sh` still has its parameters to read | the error lines directly above name the reason; fix, then `rmmod` + `insmod` rather than rebooting |
| `packing failed (1)` | an inconsistent request: this is our bug | report it with the `mode=0` log |
| `targets hang off two host bridges` | GPUs under two root ports | one pass per root port is all this module does |
| `more than N target GPUs` | above `SHIM_MAX_DEVS` | lower the count, or raise the cap and re-run `make test` |
| `%s BAR1 ctrl @%#x reads back %#x, wanted size index %d` | the card ignored the ReBAR write | `rebar_ctrl_off`, `read_mmio=1`, verify the PCFG offsets |
| `%s: BAR%d reads %#llx, wanted %#llx` | the BAR register did not take the address | something else owns the device: unload NVIDIA, check `force=` |
| `%s: asked for BAR3 at .., the tree says ..: following the tree` | the value the commit path wanted to write and the resource tree disagree; the tree wins, because the tree is what the driver maps | benign in the sense that the layout is right - but report it, the two paths are no longer agreeing |
| `%s: BAR%s has no address in the resource tree, refusing to write one` | the BAR was never pinned in step 5, so there is nothing trustworthy to write | the error line above says why; nothing was written for that card |
| `verify <bdf>: decodes BAR1 .. BAR3 .., the tree says ..` | a register and the kernel's copy of it came apart after the writes - the driver would map one address while the card answers another, and reads in between are zero | the commit is declared failed on the spot; report the whole log |
| `BAR3 decodes 0x.., the kernel maps it at 0x..` from `scripts/verify.sh` | same disagreement, seen without the module: `lspci -vv` and `/sys/.../resource` agree with the kernel, only config space disagrees | `setpci -s <bdf> 0x1c.l 0x20.l` against `resource` line 4; whatever wrote the BAR wrote the wrong thing |
| `%s pref window reads %llx-%llx, wanted %#llx-%#llx` | a bridge did not accept the window write | check for a firmware/BIOS lock (ACPI `PCI0` resource _CRS protection) |
| `rolling the prefetchable windows back` | a step after the windows came down failed | the subtree was restored; find the error line above it |
| `REBAR cap unreadable (0xffffffff)` | BAR0/PCFG unmapped, GPU off D0 | cold reboot; check D0, BAR0, bridge windows |
| `unlock did not take (0x..)` | not in D0 / PCFG inaccessible / wrong offsets | cold reboot, probe again; verify `CMP_PCFG_*`, `pcfg_offset` |
| `RmInitAdapter failed`, `Booter status 0x65/0xffff` | BAR1 too small at probe | make the shim run before NVIDIA; cold reboot |
| `MMUTest BAR0 window offset 0x.. returned garbage 0x0` on the **first** probe of every GPU, then `unexpected WPR2 already up` on every retry | the driver wrote its test pattern through the card's virtual BAR2 - the BAR3 window - and nothing was there to receive it. A BAR3 the card decodes somewhere other than where the kernel mapped it does exactly that, and the abandoned first attempt leaves the WPR2 that all later retries then trip over | `scripts/verify.sh` compares the BAR registers with the tree and fails on it; the module's own `verify` line now prints both. A cold reboot is needed either way: the WPR2 a dead probe left behind does not go away on its own |
| `RmInitAdapter failed! (0x62:0x40:2674)` on **every** GPU, `API mismatch: ... this kernel module has the version` in the same log | the `nvidia.ko` in the kernel and the userland libraries are different versions - a driver removed around its own leftovers. The BAR layout is not the cause: the same box, same shim, `commit=0`, logs the same mismatch | compare `/sys/module/nvidia/version` with `libnvidia-ml.so.*`; install a matching driver before believing any P2P result |
| The shim, `lspci` and `scripts/verify.sh` all agree a CMP's BAR1 is 64 GiB, and the driver still will not register that card (`RmInitAdapter failed`, nothing in `nvidia-smi`), on a box where that BAR1 is exactly the framebuffer | a driver that reaches the framebuffer through the BAR1 mailbox keeps a 512 MiB buffer at the bottom of BAR1, so its view is 64 GiB - 512 MiB, smaller than the 64 GB it has to map | not the layout: run a driver that maps BAR1 flat, or change that 512 MiB to 2 MiB in `kern_bus_gm107.c` and rebuild - see the section below |
| `pref window reads 0x..-0x.., wanted 0x..-0x..` | the bridge really did not take the window - the read-back decodes all four registers (base/limit words plus both upper dwords), so a mismatch here is the hardware, not the arithmetic | check the bridge is 64-bit prefetchable and the aperture can reach the address; the tree is rolled back and the cards stay as they were |
| `nvidia-smi` hangs / D state | GSP failed on a 64 MiB BAR1 | stop the caller, `rmmod nvidia*` if possible, else cold reboot; don't loop |
| `topo -p2p` = GNS, `canAccess=0` | NVIDIA loaded before the shim | cold reboot with the shim in the initramfs |
| `CMP BAR1: keeping stock size` | benign with `RMForceStaticBar1=1` | check the `final size = 65536 MB` line |
| `modprobe: ... not found` / `version magic` mismatch | module not in initramfs / wrong kernel | `depmod` + `update-initramfs`; `make clean && make` |
| `top allocation test: ret != 0` (mode 1) | the fixed 64 GiB start is occupied | use `--mode=5`, which places the windows instead of assuming them |

## Reading a "no layout fits"

The module does not give up quietly; the lines after it are the diagnosis:

```text
cmp_rebar_shim: ask bus idx 4 for 131072 MiB BAR1 + 32 MiB BAR3, 12 size(s) 131072 MiB..64 MiB, asked for #0, floor 131072 MiB
cmp_rebar_shim: packing 3 BAR pair(s) into 0xe20000000-0x7fffffffff, 4 range(s) to keep out, 0 to hold, fit=auto
cmp_rebar_shim: no layout fits 0xe20000000-0x7fffffffff with the smallest supported sizes; the cards stay as they are
cmp_rebar_shim: the BARs alone are 327776 MiB; at the bottom of every ladder they would be 208 MiB
cmp_rebar_shim: the 4 reserved range(s) leave 0x200000000-0xfffffffff, 511 MiB of it
```

- The **ladder** line says what the card advertises; the **floor** on the same line
  says how far it may be taken. A CMP's floor is its own ask by default, because
  64 GiB is the view onto its framebuffer: the packer shrinks the peers around it
  before it makes a CMP useless. If the only way the aperture closes is to shrink a
  card you pinned, that is the answer - lower `bar1_min_gib` /
  `peer_bar1_min_gib`, or free address space.
- A ladder of two, like `2 size(s) 65536 MiB..64 MiB`, is a locked CMP in a dry run:
  the bottom entry is the one size the locked card would talk about and the top is
  the fallback the shim used instead of it. After a committed boot the same card
  lists every size it really supports (`11 size(s)` on the tested box), because
  committing unlocks it before asking.
- If the bottom is higher than the space you have, no amount of `fit_auto` helps: the
  card cannot be made smaller.
- **the BARs alone** is what was asked for; **at the bottom of every ladder** is the
  least every card may become given its floors - if that number still exceeds the
  widest free block below, nothing can fit.
- the **reserved ranges** line is the widest contiguous block the ranges it must keep
  out leave free. If it is smaller than the BAR total, the aperture - not the
  arithmetic - is the problem: something else already owns the address space
  (`cat /proc/iomem`, the BIOS's above-4G / MMIO-high settings, another root port, a
  device you could move elsewhere), or `top_start`/`top_end` should point at the part
  of the aperture that *is* free.
- `keep ... out of the BARs (…, window none)` names the owners it is routing around,
  one line each, with the resource name from the kernel's resource tree.

Re-run the probe after each change: `mode=0` costs a second and cannot hurt anything.
`fit_auto=0` turns the same situation into an immediate `no layout fits ... with the
requested sizes`, which is what you want when a silent shrink would break the workload.

## Shim not loaded

```bash
lsmod | grep cmp_rebar
dmesg | grep -i cmp_rebar
lsinitramfs /boot/initrd.img-$(uname -r) | grep cmp_rebar
grep -n cmp_rebar /etc/initramfs-tools/modules /etc/modprobe.d/cmp-rebar-shim.conf
```

If the `.ko` is in the initramfs but there is no log, it failed to insert - look for
`Unknown parameter` / `Unknown symbol` / `version magic` in the log. A parameter name
misspelled in `/etc/modprobe.d/cmp-rebar-shim.conf` is exactly the `Unknown parameter`
case; `scripts/install.sh --opt` checks the names against the `.ko` for that reason.
If the file is missing from the initramfs: `sudo depmod -a` and
`sudo update-initramfs -u -k $(uname -r)`. Make sure `cmp_rebar_shim` is listed before
any `nvidia` (or that NVIDIA is not in the initramfs at all).

## mode 1's fixed window

```text
cmp_rebar_shim: top window 0x1000000000-0x6fffffffff does not fit in root window 0xe40000000-0x7fffffffff
```

`mode=1` asks for the released fixed range starting at 64 GiB, and it is right to
refuse when the host bridge window does not contain it. This is the case the packer
exists for: install with `--mode=5`, which searches the aperture the firmware left
instead of assuming one address. If you must stay on `mode=1`, the range is
`CMP_TOP_START` in `cmp_rebar_shim.c`, and `cat /proc/iomem` tells you what occupies
the space (on the tested box: the iGPU at `0x7fd0000000-0x7fe01fffff`).

## NVIDIA GSP failure / D state

`Booter status 0x65`, `RmInitAdapter failed!`, or `nvidia-smi` stuck in `D` means the
driver probed a 64 MiB BAR1. Confirm order (`cmp_rebar_shim` before `NVRM`), the BAR
sizes in the log, and the P2P dwords in `params`. Fix the shim/initramfs first, then
cold reboot - a failed GSP init can leave the GPU in a bad state. Recovery: stop the
media/persistence service, `sudo rmmod nvidia_uvm nvidia_drm nvidia_modeset nvidia`
if it unloads, otherwise power-cycle.

## A BAR1 exactly the size of the framebuffer

The tightest layout this project produces is a CMP whose BAR1 equals its
framebuffer: 64 GiB for 64 GB. That is what a 64 GB CMP always gets - 64 GiB is the
largest BAR1 that card advertises - and it is what the aperture hands out when there
is nothing above it to give. The plan is legal, the registers match it, and
`scripts/verify.sh` is green. But a driver that reaches the framebuffer through the
BAR1 **mailbox** keeps a 512 MiB buffer at the bottom of BAR1, in front of the
framebuffer view: its view is 64 GiB - 512 MiB, smaller than the memory it has to
map, and it refuses the card. A peer with slack does not show this - an A100 takes a
128 GiB BAR1 for 80 GiB of framebuffer, so the 512 MiB comes out of 48 GiB of unused
address space - which is how a mixed box hides the problem until the aperture is
tight enough that a CMP gets exactly what it needs.

There is no shim parameter for it, because there is nothing to change here: the BAR
is the size it has to be. Two ways out, both on the driver side:

- run a driver that maps the framebuffer over the whole BAR1 (what both validated
  boxes do: `final size = 65536 MB` against a 64 GiB BAR1);
- or patch the mailbox reservation in `kern_bus_gm107.c` from 512 MiB to 2 MiB and
  rebuild. 2 MiB is the granularity that aperture already works at, and the driver
  behaves the same in every other case.

Why the shim cannot dodge it, and where the offset comes from:
[`HOW-IT-WORKS.md`](HOW-IT-WORKS.md#a-bar1-exactly-the-size-of-the-framebuffer).

## Recovery

Boot an older kernel from GRUB (its initramfs has no shim), or a live USB to remove
the shim from `/etc/initramfs-tools/modules` and `/etc/modprobe.d/cmp-rebar-shim.conf`
and re-run `update-initramfs` in a chroot. Then `sudo ./scripts/uninstall.sh` to remove
it permanently.

## Reporting it

`mode=0` plus `lspci -vv` plus `/proc/iomem` is usually enough to see what went wrong,
and the packing half can be reproduced without a GPU at all: the layout comes from
`shim_plan.h`, which `make test` exercises off hardware. If you can name the address
that disagrees, say that.
