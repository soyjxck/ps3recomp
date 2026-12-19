/* ps3recomp - Vulkan backend, second half: encoding, submit, present, device.
 * Included by rsx_vulkan_engine.c (one translation unit). */

/* ---- barriers ---------------------------------------------------------------------- */

static VkImageMemoryBarrier s_bar[64]; static u32 s_nbar; static int s_bar_global;

/* Layout-specific image dependencies for the feedback-copy path. Global
 * dependencies and unfamiliar layouts retain the original broad barrier.
 * So does an image that arrives UNDEFINED: that is a swap chain image fresh
 * from its acquire, and its change has to stay behind the semaphore the
 * submit waits for at the transfer stage; from the top of the pipe it did
 * not (WRITE_AFTER_READ against vkAcquireNextImageKHR in the validation
 * layer's synchronisation checks). */
static int snap_layout_scope(VkImageLayout layout, VkPipelineStageFlags* stage, VkAccessFlags* access)
{
    switch(layout) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        *stage=VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        *access=VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;return 1;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        *stage=VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        *access=VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;return 1;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        *stage=VK_PIPELINE_STAGE_TRANSFER_BIT;*access=VK_ACCESS_TRANSFER_READ_BIT;return 1;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        *stage=VK_PIPELINE_STAGE_TRANSFER_BIT;*access=VK_ACCESS_TRANSFER_WRITE_BIT;return 1;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        *stage=VK_PIPELINE_STAGE_VERTEX_SHADER_BIT|VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        *access=VK_ACCESS_SHADER_READ_BIT;return 1;
    default:return 0;
    }
}

static void bar_flush(void)
{
    if (!s_nbar && !s_bar_global) return;
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkPipelineStageFlags src_stage=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,dst_stage=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    static int images=-1;
    if(images<0) {const char* e=getenv("RSX_SNAPSHOT_IMAGE_BARRIERS");images=e && !strcmp(e,"1");}
    if(images && !s_bar_global && s_nbar && s_ms_n<=1 && !s_hdr_on) {
        VkPipelineStageFlags ss=0,ds=0;VkAccessFlags sa[64],da[64];int known=1;
        for(u32 i=0;i<s_nbar;i++) {
            VkPipelineStageFlags a,b;
            if(!snap_layout_scope(s_bar[i].oldLayout,&a,&sa[i]) ||
               !snap_layout_scope(s_bar[i].newLayout,&b,&da[i])) {known=0;break;}
            ss|=a;ds|=b;
        }
        if(known) {
            src_stage=ss;dst_stage=ds;
            for(u32 i=0;i<s_nbar;i++) {s_bar[i].srcAccessMask=sa[i];s_bar[i].dstAccessMask=da[i];}
        }
    }
    vkCmdPipelineBarrier(s_cmd, src_stage, dst_stage, 0,
                         s_bar_global ? 1 : 0, &mb, 0, NULL, s_nbar, s_bar);
    s_nbar = 0; s_bar_global = 0;
}

/* Queue a layout change for an image (whole image). */
static void img_layout(VkImage img, VkImageLayout* cur, VkImageAspectFlags aspect, VkImageLayout to)
{
    if (*cur == to) return;
    if (s_nbar == 64) bar_flush();
    VkImageMemoryBarrier* b = &s_bar[s_nbar++];
    memset(b, 0, sizeof *b);
    b->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b->srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b->dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b->oldLayout = *cur; b->newLayout = to;
    b->srcQueueFamilyIndex = b->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b->image = img;
    b->subresourceRange.aspectMask = aspect;
    b->subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b->subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    *cur = to;
}
static void obj_layout(EngObj* o, VkImageLayout to) { if (o) img_layout(o->img, &o->layout, obj_aspect(o), to); }
/* Does the object need a change to be in `to`? */
static int obj_needs(const EngObj* o, VkImageLayout to) { return o && o->layout != to; }
/* A memory dependency on an object that keeps its layout: what was written
 * to it is there for what reads or writes it next. */
static void obj_depend(EngObj* o)
{
    if (!o || !o->img) return;
    if (s_nbar == 64) bar_flush();
    VkImageMemoryBarrier* b = &s_bar[s_nbar++];
    memset(b, 0, sizeof *b);
    b->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b->srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b->dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b->oldLayout = b->newLayout = o->layout;
    b->srcQueueFamilyIndex = b->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b->image = o->img;
    b->subresourceRange.aspectMask = obj_aspect(o);
    b->subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b->subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
}

/* ---- rendering instances -------------------------------------------------------------- */

static int s_in_render;
static u32 s_cur_rt[RSX_BE_MAX_COLOR_TARGETS], s_cur_nrt, s_cur_depth, s_cur_tw, s_cur_th;

/* RSX_DEPTH_DONT_CARE: 0 (the default) stores every depth attachment; 1 only
 * looks the frame over at each present and says what could be skipped; 2 also
 * skips the store, but only when the records of the same submit prove the
 * depth is dead: the first record after the pass that touches the image is a
 * whole depth+stencil clear. It looks at records after the one being encoded,
 * so the encoder thread is off in mode 2. */
static int s_dc_mode = -1;       /* -1: not read yet */
static u32 s_enc_i;              /* the record being encoded */
static u32 s_enc_end;            /* how far the records are known for this encode */
static u32 s_enc_dropped0;       /* s_dropped as this submit began */
static struct {
    u32 passes, elided, elided_retired, hazards, undecided, excluded;
    u64 bytes;                   /* stores skipped, D32S8 bytes */
    u32 cf_passes, cf_clear, cf_read, cf_untouched;
    u64 cf_bytes_clear, cf_bytes_untouched;
    u32 cf_next_clear, cf_next_load, cf_next_part, cf_next_read;  /* first real use of an untouched slot */
    u32 cf_retired; u64 cf_bytes_retired;   /* untouched and the image is retired: never read again */
    u32 frames; double t0;
} s_dc;
/* Slots whose depth was untouched at the end of an earlier submit and which
 * no record has touched since: their next use is the one an elided store
 * would have fed. Verified against the records of the submits that follow. */
static u8  s_dc_ut[ENG_MAX_OBJECTS + 1];
static u32 s_dc_ut_iid[ENG_MAX_OBJECTS + 1];

static int eng_dc_mode(void)
{
    if (s_dc_mode < 0) {
        const char* e = getenv("RSX_DEPTH_DONT_CARE");
        s_dc_mode = e && *e ? atoi(e) : 0;
        if (s_dc_mode < 0) s_dc_mode = 0;
        if (s_dc_mode > 2) s_dc_mode = 2;
        if (s_dc_mode)
            fprintf(stderr, "[rsx engine/vulkan] depth DONT_CARE: %s\n",
                    s_dc_mode == 1 ? "analysis only" : "on (the encoder thread is off)");
    }
    return s_dc_mode;
}

/* What the command buffer being recorded has set, so that only what differs
 * is set again. All of it outlives a rendering instance and a pipeline change
 * (every pipeline has the same dynamic state and the same layout).
 * RSX_VK_REBIND=1 forgets it before every draw. */
static struct {
    VkPipeline pso;
    VkPrimitiveTopology topo;
    VkDescriptorSet set; u32 dyn[2];
    VkBuffer vb, ib; VkDeviceSize voff;
    VkViewport vp; VkRect2D sc; u32 sref;
    u8 has_vp, has_sc, has_sref;
    u8 eds_cull, eds_front, eds_depth_test, eds_depth_write, eds_depth_func;
    u8 has_eds;
    u8 has_bind;                              /* s_bind: what `set` was made from */
} s_st;
/* The last draw's set, as the records name it. */
static struct { u32 seq, cube, vs_id, fs_id; } s_bind;
/* The pass the last draw opened or went on with, as the records name it:
 * a draw into the same targets needs none of it worked out again. */
static struct {
    u32 rt[RSX_BE_MAX_COLOR_TARGETS], nrt, depth;
    EngObj* rto[RSX_BE_MAX_COLOR_TARGETS]; EngObj* z;
    int scaled, valid;
} s_pass;
/* How a target is scaled: 0 at the guest's size, 1 at the scene's (s_scale),
 * 2 a display buffer's frame-size image at the frame's (s_out_scale, "two
 * sizes"; 0 when that is 1). */
static int eng_obj_scale_kind(u32 handle)
{
    const EngObj* o = eng_owner(handle);
    if (o && o->is_out) return s_out_scale != 1.0f ? 2 : 0;
    return eng_obj_scaled(handle);
}

static int eng_rebind(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_VK_REBIND"); on = e && e[0] == '1'; }
    return on;
}
static void st_reset(void)
{
    memset(&s_st, 0, sizeof s_st);
    s_st.topo = VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
}
static void st_pipeline(VkPipeline pso)
{
    if (pso == s_st.pso) return;
    vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso);
    s_st.pso = pso;
}
static void st_topology(VkPrimitiveTopology topo)
{
    if (!s_has_dyn_topo || topo == s_st.topo) return;
    vkCmdSetPrimitiveTopology(s_cmd, topo);
    s_st.topo = topo;
}
static void st_viewport(const VkViewport* vp, const VkRect2D* sc, u32 sref)
{
    if (!s_st.has_vp || memcmp(vp, &s_st.vp, sizeof *vp)) { vkCmdSetViewport(s_cmd, 0, 1, vp); s_st.vp = *vp; s_st.has_vp = 1; }
    if (!s_st.has_sc || memcmp(sc, &s_st.sc, sizeof *sc)) { vkCmdSetScissor(s_cmd, 0, 1, sc); s_st.sc = *sc; s_st.has_sc = 1; }
    if (!s_st.has_sref || sref != s_st.sref) {
        vkCmdSetStencilReference(s_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, sref);
        s_st.sref = sref; s_st.has_sref = 1;
    }
}
static void st_eds(u8 cull, u8 front, u8 dt, u8 dw, u8 df)
{
    if (!s_has_eds) return;
    if (!s_st.has_eds || cull != s_st.eds_cull) {
        s_vkCmdSetCullMode(s_cmd, (VkCullModeFlags)cull);
        s_st.eds_cull = cull;
    }
    if (!s_st.has_eds || front != s_st.eds_front) {
        s_vkCmdSetFrontFace(s_cmd, (VkFrontFace)front);
        s_st.eds_front = front;
    }
    if (!s_st.has_eds || dt != s_st.eds_depth_test) {
        s_vkCmdSetDepthTestEnable(s_cmd, dt ? VK_TRUE : VK_FALSE);
        s_st.eds_depth_test = dt;
    }
    if (!s_st.has_eds || dw != s_st.eds_depth_write) {
        s_vkCmdSetDepthWriteEnable(s_cmd, dw ? VK_TRUE : VK_FALSE);
        s_st.eds_depth_write = dw;
    }
    if (!s_st.has_eds || df != s_st.eds_depth_func) {
        s_vkCmdSetDepthCompareOp(s_cmd, (VkCompareOp)df);
        s_st.eds_depth_func = df;
    }
    s_st.has_eds = 1;
}
static void st_eds_default(void)
{
    st_eds((u8)VK_CULL_MODE_NONE, (u8)VK_FRONT_FACE_CLOCKWISE, 0, 0, (u8)VK_COMPARE_OP_ALWAYS);
}
static void st_set(VkDescriptorSet set, u32 vs_off, u32 fs_off)
{
    if (set == s_st.set && vs_off == s_st.dyn[0] && fs_off == s_st.dyn[1]) return;
    const u32 dyn[2] = { vs_off, fs_off };
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pl, 0, 1, &set, 2, dyn);
    s_st.set = set; s_st.dyn[0] = vs_off; s_st.dyn[1] = fs_off;
}
static void st_vertices(VkBuffer vb, VkDeviceSize off)
{
    if (vb == s_st.vb && off == s_st.voff) return;
    vkCmdBindVertexBuffers(s_cmd, 0, 1, &vb, &off);
    s_st.vb = vb; s_st.voff = off;
}
static void st_indices(VkBuffer ib)   /* from its start: a draw's own offset is its first index */
{
    if (ib == s_st.ib) return;
    vkCmdBindIndexBuffer(s_cmd, ib, 0, VK_INDEX_TYPE_UINT32);
    s_st.ib = ib;
}

static void render_end(void)
{
    if (!s_in_render) return;
    if (s_has_dyn_rendering) vkCmdEndRendering(s_cmd);
    else vkCmdEndRenderPass(s_cmd);
    s_in_render = 0;
    s_pass.valid = 0;
    s_bar_global = 1;     /* the next pass may read or write what this one wrote */
}

static int eng_fmt_has_stencil(VkFormat f)
{
    return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT;
}

/* RSX_DEPTH_CLEAR_PASS (rsx_vulkan_engine.c): a depth target cleared by a
 * pass of its own over the whole of it -- its load clears both planes, or a
 * clear inside it one of them -- where vkCmdClearDepthStencilImage would need
 * TRANSFER_DST. An MSAA twin keeps that bit and is cleared by the caller. */
