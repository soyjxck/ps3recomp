/* ps3recomp - Vulkan backend: own-target snapshots without copying the target.
 * Included by rsx_vulkan_encode.inc (one translation unit).
 *
 * A draw that samples the colour target it draws into samples a snapshot of
 * it (eng_color_snapshot), refreshed at that point of the stream. Copied
 * whole each time, that is most of the GPU's frame where a title asks for
 * hundreds (Drakengard 3's Chapter 5 bosses: 200 to 560).
 *
 * Between two refreshes the target changes only where the draws into it in
 * between wrote, and those are recorded: the D3D12 engine draws each of them
 * again with a pixel shader that copies the target's pixel (its
 * eng_encode_copy_draw). Here the two images change places as well. At a
 * refresh the target's image becomes the snapshot's -- it holds just what
 * the snapshot has to -- and the old snapshot becomes the target, behind only
 * by those draws: they are drawn again into it, each pixel copied from the
 * new snapshot, at the start of the pass the title's next draw goes on with.
 * So a refresh is one barrier and one pass, where a copy draw into the
 * snapshot takes the target out of its pass and back.
 *
 * The copy is exact: each copied pixel is the target's own, and the pixels
 * copied are at least those the draws could have written -- same vertex
 * program and geometry, viewport and scissor, no culling, depth test or
 * discard, and every pixel a triangle touches (conservative rasterization),
 * which leaves room for a driver that computes a position a last bit apart
 * in the two pipelines. More pixels than needed are copies of pixels that are
 * equal already.
 *
 * With MSAA the pass resolves the whole twin into the target's image as it
 * ends, so the old snapshot's image needs nothing drawn: the images change
 * places and the pass goes on.
 *
 * Copied whole, as before: the first refresh of a submit, after anything but
 * such a draw wrote the target (a clear, an upload, a resolve, a draw with it
 * as a second attachment), after more than ENG_SY_DRAWS draws, after points,
 * lines or a draw with a vertex texture, and while a copy pipeline is being
 * built (on a thread of its own; in place with RSX_ASYNC_SHADERS=0).
 *
 * RSX_SNAP_INCR=0 (as the D3D12 engine's): copied whole always. 1, the
 * default: as above, where the driver has conservative rasterization (else
 * with MSAA only). 2: also where it has not. Off with the scene-feedback
 * switches that look at vertices. On a games console the default is 0: no
 * console's driver has been seen to draw it right yet. */

int g_vk_snap_incr = -1;   /* a host's in-run A/B flips it (main.cpp's DOD3_AB on Windows does the D3D12 one) */
static int eng_snap_incr(void)
{
    if (g_vk_snap_incr < 0) {
        const char* e = getenv("RSX_SNAP_INCR");
#ifdef PS3RECOMP_HOST_CONSOLE
        const int usual = 0;
#else
        const int usual = 1;
#endif
        g_vk_snap_incr = e && *e ? atoi(e) : usual;
        if (g_vk_snap_incr < 0) g_vk_snap_incr = usual;
    }
    return eng_stage_cpu_copy_enabled() ? 0 : g_vk_snap_incr;
}

/* ---- the copy pipelines ---------------------------------------------------------------
 * One for each vertex program, vertex layout and target format met: a title's
 * pipelines share them. */

enum { CP_ASKED = 1, CP_READY, CP_FAILED };
typedef struct { VkShaderModule vs; u32 stride, nattr; VkFormat fmt; VkPipeline pso; u32 state; } EngCopyPso;
#define ENG_COPY_PSOS 512u
static EngCopyPso s_cp[ENG_COPY_PSOS]; static u32 s_cp_n, s_cp_built;
static SRWLOCK s_cp_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_cp_cond = CONDITION_VARIABLE_INIT;
static HANDLE s_cp_thread; static int s_cp_quit;
static VkShaderModule s_cp_fs;
static const char kSnapCopyPS[] =
    "Texture2D<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_Position) : SV_Target0 { return src.Load(int3((int2)pos.xy, 0)); }\n";

