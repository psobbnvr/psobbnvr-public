// PSOBB VR Options: replaces the stock option.exe, which cannot save on
// modern systems (its resolution list is empty).
//
//   1. Game options - the GRAPHICCTRL / SOUNDCTRL blobs and save-account
//      flag, written to HKCU\Software\psobbvr\PSOBB (the SonicTeam key
//      with [registry] redirect=0). Read by the game at launch, in VR only.
//   2. VR settings - selected psobbvr.ini keys, read by the mod at
//      launch.
//   3. Controller bindings - psobbvr.ini [bindings], checked with the
//      mod's own parser (psobbvr_bindings_core.hpp). A running game
//      reloads them within a second of Save.
//   4. Spell wheel - psobbvr.ini [wheel]: each class's pages
//      (psobbvr_wheel_core.hpp) and the wheel's main switches. A running
//      game reloads them within a second of Save.
//
// Shows each setting as the mod reads it: psobbvr.ini over
// psobbvr-defaults.ini (psobbvr_settings.hpp). Save writes psobbvr.ini
// only, and only what differs from the defaults, so a later release's
// new defaults still reach every setting left alone. Uses the files next
// to its exe unless a psobbvr.ini path is given on the command line.
// Plain Win32, static CRT.

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <commdlg.h>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "psobbvr_bindings_core.hpp"
#include "psobbvr_settings.hpp"
#include "psobbvr_wheel_core.hpp"
#include "common/registry_seed.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' \
name='Microsoft.Windows.Common-Controls' version='6.0.0.0' \
processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using namespace bindcore;

