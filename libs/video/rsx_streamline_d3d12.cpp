/* NVIDIA Streamline for the Direct3D 12 engine: DLSS Frame Generation
 * (RSX_FRAMEGEN=dlss) and Reflex (RSX_REFLEX). See rsx_upscalers.h.
 *
 * Streamline is NVIDIA's: sl.interposer.dll, sl.common.dll, sl.dlss_g.dll,
 * sl.reflex.dll, sl.pcl.dll and nvngx_dlssg.dll beside the executable, none
 * of them in this repository. The interposer is loaded only when NVIDIA's
 * signature on it checks out, and only its own exports are called: the
 * build needs Streamline's headers (MIT; PS3RECOMP_STREAMLINE_SDK), not its
 * import library. This is its "manual hooking" (docs/
 * ProgrammingGuideManualHooking.md): the engine keeps its native device and
 * makes only what Streamline must see through Streamline's proxies -- the
 * command queue the frames are presented from, and the swap chain, made by
 * the proxy factory -- and presents through that proxy swap chain, which is
 * where the generated frames come from.
 *
 * Plugins are never downloaded (no eAllowOTA, no eLoadDownloadedPlugins):
 * what is beside the executable is what runs. */
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

#include "rsx_upscalers.h"

#ifdef PS3RECOMP_STREAMLINE
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>
#include <sl_pcl.h>
#include <sl_security.h>
#include <sl_matrix_helpers.h>

namespace {

std::wstring sl_exe_dir()
{
    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, path, (DWORD)(sizeof path / sizeof path[0]));
    std::wstring s(path, n);
    const size_t cut = s.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring() : s.substr(0, cut + 1);
}

struct Sl {
    HMODULE mod = nullptr;
    PFun_slInit* init = nullptr;
    PFun_slShutdown* shutdown = nullptr;
    PFun_slIsFeatureSupported* supported = nullptr;
    PFun_slSetD3DDevice* set_device = nullptr;
    PFun_slUpgradeInterface* upgrade = nullptr;
    PFun_slGetFeatureFunction* feature_fn = nullptr;
    PFun_slGetNewFrameToken* new_token = nullptr;
    PFun_slSetConstants* set_constants = nullptr;
    PFun_slSetTagForFrame* set_tags = nullptr;
    PFun_slFreeResources* free_resources = nullptr;
    PFun_slDLSSGSetOptions* dlssg_set = nullptr;
    PFun_slDLSSGGetState* dlssg_state = nullptr;
    PFun_slReflexSetOptions* reflex_set = nullptr;
    PFun_slReflexSleep* reflex_sleep = nullptr;
    PFun_slPCLSetMarker* marker = nullptr;
    int started = 0;
    int fg_supported = 0;          /* DLSS-G on this adapter, its files there */
    int fg_wanted = 0;
    int fg_active = 0;             /* the swap chain is one DLSS-G works on */
    int reflex_ok = 0, reflex_mode = 0;
    int mult = 2, dynamic = 0;     /* RSX_FRAMEGEN_MULT: 2..6 (NVIDIA's most), or auto */
    int max_frames = 1, dyn_ok = 0, state_read = 0;
    ID3D12Device* proxy_dev = nullptr;
    sl::FrameToken* token = nullptr;   /* the frame being made; its markers so far: */
    int sim_started = 0, sim_ended = 0, submit_started = 0;
    sl::float4x4 prev_view_to_world{}, prev_view_to_clip{};
    int have_prev = 0;
    int last_on = -1, frame_on = 0;
    char name[64] = "DLSS Frame Generation";
} g_sl;

const sl::ViewportHandle kViewport{ 0 };

void sl_log(sl::LogType type, const char* msg)
{
    static int all = -1;   /* RSX_SL_LOG=1: its information lines too */
    if (all < 0) { const char* e = getenv("RSX_SL_LOG"); all = e && e[0] == '1'; }
    if (type == sl::LogType::eInfo && !all) return;
    fprintf(stderr, "[streamline] %s%s", type == sl::LogType::eError ? "error: " : "", msg);
    const size_t n = strlen(msg);
    if (!n || msg[n - 1] != '\n') fputc('\n', stderr);
}

