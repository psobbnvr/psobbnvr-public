#pragma once
// The three device states that differ between the eyes - viewport, view and
// projection - and what the device holds of them.
//
// Every scene draw goes into both eyes. With [stereo] alternate_eyes a draw
// starts with the eye the last one ended on (left right, right left, ...),
// and a value the device already holds is not sent again, so the eye changes
// once per draw instead of twice. On the graphics card those changes cost
// more than the drawing itself.
//
// The rule that keeps it correct: whoever writes one of the three without
// going through SetViewport / SetTransform here calls Forget afterwards, and
// so does whatever changes them as a side effect (binding render target 0
// resets the viewport; a state block restores all three; so does a Reset).
// Texture stage 1's matrix also differs between the eyes on a ground mesh
// that takes the shadow map, but the game sets it anew for each mesh, so it
// is sent every time (shadowmap::OnEyeView).

#include <cstring>
#include <windows.h>
#include <d3d9.h>

#include "psobbvr_log.hpp"

namespace eyestate {

// [stereo] alternate_eyes. 0 = left then right for every draw, and every
// value sent every time.
inline bool alternate = true;

inline int last_eye = 0;         // the eye drawn last
inline bool recording = false;   // a state block records: sets do not reach the device

inline bool viewport_known = false, view_known = false, proj_known = false;
inline D3DVIEWPORT9 viewport = {};
inline D3DMATRIX view = {}, proj = {};

inline void ForgetViewport() { viewport_known = false; }
inline void ForgetTransform(D3DTRANSFORMSTATETYPE state) {
    if (state == D3DTS_VIEW)
        view_known = false;
    else if (state == D3DTS_PROJECTION)
        proj_known = false;
}
inline void Forget() { viewport_known = view_known = proj_known = false; }

// A new game update: nothing remembered, left eye first. A mistake cannot
// outlive an update, and the same scene is always drawn in the same order.
inline void BeginUpdate() {
    Forget();
    last_eye = 0;
}

// The eye a draw into both starts with.
inline int FirstEye() { return alternate ? last_eye : 0; }


inline void SetViewport(IDirect3DDevice9* dev, const D3DVIEWPORT9& vp) {
    if (alternate && !recording && viewport_known && memcmp(&viewport, &vp, sizeof(vp)) == 0) {
        return;
    }
    viewport_known = SUCCEEDED(dev->SetViewport(&vp)) && !recording;
    viewport = vp;
}

// D3DTS_VIEW or D3DTS_PROJECTION.
inline void SetTransform(IDirect3DDevice9* dev, D3DTRANSFORMSTATETYPE state, const D3DMATRIX& m) {
    D3DMATRIX& held = state == D3DTS_VIEW ? view : proj;
    bool& known = state == D3DTS_VIEW ? view_known : proj_known;
    if (alternate && !recording && known && memcmp(&held, &m, sizeof(m)) == 0) {
        return;
    }
    known = SUCCEEDED(dev->SetTransform(state, &m)) && !recording;
    held = m;
}

}  // namespace eyestate
