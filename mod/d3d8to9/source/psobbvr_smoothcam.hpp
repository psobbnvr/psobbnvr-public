#pragma once
// Smooth camera ([vr] smooth_camera): several pictures per game update.
//
// The game updates and draws 30 times a second, so a walking or turning
// view steps 30 times a second. With the smooth camera every scene draw goes
// into further pictures too, stacked below the update's own in the eye
// target, whose camera stands part of the way between the last update's
// place and this one's. The backend shows them one after the other, at the
// display's refresh rate. It plans them too: every picture is made for one
// moment on the display, and its camera stands where the way from the last
// update to this one is at that moment (vrmod::VRInterface::PlannedPictures,
// PictureFraction). So the number of pictures may change from update to
// update, and none of them need show this update's camera exactly.
//
// Only the camera moves between the pictures. The world is drawn where this
// update has it, so what moves by itself still steps with the game, except the
// characters of [vr] smooth_characters (psobbvr_smoothbodies.hpp). The
// local player's body, hands and weapon travel with the camera: they are
// drawn from this update's full camera in every picture ("own" draws),
// which keeps them in one place in the view. Seen from the camera on its
// way, they would swing out and snap back at every update.
//
// The hands move by themselves as well, and the headset software knows where a
// controller was or will be at any moment. So with [vr] smooth_arms each picture
// has the hands at a moment of its own (vrmod::VRInterface::GetPictureHand).
// A hand and what it holds are one stiff piece: their draws get a camera that
// moves the other way (LEFT_HAND, RIGHT_HAND). The arms bend, and are posed for
// each picture (psobbvr_smootharms.hpp). What the game acts on, swings and aim,
// is the update's own hand pose (GetHandPose) as without this.
//
// The camera's place is the matrix from tracking space to the game world
// (gamecam: a turn about the vertical and a shift). The head is tracked in
// tracking space and is not part of the blend: each picture has the head
// pose of the moment it will be shown (GetPictureHead).

#include <cmath>
#include <cstdint>
#include <cstring>
#include <windows.h>
#include <d3d9.h>

#include "psobbvr_gamecam.hpp"
#include "psobbvr_smoothbodies.hpp"
#include "psobbvr_vr.hpp"

