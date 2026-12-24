/*
 * SM8845 CPU performance over SCMI.
 * Transport adapted from hakios-sm8845 (805567b), macan power driver.
 * The firmware owns the clocks and its own (LMh) limits; it clamps every level asked for to them.
 *
 *   scmi_perf=1   the levels and limits are logged, nothing changed (thermal=2 is given no domain)
 *   scmi_perf=2   (popsicle, 2026-11-25: it was the raising of 3) the prime cores' domain, the last, is never faster than
 *                 SCMI_PRIME_KHZ and is slowed further by its cores' load and by the thermal guard (board/thermal.c); the
 *                 others stay at the level found, nothing is ever raised above the level found, thermal=2 is given no
 *                 domain. At the run's end the domain is back at the level found.
 *   scmi_perf=3   each domain is also asked for its highest level (the UI is drawn by the CPUs);
 *                 the level it was found at stays the floor that thermal=2 holds it back to
 *   scmi_raw=1    (with scmi_perf=3) a domain whose levels the firmware does not index is asked for the top of its
 *                 limits as well (popsicle's PDP, SM8850: to be seen with scmi_perf=1), put back at the run's end,
 *                 and never the thermal limiter's
 *
 * Each domain's attributes (PERFORMANCE_DOMAIN_ATTRIBUTES) are logged: whether this agent may set its
 * level and its limits, whether it has fast channels, its sustained frequency.
 *
 * board/thermal.c uses hakios_scmi_perf_domain() and hakios_scmi_perf_set() when the SoC has no EPSS.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include "kernel.h"
#include "cache.h"
#include "board.h"
#include "log.h"
#include <sys/systm.h>
#include <sys/param.h>
#include "gov_ease.h"
#include "prime_rest.h"
#include "ddr_follow.h"

#define SCMI_SHMEM_SIZE 0x80UL
#define SCMI_MAILBOX_SIZE 0x1000UL
#define SCMI_WORDS        ((SCMI_SHMEM_SIZE - 0x1c) / 4)
#define SCMI_PERF               0x13
#define SCMI_VERSION            0x0
#define SCMI_ATTRIBUTES         0x1
#define SCMI_PERF_DOMAIN_ATTRIBUTES 0x3
#define SCMI_PERF_DESCRIBE_LEVELS 0x4
#define SCMI_PERF_LIMITS_SET    0x5
#define SCMI_PERF_LIMITS_GET    0x6
#define SCMI_PERF_LEVEL_SET     0x7
#define SCMI_PERF_LEVEL_GET     0x8
#define SCMI_PERF_DESCRIBE_FASTCHANNEL 0xb
#define SCMI_DOMAINS_MAX  4
#define SCMI_LEVELS_MAX   40
#define SCMI_PRIME_KHZ    2900000               /* (scmi_perf=2) the prime cores' most */
/*
 * (2026-12-07, owner: smoother/faster is the priority) scmi_perf=2 also governs the OTHER domains (popsicle: domain 0, the
 * six main cores, which every boot so far left at the 1.67 GHz UEFI leaves them at): never below the level found, up to
 * SCMI_MAIN_KHZ by their busiest core's load (at SCMI_MAIN_JUMP percent busy straight to the top), less 200 MHz a step of
 * the thermal guard. Boot-arg scmi_main=0: left at the level found, as before; scmi_main=KHZ: another most.
 */
#define SCMI_MAIN_KHZ     3033600
#define SCMI_MAIN_JUMP    60
static uint32_t scmi_limit_top[SCMI_DOMAINS_MAX];       /* each domain's limits' top, as found */
static uint32_t scmi_main_khz = SCMI_MAIN_KHZ;
/*
 * (2026-12-07, heat) The prime cores' firmware takes no level asked for (LEVEL_SET answers 0, LEVEL_GET stays 28 = 4.4 GHz),
 * and under a full load they made a hot spot of 100 C within two seconds (dd4-120's start-up, 48 -> 98 -> 101 C), parked,
 * cooled to 66 in a second, given back, 101 again. So their domain is also given a ceiling through PERFORMANCE_LIMITS_SET
 * (the range's top; the floor its own): SCMI_PRIME_LIMIT_KHZ less 300 MHz a step of the thermal guard. Boot-arg
 * scmi_prime_max=KHZ another, 0: no limits sent (as before). At the run's end the range is given back whole.
 */
#define SCMI_PRIME_LIMIT_KHZ    3800000
static uint32_t scmi_prime_limit_khz = SCMI_PRIME_LIMIT_KHZ;
static uint32_t scmi_limit_now[SCMI_DOMAINS_MAX];       /* the range's top as we last set it (0: never set) */
static uint32_t scmi_limit_floor[SCMI_DOMAINS_MAX];     /* the range's bottom, as found */

static vm_offset_t scmi_shmem, scmi_mailbox;
static uint32_t scmi_token, scmi_doorbell;
static unsigned scmi_domains;                   /* domains with their level, limits and level indexing known */
static unsigned scmi_handed;                    /* of those, the ones thermal=2 may set: scmi_perf=2's, once raised */
static uint32_t scmi_found[SCMI_DOMAINS_MAX], scmi_top[SCMI_DOMAINS_MAX], scmi_now[SCMI_DOMAINS_MAX];
static uint32_t scmi_floor[SCMI_DOMAINS_MAX];   /* the level found, or the firmware's lowest if that is higher */
/*
 * (2026-12-14, heat) The prime cores' firmware answers LEVEL_SET with 0 and stays at level 28 (4.6 GHz) whatever is asked: the
 * governor's own line says "at level 1 (883200 kHz; the firmware says 28)", cputop measures 4363 MHz on a still screen, and
 * the two cores are where the 94-100 C peaks are. SCMI's other way to ask, the one Linux's scmi-cpufreq takes when a domain
 * has them (attributes bit 27, set on both domains here): a fast channel, a word in the firmware's memory the level is
 * written into (PERFORMANCE_DESCRIBE_FASTCHANNEL: its address, size and doorbell). Described for every domain that has
 * them, and used for the level of the prime cores' (scmi_fc=0: never; scmi_fc=2: every domain's).
 */
