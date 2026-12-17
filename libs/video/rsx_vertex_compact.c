#include "rsx_vertex_compact.h"
#include "rsx_commands.h"
#include "rsx_vertex_formats.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static float rsx_compact_be_f32(const u8* p)
{
    const u32 w = ((u32)p[0] << 24) | ((u32)p[1] << 16) |
                  ((u32)p[2] << 8) | (u32)p[3];
    float f;
    memcpy(&f, &w, sizeof(f));
    return f;
}

static float rsx_compact_be_f16(const u8* p)
{
    const u16 h = (u16)((p[0] << 8) | p[1]);
    const u32 sign = (u32)(h >> 15) << 31;
    const u32 exp = (h >> 10) & 0x1F;
    const u32 man = h & 0x3FF;
    u32 out;
    if (exp == 0)
        out = sign;
    else if (exp == 31)
        out = sign | 0x7F800000u | (man << 13);
    else
        out = sign | ((exp + 112) << 23) | (man << 13);
    float f;
    memcpy(&f, &out, sizeof(f));
    return f;
}

#if defined(__aarch64__)
static inline void rsx_neon_decode_float(const u8* src, float* v, u32 n)
{
    if (n == 4) {
        const uint8x16_t b = vrev32q_u8(vld1q_u8(src));
        vst1q_f32(v, vreinterpretq_f32_u8(b));
    } else if (n == 3) {
        const uint8x8_t b = vrev32_u8(vld1_u8(src));
        vst1_f32(v, vreinterpret_f32_u8(b));
        v[2] = rsx_compact_be_f32(src + 8);
        v[3] = 1.0f;
    } else if (n == 2) {
        const uint8x8_t b = vrev32_u8(vld1_u8(src));
        vst1_f32(v, vreinterpret_f32_u8(b));
        v[2] = 0.0f;
        v[3] = 1.0f;
    } else {
        v[0] = rsx_compact_be_f32(src);
        v[1] = 0.0f;
        v[2] = 0.0f;
        v[3] = 1.0f;
    }
}

static inline void rsx_neon_decode_half(const u8* src, float* v, u32 n)
{
    if (n == 4) {
        const uint8x8_t b = vrev16_u8(vld1_u8(src));
        vst1q_f32(v, vcvt_f32_f16(vreinterpret_f16_u8(b)));
    } else {
        u16 raw[4] = {0, 0, 0, 0};
        memcpy(raw, src, (size_t)n * 2u);
        const uint8x8_t b = vrev16_u8(vreinterpret_u8_u16(vld1_u16(raw)));
        vst1q_f32(v, vcvt_f32_f16(vreinterpret_f16_u8(b)));
        v[3] = 1.0f;
    }
}

static inline void rsx_neon_decode_unorm8(const u8* src, float* v, u32 n)
{
    if (n == 4) {
        u32 w;
        memcpy(&w, src, 4);
        const uint8x8_t u8v = vreinterpret_u8_u32(vdup_n_u32(w));
        const uint16x8_t u16v = vmovl_u8(u8v);
        const uint32x4_t u32v = vmovl_u16(vget_low_u16(u16v));
        const float32x4_t fv = vmulq_n_f32(vcvtq_f32_u32(u32v), 1.0f / 255.0f);
        vst1q_f32(v, fv);
    } else {
        v[0] = v[1] = v[2] = 0.0f;
        v[3] = 1.0f;
        for (u32 c = 0; c < n; c++)
            v[c] = src[c] / 255.0f;
    }
}

static inline void rsx_neon_decode_uint8(const u8* src, float* v, u32 n)
{
    if (n == 4) {
        u32 w;
        memcpy(&w, src, 4);
        const uint8x8_t u8v = vreinterpret_u8_u32(vdup_n_u32(w));
        const uint16x8_t u16v = vmovl_u8(u8v);
        const uint32x4_t u32v = vmovl_u16(vget_low_u16(u16v));
        vst1q_f32(v, vcvtq_f32_u32(u32v));
    } else {
        v[0] = v[1] = v[2] = 0.0f;
        v[3] = 1.0f;
        for (u32 c = 0; c < n; c++)
            v[c] = (float)src[c];
    }
}

static inline void rsx_neon_decode_snorm16(const u8* src, float* v, u32 n)
{
    if (n == 4) {
        const int16x4_t s16v = vreinterpret_s16_u8(vrev16_u8(vld1_u8(src)));
        const int32x4_t s32v = vmovl_s16(s16v);
        const float32x4_t fv = vmulq_n_f32(vcvtq_f32_s32(s32v), 1.0f / 32767.0f);
        vst1q_f32(v, fv);
    } else {
        v[0] = v[1] = v[2] = 0.0f;
        v[3] = 1.0f;
        for (u32 c = 0; c < n; c++)
            v[c] = (s16)((src[c * 2] << 8) | src[c * 2 + 1]) / 32767.0f;
    }
}