namespace {

// ---------------------------------------------------------------- common

char g_ini_path[MAX_PATH] = "";
char g_defaults_path[MAX_PATH] = "";
char g_tidy_note[256] = "";   // the startup tidy's result, shown once in the log
HWND g_main = nullptr;
HWND g_tab = nullptr;
HWND g_log = nullptr;
HWND g_status = nullptr;
HFONT g_font = nullptr;
HFONT g_font_bold = nullptr;
HFONT g_font_mono = nullptr;

// In tab order.
enum Page { PAGE_GAME = 0, PAGE_VR = 1, PAGE_BINDINGS = 2, PAGE_WHEEL = 3, PAGE_COUNT = 4 };
HWND g_page[PAGE_COUNT] = {};
int g_page_index = PAGE_GAME;
// Page scrolling, in screen pixels: each page's content height, the
// visible height all pages share, and each page's scroll position.
int g_page_content[PAGE_COUNT] = {};
int g_page_view = 0;
int g_page_scroll[PAGE_COUNT] = {};

// Layout constants and coordinates are in 96-DPI units; the Make*
// helpers and BuildUi scale them to the screen's DPI.
int g_dpi = 96;
int S(int v) { return MulDiv(v, g_dpi, 96); }

// Control ids. Bindings combos 1000.., common buttons 2000.., game page
// 3000.., VR page 4000.. (one id per knob; the resolution pair shares one),
// spell wheel page 5000.. (segments 5100.., switches 5200..).
enum {
    ID_FIRST_COMBO = 1000,
    ID_CHECK = 2001, ID_SAVE = 2002, ID_DEFAULTS = 2003, ID_RELOAD = 2004, ID_OPENINI = 2005,
    ID_EXPORT = 2007, ID_IMPORT = 2008,
    ID_G_PRESET = 3000, ID_G_SHADOW, ID_G_ENEMY, ID_G_MAP, ID_G_CLIP, ID_G_FOG, ID_G_ADVANCED,
    ID_G_LOWRES, ID_G_FRAMESKIP, ID_G_AUTOFS, ID_G_BGM, ID_G_SE, ID_G_SAVEACCOUNT,
    ID_VR_FIRST = 4000,
    ID_W_CHAR = 5000, ID_W_FILL, ID_W_PREV, ID_W_NEXT, ID_W_ADD, ID_W_REMOVE, ID_W_CLEAR,
    ID_W_SEG_FIRST = 5100,
    ID_W_KNOB_FIRST = 5200
};

constexpr int MARGIN = 12;
constexpr int PAGE_W = 860;      // page client width
constexpr int LOG_H = 110;
constexpr int TAB_H = 26;

void AppendLog(const char* text) {
    const int len = GetWindowTextLengthA(g_log);
    SendMessageA(g_log, EM_SETSEL, len, len);
    SendMessageA(g_log, EM_REPLACESEL, FALSE, (LPARAM)text);
    SendMessageA(g_log, EM_REPLACESEL, FALSE, (LPARAM)"\r\n");
}
void ClearLog() { SetWindowTextA(g_log, ""); }
void LogCb(void*, const char* line) { AppendLog(line); }
void SetStatus(const char* s) { SetWindowTextA(g_status, s); }

HWND MakeLabel(HWND parent, const char* text, int x, int y, int w, int h, HFONT font,
               DWORD align = SS_LEFT) {
    HWND h_ = CreateWindowExA(0, "STATIC", text, WS_CHILD | WS_VISIBLE | align, S(x), S(y), S(w),
                              S(h), parent, nullptr, nullptr, nullptr);
    SendMessageA(h_, WM_SETFONT, (WPARAM)font, TRUE);
    return h_;
}

HWND MakeButton(HWND parent, const char* text, int id, int x, int y, int w, int h) {
    HWND b = CreateWindowExA(0, "BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                             S(x), S(y), S(w), S(h), parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    SendMessageA(b, WM_SETFONT, (WPARAM)g_font, TRUE);
    return b;
}

HWND MakeCheck(HWND parent, const char* text, int id, int x, int y, int w) {
    HWND b = CreateWindowExA(0, "BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                             S(x), S(y), S(w), S(20), parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    SendMessageA(b, WM_SETFONT, (WPARAM)g_font, TRUE);
    return b;
}

HWND MakeDropList(HWND parent, int id, int x, int y, int w, const char* const* items, int n) {
    HWND c = CreateWindowExA(0, "COMBOBOX", "", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                             CBS_DROPDOWNLIST, S(x), S(y), S(w), S(400), parent,
                             (HMENU)(INT_PTR)id, nullptr, nullptr);
    SendMessageA(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    for (int i = 0; i < n; i++) SendMessageA(c, CB_ADDSTRING, 0, (LPARAM)items[i]);
    return c;
}

HWND MakeEdit(HWND parent, int id, int x, int y, int w) {
    HWND e = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "", WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                             ES_AUTOHSCROLL, S(x), S(y), S(w), S(22), parent, (HMENU)(INT_PTR)id,
                             nullptr, nullptr);
    SendMessageA(e, WM_SETFONT, (WPARAM)g_font, TRUE);
    return e;
}

HWND MakeGroup(HWND parent, const char* text, int x, int y, int w, int h) {
    HWND g = CreateWindowExA(0, "BUTTON", text, WS_CHILD | WS_VISIBLE | BS_GROUPBOX, S(x), S(y),
                             S(w), S(h), parent, nullptr, nullptr, nullptr);
    SendMessageA(g, WM_SETFONT, (WPARAM)g_font_bold, TRUE);
    return g;
}

bool Checked(HWND h) { return SendMessageA(h, BM_GETCHECK, 0, 0) == BST_CHECKED; }
void SetChecked(HWND h, bool v) { SendMessageA(h, BM_SETCHECK, v ? BST_CHECKED : BST_UNCHECKED, 0); }
int Sel(HWND h) { return (int)SendMessageA(h, CB_GETCURSEL, 0, 0); }
void SetSel(HWND h, int i) { SendMessageA(h, CB_SETCURSEL, i, 0); }

// ---------------------------------------------------- controller bindings

HWND g_combo[kActionCount] = {};
// Notes above certain combos - actions that are deliberately unbound by
// default and would only duplicate something if set. A tracking tooltip
// per noted combo: shown while that combo has the focus (a click on its
// text box or its arrow), hidden when the focus leaves.
struct ComboNote { const char* action; const char* text; };
const char* const kNavNote =
    "Not bound by default on purpose: in menus the sticks already move the cursor, "
    "so a button here would only duplicate them and take that button away from "
    "everything else. Set it only if you want a dedicated button for this arrow.";
const ComboNote kComboNotes[] = {
    {"quick_menu",
     "Setting this will cause there to be two Quick Menu bindings: the one you set here, "
     "and bank2 + quick_chat (right grip + A by default), which the game itself turns "
     "into the Quick Menu. Leave it at none unless you want both."},
    {"nav_left", kNavNote},
    {"nav_right", kNavNote},
    {"nav_up", kNavNote},
    {"nav_down", kNavNote},
};
constexpr int kComboNoteCount = (int)(sizeof(kComboNotes) / sizeof(kComboNotes[0]));
struct NoteState { HWND combo = nullptr; HWND tip = nullptr; const char* text = nullptr; };
NoteState g_notes[kComboNoteCount];
int g_note_up = -1;  // index of the note currently shown, -1 = none

int NoteIndexOf(HWND combo) {
    for (int i = 0; i < kComboNoteCount; i++)
        if (g_notes[i].combo && g_notes[i].combo == combo)
            return i;
    return -1;
}

TOOLINFOA NoteTool(int i, HWND page) {
    TOOLINFOA ti = {};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND | TTF_TRACK | TTF_ABSOLUTE;
    ti.hwnd = page;
    ti.uId = (UINT_PTR)g_notes[i].combo;
    ti.lpszText = (LPSTR)g_notes[i].text;
    return ti;
}

void ShowNote(int i, bool show) {
    if (i < 0 || i >= kComboNoteCount || !g_notes[i].tip || !g_notes[i].combo)
        return;
    if (show && g_note_up >= 0 && g_note_up != i)
        ShowNote(g_note_up, false);
    TOOLINFOA ti = NoteTool(i, GetParent(g_notes[i].combo));
    SendMessageA(g_notes[i].tip, TTM_TRACKACTIVATE, show ? TRUE : FALSE, (LPARAM)&ti);
    if (show)
        g_note_up = i;
    else if (g_note_up == i)
        g_note_up = -1;
    if (show) {
        // Measure the shown tip (its size is only real once it is up),
        // then park it just above the combo.
        RECT combo, tip;
        GetWindowRect(g_notes[i].combo, &combo);
        GetWindowRect(g_notes[i].tip, &tip);
        SendMessageA(g_notes[i].tip, TTM_TRACKPOSITION, 0,
                     MAKELPARAM(combo.left, combo.top - (tip.bottom - tip.top) - 4));
    }
}
constexpr int B_ROW_H = 26, B_LABEL_W = 96, B_COMBO_W = 300, B_DESC_W = 430;

void FillChoices(HWND combo) {
    SendMessageA(combo, CB_ADDSTRING, 0, (LPARAM)"none");
    const char* mods[] = {"", "left_grip+", "right_grip+", "left_grip+right_grip+"};
    for (int m = 0; m < 4; m++) {
        for (int i = 0; i < kInputCount; i++) {
            const InputToken& in = kInputs[i];
            if (IsGrip(in.button) && m != 0) continue;
            if (IsStickFlick(in.button) && m == 0) continue;
            char text[96];
            snprintf(text, sizeof(text), "%s%s", mods[m], in.name);
            SendMessageA(combo, CB_ADDSTRING, 0, (LPARAM)text);
        }
    }
}

// The [bindings] lines as the mod reads them (psobbvr.ini's, then the
// defaults file's for actions psobbvr.ini leaves out).
int ReadBindingsSection(char* buf, DWORD cap, const char** lines, int max_lines) {
    const DWORD n = settings::GetSection("bindings", buf, cap, g_ini_path);
    int nlines = 0;
    for (const char* p = buf; n > 0 && *p != '\0' && nlines < max_lines; p += strlen(p) + 1)
        lines[nlines++] = p;
    return nlines;
}

// The layout with nothing in psobbvr.ini: the defaults file's [bindings]
// lines over the built-in defaults.
void BuildDefaultTable(Table& t) {
    static char buf[16384];
    buf[0] = buf[1] = '\0';
    const DWORD n = GetPrivateProfileSectionA("bindings", buf, sizeof(buf), g_defaults_path);
    const char* lines[128];
    int nlines = 0;
    for (const char* p = buf; n > 0 && *p != '\0' && nlines < 128; p += strlen(p) + 1)
        lines[nlines++] = p;
    Build(lines, nlines, t, nullptr, nullptr);
}

void ShowTable(const Table& t) {
    for (int a = 0; a < kActionCount; a++) {
        char chords[256];
        ActionChordsText(t, a, chords, sizeof(chords));
        SetWindowTextA(g_combo[a], chords);
    }
}

void CollectLines(char (*storage)[320], const char** lines, int& nlines) {
    nlines = 0;
    for (int a = 0; a < kActionCount; a++) {
        char value[256];
        GetWindowTextA(g_combo[a], value, sizeof(value));
        snprintf(storage[a], sizeof(storage[a]), "%s=%s", kActions[a].name, value);
        lines[nlines++] = storage[a];
    }
}

void BindingsLoad(bool announce) {
    ClearLog();
    static char buf[16384];
    const char* lines[128];
    const int nlines = ReadBindingsSection(buf, sizeof(buf), lines, 128);
    Table t;
    Build(lines, nlines, t, LogCb, nullptr);
    ShowTable(t);
    char status[512];
    snprintf(status, sizeof(status), "%s  -  %d [bindings] lines: %d accepted, %d rejected",
             g_ini_path, nlines, t.accepted_lines, t.rejected_lines);
    SetStatus(status);
    if (announce)
        AppendLog(nlines == 0 ? "No [bindings] section in the ini: showing the built-in defaults."
                              : "Loaded the ini's [bindings] section (effective table shown).");
}

bool BindingsCheck(Table& t) {
    ClearLog();
    char storage[kActionCount][320];
    const char* lines[kActionCount];
    int nlines = 0;
    CollectLines(storage, lines, nlines);
    Build(lines, nlines, t, LogCb, nullptr);
    int bound = 0;
    for (int a = 0; a < kActionCount; a++)
        for (int i = 0; i < t.count; i++)
            if (t.b[i].action == a) { bound++; break; }
    char line[160];
    snprintf(line, sizeof(line), "Check: %d of %d actions bound, %d line(s) rejected.", bound,
             kActionCount, t.rejected_lines);
    AppendLog(line);
    return t.rejected_lines == 0;
}

void BindingsSave() {
    Table t;
    BindingsCheck(t);
    // Write the EFFECTIVE table, one line per action; lines equal to the
    // default are removed so psobbvr.ini holds only the player's changes.
    if (!settings::EnsureUserFile(g_ini_path)) {
        char msg[400];
        snprintf(msg, sizeof(msg), "Could not create %s (error %lu). Is the folder read-only?",
                 g_ini_path, GetLastError());
        MessageBoxA(g_main, msg, "PSOBB VR Options", MB_ICONERROR);
        return;
    }
    Table d;
    BuildDefaultTable(d);
    int written = 0, removed = 0;
    for (int a = 0; a < kActionCount; a++) {
        char chords[256];
        ActionChordsText(t, a, chords, sizeof(chords));
        char def[256];
        ActionChordsText(d, a, def, sizeof(def));
        if (_stricmp(chords, def) == 0) {
            if (WritePrivateProfileStringA("bindings", kActions[a].name, nullptr, g_ini_path))
                removed++;
        } else if (WritePrivateProfileStringA("bindings", kActions[a].name, chords, g_ini_path)) {
            written++;
        } else {
            char msg[400];
            snprintf(msg, sizeof(msg), "Could not write %s (error %lu). Is the file read-only?",
                     g_ini_path, GetLastError());
            MessageBoxA(g_main, msg, "PSOBB VR Options", MB_ICONERROR);
            return;
        }
    }
    char rest[4] = "";
    if (GetPrivateProfileSectionA("bindings", rest, sizeof(rest), g_ini_path) == 0)
        WritePrivateProfileStringA("bindings", nullptr, nullptr, g_ini_path);
    ShowTable(t);
    char line[200];
    snprintf(line, sizeof(line), "Saved: %d custom line(s) written (%d action(s) at their default "
             "are left out). A running game picks this up within about a second.", written, removed);
    AppendLog(line);
    SetStatus(line);
}

void BindingsDefaults() {
    Table t;
    BuildDefaultTable(t);
    ShowTable(t);
    ClearLog();
    AppendLog("Defaults restored in the editor (the shipped layout) - not saved yet.");
}

// Export / import: carries a layout to another install or keeps a copy.
// Export writes every action (defaults included) under a [bindings]
// header; import runs it through the ini parser into the editor and
// leaves the write to Save.
void IniFolder(char* out, size_t cap) {
    snprintf(out, cap, "%s", g_ini_path);
    char* slash = strrchr(out, '\\');
    if (slash != nullptr) *slash = '\0'; else out[0] = '\0';
}

bool PickBindingsFile(bool save, char* path, size_t cap) {
    char folder[MAX_PATH];
    IniFolder(folder, sizeof(folder));
    snprintf(path, cap, "%s", save ? "psobbvr-bindings.txt" : "");
    OPENFILENAMEA ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = "Bindings files (*.txt)\0*.txt\0All files (*.*)\0*.*\0";
    ofn.lpstrFile = path;
    ofn.nMaxFile = (DWORD)cap;
    ofn.lpstrInitialDir = folder[0] ? folder : nullptr;
    ofn.lpstrDefExt = "txt";
    ofn.lpstrTitle = save ? "Export controller bindings" : "Import controller bindings";
    ofn.Flags = OFN_EXPLORER | OFN_HIDEREADONLY | OFN_NOCHANGEDIR |
                (save ? OFN_OVERWRITEPROMPT : (OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST));
    return save ? GetSaveFileNameA(&ofn) != FALSE : GetOpenFileNameA(&ofn) != FALSE;
}

void BindingsExport() {
    char path[MAX_PATH];
    if (!PickBindingsFile(true, path, sizeof(path)))
        return;
    char storage[kActionCount][320];
    const char* lines[kActionCount];
    int nlines = 0;
    CollectLines(storage, lines, nlines);
    FILE* f = nullptr;
    if (fopen_s(&f, path, "wb") != 0 || f == nullptr) {
        char msg[400];
        snprintf(msg, sizeof(msg), "Could not write %s.", path);
        MessageBoxA(g_main, msg, "PSOBB VR Options", MB_ICONERROR);
        return;
    }
    fputs("; PSOBB VR controller bindings - exported by psobbvr_options.exe\r\n"
          "; Every action is listed, so importing restores this layout exactly.\r\n"
          "; To restore after an update: Options program > Controller bindings >\r\n"
          "; Import bindings..., pick this file, then Save.\r\n"
          "[bindings]\r\n", f);
    for (int i = 0; i < nlines; i++) {
        fputs(lines[i], f);
        fputs("\r\n", f);
    }
    fclose(f);
    char line[MAX_PATH + 80];
    snprintf(line, sizeof(line), "Exported %d binding line(s) to %s", nlines, path);
    AppendLog(line);
    SetStatus(line);
}

void BindingsImport() {
    char path[MAX_PATH];
    if (!PickBindingsFile(false, path, sizeof(path)))
        return;
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || f == nullptr) {
        char msg[400];
        snprintf(msg, sizeof(msg), "Could not read %s.", path);
        MessageBoxA(g_main, msg, "PSOBB VR Options", MB_ICONERROR);
        return;
    }
    static char buf[65536];
    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    // Lines: skip blanks, comments and section headers; keep name=value.
    const char* lines[256];
    int nlines = 0;
    for (char* p = buf; *p != '\0' && nlines < 256;) {
        char* e = strpbrk(p, "\r\n");
        if (e != nullptr) *e = '\0';
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '\0' && *p != ';' && *p != '#' && *p != '[' && strchr(p, '=') != nullptr)
            lines[nlines++] = p;
        if (e == nullptr) break;
        p = e + 1;
    }
    ClearLog();
    Table t;
    Build(lines, nlines, t, LogCb, nullptr);
    ShowTable(t);
    char line[MAX_PATH + 120];
    snprintf(line, sizeof(line), "Imported %s: %d line(s), %d accepted, %d rejected - shown in the "
             "editor, not saved yet. Press Save to write the ini.", path, nlines,
             t.accepted_lines, t.rejected_lines);
    AppendLog(line);
    SetStatus(line);
}

int BuildBindingsPage(HWND page) {
    int y = MARGIN;
    MakeLabel(page, "Which button (or grip + button chord) performs which in-game action. "
                    "Type a chord or pick one; several chords per action are allowed, comma-separated. "
                    "Check shows what the mod will accept; Save writes psobbvr.ini and the running game reloads it.",
              MARGIN, y, PAGE_W - 2 * MARGIN, 44, g_font);
    y += 50;
    MakeLabel(page, "Action", MARGIN, y, B_LABEL_W, 18, g_font_bold);
    MakeLabel(page, "Chord(s)", MARGIN + B_LABEL_W, y, B_COMBO_W, 18, g_font_bold);
    MakeLabel(page, "What it does", MARGIN + B_LABEL_W + B_COMBO_W + 8, y, B_DESC_W, 18, g_font_bold);
    y += 22;
    for (int a = 0; a < kActionCount; a++) {
        MakeLabel(page, kActions[a].name, MARGIN, y + 4, B_LABEL_W, 18, g_font);
        HWND c = CreateWindowExA(0, "COMBOBOX", "", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                                 CBS_DROPDOWN | CBS_AUTOHSCROLL, S(MARGIN + B_LABEL_W), S(y), S(B_COMBO_W), S(400),
                                 page, (HMENU)(INT_PTR)(ID_FIRST_COMBO + a), nullptr, nullptr);
        SendMessageA(c, WM_SETFONT, (WPARAM)g_font, TRUE);
        FillChoices(c);
        g_combo[a] = c;
        for (int n = 0; n < kComboNoteCount; n++) {
            if (strcmp(kActions[a].name, kComboNotes[n].action) != 0)
                continue;
            g_notes[n].combo = c;
            g_notes[n].text = kComboNotes[n].text;
            g_notes[n].tip = CreateWindowExA(WS_EX_TOPMOST, TOOLTIPS_CLASSA, nullptr,
                                             WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                                             CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                             CW_USEDEFAULT, page, nullptr, nullptr, nullptr);
            SendMessageA(g_notes[n].tip, TTM_SETMAXTIPWIDTH, 0, S(360));
            TOOLINFOA ti = NoteTool(n, page);
            SendMessageA(g_notes[n].tip, TTM_ADDTOOLA, 0, (LPARAM)&ti);
        }
        char desc[200];
        snprintf(desc, sizeof(desc), "%s   (default: %s)", kActions[a].label,
                 kActions[a].default_chords[0] ? kActions[a].default_chords : "none");
        MakeLabel(page, desc, MARGIN + B_LABEL_W + B_COMBO_W + 8, y + 4, B_DESC_W, 18, g_font);
        y += B_ROW_H;
    }
    y += 6;
    MakeButton(page, "Export bindings...", ID_EXPORT, MARGIN, y, 150, 26);
    MakeButton(page, "Import bindings...", ID_IMPORT, MARGIN + 158, y, 150, 26);
    MakeLabel(page, "Before updating: Export. After updating: Import, then Save.",
              MARGIN + 316, y + 5, PAGE_W - MARGIN - 316 - MARGIN, 18, g_font);
    y += 30;
    return y + MARGIN;
}

// ----------------------------------------------------------- game options

// GRAPHICCTRL = 9 dwords, SOUNDCTRL = 3 dwords.
enum { G_TIER = 0, G_ADVANCED = 1, G_SHADOW = 2, G_ENEMY = 3, G_MAP = 4, G_CLIP = 5, G_FOG = 6,
       G_LOWRES = 7, G_FRAMESKIP = 8 };
// The three presets of option.exe, except for the fog: vertex fog here,
// pixel fog (1) there. They set dwords 0..7 and leave frame skip (dword 8).
constexpr DWORD kGraphicsHighEnd[9] = {0, 1, 2, 1, 2, 2, 0, 0, 0};
constexpr DWORD kGraphicsNormal[9] = {1, 0, 0, 0, 1, 1, 0, 0, 0};
constexpr DWORD kGraphicsLowEnd[9] = {2, 0, 0, 0, 0, 0, 0, 0, 0};
// The mod's fresh-key default, as in common/registry_seed.h: custom tier,
// advanced off, shadow Low, enemy High, map Medium, clip Far (2, the stock
// maximum), vertex fog, low-res off, frame skip 0.
constexpr DWORD kGraphicsVrDefault[9] = {3, 0, 0, 1, 1, 2, 0, 0, 0};
constexpr DWORD kSoundStock[3] = {1, 1, 1};
enum { PRESET_HIGH = 0, PRESET_NORMAL = 1, PRESET_LOW = 2, PRESET_CUSTOM = 3 };
constexpr const char* kLowMediumHigh[] = {"Low", "Medium", "High"};

struct GameOpts {
    DWORD g[9];
    DWORD s[3];
    DWORD account_check;
    bool found_key;
};
GameOpts g_game_loaded = {};

HWND g_g_preset, g_g_shadow, g_g_enemy, g_g_map, g_g_clip, g_g_fog, g_g_advanced, g_g_lowres,
     g_g_frameskip, g_g_autofs, g_g_bgm, g_g_se, g_g_saveaccount;

const char* GameKeyPath() {
    // Follow the ini: redirect=1 (default) means the mod's own key.
    return settings::GetInt("registry", "redirect", 1, g_ini_path) != 0
               ? "Software\\psobbvr\\PSOBB" : "Software\\SonicTeam\\PSOBB";
}

void GameDefaults(GameOpts& o) {
    memcpy(o.g, kGraphicsVrDefault, sizeof(o.g));
    memcpy(o.s, kSoundStock, sizeof(o.s));
    o.account_check = 0;
}

bool GameRead(GameOpts& o) {
    GameDefaults(o);
    o.found_key = false;
    HKEY key = nullptr;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, GameKeyPath(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
        return false;
    o.found_key = true;
    BYTE buf[64];
    DWORD size = sizeof(buf), type = 0;
    if (RegQueryValueExA(key, "GRAPHICCTRL", nullptr, &type, buf, &size) == ERROR_SUCCESS &&
        type == REG_BINARY && size == 36)
        memcpy(o.g, buf, 36);
    size = sizeof(buf);
    if (RegQueryValueExA(key, "SOUNDCTRL", nullptr, &type, buf, &size) == ERROR_SUCCESS &&
        type == REG_BINARY && size == 12)
        memcpy(o.s, buf, 12);
    DWORD v = 0;
    size = sizeof(v);
    if (RegQueryValueExA(key, "ACCOUNT_CHECK", nullptr, &type, (BYTE*)&v, &size) == ERROR_SUCCESS &&
        type == REG_DWORD)
        o.account_check = v;
    RegCloseKey(key);
    return true;
}

bool GameWrite(const GameOpts& o) {
    HKEY key = nullptr;
    LSTATUS st = RegCreateKeyExA(HKEY_CURRENT_USER, GameKeyPath(), 0, nullptr, 0,
                                 KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr);
    if (st != ERROR_SUCCESS) return false;
    // A key this program created before the game's first launch must carry
    // the full stock seed: the game will not start without CTRLBUF.
    regseed::SeedMissingStockValues(key);
    bool ok = true;
    ok &= RegSetValueExA(key, "GRAPHICCTRL", 0, REG_BINARY, (const BYTE*)o.g, 36) == ERROR_SUCCESS;
    ok &= RegSetValueExA(key, "SOUNDCTRL", 0, REG_BINARY, (const BYTE*)o.s, 12) == ERROR_SUCCESS;
    ok &= RegSetValueExA(key, "ACCOUNT_CHECK", 0, REG_DWORD, (const BYTE*)&o.account_check, 4) ==
          ERROR_SUCCESS;
    RegCloseKey(key);
    return ok;
}

// Preset fields equal? Compares dwords 2..7: not the tier, not the
// frame-skip pair, and not "Advanced Effect" (dword 1), which the mod
// forces off at every launch (it can make the HUD scale up huge in VR), so it can never distinguish presets.
bool FieldsEqual(const DWORD* a, const DWORD* b) {
    for (int i = 2; i < 8; i++)
        if (a[i] != b[i]) return false;
    return true;
}

int PresetOf(const DWORD* g) {
    if (FieldsEqual(g, kGraphicsHighEnd)) return PRESET_HIGH;
    if (FieldsEqual(g, kGraphicsNormal)) return PRESET_NORMAL;
    if (FieldsEqual(g, kGraphicsLowEnd)) return PRESET_LOW;
    return PRESET_CUSTOM;
}

void GameShow(const GameOpts& o) {
    SetSel(g_g_shadow, (int)(o.g[G_SHADOW] > 2 ? 2 : o.g[G_SHADOW]));
    SetSel(g_g_enemy, (int)(o.g[G_ENEMY] > 1 ? 1 : o.g[G_ENEMY]));
    SetSel(g_g_map, (int)(o.g[G_MAP] > 2 ? 2 : o.g[G_MAP]));
    // Clip distance: the game's loader clamps this dword to 0..2 on read
    // (other launchers write 3..6), so anything above 2 is Far - shown as
    // such, and Save normalises it.
    SetSel(g_g_clip, (int)(o.g[G_CLIP] > 2 ? 2 : o.g[G_CLIP]));
    SetSel(g_g_fog, (int)(o.g[G_FOG] > 2 ? 2 : o.g[G_FOG]));
    SetChecked(g_g_advanced, false);   // always shown off: the mod forces it off at launch
    SetChecked(g_g_lowres, o.g[G_LOWRES] != 0);
    const DWORD fs = o.g[G_FRAMESKIP] & 0xFFFF;
    SetSel(g_g_frameskip, (int)(fs > 2 ? 2 : fs));
    SetChecked(g_g_autofs, (o.g[G_FRAMESKIP] >> 16) != 0);
    SetChecked(g_g_bgm, o.s[1] != 0);
    SetChecked(g_g_se, o.s[2] != 0);
    SetChecked(g_g_saveaccount, o.account_check != 0);
    SetSel(g_g_preset, PresetOf(o.g));
}

void GameCollect(GameOpts& o) {
    o = g_game_loaded;
    o.g[G_SHADOW] = (DWORD)Sel(g_g_shadow);
    o.g[G_ENEMY] = (DWORD)Sel(g_g_enemy);
    o.g[G_MAP] = (DWORD)Sel(g_g_map);
    o.g[G_CLIP] = (DWORD)Sel(g_g_clip);
    o.g[G_FOG] = (DWORD)Sel(g_g_fog);
    o.g[G_ADVANCED] = 0;   // forced off by the mod (see FieldsEqual); the box is disabled
    o.g[G_LOWRES] = Checked(g_g_lowres) ? 1 : 0;
    o.g[G_FRAMESKIP] = ((DWORD)Sel(g_g_frameskip) & 0xFFFF) | (Checked(g_g_autofs) ? 0xFFFF0000u : 0);
    // Tier dword as the stock dialog derives it: the preset the fields
    // match, 3 (Custom) otherwise.
    o.g[G_TIER] = (DWORD)PresetOf(o.g);
    o.s[1] = Checked(g_g_bgm) ? 1 : 0;
    o.s[2] = Checked(g_g_se) ? 1 : 0;
    o.s[0] = (o.s[1] && o.s[2]) ? 1 : (!o.s[1] && !o.s[2]) ? 0 : 2;
    o.account_check = Checked(g_g_saveaccount) ? 1 : 0;
}

void GameLoad(bool announce) {
    ClearLog();
    GameRead(g_game_loaded);
    GameShow(g_game_loaded);
    char status[400];
    snprintf(status, sizeof(status), "Registry key HKCU\\%s  -  %s", GameKeyPath(),
             g_game_loaded.found_key ? "loaded" : "not created yet (showing the stock defaults; "
                                                  "Save creates it, and so does the first game launch)");
    SetStatus(status);
    if (announce) AppendLog(status);
}

void GameSave() {
    ClearLog();
    GameOpts o;
    GameCollect(o);
    if (!GameWrite(o)) {
        char msg[300];
        snprintf(msg, sizeof(msg), "Could not write HKCU\\%s (error %lu).", GameKeyPath(),
                 GetLastError());
        MessageBoxA(g_main, msg, "PSOBB VR Options", MB_ICONERROR);
        return;
    }
    g_game_loaded = o;
    g_game_loaded.found_key = true;
    GameShow(o);
    char line[300];
    snprintf(line, sizeof(line),
             "Saved to HKCU\\%s: graphics tier %lu, shadow detail %s, "
             "BGM %s, SE %s, save account %s. Takes effect at the next game launch.",
             GameKeyPath(), (unsigned long)o.g[G_TIER],
             kLowMediumHigh[o.g[G_SHADOW] > 2 ? 2 : o.g[G_SHADOW]],
             o.s[1] ? "on" : "off", o.s[2] ? "on" : "off", o.account_check ? "on" : "off");
    AppendLog(line);
    SetStatus("Saved. Game options take effect at the next game launch.");
}

void GameDefaultsToUi() {
    GameOpts o = g_game_loaded;
    GameDefaults(o);
    GameShow(o);
    ClearLog();
    AppendLog("The mod's defaults shown (what VR was tuned with: shadow Low, enemy High, map Medium, clip Far, vertex fog; sound on; account not saved) - not saved yet.");
}

void GameApplyPreset(int idx) {
    GameOpts o;
    GameCollect(o);
    const DWORD* p = idx == PRESET_HIGH ? kGraphicsHighEnd
                   : idx == PRESET_NORMAL ? kGraphicsNormal
                   : idx == PRESET_LOW ? kGraphicsLowEnd : nullptr;
    if (p == nullptr) return;   // Custom: leave the fields alone
    memcpy(o.g, p, 8 * sizeof(DWORD));   // dwords 0..7; frame skip stays
    GameShow(o);
}

void GameFieldChanged() {
    // Re-derive the preset drop-down from the fields.
    GameOpts o;
    GameCollect(o);
    SetSel(g_g_preset, PresetOf(o.g));
}

// Defined with the VR settings page.
void AddInfoIcon(HWND page, HWND ctl, bool checkbox, const char* text, const char* tip);

int BuildGamePage(HWND page) {
    int y = MARGIN;
    MakeLabel(page, "When VR is enabled, these settings override anything you have set in the launcher "
                    "options.  When VR is disabled, the launcher options take precedence.",
              MARGIN, y, PAGE_W - 2 * MARGIN, 34, g_font);
    y += 42;
    const int LBL = 150, CTL = 180, X0 = MARGIN + 10;
    // Graphics group
    const int gy = y;
    int yy = gy + 22;
    const char* presets[] = {"High End", "Normal", "Low End", "Custom"};
    MakeLabel(page, "Preset", X0, yy + 3, LBL, 18, g_font);
    g_g_preset = MakeDropList(page, ID_G_PRESET, X0 + LBL, yy, CTL, presets, 4);
    MakeLabel(page, "Fills the fields below, except frame skip",
              X0 + LBL + CTL + 10, yy + 3, 460, 18, g_font);
    yy += 28;
    const char* lh[] = {"Low", "High"};
    const char* clip[] = {"Near", "Mid", "Far"};   // the game clamps the dword to 0..2 on read
    const char* fog[] = {"Vertex fog", "Pixel fog", "Fog emulation"};
    const char* fs[] = {"0", "1", "2"};
    const char* shadow = "Shadow detail";
    AddInfoIcon(page, MakeLabel(page, shadow, X0, yy + 3, LBL, 18, g_font), false, shadow,
                "Low: a round spot under each character. Medium and High: a shadow in the character's own "
                "shape, sharper at High. In a few places the ground takes no such shadow, and characters "
                "standing there have none. Medium and High cost some speed where many characters are near.");
    g_g_shadow = MakeDropList(page, ID_G_SHADOW, X0 + LBL, yy, CTL, kLowMediumHigh, 3);
    yy += 28;
    MakeLabel(page, "Enemy detail", X0, yy + 3, LBL, 18, g_font);
    g_g_enemy = MakeDropList(page, ID_G_ENEMY, X0 + LBL, yy, CTL, lh, 2);
    yy += 28;
    MakeLabel(page, "Map detail", X0, yy + 3, LBL, 18, g_font);
    g_g_map = MakeDropList(page, ID_G_MAP, X0 + LBL, yy, CTL, kLowMediumHigh, 3);
    yy += 28;
    MakeLabel(page, "Clip distance", X0, yy + 3, LBL, 18, g_font);
    g_g_clip = MakeDropList(page, ID_G_CLIP, X0 + LBL, yy, CTL, clip, 3);
    MakeLabel(page, "the game's own draw distance; the mod multiplies it further (VR page)",
              X0 + LBL + CTL + 10, yy + 3, 460, 18, g_font);
    yy += 28;
    MakeLabel(page, "Fog effect", X0, yy + 3, LBL, 18, g_font);
    g_g_fog = MakeDropList(page, ID_G_FOG, X0 + LBL, yy, CTL, fog, 3);
    yy += 28;
    MakeLabel(page, "Frame skip", X0, yy + 3, LBL, 18, g_font);
    g_g_frameskip = MakeDropList(page, ID_G_FRAMESKIP, X0 + LBL, yy, CTL, fs, 3);
    MakeLabel(page, "leave at 0 in VR", X0 + LBL + CTL + 10, yy + 3, 460, 18, g_font);
    yy += 28;
    g_g_advanced = MakeCheck(page, "Advanced effects (forced off)", ID_G_ADVANCED, X0, yy, 220);
    EnableWindow(g_g_advanced, FALSE);
    g_g_lowres = MakeCheck(page, "Low resolution textures", ID_G_LOWRES, X0 + 210, yy, 200);
    g_g_autofs = MakeCheck(page, "Auto frame skip", ID_G_AUTOFS, X0 + 420, yy, 200);
    yy += 24;
    MakeLabel(page, "Advanced effects (glass and water effects) stay off: in VR they can make the HUD jump to huge.",
              X0, yy, PAGE_W - 2 * MARGIN - 20, 18, g_font);
    yy += 26;
    MakeGroup(page, "Graphics", MARGIN, gy, PAGE_W - 2 * MARGIN, yy - gy);
    y = yy + 10;
    // Sound + login groups side by side
    const int sy = y;
    yy = sy + 22;
    g_g_bgm = MakeCheck(page, "Background music (BGM)", ID_G_BGM, X0, yy, 200);
    yy += 24;
    g_g_se = MakeCheck(page, "Sound effects (SE)", ID_G_SE, X0, yy, 200);
    yy += 30;
    MakeGroup(page, "Sound", MARGIN, sy, 400, yy - sy);
    g_g_saveaccount = MakeCheck(page, "Save ID and password at the login screen", ID_G_SAVEACCOUNT,
                                MARGIN + 420 + 10, sy + 22, 380);
    MakeGroup(page, "Login", MARGIN + 420, sy, PAGE_W - 2 * MARGIN - 420, yy - sy);
    y = yy + 10;
    return y + MARGIN;
}

// ------------------------------------------------------------ VR settings

enum KnobType { K_FLOAT, K_INT, K_BOOL, K_CHOICE, K_RESOLUTION };

struct Knob {
    const char* section;
    const char* key;
    const char* label;
    KnobType type;
    double min, max;
    const char* def;          // default as ini text
    const char* choices;      // K_CHOICE: "label=value|label=value"
    const char* desc;         // shown in the status line while focused
    const char* mirror_key;   // a second key saved with the same value
    const char* tip;          // an information icon's hover text, or nullptr
    bool keeps_value;         // K_BOOL: a ticked box left alone keeps the file's own "on" value
};

// The settings shown; everything else stays ini-only. The mod reads them
// at launch.
constexpr Knob kKnobs[] = {
    // --- Above the groups, first on the page
    {"vr", "enabled", "VR Enabled", K_BOOL, 0, 1, "1", nullptr,
     "On: the game runs in VR with the settings of this program. Off: it runs flat on the monitor, as if the "
     "mod were not installed, with the launcher's settings.",
     nullptr, "Off: the game runs flat on the monitor, as if the mod were not installed, and uses the "
     "launcher's graphics, sound and login settings instead of the Game options page. If the game came with "
     "its own d3d8.dll (PSOBB.io does), flat play needs that file in the game folder, renamed to "
     "d3d8-original.dll."},
    // --- Comfort and view
    {"render", "width", "Resolution per eye", K_RESOLUTION, 0, 0, "2880x2160",
     "1920x1440=1920x1440|2304x1728=2304x1728|2560x1920=2560x1920|2880x2160=2880x2160|3200x2400=3200x2400",
     "The image size rendered for each eye. Lower it if the headset stutters."},
    {"vr", "smooth_camera", "Smooth camera (experimental)", K_BOOL, 0, 1, "0", nullptr,
     "On: walking and turning move at the headset's own refresh rate instead of the game's 30 frames a second. "
     "Needs much more of the graphics card.",
     nullptr, "The game runs at 30 frames a second. This draws extra pictures in between with the camera moved, "
     "so walking, turning and the HUD look smooth. Your hands and arms, and enemies and NPCs, have their own "
     "settings below. Needs much more of the graphics card; where that is too much, it draws fewer extra pictures "
     "by itself."},
    {"vr", "smooth_arms", "Smooth hands and arms (experimental)", K_BOOL, 0, 1, "0", nullptr,
     "On, with Smooth camera on: your hands, arms and weapon move at the headset's own refresh rate too.",
     nullptr, "With Smooth camera on, your hands, what they hold and your arms move in every picture instead of 30 "
     "times a second, a little later. Does nothing without Smooth camera."},
    {"vr", "smooth_characters", "Smooth enemies and NPCs (experimental)", K_BOOL, 0, 2, "0", nullptr,
     "On, with Smooth camera on: enemies and NPCs move in every picture instead of 30 times a second.",
     nullptr, "Enemies and NPCs move in every picture instead of 30 times a second. Needs Smooth camera. So far "
     "the enemies of the Forest, the Caves, the Mines and the Ruins, with the missiles and pieces that fly off "
     "them, and the four bosses there; not other players. They are shown about a sixtieth of a second later.", true},
    {"vr", "world_scale", "World scale", K_FLOAT, 5, 15, "9", nullptr,
     "How big the world feels. 9 makes characters their true height; higher makes the world smaller."},
    {"vr", "eye_offset_m", "Eye height offset (m)", K_FLOAT, 0, 0.8, "0.36", nullptr,
     "Raises your viewpoint above your character's head. Raise it if you see from inside your chest."},
    {"vr", "text_scale", "Damage number size", K_FLOAT, 0.2, 2, "0.5", nullptr,
     "Size of the damage numbers. 1 = the original game's size."},
    {"vr", "hud_distance_m", "HUD distance (m)", K_FLOAT, 0.8, 4, "1.5", nullptr,
     "How far away the HUD floats."},
    {"vr", "hud_width_deg", "HUD width (degrees)", K_INT, 30, 110, "60", nullptr,
     "How much of your view the HUD covers, side to side."},
    {"vr", "hud_height_deg", "HUD height (degrees)", K_INT, -30, 10, "0", nullptr,
     "Raises or lowers the HUD. 0 = centred at eye level; negative values lower it so you look slightly down at it."},
    {"vr", "hud_lock", "HUD position", K_CHOICE, 0, 0, "1",
     "In front of your character=1|Fixed in the room=2|Follows your head=0",
     "In front of your character: stays put while you look around and turns when you turn "
     "(with head-based locomotion: slowly follows your gaze). "
     "Fixed in the room: where you faced at your last recenter. Follows your head: always in view."},
    {"vr", "vr_keyboard", "On-screen keyboard", K_BOOL, 0, 1, "1", nullptr,
     "Shows a keyboard whenever the game asks for text (chat, login, names). Point at a key and pull the trigger."},
    {"vr", "menu_distance_m", "Menu distance (m)", K_FLOAT, 1, 5, "2.0", nullptr,
     "How far away menus float."},
    {"vr", "menu_width_deg", "Menu width (degrees)", K_INT, 30, 120, "70", nullptr,
     "How much of your view menus cover, side to side."},
    {"vr", "draw_distance_scale", "Terrain draw distance", K_FLOAT, 0.25, 16, "4", nullptr,
     "Multiplies how far the level's terrain is drawn. Enemies, NPCs, items and boxes keep the game's own "
     "limits. Higher values cost performance in town."},
    {"vr", "box_fade", "Enhanced box draw distance", K_BOOL, 0, 1, "1", nullptr,
     "Boxes and other containers stay drawn further away instead of fading out at the game's short "
     "distance. Only works when the server's \"Draw Distance\" patch is enabled.",
     nullptr, "Only works when the server's \"Draw Distance\" patch is enabled"},
    // --- Movement
    {"vr", "snap_turn_deg", "Turning", K_CHOICE, 0, 0, "0",
     "Smooth=0|Snap 15 degrees=15|Snap 30 degrees=30|Snap 45 degrees=45|Snap 90 degrees=90",
     "Smooth: the right stick turns you gradually. Snap: each push of the right stick turns you a fixed "
     "step at once, which many people find more comfortable in VR."},
    {"vr", "stick_turn_deg_s", "Turn speed (degrees/s)", K_INT, 30, 360, "140", nullptr,
     "Smooth turning: how fast the right stick turns you when pushed all the way."},
    {"vr", "snap_turn_repeat", "Keep snapping while held", K_BOOL, 0, 1, "0", nullptr,
     "Snap turning: holding the right stick to one side keeps turning you, a step every half second. "
     "Off: one step per push."},
    {"vr", "snap_turn_around", "Stick down turns around", K_BOOL, 0, 1, "1", nullptr,
     "Snap turning: pushing the right stick down turns you around (180 degrees)."},
    {"vr", "controller_deadzone", "Stick deadzone", K_FLOAT, 0, 0.6, "0.15", nullptr,
     "How far a stick must move before it counts. Raise it if your character drifts on its own."},
    {"vr", "controller_press", "Trigger/grip press point", K_FLOAT, 0.2, 0.95, "0.6", nullptr,
     "How far a trigger or grip must be pulled to count as a press."},
    {"vr", "head_move", "Head-based locomotion", K_BOOL, 0, 2, "0", nullptr,
     "On: pushing forward walks where your head points, and your character turns to match. "
     "Off: pushing forward walks where your character faces."},
    // --- Hands and combat
    {"vr", "hand_presence", "Show hands", K_BOOL, 0, 1, "1", nullptr,
     "Draws your character's hands on the controllers."},
    {"vr", "ik_arms", "IK arms (experimental)", K_BOOL, 0, 1, "1", nullptr,
     "Draws your character's whole arms, reaching for your controllers with the elbows bent to fit, "
     "in place of the hands alone. Still being tuned."},
    {"vr", "weapon_scale", "Hand and weapon size", K_FLOAT, 0.1, 2, "0.7", nullptr,
     "Size of your hands and held weapon. 1 = the game's original (oversized) models.", "hand_scale"},
    {"vr", "hand_pitch_deg", "Hand angle (degrees)", K_FLOAT, -45, 45, "-10", nullptr,
     "Tilts the hands on the controllers. Negative points the fingers down."},
    {"vr", "weapon_trail", "Weapon photon trail", K_BOOL, 0, 1, "1", nullptr,
     "Melee weapons leave their photon trail when the blade moves fast: a swing of your hand, "
     "or your character running."},
    {"vr", "swing_attack", "Swing to attack", K_BOOL, 0, 2, "2", nullptr,
     "On: swing to attack. For heavy and special attacks, press their button, then swing. "
     "Off: attacks fire on the button press."},
    {"vr", "cast_swing", "Swing to cast", K_BOOL, 0, 1, "1", nullptr,
     "On: the button picks the technique and a swing casts it. Off: techniques cast on the button press."},
    {"vr", "cast_left_hand", "Left handed casting", K_BOOL, 0, 1, "1", nullptr,
     "On: support techniques and ones that find their own target (Resta, Shifta, Zonde...) cast from either "
     "hand's swing. Aimed techniques (Foie, Barta, Megid...) always cast from the right."},
    {"vr", "swing_indicator", "Swing timing indicator", K_BOOL, 0, 1, "1", nullptr,
     "A hexagon at the top of your view: green = a swing starts an attack, blue = a swing lands the next hit, "
     "grey = wait. The shrinking ring shows when it is due."},
    {"vr", "hotkey_highlight", "Highlight readied hotkey", K_BOOL, 0, 1, "1", nullptr,
     "Lights up the hotkey bar slot that a hotkey chord has readied, until your swing uses it."},
    {"vr", "attack_retarget", "Head-based combo targeting", K_BOOL, 0, 1, "1", nullptr,
     "On: each hit of a combo goes at the enemy you are looking at. Off: the whole combo stays on the first "
     "hit's enemy, as in the original game."},
    {"vr", "gun_haptic", "Gun vibration", K_CHOICE, 0, 0, "2", "Off=0|Per trigger pull=1|Per shot=2",
     "Controller vibration when you fire a gun."},
    {"vr", "hit_haptic", "Melee hit vibration", K_BOOL, 0, 1, "1", nullptr,
     "Vibrates your weapon hand when a melee hit lands."},
    {"vr", "hurt_haptic", "Damage vibration", K_BOOL, 0, 1, "1", nullptr,
     "Vibrates both controllers when you take damage."},
    // --- Troubleshooting
    {"debug", "enabled", "Diagnostic logging", K_BOOL, 0, 1, "1", nullptr,
     "Writes psobbvr-vr.log in the game folder (the last three launches are kept). Send it with bug reports."},
    {"stereo", "alternate_eyes", "Alternating eye order", K_BOOL, 0, 1, "1", nullptr,
     "On: each thing is drawn starting with the eye the last one ended on, which is less work for the graphics "
     "card. Off: always the left eye first. The picture should look the same either way.",
     nullptr, "The order the two eyes are drawn in. The picture should look the same either way, and On is "
     "faster. If VR feels off to you, try it Off."},
};
constexpr int kKnobCount = sizeof(kKnobs) / sizeof(kKnobs[0]);

constexpr bool KeyEquals(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}
// Index of the knob with this ini key, or -1.
constexpr int KnobIndex(const char* key, const char* section = "vr") {
    for (int i = 0; i < kKnobCount; i++)
        if (KeyEquals(kKnobs[i].key, key) && KeyEquals(kKnobs[i].section, section))
            return i;
    return -1;
}
constexpr int kVrEnabledKnob = KnobIndex("enabled");
static_assert(kVrEnabledKnob == 0, "VR Enabled is the page's first control");
// First knob of each group, found by its key so adding a row cannot move
// a group boundary. The first two groups share the left column.
constexpr int kGroupStarts[] = {kVrEnabledKnob + 1, KnobIndex("snap_turn_deg"),
                                KnobIndex("hand_presence"), KnobIndex("enabled", "debug")};
const char* kGroupNames[] = {"Comfort and view", "Movement", "Hands and combat", "Troubleshooting"};
constexpr int kGroupCount = sizeof(kGroupStarts) / sizeof(kGroupStarts[0]);
static_assert(kGroupStarts[0] < kGroupStarts[1] && kGroupStarts[1] < kGroupStarts[2] &&
                  kGroupStarts[2] < kGroupStarts[3],
              "a group's first key is missing from kKnobs or out of order");
HWND g_knob[kKnobCount] = {};

// K_CHOICE helpers: parse "label=value|label=value".
int ChoiceCount(const Knob& k) {
    int n = 1;
    for (const char* p = k.choices; *p; p++) if (*p == '|') n++;
    return n;
}
void ChoiceAt(const Knob& k, int idx, char* label, size_t lcap, char* value, size_t vcap) {
    const char* p = k.choices;
    for (int i = 0; i < idx; i++) { p = strchr(p, '|'); p = p ? p + 1 : k.choices; }
    const char* eq = strchr(p, '=');
    const char* end = strchr(p, '|');
    if (!end) end = p + strlen(p);
    size_t ll = (size_t)(eq - p); if (ll >= lcap) ll = lcap - 1;
    memcpy(label, p, ll); label[ll] = 0;
    size_t vl = (size_t)(end - eq - 1); if (vl >= vcap) vl = vcap - 1;
    memcpy(value, eq + 1, vl); value[vl] = 0;
}
int ChoiceIndexOf(const Knob& k, const char* value) {
    const int n = ChoiceCount(k);
    for (int i = 0; i < n; i++) {
        char l[64], v[64];
        ChoiceAt(k, i, l, sizeof(l), v, sizeof(v));
        if (_stricmp(v, value) == 0) return i;
    }
    return -1;
}

void TrimRight(char* s) {
    char* e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
}

// The value the mod reads: psobbvr.ini, else the defaults file, else the
// knob's built-in default.
void ReadIniValue(const Knob& k, char* out, size_t cap) {
    if (k.type == K_RESOLUTION) {
        char w[32], h[32];
        settings::GetString("render", "width", "2880", w, sizeof(w), g_ini_path);
        settings::GetString("render", "height", "2160", h, sizeof(h), g_ini_path);
        snprintf(out, cap, "%sx%s", w, h);
        return;
    }
    settings::GetString(k.section, k.key, k.def, out, (DWORD)cap, g_ini_path);
    TrimRight(out);
}

// The value with nothing in psobbvr.ini: the defaults file's, else the
// knob's built-in default.
void KnobDefault(const Knob& k, char* out, size_t cap) {
    if (k.type == K_RESOLUTION) {
        char w[32], h[32];
        GetPrivateProfileStringA("render", "width", "2880", w, sizeof(w), g_defaults_path);
        GetPrivateProfileStringA("render", "height", "2160", h, sizeof(h), g_defaults_path);
        snprintf(out, cap, "%sx%s", w, h);
        return;
    }
    GetPrivateProfileStringA(k.section, k.key, k.def, out, (DWORD)cap, g_defaults_path);
    TrimRight(out);
}

// Set (value) or remove (nullptr) one psobbvr.ini line, leaving the file
// untouched when it already says that. A section left empty goes too.
bool WriteUserValue(const char* section, const char* key, const char* value) {
    const bool has = settings::Has(section, key, g_ini_path);
    if (value == nullptr && !has)
        return true;
    if (value == nullptr) {
        if (!WritePrivateProfileStringA(section, key, nullptr, g_ini_path))
            return false;
        char rest[4] = "";
        if (GetPrivateProfileSectionA(section, rest, sizeof(rest), g_ini_path) == 0)
            WritePrivateProfileStringA(section, nullptr, nullptr, g_ini_path);
        return true;
    }
    if (has) {
        char cur[64];
        GetPrivateProfileStringA(section, key, "", cur, sizeof(cur), g_ini_path);
        TrimRight(cur);
        if (strcmp(cur, value) == 0)
            return true;
    }
    return WritePrivateProfileStringA(section, key, value, g_ini_path) != 0;
}

// Show `value` in the knob's control `ctl`.
void KnobShow(const Knob& k, HWND ctl, const char* value) {
    switch (k.type) {
    case K_BOOL: SetChecked(ctl, atoi(value) != 0); break;
    case K_CHOICE:
    case K_RESOLUTION: {
        int idx = ChoiceIndexOf(k, value);
        if (idx < 0) {
            // Unknown value (hand-edited ini): add it so nothing is lost.
            char text[64];
            snprintf(text, sizeof(text), "%s (custom)", value);
            idx = (int)SendMessageA(ctl, CB_ADDSTRING, 0, (LPARAM)text);
        }
        SetSel(ctl, idx);
        break;
    }
    default: SetWindowTextA(ctl, value); break;
    }
}

// Value the knob's control `ctl` holds, as ini text. False = out of range /
// not a number.
bool KnobCollect(const Knob& k, HWND ctl, char* out, size_t cap, char* err, size_t ecap) {
    err[0] = 0;
    switch (k.type) {
    // Checked writes the knob's max (1 for plain on/off; swing_attack's "on" is mode 2).
    case K_BOOL: snprintf(out, cap, "%d", Checked(ctl) ? (int)k.max : 0); return true;
    case K_CHOICE:
    case K_RESOLUTION: {
        const int idx = Sel(ctl);
        if (idx < 0) { snprintf(err, ecap, "%s: nothing selected", k.label); return false; }
        if (idx < ChoiceCount(k)) {
            char l[64];
            ChoiceAt(k, idx, l, sizeof(l), out, cap);
        } else {
            // the "(custom)" entry: take the text before the space
            char text[64];
            SendMessageA(ctl, CB_GETLBTEXT, idx, (LPARAM)text);
            char* sp = strchr(text, ' ');
            if (sp) *sp = 0;
            snprintf(out, cap, "%s", text);
        }
        return true;
    }
    default: {
        char text[64];
        GetWindowTextA(ctl, text, sizeof(text));
        char* endp = nullptr;
        const double v = strtod(text, &endp);
        if (endp == text || *endp != 0) {
            snprintf(err, ecap, "%s: '%s' is not a number", k.label, text);
            return false;
        }
        if (v < k.min || v > k.max) {
            snprintf(err, ecap, "%s: %s is outside %g..%g", k.label, text, k.min, k.max);
            return false;
        }
        if (k.type == K_INT) snprintf(out, cap, "%d", (int)(v + (v < 0 ? -0.5 : 0.5)));
        else snprintf(out, cap, "%s", text);
        return true;
    }
    }
}

// Turn speed applies only to smooth turning and the snap rows only to snap
// turning: grey out whichever the Turning choice shown leaves unused.
void VrSyncTurning() {
    char v[64], err[200];
    const int turning = KnobIndex("snap_turn_deg");
    const bool snap = KnobCollect(kKnobs[turning], g_knob[turning], v, sizeof(v), err, sizeof(err)) &&
                      atof(v) > 0.0;
    EnableWindow(g_knob[KnobIndex("stick_turn_deg_s")], !snap);
    EnableWindow(g_knob[KnobIndex("snap_turn_repeat")], snap);
    EnableWindow(g_knob[KnobIndex("snap_turn_around")], snap);
}

// The settings that only work with Smooth camera: grey them out while its box is
// not ticked. They keep their own ticks.
void VrSyncSmooth() {
    const bool smooth = Checked(g_knob[KnobIndex("smooth_camera")]);
    EnableWindow(g_knob[KnobIndex("smooth_arms")], smooth);
    EnableWindow(g_knob[KnobIndex("smooth_characters")], smooth);
}

// A file holds this mod's own d3d8.dll (by one of its export names).
bool IsModD3D8(const char* path) {
    FILE* f = _fsopen(path, "rb", _SH_DENYNO);
    if (f == nullptr)
        return false;
    std::string data;
    char buf[16384];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        data.append(buf, n);
    fclose(f);
    return data.find("PsobbvrVrQuery") != std::string::npos;
}

// With VR Enabled off: say which d3d8.dll flat play will use.
void VrNoteFlat() {
    const auto beside_ini = [](const char* name) {
        std::string path = g_ini_path;
        path.resize(path.find_last_of("\\/") + 1);   // npos + 1 = 0: no folder in the path
        return path + name;
    };
    const std::string original = beside_ini(settings::kOriginalD3D8);
    const bool have = settings::FileExists(original.c_str());
    if (have && !IsModD3D8(original.c_str()))
        AppendLog("VR Enabled is off: the game runs flat with its own graphics (d3d8-original.dll) and the "
                  "launcher's settings.");
    else if (settings::FileExists(beside_ini(settings::kOriginalD3D8Settings).c_str())) {
        AppendLog("The game cannot run flat yet: it needs its own d3d8.dll.");
        AppendLog(have ? "The d3d8-original.dll here is a copy of the mod's d3d8.dll. Replace it with the "
                         "game's original one."
                       : "Put the game's original d3d8.dll in this folder under the name d3d8-original.dll.");
        SetStatus("Saved, but the game cannot run flat yet - see above.");
    } else
        AppendLog("VR Enabled is off: the game runs flat with Windows' own Direct3D 8.");
}

void VrLoad(bool announce) {
    ClearLog();
    for (int i = 0; i < kKnobCount; i++) {
        char v[64];
        ReadIniValue(kKnobs[i], v, sizeof(v));
        KnobShow(kKnobs[i], g_knob[i], v);
    }
    VrSyncTurning();
    VrSyncSmooth();
    char status[400];
    snprintf(status, sizeof(status), "%s  -  VR settings loaded.", g_ini_path);
    SetStatus(status);
    if (announce) AppendLog("VR settings loaded. Click a field to see what it does.");
}

void VrSave() {
    ClearLog();
    // Validate everything first; nothing is written if any field is bad.
    char values[kKnobCount][64];
    bool ok = true;
    for (int i = 0; i < kKnobCount; i++) {
        char err[200];
        if (!KnobCollect(kKnobs[i], g_knob[i], values[i], sizeof(values[i]), err, sizeof(err))) {
            AppendLog(err);
            ok = false;
        }
    }
    if (!ok) {
        AppendLog("Nothing saved - fix the value(s) above first.");
        SetStatus("Not saved: a value is out of range.");
        return;
    }
    if (!settings::EnsureUserFile(g_ini_path)) {
        char msg[400];
        snprintf(msg, sizeof(msg), "Could not create %s (error %lu). Is the folder read-only?",
                 g_ini_path, GetLastError());
        MessageBoxA(g_main, msg, "PSOBB VR Options", MB_ICONERROR);
        return;
    }
    int written = 0;
    for (int i = 0; i < kKnobCount; i++) {
        const Knob& k = kKnobs[i];
        char cur[64], def[64];
        ReadIniValue(k, cur, sizeof(cur));
        KnobDefault(k, def, sizeof(def));
        if (k.keeps_value && atoi(cur) != 0 && atoi(values[i]) != 0)
            snprintf(values[i], sizeof(values[i]), "%s", cur);
        // psobbvr.ini keeps a value only while it differs from the default,
        // so a setting put back to its default follows later releases again.
        const bool at_default = settings::SameValue(values[i], def);
        bool w;
        if (k.type == K_RESOLUTION) {
            char* x = strchr(values[i], 'x');
            if (!x) continue;
            *x = 0;
            w = WriteUserValue("render", "width", at_default ? nullptr : values[i]) &&
                WriteUserValue("render", "height", at_default ? nullptr : x + 1);
            *x = 'x';
        } else {
            w = WriteUserValue(k.section, k.key, at_default ? nullptr : values[i]);
            if (w && k.mirror_key)
                w = WriteUserValue(k.section, k.mirror_key, at_default ? nullptr : values[i]);
        }
        if (!w) {
            char msg[400];
            snprintf(msg, sizeof(msg), "Could not write %s (error %lu). Is the file read-only?",
                     g_ini_path, GetLastError());
            MessageBoxA(g_main, msg, "PSOBB VR Options", MB_ICONERROR);
            return;
        }
        if (settings::SameValue(cur, values[i]))
            continue;
        char line[200];
        snprintf(line, sizeof(line), "%s: %s -> %s%s", k.label, cur, values[i],
                 at_default ? " (the default)" : "");
        AppendLog(line);
        written++;
    }
    char line[400];
    if (written == 0)
        snprintf(line, sizeof(line), "Nothing changed - these values are already in use.");
    else
        snprintf(line, sizeof(line), "Saved %d setting(s) to psobbvr.ini. They take effect the next time "
                 "the game starts.", written);
    AppendLog(line);
    SetStatus(line);
    if (atoi(values[kVrEnabledKnob]) == 0)
        VrNoteFlat();
}

void VrDefaults() {
    for (int i = 0; i < kKnobCount; i++) {
        char def[64];
        KnobDefault(kKnobs[i], def, sizeof(def));
        KnobShow(kKnobs[i], g_knob[i], def);
    }
    VrSyncTurning();
    VrSyncSmooth();
    ClearLog();
    AppendLog("Shipped defaults shown for every VR setting - not saved yet.");
}

// Information icons: the system "i" after a setting's text, its tooltip
// shown while the mouse is over it. The image is reloaded at each scale.
constexpr int kInfoIconMax = 8;
struct InfoIcon { HWND wnd = nullptr; HICON image = nullptr; };
InfoIcon g_info_icons[kInfoIconMax];
int g_info_icon_count = 0;
HWND g_info_tips = nullptr;

HICON LoadInfoImage() {
    HICON image = nullptr;
    LoadIconWithScaleDown(nullptr, MAKEINTRESOURCEW(32516) /* IDI_INFORMATION */, S(16), S(16),
                          &image);
    return image;
}

void ReloadInfoImages() {
    for (int i = 0; i < g_info_icon_count; i++) {
        const HICON image = LoadInfoImage();
        SendMessageA(g_info_icons[i].wnd, STM_SETICON, (WPARAM)image, 0);
        if (g_info_icons[i].image != nullptr)
            DestroyIcon(g_info_icons[i].image);
        g_info_icons[i].image = image;
    }
    if (g_info_tips != nullptr)
        SendMessageA(g_info_tips, TTM_SETMAXTIPWIDTH, 0, S(360));
}

// Width of a control's text in its font, in device pixels.
int TextWidth(HWND ctl, const char* text) {
    const HDC dc = GetDC(ctl);
    const HGDIOBJ old = SelectObject(dc, (HFONT)SendMessageA(ctl, WM_GETFONT, 0, 0));
    SIZE size = {};
    GetTextExtentPoint32A(dc, text, (int)strlen(text), &size);
    SelectObject(dc, old);
    ReleaseDC(ctl, dc);
    return size.cx;
}

// An information icon just after the text of ctl (a checkbox, trimmed to
// its text, or a label), with the tip on hover.
void AddInfoIcon(HWND page, HWND ctl, bool checkbox, const char* text, const char* tip) {
    if (ctl == nullptr || g_info_icon_count >= kInfoIconMax)
        return;
    RECT r;
    GetWindowRect(ctl, &r);
    MapWindowPoints(nullptr, page, reinterpret_cast<POINT*>(&r), 2);
    int text_right = r.left + TextWidth(ctl, text);
    if (checkbox) {
        SIZE ideal = {};
        SendMessageA(ctl, BCM_GETIDEALSIZE, 0, (LPARAM)&ideal);
        const int w = ideal.cx > 0 ? ideal.cx : S(18) + TextWidth(ctl, text);
        SetWindowPos(ctl, nullptr, 0, 0, w, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
        text_right = r.left + w;
    }
    const int size = S(16);
    const HWND icon = CreateWindowExA(0, "STATIC", nullptr,
                                      WS_CHILD | WS_VISIBLE | SS_ICON | SS_CENTERIMAGE | SS_NOTIFY,
                                      text_right + S(6), r.top + (r.bottom - r.top - size) / 2,
                                      size, size, page, nullptr, nullptr, nullptr);
    InfoIcon& slot = g_info_icons[g_info_icon_count++];
    slot.wnd = icon;
    slot.image = LoadInfoImage();
    SendMessageA(icon, STM_SETICON, (WPARAM)slot.image, 0);
    if (g_info_tips == nullptr) {
        g_info_tips = CreateWindowExA(WS_EX_TOPMOST, TOOLTIPS_CLASSA, nullptr,
                                      WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                                      CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                      CW_USEDEFAULT, page, nullptr, nullptr, nullptr);
        SendMessageA(g_info_tips, TTM_SETMAXTIPWIDTH, 0, S(360));
        SendMessageA(g_info_tips, TTM_SETDELAYTIME, TTDT_INITIAL, 100);
        SendMessageA(g_info_tips, TTM_SETDELAYTIME, TTDT_AUTOPOP, 20000);
    }
    TOOLINFOA ti = {};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = page;
    ti.uId = (UINT_PTR)icon;
    ti.lpszText = (LPSTR)tip;
    SendMessageA(g_info_tips, TTM_ADDTOOLA, 0, (LPARAM)&ti);
}

// One knob's row at (x0, yy) in a column col_w wide: a checkbox, or a
// label with a drop-down list or a number box and its range. Returns the
// control; *label_ctl gets the label (nullptr for a checkbox).
constexpr int KNOB_LBL = 180, KNOB_CTL = 110, KNOB_ROW = 27;

HWND MakeKnob(HWND page, const Knob& k, int id, int x0, int yy, int col_w, HWND* label_ctl) {
    *label_ctl = nullptr;
    switch (k.type) {
    case K_BOOL: {
        // A checkbox reports the focus only with BS_NOTIFY; the status
        // line's explanation of the knob needs it.
        const HWND ctl = MakeCheck(page, k.label, id, x0, yy + 1, KNOB_LBL + KNOB_CTL);
        SetWindowLongA(ctl, GWL_STYLE, GetWindowLongA(ctl, GWL_STYLE) | BS_NOTIFY);
        return ctl;
    }
    case K_CHOICE:
    case K_RESOLUTION: {
        *label_ctl = MakeLabel(page, k.label, x0, yy + 4, KNOB_LBL, 18, g_font);
        const int n = ChoiceCount(k);
        const HWND ctl = MakeDropList(page, id, x0 + KNOB_LBL, yy, col_w - KNOB_LBL - 16, nullptr, 0);
        for (int c = 0; c < n; c++) {
            char l[64], v[64];
            ChoiceAt(k, c, l, sizeof(l), v, sizeof(v));
            SendMessageA(ctl, CB_ADDSTRING, 0, (LPARAM)l);
        }
        return ctl;
    }
    default: {
        *label_ctl = MakeLabel(page, k.label, x0, yy + 4, KNOB_LBL, 18, g_font);
        const HWND ctl = MakeEdit(page, id, x0 + KNOB_LBL, yy, KNOB_CTL - 30);
        char rng[64];
        snprintf(rng, sizeof(rng), "%g..%g  (default %s)", k.min, k.max, k.def);
        MakeLabel(page, rng, x0 + KNOB_LBL + KNOB_CTL - 24, yy + 4, col_w - KNOB_LBL - KNOB_CTL + 20,
                  18, g_font);
        return ctl;
    }
    }
}

int BuildVrPage(HWND page) {
    int y = MARGIN;
    {
        const Knob& k = kKnobs[kVrEnabledKnob];
        HWND label_ctl = nullptr;
        const HWND ctl = MakeKnob(page, k, ID_VR_FIRST + kVrEnabledKnob, MARGIN, y, PAGE_W, &label_ctl);
        SendMessageA(ctl, WM_SETFONT, (WPARAM)g_font_bold, TRUE);
        AddInfoIcon(page, ctl, true, k.label, k.tip);
        g_knob[kVrEnabledKnob] = ctl;
        y += KNOB_ROW + 6;
    }
    MakeLabel(page, "The mod's settings, saved in psobbvr.ini. Click a setting to see what it does in the "
                    "line at the bottom. Changes take effect the next time the game starts. More settings "
                    "are in the ini itself.",
              MARGIN, y, PAGE_W - 2 * MARGIN, 44, g_font);
    y += 52;
    // Two columns: comfort and movement on the left, hands and combat on
    // the right.
    const int COL_W = (PAGE_W - 2 * MARGIN) / 2;
    int col_y[2] = {y, y};
    for (int i = kGroupStarts[0]; i < kKnobCount; i++) {
        const int col = i < kGroupStarts[2] ? 0 : 1;
        const int x0 = MARGIN + col * COL_W;
        for (int g = 0; g < kGroupCount; g++) {
            if (kGroupStarts[g] == i) {
                MakeLabel(page, kGroupNames[g], x0, col_y[col] + 4, COL_W - 10, 18, g_font_bold);
                col_y[col] += 24;
            }
        }
        const Knob& k = kKnobs[i];
        HWND label_ctl = nullptr;
        g_knob[i] = MakeKnob(page, k, ID_VR_FIRST + i, x0, col_y[col], COL_W, &label_ctl);
        if (k.tip != nullptr) {
            if (k.type == K_BOOL)
                AddInfoIcon(page, g_knob[i], true, k.label, k.tip);
            else
                AddInfoIcon(page, label_ctl, false, k.label, k.tip);
        }
        col_y[col] += KNOB_ROW;
    }
    y = col_y[0] > col_y[1] ? col_y[0] : col_y[1];
    return y + MARGIN;
}

// ------------------------------------------------------------ spell wheel

namespace wc = wheelcore;

// The [wheel] switches shown here; the section's other settings stay
// ini-only.
constexpr Knob kWheelKnobs[] = {
    {"wheel", "enabled", "Spell wheel on", K_BOOL, 0, 1, "1", nullptr,
     "Hold X (the \"wheel\" action in Controller bindings) to open a ring of techniques, or traps for "
     "androids, at your right hand. A swing with no other button held casts what you chose."},
    {"wheel", "swing_hand", "Cast from", K_CHOICE, 0, 0, "both",
     "Both hands=both|Left hand=left|Right hand=right",
     "Which hand's swing casts the wheel's choice. The left hand never casts an aimed technique "
     "(Foie, Barta, Megid...), so those need Both hands or Right hand."},
    {"wheel", "hand_icon", "Icon on the left hand", K_BOOL, 0, 1, "1", nullptr,
     "Shows the chosen technique's or trap's icon on the palm of your left hand."},
    {"wheel", "haptics", "Vibration", K_BOOL, 0, 1, "1", nullptr,
     "A light tick as the highlight moves to another segment, and a firmer pulse when you choose."},
    {"wheel", "size_m", "Wheel size (m)", K_FLOAT, 0.1, 1, "0.35", nullptr,
     "How wide the ring is, in meters."},
};
constexpr int kWheelKnobCount = sizeof(kWheelKnobs) / sizeof(kWheelKnobs[0]);
HWND g_w_knob[kWheelKnobCount] = {};

// What each class can learn: the game executable's maximum-level table
// when it can be read (a server's build may differ from the copy built
// in), else wheelcore::kMaxLevels.
unsigned char g_w_levels[wc::kClassCount][wc::kTechCount] = {};
bool g_w_levels_tried = false;
char g_w_levels_note[200] = "";

// One character's wheel as edited, with what the game's characters file
// says of the character.
struct WheelChar {
    wc::CharLayout c;
    int level = 0;  // as shown in the game; 0 unknown
    int shown = 0;  // the page shown
};
std::vector<WheelChar> g_w_chars;        // by guild card, then slot
int g_w_char = 0;                        // the character shown
FILETIME g_w_roster_time = {};           // the characters file as last read
HWND g_w_intro, g_w_char_list, g_w_fill, g_w_counter, g_w_prev, g_w_next, g_w_add, g_w_remove,
    g_w_clear;
const char* const kWheelIntro =
    "Each character has its own wheel: up to eight pages of eight segments, laid out here as they "
    "sit on the ring. Pick the character, fill the segments of each page, then Save. A running game "
    "reloads it within a second. A new character is listed once it has entered the world.";
const char* const kWheelIntroEmpty =
    "No characters yet. Start the game with the mod and enter the world with a character once: "
    "your characters are then listed here, each with its own wheel.";
HWND g_w_seg[wc::kSegments] = {};
// Where each compass segment sits in the 3 x 3 grid, and its place in words.
constexpr int kSegCol[wc::kSegments] = {1, 2, 2, 2, 1, 0, 0, 0};
constexpr int kSegRow[wc::kSegments] = {0, 0, 1, 2, 2, 2, 1, 0};
const char* const kSegWhere[wc::kSegments] = {"top", "top right", "right", "bottom right",
                                              "bottom", "bottom left", "left", "top left"};

// The maximum-level table's pointer array in the executable (see
// wheelcore::kMaxLevels).
constexpr DWORD kMaxLevelTableVa = 0x9CC520;

// `n` bytes at virtual address `va` of a 32-bit PE file, found through its
// section table. False when the address has no data in the file.
bool ReadPeBytes(FILE* f, DWORD image_base, const IMAGE_SECTION_HEADER* sec, int nsec, DWORD va,
                 void* out, DWORD n) {
    if (va < image_base)
        return false;
    const DWORD rva = va - image_base;
    for (int i = 0; i < nsec; i++) {
        DWORD size = sec[i].SizeOfRawData;
        if (sec[i].Misc.VirtualSize != 0 && sec[i].Misc.VirtualSize < size)
            size = sec[i].Misc.VirtualSize;
        if (rva < sec[i].VirtualAddress || rva - sec[i].VirtualAddress > size ||
            n > size - (rva - sec[i].VirtualAddress))
            continue;
        return fseek(f, (long)(sec[i].PointerToRawData + (rva - sec[i].VirtualAddress)), SEEK_SET) ==
                   0 &&
               fread(out, 1, n, f) == n;
    }
    return false;
}

// The maximum-level table from the executable at `path`: the twelve row
// pointers, then each row, every byte kCannotLearn or at most 0x1D (level
// 30, the game's highest). False, with the reason, on anything else.
bool ReadClassTable(const char* path, unsigned char out[wc::kClassCount][wc::kTechCount],
                    const char** why) {
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || f == nullptr) {
        *why = "no Psobb.exe beside psobbvr.ini";
        return false;
    }
    *why = "Psobb.exe does not hold the table where expected";
    IMAGE_DOS_HEADER dos = {};
    IMAGE_NT_HEADERS32 nt = {};
    IMAGE_SECTION_HEADER sec[96];
    int nsec = 0;
    bool ok = fread(&dos, sizeof(dos), 1, f) == 1 && dos.e_magic == IMAGE_DOS_SIGNATURE &&
              fseek(f, dos.e_lfanew, SEEK_SET) == 0 && fread(&nt, sizeof(nt), 1, f) == 1 &&
              nt.Signature == IMAGE_NT_SIGNATURE &&
              nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    if (ok) {
        nsec = nt.FileHeader.NumberOfSections;
        ok = nsec > 0 && nsec <= 96 &&
             fseek(f, dos.e_lfanew + (long)offsetof(IMAGE_NT_HEADERS32, OptionalHeader) +
                          nt.FileHeader.SizeOfOptionalHeader, SEEK_SET) == 0 &&
             fread(sec, sizeof(sec[0]), (size_t)nsec, f) == (size_t)nsec;
    }
    const DWORD base = nt.OptionalHeader.ImageBase;
    DWORD rows[wc::kClassCount] = {};
    unsigned char t[wc::kClassCount][wc::kTechCount] = {};
    ok = ok && ReadPeBytes(f, base, sec, nsec, kMaxLevelTableVa, rows, sizeof(rows));
    for (int c = 0; ok && c < wc::kClassCount; c++)
        ok = ReadPeBytes(f, base, sec, nsec, rows[c], t[c], wc::kTechCount);
    fclose(f);
    for (int c = 0; ok && c < wc::kClassCount; c++)
        for (int i = 0; ok && i < wc::kTechCount; i++)
            ok = t[c][i] == wc::kCannotLearn || t[c][i] <= 0x1D;
    if (ok)
        memcpy(out, t, sizeof(t));
    return ok;
}

// Fill g_w_levels once, and say where it came from.
void WheelReadClassTable() {
    if (g_w_levels_tried)
        return;
    g_w_levels_tried = true;
    memcpy(g_w_levels, wc::kMaxLevels, sizeof(g_w_levels));
    char folder[MAX_PATH], exe[MAX_PATH + 16];
    IniFolder(folder, sizeof(folder));
    snprintf(exe, sizeof(exe), "%s%sPsobb.exe", folder, folder[0] ? "\\" : "");
    const char* why = "";
    if (ReadClassTable(exe, g_w_levels, &why))
        snprintf(g_w_levels_note, sizeof(g_w_levels_note),
                 "Spell wheel class table: read from Psobb.exe%s.",
                 memcmp(g_w_levels, wc::kMaxLevels, sizeof(g_w_levels)) == 0
                     ? " (the same as the built-in copy)"
                     : " - it differs from the built-in copy, so the lists follow this game's classes");
    else
        snprintf(g_w_levels_note, sizeof(g_w_levels_note), "Spell wheel class table: built in (%s).",
                 why);
}

bool WheelKnownClass(int cls) { return cls >= 0 && cls < wc::kClassCount; }

// The class's row for the lists and the fill. Androids learn no
// techniques whatever the table says: their wheel holds traps.
const unsigned char* WheelLevels(int cls) {
    static unsigned char none[wc::kTechCount];
    if (WheelKnownClass(cls) && !wc::IsAndroid(cls))
        return g_w_levels[cls];
    memset(none, wc::kCannotLearn, sizeof(none));
    return none;
}

// A character whose class is not known (a hand-written block for one the
// game has not listed) can hold anything.
bool WheelCanUse(int cls, wc::Entry e) {
    return !WheelKnownClass(cls) || wc::CanUse(cls, e, WheelLevels(cls));
}

WheelChar* WheelCur() {
    return g_w_char >= 0 && g_w_char < (int)g_w_chars.size() ? &g_w_chars[g_w_char] : nullptr;
}
int WheelCurClass() {
    const WheelChar* w = WheelCur();
    return w != nullptr ? w->c.cls : -1;
}

// A segment list item's data: the entry it stands for.
LPARAM EntryData(wc::Entry e) { return ((LPARAM)e.kind << 8) | (LPARAM)e.index; }
wc::Entry DataEntry(LRESULT d) {
    wc::Entry e;
    e.kind = (wc::Kind)((d >> 8) & 0xFF);
    e.index = (int)(d & 0xFF);
    return wc::Clamped(e);
}

// A segment list's text for an entry the class shown cannot use, such as
// "Grants (cannot learn)"; the class is named in the list above.
void UnusableText(wc::Entry e, char* out, size_t cap) {
    snprintf(out, cap, "%s (cannot %s)", wc::NameOf(e),
             e.kind == wc::Kind::Technique ? "learn" : "use");
}

std::wstring Widen(const std::string& utf8) {
    wchar_t w[256];
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), w, 256);
    return std::wstring(w, n > 0 ? (size_t)n : 0);
}