static volatile uint32_t *scmi_fc_level[SCMI_DOMAINS_MAX];     /* LEVEL_SET's fast channel, mapped; NULL: none */
static volatile uint8_t *scmi_fc_bell[SCMI_DOMAINS_MAX];       /* its doorbell, mapped; NULL: none */
static uint64_t scmi_fc_bell_set[SCMI_DOMAINS_MAX], scmi_fc_bell_keep[SCMI_DOMAINS_MAX];
static uint32_t scmi_fc_bell_width[SCMI_DOMAINS_MAX];          /* 1, 2, 4 or 8 bytes */
static uint32_t scmi_fc_mode = 1;
static unsigned scmi_fc_said;
/* (scmi_raw=1) the domains of levels not indexed that are raised to the top of their limits: which, as found, the top, now */
static unsigned scmi_raw_count;
static uint32_t scmi_raw_domain[SCMI_DOMAINS_MAX], scmi_raw_found[SCMI_DOMAINS_MAX], scmi_raw_top[SCMI_DOMAINS_MAX];
static uint32_t scmi_raw_now[SCMI_DOMAINS_MAX];
static LCK_GRP_DECLARE(scmi_lock_group, "hakios-scmi-perf");
static LCK_MTX_DECLARE(scmi_lock, &scmi_lock_group);   /* one message on the channel at a time */

static volatile uint32_t *
scmi_word(unsigned offset)
{
	return (volatile uint32_t *)(scmi_shmem + offset);
}

static void
scmi_ring(void)
{
	hakios_barrier();
	*(volatile uint32_t *)(scmi_mailbox + scmi_doorbell) = 1;
	hakios_barrier();
}

/*
 * One SCMI message of the performance protocol. Returns the SCMI status (0: success), or -100 and
 * below when the channel did not answer; `out` gets the answer's words after the status. -100: nothing
 * was sent (the channel was not free); -101 and below: sent, and the answer not there or not readable.
 */
static int
scmi_query(uint32_t message, const uint32_t *in, unsigned nin, uint32_t *out, unsigned nout, unsigned *nanswer)
{
	uint32_t header, length;
	unsigned i, words;

	for (i = 0; i < 1000 && !(*scmi_word(0x4) & 1); i++) {
		delay_for_interval(10, NSEC_PER_USEC);
	}
	if (nin > SCMI_WORDS || !(*scmi_word(0x4) & 1)) {
		return -100;
	}
	header = ((++scmi_token & 0x3ff) << 18) | (SCMI_PERF << 10) | message;
	*scmi_word(0x10) = 0;
	*scmi_word(0x14) = 4 + 4 * nin;
	*scmi_word(0x18) = header;
	for (i = 0; i < nin; i++) {
		*scmi_word(0x1c + 4 * i) = in[i];
	}
	hakios_barrier();
	*scmi_word(0x4) = 0;
	scmi_ring();
	for (i = 0; i < 5000 && !(*scmi_word(0x4) & 1); i++) {
		delay_for_interval(10, NSEC_PER_USEC);
	}
	if (!(*scmi_word(0x4) & 1)) {
		return -101;
	}
	if (*scmi_word(0x4) & 2) {
		return -102;
	}
	if (*scmi_word(0x18) != header) {
		return -103;
	}
	length = *scmi_word(0x14);
	if (length < 8 || length > SCMI_SHMEM_SIZE - 0x18 || (length & 3)) {
		return -104;
	}
	words = (length - 8) / 4;
	for (i = 0; i < nout && i < words; i++) {
		out[i] = *scmi_word(0x20 + 4 * i);
	}
	if (nanswer != NULL) {
		*nanswer = words;
	}
	return (int)*scmi_word(0x1c);
}

void hakios_scmi_perf_init(void);
int hakios_scmi_perf_domain(unsigned domain, uint32_t *found, uint32_t *top);
int hakios_scmi_perf_set(unsigned domain, uint32_t level);
static int scmi_set(unsigned domain, uint32_t level);

/*
 * A domain's levels (PERFORMANCE_DESCRIBE_LEVELS, asking only): each one's frequency in kHz by level index (0: not known),
 * and its power as the firmware states it, for the log. With level indexing an entry is five words: level, power cost,
 * latency, indicative frequency, index. Returns how many are known.
 */
static uint32_t scmi_khz[SCMI_DOMAINS_MAX][SCMI_LEVELS_MAX];

static unsigned
scmi_levels(uint32_t domain)
{
	uint32_t answer[SCMI_WORDS], known = 0;
	unsigned words;

	for (uint32_t skip = 0, asked = 0; skip < SCMI_LEVELS_MAX && asked < SCMI_LEVELS_MAX; asked++) {
		uint32_t in[2] = { domain, skip }, n, left;

		if (scmi_query(SCMI_PERF_DESCRIBE_LEVELS, in, 2, answer, SCMI_WORDS, &words) != 0 || words < 1) {
			break;
		}
		n = answer[0] & 0xfff;
		left = answer[0] >> 16;
		if (n == 0 || 1 + 5 * n > words) {
			break;
		}
		for (uint32_t i = 0; i < n; i++) {
			const uint32_t *e = &answer[1 + 5 * i];

			if (e[4] < SCMI_LEVELS_MAX) {
				scmi_khz[domain][e[4]] = e[3];
				known++;
			}
			hakios_say("scmi-perf: domain %u level %u: %u kHz, power %u (value %u)\n", domain, e[4], e[3], e[1], e[0]);
		}
		skip += n;
		if (left == 0) {
			break;
		}
	}
	return known;
}

static void scmi_govern_start(void);

/*
 * LEVEL_SET's fast channel for the domain (PERFORMANCE_DESCRIBE_FASTCHANNEL, SCMI 3.x: attributes -- bit 0 a doorbell,
 * bits 2:1 its width --, the rate limit, the channel's address and size, the doorbell's address, set and preserve masks),
 * mapped if it is a 4-byte channel at a sane address. Only described and mapped here: written by scmi_set().
 */
