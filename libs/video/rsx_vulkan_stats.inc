/* ps3recomp - Vulkan backend: what it asks of the driver, counted and timed.
 * Included by rsx_vulkan_engine.c (one translation unit).
 *
 * RSX_VK_STATS=<n> (1: every 60): every n presents, a line of what a frame
 * came to -- draws, submits, the calls by name -- and the milliseconds spent
 * encoding, submitting and waiting. The counting sits in front of the
 * driver's entry points only while it is asked for; otherwise the engine
 * calls the driver directly and nothing here runs but a few additions a
 * submit. */

#define VK_COUNTED(X) \
    X(vkCmdBeginRendering,         (VkCommandBuffer a, const VkRenderingInfo* b), (a, b)) \
    X(vkCmdEndRendering,           (VkCommandBuffer a), (a)) \
    X(vkCmdBeginRenderPass,        (VkCommandBuffer a, const VkRenderPassBeginInfo* b, VkSubpassContents c), (a, b, c)) \
    X(vkCmdEndRenderPass,          (VkCommandBuffer a), (a)) \
    X(vkCmdPipelineBarrier,        (VkCommandBuffer a, VkPipelineStageFlags b, VkPipelineStageFlags c, VkDependencyFlags d, uint32_t e, const VkMemoryBarrier* f, uint32_t g, const VkBufferMemoryBarrier* h, uint32_t i, const VkImageMemoryBarrier* j), (a, b, c, d, e, f, g, h, i, j)) \
    X(vkCmdBindPipeline,           (VkCommandBuffer a, VkPipelineBindPoint b, VkPipeline c), (a, b, c)) \
    X(vkCmdBindDescriptorSets,     (VkCommandBuffer a, VkPipelineBindPoint b, VkPipelineLayout c, uint32_t d, uint32_t e, const VkDescriptorSet* f, uint32_t g, const uint32_t* h), (a, b, c, d, e, f, g, h)) \
    X(vkCmdBindVertexBuffers,      (VkCommandBuffer a, uint32_t b, uint32_t c, const VkBuffer* d, const VkDeviceSize* e), (a, b, c, d, e)) \
    X(vkCmdBindIndexBuffer,        (VkCommandBuffer a, VkBuffer b, VkDeviceSize c, VkIndexType d), (a, b, c, d)) \
    X(vkCmdSetViewport,            (VkCommandBuffer a, uint32_t b, uint32_t c, const VkViewport* d), (a, b, c, d)) \
    X(vkCmdSetScissor,             (VkCommandBuffer a, uint32_t b, uint32_t c, const VkRect2D* d), (a, b, c, d)) \
    X(vkCmdSetStencilReference,    (VkCommandBuffer a, VkStencilFaceFlags b, uint32_t c), (a, b, c)) \
    X(vkCmdSetPrimitiveTopology,   (VkCommandBuffer a, VkPrimitiveTopology b), (a, b)) \
    X(vkCmdBeginQuery,             (VkCommandBuffer a, VkQueryPool b, uint32_t c, VkQueryControlFlags d), (a, b, c, d)) \
    X(vkCmdEndQuery,               (VkCommandBuffer a, VkQueryPool b, uint32_t c), (a, b, c)) \
    X(vkCmdResetQueryPool,         (VkCommandBuffer a, VkQueryPool b, uint32_t c, uint32_t d), (a, b, c, d)) \
    X(vkCmdCopyQueryPoolResults,   (VkCommandBuffer a, VkQueryPool b, uint32_t c, uint32_t d, VkBuffer e, VkDeviceSize f, VkDeviceSize g, VkQueryResultFlags h), (a, b, c, d, e, f, g, h)) \
    X(vkCmdDraw,                   (VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d, uint32_t e), (a, b, c, d, e)) \
    X(vkCmdDrawIndexed,            (VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d, int32_t e, uint32_t f), (a, b, c, d, e, f)) \
    X(vkCmdCopyImage,              (VkCommandBuffer a, VkImage b, VkImageLayout c, VkImage d, VkImageLayout e, uint32_t f, const VkImageCopy* g), (a, b, c, d, e, f, g)) \
    X(vkCmdCopyBufferToImage,      (VkCommandBuffer a, VkBuffer b, VkImage c, VkImageLayout d, uint32_t e, const VkBufferImageCopy* f), (a, b, c, d, e, f)) \
    X(vkCmdClearAttachments,       (VkCommandBuffer a, uint32_t b, const VkClearAttachment* c, uint32_t d, const VkClearRect* e), (a, b, c, d, e)) \
    X(vkCmdClearColorImage,        (VkCommandBuffer a, VkImage b, VkImageLayout c, const VkClearColorValue* d, uint32_t e, const VkImageSubresourceRange* f), (a, b, c, d, e, f)) \
    X(vkCmdClearDepthStencilImage, (VkCommandBuffer a, VkImage b, VkImageLayout c, const VkClearDepthStencilValue* d, uint32_t e, const VkImageSubresourceRange* f), (a, b, c, d, e, f)) \
    X(vkUpdateDescriptorSets,      (VkDevice a, uint32_t b, const VkWriteDescriptorSet* c, uint32_t d, const VkCopyDescriptorSet* e), (a, b, c, d, e))

