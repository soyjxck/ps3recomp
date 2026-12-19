/* Windows Vulkan temporal effects. AMD dispatch adapted from TotK Recomp
 * runtime/vk_fg.cpp (a08476d1, MIT) and Savage Wind (bf6146c1, MIT).
 * See third_party/fidelityfx_vk for the licenses. The engine owns every
 * submission, swapchain image and barrier outside each dispatch. */
namespace {
#ifdef PS3RECOMP_DLSS
struct {
    NVSDK_NGX_Parameter *params;
    NVSDK_NGX_Handle *feature;
    bool started, failed;
    uint32_t w,h,ow,oh;
    uint64_t fence;
} N;

void dlss_destroy()
{
    if (N.feature) NVSDK_NGX_VULKAN_ReleaseFeature(N.feature);
    if (N.params) NVSDK_NGX_VULKAN_DestroyParameters(N.params);
    if (N.started) NVSDK_NGX_VULKAN_Shutdown1(F.dev.device);
    N = {};
}

static void NVSDK_CONV ngx_message(const char* msg, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
{
    fprintf(stderr,"[NGX] %s\n",msg);
}

bool dlss_run(const rsx_vk_fsr3_frame* f)
{
    if (!N.started) {
        VkPhysicalDeviceProperties props = {};
        V.properties(F.dev.physical, &props);
        if (props.vendorID != 0x10de) return false;
        wchar_t exe[MAX_PATH], tmp[MAX_PATH];
        DWORD size = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (!size || size >= MAX_PATH || !wcsrchr(exe, L'\\')) return false;
        *wcsrchr(exe, L'\\') = 0;
        size = GetTempPathW(MAX_PATH, tmp);
        if (!size || size >= MAX_PATH) return false;
        const wchar_t* paths[] = {exe};
        NVSDK_NGX_FeatureCommonInfo info = {};
        info.PathListInfo.Path = paths;
        info.PathListInfo.Length = 1;
        if (knob("RSX_DLSS_DEBUG")) info.LoggingInfo.LoggingCallback=ngx_message;
        const char* project = getenv("RSX_DLSS_PROJECT_ID");
        if (!project || !*project) project = "341d114b-538a-4e62-bb4c-19f7bcb88a88";
        auto r = NVSDK_NGX_VULKAN_Init_with_ProjectID(project, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
                   tmp, F.dev.instance, F.dev.physical, F.dev.device, F.dev.get_instance_proc, V.get_device_proc, &info);
        if (!NVSDK_NGX_SUCCEED(r)) {
            fprintf(stderr,"[RSX vulkan] NGX initialization failed (%#x)\n",(unsigned)r);
            return false;
        }
        N.started = true;
        int available = 0;
        if (!NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&N.params)) || !N.params) return false;
        NVSDK_NGX_Parameter_GetI(N.params, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
        if (!available) {
            int need=0, code=0;
            NVSDK_NGX_Parameter_GetI(N.params,NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver,&need);
            NVSDK_NGX_Parameter_GetI(N.params,NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult,&code);
            fprintf(stderr,"[RSX vulkan] DLSS unavailable (driver update %d, result %#x)\n",need,code);
            return false;
        }
    }
    bool fresh = !N.feature || N.w != f->w || N.h != f->h || N.ow != f->ow || N.oh != f->oh;
    if (fresh) {
        if (N.feature) {
            if (N.fence >= f->fence || !F.dev.fence_wait(N.fence)) return false;
            NVSDK_NGX_VULKAN_ReleaseFeature(N.feature);
            N.feature = nullptr;
        }
        const float ratio = (float)f->ow/f->w;
        NVSDK_NGX_DLSS_Create_Params cp = {};
        cp.Feature.InWidth = f->w; cp.Feature.InHeight = f->h;
        cp.Feature.InTargetWidth = f->ow; cp.Feature.InTargetHeight = f->oh;
        cp.Feature.InPerfQualityValue = ratio < 1.15f ? NVSDK_NGX_PerfQuality_Value_DLAA
                                      : ratio < 1.60f ? NVSDK_NGX_PerfQuality_Value_MaxQuality
                                      : ratio < 1.85f ? NVSDK_NGX_PerfQuality_Value_Balanced
                                      : ratio < 2.50f ? NVSDK_NGX_PerfQuality_Value_MaxPerf
                                                      : NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        /* the frame's own 8-bit colour, or linear light past 1 (hdr); motion at the scene's size */
        cp.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                  (NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure);
        /* RSX_DLSS_PRESET: the model, for every quality level -- k (the
         * transformer), m or l (its second generation, NVIDIA's own picks
         * for Performance and Ultra Performance), j, or e (the older CNN,
         * lighter on an RTX 20 or 30; NVIDIA has it deprecated). Unset:
         * NVIDIA's choice for each level, which a driver update may change. */
        {
            static int preset = -1;
            if (preset < 0) {
                const char* e = getenv("RSX_DLSS_PRESET");
                const char c = e && *e ? (char)(e[0] | 0x20) : 0;
                preset = c == 'k' ? NVSDK_NGX_DLSS_Hint_Render_Preset_K
                       : c == 'm' ? NVSDK_NGX_DLSS_Hint_Render_Preset_M
                       : c == 'l' ? NVSDK_NGX_DLSS_Hint_Render_Preset_L
                       : c == 'j' ? NVSDK_NGX_DLSS_Hint_Render_Preset_J
                       : c == 'e' ? NVSDK_NGX_DLSS_Hint_Render_Preset_E
                                  : NVSDK_NGX_DLSS_Hint_Render_Preset_Default;
                if (preset != NVSDK_NGX_DLSS_Hint_Render_Preset_Default)
                    fprintf(stderr, "[upscaler] DLSS: preset %c (RSX_DLSS_PRESET)\n", c - 0x20);
            }
            const char* const hints[] = { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
                                          NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,
                                          NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                                          NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
                                          NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                                          NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance };
            for (const char* h : hints) NVSDK_NGX_Parameter_SetUI(N.params, h, (unsigned)preset);
        }

        const auto result = NGX_VULKAN_CREATE_DLSS_EXT(f->cb, 1, 1, &N.feature, N.params, &cp);
        if (!NVSDK_NGX_SUCCEED(result) || !N.feature) {
            fprintf(stderr,"[RSX vulkan] DLSS create failed (%#x)\n",(unsigned)result);
            return false;
        }
        N.w=f->w; N.h=f->h; N.ow=f->ow; N.oh=f->oh;
    }
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    auto c = NVSDK_NGX_Create_ImageView_Resource_VK(f->color_view,f->color,range,VK_FORMAT_R16G16B16A16_SFLOAT,f->w,f->h,false);
    auto d = NVSDK_NGX_Create_ImageView_Resource_VK(f->depth_view,f->depth,range,VK_FORMAT_R32_SFLOAT,f->w,f->h,false);
    auto m = NVSDK_NGX_Create_ImageView_Resource_VK(f->motion_view,f->motion,range,VK_FORMAT_R16G16_SFLOAT,f->w,f->h,false);
    auto o = NVSDK_NGX_Create_ImageView_Resource_VK(f->out_view,f->out,range,VK_FORMAT_R16G16B16A16_SFLOAT,f->ow,f->oh,true);
    NVSDK_NGX_VK_DLSS_Eval_Params e = {};
    e.Feature.pInColor = &c;
    e.Feature.pInOutput = &o;
    e.pInDepth = &d;
    e.pInMotionVectors = &m;
    e.InJitterOffsetX=f->jx; e.InJitterOffsetY=f->jy;
    e.InRenderSubrectDimensions.Width = f->w;
    e.InRenderSubrectDimensions.Height = f->h;
    e.InReset = (fresh || f->reset) ? 1 : 0;
    e.InMVScaleX = (float)f->w;   /* motion is in UV; it wants pixels */
    e.InMVScaleY = (float)f->h;
    e.InPreExposure = 1.0f;
    e.InExposureScale = 1.0f;
    e.InFrameTimeDeltaInMsec = f->dt_ms > 0.0f ? f->dt_ms : 16.7f;
    N.fence=f->fence;
    const auto result = NGX_VULKAN_EVALUATE_DLSS_EXT(f->cb, N.feature, N.params, &e);
    if (!NVSDK_NGX_SUCCEED(result)) {
        fprintf(stderr,"[RSX vulkan] DLSS dispatch failed (%#x)\n",(unsigned)result);
        return false;
    }
    if (fresh) fprintf(stderr,"[RSX vulkan] %s dispatch recorded %ux%u -> %ux%u\n",
                       N.w == N.ow ? "DLAA" : "DLSS",N.w,N.h,N.ow,N.oh);
    return true;
}
#endif

enum { R_OF_VECTOR, R_OF_SCD, R_DILATED_DEPTH, R_DILATED_MV = R_DILATED_DEPTH+2, R_PREV_DEPTH = R_DILATED_MV+2, R_COUNT=R_PREV_DEPTH+2 };
struct Generation {
    FfxInterface shared, fi_if;
    void *scratch_shared, *scratch_fi;
    uint32_t shared_id;
    FfxOpticalflowContext of;
    FfxFrameInterpolationContext fi;
    FfxResourceInternal res[R_COUNT];
    uint32_t allocated, toggle, rw, rh, w, h;
    uint64_t frame_id, ring[FFX_MAX_QUEUED_FRAMES], last;
    bool has_shared, has_of, live, failed, reset, ready, history;
    float near_m, far_m, fov_y, dt_ms;
};
Generation g;
void fg_destroy()
{
    while (g.allocated) g.shared.fpDestroyResource(&g.shared,g.res[--g.allocated],g.shared_id);
    if (g.live) ffxFrameInterpolationContextDestroy(&g.fi);
    if (g.has_of) ffxOpticalflowContextDestroy(&g.of);
    if (g.has_shared) g.shared.fpDestroyBackendContext(&g.shared,g.shared_id);
    scratch_free(g.scratch_shared);
    scratch_free(g.scratch_fi);
    memset(&g,0,sizeof(g));
}

bool make_backend(FfxInterface* iface, void** scratch, unsigned contexts)
{
    size_t n=(ffxGetScratchMemorySizeVK(F.dev.physical,contexts)+255)&~(size_t)255;
    VkDeviceContext dc={F.dev.device,F.dev.physical,device_proc};
    *scratch=scratch_alloc(n);
    return *scratch && ffxGetInterfaceVK(iface,ffxGetDeviceVK(&dc),*scratch,n,contexts)==FFX_OK;
}

bool fg_create(const rsx_vk_fsr3_frame* f)
{
    if (!F.dev.wave || !make_backend(&g.shared,&g.scratch_shared,1) ||
        !make_backend(&g.fi_if,&g.scratch_fi,2)) return false;
#define FG_TRY(x) do { if ((x)!=FFX_OK) return false; } while(0)
    FG_TRY(g.shared.fpCreateBackendContext(&g.shared,FFX_EFFECT_SHAREDAPIBACKEND,nullptr,&g.shared_id));
    g.has_shared=true;
    g.w=f->ow; g.h=f->oh;
    FfxOpticalflowContextDescription od={};
    od.backendInterface=g.fi_if;
    od.resolution={g.w,g.h};
    FG_TRY(ffxOpticalflowContextCreate(&g.of,&od));
    g.has_of=true;
    FfxFrameInterpolationContextDescription fd={};
    fd.backendInterface=g.fi_if;
    fd.maxRenderSize=fd.displaySize={g.w,g.h};
    fd.backBufferFormat=fd.previousInterpolationSourceFormat=FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    FG_TRY(ffxFrameInterpolationContextCreate(&g.fi,&fd));
    g.live=true;
    FfxOpticalflowSharedResourceDescriptions ord={};
    FG_TRY(ffxOpticalflowGetSharedResourceDescriptions(&g.of,&ord));
    FfxFrameInterpolationSharedResourceDescriptions fi={};
    FG_TRY(ffxFrameInterpolationGetSharedResourceDescriptions(&g.fi,&fi));
    const FfxCreateResourceDescription* desc[R_COUNT]={&ord.opticalFlowVector,&ord.opticalFlowSCD,
        &fi.dilatedDepth,&fi.dilatedDepth,&fi.dilatedMotionVectors,&fi.dilatedMotionVectors,
        &fi.reconstructedPrevNearestDepth,&fi.reconstructedPrevNearestDepth};
    for (;g.allocated<R_COUNT;g.allocated++)
        FG_TRY(g.shared.fpCreateResource(&g.shared,desc[g.allocated],g.shared_id,&g.res[g.allocated]));
#undef FG_TRY
    return true;
}

static FfxResource shared(int i) { return g.shared.fpGetResource(&g.shared,g.res[i]); }

void fg_prepare(const rsx_vk_fsr3_frame* f)
{
    if (g.failed || g.ready) return;
    if (g.live && (f->ow!=g.w || f->oh!=g.h)) {
        if (g.last>=f->fence || !F.dev.fence_wait(g.last)) return;
        fg_destroy();
    }
    if (!g.live && !fg_create(f)) {
        log_line("FSR frame generation unavailable (context creation)");
        fg_destroy();
        g.failed=true;
        return;
    }
    uint64_t back=g.ring[(g.frame_id+1)%FFX_MAX_QUEUED_FRAMES];
    if (back && (back>=f->fence || !F.dev.fence_wait(back))) return;
    g.reset = f->reset || !g.history || g.rw!=f->w || g.rh!=f->h;
    g.near_m=f->z_near>0 ? f->z_near*.01f : .01f;
    g.far_m=f->z_far*.01f>g.near_m ? f->z_far*.01f : g.near_m*10000;
    g.fov_y=f->fov_y>0 ? f->fov_y : 1;
    g.dt_ms=f->dt_ms>0 ? f->dt_ms : 16.7f;
    g.last=f->fence;
    g.rw = f->w, g.rh = f->h;
    g.toggle ^= 1;
    FfxFrameInterpolationPrepareDescription pd = {};
    pd.commandList = ffxGetCommandListVK(f->cb);
    pd.renderSize = {f->w, f->h};
    // the vectors are last frame's window position minus this frame's in scene pixels, y down: the SDK's convention
    // at a scale of one (its constant divides by the render size)
    pd.motionVectorScale = {(float)f->w, (float)f->h};
    pd.jitterOffset = {f->jx, f->jy};
    pd.frameTimeDelta = g.dt_ms;
    pd.cameraNear = g.near_m;
    pd.cameraFar = g.far_m;
    pd.viewSpaceToMetersFactor = 1;
    pd.cameraFovAngleVertical = g.fov_y;
    pd.depth = res(f->depth, VK_FORMAT_R32_SFLOAT, f->w, f->h, false, L"FG_Depth");
    pd.motionVectors = res(f->motion, VK_FORMAT_R16G16_SFLOAT, f->w, f->h, false, L"FG_MotionVectors");
    pd.frameID = ++g.frame_id;
    pd.dilatedDepth = shared(R_DILATED_DEPTH + g.toggle);
    pd.dilatedMotionVectors = shared(R_DILATED_MV + g.toggle);
    pd.reconstructedPrevDepth = shared(R_PREV_DEPTH + g.toggle);

    g.ring[(g.frame_id-1)%FFX_MAX_QUEUED_FRAMES]=f->fence;
    if (ffxFrameInterpolationPrepare(&g.fi,&pd)!=FFX_OK) {
        log_line("frame interpolation prepare failed");
        g.failed=true;
        return;
    }
    g.ready=true;
}
} // namespace

