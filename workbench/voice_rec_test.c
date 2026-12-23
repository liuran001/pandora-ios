/*
 * A call's tap for iOS's call recording (drivers/board/voice_rec.h) against a made-up audio DSP: it takes the APM's commands as
 * the real one does (a graph is opened, prepared, started, stopped, closed in that order; a start without the timer's format, with
 * a data logging module still on or a PCM module without its format fails the test, for on the phone that took the DSP down or
 * gave nothing), fills the read endpoint's buffers with a call's two sides every 20 ms, and mixes what is played into the uplink
 * into the uplink's side. The memory is reached only through the SMMU table the driver gives. Time is the test's own.
 *
 *   voice_rec_test SCENARIO
 */
#include "fakekernel.h"
#include <unistd.h>

/* ---- what sm8850_dsp.c has around the header ----------------------------------------------------------------------------- */

typedef uint64_t addr64_t;
#define GPR_APM_IID                                     1
#define GPR_BASIC_RSP_RESULT                            0x02001005u
#define APM_CMD_GRAPH_OPEN                              0x01001000u
#define APM_CMD_GRAPH_PREPARE                           0x01001001u
#define APM_CMD_GRAPH_START                             0x01001002u
#define APM_CMD_GRAPH_STOP                              0x01001003u
#define APM_CMD_GRAPH_CLOSE                             0x01001004u
#define APM_CMD_SET_CFG                                 0x01001006u
#define APM_CMD_SHARED_MEM_MAP_REGIONS                  0x0100100cu
#define APM_CMD_SHARED_MEM_UNMAP_REGIONS                0x0100100du
#define APM_CMD_RSP_SHARED_MEM_MAP_REGIONS              0x02001001u
#define APM_PARAM_ID_SUB_GRAPH_LIST                     0x08001005u
#define DATA_CMD_RSP_WR_SH_MEM_EP_DATA_BUFFER_DONE      0x05001000u
#define DATA_CMD_RSP_WR_SH_MEM_EP_DATA_BUFFER_DONE_V2   0x05001004u
#define DATA_CMD_RSP_RD_SH_MEM_EP_DATA_BUFFER_V2        0x05001005u
#define DATA_CMD_WR_SH_MEM_EP_DATA_BUFFER_V2            0x0400100Au
#define DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2            0x0400100Bu
#define PARAM_ID_MEDIA_FORMAT                           0x0800100Cu
#define PARAM_ID_PCM_OUTPUT_FORMAT_CFG                  0x08001008u
#define PARAM_ID_MODULE_ENABLE                          0x08001026u

static struct { uint32_t opcode, length, words[64]; } gpr;
static uint64_t now;
static char said[65536];

static uint64_t now_us(void) { return now; }
static void settle(void) { }
#define kvtophys(a)                     ((uint64_t)(a))
#define flush_dcache64(a, n, f)         ((void)(a))
static const char *self = "avconferenced";
static void self_name(char *to, int size) { snprintf(to, (size_t)size, "%s", self); }
#define proc_selfname                   self_name

/* (no format check: uint64_t is another type on this host than on Darwin) */
static void
tell(const char *format, ...)
{
	size_t at = strlen(said);
	va_list ap;

	va_start(ap, format);
	vsnprintf(said + at, sizeof(said) - at, format, ap);
	va_end(ap);
}

static bool gpr_ask(uint32_t src_port, uint32_t dest_port, uint32_t opcode, const void *payload, uint32_t payload_size, uint32_t ms);
static bool hakios_touch_smmu_share(uint64_t iova, uint64_t l3, uint32_t *bank);

static bool
graph_command(uint32_t src_port, uint32_t opcode, const char *what, const void *params, uint32_t size)
{
	uint32_t *payload = calloc(1, 16 + size);

	payload[3] = size;
	memcpy(payload + 4, params, size);
	gpr_ask(src_port, GPR_APM_IID, opcode, payload, 16 + size, 2000);
	free(payload);
	if (gpr.words[1] != 0) {
		tell("graph: %s: REFUSED\n", what);
	}
	return gpr.words[1] == 0;
}

static unsigned
voice_cfg(uint32_t src_port, const uint32_t *w, uint32_t total, const char *what)
{
	return !graph_command(src_port, APM_CMD_SET_CFG, what, w, total * 4);
}

