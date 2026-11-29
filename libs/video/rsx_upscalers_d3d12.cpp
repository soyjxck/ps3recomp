/* The vendors' temporal upscalers for the Direct3D 12 engine: see
 * rsx_upscalers.h. Each one is the vendor's own library, loaded at run time;
 * this file only fills in their descriptions of a frame.
 *
 * The three agree on what they are given: motion as "where the pixel was
 * minus where it is", depth, and the sub-pixel offset in scene pixels with
 * the same sign (the picture moved right and down by it). RSX_UP_JITTER_SIGN
 * =<x>,<y> (1 or -1 each) turns the offset's sign for a test. */
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

#include "rsx_upscalers.h"
#include "rsx_draw_engine.h"   /* RSX_UPSCALE_* */

#include "../../third_party/fidelityfx/api/include/ffx_api.h"
#include "../../third_party/fidelityfx/api/include/dx12/ffx_api_dx12.h"
#include "../../third_party/fidelityfx/upscalers/include/ffx_upscale.h"
#include "../../third_party/fidelityfx/framegeneration/include/ffx_framegeneration.h"
#include "../../third_party/fidelityfx/framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"
#include "../../third_party/xess/inc/xess/xess_d3d12.h"

#ifdef PS3RECOMP_DLSS
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>
#endif

namespace {

/* The folder the executable is in, with a trailing backslash. */
std::wstring exe_dir()
{
    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, path, (DWORD)(sizeof path / sizeof path[0]));
    std::wstring s(path, n);
    const size_t cut = s.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring() : s.substr(0, cut + 1);
}

/* A library from beside the executable (its own dependencies from there too). */
HMODULE load_beside(const wchar_t* name)
{
    const std::wstring full = exe_dir() + name;
    HMODULE m = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    return m;
}

void jitter_signed(const rsx_up_frame* f, float* x, float* y)
{
    static int sx = 0, sy = 0;
    if (!sx) {
        sx = sy = 1;
        const char* e = getenv("RSX_UP_JITTER_SIGN");
        if (e && *e) {
            sx = atoi(e) < 0 ? -1 : 1;
            const char* c = strchr(e, ',');
            sy = c && atoi(c + 1) < 0 ? -1 : 1;
        }
    }
    *x = f->jitter_x * (float)sx;
    *y = f->jitter_y * (float)sy;
}

struct Sizes {
    uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
    int hdr = 0;
    bool same(uint32_t a, uint32_t b, uint32_t c, uint32_t d, int h) const { return rw == a && rh == b && ow == c && oh == d && hdr == h; }
    void set(uint32_t a, uint32_t b, uint32_t c, uint32_t d, int h) { rw = a; rh = b; ow = c; oh = d; hdr = h; }
};

/* ---- FSR (the FidelityFX API) ---------------------------------------------- */

struct Fsr {
    HMODULE lib = nullptr;
    int tried = 0;
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
    PfnFfxConfigure configure = nullptr;
    ffxContext ctx = nullptr;
    Sizes at;
    char name[64] = "FSR";
} g_fsr;

void fsr_message(uint32_t type, const wchar_t* message)
{
    static int n = 0;
    if (n < 24 && ++n) fprintf(stderr, "[upscaler] FSR %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", message);
}

bool fsr_load()
{
    if (g_fsr.tried) return g_fsr.lib != nullptr;
    g_fsr.tried = 1;
    HMODULE m = load_beside(L"amd_fidelityfx_loader_dx12.dll");
    if (!m) {
        fprintf(stderr, "[upscaler] FSR: amd_fidelityfx_loader_dx12.dll is not beside the executable\n");
        return false;
    }
    g_fsr.create = (PfnFfxCreateContext)(void*)GetProcAddress(m, "ffxCreateContext");
    g_fsr.destroy = (PfnFfxDestroyContext)(void*)GetProcAddress(m, "ffxDestroyContext");
    g_fsr.query = (PfnFfxQuery)(void*)GetProcAddress(m, "ffxQuery");
    g_fsr.dispatch = (PfnFfxDispatch)(void*)GetProcAddress(m, "ffxDispatch");
    g_fsr.configure = (PfnFfxConfigure)(void*)GetProcAddress(m, "ffxConfigure");
    if (!g_fsr.create || !g_fsr.destroy || !g_fsr.query || !g_fsr.dispatch || !g_fsr.configure) {
        fprintf(stderr, "[upscaler] FSR: the library has not the FidelityFX API's functions\n");
        FreeLibrary(m);
        return false;
    }
    g_fsr.lib = m;
    return true;
}

