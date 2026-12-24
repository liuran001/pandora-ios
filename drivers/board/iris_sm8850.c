/*
 * The video decoder of the SM8850 (Qualcomm iris, VPU 4.0; Linux calls the chip kaanapali), on the Xiaomi 17 Pro (pandora).
 * Boot-arg iris=N:
 *
 *   iris=0  (default) nothing is touched
 *   iris=1  one look, iris_delay= seconds after the start: rails and clocks on, the version registers read, the firmware loaded
 *           and started by TrustZone, SYS_INIT sent and its answer waited for, everything off and given back
 *   iris=2  ... and, when that went well, /dev/hakios-iris for the video toolbox (iris_device.c): the unit is on only while
 *           somebody decodes
 *
 * Boot-args: iris_delay=S (seconds after the start before anything, default 60: early RPMh votes have ended systems, and the
 * cameras' driver takes its SMMU groups at 45), iris_kbps=N (what is asked of the bus while the unit is on, kB/s in the mean, twice
 * that at the peak; default 2500000), iris_rail_idle=N (the corner mmcx and mxc are voted down to while the unit is off, e.g. 64;
 * default 0: they stay where the first run put them, for the display is on the same rail and what it needs is not known here),
 * iris_debug=N (the kinds of messages the firmware is to say: 1 errors, 2 fatal, 8 high; default 3), iris_enc=N (with iris=2: 1 the
 * device encodes H.264 too, 2 HEVC as well; default 0; iris_device.c).
 *
 * The firmware is the phone's own, vpu40_2v.mbn: fw/ of a RAM image, or /fw/ or /hakios/fw/ of the root (hakios_nw_fw_file).
 *
 * Where it comes from. The core, its messages and its sessions: UniXNU/QcomIris (iris_core.c, iris_hfi.c, iris_session.c,
 * iris_system.c, iris_iova.c). The chip's clocks, registers and buffer sizes: zhangxucheng018/UniXNU-iceland, the same SoC
 * (iris_videocc.c, iris_vpu.c, iris_buffers.c); its IcelandVideoProbe.cpp is the model for the order of the steps here (power,
 * firmware, content protection). Linux v7.3.3: iris_vpu_buffer.c, the numbers of iris_hfi_gen2_defines.h, and iris_firmware.c /
 * mdt_loader.c for the loading. That the vote must go to the sequencer's DRV-2: mzakamin-hub/UniXNU-iceland's
 * hakios_iceland_video.c (commit a059578f57184e72fe992dbdf2b254c8130eb44b), whose panic it was. The addresses are the phone's
 * device tree's (qcom,msm-vidc@2000000). The other commits: the files' own first lines.
 *
 * What each step may do wrong: a register of a block without its clock never answers and takes the system with it, so the unit is
 * touched only after GCC and VIDEO_CC said its clocks run; an access of the unit's to memory that is not mapped stops the bus
 * (synaptics.c), so its memory is taken back only after it is off.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/memory_types.h>
#include <sys/board/input.h>

#define HAKIOS_MMIO_EXACT               /* (the SMMU is the hypervisor's imitation: plain loads and stores only) */
#include "mmio.h"
#include "board.h"
#include "cache.h"
#include "cmd_db.h"
#include "iris_firmware.h"
#include "iris_iova.h"
#include "iris_sm8850.h"
#include "iris_videocc.h"
#include "kernel.h"
#include "log.h"
#include "mm_votes.h"
#include "rpmh.h"
#include "scm.h"
#include "smmu.h"
#include "time.h"

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

extern const uint8_t *hakios_nw_fw_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern lck_mtx_t hakios_rsc_lock, hakios_smmu_lock, hakios_mm_lock;
extern struct hakios_mm_votes hakios_mm_votes;

#define IRIS_FIRMWARE           "vpu40_2v.mbn"
#define IRIS_INTID              (32 + QCOM_IRIS_SPI)
#define IRIS_PIPES              2
#define IRIS_CARVEOUT           0x9a600000UL    /* the device tree's video memory region */
#define IRIS_CARVEOUT_SIZE      0x00800000UL
#define CMD_DB_PHYS             0x81c60000UL
#define CMD_DB_SIZE             0x20000UL
#define RSC_PHYS                0x18920000UL    /* the sequencer's DRV-2, as the camera's and the radio's drivers use it */
#define RSC_SIZE                0x10000UL
#define RSC_TCS                 0xd00
#define SMMU_PHYS               0x15000000UL
#define SMMU_BANK_PAGES         128             /* the context banks start 128 pages in (synaptics.c) */

/* RPMh: the corner both rails need for 666 / 444 MHz (Linux's operating points, "nominal"; zhangxucheng018 votes the same) */
#define IRIS_CORNER             256
#define IRIS_BUS_BYTES          32              /* qnm_video_mvp's width (Linux's interconnect kaanapali.c) */

/* the unit's address space: two gigabytes of the touch screen's bank, which nobody else has (0 is touch's and the 2 MB sharers') */
#define IRIS_IOVA               0x40000000u
#define IRIS_IOVA_END           0xc0000000u
#define IRIS_L3_SPAN            (4u * 0x200000u)        /* what one kernel page of level-3 tables (four of them) maps */
#define IRIS_DMA_MOST           (768ull << 20)
#define IRIS_UC_BYTES           (4u << 20)

