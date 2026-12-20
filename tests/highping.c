/* Score the shot clock against a modeled 10 Hz client at up to 200 ms RTT.
 * The client clamps its render clock like Q2PRO, R1Q2 and the original game.
 * After a dropped snapshot it starts from the old_origin sent by OpenTDM, which
 * is the position of the previous tick, so it still blends one full tick. */
#include "g_local.h"
#include <assert.h>

#define TICK 100
#define SECONDS 400
#define TICKS (SECONDS * 1000 / TICK)
#define PACKETS (SECONDS * 1000)

typedef struct {
	const char *name;
	int rtt, jitter, loss;       // ms, +-ms each way, tenths of a percent each way
	int frame, vary, packet;     // ms per command, +-ms, minimum ms between packets
	int draw;                    // ms between draws, at most one command
	float limit;                 // mean error in units
} path_t;

typedef struct {
	unsigned at, commands, durations[8], total, ack;
	float drawn;                 // target position when the newest command was built
	qboolean lost;
} sent_t;

typedef struct {
	unsigned shots, live, clipped, estimated;
	float errors[TICKS];
	double total;
} score_t;

static sent_t sent[PACKETS];
static unsigned arrival[TICKS];  // 0 when lost
static unsigned seed;

static unsigned roll(unsigned range)
{
	seed = seed * 1664525u + 1013904223u;
	return ((uint64_t)seed * range) >> 32;
}

static int transit(int base, int jitter)
{
	int v = base + (jitter ? (int)roll(2 * jitter + 1) - jitter : 0);
	return v > 0 ? v : 0;
}

// The same 400 units/s strafe as the real-client crossing.
static float target(unsigned tick)
{
	return 72 - 0.4f * abs((int)(tick * TICK % 720) - 360);
}

static int compare(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;
	return (x > y) - (x < y);
}

static unsigned run_client(const path_t *l)
{
	unsigned count = 0, newest = 0, clock = 0;
	unsigned command = 0, due = l->frame, packet = 0;
	float drawn = 0;
	sent_t next = {0};

	for (unsigned k = 1; k < TICKS; k++) {
		arrival[k] = k * TICK + transit(l->rtt / 2, l->jitter) + 1;
		if (k > 60 && (int)roll(1000) < l->loss)
			arrival[k] = 0;
	}
	for (unsigned t = 1000; t + 1000 < SECONDS * 1000; t += l->draw) {
		// Sequenced delivery. A snapshot older than the current one is dropped.
		for (unsigned k = newest + 1; k < TICKS && k * TICK <= t; k++) {
			if (!arrival[k] || arrival[k] > t)
				continue;
			qboolean overtaken = false;
			for (unsigned j = k + 1; j < k + 4 && j < TICKS; j++)
				overtaken |= arrival[j] && arrival[j] < arrival[k];
			if (overtaken)
				continue;
			newest = k;
		}
		if (!newest)
			continue;
		// Input is sampled before this pass of the client draws anything.
		command += l->draw;
		packet += l->draw;
		if (command >= due) {
			next.durations[next.commands++] = command;
			next.total += command;
			command = 0;
			due = l->frame + (l->vary ? (int)roll(2 * l->vary + 1) - l->vary : 0);
			next.drawn = drawn;
		}
		// Q2PRO holds finished commands until the next packet is due, whenever that is.
		if (next.commands && (packet >= (unsigned)l->packet || next.commands == 8)) {
			next.at = t;
			next.ack = newest;
			next.lost = count > 400 && (int)roll(1000) < l->loss;
			sent[++count] = next;
			next = (sent_t){0};
			packet = 0;
		}
		clock += l->draw;
		if (clock > newest * TICK)
			clock = newest * TICK;
		else if (clock + TICK < newest * TICK)
			clock = (newest - 1) * TICK;
		float lerp = (clock - (newest - 1) * TICK) / (float)TICK;
		float from = target(newest - 1);
		drawn = from + lerp * (target(newest) - from);
	}
	return count;
}

static void record(ul_history_t *ring, unsigned tick)
{
	ul_sample_t s = {.time = tick * TICK};
	s.origin[1] = target(tick);
	VectorSet(s.mins, -16, -16, -24);
	VectorSet(s.maxs, 16, 16, 32);
	UL_Append(ring, &s);
}