// The character list is a Unicode control, so a name shows in any script.
HWND MakeDropListW(HWND parent, int id, int x, int y, int w) {
    HWND c = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                             CBS_DROPDOWNLIST, S(x), S(y), S(w), S(400), parent,
                             (HMENU)(INT_PTR)id, nullptr, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    return c;
}

// The character list's text for a character: its name, class and level,
// the account's guild card number, and how many pages it has. A character
// the game has not listed (a hand-written block) has no name to show and is
// told apart by its slot.
std::wstring WheelCharText(int i) {
    const WheelChar& w = g_w_chars[i];
    const char* cls = WheelKnownClass(w.c.cls) ? wc::kClasses[w.c.cls].name : "class not known";
    wchar_t who[160], level[24] = L"", card[40], pages[32];
    if (w.level > 0)
        swprintf_s(level, L", Lv %d", w.level);
    if (w.c.name.empty())
        swprintf_s(who, L"(no name, slot %d) (%hs%ls)", w.c.slot + 1, cls, level);
    else
        swprintf_s(who, L"%ls (%hs%ls)", Widen(w.c.name).c_str(), cls, level);
    swprintf_s(card, L" - GC %u", w.c.guild_card);
    const int n = w.c.layout.pages;
    if (n == 0)
        swprintf_s(pages, L" - not set up");
    else
        swprintf_s(pages, L" - %d page%ls", n, n == 1 ? L"" : L"s");
    return std::wstring(who) + card + pages;
}

