/* The client clock and the snapshot history, without an engine. */
#include "g_local.h"
#include <assert.h>
#include <stdio.h>

static ul_clock_t c;
static q2c_input_t p;
static uint32_t base;       // so that every case also runs across the 32-bit wrap

static void start(void)
{
	c = (ul_clock_t){0};
	p = (q2c_input_t){0};
}

// One packet with a single 10 ms command arrives at `now`, echoing a snapshot.
static void packet(unsigned now, unsigned snapshot)
{
	p.sequence++;
	p.source = Q2C_PRIMARY;
	p.later = 0;
	p.simulation = p.received = base + now;
	p.ack = snapshot / UL_TICK;
	p.snapshot = p.sent = base + snapshot;
	p.interval = snapshot ? UL_TICK : 0;
	UL_Observe(&c, &p, 10);
}

// A client with a steady path. Snapshots show up `down` ms after they were
// taken and packets need `up` ms. The screen is 100 ms behind the snapshot.
static unsigned play(unsigned from, unsigned to, unsigned down, unsigned up)
{
	for (; from < to; from += 10)
		packet(from + up, (from - down) / UL_TICK * UL_TICK);
	return from;
}

static void near(float value, float expected, float margin)
{
	if (fabsf(value - expected) > margin) {
		fprintf(stderr, "%g is not within %g of %g\n", value, margin, expected);
		abort();
	}
}

static void steady(void)
{
	start();
	assert(UL_Rewind(&c, base) == 0);
	packet(1000, 800);
	assert(UL_Rewind(&c, base + 1000) == 0);       // not settled yet

	// Path plus one tick plus the age of the last frame, wherever in a tick the shot is.
	for (unsigned path = 0; path <= 200; path += 50) {
		start();
		for (unsigned now = play(1000, 3000, path / 2, path / 2); now < 4000; now += 10) {
			play(now, now + 10, path / 2, path / 2);
			near(UL_Rewind(&c, p.simulation), path + 100 + UL_DRAW, 10);
		}
	}
	// A shot that waits for the weapon still shows what its aim was based on.
	near(UL_Rewind(&c, p.simulation + 60), 200 + 100 + UL_DRAW + 60, 10);
	assert(UL_Rewind(&c, p.simulation + 5000) == UL_MAX_MS);
}

// cl_maxfps 120, 90 and 66. R1Q2 sends every command, and then their length must
// not matter. Q2PRO sends several at once.
static void rates(void)
{
	for (unsigned msec = 8; msec <= 15; msec += msec == 8 ? 3 : 4) {
		for (unsigned bundle = 1; bundle <= 3; bundle++) {
			start();
			for (unsigned now = 1000; now < 5000 || c.shown > 50; now += bundle * msec) {
				p.sequence++;
				p.source = Q2C_PRIMARY;
				p.simulation = base + now + 50;
				p.ack = (now - 50) / UL_TICK;
				p.snapshot = base + p.ack * UL_TICK;
				p.interval = UL_TICK;
				for (unsigned left = bundle; left--;) {
					p.later = left * msec;
					UL_Observe(&c, &p, msec);
				}
			}
			near(c.path, 100, bundle * msec);
			near(UL_Rewind(&c, p.simulation) - c.path - UL_TICK, bundle > 1 ? msec * 0.5f : UL_DRAW, 0.01f);
		}
	}
}

static void phase_evidence(void)
{
	start();
	p.gap = 10;
	play(1000, 1500, 25, 25);
	assert(c.steady == 3);
	p.sequence++;
	packet(1535, 1400);
	assert(!c.steady);
	packet(1545, 1500);
	packet(1555, 1500);
	assert(c.steady == 2);
	packet(1565, 1500);
	assert(c.steady == 3);
	p.source = Q2C_REPEATED;
	UL_Observe(&c, &p, 10);
	assert(!c.steady);
	packet(1575, 1500);
	assert(!c.steady);
	play(1560, 1680, 25, 25);
	assert(c.steady == 3);
	p.gap = 90;
	packet(1785, 1700);
	assert(!c.steady);
	p.gap = 10;
	packet(1795, 1900);
	assert(!c.steady);
}

