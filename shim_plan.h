/* SPDX-License-Identifier: GPL-2.0 */
/*
 * shim_plan.h - packing of GPU BARs and the bridge windows in front of them.
 *
 * Pure arithmetic on addresses: no PCI access, no kernel state, so it can be
 * unit-tested off-box (tests/test_plan.c). The module (cmp_rebar_shim.c)
 * collects the topology, calls shim_pack_fit() and writes what comes back.
 *
 * The problem
 * -----------
 * A 64-bit prefetchable BAR must start at an address aligned to its own size,
 * and a bridge window has to contain everything behind it. Laying BARs out end
 * to end therefore costs two alignment steps per device: after a 128 GiB BAR1
 * plus a 32 MiB BAR3, the next BAR1 has to move to the next 128 GiB boundary,
 * so 32 MiB of real demand is paid for with 128 GiB of address space. Servers
 * have aperture to spare; a consumer host bridge often does not, and that is
 * exactly where the resize fails.
 *
 * What the packer does instead
 * ----------------------------
 * 1. Places BAR3 *below* its BAR1, inside the alignment gap BAR1 leaves
 *    anyway, so the gap is used rather than paid for.
 * 2. Packs the largest BAR1 first (best-fit-decreasing for alignment
 *    constrained placement): fewer alignment jumps, tighter span.
 * 3. Searches candidate blocks - the aperture minus the ranges the top window
 *    may not cover (iGPU aperture, another root port) - so a fragmented
 *    aperture is still used.
 * 4. Gives every card as much BAR1 as the aperture allows: each card asks for
 *    its own largest supported size, and when the space disagrees the smallest
 *    card gives way first, one supported size at a time, down to its floor. The
 *    biggest card is the last to lose anything, and a floor of its own largest
 *    size pins a card that cannot work with less.
 * 5. Never puts an address on something that belongs to somebody else; see
 *    struct shim_foreign / struct shim_hold_req for who may live where.
 *
 * Conventions
 * -----------
 * - Ranges are inclusive; end < start means "empty".
 * - BAR sizes are powers of two, in bytes; BAR1 is required for every device.
 * - Windows are aligned to the bridge granularity (1 MiB).
 * - buses[] is ordered parents before children; index 0 is the top window.
 * - shim_plan_validate() re-checks every result; the module refuses to write
 *   hardware unless the plan passes.
 */
#ifndef CMP_REBAR_SHIM_PLAN_H
#define CMP_REBAR_SHIM_PLAN_H

#define SHIM_OK		0
#define SHIM_EINVAL	1
#define SHIM_ENOSPC	2

#define SHIM_WIN_GRAN	(1ULL << 20)
#define SHIM_MAX_DEVS	16
#define SHIM_MAX_BUS	32
#define SHIM_MAX_RANGES	32
#define SHIM_MAX_SIZES	16
#define SHIM_MAX_TRIES	64	/* steps past a range in one placement pass */
#define SHIM_MAX_STEPS	512	/* ladder steps across all devices */

typedef unsigned long long shim_u64;

struct shim_range {
	shim_u64 start, end;
};

/* One endpoint whose BARs we lay out. */
struct shim_dev_req {
	int id;			/* caller's key, e.g. (bus << 8) | devfn */
	int bus;		/* index into buses[] this endpoint sits on */
	shim_u64 bar1_size;	/* one entry of sizes[] */
	shim_u64 bar3_size;	/* power of two, 0 = no BAR3 to place */
	shim_u64 sizes[SHIM_MAX_SIZES];	/* supported BAR1 sizes, largest first,
					 * sizes[0] the size being asked for
					 */
	int nsizes;
	/*
	 * The smallest BAR1 this card may be given, or 0 for "as small as it
	 * will go". A card that needs the whole framebuffer mapped - a CMP
	 * 170HX - cannot work below its own largest size, so its floor is that
	 * size and the packer will degrade the other cards around it rather
	 * than hand back a layout whose driver cannot initialise.
	 */
	shim_u64 bar1_min;
};

/* One bridge window we program. */
struct shim_bus_req {
	int id;			/* caller's key, e.g. the secondary bus number */
	int parent;		/* index into buses[] holding the parent window,
				 * -1 for the top window (which must be [0])
				 */
};

/*
 * A range that belongs to a device we do not move, somewhere in our subtree.
 * @bus is the deepest window we program that may contain it (its ancestors may
 * too); -1 means none may. @must_cover asks for the window at @bus, and every
 * window above it, to keep covering the range: that is how a bridge subtree we
 * cannot move survives while everything around it is rewritten.
 */
struct shim_foreign {
	struct shim_range range;
	int bus;
	int must_cover;
};

/* A range that must end up inside one specific window we program. */
struct shim_hold_req {
	int bus;		/* index into buses[] */
	struct shim_range range;
};

struct shim_constraints {
	struct shim_foreign foreign[SHIM_MAX_RANGES];
	int nforeign;
	struct shim_hold_req hold[SHIM_MAX_DEVS];
	int nhold;
	struct shim_range outside[SHIM_MAX_RANGES];	/* no window may touch */
	int noutside;
};