/* ---- three graphs of no phone's: their modules, in two lists as the real ones have them ------------------------------------- */

/* {iid, parameter, bytes, 0}, {lists}, {subgraph, container, modules}, {module, instance} ...; a word to 8 bytes */
static const uint32_t adsp_icr_graph_open[] = {
	1, 0x08001001, 8, 0, 1, 0x501,
	1, 0x08001002, 4 * 23, 0, 2,
	0x501, 0xe1, 4, 0x07001098, 0x11, 0x07001041, 0x12, 0x07001015, 0x13, 0x0700101a, 0x14,
	0x501, 0xe2, 4, 0x07001003, 0x15, 0x07001004, 0x16, 0x0700101a, 0x17, 0x07001001, 0x18, 0,
	1, 0x08001004, 8, 0, 0, 0 };
static const uint32_t adsp_icr_graph_cfg[] = { 0x14, 0x08001026, 4, 0, 1, 0, 0x17, 0x08001026, 4, 0, 1, 0 };
static const uint32_t adsp_icr2_graph_open[] = {
	1, 0x08001002, 4 * 18, 0, 1,
	0x502, 0xe3, 7, 0x07001098, 0x21, 0x07001041, 0x22, 0x0700101a, 0x24, 0x07001003, 0x25, 0x07001004, 0x26, 0x0700101a, 0x27,
	0x07001001, 0x28 };
static const uint32_t adsp_icr2_graph_cfg[] = { 0x24, 0x08001026, 4, 0, 1, 0, 0x27, 0x08001026, 4, 0, 1, 0 };
static const uint32_t adsp_icm_graph_open[] = {
	1, 0x08001002, 4 * 12, 0, 1, 0x503, 0xe4, 4, 0x07001000, 0x31, 0x0700101a, 0x32, 0x07001005, 0x33, 0x07001003, 0x34 };
static const uint32_t adsp_icm_graph_cfg[] = { 0x32, 0x08001026, 4, 0, 1, 0 };

#include "board/voice_rec.h"

/* ---- the DSP -------------------------------------------------------------------------------------------------------------------- */

#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); printf(__VA_ARGS__); \
	printf("\n---- said:\n%s", said); exit(1); } } while (0)

struct model_graph {
	const char *name;
	uint32_t subgraph, endpoint, timer, logging[2], pcm[2];
	bool writes;                                            /* the uplink's playback */
	bool refused, silent;                                   /* the scenario's */
	uint32_t port, logging_on, formats;
	bool open, timed, prepared, started, format;
	unsigned opens;
} graphs[3] = {
	{ .name = "1", .subgraph = 0x501, .endpoint = 0x18, .timer = 0x12, .logging = { 0x14, 0x17 }, .pcm = { 0x15, 0x16 } },
	{ .name = "2", .subgraph = 0x502, .endpoint = 0x28, .timer = 0x22, .logging = { 0x24, 0x27 }, .pcm = { 0x25, 0x26 } },
	{ .name = "uplink", .subgraph = 0x503, .endpoint = 0x31, .logging = { 0x32, 0x32 }, .pcm = { 0x33, 0x34 }, .writes = true },
};
static struct buffer { uint64_t address; uint32_t size; } reads[64], writes[64];
static unsigned read_in, read_out, write_in, write_out, commands;
static uint32_t mapped;                 /* the APM's handle of our memory, while mapped */
static const uint64_t *table;           /* the SMMU slot's level 3 table, while given */
static bool share_refused, note_lost, note_stuck;
static uint32_t frame_count;            /* what the call's two sides hold: up_sample(n), down_sample(n) */

static int16_t up_sample(uint32_t n) { return (int16_t)(n % 200 < 100 ? 500 : -500); }
static int16_t down_sample(uint32_t n) { return (int16_t)(n % 4000 - 2000); }

static bool
hakios_touch_smmu_share(uint64_t iova, uint64_t l3, uint32_t *bank)
{
	CHECK(iova == 0x33000000ull, "slot %#llx", (unsigned long long)iova);
	*bank = 80;
	if (l3 != 0 && share_refused) {
		return false;
	}
	if (l3 == 0) {
		CHECK(mapped == 0, "the slot taken back while the APM still has the memory");
	}
	table = (const uint64_t *)l3;
	return true;
}