static inline void rsx_neon_decode_sint16(const u8* src, float* v, u32 n)
{
    if (n == 4) {
        const int16x4_t s16v = vreinterpret_s16_u8(vrev16_u8(vld1_u8(src)));
        const int32x4_t s32v = vmovl_s16(s16v);
        vst1q_f32(v, vcvtq_f32_s32(s32v));
    } else {
        v[0] = v[1] = v[2] = 0.0f;
        v[3] = 1.0f;
        for (u32 c = 0; c < n; c++)
            v[c] = (float)(s16)((src[c * 2] << 8) | src[c * 2 + 1]);
    }
}
#endif

int rsx_vertex_decode_element(
    u32 type, u32 size, const u8* source, float out[4])
{
    if (!source || !out)
        return 0;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    for (u32 component = 0; component < size && component < 4;
         component++) {
        switch (type) {
        case RSX_VTX_TYPE_FLOAT:
            out[component] = rsx_compact_be_f32(source + component * 4);
            break;
        case RSX_VTX_TYPE_HALF:
            out[component] = rsx_compact_be_f16(source + component * 2);
            break;
        case RSX_VTX_TYPE_UNORM8:
            out[component] = source[component] / 255.0f;
            break;
        case RSX_VTX_TYPE_UINT8:
            out[component] = (float)source[component];
            break;
        case RSX_VTX_TYPE_SNORM16: {
            const s16 value = (s16)(
                (source[component * 2] << 8) | source[component * 2 + 1]);
            out[component] = value / 32767.0f;
            break;
        }
        case RSX_VTX_TYPE_SINT16: {
            const s16 value = (s16)(
                (source[component * 2] << 8) | source[component * 2 + 1]);
            out[component] = (float)value;
            break;
        }
        case RSX_VTX_TYPE_CMP32: {
            const u32 word =
                ((u32)source[0] << 24) | ((u32)source[1] << 16) |
                ((u32)source[2] << 8) | (u32)source[3];
            s32 x = (s32)(word & 0x7FF);
            s32 y = (s32)((word >> 11) & 0x7FF);
            s32 z = (s32)((word >> 22) & 0x3FF);
            if (x & 0x400) x -= 0x800;
            if (y & 0x400) y -= 0x800;
            if (z & 0x200) z -= 0x400;
            out[0] = (float)x / 1023.0f;
            out[1] = (float)y / 1023.0f;
            out[2] = (float)z / 511.0f;
            out[3] = 1.0f;
            return 1;
        }
        default:
            return 0;
        }
    }
    return 1;
}

void rsx_vertex_layout_plan_init(
    rsx_vertex_layout_plan* plan, u32 input_mask)
{
    if (!plan)
        return;
    memset(plan, 0, sizeof(*plan));
    plan->mask = input_mask & 0xFFFFu;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++)
        plan->slot_by_attr[attr] = -1;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        if (!(plan->mask & (1u << attr)))
            continue;
        const u32 slot = plan->count++;
        plan->attrs[slot] = (u8)attr;
        plan->slot_by_attr[attr] = (s8)slot;
    }
    plan->stride = (u32)plan->count * 16u;
}

void rsx_vertex_fetch_default(const rsx_dispatch* rsx, u32 attr, float out[4])
{
    rsx_dsp_vertex_default(rsx, attr, out);
    if (attr != 3)
        return;
    const u32 base = (0x1C00u + attr * 0x10u) >> 2;
    const u32 written = rsx->seen[base] | rsx->seen[base + 1] |
        rsx->seen[base + 2] | rsx->seen[base + 3];
    /* Preserve the legacy white color fallback only for an unwritten
     * attribute. An explicit (0,0,0,1) is shader input, even when it equals
     * the hardware default; a shader may swizzle x into output alpha. */
    if (!written && out[0] == 0.0f && out[1] == 0.0f &&
        out[2] == 0.0f && out[3] == 1.0f)
        out[0] = out[1] = out[2] = 1.0f;
}

void rsx_vertex_fetch_plan_init(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const rsx_vertex_layout_plan* layout,
    rsx_vertex_guest_ptr_fn guest_ptr, void* guest_user)
{
    if (!plan || !rsx || !layout)
        return;
    memset(plan, 0, sizeof(*plan));
    plan->layout = *layout;
    plan->base_offset = rsx_dsp_vertex_data_base_offset(rsx);
    plan->divider_mask = rsx_dsp_reg(rsx, 0x1FC0);
    plan->guest_ptr = guest_ptr;
    plan->guest_user = guest_user;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        rsx_dsp_get_vertex_attr(rsx, attr, &fetch->desc);
        fetch->elem_size =
            rsx_vertex_attrib_size(fetch->desc.type, fetch->desc.size);
        /* A zero stride is a constant attribute: every vertex reads the one
         * element at the offset (RPCS3 treats it the same way). Reading it as
         * tightly packed handed vertex N the N-th element past it -- for
         * Unreal Engine 3's shared white vertex-colour stream, white for the
         * first vertex and the zeros that follow for the rest, so every mesh
         * without its own vertex colours rendered black. */
        fetch->stride = fetch->desc.stride;
        rsx_vertex_fetch_default(rsx, attr, fetch->default_value);
    }
}