struct shim_dev_plan {
	int id;
	shim_u64 bar1_start, bar1_size;
	shim_u64 bar3_start, bar3_size;
};

struct shim_win_plan {
	int id;
	int parent;		/* index into wins[], -1 for the top window */
	struct shim_range range;
	int used;
};

struct shim_plan {
	struct shim_dev_plan devs[SHIM_MAX_DEVS];
	int ndevs;
	struct shim_win_plan wins[SHIM_MAX_BUS];
	int nbuses;
	shim_u64 start, end;	/* the top window, == wins[0].range */
	shim_u64 span;		/* end - start + 1 */
	shim_u64 bytes;		/* bytes really claimed by BARs */
	int shrinks;		/* how often a BAR1 had to be reduced */
	int block;		/* candidate block that was used */
};

/* ------------------------------------------------------------------ */

static inline int shim_is_pow2(shim_u64 v)
{
	return v != 0 && (v & (v - 1)) == 0;
}

static inline shim_u64 shim_align_up(shim_u64 v, shim_u64 a)
{
	return (v + a - 1) & ~(a - 1);
}

static inline shim_u64 shim_align_down(shim_u64 v, shim_u64 a)
{
	return v & ~(a - 1);
}

/* ------------------------------------------------------------------ */
/* The bridge prefetchable window registers, in and out.                 */
/*                                                                       */
/* A 64-bit prefetchable window is spread over four registers: the base  */
/* and limit words hold bits 31:20 of the two addresses in their upper   */
/* twelve bits - bits 3:1 of the base word are the range type, bit 0 is  */
/* reserved, and the limit word's low four are ignored - while the two   */
/* upper dwords hold bits 63:32. The low 20 bits of a window address are  */
/* not stored anywhere: they are hardwired zero, which is what makes     */
/* SHIM_WIN_GRAN the packer's granularity.                              */
/*                                                                       */
/* Both directions live here because reading a window back from the upper */
/* dwords alone was tried, and it is wrong whenever a window does not     */
/* start on a 4 GiB boundary: the four registers of the packed window     */
/* 0x1ffe000000-0x7fffffffff on the test box are base=0xfe04,             */
/* base_upper=0x1f, limit=0xfff0, limit_upper=0x7f, and an upper-only     */
/* read returns 0x1f00000000-0x7000000000 - the hardware had accepted the */
/* write exactly, and the module rejected its own plan and rolled back.   */
/* Encode and decode therefore have to be one pair, tested as a pair.    */
/* ------------------------------------------------------------------ */

#define SHIM_PREF_ADDR_MASK	0xfff0u	/* the address bits of a base/limit word */
#define SHIM_PREF_TYPE_64	0x0004u	/* the base word's range type: 64-bit window */
#define SHIM_PREF_ADDR_SHIFT	16	/* word bits 15:4 hold address bits 31:20 */

static inline void shim_pref_window_encode(shim_u64 start, shim_u64 end,
					    unsigned *base_w, unsigned *limit_w,
					    shim_u64 *base_u, shim_u64 *limit_u)
{
	*base_w = (unsigned)(((start >> SHIM_PREF_ADDR_SHIFT) &
			      SHIM_PREF_ADDR_MASK) | SHIM_PREF_TYPE_64);
	*limit_w = (unsigned)((end >> SHIM_PREF_ADDR_SHIFT) & SHIM_PREF_ADDR_MASK);
	*base_u = start >> 32;
	*limit_u = end >> 32;
}

static inline void shim_pref_window_decode(unsigned base_w, shim_u64 base_u,
					   unsigned limit_w, shim_u64 limit_u,
					   shim_u64 *start, shim_u64 *end)
{
	*start = (base_u << 32) |
		 ((shim_u64)(base_w & SHIM_PREF_ADDR_MASK) << SHIM_PREF_ADDR_SHIFT);
	*end = (limit_u << 32) |
	       ((shim_u64)(limit_w & SHIM_PREF_ADDR_MASK) << SHIM_PREF_ADDR_SHIFT) |
	       (SHIM_WIN_GRAN - 1);
}

/* Can a window be given to a bridge at all? Twelve address bits plus two upper
 * dwords only say where a window begins and ends to the megabyte, so a plan whose
 * edges are anywhere else cannot be written, and must not be attempted.
 */
static inline int shim_pref_window_representable(shim_u64 start, shim_u64 end)
{
	return (start & (SHIM_WIN_GRAN - 1)) == 0 &&
	       (end & (SHIM_WIN_GRAN - 1)) == (SHIM_WIN_GRAN - 1) &&
	       end > start;
}

static inline int shim_overlap(struct shim_range a, struct shim_range b)
{
	return a.end >= b.start && b.end >= a.start;
}

/* Does @r touch [base, limit] at all? A range that does not can never collide
 * with a window or a BAR placed inside the aperture, so it is no constraint.
 */
static inline int shim_range_touches(const struct shim_range *r, shim_u64 base,
				     shim_u64 limit)
{
	return r->end >= base && r->start <= limit;
}