/* where the DSP's address leads, through the table */
static void *
dsp_memory(uint64_t address, uint32_t size)
{
	uint64_t off = address - (0x33000000ull | 1ull << 32), entry;

	CHECK(table != NULL && mapped != 0, "memory used while not mapped");
	CHECK(off < 0x200000 && size <= 4096 && (off & 0xfff) == 0, "address %#llx", (unsigned long long)address);
	entry = table[off >> 12];
	CHECK((entry & 3) == 3 && (entry & 1u << 10), "no page there: %#llx", (unsigned long long)entry);
	return (void *)(uintptr_t)(entry & 0xfffffffff000ull);
}

static struct model_graph *
graph_of(uint32_t subgraph)
{
	for (unsigned i = 0; i < 3; i++) {
		if (graphs[i].subgraph == subgraph) {
			return &graphs[i];
		}
	}
	CHECK(false, "subgraph %#x", subgraph);
	return NULL;
}

static uint32_t
set_cfg(uint32_t port, const uint32_t *p, uint32_t words)
{
	for (uint32_t at = 0; at < words; at += 4 + (p[at + 2] + 7) / 8 * 2) {
		uint32_t iid = p[at], pid = p[at + 1];
		const uint32_t *v = p + at + 4;

		for (unsigned i = 0; i < 3; i++) {
			struct model_graph *g = &graphs[i];

			if (!g->open) {
				continue;
			}
			for (unsigned k = 0; k < 2; k++) {
				if (iid == g->logging[k] && pid == PARAM_ID_MODULE_ENABLE) {
					g->logging_on = v[0] ? g->logging_on | 1u << k : g->logging_on & ~(1u << k);
				}
				if (iid == g->pcm[k] && pid == PARAM_ID_PCM_OUTPUT_FORMAT_CFG) {
					CHECK((v[6] >> 16) == (g->writes ? 1 : 2), "channels %u", v[6] >> 16);
					g->formats |= 1u << k;
				}
			}
			if (g->timer != 0 && iid == g->timer) {
				CHECK(pid == 0x080010d0 && p[at + 2] == 20 && v[0] == 48000 && v[3] == 2, "the timer's format");
				g->timed = true;
			}
			if (g->writes && iid == g->endpoint && pid == PARAM_ID_MEDIA_FORMAT) {
				CHECK(v[3] == 48000 && (v[6] >> 16) == 1, "the notice's format");
				g->format = true;
			}
			CHECK(g->port == port || (iid >> 4) != (g->endpoint >> 4), "another port's");
		}
	}
	return 0;
}