template <typename F> bool core_fn(F*& out, const char* name)
{
    out = reinterpret_cast<F*>(GetProcAddress(g_sl.mod, name));
    if (!out) fprintf(stderr, "[streamline] sl.interposer.dll has no %s\n", name);
    return out != nullptr;
}
template <typename F> bool feature_fn(F*& out, sl::Feature feature, const char* name)
{
    void* p = nullptr;
    if (g_sl.feature_fn(feature, name, p) != sl::Result::eOk || !p) {
        fprintf(stderr, "[streamline] no %s\n", name);
        out = nullptr;
        return false;
    }
    out = reinterpret_cast<F*>(p);
    return true;
}

bool beside(const wchar_t* file) { return GetFileAttributesW((sl_exe_dir() + file).c_str()) != INVALID_FILE_ATTRIBUTES; }

int reflex_wanted()
{
    const char* e = getenv("RSX_REFLEX");
    if (!e || !*e) return 0;
    if (!_stricmp(e, "boost") || !strcmp(e, "2")) return 2;
    if (!_stricmp(e, "on") || !strcmp(e, "1")) return 1;
    return 0;
}

void reflex_apply()
{
    if (!g_sl.reflex_ok || !g_sl.reflex_set) return;
    sl::ReflexOptions o{};
    int m = g_sl.reflex_mode;
    if (g_sl.fg_active && m < 1) m = 1;   /* DLSS-G runs with Reflex on (ProgrammingGuideDLSS_G.md, 8.0) */
    o.mode = m == 2 ? sl::ReflexMode::eLowLatencyWithBoost : m == 1 ? sl::ReflexMode::eLowLatency : sl::ReflexMode::eOff;
    o.frameLimitUs = 0;   /* the engine paces the frames itself (rsx_present_pace) */
    o.useMarkersToOptimize = m > 0;
    if (g_sl.reflex_set(o) != sl::Result::eOk) fprintf(stderr, "[streamline] Reflex options refused\n");
}

/* The frame's token, its simulation markers given if they were not. */
void frame_token()
{
    if (!g_sl.token) {
        uint32_t index = 0;
        if (g_sl.new_token(g_sl.token, nullptr) != sl::Result::eOk || !g_sl.token) { g_sl.token = nullptr; return; }
        (void)index;
        g_sl.sim_started = g_sl.sim_ended = g_sl.submit_started = 0;
    }
    if (!g_sl.marker) return;
    if (!g_sl.sim_started) { g_sl.marker(sl::PCLMarker::eSimulationStart, *g_sl.token); g_sl.sim_started = 1; }
    if (!g_sl.sim_ended) { g_sl.marker(sl::PCLMarker::eSimulationEnd, *g_sl.token); g_sl.sim_ended = 1; }
    if (!g_sl.submit_started) { g_sl.marker(sl::PCLMarker::eRenderSubmitStart, *g_sl.token); g_sl.submit_started = 1; }
}

void read_state()
{
    if (g_sl.state_read || !g_sl.dlssg_state) return;
    g_sl.state_read = 1;
    sl::DLSSGState st{};
    if (g_sl.dlssg_state(kViewport, st, nullptr) != sl::Result::eOk) return;
    g_sl.max_frames = st.numFramesToGenerateMax ? (int)st.numFramesToGenerateMax : 1;
    g_sl.dyn_ok = st.bIsDynamicMFGSupported == sl::Boolean::eTrue;
    const int want = g_sl.dynamic ? 0 : (g_sl.mult - 1 < g_sl.max_frames ? g_sl.mult - 1 : g_sl.max_frames);
    fprintf(stderr, "[framegen] DLSS Frame Generation: up to %dx on this GPU, dynamic %s; %s\n", g_sl.max_frames + 1,
            g_sl.dyn_ok ? "yes" : "no",
            g_sl.dynamic ? (g_sl.dyn_ok ? "Auto: the display's refresh rate" : "Auto: the highest multiplier (no dynamic mode)")
                         : (want + 1 == g_sl.mult ? "as asked" : "the most it makes"));
}

/* The camera, row-major as Streamline has it (sl_matrix_helpers.h): view
 * space is (right, up, forward), the projection Direct3D's with depth 0 at
 * the near plane and 1 at the far one, no jitter. */
