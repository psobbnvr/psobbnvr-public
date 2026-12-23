#pragma once
// Smooth camera: the player's arms in each of an update's pictures.
//
// The game skins the body on the CPU while it walks the bone tree, and draws
// it strip by strip from the posed vertices. For every picture ikarms walks
// the body once more, with the hands where that picture has them; the arms'
// vertices of those walks are kept here and nothing is drawn. The update's own
// walk then draws, each strip of an arm with the vertices of the picture it
// goes into. So the strips are drawn as often as without this, and whatever
// goes by the body's draws (the head trim, the hand shaping) sees one walk.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include <windows.h>
#include <d3d9.h>

#include "psobbvr_vr.hpp"

namespace smootharms {

struct Strip {
    D3DPRIMITIVETYPE type;
    UINT prims, stride;
    size_t at;  // where its vertices are kept; NOT_KEPT = no arm's
};
constexpr size_t NOT_KEPT = ~size_t(0);
struct Walk {
    std::vector<Strip> strips;
    std::vector<uint8_t> vertices;
};
inline Walk walks[vrmod::kMaxPictures];
inline int pictures = 0;      // how many of them hold this update's arms
// The bone the shield hangs on, in the world, as each of those walks had it.
inline D3DMATRIX shield_bone[vrmod::kMaxPictures];

inline int taking = -1;       // the picture whose walk is running, -1 = none
inline bool arm_bone = false; // that walk is at a bone of an arm
inline int next_strip = -1;   // the drawing walk's next strip, -1 = no such walk

inline bool Taking() { return taking >= 0; }

inline void BeginTake(int picture) {
    walks[picture].strips.clear();
    walks[picture].vertices.clear();
    arm_bone = false;
    taking = picture;
}
inline void EndTake() {
    taking = -1;
    arm_bone = false;
}

// A strip of the walk being taken.
inline void Keep(D3DPRIMITIVETYPE type, UINT prims, const void* data, UINT vertices, UINT stride) {
    Walk& w = walks[taking];
    Strip s = {type, prims, stride, NOT_KEPT};
    if (arm_bone && data != nullptr) {
        s.at = w.vertices.size();
        const uint8_t* const from = static_cast<const uint8_t*>(data);
        w.vertices.insert(w.vertices.end(), from, from + size_t(vertices) * stride);
    }
    w.strips.push_back(s);
}

// A strip of the drawing walk: its number when every picture has vertices of
// its own for it, else -1.
inline int Next(D3DPRIMITIVETYPE type, UINT prims, UINT stride) {
    if (next_strip < 0)
        return -1;
    const size_t n = (size_t)next_strip++;
    for (int k = 0; k < pictures; k++) {
        const Walk& w = walks[k];
        if (n >= w.strips.size())
            return -1;
        const Strip& s = w.strips[n];
        if (s.type != type || s.prims != prims || s.stride != stride || s.at == NOT_KEPT)
            return -1;
    }
    return pictures > 0 ? (int)n : -1;
}

inline const void* Vertices(int strip, int picture) {
    const Walk& w = walks[picture < pictures ? picture : 0];
    return w.vertices.data() + w.strips[strip].at;
}


}  // namespace smootharms