#define IRIS_TICK_MS            10              /* the unit is looked at this often without an interrupt while someone waits */
#define IRIS_TRIES              3               /* failures after which the unit is left alone for the run */
#define IRIS_IDLE_OFF_MS        10000

static LCK_GRP_DECLARE(iris_lock_group, "hakios-iris");
LCK_MTX_DECLARE(iris_lock, &iris_lock_group);

struct qcom_iris_core iris_core;
unsigned iris_recoveries;
uint64_t iris_interrupts;

static uint32_t level, delay_s = 60, bus_kbps = 2500000, rail_idle, debug_kinds = 3;
static vm_offset_t vpu, gcc, videocc, rsc, smmu;
static const struct cmd_db_header *cmd_db;
static const uint8_t *firmware;
static uint64_t firmware_size;

static struct kaanapali_video_cc_state clocks;
static bool rails_up, bus_up, interrupt_attached;
static volatile bool interrupt_pending;
static bool init_answered, starting, distrusted, given_up;
static unsigned failures;
static uint64_t recover_at, suspend_at, idle_since;     /* milliseconds of iris_now_ms(); 0: not set */

/* ---- time -------------------------------------------------------------------------------------------------------- */

uint64_t
iris_now_ms(void)
{
	return now_us() / 1000;
}

/* ---- registers --------------------------------------------------------------------------------------------------- */

static uint32_t
vpu_read(__unused void *context, uint32_t offset)
{
	return rd(vpu + offset);
}

static void
vpu_write(__unused void *context, uint32_t offset, uint32_t value)
{
	wr(vpu + offset, value);
	hakios_barrier();
}

static uint32_t
clock_read(__unused void *context, enum kaanapali_video_cc_window window, uint32_t offset)
{
	return rd((window == KaanapaliVideoGcc ? gcc : videocc) + offset);
}

static void
clock_write(__unused void *context, enum kaanapali_video_cc_window window, uint32_t offset, uint32_t value)
{
	wr((window == KaanapaliVideoGcc ? gcc : videocc) + offset, value);
	hakios_barrier();
}

static void
unit_delay(__unused void *context, unsigned us)
{
	if (us < 50) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}

static const struct kaanapali_video_cc_io clock_io = {
	.read = clock_read, .write = clock_write, .delay_us = unit_delay,
};

/* ---- the votes --------------------------------------------------------------------------------------------------- */

static bool
rpmh_send(uint32_t address, uint32_t data)
{
	const char *wrong;

	lck_mtx_lock(&hakios_rsc_lock);
	wrong = hakios_rpmh_send_rsc(rsc, RSC_TCS, &address, &data, 1);
	lck_mtx_unlock(&hakios_rsc_lock);
	if (wrong != NULL) {
		say("iris: RPMh (%#x <- %#x): %s\n", address, data, wrong);
	}
	return wrong == NULL;
}

/* a rail at the first of its levels at least `corner' (64 low SVS, 128 SVS, 256 nominal), or at the camera's when that is higher */
static bool
rail(const char *name, enum hakios_mm_what what, uint32_t corner)
{
	uint16_t levels[16];
	unsigned count = 0, index = 0;
	uint32_t address = hakios_cmd_db_levels(cmd_db, CMD_DB_SIZE, name, levels, 16, &count);
	bool sent;

	if (address == 0 || count == 0) {
		say("iris: rail %s: not in the command database\n", name);
		return false;
	}
	lck_mtx_lock(&hakios_mm_lock);
	corner = hakios_mm_vote(&hakios_mm_votes, what, HAKIOS_MM_VIDEO, corner);
	while (index + 1 < count && levels[index] < corner) {
		index++;
	}
	sent = rpmh_send(address, index);
	lck_mtx_unlock(&hakios_mm_lock);
	return sent;
}

static bool
rails(bool up)
{
	uint32_t corner = up ? IRIS_CORNER : rail_idle;

	if (up == rails_up || (!up && rail_idle == 0)) {
		return true;
	}
	if (!rail("mxc.lvl", HAKIOS_MM_MXC, corner) || !rail("mmcx.lvl", HAKIOS_MM_MMCX, corner)) {
		return false;
	}
	rails_up = up;
	return true;
}

/* the unit's way to memory, BCM "MM1", as Linux's icc-bcm-voter words it (camera_sm8850.c's bcm_vote_node() has the numbers) */
static bool
bus(bool up)
{
	unsigned slave = 0, length = 0;
	const struct cmd_db_entry *entry;
	const uint8_t *aux;
	uint32_t unit, x = 0, y = 0;
	uint64_t width;
	bool sent;

	if (up == bus_up) {
		return true;
	}
	entry = hakios_cmd_db_find(cmd_db, CMD_DB_SIZE, "MM1", CMD_DB_ANY, &slave);
	aux = entry != NULL ? hakios_cmd_db_data(cmd_db, CMD_DB_SIZE, slave, entry, &length) : NULL;
	if (aux == NULL || length < 6 || (unit = (uint32_t)iris_fw_number(aux, 4)) == 0) {
		say("iris: BCM MM1: not in the command database\n");
		return false;
	}
	if (up) {
		width = iris_fw_number(aux + 4, 2);
		width = width != 0 ? width : IRIS_BUS_BYTES;
		x = (uint32_t)MIN((uint64_t)bus_kbps * width / IRIS_BUS_BYTES * 1000 / unit, 0x3fff);
		y = (uint32_t)MIN((uint64_t)bus_kbps * 2 * width / IRIS_BUS_BYTES * 1000 / unit, 0x3fff);
		x = MAX(x, 1);
		y = MAX(y, 1);
	}
	lck_mtx_lock(&hakios_mm_lock);
	x = hakios_mm_vote(&hakios_mm_votes, HAKIOS_MM_MM1_X, HAKIOS_MM_VIDEO, x);
	y = hakios_mm_vote(&hakios_mm_votes, HAKIOS_MM_MM1_Y, HAKIOS_MM_VIDEO, y);
	/* commit, and "valid" while anyone wants anything: without it the vote is withdrawn */
	sent = rpmh_send(entry->address, 1u << 30 | (x | y ? 1u << 29 : 0) | x << 14 | y);
	lck_mtx_unlock(&hakios_mm_lock);
	bus_up = sent ? up : bus_up;
	return sent;
}