/* Is @r completely inside [base, limit]? Only then can a window confined to
 * the aperture reach over it; asking for that of a range that pokes out, or
 * sits entirely below or above it, is impossible rather than merely tight.
 */
static inline int shim_range_within(const struct shim_range *r, shim_u64 base,
				    shim_u64 limit)
{
	return r->start >= base && r->end <= limit;
}

/* Is @anc an ancestor of, or identical to, @idx? */
static inline int shim_is_ancestor(const struct shim_bus_req *buses, int anc,
				   int idx)
{
	int guard = 0;

	while (idx >= 0 && guard++ <= SHIM_MAX_BUS) {
		if (idx == anc)
			return 1;
		idx = buses[idx].parent;
	}
	return 0;
}

static inline int shim_valid_tree(const struct shim_bus_req *buses, int nbuses)
{
	int i;

	if (!buses || nbuses < 1 || nbuses > SHIM_MAX_BUS)
		return 0;
	if (buses[0].parent >= 0)
		return 0;
	for (i = 0; i < nbuses; i++) {
		if (buses[i].parent >= nbuses || buses[i].parent == i)
			return 0;
		if (buses[i].parent > i)	/* parents must come first */
			return 0;
	}
	return 1;
}

static inline int shim_valid_devs(const struct shim_dev_req *devs, int ndevs,
				  int nbuses)
{
	int i;

	if (!devs || ndevs < 1 || ndevs > SHIM_MAX_DEVS)
		return 0;
	for (i = 0; i < ndevs; i++) {
		if (devs[i].bus < 0 || devs[i].bus >= nbuses)
			return 0;
		if (!shim_is_pow2(devs[i].bar1_size))
			return 0;
		if (devs[i].bar3_size && !shim_is_pow2(devs[i].bar3_size))
			return 0;
		if (devs[i].bar3_size > devs[i].bar1_size)
			return 0;
		/* A floor above the size being asked for is a contradiction, and
		 * a floor the ladder cannot express would strand the device.
		 */
		if (devs[i].bar1_min > devs[i].bar1_size)
			return 0;
	}
	return 1;
}

static inline int shim_valid_constraints(const struct shim_constraints *c,
					 int nbuses)
{
	int i;

	if (!c)
		return 0;
	if (c->nforeign > SHIM_MAX_RANGES || c->nhold > SHIM_MAX_DEVS ||
	    c->noutside > SHIM_MAX_RANGES)
		return 0;
	for (i = 0; i < c->nforeign; i++) {
		if (c->foreign[i].range.end < c->foreign[i].range.start)
			return 0;
		if (c->foreign[i].bus >= nbuses)
			return 0;
	}
	for (i = 0; i < c->nhold; i++) {
		if (c->hold[i].bus < 0 || c->hold[i].bus >= nbuses)
			return 0;
		if (c->hold[i].range.end < c->hold[i].range.start)
			return 0;
	}
	for (i = 0; i < c->noutside; i++) {
		if (c->outside[i].end < c->outside[i].start)
			return 0;
	}
	return 1;
}

/* The two BAR ranges of a planned device; the BAR3 range is empty if none. */
static inline void shim_dev_ranges(const struct shim_dev_plan *d,
				   struct shim_range *bar1,
				   struct shim_range *bar3)
{
	bar1->start = d->bar1_start;
	bar1->end = d->bar1_start + d->bar1_size - 1;
	bar3->start = 1;	/* empty range: start > end */
	bar3->end = 0;
	if (d->bar3_size) {
		bar3->start = d->bar3_start;
		bar3->end = d->bar3_start + d->bar3_size - 1;
	}
}

/* Do two planned devices touch each other's BARs? */
static inline int shim_devs_cross(const struct shim_dev_plan *a,
				  const struct shim_dev_plan *b)
{
	struct shim_range a1, a3, b1, b3;

	shim_dev_ranges(a, &a1, &a3);
	shim_dev_ranges(b, &b1, &b3);
	if (shim_overlap(a1, b1))
		return 1;
	if (b->bar3_size && shim_overlap(a1, b3))
		return 1;
	if (a->bar3_size) {
		if (shim_overlap(a3, b1))
			return 1;
		if (b->bar3_size && shim_overlap(a3, b3))
			return 1;
	}
	return 0;
}

static inline int shim_dev_overlap(const struct shim_dev_plan *d,
				   struct shim_range r)
{
	struct shim_range b1, b3;

	shim_dev_ranges(d, &b1, &b3);
	return shim_overlap(b1, r) || (d->bar3_size && shim_overlap(b3, r));
}

/* May the window at @win contain @f's range? Only its own subtree may. */
static inline int shim_win_may_hold(const struct shim_bus_req *buses, int win,
				    const struct shim_foreign *f)
{
	if (f->bus < 0)
		return 0;
	return shim_is_ancestor(buses, win, f->bus);
}

static inline const struct shim_dev_req *shim_find_req(const struct shim_dev_req *devs,
						       int ndevs, int id)
{
	int i;

	for (i = 0; i < ndevs; i++) {
		if (devs[i].id == id)
			return &devs[i];
	}
	return NULL;
}