void camera_constants(sl::Constants& c, const rsx_fg_frame* f)
{
    const float aspect = f->render_h ? (float)f->render_w / (float)f->render_h : 16.0f / 9.0f;
    const float fov = f->fov_y > 0.0f ? f->fov_y : 1.0f;
    const float n = f->z_near > 0.0f ? f->z_near : 1.0f;
    const float fa = f->z_far > n ? f->z_far : n * 10000.0f;
    const float ys = 1.0f / tanf(fov * 0.5f), xs = ys / aspect;
    sl::float4x4 proj = {
        sl::float4(xs, 0, 0, 0),
        sl::float4(0, ys, 0, 0),
        sl::float4(0, 0, fa / (fa - n), 1),
        sl::float4(0, 0, -n * fa / (fa - n), 0),
    };
    sl::float3 r(f->cam_right[0], f->cam_right[1], f->cam_right[2]);
    sl::float3 u(f->cam_up[0], f->cam_up[1], f->cam_up[2]);
    sl::float3 w(f->cam_fwd[0], f->cam_fwd[1], f->cam_fwd[2]);
    sl::float3 p(f->cam_pos[0], f->cam_pos[1], f->cam_pos[2]);
    sl::float4x4 view_to_world = {
        sl::float4(r.x, r.y, r.z, 0), sl::float4(u.x, u.y, u.z, 0), sl::float4(w.x, w.y, w.z, 0), sl::float4(p.x, p.y, p.z, 1),
    };
    c.cameraViewToClip = proj;
    sl::matrixFullInvert(c.clipToCameraView, proj);
    c.clipToLensClip = {
        sl::float4(1, 0, 0, 0), sl::float4(0, 1, 0, 0), sl::float4(0, 0, 1, 0), sl::float4(0, 0, 0, 1),
    };
    if (g_sl.have_prev && !f->reset) {
        sl::float4x4 to_prev, a, b;
        sl::calcCameraToPrevCamera(to_prev, view_to_world, g_sl.prev_view_to_world);
        sl::matrixMul(a, c.clipToCameraView, to_prev);
        sl::matrixMul(b, a, g_sl.prev_view_to_clip);
        c.clipToPrevClip = b;
        sl::matrixFullInvert(c.prevClipToClip, b);
    } else {
        c.clipToPrevClip = c.clipToLensClip;
        c.prevClipToClip = c.clipToLensClip;
    }
    g_sl.prev_view_to_world = view_to_world;
    g_sl.prev_view_to_clip = proj;
    g_sl.have_prev = 1;
    c.cameraPos = p; c.cameraUp = u; c.cameraRight = r; c.cameraFwd = w;
    c.cameraNear = n; c.cameraFar = fa; c.cameraFOV = fov; c.cameraAspectRatio = aspect;
}

}   /* namespace */

