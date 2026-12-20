/* Reconstruct the world for hitscan shots and new projectiles. GPL-2.0-or-later. */
#include "g_local.h"
#include "g_tdm.h"
#include <stddef.h>

typedef int qhandle_t;
#define q_gameabi
#include "shared/gameext.h"
#undef q_gameabi

#define STEP 10             // ms that a projectile flies at a time
#define SURFACE 0.03125f    // traces stop this far from what they hit

typedef struct {
    edict_t *ent;
    ul_sample_t past;
} moved_t;

static const q2c_reconcile_v1_t *engine;    // what the server offers
static const q2c_reconcile_v1_t *api;       // the same, NULL unless the world runs at 10 Hz
static int fps;
static cvar_t *enabled, *projectiles, *cover, *lead, *chaingun;
static ul_clock_t clocks[MAX_CLIENTS];
static ul_history_t players[MAX_CLIENTS], brushes[MAX_EDICTS];
static uint32_t recorded;   // time of the newest sample

// PMove can change a player's position or stance several times between
// snapshots. A low-ping shot sees the last move the server had processed.
#define POSES 128          // more than 300 ms of moves at 250 packets/s plus snapshots
typedef struct {
    uint32_t time;
    qboolean frame;
    vec3_t origin, mins, maxs;
} pose_t;

typedef struct {
    pose_t poses[POSES];
    unsigned head, count;
} motion_t;

static motion_t motion[MAX_CLIENTS];

// The shot being traced, with the collision boxes it is tested against.
typedef struct {
    float lead_ms;
    qboolean active;
    qboolean live_cover;
    edict_t *shooter;
    float age;                  // ms from the tested moment to now
    q2c_box_t boxes[MAX_CLIENTS];
    const pose_t *confirm[MAX_CLIENTS];
    moved_t moved[MAX_EDICTS];
    unsigned num_moved;
} shot_t;

static shot_t shot;
typedef struct {
    unsigned count, limited;    // shots, and those that needed more than the limit
} tally_t;

// What "lagstats" shows a player. The game itself never looks at it.
static struct {
    uint32_t sequence;          // of the newest packet
    unsigned packets, lost;     // a packet that arrives after a newer one is lost
    float jitter;               // usual ms between a path and the average one
    uint32_t fired;             // when the newest hitscan shot was
    tally_t hitscan;
} stats[MAX_CLIENTS];

// Players who stand where an explosion met them.
static struct {
    qboolean moved;
    ul_sample_t other;          // the place not in use
} splash[MAX_CLIENTS];

DLL_EXPORT const game_export_ex_t *GetGameAPIEx(const game_import_ex_t *import) {
    static const game_export_ex_t exports = {
        .apiversion = GAME_API_VERSION_EX,
        .structsize = sizeof(exports),
    };

    engine = NULL;
    if (import && import->apiversion >= GAME_API_VERSION_EX_MINIMUM
            && import->structsize >= offsetof(game_import_ex_t, GetExtension) + sizeof(import->GetExtension)
            && import->GetExtension) {
        const q2c_reconcile_v1_t *ext = import->GetExtension(Q2C_RECONCILE_V1);
        if (ext && ext->structsize >= offsetof(q2c_reconcile_v1_t, SnapshotPair)) {
            engine = ext;
        }
    }
    return &exports;
}

static qboolean use_chain_history(int mod, float lead_ms) {
    return mod == MOD_CHAINGUN && chaingun->value && lead_ms >= UL_TICK;
}

static qboolean hitscan_enabled(void) {
    return api && enabled->value && lead->value < UL_MAX_MS;
}

void UL_PrintVersion(edict_t *ent) {
    const char *rule = "Off";

    if (hitscan_enabled()) {
        rule = use_chain_history(MOD_CHAINGUN, lead->value) ? "Standard + V5 chaingun" : "Standard";
    }
    gi.cprintf(ent, PRINT_HIGH, "OpenTDM %s\nLag comp | %s\n", OPENTDM_VERSION, rule);
}

void UL_Init(void) {
    enabled = gi.cvar("g_unlagged", "0", 0);
    g_unlagged = NULL;
    api = NULL;
    fps = 0;
    projectiles = gi.cvar("g_unlagged_projectiles", "0", 0);
    cover = gi.cvar("g_unlagged_cover", "35", 0);
    lead = gi.cvar("g_unlagged_lead", "110", 0);
    chaingun = gi.cvar("g_unlagged_chaingun", "0", 0);
}

/**
 * Every timing here relies on a tick of 100 ms, so any other frame rate turns
 * lag compensation off, and voting for it as well.
 */
void UL_SetFrameTime(void) {
    if (fps == SERVER_FPS) {
        return;
    }
    fps = SERVER_FPS;
    api = fps == 1000 / UL_TICK ? engine : NULL;
    g_unlagged = api ? enabled : NULL;
    UL_PrintVersion(NULL);
    if (!engine) {
        gi.dprintf("Lag compensation needs a server with the " Q2C_RECONCILE_V1 " extension"
                " (and a q2admin that passes it on).\n");
    } else if (!api) {
        gi.dprintf("Lag compensation needs sv_fps 10, not %d.\n", fps);
    }
}