/* Grow the window at @win and every window above it until @r fits inside all of
 * them: a bridge has to decode whatever is behind it, at every level.
 */
static inline int shim_fold_win(struct shim_plan *out,
				const struct shim_bus_req *buses, int nbuses,
				int win, struct shim_range r)
{
	int depth;

	for (depth = 0; win >= 0; depth++, win = buses[win].parent) {
		if (depth > nbuses)
			return SHIM_EINVAL;	/* parent cycle */
		if (!out->wins[win].used) {
			out->wins[win].used = 1;
			out->wins[win].range = r;
			continue;
		}
		if (r.start < out->wins[win].range.start)
			out->wins[win].range.start = r.start;
		if (r.end > out->wins[win].range.end)
			out->wins[win].range.end = r.end;
	}
	return SHIM_OK;
}

/*
 * Re-check a plan: alignment, containment, bridge granularity, that no BAR and
 * no window sits on a range owned by somebody else, that a device's two BARs
 * share one window and that unrelated windows do not overlap each other.
 *
 * SHIM_EINVAL means the plan itself is inconsistent (a bug); SHIM_ENOSPC means
 * it is well formed but cannot coexist with the constraints.
 */
static inline int shim_plan_validate(const struct shim_bus_req *buses,
				     int nbuses,
				     const struct shim_dev_req *devs,
				     int ndevs,
				     const struct shim_constraints *c,
				     const struct shim_plan *p)
{
	int i, j, k;

	if (!shim_valid_tree(buses, nbuses) ||
	    !shim_valid_devs(devs, ndevs, nbuses) ||
	    !shim_valid_constraints(c, nbuses) || !p)
		return SHIM_EINVAL;
	if (p->nbuses != nbuses || p->ndevs != ndevs)
		return SHIM_EINVAL;

	for (i = 0; i < nbuses; i++) {
		if (p->wins[i].id != buses[i].id ||
		    p->wins[i].parent != buses[i].parent)
			return SHIM_EINVAL;
		if (!p->wins[i].used)
			continue;
		if (p->wins[i].range.start > p->wins[i].range.end)
			return SHIM_EINVAL;
		if (p->wins[i].range.start % SHIM_WIN_GRAN)
			return SHIM_EINVAL;
		if ((p->wins[i].range.end + 1) % SHIM_WIN_GRAN)
			return SHIM_EINVAL;
		if (buses[i].parent >= 0) {
			if (!p->wins[buses[i].parent].used)
				return SHIM_EINVAL;
			if (p->wins[i].range.start < p->wins[buses[i].parent].range.start ||
			    p->wins[i].range.end > p->wins[buses[i].parent].range.end)
				return SHIM_EINVAL;
		}
	}

	for (i = 0; i < ndevs; i++) {
		const struct shim_dev_plan *d = &p->devs[i];
		const struct shim_dev_req *r;
		struct shim_range b1, b3;
		int leaf;

		r = shim_find_req(devs, ndevs, d->id);
		if (!r)
			return SHIM_EINVAL;
		if (d->bar1_size != r->bar1_size || d->bar3_size != r->bar3_size)
			return SHIM_EINVAL;
		if (!shim_is_pow2(d->bar1_size))
			return SHIM_EINVAL;
		if (d->bar1_start % d->bar1_size)
			return SHIM_EINVAL;

		leaf = r->bus;
		if (!p->wins[leaf].used)
			return SHIM_EINVAL;

		shim_dev_ranges(d, &b1, &b3);
		if (b1.start < p->wins[leaf].range.start ||
		    b1.end > p->wins[leaf].range.end)
			return SHIM_EINVAL;
		if (d->bar3_size) {
			if (d->bar3_start % d->bar3_size)
				return SHIM_EINVAL;
			if (b3.start < p->wins[leaf].range.start ||
			    b3.end > p->wins[leaf].range.end)
				return SHIM_EINVAL;
		}

		/* Two BARs of one device on top of each other is a bug. */
		if (d->bar3_size && shim_overlap(b1, b3))
			return SHIM_EINVAL;

		/* Someone else's range, or another device's BAR. */
		for (k = 0; k < c->nforeign; k++) {
			if (shim_dev_overlap(d, c->foreign[k].range))
				return SHIM_ENOSPC;
		}
		for (k = 0; k < c->nhold; k++) {
			if (shim_dev_overlap(d, c->hold[k].range))
				return SHIM_ENOSPC;
		}
		for (j = 0; j < ndevs; j++) {
			if (j == i)
				continue;
			if (shim_devs_cross(d, &p->devs[j]))
				return SHIM_EINVAL;
		}
	}

	for (i = 0; i < nbuses; i++) {
		if (!p->wins[i].used)
			continue;

		for (k = 0; k < c->nforeign; k++) {
			if (!shim_overlap(p->wins[i].range, c->foreign[k].range))
				continue;
			if (!shim_win_may_hold(buses, i, &c->foreign[k]))
				return SHIM_ENOSPC;
		}
		for (k = 0; k < c->nhold; k++) {
			if (c->hold[k].bus != i)
				continue;
			if (c->hold[k].range.start < p->wins[i].range.start ||
			    c->hold[k].range.end > p->wins[i].range.end)
				return SHIM_EINVAL;
		}
		for (k = 0; k < c->noutside; k++) {
			if (shim_overlap(p->wins[i].range, c->outside[k]))
				return SHIM_ENOSPC;
		}
	}

	for (i = 0; i < c->nforeign; i++) {
		int win;

		if (!c->foreign[i].must_cover)
			continue;
		/* A subtree we do not reprogram has to keep being decoded by
		 * the window of the bus it sits on, and therefore by every
		 * window above it. Asking for that of a range no window of
		 * ours may ever hold is a contradiction.
		 */
		win = c->foreign[i].bus;
		if (win < 0 || !p->wins[win].used)
			return SHIM_EINVAL;
		if (c->foreign[i].range.start < p->wins[win].range.start ||
		    c->foreign[i].range.end > p->wins[win].range.end)
			return SHIM_EINVAL;
	}

	/* Unrelated windows may not overlap: two bridges would then decode the
	 * same address and a DMA would land on the wrong device.
	 */
	for (i = 0; i < nbuses; i++) {
		if (!p->wins[i].used)
			continue;
		for (j = i + 1; j < nbuses; j++) {
			if (!p->wins[j].used)
				continue;
			if (shim_is_ancestor(buses, i, j) ||
			    shim_is_ancestor(buses, j, i))
				continue;
			if (shim_overlap(p->wins[i].range, p->wins[j].range))
				return SHIM_ENOSPC;
		}
	}

	if (!p->wins[0].used)
		return SHIM_EINVAL;
	if (p->start != p->wins[0].range.start || p->end != p->wins[0].range.end)
		return SHIM_EINVAL;
	if (p->span != p->end - p->start + 1)
		return SHIM_EINVAL;

	return SHIM_OK;
}

