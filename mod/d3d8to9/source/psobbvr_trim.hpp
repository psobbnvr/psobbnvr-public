#pragma once

// First-person head trim: hides the player's own head, face and hair.
//
// Primary route: the game draws the head cluster through one routine
// (HEAD_DRAW_ADDR, the player draw's step after the body walk), so a hook
// there brackets the local player's head, hair and face draws and the
// draw paths skip everything inside the bracket: nothing to learn, every
// frame from the first, the same for every class. The matrix sets still
// run, so the eye-height sampler keeps its head samples.
//
// Fallback (the hook off or not installed): at idle the head parts draw
// within ~0.25 m of the head anchor and nothing else comes that close, but
// in attack lunges the head swings out to ~0.5 m while the mag hovers down
// to ~0.38 m, so position alone cannot tell them apart. Position
// bootstraps; texture identity decides:
//  - Learn zone (trim_radius_m around the anchor): draws are hidden and
//    their stage-0 texture is learned as head content.
//  - Wide zone (trim_wide_m): draws are hidden only if their texture was
//    learned, so the mag and weapon are never hidden.
//  - The body, arms included, draws under the root matrix at the feet,
//    outside both zones.
// The learned set is kept across area changes (the character's textures
// live for the whole game). d3d8to9 keeps one wrapper per D3D9 texture
// address and hands it back when D3D9 reuses the address, so CreateTexture
// is the one moment a learned pointer can start naming another texture:
// OnTextureCreated forgets it there. Only active while VR drives the view.
// RHW/UI draws must not reach SuppressNow (it learns as a side effect).

#include "psobbvr_eyeheight.hpp"
#include "psobbvr_gamecam.hpp"
#include "psobbvr_probe.hpp"
#include "psobbvr_vr.hpp"

#include "MinHook.h"