u32 rsx_vertex_inline_layout(
    const rsx_dispatch* rsx, u32 offsets[RSX_DSP_NUM_VERTEX_ATTR])
{
    u32 packed = 0, declared = 0;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        rsx_dsp_vertex_attr desc;
        rsx_dsp_get_vertex_attr(rsx, attr, &desc);
        if (offsets)
            offsets[attr] = packed;
        if (!desc.type || !desc.size)
            continue;
        packed += rsx_vertex_attrib_size(desc.type, desc.size);
        if (desc.stride > declared)
            declared = desc.stride;
    }
    return declared ? declared : packed;
}

void rsx_vertex_fetch_plan_set_inline(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const u8* data, u32 bytes)
{
    if (!plan)
        return;
    plan->inline_data = NULL;
    plan->inline_bytes = 0;
    if (!data || !bytes || !rsx)
        return;
    plan->inline_stride = rsx_vertex_inline_layout(rsx, plan->inline_off);
    plan->inline_data = data;
    plan->inline_bytes = bytes;
}

void rsx_vertex_fetch_plan_prepare(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count)
{
    if (!plan)
        return;
    /* Ordinary per-vertex attributes (rsx_vertex_freq_plain) all span the same
     * elements: find them once for the draw instead of once per attribute.
     * The per-attribute walk was 2.2 ms of the RSX thread a frame in
     * inFAMOUS 2's New Marais. */
    int plain_known = 0;
    u32 plain_first = UINT_MAX, plain_last = 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        fetch->stable_base = NULL;
        fetch->stable_first = 0;
        fetch->stable_last = 0;
        if (!refs || !count ||
            !fetch->desc.type || !fetch->desc.size || !fetch->elem_size)
            continue;

        /* INLINE_ARRAY: the stream is already one contiguous, correctly
         * strided array per attribute, which is exactly what stable_base
         * describes -- so it needs no resolver and no bounds fallback, only
         * the right base. */
        if (plan->inline_data) {
            const u32 stride = plan->inline_stride ? plan->inline_stride
                             : fetch->stride ? fetch->stride : fetch->elem_size;
            const u32 off = plan->inline_off[attr];
            if (!stride || off + fetch->elem_size > stride)
                continue;
            const u32 verts = plan->inline_bytes / stride;
            if (!verts)
                continue;
            fetch->stride = stride;
            fetch->stable_base = plan->inline_data + off;
            fetch->stable_first = 0;
            fetch->stable_last = verts - 1;
            continue;
        }

        if (!plan->guest_ptr)
            continue;

        u32 first = UINT_MAX;
        u32 last = 0;
        if (rsx_vertex_freq_plain(fetch->desc.frequency,
                                  (plan->divider_mask >> attr) & 1u)) {
            if (!plain_known) {
                plain_known = 1;
                for (u32 i = 0; i < count; i++) {
                    const u32 element = rsx_vertex_element_index(
                        refs[i].vertex_id, refs[i].base_index, 0, 0);
                    if (element < plain_first) plain_first = element;
                    if (element > plain_last) plain_last = element;
                }
            }
            first = plain_first;
            last = plain_last;
        } else for (u32 i = 0; i < count; i++) {
            const u32 element = rsx_vertex_element_index(
                refs[i].vertex_id, refs[i].base_index,
                fetch->desc.frequency,
                (plan->divider_mask >> attr) & 1u);
            if (element < first) first = element;
            if (element > last) last = element;
        }

        const u64 prefix = rsx_dsp_resolve_vertex_offset(
            plan->base_offset, fetch->desc.offset);
        const u64 start = prefix + (u64)first * fetch->stride;
        const u64 end =
            prefix + (u64)last * fetch->stride + fetch->elem_size;
        if (start > UINT_MAX || end > 0x100000000ull || end <= start ||
            end - start > UINT_MAX)
            continue;

        const u8* base = plan->guest_ptr(
            plan->guest_user, fetch->desc.location, (u32)start,
            (u32)(end - start));
        if (!base)
            continue;
        fetch->stable_base = base;
        fetch->stable_first = first;
        fetch->stable_last = last;
    }
}

/* One attribute of one vertex, exactly as rsx_vertex_fetch_one does it. */
static int rsx_vertex_fetch_attr_value(
    const rsx_vertex_fetch_plan* plan, u32 attr,
    const rsx_vertex_ref* ref, float* value)
{
    const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
    if (!fetch->desc.type || !fetch->desc.size) {
        memcpy(value, fetch->default_value, 16);
        return 1;
    }

    const u32 element = rsx_vertex_element_index(
        ref->vertex_id, ref->base_index, fetch->desc.frequency,
        (plan->divider_mask >> attr) & 1u);
    const u8* source = NULL;
    if (fetch->stable_base &&
        element >= fetch->stable_first && element <= fetch->stable_last) {
        source = fetch->stable_base +
            (u64)(element - fetch->stable_first) * fetch->stride;
    } else if (plan->inline_data) {
        /* An inline draw has no vertex array to fall back to: the array
         * offsets still hold whatever the last ordinary draw bound, and
         * reading them would feed this draw another mesh's vertices.
         * An attribute the stream does not supply gets its default,
         * which is what the hardware feeds. */
        source = NULL;
    } else if (plan->guest_ptr) {
        const u32 offset =
            rsx_dsp_resolve_vertex_offset(plan->base_offset,
                                          fetch->desc.offset) +
            element * fetch->stride;
        source = plan->guest_ptr(
            plan->guest_user, fetch->desc.location, offset,
            fetch->elem_size);
    }

    if (source && rsx_vertex_decode_element(
            fetch->desc.type, fetch->desc.size, source, value))
        return 1;
    if (attr == 0)
        return 0;
    memcpy(value, fetch->default_value, 16);
    return 1;
}