static bool
gpr_ask(uint32_t src_port, uint32_t dest_port, uint32_t opcode, const void *payload, uint32_t payload_size, uint32_t ms)
{
	const uint32_t *w = payload;
	uint32_t status = 0;
	struct model_graph *g;

	commands++;
	if (opcode == DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2 || opcode == DATA_CMD_WR_SH_MEM_EP_DATA_BUFFER_V2) {
		bool write = opcode == DATA_CMD_WR_SH_MEM_EP_DATA_BUFFER_V2;
		struct buffer b = { w[0] | (uint64_t)w[1] << 32, w[3] };

		CHECK(ms == 0 && w[2] == mapped, "handle %#x", w[2]);
		CHECK(payload_size == (write ? 44u : 32u), "%u bytes", payload_size);
		for (unsigned i = 0; i < 3; i++) {
			CHECK(graphs[i].endpoint != dest_port || (graphs[i].started && graphs[i].port == src_port), "not started");
		}
		if (write) {
			writes[write_in++ % 64] = b;
		} else {
			reads[read_in++ % 64] = b;
		}
		return true;
	}
	CHECK(dest_port == GPR_APM_IID && ms != 0, "to %#x", dest_port);
	gpr.opcode = GPR_BASIC_RSP_RESULT;
	gpr.length = 8;
	switch (opcode) {
	case APM_CMD_SHARED_MEM_MAP_REGIONS:
		CHECK(mapped == 0 && table != NULL && w[2] == 0x33000000 && w[3] == 1 && w[4] == 65536, "map");
		gpr.opcode = APM_CMD_RSP_SHARED_MEM_MAP_REGIONS;
		gpr.length = 4;
		gpr.words[0] = mapped = 0x77;
		return true;
	case APM_CMD_SHARED_MEM_UNMAP_REGIONS:
		CHECK(w[0] == mapped && !graphs[0].open && !graphs[1].open && !graphs[2].open, "unmapped under an open graph");
		mapped = 0;
		break;
	case APM_CMD_GRAPH_OPEN: {
		uint32_t subgraph = 0;

		CHECK(vrec_find(&(struct vrec_graph){ "", w + 4, NULL, payload_size - 16, 0 }, 0, &subgraph, 1) == 1, "subgraphs");
		g = graph_of(subgraph);
		CHECK(!g->open, "opened twice");
		status = g->refused;
		g->open = !g->refused;
		g->opens++;
		g->port = src_port;
		g->timed = g->prepared = g->format = false;
		g->logging_on = g->formats = 0;
		break;
	}
	case APM_CMD_SET_CFG:
		status = set_cfg(src_port, w + 4, (payload_size - 16) / 4);
		break;
	default:
		CHECK(w[5] == APM_PARAM_ID_SUB_GRAPH_LIST && w[6] == 8 && w[8] == 1, "one subgraph's list");
		g = graph_of(w[9]);
		CHECK(g->open && g->port == src_port, "not open");
		if (opcode == APM_CMD_GRAPH_PREPARE) {
			CHECK(g->logging_on == 0, "a data logging module is on");
			CHECK(g->formats == 3 && (g->writes ? g->format : g->timed), "a format is missing");
			g->prepared = true;
		} else if (opcode == APM_CMD_GRAPH_START) {
			CHECK(g->prepared, "not prepared");
			g->started = true;
		} else if (opcode == APM_CMD_GRAPH_STOP) {
			CHECK(g->started, "not started");
			g->started = false;
			if (g->writes) {
				write_out = write_in;
			} else {
				read_out = read_in;
			}
		} else {
			CHECK(opcode == APM_CMD_GRAPH_CLOSE && !g->started, "closed while it runs");
			g->open = false;
		}
	}
	gpr.words[0] = opcode;
	gpr.words[1] = status;
	return true;
}

/* 20 ms of the DSP */
static void
dsp_period(void)
{
	const int16_t *mix = NULL;
	int16_t *to = NULL;
	bool tap = false;

	for (unsigned i = 0; i < 2; i++) {
		tap = tap || (graphs[i].started && !graphs[i].silent);
	}
	if (graphs[2].started && write_out != write_in && !note_stuck) {
		mix = dsp_memory(writes[write_out % 64].address, writes[write_out % 64].size);
		CHECK(writes[write_out % 64].size == 1920, "a period of the notice");
	}
	if (tap && read_out != read_in) {
		CHECK(reads[read_out % 64].size == 3840, "a period of the tap");
		to = dsp_memory(reads[read_out % 64].address, 3840);
	}
	for (unsigned i = 0; i < 960; i++) {
		if (to != NULL) {
			to[2 * i] = (int16_t)(up_sample(frame_count + i) + (mix != NULL && !note_lost ? mix[i] : 0));
			to[2 * i + 1] = down_sample(frame_count + i);
		}
	}
	frame_count += 960;
	if (mix != NULL) {
		const uint32_t done[4] = { 0, 0, 0, 0 };

		write_out++;
		CHECK(vrec_event(VREC_NOTE_PORT, DATA_CMD_RSP_WR_SH_MEM_EP_DATA_BUFFER_DONE_V2, (const uint8_t *)done, 16), "ours");
	}
	if (to != NULL) {
		const uint32_t done[10] = { 0, 0, 0, 0, 3840 };

		read_out++;
		CHECK(vrec_event(VREC_TAP_PORT, DATA_CMD_RSP_RD_SH_MEM_EP_DATA_BUFFER_V2, (const uint8_t *)done, 40), "ours");
	}
}

/* the call's thread for so long, the DSP beside it */
static uint64_t dsp_at;
static void
call_goes(uint32_t ms)
{
	uint64_t end = now + ms * 1000ull;

	while (now < end) {
		now += vrec_tick() * 1000ull;
		while (dsp_at + 20000 <= now) {
			dsp_at += 20000;
			dsp_period();
		}
	}
}

static void
nothing_left(void)
{
	CHECK(!graphs[0].open && !graphs[1].open && !graphs[2].open && mapped == 0 && table == NULL, "something is left up");
}

#define SAYS(text)      CHECK(strstr(said, text) != NULL, "not said: %s", text)
#define SAYS_NOT(text)  CHECK(strstr(said, text) == NULL, "said: %s", text)

