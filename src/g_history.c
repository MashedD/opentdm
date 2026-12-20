/* What a 10 Hz client had on screen, and when. GPL-2.0-or-later.
 *
 * A client draws other players between its two newest snapshots. It starts at
 * the older one when the newer one arrives and needs a whole tick to reach it.
 * So the screen trails the world by the path both ways plus one tick, whatever
 * the frame rate, the command rate or the moment of the shot. */
#include "g_local.h"

#define WINDOW 32           // snapshots per minimum of the path

static float clamp(float value, float low, float high) {
    return value < low ? low : value > high ? high : value;
}

// Commands carry their exact durations. Added up, they tell how long ago a
// snapshot reached the client, undisturbed by uneven frames or late delivery.
static void observe_packet(ul_clock_t *c, const q2c_input_t *p, float elapsed) {
    unsigned count = c->packet.sequence ? p->sequence - c->packet.sequence : 1;

    // A recovered packet, withheld input or a missing snapshot is poor
    // evidence of the normal phase of the weapon relative to the sends.
    if (count != 1 || c->gap || p->source != Q2C_PRIMARY || !p->ack ||
            p->interval != UL_TICK || (p->ack - c->ack) > 1 ||
            !p->gap || p->gap > UL_TICK / 2 || !elapsed || elapsed > UL_TICK / 2) {
        c->steady = 0;
    } else if (c->steady < 3) {
        c->steady++;
    }

    if (c->gap) {
        elapsed = fmaxf(elapsed, count * c->spacing);
    } else {
        c->spacing += (elapsed / count - c->spacing) / (c->spacing ? 8 : 1);
    }
    c->gap = false;
    c->shown += elapsed;
    c->exact = p->ack && p->interval == UL_TICK && (!c->echoes || (int32_t)(p->ack - c->ack) >= 0);
    if (!c->exact) {
        return;
    }

    qboolean fresh = !c->echoes || p->ack != c->ack;
    if (fresh) {
        // It arrived during the commands in this packet. The clock running
        // since the previous snapshot usually tells when.
        c->shown = c->echoes ? clamp(c->shown - (p->snapshot - c->snapshot), 0, elapsed) : elapsed / 2;
        c->ack = p->ack;
        c->snapshot = p->snapshot;
    }

    // A path can get longer, but one move cannot claim more than a tick over
    // the best of the last few seconds.
    float path = fmaxf(0, p->simulation - p->snapshot - c->shown);
    if (fresh) {
        if (!c->echoes) {
            c->usual = c->lowest[0] = c->lowest[1] = path;
        }
        if (c->window++ == WINDOW) {
            c->lowest[1] = c->lowest[0];
            c->lowest[0] = path;
            c->window = 1;
        }
        c->lowest[0] = fminf(c->lowest[0], path);
        if (c->echoes < 3) {
            c->echoes++;
        }
    }
    c->path = fminf(path, fminf(c->lowest[0], c->lowest[1]) + UL_TICK);
    c->usual += (c->path - c->usual) / 8;
}

void UL_Observe(ul_clock_t *c, const q2c_input_t *p, unsigned msec) {
    // The engine repeats the last known command, aim included, when too many
    // were lost. The moment that aim belongs to does not change.
    if (p->source == Q2C_REPEATED) {
        c->gap = true;
        c->steady = 0;
        return;
    }
    if (p->sequence != c->packet.sequence) {
        observe_packet(c, p, msec + p->later);
        c->bundled -= c->bundled > 0;
    } else if (p->source == Q2C_PRIMARY && c->packet.source == Q2C_PRIMARY) {
        c->bundled = 8;
    }
    c->packet = *p;
    c->msec = msec;
}

/**
 * How many ms before now the world looked the way the shooter saw it when
 * making the newest command. Zero until the clock has settled.
 */
float UL_Rewind(const ul_clock_t *c, uint32_t now) {
    if (c->echoes < 3) {
        return 0;
    }

    // The last frame before the command showed the target. A client that bundles
    // commands sends them up to one command late, and the snapshot it names can
    // be newer than the aim. Half a command covers both.
    float since = c->packet.later + (c->bundled ? c->msec * 0.5f : UL_DRAW);
    float waited = now - c->packet.simulation;          // for the weapon
    float stalled = 0;
    if (c->exact) {
        // Without a newer snapshot the screen stops at the last one.
        stalled = clamp(c->shown - since - UL_TICK, 0, UL_TICK);
    }
    return fminf(waited + (c->exact ? c->path : c->usual) + since + UL_TICK + stalled, UL_MAX_MS);
}

// Both players wait for the next weapon tick. Only extra travel time
// qualifies for a rewind. Ignore variation within one command if the
// connection already meets the target in either recent window.
qboolean UL_ChainWindow(const ul_clock_t *clock, float screen, float lead_ms, ul_chain_window_t *out) {
    float target = lead_ms - UL_TICK;
    float excess = clock->path - target;

    if (!clock->exact || target < 0 || screen <= lead_ms || excess <= 0) {
        return false;
    }
    if (excess <= clock->msec && fminf(clock->lowest[0], clock->lowest[1]) <= target) {
        return false;
    }

    out->budget = fminf(screen - lead_ms, clock->path);
    out->excess = fminf(excess, out->budget);
    out->ticks = (unsigned)(screen - UL_TICK) / UL_TICK;
    return true;
}

void UL_Append(ul_history_t *h, const ul_sample_t *sample) {
    if (h->count && sample->time - h->samples[h->head].time != UL_TICK) {
        h->count = 0;
    }
    h->head = (h->head + 1) % UL_SAMPLES;
    h->samples[h->head] = *sample;
    if (!h->count) {
        h->samples[h->head].jumped = true;
    }
    if (h->count < UL_SAMPLES) {
        h->count++;
    }
}

/**
 * Blend the two snapshots around a moment like the client does. Fails for a
 * moment before the first one, which no screen has shown.
 */
qboolean UL_Select(const ul_history_t *h, uint32_t now, float age, ul_sample_t *out) {
    for (unsigned i = 0; i < h->count; i++) {
        const ul_sample_t *next = &h->samples[(h->head + UL_SAMPLES - i) % UL_SAMPLES];
        float after = age - (now - next->time);         // ms from the moment to this sample

        if (after >= UL_TICK) {
            continue;
        }
        *out = *next;
        if (after <= 0 || next->jumped) {
            return true;
        }
        if (i + 1 == h->count) {
            return false;
        }
        const ul_sample_t *prev = &h->samples[(h->head + UL_SAMPLES - i - 1) % UL_SAMPLES];
        for (int axis = 0; axis < 3; axis++) {
            out->origin[axis] -= after / UL_TICK * (next->origin[axis] - prev->origin[axis]);
            out->angles[axis] -= after / UL_TICK * (next->angles[axis] - prev->angles[axis]);
        }
        // A hull changes at once. The new one counts when it is fully drawn.
        VectorCopy(prev->mins, out->mins);
        VectorCopy(prev->maxs, out->maxs);
        return true;
    }
    return false;
}
