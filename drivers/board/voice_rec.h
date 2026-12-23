/*
 * A call's sound tapped in the audio DSP, for iOS's own call recording: boot-arg voice_rec=N (2026-12-22). Part of
 * sm8850_dsp.c, which includes it after its voice code; workbench/voice_rec_test.c compiles it against a made-up DSP.
 *
 * A call's sound never leaves the DSP (voice_graphs()), so iOS has nothing to record. HyperOS records a call by opening one
 * more subgraph beside the call's two graphs (usecaseKvManager.xml: PAL_STREAM_VOICE_CALL_RECORD, "Incall_Record"). The links
 * to it are in the voice graphs as they are opened already: the splitter at the head of the downlink's stream subgraph and the
 * one at the head of the uplink's (after the microphones' processing) have a port each for it. In it a MUX_DEMUX puts the two
 * on two channels, a rate adapted timer (RAT) paces them, and a read shared memory endpoint hands them out, as a microphone's
 * record graph does: 48 kHz, 16 bits, channel 0 the UPLINK (us), channel 1 the DOWNLINK (the other side).
 *
 * The other way round, "Incall_Music" is a playback graph that ends in the uplink's mixer, ahead of that splitter: what is
 * played into it the other side hears, and the tap's uplink has it too. iOS needs it for the spoken notice that a call is being
 * recorded: Apple mixes that into the microphone (AVAudioSession's microphone injection), which a call here never passes.
 *
 *   voice_rec=0 (the default)  nothing of this
 *   voice_rec=1  in each call the tap is opened and only MEASURED: buffers, frames a second, each side's peak and average level,
 *                every 5 s. No sample leaves the kernel.
 *   voice_rec=2  and, 5 s into the call, ONE SECOND OF A SOFT 480 Hz TONE into the uplink (-20 dB; the other side hears it),
 *                looked for in the tap's uplink: the log says whether it is there, that is whether the notice's way works
 *   voice_rec=3  for iOS: /dev/hakios-callrec (read: the tap's frames; the tap is open only while that is) and
 *                /dev/hakios-callnote (write: 48 kHz 16-bit mono for the uplink; opens only while a call has that way up). For
 *                avconferenced and callservicesd only, and never a recording the other side is not told of: the tap opens only
 *                while the notice's way is there, and ends when no notice was written from 15 s before to 10 s after it opened.
 *   voice_rec_graph=N  the record subgraph to begin with, 1 (the first HyperOS takes, the default) or 2; the other one is tried
 *                when the first is refused or gives nothing
 *
 * Nothing here may end or disturb a call: whatever is refused is said, and the call goes on without the tap.
 */
#pragma once

#define VREC_IOVA               0x33000000ull   /* the 2 MB slot after the voice calibration's (at most 48 MB from 0x30000000) */
#define VREC_DSP_ADDRESS        (VREC_IOVA | 1ull << 32)
#define VREC_TAP_PORT           0x15u           /* our GPR ports: the endpoints' data events come back to them */
#define VREC_NOTE_PORT          0x16u
#define VREC_PAGE               4096u           /* a period each */
#define VREC_PERIOD             960u            /* frames: 20 ms at 48 kHz */
#define VREC_TAP_BUFFERS        8u              /* 160 ms in flight: the call's thread is sometimes busy with the amplifiers */
#define VREC_NOTE_BUFFERS       4u
#define VREC_BYTES              (16u * VREC_PAGE)       /* the tap's pages, then the notice's */
#define VREC_RING               16384u          /* frames of two channels for iOS, 341 ms; a power of two */
#define VREC_NOTE_RING          32768u          /* frames of the notice waiting, 683 ms; a power of two */

/* the modules looked for in the graphs (public: github.com/AudioReach/audioreach-engine, their api headers) */
#define SPF_MODULE_WR_EP        0x07001000u
#define SPF_MODULE_RD_EP        0x07001001u
#define SPF_MODULE_PCM_CNV      0x07001003u
#define SPF_MODULE_PCM_ENC      0x07001004u
#define SPF_MODULE_PCM_DEC      0x07001005u
#define SPF_MODULE_LOGGING      0x0700101au
#define SPF_MODULE_RAT          0x07001041u
#define SPF_MODULE_MUX_DEMUX    0x07001098u
#define SPF_PARAM_MODULES_LIST  0x08001002u
#define SPF_PARAM_RAT_FORMAT    0x080010d0u

struct vrec_graph {
	const char *name;
	const uint32_t *open, *cfg;
	uint32_t open_bytes, cfg_bytes;
};

