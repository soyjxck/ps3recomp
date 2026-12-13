/* ps3recomp - HLSL -> SPIR-V with the Vulkan backend's binding plan: see
 * rsx_shader_spirv.h.
 *
 * Translations are cached. glslang takes 20-150 ms per shader, on the thread
 * that asks for it (Twisted Metal: 236 translations in its first minute, 74
 * distinct). The cache key is the stage plus the whole HLSL text, so a hit
 * returns exactly the words that text translated to. With
 * PS3RECOMP_SPIRV_CACHE=<existing directory> the cache is also kept on disk,
 * one file per shader, and the next run starts warm. A file whose key,
 * glslang version or translator build differs from the request is a miss,
 * and is rewritten. Failed translations are not cached. */
#include "rsx_shader_spirv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef PS3RECOMP_HAVE_GLSLANG_SPIRV
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#if defined(__ANDROID__)
#include <spirv-tools/optimizer.hpp>
#endif

namespace {

void put_log(char* log, u32 log_size, const char* what, const char* detail)
{
    if (!log || !log_size) return;
    snprintf(log, log_size, "%s%s%s", what ? what : "", (what && detail && *detail) ? ": " : "", detail ? detail : "");
}

std::once_flag s_init_once;
bool s_init_ok;

#if defined(__ANDROID__)
/* SPIR-V optimization after glslang, for the phones: on Adreno the HLSL
 * legalization passes leave spills and long live ranges that cost registers
 * in a fragment shader's hot loop, so the Android build runs SPIRV-Tools'
 * performance passes over every module (PDG3Android v0.7.0's r58 does the
 * same). RSX_SPV_OPT picks them: unset or 1 the full set, 2 a cheap subset,
 * 0 off. The mode is read once, thread-safely. */
static int spv_opt_mode()
{
    static const int mode = []() {
        const char* e = getenv("RSX_SPV_OPT");
        if (e && e[0] == '0') return 0;          /* off */
        if (e && e[0] == '2') return 2;          /* fast subset */
        return 1;                                /* full performance passes */
    }();
    return mode;
}

void log_opt_mode_once()
{
    static std::once_flag once;
    std::call_once(once, [] {
        const int mode = spv_opt_mode();
        fprintf(stderr, "[rsx spirv] Android: SPIR-V performance passes %s\n",
                mode == 0 ? "off" : (mode == 2 ? "subset (RSX_SPV_OPT=2)" : "on"));
    });
}
#endif

/* One translation through glslang. False with the reason in `log`. */
bool translate(const char* hlsl, int stage, std::vector<unsigned int>& spirv, char* log, u32 log_size)
{
    std::call_once(s_init_once, [] { s_init_ok = glslang::InitializeProcess(); });
    if (!s_init_ok) { put_log(log, log_size, "glslang", "InitializeProcess failed"); return false; }

    const EShLanguage lang = stage == RSX_SPV_STAGE_VERTEX ? EShLangVertex : EShLangFragment;
    const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl);
    glslang::TShader shader(lang);
    const char* strings[1] = { hlsl };
    shader.setStrings(strings, 1);
    shader.setEnvInput(glslang::EShSourceHlsl, lang, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    /* SPIR-V FragCoord.w is 1/w (FXC's SV_POSITION.w is w): tells the FP
     * decompiler's _rsx_inv_w helper which one it gets. */
    shader.setPreamble("#define RSX_FRAGCOORD_W_IS_RCP 1\n");
    shader.setEntryPoint("main");
    /* Explicit registers -> binding = register + the stage's shift, set 0. */
    shader.setAutoMapBindings(false);
    shader.setAutoMapLocations(true);
    shader.setShiftBinding(glslang::EResUbo, 0);
    shader.setShiftBinding(glslang::EResTexture, RSX_SPV_BIND_FS_TEX);   /* t0 -> 2, t16 -> 18 */
    shader.setShiftBinding(glslang::EResSampler,
                           stage == RSX_SPV_STAGE_VERTEX ? RSX_SPV_BIND_VS_SAMP : RSX_SPV_BIND_FS_SAMP);
    if (!shader.parse(GetDefaultResources(), 100, false, msgs)) {
        put_log(log, log_size, "HLSL parse", shader.getInfoLog());
        return false;
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(msgs)) { put_log(log, log_size, "HLSL link", program.getInfoLog()); return false; }
    if (!program.mapIO()) { put_log(log, log_size, "HLSL io map", program.getInfoLog()); return false; }

    spv::SpvBuildLogger logger;
    glslang::SpvOptions opts;
    opts.disableOptimizer = false;      /* the HLSL legalization passes */
    glslang::GlslangToSpv(*program.getIntermediate(lang), spirv, &logger, &opts);
    if (spirv.empty()) { put_log(log, log_size, "SPIR-V generation", logger.getAllMessages().c_str()); return false; }
#ifdef __ANDROID__
    /* Adreno: the legalization passes alone leave register pressure high.
     * A fresh Optimizer per call, so build threads do not share state. */
    const int opt_mode = spv_opt_mode();
    log_opt_mode_once();
    if (opt_mode > 0) {
        spvtools::Optimizer spv_opt(SPV_ENV_VULKAN_1_1);
        if (opt_mode == 1) {
            spv_opt.RegisterPerformancePasses();
        } else {
            spv_opt.RegisterPass(spvtools::CreateInlineExhaustivePass())
                   .RegisterPass(spvtools::CreateMergeReturnPass())
                   .RegisterPass(spvtools::CreateLocalAccessChainConvertPass())
                   .RegisterPass(spvtools::CreateScalarReplacementPass(100))
                   .RegisterPass(spvtools::CreateLocalSingleBlockLoadStoreElimPass())
                   .RegisterPass(spvtools::CreateLocalSingleStoreElimPass())
                   .RegisterPass(spvtools::CreateLocalMultiStoreElimPass())
                   .RegisterPass(spvtools::CreateSSARewritePass())
                   .RegisterPass(spvtools::CreateDeadBranchElimPass())
                   .RegisterPass(spvtools::CreateAggressiveDCEPass())
                   .RegisterPass(spvtools::CreateCFGCleanupPass());
        }
        std::vector<unsigned int> opt_spirv;
        if (spv_opt.Run(spirv.data(), spirv.size(), &opt_spirv) && !opt_spirv.empty())
            spirv.swap(opt_spirv);
    }
#endif
    return true;
}

/* ---- translation cache ------------------------------------------------- */

const u32 kCacheFormat = 1;
const u32 kCacheMagic = 0x56505352u;   /* "RSPV" */
/* What stands for translate()'s options and the binding plan in
 * rsx_shader_spirv.h: a hash of this file and that one (CMakeLists.txt,
 * RSX_SPIRV_TRANSLATOR_ID), so when either changes the files an older build
 * wrote become misses, and a build that changed neither keeps them -- a
 * player's cache outlives an update, and a release can ship one. Without the
 * hash (another build system), this file's compile time, as before: every
 * rebuild starts cold. */
#ifdef RSX_SPIRV_TRANSLATOR_ID
static_assert(sizeof(RSX_SPIRV_TRANSLATOR_ID) <= 24, "the header has six words for it");
const char kTranslatorBuild[24] = RSX_SPIRV_TRANSLATOR_ID;
#else
const char kTranslatorBuild[24] = __DATE__ " " __TIME__;
#endif

struct Cache {
    std::mutex lock;
    std::unordered_map<std::string, std::vector<unsigned int>> map;
    std::string dir;
    bool dir_read = false;
    RsxSpirvCacheStats stats = {};
};

Cache& cache()
{
    static Cache c;
    return c;
}

const std::string& cache_dir(Cache& c)
{
    if (!c.dir_read) {
        const char* e = getenv("PS3RECOMP_SPIRV_CACHE");
        c.dir = (e && *e) ? e : "";
        c.dir_read = true;
    }
    return c.dir;
}

/* The key is the stage, then the HLSL text. */
std::string cache_key(const char* hlsl, int stage)
{
    std::string key(1, (char)('0' + stage));
    key += hlsl;
    return key;
}

std::string cache_path(const std::string& dir, const std::string& key)
{
    unsigned long long h = 0xcbf29ce484222325ull;       /* FNV-1a 64 */
    for (unsigned char ch : key) { h ^= ch; h *= 0x100000001b3ull; }
    char name[40];
    snprintf(name, sizeof name, "/%016llx.spv", h);
    return dir + name;
}

/* Header: magic, format, glslang major/minor/patch, translator build (six
 * words), key bytes, word count; then the key and the words. */
const int kHeaderWords = 13;

void cache_header(u32 hdr[kHeaderWords], const std::string& key, size_t nwords)
{
    const glslang::Version v = glslang::GetVersion();
    hdr[0] = kCacheMagic; hdr[1] = kCacheFormat;
    hdr[2] = (u32)v.major; hdr[3] = (u32)v.minor; hdr[4] = (u32)v.patch;
    memcpy(&hdr[5], kTranslatorBuild, sizeof kTranslatorBuild);
    hdr[11] = (u32)key.size(); hdr[12] = (u32)nwords;
}

bool cache_load(const std::string& path, const std::string& key,
                std::vector<unsigned int>& spirv)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    u32 want[kHeaderWords], hdr[kHeaderWords];
    cache_header(want, key, 0);
    bool ok = fread(hdr, sizeof hdr, 1, f) == 1 &&
              memcmp(hdr, want, (kHeaderWords - 1) * sizeof(u32)) == 0 &&
              hdr[kHeaderWords - 1] != 0 && hdr[kHeaderWords - 1] <= (1u << 24);
    if (ok) {
        std::string stored(key.size(), '\0');
        ok = fread(&stored[0], 1, stored.size(), f) == stored.size() && stored == key;
    }
    if (ok) {
        spirv.resize(hdr[kHeaderWords - 1]);
        ok = fread(spirv.data(), sizeof(u32), spirv.size(), f) == spirv.size();
    }
    fclose(f);
    if (!ok) spirv.clear();
    return ok;
}