/* The calls that give a result back. */
#define VK_COUNTED_R(X) \
    X(vkAllocateDescriptorSets,    (VkDevice a, const VkDescriptorSetAllocateInfo* b, VkDescriptorSet* c), (a, b, c)) \
    X(vkResetDescriptorPool,       (VkDevice a, VkDescriptorPool b, VkDescriptorPoolResetFlags c), (a, b, c)) \
    X(vkCreateBuffer,              (VkDevice a, const VkBufferCreateInfo* b, const VkAllocationCallbacks* c, VkBuffer* d), (a, b, c, d)) \
    X(vkCreateImage,               (VkDevice a, const VkImageCreateInfo* b, const VkAllocationCallbacks* c, VkImage* d), (a, b, c, d)) \
    X(vkCreateImageView,           (VkDevice a, const VkImageViewCreateInfo* b, const VkAllocationCallbacks* c, VkImageView* d), (a, b, c, d)) \
    X(vkGetSemaphoreCounterValue,  (VkDevice a, VkSemaphore b, uint64_t* c), (a, b, c)) \
    X(vkWaitSemaphores,            (VkDevice a, const VkSemaphoreWaitInfo* b, uint64_t c), (a, b, c)) \
    X(vkQueueSubmit,               (VkQueue a, uint32_t b, const VkSubmitInfo* c, VkFence d), (a, b, c, d))

enum {
#define X(n, p, a) CNT_##n,
    VK_COUNTED(X) VK_COUNTED_R(X)
#undef X
    CNT_COUNT
};
static const char* const k_cnt_name[CNT_COUNT] = {
#define X(n, p, a) #n,
    VK_COUNTED(X) VK_COUNTED_R(X)
#undef X
};
static volatile LONG s_cnt[CNT_COUNT];
#define X(n, p, a) static PFN_##n real_##n; static VKAPI_ATTR void VKAPI_CALL count_##n p { InterlockedIncrement(&s_cnt[CNT_##n]); real_##n a; }
VK_COUNTED(X)
#undef X
#define X(n, p, a) static PFN_##n real_##n; static VKAPI_ATTR VkResult VKAPI_CALL count_##n p { InterlockedIncrement(&s_cnt[CNT_##n]); return real_##n a; }
VK_COUNTED_R(X)
#undef X

static u32 s_stats_every;                 /* 0: off */
static u64 s_stats_vs, s_stats_fs, s_stats_vtx; static u32 s_stats_vs_n;   /* bytes staged, vertex constant blocks */
static u32 s_stats_frames, s_stats_submits, s_stats_draws, s_stats_records, s_stats_sets, s_stats_queries;
static double s_stats_encode, s_stats_submit, s_stats_wait, s_stats_join;   /* ms, the walker's */
static double s_stats_gpu, s_stats_gpu_fence;                                /* ms, the GPU's: submits, those waited for */
static u64 s_stats_kept; static u32 s_stats_kept_n;                          /* vertex buffers kept across frames, made */
static double s_stats_thread;                                               /* ms, the encoder's */

static double eng_now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* After the device's entry points are loaded. */
static void eng_stats_install(void)
{
    const char* e = getenv("RSX_VK_STATS");
    const int n = e ? atoi(e) : 0;
    if (n <= 0) return;
    s_stats_every = n == 1 ? 60u : (u32)n;
#define X(n, p, a) real_##n = n; n = count_##n;
    VK_COUNTED(X) VK_COUNTED_R(X)
#undef X
}

/* At a present. */
static void eng_stats_present(void)
{
    if (!s_stats_every || ++s_stats_frames < s_stats_every) return;
    const double f = (double)s_stats_frames;
    char line[2048];
    int len = 0;
    u64 calls = 0;
    for (int i = 0; i < CNT_COUNT; i++) {
        const LONG n = InterlockedExchange(&s_cnt[i], 0);
        calls += (u64)n;
        if (n && len < (int)sizeof line - 64) len += snprintf(line + len, sizeof line - (size_t)len, " %s %.1f", k_cnt_name[i] + 2, (double)n / f);
    }
    line[len] = 0;
    fprintf(stderr, "[vk-stats] a frame: %.1f draws, %.1f records, %.1f submits, %.1f sets written, %.1f queries, %.1f calls; "
                    "encode %.3f ms, submit %.3f ms, GPU wait %.3f ms, encoder wait %.3f ms, encoder busy %.3f ms, GPU %.3f ms (%.3f waited for at fences); kept buffers %.1f, %.0f KB; staged %.1f vertex constant blocks, %.0f KB, fragment constants %.0f KB, vertices %.0f KB;%s\n",
            s_stats_draws / f, s_stats_records / f, s_stats_submits / f, s_stats_sets / f, s_stats_queries / f, (double)calls / f,
            s_stats_encode / f, s_stats_submit / f, s_stats_wait / f, s_stats_join / f, s_stats_thread / f, s_stats_gpu / f, s_stats_gpu_fence / f,
            s_stats_kept_n / f, s_stats_kept / f / 1024.0,
            s_stats_vs_n / f, s_stats_vs / f / 1024.0, s_stats_fs / f / 1024.0, s_stats_vtx / f / 1024.0, line);
    s_stats_gpu = s_stats_gpu_fence = 0.0; s_stats_kept = 0; s_stats_kept_n = 0;
    s_stats_vs = s_stats_fs = s_stats_vtx = 0; s_stats_vs_n = 0;
    s_stats_frames = s_stats_submits = s_stats_draws = s_stats_records = s_stats_sets = s_stats_queries = 0;
    s_stats_encode = s_stats_submit = s_stats_wait = s_stats_join = s_stats_thread = 0.0;
}
