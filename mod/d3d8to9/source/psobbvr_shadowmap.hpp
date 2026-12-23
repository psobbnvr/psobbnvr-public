#pragma once

// The game's detailed shadows (its Shadow detail setting at Medium or High)
// in VR.
//
// Once a frame, before the scene, the game draws the characters around in
// flat black into a texture, seen from straight above (the shadow pass:
// opened by 0x0050269C, closed by 0x00502A70). Each ground mesh of the map
// is then drawn with that texture over it: 0x00502B14 turns on texture
// stage 1, whose coordinates the device makes from the vertex's position in
// camera space and the stage's matrix,
//     inverse(scene view) x light view x light projection x bias,
// and 0x00502C30 turns it off after the mesh.
//
// That only holds while the device draws with the game's own camera. Here
// the light's view arrives through the slot the head pose is swapped into,
// the camera is an eye's and not the one the game inverted, and the light
// stands 80 units ahead of the game's camera, which carries the head pose.
// So:
//   - the pass is drawn with a light of our own: parallel, its direction
//     fixed in the world, centred on the player's feet in steps of whole
//     texels. Turning the head changes nothing in it, and walking does not
//     make the edges crawl;
//   - it takes the characters around the player, not around a point ahead
//     of the gaze (LIGHT_CENTER_ADDR);
//   - what the first-person view hides or trims is drawn in it all the same;
//   - each eye gets inverse(eye view) x (world to shadow texture), so a
//     shadow lies at one place in the world for both.
// While the game's own camera makes the view, its light is kept and only the
// last point applies.
//
// The setting is the player's, in the game's registry key.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <windows.h>
#include <d3d9.h>

#include "psobbvr_d3d9ex.hpp"
#include "psobbvr_eyestate.hpp"
#include "psobbvr_gamecam.hpp"
#include "psobbvr_log.hpp"
#include "psobbvr_vr.hpp"

