# Verify

Addresses below are from the tested machine and will differ. What must hold on
yours: every target's BAR1/BAR3 at the size the module was told and at the address
the module planned, the shim runs before NVIDIA, P2P copies pass.

## One-shot

```bash
sudo ./scripts/verify.sh
```

Exit 0 = every section passed. It reads the module's own state rather than anything
hard-coded, so the same script works on a box of three CMPs, a box of two A100s and
a CMP, and a box where you changed the sizes with a parameter.

| Section | What it asks |
|---|---|
| `== shim module ==` | the module is loaded, and what it was told: `mode`, `commit`, `fit_auto`, `force`, the ID lists, `bar1_gib` / `peer_bar1_gib` / `bar3_mib` |
| `== target BARs ==` | every device those lists match, its BAR1/BAR3 size against the parameters and its address against the plan the module logged at load; prints `N target BAR pair(s) checked, M against the logged plan` |
| `== prefetchable windows ==` | the planned top window from the log, then every bridge prefetchable window `lspci -vv` reports: each must be inside the plan or clear of it (one that straddles it splits the aperture) |
| `== NVIDIA parameters ==` | `RMForceStaticBar1=1` and `RMPcieP2PType=1` in `/proc/driver/nvidia/params`; a driver that is not loaded yet is not a failure |
| `== CUDA P2P transfer ==` | runs `tools/p2p_test.py`; set `CMP_REBAR_SKIP_P2P=1` to leave it out |

A BAR that is the size the module asked for but not at the address it planned means
the config write did not take - the card or something above it overwrote it, usually
the NVIDIA driver resizing on its own.

## Off hardware

The paths the checks read can be pointed at files, which is how
[`tests/test_scripts.sh`](../tests/test_scripts.sh) tests the script against a
machine made of directories, and how you can replay someone else's boot:

```bash
CMP_REBAR_SYSFS_DEVS=/tmp/box/dev \
CMP_REBAR_PARAMS=/tmp/box/params \
CMP_REBAR_DMESG=/tmp/box/dmesg \
CMP_REBAR_NVIDIA_PARAMS=/tmp/box/nvidia_params \
CMP_REBAR_LSPCI=/tmp/box/lspci \
CMP_REBAR_SKIP_P2P=1 \
    sudo -E ./scripts/verify.sh
```

`make test` runs that suite plus the packer's own unit tests.

## Log-only (no nvidia-smi)

```bash
sudo ./scripts/check_boot_logs.sh
```

Shows the mode the shim booted with, its target list, the plan it logged, the
`cmp_rebar_shim` lines against the `NVRM` lines, and the driver parameters. Healthy:
all `cmp_rebar_shim` lines appear **before** `NVRM`, ending in
`NVRM: CMP BAR1: final size = 65536 MB`, with no `RmInitAdapter failed`. Early GSP
booter retries (`status=0xffff`) are fine as long as the final `normal BooterLoad
status=0x0` and `RmInitAdapter` completion appear.

One `RmInitAdapter failed` that is *not* a layout problem: a CMP whose BAR1 is
exactly its framebuffer (64 GiB, the card's own maximum), where the driver reaches
the framebuffer through the BAR1 mailbox and keeps 512 MiB of BAR1 for itself. The
shim's checks pass, `lspci` says 64 GiB, and the driver still refuses the card - see
[`TROUBLESHOOTING.md`](TROUBLESHOOTING.md#a-bar1-exactly-the-size-of-the-framebuffer).

## BARs by hand

`verify.sh` decides what to look at from the module's parameters, not from a device
table. Manual (line 2 = BAR1, line 4 = BAR3; a BAR the card does not have reads as
three zeros):

```bash
sed -n '1,6p' /sys/bus/pci/devices/0000:05:00.0/resource
sudo dmesg | grep 'cmp_rebar_shim.*BAR1 0x'      # the plan it wrote
```

## NVIDIA params

```bash
grep -E 'EnableResizableBar|RegistryDwords' /proc/driver/nvidia/params
# EnableResizableBar: 1
# RegistryDwords: "...;RMForceStaticBar1=1;RMPcieP2PType=1"
```

`CMP BAR1: keeping stock size ... set NVreg_EnableResizableBar=1` is benign when
`RMForceStaticBar1=1` is present - the `final size = 65536 MB` line is authoritative.

## P2P transfer

```bash
python3 tools/p2p_test.py
```

Fills each device with a pattern, and for every ordered pair re-inits both buffers,
enables peer access, copies 64 MiB with `cuMemcpyPeer`, and checks the destination and
the unchanged source. Healthy = `PASS` on all pairs:

```text
pair 0 -> 1:
  PASS  64 MiB copied and verified
...
RESULT: PASS
```

## Optional: nvidia-smi

```bash
nvidia-smi topo -m
nvidia-smi topo -p2p r
nvidia-smi topo -p2p w
```

`topo -p2p` should be `OK` per pair. If `nvidia-smi` has hung, don't run it - use the
log-only check and the CUDA test instead.
