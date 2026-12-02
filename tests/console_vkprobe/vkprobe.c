/*
 * ps3recomp - a console's Vulkan driver, asked the questions the draw engine
 * depends on
 *
 * The console self-test (tests/console_selftest) shows that the driver comes
 * up and presents. This goes one step further, without a game: the few
 * things libs/video/rsx_vulkan_engine.c does that a driver, or an emulator of
 * the GPU under it, is most likely to get wrong, each reduced to a check
 * whose right answer is known.
 *
 *   copies    an image read back into a buffer (the engine's frame grabs and
 *             the guest's own reads of a surface): after an upload, and
 *             after the GPU wrote the image, whole and as four stripes
 *             (RSX_VK_READBACK_STRIPES);
 *   fetches   a fragment shader reading a texel with Load, as the engine's
 *             depth resolve helpers do, and through a sampler: of a colour
 *             image, and of a depth image that was cleared or drawn to, in
 *             the engine's depth format (D32F_S8) and in plain D32F;
 *   packing   the helper that packs depth into RGBA8 with shifts and masks.
 *
 * Everything the guest samples as a depth texture -- shadow maps, soft
 * particles, depth of field -- comes through those helpers: where a fetch
 * of a depth image reads zero, a game draws with no shadows and no smoke,
 * and nothing else looks wrong.
 *
 * One line a check on stdout, "OK" or "FAIL" and what was read; the exit
 * status is the number of checks that failed. It needs the console's side
 * of runtime/platform/host_console.h for one thing, the driver's entry
 * point, and the runtime's HLSL translation; it draws nothing on the display.
 */
#include "host_console.h"
#include "rsx_shader_spirv.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FNS(X) \
    X(vkCreateInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) X(vkCreateDevice) \
    X(vkGetDeviceQueue) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) X(vkResetCommandPool) X(vkQueueSubmit) X(vkCreateFence) X(vkWaitForFences) \
    X(vkResetFences) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkBindBufferMemory) \
    X(vkMapMemory) X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImageToBuffer) X(vkCreateShaderModule) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) \
    X(vkCreateSampler) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdDraw) X(vkDeviceWaitIdle)
#define X(n) static PFN_##n n;
FNS(X)
#undef X

static VkInstance s_inst; static VkPhysicalDevice s_phys; static VkDevice s_dev; static VkQueue s_queue;
static VkCommandPool s_pool; static VkCommandBuffer s_cmd; static VkFence s_fence;
static VkPhysicalDeviceMemoryProperties s_mp;
static VkDescriptorSetLayout s_dsl; static VkPipelineLayout s_pl; static VkDescriptorPool s_dpool; static VkSampler s_sampler;
static int s_checks, s_failed;

typedef struct { VkBuffer buf; VkDeviceMemory mem; unsigned char* p; VkDeviceSize size; } Buf;
typedef struct {
    VkImage img; VkDeviceMemory mem; VkFormat fmt; uint32_t w, h; VkImageLayout layout;
    VkImageAspectFlags aspect;   /* every aspect it has */
    VkImageView view;            /* as an attachment */
    VkImageView read;            /* as a shader reads it: the depth aspect of a depth image */
} Img;

static int has_depth(VkFormat f) { return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D32_SFLOAT; }
static int has_stencil(VkFormat f) { return f == VK_FORMAT_D32_SFLOAT_S8_UINT; }

static void verdict(int ok, const char* name, const char* fmt, ...)
{
    char what[320]; va_list ap;
    va_start(ap, fmt); vsnprintf(what, sizeof what, fmt, ap); va_end(ap);
    s_checks++; if (!ok) s_failed++;
    printf("[vkprobe] %-4s %-52s %s\n", ok ? "OK" : "FAIL", name, what);
}