namespace smoothcam {

// Pictures the eye target can hold; fixed when it is created.
inline int slots = 1;
// A size asked for that the card could not give; not asked for again.
inline int slots_refused = 0;
// Pictures being drawn. Between a Present and the scene that follows it is
// `slots`, so that the game's clear reaches all of them.
inline int count = 1;
// The picture the current draw call goes to: 1 .. count-1 in the order of
// time, then 0, the last.
inline int picture = 0;
// This update's pictures have cameras on the way. Otherwise there is one,
// with the camera as gamecam has it.
inline bool blended = false;

// How many pictures the eye target should hold: as many as the refresh rate
// needs, 3 (up to 90 Hz) while it is not known.
inline int SlotsWanted() {
    if (!vrmod::config.enabled || vrmod::config.smooth_camera < 1)
        return 1;
    const int most = vrmod::config.smooth_camera == 1 ? vrmod::kMaxPictures
                                                      : vrmod::config.smooth_camera;
    int wanted = vrmod::Get()->WantedPictures();
    if (wanted <= 0)
        wanted = 3;
    return wanted < 2 ? 2 : wanted > most ? most : wanted;
}

// ---- The player's own draws -------------------------------------------------

// Inside the player's body walk, the held weapon's draw, its trail, the
// player's own mag's draw, or a draw of the mod's own at the hands.
inline int own_scopes = 0;
// Within one of those: the hand (0 left, 1 right) the draw is stiff with, or -1.
inline int hand = -1;
struct HandScope {
    const int before;
    explicit HandScope(int h) : before(hand) { hand = h; }
    ~HandScope() { hand = before; }
    HandScope(const HandScope&) = delete;
    HandScope& operator=(const HandScope&) = delete;
};
struct OwnScope {
    const bool mine;
    explicit OwnScope(bool m) : mine(m) { own_scopes += mine ? 1 : 0; }
    ~OwnScope() { own_scopes -= mine ? 1 : 0; }
    OwnScope(const OwnScope&) = delete;
    OwnScope& operator=(const OwnScope&) = delete;
};

// The shield has no bracket. It is a model
// placed through the game's shared matrix helper close to the player, so a
// matrix from there within reach of the feet counts as the player's, unless
// something stood in exactly that place an update ago: a gate post or a box
// does, what travels with the player does not. (With the player at rest all
// of it does, and then the camera is at rest too.)
constexpr uintptr_t MODEL_MATRIX_SITE = 0x0082F1FF;  // return address in 0x82F1D0
constexpr float OWN_RADIUS = 9.0f;    // units, along the ground
constexpr float OWN_BELOW = 1.0f;     // units under the feet
constexpr float OWN_ABOVE = 25.0f;    // and above them
inline bool own_matrix = false;
// A shield hangs on a bone of an arm and goes along with it (ikarms places it
// after the body's walk): where that bone is in this update, and whether the
// current matrix is that near to it.
constexpr float SHIELD_RADIUS = 3.0f;  // units
inline bool shield_moves = false;
inline float shield_at[3] = {};
inline bool shield_matrix = false;

// Where models stood near the player, in this update and the last. Kept from
// further out than OWN_RADIUS, so that a model has a history when the player
// comes within reach of it.
constexpr float PLACE_RADIUS = 2.0f * OWN_RADIUS;
constexpr int PLACES = 256;
struct Places {
    int n = 0;
    float at[PLACES][3];
    bool Has(const float p[3], float within) const {
        for (int i = 0; i < n; i++)
            if (fabsf(at[i][0] - p[0]) < within && fabsf(at[i][1] - p[1]) < within &&
                fabsf(at[i][2] - p[2]) < within)
                return true;
        return false;
    }
    void Add(const float p[3], float within) {
        if (n == PLACES || Has(p, within))
            return;
        memcpy(at[n++], p, sizeof(at[0]));
    }
};
inline Places models[2], glows[2];
inline int places_now = 0;
constexpr float MODEL_SAME = 0.002f;  // units
constexpr float GLOW_SAME = 0.05f;    // a place worked back from the screen is less exact

inline void OnWorldTransform(const D3DMATRIX& m, void* ret, bool boxed) {
    own_matrix = shield_matrix = false;
    if (slots < 2 || !gamecam::written_this_frame || boxed ||
        reinterpret_cast<uintptr_t>(ret) != MODEL_MATRIX_SITE)
        return;
    const uintptr_t entity = gamecam::anchor_entity;
    if (entity == 0)
        return;
    const float* const feet = reinterpret_cast<const float*>(entity + gamecam::ENTITY_POS_OFFSET);
    const float dx = m._41 - feet[0], dy = m._42 - feet[1], dz = m._43 - feet[2];
    const float d2 = dx * dx + dz * dz;
    if (d2 > PLACE_RADIUS * PLACE_RADIUS || dy < -OWN_BELOW || dy > OWN_ABOVE)
        return;
    const float at[3] = {m._41, m._42, m._43};
    models[places_now].Add(at, MODEL_SAME);
    own_matrix = d2 < OWN_RADIUS * OWN_RADIUS && !models[places_now ^ 1].Has(at, MODEL_SAME);
    if (own_matrix && shield_moves) {
        const float sx = at[0] - shield_at[0], sy = at[1] - shield_at[1], sz = at[2] - shield_at[2];
        shield_matrix = sx * sx + sy * sy + sz * sz < SHIELD_RADIUS * SHIELD_RADIUS;
    }
}

// What the current draw call goes along with, and so which camera it is seen
// from; set per call by stereo::Duplicate.
// OBJECT is not among the FRAMES with views for the whole scene: its views are
// made anew for each piece of a character on its way (stereo::ObjectView).
enum Frame : int { WORLD = 0, OWN = 1, LEFT_HAND = 2, RIGHT_HAND = 3, SHIELD = 4, FRAMES = 5, OBJECT = FRAMES };
inline int frame = WORLD;
// This update's pictures have a place of their own for this hand.
inline bool hand_moves[2] = {};
inline int HandFrame(int h) {
    return h >= 0 && hand_moves[h] ? LEFT_HAND + h : OWN;
}
// Vertices already on the screen use no matrix, so only the brackets count
// for them. A smoothed character is asked before own_matrix: that rule looks at
// places only, and would take an enemy's loose piece at the feet.
inline void NoteDraw(bool screen_vertices) {
    if (own_scopes > 0) {
        frame = HandFrame(hand);
        return;
    }
    const smoothbodies::Claim claim = smoothbodies::ClaimDraw(screen_vertices);
    if (claim != smoothbodies::Claim::OTHER) {
        frame = claim == smoothbodies::Claim::MOVED ? OBJECT : WORLD;
        return;
    }
    frame = screen_vertices || !own_matrix ? WORLD : shield_matrix ? SHIELD : OWN;
}

// Glows (a technique charging, a muzzle flash) come as finished screen
// sprites that say nothing about their maker; close to a hand they count as
// the player's, with the same exception (the beams of a laser gate).
constexpr float HAND_RADIUS = 5.0f;  // units
inline float hand_at[2][3] = {};
inline bool hand_known[2] = {};

// p: the sprite's centre in the world. Asked for every picture and eye.
inline int GlowFrame(const float p[3]) {
    float nearest = 1e30f;
    int at_hand = -1;
    for (int h = 0; h < 2; h++) {
        const float dx = p[0] - hand_at[h][0], dy = p[1] - hand_at[h][1], dz = p[2] - hand_at[h][2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (hand_known[h] && d2 < nearest) {
            nearest = d2;
            at_hand = h;
        }
    }
    if (nearest > 4.0f * HAND_RADIUS * HAND_RADIUS)
        return WORLD;
    glows[places_now].Add(p, GLOW_SAME);
    return nearest < HAND_RADIUS * HAND_RADIUS && !glows[places_now ^ 1].Has(p, GLOW_SAME)
               ? HandFrame(at_hand) : WORLD;
}

// ---- The camera on its way --------------------------------------------------

// Tracking space to game world, this update's and the last drawn one's.
inline D3DMATRIX now = {}, last = {};
inline bool now_valid = false, last_valid = false;
inline unsigned now_jumps = 0, last_jumps = 0;

// Where each picture stands on the way, 0 = the last update's camera, 1 =
// this one's.
inline float fraction[vrmod::kMaxPictures] = {};

// More than this in one update is a jump (a snap turn, a teleport), not a
// movement: nothing is drawn between.
constexpr float MAX_STEP = 5.0f;        // units; a full run is about 1.5
constexpr float MAX_TURN = 0.3490659f;  // radians (20 degrees)

// World from head for picture k, one for each Frame: seen from the camera on
// its way, for the player's own draws, and for what goes with a hand.
inline D3DMATRIX world_from_head[vrmod::kMaxPictures][FRAMES];
// Moves what is at hand h in this update to where picture k has that hand, in
// the world.
inline D3DMATRIX moved[2][vrmod::kMaxPictures];


inline float WrapAngle(float a) {
    const float pi = 3.14159265f;
    while (a > pi) a -= 2.0f * pi;
    while (a < -pi) a += 2.0f * pi;
    return a;
}

// A turn about the vertical in gamecam's layout.
inline D3DMATRIX Turn(float a) {
    D3DMATRIX m = vrmod::Identity();
    m._11 = m._33 = cosf(a);
    m._13 = sinf(a);
    m._31 = -m._13;
    return m;
}
inline float TurnOf(const D3DMATRIX& m) { return atan2f(m._13, m._11); }

// Fills world_from_head for `n` pictures. False when the camera cannot be
// put on the way: no head pose, a tilted matrix, a jump.
inline bool Blend(int n) {
    if (fabsf(now._12) + fabsf(now._32) + fabsf(last._12) + fabsf(last._32) > 0.01f)
        return false;
    const float turn = WrapAngle(TurnOf(now) - TurnOf(last));
    if (fabsf(turn) > MAX_TURN)
        return false;
    for (int k = 0; k < n; k++) {
        D3DMATRIX head;
        if (!vrmod::Get()->GetPictureHead(k, head))
            return false;
        // The head's own way through the world is blended, not the origin's
        // of tracking space, which a turn swings around the head.
        const D3DMATRIX from = vrmod::Multiply(head, last);
        const D3DMATRIX to = vrmod::Multiply(head, now);
        const float dx = to._41 - from._41, dy = to._42 - from._42, dz = to._43 - from._43;
        if (dx * dx + dy * dy + dz * dz > MAX_STEP * MAX_STEP)
            return false;
        const float f = vrmod::Get()->PictureFraction(k);
        fraction[k] = f;
        D3DMATRIX between = vrmod::Multiply(head, Turn(TurnOf(last) + turn * f));
        between._41 = from._41 + dx * f;
        between._42 = from._42 + dy * f;
        between._43 = from._43 + dz * f;
        world_from_head[k][0] = between;
        world_from_head[k][1] = to;
    }
    return true;
}

// The eye views were built before something here moved (stereo::BeginEye).
inline bool views_stale = false;

// The shield for the update's pictures: to[k] takes what is at its bone now to
// where picture k has that bone, in the world.
inline void PlaceShield(const float at[3], const D3DMATRIX* to) {
    memcpy(shield_at, at, sizeof(shield_at));
    for (int k = 0; k < count; k++)
        world_from_head[k][SHIELD] = vrmod::Multiply(world_from_head[k][OWN], vrmod::RigidInverse(to[k]));
    shield_moves = views_stale = true;
}

// The hands for `n` pictures, after Blend.
inline void PlaceHands(int n) {
    for (int h = 0; h < 2; h++) {
        D3DMATRIX pose;
        hand_moves[h] = vrmod::Get()->GetHandPose(h, pose);
        if (!hand_moves[h])
            continue;
        const D3DMATRIX from_hand = vrmod::RigidInverse(vrmod::Multiply(pose, now));
        for (int k = 0; k < n && hand_moves[h]; k++) {
            D3DMATRIX at;
            if (!vrmod::Get()->GetPictureHand(k, h, at)) {
                hand_moves[h] = false;
                break;
            }
            moved[h][k] = vrmod::Multiply(from_hand, vrmod::Multiply(at, now));
            world_from_head[k][LEFT_HAND + h] =
                vrmod::Multiply(world_from_head[k][OWN], vrmod::RigidInverse(moved[h][k]));
        }
    }
}

// A scene begins and the camera stands: decides how many pictures this
// update gets. allowed: a gameplay scene the takeover's camera shows.
inline void OnSceneStart(bool allowed) {
    picture = 0;
    blended = false;
    own_matrix = shield_matrix = shield_moves = false;
    own_scopes = 0;
    hand = -1;
    hand_moves[0] = hand_moves[1] = false;
    now_valid = gamecam::DrivesView();
    if (now_valid) {
        now = vrmod::Multiply(vrmod::RigidInverse(gamecam::head_at_apply), gamecam::world_from_head);
        now_jumps = gamecam::view_jumps;
    }
    count = 1;
    if (slots < 2)
        return;
    for (int h = 0; h < 2; h++) {
        D3DMATRIX pose, world;
        hand_known[h] = now_valid && vrmod::Get()->GetHandPose(h, pose) &&
                        gamecam::WorldFromTracking(pose, world);
        if (hand_known[h]) {
            hand_at[h][0] = world._41;
            hand_at[h][1] = world._42;
            hand_at[h][2] = world._43;
        }
    }
    const bool can = allowed && vrmod::config.smooth_between && now_valid && last_valid &&
                     now_jumps == last_jumps;
    int planned = vrmod::Get()->PlannedPictures();
    if (planned > slots)
        planned = slots;
    if (can && planned > 0 && Blend(planned)) {
        count = planned;
        blended = true;
        PlaceHands(planned);
        smoothbodies::OnCamera(count, fraction, &gamecam::world_from_head._41);
    }
}


// After Present: this update's camera is the next one's last, and so are its
// characters.
inline void OnFrameEnd() {
    smoothbodies::OnFrameEnd();
    last = now;
    last_valid = now_valid;
    last_jumps = now_jumps;
    now_valid = false;
    blended = false;
    hand_moves[0] = hand_moves[1] = shield_moves = false;
    places_now ^= 1;
    models[places_now].n = glows[places_now].n = 0;
    picture = 0;
    count = slots;
}

}  // namespace smoothcam