/* One first-fit attempt inside [base, limit]. @out is valid only on SHIM_OK. */
static inline int shim_pack(const struct shim_bus_req *buses, int nbuses,
			    const struct shim_dev_req *devs, int ndevs,
			    const struct shim_constraints *c,
			    shim_u64 base, shim_u64 limit,
			    struct shim_plan *out)
{
	int order[SHIM_MAX_DEVS];
	int i, j, k, n, pos, ret;
	shim_u64 cursor, b1, b3, a1, a3;
	struct shim_range r;

	if (!shim_valid_tree(buses, nbuses) ||
	    !shim_valid_devs(devs, ndevs, nbuses) ||
	    !shim_valid_constraints(c, nbuses))
		return SHIM_EINVAL;
	if (limit < base)
		return SHIM_ENOSPC;

	for (i = 0; i < ndevs; i++) {
		if (devs[i].bar1_size > limit - base + 1)
			return SHIM_ENOSPC;
		order[i] = i;
	}

	/* Largest BAR1 first: fewer alignment jumps, tighter span. */
	for (i = 1; i < ndevs; i++) {
		k = order[i];
		for (j = i - 1;
		     j >= 0 && devs[order[j]].bar1_size < devs[k].bar1_size; j--)
			order[j + 1] = order[j];
		order[j + 1] = k;
	}

	for (i = 0; i < nbuses; i++) {
		out->wins[i].id = buses[i].id;
		out->wins[i].parent = buses[i].parent;
		out->wins[i].range.start = 0;
		out->wins[i].range.end = 0;
		out->wins[i].used = 0;
	}
	out->nbuses = nbuses;
	out->ndevs = 0;

	cursor = shim_align_up(base, SHIM_WIN_GRAN);
	for (n = 0; n < ndevs; n++) {
		const struct shim_dev_req *d = &devs[order[n]];
		struct shim_dev_plan *p = &out->devs[n];

		a1 = d->bar1_size;
		a3 = d->bar3_size ? d->bar3_size : a1;
		p->id = d->id;
		p->bar1_size = d->bar1_size;
		p->bar3_size = d->bar3_size;

		for (pos = 0; pos < SHIM_MAX_TRIES; pos++) {
			int blocked = 0;

			b1 = shim_align_up(cursor, a1);
			if (b1 < cursor || b1 + a1 - 1 > limit)
				return SHIM_ENOSPC;

			/* BAR3 goes just below BAR1 when the gap can hold it. */
			if (d->bar3_size) {
				b3 = (b1 >= cursor + a3) ? b1 - a3 : b1 + a1;
				if (b3 + a3 - 1 > limit)
					return SHIM_ENOSPC;
			} else {
				b3 = b1;
			}

			r.start = b1;
			r.end = b1 + a1 - 1;
			if (d->bar3_size) {
				if (b3 < r.start)
					r.start = b3;
				if (b3 + a3 - 1 > r.end)
					r.end = b3 + a3 - 1;
			}

			/* Somebody else is in the way: step past them. */
			for (i = 0; i < c->nforeign; i++) {
				if (!shim_overlap(r, c->foreign[i].range))
					continue;
				cursor = shim_align_up(c->foreign[i].range.end + 1,
						       SHIM_WIN_GRAN);
				blocked = 1;
				break;
			}
			for (i = 0; !blocked && i < c->nhold; i++) {
				if (!shim_overlap(r, c->hold[i].range))
					continue;
				cursor = shim_align_up(c->hold[i].range.end + 1,
						       SHIM_WIN_GRAN);
				blocked = 1;
				break;
			}
			if (!blocked)
				break;
			if (cursor > limit)
				return SHIM_ENOSPC;
		}
		if (pos == SHIM_MAX_TRIES)
			return SHIM_ENOSPC;

		p->bar1_start = b1;
		p->bar3_start = d->bar3_size ? b3 : 0;

		/* Fold into the endpoint's window and every ancestor. */
		ret = shim_fold_win(out, buses, nbuses, d->bus, r);
		if (ret)
			return ret;

		cursor = r.end + 1;
		if (cursor <= r.end)	/* wrapped */
			return SHIM_ENOSPC;
		out->ndevs = n + 1;
	}