int rsx_vertex_fetch_one(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* ref, u8* out)
{
    if (!plan || !ref || (!out && plan->layout.stride))
        return 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++)
        if (!rsx_vertex_fetch_attr_value(plan, plan->layout.attrs[slot], ref,
                                   (float*)(out + slot * 16u)))
            return 0;
    return 1;
}

/* The stable-range loop for one attribute and one vertex type: `decode`
 * reads `src` into `v` (pre-set to 0,0,0,1) for components c < n. Elements
 * outside the stable range take the one-vertex path. */
#define RSX_FETCH_LOOP(decode)                                                  \
    for (u32 i = 0; i < count; i++) {                                           \
        float* v = (float*)(out + (size_t)i * stride + slot * 16u);             \
        const u32 element = plain                                               \
            ? ((refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu)          \
            : rsx_vertex_element_index(refs[i].vertex_id, refs[i].base_index,   \
                                       fetch->desc.frequency, modulo);          \
        if (element - first > span) {                                          \
            if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i], v)) return 0;      \
            continue;                                                           \
        }                                                                       \
        const u8* src = base + (u64)(element - first) * fstride;                \
        v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;                                 \
        for (u32 c = 0; c < n; c++) { decode; }                                 \
    }

int rsx_vertex_fetch_many(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out)
{
    if (!plan || (!refs && count) || (!out && plan->layout.stride && count))
        return 0;
    const u32 stride = plan->layout.stride;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        const u8* base = fetch->stable_base;
        const u32 type = fetch->desc.type;
        if (!type || !fetch->desc.size || !base ||
            type < RSX_VTX_TYPE_SNORM16 || type > RSX_VTX_TYPE_UINT8) {
            for (u32 i = 0; i < count; i++)
                if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i],
                        (float*)(out + (size_t)i * stride + slot * 16u)))
                    return 0;
            continue;
        }
        const u32 first = fetch->stable_first;
        const u32 span = fetch->stable_last - first;
        const u32 fstride = fetch->stride;
        const u32 modulo = (plan->divider_mask >> attr) & 1u;
        const int plain = rsx_vertex_freq_plain(fetch->desc.frequency, modulo);
        const u32 n = fetch->desc.size < 4 ? fetch->desc.size : 4;
#if defined(__aarch64__)
#define RSX_FETCH_LOOP_VEC(decode_vec)                                          \
    for (u32 i = 0; i < count; i++) {                                           \
        float* v = (float*)(out + (size_t)i * stride + slot * 16u);             \
        const u32 element = plain                                               \
            ? ((refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu)          \
            : rsx_vertex_element_index(refs[i].vertex_id, refs[i].base_index,   \
                                       fetch->desc.frequency, modulo);          \
        if (element - first > span) {                                          \
            if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i], v)) return 0;      \
            continue;                                                           \
        }                                                                       \
        const u8* src = base + (u64)(element - first) * fstride;                \
        decode_vec;                                                             \
    }
#endif

        switch (type) {
#if defined(__aarch64__)
        case RSX_VTX_TYPE_FLOAT:
            RSX_FETCH_LOOP_VEC(rsx_neon_decode_float(src, v, n))
            break;
        case RSX_VTX_TYPE_HALF:
            RSX_FETCH_LOOP_VEC(rsx_neon_decode_half(src, v, n))
            break;
        case RSX_VTX_TYPE_UNORM8:
            RSX_FETCH_LOOP_VEC(rsx_neon_decode_unorm8(src, v, n))
            break;
        case RSX_VTX_TYPE_UINT8:
            RSX_FETCH_LOOP_VEC(rsx_neon_decode_uint8(src, v, n))
            break;
        case RSX_VTX_TYPE_SNORM16:
            RSX_FETCH_LOOP_VEC(rsx_neon_decode_snorm16(src, v, n))
            break;
        case RSX_VTX_TYPE_SINT16:
            RSX_FETCH_LOOP_VEC(rsx_neon_decode_sint16(src, v, n))
            break;
#else
        case RSX_VTX_TYPE_FLOAT:
            RSX_FETCH_LOOP(v[c] = rsx_compact_be_f32(src + c * 4))
            break;
        case RSX_VTX_TYPE_HALF:
            RSX_FETCH_LOOP(v[c] = rsx_compact_be_f16(src + c * 2))
            break;
        case RSX_VTX_TYPE_UNORM8:
            RSX_FETCH_LOOP(v[c] = src[c] / 255.0f)
            break;
        case RSX_VTX_TYPE_UINT8:
            RSX_FETCH_LOOP(v[c] = (float)src[c])
            break;
        case RSX_VTX_TYPE_SNORM16:
            RSX_FETCH_LOOP(v[c] = (s16)((src[c * 2] << 8) | src[c * 2 + 1]) / 32767.0f)
            break;
        case RSX_VTX_TYPE_SINT16:
            RSX_FETCH_LOOP(v[c] = (float)(s16)((src[c * 2] << 8) | src[c * 2 + 1]))
            break;
#endif
        default:   /* RSX_VTX_TYPE_CMP32: one packed word, whatever the size */
            for (u32 i = 0; i < count; i++)
                if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i],
                        (float*)(out + (size_t)i * stride + slot * 16u)))
                    return 0;
            break;
        }
