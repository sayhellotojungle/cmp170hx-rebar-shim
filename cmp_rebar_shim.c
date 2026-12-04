// SPDX-License-Identifier: GPL-2.0
/*
 * cmp_rebar_shim - re-layout GPU BAR1/BAR3 and the PCIe windows in front of
 * them at runtime, without touching the kernel image or any distro prebuilt
 * module.
 *
 * The point is the address space. A big prefetchable BAR has to start at an
 * address aligned to its own size, and a bridge window has to contain
 * everything behind it, so putting BAR3 end to end behind BAR1 costs two
 * alignment steps per card: 32 MiB of real demand paid for with a whole BAR1
 * slot. Servers have aperture to spare; a consumer host bridge often does not,
 * and that is exactly where the resize fails. The packer in shim_plan.h puts
 * BAR3 into the alignment gap BAR1 leaves anyway, works around the ranges the
 * firmware already gave somebody else, and walks BAR1 down the sizes the card
 * supports when the aperture still disagrees.
 *
 * Which cards are there, how many, and where they hang is discovered at load
 * time: nothing here is keyed to a bus number or a card count.
 *
 * Tested on 3x CMP 170HX behind a PEX88096, and on a mixed tree of 2x A100
 * plus 1x CMP 170HX; see docs/TESTED-CONFIG.md. The register offsets are the
 * TU102/GA100 examples validated there - verify them on your own hardware
 * first. This module rewrites PCI windows and unlocks vendor registers; use at
 * your own risk.
 *
 * mode=0 (default)  read-only probe: BARs, ReBAR caps, bridge windows, plus
 *                   the layout mode 5 would write. Changes nothing.
 * mode=2            resource test: can the host bridge window hold what we
 *                   need. In-memory only, no hardware access.
 * mode=1            apply through the PCI core's own allocator, in the layout
 *                   the released version of this module used: the top window
 *                   starts at a fixed 64 GiB and the core places the BARs
 *                   inside it. Kept as the conservative path, so a box that
 *                   booted with it keeps booting with it; the packer is not
 *                   used here. Dry-run unless commit=1 is given as well.
 * mode=5            apply the packed layout with the addresses written
 *                   directly. This is what gets the most BAR1 out of a small
 *                   aperture, and what the mixed A100 + CMP box boots with.
 * mode=3            resize test only: run the BAR1 resize of every target and
 *                   report, without touching any window.
 * mode=4            repair pass: put the BAR type bits back on targets whose
 *                   boot-time assignment failed.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/ioport.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/version.h>

#include "shim_plan.h"

#define DRV_NAME "cmp_rebar_shim"

/*
 * PCFG register layout validated on the CMP 170HX (TU102). These are
 * example values for this card; verify them against your own hardware
 * before adapting the module.
 */
#define CMP_PCFG_OFFSET		0x88000
#define CMP_PCFG_LEN		0x1000
#define CMP_CYA_RESIZE_BAR1	0x724
#define CMP_BAR1_CONFIG		0xDCC
#define CMP_REBAR_CAP_BAR1	0xBBC
#define CMP_REBAR_CTRL_BAR1	0xBC0
#define CMP_REBAR_CAP_BIT	20	/* BIT(20) of the PCFG cap register */
#define CMP_CYA_UNLOCK_KEY	0x30
#define CMP_BAR1_UNLOCK_KEY	0x8000000a
#define REBAR_ENTRY_STRIDE	8
/* The BAR1 a CMP 170HX has to end up with to map its 64 GB framebuffer: the
 * size it needs, not a guess, and the fallback when a card gives us no ReBAR
 * advertisement to read it from.
 */
#define CMP_FB_BAR1		(64ULL << 30)

static int mode = 0;
module_param(mode, int, 0444);
MODULE_PARM_DESC(mode, "0=probe (default), 1=apply through the PCI core (dry-run unless commit=1), 2=resource test, 3=BAR resize test, 4=repair BAR flags, 5=apply the packed layout");

static bool read_mmio = true;
module_param(read_mmio, bool, 0444);
MODULE_PARM_DESC(read_mmio, "probe: read CYA/CAP registers through BAR0");

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "commit even when a driver owns one of the target GPUs");

/* Which device IDs are a CMP, and which are a large-BAR neighbour that shares
 * the window budget but needs no vendor unlock. Comma separated, hex or
 * decimal, e.g. "0x20c2,0x2082".
 */
static char *cmp_devices = "0x20c2,0x2082";
module_param(cmp_devices, charp, 0444);
MODULE_PARM_DESC(cmp_devices, "NVIDIA device IDs treated as a CMP 170HX (default 0x20c2,0x2082)");

static char *peer_devices = "0x20b5,0x20b0,0x20b2,0x20b7";
module_param(peer_devices, charp, 0444);
MODULE_PARM_DESC(peer_devices, "NVIDIA device IDs of large-BAR cards sharing the tree (default 0x20b5,0x20b0,0x20b2,0x20b7: A100)");

static bool peer_class;
module_param(peer_class, bool, 0444);
MODULE_PARM_DESC(peer_class, "also treat any NVIDIA 3D controller with a >=1 GiB prefetchable BAR1 as a peer");

/*
 * Sizes we ask for. 0 means "as big as the card itself advertises", so a tree
 * of different models gets a size per card instead of one size per class; the
 * packer walks whatever it gets down if the aperture disagrees.
 */
static ullong bar1_gib;
module_param(bar1_gib, ullong, 0444);
MODULE_PARM_DESC(bar1_gib, "BAR1 size wanted for each CMP, in GiB; 0 = the largest size that CMP advertises (default)");

static ullong peer_bar1_gib;
module_param(peer_bar1_gib, ullong, 0444);
MODULE_PARM_DESC(peer_bar1_gib, "BAR1 size wanted for each large-BAR peer, in GiB; 0 = the largest size that peer advertises (default)");

/*
 * How far the packer may walk a card down when the aperture disagrees. A CMP's
 * BAR1 is its framebuffer view - a smaller one is a card whose driver cannot
 * initialise - so a CMP stays at its ask unless this says otherwise; a peer
 * uses the big BAR1 only for P2P and may go as small as it will go.
 */
static ullong bar1_min_gib;
module_param(bar1_min_gib, ullong, 0444);
MODULE_PARM_DESC(bar1_min_gib, "smallest BAR1 a CMP may be shrunk to, in GiB; 0 = never shrink it below its ask (default)");

static ullong peer_bar1_min_gib;
module_param(peer_bar1_min_gib, ullong, 0444);
MODULE_PARM_DESC(peer_bar1_min_gib, "smallest BAR1 a peer may be shrunk to, in GiB; 0 = as small as the card allows (default)");

static ullong bar3_mib = 32;
module_param(bar3_mib, ullong, 0444);
MODULE_PARM_DESC(bar3_mib, "BAR3 size to keep for every target, in MiB (default 32)");

static bool fit_auto = true;
module_param(fit_auto, bool, 0444);
MODULE_PARM_DESC(fit_auto, "shrink BAR1 along the sizes the card supports until the layout fits (default); fit_auto=0 fails instead");

/*
 * Where the top window may look. 0 = whatever the host bridge window gives us.
 * A BIOS that gave the box no 64-bit window at all leaves the module with
 * nothing to read that from, so both ends have to be given together then.
 */
static ullong top_start;
module_param(top_start, ullong, 0444);
MODULE_PARM_DESC(top_start, "lowest address the top window may use (default: the host bridge prefetchable start; required together with top_end when the firmware gave no 64-bit window)");

static ullong top_end;
module_param(top_end, ullong, 0444);
MODULE_PARM_DESC(top_end, "highest address the top window may use (default: the host bridge prefetchable end; required together with top_start when the firmware gave no 64-bit window)");

static ullong pcfg_offset = CMP_PCFG_OFFSET;
module_param(pcfg_offset, ullong, 0444);
MODULE_PARM_DESC(pcfg_offset, "BAR0 offset of the PCFG window (default 0x88000, TU102)");

static ullong pcfg_len = CMP_PCFG_LEN;
module_param(pcfg_len, ullong, 0444);
MODULE_PARM_DESC(pcfg_len, "length of the PCFG window (default 0x1000)");

static ullong rebar_ctrl_off;
module_param(rebar_ctrl_off, ullong, 0444);
MODULE_PARM_DESC(rebar_ctrl_off, "offset of the BAR1 ReBAR control register inside the capability; 0 = find it from the BAR ID field");

static u16 cmp_ids[16];
static int n_cmp_ids;
static u16 peer_ids[16];
static int n_peer_ids;

static int parse_ids(const char *s, u16 *ids, int max)
{
	int n = 0;

	while (s && *s && n < max) {
		char *end;
		unsigned long v;

		while (*s == ',' || *s == ' ' || *s == '\t')
			s++;
		if (!*s)
			break;
		v = simple_strtoul(s, &end, 0);
		if (end == s)
			break;
		ids[n++] = (u16)v;
		s = end;
	}
	return n;
}

static bool id_in(const u16 *ids, int n, u16 id)
{
	int i;

	for (i = 0; i < n; i++) {
		if (ids[i] == id)
			return true;
	}
	return false;
}

static bool is_nvidia(const struct pci_dev *dev)
{
	return dev->vendor == PCI_VENDOR_ID_NVIDIA;
}

static bool is_cmp(const struct pci_dev *dev)
{
	return is_nvidia(dev) && id_in(cmp_ids, n_cmp_ids, dev->device);
}

/*
 * Large-BAR devices that share the same switch tree as the CMP cards.
 * They are not resized by this shim (no ReBAR unlock), but the bridge
 * windows in front of them still have to be sized for them, otherwise
 * the whole prefetchable window gets handed to the CMP cards and these
 * devices fail PCI resource assignment ("BAR ... can't assign; no space").
 */
static bool is_a100(const struct pci_dev *dev)
{
	if (!is_nvidia(dev))
		return false;
	if (id_in(peer_ids, n_peer_ids, dev->device))
		return true;
	/* an opt-in catch-all for a card whose device ID nobody has seen yet */
	if (peer_class && (dev->class >> 8) == PCI_CLASS_DISPLAY_3D &&
	    resource_size(&dev->resource[1]) >= SZ_1G)
		return true;
	return false;
}

static struct pci_dev *first_cmp(void)
{
	struct pci_dev *dev;

	for_each_pci_dev(dev) {
		if (is_cmp(dev))
			return dev;
	}
	return NULL;
}

/*
 * The spec puts one {ctrl, cap} pair per supporting BAR after the ReBAR
 * capability register, so BAR1's control normally lives at cap + 0x10. NVIDIA
 * has been seen to lay those pairs out differently, and writing the wrong one
 * silently changes another BAR's size, so match the BAR ID field and only fall
 * back to the spec offset when no entry claims the BAR. rebar_ctrl_off=
 * overrides the search entirely.
 */
static int rebar_ctrl_pos(struct pci_dev *dev, int bar)
{
	int cap = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_REBAR);
	u16 entries;
	u32 reg, ctrl;
	int i, pos;

	if (!cap) {
		pr_err(DRV_NAME ": %s: REBAR capability missing\n",
		       pci_name(dev));
		return 0;
	}
	if (rebar_ctrl_off)
		return cap + rebar_ctrl_off;

	if (pci_read_config_dword(dev, cap + PCI_REBAR_CAP, &reg))
		return 0;
	entries = reg & 0x3f;		/* bits [5:0]: BARs with an entry */
	if (!entries || entries > 16)
		entries = PCI_STD_NUM_BARS;

	for (i = 0; i < entries; i++) {
		pos = cap + PCI_REBAR_CTRL + i * REBAR_ENTRY_STRIDE;
		if (pci_read_config_dword(dev, pos, &ctrl))
			continue;
		if ((ctrl & PCI_REBAR_CTRL_BAR_IDX) == bar)
			return pos;
	}

	pos = cap + PCI_REBAR_CTRL + bar * REBAR_ENTRY_STRIDE;
	pr_info(DRV_NAME ": %s: no ReBAR entry claims BAR%d, using %#x\n",
		pci_name(dev), bar, pos);
	return pos;
}

/* Nothing sane has a bigger BAR1 than this: a computed size above it means the
 * capability was never readable, and 2 PiB of BAR1 would be a nonsense request
 * rather than something the packer could ever place.
 */
#define BAR1_MAX_ASK		SZ_1T

/*
 * Does this card's answer about its own BAR1 sizes deserve to be believed?
 *
 * A CMP whose vendor capability is locked answers with a mask of exactly one
 * size - the one it happens to be sitting at. Measured on the tested box: at
 * cold boot the config-space mask is 0x40 (64 MiB alone) and the PCFG copy of
 * the capability reads 0x400, while the same card after it has been unlocked
 * advertises 0x1ffc0, eleven sizes from 64 MiB up to 64 GiB. Believing the
 * locked answer is not merely wrong, it is wrong in the direction of ruin: the
 * card would be laid out at 64 MiB, which is the size a driver cannot
 * initialise against, and the shim would have written that.
 *
 * Peers are not affected: their capability is not vendor-locked, and the A100s
 * on this box answer the same twelve sizes whether or not the shim has run.
 *
 * A single-entry mask alone is not the test, because a card that really only
 * supports one size legitimately has one. So for a CMP we also look at the
 * PCFG capability the unlock uses. When that cannot be read at all, the answer
 * is assumed untrustworthy: guessing wrong here costs an error message, while
 * guessing wrong the other way costs the machine its GPU.
 */
static bool rebar_answer_locked(struct pci_dev *dev, u32 mask)
{
	void __iomem *pcfg;
	u32 cap;

	if (!is_cmp(dev))
		return false;
	if (hweight32(mask) > 1)
		return false;	/* more than one size: it is answering honestly */
	if (!pci_resource_len(dev, 0) ||
	    pci_resource_len(dev, 0) < pcfg_offset + pcfg_len)
		return true;
	if (!read_mmio)
		return true;	/* not allowed to look, so not allowed to trust */

	/* readl() only: this runs during a probe, which does not enable memory
	 * decode, unlock anything, or otherwise leave a mark.
	 */
	pcfg = ioremap(pci_resource_start(dev, 0) + pcfg_offset, pcfg_len);
	if (!pcfg)
		return true;
	cap = readl(pcfg + CMP_REBAR_CAP_BAR1);
	iounmap(pcfg);
	if (cap == 0xffffffff)
		return true;
	return !(cap & BIT(CMP_REBAR_CAP_BIT));
}

/* The largest BAR1 this card advertises through ReBAR, 0 when it advertises
 * none or will not say (rebar_answer_locked()): the size the card itself says
 * it can reach, which is what "as big as possible" means when the caller did
 * not name a size.
 */
static u64 card_max_bar1(struct pci_dev *dev)
{
	u32 mask = pci_rebar_get_possible_sizes(dev, 1);
	u64 top;

	if (rebar_answer_locked(dev, mask))
		return 0;	/* the caller says why: it knows whether it may unlock */

	/* All ones is what config space says when the device is not answering -
	 * a GPU in D3 has no ReBAR capability to read - and no mask at all is
	 * the same answer in a different form.
	 */
	if (!mask || mask == ~0U)
		return 0;

	top = (u64)SZ_1M << (fls(mask) - 1);
	if (top > BAR1_MAX_ASK) {
		pr_warn(DRV_NAME ": %s: ReBAR mask %#x claims a BAR1 of %llu MiB, ignoring it\n",
			pci_name(dev), mask, top >> 20);
		return 0;
	}
	return top;
}

