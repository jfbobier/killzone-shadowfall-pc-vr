// SPDX-License-Identifier: GPL-2.0-or-later
// flat2vr harness: see kz_vr.h.
//
// Data flow
//   headset thread (FrameLoop): xrWaitFrame -> head pose (LOCAL) -> shows the newest published frame -> xrEndFrame
//   game thread (gow3gpu_vr_camera, from the player view's camera update): the game's camera turned and moved by the head
//     relative to a yaw-only reference, plus the eye offset for alternate-eye stereo; each pose written is recorded.
//   GPU command thread: NoteFrameCamera (the frame's world camera) finds which recorded pose the frame was rendered with;
//     RecordFrame copies the finished frame into the ring with that pose; SubmitFrame publishes it.
//   A frame with no matching pose (menus, movies, loading, cameras the hook does not see) floats as a screen (quad layer).

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vr/kz_vr.h"
#include "video_core/renderer_vulkan/vr/vr_multiview.h"

#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Vulkan::Vr {
namespace {

#define VK_FN VULKAN_HPP_DEFAULT_DISPATCHER

void Log(const char* format, ...) {
    char text[640];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    std::printf("VR: %s\n", text);
    std::fflush(stdout);
}

// Basic log (default): start-up, configuration, warnings, recentres, the watchdog. KZSF_VR_LOG=1: also periodic telemetry.
bool Verbose() {
    static const bool on = [] {
        const char* e = std::getenv("KZSF_VR_LOG");
        return e && e[0] == '1';
    }();
    return on;
}

float EnvFloat(const char* name, float fallback, float lo, float hi) {
    const char* e = std::getenv(name);
    return e && e[0] ? std::clamp(float(std::atof(e)), lo, hi) : fallback;
}

#define XR_FUNCTIONS                                                                                                   \
    XR_FN(CreateInstance)                                                                                              \
    XR_FN(DestroyInstance)                                                                                             \
    XR_FN(GetSystem)                                                                                                   \
    XR_FN(GetVulkanInstanceExtensionsKHR)                                                                              \
    XR_FN(GetVulkanDeviceExtensionsKHR)                                                                                \
    XR_FN(GetVulkanGraphicsDeviceKHR)                                                                                  \
    XR_FN(GetVulkanGraphicsRequirementsKHR)                                                                            \
    XR_FN(CreateSession)                                                                                               \
    XR_FN(BeginSession)                                                                                                \
    XR_FN(EndSession)                                                                                                  \
    XR_FN(PollEvent)                                                                                                   \
    XR_FN(CreateReferenceSpace)                                                                                        \
    XR_FN(EnumerateSwapchainFormats)                                                                                   \
    XR_FN(CreateSwapchain)                                                                                             \
    XR_FN(DestroySwapchain)                                                                                            \
    XR_FN(EnumerateSwapchainImages)                                                                                    \
    XR_FN(AcquireSwapchainImage)                                                                                       \
    XR_FN(WaitSwapchainImage)                                                                                          \
    XR_FN(ReleaseSwapchainImage)                                                                                       \
    XR_FN(WaitFrame)                                                                                                   \
    XR_FN(BeginFrame)                                                                                                  \
    XR_FN(EndFrame)                                                                                                    \
    XR_FN(LocateSpace)                                                                                                 \
    XR_FN(LocateViews)                                                                                                 \
    XR_FN(GetInstanceProperties)                                                                                       \
    XR_FN(EnumerateViewConfigurationViews)

struct Functions {
    PFN_xrGetInstanceProcAddr GetInstanceProcAddr{};
#define XR_FN(name) PFN_xr##name name{};
    XR_FUNCTIONS
#undef XR_FN
};

constexpr u32 kRing = 12;    // screen images the presenter fills in turn (a stereo frame takes two)
constexpr u32 kKept = 3;     // published frames kept: the headset shows the newest whose GPU work is done
constexpr u32 kRecords = 16; // camera poses the hook wrote, kept for matching frames

// A head pose in LOCAL space (OpenXR: x right, y up, -z forward).
struct Pose {
    float q[4]{0, 0, 0, 1}; // x y z w
    float p[3]{0, 0, 0};
};

// One camera the hook wrote: the game's final transform (world, +Z up) and the head pose and eye it was made for.
struct CamRecord {
    u64 seq = 0;
    float right[3]{}, fwd[3]{}, up[3]{}, pos[3]{};
    Pose head;
    int eye = 0;
};

// The presenter's ring of screen images at one frame size. Replaced (not destroyed in place) when the size changes: the
// headset thread frees an old set once nothing refers to it and the GPU work that used it is done.
struct ScreenSet {
    std::array<VkImage, kRing> image{};
    std::array<VkDeviceMemory, kRing> memory{};
    u32 width = 0, height = 0;
    bool srgb = false;
    VkSemaphore semaphore{}; // the timeline of the last frame written into the set, and its tick
    u64 last_tick = 0;
};

// An OpenXR swapchain with its images (the screen quad's, or one eye's).
struct Chain {
    XrSwapchain handle{XR_NULL_HANDLE};
    std::vector<XrSwapchainImageVulkanKHR> images;
    u32 width = 0, height = 0;
    bool has_content = false;
};

struct Published {
    std::shared_ptr<ScreenSet> set; // the ring the image is in (keeps it alive)
    bool has_pose = false;          // a 3D frame rendered from `pose` (head camera)
    Pose pose;
    int eye = 0;      // the eye it was rendered for (alternate-eye stereo)
    bool aer = false; // alternate-eye stereo: only that eye shows it
    float tan_x = 1.f, tan_y = 1.f; // half angles' tangents of the rendered frustum
    u32 index = 0;
    u32 index_r = 0;     // multiview: the right eye's ring image
    bool stereo = false; // multiview: both eyes of this frame are in the ring
    u32 width = 0, height = 0;
    VkSemaphore semaphore{};
    u64 tick = 0;
    u64 serial = 0;
};

struct State {
    std::once_flag init_once;
    Functions xr;
    XrInstance instance{XR_NULL_HANDLE};
    XrSystemId system{XR_NULL_SYSTEM_ID};
    std::string instance_extension_text, device_extension_text;
    std::vector<const char*> instance_extensions, device_extensions;
    bool device_extensions_queried = false;

    VkDevice device{};
    VkPhysicalDevice physical_device{};
    VkQueue queue{};
    XrSession session{XR_NULL_HANDLE};
    XrSpace local_space{XR_NULL_HANDLE};
    XrSpace view_space{XR_NULL_HANDLE};
    XrSessionState session_state{XR_SESSION_STATE_UNKNOWN};
    bool running = false;
    u32 queue_index = 0;    // the headset's queue in the graphics family
    bool own_queue = false; // true: separate from the game's (no submit mutex needed)
    VkFormat format = VK_FORMAT_UNDEFINED;

    // Options (read once at session creation).
    bool head_camera = true; // KZSF_VR_HEAD=0: no camera writes (everything floats as a screen)
    bool aer = false;        // KZSF_VR_STEREO=aer: alternate-eye stereo (each frame rendered for one eye)
    bool mv = false;         // KZSF_VR_STEREO=mv: native stereo (Vulkan multiview), both eyes every frame
    float hud = 0.45f;       // KZSF_VR_HUD: the HUD's height as a fraction of the picture's (1: the game's, 0: off)
    std::vector<u64> ui_vs{0x6a09714a}; // KZSF_VR_UI_VS (comma-separated hex): Killzone's UI vertex shader (HUD, menus, movies)
    std::atomic<float> frame_tan_x{1.f}, frame_tan_y{1.f}; // the last 3D frame's frustum (the HUD's aspect)
    std::atomic<bool> scene_now{false}; // the last recorded frame was a 3D frame (UI draws get the HUD transform)
    float hud_depth = 2.0f;             // KZSF_VR_HUD_DEPTH: metres (multiview stereo depth of the HUD; 0: infinity)
    std::atomic<bool> ui_phase{false};  // since this frame's first UI-shader draw (reset by the display pass)
    float ipd = 0.064f;      // metres (the runtime's, once located; KZSF_VR_IPD forces it)
    bool ipd_forced = false;
    float world_scale = 1.0f; // game units per metre (KZSF_VR_SCALE)
    float zoom = 1.0f;        // KZSF_VR_ZOOM: layer frustum scaled by this (above 1 magnifies)
    bool position = true;     // KZSF_VR_POSITION=0: rotation only (no head translation)
    bool fov_lock = true;     // KZSF_VR_FOV_LOCK=0: the game's own FOV setting
    float fov_target = 0.f;   // KZSF_VR_FOV: vertical degrees to render (0: the headset's)
    std::atomic<float*> fov_cell{nullptr};
    std::atomic<float*> aspect_cell{nullptr}; // the frustum's aspect factor (KZSF_VR_ASPECT unset: the headset's)
    std::atomic<float> vm_p00{0.f}, vm_p11{0.f}; // the first-person view model's projection scales (when hidden)
    std::atomic<float> vm_m22{0.f}, vm_m23{0.f}; // and its depth terms (clip z = m22 z + m23 w): its near plane
    // Constant-buffer sizes the view model's matrices were found in: always checked; any other buffer is checked on one
    // call in 16 only (checking every buffer of every draw cost 95 -> 37 FPS on the GPU command thread, RTX 5090 4K).
    std::array<std::atomic<u32>, 16> vm_sizes{};
    std::atomic<u32> vm_size_count{0}, vm_scan_calls{0};
    // Head aim (KZSF_VR_AIM, default on): the view = base direction (turned by the stick / mouse) + the head; the player's
    // own look is steered toward it through the game's look input, so the game fires where the head looks.
    bool aim = true;
    std::atomic<bool> aim_steering{false};
    std::atomic<float> cmd_x{0.f}, cmd_y{0.f};   // look input the loop wants (replaces the player's)
    std::atomic<float> user_x{0.f}, user_y{0.f}; // the player's own stick + mouse, as the game's routine gave it
    std::atomic<std::chrono::steady_clock::rep> user_at{0}, apply_at{0};
    std::atomic<float> speed_heading{0.f}, speed_pitch{0.f}; // the player's look limits (game units)
    std::atomic<u64> look_calls{0};
    struct Aim {
        bool init = false;
        float base_yaw = 0.f;       // world heading of the base direction (radians, atan2(fy, fx), +Z up)
        float a = 0.f, b = 0.f;     // look input to body turn: heading rad/s per unit of x, pitch rad/s per unit of y
        float prev_yaw = 0.f, prev_pitch = 0.f, prev_cmd_x = 0.f, prev_cmd_y = 0.f;
        int flips_x = 0, flips_y = 0;
        float big = 0.f;            // seconds the heading error has stayed large (the game steering its camera)
        std::chrono::steady_clock::time_point last{};
        // telemetry
        int n = 0;
        double sum_ey = 0, sum_ep = 0;
        std::chrono::steady_clock::time_point report{};
    } am;
    bool aspect_auto = true;
    float fov_scale = 1.f;    // KZSF_VR_FOV_SCALE: the rendered and shown field of view, times the headset's
    bool scene_seen = false;  // a 3D frame was shown since the start (the first one recentres in ApplyHead)

