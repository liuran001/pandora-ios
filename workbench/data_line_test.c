/* Which SIM mobile data goes over when iOS may switch it (drivers/board/data_line.h). */
#include <stdio.h>
#include <stdlib.h>

#include "../drivers/board/data_line.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define S 1000000ull

static struct hakios_data_line l;
static struct hakios_data_line_in in;
static uint64_t now;

/* so many seconds of it, looked at ten times a second; the line at their end, or -1 when it was not the same all along */
static int
run(unsigned seconds)
{
	int first = hakios_data_line_now(&l, &in, now), line = first;
	bool same = true;

	for (unsigned i = 0; i < seconds * 10; i++) {
		now += S / 10;
		line = hakios_data_line_now(&l, &in, now);
		same = same && line == first;
	}
	return same ? line : -1;
}

static void
fresh(int chosen, bool both, bool switching)
{
	l = (struct hakios_data_line){ .chosen = -1 };
	in = (struct hakios_data_line_in){ chosen, both, switching, { true, true }, { false, false } };
	now = 5 * S;
}

int
main(void)
{
	/* what the user chose, and nothing else, while the switch is off or there is one SIM */
	fresh(1, true, false);
	CHECK(run(10) == 1);
	in.registered[1] = false;
	CHECK(run(300) == 1);
	in.calling[0] = true;
	CHECK(run(300) == 1);
	fresh(1, false, true);
	CHECK(run(100) == 0);
	in.registered[0] = false;
	CHECK(run(100) == 0);

	for (int c = 0; c < 2; c++) {
		/* lost for a moment: nothing; for longer: the other; back for a moment: still the other; for longer: back */
		fresh(c, true, true);
		CHECK(run(10) == c);
		in.registered[c] = false;
		CHECK(run(14) == c);
		in.registered[c] = true;
		CHECK(run(5) == c);
		in.registered[c] = false;
		CHECK(run(14) == c);
		(void)run(2);
		CHECK(run(100) == !c);
		in.registered[c] = true;
		CHECK(run(20) == !c);
		in.registered[c] = false;
		CHECK(run(20) == !c);
		in.registered[c] = true;
		(void)run(31);
		CHECK(run(60) == c);

		/* both lost: it stays where it is; the other gone while it carries the data and the chosen one there: at once back */
		in.registered[0] = in.registered[1] = false;
		CHECK(run(60) == c);
		in.registered[!c] = true;
		(void)run(1);
		CHECK(run(10) == !c);
		in.registered[!c] = false;
		CHECK(run(30) == !c);
		in.registered[c] = true;
		(void)run(1);
		CHECK(run(10) == c);

		/* after the start the chosen line may take a minute */
		fresh(c, true, true);
		in.registered[c] = false;
		CHECK(run(59) == c);
		(void)run(2);
		CHECK(run(10) == !c);

		/* a call on the other line: for as long as it lasts; one on the chosen line, or a short one: nothing */
		fresh(c, true, true);
		CHECK(run(5) == c);
		in.calling[c] = true;
		CHECK(run(60) == c);
		in.calling[c] = false;
		in.calling[!c] = true;
		CHECK(run(2) == c);
		in.calling[!c] = false;
		CHECK(run(10) == c);
		in.calling[!c] = true;
		(void)run(4);
		CHECK(run(600) == !c);
		in.calling[!c] = false;
		CHECK(run(10) == c);

		/* another line chosen, or the switch turned off, is followed at once */
		in.registered[c] = false;
		(void)run(20);
		CHECK(run(5) == !c);
		in.switching = false;
		CHECK(run(5) == c);
		in.switching = true;
		in.registered[c] = true;
		CHECK(run(5) == c);
		in.chosen = !c;
		CHECK(run(5) == !c);
	}

	/* whatever comes: a line there is, and with the switch off the chosen one */
	srand(1);
	fresh(0, true, true);
	for (int i = 0; i < 2000000; i++) {
		int line;

		switch (rand() % 200) {
		case 0: in.chosen = rand() & 1; break;
		case 1: in.both = rand() % 8 != 0; break;
		case 2: in.switching = rand() % 8 != 0; break;
		case 3: in.registered[rand() & 1] ^= true; break;
		case 4: in.calling[rand() & 1] ^= true; break;
		}
		now += (uint64_t)(rand() % 2000000);
		line = hakios_data_line_now(&l, &in, now);
		CHECK(line == 0 || (line == 1 && in.both));
		CHECK(in.switching || !in.both || line == in.chosen);
	}
	printf("data_line_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