static void
scmi_fastchannel(uint32_t domain)
{
	uint32_t in[2] = { domain, SCMI_PERF_LEVEL_SET }, a[11] = { 0 };
	uint64_t addr, bell, page;
	unsigned words = 0;
	int status;

	(void)PE_parse_boot_argn("scmi_fc", &scmi_fc_mode, sizeof(scmi_fc_mode));
	status = scmi_query(SCMI_PERF_DESCRIBE_FASTCHANNEL, in, 2, a, 11, &words);
	addr = (uint64_t)a[3] << 32 | a[2];
	bell = (uint64_t)a[6] << 32 | a[5];
	hakios_say("scmi-perf: domain %u: LEVEL_SET fast channel: status %d, %u words: attributes %#x, rate limit %u us, at %#llx, "
	    "%u bytes, doorbell %#llx set %#llx keep %#llx\n", domain, status, words, a[0], a[1], addr, a[4], bell,
	    (uint64_t)a[8] << 32 | a[7], (uint64_t)a[10] << 32 | a[9]);
	if (status != 0 || words < 5 || a[4] != 4 || addr == 0 || (addr & 3) || addr >> 40 != 0 || scmi_fc_mode == 0) {
		return;
	}
	page = addr & ~(uint64_t)PAGE_MASK;
	scmi_fc_level[domain] = (volatile uint32_t *)(ml_io_map(page, PAGE_SIZE) + (addr - page));
	if ((a[0] & 1) && words >= 11 && bell != 0 && bell >> 40 == 0) {
		uint64_t bpage = bell & ~(uint64_t)PAGE_MASK;

		scmi_fc_bell_width[domain] = 1u << ((a[0] >> 1) & 3);
		scmi_fc_bell_set[domain] = (uint64_t)a[8] << 32 | a[7];
		scmi_fc_bell_keep[domain] = (uint64_t)a[10] << 32 | a[9];
		scmi_fc_bell[domain] = (volatile uint8_t *)(ml_io_map(bpage, PAGE_SIZE) + (bell - bpage));
	}
	hakios_say("scmi-perf: domain %u: its fast channel mapped (reads %u now)%s\n", domain, *scmi_fc_level[domain],
	    scmi_fc_bell[domain] != NULL ? ", with a doorbell" : "");
}

/* the level into the domain's fast channel, and its doorbell rung; false when it has none (or it is not to be used) */
static bool
scmi_fc_write(unsigned domain, uint32_t level)
{
	volatile uint8_t *b = scmi_fc_bell[domain];

	if (domain >= SCMI_DOMAINS_MAX || scmi_fc_level[domain] == NULL ||
	    (scmi_fc_mode != 2 && domain != scmi_domains - 1)) {
		return false;
	}
	*scmi_fc_level[domain] = level;
	hakios_barrier();
	if (b != NULL) {
		uint64_t keep = scmi_fc_bell_keep[domain], set = scmi_fc_bell_set[domain];

		switch (scmi_fc_bell_width[domain]) {
		case 1: *b = (uint8_t)((*b & keep) | set); break;
		case 2: *(volatile uint16_t *)b = (uint16_t)((*(volatile uint16_t *)b & keep) | set); break;
		case 4: *(volatile uint32_t *)b = (uint32_t)((*(volatile uint32_t *)b & keep) | set); break;
		default: *(volatile uint64_t *)b = (*(volatile uint64_t *)b & keep) | set; break;
		}
	}
	if (scmi_fc_said < 6) {
		scmi_fc_said++;
		hakios_say("scmi-perf: domain %u: level %u written into its fast channel (it reads %u)\n", domain, level,
		    *scmi_fc_level[domain]);
	}
	return true;
}