#if defined(__aarch64__)
#undef RSX_FETCH_LOOP_VEC
#endif
    }
    return 1;
}
#undef RSX_FETCH_LOOP

/* ---- rsx_vertex_fetch_all ------------------------------------------------ */

static inline u32 rsx_fa_be32(const u8* p) { u32 w; memcpy(&w, p, 4); return __builtin_bswap32(w); }
#if !defined(__aarch64__)
static inline u16 rsx_fa_be16(const u8* p) { u16 w; memcpy(&w, p, 2); return __builtin_bswap16(w); }
static inline float rsx_fa_f32(u32 w) { float f; memcpy(&f, &w, 4); return f; }
#endif

/* The source of refs[i]'s element for one attribute, resolved exactly as
 * rsx_vertex_fetch_one does: the prepared contiguous span, nothing for an
 * inline draw outside its stream, or a per-element guest lookup. */
static inline const u8* rsx_fa_source(const rsx_vertex_fetch_plan* plan,
                                      const rsx_vertex_fetch_attr* fetch,
                                      u32 attr, const rsx_vertex_ref* ref)
{
    const u32 element = rsx_vertex_element_index(
        ref->vertex_id, ref->base_index, fetch->desc.frequency,
        (plan->divider_mask >> attr) & 1u);
    if (fetch->stable_base &&
        element >= fetch->stable_first && element <= fetch->stable_last)
        return fetch->stable_base + (u64)(element - fetch->stable_first) * fetch->stride;
    if (plan->inline_data)
        return NULL;
    if (plan->guest_ptr)
        return plan->guest_ptr(plan->guest_user, fetch->desc.location,
                               plan->base_offset + fetch->desc.offset + element * fetch->stride,
                               fetch->elem_size);
    return NULL;
}

/* The usual case of rsx_vertex_fetch_all: an ordinary per-vertex array whose
 * whole span was mapped, one loop per format and size, every component read
 * before any is written. How many vertices were done; the caller does the rest
 * (a format and size without a loop here, or a vertex outside the span). */