qboolean UL_Active(void) {
    return hitscan_enabled();
}

void UL_NewMap(void) {
    memset(clocks, 0, sizeof(clocks));
    memset(players, 0, sizeof(players));
    memset(motion, 0, sizeof(motion));
    memset(brushes, 0, sizeof(brushes));
    memset(stats, 0, sizeof(stats));
    shot.active = false;
}

void UL_NewClient(edict_t *ent) {
    clocks[ent - g_edicts - 1] = (ul_clock_t){0};
    memset(&stats[ent - g_edicts - 1], 0, sizeof(stats[0]));
    UL_NewLife(ent);
}

void UL_NewLife(edict_t *ent) {
    players[ent - g_edicts - 1].count = 0;
    motion[ent - g_edicts - 1].count = 0;
}

static qboolean alive(const edict_t *ent) {
    return ent->inuse && ent->client && ent->solid == SOLID_BBOX && !ent->deadflag && ent->health > 0;
}

static void record(ul_history_t *history, const edict_t *ent, uint32_t now) {
    ul_sample_t s = {.time = now};

    s.jumped = ent->s.event == EV_PLAYER_TELEPORT || ent->s.event == EV_OTHER_TELEPORT;
    VectorCopy(ent->s.origin, s.origin);
    VectorCopy(ent->s.angles, s.angles);
    VectorCopy(ent->mins, s.mins);
    VectorCopy(ent->maxs, s.maxs);
    UL_Append(history, &s);
}

static void save_pose(motion_t *m, const edict_t *ent, uint32_t now, qboolean frame) {
    pose_t *p = &m->poses[m->head];
    // A packet may carry several commands. Only its final pose is observable.
    if (!m->count || frame || p->frame || p->time != now) {
        m->head = (m->head + 1) % POSES;
        if (m->count < POSES) {
            m->count++;
        }
        p = &m->poses[m->head];
    }
    p->time = now;
    p->frame = frame;
    VectorCopy(ent->s.origin, p->origin);
    VectorCopy(ent->mins, p->mins);
    VectorCopy(ent->maxs, p->maxs);
}

void UL_RecordMove(const edict_t *ent) {
    if (!api || !alive(ent)) {
        return;
    }
    motion_t *m = &motion[ent - g_edicts - 1];
    const pose_t *p = &m->poses[m->head];

    if (m->count && (!VectorCompare(ent->s.origin, p->origin)
            || !VectorCompare(ent->mins, p->mins) || !VectorCompare(ent->maxs, p->maxs))) {
        save_pose(m, ent, api->Time(), false);
    }
}

/**
 * Keep what goes into the snapshots of this tick.
 */
void UL_RecordFrame(void) {
    if (!api) {
        return;
    }

    uint32_t now = recorded = api->Time();
    for (int i = 1; i < globals.num_edicts && i < MAX_EDICTS; i++) {
        const edict_t *ent = &g_edicts[i];
        if (i <= game.maxclients) {
            if (alive(ent)) {
                record(&players[i - 1], ent, now);
                if (players[i - 1].count == 1) {
                    motion[i - 1].count = 0;
                }
                save_pose(&motion[i - 1], ent, now, true);
            } else {
                players[i - 1].count = 0;
                motion[i - 1].count = 0;
            }
        } else if (ent->inuse && ent->solid == SOLID_BSP) {
            record(&brushes[i], ent, now);
        } else {
            brushes[i].count = 0;
        }
    }
}

void UL_Command(edict_t *ent, const usercmd_t *cmd) {
    int i = ent - g_edicts - 1;
    const ul_clock_t *clock = &clocks[i];
    q2c_input_t packet;

    if (!api || !api->Input(ent, &packet)) {
        return;
    }
    UL_Observe(&clocks[i], &packet, cmd->msec);

    if (packet.sequence != stats[i].sequence) {
        if (stats[i].packets++) {
            stats[i].lost += packet.sequence - stats[i].sequence - 1;
        }
        stats[i].sequence = packet.sequence;
        if (clock->exact) {
            stats[i].jitter += (fabsf(clock->path - clock->usual) - stats[i].jitter) / 16;
        }
    }
}

static void count(tally_t *t, float ms, float limit) {
    t->count++;
    t->limited += ms >= limit;
}

static void print_tally(edict_t *ent, const char *name, qboolean on, const tally_t *t) {
    if (!on) {
        gi.cprintf(ent, PRINT_HIGH, "%-15slag compensation is OFF\n", name);
    } else if (!t->count) {
        gi.cprintf(ent, PRINT_HIGH, "%-15sno shots yet\n", name);
    } else {
        gi.cprintf(ent, PRINT_HIGH, "%-15s%u of %u shots fully lag compensated\n",
                name, t->count - t->limited, t->count);
    }
}

// More than one shot in ten needed more than the limit.
static qboolean falls_short(const tally_t *t) {
    return t->limited * 10 > t->count;
}