static uint32_t mem_type(uint32_t bits)
{
    for (uint32_t i = 0; i < s_mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (s_mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) return i;
    return 0;
}
/* A buffer that is mapped. */
static Buf make_buf(VkDeviceSize size)
{
    Buf b; memset(&b, 0, sizeof b); b.size = size;
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = size; bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(s_dev, &bi, NULL, &b.buf) != VK_SUCCESS) return b;
    VkMemoryRequirements r; vkGetBufferMemoryRequirements(s_dev, b.buf, &r);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = r.size; ai.memoryTypeIndex = mem_type(r.memoryTypeBits);
    if (vkAllocateMemory(s_dev, &ai, NULL, &b.mem) != VK_SUCCESS) return b;
    vkBindBufferMemory(s_dev, b.buf, b.mem, 0);
    vkMapMemory(s_dev, b.mem, 0, VK_WHOLE_SIZE, 0, (void**)&b.p);
    return b;
}
static Img make_img(VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage)
{
    Img m; memset(&m, 0, sizeof m); m.fmt = fmt; m.w = w; m.h = h; m.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    m.aspect = has_depth(fmt) ? (VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0))
                              : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
    ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = usage;
    if (vkCreateImage(s_dev, &ci, NULL, &m.img) != VK_SUCCESS) { m.img = VK_NULL_HANDLE; return m; }
    VkMemoryRequirements r; vkGetImageMemoryRequirements(s_dev, m.img, &r);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = r.size; ai.memoryTypeIndex = mem_type(r.memoryTypeBits);
    if (vkAllocateMemory(s_dev, &ai, NULL, &m.mem) != VK_SUCCESS) { m.img = VK_NULL_HANDLE; return m; }
    vkBindImageMemory(s_dev, m.img, m.mem, 0);
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = m.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange.aspectMask = m.aspect; vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
    vkCreateImageView(s_dev, &vi, NULL, &m.view);
    m.read = m.view;
    if (has_depth(fmt)) { vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT; vkCreateImageView(s_dev, &vi, NULL, &m.read); }
    return m;
}