#define VREC_GRAPH(name, g)     { name, adsp_##g##_graph_open, adsp_##g##_graph_cfg, sizeof(adsp_##g##_graph_open), \
	                          sizeof(adsp_##g##_graph_cfg) }
/* made from the phone's calibration database (tools/ios-hyper/phone/arrange-phone-files.py): sm8850_adsp_callrec.h */
static const struct vrec_graph vrec_taps[2] = {
	VREC_GRAPH("voice: rec: the call's record subgraph 1", icr), VREC_GRAPH("voice: rec: the call's record subgraph 2", icr2),
}, vrec_note_graph = VREC_GRAPH("voice: rec: the uplink's playback", icm);

/* one graph of ours: its subgraphs' list as the APM wants it, its endpoint */
struct vrec_path {
	const struct vrec_graph *graph;
	uint32_t port, endpoint, list[5 + 8 + 1], list_size;
	bool open, started;
};

static struct {
	uint32_t level, first;
	bool in_call, tap_dead, note_dead, tone_done;
	unsigned tries;
	vm_offset_t memory, l3;
	uint32_t handle;
	bool shared;
	struct vrec_path tap, note;
	/* the read endpoint's events (vrec_event(), the receive thread) and what was done with them (the call's thread) */
	volatile uint32_t filled, tap_bad, tap_status, size[VREC_TAP_BUFFERS];
	uint32_t asked, taken;
	uint64_t call_began, tap_began, said;
	uint64_t frames, frames_said;
	uint32_t peak[2];
	uint64_t sum[2];
	uint32_t counted;
	/* the write endpoint's */
	volatile uint32_t note_done, note_bad, note_status;
	uint32_t note_sent;
	uint64_t note_moved;
	/* voice_rec=2's tone, looked for in windows of 100 ms */
	uint64_t tone_began;
	uint32_t tone_left, tone_at, window_at, tone_before, tone_during;
	int64_t in_phase, quadrature;
} vrec;

/* /dev/hakios-callrec and /dev/hakios-callnote (voice_rec=3) */
static int16_t *vrec_ring, *vrec_note_ring;
static volatile uint64_t vrec_ring_written, vrec_note_written, vrec_note_read, vrec_note_us;
static uint64_t vrec_ring_read, vrec_reader_us;
static bool vrec_untold;               /* (iOS records without its notice: nothing more for it) */
static volatile bool vrec_reader, vrec_writer;

/* ---- the graphs' payloads ------------------------------------------------------------------------------------------- */

/* the instances of a kind of module in a graph's open payload, or (module 0) its subgraphs, each once: how many are there */
static uint32_t
vrec_find(const struct vrec_graph *g, uint32_t module, uint32_t *found, uint32_t room)
{
	const uint32_t *w = g->open;
	uint32_t total = g->open_bytes / 4, count = 0;

	for (uint32_t at = 0; at + 4 <= total;) {
		uint32_t n = w[at + 2] / 4, next = at + 4 + (n + 1) / 2 * 2;

		if (n > total - at - 4) {
			break;
		}
		if (w[at + 1] == SPF_PARAM_MODULES_LIST && n >= 1) {
			/* {lists}, each {subgraph, container, modules}, {module, instance} ... */
			const uint32_t *p = w + at + 4;

			for (uint32_t l = 0, i = 1; l < p[0] && i + 3 <= n; l++) {
				uint32_t modules = p[i + 2];

				if (module == 0) {
					bool had = false;

					for (uint32_t k = 0; k < count && k < room; k++) {
						had = had || found[k] == p[i];
					}
					if (!had && count++ < room) {
						found[count - 1] = p[i];
					}
				}
				i += 3;
				for (uint32_t m = 0; m < modules && i + 2 <= n; m++, i += 2) {
					if (module != 0 && p[i] == module && count++ < room) {
						found[count - 1] = p[i + 1];
					}
				}
			}
		}
		at = next;
	}
	return count;
}

static bool
vrec_path_set(struct vrec_path *path, const struct vrec_graph *graph, uint32_t port, uint32_t endpoint_module)
{
	uint32_t n;

	bzero(path, sizeof(*path));
	path->graph = graph;
	path->port = port;
	n = vrec_find(graph, 0, path->list + 5, 8);
	if (n == 0 || n > 8 || vrec_find(graph, endpoint_module, &path->endpoint, 1) != 1) {
		tell("adsp: voice: rec: %s: not a graph this knows (%u subgraphs)\n", graph->name, n);
		return false;
	}
	path->list[0] = GPR_APM_IID;
	path->list[1] = APM_PARAM_ID_SUB_GRAPH_LIST;
	path->list[2] = 4 + 4 * n;
	path->list[4] = n;
	path->list_size = (16 + path->list[2] + 7) & ~7u;
	return true;
}

/* {fixed point, PCM, 18 bytes} + {16 bits, LSB aligned, 16, q15, little endian, interleaving, 0, channels, FL (FR)} for the PCM
 * converters, encoders and decoders of a graph, as rec_try() and play_up() set theirs: without it the DSP went down once */
static void
vrec_pcm_format(const struct vrec_path *path, uint32_t module, uint32_t channels, uint32_t interleaving)
{
	uint32_t iids[4], n = MIN(vrec_find(path->graph, module, iids, 4), 4u);

	for (uint32_t i = 0; i < n; i++) {
		const uint32_t p[12] = { iids[i], PARAM_ID_PCM_OUTPUT_FORMAT_CFG, 30, 0, 1, 0x09001000u, 18, 16u | 1u << 16,
			16u | 15u << 16, 1u | interleaving << 16, channels << 16, channels == 2 ? 1u | 2u << 8 : 3u };

		graph_command(path->port, APM_CMD_SET_CFG, "voice: rec: a PCM module's output format", p, sizeof(p));
	}
}

/* the graph opened, calibrated, its data logging modules off (they took the DSP down once), our formats set, started */
static bool
vrec_path_up(struct vrec_path *path)
{
	const struct vrec_graph *g = path->graph;
	uint32_t iids[8], n;

	if (!(path->open = graph_command(path->port, APM_CMD_GRAPH_OPEN, g->name, g->open, g->open_bytes))) {
		return false;
	}
	voice_cfg(path->port, g->cfg, g->cfg_bytes / 4, g->name);
	n = MIN(vrec_find(g, SPF_MODULE_LOGGING, iids, 8), 8u);
	for (uint32_t i = 0; i < n; i++) {
		const uint32_t p[6] = { iids[i], PARAM_ID_MODULE_ENABLE, 4, 0, 0, 0 };

		if (!graph_command(path->port, APM_CMD_SET_CFG, "voice: rec: a data logging module off", p, sizeof(p))) {
			return false;
		}
	}
	if (path == &vrec.tap) {
		if (vrec_find(g, SPF_MODULE_RAT, iids, 1) == 1) {
			/* 48 kHz, 16 bits, q15, fixed point, 2 channels FL FR: the timer has none of its own and waits for this */
			const uint32_t p[10] = { iids[0], SPF_PARAM_RAT_FORMAT, 20, 0, 48000, 16u | 15u << 16, 1, 2, 1u | 2u << 16, 0 };

			if (!graph_command(path->port, APM_CMD_SET_CFG, "voice: rec: the timer's format", p, sizeof(p))) {
				return false;
			}
		}
		vrec_pcm_format(path, SPF_MODULE_PCM_CNV, 2, 1);
		vrec_pcm_format(path, SPF_MODULE_PCM_ENC, 2, 1);
	} else {
		/* what we send: 48 kHz, 16 bits, one channel (as play_up()'s media format) */
		const uint32_t p[12] = { path->endpoint, PARAM_ID_MEDIA_FORMAT, 30, 0, 1, 0x09001000u, 18, 48000, 16u | 1u << 16,
			16u | 15u << 16, 1u | 1u << 16, 3u };

		if (!graph_command(path->port, APM_CMD_SET_CFG, "voice: rec: the notice's format", p, sizeof(p))) {
			return false;
		}
		vrec_pcm_format(path, SPF_MODULE_PCM_DEC, 1, 3);
		vrec_pcm_format(path, SPF_MODULE_PCM_CNV, 1, 3);
	}
	return graph_command(path->port, APM_CMD_GRAPH_PREPARE, "voice: rec: prepare", path->list, path->list_size) &&
	    (path->started = graph_command(path->port, APM_CMD_GRAPH_START, "voice: rec: start", path->list, path->list_size));
}

static void
vrec_path_down(struct vrec_path *path)
{
	if (path->started) {
		path->started = false;
		graph_command(path->port, APM_CMD_GRAPH_STOP, "voice: rec: stop", path->list, path->list_size);
	}
	if (path->open) {
		path->open = false;
		graph_command(path->port, APM_CMD_GRAPH_CLOSE, "voice: rec: close", path->list, path->list_size);
	}
}

/* ---- the memory ------------------------------------------------------------------------------------------------------ */

/* our 64 KB to the DSP, in touch's SMMU bank beside the voice calibration, whose mapping set the DSP's stream up */
static bool
vrec_memory_up(void)
{
	uint32_t bank = 0, map[5] = { 3u | 1u << 16, 0, (uint32_t)VREC_DSP_ADDRESS, (uint32_t)(VREC_DSP_ADDRESS >> 32), VREC_BYTES };

	if (vrec.memory == 0 && kmem_alloc(kernel_map, &vrec.memory, VREC_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		vrec.memory = 0;
		tell("adsp: voice: rec: no memory\n");
		return false;
	}
	if (vrec.l3 == 0) {
		uint64_t *l3;

		if (kmem_alloc(kernel_map, &vrec.l3, 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			vrec.l3 = 0;
			tell("adsp: voice: rec: no memory for the table\n");
			return false;
		}
		l3 = (uint64_t *)vrec.l3;
		for (uint32_t off = 0; off < VREC_BYTES; off += 0x1000) {
			l3[off >> 12] = kvtophys(vrec.memory + off) | 3 | 1u << 6 | 3u << 8 | 1u << 10;  /* (as vcal_load()'s) */
		}
		flush_dcache64((addr64_t)vrec.l3, 4096, FALSE);
	}
	flush_dcache64((addr64_t)vrec.memory, VREC_BYTES, FALSE);
	settle();
	if (!(vrec.shared = hakios_touch_smmu_share(VREC_IOVA, kvtophys(vrec.l3), &bank))) {
		tell("adsp: voice: rec: the SMMU slot not given\n");
		return false;
	}
	if (!gpr_ask(VREC_TAP_PORT, GPR_APM_IID, APM_CMD_SHARED_MEM_MAP_REGIONS, map, sizeof(map), 2000) ||
	    gpr.opcode != APM_CMD_RSP_SHARED_MEM_MAP_REGIONS || gpr.length < 4) {
		tell("adsp: voice: rec: the memory NOT MAPPED on the APM (answer %#x)\n", gpr.opcode);
		return false;
	}
	vrec.handle = gpr.words[0];
	return true;
}

static void
vrec_memory_down(void)
{
	uint32_t bank = 0;

	if (vrec.handle != 0) {
		gpr_ask(VREC_TAP_PORT, GPR_APM_IID, APM_CMD_SHARED_MEM_UNMAP_REGIONS, &vrec.handle, sizeof(vrec.handle), 2000);
		vrec.handle = 0;
	}
	if (vrec.shared) {
		(void)hakios_touch_smmu_share(VREC_IOVA, 0, &bank);
		vrec.shared = false;
	}
}

/* (gpr_input(), the receive thread) a data event for one of our ports: true when it was ours */
static bool
vrec_event(uint32_t port, uint32_t opcode, const uint8_t *payload, uint32_t bytes)
{
	uint32_t done[5];

	if (port == VREC_TAP_PORT && opcode == DATA_CMD_RSP_RD_SH_MEM_EP_DATA_BUFFER_V2 && bytes >= sizeof(done)) {
		/* {status, address low, high, handle, data size, ...}: in the order they were asked for */
		memcpy(done, payload, sizeof(done));
		vrec.size[vrec.filled % VREC_TAP_BUFFERS] = done[0] == 0 ? done[4] : 0;
		vrec.tap_bad += done[0] != 0;
		vrec.tap_status = done[0];
		__atomic_store_n(&vrec.filled, vrec.filled + 1, __ATOMIC_RELEASE);
		return true;
	}
	if (port == VREC_NOTE_PORT && bytes >= 16 && (opcode == DATA_CMD_RSP_WR_SH_MEM_EP_DATA_BUFFER_DONE_V2 ||
	    opcode == DATA_CMD_RSP_WR_SH_MEM_EP_DATA_BUFFER_DONE)) {
		memcpy(done, payload, 16);
		vrec.note_bad += done[3] != 0;
		vrec.note_status = done[3];
		__atomic_store_n(&vrec.note_done, vrec.note_done + 1, __ATOMIC_RELEASE);
		return true;
	}
	return false;
}

/* ---- the notice's way into the uplink ---------------------------------------------------------------------------------- */

/* one period of 480 Hz at -20 dB */
static const int16_t vrec_tone[100] = {
	0, 206, 411, 614, 815, 1013, 1206, 1395, 1579, 1756, 1926, 2089, 2243, 2389, 2525, 2651, 2767, 2872, 2965, 3047,
	3117, 3174, 3219, 3251, 3271, 3277, 3271, 3251, 3219, 3174, 3117, 3047, 2965, 2872, 2767, 2651, 2525, 2389, 2243, 2089,
	1926, 1756, 1579, 1395, 1206, 1013, 815, 614, 411, 206, 0, -206, -411, -614, -815, -1013, -1206, -1395, -1579, -1756,
	-1926, -2089, -2243, -2389, -2525, -2651, -2767, -2872, -2965, -3047, -3117, -3174, -3219, -3251, -3271, -3277, -3271,
	-3251, -3219, -3174, -3117, -3047, -2965, -2872, -2767, -2651, -2525, -2389, -2243, -2089, -1926, -1756, -1579, -1395,
	-1206, -1013, -815, -614, -411, -206
};
#define VREC_TONE_PEAK          3277

/* a period for the uplink: the tone, or what iOS has written; false when there is none */
static bool
vrec_note_next(int16_t *to)
{
	uint64_t written, have;
	uint32_t n;

	if (vrec.tone_left != 0) {
		for (uint32_t i = 0; i < VREC_PERIOD; i++) {
			to[i] = vrec_tone[vrec.tone_at++ % 100];
		}
		vrec.tone_left--;
		return true;
	}
	written = __atomic_load_n(&vrec_note_written, __ATOMIC_ACQUIRE);
	have = written - vrec_note_read;
	if (vrec_note_ring == NULL || have == 0 || (have < VREC_PERIOD && vrec_writer && now_us() - vrec_note_us < 40000)) {
		return false;           /* (less than a period: the rest may still come) */
	}
	n = (uint32_t)MIN(have, (uint64_t)VREC_PERIOD);
	for (uint32_t i = 0; i < VREC_PERIOD; i++) {
		to[i] = i < n ? vrec_note_ring[(vrec_note_read + i) % VREC_NOTE_RING] : 0;
	}
	__atomic_store_n(&vrec_note_read, vrec_note_read + n, __ATOMIC_RELEASE);
	return true;
}

static void
vrec_note_pump(void)
{
	uint32_t done = __atomic_load_n(&vrec.note_done, __ATOMIC_ACQUIRE);

	if (vrec.note_sent == done) {
		vrec.note_moved = now_us();
	} else if (now_us() - vrec.note_moved > 2000000 && vrec.note_sent - done >= VREC_NOTE_BUFFERS) {
		tell("adsp: voice: rec: THE UPLINK TAKES NOTHING (%u buffers sent, %u done, the last status %#x): no way for the notice in "
		    "this call\n", vrec.note_sent, done, vrec.note_status);
		vrec.note_dead = true;
		vrec_path_down(&vrec.note);
		return;
	}
	while (vrec.note_sent - done < VREC_NOTE_BUFFERS) {
		uint32_t at = (VREC_TAP_BUFFERS + vrec.note_sent % VREC_NOTE_BUFFERS) * VREC_PAGE;
		uint64_t address = VREC_DSP_ADDRESS + at;
		/* (as play_send()) */
		const uint32_t buffer[11] = { (uint32_t)address, (uint32_t)(address >> 32), vrec.handle, 2 * VREC_PERIOD };

		if (!vrec_note_next((int16_t *)(vrec.memory + at))) {
			break;
		}
		flush_dcache64((addr64_t)(vrec.memory + at), 2 * VREC_PERIOD, FALSE);
		settle();
		gpr_ask(VREC_NOTE_PORT, vrec.note.endpoint, DATA_CMD_WR_SH_MEM_EP_DATA_BUFFER_V2, buffer, sizeof(buffer), 0);
		vrec.note_sent++;
		vrec.note_moved = now_us();
	}
}

/* ---- the tap ------------------------------------------------------------------------------------------------------------ */

static uint32_t
vrec_root(uint64_t v)
{
	uint64_t r = 0;

	for (uint64_t bit = 1ull << 31; bit != 0; bit >>= 1) {
		if ((r + bit) * (r + bit) <= v) {
			r += bit;
		}
	}
	return (uint32_t)r;
}

/* the tone's amplitude in each 100 ms of the uplink: the largest before it was sent, and since */
static void
vrec_tone_look(int16_t sample)
{
	uint32_t phase = vrec.window_at % 100;

	vrec.in_phase += (int32_t)sample * vrec_tone[phase];
	vrec.quadrature += (int32_t)sample * vrec_tone[(phase + 25) % 100];
	if (++vrec.window_at < 4800) {
		return;
	}
	int64_t a = 2 * vrec.in_phase / (4800 * VREC_TONE_PEAK), b = 2 * vrec.quadrature / (4800 * VREC_TONE_PEAK);
	uint32_t amplitude = vrec_root((uint64_t)(a * a + b * b));

	if (vrec.tone_began == 0) {
		vrec.tone_before = MAX(vrec.tone_before, amplitude);
	} else {
		vrec.tone_during = MAX(vrec.tone_during, amplitude);
	}
	vrec.window_at = 0;
	vrec.in_phase = vrec.quadrature = 0;
}

static void
vrec_tone_step(void)
{
	uint64_t now = now_us();

	if (vrec.tone_done || !vrec.tap.started || !vrec.note.started || vrec.frames < 48000) {
		return;
	}
	if (vrec.tone_began == 0) {
		if (now - vrec.call_began > 5000000) {
			vrec.window_at = 0;
			vrec.in_phase = vrec.quadrature = 0;
			vrec.tone_began = now;
			vrec.tone_left = 50;
			tell("adsp: voice: rec: one second of a soft 480 Hz tone into the uplink (the other side hears it)\n");
		}
		return;
	}
	if (now - vrec.tone_began < 2000000) {
		return;
	}
	vrec.tone_done = true;
	tell("adsp: voice: rec: 480 Hz in the uplink's tap: amplitude %u before the tone, %u with it (%u was sent; %u buffers of %u done, "
	    "%u not ok): %s\n", vrec.tone_before, vrec.tone_during, VREC_TONE_PEAK, vrec.note_done, vrec.note_sent, vrec.note_bad,
	    vrec.tone_during > 300 && vrec.tone_during > 4 * vrec.tone_before ? "THE NOTICE'S WAY INTO THE UPLINK WORKS" :
	    "THE TONE IS NOT THERE: the other side would not hear the notice");
}

/* what came since the last line */
static void
vrec_say(void)
{
	uint64_t now = now_us(), ms = (now - vrec.said) / 1000, n = vrec.frames - vrec.frames_said;

	tell("adsp: voice: rec: %u buffers so far (%u not ok, the last status %#x), %llu frames in %llu ms = %llu a second; uplink: peak "
	    "%u, average %llu; downlink: peak %u, average %llu (of 32768)\n", vrec.taken, vrec.tap_bad, vrec.tap_status, n, ms,
	    ms ? n * 1000 / ms : 0, vrec.peak[0], n ? vrec.sum[0] / n : 0, vrec.peak[1], n ? vrec.sum[1] / n : 0);
	vrec.said = now;
	vrec.frames_said = vrec.frames;
	bzero(vrec.peak, sizeof(vrec.peak));
	bzero(vrec.sum, sizeof(vrec.sum));
}

static bool
vrec_tap_up(void)
{
	const struct vrec_graph *g = &vrec_taps[(vrec.first + vrec.tries) % 2];

	vrec.tries++;
	if (!vrec_path_set(&vrec.tap, g, VREC_TAP_PORT, SPF_MODULE_RD_EP)) {
		return false;
	}
	vrec.filled = vrec.asked = vrec.taken = vrec.tap_bad = vrec.tap_status = 0;
	vrec.frames = vrec.frames_said = 0;
	vrec.window_at = 0;
	vrec.in_phase = vrec.quadrature = 0;
	bzero(vrec.peak, sizeof(vrec.peak));
	bzero(vrec.sum, sizeof(vrec.sum));
	if (!vrec_path_up(&vrec.tap)) {
		vrec_path_down(&vrec.tap);
		return false;
	}
	vrec.tap_began = vrec.said = now_us();
	tell("adsp: voice: rec: THE CALL'S TAP IS OPEN (%s, endpoint %#x): channel 0 the uplink, 1 the downlink\n", g->name, vrec.tap.endpoint);
	return true;
}

static void
vrec_tap_look(void)
{
	uint32_t filled = __atomic_load_n(&vrec.filled, __ATOMIC_ACQUIRE);

	while (vrec.taken != filled) {
		uint32_t slot = vrec.taken % VREC_TAP_BUFFERS, n = MIN(vrec.size[slot], 4 * VREC_PERIOD) / 4;
		const int16_t *s = (const int16_t *)(vrec.memory + slot * VREC_PAGE);
		uint64_t at = vrec_ring_written;

		flush_dcache64((addr64_t)(vm_offset_t)s, 4 * VREC_PERIOD, FALSE);
		for (uint32_t i = 0; i < n; i++) {
			for (unsigned c = 0; c < 2; c++) {
				uint32_t level = (uint32_t)(s[2 * i + c] < 0 ? -s[2 * i + c] : s[2 * i + c]);

				vrec.peak[c] = MAX(vrec.peak[c], level);
				vrec.sum[c] += level;
				if (vrec_ring != NULL) {
					vrec_ring[2 * ((at + i) % VREC_RING) + c] = s[2 * i + c];
				}
			}
			if (vrec.level == 2 && !vrec.tone_done) {
				vrec_tone_look(s[2 * i]);
			}
		}
		if (vrec_ring != NULL) {
			__atomic_store_n(&vrec_ring_written, at + n, __ATOMIC_RELEASE);
		}
		vrec.frames += n;
		vrec.taken++;
	}
	while (vrec.asked - vrec.taken < VREC_TAP_BUFFERS) {
		uint64_t address = VREC_DSP_ADDRESS + VREC_PAGE * (vrec.asked % VREC_TAP_BUFFERS);
		const uint32_t buffer[8] = { (uint32_t)address, (uint32_t)(address >> 32), vrec.handle, 4 * VREC_PERIOD };

		gpr_ask(VREC_TAP_PORT, vrec.tap.endpoint, DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2, buffer, sizeof(buffer), 0);
		vrec.asked++;
	}
	if (vrec.frames == 0 && now_us() - vrec.tap_began > 2000000) {
		tell("adsp: voice: rec: THE TAP GIVES NOTHING in 2 s (%u buffers asked, %u back, %u not ok, the last status %#x)\n", vrec.asked,
		    vrec.taken, vrec.tap_bad, vrec.tap_status);
		vrec_path_down(&vrec.tap);
	} else if (now_us() - vrec.said >= 5000000) {
		vrec_say();
	}
}

/* ---- the call (voice_graphs(), its thread) ------------------------------------------------------------------------------- */

/* the call's graphs are up. stream: the voice calibration is mapped, so the DSP's stream goes through touch's bank */
static void
vrec_call_up(bool stream)
{
	if (vrec.level == 0) {
		return;
	}
	vrec.tap_dead = vrec.note_dead = vrec.tone_done = false;
	vrec.tries = 0;
	vrec.note_done = vrec.note_sent = vrec.note_bad = vrec.note_status = 0;
	vrec.tone_began = 0;
	vrec.tone_left = vrec.tone_at = vrec.tone_before = vrec.tone_during = 0;
	vrec.call_began = vrec.note_moved = now_us();
	if (!stream) {
		tell("adsp: voice: rec: no tap in this call: the voice calibration, whose mapping it goes beside, is not mapped\n");
		return;
	}
	if (!vrec_memory_up()) {
		vrec_memory_down();
		return;
	}
	if (vrec.level >= 2 && vrec_path_set(&vrec.note, &vrec_note_graph, VREC_NOTE_PORT, SPF_MODULE_WR_EP)) {
		if (vrec_path_up(&vrec.note)) {
			vrec_note_read = __atomic_load_n(&vrec_note_written, __ATOMIC_ACQUIRE);
			tell("adsp: voice: rec: the way into the uplink is open (%s, endpoint %#x)\n", vrec_note_graph.name, vrec.note.endpoint);
		} else {
			vrec_path_down(&vrec.note);
			tell("adsp: voice: rec: NO WAY INTO THE UPLINK: the other side could not hear that it is recorded: iOS is not offered "
			    "the recording\n");
		}
	}
	__atomic_store_n(&vrec.in_call, true, __ATOMIC_RELEASE);
}

/* again and again while the call has audio: how long the caller may sleep, in ms */
static uint32_t
vrec_tick(void)
{
	bool want;

	if (!vrec.in_call) {
		return 20;
	}
	want = vrec.level < 3 || vrec_reader;
	if (want && !vrec.tap.started && !vrec.tap_dead) {
		if (vrec.tries >= 2) {
			tell("adsp: voice: rec: NO TAP in this call: neither of the record subgraphs works\n");
			vrec.tap_dead = true;
		} else {
			vrec_tap_up();
		}
	} else if (!want && vrec.tap.started) {
		vrec_say();
		vrec_path_down(&vrec.tap);
		vrec.tries--;           /* (it worked: the same one again) */
		tell("adsp: voice: rec: iOS reads no more: the tap closed\n");
	}
	if (vrec.tap.started) {
		vrec_tap_look();
	}
	if (vrec.level == 2) {
		vrec_tone_step();
	}
	if (vrec.note.started) {
		vrec_note_pump();
	}
	return vrec.tap.started || vrec.note.started ? 5 : 20;
}

/* before the call's own graphs go down (they are what ours hang on) */
static void
vrec_call_down(void)
{
	if (!vrec.in_call) {
		return;
	}
	__atomic_store_n(&vrec.in_call, false, __ATOMIC_RELEASE);
	if (vrec.tap.started) {
		vrec_say();
	}
	vrec_path_down(&vrec.note);
	vrec_path_down(&vrec.tap);
	vrec_memory_down();
}

/* ---- the devices for iOS (voice_rec=3) ------------------------------------------------------------------------------------- */

/* a call's sound is for the daemons that record it alone, whatever the node's mode lets through */
static bool
vrec_allowed(void)
{
	char name[32] = "";

	proc_selfname(name, sizeof(name));
	return strncmp(name, "avconferenced", sizeof(name)) == 0 || strncmp(name, "callservicesd", sizeof(name)) == 0;
}

static bool
vrec_note_goes(void)
{
	return __atomic_load_n(&vrec.in_call, __ATOMIC_ACQUIRE) && vrec.note.started && !vrec.note_dead;
}

static int
vrec_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (!vrec_allowed()) {
		return EPERM;
	}
	if (!vrec_note_goes()) {
		return ENXIO;           /* (no call, or one whose other side could not hear the notice) */
	}
	if (vrec_reader) {
		return EBUSY;
	}
	vrec_ring_read = __atomic_load_n(&vrec_ring_written, __ATOMIC_ACQUIRE);
	vrec_reader_us = now_us();
	vrec_untold = false;
	vrec_reader = true;
	return 0;
}

static int
vrec_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	vrec_reader = false;
	return 0;
}

/* whole frames {uplink, downlink}, 48 kHz: never waits (nothing yet: no bytes); ENXIO once the call is over */
static int
vrec_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint64_t have = __atomic_load_n(&vrec_ring_written, __ATOMIC_ACQUIRE) - vrec_ring_read, want = (uint64_t)uio_resid(uio) / 4;
	int error = 0;

	if (have == 0 && !__atomic_load_n(&vrec.in_call, __ATOMIC_ACQUIRE)) {
		return ENXIO;
	}
	if (!vrec_untold && __atomic_load_n(&vrec.in_call, __ATOMIC_ACQUIRE) && (vrec.note_dead ||
	    (now_us() - vrec_reader_us > 10000000 && (vrec_note_us == 0 || vrec_note_us + 15000000 < vrec_reader_us)))) {
		vrec_untold = true;
		tell("adsp: voice: rec: THE RECORDING IS CUT OFF: %s\n", vrec.note_dead ? "the notice's way into the uplink is gone" :
		    "no notice went into the uplink: the other side was not told");
	}
	if (vrec_untold) {
		return ENXIO;
	}
	if (have > VREC_RING - 4 * VREC_PERIOD) {
		vrec_ring_read += have - VREC_PERIOD;   /* (too late: the newest period on) */
		have = VREC_PERIOD;
	}
	while (want > 0 && have > 0 && error == 0) {
		uint64_t at = vrec_ring_read % VREC_RING, n = MIN(MIN(want, have), VREC_RING - at);

		error = uiomove((caddr_t)&vrec_ring[2 * at], (int)(4 * n), uio);
		vrec_ring_read += n;
		want -= n;
		have -= n;
	}
	return error;
}