// For the scoreboard while lag compensation is on. Only a lead of at least one interpolation tick has a real ping equivalent.
void UL_ScoreboardLabel(char *text, size_t size) {
    if (lead->value >= UL_TICK) {
        snprintf(text, size, "Hitscan | Aim like %.0f ms", lead->value - UL_TICK);
    } else if (lead->value > 0) {
        snprintf(text, size, "Hitscan | Lead %.0f ms", lead->value);
    } else {
        snprintf(text, size, "Hitscan | Full compensation");
    }
}

/**
 * Tell a player in plain words how good their connection is, whether lag
 * compensation covers hitscan shots and what that means for their aim.
 */
void UL_LagStats(edict_t *ent) {
    int i = ent - g_edicts - 1;
    const tally_t *hitscan = &stats[i].hitscan;
    qboolean on = hitscan_enabled();
    unsigned sent = stats[i].packets + stats[i].lost;
    float jitter = stats[i].jitter, lost = sent ? 100.0f * stats[i].lost / sent : 0;
    char aim[56] = "straight at what you see", text[112];
    const char *link = "unstable", *tip = text;

    if (jitter < 8 && lost < 3) {
        link = "stable";
    } else if (jitter < 20 && lost < 15) {
        link = "a bit unstable";
    }
    // The original game asks for a lead of the tick and the ping.
    if (lead->value >= UL_TICK) {
        Com_sprintf(aim, sizeof(aim), "as at a ping of %.0f ms in the original game", lead->value - UL_TICK);
    } else if (lead->value > 0) {
        Com_sprintf(aim, sizeof(aim), "%.0f ms ahead of moving players", lead->value);
    }
    Com_sprintf(text, sizeof(text), "Aim rail and bullets %s.", aim);
    if (!on) {
        tip = "Aim further ahead of moving players to make up for your ping.";
    } else if (falls_short(hitscan)) {
        tip = "Your ping is too high to be fully covered. Aim a little further ahead.";
    }

    UL_PrintVersion(ent);
    gi.cprintf(ent, PRINT_HIGH, "Your lag stats on this map\n"
            "Ping           %d ms\n"
            "Connection     %s (ping varies by %.0f ms, %.0f%% of packets lost or late)\n",
            ent->client->ping, link, jitter, lost);
    print_tally(ent, "Rail, bullets", on, hitscan);
    gi.cprintf(ent, PRINT_HIGH, "Tip: %s\n", tip);
}

static void place(edict_t *ent, vec3_t origin, vec3_t angles) {
    int links = ent->linkcount;     // anyone standing on it would fall off

    VectorCopy(origin, ent->s.origin);
    VectorCopy(angles, ent->s.angles);
    gi.linkentity(ent);
    ent->linkcount = links;
}

// Trade places with the past. A second call returns to the present.
static void swap_brush(moved_t *m) {
    vec3_t origin, angles;

    VectorCopy(m->ent->s.origin, origin);
    VectorCopy(m->ent->s.angles, angles);
    place(m->ent, m->past.origin, m->past.angles);
    VectorCopy(origin, m->past.origin);
    VectorCopy(angles, m->past.angles);
}

static void swap_brushes(void) {
    for (unsigned i = 0; i < shot.num_moved; i++) {
        swap_brush(&shot.moved[i]);
    }
}

// Doors and lifts stand where they were at the tested moment, together with the
// players on them. One that has since passed through the shooter stays in the
// present.
static void find_moved(shot_t *ctx, edict_t *shooter, uint32_t now, float age) {
    ctx->num_moved = 0;
    for (int i = game.maxclients + 1; i < globals.num_edicts && i < MAX_EDICTS; i++) {
        moved_t *m = &ctx->moved[ctx->num_moved];

        m->ent = &g_edicts[i];
        if (!m->ent->inuse || m->ent->solid != SOLID_BSP || !UL_Select(&brushes[i], now, age, &m->past)
                || (VectorCompare(m->past.origin, m->ent->s.origin)
                        && VectorCompare(m->past.angles, m->ent->s.angles))) {
            continue;
        }
        swap_brush(m);
        trace_t tr = gi.trace(shooter->s.origin, shooter->mins, shooter->maxs, shooter->s.origin,
                shooter, MASK_SOLID);
        swap_brush(m);
        if (!tr.startsolid || tr.ent != m->ent) {
            ctx->num_moved++;
        }
    }
}

// Where a player was this many ms after the newest sample, or before it when
// negative. From that sample to where they are now, span ms after it, they go
// on a straight line.
static qboolean find_player(int i, float ms, float span, ul_sample_t *out) {
    const edict_t *ent = &g_edicts[i + 1];

    if (!UL_Select(&players[i], recorded, fmaxf(-ms, 0), out)) {
        return false;
    }
    if (ent->s.event == EV_PLAYER_TELEPORT) {
        ms = ms > 0 ? span : 0;
    }
    for (int axis = 0; axis < 3 && ms > 0; axis++) {
        out->origin[axis] += fminf(ms / span, 1) * (ent->s.origin[axis] - out->origin[axis]);
    }
    return true;
}