void fsr_close()
{
    if (g_fsr.ctx && g_fsr.destroy) g_fsr.destroy(&g_fsr.ctx, nullptr);
    g_fsr.ctx = nullptr;
    g_fsr.at = Sizes();
}

bool fsr_open(ID3D12Device* dev, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, int hdr)
{
    if (!fsr_load()) return false;
    if (g_fsr.ctx && g_fsr.at.same(rw, rh, ow, oh, hdr)) return true;
    fsr_close();
    ffxCreateContextDescUpscale up = {};
    up.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    /* linear colour (limited to 1 unless hdr), depth 0 near to 1 far, motion at the scene's size */
    up.flags = hdr ? FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE : 0;
    up.maxRenderSize.width = rw; up.maxRenderSize.height = rh;
    up.maxUpscaleSize.width = ow; up.maxUpscaleSize.height = oh;
    up.fpMessage = fsr_message;
    ffxCreateContextDescUpscaleVersion ver = {};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    ver.version = FFX_UPSCALER_VERSION;
    ffxCreateBackendDX12Desc be = {};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    be.device = dev;
    up.header.pNext = &ver.header;
    ver.header.pNext = &be.header;
    ffxReturnCode_t rc = g_fsr.create(&g_fsr.ctx, &up.header, nullptr);
    if (rc != FFX_API_RETURN_OK) {
        /* an older library does not know the version description */
        up.header.pNext = &be.header;
        g_fsr.ctx = nullptr;
        rc = g_fsr.create(&g_fsr.ctx, &up.header, nullptr);
    }
    if (rc != FFX_API_RETURN_OK || !g_fsr.ctx) {
        static int said = 0;
        if (!said++) fprintf(stderr, "[upscaler] FSR: no context for %ux%u -> %ux%u (code %u)\n", rw, rh, ow, oh, (unsigned)rc);
        g_fsr.ctx = nullptr;
        return false;
    }
    g_fsr.at.set(rw, rh, ow, oh, hdr);
    ffxQueryGetProviderVersion pv = {};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (g_fsr.query(&g_fsr.ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName)
        snprintf(g_fsr.name, sizeof g_fsr.name, "FSR %s", pv.versionName);
    fprintf(stderr, "[upscaler] %s: %ux%u -> %ux%u%s\n", g_fsr.name, rw, rh, ow, oh, hdr ? ", HDR" : "");
    return true;
}

bool fsr_run(const rsx_up_frame* f)
{
    if (!g_fsr.ctx) return false;
    ffxDispatchDescUpscale d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = f->list;
    d.color = ffxApiGetResourceDX12((ID3D12Resource*)f->color, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.depth = ffxApiGetResourceDX12((ID3D12Resource*)f->depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.motionVectors = ffxApiGetResourceDX12((ID3D12Resource*)f->motion, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.output = ffxApiGetResourceDX12((ID3D12Resource*)f->output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    jitter_signed(f, &d.jitterOffset.x, &d.jitterOffset.y);
    d.motionVectorScale.x = (float)f->render_w;   /* motion is in UV */
    d.motionVectorScale.y = (float)f->render_h;
    d.renderSize.width = f->render_w; d.renderSize.height = f->render_h;
    d.upscaleSize.width = f->out_w; d.upscaleSize.height = f->out_h;
    d.enableSharpening = f->sharpness > 0.0f;
    d.sharpness = f->sharpness;
    d.frameTimeDelta = f->frame_ms > 0.0f ? f->frame_ms : 16.7f;
    d.preExposure = 1.0f;
    d.reset = f->reset != 0;
    d.cameraNear = f->z_near > 0.0f ? f->z_near : 1.0f;
    d.cameraFar = f->z_far > d.cameraNear ? f->z_far : d.cameraNear * 10000.0f;
    d.cameraFovAngleVertical = f->fov_y > 0.0f ? f->fov_y : 1.0f;
    d.viewSpaceToMetersFactor = 0.01f;
    const ffxReturnCode_t rc = g_fsr.dispatch(&g_fsr.ctx, &d.header);
    if (rc != FFX_API_RETURN_OK) {
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[upscaler] FSR: dispatch failed (code %u)\n", (unsigned)rc);
        return false;
    }
    return true;
}

/* ---- FSR frame generation ---------------------------------------------------- */

struct Fg {
    ffxContext swap_ctx = nullptr;   /* the proxy swap chain's */
    ffxContext fg_ctx = nullptr;     /* frame generation's, made at the first frame */
    IDXGISwapChain4* swap = nullptr; /* the proxy (the caller's reference; not counted here) */
    ID3D12Device* dev = nullptr;
    uint32_t dw = 0, dh = 0, fmt = 0;
    int hdr = 0;
    uint64_t frame_id = 0;
    int failed = 0;
} g_fg;

ffxReturnCode_t fg_dispatch(ffxDispatchDescFrameGeneration* params, void* ctx)
{
    return g_fsr.dispatch((ffxContext*)ctx, &params->header);
}

bool fg_context(const rsx_fg_frame* f)
{
    if (g_fg.fg_ctx && g_fg.dw == f->display_w && g_fg.dh == f->display_h && g_fg.fmt == f->format && g_fg.hdr == f->hdr)
        return true;
    if (g_fg.fg_ctx || g_fg.failed) return false;   /* a size is the swap chain's: a new one comes with a new chain */
    ffxCreateContextDescFrameGeneration c = {};
    c.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    c.flags = f->hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0;
    c.displaySize.width = f->display_w; c.displaySize.height = f->display_h;
    c.maxRenderSize.width = f->display_w; c.maxRenderSize.height = f->display_h;
    c.backBufferFormat = ffxApiGetSurfaceFormatDX12((DXGI_FORMAT)f->format);
    ffxCreateContextDescFrameGenerationVersion ver = {};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    ver.version = FFX_FRAMEGENERATION_VERSION;
    ffxCreateBackendDX12Desc be = {};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    be.device = g_fg.dev;
    /* the picture without the interface is handed over in the back buffer's own format */
    ffxCreateContextDescFrameGenerationHudless hud = {};
    hud.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
    hud.hudlessBackBufferFormat = c.backBufferFormat;
    c.header.pNext = &ver.header;
    ver.header.pNext = &be.header;
    be.header.pNext = &hud.header;
    ffxReturnCode_t rc = g_fsr.create(&g_fg.fg_ctx, &c.header, nullptr);
    if (rc != FFX_API_RETURN_OK) {
        c.header.pNext = &be.header;
        g_fg.fg_ctx = nullptr;
        rc = g_fsr.create(&g_fg.fg_ctx, &c.header, nullptr);
    }
    if (rc != FFX_API_RETURN_OK || !g_fg.fg_ctx) {
        fprintf(stderr, "[upscaler] frame generation: no context for a %ux%u window (code %u)\n", f->display_w, f->display_h, (unsigned)rc);
        g_fg.fg_ctx = nullptr;
        g_fg.failed = 1;
        return false;
    }
    g_fg.dw = f->display_w; g_fg.dh = f->display_h; g_fg.fmt = f->format; g_fg.hdr = f->hdr;
    ffxQueryGetProviderVersion pv = {};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    const char* name = "";
    if (g_fsr.query(&g_fg.fg_ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName) name = pv.versionName;
    fprintf(stderr, "[upscaler] FSR frame generation %s: a %ux%u window%s\n", name, f->display_w, f->display_h, f->hdr ? ", HDR" : "");
    return true;
}

/* ---- XeSS -------------------------------------------------------------------- */

struct Xess {
    HMODULE lib = nullptr;
    int tried = 0;
    xess_result_t (*create)(ID3D12Device*, xess_context_handle_t*) = nullptr;
    xess_result_t (*init)(xess_context_handle_t, const xess_d3d12_init_params_t*) = nullptr;
    xess_result_t (*execute)(xess_context_handle_t, ID3D12GraphicsCommandList*, const xess_d3d12_execute_params_t*) = nullptr;
    xess_result_t (*destroy)(xess_context_handle_t) = nullptr;
    xess_result_t (*velocity_scale)(xess_context_handle_t, float, float) = nullptr;
    xess_result_t (*version)(xess_version_t*) = nullptr;
    xess_context_handle_t ctx = nullptr;
    Sizes at;
    char name[64] = "XeSS";
} g_xess;

bool xess_load()
{
    if (g_xess.tried) return g_xess.lib != nullptr;
    g_xess.tried = 1;
    HMODULE m = load_beside(L"libxess.dll");
    if (!m) {
        fprintf(stderr, "[upscaler] XeSS: libxess.dll is not beside the executable\n");
        return false;
    }
    g_xess.create = (decltype(g_xess.create))(void*)GetProcAddress(m, "xessD3D12CreateContext");
    g_xess.init = (decltype(g_xess.init))(void*)GetProcAddress(m, "xessD3D12Init");
    g_xess.execute = (decltype(g_xess.execute))(void*)GetProcAddress(m, "xessD3D12Execute");
    g_xess.destroy = (decltype(g_xess.destroy))(void*)GetProcAddress(m, "xessDestroyContext");
    g_xess.velocity_scale = (decltype(g_xess.velocity_scale))(void*)GetProcAddress(m, "xessSetVelocityScale");
    g_xess.version = (decltype(g_xess.version))(void*)GetProcAddress(m, "xessGetVersion");
    if (!g_xess.create || !g_xess.init || !g_xess.execute || !g_xess.destroy || !g_xess.velocity_scale) {
        fprintf(stderr, "[upscaler] XeSS: the library has not the XeSS functions\n");
        FreeLibrary(m);
        return false;
    }
    g_xess.lib = m;
    xess_version_t v = {};
    if (g_xess.version && g_xess.version(&v) == XESS_RESULT_SUCCESS)
        snprintf(g_xess.name, sizeof g_xess.name, "XeSS %u.%u.%u", v.major, v.minor, v.patch);
    return true;
}

void xess_close()
{
    if (g_xess.ctx && g_xess.destroy) g_xess.destroy(g_xess.ctx);
    g_xess.ctx = nullptr;
    g_xess.at = Sizes();
}

bool xess_open(ID3D12Device* dev, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, int hdr)
{
    if (!xess_load()) return false;
    if (g_xess.ctx && g_xess.at.same(rw, rh, ow, oh, hdr)) return true;
    xess_close();
    xess_result_t r = g_xess.create(dev, &g_xess.ctx);
    if (r < 0 || !g_xess.ctx) {
        static int said = 0;
        if (!said++) fprintf(stderr, "[upscaler] XeSS: no context on this device (code %d)\n", (int)r);
        g_xess.ctx = nullptr;
        return false;
    }
    /* Its named qualities are scale factors; the one nearest the sizes in use. */
    const float ratio = (float)ow / (float)(rw ? rw : 1u);
    xess_d3d12_init_params_t ip = {};
    ip.outputResolution.x = ow; ip.outputResolution.y = oh;
    ip.qualitySetting = ratio < 1.15f ? XESS_QUALITY_SETTING_AA
                      : ratio < 1.40f ? XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS
                      : ratio < 1.60f ? XESS_QUALITY_SETTING_ULTRA_QUALITY
                      : ratio < 1.85f ? XESS_QUALITY_SETTING_QUALITY
                      : ratio < 2.15f ? XESS_QUALITY_SETTING_BALANCED
                      : ratio < 2.65f ? XESS_QUALITY_SETTING_PERFORMANCE
                                      : XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
    ip.initFlags = hdr ? 0u : (uint32_t)XESS_INIT_FLAG_LDR_INPUT_COLOR;   /* colour limited to 1: no tone mapping of its own */
    r = g_xess.init(g_xess.ctx, &ip);
    if (r < 0) {
        static int said = 0;
        if (!said++) fprintf(stderr, "[upscaler] XeSS: init for %ux%u -> %ux%u failed (code %d)\n", rw, rh, ow, oh, (int)r);
        xess_close();
        return false;
    }
    g_xess.velocity_scale(g_xess.ctx, (float)rw, (float)rh);   /* motion is in UV; it wants pixels */
    g_xess.at.set(rw, rh, ow, oh, hdr);
    fprintf(stderr, "[upscaler] %s: %ux%u -> %ux%u%s\n", g_xess.name, rw, rh, ow, oh, hdr ? ", HDR" : "");
    return true;
}

bool xess_run(const rsx_up_frame* f)
{
    if (!g_xess.ctx) return false;
    xess_d3d12_execute_params_t e = {};
    e.pColorTexture = (ID3D12Resource*)f->color;
    e.pVelocityTexture = (ID3D12Resource*)f->motion;
    e.pDepthTexture = (ID3D12Resource*)f->depth;
    e.pOutputTexture = (ID3D12Resource*)f->output;
    jitter_signed(f, &e.jitterOffsetX, &e.jitterOffsetY);
    e.exposureScale = 1.0f;
    e.resetHistory = f->reset ? 1u : 0u;
    e.inputWidth = f->render_w; e.inputHeight = f->render_h;
    const xess_result_t r = g_xess.execute(g_xess.ctx, (ID3D12GraphicsCommandList*)f->list, &e);
    if (r < 0) {
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[upscaler] XeSS: execute failed (code %d)\n", (int)r);
        return false;
    }
    return true;
}

/* ---- DLSS (NGX) --------------------------------------------------------------- */

#ifdef PS3RECOMP_DLSS
struct Dlss {
    int tried = 0, ready = 0;
    ID3D12Device* dev = nullptr;
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* feature = nullptr;
    Sizes at, want;
    char name[64] = "DLSS";
} g_dlss;

bool dlss_load(ID3D12Device* dev)
{
    if (g_dlss.tried) return g_dlss.ready != 0;
    g_dlss.tried = 1;
    const std::wstring dir = exe_dir();
    if (GetFileAttributesW((dir + L"nvngx_dlss.dll").c_str()) == INVALID_FILE_ATTRIBUTES) {
        fprintf(stderr, "[upscaler] DLSS: nvngx_dlss.dll is not beside the executable\n");
        return false;
    }
    /* NGX keeps its logs in a folder it can write: the user's temporary one. */
    wchar_t tmp[MAX_PATH];
    std::wstring data = dir;
    if (GetTempPathW(MAX_PATH, tmp)) { data = std::wstring(tmp) + L"ps3recomp_ngx"; CreateDirectoryW(data.c_str(), nullptr); }
    const wchar_t* paths[1] = { dir.c_str() };
    NVSDK_NGX_FeatureCommonInfo info = {};
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    const char* project = getenv("RSX_DLSS_PROJECT_ID");   /* a GUID of the port's own */
    if (!project || !*project) project = "341d114b-538a-4e62-bb4c-19f7bcb88a88";
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID(project, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", data.c_str(), dev,
                                                           &info, NVSDK_NGX_Version_API);
    if (!NVSDK_NGX_SUCCEED(r)) {
        fprintf(stderr, "[upscaler] DLSS: NGX did not start on this device (0x%08X)\n", (unsigned)r);
        return false;
    }
    g_dlss.dev = dev;
    r = NVSDK_NGX_D3D12_GetCapabilityParameters(&g_dlss.params);
    int available = 0, need_driver = 0;
    if (NVSDK_NGX_SUCCEED(r) && g_dlss.params) {
        NVSDK_NGX_Parameter_GetI(g_dlss.params, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
        NVSDK_NGX_Parameter_GetI(g_dlss.params, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &need_driver);
    }
    if (!available) {
        fprintf(stderr, "[upscaler] DLSS: not available on this GPU%s\n", need_driver ? " (a newer driver is needed)" : "");
        if (g_dlss.params) NVSDK_NGX_D3D12_DestroyParameters(g_dlss.params);
        g_dlss.params = nullptr;
        NVSDK_NGX_D3D12_Shutdown1(dev);
        return false;
    }
    g_dlss.ready = 1;
    return true;
}

void dlss_release_feature()
{
    if (g_dlss.feature) NVSDK_NGX_D3D12_ReleaseFeature(g_dlss.feature);
    g_dlss.feature = nullptr;
    g_dlss.at = Sizes();
}

void dlss_close()
{
    dlss_release_feature();
    if (g_dlss.ready) {
        if (g_dlss.params) NVSDK_NGX_D3D12_DestroyParameters(g_dlss.params);
        g_dlss.params = nullptr;
        NVSDK_NGX_D3D12_Shutdown1(g_dlss.dev);
    }
    g_dlss.ready = 0; g_dlss.tried = 0;
}

bool dlss_open(ID3D12Device* dev, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, int hdr)
{
    if (!dlss_load(dev)) return false;
    if (g_dlss.feature && !g_dlss.at.same(rw, rh, ow, oh, hdr)) dlss_release_feature();
    g_dlss.want.set(rw, rh, ow, oh, hdr);   /* the feature itself is made on the frame's list (dlss_run) */
    return true;
}

bool dlss_run(const rsx_up_frame* f)
{
    if (!g_dlss.ready) return false;
    ID3D12GraphicsCommandList* list = (ID3D12GraphicsCommandList*)f->list;
    if (!g_dlss.feature) {
        const float ratio = (float)f->out_w / (float)(f->render_w ? f->render_w : 1u);
        NVSDK_NGX_DLSS_Create_Params cp = {};
        cp.Feature.InWidth = f->render_w; cp.Feature.InHeight = f->render_h;
        cp.Feature.InTargetWidth = f->out_w; cp.Feature.InTargetHeight = f->out_h;
        cp.Feature.InPerfQualityValue = ratio < 1.15f ? NVSDK_NGX_PerfQuality_Value_DLAA
                                      : ratio < 1.60f ? NVSDK_NGX_PerfQuality_Value_MaxQuality
                                      : ratio < 1.85f ? NVSDK_NGX_PerfQuality_Value_Balanced
                                      : ratio < 2.50f ? NVSDK_NGX_PerfQuality_Value_MaxPerf
                                                      : NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        /* the frame's own 8-bit colour, or linear light past 1 (hdr); motion at the scene's size */
        cp.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                  (g_dlss.want.hdr ? NVSDK_NGX_DLSS_Feature_Flags_IsHDR : 0);
        const NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSS_EXT(list, 1, 1, &g_dlss.feature, g_dlss.params, &cp);
        if (!NVSDK_NGX_SUCCEED(r) || !g_dlss.feature) {
            static int said = 0;
            if (!said++) fprintf(stderr, "[upscaler] DLSS: no feature for %ux%u -> %ux%u (0x%08X)\n",
                                 f->render_w, f->render_h, f->out_w, f->out_h, (unsigned)r);
            g_dlss.feature = nullptr;
            return false;
        }
        g_dlss.at.set(f->render_w, f->render_h, f->out_w, f->out_h, g_dlss.want.hdr);
        fprintf(stderr, "[upscaler] DLSS: %ux%u -> %ux%u%s\n", f->render_w, f->render_h, f->out_w, f->out_h,
                g_dlss.want.hdr ? ", HDR" : "");
    }
    NVSDK_NGX_D3D12_DLSS_Eval_Params e = {};
    e.Feature.pInColor = (ID3D12Resource*)f->color;
    e.Feature.pInOutput = (ID3D12Resource*)f->output;
    e.pInDepth = (ID3D12Resource*)f->depth;
    e.pInMotionVectors = (ID3D12Resource*)f->motion;
    jitter_signed(f, &e.InJitterOffsetX, &e.InJitterOffsetY);
    e.InRenderSubrectDimensions.Width = f->render_w;
    e.InRenderSubrectDimensions.Height = f->render_h;
    e.InReset = f->reset ? 1 : 0;
    e.InMVScaleX = (float)f->render_w;   /* motion is in UV; it wants pixels */
    e.InMVScaleY = (float)f->render_h;
    e.InPreExposure = 1.0f;
    e.InExposureScale = 1.0f;
    e.InFrameTimeDeltaInMsec = f->frame_ms > 0.0f ? f->frame_ms : 16.7f;
    const NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSS_EXT(list, g_dlss.feature, g_dlss.params, &e);
    if (!NVSDK_NGX_SUCCEED(r)) {
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[upscaler] DLSS: evaluate failed (0x%08X)\n", (unsigned)r);
        return false;
    }
    return true;
}
#endif /* PS3RECOMP_DLSS */

}   /* namespace */

extern "C" int rsx_up_needs_idle(int mode, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, int hdr)
{
    switch (mode) {
    case RSX_UPSCALE_FSR3: return g_fsr.ctx && !g_fsr.at.same(rw, rh, ow, oh, hdr);
    case RSX_UPSCALE_XESS: return g_xess.ctx && !g_xess.at.same(rw, rh, ow, oh, hdr);
#ifdef PS3RECOMP_DLSS
    case RSX_UPSCALE_DLSS: return g_dlss.feature && !g_dlss.at.same(rw, rh, ow, oh, hdr);
#endif
    default: return 0;
    }
}

extern "C" int rsx_up_open(int mode, void* device, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, int hdr, uint32_t* flags)
{
    ID3D12Device* dev = (ID3D12Device*)device;
    if (!dev || !rw || !rh || !ow || !oh) return 0;
    uint32_t fl = 0;
    bool ok = false;
    switch (mode) {
    case RSX_UPSCALE_FSR3: ok = fsr_open(dev, rw, rh, ow, oh, hdr); fl = RSX_UP_LINEAR | RSX_UP_SHARPENS; break;
    case RSX_UPSCALE_XESS: ok = xess_open(dev, rw, rh, ow, oh, hdr); fl = RSX_UP_LINEAR; break;
    case RSX_UPSCALE_DLSS:
#ifdef PS3RECOMP_DLSS
        ok = dlss_open(dev, rw, rh, ow, oh, hdr);
#else
        { static int said = 0;
          if (!said++) fprintf(stderr, "[upscaler] DLSS: this build was made without the DLSS SDK\n"); }
#endif
        fl = hdr ? RSX_UP_LINEAR : 0;   /* 8-bit colour as it is, unless it is an HDR picture */
        break;
    default: break;
    }
    if (flags) *flags = fl;
    return ok ? 1 : 0;
}

extern "C" int rsx_up_run(int mode, const rsx_up_frame* f)
{
    if (!f || !f->list || !f->color || !f->depth || !f->motion || !f->output) return 0;
    switch (mode) {
    case RSX_UPSCALE_FSR3: return fsr_run(f) ? 1 : 0;
    case RSX_UPSCALE_XESS: return xess_run(f) ? 1 : 0;
#ifdef PS3RECOMP_DLSS
    case RSX_UPSCALE_DLSS: return dlss_run(f) ? 1 : 0;
#endif
    default: return 0;
    }
}

extern "C" void rsx_up_close(void)
{
    fsr_close();
    xess_close();
#ifdef PS3RECOMP_DLSS
    dlss_close();
#endif
}

extern "C" int rsx_fg_swapchain(void* device, void* queue, void* factory, void* hwnd, const void* desc, void** swapchain)
{
    if (!device || !queue || !factory || !hwnd || !desc || !swapchain) return 0;
    if (!fsr_load()) return 0;
    if (GetFileAttributesW((exe_dir() + L"amd_fidelityfx_framegeneration_dx12.dll").c_str()) == INVALID_FILE_ATTRIBUTES) {
        static int said = 0;
        if (!said++) fprintf(stderr, "[upscaler] frame generation: amd_fidelityfx_framegeneration_dx12.dll is not beside the executable\n");
        return 0;
    }
    if (g_fg.swap_ctx) return 0;   /* one window */
    DXGI_SWAP_CHAIN_DESC1 sd = *(const DXGI_SWAP_CHAIN_DESC1*)desc;
    IDXGISwapChain4* sc = nullptr;
    ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 c = {};
    c.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
    c.swapchain = &sc;
    c.hwnd = (HWND)hwnd;
    c.desc = &sd;
    c.fullscreenDesc = nullptr;
    c.dxgiFactory = (IDXGIFactory*)factory;
    c.gameQueue = (ID3D12CommandQueue*)queue;
    ffxCreateContextDescFrameGenerationSwapChainVersionDX12 ver = {};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
    ver.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
    c.header.pNext = &ver.header;
    ffxReturnCode_t rc = g_fsr.create(&g_fg.swap_ctx, &c.header, nullptr);
    if (rc != FFX_API_RETURN_OK) {
        c.header.pNext = nullptr;
        g_fg.swap_ctx = nullptr;
        sc = nullptr;
        rc = g_fsr.create(&g_fg.swap_ctx, &c.header, nullptr);
    }
    if (rc != FFX_API_RETURN_OK || !g_fg.swap_ctx || !sc) {
        fprintf(stderr, "[upscaler] frame generation: the library made no swap chain (code %u)\n", (unsigned)rc);
        if (g_fg.swap_ctx) g_fsr.destroy(&g_fg.swap_ctx, nullptr);
        g_fg.swap_ctx = nullptr;
        return 0;
    }
    g_fg.swap = sc;
    g_fg.dev = (ID3D12Device*)device;
    g_fg.frame_id = 0;
    g_fg.failed = 0;
    *swapchain = sc;
    return 1;
}

extern "C" int rsx_fg_frame_begin(const rsx_fg_frame* f)
{
    if (!f || !g_fg.swap_ctx || !g_fg.swap) return 0;
    if (!fg_context(f)) return 0;
    const bool on = f->enabled && f->list && f->depth && f->motion;
    ffxConfigureDescFrameGeneration cfg = {};
    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cfg.swapChain = g_fg.swap;
    cfg.presentCallback = nullptr;
    cfg.frameGenerationCallback = fg_dispatch;
    cfg.frameGenerationCallbackUserContext = &g_fg.fg_ctx;
    cfg.frameGenerationEnabled = on;
    if (on && f->hudless)
        cfg.HUDLessColor = ffxApiGetResourceDX12((ID3D12Resource*)f->hudless, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    cfg.allowAsyncWorkloads = false;
    cfg.flags = 0;
    { static int dbg = -1;   /* RSX_FRAMEGEN_DEBUG=1: the library's tear lines and reset marks */
      if (dbg < 0) { const char* e = getenv("RSX_FRAMEGEN_DEBUG"); dbg = e && *e && *e != '0'; }
      if (dbg) cfg.flags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES | FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS; }
    cfg.onlyPresentGenerated = false;
    if (f->rect[2] > 0 && f->rect[3] > 0) {
        cfg.generationRect.left = f->rect[0]; cfg.generationRect.top = f->rect[1];
        cfg.generationRect.width = f->rect[2]; cfg.generationRect.height = f->rect[3];
    } else {
        cfg.generationRect.left = 0; cfg.generationRect.top = 0;
        cfg.generationRect.width = (int32_t)f->display_w; cfg.generationRect.height = (int32_t)f->display_h;
    }
    cfg.frameID = g_fg.frame_id;
    ffxReturnCode_t rc = g_fsr.configure(&g_fg.fg_ctx, &cfg.header);
    if (rc != FFX_API_RETURN_OK) {
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[upscaler] frame generation: configure failed (code %u)\n", (unsigned)rc);
        g_fg.frame_id++;
        return 0;
    }
    if (on) {
        ffxDispatchDescFrameGenerationPrepareV2 p = {};
        p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        p.frameID = g_fg.frame_id;
        p.flags = cfg.flags;
        p.commandList = f->list;
        p.renderSize.width = f->render_w; p.renderSize.height = f->render_h;
        p.jitterOffset.x = f->jitter_x; p.jitterOffset.y = f->jitter_y;
        p.motionVectorScale.x = (float)f->render_w; p.motionVectorScale.y = (float)f->render_h;
        p.frameTimeDelta = f->frame_ms > 0.0f ? f->frame_ms : 16.7f;
        p.reset = f->reset != 0;
        p.cameraNear = f->z_near > 0.0f ? f->z_near : 1.0f;
        p.cameraFar = f->z_far > p.cameraNear ? f->z_far : p.cameraNear * 10000.0f;
        p.cameraFovAngleVertical = f->fov_y > 0.0f ? f->fov_y : 1.0f;
        p.viewSpaceToMetersFactor = 0.01f;
        p.depth = ffxApiGetResourceDX12((ID3D12Resource*)f->depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        p.motionVectors = ffxApiGetResourceDX12((ID3D12Resource*)f->motion, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        for (int i = 0; i < 3; i++) {
            p.cameraPosition[i] = f->cam_pos[i]; p.cameraUp[i] = f->cam_up[i];
            p.cameraRight[i] = f->cam_right[i]; p.cameraForward[i] = f->cam_fwd[i];
        }
        rc = g_fsr.dispatch(&g_fg.fg_ctx, &p.header);
        if (rc != FFX_API_RETURN_OK) {
            static int n = 0;
            if (n < 4 && ++n) fprintf(stderr, "[upscaler] frame generation: prepare failed (code %u)\n", (unsigned)rc);
        }
    }
    g_fg.frame_id++;
    return 1;
}

extern "C" void rsx_fg_close(void)
{
    if (g_fg.fg_ctx && g_fsr.destroy) g_fsr.destroy(&g_fg.fg_ctx, nullptr);
    g_fg.fg_ctx = nullptr;
    if (g_fg.swap_ctx && g_fsr.destroy) g_fsr.destroy(&g_fg.swap_ctx, nullptr);
    g_fg.swap_ctx = nullptr;
    g_fg.swap = nullptr;
    g_fg.dw = g_fg.dh = g_fg.fmt = 0;
}

extern "C" const char* rsx_up_name(int mode)
{
    switch (mode) {
    case RSX_UPSCALE_FSR3: return g_fsr.name;
    case RSX_UPSCALE_XESS: return g_xess.name;
    case RSX_UPSCALE_DLSS:
#ifdef PS3RECOMP_DLSS
        return g_dlss.name;
#else
        return "DLSS";
#endif
    default: return "";
    }
}

#endif /* _WIN32 */