static void eng_copy_pso_build(EngCopyPso* c)
{
    EngPipeline p; memset(&p, 0, sizeof p);
    p.vs = c->vs; p.nattr = c->nattr; p.stride = c->stride; p.rt_count = 1; p.rt_fmt = c->fmt;
    p.rs.color_mask = 0xFFFFFFFFu;
    p.conservative = s_has_conservative;
    c->pso = s_cp_fs ? eng_build_pso(&p, 2, s_cp_fs, VK_SAMPLE_COUNT_1_BIT, 0) : VK_NULL_HANDLE;
    __atomic_store_n(&c->state, c->pso ? CP_READY : CP_FAILED, __ATOMIC_RELEASE);
}
static DWORD WINAPI eng_copy_pso_main(LPVOID arg)
{
    (void)arg;
    AcquireSRWLockExclusive(&s_cp_lock);
    for (;;) {
        while (!s_cp_quit && s_cp_built == s_cp_n) SleepConditionVariableSRW(&s_cp_cond, &s_cp_lock, INFINITE, 0);
        if (s_cp_quit) break;
        EngCopyPso* c = &s_cp[s_cp_built++];
        ReleaseSRWLockExclusive(&s_cp_lock);
        eng_copy_pso_build(c);
        AcquireSRWLockExclusive(&s_cp_lock);
    }
    ReleaseSRWLockExclusive(&s_cp_lock);
    return 0;
}
/* The encoder's. 0 while there is none. */
static VkPipeline eng_copy_pso(u32 pipeline, rsx_topology topology, VkFormat fmt)
{
    if (!pipeline || pipeline > __atomic_load_n(&s_pipe_count, __ATOMIC_RELAXED) || topo_class(topology) != 2) return VK_NULL_HANDLE;
    EngPipeline* p = &s_pipe[pipeline - 1];
    u32 at = p->copy_slot;
    if (!at || s_cp[at - 1].fmt != fmt) {
        for (at = 0; at < s_cp_n; at++)
            if (s_cp[at].vs == p->vs && s_cp[at].stride == p->stride && s_cp[at].nattr == p->nattr && s_cp[at].fmt == fmt) break;
        if (at == s_cp_n) {
            if (!p->vs || s_cp_n >= ENG_COPY_PSOS) return VK_NULL_HANDLE;
            EngCopyPso* c = &s_cp[at];
            memset(c, 0, sizeof *c);
            c->vs = p->vs; c->stride = p->stride; c->nattr = p->nattr; c->fmt = fmt; c->state = CP_ASKED;
            if (!s_cp_fs) s_cp_fs = eng_module(kSnapCopyPS, RSX_SPV_STAGE_FRAGMENT, "snapshot copy");
            static int async = -1;
            if (async < 0) { const char* e = getenv("RSX_ASYNC_SHADERS"); async = !(e && e[0] == '0'); }
            if (async && !s_cp_thread) {
                s_cp_thread = CreateThread(NULL, 4u << 20, eng_copy_pso_main, NULL, 0, NULL);
                if (!s_cp_thread) async = 0;
            }
            if (!async) { eng_copy_pso_build(c); s_cp_built++; }
            AcquireSRWLockExclusive(&s_cp_lock);
            s_cp_n++;
            ReleaseSRWLockExclusive(&s_cp_lock);
            WakeConditionVariable(&s_cp_cond);
        }
        p->copy_slot = (u16)++at;
    }
    const EngCopyPso* c = &s_cp[at - 1];
    return __atomic_load_n(&c->state, __ATOMIC_ACQUIRE) == CP_READY ? c->pso : VK_NULL_HANDLE;
}
static void eng_copy_psos_stop(void)
{
    if (!s_cp_thread) return;
    AcquireSRWLockExclusive(&s_cp_lock);
    s_cp_quit = 1;
    ReleaseSRWLockExclusive(&s_cp_lock);
    WakeConditionVariable(&s_cp_cond);
    WaitForSingleObject(s_cp_thread, INFINITE);
    CloseHandle(s_cp_thread);
    s_cp_thread = NULL; s_cp_quit = 0;
}
static void eng_copy_psos_free(void)   /* the device idle, the thread stopped */
{
    for (u32 i = 0; i < s_cp_n; i++) if (s_cp[i].pso) vkDestroyPipeline(s_dev, s_cp[i].pso, NULL);
    s_cp_n = s_cp_built = 0;
    s_cp_fs = VK_NULL_HANDLE;              /* a module of the table's */
}