static const pose_t *recent_pose(const motion_t *m, unsigned i) {
    return &m->poses[(m->head + POSES - i) % POSES];
}

// A command takes effect at its server timestamp, including a crouch or a
// teleport. Keep snapshot interpolation for motion driven entirely by ticks
// (e.g. riding a lift) and when the command history has already wrapped.
static const pose_t *pose_at(int slot, float ms) {
    const motion_t *m = &motion[slot];
    const pose_t *next = NULL;

    for (unsigned i = 0; i < m->count; i++) {
        const pose_t *p = recent_pose(m, i);
        if ((int32_t)(p->time - recorded) <= ms) {
            return p->frame && (!next || next->frame) ? NULL : p;
        }
        next = p;
    }
    return NULL;
}

static void use_pose(q2c_box_t *box, const pose_t *p) {
    box->mode = Q2C_HISTORICAL;
    VectorCopy(p->origin, box->origin);
    VectorCopy(p->mins, box->mins);
    VectorCopy(p->maxs, box->maxs);
}

static void find_players(shot_t *ctx, const edict_t *shooter, float ms, float span, qboolean moves) {
    for (int i = 0; i < game.maxclients; i++) {
        const edict_t *ent = &g_edicts[i + 1];
        q2c_box_t *box = &ctx->boxes[i];
        ul_sample_t past;

        box->mode = Q2C_CURRENT;
        if (ent == shooter || !alive(ent)) {
            continue;
        }
        const pose_t *p = moves ? pose_at(i, ms) : NULL;
        if (p) {
            use_pose(box, p);
        } else if (find_player(i, ms, span, &past)) {
            box->mode = Q2C_HISTORICAL;
            VectorCopy(past.origin, box->origin);
            VectorCopy(past.mins, box->mins);
            VectorCopy(past.maxs, box->maxs);
        }
    }
}

// When the runner doubles back, even the live hull may be short of the
// lead the original shooter needs. Check an edge hit against a pose from
// the outbound segment too. This older hull can never award a hit.
static const pose_t *turn_check(int slot, const pose_t *picked, const vec3_t goal,
                                const vec3_t step, const vec3_t current, float phase_shift) {
    const motion_t *m = &motion[slot];
    const ul_history_t *h = &players[slot];
    const float *live = g_edicts[slot + 1].s.origin;
    vec3_t delta;
    VectorSubtract(live, current, delta);
    // The last real move may already point back even though the runner
    // has not yet crossed the position in the latest snapshot.
    if (phase_shift > 0 && !delta[2] && DotProduct(step, delta) >= 0) {
        for (unsigned i = 0; i < m->count; i++) {
            const pose_t *p = recent_pose(m, i);
            if ((int32_t)(p->time - recorded) <= 0) {
                break;
            }
            if (!VectorCompare(live, p->origin)) {
                VectorSubtract(live, p->origin, delta);
                break;
            }
        }
    }
    if (step[2] || delta[2] || DotProduct(step, delta) >= 0) {
        return NULL;
    }

    // At a reversal the runner can already be back at the start of
    // the visible segment. Follow only a continuous outbound run, by
    // at most the difference between the two render times. These older
    // records are never eligible to score the primary hit.
    float reach = UL_TICK;
    if (phase_shift > 0 && h->count >= 3) {
        unsigned i = h->head + UL_SAMPLES - 1;
        const ul_sample_t *prev = &h->samples[i % UL_SAMPLES];
        VectorSubtract(prev->origin, h->samples[(i - 1) % UL_SAMPLES].origin, delta);
        if (!prev->jumped && !delta[2] && DotProduct(step, delta) > 0) {
            reach += phase_shift;
        }
    }

    VectorSubtract(goal, picked->origin, delta);
    float error = DotProduct(delta, delta);
    float limit = picked->maxs[0] * picked->maxs[0];
    if (phase_shift <= 0) {
        limit = fminf(error, limit);
    }
    const pose_t *check = NULL;
    for (unsigned i = 0; i < m->count; i++) {
        const pose_t *p = recent_pose(m, i);
        int32_t age = recorded - p->time;
        if (age > reach || !VectorCompare(p->mins, picked->mins) ||
                !VectorCompare(p->maxs, picked->maxs) || p->origin[2] != picked->origin[2]) {
            break;
        }
        if (age < 0) {
            continue;
        }
        // A sparse command can lie just beyond the estimate. It still
        // has to be closer and within half a hull to confirm a hit.
        VectorSubtract(picked->origin, p->origin, delta);
        if (DotProduct(delta, step) <= 0 || DotProduct(delta, delta) > limit) {
            continue;
        }
        VectorSubtract(p->origin, goal, delta);
        float d = DotProduct(delta, delta);
        if (d < error) {
            check = p;
            error = d;
        }
    }
    return check;
}