static int
vrec_note_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (!vrec_allowed()) {
		return EPERM;
	}
	if (!vrec_note_goes()) {
		return ENXIO;
	}
	if (vrec_writer) {
		return EBUSY;
	}
	vrec_writer = true;
	return 0;
}

static int
vrec_note_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	vrec_writer = false;
	return 0;
}

/* 48 kHz 16-bit mono: takes what there is room for and never waits (none: no bytes); ENXIO when the way is gone */
static int
vrec_note_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint64_t written = vrec_note_written, want = (uint64_t)uio_resid(uio) / 2;
	uint64_t room = VREC_NOTE_RING - (written - __atomic_load_n(&vrec_note_read, __ATOMIC_ACQUIRE));
	int error = 0;

	if (!vrec_note_goes()) {
		return ENXIO;
	}
	while (want > 0 && room > 0 && error == 0) {
		uint64_t at = written % VREC_NOTE_RING, n = MIN(MIN(want, room), VREC_NOTE_RING - at);

		if ((error = uiomove((caddr_t)&vrec_note_ring[at], (int)(2 * n), uio)) == 0) {
			written += n;
			want -= n;
			room -= n;
		}
	}
	if (written != vrec_note_written) {
		vrec_note_us = now_us();
	}
	__atomic_store_n(&vrec_note_written, written, __ATOMIC_RELEASE);
	return error;
}