static void render_begin(const u32* rt, u32 nrt, u32 depth, u32 tw, u32 th, int ms, int z_skip);
static void eng_depth_clear_pass(EngObj* z, VkImageAspectFlags asp, float d, u8 s)
{
    const VkImageAspectFlags ds = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    const int whole = (asp & ds) == ds || ((asp & VK_IMAGE_ASPECT_DEPTH_BIT) && !eng_fmt_has_stencil(z->fmt));
    render_end();
    obj_layout(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    z->pend_clear_ds = whole ? 1 : 0;   /* render_begin: the load clears, and this is taken */
    z->pend_clear_ds_flags = (u8)((asp & VK_IMAGE_ASPECT_DEPTH_BIT ? RSX_BE_CLEAR_DEPTH : 0) |
                                  (asp & VK_IMAGE_ASPECT_STENCIL_BIT ? RSX_BE_CLEAR_STENCIL : 0));
    z->pend_clear_d = d; z->pend_clear_s = s;
    render_begin(NULL, 0, (u32)(z - s_obj) + 1, z->w, z->h, 0, 0);
    if (!whole) {
        VkClearAttachment ca = { asp, 0 };
        ca.clearValue.depthStencil.depth = d; ca.clearValue.depthStencil.stencil = s;
        VkClearRect rc = { { { 0, 0 }, { z->w, z->h } }, 0, 1 };
        vkCmdClearAttachments(s_cmd, 1, &ca, 1, &rc);
    }
    render_end();
}

/* ---- depth DONT_CARE (RSX_DEPTH_DONT_CARE) -----------------------------------------------
 *
 * DONT_CARE on a depth attachment says its contents after the pass need not
 * be written out. In dynamic rendering one storeOp covers both aspects, so it
 * discards the stencil too. It is therefore used only when the records of the
 * same submit prove that nothing will read the image before it is cleared
 * again, whole, on both aspects:
 *
 *   - The first record after the pass that touches the image must be a whole
 *     ENG_REC_CLEAR_DS with DEPTH|STENCIL. A later draw that attaches it (a
 *     load), a depth resolve or colour copy that names it, a texture that is
 *     the depth, a partial clear (the rect form), or an upload into it all
 *     mean STORE.
 *   - No touch at all before the submit ends leaves the next frame's first
 *     use unknown, so it stores as well; mode 1 counts those separately.
 *   - MSAA, HDR, the fallback depth, a render area smaller than the image, a
 *     mid-frame submit split, or lost records (s_dropped) exclude the pass.
 *
 * A pending clear is not evidence: it is materialised as a whole-image clear
 * when the render area is smaller than the image, and otherwise covers it.
 * A clear issued inside an open pass can only be a partial vkCmdClearAttachments,
 * but that requires a pass on the depth before it, which the scan sees as a
 * touch first. The scan starts after the pass's first draw, so further draws
 * of the same pass count as touches (a store) even though they would have
 * been safe: correct first.
 */
enum { DC_NONE, DC_READ, DC_LOAD, DC_PART, DC_CLEAR };

static int eng_dc_fallback(const EngObj* z)
{
    const u32 h = (u32)(z - s_obj) + 1u;
    for (u32 i = 0; i < s_fallback_n; i++) if (s_fallback_depth[i] == h) return 1;
    return 0;
}

/* What a record does to the depth named by `zslot`: none, reads it, attaches
 * it with a load, writes part of it, or clears the whole of it. */
static int eng_dc_touch(const EngRecord* r, u32 zslot)
{
    switch (r->kind) {
    case ENG_REC_DRAW:
        for (u32 m = r->bmask; m; m &= m - 1u) {
            const u32 u = (u32)__builtin_ctz(m);
            if (eng_dc_slot(u < 16 ? r->tex[u] : r->vtex[u - 16]) == zslot) return DC_READ;
        }
        if (eng_dc_slot(r->depth) != zslot) return DC_NONE;
        /* A draw with neither the depth nor the stencil test on neither reads
         * the stored depth (its writes are off too: depthWrite needs the
         * test) nor changes what a later one sees. */
        if (r->pipeline && r->pipeline <= __atomic_load_n(&s_pipe_count, __ATOMIC_RELAXED)) {
            const rsx_be_render_state* rs = &s_pipe[r->pipeline - 1].rs;
            if (!rs->depth_test && !rs->stencil_enable) return DC_NONE;
        }
        return DC_LOAD;
    case ENG_REC_CLEAR_DS:
        if (eng_dc_slot(r->depth) != zslot) return DC_NONE;
        return (r->clear_flags & (RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL)) ==
               (RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL) ? DC_CLEAR : DC_PART;
    case ENG_REC_CLEAR_DS_RECT:
        return eng_dc_slot(r->depth) == zslot ? DC_PART : DC_NONE;
    case ENG_REC_DEPTH_RESOLVE:
        return (eng_dc_slot(r->depth) == zslot || eng_dc_slot(r->resolve_dst) == zslot) ? DC_READ : DC_NONE;
    case ENG_REC_COLOR_COPY:
        /* A colour copy may replay the draws of the pass it copies, in a pass
         * begun with that pass's depth (eng_snap_swap): the record does not
         * name that depth, so any copy is a hazard. */
        return DC_READ;
    case ENG_REC_UPLOAD:
        return eng_dc_slot(r->depth) == zslot ? DC_PART : DC_NONE;
    default:   /* ENG_REC_CLEAR_COLOR never names a depth target */
        return DC_NONE;
    }
}

/* May this pass's depth be left unstored? Mode 2, and the records after it
 * say the image is only cleared, whole, before it is used again. */
static int eng_dc_store_skip(EngObj* z, u32 tw, u32 th, int ms, int plane, u32 i)
{
    if (eng_dc_mode() < 2) return 0;
    s_dc.passes++;
    if (!z || z->kind != OBJ_DEPTH) { s_dc.excluded++; return 0; }
    if (ms || plane || g_vk_submit_every > 0) { s_dc.excluded++; return 0; }
    if (s_dropped != s_enc_dropped0) { s_dc.excluded++; return 0; }
    if (tw != z->w || th != z->h) { s_dc.excluded++; return 0; }
    if (eng_dc_fallback(z)) { s_dc.excluded++; return 0; }
    if (s_enc_end != s_rec_count) { s_dc.undecided++; return 0; }
    const u32 zslot = (u32)(z - s_obj) + 1u;
    for (u32 k = i + 1; k < s_enc_end; k++) {
        switch (eng_dc_touch(&s_rec[k], zslot)) {
        case DC_NONE:  continue;
        case DC_CLEAR: s_dc.elided++; s_dc.bytes += (u64)z->w * z->h * 8u; return 1;
        default:       s_dc.hazards++; return 0;
        }
    }
    /* Released while the frame was recorded: no handle names the image now,
     * and it is destroyed before the next submit uses anything. */
    if (z->retired) {
        s_dc.elided++; s_dc.elided_retired++;
        s_dc.bytes += (u64)z->w * z->h * 8u;
        return 1;
    }
    s_dc.undecided++;
    return 0;
}

/* Mode 1: the whole frame is known at the present, so say, for every pass
 * that opens a depth, what the first thing to touch that depth afterwards is
 * -- without changing anything. "Untouched" is the cross-frame prize: only a
 * frame later can one know whether the next frame clears it. */
static void eng_dc_analyse(u32 nrec)
{
    if (eng_dc_mode() != 1 || !nrec) return;
    /* First, the slots left untouched by an earlier submit: what is the first
     * thing that reads one of them? A whole clear means that store need not
     * have been written; anything else means it was needed. (A colour copy's
     * replay pass loads without testing or writing depth, so it is skipped:
     * it neither consumes the values nor changes what the next test sees.) */
    for (u32 h = 1; h <= s_obj_count; h++) {
        if (!s_dc_ut[h]) continue;
        EngObj* o = &s_obj[h - 1];
        if (!obj_made(o) || o->kind != OBJ_DEPTH || o->iid != s_dc_ut_iid[h]) { s_dc_ut[h] = 0; continue; }
        int cat = DC_NONE;
        for (u32 k = 0; k < nrec && cat == DC_NONE; k++) {
            if (s_rec[k].kind == ENG_REC_COLOR_COPY) continue;
            cat = eng_dc_touch(&s_rec[k], h);
        }
        if (cat == DC_NONE) continue;   /* not used this submit either */
        s_dc_ut[h] = 0;
        if (cat == DC_CLEAR)      s_dc.cf_next_clear++;
        else if (cat == DC_LOAD)  s_dc.cf_next_load++;
        else if (cat == DC_PART)  s_dc.cf_next_part++;
        else                      s_dc.cf_next_read++;
    }
    u32 prev_rt[RSX_BE_MAX_COLOR_TARGETS] = {0}, prev_nrt = 0, prev_depth = 0;
    int have = 0;
    for (u32 i = 0; i < nrec; i++) {
        const EngRecord* r = &s_rec[i];
        if (r->kind != ENG_REC_DRAW) { have = 0; continue; }
        const int opens = !have || r->nrt != prev_nrt || r->depth != prev_depth ||
                          memcmp(r->rt, prev_rt, sizeof r->rt) != 0;
        memcpy(prev_rt, r->rt, sizeof prev_rt); prev_nrt = r->nrt; prev_depth = r->depth; have = 1;
        EngObj* z = eng_owner(r->depth);
        if (!opens || !z || z->kind != OBJ_DEPTH || !z->w || eng_dc_fallback(z)) continue;
        const u32 zslot = (u32)(z - s_obj) + 1u;
        const u64 bytes = (u64)z->w * z->h * 8u;
        int cat = DC_NONE;
        for (u32 k = i + 1; k < nrec && cat == DC_NONE; k++) {
            const EngRecord* q = &s_rec[k];
            if (q->kind == ENG_REC_DRAW && q->nrt == r->nrt && q->depth == r->depth &&
                memcmp(q->rt, r->rt, sizeof r->rt) == 0) {
                /* the same instance going on: its own draws do not load */
                for (u32 m = q->bmask; m; m &= m - 1u) {
                    const u32 u = (u32)__builtin_ctz(m);
                    if (eng_dc_slot(u < 16 ? q->tex[u] : q->vtex[u - 16]) == zslot) { cat = DC_READ; break; }
                }
                continue;
            }
            cat = eng_dc_touch(q, zslot);
        }
        s_dc.cf_passes++;
        if (cat == DC_CLEAR) { s_dc.cf_clear++; s_dc.cf_bytes_clear += bytes; }
        else if (cat == DC_NONE) {
            s_dc.cf_untouched++; s_dc.cf_bytes_untouched += bytes;
            if (z->retired) { s_dc.cf_retired++; s_dc.cf_bytes_retired += bytes; }
            /* its next use is in a submit still to come: watch for it */
            s_dc_ut[zslot] = 1;
            s_dc_ut_iid[zslot] = z->iid;
        }
        else s_dc.cf_read++;
    }
}

static void eng_dc_stats_frame(void)
{
    if (eng_dc_mode() == 0) return;
    const double now = eng_now_ms();
    if (s_dc.t0 <= 0.0) s_dc.t0 = now;
    s_dc.frames++;
    if (now - s_dc.t0 < 1000.0) return;
    const double secs = (now - s_dc.t0) / 1000.0;
    const double f = s_dc.frames ? (double)s_dc.frames : 1.0;
    if (eng_dc_mode() == 1)
        fprintf(stderr, "[depth-dont-care] %.0f fps; a frame: %u depth passes, would skip %u after a whole clear (%.2f MiB), "
                        "%u untouched after the pass (%.2f MiB, needs the next frame), %u read; "
                        "of the untouched %u were on a retired image (%.2f MiB, safe); "
                        "next use of a slot seen untouched: %u whole clear, %u load, %u partial, %u read\n",
                f / secs, (u32)(s_dc.cf_passes / f), (u32)(s_dc.cf_clear / f),
                (double)s_dc.cf_bytes_clear / f / 1048576.0,
                (u32)(s_dc.cf_untouched / f), (double)s_dc.cf_bytes_untouched / f / 1048576.0,
                (u32)(s_dc.cf_read / f),
                (u32)(s_dc.cf_retired / f), (double)s_dc.cf_bytes_retired / f / 1048576.0,
                (u32)(s_dc.cf_next_clear / f), (u32)(s_dc.cf_next_load / f),
                (u32)(s_dc.cf_next_part / f), (u32)(s_dc.cf_next_read / f));
    else
        fprintf(stderr, "[depth-dont-care] %.0f fps; a frame: %u passes, skipped %u (%.2f MiB), of them %u on a retired image, hazards %u, undecided %u, excluded %u\n",
                f / secs, (u32)(s_dc.passes / f), (u32)(s_dc.elided / f),
                (double)s_dc.bytes / f / 1048576.0, (u32)(s_dc.elided_retired / f),
                (u32)(s_dc.hazards / f), (u32)(s_dc.undecided / f), (u32)(s_dc.excluded / f));
    memset(&s_dc, 0, sizeof s_dc);
    s_dc.t0 = now;
}

static void eng_flush_pending_clear(EngObj* o)
{
    if (!o || (!o->pend_clear_c && !o->pend_clear_ds)) return;
    if (!o->img) { o->pend_clear_c = 0; o->pend_clear_ds = 0; return; }
    render_end();
    if (o->pend_clear_c) {
        VkClearColorValue cv;
        memcpy(cv.float32, o->pend_clear_rgba, sizeof cv.float32);
        if (o->ms_img) {
            img_layout(o->ms_img, &o->ms_layout, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            bar_flush();
            VkImageSubresourceRange mrg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(s_cmd, o->ms_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &mrg);
            o->ms_stale = 0;
        }
        obj_layout(o, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        bar_flush();
        VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(s_cmd, o->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rg);
        o->pend_clear_c = 0;
        s_bar_global = 1;
    }
    if (o->pend_clear_ds) {
        VkImageAspectFlags asp = 0;
        if (o->pend_clear_ds_flags & RSX_BE_CLEAR_DEPTH)   asp |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (o->pend_clear_ds_flags & RSX_BE_CLEAR_STENCIL) asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (asp) {
            const VkClearDepthStencilValue dv = { o->pend_clear_d, o->pend_clear_s };
            VkImageSubresourceRange rg = { asp, 0, 1, 0, 1 };
            if (s_depth_clear_pass && o->kind == OBJ_DEPTH) {
                eng_depth_clear_pass(o, asp, o->pend_clear_d, o->pend_clear_s);
            } else {
                obj_layout(o, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                bar_flush();
                vkCmdClearDepthStencilImage(s_cmd, o->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rg);
            }
            if (o->ms_img) {
                const VkImageAspectFlags masp = o->kind == OBJ_DEPTH
                    ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VK_IMAGE_ASPECT_COLOR_BIT;
                img_layout(o->ms_img, &o->ms_layout, masp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                bar_flush();
                vkCmdClearDepthStencilImage(s_cmd, o->ms_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rg);
                o->ms_stale = 0;
            }
            s_bar_global = 1;
        }
        o->pend_clear_ds = 0;
    }
}

/* Begin rendering into the given (already transitioned) attachments. ms:
 * into their MSAA twins (transitioned too), each resolved into the target
 * when the pass ends -- colour averaged, depth and stencil sample 0 -- so
 * the targets are always what every read sees. */
static int s_cur_ms;
static void render_begin(const u32* rt, u32 nrt, u32 depth, u32 tw, u32 th, int ms, int z_skip)
{
    if (!s_has_dyn_rendering) ms = 0;
    for (u32 k = 0; k < nrt; k++) {
        EngObj* o = eng_owner(rt[k]);
        if (o && o->pend_clear_c && (o->w != tw || o->h != th)) {
            const VkImageLayout saved = o->layout;
            eng_flush_pending_clear(o);
            obj_layout(o, saved);
            if (ms && o->ms_img && o->ms_att)
                img_layout(o->ms_img, &o->ms_layout, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }
    }
    for (u32 k = 0; k < nrt; k++) { EngObj* o = eng_owner(rt[k]); if (o) o->fresh = 0; }
    EngObj* z = eng_owner(depth);
    if (z) z->fresh = 0;
    if (z && z->pend_clear_ds && (z->w != tw || z->h != th)) {
        const VkImageLayout saved = z->layout;
        eng_flush_pending_clear(z);
        obj_layout(z, saved);
        if (ms && z->ms_img && z->ms_att)
            img_layout(z->ms_img, &z->ms_layout, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                       VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    bar_flush();

    VkFormat color_fmts[RSX_BE_MAX_COLOR_TARGETS];
    u8 color_loads[RSX_BE_MAX_COLOR_TARGETS];
    VkImageView views[RSX_BE_MAX_COLOR_TARGETS + 1];
    VkClearValue clears[RSX_BE_MAX_COLOR_TARGETS + 1];
    VkRenderingAttachmentInfo ca[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 k = 0; k < nrt; k++) {
        EngObj* o = eng_owner(rt[k]);
        const VkImageView base_view = o->att ? o->att : o->view;
        color_fmts[k] = o->fmt;
        views[k] = base_view;
        memset(&clears[k], 0, sizeof clears[k]);
        if (o->pend_clear_c) {
            color_loads[k] = (u8)VK_ATTACHMENT_LOAD_OP_CLEAR;
            memcpy(clears[k].color.float32, o->pend_clear_rgba, sizeof clears[k].color.float32);
            o->pend_clear_c = 0;
            if (o->ms_img) o->ms_stale = (ms && o->ms_att) ? 0 : 1;
        } else {
            color_loads[k] = (u8)VK_ATTACHMENT_LOAD_OP_LOAD;
        }
        if (s_has_dyn_rendering) {
            memset(&ca[k], 0, sizeof ca[k]);
            ca[k].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            ca[k].imageView = base_view;
            ca[k].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca[k].loadOp = (VkAttachmentLoadOp)color_loads[k];
            ca[k].clearValue = clears[k];
            ca[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            if (ms && o->ms_att) {
                ca[k].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
                ca[k].resolveImageView = base_view;
                ca[k].resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                ca[k].imageView = o->ms_att;
            }
        }
    }

    u8 depth_load = (u8)VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    VkRenderingAttachmentInfo da = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    if (z) {
        views[nrt] = z->att;
        memset(&clears[nrt], 0, sizeof clears[nrt]);
        if (z->pend_clear_ds) {
            depth_load = (u8)VK_ATTACHMENT_LOAD_OP_CLEAR;
            clears[nrt].depthStencil.depth = z->pend_clear_d;
            clears[nrt].depthStencil.stencil = z->pend_clear_s;
            z->pend_clear_ds = 0;
            if (z->ms_img) z->ms_stale = (ms && z->ms_att) ? 0 : 1;
        } else {
            depth_load = (u8)VK_ATTACHMENT_LOAD_OP_LOAD;
        }
        if (s_has_dyn_rendering) {
            da.imageView = z->att;
            da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            da.loadOp = (VkAttachmentLoadOp)depth_load;
            da.clearValue = clears[nrt];
            da.storeOp = z_skip ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
            if (ms && z->ms_att) {
                da.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                da.resolveImageView = z->att;
                da.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                da.imageView = z->ms_att;
            }
        }
    }

    if (s_has_dyn_rendering) {
        VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
        ri.renderArea.extent.width = tw; ri.renderArea.extent.height = th;
        ri.layerCount = 1;
        ri.colorAttachmentCount = nrt; ri.pColorAttachments = ca;
        ri.pDepthAttachment = z ? &da : NULL; ri.pStencilAttachment = z ? &da : NULL;
        vkCmdBeginRendering(s_cmd, &ri);
    } else {
        const VkRenderPass rp = eng_get_rp(
            nrt, color_fmts, color_loads,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            z ? z->fmt : VK_FORMAT_UNDEFINED,
            depth_load, z_skip,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_SAMPLE_COUNT_1_BIT);
        const u32 nviews = nrt + (z ? 1u : 0u);
        const VkFramebuffer fb = rp ? eng_get_fb(rp, nviews, views, tw, th) : VK_NULL_HANDLE;
        if (!rp || !fb) return;
        VkRenderPassBeginInfo rpbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rpbi.renderPass = rp;
        rpbi.framebuffer = fb;
        rpbi.renderArea.extent.width = tw;
        rpbi.renderArea.extent.height = th;
        rpbi.clearValueCount = nviews;
        rpbi.pClearValues = clears;
        vkCmdBeginRenderPass(s_cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    }
    s_cur_ms = ms;
    s_in_render = 1;
    s_pass.valid = 0;
    for (u32 k = 0; k < RSX_BE_MAX_COLOR_TARGETS; k++) s_cur_rt[k] = k < nrt ? rt[k] : 0;
    s_cur_nrt = nrt; s_cur_depth = depth; s_cur_tw = tw; s_cur_th = th;
}

/* ---- descriptor sets -----------------------------------------------------------------
 *
 * A set is written once for what is in it -- the textures, the samplers and
 * the buffers its two constant ranges are in -- and kept, so that a frame
 * finds its sets made by the frames before it: a title draws with the same
 * few hundred combinations again and again, and a set is 27 writes and 2.5 KB
 * of descriptors. A key holds numbers that are never used twice (EngObj.vid,
 * EngStage.id), so what no longer exists is never matched; a set that names
 * it is simply not found again.
 *
 * Sets come from pools of ENG_SETS_POOL. When every pool is full the one
 * longest unused is emptied, its sets forgotten. */

#define ENG_SETS_POOL  1024u
#define ENG_SET_POOLS  17u            /* the most: more sets than a submit has records, and one */
#define ENG_SET_SOFT   6u             /* pools made before one is emptied for another use */
#define ENG_SET_BUCKETS 4096u
#define ENG_SMP_LINEAR 0x7FFF         /* a key's samplers: 0 the point sampler, this the linear one, else s_samp's + 1 */
#define ENG_CB_HDR     0xFFFFFFFFu    /* a key's buffers: 0 the zeroes, this the HDR pass's, else a chunk's id */
#define ENG_CB_UP      0xFFFFFFFEu    /* ... the upscaler passes' (rsx_vulkan_upscale.inc) */
#define ENG_CB_LONG    0x80000000u    /* in vs_id: the chunk's, with object motion's range (ENG_VEL_RANGE) */
#define ENG_VEL_RANGE  16640u         /* a vertex block of this frame's constants and the last frame's 512 rows, in 256s */
static VkBuffer s_up_cb;              /* the upscaler passes' constants (rsx_vulkan_upscale.inc) */

typedef struct {
    u32 vid[20];                      /* the views: 16 fragment units, 4 vertex ones; 0 the null texture */
    s16 smp[20];
    u32 cube;                         /* the fragment units whose null is the cube */
    u32 vs_id, fs_id;
} EngSetKey;
typedef struct { EngSetKey key; u32 next; u64 hash; VkDescriptorSet set; } EngSetEntry;
static struct { VkDescriptorPool pool; EngSetEntry* e; u32 n; u64 fence; } s_setp[ENG_SET_POOLS];
static u32 s_setp_n, s_setp_cur;
static u32 s_set_head[ENG_SET_BUCKETS];   /* 1 + pool * ENG_SETS_POOL + index, 0 for none */

static EngSetEntry* eng_set_entry(u32 ref) { return &s_setp[(ref - 1) / ENG_SETS_POOL].e[(ref - 1) % ENG_SETS_POOL]; }

static void eng_sets_relink(void)
{
    memset(s_set_head, 0, sizeof s_set_head);
    for (u32 p = 0; p < s_setp_n; p++)
        for (u32 i = 0; i < s_setp[p].n; i++) {
            EngSetEntry* e = &s_setp[p].e[i];
            u32* head = &s_set_head[e->hash % ENG_SET_BUCKETS];
            e->next = *head;
            *head = 1 + p * ENG_SETS_POOL + i;
        }
}
static int eng_set_pool_make(void)
{
    if (s_setp_n >= ENG_SET_POOLS) return 0;
    const VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * ENG_SETS_POOL },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 35 * ENG_SETS_POOL },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 20 * ENG_SETS_POOL } };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpi.maxSets = ENG_SETS_POOL; dpi.poolSizeCount = 3; dpi.pPoolSizes = ps;
    EngSetEntry* e = (EngSetEntry*)malloc(ENG_SETS_POOL * sizeof *e);
    if (!e) return 0;
    if (vkCreateDescriptorPool(s_dev, &dpi, NULL, &s_setp[s_setp_n].pool) != VK_SUCCESS) { free(e); return 0; }
    s_setp[s_setp_n].e = e; s_setp[s_setp_n].n = 0; s_setp[s_setp_n].fence = 0;
    s_setp_cur = s_setp_n++;
    return 1;
}
static void eng_sets_free(void)
{
    for (u32 p = 0; p < s_setp_n; p++) { vkDestroyDescriptorPool(s_dev, s_setp[p].pool, NULL); free(s_setp[p].e); }
    memset(s_setp, 0, sizeof s_setp);
    s_setp_n = s_setp_cur = 0;
    memset(s_set_head, 0, sizeof s_set_head);
}
/* Room for a set in the current pool: a new pool, or the longest unused. */
static int eng_set_room(void)
{
    if (s_setp_n && s_setp[s_setp_cur].n < ENG_SETS_POOL) return 1;
    if (s_setp_n < ENG_SET_SOFT && eng_set_pool_make()) return 1;
    u32 old = 0;
    for (u32 p = 1; p < s_setp_n; p++) if (s_setp[p].fence < s_setp[old].fence) old = p;
    if (!s_setp_n || !fence_done(s_setp[old].fence)) {
        if (eng_set_pool_make()) return 1;
        if (!s_setp_n || s_setp[old].fence > s_fence_value) return 0;   /* all of them this submit's */
        fence_wait(s_setp[old].fence);
    }
    vkResetDescriptorPool(s_dev, s_setp[old].pool, 0);
    s_setp[old].n = 0; s_setp[old].fence = 0;
    s_setp_cur = old;
    eng_sets_relink();
    return 1;
}

static VkImageView null_view(int cube) { EngObj* o = eng_obj(cube ? s_null_cube : s_null_tex); return o ? o->view : VK_NULL_HANDLE; }

static u64 key_mix(u64 h, u64 v) { h = (h ^ v) * 0x9E3779B97F4A7C15ull; return h ^ (h >> 32); }

/* The set of a key; `view` has the views its vids name (nothing for a 0). */
static VkDescriptorSet eng_set_get(const EngSetKey* k, u64 hash, const VkImageView* view)
{
    if (!eng_rebind())
        for (u32 ref = s_set_head[hash % ENG_SET_BUCKETS]; ref;) {
            const EngSetEntry* e = eng_set_entry(ref);
            if (e->hash == hash && !memcmp(&e->key, k, sizeof *k)) {
                s_setp[(ref - 1) / ENG_SETS_POOL].fence = s_fence_value + 1;   /* the submit being recorded */
                return e->set;
            }
            ref = e->next;
        }
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorSetCount = 1; ai.pSetLayouts = &s_dsl;
    const int room = eng_set_room();
    if (room) ai.descriptorPool = s_setp[s_setp_cur].pool;
    if (!room || vkAllocateDescriptorSets(s_dev, &ai, &set) != VK_SUCCESS) {
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[rsx engine/vulkan] descriptor pool exhausted\n");
        return VK_NULL_HANDLE;
    }
    const EngStage* vs_st = NULL; const EngStage* fs_st = NULL;
    const u32 vs_id = k->vs_id & ~ENG_CB_LONG;
    for (u32 c = 0, n = __atomic_load_n(&s_chain_enc, __ATOMIC_ACQUIRE); c < n; c++) {
        const EngStage* st = &s_stage[s_chain[c]];
        if (st->id == vs_id) vs_st = st;
        if (st->id == k->fs_id) fs_st = st;
    }
    /* (an object-motion draw reads its vertex block's two halves through one
     * binding: ENG_VEL_RANGE, within the chunk's slack) */
    VkDescriptorBufferInfo bvs = { vs_st ? vs_st->buf : s_zero_buf, 0,
                                   vs_st && (k->vs_id & ENG_CB_LONG) ? ENG_VEL_RANGE : ENG_UBO_RANGE };
    VkDescriptorBufferInfo bfs = { k->fs_id == ENG_CB_HDR ? s_hdr_cb : k->fs_id == ENG_CB_UP ? s_up_cb
                                   : fs_st ? fs_st->buf : s_zero_buf, 0, ENG_UBO_RANGE };
    VkDescriptorImageInfo tex[20], smp[20];
    for (u32 u = 0; u < 20; u++) {
        tex[u].sampler = VK_NULL_HANDLE;
        tex[u].imageView = k->vid[u] ? view[u] : null_view(u < 16 && ((k->cube >> u) & 1u));
        tex[u].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        smp[u].sampler = !k->smp[u] ? s_point_sampler : k->smp[u] == ENG_SMP_LINEAR ? s_linear_sampler : s_samp[k->smp[u] - 1].smp;
        smp[u].imageView = VK_NULL_HANDLE;
        smp[u].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    VkWriteDescriptorSet w[2 + 1 + 15 + 4 + 1 + 4];
    u32 n = 0;
#define WR(bind, cnt, type, img, buf) do { VkWriteDescriptorSet* x = &w[n++]; memset(x, 0, sizeof *x); \
        x->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; x->dstSet = set; x->dstBinding = (bind); \
        x->descriptorCount = (cnt); x->descriptorType = (type); \
        x->pImageInfo = (img); x->pBufferInfo = (buf); } while (0)
    WR(RSX_SPV_BIND_VS_CB, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, NULL, &bvs);
    WR(RSX_SPV_BIND_FS_CB, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, NULL, &bfs);
    WR(RSX_SPV_BIND_FS_TEX, 16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, tex, NULL);
    for (u32 u = 1; u < 16; u++) WR(RSX_SPV_BIND_FS_TEX + u, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &tex[u], NULL);
    for (u32 u = 0; u < 4; u++) WR(RSX_SPV_BIND_VS_TEX + u, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &tex[16 + u], NULL);
    WR(RSX_SPV_BIND_FS_SAMP, 16, VK_DESCRIPTOR_TYPE_SAMPLER, smp, NULL);
    for (u32 u = 0; u < 4; u++) WR(RSX_SPV_BIND_VS_SAMP + u, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &smp[16 + u], NULL);
#undef WR
    vkUpdateDescriptorSets(s_dev, n, w, 0, NULL);
    s_stats_sets++;
    const u32 i = s_setp[s_setp_cur].n++;
    EngSetEntry* e = &s_setp[s_setp_cur].e[i];
    u32* head = &s_set_head[hash % ENG_SET_BUCKETS];
    e->key = *k; e->hash = hash; e->set = set; e->next = *head;
    *head = 1 + s_setp_cur * ENG_SETS_POOL + i;
    s_setp[s_setp_cur].fence = s_fence_value + 1;
    return set;
}

/* A helper pass's set: textures at the first n fragment units (up to four),
 * one sampler for all of them, the zeroes for constants or the HDR pass's or
 * the upscaler's. Bound with the offset. */
static int eng_helper_set_n(const EngObj* const* t, u32 n, int smp, u32 fs_id, u32 fs_off)
{
    EngSetKey k; memset(&k, 0, sizeof k);
    VkImageView view[20] = { VK_NULL_HANDLE };
    u64 h = 0x51ED270B9F8E4C21ull;
    if (n > 4) n = 4;
    for (u32 u = 0; u < n; u++) if (t[u]) { k.vid[u] = t[u]->vid; view[u] = t[u]->view; }
    for (u32 u = 0; u < 16; u++) k.smp[u] = (s16)smp;
    k.fs_id = fs_id;
    h = key_mix(h, ((u64)k.vid[1] << 32) | k.vid[0]);
    if (n > 2) h = key_mix(h, ((u64)k.vid[3] << 32) | k.vid[2]);
    h = key_mix(h, ((u64)fs_id << 32) | (u32)smp);
    const VkDescriptorSet set = eng_set_get(&k, h, view);
    if (!set) return 0;
    st_set(set, 0, fs_off);
    s_st.has_bind = 0;
    return 1;
}
static int eng_helper_set(const EngObj* t0, const EngObj* t1, int smp, u32 fs_id, u32 fs_off)
{
    const EngObj* t[2] = { t0, t1 };
    return eng_helper_set_n(t, 2, smp, fs_id, fs_off);
}

/* The same for three textures, each with the sampler its unit asks for:
 * 0 point, ENG_SMP_LINEAR linear. SGSR2's upscale: history linear, motion
 * point, the frame's colour read with Load. */
static int eng_helper_set3(const EngObj* t0, int smp0, const EngObj* t1, int smp1, const EngObj* t2,
                           u32 fs_id, u32 fs_off)
{
    EngSetKey k; memset(&k, 0, sizeof k);
    VkImageView view[20] = { VK_NULL_HANDLE };
    u64 h = 0x51ED270B9F8E4C21ull;
    const EngObj* t[3] = { t0, t1, t2 };
    for (u32 i = 0; i < 3; i++) if (t[i]) { k.vid[i] = t[i]->vid; view[i] = t[i]->view; }
    for (u32 u = 0; u < 16; u++) k.smp[u] = (s16)smp0;      /* one sampler: as eng_helper_set */
    k.smp[1] = (s16)smp1;
    k.fs_id = fs_id;
    h = key_mix(h, ((u64)k.vid[1] << 32) | k.vid[0]);
    h = key_mix(h, ((u64)k.vid[2] << 16) | (u32)smp1);
    h = key_mix(h, ((u64)fs_id << 32) | (u32)smp0);
    const VkDescriptorSet set = eng_set_get(&k, h, view);
    if (!set) return 0;
    st_set(set, 0, fs_off);
    s_st.has_bind = 0;
    return 1;
}

/* The upscaler this frame uses, 0 for none. RSX_DYNRES and an upscaler are
 * not combined: a step remakes the frame's targets and the temporal
 * upscaler's history with them, so a resoluton that moves and a history that
 * must not is a fight the picture loses. Dynamic resolution on its own, then
 * (RSX_DYNRES without RSX_UPSCALE), is the combination the port offers. */
static int eng_upscaler_on(void)
{
    const int m = rsx_upscale_mode();
    if (m != RSX_UPSCALE_FSR1) return 0;   /* present-path upscaler is FSR 1.0 on Android only (eng_read_scale) */
#ifndef __ANDROID__
    return 0;
#else
    if (rsx_dynres_active()) {
        static int said = 0;
        if (!said) {
            said = 1;
            fprintf(stderr, "[RSX vulkan] RSX_DYNRES is on: no upscaler (dynamic resolution alone)\n");
        }
        return 0;
    }
    return m;
#endif
}

/* A view of a surface is of the image the surface has now. A target and its
 * snapshot change images with each other (eng_snap_swap), so a view has two,
 * and here the right one becomes `view`. A third image -- the surface's, or
 * its partner's, is a new one -- takes the place of the one longer unused. */
static struct { VkImageView view; u64 fence; } *s_old_view; static u32 s_old_view_n, s_old_view_cap;
/* A view no submit will name after `fence` has run. The device is not idled
 * for it: a rescale retires every surface's views at once, so the list grows. */
static void eng_view_retire(VkImageView view, u64 fence)
{
    if (!view) return;
    if (s_old_view_n == s_old_view_cap) {
        const u32 cap = s_old_view_cap ? s_old_view_cap * 2 : 128;
        void* p = realloc(s_old_view, (size_t)cap * sizeof *s_old_view);
        if (!p) {   /* keep it rather than destroy one a submit may still read */
            fprintf(stderr, "[RSX vulkan] view trash full at %u\n", s_old_view_n);
            return;
        }
        s_old_view = p; s_old_view_cap = cap;
    }
    s_old_view[s_old_view_n].view = view;
    s_old_view[s_old_view_n++].fence = fence;
}
/* An image and its memory, retired the same way. mem_free of a dedicated
 * block calls vkFreeMemory, and a submit in flight still reads the image, so
 * it waits for the fence eng_retire_fence names, as eng_obj_release does. */
static struct { VkImage img; MemAlloc mem; u64 fence; } *s_old_img; static u32 s_old_img_n, s_old_img_cap;
static void eng_image_retire(VkImage img, MemAlloc mem)
{
    if (!img) { mem_free(&mem); return; }
    if (s_old_img_n == s_old_img_cap) {
        const u32 cap = s_old_img_cap ? s_old_img_cap * 2 : 128;
        void* p = realloc(s_old_img, (size_t)cap * sizeof *s_old_img);
        if (!p) {   /* leak the image: never free one a submit may still read */
            fprintf(stderr, "[RSX vulkan] image trash full at %u\n", s_old_img_n);
            return;
        }
        s_old_img = p; s_old_img_cap = cap;
    }
    s_old_img[s_old_img_n].img = img;
    s_old_img[s_old_img_n].mem = mem;
    s_old_img[s_old_img_n++].fence = eng_retire_fence();
}
static void eng_view_follow(EngObj* v, const EngObj* o)
{
    if (v->iid == o->iid) return;
    const VkImageView view = v->view; const u32 vid = v->vid, iid = v->iid;
    v->view = v->view2; v->vid = v->vid2; v->iid = v->iid2;
    v->view2 = view; v->vid2 = vid; v->iid2 = iid;
    if (v->iid == o->iid) return;
    eng_view_retire(v->view, s_fence_value + 1);   /* the submit being recorded */
    v->view = make_view(o->img, o->fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, v->map);
    v->vid = eng_vid();
    v->iid = o->iid;
}
/* Those no submit names any more. Nothing is being encoded. */
static void eng_views_collect(void)
{
    u32 k = 0;
    for (u32 i = 0; i < s_old_view_n; i++) {
        if (fence_done(s_old_view[i].fence)) {
            eng_fb_invalidate_view(s_old_view[i].view);
            vkDestroyImageView(s_dev, s_old_view[i].view, NULL);
        } else {
            s_old_view[k++] = s_old_view[i];
        }
    }
    s_old_view_n = k;
}
/* The images a rescale retired, once the submits that read them are done. */
static void eng_old_images_collect(void)
{
    u32 k = 0;
    for (u32 i = 0; i < s_old_img_n; i++) {
        if (fence_done(s_old_img[i].fence)) {
            vkDestroyImage(s_dev, s_old_img[i].img, NULL);
            mem_free(&s_old_img[i].mem);
        } else s_old_img[k++] = s_old_img[i];
    }
    s_old_img_n = k;
}
/* The device is about to go: whatever the trash holds is no submit's any more
 * (eng_shutdown waits first), and the handles must not outlive the device. */
static void eng_trash_flush(void)
{
    for (u32 i = 0; i < s_old_img_n; i++) {
        if (s_old_img[i].img) vkDestroyImage(s_dev, s_old_img[i].img, NULL);
        mem_free(&s_old_img[i].mem);
    }
    s_old_img_n = 0;
    for (u32 i = 0; i < s_old_view_n; i++) {
        eng_fb_invalidate_view(s_old_view[i].view);
        vkDestroyImageView(s_dev, s_old_view[i].view, NULL);
    }
    s_old_view_n = 0;
}

/* ---- encoding ------------------------------------------------------------------------- */

/* scaled: as eng_obj_scale_kind */
static void eng_vp_sc(const EngRecord* r, int scaled, u32 tw, u32 th, VkViewport* vp, VkRect2D* sc)
{
    const float f = scaled == 2 ? s_out_scale : scaled ? s_scale : 1.0f;
    float x = r->vp[0] * f, y = r->vp[1] * f, w = r->vp[2] * f, h = r->vp[3] * f;
    if (w <= 0.0f || h <= 0.0f) { x = 0.0f; y = 0.0f; w = (float)tw; h = (float)th; }
    /* D3D's clip space: y up, flipped by a negative height. */
    vp->x = x; vp->y = y + h; vp->width = w; vp->height = -h; vp->minDepth = 0.0f; vp->maxDepth = 1.0f;
    u32 sx = r->sc[0], sy = r->sc[1], sw = r->sc[2], sh = r->sc[3];
    if (sw && sh && scaled == 1) sc_rect(&sx, &sy, &sw, &sh);
    else if (sw && sh && scaled) {   /* (at the frame's scale: sc_rect's rounding) */
        const u32 x0 = (u32)((float)sx * f + 0.5f), y0 = (u32)((float)sy * f + 0.5f);
        const u32 x1 = (u32)((float)(sx + sw) * f + 0.5f), y1 = (u32)((float)(sy + sh) * f + 0.5f);
        sx = x0; sy = y0; sw = x1 - x0; sh = y1 - y0;
    }
    if (sw && sh) { sc->offset.x = (int32_t)sx; sc->offset.y = (int32_t)sy; sc->extent.width = sw; sc->extent.height = sh; }
    else { sc->offset.x = 0; sc->offset.y = 0; sc->extent.width = tw; sc->extent.height = th; }
    /* Vulkan wants the scissor inside the render area. */
    if ((u32)sc->offset.x > tw) sc->offset.x = (int32_t)tw;
    if ((u32)sc->offset.y > th) sc->offset.y = (int32_t)th;
    if (sc->offset.x + sc->extent.width > tw) sc->extent.width = tw - (u32)sc->offset.x;
    if (sc->offset.y + sc->extent.height > th) sc->extent.height = th - (u32)sc->offset.y;
}

#include "rsx_vulkan_snapshot_rect.inc"
#include "rsx_vulkan_snapshot_channels.inc"

/* RSX_SNAPSHOT_STATS=1: once a second, what the scene-feedback copies came
 * to -- the copies asked for a frame, how many of them were not made (the
 * snapshot reused), came to nothing, were made in part and were made whole,
 * and the megapixels copied a frame. */
static struct { u32 frames, asked, reused, empty, part, whole, narrow, swapped, same, draws, kept; u64 pixels; double t0; } s_snap_stat;
static int eng_snap_stats_enabled(void)
{
    static int enabled=-1;
    if(enabled<0) {const char* e=getenv("RSX_SNAPSHOT_STATS");enabled=e && !strcmp(e,"1");}
    return enabled;
}
static void eng_snap_stats_frame(void)
{
    if(!eng_snap_stats_enabled()) return;
    struct timespec ts; timespec_get(&ts,TIME_UTC);
    const double now=(double)ts.tv_sec+ts.tv_nsec*1e-9;
    if(!s_snap_stat.frames && !s_snap_stat.t0) s_snap_stat.t0=now;
    s_snap_stat.frames++;
    if(now-s_snap_stat.t0<1.0) return;
    const double f=s_snap_stat.frames;
    fprintf(stderr,"[snapshot-stats] %.1f fps; a frame: %.1f copies asked, %.1f swapped (%.1f copy draws, %.1f behind their own barriers), "
                   "%.1f with nothing new, %.1f reused, %.1f empty, %.1f in part, "
                   "%.1f whole, %.2f MP copied; %.1f behind the source's own barrier\n",
            f/(now-s_snap_stat.t0),s_snap_stat.asked/f,s_snap_stat.swapped/f,s_snap_stat.draws/f,s_snap_stat.kept/f,s_snap_stat.same/f,
            s_snap_stat.reused/f,s_snap_stat.empty/f,s_snap_stat.part/f,
            s_snap_stat.whole/f,(double)s_snap_stat.pixels/f*1e-6,s_snap_stat.narrow/f);
    memset(&s_snap_stat,0,sizeof s_snap_stat);
    s_snap_stat.t0=now;
}

/* ---- MSAA --------------------------------------------------------------------------
 *
 * RSX_AA=msaa2|msaa4|msaa8, as the D3D12 engine: a pass with a real depth
 * target whose attachments are all full-size targets (guest 960x540 or
 * more) draws into multisampled twins of them, made at that first pass.
 * Here the pass resolves them itself as it ends (render_begin), so every
 * read keeps reading the targets. A target written outside such a pass has
 * a stale twin: refreshed from it (a depth twin cleared) before its next. */
static VkPipeline eng_helper_pso(VkShaderModule ps, VkFormat rt);   /* below */
static VkPipeline eng_helper_pso_n(VkShaderModule ps, VkFormat rt, VkSampleCountFlagBits samples);
static int eng_ms_want(void)
{
    if (!s_has_dyn_rendering || s_split) return 1;   /* "two sizes": no MSAA with an upscaler or classic render pass */
    const int m = rsx_aa_mode();
    return m == 2 || m == 4 || m == 8 ? m : 1;
}
static int eng_ms_ok(const EngObj* o)
{
    return s_has_dyn_rendering && s_ms_n > 1 && o && !o->retired && o->img &&
           (o->kind == OBJ_COLOR || o->kind == OBJ_DEPTH) &&
           o->gw >= 960 && o->gh >= 540;
}
static int eng_ms_make(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o) return 0;
    if (o->ms_img) return 1;
    const int depth = o->kind == OBJ_DEPTH;
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = o->fmt;
    ii.extent.width = o->w; ii.extent.height = o->h; ii.extent.depth = 1;
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = (VkSampleCountFlagBits)s_ms_n;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL; ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ii.usage = (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage img = VK_NULL_HANDLE;
    if (vkCreateImage(s_dev, &ii, NULL, &img) != VK_SUCCESS) return 0;
    VkMemoryRequirements req; vkGetImageMemoryRequirements(s_dev, img, &req);
    MemAlloc mem;
    if (!mem_alloc(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1, &mem)) { vkDestroyImage(s_dev, img, NULL); return 0; }
    vkBindImageMemory(s_dev, img, s_blk[mem.block].mem, mem.off);
    o->ms_img = img; o->ms_mem = mem; o->ms_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    o->ms_att = make_view(img, o->fmt, VK_IMAGE_VIEW_TYPE_2D,
                          depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                          1, 1, k_identity);
    o->ms_stale = 1;
    return 1;
}
static void eng_ms_drop(EngObj* o)
{
    if (o->ms_att) { eng_fb_invalidate_view(o->ms_att); vkDestroyImageView(s_dev, o->ms_att, NULL); }
    if (o->ms_img) { vkDestroyImage(s_dev, o->ms_img, NULL); mem_free(&o->ms_mem); }
    o->ms_att = VK_NULL_HANDLE; o->ms_img = VK_NULL_HANDLE; o->ms_stale = 0;
    memset(&o->ms_mem, 0, sizeof o->ms_mem);
}
/* The same at a rescale, where a submit in flight may still read the twin:
 * its view and image go to the trash instead. */
static void eng_ms_drop_later(EngObj* o)
{
    eng_image_retire(o->ms_img, o->ms_mem);
    eng_view_retire(o->ms_att, s_fence_value + 1);
    o->ms_att = VK_NULL_HANDLE; o->ms_img = VK_NULL_HANDLE; o->ms_stale = 0;
    memset(&o->ms_mem, 0, sizeof o->ms_mem);
}
static VkImageAspectFlags eng_ms_aspect(const EngObj* o)
{
    return o->kind == OBJ_DEPTH ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}
/* eng_ms_refresh's pipelines: one a format at the sample count in use, kept
 * for the twins refreshed every frame. Dropped when the count changes
 * (eng_ms_apply, the device idle) and at release. Past 16 formats the oldest
 * goes, the GPU waited for first: a submit of an earlier frame may still use
 * it (and a new one was made every call before this table had a bound). */
static struct { VkFormat f; u32 n; VkPipeline pso; } s_ms_rpso[16];
static u32 s_ms_rpso_n, s_ms_rpso_next;
static void eng_ms_refresh_pso_release(void)
{
    for (u32 i = 0; i < s_ms_rpso_n; i++)
        if (s_ms_rpso[i].pso) vkDestroyPipeline(s_dev, s_ms_rpso[i].pso, NULL);
    s_ms_rpso_n = s_ms_rpso_next = 0;
}
static VkPipeline eng_ms_refresh_pso(VkFormat f)
{
    for (u32 i = 0; i < s_ms_rpso_n; i++)
        if (s_ms_rpso[i].f == f && s_ms_rpso[i].n == s_ms_n) return s_ms_rpso[i].pso;
    const VkPipeline pso = eng_helper_pso_n(s_helper_ps_copy, f, (VkSampleCountFlagBits)s_ms_n);
    if (!pso) return VK_NULL_HANDLE;
    u32 slot = s_ms_rpso_n;
    if (slot >= 16) {
        slot = s_ms_rpso_next++ % 16u;
        if (s_ms_rpso[slot].pso) {
            vkDeviceWaitIdle(s_dev);
            vkDestroyPipeline(s_dev, s_ms_rpso[slot].pso, NULL);
        }
    } else {
        s_ms_rpso_n++;
    }
    s_ms_rpso[slot].f = f; s_ms_rpso[slot].n = s_ms_n; s_ms_rpso[slot].pso = pso;
    return pso;
}
/* A stale twin: a colour one drawn over with its target, a depth one cleared. */
static void eng_ms_refresh(u32 h)
{
    if (!s_has_dyn_rendering) return;
    EngObj* o = eng_obj(h);
    if (!o || !o->ms_img || !o->ms_stale) return;
    eng_flush_pending_clear(o);
    o->ms_stale = 0;
    render_end();
    if (o->kind == OBJ_DEPTH) {
        img_layout(o->ms_img, &o->ms_layout, eng_ms_aspect(o), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        bar_flush();
        const VkClearDepthStencilValue dv = { 1.0f, 0 };
        VkImageSubresourceRange rg = { eng_ms_aspect(o), 0, 1, 0, 1 };
        vkCmdClearDepthStencilImage(s_cmd, o->ms_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rg);
        s_bar_global = 1;
        return;
    }
    const VkPipeline pso = eng_ms_refresh_pso(o->fmt);
    if (!pso) return;
    obj_layout(o, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    img_layout(o->ms_img, &o->ms_layout, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    bar_flush();
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    ca.imageView = o->ms_att; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    ri.renderArea.extent.width = o->w; ri.renderArea.extent.height = o->h;
    ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    vkCmdBeginRendering(s_cmd, &ri);
    st_pipeline(pso);
    VkViewport vp = { 0.0f, (float)o->h, (float)o->w, -(float)o->h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { o->w, o->h } };
    st_viewport(&vp, &sc, 0);
    st_eds_default();
    st_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    if (eng_helper_set(o, NULL, 0, 0, 0)) vkCmdDraw(s_cmd, 3, 1, 0, 0);
    vkCmdEndRendering(s_cmd);
    s_bar_global = 1;
}
static VkPipeline eng_pso_ms(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > s_pipe_count) return VK_NULL_HANDLE;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (p->psoms[cls]) return p->psoms[cls];
    if (p->failedms[cls] || !p->vs) return VK_NULL_HANDLE;
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (!p->psoms[cls] && !p->failedms[cls]) {
        p->psoms[cls] = p->fs ? eng_build_pso(p, cls, p->fs, (VkSampleCountFlagBits)s_ms_n, 0) : VK_NULL_HANDLE;
        if (!p->psoms[cls]) p->failedms[cls] = 1;
    }
    ReleaseSRWLockExclusive(&s_pipe_lock);
    return p->psoms[cls];
}
/* A new sample count (or off): twins and MSAA builds dropped, the device idle. */
static void eng_ms_apply(int want)
{
    vkDeviceWaitIdle(s_dev);
    eng_ms_refresh_pso_release();   /* one a sample count: the old ones are of no use */
    for (u32 i = 0; i < s_obj_count; i++) eng_ms_drop(&s_obj[i]);
    AcquireSRWLockExclusive(&s_pipe_lock);
    for (u32 i = 0; i < s_pipe_count; i++)
        for (int k = 0; k < 3; k++) {
            if (s_pipe[i].psoms[k]) vkDestroyPipeline(s_dev, s_pipe[i].psoms[k], NULL);
            s_pipe[i].psoms[k] = VK_NULL_HANDLE; s_pipe[i].failedms[k] = 0;
        }
    ReleaseSRWLockExclusive(&s_pipe_lock);
    const VkSampleCountFlags ok = s_props.limits.framebufferColorSampleCounts & s_props.limits.framebufferDepthSampleCounts &
                                  s_props.limits.framebufferStencilSampleCounts;
    u32 n = (u32)want;
    while (n > 1 && !(ok & n)) n >>= 1;
    s_ms_n = n ? n : 1;
    fprintf(stderr, "[RSX vulkan] MSAA %s\n", s_ms_n > 1 ? (s_ms_n == 2 ? "x2" : s_ms_n == 4 ? "x4" : "x8") : "off");
}

/* ---- the HDR plane (RSX_HDR) -----------------------------------------------------
 * As the D3D12 engine's: a host-only target the size of the frame a
 * highlight-plane pipeline (EngPipeline.hdr_plane: a title's own composite,
 * through RSX_FP_OVERRIDE_DIR) draws into, at its second output, while HDR is
 * on -- per pixel, packed in R32G32 uint (rsx_draw_backend.hdr_plane_packed),
 * its HDR colour (RGB9E5) and the 8-bit colour it wrote to the frame. The HDR
 * present reads it for the frame it was drawn beside (s_plane_surface) and
 * shows the HDR colour of the pixels that still show what the plane says.
 * RSX_HDR_HIGHLIGHTS=0 leaves it out. */
static u32 s_plane_obj, s_plane_surface;
/* The plane at w x h (made or made again), for the frame `surface`; 0 if it cannot be. */
static int eng_hdr_plane_ready(u32 surface, u32 w, u32 h)
{
    EngObj* o = eng_obj(s_plane_obj);
    if (!o || o->w != w || o->h != h) {
        if (o) eng_obj_release(NULL, s_plane_obj);   /* freed once the submits that name it have run */
        s_plane_obj = eng_image(OBJ_COLOR, VK_FORMAT_R32G32_UINT, w, h, 1, 1,
                                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        o = eng_obj(s_plane_obj);
        if (!o) { s_plane_obj = 0; return 0; }
        o->gw = o->gh = 0;   /* no guest size: eng_rescale leaves it alone */
        o->view = make_view(o->img, o->fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
        o->att = make_view(o->img, o->fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
        fprintf(stderr, "[rsx engine/vulkan] HDR: plane %ux%u\n", w, h);
    }
    s_plane_surface = surface;
    return 1;
}
/* The pipeline's build with the plane as its second attachment. Not for a
 * pass that needs WPOS undivided (eng_pso_for's other build). */
static VkPipeline eng_pso_plane(u32 pipeline, int cls, int unscaled)
{
    if (!pipeline || pipeline > s_pipe_count) return VK_NULL_HANDLE;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->vs || !p->hdr_plane || p->rt_count != 1 || (unscaled && p->ps_plain && s_scale != 1.0f)) return VK_NULL_HANDLE;
    if (p->psoh[cls]) return p->psoh[cls];
    if (p->failedh[cls]) return VK_NULL_HANDLE;
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (!p->psoh[cls] && !p->failedh[cls]) {
        p->psoh[cls] = p->fs ? eng_build_pso(p, cls, p->fs, VK_SAMPLE_COUNT_1_BIT, 1) : VK_NULL_HANDLE;
        if (!p->psoh[cls]) {
            p->failedh[cls] = 1;
            fprintf(stderr, "[rsx engine/vulkan] HDR: highlight-plane pipeline failed (pipeline %u)\n", pipeline);
        }
    }
    ReleaseSRWLockExclusive(&s_pipe_lock);
    return p->psoh[cls];
}

/* The encoder, RSX_VK_SUBMIT_EVERY records after the last time: what is
 * recorded goes to the GPU, and the submit goes on in another command buffer.
 * Nothing waits for it and nothing signals: the submit's own signal, when it
 * is made, stands behind all that was handed over before it. Where a pass
 * ends by itself, or in the middle of one that has gone on as long again. */
static u32 s_part, s_part_recs; static int s_may_split;
/* The copies into kept buffers (eng_copy_later) up to `upto`, in a command
 * buffer that is submitted ahead of the part's own. A copy's buffer is named
 * by no draw submitted before: one that comes ahead of every draw of its part
 * is in time. */
static u32 s_copied; static int s_pre_open;
static void eng_pre_copies(u32 upto)
{
    if (s_copied == upto) return;
    const VkCommandBuffer pre = s_precmd[s_slot][s_part];
    if (!s_pre_open) {
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(pre, &bi);
        s_pre_open = 1;
    }
    for (; s_copied < upto; s_copied++) {
        const EngStage* st = eng_stage_at(s_copy[s_copied].from);
        if (!st) continue;
        const VkBufferCopy c = { s_copy[s_copied].from - st->base, 0, s_copy[s_copied].bytes };
        vkCmdCopyBuffer(pre, st->buf, s_copy[s_copied].dst, 1, &c);
    }
}
/* What a part is submitted as: its copies, if it has any, and itself. */
static u32 eng_part_buffers(VkCommandBuffer out[2])
{
    if (!s_pre_open) { out[0] = s_cmd; return 1; }
    out[0] = s_precmd[s_slot][s_part]; out[1] = s_cmd;
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
    vkCmdPipelineBarrier(out[0], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    vkEndCommandBuffer(out[0]);
    s_pre_open = 0;
    return 2;
}
static void eng_split(void)
{
    render_end();
    bar_flush();
    vkEndCommandBuffer(s_cmd);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkCommandBuffer cb[2];
    si.commandBufferCount = eng_part_buffers(cb); si.pCommandBuffers = cb;
    const VkResult r = vkQueueSubmit(s_queue, 1, &si, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) { static int n = 0; if (n < 8 && ++n) fprintf(stderr, "[rsx engine/vulkan] early submit failed: %d\n", (int)r); }
    s_cmd = s_cmdbuf[s_slot][++s_part];
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s_cmd, &bi);
    st_reset();
    st_eds_default();
    s_part_recs = 0;
}
static int eng_split_due(u32 times)
{
    return s_may_split && g_vk_submit_every > 0 && s_part + 1 < ENG_PARTS && s_part_recs >= (u32)g_vk_submit_every * times;
}

/* A draw's vertices and indices: in a buffer of their own, or staged. */
typedef struct { VkBuffer vbuf, ibuf; VkDeviceSize voff, ioff; } EngDrawBuffers;
static int eng_draw_buffers(const EngRecord* r, EngDrawBuffers* b)
{
    if (r->vbuf) { b->vbuf = b->ibuf = s_buf[r->vbuf - 1]; b->voff = r->vb_off; b->ioff = r->ib_off; }
    else {
        const EngStage* vst = eng_stage_at(r->vb_off);
        const EngStage* ist = r->index_count ? eng_stage_at(r->ib_off) : vst;
        if (!vst || !ist) return 0;
        b->vbuf = vst->buf; b->voff = r->vb_off - vst->base;
        b->ibuf = ist->buf; b->ioff = r->ib_off - ist->base;
    }
    return b->vbuf != VK_NULL_HANDLE;
}
static void eng_draw_call(const EngRecord* r, const EngDrawBuffers* b)
{
    if (!r->index_count) { vkCmdDraw(s_cmd, r->vertex_count, 1, 0, 0); return; }
    if (b->ioff & 3u) {   /* (the stage and the vertex cache align them) */
        vkCmdBindIndexBuffer(s_cmd, b->ibuf, b->ioff, VK_INDEX_TYPE_UINT32);
        s_st.ib = VK_NULL_HANDLE;
        vkCmdDrawIndexed(s_cmd, r->index_count, 1, 0, 0, 0);
    } else {
        st_indices(b->ibuf);
        vkCmdDrawIndexed(s_cmd, r->index_count, 1, (u32)(b->ioff >> 2), 0, 0);
    }
}

/* The pass a draw goes into, worked out from its record's targets; pso and
 * whether it has the HDR plane with it. 0: nothing to draw into. */
typedef struct {
    EngObj* rto[RSX_BE_MAX_COLOR_TARGETS]; EngObj* z;
    u32 nrt, tw, th, depth, plane;
    int scaled, ms;                 /* scaled: as eng_obj_scale_kind */
    int out;                        /* into a display buffer's frame-size image ("two sizes") */
    VkPipeline pso;
} EngPassOf;

/* The build for a draw into a display buffer's frame-size image: WPOS divided
 * by the frame's scale. One of eng_pso_for's when that is the scene's scale,
 * or 1, or the program does not read WPOS. */
static VkPipeline eng_pso_out(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > __atomic_load_n(&s_pipe_count, __ATOMIC_RELAXED)) return VK_NULL_HANDLE;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->ps_plain || s_out_scale == s_scale) return eng_pso_for(pipeline, cls, 0);
    if (s_out_scale == 1.0f) return eng_pso_for(pipeline, cls, 1);
    { const VkPipeline have = __atomic_load_n(&p->pso2[cls], __ATOMIC_ACQUIRE);
      if (have) return have; }
    if (p->failed2[cls] || !p->vs) return VK_NULL_HANDLE;
    const VkShaderModule fs2 = p->fs2 ? p->fs2 : eng_fp_module_at(p->ps_plain, s_out_scale, 0, NULL);
    VkPipeline pso = fs2 ? eng_build_pso(p, cls, fs2, VK_SAMPLE_COUNT_1_BIT, 0) : VK_NULL_HANDLE;
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (!p->fs2) p->fs2 = fs2;
    if (p->pso2[cls]) { if (pso) vkDestroyPipeline(s_dev, pso, NULL); pso = p->pso2[cls]; }
    else if (!pso) p->failed2[cls] = 1;
    else __atomic_store_n(&p->pso2[cls], pso, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&s_pipe_lock);
    return pso;
}
static VkPipeline eng_pso_pick(u32 pipeline, int cls, int scaled, int out)
{
    return out ? eng_pso_out(pipeline, cls) : eng_pso_for(pipeline, cls, !scaled);
}
/* ... its attachments, their size and the depth target. */
static int eng_pass_targets(const EngRecord* r, EngPassOf* p)
{
    /* Attachments: target A's size rules, as the D3D12 backend. */
    u32 nrt = 0, tw = 0, th = 0;
    for (u32 k = 0; k < r->nrt && k < RSX_BE_MAX_COLOR_TARGETS; k++) {
        EngObj* o = eng_owner(r->rt[k]);
        if (!o || o->kind == OBJ_DEPTH) break;
        if (nrt && (o->w != tw || o->h != th)) break;
        if (!nrt) { tw = o->w; th = o->h; }
        p->rto[nrt] = o;
        nrt++;
    }
    if (nrt != r->nrt) return 0;
    u32 depth = r->depth;
    EngObj* z = eng_owner(depth);
    if (z && z->kind != OBJ_DEPTH) { z = NULL; depth = 0; }
    if (!nrt && !z) return 0;
    const int real_depth = z != NULL;
    if (!z) { depth = eng_fallback_depth(tw, th); z = eng_owner(depth); if (!z) return 0; }
    if (!nrt) { tw = z->w; th = z->h; }
    else { if (z->w < tw) tw = z->w; if (z->h < th) th = z->h; }
    p->z = z; p->nrt = nrt; p->tw = tw; p->th = th; p->depth = depth;
    p->scaled = eng_obj_scale_kind(nrt ? r->rt[0] : depth);
    p->out = nrt && p->rto[0]->is_out;
    p->ms = s_has_dyn_rendering && s_ms_n > 1 && real_depth && eng_ms_ok(z) && z->w == tw && z->h == th;
    return 1;
}
static int eng_pass_of(const EngRecord* r, EngPassOf* p)
{
    if (!eng_pass_targets(r, p)) return 0;
    EngObj* const z = p->z;
    const u32 nrt = p->nrt, tw = p->tw, th = p->th, depth = p->depth;
    const int scaled = p->scaled;
    /* MSAA: a 3D pass whose attachments are all full-size, with equal sizes. */
    int ms = p->ms;
    for (u32 k = 0; ms && k < nrt; k++) ms = eng_ms_ok(eng_owner(r->rt[k]));
    if (ms) {
        ms = eng_ms_make(depth);
        for (u32 k = 0; ms && k < nrt; k++) ms = eng_ms_make(r->rt[k]);
    }
    p->ms = ms;
    p->pso = ms ? eng_pso_ms(r->pipeline, topo_class(r->topology))
                : eng_pso_pick(r->pipeline, topo_class(r->topology), scaled, p->out);
    if (!p->pso) return 0;
    /* A highlight-plane pipeline into one target while HDR is on: the plane
     * as its second attachment, in a rendering instance of its own. */
    p->plane = 0;
    if (!ms && nrt == 1 && s_hdr_on && s_hdr_highlights && s_pipe[r->pipeline - 1].hdr_plane) {
        EngObj* t0 = p->rto[0];
        const VkPipeline ph = p->out ? VK_NULL_HANDLE : eng_pso_plane(r->pipeline, topo_class(r->topology), !scaled);
        if (ph && t0->w >= tw && t0->h >= th && eng_hdr_plane_ready((u32)(t0 - s_obj) + 1, t0->w, t0->h)) {
            p->pso = ph; p->plane = 1;
        }
    }
    if (ms) {
        if (z->pend_clear_ds) z->ms_stale = 0;
        int st = z->ms_stale;
        for (u32 k = 0; k < nrt; k++) {
            EngObj* ko = eng_obj(r->rt[k]);
            if (ko->pend_clear_c) ko->ms_stale = 0;
            st |= ko->ms_stale;
        }
        if (st) {
            for (u32 k = 0; k < nrt; k++) eng_ms_refresh(r->rt[k]);
            eng_ms_refresh(depth);
        }
    } else {
        for (u32 k = 0; k < nrt; k++) if (p->rto[k]->ms_img) p->rto[k]->ms_stale = 1;
    }
    return 1;
}

static void eng_encode_draw(const EngRecord* r)
{
    if (eng_rebind()) { st_reset(); s_pass.valid = 0; }
    /* Into the targets of the last draw, whose pass is still open: all of it
     * is as that draw left it. */
    EngPassOf p;
    int same = s_pass.valid && s_in_render && r->nrt == s_pass.nrt && r->depth == s_pass.depth &&
               !memcmp(r->rt, s_pass.rt, sizeof r->rt) && r->pipeline && r->pipeline <= __atomic_load_n(&s_pipe_count, __ATOMIC_RELAXED) &&
               !(s_hdr_on && s_pipe[r->pipeline - 1].hdr_plane);
    const int known = same;
    if (known) {
        memcpy(p.rto, s_pass.rto, sizeof p.rto);
        p.z = s_pass.z; p.nrt = s_cur_nrt; p.tw = s_cur_tw; p.th = s_cur_th; p.depth = s_cur_depth;
        p.scaled = s_pass.scaled; p.ms = s_cur_ms; p.plane = 0;
        p.out = s_pass.nrt && s_pass.rto[0] && s_pass.rto[0]->is_out;
        p.pso = p.ms ? eng_pso_ms(r->pipeline, topo_class(r->topology))
                     : eng_pso_pick(r->pipeline, topo_class(r->topology), p.scaled, p.out);
        if (!p.pso) return;
    } else if (!eng_pass_of(r, &p)) return;
    const u32 nrt = p.nrt;
    EngObj* const z = p.z;
    const EngPipeline* pp = &s_pipe[r->pipeline - 1];

    const EngStage* vs_st = r->vs_cb_bytes ? eng_stage_at(r->vs_cb_off) : NULL;
    const EngStage* fs_st = r->ps_cb_bytes ? eng_stage_at(r->ps_cb_off) : NULL;
    const u32 vs_id = vs_st ? vs_st->id : 0u, fs_id = fs_st ? fs_st->id : 0u;

    /* The set of the last draw, when nothing that makes it is different (the
     * pass is the same one, so its textures are still in their layout). */
    const int same_set = known && s_st.has_bind && r->bind_seq == s_bind.seq && pp->cube_mask == s_bind.cube &&
                         vs_id == s_bind.vs_id && fs_id == s_bind.fs_id;
    EngSetKey k; u64 h = 0; VkImageView view[20];
    EngObj* tex_obj[20]; u32 ntex = 0;
    int change = 0;
    if (!same_set) {
        /* Textures; a unit naming one of this draw's targets reads the null. */
        memset(&k, 0, sizeof k);
        u32 nulls = pp->cube_mask;
        h = 0xD1B54A32D192ED03ull;
        for (u32 m = r->bmask; m; m &= m - 1u) {
            const u32 u = (u32)__builtin_ctz(m);
            EngObj* v = eng_obj(u < 16 ? r->tex[u] : r->vtex[u - 16]);
            EngObj* o = v ? eng_owner(u < 16 ? r->tex[u] : r->vtex[u - 16]) : NULL;
            int hazard = o && z == o;
            for (u32 t = 0; t < nrt; t++) if (p.rto[t] == o) hazard = 1;
            if (o && v->kind == OBJ_VIEW && v->iid != o->iid) eng_view_follow(v, o);
            if (o && !hazard && v->view) {
                tex_obj[ntex++] = o;
                change |= o->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                k.vid[u] = v->vid;
                view[u] = v->view;
                nulls &= ~(1u << u);
            }
            k.smp[u] = (s16)((u < 16 ? r->samp[u] : r->vsamp[u - 16]) + 1);
            h = key_mix(h, ((u64)(u + 1u) << 56) | ((u64)(u32)k.smp[u] << 32) | k.vid[u]);
        }
        k.cube = nulls & 0xFFFFu;
        k.vs_id = vs_id; k.fs_id = fs_id;
        h = key_mix(h, ((u64)vs_id << 32) | fs_id);
        h = key_mix(h, k.cube);
    }
    for (u32 t = 0; t < ntex; t++)
        if (tex_obj[t]->pend_clear_c || tex_obj[t]->pend_clear_ds)
            eng_flush_pending_clear(tex_obj[t]);
    if (!s_in_render) same = 0;

    /* Layouts: anything to change ends the pass. */
    if (!known) {
        same = s_in_render && s_cur_nrt == nrt + p.plane && s_cur_depth == p.depth && s_cur_tw == p.tw && s_cur_th == p.th && s_cur_ms == p.ms;
        for (u32 t = 0; same && t < nrt; t++) same = s_cur_rt[t] == r->rt[t];
        for (u32 t = 0; t < nrt; t++) change |= obj_needs(p.rto[t], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (p.plane) change |= obj_needs(eng_obj(s_plane_obj), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        change |= obj_needs(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        if (p.ms) {
            for (u32 t = 0; t < nrt; t++) change |= eng_obj(r->rt[t])->ms_layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            change |= z->ms_layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        }
    }
    for (u32 t = 0; t < nrt; t++) if (p.rto[t]->pend_clear_c) { same = 0; break; }
    if (z->pend_clear_ds) same = 0;
    if (!same || change) {
        render_end();
        if (eng_split_due(1)) eng_split();
        for (u32 t = 0; t < nrt; t++) obj_layout(p.rto[t], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (p.plane) obj_layout(eng_obj(s_plane_obj), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        obj_layout(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        if (p.ms) {
            for (u32 t = 0; t < nrt; t++) { EngObj* o = eng_obj(r->rt[t]);
                img_layout(o->ms_img, &o->ms_layout, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); }
            img_layout(z->ms_img, &z->ms_layout, eng_ms_aspect(z), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        }
        for (u32 t = 0; t < ntex; t++) obj_layout(tex_obj[t], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        u32 rts[RSX_BE_MAX_COLOR_TARGETS];
        for (u32 t = 0; t < nrt; t++) rts[t] = r->rt[t];
        if (p.plane) rts[nrt] = s_plane_obj;   /* the next draw that has no plane begins again */
        render_begin(rts, nrt + p.plane, p.depth, p.tw, p.th, p.ms,
                     eng_dc_store_skip(z, p.tw, p.th, p.ms, p.plane, s_enc_i));
    }
    if (!known && !p.plane) {
        memcpy(s_pass.rt, r->rt, sizeof s_pass.rt); s_pass.nrt = r->nrt; s_pass.depth = r->depth;
        memcpy(s_pass.rto, p.rto, sizeof s_pass.rto); s_pass.z = z;
        s_pass.scaled = p.scaled;
        s_pass.valid = 1;
    }

    st_pipeline(p.pso);
    st_topology(topo_vk(r->topology));
    VkViewport vp; VkRect2D sc;
    eng_vp_sc(r, p.scaled, p.tw, p.th, &vp, &sc);
    st_viewport(&vp, &sc, r->stencil_ref);
    st_eds(r->eds_cull, r->eds_front, r->eds_depth_test, r->eds_depth_write, r->eds_depth_func);

    VkDescriptorSet set = s_st.set;
    if (!same_set) {
        set = eng_set_get(&k, h, view);
        if (!set) return;
        s_bind.seq = r->bind_seq; s_bind.cube = pp->cube_mask; s_bind.vs_id = vs_id; s_bind.fs_id = fs_id;
    }
    st_set(set, vs_st ? r->vs_cb_off - vs_st->base : 0u, fs_st ? r->ps_cb_off - fs_st->base : 0u);
    s_st.has_bind = 1;

    /* Vertices and indices: in a buffer of their own, or staged. */
    EngDrawBuffers b;
    if (!eng_draw_buffers(r, &b)) return;
    st_vertices(b.vbuf, b.voff);
    const int query = r->vis && s_q_used < ENG_QUERIES_PER_SLOT;
    s_stats_draws++;
    if (query) vkCmdBeginQuery(s_cmd, s_qpool[s_slot], s_q_used, s_query_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    eng_draw_call(r, &b);
    if (query) {
        vkCmdEndQuery(s_cmd, s_qpool[s_slot], s_q_used);
        const u32 lg = !p.ms ? 0u : s_ms_n == 2 ? 1u : s_ms_n == 4 ? 2u : 3u;
        s_q_vis[s_q_used++] = (r->vis - 1) | (p.scaled == 2 ? ENG_Q_OUT : p.scaled ? ENG_Q_SCALED : 0u) |
                              (lg << ENG_Q_MS_SHIFT);
    }
}

/* The next present pass's t1 (an engine object; the null texture otherwise)
 * and its constants at b1 (n of 16 floats; zeros otherwise -- the HDR pass
 * stages 8, FSR 1.0's two stages 16, a slot is 256 bytes). */
static u32 s_helper_t1; static int s_helper_cb; static u32 s_helper_cb_off;
static void eng_helper_t1(u32 handle) { s_helper_t1 = handle; }
/* `off`: where in the slot the block goes. Two passes of one present (FSR 1.0's
 * EASU and RCAS) both write before the submit runs, so their blocks must not
 * share an address: the second would be what the first read. */
static void eng_helper_constants_at(const float* v, u32 n, u32 off)
{
    u8* base = s_hdr_cb ? mem_ptr(&s_hdr_cb_mem) : NULL;
    if (!base) return;
    float* dst = (float*)(base + s_slot * 256u + off);   /* this slot's: its last submit has run */
    memset(dst, 0, 64);
    memcpy(dst, v, (n < 16 ? n : 16) * sizeof(float));
    s_helper_cb = 1; s_helper_cb_off = off;
}
static void eng_helper_constants(const float* v, u32 n) { eng_helper_constants_at(v, n, 0u); }

/* ---- what a rescale keeps of a frame it cannot remake in place -------------
 *
 * eng_rescale gives every render target a new, empty image. The guest renders
 * ahead of the present (several frames can be recorded before one is shown),
 * so a rescale lands on frames already drawn into the old images and not yet
 * presented; the present of the new, empty one is a black frame -- one for
 * every step, which the eye reads as a flicker.
 *
 * So the image of a target that was presented recently is kept, with the old
 * layout and size, and the present shows it until the new image has been drawn
 * into. The pixels are the very frame that was asked for, at the size it was
 * drawn at (the ladder keeps the aspect, so where it goes on the window is the
 * same), and nothing is copied: one image per display surface, freed the
 * moment the target it belonged to is drawn again or a later rescale needs the
 * slot. */
typedef struct { u32 h; VkImage img; MemAlloc mem; VkImageLayout layout; u32 w, hpx; VkImage now; } EngCarry;
static EngCarry s_carry[4];

static void eng_carry_free(int i)
{
    /* Through the trash (eng_image_retire): a submit made before this point may
     * still read it -- the very frame it was kept for. */
    if (s_carry[i].img) eng_image_retire(s_carry[i].img, s_carry[i].mem);
    memset(&s_carry[i], 0, sizeof s_carry[i]);
}

/* The surfaces presented lately (eng_present): a rescale keeps their images. */
static u32 s_present_ring[4]; static unsigned s_present_ring_n;
static void eng_present_note(u32 h) { s_present_ring[s_present_ring_n++ & 3u] = h; }
static int eng_present_recent(u32 h)
{
    for (int i = 0; i < 4; i++) if (s_present_ring[i] == h) return 1;
    return 0;
}

/* `img`/`mem` are the target's old ones (the caller does not retire them). */
static void eng_carry_put(u32 h, VkImage img, MemAlloc mem, VkImageLayout layout, u32 w, u32 hpx, VkImage now)
{
    int slot = -1, empty = -1;
    for (int i = 0; i < 4; i++) {
        if (s_carry[i].img && s_carry[i].h == h) { eng_carry_free(i); slot = i; break; }
        if (!s_carry[i].img && empty < 0) empty = i;
    }
    if (slot < 0) slot = empty >= 0 ? empty : 0;
    if (s_carry[slot].img) eng_carry_free(slot);
    s_carry[slot].h = h; s_carry[slot].img = img; s_carry[slot].mem = mem;
    s_carry[slot].layout = layout; s_carry[slot].w = w; s_carry[slot].hpx = hpx; s_carry[slot].now = now;
}

/* The carried frame of the target `h`, when `now` is still the image the
 * rescale gave it (another rescale since replaces both). */
/* eng_present's decision for the present that follows (see eng_present). */
static EngCarry* s_present_carry;


static EngCarry* eng_carry_find(u32 h, VkImage now)
{
    for (int i = 0; i < 4; i++)
        if (s_carry[i].img && s_carry[i].h == h && s_carry[i].now == now) return &s_carry[i];
    return NULL;
}

/* The target drew again: what was kept of it is of no use. */
static void eng_carry_drop(u32 h)
{
    for (int i = 0; i < 4; i++) if (s_carry[i].img && s_carry[i].h == h) eng_carry_free(i);
}

/* A present pass: the whole of `src` through `pso` into `dst` (engine
 * objects; `src` RGBA8), linear sampler. */
static void eng_present_pass(VkPipeline pso, u32 src_h, u32 dst_h)
{
    EngObj* src = eng_owner(src_h); EngObj* dst = eng_obj(dst_h);
    EngObj* t1 = eng_obj(s_helper_t1);
    const int cb = s_helper_cb; const u32 cboff = s_helper_cb_off;
    s_helper_t1 = 0; s_helper_cb = 0; s_helper_cb_off = 0;
    if (!src || !dst || !pso) return;
    eng_flush_pending_clear(src);
    if (t1) eng_flush_pending_clear(t1);
    render_end();
    obj_layout(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (t1) obj_layout(t1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    obj_layout(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    const u32 rt[1] = { dst_h };
    render_begin(rt, 1, 0, dst->w, dst->h, 0, 0);
    st_pipeline(pso);
    VkViewport vp = { 0.0f, (float)dst->h, (float)dst->w, -(float)dst->h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { dst->w, dst->h } };
    st_viewport(&vp, &sc, 0);
    st_eds_default();
    st_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    EngObj* const sv = eng_obj(src_h);
    if (sv && sv->kind == OBJ_VIEW) eng_view_follow(sv, src);
    const EngObj* t0 = sv && sv->kind == OBJ_VIEW ? sv : src;
    if (eng_helper_set(t0, t1, ENG_SMP_LINEAR, cb ? ENG_CB_HDR : 0u, cb ? s_slot * 256u + cboff : 0u)) vkCmdDraw(s_cmd, 3, 1, 0, 0);
    render_end();
}

/* The last pass of an upscaled present: the upscaler's output, enlarged (or
 * shown 1:1 with a crop) into the swap chain image, sharpened by RCAS in the
 * same pass. The upscaler leaves its own sharpen step out when this one will
 * run (eng_fsr1_upscale / eng_sgsr2_upscale take `defer_sharpen`), so the
 * frame is written one full-window pass fewer than with the steps apart.
 *
 * The mapping is the blit's below: source texel = (dst pixel - lrect) * scale
 * + src_off, with src_off and scale worked out here exactly as the blit's
 * offsets are, so the picture lands where it did. The source is the upscaler's
 * output at the window's place, so the scale is 1 but for the rounding of a
 * fractional place; the sampler still lands on the blit's texels.
 *
 * RCAS is AMD's (MIT, third_party/fsr1): the same robust contrast-adaptive
 * sharpening as FSR 1.0's, here over texels read with Load at the same
 * positions the separate pass would have used. c1.z is exp2(-stops), what
 * FsrRcasCon puts in its first constant; c1.w is the unsharp mask above
 * RCAS's con=1 at the top of the setting (0 below about half). */
static const char kHelperSwapRcasPS[] =
    "Texture2D<float4> src : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "cbuffer SwapConst : register(b1) { float4 c0; float4 c1; };\n"
    "float3 rcas_tex(int2 p, int2 last) {\n"
    "    return saturate(src.Load(int3(clamp(p, int2(0, 0), last), 0)).rgb);\n"
    "}\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "    float2 spf = c0.xy + (pos.xy - c1.xy) * c0.zw;\n"
    "    uint w, h; src.GetDimensions(w, h);\n"
    "    const int2 last = int2((int)w - 1, (int)h - 1);\n"
    "    const int2 sp = clamp((int2)floor(spf), int2(0, 0), last);\n"
    "    const float2 u = spf / float2((float)w, (float)h);\n"
    "    const float3 e = saturate(src.SampleLevel(smp, u, 0).rgb);\n"
    "    const float3 b = rcas_tex(sp + int2( 0, -1), last);\n"
    "    const float3 d = rcas_tex(sp + int2(-1,  0), last);\n"
    "    const float3 f = rcas_tex(sp + int2( 1,  0), last);\n"
    "    const float3 h4 = rcas_tex(sp + int2( 0,  1), last);\n"
    "    const float3 mn4 = min(min(b, d), min(f, h4));\n"
    "    const float3 mx4 = max(max(b, d), max(f, h4));\n"
    "    const float3 hitMin = min(mn4, e) / max(4.0 * mx4, float3(1e-5, 1e-5, 1e-5));\n"
    "    const float3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, float3(-1e-5, -1e-5, -1e-5));\n"
    "    const float3 lobe3 = max(-hitMin, hitMax);\n"
    "    const float lobe = max(-0.1875, min(max(lobe3.r, max(lobe3.g, lobe3.b)), 0.0)) * c1.z;\n"
    "    const float3 c = saturate((lobe * (b + d + f + h4) + e) / (4.0 * lobe + 1.0));\n"
    "    /* The top of the setting sharpens past RCAS's own con=1 with a small\n"
    "     * unsharp mask over the same neighbours (c1.w; 0 below about half). */\n"
    "    const float3 blur = (b + d + f + h4) * 0.25;\n"
    "    return float4(saturate(c + c1.w * (c - blur)), 1.0);\n"
    "}\n";

/* RSX_PRESENT_MERGE=0: the sharpening stays its own pass (the upscaler's),
 * as before this merge -- for a device that shows an artifact, or an A/B. */
static int eng_present_merge_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_PRESENT_MERGE"); on = !(e && e[0] == '0'); }
    return on;
}

/* The pass's pipeline, for the swap chain's format. state: 0 not made, 1
 * made, -1 could not be made -- not retried for that format, and the caller
 * keeps the separate RCAS pass (or the upscaler's own sharpening). */
static VkShaderModule s_swap_rcas_ps;
static VkPipeline s_swap_rcas_pso;
static VkFormat s_swap_rcas_fmt;
static int s_swap_rcas_state, s_swap_rcas_fail_logged;
static int eng_swap_rcas_pipelines(VkFormat fmt)
{
    if (s_swap_rcas_state && s_swap_rcas_fmt == fmt) return s_swap_rcas_state > 0;
    if (s_swap_rcas_pso) {
        vkDeviceWaitIdle(s_dev);
        vkDestroyPipeline(s_dev, s_swap_rcas_pso, NULL);
        s_swap_rcas_pso = VK_NULL_HANDLE;
    }
    s_swap_rcas_state = -1; s_swap_rcas_fmt = fmt;
    if (!s_swap_rcas_ps)
        s_swap_rcas_ps = eng_module(kHelperSwapRcasPS, RSX_SPV_STAGE_FRAGMENT, "present swap rcas");
    if (s_swap_rcas_ps) s_swap_rcas_pso = eng_helper_pso(s_swap_rcas_ps, fmt);
    if (s_swap_rcas_pso) {
        s_swap_rcas_state = 1;
        fprintf(stderr, "[RSX vulkan] present: sharpening in the swap pass (RCAS, one pass fewer)\n");
    } else if (!s_swap_rcas_fail_logged) {
        s_swap_rcas_fail_logged = 1;
        fprintf(stderr, "[RSX vulkan] present swap RCAS: the pass did not build; "
                        "the upscaler keeps its own sharpening (the glslang log is above)\n");
    }
    return s_swap_rcas_state > 0;
}

/* `src_h` (the upscaler's output, at `lvp`'s size) into the swap chain image
 * `img_index`, inside `lrect` (the part of the place shown), the rest cleared
 * when `part`. `swap_layout` is the image's layout, as the blit path keeps it.
 * RCAS's scale is `scale` (exp2(-stops)); the caller has `s_swap_rcas_pso`
 * built for this format and the source is not carried. */
static int eng_swap_rcas_pass(u32 src_h, u32 img_index, const float lvp[4], const int lrect[4],
                              int part, float scale, float ums, VkImageLayout* swap_layout)
{
    EngObj* src = eng_owner(src_h);
    const VkPipeline pso = s_swap_rcas_pso;
    if (!src || !pso || img_index >= 8 || !s_swap_view[img_index] || !s_hdr_cb) return 0;
    /* The same rounding as the blit's source offsets (below). */
    const float kx = (float)src->w / lvp[2], ky = (float)src->h / lvp[3];
    float sx0 = (float)lroundf((lrect[0] - lvp[0]) * kx);
    float sy0 = (float)lroundf((lrect[1] - lvp[1]) * ky);
    float sx1 = (float)lroundf((lrect[0] + lrect[2] - lvp[0]) * kx);
    float sy1 = (float)lroundf((lrect[1] + lrect[3] - lvp[1]) * ky);
    if (lvp[2] > (float)lrect[2] + 1.0f) {
        const float cx0 = ceilf((lrect[0] - lvp[0]) * kx) + 1.0f;
        const float cx1 = floorf((lrect[0] + lrect[2] - lvp[0]) * kx) - 1.0f;
        if (cx1 > cx0 + 1.0f) { sx0 = cx0; sx1 = cx1; }
    }
    if (lvp[3] > (float)lrect[3] + 1.0f) {
        const float cy0 = ceilf((lrect[1] - lvp[1]) * ky) + 1.0f;
        const float cy1 = floorf((lrect[1] + lrect[3] - lvp[1]) * ky) - 1.0f;
        if (cy1 > cy0 + 1.0f) { sy0 = cy0; sy1 = cy1; }
    }
    /* c0: source offset and the blit's scale; c1: the place shown, RCAS's
     * con and the extra sharpening past con=1 (ums, 0 unless the setting's
     * top half asks for it). */
    const float k[8] = { sx0, sy0,
                         lrect[2] > 0 ? (sx1 - sx0) / (float)lrect[2] : 1.0f,
                         lrect[3] > 0 ? (sy1 - sy0) / (float)lrect[3] : 1.0f,
                         (float)lrect[0], (float)lrect[1], scale, ums };
    {   /* A slot of 256 bytes: FSR 1.0's EASU has 0 and its RCAS 64, SGSR2's
         * block 128, and the RCAS this replaces (deferred) is the one at 64. */
        u8* base = mem_ptr(&s_hdr_cb_mem);
        if (!base) return 0;
        memcpy(base + s_slot * 256u + 64u, k, sizeof k);
    }
    /* The destination rect, clipped to the chain. */
    int x0 = lrect[0], y0 = lrect[1];
    int x1 = x0 + lrect[2], y1 = y0 + lrect[3];
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)s_swap_ext.width) x1 = (int)s_swap_ext.width;
    if (y1 > (int)s_swap_ext.height) y1 = (int)s_swap_ext.height;
    if (x1 <= x0 || y1 <= y0) return 0;
    render_end();
    obj_layout(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    img_layout(s_swap_img[img_index], swap_layout, VK_IMAGE_ASPECT_COLOR_BIT,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    bar_flush();
    if (s_has_dyn_rendering) {
        VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        ca.imageView = s_swap_view[img_index];
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = part ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color.float32[3] = 1.0f;
        VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
        ri.renderArea.extent = s_swap_ext;
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(s_cmd, &ri);
    } else {
        const u8 cload = part ? (u8)VK_ATTACHMENT_LOAD_OP_CLEAR : (u8)VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        const VkRenderPass rp = eng_get_rp(1, &s_swap_fmt, &cload,
                                           VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                           VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                           VK_FORMAT_UNDEFINED, (u8)VK_ATTACHMENT_LOAD_OP_DONT_CARE, 0,
                                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED,
                                           VK_SAMPLE_COUNT_1_BIT);
        const VkFramebuffer fb = rp ? eng_get_fb(rp, 1, &s_swap_view[img_index], s_swap_ext.width, s_swap_ext.height) : VK_NULL_HANDLE;
        if (!rp || !fb) return 0;
        VkClearValue cv; memset(&cv, 0, sizeof cv);
        cv.color.float32[3] = 1.0f;
        VkRenderPassBeginInfo rpbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rpbi.renderPass = rp;
        rpbi.framebuffer = fb;
        rpbi.renderArea.extent = s_swap_ext;
        rpbi.clearValueCount = 1;
        rpbi.pClearValues = &cv;
        vkCmdBeginRenderPass(s_cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    }
    s_in_render = 1;
    s_pass.valid = 0;
    st_pipeline(pso);
    /* The whole chain, the destination rect the part written: the shader
     * turns a pixel of it into the source texel the blit would read. */
    VkViewport vp = { 0.0f, 0.0f, (float)s_swap_ext.width, (float)s_swap_ext.height, 0.0f, 1.0f };
    VkRect2D sc = { { x0, y0 }, { (u32)(x1 - x0), (u32)(y1 - y0) } };
    st_viewport(&vp, &sc, 0);
    st_eds_default();
    st_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    if (eng_helper_set(src, NULL, ENG_SMP_LINEAR, ENG_CB_HDR, s_slot * 256u + 64u))
        vkCmdDraw(s_cmd, 3, 1, 0, 0);
    render_end();
    {   /* Once a process: the pass this replaces, and what it was given. */
        static int said = 0;
        if (!said) {
            said = 1;
            fprintf(stderr, "[RSX vulkan] present: RCAS in the swap pass: %ux%u -> %dx%d at %d,%d (sharp %.2f)\n",
                    src->w, src->h, x1 - x0, y1 - y0, x0, y0, (double)scale);
        }
    }
    return 1;
}

/* A target for a present pass (RGBA8, or the HDR pass's the swap chain's
 * format), remade when the size or format changes. No guest size: nothing
 * treats it as scaled, and eng_rescale leaves it alone. */
static u32 eng_present_target_fmt(u32* slot, u32 w, u32 h, VkFormat fmt)
{
    EngObj* o = eng_obj(*slot);
    if (o && o->w == w && o->h == h && o->fmt == fmt) return *slot;
    if (o) eng_obj_release(NULL, *slot);
    *slot = eng_image(OBJ_COLOR, fmt, w, h, 1, 1,
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    o = eng_obj(*slot);
    if (!o) return 0;
    o->gw = o->gh = 0;
    o->pend_clear_c = 1;
    memset(o->pend_clear_rgba, 0, sizeof o->pend_clear_rgba);
    o->view = make_view(o->img, fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    o->att = make_view(o->img, fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    return *slot;
}
static u32 eng_present_target(u32* slot, u32 w, u32 h) { return eng_present_target_fmt(slot, w, h, VK_FORMAT_R8G8B8A8_UNORM); }

/* The depth resolve passes: the depth plane drawn into a colour snapshot. */
static void eng_encode_depth_resolve(const EngRecord* r)
{
    EngObj* src = eng_owner(r->depth); EngObj* dst = eng_owner(r->resolve_dst);
    const VkPipeline pso = r->resolve_packed ? s_depth_pack_pso : s_depth_pso;
    if (!src || !dst || !pso) return;
    eng_flush_pending_clear(src);
    eng_flush_pending_clear(dst);
    render_end();
    obj_layout(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    obj_layout(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    const u32 rt[1] = { r->resolve_dst };
    render_begin(rt, 1, 0, dst->w, dst->h, 0, 0);
    st_pipeline(pso);
    VkViewport vp = { 0.0f, (float)dst->h, (float)dst->w, -(float)dst->h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { dst->w, dst->h } };
    st_viewport(&vp, &sc, 0);
    st_eds_default();
    st_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    if (!eng_helper_set(src, NULL, 0, 0, 0)) return;
    vkCmdDraw(s_cmd, 3, 1, 0, 0);
    render_end();
}

#include "rsx_vulkan_snapshot_swap.inc"
#include "rsx_vulkan_upscale.inc"

/* The targets made since the last of these, zeroed (eng_clear_new). */
static u32 s_clear_done;
static void eng_encode_new(u32 upto)
{
    for (; s_clear_done < upto; s_clear_done++) {
        EngObj* o = eng_obj(s_clear_new[s_clear_done]);
        if (!o || !o->img) continue;
        if (o->kind == OBJ_DEPTH && s_depth_clear_pass) {
            eng_depth_clear_pass(o, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0.0f, 0);
            continue;
        }
        render_end();
        obj_layout(o, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        bar_flush();
        if (o->kind == OBJ_DEPTH) {
            const VkClearDepthStencilValue dv = { 0.0f, 0 };
            VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1 };
            vkCmdClearDepthStencilImage(s_cmd, o->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rg);
        } else {
            const VkClearColorValue cv = { { 0.0f, 0.0f, 0.0f, 0.0f } };
            VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(s_cmd, o->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rg);
        }
        s_bar_global = 1;
    }
}

/* A submit's records are encoded in order, in as many ranges as it takes:
 * eng_encode_begin, the ranges, eng_encode_end. */
static int s_last_color_copy;
static void eng_encode_begin(void)
{
    s_last_color_copy = -1;
    eng_sy_begin();
    eng_snap_channels_prepare();
    s_in_render = 0; s_pass.valid = 0;
    s_clear_done = 0;
    st_reset();
    st_eds_default();
    s_enc_i = 0;
}
static void eng_encode_range(u32 from, u32 to, u32 clear_new)
{
    eng_encode_new(clear_new);
    s_enc_end = to;
    for (u32 i = from; i < to; i++) {
        const EngRecord* r = &s_rec[i];
        s_enc_i = i;
        eng_snap_channels_note_write(r);
        if (s_sy_n) eng_sy_note(r, i);
        s_part_recs++;
        if (eng_split_due(s_in_render ? 2u : 1u)) eng_split();
        switch (r->kind) {
        case ENG_REC_DRAW:
            eng_encode_draw(r);
            break;
        case ENG_REC_UPLOAD: {
            EngObj* o = eng_owner(r->depth);
            if (o && o->ms_img) o->ms_stale = 1;
            const EngStage* stage = eng_stage_at(r->up_off);
            if (!o || !stage || !stage->buf) break;
            eng_flush_pending_clear(o);
            render_end();
            obj_layout(o, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            bar_flush();
            VkBufferImageCopy c = {0};
            c.bufferOffset = r->up_off - stage->base; c.bufferRowLength = r->up_row_texels; c.bufferImageHeight = r->up_rows_texels;
            c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            c.imageSubresource.mipLevel = r->up_mip; c.imageSubresource.baseArrayLayer = r->up_layer;
            c.imageSubresource.layerCount = 1;
            c.imageExtent.width = r->up_w; c.imageExtent.height = r->up_h; c.imageExtent.depth = 1;
            vkCmdCopyBufferToImage(s_cmd, stage->buf, o->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            s_bar_global = 1;
            break; }
        case ENG_REC_CLEAR_COLOR: {
            EngObj* o = eng_owner(r->rt[0]);
            if (!o || o->kind == OBJ_DEPTH) break;
            int att = -1;
            if (s_in_render) for (u32 k = 0; k < s_cur_nrt; k++) if (eng_owner(s_cur_rt[k]) == o) att = (int)k;
            if (att >= 0 && o->w == s_cur_tw && o->h == s_cur_th) {
                VkClearColorValue cv; memcpy(cv.float32, r->clear_rgba, sizeof cv.float32);
                VkClearAttachment ca = { VK_IMAGE_ASPECT_COLOR_BIT, (u32)att };
                ca.clearValue.color = cv;
                VkClearRect rc = { { { 0, 0 }, { s_cur_tw, s_cur_th } }, 0, 1 };
                vkCmdClearAttachments(s_cmd, 1, &ca, 1, &rc);
                if (o->ms_img && !s_cur_ms) o->ms_stale = 1;
                break;
            }
            if (att >= 0) render_end();
            o->pend_clear_c = 1;
            memcpy(o->pend_clear_rgba, r->clear_rgba, sizeof o->pend_clear_rgba);
            s_st.has_bind = 0;
            break; }
        case ENG_REC_CLEAR_DS:
        case ENG_REC_CLEAR_DS_RECT: {
            EngObj* z = eng_owner(r->depth);
            if (!z || z->kind != OBJ_DEPTH) break;
            VkImageAspectFlags asp = 0;
            if (r->clear_flags & RSX_BE_CLEAR_DEPTH)   asp |= VK_IMAGE_ASPECT_DEPTH_BIT;
            if (r->clear_flags & RSX_BE_CLEAR_STENCIL) asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
            if (!asp) break;
            const int in_active = s_in_render && eng_owner(s_cur_depth) == z;
            if (r->kind == ENG_REC_CLEAR_DS && !in_active &&
                (r->clear_flags & RSX_BE_CLEAR_DEPTH) &&
                ((r->clear_flags & RSX_BE_CLEAR_STENCIL) || !eng_fmt_has_stencil(z->fmt))) {
                z->pend_clear_ds = 1;
                z->pend_clear_ds_flags = (u8)r->clear_flags;
                z->pend_clear_d = r->clear_depth;
                z->pend_clear_s = r->clear_stencil;
                s_st.has_bind = 0;
                break;
            }
            eng_flush_pending_clear(z);
            VkClearDepthStencilValue dv = { r->clear_depth, r->clear_stencil };
            if (r->kind == ENG_REC_CLEAR_DS_RECT || (s_in_render && eng_owner(s_cur_depth) == z)) {
                u32 x = 0, y = 0, w = z->w, h = z->h;
                if (r->kind == ENG_REC_CLEAR_DS_RECT) {
                    x = r->clear_rect[0]; y = r->clear_rect[1]; w = r->clear_rect[2]; h = r->clear_rect[3];
                    if (x >= z->w || y >= z->h) break;
                    if (x + w > z->w) w = z->w - x;
                    if (y + h > z->h) h = z->h - y;
                }
                if (!(s_in_render && eng_owner(s_cur_depth) == z)) {
                    render_end();
                    obj_layout(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                    /* With a twin: a pass on the twin, whose end resolves the
                     * clear into the target as well. */
                    const int zms = z->ms_img && !z->ms_stale;
                    if (zms) img_layout(z->ms_img, &z->ms_layout, eng_ms_aspect(z), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                    render_begin(NULL, 0, r->depth, z->w, z->h, zms, 0);
                }
                if (z->ms_img && !s_cur_ms) z->ms_stale = 1;
                if (x + w > s_cur_tw) w = s_cur_tw > x ? s_cur_tw - x : 0;
                if (y + h > s_cur_th) h = s_cur_th > y ? s_cur_th - y : 0;
                if (!w || !h) break;
                VkClearAttachment ca = { asp, 0 };
                ca.clearValue.depthStencil = dv;
                VkClearRect rc = { { { (int32_t)x, (int32_t)y }, { w, h } }, 0, 1 };
                vkCmdClearAttachments(s_cmd, 1, &ca, 1, &rc);
                break;
            }
            render_end();
            VkImageSubresourceRange rg = { asp, 0, 1, 0, 1 };
            if (s_depth_clear_pass) {
                /* (the twin, cleared below, keeps whether it was stale) */
                const int stale = z->ms_stale;
                eng_depth_clear_pass(z, asp, dv.depth, (u8)dv.stencil);
                z->ms_stale = stale;
            } else {
                obj_layout(z, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                bar_flush();
                vkCmdClearDepthStencilImage(s_cmd, z->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rg);
            }
            if (z->ms_img) {
                img_layout(z->ms_img, &z->ms_layout, eng_ms_aspect(z), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                bar_flush();
                vkCmdClearDepthStencilImage(s_cmd, z->ms_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rg);
            }
            s_bar_global = 1;
            break; }
        case ENG_REC_COLOR_COPY: {
            EngObj* src = eng_owner(r->depth); EngObj* dst = eng_owner(r->resolve_dst);
            if (!src || !dst) break;
            eng_flush_pending_clear(src);
            eng_flush_pending_clear(dst);
            s_snap_stat.asked++;
            if(eng_snap_swap(r)) break;
            if(eng_snap_channels_can_skip(i,src,dst)) {s_snap_skipped[i]=1;s_ch_skipped++;s_snap_stat.reused++;break;}
            VkRect2D dirty = {{0,0},{src->w < dst->w ? src->w : dst->w,src->h < dst->h ? src->h : dst->h}};
            const u64 whole_px=(u64)dirty.extent.width*dirty.extent.height;
            const u32 whole_w=dirty.extent.width,whole_h=dirty.extent.height;
            if(!eng_snap_any_reuse_enabled() || s_ch_valid[(u32)(dst-s_obj)]) eng_snap_copy_rect(i,src,&dirty);
            /* The rectangle is the source's (its scissors): the copy has to
             * fit the snapshot as well, as the whole copy always did. */
            if((u32)dirty.offset.x>=whole_w || (u32)dirty.offset.y>=whole_h) dirty.extent.width=dirty.extent.height=0;
            else {
                if((u32)dirty.offset.x+dirty.extent.width>whole_w) dirty.extent.width=whole_w-(u32)dirty.offset.x;
                if((u32)dirty.offset.y+dirty.extent.height>whole_h) dirty.extent.height=whole_h-(u32)dirty.offset.y;
            }
            if (!dirty.extent.width || !dirty.extent.height) {eng_snap_channels_mark_copy(src,dst,0);s_snap_stat.empty++;break;}
            {const u64 px=(u64)dirty.extent.width*dirty.extent.height;
             s_snap_stat.pixels+=px; if(px<whole_px) s_snap_stat.part++; else s_snap_stat.whole++;}
            static int scoped = -1;
            if (scoped < 0) { const char* e=getenv("RSX_SNAPSHOT_SCOPED_BARRIERS"); scoped=e && !strcmp(e,"1"); }
            const int narrow = scoped && s_ms_n<=1 && !s_hdr_on;
            /* The feedback chain's preceding pass contains exactly one
             * reviewed draw: one colour target, no depth/stencil writes.
             * Its only write is synchronized by src's image barrier.
             * The copy's only write is dst, transitioned before sampling.
             * Keep the general memory barrier for every other case. */
            int only_source = 0;
            if (narrow && i>=2 && s_last_color_copy==(int)i-2 && s_in_render && s_cur_nrt==1 &&
                eng_owner(s_cur_rt[0])==src) {
                const EngRecord* d=&s_rec[i-1];const EngRecord* c0=&s_rec[i-2];
                if(d->kind==ENG_REC_DRAW && d->pipeline && d->pipeline<=s_pipe_count &&
                   d->nrt==1 && eng_owner(d->rt[0])==src &&
                   s_pipe[d->pipeline-1].snapshot_linear_position &&
                   !s_pipe[d->pipeline-1].rs.depth_write && !s_pipe[d->pipeline-1].rs.stencil_enable &&
                   c0->kind==ENG_REC_COLOR_COPY && eng_owner(c0->depth)==src) only_source=1;
            }
            /* The pass that ends here also stored its depth and stencil
              * (render_begin loads and stores them every pass), and the next
              * loads them: with the general barrier gone, that image gets a
              * dependency of its own. */
            EngObj* pass_depth = only_source ? eng_owner(s_cur_depth) : NULL;
            render_end();
            /* A snapshot still in the copy's layout was written by a copy
             * nothing has read since (its draw was dropped): this copy waits
             * for that one. */
            const int after_copy = dst->layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            obj_layout(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            obj_layout(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            if (after_copy) s_bar_global=1;
            else if (only_source) { s_bar_global=0; obj_depend(pass_depth); s_snap_stat.narrow++; }
            bar_flush();
            VkImageCopy c = {0};
            c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
            c.srcOffset.x=c.dstOffset.x=dirty.offset.x;
            c.srcOffset.y=c.dstOffset.y=dirty.offset.y;
            c.extent.width = dirty.extent.width;
            c.extent.height = dirty.extent.height;
            c.extent.depth = 1;
            vkCmdCopyImage(s_cmd, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            eng_snap_channels_mark_copy(src,dst,1);
            eng_sy_whole(r);
            s_last_color_copy=(int)i;
            s_bar_global = narrow ? 0 : 1;
            break; }
        case ENG_REC_DEPTH_RESOLVE:
            eng_encode_depth_resolve(r);
            break;
        /* "two sizes" and the temporal upscalers (rsx_vulkan_upscale.inc) */
        case ENG_REC_RES_TO_OUT:
            eng_encode_res_to_out(r->rt[0], r->resolve_dst);
            break;
        case ENG_REC_UPSCALE:
            eng_encode_upscale(r);
            break;
        case ENG_REC_VELOCITY:
            eng_encode_velocity(r);
            break;
        }
    }
}
static void eng_encode_end(void)
{
    render_end();
    bar_flush();
    eng_snap_channels_finish();
}

/* ---- submit ------------------------------------------------------------------------- */

/* A completed submit: its query counts and the reports waiting on them.
 * Under s_sub_lock: whoever comes second finds them delivered, and a record
 * is free only once its delivery is over. */
static void eng_poll_submits(void)
{
    const int dynres = rsx_dynres_active();   /* RSX_DYNRES: the GPU's time is its second input */
    AcquireSRWLockExclusive(&s_sub_lock);
    for (;;) {
        EngSubmit* s = NULL;
        for (int i = 0; i < ENG_MAX_SUBMITS; i++)
            if (s_sub[i].live && (!s || s_sub[i].fence < s->fence)) s = &s_sub[i];
        if (!s || !fence_done(s->fence)) break;
        if (s->q_count) {
            const u64* p = s_qmap[s->q_slot];
            for (u32 k = 0; k < s->q_count; k++)
                s_vis_count[s->q_vis[k] & ENG_Q_INDEX] += eng_q_count(s->q_vis[k], p[k]);
        }
        for (u32 k = 0; k < s->n_reports; k++)
            rsx_draw_engine_query_result(s->reports[k].index, s_vis_count[s->reports[k].slot]);
        if (s_tspool[s->q_slot]) {
            u64 ts[2] = { 0, 0 };
            if (vkGetQueryPoolResults(s_dev, s_tspool[s->q_slot], 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] > ts[0]) {
                const double ms = (double)(ts[1] - ts[0]) * (double)s_props.limits.timestampPeriod * 1e-6;
                s_stats_gpu += ms;
                if (s->waited) s_stats_gpu_fence += ms;
                if (dynres) rsx_dynres_gpu(ms);   /* RSX_DYNRES: what the GPU took, for the scale */
            }
        }
        free(s->q_vis); free(s->reports);
        memset(s, 0, sizeof *s);
    }
    ReleaseSRWLockExclusive(&s_sub_lock);
}

/* A free record for the next submit; with every one in flight, the oldest
 * once it is done. Nobody else touches a record that is not live, so the
 * walker fills it unlocked and sets it live with eng_sub_live. */
static EngSubmit* eng_sub_take(void)
{
    for (int pass = 0;; pass++) {
        int oldest = 0;
        AcquireSRWLockExclusive(&s_sub_lock);
        for (int i = 0; i < ENG_MAX_SUBMITS; i++) {
            if (!s_sub[i].live) { ReleaseSRWLockExclusive(&s_sub_lock); return &s_sub[i]; }
            if (s_sub[i].fence < s_sub[oldest].fence) oldest = i;
        }
        const u64 f = s_sub[oldest].fence;
        if (pass) {   /* still in flight after its wait: a lost device; it is let go */
            s_sub[oldest].live = 0;
            ReleaseSRWLockExclusive(&s_sub_lock);
            return &s_sub[oldest];
        }
        ReleaseSRWLockExclusive(&s_sub_lock);
        fence_wait(f);
        eng_poll_submits();
    }
}
static void eng_sub_live(EngSubmit* sub, u64 fence)
{
    AcquireSRWLockExclusive(&s_sub_lock);
    sub->fence = fence; sub->live = 1;
    ReleaseSRWLockExclusive(&s_sub_lock);
}

/* A submit's command buffer, on the next slot, opened. */
static int s_cmd_open;
static void eng_cmd_begin(void)
{
    eng_poll_submits();
    s_slot = s_submit_seq % ENG_FRAMES;
    fence_wait(s_slot_fence[s_slot]);
    eng_poll_submits();   /* the slot's query results are read before its queries are reset */
    eng_views_collect();
    eng_old_images_collect();
    vkResetCommandPool(s_dev, s_pool[s_slot], 0);
    s_cmd = s_cmdbuf[s_slot][0];
    s_part = s_part_recs = 0;
    s_up_cb_used = 0;   /* (the upscaler's constants: this slot's areas, its last submit run) */
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s_cmd, &bi);
    /* What the slot's last submit used; the rest has been ready since the pool was made. */
    if (s_q_last[s_slot]) vkCmdResetQueryPool(s_cmd, s_qpool[s_slot], 0, s_q_last[s_slot]);
    s_q_used = 0;
    /* Dynamic resolution can be enabled after startup. Allocate only
     * when this slot is idle, before recording either timestamp. */
    if (!s_tspool[s_slot] && rsx_dynres_active() && s_props.limits.timestampComputeAndGraphics) {
        VkQueryPoolCreateInfo tpi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        tpi.queryType = VK_QUERY_TYPE_TIMESTAMP; tpi.queryCount = 2;
        if (vkCreateQueryPool(s_dev, &tpi, NULL, &s_tspool[s_slot]) != VK_SUCCESS)
            s_tspool[s_slot] = VK_NULL_HANDLE;
    }
    if (s_tspool[s_slot]) {
        vkCmdResetQueryPool(s_cmd, s_tspool[s_slot], 0, 2);
        vkCmdWriteTimestamp(s_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_tspool[s_slot], 0);
    }
    eng_encode_begin();
    s_cmd_open = 1;
}

/* ---- the encoder ---------------------------------------------------------------------
 *
 * Turning records into Vulkan commands is a third of the walker's frame on a
 * slow processor. It needs nothing the walker changes: a record is complete
 * when it is fed, an object, buffer or chunk it names stays until a submit
 * made after it has run, and what encoding keeps (layouts, the open pass, the
 * sets) is the encoder's while it works. So the walker feeds it ENG_FEED
 * records at a time and goes on; a submit waits for it (eng_encoder_join),
 * encodes the records not fed and goes on as it would have. The commands are
 * the same, in the same order.
 *
 * s_fed counts the records ever fed (the walker's to write), s_encoded those
 * encoded (the encoder's): neither is ever set back. Equal, the encoder
 * touches nothing. s_fed_base is s_fed as this submit's first record found
 * it; the walker moves it while they are equal. */
#define ENG_FEED       48u
/* Turns an idle encoder looks for more before it sleeps. Linux: 200 (some
 * 5 us on a Steam Deck); 2000 there was 2% of a core spent looking, at 60 fps
 * in a Chapter 5 fight, and the walker's feed wakes a sleeping encoder at
 * once. RSX_VK_FEED_SPIN sets it. */
#if defined(__linux__) || defined(PS3RECOMP_HOST_CONSOLE)
/* (a console too: the Switch's three cores at 1 GHz have none to spare) */
#define ENG_FEED_SPIN  200u
#else
#define ENG_FEED_SPIN  2000u
#endif

static int s_enc_run = -1;            /* the thread is there (-1: not looked at yet, 0: not used) */
static HANDLE s_enc_thread;
static u32 s_fed, s_encoded, s_fed_base, s_fed_new;
static volatile LONG s_enc_sleeps, s_enc_quit;
static SRWLOCK s_enc_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_enc_cond = CONDITION_VARIABLE_INIT;

#ifdef __ANDROID__
__attribute__((weak)) void dod3_adpf_register_thread(int32_t tid);
__attribute__((weak)) void dod3_adpf_register_thread(int32_t tid) { (void)tid; }
#endif

static DWORD WINAPI eng_encoder_main(LPVOID arg)
{
#ifdef __ANDROID__
    dod3_adpf_register_thread((int32_t)syscall(SYS_gettid));
#endif
    SetThreadPriority(GetCurrentThread(), (int)(intptr_t)arg);   /* the walker's, which waits for it */
    SetThreadDescription(GetCurrentThread(), L"rsx encoder");
    u32 spins = 0, spin_max = ENG_FEED_SPIN;
    { const char* e = getenv("RSX_VK_FEED_SPIN"); if (e && *e) spin_max = (u32)atoi(e); }
    for (;;) {
        const u32 done = s_encoded;
        const u32 fed = __atomic_load_n(&s_fed, __ATOMIC_ACQUIRE);
        if (done != fed) {
            const double t0 = s_stats_every ? eng_now_ms() : 0.0;
            /* The GPU's copies are counted before the stage's: the walker
             * counts the stage's first, so what these read is in those. The
             * other way round a copy fed in between was handed over, by a
             * split, before its source was written. */
            const u32 copies = __atomic_load_n(&s_copy_fed, __ATOMIC_ACQUIRE);
            eng_late_copies(__atomic_load_n(&s_late_fed, __ATOMIC_ACQUIRE));
            eng_pre_copies(copies);
            s_may_split = 1;
            eng_encode_range(done - s_fed_base, fed - s_fed_base, __atomic_load_n(&s_fed_new, __ATOMIC_ACQUIRE));
            s_may_split = 0;
            if (s_stats_every) s_stats_thread += eng_now_ms() - t0;
            __atomic_store_n(&s_encoded, fed, __ATOMIC_RELEASE);
            spins = 0;
            continue;
        }
        if (s_enc_quit) return 0;
        if (++spins < spin_max) { eng_pause(); continue; }
        spins = 0;
        AcquireSRWLockExclusive(&s_enc_lock);
        __atomic_store_n(&s_enc_sleeps, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&s_fed, __ATOMIC_SEQ_CST) == s_encoded && !s_enc_quit)
            SleepConditionVariableSRW(&s_enc_cond, &s_enc_lock, INFINITE, 0);
        __atomic_store_n(&s_enc_sleeps, 0, __ATOMIC_SEQ_CST);
        ReleaseSRWLockExclusive(&s_enc_lock);
    }
}

/* May the records of this submit be encoded before it is made? Not when an
 * encoding looks at records after its own, nor with MSAA or HDR, which look
 * at and make objects the walker does too. */
static int eng_encoder_usable(void)
{
    if (s_enc_run < 0) {
        const char* e = getenv("RSX_VK_ENCODER");
        s_enc_run = 0;
        if (eng_dc_mode() >= 2) {
            /* the store decision looks at the records after the pass */
            fprintf(stderr, "[rsx engine/vulkan] encoder thread: off (RSX_DEPTH_DONT_CARE)\n");
        } else {
            if (!(e && e[0] == '0') && !eng_stage_cpu_copy_enabled()) {
                /* its stack: a pipeline may have to be built on it, by glslang */
                s_enc_thread = CreateThread(NULL, 32u << 20, eng_encoder_main, (LPVOID)(intptr_t)GetThreadPriority(GetCurrentThread()), 0, NULL);
                s_enc_run = s_enc_thread != NULL;
            }
            fprintf(stderr, "[rsx engine/vulkan] encoder thread: %s\n", s_enc_run ? "on" : "off");
        }
    }
    return s_enc_run && s_ms_n <= 1 && !s_hdr_on && s_ready;
}

/* The records made, to the encoder, when there are enough of them. */
static void eng_encoder_feed(void)
{
    if (s_rec_count - (s_fed - s_fed_base) < ENG_FEED || !eng_encoder_usable()) return;
    if (!s_cmd_open) eng_cmd_begin();
    __atomic_store_n(&s_chain_enc, s_chain_n, __ATOMIC_RELEASE);
    __atomic_store_n(&s_fed_new, s_clear_new_n, __ATOMIC_RELEASE);
    __atomic_store_n(&s_late_fed, s_late_made, __ATOMIC_RELEASE);
    __atomic_store_n(&s_copy_fed, s_copy_n, __ATOMIC_RELEASE);
    eng_store_fence();   /* what the walker staged itself: the encoder may hand it to the GPU */
    __atomic_store_n(&s_fed, s_fed_base + s_rec_count, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_enc_sleeps, __ATOMIC_SEQ_CST)) {
        AcquireSRWLockExclusive(&s_enc_lock);
        ReleaseSRWLockExclusive(&s_enc_lock);
        WakeConditionVariable(&s_enc_cond);
    }
}

/* What has been fed is encoded; the encoder touches nothing until it is fed
 * again. */
static void eng_encoder_join(void)
{
    if (__atomic_load_n(&s_encoded, __ATOMIC_ACQUIRE) == s_fed) return;
    const double t0 = s_stats_every ? eng_now_ms() : 0.0;
    for (u32 n = 0; __atomic_load_n(&s_encoded, __ATOMIC_ACQUIRE) != s_fed; n++) {
        if (n < 20000u) eng_pause();
        else SwitchToThread();
    }
    if (s_stats_every) s_stats_join += eng_now_ms() - t0;
}
static void eng_encoder_stop(void)
{
    if (s_enc_run <= 0) { s_enc_run = -1; return; }
    eng_encoder_join();
    AcquireSRWLockExclusive(&s_enc_lock);
    InterlockedExchange(&s_enc_quit, 1);
    ReleaseSRWLockExclusive(&s_enc_lock);
    WakeConditionVariable(&s_enc_cond);
    WaitForSingleObject(s_enc_thread, INFINITE);
    CloseHandle(s_enc_thread);
    s_enc_thread = NULL; s_enc_quit = 0; s_enc_run = -1;
}

static int eng_swapchain_create_ex(int recreate_surface);
static int eng_swapchain_create(void);
static void eng_dump_frame(u32 surface);

#include "rsx_vulkan_fsr.inc"
#include "rsx_vulkan_sgsr2.inc"

static void eng_submit(u32 present_surface, int wait)
{
    if (!s_walker_tid) s_walker_tid = GetCurrentThreadId();
    eng_encoder_join();
    eng_late_copies(s_late_made);
    if (!s_ready) {
        s_vel_pend_n = 0;
        s_rec_count = 0; s_fed_base = s_fed; s_cmd_open = 0; s_enc_dropped0 = s_dropped;
        s_copy_n = s_copied = s_copy_fed = 0; s_pre_open = 0;
        eng_stage_submitted(0); s_vis_npending = 0;
        return;
    }
    if (s_vel_pend_n) eng_vel_flush(1);   /* (object motion: the records hold the draws they repeat) */
    if (!s_rec_count && !present_surface) return;
    if (present_surface) { eng_snap_stats_frame(); eng_stats_present(); }
    if (!s_cmd_open) eng_cmd_begin(); else eng_poll_submits();

    const double enc0 = s_stats_every ? eng_now_ms() : 0.0;
    s_chain_enc = s_chain_n;
    eng_pre_copies(s_copy_n);
    eng_encode_range(s_fed - s_fed_base, s_rec_count, s_clear_new_n);
    eng_encode_end();
    if (present_surface) {
        if (eng_dc_mode() == 1) eng_dc_analyse(s_rec_count);
        eng_dc_stats_frame();
    }
    s_clear_new_n = 0;
    for (u32 i = 0; i < s_clear_late_n; i++) eng_clear_new(s_clear_late[i]);
    s_clear_late_n = 0;
    s_q_last[s_slot] = s_q_used;

    /* Query results into the slot's readback buffer. */
    if (s_q_used) {
        vkCmdCopyQueryPoolResults(s_cmd, s_qpool[s_slot], 0, s_q_used, s_qbuf[s_slot], 0, 8,
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    }

    /* Present: the surface blitted to the swap chain image. */
    u32 img_index = 0; int presenting = 0;
    VkResult ar = VK_SUCCESS;
    if (present_surface && !s_headless) {
        EngObj* src = eng_owner(present_surface);
        EngObj carried_obj; EngCarry* carry = NULL; int carried = 0;
        if (src) {
            eng_flush_pending_clear(src);
            /* A rescale remade this frame's target after it was drawn: its
             * pixels are in the image eng_carry kept, and the new one has
             * never been drawn into. Show the old one (the right frame) until
             * it is. */

            carry = s_present_carry; s_present_carry = NULL;   /* eng_present's decision */
            if (carry) {
                carried_obj = *src;
                carried_obj.img = carry->img; carried_obj.layout = carry->layout;
                carried_obj.w = carry->w; carried_obj.h = carry->hpx;
                carried_obj.view = carried_obj.view2 = carried_obj.att = VK_NULL_HANDLE;
                src = &carried_obj; carried = 1;
            }
            int fg_resume = 0;
#if !defined(_WIN32) && !defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
            fg_resume = __atomic_exchange_n(&s_fg_resume, 0, __ATOMIC_ACQ_REL);
#endif
            if (fg_resume) {
                /* Back from the background: the window's surface is (or is
                 * about to be) a new one, and SDL may not have it yet. The
                 * old chain stays up until a chain over the new surface exists;
                 * the first try waits a moment for SDL to see it. */
                s_surface_lost = 1;
                s_surface_next_try = eng_now_ms() + 150.0;
            }
            if ((s_surface_lost || s_chain_stale || !s_swap || !s_surface) &&
                eng_now_ms() >= s_surface_next_try) {
                /* Nothing here waits for the queue: a present the window no
                 * longer consumes never signals, and the walker would park in
                 * vkDeviceWaitIdle for good (a frozen picture, sound playing
                 * on). Our own timeline fences drain GPU work instead, and a
                 * surface that is not there yet costs only this try. */
                const int anew = s_surface_lost || !s_surface;
                if (eng_swapchain_create_ex(anew) == 0) {
                    s_surface_lost = s_chain_stale = 0;
#ifdef __ANDROID__
                    if (__atomic_exchange_n(&s_fg_turbo_pending, 0, __ATOMIC_ACQ_REL))
                        dod3_android_on_foreground();
#endif
                } else {
                    if (anew) s_surface_lost = 1;
                    s_chain_stale = 1;
                    s_surface_next_try = eng_now_ms() + 250.0;
                }
            }
        }
        /* A carried image has no sampling view for the HDR conversion pass.
         * Hold the last converted frame until a sampleable surface arrives. */
        if (src && !(carried && s_hdr_on) && s_swap && !s_surface_lost && !s_chain_stale) {
#ifdef __ANDROID__
            if (!__atomic_load_n(&s_fg_resume, __ATOMIC_ACQUIRE) &&
                __atomic_exchange_n(&s_fg_turbo_pending, 0, __ATOMIC_ACQ_REL))
                dod3_android_on_foreground();
#endif
            /* A quarter of a second, not two: a surface the compositor is not
             * consuming must not hold the walker, and with no image this frame
             * is left unpresented and the next one asks again. */
            ar = vkAcquireNextImageKHR(s_dev, s_swap, 250000000ull, s_sem_acq[s_slot], VK_NULL_HANDLE, &img_index);
            if (ar == VK_ERROR_SURFACE_LOST_KHR) {
                s_surface_lost = 1;
            } else if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
                s_chain_stale = 1;
            } else if (ar < 0) {
                s_chain_stale = 1;
            } else if (ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR) {
                presenting = 1;
                /* RSX_AA=fxaa first, at the frame's size; then, scaling
                 * down, the area-filtered pass at the window's size
                 * (rsx_present_passes.h), so the blit is 1:1. */
                u32 shown = present_surface;
#ifdef ENG_VK_FG
                if (s_vk_fg && !s_fg_original && !carried && s_fg_surface == present_surface &&
                    src->fmt == VK_FORMAT_R8G8B8A8_UNORM) {
                    EngObj *hl = eng_obj(s_fg_scene), *out = eng_obj(s_fg_output);
                    if (hl && out && hl->w == src->w && hl->h == src->h &&
                        out->w == src->w && out->h == src->h) {
                        render_end();
                        obj_layout(src,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        obj_layout(hl,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        obj_layout(out,VK_IMAGE_LAYOUT_GENERAL);
                        s_bar_global=1;
                        bar_flush();
                        s_fg_consumed=1;
                        s_fg_pair=rsx_vk_interpolate(s_cmd,src->img,hl->img,out->img,src->w,src->h,s_fence_value+1);
                        st_reset();
                        s_pass.valid=0;
                        s_bar_global=1;
                        if (s_fg_pair) shown=s_fg_output;
                    }
                }
#endif
                if (!carried && rsx_aa_mode() == 1 && s_fxaa_pso) {
                    const u32 aa = eng_present_target(&s_aa_obj, src->w, src->h);
                    if (aa) { eng_present_pass(s_fxaa_pso, shown, aa); shown = aa; }
                }
                /* Where the frame goes (rsx_present_layout): the whole of it
                 * at lvp's size, the part in lrect shown. Scaling down, the
                 * area-filtered pass makes it at that size first. */
                float lvp[4]; int lrect[4];
                const int part = rsx_present_layout(src->w, src->h, s_swap_ext.width, s_swap_ext.height, lvp, lrect);
                u32 vw = (u32)(lvp[2] + 0.5f), vh = (u32)(lvp[3] + 0.5f);
                if (vw < 1) vw = 1;
                if (vh < 1) vh = 1;
                /* RSX_UPSCALE=fsr: the frame smaller than its place in the
                 * window is enlarged to it by FSR 1.0 -- EASU, then RCAS --
                 * so the blit below is one tap, and the area-filtered pass is
                 * skipped (it would only blur what FSR just made). An equal or
                 * larger frame keeps the old path: FSR 1.0 is an upscaler. HDR
                 * has its own pass; on any failure the old path stays. */
                int fsr1 = 0, sharp_in_swap = 0;
                /* The sharpening of an upscaled frame runs in the swap pass
                 * below when it can (eng_swap_rcas_pass): one full-window
                 * pass fewer than the upscaler's own RCAS plus the blit. The
                 * upscalers are told to leave their sharpening out then. */
                /* (read only with a present-path upscaler on: the setting is
                 * an environment variable, and this runs every frame) */
                const int up_present = eng_upscaler_on();
                const int sharp_on = up_present == RSX_UPSCALE_FSR1;
                const float sharp_stops = sharp_on ? rsx_fsr_sharpness_stops() : -1.0f;
                /* Above half, the swap pass adds a small unsharp mask over the
                 * RCAS neighbours: RCAS's own con is 1 at the setting's top,
                 * and the extra pass of contrast is what makes it bite. */
                const float sharp_amount = sharp_on ? rsx_upscale_sharpness_amount() : 0.0f;
                const float sharp_ums =
                    sharp_on && !rsx_fsr_sharpness_overridden() && sharp_amount > 0.5f
                        ? 0.40f * powf((sharp_amount - 0.5f) * 2.0f, 1.5f)
                        : 0.0f;
                {   /* What the present path will use, once a change: the drawer
                     * and the settings page apply the amount live. */
                    static float said = -1.0f;
                    if (sharp_stops != said) {
                        said = sharp_stops;
                        fprintf(stderr, "[RSX vulkan] present: sharpness %.2f (%s)\n", (double)sharp_stops,
                                sharp_stops < 0.0f ? "off" : "RCAS");
                    }
                }
                {   /* The upscaler the present path takes: the drawer's and the
                     * settings page's choice, applied live (RSX_UPSCALE_* in
                     * rsx_draw_engine.h: 0 off, 1 FSR 1.0, 3 SGSR2). */
                    static int said_up = 0;   /* (nothing said for none) */
                    const int up_now = up_present;
                    if (up_now != said_up) {
                        said_up = up_now;
                        fprintf(stderr, "[RSX vulkan] present: upscaler %d\n", up_now);
                    }
                }
                int merge_sharp = 0;
                {
                    const int up = eng_upscaler_on();
                    if (!carried && !s_hdr_on && sharp_stops >= 0.0f && eng_present_merge_on() &&
                        up == RSX_UPSCALE_FSR1 &&
                        img_index < 8 && s_swap_view[img_index] &&
                        vw <= 16384 && vh <= 16384 &&
                        (src->w < vw || src->h < vh) &&
                        eng_swap_rcas_pipelines(s_swap_fmt))
                        merge_sharp = 1;
                }
                if (!carried && !s_hdr_on && eng_upscaler_on() == RSX_UPSCALE_FSR1 &&
                    vw <= 16384 && vh <= 16384 &&
                    (src->w < vw || src->h < vh)) {
                    u32 fsr = 0;
                    if (eng_fsr1_upscale(shown, vw, vh, &fsr, merge_sharp)) {
                        shown = fsr; fsr1 = 1; sharp_in_swap = merge_sharp;
                    }
                }
                if (s_hdr_on && s_present_hdr_pso && vw <= 16384 && vh <= 16384) {
                    /* RSX_HDR: the HDR pass -- decoded, area-averaged, the
                     * highlights -- at that size in the swap chain's format,
                     * then the same blit. */
                    const u32 ho = eng_present_target_fmt(&s_hdr_obj, vw, vh, s_swap_fmt);
                    if (ho) {
                        const EngObj* pl = eng_obj(s_plane_obj);
                        const int hl = s_hdr_highlights && pl && s_plane_surface &&
                                       eng_owner(s_plane_surface) == src && pl->w == src->w && pl->h == src->h;
                        static int dbg = -1;   /* RSX_HDR_DEBUG=1: the plane shown (kPresentHdrHLSL) */
                        if (dbg < 0) { const char* e = getenv("RSX_HDR_DEBUG"); dbg = e && *e && *e != '0'; }
                        const float k[8] = { s_hdr_white / 80.0f, s_hdr_peak / 80.0f, s_hdr_srgb ? 1.0f : 0.0f,
                                             hl ? (dbg ? 2.0f : 1.0f) : 0.0f, s_hdr_pq ? 1.0f : 0.0f, s_hdr_hue,
                                             s_hdr_sat, s_hdr_contrast };
                        eng_helper_constants(k, 8);
                        if (hl) eng_helper_t1(s_plane_obj);
                        eng_present_pass(s_present_hdr_pso, shown, ho);
                        shown = ho;
                    }
                } else if (!carried && !fsr1 && s_area_pso && vw <= 16384 && vh <= 16384 &&
                    (src->w > vw + vw / 4 || src->h > vh + vh / 4)) {
                    const u32 ar2 = eng_present_target(&s_area_obj, vw, vh);
                    if (ar2) { eng_present_pass(s_area_pso, shown, ar2); shown = ar2; }
                }
                VkImageLayout sl = VK_IMAGE_LAYOUT_UNDEFINED;
                if (sharp_in_swap && fsr1 &&
                    eng_swap_rcas_pass(shown, img_index, lvp, lrect, part,
                                       exp2f(-sharp_stops), sharp_ums, &sl)) {
                    /* The upscaler's output, sharpened as it goes into the
                     * swap chain image: the RCAS pass it left out, and the
                     * unsharp mask at the setting's top. */
                } else {
                    if (!carried && shown != present_surface) src = eng_obj(shown);
                    obj_layout(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                    if (carried && carry) carry->layout = src->layout;   /* where a later present finds it */
                    img_layout(s_swap_img[img_index], &sl, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    bar_flush();
                    if (part) {
                        const VkClearColorValue black = { { 0.0f, 0.0f, 0.0f, 1.0f } };
                        const VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                        vkCmdClearColorImage(s_cmd, s_swap_img[img_index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
                    }
                    /* lrect, in the source's pixels */
                    const float kx = (float)src->w / lvp[2], ky = (float)src->h / lvp[3];
                    const float fx0 = (lrect[0] - lvp[0]) * kx, fy0 = (lrect[1] - lvp[1]) * ky;
                    const float fx1 = (lrect[0] + lrect[2] - lvp[0]) * kx, fy1 = (lrect[1] + lrect[3] - lvp[1]) * ky;
                    int32_t sx0 = (int32_t)(fx0 + 0.5f), sy0 = (int32_t)(fy0 + 0.5f);
                    int32_t sx1 = (int32_t)(fx1 + 0.5f), sy1 = (int32_t)(fy1 + 0.5f);
                    if (lvp[2] > (float)lrect[2] + 1.0f) {
                        const int32_t cx0 = (int32_t)ceilf(fx0);
                        const int32_t cx1 = (int32_t)floorf(fx1);
                        if (cx1 > cx0) { sx0 = cx0; sx1 = cx1; }
                    }
                    if (lvp[3] > (float)lrect[3] + 1.0f) {
                        const int32_t cy0 = (int32_t)ceilf(fy0);
                        const int32_t cy1 = (int32_t)floorf(fy1);
                        if (cy1 > cy0) { sy0 = cy0; sy1 = cy1; }
                    }
                    if (sx0 < 0) sx0 = 0;
                    if (sy0 < 0) sy0 = 0;
                    if (sx1 > (int32_t)src->w) sx1 = (int32_t)src->w;
                    if (sy1 > (int32_t)src->h) sy1 = (int32_t)src->h;
                    VkImageBlit bl = {0};
                    bl.srcSubresource.aspectMask = bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    bl.srcSubresource.layerCount = bl.dstSubresource.layerCount = 1;
                    bl.srcOffsets[0].x = sx0; bl.srcOffsets[0].y = sy0;
                    bl.srcOffsets[1].x = sx1; bl.srcOffsets[1].y = sy1; bl.srcOffsets[1].z = 1;
                    bl.dstOffsets[0].x = lrect[0]; bl.dstOffsets[0].y = lrect[1];
                    bl.dstOffsets[1].x = lrect[0] + lrect[2]; bl.dstOffsets[1].y = lrect[1] + lrect[3]; bl.dstOffsets[1].z = 1;
                    vkCmdBlitImage(s_cmd, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_swap_img[img_index],
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
                }
                /* The port's overlay (rsx_overlay_set), over the frame in the
                 * window's image: the image a colour attachment for it, its
                 * last work before the present. Nothing when none is set. */
                { void* ou = NULL;
                  const rsx_overlay_fn of = rsx_overlay_get(&ou);
                  if (of && img_index < 8 && s_swap_view[img_index]) {
                      img_layout(s_swap_img[img_index], &sl, VK_IMAGE_ASPECT_COLOR_BIT,
                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                      bar_flush();
                      rsx_overlay_frame f;
                      memset(&f, 0, sizeof f);
                      f.api = RSX_OVERLAY_VULKAN;
                      f.width = s_swap_ext.width; f.height = s_swap_ext.height;
                      f.frames_in_flight = ENG_FRAMES;
                      f.device = (void*)s_dev; f.queue = (void*)s_queue; f.list = (void*)s_cmd;
                      f.format = (u32)s_swap_fmt;
                      f.target = (u64)(uintptr_t)s_swap_view[img_index];
                      f.instance = (void*)s_inst; f.physical_device = (void*)s_phys;
                      f.queue_family = s_qfam; f.image_count = s_swap_n;
                      f.get_instance_proc_addr = (void*)vkGetInstanceProcAddr;
                      f.image = (u64)(uintptr_t)s_swap_img[img_index];
                      of(&f, ou);
                  } }
                img_layout(s_swap_img[img_index], &sl, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
                bar_flush();
            }
        }
    }
    if (s_tspool[s_slot]) vkCmdWriteTimestamp(s_cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_tspool[s_slot], 1);
    vkEndCommandBuffer(s_cmd);
    if (s_stats_every) {
        s_stats_encode += eng_now_ms() - enc0;
        s_stats_submits++; s_stats_records += s_rec_count; s_stats_queries += s_q_used;
    }

    EngSubmit* sub = eng_sub_take();
    memset(sub, 0, sizeof *sub);
    sub->q_slot = s_slot; sub->q_count = s_q_used; sub->waited = wait;
    if (s_q_used) { sub->q_vis = (u32*)malloc(s_q_used * sizeof(u32)); if (sub->q_vis) memcpy(sub->q_vis, s_q_vis, s_q_used * sizeof(u32)); else sub->q_count = 0; }
    if (s_vis_npending) {
        sub->reports = (EngVisReport*)malloc(s_vis_npending * sizeof(EngVisReport));
        if (sub->reports) { memcpy(sub->reports, s_vis_pending, s_vis_npending * sizeof(EngVisReport)); sub->n_reports = s_vis_npending; }
        s_vis_npending = 0;
    }

    const u64 f = ++s_fence_value;
    VkSemaphore sig[2] = { s_timeline, presenting ? s_sem_done[img_index] : VK_NULL_HANDLE };
    const u64 sigv[2] = { f, 0 };
    VkTimelineSemaphoreSubmitInfo ts = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
    ts.signalSemaphoreValueCount = presenting ? 2 : 1; ts.pSignalSemaphoreValues = sigv;
    const u64 waitv = 0;
    ts.waitSemaphoreValueCount = presenting ? 1 : 0; ts.pWaitSemaphoreValues = &waitv;
    VkPipelineStageFlags wstage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.pNext = &ts;
    si.waitSemaphoreCount = presenting ? 1 : 0; si.pWaitSemaphores = &s_sem_acq[s_slot]; si.pWaitDstStageMask = &wstage;
    VkCommandBuffer cb[2];
    si.commandBufferCount = eng_part_buffers(cb); si.pCommandBuffers = cb;
    si.signalSemaphoreCount = presenting ? 2 : 1; si.pSignalSemaphores = sig;
    const double sub0 = s_stats_every ? eng_now_ms() : 0.0;
    const VkResult sr = vkQueueSubmit(s_queue, 1, &si, VK_NULL_HANDLE);
    if (s_stats_every) s_stats_submit += eng_now_ms() - sub0;
    if (sr != VK_SUCCESS) {
        static int n = 0;
        if (n < 8 && ++n) fprintf(stderr, "[rsx engine/vulkan] submit failed: %d\n", (int)sr);
        if (sr == VK_ERROR_DEVICE_LOST) s_ready = 0;
    }
    s_slot_fence[s_slot] = f;
    eng_sub_live(sub, f);
    eng_stage_submitted(f);
    s_rec_count = 0; s_fed_base = s_fed; s_cmd_open = 0; s_enc_dropped0 = s_dropped;
    s_copy_n = s_copied = s_copy_fed = 0;
    s_submit_seq++;

    if (presenting) {
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &s_sem_done[img_index];
        pi.swapchainCount = 1; pi.pSwapchains = &s_swap; pi.pImageIndices = &img_index;
#ifdef ENG_VK_FG
        if (s_fg_original || s_fg_pair) {
            /* At most one pair per two refreshes, including when the
             * game's own cap is disabled. A slower game sets the spacing
             * instead. Never catch up after a stalled or skipped frame. */
            static double refresh_ms, next_check;
            double now=eng_now_ms();
            if (now>=next_check) {
                MONITORINFOEXW mi={0};
                DEVMODEW dm={0};
                mi.cbSize=sizeof mi;
                dm.dmSize=sizeof dm;
                if (GetMonitorInfoW(MonitorFromWindow(s_hwnd,MONITOR_DEFAULTTONEAREST),(MONITORINFO*)&mi) &&
                    EnumDisplaySettingsW(mi.szDevice,ENUM_CURRENT_SETTINGS,&dm) &&
                    dm.dmDisplayFrequency>=40 && dm.dmDisplayFrequency<=1000)
                    refresh_ms=1000.0/dm.dmDisplayFrequency;
                next_check=now+2000.0;
            }
            const double target=s_fg_last+(s_fg_original ? s_fg_period : 2.0*refresh_ms);
            if (target>now && target-now<51.0) {
                if (target-now>1.0) Sleep((DWORD)(target-now));
                while ((now=eng_now_ms())<target) SwitchToThread();
            }
            if (!s_fg_original) {
                double dt=now-s_fg_last;
                s_fg_period=dt>1.0 && dt<50.0 ? dt*0.5 : refresh_ms;
                s_fg_last=now;
            }
        } else
#endif
        rsx_present_pace();   /* shown when its turn comes (rsx_present_pace.h) */
        const VkResult pr = vkQueuePresentKHR(s_queue, &pi);
#ifdef ENG_VK_FG
        if (s_fg_pair && pr==VK_SUCCESS) {
            static unsigned generated;
            if (++generated==1 || generated%120==0)
                fprintf(stderr,"[RSX vulkan] FSR frame generation: %u interpolated frames presented, %ux%u%s, pair spacing %.2f ms\n",
                        generated,s_swap_ext.width,s_swap_ext.height,s_hdr_on ? " HDR":"",s_fg_period);
        }
#endif
        int remake = pr < 0 || pr == VK_SUBOPTIMAL_KHR;
#if defined(__ANDROID__)
        /* An unturned chain (eng_swapchain_create) is "suboptimal" on every
         * present while the surface is turned: remade only when the window's
         * size has moved off the one it was made for. */
        if (pr == VK_SUBOPTIMAL_KHR && s_swap_unturned) {
            int w = 0, h = 0;
            if (s_hwnd) SDL_GetWindowSizeInPixels(s_hwnd, &w, &h);
            remake = w > 0 && h > 0 && (w != s_swap_win_w || h != s_swap_win_h);
        }
#endif
        if (pr == VK_ERROR_SURFACE_LOST_KHR) {
            s_surface_lost = 1;   /* a new surface, then a chain over it */
        } else if (remake) {
            /* Out of date, suboptimal, or a present that failed: remake the
             * chain at the next present (over the same surface when that one
             * is still good). No wait here: see the acquire above. */
            s_chain_stale = 1;
        }
        if (f > ENG_INFLIGHT) fence_wait(f - ENG_INFLIGHT);
    }
    if (wait || (present_surface && s_headless)) fence_wait(f);
    if (s_dropped) {
        fprintf(stderr, "[rsx engine/vulkan] dropped %u record(s) (cap %d)\n", s_dropped, ENG_MAX_RECORDS);
        s_dropped = 0;
    }
    eng_poll_submits();
    eng_collect_retired();
    eng_collect_retired_buffers();
}

static void eng_submit_and_wait(void* user, u32 reason) { (void)user; (void)reason; eng_submit(0, 1); }

/* ---- the query fence without the wait (RSX_QUERY_ASYNC) ------------------------------
 * rsx_draw_backend.submit_fenced: the query fence's submit goes to the GPU and
 * the walker goes on. A thread of the engine's waits for it on the timeline,
 * delivers its reports and every earlier submit's (eng_poll_submits), then
 * calls the draw engine back, which lands the title's label -- one job after
 * another, in the order they came. Without that thread the wait is the
 * walker's, as in submit_and_wait. */
#define ENG_QA_JOBS 8
typedef struct { u64 fence; void (*done)(void*); void* arg; } EngQaJob;
static EngQaJob s_qa_job[ENG_QA_JOBS];
static u32 s_qa_head, s_qa_tail;                 /* under s_qa_lock */
static SRWLOCK s_qa_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_qa_cond = CONDITION_VARIABLE_INIT;   /* a job in, a job out, the end */
static HANDLE s_qa_thread;
static volatile LONG s_qa_quit;
static int s_qa_state;                           /* 0 not tried, 1 running, -1 could not start */

/* Until the GPU is past v -- or the device is lost, or the end is asked for
 * with work that will not finish: what is owed then lands as it stands. A
 * console looks at the timeline as fence_wait does (fence_poll), not the
 * walker's time though. */
static void eng_qa_wait(u64 v)
{
    if (fence_done(v)) return;
    LARGE_INTEGER qf, q0; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
    if (fence_poll(v, q0, qf)) return;
    VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
    wi.semaphoreCount = 1; wi.pSemaphores = &s_timeline; wi.pValues = &v;
    for (;;) {
        const VkResult r = vkWaitSemaphores(s_dev, &wi, 2000000000ull);
        if (r != VK_TIMEOUT) return;             /* done, or a lost device */
        if (__atomic_load_n(&s_qa_quit, __ATOMIC_ACQUIRE) || !s_ready) return;
    }
}
static DWORD WINAPI eng_qa_main(LPVOID arg)
{
    (void)arg;
    AcquireSRWLockExclusive(&s_qa_lock);
    for (;;) {
        while (s_qa_head == s_qa_tail && !s_qa_quit)
            SleepConditionVariableSRW(&s_qa_cond, &s_qa_lock, INFINITE, 0);
        if (s_qa_head == s_qa_tail) break;       /* the end, with nothing owed */
        const EngQaJob j = s_qa_job[s_qa_head % ENG_QA_JOBS];
        ReleaseSRWLockExclusive(&s_qa_lock);
        eng_qa_wait(j.fence);
        eng_poll_submits();                      /* its reports, after every earlier submit's */
        j.done(j.arg);
        AcquireSRWLockExclusive(&s_qa_lock);
        s_qa_head++;
        WakeAllConditionVariable(&s_qa_cond);    /* a walker waiting for room */
    }
    ReleaseSRWLockExclusive(&s_qa_lock);
    return 0;
}
static int eng_qa_start(void)
{
    if (s_qa_state) return s_qa_state > 0;
    s_qa_state = -1;
    s_qa_quit = 0; s_qa_head = s_qa_tail = 0;
    s_qa_thread = CreateThread(NULL, 0, eng_qa_main, NULL, 0, NULL);
    if (!s_qa_thread) return 0;
    SetThreadPriority(s_qa_thread, THREAD_PRIORITY_HIGHEST);   /* asleep but for a moment a fence */
    s_qa_state = 1;
    return 1;
}
/* After the GPU is idle: every job lands, then the thread ends. */
static void eng_qa_stop(void)
{
    if (s_qa_thread) {
        AcquireSRWLockExclusive(&s_qa_lock);
        InterlockedExchange(&s_qa_quit, 1);
        ReleaseSRWLockExclusive(&s_qa_lock);
        WakeAllConditionVariable(&s_qa_cond);
        WaitForSingleObject(s_qa_thread, INFINITE);
        CloseHandle(s_qa_thread); s_qa_thread = NULL;
    }
    s_qa_head = s_qa_tail = 0; s_qa_quit = 0; s_qa_state = 0;
}
static void eng_submit_fenced(void* user, void (*done)(void* arg), void* arg)
{
    (void)user;
    if (!eng_qa_start()) { eng_submit(0, 1); done(arg); return; }
    eng_submit(0, 0);
    const u64 f = s_fence_value;                 /* this submit's; with nothing to submit, the last one's */
    AcquireSRWLockExclusive(&s_qa_lock);
    if (s_qa_head == s_qa_tail && fence_done(f)) {   /* nothing owed before it, and done: it lands now */
        ReleaseSRWLockExclusive(&s_qa_lock);
        eng_poll_submits();
        done(arg);
        return;
    }
    while (s_qa_tail - s_qa_head >= ENG_QA_JOBS) SleepConditionVariableSRW(&s_qa_cond, &s_qa_lock, INFINITE, 0);
    EngQaJob* j = &s_qa_job[s_qa_tail % ENG_QA_JOBS];
    j->fence = f; j->done = done; j->arg = arg;
    s_qa_tail++;
    ReleaseSRWLockExclusive(&s_qa_lock);
    WakeAllConditionVariable(&s_qa_cond);
}

/* ---- readback and present ------------------------------------------------------------- */

static VkBuffer s_rb_buf; static MemAlloc s_rb_mem; static u32 s_rb_cap;

static void eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h, void* out, u32 out_pitch)
{
    (void)user;
    surface = eng_frame_handle(surface);   /* "two sizes": a display buffer's frame may be its frame-size image */
    EngObj* o = eng_owner(surface);
    if (!o || !out || !out_pitch || !w || !h || !s_ready || o->kind == OBJ_DEPTH) return;
    if (s_cmd_open) eng_submit(0, 1);   /* what is encoded knows the target's layout */
    const u32 gw = w, gh = h;
    const int scaled = o->gw && o->gh && (o->gw != o->w || o->gh != o->h);
    if (scaled) {
        if (x + w > o->gw || y + h > o->gh) return;
        const u32 x0 = (u32)((u64)x * o->w / o->gw), x1 = (u32)((u64)(x + w) * o->w / o->gw);
        const u32 y0 = (u32)((u64)y * o->h / o->gh), y1 = (u32)((u64)(y + h) * o->h / o->gh);
        x = x0; y = y0; w = x1 > x0 ? x1 - x0 : 1u; h = y1 > y0 ? y1 - y0 : 1u;
    }
    if (x + w > o->w || y + h > o->h) return;
    const u32 bpp = eng_bpp(o->fmt);
    const u32 pitch = w * bpp;
    const u32 need = pitch * h;
    if (need > s_rb_cap) {
        if (s_rb_buf) { vkDestroyBuffer(s_dev, s_rb_buf, NULL); mem_free(&s_rb_mem); }
        s_rb_buf = make_buffer(need, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               READ_MEM, &s_rb_mem);
        if (!s_rb_buf) s_rb_buf = make_buffer(need, VK_BUFFER_USAGE_TRANSFER_DST_BIT, HOST_MEM, &s_rb_mem);
        s_rb_cap = s_rb_buf ? need : 0;
        if (!s_rb_buf) return;
    }
    fence_wait(s_fence_value);
    vkResetCommandPool(s_dev, s_aux_pool, 0);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s_aux_cmd, &bi);
    VkCommandBuffer saved = s_cmd; s_cmd = s_aux_cmd;
    eng_flush_pending_clear(o);
    obj_layout(o, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    s_bar_global = 1;
    bar_flush();
    /* RSX_VK_READBACK_STRIPES=<n> (1..16, default 1): the copy as n regions
     * side by side. The same bytes arrive either way; it is for a driver, or
     * an emulator of the GPU under it, whose copy of a whole drawn image goes
     * wrong where a part's does not (docs/SWITCH.md has the case). */
    static int stripes = 0;
    if (!stripes) {
        const char* e = getenv("RSX_VK_READBACK_STRIPES");
        stripes = e ? atoi(e) : 1;
        if (stripes < 1) stripes = 1;
        if (stripes > 16) stripes = 16;
    }
    VkBufferImageCopy c[16]; u32 nc = 0;
    for (u32 k = 0; k < (u32)stripes; k++) {
        const u32 x0 = (u32)((u64)w * k / (u32)stripes), x1 = (u32)((u64)w * (k + 1) / (u32)stripes);
        if (x1 == x0) continue;
        VkBufferImageCopy* r = &c[nc++];
        memset(r, 0, sizeof *r);
        r->bufferOffset = (VkDeviceSize)x0 * bpp;
        if (stripes > 1) { r->bufferRowLength = w; r->bufferImageHeight = h; }
        r->imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; r->imageSubresource.layerCount = 1;
        r->imageOffset.x = (int32_t)(x + x0); r->imageOffset.y = (int32_t)y;
        r->imageExtent.width = x1 - x0; r->imageExtent.height = h; r->imageExtent.depth = 1;
    }
    vkCmdCopyImageToBuffer(s_cmd, o->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_rb_buf, nc, c);
    s_bar_global = 1; bar_flush();
    s_cmd = saved;
    vkEndCommandBuffer(s_aux_cmd);
    const u64 f = ++s_fence_value;
    VkTimelineSemaphoreSubmitInfo ts = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
    ts.signalSemaphoreValueCount = 1; ts.pSignalSemaphoreValues = &f;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.pNext = &ts; si.commandBufferCount = 1; si.pCommandBuffers = &s_aux_cmd;
    si.signalSemaphoreCount = 1; si.pSignalSemaphores = &s_timeline;
    vkQueueSubmit(s_queue, 1, &si, VK_NULL_HANDLE);
    fence_wait(f);
    const u8* p = mem_ptr(&s_rb_mem);
    if (!p) return;
    if (!scaled) {
        for (u32 r = 0; r < h; r++) memcpy((u8*)out + (size_t)r * out_pitch, p + (size_t)r * pitch, (size_t)w * bpp);
    } else {
        for (u32 r = 0; r < gh; r++) {
            const u8* srow = p + (size_t)(((u64)r * h + h / 2) / gh) * pitch;
            u8* drow = (u8*)out + (size_t)r * out_pitch;
            for (u32 c2 = 0; c2 < gw; c2++)
                memcpy(drow + (size_t)c2 * bpp, srow + (size_t)(((u64)c2 * w + w / 2) / gw) * bpp, bpp);
        }
    }
}

static const char* env2(const char* a, const char* b)
{
    const char* v = getenv(a);
    if (!v || !*v) v = getenv(b);
    return (v && *v) ? v : NULL;
}
/* RSX_REPLAY_DUMP_PATH, PS3RECOMP_FRAME_GRAB and PS3RECOMP_FRAME_DUMP, as the
 * D3D12 backend's eng_dump_frame. */
static void eng_dump_frame_to(u32 surface, const char* path)
{
    EngObj* o = eng_owner(surface);
    if (!o || o->fmt != VK_FORMAT_R8G8B8A8_UNORM) return;
    if (!path) path = getenv("RSX_REPLAY_DUMP_PATH");
    if (path && !*path) path = NULL;
    char seqpath[1024], grab_req[1024], grab_tmp[1024], grab_out[1024];
    int grabbing = 0;
    static const char* grab = (const char*)1;
    if (grab == (const char*)1) grab = env2("PS3RECOMP_FRAME_GRAB", "PS3RECOMP_METAL_FRAME_GRAB");
    if (!path && grab) {
        snprintf(grab_req, sizeof grab_req, "%s.req", grab);
        if (_access(grab_req, 0) == 0) {
            snprintf(grab_tmp, sizeof grab_tmp, "%s.ppm.tmp", grab);
            snprintf(grab_out, sizeof grab_out, "%s.ppm", grab);
            path = grab_tmp; grabbing = 1;
        }
    }
    if (!path) {
        static const char* dump = (const char*)1;
        if (dump == (const char*)1) dump = env2("PS3RECOMP_FRAME_DUMP", "PS3RECOMP_METAL_FRAME_DUMP");
        if (!dump) return;
        static unsigned frame, every; static int seq = -1;
        if (!every) { const char* e = env2("PS3RECOMP_FRAME_EVERY", "PS3RECOMP_METAL_FRAME_EVERY"); every = e ? (unsigned)atoi(e) : 120u; if (!every) every = 120u; }
        if (seq < 0) seq = env2("PS3RECOMP_FRAME_SEQ", "PS3RECOMP_METAL_FRAME_SEQ") ? 1 : 0;
        if ((++frame % every) != 0) return;
        path = dump;
        if (seq) { snprintf(seqpath, sizeof seqpath, "%s.%06u.ppm", dump, frame); path = seqpath; }
    }
    const u32 w = o->gw ? o->gw : o->w, h = o->gh ? o->gh : o->h;
    if (!w || !h || w > 16384 || h > 16384) return;
    u8* rgba = (u8*)malloc((size_t)w * h * 4);
    u8* rgb = (u8*)malloc((size_t)w * h * 3);
    if (!rgba || !rgb) { free(rgba); free(rgb); return; }
    eng_readback(NULL, surface, 0, 0, w, h, rgba, w * 4);
    for (size_t p = 0; p < (size_t)w * h; p++) { rgb[p*3] = rgba[p*4]; rgb[p*3+1] = rgba[p*4+1]; rgb[p*3+2] = rgba[p*4+2]; }
    FILE* f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", w, h);
        fwrite(rgb, 1, (size_t)w * h * 3, f);
        fclose(f);
        if (grabbing) { remove(grab_out); rename(grab_tmp, grab_out); remove(grab_req); }
        else fprintf(stderr, "[rsx engine/vulkan] captured frame to %s\n", path);
    }
    free(rgba); free(rgb);
}

static void eng_dump_frame(u32 surface) { eng_dump_frame_to(surface, NULL); }

#ifdef ENG_VK_FG
/* Test captures, before FXAA and the HDR composite. Like the DX12 test,
 * only while <prefix>.on exists. Synchronous readback affects pacing. */
static void eng_fg_dump(u32 frame)
{
    static const char* prefix = (const char*)1;
    static unsigned seq;
    if (prefix == (const char*)1) prefix = getenv("RSX_FRAMEGEN_DUMP");
    if (!prefix || !*prefix || strlen(prefix)>980) return;
    char name[1024];
    snprintf(name,sizeof name,"%s.on",prefix);
    if (_access(name,0)) return;
    ++seq;
    const u32 images[3] = { frame, s_fg_scene, s_fg_output };
    const char* suffix[3] = { "real", "hud", "gen" };
    for (unsigned i=0; i<3; ++i) {
        snprintf(name,sizeof name,"%s.%06u.%s.ppm",prefix,seq,suffix[i]);
        eng_dump_frame_to(images[i],name);
    }
}
#endif

static void eng_display_reload(void);

static void eng_present(void* user, u32 surface)
{
    (void)user;
    if (!eng_owner(surface)) { eng_submit(0, 0); eng_two_presented(surface); return; }
    /* "two sizes": the frame may be the buffer's frame-size image */
    eng_two_presenting(surface);
    const u32 frame = eng_frame_handle(surface);
    { const u32 oslot = eng_dc_slot(surface);
      const EngObj* sf = eng_owner(frame);
      eng_present_note(oslot);   /* a rescale keeps its image (eng_carry_put) */
      /* The frame about to be shown was walked before the rescale that remade
       * its target: it was encoded, or is about to be, into a new image at the
       * old scale's rectangles -- the picture comes out black. What it should
       * show is the image the rescale kept: decided here, where the target is
       * still known to have nothing in it (the encoder draws into it below). */
      s_present_carry = NULL;
      if (sf && sf->fresh) s_present_carry = eng_carry_find(oslot, sf->img);
      else if (sf) eng_carry_drop(oslot);   /* it drew again: nothing to keep */
    }
    eng_submit(frame, 0);
#ifdef ENG_VK_FG
    if (s_vk_fg) {
        if (s_fg_pair) {
            s_fg_pair=0;
            s_fg_original=1;
            eng_submit(frame,0);
            s_fg_original=0;
            eng_fg_dump(frame);
        } else if (!s_fg_consumed) rsx_vk_interpolation_gap();
        s_fg_consumed=0;
        s_fg_surface=0;
    }
#endif
    /* The frame grab shows what was presented: after FXAA when it is on. */
    eng_dump_frame(rsx_aa_mode() == 1 && s_aa_obj && !s_headless ? s_aa_obj : frame);
    eng_two_presented(surface);
    /* A pending display reload -- the settings page, or a step of the
     * dynamic resolution (rsx_dynres.c) -- is applied here: this is the one
     * moment a frame is complete and shown. eng_rescale (its RSX_SCALE part)
     * gives every render target a new, empty image, so a frame rendered into
     * the old one and not yet presented comes out black -- one frame for every
     * step, which the eye sees as a flicker. The pump defers to this too. */
    if (g_rsx_display_reload) eng_display_reload();
}

static int eng_init(void* user, u32 width, u32 height) { (void)user; (void)width; (void)height; return s_dev ? 0 : -1; }
static void eng_shutdown(void* user);

static rsx_draw_backend s_engine_backend = {
    .user                 = NULL,
    .init                 = eng_init,
    .shutdown             = eng_shutdown,
    .submit_and_wait      = eng_submit_and_wait,
    .texture_create       = eng_texture_create,
    .texture_upload       = eng_texture_upload,
    .texture_release      = eng_obj_release,
    .color_target_create  = eng_color_target_create,
    .color_target_release = eng_obj_release,
    .surface_view         = eng_surface_view,
    .depth_target_create  = eng_depth_target_create,
    .depth_target_release = eng_obj_release,
    .depth_snapshot       = eng_depth_snapshot,
    .depth_snapshot_rgba8 = eng_depth_snapshot_rgba8,
    .color_snapshot       = eng_color_snapshot,
    .query_begin          = eng_query_begin,
    .query_set            = eng_query_set,
    .query_report         = eng_query_report,
    .pipeline_create      = eng_pipeline_create,
    .pipeline_release     = eng_pipeline_release,
    .bind_targets         = eng_bind_targets,
    .bind_pipeline        = eng_bind_pipeline,
    .bind_vs_constants    = eng_bind_vs_constants,
    .reuse_vs_constants   = eng_reuse_vs_constants,
    .bind_ps_constants    = eng_bind_ps_constants,
    .bind_textures        = eng_bind_textures,
    .bind_vertex_textures = eng_bind_vertex_textures,
    .set_viewport         = eng_set_viewport,
    .set_scissor          = eng_set_scissor,
    .set_stencil_ref      = eng_set_stencil_ref,
    .set_render_state     = eng_set_render_state,
    .draw                 = eng_draw,
    .buffer_wrap          = eng_buffer_wrap,
    .buffer_release       = eng_buffer_release,
    .draw_buffer          = eng_draw_buffer,
    .clear_color          = eng_clear_color,
    .clear_depth_stencil  = eng_clear_depth_stencil,
    .clear_depth_stencil_rect = eng_clear_depth_stencil_rect,
    .present              = eng_present,
    .readback             = eng_readback,
    .hdr_plane_packed     = 1,
    .submit_fenced        = eng_submit_fenced,
    .bind_vs_constants_prev = eng_bind_vs_constants_prev,   /* object motion (rsx_vulkan_upscale.inc) */
};

/* ---- device ---------------------------------------------------------------------------- */

static VKAPI_ATTR VkBool32 VKAPI_CALL eng_debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                                   const VkDebugUtilsMessengerCallbackDataEXT* data, void* user)
{
    (void)type; (void)user;
    static int n = 0;
    if (n < 200 && (sev & (VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT))) {
        n++;
        fprintf(stderr, "[vk-validation] %s\n", data && data->pMessage ? data->pMessage : "?");
    }
    return VK_FALSE;
}

#if defined(__ANDROID__)
extern const char* dod3_linux_data_dir(void);          /* src/os/linux/setup_linux.cpp */
extern const char* dod3_android_native_lib_dir(void);  /* src/os/android/gpu_drivers.cpp */
/* third_party/libadrenotools/include/adrenotools/driver.h and priv.h, declared
 * here so the runtime's compile flags do not need its include folder. */
extern void* adrenotools_open_libvulkan(int dlopenFlags, int featureFlags, const char* tmpLibDir,
                                        const char* hookLibDir, const char* customDriverDir,
                                        const char* customDriverName, const char* fileRedirectDir,
                                        void** userMappingHandle);
#define ADRENOTOOLS_DRIVER_CUSTOM (1 << 0)

/* The custom driver package's Vulkan library: driver.txt (written when the
 * package is imported), else meta.json's libraryName, else the one *.so whose
 * name says vulkan. */
static int eng_driver_library(const char* dir, char* out, size_t cap)
{
    char path[4096];
    int n = snprintf(path, sizeof path, "%sdriver.txt", dir);
    if (n > 0 && (size_t)n < sizeof path) {
        FILE* f = fopen(path, "rb");
        if (f) {
            size_t got = fread(out, 1, cap - 1, f);
            fclose(f);
            while (got && (out[got - 1] == '\n' || out[got - 1] == '\r' || out[got - 1] == ' ')) got--;
            out[got] = 0;
            if (got) return 1;
        }
    }
    n = snprintf(path, sizeof path, "%smeta.json", dir);
    if (n > 0 && (size_t)n < sizeof path) {
        FILE* f = fopen(path, "rb");
        if (f) {
            char buf[8192];
            size_t got = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[got] = 0;
            const char* p = strstr(buf, "\"libraryName\"");
            if (p && (p = strchr(p, ':')) && (p = strchr(p, '"'))) {
                const char* e = strchr(p + 1, '"');
                const size_t len = e ? (size_t)(e - p - 1) : 0;
                if (len && len < cap) {
                    memcpy(out, p + 1, len);
                    out[len] = 0;
                    return 1;
                }
            }
        }
    }
    DIR* d = opendir(dir);
    if (!d) return 0;
    struct dirent* e;
    int found = 0;
    while ((e = readdir(d))) {
        const size_t len = strlen(e->d_name);
        if (len < 4 || len >= cap || strcasecmp(e->d_name + len - 3, ".so")) continue;
        if (!strstr(e->d_name, "vulkan")) continue;
        strcpy(out, e->d_name);
        found = 1;
        break;
    }
    closedir(d);
    return found;
}

/* RSX_VULKAN_DRIVER: a package under the app's files/drivers/<name> loaded
 * through libadrenotools (the hook libraries are beside libmain.so, put there
 * by the Android package scripts). 1 loaded, 0 none asked for, -1 failed: the
 * caller falls back to the system's loader, so a bad package does not stop the
 * title. */
static int eng_load_custom_vulkan(void)
{
    const char* id = getenv("RSX_VULKAN_DRIVER");
    if (!id || !*id) return 0;
    const char* data = dod3_linux_data_dir();
    const char* libs = dod3_android_native_lib_dir();
    if (!data || !*data || !libs || !*libs) {
        fprintf(stderr, "[RSX vulkan] custom driver '%s': no data or native library folder\n", id);
        return -1;
    }
    char dir[4096];
    int n = snprintf(dir, sizeof dir, "%s/drivers/%s/", data, id);
    if (n <= 0 || (size_t)n >= sizeof dir) return -1;
    char lib[256];
    if (!eng_driver_library(dir, lib, sizeof lib)) {
        fprintf(stderr, "[RSX vulkan] custom driver '%s': no Vulkan library in %s\n", id, dir);
        return -1;
    }
    void* h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, NULL, libs, dir, lib, NULL, NULL);
    if (!h) {
        fprintf(stderr, "[RSX vulkan] custom driver '%s' (%s) did not load; using the system's\n", id, lib);
        return -1;
    }
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
    if (!vkGetInstanceProcAddr) {
        fprintf(stderr, "[RSX vulkan] custom driver '%s': no vkGetInstanceProcAddr\n", id);
        return -1;
    }
    s_vk_dll = h;
    s_vk_custom = 1;
    fprintf(stderr, "[RSX vulkan] custom driver '%s': %s (hooks %s)\n", id, lib, libs);
    return 1;
}

/* The window's Vulkan surface: SDL's for the system's loader, ours through
 * the custom driver's vkCreateAndroidSurfaceKHR (SDL made the ANativeWindow). */
static VkResult eng_window_surface(VkSurfaceKHR* surface)
{
    if (!s_vk_custom) {
        if (!s_hwnd || !SDL_Vulkan_CreateSurface(s_hwnd, s_inst, NULL, surface)) return VK_ERROR_INITIALIZATION_FAILED;
        return VK_SUCCESS;
    }
    if (!s_vk_android_surface)
        s_vk_android_surface = (PFN_vkCreateAndroidSurfaceKHR)vkGetInstanceProcAddr(s_inst, "vkCreateAndroidSurfaceKHR");
    const SDL_PropertiesID props = s_hwnd ? SDL_GetWindowProperties(s_hwnd) : 0;
    struct ANativeWindow* win = props ? (struct ANativeWindow*)SDL_GetPointerProperty(
                                            props, SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL)
                                      : NULL;
    if (!s_vk_android_surface || !win) return VK_ERROR_INITIALIZATION_FAILED;
    VkAndroidSurfaceCreateInfoKHR ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    ci.window = win;
    return s_vk_android_surface(s_inst, &ci, NULL, surface);
}
#elif !defined(_WIN32) && !defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
/* Linux and macOS: the window's surface through SDL (no custom driver). */
static VkResult eng_window_surface(VkSurfaceKHR* surface)
{
    if (!s_hwnd || !SDL_Vulkan_CreateSurface(s_hwnd, s_inst, NULL, surface)) return VK_ERROR_INITIALIZATION_FAILED;
    return VK_SUCCESS;
}
#endif

static int eng_load_vulkan(void)
{
#ifdef _WIN32
    s_vk_dll = LoadLibraryA("vulkan-1.dll");
    if (!s_vk_dll) { fprintf(stderr, "[RSX vulkan] vulkan-1.dll not found (no Vulkan driver)\n"); return -1; }
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(s_vk_dll, "vkGetInstanceProcAddr");
#elif defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)ps3_console_vk_loader();
    if (!vkGetInstanceProcAddr) { fprintf(stderr, "[RSX vulkan] the console has no Vulkan driver\n"); return -1; }
#else
#if defined(__ANDROID__)
    if (eng_load_custom_vulkan() <= 0)
#endif
    {
        s_vk_dll = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!s_vk_dll) s_vk_dll = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!s_vk_dll) { fprintf(stderr, "[RSX vulkan] libvulkan.so.1 not found (no Vulkan loader): %s\n", dlerror()); return -1; }
        vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(s_vk_dll, "vkGetInstanceProcAddr");
    }
#endif
    if (!vkGetInstanceProcAddr) return -1;
#define VK_LOAD_G(n) n = (PFN_##n)vkGetInstanceProcAddr(VK_NULL_HANDLE, #n);
    VK_GLOBAL_FNS(VK_LOAD_G)
#undef VK_LOAD_G
    return vkCreateInstance ? 0 : -1;
}

static int has_ext(const VkExtensionProperties* e, u32 n, const char* name)
{
    for (u32 i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

/* The HDR present pass into `fmt` (the swap chain's), kept for the last
 * format asked. */
static VkPipeline eng_hdr_pso(VkFormat fmt)
{
    static VkFormat built;
    if (s_present_hdr_pso && built == fmt) return s_present_hdr_pso;
    if (s_present_hdr_pso) { vkDeviceWaitIdle(s_dev); vkDestroyPipeline(s_dev, s_present_hdr_pso, NULL); s_present_hdr_pso = VK_NULL_HANDLE; }
    s_present_hdr_pso = eng_helper_pso(s_present_hdr_ps, fmt);
    built = fmt;
    return s_present_hdr_pso;
}
/* A format the HDR pass can draw into and blit from to the swap chain's image. */
static int eng_hdr_format_ok(VkFormat f)
{
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(s_phys, f, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                      VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (fp.optimalTilingFeatures & need) == need;
}

static void eng_hdr_set_metadata(void)
{
#ifdef VK_EXT_HDR_METADATA_EXTENSION_NAME
    if (!s_hdr_on || !s_hdr_pq || !s_has_hdr_metadata || !s_dev || !s_swap) return;
    PFN_vkSetHdrMetadataEXT fn = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr(s_dev, "vkSetHdrMetadataEXT");
    if (!fn) return;
    VkHdrMetadataEXT md = { VK_STRUCTURE_TYPE_HDR_METADATA_EXT };
    md.displayPrimaryRed   = (VkXYColorEXT){ 0.708f, 0.292f };
    md.displayPrimaryGreen = (VkXYColorEXT){ 0.170f, 0.797f };
    md.displayPrimaryBlue  = (VkXYColorEXT){ 0.131f, 0.046f };
    md.whitePoint          = (VkXYColorEXT){ 0.3127f, 0.3290f };
    md.maxLuminance = s_hdr_peak;
    md.minLuminance = 0.001f;
    md.maxContentLightLevel = s_hdr_peak;
    md.maxFrameAverageLightLevel = s_hdr_white;
    fn(s_dev, 1, &s_swap, &md);
#endif
}

/* Make the window's surface into s_surface_new, leaving the chain's own
 * surface and images alone until a new chain is made from it. A window that is
 * not there yet (the app in the background, or its surface not made again)
 * must not cost the chain that is still up: this is tried again from the next
 * present, and the old chain presents in the meantime. */
static int eng_recreate_surface(void)
{
    if (s_surface_new) { vkDestroySurfaceKHR(s_inst, s_surface_new, NULL); s_surface_new = VK_NULL_HANDLE; }
#if !defined(_WIN32) && !defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
#if defined(__ANDROID__)
    if (s_vk_custom) {
        if (eng_window_surface(&s_surface_new) != VK_SUCCESS) {
            static int logged = 0;
            if (!logged) {
                logged = 1;
                fprintf(stderr, "[RSX vulkan] the custom driver's surface on resume: no window or no "
                                "vkCreateAndroidSurfaceKHR\n");
            }
            s_surface_new = VK_NULL_HANDLE;
            return -1;
        }
        return 0;
    }
#endif
    if (!s_hwnd || !SDL_Vulkan_CreateSurface(s_hwnd, s_inst, NULL, &s_surface_new)) {
        static int logged = 0;
        if (!logged) {
            logged = 1;
            fprintf(stderr, "[RSX vulkan] SDL_Vulkan_CreateSurface on resume: %s\n",
                    s_hwnd ? SDL_GetError() : "no window");
        }
        s_surface_new = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
#else
    return s_surface ? 0 : -1;
#endif
}

static void eng_swapchain_discard_new_surface(int made_surface)
{
    if (made_surface && s_surface_new) {
        vkDestroySurfaceKHR(s_inst, s_surface_new, NULL);
        s_surface_new = VK_NULL_HANDLE;
    }
}

static void eng_swapchain_destroy_old(void)
{
    for (u32 i = 0; i < 8; i++)
        if (s_swap_view[i]) {
            eng_fb_invalidate_view(s_swap_view[i]);
            vkDestroyImageView(s_dev, s_swap_view[i], NULL);
            s_swap_view[i] = VK_NULL_HANDLE;
        }
    if (s_swap) { vkDestroySwapchainKHR(s_dev, s_swap, NULL); s_swap = VK_NULL_HANDLE; }
    s_swap_n = 0;
}

static int eng_swapchain_create_ex(int recreate_surface)
{
    VkSurfaceKHR surf = s_surface;
    int made_surface = 0;
    if (recreate_surface || !surf) {
        if (eng_recreate_surface() != 0) return -1;
        /* Windows' own window and a console's display keep their surface
         * (eng_recreate_surface: 0, no new one): the chain is made again on it */
        if (s_surface_new) {
            surf = s_surface_new;
            made_surface = 1;
        } else {
            surf = s_surface;
        }
    }
    if (!surf) return -1;
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_phys, surf, &caps) != VK_SUCCESS) {
        /* The surface we had is gone (Android destroyed it while the app was
         * away): make the window's, and try that one. */
        if (made_surface || eng_recreate_surface() != 0 || !s_surface_new) {   /* (none new: nothing else to try) */
            eng_swapchain_discard_new_surface(made_surface);
            return -1;
        }
        surf = s_surface_new;
        made_surface = 1;
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_phys, surf, &caps) != VK_SUCCESS) {
            eng_swapchain_discard_new_surface(made_surface);
            return -1;
        }
    }
    if (caps.currentExtent.width == 0xFFFFFFFFu) {
        /* The surface leaves the size to the swap chain (Wayland): the window's, in pixels. */
        int w = (int)s_win_w, h = (int)s_win_h;
#if !defined(_WIN32) && !defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
        if (s_hwnd) SDL_GetWindowSizeInPixels(s_hwnd, &w, &h);
#endif
        if (w < (int)caps.minImageExtent.width) w = (int)caps.minImageExtent.width;
        if (h < (int)caps.minImageExtent.height) h = (int)caps.minImageExtent.height;
        if (w > (int)caps.maxImageExtent.width) w = (int)caps.maxImageExtent.width;
        if (h > (int)caps.maxImageExtent.height) h = (int)caps.maxImageExtent.height;
        caps.currentExtent.width = (u32)w; caps.currentExtent.height = (u32)h;
    }
    VkSurfaceTransformFlagBitsKHR pre = caps.currentTransform;
#if defined(__ANDROID__)
    /* Android: currentTransform is the turn that puts a frame upright on the
     * panel: 90 or 270 on a phone held sideways, and on handhelds whose
     * panel is mounted portrait. Passing it as preTransform says the frame
     * was drawn turned already. It is not, so on those screens the game
     * showed on its side, stretched to 9:16. The chain is made unturned
     * instead, at the window's size, and the compositor turns it. */
    s_swap_unturned = 0;
    if (pre != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR &&
        (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)) {
        const VkExtent2D turned_ext = caps.currentExtent;
        int w = 0, h = 0;
        if (s_hwnd) SDL_GetWindowSizeInPixels(s_hwnd, &w, &h);
        s_swap_win_w = w; s_swap_win_h = h;
        if (w > 0 && h > 0) {
            if (w < (int)caps.minImageExtent.width) w = (int)caps.minImageExtent.width;
            if (h < (int)caps.minImageExtent.height) h = (int)caps.minImageExtent.height;
            if (w > (int)caps.maxImageExtent.width) w = (int)caps.maxImageExtent.width;
            if (h > (int)caps.maxImageExtent.height) h = (int)caps.maxImageExtent.height;
            caps.currentExtent.width = (u32)w; caps.currentExtent.height = (u32)h;
        }
        static u32 logged_t, logged_w, logged_h;
        if (logged_t != (u32)pre || logged_w != caps.currentExtent.width || logged_h != caps.currentExtent.height) {
            logged_t = (u32)pre; logged_w = caps.currentExtent.width; logged_h = caps.currentExtent.height;
            fprintf(stderr, "[RSX vulkan] the surface is turned (transform 0x%x, %ux%u); the swap chain is %ux%u, "
                            "unturned, for the compositor to turn\n",
                    (unsigned)pre, turned_ext.width, turned_ext.height, caps.currentExtent.width, caps.currentExtent.height);
        }
        pre = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        s_swap_unturned = 1;
    }
#endif
    if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0) {   /* minimised */
        eng_swapchain_discard_new_surface(made_surface);
        return -1;
    }
    u32 nf = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(s_phys, surf, &nf, NULL);
    if (!nf) {
        eng_swapchain_discard_new_surface(made_surface);
        return -1;
    }
    VkSurfaceFormatKHR fmts[64]; if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(s_phys, surf, &nf, fmts);
    VkSurfaceFormatKHR sf = fmts[0];
    for (u32 i = 0; i < nf; i++)
        if ((fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) &&
            fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    /* RSX_HDR: scRGB, else HDR10, where the display has HDR on (with no
     * display found, what the surface offers decides). */
    s_hdr_on = s_hdr_pq = 0;
    if (s_hdr_want && s_present_hdr_ps) {
        const rsx_hdr_display hd = rsx_hdr_display_query(s_hwnd);
        eng_hdr_levels(&hd);
        int pick = -1;
        if (hd.hdr || !hd.found) {
#ifdef __ANDROID__
            for (u32 i = 0; i < nf && pick < 0; i++)
                if ((fmts[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || fmts[i].format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&
                    fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT && eng_hdr_format_ok(fmts[i].format)) pick = (int)i;
            for (u32 i = 0; i < nf && pick < 0; i++)
                if (fmts[i].format == VK_FORMAT_R16G16B16A16_SFLOAT &&
                    fmts[i].colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && eng_hdr_format_ok(fmts[i].format)) pick = (int)i;
#else
            for (u32 i = 0; i < nf && pick < 0; i++)
                if (fmts[i].format == VK_FORMAT_R16G16B16A16_SFLOAT &&
                    fmts[i].colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && eng_hdr_format_ok(fmts[i].format)) pick = (int)i;
            for (u32 i = 0; i < nf && pick < 0; i++)
                if ((fmts[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || fmts[i].format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&
                    fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT && eng_hdr_format_ok(fmts[i].format)) pick = (int)i;
#endif
        }
        if (pick >= 0 && eng_hdr_pso(fmts[pick].format)) {
            sf = fmts[pick];
            s_hdr_on = 1;
            s_hdr_pq = sf.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT;
            fprintf(stderr, "[rsx engine/vulkan] HDR: %s, paper white %.0f nits (%s), peak %.0f nits (%s), %s decode, highlight hue %.2f\n",
                    s_hdr_pq ? "HDR10 (10-bit PQ)" : "scRGB FP16",
                    s_hdr_white, s_hdr_white_set > 0.0f ? "RSX_HDR_WHITE"
                               : s_hdr_white_set < 0.0f && hd.white > 0.0f ? "Windows' SDR white level" : "default",
                    s_hdr_peak, s_hdr_peak_set > 0.0f ? "RSX_HDR_PEAK" : hd.peak > 0.0f ? "the display's" : "default",
                    s_hdr_srgb ? "sRGB" : "2.2", s_hdr_hue);
        } else {
            fprintf(stderr, "[rsx engine/vulkan] HDR: %s; the picture stays SDR\n",
                    hd.found && !hd.hdr ? "Windows has HDR off for this display (Settings > Display > Use HDR)"
                                        : "the driver offers no HDR swap chain here");
            /* What it does offer (format/colour space), so a player's log
             * says why: a console's or a Linux compositor's display, say. */
            if (!hd.found || hd.hdr) {
                char list[512]; size_t at = 0; list[0] = 0;
                for (u32 i = 0; i < nf && at + 24 < sizeof list; i++) {
                    const int w = snprintf(list + at, sizeof list - at, "%s%d/%d", i ? ", " : "",
                                           (int)fmts[i].format, (int)fmts[i].colorSpace);
                    if (w > 0) at += (size_t)w;
                }
                fprintf(stderr, "[rsx engine/vulkan] HDR: the surface offers (VkFormat/VkColorSpaceKHR) %s\n", list);
            }
        }
    }
    u32 npm = 0; vkGetPhysicalDeviceSurfacePresentModesKHR(s_phys, surf, &npm, NULL);
    VkPresentModeKHR pms[16]; if (npm > 16) npm = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(s_phys, surf, &npm, pms);
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
    if (!s_vsync) {
        for (u32 i = 0; i < npm; i++) if (pms[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) pm = pms[i];
        if (pm == VK_PRESENT_MODE_FIFO_KHR) for (u32 i = 0; i < npm; i++) if (pms[i] == VK_PRESENT_MODE_MAILBOX_KHR) pm = pms[i];
    }
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        fprintf(stderr, "[RSX vulkan] the swap chain cannot be a blit destination\n");
        eng_swapchain_discard_new_surface(made_surface);
        return -1;
    }
    /* The chain being replaced may still have a blit of this GPU's in flight.
     * Drain our own timeline fences (they signal when the GPU work finishes)
     * rather than vkDeviceWaitIdle: vkDeviceWaitIdle also waits for presents,
     * and a present the window no longer consumes never finishes. */
    if (s_swap) fence_wait(s_fence_value);

    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    ci.surface = surf;
    ci.minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount) ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = sf.format; ci.imageColorSpace = sf.colorSpace;
    ci.imageExtent = caps.currentExtent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = pre;
    {
        static const VkCompositeAlphaFlagBitsKHR alphas[] = {
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
            VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
        };
        VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        for (size_t k = 0; k < sizeof(alphas) / sizeof(alphas[0]); k++) {
            if (caps.supportedCompositeAlpha & alphas[k]) { alpha = alphas[k]; break; }
        }
        ci.compositeAlpha = alpha;
    }
    ci.presentMode = pm; ci.clipped = VK_TRUE;

    VkSwapchainKHR sw = VK_NULL_HANDLE;
    VkResult cr = VK_SUCCESS;
    if (made_surface) {
        /* surf is a new VkSurfaceKHR (s_surface_new != s_surface). Destroy the
         * old views, old swapchain, and old surface (in that order) after
         * draining GPU fences, then create the new chain with oldSwapchain =
         * VK_NULL_HANDLE. */
        eng_swapchain_destroy_old();
        if (s_surface) { vkDestroySurfaceKHR(s_inst, s_surface, NULL); s_surface = VK_NULL_HANDLE; }
        ci.oldSwapchain = VK_NULL_HANDLE;
        cr = vkCreateSwapchainKHR(s_dev, &ci, NULL, &sw);
        if (cr != VK_SUCCESS) {
            eng_swapchain_discard_new_surface(1);
            return -1;
        }
        s_surface = s_surface_new;
        s_surface_new = VK_NULL_HANDLE;
    } else {
        ci.oldSwapchain = s_swap;
        cr = vkCreateSwapchainKHR(s_dev, &ci, NULL, &sw);
        if (cr != VK_SUCCESS && ci.oldSwapchain) {
            eng_swapchain_destroy_old();
            ci.oldSwapchain = VK_NULL_HANDLE;
            cr = vkCreateSwapchainKHR(s_dev, &ci, NULL, &sw);
        }
        if (cr != VK_SUCCESS) return -1;
        eng_swapchain_destroy_old();
    }
    s_swap = sw;
    eng_hdr_set_metadata();
    s_swap_fmt = sf.format; s_swap_ext = caps.currentExtent;
    s_swap_n = 8;
    vkGetSwapchainImagesKHR(s_dev, s_swap, &s_swap_n, s_swap_img);
    for (u32 i = 0; i < s_swap_n; i++) {
        s_swap_layout[i] = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = s_swap_img[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = s_swap_fmt;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(s_dev, &vi, NULL, &s_swap_view[i]) != VK_SUCCESS) s_swap_view[i] = VK_NULL_HANDLE;
        if (!s_sem_done[i]) {
            VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            vkCreateSemaphore(s_dev, &si, NULL, &s_sem_done[i]);
        }
    }
    return 0;
}

static int eng_swapchain_create(void) { return eng_swapchain_create_ex(0); }

static const char kHelperVS[] =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut main(uint vid : SV_VertexID) {\n"
    "    float2 p = float2((vid << 1) & 2, vid & 2);\n"
    "    VSOut o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;\n"
    "}\n";
static const char kHelperDepthPS[] =
    "Texture2D<float> dsrc : register(t0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "float main(VSOut i) : SV_Target { return dsrc.Load(int3(i.pos.xy, 0)); }\n";
static const char kHelperPackPS[] =
    "Texture2D<float> dsrc : register(t0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut i) : SV_Target {\n"
    "    uint v = uint(saturate(dsrc.Load(int3(i.pos.xy, 0))) * 16777215.0 + 0.5);\n"
    "    return float4(float((v >> 8) & 255u), float(v & 255u), 0.0, float((v >> 16) & 255u)) / 255.0;\n"
    "}\n";

static const char kHelperCopyPS[] =
    "Texture2D<float4> src : register(t0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut i) : SV_Target { return src.Load(int3(i.pos.xy, 0)); }\n";

static VkPipeline eng_helper_pso_n(VkShaderModule ps, VkFormat rt, VkSampleCountFlagBits samples)
{
    if (!s_helper_vs || !ps) return VK_NULL_HANDLE;
    EngPipeline p; memset(&p, 0, sizeof p);
    p.vs = s_helper_vs; p.fs = ps; p.nattr = 0; p.stride = 16; p.rt_count = 1; p.rt_fmt = rt;
    p.rs.color_mask = 0xFFFFFFFFu;
    p.no_depth = 1;
    return eng_build_pso(&p, 2, ps, samples, 0);
}
static VkPipeline eng_helper_pso(VkShaderModule ps, VkFormat rt)
{
    return eng_helper_pso_n(ps, rt, VK_SAMPLE_COUNT_1_BIT);
}

static int eng_init_device(void)
{
    if (eng_load_vulkan() != 0) return -1;
    u32 api = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion) vkEnumerateInstanceVersion(&api);
    if (api < VK_API_VERSION_1_1) { fprintf(stderr, "[RSX vulkan] the loader is Vulkan %u.%u; 1.1+ is needed\n", VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api)); return -1; }

    const char* exts[8]; u32 next = 0;
#ifdef _WIN32
    if (!s_headless) { exts[next++] = VK_KHR_SURFACE_EXTENSION_NAME; exts[next++] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME; }
#elif defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
    /* the surface extensions of the console's display */
    if (!s_headless) {
        const int n = ps3_console_vk_instance_extensions(exts, 6);
        if (n < 0 || n > 6) { fprintf(stderr, "[RSX vulkan] the console's surface extensions: %d\n", n); return -1; }
        next = (u32)n;
    }
#else
#if defined(__ANDROID__)
    /* The custom driver's loader: the two extensions an Android surface needs
     * (SDL's list comes from the system loader, which is not this one). */
    if (!s_headless && s_vk_custom) {
        exts[next++] = VK_KHR_SURFACE_EXTENSION_NAME;
        exts[next++] = VK_KHR_ANDROID_SURFACE_EXTENSION_NAME;
    } else
#endif
    /* the surface extensions SDL needs for this window (X11 or Wayland) */
    if (!s_headless) {
        Uint32 n = 0;
        const char* const* names = SDL_Vulkan_GetInstanceExtensions(&n);   /* SDL's own list */
        if (!names || n > 6) {
            fprintf(stderr, "[RSX vulkan] SDL_Vulkan_GetInstanceExtensions: %s\n", names ? "too many" : SDL_GetError());
            return -1;
        }
        for (Uint32 i = 0; i < n; i++) exts[i] = names[i];
        next = n;
    }
#endif
    /* The HDR colour spaces (RSX_HDR): offered by the surface only with this. */
    if (!s_headless) {
        u32 n = 0; vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
        VkExtensionProperties* ep = (VkExtensionProperties*)calloc(n ? n : 1, sizeof *ep);
        if (ep && vkEnumerateInstanceExtensionProperties(NULL, &n, ep) == VK_SUCCESS &&
            has_ext(ep, n, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME))
            exts[next++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
        free(ep);
    }
    const char* layers[1]; u32 nlay = 0;
    const int validate = getenv("RSX_VK_VALIDATION") && getenv("RSX_VK_VALIDATION")[0] == '1';
    if (validate) {
        u32 n = 0; vkEnumerateInstanceLayerProperties(&n, NULL);
        VkLayerProperties* lp = (VkLayerProperties*)calloc(n ? n : 1, sizeof *lp);
        vkEnumerateInstanceLayerProperties(&n, lp);
        for (u32 i = 0; i < n; i++) if (!strcmp(lp[i].layerName, "VK_LAYER_KHRONOS_validation")) layers[nlay++] = lp[i].layerName, i = n;
        if (nlay) layers[0] = "VK_LAYER_KHRONOS_validation";
        free(lp);
        exts[next++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        if (!nlay) fprintf(stderr, "[RSX vulkan] RSX_VK_VALIDATION: the validation layer is not installed\n");
    }
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "ps3recomp"; app.pEngineName = "ps3recomp";
    app.apiVersion = (api >= VK_API_VERSION_1_3) ? VK_API_VERSION_1_3
                   : (api >= VK_API_VERSION_1_2) ? VK_API_VERSION_1_2
                                                 : VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = next; ici.ppEnabledExtensionNames = exts;
    ici.enabledLayerCount = nlay; ici.ppEnabledLayerNames = layers;
    VKCHECK(vkCreateInstance(&ici, NULL, &s_inst), "vkCreateInstance");
#define VK_LOAD_I(n) n = (PFN_##n)vkGetInstanceProcAddr(s_inst, #n);
    VK_INSTANCE_FNS(VK_LOAD_I)
#undef VK_LOAD_I
    if (validate) {
        vkCreateDebugUtilsMessengerEXT = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(s_inst, "vkCreateDebugUtilsMessengerEXT");
        vkDestroyDebugUtilsMessengerEXT = (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(s_inst, "vkDestroyDebugUtilsMessengerEXT");
        if (vkCreateDebugUtilsMessengerEXT) {
            VkDebugUtilsMessengerCreateInfoEXT di = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
            di.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            di.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                             VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            di.pfnUserCallback = eng_debug_cb;
            vkCreateDebugUtilsMessengerEXT(s_inst, &di, NULL, &s_dbg);
        }
    }
    if (!s_headless) {
#ifdef _WIN32
        VkWin32SurfaceCreateInfoKHR si = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
        si.hinstance = GetModuleHandle(NULL); si.hwnd = s_hwnd;
        VKCHECK(vkCreateWin32SurfaceKHR(s_inst, &si, NULL, &s_surface), "vkCreateWin32SurfaceKHR");
#elif defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
        { uint64_t surface = 0;
          const int rc = ps3_console_vk_create_surface((void*)s_inst, &surface);
          if (rc != 0 || !surface) { fprintf(stderr, "[RSX vulkan] the console's display surface: %d\n", rc); return -1; }
          s_surface = (VkSurfaceKHR)surface; }
#else
        const VkResult sr = eng_window_surface(&s_surface);
        if (sr != VK_SUCCESS) {
#if defined(__ANDROID__)
            if (s_vk_custom)
                fprintf(stderr, "[RSX vulkan] the custom driver's surface: no window or no "
                                "vkCreateAndroidSurfaceKHR\n");
            else
#endif
                fprintf(stderr, "[RSX vulkan] SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
            return -1;
        }
#endif
    }

    /* A device with Vulkan 1.1+ and a graphics queue that can present; a
     * discrete GPU first (with Vulkan 1.3 preferred on tie). */
    u32 nd = 0; vkEnumeratePhysicalDevices(s_inst, &nd, NULL);
    VkPhysicalDevice devs[16]; if (nd > 16) nd = 16;
    vkEnumeratePhysicalDevices(s_inst, &nd, devs);
    int best = -1, best_score = -1; u32 best_q = 0;
    for (u32 i = 0; i < nd; i++) {
        VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(devs[i], &pr);
        if (pr.apiVersion < VK_API_VERSION_1_1) continue;
        u32 nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, NULL);
        VkQueueFamilyProperties qp[16]; if (nq > 16) nq = 16;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, qp);
        for (u32 q = 0; q < nq; q++) {
            if (!(qp[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            VkBool32 pres = VK_TRUE;
            if (s_surface) vkGetPhysicalDeviceSurfaceSupportKHR(devs[i], q, s_surface, &pres);
            if (!pres) continue;
            const int score = (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 4 :
                               pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 0) +
                              (pr.apiVersion >= VK_API_VERSION_1_3 ? 1 : 0);
            if (score > best_score) { best = (int)i; best_score = score; best_q = q; }
            break;
        }
    }
    if (best < 0) { fprintf(stderr, "[RSX vulkan] no Vulkan 1.1+ device with a graphics queue\n"); return -1; }
    s_phys = devs[best]; s_qfam = best_q;
    vkGetPhysicalDeviceProperties(s_phys, &s_props);
    vkGetPhysicalDeviceMemoryProperties(s_phys, &s_memprops);
    fprintf(stderr, "[rsx engine/vulkan] device: %s (Vulkan %u.%u.%u)\n", s_props.deviceName,
            VK_API_VERSION_MAJOR(s_props.apiVersion), VK_API_VERSION_MINOR(s_props.apiVersion), VK_API_VERSION_PATCH(s_props.apiVersion));
    /* The driver and the card's own memory, for a player's log (a driver
     * version is most of what a GPU-specific report needs). */
    int is_turnip = 0;
    {   VkPhysicalDeviceDriverProperties dp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        p2.pNext = &dp;
        vkGetPhysicalDeviceProperties2(s_phys, &p2);
        is_turnip = (dp.driverID == VK_DRIVER_ID_MESA_TURNIP) ||
                    (strstr(dp.driverName, "turnip") != NULL) ||
                    (strstr(dp.driverName, "Turnip") != NULL);
        unsigned long long local = 0;
        for (u32 i = 0; i < s_memprops.memoryHeapCount; i++)
            if (s_memprops.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) local += s_memprops.memoryHeaps[i].size;
        const u32 dv = s_props.driverVersion;
        char ver[48];
        /* NVIDIA packs 10.8.8.6 bits; the rest use Vulkan's own 10.10.12. */
        if (s_props.vendorID == 0x10DE)
            snprintf(ver, sizeof ver, "%u.%u", dv >> 22, (dv >> 14) & 0xFFu);
        else
            snprintf(ver, sizeof ver, "%u.%u.%u", VK_API_VERSION_MAJOR(dv), VK_API_VERSION_MINOR(dv), VK_API_VERSION_PATCH(dv));
        fprintf(stderr, "[rsx engine/vulkan] driver: %s %s (version %s), vendor %04X device %04X, %s, %llu MB of device memory\n",
                dp.driverName[0] ? dp.driverName : "?", dp.driverInfo, ver, s_props.vendorID, s_props.deviceID,
                s_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? "discrete"
                : s_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? "integrated"
                : s_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? "software" : "other",
                local >> 20);
    }
    {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(s_phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            s_depth_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
            fprintf(stderr, "[rsx engine/vulkan] depth/stencil format: D32_SFLOAT_S8_UINT\n");
        } else {
            vkGetPhysicalDeviceFormatProperties(s_phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
            if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
                s_depth_fmt = VK_FORMAT_D24_UNORM_S8_UINT;
                fprintf(stderr, "[rsx engine/vulkan] depth/stencil format: D24_UNORM_S8_UINT (fallback)\n");
            } else {
                fprintf(stderr, "[RSX vulkan] neither D32_SFLOAT_S8_UINT nor D24_UNORM_S8_UINT depth is supported\n");
                return -1;
            }
        }
    }
    {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(s_phys, VK_FORMAT_R32_SFLOAT, &fp);
        s_r32f_linear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        vkGetPhysicalDeviceFormatProperties(s_phys, VK_FORMAT_R32G32B32A32_SFLOAT, &fp);
        s_rgba32f_linear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        if (!s_r32f_linear || !s_rgba32f_linear) {
            fprintf(stderr, "[rsx engine/vulkan] 32-bit float linear filter: R32F=%d RGBA32F=%d\n",
                    s_r32f_linear, s_rgba32f_linear);
        }
    }
    {
        const char* lv = getenv("RSX_LOW_VRAM");
        s_low_vram = (lv && strcmp(lv, "1") == 0) ? 1 : 0;
        if (s_low_vram) fprintf(stderr, "[rsx engine/vulkan] RSX_LOW_VRAM=1 enabled\n");
    }

    const int is_v12 = (s_props.apiVersion >= VK_API_VERSION_1_2);
    const int is_v13 = (s_props.apiVersion >= VK_API_VERSION_1_3);

    u32 ne = 0; vkEnumerateDeviceExtensionProperties(s_phys, NULL, &ne, NULL);
    VkExtensionProperties* ep = (VkExtensionProperties*)calloc(ne ? ne : 1, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(s_phys, NULL, &ne, ep);
    const char* dext[20]; u32 ndext = 0;
    if (!s_headless) dext[ndext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
#ifdef ENG_VK_FG
    if (s_props.vendorID==0x10de) {
        const char* ngx_extensions[]={"VK_NVX_binary_import","VK_NVX_image_view_handle","VK_KHR_push_descriptor"};
        for (unsigned i=0;i<3;i++) if (has_ext(ep,ne,ngx_extensions[i])) dext[ndext++]=ngx_extensions[i];
    }
#endif
    s_has_maint5 = has_ext(ep, ne, "VK_KHR_maintenance5");
    if (s_has_maint5) dext[ndext++] = "VK_KHR_maintenance5";   /* point size 1 without the shader writing it */
    s_has_conservative = has_ext(ep, ne, VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME);
    if (s_has_conservative) dext[ndext++] = VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME;   /* eng_copy_pso */
    const int has_eds_ext = has_ext(ep, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
    const int has_timeline_ext = !is_v12 && has_ext(ep, ne, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
    const int has_sampler_mirror_ext = !is_v12 && has_ext(ep, ne, VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME);
#ifdef VK_EXT_HDR_METADATA_EXTENSION_NAME
    s_has_hdr_metadata = !s_headless && has_ext(ep, ne, VK_EXT_HDR_METADATA_EXTENSION_NAME);
    if (s_has_hdr_metadata) dext[ndext++] = VK_EXT_HDR_METADATA_EXTENSION_NAME;
#endif
    free(ep);

    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceTimelineSemaphoreFeaturesKHR ftl = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR };
    VkPhysicalDeviceMaintenance5FeaturesKHR fm5 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR };
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT feds = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT };
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    {
        void** f_tail = &f2.pNext;
        if (is_v12) { *f_tail = &f12; f_tail = &f12.pNext; }
        else if (has_timeline_ext) { *f_tail = &ftl; f_tail = &ftl.pNext; }
        if (is_v13) { *f_tail = &f13; f_tail = &f13.pNext; }
        if (s_has_maint5) { *f_tail = &fm5; f_tail = &fm5.pNext; }
        if (has_eds_ext)  { *f_tail = &feds; f_tail = &feds.pNext; }
        *f_tail = NULL;
    }
    vkGetPhysicalDeviceFeatures2(s_phys, &f2);
    const int has_timeline = is_v12 ? (f12.timelineSemaphore != VK_FALSE)
                                    : (has_timeline_ext && ftl.timelineSemaphore != VK_FALSE);
    if (!has_timeline) { fprintf(stderr, "[RSX vulkan] timeline semaphores missing\n"); return -1; }
    {
        const int dyn_supported = is_v13 && f13.dynamicRendering;
        const char* dr = getenv("RSX_VK_DYN_RENDER");
        if (dr && dr[0] == '0') s_has_dyn_rendering = 0;
        else s_has_dyn_rendering = dyn_supported ? 1 : 0;
        fprintf(stderr, "[rsx engine/vulkan] dynamic rendering: %d\n", s_has_dyn_rendering);
    }
    {
        int eds_want = 1;
        const char* e = getenv("RSX_VK_EDS");
        if (e && *e) {
            eds_want = (e[0] != '0');
        } else {
            const int is_adreno8_stock = (s_props.vendorID == 0x5143u) && !is_turnip &&
                (strstr(s_props.deviceName, "Adreno (TM) 8") != NULL ||
                 strstr(s_props.deviceName, "Adreno 8") != NULL);
            if (is_adreno8_stock) eds_want = 0;
        }
        s_has_eds = (eds_want && ((has_eds_ext && feds.extendedDynamicState) ||
                                  (!has_eds_ext && is_v13))) ? 1 : 0;
        s_has_dyn_topo = (is_v13 || (has_eds_ext && feds.extendedDynamicState)) ? 1 : 0;
        if (has_eds_ext && feds.extendedDynamicState && (s_has_eds || !is_v13))
            dext[ndext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
    }
    {   /* SignedZeroInfNanPreserve on the shaders where the device keeps it (eng_spv_preserve_nan) */
        VkPhysicalDeviceVulkan12Properties p12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES };
        if (is_v12) {
            VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
            p2.pNext = &p12;
            vkGetPhysicalDeviceProperties2(s_phys, &p2);
        }
        s_zin_preserve = p12.shaderSignedZeroInfNanPreserveFloat32 ? 1 : 0;
        const char* e = getenv("RSX_VK_PRESERVE_NAN");
        if (e && (e[0] == '0' || e[0] == '1')) s_zin_preserve = e[0] == '1';
        fprintf(stderr, "[rsx engine/vulkan] shaders keep NaN and infinity (SignedZeroInfNanPreserve): %s%s\n",
                s_zin_preserve ? "yes" : "no", p12.shaderSignedZeroInfNanPreserveFloat32 ? "" : " (the device does not offer it)");
    }
    VkPhysicalDeviceVulkan13Features e13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features e12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceTimelineSemaphoreFeaturesKHR etl = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR };
    VkPhysicalDeviceMaintenance5FeaturesKHR em5 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR };
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eeds = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT };
    VkPhysicalDeviceFeatures2 e2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    {
        void** e_tail = &e2.pNext;
        if (is_v12) { *e_tail = &e12; e_tail = &e12.pNext; }
        else if (has_timeline_ext) {
            dext[ndext++] = VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME;
            etl.timelineSemaphore = VK_TRUE;
            *e_tail = &etl; e_tail = &etl.pNext;
        }
        if (is_v13) { *e_tail = &e13; e_tail = &e13.pNext; }
        if (s_has_maint5 && fm5.maintenance5) { *e_tail = &em5; e_tail = &em5.pNext; }
        if (has_eds_ext && feds.extendedDynamicState && (s_has_eds || !is_v13)) {
            eeds.extendedDynamicState = VK_TRUE; *e_tail = &eeds; e_tail = &eeds.pNext;
        }
        *e_tail = NULL;
    }
    e13.dynamicRendering = s_has_dyn_rendering ? VK_TRUE : VK_FALSE;
    /* Out-of-bounds texelFetch (e.g., FSR 3 edge taps) returns (0,0,0,0) instead of undefined values. */
    e13.robustImageAccess = is_v13 ? f13.robustImageAccess : VK_FALSE;
    e12.timelineSemaphore = VK_TRUE;
    e12.samplerMirrorClampToEdge = is_v12 ? f12.samplerMirrorClampToEdge : VK_FALSE;
    if (has_sampler_mirror_ext) dext[ndext++] = VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME;
    s_has_mirror_clamp = is_v12 ? (e12.samplerMirrorClampToEdge == VK_TRUE) : has_sampler_mirror_ext;
    em5.maintenance5 = fm5.maintenance5;
    e2.features.textureCompressionBC = f2.features.textureCompressionBC;
    {
        const char* nb = getenv("RSX_VK_NO_BC");
        if (nb && nb[0] == '1') e2.features.textureCompressionBC = VK_FALSE;
    }
    s_has_bc = e2.features.textureCompressionBC ? 1 : 0;
    if (!s_has_bc) fprintf(stderr, "[rsx engine/vulkan] no BC texture compression: BC1-3 textures decoded to RGBA8\n");
    {   /* RSX_DEPTH_CLEAR_PASS (rsx_vulkan_engine.c): on by default where the driver is NVK on the Switch */
        const char* e = getenv("RSX_DEPTH_CLEAR_PASS");
#if defined(__SWITCH__)
        s_depth_clear_pass = !(e && e[0] == '0');
#else
        s_depth_clear_pass = e && e[0] == '1';
#endif
        if (s_depth_clear_pass)
            fprintf(stderr, "[rsx engine/vulkan] depth targets cleared in passes, with no TRANSFER_DST (RSX_DEPTH_CLEAR_PASS): "
                            "a driver's hierarchical depth may keep them (ZCULL on NVK)\n");
    }
#ifdef __ANDROID__
    e2.features.occlusionQueryPrecise = VK_FALSE;
    s_query_precise = 0;
#else
    e2.features.occlusionQueryPrecise = f2.features.occlusionQueryPrecise;
    s_query_precise = f2.features.occlusionQueryPrecise ? 1 : 0;
#endif
    e2.features.independentBlend = f2.features.independentBlend;
    s_has_independent_blend = (e2.features.independentBlend == VK_TRUE);
    e2.features.shaderClipDistance = f2.features.shaderClipDistance;
    e2.features.samplerAnisotropy = f2.features.samplerAnisotropy;
    s_has_aniso = f2.features.samplerAnisotropy ? 1 : 0;
#ifdef PS3RECOMP_VK_FSR3
    /* FSR 3.1's shaders (rsx_vulkan_fsr3.cpp): stores to images whose format
     * they do not declare; 16-bit floats and ints, and subgroup operations on
     * them, where the device has them */
    e2.features.shaderStorageImageWriteWithoutFormat = f2.features.shaderStorageImageWriteWithoutFormat;
    e2.features.shaderInt16 = f2.features.shaderInt16;
    e12.shaderFloat16 = f12.shaderFloat16;
    e12.shaderSubgroupExtendedTypes = f12.shaderSubgroupExtendedTypes;
#endif
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qi.queueFamilyIndex = s_qfam; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.pNext = &e2;
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qi;
    dci.enabledExtensionCount = ndext; dci.ppEnabledExtensionNames = dext;
    VKCHECK(vkCreateDevice(s_phys, &dci, NULL, &s_dev), "vkCreateDevice");
#define VK_LOAD_D(n) n = (PFN_##n)vkGetDeviceProcAddr(s_dev, #n);
    VK_DEVICE_FNS(VK_LOAD_D)
#undef VK_LOAD_D
    if (!vkWaitSemaphores)
        vkWaitSemaphores = (PFN_vkWaitSemaphores)vkGetDeviceProcAddr(s_dev, "vkWaitSemaphoresKHR");
    if (!vkGetSemaphoreCounterValue)
        vkGetSemaphoreCounterValue = (PFN_vkGetSemaphoreCounterValue)vkGetDeviceProcAddr(s_dev, "vkGetSemaphoreCounterValueKHR");
    if (!vkCmdSetPrimitiveTopology && s_has_dyn_topo)
        vkCmdSetPrimitiveTopology = (PFN_vkCmdSetPrimitiveTopology)vkGetDeviceProcAddr(s_dev, "vkCmdSetPrimitiveTopologyEXT");
    if (!vkCmdSetPrimitiveTopology) s_has_dyn_topo = 0;
    if (s_has_eds) {
        s_vkCmdSetCullMode = (PFN_vkCmdSetCullMode)vkGetDeviceProcAddr(s_dev, "vkCmdSetCullMode");
        if (!s_vkCmdSetCullMode)
            s_vkCmdSetCullMode = (PFN_vkCmdSetCullMode)vkGetDeviceProcAddr(s_dev, "vkCmdSetCullModeEXT");
        s_vkCmdSetFrontFace = (PFN_vkCmdSetFrontFace)vkGetDeviceProcAddr(s_dev, "vkCmdSetFrontFace");
        if (!s_vkCmdSetFrontFace)
            s_vkCmdSetFrontFace = (PFN_vkCmdSetFrontFace)vkGetDeviceProcAddr(s_dev, "vkCmdSetFrontFaceEXT");
        s_vkCmdSetDepthTestEnable = (PFN_vkCmdSetDepthTestEnable)vkGetDeviceProcAddr(s_dev, "vkCmdSetDepthTestEnable");
        if (!s_vkCmdSetDepthTestEnable)
            s_vkCmdSetDepthTestEnable = (PFN_vkCmdSetDepthTestEnable)vkGetDeviceProcAddr(s_dev, "vkCmdSetDepthTestEnableEXT");
        s_vkCmdSetDepthWriteEnable = (PFN_vkCmdSetDepthWriteEnable)vkGetDeviceProcAddr(s_dev, "vkCmdSetDepthWriteEnable");
        if (!s_vkCmdSetDepthWriteEnable)
            s_vkCmdSetDepthWriteEnable = (PFN_vkCmdSetDepthWriteEnable)vkGetDeviceProcAddr(s_dev, "vkCmdSetDepthWriteEnableEXT");
        s_vkCmdSetDepthCompareOp = (PFN_vkCmdSetDepthCompareOp)vkGetDeviceProcAddr(s_dev, "vkCmdSetDepthCompareOp");
        if (!s_vkCmdSetDepthCompareOp)
            s_vkCmdSetDepthCompareOp = (PFN_vkCmdSetDepthCompareOp)vkGetDeviceProcAddr(s_dev, "vkCmdSetDepthCompareOpEXT");
        if (!s_vkCmdSetCullMode || !s_vkCmdSetFrontFace || !s_vkCmdSetDepthTestEnable ||
            !s_vkCmdSetDepthWriteEnable || !s_vkCmdSetDepthCompareOp) {
            s_has_eds = 0;
        }
    }
    s_engine_backend.has_eds = s_has_eds;
    fprintf(stderr, "[rsx engine/vulkan] extended dynamic state: eds=%d\n", s_has_eds);
    {
        const char* pc_dir = getenv("PS3RECOMP_SPIRV_CACHE");
        s_pc_path[0] = '\0';
        void* pc_data = NULL;
        size_t pc_size = 0;
        if (pc_dir && *pc_dir) {
            snprintf(s_pc_path, sizeof s_pc_path, "%s/vk_pipeline_cache%s.bin", pc_dir, s_has_eds ? "_eds1" : "");
            FILE* f = fopen(s_pc_path, "rb");
            if (f) {
                if (fseek(f, 0, SEEK_END) == 0) {
                    long sz = ftell(f);
                    if (sz > 0 && sz < (256L << 20) && fseek(f, 0, SEEK_SET) == 0) {
                        pc_data = malloc((size_t)sz);
                        if (pc_data) {
                            pc_size = fread(pc_data, 1, (size_t)sz, f);
                            if (pc_size != (size_t)sz) { free(pc_data); pc_data = NULL; pc_size = 0; }
                        }
                    }
                }
                fclose(f);
            }
        }
        VkPipelineCacheCreateInfo pcci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
        pcci.initialDataSize = pc_size;
        pcci.pInitialData = pc_data;
        if (vkCreatePipelineCache(s_dev, &pcci, NULL, &s_pipeline_cache) != VK_SUCCESS) {
            s_pipeline_cache = VK_NULL_HANDLE;
            if (pc_data) {
                pcci.initialDataSize = 0;
                pcci.pInitialData = NULL;
                if (vkCreatePipelineCache(s_dev, &pcci, NULL, &s_pipeline_cache) != VK_SUCCESS)
                    s_pipeline_cache = VK_NULL_HANDLE;
            }
        }
        free(pc_data);
        s_pc_dirty = 0;
        if (s_pipeline_cache && s_pc_path[0]) {
            size_t kept = 0;
            vkGetPipelineCacheData(s_dev, s_pipeline_cache, &kept, NULL);
            fprintf(stderr, "[rsx engine/vulkan] pipeline cache: %.1f MB read, the driver kept %.1f MB of it%s\n",
                    (double)pc_size / 1048576.0, (double)kept / 1048576.0,
                    pc_size && kept * 4u < pc_size ? " (another build's or driver's: its pipelines are built again)" : "");
        }
    }
    eng_stats_install();
    vkGetDeviceQueue(s_dev, s_qfam, 0, &s_queue);

    eng_where_init();

    /* The timeline, the per-slot pools, query pools and semaphores. */
    VkSemaphoreTypeCreateInfo st = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    st.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    sci.pNext = &st;
    VKCHECK(vkCreateSemaphore(s_dev, &sci, NULL, &s_timeline), "timeline semaphore");
    VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpi.queueFamilyIndex = s_qfam; cpi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkQueryPoolCreateInfo qpi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
    qpi.queryType = VK_QUERY_TYPE_OCCLUSION; qpi.queryCount = ENG_QUERIES_PER_SLOT;
    for (int i = 0; i < ENG_FRAMES; i++) {
        VKCHECK(vkCreateCommandPool(s_dev, &cpi, NULL, &s_pool[i]), "command pool");
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool = s_pool[i]; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = ENG_PARTS;
        VKCHECK(vkAllocateCommandBuffers(s_dev, &ai, s_cmdbuf[i]), "command buffer");
        if (s_vb_where == VB_COPY) VKCHECK(vkAllocateCommandBuffers(s_dev, &ai, s_precmd[i]), "command buffer");
        VKCHECK(vkCreateQueryPool(s_dev, &qpi, NULL, &s_qpool[i]), "query pool");
        /* A submit's timestamps: RSX_VK_STATS reports them, and RSX_DYNRES
         * needs them too -- a resolution is only worth lowering when the GPU
         * is what the frame waits for, and the presents cannot tell. */
        if (s_stats_every || rsx_dynres_active()) {
            VkQueryPoolCreateInfo tpi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            tpi.queryType = VK_QUERY_TYPE_TIMESTAMP; tpi.queryCount = 2;
            if (vkCreateQueryPool(s_dev, &tpi, NULL, &s_tspool[i]) != VK_SUCCESS) s_tspool[i] = VK_NULL_HANDLE;
        }
        s_qbuf[i] = make_buffer((VkDeviceSize)ENG_QUERIES_PER_SLOT * 8u, VK_BUFFER_USAGE_TRANSFER_DST_BIT, READ_MEM, &s_qmem[i]);
        if (!s_qbuf[i]) s_qbuf[i] = make_buffer((VkDeviceSize)ENG_QUERIES_PER_SLOT * 8u, VK_BUFFER_USAGE_TRANSFER_DST_BIT, HOST_MEM, &s_qmem[i]);
        if (!s_qbuf[i]) return -1;
        s_qmap[i] = (u64*)mem_ptr(&s_qmem[i]);
        VkSemaphoreCreateInfo bsi = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VKCHECK(vkCreateSemaphore(s_dev, &bsi, NULL, &s_sem_acq[i]), "semaphore");
    }
    VKCHECK(vkCreateCommandPool(s_dev, &cpi, NULL, &s_aux_pool), "aux command pool");
    { VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
      ai.commandPool = s_aux_pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
      VKCHECK(vkAllocateCommandBuffers(s_dev, &ai, &s_aux_cmd), "aux command buffer"); }

    /* The one set layout and pipeline layout (rsx_shader_spirv.h's plan). */
    VkDescriptorSetLayoutBinding b[2 + 1 + 15 + 4 + 1 + 4]; u32 nb = 0;
#define BIND(bn, type, cnt, stages) do { VkDescriptorSetLayoutBinding* x = &b[nb++]; memset(x, 0, sizeof *x); \
        x->binding = (bn); x->descriptorType = (type); x->descriptorCount = (cnt); x->stageFlags = (stages); } while (0)
    BIND(RSX_SPV_BIND_VS_CB, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT);
    BIND(RSX_SPV_BIND_FS_CB, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT);
    BIND(RSX_SPV_BIND_FS_TEX, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_FRAGMENT_BIT);
    for (u32 u = 1; u < 16; u++) BIND(RSX_SPV_BIND_FS_TEX + u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT);
    for (u32 u = 0; u < 4; u++) BIND(RSX_SPV_BIND_VS_TEX + u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_VERTEX_BIT);
    BIND(RSX_SPV_BIND_FS_SAMP, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_FRAGMENT_BIT);
    for (u32 u = 0; u < 4; u++) BIND(RSX_SPV_BIND_VS_SAMP + u, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_VERTEX_BIT);
#undef BIND
    VkDescriptorSetLayoutCreateInfo dli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dli.bindingCount = nb; dli.pBindings = b;
    VKCHECK(vkCreateDescriptorSetLayout(s_dev, &dli, NULL, &s_dsl), "descriptor set layout");
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.setLayoutCount = 1; pli.pSetLayouts = &s_dsl;
    VKCHECK(vkCreatePipelineLayout(s_dev, &pli, NULL, &s_pl), "pipeline layout");

    if (!eng_set_pool_make()) { fprintf(stderr, "[RSX vulkan] descriptor pool creation failed\n"); return -1; }
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) s_pending.samp[u] = -1;
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) s_pending.vsamp[u] = -1;

    /* Shared bits: a zero constant buffer, a point sampler, the null textures. */
    s_zero_buf = make_constants(ENG_UBO_RANGE, &s_zero_mem);
    if (!s_zero_buf) return -1;
    memset(mem_ptr(&s_zero_mem), 0, ENG_UBO_RANGE);
    /* The HDR pass's constants (eng_helper_constants): 256 bytes a frame slot,
     * read through the fragment buffer's whole range. */
    s_hdr_cb = make_constants(ENG_FRAMES * 256u + ENG_UBO_RANGE, &s_hdr_cb_mem);
    if (s_hdr_cb) memset(mem_ptr(&s_hdr_cb_mem), 0, ENG_FRAMES * 256u + ENG_UBO_RANGE);
    { VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
      si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      si.maxAnisotropy = 1.0f;
      VKCHECK(vkCreateSampler(s_dev, &si, NULL, &s_point_sampler), "sampler");
      si.magFilter = si.minFilter = VK_FILTER_LINEAR;
      VKCHECK(vkCreateSampler(s_dev, &si, NULL, &s_linear_sampler), "sampler"); }
    s_null_tex = eng_image(OBJ_TEXTURE, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    s_null_cube = eng_image(OBJ_TEXTURE, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 6, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!s_null_tex || !s_null_cube) return -1;
    s_obj[s_null_tex - 1].view = make_view(s_obj[s_null_tex - 1].img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    s_obj[s_null_cube - 1].view = make_view(s_obj[s_null_cube - 1].img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_ASPECT_COLOR_BIT, 1, 6, k_identity);
    {   /* Cleared to black and put in the read layout once. */
        vkResetCommandPool(s_dev, s_aux_pool, 0);
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        vkBeginCommandBuffer(s_aux_cmd, &bi);
        s_cmd = s_aux_cmd;
        for (int i = 0; i < ENG_FRAMES; i++) vkCmdResetQueryPool(s_cmd, s_qpool[i], 0, ENG_QUERIES_PER_SLOT);
        const u32 nulls[2] = { s_null_tex, s_null_cube };
        for (int k = 0; k < 2; k++) {
            EngObj* o = &s_obj[nulls[k] - 1];
            obj_layout(o, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); bar_flush();
            VkClearColorValue cv; memset(&cv, 0, sizeof cv);
            VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, o->faces };
            vkCmdClearColorImage(s_cmd, o->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rg);
            obj_layout(o, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        bar_flush();
        vkEndCommandBuffer(s_aux_cmd);
        const u64 f = ++s_fence_value;
        VkTimelineSemaphoreSubmitInfo ts = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
        ts.signalSemaphoreValueCount = 1; ts.pSignalSemaphoreValues = &f;
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.pNext = &ts; si.commandBufferCount = 1; si.pCommandBuffers = &s_aux_cmd;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &s_timeline;
        VKCHECK(vkQueueSubmit(s_queue, 1, &si, VK_NULL_HANDLE), "init submit");
        fence_wait(f);
    }

    /* The depth resolve helpers. */
    s_helper_vs = eng_module(kHelperVS, RSX_SPV_STAGE_VERTEX, "helper vs");
    s_helper_ps_depth = eng_module(kHelperDepthPS, RSX_SPV_STAGE_FRAGMENT, "helper depth");
    s_helper_ps_pack = eng_module(kHelperPackPS, RSX_SPV_STAGE_FRAGMENT, "helper pack");
    s_helper_ps_copy = eng_module(kHelperCopyPS, RSX_SPV_STAGE_FRAGMENT, "helper copy");
    s_depth_pso = eng_helper_pso(s_helper_ps_depth, VK_FORMAT_R32_SFLOAT);
    s_depth_pack_pso = eng_helper_pso(s_helper_ps_pack, VK_FORMAT_R8G8B8A8_UNORM);
    /* The present passes (rsx_present_passes.h), each with its entry renamed
     * main and its sampler at s0 -- here a linear one bound in the set. */
    { const char* ents[2] = { "float4 ps_fxaa(", "float4 ps_blit_area(" };
      VkPipeline* out[2] = { &s_fxaa_pso, &s_area_pso };
      for (int k = 0; k < 2; k++) {
          size_t n = strlen(kPresentHLSL);
          char* t = (char*)malloc(n + 16);
          if (!t) continue;
          memcpy(t, kPresentHLSL, n + 1);
          char* r = strstr(t, "register(s1)"); if (r) r[10] = '0';
          char* f = strstr(t, ents[k]);
          if (f) {   /* "float4 ps_xxx(" -> "float4 main(" */
              const size_t from = strlen(ents[k]);
              memmove(f + 12, f + from, strlen(f + from) + 1);
              memcpy(f, "float4 main(", 12);
              *out[k] = eng_helper_pso(eng_module(t, RSX_SPV_STAGE_FRAGMENT, k ? "present blit" : "present fxaa"),
                                       VK_FORMAT_R8G8B8A8_UNORM);
          }
          free(t);
      } }
    /* RSX_HDR's present pass (kPresentHdrHLSL): its entry renamed main, its
     * sampler at s0 and its constants at b1, the fragment stage's buffer. Its
     * pipeline is made for the swap chain's format (eng_hdr_pso). */
    eng_read_hdr();
    if (!s_headless) {
        size_t n = strlen(kPresentHdrHLSL);
        char* t = (char*)malloc(n + 16);
        if (t) {
            memcpy(t, kPresentHdrHLSL, n + 1);
            char* r = strstr(t, "register(s1)"); if (r) r[10] = '0';
            r = strstr(t, "register(b0)"); if (r) r[10] = '1';
            char* f = strstr(t, "float4 ps_blit_area_hdr(");
            if (f) {
                const size_t from = strlen("float4 ps_blit_area_hdr(");
                memmove(f + 12, f + from, strlen(f + from) + 1);
                memcpy(f, "float4 main(", 12);
                s_present_hdr_ps = eng_module(t, RSX_SPV_STAGE_FRAGMENT, "present hdr");
            }
            free(t);
        }
        if (s_hdr_want && !s_present_hdr_ps) fprintf(stderr, "[rsx engine/vulkan] HDR: its present pass did not build; the picture stays SDR\n");
    }

    /* "two sizes" and the temporal upscalers (rsx_vulkan_upscale.inc) */
    eng_two_init();
#ifdef PS3RECOMP_VK_FSR3
    {   /* FSR 3.1's device: 16-bit shaders where enabled above, the pyramids
         * with quad operations where compute has them -- never on a console:
         * the PlayStation 5's RADV port reports subgroups it does not have
         * (RSX_FSR3_WAVE=0|1 decides by hand; RSX_FSR3_FP16=0 keeps to the
         * 32-bit shaders) */
        VkPhysicalDeviceSubgroupProperties sp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        p2.pNext = &sp;
        const PFN_vkGetPhysicalDeviceProperties2 gp2 =
            (PFN_vkGetPhysicalDeviceProperties2)vkGetInstanceProcAddr(s_inst, "vkGetPhysicalDeviceProperties2");
        if (gp2) gp2(s_phys, &p2);
        int wave = (sp.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT) && (sp.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT);
#ifdef PS3RECOMP_VULKAN_ENGINE_CONSOLE
        wave = 0;
#endif
        const char* we = getenv("RSX_FSR3_WAVE");
        if (we && *we) wave = we[0] != '0';
        rsx_vk_fsr3_device fd;
        memset(&fd, 0, sizeof fd);
        fd.instance = s_inst; fd.physical = s_phys; fd.device = s_dev;
        fd.get_instance_proc = vkGetInstanceProcAddr; fd.get_device_proc = vkGetDeviceProcAddr;
        fd.fp16 = e12.shaderFloat16 && e2.features.shaderInt16;
        { const char* he = getenv("RSX_FSR3_FP16"); if (he && he[0] == '0') fd.fp16 = 0; }   /* (32-bit shaders: a test) */
        fd.wave = wave;
        fd.wave_fp16 = wave && fd.fp16 && e12.shaderSubgroupExtendedTypes;
        fd.fence_done = eng_fsr3_fence_done;
        fd.fence_wait = eng_fsr3_fence_wait;
        rsx_vk_fsr3_set_device(&fd);
        if (!e2.features.shaderStorageImageWriteWithoutFormat) {
            eng_up_fsr3_failed = 1;
            if (s_up_mode == RSX_UPSCALE_FSR3)
                fprintf(stderr, "[rsx engine/vulkan] FSR 3.1 needs shaderStorageImageWriteWithoutFormat: the engine's own accumulation\n");
        }
    }
#endif
    if (!s_headless && eng_swapchain_create() != 0) { fprintf(stderr, "[RSX vulkan] swap chain creation failed\n"); return -1; }
    return 0;
}

static void eng_shutdown(void* user)
{
    (void)user;
    eng_encoder_stop();
    eng_copy_psos_stop();
    eng_vel_stop();   /* (object motion's builds use the device) */
    s_fed_base = s_fed; s_cmd_open = 0;
    eng_late_copies(s_late_made);
    free(s_late_ring); s_late_ring = NULL; s_late_on = -1;
    if (s_dev) vkDeviceWaitIdle(s_dev);
    eng_qa_stop();   /* the GPU is idle: what it holds lands, then it ends */
    for (int i = 0; i < 4; i++) eng_carry_free(i);   /* (the frames a rescale kept; the trash takes them) */
    eng_trash_flush();
    eng_copy_psos_free();
    eng_views_collect();
    for (u32 i = 0; i < s_obj_count; i++) if (s_obj[i].kind) eng_obj_destroy(&s_obj[i]);
    s_snapshot_count = 0;
    s_obj_count = s_obj_free_count = s_retired_count = 0;
    for (u32 i = 0; i < s_pipe_count; i++) {
        for (int k = 0; k < 3; k++) {
            if (s_pipe[i].pso[k]) vkDestroyPipeline(s_dev, s_pipe[i].pso[k], NULL);
            if (s_pipe[i].pso1[k]) vkDestroyPipeline(s_dev, s_pipe[i].pso1[k], NULL);
            if (s_pipe[i].psoh[k]) vkDestroyPipeline(s_dev, s_pipe[i].psoh[k], NULL);
            if (s_pipe[i].pso2[k]) vkDestroyPipeline(s_dev, s_pipe[i].pso2[k], NULL);
            if (s_pipe[i].psoms[k]) vkDestroyPipeline(s_dev, s_pipe[i].psoms[k], NULL);
            if (s_pipe[i].vel_pso[k]) vkDestroyPipeline(s_dev, s_pipe[i].vel_pso[k], NULL);
        }
        free(s_pipe[i].ps_plain);
    }
    s_pipe_count = 0;
    for (u32 i = 0; i < s_mod_count; i++) { vkDestroyShaderModule(s_dev, s_mod[i].mod, NULL); free(s_mod[i].text); }
    s_mod_count = 0;
    eng_rp_fb_destroy_all();
    for (u32 i = 0; i < s_samp_count; i++) vkDestroySampler(s_dev, s_samp[i].smp, NULL);
    s_samp_count = s_view_count = s_rec_count = 0;
    memset(s_samp_last, 0, sizeof s_samp_last);
    for (u32 i = 0; i < s_buf_count; i++) if (s_buf[i]) { vkDestroyBuffer(s_dev, s_buf[i], NULL); mem_free(&s_buf_mem[i]); s_buf[i] = VK_NULL_HANDLE; }
    for (u32 i = 0; i < s_buf_pool_n; i++) { vkDestroyBuffer(s_dev, s_buf_pool[i].buf, NULL); mem_free(&s_buf_pool[i].mem); }
    s_buf_pool_n = 0; s_buf_count = s_buf_free_count = 0;
    s_gpu_bytes = 0; s_copy_n = s_copied = s_copy_fed = 0;
    for (int i = 0; i < ENG_STAGE_POOL; i++) eng_stage_free(&s_stage[i]);
    s_chain_n = 0;
    for (int i = 0; i < ENG_MAX_SUBMITS; i++) { free(s_sub[i].q_vis); free(s_sub[i].reports); memset(&s_sub[i], 0, sizeof s_sub[i]); }
    s_vs_cb_seq = ~0u; s_vis_npending = 0; s_fallback_n = 0;
    s_up_z_obj = s_mv_obj = s_hist_obj[0] = s_hist_obj[1] = s_up_in_obj = s_up_out_obj = s_om_obj = 0;   /* (destroyed above) */
    eng_sgsr2_reset_handles();
    s_vel_pend_n = 0;
    s_active = 0;
}

/* The driver's pipeline cache written back beside the SPIR-V: after the
 * warm-up, every 15 s while pipelines are being built, and at the end. On
 * Windows with a Win32 thread and an event to wake it (it was first written
 * on POSIX threads alone), and the file replaced by MoveFileEx, as rename
 * does not replace one there. */
static int s_pc_thread_on;
static int s_pc_quit;
#ifdef _WIN32
static HANDLE s_pc_thread;
static HANDLE s_pc_wake;   /* manual reset: set when the saver is to end */
#else
static pthread_t s_pc_thread;
static pthread_mutex_t s_pc_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_pc_cond = PTHREAD_COND_INITIALIZER;
#endif

static void eng_pc_save(u32* saved_gen)
{
    const u32 dirty = __atomic_load_n(&s_pc_dirty, __ATOMIC_ACQUIRE);
    if (dirty == *saved_gen || !s_pipeline_cache || !s_pc_path[0]) return;
    size_t sz = 0;
    AcquireSRWLockShared(&s_pc_lock);
    if (!s_pipeline_cache ||
        vkGetPipelineCacheData(s_dev, s_pipeline_cache, &sz, NULL) != VK_SUCCESS || !sz) {
        ReleaseSRWLockShared(&s_pc_lock);
        return;
    }
    void* buf = malloc(sz);
    if (!buf) {
        ReleaseSRWLockShared(&s_pc_lock);
        return;
    }
    const VkResult gr = vkGetPipelineCacheData(s_dev, s_pipeline_cache, &sz, buf);
    ReleaseSRWLockShared(&s_pc_lock);
    static int said_ok, said_fail;
    const char* failed = NULL;
    if (gr == VK_SUCCESS && sz) {
        char tmp[1120];
        snprintf(tmp, sizeof tmp, "%s.tmp", s_pc_path);
        FILE* f = fopen(tmp, "wb");
        if (f) {
            const size_t wr = fwrite(buf, 1, sz, f);
            if (fclose(f) == 0 && wr == sz) {
#ifdef _WIN32
                const int moved = MoveFileExA(tmp, s_pc_path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
                /* A rename onto an existing file fails on the Switch's SD card
                 * (Horizon's file system does not replace), which kept the
                 * first save of a card forever: the old file goes first there. */
                int moved = rename(tmp, s_pc_path) == 0;
                if (!moved) {
                    remove(s_pc_path);
                    moved = rename(tmp, s_pc_path) == 0;
                }
#endif
                if (moved) *saved_gen = dirty;
                else { remove(tmp); failed = "the file could not be replaced"; }
            } else {
                remove(tmp);
                failed = "the file could not be written";
            }
        } else {
            failed = "the file could not be made";
        }
    } else {
        failed = "the driver gave no data";
    }
    if (!failed && !said_ok) {
        said_ok = 1;
        fprintf(stderr, "[rsx engine/vulkan] pipeline cache: %.1f MB saved to %s\n", (double)sz / 1048576.0, s_pc_path);
    } else if (failed && said_fail < 3) {
        said_fail++;
        fprintf(stderr, "[rsx engine/vulkan] pipeline cache: not saved (%s)\n", failed);
    }
    free(buf);
}

static void eng_pc_sleep_ms(unsigned ms)
{
#ifdef _WIN32
    WaitForSingleObject(s_pc_wake, ms);
#else
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    ts.tv_sec += ms / 1000u;
    ts.tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&s_pc_mtx);
    if (!s_pc_quit) pthread_cond_timedwait(&s_pc_cond, &s_pc_mtx, &ts);
    pthread_mutex_unlock(&s_pc_mtx);
#endif
}

static void* eng_pc_saver_thread(void* arg)
{
    (void)arg;
    u32 saved_gen = 0;
    while (!__atomic_load_n(&s_pc_quit, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&s_wu_running, __ATOMIC_ACQUIRE) != 0) {
        eng_pc_sleep_ms(100);
    }
    if (!__atomic_load_n(&s_pc_quit, __ATOMIC_ACQUIRE))
        eng_pc_save(&saved_gen);
    /* what the warm-up built is on disk (or could not be put there: said in
     * the log): a port waiting for the warm-up lets the game start */
    __atomic_store_n(&s_wu_save_wait, 0, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&s_pc_quit, __ATOMIC_ACQUIRE)) {
        eng_pc_sleep_ms(15000);
        if (!__atomic_load_n(&s_pc_quit, __ATOMIC_ACQUIRE))
            eng_pc_save(&saved_gen);
    }
    eng_pc_save(&saved_gen);
    __atomic_store_n(&s_wu_save_wait, 0, __ATOMIC_RELEASE);
    return NULL;
}
#ifdef _WIN32
static DWORD WINAPI eng_pc_saver_thread_win(LPVOID arg)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    eng_pc_saver_thread(arg);
    return 0;
}
#endif

static void eng_pc_saver_start(void)
{
    if (s_pc_thread_on || !s_pipeline_cache || !s_pc_path[0]) return;
    s_pc_quit = 0;
    /* the warm-up is over for a waiting port once the saver has written it */
    __atomic_store_n(&s_wu_save_wait, s_wu_total ? 1 : 0, __ATOMIC_RELEASE);   /* (a warm-up started: its lines read) */
#ifdef _WIN32
    if (!s_pc_wake && !(s_pc_wake = CreateEventA(NULL, TRUE, FALSE, NULL))) {
        __atomic_store_n(&s_wu_save_wait, 0, __ATOMIC_RELEASE);
        return;
    }
    ResetEvent(s_pc_wake);
    if ((s_pc_thread = CreateThread(NULL, 0, eng_pc_saver_thread_win, NULL, 0, NULL)) != NULL) {
        SetThreadDescription(s_pc_thread, L"vk pipeline cache");
        s_pc_thread_on = 1;
    }
#else
    if (pthread_create(&s_pc_thread, NULL, eng_pc_saver_thread, NULL) == 0)
        s_pc_thread_on = 1;
#endif
    if (!s_pc_thread_on) __atomic_store_n(&s_wu_save_wait, 0, __ATOMIC_RELEASE);
}

static void eng_pc_saver_stop(void)
{
    if (!s_pc_thread_on) return;
#ifdef _WIN32
    __atomic_store_n(&s_pc_quit, 1, __ATOMIC_RELEASE);
    SetEvent(s_pc_wake);
    WaitForSingleObject(s_pc_thread, INFINITE);
    CloseHandle(s_pc_thread);
    s_pc_thread = NULL;
#else
    pthread_mutex_lock(&s_pc_mtx);
    __atomic_store_n(&s_pc_quit, 1, __ATOMIC_RELEASE);
    pthread_cond_signal(&s_pc_cond);
    pthread_mutex_unlock(&s_pc_mtx);
    pthread_join(s_pc_thread, NULL);
#endif
    s_pc_thread_on = 0;
    s_pc_quit = 0;
}

static void eng_release_device(void)
{
    eng_qa_stop();
    if (!s_inst) return;
    if (s_dev) {
        eng_warmup_stop();
        vkDeviceWaitIdle(s_dev);
        eng_ms_refresh_pso_release();   /* (the MSAA refresh's pipelines: the device is idle) */
        eng_pc_saver_stop();
        if (s_pipeline_cache) {
            AcquireSRWLockExclusive(&s_pc_lock);
            vkDestroyPipelineCache(s_dev, s_pipeline_cache, NULL);
            s_pipeline_cache = VK_NULL_HANDLE;
            ReleaseSRWLockExclusive(&s_pc_lock);
        }
        if (s_depth_pso) vkDestroyPipeline(s_dev, s_depth_pso, NULL);
        if (s_depth_pack_pso) vkDestroyPipeline(s_dev, s_depth_pack_pso, NULL);
        if (s_point_sampler) vkDestroySampler(s_dev, s_point_sampler, NULL);
        if (s_linear_sampler) vkDestroySampler(s_dev, s_linear_sampler, NULL);
        if (s_fxaa_pso) vkDestroyPipeline(s_dev, s_fxaa_pso, NULL);
        if (s_area_pso) vkDestroyPipeline(s_dev, s_area_pso, NULL);
        if (s_present_hdr_pso) vkDestroyPipeline(s_dev, s_present_hdr_pso, NULL);
        s_present_hdr_pso = VK_NULL_HANDLE; s_present_hdr_ps = VK_NULL_HANDLE;
        eng_two_release_device();   /* the upscaler's passes, constants and FSR (rsx_vulkan_upscale.inc) */
        if (s_swap_rcas_pso) vkDestroyPipeline(s_dev, s_swap_rcas_pso, NULL);
        /* The module is in eng_module's table, destroyed by the loop below. */
        s_swap_rcas_pso = VK_NULL_HANDLE; s_swap_rcas_ps = VK_NULL_HANDLE;
        s_swap_rcas_state = 0; s_swap_rcas_fail_logged = 0;
        if (s_zero_buf) vkDestroyBuffer(s_dev, s_zero_buf, NULL);
        if (s_hdr_cb) vkDestroyBuffer(s_dev, s_hdr_cb, NULL);
        s_hdr_cb = VK_NULL_HANDLE;
        if (s_rb_buf) vkDestroyBuffer(s_dev, s_rb_buf, NULL);
        if (s_pl) vkDestroyPipelineLayout(s_dev, s_pl, NULL);
        if (s_dsl) vkDestroyDescriptorSetLayout(s_dev, s_dsl, NULL);
        eng_sets_free();
        for (int i = 0; i < ENG_FRAMES; i++) {
            if (s_pool[i]) vkDestroyCommandPool(s_dev, s_pool[i], NULL);
            if (s_qpool[i]) vkDestroyQueryPool(s_dev, s_qpool[i], NULL);
            if (s_tspool[i]) vkDestroyQueryPool(s_dev, s_tspool[i], NULL);
            s_tspool[i] = VK_NULL_HANDLE;
            if (s_qbuf[i]) vkDestroyBuffer(s_dev, s_qbuf[i], NULL);
            if (s_sem_acq[i]) vkDestroySemaphore(s_dev, s_sem_acq[i], NULL);
        }
        for (int i = 0; i < 8; i++) if (s_sem_done[i]) vkDestroySemaphore(s_dev, s_sem_done[i], NULL);
        if (s_aux_pool) vkDestroyCommandPool(s_dev, s_aux_pool, NULL);
        if (s_timeline) vkDestroySemaphore(s_dev, s_timeline, NULL);
        for (u32 i = 0; i < 8; i++)
            if (s_swap_view[i]) {
                eng_fb_invalidate_view(s_swap_view[i]);
                vkDestroyImageView(s_dev, s_swap_view[i], NULL);
                s_swap_view[i] = VK_NULL_HANDLE;
            }
        eng_rp_fb_destroy_all();
        if (s_swap) vkDestroySwapchainKHR(s_dev, s_swap, NULL);
        for (u32 b = 0; b < s_nblk; b++) if (s_blk[b].mem) { vkFreeMemory(s_dev, s_blk[b].mem, NULL); free(s_blk[b].fr); }
        memset(s_blk, 0, sizeof s_blk); s_nblk = 0;
        vkDestroyDevice(s_dev, NULL);
    }
    if (s_surface) vkDestroySurfaceKHR(s_inst, s_surface, NULL);
    if (s_surface_new) { vkDestroySurfaceKHR(s_inst, s_surface_new, NULL); s_surface_new = VK_NULL_HANDLE; }
    if (s_dbg && vkDestroyDebugUtilsMessengerEXT) vkDestroyDebugUtilsMessengerEXT(s_inst, s_dbg, NULL);
    vkDestroyInstance(s_inst, NULL);
    s_inst = VK_NULL_HANDLE; s_dev = VK_NULL_HANDLE; s_surface = VK_NULL_HANDLE; s_swap = VK_NULL_HANDLE;
    s_swap_n = 0;
    s_surface_lost = s_chain_stale = 0; s_surface_next_try = 0.0;
    rsx_hdr_display_release();
#ifdef _WIN32
    if (s_hwnd) { DestroyWindow(s_hwnd); s_hwnd = NULL; }
#elif defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
    s_hwnd = NULL;
#else
    if (s_hwnd) {
        SDL_RemoveEventWatch(eng_sdl_lifecycle_watch, NULL);
        SDL_DestroyWindow(s_hwnd);
        s_hwnd = NULL;
    }
#endif
#if !defined(_WIN32) && !defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
    __atomic_store_n(&s_fg_resume, 0, __ATOMIC_RELEASE);
#endif
#ifdef __ANDROID__
    __atomic_store_n(&s_fg_turbo_pending, 0, __ATOMIC_RELEASE);
#endif
    s_has_dyn_rendering = 1;
    s_has_dyn_topo = 1;
    s_has_mirror_clamp = 0;
    s_has_independent_blend = 0;
    s_depth_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    s_r32f_linear = 1;
    s_rgba32f_linear = 1;
    s_low_vram = 0;
}

/* ---- public API ---------------------------------------------------------------------- */

int rsx_vulkan_engine_wanted(void)
{
    const char* b = getenv("RSX_BACKEND");
    return b && !_stricmp(b, "vulkan");
}

int rsx_vulkan_engine_init(u32 width, u32 height, const char* title)
{
    if (!rsx_hlsl_to_spirv_available()) { fprintf(stderr, "[RSX vulkan] built without glslang\n"); return -1; }
    const char* hl = getenv("PS3RECOMP_VULKAN_HEADLESS");
    if (!hl || !*hl) hl = getenv("PS3RECOMP_D3D12_HEADLESS");
    s_headless = (hl && *hl && *hl != '0');
    s_width = width ? width : 1280; s_height = height ? height : 720;
    { const char* v = getenv("RSX_VSYNC"); if (v && *v) s_vsync = atoi(v) ? 1 : 0; }
    eng_read_scale();
    g_rsx_backend_scale = s_scale;   /* the draw engine's fp_alpha.w from the first draw */
#ifdef _WIN32
    { HMODULE u32m = GetModuleHandleA("user32.dll");
      typedef BOOL (WINAPI *SetCtxFn)(DPI_AWARENESS_CONTEXT);
      SetCtxFn set_ctx = u32m ? (SetCtxFn)(void*)GetProcAddress(u32m, "SetProcessDpiAwarenessContext") : NULL;
      if (!set_ctx || !set_ctx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) SetProcessDPIAware(); }
#endif
    s_win_w = s_width; s_win_h = s_height;
    { const char* dm = getenv("RSX_DISPLAY");
      const char* fs = getenv("RSX_FULLSCREEN");
      s_display = DISP_WINDOWED;
      if (dm && *dm) {
          if (!_stricmp(dm, "borderless") || !_stricmp(dm, "fullscreen") || !_stricmp(dm, "exclusive")) s_display = DISP_BORDERLESS;
      } else if (fs && *fs && *fs != '0') s_display = DISP_BORDERLESS;
      const char* ws = getenv("RSX_WINDOW");
      unsigned ww = 0, wh = 0;
      const int have_ws = ws && *ws && sscanf(ws, "%ux%u", &ww, &wh) == 2 && ww >= 320 && wh >= 240 && ww <= 16384 && wh <= 16384;
      if (s_display == DISP_WINDOWED) { if (have_ws) { s_win_w = ww; s_win_h = wh; } }
      else eng_screen_size(&s_win_w, &s_win_h); }
#ifdef PS3RECOMP_VULKAN_ENGINE_CONSOLE
    s_display = DISP_BORDERLESS; eng_screen_size(&s_win_w, &s_win_h);   /* one display, in its mode */
#endif

    rsx_draw_engine_set_backend(&s_engine_backend);
    rsx_draw_engine_set_default(1);
    if (!rsx_draw_engine_enabled()) { rsx_draw_engine_set_backend(NULL); return -1; }
    if (!s_headless) {
        s_hwnd = eng_create_window(s_win_w, s_win_h, title);
        if (s_hwnd) rsx_host_mouse_attach(s_hwnd);
        if (!s_hwnd) { fprintf(stderr, "[RSX vulkan] window creation failed\n"); rsx_draw_engine_set_backend(NULL); return -1; }
    }
    if (eng_init_device() != 0) {
        fprintf(stderr, "[RSX vulkan] device initialisation failed\n");
        eng_release_device();
        rsx_draw_engine_set_backend(NULL);
        return -1;
    }
    if (eng_ms_want() > 1) eng_ms_apply(eng_ms_want());
    s_ready = 1;
    if (rsx_draw_engine_init(s_width, s_height) != 0) {
        fprintf(stderr, "[RSX vulkan] draw engine init failed\n");
        eng_release_device();
        rsx_draw_engine_set_backend(NULL);
        return -1;
    }
    s_active = 1;
    fprintf(stderr, "[RSX vulkan] %s (%ux%u), register-file draw engine, vsync %d, internal resolution x%.2f (%ux%u)\n",
            s_headless ? "headless" : s_display == DISP_BORDERLESS ? "borderless" : "windowed",
            s_win_w, s_win_h, s_vsync, s_scale, sc_dim(s_width), sc_dim(s_height));
    if (s_split)
        fprintf(stderr, "[RSX vulkan] upscaling: %s, the scene at x%.3g, the frame at x%.3g%s\n",
                s_up_mode == RSX_UPSCALE_FSR3 ? "FSR 3.1"
                : s_up_mode == RSX_UPSCALE_SGSR2 ? "SGSR2"
                : s_up_mode == RSX_UPSCALE_TAA ? "the engine's own accumulation"
                : "a filtered enlargement", (double)s_scale, (double)s_out_scale,
                g_rsx_motion_on ? ", each surface's own motion" : "");
    /* the listed pipelines, built while the game boots (rsx_vulkan_engine.c) */
    eng_warmup_start();
    eng_pc_saver_start();
    return 0;
}

void rsx_vulkan_engine_shutdown(void)
{
    if (!s_active) return;
    eng_warmup_stop();   /* its builders use the device */
    rsx_draw_engine_shutdown();
    g_rsx_backend_scale = 1.0f;   /* nothing is scaled once the backend is gone */
    rsx_draw_engine_set_backend(NULL);
    eng_shutdown(NULL);
    eng_release_device();
    s_active = 0;
}

int rsx_vulkan_engine_active(void) { return s_active; }

/* RSX_SCALE changed while running: as the D3D12 engine's eng_rescale. Each
 * colour and depth target at the internal resolution is made again at the new
 * one under the same handle, its views included; the old image, its views and
 * its memory are retired by fence rather than waited for, so a submit in
 * flight keeps reading what it was recorded with. A WPOS reader's program
 * has the scale baked and is rebuilt here, the device idled first (its old
 * pipelines go); under dynamic resolution one with the PSConstants block
 * divides by fp_alpha.w instead, which the draw engine keeps at the
 * reciprocal of this scale, and is untouched, so a step idles nothing
 * (eng_fp_module_at). Descriptor sets stay too: a key holds a view's vid, never
 * reused, and every view made again gets a new one, so no stale set can match;
 * a pool is reset only by eng_set_room's rotation, once its fence is done.
 * The fallback depths are released, deferred as objects always are. The
 * targets come back zeroed. */
static void eng_rescale(void)
{
    const double t0 = eng_now_ms();
    eng_old_images_collect();   /* what an earlier rescale retired is done by now */
    eng_two_drop();   /* "two sizes": the frame-size images, made again at the new size on use */
    memset(s_samp_last, 0, sizeof s_samp_last);   /* (the mip bias may be another) */
    g_rsx_backend_scale = s_scale;
    u32 np = 0;
    AcquireSRWLockExclusive(&s_pipe_lock);
    __atomic_add_fetch(&s_pipe_gen, 1u, __ATOMIC_RELEASE);   /* builds in progress are of the old resolution */
    /* A pipeline to be destroyed below may be in a submit still running (the
     * frame just presented used it): the device is idled first when there is
     * one -- a frame-size image's, or a scene program with its scale baked.
     * Dynamic resolution's steps, whose programs read fp_alpha.w and which
     * never have frame-size images (no upscaler with it), destroy none. */
    { int destroys = 0;
      for (u32 i = 0; i < s_pipe_count && !destroys; i++) {
          const EngPipeline* p = &s_pipe[i];
          if (!p->ps_plain || !p->vs) continue;
          for (int k = 0; k < 3; k++)
              if (p->pso2[k] || (!p->fs_live && (p->pso[k] || p->psoh[k] || p->psoms[k]))) destroys = 1;
      }
      if (destroys) vkDeviceWaitIdle(s_dev); }
    for (u32 i = 0; i < s_pipe_count; i++) {
        EngPipeline* p = &s_pipe[i];
        if (!p->ps_plain || !p->vs) continue;
        /* A display buffer's frame-size module is of the old frame's size:
         * dropped whether or not the scene's own program is rebuilt. */
        p->fs2 = VK_NULL_HANDLE;   /* (a module of the table's) */
        for (int k = 0; k < 3; k++) {
            if (p->pso2[k]) vkDestroyPipeline(s_dev, p->pso2[k], NULL);
            p->pso2[k] = VK_NULL_HANDLE; p->failed2[k] = 0;
        }
        if (p->fs_live) continue;   /* one text at every scale: left alone */
        int live = 0;
        VkShaderModule fs = eng_fp_module(p->ps_plain, &live);   /* cached modules: not destroyed */
        if (!fs) continue;
        p->fs = fs;
        p->fs_live = (u8)live;
        for (int k = 0; k < 3; k++) {
            if (p->pso[k]) vkDestroyPipeline(s_dev, p->pso[k], NULL);
            p->pso[k] = VK_NULL_HANDLE; p->failed[k] = 0;
            if (p->psoh[k]) vkDestroyPipeline(s_dev, p->psoh[k], NULL);
            p->psoh[k] = VK_NULL_HANDLE; p->failedh[k] = 0;
            if (p->psoms[k]) vkDestroyPipeline(s_dev, p->psoms[k], NULL);
            p->psoms[k] = VK_NULL_HANDLE; p->failedms[k] = 0;
        }
        np++;
    }
    ReleaseSRWLockExclusive(&s_pipe_lock);
    for (u32 i = 0; i < s_fallback_n; i++) eng_obj_release(NULL, s_fallback_depth[i]);
    s_fallback_n = 0;
    u32 nt = 0;
    for (u32 i = 0; i < s_obj_count; i++) {
        EngObj* o = &s_obj[i];
        const u32 h = i + 1;
        if (o->retired || !o->img || !o->gw || !o->gh) continue;
        if (o->kind != OBJ_COLOR && o->kind != OBJ_DEPTH) continue;
        const int was = o->w != o->gw || o->h != o->gh;
        const int now = eng_scales(o->gw, o->gh);
        if (!was && !now) continue;
        const u32 nw = now ? sc_dim(o->gw) : o->gw, nh = now ? sc_dim(o->gh) : o->gh;
        if (nw == o->w && nh == o->h) continue;
        const int depth = o->kind == OBJ_DEPTH;
        const VkImageUsageFlags usage = depth
            ? eng_depth_usage()
            : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ii.imageType = VK_IMAGE_TYPE_2D; ii.format = o->fmt;
        ii.extent.width = nw; ii.extent.height = nh; ii.extent.depth = 1;
        ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL; ii.usage = usage; ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage img = VK_NULL_HANDLE;
        if (vkCreateImage(s_dev, &ii, NULL, &img) != VK_SUCCESS) continue;
        VkMemoryRequirements req; vkGetImageMemoryRequirements(s_dev, img, &req);
        MemAlloc mem;
        if (!mem_alloc(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1, &mem)) { vkDestroyImage(s_dev, img, NULL); continue; }
        vkBindImageMemory(s_dev, img, s_blk[mem.block].mem, mem.off);
        eng_view_retire(o->view, s_fence_value + 1);
        eng_view_retire(o->att, s_fence_value + 1);
        /* A display surface presented lately keeps its image: frames drawn
         * into it may not be shown yet (eng_carry_put). One nothing has drawn
         * into has no picture to keep -- its memory is whatever was there, and
         * showing that is worse than the black frame. */
        if (!depth && !o->fresh && o->layout != VK_IMAGE_LAYOUT_UNDEFINED && eng_present_recent(h))
            eng_carry_put(h, o->img, o->mem, o->layout, o->w, o->h, img);
        else
            eng_image_retire(o->img, o->mem);
        eng_ms_drop_later(o);   /* made again at its next MSAA pass */
        o->img = img; o->mem = mem; o->w = nw; o->h = nh; o->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        o->fresh = 1;   /* nothing has drawn into it yet (a present of it would be black) */
        o->pend_clear_c = 0; o->pend_clear_ds = 0;
        o->iid = eng_vid(); o->vid = o->iid;   /* a stale set's key must not match the new view */
        if (depth) {
            o->view = make_view(img, o->fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1, k_identity);
            o->att = make_view(img, o->fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 1, 1, k_identity);
        } else {
            o->view = make_view(img, o->fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
            o->att = make_view(img, o->fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
        }
        for (u32 v = 0; v < s_view_count; v++)
            if (s_view[v].surface == h) {
                EngObj* vo = eng_obj(s_view[v].view);
                if (!vo) continue;
                eng_view_retire(vo->view, s_fence_value + 1);
                eng_view_retire(vo->view2, s_fence_value + 1);
                vo->view = vo->view2 = VK_NULL_HANDLE;   /* made when it is next used (eng_view_follow) */
                vo->vid = vo->vid2 = 0;                  /* no set may match a gone view */
                vo->iid = vo->iid2 = 0;
                vo->w = nw; vo->h = nh;
            }
        eng_clear_new(h);
        nt++;
    }
    fprintf(stderr, "[RSX vulkan] internal resolution x%.2f (%ux%u): %u targets remade, %u programs rebuilt, %.2f ms\n",
            s_scale, sc_dim(s_width), sc_dim(s_height), nt, np, eng_now_ms() - t0);
}

/* g_rsx_display_reload: RSX_VSYNC / RSX_DISPLAY / RSX_WINDOW / RSX_SCALE /
 * RSX_HDR* changed (the settings page). On the window's thread, at the pump. */
static void eng_display_reload(void)
{
    g_rsx_display_reload = 0;
    if (s_rec_count && s_cmd_open) eng_submit(0, 1);   /* (a command buffer half recorded names what is remade here; the present and the pump both hand a frame's end over) */
    const EngDisplayMode od = s_display;
    const u32 ow = s_win_w, oh = s_win_h;
    const int ov = s_vsync;
    const float os = s_scale, oos = s_out_scale;
    const int osplit = s_split, omode = s_up_mode;
    const int ohdr = s_hdr_want;
    eng_read_hdr();
    /* HDR switched, or the display's changed (eng_hdr_poll): a new swap
     * chain; only the levels: from the next present. */
    const int hdr_new = s_hdr_want != ohdr || s_hdr_force;
    s_hdr_force = 0;
    if (!hdr_new && s_hdr_on) { const rsx_hdr_display d = rsx_hdr_display_query(s_hwnd); eng_hdr_levels(&d); eng_hdr_set_metadata(); }
    { const char* v = getenv("RSX_VSYNC"); s_vsync = (v && *v) ? (atoi(v) ? 1 : 0) : 1; }
    eng_read_scale();
    g_rsx_backend_scale = s_scale;   /* eng_rescale below, then fp_alpha.w at the next draw */
    { const char* dm = getenv("RSX_DISPLAY");
      const char* fs = getenv("RSX_FULLSCREEN");
      s_display = DISP_WINDOWED;
      if (dm && *dm) {
          if (!_stricmp(dm, "borderless") || !_stricmp(dm, "fullscreen") || !_stricmp(dm, "exclusive")) s_display = DISP_BORDERLESS;
      } else if (fs && *fs && *fs != '0') s_display = DISP_BORDERLESS;
      const char* ws = getenv("RSX_WINDOW");
      unsigned ww = 0, wh = 0;
      const int have_ws = ws && *ws && sscanf(ws, "%ux%u", &ww, &wh) == 2 && ww >= 320 && wh >= 240 && ww <= 16384 && wh <= 16384;
      s_win_w = s_width; s_win_h = s_height;
      if (s_display == DISP_WINDOWED) { if (have_ws) { s_win_w = ww; s_win_h = wh; } }
      else eng_screen_size(&s_win_w, &s_win_h); }
#ifdef PS3RECOMP_VULKAN_ENGINE_CONSOLE
    s_display = DISP_BORDERLESS; eng_screen_size(&s_win_w, &s_win_h);
#endif
    if (s_props.limits.maxUniformBufferRange < ENG_VEL_RANGE) g_rsx_motion_on = 0;   /* (as at the start: eng_two_init) */
    if (s_up_mode != omode) eng_up_fsr3_drop();   /* FSR 3.1's context is not kept for another mode (or none) */
    if (s_scale != os || s_out_scale != oos || s_split != osplit || s_up_mode != omode) eng_rescale();
    if (s_split && s_up_mode >= RSX_UPSCALE_TAA) eng_up_passes_ready();
    if ((u32)eng_ms_want() != s_ms_n) eng_ms_apply(eng_ms_want());
    if (s_display == od && s_win_w == ow && s_win_h == oh && s_vsync == ov && !hdr_new) return;
    vkDeviceWaitIdle(s_dev);
    if (s_display != od || s_win_w != ow || s_win_h != oh) {
#if defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
        /* nothing to move or resize */
#elif !defined(_WIN32)
        if (s_display == DISP_WINDOWED) {
            SDL_SetWindowFullscreen(s_hwnd, false);
            SDL_SetWindowResizable(s_hwnd, true);
            SDL_SetWindowSize(s_hwnd, (int)s_win_w, (int)s_win_h);
            SDL_SetWindowPosition(s_hwnd, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        } else {
            SDL_SetWindowFullscreenMode(s_hwnd, NULL);   /* the desktop's mode, borderless */
            SDL_SetWindowFullscreen(s_hwnd, true);
        }
        /* SDL 3 only asks the window system for these: wait until it has
         * done them, so the swap chain made next is the new size. */
        SDL_SyncWindow(s_hwnd);
#else
        if (s_display == DISP_WINDOWED) {
            RECT wr = {0, 0, (LONG)s_win_w, (LONG)s_win_h};
            AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
            const int w = wr.right - wr.left, h = wr.bottom - wr.top;
            /* centred on the display the window is on */
            u32 mw, mh;
            eng_screen_size(&mw, &mh);
            int x = s_mon_rect.left + ((int)mw - w) / 2, y = s_mon_rect.top + ((int)mh - h) / 2;
            if (x < s_mon_rect.left) x = s_mon_rect.left;
            if (y < s_mon_rect.top) y = s_mon_rect.top;
            SetWindowLongPtrA(s_hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowPos(s_hwnd, HWND_NOTOPMOST, x, y, w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        } else {
            SetWindowLongPtrA(s_hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowPos(s_hwnd, HWND_TOP, s_mon_rect.left, s_mon_rect.top, (int)s_win_w, (int)s_win_h,
                         SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        }
#endif
    }
    if (eng_swapchain_create() != 0) fprintf(stderr, "[RSX vulkan] could not remake the swap chain\n");
    fprintf(stderr, "[RSX vulkan] display: %s %ux%u, vsync %d\n",
            s_display == DISP_BORDERLESS ? "borderless" : "windowed", s_win_w, s_win_h, s_vsync);
}

/* RSX_HDR: every 60th pump, whether the displays changed or the window moved
 * to another (rsx_hdr_display_stale); then whether HDR is on for the one it
 * is on now, and a new swap chain if that is not what it has. */
static void eng_hdr_poll(void)
{
    static u32 n;
    if (!s_hdr_want || ++n % 60 || !rsx_hdr_display_stale(s_hwnd)) return;
    const rsx_hdr_display d = rsx_hdr_display_query(s_hwnd);
    if ((d.hdr && s_present_hdr_ps) != s_hdr_on) {
        fprintf(stderr, "[rsx engine/vulkan] HDR: the display %s HDR now; a new swap chain\n", d.hdr ? "has" : "has no");
        s_hdr_force = 1;
        g_rsx_display_reload = 1;
    } else if (s_hdr_on) {
        eng_hdr_levels(&d);
    }
}

int rsx_vulkan_engine_pump_messages(void)
{
    if (s_headless) return 0;
    if (s_ready && s_swap) eng_hdr_poll();
    /* A reload here only when nothing is recorded: eng_rescale (its RSX_SCALE
     * part) replaces the images a frame's recorded draws name, and the rest of
     * that frame would go to the new ones -- half a frame, or none. A frame's
     * own end applies it first (eng_present). */
    if (g_rsx_display_reload && s_ready && s_swap && (!s_cmd_open || !s_rec_count)) {
        /* A FIFO flip can precede the host's dynamic-resolution tick. An
         * empty command buffer may then be between passes of the next
         * frame. Leave a scale step to eng_present at the next flip. */
        const float scale = rsx_dynres_scale();
        if (scale <= 0.0f || scale == s_scale) eng_display_reload();
    }
#ifdef _WIN32
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return -1;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
#elif defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
    { static int shown;
      if (!shown) { shown = 1; ps3_console_first_frame(); } }
    if (ps3_console_pump()) s_window_closed = 1;
#else
    SDL_Event e;
    while (SDL_PollEvent(&e)) eng_sdl_event(&e);
    eng_mouse_apply();
#endif
    return s_window_closed ? -1 : 0;
}