/* Written under a temporary name and renamed, so a reader never sees half a file. */
void cache_store(const std::string& path, const std::string& key,
                 const std::vector<unsigned int>& spirv)
{
    char suffix[48];
    snprintf(suffix, sizeof suffix, ".%zx.tmp", std::hash<std::thread::id>{}(std::this_thread::get_id()));
    const std::string tmp = path + suffix;
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    u32 hdr[kHeaderWords];
    cache_header(hdr, key, spirv.size());
    bool ok = fwrite(hdr, sizeof hdr, 1, f) == 1 &&
              fwrite(key.data(), 1, key.size(), f) == key.size() &&
              fwrite(spirv.data(), sizeof(u32), spirv.size(), f) == spirv.size();
    ok = (fclose(f) == 0) && ok;
#ifdef _WIN32
    if (ok) remove(path.c_str());      /* rename does not replace on Windows */
#endif
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) remove(tmp.c_str());
}

/* The caller's copy: a malloc'd array it frees. */
u32 copy_out(const std::vector<unsigned int>& spirv, u32** words)
{
    u32* out = (u32*)malloc(spirv.size() * sizeof(u32));
    if (!out) return 0;
    memcpy(out, spirv.data(), spirv.size() * sizeof(u32));
    *words = out;
    return (u32)spirv.size();
}

}  // namespace