void
hakios_scmi_perf_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t version, attributes, enabled = 0, raw = 0;
	unsigned words;

	if (!hakios_board_has(HAKIOS_HAS_CPUFREQ_SCMI) ||
	    !PE_parse_boot_argn("scmi_perf", &enabled, sizeof(enabled)) || enabled < 1 || enabled > 3) {
		return;
	}
	scmi_doorbell = board->scmi_perf.doorbell;
	(void)PE_parse_boot_argn("scmi_raw", &raw, sizeof(raw));
	if (!board->scmi_perf.shmem || !board->scmi_perf.mailbox ||
	    scmi_doorbell > SCMI_MAILBOX_SIZE - sizeof(uint32_t) || (scmi_doorbell & 3)) {
		hakios_say("scmi-perf: invalid channel description\n");
		return;
	}
	scmi_shmem = ml_io_map(board->scmi_perf.shmem, SCMI_SHMEM_SIZE);
	scmi_mailbox = ml_io_map(board->scmi_perf.mailbox, SCMI_MAILBOX_SIZE);
	if (!scmi_shmem || !scmi_mailbox) {
		hakios_say("scmi-perf: cannot map SCMI channel\n");
		return;
	}
	if (scmi_query(SCMI_VERSION, NULL, 0, &version, 1, &words) != 0 || words < 1 ||
	    scmi_query(SCMI_ATTRIBUTES, NULL, 0, &attributes, 1, &words) != 0 || words < 1) {
		hakios_say("scmi-perf: SCMI performance protocol unavailable\n");
		return;
	}

	uint32_t domains = MIN(attributes & 0xffff, SCMI_DOMAINS_MAX);
	hakios_say("scmi-perf: SCMI performance %u.%u, %u domains\n",
	    version >> 16, version & 0xffff, domains);
	for (uint32_t domain = 0; domain < domains; domain++) {
		uint32_t level = 0, limits[2] = { 0, 0 }, attr[4];
		bool have_level, have_limits, indexed = false;

		/* what this agent may do with the domain, as the firmware says (PERFORMANCE_DOMAIN_ATTRIBUTES) */
		if (scmi_query(SCMI_PERF_DOMAIN_ATTRIBUTES, &domain, 1, attr, 4, &words) == 0 && words >= 1) {
			hakios_say("scmi-perf: domain %u attributes %#x: set limits %u, set level %u, fast channels %u, "
			    "level indexing %u, sustained %u kHz at level %u\n", domain, attr[0], attr[0] >> 31, (attr[0] >> 30) & 1,
			    (attr[0] >> 27) & 1, (attr[0] >> 25) & 1, words >= 4 ? attr[2] : 0, words >= 4 ? attr[3] : 0);
			indexed = (attr[0] >> 25) & 1;
		}

		have_level = scmi_query(SCMI_PERF_LEVEL_GET, &domain, 1, &level, 1, &words) == 0 && words >= 1;
		if (have_level) {
			hakios_say("scmi-perf: domain %u current level %u\n", domain, level);
		}
		have_limits = scmi_query(SCMI_PERF_LIMITS_GET, &domain, 1, limits, 2, &words) == 0 && words >= 2;
		if (have_limits) {
			hakios_say("scmi-perf: domain %u limits %u..%u\n", domain, limits[1], limits[0]);
		}
		if (indexed && domain < SCMI_DOMAINS_MAX) {
			(void)scmi_levels(domain);
		}
		if (domain < SCMI_DOMAINS_MAX && (attr[0] >> 27) & 1) {
			scmi_fastchannel(domain);
		}
		/* (scmi_raw=1 with scmi_perf=3) levels not indexed: the top of its limits is asked for below, as it is */
		if (raw != 0 && enabled >= 3 && !indexed && have_level && have_limits && limits[0] > level &&
		    scmi_raw_count < SCMI_DOMAINS_MAX) {
			scmi_raw_domain[scmi_raw_count] = domain;
			scmi_raw_found[scmi_raw_count] = level;
			scmi_raw_now[scmi_raw_count] = level;
			scmi_raw_top[scmi_raw_count] = limits[0];
			scmi_raw_count++;
		}
		/* only a prefix of domains that answered both is handed on: a gap would shift the numbering */
		if (!have_level || !have_limits || domain != scmi_domains || limits[0] < level) {
			continue;
		}
		/*
		 * Without level indexing a level is one of the values the firmware lists (PERFORMANCE_DESCRIBE_LEVELS), not
		 * a step: the top less one, the first that thermal=2 would ask for, is none of them. Such a domain is neither
		 * raised nor handed on, and with it the prefix ends.
		 */
		if (!indexed) {
			hakios_say("scmi-perf: domain %u: its levels are not known to be steps (no level indexing): left as found, "
			    "and not held back by thermal\n", domain);
			continue;
		}
		scmi_found[domain] = scmi_now[domain] = level;
		scmi_top[domain] = limits[0];
		scmi_limit_top[domain] = limits[0];
		scmi_limit_floor[domain] = limits[1];
		scmi_floor[domain] = MAX(level, limits[1]);
		if (enabled == 2) {
			/* (down from the level found only: the firmware's lowest is the floor, the level found the top) */
			scmi_floor[domain] = limits[1];
			scmi_top[domain] = level;
		}
		scmi_domains++;
	}
	if (enabled == 2) {
		scmi_govern_start();
	}
	if (enabled >= 3) {
		for (unsigned domain = 0; domain < scmi_domains; domain++) {
			int status = scmi_set(domain, scmi_top[domain]);
			uint32_t level = 0;

			lck_mtx_lock(&scmi_lock);
			if (scmi_query(SCMI_PERF_LEVEL_GET, &domain, 1, &level, 1, &words) != 0 || words < 1) {
				level = UINT32_MAX;
			}
			lck_mtx_unlock(&scmi_lock);
			hakios_say("scmi-perf: domain %u asked for level %u: status %d, now %d\n", domain,
			    scmi_top[domain], status, (int)level);
			/*
			 * Not raised (or not known to be): thermal=2 starts from the top, and its first step down would ask for
			 * the top less one -- above where the domain is, while the phone is hot. Its top is the level found, so
			 * it is never moved; one the firmware took without an answer is put back at the run's end.
			 */
			if (status != 0) {
				scmi_top[domain] = scmi_found[domain];
			}
		}
		scmi_handed = scmi_domains;
	}
	for (unsigned i = 0; i < scmi_raw_count; i++) {
		uint32_t in[2] = { scmi_raw_domain[i], scmi_raw_top[i] }, level = 0;
		int status;

		lck_mtx_lock(&scmi_lock);
		scmi_raw_now[i] = UINT32_MAX;        /* (not known from the doorbell to the answer, as in scmi_set()) */
		status = scmi_query(SCMI_PERF_LEVEL_SET, in, 2, NULL, 0, &words);
		if (status == 0) {
			scmi_raw_now[i] = scmi_raw_top[i];
		} else if (status >= -100) {
			scmi_raw_now[i] = scmi_raw_found[i];
		}
		if (scmi_query(SCMI_PERF_LEVEL_GET, &in[0], 1, &level, 1, &words) != 0 || words < 1) {
			level = UINT32_MAX;
		}
		lck_mtx_unlock(&scmi_lock);
		hakios_say("scmi-perf: domain %u (levels not indexed, scmi_raw=1) asked for %u, the top of its limits: status %d, "
		    "now %d\n", in[0], in[1], status, (int)level);
	}
}

/*
 * At the run's end (osfmk/arm64/loader_return.c; the other processors stopped, interrupts off): each domain asked back to
 * the level it was found at. The loader runs a next kernel without a reset: one left at the top finds it there, takes it for
 * where the firmware left it, and thermal=2 has nothing to hold back from it. No lock is taken -- nobody else runs -- and the
 * channel's waits are bounded (scmi_query()).
 */
