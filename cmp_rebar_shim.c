// SPDX-License-Identifier: GPL-2.0
/*
 * cmp_rebar_shim - re-layout CMP 170HX BAR1 at runtime without touching the
 * kernel image or any distro prebuilt modules.
 *
 * Tested on 3x CMP 170HX behind a PEX88096; see docs/TESTED-CONFIG.md.
 * All sizes and register offsets are examples validated on that card/tree.
 * This module rewrites PCI windows and unlocks vendor registers; use at your
 * own risk.
 *
 * mode=0 (default): read-only probe. Changes nothing.
 * mode=2:           in-memory resource test only. Allocates a dummy window
 *                   from the root bus and releases it; no hardware access.
 * mode=1:           apply. Dry-run unless commit=1 is also given.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/ioport.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/delay.h>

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

static int mode = 0;
module_param(mode, int, 0444);
MODULE_PARM_DESC(mode, "0=probe, 2=resource-test, 1=apply (dry-run unless commit=1)");

static bool read_mmio = true;
module_param(read_mmio, bool, 0444);
MODULE_PARM_DESC(read_mmio, "probe: read CYA/CAP registers through BAR0");

static bool is_cmp(const struct pci_dev *dev)
{
	return dev->vendor == PCI_VENDOR_ID_NVIDIA &&
	       (dev->device == 0x20c2 || dev->device == 0x2082);
}

static struct pci_dev *first_cmp(void)
{
	struct pci_dev *dev;

	dev = pci_get_device(PCI_VENDOR_ID_NVIDIA, 0x20c2, NULL);
	if (dev)
		return dev;
	return pci_get_device(PCI_VENDOR_ID_NVIDIA, 0x2082, NULL);
}

/*
 * Large-BAR devices that share the same switch tree as the CMP cards.
 * They are not touched by this shim (no ReBAR unlock), but the bridge
 * windows in front of them still have to be sized for them, otherwise
 * the whole prefetchable window gets handed to the CMP cards and these
 * devices fail PCI resource assignment ("BAR ... can't assign; no space").
 */
static bool is_a100(const struct pci_dev *dev)
{
	return dev->vendor == PCI_VENDOR_ID_NVIDIA &&
	       (dev->device == 0x20b5 || dev->device == 0x20b0 ||
		dev->device == 0x20b2 || dev->device == 0x20b7);
}