/* ---- the unit's memory ------------------------------------------------------------------------------------------- */

static struct qcom_iris_iova addresses;
static vm_offset_t level2;              /* one kernel page: two level-2 tables (gigabytes 1 and 2), one after the other */
static vm_offset_t level3[(IRIS_IOVA_END - IRIS_IOVA) / IRIS_L3_SPAN];
static uint64_t dma_total;
static struct iris_dma *kept;           /* given back while the unit was not to be trusted: freed once it is off */
static vm_offset_t uc_cached;           /* the queues and the firmware's last words: 4 MB in one piece, taken at the start */
static volatile uint8_t *uc;            /* ... written past the caches */
static uint32_t uc_iova;
static struct {
	uint32_t group;
	bool taken;
} stream[4];
static const uint32_t stream_ids[4] = { 0x1940, 0x1a20, 0x1944, 0x1943 };       /* the device tree's iommus of the video unit */
static uint32_t bank;
static vm_offset_t bank_registers;
static bool gigabytes[2];

/* the 4 KB entries of [iova, iova + bytes): the pages at va, or (va 0) nothing. False: no memory for a table. */
static bool
map(uint32_t iova, vm_offset_t va, uint32_t bytes)
{
	for (uint32_t offset = 0; offset < bytes;) {
		uint32_t from = iova - IRIS_IOVA + offset, table = from / IRIS_L3_SPAN;
		uint32_t first = from % IRIS_L3_SPAN / 4096, most = IRIS_L3_SPAN / 4096 - first, count = (bytes - offset) / 4096;
		volatile uint64_t *entries;

		count = MIN(count, most);
		if (level3[table] == 0) {
			volatile uint64_t *above = (volatile uint64_t *)level2 + table * 4;
			vm_offset_t page = 0;

			if (va == 0) {
				offset += count * 4096;
				continue;
			}
			if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				return false;
			}
			hakios_cache_clean(page, page + PAGE_SIZE);
			for (unsigned i = 0; i < 4; i++) {
				above[i] = (kvtophys(page) + 4096u * i) | 3;
			}
			hakios_cache_clean((uintptr_t)above, (uintptr_t)(above + 4));
			level3[table] = page;
		}
		entries = (volatile uint64_t *)level3[table] + first;
		for (uint32_t i = 0; i < count; i++) {
			/* page, attribute 0 (normal, uncached: the bank has no other), read/write, inner shareable, access flag */
			entries[i] = va == 0 ? 0 : (kvtophys(va + offset + 4096u * i) & ~0xfffull) | 3 | 1u << 6 | 3u << 8 | 1u << 10;
		}
		hakios_cache_clean((uintptr_t)entries, (uintptr_t)(entries + count));
		offset += count * 4096;
	}
	hakios_touch_smmu_flush();
	return true;
}

struct iris_dma *
iris_dma_alloc(uint32_t bytes)
{
	struct iris_dma *dma;
	kern_return_t kr = KERN_FAILURE;

	if (bytes == 0 || bytes > IRIS_DMA_MOST || dma_total + bytes > IRIS_DMA_MOST) {
		return NULL;
	}
	bytes = (uint32_t)round_page(bytes);
	dma = kalloc_type(struct iris_dma, Z_WAITOK | Z_ZERO);
	if (dma == NULL) {
		return NULL;
	}
	/* (not left to wait for pages as long as it takes: asked again for a second, and then there is none) */
	for (int tries = 0; tries < 40; tries++) {
		kr = kmem_alloc(kernel_map, &dma->va, bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA | KMA_NOPAGEWAIT, VM_KERN_MEMORY_IOKIT);
		if (kr == KERN_SUCCESS) {
			break;
		}
		dma->va = 0;
		sleep_ms(25);
	}
	if (kr != KERN_SUCCESS) {
		say("iris: no memory for %u KB (%llu MB in use)\n", bytes >> 10, dma_total >> 20);
		kfree_type(struct iris_dma, dma);
		return NULL;
	}
	dma->bytes = bytes;
	hakios_cache_flush(dma->va, dma->va + bytes);
	dma->iova = qcom_iris_iova_alloc(&addresses, bytes, 0x4000);
	if (dma->iova == 0 || !map(dma->iova, dma->va, bytes)) {
		if (dma->iova != 0) {
			(void)map(dma->iova, 0, bytes);
			(void)qcom_iris_iova_free(&addresses, dma->iova, bytes);
		}
		kmem_free(kernel_map, dma->va, bytes);
		kfree_type(struct iris_dma, dma);
		return NULL;
	}
	dma_total += bytes;
	return dma;
}