static void score_shots(const path_t *l, score_t *score)
{
	ul_clock_t clock = {0};
	ul_history_t ring = {0};
	const sent_t *source = NULL;
	unsigned last = 0, received = 0;

	memset(score, 0, sizeof(*score));
	seed = 0x51f15e5u + l->rtt * 131 + l->jitter * 17 + l->loss;
	unsigned count = run_client(l);
	static unsigned at[PACKETS];
	static unsigned queue[SECONDS * 1000 + 2000][8];
	memset(queue, 0, sizeof(queue));
	for (unsigned n = 1; n <= count; n++) {
		at[n] = sent[n].at + transit(l->rtt - l->rtt / 2, l->jitter) + 1;
		if (sent[n].lost)
			continue;
		unsigned i = 0;
		while (queue[at[n]][i])
			assert(++i < 8);
		queue[at[n]][i] = n;
	}
	unsigned tick = 0;
	for (unsigned now = 1; now < (TICKS - 20) * TICK; now++) {
		for (unsigned i = 0; i < 8 && queue[now][i]; i++) {
			unsigned n = queue[now][i];
			if (n <= last)
				continue;
			const sent_t *s = &sent[n];
			q2c_input_t packet = {
				.sequence = n, .received = now, .simulation = now, .gap = last ? now - received : 0,
				.ack = s->ack, .interval = TICK, .sent = s->ack * TICK, .snapshot = s->ack * TICK
			};
			// One duplicate of the previous packet, like the default client.
			if (last && n - last > 1) {
				const sent_t *backup = &sent[n - 1];
				unsigned later = s->total + backup->total;
				for (unsigned j = n - last; j > 2; j--) {
					packet.source = Q2C_REPEATED;
					packet.later = 0;
					UL_Observe(&clock, &packet, l->frame);
				}
				packet.source = Q2C_RECOVERED;
				for (unsigned j = 0; j < backup->commands; j++) {
					packet.later = later -= backup->durations[j];
					UL_Observe(&clock, &packet, backup->durations[j]);
				}
			}
			packet.source = Q2C_PRIMARY;
			unsigned rest = s->total;
			for (unsigned j = 0; j < s->commands; j++) {
				packet.later = rest -= s->durations[j];
				UL_Observe(&clock, &packet, s->durations[j]);
			}
			source = s;
			last = n;
			received = now;
		}
		if (now % TICK)
			continue;
		record(&ring, ++tick);
		if (now < 20000 || !source)
			continue;

		// A held machinegun fires inside each world tick, before the tick is recorded.
		ul_sample_t past;
		float rewind = UL_Rewind(&clock, now), used = target(tick);
		if (rewind && UL_Select(&ring, now, rewind, &past))
			used = past.origin[1];
		else
			score->live++;
		score->estimated += !clock.exact;
		score->clipped += rewind == UL_MAX_MS ||
			clock.path >= fminf(clock.lowest[0], clock.lowest[1]) + UL_TICK;
		float error = fabsf(used - source->drawn);
		score->errors[score->shots++] = error;
		score->total += error;
	}
	qsort(score->errors, score->shots, sizeof(float), compare);
}

int main(void)
{
	// cl_maxfps 66, 90 and 120, drawing freely or at 144. Q2PRO bundles commands, R1Q2 sends each.
	static const path_t links[] = {
		{"q2pro66", 100, 0, 0, 15, 1, 33, 1, 1.2}, {"q2pro90", 100, 0, 0, 11, 1, 33, 1, 1},
		{"q2pro120", 100, 0, 0, 8, 1, 33, 1, 0.8}, {"r1q2-66", 100, 0, 0, 15, 1, 1, 1, 0.6},
		{"r1q2-90", 100, 0, 0, 11, 1, 1, 1, 0.6}, {"r1q2-120", 100, 0, 0, 8, 1, 1, 1, 0.6},
		{"q2pro66-144", 200, 4, 5, 15, 1, 33, 7, 2.2}, {"r1q2-66-144", 200, 4, 5, 15, 1, 1, 7, 2.2},
		{"q2pro120-144", 200, 4, 5, 8, 1, 33, 7, 2.2}, {"r1q2-120-144", 200, 4, 5, 8, 1, 1, 7, 2.2},
		{"q2pro-jitter", 200, 10, 0, 11, 1, 33, 1, 2.5}, {"r1q2-jitter", 200, 10, 0, 11, 1, 1, 1, 1.6},
		{"q2pro-loss", 200, 0, 20, 8, 1, 33, 1, 0.8}, {"r1q2-loss", 200, 0, 20, 8, 1, 1, 1, 0.5},
		{"q2pro-both", 200, 20, 30, 15, 1, 33, 1, 3.6}, {"r1q2-both", 200, 20, 30, 15, 1, 1, 1, 2.4},
		{"uneven", 200, 5, 0, 20, 12, 33, 4, 2.7}, {"slow", 200, 10, 10, 33, 1, 33, 11, 3.8}
	};
	static score_t s;
	int failed = 0;

	puts("link,rtt,jitter,loss,shots,live,clipped,estimated,mean,median,p95,over8");
	for (unsigned i = 0; i < sizeof(links) / sizeof(*links); i++) {
		const path_t *l = &links[i];
		score_shots(l, &s);
		unsigned over = 0;
		for (unsigned j = 0; j < s.shots; j++)
			over += s.errors[j] > 8;
		float mean = s.total / s.shots, p95 = s.errors[s.shots * 95 / 100];
		printf("%s,%d,%d,%.1f,%u,%u,%u,%u,%.2f,%.2f,%.2f,%.1f%%\n", l->name, l->rtt, l->jitter,
		       l->loss / 10.0, s.shots, s.live, s.clipped, s.estimated, mean,
		       s.errors[s.shots / 2], p95, 100.0 * over / s.shots);
		failed |= mean > l->limit || s.live;
	}
	puts(failed ? "FAIL model" : "PASS model");
	return failed;
}