static void begin(void)
{
    vkResetCommandPool(s_dev, s_pool, 0);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s_cmd, &bi);
}
static void run(void)
{
    vkEndCommandBuffer(s_cmd);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1; si.pCommandBuffers = &s_cmd;
    vkResetFences(s_dev, 1, &s_fence);
    VkResult r = vkQueueSubmit(s_queue, 1, &si, s_fence);
    if (r == VK_SUCCESS) r = vkWaitForFences(s_dev, 1, &s_fence, VK_TRUE, 5000000000ull);
    if (r != VK_SUCCESS) printf("[vkprobe] a submit did not finish (%d)\n", (int)r);
}
static void to_layout(Img* m, VkImageLayout l)
{
    if (m->layout == l) return;
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = m->layout; b.newLayout = l;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = m->img; b.subresourceRange.aspectMask = m->aspect;
    b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(s_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    m->layout = l;
}
static void clear(Img* m, float r, float g, float b, float a)
{
    begin();
    to_layout(m, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageSubresourceRange sr = { m->aspect, 0, 1, 0, 1 };
    if (has_depth(m->fmt)) {
        const VkClearDepthStencilValue dv = { r, 0 };
        vkCmdClearDepthStencilImage(s_cmd, m->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &sr);
    } else {
        VkClearColorValue cv; cv.float32[0] = r; cv.float32[1] = g; cv.float32[2] = b; cv.float32[3] = a;
        vkCmdClearColorImage(s_cmd, m->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &sr);
    }
    run();
}
/* One aspect of an image into a buffer, as `stripes` regions side by side. */
static void download(Img* m, VkImageAspectFlags aspect, const Buf* dst, uint32_t bpp, uint32_t stripes)
{
    begin();
    to_layout(m, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c[8];
    for (uint32_t s = 0; s < stripes; s++) {
        const uint32_t x0 = m->w * s / stripes, x1 = m->w * (s + 1) / stripes;
        memset(&c[s], 0, sizeof c[s]);
        c[s].imageSubresource.aspectMask = aspect; c[s].imageSubresource.layerCount = 1;
        c[s].imageOffset.x = (int32_t)x0;
        c[s].imageExtent.width = x1 - x0; c[s].imageExtent.height = m->h; c[s].imageExtent.depth = 1;
        c[s].bufferOffset = (VkDeviceSize)x0 * bpp;
        if (stripes > 1) { c[s].bufferRowLength = m->w; c[s].bufferImageHeight = m->h; }
    }
    vkCmdCopyImageToBuffer(s_cmd, m->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->buf, stripes, c);
    run();
}

/* ---- copies --------------------------------------------------------------------- */

/* How many bytes of got are want's, and how far each row is right from its start. */
static void compare_bytes(const char* name, const unsigned char* got, const unsigned char* want, uint32_t w, uint32_t h, uint32_t bpp)
{
    const size_t row = (size_t)w * bpp;
    size_t same = 0; uint32_t lead_min = 0xffffffffu, lead_max = 0;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t lead = 0; int leading = 1;
        for (size_t i = 0; i < row; i++) {
            const int eq = got[y * row + i] == want[y * row + i];
            same += (size_t)eq;
            if (leading && eq) lead++; else leading = 0;
        }
        if (lead < lead_min) lead_min = lead;
        if (lead > lead_max) lead_max = lead;
    }
    verdict(same == row * h, name, "%zu of %zu bytes right; a row is right for its first %u..%u of %zu bytes",
            same, row * h, lead_min, lead_max, row);
}

static void test_copies(void)
{
    const uint32_t w = 1280, h = 720;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    Img m = make_img(VK_FORMAT_R8G8B8A8_UNORM, w, h, usage);
    Buf src = make_buf((VkDeviceSize)w * h * 4), dst = make_buf((VkDeviceSize)w * h * 4);
    if (!m.img || !src.p || !dst.p) { verdict(0, "copies", "the image or a buffer could not be made"); return; }

    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            for (uint32_t k = 0; k < 4; k++)
                src.p[(size_t)(y * w + x) * 4 + k] = (unsigned char)(1 + ((x * 7 + y * 13 + k * 31 + (x >> 8) * 5) % 250));
    begin();
    to_layout(&m, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy up; memset(&up, 0, sizeof up);
    up.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; up.imageSubresource.layerCount = 1;
    up.imageExtent.width = w; up.imageExtent.height = h; up.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(s_cmd, src.buf, m.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
    run();
    memset(dst.p, 0, dst.size);
    download(&m, VK_IMAGE_ASPECT_COLOR_BIT, &dst, 4, 1);
    compare_bytes("an uploaded image, read back whole", dst.p, src.p, w, h, 4);

    clear(&m, 0.2f, 0.4f, 0.6f, 1.0f);
    for (size_t i = 0; i < (size_t)w * h; i++) { src.p[i*4] = 0x33; src.p[i*4+1] = 0x66; src.p[i*4+2] = 0x99; src.p[i*4+3] = 0xff; }
    memset(dst.p, 0, dst.size);
    download(&m, VK_IMAGE_ASPECT_COLOR_BIT, &dst, 4, 1);
    compare_bytes("an image the GPU wrote, read back whole", dst.p, src.p, w, h, 4);
    memset(dst.p, 0, dst.size);
    download(&m, VK_IMAGE_ASPECT_COLOR_BIT, &dst, 4, 4);
    compare_bytes("an image the GPU wrote, read back as 4 stripes", dst.p, src.p, w, h, 4);
}

/* ---- shader reads ------------------------------------------------------------------ */

#define RW 256u
#define RH 128u

static const char kVS[] =          /* the engine's helper triangle */
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut main(uint vid : SV_VertexID) {\n"
    "    float2 p = float2((vid << 1) & 2, vid & 2);\n"
    "    VSOut o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;\n"
    "}\n";
static const char kFillVS[] =      /* the same at depth 0.625 */
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut main(uint vid : SV_VertexID) {\n"
    "    float2 p = float2((vid << 1) & 2, vid & 2);\n"
    "    VSOut o; o.pos = float4(p * 2.0 - 1.0, 0.625, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;\n"
    "}\n";
static const char kNullPS[] =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "void main(VSOut i) { }\n";
static const char kCoordPS[] =     /* no texture: the pixel's own coordinate, as a fetch would index with it */
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut i) : SV_Target { int3 c = int3(i.pos.xy, 0); return float4(float(c.x), float(c.y), 0.375, 1.0); }\n";
static const char kFetchPS[] =
    "Texture2D<float4> src : register(t0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut i) : SV_Target { return src.Load(int3(i.pos.xy, 0)); }\n";
static const char kSamplePS[] =
    "Texture2D<float4> src : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut i) : SV_Target { return src.SampleLevel(smp, float2(0.5, 0.5), 0.0); }\n";
static const char kPackPS[] =      /* kHelperPackPS of rsx_vulkan_encode.inc */
    "Texture2D<float> dsrc : register(t0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut i) : SV_Target {\n"
    "    uint v = uint(saturate(dsrc.Load(int3(i.pos.xy, 0))) * 16777215.0 + 0.5);\n"
    "    return float4(float((v >> 8) & 255u), float(v & 255u), 0.0, float((v >> 16) & 255u)) / 255.0;\n"
    "}\n";
static const char kPackSampledPS[] =   /* the same packing of a depth that came through a sampler */
    "Texture2D<float> dsrc : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut i) : SV_Target {\n"
    "    uint v = uint(saturate(dsrc.SampleLevel(smp, float2(0.5, 0.5), 0.0)) * 16777215.0 + 0.5);\n"
    "    return float4(float((v >> 8) & 255u), float(v & 255u), 0.0, float((v >> 16) & 255u)) / 255.0;\n"
    "}\n";

static VkShaderModule module(const char* hlsl, int stage, const char* what)
{
    uint32_t* words = NULL; char log[1024]; log[0] = 0;
    const uint32_t n = rsx_hlsl_to_spirv(hlsl, stage, &words, log, sizeof log);
    if (!n) { printf("[vkprobe] %s: no SPIR-V: %.300s\n", what, log); return VK_NULL_HANDLE; }
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mi.codeSize = (size_t)n * 4u; mi.pCode = words;
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(s_dev, &mi, NULL, &m);
    free(words);
    return m;
}
/* color: the one colour attachment's format, or UNDEFINED for a pipeline that only writes depth of format zfmt. */
static VkPipeline pipeline(VkShaderModule vs, VkShaderModule fs, VkFormat color, VkFormat zfmt)
{
    if (!vs || !fs) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo st[2]; memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba; memset(&ba, 0, sizeof ba); ba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    if (color == VK_FORMAT_UNDEFINED) {
        ds.depthTestEnable = VK_TRUE; ds.depthWriteEnable = VK_TRUE; ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        ri.depthAttachmentFormat = zfmt; ri.stencilAttachmentFormat = has_stencil(zfmt) ? zfmt : VK_FORMAT_UNDEFINED;
    } else {
        cb.attachmentCount = 1; cb.pAttachments = &ba;
        ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &color;
    }
    const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo pi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    pi.pNext = &ri; pi.stageCount = 2; pi.pStages = st; pi.pVertexInputState = &vi; pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp; pi.pRasterizationState = &rs; pi.pMultisampleState = &ms; pi.pDepthStencilState = &ds;
    pi.pColorBlendState = &cb; pi.pDynamicState = &dy; pi.layout = s_pl;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(s_dev, VK_NULL_HANDLE, 1, &pi, NULL, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    return p;
}
/* One triangle over the whole target with pso: into color (src bound for the shader), or into depth. */
static void pass(VkPipeline pso, Img* color, Img* depth, Img* src)
{
    if (!pso) return;
    begin();
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (src) {
        to_layout(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        ai.descriptorPool = s_dpool; ai.descriptorSetCount = 1; ai.pSetLayouts = &s_dsl;
        if (vkAllocateDescriptorSets(s_dev, &ai, &set) != VK_SUCCESS) { printf("[vkprobe] no descriptor set\n"); return; }
        VkDescriptorImageInfo ii[2]; memset(ii, 0, sizeof ii);
        ii[0].imageView = src->read; ii[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ii[1].sampler = s_sampler;
        VkWriteDescriptorSet wr[2]; memset(wr, 0, sizeof wr);
        wr[0].sType = wr[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[0].dstSet = wr[1].dstSet = set; wr[0].descriptorCount = wr[1].descriptorCount = 1;
        wr[0].dstBinding = RSX_SPV_BIND_FS_TEX; wr[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; wr[0].pImageInfo = &ii[0];
        wr[1].dstBinding = RSX_SPV_BIND_FS_SAMP; wr[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; wr[1].pImageInfo = &ii[1];
        vkUpdateDescriptorSets(s_dev, 2, wr, 0, NULL);
    }
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo za = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    ri.renderArea.extent.width = RW; ri.renderArea.extent.height = RH; ri.layerCount = 1;
    if (color) {
        to_layout(color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        ca.imageView = color->view; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        for (int k = 0; k < 4; k++) ca.clearValue.color.float32[k] = -1.0f;
        ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    }
    if (depth) {
        to_layout(depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        za.imageView = depth->view; za.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        za.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        za.clearValue.depthStencil.depth = 1.0f;
        ri.pDepthAttachment = &za; ri.pStencilAttachment = has_stencil(depth->fmt) ? &za : NULL;
    }
    vkCmdBeginRendering(s_cmd, &ri);
    vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso);
    const VkViewport v = { 0.0f, (float)RH, (float)RW, -(float)RH, 0.0f, 1.0f };   /* as the engine's helpers */
    const VkRect2D sc = { { 0, 0 }, { RW, RH } };
    vkCmdSetViewport(s_cmd, 0, 1, &v);
    vkCmdSetScissor(s_cmd, 0, 1, &sc);
    if (set) vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pl, 0, 1, &set, 0, NULL);
    vkCmdDraw(s_cmd, 3, 1, 0, 0);
    vkCmdEndRendering(s_cmd);
    run();
}

/* Runs pso over f4 (RGBA32F) reading src, and says whether every texel is want (n channels of it). */
static void expect4(const char* name, VkPipeline pso, Img* f4, Img* src, const Buf* out, const float want[4], int n)
{
    if (!pso) { verdict(0, name, "its pipeline could not be made"); return; }
    memset(out->p, 0, out->size);
    pass(pso, f4, NULL, src);
    download(f4, VK_IMAGE_ASPECT_COLOR_BIT, out, 16, 4);
    const float* f = (const float*)out->p; size_t ok = 0;
    for (size_t i = 0; i < (size_t)RW * RH; i++) {
        int same = 1;
        for (int k = 0; k < n; k++) { const float d = f[i * 4 + k] - want[k]; if (!(d > -2e-3f && d < 2e-3f)) same = 0; }
        ok += (size_t)same;
    }
    const float* m = f + ((size_t)(RH / 2) * RW + RW / 2) * 4;
    verdict(ok == (size_t)RW * RH, name, "%zu of %u texels right; the middle one reads %g %g %g %g", ok, RW * RH, m[0], m[1], m[2], m[3]);
}

static void test_reads(void)
{
    const VkShaderModule vs = module(kVS, RSX_SPV_STAGE_VERTEX, "the triangle");
    const VkFormat f4fmt = VK_FORMAT_R32G32B32A32_SFLOAT;
    const VkPipeline p_coord = pipeline(vs, module(kCoordPS, RSX_SPV_STAGE_FRAGMENT, "coordinates"), f4fmt, VK_FORMAT_UNDEFINED);
    const VkPipeline p_fetch = pipeline(vs, module(kFetchPS, RSX_SPV_STAGE_FRAGMENT, "fetch"), f4fmt, VK_FORMAT_UNDEFINED);
    const VkPipeline p_sample = pipeline(vs, module(kSamplePS, RSX_SPV_STAGE_FRAGMENT, "sample"), f4fmt, VK_FORMAT_UNDEFINED);
    const VkPipeline p_pack = pipeline(vs, module(kPackPS, RSX_SPV_STAGE_FRAGMENT, "pack"), f4fmt, VK_FORMAT_UNDEFINED);
    const VkPipeline p_pack_s = pipeline(vs, module(kPackSampledPS, RSX_SPV_STAGE_FRAGMENT, "pack sampled"), f4fmt, VK_FORMAT_UNDEFINED);
    Img f4 = make_img(f4fmt, RW, RH, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    Buf out = make_buf((VkDeviceSize)RW * RH * 16);
    if (!f4.img || !out.p) { verdict(0, "shader reads", "the target could not be made"); return; }

    {   /* the pass itself */
        memset(out.p, 0, out.size);
        pass(p_coord, &f4, NULL, NULL);
        download(&f4, VK_IMAGE_ASPECT_COLOR_BIT, &out, 16, 4);
        const float* f = (const float*)out.p; size_t ok = 0;
        for (uint32_t y = 0; y < RH; y++)
            for (uint32_t x = 0; x < RW; x++) {
                const float* t = f + ((size_t)y * RW + x) * 4;
                if (t[0] == (float)x && t[1] == (float)y && t[2] == 0.375f) ok++;
            }
        const float* l = f + ((size_t)RW * RH - 1) * 4;
        verdict(ok == (size_t)RW * RH, "a pass that writes each pixel's coordinate", "%zu of %u texels right; the last reads %g %g %g",
                ok, RW * RH, l[0], l[1], l[2]);
    }

    Img c = make_img(VK_FORMAT_R8G8B8A8_UNORM, RW, RH, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (c.img) {
        clear(&c, 0.2f, 0.4f, 0.6f, 1.0f);
        const float want[4] = { 0.2f, 0.4f, 0.6f, 1.0f };
        expect4("a colour image, fetched (Load)", p_fetch, &f4, &c, &out, want, 4);
        expect4("a colour image, through a sampler", p_sample, &f4, &c, &out, want, 4);
    }

    static const struct { VkFormat f; const char* name; } zf[2] = {
        { VK_FORMAT_D32_SFLOAT_S8_UINT, "D32F_S8 (the engine's)" }, { VK_FORMAT_D32_SFLOAT, "D32F" } };
    for (int fi = 0; fi < 2; fi++) {
        VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(s_phys, zf[fi].f, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        char name[128];
        if ((fp.optimalTilingFeatures & need) != need) {
            snprintf(name, sizeof name, "%s", zf[fi].name);
            verdict(fi != 0, name, "not an attachment a shader can read (features 0x%x)", (unsigned)fp.optimalTilingFeatures);
            continue;
        }
        Img z = make_img(zf[fi].f, RW, RH, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        const VkPipeline p_fill = pipeline(module(kFillVS, RSX_SPV_STAGE_VERTEX, "fill"),
                                           module(kNullPS, RSX_SPV_STAGE_FRAGMENT, "null"), VK_FORMAT_UNDEFINED, zf[fi].f);
        if (!z.img || !p_fill) { verdict(0, zf[fi].name, "the image or its pipeline could not be made"); continue; }
        for (int drawn = 0; drawn < 2; drawn++) {
            const float depth = drawn ? 0.625f : 0.3f;
            if (drawn) pass(p_fill, NULL, &z, NULL); else clear(&z, depth, 0, 0, 0);
            const char* how = drawn ? "drawn" : "cleared";

            memset(out.p, 0, out.size);
            download(&z, VK_IMAGE_ASPECT_DEPTH_BIT, &out, 4, 4);
            { const float* f = (const float*)out.p; size_t ok = 0;
              for (size_t i = 0; i < (size_t)RW * RH; i++) { const float d = f[i] - depth; if (d > -1e-4f && d < 1e-4f) ok++; }
              snprintf(name, sizeof name, "%s %s, copied to a buffer", zf[fi].name, how);
              verdict(ok == (size_t)RW * RH, name, "%zu of %u texels are %g; the middle one reads %g", ok, RW * RH, depth,
                      f[(RH / 2) * RW + RW / 2]); }

            const float want[4] = { depth, 0, 0, 0 };
            snprintf(name, sizeof name, "%s %s, fetched (Load)", zf[fi].name, how);
            expect4(name, p_fetch, &f4, &z, &out, want, 1);
            snprintf(name, sizeof name, "%s %s, through a sampler", zf[fi].name, how);
            expect4(name, p_sample, &f4, &z, &out, want, 1);

            /* what the pack helper should write, as it computes it */
            const uint32_t v = (uint32_t)(depth * 16777215.0f + 0.5f);
            const float packed[4] = { (float)((v >> 8) & 255u) / 255.0f, (float)(v & 255u) / 255.0f, 0.0f, (float)((v >> 16) & 255u) / 255.0f };
            snprintf(name, sizeof name, "%s %s, packed (fetched)", zf[fi].name, how);
            expect4(name, p_pack, &f4, &z, &out, packed, 4);
            snprintf(name, sizeof name, "%s %s, packed (through a sampler)", zf[fi].name, how);
            expect4(name, p_pack_s, &f4, &z, &out, packed, 4);
        }
    }
}

int main(int argc, char** argv)
{
    (void)argc; (void)argv;
    const PFN_vkGetInstanceProcAddr loader = (PFN_vkGetInstanceProcAddr)ps3_console_vk_loader();
    if (!loader) { printf("[vkprobe] no Vulkan driver in this build\n"); return 1; }
    vkCreateInstance = (PFN_vkCreateInstance)loader(NULL, "vkCreateInstance");
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO }; app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO }; ici.pApplicationInfo = &app;
    if (!vkCreateInstance || vkCreateInstance(&ici, NULL, &s_inst) != VK_SUCCESS) { printf("[vkprobe] no instance\n"); return 1; }
#define X(n) n = (PFN_##n)loader(s_inst, #n); if (!n) { printf("[vkprobe] the driver has no %s\n", #n); return 1; }
    FNS(X)
#undef X
    uint32_t nd = 1;
    vkEnumeratePhysicalDevices(s_inst, &nd, &s_phys);
    if (!nd) { printf("[vkprobe] no device\n"); return 1; }
    VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(s_phys, &pr);
    printf("[vkprobe] %s, Vulkan %u.%u.%u\n", pr.deviceName, VK_API_VERSION_MAJOR(pr.apiVersion),
           VK_API_VERSION_MINOR(pr.apiVersion), VK_API_VERSION_PATCH(pr.apiVersion));
    vkGetPhysicalDeviceMemoryProperties(s_phys, &s_mp);
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qi.queueCount = 1; qi.pQueuePriorities = &prio;
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    f13.dynamicRendering = VK_TRUE;
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.pNext = &f13; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qi;
    if (vkCreateDevice(s_phys, &dci, NULL, &s_dev) != VK_SUCCESS) { printf("[vkprobe] no logical device\n"); return 1; }
    vkGetDeviceQueue(s_dev, 0, 0, &s_queue);
    VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    vkCreateCommandPool(s_dev, &cpi, NULL, &s_pool);
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cai.commandPool = s_pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
    vkAllocateCommandBuffers(s_dev, &cai, &s_cmd);
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    vkCreateFence(s_dev, &fci, NULL, &s_fence);

    /* the binding plan of rsx_shader_spirv.h: t0 and s0 of the fragment stage */
    VkDescriptorSetLayoutBinding lb[2]; memset(lb, 0, sizeof lb);
    lb[0].binding = RSX_SPV_BIND_FS_TEX; lb[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    lb[1].binding = RSX_SPV_BIND_FS_SAMP; lb[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    lb[0].descriptorCount = lb[1].descriptorCount = 1;
    lb[0].stageFlags = lb[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dli.bindingCount = 2; dli.pBindings = lb;
    vkCreateDescriptorSetLayout(s_dev, &dli, NULL, &s_dsl);
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.setLayoutCount = 1; pli.pSetLayouts = &s_dsl;
    vkCreatePipelineLayout(s_dev, &pli, NULL, &s_pl);
    const VkDescriptorPoolSize dps[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64 }, { VK_DESCRIPTOR_TYPE_SAMPLER, 64 } };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpi.maxSets = 64; dpi.poolSizeCount = 2; dpi.pPoolSizes = dps;
    vkCreateDescriptorPool(s_dev, &dpi, NULL, &s_dpool);
    VkSamplerCreateInfo smi = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    smi.addressModeU = smi.addressModeV = smi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; smi.maxAnisotropy = 1.0f;
    vkCreateSampler(s_dev, &smi, NULL, &s_sampler);

    test_copies();
    test_reads();
    vkDeviceWaitIdle(s_dev);
    printf("[vkprobe] %d of %d checks failed\n", s_failed, s_checks);
    return s_failed;
}