extern "C" int rsx_hlsl_to_spirv_available(void) { return 1; }

extern "C" u32 rsx_hlsl_to_spirv(const char* hlsl, int stage, u32** words, char* log, u32 log_size)
{
    *words = nullptr;
    if (!hlsl) { put_log(log, log_size, "bad arguments", nullptr); return 0; }

    Cache& c = cache();
    const std::string key = cache_key(hlsl, stage);
    std::string dir;
    {
        std::lock_guard<std::mutex> guard(c.lock);
        auto it = c.map.find(key);
        if (it != c.map.end()) {
            c.stats.memory_hits++;
            return copy_out(it->second, words);
        }
        dir = cache_dir(c);
    }
    /* A miss is read or translated outside the lock, so the engines' build
     * threads still translate side by side. Two threads that miss on the same
     * text both translate it; the first entry stays. */
    std::vector<unsigned int> spirv;
    const std::string path = dir.empty() ? std::string() : cache_path(dir, key);
    const bool from_disk = !dir.empty() && cache_load(path, key, spirv);
    if (!from_disk) {
        if (!translate(hlsl, stage, spirv, log, log_size)) return 0;
        if (!dir.empty()) cache_store(path, key, spirv);
    }
    {
        std::lock_guard<std::mutex> guard(c.lock);
        if (from_disk) c.stats.disk_hits++;
        else c.stats.translations++;
        c.map.emplace(key, spirv);
    }
    return copy_out(spirv, words);
}