void WheelCharShow(int i) {
    SendMessageW(g_w_char_list, CB_DELETESTRING, (WPARAM)i, 0);
    SendMessageW(g_w_char_list, CB_INSERTSTRING, (WPARAM)i, (LPARAM)WheelCharText(i).c_str());
    SetSel(g_w_char_list, g_w_char);
}

// One segment's list for the character shown: (empty), then what its class
// can use in the game's order. An entry it cannot use (a hand-edited ini)
// is added at the end, marked, so a Save keeps it.
void WheelFillSegment(int s, wc::Entry cur) {
    const HWND c = g_w_seg[s];
    const int cls = WheelCurClass();
    cur = wc::Clamped(cur);
    SendMessageA(c, CB_RESETCONTENT, 0, 0);
    auto add = [c](const char* text, wc::Entry e) {
        const LRESULT i = SendMessageA(c, CB_ADDSTRING, 0, (LPARAM)text);
        SendMessageA(c, CB_SETITEMDATA, (WPARAM)i, EntryData(e));
    };
    add(wc::kEmptyName, wc::Entry());
    for (int t = 0; t < wc::kTrapCount; t++)
        if (WheelCanUse(cls, wc::MakeTrap(t)))
            add(wc::kTraps[t].name, wc::MakeTrap(t));
    for (int id = 0; id < wc::kTechCount; id++)
        if (WheelCanUse(cls, wc::MakeTechnique(id)))
            add(wc::kTechs[id].name, wc::MakeTechnique(id));
    if (!WheelCanUse(cls, cur)) {
        char text[96];
        UnusableText(cur, text, sizeof(text));
        add(text, cur);
    }
    const int n = (int)SendMessageA(c, CB_GETCOUNT, 0, 0);
    for (int i = 0; i < n; i++)
        if (SendMessageA(c, CB_GETITEMDATA, (WPARAM)i, 0) == EntryData(cur))
            SetSel(c, i);
}