static void
begin(uint32_t level)
{
	vrec.level = level;
	now = dsp_at = 1000000;
}

static void
begin_ios(void)
{
	boot_args = "voice_rec=3";
	vrec_start();
	CHECK(vrec.level == 3, "level %u", vrec.level);
	now = dsp_at = 1000000;
}

/* ---- the scenarios ------------------------------------------------------------------------------------------------------------- */

static void
off(void)
{
	vrec_start();
	vrec_call_up(true);
	call_goes(3000);
	vrec_call_down();
	CHECK(commands == 0 && said[0] == 0, "%u commands", commands);
	CHECK(fake_dev_open("hakios-callrec", FREAD) == -1 && fake_dev_open("hakios-callnote", FWRITE) == -1, "a device");
}

static void
measured(void)
{
	begin(1);
	vrec_call_up(true);
	call_goes(11000);
	SAYS("THE CALL'S TAP IS OPEN (voice: rec: the call's record subgraph 1, endpoint 0x18)");
	SAYS("= 48000 a second; uplink: peak 500, average 500; downlink: peak 2000, average ");
	CHECK(graphs[2].opens == 0 && graphs[1].opens == 0, "more than the tap was opened");
	CHECK(vrec_ring == NULL && fake_dev_open("hakios-callrec", FREAD) == -1, "samples kept at voice_rec=1");
	vrec_call_down();
	nothing_left();
	/* the next call the same */
	vrec_call_up(true);
	call_goes(6000);
	CHECK(graphs[0].opens == 2 && graphs[0].started, "the second call");
	vrec_call_down();
	nothing_left();
}

static void
first_refused(void)
{
	begin(1);
	graphs[0].refused = true;
	vrec_call_up(true);
	call_goes(6000);
	SAYS("record subgraph 2, endpoint 0x28");
	vrec_call_down();
	nothing_left();
}

static void
first_silent(void)
{
	begin(1);
	graphs[0].silent = true;
	vrec_call_up(true);
	call_goes(9000);
	SAYS("THE TAP GIVES NOTHING in 2 s (8 buffers asked, 0 back");
	SAYS("record subgraph 2, endpoint 0x28");
	SAYS("= 48000 a second");
	vrec_call_down();
	nothing_left();
}

static void
neither(void)
{
	begin(1);
	graphs[0].refused = graphs[1].silent = true;
	vrec_call_up(true);
	call_goes(20000);
	SAYS("NO TAP in this call");
	CHECK(graphs[0].opens == 1 && graphs[1].opens == 1, "tried again and again");
	vrec_call_down();
	nothing_left();
}

static void
no_mapping(void)
{
	begin(2);
	vrec_call_up(false);
	call_goes(3000);
	vrec_call_down();
	CHECK(commands == 0, "%u commands without the stream's mapping", commands);
	share_refused = true;
	vrec_call_up(true);
	call_goes(3000);
	vrec_call_down();
	CHECK(commands == 0, "%u commands without the slot", commands);
	nothing_left();
}

static void
tone(void)
{
	begin(2);
	vrec_call_up(true);
	call_goes(4500);
	CHECK(write_in == 0, "the tone before its time");
	call_goes(6000);
	CHECK(write_in == 50, "%u periods of the tone", write_in);
	SAYS("THE NOTICE'S WAY INTO THE UPLINK WORKS");
	CHECK(vrec.tone_during > 3100 && vrec.tone_during < 3450, "amplitude %u", vrec.tone_during);
	vrec_call_down();
	nothing_left();
}

static void
tone_lost(void)
{
	begin(2);
	note_lost = true;
	vrec_call_up(true);
	call_goes(10000);
	SAYS("THE TONE IS NOT THERE");
	SAYS_NOT("UPLINK WORKS");
	vrec_call_down();
	nothing_left();
}

static void
tone_stuck(void)
{
	begin(2);
	note_stuck = true;
	vrec_call_up(true);
	call_goes(12000);
	SAYS("THE UPLINK TAKES NOTHING");
	SAYS_NOT("UPLINK WORKS");
	CHECK(graphs[0].started && !graphs[2].open, "the tap goes on without it");
	vrec_call_down();
	nothing_left();
}

