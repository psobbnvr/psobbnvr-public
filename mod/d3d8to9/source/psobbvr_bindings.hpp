#pragma once

// The in-game side of the binding table: loads the [bindings] lines of
// psobbvr.ini and psobbvr-defaults.ini (psobbvr_settings.hpp) over the
// built-in defaults (psobbvr_bindings_core.hpp), reloads when psobbvr.ini
// changes (checked about once a second), and turns each frame's buttons into keys
// for psobbvr_controller.hpp.
//
// The chord is decided at the button's press edge: a grip already down
// makes it a chord for the whole hold; a grip arriving later changes
// nothing. Hold actions keep their keys down until release; one-shot
// actions (Tab, hotkeys) press for kOneShotTicks even if released sooner
// (the game needs a full tick). Right-stick flicks are derived buttons -
// a firm push in one direction presses, near center releases - only with a
// modifier held (StickIsSelector suppresses the turn, and in menus the
// arrow keys, then).

#include <share.h>
#include <windows.h>

#include "psobbvr_bindings_core.hpp"
#include "psobbvr_log.hpp"
#include "psobbvr_wheel_config.hpp"

// d3d8's own export (d3d8to9.cpp) - the same recenter the panel button
// calls.
extern "C" void WINAPI PsobbvrVrRecenter(void);

namespace bindings {

inline bindcore::Table table;
inline bool initialized = false;
inline char ini_path[MAX_PATH] = "";
inline FILETIME ini_write_time = {};
inline int poll_countdown = 0;
constexpr int POLL_EVERY_TICKS = 30;  // 1 s

// Per-button runtime state.
inline bool prev[bindcore::BTN_COUNT] = {};
inline int latched[bindcore::BTN_COUNT] = {-1, -1, -1, -1, -1, -1, -1,
                                            -1, -1, -1, -1, -1, -1, -1};  // table index held since press
inline int shot_ticks[bindcore::BTN_COUNT] = {};  // game ticks left of a one-shot press
inline int shot_binding[bindcore::BTN_COUNT] = {};
inline int flick_dir = -1;                     // latched BTN_RSTICK_* or -1
inline bool flick_live = false;                // the latched push may press a flick button
inline bool ctrl_held = false;                 // a hold binding emitted Ctrl this frame
// Hotkey press hook (psobbvr_controller.hpp): called at a hotkey chord's
// press edge; returning true consumes the press (armed for the swing).
inline bool (*hotkey_press)(int action, unsigned char key) = nullptr;
// Quick-menu latch. The Quick Menu cycles tabs with Right Arrow, and the
// game's UI focus cannot tell it from other menus, so we latch it
// ourselves: the chord that opened it (quick_menu, or quick_chat with the
// bank-2 Ctrl held = Ctrl+End) sets the latch; pressed again it sends a
// bare Right (next tab), and the right stick keeps turning. Cleared when
// focus returns to the field, after a short grace.
inline bool quick_menu_open = false;
inline int quick_menu_grace = 0;               // game ticks left before the field flag may clear the latch
inline int quick_cycle_ticks = 0;              // game ticks left of a next-tab Right press
constexpr int kQuickMenuGraceTicks = 15;       // 0.5 s
constexpr int kQuickCycleTicks = 1;            // read down once, from the tick after the chord
constexpr float STICK_FIRM = 0.6f;             // flick press threshold
constexpr float STICK_CENTER = 0.35f;          // flick release threshold

inline void Reset() {
    for (int i = 0; i < bindcore::BTN_COUNT; i++) {
        prev[i] = false;
        latched[i] = -1;
        shot_ticks[i] = 0;
        shot_binding[i] = -1;
    }
    flick_dir = -1;
    flick_live = false;
    ctrl_held = false;
}

inline void LogLine(void*, const char* line) { diag::Log("bindings: %s", line); }

inline bool ReadWriteTime(FILETIME& ft) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(ini_path, GetFileExInfoStandard, &fad))
        return false;
    ft = fad.ftLastWriteTime;
    return true;
}