// A pose is valid from its command until the next one. Start with the
// pose at the network cutoff. Never blend across commands or lifetimes.
static const pose_t *chain_pose(shot_t *ctx, const edict_t *shooter, int slot, uint32_t now,
                               const ul_chain_window_t *window) {
    unsigned ticks = window->ticks;
    float excess = window->excess;
    const edict_t *ent = &g_edicts[slot + 1];
    const motion_t *m = &motion[slot];
    const ul_history_t *h = &players[slot];
    if (ent->s.event == EV_PLAYER_TELEPORT || h->count <= ticks + 1) {
        return NULL;
    }
    for (unsigned i = 0; i <= ticks; i++) {
        if (h->samples[(h->head + UL_SAMPLES - i) % UL_SAMPLES].jumped) {
            return NULL;
        }
    }

    // Refine held shots only when both samples were sent to this shooter.
    // A newer ack than the aim, an absent player or an older engine leaves
    // only the time of the last verified command to go by.
    const ul_clock_t *clock = &clocks[shooter - g_edicts - 1];
    const q2c_input_t *input = &clock->packet;
    q2c_pair_t pair;
    // At the draw boundary the newest acknowledgement can be one tick
    // ahead of the aim. Anchor to the network cutoff instead of extending
    // either segment across that boundary.
    unsigned gap = recorded - input->snapshot;
    qboolean boundary = ticks == 1 && excess < UL_TICK && (gap == 0 || gap == UL_TICK);
    qboolean verified = now - recorded == UL_TICK && (gap == ticks * UL_TICK || boundary)
            && api->structsize >= offsetof(q2c_reconcile_v1_t, ClipBrush)
            && api->SnapshotPair && api->SnapshotPair(shooter, ent, input, &pair);
    float age = verified ? window->budget : excess;
    qboolean phased = verified && clock->steady == 3 && !input->later &&
            input->source == Q2C_PRIMARY && clock->path < UL_TICK &&
            clock->msec && clock->msec <= UL_TICK / 4 &&
            now - input->simulation <= UL_TICK / 2 && (!ticks || boundary);
    if (phased) {
        // A 10 ms connection also waits for its next weapon tick. The
        // newest command at that tick is on average half a packet old.
        // Estimate both render fractions on the same sent interval.
        float spacing = fminf(clock->spacing, UL_TICK / 3.0f);
        float draw = clock->bundled ? clock->msec * 0.5f : UL_DRAW;
        float shown = fmaxf(0, clock->shown - draw);
        float reference = UL_TICK - (ctx->lead_ms - UL_TICK) - spacing * 0.5f - draw;
        if (clock->bundled) {
            // Samples inside a packet have a single arrival time. Allow
            // one command of uncertainty, or one send at a segment edge.
            // Neither the weapon wait nor a stall can extend this bound.
            float margin = boundary ? spacing : fminf(clock->msec, spacing * 0.5f);
            age = fminf(UL_TICK, age + margin);
        }
        excess = fminf(age, fmaxf(0, reference - shown));
    }
    if (boundary && age > UL_TICK) {
        age = UL_TICK;
    }
    unsigned first = 0;
    while (first < m->count && now - recent_pose(m, first)->time < age) {
        first++;
    }
    if (first == m->count) {
        return NULL;
    }
    const pose_t *best = recent_pose(m, first);
    if (!verified || boundary) {
        return best;
    }

    // At a weapon tick, estimate the change in displayed position caused
    // by sampling the visible segment at a different point. This estimate
    // only ranks recorded poses. It never becomes a collision box.
    unsigned i = h->head + UL_SAMPLES - ticks;
    const float *ref = ticks ? h->samples[(i + 1) % UL_SAMPLES].origin : ent->s.origin;
    vec3_t step, goal, delta;
    VectorSubtract(pair.current, pair.previous, step);
    VectorMA(ref, ticks - excess / UL_TICK, step, goal);

    // At long delays the rewind can undo both legs of a turn. If the
    // runner has doubled back since the last snapshot, leave the distance
    // already retraced on the outbound leg. Only rank real poses below.
    if (age > UL_TICK) {
        const ul_sample_t *last = &h->samples[h->head];
        vec3_t out, back;
        VectorSubtract(last->origin, best->origin, out);
        VectorSubtract(last->origin, ent->s.origin, back);
        out[2] = back[2] = 0;
        float length2 = DotProduct(out, out);
        float retraced = fminf(length2, DotProduct(out, back));
        VectorSubtract(goal, best->origin, delta);
        float along = DotProduct(out, delta);
        if (retraced > 0 && retraced > along && DotProduct(out, step) > 0) {
            VectorMA(goal, (retraced - along) / length2, out, goal);
        }
    }
    VectorSubtract(best->origin, goal, delta);
    float distance = DotProduct(delta, delta);

    // Only search toward the present, within one snapshot interval.
    // Keep the earlier pose on ties, including the hull at a stance change.
    while (first > 0) {
        const pose_t *p = recent_pose(m, --first);
        if (age - (now - p->time) > UL_TICK ||
                !VectorCompare(p->mins, best->mins) || !VectorCompare(p->maxs, best->maxs)) {
            break;
        }
        VectorSubtract(p->origin, goal, delta);
        float d = DotProduct(delta, delta);
        if (d < distance) {
            best = p;
            distance = d;
        }
    }
    if (!ticks) {
        ctx->confirm[slot] = turn_check(slot, best, goal, step, pair.current, phased ? excess : 0);
    }
    return best;
}