// Shows the character and page selected: the eight lists, the page counter,
// which buttons apply, and the character's text in the list. With no
// character known yet everything about a wheel is greyed out.
void WheelRefresh() {
    WheelChar* w = WheelCur();
    const bool have = w != nullptr;
    static const wc::Layout none;
    const wc::Layout& lay = have ? w->c.layout : none;
    int shown = 0;
    if (have) {
        if (w->shown > lay.pages - 1) w->shown = lay.pages - 1;
        if (w->shown < 0) w->shown = 0;
        shown = w->shown;
    }
    const bool any = lay.pages > 0;
    for (int s = 0; s < wc::kSegments; s++) {
        WheelFillSegment(s, any ? lay.page[shown].seg[s] : wc::Entry());
        EnableWindow(g_w_seg[s], any);
    }
    char counter[64];
    if (!have)
        snprintf(counter, sizeof(counter), "No characters yet");
    else if (any)
        snprintf(counter, sizeof(counter), "Page %d of %d", shown + 1, lay.pages);
    else
        snprintf(counter, sizeof(counter), "No pages - Add page, or Fill");
    SetWindowTextA(g_w_counter, counter);
    static int intro_shown = -1;
    if (intro_shown != (have ? 1 : 0)) {
        intro_shown = have ? 1 : 0;
        SetWindowTextA(g_w_intro, have ? kWheelIntro : kWheelIntroEmpty);
    }
    const HWND focus = GetFocus();
    EnableWindow(g_w_char_list, have);
    EnableWindow(g_w_fill, have && WheelKnownClass(w->c.cls));
    EnableWindow(g_w_prev, any && shown > 0);
    EnableWindow(g_w_next, any && shown < lay.pages - 1);
    EnableWindow(g_w_add, have && lay.pages < wc::kMaxPages);
    EnableWindow(g_w_remove, any);
    EnableWindow(g_w_clear, any);
    // A button that just greyed out loses the focus to its neighbour, so
    // the keyboard keeps working.
    if (focus != nullptr && !IsWindowEnabled(focus)) {
        HWND to = g_w_char_list;
        if (focus == g_w_prev && IsWindowEnabled(g_w_next)) to = g_w_next;
        else if (focus == g_w_next && IsWindowEnabled(g_w_prev)) to = g_w_prev;
        else if (focus == g_w_add || focus == g_w_remove || focus == g_w_clear) to = g_w_add;
        if (!IsWindowEnabled(to)) to = g_w_char_list;
        SetFocus(IsWindowEnabled(to) ? to : g_w_knob[0]);
    }
    if (have)
        WheelCharShow(g_w_char);
}