	/* Ranges of devices we do not move but that sit behind our bridges: the
	 * window we program for that bus, and every window above it, has to keep
	 * covering them. A hold names the window outright; a must_cover foreign
	 * is the same demand plus the promise that no BAR goes near it, which is
	 * what every foreign range already gives us.
	 */
	for (i = 0; i < c->nhold; i++) {
		ret = shim_fold_win(out, buses, nbuses, c->hold[i].bus,
				    c->hold[i].range);
		if (ret)
			return ret;
	}
	for (i = 0; i < c->nforeign; i++) {
		if (!c->foreign[i].must_cover)
			continue;
		if (c->foreign[i].bus < 0)
			return SHIM_EINVAL;	/* nothing may hold it */
		ret = shim_fold_win(out, buses, nbuses, c->foreign[i].bus,
				    c->foreign[i].range);
		if (ret)
			return ret;
	}

	/* Round out to the bridge granularity. */
	for (i = 0; i < nbuses; i++) {
		if (!out->wins[i].used)
			continue;
		out->wins[i].range.start = shim_align_down(out->wins[i].range.start,
							   SHIM_WIN_GRAN);
		out->wins[i].range.end = shim_align_up(out->wins[i].range.end + 1,
						       SHIM_WIN_GRAN) - 1;
	}
	if (!out->wins[0].used)
		return SHIM_EINVAL;

	out->start = out->wins[0].range.start;
	out->end = out->wins[0].range.end;
	if (out->start < base || out->end > limit)
		return SHIM_ENOSPC;

	out->span = out->end - out->start + 1;
	out->bytes = 0;
	for (i = 0; i < ndevs; i++)
		out->bytes += out->devs[i].bar1_size + out->devs[i].bar3_size;

	ret = shim_plan_validate(buses, nbuses, devs, ndevs, c, out);
	if (ret)
		return ret;
	return SHIM_OK;
}

/* The k-th range that gets in the way, from either list. */
static inline const struct shim_range *shim_hole(const struct shim_constraints *c,
						 int k)
{
	if (k < c->nforeign)
		return &c->foreign[k].range;
	return &c->outside[k - c->nforeign];
}

/* Is @at inside a reserved range? If so, @past gets the first address above it. */
static inline int shim_hole_covers(const struct shim_constraints *c, int n,
				   shim_u64 at, shim_u64 *past)
{
	int i;

	for (i = 0; i < n; i++) {
		const struct shim_range *h = shim_hole(c, i);

		if (h->start <= at && h->end >= at) {
			if (h->end == ~0ULL)
				*past = 0;
			else
				*past = shim_align_up(h->end + 1, SHIM_WIN_GRAN);
			return 1;
		}
	}
	return 0;
}

/* End of the free run starting at @from: just before the first reserved range
 * above it, or @limit if none reaches into the space.
 */
static inline shim_u64 shim_hole_stop(const struct shim_constraints *c, int n,
				       shim_u64 from, shim_u64 limit)
{
	int i;

	for (i = 0; i < n; i++) {
		const struct shim_range *h = shim_hole(c, i);

		if (h->start > from && h->start <= limit && h->start - 1 < limit)
			limit = h->start - 1;
	}
	return limit;
}

/* The widest stretch of [base, limit] that no reserved range is in the way of.
 * A foreign range that an ancestor window may hold still counts as in the way:
 * a BAR can never go there, and this is only ever used to explain a failed
 * pack, where knowing what is truly forbidden is what matters.
 * Returns 0 when nothing is free.
 */
static inline shim_u64 shim_largest_gap(const struct shim_constraints *c,
					shim_u64 base, shim_u64 limit,
					struct shim_range *gap)
{
	int n, i, guard;
	shim_u64 best = 0;

	if (!c || !gap || limit < base)
		return 0;
	n = c->nforeign + c->noutside;
	if (n > 2 * SHIM_MAX_RANGES)
		return 0;
	gap->start = 0;
	gap->end = 0;