static resource_size_t dev_pref_size(struct pci_dev *dev)
{
	resource_size_t size = 0;
	int i;

	if (is_cmp(dev))
		return (64ULL << 30) + (32ULL << 20);

	/*
	 * We always shrink the A100 BAR1 to 64 GiB (the largest size below
	 * the 80 GiB framebuffer) so that two A100s plus the CMP fit in the
	 * 448 GiB root window. Report the post-resize size here; the actual
	 * ReBAR write happens in prepare_a100().
	 */
	if (is_a100(dev))
		return (64ULL << 30) + (32ULL << 20);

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
 * still be placed at an aligned offset inside it. A 128 GiB A100 BAR plus
 * its 32 MiB BAR3 only fits a 128 GiB-aligned window; the CMP needs 64 GiB.
 * Buses whose children are bridges keep the 64 GiB default so the overall
 * tree stays packable.
 */
static resource_size_t bus_direct_align(struct pci_bus *bus)
{
	struct pci_dev *dev;
	resource_size_t align = 0;

	list_for_each_entry(dev, &bus->devices, bus_list) {
		if (dev->subordinate)
			continue;
		if (is_cmp(dev))
			align = max(align, SZ_64G);
		else if (is_a100(dev))
			align = max(align, SZ_64G);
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

static int unlock_rebar(struct pci_dev *dev)
{
	void __iomem *pcfg;
	u16 cmd;
	u32 cap, ctrl;
	int ret = 0;

	pcfg = ioremap(pci_resource_start(dev, 0) + CMP_PCFG_OFFSET,
		       CMP_PCFG_LEN);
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
	if (!(cap & BIT(20)))
		pr_info(DRV_NAME ": %s: REBAR cap locked (%#x), unlocking\n",
			pci_name(dev), cap);

	writel(0x30, pcfg + CMP_CYA_RESIZE_BAR1);
	writel(0x8000000a, pcfg + CMP_BAR1_CONFIG);
	cap = readl(pcfg + CMP_REBAR_CAP_BAR1);
	if (cap == 0xffffffff || !(cap & BIT(20))) {
		pr_err(DRV_NAME ": %s: unlock did not take (%#x)\n",
		       pci_name(dev), cap);
		ret = -EIO;
		goto out;
	}

	ctrl = readl(pcfg + CMP_REBAR_CTRL_BAR1);
	ctrl &= ~0x3f00;
	ctrl |= 16 << 8;
	writel(ctrl, pcfg + CMP_REBAR_CTRL_BAR1);
	ctrl = readl(pcfg + CMP_REBAR_CTRL_BAR1);
	pr_info(DRV_NAME ": %s: REBAR ctrl now %#x (size=%u)\n",
		pci_name(dev), ctrl, (ctrl >> 8) & 0x3f);
out:
	pci_write_config_word(dev, PCI_COMMAND, cmd);
	iounmap(pcfg);
	return ret;
}

static int prepare_gpu(struct pci_dev *dev, bool do_commit)
{
	struct resource *r1 = &dev->resource[1];
	struct resource *r3 = &dev->resource[3];
	u16 cmd = 0;

	pr_info(DRV_NAME ": GPU %s: BAR1 %#llx/%#llx BAR3 %#llx/%#llx -> 64G/32M\n",
		pci_name(dev),
		(unsigned long long)r1->start,
		(unsigned long long)resource_size(r1),
		(unsigned long long)r3->start,
		(unsigned long long)resource_size(r3));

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

	if (unlock_rebar(dev)) {
		pci_write_config_word(dev, PCI_COMMAND, cmd);
		return -EIO;
	}

	pci_release_resource(dev, 1);
	pci_release_resource(dev, 3);

	r1->start = 0;
	r1->end = (64ULL << 30) - 1;
	r1->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH |
		     IORESOURCE_MEM_64 | IORESOURCE_SIZEALIGN;

	r3->start = 0;
	r3->end = (32ULL << 20) - 1;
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
	int idx = pci_rebar_bytes_to_size(64ULL << 30);
	int cap = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_REBAR);
	u32 ctrl;
	u16 cmd = 0;

	pr_info(DRV_NAME ": A100 %s: possible BAR1 sizes=%#x, 64G index=%d\n",
		pci_name(dev), sizes, idx);

	if (!(sizes & BIT(idx))) {
		pr_err(DRV_NAME ": %s: 64G BAR1 not supported\n",
		       pci_name(dev));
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
	r1->end = (64ULL << 30) - 1;
	r1->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH |
		     IORESOURCE_MEM_64 | IORESOURCE_SIZEALIGN |
		     IORESOURCE_UNSET |
		     PCI_BASE_ADDRESS_MEM_TYPE_64 |
		     PCI_BASE_ADDRESS_MEM_PREFETCH;

	r3->start = 0;
	r3->end = (32ULL << 20) - 1;
	r3->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH |
		     IORESOURCE_MEM_64 | IORESOURCE_SIZEALIGN |
		     PCI_BASE_ADDRESS_MEM_TYPE_64 |
		     PCI_BASE_ADDRESS_MEM_PREFETCH;

	/*
	 * Shrink BAR1 to 64 GiB so two A100s (64G+32M each) plus the CMP
	 * fit the 448 GiB root window. The firmware leaves the A100 BAR1
	 * at 128 GiB, which cannot be packed twice.
	 *
	 * NVIDIA places a supported-sizes register before each control
	 * register, so BAR1's control lives at cap + 0x10 instead of the
	 * standard cap + 0x0c. pci_resize_resource() writes the standard
	 * offset (hitting the supported-sizes register) and also tries to
	 * reassign immediately, which fails before our windows exist, so
	 * write the control register directly and leave assignment to
	 * pci_bus_assign_resources() below.
	 */
	pci_read_config_word(dev, PCI_COMMAND, &cmd);
	pci_write_config_word(dev, PCI_COMMAND, cmd & ~PCI_COMMAND_MEMORY);
	pci_read_config_dword(dev, cap + 0x10, &ctrl);
	ctrl &= ~PCI_REBAR_CTRL_BAR_SIZE;
	ctrl |= (u32)idx << PCI_REBAR_CTRL_BAR_SHIFT;
	pci_write_config_dword(dev, cap + 0x10, ctrl);
	pci_read_config_dword(dev, cap + 0x10, &ctrl);
	pr_info(DRV_NAME ": %s: BAR1 ctrl now %#x (size idx=%u)\n",
		pci_name(dev), ctrl,
		(ctrl & PCI_REBAR_CTRL_BAR_SIZE) >> PCI_REBAR_CTRL_BAR_SHIFT);

	r1->end = (64ULL << 30) - 1;
	r1->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH |
		     IORESOURCE_MEM_64 | IORESOURCE_SIZEALIGN |
		     IORESOURCE_UNSET |
		     PCI_BASE_ADDRESS_MEM_TYPE_64 |
		     PCI_BASE_ADDRESS_MEM_PREFETCH;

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
/* mode 5: hand-placed 128G / 128G / 64G BAR1 layout                  */
/*                                                                    */
/* 05:00.0 A100  BAR1 128G @0x2000000000  BAR3 32M @0x4000000000       */
/* 06:00.0 A100  BAR1 128G @0x6000000000  BAR3 32M @0x5FC0000000       */
/* 09:00.0 CMP   BAR1  64G @0x1000000000  BAR3 32M @0x0FC0000000       */
/*                                                                    */
/* Each device's BAR3 sits inside its own leaf bridge window, either   */
/* right behind (A100 #1) or right before (A100 #2, CMP) the 128G/64G  */
/* BAR1, so the whole tree ends at exactly 0x7fffffffff and fits the   */
/* 455.5G host-bridge window [0xe20000000-0x7fffffffff].               */
/* ------------------------------------------------------------------ */

#define BAR5_A100_128G	(128ULL << 30)
#define BAR5_CMP_64G	(64ULL << 30)
#define BAR5_BAR3_32M	(32ULL << 20)

struct bar5_pin {
	unsigned int bus, devfn;
	int resno;
	u64 start, size;
};

static const struct bar5_pin bar5_pins[] = {
	{ 5, PCI_DEVFN(0, 0), 1, 0x2000000000ULL, BAR5_A100_128G },
	{ 5, PCI_DEVFN(0, 0), 3, 0x4000000000ULL, BAR5_BAR3_32M },
	{ 6, PCI_DEVFN(0, 0), 1, 0x6000000000ULL, BAR5_A100_128G },
	{ 6, PCI_DEVFN(0, 0), 3, 0x5FC0000000ULL, BAR5_BAR3_32M },
	{ 9, PCI_DEVFN(0, 0), 1, 0x1000000000ULL, BAR5_CMP_64G },
	{ 9, PCI_DEVFN(0, 0), 3, 0x0FC0000000ULL, BAR5_BAR3_32M },
};

struct win5_pin {
	unsigned int bus;
	u64 start, end;
};

/* request order must be parents before children */
static const struct win5_pin win5_pins[] = {
	{ 1, 0x0FC0000000ULL, 0x7FFFFFFFFFULL },
	{ 2, 0x0FC0000000ULL, 0x7FFFFFFFFFULL },
	{ 3, 0x2000000000ULL, 0x7FFFFFFFFFULL },
	{ 4, 0x2000000000ULL, 0x7FFFFFFFFFULL },
	{ 5, 0x2000000000ULL, 0x4001FFFFFFULL },
	{ 6, 0x5FC0000000ULL, 0x7FFFFFFFFFULL },
	{ 7, 0x0FC0000000ULL, 0x1FFFFFFFFFULL },
	{ 8, 0x0FC0000000ULL, 0x1FFFFFFFFFULL },
	{ 9, 0x0FC0000000ULL, 0x1FFFFFFFFFULL },
};

static int a100_rebar_set_bar1(struct pci_dev *dev, u64 bytes)
{
	int idx = pci_rebar_bytes_to_size(bytes);
	int cap = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_REBAR);
	u32 sizes = pci_rebar_get_possible_sizes(dev, 1);
	u32 ctrl;

	if (!(sizes & BIT(idx))) {
		pr_err(DRV_NAME ": %s: BAR1 size %llu MiB unsupported (mask %#x)\n",
		       pci_name(dev), bytes >> 20, sizes);
		return -EOPNOTSUPP;
	}
	if (!cap) {
		pr_err(DRV_NAME ": %s: REBAR capability missing\n",
		       pci_name(dev));
		return -ENODEV;
	}

	pci_read_config_dword(dev, cap + 0x10, &ctrl);
	ctrl &= ~PCI_REBAR_CTRL_BAR_SIZE;
	ctrl |= (u32)idx << PCI_REBAR_CTRL_BAR_SHIFT;
	pci_write_config_dword(dev, cap + 0x10, ctrl);
	pci_read_config_dword(dev, cap + 0x10, &ctrl);
	pr_info(DRV_NAME ": %s: ReBAR BAR1 -> %llu MiB (ctrl %#x)\n",
		pci_name(dev), bytes >> 20, ctrl);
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
	pci_write_config_word(bridge, PCI_PREF_MEMORY_BASE,
			      (u16)(((u32)(start >> 20) << 4) |
				    PCI_PREF_RANGE_TYPE_64));
	pci_write_config_word(bridge, PCI_PREF_MEMORY_LIMIT,
			      (u16)((u32)(end >> 20) << 4));
	pci_write_config_dword(bridge, PCI_PREF_BASE_UPPER32,
			       (u32)(start >> 32));
	pci_write_config_dword(bridge, PCI_PREF_LIMIT_UPPER32,
			       (u32)(end >> 32));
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

	pci_read_config_word(dev, PCI_COMMAND, &cmd);
	if (on)
		cmd |= PCI_COMMAND_MEMORY;
	else
		cmd &= ~PCI_COMMAND_MEMORY;
	pci_write_config_word(dev, PCI_COMMAND, cmd);
}

static int apply5(bool do_commit)
{
	struct pci_dev *cmp, *gpus[3];
	struct pci_bus *top_bus, *bus;
	struct resource *top_win, *root_win, *r;
	const struct win5_pin *wp;
	resource_size_t min_start = ~0ULL, max_end = 0;
	int i, ret = 0;

	cmp = first_cmp();
	gpus[0] = pci_get_domain_bus_and_slot(0, 5, PCI_DEVFN(0, 0));
	gpus[1] = pci_get_domain_bus_and_slot(0, 6, PCI_DEVFN(0, 0));
	gpus[2] = cmp;
	if (!cmp || !gpus[0] || !gpus[1]) {
		pr_err(DRV_NAME ": mode5: expected GPUs missing\n");
		ret = -ENODEV;
		goto out;
	}

	top_bus = find_top_bus(cmp->bus);
	top_win = top_bus->resource[2];
	root_win = top_win ? top_win->parent : NULL;
	if (!top_win || !root_win) {
		pr_err(DRV_NAME ": mode5: top/root window missing\n");
		ret = -ENODEV;
		goto out;
	}

	for (i = 0; i < ARRAY_SIZE(win5_pins); i++) {
		struct pci_bus *pb = pci_find_bus(0, win5_pins[i].bus);
		struct resource *pw = pb ? pb->resource[2] : NULL;

		wp = &win5_pins[i];
		pr_info(DRV_NAME ": mode5 plan bus %02x win %#llx-%#llx (cur %#llx-%#llx)\n",
			wp->bus, wp->start, wp->end,
			pw ? (unsigned long long)pw->start : 0ULL,
			pw ? (unsigned long long)pw->end : 0ULL);
		min_start = min_t(u64, min_start, wp->start);
		max_end = max_t(u64, max_end, wp->end);
	}
	for (i = 0; i < ARRAY_SIZE(bar5_pins); i++)
		pr_info(DRV_NAME ": mode5 plan %02x:%02x.%d BAR%d %#llx+%#llx\n",
			bar5_pins[i].bus,
			PCI_SLOT(bar5_pins[i].devfn),
			PCI_FUNC(bar5_pins[i].devfn),
			bar5_pins[i].resno,
			bar5_pins[i].start, bar5_pins[i].size);

	if (min_start < root_win->start || max_end > root_win->end) {
		pr_err(DRV_NAME ": mode5 plan %#llx-%#llx outside root %#llx-%#llx\n",
		       (u64)min_start, (u64)max_end,
		       (u64)root_win->start, (u64)root_win->end);
		ret = -ERANGE;
		goto out;
	}

	if (!do_commit) {
		pr_info(DRV_NAME ": mode5 dry-run only (commit=1 to apply)\n");
		goto out;
	}

	/* 1. wake the cards and turn memory decode off */
	for (i = 0; i < 3; i++) {
		if (pci_set_power_state(gpus[i], PCI_D0))
			pr_warn(DRV_NAME ": mode5: %s could not force D0\n",
				pci_name(gpus[i]));
		gpu_decode(gpus[i], false);
	}
	msleep(20);

	/* 2. resize the BARs themselves in config space */
	for (i = 0; i < 2; i++) {
		ret = a100_rebar_set_bar1(gpus[i], BAR5_A100_128G);
		if (ret)
			goto out;
	}
	ret = prepare_gpu(cmp, true);
	if (ret) {
		pr_err(DRV_NAME ": mode5: CMP resize failed %d\n", ret);
		goto out;
	}

	/* 3. detach old prefetchable bridge windows, children first */
	for (i = ARRAY_SIZE(win5_pins) - 1; i >= 0; i--) {
		bus = pci_find_bus(0, win5_pins[i].bus);
		if (!bus)
			continue;
		r = bus->resource[2];
		if (r && r->parent)
			release_resource(r);
	}

	/* 4. re-attach the planned windows, parents first */
	for (i = 0; i < ARRAY_SIZE(win5_pins); i++) {
		struct resource *parent;

		bus = pci_find_bus(0, win5_pins[i].bus);
		if (!bus) {
			pr_err(DRV_NAME ": mode5: bus %02x gone\n",
			       win5_pins[i].bus);
			ret = -ENODEV;
			goto out;
		}
		r = bus->resource[2];
		r->start = win5_pins[i].start;
		r->end = win5_pins[i].end;
		r->flags &= ~(IORESOURCE_UNSET | IORESOURCE_STARTALIGN);
		r->flags |= IORESOURCE_MEM | IORESOURCE_PREFETCH |
			    IORESOURCE_MEM_64;
		parent = (i == 0) ? root_win : bus->parent->resource[2];
		ret = request_resource(parent, r);
		if (ret) {
			pr_err(DRV_NAME ": mode5: bus %02x insert %#llx-%#llx failed %d\n",
			       win5_pins[i].bus, win5_pins[i].start,
			       win5_pins[i].end, ret);
			goto out;
		}
	}

	/* 5. pin the GPU BARs inside their leaf windows */
	for (i = 0; i < ARRAY_SIZE(bar5_pins); i++) {
		const struct bar5_pin *bp = &bar5_pins[i];
		struct pci_dev *dev;

		dev = pci_get_domain_bus_and_slot(0, bp->bus, bp->devfn);
		if (!dev) {
			pr_err(DRV_NAME ": mode5: %02x:%02x.%d gone\n",
			       bp->bus, PCI_SLOT(bp->devfn),
			       PCI_FUNC(bp->devfn));
			ret = -ENODEV;
			goto out;
		}
		r = &dev->resource[bp->resno];
		if (r->parent)
			release_resource(r);
		r->start = bp->start;
		r->end = bp->start + bp->size - 1;
		r->flags = IORESOURCE_MEM | IORESOURCE_PREFETCH |
			   IORESOURCE_MEM_64 |
			   PCI_BASE_ADDRESS_MEM_TYPE_64 |
			   PCI_BASE_ADDRESS_MEM_PREFETCH;
		ret = request_resource(dev->bus->resource[2], r);
		pci_dev_put(dev);
		if (ret) {
			pr_err(DRV_NAME ": mode5: pin BAR%d of %02x:%02x.%d failed %d\n",
			       bp->resno, bp->bus, PCI_SLOT(bp->devfn),
			       PCI_FUNC(bp->devfn), ret);
			goto out;
		}
	}

	/* 6. 32-bit BAR0 layout (only needed at boot; live runs keep it) */
	{
		struct pci_dev *a = gpus[0];

		if (!a->resource[0].parent) {
			for (i = 0; i < 2; i++) {
				r = &gpus[i]->resource[0];
				if (r->parent)
					pci_release_resource(gpus[i], 0);
				r->start = 0;
				r->end = (16ULL << 20) - 1;
				r->flags |= IORESOURCE_MEM |
					    IORESOURCE_SIZEALIGN;
			}
			if (top_bus->resource[1] &&
			    top_bus->resource[1]->parent) {
				ret = apply_mem_layout(top_bus,
						       top_bus->resource[1]->parent);
				pr_info(DRV_NAME ": mode5: mem layout -> %d\n",
					ret);
				if (ret)
					goto out;
			}
		}
	}

	/* 7. let the core pick up anything still unclaimed (BAR0s) */
	pci_bus_assign_resources(top_bus);

	/* 8. push the pinned addresses and windows into the hardware */
	for (i = 0; i < ARRAY_SIZE(bar5_pins); i++) {
		const struct bar5_pin *bp = &bar5_pins[i];
		struct pci_dev *dev;

		dev = pci_get_domain_bus_and_slot(0, bp->bus, bp->devfn);
		if (!dev)
			continue;
		write_bar64(dev, bp->resno, bp->start);
		pci_dev_put(dev);
	}
	for (i = 0; i < ARRAY_SIZE(win5_pins); i++) {
		struct resource *mw;

		bus = pci_find_bus(0, win5_pins[i].bus);
		if (!bus || !bus->self)
			continue;
		/* the core skips register writes for windows that keep a
		 * parent, so push the 32-bit BAR0 windows too */
		mw = bus->resource[1];
		if (mw)
			write_bridge_mem_window(bus->self, mw->start, mw->end);
		write_bridge_pref_window(bus->self,
					 win5_pins[i].start,
					 win5_pins[i].end);
	}

	/* 9. decode on and verify */
	for (i = 0; i < 3; i++) {
		u16 cmd = 0;

		gpu_decode(gpus[i], true);
		pci_read_config_word(gpus[i], PCI_COMMAND, &cmd);
		pr_info(DRV_NAME ": mode5 verify %s BAR1 %#llx-%#llx flags %#lx BAR3 %#llx-%#llx cmd %#x\n",
			pci_name(gpus[i]),
			(u64)gpus[i]->resource[1].start,
			(u64)gpus[i]->resource[1].end,
			gpus[i]->resource[1].flags,
			(u64)gpus[i]->resource[3].start,
			(u64)gpus[i]->resource[3].end,
			cmd);
	}

out:
	pci_dev_put(gpus[0]);
	pci_dev_put(gpus[1]);
	pci_dev_put(cmp);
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

	if (mode == 5)
		return apply5(commit);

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
	return 0;
}

static void __exit cmp_rebar_shim_exit(void)
{
	pr_info(DRV_NAME ": unloaded\n");
}

module_init(cmp_rebar_shim_init);
module_exit(cmp_rebar_shim_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("cmp-rebar-shim contributors");
MODULE_DESCRIPTION("Runtime 64G BAR1 window shim for NVIDIA CMP 170HX");
MODULE_VERSION("0.1.2");