/* ---- what the targets' snapshots are behind by ------------------------------------------ */

/* Per target with a snapshot, in the submit being encoded: whether the two
 * were equal once, and the draws into the target since (records of it). */
enum { ENG_SY_MAX = 8, ENG_SY_DRAWS = 16 };
static struct { u32 surf, snap, n; int valid; u32 idx[ENG_SY_DRAWS]; } s_sy[ENG_SY_MAX];
static u32 s_sy_n;

static void eng_sy_begin(void) { s_sy_n = 0; }
/* A record about to be encoded: what it writes. */
static void eng_sy_note(const EngRecord* r, u32 i)
{
    for (u32 k = 0; k < s_sy_n; k++) {
        if (!s_sy[k].valid) continue;
        const u32 T = s_sy[k].surf, S = s_sy[k].snap;
        switch (r->kind) {
        case ENG_REC_DRAW:
            for (u32 a = 0; a < r->nrt && a < RSX_BE_MAX_COLOR_TARGETS; a++) {
                if (r->rt[a] == S) s_sy[k].valid = 0;
                if (r->rt[a] != T) continue;
                if (a == 0 && s_sy[k].n < ENG_SY_DRAWS) s_sy[k].idx[s_sy[k].n++] = i;
                else s_sy[k].valid = 0;
            }
            break;
        case ENG_REC_CLEAR_COLOR:
            if (r->rt[0] == T || r->rt[0] == S) s_sy[k].valid = 0;
            break;
        case ENG_REC_COLOR_COPY:
            if (r->resolve_dst == T || (r->resolve_dst == S && r->depth != T)) s_sy[k].valid = 0;
            break;
        case ENG_REC_DEPTH_RESOLVE:
            if (r->resolve_dst == T || r->resolve_dst == S) s_sy[k].valid = 0;
            break;
        case ENG_REC_UPLOAD:
            if (r->depth == T || r->depth == S) s_sy[k].valid = 0;
            break;
        case ENG_REC_RES_TO_OUT:   /* ("two sizes": write a display buffer's frame-size image) */
        case ENG_REC_UPSCALE:
            if (r->resolve_dst == T || r->resolve_dst == S) s_sy[k].valid = 0;
            break;
        default:
            break;
        }
    }
}
/* Can the target and its snapshot change images with each other? They are
 * made with one use (eng_color_target_create, eng_color_snapshot). */
static int eng_snap_pair(const EngObj* t, const EngObj* s)
{
    return t && s && t != s && t->kind == OBJ_COLOR && s->kind == OBJ_SNAPSHOT && t->img && s->img &&
           t->w == s->w && t->h == s->h && t->fmt == s->fmt && t->mips == 1 && s->mips == 1 &&
           t->faces == 1 && s->faces == 1 && t->view && t->att && s->view && s->att;
}
/* The snapshot was copied whole. */
static void eng_sy_whole(const EngRecord* r)
{
    u32 k = 0;
    while (k < s_sy_n && s_sy[k].surf != r->depth) k++;
    if (k == ENG_SY_MAX || !eng_snap_incr()) return;
    if (k == s_sy_n) s_sy_n++;
    s_sy[k].surf = r->depth; s_sy[k].snap = r->resolve_dst; s_sy[k].n = 0;
    s_sy[k].valid = eng_snap_pair(eng_obj(r->depth), eng_obj(r->resolve_dst));
}

/* ---- the swap -------------------------------------------------------------------------- */