static void
ios_reads(void)
{
	static int16_t got[2 * 48000];
	size_t have = 0;

	begin_ios();
	CHECK(fake_dev_open("hakios-callrec", FREAD) == ENXIO, "opened without a call");
	vrec_call_up(true);
	call_goes(1000);
	CHECK(graphs[0].opens == 0 && graphs[2].started, "the tap is open though nobody reads");
	self = "Safari";
	CHECK(fake_dev_open("hakios-callrec", FREAD) == EPERM && fake_dev_open("hakios-callnote", FWRITE) == EPERM, "for anyone");
	self = "avconferenced";
	CHECK(fake_dev_open("hakios-callrec", FREAD) == 0, "open");
	CHECK(fake_dev_open("hakios-callrec", FREAD) == EBUSY, "a second reader");
	while (have < sizeof(got)) {
		size_t done = 0;

		call_goes(10);
		CHECK(fake_dev_pread("hakios-callrec", (char *)got + have, MIN(sizeof(got) - have, 1764), 0, &done) == 0, "read");
		have += done;
		CHECK(now < 5000000, "too slow: %zu bytes", have);
	}
	/* the two sides in their channels, no frame lost or twice */
	for (unsigned i = 1; i < 48000; i++) {
		int step = got[2 * i + 1] - got[2 * i - 1];

		CHECK(step == 1 || step == -3999, "frame %u: the downlink goes from %d to %d", i, got[2 * i - 1], got[2 * i + 1]);
		CHECK(got[2 * i] == 500 || got[2 * i] == -500, "frame %u: the uplink is %d", i, got[2 * i]);
	}
	/* a reader that sleeps gets the newest, not a ring overrun by the writer */
	call_goes(2000);
	{
		size_t done = 0;

		CHECK(fake_dev_pread("hakios-callrec", got, sizeof(got), 0, &done) == 0 && done == 3840, "%zu bytes after a sleep", done);
	}
	CHECK(fake_dev_close("hakios-callrec") == 0, "close");
	call_goes(100);
	CHECK(!graphs[0].open, "the tap stays open though nobody reads");
	CHECK(fake_dev_open("hakios-callrec", FREAD) == 0, "again");
	call_goes(100);
	CHECK(graphs[0].started && graphs[0].opens == 2 && graphs[1].opens == 0, "the same subgraph again");
	vrec_call_down();
	nothing_left();
	CHECK(fake_dev_read("hakios-callrec", got, sizeof(got)) == 0, "the rest");
	CHECK(fake_dev_read("hakios-callrec", got, sizeof(got)) == ENXIO, "the call is over");
	CHECK(fake_dev_close("hakios-callrec") == 0, "close");
}

static void
ios_notice(void)
{
	static int16_t notice[20000], got[2 * 60000];
	size_t have = 0, sent = 0;
	unsigned at = 0;

	for (unsigned i = 0; i < 20000; i++) {
		notice[i] = (int16_t)(5000 + i % 7919);
	}
	begin_ios();
	self = "callservicesd";
	CHECK(fake_dev_open("hakios-callnote", FWRITE) == ENXIO, "opened without a call");
	vrec_call_up(true);
	CHECK(fake_dev_open("hakios-callnote", FWRITE) == 0, "open");
	self = "avconferenced";
	CHECK(fake_dev_open("hakios-callrec", FREAD) == 0, "open");
	call_goes(100);
	while (have + 3528 <= sizeof(got)) {
		size_t done = 0;

		if (sent < sizeof(notice)) {
			CHECK(fake_dev_pwrite("hakios-callnote", (char *)notice + sent, MIN(sizeof(notice) - sent, 9000), 0, &done) == 0, "write");
			sent += done;
		}
		call_goes(10);
		CHECK(fake_dev_pread("hakios-callrec", (char *)got + have, 3528, 0, &done) == 0, "read");
		have += done;
		CHECK(now < 5000000, "too slow");
	}
	while (at < 60000 && got[2 * at] < 3000) {
		at++;
	}
	CHECK(at + 20000 < 60000, "the notice is not in the uplink");
	for (unsigned i = 0; i < 20000; i++) {
		int over = got[2 * (at + i)] - notice[i];

		CHECK(over == 500 || over == -500, "sample %u of the notice: %d, not %d", i, got[2 * (at + i)], notice[i]);
	}
	CHECK(abs(got[2 * (at + 20000)]) == 500, "silence after it");
	vrec_call_down();
	CHECK(fake_dev_write("hakios-callnote", notice, 100) == ENXIO, "written after the call");
	nothing_left();
}

