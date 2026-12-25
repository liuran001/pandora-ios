/*
 * The slices of an SM8850's system cache (drivers/board/llcc8.h), compiled as it is, against a model of the block with four banks.
 *
 *   llcc8_test SCENARIO      one scenario a process
 */
#include "fakekernel.h"

static uint32_t reg[0x65000 / 4], written, stuck, version = 0x06030000, banks = 4;
static char text[16384];

static uint32_t
read_any(uint32_t at)
{
	return at == 0x64000 ? version : at == 0x6400c ? banks << 28 : reg[at / 4];
}

static uint32_t
read_every(uint32_t at)
{
	uint32_t v = read_any(at);

	/* (one bank is late: of three it says that it is done, of four not) */
	return at < 0x24000 && at % 0x1000 == 4 && at / 0x1000 == stuck ? v & ~(1u << 4 | 1u) : v;
}

static void
written_to(uint32_t at, uint32_t value)
{
	written++;
	if (at < 0x24000) {
		uint32_t id = at / 0x1000;

		if (at % 0x1000 == 0 && (value & 1) == 0 && (reg[at / 4] & 1) != 0) {
			/* on the trigger's way down; a slice without a size gets nothing */
			reg[(4 + at) / 4] = reg[(0x41000 + 64 * id + 0x14) / 4] != 0 ? 1u | 1u << 4 : 2u | 1u << 4;
		} else if (at % 0x1000 == 8) {
			reg[(at - 4) / 4] &= ~(1u << 4);
		}
	}
	reg[at / 4] = value;
}

#define LLCC8_READ(at)          read_any(at)
#define LLCC8_READ_ALL(at)      read_every(at)
#define LLCC8_WRITE(at, v)      written_to(at, v)
#define LLCC8_WAIT()            ((void)0)
#define LLCC8_SAY(...)          ((void)snprintf(text + strlen(text), sizeof(text) - strlen(text), __VA_ARGS__))
#include "board/llcc8.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static void
begin(void)
{
	for (uint32_t id = 0; id < 36; id++) {
		reg[(4 + 0x1000 * id) / 4] = 2;
	}
	stuck = ~0u;
}

static void
a_look(void)
{
	begin();
	CHECK(!llcc8_setup(1) && written == 0, "%u writes", written);
}

static void
all_of_it(void)
{
	uint32_t before;

	begin();
	reg[LLCC8_WRITE_ID / 4] = 1u << 9 | 1u << 25;
	CHECK(llcc8_setup(7), "%s", text);
	CHECK(reg[0x41050 / 4] == 1u << 12 && reg[0x41054 / 4] == 5120 * 1024 / 4 / 64 && reg[0x41048 / 4] == 0xffffffff, "the processors' slice");
	CHECK(reg[(0x41010 + 64 * 12) / 4] == (7u << 12 | 1u << 8) && reg[(0x41008 + 64 * 12) / 4] == 0x7fffffff &&
	    reg[(0x41014 + 64 * 12) / 4] == 31744 && reg[0xc004 / 4] == 2, "the island's: its numbers, and not turned on");
	CHECK(reg[LLCC8_WRITE_ID / 4] == (1u << 1 | 1u << 25), "write ids %#x: others' are left", reg[LLCC8_WRITE_ID / 4]);
	CHECK(reg[LLCC8_WRITE_CACHEABLE / 4] == 1u << 9 && reg[LLCC8_STALE / 4] == 1u << 1, "the GPU's writes, the processors' stale lines");
	for (unsigned i = 0; i < 6; i++) {
		CHECK(reg[(4 + 0x1000 * llcc8_slices[i].id) / 4] == (llcc8_slices[i].activate ? 1u : 2u), "slice %u", llcc8_slices[i].id);
		CHECK((reg[LLCC8_VICTIM_PRIO / 4] & reg[LLCC8_MRU_UNCAPPED / 4]) >> llcc8_slices[i].id & 1, "slice %u", llcc8_slices[i].id);
	}
	/* the kernel started a second time from the loader: active ones are not touched while they are in use */
	before = written;
	CHECK(llcc8_setup(4) && written == before, "%u more writes", written - before);
}

static void
a_part(void)
{
	begin();
	CHECK(!llcc8_setup(2), "the GPU's was not asked for");
	CHECK(reg[0x9004 / 4] == 2 && reg[0x1004 / 4] == 1, "only the processors'");
}

static void
another_block(void)
{
	begin();
	banks = 2;
	CHECK(!llcc8_setup(7) && written == 0, "two banks");
	banks = 4;
	version = 0x04010000;
	CHECK(!llcc8_setup(7) && written == 0, "another version");
}

static void
a_late_bank(void)
{
	begin();
	stuck = 9;
	CHECK(!llcc8_setup(7) && strstr(text, "NOT ACTIVE") != NULL, "the GPU's traffic is not marked: %s", text);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "a_look", a_look }, { "all_of_it", all_of_it }, { "a_part", a_part }, { "another_block", another_block }, { "a_late_bank", a_late_bank },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-14s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