void
hakios_scmi_perf_quiesce(void)
{
	unsigned domain, i;

	ddrf_quiesce();
	/* (12-07) a range we narrowed given back whole first (the next kernel finds the domain as the firmware had it) */
	for (domain = 0; domain < scmi_domains; domain++) {
		uint32_t in[3] = { domain, scmi_limit_top[domain], scmi_limit_floor[domain] };
		unsigned words;

		if (scmi_limit_now[domain] != 0 && scmi_limit_now[domain] != scmi_limit_top[domain] && (*scmi_word(0x4) & 1)) {
			int status = scmi_query(SCMI_PERF_LIMITS_SET, in, 3, NULL, 0, &words);

			hakios_say("scmi-perf: at the run's end: domain %u limits back to %u..%u: status %d\n", domain, in[2], in[1], status);
			if (status == 0) {
				scmi_limit_now[domain] = scmi_limit_top[domain];
			}
		}
	}
	for (domain = 0; domain < scmi_domains && scmi_now[domain] == scmi_found[domain]; domain++) {
	}
	for (i = 0; i < scmi_raw_count && scmi_raw_now[i] == scmi_raw_found[i]; i++) {
	}
	if (domain == scmi_domains && i == scmi_raw_count) {
		return;
	}
	/*
	 * A core stopped in scmi_query() after the channel's free bit was cleared and before the doorbell was rung leaves a
	 * message the firmware was never told of, and the channel busy for good: every level below would be given up on.
	 * The lock held by nobody who will run again says a message is under way; once the firmware has had as long as it
	 * is given to answer one, the doorbell is rung for it, once, and the answer waited for as long again.
	 */
	if (!(*scmi_word(0x4) & 1)) {
		bool held = !lck_mtx_try_lock(&scmi_lock);

		if (!held) {
			lck_mtx_unlock(&scmi_lock);
		}
		for (i = 0; held && i < 5000 && !(*scmi_word(0x4) & 1); i++) {
			delay_for_interval(10, NSEC_PER_USEC);
		}
		if (held && !(*scmi_word(0x4) & 1)) {
			hakios_say("scmi-perf: at the run's end: the channel busy with a message never rung for: rung\n");
			scmi_ring();
			for (i = 0; i < 5000 && !(*scmi_word(0x4) & 1); i++) {
				delay_for_interval(10, NSEC_PER_USEC);
			}
		}
	}
	for (domain = 0; domain < scmi_domains; domain++) {
		uint32_t in[2] = { domain, scmi_found[domain] };
		unsigned words;
		int status;

		if (scmi_now[domain] == scmi_found[domain]) {
			continue;
		}
		status = scmi_query(SCMI_PERF_LEVEL_SET, in, 2, NULL, 0, &words);
		/* (12-14) and through the fast channel, for the domain whose level goes that way */
		if (scmi_fc_write(domain, scmi_found[domain]) && status != 0) {
			status = 0;
		}
		if (status == 0) {
			scmi_now[domain] = scmi_found[domain];
		}
		hakios_say("scmi-perf: at the run's end: domain %u back at level %u: status %d\n", domain, scmi_found[domain], status);
	}
	for (i = 0; i < scmi_raw_count; i++) {
		uint32_t in[2] = { scmi_raw_domain[i], scmi_raw_found[i] };
		unsigned words;
		int status;

		if (scmi_raw_now[i] == scmi_raw_found[i]) {
			continue;
		}
		status = scmi_query(SCMI_PERF_LEVEL_SET, in, 2, NULL, 0, &words);
		if (status == 0) {
			scmi_raw_now[i] = scmi_raw_found[i];
		}
		hakios_say("scmi-perf: at the run's end: domain %u (levels not indexed) back at level %u: status %d\n", in[0], in[1],
		    status);
	}
}

/*
 * scmi_perf=2: the last domain, the prime cores', by its cores' load. Found at its highest level (28 of 28, over 4.4 GHz)
 * it stays there, busy or not. Every GOV_LOOK_MS the lowest level that covers what its busiest core did at the speed it
 * had, with a quarter to spare: up at once, down after GOV_DOWN_LOOKS; between GOV_LEAST_KHZ and SCMI_PRIME_KHZ, less
 * 200 MHz a step of the thermal guard. Without the levels' frequencies nothing is asked for.
 */
#define GOV_LOOK_MS     20
#define GOV_DOWN_LOOKS  5
#define GOV_LEAST_KHZ   1000000
/*
 * (2026-12-14, owner: "whatever you want as long as it does not hinder performance") with the prime cores' level taken
 * through the fast channel, their range is ~2 GHz (still, they wait for a burst there, not at 1 GHz) up to their top, as
 * fast as the firmware's own 4.4 GHz was: nothing slower under load than before, only idle cooler. The main cores (the
 * level UEFI left, 1.67 GHz, their floor since 12-07) go down to ~1.2 GHz when still. Both still jump to their most at
 * once (SCMI_MAIN_JUMP / 90 % busy) and come down only after GOV_DOWN_LOOKS quiet looks. Boot-args scmi_prime_least=KHZ,
 * scmi_main_least=KHZ (0: the floor as before).
 */
#define GOV_PRIME_LEAST_KHZ     1977600
#define GOV_MAIN_LEAST_KHZ      1200000
static uint32_t gov_prime_least_khz = GOV_PRIME_LEAST_KHZ, gov_main_least_khz = GOV_MAIN_LEAST_KHZ;
#define GOV_FAILURES    5
/*
 * (2026-12-22, heat) The top is for bursts. One core busy for minutes (an app of 1 GB being decrypted after its download) held
 * the prime cores at 4.6 GHz until the thermal guard, at 85-90 C, took them away. By the firmware's own figures 3.4 GHz costs
 * them 43 % of the power for 74 % of the speed, 2.6 GHz the main cores 69 % for 86 %. So a domain above that speed for
 * GOV_SUSTAIN_MS, taken together, is held at it until it has been quiet for half as long: an app's start, a page turned, a
 * scroll of a moment have the top as before.
 * scmi_sustain=MS (2000 when not given): how long the cores may run above their sustained speed under a lasting load; 0: without end.
 */
#define GOV_SUSTAIN_MS          2000
#define GOV_SUSTAIN_PRIME_KHZ   3398400
#define GOV_SUSTAIN_MAIN_KHZ    2611200
#define GOV_QUIET               50              /* percent busy, and under it a look is a quiet one */
static uint32_t gov_sustain_ms = GOV_SUSTAIN_MS;
/*
 * cpu_ease=N (gov_ease.h): 1: while the screen has not been touched for 3 s the cores get the speed their work fills to 70 %, not the
 * top at the first busy 20 ms; 2: also while it is touched (to measure with); 0 (when not given): as before.
 */
static uint32_t gov_ease;
extern uint64_t hakios_touch_last;      /* input.c */
/* prime_rest=1 (prime_rest.h): the prime cores left out while the main ones have room */
static uint32_t gov_prime_rest;
static volatile uint32_t gov_cap_khz[SCMI_DOMAINS_MAX]; /* the most each domain's governor allows now; 0: nobody governs it */
extern bool hakios_thermal_prime_rest(bool rest);       /* thermal.c */

struct gov_burst {
	uint32_t spent;         /* milliseconds above the sustained speed, less twice the quiet ones since */
	bool held;
};

/* one look at a domain that is at `khz`, its busiest core `busy` percent: true when it is to be held at `sustain_khz` */
static bool
govern_held(struct gov_burst *b, uint32_t khz, uint32_t sustain_khz, uint32_t busy, uint32_t budget_ms)
{
	if (budget_ms == 0) {
		return false;
	}
	if (busy < GOV_QUIET) {
		b->spent -= MIN(b->spent, 2 * GOV_LOOK_MS);
		if (b->spent == 0) {
			b->held = false;
		}
	} else if (khz > sustain_khz) {
		b->spent = MIN(b->spent + GOV_LOOK_MS, budget_ms);
		if (b->spent >= budget_ms) {
			b->held = true;
		}
	}
	return b->held;
}