extern "C" int rsx_sl_start(void* device, int want_fg)
{
    if (g_sl.started) return 1;
    g_sl.reflex_mode = reflex_wanted();
    if (!want_fg && !g_sl.reflex_mode) return 0;
    ID3D12Device* dev = (ID3D12Device*)device;
    if (!dev) return 0;
    const std::wstring dir = sl_exe_dir();
    const std::wstring interposer = dir + L"sl.interposer.dll";
    if (!beside(L"sl.interposer.dll")) {
        fprintf(stderr, "[streamline] sl.interposer.dll is not beside the executable: no %s\n",
                want_fg ? "DLSS Frame Generation" : "Reflex");
        return 0;
    }
    /* NVIDIA's GPUs only (its features run nowhere else) */
    const LUID luid = dev->GetAdapterLuid();
    {
        IDXGIFactory4* f4 = nullptr;
        UINT vendor = 0;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void**)&f4)) && f4) {
            IDXGIAdapter1* ad = nullptr;
            if (SUCCEEDED(f4->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), (void**)&ad)) && ad) {
                DXGI_ADAPTER_DESC1 d;
                if (SUCCEEDED(ad->GetDesc1(&d))) vendor = d.VendorId;
                ad->Release();
            }
            f4->Release();
        }
        if (vendor != 0x10DE) {
            fprintf(stderr, "[streamline] not an NVIDIA GPU: no %s\n", want_fg ? "DLSS Frame Generation" : "Reflex");
            return 0;
        }
    }
    if (!sl::security::verifyEmbeddedSignature(interposer.c_str())) {
        fprintf(stderr, "[streamline] sl.interposer.dll does not carry NVIDIA's signature: not loaded\n");
        return 0;
    }
    g_sl.mod = LoadLibraryExW(interposer.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_sl.mod) { fprintf(stderr, "[streamline] sl.interposer.dll did not load (%lu)\n", GetLastError()); return 0; }
    bool ok = core_fn(g_sl.init, "slInit") && core_fn(g_sl.shutdown, "slShutdown") &&
              core_fn(g_sl.supported, "slIsFeatureSupported") && core_fn(g_sl.set_device, "slSetD3DDevice") &&
              core_fn(g_sl.upgrade, "slUpgradeInterface") && core_fn(g_sl.feature_fn, "slGetFeatureFunction") &&
              core_fn(g_sl.new_token, "slGetNewFrameToken") && core_fn(g_sl.set_constants, "slSetConstants") &&
              core_fn(g_sl.set_tags, "slSetTagForFrame") && core_fn(g_sl.free_resources, "slFreeResources");
    if (!ok) { FreeLibrary(g_sl.mod); g_sl.mod = nullptr; return 0; }

    const wchar_t* paths[1] = { dir.c_str() };
    sl::Feature features[3];
    uint32_t nf = 0;
    if (want_fg && beside(L"sl.dlss_g.dll") && beside(L"nvngx_dlssg.dll")) features[nf++] = sl::kFeatureDLSS_G;
    else if (want_fg) fprintf(stderr, "[streamline] sl.dlss_g.dll or nvngx_dlssg.dll is not beside the executable: no DLSS Frame Generation\n");
    features[nf++] = sl::kFeatureReflex;
    features[nf++] = sl::kFeaturePCL;
    sl::Preferences pref{};
    pref.showConsole = false;
    { const char* e = getenv("RSX_SL_LOG");   /* RSX_SL_LOG=1: Streamline's own lines too */
      pref.logLevel = e && e[0] == '1' ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault; }
    pref.logMessageCallback = sl_log;
    pref.pathsToPlugins = paths;
    pref.numPathsToPlugins = 1;
    /* (slSetTagForFrame: tags per frame token, which needs eUseFrameBasedResourceTagging) */
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking |
                 sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = nf;
    const char* project = getenv("RSX_DLSS_PROJECT_ID");   /* the same GUID as the DLSS upscaler's */
    if (!project || !*project) project = "341d114b-538a-4e62-bb4c-19f7bcb88a88";
    pref.projectId = project;
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = "1.0";
    pref.renderAPI = sl::RenderAPI::eD3D12;
    const sl::Result ri = g_sl.init(pref, sl::kSDKVersion);
    if (ri != sl::Result::eOk) {
        fprintf(stderr, "[streamline] slInit failed (%d)%s\n", (int)ri,
                ri == sl::Result::eErrorDriverOutOfDate ? ": the NVIDIA driver is too old" : "");
        FreeLibrary(g_sl.mod); g_sl.mod = nullptr;
        return 0;
    }
    if (g_sl.set_device(dev) != sl::Result::eOk) {
        fprintf(stderr, "[streamline] slSetD3DDevice failed\n");
        g_sl.shutdown(); FreeLibrary(g_sl.mod); g_sl.mod = nullptr;
        return 0;
    }
    sl::AdapterInfo ai{};
    ai.deviceLUID = (uint8_t*)&luid;
    ai.deviceLUIDSizeInBytes = sizeof luid;
    if (nf == 3) {
        const sl::Result rs = g_sl.supported(sl::kFeatureDLSS_G, ai);
        g_sl.fg_supported = rs == sl::Result::eOk;
        if (!g_sl.fg_supported)
            fprintf(stderr, "[streamline] DLSS Frame Generation is not supported here (%d)%s\n", (int)rs,
                    rs == sl::Result::eErrorOSOutOfDate ? ": Windows 10 2004 or later, with hardware-accelerated GPU scheduling on"
                    : rs == sl::Result::eErrorDriverOutOfDate ? ": the NVIDIA driver is too old"
                    : rs == sl::Result::eErrorNoSupportedAdapterFound ? ": it needs a GeForce RTX 40 or 50" : "");
    }
    g_sl.reflex_ok = g_sl.supported(sl::kFeatureReflex, ai) == sl::Result::eOk;
    if (g_sl.fg_supported)
        g_sl.fg_supported = feature_fn(g_sl.dlssg_set, sl::kFeatureDLSS_G, "slDLSSGSetOptions") &&
                            feature_fn(g_sl.dlssg_state, sl::kFeatureDLSS_G, "slDLSSGGetState");
    if (g_sl.reflex_ok)
        g_sl.reflex_ok = feature_fn(g_sl.reflex_set, sl::kFeatureReflex, "slReflexSetOptions") &&
                         feature_fn(g_sl.reflex_sleep, sl::kFeatureReflex, "slReflexSleep");
    if (!feature_fn(g_sl.marker, sl::kFeaturePCL, "slPCLSetMarker")) g_sl.marker = nullptr;
    /* the proxy device, for the queue the frames are presented from */
    void* pd = dev;
    if (g_sl.upgrade(&pd) != sl::Result::eOk || !pd) {
        fprintf(stderr, "[streamline] no proxy device\n");
        g_sl.shutdown(); FreeLibrary(g_sl.mod); g_sl.mod = nullptr;
        return 0;
    }
    g_sl.proxy_dev = (ID3D12Device*)pd;
    g_sl.fg_wanted = want_fg && g_sl.fg_supported;
    { const char* e = getenv("RSX_FRAMEGEN_MULT");
      g_sl.dynamic = e && !_stricmp(e, "auto");
      const int m = e ? atoi(e) : 0;
      g_sl.mult = m >= 2 && m <= 6 ? m : 2; }
    g_sl.started = 1;
    reflex_apply();
    fprintf(stderr, "[streamline] started: DLSS Frame Generation %s, Reflex %s\n",
            g_sl.fg_wanted ? "ready" : want_fg ? "unavailable" : "not asked for",
            !g_sl.reflex_ok ? "unavailable" : g_sl.reflex_mode == 2 ? "On + Boost" : g_sl.reflex_mode == 1 ? "On" : "off unless frames are generated");
    return 1;
}

