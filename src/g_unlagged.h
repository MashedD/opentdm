/* Lag compensation for a 10 Hz world. GPL-2.0-or-later. */
#pragma once

#include "shared/q2competitive.h"

#define UL_TICK     100     // ms between world ticks, snapshots and drawn positions
#define UL_DRAW     2       // usual ms from the last drawn frame to the command made after it
#define UL_MAX_MS   400     // the furthest a shot can reach back
#define UL_SAMPLES  8

// One client's view of time, learned from its moves.
typedef struct {
    q2c_input_t packet;     // of the newest command, which also holds the aim
    unsigned msec;          // duration of that command
    qboolean exact;         // that packet says which snapshot was on screen

    unsigned echoes;        // distinct snapshots acknowledged so far
    uint32_t ack, snapshot; // the newest of them
    float shown;            // ms the client has had it, at the end of the packet
    float spacing;          // usual ms of commands in one packet
    qboolean gap;           // the engine filled in for lost commands
    int bundled;            // packets since one had several commands, counted down
    unsigned steady;        // consecutive regular move packets, saturates at three

    float path;             // ms both ways between server and screen, this packet
    float usual;            // the same, averaged
    float lowest[2];        // and its minimum over two successive windows
    unsigned window;
} ul_clock_t;

typedef struct {
    uint32_t time;
    qboolean jumped;        // teleported or spawned, so never drawn on the way here
    vec3_t origin, angles, mins, maxs;
} ul_sample_t;

typedef struct {
    ul_sample_t samples[UL_SAMPLES];
    unsigned head, count;
} ul_history_t;

// Limits for a held chaingun shot relative to the reference connection.
typedef struct {
    float budget;       // maximum age before accounting for packet grouping
    float excess;       // extra network travel beyond the reference ping
    unsigned ticks;     // complete ticks behind the newest interval
} ul_chain_window_t;

// g_history.c
void UL_Observe(ul_clock_t *clock, const q2c_input_t *packet, unsigned msec);
float UL_Rewind(const ul_clock_t *clock, uint32_t now);
qboolean UL_ChainWindow(const ul_clock_t *clock, float screen, float lead_ms, ul_chain_window_t *out);

void UL_Append(ul_history_t *history, const ul_sample_t *sample);
qboolean UL_Select(const ul_history_t *history, uint32_t now, float age, ul_sample_t *out);

// g_unlagged.c
void UL_Init(void);
void UL_SetFrameTime(void);
qboolean UL_Active(void);
void UL_NewMap(void);
void UL_NewClient(edict_t *ent);
void UL_NewLife(edict_t *ent);
void UL_RecordFrame(void);
void UL_RecordMove(const edict_t *ent);
void UL_ScoreboardLabel(char *text, size_t size);
void UL_PrintVersion(edict_t *ent);
void UL_LagStats(edict_t *ent);
void UL_Command(edict_t *ent, const usercmd_t *cmd);
void UL_BeginShot(edict_t *shooter, int mod);
trace_t UL_Trace(vec3_t start, vec3_t end, edict_t *pass, int mask);
void UL_Pierce(const edict_t *target);
void UL_EndShot(void);
void UL_Launch(edict_t *ent, qboolean fuse);
trace_t UL_Fly(edict_t *ent, vec3_t start, vec3_t end, int mask);
void UL_BeginSplash(const edict_t *inflictor);
void UL_LeaveSplash(const edict_t *ent);
void UL_EndSplash(void);