/*
 * The BAR1 size to ask this particular card for: the parameter when it names
 * one, otherwise the biggest the card advertises. Different models in one tree
 * therefore each get their own size - bar1_gib=0 (the default) is what makes a
 * CMP, an A100 and whatever arrives next need no per-box parameters.
 *
 * Returns 0 when neither answers, which is not something to lay out.
 */
static u64 bar1_want(struct pci_dev *dev, bool cmp)
{
	u64 ask = (cmp ? bar1_gib : peer_bar1_gib) * SZ_1G;
	u64 top = card_max_bar1(dev);

	if (ask)
		return ask;
	if (top)
		return top;
	/* A CMP without a ReBAR advertisement still has to end up able to map
	 * its framebuffer, which is 64 GiB on the card this project was written
	 * for; a peer that advertises nothing is simply not a large-BAR card.
	 */
	if (cmp) {
		pr_info(DRV_NAME ": %s: no ReBAR advertisement, asking for %llu MiB anyway\n",
			pci_name(dev), (u64)CMP_FB_BAR1 >> 20);
		return CMP_FB_BAR1;
	}
	return 0;
}

/*
 * The smallest BAR1 this card may be shrunk to while the packer looks for room.
 * A CMP pinned to its ask by default: below the framebuffer size it is a card
 * whose driver cannot initialise, so the packer has to route around it rather
 * than make it useless. A peer's big BAR1 only buys P2P bandwidth, so it may go
 * as small as the card will go.
 */
static u64 bar1_floor(struct pci_dev *dev, bool cmp, u64 want)
{
	u64 min = (cmp ? bar1_min_gib : peer_bar1_min_gib) * SZ_1G;

	if (!min)
		return cmp ? want : 0;
	if (min > want) {
		/*
		 * "never below X" on a card that was only asked for less than
		 * X is not a contradiction - the card still gets the size it
		 * was asked for and there is nothing to shrink - but the
		 * parameter did not say what it was read to say, so say so.
		 */
		pr_warn(DRV_NAME ": %s: %s floor of %llu MiB is above the %llu MiB asked for: the ask wins, this card cannot give way\n",
			pci_name(dev), cmp ? "bar1_min_gib" : "peer_bar1_min_gib",
			min >> 20, want >> 20);
		return want;
	}
	return min;
}

static resource_size_t dev_pref_size(struct pci_dev *dev)
{
	resource_size_t size = 0;
	int i;

	/*
	 * What we intend the card to end up with, not what the firmware gave
	 * it: the windows in front of it have to be sized for that. The same
	 * resolution the packer uses in mode 5 (bar1_want()), so the two paths
	 * cannot drift apart.
	 */
	if (is_cmp(dev) || is_a100(dev)) {
		u64 want = bar1_want(dev, is_cmp(dev));

		if (!want)
			return 0;
		return want + bar3_mib * SZ_1M;
	}

	for (i = 0; i < PCI_STD_NUM_BARS; i++) {
		struct resource *r = &dev->resource[i];

		if (!(r->flags & IORESOURCE_MEM))
			continue;
		if (!(r->flags & IORESOURCE_PREFETCH))
			continue;
		size += resource_size(r);
	}
	return size;
}

/*
 * Non-prefetchable (32-bit) requirement of one endpoint. The CMP/A100 BAR0
 * is a 16 MiB register window; other devices sum whatever they expose.
 */
static resource_size_t dev_mem_size(struct pci_dev *dev)
{
	resource_size_t size = 0;
	int i;

	if (is_cmp(dev) || is_a100(dev))
		return 16ULL << 20;

	for (i = 0; i < PCI_STD_NUM_BARS; i++) {
		struct resource *r = &dev->resource[i];

		if (!(r->flags & IORESOURCE_MEM))
			continue;
		if (r->flags & IORESOURCE_PREFETCH)
			continue;
		size += resource_size(r);
	}
	return size;
}

static resource_size_t bus_mem_size(struct pci_bus *bus)
{
	struct pci_dev *dev;
	resource_size_t size = 0;
	bool has_bridge = false;

	list_for_each_entry(dev, &bus->devices, bus_list) {
		size += dev_mem_size(dev);
		if (dev->subordinate) {
			size += bus_mem_size(dev->subordinate);
			has_bridge = true;
		}
	}

	if (!size)
		return 0;

	return has_bridge ? ALIGN(size, SZ_16M) : size;
}

static void dump_bridge_chain(struct pci_dev *dev)
{
	struct pci_bus *bus;
	int i;

	for (bus = dev->bus; bus; bus = bus->parent) {
		if (!bus->self)
			continue;

		pr_info(DRV_NAME ":   bridge %s (bus %02x -> %02x)\n",
			pci_name(bus->self), bus->number,
			bus->self->subordinate ? bus->self->subordinate->number : 0);

		for (i = 0; i < PCI_BRIDGE_RESOURCE_NUM; i++) {
			struct resource *r = bus->resource[i];

			if (!r)
				continue;

			pr_info(DRV_NAME ":     win[%d] %#llx-%#llx size=%#llx flags=%#lx%s%s%s\n",
				i,
				(unsigned long long)r->start,
				(unsigned long long)r->end,
				(unsigned long long)resource_size(r),
				r->flags,
				(r->flags & IORESOURCE_UNSET) ? " UNSET" : "",
				(r->flags & IORESOURCE_SIZEALIGN) ? " SIZEALIGN" : "",
				(r->flags & IORESOURCE_STARTALIGN) ? " STARTALIGN" : "");
		}
	}
}

static void probe_one(struct pci_dev *dev)
{
	struct pci_host_bridge *host = pci_find_host_bridge(dev->bus);
	u32 sizes = pci_rebar_get_possible_sizes(dev, 1);
	int ecap = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_REBAR);
	u16 ctrl = 0, cmd = 0;

	pr_info(DRV_NAME ": probe %s vendor=%04x device=%04x\n",
		pci_name(dev), dev->vendor, dev->device);
	pr_info(DRV_NAME ":   host preserve_config=%u size_windows=%u\n",
		host ? host->preserve_config : 0,
		host ? host->size_windows : 0);

	pr_info(DRV_NAME ":   BAR0 start=%#llx len=%#llx flags=%#lx\n",
		(unsigned long long)pci_resource_start(dev, 0),
		(unsigned long long)pci_resource_len(dev, 0),
		pci_resource_flags(dev, 0));
	pr_info(DRV_NAME ":   BAR1 start=%#llx len=%#llx flags=%#lx\n",
		(unsigned long long)pci_resource_start(dev, 1),
		(unsigned long long)pci_resource_len(dev, 1),
		pci_resource_flags(dev, 1));
	pr_info(DRV_NAME ":   BAR3 start=%#llx len=%#llx flags=%#lx\n",
		(unsigned long long)pci_resource_start(dev, 3),
		(unsigned long long)pci_resource_len(dev, 3),
		pci_resource_flags(dev, 3));

	pr_info(DRV_NAME ":   REBAR possible sizes mask=%#x (bit N = 2^N MB)\n",
		sizes);

	if (ecap) {
		pci_read_config_word(dev, ecap + PCI_REBAR_CTRL, &ctrl);
		pr_info(DRV_NAME ":   REBAR ext@%#x ctrl=%#x selected=%u (log2 MB)\n",
			ecap, ctrl,
			(ctrl & PCI_REBAR_CTRL_BAR_SIZE) >>
				PCI_REBAR_CTRL_BAR_SHIFT);
	} else {
		pr_info(DRV_NAME ":   no REBAR extended capability\n");
	}

	pci_read_config_word(dev, PCI_COMMAND, &cmd);
	pr_info(DRV_NAME ":   PCI_COMMAND=%#x (memory decode %s)\n",
		cmd, (cmd & PCI_COMMAND_MEMORY) ? "on" : "off");

	if (read_mmio && pci_resource_len(dev, 0)) {
		void __iomem *pcfg;

		pcfg = ioremap(pci_resource_start(dev, 0) + CMP_PCFG_OFFSET,
			       CMP_PCFG_LEN);
		if (pcfg) {
			u32 cya = readl(pcfg + CMP_CYA_RESIZE_BAR1);
			u32 cfg = readl(pcfg + CMP_BAR1_CONFIG);
			u32 capv = readl(pcfg + CMP_REBAR_CAP_BAR1);

			pr_info(DRV_NAME ":   MMIO CYA=%#x CFG=%#x CAP=%#x%s\n",
				cya, cfg, capv,
				capv == 0xffffffff ?
					" (window not responding)" : "");
			iounmap(pcfg);
		} else {
			pr_info(DRV_NAME ":   ioremap BAR0+%#x failed\n",
				CMP_PCFG_OFFSET);
		}
	}

	dump_bridge_chain(dev);
}

static int resource_test(void)
{
	struct pci_dev *dev = first_cmp();
	struct pci_bus *root;
	resource_size_t sizes[] = { 384ULL * SZ_1G, 448ULL * SZ_1G, 512ULL * SZ_1G };
	resource_size_t aligns[] = { SZ_64G, SZ_1G };
	int i, j;

	if (!dev) {
		pr_err(DRV_NAME ": no CMP device found\n");
		return -ENODEV;
	}

	root = dev->bus;
	while (root->parent)
		root = root->parent;

	pr_info(DRV_NAME ": resource-test on root bus %02x\n", root->number);

	{
		struct resource *r;
		int i;

		for (i = 0; i < ARRAY_SIZE(root->resource); i++) {
			r = root->resource[i];
			if (!r)
				continue;
			pr_info(DRV_NAME ":   root->resource[%d] %#llx-%#llx size=%#llx flags=%#lx\n",
				i, (unsigned long long)r->start,
				(unsigned long long)r->end,
				(unsigned long long)resource_size(r), r->flags);
		}
		pr_info(DRV_NAME ":   iomem_resource %#llx-%#llx\n",
			(unsigned long long)iomem_resource.start,
			(unsigned long long)iomem_resource.end);
	}

	{
		struct pci_bus *b = dev->bus;
		struct resource *win, *root_win;

		while (b->parent && b->parent->parent)
			b = b->parent;
		win = b->resource[2];
		root_win = win ? win->parent : NULL;
		pr_info(DRV_NAME ":   top bridge %s win %#llx-%#llx parent %#llx-%#llx\n",
			b->self ? pci_name(b->self) : "?",
			win ? (unsigned long long)win->start : 0,
			win ? (unsigned long long)win->end : 0,
			root_win ? (unsigned long long)root_win->start : 0,
			root_win ? (unsigned long long)root_win->end : 0);

		for (i = 0; root_win && i < ARRAY_SIZE(sizes); i++) {
			for (j = 0; j < ARRAY_SIZE(aligns); j++) {
				struct resource *r = kzalloc(sizeof(*r), GFP_KERNEL);
				int ret;

				if (!r) {
					pci_dev_put(dev);
					return -ENOMEM;
				}
				r->flags = IORESOURCE_MEM;
				ret = allocate_resource(root_win, r, sizes[i],
							0, ~0ULL, aligns[j], NULL, NULL);
				pr_info(DRV_NAME ":   rootwin alloc %lluG align %lluG -> %d (%#llx-%#llx)\n",
					(unsigned long long)(sizes[i] / SZ_1G),
					(unsigned long long)(aligns[j] / SZ_1G),
					ret, (unsigned long long)r->start,
					(unsigned long long)r->end);
				if (!ret)
					release_resource(r);
				kfree(r);
			}
		}
	}

	for (i = 0; i < ARRAY_SIZE(sizes); i++) {
		for (j = 0; j < ARRAY_SIZE(aligns); j++) {
			struct resource *r;
			int ret;

			r = kzalloc(sizeof(*r), GFP_KERNEL);
			if (!r) {
				pci_dev_put(dev);
				return -ENOMEM;
			}
			r->flags = IORESOURCE_MEM;

			ret = allocate_resource(&iomem_resource, r, sizes[i],
						0, ~0ULL, aligns[j], NULL, NULL);
			pr_info(DRV_NAME ":   iomem alloc %lluG align %lluG -> %d (%#llx-%#llx)\n",
				(unsigned long long)(sizes[i] / SZ_1G),
				(unsigned long long)(aligns[j] / SZ_1G),
				ret,
				(unsigned long long)r->start,
				(unsigned long long)r->end);
			if (!ret)
				release_resource(r);
			kfree(r);
		}
	}

	pci_dev_put(dev);
	return 0;
}

/* ---------------- apply ---------------- */

/* Fixed start of the top window; the allocation test below verifies the
 * exact range CMP_TOP_START..CMP_TOP_START+top_size-1 is free before the
 * commit inserts it there. The 64 GiB start is an example that fits the
 * tested tree; adapt it to your root window layout.
 */
#define CMP_TOP_START	(64ULL << 30)

static bool commit;
module_param(commit, bool, 0444);
MODULE_PARM_DESC(commit, "mode=1: actually rewrite windows (default: dry-run)");

/*
 * Sum the raw prefetchable requirement of everything below a bus. Align
 * only once per bridge (buses that have subordinate buses): aligning each
 * leaf again would round a single 128 GiB A100 BAR plus its 32 MiB BAR3 up
 * to 192 GiB, and two of them would then no longer fit the root window.
 */
static bool bus_has_a100(struct pci_bus *bus);
static bool bus_has_cmp(struct pci_bus *bus);

static resource_size_t bus_pref_size(struct pci_bus *bus)
{
	struct pci_dev *dev;
	resource_size_t size = 0;
	bool has_bridge = false;

	list_for_each_entry(dev, &bus->devices, bus_list) {
		if (dev->subordinate) {
			size += bus_pref_size(dev->subordinate);
			has_bridge = true;
		} else {
			size += dev_pref_size(dev);
		}
	}

	if (!size)
		return 0;

	/*
	 * The A100 branch holds two 64G-aligned 64G+32M windows. Rounding
	 * the raw 128G+64M up to 64G yields 192G, which is 32M short of the
	 * trailing BAR3. Reserve one extra 64G slot for that branch only;
	 * the bus above also contains the CMP and is sized from children.
	 */
	if (has_bridge && bus_has_a100(bus) && !bus_has_cmp(bus))
		return ALIGN(size, SZ_64G) + SZ_64G;

	return has_bridge ? ALIGN(size, SZ_64G) : size;
}

static struct pci_bus *find_top_bus(struct pci_bus *bus)
{
	while (bus->parent && bus->parent->parent)
		bus = bus->parent;
	return bus;
}

static resource_size_t bus_direct_align(struct pci_bus *bus);

static void dump_plan_walk(struct pci_bus *bus, bool is_top)
{
	struct pci_dev *dev;
	struct resource *win = bus->resource[2];
	resource_size_t size = bus_pref_size(bus);
	resource_size_t start = is_top ? CMP_TOP_START : bus_direct_align(bus);

	if (!start)
		start = SZ_64G;

	if (!size || !win)
		return;

	pr_info(DRV_NAME ":   bus %02x%s size=%#llx plan=%#llx-%#llx (cur %#llx-%#llx)\n",
		bus->number, is_top ? " TOP" : "",
		(unsigned long long)size,
		(unsigned long long)start,
		(unsigned long long)(start + size - 1),
		(unsigned long long)win->start,
		(unsigned long long)win->end);

	list_for_each_entry(dev, &bus->devices, bus_list) {
		if (dev->subordinate)
			dump_plan_walk(dev->subordinate, false);
	}
}

static void release_walk(struct pci_bus *bus)
{
	struct pci_dev *dev;
	struct resource *win;

	list_for_each_entry(dev, &bus->devices, bus_list) {
		if (dev->subordinate)
			release_walk(dev->subordinate);
	}

	if (!bus_pref_size(bus))
		return;

	win = bus->resource[2];
	if (win && win->parent)
		release_resource(win);
}