static void
dma_free_now(struct iris_dma *dma)
{
	(void)map(dma->iova, 0, dma->bytes);
	(void)qcom_iris_iova_free(&addresses, dma->iova, dma->bytes);
	kmem_free(kernel_map, dma->va, dma->bytes);
	dma_total -= dma->bytes;
	kfree_type(struct iris_dma, dma);
}

bool
iris_unit_trusted(void)
{
	return iris_core.state == QcomIrisCoreInit && !distrusted;
}

void
iris_dma_free(struct iris_dma *dma)
{
	if (dma == NULL) {
		return;
	}
	if (iris_core.powered && !iris_unit_trusted()) {
		dma->next = kept;
		kept = dma;
		return;
	}
	dma_free_now(dma);
}

static void
kept_free(void)
{
	while (kept != NULL) {
		struct iris_dma *dma = kept;

		kept = dma->next;
		dma_free_now(dma);
	}
}

/* the match group a stream has, or the highest free one (refused: 2 in S2CR), as the other drivers take theirs */
static uint32_t
stream_group(uint32_t groups, uint32_t id)
{
	for (uint32_t n = 0; n < groups; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n));

		if ((smr >> 31) != 0 && ((smr ^ id) & ~(smr >> 16) & 0x7fff) == 0) {
			/* (one that covers more than this stream is not ours to turn) */
			return (smr >> 16 & 0x7fff) == 0 ? n : groups;
		}
	}
	for (uint32_t n = groups; n-- > 6;) {
		if (rd(smmu + SMMU_SMR(n)) == 0 && (rd(smmu + SMMU_S2CR(n)) >> 16 & 3) == 2) {
			return n;
		}
	}
	return groups;
}