/*
 * Do the prime cores run at the speed asked for? Then heat is met by slowing them (board/thermal.c), and only great heat by leaving
 * them out. Yes from the start of their governor on, over the fast channel; no while the firmware reads a level over the one asked.
 */
static volatile bool prime_obeys;
bool hakios_scmi_prime_obeys(void);
bool
hakios_scmi_prime_obeys(void)
{
	return prime_obeys;
}

extern uint64_t hakios_cpu_idle_mach(int cpu);
extern int hakios_cpu_cluster(int cpu);
extern uint32_t hakios_thermal_guard(void);

/* the highest level of a domain at or under khz (within what it may be asked for) */
static uint32_t
govern_level_under(unsigned d, uint32_t khz)
{
	uint32_t level = scmi_floor[d];

	for (uint32_t i = scmi_floor[d]; i <= scmi_top[d] && i < SCMI_LEVELS_MAX; i++) {
		if (scmi_khz[d][i] != 0 && scmi_khz[d][i] <= khz) {
			level = i;
		}
	}
	return level;
}

/* a domain's allowed range given the top `top` (its own bottom kept): PERFORMANCE_LIMITS_SET; the SCMI status */
static int
scmi_limits_set(unsigned d, uint32_t top)
{
	uint32_t in[3] = { d, top, scmi_limit_floor[d] }, level = 0, limits[2] = { 0, 0 };
	unsigned words;
	int status;
	static unsigned said;

	lck_mtx_lock(&scmi_lock);
	status = scmi_query(SCMI_PERF_LIMITS_SET, in, 3, NULL, 0, &words);
	if (status == 0) {
		scmi_limit_now[d] = top;
	}
	if (said < 3) {
		bool got_level = scmi_query(SCMI_PERF_LEVEL_GET, &in[0], 1, &level, 1, &words) == 0 && words >= 1;
		bool got_limits = scmi_query(SCMI_PERF_LIMITS_GET, &in[0], 1, limits, 2, &words) == 0 && words >= 2;

		said++;
		lck_mtx_unlock(&scmi_lock);
		hakios_say("scmi-perf: domain %u: limits set to %u..%u: status %d; now level %d, limits %d..%d\n", d, in[2], top, status,
		    got_level ? (int)level : -1, got_limits ? (int)limits[1] : -1, got_limits ? (int)limits[0] : -1);
		return status;
	}
	lck_mtx_unlock(&scmi_lock);
	return status;
}

/* (idle_probe=N, board/idle_probe.c) every domain may go down to the firmware's lowest level; and fewer looks at rest */
static volatile bool idle_floor;
static volatile uint32_t gov_look_ms = GOV_LOOK_MS;
static volatile bool governing;

bool hakios_scmi_idle_floor(bool on);
bool
hakios_scmi_idle_floor(bool on)
{
	if (on && !governing) {
		return false;
	}
	idle_floor = on;
	return true;
}

bool hakios_scmi_idle_looks(bool on);
bool
hakios_scmi_idle_looks(bool on)
{
	if (on && !governing) {
		return false;
	}
	gov_look_ms = on ? 5 * GOV_LOOK_MS : GOV_LOOK_MS;
	return true;
}