namespace shadowmap {

// The Shadow detail setting (16-bit: 0 Low, 1 Medium, a 512 map, 2 High, a
// 1024 one). The loader 0x00482B38 writes it once, before the device is
// created; the getter 0x00482A18 is asked on every use, so a change acts at
// once.
constexpr uintptr_t SHADOW_DETAIL_ADDR = 0x00A46C5E;
constexpr uint16_t DETAIL_LOW = 0;
// The shadow texture's entry in the texture list at 0x009BA400. Null = no
// texture; the pass set-up does not check, and reads through it.
constexpr uintptr_t TEXTURE_ENTRY_ADDR = 0x00A72AB4;
// Its size, written when it is created.
constexpr uintptr_t TEXTURE_HEIGHT_ADDR = 0x009BA408;
constexpr uintptr_t TEXTURE_WIDTH_ADDR = 0x009BA40C;
// Creates and clears the texture (cdecl, no arguments); does nothing while
// the setting is 0. The area set-up calls it (table 0x009F8500), and the
// area's end releases the texture (0x00502664) whatever the setting is.
constexpr uintptr_t CREATE_TEXTURE_FN = 0x00502E78;
// 1 while the pass draws: set at 0x0050285B, cleared at 0x00502A80.
constexpr uintptr_t PASS_OPEN_ADDR = 0x00A72A8C;
// 1 while a ground mesh is drawn with the shadow on it: set at 0x00502B5C,
// cleared at 0x00502C40.
constexpr uintptr_t RECEIVER_OPEN_ADDR = 0x00A72A90;
// The point (vec3) the pass takes characters around, written by the set-up
// at 0x00502800. Its only reader once the light is placed is the range test
// 0x00502C78 (cdecl(pos*, radius), horizontal, about 195 units).
constexpr uintptr_t LIGHT_CENTER_ADDR = 0x00A72A80;
constexpr uintptr_t CASTER_RANGE_FN = 0x00502C78;
// How dark a shadow is: the alpha of the flat black, an immediate float in
// the pass set-up (mov dword ptr [esp+60h], 3F266666h at 0x005029C3).
constexpr uintptr_t DARKNESS_IMMEDIATE = 0x005029C7;
constexpr float GAME_DARKNESS = 0.65f;
// inverse(view), stored with every view by 0x00837688; the light's while the
// pass is open.
constexpr uintptr_t INVERSE_VIEW_ADDR = 0x00ACD420;
// The entity's bone matrices (64 of 64 bytes), relative to the view its
// body was last posed under.
constexpr uintptr_t ENTITY_BONES_OFFSET = 0xE0;
constexpr size_t BONE_ARRAY_BYTES = 64 * 64;

// How far the light's near and far planes lie from the player's feet, units.
constexpr double LIGHT_DEPTH = 2000.0;

// Something of ours stands between the game and the device (stereo, or the
// head pose in the camera). Latched when the game binds a target of its own,
// so the pass and the meshes that use it agree; false leaves every call as
// the game makes it.
inline bool active = false;
// The current pass: started, and drawn with our light.
inline bool pass_begun = false;
inline bool own_light = false;
inline D3DMATRIX light_view = {};
inline D3DMATRIX light_proj = {};
// World position to shadow texture coordinate, for the light in use.
inline D3DMATRIX texture_from_world = {};

inline bool PassFlag() {
    return *reinterpret_cast<const volatile int*>(PASS_OPEN_ADDR) != 0;
}
inline bool ReceiverFlag() {
    return *reinterpret_cast<const volatile int*>(RECEIVER_OPEN_ADDR) != 0;
}
// The game is drawing the shadow map, and we look after it.
inline bool PassOpen() {
    return active && vrmod::config.shadow_fix && PassFlag();
}
// The game is drawing a ground mesh with the shadow map on it.
inline bool ReceiverOpen() {
    return active && vrmod::config.shadow_fix && ReceiverFlag();
}


// Every draw, first thing: true = it belongs to the shadow map and goes to
// the device as it is.
inline bool PassDraw() {
    return PassOpen();
}

// Aims our light at the player's feet. The axes come from the direction
// alone, so the texel grid the centre is snapped to is fixed in the world.
inline bool AimLight(const float* feet) {
    const int w = *reinterpret_cast<const int*>(TEXTURE_WIDTH_ADDR);
    const int h = *reinterpret_cast<const int*>(TEXTURE_HEIGHT_ADDR);
    if (w < 16 || h < 16 || !std::isfinite(feet[0]) || !std::isfinite(feet[1]) ||
        !std::isfinite(feet[2]))
        return false;
    constexpr double RAD = 3.14159265358979 / 180.0;
    const double tilt = vrmod::config.detail_shadow_tilt_deg * RAD;
    const double dir = vrmod::config.detail_shadow_dir_deg * RAD;
    // z points at the light, x = (0,0,1) x z, y = z x x.
    const double z[3] = {-sin(tilt) * sin(dir), cos(tilt), -sin(tilt) * cos(dir)};
    const double len = sqrt(z[0] * z[0] + z[1] * z[1]);
    const double x[3] = {-z[1] / len, z[0] / len, 0.0};
    const double y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2],
                         z[0] * x[1] - z[1] * x[0]};
    const double half = vrmod::config.detail_shadow_size * 0.5;
    // The pass draws inside a one-texel border it leaves empty (viewport 1, 1,
    // size - 2), so that is how many texels the square spans.
    const double step_x = 2.0 * half / (w - 2), step_y = 2.0 * half / (h - 2);
    const double cx =
        floor((feet[0] * x[0] + feet[1] * x[1] + feet[2] * x[2]) / step_x + 0.5) * step_x;
    const double cy =
        floor((feet[0] * y[0] + feet[1] * y[1] + feet[2] * y[2]) / step_y + 0.5) * step_y;
    const double cz = feet[0] * z[0] + feet[1] * z[1] + feet[2] * z[2];
    // Texture coordinate of a point at p, q in the square's axes (-half to
    // half): the texel the viewport above puts it on, sampled at its centre.
    const double ku = (w * 0.5 - 1.0) / w / half, u0 = (w * 0.5 + 0.5) / w;
    const double kv = -(h * 0.5 - 1.0) / h / half, v0 = (h * 0.5 + 0.5) / h;

    light_view = vrmod::Identity();
    light_proj = vrmod::Identity();
    texture_from_world = vrmod::Identity();
    for (int i = 0; i < 3; i++) {
        light_view.m[i][0] = (float)x[i];
        light_view.m[i][1] = (float)y[i];
        light_view.m[i][2] = (float)z[i];
        texture_from_world.m[i][0] = (float)(ku * x[i]);
        texture_from_world.m[i][1] = (float)(kv * y[i]);
        texture_from_world.m[i][2] = 0.0f;
    }
    light_view._41 = (float)-cx;
    light_view._42 = (float)-cy;
    light_view._43 = (float)-(cz + LIGHT_DEPTH);
    texture_from_world._41 = (float)(u0 - ku * cx);
    texture_from_world._42 = (float)(v0 - kv * cy);
    light_proj._11 = light_proj._22 = (float)(1.0 / half);
    light_proj._33 = (float)(-1.0 / (2.0 * LIGHT_DEPTH));
    return true;
}

