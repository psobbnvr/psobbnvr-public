#pragma once

// Game-camera takeover: writes the tracked head pose into the game's
// camera object every frame, so the game's CPU-side work (billboards, lens
// flares, particles, culling, audio panning) follows the real view.
//
// The camera object has two position/target pairs: +0x178/+0x184 builds
// the view matrix, and the game's update smooths it toward a goal pair at
// +0x1A0/+0x1AC set by the chase-cam logic, building the view before our
// BeginScene hook. So the takeover:
//   1. writes both pairs, so the smoothing converges on our pose;
//   2. lets d3d8to9_device.cpp substitute the view matrix at the game's
//      SetTransform(D3DTS_VIEW, &0x00ACBF80) with the inverse head pose;
//   3. with VR running, lets stereo::BeginEye build each eye's view from
//      the pose directly (the game's look-at, up = +y, cannot carry roll).
//
// Seated-space anchor: origin at the character's feet raised to eye level
// (measured head height + eye_offset_m with [vr] eye_height_auto, else
// eye_height_m); seated forward (-z) maps to the character's facing at
// capture (Recenter() re-captures). World scale is applied by the VR
// backend before poses arrive here.
//
// Every read is guarded: on a bad frame (transition, no entity, camera
// being rebuilt) nothing is written and the renderer appends the pose to
// the game's view instead.
//
// Called three times per game tick: from Present before the frame is
// submitted, the first placement after the game's update, where the tick's
// easing is done and the HUD is placed for the frame; from Present right
// after WaitPoses; and from the BeginScene that follows. The game's update
// does not run in between.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <windows.h>
#include <d3d9.h>

#include "psobbvr_eyeheight.hpp"
#include "psobbvr_log.hpp"
#include "psobbvr_probe.hpp"
#include "psobbvr_vr.hpp"