void WheelRefreshAll() {
    SendMessageW(g_w_char_list, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < (int)g_w_chars.size(); i++)
        SendMessageW(g_w_char_list, CB_ADDSTRING, 0, (LPARAM)WheelCharText(i).c_str());
    if (g_w_char >= (int)g_w_chars.size()) g_w_char = (int)g_w_chars.size() - 1;
    if (g_w_char < 0) g_w_char = 0;
    SetSel(g_w_char_list, g_w_chars.empty() ? -1 : g_w_char);
    WheelRefresh();
}

// Lists, in the log, every entry a character's class cannot use; they are
// kept.
void WheelNoteUnusable() {
    for (const WheelChar& w : g_w_chars) {
        const wc::Layout& lay = w.c.layout;
        const std::string prefix = wc::CharPrefix(w.c.guild_card, w.c.slot);
        for (int k = 0; k < lay.pages; k++)
            for (int s = 0; s < wc::kSegments; s++) {
                const wc::Entry e = lay.page[k].seg[s];
                if (WheelCanUse(w.c.cls, e))
                    continue;
                char line[240];
                snprintf(line, sizeof(line), "Spell wheel: %s at %s is %s, which %s cannot %s - kept "
                         "as it is.", wc::PageKey(prefix, k + 1).c_str(), wc::kCompass[s],
                         wc::NameOf(e), wc::kClasses[w.c.cls].name,
                         e.kind == wc::Kind::Technique ? "learn" : "use");
                AppendLog(line);
            }
    }
}

int WheelCharsSetUp() {
    int n = 0;
    for (const WheelChar& w : g_w_chars)
        if (w.c.layout.pages > 0) n++;
    return n;
}

// The [wheel] lines that are pages (<prefix>.<field>) in `section` text as
// GetPrivateProfileSectionA returns it, in file order.
std::vector<wc::KeyValue> PageLines(const char* section, DWORD n) {
    std::vector<wc::KeyValue> out;
    for (const char* p = section; n > 0 && *p != '\0'; p += strlen(p) + 1) {
        const std::string line = wc::Trim(p);
        if (line.empty() || line[0] == ';' || line[0] == '#')
            continue;
        wc::KeyValue kv;
        if (wc::SplitLine(line, kv) && wc::IsLayoutKey(kv.key))
            out.push_back(kv);
    }
    return out;
}

void RosterPath(char* out, size_t cap) {
    char folder[MAX_PATH];
    IniFolder(folder, sizeof(folder));
    snprintf(out, cap, "%s%s%s", folder, folder[0] ? "\\" : "", wc::kRosterFile);
}

FILETIME RosterTime() {
    char path[MAX_PATH + 32];
    RosterPath(path, sizeof(path));
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad))
        return FILETIME{};
    return fad.ftLastWriteTime;
}

// Brings in the characters the game has listed (the characters file): a
// new one joins the list with no pages, a known one takes the file's name,
// class and level. The list stays sorted and the character shown stays
// shown. Returns how many joined.
int WheelMergeRoster() {
    g_w_roster_time = RosterTime();
    char path[MAX_PATH + 32];
    RosterPath(path, sizeof(path));
    static char names[32768];
    names[0] = names[1] = '\0';
    GetPrivateProfileSectionNamesA(names, sizeof(names), path);
    const WheelChar* cur = WheelCur();
    const unsigned cur_card = cur != nullptr ? cur->c.guild_card : 0;
    const int cur_slot = cur != nullptr ? cur->c.slot : -1;
    int added = 0;
    for (const char* p = names; *p != '\0'; p += strlen(p) + 1) {
        unsigned card = 0;
        int slot = 0;
        if (!wc::ParseCharPrefix(p, card, slot))
            continue;
        char name[128], cls_key[32];
        GetPrivateProfileStringA(p, wc::kRosterName, "", name, sizeof(name), path);
        GetPrivateProfileStringA(p, wc::kRosterClass, "", cls_key, sizeof(cls_key), path);
        const int level = (int)GetPrivateProfileIntA(p, wc::kRosterLevel, 0, path);
        const int cls = wc::FindClass(cls_key);
        WheelChar* w = nullptr;
        for (WheelChar& o : g_w_chars)
            if (o.c.guild_card == card && o.c.slot == slot)
                w = &o;
        if (w == nullptr) {
            WheelChar fresh;
            fresh.c.guild_card = card;
            fresh.c.slot = slot;
            g_w_chars.push_back(fresh);
            w = &g_w_chars.back();
            added++;
        }
        if (name[0] != '\0')
            w->c.name = name;
        if (cls >= 0) {
            if (w->c.cls >= 0 && w->c.cls != cls && w->c.layout.pages > 0) {
                char line[240];
                snprintf(line, sizeof(line), "Spell wheel: slot %d now holds a %s; the wheel saved "
                         "for it was a %s's. It is shown as it is - Save keeps it for the new "
                         "character.", slot + 1, wc::kClasses[cls].name, wc::kClasses[w->c.cls].name);
                AppendLog(line);
            }
            w->c.cls = cls;
        }
        w->level = level > 0 && level <= 200 ? level : 0;
    }
    for (size_t i = 1; i < g_w_chars.size(); i++)   // few entries: an insertion sort
        for (size_t j = i; j > 0; j--) {
            const wc::CharLayout& a = g_w_chars[j - 1].c;
            const wc::CharLayout& b = g_w_chars[j].c;
            if (a.guild_card < b.guild_card || (a.guild_card == b.guild_card && a.slot <= b.slot))
                break;
            std::swap(g_w_chars[j - 1], g_w_chars[j]);
        }
    g_w_char = 0;
    for (int i = 0; i < (int)g_w_chars.size(); i++)
        if (g_w_chars[i].c.guild_card == cur_card && g_w_chars[i].c.slot == cur_slot)
            g_w_char = i;
    return added;
}

// The window came to the front: characters the game has listed since the
// last look join the list. Nothing edited here is touched.
void WheelRosterCheck() {
    const FILETIME now = RosterTime();
    if (CompareFileTime(&now, &g_w_roster_time) == 0)
        return;
    const int added = WheelMergeRoster();
    WheelRefreshAll();
    if (added > 0) {
        char line[120];
        snprintf(line, sizeof(line), "Spell wheel: %d new character(s) listed by the game.", added);
        AppendLog(line);
    }
}

void WheelLoad(bool announce) {
    if (announce) ClearLog();
    WheelReadClassTable();
    for (int i = 0; i < kWheelKnobCount; i++) {
        char v[64];
        ReadIniValue(kWheelKnobs[i], v, sizeof(v));
        KnobShow(kWheelKnobs[i], g_w_knob[i], v);
    }
    // The pages as the game reads them: psobbvr.ini's lines, then the
    // defaults file's for keys psobbvr.ini leaves out.
    static char buf[32768];
    const DWORD n = settings::GetSection("wheel", buf, sizeof(buf), g_ini_path);
    std::vector<std::string> warnings;
    wc::Layouts parsed;
    wc::ParseLayouts(PageLines(buf, n), parsed, warnings);
    const WheelChar* cur = WheelCur();
    const unsigned cur_card = cur != nullptr ? cur->c.guild_card : 0;
    const int cur_slot = cur != nullptr ? cur->c.slot : -1;
    g_w_chars.clear();
    g_w_char = 0;
    for (const wc::CharLayout& c : parsed.chars) {
        WheelChar w;
        w.c = c;
        if (c.guild_card == cur_card && c.slot == cur_slot)
            g_w_char = (int)g_w_chars.size();
        g_w_chars.push_back(w);
    }
    AppendLog(g_w_levels_note);
    WheelMergeRoster();
    WheelRefreshAll();
    for (const std::string& w : warnings)
        AppendLog(("Spell wheel: " + w).c_str());
    WheelNoteUnusable();
    char status[MAX_PATH + 100];
    if (g_w_chars.empty())
        snprintf(status, sizeof(status), "%s  -  spell wheel loaded: no characters yet (enter the "
                 "world with one once).", g_ini_path);
    else
        snprintf(status, sizeof(status), "%s  -  spell wheel loaded: %d character(s), %d set up.",
                 g_ini_path, (int)g_w_chars.size(), WheelCharsSetUp());
    SetStatus(status);
    if (announce)
        AppendLog("Loaded the ini's [wheel] section (each character's wheel as the game reads it) "
                  "and the characters the game has listed.");
}

// psobbvr.ini's page lines become exactly SerializeLayouts' lines. When
// they differ, every old one is removed and the new ones are written in
// list order (WritePrivateProfileStringA takes a value of any length).
bool WheelWritePages(int& written, int& removed) {
    written = removed = 0;
    static char buf[32768];
    buf[0] = buf[1] = '\0';
    const DWORD n = GetPrivateProfileSectionA("wheel", buf, sizeof(buf), g_ini_path);
    const std::vector<wc::KeyValue> old = PageLines(buf, n);
    wc::Layouts all;
    for (const WheelChar& w : g_w_chars)
        all.chars.push_back(w.c);
    const std::vector<wc::KeyValue> now = wc::SerializeLayouts(all);
    bool same = old.size() == now.size();
    for (size_t i = 0; same && i < now.size(); i++)
        same = wc::SameKey(old[i].key, now[i].key.c_str()) && old[i].value == now[i].value;
    if (same)
        return true;
    for (const wc::KeyValue& kv : old) {
        if (!WritePrivateProfileStringA("wheel", kv.key.c_str(), nullptr, g_ini_path))
            return false;
        bool kept = false;
        for (const wc::KeyValue& k2 : now)
            kept = kept || wc::SameKey(kv.key, k2.key.c_str());
        if (!kept) removed++;
    }
    for (const wc::KeyValue& kv : now) {
        if (!WritePrivateProfileStringA("wheel", kv.key.c_str(), kv.value.c_str(), g_ini_path))
            return false;
        written++;
    }
    return true;
}

void WheelSave() {
    ClearLog();
    // Validate the switches first; nothing is written if any is bad.
    char values[kWheelKnobCount][64];
    bool ok = true;
    for (int i = 0; i < kWheelKnobCount; i++) {
        char err[200];
        if (!KnobCollect(kWheelKnobs[i], g_w_knob[i], values[i], sizeof(values[i]), err, sizeof(err))) {
            AppendLog(err);
            ok = false;
        }
    }
    if (!ok) {
        AppendLog("Nothing saved - fix the value(s) above first.");
        SetStatus("Not saved: a value is out of range.");
        return;
    }
    if (!settings::EnsureUserFile(g_ini_path)) {
        char msg[400];
        snprintf(msg, sizeof(msg), "Could not create %s (error %lu). Is the folder read-only?",
                 g_ini_path, GetLastError());
        MessageBoxA(g_main, msg, "PSOBB VR Options", MB_ICONERROR);
        return;
    }
    int changed = 0;
    bool wrote = true;
    for (int i = 0; wrote && i < kWheelKnobCount; i++) {
        const Knob& k = kWheelKnobs[i];
        char cur[64], def[64];
        ReadIniValue(k, cur, sizeof(cur));
        KnobDefault(k, def, sizeof(def));
        // A switch at its default leaves psobbvr.ini, so it follows later
        // releases again.
        const bool at_default = settings::SameValue(values[i], def);
        wrote = WriteUserValue(k.section, k.key, at_default ? nullptr : values[i]);
        if (wrote && !settings::SameValue(cur, values[i])) {
            char line[200];
            snprintf(line, sizeof(line), "%s: %s -> %s%s", k.label, cur, values[i],
                     at_default ? " (the default)" : "");
            AppendLog(line);
            changed++;
        }
    }
    int written = 0, removed = 0;
    if (!wrote || !WheelWritePages(written, removed)) {
        char msg[400];
        snprintf(msg, sizeof(msg), "Could not write %s (error %lu). Is the file read-only?",
                 g_ini_path, GetLastError());
        MessageBoxA(g_main, msg, "PSOBB VR Options", MB_ICONERROR);
        return;
    }
    char rest[4] = "";
    if (GetPrivateProfileSectionA("wheel", rest, sizeof(rest), g_ini_path) == 0)
        WritePrivateProfileStringA("wheel", nullptr, nullptr, g_ini_path);
    char line[400];
    const int set_up = WheelCharsSetUp();
    if (changed == 0 && written == 0 && removed == 0)
        snprintf(line, sizeof(line), "Nothing changed - psobbvr.ini already holds this wheel "
                 "(%d character(s) set up).", set_up);
    else if (written == 0 && removed == 0)
        snprintf(line, sizeof(line), "Saved: %d setting(s) changed, the pages unchanged (%d "
                 "character(s) set up). A running game picks this up within about a second.",
                 changed, set_up);
    else
        snprintf(line, sizeof(line), "Saved: %d line(s) written for %d character(s), %d old line(s) "
                 "removed, %d setting(s) changed. A running game picks this up within about a second.",
                 written, set_up, removed, changed);
    AppendLog(line);
    SetStatus(line);
}

void WheelDefaults() {
    for (int i = 0; i < kWheelKnobCount; i++) {
        char def[64];
        KnobDefault(kWheelKnobs[i], def, sizeof(def));
        KnobShow(kWheelKnobs[i], g_w_knob[i], def);
    }
    for (WheelChar& w : g_w_chars) {
        w.c.layout = wc::Layout();
        w.shown = 0;
    }
    WheelRefreshAll();
    ClearLog();
    AppendLog("Defaults restored in the editor: the wheel's settings, and every character's wheel "
              "emptied - not saved yet.");
}