static void trouble(void)
{
	// A move without a usable echo gets the usual path of this client.
	start();
	play(1000, 3000, 50, 50);
	packet(3050, 0);
	assert(!c.exact);
	near(UL_Rewind(&c, p.simulation), 100 + 100 + UL_DRAW, 10);

	// Commands the engine invents carry the old aim, so its time stays.
	start();
	play(1000, 3000, 50, 50);
	ul_clock_t before = c;
	p.sequence++;
	p.source = Q2C_REPEATED;
	p.simulation += 40;
	UL_Observe(&c, &p, 10);
	assert(UL_Rewind(&c, p.simulation) == UL_Rewind(&before, p.simulation));

	// One lost snapshot stops the screen. Two ticks later that is worth 100 ms.
	start();
	play(1000, 3000, 50, 50);
	float usual = UL_Rewind(&c, p.simulation);
	for (unsigned now = 3000; now < 3150; now += 10)
		packet(now + 50, 2900);
	near(UL_Rewind(&c, p.simulation), usual + 90, 11);
	// Echoing it forever does not buy more.
	for (unsigned now = 3150; now < 6000; now += 10)
		packet(now + 50, 2900);
	assert(UL_Rewind(&c, p.simulation) <= usual + UL_TICK + 10);

	// A sudden delay is believed up to one tick, and learned when it lasts.
	start();
	play(1000, 4000, 25, 25);
	packet(4000 + 225, 3900);
	near(c.path, c.lowest[0] + UL_TICK, 0.01f);
	play(4010, 12000, 25, 175);
	near(UL_Rewind(&c, p.simulation), 200 + 100 + UL_DRAW, 10);
}

static ul_history_t h;

static void sample(unsigned time, float x, float top)
{
	ul_sample_t s = {.time = base + time, .origin = {x}, .maxs = {16, 16, top}};
	UL_Append(&h, &s);
}

static float at(unsigned now, float age)
{
	ul_sample_t s;
	return UL_Select(&h, base + now, age, &s) ? s.origin[0] : -1;
}

static void history(void)
{
	h = (ul_history_t){0};
	assert(at(0, 0) == -1);
	for (unsigned i = 0; i < 20; i++)
		sample(1000 + 100 * i, 10 * i, i % 2 ? 4 : 32);
	assert(at(2900, 0) == 190 && at(2950, 0) == 190 && at(2950, 50) == 190);
	assert(at(2900, 100) == 180 && at(2900, 400) == 150);
	near(at(2900, 250), 165, 0.001f);
	near(at(2960, 85), 187.5f, 0.001f);
	assert(at(2900, 700) == 120 && at(2900, 701) == -1);

	// The hull of the older snapshot counts until the newer one is reached.
	ul_sample_t s;
	assert(UL_Select(&h, base + 2900, 99, &s) && s.maxs[2] == 32);
	assert(UL_Select(&h, base + 2900, 0, &s) && s.maxs[2] == 4);

	// A jump is drawn at its end at once. So is the first position.
	sample(3000, 1000, 32);
	h.samples[h.head].jumped = true;
	assert(at(3000, 99) == 1000 && at(3000, 100) == 190);
	sample(3300, 2000, 32);
	assert(h.count == 1 && at(3300, 99) == 2000 && at(3300, 100) == -1);
}

static void chain_window(void)
{
	ul_chain_window_t window;
	ul_clock_t clock = {.exact = true, .msec = 10, .path = 60, .lowest = {55, 60}};

	assert(!UL_ChainWindow(&clock, 175, 0, &window));
	assert(!UL_ChainWindow(&clock, 110, 110, &window));
	assert(UL_ChainWindow(&clock, 175, 110, &window));
	assert(window.budget == 60 && window.excess == 50 && window.ticks == 0);
	assert(UL_ChainWindow(&clock, 145, 110, &window));
	assert(window.budget == 35 && window.excess == 35);
	assert(UL_ChainWindow(&clock, 210, 120, &window));
	assert(window.excess == 40 && window.ticks == 1);
	clock.path = 20;
	clock.lowest[1] = 10;
	assert(!UL_ChainWindow(&clock, 165, 110, &window));
	clock.path = 21;
	assert(UL_ChainWindow(&clock, 165, 110, &window));
	clock.exact = false;
	assert(!UL_ChainWindow(&clock, 165, 110, &window));
}

int main(void)
{
	chain_window();
	const uint32_t bases[] = {0, 0xfffff000u, 0xffffff9cu};
	for (unsigned i = 0; i < 3; i++) {
		base = bases[i];
		steady();
		rates();
		phase_evidence();
		trouble();
		history();
	}
	puts("PASS clock and history");
	return 0;
}