namespace gamecam {

// Camera object pointer (constructed at 0x004D2BA2 / 0x004D345A).
constexpr uintptr_t CAMERA_PTR_ADDR = 0x00A48A54;
// The camera's vtable: checked before any write so a freed or
// half-constructed object is never touched.
constexpr uintptr_t CAMERA_VTABLE_ADDR = 0x00AFC590;
constexpr uintptr_t CAMERA_POS_OFFSET = 0x178;       // vec3 + vec3 target at +0x184
constexpr uintptr_t CAMERA_GOAL_POS_OFFSET = 0x1A0;  // vec3 + vec3 target at +0x1AC

// Vtable slot of the camera's per-frame update method (entry 1, original
// 0x004D386C, thiscall, no args). Its smoothing and goal recompute
// (camera-mode state machine under 0x4d3abc) overwrite our writes and the
// smoothing rates at +0x1B8 every frame, so the slot is patched to
// re-assert the pose right after the original returns.
constexpr uintptr_t CAMERA_VTABLE_UPDATE_SLOT = 0x00AFC594;
constexpr uintptr_t CAMERA_UPDATE_ORIGINAL = 0x004D386C;

// The update's third sub-call (0x004D3EF4) is not hooked: the renderer
// doesn't use the game's derived camera state, only audio and culling do.

// The warm-up window after a map change: this many game ticks (~0.27 s) of
// good Apply() calls, three per tick, long enough for the game's spawn
// placement to land (the floor id can flip a few frames before
// position/facing). With [vr] warmup_drive the view is driven through the
// window and its yaw snaps to the live facing, so a late facing write lands
// at once under the arrival fade; with 0 nothing is written until it ends.
constexpr int SETTLE_TICKS = 8;
constexpr int SETTLE_APPLIES = 3 * SETTLE_TICKS;

// The game's view matrix slot (filled by 0x0082F130, then
// SetTransform(D3DTS_VIEW, &slot) at 0x0082F1A2); the pointer identifies
// the per-frame view set to substitute. The projection slot (set at
// 0x0082EE92) holds the scene projection - the game sets other
// projections in a frame too (the backdrop pass uses the window aspect,
// half the horizontal scale on our double-wide window).
constexpr uintptr_t GAME_VIEW_SLOT_ADDR = 0x00ACBF80;
constexpr uintptr_t GAME_PROJ_SLOT_ADDR = 0x00ACBF40;

// Player entity table + local player index; feet position vec3 at +0x38,
// facing at +0x60 as an int32 binary angle (65536 = 360 degrees, 0 =
// facing +z). Forward = (sin theta, 0, cos theta).
constexpr uintptr_t ENTITY_TABLE_ADDR = 0x00A94254;
constexpr uintptr_t ENTITY_INDEX_ADDR = 0x00A9C4F4;
constexpr uintptr_t ENTITY_POS_OFFSET = 0x38;
constexpr uintptr_t ENTITY_FACING_OFFSET = 0x60;
// Aim point vec3 (x, feet_y + 8.75, z): chest height, fixed for all
// builds; logged by the eye-height tracker.
constexpr uintptr_t ENTITY_AIM_OFFSET = 0x74;
constexpr uintptr_t ENTITY_FLOOR_OFFSET = 0x3F0;  // area/floor id

// The chase-cam keeps its look-at target ~50 units ahead; the same
// spacing is written.
constexpr float TARGET_DISTANCE = 50.0f;

// Pitch cap for the game's up=+y look-at only (the rendered view has no
// limit), so it never degenerates looking straight up or down.
constexpr float MIN_HORIZONTAL = 0.09f;  // ~ +/-85 degrees

// Seated forward's world direction (unit xz) and the head position in
// seated space at capture. Recenter() re-captures both, putting the
// wearer's current head position on the character's eye point.
inline bool anchor_valid = false;
inline bool want_recenter = true;
// Counts anchor captures, so a consumer of the tracked pose can tell the
// forward was re-captured.
inline unsigned recenter_count = 0;
inline float anchor_dx = 0.0f, anchor_dz = -1.0f;
inline float anchor_p0[3] = {};
// The wearer's yaw at capture, tracking space, unit xz ((0,-1) = tracking
// forward). See the capture site.
inline float anchor_hx = 0.0f, anchor_hz = -1.0f;

// Yaw follow: the seated forward, smoothed toward the
// character's facing, so turning the character turns the view. Vector
// smoothing avoids angle wraparound; an exact 180 snaps. Each game tick
// takes FOLLOW_STEPS steps of FOLLOW_ALPHA, closing 49% of a small gap
// (~0.15 s settle). One step of that size is not the same thing: on a wide
// gap a blend and renormalize turns further in small steps than in one.
// In a steady turn the view runs behind the character by the time
// FollowDelayMs gives, 35 ms.
inline float follow_dx = 0.0f, follow_dz = -1.0f;
constexpr float FOLLOW_ALPHA = 0.2f;
constexpr int FOLLOW_STEPS = 3;
inline float follow_alpha = FOLLOW_ALPHA;  // 1 = no easing

inline float FollowDelayMs(float alpha) {
    const float left = powf(1.0f - alpha, (float)FOLLOW_STEPS);  // of the gap, after a tick
    return 1000.0f / 30.0f * left / (1.0f - left);
}

// Eases the unit direction (x, z) toward (tx, tz) by `steps` steps of
// `alpha`; a blend with no direction left (mid-180) snaps to (sx, sz).
inline void EaseDirection(float& x, float& z, float tx, float tz, float sx, float sz,
                          int steps, float alpha = FOLLOW_ALPHA) {
    for (int i = 0; i < steps; i++) {
        x += (tx - x) * alpha;
        z += (tz - z) * alpha;
        const float n = sqrtf(x * x + z * z);
        if (n > 0.05f) {
            x /= n;
            z /= n;
        } else {
            x = sx;
            z = sz;
        }
    }
}

// HUD lock ([vr] hud_lock): the level forward direction the HUD faces
// (tracking space), sent each Apply (VRInterface::SetHudAnchor). Both
// modes use the view's forward, which only stick turns move. Mode 1 is
// smoothed like the yaw follow, or with head_move 2 follows the head
// through a dead zone (HudGazeFollow). Recenter re-seeds.
inline float hud_fx = 0.0f, hud_fz = -1.0f;
inline bool hud_reseed = true;

// The dead-zoned gaze follow: the HUD rests until the head has stayed more
// than hud_follow_deg from it for hud_follow_wait_s, then glides back in
// front of the head on a critically damped spring and rests again. Out of
// menus a glide chases the head. While a menu is open the zone is
// hud_follow_menu_deg, and it holds for a moving HUD too: a glide heads
// for where the head looked when it started (or when the menu opened) and
// moves on only when the head leaves the zone around that point, so
// reading across the menu never drags it along. The menu closing sends a
// running glide after the head again.
inline bool hud_gaze_gliding = false;
inline float hud_gaze_away_s = 0.0f;  // time the head has spent outside
inline float hud_gaze_vel = 0.0f;     // glide speed, radians per second
inline double hud_gaze_prev_t = 0.0;  // 0 = no previous call
inline bool hud_gaze_fixed = false;   // the glide heads for hud_gaze_tx/tz
inline float hud_gaze_tx = 0.0f, hud_gaze_tz = -1.0f;

inline void HudGazeReset() {
    hud_gaze_gliding = false;
    hud_gaze_away_s = 0.0f;
    hud_gaze_vel = 0.0f;
    hud_gaze_prev_t = 0.0;
    hud_gaze_fixed = false;
}

// Signed angle that turns direction a onto direction b (level unit
// vectors).
inline float YawBetween(float ax, float az, float bx, float bz) {
    return atan2f(ax * bz - az * bx, ax * bx + az * bz);
}


// One step of the gaze follow on hud_fx/hud_fz; head = the tracking-space
// head pose, ticks as in Apply.
inline void HudGazeFollow(const D3DMATRIX& head, int ticks) {
    // With the smooth camera every update is shown for the same time, however
    // unevenly the updates come: all of it goes to the one call per update
    // that eases. Else the time since the last call.
    const double now = vrmod::NowSeconds(), span = vrmod::Get()->UpdateSpan();
    float dt = 0.0f;
    if (hud_gaze_prev_t > 0.0)
        dt = static_cast<float>(span <= 0.0 ? now - hud_gaze_prev_t : ticks > 0 ? span : 0.0);
    hud_gaze_prev_t = now;
    if (dt > 0.1f)
        dt = 0.1f;  // a hitch must not count as a long look away
    // The head's yaw (forward is -(row 3)); near straight up or down it has
    // none, so hold.
    float hx = -head._31, hz = -head._33;
    const float hn = sqrtf(hx * hx + hz * hz);
    if (hn < 0.2f)
        return;
    hx /= hn;
    hz /= hn;
    const bool menu = diag::ui_focused;
    const float zone_deg =
        menu ? vrmod::config.hud_follow_menu_deg : vrmod::config.hud_follow_deg;
    const float zone = zone_deg * (3.14159265f / 180.0f);
    // A glide in a menu heads for a fixed point: the head's direction when
    // the menu opened mid-glide, or (below) when the glide started. It
    // moves on only when the head leaves the zone around that point.
    if (!menu) {
        hud_gaze_fixed = false;
    } else if (hud_gaze_gliding && !hud_gaze_fixed) {
        hud_gaze_fixed = true;
        hud_gaze_tx = hx;
        hud_gaze_tz = hz;
        diag::Log("hudfollow: menu opened mid-glide - the glide heads for where the head looks "
                  "now (%+.0f deg from the HUD)",
                  YawBetween(hud_fx, hud_fz, hx, hz) * 57.2958f);
    } else if (hud_gaze_gliding) {
        const float off = YawBetween(hud_gaze_tx, hud_gaze_tz, hx, hz);
        if (fabsf(off) > zone) {
            hud_gaze_tx = hx;
            hud_gaze_tz = hz;
            diag::Log("hudfollow: head %+.0f deg off the glide's end (menu zone %.0f) - it "
                      "heads for the head now", off * 57.2958f, zone_deg);
        }
    }
    const float tx = hud_gaze_fixed ? hud_gaze_tx : hx;
    const float tz = hud_gaze_fixed ? hud_gaze_tz : hz;
    // Signed angle that turns the HUD's direction onto the target's.
    const float gap = YawBetween(hud_fx, hud_fz, tx, tz);
    if (!hud_gaze_gliding) {
        if (fabsf(gap) <= zone) {
            hud_gaze_away_s = 0.0f;
            return;
        }
        hud_gaze_away_s += dt;
        if (hud_gaze_away_s < vrmod::config.hud_follow_wait_s)
            return;
        diag::Log("hudfollow: head %+.0f deg off the HUD for %.2f s, gliding (%s zone %.0f)",
                  gap * 57.2958f, hud_gaze_away_s, menu ? "menu" : "field", zone_deg);
        hud_gaze_gliding = true;
        hud_gaze_away_s = 0.0f;
        hud_gaze_vel = 0.0f;
        if (menu) {
            hud_gaze_fixed = true;
            hud_gaze_tx = hx;
            hud_gaze_tz = hz;
        }
    }
    // Critically damped spring toward the target, in the closed form that is
    // stable at any dt (Game Programming Gems 4, 1.10): starts from rest,
    // so the HUD eases off rather than jumping, and settles to 5% in
    // hud_follow_glide_s.
    const float omega = 4.74f / vrmod::config.hud_follow_glide_s;
    const float x = omega * dt;
    const float decay = 1.0f / (1.0f + x + 0.48f * x * x + 0.235f * x * x * x);
    const float temp = (hud_gaze_vel - omega * gap) * dt;
    hud_gaze_vel = (hud_gaze_vel - omega * temp) * decay;
    float step = gap + (temp - gap) * decay;
    if ((gap > 0.0f) == (step > gap)) {  // never overshoot the target
        step = gap;
        hud_gaze_vel = 0.0f;
    }
    const float c = cosf(step), s = sinf(step);
    const float nx = hud_fx * c - hud_fz * s;
    const float nz = hud_fx * s + hud_fz * c;
    const float nn = sqrtf(nx * nx + nz * nz);
    hud_fx = nx / nn;
    hud_fz = nz / nn;
    // Caught up (within a degree, nearly still): rest again.
    if (fabsf(gap - step) < 0.0175f && fabsf(hud_gaze_vel) < 0.1f) {
        hud_gaze_gliding = false;
        hud_gaze_vel = 0.0f;
        hud_gaze_fixed = false;
    }
}

// Attack view hold ([vr] attack_view_hold): an attack turns the
// character toward its target without turning the view. Facing changes
// while the action mode is 5..7 (attacking) accumulate in hold_offset
// (BAMS) and the view follows facing - hold_offset. Afterwards
// movement.hpp turns the character back in capped steps, reported in
// hold_drain_pending so the hold absorbs only those and stick turns
// still move the view. A snap turn during an attack is taken out of it, so
// the view turns at once and the drain turns the body after. Recenter
// zeroes it.
constexpr uintptr_t ENTITY_ACTION_MODE_OFFSET = 0x32E;  // short: 5..7 = attack
inline int32_t hold_offset = 0;
inline int32_t hold_prev_facing = 0;
inline bool hold_prev_valid = false;
inline bool hold_was_attacking = false;
inline int32_t hold_attack_start = 0;  // offset at the attack's start (log)
inline int32_t hold_drain_pending = 0;  // |BAMS| movement commanded this tick

// Head-directed walking ([vr] head_move = 2): while walking, movement.hpp
// turns the character toward the head's yaw without turning the view.
// That turn accumulates in follow_offset (BAMS, same sign as hold_offset)
// and never drains; the view follows facing - hold_offset - follow_offset.
// Each tick's step is handed over in follow_pending_step and moved into
// follow_offset when the game gets that facing (movement.hpp
// AbsorbFollowStep). Recenter zeroes it.
inline int32_t follow_offset = 0;
inline int32_t follow_pending_step = 0;    // signed BAMS commanded this tick
inline int32_t follow_pending_target = 0;  // the facing it lands on (16-bit)

// Snap turning (movement.hpp): a snap turns the view a tick before the
// body - the game's update runs after this frame's placement, so a facing
// changed there is drawn a frame before the view could follow. snap_preview
// (BAMS, the facing's sign) is a snap shown in the view but not yet in the
// facing; it joins the view target and moves into the facing when the
// snap lands. snap_view: the next Apply takes the yaw follow straight to
// its target instead of easing there (a preview starting or dropped, or
// the attack hold taking a snap). Consumed by that Apply.
inline int32_t snap_preview = 0;
inline bool snap_view = false;

// Counts the placements where the view jumped instead of moving: a new
// anchor (spawn, recenter), a snap turn, or the character warping. For
// code that measures motion through the world from one frame to the next.
inline unsigned view_jumps = 0;
// The yaw follow landing at once on a target closer than this (cosine,
// 3 degrees) is not a jump.
constexpr float VIEW_JUMP_COS = 0.99863f;
// A horizontal feet step above this (units, per placement) is a warp.
constexpr float WARP_STEP = 5.0f;

// The look direction Apply writes into the camera, as a facing-style BAMS
// angle (direction (sin, cos)); valid while written_this_frame.
// Head-directed walking steers by it (movement.hpp).
inline int32_t look_yaw_bams = 0;

// Run lean: smoothed feet movement drives a forward camera offset, as the
// run animation leans the head forward and would show the torso.
inline float prev_feet[3] = {};
inline bool prev_feet_valid = false;
inline float run_smooth = 0.0f;  // the feet's step per game tick, smoothed
// The step per tick (units) that gives the full lean; a full run is ~1.5.
constexpr float RUN_STEP_FULL = 0.8171f;
constexpr float RUN_ALPHA = 0.2213f;  // per game tick: 63% in ~0.13 s

// Head pose in world space this frame (seated pose x anchor), valid while
// written_this_frame. stereo::BeginEye builds the eye views from it and
// SetTransform substitutes its inverse for the game's view.
inline D3DMATRIX world_from_head = vrmod::Identity();
inline bool written_this_frame = false;
// The raw tracked head pose world_from_head was built from this frame.
// See WorldFromTracking.
inline D3DMATRIX head_at_apply = vrmod::Identity();
// The eye level above the feet this frame (game units): with the head at
// its recentered place, the camera sits this far above the feet.
inline float eye_units_at_apply = 0.0f;

// Position + target last written by Apply(), re-written by the update
// hook after the game's camera logic runs (only while written_this_frame,
// so it goes quiet during map transitions).
inline float pending_fields[6] = {};

// What the anchor was captured against. The camera object survives area
// changes, so those are detected by the entity pointer and floor id.
// settle_counter counts the spawn warm-up (SETTLE_APPLIES).
inline uintptr_t anchor_camera_obj = 0;
inline uintptr_t anchor_entity = 0;
inline uint32_t anchor_floor = 0xFFFFFFFF;
inline int settle_counter = 0;
// Placement at the window's first call, for the log line at its end (how
// far the game moved the character after the floor id flipped).
inline int32_t warmup_first_facing = 0;
inline float warmup_first_feet[3] = {};

// Set by the renderer at each frame end: the burst tunnel (lobby <-> game)
// holds the screen. The new player entity is readable before the tunnel
// ends, so the warm-up must not drive the view over it.
inline bool tunnel_latched = false;

inline bool Enabled() {
    switch (vrmod::config.game_camera) {
    case 1: return vrmod::Get()->Ready();
    case 2: return true;
    default: return false;
    }
}

// cam[0..2] = position, cam[3..5] = target. Null unless the object is
// readable and still carries the camera vtable.
inline float* ResolveCameraPair(uintptr_t offset) {
    if (!diag::Accessible(CAMERA_PTR_ADDR, 4, false))
        return nullptr;
    const uintptr_t obj = *reinterpret_cast<const uintptr_t*>(CAMERA_PTR_ADDR);
    if (obj == 0 || !diag::Accessible(obj, 4, false))
        return nullptr;
    if (*reinterpret_cast<const uintptr_t*>(obj) != CAMERA_VTABLE_ADDR)
        return nullptr;
    if (!diag::Accessible(obj + offset, 24, true))
        return nullptr;
    return reinterpret_cast<float*>(obj + offset);
}

inline uintptr_t ResolveEntity() {
    if (!diag::Accessible(ENTITY_INDEX_ADDR, 4, false))
        return 0;
    const uint32_t index = *reinterpret_cast<const uint32_t*>(ENTITY_INDEX_ADDR);
    if (index >= 12)  // lobby holds at most 12 players
        return 0;
    if (!diag::Accessible(ENTITY_TABLE_ADDR + 4 * index, 4, false))
        return 0;
    const uintptr_t entity = *reinterpret_cast<const uintptr_t*>(ENTITY_TABLE_ADDR + 4 * index);
    if (entity == 0 || !diag::Accessible(entity + ENTITY_POS_OFFSET, 0x30, false))
        return 0;
    return entity;
}

// Writes the stashed pose into both pairs, only if this frame's Apply()
// succeeded and the object being updated is the live, active camera.
inline void ReassertFields(void* self) {
    if (!written_this_frame || !Enabled())
        return;
    if (!diag::Accessible(CAMERA_PTR_ADDR, 4, false) ||
        *reinterpret_cast<void**>(CAMERA_PTR_ADDR) != self)
        return;
    if (float* cam = ResolveCameraPair(CAMERA_POS_OFFSET))
        memcpy(cam, pending_fields, 24);
    if (float* goal = ResolveCameraPair(CAMERA_GOAL_POS_OFFSET))
        memcpy(goal, pending_fields, 24);
}

// __fastcall stands in for __thiscall: this arrives in ecx, edx is unused.
using ThiscallFn = void(__fastcall*)(void* self, void* edx);
inline ThiscallFn original_camera_update = nullptr;

// Re-assert after the update so later readers (culling, effects) see the
// head pose.
inline void __fastcall CameraUpdateHook(void* self, void* edx) {
    original_camera_update(self, edx);
    ReassertFields(self);
}

inline void InstallHooks() {
    static bool tried = false;
    if (tried)
        return;
    tried = true;

    // Vtable hook on the update method (data patch, no code bytes).
    const ThiscallFn current =
        *reinterpret_cast<ThiscallFn*>(CAMERA_VTABLE_UPDATE_SLOT);
    if (reinterpret_cast<uintptr_t>(current) != CAMERA_UPDATE_ORIGINAL)
        probe::Log("gamecam: camera vtable update entry is %p, expected 0x%08X - hooking anyway",
                   current, (unsigned)CAMERA_UPDATE_ORIGINAL);
    DWORD old_protect;
    if (VirtualProtect(reinterpret_cast<void*>(CAMERA_VTABLE_UPDATE_SLOT), 4,
                       PAGE_READWRITE, &old_protect)) {
        original_camera_update = current;
        *reinterpret_cast<ThiscallFn*>(CAMERA_VTABLE_UPDATE_SLOT) = CameraUpdateHook;
        VirtualProtect(reinterpret_cast<void*>(CAMERA_VTABLE_UPDATE_SLOT), 4,
                       old_protect, &old_protect);
        probe::Log("gamecam: camera-update vtable hook installed (original %p)", current);
    } else {
        probe::Log("gamecam: VirtualProtect on the camera vtable FAILED (%lu)", GetLastError());
    }
}

inline void Recenter() {
    want_recenter = true;
}

// True while the renderer should build eye views from world_from_head
// (needs a tracked pose; flat debug mode 2 uses the game's matrices).
inline bool DrivesView() {
    return written_this_frame && vrmod::Get()->Ready();
}

inline void GetWorldFromHead(D3DMATRIX &out) {
    out = world_from_head;
}

// Takes a tracked pose (row-vector, tracking space, game units) into game
// world space relative to the final head placement (world_from_head,
// comfort offsets included), so the eye-to-hand relationship stays exact
// under eye_forward_m and run lean. Used for the controller hands; valid
// only while the takeover resolved this frame.
inline bool WorldFromTracking(const D3DMATRIX &tracked_pose, D3DMATRIX &out) {
    if (!written_this_frame)
        return false;
    out = vrmod::Multiply(
        vrmod::Multiply(tracked_pose, vrmod::RigidInverse(head_at_apply)),
        world_from_head);
    return true;
}

// The substitute for the game's view matrix while the takeover runs: the
// inverse head pose (with roll). Used by SetTransform when the game sets
// its view from GAME_VIEW_SLOT_ADDR.
inline bool SubstituteGameView(const D3DMATRIX *source, D3DMATRIX &out) {
    if (!written_this_frame ||
        reinterpret_cast<uintptr_t>(source) != GAME_VIEW_SLOT_ADDR)
        return false;
    out = vrmod::RigidInverse(world_from_head);
    return true;
}

// Places the camera. ticks: the game ticks to ease the smoothed parts by (the
// yaw follow, the HUD lock, the run lean); 0 places it again where they stand.
// The HUD's gaze follow goes by the clock at every call, or with the smooth
// camera by the time an update is shown, where ticks > 0.
inline void Apply(int ticks) {
    // Only goes true again if everything below resolves, so the update
    // hook and the renderer never act on stale state.
    written_this_frame = false;
    if (!Enabled()) {
        want_recenter = true;  // re-capture forward on the next activation
        settle_counter = 0;
        // A character-select relog can reuse the same entity/camera memory
        // on the same floor, so the area-change test below would miss it;
        // drop the old character's height samples here.
        eyeheight::OnAnchorReset();
        return;
    }
    InstallHooks();
    float* cam = ResolveCameraPair(CAMERA_POS_OFFSET);
    const uintptr_t entity = ResolveEntity();
    const float* feet = entity != 0
        ? reinterpret_cast<const float*>(entity + ENTITY_POS_OFFSET) : nullptr;
    // Feet that are not finite or absurdly far out are a half-built entity.
    const bool feet_sane = feet != nullptr &&
                           std::isfinite(feet[0]) && std::isfinite(feet[1]) &&
                           std::isfinite(feet[2]) && fabsf(feet[0]) < 1e5f &&
                           fabsf(feet[1]) < 1e5f && fabsf(feet[2]) < 1e5f;
    if (cam == nullptr || !feet_sane) {
        settle_counter = 0;  // transition in progress - restart the warm-up
        eyeheight::OnAnchorReset();  // same stale-ring rule as the menu gap
        return;
    }

    // A new camera object, entity or floor id means a fresh spawn:
    // re-anchor after the settle.
    const uintptr_t camera_obj = reinterpret_cast<uintptr_t>(cam) - CAMERA_POS_OFFSET;
    uint32_t floor_id = anchor_floor;
    if (diag::Accessible(entity + ENTITY_FLOOR_OFFSET, 4, false))
        floor_id = *reinterpret_cast<const uint32_t*>(entity + ENTITY_FLOOR_OFFSET);
    if (camera_obj != anchor_camera_obj || entity != anchor_entity ||
        floor_id != anchor_floor) {
        anchor_camera_obj = camera_obj;
        anchor_entity = entity;
        anchor_floor = floor_id;
        want_recenter = true;
        settle_counter = 0;
        eyeheight::OnAnchorReset();  // fresh spawn: don't mix areas/poses
    }
    // The standing head height from the class and proportions, checked
    // every Apply so a new character given this entity's address is
    // recomputed.
    eyeheight::OnApply(entity);
    // A runtime recenter moves the seated origin, invalidating anchor_p0:
    // re-anchor at once.
    if (vrmod::Get()->PollRecentered())
        want_recenter = true;
    // A live world-scale change leaves anchor_p0 in the old scale.
    if (vrmod::config.recenter_request) {
        vrmod::config.recenter_request = false;
        want_recenter = true;
    }
    const bool warming = settle_counter < SETTLE_APPLIES;
    if (warming) {
        settle_counter++;
        const int32_t facing_now =
            *reinterpret_cast<const int32_t*>(entity + ENTITY_FACING_OFFSET);
        if (settle_counter == 1) {
            warmup_first_facing = facing_now;
            memcpy(warmup_first_feet, feet, sizeof(warmup_first_feet));
        }
        if (settle_counter == SETTLE_APPLIES) {
            // Window over: the character has stood idle since the spawn,
            // so capture its standing head height.
            eyeheight::CaptureStanding("settle");
            const float dx = feet[0] - warmup_first_feet[0];
            const float dy = feet[1] - warmup_first_feet[1];
            const float dz = feet[2] - warmup_first_feet[2];
            diag::Log("gamecam: warm-up done, facing moved %+.1f deg, feet moved %.2f units",
                      static_cast<int16_t>(static_cast<uint32_t>(facing_now - warmup_first_facing)) *
                          (360.0f / 65536.0f),
                      sqrtf(dx * dx + dy * dy + dz * dz));
        }
        if (!vrmod::config.warmup_drive || tunnel_latched)
            return;
    }

    D3DMATRIX head = vrmod::Identity();
    const bool have_pose = vrmod::Get()->GetHeadPose(head);
    if (!have_pose && vrmod::config.game_camera != 2)
        return;  // VR running but no pose yet this session

    if (want_recenter || !anchor_valid) {
        // Seated forward anchors to the character's facing, not the chase
        // camera (spawn cameras can view the character side-on or from
        // the front).
        const int32_t facing_bams =
            *reinterpret_cast<const int32_t*>(entity + ENTITY_FACING_OFFSET);
        const float theta = facing_bams * (6.2831853f / 65536.0f);
        anchor_dx = sinf(theta);
        anchor_dz = cosf(theta);
        anchor_p0[0] = head._41;
        anchor_p0[1] = head._42;
        anchor_p0[2] = head._43;
        // The wearer's yaw at capture. Tracking zero is wherever the
        // headset faced at session start (OpenXR LOCAL space), so the
        // head's own forward is captured: recenter then means "the way I
        // face now is the character's forward". Head forward is -(row 3);
        // looking straight up or down keeps tracking forward.
        float hx = -head._31, hz = -head._33;
        const float hn = sqrtf(hx * hx + hz * hz);
        if (hn > 0.2f) {
            anchor_hx = hx / hn;
            anchor_hz = hz / hn;
        } else {
            anchor_hx = 0.0f;
            anchor_hz = -1.0f;
        }
        follow_dx = anchor_dx;
        follow_dz = anchor_dz;
        prev_feet_valid = false;
        run_smooth = 0.0f;
        hold_offset = 0;
        hold_prev_valid = false;
        hold_drain_pending = 0;
        follow_offset = 0;
        follow_pending_step = 0;
        hud_reseed = true;
        anchor_valid = true;
        want_recenter = false;
        recenter_count++;
        view_jumps++;
        diag::Log("gamecam: anchor facing=%d (theta %.1f deg) fwd=(%.3f,%.3f) headyaw=(%.3f,%.3f) feet=(%.1f,%.1f,%.1f)%s",
                  facing_bams, theta * 57.2958f,
                  anchor_dx, anchor_dz, anchor_hx, anchor_hz,
                  feet[0], feet[1], feet[2], warming ? " (warm-up: driving)" : "");
    }
    if (warming) {
        // The placement may still land: no run-lean ramp or attack hold
        // from it, and the HUD snaps with the view.
        prev_feet_valid = false;
        hold_prev_valid = false;
        hud_reseed = true;
    }

    // Current character facing (used by yaw-follow and the run lean).
    const int32_t live_bams =
        *reinterpret_cast<const int32_t*>(entity + ENTITY_FACING_OFFSET);
    const float live_theta = live_bams * (6.2831853f / 65536.0f);
    const float live_fx = sinf(live_theta);
    const float live_fz = cosf(live_theta);

    // Yaw follow: smooth the seated forward toward the live facing, less
    // the view offsets (hold_offset, follow_offset).
    float fwd_dx, fwd_dz;
    {
        // The direction the view chases.
        float target_fx = live_fx, target_fz = live_fz;
        if (vrmod::config.attack_view_hold) {
            bool attacking = false;
            if (diag::Accessible(entity + ENTITY_ACTION_MODE_OFFSET, 2, false)) {
                const short mode = *reinterpret_cast<const short*>(
                    entity + ENTITY_ACTION_MODE_OFFSET);
                attacking = mode >= 5 && mode <= 7;
            }
            const int32_t delta = hold_prev_valid
                ? static_cast<int16_t>(static_cast<uint32_t>(live_bams - hold_prev_facing))
                : 0;
            hold_prev_facing = live_bams;
            hold_prev_valid = true;
            if (attacking) {
                if (!hold_was_attacking)
                    hold_attack_start = hold_offset;
                hold_offset = static_cast<int16_t>(
                    static_cast<uint32_t>(hold_offset + delta));
            } else {
                if (hold_was_attacking && hold_offset != hold_attack_start)
                    diag::Log("viewhold: attack turned the character %+.1f deg, "
                              "view held (offset now %+.1f deg)",
                              static_cast<int16_t>(static_cast<uint32_t>(
                                  hold_offset - hold_attack_start)) *
                                  (360.0f / 65536.0f),
                              hold_offset * (360.0f / 65536.0f));
                if (delta != 0 && hold_offset != 0 && hold_drain_pending > 0 &&
                    (delta > 0) != (hold_offset > 0)) {
                    // movement.hpp's re-align step: drain the offset by it
                    // (the view holds); anything beyond is a real turn.
                    const int32_t mag = delta > 0 ? delta : -delta;
                    const int32_t omag = hold_offset > 0 ? hold_offset : -hold_offset;
                    int32_t a = mag < omag ? mag : omag;
                    if (a > hold_drain_pending)
                        a = hold_drain_pending;
                    hold_offset += delta > 0 ? a : -a;
                }
                hold_drain_pending = 0;
            }
            hold_was_attacking = attacking;
        }
        // The view's target: facing - hold_offset - follow_offset, plus a
        // snap not yet landed.
        const int32_t view_off =
            (vrmod::config.attack_view_hold ? hold_offset : 0) + follow_offset -
            snap_preview;
        if (view_off != 0) {
            const float t_theta =
                (live_bams - view_off) * (6.2831853f / 65536.0f);
            target_fx = sinf(t_theta);
            target_fz = cosf(t_theta);
        }
        // Jump: a late placement turn, or a snap turn, lands at once.
        if (warming || snap_view) {
            if (follow_dx * target_fx + follow_dz * target_fz < VIEW_JUMP_COS)
                view_jumps++;
            follow_dx = target_fx;
            follow_dz = target_fz;
            snap_view = false;
        } else {
            EaseDirection(follow_dx, follow_dz, target_fx, target_fz, live_fx, live_fz,
                          ticks * FOLLOW_STEPS, follow_alpha);
        }
        fwd_dx = follow_dx;
        fwd_dz = follow_dz;
    }

    // Seated -> world: a yaw taking the wearer's captured forward
    // (anchor_hx/hz) to (fwd_dx, fwd_dz), placed so the captured head
    // position lands on the character's eye point. eff = fwd rotated back
    // by the captured head yaw (eff = fwd when the head faced tracking -z).
    const float eff_dx = -fwd_dx * anchor_hz + fwd_dz * anchor_hx;
    const float eff_dz = -fwd_dz * anchor_hz - fwd_dx * anchor_hx;
    D3DMATRIX anchor = vrmod::Identity();
    anchor._11 = -eff_dz; anchor._13 = eff_dx;
    anchor._31 = -eff_dx; anchor._33 = -eff_dz;
    const float eye_x = feet[0];
    // Eye level above the feet: the standing head height (the proportions',
    // else the sampled capture) + eye_offset_m with auto on, else the
    // fixed eye_height_m (also the fallback before either exists).
    float eye_units = vrmod::config.eye_height_m * vrmod::config.world_scale;
    if (vrmod::config.eye_height_auto && eyeheight::Valid())
        eye_units = eyeheight::Units() +
                    vrmod::config.eye_offset_m * vrmod::config.world_scale;
    eye_units_at_apply = eye_units;
    const float eye_y = feet[1] + eye_units;
    const float eye_z = feet[2];
    anchor._41 = eye_x - (anchor_p0[0] * anchor._11 + anchor_p0[2] * anchor._31);
    anchor._42 = eye_y - anchor_p0[1];
    anchor._43 = eye_z - (anchor_p0[0] * anchor._13 + anchor_p0[2] * anchor._33);

    // HUD lock: the view's forward; then world -> tracking by the
    // transposed anchor rotation. Mode 1 with head-directed walking follows
    // the head instead, through the dead zone: following the body would
    // drag the HUD to wherever the head looked while walking.
    {
        const float wx = fwd_dx, wz = fwd_dz;
        const float tx = wx * anchor._11 + wz * anchor._13;
        const float tz = wx * anchor._31 + wz * anchor._33;
        const bool gaze_follow = vrmod::config.hud_lock == 1 &&
                                 vrmod::config.head_move == 2 && have_pose;
        if (!gaze_follow)
            HudGazeReset();
        if (hud_reseed || vrmod::config.hud_lock != 1) {
            hud_fx = tx;
            hud_fz = tz;
            hud_reseed = false;
            HudGazeReset();
        } else if (gaze_follow) {
            HudGazeFollow(head, ticks);
        } else {
            EaseDirection(hud_fx, hud_fz, tx, tz, tx, tz, ticks * FOLLOW_STEPS);
        }
        vrmod::Get()->SetHudAnchor(vrmod::config.hud_lock != 0, hud_fx, hud_fz);
    }

    head_at_apply = head;  // for WorldFromTracking

    world_from_head = vrmod::Multiply(head, anchor);

    // The eyes sit forward of the tracked head center: push the pose along
    // the head's own forward (follows pitch).
    const float fwd_units = vrmod::config.eye_forward_m * vrmod::config.world_scale;
    world_from_head._41 -= world_from_head._31 * fwd_units;
    world_from_head._42 -= world_from_head._32 * fwd_units;
    world_from_head._43 -= world_from_head._33 * fwd_units;

    // The feet's step since the last placement. A warp is a jump of the
    // view, not locomotion.
    float step = 0.0f;
    if (prev_feet_valid) {
        const float sdx = feet[0] - prev_feet[0];
        const float sdz = feet[2] - prev_feet[2];
        step = sqrtf(sdx * sdx + sdz * sdz);
        if (step > WARP_STEP) {
            step = 0.0f;
            view_jumps++;
        }
    }
    prev_feet[0] = feet[0];
    prev_feet[1] = feet[1];
    prev_feet[2] = feet[2];
    prev_feet_valid = true;

    // Run lean: the run animation puts the head forward of and below the
    // standing eye point, so shift the camera along the facing and down by
    // run_down_m, ramped by smoothed feet speed. Warps are ignored.
    if (vrmod::config.run_forward_m != 0.0f ||
        vrmod::config.run_down_m != 0.0f) {
        for (int i = 0; i < ticks; i++)
            run_smooth += (step / ticks - run_smooth) * RUN_ALPHA;
        float lean = run_smooth / RUN_STEP_FULL;
        if (lean > 1.0f)
            lean = 1.0f;
        const float lean_units = lean * vrmod::config.run_forward_m * vrmod::config.world_scale;
        world_from_head._41 += live_fx * lean_units;
        world_from_head._43 += live_fz * lean_units;
        world_from_head._42 -=
            lean * vrmod::config.run_down_m * vrmod::config.world_scale;
    }

    // Head forward = -(z axis) in the row-vector pose. Clamp the pitch for
    // the game's look-at only; the rendered view keeps the full pose.
    float fx = -world_from_head._31;
    const float fy = -world_from_head._32;
    float fz = -world_from_head._33;
    const float horizontal = sqrtf(fx * fx + fz * fz);
    if (horizontal < MIN_HORIZONTAL) {
        if (horizontal > 1e-6f) {
            fx *= MIN_HORIZONTAL / horizontal;
            fz *= MIN_HORIZONTAL / horizontal;
        } else {
            fx = anchor_dx * MIN_HORIZONTAL;
            fz = anchor_dz * MIN_HORIZONTAL;
        }
    }
    const float scale = TARGET_DISTANCE / sqrtf(fx * fx + fy * fy + fz * fz);
    look_yaw_bams = (int32_t)lroundf(atan2f(fx, fz) * (32768.0f / 3.14159265f)) & 0xFFFF;

    cam[0] = world_from_head._41;
    cam[1] = world_from_head._42;
    cam[2] = world_from_head._43;
    cam[3] = cam[0] + fx * scale;
    cam[4] = cam[1] + fy * scale;
    cam[5] = cam[2] + fz * scale;
    // Write the goal pair too, and stash the values for the update hook to
    // re-assert after the game's camera logic.
    if (float* goal = ResolveCameraPair(CAMERA_GOAL_POS_OFFSET))
        memcpy(goal, cam, 24);
    memcpy(pending_fields, cam, 24);
    written_this_frame = true;

    static bool logged = false;
    if (!logged) {
        logged = true;
        probe::Log("gamecam: takeover active (mode %d): camera (%.1f, %.1f, %.1f) -> (%.1f, %.1f, %.1f)",
                   vrmod::config.game_camera, cam[0], cam[1], cam[2], cam[3], cam[4], cam[5]);
    }
}

} // namespace gamecam