static void find_chain_players(shot_t *ctx, const edict_t *shooter, uint32_t now,
                               const ul_chain_window_t *window) {
    for (int i = 0; i < game.maxclients; i++) {
        const edict_t *ent = &g_edicts[i + 1];
        ctx->boxes[i].mode = Q2C_CURRENT;
        ctx->confirm[i] = NULL;
        if (ent == shooter || !alive(ent)) {
            continue;
        }

        const pose_t *p = chain_pose(ctx, shooter, i, now, window);
        if (!p) {
            continue;
        }
        use_pose(&ctx->boxes[i], p);
    }
}

// A disabled mode or an unverified clock leaves the live collision boxes intact.
static void prepare_shot(shot_t *ctx, edict_t *shooter, uint32_t now, float screen,
                         float lead_ms, qboolean use_chain) {
    ctx->active = false;
    ctx->lead_ms = lead_ms;
    if (screen <= lead_ms) {
        return;
    }

    float age = screen - lead_ms;
    ctx->live_cover = use_chain;
    if (use_chain) {
        const ul_clock_t *clock = &clocks[shooter - g_edicts - 1];
        ul_chain_window_t window;
        if (!UL_ChainWindow(clock, screen, lead_ms, &window)) {
            return;
        }
        age = window.budget;
        find_chain_players(ctx, shooter, now, &window);
    } else {
        float span = now - recorded;
        find_players(ctx, shooter, span - age, span, lead_ms >= UL_TICK);
    }
    find_moved(ctx, shooter, now, age);
    ctx->shooter = shooter;
    ctx->age = age;
    ctx->active = true;
}

void UL_BeginShot(edict_t *shooter, int mod) {
    shot.active = false;
    if (!api || !enabled->value || !shooter->client) {
        return;
    }

    float lead_ms = fmaxf(lead->value, 0);
    int slot = shooter - g_edicts - 1;
    uint32_t now = api->Time();
    float screen = UL_Rewind(&clocks[slot], now);
    // Both barrels and all bullets at the same instant count once in lagstats.
    if (screen && stats[slot].fired != now) {
        stats[slot].fired = now;
        count(&stats[slot].hitscan, screen, UL_MAX_MS);
    }

    prepare_shot(&shot, shooter, now, screen, lead_ms, use_chain_history(mod, lead_ms));
}

static qboolean was_player(const shot_t *ctx, const edict_t *ent) {
    return ent->client && ctx->boxes[ent - g_edicts - 1].mode == Q2C_HISTORICAL;
}

// Whether the walls of the map hide every part of a player from the shooter.
// Doors and lifts don't count, and neither does anything unclear.
static qboolean hidden(const shot_t *ctx, const vec3_t origin, const vec3_t mins, const vec3_t maxs) {
    vec3_t eye, point;

    VectorCopy(ctx->shooter->s.origin, eye);
    eye[2] += ctx->shooter->viewheight;
    // The corners of the hull, and halfway between them.
    for (int n = 0; n < 27; n++) {
        for (int axis = 0, rest = n; axis < 3; axis++, rest /= 3) {
            point[axis] = origin[axis] + mins[axis] + rest % 3 * 0.5f * (maxs[axis] - mins[axis]);
        }
        trace_t tr = gi.trace(eye, NULL, NULL, point, ctx->shooter, MASK_SOLID);
        if (tr.startsolid || tr.fraction == 1 || tr.ent != g_edicts) {
            return false;
        }
    }
    return true;
}

/**
 * Whether a player has been out of sight for longer than the setting allows.
 * Check both ends of the interval and the sampled positions in between.
 */
static qboolean behind_cover(const shot_t *ctx, const edict_t *ent) {
    int slot = ent - g_edicts - 1;
    const ul_history_t *h = &players[slot];
    float since = api->Time() - recorded;       // the newest snapshot
    float before = cover->value - since;        // from the beginning to that snapshot
    ul_sample_t s;

    if (cover->value <= 0 || (!ctx->live_cover && ctx->age <= cover->value)
            || ent->s.event == EV_PLAYER_TELEPORT
            || !hidden(ctx, ent->s.origin, ent->mins, ent->maxs)) {
        return false;
    }
    // A held burst fires up to three rounds together. A single tick
    // inside the grace period must not grant an entire burst through cover.
    if (ctx->live_cover) {
        return true;
    }
    for (unsigned i = 0; i < h->count && i * UL_TICK < before; i++) {
        const ul_sample_t *then = &h->samples[(h->head + UL_SAMPLES - i) % UL_SAMPLES];
        if (then->jumped || !hidden(ctx, then->origin, then->mins, then->maxs)) {
            return false;
        }
    }
    if (ctx->lead_ms >= UL_TICK) {
        // A brief peek can begin and end between two snapshots.
        const motion_t *m = &motion[slot];
        for (unsigned i = 0; i < m->count; i++) {
            const pose_t *p = recent_pose(m, i);
            if ((int32_t)(p->time - recorded) <= -before) {
                break;
            }
            if (!p->frame && !hidden(ctx, p->origin, p->mins, p->maxs)) {
                return false;
            }
        }
        const pose_t *p = pose_at(slot, -before);
        if (p) {
            return hidden(ctx, p->origin, p->mins, p->maxs);
        }
    }
    if (!UL_Select(h, recorded, fmaxf(before, 0), &s)) {
        return false;
    }
    for (int axis = 0; axis < 3 && before < 0; axis++) {
        s.origin[axis] -= before / since * (ent->s.origin[axis] - s.origin[axis]);
    }
    return hidden(ctx, s.origin, s.mins, s.maxs);
}