extern "C" int rsx_sl_queue(const void* desc, void** queue)
{
    if (!g_sl.started || !g_sl.proxy_dev || !desc || !queue) return 0;
    return SUCCEEDED(g_sl.proxy_dev->CreateCommandQueue((const D3D12_COMMAND_QUEUE_DESC*)desc, __uuidof(ID3D12CommandQueue), queue)) ? 1 : 0;
}

extern "C" int rsx_sl_swapchain(void* queue, void* factory, void* hwnd, const void* desc, const void* fullscreen_desc,
                                void** swapchain)
{
    if (!g_sl.started || !queue || !factory || !hwnd || !desc || !swapchain) return 0;
    const DXGI_SWAP_CHAIN_DESC1* sd = (const DXGI_SWAP_CHAIN_DESC1*)desc;
    void* pf = factory;   /* the proxy holds its own reference to the factory */
    if (g_sl.upgrade(&pf) != sl::Result::eOk || !pf) { fprintf(stderr, "[streamline] no proxy factory\n"); return 0; }
    IDXGIFactory2* f2 = nullptr;
    HRESULT hr = ((IUnknown*)pf)->QueryInterface(__uuidof(IDXGIFactory2), (void**)&f2);
    IDXGISwapChain1* sc = nullptr;
    if (SUCCEEDED(hr) && f2)
        hr = f2->CreateSwapChainForHwnd((IUnknown*)queue, (HWND)hwnd, sd, (const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*)fullscreen_desc,
                                        nullptr, &sc);
    if (f2) f2->Release();
    ((IUnknown*)pf)->Release();
    if (FAILED(hr) || !sc) { fprintf(stderr, "[streamline] the proxy factory made no swap chain (0x%08lX)\n", (long)hr); return 0; }
    g_sl.fg_active = g_sl.fg_wanted;
    if (g_sl.fg_active && sd->Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        /* ProgrammingGuideDLSS_G.md 11.0: HDR10 (10-bit PQ) only, not scRGB */
        fprintf(stderr, "[framegen] DLSS Frame Generation does not take the HDR (scRGB) picture: off while HDR is on\n");
        g_sl.fg_active = 0;
    }
    g_sl.state_read = 0;
    g_sl.have_prev = 0;
    g_sl.last_on = -1;
    reflex_apply();
    *swapchain = sc;
    return 1;
}

extern "C" int rsx_sl_fg_on(void) { return g_sl.started && g_sl.fg_active; }

