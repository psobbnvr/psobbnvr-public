// OpenXR backend. Each frame is submitted with the pose and FOV it was
// rendered with, so the compositor re-projects it to the current head
// pose at display rate while the game stays at 30 FPS. Needs SteamVR
// 2.17.2 or later (the first with a 32-bit OpenXR runtime).
//
// Frame protocol on the Present tail
// (composite -> flush -> SubmitFrame -> WaitPoses):
//   WaitPoses    = pump XR events; xrWaitFrame + xrBeginFrame for the frame
//                  the game is ABOUT to render; xrLocateViews at its
//                  predicted display time; cache pose+FOV and derive the
//                  game-convention matrices from them.
//   SubmitFrame  = CopyResource each eye's shared texture (the D3D9Ex ->
//                  D3D11 bridge) into the XR swapchain; xrEndFrame stamped
//                  with the CACHED pose+FOV - exactly what the game
//                  rendered with.
// The single cached view set is always the right one: WaitPoses(N) caches
// what frame N+1 renders with, and SubmitFrame(N+1) runs before
// WaitPoses(N+1) refreshes the cache.
//
// With the smooth camera (Config::smooth_camera) a thread of ours, the
// frame thread, owns xrWaitFrame / xrBeginFrame / xrEndFrame instead and
// runs them at every display refresh; the game thread never waits for the
// display:
//   SubmitFrame  = copy the stacked pictures and the HUD and menu images
//                  into textures of ours (a bank), wait until that copy is
//                  finished, and publish the update: its pictures' poses
//                  and the other layers.
//   frame thread = each refresh, show the picture made for it: copy it into
//                  the eyes' swapchains, draw the HUD, menus and panels over
//                  it (PaintQuads), end the frame with the poses it was
//                  drawn from.
//   WaitPoses    = pump XR events, sync actions, plan which refreshes the
//                  next update is for (psobbvr_smoothplan.hpp), and locate
//                  the head for the time of each of its pictures.
//
// Two locks, and two D3D11 devices, keep the game thread clear of the
// display:
//   lock_        covers the runtime's D3D11 context, every swapchain call and
//                xrBeginFrame / xrEndFrame. The runtime may use the context
//                inside those calls, and only one thread may be in it. The
//                calls can block for much of a refresh, so the frame thread
//                has this lock most of the time, and the game thread takes
//                it for rare things only: creating or destroying a
//                swapchain, attaching the game's textures.
//   share_       covers what the threads tell each other: the published
//                updates, times, counters. Held for microseconds. Taken
//                inside lock_, never the other way round.
//   own_device_  a second D3D11 device, the game thread's alone, copies out
//                of the game's textures. On the runtime's context that copy
//                could sit behind the compositor's waits while the game
//                already draws over the source.
// xrWaitFrame is made without a lock. The frame thread never logs: it
// leaves its last error for the game thread to report.
//
// Colors: the game's output is display-referred sRGB in UNORM textures
// (OpenVR path submits ColorSpace_Gamma). Equivalent here: an sRGB-typed
// swapchain + CopyResource (same-typeless-family copies preserve bits; the
// sRGB type only changes interpretation). Shaders only in PaintQuads, which
// blends as the compositor does.
//
// openxr_loader.dll is delay-loaded and vendored like openvr_api.dll: a
// missing DLL or missing 32-bit runtime registration degrades to "VR
// unavailable" with a message, never a failed game start.

#include "psobbvr_vr.hpp"
#include "psobbvr_probe.hpp"
// Preflight, session and controller-input lines go to diag::Log
// (psobbvr-vr.log, always on); probe::Log writes only on probe-armed
// launches.
#include "psobbvr_log.hpp"
#include "psobbvr_perf.hpp"
#include "psobbvr_smoothplan.hpp"
#include "psobbvr_quadpaint.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <d3d11.h>
#include <dxgi.h>
#include <memory>
#include <vector>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <tlhelp32.h>

namespace vrmod {


namespace {

// Is a process with this exe name alive? 1 yes, 0 no, -1 the snapshot
// itself failed (treat as unknown, never as "not running").
int ProcessRunning(const char* exe_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return -1;
    PROCESSENTRY32 pe = {};
    pe.dwSize = sizeof(pe);
    int found = 0;
    if (Process32First(snap, &pe)) {
        do {
            if (_stricmp(pe.szExeFile, exe_name) == 0) {
                found = 1;
                break;
            }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// Does the OpenXR loader ignore its environment variables in this process?
// It does above medium integrity (elevated); same test as the loader's own.
bool LoaderIgnoresEnvironment() {
    bool ignores = false;
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    alignas(TOKEN_MANDATORY_LABEL) BYTE buffer[sizeof(TOKEN_MANDATORY_LABEL) +
                                               SECURITY_MAX_SID_SIZE] = {};
    DWORD size = 0;
    if (GetTokenInformation(token, TokenIntegrityLevel, buffer, sizeof(buffer),
                            &size)) {
        PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer)->Label.Sid;
        if (sid != nullptr) {
            const DWORD count = *GetSidSubAuthorityCount(sid);
            ignores = count > 0 && *GetSidSubAuthority(sid, count - 1) >
                                       SECURITY_MANDATORY_MEDIUM_RID;
        }
    }
    CloseHandle(token);
    return ignores;
}

// Is this runtime manifest SteamVR's? Its file is steamxr_win32.json.
bool IsSteamVRManifest(const char* path) {
    const char* name = path;
    for (const char* p = path; *p != '\0'; p++)
        if (*p == '\\' || *p == '/')
            name = p + 1;
    return _strnicmp(name, "steamxr", 7) == 0;
}

// XR pose (meters, y-up, -z forward - same axes as OpenVR's seated space)
// to the game's row-vector rigid transform, translation scaled to game
// units. The row-vector matrix is the transpose of the standard
// column-vector rotation - written out directly.
D3DMATRIX FromXrPose(const XrPosef& pose, float scale) {
    const float x = pose.orientation.x, y = pose.orientation.y;
    const float z = pose.orientation.z, w = pose.orientation.w;
    D3DMATRIX r = Identity();
    r._11 = 1 - 2 * (y * y + z * z);
    r._12 = 2 * (x * y + w * z);
    r._13 = 2 * (x * z - w * y);
    r._21 = 2 * (x * y - w * z);
    r._22 = 1 - 2 * (x * x + z * z);
    r._23 = 2 * (y * z + w * x);
    r._31 = 2 * (x * z + w * y);
    r._32 = 2 * (y * z - w * x);
    r._33 = 1 - 2 * (x * x + y * y);
    r._41 = pose.position.x * scale;
    r._42 = pose.position.y * scale;
    r._43 = pose.position.z * scale;
    return r;
}

// Holds a critical section for its scope. Critical sections are recursive,
// so a holder may call helpers that take the same one.
class ScopedLock {
public:
    explicit ScopedLock(CRITICAL_SECTION* cs) : cs_(cs) { EnterCriticalSection(cs_); }
    ~ScopedLock() { LeaveCriticalSection(cs_); }
    ScopedLock(const ScopedLock&) = delete;
    ScopedLock& operator=(const ScopedLock&) = delete;

private:
    CRITICAL_SECTION* cs_;
};

struct Span {
    void Add(const Span&) {}
};
struct Stopwatch {
    void Lap(Span&) {}
};

class OpenXRBackend : public VRInterface {
public:
    OpenXRBackend() {
        InitializeCriticalSection(&lock_);
        InitializeCriticalSection(&share_);
    }

    bool Init(char* error, size_t error_len, bool quiet_probe) override {
        if (ready_) {
            SetStatus("VR already running (OpenXR)");
            return true;
        }
        // Delay-load guard, same pattern as the OpenVR backend.
        if (LoadLibraryA("openxr_loader.dll") == nullptr) {
            Fail(error, error_len, "openxr_loader.dll not found next to the game exe");
            return false;
        }
        // The 32-bit runtime registration: absent means SteamVR's "set as
        // OpenXR runtime" prompt was never accepted (or SteamVR is older
        // than 2.17.2), and xrCreateInstance could only fail. quiet_probe
        // is unused: OpenXR has no headset-present query that avoids
        // starting the runtime.
        HKEY key = nullptr;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Khronos\\OpenXR\\1", 0,
                          KEY_READ | KEY_WOW64_32KEY, &key) != ERROR_SUCCESS) {
            if (WineVersion() != nullptr)
                Fail(error, error_len,
                     "No 32-bit OpenXR runtime is registered in this Wine / "
                     "Proton prefix.");
            else
                Fail(error, error_len,
                     "No 32-bit OpenXR runtime is registered on this PC. "
                     "Install or update SteamVR (2.17 or later - the current "
                     "stable release is fine) and accept its 'set as OpenXR "
                     "runtime' prompt, or set it in SteamVR Settings > OpenXR.");
            return false;
        }
        // Log the registered 32-bit runtime before touching it: the Meta
        // Quest Link app silently re-registers its own runtime after
        // updates.
        char runtime_json[MAX_PATH] = "";
        {
            DWORD type = 0, size = sizeof(runtime_json) - 1;
            if (RegQueryValueExA(key, "ActiveRuntime", nullptr, &type,
                                 reinterpret_cast<BYTE*>(runtime_json), &size) == ERROR_SUCCESS &&
                type == REG_SZ) {
                diag::Log("openxr: registered 32-bit runtime (HKLM WOW64 "
                          "ActiveRuntime): %s", runtime_json);
            } else {
                runtime_json[0] = '\0';
                diag::Log("openxr: 32-bit OpenXR key present but ActiveRuntime "
                          "unreadable");
            }
        }
        RegCloseKey(key);
        (void)quiet_probe;
        // XR_RUNTIME_JSON takes the registered runtime's place, except in an
        // elevated process.
        {
            char override_json[MAX_PATH] = "";
            const DWORD n = GetEnvironmentVariableA("XR_RUNTIME_JSON", override_json,
                                                    sizeof(override_json));
            if (n > 0 && n < sizeof(override_json)) {
                if (LoaderIgnoresEnvironment()) {
                    diag::Log("openxr: XR_RUNTIME_JSON is set (%s) but ignored: "
                              "the game runs elevated", override_json);
                } else {
                    strcpy_s(runtime_json, override_json);
                    diag::Log("openxr: XR_RUNTIME_JSON replaces the registered "
                              "runtime: %s", runtime_json);
                }
            }
        }
        // An unreadable registration counts as SteamVR's: that keeps the
        // process check below.
        const bool steamvr_manifest =
            runtime_json[0] == '\0' || IsSteamVRManifest(runtime_json);

        // SteamVR must already be running. Otherwise xrCreateInstance boots
        // vrserver itself, vrmonitor starts last and hangs in "Startup",
        // and SteamVR stays stuck while our init still succeeds. Checked
        // before xrEnumerateInstanceExtensionProperties too (the loader
        // maps the runtime DLL for it). A 32-bit Toolhelp snapshot lists
        // 64-bit processes by name.
        //
        // Not under Wine / Proton: SteamVR's server is a native Linux
        // process there, never in Wine's process list, so the check could
        // only fail. A SteamVR that is not running shows up as a failed
        // xrCreateInstance instead.
        //
        // Not for another vendor's runtime either: it does not start
        // SteamVR, and the runtime name check below decides on it.
        if (const char* wine = WineVersion()) {
            diag::Log("openxr: running under Wine %s - the SteamVR process "
                      "check is skipped", wine);
        } else if (!steamvr_manifest) {
            diag::Log("openxr: that is not SteamVR's runtime - the SteamVR "
                      "process check is skipped");
        } else {
            const int running = ProcessRunning("vrserver.exe");
            if (running == 0) {
                Fail(error, error_len,
                     "SteamVR not running. Start SteamVR first, then launch "
                     "Psobb.exe");
                return false;
            }
            diag::Log(running > 0
                          ? "openxr: SteamVR is running (vrserver.exe found)"
                          : "openxr: process snapshot failed - cannot tell "
                            "whether SteamVR is running, continuing");
        }

        // Does this runtime speak the G2 controllers' own binding profile?
        // It lives behind an extension (the G2 controller has A/B/X/Y
        // buttons the classic WMR profile lacks); enumeration is
        // loader-level and legal before xrCreateInstance.
        const char* kHpExt = "XR_EXT_hp_mixed_reality_controller";
        hp_profile_available_ = false;
        {
            uint32_t n = 0;
            xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr);
            if (n > 0) {
                std::vector<XrExtensionProperties> props(
                    n, {XR_TYPE_EXTENSION_PROPERTIES});
                if (XR_SUCCEEDED(xrEnumerateInstanceExtensionProperties(
                        nullptr, n, &n, props.data()))) {
                    for (uint32_t i = 0; i < n; i++)
                        if (strcmp(props[i].extensionName, kHpExt) == 0)
                            hp_profile_available_ = true;
                }
            }
            diag::Log("openxr: runtime offers %u extensions; %s %s", n, kHpExt,
                      hp_profile_available_
                          ? "PRESENT (G2-native bindings)"
                          : "ABSENT (classic WMR profile fallback)");
        }
        const char* extensions[2] = {"XR_KHR_D3D11_enable", kHpExt};
        XrInstanceCreateInfo ici = {XR_TYPE_INSTANCE_CREATE_INFO};
        strcpy_s(ici.applicationInfo.applicationName, "psobbvr");
        ici.applicationInfo.applicationVersion = 1;
        strcpy_s(ici.applicationInfo.engineName, "psobbvr");
        ici.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        ici.enabledExtensionCount =
            (config.controllers && hp_profile_available_) ? 2 : 1;
        ici.enabledExtensionNames = extensions;
        XrResult xr = xrCreateInstance(&ici, &instance_);
        if (XR_FAILED(xr)) {
            if (steamvr_manifest || WineVersion() != nullptr)
                Fail(error, error_len, "xrCreateInstance failed (%d)", (int)xr);
            else
                Fail(error, error_len,
                     "The active OpenXR runtime is not SteamVR, and it did not "
                     "start (xrCreateInstance %d):\n%s", (int)xr, runtime_json);
            return false;
        }
        XrInstanceProperties iprops = {XR_TYPE_INSTANCE_PROPERTIES};
        xrGetInstanceProperties(instance_, &iprops);
        const unsigned rt_major = XR_VERSION_MAJOR(iprops.runtimeVersion),
                       rt_minor = XR_VERSION_MINOR(iprops.runtimeVersion),
                       rt_patch = XR_VERSION_PATCH(iprops.runtimeVersion);
        probe::Log("openxr: runtime %s %u.%u.%u", iprops.runtimeName, rt_major,
                   rt_minor, rt_patch);
        diag::Log("openxr: runtime \"%s\" version %u.%u.%u", iprops.runtimeName,
                  rt_major, rt_minor, rt_patch);
        // SteamVR's runtime and Virtual Desktop's own (VDXR) are allowed. Any
        // other is refused with a message naming it, unless [vr]
        // allow_any_runtime=1.
        const bool is_steamvr = strstr(iprops.runtimeName, "SteamVR") != nullptr;
        const bool is_vdxr =
            strncmp(iprops.runtimeName, "VirtualDesktopXR", 16) == 0;
        if (is_vdxr) {
            diag::Log("openxr: that is Virtual Desktop's own runtime - allowed, "
                      "SteamVR is not needed");
        } else if (!is_steamvr) {
            if (config.allow_any_runtime) {
                diag::Log("openxr: WARNING - runtime is not SteamVR; starting "
                          "anyway because allow_any_runtime=1 (untested path)");
            } else {
                Fail(error, error_len,
                     "The active OpenXR runtime is \"%s\". This mod runs on "
                     "SteamVR's or Virtual Desktop's: set SteamVR as the OpenXR "
                     "runtime (SteamVR Settings > OpenXR). (To try it anyway, "
                     "set allow_any_runtime=1 under [vr] in psobbvr.ini.)",
                     iprops.runtimeName);
                ShutdownInstanceOnly();
                return false;
            }
        } else if (rt_major < 2 || (rt_major == 2 && (rt_minor < 17 ||
                   (rt_minor == 17 && rt_patch < 2)))) {
            // Should not happen (the 32-bit entry exists from 2.17.2), and
            // the reported version scheme may differ from the release
            // numbering - so a warning, not a refusal.
            diag::Log("openxr: WARNING - SteamVR reports %u.%u.%u; the 32-bit "
                      "runtime needs SteamVR 2.17.2 or later", rt_major, rt_minor,
                      rt_patch);
        }

        XrSystemGetInfo sysinfo = {XR_TYPE_SYSTEM_GET_INFO};
        sysinfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        xr = xrGetSystem(instance_, &sysinfo, &system_);
        if (XR_FAILED(xr)) {
            if (is_steamvr)
                Fail(error, error_len,
                     "No headset found (xrGetSystem %d). Connect the headset and "
                     "make sure SteamVR shows it (Quest: connect through Steam "
                     "Link first), then relaunch.", (int)xr);
            else
                Fail(error, error_len,
                     "No headset found (xrGetSystem %d). The active OpenXR "
                     "runtime is \"%s\": connect the headset through it first, "
                     "or set SteamVR as the OpenXR runtime (SteamVR Settings > "
                     "OpenXR), then relaunch.", (int)xr, iprops.runtimeName);
            ShutdownInstanceOnly();
            return false;
        }
        // The compositor's layer limit, for SubmitFrame's bound.
        {
            XrSystemProperties sprops = {XR_TYPE_SYSTEM_PROPERTIES};
            runtime_max_layers_ =
                XR_SUCCEEDED(xrGetSystemProperties(instance_, system_, &sprops))
                    ? sprops.graphicsProperties.maxLayerCount
                    : 0;
            diag::Log("openxr: compositor accepts up to %u layers per frame "
                      "(we submit at most %u)",
                      runtime_max_layers_, kMaxSubmitLayers);
            diag::Log("openxr: layer structure sizes in this build: world "
                      "(projection) %u bytes, panel (quad) %u bytes",
                      (unsigned)sizeof(XrCompositionLayerProjection),
                      (unsigned)sizeof(XrCompositionLayerQuad));
        }

        // D3D11 device on the adapter the runtime demands (LUID-matched).
        PFN_xrGetD3D11GraphicsRequirementsKHR get_reqs = nullptr;
        xrGetInstanceProcAddr(instance_, "xrGetD3D11GraphicsRequirementsKHR",
                              (PFN_xrVoidFunction*)&get_reqs);
        XrGraphicsRequirementsD3D11KHR reqs = {XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
        if (get_reqs == nullptr || XR_FAILED(get_reqs(instance_, system_, &reqs))) {
            Fail(error, error_len, "xrGetD3D11GraphicsRequirementsKHR failed");
            ShutdownInstanceOnly();
            return false;
        }
        if (!CreateDeviceOnLuid(reqs.adapterLuid, d3d11_device_, d3d11_context_)) {
            Fail(error, error_len, "D3D11 device creation failed");
            ShutdownInstanceOnly();
            return false;
        }
        // The smooth camera's own device; its thread starts once the session
        // is running.
        thread_mode_ = config.smooth_camera >= 1 && !thread_left_.load();
        if (thread_mode_) {
            thread_mode_ = CreateDeviceOnLuid(reqs.adapterLuid, own_device_,
                                              own_context_);
            diag::Log(thread_mode_
                          ? "openxr: smooth camera on, at most %d pictures per game "
                            "update - a frame thread will run the frame loop"
                          : "openxr: smooth camera off: no second D3D11 device for "
                            "its %d pictures",
                      PictureLimit());
        }

        XrGraphicsBindingD3D11KHR binding = {XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
        binding.device = d3d11_device_;
        XrSessionCreateInfo sci = {XR_TYPE_SESSION_CREATE_INFO};
        sci.next = &binding;
        sci.systemId = system_;
        xr = xrCreateSession(instance_, &sci, &session_);
        if (XR_FAILED(xr)) {
            Fail(error, error_len, "xrCreateSession failed (%d)", (int)xr);
            ShutdownInstanceOnly();
            return false;
        }
        XrReferenceSpaceCreateInfo rsci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;  // seated-like
        rsci.poseInReferenceSpace.orientation.w = 1.0f;
        xrCreateReferenceSpace(session_, &rsci, &local_space_);
        rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        xrCreateReferenceSpace(session_, &rsci, &view_space_);
        if (local_space_ == XR_NULL_HANDLE || view_space_ == XR_NULL_HANDLE) {
            Fail(error, error_len, "reference space creation failed");
            Shutdown();
            return false;
        }

        for (int eye = 0; eye < 2; eye++)
            eye_view_append_[eye] = Identity();

        // The controller action set. Failure is non-fatal - VR runs
        // without controller input, exactly like controllers=0.
        if (config.controllers) {
            if (!InitActions())
                diag::Log("xrinput: action setup FAILED - no controller input "
                          "this session (VR itself unaffected)");
        } else {
            diag::Log("xrinput: disabled ([vr] controllers=0)");
        }

        ready_ = true;
        SetStatus("OpenXR running, no eye textures attached yet");
        probe::Log("openxr: initialized (session created, waiting for READY)");
        return true;
    }

    void Shutdown() override {
        // The thread first: it uses the session, the spaces and the
        // swapchains released below.
        StopFrameThread();
        ReleaseSwapchains();
        ReleaseEyeTextures();
        ReleaseHudTexture();
        ReleaseMenuTexture();
        DestroyActions();
        if (session_running_) {
            xrEndSession(session_);
            session_running_ = false;
        }
        if (view_space_ != XR_NULL_HANDLE) { xrDestroySpace(view_space_); view_space_ = XR_NULL_HANDLE; }
        if (local_space_ != XR_NULL_HANDLE) { xrDestroySpace(local_space_); local_space_ = XR_NULL_HANDLE; }
        if (session_ != XR_NULL_HANDLE) { xrDestroySession(session_); session_ = XR_NULL_HANDLE; }
        painter_.Release();
        if (own_context_) { own_context_->Release(); own_context_ = nullptr; }
        if (own_device_) { own_device_->Release(); own_device_ = nullptr; }
        if (d3d11_context_) { d3d11_context_->Release(); d3d11_context_ = nullptr; }
        if (d3d11_device_) { d3d11_device_->Release(); d3d11_device_ = nullptr; }
        ShutdownInstanceOnly();
        frame_open_ = false;
        head_pose_valid_ = false;
        eye_data_valid_ = false;
        ready_ = false;
        SetStatus("VR shut down");
    }

    bool Ready() const override { return ready_; }

    bool AttachEyeTextures(HANDLE shared_wide,
                           UINT eye_width, UINT eye_height, int pictures) override {
        if (!ready_ || d3d11_device_ == nullptr)
            return false;
        wide_handle_ = shared_wide;
        if (!AttachEyes(shared_wide, eye_width, eye_height))
            return false;
        if (thread_mode_ && !CreateBanks(pictures))
            LeaveThreadMode("no room for its pictures");
        SetStatus("OpenXR running, eyes %ux%u attached (double-wide source)",
                  eye_width, eye_height);
        probe::Log("openxr: attached double-wide eye texture (eye %ux%u), swapchain fmt %lld",
                   eye_width, eye_height, (long long)swapchain_format_);
        return wide_texture_ != nullptr;
    }

    bool AttachEyes(HANDLE shared_wide, UINT eye_width, UINT eye_height) {
        GameLock lock(*this);
        ReleaseEyeTextures();
        const HRESULT hr = SourceDevice()->OpenSharedResource(
            shared_wide, __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&wide_texture_));
        if (FAILED(hr) || wide_texture_ == nullptr) {
            SetStatus("OpenSharedResource(wide) failed 0x%08lX", hr);
            probe::Log("openxr: %s", status_);
            ReleaseEyeTextures();
            return false;
        }
        // Swapchains stay per-eye-sized; SubmitFrame copies each half of
        // the wide texture into its eye's swapchain image.
        return CreateSwapchains(eye_width, eye_height);
    }

    // ---- dedicated HUD quad layer -----------------------------------------

    bool SupportsHudLayer() const override { return true; }

    bool AttachHudTexture(HANDLE shared, UINT width, UINT height) override {
        ReleaseHudTexture();
        if (!ready_ || d3d11_device_ == nullptr || shared == nullptr)
            return false;
        if (swapchain_format_ == 0) {
            // Called before a successful AttachEyeTextures - no format picked
            // yet (AttachToVr guarantees the order, so this is a guard only).
            probe::Log("openxr: hud attach before eye attach - skipped");
            return false;
        }
        hud_handle_ = shared;
        const HRESULT hr = SourceDevice()->OpenSharedResource(
            shared, __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&hud_texture_));
        if (FAILED(hr) || hud_texture_ == nullptr) {
            probe::Log("openxr: OpenSharedResource(hud) failed 0x%08lX", hr);
            ReleaseHudTexture();
            return false;
        }
        if (!CreateOneSwapchain(width, height, hud_swapchain_,
                                hud_swapchain_image_,
                                hud_swapchain_image_count_) ||
            !CreateStages(&Bank::hud, hud_texture_)) {
            probe::Log("openxr: hud swapchain creation failed");
            ReleaseHudTexture();
            return false;
        }
        hud_width_ = width;
        hud_height_ = height;
        probe::Log("openxr: attached hud texture %ux%u (quad layer ready)",
                   width, height);
        return true;
    }