static void
scmi_govern_thread(void *argument, __unused wait_result_t result)
{
	const unsigned d = (unsigned)(uintptr_t)argument;
	const bool prime = d == scmi_domains - 1;
	/* the prime cores: 1 GHz..SCMI_PRIME_KHZ, to the top at 90 % busy; the others (12-07): the level found..scmi_main_khz, at 60 % */
	const bool fc = scmi_fc_level[d] != NULL && (scmi_fc_mode == 2 || prime);
	const uint32_t most_khz = prime ? (fc ? scmi_khz[d][scmi_top[d]] : SCMI_PRIME_KHZ) : scmi_main_khz;
	const uint32_t jump = prime ? 90 : SCMI_MAIN_JUMP;
	const uint32_t least_khz = prime ? (fc && gov_prime_least_khz ? gov_prime_least_khz : GOV_LEAST_KHZ) :
	    scmi_khz[d][scmi_floor[d]];
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_was[MAX_CPUS] = { 0 }, then = mach_absolute_time(), said = then, ns;
	uint32_t at = scmi_found[d], down = 0, down_most = 0, sets = 0, failures = 0, looks = 0, low = UINT32_MAX, high = 0;
	uint32_t limit_failures = 0, held_looks = 0, eased_looks = 0, full = 0;
	const uint32_t sustain_khz = prime ? GOV_SUSTAIN_PRIME_KHZ : GOV_SUSTAIN_MAIN_KHZ;
	struct gov_burst burst = { 0, false };
	bool resting = false;
	/* (prime_rest=1) the main cores are the domain before; the looks the prime ones were left out for, and how often they were */
	struct prime_rest rest = { false, 0, 0 };
	bool may_rest = prime && d > 0 && gov_prime_rest != 0;
	uint32_t rest_looks = 0, rests = 0;

	if (prime) {
		prime_obeys = fc;
	}
	for (;;) {
		uint64_t now;
		uint32_t busiest = 0, guard, cap, least, want, need, main_most = 0, main_least = 100;
		uint64_t touched = hakios_touch_last;
		bool ours = false, eased;

		governing = true;
		/* (seldom only at the lowest speed with next to nothing to do: neither the way down nor a burst's count takes longer) */
		delay_for_interval(resting ? gov_look_ms : GOV_LOOK_MS, NSEC_PER_MSEC);
		now = mach_absolute_time();
		for (unsigned i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			uint64_t idle, busy;

			const bool main = may_rest && hakios_cpu_cluster((int)i) == (int)d - 1;

			if (hakios_cpu_cluster((int)i) != (int)d && !main) {
				continue;
			}
			idle = hakios_cpu_idle_mach((int)i);
			busy = (now - then) > (idle - idle_was[i]) ? (now - then) - (idle - idle_was[i]) : 0;
			idle_was[i] = idle;
			if (main) {
				main_most = MAX(main_most, (uint32_t)(100 * busy / (now - then)));
				main_least = MIN(main_least, (uint32_t)(100 * busy / (now - then)));
				continue;
			}
			ours = true;
			busiest = MAX(busiest, (uint32_t)(100 * busy / (now - then)));
		}
		then = now;
		absolutetime_to_nanoseconds(now > touched ? now - touched : 0, &ns);
		ddrf_look(prime, at < SCMI_LEVELS_MAX ? scmi_khz[d][at] : 0, busiest, ns / NSEC_PER_MSEC, hakios_thermal_guard());
		if (!ours) {
			hakios_say("scmi-perf: domain %u: none of its cores is the kernel's: left alone\n", d);
			return;
		}
		guard = hakios_thermal_guard();
		if (may_rest) {
			/* (the main cores' speed as their own governor last asked for it; UINT32_MAX while it is asking) */
			const uint32_t m = scmi_now[d - 1];
			const struct prime_rest_look look = { main_most, main_least, m < SCMI_LEVELS_MAX ? scmi_khz[d - 1][m] : 0,
				gov_cap_khz[d - 1], busiest, at < SCMI_LEVELS_MAX ? scmi_khz[d][at] : 0 };
			const bool was = rest.resting;

			if (prime_rest_next(&rest, &look) != was) {
				if (!hakios_thermal_prime_rest(rest.resting)) {
					hakios_say("scmi-perf: prime_rest=1: the prime cores cannot be left out (park_small=0, thermal=1 or 2 are needed)\n");
					may_rest = rest.resting = false;
				}
				rests += rest.resting;
			}
			rest_looks += rest.resting;
		}
		least = idle_floor ? MIN(scmi_limit_floor[d], scmi_floor[d]) : govern_level_under(d, least_khz);
		cap = MAX(least, govern_level_under(d, most_khz - 200000 * MIN(guard, 9)));
		if (govern_held(&burst, at < SCMI_LEVELS_MAX ? scmi_khz[d][at] : 0, sustain_khz, busiest, gov_sustain_ms)) {
			cap = MIN(cap, MAX(least, govern_level_under(d, sustain_khz)));
			held_looks++;
		}
		gov_cap_khz[d] = cap < SCMI_LEVELS_MAX ? scmi_khz[d][cap] : 0;
		/* (12-07) the prime cores' ceiling as a limit, the one thing their firmware is known to be asked for and maybe take */
		if (prime && scmi_prime_limit_khz != 0) {
			uint32_t top = scmi_limit_top[d], khz = scmi_prime_limit_khz - 300000 * MIN(guard, 9), limit = scmi_limit_floor[d];

			for (uint32_t i = scmi_limit_floor[d]; i <= top && i < SCMI_LEVELS_MAX; i++) {
				if (scmi_khz[d][i] != 0 && scmi_khz[d][i] <= khz) {
					limit = i;
				}
			}
			if (limit != scmi_limit_now[d] && limit_failures < GOV_FAILURES) {
				if (scmi_limits_set(d, limit) != 0 && ++limit_failures == GOV_FAILURES) {
					hakios_say("scmi-perf: domain %u: its limits not taken %u times: no more asked\n", d, limit_failures);
				}
			}
		}
		if (at >= SCMI_LEVELS_MAX || scmi_khz[d][at] == 0) {
			want = cap;             /* (where it was found, its speed not known) */
		} else {
			absolutetime_to_nanoseconds(now > touched ? now - touched : 0, &ns);
			eased = ease_now(gov_ease, ns / NSEC_PER_MSEC);
			if (eased) {
				need = ease_cpu_khz(scmi_khz[d][at], busiest, &full);
				eased_looks++;
			} else {
				need = (uint32_t)((uint64_t)scmi_khz[d][at] * busiest * 125 / 10000);
				full = 0;
			}
			for (want = least; want < cap && scmi_khz[d][want] < need; want++) {
			}
			if (!eased && busiest >= jump) {
				want = cap;
			}
		}
		if (want >= at || at > cap) {
			want = MIN(want, cap);
			down = down_most = 0;
		} else {
			down_most = MAX(down_most, want);
			if (++down < GOV_DOWN_LOOKS) {
				want = at;
			} else {
				want = down_most;
				down = down_most = 0;
			}
		}
		if (want != at) {
			int status = scmi_set(d, want);

			sets++;
			if (status == 0) {
				at = want;
				failures = 0;
			} else if (++failures >= GOV_FAILURES) {
				hakios_say("scmi-perf: domain %u: level %u not taken (status %d), %u times: left as it is\n", d, want,
				    status, failures);
				gov_cap_khz[d] = 0;
				if (rest.resting) {
					(void)hakios_thermal_prime_rest(false); /* (nobody will look after them any more) */
				}
				prime_obeys = prime ? false : prime_obeys;
				return;
			}
		}
		resting = at <= least && busiest <= 10;
		low = MIN(low, at);
		high = MAX(high, at);
		looks++;
		absolutetime_to_nanoseconds(now - said, &ns);
		if (ns >= 30 * NSEC_PER_SEC) {
			uint32_t level = 0;
			unsigned words;
			bool read;

			lck_mtx_lock(&scmi_lock);
			read = scmi_query(SCMI_PERF_LEVEL_GET, &(uint32_t){ d }, 1, &level, 1, &words) == 0 && words >= 1;
			lck_mtx_unlock(&scmi_lock);
			if (prime) {
				prime_obeys = fc && !(read && level > at);
			}
			hakios_say("scmi-perf: gov: domain %u at level %u (%u kHz; the firmware says %d), %u to %u in %u looks, %u set, guard %u, "
			    "ceiling %u, limit %u, held at the sustained speed in %u, eased in %u\n", d, at,
			    at < SCMI_LEVELS_MAX ? scmi_khz[d][at] : 0, read ? (int)level : -1, low, high, looks,
			    sets, guard, cap, scmi_limit_now[d], held_looks, eased_looks);
			if (may_rest) {
				hakios_say("scmi-perf: prime_rest=1: the prime cores left out in %u of %u looks, %u times\n", rest_looks, looks, rests);
				rest_looks = rests = 0;
			}
			said = now;
			looks = sets = high = held_looks = eased_looks = 0;
			low = UINT32_MAX;
		}
	}
}