/* The two change images: all that is of the image and not of what it is for. */
static void eng_images_swap(EngObj* a, EngObj* b)
{
#define SWAP(T, f) do { const T x_ = a->f; a->f = b->f; b->f = x_; } while (0)
    const VkImage img = a->img;
    __atomic_store_n(&a->img, b->img, __ATOMIC_RELAXED);
    __atomic_store_n(&b->img, img, __ATOMIC_RELAXED);
    SWAP(MemAlloc, mem); SWAP(VkImageView, view); SWAP(VkImageView, att);
    SWAP(u32, vid); SWAP(u32, iid); SWAP(VkImageLayout, layout);
#undef SWAP
}

/* A recorded draw's geometry again, each pixel copied from `from`, in the
 * open pass. 0: could not be. */
static int eng_copy_draw(const EngRecord* r, const EngPassOf* p, const EngObj* from)
{
    EngDrawBuffers b;
    const VkPipeline pso = eng_copy_pso(r->pipeline, r->topology, from->fmt);
    const EngStage* vs_st = r->vs_cb_bytes ? eng_stage_at(r->vs_cb_off) : NULL;
    if (!pso || !eng_draw_buffers(r, &b)) return 0;
    EngSetKey k; memset(&k, 0, sizeof k);
    VkImageView view[20];
    k.vid[0] = from->vid; view[0] = from->view;
    k.vs_id = vs_st ? vs_st->id : 0u;
    const VkDescriptorSet set = eng_set_get(&k, key_mix(0x8A1D3F6B5C7E9021ull, ((u64)k.vs_id << 32) | k.vid[0]), view);
    if (!set) return 0;
    st_pipeline(pso);
    st_topology(topo_vk(r->topology));
    VkViewport vp; VkRect2D sc;
    eng_vp_sc(r, p->scaled, p->tw, p->th, &vp, &sc);
    st_viewport(&vp, &sc, r->stencil_ref);
    st_depth_bias(0.0f, 0.0f);   /* the copy pipeline lists the dynamic bias and does not use it */
    st_eds_default();
    st_set(set, vs_st ? r->vs_cb_off - vs_st->base : 0u, 0u);
    s_st.has_bind = 0;
    st_vertices(b.vbuf, b.voff);
    eng_draw_call(r, &b);
    s_snap_stat.draws++;
    return 1;
}

/* A pass over, whose writes are its colour target's (now `s`) and its depth
 * target's, and which the next one -- into `t`, sampling `s`, with the same
 * depth target -- needs: those three and nothing else wait for each other. */