extern "C" int rsx_sl_frame(const rsx_fg_frame* f)
{
    if (!g_sl.started || !f) return 0;
    frame_token();
    if (!g_sl.token || !g_sl.fg_active) return 0;
    const bool on = f->enabled && f->depth && f->motion;
    if (on) {
        sl::Constants c{};
        camera_constants(c, f);
        c.jitterOffset = sl::float2(f->jitter_x, f->jitter_y);
        c.mvecScale = sl::float2(1.0f, 1.0f);   /* motion in UV: already the [-1, 1] range Streamline wants */
        c.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
        c.depthInverted = sl::Boolean::eFalse;
        c.cameraMotionIncluded = sl::Boolean::eTrue;
        c.motionVectors3D = sl::Boolean::eFalse;
        c.reset = f->reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        c.motionVectorsJittered = sl::Boolean::eFalse;
        if (g_sl.set_constants(c, *g_sl.token, kViewport) != sl::Result::eOk) {
            static int n = 0;
            if (n < 4 && ++n) fprintf(stderr, "[framegen] DLSS: slSetConstants failed\n");
        }
    } else {
        g_sl.have_prev = 0;
    }
    /* What it is given (5.0): depth and motion at the scene's size, the
     * picture without the interface at the window's, and where in the window
     * the picture is. None of them while there is no view: a menu, a movie. */
    const uint32_t ss = (uint32_t)(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    sl::Resource depth(sl::ResourceType::eTex2d, on ? f->depth : nullptr, ss);
    sl::Resource motion(sl::ResourceType::eTex2d, on ? f->motion : nullptr, ss);
    sl::Resource hud(sl::ResourceType::eTex2d, on ? f->hudless : nullptr, ss);
    const sl::Extent scene{ 0, 0, f->render_w, f->render_h };
    const sl::Extent full{ 0, 0, f->display_w, f->display_h };
    /* the picture's place in the window, only where it does not fill it (bars) */
    const bool sub = on && f->rect[2] > 0 && f->rect[3] > 0 &&
                     ((uint32_t)f->rect[2] != f->display_w || (uint32_t)f->rect[3] != f->display_h);
    const sl::Extent pic = sub ? sl::Extent{ (uint32_t)f->rect[1], (uint32_t)f->rect[0], (uint32_t)f->rect[2], (uint32_t)f->rect[3] } : full;
    sl::ResourceTag tags[4] = {
        sl::ResourceTag(on ? &depth : nullptr, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &scene),
        sl::ResourceTag(on ? &motion : nullptr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &scene),
        sl::ResourceTag(on && f->hudless ? &hud : nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &full),
        sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle{}, &pic),
    };
    g_sl.set_tags(*g_sl.token, kViewport, tags, sub ? 4u : 3u, (sl::CommandBuffer*)f->list);
    sl::DLSSGOptions o{};
    o.mode = !on ? sl::DLSSGMode::eOff : g_sl.dynamic && g_sl.dyn_ok ? sl::DLSSGMode::eDynamic : sl::DLSSGMode::eOn;
    const int frames = g_sl.dynamic ? g_sl.max_frames : g_sl.mult - 1;
    o.numFramesToGenerate = (uint32_t)(frames < 1 ? 1 : frames > g_sl.max_frames ? g_sl.max_frames : frames);
    o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    o.numBackBuffers = 3;
    o.mvecDepthWidth = f->render_w; o.mvecDepthHeight = f->render_h;
    o.colorWidth = f->display_w; o.colorHeight = f->display_h;
    o.colorBufferFormat = f->format;
    o.mvecBufferFormat = (uint32_t)DXGI_FORMAT_R16G16_FLOAT;
    o.depthBufferFormat = (uint32_t)DXGI_FORMAT_R32_FLOAT;
    o.hudLessBufferFormat = f->format;
    o.dynamicTargetFrameRate = 0.0f;   /* the display's refresh rate */
    if (g_sl.dlssg_set(kViewport, o) != sl::Result::eOk) {
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[framegen] DLSS: slDLSSGSetOptions failed\n");
    }
    if ((int)on != g_sl.last_on) {
        static int lg = -1;
        if (lg < 0) lg = getenv("RSX_FRAMEGEN_LOG") ? 1 : 0;
        if (lg || g_sl.last_on < 0)
            fprintf(stderr, "[framegen] DLSS: generation %s%s\n", on ? "on" : "off (no view: a menu or a movie)",
                    on ? (o.mode == sl::DLSSGMode::eDynamic ? ", dynamic" : "") : "");
        g_sl.last_on = on;
    }
    g_sl.frame_on = on;
    return 1;
}

