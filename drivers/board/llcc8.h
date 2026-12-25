/*
 * The system cache of an SM8850 (LLCC, 4 banks: between the cores' own caches, the GPU and the memory). Nothing before this kernel sets
 * its slices up, and a slice that is not active passes its traffic straight to the memory. Linux programs them when its driver starts
 * (drivers/soc/qcom/llcc-qcom.c, kaanapali_data and _qcom_llcc_cfg_program_v6, GPL-2.0: the numbers and the order are from there); that
 * they have to be written before the audio DSP runs -- after its start a write here is an SError -- and that it is worth it was found by
 * yzddmr6/onepluspad-2pro-macos on an SM8750 (13545f4, e85bb83, 293672d: the GPU's writes to shared buffers 14 to 23 GB/s there, no
 * difference in blurs, scrolling and video).
 *
 * Boot-arg llcc8=N, a sum; not given: nothing here is read or written. 1: a look at the slices, which writes nothing; 2: the processors',
 * the SMMU's and the write cache's slices, and the numbers of the audio DSP's island (12, which the DSP turns on itself);
 * 4: the GPU's slice and its page tables', and the GPU's traffic marked with it. So 7 is all of it.
 *
 * The includer gives LLCC8_READ(offset), LLCC8_READ_ALL(offset) (what every bank says: the "and" view), LLCC8_WRITE(offset, value),
 * LLCC8_WAIT() and LLCC8_SAY(...). workbench/llcc8_test.c is a model of the block.
 */
#ifndef HAKIOS_LLCC8_H
#define HAKIOS_LLCC8_H

#define LLCC8_LOOK              1u
#define LLCC8_PROCESSORS        2u
#define LLCC8_GPU               4u

#define LLCC8_ANY_PHYS          0x34800000UL    /* llcc_broadcast_base: a write goes to every bank */
#define LLCC8_EVERY_PHYS        0x34c00000UL    /* llcc_broadcast_and_base */
#define LLCC8_SIZE              0x65000
#define LLCC8_BANKS             4u              /* kaanapali.dtsi; another count: not this block */

#define LLCC8_VERSION           0x64000
#define LLCC8_STATUS0           0x6400c         /* [31:28] the banks */
#define LLCC8_CONTROL(n)        ((n) * 0x1000u) /* [0] trigger, [1] activate */
#define LLCC8_STATE(n)          (4 + (n) * 0x1000u)     /* [0] active, [1] inactive, [4] the last order carried out */
#define LLCC8_CLEAR(n)          (8 + (n) * 0x1000u)
#define LLCC8_ATTR(n, k)        (0x41000 + 64 * (n) + (k))      /* k 0: reserved ways, 8: bonus ways, 0x10: how, 0x14: lines a bank */
#define LLCC8_STALE             0x42008
#define LLCC8_STALE_CAP         0x42010
#define LLCC8_MRU_UNCAPPED      0x42018
#define LLCC8_MRU_ROLLOVER      0x42020
#define LLCC8_ONE_WAY           0x42028
#define LLCC8_OVER_CAP          0x42030
#define LLCC8_OVER_CAP_PRIO     0x42038
#define LLCC8_VICTIM_PRIO       0x42040
#define LLCC8_WRITE_ID          0x42080
#define LLCC8_WRITE_CACHEABLE   0x42088

static const struct llcc8_slice {
	const char *name;
	uint8_t id, part, priority;
	bool fixed, write_id, write_cacheable, stale, activate;
	uint16_t kb;
	uint32_t bonus;
} llcc8_slices[] = {
	{ .name = "the processors", .id = 1, .part = LLCC8_PROCESSORS, .priority = 1, .write_id = true, .stale = true, .activate = true, .kb = 5120,
	    .bonus = 0xffffffff },
	{ .name = "the SMMU's tables", .id = 18, .part = LLCC8_PROCESSORS, .priority = 1, .fixed = true, .activate = true, .kb = 768,
	    .bonus = 0xffffffff },
	{ .name = "the write cache", .id = 31, .part = LLCC8_PROCESSORS, .priority = 1, .fixed = true, .activate = true, .kb = 512,
	    .bonus = 0xffffffff },
	{ .name = "the audio DSP's island", .id = 12, .part = LLCC8_PROCESSORS, .priority = 7, .fixed = true, .kb = 7936, .bonus = 0x7fffffff },
	{ .name = "the GPU", .id = 9, .part = LLCC8_GPU, .priority = 1, .fixed = true, .write_cacheable = true, .activate = true, .kb = 5632,
	    .bonus = 0xffffffff },
	{ .name = "the GPU's tables", .id = 11, .part = LLCC8_GPU, .priority = 1, .fixed = true, .activate = true, .kb = 512, .bonus = 0xffffffff },
};
#define LLCC8_GPU_SLICE         9u

/* what the GPU marks its traffic with (a8xx_llc_activate) */
#define LLCC8_GBIF_CNTL1        (LLCC8_GPU_SLICE * 0x01041041u)
#define LLCC8_GBIF_CNTL0        (LLCC8_GPU_SLICE << 22 | LLCC8_GPU_SLICE << 16 | LLCC8_GPU_SLICE << 10 | 1u << 8)