void WheelFill() {
    WheelChar* w = WheelCur();
    if (w == nullptr || !WheelKnownClass(w->c.cls))
        return;
    const int cls = w->c.cls;
    w->c.layout = wc::FillLearnable(WheelLevels(cls));
    w->shown = 0;
    WheelRefresh();
    const int n = w->c.layout.pages;
    char line[200];
    // "...with what a HUmar can learn" / "...with the traps a HUcast can use".
    snprintf(line, sizeof(line), "The wheel filled with %s%s can %s: %d page%s - not saved yet.",
             wc::IsAndroid(cls) ? "the traps a " : "what a ", wc::kClasses[cls].name,
             wc::IsAndroid(cls) ? "use" : "learn", n, n == 1 ? "" : "s");
    AppendLog(line);
}

// Add page / Remove this page / Clear this page.
void WheelAddPage() {
    WheelChar* w = WheelCur();
    if (w == nullptr || w->c.layout.pages >= wc::kMaxPages)
        return;
    wc::Layout& lay = w->c.layout;
    lay.page[lay.pages] = wc::Page();
    lay.pages++;
    w->shown = lay.pages - 1;
    WheelRefresh();
}

void WheelRemovePage() {
    WheelChar* w = WheelCur();
    if (w == nullptr)
        return;
    wc::Layout& lay = w->c.layout;
    const int k = w->shown;
    if (lay.pages <= 0 || k < 0 || k >= lay.pages)
        return;
    for (int i = k; i < lay.pages - 1; i++)
        lay.page[i] = lay.page[i + 1];
    lay.pages--;
    lay.page[lay.pages] = wc::Page();
    WheelRefresh();
}

void WheelClearPage() {
    WheelChar* w = WheelCur();
    if (w == nullptr || w->shown < 0 || w->shown >= w->c.layout.pages)
        return;
    w->c.layout.page[w->shown] = wc::Page();
    WheelRefresh();
}

void WheelSegmentPicked(int s) {
    WheelChar* w = WheelCur();
    const int i = Sel(g_w_seg[s]);
    if (w == nullptr || w->shown < 0 || w->shown >= w->c.layout.pages || i < 0)
        return;
    w->c.layout.page[w->shown].seg[s] =
        DataEntry(SendMessageA(g_w_seg[s], CB_GETITEMDATA, (WPARAM)i, 0));
}

void WheelShowPage(int delta) {
    WheelChar* w = WheelCur();
    if (w == nullptr)
        return;
    w->shown += delta;
    WheelRefresh();
}

// The wheel page's WM_COMMAND notifications; focus on a control puts what
// it does in the status line.
void WheelCommand(int id, int code) {
    const bool focus = code == EN_SETFOCUS || code == CBN_SETFOCUS || code == BN_SETFOCUS;
    if (id == ID_W_CHAR) {
        if (code == CBN_SELCHANGE && Sel(g_w_char_list) >= 0) {
            g_w_char = Sel(g_w_char_list);
            WheelRefresh();
        } else if (focus) {
            SetStatus("The character whose wheel is shown. Each character has its own wheel; Save "
                      "writes them all.");
        }
        return;
    }
    if (id >= ID_W_SEG_FIRST && id < ID_W_SEG_FIRST + wc::kSegments) {
        const int s = id - ID_W_SEG_FIRST;
        if (code == CBN_SELCHANGE) {
            WheelSegmentPicked(s);
        } else if (focus) {
            char line[200];
            snprintf(line, sizeof(line), "The %s segment, at the %s of the ring, on the page shown. "
                     "(empty) leaves it blank.", wc::kCompass[s], kSegWhere[s]);
            SetStatus(line);
        }
        return;
    }
    if (id >= ID_W_KNOB_FIRST && id < ID_W_KNOB_FIRST + kWheelKnobCount) {
        if (focus) {
            const Knob& k = kWheelKnobs[id - ID_W_KNOB_FIRST];
            char line[400];
            snprintf(line, sizeof(line), "%s  (ini: [wheel] %s)", k.desc, k.key);
            SetStatus(line);
        }
        return;
    }
    if (code != BN_CLICKED)
        return;
    switch (id) {
    case ID_W_FILL: WheelFill(); break;
    case ID_W_PREV: WheelShowPage(-1); break;
    case ID_W_NEXT: WheelShowPage(+1); break;
    case ID_W_ADD: WheelAddPage(); break;
    case ID_W_REMOVE: WheelRemovePage(); break;
    case ID_W_CLEAR: WheelClearPage(); break;
    }
}

int BuildWheelPage(HWND page) {
    int y = MARGIN;
    g_w_intro = MakeLabel(page, kWheelIntro, MARGIN, y, PAGE_W - 2 * MARGIN, 36, g_font);
    y += 46;
    constexpr int CHAR_LBL = 68, CHAR_W = 380;
    MakeLabel(page, "Character", MARGIN, y + 4, CHAR_LBL, 18, g_font);
    g_w_char_list = MakeDropListW(page, ID_W_CHAR, MARGIN + CHAR_LBL, y + 1, CHAR_W);
    g_w_fill = MakeButton(page, "Fill with what this class can learn", ID_W_FILL,
                          MARGIN + CHAR_LBL + CHAR_W + 12, y, 250, 26);
    y += 46;
    // The eight segments as a compass, with the page counter and Prev /
    // Next at the hub; columns centred on the page.
    constexpr int SEG_LBL = 26, SEG_W = 190, CELL = SEG_LBL + 6 + SEG_W, GAP = 34;
    const int x0 = (PAGE_W - (3 * CELL + 2 * GAP)) / 2;
    const int col_x[3] = {x0, x0 + CELL + GAP, x0 + 2 * (CELL + GAP)};
    const int row_y[3] = {y, y + 56, y + 124};
    for (int s = 0; s < wc::kSegments; s++) {
        const int x = col_x[kSegCol[s]], yy = row_y[kSegRow[s]];
        MakeLabel(page, wc::kCompass[s], x, yy + 4, SEG_LBL, 18, g_font_bold, SS_RIGHT);
        g_w_seg[s] = MakeDropList(page, ID_W_SEG_FIRST + s, x + SEG_LBL + 6, yy, SEG_W, nullptr, 0);
    }
    const int hub = col_x[1] + SEG_LBL + 6 + SEG_W / 2;   // under the N and S lists' centres
    g_w_counter = MakeLabel(page, "", hub - 120, row_y[1] + 4, 240, 18, g_font_bold, SS_CENTER);
    g_w_prev = MakeButton(page, "< Prev", ID_W_PREV, hub - 84, row_y[1] + 30, 80, 24);
    g_w_next = MakeButton(page, "Next >", ID_W_NEXT, hub + 4, row_y[1] + 30, 80, 24);
    y = row_y[2] + 42;
    g_w_add = MakeButton(page, "Add page", ID_W_ADD, hub - 204, y, 120, 26);
    g_w_remove = MakeButton(page, "Remove this page", ID_W_REMOVE, hub - 76, y, 152, 26);
    g_w_clear = MakeButton(page, "Clear this page", ID_W_CLEAR, hub + 84, y, 120, 26);
    y += 44;
    // The switches: two columns, as on the VR page.
    MakeLabel(page, "Wheel settings", MARGIN, y + 4, 300, 18, g_font_bold);
    y += 26;
    const int COL_W = (PAGE_W - 2 * MARGIN) / 2;
    constexpr int kKnobCol[kWheelKnobCount] = {0, 1, 0, 1, 0};
    constexpr int kKnobRow[kWheelKnobCount] = {0, 0, 1, 1, 2};
    int rows = 0;
    for (int i = 0; i < kWheelKnobCount; i++) {
        HWND label_ctl = nullptr;
        g_w_knob[i] = MakeKnob(page, kWheelKnobs[i], ID_W_KNOB_FIRST + i, MARGIN + kKnobCol[i] * COL_W,
                               y + kKnobRow[i] * KNOB_ROW, COL_W, &label_ctl);
        if (kKnobRow[i] + 1 > rows) rows = kKnobRow[i] + 1;
    }
    y += rows * KNOB_ROW;
    return y + MARGIN;
}

// --------------------------------------------------------- page plumbing

// Children send WM_COMMAND to the page window; forward to the main window.
// A mouse-down anywhere but on the quick_menu combo (its text box, its
// arrow) closes the note - the page and the main window see every
// child's click through WM_PARENTNOTIFY, their own background clicks
// directly. Focus does not move for a click on a label or blank space,
// so the kill-focus path alone would leave the note up.
void NoteOnClick() {
    if (g_note_up < 0)
        return;
    POINT pt;
    GetCursorPos(&pt);
    const HWND hit = WindowFromPoint(pt);
    const HWND combo = g_notes[g_note_up].combo;
    if (hit == combo || (hit && GetParent(hit) == combo))
        return;
    ShowNote(g_note_up, false);
}

bool IsMouseDownNotify(UINT msg, WPARAM wp) {
    if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN ||
        msg == WM_NCLBUTTONDOWN)
        return true;
    if (msg == WM_PARENTNOTIFY) {
        const UINT ev = LOWORD(wp);
        return ev == WM_LBUTTONDOWN || ev == WM_RBUTTONDOWN || ev == WM_MBUTTONDOWN;
    }
    return false;
}

int PageIndexOf(HWND wnd) {
    for (int i = 0; i < PAGE_COUNT; i++) if (g_page[i] == wnd) return i;
    return -1;
}

// Scroll a page to pos (clamped), moving its children with it.
void ScrollPageTo(int i, int pos) {
    const int max_pos = g_page_content[i] - g_page_view;
    if (pos > max_pos) pos = max_pos;
    if (pos < 0) pos = 0;
    const int delta = g_page_scroll[i] - pos;
    if (delta == 0) return;
    g_page_scroll[i] = pos;
    if (g_note_up >= 0) ShowNote(g_note_up, false);
    ScrollWindowEx(g_page[i], 0, delta, nullptr, nullptr, nullptr, nullptr,
                   SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
    SetScrollPos(g_page[i], SB_VERT, pos, TRUE);
}

void OnPageScroll(int i, WPARAM wp) {
    const int line = S(26);
    int pos = g_page_scroll[i];
    switch (LOWORD(wp)) {
    case SB_LINEUP: pos -= line; break;
    case SB_LINEDOWN: pos += line; break;
    case SB_PAGEUP: pos -= g_page_view - line; break;
    case SB_PAGEDOWN: pos += g_page_view - line; break;
    case SB_THUMBTRACK:
    case SB_THUMBPOSITION: {
        SCROLLINFO si = {sizeof(si), SIF_TRACKPOS};
        GetScrollInfo(g_page[i], SB_VERT, &si);
        pos = si.nTrackPos;
        break;
    }
    case SB_TOP: pos = 0; break;
    case SB_BOTTOM: pos = g_page_content[i]; break;
    default: return;
    }
    ScrollPageTo(i, pos);
}

LRESULT CALLBACK PageProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (IsMouseDownNotify(msg, wp))
        NoteOnClick();
    switch (msg) {
    case WM_VSCROLL: {
        const int i = PageIndexOf(wnd);
        if (i >= 0) OnPageScroll(i, wp);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        const int i = PageIndexOf(wnd);
        if (i >= 0 && g_page_content[i] > g_page_view)
            ScrollPageTo(i, g_page_scroll[i] - GET_WHEEL_DELTA_WPARAM(wp) * S(26) * 3 / WHEEL_DELTA);
        return 0;
    }
    case WM_COMMAND: {
        // Combo notes: up while a noted combo has the focus (a click on
        // the text box or the arrow), gone when the focus leaves.
        const int n = NoteIndexOf((HWND)lp);
        if (n >= 0) {
            if (HIWORD(wp) == CBN_SETFOCUS)
                ShowNote(n, true);
            else if (HIWORD(wp) == CBN_KILLFOCUS)
                ShowNote(n, false);
        }
        return SendMessageA(GetParent(wnd), msg, wp, lp);
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    }
    return DefWindowProcA(wnd, msg, wp, lp);
}

// Switching tabs only shows the page - unsaved edits on every page stay
// put until Save or Reload.
void ShowPage(int idx) {
    g_page_index = idx;
    for (int i = 0; i < PAGE_COUNT; i++) ShowWindow(g_page[i], i == idx ? SW_SHOW : SW_HIDE);
    EnableWindow(GetDlgItem(g_main, ID_CHECK), idx == PAGE_BINDINGS);
    EnableWindow(GetDlgItem(g_main, ID_OPENINI), idx != PAGE_GAME);
    switch (idx) {
    case PAGE_BINDINGS:
        SetStatus("Controller bindings - Save writes the ini's [bindings] section; the running game reloads it within a second.");
        break;
    case PAGE_GAME:
        SetStatus("Game options - Save writes the mod's registry key; the game reads it at launch.");
        break;
    case PAGE_VR:
        SetStatus("VR settings - Save writes psobbvr.ini; changes take effect the next time the game starts.");
        break;
    case PAGE_WHEEL:
        SetStatus("Spell wheel - Save writes the ini's [wheel] section; the running game reloads it within a second.");
        break;
    }
}

void LoadAllPages() {
    BindingsLoad(false);
    GameLoad(false);
    VrLoad(false);
    ClearLog();
    AppendLog("Loaded: controller bindings, VR settings and the spell wheel from psobbvr.ini and "
              "psobbvr-defaults.ini, game options from the registry.");
    WheelLoad(false);   // adds its own notes to the log
    if (g_tidy_note[0] != '\0') {
        AppendLog(g_tidy_note);
        g_tidy_note[0] = '\0';
    }
}

// ------------------------------------------------------------ DPI + layout

// Per-monitor DPI helpers, looked up at run time (Windows 10 1607+ for
// the ...ForDpi functions); the fallbacks use the system DPI.
template <typename Fn> Fn User32(const char* name) {
    return reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleA("user32.dll"), name));
}

void EnableDpiAwareness() {
    using SetCtxFn = BOOL(WINAPI*)(HANDLE);
    const auto set_ctx = User32<SetCtxFn>("SetProcessDpiAwarenessContext");
    // (HANDLE)-4 = DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2.
    if (set_ctx == nullptr || !set_ctx(reinterpret_cast<HANDLE>(-4)))
        SetProcessDPIAware();
}

int SystemDpi() {
    using Fn = UINT(WINAPI*)();
    if (const auto fn = User32<Fn>("GetDpiForSystem")) return (int)fn();
    HDC dc = GetDC(nullptr);
    const int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(nullptr, dc);
    return dpi;
}

int WindowDpi(HWND wnd) {
    using Fn = UINT(WINAPI*)(HWND);
    if (const auto fn = User32<Fn>("GetDpiForWindow")) return (int)fn(wnd);
    return SystemDpi();
}

int ScrollBarWidth() {
    using Fn = int(WINAPI*)(int, UINT);
    if (const auto fn = User32<Fn>("GetSystemMetricsForDpi")) return fn(SM_CXVSCROLL, (UINT)g_dpi);
    return MulDiv(GetSystemMetrics(SM_CXVSCROLL), g_dpi, SystemDpi());
}

// Outer window size for a client size, at the window's DPI.
SIZE OuterSize(int client_w, int client_h) {
    RECT r = {0, 0, client_w, client_h};
    const DWORD style = (DWORD)GetWindowLong(g_main, GWL_STYLE);
    using Fn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    if (const auto fn = User32<Fn>("AdjustWindowRectExForDpi")) fn(&r, style, FALSE, 0, (UINT)g_dpi);
    else AdjustWindowRect(&r, style, FALSE);
    return SIZE{r.right - r.left, r.bottom - r.top};
}

// The message font at the current DPI, plus bold and monospace variants.
void MakeFonts() {
    NONCLIENTMETRICSA ncm = {sizeof(ncm)};
    SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    LOGFONTA lf = ncm.lfMessageFont;
    lf.lfHeight = MulDiv(lf.lfHeight, g_dpi, SystemDpi());
    g_font = CreateFontIndirectA(&lf);
    LOGFONTA bold = lf;
    bold.lfWeight = FW_BOLD;
    g_font_bold = CreateFontIndirectA(&bold);
    LOGFONTA mono = lf;
    strcpy_s(mono.lfFaceName, "Consolas");
    mono.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
    g_font_mono = CreateFontIndirectA(&mono);
}

bool g_ui_ready = false;

// Heights around the pages: the tab strip above; buttons, log and
// status line below.
int TopHeight() { return S(MARGIN + TAB_H + 4); }
int BelowHeight() { return S(6 + 34 + LOG_H + 6 + 40); }
int PageWidth() { return S(PAGE_W) + ScrollBarWidth(); }
int TallestPage() {
    int t = 0;
    for (int i = 0; i < PAGE_COUNT; i++) if (g_page_content[i] > t) t = g_page_content[i];
    return t;
}
// Client size that shows every page without scrolling.
SIZE FullClientSize() {
    return SIZE{PageWidth() + 2 * S(MARGIN), TopHeight() + TallestPage() + BelowHeight()};
}

struct ButtonSlot { int id, x, w; };
const ButtonSlot kButtons[] = {
    {ID_CHECK, MARGIN, 90}, {ID_SAVE, MARGIN + 98, 90}, {ID_RELOAD, MARGIN + 196, 100},
    {ID_DEFAULTS, MARGIN + 304, 130}, {ID_OPENINI, MARGIN + 442, 140},
};