static int eng_snap_narrow(void)
{
    static int on = -1;   /* RSX_SNAP_NARROW=0: everything waits for everything, as between other passes */
    if (on < 0) { const char* e = getenv("RSX_SNAP_NARROW"); on = !(e && e[0] == '0'); }
    return on;
}
static void eng_link_barrier(EngObj* t, EngObj* s, EngObj* z)
{
    const VkPipelineStageFlags zst = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    const VkPipelineStageFlags rd = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    VkImageMemoryBarrier b[3];
    memset(b, 0, sizeof b);
    for (int i = 0; i < 3; i++) {
        b[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b[i].srcQueueFamilyIndex = b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b[i].subresourceRange.levelCount = b[i].subresourceRange.layerCount = 1;
    }
    b[0].image = s->img;
    b[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; b[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; b[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b[1].image = t->img;
    b[1].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; b[1].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    /* (on the depth target's image, not on all memory: a driver that has to
     * empty a cache for what it does not know leaves it alone for this) */
    b[2].image = z->img;
    b[2].subresourceRange.aspectMask = obj_aspect(z);
    b[2].oldLayout = b[2].newLayout = z->layout;
    b[2].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    b[2].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(s_cmd, rd | zst | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         rd | zst | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 3, b);
    s->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    t->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    s_snap_stat.kept++;
}

/* After the swap something was missing: the target from the snapshot, whole. */
static void eng_snap_back(EngObj* t, EngObj* s)
{
    render_end();
    obj_layout(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    obj_layout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    bar_flush();
    VkImageCopy c = {0};
    c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
    c.extent.width = t->w; c.extent.height = t->h; c.extent.depth = 1;
    vkCmdCopyImage(s_cmd, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    s_bar_global = 1;
    s_snap_stat.whole++;
}

/* A refresh (ENG_REC_COLOR_COPY). 0: it has to be a whole copy. */
static int eng_snap_swap(const EngRecord* r)
{
    const int mode = eng_snap_incr();
    EngObj* t = eng_obj(r->depth); EngObj* s = eng_obj(r->resolve_dst);
    if (!mode || !eng_snap_pair(t, s)) return 0;
    u32 k = 0;
    while (k < s_sy_n && s_sy[k].surf != r->depth) k++;
    const int known = k < s_sy_n && s_sy[k].valid && s_sy[k].snap == r->resolve_dst;
    if (known && !s_sy[k].n) { s_snap_stat.same++; return 1; }
    const u32 rt[1] = { r->depth };

    /* The twin is what the pass draws into: its target's image is made whole
     * when the pass ends, whatever is in it. */
    if (t->ms_img && !t->ms_stale) {
        if (!(s_in_render && s_cur_ms && s_cur_nrt == 1 && s_cur_rt[0] == r->depth &&
              s_cur_tw == t->w && s_cur_th == t->h)) return 0;
        const u32 depth = s_cur_depth;
        EngObj* z = eng_owner(depth);
        if (!z || !z->ms_img) return 0;
        render_end();
        eng_images_swap(t, s);
        obj_layout(s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        obj_layout(t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        render_begin(rt, 1, depth, t->w, t->h, 1, 0);
        if (k < s_sy_n) s_sy[k].valid = 0;   /* (only a whole copy makes it so) */
        s_snap_stat.swapped++;
        return 1;
    }

    if (!known || !(s_has_conservative || mode > 1)) return 0;
    const u32 n = s_sy[k].n;
    EngPassOf p;
    { EngRecord last = s_rec[s_sy[k].idx[n - 1]];
      last.nrt = 1;
      if (!eng_pass_targets(&last, &p) || p.rto[0] != t || p.ms) return 0; }
    for (u32 j = 0; j < n; j++) {
        const EngRecord* d = &s_rec[s_sy[k].idx[j]];
        /* (a vertex texture may be another one by now) */
        if (d->depth != s_rec[s_sy[k].idx[n - 1]].depth || d->bmask >> 16 || !eng_copy_pso(d->pipeline, d->topology, t->fmt)) return 0;
    }
    if (eng_rebind()) st_reset();

    if (eng_snap_narrow() && s_in_render && !s_cur_ms && s_cur_nrt == 1 && s_cur_rt[0] == r->depth && s_cur_depth == p.depth &&
        !s_nbar && !s_bar_global && t->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
        s->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && !eng_split_due(1)) {
        if (s_has_dyn_rendering) vkCmdEndRendering(s_cmd);
        else vkCmdEndRenderPass(s_cmd);
        s_in_render = 0;
        eng_images_swap(t, s);
        eng_link_barrier(t, s, p.z);
    } else {
        render_end();
        if (eng_split_due(1)) eng_split();
        eng_images_swap(t, s);
        obj_layout(s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        obj_layout(t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        obj_layout(p.z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    render_begin(rt, 1, p.depth, p.tw, p.th, 0, 0);
    s_snap_stat.swapped++;
    for (u32 j = 0; j < n; j++)
        if (!eng_copy_draw(&s_rec[s_sy[k].idx[j]], &p, s)) {
            eng_snap_back(t, s);
            s_sy[k].n = 0;
            return 1;
        }
    /* The pass is the one the next draw asks for, most likely. */
    memset(s_pass.rt, 0, sizeof s_pass.rt);
    s_pass.rt[0] = r->depth; s_pass.nrt = 1; s_pass.depth = s_rec[s_sy[k].idx[n - 1]].depth;
    memset(s_pass.rto, 0, sizeof s_pass.rto);
    s_pass.rto[0] = t; s_pass.z = p.z;
    s_pass.scaled = p.scaled;
    s_pass.valid = 1;
    s_sy[k].n = 0;
    return 1;
}