extern "C" void rsx_hlsl_to_spirv_cache_stats(RsxSpirvCacheStats* out)
{
    Cache& c = cache();
    std::lock_guard<std::mutex> guard(c.lock);
    if (out) *out = c.stats;
}

extern "C" void rsx_hlsl_to_spirv_cache_reset(void)
{
    Cache& c = cache();
    std::lock_guard<std::mutex> guard(c.lock);
    c.map.clear();
    c.dir_read = false;
    c.stats = {};
}

namespace {
std::string cache_dir_now()
{
    Cache& c = cache();
    std::lock_guard<std::mutex> guard(c.lock);
    return cache_dir(c);
}

/* A name cache_path writes: 16 lower-case hex digits and ".spv", nothing that
 * leaves the directory. */
bool cache_name_ok(const char* name)
{
    if (!name || strlen(name) != 20 || strcmp(name + 16, ".spv") != 0) return false;
    for (int i = 0; i < 16; i++)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return false;
    return true;
}
}  // namespace

extern "C" int rsx_hlsl_to_spirv_cache_name(const char* hlsl, int stage, char* out, u32 out_size)
{
    if (!hlsl || !out || out_size < 21) return 0;
    const std::string dir = cache_dir_now();
    if (dir.empty()) return 0;
    const std::string path = cache_path(dir, cache_key(hlsl, stage));
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return 0;
    fclose(f);
    snprintf(out, out_size, "%s", path.c_str() + dir.size() + 1);
    return 1;
}

extern "C" char* rsx_hlsl_to_spirv_cache_text(const char* name, int* stage)
{
    if (!cache_name_ok(name)) return nullptr;
    const std::string dir = cache_dir_now();
    if (dir.empty()) return nullptr;
    const std::string path = dir + "/" + name;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return nullptr;
    u32 want[kHeaderWords], hdr[kHeaderWords];
    cache_header(want, std::string(), 0);
    std::string key;
    /* the same translator and glslang (words 0..10), a key of a sane size */
    bool ok = fread(hdr, sizeof hdr, 1, f) == 1 && memcmp(hdr, want, 11 * sizeof(u32)) == 0 &&
              hdr[11] >= 2 && hdr[11] <= (8u << 20);
    if (ok) {
        key.resize(hdr[11]);
        ok = fread(&key[0], 1, key.size(), f) == key.size() && (key[0] == '0' || key[0] == '1');
    }
    fclose(f);
    /* and the file is the one its name says (cache_path of its own key) */
    if (!ok || cache_path(dir, key) != path) return nullptr;
    if (stage) *stage = key[0] - '0';
    char* text = (char*)malloc(key.size());
    if (text) memcpy(text, key.c_str() + 1, key.size());   /* the text and its end 0 */
    return text;
}

#else   /* no glslang */

extern "C" int rsx_hlsl_to_spirv_available(void) { return 0; }
extern "C" u32 rsx_hlsl_to_spirv(const char* hlsl, int stage, u32** words, char* log, u32 log_size)
{
    (void)hlsl; (void)stage;
    *words = nullptr;
    if (log && log_size) snprintf(log, log_size, "built without glslang");
    return 0;
}

extern "C" void rsx_hlsl_to_spirv_cache_stats(RsxSpirvCacheStats* out)
{
    if (out) memset(out, 0, sizeof *out);
}

extern "C" void rsx_hlsl_to_spirv_cache_reset(void) {}

extern "C" int rsx_hlsl_to_spirv_cache_name(const char*, int, char*, u32) { return 0; }

extern "C" char* rsx_hlsl_to_spirv_cache_text(const char*, int*) { return nullptr; }

#endif