static trace_t trace_past(shot_t *ctx, vec3_t start, vec3_t end, edict_t *pass, int mask) {
    if (!ctx->active) {
        return gi.trace(start, NULL, NULL, end, pass, mask);
    }

    // Someone killed by an earlier pellet now has a body in the present.
    for (int i = 0; i < game.maxclients; i++) {
        if (ctx->boxes[i].mode == Q2C_HISTORICAL && !alive(&g_edicts[i + 1])) {
            ctx->boxes[i].mode = Q2C_CURRENT;
        }
    }
    swap_brushes();
    trace_t tr = api->Trace(start, end, pass, mask, ctx->boxes, game.maxclients);
    swap_brushes();
    return tr;
}

/**
 * Trace a hitscan shot. It comes too late for someone who has reached cover
 * since, so they count where they are now, like in the original game.
 */
static trace_t trace_shot(shot_t *ctx, vec3_t start, vec3_t end, edict_t *pass, int mask) {
    trace_t tr = trace_past(ctx, start, end, pass, mask);

    while (ctx->active && was_player(ctx, tr.ent) && behind_cover(ctx, tr.ent)) {
        ctx->boxes[tr.ent - g_edicts - 1].mode = Q2C_CURRENT;
        tr = trace_past(ctx, start, end, pass, mask);
    }
    if (ctx->active && ctx->live_cover && was_player(ctx, tr.ent) && !tr.startsolid) {
        int slot = tr.ent - g_edicts - 1;
        const pose_t *check = ctx->confirm[slot];
        if (check) {
            q2c_box_t saved = ctx->boxes[slot];
            use_pose(&ctx->boxes[slot], check);
            trace_t other = trace_past(ctx, start, end, pass, mask);
            ctx->boxes[slot] = saved;
            // Never transfer the hit to another player or a damageable brush.
            if (other.fraction == 1 || other.ent == g_edicts) {
                return other;
            }
        }
    }
    return tr;
}

trace_t UL_Trace(vec3_t start, vec3_t end, edict_t *pass, int mask) {
    return trace_shot(&shot, start, end, pass, mask);
}

/**
 * Let the rest of a rail shot pass through a player it has hit.
 */
void UL_Pierce(const edict_t *target) {
    if (shot.active && target->client) {
        shot.boxes[target - g_edicts - 1].mode = Q2C_SKIP;
    }
}

void UL_EndShot(void) {
    shot.active = false;
}

// Move a projectile a little, past the players at one moment. Returns what it met.
static edict_t *fly_step(edict_t *ent, vec3_t from, vec3_t to, float ms, trace_t *tr) {
    find_players(&shot, ent->owner, ms, UL_TICK, false);

    // Someone may have moved into it since the last step. A trace that starts
    // inside a player or at the surface does not tell who it is.
    for (int i = 0; i < game.maxclients; i++) {
        const q2c_box_t *box = &shot.boxes[i];
        int axis = 0;

        while (axis < 3 && from[axis] >= box->origin[axis] + box->mins[axis] - SURFACE
                && from[axis] <= box->origin[axis] + box->maxs[axis] + SURFACE) {
            axis++;
        }
        if (box->mode == Q2C_HISTORICAL && axis == 3) {
            *tr = (trace_t){.ent = &g_edicts[i + 1]};
            VectorCopy(from, tr->endpos);
            VectorNegate(ent->velocity, tr->plane.normal);
            VectorNormalize(tr->plane.normal);
            return tr->ent;
        }
    }
    *tr = trace_past(&shot, from, to, ent, ent->clipmask);
    return tr->fraction < 1 || tr->startsolid ? tr->ent : NULL;
}

/**
 * Launch a new projectile at the moment its shooter saw and fly it up to the
 * last tick, past everyone as they moved. Doors and lifts stay in the present,
 * so that it cannot end up inside or behind one.
 *
 * Only a player is hit on the way. Anything else stops the projectile in front
 * of it, and the next tick deals with that as it always did. So a rocket at
 * the shooter's feet explodes when and where it would without compensation.
 *
 * The fuse is for a think time that starts with the launch.
 */