extern "C" void rsx_sl_present(int end)
{
    if (!g_sl.started) return;
    if (!end) {
        frame_token();
        if (g_sl.token && g_sl.marker) {
            g_sl.marker(sl::PCLMarker::eRenderSubmitEnd, *g_sl.token);
            g_sl.marker(sl::PCLMarker::ePresentStart, *g_sl.token);
        }
        return;
    }
    if (g_sl.token && g_sl.marker) g_sl.marker(sl::PCLMarker::ePresentEnd, *g_sl.token);
    /* On the presenting thread (ProgrammingGuideDLSS_G.md, 14.0): what the
     * library can do, once; and with RSX_FRAMEGEN_LOG=1, and once in a while
     * anyway, what it did -- its status and the frames it presented. */
    if (g_sl.fg_active && g_sl.dlssg_state) {
        read_state();
        static unsigned n = 0;
        static int lg = -1;
        if (lg < 0) lg = getenv("RSX_FRAMEGEN_LOG") ? 1 : 0;
        if (g_sl.frame_on && (++n == 120 || (lg && n % 60 == 0) || n % 3600 == 0)) {
            sl::DLSSGState st{};
            if (g_sl.dlssg_state(kViewport, st, nullptr) == sl::Result::eOk)
                fprintf(stderr, "[framegen] DLSS: status 0x%X, %u frame(s) presented for the last one, %.0f MB\n",
                        (unsigned)st.status, st.numFramesActuallyPresented, (double)st.estimatedVRAMUsageInBytes / 1048576.0);
        }
    }
    /* the next frame's: Reflex's sleep, then its simulation begins */
    g_sl.token = nullptr;
    if (g_sl.new_token(g_sl.token, nullptr) != sl::Result::eOk) g_sl.token = nullptr;
    g_sl.sim_started = g_sl.sim_ended = g_sl.submit_started = 0;
    if (g_sl.token) {
        if (g_sl.reflex_ok && g_sl.reflex_sleep && (g_sl.reflex_mode || g_sl.fg_active)) g_sl.reflex_sleep(*g_sl.token);
        if (g_sl.marker) { g_sl.marker(sl::PCLMarker::eSimulationStart, *g_sl.token); g_sl.sim_started = 1; }
    }
}

extern "C" void rsx_sl_stop(void)
{
    if (!g_sl.started) return;
    if (g_sl.fg_active && g_sl.dlssg_set) {
        sl::DLSSGOptions o{};
        o.mode = sl::DLSSGMode::eOff;
        g_sl.dlssg_set(kViewport, o);
    }
    if (g_sl.proxy_dev) { g_sl.proxy_dev->Release(); g_sl.proxy_dev = nullptr; }
    g_sl.shutdown();
    FreeLibrary(g_sl.mod);
    g_sl = Sl();
}

extern "C" const char* rsx_sl_name(void) { return g_sl.name; }

#else   /* no Streamline headers at build time */

extern "C" int rsx_sl_start(void* device, int want_fg)
{
    (void)device;
    const char* r = getenv("RSX_REFLEX");
    if (want_fg || (r && *r && strcmp(r, "0") && _stricmp(r, "off")))
        fprintf(stderr, "[streamline] this build was made without NVIDIA's Streamline headers: no %s\n",
                want_fg ? "DLSS Frame Generation" : "Reflex");
    return 0;
}
extern "C" int rsx_sl_queue(const void*, void**) { return 0; }
extern "C" int rsx_sl_swapchain(void*, void*, void*, const void*, const void*, void**) { return 0; }
extern "C" int rsx_sl_fg_on(void) { return 0; }
extern "C" int rsx_sl_frame(const rsx_fg_frame*) { return 0; }
extern "C" void rsx_sl_present(int) {}
extern "C" void rsx_sl_stop(void) {}
extern "C" const char* rsx_sl_name(void) { return "DLSS Frame Generation"; }

#endif /* PS3RECOMP_STREAMLINE */
#endif /* _WIN32 */