#define RSX_FA_RUN(READ, X, Y, Z, W)                                           \
    for (; i < count; i++) {                                                   \
        const u32 rel = ((refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu) - first; \
        if (rel > span) break;                                                 \
        const u8* s = base + (size_t)rel * stride;                             \
        READ                                                                   \
        const float v[4] = { X, Y, Z, W };                                     \
        memcpy(col + (size_t)i * ostride, v, 16);                              \
    }                                                                          \
    break;
#if defined(__aarch64__)
#define RSX_FA_RUN_VEC(decode_vec)                                             \
    for (; i < count; i++) {                                                   \
        const u32 rel = ((refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu) - first; \
        if (rel > span) break;                                                 \
        const u8* s = base + (size_t)rel * stride;                             \
        decode_vec;                                                            \
    }                                                                          \
    break;
#endif
static u32 rsx_fa_run(const rsx_vertex_fetch_attr* fetch, const rsx_vertex_ref* refs, u32 count,
                      u8* col, u32 ostride, u32 type, u32 n)
{
    const u8* const base = fetch->stable_base;
    const u32 first = fetch->stable_first, span = fetch->stable_last - first;
    const u32 stride = fetch->stride;
    u32 i = 0;
    switch (type * 8u + n) {
#if defined(__aarch64__)
    case RSX_VTX_TYPE_FLOAT * 8 + 1: RSX_FA_RUN_VEC(rsx_neon_decode_float(s, (float*)(col + (size_t)i * ostride), 1))
    case RSX_VTX_TYPE_FLOAT * 8 + 2: RSX_FA_RUN_VEC(rsx_neon_decode_float(s, (float*)(col + (size_t)i * ostride), 2))
    case RSX_VTX_TYPE_FLOAT * 8 + 3: RSX_FA_RUN_VEC(rsx_neon_decode_float(s, (float*)(col + (size_t)i * ostride), 3))
    case RSX_VTX_TYPE_FLOAT * 8 + 4: RSX_FA_RUN_VEC(rsx_neon_decode_float(s, (float*)(col + (size_t)i * ostride), 4))
    case RSX_VTX_TYPE_HALF * 8 + 1: RSX_FA_RUN_VEC(rsx_neon_decode_half(s, (float*)(col + (size_t)i * ostride), 1))
    case RSX_VTX_TYPE_HALF * 8 + 2: RSX_FA_RUN_VEC(rsx_neon_decode_half(s, (float*)(col + (size_t)i * ostride), 2))
    case RSX_VTX_TYPE_HALF * 8 + 3: RSX_FA_RUN_VEC(rsx_neon_decode_half(s, (float*)(col + (size_t)i * ostride), 3))
    case RSX_VTX_TYPE_HALF * 8 + 4: RSX_FA_RUN_VEC(rsx_neon_decode_half(s, (float*)(col + (size_t)i * ostride), 4))
    case RSX_VTX_TYPE_UNORM8 * 8 + 4: RSX_FA_RUN_VEC(rsx_neon_decode_unorm8(s, (float*)(col + (size_t)i * ostride), 4))
    case RSX_VTX_TYPE_UINT8 * 8 + 4: RSX_FA_RUN_VEC(rsx_neon_decode_uint8(s, (float*)(col + (size_t)i * ostride), 4))
    case RSX_VTX_TYPE_SNORM16 * 8 + 2: RSX_FA_RUN_VEC(rsx_neon_decode_snorm16(s, (float*)(col + (size_t)i * ostride), 2))
    case RSX_VTX_TYPE_SNORM16 * 8 + 4: RSX_FA_RUN_VEC(rsx_neon_decode_snorm16(s, (float*)(col + (size_t)i * ostride), 4))
    case RSX_VTX_TYPE_SINT16 * 8 + 4: RSX_FA_RUN_VEC(rsx_neon_decode_sint16(s, (float*)(col + (size_t)i * ostride), 4))
#else
#define F_(c) const float f##c = rsx_fa_f32(rsx_fa_be32(s + (c) * 4u));
    case RSX_VTX_TYPE_FLOAT * 8 + 1: RSX_FA_RUN(F_(0), f0, 0.0f, 0.0f, 1.0f)
    case RSX_VTX_TYPE_FLOAT * 8 + 2: RSX_FA_RUN(F_(0) F_(1), f0, f1, 0.0f, 1.0f)
    case RSX_VTX_TYPE_FLOAT * 8 + 3: RSX_FA_RUN(F_(0) F_(1) F_(2), f0, f1, f2, 1.0f)
    case RSX_VTX_TYPE_FLOAT * 8 + 4: RSX_FA_RUN(F_(0) F_(1) F_(2) F_(3), f0, f1, f2, f3)
#undef F_
#define H_(c) const float f##c = rsx_compact_be_f16(s + (c) * 2u);
    case RSX_VTX_TYPE_HALF * 8 + 2: RSX_FA_RUN(H_(0) H_(1), f0, f1, 0.0f, 1.0f)
    case RSX_VTX_TYPE_HALF * 8 + 4: RSX_FA_RUN(H_(0) H_(1) H_(2) H_(3), f0, f1, f2, f3)
#undef H_
    case RSX_VTX_TYPE_UNORM8 * 8 + 4:
        RSX_FA_RUN(, s[0] / 255.0f, s[1] / 255.0f, s[2] / 255.0f, s[3] / 255.0f)
    case RSX_VTX_TYPE_UINT8 * 8 + 4:
        RSX_FA_RUN(, (float)s[0], (float)s[1], (float)s[2], (float)s[3])
#define S_(c) const float f##c = (s16)rsx_fa_be16(s + (c) * 2u) / 32767.0f;
    case RSX_VTX_TYPE_SNORM16 * 8 + 2: RSX_FA_RUN(S_(0) S_(1), f0, f1, 0.0f, 1.0f)
    case RSX_VTX_TYPE_SNORM16 * 8 + 4: RSX_FA_RUN(S_(0) S_(1) S_(2) S_(3), f0, f1, f2, f3)
#undef S_
#endif
    default: break;
    }
    return i;
}
#if defined(__aarch64__)
#undef RSX_FA_RUN_VEC
#endif
#undef RSX_FA_RUN

int rsx_vertex_fetch_all(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out)
{
    if (!plan || (!refs && count))
        return 0;
    const u32 ostride = plan->layout.stride;
    if (!ostride)
        return 1;
    if (!out)
        return 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        u8* col = out + slot * 16u;
        const u32 type = fetch->desc.type, size = fetch->desc.size;
        if (!type || !size) {
            for (u32 i = 0; i < count; i++)
                memcpy(col + (size_t)i * ostride, fetch->default_value, 16);
            continue;
        }
        const u32 n = size < 4 ? size : 4;
        u32 from = 0;
        if (fetch->stable_base && rsx_vertex_freq_plain(fetch->desc.frequency, (plan->divider_mask >> attr) & 1u))
            from = rsx_fa_run(fetch, refs, count, col, ostride, type, n);
        if (from == count)
            continue;
        /* One loop per format. A source that cannot be read, or a format
         * this engine does not decode, gets the attribute's default -- and
         * fails the draw for ATTR0 -- as in rsx_vertex_fetch_one. */
#define RSX_FA_LOOP(...)                                                       \
        for (u32 i = from; i < count; i++) {                                      \
            float* v = (float*)(col + (size_t)i * ostride);                    \
            const u8* s = rsx_fa_source(plan, fetch, attr, &refs[i]);          \
            if (!s) {                                                          \
                if (attr == 0) return 0;                                       \
                memcpy(v, fetch->default_value, 16);                           \
                continue;                                                      \
            }                                                                  \
            v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;                            \
            __VA_ARGS__                                                        \
        }
#if defined(__aarch64__)
#define RSX_FA_LOOP_VEC(decode_vec)                                            \
        for (u32 i = from; i < count; i++) {                                   \
            float* v = (float*)(col + (size_t)i * ostride);                    \
            const u8* s = rsx_fa_source(plan, fetch, attr, &refs[i]);          \
            if (!s) {                                                          \
                if (attr == 0) return 0;                                       \
                memcpy(v, fetch->default_value, 16);                           \
                continue;                                                      \
            }                                                                  \
            decode_vec;                                                        \
        }
#endif
        switch (type) {
#if defined(__aarch64__)
        case RSX_VTX_TYPE_FLOAT:
            RSX_FA_LOOP_VEC(rsx_neon_decode_float(s, v, n))
            break;
        case RSX_VTX_TYPE_HALF:
            RSX_FA_LOOP_VEC(rsx_neon_decode_half(s, v, n))
            break;
        case RSX_VTX_TYPE_UNORM8:
            RSX_FA_LOOP_VEC(rsx_neon_decode_unorm8(s, v, n))
            break;
        case RSX_VTX_TYPE_UINT8:
            RSX_FA_LOOP_VEC(rsx_neon_decode_uint8(s, v, n))
            break;
        case RSX_VTX_TYPE_SNORM16:
            RSX_FA_LOOP_VEC(rsx_neon_decode_snorm16(s, v, n))
            break;
        case RSX_VTX_TYPE_SINT16:
            RSX_FA_LOOP_VEC(rsx_neon_decode_sint16(s, v, n))
            break;
#else
        case RSX_VTX_TYPE_FLOAT:
            RSX_FA_LOOP(for (u32 c = 0; c < n; c++) v[c] = rsx_fa_f32(rsx_fa_be32(s + c * 4));)
            break;
        case RSX_VTX_TYPE_HALF:
            RSX_FA_LOOP(for (u32 c = 0; c < n; c++) v[c] = rsx_compact_be_f16(s + c * 2);)
            break;
        case RSX_VTX_TYPE_UNORM8:
            RSX_FA_LOOP(for (u32 c = 0; c < n; c++) v[c] = s[c] / 255.0f;)
            break;
        case RSX_VTX_TYPE_UINT8:
            RSX_FA_LOOP(for (u32 c = 0; c < n; c++) v[c] = (float)s[c];)
            break;
        case RSX_VTX_TYPE_SNORM16:
            RSX_FA_LOOP(for (u32 c = 0; c < n; c++) v[c] = (s16)rsx_fa_be16(s + c * 2) / 32767.0f;)
            break;
        case RSX_VTX_TYPE_SINT16:
            RSX_FA_LOOP(for (u32 c = 0; c < n; c++) v[c] = (float)(s16)rsx_fa_be16(s + c * 2);)
            break;
#endif
        case RSX_VTX_TYPE_CMP32:
            RSX_FA_LOOP({ const u32 word = rsx_fa_be32(s);
                          s32 x = (s32)(word & 0x7FF), y = (s32)((word >> 11) & 0x7FF), z = (s32)((word >> 22) & 0x3FF);
                          if (x & 0x400) x -= 0x800;
                          if (y & 0x400) y -= 0x800;
                          if (z & 0x200) z -= 0x400;
                          v[0] = (float)x / 1023.0f; v[1] = (float)y / 1023.0f; v[2] = (float)z / 511.0f; v[3] = 1.0f; })
            break;
        default:
            if (attr == 0) return 0;
            for (u32 i = from; i < count; i++)
                memcpy(col + (size_t)i * ostride, fetch->default_value, 16);
            break;
        }
#if defined(__aarch64__)
#undef RSX_FA_LOOP_VEC
#endif
#undef RSX_FA_LOOP
    }
    return 1;
}

static u64 rsx_vertex_remap_hash(u64 value)
{
    value ^= value >> 33;
    value *= 0xff51afd7ed558ccdull;
    value ^= value >> 33;
    value *= 0xc4ceb9fe1a85ec53ull;
    value ^= value >> 33;
    return value;
}

/* The dense path: every reference shares one base index and the vertex ids
 * span at most RSX_REMAP_DENSE_MAX, which is every indexed draw and every
 * array draw in practice. vertex_id - lowest id indexes the table directly
 * instead of hashing; the result -- first-use order, the occurrence map --
 * is the hash path's exactly. Returns 0, having changed nothing, when the
 * draw does not qualify. */
#define RSX_REMAP_DENSE_MAX (1u << 20)
static int rsx_vertex_remap_dense(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count)
{
    const u32 base = refs[0].base_index;
    u32 lo = refs[0].vertex_id, hi = lo;
    for (u32 i = 1; i < count; i++) {
        if (refs[i].base_index != base) return 0;
        const u32 v = refs[i].vertex_id;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    const u64 range = (u64)hi - lo + 1u;
    if (range > RSX_REMAP_DENSE_MAX) return 0;
    if (range > remap->dense_capacity) {
        u32 cap = remap->dense_capacity ? remap->dense_capacity : 4096u;
        while (cap < range) cap *= 2u;
        u64* d = (u64*)realloc(remap->dense, (size_t)cap * sizeof(u64));
        if (!d) return 0;
        memset(d, 0, (size_t)cap * sizeof(u64));
        remap->dense = d;
        remap->dense_capacity = cap;
        remap->dense_generation = 0;
    }
    if (!++remap->dense_generation) {
        memset(remap->dense, 0, (size_t)remap->dense_capacity * sizeof(u64));
        remap->dense_generation = 1u;
    }
    const u32 gen = remap->dense_generation;
    const u64 tag = (u64)gen << 32;
    u64* const dense = remap->dense;
    u32* const occ_map = remap->occurrence_to_unique;
    u32 unique = 0;
    for (u32 occurrence = 0; occurrence < count; occurrence++) {
        const rsx_vertex_ref ref = refs[occurrence];
        u64* e = &dense[ref.vertex_id - lo];
        if ((u32)(*e >> 32) != gen) {
            *e = tag | unique;
            refs[unique] = ref;
            occ_map[occurrence] = unique++;
        } else {
            occ_map[occurrence] = (u32)*e;
        }
    }
    *unique_count = unique;
    return 1;
}

int rsx_vertex_remap_build(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count)
{
    if (!remap || (!refs && count) || !unique_count)
        return 0;
    *unique_count = count;
    if (!count)
        return 1;

    if (count > remap->occurrence_capacity) {
        u32* occurrences = (u32*)realloc(
            remap->occurrence_to_unique, (size_t)count * sizeof(u32));
        if (!occurrences)
            return 0;
        remap->occurrence_to_unique = occurrences;
        remap->occurrence_capacity = count;
    }

    /* RSX_REMAP_HASH=1: always the hash path below. */
    static int hash_only = -1;
    if (hash_only < 0) hash_only = getenv("RSX_REMAP_HASH") ? 1 : 0;
    if (!hash_only && rsx_vertex_remap_dense(remap, refs, count, unique_count))
        return 1;

    if (count > UINT_MAX / 2u)
        return 0;
    u32 slot_capacity = 16u;
    const u32 required_slots = count * 2u;
    while (slot_capacity < required_slots) {
        if (slot_capacity > UINT_MAX / 2u)
            return 0;
        slot_capacity *= 2u;
    }
    if (slot_capacity > remap->slot_capacity) {
        rsx_vertex_remap_slot* slots = (rsx_vertex_remap_slot*)realloc(
            remap->slots, (size_t)slot_capacity * sizeof(*slots));
        if (!slots)
            return 0;
        remap->slots = slots;
        remap->slot_capacity = slot_capacity;
        memset(remap->slots, 0,
               (size_t)remap->slot_capacity * sizeof(*remap->slots));
        remap->generation = 1u;
    } else {
        remap->generation++;
        if (!remap->generation) {
            memset(remap->slots, 0,
                   (size_t)remap->slot_capacity * sizeof(*remap->slots));
            remap->generation = 1u;
        }
    }

    u32 unique = 0;
    const u32 mask = remap->slot_capacity - 1u;
    for (u32 occurrence = 0; occurrence < count; occurrence++) {
        const rsx_vertex_ref ref = refs[occurrence];
        const u64 key = ((u64)ref.base_index << 32) | ref.vertex_id;
        u32 slot_index = (u32)rsx_vertex_remap_hash(key) & mask;
        for (;;) {
            rsx_vertex_remap_slot* slot = &remap->slots[slot_index];
            if (slot->generation != remap->generation) {
                slot->key = key;
                slot->value = unique;
                slot->generation = remap->generation;
                refs[unique] = ref;
                remap->occurrence_to_unique[occurrence] = unique;
                unique++;
                break;
            }
            if (slot->key == key) {
                remap->occurrence_to_unique[occurrence] = slot->value;
                break;
            }
            slot_index = (slot_index + 1u) & mask;
        }
    }
    *unique_count = unique;
    return 1;
}

u32 rsx_vertex_remap_index(
    const rsx_vertex_remap* remap, u32 occurrence)
{
    return remap && occurrence < remap->occurrence_capacity
        ? remap->occurrence_to_unique[occurrence] : occurrence;
}

void rsx_vertex_remap_destroy(rsx_vertex_remap* remap)
{
    if (!remap)
        return;
    free(remap->occurrence_to_unique);
    free(remap->slots);
    free(remap->dense);
    memset(remap, 0, sizeof(*remap));
}

int rsx_vertex_topology_plan(
    u32 primitive, int refs_remapped, int* indexed)
{
    if (!indexed)
        return 0;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES:
        *indexed = refs_remapped != 0;
        return 1;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_QUADS:
        *indexed = 1;
        return 1;
    default:
        *indexed = 0;
        return 0;
    }
}