static void
ios_no_notice(void)
{
	begin_ios();
	graphs[2].refused = true;
	vrec_call_up(true);
	self = "callservicesd";
	CHECK(fake_dev_open("hakios-callnote", FWRITE) == ENXIO, "the notice's way is refused, and iOS is told it is there");
	SAYS("NO WAY INTO THE UPLINK");
	self = "avconferenced";
	CHECK(fake_dev_open("hakios-callrec", FREAD) == ENXIO, "the other side cannot be told, and the tap opens");
	vrec_call_down();
	nothing_left();
}

/* the notice's way is there and iOS never uses it, or it dies: the recording gets nothing more */
static void
ios_untold(void)
{
	static int16_t got[2 * 4800];
	size_t done;
	int error = 0;
	uint64_t begun;

	begin_ios();
	begun = now;
	vrec_call_up(true);
	self = "avconferenced";
	CHECK(fake_dev_open("hakios-callrec", FREAD) == 0, "open");
	while (error == 0 && now < 20000000) {
		call_goes(50);
		error = fake_dev_pread("hakios-callrec", got, sizeof(got), 0, &done);
	}
	CHECK(error == ENXIO && now - begun > 10000000 && now - begun < 10300000, "error %d after %llu us", error, (unsigned long long)now);
	SAYS("the other side was not told");
	CHECK(fake_dev_close("hakios-callrec") == 0, "close");
	call_goes(100);
	/* told now: a new one goes on */
	self = "callservicesd";
	CHECK(fake_dev_open("hakios-callnote", FWRITE) == 0 && fake_dev_write("hakios-callnote", got, 960) == 0, "the notice");
	CHECK(fake_dev_close("hakios-callnote") == 0, "close");
	self = "avconferenced";
	CHECK(fake_dev_open("hakios-callrec", FREAD) == 0, "again");
	for (unsigned i = 0; i < 400; i++) {
		call_goes(50);
		CHECK(fake_dev_pread("hakios-callrec", got, sizeof(got), 0, &done) == 0, "cut off though told, at %u", i);
	}
	vrec_call_down();
	CHECK(fake_dev_close("hakios-callrec") == 0, "close");
	nothing_left();
}

/* the walk over a graph's payload stays inside it, whatever is in it */
static void
payloads(void)
{
	uint32_t found[4], *w = malloc(sizeof(adsp_icr_graph_open));
	struct vrec_graph g = { "a broken one", w, w, sizeof(adsp_icr_graph_open), 0 };
	struct vrec_path path;

	CHECK(vrec_find(&vrec_taps[0], SPF_MODULE_LOGGING, found, 4) == 2 && found[0] == 0x14 && found[1] == 0x17, "found");
	CHECK(vrec_find(&vrec_taps[0], 0, found, 4) == 1 && found[0] == 0x501, "one subgraph in two containers is one");
	for (unsigned i = 0; i < sizeof(adsp_icr_graph_open) / 4; i++) {
		for (unsigned k = 0; k < 3; k++) {
			memcpy(w, adsp_icr_graph_open, sizeof(adsp_icr_graph_open));
			w[i] = k == 0 ? ~0u : k == 1 ? 0 : 1000;
			vrec_find(&g, SPF_MODULE_RD_EP, found, 4);
			vrec_find(&g, 0, found, 4);
		}
	}
	/* what the build has when the phone's files have no such graphs: one word, 0 */
	w[0] = 0;
	g.open_bytes = 4;
	CHECK(!vrec_path_set(&path, &g, VREC_TAP_PORT, SPF_MODULE_RD_EP), "a graph of nothing");
	SAYS("not a graph this knows");
	free(w);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "off", off }, { "measured", measured }, { "first_refused", first_refused }, { "first_silent", first_silent },
		{ "neither", neither }, { "no_mapping", no_mapping }, { "tone", tone }, { "tone_lost", tone_lost },
		{ "tone_stuck", tone_stuck }, { "ios_reads", ios_reads }, { "ios_notice", ios_notice }, { "ios_no_notice", ios_no_notice },
		{ "ios_untold", ios_untold },
		{ "payloads", payloads },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			puts(scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			printf("ok %s\n", argv[1]);
			return 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