static void
llcc8_bit(uint32_t reg, uint32_t id, bool on)
{
	uint32_t was = LLCC8_READ(reg), now = on ? was | 1u << id : was & ~(1u << id);

	if (now != was) {
		LLCC8_WRITE(reg, now);
	}
}

static bool
llcc8_active(uint32_t id)
{
	return (LLCC8_READ_ALL(LLCC8_STATE(id)) & 1) != 0 && (LLCC8_READ(LLCC8_STATE(id)) & 2) == 0;
}

static bool
llcc8_program(const struct llcc8_slice *s)
{
	bool carried_out = false;

	if (llcc8_active(s->id)) {
		LLCC8_SAY("llcc8: slice %u (%s) is active already: left as it is\n", s->id, s->name);
		return true;
	}
	LLCC8_WRITE(LLCC8_ATTR(s->id, 0), 0);
	LLCC8_WRITE(LLCC8_ATTR(s->id, 8), s->bonus);
	LLCC8_WRITE(LLCC8_ATTR(s->id, 0x10), (s->fixed ? 1u << 8 : 0) | (uint32_t)s->priority << 12);
	LLCC8_WRITE(LLCC8_ATTR(s->id, 0x14), s->kb * 1024u / LLCC8_BANKS / 64);
	llcc8_bit(LLCC8_WRITE_ID, s->id, s->write_id);
	llcc8_bit(LLCC8_WRITE_CACHEABLE, s->id, s->write_cacheable);
	llcc8_bit(LLCC8_STALE, s->id, s->stale);
	llcc8_bit(LLCC8_STALE_CAP, s->id, false);
	llcc8_bit(LLCC8_MRU_UNCAPPED, s->id, true);
	llcc8_bit(LLCC8_MRU_ROLLOVER, s->id, false);
	llcc8_bit(LLCC8_ONE_WAY, s->id, false);
	llcc8_bit(LLCC8_OVER_CAP, s->id, false);
	llcc8_bit(LLCC8_OVER_CAP_PRIO, s->id, false);
	llcc8_bit(LLCC8_VICTIM_PRIO, s->id, true);
	if (!s->activate) {
		LLCC8_SAY("llcc8: slice %u (%s): %u KB set aside, to be turned on by its user\n", s->id, s->name, s->kb);
		return true;
	}
	LLCC8_WRITE(LLCC8_CONTROL(s->id), 1u << 1 | 1);         /* the trigger up, then down */
	LLCC8_WRITE(LLCC8_CONTROL(s->id), 1u << 1);
	for (int i = 0; i < 200 && !carried_out; i++) {
		carried_out = (LLCC8_READ_ALL(LLCC8_STATE(s->id)) & 1u << 4) != 0 && (LLCC8_READ(LLCC8_STATE(s->id)) & 2) == 0;
		if (!carried_out) {
			LLCC8_WAIT();
		}
	}
	LLCC8_SAY("llcc8: slice %u (%s), %u KB: %s, state %#x\n", s->id, s->name, s->kb, carried_out ? "active" : "NOT ACTIVE",
	    LLCC8_READ(LLCC8_STATE(s->id)));
	if (carried_out) {
		LLCC8_WRITE(LLCC8_CLEAR(s->id), 1);
	}
	return carried_out;
}

/* true: the GPU's slice is active, and its traffic may be marked with it */
static bool
llcc8_setup(uint32_t parts)
{
	const uint32_t version = LLCC8_READ(LLCC8_VERSION), banks = LLCC8_READ(LLCC8_STATUS0) >> 28;
	bool gpu = false;

	LLCC8_SAY("llcc8: version %#x, %u banks\n", version, banks);
	for (uint32_t id = 0; id < 36; id++) {
		uint32_t state = LLCC8_READ(LLCC8_STATE(id)), how = LLCC8_READ(LLCC8_ATTR(id, 0x10)), lines = LLCC8_READ(LLCC8_ATTR(id, 0x14));

		if ((state & 1) != 0 || how != 0 || lines != 0) {
			LLCC8_SAY("llcc8: slice %u as found: state %#x, %u KB, %#x, ways %#x and %#x\n", id, state, lines * 64 / 1024 * LLCC8_BANKS, how,
			    LLCC8_READ(LLCC8_ATTR(id, 0)), LLCC8_READ(LLCC8_ATTR(id, 8)));
		}
	}
	if ((parts & (LLCC8_PROCESSORS | LLCC8_GPU)) == 0) {
		return false;
	}
	if (version >> 24 != 6 || banks != LLCC8_BANKS) {
		LLCC8_SAY("llcc8: not the block this was written for: nothing is changed\n");
		return false;
	}
	for (unsigned i = 0; i < sizeof(llcc8_slices) / sizeof(llcc8_slices[0]); i++) {
		if ((parts & llcc8_slices[i].part) != 0) {
			bool good = llcc8_program(&llcc8_slices[i]);

			gpu |= good && llcc8_slices[i].id == LLCC8_GPU_SLICE;
		}
	}
	return gpu;
}

#endif /* HAKIOS_LLCC8_H */