// Dump the active table to the log.
inline void Dump() {
    diag::Log("bindings: %d chords active (%s; %d ini lines accepted, %d rejected)",
              table.count,
              table.section_present ? "[bindings] section + built-in defaults"
                                    : "no [bindings] section - built-in defaults",
              table.accepted_lines, table.rejected_lines);
    for (int a = 0; a < bindcore::kActionCount; a++) {
        char chords[256];
        bindcore::ActionChordsText(table, a, chords, sizeof(chords));
        diag::Log("bindings:   %-11s = %-40s %s", bindcore::kActions[a].name, chords,
                  bindcore::kActions[a].label);
    }
}

// (Re)load the section. A present but unreadable psobbvr.ini (mid-rewrite,
// locked) keeps the previous table; missing files or sections mean the
// built-in defaults.
inline void Load(const char* why) {
    if (ini_path[0] == '\0') {
        if (!GetCurrentDirectoryA(MAX_PATH, ini_path))
            ini_path[0] = '\0';
        else
            strcat_s(ini_path, "\\psobbvr.ini");
    }
    FILETIME ft = {};
    const bool exists = ReadWriteTime(ft);
    if (exists)
        ini_write_time = ft;
    if (exists) {
        FILE* f = _fsopen(ini_path, "r", _SH_DENYNO);
        if (f == nullptr) {
            if (initialized) {
                diag::Log("bindings: %s - ini unreadable right now, keeping "
                          "the previous table", why);
                return;
            }
        } else {
            fclose(f);
        }
    }
    // "k=v\0k=v\0\0", psobbvr.ini's lines first (0 = no lines in either file).
    static char buf[16384];
    const DWORD n = settings::GetSection("bindings", buf, sizeof(buf), ini_path);
    const char* lines[128];
    int nlines = 0;
    for (const char* p = buf; n > 0 && *p != '\0' && nlines < 128;
         p += strlen(p) + 1)
        lines[nlines++] = p;
    diag::Log("bindings: loading (%s) from %s: %d section lines", why, ini_path,
              nlines);
    bindcore::Table t;
    bindcore::Build(lines, nlines, t, LogLine, nullptr);
    table = t;
    Reset();
    initialized = true;
    Dump();
    // The spell wheel's [wheel] section loads and reloads with this one.
    wheelconfig::Load(ini_path, why);
}

// Once per game tick, with or without controller input: lazy first
// load, then the write-time poll.
inline void Poll() {
    if (!initialized) {
        Load("startup");
        return;
    }
    if (++poll_countdown < POLL_EVERY_TICKS)
        return;
    poll_countdown = 0;
    FILETIME ft = {};
    if (!ReadWriteTime(ft))
        return;
    if (CompareFileTime(&ft, &ini_write_time) != 0) {
        ini_write_time = ft;
        Load("ini changed");
    }
}

// Derive the flick buttons from the right stick (raw axes). A firm push
// latches a direction until the stick re-centers; it presses a flick
// button only if the stick was live when it latched - always in the field,
// and in a menu while a flick chord's grip is held (the Customize menu
// assigns a hotkey slot by its number key). Otherwise the stick is menu
// navigation, and a push already under way when the grip goes down is not
// a flick, as in the field (grip first, then flick).
inline void StickFlick(float x, float y, bool live, bool now[bindcore::BTN_COUNT]) {
    const float ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
    const float mag = ax > ay ? ax : ay;
    if (flick_dir < 0) {
        if (mag >= STICK_FIRM) {
            flick_dir = ay >= ax ? (y > 0 ? bindcore::BTN_RSTICK_UP : bindcore::BTN_RSTICK_DOWN)
                                 : (x > 0 ? bindcore::BTN_RSTICK_RIGHT : bindcore::BTN_RSTICK_LEFT);
            flick_live = live;
        }
    } else if (mag < STICK_CENTER) {
        flick_dir = -1;
    }
    for (int b = bindcore::BTN_RSTICK_UP; b <= bindcore::BTN_RSTICK_RIGHT; b++)
        now[b] = flick_live && flick_dir == b;
}

// Does a live push hold the stick? It does until the stick re-centers,
// even if the grip lets go first, so the push never turns into a menu
// arrow press.
inline bool FlickOwnsStick() { return flick_dir >= 0 && flick_live; }

// Is a chord bound to this action held (its button down since the press
// that picked it)? Hotkey arming lives only while this is true.
inline bool ActionHeld(int action) {
    for (int b = 0; b < bindcore::BTN_COUNT; b++)
        if (prev[b] && latched[b] >= 0 && latched[b] < table.count &&
            table.b[latched[b]].action == action)
            return true;
    return false;
}

