# cmp-rebar-shim

一个 Linux 树外内核模块：在 `nvidia.ko` probe 之前，重排 NVIDIA CMP 170HX 前面
的 PCIe 预取窗口，给每张卡 **64 GiB BAR1 + 32 MiB BAR3**——只需 initramfs 里一个
模块，不 patch 内核、不做自制内核镜像。

窗口是**压缩排布**的，不是简单堆叠。64 位预取 BAR 本来就必须落在自身大小的对齐边界
上，所以各张卡的 **BAR1 是紧挨着排的**，每张卡的 BAR3 塞进**它自己 BAR1 留下的那段
对齐间隙**——BAR3 绝不插在两个 BAR1 之间，也绝不单独花掉一级对齐。固件已经给了别人
的地址段绕着走；每张卡要的是**它自己声明的最大 BAR1**——厂商锁还没开的 CMP 只报它
当前那一档，这种回答不信，改用它必须映射的显存所需的尺寸；孔径不同意时从最小的那块 BAR1
开始让，且绝不把谁压到活不下去的下限以下。有哪些卡、几张、挂在哪儿，全部在加载时探
明，所以同一个模块既用于 3x CMP 170HX，也用于 2x A100 + 1x CMP 170HX 的混插树。

实验性项目，会改 PCI 桥窗口和厂商 GPU 寄存器，先看[安全说明](#安全与限制)。
AI 协助编写，真实硬件实测通过（见 [`docs/TESTED-CONFIG.md`](docs/TESTED-CONFIG.md)）。
仓库里的地址、总线号、大小、参数都来自一台实测机器，是**示例不是标准**。与
NVIDIA 无关，GPL-2.0。

## 解决什么问题

GPU 挂在 PCIe 交换机下（实测为 PEX88096）时，枚举只给 64 MiB BAR1。放大 BAR1
必须同时放大前面每一级桥窗口，而原内核做不到：桥窗口尺寸计算忽略了 64 GiB BAR
的对齐，且子窗口变大后根预取窗口永不重算。于是放大失败，凡是**必须**要这个大
BAR 的驱动都会在 probe 卡死：

| 现象 | 原因 |
|---|---|
| `NVRM: ... failed to execute Booter: status 0x65`、`RmInitAdapter failed!`、`nvidia-smi` 卡 D 状态 | [cmpunlocker](docs/CMPUNLOCKER.md) `--p2p` 驱动以 64 MiB BAR1 probe，GSP 初始化失败 |
| `cuDeviceCanAccessPeer()` = 0，`nvidia-smi topo -p2p` = `GNS` | 驱动保留 64 MiB 动态 BAR1，P2P 不可用 |

给内核 PCI 核心打补丁能根治，但要为每次内核更新维护自编译内核，在 fnOS / 飞牛OS
这类只发预编译裁剪内核的系统上根本走不通。

本 shim 从外部达成同样的最终状态：一个模块，在任何驱动 probe 前从 initramfs 加载，
只用原内核导出的 PCI 资源 API。装好后每张卡 BAR1 = 64 GiB、BAR3 = 32 MiB，驱动
打出 `NVRM: CMP BAR1: final size = 65536 MB`，P2P 用真实 64 MiB `cuMemcpyPeer`
全方向验证通过（[`tools/p2p_test.py`](tools/p2p_test.py)）。

shim **不做**：解锁显存、实现 BAR1-P2P（都归 cmpunlocker）；也不管 32 位 BAR 和
非预取窗口——PCFG 寄存器偏移是按 CMP 170HX（TU102）实测的，换卡要先核实。

## 安装（配合 cmpunlocker `--p2p`）

cmpunlocker 安装器会重建 initramfs，所以本 shim 要**在它之后**装。启动时 shim 必须
先于 NVIDIA 加载；若 `/etc/initramfs-tools/modules` 里 `nvidia` 排在 shim 前面，安装
脚本会拒绝。

```bash
# 1. 先装 cmpunlocker --p2p（用哪个仓库、参数含义见 docs/CMPUNLOCKER.md）
cd /path/to/cmpunlocker
sudo ./install.sh --p2p --profile=8gb --no-passthrough --no-iommu

# 2. 再装本 shim
cd cmp-rebar-shim
make && make test                 # 模块本体，外加离线验证地址排布器
sudo ./scripts/install.sh --mode=1   # 已发布路径（Config A 实测启动用的就是它）
sudo ./scripts/install.sh --mode=5   # 或者用排布器：混插卡，或孔径放不下固定窗口

# 3. 冷重启（断电再上电）
# 4. 验证
sudo ./scripts/verify.sh
```

第 2 步会：把 `.ko` 装到 `/lib/modules/$(uname -r)/extra/`，写
`/etc/modprobe.d/` 的 `options cmp_rebar_shim mode=N commit=1`，把模块追加到
`/etc/initramfs-tools/modules`，再 `depmod` + `update-initramfs`。`--mode=1`
是已发布的行为（ReBAR 放大 BAR1，再由 PCI 核心在固定 64 GiB 顶层窗口里自己放置），
3x CMP 那台机器冷启动实测用的就是它。`--mode=5` 是排布器：2x A100 + 1x CMP 那台
机器启动的正是这套布局（由同一算法排布），但重构后的提交路径本身是新的——先用
`mode=0` 探一遍。`--opt KEY=VALUE` 追加任意模块参数、可重复，并会拿 `.ko` 的参数表
校验，写错参数名不会让你重启进不去。参数全表见
[`etc/cmp-rebar-shim.conf`](etc/cmp-rebar-shim.conf)，手动与 dracut 等价命令见
[`docs/INSTALL.md`](docs/INSTALL.md)。

若先装了 shim、后装 cmpunlocker，请在其之后重跑 `sudo ./scripts/install.sh`。若
NVIDIA 已以 64 MiB BAR1 加载，靠 initramfs 在**下次**启动让 shim 先跑，而不是往
运行中的驱动上再 insmod。

## 先试（不写硬件）

```bash
make                                # 模块本体，针对当前内核
make test                           # 排布器和脚本，不需要硬件也不需要 root

sudo insmod ./cmp_rebar_shim.ko mode=0    # probe，并打出 mode=5 会写入的布局
dmesg | tail -80
sudo rmmod cmp_rebar_shim
```

`mode=0` 什么都不改，也是看一台陌生机器的正确方式。决定要不要继续的几行：

```text
cmp_rebar_shim: 3 target(s), 9 bridge window(s), host bridge window 0xe20000000-0x7fffffffff, usable 0xe20000000-0x7fffffffff
cmp_rebar_shim: keep 0x1000000000-0x1fffffffff out of the BARs (PCI Bus 0000:00:01.2, window none)
cmp_rebar_shim: packed top window 0x1ffe000000-0x7fffffffff (393248 MiB); BAR1 then BAR3 would need 655360 MiB, the BARs themselves are 327776 MiB
cmp_rebar_shim: 0000:05:00.0 BAR1 0x2000000000+131072 MiB BAR3 0x1ffe000000+32 MiB
```

第三行就是全部理由：同样三张卡，排布后只需 384 GiB 窗口，顺序堆叠要 640 GiB。
`0 target(s)` 表示 PCI ID 一个都没匹配上（看 `cmp_devices`/`peer_devices`），
`no layout fits ...` 表示孔径不答应（见
[`docs/TROUBLESHOOTING.md`](docs/TROUBLESHOOTING.md)）。

仅当 NVIDIA 未加载时可手动 commit：

```bash
sudo rmmod nvidia_uvm nvidia_drm nvidia_modeset nvidia 2>/dev/null || true
sudo insmod ./cmp_rebar_shim.ko mode=5 commit=1   # 应见 "REBAR ctrl now ..." 和大 BAR
sudo modprobe nvidia && sudo modprobe nvidia-uvm
```

shim 失败就别加载 NVIDIA，冷重启。

## 验证

```bash
sudo ./scripts/check_boot_logs.sh   # 只读日志，不调 nvidia-smi
python3 tools/p2p_test.py           # 真实 CUDA P2P 拷贝
```

健康冷启动：所有 `cmp_rebar_shim` 行**先于** `NVRM` 出现，随后
`NVRM: CMP BAR1: final size = 65536 MB`。你机器上地址会不同，以**大小**和这个
顺序为准。`CMP BAR1: keeping stock size` 在有 `RMForceStaticBar1=1` 时是良性的，
以 `final size` 为准。完整期望输出见 [`docs/VERIFY.md`](docs/VERIFY.md)。

## 工作原理

`mode=5 commit=1` 时，在 root 挂载和 NVIDIA probe 之前，shim：

1. 按 `cmp_devices` / `peer_devices` / `peer_class` 找到目标卡，每张都向上走到
   主机桥，按指针记录桥链——总线号只出现在日志里，不参与任何判断；
2. 读每张卡的 ReBAR 能力，卡给出的尺寸才是 shim 能用的尺寸；
3. 把固件留下的现状变成约束：另一个根端口占有的地址段、我们没有重排的交换口的
   窗口、我们没有搬走的设备的预取 BAR；
4. 用 `shim_plan.h` 排布：BAR1 按自身对齐边界一块挨一块地排，每张卡的 BAR3 塞进
   它自己 BAR1 留下的间隙（绝不夹在两个 BAR1 之间），大块先放，在实际空闲的地址段
   里首次适配；孔径放不下时，从声明尺寸最小的那块 BAR1 开始一档一档退，且不越过该
   卡的下限；
5. 拿真实的资源树复核一遍这个答案，然后每张卡强制 D0、经 BAR0 MMIO 解锁 ReBAR
   （`CYA=0x30`、`BAR1_CONFIG=0x8000000a`）、改 BAR1/BAR3、写桥寄存器并回读校验；
   中途失败会 `restore_windows()` 把旧窗口放回去。

`mode=1` 是已发布的行为：通过 ReBAR 放大 BAR1，把尺寸交给 `pci_bus_assign_resources()`，
由 PCI 核心在一个固定 64 GiB 起点的顶层窗口里自己放置。保留它是为了让已经在跑的
配置继续一样地跑，这条路径不使用排布器。

只动预取窗口和被告知的卡，不改内核、发行版预编译模块和 NVIDIA 驱动。细节见
[`docs/HOW-IT-WORKS.md`](docs/HOW-IT-WORKS.md)。

## 排布省下多少

```text
顺序堆叠（固件的做法）                              窗口：640 GiB

  0x2000000000  [BAR1 A100#1   128 GiB  ][BAR3]  . . .
  0x6000000000  [BAR1 A100#2   128 GiB  ][BAR3]  . . .
  0xc000000000  [BAR1 CMP       64 GiB  ][BAR3]  .
                每个 ". " 都是为 32 MiB 的 BAR3 付掉的一整级对齐

压缩排布（mode 5 写入的）                       窗口：384 GiB + 32 MiB

  0x1ffe000000  [BAR3]        <- BAR1#1 的 128 GiB 对齐本来就空着这段
  0x2000000000  [BAR1 A100#1  128 GiB]
  0x4000000000  [BAR1 A100#2  128 GiB][BAR3]   <- 待在自己那格的上方
  0x6ffe000000  [BAR3]        <- BAR1#3 的 64 GiB 对齐本来就空着这段
  0x7000000000  [BAR1 CMP      64 GiB]
```

| 卡 | 顺序堆叠 | 排布后 | BAR 实际占的 |
|---|---:|---:|---:|
| 3x CMP 170HX，64 GiB BAR1 | 384 GiB | 256 GiB + 32 MiB | 192 GiB + 96 MiB |
| 2x A100 + 1x CMP，128/128/64 GiB BAR1 | 640 GiB | 384 GiB + 32 MiB | 320 GiB + 96 MiB |

两行都来自单元测试（`make test`），用的就是本项目实测过的两棵树；`mode=0` 会为**你
的机器**打出同样这两个数。尺寸是**逐卡**从卡里读的：`bar1_gib=0`（默认）就是"这张卡
自己 ReBAR 里声明的最大档"，所以 A100 旁边放 CMP、再放一种源码里从没写过的卡，都不
需要新的尺寸参数。有一个回答我们宁可不信：厂商锁还没开的 CMP 只报**一档**，就是它当前
那一档（实测卡上锁着时报 64 MB，解锁后同一个卡声明十一档、最大到 64 GiB）——照这个值
排出来的卡驱动根本起不来，所以这种卡改用"它的显存必须映射多少"来定尺寸，并用下限把它
钉在该尺寸上；真正提交的那一趟会先解锁再问一次，写进硬件的数因此还是卡自己给的。当孔径
放不下所有卡的请求时，排布器从**声明最小**的 BAR1 开始让，每次只退该卡自己支持的一档；
CMP 不会被压到显存视图以下，除非你允许（`bar1_min_gib`）——半个 BAR1 的 CMP 是驱动起不
来的卡。整个布局写进寄存器之前还会用真实资源树再推导复核一遍。

## 布局（实测树，`mode=1`）

根预取窗口 `0xe40000000-0x7fffffffff`；shim 使用顶层窗口
`0x1000000000-0x6fffffffff`（384 GiB），位于 iGPU 孔径
`0x7fd0000000-0x7fe01fffff` 之下。

| 总线 | 窗口 |
|---|---:|
| 01 / 02 | 384 GiB（CMP 交换树顶部） |
| 03 / 04 | 256 GiB（GPU 05/06 分支） |
| 07 / 08 | 128 GiB（GPU 09 分支） |
| 05 / 06 / 09 | 64 GiB + 32 MiB（每总线一张 CMP） |

最终 BAR：

| GPU | BAR1 | BAR3 |
|---|---|---|
| `05:00.0` | `0x1000000000-0x1fffffffff` | `0x2000000000-0x2001ffffff` |
| `06:00.0` | `0x3000000000-0x3fffffffff` | `0x4000000000-0x4001ffffff` |
| `09:00.0` | `0x5000000000-0x5fffffffff` | `0x6000000000-0x6001ffffff` |

实测环境：3x CMP 170HX（`10de:20c2`）、PEX88096、fnOS `6.18.18.c1107-trim`
（x86_64，gcc 12.2.0）、cmpunlocker `--p2p` `nvidia.ko` 610.57.04、
`amd_iommu=on iommu=pt pcie_aspm=off`。完整配置与日志见
[`docs/TESTED-CONFIG.md`](docs/TESTED-CONFIG.md)。

## 布局（混插树，`mode=5`）

同一个 PEX88096 下挂 2x A100（`10de:20b5`，128 GiB BAR1）+ 1x CMP 170HX
（`10de:20c2`，64 GiB），主机桥窗口 `0xe20000000-0x7fffffffff`：

| 设备 | BAR1 | BAR3 |
|---|---|---|
| `05:00.0`（A100） | `0x2000000000-0x3fffffffff` | `0x1ffe000000-0x1fffffffff` |
| `06:00.0`（A100） | `0x4000000000-0x5fffffffff` | `0x6000000000-0x6001ffffff` |
| `09:00.0`（CMP） | `0x7000000000-0x7fffffffff` | `0x6ffe000000-0x6fffffffff` |

每个 BAR1 都按自身大小对齐、一块挨一块地排，每个 BAR3 都落在它自己 BAR1 留下的间隙
里（不夹在两个 BAR1 之间），顶层窗口就是这六段真正需要的 384 GiB + 32 MiB。那台机器
当时显式写了 `bar1_gib=64 peer_bar1_gib=128`；现在两个都留默认 0，尺寸直接从两张卡的
ReBAR 声明里读（A100 的 128 GiB、CMP 的 64 GiB），配置里不再需要任何具体数字。

## 安全与限制

- 会改桥窗口和 GPU BAR；拓扑不符、顶层窗口被占、PCFG 偏移不对都可能卡死到冷
  重启。先在非生产机测试，并留恢复路径（GRUB 里旧内核、live USB，或能从
  initramfs 移除 shim）。
- 任何一台机器 commit 之前都先跑 `mode=0`。
- 仍然依赖具体硬件：CMP 170HX（TU102）的 PCFG 偏移，以及卡要实现 ReBAR。
  32 位 BAR 与非预取窗口不在范围内；`mode=1` 保留它固定的 64 GiB 起点。
- CMP 的 BAR1 排出来正好等于显存大小——64 GB 显存对应 64 GiB，而这已经是该卡声明的
  最大一档——所以驱动在 BAR1 里没有任何余地给自己留东西。走 BAR1 **mailbox** 访问显存
  的驱动偏偏会在里面留一段缓冲（512 MiB，在 `kern_bus_gm107.c` 里），它的显存视图因此
  比要映射的显存少 512 MiB，就会拒绝登记这张卡，而此刻日志里每个地址都是对的。有余量
  的卡碰不到这个问题：A100 用 128 GiB BAR1 装 80 GiB 显存。BAR1 不可能超过卡自己声明的
  最大档，所以只能改驱动：把那 512 MiB 改成 2 MiB（详见
  [`docs/HOW-IT-WORKS.md`](docs/HOW-IT-WORKS.md#a-bar1-exactly-the-size-of-the-framebuffer)）。
- 只支持一个主机桥：目标卡在两个根端口下会直接拒绝，而不是硬撑。
- 无 DKMS，内核升级后要重编。实测用 `initramfs-tools`。

## 仓库结构

```text
cmp_rebar_shim.c       模块：探树、收集约束、写硬件
shim_plan.h            排布器：纯地址算术，不碰内核也不碰 PCI
tests/test_plan.c      排布器单元测试（主机 gcc，`make test`）
tests/test_scripts.sh  用目录搭出一台机器来考 verify.sh
Makefile               kbuild 封装；`make test`、`make check`
scripts/shim-common.sh 各检查脚本共用的 sysfs/dmesg/modprobe 读取
scripts/install.sh     安装模块 + modprobe 参数 + initramfs
scripts/uninstall.sh   卸载以上
scripts/check_boot_logs.sh  只读启动日志诊断
scripts/verify.sh      拿 BAR 对照日志里的计划 + CUDA P2P 传输测试
tools/p2p_test.py      CUDA P2P 测试（ctypes，无需 nvcc）
docs/                  安装、顺序、原理、验证、排错
etc/                   模块参数全表说明
```

## 贡献

本项目由 AI 协助。若在你机器上跑不通，把本仓库连同你的日志（`dmesg`、`lspci -tv`、
`/proc/iomem`、`mode=0` probe 输出）交给 AI 让它按你的拓扑改，再把改动和前后日志开
PR 提回来。地址算术的错应当落在 `make test` 里——它在没有硬件的机器上就能跑。详见
[`CONTRIBUTING.md`](CONTRIBUTING.md)、[`CHANGELOG.md`](CHANGELOG.md)。

## 许可

GPL-2.0，见 [`LICENSE`](LICENSE)。NVIDIA、CMP 及相关标识为 NVIDIA 公司商标；
本项目与 NVIDIA 无关联、亦未获其背书。
