#pragma once
// Shapes the part of the held weapon's photon trail that the character's
// walk draws: it bends in a curve, and its length eases when the pace changes.
//
// The game walks in straight pieces: it plants a destination 8 units ahead
// ([0xA94320]), walks straight at it, and takes the stick's direction again
// only on arrival (less than two steps left; 0x6A1DE8, 0x6A1790). In a curve
// the direction of travel therefore turns in one step every few ticks. The
// trail is the blade's last three samples in world space, shorter than one
// such piece, so all of it turns at that step.
//
// The walk itself is left alone. Each tick, before the game adds the new
// sample, the pairs already in the ribbon move by the part of the
// character's step that a smoothed walk would not have taken. Behind the
// blade they then lie along the smoothed walk, which ends at the blade.
// Every pair moves by the same amount, so the hand's own motion and the
// view's turning keep their exact shape, and so does the height. On a
// straight walk at one pace the amount is zero.
//
// The ribbon's length is the pace times its few ticks, so a change of pace
// showed in it at once. The smoothed walk's pace follows the real one with a
// lag instead, also into a stop: there the ribbon draws in to the blade.
//
// No game or device access here: weapongrip checks the memory and passes
// the ribbon in.

#include <cmath>
#include <cstring>

namespace trailcurve {

constexpr bool enabled = true;

// How long the ribbon takes to follow a change of pace, to shorten and to
// grow (time constants in seconds: about two thirds of the change is done).
constexpr float shorten_s = 0.19f;
constexpr float grow_s = 0.45f;
constexpr float TICK_S = 1.0f / 30.0f;
// More ticks than this without a sample: the ribbon has faded, start afresh.
constexpr int GAP_TICKS = 4;

// How far the character walks on one destination (units): five steps of a
// run, and between 7 and 8 at any slower pace.
constexpr float PIECE = 7.5f;
// Below this step (units a tick; the trail itself stops at about 0.3) the
// character stands. Once the ribbon has drawn in, the next walk starts with
// no memory of the last one.
constexpr float STAND_STEP = 0.2f;
// A step above this (units a tick; a run is 1.5) is not a walk.
constexpr float JUMP_STEP = 5.0f;
constexpr int MAX_STEPS = 40;  // PIECE / STAND_STEP
// The hand's own motion (m a tick, the faster end of the blade) at which
// the bend starts to give way, and from which there is none: 2 and 4 m/s.
constexpr float HAND_STILL = 2.0f / 30.0f;
constexpr float HAND_SWING = 4.0f / 30.0f;
// A trail vertex: x, y, z, colour. A pair is two of them, newest pair first.
constexpr int VERTEX_FLOATS = 4;
constexpr int MAX_VERTICES = 32;

// The walk behind one trail slot. One Follow a tick.
struct Walk {
    struct Step {
        float x, z, length;
    };
    Step steps[MAX_STEPS] = {};  // newest first
    int count = 0;
    float feet[2] = {};
    bool have_feet = false;
    float pace = -1.0f;          // the smoothed walk's step (units a tick; -1 = take the real one)
    float front[2][3] = {};      // the ribbon's newest pair, as last written
    bool have_front = false;
};

// Starts a new walk at the next Follow, which only notes the place.
inline void Forget(Walk& w) {
    w.count = 0;
    w.have_feet = false;
    w.pace = -1.0f;
}

// The step the smoothed walk takes for the newest one: at its own pace, in
// the mean direction of the last straight piece's worth of walking. Measured by
// distance, so it is one piece at every speed, and a mean over one piece
// turns by the same amount every tick. When the walk reverses, it shrinks
// and grows again the other way.
inline void SmoothedStep(const Walk& w, float out[2]) {
    float x = 0.0f, z = 0.0f, length = 0.0f;
    for (int i = 0; i < w.count && length < PIECE; i++) {
        const Walk::Step& s = w.steps[i];
        const float left = PIECE - length;
        const float share = s.length > left ? left / s.length : 1.0f;
        x += s.x * share;
        z += s.z * share;
        length += s.length * share;
    }
    out[0] = x / length * w.pace;
    out[1] = z / length * w.pace;
}

// Takes the character's place this tick and gives the move for the pairs
// already in the ribbon (x, z). hand = how far the hand itself moved the
// blade since the last tick (m), negative when not known. ticks = game ticks
// since the last call, more than 1 after missed samples. Returns whether
// there is anything to move.
inline bool Follow(Walk& w, const float feet[2], float hand, int ticks, float move[2]) {
    move[0] = move[1] = 0.0f;
    const float x = feet[0] - w.feet[0], z = feet[1] - w.feet[1];
    const float length = sqrtf(x * x + z * z);
    const float step = length / ticks;  // units a tick
    const bool known = w.have_feet && ticks <= GAP_TICKS && step <= JUMP_STEP;
    w.feet[0] = feet[0];
    w.feet[1] = feet[1];
    w.have_feet = true;
    if (!known) {
        w.count = 0;
        w.pace = -1.0f;
        return false;
    }
    if (w.pace < 0.0f) {
        w.pace = step;
    } else {
        const float lag = step < w.pace ? shorten_s : grow_s;
        w.pace += (step - w.pace) * (lag > 0.0f ? 1.0f - expf(-TICK_S * ticks / lag) : 1.0f);
    }
    if (step >= STAND_STEP) {
        memmove(w.steps + 1, w.steps, sizeof(Walk::Step) * (MAX_STEPS - 1));
        w.steps[0] = {x, z, length};
        if (w.count < MAX_STEPS)
            w.count++;
    } else if (w.pace < STAND_STEP) {
        w.count = 0;
        w.pace = step;
    }
    if (hand < 0.0f || w.count == 0)
        return false;
    float share = (HAND_SWING - hand) / (HAND_SWING - HAND_STILL);
    share = share < 0.0f ? 0.0f : (share > 1.0f ? 1.0f : share);
    float smooth[2];
    SmoothedStep(w, smooth);
    move[0] = (x - smooth[0] * ticks) * share;
    move[1] = (z - smooth[1] * ticks) * share;
    return move[0] != 0.0f || move[1] != 0.0f;
}

// Whether the ribbon's newest pair is the one this slot put there.
inline bool Ours(const Walk& w, const float* ribbon, int vertices) {
    return w.have_front && vertices >= 2 && vertices <= MAX_VERTICES && vertices % 2 == 0 &&
           memcmp(ribbon, w.front[0], sizeof(w.front[0])) == 0 &&
           memcmp(ribbon + VERTEX_FLOATS, w.front[1], sizeof(w.front[1])) == 0;
}

inline void Move(Walk& w, float* ribbon, int vertices, const float move[2]) {
    for (int i = 0; i < vertices; i++) {
        ribbon[i * VERTEX_FLOATS] += move[0];
        ribbon[i * VERTEX_FLOATS + 2] += move[1];
    }
    memcpy(w.front[0], ribbon, sizeof(w.front[0]));
    memcpy(w.front[1], ribbon + VERTEX_FLOATS, sizeof(w.front[1]));
}

// The add routine (0x5E9CB8) stores its second point first.
inline void Added(Walk& w, const float a[3], const float b[3]) {
    memcpy(w.front[0], b, sizeof(w.front[0]));
    memcpy(w.front[1], a, sizeof(w.front[1]));
    w.have_front = true;
}

}  // namespace trailcurve