// The player's bone matrices as they were before the pass, which poses the
// bodies again under the light's view. The scene's own draw reads the last
// pose before it has written a new one (hands::PublishArrayBone).
inline uint8_t saved_bones[BONE_ARRAY_BYTES];
inline void* saved_bones_at = nullptr;

inline void SaveBones(uintptr_t entity) {
    saved_bones_at = nullptr;
    if (entity == 0 || !diag::Accessible(entity + ENTITY_BONES_OFFSET, 4, false))
        return;
    void* const bones = *reinterpret_cast<void**>(entity + ENTITY_BONES_OFFSET);
    if (bones == nullptr ||
        !diag::Accessible(reinterpret_cast<uintptr_t>(bones), BONE_ARRAY_BYTES, true))
        return;
    memcpy(saved_bones, bones, BONE_ARRAY_BYTES);
    saved_bones_at = bones;
}

inline void RestoreBones() {
    if (saved_bones_at != nullptr)
        memcpy(saved_bones_at, saved_bones, BONE_ARRAY_BYTES);
    saved_bones_at = nullptr;
}

// The pass's first transform: its target is bound and cleared, nothing is
// drawn yet, and the set-up is done with LIGHT_CENTER_ADDR.
inline void BeginPass(IDirect3DDevice9* dev) {
    pass_begun = true;
    static int logged_width = 0;
    const int width = *reinterpret_cast<const int*>(TEXTURE_WIDTH_ADDR);
    if (width != logged_width) {
        logged_width = width;
        diag::Log("shadowmap: detailed shadows drawn (texture %dx%d)", width,
                  *reinterpret_cast<const int*>(TEXTURE_HEIGHT_ADDR));
    }
    const uintptr_t entity = gamecam::ResolveEntity();
    own_light = false;
    if (vrmod::config.shadow_own_light && gamecam::DrivesView() && entity != 0) {
        const float* const feet =
            reinterpret_cast<const float*>(entity + gamecam::ENTITY_POS_OFFSET);
        own_light = AimLight(feet);
        if (own_light)
            memcpy(reinterpret_cast<void*>(LIGHT_CENTER_ADDR), feet, 3 * sizeof(float));
    }
    SaveBones(entity);
    // The border has to stay empty: coordinates outside the map are clamped
    // onto it. The game clears it only when it creates the texture.
    D3DVIEWPORT9 vp;
    if (SUCCEEDED(dev->GetViewport(&vp))) {
        const D3DVIEWPORT9 whole = {
            0, 0, *reinterpret_cast<const DWORD*>(TEXTURE_WIDTH_ADDR),
            *reinterpret_cast<const DWORD*>(TEXTURE_HEIGHT_ADDR), 0.0f, 1.0f};
        dev->SetViewport(&whole);
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
        dev->SetViewport(&vp);
        eyestate::ForgetViewport();
    }
}