    void SetHudLayerVisible(bool visible) override { hud_visible_ = visible; }

    void SetHudAnchor(bool valid, float fx, float fz) override {
        const float n = sqrtf(fx * fx + fz * fz);
        hud_anchor_valid_ = valid && n > 0.5f;
        if (hud_anchor_valid_) {
            hud_anchor_fx_ = fx / n;
            hud_anchor_fz_ = fz / n;
        }
    }

    // ---- Menu world-lock -------------------------------------------------

    bool SupportsMenuLock() const override { return true; }

    bool AttachMenuTexture(HANDLE shared, UINT width, UINT height) override {
        ReleaseMenuTexture();
        if (!ready_ || d3d11_device_ == nullptr || shared == nullptr)
            return false;
        if (swapchain_format_ == 0) {
            probe::Log("openxr: menu attach before eye attach - skipped");
            return false;
        }
        menu_handle_ = shared;
        const HRESULT hr = SourceDevice()->OpenSharedResource(
            shared, __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&menu_texture_));
        if (FAILED(hr) || menu_texture_ == nullptr) {
            probe::Log("openxr: OpenSharedResource(menu) failed 0x%08lX", hr);
            ReleaseMenuTexture();
            return false;
        }
        if (!CreateOneSwapchain(width, height, menu_swapchain_,
                                menu_swapchain_image_,
                                menu_swapchain_image_count_) ||
            !CreateStages(&Bank::menu, menu_texture_)) {
            probe::Log("openxr: menu swapchain creation failed");
            ReleaseMenuTexture();
            return false;
        }
        menu_width_ = width;
        menu_height_ = height;
        probe::Log("openxr: attached menu texture %ux%u (world-locked quad ready)",
                   width, height);
        return true;
    }

    void SetMenuLayerState(bool below, bool above) override {
        menu_below_visible_ = below;
        menu_above_visible_ = above;
    }

    void InvalidateMenuAnchor() override { menu_anchor_valid_ = false; }

    bool GetMenuAnchor(D3DMATRIX& out) override {
        if (!menu_anchor_valid_)
            return false;
        out = FromXrPose(menu_anchor_, config.world_scale);
        return true;
    }

    // Every layer SubmitFrame can submit in one frame, worst case, in
    // submission order (bottom to top): the menu below-quad or the padding
    // quad (never both), the projection layer, the HUD quad (or the menu
    // above-quad, the same layer), the tuning readout, the teleport list,
    // one quad per panel slot, and the two hand rays.
    static constexpr uint32_t kMaxSubmitLayers = 5 + kPanelSlots + 2;

    // The game thread's own loop: copy one eye's half of the wide target into
    // that eye's swapchain.
    bool CopyEye(int eye) {
        uint32_t index = 0;
        XrSwapchainImageAcquireInfo acquire = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (XR_FAILED(xrAcquireSwapchainImage(swapchain_[eye], &acquire, &index)))
            return false;
        XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = XR_INFINITE_DURATION;
        if (XR_FAILED(xrWaitSwapchainImage(swapchain_[eye], &wait))) {
            XrSwapchainImageReleaseInfo release = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            xrReleaseSwapchainImage(swapchain_[eye], &release);
            return false;
        }
        // The bridge: game's D3D9Ex wide target -> (shared handle,
        // already flushed by the caller) -> D3D11 copy of this eye's
        // HALF into the runtime's swapchain image.
        const D3D11_BOX src_box = { eye_width_ * (UINT)eye, 0, 0,
                                    eye_width_ * (UINT)(eye + 1), eye_height_, 1 };
        d3d11_context_->CopySubresourceRegion(swapchain_image_[eye][index], 0,
                                              0, 0, 0,
                                              wide_texture_, 0, &src_box);
        XrSwapchainImageReleaseInfo release = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(swapchain_[eye], &release);
        return true;
    }

    bool SubmitFrame() override {
        // With the frame thread this publishes the update instead of ending
        // a frame.
        const bool threaded = thread_ != nullptr;
        if (!ready_ || !session_running_ || (!threaded && !frame_open_) ||
            wide_texture_ == nullptr || swapchain_[0] == XR_NULL_HANDLE)
            return false;
        if (threaded)
            ReportFrameThread();
        frame_open_ = false;  // this frame ends now, success or not

        const bool placed = threaded && DrawnFromPlan();
        if (threaded)
            FollowLoad(placed);
        // Fewer pictures a second than updates: none of this one's is due.
        if (placed && plan_.Empty())
            return PassUpdate();
        const int pictures = placed ? plan_.count : 1;
        if (threaded && !BeginUpdate(pictures))
            return false;
        XrCompositionLayerProjectionView proj_views[2];
        for (int eye = 0; eye < 2; eye++) {
            if (!threaded && !CopyEye(eye))
                return EndFrameEmpty();
            proj_views[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            proj_views[eye].pose = render_view_[eye].pose;  // HONEST: what the game rendered with
            proj_views[eye].fov = render_view_[eye].fov;
            proj_views[eye].subImage.swapchain = swapchain_[eye];
            proj_views[eye].subImage.imageRect = {
                {0, 0}, {(int32_t)eye_width_, (int32_t)eye_height_}};
        }
        XrCompositionLayerProjection layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        layer.space = local_space_;
        layer.viewCount = 2;
        layer.views = proj_views;
        const XrCompositionLayerBaseHeader* layers[kMaxSubmitLayers] = {};
        // What each submitted layer is, for the submit log.
        const char* layer_names[kMaxSubmitLayers] = {};
        uint32_t layer_count = 0;
        // Bounded by the array and by the runtime's limit; a layer past
        // either is dropped (the topmost go first) and logged once rather
        // than overrunning the array or failing xrEndFrame.
        const uint32_t layer_cap =
            (runtime_max_layers_ != 0 && runtime_max_layers_ < kMaxSubmitLayers)
                ? runtime_max_layers_
                : kMaxSubmitLayers;
        auto add_layer = [&](const void* l, const char* name) {
            if (layer_count < layer_cap) {
                layer_names[layer_count] = name;
                layers[layer_count++] = (const XrCompositionLayerBaseHeader*)l;
                return;
            }
            if (!layer_overflow_logged_) {
                layer_overflow_logged_ = true;
                diag::Log("openxr: more than %u composition layers in one frame "
                          "- dropping the extra ones (logged once)", layer_cap);
            }
        };

        // Menu world-lock: a non-gameplay frame composites world-locked at
        // the menu anchor (the wearer's position + yaw, captured at menu
        // entry, dropped on recenter / return to gameplay), so
        // reprojection can smooth it:
        //   1. below-quad (opaque): 2D drawn before any 3D this frame, over
        //      opaque black like the flat game.
        //   2. the projection layers, alpha-blended: the game's 0x00000000
        //      clear leaves alpha 0 and only real 3D draws write alpha, so
        //      they float above the 2D screen in stereo.
        //   3. above-quad (transparent, the HUD texture): 2D drawn after 3D.
        const bool menu_frame = (menu_below_visible_ || menu_above_visible_) &&
                                head_xr_valid_;
        if (menu_frame && !menu_anchor_valid_)
            CaptureMenuAnchor();
        XrCompositionLayerQuad below = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        if (menu_frame && menu_below_visible_ && menu_texture_ != nullptr &&
            menu_swapchain_ != XR_NULL_HANDLE &&
            CopyIntoSwapchain(menu_swapchain_, menu_swapchain_image_,
                              menu_texture_)) {
            below.layerFlags = 0;  // opaque: this screen IS the backdrop
            below.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            below.subImage.swapchain = menu_swapchain_;
            below.subImage.imageRect = {
                {0, 0}, {(int32_t)menu_width_, (int32_t)menu_height_}};
            // The backdrop sits deeper than the UI quad at the same angular
            // span, so 3D content between the layers reads in front of the
            // backdrop and behind the UI, matching the compositing order.
            PlaceMenuQuad(below, config.menu_below_distance_m);
            add_layer(&below, "menu backdrop");
        }

        if (menu_frame)
            layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        if (render_views_valid_)
            add_layer(&layer, "world");

        // The HUD texture as its own quad layer above the world layer,
        // repositioned by the compositor every display refresh (a baked HUD
        // would swim under reprojection). Gameplay: head-locked in VIEW
        // space at hud_distance_m/hud_width_deg, or placed by the HUD lock.
        // Menu frames: the world-locked above-quad. Config is read per
        // frame so live tuning applies.
        //
        // Alpha: submitted premultiplied (no UNPREMULTIPLIED flag; UI
        // blended over a transparent-black clear is premultiplied). SteamVR
        // composites the quad by rgb*alpha regardless, so lit pixels with
        // alpha 0 vanish; visible draws need real coverage alpha
        // (stereo::ApplyHudLayerAlpha).
        XrCompositionLayerQuad quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        hud_locked_ = false;
        const bool want_hud_quad = menu_frame ? menu_above_visible_ : hud_visible_;
        if (want_hud_quad && hud_texture_ != nullptr &&
            hud_swapchain_ != XR_NULL_HANDLE &&
            CopyIntoSwapchain(hud_swapchain_, hud_swapchain_image_,
                              hud_texture_)) {
            quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            quad.subImage.swapchain = hud_swapchain_;
            quad.subImage.imageRect = {
                {0, 0}, {(int32_t)hud_width_, (int32_t)hud_height_}};
            if (menu_frame) {
                PlaceMenuQuad(quad, config.menu_distance_m);
            } else if (config.hud_lock != 0 && hud_anchor_valid_ &&
                       head_xr_valid_) {
                // HUD lock: in LOCAL space, hud_distance_m from the head
                // along the published forward (Config::hud_lock), dropped
                // by drop = -hud_height_deg below the horizon and facing the
                // head. The frame thread places it anew for each refresh.
                const float d = config.hud_distance_m;
                hud_locked_ = true;
                hud_place_.distance = d;
                hud_place_.drop = -config.hud_height_deg * (3.14159265f / 180.0f);
                quad.space = local_space_;
                quad.pose = hud_place_.At(head_xr_pose_.position, HudYaw());
                quad.size.width = 2.0f * d *
                                  tanf(config.hud_width_deg * (3.14159265f / 360.0f));
                quad.size.height = quad.size.width * (480.0f / 640.0f);
            } else {
                // Head-locked: drop = -hud_height_deg below the line of
                // sight, pitched about x by -drop to face the eye.
                const float d = config.hud_distance_m;
                const float drop = -config.hud_height_deg * (3.14159265f / 180.0f);
                quad.space = view_space_;
                quad.pose.orientation = {-sinf(0.5f * drop), 0.0f, 0.0f,
                                         cosf(0.5f * drop)};
                quad.pose.position = {0.0f, -d * sinf(drop), -d * cosf(drop)};
                quad.size.width = 2.0f * d *
                                  tanf(config.hud_width_deg * (3.14159265f / 360.0f));
                quad.size.height = quad.size.width * (480.0f / 640.0f);
            }
            add_layer(&quad, menu_frame ? "menu" : "hud");
        }

        // Tuning readout (ShowTuneText): a small head-locked quad below the
        // HUD, over everything, while a hotkey adjustment is fresh.
        XrCompositionLayerQuad tune = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        if (tune_visible_until_ms_ != 0) {
            if (GetTickCount64() >= tune_visible_until_ms_) {
                tune_visible_until_ms_ = 0;
            } else if (tune_texture_ != nullptr &&
                       tune_swapchain_ != XR_NULL_HANDLE &&
                       CopyIntoSwapchain(tune_swapchain_,
                                         tune_swapchain_image_,
                                         tune_texture_, &tune_upload_)) {
                tune.layerFlags =
                    XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                tune.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                tune.subImage.swapchain = tune_swapchain_;
                tune.subImage.imageRect = {
                    {0, 0}, {(int32_t)kTuneWidth, (int32_t)kTuneHeight}};
                tune.space = view_space_;
                tune.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
                // ~25 degrees below the view center at 1.2 m - under the
                // HUD quad's bottom edge (1.5 m / 60 degrees, 4:3).
                tune.pose.position = {0.0f, -0.55f, -1.2f};
                tune.size.width = 0.62f;
                tune.size.height =
                    0.62f * (float)kTuneHeight / (float)kTuneWidth;
                add_layer(&tune, "tuning readout");
            }
        }

        // Teleport menu (ShowMenuText): a head-locked list quad at the view
        // center while open; rasterized only on ShowMenuText, re-submitted
        // here.
        XrCompositionLayerQuad tele = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        if (tele_visible_ && tele_texture_ != nullptr &&
            tele_swapchain_ != XR_NULL_HANDLE &&
            CopyIntoSwapchain(tele_swapchain_, tele_swapchain_image_,
                              tele_texture_, &tele_upload_)) {
            tele.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            tele.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            tele.subImage.swapchain = tele_swapchain_;
            tele.subImage.imageRect = {
                {0, 0}, {(int32_t)kTeleWidth, (int32_t)kTeleHeight}};
            tele.space = view_space_;
            tele.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
            tele.pose.position = {0.0f, -0.05f, -1.1f};
            tele.size.width = 0.55f;
            tele.size.height = 0.55f * (float)kTeleHeight / (float)kTeleWidth;
            add_layer(&tele, "teleport list");
        }

        // Panels (ShowPanel): quads at the pose their owner gave, composited
        // over everything while shown. Highest slot first, so a lower slot
        // (the keyboard) lands on top. A slot in a grip's action space is
        // placed by the runtime from that controller's latest pose at each
        // display refresh; without the space (no controller actions) it is
        // not drawn, since its pose means nothing in LOCAL space.
        XrCompositionLayerQuad panel_quads[kPanelSlots];
        for (int slot = kPanelSlots - 1; slot >= 0; slot--) {
            const Panel& p = panels_[slot];
            XrCompositionLayerQuad& panel = panel_quads[slot];
            panel = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            const XrSpace space =
                p.space_hand < 0 ? local_space_ : grip_space_[p.space_hand];
            if (!p.visible || p.texture == nullptr ||
                p.swapchain == XR_NULL_HANDLE || space == XR_NULL_HANDLE ||
                !CopyIntoSwapchain(p.swapchain, p.swapchain_image, p.texture,
                                   &p.upload))
                continue;
            panel.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            panel.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            panel.subImage.swapchain = p.swapchain;
            panel.subImage.imageRect = {
                {0, 0}, {(int32_t)p.width, (int32_t)p.height}};
            panel.space = space;
            panel.pose = p.pose;
            panel.size.width = p.width_m;
            panel.size.height = p.width_m * (float)p.height / (float)p.width;
            add_layer(&panel, PanelName(slot));
        }

        // The keyboard's hand rays (SetPanelRay): one thin quad per hand
        // over the shared beam texture, after the panels so they read on
        // top of them, only while the keyboard's panel is up.
        XrCompositionLayerQuad rays[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD},
                                          {XR_TYPE_COMPOSITION_LAYER_QUAD}};
        if (panels_[kPanelKeyboard].visible &&
            (ray_visible_[0] || ray_visible_[1]) &&
            EnsureRayTexture() &&
            CopyIntoSwapchain(ray_swapchain_, ray_swapchain_image_, ray_texture_)) {
            for (int h = 0; h < 2; h++) {
                if (!ray_visible_[h])
                    continue;
                XrCompositionLayerQuad& q = rays[h];
                q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                q.subImage.swapchain = ray_swapchain_;
                q.subImage.imageRect = {{0, 0}, {(int32_t)RAY_TEX_W, (int32_t)RAY_TEX_H}};
                q.space = local_space_;
                q.pose = ray_pose_[h];
                q.size.width = ray_width_[h];
                q.size.height = ray_length_[h];
                add_layer(&q, h == 0 ? "left beam" : "right beam");
            }
        }

        // The padding quad. Wine's OpenXR bridge copies the layer list for
        // the host runtime and sizes every layer's copy from the FIRST
        // layer's type. With the projection layer first (the smaller
        // structure), each quad after it overruns its copy and overwrites
        // the pose of the quad before it, and the runtime rejects the whole
        // frame with XR_ERROR_POSE_INVALID. A quad first makes every copy
        // quad-sized, so a small, fully transparent quad goes ahead of the
        // world layer whenever quads follow it. It is drawn below the world
        // layer and shows nothing.
        XrCompositionLayerQuad pad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        if (PadWanted() && layer_count >= 2 && layer_count < layer_cap &&
            layers[0]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION &&
            EnsurePadTexture() &&
            CopyIntoSwapchain(pad_swapchain_, pad_swapchain_image_, pad_texture_)) {
            pad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            pad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            pad.subImage.swapchain = pad_swapchain_;
            pad.subImage.imageRect = {
                {0, 0}, {(int32_t)kPadSize, (int32_t)kPadSize}};
            // Head-locked, 1 cm across, 1 m straight ahead.
            pad.space = view_space_;
            pad.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
            pad.pose.position = {0.0f, 0.0f, -1.0f};
            pad.size.width = pad.size.height = 0.01f;
            for (uint32_t i = layer_count; i > 0; i--) {
                layers[i] = layers[i - 1];
                layer_names[i] = layer_names[i - 1];
            }
            layers[0] = (const XrCompositionLayerBaseHeader*)&pad;
            layer_names[0] = "padding";
            layer_count++;
        }

        XrResult xr = XR_SUCCESS;
        if (threaded) {
            if (!FinishCopies())
                return false;
            xr = PublishUpdate(pictures, placed, layers, layer_count);
        } else {
            XrFrameEndInfo end = {XR_TYPE_FRAME_END_INFO};
            end.displayTime = predicted_display_time_;
            end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            end.layerCount = layer_count;
            end.layers = layers;
            xr = xrEndFrame(session_, &end);
        }
        LogSubmit(xr, layers, layer_names, layer_count);
        if (XR_FAILED(xr)) {
            if (xr != last_submit_error_) {
                last_submit_error_ = xr;
                SetStatus("xrEndFrame error %d", (int)xr);
                probe::Log("openxr: %s", status_);
            }
            return false;
        }
        if (last_submit_error_ != XR_SUCCESS) {
            last_submit_error_ = XR_SUCCESS;
            SetStatus("OpenXR running, submitting");
        }
        // Submit cadence every 300 frames. LogRaw skips the probe line cap,
        // which per-draw capture exhausts in seconds.
        if (++submit_count_ % 300 == 0) {
            const DWORD now = GetTickCount();
            if (submit_window_start_ != 0)
                probe::LogRaw("openxr: 300 submits in %lu ms (%.1f fps)",
                              now - submit_window_start_,
                              300000.0f / (float)(now - submit_window_start_));
            submit_window_start_ = now;
        }
        return true;
    }

    void WaitPoses() override {
        if (!ready_)
            return;
        PumpEvents();
        if (!session_running_)
            return;
        if (thread_ != nullptr) {
            PosesForNextUpdate();
            return;
        }
        if (frame_open_) {
            // SubmitFrame was skipped (e.g. targets not attached yet):
            // close the dangling frame so wait/begin stay paired.
            EndFrameEmpty();
        }
        XrFrameState state = {XR_TYPE_FRAME_STATE};
        XrFrameWaitInfo wait = {XR_TYPE_FRAME_WAIT_INFO};
        PERF_NEXT(XrWait);  // the caller's block closes it on every return
        if (XR_FAILED(xrWaitFrame(session_, &wait, &state)))
            return;
        PERF_NEXT(WaitPoses);
        XrFrameBeginInfo begin = {XR_TYPE_FRAME_BEGIN_INFO};
        if (XR_FAILED(xrBeginFrame(session_, &begin)))
            return;
        frame_open_ = true;
        predicted_display_time_ = state.predictedDisplayTime;

        // Controller state once per frame, before the view locates so their
        // keep-last-pose early returns never starve input.
        SyncActions();
        LocatePoses();
    }

    // Locate what the game will render the NEXT frame with, for
    // predicted_display_time_; these same values are what SubmitFrame stamps
    // on that frame's layer.
    void LocatePoses() {
        XrViewState view_state = {XR_TYPE_VIEW_STATE};
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        XrViewLocateInfo locate = {XR_TYPE_VIEW_LOCATE_INFO};
        locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locate.displayTime = predicted_display_time_;
        locate.space = local_space_;
        uint32_t count = 0;
        if (XR_FAILED(xrLocateViews(session_, &locate, &view_state, 2, &count, views)) ||
            count != 2)
            return;
        const XrViewStateFlags need =
            XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        if ((view_state.viewStateFlags & need) != need)
            return;  // keep last good pose
        XrSpaceLocation head = {XR_TYPE_SPACE_LOCATION};
        if (XR_FAILED(xrLocateSpace(view_space_, local_space_,
                                    predicted_display_time_, &head)) ||
            (head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) == 0)
            return;
        // Raw head pose in LOCAL space, kept for the menu anchor capture.
        head_xr_pose_ = head.pose;
        head_xr_valid_ = true;

        // Over-render margin: widen the FOV the game renders with and stamp
        // the layer with the same value (a mismatch mis-warps). Applied
        // here, where the projection, HUD remap and layer stamp all read.
        if (config.fov_margin > 1.001f) {
            for (int eye = 0; eye < 2; eye++) {
                XrFovf& fov = views[eye].fov;
                fov.angleLeft = atanf(tanf(fov.angleLeft) * config.fov_margin);
                fov.angleRight = atanf(tanf(fov.angleRight) * config.fov_margin);
                fov.angleUp = atanf(tanf(fov.angleUp) * config.fov_margin);
                fov.angleDown = atanf(tanf(fov.angleDown) * config.fov_margin);
            }
        }
        for (int eye = 0; eye < 2; eye++)
            render_view_[eye] = views[eye];
        render_views_valid_ = true;

        // Game-convention matrices (mirrors the OpenVR backend's math).
        // Meters first for the HUD inputs, then game units for the views.
        const D3DMATRIX head_m = FromXrPose(head.pose, 1.0f);
        head_pose_ = FromXrPose(head.pose, config.world_scale);
        head_pose_valid_ = true;
        const D3DMATRIX head_inverse = RigidInverse(head_pose_);
        for (int eye = 0; eye < 2; eye++) {
            const D3DMATRIX eye_m = FromXrPose(views[eye].pose, 1.0f);
            const D3DMATRIX eye_to_head_m = Multiply(eye_m, RigidInverse(head_m));
            eye_offset_m_[eye][0] = eye_to_head_m._41;
            eye_offset_m_[eye][1] = eye_to_head_m._42;
            eye_offset_m_[eye][2] = eye_to_head_m._43;
            eye_to_head_[eye] = eye_to_head_m;
            eye_to_head_[eye]._41 *= config.world_scale;
            eye_to_head_[eye]._42 *= config.world_scale;
            eye_to_head_[eye]._43 *= config.world_scale;
            eye_view_append_[eye] =
                Multiply(head_inverse, RigidInverse(eye_to_head_[eye]));
            // y-up view tangents, directly (OpenXR angles are y-up signed).
            raw_tangent_[eye][0] = tanf(views[eye].fov.angleLeft);
            raw_tangent_[eye][1] = tanf(views[eye].fov.angleRight);
            raw_tangent_[eye][2] = tanf(views[eye].fov.angleUp);
            raw_tangent_[eye][3] = tanf(views[eye].fov.angleDown);
        }
        eye_data_valid_ = true;
    }

