#pragma once

// Flat play: with the VR Enabled setting off, this DLL hands the game to the
// d3d8.dll it would have used without the mod - d3d8-original.dll in the
// game folder when the player kept one, else the one in Windows. A client
// that needs its own (settings::kOriginalD3D8Settings) and has lost it stops
// with a message.
//
// PSOBB.io's d3d8.dll patches the game's code (resolution, HUD) from its own
// DllMain, before the game's first instruction. It must be loaded at that
// same moment, so OnLoad runs in ours. It finds its files through the game's
// exe and does not mind the changed name.

#include <windows.h>
#include <cstdio>
#include <cstring>
#include "psobbvr_settings.hpp"

struct IDirect3D8;

namespace flat {

inline bool active = false;
inline HMODULE original = nullptr;

// A copy of this mod's own d3d8.dll (an update renamed by mistake).
inline bool IsThisMod(HMODULE module) {
    return GetProcAddress(module, "PsobbvrVrQuery") != nullptr;
}

// From DllMain, process attach.
inline void OnLoad(HMODULE self) {
    // This mod's DLL under the original's name must not load itself.
    char own[MAX_PATH];
    const DWORD n = GetModuleFileNameA(self, own, sizeof(own));
    const char* slash = (n != 0 && n < sizeof(own)) ? strrchr(own, '\\') : nullptr;
    if (slash != nullptr && _stricmp(slash + 1, settings::kOriginalD3D8) == 0)
        return;
    if (settings::VrEnabled())
        return;
    active = true;
    char path[MAX_PATH];
    if (!settings::GameFolderPath(settings::kOriginalD3D8, path, sizeof(path)) ||
        !settings::FileExists(path))
        return;
    original = LoadLibraryA(path);
    if (original != nullptr && IsThisMod(original)) {
        FreeLibrary(original);
        original = nullptr;
    }
}

// Say why the game cannot run flat, then close it: the game itself would
// retry once and exit without a word.
inline void Stop(const char* why) {
    if (GetEnvironmentVariableA("PSOBBVR_QUIET", nullptr, 0) == 0) {
        char text[700];
        snprintf(text, sizeof(text),
                 "VR Enabled is off, but %s\n\n"
                 "To play flat, put the game's original d3d8.dll in the game folder under the "
                 "name d3d8-original.dll. To play in VR, tick VR Enabled on the VR settings page "
                 "of psobbvr_options.exe.", why);
        MessageBoxA(nullptr, text, "PSOBB VR - the game could not start",
                    MB_ICONWARNING | MB_OK | MB_TOPMOST | MB_SETFOREGROUND);
    }
    ExitProcess(1);
}

inline IDirect3D8* Create(UINT sdk_version) {
    using CreateFn = IDirect3D8*(WINAPI*)(UINT);
    CreateFn create = nullptr;
    if (original != nullptr)
        create = reinterpret_cast<CreateFn>(GetProcAddress(original, "Direct3DCreate8"));
    char needs_own[MAX_PATH];
    if (create == nullptr &&
        settings::GameFolderPath(settings::kOriginalD3D8Settings, needs_own, sizeof(needs_own)) &&
        settings::FileExists(needs_own))
        Stop("this game needs its own d3d8.dll to run flat, and there is no usable copy of it.");
    if (create == nullptr) {
        char path[MAX_PATH];
        const UINT n = GetSystemDirectoryA(path, sizeof(path));
        if (n != 0 && n < sizeof(path) && strcat_s(path, "\\d3d8.dll") == 0)
            if (const HMODULE system = LoadLibraryA(path))
                create = reinterpret_cast<CreateFn>(GetProcAddress(system, "Direct3DCreate8"));
    }
    if (create == nullptr)
        Stop("no Direct3D 8 was found on this PC.");
    return create(sdk_version);
}

} // namespace flat