	/* a free block always begins at the bottom of the aperture or just
	 * above one of the reserved ranges, so those are the only candidates
	 */
	for (i = -1; i < n; i++) {
		shim_u64 from, to;

		if (i < 0) {
			from = base;
		} else {
			const struct shim_range *h = shim_hole(c, i);

			if (h->end < base || h->end == ~0ULL)
				continue;
			from = shim_align_up(h->end + 1, SHIM_WIN_GRAN);
			if (from < base)
				from = base;
		}
		if (from > limit)
			continue;

		for (guard = 0; guard <= n; guard++) {
			if (!shim_hole_covers(c, n, from, &to))
				break;
			from = to;
			if (!from || from > limit)
				break;
		}
		if (!from || from > limit)
			continue;

		to = shim_hole_stop(c, n, from, limit);
		if (from <= to && to - from + 1 > best) {
			best = to - from + 1;
			gap->start = from;
			gap->end = to;
		}
	}
	return best;
}

/* Index of bar1_size in the supported-size ladder, -1 if not on it. */
static inline int shim_size_index(const struct shim_dev_req *d)
{
	int i;

	for (i = 0; i < d->nsizes; i++) {
		if (d->sizes[i] == d->bar1_size)
			return i;
	}
	return -1;
}

/*
 * The last ladder entry this card may be shrunk to: the smallest supported size
 * that is still at least its floor. bar1_min = 0 means "as small as it goes".
 * A BAR1 smaller than its own BAR3 is not a shape a BAR pair can have, so BAR3
 * is the floor when nothing higher was asked for.
 */
static inline int shim_floor_index(const struct shim_dev_req *d)
{
	shim_u64 min = d->bar1_min;
	int i, at = d->nsizes - 1;

	if (!min || min < d->bar3_size)
		min = d->bar3_size;
	for (i = 0; i < d->nsizes; i++) {
		if (d->sizes[i] >= min)
			at = i;
	}
	return at;
}

/* Does @a rank below @b, i.e. should @a give way first? */
static inline int shim_prio_lower(const struct shim_dev_req *a,
				  const struct shim_dev_req *b)
{
	if (a->sizes[0] != b->sizes[0])
		return a->sizes[0] < b->sizes[0];
	return a->id > b->id;	/* equal capability: the later card gives way */
}

/*
 * Step one card down: the lowest-priority one that is still above its floor and
 * has a smaller supported size to take. Priority is the size the card can reach
 * at best (sizes[0]) - the card that can be biggest is the one worth keeping
 * big - so the aperture is filled from the top down and the weakest BAR is the
 * one that pays for a tight window. A card pinned by its floor is skipped, and 0
 * means every card already sits on its floor: this is as large as the cards can
 * be, and as small as they may be.
 */
static inline int shim_shrink_next(struct shim_dev_req *devs, int ndevs)
{
	int i, at, pick = -1;

	for (i = 0; i < ndevs; i++) {
		at = shim_size_index(&devs[i]);
		if (at < 0 || at >= shim_floor_index(&devs[i]))
			continue;
		if (pick < 0 || shim_prio_lower(&devs[i], &devs[pick]))
			pick = i;
	}
	if (pick < 0)
		return 0;

	at = shim_size_index(&devs[pick]);
	devs[pick].bar1_size = devs[pick].sizes[at + 1];
	return 1;
}

/*
 * Whether a card is in a state worth writing to, judged from what the caller read
 * out of its config space. A commit walks the cards one after another, so a card
 * that has stopped answering is not one failure among many: the cards before it
 * have been resized already, and the box is left with two BARs on the plan's
 * addresses and one card still on the BIOS's, decoding through windows written for
 * a plan it is not part of. That is worse than no layout, and it is what a
 * hand-issued function level reset produced on a live box - the ReBAR control word
 * read back all ones, the resize under it returned -EIO, and two of three cards
 * were already written. So ask every card first, and write nothing unless every
 * one of them answers.
 *
 * @vendor is the vendor id as it read, not as dev->vendor says it should be;
 * @rebar_cap is the ReBAR capability's offset, 0 when it is not there at all;
 * @rebar_caps is that capability register read through the offset. A size the card
 * no longer offers counts as not answering too: a card that came back from a reset
 * has dropped its ReBAR settings, and resizing it against what the plan says would
 * pin a BAR the card does not have.
 */
#define SHIM_CARD_GONE		1	/* config reads do not come back at all */
#define SHIM_CARD_NO_REBAR	2	/* nothing here to tell the card anything */
#define SHIM_CARD_NO_SIZE	3	/* the plan wants a size it does not offer */

static inline int shim_card_answered(unsigned vendor, int rebar_cap,
				     unsigned rebar_caps, unsigned sizes,
				     int size_idx)
{
	if (vendor == 0xffffu || vendor == 0)
		return SHIM_CARD_GONE;
	if (!rebar_cap || rebar_caps == 0xffffffffu)
		return SHIM_CARD_NO_REBAR;
	if (size_idx < 0 || size_idx >= 32)
		return SHIM_CARD_NO_SIZE;
	if (!sizes || !(sizes & (1u << size_idx)))
		return SHIM_CARD_NO_SIZE;
	return SHIM_OK;
}