    void GetEyeViewAppend(int eye, D3DMATRIX& out) override {
        out = eye_view_append_[eye & 1];
    }

    bool GetHeadPose(D3DMATRIX& out) override {
        if (!head_pose_valid_)
            return false;
        out = head_pose_;
        return true;
    }

    void GetEyeToHead(int eye, D3DMATRIX& out) override {
        out = eye_to_head_[eye & 1];
    }

    int PlannedPictures() override { return Between() ? plan_.count : 1; }

    float PictureFraction(int picture) override {
        if (!Between() || picture < 0 || picture >= plan_.count)
            return 1.0f;
        plan_asked_ = true;
        return (float)plan_.fraction[StepOf(picture)];
    }

    int WantedPictures() override {
        if (!thread_mode_)
            return 1;
        ScopedLock share(&share_);
        if (thread_ == nullptr || grid_.index < 20)
            return 0;
        return smoothplan::Wanted(grid_.period, PictureLimit());
    }

    void SetPictureDivider(int refreshes) override { divider_least_ = refreshes; }

    void SetQuadPainting(bool on) override { paint_quads_.store(on); }
    void SetHudSmoothing(bool on) override { smooth_hud_.store(on); }

    double UpdateSpan() const override {
        return thread_ != nullptr && plan_.valid ? planner_.Length() : 0.0;
    }


    void NoteUpdateWork(double seconds) override { update_work_ = seconds; }
    void SetPictureGovernor(bool on) override { govern_ = on; }

    // Kept until changed. Only the frame thread shows more than one.
    void SetPictureCount(int count) override { picture_count_ = count; }

    bool GetPictureHead(int picture, D3DMATRIX& out) override {
        if (picture == 0)
            return GetHeadPose(out);
        if (!Between() || picture < 0 || picture >= plan_.count)
            return false;
        out = between_head_[picture];
        return true;
    }

    bool GetPictureHand(int picture, int hand, D3DMATRIX& out) override {
        if (!Between() || picture < 0 || picture >= plan_.count || !picture_hand_valid_[hand & 1])
            return false;
        out = picture_hand_[picture][hand & 1];
        return true;
    }

    bool PollRecentered() override {
        const bool was = recentered_;
        recentered_ = false;
        return was;
    }

    void GetEyeProjection(int eye, D3DMATRIX& out) override {
        out = Identity();
        const float n = config.near_m * config.world_scale;
        const float f = config.far_m * config.world_scale;
        eye &= 1;
        float left = -1.0f, right = 1.0f, up = 1.0f, down = -1.0f;
        if (eye_data_valid_) {
            left = raw_tangent_[eye][0];
            right = raw_tangent_[eye][1];
            up = raw_tangent_[eye][2];
            down = raw_tangent_[eye][3];
        }
        out._11 = 2.0f / (right - left);
        out._22 = 2.0f / (up - down);
        out._44 = 0.0f;
        // Right-handed, -z forward, z clip [0,1] - the game's convention,
        // as in the OpenVR backend.
        out._31 = (right + left) / (right - left);
        out._32 = (up + down) / (up - down);
        out._33 = f / (n - f);
        out._34 = -1.0f;
        out._43 = n * f / (n - f);
    }

    void GetHudRemap(int eye, UINT eye_width, UINT eye_height,
                     float& scale_x, float& offset_x,
                     float& scale_y, float& offset_y) override {
        // Identical math to the OpenVR backend (same y-up tangent and
        // eye-offset inputs); see there for the derivation.
        scale_x = eye_width / 640.0f;
        offset_x = 0.0f;
        scale_y = eye_height / 480.0f;
        offset_y = 0.0f;
        eye &= 1;
        if (!eye_data_valid_)
            return;
        const float l = raw_tangent_[eye][0], r = raw_tangent_[eye][1];
        const float up = raw_tangent_[eye][2], down = raw_tangent_[eye][3];
        const float tx = eye_offset_m_[eye][0];
        const float ty = eye_offset_m_[eye][1];
        const float dist = config.hud_distance_m + eye_offset_m_[eye][2];
        if (dist < 0.05f || r - l < 1e-3f || up - down < 1e-3f)
            return;
        const float half_w = config.hud_distance_m *
                             tanf(config.hud_width_deg * (3.14159265f / 360.0f));
        const float half_h = half_w * (480.0f / 640.0f);
        const float cy = config.hud_distance_m *
                         tanf(config.hud_height_deg * (3.14159265f / 180.0f));
        auto ndc_x = [&](float u) {
            const float tan_x = (u * half_w - tx) / dist;
            return (2.0f * tan_x - r - l) / (r - l);
        };
        auto ndc_y = [&](float v) {
            const float tan_y = (cy + v * half_h - ty) / dist;
            return (2.0f * tan_y - up - down) / (up - down);
        };
        const float px_left = (ndc_x(-1.0f) + 1.0f) * 0.5f * eye_width;
        const float px_right = (ndc_x(+1.0f) + 1.0f) * 0.5f * eye_width;
        const float py_top = (1.0f - ndc_y(+1.0f)) * 0.5f * eye_height;
        const float py_bottom = (1.0f - ndc_y(-1.0f)) * 0.5f * eye_height;
        scale_x = (px_right - px_left) / 640.0f;
        offset_x = px_left;
        scale_y = (py_bottom - py_top) / 480.0f;
        offset_y = py_top;
    }

    bool GetHandPose(int hand, D3DMATRIX& out) override {
        if (!hand_pose_valid_[hand & 1])
            return false;
        out = hand_pose_[hand & 1];
        return true;
    }

    bool GetHandAimPose(int hand, D3DMATRIX& out) override {
        if (!aim_pose_valid_[hand & 1])
            return false;
        out = aim_pose_[hand & 1];
        return true;
    }

    void HapticPulse(int hand, float seconds, float amplitude) override {
        const bool applied = input_focused_ && seconds > 0.0f;
        if (!applied)
            return;
        if (amplitude < 0.0f) amplitude = 0.0f;
        if (amplitude > 1.0f) amplitude = 1.0f;
        Pulse(hand, (XrDuration)(seconds * 1.0e9), amplitude);
        // Arm the defensive stop (StopStalePulses): the latest end wins.
        const int h = hand & 1;
        const double end = vrmod::NowSeconds() + (double)seconds;
        if (!pulse_live_[h] || end > pulse_end_[h])
            pulse_end_[h] = end;
        pulse_live_[h] = true;
    }


    // Tuning readout (psobbvr_hotkeys.hpp): rasterize two text lines into
    // a small texture shown as a head-locked quad below the HUD for
    // `seconds`. Render thread, as SubmitFrame; the swapchain and texture are
    // created on first use and live until ReleaseSwapchains.
    void ShowTuneText(const char* line1, const char* line2,
                      float seconds) override {
        if (!ready_ || d3d11_device_ == nullptr || swapchain_format_ == 0)
            return;
        if (tune_swapchain_ == XR_NULL_HANDLE) {
            if (!CreateOneSwapchain(kTuneWidth, kTuneHeight, tune_swapchain_,
                                    tune_swapchain_image_,
                                    tune_swapchain_image_count_)) {
                probe::Log("openxr: tune swapchain creation failed");
                return;
            }
        }
        if (tune_texture_ == nullptr) {
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = kTuneWidth;
            desc.Height = kTuneHeight;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = (DXGI_FORMAT)swapchain_format_;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(d3d11_device_->CreateTexture2D(&desc, nullptr,
                                                      &tune_texture_))) {
                probe::Log("openxr: tune texture creation failed");
                return;
            }
        }
        RasterizeTuneText(line1, line2);
        tune_visible_until_ms_ =
            GetTickCount64() + (ULONGLONG)(seconds * 1000.0f);
    }

    // Teleport menu (psobbvr_teleport.hpp): rasterize a title + item list
    // into its own texture and keep the quad up until HideMenuText. Same
    // render-thread/lazy-creation contract as ShowTuneText above.
    void ShowMenuText(const char* title, const char* const* items, int count,
                      int selected) override {
        if (!ready_ || d3d11_device_ == nullptr || swapchain_format_ == 0)
            return;
        if (tele_swapchain_ == XR_NULL_HANDLE) {
            if (!CreateOneSwapchain(kTeleWidth, kTeleHeight, tele_swapchain_,
                                    tele_swapchain_image_,
                                    tele_swapchain_image_count_)) {
                probe::Log("openxr: teleport swapchain creation failed");
                return;
            }
        }
        if (tele_texture_ == nullptr) {
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = kTeleWidth;
            desc.Height = kTeleHeight;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = (DXGI_FORMAT)swapchain_format_;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(d3d11_device_->CreateTexture2D(&desc, nullptr,
                                                      &tele_texture_))) {
                probe::Log("openxr: teleport texture creation failed");
                return;
            }
        }
        RasterizeMenuText(title, items, count, selected);
        tele_visible_ = true;
    }

    // Panels (the keyboard, the spell wheel): upload the caller's
    // straight-alpha BGRA image into the slot's texture (resources created
    // lazily, recreated on a size change) and pin the quad at the given
    // tracking-space pose. Render thread, like ShowMenuText.
    void ShowPanel(int slot, const uint32_t* bgra, UINT width, UINT height,
                   const D3DMATRIX& pose_m, float width_m) override {
        if (slot < 0 || slot >= kPanelSlots)
            return;
        if (!ready_ || d3d11_device_ == nullptr || swapchain_format_ == 0 ||
            bgra == nullptr || width == 0 || height == 0)
            return;
        Panel& p = panels_[slot];
        if (p.swapchain != XR_NULL_HANDLE &&
            (p.width != width || p.height != height)) {
            diag::Log("openxr: panel %d (%s) resized %ux%u -> %ux%u, recreating",
                      slot, PanelName(slot), p.width, p.height, width, height);
            ReleasePanel(slot);
        }
        if (p.swapchain == XR_NULL_HANDLE) {
            if (!CreateOneSwapchain(width, height, p.swapchain,
                                    p.swapchain_image,
                                    p.swapchain_image_count)) {
                // Once per slot until a creation succeeds: ShowPanel is
                // re-called on every content change.
                if (!p.failure_logged)
                    diag::Log("openxr: panel %d (%s) swapchain creation failed (%ux%u)",
                              slot, PanelName(slot), width, height);
                p.failure_logged = true;
                return;
            }
            p.width = width;
            p.height = height;
            p.failure_logged = false;
            diag::Log("openxr: panel %d (%s) swapchain created %ux%u (%u images)",
                      slot, PanelName(slot), width, height,
                      p.swapchain_image_count);
        }
        if (p.texture == nullptr) {
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = (DXGI_FORMAT)swapchain_format_;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(d3d11_device_->CreateTexture2D(&desc, nullptr,
                                                      &p.texture))) {
                p.texture = nullptr;
                if (!p.failure_logged)
                    diag::Log("openxr: panel %d (%s) texture creation failed (%ux%u)",
                              slot, PanelName(slot), width, height);
                p.failure_logged = true;
                return;
            }
            p.failure_logged = false;
        }
        UploadImage(p.texture, bgra, width, height, p.upload);
        p.pose = ToXrPose(pose_m);
        p.width_m = width_m;
        p.visible = true;
    }

    void HidePanel(int slot) override {
        if (slot < 0 || slot >= kPanelSlots)
            return;
        panels_[slot].visible = false;
        // The rays are the keyboard's: they go with its panel only.
        if (slot == kPanelKeyboard)
            ray_visible_[0] = ray_visible_[1] = false;
    }

    void SetPanelPose(int slot, const D3DMATRIX& pose_m) override {
        if (slot < 0 || slot >= kPanelSlots)
            return;
        panels_[slot].pose = ToXrPose(pose_m);
    }

    void SetPanelSpace(int slot, int hand) override {
        if (slot < 0 || slot >= kPanelSlots)
            return;
        if (hand < -1 || hand > 1)
            hand = -1;
        Panel& p = panels_[slot];
        if (p.space_hand == hand)
            return;
        p.space_hand = hand;
        diag::Log("openxr: panel %d (%s) placed in %s", slot, PanelName(slot),
                  hand < 0 ? "tracking space" : hand == 0 ? "the left grip's space"
                                                          : "the right grip's space");
    }

    bool PanelVisible(int slot) const override {
        return slot >= 0 && slot < kPanelSlots && panels_[slot].visible;
    }

    static const char* PanelName(int slot) {
        return slot == kPanelKeyboard ? "keyboard"
             : slot == kPanelWheel    ? "wheel"
                                      : "?";
    }

    // The keyboard's hand rays: remember each hand's beam for EndFrame.
    void SetPanelRay(int hand, bool visible, const D3DMATRIX& pose_m,
                     float length_m, float width_m) override {
        if (hand < 0 || hand > 1)
            return;
        ray_visible_[hand] = visible && length_m > 0.0f && width_m > 0.0f;
        if (!ray_visible_[hand])
            return;
        ray_pose_[hand] = ToXrPose(pose_m);
        ray_length_[hand] = length_m;
        ray_width_[hand] = width_m;
    }

    // The beam texture (straight-alpha BGRA, RAY_TEX_W across the beam x
    // RAY_TEX_H along it, row 0 = the hand end): a bright pale-cyan core
    // fading to clear at the edges, and thinning a little toward the
    // tip. Built once, lazily, with its own quad swapchain.
    static constexpr UINT RAY_TEX_W = 16, RAY_TEX_H = 256;
    bool EnsureRayTexture() {
        if (ray_texture_ != nullptr && ray_swapchain_ != XR_NULL_HANDLE)
            return true;
        if (!ready_ || d3d11_device_ == nullptr || swapchain_format_ == 0)
            return false;
        if (ray_swapchain_ == XR_NULL_HANDLE &&
            !CreateOneSwapchain(RAY_TEX_W, RAY_TEX_H, ray_swapchain_,
                                ray_swapchain_image_, ray_swapchain_image_count_)) {
            probe::Log("openxr: keyboard ray swapchain creation failed");
            return false;
        }
        if (ray_texture_ == nullptr) {
            static uint32_t px[RAY_TEX_W * RAY_TEX_H];
            for (UINT y = 0; y < RAY_TEX_H; y++) {
                const float along = ((float)y + 0.5f) / (float)RAY_TEX_H;
                for (UINT x = 0; x < RAY_TEX_W; x++) {
                    const float across = ((float)x + 0.5f) / (float)RAY_TEX_W * 2.0f - 1.0f;
                    float core = 1.0f - across * across;
                    core *= core;
                    const float a = core * (0.9f - 0.5f * along);
                    const uint32_t A = (uint32_t)(a * 255.0f + 0.5f);
                    const uint32_t R = (uint32_t)(90.0f + 165.0f * core);
                    const uint32_t G = (uint32_t)(200.0f + 55.0f * core);
                    const uint32_t B = 255u;
                    px[y * RAY_TEX_W + x] = (A << 24) | (R << 16) | (G << 8) | B;
                }
            }
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = RAY_TEX_W;
            desc.Height = RAY_TEX_H;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = (DXGI_FORMAT)swapchain_format_;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init = {px, RAY_TEX_W * 4, 0};
            if (FAILED(d3d11_device_->CreateTexture2D(&desc, &init, &ray_texture_))) {
                probe::Log("openxr: keyboard ray texture creation failed");
                ray_texture_ = nullptr;
                return false;
            }
        }
        return true;
    }

    // Whether SubmitFrame puts the padding quad first ([vr] layer_pad:
    // 0 never, 1 under Wine / Proton, 2 on any system).
    static bool PadWanted() {
        return config.layer_pad >= 2 ||
               (config.layer_pad == 1 && WineVersion() != nullptr);
    }

    // The padding quad's image: kPadSize square, every pixel zero (clear
    // under straight and premultiplied alpha alike). Built once, lazily,
    // with its own quad swapchain; a failure is logged once and not
    // retried.
    static constexpr UINT kPadSize = 16;
    bool EnsurePadTexture() {
        if (pad_texture_ != nullptr && pad_swapchain_ != XR_NULL_HANDLE)
            return true;
        if (pad_failed_ || !ready_ || d3d11_device_ == nullptr ||
            swapchain_format_ == 0)
            return false;
        if (pad_swapchain_ == XR_NULL_HANDLE &&
            !CreateOneSwapchain(kPadSize, kPadSize, pad_swapchain_,
                                pad_swapchain_image_, pad_swapchain_image_count_)) {
            pad_failed_ = true;
            diag::Log("openxr: padding quad swapchain creation failed - the "
                      "layer list goes out without it");
            return false;
        }
        if (pad_texture_ == nullptr) {
            static const uint32_t px[kPadSize * kPadSize] = {};
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = kPadSize;
            desc.Height = kPadSize;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = (DXGI_FORMAT)swapchain_format_;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init = {px, kPadSize * 4, 0};
            if (FAILED(d3d11_device_->CreateTexture2D(&desc, &init, &pad_texture_))) {
                pad_texture_ = nullptr;
                pad_failed_ = true;
                diag::Log("openxr: padding quad texture creation failed - the "
                          "layer list goes out without it");
                return false;
            }
        }
        diag::Log("openxr: padding quad ready (%ux%u, transparent) - it goes "
                  "first in the layer list when panels follow the world layer",
                  kPadSize, kPadSize);
        return true;
    }

    void ReleasePad() {
        DestroySwapchain(pad_swapchain_);
        pad_swapchain_image_count_ = 0;
        memset(pad_swapchain_image_, 0, sizeof(pad_swapchain_image_));
        if (pad_texture_ != nullptr) {
            pad_texture_->Release();
            pad_texture_ = nullptr;
        }
        pad_failed_ = false;
    }

    void ReleaseRays() {
        DestroySwapchain(ray_swapchain_);
        ray_swapchain_image_count_ = 0;
        memset(ray_swapchain_image_, 0, sizeof(ray_swapchain_image_));
        if (ray_texture_ != nullptr) {
            ray_texture_->Release();
            ray_texture_ = nullptr;
        }
        ray_visible_[0] = ray_visible_[1] = false;
    }

    // Free one slot's swapchain and texture and hide it. The keyboard's
    // slot takes the rays with it.
    void ReleasePanel(int slot) {
        if (slot < 0 || slot >= kPanelSlots)
            return;
        if (slot == kPanelKeyboard)
            ReleaseRays();
        Panel& p = panels_[slot];
        const bool had = p.swapchain != XR_NULL_HANDLE || p.texture != nullptr;
        DestroySwapchain(p.swapchain);
        p.swapchain_image_count = 0;
        memset(p.swapchain_image, 0, sizeof(p.swapchain_image));
        if (p.texture != nullptr) {
            p.texture->Release();
            p.texture = nullptr;
        }
        p.width = p.height = 0;
        p.visible = false;
        if (had)
            diag::Log("openxr: panel %d (%s) released", slot, PanelName(slot));
    }

    // Game-convention rigid transform (row-vector, translation in meters)
    // -> XrPosef: the inverse of FromXrPose(pose, 1.0f) (standard
    // rotation-matrix-to-quaternion, largest-component form, on the
    // row-vector layout).
    static XrPosef ToXrPose(const D3DMATRIX& r) {
        XrPosef p;
        const float tr = r._11 + r._22 + r._33;
        float x, y, z, w;
        if (tr > 0.0f) {
            const float s = sqrtf(tr + 1.0f) * 2.0f;
            w = 0.25f * s;
            x = (r._23 - r._32) / s;
            y = (r._31 - r._13) / s;
            z = (r._12 - r._21) / s;
        } else if (r._11 > r._22 && r._11 > r._33) {
            const float s = sqrtf(1.0f + r._11 - r._22 - r._33) * 2.0f;
            w = (r._23 - r._32) / s;
            x = 0.25f * s;
            y = (r._12 + r._21) / s;
            z = (r._13 + r._31) / s;
        } else if (r._22 > r._33) {
            const float s = sqrtf(1.0f + r._22 - r._11 - r._33) * 2.0f;
            w = (r._31 - r._13) / s;
            x = (r._12 + r._21) / s;
            y = 0.25f * s;
            z = (r._23 + r._32) / s;
        } else {
            const float s = sqrtf(1.0f + r._33 - r._11 - r._22) * 2.0f;
            w = (r._12 - r._21) / s;
            x = (r._13 + r._31) / s;
            y = (r._23 + r._32) / s;
            z = 0.25f * s;
        }
        const float n = sqrtf(x * x + y * y + z * z + w * w);
        p.orientation = {x / n, y / n, z / n, w / n};
        p.position = {r._41, r._42, r._43};
        return p;
    }

    void HideMenuText() override { tele_visible_ = false; }

    bool GetControllerState(ControllerState& out) override {
        if (!actions_ready_ || !input_focused_)
            return false;
        out = cs_;
        return true;
    }

    const char* StatusLine() const override { return status_; }