static const struct cdevsw vrec_cdevsw = {
	.d_open = vrec_dev_open, .d_close = vrec_dev_close, .d_read = vrec_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
}, vrec_note_cdevsw = {
	.d_open = vrec_note_open, .d_close = vrec_note_close, .d_read = eno_rdwrt, .d_write = vrec_note_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* once, with the voice thread */
static void
vrec_start(void)
{
	static bool begun;
	uint32_t graph = 1;
	int major, note_major;

	if (begun || !PE_parse_boot_argn("voice_rec", &vrec.level, sizeof(vrec.level)) || vrec.level == 0) {
		return;
	}
	begun = true;
	PE_parse_boot_argn("voice_rec_graph", &graph, sizeof(graph));
	vrec.first = graph == 2;
	if (vrec.level > 2) {
		vrec.level = 3;
		vrec_ring = kalloc_data(VREC_RING * 2 * sizeof(int16_t), Z_WAITOK | Z_ZERO);
		vrec_note_ring = kalloc_data(VREC_NOTE_RING * sizeof(int16_t), Z_WAITOK | Z_ZERO);
		major = cdevsw_add(-1, &vrec_cdevsw);
		note_major = cdevsw_add(-1, &vrec_note_cdevsw);
		if (vrec_ring == NULL || vrec_note_ring == NULL || major < 0 || note_major < 0 ||
		    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-callrec") == NULL ||
		    devfs_make_node(makedev(note_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-callnote") == NULL) {
			tell("adsp: voice: rec: the devices cannot be made: only measured (voice_rec=1)\n");
			vrec.level = 1;
		}
	}
	tell("adsp: voice: rec: voice_rec=%u: %s\n", vrec.level, vrec.level == 1 ? "a call's two sides are tapped and measured, nothing kept" :
	    vrec.level == 2 ? "measured, and a second of a soft tone into the uplink" : "a call's two sides for iOS's recording");
}
