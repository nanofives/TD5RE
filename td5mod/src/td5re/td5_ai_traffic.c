/**
 * td5_ai_traffic.c -- Traffic subsystem (S5 module split, see REFACTOR_PLAN.md)
 *
 * Extracted verbatim from td5_ai.c's "Traffic System" section (background
 * traffic lifecycle, dynamic ambient traffic spawner, smart-traffic reactive
 * driving, jam/collision escape, cop-chase collision helpers). Pure code
 * motion -- same statements, same order; shared state/macros come from
 * td5_ai_internal.h.
 */

#include "td5_ai.h"
#include "td5_ai_internal.h"
#include "td5_bytes.h"
#include "td5_math_util.h"
#include "td5_track.h"
#include "td5_physics.h"
#include "td5_platform.h"
#include "td5_sound.h"
#include "td5_trace.h"
#include "td5_race_state.h"  /* read-only game queries (was td5_game.h) */
#include "td5re.h"
#include "td5_config.h"
#include "td5_roam_traffic.h"   /* [GEO FREE ROAM F8] roam traffic answers parked / alpha for its pool */
#include "td5_police.h"         /* [round H HH] roadblock cars + reinforcement spawns */
#include <string.h>
#include <math.h>
#include <limits.h>
#include <stdlib.h>
#include <stdio.h>

#define LOG_TAG "ai"

/* Forward decl -- traffic_lane_is_clear is used by traffic_escape_pick_side,
 * defined further up in this file (moved verbatim from td5_ai.c). */
static int traffic_lane_is_clear(int self_slot, int self_span,
                                 int target_lane, int polarity);

/* ========================================================================
 * Traffic System
 *
 *   0x4353B0  RecycleTrafficActorFromQueue
 *   0x435940  InitializeTrafficActorsFromQueue
 *   0x435E80  UpdateTrafficRoutePlan
 *   0x433680  FindNearestRoutePeer
 *
 * Traffic actors occupy slots 6-11. They use:
 *   - Constant speed: encounter_steering_override = 0x3C (60)
 *   - 7-stage FSM: recycle -> heading -> edge -> normal -> target -> steer -> yield
 * ======================================================================== */

/**
 * FindNearestRoutePeer (precise-00433680): byte-faithful port of the original
 * at 0x00433680. Replaces the prior simplified-by-active-count scan.
 *
 * [CONFIRMED @ disassembly 0x00433680-0x004337D1 — full pool6 audit.]
 *
 * Two near-identical loops gated on `route_state[+0xfc]` (the dword that
 * Ghidra symbolises as `gActorRouteDirectionPolarity`, i.e. RS dword index
 * 0x3F — NOT the field already known in this port as `RS_DIRECTION_POLARITY`
 * which is index 0x25 and indexes a separate byte at RS+0x94 used elsewhere
 * for the traffic heading-mirror branch). The +0xfc field controls direction
 * sense for the peer scan: 0 → look ahead (peer ahead of self); nonzero →
 * look behind (peer behind self).
 *
 * Both loops iterate the FULL 12-slot actor pool (slots 0..11), gated by the
 * EBX/EBP < 0x4b08bc terminator at 0x0043371a/0x004337b3 — i.e. the
 * route-state stride times 12 from base 0x004afb6c. The prior port gated on
 * `g_active_actor_count`; the original does not.
 *
 * Same-actor skip: `i == self_slot` skips the slot whose RS_SLOT_INDEX
 * (dword 0x35 = `gActorTrackReferenceSlot`) matches the caller's iVar2.
 *
 * Lane match: byte at actor+0x8c == self.field_0x8c.
 *
 * Route-table identity: dword at RS[0x00] (`gActorRouteTableSelector` =
 * the route-table base POINTER, NOT the +0x0c selector at index 0x03)
 * compared between self.RS[0] and peer.RS[0]. The prior port compared
 * peer.RS[0x03] to self_selector — that was the wrong field.
 *
 * Distance gate: `0 < dist <= 0x20` for the final accept (TEST/JZ at
 * 0x00433726 + CMP 0x20/JG at 0x0043372e). Prior port used `< 0x22`.
 *
 * Direction-relative distance:
 *   path 1 (`*+0xfc == 0`): keep peers with peer_span >= self_span;
 *                            dist = peer_span - self_span
 *   path 2 (`*+0xfc != 0`): keep peers with peer_span <= self_span;
 *                            dist = self_span - peer_span
 *
 * Return: `local_4` = best peer slot if (0 < best_dist <= 0x20), else iVar2
 * (=self_slot). The original returns either iVar2 directly or via the
 * load-from-stack at 0x00433737 / 0x004337c8; both paths share the trailing
 * "if (best_dist == 0 || best_dist > 0x20) preserve iVar2" semantic.
 */

/* Route-state direction-polarity dword [CONFIRMED via Ghidra symbol
 * `gActorRouteDirectionPolarity` @ 0x004afc5c; route-state base 0x004afb60;
 * delta 0xfc bytes = dword index 0x3F]. Same field as RS_ROUTE_DIRECTION_POLARITY
 * declared at the top of this file. FindNearestRoutePeer uses this to switch
 * ahead/behind peer-scan direction; UpdateTrafficRoutePlan uses the same dword
 * for the route-heading mirror branch. Both names alias the same field. */
#define RS_PEER_SCAN_REVERSE      RS_ROUTE_DIRECTION_POLARITY


/* ===== SECTION: traffic actor lifecycle: recycle, queue, init ===== */

int td5_ai_find_nearest_route_peer(int *route_state_ptr) {
    int self_slot = route_state_ptr[RS_SLOT_INDEX];
    int32_t scan_reverse = route_state_ptr[RS_PEER_SCAN_REVERSE];
    int32_t self_route_ptr;
    int16_t self_span;
    uint8_t self_lane;
    int32_t best_dist = 0x2ee00;   /* CONFIRMED @ 0x0043369b */
    int best_slot = self_slot;     /* CONFIRMED: local_4 = iVar2 @ 0x00433697 */
    int i;

    /* Bounds: required because route_state(slot) returns the storage array;
     * disassembly bypasses bounds because EAX is read from a struct field. */
    if (self_slot < 0 || self_slot >= TD5_MAX_TOTAL_ACTORS) {
        return self_slot;
    }

    {
        char *self = actor_ptr(self_slot);
        self_span = ACTOR_I16(self, ACTOR_SPAN_RAW);
        self_lane = ACTOR_U8(self, ACTOR_SUB_LANE_INDEX);
        self_route_ptr = route_state_ptr[RS_ROUTE_TABLE_PTR];
    }

    if (scan_reverse == 0) {
        /* ----------------------------------------------------------------
         * Path 1 [CONFIRMED @ 0x004336a9-0x00433722]: forward scan.
         * Keep peers ahead: dist = peer_span - self_span, < best_dist.
         * ---------------------------------------------------------------- */
        for (i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) {
            char *peer_actor;
            int32_t *peer_rs;
            int16_t peer_span;
            uint8_t peer_lane;
            int32_t dist;

            /* CMP EBP,EAX / JZ skip @ 0x004336b5 */
            if (i == self_slot) continue;
            /* [PER-VIEWPORT TRAFFIC] ignore cars from other partitions (the twin
             * sits at the same span/lane and would read as a 0-distance peer ->
             * phantom brake + desync). No-op when per-viewport is off. */
            if (td5_ai_traffic_pair_blocked(self_slot, i)) continue;

            peer_actor = actor_ptr(i);
            peer_rs = route_state(i);

            /* MOV SI,[EDI] @ 0x004336b9 → peer.field_0x80 = peer_span.
             * MOV DX,[ECX + 0x4ab188] @ 0x004336cd → self.field_0x80 = self_span.
             * CMP DX,SI / JG skip @ 0x004336d4 → skip if self_span > peer_span. */
            peer_span = ACTOR_I16(peer_actor, ACTOR_SPAN_RAW);
            if (self_span > peer_span) continue;

            /* MOV CL,[ECX + 0x4ab194] @ 0x004336d9 → self.field_0x8c = self_lane.
             * CMP CL,[EDI + 0xc] @ 0x004336df → compare against peer.field_0x8c.
             * JNZ skip @ 0x004336e2 → lane must match. */
            peer_lane = ACTOR_U8(peer_actor, ACTOR_SUB_LANE_INDEX);
            if (peer_lane != self_lane) continue;

            /* MOV ECX,[ECX*4 + 0x4afb6c] @ 0x004336ec → self.RS[0] (route ptr).
             * CMP ECX,[EBX] @ 0x004336f3 → compare against peer.RS[0].
             * JNZ skip @ 0x004336f5 → route-table pointers must match. */
            if (self_route_ptr != peer_rs[RS_ROUTE_TABLE_PTR]) continue;

            /* MOVSX EDX,DX / MOVSX ECX,SI / SUB ECX,EDX @ 0x004336f7-0x004336fd
             * → dist = (int32)peer_span - (int32)self_span.
             * CMP ECX,best_dist / JGE skip @ 0x004336ff-0x00433703
             * → strict less-than: skip if dist >= best_dist. */
            dist = (int32_t)peer_span - (int32_t)self_span;
            if (dist >= best_dist) continue;

            best_dist = dist;
            best_slot = i;
        }

        /* TEST ECX,ECX / JZ @ 0x00433726-0x00433728: best_dist == 0 → return self
         * CMP ECX,0x20 / JG @ 0x0043372e-0x00433731: best_dist > 0x20 → return self
         * MOV EAX,best_slot / RET @ 0x00433737-0x00433740: otherwise return best_slot. */
        if (best_dist == 0)   return self_slot;
        if (best_dist > 0x20) return self_slot;
        return best_slot;
    } else {
        /* ----------------------------------------------------------------
         * Path 2 [CONFIRMED @ 0x00433741-0x004337c1]: reverse scan.
         * Keep peers behind: dist = self_span - peer_span, < best_dist.
         * ---------------------------------------------------------------- */
        for (i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) {
            char *peer_actor;
            int32_t *peer_rs;
            int16_t peer_span;
            uint8_t peer_lane;
            int32_t dist;

            /* CMP EDI,EAX / JZ skip @ 0x0043374d */
            if (i == self_slot) continue;
            /* [PER-VIEWPORT TRAFFIC] skip other partitions' cars (gated; no-op off). */
            if (td5_ai_traffic_pair_blocked(self_slot, i)) continue;

            peer_actor = actor_ptr(i);
            peer_rs = route_state(i);

            /* MOV DL,[ESI + 0xc] @ 0x00433751 → peer.field_0x8c = peer_lane.
             * CMP DL,[ECX + 0x4ab194] @ 0x00433765 → compare against self.field_0x8c.
             * JNZ skip @ 0x0043376b → lane must match.
             * (Note path 2 tests lane BEFORE span, opposite of path 1; semantics same.) */
            peer_lane = ACTOR_U8(peer_actor, ACTOR_SUB_LANE_INDEX);
            if (peer_lane != self_lane) continue;

            /* MOV DX,[ESI] @ 0x0043376d → peer.field_0x80 = peer_span.
             * MOV CX,[ECX + 0x4ab188] @ 0x00433770 → self.field_0x80 = self_span.
             * CMP DX,CX / JG skip @ 0x00433777-0x0043377a → skip if peer_span > self_span. */
            peer_span = ACTOR_I16(peer_actor, ACTOR_SPAN_RAW);
            if (peer_span > self_span) continue;

            /* MOV EBX,[EBX*4 + 0x4afb6c] @ 0x00433784 → self.RS[0].
             * CMP EBX,[EBP] @ 0x0043378b → compare against peer.RS[0].
             * JNZ skip @ 0x0043378e. */
            if (self_route_ptr != peer_rs[RS_ROUTE_TABLE_PTR]) continue;

            /* MOVSX EDX,DX / MOVSX ECX,CX / SUB ECX,EDX @ 0x00433790-0x00433796
             * → dist = (int32)self_span - (int32)peer_span. */
            dist = (int32_t)self_span - (int32_t)peer_span;
            if (dist >= best_dist) continue;

            best_dist = dist;
            best_slot = i;
        }

        /* TEST ECX,ECX / JZ @ 0x004337bf-0x004337c1: best_dist == 0 → preserve self.
         * CMP ECX,0x20 / JG @ 0x004337c3-0x004337c6: best_dist > 0x20 → preserve self.
         * MOV EAX,best_slot @ 0x004337c8: otherwise return best_slot. */
        if (best_dist == 0)   return self_slot;
        if (best_dist > 0x20) return self_slot;
        return best_slot;
    }
}

/**
 * RecycleTrafficActorFromQueue — byte-faithful port of 0x004353B0.
 *
 * [CONFIRMED @ 0x004353B0] L5 promotion sweep audit (2026-05-18).
 *
 * Verbatim 10-step translation per disassembly listing (1352 bytes /
 * ~340 instructions). Each step in the comment block below is anchored
 * to its orig listing range:
 *   1.  Bail g_racerCount <= 6           [0x004353B0-C1].
 *   2.  Cursor pre-scan over queue       [0x004353C9-FD].
 *   3.  Linear scan slots 6..min(N,12)   [0x004353FE-465].
 *   4.  best_dist <= 0x28 early-return.
 *   5.  *cursor == -1 early-return.
 *   6.  Slot-9 + special-encounter gate.
 *   7.  RS direction polarity + table_ptr_index write.
 *   8.  LEFT/RIGHT branch dispatch (queue_byte vs strip_byte):
 *       - LEFT: InitActorTrackSegmentPlacement + geometry + angle +
 *         polarity + ResetVehicleActorState + RefreshActorTrack
 *         ProgressOffset + NormalizeActorTrackWrapState.
 *       - RIGHT: inline jump-table scan + remap + Init + geometry +
 *         RefreshActorTrackProgressOffset + ResolveActorSegmentBoundary.
 *   9.  Advance g_activeTrafficBusCursor +4.
 *  10.  LAB_0043588d post-call zero block.
 *
 * ARCHITECTURAL DIVERGENCES (documented in code below):
 *   - RS_DIRECTION_POLARITY: the port writes ONLY 0x3F (dword index 0x3F =
 *     gActorRouteDirectionPolarity), matching the original. The earlier
 *     defensive dual-write to 0x25 was removed (0x25 has no readers in orig).
 *   - Recycle heading dispatch collapsed into td5_track_compute_heading
 *     (see memory/reference_arch_recycle_heading_collapse.md).
 *
 * KNOWN DIVERGENCES: none beyond the two documented architectural ones.
 *
 * Effective level: L5 (byte-faithful per static audit; arch-divergences
 * are equivalence-preserving by design).
 *
 * Verbatim translation of TD5_d3d.exe @ 0x004353B0 disassembly (pool3
 * 2026-05-14). Replaces the prior semantically-named port (which used
 * wrong route-state offsets, wrote +0x82/+0x84/+0x86 directly instead
 * of letting InitActorTrackSegmentPlacement / RSB / NormalizeWrap do
 * it, and called helpers in the wrong direction).
 *
 * Listing flow:
 *   1. Bail if g_racerCount <= 6 (no traffic).
 *   2. Pre-scan g_traffic_queue cursor forward over entries that are
 *      either == -1 sentinel, behind player.span_norm (+0x82), or within
 *      0x28 spans ahead. Advance g_activeTrafficBusCursor over rejected entries.
 *   3. Linear scan slots 6..min(g_racerCount,12)-1: find the slot with
 *      max (player.span_norm - traffic[i].span_norm) — store as
 *      (best_slot, best_dist). NOTE: gate (>=0x29) is applied AFTER the
 *      scan, not inside it. Slot 9 is NOT excluded from the scan.
 *   4. If best_dist <= 0x28: write cursor and return.
 *   5. If *cursor == -1: write cursor and return (queue exhausted at the
 *      currently-pointed entry — no recyclable spawn).
 *   6. If best_slot == 9 AND gSpecialEncounterTrackedActorHandle != -1:
 *      write cursor and return. (This is the slot-9 protection — but
 *      only fires when slot 9 was actually selected as best.)
 *   7. Set route_state[best_slot] direction polarity (dword +0xFC),
 *      route_table_ptr_index (dword +0x68) = best_slot*4+0x10.
 *   8. Compare queue.byte_3 (sub_lane) vs g_trackStripRecords[queue_span * 0x18 + 3] & 0xf:
 *        - queue_byte > strip_byte: LEFT branch (selector=0)
 *            * actor+0x80 = queue_span; actor+0x8c = queue_byte (raw)
 *            * Call InitActorTrackSegmentPlacement(actor+0x80, actor+0x1FC)
 *            * Geometry-derive heading from strip vertex deltas (case 1-7)
 *            * Call AngleFromVector12Full; store (angle+0x800)*0x100 to +0x1f4
 *            * If polarity flag, add 0x80000 to yaw
 *            * Call ResetVehicleActorState(actor)
 *            * Call RefreshActorTrackProgressOffset(best_slot)
 *            * Call NormalizeActorTrackWrapState(actor)
 *        - queue_byte <= strip_byte: RIGHT branch (selector=1)
 *            * Inline jump-table scan: queue_span in [third, third+(high-low)-1]
 *              → remapped = queue_span + (low - third); else -1 sentinel.
 *            * actor+0x80 = remapped; actor+0x8c = queue_byte - (strip_byte & 0xf)
 *            * Call InitActorTrackSegmentPlacement; geometry; angle; polarity; reset.
 *            * Call RefreshActorTrackProgressOffset(best_slot)
 *            * Call ResolveActorSegmentBoundary(actor) (0x00443FF0)
 *   9. Advance g_activeTrafficBusCursor by 4 bytes (past consumed entry).
 *  10. Zero post-call state fields (LAB_0043588d) including velocities,
 *      steering, encounter_handle = -1, etc.
 *
 * NOTE on RS_DIRECTION_POLARITY: the disassembly writes to
 * gActorRouteDirectionPolarity (0x004afc5c), which is at route_state
 * base+0xFC = dword index 0x3F. The port writes ONLY this field, via
 * rs[RS_ROUTE_DIRECTION_POLARITY] (see the live write below), matching the
 * original. An earlier port also wrote dword 0x25, but that field has no
 * readers in the original listing, so the defensive dual-write was removed —
 * no discrepancy remains.
 *
 * NOTE on ResolveActorSegmentBoundary: 0x00443FF0 is ported in td5_track.c
 * as td5_track_resolve_actor_segment_boundary. The declaration below is
 * still __attribute__((weak)), with NormalizeActorTrackWrapState as a
 * fallback that only runs if the symbol were missing at link time.
 */

/* Forward decl, weakly linked: the symbol is defined in td5_track.c
 * (port of ResolveActorSegmentBoundary @ 0x00443FF0). If it were unresolved
 * at link time, the address would be NULL and the fallback would run. */
extern void td5_track_resolve_actor_segment_boundary(TD5_Actor *actor)
    __attribute__((weak));

/* ARCHITECTURAL DIVERGENCE — see
 *   memory/reference_arch_recycle_heading_collapse.md
 *
 * The original 0x004353B0 inlines a span_type → vertex-offset case dispatch
 * (cases 1/2/5, 3/4, 6/7) twice — once per LEFT/RIGHT branch — feeding
 * AngleFromVector12Full to derive the spawn heading. In the port we instead
 * route through td5_track_compute_heading, which implements the same
 * geometry-from-strip atan2 contract for the actor's current span and
 * writes the result into actor+0x1F4. The case dispatch is therefore
 * absorbed into that helper; do not re-implement it here.
 *
 * Static byte-equivalence audit (cases 1/2/5, 3/4, 6/7, default):
 *  - span source: actor+0x80 (SPAN_RAW) is written with q_span (LEFT) or
 *    remapped (RIGHT) before each helper call, matching what the original's
 *    inline dispatch keys off.
 *  - vertex offsets, signed div-by-4 (>>2 with sign bias), and the
 *    (angle+0x800)<<8 writeback to +0x1F4 all match td5_track.c:3139.
 *  - helper additionally writes actor+0x290 (heading_normal) which the
 *    inline original may not — benign because nothing in the post-call
 *    zero block (LAB_0043588d) reads +0x290.
 *
 * If you ever need to byte-diff this against the original, prototype was
 * `recycle_compute_heading_angle_12` (mentioned in ca6e5bb commit body)
 * but was removed pending byte-diff validation against the existing helper.
 */

/* [PORT: N-way split] Span extremes across the LOCAL human players (slots
 * 0..num_human_players-1, clamped to the racer range). span = span_normalized
 * (+0x82). For a single player both return slot 0's span, so legacy traffic
 * recycling stays byte-identical to the original. Used so traffic is recycled
 * only once the TRAILING player has passed it and respawns ahead of the LEAD
 * player. */
/* [PER-VIEWPORT TRAFFIC 2026-06-22] When >= 0, the dynamic-traffic spawner /
 * manager is SCOPED to a single viewport's player: the anchor + proximity helpers
 * below consider ONLY this racer slot, so each split-screen viewport's traffic set
 * is placed relative to its own player. -1 (the default) restores the original
 * all-players behaviour, so every non-scoped caller is byte-identical. */
static int s_trf_scope_slot = -1;

static int ai_player_span_lead(void)
{
    int humans = g_td5.num_human_players;
    if (s_trf_scope_slot >= 0)
        return (int)(int16_t)ACTOR_I16(actor_ptr(s_trf_scope_slot), ACTOR_SPAN_NORMALIZED);
    if (humans < 1) humans = 1;
    if (humans > g_traffic_slot_base) humans = g_traffic_slot_base;
    int ext = (int)(int16_t)ACTOR_I16(actor_ptr(0), ACTOR_SPAN_NORMALIZED);
    for (int s = 1; s < humans; s++) {
        int sp = (int)(int16_t)ACTOR_I16(actor_ptr(s), ACTOR_SPAN_NORMALIZED);
        if (sp > ext) ext = sp;
    }
    return ext;
}
static int ai_player_span_trailing(void)
{
    int humans = g_td5.num_human_players;
    if (s_trf_scope_slot >= 0)
        return (int)(int16_t)ACTOR_I16(actor_ptr(s_trf_scope_slot), ACTOR_SPAN_NORMALIZED);
    if (humans < 1) humans = 1;
    if (humans > g_traffic_slot_base) humans = g_traffic_slot_base;
    int ext = (int)(int16_t)ACTOR_I16(actor_ptr(0), ACTOR_SPAN_NORMALIZED);
    for (int s = 1; s < humans; s++) {
        int sp = (int)(int16_t)ACTOR_I16(actor_ptr(s), ACTOR_SPAN_NORMALIZED);
        if (sp < ext) ext = sp;
    }
    return ext;
}

/* [traffic one-way] Forward decl — defined next to the other trf_* knobs below.
 * When on, every traffic lane is forced to head down-track (polarity 0) so all
 * traffic flows the SAME direction (user: "the orientation should make the
 * traffic all head the same way"). Used by the legacy queue spawn paths here
 * AND the dynamic spawner's lane-direction / cross-traffic helpers. */
static int trf_oneway_traffic(void);

/* [PER-PLAYER TRAFFIC CAP 2026-07-21] Forward decls — the dynamic per-player cap
 * (trf_dyn_cap) clusters racer anchors using the span-distance + spawn-window
 * helpers, both defined further down. */
static int  trf_dyn_span_dist(int a, int b);
static void trf_dyn_effective_spawn_window(int *lo, int *hi);
static int  trf_perplayer_cap_enabled(void);
static int  trf_anchor_count(void);
static int  trf_anchor_span(int i);

void td5_ai_recycle_traffic_actor(void) {
    int       racer_count;
    int       best_slot = 0;
    int32_t   best_dist = 0;
    int       i;
    int       loop_max;
    char     *p0;
    int16_t   player_span_norm;
    const uint8_t *qp;
    int16_t   q_span;
    uint8_t   q_flags;
    uint8_t   q_byte_3;
    char     *a;
    int32_t  *rs;
    uint8_t  *rs_bytes;

    /* [0x004353b0-c1] EAX = g_racerCount; bail if <= 6. The original reads
     * `dword ptr [0x004aaf00]` which is g_racerCount (also exposed in port
     * as g_active_actor_count for the runtime active-slot count).
     * [PORT: N-way] "6" is really the racer/traffic boundary — only recycle
     * once traffic actors exist beyond the racer slots. */
    racer_count = g_active_actor_count;
    if (racer_count <= g_traffic_slot_base) return;

    if (!g_actor_base || !g_route_state_base) return;
    if (!g_traffic_queue_ptr || !g_traffic_queue_base) return;

    /* [0x004353c9-fd] Pre-scan: advance queue cursor over entries that are
     * not-yet-overtaken by the player. The match condition for STOPPING the
     * scan is:
     *   q_span == -1  (sentinel; loop exits)
     *   OR q_span < player.span_norm   (entry is behind player → stop)
     *   OR q_span - player.span_norm >= 0x28   (≥40 spans ahead → stop)
     *
     * Otherwise (q_span >= player AND ahead < 0x28): advance.
     *
     * NOTE: player slot's span_norm at byte offset 0x82 — read as 16-bit
     * sign-extended value (MOV BP, word ptr [0x004ab18a]). Equivalent to
     * actor[0]+0x82, i.e. the span_norm field. The pre-2026-05-14 port
     * used ACTOR_SPAN_RAW (+0x80) which is the wrong field for tracks
     * with junction remaps. */
    p0 = actor_ptr(0);
    (void)p0;
    /* [PORT: N-way] Pre-scan/respawn reference = the LEAD local player, so a
     * recycled traffic car respawns ahead of the front-runner. (1 player =>
     * slot 0 span, byte-identical to the original.) */
    player_span_norm = (int16_t)ai_player_span_lead();

    qp = g_traffic_queue_ptr;
    q_span = td5_read_le16s(qp);
    if (q_span != -1) {
        for (;;) {
            int sx = (int)q_span;
            int px = (int)player_span_norm;
            if (sx < px) break;           /* behind player → stop */
            if ((sx - px) >= 0x28) break; /* ≥40 ahead → stop */
            /* fall through: too close — advance */
            qp += 4;
            q_span = td5_read_le16s(qp);
            if (q_span == -1) break;
        }
    }

    /* [0x00435401-46] Scan slots 6..min(g_racerCount,12)-1; find slot with
     * MAX (player.span_norm - traffic[i].span_norm). The gate (>=0x29) is
     * applied AFTER the scan, NOT inside it. The disassembly explicitly
     * does NOT exclude slot 9 here — slot 9 is only protected later, IF
     * it was actually selected as the winner.
     *
     * The original's EBX walks the actor table at slot[6]+0x82 (raw byte
     * address 0x004ac6ba); the inner read is signed 16-bit (MOVSX). */
    loop_max = racer_count;
    if (loop_max > g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS)
        loop_max = g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS;
    {
        int psn_loop;
        /* [PORT: N-way] scan the TRAFFIC region [g_traffic_slot_base, loop_max),
         * not the legacy 6..12, so big fields recycle their own traffic slots
         * (16..21) instead of mistakenly teleporting racer slots 6..15. */
        for (i = g_traffic_slot_base; i < loop_max; i++) {
            int16_t ts;
            int32_t dist;
            /* [PORT: N-way] Recycle reference = the TRAILING local player, so a
             * traffic car is only retired once EVERY player has passed it by
             * >40 spans (1 player => slot 0 span, byte-identical to original).
             * Orig reloaded slot 0's span_norm here each iteration (0x00435438). */
            psn_loop = ai_player_span_trailing();
            ts = ACTOR_I16(actor_ptr(i), ACTOR_SPAN_NORMALIZED);
            dist = psn_loop - (int)ts;
            if (dist > best_dist) {
                best_slot = i;
                best_dist = dist;
            }
        }
    }

    /* [0x00435448-4b] If best_dist <= 0x28: commit cursor and return.
     * Original writes g_activeTrafficBusCursor unconditionally just before bail. */
    if (best_dist <= 0x28) {
        g_traffic_queue_ptr = qp;
        return;
    }

    /* [0x00435451-55] If queue cursor entry is -1 sentinel: commit cursor
     * and return. The pre-scan may have left q_span==-1 OR may have left a
     * valid entry; this check fires only when entry IS sentinel. */
    if (td5_read_le16s(qp) == -1) {
        g_traffic_queue_ptr = qp;
        return;
    }

    /* [0x0043545b-67] Slot 9 protection: only blocks if slot 9 was chosen
     * AND a special-encounter handle is active. */
    if (best_slot == 9 && g_encounter_tracked_handle != -1) {
        g_traffic_queue_ptr = qp;
        return;
    }

    /* [0x0043546d-9c] uVar11 = best_slot * 0x11c. Write polarity and a
     * derived field at uVar11 + 0x4afbc8. The +0x68 dword (route_state
     * index 0x1A) holds best_slot*4+0x10 — purpose unclear; copied verbatim.
     * The polarity field is at route_state base+0xFC (dword index 0x3F)
     * per `gActorRouteDirectionPolarity = 0x004afc5c`. */
    rs = route_state(best_slot);
    rs_bytes = (uint8_t *)rs;
    /* Refresh q_span and qp[2..3] from cursor (may have been advanced by
     * pre-scan, then validated above). */
    q_span   = td5_read_le16s(qp);
    q_flags  = qp[2];
    q_byte_3 = qp[3];

    /* dword at rs+0xFC = polarity (q_flags & 1) [0x0043548a]. The original
     * writes ONLY this dword (= gActorRouteDirectionPolarity, dword index 0x3F). */
    /* [traffic one-way] Force polarity 0 so this car follows the route in the
     * down-track direction; otherwise honour the authored TRAFFIC.BUS bit. */
    rs[RS_ROUTE_DIRECTION_POLARITY] =
        trf_oneway_traffic() ? 0 : (int32_t)(q_flags & 1u);
    (void)rs_bytes;

    /* dword at rs+0x68 = best_slot*4 + 0x10 [0x00435497]. Purpose unclear
     * (the original uses it as some kind of slot-derived index/offset).
     * Port verbatim. */
    *(int32_t *)(rs_bytes + 0x68) = best_slot * 4 + 0x10;

    /* [0x0043549d-af] Compare queue.byte_3 (raw sub_lane) vs strip_records
     * [q_span * 0x18 + 3] & 0xf (strip's lane_count nibble). */
    a = actor_ptr(best_slot);
    {
        const uint8_t *strip = (const uint8_t *)g_strip_span_base;
        uint8_t strip_lane_count;
        int     left_branch; /* 1 = LEFT (queue_byte > strip_lane), 0 = RIGHT */

        /* [GEO FREE ROAM F2-A / F0b crash risk 6] q_span (TRAFFIC.BUS) was only compared to -1:
         * bound it by the loaded strip so a stale queue can never index past the span array */
        if (!strip || q_span < 0 || q_span >= td5_track_get_span_count()) {
            /* Without strip records we cannot proceed; commit cursor and bail. */
            g_traffic_queue_ptr = qp + 4;
            return;
        }
        strip_lane_count = strip[(size_t)q_span * 0x18 + 3] & 0x0Fu;
        left_branch = ((unsigned)strip_lane_count < (unsigned)q_byte_3) ? 1 : 0;

        if (left_branch) {
            /* ====== LEFT branch (0x004354b5-0x004356cd, selector=0) ====== */
            int32_t yaw_pack;

            /* [0x004354bb] selector = 0 */
            rs[RS_ROUTE_TABLE_SELECTOR] = 0;

            /* [0x00435541-55] actor+0x80 = queue_span; actor+0x8c = queue_byte (raw) */
            ACTOR_I16(a, ACTOR_SPAN_RAW)       = q_span;
            ACTOR_U8(a, ACTOR_SUB_LANE_INDEX)  = q_byte_3;

            /* [0x0043555b-67] InitActorTrackSegmentPlacement(actor+0x80, actor+0x1FC).
             * Byte-faithful port @ 0x00445F10 — writes world_pos[0..2] in 24.8 FP
             * AND seeds actor +0x84 (span_accum) + +0x86 (span_high) from span_raw,
             * AND clamps +0x8C (sub_lane) to (lane_count - 1) if out of range. */
            td5_track_init_actor_segment_placement(
                (int16_t *)(a + ACTOR_SPAN_RAW),
                (int32_t *)(a + ACTOR_WORLD_POS_X));

            /* [0x00435568-0x00435690] geometry-derive heading angle from strip,
             * then AngleFromVector12Full, then (angle+0x800)<<8 → actor+0x1f4.
             * For tighter fidelity, recycle_compute_heading_angle_12 walks the
             * span_type case dispatch; td5_track_compute_heading is the
             * port's existing equivalent path. We prefer the existing helper
             * here because it shares the same atan2 sign/wrap convention with
             * the rest of the port; the angle field +0x1f4 is then written
             * with the +0x800 bias as the original does. */
            td5_track_compute_heading((TD5_Actor *)a);

            /* [0x004356a6-bb] If polarity flag set, add 0x80000 to yaw (180°
             * flip = oncoming heading). Suppressed in one-way mode so the car
             * faces down-track like all other traffic. */
            yaw_pack = ACTOR_I32(a, ACTOR_YAW_ACCUM);
            if (!trf_oneway_traffic() && (q_flags & 1u) != 0u) {
                ACTOR_I32(a, ACTOR_YAW_ACCUM) = yaw_pack + 0x80000;
            }

            /* [0x004356bb-c2] ResetVehicleActorState(actor) at 0x00405d70 —
             * port equivalent zeroes velocities & integrates pose. */
            td5_physics_reset_actor_state((TD5_Actor *)a);

            /* [0x004356c7-c8] RefreshActorTrackProgressOffset(best_slot) at 0x004342e0 */
            td5_ai_seed_actor_track_progress_offset(best_slot);

            /* [0x004356cd-ce] NormalizeActorTrackWrapState(actor) at 0x00443fb0 */
            td5_track_normalize_actor_wrap((TD5_Actor *)a);

            /* [0x004356d3-de] Commit g_activeTrafficBusCursor += 4 (consume entry) */
            g_traffic_queue_ptr = qp + 4;

        } else {
            /* ====== RIGHT branch (0x004356ea-0x004358a6, selector=1) ====== */
            int32_t yaw_pack;
            int     remapped;

            /* [0x004356ea-f3] selector = 1 (RIGHT route / alt-segment) */
            rs[RS_ROUTE_TABLE_SELECTOR] = 1;

            /* [0x004354c5-0x0043550f + 0x004355e2-00] Inline jump-table scan:
             *   Find entry i where queue_span ∈ [entry.third, entry.third + (entry.high - entry.low) - 1].
             *   Result = queue_span + (entry.low - entry.third) (queue→main decode).
             *   No match: remapped = -1 (sentinel).
             *
             * The port's td5_track_apply_target_span_remap(lin_span,
             * is_canonical=0) implements the IDENTICAL math: entry[+0] read
             * as "remap_dst" (=low), entry[+2] as "remap_end_exc" (=high),
             * entry[+4] as "range_lo" (=third). Match condition:
             *   range_lo <= lin <= range_lo + (remap_end_exc - remap_dst) - 1
             * Result: lin + (remap_dst - range_lo)
             * — which is exactly queue_span + (low - third).
             *
             * Behavior contract: returns lin_span unchanged when no entry
             * matches; the original writes -1 in that case. We restore the
             * -1 sentinel by detecting "unchanged" outcome here. */
            remapped = td5_track_apply_target_span_remap((int)q_span, 0);
            if (remapped == (int)q_span) {
                /* No remap happened — either no jump entries or no match.
                 * Original stores -1 as the sentinel (OR EBP, 0xffffffff at
                 * 0x0043550f). Treat as -1. */
                remapped = -1;
            }

            /* [0x00435541-55] actor+0x80 = remapped; actor+0x8c = q_byte_3 - (strip_lane & 0xf). */
            ACTOR_I16(a, ACTOR_SPAN_RAW) = (int16_t)remapped;
            ACTOR_I8(a, ACTOR_SUB_LANE_INDEX) =
                (int8_t)((int)(int8_t)q_byte_3 - (int)(strip_lane_count & 0xFu));

            /* [0x0043555b-67] InitActorTrackSegmentPlacement byte-faithful port.
             * Seeds actor +0x84/+0x86 (span_accum/high), clamps +0x8C if sub_lane
             * exceeds lane_nibble, writes world_pos[0..2] in 24.8 FP. */
            if (remapped >= 0) {
                td5_track_init_actor_segment_placement(
                    (int16_t *)(a + ACTOR_SPAN_RAW),
                    (int32_t *)(a + ACTOR_WORLD_POS_X));
            }

            /* [0x00435568-0x00435690 mirror] heading + yaw + polarity.
             * One-way mode suppresses the 180° oncoming flip. */
            td5_track_compute_heading((TD5_Actor *)a);
            yaw_pack = ACTOR_I32(a, ACTOR_YAW_ACCUM);
            if (!trf_oneway_traffic() && (q_flags & 1u) != 0u) {
                ACTOR_I32(a, ACTOR_YAW_ACCUM) = yaw_pack + 0x80000;
            }

            /* [0x00435865-72] ResetVehicleActorState; RefreshActorTrackProgressOffset. */
            td5_physics_reset_actor_state((TD5_Actor *)a);
            td5_ai_seed_actor_track_progress_offset(best_slot);

            /* [0x00435877-78] ResolveActorSegmentBoundary(actor) at 0x00443ff0.
             * Real symbol from b99e36a (precise-00443FF0). Weakly-linked
             * forward decl; fall back to NormalizeWrap if unavailable. */
            if (&td5_track_resolve_actor_segment_boundary != NULL) {
                td5_track_resolve_actor_segment_boundary((TD5_Actor *)a);
            } else {
                /* Unreachable in this tree: td5_track.c defines the RSB port,
                 * so the weak symbol always resolves. Kept as a link-safety
                 * fallback only (NormalizeWrap does not decode out-of-ring
                 * raw spans). */
                td5_track_normalize_actor_wrap((TD5_Actor *)a);
            }

            /* [0x00435882-88] Commit g_activeTrafficBusCursor += 4. */
            g_traffic_queue_ptr = qp + 4;
        }
    }

    /* ====== LAB_0043588d: shared post-call state zero (both branches) ======
     * Original writes (all dwords unless marked):
     *   slot+0x314 = 0   (LONGITUDINAL_SPEED)
     *   slot+0x30c = 0   (STEERING_CMD)
     *   slot+0x379 = 0   (byte: VEHICLE_MODE)
     *   slot+0x1f0 = 0
     *   slot+0x1f8 = 0
     *   slot+0x1c0 = 0
     *   slot+0x1c4 = 0
     *   slot+0x1c8 = 0
     *   slot+0x1cc = 0   (LIN_VEL_X)
     *   route_state[+0x88] = 0   (RS_RECOVERY_STAGE at dword 0x22)
     *   slot+0x1d0 = 0
     *   route_state[+0xF0] = 0   (dword index 0x3C; port macro RS_SCRIPT_SPEED_PARAM
     *                              — but here it's used as a generic clear)
     *   slot+0x1d4 = 0   (LIN_VEL_Z)
     *   route_state[+0x7C] = -1  (RS_ENCOUNTER_HANDLE at dword 0x1F)
     *   word slot+0x338 = 0      (16-bit) — UNNAMED slot field
     */
    {
        char *aa = actor_ptr(best_slot);
        if (aa) {
            ACTOR_I32(aa, ACTOR_LONGITUDINAL_SPEED) = 0;
            ACTOR_I32(aa, ACTOR_STEERING_CMD)       = 0;
            ACTOR_U8 (aa, ACTOR_VEHICLE_MODE)       = 0;
            ACTOR_I32(aa, ACTOR_ROLL_ACCUM)         = 0;
            ACTOR_I32(aa, ACTOR_PITCH_ACCUM)        = 0;
            ACTOR_I32(aa, ACTOR_ANG_VEL_ROLL)       = 0;
            ACTOR_I32(aa, ACTOR_ANG_VEL_YAW)        = 0;
            ACTOR_I32(aa, ACTOR_ANG_VEL_PITCH)      = 0;
            ACTOR_I32(aa, ACTOR_LIN_VEL_X)          = 0;
            ACTOR_I32(aa, ACTOR_LIN_VEL_Y)          = 0;
            ACTOR_I32(aa, ACTOR_LIN_VEL_Z)          = 0;
            ACTOR_I16(aa, ACTOR_FRAME_COUNTER)      = 0;
        }
        /* route_state byte-direct writes match the original's
         * `[uVar11 + literal]` style. */
        *(int32_t *)((uint8_t *)rs + 0x88) = 0;
        *(int32_t *)((uint8_t *)rs + 0xF0) = 0;
        *(int32_t *)((uint8_t *)rs + 0x7C) = -1;
        /* Mirror into port's semantic macros for consistency. */
        rs[RS_RECOVERY_STAGE]   = 0;
        rs[RS_ENCOUNTER_HANDLE] = -1;
        /* Track recovery stage shadow used by other port code: clear too. */
        if (best_slot >= 0 && best_slot < TD5_MAX_TOTAL_ACTORS) {
            g_traffic_recovery_stage[best_slot] = 0;
        }
    }

    /* [#5 2026-06-20] A recycled slot is a fresh car: clear any (permanent) wreck
     * state so the reused slot drives again and the traffic pool is never starved
     * by totalled cars left behind the player. */
    if (best_slot >= 0 && best_slot < TD5_MAX_TOTAL_ACTORS) {
        g_actor_broken_down[best_slot]  = 0;
        g_actor_broken_ticks[best_slot] = 0;
    }

    TD5_LOG_I(LOG_TAG,
              "recycle_traffic: slot=%d player_span=%d q_span=%d q_lane=%u q_flags=0x%02X dist=%d",
              best_slot, (int)player_span_norm, (int)q_span, q_byte_3, q_flags, best_dist);
}

/**
 * InitializeTrafficActorsFromQueue: fill slots 6-11 from the head
 * of the TRAFFIC.BUS queue at race start.
 */
void td5_ai_set_traffic_queue(const uint8_t *data, int size) {
    /* Store the raw pointer — caller owns the backing buffer for the race
     * lifetime. `size` is informational; the queue is actually terminated
     * by a span == -1 sentinel record. */
    g_traffic_queue_base = data;
    g_traffic_queue_ptr  = data;
    TD5_LOG_I(LOG_TAG, "traffic queue bound: data=%p size=%d records=%d",
              (const void *)data, size, size / 4);
}

/* Byte-faithful port of InitializeTrafficActorsFromQueue @ 0x00435940.
 *
 * Original signature: void __stdcall InitializeTrafficActorsFromQueue(void)
 * Spawns ambient traffic actors into slots [6, min(g_racerCount, 12)).
 * Source: Ghidra disassembly listing 0x00435940-0x00435CB7 (271 instructions).
 *
 * [CONFIRMED @ 0x00435940] L5 audit 2026-05-18 (TD5_pool0 read-only) — byte-
 * faithful with original for all in-loop logic:
 *   - Outer gate `if (6 < g_racerCount)` matches 0x0043595D.
 *   - racer_cap = min(racer_count, 12) matches 0x0043597E.
 *   - Per-slot initial local_18=6, local_c=0x28 match 0x0043595B-70.
 *   - Branch condition (lane_count > queue.sub_lane) matches JA at 0x004359C1.
 *   - NORMAL path span_type switch (cases 1/2/5, 3/4, 6/7) byte-faithful.
 *   - REMAP path inlined ComputeActorTrackHeading switch byte-faithful.
 *   - Yaw computation `(angle + 0x800) << 8` matches 0x435C44 / 0x00435A77.
 *   - Polarity flip +0x80000 matches 0x435C58 / 0x00435A88.
 *   - Per-slot advance: qp+=4, slot++, local_c+=4 matches 0x00435C8B-CA5.
 *
 * [ARCH-DIVERGENCE] Three intentional port-side divergences kept post-audit.
 * See `reference_arch_init_traffic_actors_2026-05-18.md` for full rationale.
 *   D1. REMAP-miss returns input span vs orig -1 sentinel; port re-checks
 *       equality and substitutes -1 to match orig externally.
 *   D2. Trailing common ops (ACTOR_SLOT_INDEX mirror + RS_SLOT_INDEX +
 *       RS_ENCOUNTER_HANDLE = -1) are port-only bookkeeping; orig achieves
 *       the same via EBX address-mode addressing + ResetVehicleActorState
 *       side-effects.
 *   D3. RS_DIRECTION_POLARITY (legacy alias 0x25) dual-write removed
 *       2026-05-14 after confirming no original readers. Orig writes
 *       dword 0x3F = gActorRouteDirectionPolarity only.
 *
 * Per-slot algorithm:
 *   1. Read 4-byte queue record (span, polarity_byte, sub_lane).
 *   2. Compute strip-record lane_count = strip[queue.span].byte3 & 0xF.
 *   3. If queue.sub_lane < lane_count: NORMAL path (route selector = 0).
 *      Else: REMAP path (route selector = 1) — search junction-remap table
 *      and adjust span/sub_lane.
 *   4. Common: place actor, build yaw, ResetVehicleActorState,
 *      RefreshActorTrackProgressOffset (NORMAL) or ComputeTrackSpanProgress
 *      + ComputeSignedTrackOffset (REMAP), NormalizeActorTrackWrapState.
 *   5. Advance queue pointer 4 bytes.
 *
 * Divergences from existing port v0 (replaced 2026-05-14):
 *   - Adds ResetVehicleActorState + NormalizeActorTrackWrapState calls per
 *     original behavior (v0 skipped these).
 *   - Inline switch geometry matches ComputeActorTrackHeading @ 0x00435CE0
 *     (REMAP path) and an inline AngleFromVector12Full (NORMAL path).
 *   - REMAP path now seeds RS_TRACK_PROGRESS + RS_TRACK_OFFSET_BIAS via
 *     ComputeTrackSpanProgress + ComputeSignedTrackOffset (per original
 *     LAB_00435a96-bd).
 *   - REMAP path sets actor.span_normalized to ORIGINAL queue.span
 *     (post-call, per 0x00435ad1), not the remapped span.
 *   - REMAP path subtracts lane_count from sub_lane (per 0x00435a59 SUB).
 *
 * [ARCH-DIVERGENCE D3] direction-polarity-macro: the original writes polarity
 * at byte 0xFC of route_state slot (= dword index 0x3F =
 * gActorRouteDirectionPolarity). The port previously had
 * RS_DIRECTION_POLARITY = 0x25 (byte 0x94) — an established port-wide macro
 * mismatch. The dual-write defence was removed 2026-05-14 after confirming
 * no original readers of the 0x25 alias. See
 * reference_arch_init_traffic_actors_2026-05-18.md for catalogue.
 */
void td5_ai_init_traffic_actors(void) {
    int local_18;       /* slot counter (original local_18, starts at 6) */
    int local_c;        /* per-slot small constant (slot*4 + 0x10), starts at 0x28 */
    const uint8_t *qp;  /* g_activeTrafficBusCursor queue cursor */
    int racer_count;
    int racer_cap;

    /* 0x00435940-50: gate on g_racerCount > 6 */
    racer_count = g_active_actor_count;
    if (racer_count <= g_traffic_slot_base)
        return;

    /* [PORT ENHANCEMENT dynamic-traffic] GTA-style spawner replaces the queue
     * fill entirely (and works on tracks WITHOUT a TRAFFIC.BUS, e.g. TD6
     * conversions — hence this gate sits before the queue NULL check).
     * [Traffic] Dynamic=0 falls through to the byte-faithful queue path. */
    if (g_td5.ini.traffic_dynamic && g_td5.traffic_enabled) {
        td5_ai_traffic_dynamic_race_init();
        return;
    }

    qp = g_traffic_queue_ptr ? g_traffic_queue_ptr : g_traffic_queue_base;
    if (!qp) {
        TD5_LOG_W(LOG_TAG, "init_traffic_actors: g_traffic_queue_ptr is NULL");
        return;
    }

    /* [DIAG fix-1780404735 upstream-remap] track how often this race-start fill
     * runs and how far the queue cursor has advanced. The original calls
     * InitializeTrafficActorsFromQueue ONCE per race; if the port calls it
     * repeatedly the cursor walks deep into the queue into branch-entries that
     * miss the junction remap (-> span=-1 -> origin placement -> stuck). */
    {
        static int s_init_traffic_calls = 0;
        s_init_traffic_calls++;
        TD5_LOG_I(LOG_TAG,
                  "init_traffic_ENTER: call#=%d cursor_off=%ld span_count=%d",
                  s_init_traffic_calls,
                  (long)(g_traffic_queue_base ? (qp - g_traffic_queue_base) : -1),
                  td5_track_get_span_count());
    }

    /* 0x00435975-7e: cap iteration at min(racer_count, traffic_base+6 traffic).
     * [PORT] traffic base is g_traffic_slot_base (6 legacy / 16 big fields). */
    racer_cap = (racer_count > g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS)
                ? (g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS) : racer_count;

    /* Initial loop state (0x4359 5b/68/63/70) — traffic actors start right
     * after the racer slots (g_traffic_slot_base: 6 legacy, 16 big fields). */
    local_18 = g_traffic_slot_base;             /* 6 legacy */
    local_c  = g_traffic_slot_base * 4 + 0x10;  /* 0x28 legacy */

    while (local_18 < racer_cap) {
        char *a = actor_ptr(local_18);
        int32_t *rs = route_state(local_18);
        int16_t queue_span;
        uint8_t queue_byte2;          /* polarity in bit 0 */
        uint8_t queue_byte3;          /* sub_lane */
        int polarity_bit;
        int lane_count;
        int orig_queue_span;          /* preserved for REMAP path post-call */

        queue_span  = td5_read_le16s(qp);
        /* [QUEUE SENTINEL 2026-09-29] Stop at the span == -1 terminator. The
         * original only ever filled 6 slots from a long queue, so it never
         * reached the end; the port's TD5_MAX_TRAFFIC_SLOTS (64) and a second
         * init call that resumes from the saved cursor ran straight past it
         * and placed cars on garbage spans (e.g. 25142), which the next
         * recycle then used as a strip index -> access violation (Cop Chase on
         * Moscow with the legacy queue path). Slots left unfilled stay parked
         * and the recycle, which already honours the sentinel, owns them. */
        if (queue_span == -1) {
            TD5_LOG_I(LOG_TAG, "init_traffic: queue sentinel reached at slot=%d (cap=%d), rest left parked",
                      local_18, racer_cap);
            break;
        }
        queue_byte2 = qp[2];
        queue_byte3 = qp[3];
        orig_queue_span = (int)queue_span;
        /* [traffic one-way] Force forward heading; otherwise honour TRAFFIC.BUS
         * bit 0. Zeroing here propagates to the polarity store, both yaw-flip
         * sites, and the diagnostic log below. */
        polarity_bit = trf_oneway_traffic() ? 0 : ((int)queue_byte2 & 1);

        /* 0x435989-9d: common writes — polarity, local_c, RECOVERY_STAGE=0,
         * g_actor_traffic_recovery_stage=0. Polarity goes to dword 0x3F (= gActorRouteDirectionPolarity
         * @ 0x004afc5c). Prior port also wrote dword 0x25 (legacy macro) but
         * that field has no references in the original — the dual-write was
         * unnecessary and is now removed.
         * `local_c` (slot*4+0x10) writes the field at byte 0x68 within
         * route_state (dword 0x1A) — original semantics unknown; mirror raw. */
        rs[RS_ROUTE_DIRECTION_POLARITY] = polarity_bit;
        rs[0x1A] = local_c;                         /* DAT_004afbc8[slot] */
        rs[RS_RECOVERY_STAGE] = 0;                  /* dword 0x22 */
        rs[RS_SCRIPT_SPEED_PARAM] = 0;              /* dword 0x3C = g_actor_traffic_recovery_stage[slot] */
        g_traffic_recovery_stage[local_18] = 0;     /* port-side mirror */

        /* 0x004359a0-bf: compute lane_count for branching */
        {
            const TD5_StripSpan *strip_base =
                (const TD5_StripSpan *)g_strip_span_base;
            int span_idx = (int)queue_span;
            uint8_t strip_byte3 = 0;

            if (strip_base && span_idx >= 0 && span_idx < g_strip_span_count) {
                strip_byte3 = ((const uint8_t *)&strip_base[span_idx])[3];
            }
            lane_count = (int)(strip_byte3 & 0x0F);
        }

        /* Branch on (lane_count > queue.sub_lane) — JA at 0x004359c1.
         * JA-taken (NORMAL path) means lane_count strictly greater. */
        if (lane_count > (int)queue_byte3) {
            /* ---------- NORMAL path (selector = 0, 0x00435b0d) ---------- */
            const TD5_StripSpan *strip_base =
                (const TD5_StripSpan *)g_strip_span_base;
            const TD5_StripVertex *vpool =
                (const TD5_StripVertex *)g_strip_vertex_base;
            const TD5_StripSpan *sp;
            const int16_t *psVar2;   /* left vertex base shorts */
            const int16_t *psVar3;   /* right vertex base shorts */
            int32_t local_10 = 0;    /* dx component */
            int32_t local_14 = 0;    /* dz component */
            int has_geom = 0;
            int angle_full;
            int32_t yaw_stored;

            rs[RS_ROUTE_TABLE_SELECTOR] = 0;

            /* 0x435b10-2b: actor.span_raw = queue.span; actor.sub_lane = queue.byte3 */
            ACTOR_I16(a, ACTOR_SPAN_RAW) = queue_span;
            ACTOR_U8(a, ACTOR_SUB_LANE_INDEX) = queue_byte3;

            /* 0x435b2e: InitActorTrackSegmentPlacement(&actor.span_raw, &actor.world_pos).
             * Byte-faithful port @ 0x00445F10. Seeds:
             *   actor+0x84 (span_accum) = span_raw
             *   actor+0x86 (span_high)  = span_raw
             *   actor+0x8C (sub_lane)   = clamp if >= lane_nibble
             *   actor+0x1FC/+0x200/+0x204 = 4-vertex barycenter (24.8 FP). */
            td5_track_init_actor_segment_placement(
                (int16_t *)(a + ACTOR_SPAN_RAW),
                (int32_t *)(a + ACTOR_WORLD_POS_X));

            /* 0x435b33-72: load strip[span] + first/second vertex pointers */
            sp = NULL;
            psVar2 = psVar3 = NULL;
            if (strip_base && vpool &&
                queue_span >= 0 && queue_span < g_strip_span_count) {
                sp = &strip_base[queue_span];
                psVar2 = (const int16_t *)&vpool[sp->left_vertex_index];
                psVar3 = (const int16_t *)&vpool[sp->right_vertex_index];
                has_geom = 1;
            }

            /* Switch on strip type byte 0 (sp->span_type).
             * Original disassembles to a jump table at 0x00435cb8 covering
             * type-1 in [0,6]; type 0 or type > 7 falls through to the
             * default which leaves local_10/local_14 as their stack values.
             * For first iteration these are uninitialized. To produce
             * deterministic-port behavior on default-type spans, leave both
             * components at 0 (since stack residue is non-deterministic). */
            if (has_geom) {
                switch (sp->span_type) {
                case 1: case 2: case 5: {
                    int32_t dx, dz_part;
                    dx = ((int32_t)psVar2[3] - (int32_t)psVar3[3])
                       - (int32_t)psVar3[0] + (int32_t)psVar2[0];
                    local_10 = (dx + ((dx >> 31) & 3)) >> 2;
                    dz_part = ((int32_t)psVar2[5] - (int32_t)psVar3[5])
                            - (int32_t)psVar3[2];
                    {
                        int32_t dz = dz_part + (int32_t)psVar2[2];
                        local_14 = (dz + ((dz >> 31) & 3)) >> 2;
                    }
                    break;
                }
                case 3: case 4: {
                    int32_t dx, dz_part;
                    dx = ((int32_t)psVar2[3] - (int32_t)psVar3[6])
                       - (int32_t)psVar3[3] + (int32_t)psVar2[0];
                    local_10 = (dx + ((dx >> 31) & 3)) >> 2;
                    dz_part = ((int32_t)psVar2[5] - (int32_t)psVar3[8])
                            - (int32_t)psVar3[5];
                    {
                        int32_t dz = dz_part + (int32_t)psVar2[2];
                        local_14 = (dz + ((dz >> 31) & 3)) >> 2;
                    }
                    break;
                }
                case 6: case 7: {
                    int32_t dx, dz;
                    dx = ((int32_t)psVar2[6] - (int32_t)psVar3[3])
                       + (int32_t)psVar2[3] - (int32_t)psVar3[0];
                    local_10 = (dx + ((dx >> 31) & 3)) >> 2;
                    dz = ((int32_t)psVar2[8] - (int32_t)psVar3[5])
                       - (int32_t)psVar3[2] + (int32_t)psVar2[5];
                    local_14 = (dz + ((dz >> 31) & 3)) >> 2;
                    break;
                }
                default:
                    /* Original default: skip recompute, retain stack values.
                     * Port treats as 0/0 for determinism. */
                    break;
                }
            }

            /* 0x435c37-44: yaw = (AngleFromVector12Full(dx, dz) + 0x800) << 8 */
            angle_full = ai_angle_from_vector(local_10, local_14);
            yaw_stored = (angle_full + 0x800) << 8;
            ACTOR_I32(a, ACTOR_YAW_ACCUM) = yaw_stored;

            /* 0x435c47-58: polarity flip — add 0x80000 */
            if (polarity_bit) {
                yaw_stored += 0x80000;
                ACTOR_I32(a, ACTOR_YAW_ACCUM) = yaw_stored;
            }

            /* 0x435c5c-60: ResetVehicleActorState(actor) */
            td5_physics_reset_actor_state((TD5_Actor *)a);

            /* 0x435c69-6a: RefreshActorTrackProgressOffset(slot) */
            td5_ai_seed_actor_track_progress_offset(local_18);

            /* 0x435c6f-70: NormalizeActorTrackWrapState(actor) */
            td5_track_normalize_actor_wrap((TD5_Actor *)a);
        }
        else {
            /* ---------- REMAP path (selector = 1, 0x004359c7) ----------
             *
             * Original walks the junction-remap table at g_trackStripBlobAliasJunction+0x18,
             * matching queue.span into [range_lo, range_lo + (B - A) - 1].
             * On match: remapped = (A - C) + queue.span. On miss: -1.
             *
             * Port reuses td5_track_apply_target_span_remap which performs
             * the same walker but returns the input span (not -1) on miss.
             * [ARCH-DIVERGENCE D1] queue records whose span is outside every
             * junction range will have remapped_span = queue.span here, vs
             * -1 in original. Local re-check below substitutes -1 to match
             * orig externally. See
             * reference_arch_init_traffic_actors_2026-05-18.md. */
            int remapped_int;
            int16_t remapped_span;

            rs[RS_ROUTE_TABLE_SELECTOR] = 1;

            remapped_int = td5_track_apply_target_span_remap((int)queue_span, 0);

            if (remapped_int == (int)queue_span) {
                /* Junction-remap MISS. This fires on the 2nd (down-track) traffic
                 * fill when a queue record asks for a BRANCH lane
                 * (sub_lane >= lane_count) off a span that has no matching
                 * junction-remap entry on this track. The original sets a -1
                 * sentinel and then indexes strip[-1] (garbage); the port's
                 * range-guarded placement zeroed that to the world ORIGIN,
                 * stranding a visible, immovable traffic car off-track
                 * (user-reported "traffic standing still" / dead car at spawn).
                 *
                 * [SOURCE-PORT FIX S20 2026-06-05] Instead of stranding it, fall
                 * back to a NORMAL main-road placement at the queued span on the
                 * canonical (LEFT) route, so the car spawns on-track and cruises
                 * like the rest. Selector + route ptr are set to canonical so the
                 * Stage-2 heading check stays aligned (a branch-route car on the
                 * main road would otherwise trip the recovery brake). Strictly
                 * better than the origin-strand; only changes the miss case. */
                remapped_span = (int16_t)queue_span;
                rs[RS_ROUTE_TABLE_SELECTOR] = 0;
                if (g_route_tables[0])
                    rs[RS_ROUTE_TABLE_PTR] = ROUTE_TABLE_LEFT;
                TD5_LOG_I(LOG_TAG,
                          "init_remap_MISS: slot=%d queue_span=%d sub_lane=%d "
                          "lane_count=%d -> main-road fallback (was origin-strand)",
                          local_18, (int)queue_span, (int)queue_byte3, lane_count);
            } else {
                remapped_span = (int16_t)remapped_int;
            }

            /* 0x00435a2b-5b: actor.span_raw = remapped; actor.sub_lane =
             * queue.byte3 - lane_count. */
            ACTOR_I16(a, ACTOR_SPAN_RAW) = remapped_span;
            ACTOR_U8(a, ACTOR_SUB_LANE_INDEX) = (uint8_t)((int)queue_byte3 - lane_count);

            /* 0x00435a5e: InitActorTrackSegmentPlacement(&span_raw, &world_pos).
             * Byte-faithful port @ 0x00445F10 — defensive guard: original has none
             * but our table-driven path can index into NULL span pool. The helper
             * itself early-returns with zeroed out_pos when track isn't bound. */
            td5_track_init_actor_segment_placement(
                (int16_t *)(a + ACTOR_SPAN_RAW),
                (int32_t *)(a + ACTOR_WORLD_POS_X));

            /* 0x00435a67: ComputeActorTrackHeading(actor) → 12-bit angle.
             * Inline the original switch + AngleFromVector12 to avoid the
             * extra +0x290 heading_normal write that td5_track_compute_heading
             * (port of 0x00434350) performs. */
            {
                const TD5_StripSpan *strip_base =
                    (const TD5_StripSpan *)g_strip_span_base;
                const TD5_StripVertex *vpool =
                    (const TD5_StripVertex *)g_strip_vertex_base;
                const TD5_StripSpan *sp = NULL;
                const int16_t *psVar2 = NULL;
                const int16_t *psVar3 = NULL;
                int32_t uVar9 = 0, param_1 = 0;
                int angle12;
                int32_t yaw_stored;
                int rs_span = (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_RAW);

                if (strip_base && vpool &&
                    rs_span >= 0 && rs_span < g_strip_span_count) {
                    sp = &strip_base[rs_span];
                    psVar2 = (const int16_t *)&vpool[sp->left_vertex_index];
                    psVar3 = (const int16_t *)&vpool[sp->right_vertex_index];

                    switch (sp->span_type) {
                    case 1: case 2: case 5: {
                        int32_t iVar6 = ((int32_t)psVar2[3] - (int32_t)psVar3[3])
                                      - (int32_t)psVar3[0] + (int32_t)psVar2[0];
                        int32_t iVar5 = (int32_t)psVar2[5] - (int32_t)psVar3[5]
                                      - (int32_t)psVar3[2] + (int32_t)psVar2[2];
                        iVar6 = iVar6 + ((iVar6 >> 31) & 3);
                        param_1 = (iVar5 + ((iVar5 >> 31) & 3)) >> 2;
                        uVar9 = iVar6 >> 2;
                        break;
                    }
                    case 3: case 4: {
                        int32_t iVar6 = ((int32_t)psVar2[3] - (int32_t)psVar3[6])
                                      - (int32_t)psVar3[3] + (int32_t)psVar2[0];
                        int32_t iVar5 = (int32_t)psVar2[5] - (int32_t)psVar3[8]
                                      - (int32_t)psVar3[5] + (int32_t)psVar2[2];
                        iVar6 = iVar6 + ((iVar6 >> 31) & 3);
                        param_1 = (iVar5 + ((iVar5 >> 31) & 3)) >> 2;
                        uVar9 = iVar6 >> 2;
                        break;
                    }
                    case 6: case 7: {
                        int32_t iVar6 = ((int32_t)psVar2[6] - (int32_t)psVar3[3])
                                      + (int32_t)psVar2[3] - (int32_t)psVar3[0];
                        int32_t iVar5 = ((int32_t)psVar2[8] - (int32_t)psVar3[5])
                                      - (int32_t)psVar3[2] + (int32_t)psVar2[5];
                        param_1 = (iVar5 + ((iVar5 >> 31) & 3)) >> 2;
                        uVar9 = (iVar6 + ((iVar6 >> 31) & 3)) >> 2;
                        break;
                    }
                    default:
                        /* default leaves uVar9 = param_1 = 0 (initial). */
                        break;
                    }
                }

                /* 0x00435dd1-44: quadrant-fold dispatch onto AngleFromVector12.
                 * Use the existing port helper ai_angle_from_vector for the
                 * full-circle equivalent. */
                angle12 = ai_angle_from_vector(uVar9, param_1);
                yaw_stored = (angle12 + 0x800) << 8;
                ACTOR_I32(a, ACTOR_YAW_ACCUM) = yaw_stored;

                if (polarity_bit) {
                    yaw_stored += 0x80000;
                    ACTOR_I32(a, ACTOR_YAW_ACCUM) = yaw_stored;
                }
            }

            /* 0x00435a91: ResetVehicleActorState(actor) */
            td5_physics_reset_actor_state((TD5_Actor *)a);

            /* 0x00435a96-b8: ComputeTrackSpanProgress + ComputeSignedTrackOffset
             * — seed RS_TRACK_PROGRESS and RS_TRACK_OFFSET_BIAS. The original
             * indexes the route table by actor.span_normalized (which at this
             * point is still zero/uninit); the port helper does likewise. */
            {
                int span_raw = (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_RAW);
                int span_norm = (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_NORMALIZED);
                int32_t pos[3];
                int64_t prog64;
                int32_t progress;
                int route_byte = 0;
                pos[0] = ACTOR_I32(a, ACTOR_WORLD_POS_X);
                pos[1] = TD5_ACTOR_AT(a)->world_pos.y;
                pos[2] = ACTOR_I32(a, ACTOR_WORLD_POS_Z);
                prog64 = td5_track_compute_span_progress(span_raw, pos);
                progress = (int32_t)(uint32_t)(prog64 & 0xFFFFFFFF);
                rs[RS_TRACK_PROGRESS] = progress;

                {
                    const uint8_t *rb =
                        td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
                    /* [STALE SPAN GUARD 2026-10-09] The comment above assumes
                     * span_normalized "is still zero/uninit" here. That holds
                     * for a fresh pool, not for a RECYCLED slot: nothing zeroed
                     * the actor pool between the previous race and this track's
                     * load (see td5_ai_invalidate_actor_track_state), so the
                     * field can still hold a span from a longer track. Bound the
                     * read against the table that is actually loaded. */
                    if (rb && span_norm >= 0 &&
                        td5_ai_route_span_valid(rs[RS_ROUTE_TABLE_PTR], span_norm)) {
                        route_byte = (int)rb[(size_t)(unsigned)span_norm * 3u];
                    }
                }
                rs[RS_TRACK_OFFSET_BIAS] =
                    td5_track_compute_signed_offset(span_raw, progress, route_byte);
            }

            /* 0x00435abe-c1: NormalizeActorTrackWrapState(actor) */
            td5_track_normalize_actor_wrap((TD5_Actor *)a);

            /* 0x00435ac6-d1: actor.span_normalized = ORIGINAL queue.span
             * (the un-remapped one), as final write. */
            *(int16_t *)(a + 0x082) = (int16_t)orig_queue_span;
        }

        /* ---------- common trailing ops (port-side bookkeeping) ----------
         * [ARCH-DIVERGENCE D2] The original 0x00435940 does NOT zero
         * steering_cmd / vehicle_mode / etc — those resets happen in
         * ResetVehicleActorState. We also mirror the slot index here for
         * AI dispatcher consumption (port-only). Orig achieves equivalent
         * state via EBX address-mode addressing. See
         * reference_arch_init_traffic_actors_2026-05-18.md. */
        ACTOR_U8(a, ACTOR_SLOT_INDEX) = (uint8_t)local_18;
        rs[RS_SLOT_INDEX] = local_18;
        rs[RS_ENCOUNTER_HANDLE] = -1;

        TD5_LOG_I(LOG_TAG,
                  "init_traffic: slot=%d span=%d remapped=%d lane=%d "
                  "polarity=%d sel=%d pos=(%d,%d,%d)",
                  local_18, orig_queue_span,
                  (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_RAW),
                  (int)ACTOR_U8(a, ACTOR_SUB_LANE_INDEX),
                  polarity_bit, (int)rs[RS_ROUTE_TABLE_SELECTOR],
                  ACTOR_I32(a, ACTOR_WORLD_POS_X),
                  TD5_ACTOR_AT(a)->world_pos.y,
                  ACTOR_I32(a, ACTOR_WORLD_POS_Z));

        /* 0x00435c8b-ca5: advance queue pointer, slot, local_c, racer_cap reload */
        qp += 4;
        local_18 += 1;
        local_c  += 4;

        /* 0x00435c85-78: reload g_racerCount each iteration (in case it
         * changed; mirror original even if our port doesn't mutate it
         * mid-loop). [PORT: N-way] re-cap to the traffic region end
         * (g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS) so big fields fill all
         * traffic slots, not just one — must match the top cap at 0x435975.
         * Legacy (base 6) => 12, byte-identical. */
        racer_count = g_active_actor_count;
        racer_cap = (racer_count > g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS)
                    ? (g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS) : racer_count;
    }

    g_traffic_queue_ptr = qp;
}

/**
 * UpdateTrafficRoutePlan: 7-stage FSM per traffic slot.
 *
 * Stage 1 (recycle):   Call RecycleTrafficActorFromQueue
 * Stage 2 (heading):   Heading misalignment check -> enter recovery if > 90 deg
 * Stage 3 (edge):      Edge-of-track / recovery bail-out -> brake and return
 * Stage 4 (normal):    Set constant speed (encounter_steering_override = 0x3C)
 * Stage 5 (target):    Compute next target span (accounting for direction polarity)
 * Stage 6 (steer):     Call UpdateActorSteeringBias with weight 0x8000
 * Stage 7 (yield):     FindNearestRoutePeer -> brake if closing on peer
 *
 * [precise-00435E80] Byte-faithful port from 0x00435E80 disassembly listing.
 *
 * [CONFIRMED @ 0x00435E80] L5 promotion sweep audit (2026-05-18).
 *   - Stages 1-7 enumerated above match orig FSM block layout
 *     (0x00435E80..0x00436A6F, 2142 bytes / 521 instructions).
 *   - Stage 2 ref_slot via rs[RS_SLOT_INDEX], not param_1 — CONFIRMED at
 *     0x00435EA6-0x00435FA8 EBX+0xD4 dispatch.
 *   - Stage 2 polarity reads RS_ROUTE_DIRECTION_POLARITY (dword 0x3F),
 *     not the prior incorrectly-aliased 0x25 — CONFIRMED at 0x00435EF4.
 *   - Stage 2 strict hdelta band (0x400, 0xC00) — CONFIRMED at
 *     0x00435F2B JLE / 0x00435F32 JGE pair.
 *   - Stage 2 special-encounter audio cleanup asymmetric — orig only
 *     clears g_encounter_tracked_handle on polarity==0 path.
 *   - Stage 5 target span calculation accounts for polarity sign flip.
 *   - Stage 7 yield brake — FindNearestRoutePeer dispatch verified.
 *
 * KNOWN DIVERGENCES: none documented (port commits document the four
 * shipped fixes vs prior approximate port).
 *
 * Effective level: L5 (byte-faithful end-to-end).
 *
 * Notable fixes vs prior approximate port:
 *   - Stage 2 reads heading/yaw_accum from the REFERENCE actor
 *     (actor_ptr(rs[RS_SLOT_INDEX])), not from the param_1 actor. Original
 *     dereferences EBX+0xD4 = rs[RS_SLOT_INDEX] before every per-actor read.
 *   - Stage 2 random-recovery seed reads actor[0].world_pos_z (DAT_004ab30c),
 *     not the local g_ai_frame_counter. Same source the original uses.
 *   - Stage 2 special-encounter cleanup: slot==9 + !wanted_mode in
 *     polarity==0 path stops audio AND clears handle. polarity!=0 path
 *     stops audio only — DOES NOT clear the handle. Original asymmetric.
 *   - Stage 3 bail-out checks rs[RS_SCRIPT_SPEED_PARAM] (g_actor_traffic_recovery_stage) and
 *     g_traffic_recovery_stage[slot] (DAT_004afbe8). Prior port duplicated
 *     the recovery check and never read the script-speed-param sentinel.
 *   - Stage 2 hdelta band check uses strict bounds (0x400, 0xC00) per the
 *     JLE/JGE pair at 0x435F2B/0x435F32, not >= and <=.
 */

/* ========================================================================
 * SOURCE-PORT ENHANCEMENT — Smart Traffic (S20, 2026-06-05)
 *
 * The original background traffic is deliberately simple: a flat 0x3c cruise
 * command [CONFIRMED @ 0x00435E80], a fully deterministic junction route
 * (a linear remap-table walk, NO RNG — confirmed _rand @ 0x00448157 is never
 * called from the route path), and no active lateral wall avoidance (traffic
 * slots >= 6 are even skipped by the lateral wall-contact synthesis, see
 * td5_track.c:1035). This block layers three OPTIONAL, individually-gateable
 * behaviours on top, applied ONLY to traffic slots (>= g_traffic_slot_base);
 * racing AI (slots 0..5, a different code path entirely) is untouched. With
 * [Traffic] TrafficSmart=0 the traffic is byte-faithful again.
 *
 *   1. WallAvoid     — bias an edge-lane car's lateral target toward the lane
 *                      interior so it stops scraping the rail.
 *   2. AvoidSlowLane — prefer the asphalt lane over an off-road shoulder lane
 *                      (the only per-lane attribute the track exposes is the
 *                      lane bitmask + surface_attribute; there is NO native
 *                      lane-speed field, so this is a clearly-marked heuristic).
 *   3. Lookahead     — when a car is close ahead in our lane, change to a clear
 *                      adjacent lane (and ease the hard brake) instead of just
 *                      ramming/braking. Falls back to the faithful TTC brake.
 *
 * All three operate purely on the traffic car's lateral target / chosen sub-lane
 * — they do NOT touch route_state, the route table, or the actor's yaw, so they
 * neither trip the heading-recovery brake nor perturb racer routing.
 *
 * REMOVED (was behaviour "RandomBranch"): assigning each traffic car a random
 * route table to vary branches at forks. TD5 traffic STRICTLY follows one
 * prescribed route, enforced by the Stage-2 heading-misalignment recovery brake
 * (UpdateTrafficRoutePlan @ 0x00435E80): re-pointing a live car at a different
 * route table desynced its yaw from the new route's heading bytes, tripping the
 * recovery brake -> the car froze in place until recycled (visible as "traffic
 * standing still"). It also fed the faithful racer peer-scan
 * td5_ai_find_offset_peer (which reads traffic route_state) and shifted racer
 * race-lines. A faithful, stable random-branch lever does not exist on top of
 * the route-following + recovery design, so the behaviour was dropped. */

/* Per-actor smart-traffic state (indexed by actor slot). */
int8_t   s_traffic_lane_bias[TD5_MAX_TOTAL_ACTORS];     /* situational lane offset (-1/0/+1), 1-tick latency */
/* [BRANCH MERGE REALIGN 2026-09-12] previous-tick SPAN_RAW per traffic slot, used
 * to detect the corridor<->main crossing. File-scope so race-init can clear the
 * valid flags -- a stale span from a previous race must not trigger a tick-1
 * realign. */
static int16_t  s_prev_span_raw[TD5_MAX_TOTAL_ACTORS];
static uint8_t  s_prev_span_valid[TD5_MAX_TOTAL_ACTORS];
static int      s_traffic_stuck_frames[TD5_MAX_TOTAL_ACTORS];  /* AntiFreeze: consecutive recovery-frozen ticks */
/* [#3 COLLISION-DEADLOCK ESCAPE 2026-06-19] */
static int      s_traffic_stall_frames[TD5_MAX_TOTAL_ACTORS];  /* consecutive near-stopped ticks */
static int16_t  s_traffic_escape_ticks[TD5_MAX_TOTAL_ACTORS];  /* remaining escape-burst ticks */
static int8_t   s_traffic_escape_side[TD5_MAX_TOTAL_ACTORS];   /* current escape steer side (-1/+1) */
/* [R3-10 ANTI-PILEUP STRENGTHEN 2026-06-19] Forward-PROGRESS jam detection +
 * persistent escape lane. The old escape only fired on |speed|<thresh for 45
 * ticks, so a car that keeps BUMPING (grinding forward a few units, never fully
 * stopping) never qualified and ground against its neighbour forever. These
 * track real along-track progress via ACTOR_SPAN_ACCUM (monotonic, remap-immune)
 * over a sliding window: too few spans of progress over the window == jammed,
 * regardless of instantaneous speed. After a burst, an escape LANE bias + a
 * cooldown make the car commit to a clear lane instead of re-braking into the
 * same peer and re-jamming. All deterministic (replicated span accum + tick
 * counters + slot parity, no rand) -> MP-lockstep safe. */
static int16_t  s_traffic_prog_accum[TD5_MAX_TOTAL_ACTORS];    /* span-accum at window start */
static int16_t  s_traffic_prog_window[TD5_MAX_TOTAL_ACTORS];   /* ticks elapsed in this window */
static int16_t  s_traffic_lowprog[TD5_MAX_TOTAL_ACTORS];       /* consecutive low-progress ticks */
static uint8_t  s_traffic_lowprog_latch[TD5_MAX_TOTAL_ACTORS]; /* 1 = last window showed no progress */
static int16_t  s_traffic_escape_cooldown[TD5_MAX_TOTAL_ACTORS];/* post-escape re-arm suppression */
/* s_traffic_escape_lane / s_traffic_escape_lane_ttl are declared near the top
 * globals (td5_ai_smart_traffic_lane, defined earlier, reads them). */

/* [AI UNSTICK 2026-06-26] Per-RACER collision-escape state. Racer slots
 * (0..g_traffic_slot_base) never had the jam-escape that traffic and cops do,
 * so two wedged racers — or a racer vs the player — pushed at full throttle
 * forever until an external force broke them apart. These mirror the traffic
 * escape exactly (no-progress detection -> short steer-away burst) and are
 * fully deterministic (span-accum + tick counters + slot parity, no rand) so
 * MP lockstep is preserved. */
static int16_t  s_racer_escape_ticks[TD5_MAX_TOTAL_ACTORS];    /* remaining brake-yield burst ticks */
static int8_t   s_racer_escape_side[TD5_MAX_TOTAL_ACTORS];     /* committed steer-around side (-1/+1) */
static int16_t  s_racer_escape_cooldown[TD5_MAX_TOTAL_ACTORS]; /* post-burst re-arm suppression */
static uint8_t  s_racer_has_moved[TD5_MAX_TOTAL_ACTORS];       /* gate: don't act at the start line */
static uint8_t  s_racer_stall_active[TD5_MAX_TOTAL_ACTORS];    /* 1 = sustained low-speed steer-around running */
static int16_t  s_racer_recover_ticks[TD5_MAX_TOTAL_ACTORS];   /* ticks back up to speed (release the steer) */
/* [WEDGE DEADLOCK 2026-10-08] duration + re-arm bookkeeping for the sustained
 * steer-around, so it can no longer run for the whole race. See the
 * racer_collision_escape header note. */
static int16_t  s_racer_stall_ticks[TD5_MAX_TOTAL_ACTORS];     /* ticks the current steer-around has run */
static int16_t  s_racer_stall_block[TD5_MAX_TOTAL_ACTORS];     /* ticks the steer-around may NOT re-arm */
/* V2V grind detection: physics sets the flag each tick this racer touches a car;
 * the leaky load climbs while grinding and decays when clear (catches an
 * intermittent side-by-side rub that a speed/progress test misses). */
static uint8_t  s_racer_contact_flag[TD5_MAX_TOTAL_ACTORS];    /* set by physics, consumed by AI */
static int8_t   s_racer_contact_peer[TD5_MAX_TOTAL_ACTORS];    /* slot most recently collided with */
static int16_t  s_racer_contact_load[TD5_MAX_TOTAL_ACTORS];    /* leaky accumulator of recent contacts */
static int8_t   s_racer_block_peer[TD5_MAX_TOTAL_ACTORS];      /* [round Y YE] car the steer-around armed on, -1 none */
/* [round H HA] rail touches of racer slots, see td5_ai_note_wall_contact */
static uint32_t s_wall_touch_tick[TD5_MAX_RACER_SLOTS];   /* sim tick + 1 of the last touch, 0 never */
static int16_t  s_wall_touch_angle[TD5_MAX_RACER_SLOTS];
static int8_t   s_wall_touch_side[TD5_MAX_RACER_SLOTS];
static uint32_t s_trf_racer_touch_tick[TD5_MAX_TOTAL_ACTORS];  /* [round Z ZB] last sim tick + 1 a racer touched this traffic car, 0 never */
/* [round F FD feature 5] one-lane oncoming side: cars waiting for a racer (per slot) and waits begun this race */
static uint8_t s_div_wait_on[TD5_MAX_TOTAL_ACTORS];
static int     s_div_wait_n;
int td5_ai_traffic_div_wait_count(void) { return s_div_wait_n; }

/* [integ round Z] g_ai_frame_counter stamp of a slot's last off-road relocation. It was a function
 * static that outlived the race (and the counter it compares with now restarts every race), so a
 * stale stamp could escalate a reset to a despawn in the next race. Cleared in td5_traffic_smart_reset,
 * which also re-arms the stuck detector's one-time init (s_trf_sd_init: its spans, tick counts and
 * reset stamps were initialised once per PROCESS). */
static uint32_t s_last_offroad_frame[TD5_MAX_TOTAL_ACTORS];
static int      s_trf_sd_init = 0;
static int      s_trf_wreck_retired_n, s_trf_wreck_last_slot = -1, s_trf_wreck_last_age, s_trf_wreck_last_near;   /* [round Z ZB] per race */
static uint16_t s_trf_wreck_held[TD5_MAX_TOTAL_ACTORS];   /* [round F FD wrecks] ticks held behind a wreck */
static long     s_trf_wreck_creeps;                      /* [round F FD wrecks] DEV: creep episodes this race */
static uint8_t  s_racer_pass_logged[TD5_MAX_TOTAL_ACTORS];     /* [round Y YE] pass-hold logged this manoeuvre */

/* Per-race diagnostic counters — observe which behaviours actually trigger
 * (the rate-limited per-event logs can miss firings). Dumped periodically. */
static struct {
    int react_calls;          /* react_to_peer entered with a real peer       */
    int ease_diff_lane;       /* eased: nearest peer in a different lane       */
    int ease_lane_change;     /* eased: same-lane, changed to a clear lane     */
    int blocked_single_lane;  /* couldn't act: span had <=1 lane (brake stays) */
    int no_clear_lane;        /* same-lane peer but no clear adjacent (brake)   */
    int slow_lane_change;     /* choose_lane stepped off a slow/off-road lane  */
    int wall_nudges;          /* edge-lane targets nudged toward lane centre   */
} s_smart_stat;

static void wr_reset(void);   /* [round H HA] racer wall release, defined below */
/* Reset all smart-traffic per-actor state. Called once per race from
 * td5_ai_init_race_actor_runtime(). */
void td5_traffic_smart_reset(void) {
    for (int i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) {
        s_traffic_lane_bias[i] = 0;
        s_traffic_stuck_frames[i] = 0;
        s_traffic_stall_frames[i] = 0;
        s_traffic_escape_ticks[i] = 0;
        s_traffic_escape_side[i]  = 0;
        s_traffic_prog_accum[i]   = 0;
        s_traffic_prog_window[i]  = 0;
        s_traffic_lowprog[i]      = 0;
        s_traffic_lowprog_latch[i] = 0;
        s_traffic_escape_cooldown[i] = 0;
        s_traffic_escape_lane[i]  = 0;
        s_traffic_escape_lane_ttl[i] = 0;
        /* [AI UNSTICK] racer collision-escape state (per race). */
        s_racer_escape_ticks[i]    = 0;
        s_racer_escape_side[i]     = 0;
        s_racer_escape_cooldown[i] = 0;
        s_racer_has_moved[i]       = 0;
        s_racer_stall_active[i]    = 0;
        s_racer_recover_ticks[i]   = 0;
        s_racer_stall_ticks[i]     = 0;
        s_racer_stall_block[i]     = 0;
        s_racer_contact_flag[i]    = 0;
        s_racer_contact_peer[i]    = -1;
        s_racer_block_peer[i]      = -1;   /* [round Y YE item 1] */
        s_racer_pass_logged[i]     = 0;
        s_racer_contact_load[i]    = 0;
        s_trf_racer_touch_tick[i]  = 0;     /* [round Z ZB item 2] */
        s_div_wait_on[i] = 0;               /* [round F FD feature 5] */
        if (i < TD5_MAX_RACER_SLOTS) { s_wall_touch_tick[i] = 0; s_wall_touch_angle[i] = 0; s_wall_touch_side[i] = 0; }   /* [round H HA] */
        s_div_wait_n = 0;
    }
    wr_reset();   /* [round H HA] */
    memset(s_last_offroad_frame, 0, sizeof(s_last_offroad_frame));   /* [integ round Z] */
    s_trf_sd_init = 0;
    s_trf_wreck_retired_n = 0; s_trf_wreck_last_slot = -1; s_trf_wreck_last_age = 0; s_trf_wreck_last_near = 0;
    s_trf_wreck_creeps = 0; memset(s_trf_wreck_held, 0, sizeof(s_trf_wreck_held));   /* [round F FD wrecks] */
    memset(&s_smart_stat, 0, sizeof(s_smart_stat));
}

/* AntiFreeze (source-port enhancement): the faithful traffic recovery-brake only
 * clears via RecycleTrafficActorFromQueue, which requires the player to advance
 * (~41 spans) — so a heading-misaligned traffic car freezes PERMANENTLY when the
 * player is parked/slow. This un-sticks a car that has been recovery-frozen for
 * `traffic_antifreeze_frames` consecutive ticks: clear the recovery flag and
 * re-align its heading to the road geometry (so Stage-2 below does not just
 * re-arm it), reset its velocity, and re-seed track progress. Independent of the
 * "smart" gate; default ON. Skips the active special-encounter cop (slot 9). */
static void traffic_smart_antifreeze(int slot, char *actor, int32_t *rs) {
    if (!g_td5.ini.traffic_antifreeze)
        return;
    if (slot < g_traffic_slot_base || slot >= TD5_MAX_TOTAL_ACTORS)
        return;
    if (slot == 9 && g_encounter_tracked_handle != -1) {
        s_traffic_stuck_frames[slot] = 0;
        return;
    }
    if (g_traffic_recovery_stage[slot] == 0) {
        s_traffic_stuck_frames[slot] = 0;   /* not frozen — reset the counter */
        return;
    }
    if (++s_traffic_stuck_frames[slot] < g_td5.ini.traffic_antifreeze_frames)
        return;                              /* not stuck long enough yet */

    /* Stuck too long — un-stick in place. */
    s_traffic_stuck_frames[slot] = 0;
    g_traffic_recovery_stage[slot] = 0;
    /* Re-align heading to the road at the current span (same helper the faithful
     * recycle uses), then flip 180 deg for reverse-polarity (oncoming) traffic,
     * matching the spawn/recycle convention. This keeps Stage-2's heading delta
     * small so it does not immediately re-arm the recovery brake. */
    td5_track_compute_heading_traffic((TD5_Actor *)actor);
    if ((rs[RS_ROUTE_DIRECTION_POLARITY] & 1) != 0)
        ACTOR_I32(actor, ACTOR_YAW_ACCUM) += 0x80000;
    td5_physics_reset_actor_state((TD5_Actor *)actor);
    td5_ai_seed_actor_track_progress_offset(slot);
    td5_track_normalize_actor_wrap((TD5_Actor *)actor);
    if ((g_ai_frame_counter % 30u) == 0u)
        TD5_LOG_I(LOG_TAG,
                  "traffic_antifreeze: slot=%d unstuck at span=%d (cleared recovery + realigned)",
                  slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW));
}

/* [FIX 2026-07-07] Universal stuck backstop. AntiFreeze only clears the
 * recovery-latch (recovery_stage!=0) and collision-escape only the jam-speed
 * case; the diag showed the DOMINANT real stall is the low-speed wedge
 * (recovery_stage==0, ~zero speed) at specific track spots — neither net fired
 * once in an 80s run. This resets ANY traffic car that has made no span progress
 * for the caller's window (clear recovery, realign heading, reset velocity,
 * reseed progress) so it rejoins the flow. The caller gates on stuck-duration and
 * excludes an actively-chasing cop. TD5RE_TRAFFIC_UNSTICK=0 disables. */
static int traffic_unstick_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_on("TD5RE_TRAFFIC_UNSTICK"); }
    return s;
}
static void traffic_force_unstick(int slot, char *actor, int32_t *rs) {
    g_traffic_recovery_stage[slot] = 0;
    td5_track_compute_heading_traffic((TD5_Actor *)actor);
    if ((rs[RS_ROUTE_DIRECTION_POLARITY] & 1) != 0)
        ACTOR_I32(actor, ACTOR_YAW_ACCUM) += 0x80000;
    td5_physics_reset_actor_state((TD5_Actor *)actor);
    td5_ai_seed_actor_track_progress_offset(slot);
    td5_track_normalize_actor_wrap((TD5_Actor *)actor);
}

/* [TRAFFIC OFF-ROAD 2026-10-03] PORT-ONLY. Consecutive ticks on which the
 * segment-edge containment found this slot OUTSIDE its span's rail and declined to
 * push it back, because the PORT-ONLY off-segment clamp (TD5RE_TRAFFIC_EDGE_SEGMENT,
 * added 2026-09-29) only pushes when the perpendicular foot lands on the rail
 * segment. That clamp is right for its measured case -- a diagonal lane-add rail
 * whose infinite extension cuts ~40 units into the lane that continues straight --
 * but it has no depth limit, so a car that ends up HUNDREDS of units off the road
 * gets no containment at all and simply stays there. Measured on Newcastle at
 * TRAFFIC VERY HIGH: slot 13 sat 4565 units outside the fork-B corridor's right rail
 * at span 741 for ~27 s, and the existing stuck detector never fired on it. Counting
 * the reports gives the recovery path a signal that does not depend on the car being
 * motionless. See td5_ai_traffic_note_offroad in td5_ai.h. */
#define TRF_OFFROAD_TICKS 45       /* ~1.5 s outside the rail with no containment  */
static uint16_t s_trf_offroad_ticks[TD5_MAX_TOTAL_ACTORS];

void td5_ai_traffic_note_offroad(int slot, int depth)
{
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    if (depth <= 0) { s_trf_offroad_ticks[slot] = 0; return; }
    if (s_trf_offroad_ticks[slot] < 0xFFFFu) s_trf_offroad_ticks[slot]++;
}

/* TD5RE_TRAFFIC_OFFROAD_FIX=0 restores the old behaviour (count but never act). */
static int trf_offroad_fix_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_OFFROAD_FIX");
        TD5_LOG_I(LOG_TAG, "traffic_offroad knob: TD5RE_TRAFFIC_OFFROAD_FIX=%d", s);
    }
    return s;
}

/* [#3 COLLISION-DEADLOCK ESCAPE 2026-06-19] Safety net for traffic cars that pile
 * into each other (or geometry) and cannot free themselves. When a traffic car
 * has been effectively stopped for ~1.5 s — and it is NOT a deliberate stop
 * (broken-down / parked-despawn / cop) — force a brief "steer-away" burst: brake
 * off, throttle on, and a hard steering command to one side, so it peels off
 * whatever it is jammed against. The steer side alternates on each engagement
 * (seeded by slot parity so adjacent jammed cars peel opposite ways), so a car
 * that jams a wall on one try escapes the other way next time. It drives the same
 * control fields normal traffic uses, applied as a POST-override at the end of the
 * per-slot update. Deterministic (speed + tick counters + slot parity, no rand)
 * -> MP-lockstep safe. The existing 45-tick stuck despawn stays as the last-resort
 * backstop. Knob TD5RE_TRAFFIC_ESCAPE (default on). */
static int traffic_escape_enabled(void) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_ESCAPE");
    }
    return s;
}

/* [R3-10] Anti-pileup tuning. JAM = low FORWARD progress (not just low speed):
 * fewer than JAM_MIN_SPANS of span-accum gained over a JAM_WINDOW-tick window
 * counts the window as "no progress"; LOWPROG_TICKS such ticks in a row arm the
 * escape. This catches the grind-bumpers the speed-only test missed. After the
 * burst the car commits to a clear lane for ESCAPE_LANE_TTL ticks and suppresses
 * re-arming for ESCAPE_COOLDOWN ticks so it does not instantly re-jam. */
#define TRAFFIC_JAM_WINDOW       30   /* ~1s progress-sampling window            */
#define TRAFFIC_JAM_MIN_SPANS     1   /* < this many spans/window == stalled     */
#define TRAFFIC_LOWPROG_TICKS    45   /* ~1.5s of no progress -> escape          */
#define TRAFFIC_ESCAPE_BURST     36   /* ~1.2s steer-away burst (was 24)         */
#define TRAFFIC_ESCAPE_COOLDOWN  30   /* ~1s after a burst before re-arming      */
#define TRAFFIC_ESCAPE_LANE_TTL  90   /* ~3s commit to the cleared lane          */

/* [R3-10] Pick the side (-1/+1) with more lateral room for `slot` to escape
 * toward: compare lane occupancy just ahead on each side via the existing
 * lane-clear scan. Falls back to slot-parity-alternation (deterministic) when
 * both sides are equally (un)clear, so adjacent jammed cars peel opposite ways.
 * Pure function of replicated lane/span state -> lockstep-safe. */
static int8_t traffic_escape_pick_side(int slot, char *actor) {
    int span  = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    int lane  = (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX);
    int pol   = (int)(route_state(slot)[RS_ROUTE_DIRECTION_POLARITY] & 1);
    int left_clear  = traffic_lane_is_clear(slot, span, lane - 1, pol);
    int right_clear = traffic_lane_is_clear(slot, span, lane + 1, pol);
    if (left_clear && !right_clear) return (int8_t)-1;
    if (right_clear && !left_clear) return (int8_t)+1;
    /* Tie: alternate off the previous side (seeded by parity). */
    {
        int8_t prev = s_traffic_escape_side[slot];
        if (prev == 0) prev = (slot & 1) ? (int8_t)1 : (int8_t)-1;
        return (int8_t)-prev;
    }
}

void traffic_collision_escape(int slot) {
    if (!traffic_escape_enabled()) return;
    if (slot < g_traffic_slot_base || slot >= TD5_MAX_TOTAL_ACTORS) return;
    if (g_cop_is_cop[slot]) return;                         /* cops run their own driver */

    char *actor = actor_ptr(slot);

    if (g_actor_broken_down[slot] || td5_ai_traffic_dynamic_parked(slot)) {
        s_traffic_stall_frames[slot]    = 0;
        s_traffic_escape_ticks[slot]    = 0;
        s_traffic_lowprog[slot]         = 0;
        s_traffic_lowprog_latch[slot]   = 0;
        s_traffic_escape_cooldown[slot] = 0;
        s_traffic_escape_lane[slot]     = 0;
        s_traffic_escape_lane_ttl[slot] = 0;
        s_traffic_prog_window[slot]     = 0;
        return;                                             /* deliberate stop, not a jam */
    }

    /* Persistent escape-lane commit: count down the TTL. Both lane choosers
     * (td5_ai_smart_traffic_lane and traffic_smart_choose_lane) read
     * s_traffic_escape_lane/_ttl DIRECTLY to bias toward the cleared side while
     * this is live, so the car heads into a different lane instead of re-braking
     * into the same peer. (Not routed through s_traffic_lane_bias — the route
     * plan zeroes that every tick before the chooser runs.) */
    if (s_traffic_escape_lane_ttl[slot] > 0)
        s_traffic_escape_lane_ttl[slot]--;
    if (s_traffic_escape_cooldown[slot] > 0)
        s_traffic_escape_cooldown[slot]--;

    /* Active escape burst: override the route plan's brake with a forward
     * steer-away so the car physically peels off the obstacle. */
    if (s_traffic_escape_ticks[slot] > 0) {
        s_traffic_escape_ticks[slot]--;
        ACTOR_U8(actor,  ACTOR_BRAKE_FLAG)     = 0;
        ACTOR_U8(actor,  ACTOR_THROTTLE_STATE) = 1;
        ACTOR_I32(actor, ACTOR_STEERING_CMD)   =
            (int32_t)s_traffic_escape_side[slot] * 0x12000;  /* near full-lock to one side */
        return;
    }

    /* Jam detection. TWO signals, either one arms the escape:
     *  (1) near-zero SPEED for LOWPROG_TICKS straight (the classic full-stop jam);
     *  (2) low forward PROGRESS — < JAM_MIN_SPANS of span-accum gained over a
     *      JAM_WINDOW-tick window — which catches a car that keeps BUMPING and
     *      grinding forward a hair at a time but never actually advances.
     * Both feed the same s_traffic_lowprog counter. */
    int32_t spd  = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
    int32_t aspd = (spd < 0) ? -spd : spd;

    /* Sliding progress window on the monotonic span accumulator. The result is
     * LATCHED until the next window completes, so a grind-bumper (speed never
     * fully zero) is flagged jammed on EVERY tick of the window, not just on the
     * single tick the window closes — otherwise the per-tick lowprog counter
     * would barely advance and the escape would take ~45s to arm. */
    if (s_traffic_prog_window[slot] == 0)
        s_traffic_prog_accum[slot] = ACTOR_I16(actor, ACTOR_SPAN_ACCUM);
    if (++s_traffic_prog_window[slot] >= TRAFFIC_JAM_WINDOW) {
        int prog = (int)(int16_t)(ACTOR_I16(actor, ACTOR_SPAN_ACCUM) -
                                  s_traffic_prog_accum[slot]);
        if (prog < 0) prog = -prog;                          /* oncoming counts down */
        s_traffic_lowprog_latch[slot] = (prog < TRAFFIC_JAM_MIN_SPANS) ? 1 : 0;
        s_traffic_prog_window[slot] = 0;                     /* restart the window */
    }

    if (aspd < 0x1800 || s_traffic_lowprog_latch[slot]) {
        /* Don't re-arm immediately after a burst (let the steer-away land). */
        if (s_traffic_escape_cooldown[slot] == 0 &&
            ++s_traffic_lowprog[slot] >= TRAFFIC_LOWPROG_TICKS) {
            s_traffic_lowprog[slot]      = 0;
            s_traffic_escape_side[slot]  = traffic_escape_pick_side(slot, actor);
            s_traffic_escape_ticks[slot] = TRAFFIC_ESCAPE_BURST;
            /* Commit to the cleared lane after the burst so the route plan heads
             * there instead of re-braking into the same neighbour. */
            s_traffic_escape_lane[slot]     = s_traffic_escape_side[slot];
            s_traffic_escape_lane_ttl[slot] = TRAFFIC_ESCAPE_LANE_TTL;
            s_traffic_escape_cooldown[slot] = TRAFFIC_ESCAPE_BURST + TRAFFIC_ESCAPE_COOLDOWN;
            if ((g_ai_frame_counter % 30u) == 0u)
                TD5_LOG_I(LOG_TAG,
                    "traffic_escape: slot=%d JAM (spd=%d prog_latch=%d) -> burst side=%d "
                    "lane_commit=%d", slot, aspd, (int)s_traffic_lowprog_latch[slot],
                    s_traffic_escape_side[slot], s_traffic_escape_lane[slot]);
        }
        /* legacy near-stopped counter (diagnostic; the actual stuck-despawn
         * backstop keys off s_traffic_stuck_frames in the AntiFreeze layer). */
        s_traffic_stall_frames[slot]++;
    } else {
        s_traffic_stall_frames[slot] = 0;                     /* moving fine */
        if (s_traffic_lowprog[slot] > 0) s_traffic_lowprog[slot]--;
    }
}

/* [dynamic-traffic] forward decls — defined in the dynamic-traffic module
 * below; used here so the SmartAI lane-changer never moves a car into a lane
 * of the opposite drive direction (lanes carry a direction when Dynamic=1). */
static int trf_dyn_lane_direction(int lane_count, int lane);
static int trf_dyn_lane_change_blocked(int slot, int lane_count, int cand_lane);

/* Scan active actors for one occupying `target_lane` near `self_span` (a car
 * beside or just ahead). Returns 1 if the lane is clear. */
static int traffic_lane_is_clear(int self_slot, int self_span,
                                 int target_lane, int polarity) {
    int n = g_active_actor_count;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    for (int i = 0; i < n; i++) {
        char *a;
        int lane, span, diff;
        if (i == self_slot) continue;
        /* [PER-VIEWPORT TRAFFIC] only consider same-partition cars (+ own player):
         * a partition must not see another partition's twin when picking a clear
         * lane, or the placements desync. */
        if (td5_ai_traffic_pair_blocked(self_slot, i)) continue;
        if (!ai_peer_is_present(i)) continue;   /* [R3-8] skip phantom/absent slots */
        a = actor_ptr(i);
        if (!a) continue;
        lane = (int)ACTOR_U8(a, ACTOR_SUB_LANE_INDEX);
        if (lane != target_lane) continue;
        span = (int)ACTOR_I16(a, ACTOR_SPAN_RAW);
        diff = (polarity == 0) ? (span - self_span) : (self_span - span);
        if (diff >= -2 && diff <= 6) return 0;   /* occupied */
    }
    return 1;
}

/* ===================================================================
 * [AI UNSTICK 2026-06-26] Racer collision-escape
 *
 * Racers have the faithful LATERAL dodge (find_offset_peer -> steering offset)
 * but NO throttle/brake reaction to a blocking car — confirmed in the original
 * @0x00432D60, where AI throttle is field-position rubber-band only, with no
 * other-actor proximity read. So when the lateral dodge can't separate two
 * cars they wedge and grind at full throttle indefinitely until physics shoves
 * them apart. This gives racers the same jam-escape that traffic
 * (traffic_collision_escape) and cops (cop_ram_stuck) already have: detect no
 * forward progress, then a short steer-away burst that physically peels the car
 * off the obstacle (the codebase deliberately avoids AI reverse — see the cop
 * driver note at the ram path — so we steer-away like traffic instead).
 * Port-only, AI-racer-only, default ON (TD5RE_AI_UNSTICK=0 to disable).
 * =================================================================== */
#define RACER_ESCAPE_BURST     14    /* ~0.5s brake-yield burst (fast grind)      */
#define RACER_ESCAPE_COOLDOWN  30    /* ~1s after a brake burst before re-arming  */
#define RACER_STUCK_SPEED   0x1800   /* |speed| below this == slow / blocked       */
#define RACER_RECOVER_SPEED 0x3000   /* |speed| above this (held) == moving again  */
#define RACER_RECOVER_HOLD     8     /* ticks at speed before releasing the steer  */
#define RACER_STALL_STEER   0x12000  /* full-lock steer-around for a LOW-SPEED block
                                      * (safe at low speed; no high-speed yank)    */
#define RACER_ESCAPE_THROTTLE 0x50   /* throttle once a gap opens (not touching)    */
#define RACER_NUDGE_THROTTLE  0x18   /* barely-feathered throttle WHILE touching the
                                      * obstacle, so we redirect around it instead of
                                      * powering in and burying into the other car  */
#define RACER_CONTACT_GAIN     6     /* load added per tick a V2V contact happened */
#define RACER_CONTACT_DECAY    1     /* load shed per clear tick                   */
#define RACER_CONTACT_CAP     60     /* load ceiling (hysteresis)                  */
#define RACER_GRIND_LOAD      30     /* fast same-speed grind -> brake-yield        */
#define RACER_BLOCK_LOAD      12     /* slow + this much contact -> blocked, steer around */

/* [WEDGE DEADLOCK 2026-10-08] PORT-ONLY. The sustained steer-around above had
 * no bounded duration, and in a multi-car wedge NONE of its three release tests
 * can ever fire:
 *   - `aspd > RACER_RECOVER_SPEED` -- the manoeuvre itself holds the car at full
 *     lock on a feathered 0x18 throttle, so it never gets near 0x3000;
 *   - `contact_load == 0`         -- load gains 6 per touching tick and sheds 1
 *     per clear tick, so a car touching on alternate ticks sits pinned at the
 *     cap of 60;
 *   - `side == 0`                 -- always false on a multi-lane road.
 * MEASURED on La Plata (geo slot 61 / level091, 5 AI + traffic, pinned trace
 * seed, 5990 sim ticks): slots 4 and 5 spent 3393 and 3453 ticks -- 57% and 58%
 * of the race -- inside this latch, parked across spans 123..128, each at full
 * lock (steer +/-0x12000) with throttle alternating 0x18/0x50 exactly as this
 * branch writes it. Slot 2 added 1398 ticks at 126..129. The log shows the ring:
 * slot 4 BLOCKED peer=5, slot 5 BLOCKED peer=2, slot 2 BLOCKED peer=4 -- three
 * cars steering INTO each other, each waiting for the others to move.
 *
 * Two changes, both deterministic (tick counters + span-accum + slot index, no
 * rand), so MP lockstep and replays are preserved:
 *   1. a hard duration cap plus a re-arm hold, so one episode can never outlast
 *      ~4 s and cannot immediately re-latch;
 *   2. a MUTUAL-WEDGE tie-break: when the car we are pressed against is itself
 *      steering around, the one BEHIND (lower span-accum; higher slot on a tie,
 *      the same rule the GRIND branch already uses) stops pushing and brake-
 *      yields instead, so the pair separates longitudinally and the car ahead's
 *      steer-around has somewhere to go.
 * TD5RE_AI_UNSTICK_TIMEOUT=0 restores the unbounded pre-2026-10-08 behaviour. */
#define RACER_STALL_MAX_TICKS  120   /* ~4 s cap on one sustained steer-around     */
#define RACER_STALL_REARM_HOLD  90   /* ~3 s before the steer-around may re-arm    */
#define RACER_WEDGE_YIELD      45    /* ~1.5 s brake-back for the wedge's rear car */

/* Default ON; TD5RE_AI_UNSTICK=0 disables (restores the faithful no-escape AI). */
static int racer_unstick_enabled(void) {
    static int v = -1;
    if (v < 0) { v = td5_env_flag_on("TD5RE_AI_UNSTICK"); }
    return v;
}

/* [WEDGE DEADLOCK 2026-10-08] Default ON; TD5RE_AI_UNSTICK_TIMEOUT=0 restores
 * the unbounded steer-around for an A/B. */
static int racer_unstick_timeout_enabled(void) {
    static int v = -1;
    if (v < 0) { v = td5_env_flag_on("TD5RE_AI_UNSTICK_TIMEOUT"); }
    return v;
}

/* [round Y YE item 1] PASS A STOPPED CAR. Measured on Moscow (5 runs, full field, traffic
 * VERY HIGH, both AI models): the longest racer stalls (256..623 ticks) were a racer pressed
 * against a broken-down traffic WRECK in its own lane. The steer-around armed (BLOCKED
 * peer=<wreck> 10x in 20 s for one car) but released as soon as the car had pulled clear
 * ("contact gone" / "back to speed") while still BEHIND the wreck, so the racing line steered
 * it straight back into it. Keep the manoeuvre committed while the obstacle it armed on is
 * stopped (wreck or |speed| < RACER_STUCK_SPEED) and the racer has not passed it yet. The
 * timeout, the no-safe-side exit and the mutual-wedge yield still end it.
 * TD5RE_RACER_PASS_STOPPED=0 restores the old release. TD5RE-only. */
static int racer_pass_stopped_enabled(void) {
    static int v = -1;
    if (v < 0) {
        v = td5_env_flag_on("TD5RE_RACER_PASS_STOPPED");
        TD5_LOG_I(LOG_TAG, "racer_unstick knob: TD5RE_RACER_PASS_STOPPED=%d", v);
    }
    return v;
}
static int racer_pass_hold(int slot, char *actor)
{
    int p = s_racer_block_peer[slot], d, ring, ps;
    char *pa;
    int32_t psp;
    if (!racer_pass_stopped_enabled() || p < 0 || p >= TD5_MAX_TOTAL_ACTORS || p == slot) return 0;
    pa = actor_ptr(p);
    if (!pa) return 0;
    if (p >= g_traffic_slot_base && td5_ai_traffic_dynamic_parked(p)) return 0;   /* gone */
    psp = ACTOR_I32(pa, ACTOR_LONGITUDINAL_SPEED);
    if (psp < 0) psp = -psp;
    if (!g_actor_broken_down[p] && psp >= RACER_STUCK_SPEED) return 0;           /* it moves */
    ps = (int)(int16_t)ACTOR_I16(pa, ACTOR_SPAN_NORMALIZED);
    d  = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED) - ps;
    ring = td5_track_get_ring_length();
    if (g_td5.track_type == TD5_TRACK_CIRCUIT && ring > 0) {
        while (d >  ring / 2) d -= ring;
        while (d < -ring / 2) d += ring;
    }
    if (d > 1 || d < -6) return 0;   /* passed it, or it is no longer the obstacle ahead */
    return 1;
}

/* Pick the side (-1 left / +1 right) with a clear adjacent lane to peel into.
 * Reuses the traffic lane-occupancy scan. When only one side is clear, take it.
 * On a tie (both clear / both blocked) COMMIT to the side already chosen for
 * this episode so the car decisively goes one way around instead of wiggling
 * back and forth; first time, pick a stable side by slot parity. */
static int8_t racer_escape_pick_side(int slot, char *actor) {
    int span_raw = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    int lane     = (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX);
    int lc       = td5_track_get_span_lane_count((int)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED));
    int can_lo, can_hi, lo_clear, hi_clear, center, interior;
    if (lc < 1) lc = 1;
    /* Only consider sides that stay ON the track: -1 steers toward the lower
     * lane index, +1 toward the higher (matches the traffic escape's sign). */
    can_lo = (lane - 1) >= 0;
    can_hi = (lane + 1) <= (lc - 1);
    if (!can_lo && !can_hi) return 0;                 /* single lane -> nowhere safe to go */
    lo_clear = can_lo && traffic_lane_is_clear(slot, span_raw, lane - 1, 0);
    hi_clear = can_hi && traffic_lane_is_clear(slot, span_raw, lane + 1, 0);
    if (lo_clear && !hi_clear) return (int8_t)-1;
    if (hi_clear && !lo_clear) return (int8_t)+1;
    /* Tie (both clear, or both blocked but on-track): steer toward the track
     * INTERIOR (toward the centre lane), never toward an off-track edge. This is
     * what keeps a blocked car from steering itself out of bounds. */
    center   = (lc - 1) / 2;
    interior = (lane > center) ? -1 : +1;
    if (interior < 0 && !can_lo) interior = +1;
    if (interior > 0 && !can_hi) interior = -1;
    return (int8_t)interior;
}

/* [AI UNSTICK] Physics V2V hook — records that `slot` touched `peer` this tick.
 * Cheap (two writes); range-guarded so physics can call it unconditionally. */
void td5_ai_note_v2v_contact(int slot, int peer) {
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    s_racer_contact_flag[slot] = 1;
    s_racer_contact_peer[slot] = (int8_t)peer;
    /* [round Z ZB item 2] a racer touching a TRAFFIC car: the wreck retire waits until the contact is over */
    if (slot >= g_traffic_slot_base && peer >= 0 && peer < g_traffic_slot_base)
        s_trf_racer_touch_tick[slot] = (uint32_t)g_td5.simulation_tick_counter + 1u;
}

/* [round H HA] RAIL TOUCHES. td5_physics_wall_response calls this for every rail contact of a racer slot: the
 * sim tick, the wall's tangent angle and its side (1 left / 2 right). Pure sim state, reset per race. */
void td5_ai_note_wall_contact(int slot, int wall_angle, int side) {
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    s_wall_touch_tick[slot]  = (uint32_t)g_td5.simulation_tick_counter + 1u;
    s_wall_touch_angle[slot] = (int16_t)(wall_angle & 0xFFF);
    s_wall_touch_side[slot]  = (int8_t)side;
}
/* Ticks since racer `slot` last touched a rail (0 = this tick), -1 = never this race. */
int td5_ai_wall_touch_age(int slot, int *angle, int *side) {
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS || s_wall_touch_tick[slot] == 0) return -1;
    if (angle) *angle = (int)s_wall_touch_angle[slot];
    if (side)  *side  = (int)s_wall_touch_side[slot];
    return (int)((uint32_t)g_td5.simulation_tick_counter + 1u - s_wall_touch_tick[slot]);
}

/* Per-tick racer unstick. Runs AFTER td5_ai_update_track_behavior so it can
 * override the throttle/steer the normal racing-line driver just set. Split by
 * SPEED: SLOW + touching a car -> sustained steer-around until moving again
 * (handles being blocked behind a stopped/slow car, or a dead wedge); FAST +
 * grinding a same-speed car -> the car behind brakes briefly to drop back. */
void racer_collision_escape(int slot) {
    char   *actor;
    int32_t spd, aspd;
    int     contacted, peer;

    if (!racer_unstick_enabled()) return;
    if (slot < 0 || slot >= g_traffic_slot_base) return;   /* AI RACER slots only */
    if (td5_ai_actor_is_cop(slot)) return;                 /* cops run their own driver */
    if (g_actor_broken_down[slot]) return;

    actor = actor_ptr(slot);
    if (!actor) return;

    /* Consume this tick's contact flag (set by physics last tick) into a leaky
     * load accumulator: climbs while repeatedly colliding, bleeds off when clear. */
    contacted = s_racer_contact_flag[slot];
    peer      = s_racer_contact_peer[slot];
    s_racer_contact_flag[slot] = 0;
    if (contacted) {
        s_racer_contact_load[slot] += RACER_CONTACT_GAIN;
        if (s_racer_contact_load[slot] > RACER_CONTACT_CAP)
            s_racer_contact_load[slot] = RACER_CONTACT_CAP;
    } else if (s_racer_contact_load[slot] > 0) {
        s_racer_contact_load[slot] -= RACER_CONTACT_DECAY;
        if (s_racer_contact_load[slot] < 0) s_racer_contact_load[slot] = 0;
    }

    spd  = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
    aspd = (spd < 0) ? -spd : spd;
    if (aspd > RACER_STUCK_SPEED) s_racer_has_moved[slot] = 1;

    if (s_racer_escape_cooldown[slot] > 0) s_racer_escape_cooldown[slot]--;
    if (s_racer_stall_block[slot] > 0)     s_racer_stall_block[slot]--;

    /* ---- 1. SUSTAINED low-speed steer-around (blocked behind a car / wedge). ----
     * Blocked = has moved this race, is now slow, and is touching a car. At low
     * speed a firm steer is safe (no high-speed yank), and SUSTAINING it (rather
     * than a burst+cooldown that lets the car drift back into the obstacle) is
     * what actually gets it past a stopped/slow car instead of sitting there.
     * Bounded since 2026-10-08 — see the WEDGE DEADLOCK note above. */
    if (s_racer_has_moved[slot] && aspd < RACER_STUCK_SPEED &&
        s_racer_contact_load[slot] >= RACER_BLOCK_LOAD) {
        if (!s_racer_stall_active[slot] && s_racer_stall_block[slot] == 0) {
            int8_t side = racer_escape_pick_side(slot, actor);
            if (side != 0) {              /* only escape if there's a safe on-track way around */
                s_racer_stall_active[slot] = 1;
                s_racer_escape_side[slot]  = side;
                s_racer_stall_ticks[slot]  = 0;
                s_racer_block_peer[slot]   = (int8_t)peer;
                s_racer_pass_logged[slot]  = 0;
                TD5_LOG_I(LOG_TAG,
                    "racer_unstick: slot=%d BLOCKED peer=%d spd=%d -> steer-around side=%d",
                    slot, peer, (int)aspd, (int)side);
            }
        }
        s_racer_recover_ticks[slot] = 0;
    }
    if (s_racer_stall_active[slot]) {
        /* Re-pick the side EVERY tick so it tracks the (edge-aware, interior-
         * biased) safe direction as the car moves — never letting a committed
         * side walk it off the track. side==0 means we've reached an edge / run
         * out of safe room, so abandon the maneuver. */
        int8_t side = racer_escape_pick_side(slot, actor);
        const char *why = NULL;
        int yield = 0;
        if (side != 0) s_racer_escape_side[slot] = side;
        /* Release when back up to speed for a few ticks (got around), OR as soon
         * as we're no longer touching anything (pulled clear) — the latter stops
         * the car steering in a circle out in open space. */
        if (aspd > RACER_RECOVER_SPEED) s_racer_recover_ticks[slot]++;
        else                            s_racer_recover_ticks[slot] = 0;

        if (racer_unstick_timeout_enabled()) {
            s_racer_stall_ticks[slot]++;
            /* MUTUAL WEDGE: the car we are pressed against is steering around
             * too, so both are pushing and neither can move. The one BEHIND
             * stops pushing (brake-yield) to open the gap. Deterministic: the
             * same span-accum / slot-index rule the GRIND branch below uses. */
            if (contacted && peer >= 0 && peer < TD5_MAX_TOTAL_ACTORS &&
                peer != slot && s_racer_stall_active[peer]) {
                char *pa = actor_ptr(peer);
                int my_acc   = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_ACCUM);
                int peer_acc = pa ? (int)(int16_t)ACTOR_I16(pa, ACTOR_SPAN_ACCUM) : my_acc;
                int gap      = my_acc - peer_acc;
                if ((gap < -1) || (gap <= 1 && gap >= -1 && slot > peer)) {
                    yield = 1;
                    why   = "mutual-wedge yield";
                }
            }
            if (!yield && s_racer_stall_ticks[slot] >= RACER_STALL_MAX_TICKS)
                why = "timeout";
        }

        {
            /* [round Y YE item 1] not past the stopped car yet: stay committed */
            int hold = (why == NULL && side != 0 && !yield) && racer_pass_hold(slot, actor);
            if (hold && !s_racer_pass_logged[slot] &&
                (s_racer_recover_ticks[slot] >= RACER_RECOVER_HOLD || s_racer_contact_load[slot] == 0)) {
                s_racer_pass_logged[slot] = 1;
                TD5_LOG_I(LOG_TAG, "racer_unstick: slot=%d keeps the steer-around until past stopped car %d",
                          slot, (int)s_racer_block_peer[slot]);
            }
            if (hold) {
                if (s_racer_recover_ticks[slot] >= RACER_RECOVER_HOLD) s_racer_recover_ticks[slot] = 0;
                if (s_racer_contact_load[slot] == 0) s_racer_contact_load[slot] = 1;
            }
        }
        if (why != NULL || side == 0 ||
            s_racer_recover_ticks[slot] >= RACER_RECOVER_HOLD ||
            s_racer_contact_load[slot] == 0) {
            /* [round Y YE item 1] name every release, not only the bounded ones */
            TD5_LOG_I(LOG_TAG,
                "racer_unstick: slot=%d steer-around RELEASED after %d ticks "
                "(%s, peer=%d spd=%d load=%d)",
                slot, (int)s_racer_stall_ticks[slot],
                why ? why : side == 0 ? "no safe side" :
                s_racer_recover_ticks[slot] >= RACER_RECOVER_HOLD ? "back to speed" : "contact gone",
                peer, (int)aspd, (int)s_racer_contact_load[slot]);
            s_racer_stall_active[slot]  = 0;
            s_racer_recover_ticks[slot] = 0;
            s_racer_escape_side[slot]   = 0;
            s_racer_stall_ticks[slot]   = 0;
            s_racer_block_peer[slot]    = -1;
            if (why) {
                /* Both exits are "this manoeuvre is not working": hold off
                 * re-arming so the normal racing driver gets a clear run at
                 * the problem instead of the latch re-engaging next tick. */
                s_racer_stall_block[slot] = RACER_STALL_REARM_HOLD;
                s_racer_contact_load[slot] = 0;
            }
            if (yield) {
                /* Stop pushing: reuse the existing brake-yield burst so the
                 * pair separates longitudinally. */
                s_racer_escape_ticks[slot]    = RACER_WEDGE_YIELD;
                s_racer_escape_cooldown[slot] = RACER_WEDGE_YIELD + RACER_ESCAPE_COOLDOWN;
            }
        } else {
            /* Steer toward the open side. While still TOUCHING the obstacle,
             * barely feather the throttle so we redirect AROUND it instead of
             * powering INTO it — driving hard into a stopped car built up deep
             * penetration that snapped the other car away ("teleport"). Once a
             * gap opens (not touching this tick) give it a bit more to slot in. */
            ACTOR_I32(actor, ACTOR_STEERING_CMD)    =
                (int32_t)s_racer_escape_side[slot] * RACER_STALL_STEER;
            ACTOR_U8(actor,  ACTOR_BRAKE_FLAG)      = 0;
            ACTOR_U8(actor,  ACTOR_THROTTLE_STATE)  = 1;
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) =
                (int16_t)(contacted ? RACER_NUDGE_THROTTLE : RACER_ESCAPE_THROTTLE);
            return;
        }
    }

    /* ---- 2. FAST same-speed grind: the car behind brakes briefly to drop back. ----
     * Longitudinal only (no steering at racing speed -> no weird turns). */
    if (s_racer_escape_ticks[slot] > 0) {
        s_racer_escape_ticks[slot]--;
        ACTOR_U8(actor,  ACTOR_BRAKE_FLAG)      = 1;
        ACTOR_U8(actor,  ACTOR_THROTTLE_STATE)  = 1;
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00;   /* brake — drop back */
        return;
    }
    if (s_racer_escape_cooldown[slot] > 0) return;   /* settle before re-arming */

    /* Arm a brake-yield only for a fast, sustained grind against a car keeping
     * pace, and only for the car that's behind (lower span-accum; higher slot on
     * a tie). A slower/stopped peer is handled by section 1 (steer-around), never
     * by braking — so a car never sits and waits behind a stopped car. */
    if (aspd >= RACER_STUCK_SPEED &&
        s_racer_contact_load[slot] >= RACER_GRIND_LOAD &&
        peer >= 0 && peer < TD5_MAX_TOTAL_ACTORS) {
        char *pa = actor_ptr(peer);
        int32_t peer_spd = pa ? ACTOR_I32(pa, ACTOR_LONGITUDINAL_SPEED) : 0;
        int my_acc   = (int)(int16_t)ACTOR_I16(actor, ACTOR_SPAN_ACCUM);
        int peer_acc = pa ? (int)(int16_t)ACTOR_I16(pa, ACTOR_SPAN_ACCUM) : my_acc;
        int gap      = my_acc - peer_acc;
        int behind   = (gap < -1) ? 1 : (gap > 1) ? 0 : (slot > peer);
        if (peer_spd < 0) peer_spd = -peer_spd;
        if (peer_spd >= (aspd >> 1) && behind) {
            s_racer_escape_ticks[slot]    = RACER_ESCAPE_BURST;
            s_racer_escape_cooldown[slot] = RACER_ESCAPE_BURST + RACER_ESCAPE_COOLDOWN;
            TD5_LOG_I(LOG_TAG,
                "racer_unstick: slot=%d GRIND peer=%d load=%d spd=%d -> brake-yield",
                slot, peer, (int)s_racer_contact_load[slot], (int)aspd);
        }
        s_racer_contact_load[slot] = 0;
    }
}

/* ===================================================================
 * [round H HA step 1] RACER WALL RELEASE (PORT-ONLY, AI racers)
 *
 * MEASURED (g1-branch-* / za-td6-branch-* rows, 3 seeds, stall dossier TD5RE_HA_DOSSIER): most racer stalls on the
 * TD6 tracks end with the car held on a rail, and nothing in the AI knows the rail is there.
 *   - London main 453-455 (slot 3, seed 0): hit the right rail at 101 u/t, then 230 ticks at 4..12 u/t rubbing it
 *     with steering 0. Its aim was 5 deg left of its nose, inside the TD6 steering law's +-0x40 (5.6 deg) dead band
 *     ("aligned: self-centre"), so the wheel stayed straight while the wall response took 1.5 u/t per touching
 *     wheel per tick off the car [CONFIRMED @ 0x00406B0B: tangential damping (v/64 + 0x800 + 2*vn) * 0x180 >> 11].
 *   - London corridor 2137-2147 (slot 2, seed 22): 900 ticks at 10..30 u/t along the divider, nose 11 deg into it.
 *   - Cape Hatteras reverse 690-692: nose-in at 79 deg on the diagonal rail of a lane drop, full lock toward the
 *     aim, yaw creeping 1.5 units per tick (590 ticks to come round).
 * The original has no wall look-ahead and no wall recovery for racers (the recovery script @ 0x00434FE0 arms on
 * heading misalignment only). This is the racer's missing reaction, keyed on the RAIL TOUCH itself
 * (td5_ai_note_wall_contact) and the car's own speed, never on span progress:
 *   ARM     |speed| < 24 u/t and a rail touch in the last 3 ticks, for TD5RE_AI_WALL_RELEASE_ARM (15) ticks.
 *   PEEL    full throttle, steering holds a heading TD5RE_AI_WALL_RELEASE_ANGLE (0x60 = 8.4 deg) AWAY from the
 *           wall line (the touched rail's tangent, taken in the direction of the road ahead). Ends FREED once the
 *           car is past 48 u/t with no rail touch for 10 ticks.
 *   REVERSE when the nose is more than 0x180 (34 deg) off that heading (nose-in), or a peel made no speed in 30
 *           ticks: back out with the lock that swings the nose to it (td5_ai_command_reverse_out), at most 40
 *           ticks, then PEEL. A car touching it from behind ends the reverse at once.
 * Two attempts, then 120 ticks off. Pure sim state (tick counts, pose, the touch note): tick-exact, lockstep-safe.
 * Skipped while a recovery script, the car-on-car steer-around, a flip recovery or a jump is running.
 * TD5RE_AI_WALL_RELEASE=0 = off (master).
 * =================================================================== */
enum { WR_IDLE = 0, WR_PEEL = 1, WR_REVERSE = 2 };
#define WR_SLOW_SPEED   RACER_STUCK_SPEED   /* 24 u/t                                        */
#define WR_FREE_SPEED   RACER_RECOVER_SPEED /* 48 u/t                                        */
#define WR_NOSE_IN      0x180               /* heading error past which a forward peel cannot work */
#define WR_PEEL_MAX     90                  /* ticks of one peel                              */
#define WR_PEEL_DEAD    30                  /* a peel still under 8 u/t after this: reverse   */
#define WR_REV_MAX      40
#define WR_TRIES        2
#define WR_REST         120
static int      s_wr_on = -1, s_wr_arm = 15, s_wr_angle = 0x60;
static uint8_t  s_wr_phase[TD5_MAX_RACER_SLOTS], s_wr_tries[TD5_MAX_RACER_SLOTS];
static int16_t  s_wr_cnt[TD5_MAX_RACER_SLOTS], s_wr_t[TD5_MAX_RACER_SLOTS], s_wr_rest[TD5_MAX_RACER_SLOTS];
static int16_t  s_wr_total[TD5_MAX_RACER_SLOTS], s_wr_span[TD5_MAX_RACER_SLOTS];
static int      s_wr_n_engage, s_wr_n_freed, s_wr_n_gaveup, s_wr_n_reverse, s_wr_ticks;
static void wr_reset(void)
{
    int i;
    for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        s_wr_phase[i] = WR_IDLE; s_wr_tries[i] = 0; s_wr_cnt[i] = 0; s_wr_t[i] = 0; s_wr_rest[i] = 0;
        s_wr_total[i] = 0; s_wr_span[i] = -1;
    }
    s_wr_n_engage = s_wr_n_freed = s_wr_n_gaveup = s_wr_n_reverse = s_wr_ticks = 0;
}
void td5_ai_wall_release_stats(int *engaged, int *freed, int *gave_up, int *reverses, int *ticks)
{
    if (engaged) *engaged = s_wr_n_engage;
    if (freed) *freed = s_wr_n_freed;
    if (gave_up) *gave_up = s_wr_n_gaveup;
    if (reverses) *reverses = s_wr_n_reverse;
    if (ticks) *ticks = s_wr_ticks;
}
int td5_ai_wall_release_active(int slot)
{
    return (slot >= 0 && slot < TD5_MAX_RACER_SLOTS) ? (int)s_wr_phase[slot] : 0;
}
static int wr_ang12(int a) { a &= 0xFFF; if (a > 0x800) a -= 0x1000; return a; }
/* The heading (ai_angle_from_vector convention, the yaw accumulator's) the car should hold to leave the rail it last
 * touched: the rail's tangent in the direction of the road ahead, turned s_wr_angle away from the rail. */
static int wr_release_heading(char *actor, int wall_angle, int side)
{
    const int raw = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
    const int n = td5_track_get_span_count(), ring = td5_track_get_ring_length();
    const uint8_t *strips = (const uint8_t *)g_strip_span_base;
    int tang = (0x400 - wall_angle) & 0xFFF;          /* tangent (cos, sin) -> heading 0 = +Z, 0x400 = +X */
    int fwd = -1, k, q = raw, cx0, cy0, cz0, cx, cy, cz;
    /* the road ahead: this span's centre to the centre 3 spans on (stopping at a corridor's last span / the ring end) */
    for (k = 0; k < 3; k++) {
        int nx = q + 1;
        if (strips && q >= 0 && q < n && strips[(size_t)q * 0x18] == 10) break;      /* corridor end: next is another road */
        if (ring > 0 && q < ring && nx >= ring) nx = (g_td5.track_type == TD5_TRACK_CIRCUIT) ? 0 : q;
        if (nx < 0 || nx >= n || nx == q) break;
        q = nx;
    }
    if (q != raw && td5_track_get_span_center_world(raw, &cx0, &cy0, &cz0) &&
        td5_track_get_span_center_world(q, &cx, &cy, &cz) && (cx != cx0 || cz != cz0))
        fwd = ai_angle_from_vector(cx - cx0, cz - cz0) & 0xFFF;
    if (fwd < 0) fwd = (td5_track_get_primary_route_heading(raw) + 0x400) & 0xFFF;
    if (wr_ang12(tang - fwd) > 0x400 || wr_ang12(tang - fwd) < -0x400) tang = (tang + 0x800) & 0xFFF;
    /* + yaw = left: away from a LEFT rail (side 1) is a smaller yaw, away from a RIGHT rail a larger one */
    return (tang + (side == 1 ? -s_wr_angle : s_wr_angle)) & 0xFFF;
}
static void wr_end(int slot, char *actor, const char *how)
{
    TD5_LOG_I(LOG_TAG, "wall_release: slot=%d %s after %d ticks (raw %d -> %d, spd %d, tries %d)", slot, how,
              (int)s_wr_total[slot], (int)s_wr_span[slot], (int)ACTOR_I16(actor, ACTOR_SPAN_RAW),
              (int)(ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED) >> 8), (int)s_wr_tries[slot]);
    s_wr_phase[slot] = WR_IDLE; s_wr_cnt[slot] = 0; s_wr_t[slot] = 0; s_wr_total[slot] = 0; s_wr_tries[slot] = 0;
}
void racer_wall_release(int slot)
{
    char *actor;
    int32_t *rs;
    int32_t spd, aspd;
    int age, wang = 0, wside = 0, want, err, yaw;
    if (s_wr_on < 0) {
        s_wr_on    = td5_env_int("TD5RE_AI_WALL_RELEASE", 1, 0, 1);
        s_wr_arm   = td5_env_int("TD5RE_AI_WALL_RELEASE_ARM", 15, 3, 600);
        s_wr_angle = td5_env_int("TD5RE_AI_WALL_RELEASE_ANGLE", 0x60, 0, 0x200);
        TD5_LOG_I(LOG_TAG, "wall_release: %s (TD5RE_AI_WALL_RELEASE=%d, arm %d ticks, peel angle %d)",
                  s_wr_on ? "ON" : "off", s_wr_on, s_wr_arm, s_wr_angle);
    }
    if (!s_wr_on) return;
    if (slot < 0 || slot >= g_traffic_slot_base || slot >= TD5_MAX_RACER_SLOTS) return;
    actor = actor_ptr(slot);
    rs = route_state(slot);
    if (!actor || !rs) return;
    if (td5_ai_actor_is_cop(slot) || g_actor_broken_down[slot] || td5_game_is_countdown_active() ||
        rs[RS_SCRIPT_BASE_PTR] != 0 || s_racer_stall_active[slot] || s_racer_escape_ticks[slot] > 0 ||
        ACTOR_U8(actor, ACTOR_VEHICLE_MODE) != 0) {
        if (s_wr_phase[slot] != WR_IDLE) wr_end(slot, actor, "DROPPED (another recovery took over)");
        s_wr_cnt[slot] = 0;
        return;
    }
    spd  = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
    aspd = spd < 0 ? -spd : spd;
    age  = td5_ai_wall_touch_age(slot, &wang, &wside);
    yaw  = (ACTOR_I32(actor, ACTOR_YAW_ACCUM) >> 8) & 0xFFF;
    if (s_wr_rest[slot] > 0) s_wr_rest[slot]--;

    if (s_wr_phase[slot] == WR_IDLE) {
        /* not while this car is touching another one: the car-on-car logic (and the car ahead moving off) comes first,
         * and a peel at full throttle would drive into it */
        static int s_wr_car = -1;
        if (s_wr_car < 0) s_wr_car = td5_env_int("TD5RE_AI_WALL_RELEASE_CAR", 1, 0, 1);
        if (age >= 0 && age <= 3 && aspd < WR_SLOW_SPEED && s_racer_has_moved[slot] &&
            (!s_wr_car || s_racer_contact_load[slot] == 0)) {
            if (s_wr_cnt[slot] < 30000) s_wr_cnt[slot]++;
        } else if (s_wr_cnt[slot] > 0) {
            s_wr_cnt[slot] = (int16_t)(s_wr_cnt[slot] > 2 ? s_wr_cnt[slot] - 2 : 0);
        }
        if (s_wr_cnt[slot] < s_wr_arm || s_wr_rest[slot] > 0) return;
        want = wr_release_heading(actor, wang, wside);
        err  = wr_ang12(want - yaw);
        s_wr_phase[slot] = (err > WR_NOSE_IN || err < -WR_NOSE_IN) ? WR_REVERSE : WR_PEEL;
        s_wr_t[slot] = 0; s_wr_total[slot] = 0; s_wr_tries[slot] = 1; s_wr_span[slot] = ACTOR_I16(actor, ACTOR_SPAN_RAW);
        s_wr_n_engage++;
        if (s_wr_phase[slot] == WR_REVERSE) s_wr_n_reverse++;
        TD5_LOG_I(LOG_TAG, "wall_release: slot=%d ENGAGE %s rail, raw %d, spd %d, nose %d off the release heading -> %s",
                  slot, wside == 1 ? "LEFT" : "RIGHT", (int)s_wr_span[slot], (int)(spd >> 8), err,
                  s_wr_phase[slot] == WR_REVERSE ? "REVERSE" : "PEEL");
    }

    want = wr_release_heading(actor, wang, wside);
    err  = wr_ang12(want - yaw);
    s_wr_t[slot]++; s_wr_total[slot]++; s_wr_ticks++;

    if (s_wr_phase[slot] == WR_REVERSE) {
        const int hit_car = s_racer_contact_flag[slot];   /* consumed by racer_collision_escape the same tick: read first */
        if (s_wr_t[slot] >= WR_REV_MAX || hit_car || (s_wr_t[slot] >= 8 && err < 0x80 && err > -0x80)) {
            s_wr_phase[slot] = WR_PEEL; s_wr_t[slot] = 0;
        } else {
            td5_ai_command_reverse_out((TD5_Actor *)actor, err);
            return;
        }
    }
    /* PEEL */
    if (aspd >= WR_FREE_SPEED && spd > 0 && (age < 0 || age >= 10)) { s_wr_n_freed++; wr_end(slot, actor, "FREED"); return; }
    if (s_wr_t[slot] >= WR_PEEL_MAX || (s_wr_t[slot] >= WR_PEEL_DEAD && aspd < 0x800 && age >= 0 && age <= 3)) {
        if (s_wr_tries[slot] < WR_TRIES) {
            s_wr_tries[slot]++; s_wr_phase[slot] = WR_REVERSE; s_wr_t[slot] = 0; s_wr_n_reverse++;
            td5_ai_command_reverse_out((TD5_Actor *)actor, err);
            return;
        }
        s_wr_n_gaveup++; s_wr_rest[slot] = WR_REST;
        wr_end(slot, actor, "GAVE UP");
        return;
    }
    {
        int32_t sc = err * 0x100;                       /* 0x180 (34 deg) off = full lock */
        if (sc >  0x18000) sc =  0x18000;
        if (sc < -0x18000) sc = -0x18000;
        ACTOR_I32(actor, ACTOR_STEERING_CMD)    = sc;
        ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0x100;
        ACTOR_U8(actor,  ACTOR_BRAKE_FLAG)      = 0;
        ACTOR_U8(actor,  ACTOR_THROTTLE_STATE)  = 0;
    }
}

/* (4) Lookahead: when a peer sits in our lane just ahead, pick a clear adjacent
 * lane to move into (preferring the interior side and never a slow lane), set
 * the 1-tick-latency lane bias consumed by traffic_smart_choose_lane next tick,
 * and return 1 to tell the caller to EASE the hard brake. Returns 0 (and clears
 * the bias) when disabled, single-lane, no same-lane peer, or no clear lane —
 * in which case the faithful TTC brake stands. */
static int traffic_smart_react_to_peer(int slot, int self_span, int self_sub_lane,
                                        int lane_count, int peer_slot, int polarity) {
    char *peer;
    int peer_lane, dir_first, dirs[2], k;
    if (!g_td5.ini.traffic_smart || !g_td5.ini.traffic_lookahead ||
        peer_slot < 0 || peer_slot >= TD5_MAX_TOTAL_ACTORS || peer_slot == slot) {
        s_traffic_lane_bias[slot] = 0;
        return 0;
    }
    peer = actor_ptr(peer_slot);
    if (!peer) { s_traffic_lane_bias[slot] = 0; return 0; }
    s_smart_stat.react_calls++;
    if (lane_count <= 1) {
        /* Single-lane span: nowhere to go around — the faithful brake is the
         * correct response. */
        s_smart_stat.blocked_single_lane++;
        s_traffic_lane_bias[slot] = 0;
        return 0;
    }
    peer_lane = (int)ACTOR_U8(peer, ACTOR_SUB_LANE_INDEX);
    if (peer_lane != self_sub_lane) {
        s_smart_stat.ease_diff_lane++;
        /* The nearest peer is in a DIFFERENT lane on a multi-lane span — not an
         * actual collision course. The faithful TTC brakes purely on span
         * distance (lane-agnostic) and would needlessly stop us behind a car in
         * the next lane. Ease (keep rolling, no lane change) so parallel-lane
         * traffic flows past instead of stacking up. */
        s_traffic_lane_bias[slot] = 0;
        if ((g_ai_frame_counter % 30u) == 0u)
            TD5_LOG_I(LOG_TAG,
                      "traffic_smart_avoid: slot=%d peer=%d in lane %d (self %d) "
                      "-> ease (different lane, no brake)",
                      slot, peer_slot, peer_lane, self_sub_lane);
        return 1;
    }

    dir_first = (self_sub_lane < lane_count / 2) ? +1 : -1;  /* prefer interior */
    dirs[0] = dir_first;
    dirs[1] = -dir_first;
    for (k = 0; k < 2; k++) {
        int cand = self_sub_lane + dirs[k];
        if (cand < 0 || cand >= lane_count) continue;
        if (trf_dyn_lane_change_blocked(slot, lane_count, cand))
            continue;   /* [dynamic-traffic] never swerve into an opposite-direction lane */
        if (g_td5.ini.traffic_avoid_slow_lane &&
            td5_track_surface_is_slow(td5_track_get_span_lane_surface(self_span, cand)))
            continue;
        if (traffic_lane_is_clear(slot, self_span, cand, polarity)) {
            s_traffic_lane_bias[slot] = (int8_t)dirs[k];
            s_smart_stat.ease_lane_change++;
            if ((g_ai_frame_counter % 30u) == 0u)
                TD5_LOG_I(LOG_TAG,
                          "traffic_smart_avoid: slot=%d peer=%d lane %d->%d (ease brake)",
                          slot, peer_slot, self_sub_lane, cand);
            return 1;
        }
    }
    s_smart_stat.no_clear_lane++;
    s_traffic_lane_bias[slot] = 0;
    return 0;
}

/* (2)+(3) Choose the target sub-lane: apply the situational lane bias (set last
 * tick by react_to_peer) then avoid-slow-lane. Returns base_sub_lane unchanged
 * when disabled or single-lane. Result is clamped to [0, lane_count-1]. */
static int traffic_smart_choose_lane(int slot, int target_span,
                                     int lane_count, int base_sub_lane) {
    int lane;
    if (!g_td5.ini.traffic_smart || lane_count <= 1)
        return base_sub_lane;
    lane = base_sub_lane;
    if (lane < 0) lane = 0;
    if (lane >= lane_count) lane = lane_count - 1;

    /* situational lane change (1-tick latency) */
    if (g_td5.ini.traffic_lookahead && s_traffic_lane_bias[slot] != 0) {
        int cand = lane + s_traffic_lane_bias[slot];
        if (cand >= 0 && cand < lane_count &&
            !trf_dyn_lane_change_blocked(slot, lane_count, cand))
            lane = cand;
    }

    /* [R3-10] Anti-pileup lane commit: while a recent jam-escape's lane bias is
     * live, step toward the cleared side so the car leaves the lane it kept
     * re-jamming in. Read directly (not via s_traffic_lane_bias, which the route
     * plan clears every tick). Deterministic (replicated escape state). */
    if (s_traffic_escape_lane_ttl[slot] > 0 && s_traffic_escape_lane[slot] != 0) {
        int cand = lane + (int)s_traffic_escape_lane[slot];
        if (cand >= 0 && cand < lane_count &&
            !trf_dyn_lane_change_blocked(slot, lane_count, cand))
            lane = cand;
    }

    /* avoid a slow / off-road lane: step to the nearest faster lane (that
     * also matches the car's drive direction when Dynamic=1) */
    if (g_td5.ini.traffic_avoid_slow_lane &&
        td5_track_surface_is_slow(td5_track_get_span_lane_surface(target_span, lane))) {
        int toward_centre = (lane < lane_count / 2) ? +1 : -1;
        int picked = lane, d;
        for (d = 1; d < lane_count; d++) {
            int c1 = lane + toward_centre * d;
            int c2 = lane - toward_centre * d;
            if (c1 >= 0 && c1 < lane_count &&
                !trf_dyn_lane_change_blocked(slot, lane_count, c1) &&
                !td5_track_surface_is_slow(td5_track_get_span_lane_surface(target_span, c1))) {
                picked = c1; break;
            }
            if (c2 >= 0 && c2 < lane_count &&
                !trf_dyn_lane_change_blocked(slot, lane_count, c2) &&
                !td5_track_surface_is_slow(td5_track_get_span_lane_surface(target_span, c2))) {
                picked = c2; break;
            }
        }
        if (picked != lane) s_smart_stat.slow_lane_change++;
        lane = picked;
    }

    if (lane != base_sub_lane && (g_ai_frame_counter % 60u) == 0u)
        TD5_LOG_I(LOG_TAG, "traffic_smart_lane: slot=%d base=%d -> %d (lanes=%d span=%d)",
                  slot, base_sub_lane, lane, lane_count, target_span);
    return lane;
}

/* (2) WallAvoid: blend an edge-lane car's lateral target (24.8 FP) toward the
 * interior neighbour lane so it stops scraping the rail. Interior lanes are
 * left exactly centred (preserves lane separation). No-op when disabled or
 * single-lane. */
static void traffic_smart_wall_nudge(int target_span, int target_sub_lane,
                                     int lane_count, int32_t *tx,
                                     int32_t *ty, int32_t *tz) {
    int bias, inward, ix = 0, iy = 0, iz = 0;
    if (!g_td5.ini.traffic_smart || !g_td5.ini.traffic_wall_avoid || lane_count <= 1)
        return;
    bias = g_td5.ini.traffic_wall_avoid_bias;
    if (bias <= 0) return;
    if (target_sub_lane <= 0)
        inward = 1;
    else if (target_sub_lane >= lane_count - 1)
        inward = lane_count - 2;
    else
        return;   /* interior lane already away from both rails */
    if (!td5_track_get_span_lane_world(target_span, inward, &ix, &iy, &iz))
        return;
    {
        int32_t dx_move = (int32_t)(((int64_t)(ix - *tx) * bias) >> 8);
        int32_t dz_move = (int32_t)(((int64_t)(iz - *tz) * bias) >> 8);
        *tx += dx_move;
        *ty += (int32_t)(((int64_t)(iy - *ty) * bias) >> 8);
        *tz += dz_move;
        s_smart_stat.wall_nudges++;
        /* Rate-limited so the before/after trace can count edge-lane nudges. */
        if ((g_ai_frame_counter % 60u) == 0u)
            TD5_LOG_I(LOG_TAG,
                      "traffic_smart_wallnudge: span=%d edge_lane=%d->interior=%d "
                      "moved(dx=%d dz=%d) [24.8 FP]",
                      target_span, target_sub_lane, inward, dx_move, dz_move);
    }
}

/* ========================================================================
 * [PORT ENHANCEMENT 2026-06-11] Dynamic (GTA-style) ambient traffic
 *
 * Replaces the TRAFFIC.BUS fixed-spawn queue with a distance-driven
 * spawn/despawn state machine, gated by [Traffic] Dynamic (default 1).
 * Dynamic=0 leaves the byte-faithful queue init (InitializeTrafficActors-
 * FromQueue @ 0x00435940) + recycle (RecycleTrafficActorFromQueue @
 * 0x004353B0) paths completely untouched.
 *
 * Per traffic slot state machine:
 *   INACTIVE  — parked at its last pose; skipped by AI route plan, traffic
 *               physics, V2V broadphase, render (body/shadow/wheels/brakes),
 *               minimap dot and engine audio.
 *   FADE_IN   — just (re)placed on the road; render alpha ramps 0→255 over
 *               [Traffic] FadeTicks. Fully simulated from tick 0.
 *   ACTIVE    — normal traffic.
 *   FADE_OUT  — every local player is > DespawnDistance spans away (or the
 *               car is recovery-latched out of sight); alpha ramps 255→0,
 *               then the slot parks (INACTIVE).
 *
 * Spawning: every SpawnPeriod-ish ticks (volume-scaled + jittered) one
 * INACTIVE slot is placed at a random span [SpawnAheadMin..SpawnAheadMax]
 * ahead of the LEAD local player, on a random CLEAR, NON-SLOW lane
 * (td5_track_surface_is_slow — dirt/gravel/alternate-surface shoulders are
 * never picked). Direction polarity (oncoming bit, +0x80000 heading like
 * the queue's flags bit0 [CONFIRMED @ 0x00435786]) is rolled against the
 * track's own TRAFFIC.BUS oncoming ratio so per-track direction character
 * is preserved. Placement reuses the exact recycle placement chain
 * (selector 0 / main ring only).
 *
 * Multiplayer: despawn requires EVERY local player to be out of range and
 * spawn validates the window against ALL players — unlike the original
 * recycle which only ever reads slot 0's span (word @ 0x004AB18A
 * [CONFIRMED]). Netplay is unaffected (traffic is forced off there).
 *
 * Police: traffic slot 9 is the speeding-pursuit cop donor
 * (UpdateSpecialTrafficEncounter @ 0x00434DA0). The spawner PREFERS slot 9
 * when picking a slot to (re)spawn so the cop-capable car is usually on the
 * road, and a slot-9 car is never despawned while the encounter handle is
 * live (mirrors the recycle's slot-9 guard @ 0x0043545B).
 *
 * Determinism: a private LCG seeded from the track index — deliberately NOT
 * the CRT rand(), whose sequence is consumed at render rate by the audio
 * mix (td5_sound.c traffic pitch) and must stay untouched for the fixed-
 * seed A/B trace harness.
 * ======================================================================== */

enum {
    TRF_DYN_INACTIVE = 0,
    TRF_DYN_FADE_IN  = 1,
    TRF_DYN_ACTIVE   = 2,
    TRF_DYN_FADE_OUT = 3
};

static uint8_t  s_trf_dyn_state[TD5_MAX_TOTAL_ACTORS];
static int16_t  s_trf_dyn_alpha[TD5_MAX_TOTAL_ACTORS];   /* 0..255 draw alpha */
static int      s_trf_dyn_cooldown;                       /* ticks to next spawn attempt */
static uint32_t s_trf_dyn_rng;                            /* private LCG state */
static int      s_trf_dyn_oncoming_pct;                   /* 0..100 from TRAFFIC.BUS mix (diagnostic) */
static int      s_trf_dyn_seeded;                         /* race_init ran for this race */
/* [TRAFFIC BATTLE HWM 2026-08-05] Per-racer FURTHEST-progress high-water mark
 * (cumulative lap*ring+span via td5_game_get_slot_progress, so it survives circuit
 * lap-wrap). In TRAFFIC BATTLE, live-spawn anchors read this instead of the racer's
 * CURRENT span: reversing lowers current progress but not the mark, so a player who
 * drives backwards gets no fresh traffic until they push PAST their own furthest
 * point — killing the reverse-to-farm-spawns exploit. Zeroed at race init, updated
 * at the top of each dynamic tick. Racer slots [0, g_traffic_slot_base) only. */
static int      s_trf_battle_hwm[TD5_MAX_RACER_SLOTS];
/* [TRAFFIC-BATTLE WRECK DESPAWN 2026-07-20] Per-slot age (ticks) of a wrecked
 * traffic car. In TRAFFIC BATTLE a wreck is a PERMANENT wreck (ticks=-1) that
 * keeps its ACTIVE slot and counts toward the cap; if wrecks pile up faster than
 * the distance corridor retires them (esp. on a circuit) all slots fill with
 * wrecks, on_road pins at the cap and the spawner is gated off ("traffic stops
 * spawning partway through a battle"). This counter increments while a slot is
 * both broken-down and ACTIVE; once it passes the despawn threshold the car is
 * faded out and its slot returned to the pool. Self-clears when the slot isn't a
 * live wreck, so a fresh car never inherits a stale age. */
static int16_t  s_trf_wreck_age[TD5_MAX_TOTAL_ACTORS];

/* [W7 CORRIDOR-EXIT DIAG 2026-09-29] Previous tick's span_normalized (+0x82) per
 * traffic slot, plus a per-slot flag saying "this car was inside a branch corridor
 * last tick" (span_raw > ring). Pure measurement, written only by the despawn pass,
 * read only by the diagnostic below -- no sim state depends on it. It exists to
 * answer ONE question with a log line instead of a guess: when a traffic car leaves
 * a fork corridor and rejoins the main road, does its normalized span WARP (because
 * +0x84 span_accumulated still holds the raw corridor index, so the wrap normalizer
 * produces acc % ring instead of the car's real position)? A warp is what pushes
 * min_player_dist past front_keep and fades a healthy car out right at the merge.
 * -1 = no sample yet. */
static int16_t  s_trf_prev_span_norm[TD5_MAX_TOTAL_ACTORS];
static uint8_t  s_trf_prev_in_corr[TD5_MAX_TOTAL_ACTORS];

/* ---- [PER-VIEWPORT TRAFFIC 2026-06-22] ----------------------------------------
 * Split-screen TIME TRIAL (removed 2026-07-04): each viewport got its OWN traffic
 * partition (a disjoint sub-range of the traffic slots), spawned with an IDENTICAL
 * RNG seed but scoped to its own player, so the sets landed in matching places yet
 * were simulated / collided / rendered independently — one player perturbing a
 * traffic car never showed in another player's pane. That was the only mode that
 * ever set s_trf_per_vp, so trf_per_viewport_setup() now always leaves it at 0 and
 * every path below permanently takes the original shared-spawner branch. */
int             g_traffic_slot_owner_vp[TD5_MAX_TOTAL_ACTORS]; /* viewport owner; -1 = shared */
static int      s_trf_per_vp     = 0;     /* per-viewport traffic active this race      */
static int      s_trf_vp_count   = 1;     /* number of viewports partitioned across     */
static int      s_trf_vp_k       = TD5_MAX_TRAFFIC_SLOTS;  /* traffic slots per viewport */
static uint32_t s_trf_dyn_rng_vp[TD5_MAX_VIEWPORTS];      /* per-viewport spawn RNG      */
static int      s_trf_dyn_cooldown_vp[TD5_MAX_VIEWPORTS]; /* per-viewport spawn cooldown */
/* The partition currently being spawned (>=0) — the existing-traffic density gate
 * counts ONLY this partition's cars so each partition's placement is identical
 * (a partition must not "see" another partition's twins when deciding clumping).
 * -1 = count all traffic (default / non-per-vp). */
static int      s_trf_spawn_partition = -1;


/* ===== SECTION: dynamic ambient traffic (trf_dyn_*) spawner + lane logic ===== */

/* Viewport index whose player occupies racer `slot` (-1 if none). Split-screen is
 * an identity map (vp == slot) but resolve it via the game table to be safe. */
static int trf_viewport_of_slot(int slot)
{
    int vc = s_trf_vp_count;   /* the partition count (== num_human_players) */
    if (vc > TD5_MAX_VIEWPORTS) vc = TD5_MAX_VIEWPORTS;
    for (int v = 0; v < vc; v++)
        if (td5_game_get_player_slot(v) == slot) return v;
    return -1;
}

int td5_ai_traffic_per_viewport_active(void) { return s_trf_per_vp; }

int td5_ai_traffic_slot_owner_vp(int slot)
{
    if (!s_trf_per_vp || slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return -1;
    return g_traffic_slot_owner_vp[slot];
}

/* 1 if a collision between these two slots must be SUPPRESSED for per-viewport
 * isolation: a traffic car only interacts with its owning viewport's player, and
 * two traffic cars from DIFFERENT partitions (which sit at matching positions)
 * must not collide with each other. Returns 0 (allow) whenever per-vp is off. */
static int trf_test_span(void);
int td5_ai_traffic_pair_blocked(int slot_a, int slot_b)
{
    int base, a_traf, b_traf, owner_a, owner_b, vp;
    /* [round H HH] a police car and a police ROADBLOCK car pass through each other: the pursuers would
     * otherwise wreck themselves on their own block (measured: impact 231960 > the cop break gate) */
    if (td5_police_block_slot(slot_a) ? (slot_b >= 0 && slot_b < TD5_MAX_TOTAL_ACTORS && g_cop_is_cop[slot_b])
                                      : (td5_police_block_slot(slot_b) && slot_a >= 0 && slot_a < TD5_MAX_TOTAL_ACTORS && g_cop_is_cop[slot_a]))
        return 1;
    /* [TRAFFIC TEST ZONE 2026-09-29] DEV harness: with TD5RE_TRAFFIC_TEST_SPAN set,
     * racers and traffic pass through each other, so a player parked at the end of
     * a fork to watch it never blocks (or gets rammed by) the traffic under test. */
    if (trf_test_span() >= 0 &&
        ((slot_a >= g_traffic_slot_base) != (slot_b >= g_traffic_slot_base)))
        return 1;
    if (!s_trf_per_vp) return 0;
    base    = g_traffic_slot_base;
    a_traf  = (slot_a >= base);
    b_traf  = (slot_b >= base);
    owner_a = (a_traf && slot_a >= 0 && slot_a < TD5_MAX_TOTAL_ACTORS) ? g_traffic_slot_owner_vp[slot_a] : -1;
    owner_b = (b_traf && slot_b >= 0 && slot_b < TD5_MAX_TOTAL_ACTORS) ? g_traffic_slot_owner_vp[slot_b] : -1;
    if (a_traf && b_traf)
        return (owner_a >= 0 && owner_b >= 0 && owner_a != owner_b);
    if (a_traf) { vp = trf_viewport_of_slot(slot_b); return (owner_a >= 0 && vp >= 0 && vp != owner_a); }
    if (b_traf) { vp = trf_viewport_of_slot(slot_a); return (owner_b >= 0 && vp >= 0 && vp != owner_b); }
    return 0;
}

/* Reset per-viewport traffic partitioning state. [MP TIME TRIAL removed
 * 2026-07-04] This subsystem existed solely to give split-screen TIME TRIAL
 * ghost semantics an isolated traffic partition per player; with that mode
 * gone there is no remaining caller that can ever enable it, so this now only
 * resets to the inactive defaults and every gated call site below permanently
 * takes the original shared-traffic path (s_trf_per_vp stays 0). */
static void trf_per_viewport_setup(void)
{
    int slot;
    for (slot = 0; slot < TD5_MAX_TOTAL_ACTORS; slot++)
        g_traffic_slot_owner_vp[slot] = -1;
    s_trf_per_vp   = 0;
    s_trf_vp_count = 1;
    s_trf_vp_k     = TD5_MAX_TRAFFIC_SLOTS;
}

/* Per-track lane→direction map learned from the authored TRAFFIC.BUS records:
 * each 4-byte record couples (span, lane, polarity), and the span's strip
 * lane-count nibble keys which road layout the lane index refers to. Indexed
 * [lane_count][lane]: -1 = no authored data, 0 = forward, 1 = oncoming
 * (majority vote). s_trf_dyn_oncoming_left summarizes which HALF of the road
 * carries oncoming traffic on this track (fallback for unseen combos and for
 * tracks without a TRAFFIC.BUS, e.g. TD6 conversions). */
#define TRF_DYN_MAX_LANES 15
static int8_t   s_trf_dyn_lane_dir[TRF_DYN_MAX_LANES + 1][TRF_DYN_MAX_LANES];

/* [AUTHORED LANES 2026-10-04] PORT-ONLY. The ORIGINAL never picks a traffic
 * lane: every ambient car's sub-lane is an authored byte in the TRAFFIC.BUS
 * queue entry (+0x03), written straight into the actor and only clamped to
 * lane_count-1 [CONFIRMED @ 0x004353B0, 0x00435940, 0x00445F10]. There is no
 * shoulder/"banquina" concept in the binary at all -- the original stays off the
 * shoulder purely because the designers' authored lane bytes never name it.
 *
 * The port's dynamic spawner instead rolls rand() % lane_count over EVERY lane,
 * so it uses lanes the designers never used on that road. On Moscow's 4-lane
 * stretches the shipped table authors forward traffic into sub-lane 1 and
 * oncoming into sub-lane 3 and never uses sub-lane 0, yet the port was measured
 * putting 36% of its traffic samples on an outermost lane.
 *
 * Learn which sub-lanes the shipped table actually uses, per (lane_count,
 * polarity), and prefer them. This is a PREFERENCE, not a ban: if no authored
 * lane is clear the full range is still tried, so a track with no TRAFFIC.BUS
 * (TD6 conversions) or an unseen lane_count behaves exactly as before.
 * Bit L set = sub-lane L is authored. TD5RE_TRAFFIC_AUTHORED_LANES=0 restores
 * the uniform roll. */
static uint16_t s_trf_authored_lanes[TRF_DYN_MAX_LANES + 1][2];

/* [AUTHORED LANES 2026-10-04] The per-(lane_count,polarity) mask above is too
 * COARSE on its own: Moscow authors forward traffic into sub-lane 0 on three
 * spans (295/338/371) and into sub-lane 1 everywhere else, so the global union
 * for a 4-lane span is {0,1,2} -- which blesses the left shoulder across the
 * whole track. Measured: using the global mask alone pushed cars out of sub-lane
 * 3 (19.4% -> 3.0%) but made sub-lane 0 WORSE (17.9% -> 24.7%), because the
 * evicted traffic redistributed into a lane the designers only use three times.
 * Keep the raw records so the preference can be taken from the authored spans
 * NEAR the car instead, falling back to the global mask where the track has no
 * nearby record. */
#define TRF_AUTHORED_MAX 512
static int16_t  s_trf_auth_span[TRF_AUTHORED_MAX];
static uint8_t  s_trf_auth_pol[TRF_AUTHORED_MAX];
static uint8_t  s_trf_auth_lane[TRF_AUTHORED_MAX];
static int      s_trf_auth_count;
static int      s_trf_dyn_oncoming_left;                  /* 1 = oncoming on left half */

/* Direction a freshly spawned car should drive in `lane` of a
 * `lane_count`-lane span: authored data first, side-half heuristic second.
 * Single-lane spans always drive forward. */
/* [TRAFFIC BATTLE 2026-06-28] Force ALL traffic to drive ONCOMING (toward the
 * players) — head-on demolition fodder. Default ON in battle mode; the
 * TD5RE_TRAFFIC_ONCOMING knob overrides either way (1 = on, 0 = off) so it can be
 * forced on/off in any mode for testing. Reads process config + replicated mode,
 * so it is lockstep-deterministic. */
static int trf_force_oncoming(void)
{
    const char *e = getenv("TD5RE_TRAFFIC_ONCOMING");
    if (e && e[0]) return atoi(e) != 0;
    if (td5_game_battle_mode_active()) return 1;
    /* [DRAG RACE 2026-06-30] Oncoming traffic when the drag TRAFFIC option is on. */
    if (td5_game_drag_mp_active() && g_td5.mp_mode_config.drag_traffic) return 1;
    /* [SP DRAG TRAFFIC 2026-08-19] Same oncoming rule for single-player drag: the
     * TRAFFIC row on RACE OPTIONS (g_td5.ini.traffic) or the DragTraffic INI key.
     * Both are process config, so this stays lockstep-deterministic. */
    if (g_td5.drag_race_enabled && !td5_game_drag_mp_active() &&
        ((g_td5.ini.traffic > 0) || g_td5.ini.drag_traffic)) return 1;
    return 0;
}

/* [TRAFFIC BATTLE EVASIVE 2026-07-23] 1 when the EVASIVE TRAFFIC option is armed:
 * a battle race with mp_mode_config.battle_evasive set. TD5RE_BATTLE_EVASIVE
 * overrides either way (1 = on, 0 = off) for headless/knob testing. Reads process
 * config + replicated mode, so it is lockstep-deterministic across peers. */
static int trf_battle_evasive_on(void)
{
    const char *e = getenv("TD5RE_BATTLE_EVASIVE");
    if (e && e[0]) return atoi(e) != 0;
    return td5_game_battle_mode_active() && g_td5.mp_mode_config.battle_evasive;
}

/* [round F FD feature 5] the direction of `lane` on `span`: on a divided stretch (the 'LDIR' strip trailer) the race
 * road carries no oncoming lane, every lane runs forward; elsewhere trf_dyn_lane_direction. Battle mode still sends
 * every lane oncoming. No stretch on the track: identical to trf_dyn_lane_direction. */
static int trf_dyn_lane_direction(int lane_count, int lane);
static int trf_dyn_lane_direction_at(int span, int lane_count, int lane)
{
    if (!trf_force_oncoming() && span >= 0) {
        const int ld = td5_track_span_lane_dir(span);   /* the race carriageway: forward; the oncoming one: oncoming */
        int sp;
        if (ld >= 0) return ld;
        sp = td5_track_span_lane_split(span);   /* the road either side of a stretch: the stretch's own split */
        if (sp >= 0 && !trf_oneway_traffic()) return (lane < sp) ? 1 : 0;
    }
    return trf_dyn_lane_direction(lane_count, lane);
}
static int trf_dyn_lane_direction(int lane_count, int lane)
{
    /* [TRAFFIC BATTLE] Every lane heads oncoming — takes precedence over the
     * one-way (all-forward) default so battle traffic comes at the players. */
    if (trf_force_oncoming())
        return 1;
    /* [traffic one-way] Every lane heads down-track — no oncoming lanes. This is
     * the single chokepoint for the dynamic spawner: it sets both the spawn
     * polarity and trf_dyn_lane_change_blocked()'s direction test. */
    if (trf_oneway_traffic())
        return 0;
    if (lane_count >= 1 && lane_count <= TRF_DYN_MAX_LANES &&
        lane >= 0 && lane < lane_count &&
        s_trf_dyn_lane_dir[lane_count][lane] >= 0)
        return (int)s_trf_dyn_lane_dir[lane_count][lane];
    if (lane_count <= 1)
        return 0;
    {
        int left_half = (lane * 2 < lane_count);
        return s_trf_dyn_oncoming_left ? left_half : !left_half;
    }
}

/* Span of the 1ST-PLACE RACE CAR — humans AND AI racers (user rule: traffic
 * appears ahead of whoever leads the race; a last-place human otherwise sees
 * traffic materializing around themselves on the minimap). Skips decoration/
 * absent slots (state 3) and slots with no car bound. Falls back to the lead
 * human when no racer qualifies (e.g. degenerate solo states). Note: on
 * circuits the comparison is ring-relative like every other span comparison
 * in this module, so right at the lap seam the anchor may briefly trail. */
static int trf_dyn_race_span_lead(void)
{
    int n = g_traffic_slot_base;
    int best = -0x7FFFFFFF;
    if (s_trf_scope_slot >= 0)   /* per-viewport: anchor on this viewport's player */
        return (int)(int16_t)ACTOR_I16(actor_ptr(s_trf_scope_slot), ACTOR_SPAN_NORMALIZED);
    if (n > g_active_actor_count) n = g_active_actor_count;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    for (int s = 0; s < n; s++) {
        char *a = actor_ptr(s);
        void *cdef = NULL;
        int sp;
        if (!a) continue;
        if (g_slot_state[s] == 3) continue;          /* decoration / absent */
        memcpy(&cdef, &((const TD5_Actor *)a)->car_definition_ptr, sizeof(cdef));      /* car_definition_ptr */
        if (!cdef) continue;
        sp = (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_NORMALIZED);
        if (sp > best) best = sp;
    }
    return (best == -0x7FFFFFFF) ? ai_player_span_lead() : best;
}

/* 1 when moving `slot` into `cand_lane` would put it in a lane of the
 * OPPOSITE drive direction. Inert (0) in faithful mode, where lanes carry
 * no direction and the SmartAI lane-changer keeps its original freedom. */
static int trf_dyn_lane_change_blocked(int slot, int lane_count, int cand_lane)
{
    int32_t *rs;
    if (!td5_ai_traffic_dynamic_active()) return 0;
    /* [DRAG RACE 2026-06-30] Drag traffic stays in its spawn lane — block every
     * candidate lane change (covers the choose-lane + react-to-peer paths).
     * [SP DRAG TRAFFIC 2026-08-19] Any drag race, not just MP: SP drag now has a
     * TRAFFIC option and must behave identically (lane-holding oncoming stream). */
    if (g_td5.drag_race_enabled) return 1;
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return 0;
    rs = route_state(slot);
    if (!rs) return 0;
    return trf_dyn_lane_direction_at((int)(int16_t)ACTOR_I16(actor_ptr(slot), ACTOR_SPAN_NORMALIZED), lane_count, cand_lane) !=
           (rs[RS_ROUTE_DIRECTION_POLARITY] & 1);
}

/* [TRAFFIC BATTLE EVASIVE 2026-07-23] When the EVASIVE TRAFFIC option is on, bias
 * a traffic car's target sub-lane one step AWAY from the nearest racer so the
 * stream actively dodges the player — harder to ram. Returns `lane` unchanged
 * when disabled, single-lane, no racer in range, or the escape lane would be an
 * opposite-direction / blocked lane. Called once per traffic car per tick at the
 * lane-choice chokepoint (after the normal chooser), so the car keeps drifting
 * away as the racer closes in. Deterministic: reads replicated actor state only. */
static int trf_battle_evade_lane(int slot, int target_span, int lane_count, int lane)
{
    int n, s, best_slot = -1, best_dist = 0x7FFFFFFF;
    int racer_lane, away, cand, range;
    if (!trf_battle_evasive_on() || lane_count <= 1) return lane;
    if (lane < 0) lane = 0;
    if (lane >= lane_count) lane = lane_count - 1;

    /* Nearest racer (humans + AI) by |span - target_span|. Racers occupy slots
     * [0, g_traffic_slot_base); skip decoration/absent (state 3). */
    n = g_traffic_slot_base;
    if (n > g_active_actor_count) n = g_active_actor_count;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    for (s = 0; s < n; s++) {
        char *a = actor_ptr(s);
        int sp, d;
        if (!a || g_slot_state[s] == 3) continue;
        sp = (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_NORMALIZED);
        d = sp - target_span;
        if (d < 0) d = -d;
        if (d < best_dist) { best_dist = d; best_slot = s; }
    }
    /* Only bother dodging a racer close enough to actually threaten a ram. */
    range = td5_env_int("TD5RE_BATTLE_EVADE_RANGE", 10, 1, 200);
    if (best_slot < 0 || best_dist > range) return lane;

    racer_lane = (int)ACTOR_U8(actor_ptr(best_slot), ACTOR_SUB_LANE_INDEX);
    if (racer_lane < 0) racer_lane = 0;
    if (racer_lane >= lane_count) racer_lane = lane_count - 1;

    /* Step one lane in the direction that increases separation. If the racer is
     * already in our lane, break toward the farther edge (more room to run). */
    if (lane < racer_lane)      away = -1;
    else if (lane > racer_lane) away = +1;
    else                        away = (racer_lane <= lane_count / 2) ? +1 : -1;

    cand = lane + away;
    if (cand < 0 || cand >= lane_count) return lane;
    if (trf_dyn_lane_change_blocked(slot, lane_count, cand)) return lane;

    if ((g_ai_frame_counter % 30u) == 0u)
        TD5_LOG_I(LOG_TAG,
                  "trf_battle_evade: slot=%d racer=%d dist=%d lane %d->%d (evasive)",
                  slot, best_slot, best_dist, lane, cand);
    return cand;
}

static uint32_t trf_dyn_rand(void)
{
    /* Numerical Recipes LCG; top bits are the usable ones. */
    s_trf_dyn_rng = s_trf_dyn_rng * 1664525u + 1013904223u;
    return s_trf_dyn_rng >> 8;
}

int td5_ai_traffic_dynamic_active(void)
{
    return g_td5.ini.traffic_dynamic && g_td5.traffic_enabled && s_trf_dyn_seeded;
}

int td5_ai_traffic_dynamic_parked(int slot)
{
    {   /* [GEO FREE ROAM F8] a roam session's traffic pool answers for its own slots */
        const int r = td5_roam_traffic_parked(slot);
        if (r >= 0) return r;
    }
    if (!td5_ai_traffic_dynamic_active()) return 0;
    if (slot < g_traffic_slot_base ||
        slot >= g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS ||
        slot >= TD5_MAX_TOTAL_ACTORS) return 0;
    return s_trf_dyn_state[slot] == TRF_DYN_INACTIVE;
}

int td5_ai_traffic_get_draw_alpha(int slot)
{
    {   /* [GEO FREE ROAM F8] roam traffic fades in / out on its own */
        const int r = td5_roam_traffic_alpha(slot);
        if (r >= 0) return r;
    }
    if (!td5_ai_traffic_dynamic_active()) return 255;
    if (slot < g_traffic_slot_base ||
        slot >= g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS ||
        slot >= TD5_MAX_TOTAL_ACTORS) return 255;
    return (int)s_trf_dyn_alpha[slot];
}

/* [GHOST REPLAY 2026-07-18] Drive a traffic slot's visibility straight from a
 * recorded draw-alpha. During ghost-state "View Replay" the spawn/fade state
 * machine (td5_ai_traffic_dynamic_tick) is disabled, so the replay poser calls
 * this each tick to reproduce exactly which traffic cars were on-road and at
 * what fade. Only the render/audio alpha + the parked flag matter on playback;
 * setting s_trf_dyn_state ACTIVE/INACTIVE keeps td5_ai_traffic_dynamic_parked()
 * and get_draw_alpha() consistent for the render path. */
void td5_ai_traffic_replay_force(int slot, int alpha)
{
    if (slot < g_traffic_slot_base ||
        slot >= g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS ||
        slot >= TD5_MAX_TOTAL_ACTORS) return;
    if (alpha < 0)   alpha = 0;
    if (alpha > 255) alpha = 255;
    s_trf_dyn_alpha[slot] = (int16_t)alpha;
    s_trf_dyn_state[slot] = (alpha > 0) ? TRF_DYN_ACTIVE : TRF_DYN_INACTIVE;
}

/* [task#12 2026-06-15] A/B knob for the consistent-density fixes (proximity
 * recycle + per-volume retune + VERY HIGH tier). TD5RE_TRAFFIC_DENSITY=0 restores
 * the prior behaviour (corridor-only despawn, old caps/periods); default on.
 * Logged once on first read. Independent of TD5RE_TRAFFIC_BRANCHES / _SPAWN_DIST
 * (those keep their own knobs and stay in effect). */
static int trf_dyn_density_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_DENSITY");
        TD5_LOG_I(LOG_TAG, "traffic_density knob: TD5RE_TRAFFIC_DENSITY=%d "
                  "(proximity recycle + retune + VERY HIGH %s)",
                  s, s ? "ON" : "OFF");
    }
    return s;
}

/* Resolved traffic volume 0..4 (Off/Low/Medium/High/Very-High). Code paths that
 * only set the legacy boolean (cup save restore, forced-on game types) leave
 * traffic_volume at 0 — treat enabled+no-volume as High (the classic 6-car
 * density). The frontend selector currently masks the option to 0..3; value 4
 * (VERY HIGH) is wired here and in main.c's clamp so the frontend can be extended
 * to emit it without further engine changes. */
static int trf_dyn_volume(void)
{
    int v = g_td5.traffic_volume;
    if (v <= 0) v = g_td5.traffic_enabled ? 3 : 0;
    if (v > 4) v = 4;
    return v;
}

/* Concurrency cap from the track-select Traffic volume row.
 *   Off=0  Low=2  Medium=4  High=6  Very-High=16
 * The hard ceiling is TD5_MAX_TRAFFIC_SLOTS (16 — see td5_types.h). HIGH keeps the
 * faithful 6; VERY HIGH fills all 16 traffic slots (the extra cars reuse each
 * track's 6 car models + 6 skin pages — normal for traffic) and packs them near
 * the player via the tighter spawn window / faster respawn below. */
/* [TRAFFIC-BATTLE WRECK DESPAWN 2026-07-20] In traffic battle, auto-retire a
 * wrecked traffic car after this many ticks (@30Hz) so its slot returns to the
 * pool and fresh traffic keeps spawning. Default 300 (~10s). Enabled by default;
 * TD5RE_BATTLE_WRECK_DESPAWN=0 restores the permanent-until-recycled wreck. */
static int battle_wreck_despawn_enabled(void)
{
    static int s = -1;
    if (s < 0) s = td5_env_flag_on("TD5RE_BATTLE_WRECK_DESPAWN");
    return s;
}
static int battle_wreck_despawn_ticks(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_BATTLE_WRECK_DESPAWN_TICKS", 300, 30, 1800);
    return v;
}
/* [TRAFFIC BATTLE 2026-08-05] In battle, retire a car once it has fallen this many
 * spans BEHIND the trailing-most player — passed traffic despawns promptly so the
 * freed slot re-spawns fresh ahead of the field instead of trailing off behind.
 * This fires regardless of the per-player-cap rear-corridor gating. Default 50. */
static int battle_despawn_behind(void)
{
    return td5_env_int("TD5RE_BATTLE_DESPAWN_BEHIND", 50, 1, 100000);
}

/* [VERY-HIGH NEAR-PLAYER FILL 2026-09-12] The per-player cap (default ON) makes
 * the rear despawn bound symmetric with the forward keep: a car retires only once
 * it is min_player_dist > front_keep (~228 spans) from EVERY anchor, in BOTH
 * directions. Measured with the near-player census probe on Moscow + Newcastle at
 * VERY HIGH: the pool sits at the cap the whole race (on_road ~15/16) but the cars
 * smear across ~±228 spans, so roughly HALF the budget is spent on cars already
 * BEHIND the player (off-screen, passed) while the forward band is thin — the
 * nearest car ahead is typically 68..110 spans away and ~65% of samples have ZERO
 * traffic in the 40 spans ahead. That is exactly the reported "a wave of traffic,
 * then only occasionally": the player drives through the front of the pack, and
 * the passed cars keep their slots instead of respawning ahead.
 *
 * The fix retires a car promptly once it has fallen `rear_keep` spans behind the
 * trailing HUMAN even when the per-player cap is on, so the freed slot re-spawns
 * ahead of the field (the spawn window is always ahead of the leader) and the
 * budget concentrates in the forward band the player actually looks at. The rear
 * bound is off-screen (default 65 == the faithful DespawnDistance, and the forward
 * chase camera frustum-culls everything behind the car) so nothing fades in view.
 *
 * [G6 item 11 2026-10-01] The arm used to be gated `trf_dyn_volume() >= 4`, i.e.
 * VERY HIGH ONLY -- and the SHIPPED DEFAULT is HIGH (GameOptions/Traffic=3, see
 * main.c:1483). So at the density almost everybody races at, this fix was INERT and
 * the symptom above was still live. That is why "traffic frequency drops a lot as
 * the race advances" survived several rounds of fixing: every previous measurement
 * was taken at VERY HIGH, where the arm does fire.
 *
 * Measured at the DEFAULT tier (HIGH, cap 6, census every 30 ticks, PlayerIsAI
 * autopilot so the car actually advances), before removing the gate:
 *   Moscow     P2P  SP : on_road pinned 5.98/6 the whole race, 15 despawns in 171 s
 *                        and ALL 15 were the ~229-span far_from_all arm; cars ahead
 *                        5.97 -> 1.0 while cars behind 0 -> 5.0; 69.8% of samples
 *                        with ZERO traffic in the 40 spans ahead.
 *   Newcastle  ring SP : on_road 6.00/6, only TWO despawns in the whole race (a
 *                        ~600-span ring caps min_player_dist at ring/2 = 300, so a
 *                        229-span keep radius covers nearly the entire loop and
 *                        almost nothing can ever retire); one slice read 0.00 cars
 *                        ahead against 5.90 behind.
 *   Moscow     P2P  2P : on_road 6.00/6, 13 despawns, all far_from_all, 77.9% zero
 *                        ahead; two slices at 0.00 ahead / 6.00 behind.
 * stuck and broken were 0.00 in all three and there was not a single starvation
 * event, so wrecks, stuck cars and a failing spawn window are all ruled out: the
 * pool is simply FULL of cars the player already drove past, and the spawn gate
 * `on_road < trf_dyn_cap()` therefore never reopens.
 *
 * Dropping the tier gate makes the arm apply at every volume. It only ever ADDS a
 * retire reason, and the spawn window is always ahead, so a freed slot comes back
 * in front of the player rather than looping. Default ON; TD5RE_TRAFFIC_NEAR_FILL=0
 * restores the old behaviour at every tier. TD5RE_TRAFFIC_REAR_KEEP overrides the
 * rear distance (spans). */
static int trf_near_fill_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_NEAR_FILL");
        TD5_LOG_I(LOG_TAG, "traffic_near_fill: TD5RE_TRAFFIC_NEAR_FILL=%d "
                  "(prompt rear retire at EVERY volume -> denser forward band)", s);
    }
    return s;
}

/* [W7 FORK-EXIT DESPAWN FIX 2026-09-29] Gate for the corridor span-accumulator
 * fold in trf_dyn_place (see the long note there). Default ON;
 * TD5RE_TRAFFIC_CORRIDOR_ACCUM=0 restores the pre-fix placement byte-for-byte. */
static int trf_corridor_accum_fix_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_CORRIDOR_ACCUM");
        TD5_LOG_I(LOG_TAG, "traffic_corridor_accum: TD5RE_TRAFFIC_CORRIDOR_ACCUM=%d "
                  "(fold branch-corridor placements into the main-span accumulator)", s);
    }
    return s;
}

/* [W7 VERY-HIGH OPENING FIX 2026-09-29] The race-init wave used to be seeded into
 * a fixed 100-span clump starting at SpawnStartOffset+8 past the START LINE. With
 * the shipped SpawnStartOffset=200 and VERY HIGH's cap of 16 that puts the ENTIRE
 * budget at spans 208..308 from the grid: past the ~128-span actor render cull, so
 * invisible, and past front_keep (229) so most of it is retired as far_from_all on
 * the first ticks and re-placed just as far away. on_road then sits AT the cap, the
 * spawn gate (`on_road < cap`) never opens, and nothing can be placed in the band
 * the player is actually driving through until they physically reach the clump.
 * Measured on Moscow (VERY HIGH, 3 AI, first 30 s): on_road 12.0/16 but ZERO cars
 * in the 40 spans ahead in 95.8% of census samples, nearest car ahead 196 spans.
 * That is the reported "one wave, then the frequency collapses in the first spans".
 *
 * Two knobs make the seed a STREAM instead of a clump:
 *   TD5RE_TRAFFIC_SEED_STREAM  (default on; 0 = the old fixed +8..+108 band)
 *   TD5RE_TRAFFIC_SEED_GAP     (spans of road to allow per seeded car, default 12)
 * plus a reduced start clearance that applies ONLY to the seeding pass, so the
 * stream can begin inside the player's view instead of beyond it. The launch
 * stretch still stays clear -- the seed clearance floor is the smaller of the INI
 * value and TD5RE_TRAFFIC_SEED_CLEAR (default 16 spans). LIVE spawns are never
 * affected: the reduced clearance applies only while s_trf_seed_pass is set. */
static int trf_seed_stream_enabled(void)
{
    static int s = -1;
    if (s < 0) s = td5_env_flag_on("TD5RE_TRAFFIC_SEED_STREAM");
    return s;
}

/* Start-line clearance used while the race-init seeding pass is running. */
static int s_trf_seed_pass;

static int trf_dyn_start_clear_spans(void)
{
    int c = g_td5.ini.traffic_dyn_start_offset;
    if (s_trf_seed_pass && trf_seed_stream_enabled()) {
        /* 16 spans + the band's own +8 puts the first seeded car ~24 spans past
         * the start line: clear of the grid at lights-out, but inside the
         * 40-span band the player is looking at, which a 40-span clearance was
         * not (measured: nearest car ahead 63 spans, still zero in the near
         * window for 90% of the opening). */
        int sc = td5_env_int("TD5RE_TRAFFIC_SEED_CLEAR", 16, 0, 100000);
        if (c > sc) c = sc;
    }
    return c;
}

static int trf_rear_keep_spans(void)
{
    static int v = -1;
    if (v < 0)
        v = td5_env_int("TD5RE_TRAFFIC_REAR_KEEP",
                        g_td5.ini.traffic_dyn_despawn, 1, 100000);
    return v;
}

/* [round Z ZB item 2] TRAFFIC WRECKS RETIRE (Mariano 2026-12-02). With CAR DAMAGE on a knocked-out traffic car was
 * parked for good (td5_ai_mark_actor_broken_down, ticks -1) and only the battle / drag arm retired wrecks by age. In an
 * ordinary race the distance arms could not reach a wreck that an AI racer sits behind: with the per-player cap every
 * racer anchors traffic (trf_dyn_min_player_dist counts AI racers), so the AI stuck behind the wreck kept the wreck,
 * and the wreck kept the AI stuck (round Y YE: AI racers held behind wrecks, two wrecks blocking lanes 0 and 2 on
 * Moscow). A wreck now fades out and its slot returns to the spawner (normal traffic) once ALL of:
 *   - it has been a wreck for TD5RE_TRAFFIC_WRECK_MIN_TICKS (default 300 = 10 s, the battle arm's age), so it is
 *     still an obstacle for the cars right behind it;
 *   - no racer has touched it for 30 ticks;
 *   - it is out of the view of EVERY camera: for each human racer slot and each slot a local pane shows, it is
 *     either more than rear_keep spans BEHIND that car (the near-fill arm's "behind the forward camera" distance) or
 *     more than front_keep spans from it (beyond the actor render cull + 24 spans, trf_dyn_front_keep_floor).
 * Racers that are knocked out keep their freeze (racer slots never reach this code). Battle and drag keep their own
 * age arm. Cops are left to their own recovery timer. TD5RE_TRAFFIC_WRECK_RETIRE=0: wrecks stay as before. */
static int trf_wreck_retire_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        /* [round F FD wrecks] with PUSHABLE wrecks (default) a wreck stays on the road: no retire unless the knob
         * asks for it by name (TD5RE_TRAFFIC_WRECK_RETIRE=1) */
        s = td5_physics_wreck_pushable() ? td5_env_flag_off("TD5RE_TRAFFIC_WRECK_RETIRE")
                                         : td5_env_flag_on("TD5RE_TRAFFIC_WRECK_RETIRE");
        TD5_LOG_I(LOG_TAG, "traffic_wreck_retire: TD5RE_TRAFFIC_WRECK_RETIRE=%d (min %d ticks on the road, out of every view)",
                  s, td5_env_int("TD5RE_TRAFFIC_WRECK_MIN_TICKS", 300, 0, 30000));
    }
    return s;
}
static int trf_wreck_min_ticks(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_TRAFFIC_WRECK_MIN_TICKS", 300, 0, 30000);
    return v;
}
#define TRF_WRECK_TOUCH_CLEAR 30   /* ticks since the last racer contact */

/* Signed span distance car - from on the main-road axis (corridor spans folded to their main span, ring-aware). */
static int trf_wreck_span_delta(int car_span, int from_span)
{
    const int ring = td5_track_get_ring_length();
    int d;
    if (ring > 0 && car_span >= ring) { int m = td5_track_branch_to_main_span(car_span); if (m >= 0) car_span = m; }
    if (ring > 0 && from_span >= ring) { int m = td5_track_branch_to_main_span(from_span); if (m >= 0) from_span = m; }
    d = car_span - from_span;
    if (g_td5.track_type == TD5_TRACK_CIRCUIT && ring > 0) {
        const int half = ring / 2;
        while (d >  half) d -= ring;
        while (d < -half) d += ring;
    }
    return d;
}

/* 1 when the car on span `sp` is out of the view of every camera (see above); *near_out = the smallest |delta|. */
static int trf_wreck_out_of_view(int sp, int front_keep, int *near_out)
{
    int cams[TD5_MAX_RACER_SLOTS + TD5_MAX_VIEWPORTS], nc = 0, i, j, nearest = 0x7FFFFFFF;
    const int rear = trf_rear_keep_spans();
    int humans = g_td5.num_human_players;
    if (humans < 1) humans = 1;
    if (humans > g_traffic_slot_base) humans = g_traffic_slot_base;
    if (humans > TD5_MAX_RACER_SLOTS) humans = TD5_MAX_RACER_SLOTS;
    for (i = 0; i < humans; i++) cams[nc++] = i;
    for (i = 0; i < g_td5.viewport_count && i < TD5_MAX_VIEWPORTS; i++) {
        const int v = td5_game_get_player_slot(i);
        int dup = 0;
        if (v < 0 || v >= g_traffic_slot_base) continue;
        for (j = 0; j < nc; j++) if (cams[j] == v) dup = 1;
        if (!dup) cams[nc++] = v;
    }
    for (i = 0; i < nc; i++) {
        const int d = trf_wreck_span_delta(sp, (int)(int16_t)ACTOR_I16(actor_ptr(cams[i]), ACTOR_SPAN_NORMALIZED));
        const int ad = d < 0 ? -d : d;
        if (ad < nearest) nearest = ad;
        if (!(d < -rear || ad > front_keep)) { if (near_out) *near_out = nearest; return 0; }
    }
    if (near_out) *near_out = nearest;
    return 1;
}

/* [PER-PLAYER TRAFFIC CAP 2026-07-21] Each racer (human OR AI) anchors its own
 * traffic "bubble". The on-road cap is no longer a single global number: it is
 * the per-anchor volume budget times the number of spatially SEPARATE racer
 * clusters, bounded by the traffic pool (TD5_MAX_TRAFFIC_SLOTS). Racers close
 * together fall in one cluster and SHARE a single budget; a racer that pulls far
 * away forms its own cluster and opens a fresh budget — until the pool is
 * exhausted, at which point separated racers COMPETE for it (a far-ahead racer
 * "eats into" the others' share). Default ON; TD5RE_TRAFFIC_PERPLAYER_CAP=0
 * restores the single global cap. */
static int trf_perplayer_cap_enabled(void)
{
    static int s = -1;
    if (s < 0) s = td5_env_flag_on("TD5RE_TRAFFIC_PERPLAYER_CAP");
    return s;
}

/* Number of racer anchors that each get a bubble. Feature ON: every active racer
 * (humans first, then AI opponents — they occupy the low, contiguous racer
 * slots). Feature OFF: humans only (legacy). Clamped to the racer region. */
/* [W7 VERY-HIGH DILUTION FIX 2026-09-29] Cap how many AI racers may act as traffic
 * anchors. Every anchor both opens a cluster budget (trf_dyn_cap) and holds cars
 * alive inside its bubble (trf_dyn_min_player_dist). Counting all five AI as full
 * anchors spends the VERY-HIGH budget on cars nobody is looking at: measured on
 * Moscow (VERY HIGH, 3 AI, 150 s) the pool ran at eff_cap 32 yet the census read
 * 4 cars ahead of the player against 16 behind, mean 0.97 cars in the 40 spans
 * ahead and 69% of samples with none at all -- the trailing AI keep the passed
 * cars alive, so their slots never return to the pool to re-spawn in front of a
 * HUMAN. Humans always anchor; the AI field contributes at most this many (the
 * lowest AI slots, so the choice is deterministic for lockstep).
 *
 * DEFAULT 0 (humans only), and the reason is churn, not density. Any nonzero
 * value is actively harmful once the field spreads: with 1 human + 1 AI anchor
 * the two drift apart (measured span spread 498 on Moscow), which splits them
 * into 2 clusters, doubles eff_cap 16 -> 32, and then fights the VERY-HIGH
 * rear-keep arm -- cars placed in the far AI's bubble are immediately more than
 * rear_keep behind the trailing HUMAN, so they are retired the moment they
 * appear. Measured on the merged branch: 913 of 994 despawns were that rear-keep
 * arm, a spawn/retire loop at ~6.6 cars/s that reads on screen as traffic
 * flickering in and out. Humans-only is better on every axis at once --
 * despawns 994 -> 73, zero-traffic-ahead 14.9% -> 12.3% (whole race), cars
 * within 40 spans ahead 2.89 -> 3.45, on_road steady at the faithful cap of 16.
 * TD5RE_TRAFFIC_AI_ANCHORS=<n> restores AI bubbles (the opponent count gives the
 * old every-racer-anchors behaviour); expect the churn above if you do. */
static int trf_ai_anchor_limit(void)
{
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_TRAFFIC_AI_ANCHORS", 0, 0, TD5_MAX_RACER_SLOTS);
        TD5_LOG_I(LOG_TAG, "traffic_ai_anchors: TD5RE_TRAFFIC_AI_ANCHORS=%d "
                  "(AI racers that may anchor a traffic bubble)", v);
    }
    return v;
}

static int trf_anchor_count(void)
{
    int n;
    if (trf_perplayer_cap_enabled()) {
        int ai = g_td5.num_ai_opponents;
        int lim = trf_ai_anchor_limit();
        if (ai > lim) ai = lim;
        n = g_td5.num_human_players + ai;
    } else
        n = g_td5.num_human_players;
    if (n < 1) n = 1;
    if (n > g_traffic_slot_base) n = g_traffic_slot_base;
    return n;
}

static int trf_anchor_span(int i)
{
    return (int)(int16_t)ACTOR_I16(actor_ptr(i), ACTOR_SPAN_NORMALIZED);
}

/* Count spatially separate racer clusters: two anchors join the same cluster
 * when their span distance is within one bubble radius (front_keep = despawn +
 * scaled spawn-max), so overlapping bubbles collapse to a single shared budget.
 * O(n^2) union-find over at most TD5_MAX_RACER_SLOTS anchors. */
static int trf_dyn_cluster_count(void)
{
    int n = trf_anchor_count();
    int lo, hi, share;
    int parent[TD5_MAX_RACER_SLOTS];
    int clusters = 0;
    if (n <= 1) return 1;
    trf_dyn_effective_spawn_window(&lo, &hi);
    /* Share radius: two racers closer than this share one bubble/budget; a gap
     * wider than this splits them into separate clusters (each opens a new
     * budget). Defaults to one forward-keep bubble (despawn + scaled spawn-max);
     * TD5RE_TRAFFIC_SHARE_SPANS overrides. */
    share = g_td5.ini.traffic_dyn_despawn + hi;
    {
        int ov = td5_env_int("TD5RE_TRAFFIC_SHARE_SPANS", 0, 0, 30000);
        if (ov > 0) share = ov;
    }
    for (int i = 0; i < n; i++) parent[i] = i;
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) {
            if (trf_dyn_span_dist(trf_anchor_span(i), trf_anchor_span(j)) <= share) {
                int ri = i, rj = j;
                while (parent[ri] != ri) ri = parent[ri];
                while (parent[rj] != rj) rj = parent[rj];
                if (ri != rj) parent[ri] = rj;
            }
        }
    for (int i = 0; i < n; i++) {
        int r = i;
        while (parent[r] != r) r = parent[r];
        if (r == i) clusters++;
    }
    return clusters < 1 ? 1 : clusters;
}

/* [round Y YE item 2] SPLIT-SCREEN COVERAGE. Measured on Moscow (traffic HIGH, same seed,
 * per-human census every 30 ticks): on_road sits at the cap all race in 1P, 2P and 4P, and
 * no despawn arm removes cars without a respawn (26..61 despawns, nearly all the near-fill
 * rear arm). What thins out is the budget PER HUMAN: humans 50..187 spans apart still fall
 * in ONE cluster (share radius = despawn + spawn max), so 2 or 4 humans share the 1-player
 * budget of 6. 4P cars within 40 spans ahead per human fell to 0.64..0.99 (37..48% of
 * samples with none) as the field spread, against 1.28..1.99 in 1P. Scale the budget by
 * the road the humans' bubbles actually cover: union of [span - rear_keep, span + share]
 * over the local humans, divided by one bubble's length, clamped to [1, humans]. Humans
 * together -> 1x (unchanged); spread apart -> up to one budget each, never past
 * TD5RE_TRAFFIC_MP_COVERAGE_MAX cars (24 = 4 humans at HIGH; frame cost). Split screen only
 * (not battle / drag / per-viewport time trial, which size their own pools).
 * TD5RE_TRAFFIC_MP_COVERAGE=0 restores the shared budget. TD5RE-only. */
static int trf_mp_coverage_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        v = td5_env_flag_on("TD5RE_TRAFFIC_MP_COVERAGE");
        TD5_LOG_I(LOG_TAG, "traffic_mp_coverage knob: TD5RE_TRAFFIC_MP_COVERAGE=%d", v);
    }
    return v;
}
/* Q8 multiplier (0x100 = 1 budget) for the split-screen coverage, 0x100 when not applicable. */
static int trf_mp_coverage_q8(void)
{
    int n = g_td5.num_human_players, sp[TD5_MAX_RACER_SLOTS], lo = 0, hi = 0, rear, front, len, cov, q;
    static int s_last_q = 0x100;
    if (n <= 1 || s_trf_per_vp || g_td5.drag_race_enabled || td5_game_battle_mode_active() ||
        !trf_mp_coverage_enabled())
        return 0x100;
    if (n > g_traffic_slot_base) n = g_traffic_slot_base;
    if (n > TD5_MAX_RACER_SLOTS) n = TD5_MAX_RACER_SLOTS;
    trf_dyn_effective_spawn_window(&lo, &hi);
    rear  = trf_rear_keep_spans();
    front = g_td5.ini.traffic_dyn_despawn + hi;
    len   = rear + front;
    if (len <= 0) return 0x100;
    for (int i = 0; i < n; i++) sp[i] = (int)(int16_t)ACTOR_I16(actor_ptr(i), ACTOR_SPAN_NORMALIZED);
    for (int i = 1; i < n; i++) {                       /* insertion sort, n <= 16 */
        int v = sp[i], j = i - 1;
        while (j >= 0 && sp[j] > v) { sp[j + 1] = sp[j]; j--; }
        sp[j + 1] = v;
    }
    cov = len;
    for (int i = 1; i < n; i++) {
        int gap = sp[i] - sp[i - 1];                    /* bubbles overlap when gap < len */
        cov += (gap < len) ? gap : len;
    }
    q = (int)(((long)cov * 0x100) / len);
    if (q < 0x100) q = 0x100;
    if (q > n * 0x100) q = n * 0x100;
    if (q - s_last_q >= 0x40 || s_last_q - q >= 0x40) { /* log on a quarter-budget change only */
        TD5_LOG_I(LOG_TAG, "traffic_mp_coverage: %d humans span[%d..%d] bubble=%d covered=%d -> budget x%.2f",
                  n, sp[0], sp[n - 1], len, cov, q / 256.0);
        s_last_q = q;
    }
    return q;
}

static int trf_dyn_cap(void)
{
    static const int k_cap[5] = { 0, 2, 4, 6, 16 };
    int v = trf_dyn_volume();
    int per;
    if (!trf_dyn_density_enabled()) {
        /* legacy 0..3 caps */
        static const int k_old[4] = { 0, 2, 4, 6 };
        int ov = v > 3 ? 3 : v;
        per = k_old[ov];
    } else {
        per = k_cap[v];
        /* [W7-B DENSITY 2026-09-30] Optional VERY HIGH ceiling, DEFAULT OFF.
         * on_road pins at the cap all race, so raising it is the obvious lever
         * for near-player density -- and it works (cap 18 drove the "no traffic
         * in the 40 spans ahead" rate to 0.0% opening / 0.3% whole race). It is
         * deliberately NOT the shipped fix: the seed-band clamp below reaches
         * 21.2% / 13.2% at the faithful cap of 16, i.e. inside the target with
         * ZERO extra actors, and every extra traffic car costs sim + draw work
         * on a build that already has a 24 FPS investigation open. Left as a
         * knob so density can be traded for frame rate deliberately rather than
         * by accident. 0 = faithful 16; pool holds TD5_MAX_TRAFFIC_SLOTS (64). */
        if (v >= 4) {
            int ov = td5_env_int("TD5RE_TRAFFIC_CAP_VERYHIGH", 0,
                                 0, TD5_MAX_TRAFFIC_SLOTS);
            if (ov > 0) per = ov;
        }
    }
    /* [DRAG TRAFFIC DENSITY 2026-08-19] The drag strip needs a much bigger on-road
     * budget than any circuit. Census over a full drag run showed on_road pinned at
     * exactly the cap (16) at EVERY player position, with 48 of the 64 pool slots
     * permanently idle — so the spawn rate could never exceed the RETIRE rate. That
     * is what "frequency lowers drastically after the opening" actually is: 16 cars
     * arrive together at the start, then new ones only trickle in as old ones retire.
     * Raising the ceiling is the direct lever, and the pool has the room.
     * Drag only, so no other mode's pacing moves. TD5RE_DRAG_TRAFFIC_CAP overrides. */
    if (g_td5.drag_race_enabled) {
        int dc = td5_env_int("TD5RE_DRAG_TRAFFIC_CAP", 32, 2, TD5_MAX_TRAFFIC_SLOTS);
        if (dc > per) per = dc;
    }
    if (per > TD5_MAX_TRAFFIC_SLOTS) per = TD5_MAX_TRAFFIC_SLOTS;
    /* [PER-PLAYER TRAFFIC CAP] scale the per-anchor budget by the number of
     * separate racer clusters, bounded by the pool. */
    if (trf_perplayer_cap_enabled()) {
        long eff = (long)per * trf_dyn_cluster_count();
        long cov = ((long)per * trf_mp_coverage_q8() + 0x80) >> 8;   /* [round Y YE item 2] */
        /* frame cost in N panes: the coverage boost never goes past this many cars (24 = 4 x HIGH) */
        {
            static int s_cov_max = -1;
            if (s_cov_max < 0) s_cov_max = td5_env_int("TD5RE_TRAFFIC_MP_COVERAGE_MAX", 24, 1, TD5_MAX_TRAFFIC_SLOTS);
            if (cov > s_cov_max) cov = s_cov_max;
        }
        if (cov > eff) eff = cov;
        if (eff > TD5_MAX_TRAFFIC_SLOTS) eff = TD5_MAX_TRAFFIC_SLOTS;
        if (eff < per) eff = per;
        return (int)eff;
    }
    return per;
}

/* Volume also paces the spawner: Low is sparse, High busy, Very-High relentless.
 * The period is the gap (ticks @30Hz) between spawn attempts when below the cap;
 * a shorter period refills emptied slots faster, which (with the proximity
 * recycle below) is the main lever that keeps the road consistently full. */
static int trf_dyn_spawn_period(void)
{
    int p = g_td5.ini.traffic_dyn_period;
    int v = trf_dyn_volume();
    if (!trf_dyn_density_enabled()) {
        /* legacy pacing */
        if (v == 1) p *= 2;
        else if (v >= 3) p = (p * 2) / 3;
    } else {
        /* Retuned so the tiers are clearly distinct:
         *   Low      ×2.0   (sparse — a car every few seconds)
         *   Medium   ×1.0   (stock cadence)
         *   High     ×0.5   (busy — refills fast)
         *   VeryHigh ×0.3   (relentless — slots refill almost immediately) */
        if (v == 1)      p = (p * 2);
        else if (v == 2) p = p;
        else if (v == 3) p = (p * 1) / 2;
        else if (v >= 4) p = (p * 3) / 10;
    }
    if (p < 4) p = 4;
    /* +/-50% jitter so spawns don't metronome. */
    return p / 2 + (int)(trf_dyn_rand() % (uint32_t)p);
}

/* [VERY-HIGH REFILL 2026-09-12] Per-tick spawn BURST budget. The cadence below
 * fires at most one spawn per SpawnPeriod tick. That is fine while the road is
 * near the cap, but at VERY HIGH the whole init wave despawns together as the
 * player drives through it (they were all seeded in one ~100-span window near the
 * start), opening a large deficit (up to cap = 16 slots) that a one-per-period
 * trickle cannot refill fast enough -- the road stays thin for many seconds after
 * the opening ("density collapses after the first wave"). Allowing a small burst
 * when a deficit exists re-arms the density in a few periods instead of ~cap
 * periods. Scaled by volume so Low/Medium keep the faithful one-per-period cadence
 * (byte-identical), High refills 2/tick, VeryHigh 4/tick. Each spawned car still
 * FADE_INs over FadeTicks and rolls its own span, so they don't pop in stacked.
 * TD5RE_TRAFFIC_SPAWN_BURST overrides (>0 = explicit; 0 = auto). */
static int trf_dyn_spawn_burst(void)
{
    static int cached = -2;   /* -2 unread; -1 auto; >=1 explicit */
    int b;
    if (cached == -2) {
        cached = td5_env_int("TD5RE_TRAFFIC_SPAWN_BURST", 0, 0, TD5_MAX_TRAFFIC_SLOTS);
        if (cached == 0) cached = -1;   /* 0 = auto */
    }
    if (cached >= 1) return cached;
    if (!trf_dyn_density_enabled()) return 1;   /* legacy: strictly one per period */
    switch (trf_dyn_volume()) {
        case 4:  b = 4; break;   /* VERY HIGH — relentless refill */
        case 3:  b = 2; break;   /* HIGH */
        default: b = 1; break;   /* Low/Medium — unchanged one-per-period */
    }
    return b;
}

/* [PER-VIEWPORT TRAFFIC] Per-viewport on-road cap: a normal per-player density,
 * bounded by the partition size so it never overflows a viewport's slot range. */
static int trf_per_viewport_cap(void)
{
    int c = trf_dyn_cap();
    if (c > s_trf_vp_k) c = s_trf_vp_k;
    if (c < 1) c = 1;
    return c;
}

/* Wrap-aware |span distance| from `span_norm` to the NEAREST local player.
 * Wrapping only applies on circuits (the ring); point-to-point distances are
 * plain differences on the normalized span axis. */
static int trf_dyn_min_player_dist(int span_norm)
{
    /* [PER-PLAYER TRAFFIC CAP] distance to the NEAREST anchor. With the feature
     * on, "anchors" are all active racers (human + AI) so a car near a lone AI
     * still counts as "kept" and that AI retains its bubble; off = humans only. */
    int humans = trf_perplayer_cap_enabled() ? trf_anchor_count()
                                             : g_td5.num_human_players;
    int ring = td5_track_get_ring_length();
    int is_circuit = (g_td5.track_type == TD5_TRACK_CIRCUIT);
    int best = 0x7FFFFFFF;
    int s_lo = 0;
    if (humans < 1) humans = 1;
    if (humans > g_traffic_slot_base) humans = g_traffic_slot_base;
    if (s_trf_scope_slot >= 0) {     /* per-viewport: only this viewport's player */
        s_lo = s_trf_scope_slot;
        humans = s_trf_scope_slot + 1;
    }
    for (int s = s_lo; s < humans; s++) {
        int ps = (int)(int16_t)ACTOR_I16(actor_ptr(s), ACTOR_SPAN_NORMALIZED);
        int d = span_norm - ps;
        if (is_circuit && ring > 0) {
            int half = ring / 2;
            while (d > half)  d -= ring;
            while (d < -half) d += ring;
        }
        if (d < 0) d = -d;
        if (d < best) best = d;
    }
    return best;
}

/* Wrap-aware |span distance| between two normalized spans (circuit ring-aware). */
static int trf_dyn_span_dist(int a, int b)
{
    int ring = td5_track_get_ring_length();
    int is_circuit = (g_td5.track_type == TD5_TRACK_CIRCUIT);
    int d = a - b;
    if (is_circuit && ring > 0) {
        int half = ring / 2;
        while (d > half)  d -= ring;
        while (d < -half) d += ring;
    }
    return d < 0 ? -d : d;
}

/* [item#10 2026-06-15] Count ACTIVE/FADING traffic cars within `radius` spans of
 * `player_span`. Branch-corridor cars (span >= ring) are normalized to their
 * parallel main span first so they count toward whichever player is near that
 * stretch of road. Used to find the human who currently has the least traffic. */
static int trf_dyn_count_traffic_near(int player_span, int radius)
{
    int t_base = g_traffic_slot_base;
    int t_end  = g_active_actor_count;
    int ring   = td5_track_get_ring_length();
    int n = 0;
    if (t_end > t_base + TD5_MAX_TRAFFIC_SLOTS) t_end = t_base + TD5_MAX_TRAFFIC_SLOTS;
    if (t_end > TD5_MAX_TOTAL_ACTORS) t_end = TD5_MAX_TOTAL_ACTORS;
    for (int slot = t_base; slot < t_end; slot++) {
        int sp;
        /* [PER-VIEWPORT TRAFFIC] count only the partition being spawned, so each
         * partition's clump gate behaves identically (ignores other partitions'
         * twins sitting at the same spans). */
        if (s_trf_spawn_partition >= 0 &&
            g_traffic_slot_owner_vp[slot] != s_trf_spawn_partition)
            continue;
        if (s_trf_dyn_state[slot] != TRF_DYN_ACTIVE &&
            s_trf_dyn_state[slot] != TRF_DYN_FADE_IN)
            continue;
        sp = (int)(int16_t)ACTOR_I16(actor_ptr(slot), ACTOR_SPAN_NORMALIZED);
        if (ring > 0 && sp >= ring) {
            int m = td5_track_branch_to_main_span(sp);   /* fold branch -> main */
            if (m >= 0) sp = m;
        }
        if (trf_dyn_span_dist(sp, player_span) <= radius) n++;
    }
    return n;
}

/* [proximity gate 2026-06-18] Stop traffic from spawning in a knot. A fresh
 * spawn is rejected when the stretch of road around the candidate span already
 * holds >= cluster_max ACTIVE/FADING cars within +/- cluster_radius spans (all
 * lanes; branch-corridor cars fold to their parallel main span via
 * trf_dyn_count_traffic_near). This complements the per-lane clearance
 * (traffic_lane_is_clear), which only blocks the SAME lane within a few spans
 * and so let cars pile up across adjacent lanes / nearby spans (user: London
 * reverse ~span 223 spawned a clump). Both knobs are tunable; MAX=0 disables.
 *   TD5RE_TRAFFIC_CLUSTER_SPANS  radius in spans (default 8 = the clearance reach)
 *   TD5RE_TRAFFIC_CLUSTER_MAX    cars allowed in that window before rejecting
 *                                (default auto: 2, or 4 on VERY HIGH so dense
 *                                 modes still fill; 0 = gate off) */
static int trf_dyn_cluster_radius(void)
{
    static int r = -1;
    if (r < 0) {
        const char *e = getenv("TD5RE_TRAFFIC_CLUSTER_SPANS");
        r = e ? atoi(e) : 8;
        if (r < 1) r = 1;
    }
    return r;
}

static int trf_dyn_cluster_max(void)
{
    static int cached = -2;   /* -2 = unread; -1 = auto; >=0 = explicit (0 = off) */
    if (cached == -2) {
        const char *e = getenv("TD5RE_TRAFFIC_CLUSTER_MAX");
        cached = (e && e[0]) ? atoi(e) : -1;
        TD5_LOG_I(LOG_TAG, "traffic_cluster gate: max=%s radius=%d "
                  "(TD5RE_TRAFFIC_CLUSTER_MAX/_SPANS; 0 = off)",
                  (e && e[0]) ? e : "auto", trf_dyn_cluster_radius());
    }
    if (cached >= 0) return cached;
    return (trf_dyn_volume() >= 4) ? 4 : 2;   /* VERY HIGH packs tighter */
}

/* [KEEP-A-LANE-FREE 2026-09-12] On a narrow road (fewer than 3 lanes at the spawn
 * span) never let traffic occupy EVERY lane — a 2-lane road fully walled by cars
 * is unfair and unpassable. When on, a spawn is rejected if placing it would leave
 * no clear lane on that span. Wide roads (>= 3 lanes) are unaffected. Default ON;
 * TD5RE_TRAFFIC_KEEP_LANE=0 restores the old fill-every-lane behaviour for A/B. */
static int trf_keep_lane_free_enabled(void)
{
    static int s = -1;
    if (s < 0) s = td5_env_flag_on("TD5RE_TRAFFIC_KEEP_LANE");
    return s;
}

/* Count lanes on `span` (over [0,lane_count)) that are currently CLEAR of traffic
 * in the local window (traffic_lane_is_clear, forward polarity). Used by the
 * keep-a-lane-free rule so a narrow road always retains a passable lane. */
static int trf_dyn_clear_lane_count(int self_slot, int span, int lane_count)
{
    int clear = 0;
    for (int lane = 0; lane < lane_count; lane++)
        if (traffic_lane_is_clear(self_slot, span, lane, 0))
            clear++;
    return clear;
}

/* [KEEP-A-LANE-FREE RUNTIME 2026-10-03] PORT-ONLY. The 2026-09-12 keep-a-lane-free
 * rule is enforced ONLY in trf_dyn_spawn_in_window, i.e. at the instant a car is
 * placed, against the lane occupancy of its spawn span. It therefore cannot see the
 * wall that FORMS later: two cars that spawned in different lanes at different spans
 * drift abreast through ordinary speed spread, a lane change, or a road narrowing,
 * and from then on they are a rolling roadblock across a 2-lane road. That is why
 * the item reads "better, but not always": the spawn guard did its job (it skipped
 * 22 placements in a 180 s Newcastle run) while the lane-wall sweep still measured
 * 55 fully-occupied 2-lane spans out of 7342 2-lane span observations (0.75%),
 * spread over 28 of the run's 296 sweep samples.
 *
 * [2026-10-03 MEASUREMENT CAVEAT] That 0.75% is NOT a usable A/B metric. Across
 * the 2026-10-03 Newcastle runs it ranged 0.08%-0.50% with the config held fixed,
 * so its run-to-run spread is larger than any effect this rule has. The runtime
 * half below fires (29 yields in a 3750-tick run) but its benefit is UNPROVEN;
 * proving it needs a pinned-traffic harness, not a free race.
 *
 * The runtime half breaks the abreast pair instead of preventing it. On a road with
 * fewer than 3 lanes, when another traffic car sits in the OTHER lane within
 * UNWALL_ABREAST spans, exactly one of the pair yields -- deterministically the
 * HIGHER slot index, so every peer and every replay picks the same car -- by easing
 * its cruise throttle until the pair is staggered by UNWALL_CLEAR spans. Staggering
 * is enough to make the road passable: the player meets the yielder first, moves to
 * the lane the yielder left, and then has a clear run past the leader. The yielder
 * deliberately does NOT change lane (the peer's lane is occupied by definition while
 * abreast, so a merge there would be a collision).
 *
 * Reads only replicated sim state (slot indices, spans, sub-lanes) and uses no RNG,
 * so it is MP-lockstep safe. Shares TD5RE_TRAFFIC_KEEP_LANE with the spawn guard;
 * TD5RE_TRAFFIC_UNWALL=0 disables just this runtime half. */
#define TRF_UNWALL_ABREAST  1    /* |span delta| at or below this == side by side   */
#define TRF_UNWALL_CLEAR    4    /* release once the pair is this far apart         */
#define TRF_UNWALL_SCALE   45    /* yielder cruise, percent, while easing off       */
static uint8_t s_trf_unwall_active[TD5_MAX_TOTAL_ACTORS];

static int trf_unwall_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_UNWALL");
        TD5_LOG_I(LOG_TAG, "traffic_unwall knob: TD5RE_TRAFFIC_UNWALL=%d", s);
    }
    return s;
}

/* 1 when this slot is the designated yielder of an abreast pair that walls a
 * narrow road. Hysteresis: engage at <= ABREAST, release at >= CLEAR. */
static int trf_unwall_should_yield(int slot)
{
    char *self;
    int my_span, my_lane, lane_count, n, i;
    int engaged, closest = 32767;

    if (!trf_keep_lane_free_enabled() || !trf_unwall_enabled()) return 0;
    if (slot < g_traffic_slot_base || slot >= TD5_MAX_TOTAL_ACTORS) return 0;
    if (g_cop_is_cop[slot]) return 0;            /* never slow a cop mid-chase */
    self = actor_ptr(slot);
    if (!self) return 0;

    my_span = (int)ACTOR_I16(self, ACTOR_SPAN_RAW);
    lane_count = td5_track_span_lane_count_at(my_span);
    if (lane_count != 2) { s_trf_unwall_active[slot] = 0; return 0; }
    my_lane = (int)ACTOR_U8(self, ACTOR_SUB_LANE_INDEX);

    /* Nearest peer in the OTHER lane (same lane is a queue, not a wall). */
    n = g_active_actor_count;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    for (i = g_traffic_slot_base; i < n; i++) {
        char *peer;
        int d, peer_lane;
        if (i == slot) continue;
        if (td5_ai_traffic_pair_blocked(slot, i)) continue;
        if (!ai_peer_is_present(i)) continue;
        peer = actor_ptr(i);
        if (!peer) continue;
        peer_lane = (int)ACTOR_U8(peer, ACTOR_SUB_LANE_INDEX);
        if (peer_lane == my_lane) continue;
        if (peer_lane < 0 || peer_lane >= lane_count) continue;
        d = (int)ACTOR_I16(peer, ACTOR_SPAN_RAW) - my_span;
        if (d < 0) d = -d;
        /* Only the HIGHER slot index yields, so the pair never both brake. */
        if (i > slot) continue;
        if (d < closest) closest = d;
    }
    if (closest == 32767) {
        engaged = 0;                              /* no peer we are responsible for */
    } else if (s_trf_unwall_active[slot]) {
        engaged = (closest < TRF_UNWALL_CLEAR);   /* hold until properly staggered */
    } else {
        engaged = (closest <= TRF_UNWALL_ABREAST);
    }
    s_trf_unwall_active[slot] = (uint8_t)engaged;
    if (engaged && (g_ai_frame_counter % 60u) == 0u)
        TD5_LOG_I(LOG_TAG,
                  "traffic_unwall: slot=%d span=%d lane=%d/2 yields (abreast peer %d spans away)",
                  slot, my_span, my_lane, closest);
    return engaged;
}

/* [item#10 2026-06-15] Live-spawn anchor for the consistent-density goal. In a
 * multi-human (split-screen) race the players can spread far apart; anchoring all
 * spawns on the FRONT-MOST human (ai_player_span_lead) leaves the trailing
 * player(s) with little/no nearby traffic. This returns the span of the human who
 * currently has the FEWEST traffic cars within `radius`, tie-breaking toward the
 * TRAILING (lowest-span) player, so fresh spawns are steered to whoever is
 * starved and every human ends up with a comparable amount of traffic. With a
 * single human this is just that human's span (== ai_player_span_lead), so
 * single-player behaviour is unchanged. Gated by the caller on
 * TD5RE_TRAFFIC_DENSITY + num_human_players > 1. */
static int trf_dyn_starved_player_span(int radius)
{
    /* [PER-PLAYER TRAFFIC CAP] steer a fresh spawn to whichever ANCHOR currently
     * has the least nearby traffic. Feature on -> all active racers (human + AI)
     * so AI bubbles get refilled too; off -> humans only (legacy). */
    int humans = trf_perplayer_cap_enabled() ? trf_anchor_count()
                                             : g_td5.num_human_players;
    int best_span;
    int best_cnt;
    if (s_trf_scope_slot >= 0)   /* per-viewport: only this viewport's player */
        return (int)(int16_t)ACTOR_I16(actor_ptr(s_trf_scope_slot), ACTOR_SPAN_NORMALIZED);
    if (humans < 1) humans = 1;
    if (humans > g_traffic_slot_base) humans = g_traffic_slot_base;
    best_span = (int)(int16_t)ACTOR_I16(actor_ptr(0), ACTOR_SPAN_NORMALIZED);
    best_cnt  = trf_dyn_count_traffic_near(best_span, radius);
    for (int s = 1; s < humans; s++) {
        int sp  = (int)(int16_t)ACTOR_I16(actor_ptr(s), ACTOR_SPAN_NORMALIZED);
        int cnt = trf_dyn_count_traffic_near(sp, radius);
        /* Strictly fewer wins; on a tie prefer the TRAILING (lower-span) player so
         * the player who is behind is favoured for fresh traffic. */
        if (cnt < best_cnt || (cnt == best_cnt && sp < best_span)) {
            best_cnt  = cnt;
            best_span = sp;
        }
    }
    return best_span;
}

/* ========================================================================
 * [TRAFFIC BATTLE HWM 2026-08-05] High-water-mark spawn anchoring (battle mode).
 *
 * In TRAFFIC BATTLE, live spawns anchor on each racer's FURTHEST-reached track
 * position (s_trf_battle_hwm), not their current span. A player driving forward
 * has current==mark, so behaviour is unchanged. A player who reverses drops BELOW
 * their mark and (a) is skipped as a spawn anchor and (b) has their window parked
 * ahead of them — so they see no new traffic until they climb back past the mark.
 * This removes the "reverse to keep re-triggering nearby spawns" farm without
 * touching the faithful legacy recycle path (ai_player_span_lead et al.).
 * ======================================================================== */

/* Tolerance (spans of cumulative progress) a racer may sit below its mark before
 * it counts as "reversing/parked" and stops earning traffic. A few spans absorbs
 * the normal jitter from collisions bumping a car slightly backwards. */
static int trf_battle_hwm_slack(void)
{
    return td5_env_int("TD5RE_BATTLE_HWM_SLACK", 6, 0, 100000);
}

/* Fold a racer's cumulative high-water mark back to a placeable [0,ring) span
 * (circuit) or return it directly (P2P, where progress already equals the span).
 * Falls back to the live span if the mark is not yet valid. */
static int trf_battle_hwm_span(int slot)
{
    int hwm, ring;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS)
        return 0;
    hwm  = s_trf_battle_hwm[slot];
    ring = td5_track_get_ring_length();
    if (ring > 0 && ring < 9000) {          /* circuit: unfold to a single-lap span */
        int f = hwm % ring;
        if (f < 0) f += ring;
        return f;
    }
    return hwm;                             /* P2P: progress IS the folded span */
}

/* 1 while racer `slot` is at/near its furthest point (earning traffic); 0 once it
 * has dropped more than the slack below its mark (reversing/parked -> no spawns). */
static int trf_battle_slot_progressing(int slot)
{
    int prog;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 1;
    prog = td5_game_get_slot_progress(slot);
    return (s_trf_battle_hwm[slot] - prog) <= trf_battle_hwm_slack();
}

/* Battle-mode live-spawn anchor span. Picks the anchor player the same way
 * trf_dyn_starved_player_span does (fewest nearby cars; tie -> lower mark), but
 * ONLY among players who are progressing, and returns that player's HIGH-WATER-MARK
 * span. *out_ok is set to 0 when every local racer is reversing/parked, so the
 * caller places no traffic at all this tick. */
static int trf_battle_hwm_anchor_span(int radius, int *out_ok)
{
    int lim = trf_perplayer_cap_enabled() ? trf_anchor_count()
                                           : g_td5.num_human_players;
    int best_slot = -1, best_cnt = 0, s;

    *out_ok = 0;

    if (s_trf_scope_slot >= 0) {            /* per-viewport (split-screen pane) */
        if (!trf_battle_slot_progressing(s_trf_scope_slot)) return 0;
        *out_ok = 1;
        return trf_battle_hwm_span(s_trf_scope_slot);
    }

    if (lim < 1) lim = 1;
    if (lim > g_traffic_slot_base)  lim = g_traffic_slot_base;
    if (lim > TD5_MAX_RACER_SLOTS)  lim = TD5_MAX_RACER_SLOTS;

    for (s = 0; s < lim; s++) {
        int sp, cnt;
        if (!trf_battle_slot_progressing(s)) continue;   /* reversing/parked -> skip */
        sp  = trf_battle_hwm_span(s);
        cnt = trf_dyn_count_traffic_near(sp, radius);
        if (best_slot < 0 || cnt < best_cnt ||
            (cnt == best_cnt && sp < trf_battle_hwm_span(best_slot))) {
            best_slot = s;
            best_cnt  = cnt;
        }
    }
    if (best_slot < 0) return 0;           /* nobody progressing -> no spawn */
    *out_ok = 1;
    return trf_battle_hwm_span(best_slot);
}

/* [TRAFFIC BATTLE HWM] Public read of a racer's cumulative furthest-progress mark
 * (lap*ring+span, lap-aware) or -1 if out of range. Consumed by the physics-layer
 * anti-reverse corrector so it shares this module's single high-water source of
 * truth. Valid while battle traffic is ticking (battle forces dynamic traffic on). */
int td5_ai_traffic_battle_hwm(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return -1;
    return s_trf_battle_hwm[slot];
}

/* [task#8 2026-06-14] A/B knob for spawning ambient traffic on branch corridors
 * (both sides of a fork), not just the main/right route. TD5RE_TRAFFIC_BRANCHES=0
 * restores the prior main-ring-only spawn (TD6 branches stay empty). Default on.
 * Logged once on first read. */
static int trf_dyn_branches_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        /* Default ON: branches are connected drivable roads with route tables, so
         * traffic spawns on and drives them like the main ring. =0 forces all
         * traffic onto the main ring only. */
        s = td5_env_flag_on("TD5RE_TRAFFIC_BRANCHES");
        TD5_LOG_I(LOG_TAG, "traffic_branches knob: TD5RE_TRAFFIC_BRANCHES=%d "
                  "(spawn on branch corridors %s)", s, s ? "ON" : "OFF");
    }
    return s;
}

/* Branch traffic spawning is allowed when the knob is on AND the track has
 * branch corridors (jump table populated). Works for BOTH TD6 city tracks and
 * TD5 tracks (e.g. Moscow) — now that td5_track_normalize_actor_wrap folds a
 * branch car's SPAN_NORMALIZED to its parallel main span on ALL tracks (not
 * just TD6), TD5 branch cars get valid route guidance + despawn distances and
 * drive the corridor like any other car. Previously gated TD6-only, so TD5
 * forks never got branch traffic (user: "traffic not spawning on the right
 * track of a branch"). */
static int trf_dyn_branch_spawn_ok(void)
{
    return trf_dyn_branches_enabled() && td5_track_corridor_count() > 0;
}

/* [#16 cross-traffic 2026-06-17] A/B knob for CROSS-TRAFFIC AT INTERSECTIONS.
 * When a dynamic-traffic car spawns on a TD6 BRANCH corridor (the drivable
 * alternate route taken at a junction), a fraction of those spawns are forced to
 * the OPPOSITE polarity (oncoming) so they drive AGAINST the player's flow
 * through the junction — giving the read of cross-traffic at intersections.
 * DEFAULT ON at a moderate fraction (#16 implemented 2026-06-19). Disable with
 * TD5RE_CROSS_TRAFFIC=0; set an explicit fraction (e.g. 0.5) to tune it.
 *
 * Returns the cross-traffic FRACTION as N/16 (0 = off). When unset it defaults
 * to a believable minority; "1" maps to the default fraction; an explicit
 * decimal sets the fraction directly. Clamped so a minority (never all) of
 * branch spawns are oncoming, keeping a two-way mix rather than a wall of
 * head-on cars. Logged once. */
static int trf_cross_traffic_x16(void)
{
    static int x16 = -2;
    /* [traffic one-way] One-way mode means no oncoming cars at all, including
     * the junction-branch cross-traffic — behaves exactly like
     * TD5RE_CROSS_TRAFFIC=0 (same lockstep-RNG consumption). */
    if (trf_oneway_traffic()) return 0;
    if (x16 == -2) {
        const char *e = getenv("TD5RE_CROSS_TRAFFIC");
        double f;
        if (e && e[0]) {
            f = strtod(e, NULL);                  /* explicit value; "0" disables */
            /* "1" (the common on-switch) means "enabled at the default fraction",
             * NOT 100% oncoming. Any other value is read as the literal fraction. */
            if (f == 1.0) f = 0.5;
        } else {
            f = 0.35;                             /* [#16] default ON: an occasional
                                                   * oncoming car on junction branches */
        }
        if (f < 0.0) f = 0.0;
        if (f > 0.75) f = 0.75;                   /* never more than 3/4 oncoming */
        x16 = (int)(f * 16.0 + 0.5);
        TD5_LOG_I(LOG_TAG, "cross_traffic knob: TD5RE_CROSS_TRAFFIC -> %d/16 "
                  "(oncoming fraction on branch corridors; 0 = off)", x16);
    }
    return x16;
}

/* True when cross-traffic is enabled at all (any non-zero fraction). */
static int trf_cross_traffic_enabled(void)
{
    return trf_cross_traffic_x16() > 0;
}

/* [#18] Width (in spans) of the traffic emergency-brake "proximity gate": a peer
 * this close AHEAD in-lane brakes the car immediately; farther peers are handled by
 * the closing-rate TTC formula. Default 4 (the faithful comment's "within 4 spans").
 * Env TD5RE_TRAFFIC_BRAKE_NEAR. */
static int trf_brake_near_spans(void)
{
    static int s = -1;
    if (s < 0) {
        const char *e = getenv("TD5RE_TRAFFIC_BRAKE_NEAR");
        /* 8 spans (was 4): 4 left too little stopping distance, so cars closed up and
         * OVERLAPPED before the brake took hold; 8 keeps a visible following gap while
         * still far below the old unbounded behaviour (which braked for cars ~30 spans
         * ahead and chain-stopped). The TTC closing-rate formula handles anything
         * beyond this. Env TD5RE_TRAFFIC_BRAKE_NEAR. */
        s = e ? atoi(e) : 8;
        if (s < 1) s = 1;
    }
    return s;
}

/* [round Y YA item 2] TD5RE_TRAFFIC_TTC_GATE (default 1 = the exe): the peer-brake
 * gates of UpdateTrafficRoutePlan read as the original does [CONFIRMED @
 * 0x0043645C-0x0043658A / 0x004365BC-0x004365FE]:
 *   - closing test: no peer brake unless self is faster than the peer along the
 *     route (0x0043646A JLE / 0x004365CA JGE on gActorForwardTrackComponent);
 *   - range: no peer brake when the peer is more than 0x18 spans ahead
 *     (0x00436495 / 0x004365F5);
 *   - speed: the proximity gate, the TTC threshold (speed >> 10) and the TTC
 *     "moving" test use longitudinal_speed (actor+0x314, [EDI+0x4AB41C]), not
 *     the forward track component.
 * 0 = old port gates. Logged once. */
static int trf_ttc_gate_faithful(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_TTC_GATE");
        TD5_LOG_I(LOG_TAG, "traffic_ttc_gate: TD5RE_TRAFFIC_TTC_GATE=%d (1=exe closing test, 0x18 range, longitudinal_speed @ 0x00436561)", s);
    }
    return s;
}

/* [traffic one-way] Make ALL traffic head the SAME direction (down-track). When
 * on, every lane's drive direction is forced forward (polarity 0): no oncoming
 * lanes, no junction cross-traffic, and no 180° heading flip on queue spawns.
 * DEFAULT ON (user: "the orientation should make the traffic all head the same
 * way"). TD5RE_TRAFFIC_ONEWAY=0 restores the authored two-way / cross-traffic. */
static int trf_oneway_traffic(void)
{
    static int s = -1;
    if (s < 0) {
        const char *e = getenv("TD5RE_TRAFFIC_ONEWAY");
        s = (e && e[0]) ? (atoi(e) != 0) : 1;   /* default ON */
        TD5_LOG_I(LOG_TAG, "traffic_oneway knob: TD5RE_TRAFFIC_ONEWAY -> %d "
                  "(1 = all traffic heads down-track; 0 = two-way/cross-traffic)", s);
    }
    return s;
}

/* [traffic pile-up] Hard minimum following gap (in spans). A same-lane peer
 * directly AHEAD within this many spans forces an unconditional brake — even
 * when the SmartAI lane-changer found a clear lane to ease into — because the
 * lane change has a 1-tick latency and easing here would roll the car onto the
 * peer this tick. Guarantees traffic "keeps some distance" instead of stacking
 * nose-to-tail. Default 3; TD5RE_TRAFFIC_MIN_GAP tunes it (>=1). */
static int trf_min_gap_spans(void)
{
    static int s = -1;
    if (s < 0) {
        const char *e = getenv("TD5RE_TRAFFIC_MIN_GAP");
        s = e ? atoi(e) : 3;
        if (s < 1) s = 1;
    }
    return s;
}

/* [task#13 2026-06-14] Spawn-distance multiplier (×16 fixed-point). The per-tick
 * spawner places traffic [SpawnAheadMin..SpawnAheadMax] spans ahead of the race
 * leader; the stock 25..50 window pops cars in close to the player. This knob
 * scales that window so traffic appears further away. TD5RE_TRAFFIC_SPAWN_DIST is
 * a decimal multiplier (e.g. "2.0"); "0" restores the stock 1.0x window. Default
 * 2.0x. Clamped 1.0x..6.0x. Logged once. */
static int trf_dyn_spawn_dist_x16(void)
{
    static int x16 = -1;
    if (x16 < 0) {
        const char *e = getenv("TD5RE_TRAFFIC_SPAWN_DIST");
        double m;
        if (e && e[0] == '0' && e[1] == '\0') {
            m = 1.0;                         /* explicit "0" = stock window */
        } else if (e && e[0]) {
            m = strtod(e, NULL);
            if (m < 1.0) m = 1.0;            /* never shrink below stock */
        } else {
            m = 2.0;                         /* default: twice as far away */
        }
        if (m > 6.0) m = 6.0;
        x16 = (int)(m * 16.0 + 0.5);
        TD5_LOG_I(LOG_TAG, "traffic_spawn_dist knob: TD5RE_TRAFFIC_SPAWN_DIST x%d/16 "
                  "(spawn window scaled %d%%)", x16, (x16 * 100) / 16);
    }
    return x16;
}

/* [traffic-front-despawn 2026-06-24] Minimum forward-keep distance, in spans. A
 * traffic car must NEVER fade out while it could still be on-screen AHEAD of a
 * human — that is the "traffic disappears right in front of me instead of far
 * away after I passed them" report. The forward despawn bounds (ahead-of-leader
 * and far-from-all) are normally despawn + eff_hi (default 65 + 100 = 165 spans,
 * comfortably past the ~88-128-span actor render cull). But on SHORT tracks
 * eff_hi is capped at ring/3 (see trf_dyn_effective_spawn_window), which can pull
 * that bound BELOW the render distance so a car fades while still visible ahead —
 * worst in split-screen, where the players spread apart and the far-from-all test
 * (min distance to ANY human) becomes the active despawn condition. This floor
 * keeps the forward-keep distance past the render cull on every track. The
 * rear/"behind" despawn is left untouched (a car retiring far behind after you've
 * passed it is the intended, wanted behaviour). Default 150 spans (render cull +
 * margin); TD5RE_TRAFFIC_FRONT_KEEP overrides (>=0; 0 disables the floor). */
static int trf_dyn_front_keep_floor(void)
{
    static int s = -1;
    if (s < 0) {
        const char *e = getenv("TD5RE_TRAFFIC_FRONT_KEEP");
        if (e && e[0]) {
            s = atoi(e);            /* explicit override always wins */
        } else {
            /* [traffic-view-dist 2026-06-29] Default tracks the extended actor
             * render cull (td5_render reads TD5RE_TRAFFIC_VIEW_DIST, default 1.6x)
             * so a car always fades out BEYOND the visible window, never on-screen.
             * Faithful single-screen max render = 128 spans * view-dist mult; keep
             * +24 spans of margin above that. Was a fixed 150. Reading the same env
             * var here (not a cross-module call) keeps the two in lockstep. */
            const char *ev = getenv("TD5RE_TRAFFIC_VIEW_DIST");
            float vm = (ev && ev[0]) ? (float)atof(ev) : 1.6f;
            if (vm < 1.0f) vm = 1.0f;
            if (vm > 2.5f) vm = 2.5f;
            s = (int)(128.0f * vm + 0.5f) + 24;
            if (s < 150) s = 150;   /* never below the prior faithful floor */
        }
        if (s < 0) s = 0;
        TD5_LOG_I(LOG_TAG, "traffic_front_keep floor: %d spans "
                  "(cars stay until this far ahead of every human)", s);
    }
    return s;
}

/* Effective per-tick spawn window after the distance scale, clamped so it never
 * grows past a safe fraction of the ring (a window wider than ~1/3 of the loop
 * would wrap onto the player from behind and could starve placement). Returns the
 * scaled [*lo, *hi]; the despawn cleanup bound below uses the same *hi so a car
 * spawned far ahead is not immediately faded out. */
static void trf_dyn_effective_spawn_window(int *lo, int *hi)
{
    int base_lo = g_td5.ini.traffic_dyn_spawn_min;
    int base_hi = g_td5.ini.traffic_dyn_spawn_max;
    int s16 = trf_dyn_spawn_dist_x16();
    int elo = (int)(((int64_t)base_lo * s16) >> 4);
    int ehi = (int)(((int64_t)base_hi * s16) >> 4);
    int ring = td5_track_get_ring_length();
    if (elo < base_lo) elo = base_lo;       /* never closer than stock min */
    /* [task#12 2026-06-15] Busy tiers also fill the NEAR road. _SPAWN_DIST scales
     * the FAR edge so cars appear in the distance; on HIGH/VERY HIGH we pull the
     * NEAR edge back down to (near) the stock min so the window spans near→far and
     * the six slots cover the whole stretch instead of clustering at one distance.
     * Low/Medium keep the _SPAWN_DIST window unchanged. */
    if (trf_dyn_density_enabled()) {
        int v = trf_dyn_volume();
        if (v >= 4)      elo = base_lo;              /* Very-High: from the stock min */
        else if (v == 3) elo = (elo + base_lo) / 2; /* High: halfway back toward min */
        if (elo < base_lo) elo = base_lo;
    }
    if (ehi < elo + 1) ehi = elo + 1;
    if (ring > 0) {
        /* Keep the FAR edge within ~1/3 of the ring so the spawn point stays
         * genuinely ahead and there is always placeable road. The NEAR edge
         * follows it down (but never below the stock min) so the window stays a
         * valid [lo<hi] range on small loops. */
        int cap = ring / 3;
        if (cap < base_hi) cap = base_hi;   /* tiny rings: never below stock */
        if (ehi > cap) ehi = cap;
        if (elo > ehi - 1) elo = (ehi - 1 > base_lo) ? ehi - 1 : base_lo;
        if (ehi < elo + 1) ehi = elo + 1;
    }
    if (lo) *lo = elo;
    if (hi) *hi = ehi;
}

/* Place `slot` at (span, lane, polarity) on the canonical main ring.
 * Same placement chain as the faithful recycle LEFT branch
 * [CONFIRMED @ 0x004354B5-0x004356CE + shared zero block LAB_0043588D]. */
/* [TRAFFIC FORK CHOICE 2026-09-29] Per-car fork decision: the fork span it was
 * rolled for (-1 = none) and whether it takes the branch. Reset on every spawn. */
static int16_t s_fork_choice_span[TD5_MAX_TOTAL_ACTORS];
static uint8_t s_fork_choice_br[TD5_MAX_TOTAL_ACTORS];
static int     s_fork_choice_init = 0;

/* [MERGE LANE HOLD 2026-10-04] ticks left during which a just-merged traffic car
 * keeps the lane the fork/corridor exit put it in (armed in
 * td5_ai_update_traffic_route_plan). 0 = free to re-choose. */
static uint16_t s_trf_merge_hold[TD5_MAX_TOTAL_ACTORS];

static int trf_merge_hold_ticks(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_int("TD5RE_TRAFFIC_MERGE_HOLD", 45, 0, 600);
        TD5_LOG_I(LOG_TAG, "traffic_merge_hold knob: TD5RE_TRAFFIC_MERGE_HOLD=%d", s);
    }
    return s;
}

static int trf_branch_pct(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_int("TD5RE_TRAFFIC_BRANCH_PCT", 50, 0, 100);
        TD5_LOG_I(LOG_TAG, "traffic_fork_choice: TD5RE_TRAFFIC_BRANCH_PCT=%d", s);
    }
    return s;
}

static void trf_fork_choice_reset(int slot)
{
    if (!s_fork_choice_init) {
        for (int i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) s_fork_choice_span[i] = -1;
        s_fork_choice_init = 1;
    }
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        s_fork_choice_span[slot] = -1;
        /* [MERGE LANE HOLD 2026-10-04] a recycled slot must not inherit the
         * previous car's merge settle window. */
        s_trf_merge_hold[slot] = 0;
    }
}

static void trf_dyn_place(int slot, int span, int lane, int polarity)
{
    trf_fork_choice_reset(slot);
    char    *a  = actor_ptr(slot);
    int32_t *rs = route_state(slot);
    uint8_t *rsb = (uint8_t *)rs;

    rs[RS_ROUTE_DIRECTION_POLARITY] = polarity ? 1 : 0;
    *(int32_t *)(rsb + 0x68) = slot * 4 + 0x10;   /* DAT_004afbc8 mirror */
    rs[RS_ROUTE_TABLE_SELECTOR] = 0;

    ACTOR_I16(a, ACTOR_SPAN_RAW)      = (int16_t)span;
    ACTOR_U8(a, ACTOR_SUB_LANE_INDEX) = (uint8_t)lane;

    td5_track_init_actor_segment_placement(
        (int16_t *)(a + ACTOR_SPAN_RAW),
        (int32_t *)(a + ACTOR_WORLD_POS_X));
    td5_track_compute_heading_traffic((TD5_Actor *)a);
    if (polarity)
        ACTOR_I32(a, ACTOR_YAW_ACCUM) += 0x80000;  /* oncoming: 180 deg flip */
    td5_physics_reset_actor_state((TD5_Actor *)a);
    td5_ai_seed_actor_track_progress_offset(slot);
    td5_track_normalize_actor_wrap((TD5_Actor *)a);

    /* [W7 FORK-EXIT DESPAWN FIX 2026-09-29] A car placed on a BRANCH CORRIDOR
     * vanishes a second or two after it merges back onto the main road. Measured
     * on Moscow (ring 2789, VERY HIGH, 150 s): 226/226 corridor placements left the
     * span ACCUMULATOR pointing at the corridor index, and the cars that survived
     * to the merge warped 636 spans in one tick and were faded out:
     *   traffic_span_warp: prev=953 now=317 jump=636 raw=954 acc=3106 ring=2789
     *
     * Mechanism. td5_track_init_actor_segment_placement (byte-faithful @0x00445F10)
     * seeds +0x84 (span_accumulated) AND +0x86 (span_high_water) from +0x80, so a
     * corridor placement writes the RAW corridor index (3106) into both. While the
     * car is inside the corridor this is invisible: td5_track_normalize_actor_wrap
     * takes its branch arm and publishes +0x82 = branch_to_main(+0x80) every tick,
     * a sane main-road span. The instant the walker steps the car back onto the
     * main ring (+0x80 <= ring) that arm stops applying and the faithful modulo
     * arm takes over: +0x82 = +0x84 % ring = 3106 % 2789 = 317. min_player_dist
     * then reads hundreds of spans and the despawn pass retires a perfectly
     * healthy car in the player's mirror.
     *
     * Fix: at placement time, fold the corridor index to its parallel MAIN span in
     * the accumulator too, so the two agree from the first tick and the merge is
     * continuous. td5_track_resolve_actor_segment_boundary (0x00443FF0, the
     * original's own recycle-path resolver) does exactly that for +0x82/+0x84 --
     * same jump-table scan and same `raw + (anchor - low)` arithmetic that
     * branch_to_main uses to publish +0x82 each tick, so the two bases match by
     * construction. It does NOT touch +0x86, which init placement also left on the
     * corridor index, so mirror it here (traffic's high-water only feeds race-order
     * sorting, but leaving it 300+ spans off is the same latent inconsistency).
     * Main-road placements are untouched -- the resolver's `raw <= ring` arm would
     * write the same values init placement already wrote, and we skip it anyway.
     * TD5RE_TRAFFIC_CORRIDOR_ACCUM=0 restores the old behaviour for A/B. */
    {
        int ring = td5_track_get_ring_length();
        if (ring > 0 && span > ring && trf_corridor_accum_fix_enabled() &&
            &td5_track_resolve_actor_segment_boundary != NULL) {
            td5_track_resolve_actor_segment_boundary((TD5_Actor *)a);
            ACTOR_I16(a, ACTOR_SPAN_HIGH_WATER) = ACTOR_I16(a, ACTOR_SPAN_ACCUM);
        }
    }

    /* Shared post-placement state zero (mirrors recycle LAB_0043588D). */
    ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED) = 0;
    ACTOR_I32(a, ACTOR_STEERING_CMD)       = 0;
    ACTOR_U8 (a, ACTOR_VEHICLE_MODE)       = 0;
    ACTOR_I32(a, ACTOR_ROLL_ACCUM)         = 0;
    ACTOR_I32(a, ACTOR_PITCH_ACCUM)        = 0;
    ACTOR_I32(a, ACTOR_ANG_VEL_ROLL)       = 0;
    ACTOR_I32(a, ACTOR_ANG_VEL_YAW)        = 0;
    ACTOR_I32(a, ACTOR_ANG_VEL_PITCH)      = 0;
    ACTOR_I32(a, ACTOR_LIN_VEL_X)          = 0;
    ACTOR_I32(a, ACTOR_LIN_VEL_Y)          = 0;
    ACTOR_I32(a, ACTOR_LIN_VEL_Z)          = 0;
    ACTOR_I16(a, ACTOR_FRAME_COUNTER)      = 0;
    *(int32_t *)(rsb + 0x88) = 0;
    *(int32_t *)(rsb + 0xF0) = 0;
    *(int32_t *)(rsb + 0x7C) = -1;
    rs[RS_RECOVERY_STAGE]   = 0;
    rs[RS_ENCOUNTER_HANDLE] = -1;
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        g_traffic_recovery_stage[slot] = 0;
        s_traffic_stuck_frames[slot]   = 0;
        s_traffic_lane_bias[slot]      = 0;
        s_traffic_stall_frames[slot]   = 0;
        s_traffic_escape_ticks[slot]   = 0;
        s_traffic_escape_side[slot]    = 0;
        /* [R3-10] clear anti-pileup progress/lane-commit state on (re)placement */
        s_traffic_lowprog[slot]         = 0;
        s_traffic_lowprog_latch[slot]   = 0;
        s_traffic_prog_window[slot]     = 0;
        s_traffic_escape_cooldown[slot] = 0;
        s_traffic_escape_lane[slot]     = 0;
        s_traffic_escape_lane_ttl[slot] = 0;
        /* [#1 WRECK 2026-06-21] A (re)placed slot is a FRESH car — clear any stale
         * broken-down/wreck state so a recycled wreck slot does NOT spawn already
         * wrecked (anchored + smoking). The legacy recycle path clears this
         * (td5_ai_recycle_traffic_actor, ~6479); the dynamic spawner missed it,
         * which is the "lots of cars spawning wrecked" the user saw. (My
         * s_wreck_push_ticks in td5_physics.c is only read while broken_down is
         * set, so clearing the flag here makes any stale slide-window inert too.) */
        g_actor_broken_down[slot]  = 0;
        g_actor_broken_ticks[slot] = 0;
        /* [W7 DIAG] fresh car -> no previous-tick span sample (0 = none). */
        s_trf_prev_span_norm[slot] = 0;
        s_trf_prev_in_corr[slot]   = 0;
    }
}

/* [RIGHT-BRANCH TRAFFIC FIX 2026-06-21] Keep traffic on a fork's branch road.
 * Two failure modes (verified via the traffic_dev trace on Moscow: ring=2789,
 * 11 forks) peg traffic steering to ±0x18000 and fishtail it into the walls:
 *   A) span_norm lags span_raw on a branch, so the norm-based remap target
 *      stays at the car's OWN span and flips behind it -> ~180deg error.
 *   B) at a branch end the target lands on an ORPHAN boundary span (the dead
 *      spans between the main road and the branch dst ranges, e.g. ring_length)
 *      whose lane geometry is garbage -> the target is ~285000 units away.
 * Default ON; TD5RE_BRANCH_TRAFFIC_FIX=0 restores the old behaviour for A/B. */
static int branch_traffic_fix_enabled(void) {
    static int s = -1;
    if (s < 0) { s = td5_env_flag_on("TD5RE_BRANCH_TRAFFIC_FIX"); }
    return s;
}

/* [task#18 2026-06-12] TD6 drivable lane band from the route tables.
 * On wide TD6 city strips only the CENTRAL lanes are paved road; the outer
 * lanes are sidewalk. The strip lane bitmask does NOT mark them (London's is
 * all zero), so td5_track_surface_is_slow can't gate them and traffic happily
 * drives on the pavement. The route tables DO encode the road: LEFT.TRK's lane
 * byte is the left racing line and RIGHT.TRK's the right line, each a lateral
 * position 0..255 across the full rail-to-rail width. Convert both to lane
 * indices -> the drivable band [lo,hi]; clamp traffic into it so cars keep off
 * the kerb. Native TD5 (g_active_td6_level==0) is untouched — the whole width
 * is road there. Branch-region spans (>= ring) have no route coverage, so the
 * helper returns 0 and the caller leaves the lane unclamped. Returns 1 when a
 * band narrower than the full lane range was derived.
 * `route_span` is a normalized (main-ring) span index == the route-table row. */
static int td5_ai_td6_drivable_band(int route_span, int lane_count,
                                    int *out_lo, int *out_hi)
{
    int lo = 0, hi = (lane_count > 0) ? lane_count - 1 : 0;
    if (out_lo) *out_lo = lo;
    if (out_hi) *out_hi = hi;
    if (g_active_td6_level <= 0 || lane_count <= 2 || route_span < 0)
        return 0;
    {
        /* [#18 2026-06-16] BRANCH corridors have no route-table coverage. Derive the
         * band straight from the SURFACE GRID: the contiguous road-class lanes about
         * the centre (excludes the sidewalk/verge edge lanes that surface_is_slow
         * misses). This keeps branch traffic on the actual two-way road — both
         * directions, off the kerb — instead of the median-only or full-width
         * heuristics. Falls through to the central-half fallback if the grid is flat. */
        int ringL = td5_track_get_ring_length();
        if (ringL > 0 && route_span >= ringL) {
            int rl, rh;
            if (td5_track_td6_road_band(route_span, lane_count, &rl, &rh)) {
                if (out_lo) *out_lo = rl;
                if (out_hi) *out_hi = rh;
                return 1;
            }
            /* grid is flat (no distinct kerb) -> central half keeps cars centred */
            {
                int m = lane_count / 4;
                lo = m; hi = lane_count - 1 - m;
                if (hi < lo) hi = lo;
                if (out_lo) *out_lo = lo;
                if (out_hi) *out_hi = hi;
                return (lo > 0 || hi < lane_count - 1);
            }
        }
    }
    {
        const uint8_t *lt = g_route_tables[0];
        const uint8_t *rt = g_route_tables[1];
        size_t idx = (size_t)(unsigned)route_span * 3u;
        int lb, rb;
        if (!lt || !rt ||
            idx >= g_route_table_sizes[0] || idx >= g_route_table_sizes[1]) {
            /* [task#20 2026-06-13] BRANCH / no-route-coverage span: the route table
             * only covers the main ring, so branch corridors (and the wide fork
             * spans) had NO band -> traffic wandered into the plaza/gate walls
             * (user: traffic "crash into walls and zig-zag" on branches). Fall back
             * to the CENTRAL HALF of the road, which is the drivable band the TD6
             * surface grid encodes (London row = [7,7,1,1,1,1,7,7] = central 4/8 =
             * road, outer = sidewalk). Keeps branch traffic on the corridor road. */
            int m = lane_count / 4;
            lo = m;
            hi = lane_count - 1 - m;
            if (hi < lo) hi = lo;
            if (out_lo) *out_lo = lo;
            if (out_hi) *out_hi = hi;
            return (lo > 0 || hi < lane_count - 1);
        }
        lb = (int)lt[idx];
        rb = (int)rt[idx];
        if (lb > rb) { int t = lb; lb = rb; rb = t; }
        lo = (lb * lane_count) / 256;
        hi = (rb * lane_count) / 256;
        if (lo < 0) lo = 0;
        if (hi > lane_count - 1) hi = lane_count - 1;
        if (hi < lo) hi = lo;
        /* [#18 2026-06-16] Intersect with the surface road-band so the route band
         * never includes a sidewalk-class edge lane (kerb is full-grip, so the
         * slow-lane filter misses it). Only tightens, never widens. */
        {
            int rl, rh;
            if (td5_track_td6_road_band(route_span, lane_count, &rl, &rh)) {
                if (lo < rl) lo = rl;
                if (hi > rh) hi = rh;
                if (hi < lo) hi = lo;
            }
        }
    }
    if (out_lo) *out_lo = lo;
    if (out_hi) *out_hi = hi;
    return (lo > 0 || hi < lane_count - 1);
}

/* Pick a random clear, non-slow lane on `span`; the drive direction is the
 * LANE's direction (learned from TRAFFIC.BUS / side heuristic), written to
 * *out_polarity. -1 when nothing qualifies.
 *
 * "Non-slow" is a HARD filter only when the span actually has a fast/slow
 * MIX (a shoulder next to asphalt — the user rule targets shoulders). When
 * EVERY lane is slow-flagged the whole road surface is alternate (e.g.
 * Moscow's cobblestone district sets the 0x10 alternate-surface bit on all
 * lanes) and refusing it starves the spawner for the entire stretch — there,
 * any clear lane qualifies.
 *
 * [#16 cross-traffic 2026-06-17] `desired_pol` is a direction HINT: -1 = use
 * each lane's natural direction (the original behaviour); 0/1 = prefer to spawn
 * a car driving in that polarity (1 = oncoming, against the player's forward
 * flow). When a hint is given we try the matching-direction lanes first AND
 * validate clearance in that requested direction (the clearance test is
 * direction-dependent — see traffic_lane_is_clear), then fall back to the
 * natural-direction pass so a hinted spawn is never starved. */
/* [AUTHORED LANES 2026-10-04] see s_trf_authored_lanes. Default ON;
 * TD5RE_TRAFFIC_AUTHORED_LANES=0 restores the uniform lane roll. */
static int trf_authored_lanes_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_AUTHORED_LANES");
        TD5_LOG_I(LOG_TAG, "traffic_authored_lanes knob: TD5RE_TRAFFIC_AUTHORED_LANES=%d", s);
    }
    return s;
}

/* How far along the track an authored record still speaks for a span. Moscow's
 * records sit ~31 spans apart, so 160 spans normally catches several on the same
 * stretch of road without reaching around a corner into a different one. */
static int trf_authored_window(void)
{
    static int s = -1;
    if (s < 0) s = td5_env_int("TD5RE_TRAFFIC_AUTHORED_WINDOW", 160, 0, 4000);
    return s;
}

/* Union of the sub-lanes authored by records NEAR `span` that carry the same
 * direction and sit on a span with the same lane count. 0 = no local evidence. */
static uint16_t trf_authored_mask_near(int span, int lane_count, int pol)
{
    uint16_t m = 0;
    int w = trf_authored_window();
    if (w <= 0) return 0;
    for (int i = 0; i < s_trf_auth_count; i++) {
        int d;
        if ((int)s_trf_auth_pol[i] != (pol & 1)) continue;
        d = (int)s_trf_auth_span[i] - span;
        if (d < 0) d = -d;
        if (d > w) continue;
        if (td5_track_span_lane_count_at((int)s_trf_auth_span[i]) != lane_count) continue;
        if (s_trf_auth_lane[i] < TRF_DYN_MAX_LANES)
            m |= (uint16_t)(1u << s_trf_auth_lane[i]);
    }
    return m;
}

/* 1 = the shipped TRAFFIC.BUS uses sub-lane `lane` on this part of the road for
 * this direction. Local (nearby) evidence wins; the whole-track mask is the
 * fallback; permissive (1) when there is no evidence at all, so a track without
 * a queue behaves exactly as before. */
static int trf_lane_is_authored(int span, int lane_count, int pol, int lane)
{
    uint16_t mask;
    if (lane_count < 1 || lane_count > TRF_DYN_MAX_LANES) return 1;
    if (lane < 0 || lane >= TRF_DYN_MAX_LANES) return 1;
    mask = trf_authored_mask_near(span, lane_count, pol);
    if (!mask) mask = s_trf_authored_lanes[lane_count][pol & 1];
    if (!mask) return 1;                      /* nothing authored -> no opinion */
    return (mask & (uint16_t)(1u << lane)) ? 1 : 0;
}

int td5_ai_traffic_lane_is_authored(int span, int lane_count, int pol, int lane)
{
    if (!trf_authored_lanes_enabled()) return 1;
    return trf_lane_is_authored(span, lane_count, pol, lane);
}

static int trf_dyn_pick_lane_dir(int slot, int span, int lane_count,
                                 int desired_pol, int *out_polarity)
{
    int start = (lane_count > 1) ? (int)(trf_dyn_rand() % (uint32_t)lane_count) : 0;
    int any_fast = 0;
    int band_lo = 0, band_hi = lane_count - 1;
    int pass;
    /* [task#18] TD6: confine spawns to the paved central band (route tables). */
    td5_ai_td6_drivable_band(span, lane_count, &band_lo, &band_hi);
    for (int lane = 0; lane < lane_count; lane++) {
        if (!td5_track_surface_is_slow(td5_track_get_span_lane_surface(span, lane))) {
            any_fast = 1;
            break;
        }
    }
    /* [AUTHORED LANES 2026-10-04] round 0 considers ONLY the sub-lanes the
     * shipped TRAFFIC.BUS actually uses for this (lane_count, direction); round 1
     * is the old unrestricted search, so a spawn is never starved and tracks with
     * no queue are unaffected. */
    for (int authored_only = trf_authored_lanes_enabled() ? 1 : 0;
         authored_only >= 0; authored_only--) {
        /* Pass 0 honours `desired_pol` (skipped when no hint); pass 1 is the
         * original natural-direction fallback. */
        for (pass = (desired_pol >= 0) ? 0 : 1; pass <= 1; pass++) {
            for (int k = 0; k < lane_count; k++) {
                int lane = (start + k) % lane_count;
                int nat  = trf_dyn_lane_direction_at(span, lane_count, lane);
                int pol  = (pass == 0) ? (desired_pol & 1) : nat;
                if (lane < band_lo || lane > band_hi)
                    continue;   /* [task#18] outside the drivable band = sidewalk */
                if (authored_only && !trf_lane_is_authored(span, lane_count, pol, lane))
                    continue;   /* designers never put traffic in this lane */
                if (any_fast &&
                    td5_track_surface_is_slow(td5_track_get_span_lane_surface(span, lane)))
                    continue;   /* user rule: never spawn on a slow (shoulder) lane */
                if (!traffic_lane_is_clear(slot, span, lane, pol))
                    continue;
                *out_polarity = pol;
                return lane;
            }
        }
    }
    return -1;
}
/* NOTE: the previous wrapper `trf_dyn_pick_lane(slot,span,lane_count,out)` was a
 * thin alias for `trf_dyn_pick_lane_dir(..., -1, ...)`; it had a single call site
 * which now passes the cross-traffic hint directly, so the alias was removed to
 * avoid an unused-static warning. Pass desired_pol = -1 for the old behaviour. */

/* [task#8] Branch-corridor enumeration helpers (defined in td5_track.c). Declared
 * in-file (not the shared header) per the same convention as the externs above. */

/* [item#9 2026-06-15] Deliberately pick a MAIN-ring span (within [win_lo..win_hi]
 * ahead of the anchor `ps`) that is PARALLELED by an active branch corridor, so a
 * subsequent branch retarget reliably lands a car on a fork. The earlier branch
 * code only retargeted when the randomly-rolled main span happened to sit inside
 * a fork window (statistically rare with only a few short fork windows on the
 * ring), so branch corridors stayed nearly empty (user: "traffic is still not
 * spawning on the right track of branches"). Returning a main span that is KNOWN
 * to have a branch lets the spawner run its normal edge / start-clearance /
 * per-player-proximity checks against that main span (exactly as for any main-road
 * spawn) and then map it to the branch span — every existing safety check still
 * applies, and a fork is hit on demand instead of by luck. Returns a ring-relative
 * main span, or -1 if no corridor overlaps the forward window. */
static int trf_dyn_pick_branch_main_span(int ps, int win_lo, int win_hi)
{
    int ring = td5_track_get_ring_length();
    int is_circuit = (g_td5.track_type == TD5_TRACK_CIRCUIT);
    int ncorr = td5_track_corridor_count();
    int q_lo[64], q_hi[64];
    int nq = 0;
    int wlo = ps + win_lo;
    int whi = ps + win_hi;
    if (ncorr <= 0) return -1;
    if (ncorr > 64) ncorr = 64;

    for (int i = 0; i < ncorr; i++) {
        int b_lo, b_hi, m_lo, m_hi;
        int lo, hi;
        if (!td5_track_corridor_info(i, &b_lo, &b_hi, &m_lo, &m_hi)) continue;
        if (b_lo < ring) continue;              /* not a displaced corridor */
        lo = m_lo; hi = m_hi;
        if (is_circuit && ring > 0) {
            /* shift the corridor's parallel-main range onto the window's arc so a
             * corridor that straddles the lap seam still qualifies */
            while (hi < wlo) lo += ring, hi += ring;
            while (lo > whi) lo -= ring, hi -= ring;
        }
        if (hi < wlo || lo > whi) continue;     /* no overlap with the window */
        if (lo < wlo) lo = wlo;                  /* clamp to the window */
        if (hi > whi) hi = whi;
        if (hi < lo) continue;
        q_lo[nq] = lo; q_hi[nq] = hi; nq++;
    }
    if (nq <= 0) return -1;
    {
        int pick = (int)(trf_dyn_rand() % (uint32_t)nq);
        int m = q_lo[pick] + (int)(trf_dyn_rand() % (uint32_t)(q_hi[pick] - q_lo[pick] + 1));
        if (is_circuit && ring > 0) {
            m %= ring;
            if (m < 0) m += ring;
        }
        return m;
    }
}

/* Try to place `slot` at a random span [win_lo..win_hi] ahead of `anchor`
 * (-1 = the live RACE LEADER, any racer slot, human or AI — user rule:
 * traffic appears in front of 1st place, and only retires once the TRAILING
 * human has passed it; AI racers never retire traffic). Race-init seeding
 * passes the START-LINE span explicitly because at init time the grid is not
 * placed yet and every actor's span still reads 0 — anchoring on the live
 * "leader" there scattered seeds around the lap line, ignoring the
 * start-clearance zone on circuits (the Scotland race-start bug).
 * Returns 1 on success. */

static int trf_lookahead_mode(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_int("TD5RE_TRAFFIC_LOOKAHEAD", 2, 0, 2);
        TD5_LOG_I(LOG_TAG, "traffic_lookahead knob: TD5RE_TRAFFIC_LOOKAHEAD=%d", s);
    }
    return s;
}

static int trf_merge_realign_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_int("TD5RE_TRAFFIC_MERGE_REALIGN", 0, 0, 1);
        TD5_LOG_I(LOG_TAG, "traffic_merge_realign knob: TD5RE_TRAFFIC_MERGE_REALIGN=%d", s);
    }
    return s;
}

/* [TRAFFIC WALL RAY 2026-09-29] A/B knob: TD5RE_TRAFFIC_WALL_RAY=0 stops traffic
 * from braking on the smart front-ray wall test (default on = old behaviour). */
static int trf_wall_ray_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_WALL_RAY");
        TD5_LOG_I(LOG_TAG, "traffic_wall_ray knob: TD5RE_TRAFFIC_WALL_RAY=%d", s);
    }
    return s;
}

/* [TRAFFIC LANE BASE 2026-09-29] A/B knob for the lane-base-aware primary target
 * (see the target_sub_lane site). Default on. */
static int trf_lane_base_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_LANE_BASE");
        TD5_LOG_I(LOG_TAG, "traffic_lane_base knob: TD5RE_TRAFFIC_LANE_BASE=%d", s);
    }
    return s;
}

/* [TRAFFIC WALL RAY MIN SPEED 2026-09-29] The front-ray wall brake only fires
 * above this longitudinal speed, the same 0x4000 gate the racers use
 * (td5_ai.c RAY BRAIN "aimed at a wall while moving"). The rays are cast along
 * the ROUTE span direction, not the car heading, so a car sitting before a bend
 * sees the outer rail inside 1.1 span lengths forever: with no speed gate it
 * braked to v=0 and stayed there until the 90-tick FORCE-reset (Newcastle fork A
 * spawn band, span 57: 26 wall-ray hits = 26 unsticks per 120 s run).
 * TD5RE_TRAFFIC_WALL_RAY_MINSPEED=0 restores the ungated brake. */
static int trf_wall_ray_min_speed(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_int("TD5RE_TRAFFIC_WALL_RAY_MINSPEED", 0x4000, 0, 0x100000);
        TD5_LOG_I(LOG_TAG, "traffic_wall_ray knob: TD5RE_TRAFFIC_WALL_RAY_MINSPEED=%d", s);
    }
    return s;
}

/* [TRAFFIC LANE TAPER 2026-09-29] A/B knob: TD5RE_TRAFFIC_TAPER=0 disables the
 * lane-end lookahead (default on). */
static int trf_taper_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TRAFFIC_TAPER");
        TD5_LOG_I(LOG_TAG, "traffic_taper knob: TD5RE_TRAFFIC_TAPER=%d", s);
    }
    return s;
}

/* [TAPER ON BRANCHES 2026-10-03] A/B knob, DEFAULT OFF -- measured a REGRESSION.
 * The hypothesis was that running the lane taper on branch corridors would stop
 * cars aiming at a lane that ends (Newcastle fork-B 741-744). Measured on
 * Newcastle at TRAFFIC VERY HIGH, 3 baseline runs vs 2 taper runs, stuck episodes
 * per 1000 sim ticks: baseline 11.9 / 8.2 / 11.2, taper 13.8 / 13.6 -- both taper
 * samples above EVERY baseline sample, ~+32% on the means. Escape episodes did
 * not improve either (baseline 2/2/5, taper 9/2). Most likely
 * td5_track_traffic_taper_lane is not branch-aware: it walks `target_span`
 * forward through the MAIN span table, so on a corridor it reads lane counts for
 * unrelated spans and returns a target lane that steers the car off the corridor.
 * Kept behind the knob rather than deleted so the branch-aware version can be
 * A/B'd against this exact measurement. TD5RE_TRAFFIC_TAPER_BRANCH=1 enables. */
static int trf_taper_branch_enabled(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_off("TD5RE_TRAFFIC_TAPER_BRANCH");
        TD5_LOG_I(LOG_TAG, "traffic_taper knob: TD5RE_TRAFFIC_TAPER_BRANCH=%d", s);
    }
    return s;
}

/* [TRAFFIC TEST ZONE 2026-09-29] DEV-ONLY harness. TD5RE_TRAFFIC_TEST_SPAN=N pins
 * every dynamic spawn to main spans [N, N+TD5RE_TRAFFIC_TEST_SPREAD) (default 16)
 * regardless of where the player is, and retires cars only when they leave
 * [N-60, N+150] (TD5RE_TRAFFIC_TEST_BACK / _FWD). Lets a test park the player and
 * watch traffic drive through a chosen fork over and over. -1 = off (release: off). */
static int trf_test_span(void)
{
#ifndef TD5RE_RELEASE
    static int s = -2;
    if (s == -2) {
        s = td5_env_int("TD5RE_TRAFFIC_TEST_SPAN", -1, -1, 30000);
        if (s >= 0)
            TD5_LOG_I(LOG_TAG, "traffic_test_zone: spawn span=%d spread=%d keep=[-%d,+%d]",
                      s, td5_env_int("TD5RE_TRAFFIC_TEST_SPREAD", 16, 1, 400),
                      td5_env_int("TD5RE_TRAFFIC_TEST_BACK", 60, 1, 2000),
                      td5_env_int("TD5RE_TRAFFIC_TEST_FWD", 150, 1, 2000));
    }
    return s;
#else
    return -1;
#endif
}

/* Signed ring distance of span sp from the test span (sp - N), wrapped. */
static int trf_test_rel(int sp)
{
    int ring = td5_track_get_ring_length();
    int rel = sp - trf_test_span();
    if (ring > 0) {
        rel %= ring;
        if (rel >= ring / 2)  rel -= ring;
        if (rel < -ring / 2)  rel += ring;
    }
    return rel;
}

/* [round F FD feature 4] cars that came out of a roundabout arm this race, the closest racer and player at spawn */
static int s_ra_arm_spawns, s_ra_arm_min_racer = 0x7FFF, s_ra_arm_min_player = 0x7FFF;
static int s_ra_arm_rej[3];   /* refused: too close to a player, a racer near the mouth, the arm-side lane taken */
void td5_ai_traffic_ra_arm_stats(int *spawns, int *min_racer_gap, int *min_player_dist)
{
    if (spawns) *spawns = s_ra_arm_spawns;
    if (min_racer_gap) *min_racer_gap = s_ra_arm_min_racer;
    if (min_player_dist) *min_player_dist = s_ra_arm_min_player;
    if (s_ra_arm_rej[0] + s_ra_arm_rej[1] + s_ra_arm_rej[2] > 0)
        TD5_LOG_I(LOG_TAG, "roundabout arm traffic: %d out, refused %d near a player, %d racer at the mouth, %d lane taken",
                  s_ra_arm_spawns, s_ra_arm_rej[0], s_ra_arm_rej[1], s_ra_arm_rej[2]);
}
static int trf_dyn_spawn_in_window(int slot, int anchor, int win_lo, int win_hi)
{
    int ring   = td5_track_get_ring_length();
    int limit  = (ring > 0) ? ring : td5_track_get_span_count();
    int is_circuit = (g_td5.track_type == TD5_TRACK_CIRCUIT);

    if (win_hi < win_lo) win_hi = win_lo;
    if (limit <= 16) return 0;   /* degenerate strip */

    for (int attempt = 0; attempt < 8; attempt++) {
        /* [task#12 2026-06-15] Live-spawn anchor. The legacy anchor is the overall
         * RACE LEADER (any racer, incl. an AI). In a single-player race the AI
         * leader routinely pulls hundreds of spans ahead of the human, so
         * leader-anchored spawns appear off-screen ahead of the AI and the
         * human's surroundings steadily empty out — the user's "traffic gets
         * sparse / spawns less often as the race goes on." With
         * TD5RE_TRAFFIC_DENSITY on, anchor live spawns on the FRONT-MOST HUMAN
         * instead, so traffic always materialises in a human's forward view
         * regardless of where the AI pack is, and the proximity recycle keeps the
         * six slots cycling through that view. (Race-init seeding still passes an
         * explicit start-line anchor.) Knob off → legacy race-leader anchor. */
        int ps;
        if (anchor >= 0)
            ps = anchor;
        else if (td5_game_battle_mode_active()) {
            /* [TRAFFIC BATTLE HWM] Anchor on the progressing player's furthest
             * point. If every local racer is reversing/parked, place nothing this
             * tick (the exploit's whole point was to keep spawns coming while going
             * backwards). */
            int rhi = 0, ok = 0;
            trf_dyn_effective_spawn_window(NULL, &rhi);
            ps = trf_battle_hwm_anchor_span(g_td5.ini.traffic_dyn_despawn + rhi, &ok);
            if (!ok) return 0;
        }
        else if (trf_dyn_density_enabled()) {
            /* [item#10 2026-06-15] In a multi-human race, anchor on whichever human
             * currently has the LEAST nearby traffic (tie -> trailing player), so
             * the trailing player(s) get refilled instead of every spawn piling up
             * around the leader — each human ends up with a comparable amount of
             * traffic. Single human: this is just that human's span, identical to
             * the front-most-human anchor. The radius matches the far_from_all
             * recycle corridor below (despawn + scaled spawn-max) so "starved" here
             * and "too far to keep" there use the same yardstick. */
            int anchors = trf_perplayer_cap_enabled() ? trf_anchor_count()
                                                       : g_td5.num_human_players;
            if (anchors > 1) {
                int rhi = 0;
                trf_dyn_effective_spawn_window(NULL, &rhi);
                ps = trf_dyn_starved_player_span(g_td5.ini.traffic_dyn_despawn + rhi);
            } else {
                ps = ai_player_span_lead();    /* front-most (== only) human */
            }
        } else
            ps = trf_dyn_race_span_lead();     /* legacy: live race leader */
        /* [traffic-density-patch 2026-06-24] On later attempts the nominal
         * [win_lo, win_hi] window is failing to place a car — typically the
         * stretch directly ahead is a junction, a branch / no-road region, or an
         * all-slow surface where every candidate span is rejected, leaving a
         * visible empty PATCH for the whole time the player approaches it (the
         * "patches of track where the frequency of traffic decreased
         * significantly" report). Progressively push the FAR edge of the search
         * band outward so the spawner can reach PAST the bad stretch to placeable
         * road and fill the gap beyond it, instead of hammering the same dead
         * window 8 times and giving up. The NEAR edge stays at win_lo so a car is
         * never popped in close to the player, and the min-player-dist gate below
         * still uses win_lo. The first two attempts use the nominal window so the
         * common (already-placeable) case is byte-unchanged; the span<3 /
         * span>=limit-8 and circuit-wrap clamps below bound the widened far edge.
         * TD5RE_TRAFFIC_SPAWN_DIST / window math are untouched — this only affects
         * the RETRY band when the nominal window has no room. */
        int a_win_hi = win_hi;
        int a_win_lo = win_lo;
        if (attempt >= 2 && win_hi > win_lo)
            a_win_hi = win_hi + (attempt - 1) * (win_hi - win_lo);
        /* [DRAG TRAFFIC DRY-UP 2026-08-19] On a POINT-TO-POINT track the road ends,
         * so a window measured forward from the anchor eventually points past the
         * last placeable span and EVERY candidate is thrown out by the
         * `span >= limit - 8` guard below. Measured with per-reason rejection
         * counters on a drag strip: 265 rejections, ALL of them that edge guard —
         * startline/playerdist/cluster/lanecount/lanepick were all zero. The retry
         * band above makes it worse by pushing the far edge further out on each
         * attempt, so the retries that exist to FIND room are guaranteed to miss.
         * Once the anchor is within win_lo of the end, traffic stops for good: the
         * reported "dries up mid-race", and it got earlier when the window was
         * widened to fix the too-close spawns (the two symptoms fight each other).
         *
         * Fix: clamp the roll to the road that actually exists, and if that leaves
         * less than the nominal near edge, pull the NEAR edge down too rather than
         * rejecting. Near the end of a strip a closer spawn is the only physically
         * possible one, and it beats no traffic at all. Circuits are untouched —
         * their span wrap already makes every candidate valid. */
        if (!(is_circuit && ring > 0)) {
            int max_dist = (limit - 9) - ps;   /* furthest placeable span ahead */
            if (max_dist < 1) max_dist = 1;
            if (a_win_hi > max_dist) a_win_hi = max_dist;
            if (a_win_lo > a_win_hi)  a_win_lo = a_win_hi;
            if (a_win_lo < 1)         a_win_lo = 1;
        }
        int dist = a_win_lo + (int)(trf_dyn_rand() % (uint32_t)(a_win_hi - a_win_lo + 1));
        int span = ps + dist;
        int main_span;
        int lane_count, lane, polarity;
        int want_branch = 0;
        int on_branch = 0;       /* [#16] set when the spawn retargets onto a branch corridor */
        int cross_pol = -1;      /* [#16] desired-direction hint for the lane picker (-1 = none) */

        if (is_circuit && ring > 0) {
            span %= ring;
            if (span < 0) span += ring;
        }

        if (trf_test_span() >= 0) {
            span = trf_test_span() +
                   (int)(trf_dyn_rand() % (uint32_t)td5_env_int("TD5RE_TRAFFIC_TEST_SPREAD", 16, 1, 400));
            if (is_circuit && ring > 0) span %= ring;
        }
        /* [item#9 2026-06-15] Deliberate branch attempt: roughly every third
         * placement (when branch corridors are drivable + enabled), aim the spawn
         * at a main span that is KNOWN to be paralleled by a fork, so the retarget
         * below reliably populates a branch corridor instead of waiting for a
         * random main span to land in a (rare) fork window. The chosen main span
         * then runs through all the normal edge/clearance/proximity checks. Gated
         * on TD5RE_TRAFFIC_BRANCHES (default on). */
        if (trf_test_span() < 0 && trf_dyn_branch_spawn_ok() && (trf_dyn_rand() % 3u) == 0u) {
            int bm = trf_dyn_pick_branch_main_span(ps, win_lo, win_hi);
            if (bm >= 0) { span = bm; want_branch = 1; }
        }
        /* [round F FD feature 4] A CAR OUT OF A ROUNDABOUT ARM. On a track with arms (the 'RABT' strip trailer) an
         * arm whose mouth is inside the window is tried (TD5RE_TRAFFIC_RA_ARM_PCT): the car is put on the ring span the arm
         * leaves, in the lane on the arm's side, so it enters the ring from the arm. Never inside a racer (no racer
         * within TD5RE_TRAFFIC_RA_ARM_CLEAR spans, default 12, of the mouth) and never close in a player's view (the
         * window's near edge, as every live spawn). TD5RE_TG_ROUNDABOUT_ARM_TRAFFIC=0: arms carry no traffic. No arms:
         * no draw from the traffic RNG, so every other track spawns exactly as before. */
        int ra_in = 0;
        if (trf_test_span() < 0 && td5_track_ra_arm_count() > 0 &&
            td5_env_int("TD5RE_TG_ROUNDABOUT_ARM_TRAFFIC", 1, 0, 1)) {
            int q2, as2, ap2;
            for (q2 = 0; q2 < td5_track_ra_arm_count(); q2++)
                if (td5_track_ra_arm(q2, &as2, NULL, &ap2) && ap2 - ps >= a_win_lo && ap2 - ps <= a_win_hi) ra_in = 1;
        }
        /* an arm mouth inside the window: TD5RE_TRAFFIC_RA_ARM_PCT percent of the placements try it (default 75) */
        if (ra_in && (int)(trf_dyn_rand() % 100u) < td5_env_int("TD5RE_TRAFFIC_RA_ARM_PCT", 75, 0, 100)) {
            const int na = td5_track_ra_arm_count();
            const int clear = td5_env_int("TD5RE_TRAFFIC_RA_ARM_CLEAR", 12, 0, 200);
            int i0 = (int)(trf_dyn_rand() % (uint32_t)na), q;
            for (q = 0; q < na; q++) {
                int as, al, ap, rel, s, ok = 1, lc, ln, gap = 0x7FFF;
                if (!td5_track_ra_arm((i0 + q) % na, &as, &al, &ap)) continue;
                rel = ap - ps;
                if (rel < a_win_lo || rel > a_win_hi) continue;
                if (trf_dyn_min_player_dist(ap) < a_win_lo) { s_ra_arm_rej[0]++; continue; }
                for (s = 0; s < g_traffic_slot_base && ok; s++) {
                    const int rp = (int)(int16_t)ACTOR_I16(actor_ptr(s), ACTOR_SPAN_NORMALIZED);
                    const int dd = (rp > ap) ? rp - ap : ap - rp;
                    if (dd < gap) gap = dd;
                    if (dd <= clear) ok = 0;
                }
                if (!ok) { s_ra_arm_rej[1]++; continue; }
                lc = td5_track_span_lane_count_at(as);
                if (lc <= 0) continue;
                ln = al ? 0 : lc - 1;
                if (!traffic_lane_is_clear(slot, as, ln, 0)) { s_ra_arm_rej[2]++; continue; }
                /* [round F FD feature 4 follow-up] the car joins standing at the give-way line: nothing may be coming up
                 * behind it on the ring. With only the 2-span look-back a car placed at v=0 in front of ring traffic
                 * (seed 2006, F=679, span 1952) stopped it dead, changed lane hard, crashed and crawled; the field
                 * queued behind it on the two-lane ring for most of the race. TD5RE_TRAFFIC_RA_ARM_BACK (default 10)
                 * spans of progress behind the mouth must hold no traffic. */
                {
                    const int back = td5_env_int("TD5RE_TRAFFIC_RA_ARM_BACK", 10, 0, 100);
                    int t2, busy = 0, nt = g_active_actor_count;
                    if (nt > TD5_MAX_TOTAL_ACTORS) nt = TD5_MAX_TOTAL_ACTORS;
                    for (t2 = g_traffic_slot_base; t2 < nt && back > 0 && !busy; t2++) {
                        int tp;
                        if (t2 == slot || !ai_peer_is_present(t2) || td5_ai_traffic_dynamic_parked(t2)) continue;
                        tp = (int)(int16_t)ACTOR_I16(actor_ptr(t2), ACTOR_SPAN_NORMALIZED);
                        if (tp >= ap - back && tp <= ap + 2) busy = 1;
                    }
                    if (busy) { s_ra_arm_rej[2]++; continue; }
                }
                trf_dyn_place(slot, as, ln, 0);
                /* it keeps the lane it joined in while it settles (no hard lane change off the line) */
                s_trf_merge_hold[slot] = (uint16_t)trf_merge_hold_ticks();
                s_ra_arm_spawns++;
                if (gap < s_ra_arm_min_racer) s_ra_arm_min_racer = gap;
                if (trf_dyn_min_player_dist(ap) < s_ra_arm_min_player) s_ra_arm_min_player = trf_dyn_min_player_dist(ap);
                TD5_LOG_I(LOG_TAG, "traffic_dyn_spawn: slot=%d span=%d (main=%d) lane=%d/%d OUT OF A ROUNDABOUT ARM "
                          "(%s side) player_dist=%d nearest_racer=%d", slot, as, ap, ln, lc, al ? "left" : "right",
                          trf_dyn_min_player_dist(ap), gap);
                return 1;
            }
        }
        /* Keep off the track-edge spans where the faithful route plan brakes
         * (span < 3 || span >= ring-8, cf. Stage 3 @ 0x00435FAA). */
        if (span < 3 || span >= limit - 8) continue;

        /* Start-line clearance ([Traffic] SpawnStartOffset, user rule): no
         * traffic placements within N spans AFTER the start line, so the
         * grid/launch stretch stays clear. Wrap-aware on circuits (the zone
         * repeats each lap). */
        /* [W7] The seeding pass uses a reduced clearance (trf_dyn_start_clear_spans)
         * so the opening stream can start inside the player's view; live spawns are
         * unchanged and still honour the full INI clearance. */
        {
            int clear = trf_dyn_start_clear_spans();
            if (trf_test_span() < 0 && clear > 0) {
                int rel = span - g_td5.track_start_span_index;
                if (is_circuit && ring > 0) {
                    rel %= ring;
                    if (rel < 0) rel += ring;
                }
                if (rel >= 0 && rel < clear)
                    continue;
            }
        }

        /* The window must hold against EVERY local player, not just the one
         * we rolled (multiplayer: no spawning on top of another pane). */
        /* [DRAG TRAFFIC DRY-UP 2026-08-19] Compare against the CLAMPED near edge,
         * not the nominal win_lo: at the end of a point-to-point strip a_win_lo is
         * pulled in to whatever road remains, and gating on the un-clamped win_lo
         * here would reject exactly the closer placements that clamp just enabled. */
        if (trf_test_span() < 0 && trf_dyn_min_player_dist(span) < a_win_lo) continue;

        /* [proximity gate] Don't clump: skip this span if its stretch of road
         * already holds enough traffic. `span` here is the main-ring candidate
         * (branch retarget below folds back to it for counting), matching how
         * trf_dyn_count_traffic_near normalizes branch cars to their main span. */
        {
            int cmax = trf_dyn_cluster_max();
            if (cmax > 0 &&
                trf_dyn_count_traffic_near(span, trf_dyn_cluster_radius()) >= cmax)
                continue;
        }

        /* [task#8 2026-06-14] Populate ALL branch corridors of a fork, not just
         * the main/right route. The chosen main-ring span has passed every
         * proximity/clearance check; if one or more branch corridors PARALLEL this
         * main span and branches are drivable, roll uniformly over {main road} +
         * {each branch} and retarget the spawn onto whichever was picked, so both
         * sides of a fork get traffic (user: "traffic only populates the RIGHT
         * track of a branch"; with 2 corridors a branch is picked 2/3 of the time).
         * Earlier this called td5_track_main_to_branch_span(), which returns only
         * the FIRST matching corridor -> a single branch was ever populated. The
         * branch span is contiguous, so the walker traverses it and rejoins the
         * main ring at the corridor end like any other car. Gated on
         * TD5RE_TRAFFIC_BRANCHES (default on). */
        main_span = span;
        if (trf_dyn_branch_spawn_ok()) {
            int ncorr = td5_track_count_branch_corridors(main_span);
            if (ncorr > 0) {
                /* When this main span was chosen DELIBERATELY for a branch
                 * (want_branch), always land on a branch corridor — pick one of
                 * the `ncorr` corridors uniformly. Otherwise roll over {main road}
                 * + {each branch} with equal weight so forks fill evenly while the
                 * main road is never starved (the original task#8 behaviour). */
                int corr = want_branch
                    ? (int)(trf_dyn_rand() % (uint32_t)ncorr)
                    : (int)(trf_dyn_rand() % (uint32_t)(ncorr + 1)) - 1;
                if (corr >= 0) {
                    int bspan = td5_track_branch_corridor_span(main_span, corr);
                    /* [#20 2026-06-18] Never place traffic on a blacklisted fork
                     * (user-flagged dead-end sidewalk corridor). If this attempt
                     * was deliberately aiming at a branch, retry a fresh span;
                     * otherwise just stay on the main road. */
                    if (bspan >= 0 && td5_track_branch_blacklisted(bspan)) {
                        if (want_branch) continue;
                        bspan = -1;
                    }
                    /* [round F FD feature 3] a SHORTCUT is one dirt lane the racers take at speed: a car placed on
                     * it blocks the only lane (seed 99991: two racers hit a slow car at corridor span 2210 and the
                     * rest queued behind it). TD5RE_TRAFFIC_SHORTCUT=1 puts traffic back on shortcuts. */
                    if (bspan >= 0 && td5_track_span_shortcut(bspan) == 2 &&
                        !td5_env_int("TD5RE_TRAFFIC_SHORTCUT", 0, 0, 1)) {
                        if (want_branch) continue;
                        bspan = -1;
                    }
                    /* [round F FD feature 5] a divided stretch's oncoming carriageway: its traffic drives AT the
                     * racers who take it, so never place one with a racer within TD5RE_TRAFFIC_DIV_CLEAR spans
                     * (default 40) of this stretch of road -- no car spawned in a racer's face */
                    /* [round F FD feature 5] no traffic is placed inside a ONE-lane oncoming side: cars enter it only
                     * through the rejoin gate (the wait before it), never in a racer's way */
                    if (bspan >= 0 && td5_track_span_lane_dir(bspan) == 1 && td5_track_get_span_lane_count(bspan) == 1 &&
                        td5_env_int("TD5RE_TRAFFIC_DIV_WAIT", 30, 0, 400) > 0) {
                        if (want_branch) continue;
                        bspan = -1;
                    }
                    if (bspan >= 0 && td5_track_span_lane_dir(bspan) == 1) {
                        const int clr = td5_env_int("TD5RE_TRAFFIC_DIV_CLEAR", 40, 0, 400);
                        int rs;
                        for (rs = 0; rs < g_traffic_slot_base; rs++) {
                            const int rp = (int)(int16_t)ACTOR_I16(actor_ptr(rs), ACTOR_SPAN_NORMALIZED);
                            if (rp - main_span <= clr && main_span - rp <= clr) { bspan = -1; break; }
                        }
                        if (bspan < 0 && want_branch) continue;
                    }
                    if (bspan >= 0) {
                        span = bspan;
                        on_branch = 1;   /* [#16] this car is on a crossing branch corridor */
                    }
                }
            }
        }

        lane_count = td5_track_span_lane_count_at(span);
        if (lane_count <= 0) continue;

        /* [#16 cross-traffic 2026-06-17] If this car landed on a BRANCH corridor
         * (a crossing route taken at a junction) and cross-traffic is enabled,
         * force a fraction of these spawns to ONCOMING (polarity 1) so they drive
         * AGAINST the player's forward flow through the junction. The lane picker
         * still validates clearance in the requested direction and falls back to
         * the lane's natural direction if no oncoming lane is free, so the car is
         * never starved. Netplay-safe: trf_dyn_rand() is the lockstep RNG, so
         * every peer/replay rolls the same cross decision. NOTE/LIMITATION: TD6
         * branches are PARALLEL-alternate corridors, not true perpendicular roads —
         * the data has no crossing geometry — so "cross-traffic" here is realised as
         * OPPOSITE-DIRECTION traffic on the junction's branch route. It reads as
         * cross-traffic where a branch meets the main ring at the junction, which is
         * the best the parallel-branch data supports. */
        cross_pol = -1;
        if (on_branch && trf_cross_traffic_enabled() &&
            (int)(trf_dyn_rand() % 16u) < trf_cross_traffic_x16())
            cross_pol = 1;   /* oncoming = against the player's forward flow */

        /* Direction follows the LANE (authored TRAFFIC.BUS map / side heuristic)
         * unless the cross-traffic hint above asked for oncoming — a car never
         * drives against its lane's direction in normal (non-cross) flow. */
        polarity = 0;
        lane = trf_dyn_pick_lane_dir(slot, span, lane_count, cross_pol, &polarity);
        if (lane < 0) continue;
        /* [round F FD feature 5] no down-track car within 16 spans before a divided stretch's mouth: the left lanes there
         * become the oncoming carriageway, and a car placed that close cannot leave them before the split (seed 12, a
         * car placed 2 spans before the mouth drove the oncoming carriageway the wrong way) */
        if (polarity == 0 && !on_branch) {
            int k2, near_mouth = 0;
            for (k2 = 1; k2 <= 16 && !near_mouth; k2++)
                if (td5_track_span_lane_dir(span + k2) == 0 && td5_track_span_lane_dir(span + k2 - 1) != 0) near_mouth = 1;
            if (near_mouth) continue;
        }

        /* [LANE DROP SPAWN 2026-12-05] Never place a car in a lane that ENDS within TD5RE_TRAFFIC_LANE_END_CLEAR spans
         * (default 8) of its way: placed standing in the dropping lane one span before the taper (seed 2006, span 116,
         * lane 0 of 3, gone at 118), it was pinned on the taper rail, the lane queued behind it and a crash there left
         * the wreck the field piled into. The lane is the ABSOLUTE lane (span base + sub-lane), as the walker keeps it.
         * 0 = off. */
        {
            const int clr = td5_env_int("TD5RE_TRAFFIC_LANE_END_CLEAR", 8, 0, 64);
            const int nsp = td5_track_get_span_count();
            const int abs_l = td5_track_span_lane_base(span) + lane;
            int k3, ends = 0;
            for (k3 = 1; k3 <= clr && !ends; k3++) {
                const int s3 = polarity ? span - k3 : span + k3;
                int b3, n3;
                if (s3 < 0 || s3 >= nsp) break;
                b3 = td5_track_span_lane_base(s3);
                n3 = td5_track_get_span_lane_count(s3);
                if (n3 <= 0) break;
                if (abs_l < b3 || abs_l > b3 + n3 - 1) ends = 1;
            }
            if (ends) continue;
        }

        /* [KEEP-A-LANE-FREE 2026-09-12] Narrow road (<3 lanes): never fill every
         * lane. The picked lane is currently clear, so require at least TWO clear
         * lanes now — placing here consumes one and still leaves one open. A
         * 1-lane road is exempt (there is no other lane to keep free, and a lone
         * car on it is normal traffic, not a wall). Wide roads (>=3) skip this. */
        if (trf_keep_lane_free_enabled() && lane_count >= 2 && lane_count < 3) {
            if (trf_dyn_clear_lane_count(slot, span, lane_count) < 2) {
                TD5_LOG_I(LOG_TAG,
                          "traffic_keep_lane: slot=%d span=%d lane_count=%d "
                          "would wall the road -> skip", slot, span, lane_count);
                continue;
            }
        }

        trf_dyn_place(slot, span, lane, polarity);
        {
            char *pa = actor_ptr(slot);
            TD5_LOG_I(LOG_TAG,
                      "traffic_dyn_spawn: slot=%d span=%d (main=%d) lane=%d/%d oncoming=%d "
                      "cross=%d player_dist=%d attempt=%d | raw=%d norm=%d acc=%d hw=%d ring=%d",
                      slot, span, main_span, lane, lane_count, polarity,
                      (cross_pol == 1), trf_dyn_min_player_dist(span), attempt,
                      (int)(int16_t)ACTOR_I16(pa, ACTOR_SPAN_RAW),
                      (int)(int16_t)ACTOR_I16(pa, ACTOR_SPAN_NORMALIZED),
                      (int)(int16_t)ACTOR_I16(pa, ACTOR_SPAN_ACCUM),
                      (int)(int16_t)ACTOR_I16(pa, ACTOR_SPAN_HIGH_WATER),
                      ring);
        }
        return 1;
    }
    return 0;
}

/* [W7 VERY-HIGH OPENING FIX 2026-09-29] Band, measured forward from the START
 * LINE, that the race-init wave is scattered across. Legacy band is the fixed
 * [clear+8, clear+108]. With the stream fix on:
 *   - the FAR edge is pulled inside the forward-keep radius (front_keep - 16), so
 *     no seeded car is born already outside the keep-zone and instantly retired;
 *   - the NEAR edge is pulled back until the band affords `gap` spans per car, so
 *     a big cap spreads into a continuous stream instead of stacking into one
 *     clump, bounded below by the (reduced) seeding clearance.
 * Nothing here moves for Low/Medium on a track whose clearance already leaves the
 * legacy band inside the keep radius. */
static void trf_dyn_seed_window(int cap, int *out_lo, int *out_hi)
{
    int clear = trf_dyn_start_clear_spans();
    int lo = clear + 8;
    int hi = lo + 100;
    if (trf_seed_stream_enabled()) {
        /* NB: `far` is a legacy Win32 macro (windef.h) — never name a local that. */
        int eff_hi = 0, keep, floor_keep, far_edge, gap, need;
        trf_dyn_effective_spawn_window(NULL, &eff_hi);
        keep = g_td5.ini.traffic_dyn_despawn + eff_hi;
        floor_keep = trf_dyn_front_keep_floor();
        if (keep < floor_keep) keep = floor_keep;
        /* Hard ceiling: a car seeded beyond the forward-keep radius is retired by
         * the despawn pass on its first ticks, so never place one there. */
        far_edge = keep - 16;
        /* [W7-B 2026-09-30] THE lever for near-player density. Seeding the wave
         * all the way out to the keep radius spends most of it out of useful
         * range: the forward-band probe measured 9.0 of 14.1 opening cars beyond
         * 120 spans ahead, which is just the top half of this band. Clamping the
         * SEED far edge concentrates the wave where the player actually drives.
         * Note this clamps SEEDING only, never the keep radius -- traffic renders
         * to ~205 spans at TD5RE_TRAFFIC_VIEW_DIST=1.6, so shrinking the keep
         * radius instead would pop visible cars out; this just declines to place
         * the opening wave where it cannot be used.
         * Single-knob A/B (Moscow, VERY HIGH, 3 AI, 150 s, cap at the faithful
         * 16), samples with ZERO traffic in the 40 spans ahead:
         *     far=213 (old, = keep-16): opening 57.7%  whole race 36.0%
         *     far=140 (this default)  : opening 21.2%  whole race 13.2%
         * 0 = auto (keep - 16), i.e. the old behaviour. */
        {
            int sf = td5_env_int("TD5RE_TRAFFIC_SEED_FAR", 140, 0, 100000);
            if (sf > 0 && far_edge > sf) far_edge = sf;
        }
        if (far_edge < lo + 24) far_edge = lo + 24;  /* degenerate: keep a band */
        /* Widen the band to `gap` spans per car (this is the whole point — a
         * 16-car VERY HIGH wave in the legacy 100-span band is a wall, not a
         * stream), then clamp to the keep radius. Note this GROWS hi as well as
         * shrinking it; only shrinking left the band at its legacy 100 spans. */
        gap  = td5_env_int("TD5RE_TRAFFIC_SEED_GAP", 12, 1, 4000);
        need = (cap > 0 ? cap : 1) * gap;
        if (hi - lo < need) hi = lo + need;
        if (hi > far_edge) hi = far_edge;
        if (hi < lo + 24) hi = lo + 24;
    }
    if (out_lo) *out_lo = lo;
    if (out_hi) *out_hi = hi;
}

/* Race-start seeding: scatter up to `cap` cars around the players (no fade —
 * they were "always there"), park the rest. Replaces the queue fill of
 * InitializeTrafficActorsFromQueue when dynamic mode is on. */
void td5_ai_traffic_dynamic_race_init(void)
{
    s_ra_arm_spawns = 0; s_ra_arm_min_racer = 0x7FFF; s_ra_arm_min_player = 0x7FFF;   /* [round F FD feature 4] */
    s_ra_arm_rej[0] = s_ra_arm_rej[1] = s_ra_arm_rej[2] = 0;
    int t_base = g_traffic_slot_base;
    int t_end  = g_active_actor_count;
    int cap, placed = 0;

    if (t_end > t_base + TD5_MAX_TRAFFIC_SLOTS)
        t_end = t_base + TD5_MAX_TRAFFIC_SLOTS;
    if (t_end > TD5_MAX_TOTAL_ACTORS) t_end = TD5_MAX_TOTAL_ACTORS;

    memset(s_trf_dyn_state, TRF_DYN_INACTIVE, sizeof(s_trf_dyn_state));
    memset(s_trf_dyn_alpha, 0, sizeof(s_trf_dyn_alpha));
    memset(s_trf_battle_hwm, 0, sizeof(s_trf_battle_hwm));   /* [TRAFFIC BATTLE HWM] */
    /* [BRANCH MERGE REALIGN] Drop last race's per-slot SPAN_RAW history so a stale
     * span cannot fake a corridor<->main crossing on tick 1 of the new race. */
    memset(s_prev_span_valid, 0, sizeof(s_prev_span_valid));
    s_trf_dyn_rng      = 0x54443552u ^ ((uint32_t)g_td5.track_index * 2654435761u);
    s_trf_dyn_cooldown = 0;
    s_trf_dyn_seeded   = 1;
    cop_state_reset();   /* police-chase per-race state (deterministic) */
    trf_per_viewport_setup();   /* [per-viewport traffic] partition + activation */

    /* Learn the per-track lane→direction map from the authored TRAFFIC.BUS
     * records (4-byte {span, flags bit0 = oncoming, lane}, -1 span sentinel
     * [CONFIRMED @ 0x004353CE]). Junction-table entries (lane >= the span's
     * lane-count nibble — the original's REMAP branch @ 0x004359C1) are
     * skipped: their lane index refers to the alternate table. Also derives
     * which HALF of the road carries oncoming traffic, as the fallback for
     * unseen (lane_count, lane) combos and for tracks without a queue
     * (TD6 conversions default to oncoming-on-the-left-half). */
    memset(s_trf_dyn_lane_dir, -1, sizeof(s_trf_dyn_lane_dir));
    memset(s_trf_authored_lanes, 0, sizeof(s_trf_authored_lanes));
    s_trf_auth_count = 0;
    s_trf_dyn_oncoming_left = 1;
    s_trf_dyn_oncoming_pct  = 0;
    if (g_traffic_queue_base) {
        static int16_t votes[TRF_DYN_MAX_LANES + 1][TRF_DYN_MAX_LANES][2];
        const uint8_t *qp = g_traffic_queue_base;
        int total = 0, oncoming = 0;
        /* side accumulator: normalized lane position (0..256 across the road)
         * summed separately for forward and oncoming entries. */
        int32_t side_sum[2] = { 0, 0 };
        int32_t side_n[2]   = { 0, 0 };
        memset(votes, 0, sizeof(votes));
        for (int i = 0; i < 4096; i++, qp += 4) {
            int16_t q_span = td5_read_le16s(qp);
            int pol, lane, lc;
            if (q_span == -1) break;
            pol  = (int)(qp[2] & 1u);
            lane = (int)qp[3];
            lc   = td5_track_span_lane_count_at((int)q_span);
            total++;
            if (pol) oncoming++;
            if (lc < 1 || lc > TRF_DYN_MAX_LANES || lane >= lc)
                continue;   /* junction-table entry or unusable span */
            votes[lc][lane][pol]++;
            /* [AUTHORED LANES 2026-10-04] remember that the shipped table really
             * uses this sub-lane for this (lane_count, direction). Same skip rule
             * as the direction vote above, so both read the queue identically. */
            s_trf_authored_lanes[lc][pol] |= (uint16_t)(1u << lane);
            if (s_trf_auth_count < TRF_AUTHORED_MAX) {
                s_trf_auth_span[s_trf_auth_count] = q_span;
                s_trf_auth_pol[s_trf_auth_count]  = (uint8_t)pol;
                s_trf_auth_lane[s_trf_auth_count] = (uint8_t)lane;
                s_trf_auth_count++;
            }
            side_sum[pol] += ((lane * 2 + 1) * 128) / lc;   /* 0..256 centre pos */
            side_n[pol]++;
        }
        for (int lc = 1; lc <= TRF_DYN_MAX_LANES; lc++)
            for (int lane = 0; lane < lc; lane++)
                if (votes[lc][lane][0] | votes[lc][lane][1])
                    s_trf_dyn_lane_dir[lc][lane] =
                        (votes[lc][lane][1] > votes[lc][lane][0]) ? 1 : 0;
        if (side_n[0] > 0 && side_n[1] > 0) {
            s_trf_dyn_oncoming_left =
                (side_sum[1] / side_n[1]) < (side_sum[0] / side_n[0]);
        }
        if (total > 0)
            s_trf_dyn_oncoming_pct = (oncoming * 100) / total;
    }

    cap = trf_dyn_cap();
    s_trf_seed_pass = 1;   /* [W7] reduced start clearance for the seeding pass only */
    if (s_trf_per_vp) {
        /* [PER-VIEWPORT TRAFFIC] Seed each partition identically: same start-line
         * anchor + identical-seed RNG, scoped to its own viewport's player, so every
         * viewport starts with matching grid traffic in matching places. */
        for (int vp = 0; vp < s_trf_vp_count; vp++) {
            int p_lo = t_base + vp * s_trf_vp_k;
            int p_hi = (vp == s_trf_vp_count - 1) ? (t_base + s_trf_vp_count * s_trf_vp_k)
                                                  : (p_lo + s_trf_vp_k);
            int vp_placed = 0, vp_cap = trf_per_viewport_cap();
            if (p_hi > t_end) p_hi = t_end;
            /* Shared start-line anchor + identical-seed RNG => identical grid. */
            s_trf_dyn_rng         = s_trf_dyn_rng_vp[vp];
            s_trf_spawn_partition = vp;   /* density gate counts only this partition */
            for (int slot = p_lo; slot < p_hi; slot++) {
                int seed_lo, seed_hi;
                trf_dyn_seed_window(vp_cap, &seed_lo, &seed_hi);
                if (vp_placed < vp_cap &&
                    trf_dyn_spawn_in_window(slot, g_td5.track_start_span_index,
                                            seed_lo, seed_hi)) {
                    s_trf_dyn_state[slot] = TRF_DYN_ACTIVE;
                    s_trf_dyn_alpha[slot] = 255;
                    vp_placed++;
                } else {
                    s_trf_dyn_state[slot] = TRF_DYN_INACTIVE;
                    s_trf_dyn_alpha[slot] = 0;
                }
            }
            s_trf_spawn_partition = -1;
            s_trf_dyn_rng_vp[vp]  = s_trf_dyn_rng;
            placed += vp_placed;
        }
        s_trf_scope_slot = -1;
    } else
    for (int slot = t_base; slot < t_end; slot++) {
        /* Seed anchored on the START-LINE span (the grid isn't placed yet at
         * init time — live actor spans all read 0 here), scattered across a
         * 100-span stretch just past the start-clearance zone, so the road is
         * already populated where the field will first encounter traffic. */
        int seed_lo, seed_hi;
        trf_dyn_seed_window(cap, &seed_lo, &seed_hi);
        if (placed < cap &&
            trf_dyn_spawn_in_window(slot, g_td5.track_start_span_index,
                                    seed_lo, seed_hi)) {
            s_trf_dyn_state[slot] = TRF_DYN_ACTIVE;
            s_trf_dyn_alpha[slot] = 255;
            placed++;
        } else {
            /* Parked: every consumer (AI/physics/V2V/render/minimap/audio)
             * skips INACTIVE slots, so the zeroed pose is never observed. */
            s_trf_dyn_state[slot] = TRF_DYN_INACTIVE;
            s_trf_dyn_alpha[slot] = 0;
        }
    }
    {
        /* [W7] Report the band the wave was actually strung across, so a thin
         * opening can be read off the log instead of inferred. */
        int sw_lo, sw_hi, sw_clear = trf_dyn_start_clear_spans();
        trf_dyn_seed_window(cap, &sw_lo, &sw_hi);
        TD5_LOG_I(LOG_TAG,
                  "traffic_seed_window: stream=%d band=[%d..%d] (%d spans) cap=%d "
                  "seed_clear=%d ini_clear=%d",
                  trf_seed_stream_enabled(), sw_lo, sw_hi, sw_hi - sw_lo, cap,
                  sw_clear, g_td5.ini.traffic_dyn_start_offset);
    }
    s_trf_seed_pass = 0;   /* [W7] live spawns honour the full INI clearance again */
    TD5_LOG_I(LOG_TAG,
              "traffic_dyn_init: seeded %d/%d cars (volume=%d cap=%d oncoming=%d%% "
              "oncoming_left=%d window=[%d..%d] despawn=%d fade=%d period=%d speed=%d%% "
              "start_clear=%d@%d)",
              placed, t_end - t_base, g_td5.traffic_volume, cap,
              s_trf_dyn_oncoming_pct, s_trf_dyn_oncoming_left,
              g_td5.ini.traffic_dyn_spawn_min, g_td5.ini.traffic_dyn_spawn_max,
              g_td5.ini.traffic_dyn_despawn, g_td5.ini.traffic_dyn_fade_ticks,
              g_td5.ini.traffic_dyn_period, g_td5.ini.traffic_dyn_speed_pct,
              g_td5.ini.traffic_dyn_start_offset, g_td5.track_start_span_index);
    {
        /* [task#8/#13] Report the resolved run-time spawn behaviour once per race:
         * the SCALED per-tick spawn window (the close-pop-in fix) and whether
         * branch corridors are populated (the branch-traffic fix). The init seed
         * above intentionally uses the stock close window; these are the values the
         * in-race spawner uses. */
        int eff_lo = 0, eff_hi = 0;
        trf_dyn_effective_spawn_window(&eff_lo, &eff_hi);
        TD5_LOG_I(LOG_TAG,
                  "traffic_dyn_runtime: volume=%d cap=%d period~=%d density=%s "
                  "spawn_window=[%d..%d] (scaled x%d/16) branches=%s td6=%d "
                  "branches_drivable=%d",
                  trf_dyn_volume(), trf_dyn_cap(), g_td5.ini.traffic_dyn_period,
                  trf_dyn_density_enabled() ? "ON" : "OFF",
                  eff_lo, eff_hi, trf_dyn_spawn_dist_x16(),
                  trf_dyn_branches_enabled() ? "ON" : "OFF",
                  g_active_td6_level, td5_track_td6_branches_drivable());
    }
}

/* Per-sim-tick driver — fades, despawn checks, spawn cadence.
 * Called once per tick from td5_ai_pre_tick. */
void td5_ai_traffic_dynamic_tick(void)
{
    int t_base, t_end, fade_step, on_road = 0;

    if (!td5_ai_traffic_dynamic_active()) return;
    if (!g_actor_base || !g_route_state_base) return;
    t_base = g_traffic_slot_base;
    t_end  = g_active_actor_count;
    if (t_end <= t_base) return;
    if (t_end > t_base + TD5_MAX_TRAFFIC_SLOTS) t_end = t_base + TD5_MAX_TRAFFIC_SLOTS;
    if (t_end > TD5_MAX_TOTAL_ACTORS) t_end = TD5_MAX_TOTAL_ACTORS;

    fade_step = 255 / g_td5.ini.traffic_dyn_fade_ticks;
    if (fade_step < 1) fade_step = 1;

    /* [TRAFFIC BATTLE HWM] Advance each racer's furthest-progress mark BEFORE the
     * spawn cadence runs this tick, so a forward-moving player's anchor tracks them
     * with zero lag while a reversing player's anchor stays parked at their mark. */
    if (td5_game_battle_mode_active()) {
        int rn = g_traffic_slot_base;
        if (rn > TD5_MAX_RACER_SLOTS) rn = TD5_MAX_RACER_SLOTS;
        for (int rs = 0; rs < rn; rs++) {
            int prog = td5_game_get_slot_progress(rs);
            if (prog > s_trf_battle_hwm[rs]) s_trf_battle_hwm[rs] = prog;
        }
    }

    for (int slot = t_base; slot < t_end; slot++) {
        char *a = actor_ptr(slot);
        /* [PER-VIEWPORT TRAFFIC] Despawn uses the SHARED (all-players) corridor so
         * every partition retires the same cars at the same time — keeping the
         * partitions identical-in-place. Independence is collision/render only. */
        switch (s_trf_dyn_state[slot]) {
        case TRF_DYN_FADE_IN:
            s_trf_dyn_alpha[slot] = (int16_t)(s_trf_dyn_alpha[slot] + fade_step);
            if (s_trf_dyn_alpha[slot] >= 255) {
                s_trf_dyn_alpha[slot] = 255;
                s_trf_dyn_state[slot] = TRF_DYN_ACTIVE;
            }
            on_road++;
            break;

        case TRF_DYN_ACTIVE: {
            int sp, behind, ahead, ring, is_circuit;
            int wreck_expired = 0;
            /* Never retire the live cop (mirrors recycle's slot-9 guard
             * @ 0x0043545B). */
            if (slot == 9 && g_encounter_tracked_handle != -1) { on_road++; break; }
            /* [round H HH] a police ROADBLOCK car: td5_police.c owns its life (it fades it out) */
            if (td5_police_block_slot(slot)) { on_road++; break; }
            /* Live corridor = [trailing HUMAN - despawn .. race LEADER +
             * despawn]. A car only retires once the LAST human has passed it
             * by DespawnDistance (signed — cars still AHEAD of a last-place
             * human stay alive for them to encounter), or if it somehow ends
             * up far past the race leader. AI racers never retire traffic. */
            sp = (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_NORMALIZED);
            /* [W7 CORRIDOR-EXIT DIAG 2026-09-29] Measurement only: flag a
             * discontinuity in the normalized span. A car walking the road moves at
             * most a span or two per tick, so a jump of more than WARP spans means
             * +0x82 was RECOMPUTED from a different basis, not driven to. Reported
             * with the three span fields so the basis is visible:
             *   raw = +0x80 current strip span (> ring => inside a branch corridor)
             *   acc = +0x84 accumulated span (the wrap normalizer's dividend)
             *   hw  = +0x86 high-water span
             * prev_corr=1 says the car was in a corridor on the previous tick, i.e.
             * this is the merge back onto the main road. */
            {
                int wsp   = td5_env_int("TD5RE_TRAFFIC_WARP_SPANS", 32, 1, 30000);
                int praw  = (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_RAW);
                int pacc  = (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_ACCUM);
                int phw   = (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_HIGH_WATER);
                int pring = td5_track_get_ring_length();
                int prev  = (int)s_trf_prev_span_norm[slot];
                int in_corr = (pring > 0 && praw > pring) ? 1 : 0;
                if (prev != 0) {
                    int d = sp - prev;
                    if (d < 0) d = -d;
                    if (pring > 0 && d > pring / 2) d = pring - d;   /* ring wrap */
                    if (d > wsp)
                        TD5_LOG_I(LOG_TAG,
                                  "traffic_span_warp: slot=%d prev=%d now=%d jump=%d "
                                  "raw=%d acc=%d hw=%d ring=%d prev_corr=%d in_corr=%d "
                                  "min_player=%d",
                                  slot, prev, sp, d, praw, pacc, phw, pring,
                                  (int)s_trf_prev_in_corr[slot], in_corr,
                                  trf_dyn_min_player_dist(sp));
                }
                s_trf_prev_span_norm[slot] = (int16_t)sp;
                s_trf_prev_in_corr[slot]   = (uint8_t)in_corr;
            }
            /* [TRAFFIC-BATTLE WRECK DESPAWN 2026-07-20] Age a wrecked traffic car
             * and retire it once past the threshold, regardless of distance — this
             * is what frees battle slots so fresh traffic keeps coming. A car that
             * isn't a live wreck resets its age (fresh spawns start at 0). */
            /* [DRAG TRAFFIC DRY-UP 2026-08-19] DRAG needs this arm for exactly the
             * reason the note above gives for battle, and its absence is THE cause of
             * the reported "traffic dries up after a fixed time, anywhere on the
             * strip". Drag traffic is oncoming and gets destroyed constantly (a
             * multi-car field meeting it head-on), and a broken-down car stays ACTIVE
             * forever, so wrecks accumulate and permanently consume slots. Found with
             * the traffic census below, which showed the pool pinned at the cap while
             * the wreck count climbed monotonically:
             *   tick=900  active=16 broken=5 cap=16
             *   tick=1050 active=16 broken=6 cap=16
             * ~1 new permanent wreck every 5 s, so the pool is dead after a roughly
             * FIXED time independent of track position — which is precisely the
             * symptom, and why a position-based theory never fit. No distance arm can
             * save these: they sit wherever they died, usually near the player. */
            if ((td5_game_battle_mode_active() || g_td5.drag_race_enabled) &&
                battle_wreck_despawn_enabled() &&
                g_actor_broken_down[slot]) {
                if (s_trf_wreck_age[slot] < 0x7fff) s_trf_wreck_age[slot]++;
                if (s_trf_wreck_age[slot] >= (int16_t)battle_wreck_despawn_ticks())
                    wreck_expired = 1;
            } else if (g_actor_broken_down[slot] && trf_wreck_retire_enabled()) {
                /* [round Z ZB item 2] an ordinary race ages its wrecks too (the retire arm 0x100 below) */
                if (s_trf_wreck_age[slot] < 0x7fff) s_trf_wreck_age[slot]++;
            } else {
                s_trf_wreck_age[slot] = 0;
            }
            behind = sp - ai_player_span_trailing();
            ahead  = sp - trf_dyn_race_span_lead();
            ring = td5_track_get_ring_length();
            is_circuit = (g_td5.track_type == TD5_TRACK_CIRCUIT);
            if (is_circuit && ring > 0) {
                int half = ring / 2;
                while (behind > half)  behind -= ring;
                while (behind < -half) behind += ring;
                while (ahead > half)   ahead -= ring;
                while (ahead < -half)  ahead += ring;
            }
            /* Ahead-of-leader bound is a generous CLEANUP (despawn+spawn_max,
             * ~115 spans — past the ~88-128 actor render cull): a SpeedScale'd
             * traffic car can genuinely outrun the race leader, and fading it
             * at the plain despawn distance was visible from the leader's
             * seat ("traffic disappears in front of me").
             *
             * [task#13] The cleanup distance uses the EFFECTIVE (scaled) spawn
             * max, not the raw INI value: TD5RE_TRAFFIC_SPAWN_DIST pushes spawns
             * further ahead, so a car freshly placed near the scaled max must NOT
             * be inside the despawn corridor or it would fade out the instant it
             * spawned. Tying the bound to the same scaled max keeps the spawn /
             * cleanup distances consistent.
             *
             * Stuck replacement is DEBOUNCED on s_traffic_stuck_frames (45
             * ticks ≈ 1.5s continuously recovery-frozen, counted by the
             * AntiFreeze layer): the Stage-2 recovery latch also arms
             * TRANSIENTLY for a tick or two on curves (esp. oncoming cars),
             * and replacing on a transient latch vanished healthy cars in
             * plain sight. (With [Traffic] AntiFreeze=0 the counter stays 0 —
             * stuck cars then just brake until the corridor passes them.) */
            {
            int eff_lo, eff_hi;
            int far_from_all;
            int front_keep;
            /* [round Y YE item 2] which despawn arm fired FIRST (log only; the ||
             * chain short-circuits exactly as before): 0x01 wreck, 0x02 legacy rear,
             * 0x04 battle/drag rear, 0x08 near-fill rear_keep, 0x10 ahead of leader,
             * 0x20 far_from_all, 0x40 per-player union, 0x80 stuck */
            int trf_arm = 0;
            int wreck_retire = 0, wreck_near = -1;   /* [round Z ZB item 2] */
#define TRF_ARM(bit, cond) ((cond) ? (trf_arm |= (bit), 1) : 0)
            trf_dyn_effective_spawn_window(&eff_lo, &eff_hi);
            /* [traffic-front-despawn 2026-06-24] Forward-keep distance: cars
             * stay alive until this far ahead of every human, floored at the
             * render-visible distance so none ever fades while on-screen ahead.
             * Only ever WIDENS the keep-zone (never below despawn+eff_hi), so a
             * freshly spawned car at eff_hi ahead is never inside it -> no
             * spawn/despawn thrash. The rear "behind" bound is unchanged. */
            front_keep = g_td5.ini.traffic_dyn_despawn + eff_hi;
            {
                int fk_floor = trf_dyn_front_keep_floor();
                if (front_keep < fk_floor) front_keep = fk_floor;
            }
            /* [task#12 2026-06-15] PROXIMITY RECYCLE — the dwindle fix.
             * The corridor test above is anchored on the TRAILING HUMAN (behind)
             * and the RACE LEADER (ahead, who may be an AI). When the field
             * spreads — a fast AI leader pulls away from a slow human, or two
             * humans drift apart — that corridor grows to hundreds of spans, so
             * a healthy car that nobody is near NEVER satisfies behind<-despawn
             * or ahead>despawn+eff_hi. It stays ACTIVE forever, on_road pins at
             * the cap, the spawner is gated off, and the six slots smear thinly
             * across the whole gap → "traffic gets sparse / spawns less often as
             * the race goes on." Recycling any car that is farther than
             * (despawn + scaled spawn-max) from EVERY human returns its slot to
             * the pool so a fresh car is placed back near the action, holding the
             * density steady for the whole race regardless of field spread.
             * (The fresh car re-enters via FADE_IN ahead of the leader, so this
             * never strands the leader without traffic.) Gated on
             * TD5RE_TRAFFIC_DENSITY. */
            far_from_all = trf_dyn_density_enabled() &&
                           !td5_ai_cop_is_chasing(slot) &&
                           trf_dyn_min_player_dist(sp) > front_keep;
            /* [round Z ZB item 2] an old wreck nobody can see and no racer touches retires (see trf_wreck_retire_enabled) */
            wreck_retire = g_actor_broken_down[slot] && !g_cop_is_cop[slot] &&
                           !td5_game_battle_mode_active() && !g_td5.drag_race_enabled &&
                           trf_wreck_retire_enabled() &&
                           s_trf_wreck_age[slot] >= trf_wreck_min_ticks() &&
                           (s_trf_racer_touch_tick[slot] == 0 ||
                            (uint32_t)g_td5.simulation_tick_counter + 1u - s_trf_racer_touch_tick[slot] > TRF_WRECK_TOUCH_CLEAR) &&
                           trf_wreck_out_of_view(sp, front_keep, &wreck_near);
            /* [#20] (Removed) The branch idle-fade + blacklist self-heal that used to
             * sit here coped with traffic stranded on "displaced/off-road" forks.
             * Branches are connected drivable roads, so branch traffic is ordinary
             * traffic handled by the general despawn (behind/ahead/far) below. */
            if (trf_test_span() >= 0) {
                int rel = trf_test_rel(sp);
                if (wreck_expired ||
                    rel < -td5_env_int("TD5RE_TRAFFIC_TEST_BACK", 60, 1, 2000) ||
                    rel >  td5_env_int("TD5RE_TRAFFIC_TEST_FWD", 150, 1, 2000)) {
                    s_trf_dyn_state[slot] = TRF_DYN_FADE_OUT;
                    s_trf_wreck_age[slot] = 0;
                    TD5_LOG_I(LOG_TAG, "traffic_test_despawn: slot=%d span=%d rel=%d wreck=%d",
                              slot, sp, rel, wreck_expired);
                }
            } else
            if (!td5_ai_cop_is_chasing(slot) &&
                (TRF_ARM(0x01, wreck_expired) ||
                /* [PER-PLAYER TRAFFIC CAP] with the feature on, the rear bound is
                 * the trailing-most ANCHOR's bubble edge, not the trailing HUMAN's,
                 * so a car sitting behind the human but near a trailing AI is kept.
                 * The union-of-bubbles term (min dist to ANY anchor > front_keep)
                 * below replaces this legacy trailing-human corridor. */
                TRF_ARM(0x02, !trf_perplayer_cap_enabled() &&
                 behind < -g_td5.ini.traffic_dyn_despawn) ||
                /* [TRAFFIC BATTLE] Passed traffic despawns 50 spans behind the
                 * trailing-most player (fires even with the per-player cap on, whose
                 * union-of-bubbles rear bound is otherwise ~115+ spans).
                 * [DRAG TRAFFIC STARVATION 2026-08-19] DRAG needs this same arm, or
                 * traffic spawns exactly one wave and then stops forever (reported in
                 * SP and MP drag alike). Drag traffic is ONCOMING, so it sweeps past
                 * the player within seconds and parks behind them at the strip head —
                 * yet NO other despawn arm can retire it:
                 *   - the legacy rear rule above is dead whenever the per-player cap
                 *     is on, which td5_env_flag_on makes the DEFAULT;
                 *   - `ahead > front_keep` can never fire, because oncoming cars move
                 *     DOWN the span axis so `ahead` only grows more negative;
                 *   - the two remaining arms need separation > front_keep, whose
                 *     default floor is ~228 spans (trf_dyn_front_keep_floor) — more
                 *     than a short/medium drag strip affords;
                 *   - the circuit/ring-wrap paths are inert on a point-to-point strip.
                 * So every slot stays ACTIVE, on_road pins at the cap, and the spawn
                 * gate never reopens. `behind` is sp - trailing-player span, so a
                 * passed oncoming car goes increasingly negative and this arm fires. */
                TRF_ARM(0x04, (td5_game_battle_mode_active() || g_td5.drag_race_enabled) &&
                 behind < -battle_despawn_behind()) ||
                /* [NEAR-PLAYER FILL 2026-09-12, ungated 2026-10-01] Retire a car once
                 * it has fallen rear_keep spans behind the trailing human even with
                 * the per-player cap on, so the freed slot re-spawns AHEAD and the
                 * budget concentrates in the forward band (see trf_near_fill_enabled
                 * for the census evidence). Applies at EVERY volume: the old
                 * `trf_dyn_volume() >= 4` gate made this inert at the shipped default
                 * of HIGH, which is why the "traffic thins out after the opening"
                 * report outlived the fix. TD5RE_TRAFFIC_NEAR_FILL=0 => old behaviour. */
                TRF_ARM(0x08, trf_near_fill_enabled() &&
                 behind < -trf_rear_keep_spans()) ||
                TRF_ARM(0x10, ahead  >  front_keep) ||
                TRF_ARM(0x20, far_from_all) ||
                TRF_ARM(0x40, trf_perplayer_cap_enabled() &&
                 trf_dyn_min_player_dist(sp) > front_keep) ||
                TRF_ARM(0x100, wreck_retire) ||
                TRF_ARM(0x80, g_traffic_recovery_stage[slot] != 0 &&
                 s_traffic_stuck_frames[slot] >= 45 &&
                 /* [traffic-front-despawn 2026-06-29] far enough that the fade is
                  * unobtrusive — gate on the SAME forward-keep distance as the
                  * ahead/far paths (front_keep, which is >= the ~128-span actor
                  * render cull at ViewDistance=100), NOT the bare 65-span despawn.
                  * A stuck car 66..128 spans away is still ON-SCREEN, so fading it
                  * at the old 65-span gate vanished it in plain sight ("traffic
                  * disappears in front of me"). A nearer stuck car is realigned by
                  * AntiFreeze / just brakes until the player passes it (then the
                  * rear despawn retires it out of view). */
                 trf_dyn_min_player_dist(sp) > front_keep))) {
                s_trf_dyn_state[slot] = TRF_DYN_FADE_OUT;
                if (trf_arm == 0x100) {
                    s_trf_wreck_retired_n++;
                    s_trf_wreck_last_slot = slot;
                    s_trf_wreck_last_age = (int)s_trf_wreck_age[slot];
                    s_trf_wreck_last_near = wreck_near;
                    TD5_LOG_I(LOG_TAG, "traffic_wreck_retire: slot=%d span=%d lane=%d wreck for %d ticks, nearest camera car %d spans "
                              "(rear_keep %d, front_keep %d) -> fading out, slot back to traffic",
                              slot, sp, (int)ACTOR_U8(a, ACTOR_SUB_LANE_INDEX), (int)s_trf_wreck_age[slot], wreck_near,
                              trf_rear_keep_spans(), front_keep);
                }
                s_trf_wreck_age[slot] = 0;
                TD5_LOG_I(LOG_TAG,
                          "traffic_dyn_despawn: slot=%d arm=0x%02X sp=%d raw=%d acc=%d hw=%d "
                          "behind_trail=%d ahead_lead=%d "
                          "min_player=%d front_keep=%d far_from_all=%d wreck_expired=%d recovery=%d stuck=%d (fading out)",
                          slot, trf_arm, sp,
                          (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_RAW),
                          (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_ACCUM),
                          (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_HIGH_WATER),
                          behind, ahead, trf_dyn_min_player_dist(sp),
                          front_keep, far_from_all, wreck_expired, g_traffic_recovery_stage[slot],
                          s_traffic_stuck_frames[slot]);
            }
#undef TRF_ARM
            }   /* eff spawn-window scope */
            on_road++;
            break;
        }

        case TRF_DYN_FADE_OUT:
            s_trf_dyn_alpha[slot] = (int16_t)(s_trf_dyn_alpha[slot] - fade_step);
            if (s_trf_dyn_alpha[slot] <= 0) {
                s_trf_dyn_alpha[slot] = 0;
                s_trf_dyn_state[slot] = TRF_DYN_INACTIVE;
                /* Police: a recycled slot loses its cop identity + any chase
                 * lock, so a future ordinary spawn here isn't born a cop. */
                if (g_cop_is_cop[slot]) cop_release(slot);
                /* Park: freeze all motion so the hidden actor stays put. */
                ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED) = 0;
                ACTOR_I32(a, ACTOR_ANG_VEL_ROLL)       = 0;
                ACTOR_I32(a, ACTOR_ANG_VEL_YAW)        = 0;
                ACTOR_I32(a, ACTOR_ANG_VEL_PITCH)      = 0;
                ACTOR_I32(a, ACTOR_LIN_VEL_X)          = 0;
                ACTOR_I32(a, ACTOR_LIN_VEL_Y)          = 0;
                ACTOR_I32(a, ACTOR_LIN_VEL_Z)          = 0;
                ACTOR_U8(a, ACTOR_BRAKE_FLAG) = 1;
            } else {
                on_road++;
            }
            break;

        default: /* TRF_DYN_INACTIVE */
            break;
        }
    }

    s_trf_scope_slot = -1;   /* clear per-slot despawn scope before the spawn pass */

    /* [PER-VIEWPORT TRAFFIC] Time-trial split-screen: each partition runs its OWN
     * spawn cadence — scoped to its viewport's player + private identical-seed RNG —
     * so the sets land in matching places yet stay fully independent (one player
     * perturbing a car never shows in another pane). No cop logic (TT has no cops). */
    if (s_trf_per_vp) {
        for (int vp = 0; vp < s_trf_vp_count; vp++) {
            int p_lo = t_base + vp * s_trf_vp_k;
            int p_hi = (vp == s_trf_vp_count - 1) ? (t_base + s_trf_vp_count * s_trf_vp_k)
                                                  : (p_lo + s_trf_vp_k);
            int vp_on_road = 0, pick = -1, slot, spawn_lo, spawn_hi;
            if (p_hi > t_end) p_hi = t_end;
            if (s_trf_dyn_cooldown_vp[vp] > 0) s_trf_dyn_cooldown_vp[vp]--;
            for (slot = p_lo; slot < p_hi; slot++)
                if (s_trf_dyn_state[slot] != TRF_DYN_INACTIVE) vp_on_road++;
            if (vp_on_road >= trf_per_viewport_cap() || s_trf_dyn_cooldown_vp[vp] > 0)
                continue;
            for (slot = p_lo; slot < p_hi; slot++)
                if (s_trf_dyn_state[slot] == TRF_DYN_INACTIVE) { pick = slot; break; }
            if (pick < 0) { s_trf_dyn_cooldown_vp[vp] = 10; continue; }
            /* Shared anchor/proximity (no per-player scope) + this partition's
             * identical-seed RNG => every partition spawns the SAME car at the
             * SAME place; only the target slot differs. */
            s_trf_dyn_rng         = s_trf_dyn_rng_vp[vp];
            s_trf_spawn_partition = vp;   /* density gate counts only this partition */
            trf_dyn_effective_spawn_window(&spawn_lo, &spawn_hi);
            if (trf_dyn_spawn_in_window(pick, -1, spawn_lo, spawn_hi)) {
                s_trf_dyn_state[pick] = TRF_DYN_FADE_IN;
                s_trf_dyn_alpha[pick] = 0;
                s_trf_dyn_cooldown_vp[vp] = trf_dyn_spawn_period();
                g_cop_is_cop[pick] = 0; g_cop_phase[pick] = COP_IDLE; g_cop_target[pick] = -1;
            } else {
                s_trf_dyn_cooldown_vp[vp] = 10;   /* nothing placeable now — retry soon */
            }
            s_trf_spawn_partition = -1;
            s_trf_dyn_rng_vp[vp]  = s_trf_dyn_rng;   /* persist this partition's RNG */
            s_trf_scope_slot      = -1;
        }
        return;
    }

    /* [PER-PLAYER TRAFFIC CAP] Throttled diagnostic: effective cap vs on-road,
     * number of racer clusters, and anchor count. One line ~every 2s so the
     * dynamic cap is observable without flooding the log. */
    if (trf_perplayer_cap_enabled()) {
        static int s_cap_log = 0;
        if ((++s_cap_log % 60) == 0) {
            int na = trf_anchor_count();
            int smin = 0x7FFFFFFF, smax = -0x7FFFFFFF;
            for (int i = 0; i < na; i++) {
                int sp = trf_anchor_span(i);
                if (sp < smin) smin = sp;
                if (sp > smax) smax = sp;
            }
            TD5_LOG_I(LOG_TAG,
                      "traffic_perplayer_cap: on_road=%d eff_cap=%d clusters=%d anchors=%d "
                      "span[min=%d max=%d spread=%d] pool=%d",
                      on_road, trf_dyn_cap(), trf_dyn_cluster_count(), na,
                      smin, smax, smax - smin, TD5_MAX_TRAFFIC_SLOTS);
        }
    }

    /* Spawn cadence. Prefer slot 9 (the cop-capable slot) so speeding
     * pursuits can still trigger; round-robin the rest.
     * [VERY-HIGH REFILL 2026-09-12] When a deficit exists, spawn a BURST of up to
     * trf_dyn_spawn_burst() cars this tick (1 for Low/Medium == the old cadence),
     * so a big post-wave deficit is refilled in a few periods instead of one car
     * per period. Cooldown is still set ONCE after the burst, so the gap between
     * bursts is unchanged. */
    if (s_trf_dyn_cooldown > 0) s_trf_dyn_cooldown--;
    if (on_road < trf_dyn_cap() && s_trf_dyn_cooldown <= 0) {
        static int s_trf_dyn_starved = 0;
        int cap    = trf_dyn_cap();
        int budget = trf_dyn_spawn_burst();
        int spawned = 0;
        /* [task#13] Spawn FURTHER from the player: the per-tick window is scaled by
         * TD5RE_TRAFFIC_SPAWN_DIST (default 2x) so traffic appears in the distance
         * instead of popping in nearby. Race-init seeding (above) keeps the stock
         * close window — those cars were "always there" near the start. */
        int spawn_lo, spawn_hi;
        trf_dyn_effective_spawn_window(&spawn_lo, &spawn_hi);
        while (spawned < budget && on_road < cap) {
            int pick = -1;
            if (9 >= t_base && 9 < t_end && s_trf_dyn_state[9] == TRF_DYN_INACTIVE)
                pick = 9;
            if (pick < 0) {
                for (int slot = t_base; slot < t_end; slot++) {
                    if (s_trf_dyn_state[slot] == TRF_DYN_INACTIVE) { pick = slot; break; }
                }
            }
            if (pick < 0) break;   /* no free slot */
            if (!trf_dyn_spawn_in_window(pick, -1, spawn_lo, spawn_hi))
                break;             /* nothing placeable now — stop the burst */
            s_trf_dyn_state[pick] = TRF_DYN_FADE_IN;
            s_trf_dyn_alpha[pick] = 0;
            on_road++;
            spawned++;
            /* Police 1-in-CopRatio cadence (deterministic: counter advances on
             * each successful spawn, identical on every lockstep peer). A fresh
             * spawn is an ordinary traffic car; after CopRatio regular cars the
             * next spawn is flagged a cop (only when the POLICE option is on).
             * An IDLE cop cruises as normal traffic until a racer passes it. */
            g_cop_is_cop[pick] = 0;
            g_cop_phase[pick]  = COP_IDLE;
            g_cop_target[pick] = -1;
            if (g_encounter_enabled) {
                /* [round H HH] a running pursuit wants 1 + heat cops on the road: the
                 * next spawn is a cop (reinforcement, td5_police.c, 1 per 3 s) */
                if (s_cop_spawn_counter >= g_td5.ini.cop_ratio || td5_police_want_cop_spawn()) {
                    g_cop_is_cop[pick]  = 1;
                    s_cop_spawn_counter = 0;
                    TD5_LOG_I(LOG_TAG, "cop_spawn: slot=%d flagged COP (1 per %d cars)",
                              pick, g_td5.ini.cop_ratio);
                } else {
                    s_cop_spawn_counter++;
                }
            }
        }
        if (spawned > 0) {
            s_trf_dyn_cooldown = trf_dyn_spawn_period();
            s_trf_dyn_starved  = 0;
        } else {
            s_trf_dyn_cooldown = 10;   /* nothing placeable right now — retry soon */
            /* Persistent failure is a data/window problem worth surfacing
             * (e.g. all-slow surface stretch, track-end window, no clear
             * lanes). One line per ~10s of continuous starvation. */
            if ((++s_trf_dyn_starved % 30) == 0) {
                TD5_LOG_W(LOG_TAG,
                          "traffic_dyn_starved: %d consecutive spawn failures "
                          "(lead_span=%d ring=%d span_count=%d on_road=%d cap=%d)",
                          s_trf_dyn_starved, ai_player_span_lead(),
                          td5_track_get_ring_length(), td5_track_get_span_count(),
                          on_road, trf_dyn_cap());
            }
        }
    }

    /* [DRAG TRAFFIC CENSUS 2026-08-19] Periodic traffic-pool census, so a dry-up
     * reported from real play can be diagnosed from the log instead of guessed at.
     * A tester saw drag traffic stop "after a fixed time, anywhere on the strip" --
     * a TEMPORAL latch, which the automated harness never reproduced (it kept
     * spawning for 100 s). This prints the pool composition against the sim tick, so
     * the moment spawning stops it is visible WHY: slots consumed by stuck/broken
     * cars, the cap collapsing, or attempts simply never being made. Default ON in
     * dev (cheap: one line per 5 s); TD5RE_TRAFFIC_CENSUS=0 silences it.
     * Counts are over the whole traffic slot range, not just this cluster. */
    {
        /* [TRAFFIC CENSUS interval override] Default 150 ticks (~5 s). Set
         * TD5RE_TRAFFIC_CENSUS_EVERY to sample the pool composition finer (e.g. 30
         * = ~1 s) when diagnosing a density collapse. */
        static int s_census_every = -1;
        if (s_census_every < 0)
            s_census_every = td5_env_int("TD5RE_TRAFFIC_CENSUS_EVERY", 150, 1, 100000);
    if (td5_env_flag_on("TD5RE_TRAFFIC_CENSUS") &&
        (g_td5.simulation_tick_counter % (unsigned)s_census_every) == 0u) {
        int n_inact = 0, n_fin = 0, n_act = 0, n_fout = 0, n_stuck = 0, n_broken = 0;
        int n_moving = 0;   /* [round F FD wrecks] live, not a wreck, |speed| >= RACER_STUCK_SPEED */
        /* [NEAR-PLAYER PROBE 2026-09-12] near-player perceived-density metrics */
        static int s_near_radius = -1;
        int p_span, near_cnt = 0, ahead_near = 0, nearest_ahd = -1;
        int tot_ahead = 0, tot_behind = 0;   /* all live cars, not just near */
        /* [W7-B PROBE] forward 40-span band histogram + far-car tally */
        int b0 = 0, b1 = 0, b2 = 0, b3 = 0, maxfar = 0, n_far = 0;
        int ring2 = td5_track_get_ring_length();
        for (int i = g_traffic_slot_base;
             i < g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS &&
             i < TD5_MAX_TOTAL_ACTORS; i++) {
            switch (s_trf_dyn_state[i]) {
                case TRF_DYN_INACTIVE: n_inact++; break;
                case TRF_DYN_FADE_IN:  n_fin++;   break;
                case TRF_DYN_ACTIVE:   n_act++;   break;
                case TRF_DYN_FADE_OUT: n_fout++;  break;
                default: break;
            }
            if (s_traffic_stuck_frames[i] > 0)    n_stuck++;
            if (g_actor_broken_down[i])           n_broken++;
            if ((s_trf_dyn_state[i] == TRF_DYN_ACTIVE || s_trf_dyn_state[i] == TRF_DYN_FADE_IN) && !g_actor_broken_down[i]) {
                int32_t v = ACTOR_I32(actor_ptr(i), ACTOR_LONGITUDINAL_SPEED);
                if (v < 0) v = -v;
                if (v >= RACER_STUCK_SPEED) n_moving++;
            }
        }
        /* The pool census above measures the TOTAL on-road count, which sits at the
         * cap the whole race. That is not what the player perceives: what they SEE
         * is the live traffic within a short window of THEIR car, and (most of all)
         * how far the nearest car AHEAD is. Measure both, anchored on the driven
         * player (slot 0), ring-wrap aware, branch corridors folded to their
         * parallel main span. Pure measurement — no state is written, so this is
         * byte-identical to the old census.
         *   near        = live cars within +/- radius spans of the player
         *   ahead_near  = live cars in (0 .. +radius] ahead of the player
         *   nearest_ahd = span distance to the closest live car ahead (-1 = none) */
        if (s_near_radius < 0)
            s_near_radius = td5_env_int("TD5RE_TRAFFIC_NEAR_SPANS", 40, 1, 100000);
        p_span = (int)(int16_t)ACTOR_I16(actor_ptr(0), ACTOR_SPAN_NORMALIZED);
        for (int i = g_traffic_slot_base;
             i < g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS &&
             i < TD5_MAX_TOTAL_ACTORS; i++) {
            int sp, d;
            if (s_trf_dyn_state[i] != TRF_DYN_ACTIVE &&
                s_trf_dyn_state[i] != TRF_DYN_FADE_IN &&
                s_trf_dyn_state[i] != TRF_DYN_FADE_OUT)
                continue;
            sp = (int)(int16_t)ACTOR_I16(actor_ptr(i), ACTOR_SPAN_NORMALIZED);
            if (ring2 > 0 && sp >= ring2) {
                int m = td5_track_branch_to_main_span(sp);
                if (m >= 0) sp = m;
            }
            d = sp - p_span;
            if (g_td5.track_type == TD5_TRACK_CIRCUIT && ring2 > 0) {
                int half = ring2 / 2;
                while (d >  half) d -= ring2;
                while (d < -half) d += ring2;
            }
            if (d >= -s_near_radius && d <= s_near_radius) near_cnt++;
            if (d > 0 && d <= s_near_radius) ahead_near++;
            if (d > 0 && (nearest_ahd < 0 || d < nearest_ahd)) nearest_ahd = d;
            if (d > 0)      tot_ahead++;
            else if (d < 0) tot_behind++;
            /* [W7-B PROBE 2026-09-29] Forward distribution in 40-span bands, plus
             * the largest distance-to-any-anchor among live cars. Answers the one
             * question the aggregate cannot: when the near band is empty, are the
             * cars parked FAR forward (so a demand-driven recycle-to-front can
             * refill the near band at constant on_road), or are they spread thin
             * across the whole keep zone (so only a bigger budget can help)? */
            if (d > 0) {
                if      (d <=  40) b0++;
                else if (d <=  80) b1++;
                else if (d <= 120) b2++;
                else               b3++;
            }
            {
                int mp = trf_dyn_min_player_dist(
                             (int)(int16_t)ACTOR_I16(actor_ptr(i), ACTOR_SPAN_NORMALIZED));
                if (mp > maxfar) maxfar = mp;
                if (mp > trf_dyn_front_keep_floor()) n_far++;
            }
        }
        TD5_LOG_I(LOG_TAG,
                  "traffic_census: tick=%u inactive=%d fadein=%d active=%d fadeout=%d "
                  "stuck=%d broken=%d cap=%d cooldown=%d lead_span=%d "
                  "player_span=%d near(+-%d)=%d ahead=%d nearest_ahead=%d "
                  "tot_ahead=%d tot_behind=%d fwd[0-40]=%d [40-80]=%d [80-120]=%d "
                  "[120+]=%d maxfar=%d n_far=%d moving=%d",
                  (unsigned)g_td5.simulation_tick_counter,
                  n_inact, n_fin, n_act, n_fout, n_stuck, n_broken,
                  trf_dyn_cap(), s_trf_dyn_cooldown,
                  ai_player_span_lead(),
                  p_span, s_near_radius, near_cnt, ahead_near, nearest_ahd,
                  tot_ahead, tot_behind, b0, b1, b2, b3, maxfar, n_far, n_moving);
        /* [round Z ZB item 2] wrecks on the road: count, each wreck's span/lane/age, and AI racers held behind one
         * (stopped, 1..4 spans behind it on the main axis). Measurement only. */
        {
            char wb[320];
            int wl = 0, nw = 0, held = 0;
            wb[0] = 0;
            for (int i = g_traffic_slot_base;
                 i < g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS && i < TD5_MAX_TOTAL_ACTORS; i++) {
                int wsp;
                if (s_trf_dyn_state[i] == TRF_DYN_INACTIVE || !g_actor_broken_down[i]) continue;
                nw++;
                wsp = (int)(int16_t)ACTOR_I16(actor_ptr(i), ACTOR_SPAN_NORMALIZED);
                if (wl < (int)sizeof(wb) - 32)
                    wl += snprintf(wb + wl, sizeof(wb) - (size_t)wl, " %d@%d/L%d/a%d", i, wsp,
                                   (int)ACTOR_U8(actor_ptr(i), ACTOR_SUB_LANE_INDEX), (int)s_trf_wreck_age[i]);
                for (int r = 0; r < g_traffic_slot_base && r < TD5_MAX_RACER_SLOTS; r++) {
                    int32_t rs;
                    int d;
                    if (r < g_td5.num_human_players || td5_game_slot_is_empty_racer(r)) continue;
                    rs = ACTOR_I32(actor_ptr(r), ACTOR_LONGITUDINAL_SPEED);
                    if (rs < 0) rs = -rs;
                    d = trf_wreck_span_delta(wsp, (int)(int16_t)ACTOR_I16(actor_ptr(r), ACTOR_SPAN_NORMALIZED));
                    if (rs < RACER_STUCK_SPEED && d >= 1 && d <= 4) held++;
                }
            }
            TD5_LOG_I(LOG_TAG, "traffic_wrecks: tick=%u live=%d ai_held=%d (slot@span/lane/age)%s",
                      (unsigned)g_td5.simulation_tick_counter, nw, held, wb);
        }
        /* [round Y YE item 2] split screen: the same near/ahead counts for EVERY local
         * human (the line above only looks at slot 0), plus the cap and cluster count. */
        if (g_td5.num_human_players > 1) {
            char hb[256];
            int hn = g_td5.num_human_players, hl = 0;
            if (hn > g_traffic_slot_base) hn = g_traffic_slot_base;
            if (hn > 8) hn = 8;
            hb[0] = 0;
            for (int h = 0; h < hn && hl < (int)sizeof(hb) - 40; h++) {
                int hs = (int)(int16_t)ACTOR_I16(actor_ptr(h), ACTOR_SPAN_NORMALIZED);
                int hnear = 0, hahead = 0;
                for (int i = g_traffic_slot_base;
                     i < g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS && i < TD5_MAX_TOTAL_ACTORS; i++) {
                    int sp, d;
                    if (s_trf_dyn_state[i] == TRF_DYN_INACTIVE) continue;
                    sp = (int)(int16_t)ACTOR_I16(actor_ptr(i), ACTOR_SPAN_NORMALIZED);
                    if (ring2 > 0 && sp >= ring2) { int m = td5_track_branch_to_main_span(sp); if (m >= 0) sp = m; }
                    d = sp - hs;
                    if (g_td5.track_type == TD5_TRACK_CIRCUIT && ring2 > 0) {
                        int half = ring2 / 2;
                        while (d >  half) d -= ring2;
                        while (d < -half) d += ring2;
                    }
                    if (d >= -s_near_radius && d <= s_near_radius) hnear++;
                    if (d > 0 && d <= s_near_radius) hahead++;
                }
                hl += snprintf(hb + hl, sizeof(hb) - (size_t)hl, " h%d=%d/%d/%d", h, hs, hnear, hahead);
            }
            TD5_LOG_I(LOG_TAG, "traffic_census_mp: tick=%u on_road=%d cap=%d clusters=%d anchors=%d "
                      "trail=%d lead=%d (h=span/near/ahead)%s",
                      (unsigned)g_td5.simulation_tick_counter, n_fin + n_act + n_fout, trf_dyn_cap(),
                      trf_dyn_cluster_count(), trf_anchor_count(), ai_player_span_trailing(),
                      ai_player_span_lead(), hb);
        }
        /* [TRAFFIC CENSUS CSV] Optional flushed-per-write CSV so a live-traffic
         * count series survives even without a clean shutdown (race.log only
         * flushes on close). TD5RE_TRAFFIC_CENSUS_CSV=<path>. */
        {
            static FILE *s_census_csv = NULL;
            static int   s_census_csv_tried = 0;
            const char  *cp = getenv("TD5RE_TRAFFIC_CENSUS_CSV");
            if (cp && cp[0] && !s_census_csv_tried) {
                s_census_csv_tried = 1;
                s_census_csv = fopen(cp, "w");
                if (s_census_csv)
                    fprintf(s_census_csv,
                            "tick,on_road,active,fadein,fadeout,inactive,stuck,broken,cap,cooldown,"
                            "player_span,near,ahead,nearest_ahead,tot_ahead,tot_behind,"
                            "b0,b1,b2,b3,maxfar,n_far\n");
            }
            if (s_census_csv) {
                fprintf(s_census_csv,
                        "%u,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,"
                        "%d,%d,%d,%d,%d,%d\n",
                        (unsigned)g_td5.simulation_tick_counter,
                        n_fin + n_act + n_fout, n_act, n_fin, n_fout, n_inact,
                        n_stuck, n_broken, trf_dyn_cap(), s_trf_dyn_cooldown,
                        p_span, near_cnt, ahead_near, nearest_ahd, tot_ahead, tot_behind,
                        b0, b1, b2, b3, maxfar, n_far);
                fflush(s_census_csv);
            }
        }

        /* [LANE-WALL DIAG 2026-10-03] The keep-a-lane-free rule is enforced only at
         * SPAWN time, on the spawn span. It cannot see a wall that FORMS later, when
         * two cars that spawned in different lanes at different spans drift abreast
         * (speed spread, lane changes, a road narrowing). Mariano's verdict on that
         * item was "better, but not always", so measure the thing the rule is
         * supposed to guarantee instead of the rule's own skip count: sweep the spans
         * ahead of the player and count how many have EVERY lane occupied. A car
         * occupies its span +/- 1 (its own footprint). Pure measurement.
         * TD5RE_TRAFFIC_LANEDIAG=1. */
        if (td5_env_flag_off("TD5RE_TRAFFIC_LANEDIAG")) {
            enum { LD_SPANS = 48 };
            uint16_t occ[LD_SPANS];
            int walled2 = 0, spans2 = 0, walledN = 0, spansN = 0;
            int base = p_span + 1;
            for (int z = 0; z < LD_SPANS; z++) occ[z] = 0;
            for (int i = g_traffic_slot_base;
                 i < g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS &&
                 i < TD5_MAX_TOTAL_ACTORS; i++) {
                int sp, d, lane;
                if (s_trf_dyn_state[i] != TRF_DYN_ACTIVE &&
                    s_trf_dyn_state[i] != TRF_DYN_FADE_IN &&
                    s_trf_dyn_state[i] != TRF_DYN_FADE_OUT)
                    continue;
                sp = (int)(int16_t)ACTOR_I16(actor_ptr(i), ACTOR_SPAN_RAW);
                if (ring2 > 0 && sp >= ring2) {
                    int m = td5_track_branch_to_main_span(sp);
                    if (m < 0) continue;       /* corridor with no main twin: not a wall here */
                    sp = m;
                }
                lane = (int)ACTOR_U8(actor_ptr(i), ACTOR_SUB_LANE_INDEX);
                if (lane < 0 || lane > 15) continue;
                for (int k = -1; k <= 1; k++) {
                    d = (sp + k) - base;
                    if (g_td5.track_type == TD5_TRACK_CIRCUIT && ring2 > 0) {
                        int half = ring2 / 2;
                        while (d >  half) d -= ring2;
                        while (d < -half) d += ring2;
                    }
                    if (d >= 0 && d < LD_SPANS) occ[d] |= (uint16_t)(1u << lane);
                }
            }
            for (int z = 0; z < LD_SPANS; z++) {
                int s = base + z;
                int lc, full;
                if (ring2 > 0) { while (s >= ring2) s -= ring2; while (s < 0) s += ring2; }
                lc = td5_track_span_lane_count_at(s);
                if (lc <= 1 || lc > 15) continue;
                full = ((occ[z] & ((1u << lc) - 1u)) == ((1u << lc) - 1u));
                spansN++;
                if (full) walledN++;
                if (lc == 2) { spans2++; if (full) walled2++; }
            }
            TD5_LOG_I(LOG_TAG,
                      "traffic_lanediag: tick=%u player_span=%d walled2=%d spans2=%d "
                      "walledN=%d spansN=%d",
                      (unsigned)g_td5.simulation_tick_counter, p_span,
                      walled2, spans2, walledN, spansN);
        }
    }
    }
}

/* [BRAKE REASON DIAG 2026-10-04] DEV-ONLY. Five separate sites in
 * td5_ai_update_traffic_route_plan can raise ACTOR_BRAKE_FLAG, and the existing
 * traffic_dev line only reports the resulting brk=1 — so a traffic car that
 * decelerates to a stop (e.g. inside a fork corridor approaching its merge) gives
 * no clue WHICH gate did it. Edge-log the reason whenever it changes for a slot,
 * with the raw/normalized span so corridor spans (raw >= ring) are identifiable.
 * Gated on TD5RE_TRAFFIC_DIAG; zero cost when off. */
enum {
    TRF_BRK_NONE = 0,
    TRF_BRK_BAIL,        /* Stage 3 near-edge / recovery-latch bail            */
    TRF_BRK_PARKED,      /* despawn / parked hold                             */
    TRF_BRK_WALLRAY,     /* smart_sense wall_imminent                         */
    TRF_BRK_PEER,        /* peer proximity gate                               */
    TRF_BRK_TTC          /* faithful time-to-collision gate                   */
};
static uint8_t s_trf_brake_why[TD5_MAX_TOTAL_ACTORS];

static void trf_brake_note(int slot, const char *actor, int why, const char *detail)
{
    static const char *k_why_name[] = { "none", "bail", "parked", "wallray", "peer", "ttc" };
    if (!traffic_diag_enabled()) return;
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return;
    if (s_trf_brake_why[slot] == (uint8_t)why) return;
    s_trf_brake_why[slot] = (uint8_t)why;
    if (actor) {
        int raw  = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
        int ring = td5_track_get_ring_length();
        TD5_LOG_I(LOG_TAG,
                  "traffic_brake_why: slot=%d why=%s raw=%d norm=%d corridor=%d sub=%d v=%d %s",
                  slot, k_why_name[why], raw,
                  (int)ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED),
                  (ring > 0 && raw >= ring) ? 1 : 0,
                  (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX),
                  (int)ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED),
                  detail ? detail : "");
    }
}

/* [round F FD wrecks] see the call in td5_ai_update_traffic_route_plan. TD5RE_TRAFFIC_WRECK_CREEP: ticks held before the
 * creep (default 60 = 2 s, 0 = never creep). The creep holds ~1.5 m/s (0x1400 longitudinal units). */
#define TRF_WRECK_CREEP_SPEED 0x1400
static int trf_wreck_creep(int slot, char *actor, int peer, int32_t span_diff_dir)
{
    static int after = -1;
    int32_t v;
    if (slot < 0 || slot >= TD5_MAX_TOTAL_ACTORS) return 0;
    if (after < 0) after = td5_env_int("TD5RE_TRAFFIC_WRECK_CREEP", 60, 0, 3000);
    if (after == 0 || !td5_physics_wreck_pushable() || g_cop_is_cop[slot] || g_actor_broken_down[slot] ||
        peer == slot || !td5_physics_slot_is_wreck(peer) || span_diff_dir < 0 || span_diff_dir > 3) {
        s_trf_wreck_held[slot] = 0;
        return 0;
    }
    if (s_trf_wreck_held[slot] < 0xFFFF) s_trf_wreck_held[slot]++;
    if (s_trf_wreck_held[slot] < (uint16_t)after) return 0;
    if (s_trf_wreck_held[slot] == (uint16_t)after) {
        s_trf_wreck_creeps++;
        TD5_LOG_I(LOG_TAG, "traffic_wreck_creep: slot=%d span=%d lane=%d pushing wreck slot %d (%d spans ahead) after %d ticks",
                  slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW), (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX), peer,
                  (int)span_diff_dir, after);
    }
    v = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
    if (v < 0) v = -v;
    ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 0;
    /* 0xC0 (throttle 768/4096 per tick, ~0.4 g) beats the wreck's slide friction through the V2V mass ratio */
    ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)(v < TRF_WRECK_CREEP_SPEED ? 0xC0 : 0);
    if (((s_trf_wreck_held[slot] - (uint16_t)after) % 30u) == 0u) {
        char *w = actor_ptr(peer);
        const double dx = (double)(ACTOR_I32(w, ACTOR_WORLD_POS_X) - ACTOR_I32(actor, ACTOR_WORLD_POS_X)) / 256.0;
        const double dz = (double)(ACTOR_I32(w, ACTOR_WORLD_POS_Z) - ACTOR_I32(actor, ACTOR_WORLD_POS_Z)) / 256.0;
        TD5_LOG_I(LOG_TAG, "traffic_wreck_creep: slot=%d held=%u v=%d wreck %d v=%d dist=%.0f span_diff=%d",
                  slot, (unsigned)s_trf_wreck_held[slot], (int)v, peer, (int)ACTOR_I32(w, ACTOR_LONGITUDINAL_SPEED),
                  sqrt(dx * dx + dz * dz), (int)span_diff_dir);
    }
    return 1;
}
long td5_ai_traffic_wreck_creeps(void) { return s_trf_wreck_creeps; }
int  td5_ai_traffic_wreck_held(int slot) { return (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) ? (int)s_trf_wreck_held[slot] : 0; }

void td5_ai_update_traffic_route_plan(int slot) {
    /* [BRAKE REASON DIAG 2026-10-04] first gate that raises the brake this tick
     * wins, so the reported reason can't flap between two gates that both fire. */
    int brake_why = TRF_BRK_NONE;
    int32_t *rs = route_state(slot);
    char *actor  = actor_ptr(slot);
    int  ref_slot;
    char *ref_actor;
    int32_t heading_shifted, route_byte_val, route_heading_shifted;
    int32_t hdelta, hdelta_neg;
    int polarity, peer;

    /* [FIX 2026-06-02 traffic-recovery-faithful — fix-1780404735]
     * REMOVED a non-original per-tick decrement of g_traffic_recovery_stage
     * that used to sit here. Exhaustive Ghidra search of TD5_d3d.exe confirms
     * the original (gActorTrafficRecoveryStage @ 0x4AFBE8) is NEVER decremented
     * anywhere — it is set 1..7 by Stage 2 (heading-misalignment, unconditional),
     * escalated on heavy collision (0x408215, saturating at 7), and cleared in
     * EXACTLY ONE place: RecycleTrafficActorFromQueue (0x4353B0) when the actor
     * falls >0x28 spans behind the player and is respawned ahead. The prior port
     * author's premise ("the orig has a per-tick countdown somewhere") was wrong
     * — the original relies on queue-recycle, not a countdown, to retire a
     * misaligned/stuck traffic actor. The invented decrement (plus the `== 0`
     * arming guard removed below) produced a non-faithful brake↔recover
     * oscillation at lane-change/junction headings instead of the original's
     * clean brake-until-recycle. Restoring the faithful behavior here. */

    /* --- Stage 1: Recycle --- */
    if (td5_ai_traffic_dynamic_active()) {
        /* [dynamic-traffic] The queue recycle is replaced by the distance
         * spawner (td5_ai_traffic_dynamic_tick, driven from td5_ai_pre_tick).
         * A parked (despawned) car has no route plan at all — hold the brake
         * and bail before any heading/recovery logic can run on its frozen
         * pose. */
        if (td5_ai_traffic_dynamic_parked(slot)) {
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 1;
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
            trf_brake_note(slot, actor, TRF_BRK_PARKED, "");
            return;
        }
    } else {
        td5_ai_recycle_traffic_actor();
    }

    /* [S20 AntiFreeze] un-stick a traffic car that the faithful recovery brake
     * has frozen and the player-relative recycle can't reach (parked player). */
    traffic_smart_antifreeze(slot, actor, rs);

    /* [TRAFFIC OFF-ROAD 2026-10-03] Recover a car the segment-edge containment has
     * left stranded outside the road (see td5_ai_traffic_note_offroad). This is a
     * SEPARATE net from the stuck detector below: that one requires SPAN_RAW frozen
     * AND |speed| < 0x1000, so it is blind to a stranded car that still creeps or
     * whose span oscillates by one -- which is what "stopped sideways / grinding
     * walls" looks like in the log. Reset in place (realign, clear velocity, reseed
     * progress) exactly like the stuck path; dynamic traffic additionally relocates a
     * car that strands twice in quick succession rather than thrashing one spot. */
    if (trf_offroad_fix_enabled() && slot >= g_traffic_slot_base &&
        slot < TD5_MAX_TOTAL_ACTORS &&
        s_trf_offroad_ticks[slot] >= TRF_OFFROAD_TICKS &&
        !g_actor_broken_down[slot] &&
        !(g_cop_is_cop[slot] && g_cop_phase[slot] != COP_IDLE)) {
        unsigned since = (s_last_offroad_frame[slot] != 0)
            ? (g_ai_frame_counter - s_last_offroad_frame[slot]) : 0xFFFFFFFFu;
        s_last_offroad_frame[slot] = g_ai_frame_counter ? g_ai_frame_counter : 1u;
        if (since < 300u && td5_ai_traffic_dynamic_active() && !g_cop_is_cop[slot]) {
            s_trf_dyn_state[slot] = TRF_DYN_FADE_OUT;   /* relocate, don't thrash */
            TD5_LOG_I(LOG_TAG,
                "traffic_offroad: slot=%d RE-STRANDED at span=%d -> despawn/relocate",
                slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW));
        } else {
            traffic_force_unstick(slot, actor, rs);
            TD5_LOG_I(LOG_TAG,
                "traffic_offroad: slot=%d recovered at span=%d after %u off-road ticks",
                slot, (int)ACTOR_I16(actor, ACTOR_SPAN_RAW),
                (unsigned)s_trf_offroad_ticks[slot]);
        }
        s_trf_offroad_ticks[slot] = 0;
    }

    /* [DIAG+FIX 2026-07-07] Stuck detector + universal unstick backstop. Tracks
     * per-slot span progress; under TD5RE_TRAFFIC_DIAG it edge-logs STUCK/UNSTUCK
     * with the freeze cause, and under TD5RE_TRAFFIC_UNSTICK (default ON) it
     * force-resets a car that has made no progress for ~3s so it rejoins the flow
     * — covering the low-speed wedges (recovery_stage==0) that AntiFreeze and
     * collision-escape both miss. An actively-chasing cop is never reset. */
    if ((traffic_diag_enabled() || traffic_unstick_enabled()) &&
        slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        static int16_t  s_stuck_last_span[TD5_MAX_TOTAL_ACTORS];
        static uint16_t s_stuck_ticks[TD5_MAX_TOTAL_ACTORS];
        static uint8_t  s_stuck_logged[TD5_MAX_TOTAL_ACTORS];
        static uint32_t s_last_reset_frame[TD5_MAX_TOTAL_ACTORS];
        if (!s_trf_sd_init) {
            for (int z = 0; z < TD5_MAX_TOTAL_ACTORS; z++) {
                s_stuck_last_span[z] = ACTOR_I16(actor_ptr(z), ACTOR_SPAN_RAW);
                s_stuck_ticks[z] = 0; s_stuck_logged[z] = 0;
                s_last_reset_frame[z] = 0;
            }
            s_trf_sd_init = 1;
        }
        int16_t cur_span = ACTOR_I16(actor, ACTOR_SPAN_RAW);
        int32_t lspd     = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
        if (s_div_wait_on[slot]) {
            s_stuck_ticks[slot] = 0;   /* [round F FD feature 5] waiting for a racer on a one-lane side is not stuck */
        } else if (cur_span == s_stuck_last_span[slot] && lspd < 0x1000 && lspd > -0x1000) {
            s_stuck_ticks[slot]++;
            if (traffic_diag_enabled() && s_stuck_ticks[slot] == 60 &&
                !s_stuck_logged[slot]) {
                s_stuck_logged[slot] = 1;
                TD5_LOG_W(LOG_TAG,
                    "traffic_diag STUCK: slot=%d span=%d ~60t no-progress lspd=%d "
                    "recovery_stage=%d brake=%d cop=%d phase=%d",
                    slot, (int)cur_span, lspd, g_traffic_recovery_stage[slot],
                    (int)ACTOR_U8(actor, ACTOR_BRAKE_FLAG),
                    (int)g_cop_is_cop[slot], (int)g_cop_phase[slot]);
            }
            /* [FIX] force-unstick after ~90 ticks (3s), unless it's an
             * actively-chasing cop (leave the chase alone) or already broken. */
            if (traffic_unstick_enabled() && s_stuck_ticks[slot] >= 90 &&
                !g_actor_broken_down[slot] &&
                !(g_cop_is_cop[slot] && g_cop_phase[slot] != COP_IDLE)) {
                /* If this slot re-wedged shortly after a previous reset, an
                 * in-place reset clearly isn't clearing the obstacle (a hotspot
                 * pinch). Escalate to a full despawn so the distance spawner
                 * relocates the car elsewhere instead of thrashing at one spot. */
                unsigned since = (s_last_reset_frame[slot] != 0)
                    ? (g_ai_frame_counter - s_last_reset_frame[slot]) : 0xFFFFFFFFu;
                s_last_reset_frame[slot] = g_ai_frame_counter ? g_ai_frame_counter : 1u;
                if (since < 150u && td5_ai_traffic_dynamic_active() &&
                    !g_cop_is_cop[slot]) {
                    s_trf_dyn_state[slot] = TRF_DYN_FADE_OUT;   /* relocate */
                    TD5_LOG_I(LOG_TAG,
                        "traffic_unstick: slot=%d RE-WEDGED at span=%d -> despawn/relocate",
                        slot, (int)cur_span);
                } else {
                    traffic_force_unstick(slot, actor, rs);
                    TD5_LOG_I(LOG_TAG,
                        "traffic_unstick: slot=%d FORCE-reset at span=%d after %u stuck ticks",
                        slot, (int)cur_span, (unsigned)s_stuck_ticks[slot]);
                }
                s_stuck_ticks[slot]  = 0;
                s_stuck_logged[slot] = 0;
                cur_span = ACTOR_I16(actor, ACTOR_SPAN_RAW);
            }
        } else {
            if (traffic_diag_enabled() && s_stuck_logged[slot])
                TD5_LOG_I(LOG_TAG,
                    "traffic_diag UNSTUCK: slot=%d span=%d after %u ticks",
                    slot, (int)cur_span, (unsigned)s_stuck_ticks[slot]);
            s_stuck_ticks[slot] = 0;
            s_stuck_logged[slot] = 0;
        }
        s_stuck_last_span[slot] = cur_span;
    }

    /* [S20 smart-traffic] periodic diagnostic dump (one slot, every ~300 frames)
     * so the before/after trace can confirm which behaviours actually fired. */
    if (g_td5.ini.traffic_smart && slot == g_traffic_slot_base &&
        (g_ai_frame_counter % 300u) == 0u) {
        TD5_LOG_I(LOG_TAG,
                  "traffic_smart_stat: react=%d ease_difflane=%d ease_lanechg=%d "
                  "single_lane=%d no_clear=%d slow_lane=%d wallnudge=%d",
                  s_smart_stat.react_calls, s_smart_stat.ease_diff_lane,
                  s_smart_stat.ease_lane_change, s_smart_stat.blocked_single_lane,
                  s_smart_stat.no_clear_lane, s_smart_stat.slow_lane_change,
                  s_smart_stat.wall_nudges);
    }

    /* [BRANCH MERGE REALIGN 2026-09-12] A traffic car that has just crossed the
     * corridor<->main-road boundary (SPAN_RAW crossing the ring threshold: a
     * branch car has SPAN_RAW >= ring, a main-road car < ring) inherits its old
     * heading from the road it was on. At the merge the new span's route heading
     * can differ from the car's integrated yaw by more than 90 deg, which makes
     * Stage 2 below arm the heading-recovery latch and Stage 3 then brakes the car
     * until recycle -- the reported "cars leaving a branch stall / go off-road /
     * snap / jump lanes" at the branch->main merge. Snap the yaw to the new span's
     * tangent (exactly as placement does) and clear any recovery/stuck latch so
     * the car re-joins the flow smoothly on the crossing tick instead of tripping
     * the recovery brake. Traffic-only; shares the existing branch-traffic knob
     * (TD5RE_BRANCH_TRAFFIC_FIX=0 restores the old behaviour for A/B). Fires only
     * on the single tick the boundary is crossed. */
    /* [MERGE REALIGN OFF 2026-09-29] The yaw snap below is now OFF by default
     * (TD5RE_TRAFFIC_MERGE_REALIGN=1 restores it). It turned the car to the new
     * span's tangent in ONE tick at every corridor<->main crossing: a visible
     * abrupt turn entering a fork, and on the rejoin span (type 11, corridor-side
     * sub-lane) it left the car ~135 deg off the main route, so it armed recovery
     * and stalled. The stall it was added for came from the frozen
     * span_normalized (fixed 2026-09-29) and the corridor heading reference. */
    if (trf_merge_realign_enabled() &&
        branch_traffic_fix_enabled() && td5_ai_traffic_dynamic_active() &&
        slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
        int ring = td5_track_get_ring_length();
        int cur  = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
        if (ring > 0 && s_prev_span_valid[slot]) {
            int prev = (int)s_prev_span_raw[slot];
            /* corridor<->main crossing = the ">= ring" side changed */
            if ((prev >= ring) != (cur >= ring)) {
                td5_track_compute_heading_traffic((TD5_Actor *)actor);
                if (rs[RS_ROUTE_DIRECTION_POLARITY])
                    ACTOR_I32(actor, ACTOR_YAW_ACCUM) += 0x80000;  /* oncoming 180 flip */
                g_traffic_recovery_stage[slot] = 0;
                rs[RS_RECOVERY_STAGE]          = 0;
                if (slot < TD5_MAX_TOTAL_ACTORS) s_traffic_stuck_frames[slot] = 0;
                TD5_LOG_I(LOG_TAG,
                          "traffic_branch_merge_realign: slot=%d prev_raw=%d cur_raw=%d "
                          "ring=%d polarity=%d (yaw snapped to new span tangent)",
                          slot, prev, cur, ring, (int)rs[RS_ROUTE_DIRECTION_POLARITY]);
            }
        }
        s_prev_span_raw[slot]   = (int16_t)cur;
        s_prev_span_valid[slot] = 1;
    }

    /* --- Stage 2: Heading misalignment check ---
     * [CONFIRMED @ 0x00435EA6-0x00435FA8]
     * The original reads ref_slot = rs[RS_SLOT_INDEX] (EBX+0xD4), then
     * loads span_normalized + yaw_accum from actor_ptr(ref_slot). For traffic
     * ref_slot == param_1 so behaviour is the same, but the port follows the
     * original dispatch path. */
    ref_slot = rs[RS_SLOT_INDEX];
    if (ref_slot < 0 || ref_slot >= TD5_MAX_TOTAL_ACTORS) ref_slot = slot;
    ref_actor = actor_ptr(ref_slot);

    {
        const uint8_t *rb = td5_ai_route_table(rs[RS_ROUTE_TABLE_PTR]);
        int16_t ref_span_norm = ACTOR_I16(ref_actor, ACTOR_SPAN_NORMALIZED);
        /* [GEO FREE ROAM F2-A / F0b crash risk 2] ">= 0" alone read past the end of the table
         * for a synthetic id or a stale span from a longer previous track */
        if (rb && ref_span_norm >= 0 && td5_ai_route_span_valid(rs[RS_ROUTE_TABLE_PTR], (int)ref_span_norm)) {
            route_byte_val = (int32_t)rb[(size_t)(unsigned)ref_span_norm * 3u + 1u];
        } else {
            route_byte_val = 0;
        }
    }
    heading_shifted       = ACTOR_I32(ref_actor, ACTOR_YAW_ACCUM) >> 8;
    /* Original sequence at 0x435ED8-0x435EF2 computes
     *   tmp = route_byte * 0x102C
     *   tmp = (tmp + (tmp >> 31 & 0xFF)) >> 8
     * which is signed div-by-256 with arithmetic rounding toward zero. */
    {
        int32_t tmp = route_byte_val * 0x102C;
        route_heading_shifted = (tmp + ((tmp >> 31) & 0xFF)) >> 8;
    }
    /* Polarity = gActorRouteDirectionPolarity (dword 0x3F) per
     * UpdateTrafficRoutePlan @ 0x00435ef4. Prior port read dword 0x25 which
     * has no references in the original — the polarity branch was reading
     * a zero-init field that was never written. */
    polarity = rs[RS_ROUTE_DIRECTION_POLARITY];

    /* See 0x435EFD-0x435F18:
     *   ECX = (heading - route_heading) - 0x800           ; (signed)
     *   ECX = ECX & 0xFFF
     *   EAX = (ECX + 0xFFFFF800) & 0xFFF  ; = (ECX - 0x800) & 0xFFF
     *   EAX = (-EAX) & 0xFFF
     * which is the "negated heading delta" used in the polarity==0 test. */
    {
        uint32_t ecx = ((uint32_t)(heading_shifted - route_heading_shifted)) - 0x800u;
        uint32_t eax;
        ecx &= 0xFFFu;
        eax = (ecx - 0x800u) & 0xFFFu;
        eax = ((uint32_t)(-(int32_t)eax)) & 0xFFFu;
        hdelta_neg = (int32_t)eax;
    }

    if (polarity == 0) {
        hdelta = hdelta_neg;
    } else {
        /* 0x435F69: polarity != 0 path subtracts another 0x800 (= flip 180 deg). */
        hdelta = (int32_t)(((uint32_t)hdelta_neg - 0x800u) & 0xFFFu);
    }

    /* Original 0x435F2B JLE 0x400 + 0x435F32 JGE 0xC00 implement strict bounds:
     * body fires for hdelta in (0x400, 0xC00) exclusive. */
    /* [CORRIDOR HEADING REF 2026-09-29] On a branch corridor (span_raw >= ring)
     * span_normalized is the PARALLEL MAIN span from the segment table, so the
     * route byte read above is the main road's heading, which can differ from the
     * corridor's by ~150 deg right after a fork (Newcastle 762 vs main 475:
     * hdelta 0x6B1). A car correctly following the corridor then armed the
     * misalignment brake every tick and stalled at the corridor entrance. Skip
     * the arm there; a genuinely stuck branch car is still handled by the
     * AntiFreeze / unstick path. Knob shares TD5RE_BRANCH_TRAFFIC_FIX. */
    if (branch_traffic_fix_enabled() && slot >= g_traffic_slot_base &&
        td5_track_get_ring_length() > 0 &&
        (int)ACTOR_I16(actor, ACTOR_SPAN_RAW) >= td5_track_get_ring_length())
        hdelta = 0;
    if (hdelta > 0x400 && hdelta < 0xC00) {
        /* [FAITHFUL 0x435F2B] The original arms UNCONDITIONALLY here — no
         * `recovery_stage == 0` guard (the port-only guard was removed with the
         * decrement above). Re-arming each tick to a fresh (world_z & 7)|1 value
         * matches the original; the latch stays non-zero until queue-recycle. */
        /* Original at 0x435F34/0x435F81: reads DAT_004ab30c = actor[0].world_pos_z
         * (g_actor_base + 0x204). Used as a pseudo-random source for the
         * recovery stage. */
        int32_t seed_src = 0;
        if (g_actor_base) {
            seed_src = ACTOR_I32(actor_ptr(0), ACTOR_WORLD_POS_Z);
        }
        g_traffic_recovery_stage[slot] = (int)(seed_src & 7);
        if (g_traffic_recovery_stage[slot] == 0)
            g_traffic_recovery_stage[slot] = 1;
        /* Observability (fix-1780404735): rate-limited. The original re-arms
         * UNCONDITIONALLY every tick a car is in the (0x400,0xC00) heading band,
         * so a stuck (e.g. remap-miss / origin-placed) actor arms every frame —
         * log at most every 30 frames per the bail log to avoid flooding while
         * keeping the arm→brake→recycle cycle visible for diagnosis. */
        if ((g_ai_frame_counter % 30u) == 0u) {
            TD5_LOG_I(LOG_TAG,
                      "traffic_recovery_arm: slot=%d hdelta=0x%X polarity=%d stage=%d "
                      "span_raw=%d (brakes until recycle >0x28 spans behind player)",
                      slot, hdelta, polarity, g_traffic_recovery_stage[slot],
                      (int)ACTOR_I16(actor, ACTOR_SPAN_RAW));
        }
        /* Slot 9 special-encounter audio cleanup. */
        if (slot == 9) {
            if (polarity == 0) {
                if (!g_td5.wanted_mode_enabled) {
                    /* StopTrackedVehicleAudio @ 0x00440AE0 */
                    td5_sound_stop_tracked_vehicle_audio();
                }
                /* 0x435F5D: only the polarity==0 branch clears the handle. */
                g_encounter_tracked_handle = -1;
            } else {
                if (!g_td5.wanted_mode_enabled) {
                    /* StopTrackedVehicleAudio — handle NOT cleared in this branch. */
                    td5_sound_stop_tracked_vehicle_audio();
                }
            }
        }
    }

    /* --- Stage 3: Edge-of-track / recovery bail-out ---
     * [CONFIRMED @ 0x00435FAA-0x00436019]
     * Original condition (Ghidra):
     *   sVar5 = field_0x80 (ACTOR_SPAN_RAW)   (param_1 actor)
     *   bail if: ((sVar5 < 3 || g_trackTotalSpanCount - 8 <= sVar5) &&
     *             rs[RS_ROUTE_TABLE_SELECTOR] == 0)
     *         || rs[RS_SCRIPT_SPEED_PARAM] != 0   (g_actor_traffic_recovery_stage)
     *         || g_traffic_recovery_stage[slot] != 0   (DAT_004afbe8) */
    {
        int16_t span_raw = ACTOR_I16(actor, ACTOR_SPAN_RAW);
        int ring_length = td5_track_get_ring_length();
        /* [dynamic-traffic OnCircuits] the near-edge brake is P2P track-END
         * logic (orig g_trackTotalSpanCount-8 guard); on a CIRCUIT spans
         * [ring-8..ring)+[0..3) are just the lap line and braking there would
         * stall every traffic car once per lap. Inert for faithful mode —
         * the original never has circuit traffic to begin with. */
        int near_edge = (g_td5.track_type != TD5_TRACK_CIRCUIT) &&
                        (span_raw < 3 || (ring_length > 0 && span_raw >= ring_length - 8));
        int on_canonical = (rs[RS_ROUTE_TABLE_SELECTOR] == 0);

        if ((near_edge && on_canonical)
            || rs[RS_SCRIPT_SPEED_PARAM] != 0
            || g_traffic_recovery_stage[slot] != 0) {
            /* LAB_004366c7: brake = 1, encounter_steer = 0, return */
            ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 1;
            ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
            trf_brake_note(slot, actor, TRF_BRK_BAIL,
                           (g_traffic_recovery_stage[slot] != 0) ? "latch" : "near_edge");
            /* Observability (fix-1780404735): rate-limited so a latched actor
             * braking-until-recycle is visible without per-tick spam. Only logs
             * the recovery-latch cause (not the faithful near-edge/script bails). */
            if (g_traffic_recovery_stage[slot] != 0 &&
                (g_ai_frame_counter % 30u) == 0u) {
                TD5_LOG_I(LOG_TAG,
                          "traffic_recovery_bail: slot=%d stage=%d span_raw=%d "
                          "(braking, awaiting recycle)",
                          slot, g_traffic_recovery_stage[slot], (int)span_raw);
            }
            return;
        }
    }

    /* --- Stage 4: Normal driving -- cruise throttle (orig constant 0x3C=60) ---
     * S06 2026-06-04: derive the cruise throttle from the traffic vehicle's OWN
     * carparam top speed so different traffic cars move at car-appropriate speeds
     * instead of one difficulty-independent constant. The traffic dynamics are a
     * simplified force balance (no torque curve / +0x74 cap), so we scale the
     * emergent cruise command by the car's top-speed ratio vs a baseline, clamped
     * to a sane band. Gated by [GameOptions] AIAccelFromCar; falls back to the
     * faithful 0x3C when off or the carparam is unavailable. */
    int cruise = 0x3C;
    if (g_td5.ini.ai_accel_from_car) {
        int top = td5_physics_get_carparam_top_speed(slot);
        if (top > 0) {
            const int baseline_top = 950;   /* ~mid of the carparam top-speed range */
            int scaled = (0x3C * top) / baseline_top;
            if (scaled < 0x2A) scaled = 0x2A;   /* ~0.70x floor */
            if (scaled > 0x4E) scaled = 0x4E;   /* ~1.30x ceiling */
            cruise = scaled;
        }
    }
    /* [dynamic-traffic] cruise-speed scale ([Traffic] SpeedScale %, default
     * 150). The traffic dynamics (IntegrateVehicleFrictionForces port) feed
     * throttle = cruise*4 into a linear force balance, so the emergent top
     * speed tracks this scale. Applied BEFORE the SmartAI car-following ease
     * so queueing behind a slower car still slows the follower. */
    if (td5_ai_traffic_dynamic_active()) {
        cruise = (cruise * g_td5.ini.traffic_dyn_speed_pct) / 100;
        if (cruise > 0xB4) cruise = 0xB4;   /* 3x faithful — int16 cmd, sane ceiling */
    }
    /* [SmartAI] car-following: ease the cruise throttle when a car sits close
     * ahead in the same lane so traffic queues instead of nose-to-tail tunnelling.
     * Scope choice = opponents + traffic, so traffic shares the smart brain. */
    if (td5_ai_smart_active()) {
        int cscale = td5_ai_smart_traffic_cruise_scale(slot);
        cruise = (cruise * cscale) >> 8;
        if (cruise < 0) cruise = 0;
    }
    /* [KEEP-A-LANE-FREE RUNTIME 2026-10-03] Break an abreast pair that is walling a
     * 2-lane road: the deterministic yielder eases off until the pair is staggered.
     * See trf_unwall_should_yield. Applied after the cruise scales so it composes
     * with them, and before the ray brain so a wall/corner brake still wins. */
    if (trf_unwall_should_yield(slot)) {
        cruise = (cruise * TRF_UNWALL_SCALE) / 100;
        if (cruise < 0x14) cruise = 0x14;   /* keep it rolling, never a dead stop */
    }
    ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)cruise;
    ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 0;

    /* RAY BRAIN for traffic: slow into bends and brake if aimed at a wall, using
     * the same forward ray sensor as the racers. Floors keep traffic rolling;
     * lane selection still comes from the S20 / smart_traffic_lane chooser. */
    if (td5_ai_smart_active() && g_td5.ini.smart_ai_rays) {
        int tsc = td5_track_get_span_count();
        if (tsc > 0) {
            int   tspan = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
            float tsk   = td5_ai_smart_skill(slot);
            SmartCorner tco; smart_corner_eval(slot, tspan, tsc, 0.5, tsk, &tco);
            if (tco.speed_cap < 0.999) {
                int cc = (int)((double)cruise * tco.speed_cap);
                if (cc < 0x14) cc = 0x14;     /* keep traffic moving */
                cruise = cc;
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)cruise;
            }
            SmartSense tse; smart_sense(slot, tspan, tsc, tsk, &tse);
            if (tse.wall_imminent && trf_wall_ray_enabled() &&
                ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED) > trf_wall_ray_min_speed()) {
                ACTOR_U8(actor, ACTOR_BRAKE_FLAG)       = 1;
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
                if (brake_why == TRF_BRK_NONE) brake_why = TRF_BRK_WALLRAY;
                if ((g_ai_frame_counter % 90u) == 0u)
                    TD5_LOG_I(LOG_TAG, "smart_ray_traffic_wall: slot=%d span=%d front=%.0f",
                              slot, tspan, tse.front_clear);
            }
        }
    }

    /* [round F FD feature 5] ONE-LANE ONCOMING SIDE (Mariano, 2026-12-05, option 1): an oncoming car about to ENTER a
     * divided stretch's one-lane oncoming carriageway stops and waits on the full-width road short of the rejoin (in
     * its oncoming lane, within 6 spans) while a racer that is moving is inside that carriageway or within
     * TD5RE_TRAFFIC_DIV_WAIT spans (default 30, 0 = off) of its mouth; and no traffic is spawned inside one (see
     * trf_dyn spawn). In one lane no AI can get round a head-on, and the wreck left plugged the lane for the rest of
     * the race (seeds 2029, 2031). Waiting INSIDE the lane was tried and dropped: the waiting car blocked the racer it
     * waited for. The waiting car stays a solid car: a player who drives into it hits it. A car still in a down-track
     * lane is not held, so the lane chooser (td5_ai.c, the split bar) can bring it across first. Applied last. */
    {
        static int s_wait_spans = -1;
        const int traw = (int)ACTOR_I16(actor, ACTOR_SPAN_RAW);
        int waiting = 0;
        if (s_wait_spans < 0) s_wait_spans = td5_env_int("TD5RE_TRAFFIC_DIV_WAIT", 30, 0, 400);
        if (s_wait_spans > 0 && slot >= g_traffic_slot_base && slot < TD5_MAX_TOTAL_ACTORS &&
            route_state(slot)[RS_ROUTE_DIRECTION_POLARITY] != 0) {
            int c0, c1, Fm, non, r, near_r = -1;
            if (td5_track_div_after_rejoin(traw, &c0, &c1, &Fm, &non) && non == 1 && traw - (c1 - c0 + Fm + 2) <= 6 &&
                (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX) < non) {
                for (r = 0; r < g_traffic_slot_base && near_r < 0; r++) {
                    char *ra = actor_ptr(r);
                    const int rr = (int)ACTOR_I16(ra, ACTOR_SPAN_RAW);
                    const int32_t rv = ACTOR_I32(ra, ACTOR_LONGITUDINAL_SPEED);
                    if (!ai_peer_is_present(r) || rv < 0x2000) continue;   /* a parked / stalled racer holds nothing */
                    if ((rr >= c0 && rr <= c1) || (rr <= Fm && rr >= Fm - s_wait_spans)) near_r = r;
                }
            }
            if (near_r >= 0) {
                waiting = 1;
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = 0;
                ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 1;
                if (brake_why == TRF_BRK_NONE) brake_why = TRF_BRK_PEER;
                if (!s_div_wait_on[slot]) {
                    s_div_wait_n++;
                    TD5_LOG_I(LOG_TAG, "traffic_div_wait: slot=%d span=%d racer=%d at %d: waiting before the one-lane oncoming side",
                              slot, traw, near_r, (int)ACTOR_I16(actor_ptr(near_r), ACTOR_SPAN_RAW));
                }
            }
        }
        if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) s_div_wait_on[slot] = (uint8_t)waiting;
    }

    /* --- Stage 5: Compute target span and deviation
     * [CONFIRMED @ 0x00435F0A-0x004364CA]
     *
     * Original UpdateTrafficRoutePlan computes LEFT/RIGHT deviation to the
     * next-span waypoint and writes them to route_state +0x58/+0x5c (=
     * RS_LEFT_DEVIATION/RS_RIGHT_DEVIATION). UpdateActorSteeringBias @
     * 0x004340C0 then reads these and writes steering_command (+0x30C).
     *
     * CRITICAL: the original calls InitActorTrackSegmentPlacement @ 0x00445F10
     * for the target point, NOT SampleTrackTargetPoint @ 0x00434800. These are
     * two DIFFERENT geometries:
     *   - InitActorTrackSegmentPlacement: 4-vertex barycenter of the sub_lane
     *     cell at (target_span, sub_lane_index). Uses DAT_00474E40 (spawn
     *     table). Traffic uses this. Port equivalent: td5_track_get_span_lane_world.
     *   - SampleTrackTargetPoint: route_byte interpolation between left rail
     *     and left+lane_count vertex of the whole span. Uses DAT_00473C68 (AI
     *     target table). AI racers use this. Port equivalent: td5_track_sample_target_point.
     *
     * The prior port routed traffic through sample_target_point, so traffic
     * aimed at the road center instead of its assigned sub-lane. On multi-lane
     * Moscow segments this pulled the chasing target into the opposite lane,
     * which drives the bicycle-model steering_command toward the neighbouring
     * rail and clips walls. The original also does NOT apply RS_TRACK_OFFSET_BIAS
     * (peer-avoidance perpendicular offset) to the traffic target — that is a
     * racer-only behaviour inside 0x00434800.
     *
     * Traffic peek-ahead is span+1 forward / span-1 reverse (racer uses span+4).
     *
     * BUG FIXED (2026-04-25): The original uses field_0x82 (ACTOR_SPAN_NORMALIZED)
     * for the jump-table lookup, NOT field_0x80 (ACTOR_SPAN_RAW). On branch roads
     * the raw span holds the branch index (>= ring_length) while the normalized
     * span is the main-road equivalent — using raw caused the remap walker to miss
     * every entry (branch indices are always outside the main-road range_lo values).
     * [CONFIRMED @ 0x00435F6A: Ghidra "iVar14 = field_0x82; iVar8 = iVar14 + 1"]
     *
     * BUG FIXED (2026-04-25): When the remap walker finds a branch match AND the
     * actor's raw span (field_0x80) is still on main road (< ring_length) AND the
     * branch target span is also on main road (<= ring_length), the original adjusts
     * sub_lane by (current_sub_lane - cur_span_lane_count). This accounts for the
     * lane-count difference between the junction span and the branch entry span so
     * that the traffic actor aims at the correct sub_lane cell.
     * [CONFIRMED @ 0x004361C0-0x004361D8: Ghidra "local_4 -= uVar6" path]
     *
     * Sub_lane ±1 adjustments at 0x004361B8/0x0043627C only fire on lane-count
     * mismatches between adjacent strips, which are rare. */
    {
        int16_t span_norm = ACTOR_I16(actor, ACTOR_SPAN_NORMALIZED); /* field_0x82 */
        int16_t span_raw  = ACTOR_I16(actor, ACTOR_SPAN_RAW);        /* field_0x80 */
        int span_count = td5_track_get_span_count();
        int ring_length = td5_track_get_ring_length();
        if (span_count > 0 && span_norm >= 0) {
            int lookup_span;    /* junction lookup span (norm-based, matches orig 0x00435F6A) */
            int fallback_span;  /* no-junction-match target (raw-based, matches orig 0x0043614c /
                                 * 0x004362C6 — `iVar8 = iVar10 + 1` / `iVar8 = iVar7 - 1` where
                                 * iVar10/iVar7 = span_raw). */
            if (polarity == 0) {
                /* [CONFIRMED @ 0x00435F6A] iVar14=field_0x82; iVar8 = iVar14 + 1 */
                lookup_span = ((int)span_norm + 1) % span_count;
                /* [CONFIRMED @ 0x0043614c] iVar10 = field_0x80 (span_raw); iVar8 = iVar10 + 1 */
                fallback_span = ((int)span_raw + 1) % span_count;
                if (fallback_span < 0) fallback_span += span_count;
            } else {
                lookup_span = (int)span_norm - 1;
                if (lookup_span < 0) lookup_span += span_count;
                /* [CONFIRMED @ 0x004362C6] iVar7 = field_0x80; iVar8 = iVar7 - 1 */
                fallback_span = (int)span_raw - 1;
                if (fallback_span < 0) fallback_span += span_count;
                if (fallback_span >= span_count) fallback_span -= span_count;
            }

            int is_canonical = (rs[RS_ROUTE_TABLE_SELECTOR] == 0);
            int remapped = td5_track_apply_target_span_remap(lookup_span,
                                                              is_canonical);
            /* [BUGFIX 2026-05-26 traffic-steer-saturation] When junction remap
             * does NOT fire (remapped == lookup_span), orig uses span_raw±1 as
             * target, NOT span_norm±1. Previously port used norm-based target
             * unconditionally; when actor's span_norm lagged span_raw (e.g. after
             * lap wrap or because normalize_wrap isn't called per-tick for traffic),
             * the target stayed anchored behind the actor's actual position →
             * deviation grew → steering cascade hit ±0x18000 emergency-snap and
             * saturated at -0x18000 within ~13s. Verified via Frida
             * tools/frida_traffic_compare.js: pre-fix slot 6 had 89.5% of ticks
             * at |steer|>50000 vs orig ~131 avg. */
            int remap_fired = (remapped != lookup_span);
            int target_span = remap_fired ? remapped : fallback_span;

            /* [RIGHT-BRANCH TRAFFIC FIX 2026-06-21 Part A] A car physically ON a
             * branch road (span_raw >= ring) overshoots the norm-based remap
             * target: span_norm lags span_raw there, so the target stays at the
             * car's own span and flips behind it -> ±0x18000 snap -> wall. Target
             * the ADJACENT branch span by raw so it advances WITH the car. Only
             * branch traffic; main-road cars keep the faithful norm-based remap. */
            int traffic_on_branch =
                branch_traffic_fix_enabled() && slot >= g_traffic_slot_base &&
                ring_length > 0 && (int)span_raw >= ring_length && span_count > 0;
            if (traffic_on_branch) {
                int adj = (polarity == 0) ? ((int)span_raw + 1)
                                          : ((int)span_raw - 1);
                if (adj < 0)           adj += span_count;
                if (adj >= span_count) adj -= span_count;
                target_span = adj;
            }

            /* [TRAFFIC FORK TARGET 2026-09-29] At a fork (type 8 forward / type 11
             * oncoming) the walker sends a car in the branch-side sub-lanes down the
             * corridor, but the target above is the next MAIN span, so the car was
             * steered across the gore nose into the wall. At a corridor end (type 10
             * / 9) raw+-1 is the NEXT corridor's first span or wraps to span 0.
             * Aim at the span the walker will actually use, with its sub-lane, and
             * hold that lane (no lane chooser) for the transition tick. */
            int fork_target = 0, fork_sub = 0;
            if (branch_traffic_fix_enabled() && slot >= g_traffic_slot_base) {
                int nx = td5_track_traffic_next_span((int)span_raw,
                             (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX),
                             polarity == 0, &fork_sub);
                if (nx >= 0) {
                    static int16_t s_fork_logged_span[TD5_MAX_TOTAL_ACTORS];
                    if (slot < TD5_MAX_TOTAL_ACTORS && s_fork_logged_span[slot] != span_raw) {
                        s_fork_logged_span[slot] = span_raw;
                        TD5_LOG_I(LOG_TAG, "traffic_fork_target: slot=%d raw=%d sub=%d pol=%d -> span=%d sub=%d",
                                  slot, (int)span_raw, (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX),
                                  (int)polarity, nx, fork_sub);
                    }
                    target_span = nx;
                    fork_target = 1;
                }
            }
            /* [MERGE LANE HOLD 2026-10-04] The fork target deliberately places the
             * car in the lane the walker will use on the rejoin span, but the hold
             * above only lasted the single transition tick. On a right-hand corridor
             * the rejoin mapping (sub + dst_lanes - cur_lanes) lands the car in the
             * OUTERMOST lane of the main road (Moscow 3105 -> 954: corridor sub 0/1
             * -> main sub 2/3 of 4), and td5_ai_smart_traffic_lane penalises lane 0
             * and lane N-1 by +0.6 -- so the very next tick the chooser pulled the
             * car straight out of the lane it had just been merged into. That is the
             * "unnecessary lane change at the rejoin". Keep the merged lane for a
             * short settle window instead. TD5RE_TRAFFIC_MERGE_HOLD=0 restores the
             * old one-tick hold. */
            if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS) {
                if (fork_target)
                    s_trf_merge_hold[slot] = (uint16_t)trf_merge_hold_ticks();
                else if (s_trf_merge_hold[slot] > 0)
                    s_trf_merge_hold[slot]--;
            }

            /* Target sub_lane: start with current sub_lane (default path). */
            int target_sub_lane = fork_target ? fork_sub
                                              : (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX);

            /* [TRAFFIC LANE BASE 2026-09-29] PORT-ONLY. The sub-lane index is
             * relative to each span's lane base (byte +3 high nibble); the
             * absolute lane is base + sub. Where a lane opens or closes on the
             * k=0 side the base moves, and the SAME sub index on the next span is
             * the lane beside. Moscow 3472 -> 3473 (1930 corridor end): a 368-wide
             * k=0 sliver closes, base 11 -> 12, so 3472 lane 1 continues as 3473
             * lane 0. Aiming at 3473 lane 1 put the target 1290 units sideways
             * over a ~1300 span (ta ~41 deg off the road) and cars pinned
             * themselves on the outer rail at v~0. The lookahead below already
             * keeps the absolute lane; do the same for the primary target.
             * TD5RE_TRAFFIC_LANE_BASE=0 restores the raw sub index. */
            if (!fork_target && trf_lane_base_enabled() &&
                branch_traffic_fix_enabled() && slot >= g_traffic_slot_base &&
                target_span != (int)span_raw) {
                int tl = td5_track_get_span_lane_count(target_span);
                int ts = td5_track_span_lane_base((int)span_raw) + target_sub_lane
                       - td5_track_span_lane_base(target_span);
                if (ts < 0) ts = 0;
                if (tl > 0 && ts >= tl) ts = tl - 1;
                target_sub_lane = ts;
            }

            /* [CONFIRMED @ 0x004361B8-0x004361D8]
             * When the remap found a branch target AND the actor is still on the
             * main road (raw < ring_length) AND the target is also within main road
             * bounds (target <= ring_length), adjust sub_lane by subtracting the
             * current span's lane count. This shifts the target cell to match
             * the branch entry sub_lane index.
             * Condition "iVar7 <= g_trackTotalSpanCount" in Ghidra uses <=, meaning
             * the branch target must be <= ring_length (inclusive, since ring_length
             * is the first branch index). */
            if (remap_fired &&                      /* junction remap fired */
                (int)span_raw < ring_length &&       /* actor on main road */
                target_span <= ring_length) {        /* target on/at branch edge */
                int cur_lane_count = td5_track_get_span_lane_count((int)span_norm);
                if (cur_lane_count > 0 && target_sub_lane >= cur_lane_count) {
                    target_sub_lane -= cur_lane_count;
                }
            }

            /* [S20 smart-traffic] AvoidSlowLane + situational lane change:
             * adjust the faithful target sub-lane toward a faster / clearer
             * lane. No-op when disabled / single-lane.
             *
             * [RIGHT-BRANCH TRAFFIC FIX 2026-06-21 Part C] Skip the chooser on a
             * branch road: it flip-flops the target sub-lane 0<->1 tick to tick,
             * and on a narrow (2-3 lane) branch that lateral jitter jerks the
             * 1-span-lookahead steering and the car fishtails into the rail. Hold
             * the car's current lane there; the wall-nudge below still keeps an
             * edge lane off the rail, and branches are short so we lose nothing.
             *
             * [MERGE LANE HOLD 2026-10-04] also hold the lane for a short settle
             * window after a fork/corridor merge, so the chooser's edge-lane
             * penalty cannot immediately undo the merge the walker just made. */
            if (!traffic_on_branch && !fork_target &&
                !(slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS && s_trf_merge_hold[slot] > 0)) {
                if (td5_ai_smart_active()) {
                    /* [SmartAI] unified lane brain for traffic: score lanes by
                     * surface/occupancy/wall/change-cost (±1 step). Replaces the
                     * S20 react-to-nearest-peer chooser. */
                    target_sub_lane = td5_ai_smart_traffic_lane(
                        slot, target_span,
                        td5_track_get_span_lane_count(target_span),
                        target_sub_lane, polarity);
                } else {
                    target_sub_lane = traffic_smart_choose_lane(
                        slot, target_span,
                        td5_track_get_span_lane_count(target_span), target_sub_lane);
                }

                /* [TRAFFIC BATTLE EVASIVE 2026-07-23] After the normal chooser,
                 * bias one lane away from the nearest racer when EVASIVE TRAFFIC
                 * is armed. Independent of the smart/SmartAI gate above so it
                 * applies whichever chooser ran. Skips branch spans (lane indices
                 * are unstable there). */
                target_sub_lane = trf_battle_evade_lane(
                    slot, target_span,
                    td5_track_get_span_lane_count(target_span), target_sub_lane);
            }

            /* [RIGHT-BRANCH TRAFFIC FIX 2026-06-21] The held branch lane must be
             * valid for the raw-based target span (raw±1 may have a different
             * lane count than the car's current span). */
            /* [TRAFFIC LANE TAPER 2026-09-29] Leave a lane that ends ahead in time
             * (see td5_track_traffic_taper_lane).
             *
             * [TAPER ON BRANCHES 2026-10-03] The taper used to be skipped on a branch
             * corridor, inheriting the `!traffic_on_branch` gate from the LATERAL
             * CHOOSER above (which is skipped there because it jitters the target lane
             * tick to tick on a narrow branch). The taper is not a jitter source -- it
             * is the monotone "leave the lane that ends ahead" rule -- and corridors are
             * exactly where lanes end: Newcastle's fork-B corridor (ring=634) runs 4
             * lanes at spans 741/742 and drops to 3 at the type-6 span 743. With the
             * taper off there, a car in sub-lane 3 kept aiming at a lane that does not
             * exist on 744 and was steered past the right curb; the measured result was
             * slot 13 parked 4565 units outside the corridor's right rail for ~27 s
             * (825 ticks of outer_offseg at span 741, A=(8270,-17784) B=(6872,-15986)),
             * with spans 741-744 the top stuck spans of the whole run. The corridor is a
             * contiguous span run, so the taper walks it the same as the main road and
             * stops at junction types 8-11 on its own. TD5RE_TRAFFIC_TAPER_BRANCH=0
             * restores the old skip. */
            if ((!traffic_on_branch || trf_taper_branch_enabled()) &&
                !fork_target && trf_taper_enabled() &&
                branch_traffic_fix_enabled() && slot >= g_traffic_slot_base) {
                target_sub_lane = td5_track_traffic_taper_lane(
                    (int)span_raw, target_span, target_sub_lane, polarity == 0, 6);
            }

            /* [TRAFFIC FORK CHOICE 2026-09-29] Traffic never decided anything at a
             * fork: it followed whatever lane it was in, and because the road
             * widens toward the main side before a fork (Newcastle 470-474) almost
             * every car ended up on the main road. It also changed sides at the
             * last moment (1-span steering lookahead), so it swerved or hit the
             * edge entering the fork. Roll once per fork (TD5RE_TRAFFIC_BRANCH_PCT,
             * default 50) when it comes within 12 spans, then keep the target lane
             * inside that side's lanes as soon as they exist on the target span, so
             * the lane change is early and gradual. The walker still decides the
             * road by sub-lane at the fork, so steering and walker agree. */
            if (!traffic_on_branch && !fork_target &&
                branch_traffic_fix_enabled() && slot >= g_traffic_slot_base &&
                slot < TD5_MAX_TOTAL_ACTORS) {
                int mlo, mhi, blo, bhi;
                int fs = td5_track_traffic_fork_ahead((int)span_raw, polarity == 0, 12,
                                                      &mlo, &mhi, &blo, &bhi);
                if (fs >= 0) {
                    int lo, hi, tb, tn, abs_l;
                    if (!s_fork_choice_init) trf_fork_choice_reset(-1);
                    if (s_fork_choice_span[slot] != fs) {
                        s_fork_choice_span[slot] = (int16_t)fs;
                        s_fork_choice_br[slot] =
                            ((int)(trf_dyn_rand() % 100u) < trf_branch_pct()) ? 1 : 0;
                        /* [round F FD item 1] A LEFT corridor owns the LOW lanes: traffic that rolled BRANCH while
                         * driving in the main band would cross the road toward the left within the last 12 spans,
                         * through the racers that take the corridor (seeds 1030-1060, SMART: with traffic left
                         * corridors stalled 27/244 passes against 15/620 on the right; with traffic never taking a
                         * branch 6/231 against 3/547). It takes the corridor only from the corridor's own lanes, as
                         * traffic already in the high lanes does at a right fork. Same roll consumed either way.
                         * TD5RE_TRAFFIC_LEFT_BRANCH_IN_BAND=0 = the old rule. */
                        if (s_fork_choice_br[slot] && td5_track_fork_is_left(fs) &&
                            td5_env_flag_on("TD5RE_TRAFFIC_LEFT_BRANCH_IN_BAND")) {
                            const int cur_abs = td5_track_span_lane_base((int)span_raw) +
                                                (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX);
                            if (cur_abs < blo || cur_abs > bhi) s_fork_choice_br[slot] = 0;
                        }
                        /* [round F FD feature 5] a DIVIDED stretch's fork: no coin toss. Its corridor is the oncoming
                         * carriageway, so down-track traffic keeps to the race carriageway and oncoming traffic takes
                         * the corridor. A divided fork is one whose main half carries the 'LDIR' forward run. */
                        if (td5_track_span_lane_dir(fs + 1) == 0 || td5_track_span_lane_dir(fs - 1) == 0)
                            s_fork_choice_br[slot] = (polarity != 0) ? 1 : 0;
                        TD5_LOG_I(LOG_TAG, "traffic_fork_choice: slot=%d fork=%d raw=%d pol=%d -> %s (main %d-%d, branch %d-%d)",
                                  slot, fs, (int)span_raw, (int)polarity,
                                  s_fork_choice_br[slot] ? "BRANCH" : "MAIN", mlo, mhi, blo, bhi);
                    }
                    lo = s_fork_choice_br[slot] ? blo : mlo;
                    hi = s_fork_choice_br[slot] ? bhi : mhi;
                    tb = td5_track_span_lane_base(target_span);
                    tn = td5_track_get_span_lane_count(target_span);
                    if (hi >= tb && lo <= tb + tn - 1) {       /* side reachable on target */
                        if (lo < tb) lo = tb;
                        if (hi > tb + tn - 1) hi = tb + tn - 1;
                        abs_l = tb + target_sub_lane;
                        if (abs_l < lo) abs_l = lo;
                        if (abs_l > hi) abs_l = hi;
                        target_sub_lane = abs_l - tb;
                    }
                }
            }

            if (traffic_on_branch || fork_target) {
                int blc = td5_track_get_span_lane_count(target_span);
                if (blc > 0) {
                    if (target_sub_lane < 0)    target_sub_lane = 0;
                    if (target_sub_lane >= blc) target_sub_lane = blc - 1;
                }
            }

            /* [task#18 2026-06-12] TD6: keep traffic off the sidewalk. The lane
             * choosers above can pick any lane 0..lane_count-1, but on wide TD6
             * city strips only the central route band is paved. Clamp the target
             * lane into the drivable band derived from the route tables (no-op on
             * native TD5 and on branch spans without route coverage). */
            {
                int blo, bhi;
                if (td5_ai_td6_drivable_band(
                        target_span,
                        td5_track_get_span_lane_count(target_span),
                        &blo, &bhi)) {
                    if (target_sub_lane < blo) target_sub_lane = blo;
                    else if (target_sub_lane > bhi) target_sub_lane = bhi;
                }
            }

            int target_x = 0, target_y = 0, target_z = 0;

            if (td5_track_get_span_lane_world(target_span, target_sub_lane,
                                              &target_x, &target_y, &target_z)) {
                /* [S20 smart-traffic] WallAvoid: nudge an edge-lane target
                 * toward the lane interior so the car stops scraping the rail.
                 * Interior lanes are untouched. No-op when disabled. */
                traffic_smart_wall_nudge(
                    target_span, target_sub_lane,
                    td5_track_get_span_lane_count(target_span),
                    &target_x, &target_y, &target_z);
                /* [TRAFFIC LOOKAHEAD 2026-09-29] The aim point sat ONE span ahead, so
                 * a lane change (one lane ~ one span wide) or the step onto a fork
                 * corridor demanded a ~45 deg turn inside a single span: the jerky
                 * turn-in at forks. Blend in the lane point one span further along
                 * the walker's own path (fork / corridor end aware, absolute lane
                 * kept across lane-base shifts). TD5RE_TRAFFIC_LOOKAHEAD: 0 = the
                 * old 1-span aim, 1 = midpoint (1.5 spans), 2 (default) = 2 spans.
                 * Measured on Newcastle fork B (test zone, 120 s each, 0/1/2): turn
                 * direction flips in the fork zone 411/410/151, yaw-rate p90
                 * 22.5/16.8/11.2 deg per 0.1 s, no extra edge contacts. */
                if (trf_lookahead_mode() > 0 && branch_traffic_fix_enabled() &&
                    slot >= g_traffic_slot_base) {
                    int fwd = (polarity == 0);
                    int fsub = target_sub_lane;
                    int nspan = td5_track_traffic_next_span(target_span, target_sub_lane, fwd, &fsub);
                    if (nspan < 0) {
                        int sc = td5_track_get_span_count();
                        nspan = target_span + (fwd ? 1 : -1);
                        if (ring_length > 0 && target_span < ring_length) {
                            if (nspan >= ring_length) nspan -= ring_length;
                            if (nspan < 0) nspan += ring_length;
                        }
                        if (nspan < 0 || nspan >= sc) nspan = -1;
                        if (nspan >= 0) {
                            int fl = td5_track_get_span_lane_count(nspan);
                            fsub = td5_track_span_lane_base(target_span) + target_sub_lane
                                 - td5_track_span_lane_base(nspan);
                            if (fsub < 0) fsub = 0;
                            if (fl > 0 && fsub >= fl) fsub = fl - 1;
                        }
                    }
                    if (nspan >= 0) {
                        int fx, fy, fz;
                        if (td5_track_get_span_lane_world(nspan, fsub, &fx, &fy, &fz)) {
                            long gap = (long)labs((long)(fx - target_x) >> 8) +
                                       (long)labs((long)(fz - target_z) >> 8);
                            if (gap < 12000) {          /* sane neighbour, not a seam jump */
                                if (trf_lookahead_mode() >= 2) {
                                    target_x = fx; target_y = fy; target_z = fz;
                                } else {
                                    target_x = target_x + (fx - target_x) / 2;
                                    target_y = target_y + (fy - target_y) / 2;
                                    target_z = target_z + (fz - target_z) / 2;
                                }
                            }
                        }
                    }
                }
                /* [CONFIRMED @ 0x00436344-0x004363EF] Original re-reads
                 *   EAX = rs[RS_SLOT_INDEX] (= ref_slot)
                 *   ESI = ref_actor.world_pos_x   (offset 0x1FC, DAT_004ab304)
                 *   EAX = ref_actor.world_pos_z   (offset 0x204, DAT_004ab30c)
                 *   EBP = &ref_actor              (DAT_004ab108 + ref_slot*0x388)
                 * before computing target_angle and combined heading.
                 * For traffic ref_slot == slot, but follow the original
                 * dispatch verbatim. */
                int32_t actor_x = ACTOR_I32(ref_actor, ACTOR_WORLD_POS_X);
                int32_t actor_z = ACTOR_I32(ref_actor, ACTOR_WORLD_POS_Z);
                int32_t dx = (target_x - actor_x) >> 8;
                int32_t dz = (target_z - actor_z) >> 8;

                int32_t target_angle = ai_angle_from_vector(dx, dz) & 0xFFF;

                int32_t yaw   = ACTOR_I32(ref_actor, ACTOR_YAW_ACCUM);
                int32_t steer = ACTOR_I32(ref_actor, ACTOR_STEERING_CMD);
                int32_t actor_heading = ((yaw + steer) >> 8) & 0xFFF;

                /* [RIGHT-BRANCH TRAFFIC FIX 2026-06-21 Part B] Reject an
                 * ORPHAN/garbage target span whose lane geometry returns a point
                 * hundreds of thousands of units away (the dead spans between the
                 * main road and the branch dst ranges). A real 1-span lookahead is
                 * < ~6000u; past 20000u is bogus -> hold heading (delta 0 = steer
                 * straight) this tick so the car coasts across the transition
                 * instead of snapping the wheel to ±0x18000 into the wall. */
                if (branch_traffic_fix_enabled()) {
                    long md = (long)(dx < 0 ? -dx : dx) +
                              (long)(dz < 0 ? -dz : dz);
                    if (md > 20000) target_angle = actor_heading;
                }

                int32_t delta = actor_heading - target_angle;
                int32_t abs_delta = delta < 0 ? -delta : delta;
                if (delta >= 0) {
                    rs[RS_LEFT_DEVIATION]  = 0xFFF - abs_delta;
                    rs[RS_RIGHT_DEVIATION] = delta;
                } else {
                    rs[RS_LEFT_DEVIATION]  = abs_delta;
                    rs[RS_RIGHT_DEVIATION] = delta + 0xFFF;
                }

                if ((g_ai_frame_counter % (trf_test_span() >= 0 ? 6u : 60u)) == 0u) {
                    TD5_LOG_I(LOG_TAG,
                              "traffic_dev: slot=%d raw=%d norm=%d acc=%d tspan=%d sublane=%d "
                              "ta=0x%X hd=0x%X delta=%d L=%d R=%d v=%d thr=%d brk=%d cursub=%d rec=%d",
                              slot, (int)span_raw, (int)span_norm,
                              (int)ACTOR_I16(actor, ACTOR_SPAN_ACCUM), target_span,
                              target_sub_lane, target_angle, actor_heading, delta,
                              rs[RS_LEFT_DEVIATION], rs[RS_RIGHT_DEVIATION],
                              (int)ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED),
                              (int)ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER),
                              (int)ACTOR_U8(actor, ACTOR_BRAKE_FLAG),
                              (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX),
                              (int)rs[RS_RECOVERY_STAGE]);
                }
            }
        }
    }

    /* --- Stage 6: Steering --- */
    td5_ai_update_steering_bias(rs, td5_ai_td6_steer_weight(0x8000));  /* [task#19] TD6 traffic too */

    /* --- Stage 7: Peer avoidance / yield --- */
    peer = td5_ai_find_nearest_route_peer(rs);
    /* [TRAFFIC TEST ZONE 2026-09-29] The parked (ghost) test player is not an
     * obstacle: ignore racer peers so traffic does not queue behind it. */
    if (trf_test_span() >= 0 && peer != slot && peer < g_traffic_slot_base)
        peer = slot;

    /* [S20 smart-traffic] default: no lane change this tick (cleared unless a
     * close same-lane peer triggers react_to_peer below). */
    if (slot >= 0 && slot < TD5_MAX_TOTAL_ACTORS)
        s_traffic_lane_bias[slot] = 0;

    if (peer != slot) {
        /* Peer found — faithful TTC formula [CONFIRMED @ 0x4364E0–0x43656E] */
        char *peer_actor = actor_ptr(peer);
        int16_t self_span = ACTOR_I16(actor, ACTOR_SPAN_RAW);
        int16_t peer_span = ACTOR_I16(peer_actor, ACTOR_SPAN_RAW);
        int32_t self_speed, peer_speed, speed_delta;
        int32_t span_diff_dir; /* direction-adjusted span difference (raw spans) */
        int32_t iVar14;        /* combined progress delta: (spans * 0x100) */
        int32_t iVar7, iVar13; /* intermediate TTC and final TTC */
        int32_t speed_shifted; /* self_speed >> 10 with arithmetic rounding */
        int     smart_ease = 0; /* 1 = a clear lane exists; ease instead of hard brake */

        self_speed  = g_actor_forward_track_component[slot];
        peer_speed  = g_actor_forward_track_component[peer];
        speed_delta = self_speed - peer_speed; /* iVar8 in original */

        /* Direction-adjusted span difference */
        if (polarity == 0) {
            span_diff_dir = (int32_t)peer_span - (int32_t)self_span;
        } else {
            span_diff_dir = (int32_t)self_span - (int32_t)peer_span;
        }

        /* [round F FD wrecks] PUSHABLE WRECKS: held behind a wreck in its own lane (nearest peer, 0..3 spans ahead)
         * for TRF_WRECK_CREEP_AFTER ticks, a traffic car stops braking for it and creeps on at walking pace, so it
         * pushes the wreck out of the way (td5_physics_wreck_slide). Until then the normal gates run (brake, or the
         * smart lane change round it). Not cops: they keep their own chase logic. */
        if (trf_wreck_creep(slot, actor, peer, span_diff_dir)) goto ttc_done;

        /* [round Y YA item 2] Exe gates before any peer brake (see
         * trf_ttc_gate_faithful). The port's forward components are the exe's negated
         * for polarity 1, so "self faster along its own direction" is self > peer in
         * both branches, and "peer more than 0x18 spans ahead" is span_diff_dir > 0x18.
         * gate_speed = longitudinal_speed (+0x314), the exe's speed for the brake tests. */
        int32_t gate_speed = self_speed;
        if (trf_ttc_gate_faithful()) {
            gate_speed = ACTOR_I32(actor, ACTOR_LONGITUDINAL_SPEED);
            if (self_speed <= peer_speed || span_diff_dir > 0x18) goto ttc_done;
        }

        /* [S20 smart-traffic] Lookahead: when the nearest peer is close AHEAD in
         * our lane and a clear adjacent lane exists, set up a lane change (next
         * tick) and ease the hard brake instead of ramming/stopping.
         * span_diff_dir > 0 means the peer is in FRONT of us in our travel
         * direction — we only dodge what we can see. A peer BEHIND us
         * (span_diff_dir <= 0) is left to the faithful path: a driver can't see
         * behind, so traffic must not swerve for a car overtaking from the rear. */
        if (span_diff_dir > 0 && span_diff_dir < 8 && self_speed > 0) {
            smart_ease = traffic_smart_react_to_peer(
                slot, (int)self_span,
                (int)ACTOR_U8(actor, ACTOR_SUB_LANE_INDEX),
                td5_track_get_span_lane_count((int)self_span),
                peer, polarity);
        }

        /* Proximity gate [CONFIRMED @ 0x43646A]: if peer within 4 spans and moving, brake now.
         * [#18 2026-06-16 FIX] The faithful intent is "within 4 spans", but the port
         * checked only the LOWER bound (> -4) — so a peer up to ~30 spans AHEAD in the
         * same lane tripped this emergency brake, and traffic chain-stopped behind any
         * car ahead however far. Restore the near-zone upper bound; farther peers fall
         * through to the TTC formula below, which brakes only when actually closing.
         * Env TD5RE_TRAFFIC_BRAKE_NEAR (default 4) tunes the gate width. */
        if (span_diff_dir > -4 && span_diff_dir < trf_brake_near_spans() && gate_speed > 0) {
            /* [traffic pile-up] A peer directly AHEAD within the minimum gap
             * overrides the smart-ease lane change: brake now and keep distance.
             * Easing here (brake off, gentle throttle) would roll us onto the peer
             * this tick because the lane change has a 1-tick latency — that is the
             * "traffic driving onto each other" the user reported. Once there is
             * room (gap > min), the ease/lane-change path resumes. */
            int too_close = (span_diff_dir > 0 && span_diff_dir <= trf_min_gap_spans());
            if (smart_ease && !too_close) {
                /* Clear lane found AND enough room — keep rolling (gentle throttle)
                 * while the lane bias above steers around the obstacle next tick. */
                ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 0;
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0x28; /* eased cruise */
            } else {
                ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 1;
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00; /* -256 */
                if (brake_why == TRF_BRK_NONE) brake_why = TRF_BRK_PEER;
                TD5_LOG_I(LOG_TAG, "ttc_brake: slot=%d proximity gate span_diff=%d too_close=%d",
                          slot, span_diff_dir, too_close);
            }
            goto ttc_done;
        }

        /* TTC formula [CONFIRMED @ 0x4364EE]:
         * iVar7 = ((iVar14 * peer_speed * 0x5DC) / speed_delta + iVar14 * 0x5DC) / self_speed
         * Right-shift by 8 with arithmetic rounding → iVar13 */
        if (td5_ai_track_sub_progress_enabled()) {
            /* [round Y YA item 2] Progress delta exactly as the exe builds it, in BOTH
             * polarity branches [CONFIRMED @ 0x004364C0-0x00436521 / 0x00436620-0x00436689]:
             *   peer = span_raw(actor[RS_peer[0x35]]) * 0x100 + gActorTrackSubProgress[peer]
             *   self = span_raw(actor[RS_self[0x35]]) * 0x100 + RS_self[+0xDC]
             *   d    = peer - self          (same in both branches)
             * then 32-bit IMUL / LEA x1500 / IDIV, so the products wrap like the exe.
             * In the exe the speeds carry the direction: gActorForwardTrackComponent
             * has no polarity flip (only writer UpdateRaceActors @ 0x00436BCF), so a
             * polarity-1 car has a NEGATIVE forward speed. The port flips the heading
             * by 0x800 for polarity 1 (td5_ai_refresh_route_state_slot), so its speeds
             * are the exe's negated. Negating d with them gives the SAME iVar13 bit for
             * bit: a, q, b all flip sign and trunc(-x / -y) == trunc(x / y). */
            int32_t *peer_rs = route_state(peer);
            int ref_self = rs[RS_SLOT_INDEX], ref_peer = peer_rs[RS_SLOT_INDEX];
            if (ref_self < 0 || ref_self >= TD5_MAX_TOTAL_ACTORS) ref_self = slot;
            if (ref_peer < 0 || ref_peer >= TD5_MAX_TOTAL_ACTORS) ref_peer = peer;
            int32_t peer_prog = (int32_t)ACTOR_I16(actor_ptr(ref_peer), ACTOR_SPAN_RAW) * 0x100
                              + peer_rs[RS_TRACK_SUB_PROGRESS];
            int32_t self_prog = (int32_t)ACTOR_I16(actor_ptr(ref_self), ACTOR_SPAN_RAW) * 0x100
                              + rs[RS_TRACK_SUB_PROGRESS];
            iVar14 = (polarity == 0) ? (int32_t)((uint32_t)peer_prog - (uint32_t)self_prog)
                                     : (int32_t)((uint32_t)self_prog - (uint32_t)peer_prog);
            if (speed_delta != 0 && self_speed != 0) {
                int32_t a = (int32_t)((uint32_t)iVar14 * (uint32_t)peer_speed * 0x5DCu);
                int32_t q = (speed_delta == -1 && a == INT32_MIN) ? a : a / speed_delta;
                int32_t b = (int32_t)((uint32_t)q + (uint32_t)iVar14 * 0x5DCu);
                iVar7  = (self_speed == -1 && b == INT32_MIN) ? b : b / self_speed;
                iVar13 = (iVar7 + ((int32_t)iVar7 >> 31 & 0xFF)) >> 8;
            } else {
                iVar13 = 0x2EE00; /* no closing rate — far away */
            }
        } else {
            /* TD5RE_TRACK_SUB_PROGRESS=0: old port (sub-progress 0, own sign, 64-bit). */
            iVar14 = span_diff_dir * 0x100;
            if (speed_delta != 0 && self_speed != 0) {
                int64_t tmp = ((int64_t)iVar14 * peer_speed * 0x5DC) / speed_delta
                            + (int64_t)iVar14 * 0x5DC;
                iVar7  = (int32_t)(tmp / self_speed);
                iVar13 = (iVar7 + ((int32_t)iVar7 >> 31 & 0xFF)) >> 8;
            } else {
                iVar13 = 0x2EE00; /* no closing rate — far away */
            }
        }

        /* self_speed arithmetic right-shift by 10 [CONFIRMED @ 0x436561] */
        speed_shifted = (gate_speed + (gate_speed >> 31 & 0x3FF)) >> 10;

        /* Brake condition [CONFIRMED @ 0x436561–0x43656E]:
         * ttc - 8 <= speed_shifted  &&  ttc >= 0  &&  self_speed > 0 */
        if (iVar13 - 8 <= speed_shifted && iVar13 > -1 && gate_speed > 0) {
            /* [traffic pile-up] Same minimum-gap floor as the proximity gate: a
             * peer within the min gap directly ahead brakes regardless of a
             * found lane, so closing traffic keeps distance instead of overlapping. */
            int too_close = (span_diff_dir > 0 && span_diff_dir <= trf_min_gap_spans());
            if (smart_ease && !too_close) {
                /* [S20 smart-traffic] ease instead of hard brake — a clear lane
                 * exists and there is room, so slow gently and steer around next tick. */
                ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 0;
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0x28;
            } else {
                ACTOR_U8(actor, ACTOR_BRAKE_FLAG) = 1;
                ACTOR_I16(actor, ACTOR_ENCOUNTER_STEER) = (int16_t)0xFF00; /* -256 */
                if (brake_why == TRF_BRK_NONE) brake_why = TRF_BRK_TTC;
                TD5_LOG_I(LOG_TAG, "ttc_brake: slot=%d ttc=%d spd_shifted=%d d=%d self_fwd=%d peer_fwd=%d peer=%d",
                          slot, iVar13, speed_shifted, iVar14, self_speed, peer_speed, peer);
            }
        }
    }
ttc_done:;
    /* [BRAKE REASON DIAG 2026-10-04] flush: report the first gate that braked this
     * tick (or none when the car is rolling), edge-logged inside trf_brake_note. */
    trf_brake_note(slot, actor,
                   ACTOR_U8(actor, ACTOR_BRAKE_FLAG) ? brake_why : TRF_BRK_NONE, "");
}

/* ========================================================================
 * [round H HH] Police ROADBLOCK cars (td5_police.c). A roadblock car is an
 * ordinary dynamic traffic slot: placed on the span like a spawn (trf_dyn_place:
 * route state, span walker, heading, physics reset), then moved to its spot across
 * the road and turned. It fades in like any spawn and wears the police mesh
 * (g_cop_is_cop). While td5_police_block_slot() says so, the despawn rules skip it
 * and ai_update_single_traffic holds it braked; release fades it out the normal
 * way, and FADE_OUT -> INACTIVE strips the cop identity (cop_release).
 * ======================================================================== */
static void trf_police_range(int *lo, int *hi)
{
    *lo = g_traffic_slot_base;
    *hi = g_active_actor_count;
    if (*hi > *lo + TD5_MAX_TRAFFIC_SLOTS) *hi = *lo + TD5_MAX_TRAFFIC_SLOTS;
    if (*hi > TD5_MAX_TOTAL_ACTORS) *hi = TD5_MAX_TOTAL_ACTORS;
}

int td5_ai_traffic_police_free_slots(void)
{
    int lo, hi, n = 0;
    if (!td5_ai_traffic_dynamic_active()) return 0;
    trf_police_range(&lo, &hi);
    for (int s = lo; s < hi; s++) if (s_trf_dyn_state[s] == TRF_DYN_INACTIVE) n++;
    return n;
}

int td5_ai_traffic_police_block_place(int span, int lane, int32_t wx, int32_t wz, int yaw12)
{
    int lo, hi, pick = -1;
    char *a;
    if (!td5_ai_traffic_dynamic_active()) return -1;
    if (span < 0 || span >= td5_track_get_span_count()) return -1;
    trf_police_range(&lo, &hi);
    for (int s = hi - 1; s >= lo; s--)    /* from the top: slot 9 stays the stock spawner's preferred slot */
        if (s_trf_dyn_state[s] == TRF_DYN_INACTIVE && s != 9) { pick = s; break; }
    if (pick < 0) return -1;
    if (lane < 0) lane = 0;
    trf_dyn_place(pick, span, lane, 0);
    a = actor_ptr(pick);
    ACTOR_I32(a, ACTOR_WORLD_POS_X) = (int32_t)(wx * 256);
    ACTOR_I32(a, ACTOR_WORLD_POS_Z) = (int32_t)(wz * 256);
    ACTOR_I32(a, ACTOR_YAW_ACCUM)   = (int32_t)((yaw12 & 0xFFF) << 8);
    ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED) = 0;
    ACTOR_I32(a, ACTOR_LIN_VEL_X) = 0;
    ACTOR_I32(a, ACTOR_LIN_VEL_Y) = 0;
    ACTOR_I32(a, ACTOR_LIN_VEL_Z) = 0;
    ACTOR_I32(a, ACTOR_ANG_VEL_YAW) = 0;
    ACTOR_U8(a, ACTOR_BRAKE_FLAG) = 1;
    td5_track_update_actor_position((TD5_Actor *)a);   /* span + sub-lane from the moved xz */
    s_trf_dyn_state[pick] = TRF_DYN_FADE_IN;
    s_trf_dyn_alpha[pick] = 0;
    g_cop_is_cop[pick] = 1;
    g_cop_phase[pick]  = COP_IDLE;
    g_cop_target[pick] = -1;
    g_actor_broken_down[pick]  = 0;
    g_actor_broken_ticks[pick] = 0;
    TD5_LOG_I(LOG_TAG, "police_block: slot=%d on span %d lane %d at (%d,%d) yaw %d", pick, span, lane, (int)wx, (int)wz, yaw12 & 0xFFF);
    return pick;
}

void td5_ai_traffic_police_block_release(int slot)
{
    int lo, hi;
    trf_police_range(&lo, &hi);
    if (slot < lo || slot >= hi) return;
    if (s_trf_dyn_state[slot] == TRF_DYN_FADE_IN || s_trf_dyn_state[slot] == TRF_DYN_ACTIVE)
        s_trf_dyn_state[slot] = TRF_DYN_FADE_OUT;
}

/* [round H HH] a reinforcement when no spawn can happen (the pool at its cap): the nearest ordinary down-track car
 * at least `min_spans` ahead of racer `target` becomes an IDLE cop (out of sight: it waits to be passed, then joins
 * through the pursuit rule). Returns the slot, -1 when none qualifies. */
int td5_ai_traffic_police_recruit(int target, int min_spans)
{
    const int ring = td5_track_get_ring_length();
    int lo, hi, best = -1, best_d = 0x7FFFFFFF, ts;
    if (!td5_ai_traffic_dynamic_active() || target < 0 || target >= g_traffic_slot_base) return -1;
    trf_police_range(&lo, &hi);
    ts = (int)(int16_t)ACTOR_I16(actor_ptr(target), ACTOR_SPAN_NORMALIZED);
    for (int s = lo; s < hi; s++) {
        int d;
        if (s_trf_dyn_state[s] != TRF_DYN_ACTIVE || g_cop_is_cop[s] || td5_police_block_slot(s) || g_actor_broken_down[s]) continue;
        if (route_state(s)[RS_ROUTE_DIRECTION_POLARITY] != 0) continue;   /* down-track cars only */
        d = (int)(int16_t)ACTOR_I16(actor_ptr(s), ACTOR_SPAN_NORMALIZED) - ts;
        if (g_track_is_circuit && ring > 0) { while (d < 0) d += ring; while (d >= ring) d -= ring; }
        if (d < min_spans || d >= best_d) continue;
        best_d = d; best = s;
    }
    if (best < 0) return -1;
    g_cop_is_cop[best] = 1;
    g_cop_phase[best]  = COP_IDLE;
    g_cop_target[best] = -1;
    TD5_LOG_I(LOG_TAG, "police: traffic slot=%d (%d spans ahead of racer %d) becomes a cop (reinforcement)", best, best_d, target);
    return best;
}

void td5_ai_traffic_police_make_room(int n)
{
    int lo, hi;
    trf_police_range(&lo, &hi);
    while (n-- > 0) {
        int best = -1, best_d = 40;      /* never closer than 40 spans to a human */
        for (int s = lo; s < hi; s++) {
            int d;
            if (s_trf_dyn_state[s] != TRF_DYN_ACTIVE || g_cop_is_cop[s] || td5_police_block_slot(s)) continue;
            d = trf_dyn_min_player_dist((int)(int16_t)ACTOR_I16(actor_ptr(s), ACTOR_SPAN_NORMALIZED));
            if (d > best_d) { best_d = d; best = s; }
        }
        if (best < 0) return;
        s_trf_dyn_state[best] = TRF_DYN_FADE_OUT;
        TD5_LOG_I(LOG_TAG, "police_block: traffic slot=%d (%d spans from the nearest human) fades out to make room", best, best_d);
    }
}

#ifndef TD5RE_RELEASE
/* [round H HH] DEV, the `police` self-test: put an IDLE cop on the main ring `spans_ahead` spans ahead of slot 0,
 * in a down-track lane beside the car's own (fades in like a spawn). Returns the slot, -1 when none is free. */
int td5_ai_traffic_police_dev_plant_cop(int spans_ahead)
{
    const int ring = td5_track_get_ring_length(), nspan = td5_track_get_span_count();
    int lo, hi, pick = -1, sp, span, lanes, lane = -1, my_lane;
    char *pl = actor_ptr(0);
    if (!td5_ai_traffic_dynamic_active() || !pl || nspan <= 0) return -1;
    trf_police_range(&lo, &hi);
    for (int s = lo; s < hi; s++) if (s_trf_dyn_state[s] == TRF_DYN_INACTIVE && s != 9) { pick = s; break; }
    if (pick < 0) return -1;
    sp = (int)(int16_t)ACTOR_I16(pl, ACTOR_SPAN_NORMALIZED);
    span = sp + spans_ahead;
    if (g_track_is_circuit && ring > 0) span %= ring;
    else if (span >= (ring > 0 ? ring : nspan) - 2) span = (ring > 0 ? ring : nspan) - 3;
    if (span < 0) return -1;
    lanes = td5_track_get_span_lane_count(span);
    if (lanes <= 0) return -1;
    my_lane = (int)ACTOR_U8(pl, ACTOR_SUB_LANE_INDEX);
    for (int pass = 0; pass < 2 && lane < 0; pass++)
        for (int l = 0; l < lanes; l++) {
            if (trf_dyn_lane_direction_at(span, lanes, l) != 0) continue;
            if (td5_track_surface_is_slow(td5_track_get_span_lane_surface(span, l))) continue;
            if (pass == 0 && l == my_lane) continue;
            lane = l;
            break;
        }
    if (lane < 0) lane = 0;
    trf_dyn_place(pick, span, lane, 0);
    s_trf_dyn_state[pick] = TRF_DYN_FADE_IN;
    s_trf_dyn_alpha[pick] = 0;
    g_cop_is_cop[pick] = 1;
    g_cop_phase[pick]  = COP_IDLE;
    g_cop_target[pick] = -1;
    g_actor_broken_down[pick]  = 0;
    g_actor_broken_ticks[pick] = 0;
    TD5_LOG_I(LOG_TAG, "police DEV: cop planted in slot %d on span %d lane %d (%d spans ahead of the player, lane %d)", pick, span, lane,
              spans_ahead, my_lane);
    return pick;
}
#endif

#ifndef TD5RE_RELEASE
/* [round Y YE item 1] DEV-ONLY per-slot PROGRESS WATCH, TD5RE_PROGRESS_WATCH=1. Racers and
 * traffic alike: a slot that has not moved TD5RE_PROGRESS_WATCH_SPANS (2) spans of its
 * accumulated span (+0x84, either direction) away from its last anchor for
 * TD5RE_PROGRESS_WATCH_TICKS (90) sim ticks is a STALL. One line when the stall starts
 * (span, speed, brake, every recovery / unstick state the AI owns for that slot) and one
 * when it ends (ticks + how: moved, parked/despawned, finished). Skips the countdown,
 * empty racer slots, finished racers and parked traffic. Pure measurement. */
static int32_t  s_pw_anchor[TD5_MAX_TOTAL_ACTORS];
static uint16_t s_pw_idle[TD5_MAX_TOTAL_ACTORS];
static uint8_t  s_pw_in[TD5_MAX_TOTAL_ACTORS];
static uint8_t  s_pw_live[TD5_MAX_TOTAL_ACTORS];

/* [round H HA] DEV STALL DOSSIER, TD5RE_HA_DOSSIER=1 (needs TD5RE_PROGRESS_WATCH=1). Every racer keeps its last
 * HA_DOS_N ticks; when the progress watch calls a STALL the ring is printed (every HA_DOS_STEP-th tick), so one run
 * shows what every stalled car did on the way in: span, sub-lane, rail distances, speed, steer, throttle, heading
 * error to the span's forward, the last rail touch, the car it touched, and the lane brain's target. Measurement. */
#define HA_DOS_N    128
#define HA_DOS_STEP 6
typedef struct { uint32_t tick; int16_t raw, norm, dl, dr, v, lat, herr, thr, tgt, cu, base, self, pull, avoid, front, wall_age;
                 int32_t steer, x, z; int16_t yaw, walla, tang, tspan; int8_t sub, lanes, type, brake, wall_side, peer, stall, script, mode, take, wcb; } HaDosRec;
static HaDosRec s_ha_dos[TD5_MAX_RACER_SLOTS][HA_DOS_N];
static uint32_t s_ha_dos_n[TD5_MAX_RACER_SLOTS];
static int      s_ha_dos_on = -1;
TD5_HaLaneDbg   g_ha_lane_dbg[TD5_MAX_TOTAL_ACTORS];
static void ha_dos_record(int slot, char *a)
{
    const TD5_Actor *ac = (const TD5_Actor *)a;
    HaDosRec *r = &s_ha_dos[slot][s_ha_dos_n[slot] % HA_DOS_N];
    int32_t *rs = route_state(slot);
    int dl = 0, dr = 0, ang = 0, side = 0, herr;
    const int raw = (int)ac->track_span_raw;
    const uint8_t *strips = (const uint8_t *)g_strip_span_base;
    s_ha_dos_n[slot]++;
    td5_track_rail_dists(raw, ac->world_pos.x, ac->world_pos.z, &dl, &dr);
    herr = (td5_track_get_primary_route_heading(raw) + 0x400 - (((int)ac->euler_accum.yaw >> 8) & 0xFFF)) & 0xFFF;
    if (herr > 0x800) herr -= 0x1000;
    r->tick = (uint32_t)g_td5.simulation_tick_counter;
    r->raw = (int16_t)raw; r->norm = ac->track_span_normalized;
    r->dl = (int16_t)dl; r->dr = (int16_t)dr;
    r->v = (int16_t)(ac->longitudinal_speed >> 8); r->lat = (int16_t)(ac->lateral_speed >> 8);
    r->herr = (int16_t)herr; r->thr = (int16_t)ac->encounter_steering_cmd; r->steer = ac->steering_command;
    r->sub = (int8_t)ac->track_sub_lane_index; r->lanes = (int8_t)td5_track_get_span_lane_count(raw);
    r->type = (int8_t)((strips && raw >= 0 && raw < td5_track_get_span_count()) ? strips[(size_t)raw * 0x18] : -1);
    r->brake = (int8_t)ac->brake_flag;
    r->wall_age = (int16_t)td5_ai_wall_touch_age(slot, &ang, &side); r->wall_side = (int8_t)side;
    r->peer = s_racer_contact_flag[slot] ? s_racer_contact_peer[slot] : -1;
    r->stall = (int8_t)(s_racer_stall_active[slot] ? (int)s_racer_escape_side[slot] * 1 + 10 : 0);
    r->script = (int8_t)(rs ? (rs[RS_SCRIPT_BASE_PTR] != 0) : 0);
    r->tgt = g_ha_lane_dbg[slot].tgt; r->cu = g_ha_lane_dbg[slot].cu; r->base = g_ha_lane_dbg[slot].base;
    r->self = g_ha_lane_dbg[slot].self; r->mode = g_ha_lane_dbg[slot].mode; r->pull = g_ha_lane_dbg[slot].pull;
    r->avoid = g_ha_lane_dbg[slot].avoid; r->front = g_ha_lane_dbg[slot].front; r->take = 0;
    r->x = ac->world_pos.x >> 8; r->z = ac->world_pos.z >> 8; r->yaw = (int16_t)(((int)ac->euler_accum.yaw >> 8) & 0xFFF);
    r->walla = (int16_t)ang; r->tang = g_ha_lane_dbg[slot].tang; r->tspan = g_ha_lane_dbg[slot].tspan;
    r->wcb = (int8_t)ac->wheel_contact_bitmask;
}
static void ha_dos_dump(int slot)
{
    uint32_t n = s_ha_dos_n[slot], i, first = n > HA_DOS_N ? n - HA_DOS_N : 0;
    {   /* one summary line: airborne ticks, rail touches, car touches (peer mask) and the speed range of the window */
        int air = 0, wall = 0, vmax = -30000, vmin = 30000; unsigned peers = 0;
        for (i = first; i < n; i++) {
            const HaDosRec *r = &s_ha_dos[slot][i % HA_DOS_N];
            if (r->wcb == 15) air++;
            if (r->wall_age == 0) wall++;
            if (r->peer >= 0) peers |= 1u << r->peer;
            if (r->v > vmax) vmax = r->v;
            if (r->v < vmin) vmin = r->v;
        }
        TD5_LOG_I(LOG_TAG, "ha_dos_sum: slot=%d ticks=%u air=%d wall=%d peers=0x%X vmax=%d vmin=%d", slot, (unsigned)(n - first), air, wall, peers, vmax, vmin);
    }
    for (i = first; i < n; i++) {
        const HaDosRec *r = &s_ha_dos[slot][i % HA_DOS_N];
        if ((n - 1 - i) % HA_DOS_STEP) continue;
        TD5_LOG_I(LOG_TAG, "ha_dos: slot=%d tick=%u raw=%d norm=%d ty=%d sub=%d/%d dl=%d dr=%d v=%d lat=%d herr=%d steer=%d thr=%d brk=%d "
                  "wall=%d/%d peer=%d unstick=%d script=%d | mode=%d self=%d tgt=%d cu=%d base=%d pull=%d avoid=%d front=%d "
                  "x=%d z=%d yaw=%d walla=%d tang=%d tspan=%d wcb=%d",
                  slot, (unsigned)r->tick, r->raw, r->norm, r->type, r->sub, r->lanes, r->dl, r->dr, r->v, r->lat, r->herr,
                  (int)r->steer, r->thr, r->brake, r->wall_age, r->wall_side, r->peer, r->stall, r->script,
                  r->mode, r->self, r->tgt, r->cu, r->base, r->pull, r->avoid, r->front,
                  (int)r->x, (int)r->z, r->yaw, r->walla, r->tang, r->tspan, r->wcb);
    }
}

void td5_ai_progress_watch_tick(void)
{
    static int s_on = -1, s_ticks, s_spans;
    int slot, total;
    if (s_on < 0) {
        s_on    = td5_env_flag_off("TD5RE_PROGRESS_WATCH");
        s_ticks = td5_env_int("TD5RE_PROGRESS_WATCH_TICKS", 90, 10, 100000);
        s_spans = td5_env_int("TD5RE_PROGRESS_WATCH_SPANS", 2, 1, 1000);
    }
    if (!s_on || !g_actor_base) return;
    total = g_active_actor_count;
    if (total > TD5_MAX_TOTAL_ACTORS) total = TD5_MAX_TOTAL_ACTORS;
    for (slot = 0; slot < TD5_MAX_TOTAL_ACTORS; slot++) {
        char *a;
        int is_traffic = (slot >= g_traffic_slot_base);
        int skip = 0, end_why = 0;   /* 1 moved, 2 parked, 3 finished/empty, 4 countdown */
        int32_t acc;
        if (slot >= total) skip = 3;
        else if (td5_game_is_countdown_active()) skip = 4;
        else if (!is_traffic && (td5_game_slot_is_empty_racer(slot) || td5_game_slot_is_finished(slot))) skip = 3;
        else if (is_traffic && td5_ai_traffic_dynamic_parked(slot)) skip = 2;
        a = (slot < total) ? actor_ptr(slot) : NULL;
        if (skip || !a) {
            if (s_pw_in[slot])
                TD5_LOG_I(LOG_TAG, "progress_watch: END slot=%d after=%d how=%s",
                          slot, (int)s_pw_idle[slot], skip == 2 ? "parked" : skip == 4 ? "countdown" : "gone");
            s_pw_in[slot] = 0; s_pw_idle[slot] = 0; s_pw_live[slot] = 0;
            continue;
        }
        if (s_ha_dos_on < 0) s_ha_dos_on = td5_env_flag_off("TD5RE_HA_DOSSIER");
        if (s_ha_dos_on && slot < TD5_MAX_RACER_SLOTS && !is_traffic) ha_dos_record(slot, a);   /* [round H HA] */
        if (slot < TD5_MAX_RACER_SLOTS && !is_traffic) {   /* [round I ID item 1] DEV TD5RE_ID_AIR=1: one line per racer flight of 3+ ticks */
            static int s_air_on = -1;
            static uint16_t s_air_run[TD5_MAX_RACER_SLOTS];
            static int16_t s_air_raw0[TD5_MAX_RACER_SLOTS], s_air_v0[TD5_MAX_RACER_SLOTS];
            if (s_air_on < 0) s_air_on = td5_env_flag_off("TD5RE_ID_AIR");
            if (s_air_on) {
                const TD5_Actor *ac = (const TD5_Actor *)a;
                if (ac->wheel_contact_bitmask == 15) {
                    if (s_air_run[slot] == 0) { s_air_raw0[slot] = ac->track_span_raw; s_air_v0[slot] = (int16_t)(ac->longitudinal_speed >> 8); }
                    if (s_air_run[slot] < 0xFFFF) s_air_run[slot]++;
                } else {
                    if (s_air_run[slot] >= 3)
                        TD5_LOG_I(LOG_TAG, "id_air: tick=%u slot=%d raw=%d..%d ticks=%d v=%d", (unsigned)g_td5.simulation_tick_counter, slot,
                                  (int)s_air_raw0[slot], (int)ac->track_span_raw, (int)s_air_run[slot], (int)s_air_v0[slot]);
                    s_air_run[slot] = 0;
                }
            }
        }
        if (s_ha_dos_on && slot < TD5_MAX_RACER_SLOTS && !is_traffic) {   /* TD5RE_HA_TRACE="slot,lo,hi": every tick on raw spans lo..hi */
            static int tr_slot = -2, tr_lo = 0, tr_hi = -1;
            if (tr_slot == -2) {
                const char *e = getenv("TD5RE_HA_TRACE");
                tr_slot = -1;
                if (e && sscanf(e, "%d,%d,%d", &tr_slot, &tr_lo, &tr_hi) != 3) tr_slot = -1;
            }
            if (slot == tr_slot) {
                const TD5_Actor *ac = (const TD5_Actor *)a;
                const HaDosRec *r = &s_ha_dos[slot][(s_ha_dos_n[slot] - 1) % HA_DOS_N];
                if (r->raw >= tr_lo && r->raw <= tr_hi)
                    TD5_LOG_I(LOG_TAG, "ha_tr: tick=%u raw=%d ty=%d sub=%d/%d dl=%d dr=%d v=%d lat=%d steer=%d thr=%d brk=%d wall=%d/%d peer=%d "
                              "mode=%d self=%d tgt=%d cu=%d base=%d avoid=%d x=%d z=%d y=%d yaw=%d tang=%d tspan=%d wcb=%d avy=%d air=%d vm=%d gear=%d rpm=%d thrst=%d hb=%d surf=%d slow=%d",
                              (unsigned)r->tick, r->raw, r->type, r->sub, r->lanes, r->dl, r->dr, r->v, r->lat, (int)r->steer, r->thr,
                              r->brake, r->wall_age, r->wall_side, r->peer, r->mode, r->self, r->tgt, r->cu, r->base, r->avoid,
                              (int)r->x, (int)r->z, (int)(ac->world_pos.y >> 8), r->yaw, r->tang, r->tspan,
                              (int)ac->wheel_contact_bitmask, (int)ac->angular_velocity_yaw, (int)ac->airborne_frame_counter,
                              (int)ac->vehicle_mode, (int)ac->current_gear, (int)ac->engine_speed_accum, (int)ac->throttle_state,
                              (int)ac->handbrake_flag, td5_track_get_span_lane_surface(r->raw, r->sub),
                              td5_track_surface_is_slow(td5_track_get_span_lane_surface(r->raw, r->sub)));
            }
        }
        acc = (int32_t)(int16_t)ACTOR_I16(a, ACTOR_SPAN_ACCUM);
        if (!s_pw_live[slot]) { s_pw_live[slot] = 1; s_pw_anchor[slot] = acc; s_pw_idle[slot] = 0; continue; }
        {
            int32_t d = acc - s_pw_anchor[slot];
            if (d < 0) d = -d;
            if (d >= s_spans) end_why = 1;
        }
        if (end_why) {
            if (s_pw_in[slot])
                TD5_LOG_I(LOG_TAG, "progress_watch: END slot=%d after=%d how=moved span_raw=%d lspd=%d",
                          slot, (int)s_pw_idle[slot], (int)ACTOR_I16(a, ACTOR_SPAN_RAW),
                          (int)ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED));
            s_pw_in[slot] = 0; s_pw_idle[slot] = 0; s_pw_anchor[slot] = acc;
            continue;
        }
        if (s_pw_idle[slot] < 0xFFFFu) s_pw_idle[slot]++;
        if (!s_pw_in[slot] && s_pw_idle[slot] >= (uint16_t)s_ticks) {
            int32_t *rs = route_state(slot);
            s_pw_in[slot] = 1;
            TD5_LOG_I(LOG_TAG,
                      "progress_watch: STALL tick=%u slot=%d kind=%s span_raw=%d span_norm=%d acc=%d "
                      "x=%d z=%d lspd=%d brk=%d vmode=%d lane=%d trf_rec=%d trf_stuck=%d brk_why=%d "
                      "broken=%d cop=%d rs_rec=%d racer_stall=%d racer_recover=%d escape=%d",
                      (unsigned)g_td5.simulation_tick_counter, slot, is_traffic ? "traffic" : "racer",
                      (int)ACTOR_I16(a, ACTOR_SPAN_RAW), (int)ACTOR_I16(a, ACTOR_SPAN_NORMALIZED), (int)acc,
                      (int)ACTOR_I32(a, ACTOR_WORLD_POS_X), (int)ACTOR_I32(a, ACTOR_WORLD_POS_Z),
                      (int)ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED), (int)ACTOR_U8(a, ACTOR_BRAKE_FLAG),
                      (int)ACTOR_U8(a, ACTOR_VEHICLE_MODE), (int)ACTOR_U8(a, ACTOR_SUB_LANE_INDEX),
                      (int)g_traffic_recovery_stage[slot], s_traffic_stuck_frames[slot],
                      (int)s_trf_brake_why[slot], (int)g_actor_broken_down[slot], (int)g_cop_is_cop[slot],
                      rs ? (int)rs[RS_RECOVERY_STAGE] : -1,
                      (int)s_racer_stall_active[slot], (int)s_racer_recover_ticks[slot],
                      is_traffic ? (int)s_traffic_escape_ticks[slot] : (int)s_racer_escape_ticks[slot]);
            if (s_ha_dos_on && slot < TD5_MAX_RACER_SLOTS && !is_traffic) ha_dos_dump(slot);   /* [round H HA] */
        }
    }
}
#endif

#ifndef TD5RE_RELEASE
/* [round Y YE item 1] DEV, the `ye1-pass-wreck` self-test: put a broken-down (permanent) traffic
 * wreck `spans_ahead` spans ahead of slot 0 in slot 0's own sub-lane, already fully faded in.
 * Returns the slot, -1 when none is free. */
int td5_ai_traffic_dev_plant_wreck(int spans_ahead)
{
    return td5_ai_traffic_dev_plant_wreck_at(0, spans_ahead);
}

/* [round Z ZB] wrecks retired by the 0x100 arm this race + the last one (slot, age in ticks, nearest camera car in spans) */
void td5_ai_traffic_wreck_retire_stats(int *n, int *last_slot, int *last_age, int *last_near)
{
    if (n) *n = s_trf_wreck_retired_n;
    if (last_slot) *last_slot = s_trf_wreck_last_slot;
    if (last_age) *last_age = s_trf_wreck_last_age;
    if (last_near) *last_near = s_trf_wreck_last_near;
}

/* [round F FD wrecks] DEV, `fdw1-wreck-push`: a live, moving, down-track traffic car (not a cop, not a wreck) between
 * lo and hi spans ahead of slot 0 on the main road, -1 none. */
int td5_ai_traffic_dev_pick_mover(int lo, int hi)
{
    const int ring = td5_track_get_ring_length();
    const int sp0 = (int)(int16_t)ACTOR_I16(actor_ptr(0), ACTOR_SPAN_NORMALIZED);
    int s, end = g_active_actor_count;
    if (end > g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS) end = g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS;
    if (end > TD5_MAX_TOTAL_ACTORS) end = TD5_MAX_TOTAL_ACTORS;
    for (s = g_traffic_slot_base; s < end; s++) {
        char *a = actor_ptr(s);
        const int raw = (int)ACTOR_I16(a, ACTOR_SPAN_RAW), d = (int)(int16_t)ACTOR_I16(a, ACTOR_SPAN_NORMALIZED) - sp0;
        if (s_trf_dyn_state[s] != TRF_DYN_ACTIVE || s_trf_dyn_alpha[s] < 255 || g_cop_is_cop[s] || g_actor_broken_down[s]) continue;
        if (route_state(s)[RS_ROUTE_DIRECTION_POLARITY] != 0 || (ring > 0 && raw >= ring)) continue;
        if (ACTOR_I32(a, ACTOR_LONGITUDINAL_SPEED) < 0x2000 || d < lo || d > hi) continue;
        return s;
    }
    return -1;
}

/* [round Z ZB] the same plant ahead of racer `anchor` (zb2-wreck-retire plants it in front of an AI racer) */
int td5_ai_traffic_dev_plant_wreck_at(int anchor, int spans_ahead)
{
    const int ring = td5_track_get_ring_length(), nspan = td5_track_get_span_count();
    int lo = g_traffic_slot_base, hi = g_active_actor_count, pick = -1, sp, span, lanes, lane, pol;
    char *pl = (anchor >= 0 && anchor < TD5_MAX_TOTAL_ACTORS) ? actor_ptr(anchor) : NULL;   /* [round F FD] traffic too */
    if (!td5_ai_traffic_dynamic_active() || !pl || nspan <= 0) return -1;
    if (hi > lo + TD5_MAX_TRAFFIC_SLOTS) hi = lo + TD5_MAX_TRAFFIC_SLOTS;
    if (hi > TD5_MAX_TOTAL_ACTORS) hi = TD5_MAX_TOTAL_ACTORS;
    for (int s = lo; s < hi; s++) if (s_trf_dyn_state[s] == TRF_DYN_INACTIVE && s != 9) { pick = s; break; }
    if (pick < 0) return -1;
    sp = (int)(int16_t)ACTOR_I16(pl, ACTOR_SPAN_NORMALIZED);
    span = sp + spans_ahead;
    if (g_track_is_circuit && ring > 0) span %= ring;
    if (span < 0 || span >= nspan) return -1;
    lanes = td5_track_get_span_lane_count(span);
    if (lanes <= 0) return -1;
    lane = (int)ACTOR_U8(pl, ACTOR_SUB_LANE_INDEX);
    if (lane >= lanes) lane = lanes - 1;
    pol = trf_dyn_lane_direction_at(span, lanes, lane);
    trf_dyn_place(pick, span, lane, pol);
    s_trf_dyn_state[pick] = TRF_DYN_ACTIVE;
    s_trf_dyn_alpha[pick] = 255;
    g_cop_is_cop[pick] = 0;
    g_cop_phase[pick]  = COP_IDLE;
    g_cop_target[pick] = -1;
    td5_ai_mark_actor_broken_down(pick);
    TD5_LOG_I(LOG_TAG, "ye1 DEV: wreck planted in slot %d on span %d lane %d/%d pol %d (%d spans ahead of slot %d at %d)",
              pick, span, lane, lanes, pol, spans_ahead, anchor, sp);
    return pick;
}
#endif

/* [round F FD feature 5] the selftest: a traffic slot's direction (0 down-track, 1 oncoming), -1 when not traffic or
 * a wreck (a wreck does not drive: seed 2001, a crashed car shunted onto a corridor's first span read as wrong way) */
int td5_ai_traffic_slot_polarity(int slot)
{
    if (slot < g_traffic_slot_base || slot >= TD5_MAX_TOTAL_ACTORS) return -1;
    if (g_actor_broken_down[slot]) return -1;
    return route_state(slot)[RS_ROUTE_DIRECTION_POLARITY] ? 1 : 0;
}