namespace trim {

// Head point and feet in world space; valid only when the view was
// written this frame.
inline bool valid = false;
inline float head[3] = {};
inline float feet[3] = {};

// The head-cluster draw: the player draw 0x689DEC calls it after the
// body walk with the entity in ECX (one other caller, 0x6ABD31). It
// draws up to three models the entity holds - +0x9A8 pushed on bone
// 58's matrix, +0x9A4 and +0x9A0 on bone 59's (the last through
// 0x4E70C4 with the face state at +0x930 and the fade at +0x6FC) -
// each under its own matrix from the character-model matrix-set site.
constexpr uintptr_t HEAD_DRAW_ADDR = 0x0068A088;
using HeadDrawFn = void(__fastcall*)(void* entity, void* edx);
inline HeadDrawFn original_head_draw = nullptr;
inline bool head_hook_installed = false;
// Inside the local player's head draw: every world draw is skipped.
inline bool head_draw_active = false;
inline int head_draws_hidden = 0;       // this pass
inline int head_draws_hidden_last = 0;  // the last pass that hid any

// Zone of the most recent WORLD matrix: 0 = outside, 1 = wide, 2 = learn.
inline int zone = 0;
// Most recent WORLD translation (for the diagnostic logs).
inline float last_world[3] = {};

// The body root matrix sits at the feet (the drop shadow 0.3 units above;
// lunges move it horizontally) and comes from the game's character
// matrix-set routine. When the current WORLD matrix is the body root and
// body_cull is set, the draw paths cull backfaces so the torso interior
// vanishes when the camera is inside it (the game draws characters
// two-sided).
inline bool body_zone = false;
inline DWORD game_cullmode = 3;  // shadows the game's D3DRS_CULLMODE

// Stage-0 texture currently bound (wrapper pointer, identity only - never
// dereferenced).
inline const void* current_texture = nullptr;

// BeginScene passes so far (two per game frame).
inline int frame_counter = 0;

// Learned head textures (usually 4-6 per character, new ones each time a
// game is entered). A full set drops its longest-unseen entry.
constexpr int MAX_LEARNED = 32;
inline const void* learned[MAX_LEARNED] = {};
inline int learned_seen[MAX_LEARNED] = {};  // frame_counter when last drawn in a zone
inline int learned_count = 0;


// A texture is learned only after this many consecutive frames in the
// learn zone: the head is there every frame, while the mag, a swinging
// weapon or an enemy in melee only pass through.
constexpr int LEARN_STREAK = 30;
struct Candidate {
    const void* tex;
    int last_frame;
    int streak;
};
inline Candidate candidates[8] = {};

inline void ResetLearned() {
    learned_count = 0;
    for (Candidate& c : candidates)
        c = {};
}

inline int LearnedIndex(const void* t) {
    for (int i = 0; i < learned_count; i++)
        if (learned[i] == t)
            return i;
    return -1;
}

inline bool Known(const void* t) {
    return LearnedIndex(t) >= 0;
}

inline void RemoveLearned(int i) {
    learned_count--;
    learned[i] = learned[learned_count];
    learned_seen[i] = learned_seen[learned_count];
}

inline void Learn(const void* t) {
    if (learned_count == MAX_LEARNED) {
        int oldest = 0;
        for (int i = 1; i < learned_count; i++)
            if (learned_seen[i] < learned_seen[oldest])
                oldest = i;
        diag::Log("trim: set full, dropped texture %p (unseen for %d passes)",
                  learned[oldest], frame_counter - learned_seen[oldest]);
        RemoveLearned(oldest);
    }
    learned[learned_count] = t;
    learned_seen[learned_count] = frame_counter;
    learned_count++;
}

// Called by CreateTexture with the wrapper it returns: if that pointer was
// learned (or half-learned), it named a texture that is gone.
inline void OnTextureCreated(const void* t) {
    const int i = LearnedIndex(t);
    if (i >= 0) {
        RemoveLearned(i);
        diag::Log("trim: forgot texture %p (its address now holds a new texture), %d left",
                  t, learned_count);
    }
    for (Candidate& c : candidates)
        if (c.tex == t)
            c = {};
}

inline void OnFrame() {
    valid = false;
    zone = 0;
    frame_counter++;
    if (head_draws_hidden > 0)
        head_draws_hidden_last = head_draws_hidden;
    head_draws_hidden = 0;
    if (vrmod::config.trim_reset_pending) {
        vrmod::config.trim_reset_pending = false;
        ResetLearned();
    }
    if (vrmod::config.trim_status_request) {
        vrmod::config.trim_status_request = false;
        diag::Log("trim: %s; head draw %s (hook %s, %d draws hidden last pass); "
                  "learn %.2f m, wide %.2f m, %d learned textures",
                  vrmod::config.trim_head ? "on" : "off",
                  vrmod::config.trim_head_draw ? "on" : "off",
                  head_hook_installed ? "in" : "NOT installed", head_draws_hidden_last,
                  vrmod::config.trim_radius_m, vrmod::config.trim_wide_m, learned_count);
    }
    if (!vrmod::config.trim_head || !gamecam::written_this_frame)
        return;
    const uintptr_t entity = gamecam::ResolveEntity();
    if (entity == 0)
        return;
    const float* entity_feet = reinterpret_cast<const float*>(entity + gamecam::ENTITY_POS_OFFSET);
    feet[0] = entity_feet[0];
    feet[1] = entity_feet[1];
    feet[2] = entity_feet[2];
    head[0] = feet[0];
    // The anchor is the character's real head height (~16 units), not the
    // view's eye height: measured per character with eye_height_auto,
    // else trim_anchor_m (meters, so it scales with world_scale).
    float anchor_units = vrmod::config.trim_anchor_m * vrmod::config.world_scale;
    if (vrmod::config.eye_height_auto && eyeheight::Valid())
        anchor_units = eyeheight::Units();
    head[1] = feet[1] + anchor_units;
    head[2] = feet[2];
    valid = true;
}

// boxed = the viewport is a sub-box (the minimap radar), which draws our
// arrow at our x/z at height 0 - never body or head content.
// character_site = the set came from the game's character matrix-set
// routine (partmap::BODY_ROOT_W_SET_SITE).
inline void OnWorldTransform(const D3DMATRIX& m, bool boxed, bool character_site) {
    zone = 0;
    body_zone = false;
    if (!valid || boxed)
        return;
    last_world[0] = m._41;
    last_world[1] = m._42;
    last_world[2] = m._43;
    const float dx = m._41 - head[0];
    const float dy = m._42 - head[1];
    const float dz = m._43 - head[2];
    const float d2 = dx * dx + dy * dy + dz * dz;
    const float learn_r = vrmod::config.trim_radius_m * vrmod::config.world_scale;
    const float wide_r = vrmod::config.trim_wide_m * vrmod::config.world_scale;
    if (d2 < learn_r * learn_r)
        zone = 2;
    else if (d2 < wide_r * wide_r)
        zone = 1;
    // Body root: at the feet, allowing horizontal root motion; the
    // vertical window excludes the drop shadow (+0.3 units). Position alone
    // is not enough: a map piece with its pivot on the floor under the
    // player passes it too, and would lose every face.
    const float fdy = m._42 - feet[1];
    const float fdx = m._41 - feet[0];
    const float fdz = m._43 - feet[2];
    body_zone = (character_site || !vrmod::config.body_cull_site) &&
                fdy > -0.15f && fdy < 0.15f && fdx * fdx + fdz * fdz < 4.0f;
}

inline void OnSetTexture(DWORD stage, const void* texture) {
    if (stage == 0) {
        current_texture = texture;
        diag::current_texture0 = texture;
    }
}

// Whether to hide the current world-space draw. Call sites must exclude
// RHW draws first (this learns as a side effect).
inline bool SuppressNow() {
    if (!valid)
        return false;
    if (head_draw_active) {
        head_draws_hidden++;
        return true;
    }
    if (zone == 0) {
        return false;
    }
    if (zone == 2) {
        // Always hidden here; learning needs a LEARN_STREAK.
        const int k = current_texture != nullptr ? LearnedIndex(current_texture) : -1;
        if (k >= 0)
            learned_seen[k] = frame_counter;
        if (current_texture != nullptr && k < 0) {
            Candidate* slot = nullptr;
            for (Candidate& c : candidates)
                if (c.tex == current_texture) { slot = &c; break; }
            if (slot == nullptr) {
                slot = &candidates[0];
                for (Candidate& c : candidates)
                    if (c.last_frame < slot->last_frame)
                        slot = &c;
                *slot = { current_texture, 0, 0 };
            }
            if (slot->last_frame != frame_counter) {
                // Allows a stride of 2: BeginScene runs twice per game
                // frame, so world draws land on every other count.
                slot->streak = (slot->last_frame >= frame_counter - 2) ? slot->streak + 1 : 1;
                slot->last_frame = frame_counter;
                if (slot->streak >= LEARN_STREAK) {
                    Learn(current_texture);
                    *slot = {};
                    diag::Log("trim: learned texture %p at (%.1f, %.1f, %.1f), head (%.1f, %.1f, %.1f), %d total",
                              current_texture, last_world[0], last_world[1], last_world[2],
                              head[0], head[1], head[2], learned_count);
                }
            }
        }
        return true;
    }
    const int k = current_texture != nullptr ? LearnedIndex(current_texture) : -1;
    if (k >= 0)
        learned_seen[k] = frame_counter;
    return k >= 0;
}

// True when the current world-space draw is the player body and
// [vr] body_cull is set (1 culls clockwise faces, 2 counterclockwise).
// Applied only by the user-pointer draw paths, which the body always takes.
// The path does not identify the body: map pieces come from vertex buffers
// with vertex fog, but from CPU-built arrays with the game's fog
// emulation - hence the matrix-set routine test in OnWorldTransform. The
// game draws everything with cull mode NONE, so game_cullmode stays valid
// even though the overlay's state-block restore bypasses it.
inline bool BodyCullActive() {
    if (!(valid && body_zone && vrmod::config.body_cull != 0))
        return false;
    diag::bodycull_applied++;
    return true;
}

// Probe-mode log of the cull state at a draw: device cull mode, the
// shadow, the body override and the WORLD translation.
inline void ProbeCull(IDirect3DDevice9* dev, bool body) {
    if (!probe::enabled)
        return;
    DWORD c = 0;
    dev->GetRenderState(D3DRS_CULLMODE, &c);
    probe::Log("cull=%lu shadow=%lu body=%d world=(%.2f,%.2f,%.2f)", c, game_cullmode,
               body ? 1 : 0, last_world[0], last_world[1], last_world[2]);
}

inline DWORD BodyCullMode() {
    return vrmod::config.body_cull == 1 ? D3DCULL_CW : D3DCULL_CCW;
}

// The head-cluster draw, bracketed for the local player while VR drives
// the view (valid) and the draw route is on.
inline void __fastcall HookHeadDraw(void* entity, void* edx) {
    const bool mine = !head_draw_active && valid && vrmod::config.trim_head_draw &&
                      reinterpret_cast<uintptr_t>(entity) == gamecam::ResolveEntity();
    if (mine)
        head_draw_active = true;
    original_head_draw(entity, edx);
    if (mine)
        head_draw_active = false;
}

// Called from every BeginScene; hooks once. Without the hook the
// texture route alone hides the head.
inline void Install() {
    static bool tried = false;
    if (tried)
        return;
    tried = true;
    const MH_STATUS status = MH_Initialize();
    if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
        diag::Log("trim: MH_Initialize failed (%d) - the head is hidden by its textures only",
                  (int)status);
        return;
    }
    if (MH_CreateHook(reinterpret_cast<void*>(HEAD_DRAW_ADDR),
                      reinterpret_cast<void*>(&HookHeadDraw),
                      reinterpret_cast<void**>(&original_head_draw)) != MH_OK ||
        MH_EnableHook(reinterpret_cast<void*>(HEAD_DRAW_ADDR)) != MH_OK) {
        diag::Log("trim: head draw hook failed - the head is hidden by its textures only");
        return;
    }
    head_hook_installed = true;
    diag::Log("trim: head draw 0x%08X hooked", (unsigned)HEAD_DRAW_ADDR);
}

} // namespace trim