    Chain quad;                      // menus, movies, loading: the floating screen
    std::array<Chain, 2> eye_chain;  // 3D frames: one swapchain per eye
    struct EyeLayer {
        bool valid = false;
        Pose pose;
        float tan_x = 1.f, tan_y = 1.f;
    };
    std::array<EyeLayer, 2> eye_layer;
    std::atomic<float> hs_tan_x{0.f}, hs_tan_y{0.f}; // the headset's per-eye half field of view (widest side)

    // Screen ring (presenter writes, headset thread reads)
    std::shared_ptr<ScreenSet> screens;
    std::mutex graveyard_mutex;
    std::vector<std::shared_ptr<ScreenSet>> graveyard;
    u32 screen_next = 0;
    Published pending;

    VkCommandPool pool{};
    std::array<VkCommandBuffer, 3> cmds{};
    std::array<VkFence, 3> fences{};
    u32 next_cmd = 0;

    std::mutex publish_mutex;
    Published published;                       // the newest
    std::array<Published, kKept> recent{};     // the last kKept published, recent[serial % kKept]
    u64 shown_serial = 0;

    // Head tracking (headset thread writes, game thread reads)
    std::mutex head_mutex;
    bool head_valid = false;
    Pose head;                    // latest, absolute in LOCAL
    Pose ref;                     // recentre reference: yaw-only orientation + position
    bool ref_set = false;
    bool recenter_pending = true; // first 3D frame
    std::atomic<std::chrono::steady_clock::rep> recenter_at{0};

    // Camera records (game thread writes, GPU command thread matches)
    std::mutex cam_mutex;
    std::array<CamRecord, kRecords> recs{};
    u64 rec_seq = 0;
    u64 last_matched = 0;
    std::atomic<u64> cam_writes{0}, frames_matched{0}, frames_unmatched{0}, frames_no_camera{0};

    // The frame being recorded (GPU command thread)
    bool render_valid = false;
    Pose render_pose;
    int render_eye = 0;
    float render_tan_x = 1.f, render_tan_y = 1.f;
    bool was_scene = false;
    std::chrono::steady_clock::time_point ui_since = std::chrono::steady_clock::now();

    Published layer;         // what the headset shows now
    bool scene_mode = false; // headset thread: showing 3D eyes (else the quad)

    std::thread thread;
    std::atomic<const char*> phase{"init"};
    std::atomic<std::chrono::steady_clock::rep> phase_since{0};
    struct DeadChain {
        XrSwapchain handle;
        u64 frame; // destroy once total_ended passes this
    };
    std::vector<DeadChain> dead_chains;
    u64 total_ended = 0;
    std::atomic<bool> quit{false};
    u64 frames_shown = 0, frames_ended = 0;
    std::chrono::steady_clock::time_point report_since = std::chrono::steady_clock::now();
};
State g;

bool Check(XrResult result, const char* what) {
    if (XR_FAILED(result)) {
        Log("%s failed (%d)", what, int(result));
        return false;
    }
    return true;
}

void SetPhase(const char* what) {
    g.phase.store(what);
    g.phase_since.store(std::chrono::steady_clock::now().time_since_epoch().count());
}

bool Finite(const float* v, int n) {
    for (int i = 0; i < n; ++i) {
        if (!std::isfinite(v[i])) {
            return false;
        }
    }
    return true;
}

// Queue access (when the runtime shares the game's queue) is serialized with the renderer's submissions.
struct QueueLock {
    std::unique_lock<std::mutex> lock;
    QueueLock() {
        if (!g.own_queue) {
            lock = std::unique_lock<std::mutex>{Scheduler::submit_mutex};
        }
    }
};

bool LoadLoader() {
#ifdef _WIN32
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
    HMODULE module = nullptr;
    for (const wchar_t* name : {L"openxr_loader.dll", L"libopenxr_loader.dll"}) {
        module = LoadLibraryW((dir + name).c_str());
        if (!module) {
            module = LoadLibraryW(name);
        }
        if (module) {
            break;
        }
    }
    if (!module) {
        return false;
    }
    g.xr.GetInstanceProcAddr =
        reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(module, "xrGetInstanceProcAddr"));
#else
    void* module = dlopen("libopenxr_loader.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!module) {
        return false;
    }
    g.xr.GetInstanceProcAddr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(module, "xrGetInstanceProcAddr"));
#endif
    return g.xr.GetInstanceProcAddr != nullptr;
}

void LoadFunctions(XrInstance instance) {
#define XR_FN(name)                                                                                                    \
    g.xr.GetInstanceProcAddr(instance, "xr" #name, reinterpret_cast<PFN_xrVoidFunction*>(&g.xr.name));
    XR_FUNCTIONS
#undef XR_FN
}

std::vector<const char*> Split(std::string& text) {
    std::vector<const char*> names;
    for (char& c : text) {
        if (c == ' ') {
            c = '\0';
        }
    }
    for (size_t i = 0; i < text.size();) {
        const size_t len = std::strlen(text.c_str() + i);
        if (len) {
            names.push_back(text.c_str() + i);
        }
        i += len + 1;
    }
    return names;
}

void Init() {
    if (const char* v = std::getenv("KZSF_VR"); !v || v[0] != '1') {
        return; // flat play never touches the OpenXR runtime
    }
    if (!LoadLoader()) {
        Log("no openxr_loader.dll next to the executable or on PATH: VR off");
        return;
    }
    // Before an instance exists only xrCreateInstance may be looked up.
    g.xr.GetInstanceProcAddr(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction*>(&g.xr.CreateInstance));
    const char* extensions[] = {XR_KHR_VULKAN_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strcpy(info.applicationInfo.applicationName, "Killzone Shadow Fall VR");
    std::strcpy(info.applicationInfo.engineName, "kzsf_pc");
    info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    info.enabledExtensionCount = 1;
    info.enabledExtensionNames = extensions;
    if (!g.xr.CreateInstance || !Check(g.xr.CreateInstance(&info, &g.instance), "xrCreateInstance")) {
        g.instance = XR_NULL_HANDLE;
        return;
    }
    LoadFunctions(g.instance);
    XrSystemGetInfo system_info{XR_TYPE_SYSTEM_GET_INFO};
    system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!Check(g.xr.GetSystem(g.instance, &system_info, &g.system), "xrGetSystem (no headset or simulator?)")) {
        g.xr.DestroyInstance(g.instance);
        g.instance = XR_NULL_HANDLE;
        return;
    }
    u32 size = 0;
    g.xr.GetVulkanInstanceExtensionsKHR(g.instance, g.system, 0, &size, nullptr);
    g.instance_extension_text.resize(size);
    g.xr.GetVulkanInstanceExtensionsKHR(g.instance, g.system, size, &size, g.instance_extension_text.data());
    g.instance_extension_text.resize(size ? size - 1 : 0);
    g.instance_extensions = Split(g.instance_extension_text);
    Log("OpenXR instance ready; Vulkan instance extensions: %s", g.instance_extension_text.c_str());
}

// ---- small quaternion / matrix helpers (row-major 3x3 as float[9]) ----
void QuatToMat(const float q[4], float m[9]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - w * z);     m[2] = 2 * (x * z + w * y);
    m[3] = 2 * (x * y + w * z);     m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - w * x);
    m[6] = 2 * (x * z - w * y);     m[7] = 2 * (y * z + w * x);     m[8] = 1 - 2 * (x * x + y * y);
}

void Mul3(const float a[9], const float b[9], float out[9]) {
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            out[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] + a[i * 3 + 2] * b[6 + j];
        }
    }
}

void Transpose3(const float a[9], float out[9]) {
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            out[j * 3 + i] = a[i * 3 + j];
        }
    }
}

float Dot3(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// Yaw-only reference of a head pose: rotation about +Y so that -Z (forward) matches the head's heading.
void MakeReference(const Pose& head, Pose& ref) {
    float m[9];
    QuatToMat(head.q, m);
    const float fx = -m[2], fz = -m[8]; // forward = R * (0,0,-1)
    const float yaw = std::atan2(-fx, -fz);
    ref.q[0] = 0;
    ref.q[1] = std::sin(yaw * 0.5f);
    ref.q[2] = 0;
    ref.q[3] = std::cos(yaw * 0.5f);
    std::memcpy(ref.p, head.p, sizeof(ref.p));
}

// Headset thread, each frame: where the head is (VIEW space in LOCAL space) at the display time.
void UpdateHead(XrTime time) {
    if (g.view_space == XR_NULL_HANDLE) {
        return;
    }
    if (const char* fake = std::getenv("KZSF_VR_FAKE_HEAD")) {
        // Development: the head pose from a text file "yaw_deg pitch_deg [x y z]" (yaw positive = turning left).
        float yaw = 0, pitch = 0, x = 0, y = 0, z = 0;
        if (FILE* f = std::fopen(fake, "r")) {
            if (std::fscanf(f, "%f %f %f %f %f", &yaw, &pitch, &x, &y, &z) < 2) {
                yaw = pitch = 0;
            }
            std::fclose(f);
        }
        const float hy = yaw * 0.0087266463f, hp = pitch * 0.0087266463f; // half angles in radians
        const float qy[4] = {0, std::sin(hy), 0, std::cos(hy)}, qx[4] = {std::sin(hp), 0, 0, std::cos(hp)};
        std::scoped_lock lock{g.head_mutex};
        g.head.q[0] = qy[3] * qx[0] + qy[0] * qx[3] + qy[1] * qx[2] - qy[2] * qx[1];
        g.head.q[1] = qy[3] * qx[1] - qy[0] * qx[2] + qy[1] * qx[3] + qy[2] * qx[0];
        g.head.q[2] = qy[3] * qx[2] + qy[0] * qx[1] - qy[1] * qx[0] + qy[2] * qx[3];
        g.head.q[3] = qy[3] * qx[3] - qy[0] * qx[0] - qy[1] * qx[1] - qy[2] * qx[2];
        g.head.p[0] = x; g.head.p[1] = y; g.head.p[2] = z;
        g.head_valid = true;
        return;
    }
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(g.xr.LocateSpace(g.view_space, g.local_space, time, &location))) {
        return;
    }
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if ((location.locationFlags & need) != need) {
        return;
    }
    {
        // The runtime's eye distance and field of view, every few seconds.
        static auto last = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (now - last >= std::chrono::seconds(3)) {
            last = now;
            XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
            info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            info.displayTime = time;
            info.space = g.view_space;
            XrViewState state{XR_TYPE_VIEW_STATE};
            XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
            u32 count = 0;
            if (XR_SUCCEEDED(g.xr.LocateViews(g.session, &info, &state, 2, &count, views)) && count == 2) {
                float tx = 0.f, ty = 0.f;
                for (const auto& v : views) {
                    tx = std::max({tx, std::tan(std::abs(v.fov.angleLeft)), std::tan(std::abs(v.fov.angleRight))});
                    ty = std::max({ty, std::tan(std::abs(v.fov.angleUp)), std::tan(std::abs(v.fov.angleDown))});
                }
                if (tx > 0.1f && ty > 0.1f && (g.hs_tan_x.load() != tx || g.hs_tan_y.load() != ty)) {
                    g.hs_tan_x.store(tx);
                    g.hs_tan_y.store(ty);
                    for (int e = 0; e < 2; ++e) {
                        const auto& f = views[e].fov;
                        Log("%s eye field of view: left %.1f right %.1f up %.1f down %.1f degrees", e ? "right" : "left",
                            f.angleLeft * 57.29578f, f.angleRight * 57.29578f, f.angleUp * 57.29578f,
                            f.angleDown * 57.29578f);
                    }
                    if (float* cell = g.aspect_cell.load(); cell && g.aspect_auto) {
                        // The rendered frustum's shape = the headset's (widest side per axis): no strip left uncovered.
                        *cell = (tx / ty) / (16.f / 9.f);
                        Log("frustum aspect %.3f (the headset's)", tx / ty);
                    }
                    Log("headset field of view: half tangents x %.3f y %.3f (%.0f x %.0f degrees)", tx, ty,
                        2.f * std::atan(tx) * 57.29578f, 2.f * std::atan(ty) * 57.29578f);
                }
                const float dx = views[1].pose.position.x - views[0].pose.position.x;
                const float dy = views[1].pose.position.y - views[0].pose.position.y;
                const float dz = views[1].pose.position.z - views[0].pose.position.z;
                const float ipd = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (ipd > 0.03f && ipd < 0.12f && !g.ipd_forced && std::abs(ipd - g.ipd) > 0.0005f) {
                    g.ipd = ipd;
                    Log("eye distance %.4f m (the runtime's)", ipd);
                }
            }
        }
    }
    const auto& o = location.pose.orientation;
    const auto& p = location.pose.position;
    // A runtime can return a zero / NaN / unnormalised orientation around tracking loss: keep the last good pose.
    float q[4] = {o.x, o.y, o.z, o.w};
    const float pos[3] = {p.x, p.y, p.z};
    const float norm = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (!Finite(q, 4) || !Finite(pos, 3) || !std::isfinite(norm) || norm < 0.5f || norm > 2.f) {
        return;
    }
    for (float& c : q) {
        c /= norm;
    }
    std::scoped_lock lock{g.head_mutex};
    std::memcpy(g.head.q, q, sizeof(q));
    std::memcpy(g.head.p, pos, sizeof(pos));
    g.head_valid = true;
}

void Barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src,
             VkAccessFlags dst) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = src;
    barrier.dstAccessMask = dst;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_FN.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                               nullptr, 0, nullptr, 1, &barrier);
}

VkFormat UnormTwin(VkFormat format) {
    return format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
}

bool PickFormat() {
    u32 count = 0;
    g.xr.EnumerateSwapchainFormats(g.session, 0, &count, nullptr);
    std::vector<int64_t> formats(count);
    g.xr.EnumerateSwapchainFormats(g.session, count, &count, formats.data());
    g.format = VK_FORMAT_UNDEFINED;
    for (const VkFormat wanted : {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB}) {
        for (const int64_t f : formats) {
            if (g.format == VK_FORMAT_UNDEFINED && VkFormat(f) == wanted) {
                g.format = wanted;
            }
        }
    }
    if (g.format == VK_FORMAT_UNDEFINED) {
        Log("the runtime offers no 8-bit sRGB swapchain format");
        return false;
    }
    return true;
}

void DestroyChain(Chain& chain) {
    if (chain.handle != XR_NULL_HANDLE) {
        // The previous xrEndFrame may still reference it (compositors read layers asynchronously): destroyed a few frames on.
        g.dead_chains.push_back({chain.handle, g.total_ended + 6});
        chain.handle = XR_NULL_HANDLE;
        chain.images.clear();
        chain.has_content = false;
        chain.width = chain.height = 0;
    }
}

void SweepDeadChains() {
    for (auto it = g.dead_chains.begin(); it != g.dead_chains.end();) {
        if (g.total_ended >= it->frame) {
            g.xr.DestroySwapchain(it->handle);
            it = g.dead_chains.erase(it);
        } else {
            ++it;
        }
    }
}

