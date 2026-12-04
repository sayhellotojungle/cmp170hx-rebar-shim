// SPDX-License-Identifier: GPL-2.0
/*
 * Off-box unit tests for shim_plan.h. `make test` builds and runs them with
 * the host compiler: no kernel headers, no hardware. This is where the address
 * arithmetic that the module cannot exercise without a box to hang gets
 * checked, including the two trees this project has really been validated on.
 */
#include <stdio.h>
#include <string.h>

#include "../shim_plan.h"

#define ARRAY_SIZE(a)	(int)(sizeof(a) / sizeof((a)[0]))
#define GiB		(1ULL << 30)
#define MiB		(1ULL << 20)

static int failures;
static int checks;

#define CHECK(cond, fmt, ...)						\
	do {								\
		checks++;						\
		if (!(cond)) {						\
			failures++;					\
			printf("  FAIL %s:%d " fmt "\n", __FILE__, __LINE__, ## __VA_ARGS__); \
		}							\
	} while (0)

static void req(struct shim_dev_req *d, int id, int bus, shim_u64 bar1,
		shim_u64 bar3, const shim_u64 *sizes, int nsizes)
{
	int i;

	memset(d, 0, sizeof(*d));
	d->id = id;
	d->bus = bus;
	d->bar1_size = bar1;
	d->bar3_size = bar3;
	for (i = 0; i < nsizes && i < SHIM_MAX_SIZES; i++)
		d->sizes[i] = sizes[i];
	d->nsizes = nsizes < SHIM_MAX_SIZES ? nsizes : SHIM_MAX_SIZES;
}

/* How many BAR3s ended up in the alignment gap their BAR1 leaves anyway. */
static int count_in_gap(const struct shim_plan *p)
{
	int i, n = 0;

	for (i = 0; i < p->ndevs; i++) {
		if (p->devs[i].bar3_size &&
		    p->devs[i].bar3_start + p->devs[i].bar3_size == p->devs[i].bar1_start)
			n++;
	}
	return n;
}

/* What the naive layout costs: BAR1 then BAR3 end to end, each start aligned
 * to its own size. That is the behaviour this packer exists to beat, so every
 * test compares against it.
 */
static shim_u64 naive_span(const struct shim_plan *p)
{
	int i;
	shim_u64 total = 0;

	for (i = 0; i < p->ndevs; i++) {
		shim_u64 b1 = p->devs[i].bar1_size;
		shim_u64 b3 = p->devs[i].bar3_size;

		total += shim_align_up(b1 + b3, b1);
	}
	return total;
}

/* How much of the window we asked for is actually a BAR. @dense is only
 * asserted when nothing outside the BARs forces the window wider; tests that
 * pin a foreign range pass 0 because the window has to reach over it.
 */
static void expect_valid(const char *what, int rc, const struct shim_bus_req *buses,
			 int nbuses, const struct shim_dev_req *devs, int ndevs,
			 const struct shim_constraints *c, const struct shim_plan *p,
			 int dense)
{
	int i, rc2;

	CHECK(rc == SHIM_OK, "%s: pack returned %d", what, rc);
	if (rc != SHIM_OK)
		return;

	rc2 = shim_plan_validate(buses, nbuses, devs, ndevs, c, p);
	CHECK(rc2 == SHIM_OK, "%s: plan rejected by shim_plan_validate (%d)", what, rc2);
	CHECK(p->bytes <= p->span, "%s: more BARs (%llu MiB) than span (%llu MiB)",
	      what, p->bytes / MiB, p->span / MiB);
	/* Never pay for an alignment step the packer could have reused. */
	if (dense)
		CHECK(p->span <= naive_span(p),
		      "%s: span %llu GiB is worse than end to end (%llu GiB)",
		      what, p->span / GiB, naive_span(p) / GiB);

	for (i = 0; i < p->ndevs; i++) {
		const struct shim_dev_req *r;

		/* The whole point: BAR3 is adjacent to its BAR1, so the pair
		 * costs one alignment step instead of two. Below is best (it
		 * reuses a gap BAR1 leaves anyway), above is acceptable when
		 * the BAR1 boundary happens to be tight already.
		 */
		CHECK(p->devs[i].bar3_start + p->devs[i].bar3_size ==
		      p->devs[i].bar1_start ||
		      p->devs[i].bar3_start ==
		      p->devs[i].bar1_start + p->devs[i].bar1_size,
		      "%s: dev %d BAR3 %#llx not adjacent to BAR1 %#llx", what,
		      p->devs[i].id, p->devs[i].bar3_start, p->devs[i].bar1_start);
		r = shim_find_req(devs, ndevs, p->devs[i].id);
		CHECK(r != NULL, "%s: dev %d missing from the request", what,
		      p->devs[i].id);
		if (r)
			CHECK(r->bar1_size == p->devs[i].bar1_size,
			      "%s: dev %d plan size %#llx != requested %#llx", what,
			      p->devs[i].id, p->devs[i].bar1_size, r->bar1_size);
	}
}

static void dump_plan(const char *title, const struct shim_plan *p)
{
	int i;
	shim_u64 naive = naive_span(p);

	printf("  %s: top %#llx-%#llx\n", title, p->start, p->end);
	printf("      span %llu GiB + %llu MiB where BAR1-then-BAR3 needs %llu GiB;"
	       " %llu MiB of that span is BARs (%u%% efficient)\n",
	       p->span / GiB, (p->span % GiB) / MiB, naive / GiB,
	       p->bytes / MiB,
	       p->span ? (unsigned int)((p->bytes * 100) / p->span) : 0);
	printf("      %d/%d BAR3s reused an alignment gap, %d shrinks, block %d\n",
	       count_in_gap(p), p->ndevs, p->shrinks, p->block);
	for (i = 0; i < p->nbuses; i++) {
		if (!p->wins[i].used)
			continue;
		printf("      win id=%-3d parent=%-3d %#llx-%#llx\n",
		       p->wins[i].id, p->wins[i].parent,
		       p->wins[i].range.start, p->wins[i].range.end);
	}
	for (i = 0; i < p->ndevs; i++)
		printf("      dev %-5d BAR1 %#llx+%#llx  BAR3 %#llx+%#llx\n",
		       p->devs[i].id, p->devs[i].bar1_start, p->devs[i].bar1_size,
		       p->devs[i].bar3_start, p->devs[i].bar3_size);
}

/* The switch tree both validated boxes use: root port -> upstream -> two
 * downstream ports, one of which carries a further downstream port.
 */
static const struct shim_bus_req sw_tree[] = {
	{ 1, -1 }, { 2, 0 }, { 3, 1 }, { 4, 2 }, { 5, 3 }, { 6, 3 },
	{ 7, 1 }, { 8, 6 }, { 9, 7 },
};

/*
 * The 2026-12 production box: 2x A100 (128 GiB BAR1) + 1x CMP 170HX (64 GiB)
 * under one PEX88096 upstream port, host bridge window up to 0x7fffffffff.
 * The hand-written table this replaces needed 0xfc0000000..0x7fffffffff,
 * i.e. 449 GiB.
 */
static void test_mixed_tree(void)
{
	struct shim_dev_req devs[3];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 big[] = { 128 * GiB, 64 * GiB, 32 * GiB };
	shim_u64 sml[] = { 64 * GiB, 32 * GiB };
	int nbuses = ARRAY_SIZE(sw_tree);
	int shrinks = -1, ret;

	printf("mixed tree: 2x128G A100 + 1x64G CMP, aperture 63G..512G\n");

	req(&devs[0], 0x0500, 4, big[0], 32 * MiB, big, 3);
	req(&devs[1], 0x0600, 5, big[0], 32 * MiB, big, 3);
	req(&devs[2], 0x0900, 8, sml[0], 32 * MiB, sml, 2);

	memset(&c, 0, sizeof(c));
	ret = shim_pack_fit(sw_tree, nbuses, devs, 3, &c, 63 * GiB,
			   0x7fffffffffULL, 1, &p, &shrinks);
	expect_valid("mixed tree", ret, sw_tree, nbuses, devs, 3, &c, &p, 1);
	if (ret != SHIM_OK)
		return;
	dump_plan("mixed", &p);

	/* End to end, BAR1 then BAR3, these three cards need 512 GiB: two
	 * 128 GiB alignment steps plus a 128 GiB jump for the third card.
	 */
	CHECK(p.end == 0x7fffffffffULL, "expected the plan to run to 0x7fffffffff, got %#llx",
	      p.end);
	CHECK(p.span < 449 * GiB, "span %llu GiB is no better than the hand-written table",
	      p.span / GiB);
	CHECK(p.span < 385 * GiB, "span %llu GiB is looser than the 384 GiB this packs to",
	      p.span / GiB);
	CHECK(count_in_gap(&p) >= 2, "expected 2 BAR3s to reuse an alignment gap, got %d",
	      count_in_gap(&p));
	/* The product goal, as a regression: a quarter less aperture than the
	 * naive layout, so a consumer host bridge keeps enough for a fourth
	 * card.
	 */
	CHECK(p.span <= naive_span(&p) - naive_span(&p) / 4,
	      "span %llu GiB saves less than a quarter of the naive %llu GiB",
	      p.span / GiB, naive_span(&p) / GiB);
	CHECK(shrinks == 0, "nothing should need shrinking here, got %d", shrinks);
}

/*
 * Exactly what the 2026-12 production box hands the packer, taken from the
 * module's own probe log: one AMD root port, a PEX88096 upstream port, the two
 * A100s on separate switch ports, the CMP behind another two hops, and the
 * 12-step / 11-step ReBAR ladders the cards advertise (64 GiB .. 64 MiB). The
 * host bridge window starts at 0xe20000000, so nothing here is aligned to a
 * power of two, and the aperture ends at 0x7fffffffff.
 */
static void test_prod_box(void)
{
	static const struct shim_bus_req buses[] = {
		{ 0x00, -1 },		/* host bridge */
		{ 0x01, 0 },		/* AMD root port   00:01.1 */
		{ 0x02, 1 },		/* PEX upstream    01:00.0 */
		{ 0x04, 2 },		/* switch port     02:01.0 */
		{ 0x05, 3 },		/* switch port     04:00.0, A100 #1 */
		{ 0x06, 2 },		/* switch port     02:02.0, A100 #2 */
		{ 0x07, 2 },		/* switch port     02:04.0 */
		{ 0x08, 6 },		/* downstream      07:00.0 */
		{ 0x09, 7 },		/* downstream      08:00.0, CMP */
	};
	struct shim_dev_req devs[3];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 lad[12];
	int nbuses = ARRAY_SIZE(buses);
	int shrinks = -1, ret, i;

	printf("production box: real bus numbers, real ladders, aperture 56.5G..512G\n");

	/* 128 GiB down to 64 MiB, the ladder both cards report */
	for (i = 0; i < 12; i++)
		lad[i] = 128 * GiB >> i;

	req(&devs[0], 0x0500, 4, 128 * GiB, 32 * MiB, lad, 12);
	req(&devs[1], 0x0600, 5, 128 * GiB, 32 * MiB, lad, 12);
	req(&devs[2], 0x0900, 8, 64 * GiB, 32 * MiB, lad + 1, 11);

	memset(&c, 0, sizeof(c));
	ret = shim_pack_fit(buses, nbuses, devs, 3, &c, 0xe20000000ULL,
			    0x7fffffffffULL, 1, &p, &shrinks);
	expect_valid("production box", ret, buses, nbuses, devs, 3, &c, &p, 1);
	if (ret != SHIM_OK) {
		printf("      pack returned %d\n", ret);
		return;
	}
	dump_plan("box", &p);

	CHECK(shrinks == 0, "the box should not need shrinking, got %d steps", shrinks);
	CHECK(p.end == 0x7fffffffffULL, "expected to reach the top of the aperture, got %#llx",
	      p.end);
	/* The layout the box boots with today, as the bar to beat. */
	CHECK(p.span < 449 * GiB, "span %llu GiB is no better than the hand-written table",
	      p.span / GiB);
}

/* The 3x CMP 170HX tree from the README, where 384 GiB was hard-coded. */
static void test_three_cmp(void)
{
	struct shim_dev_req devs[3];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sml[] = { 64 * GiB, 32 * GiB };
	int nbuses = ARRAY_SIZE(sw_tree);
	int shrinks = -1, ret;

	printf("3x CMP: the same tree at 3x64G BAR1 from the root window start\n");

	req(&devs[0], 0x0500, 4, 64 * GiB, 32 * MiB, sml, 2);
	req(&devs[1], 0x0600, 5, 64 * GiB, 32 * MiB, sml, 2);
	req(&devs[2], 0x0900, 8, 64 * GiB, 32 * MiB, sml, 2);
	memset(&c, 0, sizeof(c));

	ret = shim_pack_fit(sw_tree, nbuses, devs, 3, &c, 63 * GiB, 447 * GiB,
			   1, &p, &shrinks);
	expect_valid("3x CMP", ret, sw_tree, nbuses, devs, 3, &c, &p, 1);
	if (ret != SHIM_OK)
		return;
	dump_plan("3x cmp", &p);

	/* 3 x (64 GiB + 32 MiB) of real demand; the fixed layout asked for
	 * 384 GiB of window, which is what the 3 GB consumer APUs cannot give.
	 */
	CHECK(p.span < 384 * GiB, "span %llu GiB is no better than the fixed 384 GiB",
	      p.span / GiB);
	CHECK(p.span <= 257 * GiB, "span %llu GiB is looser than it needs to be",
	      p.span / GiB);
	CHECK(shrinks == 0, "unexpected shrink %d", shrinks);
}

/* Four 128 GiB requests in a 300 GiB aperture has to come down to 64 GiB. */
static void test_auto_shrink(void)
{
	struct shim_bus_req buses[] = {
		{ 1, -1 }, { 2, 0 }, { 3, 1 }, { 4, 2 }, { 5, 2 }, { 6, 1 },
		{ 7, 5 }, { 8, 5 },
	};
	struct shim_dev_req devs[4];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sizes[] = { 128 * GiB, 64 * GiB, 32 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int i, shrinks = -1, ret;

	printf("auto shrink: 4x128G wanted between 64G and 340G\n");

	for (i = 0; i < 4; i++)
		req(&devs[i], 0x1000 + i, i < 2 ? 3 + i : 6 + (i - 2), sizes[0],
		    32 * MiB, sizes, 3);

	memset(&c, 0, sizeof(c));
	ret = shim_pack_fit(buses, nbuses, devs, 4, &c, 64 * GiB, 340 * GiB, 1,
			    &p, &shrinks);
	expect_valid("auto shrink", ret, buses, nbuses, devs, 4, &c, &p, 1);
	if (ret != SHIM_OK)
		return;
	dump_plan("shrink", &p);

	CHECK(shrinks > 0, "expected at least one shrink, got %d", shrinks);
	for (i = 0; i < 4; i++)
		CHECK(devs[i].bar1_size <= 64 * GiB,
		      "dev %#x still asks for %#llx after the fit", devs[i].id,
		      devs[i].bar1_size);
}

/* Without fit=auto the same request must fail rather than shrink silently. */
static void test_no_shrink_fails(void)
{
	struct shim_bus_req buses[] = {
		{ 1, -1 }, { 2, 0 }, { 3, 1 }, { 4, 2 }, { 5, 2 }, { 6, 1 },
		{ 7, 5 }, { 8, 5 },
	};
	struct shim_dev_req devs[4];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sizes[] = { 128 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int i, ret;

	printf("fit=fixed: the same request reports ENOSPC\n");

	for (i = 0; i < 4; i++)
		req(&devs[i], 0x1000 + i, i < 2 ? 3 + i : 6 + (i - 2), sizes[0],
		    32 * MiB, sizes, 1);

	memset(&c, 0, sizeof(c));
	ret = shim_pack_fit(buses, nbuses, devs, 4, &c, 64 * GiB, 340 * GiB, 0,
			    &p, NULL);
	CHECK(ret == SHIM_ENOSPC, "expected ENOSPC, got %d", ret);
}

/* A range the top window may not cover (iGPU aperture, another root port)
 * splits the search into blocks; the low block should still win.
 */
static void test_fragmented_aperture(void)
{
	struct shim_bus_req buses[] = { { 1, -1 }, { 2, 0 }, { 3, 1 }, { 4, 2 } };
	struct shim_dev_req devs[2];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sizes[] = { 128 * GiB, 64 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int shrinks = -1, ret;

	printf("fragmented aperture: a hole at 320G..400G keeps us in the low block\n");

	req(&devs[0], 0x0100, 2, sizes[0], 32 * MiB, sizes, 2);
	req(&devs[1], 0x0200, 3, sizes[1], 32 * MiB, sizes, 2);

	memset(&c, 0, sizeof(c));
	c.outside[0].start = 320 * GiB;
	c.outside[0].end = 400 * GiB - 1;
	c.noutside = 1;

	ret = shim_pack_fit(buses, nbuses, devs, 2, &c, 64 * GiB, 512 * GiB - 1,
			    1, &p, &shrinks);
	expect_valid("fragmented", ret, buses, nbuses, devs, 2, &c, &p, 1);
	if (ret != SHIM_OK)
		return;
	dump_plan("frag", &p);

	CHECK(p.end < 320 * GiB, "plan %#llx-%#llx ran into the hole", p.start, p.end);
	CHECK(p.block == 0, "expected the low block, got %d", p.block);
}

/* A prefetchable BAR of a device we do not move, on a bus whose window we do
 * program: our window has to keep covering it and our BARs have to stay out of
 * it. 32-bit BARs are not modelled here - they live in the other window of the
 * same bridge, which this shim never touches.
 */
static void test_shared_bus(void)
{
	struct shim_bus_req buses[] = { { 1, -1 }, { 2, 0 }, { 3, 1 } };
	struct shim_dev_req devs[1];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sizes[] = { 128 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int shrinks = -1, ret;

	printf("shared bus: an NVMe prefetchable BAR shares the GPU's bus\n");

	/* Only one size on the ladder, so the plan has to step over the NVMe
	 * rather than shrink around it.
	 */
	req(&devs[0], 0x0100, 2, 128 * GiB, 32 * MiB, sizes, 1);
	memset(&c, 0, sizeof(c));
	c.hold[0].bus = 2;
	c.hold[0].range.start = 192 * GiB;
	c.hold[0].range.end = 192 * GiB + 8 * MiB - 1;
	c.nhold = 1;

	ret = shim_pack_fit(buses, nbuses, devs, 1, &c, 63 * GiB, 447 * GiB, 1,
			    &p, &shrinks);
	expect_valid("shared bus", ret, buses, nbuses, devs, 1, &c, &p, 0);
	if (ret != SHIM_OK)
		return;
	dump_plan("shared", &p);

	CHECK(p.wins[2].range.start <= 192 * GiB &&
	      p.wins[2].range.end >= 192 * GiB + 8 * MiB - 1,
	      "the leaf window %#llx-%#llx dropped the NVMe BAR",
	      p.wins[2].range.start, p.wins[2].range.end);
	CHECK(p.devs[0].bar1_start >= 192 * GiB + 8 * MiB ||
	      p.devs[0].bar1_start + p.devs[0].bar1_size <= 192 * GiB,
	      "BAR1 %#llx sits on the range we were told to hold",
	      p.devs[0].bar1_start);
}

/* A sibling bridge window we cannot move: our BARs stay out of it and the top
 * window still has to reach over it.
 */
static void test_sibling_window(void)
{
	struct shim_bus_req buses[] = { { 1, -1 }, { 2, 0 }, { 3, 1 }, { 4, 1 } };
	struct shim_dev_req devs[2];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sizes[] = { 128 * GiB, 64 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int shrinks = -1, ret;

	printf("sibling port: a window we do not reprogram sits in the middle\n");

	req(&devs[0], 0x0100, 2, sizes[0], 32 * MiB, sizes, 2);
	req(&devs[1], 0x0101, 2, sizes[1], 32 * MiB, sizes, 2);
	memset(&c, 0, sizeof(c));
	c.foreign[0].range.start = 256 * GiB;
	c.foreign[0].range.end = 320 * GiB - 1;
	c.foreign[0].bus = 0;		/* only the top window may contain it */
	c.foreign[0].must_cover = 1;
	c.nforeign = 1;

	ret = shim_pack_fit(buses, nbuses, devs, 2, &c, 63 * GiB, 512 * GiB - 1,
			    1, &p, &shrinks);
	expect_valid("sibling window", ret, buses, nbuses, devs, 2, &c, &p, 0);
	if (ret != SHIM_OK)
		return;
	dump_plan("sibling", &p);

	CHECK(p.start <= 256 * GiB && p.end >= 320 * GiB - 1,
	      "the top window %#llx-%#llx does not reach over the sibling",
	      p.start, p.end);
}

/* Two GPUs on one downstream port: one window, both BARs, one alignment step. */
static void test_two_on_one_port(void)
{
	struct shim_bus_req buses[] = { { 1, -1 }, { 2, 0 }, { 3, 1 } };
	struct shim_dev_req devs[2];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sizes[] = { 64 * GiB, 32 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int shrinks = -1, ret;

	printf("two GPUs behind one downstream port share one window\n");

	req(&devs[0], 0x0100, 2, sizes[0], 32 * MiB, sizes, 2);
	req(&devs[1], 0x0101, 2, sizes[0], 32 * MiB, sizes, 2);
	memset(&c, 0, sizeof(c));

	ret = shim_pack_fit(buses, nbuses, devs, 2, &c, 56 * GiB, 320 * GiB, 1,
			    &p, &shrinks);
	expect_valid("two on one port", ret, buses, nbuses, devs, 2, &c, &p, 1);
	if (ret != SHIM_OK)
		return;
	dump_plan("two/one", &p);

	CHECK(p.span <= 130 * GiB, "span %llu GiB for 2x64G BAR1 is too loose",
	      p.span / GiB);
}

/* Cases with no answer must be reported, not packed into something invalid. */
/*
 * "Fill from the top": when the aperture disagrees, the card that can be
 * biggest is the one worth keeping big. Same topology as test_auto_shrink but
 * four different capabilities, so the descent has somewhere to go.
 */
static void test_priority_order(void)
{
	struct shim_bus_req buses[] = { { 1, -1 }, { 2, 0 }, { 3, 0 }, { 4, 0 },
					{ 5, 0 } };
	struct shim_dev_req devs[4];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 big[] = { 128 * GiB, 64 * GiB, 32 * GiB };
	shim_u64 mid[] = { 64 * GiB, 32 * GiB, 16 * GiB };
	shim_u64 sml[] = { 32 * GiB, 16 * GiB, 8 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int shrinks = -1, ret;

	printf("priority: the weakest BAR gives way, the strongest is kept\n");

	req(&devs[0], 0x1000, 1, big[0], 32 * MiB, big, 3);
	req(&devs[1], 0x1001, 2, big[0], 32 * MiB, big, 3);
	req(&devs[2], 0x1002, 3, mid[0], 32 * MiB, mid, 3);
	req(&devs[3], 0x1003, 4, sml[0], 32 * MiB, sml, 3);

	memset(&c, 0, sizeof(c));
	ret = shim_pack_fit(buses, nbuses, devs, 4, &c, 0, 448 * GiB, 1, &p,
			    &shrinks);
	expect_valid("priority", ret, buses, nbuses, devs, 4, &c, &p, 1);
	if (ret != SHIM_OK)
		return;
	dump_plan("priority", &p);

	CHECK(shrinks > 0, "expected the aperture to force a shrink, got %d",
	      shrinks);
	/* The two cards that can reach 128 GiB keep it: nothing smaller than
	 * them was available to sacrifice.
	 */
	CHECK(devs[0].bar1_size == 128 * GiB,
	      "largest card got %#llx, should keep 128 GiB", devs[0].bar1_size);
	CHECK(devs[1].bar1_size == 128 * GiB,
	      "second largest got %#llx, should keep 128 GiB", devs[1].bar1_size);
	/* The card with the weakest capability pays, and it pays to its bottom. */
	CHECK(devs[3].bar1_size == 8 * GiB,
	      "weakest card got %#llx, expected its ladder bottom 8 GiB",
	      devs[3].bar1_size);
	/* Capabilities ordered, sizes ordered with them. */
	CHECK(devs[2].bar1_size <= devs[1].bar1_size &&
	      devs[3].bar1_size <= devs[2].bar1_size,
	      "a weaker card ended up bigger: %#llx %#llx %#llx %#llx",
	      devs[0].bar1_size, devs[1].bar1_size, devs[2].bar1_size,
	      devs[3].bar1_size);
}

/* Two cards that can only both reach 128 GiB in the high block: the old
 * first-block-that-fits search degraded them to fit the low one.
 */
static void test_best_across_blocks(void)
{
	struct shim_bus_req buses[] = { { 1, -1 }, { 2, 0 }, { 3, 0 } };
	struct shim_dev_req devs[2];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sizes[] = { 128 * GiB, 64 * GiB, 32 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int shrinks = -1, ret;

	printf("blocks: the block that keeps the full sizes wins, not the low one\n");

	req(&devs[0], 0x1200, 1, sizes[0], 32 * MiB, sizes, 3);
	req(&devs[1], 0x1201, 2, sizes[0], 32 * MiB, sizes, 3);

	memset(&c, 0, sizeof(c));
	/* 0..192G can only ever hold a degraded pair; 256G..768G holds both
	 * cards at the size they asked for.
	 */
	c.outside[0].start = 192 * GiB;
	c.outside[0].end = 256 * GiB - 1;
	c.noutside = 1;

	ret = shim_pack_fit(buses, nbuses, devs, 2, &c, 0, 768 * GiB, 1, &p,
			    &shrinks);
	expect_valid("blocks", ret, buses, nbuses, devs, 2, &c, &p, 0);
	if (ret != SHIM_OK)
		return;
	dump_plan("blocks", &p);

	CHECK(shrinks == 0, "full sizes were possible, yet %d shrink(s) happened",
	      shrinks);
	CHECK(devs[0].bar1_size == 128 * GiB && devs[1].bar1_size == 128 * GiB,
	      "BARs came back at %#llx/%#llx", devs[0].bar1_size,
	      devs[1].bar1_size);
	CHECK(p.block == 1, "expected the high block, got %d", p.block);
	CHECK(p.start >= 256 * GiB, "plan starts at %#llx, below the reserved hole",
	      p.start);
}

/* A card that cannot work below its own largest size sits on a floor: the
 * other cards shrink around it, and when even that is impossible the answer is
 * no plan at all rather than a layout its driver cannot initialise.
 */
static void test_floor_pins(void)
{
	struct shim_bus_req buses[] = { { 1, -1 }, { 2, 0 }, { 3, 0 } };
	struct shim_dev_req devs[2];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 peer_sizes[] = { 128 * GiB, 64 * GiB, 32 * GiB, 16 * GiB };
	shim_u64 cmp_sizes[] = { 64 * GiB, 32 * GiB, 16 * GiB, 8 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int shrinks, ret;

	printf("floor: a pinned card makes the other one give way\n");

	/* The A100 may shrink; the CMP 170HX may not: 64 GiB is its whole
	 * framebuffer, and half of it is a card that fails to initialise.
	 */
	req(&devs[0], 0x1100, 1, peer_sizes[0], 32 * MiB, peer_sizes, 4);
	req(&devs[1], 0x1101, 2, cmp_sizes[0], 32 * MiB, cmp_sizes, 4);
	devs[1].bar1_min = cmp_sizes[0];

	memset(&c, 0, sizeof(c));
	shrinks = -1;
	ret = shim_pack_fit(buses, nbuses, devs, 2, &c, 0, 200 * GiB, 1, &p,
			    &shrinks);
	expect_valid("floor", ret, buses, nbuses, devs, 2, &c, &p, 1);
	if (ret != SHIM_OK)
		return;
	dump_plan("floor", &p);

	CHECK(shrinks > 0, "expected the peer to be shrunk, got %d steps", shrinks);
	CHECK(devs[1].bar1_size == 64 * GiB,
	      "the pinned card was shrunk to %#llx", devs[1].bar1_size);
	CHECK(devs[0].bar1_size < 128 * GiB,
	      "the unpinned card kept %#llx while the pinned one was held",
	      devs[0].bar1_size);

	/* Both on a floor the aperture cannot satisfy: no plan, and the request
	 * comes back as it was given, so the caller can log the real sizes.
	 */
	devs[0].bar1_size = peer_sizes[0];
	devs[1].bar1_size = cmp_sizes[0];
	devs[0].bar1_min = peer_sizes[0];
	shrinks = -1;
	ret = shim_pack_fit(buses, nbuses, devs, 2, &c, 0, 200 * GiB, 1, &p,
			    &shrinks);
	CHECK(ret == SHIM_ENOSPC, "two pinned cards should not fit, got %d", ret);
	CHECK(shrinks == 0, "a failed fit reported %d shrinks", shrinks);
	CHECK(devs[0].bar1_size == peer_sizes[0] &&
	      devs[1].bar1_size == cmp_sizes[0],
	      "failed fit left %#llx/%#llx instead of restoring the request",
	      devs[0].bar1_size, devs[1].bar1_size);
}

/* The floor helper: never below BAR3, never below what was asked for. */
static void test_floor_index(void)
{
	struct shim_dev_req d;
	shim_u64 sizes[] = { 64 * GiB, 32 * GiB, 16 * GiB, 8 * MiB };

	printf("floor index: what a card may be shrunk down to\n");

	req(&d, 1, 0, sizes[0], 32 * MiB, sizes, 4);
	/* With no floor asked for, BAR3 is the limit: the ladder ends at 8 MiB,
	 * which is smaller than the BAR3 that has to fit next to it.
	 */
	CHECK(shim_floor_index(&d) == 2,
	      "BAR3 = 32 MiB should stop the descent at 16 GiB, got %d",
	      shim_floor_index(&d));

	d.bar1_min = sizes[0];	/* pinned to the top */
	CHECK(shim_floor_index(&d) == 0, "a pinned card should have no room, got %d",
	      shim_floor_index(&d));

	d.bar1_min = 0;
	d.bar3_size = 16 * GiB;	/* a BAR1 smaller than its BAR3 is not a shape */
	CHECK(shim_floor_index(&d) == 2, "BAR3 = 16 GiB should be the floor, got %d",
	      shim_floor_index(&d));

	/* A floor above the request is a contradiction, not a tight fit. */
	d.bar3_size = 32 * MiB;
	d.bar1_size = sizes[1];
	d.bar1_min = sizes[0];
	{
		struct shim_bus_req buses[] = { { 1, -1 } };
		struct shim_constraints c;
		struct shim_plan p;

		memset(&c, 0, sizeof(c));
		CHECK(shim_pack_fit(buses, 1, &d, 1, &c, 0, 64 * GiB, 1, &p,
				    NULL) == SHIM_EINVAL,
		      "a floor above the request must be rejected");
	}
}

static void test_impossible(void)
{
	struct shim_bus_req buses[] = { { 1, -1 }, { 2, 0 }, { 3, 1 } };
	struct shim_dev_req devs[1];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sizes[] = { 128 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int ret;

	printf("cases with no answer\n");

	/* BAR1 bigger than the block, with nothing smaller supported */
	req(&devs[0], 0x0100, 2, sizes[0], 32 * MiB, sizes, 1);
	memset(&c, 0, sizeof(c));
	ret = shim_pack_fit(buses, nbuses, devs, 1, &c, 64 * GiB, 128 * GiB - 1,
			    1, &p, NULL);
	CHECK(ret == SHIM_ENOSPC, "expected ENOSPC for an oversized BAR, got %d", ret);

	/* the whole range belongs to somebody else: no block left */
	c.outside[0].start = 64 * GiB;
	c.outside[0].end = 128 * GiB - 1;
	c.noutside = 1;
	ret = shim_pack_fit(buses, nbuses, devs, 1, &c, 64 * GiB, 128 * GiB - 1,
			    1, &p, NULL);
	CHECK(ret == SHIM_ENOSPC, "expected ENOSPC when the range is pinned out, got %d",
	      ret);
	c.noutside = 0;

	/* malformed requests are caught rather than packed into nonsense */
	req(&devs[0], 0x0100, 2, 3 * GiB, 32 * MiB, sizes, 1);
	ret = shim_pack(buses, nbuses, devs, 1, &c, 64 * GiB, 64 * GiB * 8, &p);
	CHECK(ret == SHIM_EINVAL, "expected EINVAL for a non-power-of-two BAR, got %d",
	      ret);

	req(&devs[0], 0x0100, 99, sizes[0], 32 * MiB, sizes, 1);
	ret = shim_pack(buses, nbuses, devs, 1, &c, 64 * GiB, 64 * GiB * 8, &p);
	CHECK(ret == SHIM_EINVAL, "expected EINVAL for a device on an unknown bus, got %d",
	      ret);

	req(&devs[0], 0x0100, 2, sizes[0], 128 * GiB * 2, sizes, 1);
	ret = shim_pack(buses, nbuses, devs, 1, &c, 64 * GiB, 64 * GiB * 8, &p);
	CHECK(ret == SHIM_EINVAL, "expected EINVAL for BAR3 > BAR1, got %d", ret);

	/* a child window listed before its parent is not a tree we accept */
	{
		struct shim_bus_req bad[] = { { 1, -1 }, { 2, 2 }, { 3, 1 } };

		req(&devs[0], 0x0100, 2, sizes[0], 32 * MiB, sizes, 1);
		ret = shim_pack(bad, 3, devs, 1, &c, 64 * GiB, 64 * GiB * 8, &p);
		CHECK(ret == SHIM_EINVAL, "expected EINVAL for a mis-ordered tree, got %d",
		      ret);
	}
}

/*
 * A bridge subtree we cannot reprogram: the window for the bus it sits on, not
 * just the top window, has to keep covering it, or the device behind that port
 * stops being reachable the moment the windows are rewritten.
 */
static void test_unmoved_subtree(void)
{
	struct shim_bus_req buses[] = { { 1, -1 }, { 2, 0 }, { 3, 1 } };
	struct shim_dev_req devs[1];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sizes[] = { 64 * GiB, 32 * GiB, 16 * GiB, 8 * GiB };
	shim_u64 keep_start = 100 * GiB, keep_end = 128 * GiB - 1;
	int nbuses = ARRAY_SIZE(buses);
	int shrinks = -1, ret;

	printf("unmoved port: the leaf window has to reach over it too\n");

	req(&devs[0], 0x0100, 2, sizes[0], 32 * MiB, sizes, 4);
	memset(&c, 0, sizeof(c));
	c.foreign[0].range.start = keep_start;
	c.foreign[0].range.end = keep_end;
	c.foreign[0].bus = 2;		/* the leaf bus the port hangs off */
	c.foreign[0].must_cover = 1;
	c.nforeign = 1;

	ret = shim_pack_fit(buses, nbuses, devs, 1, &c, 63 * GiB, 512 * GiB - 1,
			    1, &p, &shrinks);
	expect_valid("unmoved port", ret, buses, nbuses, devs, 1, &c, &p, 0);
	if (ret != SHIM_OK)
		return;
	dump_plan("unmoved", &p);

	/* The BARs would land above 128 GiB because the range is in the way, so
	 * only a window that was grown on purpose reaches down to it. The top
	 * window does that trivially; the leaf is the one that matters.
	 */
	CHECK(p.wins[2].range.start <= keep_start &&
	      p.wins[2].range.end >= keep_end,
	      "leaf window %#llx-%#llx does not cover %#llx-%#llx",
	      p.wins[2].range.start, p.wins[2].range.end, keep_start, keep_end);
	CHECK(p.devs[0].bar1_start >= keep_end,
	      "BAR1 %#llx was placed over the range it must avoid",
	      p.devs[0].bar1_start);

	/* Nobody may hold it, yet it has to be covered: contradiction. */
	c.foreign[0].bus = -1;
	ret = shim_pack_fit(buses, nbuses, devs, 1, &c, 63 * GiB, 512 * GiB - 1,
			    1, &p, &shrinks);
	c.foreign[0].bus = 2;
	CHECK(ret == SHIM_EINVAL,
	      "expected EINVAL for must_cover on a range no window may hold, got %d",
	      ret);
}

/*
 * An aperture with a hole in it that no window of ours may ever cover - another
 * root port's prefetchable range. Laying the BARs out in one pass walks them
 * over the hole, and the window in front of them would then decode somebody
 * else's addresses; the packer has to treat the hole as a wall and use the
 * space above it instead of shrinking every card to squeeze under it.
 */
static void test_foreign_hole(void)
{
	struct shim_bus_req buses[] = { { 1, -1 }, { 2, 0 }, { 3, 1 } };
	struct shim_dev_req devs[2];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 sizes[] = { 32 * GiB, 16 * GiB };
	int nbuses = ARRAY_SIZE(buses);
	int shrinks = -1, ret, i;

	printf("foreign hole: 2x32G around a 32G range that is not ours\n");

	for (i = 0; i < 2; i++)
		req(&devs[i], 0x0100 + i, 2, sizes[0], 32 * MiB, sizes, 2);

	memset(&c, 0, sizeof(c));
	c.foreign[0].range.start = 96 * GiB;
	c.foreign[0].range.end = 128 * GiB - 1;
	c.foreign[0].bus = -1;		/* no window of ours may decode it */
	c.nforeign = 1;

	ret = shim_pack_fit(buses, nbuses, devs, 2, &c, 63 * GiB, 320 * GiB - 1,
			    1, &p, &shrinks);
	expect_valid("foreign hole", ret, buses, nbuses, devs, 2, &c, &p, 1);
	if (ret != SHIM_OK)
		return;
	dump_plan("hole", &p);

	/* Under the wall there is room for one 32 GiB BAR and nothing else: the
	 * only layout that keeps both cards at full size is above it. Halving
	 * both to 16 GiB to hide under the hole would be the wrong answer.
	 */
	for (i = 0; i < 2; i++)
		CHECK(p.devs[i].bar1_size == sizes[0],
		      "dev %d was shrunk to %llu GiB, it fits at full size",
		      p.devs[i].id, p.devs[i].bar1_size / GiB);
	CHECK(p.start > 128 * GiB - 1, "top window starts at %#llx, over the hole",
	      p.start);
	CHECK(shrinks == 0, "expected no shrink, got %d", shrinks);
}

/* The little helpers the module uses to decide what is a constraint at all. */
static void test_range_helpers(void)
{
	struct shim_constraints c;
	struct shim_range r, gap;
	shim_u64 wide;

	printf("range helpers and the gap report\n");

	r.start = 128 * GiB;
	r.end = 192 * GiB - 1;
	CHECK(shim_range_touches(&r, 0, 512 * GiB), "a range inside touches");
	CHECK(shim_range_within(&r, 0, 512 * GiB), "a range inside is within");
	CHECK(!shim_range_within(&r, 160 * GiB, 512 * GiB),
	      "a range below the aperture is not within it");
	CHECK(!shim_range_touches(&r, 256 * GiB, 512 * GiB),
	      "a range below the aperture does not touch it");
	CHECK(shim_range_touches(&r, 64 * GiB, 160 * GiB), "an overlapping range touches");
	CHECK(!shim_range_within(&r, 64 * GiB, 160 * GiB),
	      "an overlapping range is not contained");
	/* The 32-bit window of an unmoved port, next to the 56 GiB aperture the
	 * production box has: not a constraint, and asking the top window to
	 * reach over it would make the whole layout impossible.
	 */
	r.start = 0x9c000000ULL;
	r.end = 0x9dffffffULL;
	CHECK(!shim_range_touches(&r, 0xe20000000ULL, 0x7fffffffffULL),
	      "a 32-bit window is not a constraint on the 56 GiB aperture");

	memset(&c, 0, sizeof(c));
	wide = shim_largest_gap(&c, 64 * GiB, 320 * GiB - 1, &gap);
	CHECK(wide == 256 * GiB, "an unconstrained aperture is 256 GiB, got %llu MiB",
	      wide / MiB);
	CHECK(gap.start == 64 * GiB && gap.end == 320 * GiB - 1,
	      "expected the whole aperture, got %#llx-%#llx", gap.start, gap.end);

	c.foreign[0].range.start = 64 * GiB;
	c.foreign[0].range.end = 224 * GiB - 1;	/* 160 GiB eaten from the bottom */
	c.foreign[0].bus = -1;
	c.nforeign = 1;
	wide = shim_largest_gap(&c, 64 * GiB, 320 * GiB - 1, &gap);
	CHECK(wide == 96 * GiB, "expected 96 GiB above the reserved range, got %llu MiB",
	      wide / MiB);
	CHECK(gap.start == 224 * GiB && gap.end == 320 * GiB - 1,
	      "expected the gap above it, got %#llx-%#llx", gap.start, gap.end);

	c.outside[0].start = 256 * GiB;
	c.outside[0].end = 288 * GiB - 1;		/* and a hole in what is left */
	c.noutside = 1;
	wide = shim_largest_gap(&c, 64 * GiB, 320 * GiB - 1, &gap);
	CHECK(wide == 32 * GiB, "expected 32 GiB between the two, got %llu MiB",
	      wide / MiB);
	CHECK(gap.start == 224 * GiB && gap.end == 256 * GiB - 1,
	      "expected the block between them, got %#llx-%#llx", gap.start, gap.end);

	c.outside[1].start = 64 * GiB;		/* everything eaten */
	c.outside[1].end = 320 * GiB - 1;
	c.noutside = 2;
	wide = shim_largest_gap(&c, 64 * GiB, 320 * GiB - 1, &gap);
	CHECK(wide == 0, "expected nothing left, got %llu MiB", wide / MiB);
}

/*
 * The production box with the constraints the firmware actually leaves: the
 * iGPU aperture under the host bridge window, an unmoved switch port whose
 * window keeps its address, and the 32-bit prefetch window of a port with no
 * GPU behind it, which the module drops before calling (see add_avoid).
 */
/*
 * The four registers a bridge window is made of. Read back from the first
 * committed boot on the production box: the module wrote 0x1ffe000000-
 * 0x7fffffffff into 00:01.1, the registers held the quartet below, lspci agreed
 * with the plan - and the module's own read-back looked only at the two upper
 * dwords, saw 0x1f00000000, declared the write had failed, and rolled back a
 * layout that had worked on nine bridges at once. Anything the module checks
 * against hardware therefore goes through this pair, in both directions.
 */
static void test_pref_window_regs(void)
{
	static const shim_u64 box_wins[][2] = {
		{ 0x1ffe000000ULL, 0x7fffffffffULL },	/* the top, as the box got it */
		{ 0x1ffe000000ULL, 0x6001ffffffULL },
		{ 0x1ffe000000ULL, 0x3fffffffffULL },
		{ 0x4000000000ULL, 0x6001ffffffULL },
		{ 0x6ffe000000ULL, 0x7fffffffffULL },
		{ 0x2000000000ULL, 0x6003ffffffULL },	/* what the firmware left */
		{ 0x7ff8000000ULL, 0x7ffdffffffULL },
		{ 0ULL, MiB - 1 },			/* the smallest there is */
	};
	unsigned bw, lw;
	shim_u64 bu, lu, start, end;
	int i;

	printf("the bridge window registers\n");

	/* the quartet the box actually held, decoded */
	shim_pref_window_decode(0xfe04, 0x1f, 0xfff0, 0x7f, &start, &end);
	CHECK(start == 0x1ffe000000ULL && end == 0x7fffffffffULL,
	      "the registers the box left behind decode to the plan, got %#llx-%#llx",
	      start, end);
	/* and the reason the old check could not see it: the two upper dwords are
	 * the window with its low 32 bits missing, which is only the window when
	 * the window happens to start on a 4 GiB boundary - as every window the
	 * fixed layout used did, and as no window the packer makes need be
	 */
	CHECK(((shim_u64)0x1f << 32) == 0x1f00000000ULL,
	      "an upper-only read of it is 0x1f00000000, the number in the log");
	CHECK(((shim_u64)0x1f << 32) != 0x1ffe000000ULL,
	      "which is not the address that was written");
	/* a window on a 4 GiB boundary is the one case the two agree on */
	shim_pref_window_decode(0x0004, 0x40, 0x03f0, 0x60, &start, &end);
	CHECK(start == 0x4000000000ULL && end == 0x6003ffffffULL,
	      "the firmware's own window decodes correctly, got %#llx-%#llx",
	      start, end);

	for (i = 0; i < ARRAY_SIZE(box_wins); i++) {
		shim_pref_window_encode(box_wins[i][0], box_wins[i][1],
					&bw, &lw, &bu, &lu);
		shim_pref_window_decode(bw, bu, lw, lu, &start, &end);
		CHECK(start == box_wins[i][0] && end == box_wins[i][1],
		      "window %#llx-%#llx does not survive the registers, back as %#llx-%#llx",
		      box_wins[i][0], box_wins[i][1], start, end);
		CHECK(shim_pref_window_representable(box_wins[i][0], box_wins[i][1]),
		      "a window the box really uses was refused as unwritable");
		/* the type bits and the reserved bit are not address, whatever
		 * the read-back does with them */
		CHECK((bw & 0x000f) == SHIM_PREF_TYPE_64 && (lw & 0x000f) == 0,
		      "window %#llx-%#llx wrote %04x/%04x into the base/limit words",
		      box_wins[i][0], box_wins[i][1], bw, lw);
	}

	CHECK(!shim_pref_window_representable(0x1ffe000000ULL + 4096,
					      0x7fffffffffULL),
	      "a window that starts off the megabyte grid cannot be written");
	CHECK(!shim_pref_window_representable(0x1ffe000000ULL, 0x7ffffffffeULL),
	      "nor one that ends short of the megabyte grid");
	CHECK(!shim_pref_window_representable(0x1ffe000000ULL, 0x1ffe000000ULL),
	      "nor an empty one");
}

static void test_prod_box_constrained(void)
{
	static const struct shim_bus_req buses[] = {
		{ 0x00, -1 }, { 0x01, 0 }, { 0x02, 1 }, { 0x04, 2 }, { 0x05, 3 },
		{ 0x06, 2 }, { 0x07, 2 }, { 0x08, 6 }, { 0x09, 7 },
	};
	struct shim_dev_req devs[3];
	struct shim_constraints c;
	struct shim_plan p;
	shim_u64 lad[12];
	shim_u64 keep_start = 0x6100000000ULL, keep_end = 0x61ffffffffULL;
	int nbuses = ARRAY_SIZE(buses);
	int shrinks = -1, ret, i;

	printf("production box, with what the firmware left in the way\n");

	for (i = 0; i < 12; i++)
		lad[i] = 128 * GiB >> i;

	req(&devs[0], 0x0500, 4, 128 * GiB, 32 * MiB, lad, 12);
	req(&devs[1], 0x0600, 5, 128 * GiB, 32 * MiB, lad, 12);
	req(&devs[2], 0x0900, 8, 64 * GiB, 32 * MiB, lad + 1, 11);

	memset(&c, 0, sizeof(c));
	/* another root port's aperture, below where the BARs go: 56 GiB..64 GiB */
	c.foreign[0].range.start = 0xe20000000ULL;
	c.foreign[0].range.end = 0x1000000000ULL - 1;
	c.foreign[0].bus = -1;
	/* a switch port we do not reprogram, on the CMP's leaf bus */
	c.foreign[1].range.start = keep_start;
	c.foreign[1].range.end = keep_end;
	c.foreign[1].bus = 8;
	c.foreign[1].must_cover = 1;
	c.nforeign = 2;

	ret = shim_pack_fit(buses, nbuses, devs, 3, &c, 0xe20000000ULL,
			    0x7fffffffffULL, 1, &p, &shrinks);
	expect_valid("constrained box", ret, buses, nbuses, devs, 3, &c, &p, 0);
	if (ret != SHIM_OK) {
		printf("      pack returned %d\n", ret);
		return;
	}
	dump_plan("constrained box", &p);

	CHECK(shrinks == 0, "the reserved ranges are nowhere near the BARs, %d shrink(s)",
	      shrinks);
	CHECK(p.start == 0x1ffe000000ULL && p.end == 0x7fffffffffULL,
	      "expected the plan the box boots with, got %#llx-%#llx",
	      p.start, p.end);
	CHECK(p.wins[8].range.start <= keep_start &&
	      p.wins[8].range.end >= keep_end,
	      "the CMP leaf window %#llx-%#llx dropped the port at %#llx",
	      p.wins[8].range.start, p.wins[8].range.end, keep_start);

	/* Every window the packer produced has to survive the four registers a
	 * bridge window is written into. This is the comparison the module then
	 * makes against the hardware - and the one it got wrong on the box's first
	 * committed boot, on nine bridges at once.
	 */
	for (i = 0; i < nbuses; i++) {
		unsigned bw, lw;
		shim_u64 bu, lu, s, e;

		if (!p.wins[i].used)
			continue;
		shim_pref_window_encode(p.wins[i].range.start, p.wins[i].range.end,
					&bw, &lw, &bu, &lu);
		shim_pref_window_decode(bw, bu, lw, lu, &s, &e);
		CHECK(s == p.wins[i].range.start && e == p.wins[i].range.end,
		      "bus %02x window %#llx-%#llx cannot be written to a bridge, it reads back %#llx-%#llx",
		      buses[i].id, p.wins[i].range.start, p.wins[i].range.end, s, e);
	}

	/* The 32-bit window below the aperture: impossible to reach over, and
	 * the reason add_avoid() must not hand it to the packer at all.
	 */
	c.foreign[2].range.start = 0x9c000000ULL;
	c.foreign[2].range.end = 0x9dffffffULL;
	c.foreign[2].bus = 2;
	c.foreign[2].must_cover = 1;
	c.nforeign = 3;
	ret = shim_pack_fit(buses, nbuses, devs, 3, &c, 0xe20000000ULL,
			    0x7fffffffffULL, 1, &p, &shrinks);
	CHECK(ret == SHIM_ENOSPC,
	      "expected ENOSPC when a window outside the aperture must be covered, got %d",
	      ret);
}

/*
 * The pre-flight that keeps a commit from being applied to part of a box. The
 * values are the ones read off this box's three cards. sizes is the ReBAR
 * supported-sizes field, bit i meaning 2^(20+i) MiB: the two A100s answer with
 * twelve sizes from 64 MiB (bit 6) to 128 GiB (bit 17), the CMP with eleven from
 * 64 MiB to 64 GiB (bit 16). The four failures are the shapes a card takes when it
 * has been reset under the shim, which is how the module found this case: two
 * cards resized, the third reading back all ones.
 */
static void test_card_answered(void)
{
	const unsigned a100_sizes = 0x3ffc0;	/* bits 6..17: 64 MiB .. 128 GiB */
	const unsigned cmp_sizes = 0x1ffc0;	/* bits 6..16: 64 MiB .. 64 GiB  */
	const int cap = 0xbc0 - 8;		/* where this box keeps ReBAR */
	const int a100_bar1 = 17;		/* 128 GiB */
	const int cmp_bar1 = 16;		/* 64 GiB  */

	printf("\ntest_card_answered\n");

	CHECK(shim_card_answered(0x10de, cap, 0x00110001, a100_sizes, a100_bar1) ==
	      SHIM_OK, "an A100 at 128 GiB answers");
	CHECK(shim_card_answered(0x10de, cap, 0x00100001, cmp_sizes, cmp_bar1) ==
	      SHIM_OK, "the CMP at 64 GiB answers");

	/* the card is not there any more */
	CHECK(shim_card_answered(0xffff, cap, 0x00110001, a100_sizes, a100_bar1) ==
	      SHIM_CARD_GONE,
	      "a vendor id of all ones is a card that is not answering");
	CHECK(shim_card_answered(0, cap, 0x00110001, a100_sizes, a100_bar1) ==
	      SHIM_CARD_GONE,
	      "a vendor id of zero is the same card, read the other way");

	/* the card answers but its ReBAR capability does not - what a reset
	 * leaves behind, and the case the module has to refuse
	 */
	CHECK(shim_card_answered(0x10de, cap, 0xffffffff, a100_sizes, a100_bar1) ==
	      SHIM_CARD_NO_REBAR,
	      "a ReBAR capability of all ones is no capability");
	CHECK(shim_card_answered(0x10de, 0, 0, a100_sizes, a100_bar1) ==
	      SHIM_CARD_NO_REBAR,
	      "no ReBAR capability at all is caught the same way");

	/* the card is up but has forgotten the size the plan is made of */
	CHECK(shim_card_answered(0x10de, cap, 0x00110001, 0, a100_bar1) ==
	      SHIM_CARD_NO_SIZE,
	      "a card offering no sizes cannot take the plan's BAR1");
	CHECK(shim_card_answered(0x10de, cap, 0x00110001, cmp_sizes, a100_bar1) ==
	      SHIM_CARD_NO_SIZE,
	      "the CMP asked for an A100's 128 GiB: it is not on its ladder");
	CHECK(shim_card_answered(0x10de, cap, 0x00110001, a100_sizes, -1) ==
	      SHIM_CARD_NO_SIZE,
	      "a size that is not on any ladder is rejected, not shifted");
	CHECK(shim_card_answered(0x10de, cap, 0x00110001, a100_sizes, 40) ==
	      SHIM_CARD_NO_SIZE,
	      "nor is one off the end of the bit field shifted into it");
}

int main(void)
{
	printf("shim_plan unit tests\n");
	printf("====================\n");

	test_mixed_tree();
	test_prod_box();
	test_prod_box_constrained();
	test_three_cmp();
	test_auto_shrink();
	test_no_shrink_fails();
	test_priority_order();
	test_best_across_blocks();
	test_floor_pins();
	test_floor_index();
	test_fragmented_aperture();
	test_shared_bus();
	test_sibling_window();
	test_unmoved_subtree();
	test_foreign_hole();
	test_range_helpers();
	test_pref_window_regs();
	test_card_answered();
	test_two_on_one_port();
	test_impossible();

	printf("====================\n");
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