inline bool StickIsSelector(unsigned held_mods) {
    return bindcore::StickIsSelector(table, held_mods);
}

// Is this table entry the chord that opens the Quick Menu? quick_menu, or
// quick_chat (End) while the bank-2 hold emits Ctrl (Ctrl+End).
inline bool IsQuickMenuChord(int idx) {
    static const int act_quick_menu = bindcore::FindAction("quick_menu");
    static const int act_quick_chat = bindcore::FindAction("quick_chat");
    if (idx < 0 || idx >= table.count)
        return false;
    const int a = table.b[idx].action;
    return a == act_quick_menu ||
           (a == act_quick_chat && ActionHeld(bindcore::kBank2Action));
}

// One frame: press edges pick chords, holds/one-shots emit keys. `add`
// receives each synthesized scancode.
template <typename AddFn>
inline void Evaluate(const bool now[bindcore::BTN_COUNT], unsigned held_mods,
                     bool menu_mode, AddFn add) {
    using namespace bindcore;
    ctrl_held = false;
    // Quick-menu latch: after the grace window (the menu takes a tick or
    // two to take focus), the first field frame ends it.
    if (quick_menu_open) {
        if (quick_menu_grace > 0)
            quick_menu_grace--;
        else if (!menu_mode) {
            quick_menu_open = false;
            diag::Log("bindings: quick menu closed (focus back to field)");
        }
    }
    const bool cycling = quick_cycle_ticks > 0;
    if (cycling) {
        quick_cycle_ticks--;
        add(K_RIGHT);
    }
    for (int b = 0; b < BTN_COUNT; b++) {
        if (now[b] && !prev[b]) {
            int idx = Match(table, b, held_mods, menu_mode);
            if (menu_mode && quick_menu_open) {
                // The opening chord again = next tab. Matched in field
                // scope, where the chord lives.
                const int fidx = Match(table, b, held_mods, false);
                if (IsQuickMenuChord(fidx)) {
                    idx = -1;
                    quick_cycle_ticks = kQuickCycleTicks;
                    diag::Log("bindings: quick menu next tab (Right)");
                }
            } else if (!menu_mode && IsQuickMenuChord(idx)) {
                quick_menu_open = true;
                quick_menu_grace = kQuickMenuGraceTicks;
                diag::Log("bindings: quick menu opened - chord again = next tab, "
                          "stick keeps turning");
            }
            latched[b] = idx;
            if (idx >= 0) {
                const Binding& bd = table.b[idx];
                const ActionDef& ad = kActions[bd.action];
                if (ad.mode == MODE_ONESHOT) {
                    if (IsHotkey(bd.action) && hotkey_press != nullptr &&
                        hotkey_press(bd.action, ad.keys[0])) {
                        // armed by the controller - no key press now
                    } else {
                        shot_ticks[b] = kOneShotTicks;
                        shot_binding[b] = idx;
                    }
                }
                if (ad.mode != MODE_HOLD) {
                    char chord[kMaxChordText];
                    ChordText(bd, chord, sizeof(chord));
                    diag::Log("bindings: %s (%s)%s", ad.name, chord,
                              menu_mode ? " [menu]" : "");
                }
                if (ad.mode == MODE_RECENTER)
                    PsobbvrVrRecenter();
            }
        }
        if (!now[b])
            latched[b] = -1;
        if (latched[b] >= 0 && kActions[table.b[latched[b]].action].mode == MODE_HOLD) {
            const ActionDef& ad = kActions[table.b[latched[b]].action];
            for (int k = 0; k < ad.nkeys; k++) {
                if (ad.keys[k] == K_LCTRL && cycling)
                    continue;  // a bare Right for the quick menu's next tab
                add(ad.keys[k]);
                if (ad.keys[k] == K_LCTRL)
                    ctrl_held = true;
            }
        }
        if (shot_ticks[b] > 0 && shot_binding[b] >= 0 &&
            shot_binding[b] < table.count) {
            shot_ticks[b]--;
            const ActionDef& ad = kActions[table.b[shot_binding[b]].action];
            for (int k = 0; k < ad.nkeys; k++)
                add(ad.keys[k]);
        }
        prev[b] = now[b];
    }
}

}  // namespace bindings