static void
streams_give_back(void)
{
	uint32_t shared;

	lck_mtx_lock(&hakios_smmu_lock);
	for (unsigned i = 0; i < 4; i++) {
		if (stream[i].taken) {
			wr(smmu + SMMU_SMR(stream[i].group), 0);
			wr(smmu + SMMU_S2CR(stream[i].group), 2u << 16);
			stream[i].taken = false;
		}
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	for (unsigned i = 0; i < 2; i++) {
		if (gigabytes[i]) {
			(void)hakios_touch_smmu_share_gigabyte(1 + i, 0, &shared);
			gigabytes[i] = false;
		}
	}
}

/* the unit's four streams to the touch screen's bank, its own tables under it; not on the phone's own thread: up to 30 s */
static bool
streams_take(void)
{
	uint32_t groups;
	bool all = true;

	for (unsigned i = 0; i < 2; i++) {
		for (unsigned tries = 0; tries < 300 && !gigabytes[i]; tries++) {
			gigabytes[i] = hakios_touch_smmu_share_gigabyte(1 + i, kvtophys(level2) + 4096u * i, &bank);
			if (!gigabytes[i]) {
				sleep_ms(100);
			}
		}
		if (!gigabytes[i]) {
			say("iris: gigabyte %u of the touch screen's SMMU bank not to be had after 30 s\n", 1 + i);
			streams_give_back();
			return false;
		}
	}
	bank_registers = ml_io_map(SMMU_PHYS + (SMMU_BANK_PAGES + bank) * 0x1000UL, 0x1000);
	lck_mtx_lock(&hakios_smmu_lock);
	groups = rd(smmu + SMMU_IDR0) & 0xff;
	for (unsigned i = 0; i < 4 && all; i++) {
		uint32_t n = stream_group(groups, stream_ids[i]), before[2];

		if (n == groups) {
			say("iris: SMMU: no match group for stream %#x\n", stream_ids[i]);
			all = false;
			break;
		}
		before[0] = rd(smmu + SMMU_SMR(n));
		before[1] = rd(smmu + SMMU_S2CR(n));
		wr(smmu + SMMU_S2CR(n), bank);
		wr(smmu + SMMU_SMR(n), 1u << 31 | stream_ids[i]);
		hakios_barrier();
		stream[i].group = n;
		stream[i].taken = true;
		all = (rd(smmu + SMMU_S2CR(n)) >> 16 & 3) == 0 && (rd(smmu + SMMU_S2CR(n)) & 0xff) == bank;
		say("iris: SMMU: stream %#x in group %u (SMR %#x S2CR %#x before): SMR %#x S2CR %#x%s\n", stream_ids[i], n, before[0], before[1],
		    rd(smmu + SMMU_SMR(n)), rd(smmu + SMMU_S2CR(n)), all ? "" : ": NOT TAKEN");
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	if (!all) {
		streams_give_back();
	}
	return all;
}

/* ---- the firmware ------------------------------------------------------------------------------------------------ */

static int
pas(uint64_t call, uint64_t arguments, uint64_t second, uint64_t third, uint64_t *answer)
{
	*answer = 0;
	return hakios_scm_call(SCM_64 | SCM_SIP | call, arguments, QCOM_IRIS_PAS_ID, second, third, answer);
}

static void
firmware_unload(__unused void *context)
{
	uint64_t answer;
	int status = pas(SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, 0, 0, &answer);

	if (status != 0 || answer != 0) {
		say("iris: TrustZone: shutdown: %d (%#llx)\n", status, answer);
	}
}

/* [to, to + bytes) from `from', what is past `have' zero: whole aligned words, for the mapping is not the caches' */
static void
carveout_fill(volatile uint8_t *to, const uint8_t *from, uint32_t have, uint32_t bytes)
{
	uint32_t i = 0;

	while (i < bytes) {
		if (((uintptr_t)(to + i) & 7) == 0 && bytes - i >= 8 && (i + 8 <= have || i >= have)) {
			uint64_t word = 0;

			if (i < have) {
				memcpy(&word, from + i, 8);
			}
			*(volatile uint64_t *)(to + i) = word;
			i += 8;
		} else {
			to[i] = i < have ? from[i] : 0;
			i++;
		}
	}
}

/*
 * Linux's iris_fw_load(): the header and the hashes checked by TrustZone, the segments put where it was told, authenticated and
 * started; then what of the unit's address space is whose (qcom_scm_mem_protect_video_var). 0 or a negative errno.
 */
static int
firmware_load(__unused void *context)
{
	struct iris_firmware fw;
	const char *wrong = iris_firmware_parse(firmware, firmware_size, IRIS_CARVEOUT, IRIS_CARVEOUT_SIZE, &fw);
	vm_offset_t metadata = 0;
	vm_size_t metadata_size;
	volatile uint8_t *memory;
	uint64_t answer, began = iris_now_ms();
	int status;

	if (wrong != NULL) {
		say("iris: %s: %s\n", IRIS_FIRMWARE, wrong);
		return -ENOEXEC;
	}
	status = pas(SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, 0, 0, &answer);
	if (status != 0 || answer == 0) {
		say("iris: TrustZone does not take a video decoder's firmware (%d, %#llx)\n", status, answer);
		return -ENOTSUP;
	}
	metadata_size = round_page((vm_size_t)fw.header_bytes + fw.hash_bytes);
	if (kmem_alloc_contig(kernel_map, &metadata, metadata_size, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("iris: no memory for the firmware's hashes\n");
		return -ENOMEM;
	}
	memcpy((void *)metadata, firmware, fw.header_bytes);
	memcpy((void *)(metadata + fw.header_bytes), firmware + fw.hash_offset, fw.hash_bytes);
	hakios_cache_flush(metadata, metadata + metadata_size);

	/* what a kernel before this one may have left there is given up first: its memory is closed to us until then */
	status = pas(SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, 0, 0, &answer);
	status = pas(SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, kvtophys(metadata), 0, &answer);
	if (status != 0 || answer != 0) {
		say("iris: TrustZone: the firmware's header refused: %d (%#llx)\n", status, answer);
		goto refused;
	}
	if (fw.relocatable) {
		status = pas(SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, IRIS_CARVEOUT, fw.span, &answer);
		if (status != 0 || answer != 0) {
			say("iris: TrustZone: the firmware's memory refused: %d (%#llx)\n", status, answer);
			goto refused;
		}
	}
	memory = (volatile uint8_t *)ml_io_map_unmappable(IRIS_CARVEOUT, IRIS_CARVEOUT_SIZE, VM_WIMG_WCOMB);
	if (memory == NULL) {
		goto refused;
	}
	for (uint32_t i = 0; i < fw.count; i++) {
		carveout_fill(memory + fw.segment[i].at, firmware + fw.segment[i].file, fw.segment[i].file_bytes, fw.segment[i].bytes);
	}
	hakios_barrier();
	ml_io_unmap((vm_offset_t)memory, IRIS_CARVEOUT_SIZE);           /* (TrustZone closes it to us: no stray read of ours then) */
	status = pas(SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, 0, 0, &answer);
	if (status != 0 || answer != 0) {
		say("iris: TrustZone: the firmware not authenticated: %d (%#llx)\n", status, answer);
		goto refused;
	}
	/* svc 0xc, cmd 8: (region, begin, begin of the next one's, size). 1: secure and not pixels, 5: ours (Linux tz_cp_config_vpu4) */
	status = hakios_scm_call4(SCM_64 | SCM_SIP | SCM_CALL(0xc, 8), 4, 1, 0, 0x01000000, 0x24800000, &answer);
	if (status == 0) {
		status = hakios_scm_call4(SCM_64 | SCM_SIP | SCM_CALL(0xc, 8), 4, 5, 0, 0x25800000, 0xda400000, &answer);
	}
	if (status != 0) {
		say("iris: TrustZone: the address space not divided: %d (%#llx)\n", status, answer);
		goto refused;
	}
	kmem_free(kernel_map, metadata, metadata_size);
	say("iris: firmware loaded: %u segments, %u KB%s, %llu ms\n", fw.count, fw.span >> 10, fw.relocatable ? ", relocatable" : "",
	    iris_now_ms() - began);
	return 0;
refused:
	firmware_unload(NULL);
	kmem_free(kernel_map, metadata, metadata_size);
	return -EIO;
}

/* qcom_scm_set_remote_state: the unit's processor allowed to run (after a power collapse), or not */
static int
remote_state(__unused void *context, bool resume)
{
	uint64_t answer = 0;
	int status = hakios_scm_call(SCM_64 | SCM_SIP | SCM_CALL(1, 0xa), 2, resume ? 1 : 0, 0, 0, &answer);

	if (status != 0 || answer != 0) {
		say("iris: TrustZone: remote state %u: %d (%#llx)\n", resume, status, answer);
		return -EIO;
	}
	return 0;
}

/* ---- power ------------------------------------------------------------------------------------------------------- */

static int
controller_on(__unused void *context)
{
	if (!rails(true)) {
		return -EIO;
	}
	if (!bus(true)) {
		return -EIO;
	}
	if (!kaanapali_video_cc_configure(&clock_io, &clocks) || !kaanapali_video_cc_controller_on(&clock_io, &clocks)) {
		say("iris: clocks: step %u failed (%#x)\n", clocks.failed_step, clocks.failed_value);
		kaanapali_video_cc_unconfigure(&clock_io, &clocks);
		(void)bus(false);
		return -EIO;
	}
	return 0;
}

static int
hardware_on(__unused void *context)
{
	/* (the controller's clocks run: its fuses say which of the pipes' power domains there are) */
	if (!kaanapali_video_cc_hardware_on(&clock_io, &clocks, rd(vpu + 0xb0008))) {
		say("iris: power: step %u failed (%#x)\n", clocks.failed_step, clocks.failed_value);
		return -EIO;
	}
	return 0;
}

static int
hardware_mode(__unused void *context)
{
	kaanapali_iris_vpu4x_prepare_hwmode(&iris_core.vpu);
	return kaanapali_video_cc_hardware_mode(&clock_io, &clocks, true) ? 0 : -EIO;
}

static void
software_mode(__unused void *context)
{
	(void)kaanapali_video_cc_hardware_mode(&clock_io, &clocks, false);
}

static void
hardware_off(__unused void *context)
{
	kaanapali_video_cc_hardware_off(&clock_io, &clocks);
}

static void
controller_off(__unused void *context)
{
	kaanapali_video_cc_controller_off(&clock_io, &clocks);
	kaanapali_video_cc_unconfigure(&clock_io, &clocks);
	(void)bus(false);
	(void)rails(false);
}

/* ---- the interrupt, and the core's waits and timers -------------------------------------------------------------- */

static void
interrupt(__unused void *context, uint32_t intid)
{
	gic_v3_spi_mask(intid);         /* (its line stays up until the unit is told: iris_core.c's qcom_iris_core_thread) */
	interrupt_pending = true;
	iris_interrupts++;
	wakeup(&interrupt_pending);
}

static void
interrupt_on(__unused void *context)
{
	if (interrupt_attached) {
		gic_v3_spi_unmask(IRIS_INTID);
	}
}

static void
interrupt_off(__unused void *context)
{
	if (interrupt_attached) {
		gic_v3_spi_mask(IRIS_INTID);
	}
}

/* what the unit has said, taken in: its sessions' callbacks run from here */
static void
take_in(void)
{
	interrupt_pending = false;
	if (iris_core.powered && qcom_iris_core_thread(&iris_core) && iris_core.powered) {
		interrupt_on(NULL);
	}
}

void
iris_unit_wait(unsigned ms)
{
	struct timespec time = { 0, (long)MIN(ms, IRIS_TICK_MS) * 1000000 };

	take_in();
	if (ms == 0) {
		return;
	}
	if (!interrupt_pending) {
		(void)msleep(&interrupt_pending, &iris_lock, PZERO, "iris", &time);
	}
	take_in();
}

static bool
wait_init(__unused void *context, unsigned milliseconds)
{
	uint64_t until = iris_now_ms() + milliseconds;

	while (!init_answered && iris_core.state == QcomIrisCoreInit && iris_now_ms() < until) {
		iris_unit_wait(IRIS_TICK_MS);
	}
	return init_answered;
}

static void
signal_init(__unused void *context)
{
	init_answered = true;
}

static void
schedule_recovery(__unused void *context, unsigned milliseconds)
{
	recover_at = iris_now_ms() + milliseconds;
}

static void
schedule_suspend(__unused void *context, unsigned milliseconds)
{
	suspend_at = iris_now_ms() + milliseconds;
}

static uint64_t
core_now(__unused void *context)
{
	return iris_now_ms();
}

static void
core_log(__unused void *context, const char *text)
{
	static unsigned lines;
	size_t length = strnlen(text, 200);

	while (length > 0 && (text[length - 1] == '\n' || text[length - 1] == '\r')) {
		length--;
	}
	if (length != 0 && ++lines <= 400) {            /* (a firmware that never stops talking does not fill the log) */
		say("iris: %s%.*s\n", strncmp(text, "iris:", 5) == 0 ? "core: " : "firmware: ", (int)length, text);
	}
}

/* everything there is to see of a unit that does not do what it should; only while it has power */
static void
say_state(const char *when)
{
	char words[161];
	const volatile char *last = (const volatile char *)uc + QCOM_IRIS_QUEUE_BYTES + 4;
	unsigned n = 0;

	say("iris: %s: control %#x, interrupt %#x, processor %#x, core power %#x, %llu interrupts\n", when, rd(vpu + 0xa004c),
	    rd(vpu + 0xb000c), rd(vpu + 0xc0010), rd(vpu + 0xb0080), iris_interrupts);
	if (bank_registers != 0) {
		say("iris: %s: SMMU: bank FSR %#x FAR %#x%08x FSYNR0 %#x; global FSR %#x, FSYNR1 %#x\n", when,
		    rd(bank_registers + SMMU_CB_FSR), rd(bank_registers + SMMU_CB_FAR + 4), rd(bank_registers + SMMU_CB_FAR),
		    rd(bank_registers + SMMU_CB_FSYNR0), rd(smmu + SMMU_SGFSR), rd(smmu + SMMU_SGFSYNR1));
	}
	while (n < sizeof(words) - 1 && last[n] >= ' ' && last[n] < 127) {
		words[n] = last[n];
		n++;
	}
	words[n] = 0;
	say("iris: %s: the firmware's last words: \"%s\"\n", when, words);
}

static void
boot_failed(__unused void *context, uint32_t status)
{
	say("iris: the firmware did not start (control status %#x)\n", status);
	say_state("no start");
}

static const struct qcom_iris_core_ops core_ops = {
	.power_on_controller = controller_on, .power_on_hardware = hardware_on, .set_hwmode = hardware_mode,
	.power_off_hardware = hardware_off, .power_off_controller = controller_off,
	.load_firmware = firmware_load, .unload_firmware = firmware_unload, .set_remote_state = remote_state,
	.enable_irq = interrupt_on, .disable_irq = interrupt_off,
	.wait_init = wait_init, .signal_init = signal_init,
	.schedule_recovery = schedule_recovery, .schedule_suspend = schedule_suspend, .now_ms = core_now, .log = core_log,
};

/* ---- the unit's life --------------------------------------------------------------------------------------------- */

void
iris_unit_stop(void)
{
	qcom_iris_core_deinit(&iris_core);
	/* nothing is left in the unit of any session: a close has nothing to ask it for */
	for (unsigned i = 0; i < QcomIrisMaxSessions; i++) {
		if (iris_core.sessions[i] != NULL) {
			iris_core.sessions[i]->state = QcomIrisDeinit;
		}
	}
	distrusted = false;
	recover_at = suspend_at = 0;
	kept_free();
}

void
iris_unit_distrust(const char *why)
{
	if (!distrusted) {
		say("iris: %s: the unit is stopped\n", why);
	}
	distrusted = true;
	recover_at = recover_at != 0 ? recover_at : iris_now_ms();
}

static void
count_failure(void)
{
	if (++failures >= IRIS_TRIES) {
		given_up = true;
		say("iris: %u failures: the unit is left alone for the rest of this run\n", failures);
	}
}

int
iris_unit_start(void)
{
	uint64_t until = iris_now_ms() + 5000;
	int result;

	while (starting) {
		if (iris_now_ms() >= until) {
			return EBUSY;
		}
		iris_unit_wait(IRIS_TICK_MS);
	}
	if (given_up) {
		return ENXIO;
	}
	if (iris_unit_trusted()) {
		return 0;
	}
	starting = true;
	iris_unit_stop();
	init_answered = false;
	(void)qcom_iris_core_get(&iris_core);
	result = -qcom_iris_core_init(&iris_core);
	qcom_iris_core_put(&iris_core);
	if (result != 0) {
		say("iris: not started: error %d\n", result);
		if (iris_core.powered) {
			say_state("no answer");
		}
		iris_unit_stop();
		count_failure();
	}
	starting = false;
	wakeup(&interrupt_pending);
	return result;
}

void
iris_unit_work(bool in_use)
{
	uint64_t now = iris_now_ms();

	take_in();
	if (starting) {
		return;
	}
	if (recover_at != 0 && now >= recover_at) {
		iris_recoveries++;
		say("iris: recovery %u: the unit off, its sessions failed (last error %#x)\n", iris_recoveries, iris_core.last_error);
		if (iris_core.powered) {
			say_state("before recovery");
		}
		for (unsigned i = 0; i < QcomIrisMaxSessions; i++) {
			if (iris_core.sessions[i] != NULL) {
				qcom_iris_session_fail(iris_core.sessions[i], iris_core.last_error);
			}
		}
		iris_unit_stop();
		count_failure();
		return;
	}
	if (suspend_at != 0 && now >= suspend_at) {
		suspend_at = 0;
		qcom_iris_core_autosuspend(&iris_core);
	}
	if (in_use || !iris_core.powered) {
		idle_since = 0;
	} else if (idle_since == 0) {
		idle_since = now;
	} else if (now - idle_since > IRIS_IDLE_OFF_MS) {
		/* (nobody uses it, and it would not collapse by itself) */
		idle_since = 0;
		iris_unit_stop();
	}
}

/* ---- the first look ---------------------------------------------------------------------------------------------- */

/* the registers mapped, the streams and the queues' memory given to the unit: once */
static bool
claim(void)
{
	static const struct qcom_iris_vpu_io vpu_io = {
		.read = vpu_read, .write = vpu_write, .delay_us = unit_delay, .software_mode = software_mode, .boot_failed = boot_failed,
	};
	struct qcom_iris_queues queues;

	vpu = ml_io_map(KAANAPALI_IRIS_BASE, KAANAPALI_IRIS_SIZE);
	gcc = ml_io_map(KAANAPALI_GCC_BASE, KAANAPALI_GCC_SIZE);
	videocc = ml_io_map(KAANAPALI_VIDEO_CC_BASE, KAANAPALI_VIDEO_CC_SIZE);
	rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
	smmu = ml_io_map(SMMU_PHYS, 0x2000);
	cmd_db = (const struct cmd_db_header *)ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);       /* memory, not registers */
	if (vpu == 0 || gcc == 0 || videocc == 0 || rsc == 0 || smmu == 0 || !hakios_cmd_db_valid(cmd_db)) {
		say("iris: its registers or the command database cannot be mapped\n");
		return false;
	}
	if (kmem_alloc(kernel_map, &level2, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	hakios_cache_clean(level2, level2 + PAGE_SIZE);
	qcom_iris_iova_init(&addresses, IRIS_IOVA, IRIS_IOVA_END);
	if (!streams_take()) {
		return false;
	}
	uc_iova = qcom_iris_iova_alloc(&addresses, IRIS_UC_BYTES, 1u << 20);
	if (uc_iova == 0 || qcom_iris_uc_region_size() > IRIS_UC_BYTES || !map(uc_iova, uc_cached, IRIS_UC_BYTES)) {
		say("iris: the queues' memory cannot be mapped\n");
		streams_give_back();
		return false;
	}
	queues.base = uc;
	queues.device_addr = uc_iova;
	qcom_iris_core_setup(&iris_core, &core_ops, &vpu_io, &queues, (volatile uint32_t *)(uc + QCOM_IRIS_QUEUE_BYTES),
	    (uint32_t)(uc_iova + QCOM_IRIS_QUEUE_BYTES), IRIS_PIPES);
	iris_core.debug_level = debug_kinds;
	interrupt_attached = gic_v3_spi_attach(IRIS_INTID, false, interrupt, NULL) == KERN_SUCCESS;
	if (interrupt_attached) {
		gic_v3_spi_mask(IRIS_INTID);
	} else {
		say("iris: interrupt %u not to be had: the unit is asked every %u ms instead\n", IRIS_INTID, IRIS_TICK_MS);
	}
	return true;
}

static void
iris_thread(__unused void *argument, __unused wait_result_t why)
{
	uint64_t began;
	int result;

	thread_set_thread_name(current_thread(), "hakios-iris");
	for (uint32_t s = 0; s < delay_s; s++) {
		sleep_ms(1000);
	}
	firmware = hakios_nw_fw_file("fw", IRIS_FIRMWARE, &firmware_size, NULL);
	if (firmware == NULL) {
		say("iris: no firmware (fw/%s in a RAM image, or /hakios/fw/%s): nothing is touched\n", IRIS_FIRMWARE, IRIS_FIRMWARE);
		return;
	}
	if (!claim()) {
		say("iris: NOT AVAILABLE in this run\n");
		return;
	}
	began = iris_now_ms();
	lck_mtx_lock(&iris_lock);
	result = iris_unit_start();
	if (result == 0) {
		for (int i = 0; i < 20 && iris_core.version[0] == 0; i++) {
			iris_unit_wait(IRIS_TICK_MS);           /* (its version comes in a message of its own) */
		}
		say("iris: SYS_INIT answered after %llu ms: hardware %#x, fuses %#x, core power %#x, %llu interrupts, firmware \"%s\"\n",
		    iris_now_ms() - began, rd(vpu + 0xb0000), rd(vpu + 0xb0008), rd(vpu + 0xb0080), iris_interrupts, iris_core.version);
		if (iris_interrupts == 0) {
			say("iris: ... without one interrupt: answers are only found by looking every %u ms\n", IRIS_TICK_MS);
		}
	}
	iris_unit_stop();
	lck_mtx_unlock(&iris_lock);
	say("iris: the unit is off again: %s\n", result == 0 ? "IT WORKS" : "IT DOES NOT WORK");
	if (level < 2 || result != 0) {
		if (interrupt_attached) {
			gic_v3_spi_detach(IRIS_INTID);
			interrupt_attached = false;
		}
		streams_give_back();
		return;
	}
	if (!iris_device_make()) {
		return;
	}
	lck_mtx_lock(&iris_lock);
	for (;;) {
		unsigned sessions = iris_device_work();

		iris_unit_work(sessions != 0);
		if (iris_core.powered) {
			iris_unit_wait(IRIS_TICK_MS);
		} else {
			struct timespec time = { 1, 0 };

			(void)msleep(&interrupt_pending, &iris_lock, PZERO, "irisidle", &time);
		}
	}
}

void hakios_iris_init(void);

void
hakios_iris_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("iris", &level, sizeof(level)) || level == 0) {
		level = 0;
		return;
	}
	if (!hakios_board_named("pandora")) {
		say("iris: disabled: only the pandora board's addresses are known (iris=%u)\n", level);
		return;
	}
	(void)PE_parse_boot_argn("iris_delay", &delay_s, sizeof(delay_s));
	(void)PE_parse_boot_argn("iris_kbps", &bus_kbps, sizeof(bus_kbps));
	(void)PE_parse_boot_argn("iris_rail_idle", &rail_idle, sizeof(rail_idle));
	(void)PE_parse_boot_argn("iris_debug", &debug_kinds, sizeof(debug_kinds));
	delay_s = MIN(delay_s, 600);
	/* (in one piece while memory still is; the unit's queues are written past the caches: this one page of the kernel's stays unused) */
	if (kmem_alloc_contig(kernel_map, &uc_cached, IRIS_UC_BYTES, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("iris: no 4 MB in one piece for the queues\n");
		return;
	}
	hakios_cache_flush(uc_cached, uc_cached + IRIS_UC_BYTES);
	uc = (volatile uint8_t *)ml_io_map_wcomb(kvtophys(uc_cached), IRIS_UC_BYTES);
	if (uc == NULL) {
		return;
	}
	say("iris: level %u, first look in %u s\n", level, delay_s);
	if (kernel_thread_start(iris_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