// Positions everything for the current client height; a page taller
// than the space between the tabs and the buttons gets a scroll bar.
void Layout() {
    if (!g_ui_ready) return;
    RECT rc;
    GetClientRect(g_main, &rc);
    const int top = TopHeight();
    g_page_view = rc.bottom - top - BelowHeight();
    if (g_page_view < S(80)) g_page_view = S(80);
    const int page_w = PageWidth();
    SetWindowPos(g_tab, nullptr, S(MARGIN), S(MARGIN), page_w, S(TAB_H + 4), SWP_NOZORDER | SWP_NOACTIVATE);
    for (int i = 0; i < PAGE_COUNT; i++) {
        SetWindowPos(g_page[i], nullptr, S(MARGIN), top, page_w, g_page_view, SWP_NOZORDER | SWP_NOACTIVATE);
        ScrollPageTo(i, g_page_scroll[i]);   // re-clamp to the new height
        const bool scrolls = g_page_content[i] > g_page_view;
        if (scrolls) {
            SCROLLINFO si = {sizeof(si), SIF_RANGE | SIF_PAGE | SIF_POS};
            si.nMax = g_page_content[i] - 1;
            si.nPage = (UINT)g_page_view;
            si.nPos = g_page_scroll[i];
            SetScrollInfo(g_page[i], SB_VERT, &si, TRUE);
        }
        ShowScrollBar(g_page[i], SB_VERT, scrolls);
    }
    const int y = top + g_page_view + S(6);
    for (const ButtonSlot& b : kButtons)
        SetWindowPos(GetDlgItem(g_main, b.id), nullptr, S(b.x), y, S(b.w), S(26), SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(g_log, nullptr, S(MARGIN), y + S(34), page_w, S(LOG_H), SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(g_status, nullptr, S(MARGIN), y + S(34 + LOG_H + 6), S(PAGE_W), S(36),
                 SWP_NOZORDER | SWP_NOACTIVATE);
    InvalidateRect(g_main, nullptr, TRUE);
}

// Full size if it fits the monitor's work area, else as tall as it
// allows; kept inside the work area.
void FitToWorkArea() {
    const SIZE full = FullClientSize();
    SIZE outer = OuterSize(full.cx, full.cy);
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoA(MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& work = mi.rcWork;
    if (outer.cy > work.bottom - work.top) outer.cy = work.bottom - work.top;
    if (outer.cx > work.right - work.left) outer.cx = work.right - work.left;
    RECT wr;
    GetWindowRect(g_main, &wr);
    int x = wr.left, y = wr.top;
    if (x + outer.cx > work.right) x = work.right - outer.cx;
    if (y + outer.cy > work.bottom) y = work.bottom - outer.cy;
    if (x < work.left) x = work.left;
    if (y < work.top) y = work.top;
    SetWindowPos(g_main, nullptr, x, y, outer.cx, outer.cy, SWP_NOZORDER | SWP_NOACTIVATE);
    Layout();
}

void BuildUi(HWND wnd) {
    HINSTANCE inst = (HINSTANCE)GetWindowLongPtrA(wnd, GWLP_HINSTANCE);
    WNDCLASSA pc = {};
    pc.lpfnWndProc = PageProc;
    pc.hInstance = inst;
    pc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    pc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    pc.lpszClassName = "PsobbvrOptionsPage";
    RegisterClassA(&pc);

    g_tab = CreateWindowExA(0, WC_TABCONTROLA, "", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP,
                            0, 0, S(PAGE_W), S(TAB_H + 4), wnd, nullptr, inst, nullptr);
    SendMessageA(g_tab, WM_SETFONT, (WPARAM)g_font, TRUE);
    const char* names[PAGE_COUNT] = {"Game options", "VR settings", "Controller bindings", "Spell wheel"};
    for (int i = 0; i < PAGE_COUNT; i++) {
        TCITEMA it = {};
        it.mask = TCIF_TEXT;
        it.pszText = (LPSTR)names[i];
        SendMessageA(g_tab, TCM_INSERTITEMA, i, (LPARAM)&it);
    }
    for (int i = 0; i < PAGE_COUNT; i++) {
        g_page[i] = CreateWindowExA(0, "PsobbvrOptionsPage", "", WS_CHILD | WS_CLIPSIBLINGS,
                                    0, 0, S(PAGE_W), S(100), wnd, nullptr, inst, nullptr);
        const int h = i == PAGE_BINDINGS ? BuildBindingsPage(g_page[i])
                    : i == PAGE_GAME ? BuildGamePage(g_page[i])
                    : i == PAGE_VR ? BuildVrPage(g_page[i]) : BuildWheelPage(g_page[i]);
        g_page_content[i] = S(h);
    }
    MakeButton(wnd, "Check", ID_CHECK, 0, 0, 90, 26);
    MakeButton(wnd, "Save", ID_SAVE, 0, 0, 90, 26);
    MakeButton(wnd, "Reload", ID_RELOAD, 0, 0, 100, 26);
    MakeButton(wnd, "Restore defaults", ID_DEFAULTS, 0, 0, 130, 26);
    MakeButton(wnd, "Open ini in Notepad", ID_OPENINI, 0, 0, 140, 26);
    g_log = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "", WS_CHILD | WS_VISIBLE | WS_VSCROLL |
                            ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 0, 0, S(PAGE_W), S(LOG_H),
                            wnd, nullptr, nullptr, nullptr);
    SendMessageA(g_log, WM_SETFONT, (WPARAM)g_font_mono, TRUE);
    g_status = MakeLabel(wnd, "", 0, 0, PAGE_W, 36, g_font);
    g_ui_ready = true;
}

// Moved to a monitor with a different scale: scale every control's
// position, size and font, then lay out again.
struct RescaleCtx { int from, to; HFONT old_font, old_bold, old_mono; };

BOOL CALLBACK RescaleChild(HWND h, LPARAM lp) {
    const RescaleCtx& c = *reinterpret_cast<const RescaleCtx*>(lp);
    const HWND parent = GetParent(h);
    char cls[32];
    GetClassNameA(parent, cls, sizeof(cls));
    if (_stricmp(cls, "ComboBox") == 0)
        return TRUE;   // a combo box's own edit field follows the combo
    RECT r;
    GetWindowRect(h, &r);
    int height = r.bottom - r.top;
    GetClassNameA(h, cls, sizeof(cls));
    if (_stricmp(cls, "ComboBox") == 0) {
        RECT d;   // a combo's window height is its dropped-down height
        SendMessageA(h, CB_GETDROPPEDCONTROLRECT, 0, (LPARAM)&d);
        height = d.bottom - d.top;
    }
    MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&r), 2);
    SetWindowPos(h, nullptr, MulDiv(r.left, c.to, c.from), MulDiv(r.top, c.to, c.from),
                 MulDiv(r.right - r.left, c.to, c.from), MulDiv(height, c.to, c.from),
                 SWP_NOZORDER | SWP_NOACTIVATE);
    const HFONT f = (HFONT)SendMessageA(h, WM_GETFONT, 0, 0);
    const HFONT nf = f == c.old_bold ? g_font_bold : f == c.old_mono ? g_font_mono
                   : f == c.old_font ? g_font : nullptr;
    if (nf != nullptr) SendMessageA(h, WM_SETFONT, (WPARAM)nf, TRUE);
    return TRUE;
}

void Rescale(int from_dpi) {
    for (int i = 0; i < PAGE_COUNT; i++) ScrollPageTo(i, 0);
    RescaleCtx c = {from_dpi, g_dpi, g_font, g_font_bold, g_font_mono};
    MakeFonts();
    EnumChildWindows(g_main, RescaleChild, reinterpret_cast<LPARAM>(&c));
    for (int i = 0; i < PAGE_COUNT; i++) g_page_content[i] = MulDiv(g_page_content[i], g_dpi, from_dpi);
    for (int n = 0; n < kComboNoteCount; n++)
        if (g_notes[n].tip) SendMessageA(g_notes[n].tip, TTM_SETMAXTIPWIDTH, 0, S(360));
    ReloadInfoImages();
    DeleteObject(c.old_font);
    DeleteObject(c.old_bold);
    DeleteObject(c.old_mono);
}

void OnSave() {
    switch (g_page_index) {
    case PAGE_BINDINGS: BindingsSave(); break;
    case PAGE_GAME: GameSave(); break;
    case PAGE_VR: VrSave(); break;
    case PAGE_WHEEL: WheelSave(); break;
    }
}
void OnReload() {
    switch (g_page_index) {
    case PAGE_BINDINGS: BindingsLoad(true); break;
    case PAGE_GAME: GameLoad(true); break;
    case PAGE_VR: VrLoad(true); break;
    case PAGE_WHEEL: WheelLoad(true); break;
    }
}
void OnDefaults() {
    switch (g_page_index) {
    case PAGE_BINDINGS: BindingsDefaults(); break;
    case PAGE_GAME: GameDefaultsToUi(); break;
    case PAGE_VR: VrDefaults(); break;
    case PAGE_WHEEL: WheelDefaults(); break;
    }
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (IsMouseDownNotify(msg, wp))
        NoteOnClick();
    if (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE && g_note_up >= 0)
        ShowNote(g_note_up, false);   // clicked into another program
    if (msg == WM_ACTIVATE && LOWORD(wp) != WA_INACTIVE && g_ui_ready)
        WheelRosterCheck();           // the game may have listed a character meanwhile
    switch (msg) {
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) Layout();
        return 0;
    case WM_GETMINMAXINFO:
        if (g_ui_ready) {
            // Only the height changes: from room for a few rows up to the
            // size that shows every page whole.
            MINMAXINFO* mm = reinterpret_cast<MINMAXINFO*>(lp);
            const SIZE full = FullClientSize();
            const SIZE outer = OuterSize(full.cx, full.cy);
            const SIZE least = OuterSize(full.cx, TopHeight() + S(120) + BelowHeight());
            mm->ptMinTrackSize.x = mm->ptMaxTrackSize.x = mm->ptMaxSize.x = outer.cx;
            mm->ptMinTrackSize.y = least.cy;
            mm->ptMaxTrackSize.y = outer.cy;
            if (mm->ptMaxSize.y > outer.cy) mm->ptMaxSize.y = outer.cy;
        }
        return 0;
    case 0x02E0: {  // WM_DPICHANGED: wParam = new DPI, lParam = suggested window rect
        const int from = g_dpi;
        g_dpi = HIWORD(wp);
        if (g_ui_ready && g_dpi != from) Rescale(from);
        const RECT* r = reinterpret_cast<const RECT*>(lp);
        SetWindowPos(wnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        FitToWorkArea();   // the suggested size can overhang the new monitor
        return 0;
    }
    case WM_NOTIFY: {
        const NMHDR* h = (const NMHDR*)lp;
        if (h->hwndFrom == g_tab && h->code == TCN_SELCHANGE)
            ShowPage((int)SendMessageA(g_tab, TCM_GETCURSEL, 0, 0));
        return 0;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        const int code = HIWORD(wp);
        switch (id) {
        case ID_CHECK: { Table t; BindingsCheck(t); return 0; }
        case ID_SAVE: OnSave(); return 0;
        case ID_RELOAD: OnReload(); return 0;
        case ID_DEFAULTS: OnDefaults(); return 0;
        case ID_OPENINI:
            settings::EnsureUserFile(g_ini_path);
            ShellExecuteA(wnd, "open", "notepad.exe", g_ini_path, nullptr, SW_SHOWNORMAL);
            return 0;
        case ID_EXPORT: BindingsExport(); return 0;
        case ID_IMPORT: BindingsImport(); return 0;
        }
        if (id == ID_G_PRESET && code == CBN_SELCHANGE) { GameApplyPreset(Sel(g_g_preset)); return 0; }
        if (id > ID_G_PRESET && id <= ID_G_SAVEACCOUNT &&
            (code == CBN_SELCHANGE || code == BN_CLICKED)) {
            GameFieldChanged();
            return 0;
        }
        if (id >= ID_VR_FIRST && id < ID_VR_FIRST + kKnobCount) {
            if (id == ID_VR_FIRST + KnobIndex("snap_turn_deg") && code == CBN_SELCHANGE)
                VrSyncTurning();
            if (id == ID_VR_FIRST + KnobIndex("smooth_camera") && code == BN_CLICKED)
                VrSyncSmooth();
            // Focus on any VR control shows its explanation.
            if (code == EN_SETFOCUS || code == CBN_SETFOCUS || code == BN_SETFOCUS) {
                const Knob& k = kKnobs[id - ID_VR_FIRST];
                char line[400];
                snprintf(line, sizeof(line), "%s  (ini: %s)", k.desc,
                         k.type == K_RESOLUTION ? "width/height" : k.key);
                SetStatus(line);
            }
            return 0;
        }
        if (id >= ID_W_CHAR && id < ID_W_KNOB_FIRST + kWheelKnobCount) {
            WheelCommand(id, code);
            return 0;
        }
        break;
    }
    case WM_MOUSEWHEEL:
        return SendMessageA(g_page[g_page_index], msg, wp, lp);
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(wnd, msg, wp, lp);
}

int g_start_page = PAGE_GAME;

// Command line: [ini path] [--page game|vr|bindings|wheel]. The --page
// switch opens on that page (for shortcuts and for screenshots).
bool ResolveIniPath(const char* cmdline_in) {
    char cmdline[1024] = "";
    if (cmdline_in != nullptr) strncpy_s(cmdline, cmdline_in, sizeof(cmdline) - 1);
    if (char* pg = strstr(cmdline, "--page")) {
        const char* v = pg + 6;
        while (*v == ' ' || *v == '=') v++;
        if (_strnicmp(v, "vr", 2) == 0) g_start_page = PAGE_VR;
        else if (_strnicmp(v, "bindings", 8) == 0) g_start_page = PAGE_BINDINGS;
        else if (_strnicmp(v, "wheel", 5) == 0) g_start_page = PAGE_WHEEL;
        else g_start_page = PAGE_GAME;
        *pg = '\0';   // the rest (if any) is the ini path
    }
    if (cmdline[0] != '\0') {
        const char* b = cmdline;
        const char* e = cmdline + strlen(cmdline);
        while (b < e && (*b == ' ' || *b == '\t' || *b == '"')) b++;
        while (e > b && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '"' || e[-1] == '\r' || e[-1] == '\n'))
            e--;
        const size_t n = (size_t)(e - b) < MAX_PATH - 1 ? (size_t)(e - b) : MAX_PATH - 1;
        memcpy(g_ini_path, b, n);
        g_ini_path[n] = '\0';
    }
    if (g_ini_path[0] == '\0') {
        GetModuleFileNameA(nullptr, g_ini_path, MAX_PATH);
        char* slash = strrchr(g_ini_path, '\\');
        if (slash != nullptr) slash[1] = '\0';
        strcat_s(g_ini_path, "psobbvr.ini");
    }
    settings::DefaultsPath(g_ini_path, g_defaults_path, sizeof(g_defaults_path));
    // A fresh install has no psobbvr.ini until the first Save; the shipped
    // defaults file says this is the mod's folder.
    return settings::FileExists(g_ini_path) || settings::FileExists(g_defaults_path);
}

}  // namespace

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR cmdline, int show) {
    EnableDpiAwareness();
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_STANDARD_CLASSES | ICC_TAB_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);
    if (!ResolveIniPath(cmdline)) {
        char msg[800];
        snprintf(msg, sizeof(msg),
                 "Neither psobbvr-defaults.ini nor psobbvr.ini was found at\n%s\n\nPut this "
                 "program in the game folder with the rest of the VR mod's files (or pass the "
                 "psobbvr.ini path on the command line).", g_defaults_path);
        MessageBoxA(nullptr, msg, "PSOBB VR Options", MB_ICONERROR);
        return 1;
    }
    // An older full psobbvr.ini becomes a player file, as the mod would do
    // at its next launch (psobbvr_settings.hpp).
    const settings::TidyResult tidy = settings::Tidy(g_ini_path);
    snprintf(g_tidy_note, sizeof(g_tidy_note), "%s", tidy.note);
    WNDCLASSA wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = "PsobbvrOptions";
    RegisterClassA(&wc);
    g_main = CreateWindowExA(0, wc.lpszClassName, "PSOBB VR Options", WS_OVERLAPPEDWINDOW,
                             CW_USEDEFAULT, CW_USEDEFAULT, 800, 600, nullptr, nullptr, inst, nullptr);
    // Built after creation so the layout uses the DPI of the monitor the
    // window opened on.
    g_dpi = WindowDpi(g_main);
    MakeFonts();
    BuildUi(g_main);
    FitToWorkArea();
    LoadAllPages();
    SendMessageA(g_tab, TCM_SETCURSEL, g_start_page, 0);
    ShowPage(g_start_page);
    ShowWindow(g_main, show);
    MSG m;
    while (GetMessageA(&m, nullptr, 0, 0)) {
        if (!IsDialogMessageA(g_main, &m)) {
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
    }
    return 0;
}