void UL_Launch(edict_t *ent, qboolean fuse) {
    // It may have exploded at the muzzle already.
    if (!api || !enabled->value || projectiles->value <= 0 || !ent->inuse || !ent->touch
            || !ent->owner->client) {
        return;
    }
    ent->launched = true;

    uint32_t now = api->Time();
    float behind = UL_Rewind(&clocks[ent->owner - g_edicts - 1], now) - (now - recorded);
    if (behind <= 0) {
        return;
    }
    behind = fminf(behind, projectiles->value);
    if (fuse) {
        ent->nextthink -= lroundf(behind / UL_TICK);
    }

    int steps = ceilf(behind / STEP);
    float ms = behind / steps, sec = ms * 0.001f;
    float gravity = ent->movetype == MOVETYPE_BOUNCE ? ent->gravity * sv_gravity->value : 0;
    float rise = ent->velocity[2];
    edict_t *hit = NULL;
    trace_t tr;

    shot.num_moved = 0;
    shot.active = true;
    for (int i = 0; i < steps && !hit; i++) {
        float moment = (i + 0.5f) * ms - behind;
        vec3_t end;

        // The same curve that whole ticks follow, see SV_Physics_Toss.
        VectorMA(ent->s.origin, sec, ent->velocity, end);
        end[2] -= gravity * sec * (sec + FRAMETIME) * 0.5f;
        ent->velocity[2] -= gravity * sec;

        hit = fly_step(ent, ent->s.origin, end, moment, &tr);
        VectorCopy(tr.endpos, ent->s.origin);
        if (hit) {
            ent->impact = moment;
            ent->impact_frame = level.framenum;
            // The tick that handles it adds its own gravity.
            ent->velocity[2] = rise - gravity * FRAMETIME * floorf(i * ms / UL_TICK);
        }
    }
    shot.active = false;
    gi.linkentity(ent);

    if (hit && was_player(&shot, hit)) {
        ent->touch(ent, hit, &tr.plane, tr.surface);
    }
}

/**
 * Trace a projectile through one tick. The original game compares the whole
 * way with where players are at its end, so one that crosses can slip through.
 * Here they move along, as on every screen. Walls and the rest are the same.
 */
trace_t UL_Fly(edict_t *ent, vec3_t start, vec3_t end, int mask) {
    qboolean waiting = ent->impact_frame == level.framenum && ent->impact < 0;

    if (!ent->launched || waiting || !enabled->value || projectiles->value <= 0) {
        return gi.trace(start, ent->mins, ent->maxs, end, ent, mask);
    }

    const int steps = UL_TICK / STEP;
    vec3_t way, from, to;
    trace_t tr;

    VectorSubtract(end, start, way);
    VectorCopy(start, from);
    ent->impact_frame = level.framenum;
    shot.num_moved = 0;
    shot.active = true;
    for (int i = 0; i < steps; i++) {
        VectorMA(start, (i + 1.0f) / steps, way, to);
        edict_t *hit = fly_step(ent, from, to, (i + 0.5f) * STEP, &tr);
        if (hit && was_player(&shot, hit)) {
            shot.active = false;
            ent->impact = (i + 0.5f) * STEP;
            tr.fraction = (i + tr.fraction) / steps;
            return tr;
        }
        if (hit) {
            break;
        }
        VectorCopy(to, from);
    }
    for (int i = 0; i < game.maxclients; i++) {
        if (shot.boxes[i].mode == Q2C_HISTORICAL) {
            shot.boxes[i].mode = Q2C_SKIP;
        }
    }
    tr = trace_past(&shot, start, end, ent, mask);
    shot.active = false;
    ent->impact = tr.fraction * UL_TICK;
    return tr;
}

static void swap_player(int i) {
    edict_t *ent = &g_edicts[i + 1];
    ul_sample_t to = splash[i].other;

    VectorCopy(ent->s.origin, splash[i].other.origin);
    VectorCopy(ent->mins, splash[i].other.mins);
    VectorCopy(ent->maxs, splash[i].other.maxs);
    VectorCopy(to.origin, ent->s.origin);
    VectorCopy(to.mins, ent->mins);
    VectorCopy(to.maxs, ent->maxs);
    splash[i].moved = !splash[i].moved;
}

/**
 * Let an explosion measure its distance to the others where they were when
 * the projectile met something. Its owner stays in the present. Nobody is
 * relinked, so this does not move them for traces.
 */
void UL_BeginSplash(const edict_t *inflictor) {
    if (!inflictor->launched || inflictor->impact_frame != level.framenum) {
        return;
    }
    for (int i = 0; i < game.maxclients; i++) {
        const edict_t *ent = &g_edicts[i + 1];

        if (ent != inflictor->owner && alive(ent) && !splash[i].moved
                && find_player(i, inflictor->impact, UL_TICK, &splash[i].other)) {
            swap_player(i);
        }
    }
}

// Back to the present, before taking damage.
void UL_LeaveSplash(const edict_t *ent) {
    if (ent->client && splash[ent - g_edicts - 1].moved) {
        swap_player(ent - g_edicts - 1);
    }
}

void UL_EndSplash(void) {
    for (int i = 0; i < game.maxclients; i++) {
        if (splash[i].moved) {
            swap_player(i);
        }
    }
}