/*
 * Pack as much BAR1 as the aperture allows. The candidate space is split on the
 * ranges the top window may never cover: the `outside` ones, and the `foreign`
 * ones that belong to a subtree none of our windows decodes - another root
 * port's aperture, typically. Without that split every BAR would be placed in
 * one pass through the aperture, straddling such a range and failing validation
 * even though the space either side of it is free.
 *
 * The size vector is walked in order of preference - start with every card at
 * the size it was asked for, then give way from the lowest-priority card upward
 * (see shim_shrink_next) - and at each step every candidate block is tried,
 * lowest first. So the first plan that comes back is the one that gave up the
 * least, not merely the one that fits the bottom of the aperture: a box that
 * would have shrunk two cards to use a low block still gets its full sizes from
 * a higher block.
 *
 * May lower devs[].bar1_size, and does on success: pass a scratch copy if you
 * need the original request afterwards.
 */
static inline int shim_pack_fit(const struct shim_bus_req *buses, int nbuses,
				struct shim_dev_req *devs, int ndevs,
				const struct shim_constraints *c,
				shim_u64 base, shim_u64 limit, int allow_shrink,
				struct shim_plan *out, int *shrinks)
{
	struct shim_range holes[SHIM_MAX_RANGES];
	struct shim_range blocks[SHIM_MAX_RANGES + 1];
	shim_u64 want[SHIM_MAX_DEVS];
	shim_u64 cur;
	int i, b, s, nholes = 0, nblocks = 0, steps, ret, tail;

	if (!shim_valid_tree(buses, nbuses) ||
	    !shim_valid_devs(devs, ndevs, nbuses) ||
	    !shim_valid_constraints(c, nbuses) || !out)
		return SHIM_EINVAL;

	for (i = 0; i < ndevs; i++) {
		if (devs[i].nsizes < 1 || shim_size_index(&devs[i]) < 0)
			return SHIM_EINVAL;
		want[i] = devs[i].bar1_size;
	}

	for (i = 0; i < c->noutside && nholes < SHIM_MAX_RANGES; i++)
		holes[nholes++] = c->outside[i];
	/* A range no window of ours may hold: the BARs cannot sit on it and no
	 * window may reach over it, so it splits the space we can use. The
	 * others only push the BARs along, which shim_pack() handles; running
	 * out of room here loses a candidate block, never an invalid address.
	 */
	for (i = 0; i < c->nforeign && nholes < SHIM_MAX_RANGES; i++) {
		if (c->foreign[i].bus >= 0)
			continue;
		holes[nholes++] = c->foreign[i].range;
	}
	for (i = 1; i < nholes; i++) {	/* insertion sort by start */
		struct shim_range key = holes[i];

		for (s = i - 1; s >= 0 && holes[s].start > key.start; s--)
			holes[s + 1] = holes[s];
		holes[s + 1] = key;
	}

	cur = base;
	tail = 1;
	for (i = 0; i < nholes && cur <= limit; i++) {
		if (holes[i].end < cur || holes[i].start > limit)
			continue;
		if (holes[i].start > cur) {
			if (nblocks >= SHIM_MAX_RANGES + 1)
				return SHIM_EINVAL;
			blocks[nblocks].start = cur;
			blocks[nblocks].end = holes[i].start - 1;
			nblocks++;
		}
		if (holes[i].end >= limit) {
			tail = 0;	/* the rest of the space is not ours */
			break;
		}
		cur = holes[i].end + 1;
		if (cur <= holes[i].end)	/* wrapped */
			return SHIM_ENOSPC;
	}
	if (tail && cur <= limit) {
		if (nblocks >= SHIM_MAX_RANGES + 1)
			return SHIM_EINVAL;
		blocks[nblocks].start = cur;
		blocks[nblocks].end = limit;
		nblocks++;
	}
	if (!nblocks)
		return SHIM_ENOSPC;

	for (steps = 0; steps <= SHIM_MAX_STEPS; steps++) {
		shim_u64 need = 0;

		for (i = 0; i < ndevs; i++)
			need += devs[i].bar1_size + devs[i].bar3_size;

		for (b = 0; b < nblocks; b++) {
			/* The BARs are disjoint: a block too small to hold them
			 * all cannot hold a plan, however the alignment works out.
			 */
			if (blocks[b].end - blocks[b].start + 1 < need)
				continue;
			ret = shim_pack(buses, nbuses, devs, ndevs, c,
					blocks[b].start, blocks[b].end, out);
			if (ret == SHIM_OK) {
				out->block = b;
				out->shrinks = steps;
				if (shrinks)
					*shrinks = steps;
				return SHIM_OK;
			}
			if (ret != SHIM_ENOSPC)
				return ret;	/* a bug, not a lack of room */
		}
		if (!allow_shrink || !shim_shrink_next(devs, ndevs))
			break;
	}

	for (i = 0; i < ndevs; i++)
		devs[i].bar1_size = want[i];
	if (shrinks)
		*shrinks = 0;
	return SHIM_ENOSPC;
}

#endif /* CMP_REBAR_SHIM_PLAN_H */