private:
    // ---- OpenXR actions (controller input) ---------------------------------
    //
    // Action set, per-profile suggested bindings, action spaces, per-frame
    // sync. Button/trigger edges are always logged; the developer build
    // can add a once-a-second state summary. Haptics are driven game-side through
    // HapticPulse.

    static const char* SessionStateName(XrSessionState s) {
        switch (s) {
            case XR_SESSION_STATE_IDLE: return "IDLE";
            case XR_SESSION_STATE_READY: return "READY";
            case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
            case XR_SESSION_STATE_VISIBLE: return "VISIBLE";
            case XR_SESSION_STATE_FOCUSED: return "FOCUSED";
            case XR_SESSION_STATE_STOPPING: return "STOPPING";
            case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
            case XR_SESSION_STATE_EXITING: return "EXITING";
            default: return "UNKNOWN";
        }
    }

    bool InitActions() {
        if (XR_FAILED(xrStringToPath(instance_, "/user/hand/left", &hand_path_[0])) ||
            XR_FAILED(xrStringToPath(instance_, "/user/hand/right", &hand_path_[1])))
            return false;

        XrActionSetCreateInfo asci = {XR_TYPE_ACTION_SET_CREATE_INFO};
        strcpy_s(asci.actionSetName, "gameplay");
        strcpy_s(asci.localizedActionSetName, "Gameplay");
        if (XR_FAILED(xrCreateActionSet(instance_, &asci, &action_set_))) {
            diag::Log("xrinput: xrCreateActionSet failed");
            return false;
        }
        const struct {
            XrAction* out;
            const char* name;
            const char* loc;
            XrActionType type;
        } defs[] = {
            {&act_grip_pose_, "grip_pose", "Hand grip pose", XR_ACTION_TYPE_POSE_INPUT},
            {&act_aim_pose_, "aim_pose", "Hand aim pose", XR_ACTION_TYPE_POSE_INPUT},
            {&act_trigger_, "trigger", "Trigger", XR_ACTION_TYPE_FLOAT_INPUT},
            {&act_squeeze_, "squeeze", "Grip squeeze", XR_ACTION_TYPE_FLOAT_INPUT},
            {&act_stick_, "thumbstick", "Thumbstick", XR_ACTION_TYPE_VECTOR2F_INPUT},
            {&act_stick_click_, "thumbstick_click", "Thumbstick click", XR_ACTION_TYPE_BOOLEAN_INPUT},
            {&act_primary_, "button_primary", "A / X button", XR_ACTION_TYPE_BOOLEAN_INPUT},
            {&act_secondary_, "button_secondary", "B / Y button", XR_ACTION_TYPE_BOOLEAN_INPUT},
            {&act_menu_, "menu", "Menu button", XR_ACTION_TYPE_BOOLEAN_INPUT},
            {&act_haptic_, "haptic", "Haptic output", XR_ACTION_TYPE_VIBRATION_OUTPUT},
        };
        for (const auto& def : defs) {
            XrActionCreateInfo aci = {XR_TYPE_ACTION_CREATE_INFO};
            aci.actionType = def.type;
            strcpy_s(aci.actionName, def.name);
            strcpy_s(aci.localizedActionName, def.loc);
            aci.countSubactionPaths = 2;
            aci.subactionPaths = hand_path_;
            if (XR_FAILED(xrCreateAction(action_set_, &aci, def.out))) {
                diag::Log("xrinput: xrCreateAction(%s) failed", def.name);
                DestroyActions();
                return false;
            }
        }

        // Suggested bindings, most-specific profile first. The runtime picks
        // ONE profile per controller at runtime; SteamVR's per-app binding
        // UI can remap on top of whichever is active.
        struct Bind {
            XrAction a;
            const char* path;
        };
        // The G2 controllers' own profile (behind the hp extension): full
        // A/B/X/Y and analog squeeze.
        const Bind hp[] = {
            {act_grip_pose_, "/user/hand/left/input/grip/pose"},
            {act_grip_pose_, "/user/hand/right/input/grip/pose"},
            {act_aim_pose_, "/user/hand/left/input/aim/pose"},
            {act_aim_pose_, "/user/hand/right/input/aim/pose"},
            {act_trigger_, "/user/hand/left/input/trigger/value"},
            {act_trigger_, "/user/hand/right/input/trigger/value"},
            {act_squeeze_, "/user/hand/left/input/squeeze/value"},
            {act_squeeze_, "/user/hand/right/input/squeeze/value"},
            {act_stick_, "/user/hand/left/input/thumbstick"},
            {act_stick_, "/user/hand/right/input/thumbstick"},
            {act_stick_click_, "/user/hand/left/input/thumbstick/click"},
            {act_stick_click_, "/user/hand/right/input/thumbstick/click"},
            {act_primary_, "/user/hand/left/input/x/click"},
            {act_primary_, "/user/hand/right/input/a/click"},
            {act_secondary_, "/user/hand/left/input/y/click"},
            {act_secondary_, "/user/hand/right/input/b/click"},
            {act_menu_, "/user/hand/left/input/menu/click"},
            {act_menu_, "/user/hand/right/input/menu/click"},
            {act_haptic_, "/user/hand/left/output/haptic"},
            {act_haptic_, "/user/hand/right/output/haptic"},
        };
        // Classic WMR profile: no A/B/X/Y (those actions stay unbound
        // there - legal), squeeze is a click.
        const Bind wmr[] = {
            {act_grip_pose_, "/user/hand/left/input/grip/pose"},
            {act_grip_pose_, "/user/hand/right/input/grip/pose"},
            {act_aim_pose_, "/user/hand/left/input/aim/pose"},
            {act_aim_pose_, "/user/hand/right/input/aim/pose"},
            {act_trigger_, "/user/hand/left/input/trigger/value"},
            {act_trigger_, "/user/hand/right/input/trigger/value"},
            {act_squeeze_, "/user/hand/left/input/squeeze/click"},
            {act_squeeze_, "/user/hand/right/input/squeeze/click"},
            {act_stick_, "/user/hand/left/input/thumbstick"},
            {act_stick_, "/user/hand/right/input/thumbstick"},
            {act_stick_click_, "/user/hand/left/input/thumbstick/click"},
            {act_stick_click_, "/user/hand/right/input/thumbstick/click"},
            {act_menu_, "/user/hand/left/input/menu/click"},
            {act_menu_, "/user/hand/right/input/menu/click"},
            {act_haptic_, "/user/hand/left/output/haptic"},
            {act_haptic_, "/user/hand/right/output/haptic"},
        };
        // Meta/Oculus Touch (Quest). SteamVR also auto-maps FROM this
        // table for controller families we have no table for (Index,
        // Pico, Steam Frame). Touch has the menu button on the LEFT hand
        // only (the right has "system", runtime-reserved); A/B right, X/Y
        // left.
        const Bind touch[] = {
            {act_grip_pose_, "/user/hand/left/input/grip/pose"},
            {act_grip_pose_, "/user/hand/right/input/grip/pose"},
            {act_aim_pose_, "/user/hand/left/input/aim/pose"},
            {act_aim_pose_, "/user/hand/right/input/aim/pose"},
            {act_trigger_, "/user/hand/left/input/trigger/value"},
            {act_trigger_, "/user/hand/right/input/trigger/value"},
            {act_squeeze_, "/user/hand/left/input/squeeze/value"},
            {act_squeeze_, "/user/hand/right/input/squeeze/value"},
            {act_stick_, "/user/hand/left/input/thumbstick"},
            {act_stick_, "/user/hand/right/input/thumbstick"},
            {act_stick_click_, "/user/hand/left/input/thumbstick/click"},
            {act_stick_click_, "/user/hand/right/input/thumbstick/click"},
            {act_primary_, "/user/hand/left/input/x/click"},
            {act_primary_, "/user/hand/right/input/a/click"},
            {act_secondary_, "/user/hand/left/input/y/click"},
            {act_secondary_, "/user/hand/right/input/b/click"},
            {act_menu_, "/user/hand/left/input/menu/click"},
            {act_haptic_, "/user/hand/left/output/haptic"},
            {act_haptic_, "/user/hand/right/output/haptic"},
        };
        // HTC Vive wands. The trackpad stands in for the thumbstick (touch
        // position = deflection, click = stick click); squeeze is a click;
        // no A/B/X/Y, so those actions stay unbound (the [bindings] section
        // can move their game actions onto other chords).
        const Bind vive[] = {
            {act_grip_pose_, "/user/hand/left/input/grip/pose"},
            {act_grip_pose_, "/user/hand/right/input/grip/pose"},
            {act_aim_pose_, "/user/hand/left/input/aim/pose"},
            {act_aim_pose_, "/user/hand/right/input/aim/pose"},
            {act_trigger_, "/user/hand/left/input/trigger/value"},
            {act_trigger_, "/user/hand/right/input/trigger/value"},
            {act_squeeze_, "/user/hand/left/input/squeeze/click"},
            {act_squeeze_, "/user/hand/right/input/squeeze/click"},
            {act_stick_, "/user/hand/left/input/trackpad"},
            {act_stick_, "/user/hand/right/input/trackpad"},
            {act_stick_click_, "/user/hand/left/input/trackpad/click"},
            {act_stick_click_, "/user/hand/right/input/trackpad/click"},
            {act_menu_, "/user/hand/left/input/menu/click"},
            {act_menu_, "/user/hand/right/input/menu/click"},
            {act_haptic_, "/user/hand/left/output/haptic"},
            {act_haptic_, "/user/hand/right/output/haptic"},
        };
        // The khr/simple floor: poses + one button (select -> trigger).
        const Bind simple[] = {
            {act_grip_pose_, "/user/hand/left/input/grip/pose"},
            {act_grip_pose_, "/user/hand/right/input/grip/pose"},
            {act_aim_pose_, "/user/hand/left/input/aim/pose"},
            {act_aim_pose_, "/user/hand/right/input/aim/pose"},
            {act_trigger_, "/user/hand/left/input/select/click"},
            {act_trigger_, "/user/hand/right/input/select/click"},
            {act_menu_, "/user/hand/left/input/menu/click"},
            {act_menu_, "/user/hand/right/input/menu/click"},
            {act_haptic_, "/user/hand/left/output/haptic"},
            {act_haptic_, "/user/hand/right/output/haptic"},
        };
        auto suggest = [&](const char* profile, const Bind* binds, size_t n) {
            XrPath profile_path = XR_NULL_PATH;
            if (XR_FAILED(xrStringToPath(instance_, profile, &profile_path)))
                return false;
            XrActionSuggestedBinding sb[24];
            uint32_t count = 0;
            for (size_t i = 0; i < n && count < 24; i++) {
                XrPath p = XR_NULL_PATH;
                if (XR_FAILED(xrStringToPath(instance_, binds[i].path, &p)))
                    continue;
                sb[count].action = binds[i].a;
                sb[count].binding = p;
                count++;
            }
            XrInteractionProfileSuggestedBinding spb = {
                XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
            spb.interactionProfile = profile_path;
            spb.countSuggestedBindings = count;
            spb.suggestedBindings = sb;
            const XrResult r = xrSuggestInteractionProfileBindings(instance_, &spb);
            diag::Log("xrinput: bindings for %s: %s", profile,
                      XR_SUCCEEDED(r) ? "accepted" : "REJECTED");
            return XR_SUCCEEDED(r);
        };
        bool any = false;
        if (hp_profile_available_)
            any |= suggest("/interaction_profiles/hp/mixed_reality_controller",
                           hp, _countof(hp));
        any |= suggest("/interaction_profiles/oculus/touch_controller",
                       touch, _countof(touch));
        any |= suggest("/interaction_profiles/htc/vive_controller",
                       vive, _countof(vive));
        any |= suggest("/interaction_profiles/microsoft/motion_controller",
                       wmr, _countof(wmr));
        any |= suggest("/interaction_profiles/khr/simple_controller",
                       simple, _countof(simple));
        if (!any) {
            DestroyActions();
            return false;
        }

        XrSessionActionSetsAttachInfo attach = {
            XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        attach.countActionSets = 1;
        attach.actionSets = &action_set_;
        if (XR_FAILED(xrAttachSessionActionSets(session_, &attach))) {
            diag::Log("xrinput: xrAttachSessionActionSets failed");
            DestroyActions();
            return false;
        }
        for (int h = 0; h < 2; h++) {
            XrActionSpaceCreateInfo si = {XR_TYPE_ACTION_SPACE_CREATE_INFO};
            si.subactionPath = hand_path_[h];
            si.poseInActionSpace.orientation.w = 1.0f;
            si.action = act_grip_pose_;
            xrCreateActionSpace(session_, &si, &grip_space_[h]);
            si.action = act_aim_pose_;
            xrCreateActionSpace(session_, &si, &aim_space_[h]);
        }
        actions_ready_ = true;
        diag::Log("xrinput: action set attached (hp profile %s)",
                  hp_profile_available_ ? "enabled" : "unavailable");
        return true;
    }

    void DestroyActions() {
        for (int h = 0; h < 2; h++) {
            if (grip_space_[h] != XR_NULL_HANDLE) {
                xrDestroySpace(grip_space_[h]);
                grip_space_[h] = XR_NULL_HANDLE;
            }
            if (aim_space_[h] != XR_NULL_HANDLE) {
                xrDestroySpace(aim_space_[h]);
                aim_space_[h] = XR_NULL_HANDLE;
            }
        }
        if (action_set_ != XR_NULL_HANDLE) {
            xrDestroyActionSet(action_set_);  // destroys its actions too
            action_set_ = XR_NULL_HANDLE;
        }
        act_grip_pose_ = act_aim_pose_ = act_trigger_ = act_squeeze_ =
            act_stick_ = act_stick_click_ = act_primary_ = act_secondary_ =
                act_menu_ = act_haptic_ = XR_NULL_HANDLE;
        actions_ready_ = false;
    }

    void LogCurrentProfiles() {
        for (int h = 0; h < 2; h++) {
            XrInteractionProfileState st = {XR_TYPE_INTERACTION_PROFILE_STATE};
            if (XR_FAILED(xrGetCurrentInteractionProfile(session_, hand_path_[h], &st)))
                continue;
            char buf[256] = "(none - controller off or unbound)";
            if (st.interactionProfile != XR_NULL_PATH) {
                uint32_t n = 0;
                xrPathToString(instance_, st.interactionProfile, sizeof(buf), &n, buf);
            }
            diag::Log("xrinput: %s hand profile: %s", h ? "right" : "left", buf);
        }
    }

    // Every pulse is fixed-length and should end by itself; an explicit
    // xrStopHapticFeedback shortly after its end stops a motor the runtime
    // left running. Per frame from SyncActions.
    bool pulse_live_[2] = {false, false};
    double pulse_end_[2] = {0.0, 0.0};
    void StopStalePulses() {
        if (!actions_ready_)
            return;
        const double now = vrmod::NowSeconds();
        for (int h = 0; h < 2; h++) {
            if (!pulse_live_[h] || now < pulse_end_[h] + 0.05)
                continue;
            XrHapticActionInfo hai = {XR_TYPE_HAPTIC_ACTION_INFO};
            hai.action = act_haptic_;
            hai.subactionPath = hand_path_[h];
            NoteHapticResult("stop", h, xrStopHapticFeedback(session_, &hai));
            pulse_live_[h] = false;
        }
    }

    // A vibrate or stop the runtime did not take is logged, the first
    // HAPTIC_REFUSALS_LOGGED of them.
    static constexpr int HAPTIC_REFUSALS_LOGGED = 20;
    int haptic_refusals_ = 0;
    void NoteHapticResult(const char* what, int hand, XrResult r) {
        if (r == XR_SUCCESS || haptic_refusals_ >= HAPTIC_REFUSALS_LOGGED)
            return;
        haptic_refusals_++;
        diag::Log("haptics: %s on the %s hand returned %d%s", what,
                  hand ? "right" : "left", (int)r,
                  haptic_refusals_ == HAPTIC_REFUSALS_LOGGED
                      ? " (no further ones are logged)" : "");
    }

    XrResult Pulse(int hand, XrDuration duration_ns, float amplitude) {
        if (!actions_ready_)
            return XR_ERROR_RUNTIME_FAILURE;
        XrHapticVibration vib = {XR_TYPE_HAPTIC_VIBRATION};
        vib.duration = duration_ns;
        vib.frequency = XR_FREQUENCY_UNSPECIFIED;
        vib.amplitude = amplitude;
        XrHapticActionInfo hai = {XR_TYPE_HAPTIC_ACTION_INFO};
        hai.action = act_haptic_;
        hai.subactionPath = hand_path_[hand & 1];
        const XrResult r = xrApplyHapticFeedback(
            session_, &hai, reinterpret_cast<XrHapticBaseHeader*>(&vib));
        NoteHapticResult("vibrate", hand & 1, r);
        return r;
    }

    void SyncActions() {
        if (!actions_ready_ || !session_running_)
            return;
        StopStalePulses();
        XrActiveActionSet active = {};
        active.actionSet = action_set_;
        active.subactionPath = XR_NULL_PATH;
        XrActionsSyncInfo sync = {XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        const XrResult xr = xrSyncActions(session_, &sync);
        // XR_SESSION_NOT_FOCUSED is a success code meaning "no input for
        // you" (dashboard open, another app focused). Synthesized state
        // must DECAY TO NEUTRAL here, never latch - we stop reporting.
        const bool focused = (xr == XR_SUCCESS);
        if (focused != input_focused_) {
            input_focused_ = focused;
            diag::Log("xrinput: %s", focused
                          ? "input live (session focused)"
                          : "input suspended (session not focused - dashboard?)");
        }
        if (!focused) {
            cs_ = ControllerState();  // decay to neutral, never latch
            hand_pose_valid_[0] = hand_pose_valid_[1] = false;
            aim_pose_valid_[0] = aim_pose_valid_[1] = false;
            return;
        }
        if (!profiles_logged_) {
            profiles_logged_ = true;
            LogCurrentProfiles();
        }

        float pos[2][3] = {};
        float trig_v[2] = {}, sq_v[2] = {}, stick_v[2][2] = {};
        XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
        for (int h = 0; h < 2; h++) {
            const char* hand = h ? "right" : "left";
            gi.subactionPath = hand_path_[h];

            XrActionStatePose pose_state = {XR_TYPE_ACTION_STATE_POSE};
            gi.action = act_grip_pose_;
            xrGetActionStatePose(session_, &gi, &pose_state);
            const bool active_now = pose_state.isActive != XR_FALSE;
            if (active_now != ctl_active_[h]) {
                ctl_active_[h] = active_now;
                diag::Log("xrinput: %s controller %s", hand,
                          active_now ? "ACTIVE" : "inactive");
            }
            cs_.active[h] = active_now;

            XrActionStateFloat fs = {XR_TYPE_ACTION_STATE_FLOAT};
            gi.action = act_trigger_;
            xrGetActionStateFloat(session_, &gi, &fs);
            trig_v[h] = fs.currentState;
            gi.action = act_squeeze_;
            fs = {XR_TYPE_ACTION_STATE_FLOAT};
            xrGetActionStateFloat(session_, &gi, &fs);
            sq_v[h] = fs.currentState;
            XrActionStateVector2f vs = {XR_TYPE_ACTION_STATE_VECTOR2F};
            gi.action = act_stick_;
            xrGetActionStateVector2f(session_, &gi, &vs);
            stick_v[h][0] = vs.currentState.x;
            stick_v[h][1] = vs.currentState.y;
            cs_.trigger[h] = trig_v[h];
            cs_.squeeze[h] = sq_v[h];
            cs_.stick_x[h] = stick_v[h][0];
            cs_.stick_y[h] = stick_v[h][1];

            // Trigger edge (hysteresis) - logging only. No haptic echo
            // here: it would be weapon-blind (buzzing in menus). Haptics
            // live in psobbvr_haptics.hpp / psobbvr_gunfire.hpp /
            // psobbvr_controller.hpp, all through HapticPulse above.
            if (!trigger_down_[h] && trig_v[h] > 0.85f) {
                trigger_down_[h] = true;
                diag::Log("xrinput: %s trigger PULLED (%.2f)",
                          hand, trig_v[h]);
            } else if (trigger_down_[h] && trig_v[h] < 0.15f) {
                trigger_down_[h] = false;
                diag::Log("xrinput: %s trigger released", hand);
            }

            const struct {
                XrAction a;
                const char* name;
                bool* prev;
            } buttons[] = {
                {act_stick_click_, "stick-click", &prev_stick_click_[h]},
                {act_primary_, h ? "A" : "X", &prev_primary_[h]},
                {act_secondary_, h ? "B" : "Y", &prev_secondary_[h]},
                {act_menu_, "menu", &prev_menu_[h]},
            };
            for (const auto& btn : buttons) {
                XrActionStateBoolean bs = {XR_TYPE_ACTION_STATE_BOOLEAN};
                gi.action = btn.a;
                xrGetActionStateBoolean(session_, &gi, &bs);
                const bool now = bs.currentState != XR_FALSE;
                if (now != *btn.prev) {
                    *btn.prev = now;
                    diag::Log("xrinput: %s %s %s", hand, btn.name,
                              now ? "pressed" : "released");
                }
                if (btn.a == act_stick_click_) cs_.stick_click[h] = now;
                else if (btn.a == act_primary_) cs_.primary[h] = now;
                else if (btn.a == act_secondary_) cs_.secondary[h] = now;
                else if (btn.a == act_menu_) cs_.menu[h] = now;
            }

            // Grip pose in the head pose's LOCAL space. Inside-out tracking
            // keeps VALID set while extrapolating an out-of-view hand, so
            // the TRACKED bit is the honest signal for swing detection.
            XrSpaceLocation loc = {XR_TYPE_SPACE_LOCATION};
            int track = 0;  // 0 = lost, 1 = extrapolated, 2 = tracked
            hand_pose_valid_[h] = false;
            if (grip_space_[h] != XR_NULL_HANDLE &&
                XR_SUCCEEDED(xrLocateSpace(grip_space_[h], local_space_,
                                           predicted_display_time_, &loc))) {
                if (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) {
                    track = (loc.locationFlags &
                             XR_SPACE_LOCATION_POSITION_TRACKED_BIT) ? 2 : 1;
                    pos[h][0] = loc.pose.position.x;
                    pos[h][1] = loc.pose.position.y;
                    pos[h][2] = loc.pose.position.z;
                    // The full grip pose, game convention, at the head
                    // pose's predicted display time.
                    if (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) {
                        Wave(h, predicted_display_time_, loc.pose);
                        hand_pose_[h] = FromXrPose(loc.pose, config.world_scale);
                        hand_pose_valid_[h] = true;
                    }
                }
            }
            if (track != grip_track_state_[h]) {
                grip_track_state_[h] = track;
                diag::Log("xrinput: %s grip pose %s", hand,
                          track == 2 ? "TRACKED"
                                     : track == 1 ? "EXTRAPOLATED (valid, camera lost it)"
                                                  : "LOST (no pose)");
            }
            cs_.tracked[h] = (track == 2);

            // The aim pose, same space/time as the grip (the gun ray
            // source), validity from its own flags.
            aim_pose_valid_[h] = false;
            if (aim_space_[h] != XR_NULL_HANDLE) {
                XrSpaceLocation aloc = {XR_TYPE_SPACE_LOCATION};
                if (XR_SUCCEEDED(xrLocateSpace(aim_space_[h], local_space_,
                                               predicted_display_time_, &aloc)) &&
                    (aloc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                    (aloc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
                    aim_pose_[h] = FromXrPose(aloc.pose, config.world_scale);
                    aim_pose_valid_[h] = true;
                }
            }
        }

    }

    void PumpEvents() {
        XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(instance_, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto& changed =
                    *reinterpret_cast<XrEventDataSessionStateChanged*>(&event);
                probe::Log("openxr: session state -> %d", (int)changed.state);
                // Rare (a handful per session) - also to the always-on log,
                // since FOCUSED is the gate for controller input.
                diag::Log("openxr: session state -> %s",
                          SessionStateName(changed.state));
                if (changed.state == XR_SESSION_STATE_READY && !session_running_) {
                    XrSessionBeginInfo begin = {XR_TYPE_SESSION_BEGIN_INFO};
                    begin.primaryViewConfigurationType =
                        XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    if (XR_SUCCEEDED(xrBeginSession(session_, &begin))) {
                        session_running_ = true;
                        SetStatus("OpenXR session running");
                        StartFrameThread();
                    }
                } else if (changed.state == XR_SESSION_STATE_STOPPING &&
                           session_running_) {
                    // The frame loop must be over before the session ends.
                    StopFrameThread();
                    if (thread_mode_ && thread_left_.load())
                        LeaveThreadMode("its thread is stuck");
                    xrEndSession(session_);
                    session_running_ = false;
                    frame_open_ = false;
                    SetStatus("OpenXR session stopped (SteamVR ending?)");
                }
            } else if (event.type ==
                       XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
                // Which binding profile the runtime actually picked per hand
                // (hp / classic WMR / touch / vive / simple).
                diag::Log("xrinput: interaction profile changed:");
                profiles_logged_ = false;  // re-log at the next focused sync
                LogCurrentProfiles();
            } else if (event.type ==
                       XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
                recentered_ = true;
                // Menu world-lock: re-anchor the menu screen at the wearer's
                // post-recenter pose.
                menu_anchor_valid_ = false;
                probe::Log("openxr: reference space change (recenter)");
            }
            event = {XR_TYPE_EVENT_DATA_BUFFER};
        }
    }

    // An image drawn on the CPU, for the frame thread to write into its
    // swapchain; `version` counts its changes.
    struct Upload {
        std::shared_ptr<const std::vector<uint32_t>> pixels;
        uint32_t version = 0;
    };

    // Bring a CPU-drawn image into its texture; with the frame thread, which
    // has the runtime's context, leave it the pixels instead.
    void UploadImage(ID3D11Texture2D* texture, const void* bgra, UINT width,
                     UINT height, Upload& upload) {
        if (thread_mode_) {
            const uint32_t* px = static_cast<const uint32_t*>(bgra);
            upload.pixels = std::make_shared<const std::vector<uint32_t>>(
                px, px + (size_t)width * height);
            upload.version++;
            return;
        }
        d3d11_context_->UpdateSubresource(texture, 0, nullptr, bgra, width * 4, 0);
    }

    // Acquire/copy/release one image of a quad-layer swapchain. False when
    // the image could not be filled this frame. With the frame thread the
    // copy is left to it (AddSource); `upload` = the pixels of a CPU-drawn
    // image.
    bool CopyIntoSwapchain(XrSwapchain sc, ID3D11Texture2D* const images[8],
                           ID3D11Texture2D* src, const Upload* upload = nullptr) {
        if (thread_ != nullptr)
            return AddSource(sc, images, src, upload);
        uint32_t index = 0;
        XrSwapchainImageAcquireInfo acquire = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = XR_INFINITE_DURATION;
        if (XR_FAILED(xrAcquireSwapchainImage(sc, &acquire, &index)))
            return false;
        bool copied = false;
        if (XR_SUCCEEDED(xrWaitSwapchainImage(sc, &wait))) {
            d3d11_context_->CopyResource(images[index], src);
            copied = true;
        }
        XrSwapchainImageReleaseInfo release = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(sc, &release);
        return copied;
    }

    // A Segoe UI font `height` pixels tall, made smaller (down to half)
    // where `text` would not fit max_width at that size: DrawText clips a
    // centered line on both sides. Grayscale antialiasing, not ClearType -
    // subpixel color fringes would survive into the readout's coverage
    // read.
    static HFONT CreateFittedFont(HDC dc, const char* text, int height,
                                  int weight, LONG max_width) {
        const int min_height = height / 2;
        for (;;) {
            HFONT font = CreateFontA(
                -height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                DEFAULT_PITCH | FF_SWISS, "Segoe UI");
            if (font == nullptr || text == nullptr || height <= min_height)
                return font;
            HGDIOBJ prev = SelectObject(dc, font);
            SIZE size = {};
            const BOOL measured =
                GetTextExtentPoint32A(dc, text, (int)strlen(text), &size);
            SelectObject(dc, prev);
            if (!measured || size.cx <= max_width)
                return font;
            DeleteObject(font);
            // The width follows the height nearly in proportion; a further
            // pass catches the rounding.
            int next = (int)((long long)height * max_width / size.cx);
            if (next >= height)
                next = height - 1;
            if (next < min_height)
                next = min_height;
            height = next;
        }
    }

    // Tuning readout: GDI-render line1/line2 white-on-dark into the tune
    // texture, each line's font shrunk to fit the width. Text is
    // composited on the CPU over a 55%-black backing and stored as
    // straight alpha (SteamVR multiplies rgb*alpha). Gray values make the
    // BGRA/RGBA channel order irrelevant.
    void RasterizeTuneText(const char* line1, const char* line2) {
        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
        bmi.bmiHeader.biWidth = (LONG)kTuneWidth;
        bmi.bmiHeader.biHeight = -(LONG)kTuneHeight;  // top-down rows
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        if (dc == nullptr)
            return;
        HBITMAP bmp =
            CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp == nullptr || bits == nullptr) {
            DeleteDC(dc);
            return;
        }
        HGDIOBJ old_bmp = SelectObject(dc, bmp);
        memset(bits, 0, kTuneWidth * kTuneHeight * 4);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        const LONG text_width = (LONG)kTuneWidth - 16;
        HFONT title_font =
            CreateFittedFont(dc, line1, 30, FW_SEMIBOLD, text_width);
        HFONT value_font =
            CreateFittedFont(dc, line2, 52, FW_BOLD, text_width);
        RECT title_rc = {0, 4, (LONG)kTuneWidth, 44};
        RECT value_rc = {0, 44, (LONG)kTuneWidth, (LONG)kTuneHeight - 4};
        HGDIOBJ old_font = SelectObject(dc, title_font);
        DrawTextA(dc, line1, -1, &title_rc,
                  DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(dc, value_font);
        DrawTextA(dc, line2, -1, &value_rc,
                  DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(dc, old_font);
        GdiFlush();
        uint8_t* px = (uint8_t*)bits;
        for (UINT i = 0; i < kTuneWidth * kTuneHeight; i++, px += 4) {
            const float text = px[0] / 255.0f;  // white text: any channel
            const float alpha = text + 0.55f * (1.0f - text);
            const float gray = text / alpha;  // white-over-black, straight
            px[0] = px[1] = px[2] = (uint8_t)(gray * 255.0f + 0.5f);
            px[3] = (uint8_t)(alpha * 255.0f + 0.5f);
        }
        UploadImage(tune_texture_, bits, kTuneWidth, kTuneHeight, tune_upload_);
        SelectObject(dc, old_bmp);
        DeleteObject(value_font);
        DeleteObject(title_font);
        DeleteObject(bmp);
        DeleteDC(dc);
    }

    // Teleport menu: GDI-render a title plus item rows into the teleport
    // texture; the selected row gets a filled white bar (its text pixels
    // read as dark through the same coverage math - white-on-black
    // conversion below, identical to RasterizeTuneText's).
    void RasterizeMenuText(const char* title, const char* const* items,
                           int count, int selected) {
        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
        bmi.bmiHeader.biWidth = (LONG)kTeleWidth;
        bmi.bmiHeader.biHeight = -(LONG)kTeleHeight;  // top-down rows
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        if (dc == nullptr)
            return;
        HBITMAP bmp =
            CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp == nullptr || bits == nullptr) {
            DeleteDC(dc);
            return;
        }
        HGDIOBJ old_bmp = SelectObject(dc, bmp);
        memset(bits, 0, kTeleWidth * kTeleHeight * 4);
        SetBkMode(dc, TRANSPARENT);
        // Grayscale antialiasing, not ClearType (same reason as the tune
        // quad: subpixel fringes would survive into the coverage read).
        HFONT title_font = CreateFontA(
            -30, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
            DEFAULT_PITCH | FF_SWISS, "Segoe UI");
        HFONT item_font = CreateFontA(
            -28, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
            DEFAULT_PITCH | FF_SWISS, "Segoe UI");
        const LONG title_h = 46;
        const LONG row_h = 38;
        SetTextColor(dc, RGB(255, 255, 255));
        HGDIOBJ old_font = SelectObject(dc, title_font);
        RECT title_rc = {0, 4, (LONG)kTeleWidth, title_h};
        DrawTextA(dc, title, -1, &title_rc,
                  DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(dc, item_font);
        for (int i = 0; i < count; i++) {
            RECT rc = {24, title_h + 6 + i * row_h, (LONG)kTeleWidth - 24,
                       title_h + 6 + (i + 1) * row_h};
            if (rc.bottom > (LONG)kTeleHeight)
                break;
            if (i == selected) {
                RECT bar = {8, rc.top, (LONG)kTeleWidth - 8, rc.bottom};
                HBRUSH white = (HBRUSH)GetStockObject(WHITE_BRUSH);
                FillRect(dc, &bar, white);
                SetTextColor(dc, RGB(0, 0, 0));
            } else {
                SetTextColor(dc, RGB(255, 255, 255));
            }
            DrawTextA(dc, items[i], -1, &rc,
                      DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        }
        SelectObject(dc, old_font);
        GdiFlush();
        uint8_t* px = (uint8_t*)bits;
        for (UINT i = 0; i < kTeleWidth * kTeleHeight; i++, px += 4) {
            const float text = px[0] / 255.0f;  // white marks: any channel
            const float alpha = text + 0.55f * (1.0f - text);
            const float gray = text / alpha;  // white-over-black, straight
            px[0] = px[1] = px[2] = (uint8_t)(gray * 255.0f + 0.5f);
            px[3] = (uint8_t)(alpha * 255.0f + 0.5f);
        }
        UploadImage(tele_texture_, bits, kTeleWidth, kTeleHeight, tele_upload_);
        SelectObject(dc, old_bmp);
        DeleteObject(item_font);
        DeleteObject(title_font);
        DeleteObject(bmp);
        DeleteDC(dc);
    }

    // Menu world-lock: the anchor is the head's LOCAL-space position with
    // the YAW component of its orientation only (quaternion x/z zeroed and
    // renormalized - the twist about the vertical axis), so the menu screen
    // stands level no matter where the wearer was looking at capture.
    void CaptureMenuAnchor() {
        XrQuaternionf q = head_xr_pose_.orientation;
        const float len = sqrtf(q.y * q.y + q.w * q.w);
        if (len > 1e-4f) {
            q.x = 0.0f;
            q.z = 0.0f;
            q.y /= len;
            q.w /= len;
        } else {
            q = {0.0f, 0.0f, 0.0f, 1.0f};  // looking straight up/down
        }
        menu_anchor_.orientation = q;
        menu_anchor_.position = head_xr_pose_.position;
        menu_anchor_valid_ = true;
        probe::Log("openxr: menu anchor captured at (%.2f %.2f %.2f)",
                   menu_anchor_.position.x, menu_anchor_.position.y,
                   menu_anchor_.position.z);
    }

    // Menu world-lock: place a quad menu_distance_m ahead of the anchor,
    // facing back at it, menu_width_deg across (4:3).
    void PlaceMenuQuad(XrCompositionLayerQuad& q, float d) {
        const XrQuaternionf& a = menu_anchor_.orientation;
        // The anchor's forward (-z) axis; a is yaw-only, so this is level.
        const float fx = -(2.0f * (a.x * a.z + a.w * a.y));
        const float fy = -(2.0f * (a.y * a.z - a.w * a.x));
        const float fz = -(1.0f - 2.0f * (a.x * a.x + a.y * a.y));
        q.space = local_space_;
        q.pose.orientation = a;
        q.pose.position.x = menu_anchor_.position.x + fx * d;
        q.pose.position.y = menu_anchor_.position.y + fy * d;
        q.pose.position.z = menu_anchor_.position.z + fz * d;
        q.size.width = 2.0f * d * tanf(config.menu_width_deg * (3.14159265f / 360.0f));
        q.size.height = q.size.width * (480.0f / 640.0f);
    }

    const char* SpaceName(XrSpace space) const {
        return space == local_space_     ? "tracking"
             : space == view_space_      ? "head"
             : space == grip_space_[0]   ? "left grip"
             : space == grip_space_[1]   ? "right grip"
                                         : "other";
    }

    // The submit log: the frame's layer list and xrEndFrame's result,
    // written when either changes. One summary line per change, and every
    // layer's fields the first time a given list / result pair is seen.
    // Bounded per launch, so a list that flips every frame cannot fill the
    // log.
    static constexpr uint32_t kSubmitSeenMax = 48;
    static constexpr uint32_t kSubmitSummaryMax = 400;
    void LogSubmit(XrResult xr, const XrCompositionLayerBaseHeader* const* layers,
                   const char* const* names, uint32_t count) {
        char list[200] = "";
        size_t used = 0;
        for (uint32_t i = 0; i < count; i++) {
            const int n = _snprintf_s(list + used, sizeof(list) - used, _TRUNCATE,
                                      "%s%s", i != 0 ? ", " : "", names[i]);
            if (n < 0)
                break;
            used += (size_t)n;
        }
        if (xr == logged_submit_result_ && strcmp(list, logged_layer_list_) == 0) {
            submit_run_frames_++;
            return;
        }
        // FNV-1a over the list and the result: the key of this pair.
        uint32_t key = 2166136261u;
        for (const char* p = list; *p != 0; p++)
            key = (key ^ (uint8_t)*p) * 16777619u;
        key = (key ^ (uint32_t)xr) * 16777619u;
        bool seen = false;
        for (uint32_t i = 0; i < submit_seen_count_; i++)
            seen = seen || submit_seen_[i] == key;
        const bool detail = !seen && submit_seen_count_ < kSubmitSeenMax;
        if (detail)
            submit_seen_[submit_seen_count_++] = key;
        const uint32_t held = submit_run_frames_;
        strcpy_s(logged_layer_list_, list);
        logged_submit_result_ = xr;
        submit_run_frames_ = 1;
        if (!detail) {
            if (submit_summary_lines_ >= kSubmitSummaryMax)
                return;
            if (++submit_summary_lines_ == kSubmitSummaryMax)
                diag::Log("openxr: frame submit: %u repeat changes logged - "
                          "from here only a list / result pair not seen "
                          "before is logged", kSubmitSummaryMax);
        }
        char result_name[XR_MAX_RESULT_STRING_SIZE] = "?";
        xrResultToString(instance_, xr, result_name);
        diag::Log("openxr: frame submit %s (%d) with %u layer(s): %s (the list "
                  "and result before this held for %u frames)",
                  result_name, (int)xr, count, count != 0 ? list : "none", held);
        if (!detail)
            return;
        for (uint32_t i = 0; i < count; i++) {
            const XrCompositionLayerBaseHeader* h = layers[i];
            if (h->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                const XrCompositionLayerProjection* p =
                    (const XrCompositionLayerProjection*)h;
                diag::Log("openxr:   layer %u %s: projection, flags 0x%X, %s space, "
                          "%u views",
                          i, names[i], (unsigned)p->layerFlags, SpaceName(p->space),
                          p->viewCount);
                for (uint32_t v = 0; v < p->viewCount; v++) {
                    const XrCompositionLayerProjectionView& pv = p->views[v];
                    diag::Log("openxr:     view %u: swapchain 0x%llX, rect %d,%d "
                              "%dx%d, array index %u, position %.3f %.3f %.3f, "
                              "rotation %.4f %.4f %.4f %.4f, fov %.3f %.3f %.3f %.3f",
                              v, (unsigned long long)pv.subImage.swapchain,
                              pv.subImage.imageRect.offset.x,
                              pv.subImage.imageRect.offset.y,
                              pv.subImage.imageRect.extent.width,
                              pv.subImage.imageRect.extent.height,
                              pv.subImage.imageArrayIndex,
                              pv.pose.position.x, pv.pose.position.y,
                              pv.pose.position.z,
                              pv.pose.orientation.x, pv.pose.orientation.y,
                              pv.pose.orientation.z, pv.pose.orientation.w,
                              pv.fov.angleLeft, pv.fov.angleRight,
                              pv.fov.angleUp, pv.fov.angleDown);
                }
            } else if (h->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                const XrCompositionLayerQuad* q = (const XrCompositionLayerQuad*)h;
                const XrQuaternionf& o = q->pose.orientation;
                diag::Log("openxr:   layer %u %s: quad, flags 0x%X, %s space, eyes "
                          "%d, swapchain 0x%llX, rect %d,%d %dx%d, array index %u, "
                          "position %.3f %.3f %.3f, rotation %.4f %.4f %.4f %.4f "
                          "(length %.4f), size %.4f x %.4f m",
                          i, names[i], (unsigned)q->layerFlags, SpaceName(q->space),
                          (int)q->eyeVisibility,
                          (unsigned long long)q->subImage.swapchain,
                          q->subImage.imageRect.offset.x,
                          q->subImage.imageRect.offset.y,
                          q->subImage.imageRect.extent.width,
                          q->subImage.imageRect.extent.height,
                          q->subImage.imageArrayIndex,
                          q->pose.position.x, q->pose.position.y, q->pose.position.z,
                          o.x, o.y, o.z, o.w,
                          sqrtf(o.x * o.x + o.y * o.y + o.z * o.z + o.w * o.w),
                          q->size.width, q->size.height);
            } else {
                diag::Log("openxr:   layer %u %s: type %d", i, names[i], (int)h->type);
            }
        }
    }

    // End the open frame submitting nothing (keeps wait/begin/end paired
    // when a frame can't be filled).
    bool EndFrameEmpty() {
        XrFrameEndInfo end = {XR_TYPE_FRAME_END_INFO};
        end.displayTime = predicted_display_time_;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        end.layerCount = 0;
        xrEndFrame(session_, &end);
        frame_open_ = false;
        return false;
    }

    // ---- Smooth camera: the frame thread -----------------------------------

    // A texture of ours on both D3D11 devices: written through own_context_,
    // read through the runtime's.
    struct SharedTexture {
        ID3D11Texture2D* own = nullptr;
        ID3D11Texture2D* runtime = nullptr;
        ID3D11ShaderResourceView* view = nullptr;  // of `runtime`
    };

    // The images of one update: its pictures, stacked (0, the update's own,
    // at the top, then the ones between the last update and this in the order
    // of time), and what the game drew into the HUD and menu textures.
    //
    // A bank may be written again only when no copy out of it is still
    // waiting. The runtime's context can run tens of milliseconds late (the
    // compositor makes it wait for swapchain images), so that is proven by
    // `read_done`, a query queued behind every copy out of the bank, not
    // assumed from the time passed. Three banks keep the game from ever
    // waiting for it: the newest update, the one before it (whose last
    // picture may still be due) and one to write, whose last copy was queued
    // more than an update ago.
    struct Bank {
        SharedTexture pictures, hud, menu;
        ID3D11Query* filled = nullptr;     // on own_context_
        ID3D11Query* read_done = nullptr;  // on the runtime's
        bool filling = false;  // game thread: `filled` was not seen done in time
    };
    static constexpr int kBanks = 3;

    // Where the HUD lock puts the HUD: `distance` from the head, `drop` below
    // the horizon, facing the head. Yaw about +y (the quad's local -z is its
    // forward), then pitch about the quad's own x by -drop so its face points
    // back at the eye: q = yaw * pitch.
    struct HudPlace {
        float distance = 0.0f, drop = 0.0f;
        XrPosef At(const XrVector3f& head, float yaw) const {
            const float ys = sinf(0.5f * yaw), yc = cosf(0.5f * yaw);
            const float ps = -sinf(0.5f * drop), pc = cosf(0.5f * drop);
            const float ahead = distance * cosf(drop);
            return {{yc * ps, ys * pc, -ys * ps, yc * pc},
                    {head.x - sinf(yaw) * ahead, head.y - distance * sinf(drop),
                     head.z - cosf(yaw) * ahead}};
        }
    };

    // Where one quad's image comes from: a texture on the runtime's device,
    // or pixels. The frame thread brings it into the swapchain when `version`
    // is not the one already there.
    struct LayerSource {
        XrSwapchain swapchain = XR_NULL_HANDLE;
        ID3D11Texture2D* const* images = nullptr;
        ID3D11Texture2D* texture = nullptr;
        ID3D11ShaderResourceView* view = nullptr;  // of `texture`, if banked
        std::shared_ptr<const std::vector<uint32_t>> pixels;
        UINT width = 0;  // of the pixels
        uint32_t version = 0;
        bool banked = false;  // the texture is in the update's bank
    };

    // The layers of one update, bottom to top. `world` = the index of the
    // projection layer, which the thread builds itself (-1 = none); the
    // others are ready-made quads.
    struct LayerSet {
        uint32_t count = 0;
        int world = -1;
        XrCompositionLayerFlags world_flags = 0;
        XrCompositionLayerQuad quad[kMaxSubmitLayers] = {};
        int hud = -1;  // the quad the HUD lock places (-1 = none)
        HudPlace hud_place;
        uint32_t source_count = 0;
        LayerSource source[kMaxSubmitLayers];
    };

    // One game update as published for the frame thread; updates_[i] is in
    // banks_[i].
    struct Update {
        bool valid = false;
        uint32_t id = 0;  // 1, 2, ... in the order published
        // The refreshes it covers and its pictures' part of them, in the
        // order of time (a picture's step); see StepOf.
        smoothplan::Plan plan;
        int count = 1;
        // Drawn from the plan, each picture placed for its moment. Else a
        // single one that stands for the whole update: a menu, a jump of the
        // camera.
        bool placed = false;
        // Per picture and eye, the pose and FOV it was drawn from; not posed
        // = drawn before the runtime had given any.
        XrView view[kMaxPictures][2] = {};
        bool posed = false;
        // The moment each picture has the hands at (LocatePictureHands); 0 =
        // the update's own.
        XrTime hand_time[kMaxPictures] = {};
        // The head per picture, and the HUD lock's direction: where it was an
        // update ago and how far it turned since.
        XrVector3f head[kMaxPictures] = {};
        bool hud_locked = false;
        float hud_yaw = 0.0f, hud_turn = 0.0f;
        LayerSet layers;
        double published = 0.0;  // NowSeconds
    };

    // What one refresh shows, copied out of the updates under share_, so the
    // rest of the refresh needs no lock the game thread takes in play.
    struct Choice {
        int64_t number = 0;  // unique to this picture
        int bank = 0;        // the bank the picture is in
        int picture = 0;
        uint32_t update = 0;
        double fraction = 1.0;
        XrView view[2] = {};
        bool posed = false;
        XrTime hand_time = 0;
        XrVector3f head = {};
        bool hud_known = false;  // PlaceHud: hud_yaw is that of this or an earlier refresh
        float hud_yaw = 0.0f;
        int layer_bank = 0;  // the newest update's, whose layers go with it
        LayerSet layers;
        bool hold = false;  // past its time: the next update is late
        double published = 0.0;
    };

    // A swapchain's image between acquire and release, while the frame thread
    // runs. An image may only be released once a wait on it has succeeded, so
    // after a timeout it stays acquired and is waited for again next time.
    struct SwapchainImage {
        XrSwapchain swapchain = XR_NULL_HANDLE;
        uint32_t index = 0;
        bool acquired = false;
        bool ready = false;     // its wait succeeded
        bool filled = false;    // an image has been released before
        uint32_t version = 0;   // LayerSource::version of that image
        // For PaintQuads: an eye's images to draw on; a quad's own picture, if
        // it is not in a bank.
        ID3D11RenderTargetView* target[8] = {};
        ID3D11Texture2D* paint = nullptr;
        ID3D11ShaderResourceView* paint_view = nullptr;
        uint32_t paint_version = 0;
    };

    // The game thread's hold on lock_. The frame thread has that lock for
    // most of a refresh; lock_wanted_ makes it stand back between two.
    class GameLock {
    public:
        explicit GameLock(OpenXRBackend& b) : b_(b) {
            Stopwatch watch;
            b_.lock_wanted_++;
            EnterCriticalSection(&b_.lock_);
            b_.lock_wanted_--;
            watch.Lap(b_.lock_wait_);
        }
        ~GameLock() { LeaveCriticalSection(&b_.lock_); }
        GameLock(const GameLock&) = delete;
        GameLock& operator=(const GameLock&) = delete;

    private:
        OpenXRBackend& b_;
    };

    // The game thread's hold on share_.
    class GameShare {
    public:
        explicit GameShare(OpenXRBackend& b) : b_(b) {
            Stopwatch watch;
            EnterCriticalSection(&b_.share_);
            watch.Lap(b_.share_wait_);
        }
        ~GameShare() { LeaveCriticalSection(&b_.share_); }
        GameShare(const GameShare&) = delete;
        GameShare& operator=(const GameShare&) = delete;

    private:
        OpenXRBackend& b_;
    };

    // The longest wait for one swapchain image; the one before stays up.
    static constexpr XrDuration kImageWaitNs = 10000000;
    // A bank's copies normally take about a millisecond. Past the first time
    // they count as slow; the second, as long as the wait for the game's own
    // drawing, is the longest the game is held back.
    static constexpr double kCopySlowSeconds = 0.010;
    static constexpr double kCopyWaitSeconds = 0.050;

    // The device the game's shared targets are opened on. With the frame
    // thread it is one of our own that only the game thread uses: the
    // runtime's context belongs to the frame thread and may be held up on the
    // graphics card, while the game draws over its targets again as soon as
    // SubmitFrame returns.
    ID3D11Device* SourceDevice() const {
        return thread_mode_ ? own_device_ : d3d11_device_;
    }

    // ---- game thread: rare calls, under lock_ ----

    // Destroy a swapchain and take it out of everything the frame thread
    // builds its frames from.
    void DestroySwapchain(XrSwapchain& sc) {
        if (sc == XR_NULL_HANDLE)
            return;
        GameLock lock(*this);
        if (sc == swapchain_[0] || sc == swapchain_[1])
            filled_number_ = -1;
        {
            ScopedLock share(&share_);
            for (Update& u : updates_)
                RemoveLayers(u.layers, sc);
        }
        for (SwapchainImage& s : images_)
            if (s.swapchain == sc) {
                for (ID3D11RenderTargetView* target : s.target)
                    if (target != nullptr)
                        target->Release();
                if (s.paint_view != nullptr)
                    s.paint_view->Release();
                if (s.paint != nullptr)
                    s.paint->Release();
                s = SwapchainImage();
            }
        xrDestroySwapchain(sc);
        sc = XR_NULL_HANDLE;
    }

    static void RemoveLayers(LayerSet& set, XrSwapchain sc) {
        uint32_t kept = 0;
        int world = -1, hud = -1;
        for (uint32_t i = 0; i < set.count; i++) {
            if ((int)i == set.world) {
                world = (int)kept++;
            } else if (set.quad[i].subImage.swapchain != sc) {
                if ((int)i == set.hud)
                    hud = (int)kept;
                set.quad[kept++] = set.quad[i];
            }
        }
        set.world = world;
        set.hud = hud;
        set.count = kept;
        kept = 0;
        for (uint32_t i = 0; i < set.source_count; i++)
            if (set.source[i].swapchain != sc)
                set.source[kept++] = set.source[i];
        for (uint32_t i = kept; i < set.source_count; i++)
            set.source[i] = LayerSource();
        set.source_count = kept;
    }

    bool CreateShared(const D3D11_TEXTURE2D_DESC& desc, SharedTexture& out) {
        IDXGIResource* resource = nullptr;
        HANDLE handle = nullptr;
        if (FAILED(own_device_->CreateTexture2D(&desc, nullptr, &out.own)) ||
            FAILED(out.own->QueryInterface(__uuidof(IDXGIResource),
                                           (void**)&resource))) {
            ReleaseShared(out);
            return false;
        }
        const bool shared = SUCCEEDED(resource->GetSharedHandle(&handle)) &&
                            SUCCEEDED(d3d11_device_->OpenSharedResource(
                                handle, __uuidof(ID3D11Texture2D),
                                (void**)&out.runtime));
        resource->Release();
        if (!shared)
            ReleaseShared(out);
        else if (FAILED(d3d11_device_->CreateShaderResourceView(out.runtime, nullptr,
                                                                &out.view)))
            out.view = nullptr;  // only PaintQuads needs it
        return shared;
    }

    static void ReleaseShared(SharedTexture& t) {
        if (t.view != nullptr)
            t.view->Release();
        if (t.runtime != nullptr)
            t.runtime->Release();
        if (t.own != nullptr)
            t.own->Release();
        t = SharedTexture();
    }

    static D3D11_TEXTURE2D_DESC SharedDesc(ID3D11Texture2D* like) {
        D3D11_TEXTURE2D_DESC desc = {};
        like->GetDesc(&desc);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.SampleDesc = {1, 0};
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        return desc;
    }

    // The banks for `pictures` stacked pictures; the HUD's and menu's
    // textures join them when they are attached.
    bool CreateBanks(int pictures) {
        GameLock lock(*this);
        D3D11_TEXTURE2D_DESC desc = SharedDesc(wide_texture_);
        if (pictures > kMaxPictures)
            pictures = kMaxPictures;
        while (pictures > 1 && desc.Height < eye_height_ * (UINT)pictures)
            pictures--;
        if (pictures < 1)
            pictures = 1;
        desc.Width = eye_width_ * 2;
        desc.Format = (DXGI_FORMAT)swapchain_format_;  // for PaintQuads to read
        // Where the card has no room for all of them, fewer are planned.
        const int asked = pictures;
        for (;; pictures--) {
            desc.Height = eye_height_ * (UINT)pictures;
            if (CreateBanksOf(desc))
                break;
            ReleaseBanks();
            if (pictures == 1)
                return false;
        }
        if (pictures < asked)
            diag::Log("openxr: smooth camera: the card has room for %d pictures "
                      "per update, not %d", pictures, asked);
        pictures_ = pictures;
        diag::Log("openxr: smooth camera: %d banks of %ux%u for %d pictures per "
                  "update",
                  kBanks, desc.Width, desc.Height, pictures);
        return true;
    }

    bool CreateBanksOf(const D3D11_TEXTURE2D_DESC& desc) {
        const D3D11_QUERY_DESC event = {D3D11_QUERY_EVENT, 0};
        for (Bank& bank : banks_)
            if (!CreateShared(desc, bank.pictures) ||
                FAILED(own_device_->CreateQuery(&event, &bank.filled)) ||
                FAILED(d3d11_device_->CreateQuery(&event, &bank.read_done)))
                return false;
        return true;
    }

    // The banks' copies of the HUD or menu texture.
    bool CreateStages(SharedTexture Bank::*stage, ID3D11Texture2D* like) {
        if (!thread_mode_)
            return true;
        D3D11_TEXTURE2D_DESC desc = SharedDesc(like);
        desc.Format = (DXGI_FORMAT)swapchain_format_;  // for PaintQuads to read
        for (Bank& bank : banks_)
            if (!CreateShared(desc, bank.*stage))
                return false;
        return true;
    }

    // Only after the swapchain they feed is destroyed: that takes them out of
    // the published updates.
    void ReleaseStages(SharedTexture Bank::*stage) {
        for (Bank& bank : banks_)
            ReleaseShared(bank.*stage);
    }

    void ReleaseBanks() {
        GameLock lock(*this);
        {
            ScopedLock share(&share_);
            DropUpdates();
            reading_ = 0;
        }
        queued_ = 0;
        for (Bank& bank : banks_) {
            ReleaseShared(bank.pictures);
            if (bank.filled != nullptr)
                bank.filled->Release();
            if (bank.read_done != nullptr)
                bank.read_done->Release();
            bank.filled = bank.read_done = nullptr;
            bank.filling = false;
        }
        pictures_ = 1;
        between_valid_ = false;
    }

    // share_ held: forget what was published.
    void DropUpdates() {
        for (Update& u : updates_) {
            u.valid = false;
            u.layers = LayerSet();
        }
    }

    // The frame thread cannot be had: the game thread runs the frame loop,
    // one picture per update, with the shared targets on the runtime's device.
    void LeaveThreadMode(const char* why) {
        diag::Log("openxr: smooth camera off: %s - the game thread runs the frame "
                  "loop, one picture per update", why);
        StopFrameThread();
        thread_mode_ = false;
        ReleaseBanks();
        struct {
            ID3D11Texture2D** texture;
            HANDLE handle;
        } const targets[] = {{&wide_texture_, wide_handle_},
                             {&hud_texture_, hud_handle_},
                             {&menu_texture_, menu_handle_}};
        for (const auto& t : targets) {
            if (*t.texture == nullptr)
                continue;
            (*t.texture)->Release();
            *t.texture = nullptr;
            if (FAILED(d3d11_device_->OpenSharedResource(
                    t.handle, __uuidof(ID3D11Texture2D), (void**)t.texture)))
                *t.texture = nullptr;
        }
    }

    // ---- game thread: every update, never under lock_ ----

    // Most pictures one update may have ([vr] smooth_camera).
    static int PictureLimit() {
        static_assert(kMaxPictures == smoothplan::MAX_PICTURES, "one limit");
        return config.smooth_camera <= 1 ? kMaxPictures : config.smooth_camera;
    }

    // Whether the next update can have pictures between.
    bool Between() const {
        return thread_ != nullptr && plan_.valid && between_valid_;
    }

    // A picture's place in the order of time: 1, 2, ..., then 0.
    int StepOf(int picture) const {
        return picture == 0 ? plan_.count - 1 : picture - 1;
    }

    // Whether what is handed over was drawn from the plan. Not when another
    // number was drawn (one, for all the refreshes), nor when nobody asked
    // where a picture stands (a menu, a jump, a repeated Present). The
    // update's own picture is there in any case, and is then the only one
    // shown.
    bool DrawnFromPlan() const {
        return Between() && plan_asked_ && picture_count_ == plan_.count;
    }

    // Take a bank for the next update and queue the copy of its stacked
    // pictures. False when no bank is free; the last update stays up then.
    bool BeginUpdate(int pictures) {
        filling_bank_ = -1;
        source_count_ = 0;
        bool filled[kBanks];
        for (int i = 0; i < kBanks; i++) {
            Bank& bank = banks_[i];
            if (bank.filling &&
                own_context_->GetData(bank.filled, nullptr, 0, 0) == S_OK)
                bank.filling = false;
            filled[i] = bank.pictures.own != nullptr && !bank.filling;
        }
        {
            GameShare share(*this);
            int withdraw = -1;
            for (int i = 0; i < kBanks; i++) {
                if (!filled[i] || (reading_ & (1u << i)) != 0 ||
                    (i == newest_ && updates_[i].valid))
                    continue;
                // An update is needed until a newer one's first refresh.
                // Without another free bank the oldest goes: its last picture
                // is most likely up already and stays up.
                if (updates_[i].valid && !Superseded(updates_[i], grid_.index + 1)) {
                    if (withdraw < 0 || updates_[i].id < updates_[withdraw].id)
                        withdraw = i;
                } else {
                    filling_bank_ = i;
                }
            }
            if (filling_bank_ < 0)
                filling_bank_ = withdraw;
            if (filling_bank_ < 0) {
                game_stats_.no_bank++;
                return false;
            }
            updates_[filling_bank_].valid = false;
        }
        copy_watch_ = Stopwatch();
        const D3D11_BOX box = {0, 0, 0, eye_width_ * 2,
                               eye_height_ * (UINT)pictures, 1};
        own_context_->CopySubresourceRegion(banks_[filling_bank_].pictures.own, 0,
                                            0, 0, 0, wide_texture_, 0, &box);
        return true;
    }

    // CopyIntoSwapchain while the frame thread runs: note where the image
    // comes from. The HUD and menu textures, which the game clears again, are
    // copied into the update's bank.
    bool AddSource(XrSwapchain sc, ID3D11Texture2D* const* images,
                   ID3D11Texture2D* src, const Upload* upload) {
        if (source_count_ >= kMaxSubmitLayers)
            return false;
        LayerSource s;
        s.swapchain = sc;
        s.images = images;
        if (src == hud_texture_ || src == menu_texture_) {
            Bank& bank = banks_[filling_bank_];
            const SharedTexture& stage = src == hud_texture_ ? bank.hud : bank.menu;
            if (stage.own == nullptr)
                return false;
            own_context_->CopyResource(stage.own, src);
            s.texture = stage.runtime;
            s.view = stage.view;
            s.version = update_id_ + 1;
            s.banked = true;
        } else if (upload != nullptr) {
            if (upload->pixels == nullptr)
                return false;
            D3D11_TEXTURE2D_DESC desc;
            src->GetDesc(&desc);
            s.pixels = upload->pixels;
            s.width = desc.Width;
            s.version = upload->version;
        } else {
            s.texture = src;  // written once, when it was created
            s.version = 1;
        }
        sources_[source_count_++] = s;
        return true;
    }

    // Wait until the graphics card has finished this update's copies: the
    // game draws over the shared targets soon after, and nothing else orders
    // its D3D9 device and ours. False when that is not proven in time; the
    // update must not be shown then, and its bank stays out of use until it is.
    bool FinishCopies() {
        Bank& bank = banks_[filling_bank_];
        own_context_->End(bank.filled);
        own_context_->Flush();
        const double start = NowSeconds();
        for (;;) {
            const HRESULT hr = own_context_->GetData(bank.filled, nullptr, 0,
                                                     D3D11_ASYNC_GETDATA_DONOTFLUSH);
            const double waited = NowSeconds() - start;
            if (hr != S_FALSE || waited > kCopyWaitSeconds) {
                copy_watch_.Lap(copy_span_);
                if (waited > kCopySlowSeconds)
                    game_stats_.slow_copies++;
                if (hr == S_OK)
                    return true;
                bank.filling = true;
                game_stats_.unproven++;
                return false;
            }
            Sleep(0);
        }
    }

    // An update that no refresh shows: only its time counts.
    bool PassUpdate() {
        single_run_ = 0;
        hud_yaw_was_valid_ = hud_anchor_valid_;
        hud_yaw_was_ = HudYaw();
        game_stats_.updates++;
        game_stats_.passed++;
        GameShare share(*this);
        planner_.Published(grid_, NowSeconds(), 1);
        plan_.valid = false;
        return !XR_FAILED(end_result_);
    }

    // Publish the update whose images are in the bank, with the frame's
    // layer list by value. Returns the frame thread's latest xrEndFrame
    // result.
    XrResult PublishUpdate(int pictures, bool placed,
                           const XrCompositionLayerBaseHeader* const* layers,
                           uint32_t layer_count) {
        single_run_ = placed ? 0 : single_run_ + 1;
        game_stats_.updates++;
        game_stats_.planned += (uint32_t)plan_.count;
        if (!placed)
            game_stats_.singles++;
        GameShare share(*this);
        const double now = NowSeconds();
        if (plan_.valid)
            planner_.Published(grid_, now, pictures);
        Update& u = updates_[filling_bank_];
        u.id = ++update_id_;
        u.plan = plan_;
        u.count = pictures;
        u.placed = placed;
        if (!plan_.valid)  // no times from the runtime yet: from now on
            u.plan.begin = u.plan.end = grid_.index + 1;
        const bool hands_placed = placed && (picture_hand_valid_[0] || picture_hand_valid_[1]);
        plan_.valid = false;  // used; the next WaitPoses makes another
        for (int eye = 0; eye < 2; eye++) {
            u.view[0][eye] = render_view_[eye];
            for (int k = 1; k < pictures; k++)
                u.view[k][eye] = between_view_[k][eye];
        }
        for (int k = 0; k < kMaxPictures; k++)
            u.hand_time[k] = hands_placed && k < pictures ? picture_hand_time_[k] : 0;
        u.posed = render_views_valid_;
        u.head[0] = head_xr_pose_.position;
        for (int k = 1; k < pictures; k++)
            u.head[k] = between_head_at_[k];
        // A big turn at once is a jump (a recenter, a snap turn): the HUD
        // does not glide through it.
        const float yaw = HudYaw();
        float turn = yaw - hud_yaw_was_;
        turn -= 6.28318531f * floorf(turn / 6.28318531f + 0.5f);
        if (!hud_yaw_was_valid_ || fabsf(turn) > kHudJump)
            turn = 0.0f;
        u.hud_locked = hud_anchor_valid_;
        u.hud_turn = turn;
        u.hud_yaw = yaw - turn;
        hud_yaw_was_valid_ = hud_anchor_valid_;
        hud_yaw_was_ = yaw;
        LayerSet& set = u.layers;
        set.count = layer_count;
        set.world = -1;
        set.hud = -1;
        set.hud_place = hud_place_;
        for (uint32_t i = 0; i < layer_count; i++) {
            if (layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                set.world = (int)i;
                set.world_flags = layers[i]->layerFlags;
            } else {
                set.quad[i] = *(const XrCompositionLayerQuad*)layers[i];
                if (hud_locked_ && set.quad[i].subImage.swapchain == hud_swapchain_)
                    set.hud = (int)i;
            }
        }
        for (uint32_t i = 0; i < kMaxSubmitLayers; i++)
            set.source[i] = i < source_count_ ? sources_[i] : LayerSource();
        set.source_count = source_count_;
        u.published = now;
        u.valid = true;
        newest_ = filling_bank_;
        return end_result_;
    }

    // Plan the next update and give the time the hands are located for: the
    // game acts on them (swings, throws, aim), so they are predicted no
    // further than without the frame thread, one refresh past the latest, and
    // not to the time a picture is shown: a longer reach overshoots at every
    // stop. False before the frame thread has had a time from the runtime.
    static constexpr int kHandLead = 1;
    bool PlanNextUpdate(XrTime& hands) {
        smoothplan::RefreshGrid grid;
        XrTime latest;
        XrDuration period;
        const double now = NowSeconds();
        {
            GameShare share(*this);
            grid = grid_;
            latest = refresh_time_;
            period = refresh_period_;
            // A frame thread without a new time for a while (its calls fail
            // or do not return) must not stop the poses: the clock carries
            // it on, here and in the plan.
            const XrDuration age = (XrDuration)((now - refresh_seconds_) * 1.0e9);
            if (period > 0 && age > 3 * period)
                latest += age / period * period;
        }
        plan_ = smoothplan::Plan();
        plan_asked_ = false;
        if (grid.index < 0)
            return false;
        // Within what is attached: fewer pictures evenly rather than more
        // with some shown twice.
        const int limit = pictures_ < PictureLimit() ? pictures_ : PictureLimit();
        divider_ = smoothplan::Divider(grid.period, limit);
        int most = pictures_;
        governor_.SetRate(grid.period, limit);
        if (govern_ && governor_.Index() > 0) {
            divider_ = governor_.Now().divider;
            most = governor_.Now().most;
        }
        if (divider_ < divider_least_)
            divider_ = divider_least_;
        plan_ = planner_.Next(grid, divider_, most, now);
        picture_period_ = divider_ * grid.period;
        int lead = kHandLead;
        hands = lead > 0 ? latest + lead * period
                         : RefreshTime(plan_.shown[plan_.count - 1]);
        return true;
    }

    // This update's work decides how many pictures the next ones get. One
    // drawn as a single picture though more were planned (a menu, a jump)
    // says nothing about them.
    void FollowLoad(bool placed) {
        const double work = update_work_;
        update_work_ = 0.0;
        if (!placed || !govern_ || !governor_.Note(work, plan_.count))
            return;
        if (governor_lines_ >= 200)
            return;
        governor_lines_++;
        const smoothplan::Governor::Level& l = governor_.Now();
        diag::Log("smooth camera: step %d of %d: a picture for every %d refreshes, at "
                  "most %d per update (this update's work %.1f ms with %d; %.1f ms with "
                  "one, %.0f%% more for each)",
                  governor_.Index() + 1, governor_.Count(), l.divider, l.most,
                  work * 1000.0, plan_.count, governor_.Base() * 1000.0,
                  governor_.Share() * 100.0);
    }

    // The runtime's time for one of the grid's.
    XrTime RefreshTime(double seconds) const {
        return grid_base_ + (XrTime)(seconds * 1.0e9);
    }

    // WaitPoses while the frame thread runs: nothing here waits for the
    // display. The update's own picture is located for the time it is shown,
    // after the ones between. In menus (single pictures) that is the first of
    // its refreshes; one single picture alone is a jump of the camera, and the
    // next update has the full number again.
    void PosesForNextUpdate() {
        XrTime hands = 0;
        const bool timed = PlanNextUpdate(hands);
        if (timed)
            predicted_display_time_ = hands;
        SyncActions();  // locates the hands at predicted_display_time_
        if (timed) {
            predicted_display_time_ = RefreshTime(
                plan_.shown[single_run_ >= 2 ? 0 : plan_.count - 1]);
            LocatePoses();
        }
        LocateBetween();
        LocatePictureHands(hands);
    }

    // The head for each picture between the last update and the next. One
    // that cannot be located takes the own picture's pose. The eyes sit on
    // the head as they do in the own picture.
    void LocateBetween() {
        between_valid_ = head_pose_valid_ && render_views_valid_ && eye_data_valid_;
        for (int k = 1; k < plan_.count; k++) {
            between_head_[k] = head_pose_;
            between_head_at_[k] = head_xr_pose_.position;
            for (int eye = 0; eye < 2; eye++)
                between_view_[k][eye] = render_view_[eye];
            if (!between_valid_ || !plan_.valid)
                continue;
            const XrSpaceLocationFlags need =
                XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                XR_SPACE_LOCATION_POSITION_VALID_BIT;
            XrSpaceLocation head = {XR_TYPE_SPACE_LOCATION};
            if (XR_FAILED(xrLocateSpace(view_space_, local_space_,
                                        RefreshTime(plan_.shown[k - 1]), &head)) ||
                (head.locationFlags & need) != need)
                continue;
            between_head_[k] = FromXrPose(head.pose, config.world_scale);
            between_head_at_[k] = head.pose.position;
            const D3DMATRIX head_m = FromXrPose(head.pose, 1.0f);
            for (int eye = 0; eye < 2; eye++) {
                D3DMATRIX eye_to_head_m = eye_to_head_[eye];
                eye_to_head_m._41 = eye_offset_m_[eye][0];
                eye_to_head_m._42 = eye_offset_m_[eye][1];
                eye_to_head_m._43 = eye_offset_m_[eye][2];
                between_view_[k][eye].pose =
                    ToXrPose(Multiply(eye_to_head_m, head_m));
            }
        }
    }

    // The hands for each picture: where the controllers are a set time before
    // it is shown. The time is the one the update's own hands (located for
    // `own`) have against the last picture, less the reach asked for. It is
    // followed slowly: `own` goes by whole refreshes and wavers against the plan.
    void LocatePictureHands(XrTime own) {
        picture_hand_valid_[0] = picture_hand_valid_[1] = false;
        if (!Between() || !config.smooth_arms) {
            hand_delay_known_ = false;
            return;
        }
        const double delay =
            plan_.shown[plan_.count - 1] - (double)(own - grid_base_) * 1.0e-9;
        if (!hand_delay_known_ || fabs(delay - hand_delay_) > kHandDelayJump)
            hand_delay_ = delay;
        else
            hand_delay_ += (delay - hand_delay_) / 32.0;
        hand_delay_known_ = true;
        // From an update's first picture to its last.
        const double most = picture_period_ < smoothplan::GAME_UPDATE
                                ? smoothplan::GAME_UPDATE - picture_period_ : 0.0;
        const double back = hand_delay_ - config.smooth_arms_reach * most;
        for (int k = 0; k < plan_.count; k++)
            picture_hand_time_[k] = RefreshTime(plan_.shown[StepOf(k)] - back);
        for (int h = 0; h < 2; h++) {
            bool all = hand_pose_valid_[h] && grip_space_[h] != XR_NULL_HANDLE;
            for (int k = 0; k < plan_.count && all; k++) {
                const XrSpaceLocationFlags need =
                    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
                XrSpaceLocation at = {XR_TYPE_SPACE_LOCATION};
                all = XR_SUCCEEDED(xrLocateSpace(grip_space_[h], local_space_,
                                                 picture_hand_time_[k], &at)) &&
                      (at.locationFlags & need) == need;
                if (!all)
                    break;
                Wave(h, picture_hand_time_[k], at.pose);
                picture_hand_[k][h] = FromXrPose(at.pose, config.world_scale);
            }
            picture_hand_valid_[h] = all;
        }
    }

    static void Wave(int, XrTime, XrPosef&) {}

    // Once the session is running.
    void StartFrameThread() {
        if (!thread_mode_ || thread_ != nullptr)
            return;
        {
            ScopedLock share(&share_);
            DropUpdates();
            grid_ = smoothplan::RefreshGrid();
            end_result_ = XR_SUCCESS;
            thread_stats_ = Stats();
            thread_times_ = ThreadTimes();
        }
        planner_ = smoothplan::Planner();
        governor_ = smoothplan::Governor();
        plan_ = smoothplan::Plan();
        game_stats_ = Stats();
        thread_stop_.store(false);
        thread_ = CreateThread(nullptr, 0, &FrameThreadMain, this, 0, nullptr);
        if (thread_ == nullptr) {
            LeaveThreadMode("its thread could not start");
            return;
        }
        SetThreadPriority(thread_, THREAD_PRIORITY_ABOVE_NORMAL);
        diag::Log("openxr: frame thread started");
    }

    // Never with a lock held: the thread takes both to end its last frame. A
    // thread stuck in xrWaitFrame is left behind rather than hanging the
    // game, and touches nothing if it ever returns.
    void StopFrameThread() {
        if (thread_ == nullptr)
            return;
        thread_stop_.store(true);
        const bool stopped = WaitForSingleObject(thread_, 2000) == WAIT_OBJECT_0;
        if (!stopped)
            thread_left_.store(true);
        CloseHandle(thread_);
        thread_ = nullptr;
        diag::Log(stopped ? "openxr: frame thread stopped"
                          : "openxr: the frame thread did not stop within 2 s - "
                            "going on without it");
        ScopedLock share(&share_);
        DropUpdates();
        grid_ = smoothplan::RefreshGrid();
    }

    // What the frame thread left to report: a failed call, when it is another
    // one than the last reported.
    void ReportFrameThread() {
        XrResult error;
        const char* call;
        {
            GameShare share(*this);
            error = thread_error_;
            call = thread_error_call_;
        }
        char name[XR_MAX_RESULT_STRING_SIZE] = "?";
        if ((error != reported_error_ || call != reported_error_call_) &&
            error_lines_ < 20) {
            error_lines_++;
            reported_error_ = error;
            reported_error_call_ = call;
            xrResultToString(instance_, error, name);
            diag::Log("openxr: smooth camera: %s failed: %s (%d)", call, name,
                      (int)error);
        }
    }

    // ---- frame thread ----

    // Remember a failed call for the game thread to report.
    void NoteError(const char* call, XrResult xr) {
        ScopedLock share(&share_);
        thread_error_ = xr;
        thread_error_call_ = call;
        thread_stats_.errors++;
    }

    static DWORD WINAPI FrameThreadMain(LPVOID self) {
        static_cast<OpenXRBackend*>(self)->FrameLoop();
        return 0;
    }

    // A frame that was waited for is always begun and ended, the last one
    // too: the runtime may block the next xrWaitFrame, by whoever makes it,
    // until then.
    void FrameLoop() {
        bool stopping = false;
        while (!stopping) {
            XrFrameState state = {XR_TYPE_FRAME_STATE};
            XrFrameWaitInfo wait = {XR_TYPE_FRAME_WAIT_INFO};
            const XrResult waited = xrWaitFrame(session_, &wait, &state);
            if (thread_left_.load())
                return;
            stopping = thread_stop_.load();
            if (XR_FAILED(waited)) {
                NoteError("xrWaitFrame", waited);
                Sleep(5);
                continue;
            }
            Refresh(state, stopping);
        }
    }

    // One display refresh, from xrBeginFrame to xrEndFrame. Both may block
    // for much of a refresh, so share_ is only taken between the calls.
    void Refresh(const XrFrameState& state, bool stopping) {
        Stopwatch whole, watch;
        ThreadTimes times;
        while (lock_wanted_.load() > 0)
            Sleep(0);
        ScopedLock lock(&lock_);
        watch.Lap(times.lock);
        {
            ScopedLock share(&share_);
            refresh_time_ = state.predictedDisplayTime;
            refresh_period_ = state.predictedDisplayPeriod;
            refresh_seconds_ = NowSeconds();
            if (grid_.index < 0)
                grid_base_ = refresh_time_;
            missed_ = grid_.Note((double)(refresh_time_ - grid_base_) * 1.0e-9,
                                 (double)refresh_period_ * 1.0e-9, refresh_seconds_);
            thread_stats_.missed += (uint32_t)missed_;
            thread_stats_.refreshes++;
        }

        XrFrameEndInfo end = {XR_TYPE_FRAME_END_INFO};
        end.displayTime = state.predictedDisplayTime;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        XrFrameBeginInfo begin = {XR_TYPE_FRAME_BEGIN_INFO};
        const XrResult begun = xrBeginFrame(session_, &begin);
        watch.Lap(times.begin);
        if (XR_FAILED(begun)) {
            NoteError("xrBeginFrame", begun);
            // Closes a frame the runtime still counts as open; an error that
            // changes nothing when there is none.
            xrEndFrame(session_, &end);
            return;
        }

        XrCompositionLayerProjectionView proj_views[2];
        XrCompositionLayerProjection world = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        const XrCompositionLayerBaseHeader* layers[kMaxSubmitLayers] = {};
        FreeBanks();
        if (!stopping && Choose(choice_)) {
            const bool render = state.shouldRender != XR_FALSE;
            painting_ = CanPaint(choice_);
            if (painting_)
                PlaceSpaces(choice_, state.predictedDisplayTime);
            BringImages(choice_, render);
            for (int eye = 0; eye < 2; eye++) {
                proj_views[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
                proj_views[eye].pose = filled_view_[eye].pose;
                proj_views[eye].fov = filled_view_[eye].fov;
                proj_views[eye].subImage.swapchain = swapchain_[eye];
                proj_views[eye].subImage.imageRect = {
                    {0, 0}, {(int32_t)eye_width_, (int32_t)eye_height_}};
            }
            const LayerSet& set = choice_.layers;
            world.layerFlags = painting_ ? 0 : set.world_flags;
            world.space = local_space_;
            world.viewCount = 2;
            world.views = proj_views;
            for (uint32_t i = 0; render && i < set.count; i++) {
                if ((int)i == set.world) {
                    if (filled_number_ >= 0)
                        layers[end.layerCount++] =
                            (const XrCompositionLayerBaseHeader*)&world;
                    continue;
                }
                if (painting_)
                    continue;
                const SwapchainImage* image = FindImage(set.quad[i].subImage.swapchain);
                if (image != nullptr && image->filled)
                    layers[end.layerCount++] =
                        (const XrCompositionLayerBaseHeader*)&set.quad[i];
            }
        }
        watch.Lap(times.copies);
        end.layers = layers;
        const XrResult ended = xrEndFrame(session_, &end);
        watch.Lap(times.end);
        whole.Lap(times.whole);
        if (XR_FAILED(ended))
            NoteError("xrEndFrame", ended);
        FreeBanks();
        ScopedLock share(&share_);
        end_result_ = ended;
        thread_times_.Add(times);
    }

    // The banks whose copies the runtime's context has finished may be
    // written again.
    void FreeBanks() {
        uint32_t done = 0;
        for (int i = 0; i < kBanks; i++)
            if ((queued_ & (1u << i)) != 0 &&
                d3d11_context_->GetData(banks_[i].read_done, nullptr, 0, 0) == S_OK)
                done |= 1u << i;
        if (done == 0)
            return;
        queued_ &= ~done;
        ScopedLock share(&share_);
        reading_ &= ~done;
    }

    // share_ held: whether a newer update's refreshes have begun by `refresh`.
    bool Superseded(const Update& u, int64_t refresh) const {
        for (const Update& other : updates_)
            if (other.valid && other.id > u.id && other.plan.begin <= refresh)
                return true;
        return false;
    }

    // share_ held: put the newest HUD where it belongs at this refresh: around
    // the head the picture was drawn from, and as far along its glide as the
    // refresh is in its update's time. Its own pose is the newest update's, a
    // step at a time. That update need not be the picture's: a picture kept
    // for several refreshes can outlast its update's time.
    void PlaceHud(Choice& c) {
        const Update* at = nullptr;
        for (const Update& u : updates_)
            if (u.valid && u.hud_locked && (at == nullptr || u.id > at->id) &&
                (u.placed ? u.plan.Way(grid_.index) > 0.0 : u.plan.begin <= grid_.index))
                at = &u;
        if (at != nullptr) {
            c.hud_known = true;
            c.hud_yaw = at->hud_yaw +
                        at->hud_turn * (at->placed ? (float)at->plan.Way(grid_.index) : 1.0f);
        }
        if (c.hud_known)
            c.layers.quad[c.layers.hud].pose = c.layers.hud_place.At(c.head, c.hud_yaw);
    }

    // Pick the picture made for this refresh and take a copy of all that is
    // needed to show it. Its bank and the newest update's count as read from
    // here on. False with nothing published.
    //
    // That is the newest update whose refreshes have begun; past its last one
    // its last picture stays, since the next update is late. With none begun,
    // what is up stays up. In menus, where nothing is placed for a moment,
    // the newest is shown at once.
    bool Choose(Choice& c) {
        ScopedLock share(&share_);
        const Update& u = updates_[newest_];
        if (!u.valid)
            return false;
        c.bank = -1;
        for (int i = 0; i < kBanks; i++)
            if (updates_[i].valid && updates_[i].plan.begin <= grid_.index &&
                !Superseded(updates_[i], grid_.index))
                c.bank = i;
        if (!u.placed && c.bank >= 0 && !updates_[c.bank].placed)
            c.bank = newest_;
        // One shown at once may be ahead of its refreshes: never back from it.
        if (c.bank >= 0 && filled_number_ >= 0 && updates_[c.bank].id < filled_update_)
            c.bank = -1;
        c.layer_bank = newest_;
        c.layers = u.layers;
        c.published = u.published;
        chosen_ = 1u << c.layer_bank;
        if (c.bank < 0 && filled_number_ >= 0) {
            c.number = filled_number_;
            c.posed = true;
            c.hold = false;
        } else {
            if (c.bank < 0)
                c.bank = newest_;
            const Update& from = updates_[c.bank];
            int step = 0;
            while (step + 1 < from.count && from.plan.start[step + 1] <= grid_.index)
                step++;
            c.picture = step == from.count - 1 ? 0 : step + 1;
            c.number = (int64_t)from.id * kMaxPictures + step;
            c.update = from.id;
            c.fraction = from.placed ? from.plan.fraction[step] : 1.0;
            c.view[0] = from.view[c.picture][0];
            c.view[1] = from.view[c.picture][1];
            c.posed = from.posed;
            c.hand_time = from.hand_time[c.picture];
            c.head = from.head[c.picture];
            c.hold = from.placed && grid_.index > from.plan.end;
            chosen_ |= 1u << c.bank;
        }
        reading_ |= chosen_;
        if (smooth_hud_.load() && c.posed && c.layers.hud >= 0)
            PlaceHud(c);
        return true;
    }

    // Bring the picture and the quads' images into their swapchains where
    // they are not there already, and mark the banks read from.
    void BringImages(const Choice& c, bool render) {
        uint32_t used = 0;
        bool up = true;  // the picture is there, or not wanted now
        if (render) {
            // Drawn on, a picture is made anew for each refresh: the HUD may
            // have changed over the same one.
            if (c.posed && c.bank >= 0 && (painting_ || c.number != filled_number_)) {
                up = CopyPicture(c);
                if (up)
                    used |= 1u << c.bank | (painting_ ? 1u << c.layer_bank : 0u);
            }
            for (uint32_t i = 0; !painting_ && i < c.layers.source_count; i++)
                if (CopySource(c.layers.source[i]) && c.layers.source[i].banked)
                    used |= 1u << c.layer_bank;
        }
        for (int i = 0; i < kBanks; i++)
            if ((used & (1u << i)) != 0) {
                d3d11_context_->End(banks_[i].read_done);
                queued_ |= 1u << i;
            }
        if (used != 0)
            d3d11_context_->Flush();  // or the queries wait for the next one
        ScopedLock share(&share_);
        // A bank nothing was copied from, now or in a copy still queued, is
        // free at once.
        for (int i = 0; i < kBanks; i++)
            if ((chosen_ & (1u << i)) != 0 && (queued_ & (1u << i)) == 0)
                reading_ &= ~(1u << i);
        const bool hold = c.hold || !up;
        if (hold)
            thread_stats_.holds++;
        if (filled_number_ >= 0 && filled_picture_ != 0)
            thread_stats_.between++;
    }

    // The state of a swapchain's images, taken into the table when it is not
    // there yet. Null when the table is full.
    SwapchainImage* FindImage(XrSwapchain sc) {
        SwapchainImage* free = nullptr;
        for (SwapchainImage& s : images_) {
            if (s.swapchain == sc)
                return &s;
            if (free == nullptr && s.swapchain == XR_NULL_HANDLE)
                free = &s;
        }
        if (free != nullptr)
            free->swapchain = sc;
        return free;
    }

    // Acquire and wait for an image that may be written. False when it is not
    // free yet.
    bool ReadyImage(SwapchainImage& s) {
        if (!s.acquired) {
            XrSwapchainImageAcquireInfo acquire = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            const XrResult xr = xrAcquireSwapchainImage(s.swapchain, &acquire, &s.index);
            if (XR_FAILED(xr)) {
                NoteError("xrAcquireSwapchainImage", xr);
                return false;
            }
            s.acquired = true;
        }
        if (!s.ready) {
            XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wait.timeout = kImageWaitNs;
            const XrResult xr = xrWaitSwapchainImage(s.swapchain, &wait);
            if (xr == XR_TIMEOUT_EXPIRED) {  // a success code
                ScopedLock share(&share_);
                thread_stats_.image_timeouts++;
            } else if (XR_FAILED(xr)) {
                NoteError("xrWaitSwapchainImage", xr);
            } else {
                s.ready = true;
            }
        }
        return s.ready;
    }

    // Hand a written image back to the runtime.
    void ReleaseImage(SwapchainImage& s) {
        XrSwapchainImageReleaseInfo release = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        const XrResult xr = xrReleaseSwapchainImage(s.swapchain, &release);
        if (XR_FAILED(xr))
            NoteError("xrReleaseSwapchainImage", xr);
        s.acquired = s.ready = false;
        s.filled = true;
    }

    // Bring a quad's image into its swapchain. True when a copy was queued;
    // an image that is not free in time leaves the one before it up, and the
    // next refresh tries again.
    bool CopySource(const LayerSource& src) {
        SwapchainImage* s = FindImage(src.swapchain);
        if (s == nullptr || (s->filled && s->version == src.version) ||
            !ReadyImage(*s))
            return false;
        if (src.pixels != nullptr)
            d3d11_context_->UpdateSubresource(src.images[s->index], 0, nullptr,
                                              src.pixels->data(), src.width * 4, 0);
        else
            d3d11_context_->CopyResource(src.images[s->index], src.texture);
        ReleaseImage(*s);
        s->version = src.version;
        return true;
    }

    // ---- quads drawn into the eyes' pictures ----
    //
    // Handed over as layers at every refresh, SteamVR now and then shows all
    // the quads as they were seconds before, for a single refresh: a menu or a
    // keyboard closed long since, over a world that is right, although the
    // images handed over are right each time. So the quads are drawn
    // into the eyes' pictures, where the compositor would have put them, and
    // the frame has the one layer. In play each refresh has its own picture,
    // drawn from the head's place for its moment, so the HUD stays as still as
    // a layer does. A menu is one picture for each update.
    bool CanPaint(const Choice& c) {
        return paint_quads_.load() && c.posed && c.layers.world >= 0 &&
               (c.bank < 0 || banks_[c.bank].pictures.view != nullptr) &&
               painter_.Prepare(d3d11_device_);
    }

    static XrVector3f Turned(const XrQuaternionf& q, const XrVector3f& v) {
        const float tx = 2.0f * (q.y * v.z - q.z * v.y), ty = 2.0f * (q.z * v.x - q.x * v.z),
                    tz = 2.0f * (q.x * v.y - q.y * v.x);
        return {v.x + q.w * tx + q.y * tz - q.z * ty, v.y + q.w * ty + q.z * tx - q.x * tz,
                v.z + q.w * tz + q.x * ty - q.y * tx};
    }
    static XrVector3f Placed(const XrPosef& pose, const XrVector3f& v) {
        const XrVector3f t = Turned(pose.orientation, v);
        return {t.x + pose.position.x, t.y + pose.position.y, t.z + pose.position.z};
    }

    // The head is where the picture was drawn from, between its two eyes; the
    // grips are where the picture has the hands, or, without hands of its own,
    // where the runtime expects them when this refresh is shown.
    void PlaceSpaces(const Choice& c, XrTime time) {
        const XrPosef &l = c.view[0].pose, &r = c.view[1].pose;
        const float side = l.orientation.x * r.orientation.x + l.orientation.y * r.orientation.y +
                                   l.orientation.z * r.orientation.z +
                                   l.orientation.w * r.orientation.w < 0.0f ? -1.0f : 1.0f;
        XrQuaternionf q = {l.orientation.x + side * r.orientation.x,
                           l.orientation.y + side * r.orientation.y,
                           l.orientation.z + side * r.orientation.z,
                           l.orientation.w + side * r.orientation.w};
        const float n = 1.0f / sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
        paint_head_.orientation = {q.x * n, q.y * n, q.z * n, q.w * n};
        paint_head_.position = {0.5f * (l.position.x + r.position.x),
                                0.5f * (l.position.y + r.position.y),
                                0.5f * (l.position.z + r.position.z)};
        for (int h = 0; h < 2; h++) {
            paint_grip_valid_[h] = false;
            bool wanted = false;
            for (uint32_t i = 0; i < c.layers.count; i++)
                wanted = wanted || ((int)i != c.layers.world &&
                                    c.layers.quad[i].space == grip_space_[h]);
            if (!wanted || grip_space_[h] == XR_NULL_HANDLE)
                continue;
            const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                                              XR_SPACE_LOCATION_POSITION_VALID_BIT;
            XrSpaceLocation at = {XR_TYPE_SPACE_LOCATION};
            const XrTime when = c.hand_time != 0 ? c.hand_time : time;
            if (XR_FAILED(xrLocateSpace(grip_space_[h], local_space_, when, &at)) ||
                (at.locationFlags & need) != need)
                continue;
            Wave(h, when, at.pose);
            paint_grip_[h] = at.pose;
            paint_grip_valid_[h] = true;
        }
    }

    // A quad's picture as something to draw from; its pixels go to the card
    // when they changed.
    ID3D11ShaderResourceView* PaintSource(const LayerSet& set, XrSwapchain sc) {
        for (uint32_t i = 0; i < set.source_count; i++) {
            const LayerSource& src = set.source[i];
            if (src.swapchain != sc)
                continue;
            if (src.banked)
                return src.view;
            SwapchainImage* s = FindImage(sc);
            if (s == nullptr)
                return nullptr;
            if (s->paint_view != nullptr && s->paint_version == src.version)
                return s->paint_view;
            if (src.pixels == nullptr) {
                if (FAILED(d3d11_device_->CreateShaderResourceView(src.texture, nullptr,
                                                                   &s->paint_view)))
                    s->paint_view = nullptr;
            } else {
                if (s->paint == nullptr) {
                    D3D11_TEXTURE2D_DESC desc = {};
                    desc.Width = src.width;
                    desc.Height = (UINT)(src.pixels->size() / src.width);
                    desc.MipLevels = desc.ArraySize = 1;
                    desc.Format = (DXGI_FORMAT)swapchain_format_;
                    desc.SampleDesc.Count = 1;
                    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    if (FAILED(d3d11_device_->CreateTexture2D(&desc, nullptr, &s->paint)) ||
                        FAILED(d3d11_device_->CreateShaderResourceView(s->paint, nullptr,
                                                                       &s->paint_view)))
                        return nullptr;
                }
                d3d11_context_->UpdateSubresource(s->paint, 0, nullptr, src.pixels->data(),
                                                  src.width * 4, 0);
            }
            s->paint_version = src.version;
            return s->paint_view;
        }
        return nullptr;
    }

    // An eye's half of a picture in its bank, over the whole target.
    quadpaint::Painter::Quad WholeEye(int picture, int eye) const {
        quadpaint::Painter::Quad q;
        for (int k = 0; k < 4; k++) {
            q.corner[k][0] = (k & 1) != 0 ? 1.0f : -1.0f;
            q.corner[k][1] = (k & 2) != 0 ? -1.0f : 1.0f;
            q.corner[k][2] = 0.5f;
            q.corner[k][3] = 1.0f;
        }
        q.part[0] = 0.5f * (float)eye;
        q.part[1] = (float)picture / (float)pictures_;
        q.part[2] = 0.5f;
        q.part[3] = 1.0f / (float)pictures_;
        return q;
    }

    // Draw the choice's quads over the picture just copied into this image.
    void PaintQuads(const Choice& c, int eye, SwapchainImage& image) {
        ID3D11RenderTargetView*& target = image.target[image.index & 7];
        if (target == nullptr) {
            D3D11_RENDER_TARGET_VIEW_DESC desc = {};
            desc.Format = (DXGI_FORMAT)swapchain_format_;
            desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            if (FAILED(d3d11_device_->CreateRenderTargetView(swapchain_image_[eye][image.index],
                                                             &desc, &target))) {
                target = nullptr;
                paint_quads_.store(false);  // as layers from the next refresh on
                return;
            }
        }
        const XrView& view = c.view[eye];
        const XrQuaternionf& e = view.pose.orientation;
        const XrQuaternionf back = {-e.x, -e.y, -e.z, e.w};
        const float l = tanf(view.fov.angleLeft), r = tanf(view.fov.angleRight),
                    u = tanf(view.fov.angleUp), d = tanf(view.fov.angleDown);
        painter_.Begin(d3d11_context_, target, eye_width_, eye_height_);
        if (c.layers.world_flags != 0) {
            const float nothing[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            d3d11_context_->ClearRenderTargetView(target, nothing);
        }
        for (uint32_t i = 0; i < c.layers.count; i++) {
            if ((int)i == c.layers.world) {
                if (c.layers.world_flags != 0)
                    painter_.Draw(d3d11_context_, banks_[c.bank].pictures.view,
                                  WholeEye(c.picture, eye), quadpaint::Premultiplied);
                continue;
            }
            const XrCompositionLayerQuad& quad = c.layers.quad[i];
            const XrPosef* space = nullptr;  // null = LOCAL, as the views are
            if (quad.space == view_space_)
                space = &paint_head_;
            for (int h = 0; h < 2; h++)
                if (quad.space == grip_space_[h] && paint_grip_valid_[h])
                    space = &paint_grip_[h];
            if (space == nullptr && quad.space != local_space_)
                continue;  // on a controller that is not tracked
            ID3D11ShaderResourceView* source =
                PaintSource(c.layers, quad.subImage.swapchain);
            if (source == nullptr)
                continue;
            quadpaint::Painter::Quad on_eye;
            for (int k = 0; k < 4; k++) {
                const XrVector3f on = {((k & 1) != 0 ? 0.5f : -0.5f) * quad.size.width,
                                       ((k & 2) != 0 ? -0.5f : 0.5f) * quad.size.height, 0.0f};
                XrVector3f at = Placed(quad.pose, on);
                if (space != nullptr)
                    at = Placed(*space, at);
                at = {at.x - view.pose.position.x, at.y - view.pose.position.y,
                      at.z - view.pose.position.z};
                const XrVector3f v = Turned(back, at);
                const float w = -v.z;
                on_eye.corner[k][0] = (2.0f * v.x - (r + l) * w) / (r - l);
                on_eye.corner[k][1] = (2.0f * v.y - (u + d) * w) / (u - d);
                on_eye.corner[k][2] = 0.5f * w;
                on_eye.corner[k][3] = w;
            }
            painter_.Draw(d3d11_context_, source, on_eye,
                          quad.layerFlags == 0 ? quadpaint::Opaque : quadpaint::Over);
        }
        painter_.End(d3d11_context_);
    }


    // Copy a picture out of its bank into the eye swapchains. Both images
    // must be free before either is written, so the eyes never show two
    // different pictures.
    bool CopyPicture(const Choice& c) {
        SwapchainImage* image[2];
        for (int eye = 0; eye < 2; eye++) {
            if (swapchain_[eye] == XR_NULL_HANDLE)
                return false;
            image[eye] = FindImage(swapchain_[eye]);
            if (image[eye] == nullptr || !ReadyImage(*image[eye]))
                return false;
        }
        for (int eye = 0; eye < 2; eye++) {
            const D3D11_BOX box = {eye_width_ * (UINT)eye,
                                   eye_height_ * (UINT)c.picture, 0,
                                   eye_width_ * (UINT)(eye + 1),
                                   eye_height_ * (UINT)(c.picture + 1), 1};
            // In a menu the world lies over the backdrop and is drawn as well.
            if (!painting_ || c.layers.world_flags == 0)
                d3d11_context_->CopySubresourceRegion(
                    swapchain_image_[eye][image[eye]->index], 0, 0, 0, 0,
                    banks_[c.bank].pictures.runtime, 0, &box);
            if (painting_)
                PaintQuads(c, eye, *image[eye]);
            filled_view_[eye] = c.view[eye];
        }
        for (int eye = 0; eye < 2; eye++)
            ReleaseImage(*image[eye]);
        filled_number_ = c.number;
        filled_picture_ = c.picture;
        filled_update_ = c.update;
        filled_fraction_ = c.fraction;
        return true;
    }

    bool CreateDeviceOnLuid(LUID luid, ID3D11Device*& device,
                            ID3D11DeviceContext*& context) {
        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory)))
            return false;
        IDXGIAdapter1* adapter = nullptr;
        IDXGIAdapter1* candidate = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &candidate) == S_OK; i++) {
            DXGI_ADAPTER_DESC1 desc;
            candidate->GetDesc1(&desc);
            if (desc.AdapterLuid.LowPart == luid.LowPart &&
                desc.AdapterLuid.HighPart == luid.HighPart) {
                adapter = candidate;
                break;
            }
            candidate->Release();
        }
        factory->Release();
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0,
                                            D3D_FEATURE_LEVEL_10_0};
        const HRESULT hr = D3D11CreateDevice(
            adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
            nullptr, 0, levels, 2, D3D11_SDK_VERSION, &device, nullptr,
            &context);
        if (adapter)
            adapter->Release();
        return SUCCEEDED(hr);
    }

    bool CreateSwapchains(UINT width, UINT height) {
        ReleaseSwapchains();
        // sRGB-typed BGRA preferred: bit-preserving CopyResource from the
        // game's A8R8G8B8 targets, displayed as the sRGB values they are.
        uint32_t format_count = 0;
        xrEnumerateSwapchainFormats(session_, 0, &format_count, nullptr);
        int64_t formats[64] = {};
        if (format_count > 64)
            format_count = 64;
        xrEnumerateSwapchainFormats(session_, 64, &format_count, formats);
        const int64_t wanted[] = {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                                  DXGI_FORMAT_B8G8R8A8_UNORM};
        swapchain_format_ = 0;
        for (int64_t want : wanted) {
            for (uint32_t i = 0; i < format_count && swapchain_format_ == 0; i++)
                if (formats[i] == want)
                    swapchain_format_ = want;
            if (swapchain_format_ != 0)
                break;
        }
        if (swapchain_format_ == 0) {
            SetStatus("no BGRA swapchain format offered (%u formats)", format_count);
            probe::Log("openxr: %s", status_);
            return false;
        }
        if (swapchain_format_ == DXGI_FORMAT_B8G8R8A8_UNORM)
            probe::Log("openxr: WARNING sRGB format unavailable - colors may wash out");
        for (int eye = 0; eye < 2; eye++) {
            if (!CreateOneSwapchain(width, height, swapchain_[eye],
                                    swapchain_image_[eye],
                                    swapchain_image_count_[eye])) {
                SetStatus("xrCreateSwapchain(eye %d) failed", eye);
                probe::Log("openxr: %s", status_);
                ReleaseSwapchains();
                return false;
            }
        }
        eye_width_ = width;
        eye_height_ = height;
        return true;
    }

    // One color swapchain in the already-picked format; fills the runtime-
    // owned image pointers. Used for every swapchain.
    bool CreateOneSwapchain(UINT width, UINT height, XrSwapchain& swapchain,
                            ID3D11Texture2D* image_out[8], uint32_t& count_out) {
        GameLock lock(*this);
        XrSwapchainCreateInfo info = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                          XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        info.format = swapchain_format_;
        info.sampleCount = 1;
        info.width = width;
        info.height = height;
        info.faceCount = 1;
        info.arraySize = 1;
        info.mipCount = 1;
        if (XR_FAILED(xrCreateSwapchain(session_, &info, &swapchain)))
            return false;
        XrSwapchainImageD3D11KHR images[8];
        for (auto& image : images)
            image = {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR};
        uint32_t image_count = 0;
        if (XR_FAILED(xrEnumerateSwapchainImages(
                swapchain, 8, &image_count,
                (XrSwapchainImageBaseHeader*)images))) {
            xrDestroySwapchain(swapchain);
            swapchain = XR_NULL_HANDLE;
            return false;
        }
        count_out = image_count;
        for (uint32_t i = 0; i < image_count && i < 8; i++)
            image_out[i] = images[i].texture;  // runtime-owned
        return true;
    }

    void ReleaseSwapchains() {
        for (int eye = 0; eye < 2; eye++) {
            DestroySwapchain(swapchain_[eye]);
            swapchain_image_count_[eye] = 0;
            memset(swapchain_image_[eye], 0, sizeof(swapchain_image_[eye]));
        }
        DestroySwapchain(hud_swapchain_);
        hud_swapchain_image_count_ = 0;
        memset(hud_swapchain_image_, 0, sizeof(hud_swapchain_image_));
        DestroySwapchain(menu_swapchain_);
        menu_swapchain_image_count_ = 0;
        memset(menu_swapchain_image_, 0, sizeof(menu_swapchain_image_));
        DestroySwapchain(tune_swapchain_);
        tune_swapchain_image_count_ = 0;
        memset(tune_swapchain_image_, 0, sizeof(tune_swapchain_image_));
        if (tune_texture_ != nullptr) {
            tune_texture_->Release();
            tune_texture_ = nullptr;
        }
        tune_visible_until_ms_ = 0;
        DestroySwapchain(tele_swapchain_);
        tele_swapchain_image_count_ = 0;
        memset(tele_swapchain_image_, 0, sizeof(tele_swapchain_image_));
        if (tele_texture_ != nullptr) {
            tele_texture_->Release();
            tele_texture_ = nullptr;
        }
        tele_visible_ = false;
        for (int slot = 0; slot < kPanelSlots; slot++)
            ReleasePanel(slot);
        ReleasePad();
    }

    void ReleaseEyeTextures() {
        ReleaseBanks();
        if (wide_texture_) {
            wide_texture_->Release();
            wide_texture_ = nullptr;
        }
    }

    void ReleaseHudTexture() {
        DestroySwapchain(hud_swapchain_);
        ReleaseStages(&Bank::hud);
        hud_swapchain_image_count_ = 0;
        memset(hud_swapchain_image_, 0, sizeof(hud_swapchain_image_));
        if (hud_texture_ != nullptr) {
            hud_texture_->Release();
            hud_texture_ = nullptr;
        }
        hud_width_ = hud_height_ = 0;
        hud_visible_ = false;
    }

    void ReleaseMenuTexture() {
        DestroySwapchain(menu_swapchain_);
        ReleaseStages(&Bank::menu);
        menu_swapchain_image_count_ = 0;
        memset(menu_swapchain_image_, 0, sizeof(menu_swapchain_image_));
        if (menu_texture_ != nullptr) {
            menu_texture_->Release();
            menu_texture_ = nullptr;
        }
        menu_width_ = menu_height_ = 0;
        menu_below_visible_ = menu_above_visible_ = false;
    }

    void ShutdownInstanceOnly() {
        if (instance_ != XR_NULL_HANDLE) {
            xrDestroyInstance(instance_);
            instance_ = XR_NULL_HANDLE;
        }
        system_ = XR_NULL_SYSTEM_ID;
    }

    void SetStatus(const char* format, ...) {
        va_list args;
        va_start(args, format);
        vsnprintf(status_, sizeof(status_), format, args);
        va_end(args);
    }

    void Fail(char* error, size_t error_len, const char* format, ...) {
        va_list args;
        va_start(args, format);
        vsnprintf(status_, sizeof(status_), format, args);
        va_end(args);
        if (error != nullptr && error_len > 0)
            strncpy_s(error, error_len, status_, _TRUNCATE);
        probe::Log("openxr: init failed: %s", status_);
        diag::Log("openxr: init failed: %s", status_);
    }

    XrInstance instance_ = XR_NULL_HANDLE;
    XrSystemId system_ = XR_NULL_SYSTEM_ID;
    XrSession session_ = XR_NULL_HANDLE;
    XrSpace local_space_ = XR_NULL_HANDLE;
    XrSpace view_space_ = XR_NULL_HANDLE;
    bool session_running_ = false;
    bool frame_open_ = false;
    XrTime predicted_display_time_ = 0;

    ID3D11Device* d3d11_device_ = nullptr;
    ID3D11DeviceContext* d3d11_context_ = nullptr;
    ID3D11Texture2D* wide_texture_ = nullptr;  // both eyes side by side
    XrSwapchain swapchain_[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    ID3D11Texture2D* swapchain_image_[2][8] = {};  // runtime-owned, not Released
    uint32_t swapchain_image_count_[2] = {};
    int64_t swapchain_format_ = 0;
    UINT eye_width_ = 0, eye_height_ = 0;

    // The dedicated HUD texture (shared from the game's D3D9Ex device)
    // and the quad-layer swapchain it is copied into.
    ID3D11Texture2D* hud_texture_ = nullptr;
    XrSwapchain hud_swapchain_ = XR_NULL_HANDLE;
    ID3D11Texture2D* hud_swapchain_image_[8] = {};  // runtime-owned
    uint32_t hud_swapchain_image_count_ = 0;
    UINT hud_width_ = 0, hud_height_ = 0;
    bool hud_visible_ = false;

    // Menu world-lock: the below-quad texture + swapchain, the per-frame
    // quad visibility, and the captured anchor.
    ID3D11Texture2D* menu_texture_ = nullptr;
    XrSwapchain menu_swapchain_ = XR_NULL_HANDLE;
    ID3D11Texture2D* menu_swapchain_image_[8] = {};  // runtime-owned
    uint32_t menu_swapchain_image_count_ = 0;
    UINT menu_width_ = 0, menu_height_ = 0;
    bool menu_below_visible_ = false;
    bool menu_above_visible_ = false;
    XrPosef menu_anchor_ = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    bool menu_anchor_valid_ = false;
    XrPosef head_xr_pose_ = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    bool head_xr_valid_ = false;
    // HUD lock (SetHudAnchor): the level LOCAL-space forward the gameplay
    // HUD quad faces along while Config::hud_lock is on.
    bool hud_anchor_valid_ = false;
    float hud_anchor_fx_ = 0.0f, hud_anchor_fz_ = -1.0f;
    float HudYaw() const { return atan2f(-hud_anchor_fx_, -hud_anchor_fz_); }
    // Whether the frame being submitted has its HUD placed by the lock, and
    // where; the direction an update ago.
    bool hud_locked_ = false;
    HudPlace hud_place_;
    static constexpr float kHudJump = 0.35f;  // radians in one update
    bool hud_yaw_was_valid_ = false;
    float hud_yaw_was_ = 0.0f;

    // Panel slots (ShowPanel): each a caller-rasterized image in its own
    // texture + quad swapchain, at `pose` while `visible`: in LOCAL space,
    // or relative to a hand's grip action space (SetPanelSpace).
    struct Panel {
        XrSwapchain swapchain = XR_NULL_HANDLE;
        ID3D11Texture2D* swapchain_image[8] = {};  // runtime-owned
        uint32_t swapchain_image_count = 0;
        ID3D11Texture2D* texture = nullptr;
        UINT width = 0, height = 0;
        bool visible = false;
        int space_hand = -1;  // -1 = LOCAL space, 0 / 1 = grip_space_[hand]
        XrPosef pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
        float width_m = 0.8f;
        bool failure_logged = false;
        Upload upload;
    };
    Panel panels_[kPanelSlots];
    // The keyboard's hand rays (SetPanelRay): two quads over one beam
    // texture, drawn only while the keyboard's panel is up.
    XrSwapchain ray_swapchain_ = XR_NULL_HANDLE;
    ID3D11Texture2D* ray_swapchain_image_[8] = {};  // runtime-owned
    uint32_t ray_swapchain_image_count_ = 0;
    ID3D11Texture2D* ray_texture_ = nullptr;
    bool ray_visible_[2] = {};
    XrPosef ray_pose_[2] = {};
    float ray_length_[2] = {}, ray_width_[2] = {};
    // The padding quad (EnsurePadTexture): a transparent image and its
    // quad swapchain.
    XrSwapchain pad_swapchain_ = XR_NULL_HANDLE;
    ID3D11Texture2D* pad_swapchain_image_[8] = {};  // runtime-owned
    uint32_t pad_swapchain_image_count_ = 0;
    ID3D11Texture2D* pad_texture_ = nullptr;
    bool pad_failed_ = false;

    // In-headset tuning readout (ShowTuneText): our own CPU-written
    // texture + the quad swapchain it is copied into; the quad shows
    // until the deadline passes (0 = hidden).
    static constexpr UINT kTuneWidth = 512, kTuneHeight = 128;
    // Teleport menu quad (ShowMenuText): title band + up to 18 item rows.
    static constexpr UINT kTeleWidth = 512, kTeleHeight = 768;
    XrSwapchain tele_swapchain_ = XR_NULL_HANDLE;
    ID3D11Texture2D* tele_swapchain_image_[8] = {};  // runtime-owned
    uint32_t tele_swapchain_image_count_ = 0;
    ID3D11Texture2D* tele_texture_ = nullptr;
    bool tele_visible_ = false;
    ID3D11Texture2D* tune_texture_ = nullptr;
    XrSwapchain tune_swapchain_ = XR_NULL_HANDLE;
    ID3D11Texture2D* tune_swapchain_image_[8] = {};  // runtime-owned
    uint32_t tune_swapchain_image_count_ = 0;
    ULONGLONG tune_visible_until_ms_ = 0;
    Upload tune_upload_, tele_upload_;

    XrView render_view_[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    bool render_views_valid_ = false;
    D3DMATRIX eye_view_append_[2] = {};
    D3DMATRIX head_pose_ = Identity();
    D3DMATRIX eye_to_head_[2] = {Identity(), Identity()};
    bool head_pose_valid_ = false;
    bool recentered_ = false;
    float raw_tangent_[2][4] = {};   // per eye: left, right, up, down (y-up)
    float eye_offset_m_[2][3] = {};  // eye-to-head translation, meters
    bool eye_data_valid_ = false;
    // The controller action set + per-hand log/edge state.
    XrActionSet action_set_ = XR_NULL_HANDLE;
    XrAction act_grip_pose_ = XR_NULL_HANDLE, act_aim_pose_ = XR_NULL_HANDLE;
    XrAction act_trigger_ = XR_NULL_HANDLE, act_squeeze_ = XR_NULL_HANDLE;
    XrAction act_stick_ = XR_NULL_HANDLE, act_stick_click_ = XR_NULL_HANDLE;
    XrAction act_primary_ = XR_NULL_HANDLE, act_secondary_ = XR_NULL_HANDLE;
    XrAction act_menu_ = XR_NULL_HANDLE, act_haptic_ = XR_NULL_HANDLE;
    XrPath hand_path_[2] = {XR_NULL_PATH, XR_NULL_PATH};
    XrSpace grip_space_[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    XrSpace aim_space_[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    bool actions_ready_ = false;
    bool hp_profile_available_ = false;
    bool input_focused_ = false;
    bool profiles_logged_ = false;
    bool ctl_active_[2] = {};
    int grip_track_state_[2] = {};  // 0 lost, 1 extrapolated, 2 tracked
    bool trigger_down_[2] = {};
    bool prev_stick_click_[2] = {}, prev_primary_[2] = {};
    bool prev_secondary_[2] = {}, prev_menu_[2] = {};
    ControllerState cs_;  // last focused sync's snapshot
    // Grip poses in game convention (see GetHandPose).
    D3DMATRIX hand_pose_[2] = {Identity(), Identity()};
    bool hand_pose_valid_[2] = {};
    // Aim poses, same convention (see GetHandAimPose).
    D3DMATRIX aim_pose_[2] = {Identity(), Identity()};
    bool aim_pose_valid_[2] = {};

    XrResult last_submit_error_ = XR_SUCCESS;
    // The submit log's state (LogSubmit): the last list and result logged,
    // how many frames they have held, the pairs already logged in full and
    // the count of repeat lines.
    XrResult logged_submit_result_ = XR_SUCCESS;
    char logged_layer_list_[200] = "";
    uint32_t submit_run_frames_ = 0;
    uint32_t submit_seen_[kSubmitSeenMax] = {};
    uint32_t submit_seen_count_ = 0;
    uint32_t submit_summary_lines_ = 0;
    uint32_t submit_count_ = 0;
    DWORD submit_window_start_ = 0;
    // The runtime's composition layer limit (XrSystemGraphicsProperties;
    // 0 = unread, and kMaxSubmitLayers alone bounds a frame - the core
    // spec guarantees at least 16) and whether a frame has already had to
    // drop layers past the bound.
    uint32_t runtime_max_layers_ = 0;
    bool layer_overflow_logged_ = false;

    // ---- smooth camera ----
    // Wanted for this session; the thread itself runs while the session does.
    bool thread_mode_ = false;
    HANDLE thread_ = nullptr;  // null = the game thread runs the frame loop
    std::atomic<bool> thread_stop_{false};
    std::atomic<bool> thread_left_{false};  // did not stop in time
    std::atomic<bool> paint_quads_{true};   // SetQuadPainting
    std::atomic<bool> smooth_hud_{true};    // SetHudSmoothing

    struct Stats {
        // Counted on the game thread.
        uint32_t updates = 0, singles = 0, passed = 0, planned = 0;
        uint32_t slow_copies = 0, no_bank = 0, unproven = 0;
        // Counted on the frame thread.
        uint32_t refreshes = 0, missed = 0, holds = 0, between = 0;
        uint32_t image_timeouts = 0, errors = 0;
    };
    struct ThreadTimes {
        Span lock, begin, copies, end, whole;
        void Add(const ThreadTimes& t) {
            lock.Add(t.lock);
            begin.Add(t.begin);
            copies.Add(t.copies);
            end.Add(t.end);
            whole.Add(t.whole);
        }
    };

    // Game thread only: its own D3D11 device, the game's shared handles, what
    // SetPictureCount asked for, the attached number of pictures,
    // single-picture updates in a row, the poses the next update's in-between
    // pictures (1 and up) are drawn from, and the update being put together.
    ID3D11Device* own_device_ = nullptr;
    ID3D11DeviceContext* own_context_ = nullptr;
    HANDLE wide_handle_ = nullptr, hud_handle_ = nullptr, menu_handle_ = nullptr;
    int picture_count_ = 1;
    int pictures_ = 1;
    int single_run_ = 0;
    // The next update's plan, and whether the drawing side placed a camera by
    // it.
    smoothplan::Planner planner_;
    smoothplan::Plan plan_;
    bool plan_asked_ = false;
    int divider_ = 1;        // refreshes to a picture
    double picture_period_ = 0.0;  // the same in seconds
    int divider_least_ = 0;  // SetPictureDivider
    smoothplan::Governor governor_;
    bool govern_ = true;        // SetPictureGovernor
    double update_work_ = 0.0;  // NoteUpdateWork; 0 = not for this update
    int governor_lines_ = 0;
    Span work_span_;
    D3DMATRIX between_head_[kMaxPictures] = {};
    XrVector3f between_head_at_[kMaxPictures] = {};  // the same, in meters
    XrView between_view_[kMaxPictures][2] = {};
    bool between_valid_ = false;
    // The hands per picture (LocatePictureHands), the moments they are at, and
    // how long before its picture that is, with the last one at the moment of
    // the update's own hands.
    static constexpr double kHandDelayJump = 0.050;  // seconds
    D3DMATRIX picture_hand_[kMaxPictures][2] = {};
    bool picture_hand_valid_[2] = {};
    XrTime picture_hand_time_[kMaxPictures] = {};
    double hand_delay_ = 0.0;
    bool hand_delay_known_ = false;
    int filling_bank_ = -1;
    LayerSource sources_[kMaxSubmitLayers];
    uint32_t source_count_ = 0;
    XrResult reported_error_ = XR_SUCCESS;
    const char* reported_error_call_ = nullptr;
    int error_lines_ = 0;
    Stats game_stats_;
    Stopwatch copy_watch_;
    Span copy_span_, share_wait_, lock_wait_;

    // Under lock_, with the runtime's context and the swapchains; the frame
    // thread's in play.
    CRITICAL_SECTION lock_;
    std::atomic<int> lock_wanted_{0};  // the game thread waits for it
    Bank banks_[kBanks];               // which one is whose: under share_
    SwapchainImage images_[16];
    uint32_t chosen_ = 0;  // banks this refresh may read (bits)
    uint32_t queued_ = 0;  // banks whose read_done is still out
    Choice choice_;
    // The picture in the eye swapchains (-1 = none) and what it was drawn from.
    int64_t filled_number_ = -1;
    int filled_picture_ = 0;
    uint32_t filled_update_ = 0;
    double filled_fraction_ = 1.0;
    // PaintQuads: this refresh's quads go into the eyes' pictures; where the
    // head and the grips are for it.
    quadpaint::Painter painter_;
    bool painting_ = false;
    XrPosef paint_head_ = {{0, 0, 0, 1}, {0, 0, 0}};
    XrPosef paint_grip_[2] = {};
    bool paint_grip_valid_[2] = {};
    int missed_ = 0;  // refreshes missed before this one
    XrView filled_view_[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};

    // Under share_.
    CRITICAL_SECTION share_;
    Update updates_[kBanks];
    int newest_ = 0;
    uint32_t reading_ = 0;  // banks the frame thread may still read (bits)
    uint32_t update_id_ = 0;
    // The display's refreshes, in seconds from grid_base_ (set once, before
    // the first is in the grid).
    smoothplan::RefreshGrid grid_;
    XrTime grid_base_ = 0;
    XrTime refresh_time_ = 0;  // the latest refresh's predicted display time
    XrDuration refresh_period_ = 0;
    double refresh_seconds_ = 0.0;  // NowSeconds when it was given
    XrResult end_result_ = XR_SUCCESS;
    XrResult thread_error_ = XR_SUCCESS;
    const char* thread_error_call_ = nullptr;
    Stats thread_stats_;
    ThreadTimes thread_times_;
    bool ready_ = false;
    char status_[512] = "VR not started (OpenXR)";
};

}  // namespace

static OpenXRBackend& Backend() {
    static OpenXRBackend backend;
    return backend;
}

VRInterface* GetOpenXRBackend() { return &Backend(); }


}  // namespace vrmod