static void
scmi_govern_start(void)
{
	unsigned known;
	thread_t thread;
	uint32_t main_khz = SCMI_MAIN_KHZ;

	if (scmi_domains < 2) {
		hakios_say("scmi-perf: scmi_perf=2: %u domain(s): no prime cores' of its own, nothing changed\n", scmi_domains);
		return;
	}
	(void)PE_parse_boot_argn("scmi_main", &main_khz, sizeof(main_khz));
	scmi_main_khz = main_khz == 1 ? SCMI_MAIN_KHZ : main_khz;
	(void)PE_parse_boot_argn("scmi_prime_max", &scmi_prime_limit_khz, sizeof(scmi_prime_limit_khz));
	(void)PE_parse_boot_argn("scmi_prime_least", &gov_prime_least_khz, sizeof(gov_prime_least_khz));
	(void)PE_parse_boot_argn("scmi_main_least", &gov_main_least_khz, sizeof(gov_main_least_khz));
	(void)PE_parse_boot_argn("scmi_sustain", &gov_sustain_ms, sizeof(gov_sustain_ms));
	(void)PE_parse_boot_argn("cpu_ease", &gov_ease, sizeof(gov_ease));
	(void)PE_parse_boot_argn("prime_rest", &gov_prime_rest, sizeof(gov_prime_rest));
	gov_sustain_ms = MIN(gov_sustain_ms, 600000);
	ddrf_start();
	{
		extern uint64_t hakios_fast_cores(void);
		extern uint32_t hakios_fast_cores_pri(void);

		hakios_say("scmi-perf: scheduler: fast cores %#llx for threads at priority %u and over (fast_pri; 0 = off)\n",
		    hakios_fast_cores(), hakios_fast_cores_pri());
	}
	for (unsigned d = 0; d < scmi_domains; d++) {
		const bool prime = d == scmi_domains - 1;

		if (!prime) {
			if (scmi_main_khz == 0) {
				hakios_say("scmi-perf: domain %u: scmi_main=0: left at level %u, as found\n", d, scmi_found[d]);
				continue;
			}
			/* (12-07) up from the level found, never below it: the floor is where UEFI left it, the top the firmware's */
			scmi_floor[d] = scmi_found[d];
			scmi_top[d] = scmi_limit_top[d];
			/* (12-14) down to ~gov_main_least_khz when still (scmi_main_least=0: the level found, as before) */
			if (gov_main_least_khz != 0) {
				for (uint32_t i = scmi_limit_floor[d]; i < scmi_found[d] && i < SCMI_LEVELS_MAX; i++) {
					if (scmi_khz[d][i] != 0 && scmi_khz[d][i] <= gov_main_least_khz) {
						scmi_floor[d] = i;
					}
				}
			}
		} else if (scmi_fc_level[d] != NULL) {
			/* (12-14) the fast channel governs: its whole range, and no ceiling as a limit (the guard's steps lower it) */
			scmi_top[d] = scmi_limit_top[d];
			scmi_prime_limit_khz = 0;
		}
		known = 0;
		for (unsigned i = 0; i < SCMI_LEVELS_MAX && i <= scmi_top[d]; i++) {
			known += scmi_khz[d][i] != 0;
		}
		if (known < 4 || known != scmi_top[d] + 1) {
			hakios_say("scmi-perf: domain %u: %u of %u levels' frequencies known: nothing changed\n", d, known, scmi_top[d] + 1);
			if (!prime) {
				scmi_floor[d] = scmi_top[d] = scmi_found[d];
			}
			continue;
		}
		hakios_say("scmi-perf: domain %u by its cores' load (scmi_perf=2): found at level %u (%u kHz), now %u kHz..level %u\n", d,
		    scmi_found[d], scmi_khz[d][scmi_found[d]], prime ? GOV_LEAST_KHZ : scmi_khz[d][scmi_floor[d]],
		    govern_level_under(d, prime ? SCMI_PRIME_KHZ : scmi_main_khz));
		if (kernel_thread_start(scmi_govern_thread, (void *)(uintptr_t)d, &thread) == KERN_SUCCESS) {
			thread_set_thread_name(thread, prime ? "scmi-perf governor" : "scmi-perf governor (main)");
			thread_deallocate(thread);
		}
	}
}

/* A domain's levels for the thermal limiter: 0 when there is no such domain, or none it may set (scmi_perf=1). */
int
hakios_scmi_perf_domain(unsigned domain, uint32_t *found, uint32_t *top)
{
	if (domain >= scmi_handed) {
		return 0;
	}
	*found = scmi_found[domain];
	*top = scmi_top[domain];
	return 1;
}

/* Ask for a level of a domain handed on to thermal (clamped to its floor and its top); the SCMI status, 0: done. */
int
hakios_scmi_perf_set(unsigned domain, uint32_t level)
{
	if (domain >= scmi_handed) {
		return -1;
	}
	return scmi_set(domain, level);
}

static int
scmi_set(unsigned domain, uint32_t level)
{
	uint32_t in[2], was;
	unsigned words;
	int status;

	/* (the top wins over a floor above it: a domain not raised has the level found for its top) */
	level = MIN(MAX(level, idle_floor ? MIN(scmi_limit_floor[domain], scmi_floor[domain]) : scmi_floor[domain]), scmi_top[domain]);
	in[0] = domain;
	in[1] = level;
	lck_mtx_lock(&scmi_lock);
	was = scmi_now[domain];
	/*
	 * (not known from before the doorbell is rung until the answer is read: a core stopped in between -- the way back to
	 * the loader -- leaves the quiesce to put the domain back whatever it is, not take it for the level it was)
	 */
	scmi_now[domain] = UINT32_MAX;
	status = scmi_query(SCMI_PERF_LEVEL_SET, in, 2, NULL, 0, &words);
	if (scmi_fc_write(domain, level) && status != 0) {
		status = 0;             /* (the fast channel took it: the message is the old way, which this domain ignores) */
	}
	if (status == 0) {
		scmi_now[domain] = level;
	} else if (status >= -100) {
		/* (nothing sent, or refused by the firmware: where it was) */
		scmi_now[domain] = was;
	}
	/* (-101 and below: the doorbell was rung and no answer can be read: the firmware may have taken the level, unknown) */
	lck_mtx_unlock(&scmi_lock);
	return status;
}