/*
 * Alignment a bus window needs so that a directly attached large BAR can
 * still be placed at an aligned offset inside it: the size of the biggest BAR1
 * that will live there. A 64 GiB CMP BAR1 needs a 64 GiB-aligned window; an
 * A100 taking its advertised 128 GiB needs a 128 GiB-aligned one, which is what
 * this replaced - an earlier version asked for 64 GiB for both and so capped
 * the peer at half its size, the reason that box needed mode 5 at all.
 * Buses whose children are bridges keep the 64 GiB default so the overall
 * tree stays packable.
 */
static resource_size_t bus_direct_align(struct pci_bus *bus)
{
	struct pci_dev *dev;
	resource_size_t align = 0;

	list_for_each_entry(dev, &bus->devices, bus_list) {
		resource_size_t want;

		if (dev->subordinate)
			continue;
		if (!is_cmp(dev) && !is_a100(dev))
			continue;
		want = bar1_want(dev, is_cmp(dev));
		if (want > align)
			align = want;
	}
	return align;
}

static int set_sizes_walk(struct pci_bus *bus, bool is_top)
{
	struct pci_dev *dev;
	struct resource *win;
	resource_size_t size = bus_pref_size(bus);
	resource_size_t align = bus_direct_align(bus);

	if (!size)
		return 0;

	win = bus->resource[2];
	if (!win)
		return 0;

	if (!align)
		align = SZ_64G;

	if (is_top) {
		win->start = CMP_TOP_START;
		win->end = CMP_TOP_START + size - 1;
		win->flags &= ~(IORESOURCE_UNSET | IORESOURCE_STARTALIGN);
	} else {
		win->start = align;
		win->end = align + size - 1;
		win->flags &= ~IORESOURCE_UNSET;
		win->flags |= IORESOURCE_STARTALIGN;
	}
	win->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64;

	list_for_each_entry(dev, &bus->devices, bus_list) {
		if (dev->subordinate) {
			int ret = set_sizes_walk(dev->subordinate, false);

			if (ret)
				return ret;
		}
	}
	return 0;
}

/*
 * Non-prefetchable (32-bit) layout for the A100 branch. The firmware window
 * (fa000000-fc2fffff) is only 35 MiB and already holds the switch, CMP,
 * NVMe and NIC register BARs, so two 16 MiB A100 BAR0s cannot fit. We keep
 * the CMP/NVMe/NIC windows where they are and only move the switch BAR0 down
 * into the free 16 MiB below it, growing the root-port and switch windows
 * over it. This avoids touching the live NVMe/CMP BARs.
 *
 *   bus01 mem : f8000000-fc3fffff (68 MiB)
 *     switch  : f8000000-f8ffffff
 *     bus02   : f9000000-fc3fffff (52 MiB)
 *       A100  : f9000000-faffffff (bus03/04/05/06)
 *       CMP   : fb000000-fbffffff (unchanged)
 *       NVMe  : fc000000-fc0fffff (unchanged)
 *       NIC   : fc200000-fc2fffff (unchanged)
 */
#define CMP_MEM_TOP_START	(0xf8000000ULL)
#define CMP_MEM_TOP_SIZE	(68ULL << 20)
#define CMP_MEM_SUB_START	(0xf9000000ULL)
#define CMP_MEM_SUB_SIZE	(52ULL << 20)

static bool bus_has_a100(struct pci_bus *bus)
{
	struct pci_dev *dev;

	list_for_each_entry(dev, &bus->devices, bus_list) {
		if (is_a100(dev))
			return true;
		if (dev->subordinate && bus_has_a100(dev->subordinate))
			return true;
	}
	return false;
}

static bool bus_has_cmp(struct pci_bus *bus)
{
	struct pci_dev *dev;

	list_for_each_entry(dev, &bus->devices, bus_list) {
		if (is_cmp(dev))
			return true;
		if (dev->subordinate && bus_has_cmp(dev->subordinate))
			return true;
	}
	return false;
}