bool CreateChain(Chain& chain, u32 width, u32 height, const char* what) {
    DestroyChain(chain);
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.format = g.format;
    info.sampleCount = 1;
    info.width = width;
    info.height = height;
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;
    {
        QueueLock lock;
        if (!Check(g.xr.CreateSwapchain(g.session, &info, &chain.handle), "xrCreateSwapchain")) {
            chain.handle = XR_NULL_HANDLE;
            return false;
        }
    }
    u32 count = 0;
    g.xr.EnumerateSwapchainImages(chain.handle, 0, &count, nullptr);
    chain.images.assign(count, XrSwapchainImageVulkanKHR{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    g.xr.EnumerateSwapchainImages(chain.handle, count, &count,
                                  reinterpret_cast<XrSwapchainImageBaseHeader*>(chain.images.data()));
    chain.width = width;
    chain.height = height;
    Log("%s swapchain %ux%u, VkFormat %d, %u images", what, width, height, int(g.format), count);
    return true;
}

// Presenter thread: the screen ring at the frame's size (the UNORM twin of the swapchain format: the frame's bytes are
// display-encoded already and are copied as they are into the sRGB swapchain).
bool MakeScreens(u32 width, u32 height, bool srgb) {
    if (g.screens && g.screens->width == width && g.screens->height == height && g.screens->srgb == srgb) {
        return true;
    }
    if (g.screens) {
        std::scoped_lock lock{g.graveyard_mutex};
        g.graveyard.push_back(g.screens);
    }
    auto set = std::make_shared<ScreenSet>();
    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = srgb ? g.format : UnormTwin(g.format);
    image_info.extent = {width, height, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkPhysicalDeviceMemoryProperties memory{};
    VK_FN.vkGetPhysicalDeviceMemoryProperties(g.physical_device, &memory);
    for (u32 i = 0; i < kRing; ++i) {
        if (VK_FN.vkCreateImage(g.device, &image_info, nullptr, &set->image[i]) != VK_SUCCESS) {
            set->image[i] = {};
            g.screens.reset();
            return false;
        }
        VkMemoryRequirements requirements{};
        VK_FN.vkGetImageMemoryRequirements(g.device, set->image[i], &requirements);
        u32 type = 0;
        for (; type < memory.memoryTypeCount; ++type) {
            if ((requirements.memoryTypeBits & (1u << type)) &&
                (memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                break;
            }
        }
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = requirements.size;
        alloc.memoryTypeIndex = type;
        if (VK_FN.vkAllocateMemory(g.device, &alloc, nullptr, &set->memory[i]) != VK_SUCCESS) {
            g.screens.reset();
            return false;
        }
        VK_FN.vkBindImageMemory(g.device, set->image[i], set->memory[i], 0);
    }
    set->width = width;
    set->height = height;
    set->srgb = srgb;
    g.screens = set;
    g.screen_next = 0;
    Log("screen ring %ux%u (%s)", width, height, srgb ? "sRGB" : "UNORM");
    return true;
}

// Headset thread: frees replaced rings nothing refers to any more, once the GPU is provably done with them (never on a
// timeout, never with vkQueueWaitIdle: both hung or corrupted loading transitions in GR2).
void SweepGraveyard() {
    std::vector<std::shared_ptr<ScreenSet>> dead;
    {
        std::scoped_lock lock{g.graveyard_mutex};
        for (auto it = g.graveyard.begin(); it != g.graveyard.end();) {
            if (it->use_count() == 1) {
                dead.push_back(std::move(*it));
                it = g.graveyard.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& set : dead) {
        bool idle = true;
        if (set->semaphore && set->last_tick) {
            VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            info.semaphoreCount = 1;
            info.pSemaphores = &set->semaphore;
            info.pValues = &set->last_tick;
            idle = VK_FN.vkWaitSemaphores(g.device, &info, 2'000'000) == VK_SUCCESS;
        }
        if (idle) {
            idle = VK_FN.vkWaitForFences(g.device, 3, g.fences.data(), VK_TRUE, 2'000'000) == VK_SUCCESS;
        }
        if (!idle) {
            std::scoped_lock lock{g.graveyard_mutex};
            g.graveyard.push_back(std::move(set));
            continue;
        }
        for (u32 i = 0; i < kRing; ++i) {
            VK_FN.vkDestroyImage(g.device, set->image[i], nullptr);
            VK_FN.vkFreeMemory(g.device, set->memory[i], nullptr);
        }
    }
}

VkCommandBuffer NextCommand() {
    const u32 i = g.next_cmd;
    g.next_cmd = (i + 1) % 3;
    VK_FN.vkWaitForFences(g.device, 1, &g.fences[i], VK_TRUE, UINT64_MAX);
    VK_FN.vkResetFences(g.device, 1, &g.fences[i]);
    VK_FN.vkResetCommandBuffer(g.cmds[i], 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_FN.vkBeginCommandBuffer(g.cmds[i], &begin);
    return g.cmds[i];
}

// Submits `cmd` on the headset's queue once the frame's GPU work is done (the timeline semaphore's tick).
void SubmitCommand(VkCommandBuffer cmd, const Published& p) {
    VK_FN.vkEndCommandBuffer(cmd);
    const u32 i = (g.next_cmd + 2) % 3; // the one NextCommand just handed out
    VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    timeline.waitSemaphoreValueCount = 1;
    timeline.pWaitSemaphoreValues = &p.tick;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.pNext = &timeline;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &p.semaphore;
    submit.pWaitDstStageMask = &stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    QueueLock lock;
    VK_FN.vkQueueSubmit(g.queue, 1, &submit, g.fences[i]);
}

bool ShowEye(const Published& p, int eye_index, u32 ring_index);

// Headset thread: a published frame from the ring into a swapchain (the quad's, or its eye's; multiview: both eyes).
bool Show(const Published& p) {
    if (g.format == VK_FORMAT_UNDEFINED || !p.semaphore || !p.set) {
        return false;
    }
    if (p.stereo && p.has_pose) {
        const bool left = ShowEye(p, 0, p.index);
        const bool right = ShowEye(p, 1, p.index_r);
        return left && right;
    }
    return ShowEye(p, 0, p.index);
}

bool ShowEye(const Published& p, int eye_index, u32 ring_index) {
    const bool scene = p.has_pose;
    const int eye = scene && p.stereo ? eye_index : (scene && p.aer) ? p.eye : 0;
    Chain& chain = scene ? g.eye_chain[eye] : g.quad;
    if ((chain.width != p.width || chain.height != p.height || chain.handle == XR_NULL_HANDLE) &&
        !CreateChain(chain, p.width, p.height, scene ? (eye ? "right eye" : "left eye") : "screen")) {
        return false;
    }
    // The copy slot must be free; if the game never reaches the tick it waits for (a loading transition), skip the frame
    // instead of hanging the headset thread (the runtime would treat the app as dead).
    SetPhase("copy slot fence");
    if (VK_FN.vkWaitForFences(g.device, 1, &g.fences[g.next_cmd], VK_TRUE, 50'000'000) != VK_SUCCESS) {
        static auto last_log = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (now - last_log > std::chrono::seconds(2)) {
            last_log = now;
            Log("warning: copy slot %u not free after 50 ms: frame skipped", g.next_cmd);
        }
        return false;
    }
    u32 index = 0;
    SetPhase("xrAcquireSwapchainImage");
    {
        QueueLock lock;
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (!Check(g.xr.AcquireSwapchainImage(chain.handle, &acquire, &index), "xrAcquireSwapchainImage")) {
            DestroyChain(chain);
            return false;
        }
    }
    SetPhase("xrWaitSwapchainImage");
    XrSwapchainImageWaitInfo image_wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    image_wait.timeout = 100'000'000;
    XrResult waited = XR_TIMEOUT_EXPIRED;
    for (int tries = 0; tries < 20 && waited == XR_TIMEOUT_EXPIRED && !g.quit; ++tries) {
        waited = g.xr.WaitSwapchainImage(chain.handle, &image_wait);
    }
    if (waited != XR_SUCCESS) {
        Log("warning: xrWaitSwapchainImage gave %d: swapchain dropped and recreated", int(waited));
        DestroyChain(chain);
        return false;
    }
    SetPhase("copy record/submit");
    const VkCommandBuffer cmd = NextCommand();
    const VkImage target = chain.images[index].image;
    Barrier(cmd, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {p.width, p.height, 1};
    VK_FN.vkCmdCopyImage(cmd, p.set->image[ring_index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    Barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
    SubmitCommand(cmd, p);
    {
        QueueLock lock;
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        g.xr.ReleaseSwapchainImage(chain.handle, &release);
    }
    chain.has_content = true;
    if (scene) {
        auto& layer = g.eye_layer[eye];
        layer.valid = true;
        layer.pose = p.pose;
        layer.tan_x = p.tan_x;
        layer.tan_y = p.tan_y;
        if (!p.aer && !p.stereo) { // mono: the same image for both eyes
            g.eye_layer[1 - eye] = layer;
        }
    }
    ++g.frames_shown;
    return true;
}

void EndFrame(const XrFrameState& state, bool scene_mode) {
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = state.predictedDisplayTime;
    end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    const XrCompositionLayerBaseHeader* layers[1] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&quad)};
    const auto usable = [](int e) {
        return g.eye_layer[e].valid && g.eye_chain[e].handle != XR_NULL_HANDLE && g.eye_chain[e].has_content;
    };
    if (state.shouldRender && scene_mode && (usable(0) || usable(1))) {
        // Each eye shows its newest render from the head pose it was rendered with, half the eye distance to its side (an eye
        // not rendered yet shows the other's). In alternate-eye stereo the render itself was made from that eye's position.
        for (int eye = 0; eye < 2; ++eye) {
            const int src = usable(eye) ? eye : 1 - eye;
            const auto& layer = g.eye_layer[src];
            auto& view = views[eye];
            float m[9];
            QuatToMat(layer.pose.q, m);
            const float side = (eye ? 0.5f : -0.5f) * g.ipd;
            view.pose.orientation = {layer.pose.q[0], layer.pose.q[1], layer.pose.q[2], layer.pose.q[3]};
            view.pose.position = {layer.pose.p[0] + m[0] * side, layer.pose.p[1] + m[3] * side,
                                  layer.pose.p[2] + m[6] * side};
            const float tx = layer.tan_x * g.zoom, ty = layer.tan_y * g.zoom;
            view.fov = {-std::atan(tx), std::atan(tx), std::atan(ty), -std::atan(ty)};
            view.subImage.swapchain = g.eye_chain[src].handle;
            view.subImage.imageRect = {{0, 0}, {s32(g.eye_chain[src].width), s32(g.eye_chain[src].height)}};
        }
        projection.space = g.local_space;
        projection.viewCount = 2;
        projection.views = views;
        layers[0] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&projection);
        end.layerCount = 1;
        end.layers = layers;
    } else if (state.shouldRender && !scene_mode && g.quad.has_content && g.quad.handle != XR_NULL_HANDLE) {
        // The screen: 3 m wide, 2.5 m ahead of where the head was when the session started.
        quad.space = g.local_space;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage.swapchain = g.quad.handle;
        quad.subImage.imageRect = {{0, 0}, {s32(g.quad.width), s32(g.quad.height)}};
        quad.pose.orientation.w = 1.f;
        quad.pose.position = {0.f, 0.f, -2.5f};
        quad.size = {3.f, 3.f * float(g.quad.height) / float(g.quad.width)};
        end.layerCount = 1;
        end.layers = layers;
    }
    SetPhase("xrEndFrame");
    QueueLock lock;
    g.xr.EndFrame(g.session, &end);
    ++g.frames_ended;
    ++g.total_ended;
}

void PollEvents() {
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    while (g.xr.PollEvent(g.instance, &event) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            const auto& changed = reinterpret_cast<const XrEventDataReferenceSpaceChangePending&>(event);
            if (changed.referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL) {
                g.recenter_at.store(
                    (std::chrono::steady_clock::now() + std::chrono::milliseconds(300)).time_since_epoch().count());
                Log("recentre: the headset's own recentre (its reference space changed)");
            }
        } else if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto& changed = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
            g.session_state = changed.state;
            Log("session state %d", int(changed.state));
            if (changed.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                g.running = Check(g.xr.BeginSession(g.session, &begin), "xrBeginSession");
            } else if (changed.state == XR_SESSION_STATE_STOPPING) {
                g.xr.EndSession(g.session);
                g.running = false;
            } else if (changed.state == XR_SESSION_STATE_EXITING || changed.state == XR_SESSION_STATE_LOSS_PENDING) {
                Log("session ending (state %d): the game continues on the flat screen", int(changed.state));
                g.running = false;
            }
        }
        event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

// True when the game's GPU work for `p` has finished, waiting up to `wait_ns`: the headset queue never holds work that
// waits on a tick the game may not reach.
bool GameFrameFinished(const Published& p, u64 wait_ns) {
    if (!p.semaphore || p.tick == 0) {
        return true;
    }
    u64 value = 0;
    if (VK_FN.vkGetSemaphoreCounterValue(g.device, p.semaphore, &value) != VK_SUCCESS) {
        return false;
    }
    if (value >= p.tick) {
        return true;
    }
    if (wait_ns == 0) {
        return false;
    }
    VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    info.semaphoreCount = 1;
    info.pSemaphores = &p.semaphore;
    info.pValues = &p.tick;
    return VK_FN.vkWaitSemaphores(g.device, &info, wait_ns) == VK_SUCCESS;
}

void FrameLoop() {
    // Every xrWaitFrame must be followed by a successful xrBeginFrame before the next xrWaitFrame.
    XrFrameState state{XR_TYPE_FRAME_STATE};
    bool need_begin = false;
    int begin_failures = 0;
    while (!g.quit) {
        SetPhase("poll events / sweep");
        PollEvents();
        SweepGraveyard();
        SweepDeadChains();
        if (!g.running) {
            SetPhase("idle (session not running)");
            need_begin = false;
            begin_failures = 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (!need_begin) {
            state = {XR_TYPE_FRAME_STATE};
            XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
            SetPhase("xrWaitFrame");
            if (!Check(g.xr.WaitFrame(g.session, &wait, &state), "xrWaitFrame")) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            need_begin = true;
            SetPhase("locate head");
            UpdateHead(state.predictedDisplayTime); // the game's next camera update uses this head
            if (const auto at = g.recenter_at.load();
                at != 0 && std::chrono::steady_clock::now().time_since_epoch().count() >= at) {
                g.recenter_at.store(0);
                std::scoped_lock lock{g.head_mutex};
                g.recenter_pending = true;
            }
        }
        SetPhase("xrBeginFrame");
        bool retry_begin = false;
        {
            QueueLock lock;
            XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
            const XrResult begun = g.xr.BeginFrame(g.session, &begin);
            if (XR_FAILED(begun)) {
                if (begin_failures++ % 200 == 0) {
                    Log("xrBeginFrame failed (%d), retrying without a new xrWaitFrame (%d so far)", int(begun),
                        begin_failures);
                }
                retry_begin = true;
            } else {
                begin_failures = 0;
                need_begin = false;
            }
        }
        if (retry_begin) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        SetPhase("show newest frame");
        // The newest published frame whose GPU work is done. Taking only the newest starved the headset when the game
        // queues a frame ahead (it is always still on the GPU when looked at): 6 frames shown in 5 s instead of 150.
        Published newest;
        std::array<Published, kKept> recent;
        {
            std::scoped_lock lock{g.publish_mutex};
            recent = g.recent;
        }
        std::sort(recent.begin(), recent.end(), [](const Published& a, const Published& b) { return a.serial > b.serial; });
        for (u32 k = 0; k < kKept && !newest.serial; ++k) {
            if (recent[k].serial > g.shown_serial && GameFrameFinished(recent[k], k == 0 ? 2'000'000 : 0)) {
                newest = recent[k];
            }
        }
        if (state.shouldRender && newest.serial > g.shown_serial) {
            g.shown_serial = newest.serial;
            if (Show(newest)) {
                g.layer = newest;
                g.scene_mode = newest.has_pose; // the newest frame decides: 3D or the floating screen
                if (!g.scene_mode) {
                    g.eye_layer[0].valid = g.eye_layer[1].valid = false;
                }
            }
        }
        EndFrame(state, g.scene_mode);
        const auto now = std::chrono::steady_clock::now();
        if (now - g.report_since >= std::chrono::seconds(5)) {
            if (Verbose()) {
                Log("5 s: headset frames %llu, game frames shown %llu; camera writes %llu, frames matched %llu, unmatched "
                    "%llu, without a camera %llu",
                    (unsigned long long)g.frames_ended, (unsigned long long)g.frames_shown,
                    (unsigned long long)g.cam_writes.exchange(0), (unsigned long long)g.frames_matched.exchange(0),
                    (unsigned long long)g.frames_unmatched.exchange(0),
                    (unsigned long long)g.frames_no_camera.exchange(0));
            }
            g.frames_ended = g.frames_shown = 0;
            g.report_since = now;
        }
    }
}

// The game thread's camera update: turns the camera (rows right, forward, up, position; +Z up) by the head. False: left alone.
float Wrap(float a) {
    while (a > 3.14159265f) a -= 6.2831853f;
    while (a < -3.14159265f) a += 6.2831853f;
    return a;
}

bool ApplyHead(float* m, int flags) {
    const bool recenter = (flags & 1) != 0, free_camera = (flags & 2) != 0;
    if (!g.session || !g.head_camera || !g.running || !Finite(m, 16)) {
        g.aim_steering.store(false);
        return false;
    }
    bool recentred = false;
    Pose head, ref;
    {
        std::scoped_lock lock{g.head_mutex};
        if (!g.head_valid) {
            return false;
        }
        if (recenter) {
            g.recenter_pending = true;
        }
        if (g.recenter_pending || !g.ref_set) {
            MakeReference(g.head, g.ref);
            g.ref_set = true;
            g.recenter_pending = false;
            recentred = true;
            Log("recentre: the game's camera now looks where the head looks");
        }
        head = g.head;
        ref = g.ref;
    }
    // The head relative to the reference (OpenXR axes), then in the camera's own axes (a right, b forward, c up):
    // (a, b, c) = (x, -z, y).
    float rr[9], rh[9], rrt[9], hrel[9];
    QuatToMat(ref.q, rr);
    QuatToMat(head.q, rh);
    Transpose3(rr, rrt);
    Mul3(rrt, rh, hrel);
    const float d[3] = {head.p[0] - ref.p[0], head.p[1] - ref.p[1], head.p[2] - ref.p[2]};
    float t[3];
    for (int i = 0; i < 3; ++i) {
        t[i] = rrt[i * 3] * d[0] + rrt[i * 3 + 1] * d[1] + rrt[i * 3 + 2] * d[2];
    }
    static const float c[9] = {1, 0, 0, 0, 0, -1, 0, 1, 0};
    float ct[9], tmp[9], hc[9];
    Transpose3(c, ct);
    Mul3(c, hrel, tmp);
    Mul3(tmp, ct, hc);
    const float tc[3] = {t[0], -t[2], t[1]};
    // Head aim: the base is a level camera at the base heading (turned by the player's stick / mouse), not the game's
    // camera; the game's camera (the player's look) is steered toward base + head below.
    const auto now_tp = std::chrono::steady_clock::now();
    const auto now_rep = now_tp.time_since_epoch().count();
    const bool look_hooked = g.look_calls.load(std::memory_order_relaxed) > 0;
    const bool aim_mode = g.aim && !free_camera && look_hooked;
    float level[3][4]{};
    float body_yaw = 0.f, body_pitch = 0.f, dt = 0.f;
    if (aim_mode) {
        float f[3] = {m[4], m[5], m[6]};
        const float fl = std::sqrt(Dot3(f, f));
        for (float& v : f) {
            v /= fl > 1e-6f ? fl : 1.f;
        }
        body_yaw = std::atan2(f[1], f[0]);
        body_pitch = std::asin(std::clamp(f[2], -1.f, 1.f));
        dt = g.am.last.time_since_epoch().count() ? std::chrono::duration<float>(now_tp - g.am.last).count() : 0.f;
        dt = std::clamp(dt, 0.f, 0.1f);
        g.am.last = now_tp;
        if (!g.am.init || recentred) {
            g.am.base_yaw = body_yaw;
            g.am.init = true;
            g.am.prev_cmd_x = g.am.prev_cmd_y = 0.f;
            g.am.big = 0.f;
            if (g.am.a == 0.f) {
                // First guess from the player's look limits (a positive x turns right: the heading decreases; a positive
                // y looks up). Refined below from what the camera does.
                // Measured 2026-12-04 (RTX 5090, on foot): ~-2.4 rad/s per unit of x, ~+2.2 per unit of y; the look limits
                // (25.1 there) are not this gain, so they are only logged.
                const float sh = g.speed_heading.load(), sp = g.speed_pitch.load();
                g.am.a = -2.4f;
                g.am.b = 2.2f;
                Log("head aim on: look gains heading %.2f pitch %.2f rad/s per unit (limits %.3f %.3f)", g.am.a, g.am.b, sh,
                    sp);
            }
        } else if (dt > 0.f) {
            // The player's own turn (stick + mouse, fresh this frame) turns the base, as fast as the game would turn.
            const bool fresh = now_rep - g.user_at.load() < std::chrono::steady_clock::duration(std::chrono::milliseconds(100)).count();
            const float ux = fresh ? g.user_x.load() : 0.f;
            g.am.base_yaw = Wrap(g.am.base_yaw + g.am.a * ux * dt);
            // Gain estimate from frames where only the loop turned the player.
            const float dyaw = Wrap(body_yaw - g.am.prev_yaw), dpitch = body_pitch - g.am.prev_pitch;
            if (std::abs(ux) < 0.05f && std::abs(g.am.prev_cmd_x) > 0.15f) {
                const float meas = dyaw / dt / g.am.prev_cmd_x;
                // Measured 2026-12-04: a positive x lowers the heading, a positive y raises the pitch (the signs are
                // fixed; flipping them on noisy frames made the loop push the wrong way): only the magnitude adapts.
                if (meas * g.am.a > 0.f && std::abs(meas) > 0.25f * std::abs(g.am.a) && std::abs(meas) < 4.f * std::abs(g.am.a)) {
                    g.am.a = 0.9f * g.am.a + 0.1f * meas;
                }
            }
            if (std::abs(g.am.prev_cmd_y) > 0.15f) {
                const float meas = dpitch / dt / g.am.prev_cmd_y;
                if (meas * g.am.b > 0.f && std::abs(meas) > 0.25f * std::abs(g.am.b) && std::abs(meas) < 4.f * std::abs(g.am.b)) {
                    g.am.b = 0.9f * g.am.b + 0.1f * meas;
                }
            }
        }
        const float ch = std::cos(g.am.base_yaw), sh = std::sin(g.am.base_yaw);
        const float base[3][4] = {{sh, -ch, 0.f, 0.f}, {ch, sh, 0.f, 0.f}, {0.f, 0.f, 1.f, 0.f}};
        std::memcpy(level, base, sizeof(level));
    }
    // New axes: row i = sum_j hc[j][i] * old row j (the head's rotation applied in the camera's own frame).
    const float* rows[3] = {aim_mode ? level[0] : m, aim_mode ? level[1] : m + 4, aim_mode ? level[2] : m + 8};
    float out[3][3];
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k) {
            out[i][k] = hc[0 * 3 + i] * rows[0][k] + hc[1 * 3 + i] * rows[1][k] + hc[2 * 3 + i] * rows[2][k];
        }
    }
    if (aim_mode) {
        // Steer the player's look toward the view's forward: heading and pitch errors -> look input (half the error per
        // frame at the estimated gains; the game applies it over its next frame).
        const float yaw_t = std::atan2(out[1][1], out[1][0]);
        const float pitch_t = std::clamp(std::asin(std::clamp(out[1][2], -1.f, 1.f)), -1.3f, 1.3f);
        const float ey = Wrap(yaw_t - body_yaw), ep = pitch_t - body_pitch;
        float cx = 0.f, cy = 0.f;
        if (dt > 1e-4f) {
            cx = std::clamp(0.5f * ey / (g.am.a * dt), -3.f, 3.f);
            cy = std::clamp(0.5f * ep / (g.am.b * dt), -3.f, 3.f);
        }
        // The game steering its own camera (scripted moments, mounted guns): a large error that stays for a second
        // re-anchors the base where the player looks instead of fighting it.
        g.am.big = std::abs(ey) > 0.6f ? g.am.big + dt : 0.f;
        if (g.am.big > 1.f) {
            g.am.base_yaw = Wrap(g.am.base_yaw - ey);
            g.am.big = 0.f;
            cx = cy = 0.f;
            Log("head aim: the player did not follow (heading error %.0f deg for 1 s): base re-anchored", ey * 57.29578f);
        }
        if (!std::isfinite(cx) || !std::isfinite(cy)) {
            cx = cy = 0.f;
        }
        g.cmd_x.store(cx);
        g.cmd_y.store(cy);
        g.am.prev_cmd_x = cx;
        g.am.prev_cmd_y = cy;
        g.am.prev_yaw = body_yaw;
        g.am.prev_pitch = body_pitch;
        g.apply_at.store(now_rep);
        g.aim_steering.store(true);
        ++g.am.n;
        g.am.sum_ey += std::abs(ey);
        g.am.sum_ep += std::abs(ep);
        if (now_tp - g.am.report >= std::chrono::seconds(2)) {
            if (Verbose() && g.am.n) {
                Log("head aim: mean error heading %.2f pitch %.2f deg, gains %.2f %.2f, command %.2f %.2f, look calls %llu",
                    g.am.sum_ey / g.am.n * 57.29578, g.am.sum_ep / g.am.n * 57.29578, g.am.a, g.am.b, cx, cy,
                    (unsigned long long)g.look_calls.load());
            }
            g.am.report = now_tp;
            g.am.n = 0;
            g.am.sum_ey = g.am.sum_ep = 0;
        }
    } else {
        g.aim_steering.store(false);
    }
    float pos[3] = {m[12], m[13], m[14]};
    if (g.position) {
        for (int k = 0; k < 3; ++k) {
            pos[k] += g.world_scale * (tc[0] * rows[0][k] + tc[1] * rows[1][k] + tc[2] * rows[2][k]);
        }
    }
    CamRecord rec;
    rec.eye = 0;
    {
        std::scoped_lock lock{g.cam_mutex};
        rec.seq = ++g.rec_seq;
    }
    if (g.aer) {
        rec.eye = int(rec.seq & 1);
        const float side = (rec.eye ? 0.5f : -0.5f) * g.ipd * g.world_scale;
        for (int k = 0; k < 3; ++k) {
            pos[k] += side * out[0][k];
        }
    }
    for (int i = 0; i < 3; ++i) {
        std::memcpy(m + i * 4, out[i], sizeof(out[i]));
    }
    m[12] = pos[0];
    m[13] = pos[1];
    m[14] = pos[2];
    std::memcpy(rec.right, out[0], sizeof(rec.right));
    std::memcpy(rec.fwd, out[1], sizeof(rec.fwd));
    std::memcpy(rec.up, out[2], sizeof(rec.up));
    std::memcpy(rec.pos, pos, sizeof(rec.pos));
    rec.head = head;
    {
        std::scoped_lock lock{g.cam_mutex};
        g.recs[rec.seq % kRecords] = rec;
    }
    g.cam_writes.fetch_add(1, std::memory_order_relaxed);
    return true;
}

} // namespace

bool Active() {
    return g.instance != XR_NULL_HANDLE;
}

u32 QueueCount(VkPhysicalDevice physical_device, u32 queue_family, u32 used) {
    std::call_once(g.init_once, Init);
    if (!Active() || (std::getenv("KZSF_VR_SHARED_QUEUE") && std::getenv("KZSF_VR_SHARED_QUEUE")[0] == '1')) {
        return used;
    }
    u32 count = 0;
    VK_FN.vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    VK_FN.vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &count, families.data());
    if (queue_family < count && families[queue_family].queueCount > used) {
        g.queue_index = used;
        return used + 1;
    }
    return used;
}

const std::vector<const char*>& InstanceExtensions() {
    std::call_once(g.init_once, Init);
    return g.instance_extensions;
}

const std::vector<const char*>& DeviceExtensions(VkInstance instance, VkPhysicalDevice physical_device) {
    if (!Active() || g.device_extensions_queried) {
        return g.device_extensions;
    }
    g.device_extensions_queried = true;
    VkPhysicalDevice wanted{};
    if (Check(g.xr.GetVulkanGraphicsDeviceKHR(g.instance, g.system, instance, &wanted), "xrGetVulkanGraphicsDeviceKHR") &&
        wanted != physical_device) {
        Log("warning: the headset's GPU is not the one the renderer chose");
    }
    u32 size = 0;
    g.xr.GetVulkanDeviceExtensionsKHR(g.instance, g.system, 0, &size, nullptr);
    g.device_extension_text.resize(size);
    g.xr.GetVulkanDeviceExtensionsKHR(g.instance, g.system, size, &size, g.device_extension_text.data());
    g.device_extension_text.resize(size ? size - 1 : 0);
    g.device_extensions = Split(g.device_extension_text);
    Log("Vulkan device extensions: %s", g.device_extension_text.c_str());
    return g.device_extensions;
}

void OnDeviceCreated(VkInstance instance, VkPhysicalDevice physical_device, VkDevice device, u32 queue_family) {
    if (!Active()) {
        return;
    }
    XrGraphicsRequirementsVulkanKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    g.xr.GetVulkanGraphicsRequirementsKHR(g.instance, g.system, &requirements);
    XrGraphicsBindingVulkanKHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    binding.instance = instance;
    binding.physicalDevice = physical_device;
    binding.device = device;
    binding.queueFamilyIndex = queue_family;
    g.own_queue = g.queue_index != 0;
    binding.queueIndex = g.queue_index;
    XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO};
    info.next = &binding;
    info.systemId = g.system;
    g.device = device;
    g.physical_device = physical_device;
    VK_FN.vkGetDeviceQueue(device, queue_family, g.queue_index, &g.queue);
    if (!Check(g.xr.CreateSession(g.instance, &info, &g.session), "xrCreateSession")) {
        g.session = XR_NULL_HANDLE;
        return;
    }
    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = queue_family;
    VK_FN.vkCreateCommandPool(device, &pool_info, nullptr, &g.pool);
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = g.pool;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 3;
    VK_FN.vkAllocateCommandBuffers(device, &alloc, g.cmds.data());
    VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (VkFence& fence : g.fences) {
        VK_FN.vkCreateFence(device, &fence_info, nullptr, &fence);
    }
    XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    space.poseInReferenceSpace.orientation.w = 1.f;
    Check(g.xr.CreateReferenceSpace(g.session, &space, &g.local_space), "xrCreateReferenceSpace");
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    Check(g.xr.CreateReferenceSpace(g.session, &space, &g.view_space), "xrCreateReferenceSpace (view)");
    PickFormat();
    {
        XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
        if (g.xr.GetInstanceProperties && XR_SUCCEEDED(g.xr.GetInstanceProperties(g.instance, &props))) {
            Log("runtime %s %u.%u.%u", props.runtimeName, unsigned(XR_VERSION_MAJOR(props.runtimeVersion)),
                unsigned(XR_VERSION_MINOR(props.runtimeVersion)), unsigned(XR_VERSION_PATCH(props.runtimeVersion)));
        }
        u32 count = 0;
        XrViewConfigurationView views[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
        if (g.xr.EnumerateViewConfigurationViews &&
            XR_SUCCEEDED(g.xr.EnumerateViewConfigurationViews(g.instance, g.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                                2, &count, views)) && count == 2) {
            Log("recommended eye image %ux%u (max %ux%u)", views[0].recommendedImageRectWidth,
                views[0].recommendedImageRectHeight, views[0].maxImageRectWidth, views[0].maxImageRectHeight);
        }
    }
    if (const char* e = std::getenv("KZSF_VR_HEAD")) {
        g.head_camera = e[0] != '0';
    }
    if (const char* e = std::getenv("KZSF_VR_STEREO")) {
        g.aer = !std::strcmp(e, "aer");
    }
    g.mv = Multiview::Enabled();
    g.hud = EnvFloat("KZSF_VR_HUD", 0.45f, 0.f, 1.f);
    g.hud_depth = EnvFloat("KZSF_VR_HUD_DEPTH", 2.0f, 0.f, 100.f);
    if (const char* e = std::getenv("KZSF_VR_UI_VS"); e && *e) {
        g.ui_vs.clear();
        for (const char* s = e; *s;) {
            char* end = nullptr;
            const u64 v = std::strtoull(s, &end, 16);
            if (end == s) {
                break;
            }
            g.ui_vs.push_back(v);
            s = *end == ',' ? end + 1 : end;
        }
    }
    if (const char* e = std::getenv("KZSF_VR_POSITION")) {
        g.position = e[0] != '0';
    }
    if (std::getenv("KZSF_VR_IPD")) {
        g.ipd = EnvFloat("KZSF_VR_IPD", 0.064f, 0.f, 0.2f);
        g.ipd_forced = true;
    }
    if (const char* e = std::getenv("KZSF_VR_FOV_LOCK")) {
        g.fov_lock = e[0] != '0';
    }
    g.fov_target = EnvFloat("KZSF_VR_FOV", 0.f, 0.f, 150.f);
    g.fov_scale = EnvFloat("KZSF_VR_FOV_SCALE", 1.f, 0.5f, 2.f);
    if (const char* e = std::getenv("KZSF_VR_AIM")) {
        g.aim = e[0] != '0';
    }
    g.aspect_auto = !(std::getenv("KZSF_VR_ASPECT") && std::getenv("KZSF_VR_ASPECT")[0]);
    g.world_scale = EnvFloat("KZSF_VR_SCALE", 1.f, 0.01f, 100.f);
    g.zoom = EnvFloat("KZSF_VR_ZOOM", 1.f, 0.5f, 4.f);
    Log("session created (head camera %s, stereo %s, head position %s, eye distance %.3f m, %.2f game units per metre, "
        "zoom %.2f, FOV lock %s, %s queue)",
        g.head_camera ? "on" : "off", g.mv ? "multiview (both eyes)" : g.aer ? "alternate eyes" : "mono",
        g.position ? "on" : "off", g.ipd, g.world_scale,
        g.zoom, !g.fov_lock ? "off" : g.fov_target > 0.f ? "on (KZSF_VR_FOV)" : "on (the headset's)",
        g.own_queue ? "its own" : "the game's");
    SetPhase("starting");
    g.thread = std::thread{FrameLoop};
    // Watchdog: names the headset-thread stage that lasts too long, so a freeze shows up as "stuck in <stage>".
    std::thread{[] {
        std::chrono::steady_clock::rep reported_since = 0;
        double next_report = 1.0;
        while (!g.quit) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            const auto since = g.phase_since.load();
            const char* phase = g.phase.load();
            const double stuck = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch() -
                                                               std::chrono::steady_clock::duration(since))
                                     .count();
            if (since != reported_since) {
                reported_since = since;
                next_report = 1.0;
            }
            if (stuck >= next_report && std::strncmp(phase, "idle", 4) != 0) {
                next_report = stuck + 5.0;
                Log("WATCHDOG: headset thread has been in '%s' for %.1f s (session state %d, running %d, frames ended %llu)",
                    phase, stuck, int(g.session_state), int(g.running), (unsigned long long)g.total_ended);
            }
        }
    }}.detach();
}

void DevFrame(); // below: the pass log

void NoteFrameCamera(const float* iv, const float* proj) {
    if (!g.session) {
        return;
    }
    g.ui_phase.store(false, std::memory_order_relaxed); // the display pass starts the next frame
    DevFrame();
    if (!iv || !proj || !Finite(iv, 12) || proj[0] <= 0.f || proj[1] <= 0.f) {
        g.frames_no_camera.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Columns of view to world: right, up, forward, position.
    const float r[3] = {iv[0], iv[4], iv[8]}, u[3] = {iv[1], iv[5], iv[9]}, f[3] = {iv[2], iv[6], iv[10]};
    const float p[3] = {iv[3], iv[7], iv[11]};
    CamRecord best{};
    float best_cost = 1e30f;
    bool found = false;
    u64 newest = 0;
    {
        std::scoped_lock lock{g.cam_mutex};
        newest = g.rec_seq;
        for (const auto& rec : g.recs) {
            if (!rec.seq || rec.seq + kRecords <= newest || rec.seq + 4 <= g.last_matched) {
                continue;
            }
            const float rot = 2.f - Dot3(f, rec.fwd) - Dot3(u, rec.up);
            const float dx = p[0] - rec.pos[0], dy = p[1] - rec.pos[1], dz = p[2] - rec.pos[2];
            // Rotation first; then position (it tells the two eyes apart); then the pose after the last one matched (frames
            // come in order: with the head still, consecutive poses are nearly equal).
            const float order = float(rec.seq > g.last_matched ? rec.seq - g.last_matched - 1 : g.last_matched + 1 - rec.seq);
            const float cost = rot * 1e4f + (dx * dx + dy * dy + dz * dz) + order * 1e-6f;
            if (rot < 5e-4f && cost < best_cost) {
                best_cost = cost;
                best = rec;
                found = true;
            }
        }
        if (found) {
            g.last_matched = std::max(g.last_matched, best.seq);
        }
    }
    static int diagnostics = 6; // the first frames with a camera: what the GPU saw against the newest pose written
    if (diagnostics > 0) {
        --diagnostics;
        CamRecord last{};
        {
            std::scoped_lock lock{g.cam_mutex};
            last = g.recs[newest % kRecords];
        }
        Log("frame camera: fwd %.4f %.4f %.4f up %.4f %.4f %.4f pos %.3f %.3f %.3f tan %.3f x %.3f | newest pose #%llu fwd "
            "%.4f %.4f %.4f up %.4f %.4f %.4f pos %.3f %.3f %.3f | %s #%llu",
            f[0], f[1], f[2], u[0], u[1], u[2], p[0], p[1], p[2], 1.f / proj[0], 1.f / proj[1],
            (unsigned long long)last.seq, last.fwd[0], last.fwd[1], last.fwd[2], last.up[0], last.up[1], last.up[2],
            last.pos[0], last.pos[1], last.pos[2], found ? "matched" : "no match", (unsigned long long)best.seq);
    }
    (found ? g.frames_matched : g.frames_unmatched).fetch_add(1, std::memory_order_relaxed);
    if (!found) {
        return;
    }
    // FOV lock: the rendered vertical angle is linear in the FOV hook's float, so it is scaled by target / current. The
    // camera update that uses it is a frame ahead of this one: a partial step each frame, no overshoot.
    if (float* cell = g.fov_cell.load(); cell && g.fov_lock) {
        const float target = g.fov_target > 0.f ? g.fov_target * 0.017453292f * 0.5f
                                                : std::atan(g.hs_tan_y.load() * g.fov_scale);
        const float current = std::atan(1.f / proj[1]);
        if (target > 0.1f && current > 0.05f) {
            const float c = *cell;
            const float wanted = std::clamp(c * target / current, 0.0087f, 0.07f); // 50 % .. 400 % of the game's FOV
            if (std::abs(wanted - c) > 1e-6f) {
                *cell = c + 0.35f * (wanted - c);
            }
            static int reports = 0;
            static auto last = std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();
            if ((reports < 3 || Verbose()) && now - last >= std::chrono::seconds(reports < 3 ? 1 : 5)) {
                ++reports;
                last = now;
                Log("FOV lock: rendered vertical %.1f deg, target %.1f deg, FOV scale %.0f %%", 2.f * current * 57.29578f,
                    2.f * target * 57.29578f, *cell / 0.017453292f * 100.f);
            }
        }
    }
    g.frame_tan_x.store(1.f / proj[0]);
    g.frame_tan_y.store(1.f / proj[1]);
    if (g.mv) {
        // Each eye half the eye distance to its side of the head camera: in clip space a constant x offset, -P00 * eye_x
        // (view-space positions have w = 1); the left eye sees the world shifted right.
        const float half = 0.5f * g.ipd * g.world_scale * proj[0];
        const float deltas[8] = {half, 0.f, 0.f, 0.f, -half, 0.f, 0.f, 0.f};
        Multiview::SetDeltas(deltas);
    }
    std::scoped_lock lock{g.head_mutex};
    g.render_valid = true;
    g.render_pose = best.head;
    g.render_eye = best.eye;
    g.render_tan_x = 1.f / proj[0];
    g.render_tan_y = 1.f / proj[1];
}

void RecordFrame(vk::CommandBuffer cmd, vk::Image frame, vk::ImageLayout layout, u32 width, u32 height, bool srgb, bool raw,
                 u32 layers) {
    g.pending = {};
    if (!g.session || g.format == VK_FORMAT_UNDEFINED || !MakeScreens(width, height, raw ? false : srgb)) {
        return;
    }
    const VkCommandBuffer c = cmd;
    const u32 index = g.screen_next;
    g.screen_next = (index + 1) % kRing;
    const bool two_eyes = layers >= 2;
    const u32 index_r = two_eyes ? g.screen_next : index;
    if (two_eyes) {
        g.screen_next = (index_r + 1) % kRing;
    }
    static bool logged = false;
    if (!std::exchange(logged, true)) {
        Log("eye images from %s, %ux%u, %u layer%s", raw ? "the guest's display buffer (raw copy)" : "the window frame",
            width, height, layers, layers > 1 ? "s" : "");
    }
    const VkImage target = g.screens->image[index];
    VkMemoryBarrier done{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    done.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    done.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VK_FN.vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &done, 0,
                               nullptr, 0, nullptr);
    Barrier(c, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {s32(width), s32(height), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {s32(width), s32(height), 1};
    if (raw) {
        // Byte for byte (32-bit texels both sides): the guest's buffer keeps its real channel order.
        VkImageCopy copy{};
        copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = {width, height, 1};
        VK_FN.vkCmdCopyImage(c, VkImage(frame), VkImageLayout(layout), target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        if (two_eyes) {
            const VkImage target_r = g.screens->image[index_r];
            Barrier(c, target_r, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                    VK_ACCESS_TRANSFER_WRITE_BIT);
            copy.srcSubresource.baseArrayLayer = 1;
            VK_FN.vkCmdCopyImage(c, VkImage(frame), VkImageLayout(layout), target_r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                 &copy);
            Barrier(c, target_r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        }
    } else {
        VK_FN.vkCmdBlitImage(c, VkImage(frame), VkImageLayout(layout), target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                             &blit, VK_FILTER_NEAREST);
    }
    Barrier(c, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    g.pending.set = g.screens;
    g.pending.index = index;
    g.pending.index_r = index_r;
    g.pending.stereo = two_eyes;
    g.pending.width = width;
    g.pending.height = height;
    std::scoped_lock lock{g.head_mutex};
    const bool scene = g.render_valid;
    if (scene) {
        g.pending.has_pose = true;
        g.pending.pose = g.render_pose;
        g.pending.eye = g.render_eye;
        g.pending.aer = g.aer;
        g.pending.tan_x = g.render_tan_x;
        g.pending.tan_y = g.render_tan_y;
        if (!g.was_scene && g.scene_seen &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - g.ui_since).count() >= 1.0) {
            g.recenter_pending = true; // back in 3D after a menu / movie / loading screen of a second or more
        }
    } else if (g.was_scene) {
        g.ui_since = std::chrono::steady_clock::now();
    }
    g.was_scene = scene;
    g.scene_now.store(scene);
    g.scene_seen = g.scene_seen || scene;
    g.render_valid = false;
}

bool WantsDisplayBuffer() {
    return g.session && g.mv;
}

bool UiTransform(u64 vs_hash, u64 ps_hash, bool depth_test, float* rows, float* ui) {
    if (!g.session || g.hud <= 0.f || g.hud >= 1.f) {
        return false;
    }
    const bool ui_shader = std::find(g.ui_vs.begin(), g.ui_vs.end(), vs_hash) != g.ui_vs.end();
    if (ui_shader) {
        g.ui_phase.store(true, std::memory_order_relaxed);
    }
    if (!g.ui_phase.load(std::memory_order_relaxed) || depth_test || !g.scene_now.load(std::memory_order_relaxed)) {
        return false;
    }
    static const bool log_ui = [] {
        const char* e = std::getenv("KZSF_VR_UI_LOG");
        return e && e[0] == '1';
    }();
    if (log_ui) { // development: the shaders of the UI phase (KZSF_VR_UI_VS takes the HUD's own)
        static std::mutex m;
        static std::vector<std::pair<u64, u64>> seen;
        std::scoped_lock lock{m};
        if (seen.size() < 64 && std::find(seen.begin(), seen.end(), std::make_pair(vs_hash, ps_hash)) == seen.end()) {
            seen.push_back({vs_hash, ps_hash});
            Log("UI phase draw: vs %016llx ps %016llx%s", (unsigned long long)vs_hash, (unsigned long long)ps_hash,
                ui_shader ? " (UI shader)" : "");
        }
    }
    // A centred 16:9 panel, `hud` of the picture's height: the game's 16:9 canvas keeps its shape in a picture whose
    // frustum is tan_x by tan_y (the square VR frustum stretches 16:9 pixels). With multiview, W = the panel's distance
    // (metres = game units): the eyes' clip offset then gives the HUD that stereo depth.
    const float sy = g.hud;
    const float sx = std::min(1.f, sy * (16.f / 9.f) * g.frame_tan_y.load() / g.frame_tan_x.load());
    const float d = g.mv && g.hud_depth > 0.05f ? g.hud_depth * g.world_scale : 1.f;
    const float m[12] = {sx * d, 0.f, 0.f, 0.f, 0.f, sy * d, 0.f, 0.f, 0.f, 0.f, d, 0.f};
    std::memcpy(rows, m, sizeof(m));
    ui[0] = 1.f;
    ui[1] = 1.f;
    ui[2] = ui_shader ? 0.f : 1.f; // other shaders keep vertices at the canvas corners (full-screen passes)
    ui[3] = 0.f;
    return true;
}

bool ViewModelCamera(const float* d) {
    static const bool hide = [] {
        const char* vr = std::getenv("KZSF_VR");
        const char* e = std::getenv("KZSF_VR_HIDE_GUN");
        return vr && vr[0] == '1' && !(e && e[0] == '0');
    }();
    if (!hide || !g.session) {
        return false;
    }
    // The camera block's signature (as CameraMotion::OnKillzoneConstants): affine view matrices, a perspective projection
    // (w = -z). Column-major projection at 16: clip z = m22 * vz + m23 (m22 at 26, m23 at 30), near = m23 / m22.
    const auto close_to = [](float v, float e) { return std::abs(v - e) < 1e-4f; };
    if (!close_to(d[15], 1.f) || !close_to(d[47], 1.f) || !close_to(d[27], -1.f) || !close_to(d[31], 0.f) ||
        d[16] <= 0.f || d[21] <= 0.f || std::abs(d[26]) < 1e-6f) {
        return false;
    }
    const float near_plane = std::abs(d[30] / d[26]);
    const bool view_model = std::isfinite(near_plane) && near_plane > 1e-5f && near_plane < 0.15f;
    if (view_model) {
        g.vm_p00.store(d[16], std::memory_order_relaxed); // its projection: the gun's other passes carry it too
        g.vm_p11.store(d[21], std::memory_order_relaxed);
        g.vm_m22.store(d[26], std::memory_order_relaxed);
        g.vm_m23.store(d[30], std::memory_order_relaxed);
    }
    static std::atomic<int> logged{0};
    if (logged.load(std::memory_order_relaxed) < 4) {
        static std::mutex m;
        static std::vector<int> seen; // near planes seen (in 1/1000), logged once each
        std::scoped_lock lock{m};
        const int key = int(near_plane * 1000.f + 0.5f);
        if (std::find(seen.begin(), seen.end(), key) == seen.end() && seen.size() < 8) {
            seen.push_back(key);
            logged.fetch_add(1);
            Log("camera near plane %.4f: %s", near_plane, view_model ? "first-person view model, hidden" : "drawn");
        }
    }
    return view_model;
}

namespace {
std::string DevPath(const char* name) {
    static const std::string dir = [] {
        const char* on = std::getenv("KZSF_VR_DEV");
        if (!on || on[0] != '1') {
            return std::string();
        }
        const char* d = std::getenv("KZSF_VR_DEV_DIR");
        std::string out = d && d[0] ? d : "C:\\temp\\f2v";
        if (out.back() != '\\' && out.back() != '/') {
            out += '\\';
        }
        return out;
    }();
    return dir.empty() ? std::string() : dir + name;
}
struct Dev {
    std::mutex m;
    FILE* passlog = nullptr; // open while one frame is logged
    u32 draw = 0;
    u32 index = 0;                              // draws seen this frame (the next draw's index)
    std::vector<std::pair<char, u64>> skip;
    std::vector<std::pair<u32, u32>> ranges;    // "range a b": draw indices skipped
    u32 dump = UINT32_MAX;                      // "dump n": that draw's constant buffers to cb_<n>.txt
    std::chrono::steady_clock::time_point skip_read{}, flag_check{};
} dev;
} // namespace

bool DevActive() {
    static const bool on = !DevPath("x").empty();
    return on && g.session;
}

// The display pass (NoteFrameCamera): ends a logged frame, or starts one when the flag file appeared.
void DevFrame() {
    if (!DevActive()) {
        return;
    }
    std::scoped_lock lock{dev.m};
    dev.index = 0;
    if (dev.passlog) {
        std::fclose(dev.passlog);
        dev.passlog = nullptr;
        Log("pass log written (%u draws)", dev.draw);
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - dev.flag_check < std::chrono::milliseconds(500)) {
        return;
    }
    dev.flag_check = now;
    const std::string flag = DevPath("passlog.flag");
    if (std::remove(flag.c_str()) == 0) {
        dev.passlog = std::fopen(DevPath("passlog.txt").c_str(), "w");
        dev.draw = 0;
    }
}

void PassLogDraw(u64 vs, u64 ps, u32 width, u32 height, u32 format, u32 targets, bool depth, bool hidden) {
    std::scoped_lock lock{dev.m};
    ++dev.index;
    if (dev.passlog) {
        std::fprintf(dev.passlog, "%5u vs %016llx ps %016llx rt %ux%u fmt %u mrt %u depth %d%s\n", dev.draw++,
                     (unsigned long long)vs, (unsigned long long)ps, width, height, format, targets, int(depth),
                     hidden ? " HIDDEN" : "");
    }
}

bool SkipShader(u64 vs, u64 ps) {
    std::scoped_lock lock{dev.m};
    const auto now = std::chrono::steady_clock::now();
    if (now - dev.skip_read >= std::chrono::seconds(1)) {
        dev.skip_read = now;
        dev.skip.clear();
        dev.ranges.clear();
        dev.dump = UINT32_MAX;
        if (FILE* f = std::fopen(DevPath("skip.txt").c_str(), "r")) {
            char kind[8];
            while (std::fscanf(f, "%7s", kind) == 1) {
                if (!std::strcmp(kind, "range")) {
                    unsigned a = 0, b = 0;
                    if (std::fscanf(f, "%u %u", &a, &b) == 2) {
                        dev.ranges.push_back({a, b});
                    }
                } else if (!std::strcmp(kind, "dump")) {
                    unsigned n = 0;
                    if (std::fscanf(f, "%u", &n) == 1) {
                        dev.dump = n;
                    }
                } else {
                    unsigned long long h = 0;
                    if (std::fscanf(f, "%llx", &h) == 1) {
                        dev.skip.push_back({kind[0], u64(h)});
                    }
                }
            }
            std::fclose(f);
        }
    }
    const u32 k = dev.index ? dev.index - 1 : 0; // this draw (PassLogDraw counted it)
    for (const auto& [a, b] : dev.ranges) {
        if (k >= a && k <= b) {
            return true;
        }
    }
    for (const auto& [k, h] : dev.skip) {
        if ((k == 'v' && h == vs) || (k == 'p' && h == ps)) {
            return true;
        }
    }
    return false;
}

void DevBuffer(u32 stage, u32 slot, const float* data, u32 bytes) {
    std::scoped_lock lock{dev.m};
    if (dev.dump == UINT32_MAX || dev.index != dev.dump) { // BindBuffers runs before PassLogDraw counts the draw
        return;
    }
    const std::string path = DevPath(("cb_" + std::to_string(dev.dump) + ".txt").c_str());
    if (FILE* f = std::fopen(path.c_str(), "a")) {
        std::fprintf(f, "stage %u slot %u bytes %u\n", stage, slot, bytes);
        for (u32 i = 0; i < bytes / 4; ++i) {
            std::fprintf(f, "%s%g", i % 8 ? " " : (i ? "\n  " : "  "), data[i]);
        }
        std::fprintf(f, "\n");
        std::fclose(f);
    }
}

bool HiddenShader(u64 ps) {
    static const std::vector<u64> list = [] {
        std::vector<u64> out;
        const char* vr = std::getenv("KZSF_VR");
        const char* hide = std::getenv("KZSF_VR_HIDE_GUN");
        if (!vr || vr[0] != '1' || (hide && hide[0] == '0')) {
            return out;
        }
        if (const char* e = std::getenv("KZSF_VR_GUN_PS"); e && *e) {
            for (const char* s = e; *s;) {
                char* end = nullptr;
                const u64 v = std::strtoull(s, &end, 16);
                if (end == s) {
                    break;
                }
                out.push_back(v);
                s = *end == ',' ? end + 1 : end;
            }
        }
        return out;
    }();
    return !list.empty() && g.session && std::find(list.begin(), list.end(), ps) != list.end();
}

bool ViewModelBuffer(const float* f, u32 bytes) {
    const float p00 = g.vm_p00.load(std::memory_order_relaxed), p11 = g.vm_p11.load(std::memory_order_relaxed);
    if (p00 <= 0.f || p11 <= 0.f || bytes < 64 || bytes > 16384 || bytes == 640) {
        return false;
    }
    bool known = false;
    const u32 sizes = std::min<u32>(g.vm_size_count.load(std::memory_order_relaxed), u32(g.vm_sizes.size()));
    for (u32 k = 0; k < sizes && !known; ++k) {
        known = g.vm_sizes[k].load(std::memory_order_relaxed) == bytes;
    }
    if (!known && (g.vm_scan_calls.fetch_add(1, std::memory_order_relaxed) & 15) != 0) {
        return false;
    }
    const auto learn = [&] {
        if (!known) {
            const u32 k = g.vm_size_count.fetch_add(1, std::memory_order_relaxed);
            if (k < g.vm_sizes.size()) {
                g.vm_sizes[k].store(bytes, std::memory_order_relaxed);
            }
        }
    };
    // The view model's projection (x and y scales five floats apart, zeros between: a 4x4 in either order) in another
    // buffer: the gun's emissive / forward passes. The world's projection differs (its FOV is the headset's).
    const u32 n = bytes / 4;
    for (u32 i = 0; i + 5 < n; i += 4) { // matrices are 16-byte aligned
        if (std::abs(f[i] - p00) <= 1e-4f * p00 && std::abs(f[i + 5] - p11) <= 1e-4f * p11 && f[i + 1] == 0.f &&
            f[i + 4] == 0.f) {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 6) {
                Log("view-model projection in a %u-byte buffer at float %u: draw hidden", bytes, i);
            }
            learn();
            return true;
        }
    }
    // A matrix premultiplied by the view model's projection (projection x object): its z and w rows keep
    // z = -m22 w (xyz) and z.w = -m22 w.w + m23. The world's projection has another m23 (near plane 0.4 against 0.02).
    const float m22 = g.vm_m22.load(std::memory_order_relaxed), m23 = g.vm_m23.load(std::memory_order_relaxed);
    if (m22 == 0.f || std::abs(m23) < 1e-6f) {
        return false;
    }
    const auto match = [&](const float* z, const float* w, int step) {
        float wl = 0.f;
        for (int k = 0; k < 3; ++k) {
            wl += w[k * step] * w[k * step];
        }
        if (wl < 1e-4f || wl > 1e6f) {
            return false;
        }
        for (int k = 0; k < 3; ++k) {
            if (std::abs(z[k * step] + m22 * w[k * step]) > 1e-3f * std::sqrt(wl)) {
                return false;
            }
        }
        const float c = z[3 * step] + m22 * w[3 * step];
        return std::abs(c - m23) <= 0.05f * std::abs(m23);
    };
    for (u32 i = 0; i + 16 <= n; i += 4) {
        const float* m = f + i;
        if (match(m + 8, m + 12, 1) || match(m + 2, m + 3, 4)) { // rows contiguous, or columns contiguous
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 12) {
                Log("view-model projection (premultiplied) in a %u-byte buffer at float %u: draw hidden%s", bytes, i,
                    known ? "" : " (size learned)");
            }
            learn();
            return true;
        }
    }
    return false;
}

void SetFovCell(float* cell) {
    g.fov_cell.store(cell);
}

void SetAspectCell(float* cell) {
    g.aspect_cell.store(cell);
}

void SubmitFrame(VkSemaphore semaphore, u64 tick) {
    if (g.pending.width == 0) {
        return;
    }
    std::scoped_lock lock{g.publish_mutex};
    const u64 serial = g.published.serial + 1;
    g.published = g.pending;
    g.published.semaphore = semaphore;
    g.published.tick = tick;
    if (g.published.set) {
        g.published.set->semaphore = semaphore;
        g.published.set->last_tick = tick;
    }
    g.published.serial = serial;
    g.recent[serial % kKept] = g.published;
    g.pending = {};
}

} // namespace Vulkan::Vr

/// src/probe.c free_camera_visit: the player view's final camera (rows right, forward, up, position; +Z up), turned and moved
/// by the head before the game derives its view matrices from it. Returns 1 when it changed it.
extern "C" int gow3gpu_vr_camera(float* matrix, int flags) {
    return Vulkan::Vr::ApplyHead(matrix, flags) ? 1 : 0;
}

extern "C" void gow3gpu_vr_look(float* x, float* y) {
    using namespace Vulkan::Vr;
    if (!g.session || !g.aim) {
        return;
    }
    g.look_calls.fetch_add(1, std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    // Only while the head loop runs (the player's camera updated within the last 100 ms): menus keep their input.
    if (!g.aim_steering.load(std::memory_order_relaxed) ||
        now - g.apply_at.load() > std::chrono::steady_clock::duration(std::chrono::milliseconds(100)).count()) {
        return;
    }
    if (std::isfinite(*x) && std::isfinite(*y)) {
        g.user_x.store(*x);
        g.user_y.store(*y);
        g.user_at.store(now);
    }
    *x = g.cmd_x.load(std::memory_order_relaxed);
    *y = g.cmd_y.load(std::memory_order_relaxed);
}

extern "C" int gow3gpu_vr_look_limits(float* limits) {
    using namespace Vulkan::Vr;
    if (!g.session || !g.aim) {
        return 0;
    }
    g.speed_heading.store(limits[3]);
    g.speed_pitch.store(limits[7]);
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    if (!g.aim_steering.load(std::memory_order_relaxed) ||
        now - g.apply_at.load() > std::chrono::steady_clock::duration(std::chrono::milliseconds(100)).count()) {
        return 0;
    }
    // While the head steers: the turn speeds raised (a head turn is faster than a stick's) and no acceleration ramp.
    limits[3] *= 6.f;
    limits[7] *= 6.f;
    limits[4] *= 300.f;
    limits[8] *= 300.f;
    return 1;
}

extern "C" void gow3gpu_vr_aspect_register(float* cell) {
    Vulkan::Vr::SetAspectCell(cell);
}