extern "C" void rsx_vk_interpolation_gap(void) { g.ready=g.history=false; }

extern "C" int rsx_vk_interpolate(VkCommandBuffer cb, VkImage cur, VkImage hl, VkImage out,
                                   uint32_t w, uint32_t h, uint64_t fence)
{
    if (!g.ready || g.w!=w || g.h!=h) { rsx_vk_interpolation_gap(); return 0; }
    g.ready=false;
    g.ring[(g.frame_id-1)%FFX_MAX_QUEUED_FRAMES]=g.last=fence;
    constexpr auto tf=FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    constexpr auto wf=VK_FORMAT_R8G8B8A8_UNORM;
    FfxCommandList cl=ffxGetCommandListVK(cb);
    FfxResource hud_less = res(hl, wf, w, h, false, L"FG_HudlessColor");
    FfxOpticalflowDispatchDescription od = {};
    od.commandList = cl;
    od.color = hud_less;
    od.reset = g.reset;
    od.backbufferTransferFunction = tf;

    od.opticalFlowVector = shared(R_OF_VECTOR);
    od.opticalFlowSCD = shared(R_OF_SCD);
    FfxErrorCode e = ffxOpticalflowContextDispatch(&g.of, &od);
    if (e == FFX_OK) {
        FfxFrameInterpolationDispatchDescription dd = {};
        dd.flags = knob("RSX_FRAMEGEN_DEBUG") ? FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_VIEW : 0;
        dd.commandList = cl;
        dd.displaySize = {w, h};
        dd.renderSize = {g.rw, g.rh};
        dd.currentBackBuffer = res(cur, wf, w, h, false, L"FG_Color");
        dd.currentBackBuffer_HUDLess = hud_less;
        dd.output = res(out, wf, w, h, true, L"FG_Output");
        dd.interpolationRect = {0, 0, (int)w, (int)h};
        dd.opticalFlowVector = shared(R_OF_VECTOR);
        dd.opticalFlowSceneChangeDetection = shared(R_OF_SCD);
        dd.opticalFlowBufferSize = {w / 8, h / 8};  // (unused by the shaders: the SDK's provider leaves it too)
        dd.opticalFlowScale = {1.0f / w, 1.0f / h};
        dd.opticalFlowBlockSize = 8;
        dd.cameraNear = g.near_m;
        dd.cameraFar = g.far_m;
        dd.cameraFovAngleVertical = g.fov_y;
        dd.viewSpaceToMetersFactor = 1;
        dd.frameTimeDelta = g.dt_ms;
        dd.reset = g.reset;
        dd.backBufferTransferFunction = tf;
        dd.minMaxLuminance[0] = 0;
        dd.minMaxLuminance[1] = 1.0f;
        dd.frameID = g.frame_id;
        dd.dilatedDepth = shared(R_DILATED_DEPTH + g.toggle);
        dd.dilatedMotionVectors = shared(R_DILATED_MV + g.toggle);
        dd.reconstructedPrevDepth = shared(R_PREV_DEPTH + g.toggle);
        e = ffxFrameInterpolationDispatch(&g.fi, &dd);
    }

    if (e!=FFX_OK) {
        fprintf(stderr,"[RSX vulkan] frame generation dispatch failed (%#x)\n",(unsigned)e);
        g.failed=true;
        return 0;
    }
    g.history=true;
    return !g.reset;
}