static void set_mem_sizes_a100(struct pci_bus *bus)
{
	struct pci_dev *dev;
	struct resource *win;
	resource_size_t size;

	if (!bus_has_a100(bus))
		return;

	size = bus_mem_size(bus);
	win = bus->resource[1];
	if (size && win) {
		if (win->parent)
			release_resource(win);
		win->start = SZ_16M;
		win->end = SZ_16M + size - 1;
		win->flags &= ~IORESOURCE_UNSET;
		win->flags |= IORESOURCE_MEM | IORESOURCE_STARTALIGN;
		win->flags &= ~(IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	}

	list_for_each_entry(dev, &bus->devices, bus_list) {
		if (dev->subordinate)
			set_mem_sizes_a100(dev->subordinate);
	}
}

static void dump_mem_plan(struct pci_bus *top_bus, struct pci_dev *sw)
{
	struct resource *win = top_bus->resource[1];

	pr_info(DRV_NAME ":   mem bus %02x TOP size=%#llx plan=%#llx-%#llx (cur %#llx-%#llx)\n",
		top_bus->number, (unsigned long long)CMP_MEM_TOP_SIZE,
		(unsigned long long)CMP_MEM_TOP_START,
		(unsigned long long)(CMP_MEM_TOP_START + CMP_MEM_TOP_SIZE - 1),
		(unsigned long long)win->start,
		(unsigned long long)win->end);
	pr_info(DRV_NAME ":   mem switch %s BAR0 -> %#llx (was %#llx)\n",
		pci_name(sw), (unsigned long long)CMP_MEM_TOP_START,
		(unsigned long long)sw->resource[0].start);
	if (sw->subordinate) {
		win = sw->subordinate->resource[1];
		pr_info(DRV_NAME ":   mem bus %02x size=%#llx plan=%#llx-%#llx (cur %#llx-%#llx)\n",
			sw->subordinate->number,
			(unsigned long long)CMP_MEM_SUB_SIZE,
			(unsigned long long)CMP_MEM_SUB_START,
			(unsigned long long)(CMP_MEM_SUB_START + CMP_MEM_SUB_SIZE - 1),
			(unsigned long long)win->start,
			(unsigned long long)win->end);
	}
}

static int apply_mem_layout(struct pci_bus *top_bus, struct resource *root_mem_win)
{
	struct pci_dev *dev, *sw = NULL;
	struct pci_bus *sub;
	struct resource *win;
	int ret;

	list_for_each_entry(dev, &top_bus->devices, bus_list) {
		if (dev->subordinate) {
			sw = dev;
			break;
		}
	}
	if (!sw)
		return -ENODEV;

	sub = sw->subordinate;

	/* detach the windows we are going to rewrite (children stay attached) */
	win = top_bus->resource[1];
	if (win && win->parent)
		release_resource(win);

	if (sw->resource[0].parent)
		pci_release_resource(sw, 0);

	win = sub->resource[1];
	if (win && win->parent)
		release_resource(win);

	win = top_bus->resource[1];
	win->start = CMP_MEM_TOP_START;
	win->end = CMP_MEM_TOP_START + CMP_MEM_TOP_SIZE - 1;
	win->flags &= ~(IORESOURCE_UNSET | IORESOURCE_STARTALIGN |
			IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	win->flags |= IORESOURCE_MEM;
	ret = request_resource(root_mem_win, win);
	if (ret)
		return ret;

	win = sub->resource[1];
	win->start = CMP_MEM_SUB_START;
	win->end = CMP_MEM_SUB_START + CMP_MEM_SUB_SIZE - 1;
	win->flags &= ~(IORESOURCE_UNSET | IORESOURCE_STARTALIGN |
			IORESOURCE_PREFETCH | IORESOURCE_MEM_64);
	win->flags |= IORESOURCE_MEM;
	ret = request_resource(top_bus->resource[1], win);
	if (ret)
		return ret;

	/* let the PCI core place the switch BAR0 in the 16 MiB hole at f8 */
	sw->resource[0].start = 0;
	sw->resource[0].end = (16ULL << 20) - 1;
	sw->resource[0].flags |= IORESOURCE_MEM | IORESOURCE_SIZEALIGN;

	list_for_each_entry(dev, &sub->devices, bus_list) {
		if (dev->subordinate && bus_has_a100(dev->subordinate))
			set_mem_sizes_a100(dev->subordinate);
	}

	return 0;
}

static void write_bridges_walk(struct pci_bus *bus)
{
	struct pci_dev *dev;

	list_for_each_entry(dev, &bus->devices, bus_list) {
		if (!dev->subordinate)
			continue;
		pci_assign_unassigned_bridge_resources(dev);
		write_bridges_walk(dev->subordinate);
	}
}

/*
 * The CMP hides its BAR1 resize behind a vendor lock.
 *
 * Open it: poke the CYA and BAR1_CONFIG registers in the PCFG window reached
 * through BAR0, which makes the card's own Supported field readable, so that
 * rebar_answer_locked() can be believed. This is a write to the card, so
 * callers that are only looking must not call it. The register values are the
 * ones validated on TU102; see pcfg_offset/pcfg_len if yours differ.
 *
 * Returns 1 when the lock had to be opened, 0 when it was already open, and a
 * negative errno when the card refused.
 */
static int unlock_cap(struct pci_dev *dev)
{
	void __iomem *pcfg;
	u16 cmd;
	u32 cap;
	int ret = 0;

	if (!pci_resource_len(dev, 0)) {
		pr_err(DRV_NAME ": %s: BAR0 is not assigned, cannot reach PCFG\n",
		       pci_name(dev));
		return -ENODEV;
	}
	if (pci_resource_len(dev, 0) < pcfg_offset + pcfg_len) {
		pr_err(DRV_NAME ": %s: BAR0 is %llu bytes, too small for a PCFG window at %#llx\n",
		       pci_name(dev), (u64)pci_resource_len(dev, 0),
		       pcfg_offset);
		return -EOVERFLOW;
	}

	pcfg = ioremap(pci_resource_start(dev, 0) + pcfg_offset, pcfg_len);
	if (!pcfg) {
		pr_err(DRV_NAME ": %s: ioremap PCFG failed\n", pci_name(dev));
		return -ENOMEM;
	}

	pci_read_config_word(dev, PCI_COMMAND, &cmd);
	if (!(cmd & PCI_COMMAND_MEMORY))
		pci_write_config_word(dev, PCI_COMMAND, cmd | PCI_COMMAND_MEMORY);

	cap = readl(pcfg + CMP_REBAR_CAP_BAR1);
	if (cap == 0xffffffff) {
		pr_err(DRV_NAME ": %s: REBAR cap unreadable (%#x)\n",
		       pci_name(dev), cap);
		ret = -EIO;
		goto out;
	}
	if (cap & BIT(CMP_REBAR_CAP_BIT)) {
		ret = 0;		/* somebody (us, on a previous pass) opened it */
		goto out;
	}
	pr_info(DRV_NAME ": %s: REBAR cap locked (%#x), unlocking\n",
		pci_name(dev), cap);

	writel(CMP_CYA_UNLOCK_KEY, pcfg + CMP_CYA_RESIZE_BAR1);
	writel(CMP_BAR1_UNLOCK_KEY, pcfg + CMP_BAR1_CONFIG);
	cap = readl(pcfg + CMP_REBAR_CAP_BAR1);
	if (cap == 0xffffffff || !(cap & BIT(CMP_REBAR_CAP_BIT))) {
		pr_err(DRV_NAME ": %s: unlock did not take (%#x)\n",
		       pci_name(dev), cap);
		ret = -EIO;
		goto out;
	}
	ret = 1;
out:
	pci_write_config_word(dev, PCI_COMMAND, cmd);
	iounmap(pcfg);
	return ret;
}

/* Say how big BAR1 shall be, by writing the size index into the PCFG copy of
 * the ReBAR control register. The capability has to be open already, so this is
 * called right after unlock_cap() (see unlock_rebar()), which also checked that
 * BAR0 is big enough to hold the PCFG window this maps.
 */
static int write_size_index(struct pci_dev *dev, u64 bytes)
{
	void __iomem *pcfg;
	u32 ctrl;
	u16 cmd;
	int idx = pci_rebar_bytes_to_size(bytes);
	int ret = 0;

	/* Same reason unlock_cap() does it: a GPU the driver left in D3 answers
	 * a PCFG read with all ones unless memory decoding is on, and a write
	 * nobody can read back is the failure mode this whole function exists to
	 * catch.
	 */
	pci_read_config_word(dev, PCI_COMMAND, &cmd);
	if (!(cmd & PCI_COMMAND_MEMORY))
		pci_write_config_word(dev, PCI_COMMAND, cmd | PCI_COMMAND_MEMORY);

	pcfg = ioremap(pci_resource_start(dev, 0) + pcfg_offset, pcfg_len);
	if (!pcfg) {
		pr_err(DRV_NAME ": %s: ioremap PCFG failed\n", pci_name(dev));
		ret = -ENOMEM;
		goto out;
	}

	ctrl = readl(pcfg + CMP_REBAR_CTRL_BAR1);
	ctrl &= ~PCI_REBAR_CTRL_BAR_SIZE;
	ctrl |= (u32)idx << PCI_REBAR_CTRL_BAR_SHIFT;
	writel(ctrl, pcfg + CMP_REBAR_CTRL_BAR1);
	ctrl = readl(pcfg + CMP_REBAR_CTRL_BAR1);
	if (((ctrl & PCI_REBAR_CTRL_BAR_SIZE) >> PCI_REBAR_CTRL_BAR_SHIFT) != idx) {
		pr_err(DRV_NAME ": %s: PCFG ctrl reads back %#x, wanted size index %d\n",
		       pci_name(dev), ctrl, idx);
		ret = -EIO;
		goto out;
	}
	pr_info(DRV_NAME ": %s: REBAR ctrl now %#x (size=%u, %llu MiB)\n",
		pci_name(dev), ctrl, (ctrl >> 8) & 0x3f, bytes >> 20);
out:
	iounmap(pcfg);
	pci_write_config_word(dev, PCI_COMMAND, cmd);
	return ret;
}

/* The two steps a CMP needs: open the lock the card's resize hides behind, then
 * tell it how big to make BAR1.
 */
/* The two steps a CMP needs in one call: open the lock the card hides its
 * resize behind, then tell it how big to make BAR1.
 */
static int unlock_rebar(struct pci_dev *dev, u64 bytes)
{
	int ret = unlock_cap(dev);

	if (ret < 0)
		return ret;
	return write_size_index(dev, bytes);
}

/*
 * How big this card's BAR1 should be, asking the card when the caller did not
 * name a size, and printing the reason whenever there is no size to be had.
 *
 * Asking is what a locked CMP cannot answer to: it reports only the size it is
 * sitting at (see rebar_answer_locked()), and bar1_want() then falls back to
 * the size its framebuffer needs. Unlocking is a write, so it happens here only
 * when the caller is committing - the same path that unlocks the card to
 * program the BAR a moment later anyway. A dry run does not get to find out
 * what the card would have said, and says so in the log instead.
 */
static int ask_bar1(struct pci_dev *dev, bool cmp, bool do_commit, u64 *bytes)
{
	u64 named = cmp ? bar1_gib : peer_bar1_gib;
	bool locked = false;
	u32 mask = 0;
	u64 want;

	*bytes = 0;

	if (!named && cmp) {
		mask = pci_rebar_get_possible_sizes(dev, 1);
		locked = rebar_answer_locked(dev, mask);
		if (locked && do_commit) {
			if (unlock_cap(dev) < 0)
				return -EIO;
			mask = pci_rebar_get_possible_sizes(dev, 1);
			locked = rebar_answer_locked(dev, mask);
		}
	}

	want = bar1_want(dev, cmp);
	if (!want) {
		pr_err(DRV_NAME ": %s: no BAR1 size to ask for: the card advertises none and %s is 0\n",
		       pci_name(dev), cmp ? "bar1_gib" : "peer_bar1_gib");
		return -EINVAL;
	}
	if (locked) {
		/* Not an answer to rely on, so say whose number it is, and let
		 * the floor keep the packer from shrinking a card nobody measured.
		 */
		if (do_commit)
			pr_err(DRV_NAME ": %s: BAR1 sizes still unreadable, its ReBAR capability is locked after the unlock (mask %#x): asking for the %llu MiB its framebuffer needs, the size this card is expected to reach, and the packer will not shrink it below that\n",
			       pci_name(dev), mask, want >> 20);
		else
			pr_info(DRV_NAME ": %s: BAR1 sizes unreadable, its ReBAR capability is locked (mask %#x): this %llu MiB is the size its framebuffer needs, not an answer from the card. The committed path unlocks it and asks it again\n",
				pci_name(dev), mask, want >> 20);
	}
	*bytes = want;
	return 0;
}

static int prepare_gpu(struct pci_dev *dev, bool do_commit)
{
	struct resource *r1 = &dev->resource[1];
	struct resource *r3 = &dev->resource[3];
	u64 want = 0;
	u16 cmd = 0;

	if (ask_bar1(dev, is_cmp(dev), do_commit, &want))
		return -EINVAL;

	pr_info(DRV_NAME ": GPU %s: BAR1 %#llx/%#llx BAR3 %#llx/%#llx -> %llu MiB/%llu MiB\n",
		pci_name(dev),
		(unsigned long long)r1->start,
		(unsigned long long)resource_size(r1),
		(unsigned long long)r3->start,
		(unsigned long long)resource_size(r3),
		want >> 20, bar3_mib);

	if (!do_commit)
		return 0;

	/* The driver may have left the GPU in D3; wake it before touching BAR0. */
	if (pci_set_power_state(dev, PCI_D0))
		pr_warn(DRV_NAME ": %s: could not force D0\n", pci_name(dev));

	msleep(20);

	pci_read_config_word(dev, PCI_COMMAND, &cmd);
	if (cmd & PCI_COMMAND_MEMORY)
		pci_write_config_word(dev, PCI_COMMAND,
				      cmd & ~PCI_COMMAND_MEMORY);

	if (unlock_rebar(dev, want)) {
		pci_write_config_word(dev, PCI_COMMAND, cmd);
		return -EIO;
	}

	pci_release_resource(dev, 1);
	pci_release_resource(dev, 3);

	/* size only: the PCI core picks the address in this mode */
	r1->start = 0;
	r1->end = want - 1;
	r1->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH |
		     IORESOURCE_MEM_64 | IORESOURCE_SIZEALIGN;

	r3->start = 0;
	r3->end = bar3_mib * SZ_1M - 1;
	r3->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH |
		     IORESOURCE_MEM_64 | IORESOURCE_SIZEALIGN;

	/* keep memory decode off until the new windows are live */
	return 0;
}

/*
 * The A100 was left with all-zero resources after its initial assignment
 * failed, so the PCI core no longer knows it wants a 128 GiB BAR1. Put the
 * size/type back into the resource tree (no hardware unlock needed) so the
 * re-assignment below can actually place it.
 */
static int prepare_a100(struct pci_dev *dev)
{
	struct resource *r0 = &dev->resource[0];
	struct resource *r1 = &dev->resource[1];
	struct resource *r3 = &dev->resource[3];
	u32 sizes = pci_rebar_get_possible_sizes(dev, 1);
	u64 want = bar1_want(dev, false);
	int idx = pci_rebar_bytes_to_size(want);
	int cap = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_REBAR);
	int pos;
	u32 ctrl;
	u16 cmd = 0;

	if (!want) {
		pr_err(DRV_NAME ": %s: no BAR1 size to ask for: the card advertises none and peer_bar1_gib is 0\n",
		       pci_name(dev));
		return -EINVAL;
	}

	pr_info(DRV_NAME ": peer %s: possible BAR1 sizes=%#x, %llu MiB index=%d\n",
		pci_name(dev), sizes, want >> 20, idx);

	if (!(sizes & BIT(idx))) {
		pr_err(DRV_NAME ": %s: %llu MiB BAR1 not supported\n",
		       pci_name(dev), want >> 20);
		return -EOPNOTSUPP;
	}
	if (!cap) {
		pr_err(DRV_NAME ": %s: REBAR capability missing\n",
		       pci_name(dev));
		return -ENODEV;
	}

	if (r0->parent)
		pci_release_resource(dev, 0);
	if (r1->parent)
		pci_release_resource(dev, 1);
	if (r3->parent)
		pci_release_resource(dev, 3);

	/*
	 * Restore the type bits first. After the failed boot-time
	 * assignment BAR1 only carries IORESOURCE_UNSET, and
	 * pci_resize_resource() rejects a resource without IORESOURCE_MEM.
	 */
	r0->start = 0;
	r0->end = (16ULL << 20) - 1;
	r0->flags |= IORESOURCE_MEM | IORESOURCE_SIZEALIGN;

	r1->start = 0;
	r1->end = want - 1;
	r1->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH |
		     IORESOURCE_MEM_64 | IORESOURCE_SIZEALIGN |
		     IORESOURCE_UNSET |
		     PCI_BASE_ADDRESS_MEM_TYPE_64 |
		     PCI_BASE_ADDRESS_MEM_PREFETCH;

	r3->start = 0;
	r3->end = bar3_mib * SZ_1M - 1;
	r3->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH |
		     IORESOURCE_MEM_64 | IORESOURCE_SIZEALIGN |
		     PCI_BASE_ADDRESS_MEM_TYPE_64 |
		     PCI_BASE_ADDRESS_MEM_PREFETCH;

	/*
	 * Shrink BAR1 to what was asked for. The firmware leaves these cards
	 * at their largest size, which cannot always be packed twice in the
	 * aperture the host bridge has.
	 *
	 * Write the control register directly rather than going through
	 * pci_resize_resource(): that helper also reassigns immediately, which
	 * fails before our windows exist. Assignment is left to
	 * pci_bus_assign_resources() by the caller. The position comes from the
	 * BAR ID field of the capability, not from a fixed offset.
	 */
	pos = rebar_ctrl_pos(dev, 1);
	if (!pos)
		return -ENODEV;

	pci_read_config_word(dev, PCI_COMMAND, &cmd);
	pci_write_config_word(dev, PCI_COMMAND, cmd & ~PCI_COMMAND_MEMORY);
	pci_read_config_dword(dev, pos, &ctrl);
	ctrl &= ~PCI_REBAR_CTRL_BAR_SIZE;
	ctrl |= (u32)idx << PCI_REBAR_CTRL_BAR_SHIFT;
	pci_write_config_dword(dev, pos, ctrl);
	if (pci_read_config_dword(dev, pos, &ctrl))
		return -EIO;
	if (((ctrl & PCI_REBAR_CTRL_BAR_SIZE) >> PCI_REBAR_CTRL_BAR_SHIFT) != idx) {
		pr_err(DRV_NAME ": %s: BAR1 ctrl @%#x reads back %#x, wanted size index %d\n",
		       pci_name(dev), pos, ctrl, idx);
		return -EIO;
	}
	pr_info(DRV_NAME ": %s: BAR1 ctrl @%#x now %#x (size idx=%u)\n",
		pci_name(dev), pos, ctrl,
		(ctrl & PCI_REBAR_CTRL_BAR_SIZE) >> PCI_REBAR_CTRL_BAR_SHIFT);

	return 0;
}

static void enable_gpu(struct pci_dev *dev)
{
	u16 cmd = 0;

	pci_read_config_word(dev, PCI_COMMAND, &cmd);
	pci_write_config_word(dev, PCI_COMMAND, cmd | PCI_COMMAND_MEMORY);
}

/*
 * Check whether [start, end] is free in @root, ignoring @ignore and its
 * subtree. This lets the dry-run/commit test the final top window without
 * first tearing down the firmware-assigned top window that will be replaced.
 */
static bool range_conflicts(struct resource *root, struct resource *ignore,
			    resource_size_t start, resource_size_t end)
{
	struct resource *r;

	for (r = root->child; r; r = r->sibling) {
		if (r == ignore)
			continue;
		if (r->end < start || r->start > end)
			continue;
		return true;
	}
	return false;
}

static int apply(bool do_commit)
{
	struct pci_dev *dev, *gpu;
	struct pci_bus *top_bus;
	struct resource *top_win, *root_win;
	struct resource *top_mem_win, *root_mem_win;
	resource_size_t top_size;
	bool have_a100 = false;
	int ret;

	gpu = first_cmp();
	if (!gpu) {
		pr_err(DRV_NAME ": no CMP device\n");
		return -ENODEV;
	}

	for_each_pci_dev(dev) {
		if (is_a100(dev))
			have_a100 = true;
	}

	top_bus = find_top_bus(gpu->bus);
	top_win = top_bus->resource[2];
	root_win = top_win ? top_win->parent : NULL;
	top_mem_win = top_bus->resource[1];
	root_mem_win = top_mem_win ? top_mem_win->parent : NULL;

	pr_info(DRV_NAME ": apply commit=%d top bus %02x bridge %s\n",
		do_commit, top_bus->number,
		top_bus->self ? pci_name(top_bus->self) : "?");

	if (!top_win || !root_win) {
		pr_err(DRV_NAME ": top window/root window missing\n");
		pci_dev_put(gpu);
		return -ENODEV;
	}

	top_size = bus_pref_size(top_bus);
	pr_info(DRV_NAME ": root window %#llx-%#llx, top needs %#llx\n",
		(unsigned long long)root_win->start,
		(unsigned long long)root_win->end,
		(unsigned long long)top_size);

	pr_info(DRV_NAME ": top size %#llx (CMP + all large-BAR devices below)\n",
		(unsigned long long)top_size);

	dump_plan_walk(top_bus, true);

	if (have_a100 && top_mem_win && root_mem_win) {
		struct pci_dev *sw = NULL;
		resource_size_t mem_end = CMP_MEM_TOP_START +
					  CMP_MEM_TOP_SIZE - 1;

		list_for_each_entry(dev, &top_bus->devices, bus_list) {
			if (dev->subordinate) {
				sw = dev;
				break;
			}
		}

		pr_info(DRV_NAME ": mem root window %#llx-%#llx, top plan %#llx-%#llx\n",
			(unsigned long long)root_mem_win->start,
			(unsigned long long)root_mem_win->end,
			(unsigned long long)CMP_MEM_TOP_START,
			(unsigned long long)mem_end);
		if (sw)
			dump_mem_plan(top_bus, sw);

		if (!sw || mem_end > root_mem_win->end ||
		    CMP_MEM_TOP_START < root_mem_win->start ||
		    range_conflicts(root_mem_win, top_mem_win,
				    CMP_MEM_TOP_START, mem_end)) {
			pr_err(DRV_NAME ": mem window %#llx-%#llx does not fit in root window %#llx-%#llx\n",
			       (unsigned long long)CMP_MEM_TOP_START,
			       (unsigned long long)mem_end,
			       (unsigned long long)root_mem_win->start,
			       (unsigned long long)root_mem_win->end);
			pci_dev_put(gpu);
			return -EBUSY;
		}
		pr_info(DRV_NAME ": mem allocation test: ret=0 %#llx-%#llx\n",
			(unsigned long long)CMP_MEM_TOP_START,
			(unsigned long long)mem_end);
	}

	for_each_pci_dev(dev) {
		if (is_cmp(dev))
			prepare_gpu(dev, false);
	}

	{
		resource_size_t top_end = CMP_TOP_START + top_size - 1;

		if (top_end > root_win->end ||
		    CMP_TOP_START < root_win->start ||
		    range_conflicts(root_win, top_win,
				    CMP_TOP_START, top_end)) {
			pr_err(DRV_NAME ": top window %#llx-%#llx does not fit in root window %#llx-%#llx\n",
			       (unsigned long long)CMP_TOP_START,
			       (unsigned long long)top_end,
			       (unsigned long long)root_win->start,
			       (unsigned long long)root_win->end);
			pci_dev_put(gpu);
			return -EBUSY;
		}
		pr_info(DRV_NAME ": top allocation test: ret=0 %#llx-%#llx\n",
			(unsigned long long)CMP_TOP_START,
			(unsigned long long)top_end);
	}

	for_each_pci_dev(dev) {
		if (is_a100(dev)) {
			u32 sz = pci_rebar_get_possible_sizes(dev, 1);

			pr_info(DRV_NAME ": A100 %s BAR1 sizes=%#x 64G idx=%d\n",
				pci_name(dev), sz,
				pci_rebar_bytes_to_size(64ULL << 30));
		}
	}

	if (!do_commit) {
		pr_info(DRV_NAME ": dry-run only (commit=1 to apply)\n");
		pci_dev_put(gpu);
		return 0;
	}

	for_each_pci_dev(dev) {
		if (is_cmp(dev)) {
			ret = prepare_gpu(dev, true);
			if (ret) {
				pci_dev_put(gpu);
				return ret;
			}
		} else if (is_a100(dev)) {
			ret = prepare_a100(dev);
			if (ret) {
				pci_dev_put(gpu);
				return ret;
			}
		}
	}

	if (have_a100 && top_mem_win && root_mem_win) {
		ret = apply_mem_layout(top_bus, root_mem_win);
		pr_info(DRV_NAME ": mem layout -> %d\n", ret);
		if (ret) {
			pci_dev_put(gpu);
			return ret;
		}
	}

	release_walk(top_bus);

	ret = set_sizes_walk(top_bus, true);
	if (ret) {
		pci_dev_put(gpu);
		return ret;
	}

	ret = request_resource(root_win, top_win);
	pr_info(DRV_NAME ": top insert %#llx-%#llx -> %d\n",
		(unsigned long long)top_win->start,
		(unsigned long long)top_win->end, ret);
	if (ret) {
		pci_dev_put(gpu);
		return ret;
	}

	pci_bus_assign_resources(top_bus);
	pr_info(DRV_NAME ": pci_bus_assign_resources done\n");

	if (top_bus->self)
		pci_assign_unassigned_bridge_resources(top_bus->self);
	write_bridges_walk(top_bus);
	pr_info(DRV_NAME ": bridge registers written\n");

	for_each_pci_dev(dev) {
		if (!is_cmp(dev))
			continue;
		enable_gpu(dev);
		pr_info(DRV_NAME ": verify %s BAR1 %#llx-%#llx len=%#llx flags=%#lx BAR3 %#llx-%#llx len=%#llx\n",
			pci_name(dev),
			(unsigned long long)dev->resource[1].start,
			(unsigned long long)dev->resource[1].end,
			(unsigned long long)resource_size(&dev->resource[1]),
			dev->resource[1].flags,
			(unsigned long long)dev->resource[3].start,
			(unsigned long long)dev->resource[3].end,
			(unsigned long long)resource_size(&dev->resource[3]));
	}

	pci_dev_put(gpu);
	return 0;
}

static int resize_a100_test(void)
{
	struct pci_dev *dev;
	int ret = 0;

	for_each_pci_dev(dev) {
		int r;

		if (!is_a100(dev))
			continue;
		r = prepare_a100(dev);
		pr_info(DRV_NAME ": resize test %s -> %d, BAR1 len now %#llx\n",
			pci_name(dev), r,
			(unsigned long long)resource_size(&dev->resource[1]));
		if (r)
			ret = r;
	}
	return ret;
}

/* ------------------------------------------------------------------ */
/* config space writes                                                */
/*                                                                    */
/* Every write here is followed by a read-back, because a rejected    */
/* write to a BAR or a window register is otherwise silent until the   */
/* device stops answering.                                            */
/* ------------------------------------------------------------------ */

static int a100_rebar_set_bar1(struct pci_dev *dev, u64 bytes)
{
	u32 sizes = pci_rebar_get_possible_sizes(dev, 1);
	int idx = pci_rebar_bytes_to_size(bytes);
	int pos;
	u32 ctrl;

	if (!(sizes & BIT(idx))) {
		pr_err(DRV_NAME ": %s: BAR1 size %llu MiB unsupported (mask %#x)\n",
		       pci_name(dev), bytes >> 20, sizes);
		return -EOPNOTSUPP;
	}

	pos = rebar_ctrl_pos(dev, 1);
	if (!pos)
		return -ENODEV;

	if (pci_read_config_dword(dev, pos, &ctrl))
		return -EIO;
	ctrl &= ~PCI_REBAR_CTRL_BAR_SIZE;
	ctrl |= (u32)idx << PCI_REBAR_CTRL_BAR_SHIFT;
	pci_write_config_dword(dev, pos, ctrl);
	if (pci_read_config_dword(dev, pos, &ctrl))
		return -EIO;
	if (((ctrl & PCI_REBAR_CTRL_BAR_SIZE) >> PCI_REBAR_CTRL_BAR_SHIFT) != idx) {
		pr_err(DRV_NAME ": %s: BAR1 ctrl @%#x reads back %#x, wanted size index %d\n",
		       pci_name(dev), pos, ctrl, idx);
		return -EIO;
	}
	pr_info(DRV_NAME ": %s: ReBAR BAR1 -> %llu MiB (ctrl %#x @%#x)\n",
		pci_name(dev), bytes >> 20, ctrl, pos);
	return 0;
}

static void write_bridge_mem_window(struct pci_dev *bridge, u64 start,
				    u64 end)
{
	if (!start || end <= start)
		return;
	pci_write_config_word(bridge, PCI_MEMORY_BASE,
			      (u16)((u32)start >> 16));
	pci_write_config_word(bridge, PCI_MEMORY_LIMIT,
			      (u16)((u32)end >> 16));
}

static void write_bridge_pref_window(struct pci_dev *bridge, u64 start,
				     u64 end)
{
	unsigned base_w, limit_w;
	u64 base_u, limit_u;

	/* the same pair of functions the read-back uses, so that what is written
	 * and what is checked cannot drift apart again */
	shim_pref_window_encode(start, end, &base_w, &limit_w, &base_u, &limit_u);
	pci_write_config_word(bridge, PCI_PREF_MEMORY_BASE, (u16)base_w);
	pci_write_config_word(bridge, PCI_PREF_MEMORY_LIMIT, (u16)limit_w);
	pci_write_config_dword(bridge, PCI_PREF_BASE_UPPER32, (u32)base_u);
	pci_write_config_dword(bridge, PCI_PREF_LIMIT_UPPER32, (u32)limit_u);
}

/* The window a bridge decodes, from all four of its registers. See
 * shim_pref_window_decode(): the two upper dwords are not the window, they are
 * half of it.
 */
static int read_bridge_pref_window(struct pci_dev *bridge, u64 *start, u64 *end)
{
	u16 base_w = 0, limit_w = 0;
	u32 base_u = 0, limit_u = 0;

	if (pci_read_config_word(bridge, PCI_PREF_MEMORY_BASE, &base_w) ||
	    pci_read_config_word(bridge, PCI_PREF_MEMORY_LIMIT, &limit_w) ||
	    pci_read_config_dword(bridge, PCI_PREF_BASE_UPPER32, &base_u) ||
	    pci_read_config_dword(bridge, PCI_PREF_LIMIT_UPPER32, &limit_u))
		return -EIO;
	shim_pref_window_decode(base_w, (u64)base_u, limit_w, (u64)limit_u,
				start, end);
	return 0;
}

static void write_bar64(struct pci_dev *dev, int resno, u64 start)
{
	int off = PCI_BASE_ADDRESS_0 + resno * 4;
	u32 low = (u32)start | PCI_BASE_ADDRESS_MEM_TYPE_64 |
		  PCI_BASE_ADDRESS_MEM_PREFETCH;

	pci_write_config_dword(dev, off, 0);
	pci_write_config_dword(dev, off + 4, (u32)(start >> 32));
	pci_write_config_dword(dev, off, low);
}

static void gpu_decode(struct pci_dev *dev, bool on)
{
	u16 cmd = 0;

	if (pci_read_config_word(dev, PCI_COMMAND, &cmd))
		return;
	if (on)
		cmd |= PCI_COMMAND_MEMORY;
	else
		cmd &= ~PCI_COMMAND_MEMORY;
	pci_write_config_word(dev, PCI_COMMAND, cmd);
}

/* ------------------------------------------------------------------ */
/* mode 5: the packed layout                                          */
/*                                                                    */
/* Everything here is discovered at load time: which cards are there, */
/* how many, and where they hang. No bus number, slot or card count   */
/* is baked in, so a different mix of cards needs a module parameter  */
/* at most, never a code change. The addresses come from shim_pack     */
/* (shim_plan.h), which is what keeps the prefetchable window small:  */
/* BAR3 goes into the alignment gap its BAR1 leaves anyway instead of */
/* being appended behind it.                                          */
/* ------------------------------------------------------------------ */

struct shim_target {
	struct pci_dev *pdev;
	bool cmp;			/* needs the vendor PCFG unlock */
	u64 want;			/* BAR1 size we asked for */
	u64 floor;			/* never shrink this card below it */
	u64 supported[SHIM_MAX_SIZES];	/* BAR1 sizes the card offers */
	int nsupported;
	int bus_idx;			/* index into tree.bus[] */
	/* from the plan */
	u64 bar1, bar3;
	u64 bar1_start, bar3_start;
};

/*
 * Who told us the range the layout may live in. The difference matters when
 * something goes wrong: the first two are the firmware's own answer, the third
 * is a range the operator asserted and the kernel never confirmed.
 */
enum shim_aperture {
	APERTURE_HOST_BRIDGE,	/* the top window's parent, as the kernel filed it */
	APERTURE_ROOT_BUS,	/* bus 00's own prefetchable window, reached around
				 * a top window the kernel never inserted
				 */
	APERTURE_GIVEN,		/* top_start= / top_end=: this box has no 64-bit
				 * window to be found and the operator named one
				 */
};

struct shim_tree {
	struct pci_bus *bus[SHIM_MAX_BUS];
	int parent[SHIM_MAX_BUS];
	int nbuses;
	struct shim_target tg[SHIM_MAX_DEVS];
	int ntargets;
	struct pci_bus *top;
	struct resource *top_res;	/* top->resource[2] */
	struct resource *root_res;	/* the aperture the layout goes inside,
					 * always set once pick_aperture() is happy
					 */
	enum shim_aperture aperture;
	u64 lo, hi;			/* what the user allows us to use */
	struct shim_plan plan;
	struct shim_range old_win[SHIM_MAX_BUS];	/* for the failure path */
	int old_saved[SHIM_MAX_BUS];
};

/* How the summary line is to name the range the layout was built inside. */
static const char *aperture_src(enum shim_aperture a)
{
	switch (a) {
	case APERTURE_ROOT_BUS:
		return "root bus prefetchable window";
	case APERTURE_GIVEN:
		return "range given by top_start/top_end";
	default:
		return "host bridge window";
	}
}

static u64 asked_bytes(const struct shim_tree *t);

static void tree_put(struct shim_tree *t)
{
	int i;

	for (i = 0; i < t->ntargets; i++) {
		if (t->tg[i].pdev) {
			pci_dev_put(t->tg[i].pdev);
			t->tg[i].pdev = NULL;
		}
	}
	t->ntargets = 0;
}

static int tree_add_bus(struct shim_tree *t, struct pci_bus *bus, int parent)
{
	int i;

	for (i = 0; i < t->nbuses; i++) {
		if (t->bus[i] == bus)
			return i;
	}
	if (t->nbuses >= SHIM_MAX_BUS)
		return -ENOSPC;
	t->bus[t->nbuses] = bus;
	t->parent[t->nbuses] = parent;
	return t->nbuses++;
}

/* Is @bus one of the bridges whose window we lay out? */
static bool tree_has_bus(const struct shim_tree *t, struct pci_bus *bus)
{
	int i;

	for (i = 0; i < t->nbuses; i++) {
		if (t->bus[i] == bus)
			return true;
	}
	return false;
}

static bool is_target(struct pci_dev *dev)
{
	return is_cmp(dev) || is_a100(dev);
}

/*
 * Sizes we are willing to use for this card's BAR1, largest first.
 *
 * What we were asked for is always in the list. The ReBAR mask only says what
 * the card's own firmware advertises: mode 1 can only get an advertised size
 * from the PCI core, while mode 5 writes the BAR register itself and lets the
 * read-back decide. So the mask shapes what we may shrink *to*, and a request
 * above it is reported instead of being silently downgraded.
 */
static int target_ladder(struct pci_dev *dev, u64 want, u64 *sizes, int max)
{
	u32 mask = pci_rebar_get_possible_sizes(dev, 1);
	int n = 0, i;

	if (!is_power_of_2(want) || want < SZ_1M) {
		pr_err(DRV_NAME ": %s: BAR1 size %#llx is not a power-of-two size\n",
		       pci_name(dev), want);
		return 0;
	}
	if (max < 1)
		return 0;
	sizes[n++] = want;

	for (i = 31; i >= 0 && n < max; i--) {
		u64 sz = (u64)SZ_1M << i;

		if (!(mask & BIT(i)) || sz >= want)
			continue;
		sizes[n++] = sz;
	}

	if (!mask) {
		pr_info(DRV_NAME ": %s: no ReBAR mask for BAR1 (reads 0), asking for %llu MiB and nothing to shrink to\n",
			pci_name(dev), want >> 20);
	} else if (!(mask & BIT(order_base_2(want) - 20))) {
		u64 top = (u64)SZ_1M << (fls(mask) - 1);

		pr_info(DRV_NAME ": %s: ReBAR advertises up to %llu MiB for BAR1, %llu MiB only works pinned to a register\n",
			pci_name(dev), top >> 20, want >> 20);
	}
	return n;
}

/*
 * The range the operator named when the firmware named none. Claimed from
 * iomem_resource so that it shows up in /proc/iomem and so that a range
 * overlapping System RAM or another driver's region is refused there instead of
 * on the card. One module load makes at most one claim.
 */
static struct resource given_aperture;
static bool given_aperture_claimed;
/*
 * Once a commit has put the windows in the tree and in the bridge registers,
 * the claim has to outlive the module: dropping it at unload would let the
 * allocator hand out a range the hardware is decoding. Only an attempt that
 * never got that far is dropped.
 */
static bool given_aperture_keep;
static const char given_aperture_name[] =
	DRV_NAME " 64-bit MMIO from top_start/top_end";

static int claim_given_aperture(struct shim_tree *t)
{
	u64 lo, hi;
	int ret;

	if (!top_start || !top_end) {
		pr_err(DRV_NAME ": no 64-bit window to work inside: %s's prefetchable window has no parent and bus %02x has none either, so the firmware gave this box no 64-bit MMIO at all. The cards ask for %llu MiB; either give the chipset that much 64-bit decoding (Above 4G Decoding, MMIOH base and size) or name a range you know it decodes with top_start= and top_end= together\n",
		       pci_name(t->top->self),
		       t->top->parent ? t->top->parent->number : 0,
		       asked_bytes(t) >> 20);
		return -ENODEV;
	}
	lo = top_start;
	hi = top_end;
	if (hi <= lo) {
		pr_err(DRV_NAME ": top_start=%#llx is not below top_end=%#llx\n",
		       lo, hi);
		return -ERANGE;
	}

	if (!given_aperture_claimed) {
		given_aperture.name = given_aperture_name;
		given_aperture.start = lo;
		given_aperture.end = hi;
		given_aperture.flags = IORESOURCE_MEM | IORESOURCE_PREFETCH;
		ret = request_resource(&iomem_resource, &given_aperture);
		if (ret) {
			pr_err(DRV_NAME ": %#llx-%#llx is not free in the system memory map (%d): something else owns it, top_start/top_end have to move\n",
			       lo, hi, ret);
			return ret;
		}
		given_aperture_claimed = true;
		pr_info(DRV_NAME ": claimed %#llx-%#llx from the system memory map\n",
			lo, hi);
	}

	t->root_res = &given_aperture;
	t->aperture = APERTURE_GIVEN;
	t->lo = lo;
	t->hi = hi;
	/*
	 * Honest about what this does and does not prove: the claim above says
	 * nothing RAM-shaped lives in the range, it does not say the chipset
	 * decodes it. A bridge window that decodes nothing is not an error the
	 * CPU side sees - the accesses simply never answer.
	 */
	pr_warn(DRV_NAME ": laying out inside %#llx-%#llx because you said so: nothing in the kernel confirms the chipset decodes it, and the other root ports' 64-bit apertures are unknown to us too, so nothing keeps them out of the way\n",
		lo, hi);
	return 0;
}

/*
 * Find the range the layout may live in, and put it in t->lo .. t->hi.
 *
 * Normally this is the window the host bridge gave the top bridge: the kernel
 * filed that window under the host bridge's own prefetchable resource, so
 * following its parent pointer lands on the range the chipset is known to
 * decode. The pointer can be missing two ways, and they want different answers.
 *
 *  - The window is there but was never inserted, because its insert collided or
 *    the core saw no reason to file it. The root bus's own prefetchable resource
 *    still describes the firmware aperture, so reach it that way instead.
 *
 *  - The firmware gave the box no 64-bit MMIO to be found: with "Above 4G
 *    Decoding" off, or an MMIOH aperture too small for these cards, the root bus
 *    ends up with 32-bit windows only and the kernel has nothing to hand us. No
 *    amount of looking in the kernel will invent that range, so only the
 *    operator can name it - which is what top_start= and top_end= are for.
 *
 * Refusing is one thing, disappearing is another: this returns an error and the
 * caller stays loaded so the reason can be read back. The commit path inserts
 * the top window under t->root_res, so no path that reaches it may leave that
 * pointer null.
 */
static int pick_aperture(struct shim_tree *t)
{
	struct resource *root;

	t->aperture = APERTURE_HOST_BRIDGE;
	t->root_res = t->top_res->parent;
	if (!t->root_res) {
		root = t->top->parent ? t->top->parent->resource[2] : NULL;
		if (!root || !resource_size(root) ||
		    !(root->flags & IORESOURCE_PREFETCH) ||
		    (root->flags & IORESOURCE_UNSET))
			return claim_given_aperture(t);
		t->root_res = root;
		t->aperture = APERTURE_ROOT_BUS;
		pr_warn(DRV_NAME ": %s prefetchable window %#llx-%#llx is not in the resource tree, working inside bus %02x's prefetchable window instead\n",
			pci_name(t->top->self), (u64)t->top_res->start,
			(u64)t->top_res->end, t->top->parent->number);
	}

	t->lo = top_start ? top_start : (u64)t->root_res->start;
	t->hi = top_end ? top_end : (u64)t->root_res->end;
	if (t->lo < (u64)t->root_res->start || t->hi > (u64)t->root_res->end ||
	    t->hi <= t->lo) {
		pr_err(DRV_NAME ": requested range %#llx-%#llx is not inside the %s %#llx-%#llx\n",
		       t->lo, t->hi, aperture_src(t->aperture),
		       (u64)t->root_res->start, (u64)t->root_res->end);
		return -ERANGE;
	}
	return 0;
}

/*
 * Find the targets and the bridge chain above them. Cards hanging off two
 * different host bridges are refused: the packer builds one window tree, and
 * silently laying out two of them would leave one half inconsistent.
 *
 * The scan keeps no reference of its own: it records bus and devfn and then
 * takes a real reference per target, so nothing leaks whichever way the scan
 * ends.
 */
static int collect_tree(struct shim_tree *t, bool do_commit)
{
	struct pci_dev *dev;
	struct pci_bus *bus, *top;
	unsigned short found[SHIM_MAX_DEVS][2];
	int i, nfound = 0, ret = 0;

	memset(t, 0, sizeof(*t));

	for_each_pci_dev(dev) {
		if (!is_target(dev))
			continue;
		if (nfound >= SHIM_MAX_DEVS) {
			pr_err(DRV_NAME ": more than %d target GPUs\n", SHIM_MAX_DEVS);
			pci_dev_put(dev);
			return -E2BIG;
		}
		found[nfound][0] = dev->bus->number;
		found[nfound][1] = dev->devfn;
		nfound++;
	}

	for (i = 0; i < nfound; i++) {
		struct shim_target *tg = &t->tg[t->ntargets];

		dev = pci_get_domain_bus_and_slot(0, found[i][0], found[i][1]);
		if (!dev) {
			pr_err(DRV_NAME ": %02x:%02x.%d disappeared during the scan\n",
			       found[i][0], PCI_SLOT(found[i][1]),
			       PCI_FUNC(found[i][1]));
			ret = -ENODEV;
			goto err;
		}
		tg->pdev = dev;		/* the reference we just took */
		t->ntargets++;		/* so that an error below still puts it */
		tg->cmp = is_cmp(dev);
		/* Sizes before anything else, and asked only once: this is what
		 * may unlock the card, and the ladder has to be read from the
		 * capability in the state the card is in afterwards.
		 */
		ret = ask_bar1(dev, tg->cmp, do_commit, &tg->want);
		if (ret)
			goto err;
		tg->floor = bar1_floor(dev, tg->cmp, tg->want);
		tg->bar1 = tg->want;
		tg->bar3 = bar3_mib * SZ_1M;
		tg->nsupported = target_ladder(dev, tg->want, tg->supported,
					       SHIM_MAX_SIZES);
		tg->bus_idx = -1;
		if (!tg->nsupported) {
			pr_err(DRV_NAME ": %s: no BAR1 size to shrink it to\n",
			       pci_name(dev));
			goto err;
		}
		/*
		 * floor 0 is not "may be zero": it means the card has no floor
		 * of its own and may go to the bottom of its ladder, which the
		 * `ask bus idx` line later spells out as a number. Say that
		 * here too, or a reader takes 0 for the smallest BAR1.
		 */
		pr_info(DRV_NAME ": target %s %s: want BAR1 %llu MiB%s, floor %llu MiB%s, BAR3 %llu MiB, bus idx pending\n",
			pci_name(dev), tg->cmp ? "cmp" : "peer", tg->want >> 20,
			(tg->cmp ? bar1_gib : peer_bar1_gib) ? "" : " (the card's own maximum)",
			tg->floor >> 20,
			tg->floor ? "" : " (none: down to the bottom of its ladder)",
			bar3_mib * SZ_1M >> 20);
	}

	if (!t->ntargets) {
		pr_err(DRV_NAME ": no target GPU found (cmp_devices=%s peer_devices=%s peer_class=%d)\n",
		       cmp_devices, peer_devices, peer_class);
		return -ENODEV;
	}

	/* the bridge chain, top first, for every target. The top is the
	 * bridge bus right below the host bridge, the same bus find_top_bus()
	 * stops at: its prefetchable window is the child of the host bridge
	 * window and it is the only window we can still write.
	 */
	for (i = 0; i < t->ntargets; i++) {
		struct pci_bus *chain[SHIM_MAX_BUS];
		struct pci_dev *self;
		int depth = 0, idx = -1;

		for (bus = t->tg[i].pdev->bus; bus && depth < SHIM_MAX_BUS;
		     bus = bus->parent) {
			chain[depth++] = bus;
			if (!bus->parent || !bus->parent->parent)
				break;
		}
		if (!depth) {
			ret = -ENODEV;
			goto err;
		}
		top = chain[depth - 1];
		self = top->self;
		if (!self) {
			pr_err(DRV_NAME ": bus %02x has no bridge device, cannot program a window\n",
			       top->number);
			ret = -ENODEV;
			goto err;
		}
		if (!t->top) {
			t->top = top;
		} else if (t->top != top) {
			pr_err(DRV_NAME ": targets hang off two host bridges (%s and %s); one pass per root port is all this module does\n",
			       pci_name(t->top->self), pci_name(self));
			ret = -EOPNOTSUPP;
			goto err;
		}
		while (depth--) {
			idx = tree_add_bus(t, chain[depth], idx);
			if (idx < 0) {
				ret = -ENOSPC;
				goto err;
			}
		}
		t->tg[i].bus_idx = idx;
	}

	t->top_res = t->top->resource[2];
	if (!t->top_res) {
		pr_err(DRV_NAME ": no prefetchable window on %s\n",
		       pci_name(t->top->self));
		ret = -ENODEV;
		goto err;
	}
	ret = pick_aperture(t);
	if (ret)
		goto err;

	/* parents before children, which the packer insists on */
	for (i = 1; i < t->nbuses; i++) {
		if (t->parent[i] < 0 || t->parent[i] >= i) {
			pr_err(DRV_NAME ": bus table is not top-first\n");
			ret = -EINVAL;
			goto err;
		}
	}

	for (i = 0; i < t->ntargets; i++) {
		struct shim_target *tg = &t->tg[i];

		pr_info(DRV_NAME ": %s: %d BAR1 size(s), best %llu MiB, asked for %llu MiB, leaf bus idx %d\n",
			pci_name(tg->pdev), tg->nsupported,
			tg->supported[0] >> 20, tg->want >> 20, tg->bus_idx);
	}
	for (i = 0; i < t->nbuses; i++) {
		pr_info(DRV_NAME ": bus %02x idx %d parent %d %s\n",
			t->bus[i]->number, i, t->parent[i],
			t->bus[i]->self ? pci_name(t->bus[i]->self) : "host bridge");
	}
	pr_info(DRV_NAME ": %d target(s), %d bridge window(s), %s %#llx-%#llx, usable %#llx-%#llx\n",
		t->ntargets, t->nbuses, aperture_src(t->aperture),
		(u64)t->root_res->start,
		(u64)t->root_res->end, t->lo, t->hi);
	return 0;

err:
	tree_put(t);
	return ret;
}

static const char *win_name(const struct shim_tree *t, int win)
{
	static const char none[] = "none";

	if (win < 0)
		return none;
	if (win >= t->nbuses || !t->bus[win]->self)
		return "?";
	return pci_name(t->bus[win]->self);
}

static const char *res_name(const struct resource *r)
{
	return r->name && *r->name ? r->name : "range";
}

/* A prefetchable range of somebody we do not move. @win is the deepest window
 * we program that may keep covering it, -1 for none; @must_cover asks for the
 * window at @win and every window above it to keep covering the range, which is
 * how a subtree we do not reprogram keeps working while everything around it
 * moves.
 *
 * Ranges the aperture cannot reach are not constraints: nothing we place can
 * collide with them, and asking a window to reach over a range that lies outside
 * the aperture we are allowed to use would make the whole layout impossible
 * instead of merely tight.
 */
static int add_avoid(struct shim_tree *t, struct shim_constraints *c, int win,
		     struct resource *r, bool must_cover)
{
	struct shim_range range;

	if (resource_size(r) == 0 || r->flags & IORESOURCE_UNSET)
		return 0;

	range.start = (u64)r->start;
	range.end = (u64)r->end;
	if (!shim_range_touches(&range, t->lo, t->hi)) {
		pr_info(DRV_NAME ": %s %#llx-%#llx is outside the usable %#llx-%#llx, nothing to keep clear\n",
			res_name(r), range.start, range.end, t->lo, t->hi);
		return 0;
	}
	if (must_cover && !shim_range_within(&range, t->lo, t->hi)) {
		pr_warn(DRV_NAME ": %s %#llx-%#llx sticks out of the usable %#llx-%#llx: no window of ours can reach over it, leaving it to the windows above\n",
			res_name(r), range.start, range.end, t->lo, t->hi);
		must_cover = false;
	}
	if (c->nforeign >= SHIM_MAX_RANGES) {
		pr_warn(DRV_NAME ": too many reserved ranges, dropping %#llx-%#llx\n",
			range.start, range.end);
		return -E2BIG;
	}
	c->foreign[c->nforeign].range = range;
	c->foreign[c->nforeign].bus = win;
	c->foreign[c->nforeign].must_cover = must_cover;
	c->nforeign++;
	pr_info(DRV_NAME ": keep %#llx-%#llx out of the BARs (%s, window %s%s)\n",
		range.start, range.end, res_name(r), win_name(t, win),
		must_cover ? ", and its window must reach over it" : "");
	return 0;
}

static int plan_bridges(struct shim_tree *t, struct shim_constraints *c)
{
	struct resource *r;
	struct pci_dev *dev;
	int i, bar, ret = 0;

	/* What the host bridge already gave to another root port is off
	 * limits: taking it would steal that port's aperture.
	 */
	for (r = t->root_res->child; r; r = r->sibling) {
		if (r == t->top_res)
			continue;
		if (!(r->flags & IORESOURCE_PREFETCH))
			continue;
		if (add_avoid(t, c, -1, r, false))
			return -E2BIG;
	}

	/* Under our own bridges: a subtree we do not reprogram must survive
	 * untouched, and a device we do not move keeps its BAR. Both stay out
	 * of the BAR placement, and the windows still decode them.
	 */
	for (i = 0; i < t->nbuses; i++) {
		list_for_each_entry(dev, &t->bus[i]->devices, bus_list) {
			if (dev->subordinate) {
				struct resource *pr;

				if (tree_has_bus(t, dev->subordinate))
					continue;
				pr = dev->subordinate->resource[2];
				if (pr && resource_size(pr))
					ret = add_avoid(t, c, i, pr, true);
				continue;
			}
			if (is_target(dev))
				continue;
			for (bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
				r = &dev->resource[bar];

				if (!(r->flags & IORESOURCE_PREFETCH))
					continue;
				ret = add_avoid(t, c, i, r, false);
				if (ret)
					break;
			}
			if (ret)
				break;
		}
	}
	return ret;
}

/* The BAR bytes the targets asked for, before the packer shrinks anything. */
static u64 asked_bytes(const struct shim_tree *t)
{
	int i;
	u64 total = 0;

	for (i = 0; i < t->ntargets; i++)
		total += t->tg[i].bar1 + t->tg[i].bar3;
	return total;
}

/* What the same cards cost when BAR3 is appended behind BAR1 instead of put in
 * its alignment gap: one extra alignment step per card. Printed next to the
 * packed number so the saving is visible in dmesg.
 */
static u64 naive_span(const struct shim_plan *p)
{
	int i;
	u64 total = 0;

	for (i = 0; i < p->ndevs; i++)
		total += round_up(p->devs[i].bar1_size + p->devs[i].bar3_size,
				  p->devs[i].bar1_size);
	return total;
}

static void print_plan(struct shim_tree *t, int shrinks)
{
	struct shim_plan *p = &t->plan;
	int i;

	pr_info(DRV_NAME ": packed top window %#llx-%#llx (%llu MiB); BAR1 then BAR3 would need %llu MiB, the BARs themselves are %llu MiB\n",
		p->start, p->end, (u64)p->span >> 20,
		naive_span(p) >> 20, (u64)p->bytes >> 20);
	for (i = 0; i < t->nbuses; i++) {
		if (!p->wins[i].used)
			continue;
		pr_info(DRV_NAME ": window %s %#llx-%#llx\n",
			t->bus[i]->self ? pci_name(t->bus[i]->self) : "root",
			p->wins[i].range.start, p->wins[i].range.end);
	}
	for (i = 0; i < t->ntargets; i++) {
		struct shim_target *tg = &t->tg[i];
		int j;

		for (j = 0; j < p->ndevs; j++) {
			if (p->devs[j].id != i)
				continue;
			tg->bar1 = p->devs[j].bar1_size;
			tg->bar3 = p->devs[j].bar3_size;
			tg->bar1_start = p->devs[j].bar1_start;
			tg->bar3_start = p->devs[j].bar3_start;
			pr_info(DRV_NAME ": %s BAR1 %#llx+%llu MiB BAR3 %#llx+%llu MiB\n",
				pci_name(tg->pdev), tg->bar1_start,
				tg->bar1 >> 20, tg->bar3_start,
				tg->bar3 >> 20);
		}
	}
	if (shrinks)
		pr_info(DRV_NAME ": the aperture did not hold what was asked for; %d BAR1 size step(s) down (fit=auto)\n",
			shrinks);
}

/*
 * Cross-check the plan against the state the firmware actually left us
 * before a single config write: every BAR inside its own leaf window, every
 * leaf window inside its parent, everything inside the host bridge window and
 * inside the range the user allowed. Anything wrong has to fail here, not half
 * way through the hardware writes.
 */
static int check_plan(struct shim_tree *t)
{
	struct shim_plan *p = &t->plan;
	int i, j;

	if (p->start < t->lo || p->end > t->hi) {
		pr_err(DRV_NAME ": plan %#llx-%#llx is outside the allowed %#llx-%#llx\n",
		       p->start, p->end, t->lo, t->hi);
		return -ERANGE;
	}
	if (p->start < (u64)t->root_res->start || p->end > (u64)t->root_res->end) {
		pr_err(DRV_NAME ": plan %#llx-%#llx is outside the host bridge window %#llx-%#llx\n",
		       p->start, p->end, (u64)t->root_res->start,
		       (u64)t->root_res->end);
		return -ERANGE;
	}

	for (i = 0; i < t->nbuses; i++) {
		struct resource *cur = t->bus[i]->resource[2];

		if (!p->wins[i].used)
			continue;
		if (!shim_pref_window_representable(p->wins[i].range.start,
						    p->wins[i].range.end)) {
			pr_err(DRV_NAME ": window %s %#llx-%#llx is not %llu MiB granular, so the bridge registers cannot hold it\n",
			       pci_name(t->bus[i]->self),
			       p->wins[i].range.start, p->wins[i].range.end,
			       (u64)SHIM_WIN_GRAN >> 20);
			return -EINVAL;
		}
		if (!t->bus[i]->self)
			continue;
		pr_info(DRV_NAME ": window %s cur %#llx-%#llx -> %#llx-%#llx\n",
			pci_name(t->bus[i]->self),
			cur ? (u64)cur->start : 0ULL,
			cur ? (u64)cur->end : 0ULL,
			p->wins[i].range.start, p->wins[i].range.end);
	}

	for (i = 0; i < t->ntargets; i++) {
		struct shim_target *tg = &t->tg[i];
		struct shim_dev_plan *dp = NULL;
		struct shim_win_plan *leaf;

		for (j = 0; j < p->ndevs; j++) {
			if (p->devs[j].id == i)
				dp = &p->devs[j];
		}
		if (!dp) {
			pr_err(DRV_NAME ": %s is not in the plan\n",
			       pci_name(tg->pdev));
			return -EINVAL;
		}
		if (tg->bus_idx < 0 || !p->wins[tg->bus_idx].used) {
			pr_err(DRV_NAME ": %s has no leaf window\n",
			       pci_name(tg->pdev));
			return -EINVAL;
		}
		leaf = &p->wins[tg->bus_idx];
		if (dp->bar1_start < leaf->range.start ||
		    dp->bar1_start + dp->bar1_size - 1 > leaf->range.end ||
		    (dp->bar3_size &&
		     (dp->bar3_start < leaf->range.start ||
		      dp->bar3_start + dp->bar3_size - 1 > leaf->range.end))) {
			pr_err(DRV_NAME ": %s BARs do not fit their leaf window %#llx-%#llx\n",
			       pci_name(tg->pdev), leaf->range.start,
			       leaf->range.end);
			return -EINVAL;
		}
		for (j = 0; j < tg->nsupported; j++) {
			if (tg->supported[j] == dp->bar1_size)
				break;
		}
		if (j == tg->nsupported) {
			pr_err(DRV_NAME ": %s BAR1 %llu MiB is not a size the card supports\n",
			       pci_name(tg->pdev), dp->bar1_size >> 20);
			return -EOPNOTSUPP;
		}
		/* The packer respects the floor; this is the second copy of that
		 * rule, so a card that cannot work with a smaller BAR1 is never
		 * written one because the packing code got it wrong.
		 */
		if (tg->floor && dp->bar1_size < tg->floor) {
			pr_err(DRV_NAME ": %s BAR1 %llu MiB is below its floor of %llu MiB\n",
			       pci_name(tg->pdev), dp->bar1_size >> 20,
			       tg->floor >> 20);
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * Write one endpoint BAR and read it back out of config space. Reading the
 * software copy of the resource would prove nothing, so the compare happens
 * against what the BAR register itself answers: an unimplemented BAR reads
 * back as zero and would otherwise look like a pin that took.
 */
static int pin_one_bar(struct pci_dev *dev, int resno, u64 start)
{
	u32 lo = 0, hi = 0;
	int off = PCI_BASE_ADDRESS_0 + resno * 4;

	pci_write_config_dword(dev, off, 0);
	pci_write_config_dword(dev, off + 4, (u32)(start >> 32));
	pci_write_config_dword(dev, off,
			       (u32)start | PCI_BASE_ADDRESS_MEM_TYPE_64 |
			       PCI_BASE_ADDRESS_MEM_PREFETCH);
	if (pci_read_config_dword(dev, off, &lo) ||
	    pci_read_config_dword(dev, off + 4, &hi))
		return -EIO;

	if ((((u64)hi << 32) | (lo & PCI_BASE_ADDRESS_MEM_MASK)) != start) {
		pr_err(DRV_NAME ": %s: BAR%d reads %#llx, wanted %#llx\n",
		       pci_name(dev), resno,
		       ((u64)hi << 32) | (lo & PCI_BASE_ADDRESS_MEM_MASK),
		       start);
		return -EIO;
	}
	return 0;
}

/* What a BAR register answers right now, decoded out of its type bits. */
static int read_bar64(struct pci_dev *dev, int resno, u64 *start)
{
	u32 lo = 0, hi = 0;
	int off = PCI_BASE_ADDRESS_0 + resno * 4;

	if (pci_read_config_dword(dev, off, &lo) ||
	    pci_read_config_dword(dev, off + 4, &hi))
		return -EIO;
	*start = ((u64)hi << 32) | (lo & PCI_BASE_ADDRESS_MEM_MASK);
	return 0;
}

static int pin_bar_pair(struct pci_dev *dev, u64 bar1, u64 bar3)
{
	u64 want1 = (u64)dev->resource[1].start;
	u64 want3 = (u64)dev->resource[3].start;
	int ret;

	/*
	 * The resource tree is what the driver maps, and pin_resource() put the
	 * plan there in step 5, so the tree is what the register has to agree
	 * with. Write the tree's address and only compare the caller's against
	 * it. Reading the register back against the argument, which is what this
	 * used to do through pin_one_bar, proves the write landed but is happy
	 * to confirm whatever the caller got wrong: one build handed over the
	 * BAR3 *size* where its address belonged, the register read back
	 * exactly the value it had been given, every log line looked fine, and
	 * the card decoded its BAR3 32 MiB inside system RAM while the driver
	 * mapped the window where the tree said it was. The first driver probe
	 * then died in kbusVerifyBar2, whose virtual-BAR2 test writes through
	 * that window: the writes reached nothing, the BAR0 readback came up
	 * zero, and every retry after it tripped over the WPR2 the abandoned
	 * first attempt had left up.
	 */
	if (!want1 || (bar3 && !want3)) {
		pr_err(DRV_NAME ": %s: BAR%s has no address in the resource tree, refusing to write one\n",
		       pci_name(dev), !want1 ? "1" : "3");
		return -EINVAL;
	}
	if (bar1 != want1)
		pr_warn(DRV_NAME ": %s: asked for BAR1 at %#llx, the tree says %#llx: following the tree\n",
			pci_name(dev), bar1, want1);
	if (bar3 && bar3 != want3)
		pr_warn(DRV_NAME ": %s: asked for BAR3 at %#llx, the tree says %#llx: following the tree\n",
			pci_name(dev), bar3, want3);

	write_bar64(dev, 1, want1);
	ret = pin_one_bar(dev, 1, want1);
	if (bar3) {
		write_bar64(dev, 3, want3);
		if (!ret)
			ret = pin_one_bar(dev, 3, want3);
	}
	return ret;
}

static int check_bridge_windows(struct shim_tree *t)
{
	int i, ret = 0;

	for (i = 0; i < t->nbuses; i++) {
		struct pci_dev *bridge = t->bus[i]->self;
		u64 start = 0, end = 0;

		if (!bridge || !t->plan.wins[i].used)
			continue;
		if (read_bridge_pref_window(bridge, &start, &end)) {
			pr_err(DRV_NAME ": %s pref window unreadable\n",
			       pci_name(bridge));
			return -EIO;
		}
		if (start != t->plan.wins[i].range.start ||
		    end != t->plan.wins[i].range.end) {
			pr_err(DRV_NAME ": %s pref window reads %#llx-%#llx, wanted %#llx-%#llx\n",
			       pci_name(bridge), start, end,
			       t->plan.wins[i].range.start,
			       t->plan.wins[i].range.end);
			ret = -EIO;
		}
	}
	return ret;
}

static int refuse_bound(struct shim_tree *t)
{
	int i;

	for (i = 0; i < t->ntargets; i++) {
		struct pci_dev *dev = t->tg[i].pdev;

		if (!dev->driver)
			continue;
		if (!force) {
			pr_err(DRV_NAME ": %s is bound to %s; unbind it or pass force=1\n",
			       pci_name(dev), dev->driver->name);
			return -EBUSY;
		}
		pr_warn(DRV_NAME ": %s is bound to %s, continuing because force=1\n",
			pci_name(dev), dev->driver->name);
	}
	return 0;
}

/*
 * Put back the windows we detached, so that a failure halfway through leaves
 * the tree decoding what it decoded before instead of nothing. Best effort: the
 * registers are rewritten from what the resource tree said on the way in.
 *
 * The resource and the register have to be put back together. An earlier version
 * restored the registers and re-attached the resource only if it had come
 * unattached - and after a failed commit it always was attached, holding the
 * *plan's* window from step 4. The tree then described one layout and the
 * hardware another, and whatever later reprogrammed a bridge from the tree put
 * the failed plan back into the registers. That is how the machine was found
 * after its first committed boot: the rollback said it had rolled back, and the
 * windows it had "restored" were the ones it had just rejected.
 *
 * So: take the whole subtree off first, then re-attach parents before children
 * (a child's old window need not sit inside its parent's new one, and attaching
 * in the other order would fail for a reason that has nothing to do with the
 * child), then write the same values into the hardware, then read them back and
 * say so if they are not what was written. A rollback that does not hold is the
 * one thing here that must not be silent.
 */
static void restore_windows(struct shim_tree *t)
{
	struct resource *r;
	u64 start, end;
	int i, bad = 0;

	pr_warn(DRV_NAME ": rolling the prefetchable windows back\n");

	for (i = t->nbuses - 1; i >= 0; i--) {
		r = t->bus[i]->resource[2];
		if (!t->old_saved[i] || !r)
			continue;
		if (r->parent)
			release_resource(r);
		r->start = t->old_win[i].start;
		r->end = t->old_win[i].end;
	}

	for (i = 0; i < t->nbuses; i++) {
		struct resource *parent;

		r = t->bus[i]->resource[2];
		if (!t->old_saved[i] || !r)
			continue;
		parent = (i == 0) ? t->root_res
				  : t->bus[t->parent[i]]->resource[2];
		if (request_resource(parent, r))
			pr_warn(DRV_NAME ": bus %02x window %#llx-%#llx could not be re-attached\n",
				t->bus[i]->number,
				t->old_win[i].start, t->old_win[i].end);
		if (t->bus[i]->self && t->old_win[i].end > t->old_win[i].start)
			write_bridge_pref_window(t->bus[i]->self,
						 t->old_win[i].start,
						 t->old_win[i].end);
	}

	for (i = 0; i < t->nbuses; i++) {
		if (!t->old_saved[i] || !t->bus[i]->self)
			continue;
		if (t->old_win[i].end <= t->old_win[i].start)
			continue;
		if (read_bridge_pref_window(t->bus[i]->self, &start, &end) ||
		    start != t->old_win[i].start || end != t->old_win[i].end) {
			pr_err(DRV_NAME ": %s still decodes %#llx-%#llx after the rollback, wanted %#llx-%#llx\n",
			       pci_name(t->bus[i]->self), start, end,
			       t->old_win[i].start, t->old_win[i].end);
			bad++;
		}
	}
	if (bad)
		pr_err(DRV_NAME ": %d window(s) did not come back; the tree and the hardware disagree, and this box wants a cold reboot\n",
		       bad);

	for (i = 0; i < t->ntargets; i++)
		gpu_decode(t->tg[i].pdev, true);
}

static int resize_target(struct shim_target *tg)
{
	if (tg->cmp)
		return unlock_rebar(tg->pdev, tg->bar1);
	return a100_rebar_set_bar1(tg->pdev, tg->bar1);
}

/* Put one resource of an endpoint into the tree under its leaf window. */
static int pin_resource(struct pci_dev *dev, int resno, u64 start, u64 size,
			struct resource *leaf)
{
	struct resource *r = &dev->resource[resno];

	if (r->parent)
		release_resource(r);
	r->start = start;
	r->end = start + size - 1;
	r->flags = IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_MEM_64 |
		   PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH;
	return request_resource(leaf, r);
}

/*
 * Read every card once more, and write none of them unless all of them answer.
 *
 * The commit below walks the cards in order: resize, then windows, then BAR
 * addresses. A card that has stopped answering config reads fails somewhere in
 * that walk, after the cards before it have been written - which leaves a box with
 * two BARs on the plan's addresses, one card still on the BIOS's sizes, and bridge
 * windows written for a layout that no longer describes anything. Nothing
 * downstream can recover from that, the driver least of all: it reads as a GPU
 * whose BARs are wrong, which is the thing this module is supposed to prevent.
 *
 * So this runs first, with the hardware untouched. A card that fails here is a
 * card that would have failed halfway, and the answer is to leave the whole box as
 * the firmware left it rather than half of it on a plan.
 */
static int preflight_targets(struct shim_tree *t)
{
	int i, bad = 0;

	for (i = 0; i < t->ntargets; i++) {
		struct shim_target *tg = &t->tg[i];
		struct pci_dev *dev = tg->pdev;
		u32 caps = 0, sizes;
		u16 vendor = (u16) ~0;
		int cap, why, idx;

		if (pci_read_config_word(dev, PCI_VENDOR_ID, &vendor))
			vendor = (u16) ~0;

		cap = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_REBAR);
		if (cap && pci_read_config_dword(dev, cap + PCI_REBAR_CAP, &caps))
			caps = ~0;

		sizes = pci_rebar_get_possible_sizes(dev, 1);
		idx = pci_rebar_bytes_to_size(tg->bar1);

		why = shim_card_answered(vendor, cap, caps, sizes, idx);
		if (why == SHIM_OK)
			continue;

		bad++;
		if (why == SHIM_CARD_GONE)
			pr_err(DRV_NAME ": %s does not answer config reads (vendor %#x): it is in a state this module cannot change, and writing the other cards around it would leave a layout half applied\n",
			       pci_name(dev), vendor);
		else if (why == SHIM_CARD_NO_REBAR)
			pr_err(DRV_NAME ": %s has no readable ReBAR capability (cap %#x, control %#x): nothing here can be resized\n",
			       pci_name(dev), cap, caps);
		else
			pr_err(DRV_NAME ": %s no longer offers the %llu MiB BAR1 the plan is made of (it offers %#x at index %d)\n",
			       pci_name(dev), tg->bar1 >> 20, sizes, idx);
	}

	if (bad) {
		pr_err(DRV_NAME ": %d of %d card(s) are not in a state to be written; nothing was changed and the BARs stay as the firmware left them\n",
		       bad, t->ntargets);
		return -EIO;
	}

	/* A BAR0 of no length is worth a line in the log and nothing more: this
	 * runs from the initramfs, where the 32-bit BARs are not necessarily
	 * assigned yet, and a card whose BAR0 never comes back is a card the
	 * driver cannot reach no matter how well its BAR1 is sized here.
	 */
	for (i = 0; i < t->ntargets; i++)
		if (!pci_resource_len(t->tg[i].pdev, 0))
			pr_warn(DRV_NAME ": %s has no BAR0; the driver will not reach its registers, which sizing BAR1 cannot fix\n",
				pci_name(t->tg[i].pdev));

	pr_info(DRV_NAME ": all %d card(s) answered before the write, committing\n",
		t->ntargets);
	return 0;
}

static int apply5(bool do_commit)
{
	/* Module init is single-threaded and these are far too big for the
	 * kernel stack, so they live in the module's data segment.
	 */
	static struct shim_tree t;
	static struct shim_bus_req bref[SHIM_MAX_BUS];
	static struct shim_dev_req dreq[SHIM_MAX_DEVS];
	static struct shim_constraints c;
	int i, shrinks = 0, ret, stage = 0;

	ret = collect_tree(&t, do_commit);
	if (ret)
		return ret;

	for (i = 0; i < t.nbuses; i++) {
		bref[i].id = t.bus[i]->number;
		bref[i].parent = t.parent[i];
	}
	for (i = 0; i < t.ntargets; i++) {
		memset(&dreq[i], 0, sizeof(dreq[i]));
		dreq[i].id = i;
		dreq[i].bus = t.tg[i].bus_idx;
		dreq[i].bar1_size = t.tg[i].bar1;
		dreq[i].bar3_size = t.tg[i].bar3;
		dreq[i].bar1_min = t.tg[i].floor;
		memcpy(dreq[i].sizes, t.tg[i].supported,
		       sizeof(u64) * t.tg[i].nsupported);
		dreq[i].nsizes = t.tg[i].nsupported;
	}

	memset(&c, 0, sizeof(c));
	ret = plan_bridges(&t, &c);
	if (ret)
		goto out;

	for (i = 0; i < t.ntargets; i++) {
		struct shim_dev_req *d = &dreq[i];

		/* the ladder's ends, where the request sits on it, and the
		 * floor: a card whose bottom is higher than anyone expects is
		 * the usual reason a layout does not close, and a card on a
		 * floor cannot give way at all
		 */
		pr_info(DRV_NAME ": ask bus idx %d for %llu MiB BAR1 + %llu MiB BAR3, %d size(s) %llu MiB..%llu MiB, asked for #%d, floor %llu MiB\n",
			d->bus, d->bar1_size >> 20, d->bar3_size >> 20,
			d->nsizes, d->nsizes ? d->sizes[0] >> 20 : 0ULL,
			d->nsizes ? d->sizes[d->nsizes - 1] >> 20 : 0ULL,
			shim_size_index(d),
			d->nsizes ? d->sizes[shim_floor_index(d)] >> 20 : 0ULL);
	}
	pr_info(DRV_NAME ": packing %d BAR pair(s) into %#llx-%#llx, %d range(s) to keep out, %d to hold, fit=%s\n",
		t.ntargets, t.lo, t.hi, c.nforeign, c.nhold,
		fit_auto ? "auto" : "fixed");

	ret = shim_pack_fit(bref, t.nbuses, dreq, t.ntargets, &c, t.lo, t.hi,
			    fit_auto, &t.plan, &shrinks);
	if (ret == SHIM_ENOSPC) {
		struct shim_range gap;
		shim_u64 widest, least = 0;

		for (i = 0; i < t.ntargets; i++) {
			/* the smallest this card may become: the bottom of its
			 * ladder, or its floor, whichever is higher
			 */
			least += dreq[i].nsizes ?
				dreq[i].sizes[shim_floor_index(&dreq[i])] : 0;
			least += dreq[i].bar3_size;
		}
		pr_err(DRV_NAME ": no layout fits %#llx-%#llx with %s sizes; the cards stay as they are\n",
		       t.lo, t.hi, fit_auto ? "the smallest supported" : "the requested");
		pr_err(DRV_NAME ": the BARs alone are %llu MiB; at the bottom of every ladder they would be %llu MiB\n",
		       asked_bytes(&t) >> 20, least >> 20);
		widest = shim_largest_gap(&c, t.lo, t.hi, &gap);
		if (widest)
			pr_err(DRV_NAME ": the %d reserved range(s) leave %#llx-%#llx, %llu MiB of it\n",
			       c.nforeign + c.noutside, gap.start, gap.end,
			       widest >> 20);
		else
			pr_err(DRV_NAME ": the %d reserved range(s) leave nothing at all inside %#llx-%#llx\n",
			       c.nforeign + c.noutside, t.lo, t.hi);
		goto out;
	}
	if (ret) {
		pr_err(DRV_NAME ": packing failed (%d)\n", ret);
		goto out;
	}

	print_plan(&t, shrinks);
	ret = check_plan(&t);
	if (ret)
		goto out;

	if (!do_commit) {
		pr_info(DRV_NAME ": mode5 dry-run only (commit=1 to apply)\n");
		goto out;
	}

	ret = refuse_bound(&t);
	if (ret)
		goto out;

	/* 0. ask every card whether it is still there, before any of them is
	 *    written: a layout applied to all but one card is not a layout
	 */
	ret = preflight_targets(&t);
	if (ret)
		goto out;

	/* 1. wake the cards and stop decoding while the windows move */
	for (i = 0; i < t.ntargets; i++) {
		if (pci_set_power_state(t.tg[i].pdev, PCI_D0))
			pr_warn(DRV_NAME ": %s could not force D0\n",
				pci_name(t.tg[i].pdev));
		gpu_decode(t.tg[i].pdev, false);
	}
	msleep(20);

	/* 2. resize the BARs themselves in config space */
	for (i = 0; i < t.ntargets; i++) {
		ret = resize_target(&t.tg[i]);
		if (ret) {
			pr_err(DRV_NAME ": %s resize to %llu MiB failed %d\n",
			       pci_name(t.tg[i].pdev), t.tg[i].bar1 >> 20, ret);
			goto out;
		}
	}

	/* 3. detach the old prefetchable windows, children first, remembering
	 *    what they were: if anything below fails we put them back rather
	 *    than leave the tree half rewritten
	 */
	stage = 1;
	for (i = t.nbuses - 1; i >= 0; i--) {
		struct resource *r = t.bus[i]->resource[2];

		if (!r)
			continue;
		t.old_win[i].start = (u64)r->start;
		t.old_win[i].end = (u64)r->end;
		t.old_saved[i] = 1;
		if (r->parent)
			release_resource(r);
	}
	for (i = 0; i < t.ntargets; i++) {
		pci_release_resource(t.tg[i].pdev, 1);
		pci_release_resource(t.tg[i].pdev, 3);
	}

	/* 4. re-attach the planned windows, parents first */
	for (i = 0; i < t.nbuses; i++) {
		struct resource *r = t.bus[i]->resource[2], *parent;

		if (!r) {
			pr_err(DRV_NAME ": %s has no prefetchable window\n",
			       pci_name(t.bus[i]->self));
			ret = -ENODEV;
			goto out;
		}
		r->start = t.plan.wins[i].range.start;
		r->end = t.plan.wins[i].range.end;
		r->flags &= ~(IORESOURCE_UNSET | IORESOURCE_STARTALIGN);
		r->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH |
			    IORESOURCE_MEM_64;
		parent = (i == 0) ? t.root_res : t.bus[t.parent[i]]->resource[2];
		ret = request_resource(parent, r);
		if (ret) {
			pr_err(DRV_NAME ": bus %02x insert %#llx-%#llx failed %d\n",
			       t.bus[i]->number, t.plan.wins[i].range.start,
			       t.plan.wins[i].range.end, ret);
			goto out;
		}
	}

	/* 5. pin the BARs inside their leaf windows */
	for (i = 0; i < t.ntargets; i++) {
		struct shim_target *tg = &t.tg[i];
		struct resource *leaf = t.bus[tg->bus_idx]->resource[2];

		ret = pin_resource(tg->pdev, 1, tg->bar1_start, tg->bar1, leaf);
		if (!ret && tg->bar3)
			ret = pin_resource(tg->pdev, 3, tg->bar3_start,
					   tg->bar3, leaf);
		if (ret) {
			pr_err(DRV_NAME ": %s pin failed %d\n",
			       pci_name(tg->pdev), ret);
			goto out;
		}
	}

	/* 6. 32-bit BAR0 layout (only needed at boot; live runs keep it) */
	if (!t.tg[0].pdev->resource[0].parent) {
		for (i = 0; i < t.ntargets; i++) {
			struct resource *r0 = &t.tg[i].pdev->resource[0];

			if (r0->parent)
				pci_release_resource(t.tg[i].pdev, 0);
			r0->start = 0;
			r0->end = (16ULL << 20) - 1;
			r0->flags |= IORESOURCE_MEM | IORESOURCE_SIZEALIGN;
		}
		if (t.top->resource[1] && t.top->resource[1]->parent) {
			ret = apply_mem_layout(t.top, t.top->resource[1]->parent);
			pr_info(DRV_NAME ": 32-bit layout -> %d\n", ret);
			if (ret)
				goto out;
		}
	}

	/* 7. let the core pick up anything still unclaimed */
	pci_bus_assign_resources(t.top);

	/* 8. push the planned addresses and windows into the hardware */
	for (i = 0; i < t.ntargets; i++) {
		struct shim_target *tg = &t.tg[i];

		ret = pin_bar_pair(tg->pdev, tg->bar1_start, tg->bar3_start);
		if (ret)
			goto out;
	}
	for (i = 0; i < t.nbuses; i++) {
		struct resource *mw;

		if (!t.bus[i]->self || !t.plan.wins[i].used)
			continue;
		/* the core skips register writes for windows that keep a
		 * parent, so push the 32-bit BAR0 windows too */
		mw = t.bus[i]->resource[1];
		if (mw)
			write_bridge_mem_window(t.bus[i]->self, mw->start,
						mw->end);
		write_bridge_pref_window(t.bus[i]->self,
					 t.plan.wins[i].range.start,
					 t.plan.wins[i].range.end);
	}

	/* 9. decode on and verify */
	for (i = 0; i < t.ntargets; i++) {
		struct shim_target *tg = &t.tg[i];
		u64 reg1 = 0, reg3 = 0;
		u64 tree1 = (u64)tg->pdev->resource[1].start;
		u64 tree3 = (u64)tg->pdev->resource[3].start;
		u16 cmd = 0;

		gpu_decode(tg->pdev, true);
		pci_read_config_word(tg->pdev, PCI_COMMAND, &cmd);
		if (read_bar64(tg->pdev, 1, &reg1) ||
		    (tg->bar3 && read_bar64(tg->pdev, 3, &reg3))) {
			pr_err(DRV_NAME ": %s: cannot read BAR1/BAR3 back from config space\n",
			       pci_name(tg->pdev));
			ret = -EIO;
			goto out;
		}
		/*
		 * Three-way, not two: the register has to agree with the tree,
		 * because the tree is what the driver maps. Comparing a BAR only
		 * with the value just handed to the writer cannot tell a wrong
		 * address from a right one, and a card that decodes something
		 * other than its resource answers every driver read with zero.
		 */
		if (reg1 != tree1 || (tg->bar3 && reg3 != tree3)) {
			pr_err(DRV_NAME ": verify %s: decodes BAR1 %#llx BAR3 %#llx, the tree says %#llx %#llx\n",
			       pci_name(tg->pdev), reg1, reg3, tree1, tree3);
			pr_err(DRV_NAME ": %s: a driver would map the tree and the card would answer the register; the gap between them reads as zero\n",
			       pci_name(tg->pdev));
			ret = -EIO;
			goto out;
		}
		pr_info(DRV_NAME ": verify %s BAR1 %#llx-%#llx reg %#llx flags %#lx BAR3 %#llx-%#llx reg %#llx cmd %#x\n",
			pci_name(tg->pdev),
			(u64)tg->pdev->resource[1].start,
			(u64)tg->pdev->resource[1].end,
			reg1,
			tg->pdev->resource[1].flags,
			(u64)tg->pdev->resource[3].start,
			(u64)tg->pdev->resource[3].end, reg3, cmd);
	}
	if (!ret)
		ret = check_bridge_windows(&t);

out:
	/* A failure after the windows came down must not leave the subtree
	 * decoding nothing.
	 */
	if (ret && do_commit && stage)
		restore_windows(&t);
	if (!ret && do_commit)
		given_aperture_keep = true;
	tree_put(&t);
	return ret;
}



static int fix_a100_flags(void)
{
	struct pci_dev *dev;

	for_each_pci_dev(dev) {
		if (!is_a100(dev))
			continue;
		dev->resource[1].flags |= PCI_BASE_ADDRESS_MEM_TYPE_64 |
					   PCI_BASE_ADDRESS_MEM_PREFETCH;
		dev->resource[3].flags |= PCI_BASE_ADDRESS_MEM_TYPE_64 |
					   PCI_BASE_ADDRESS_MEM_PREFETCH;
		pr_info(DRV_NAME ": %s: BAR1 flags %#lx, BAR3 flags %#lx\n",
			pci_name(dev), dev->resource[1].flags,
			dev->resource[3].flags);
	}
	return 0;
}

static int __init cmp_rebar_shim_init(void)
{
	struct pci_dev *dev = NULL;
	int found = 0;

	n_cmp_ids = parse_ids(cmp_devices, cmp_ids, ARRAY_SIZE(cmp_ids));
	n_peer_ids = parse_ids(peer_devices, peer_ids, ARRAY_SIZE(peer_ids));
	if (!n_cmp_ids && !n_peer_ids) {
		pr_err(DRV_NAME ": no device IDs given (cmp_devices=%s peer_devices=%s)\n",
		       cmp_devices, peer_devices);
		return -EINVAL;
	}
	/* 0 is the auto size, taken from each card's own ReBAR advertisement. */
	if (bar1_gib && !is_power_of_2(bar1_gib)) {
		pr_err(DRV_NAME ": bar1_gib=%llu: a CMP's BAR1 has to be a power-of-two size in GiB (0 for the size the card advertises)\n",
		       bar1_gib);
		return -EINVAL;
	}
	if (!bar3_mib || !is_power_of_2(bar3_mib)) {
		pr_err(DRV_NAME ": bar3_mib=%llu: BAR3 has to be a power of two in MiB\n",
		       bar3_mib);
		return -EINVAL;
	}
	if (bar1_min_gib && !is_power_of_2(bar1_min_gib)) {
		pr_err(DRV_NAME ": bar1_min_gib=%llu: not a power-of-two size in GiB\n",
		       bar1_min_gib);
		return -EINVAL;
	}
	/* A box with no peers in it never looks at peer_bar1_gib, and a box
	 * with peers cannot be laid out without it: check it against the cards
	 * the ID lists can actually match.
	 */
	if ((n_peer_ids || peer_class) && peer_bar1_gib &&
	    !is_power_of_2(peer_bar1_gib)) {
		pr_err(DRV_NAME ": peer_bar1_gib=%llu: a peer's BAR1 has to be a power-of-two size in GiB (0 for the size the card advertises; no peers at all is peer_devices= with peer_class=0)\n",
		       peer_bar1_gib);
		return -EINVAL;
	}
	if ((n_peer_ids || peer_class) && peer_bar1_min_gib &&
	    !is_power_of_2(peer_bar1_min_gib)) {
		pr_err(DRV_NAME ": peer_bar1_min_gib=%llu: not a power-of-two size in GiB\n",
		       peer_bar1_min_gib);
		return -EINVAL;
	}

	if (mode == 5) {
		int ret = apply5(commit);

		/*
		 * A layout that did not close is a fact about the machine, not
		 * about the module, and none of the paths that get here wrote
		 * anything: stay loaded so the parameters under
		 * /sys/module/cmp_rebar_shim, scripts/verify.sh and the operator
		 * can still see what was asked for, and so a fix can be tried
		 * with rmmod + insmod instead of a reboot. A parameter that does
		 * not make sense is the operator's own mistake, fails insmod
		 * above this point, and stays a failure.
		 */
		if (ret)
			pr_err(DRV_NAME ": %s applied nothing (%d), staying loaded; the lines above say why\n",
			       commit ? "commit" : "dry run", ret);
		return 0;
	}

	if (mode == 4)
		return fix_a100_flags();

	if (mode == 3)
		return resize_a100_test();

	if (mode == 2)
		return resource_test();

	if (mode == 1)
		return apply(commit);

	if (mode != 0) {
		pr_err(DRV_NAME ": mode=%d not implemented yet\n", mode);
		return -EOPNOTSUPP;
	}

	pr_info(DRV_NAME ": probe mode, read_mmio=%d\n", read_mmio);

	for_each_pci_dev(dev) {
		if (!is_cmp(dev))
			continue;
		probe_one(dev);
		found++;
	}

	pr_info(DRV_NAME ": %d CMP device(s) probed\n", found);

	/* The same plan mode 5 would write, without touching anything: this is
	 * how the packing gets checked on a machine before anyone dares to
	 * commit it.
	 */
	apply5(false);
	return 0;
}

static void __exit cmp_rebar_shim_exit(void)
{
	/* The aperture we were told to use, if we ever filed it; nothing was
	 * written to hardware under it unless commit=1 said so, and the windows
	 * under it went back or were never inserted.
	 */
	if (given_aperture_claimed && !given_aperture_keep)
		release_resource(&given_aperture);
	pr_info(DRV_NAME ": unloaded\n");
}

module_init(cmp_rebar_shim_init);
module_exit(cmp_rebar_shim_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("cmp-rebar-shim contributors");
MODULE_DESCRIPTION("Runtime BAR1/BAR3 layout shim for NVIDIA CMP 170HX and large-BAR peers");
MODULE_VERSION("0.2.0");