// The view or projection the pass draws with, for the one the game sets.
inline const D3DMATRIX* PassTransform(IDirect3DDevice9* dev, D3DTRANSFORMSTATETYPE state,
                                      const D3DMATRIX* game) {
    if (!pass_begun)
        BeginPass(dev);
    if (!own_light)
        return game;
    return state == D3DTS_VIEW ? &light_view : &light_proj;
}

// The game binds a render target: one of its own (offscreen) or the screen
// again. The screen's return ends the pass.
inline void OnTargetBound(bool offscreen, bool stereo_on) {
    if (pass_begun)
        RestoreBones();
    pass_begun = false;
    if (offscreen)
        active = stereo_on || gamecam::Enabled();
}

// Stage 1's matrix for a view: from its camera space to the shadow texture.
inline D3DMATRIX TextureMatrix(const D3DMATRIX& view) {
    return vrmod::Multiply(vrmod::RigidInverse(view), texture_from_world);
}

// The game sets stage 1's matrix for a ground mesh. Returns the one for the
// view the device has now; the eyes set theirs in OnEyeView. The game's own
// light is taken from its matrix, with the view it was built from (the CPU
// copy, whatever was swapped in on the device) multiplied back in.
inline D3DMATRIX OnReceiver(const D3DMATRIX& game, const D3DMATRIX& device_view) {
    if (!own_light)
        texture_from_world = vrmod::Multiply(
            *reinterpret_cast<const D3DMATRIX*>(gamecam::GAME_VIEW_SLOT_ADDR), game);
    return TextureMatrix(device_view);
}

// An eye's view was set for the next draw.
inline void OnEyeView(IDirect3DDevice9* dev, [[maybe_unused]] int eye, const D3DMATRIX& view) {
    if (!ReceiverFlag())
        return;
    const bool ours = ReceiverOpen();
    D3DMATRIX tex = {};
    if (ours) {
        tex = TextureMatrix(view);
        dev->SetTransform(D3DTS_TEXTURE1, &tex);
    }
}

// The game's range test for the pass, for the held weapons: theirs asks the
// screen's edges, which are the game's own light's while the pass is open.
inline bool InCasterRange(const float* pos, float radius) {
    using RangeFn = int(__cdecl*)(const float*, float);
    return reinterpret_cast<RangeFn>(CASTER_RANGE_FN)(pos, radius) != 0;
}

// ---- The setting ------------------------------------------------------------
//
// It may only be above 0 in a loaded area while the texture is there. The
// game sees to that itself: every area's set-up creates the texture, every
// area's end releases it, and the pass runs in neither. (The frames of a
// loading screen in between do find a player and no texture.) Lowering the
// setting is safe at any time.

inline float darkness_written = GAME_DARKNESS;

inline void WriteDarkness(float value) {
    if (value == darkness_written)
        return;
    void* const at = reinterpret_cast<void*>(DARKNESS_IMMEDIATE);
    // Only where the game's own value, or ours, stands.
    if (memcmp(at, &darkness_written, 4) != 0)
        return;
    DWORD old_protect;
    if (!VirtualProtect(at, 4, PAGE_EXECUTE_READWRITE, &old_protect))
        return;
    memcpy(at, &value, 4);
    VirtualProtect(at, 4, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), at, 4);
    darkness_written = value;
}


// Every BeginScene, on the game's thread and before its shadow pass.
inline void OnFrame() {
    uint16_t& detail = *reinterpret_cast<uint16_t*>(SHADOW_DETAIL_ADDR);
    static bool logged = false;
    if (!logged) {
        logged = true;
        diag::Log("shadowmap: Shadow detail %u (0 Low, 1 Medium, 2 High)", (unsigned)detail);
    }
    if (!d3d9ex::active) {
        // A plain (not Ex) device cannot be reset while the game holds the
        // texture. The first frames come long before the first area, so
        // none is ever created.
        if (detail != DETAIL_LOW) {
            detail = DETAIL_LOW;
            diag::Log("shadowmap: Shadow detail held at Low (no D3D9Ex device)");
        }
        return;
    }
    WriteDarkness(detail != DETAIL_LOW ? vrmod::config.detail_shadow_darkness : GAME_DARKNESS);
}


} // namespace shadowmap
