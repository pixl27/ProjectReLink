// Textures: one VkImage per texture storage (vk_texture.h). After totk-pc-recomp's runtime/vk_texture.c (MIT,
// Copyright (c) 2026 the totk-pc-recomp authors): the cache keyed by storage address plus descriptor, uploads on first
// use and when page write generations show the storage written, the GPU-owned rule (an image the GPU wrote is the
// content), every image in GENERAL layout, deferred destruction. The GPU ASTC decode is Eden's
// (video_core/host_shaders/astc_decoder.comp and renderer_vulkan/vk_compute_pass.cpp ASTCDecoderPass, GPL), the CPU
// unswizzle suyu's (video_core/textures/decoders.cpp, with the Switch 2 GOB swizzle).
//
// Formats share images by class: an image is made in the format first asked for (sRGB as its UNORM twin), with
// MUTABLE_FORMAT, so that a texture rendered as RGBA8 and sampled as RGBA8_SRGB, or written as R32UI and read as
// RGBA8, is one image. A class is the bytes per block for uncompressed colour, the format family for BC and ASTC,
// the format itself for depth / stencil.
#include <algorithm>
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#ifdef _WIN32
#include <dxgi.h>   // (igpu-fix: an integrated GPU's own memory, igpu_dedicated_bytes)
#endif
#if defined(__linux__)
#include <malloc.h>
#endif
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <deque>
#include <unordered_set>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "vk_texture.h"
#include "vk_menu.h"
#include "vk_draw.h"
#include "vk_gprof.h"
#include "vk_dump.h"
#include "vk_jobs.h"

#include <span>

#include "video_core/textures/astc.h"
#include "astcenc.h"   // (igpu-fix: ARM's ASTC decoder, gpu/third_party/astcenc)
#define STB_DXT_STATIC
#define STB_DXT_IMPLEMENTATION
#include "../third_party/stb_dxt/stb_dxt.h"   // (igpu-fix: the CPU's BC3 encoder, astc_bc3_cpu)
#include "video_core/textures/decoders.h"

#include "host_shaders/astc_decoder_comp_spv.h"
#include "host_shaders/bc_encoder_comp_spv.h"
#include "bc_levels.h"
#include "astc_bc_policy.h"
#include "keep_rendered.h"
#include "prompt_tex.h"
#include "ocarina_tex.h"
#include "target_overlap.h"
#include "host_shaders/block_linear_unswizzle_2d_comp_spv.h"
#include "vk_work.h"   // (after the others: counts the commands that do GPU work, for full_barrier)

namespace mkwvk {
namespace {

uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

// ---- formats ----
std::mutex fmt_mu;
std::unordered_map<int, VkFormatProperties> fmt_cache;
VkFormatProperties format_props(VkFormat f) {
    std::lock_guard lk(fmt_mu);
    auto it = fmt_cache.find((int)f);
    if (it != fmt_cache.end()) return it->second;
    VkFormatProperties p{};
    vkGetPhysicalDeviceFormatProperties(dev.physical, f, &p);
    fmt_cache[(int)f] = p;
    return p;
}
bool is_bc(VkFormat f) {
    return f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK;
}
bool is_astc(VkFormat f) {
    return f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
}
/// The UNORM twin of an sRGB format (the image's format: storage writes and every view format of the class)
VkFormat linear_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK;
    case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK;
    case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_BC7_UNORM_BLOCK;
    default:
        if (is_astc(f) && ((f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) & 1)) return (VkFormat)(f - 1);
        return f;
    }
}
/// 3-component formats are not image formats on NVIDIA: the image holds 4 (alpha one), the upload widens them
VkFormat widened(VkFormat f, int* from_bpb) {
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: *from_bpb = 3; return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: *from_bpb = 3; return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: *from_bpb = 3; return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: *from_bpb = 3; return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: *from_bpb = 6; return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: *from_bpb = 6; return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: *from_bpb = 6; return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: *from_bpb = 6; return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: *from_bpb = 6; return VK_FORMAT_R16G16B16A16_SINT;
    case VK_FORMAT_R32G32B32_SFLOAT: *from_bpb = 12; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case VK_FORMAT_R32G32B32_UINT: *from_bpb = 12; return VK_FORMAT_R32G32B32A32_UINT;
    case VK_FORMAT_R32G32B32_SINT: *from_bpb = 12; return VK_FORMAT_R32G32B32A32_SINT;
    default: *from_bpb = 0; return f;
    }
}
/// A storage-capable view format of the image's class (sRGB views cannot be storage)
VkFormat storage_view_format(VkFormat f) {
    f = linear_twin(f);
    if (format_props(f).optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) return f;
    switch (f) {   // (same class, a format storage can be)
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: case VK_FORMAT_R8G8B8A8_SNORM: return VK_FORMAT_R32_UINT;
    case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: return VK_FORMAT_R32G32_UINT;
    case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R16_SNORM: return VK_FORMAT_R16_UINT;
    case VK_FORMAT_R8_SNORM: return VK_FORMAT_R8_UINT;
    // (compressed: one block a texel, written raw by the game's encoders)
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC4_UNORM_BLOCK:
    case VK_FORMAT_BC4_SNORM_BLOCK: return VK_FORMAT_R32G32_UINT;
    case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC5_UNORM_BLOCK:
    case VK_FORMAT_BC5_SNORM_BLOCK: case VK_FORMAT_BC6H_UFLOAT_BLOCK: case VK_FORMAT_BC6H_SFLOAT_BLOCK:
    case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_R32G32B32A32_UINT;
    default: return f;
    }
}
/// The class an image format shares images by (see the top of the file)
uint32_t format_class(VkFormat vf, int nvn_format, int bpb, bool astc_decoded) {
    if (astc_decoded) return 0x30000u | (uint32_t)(nvn_format - 0x79) % 14;
    if (is_depth_format(vf)) return 0x10000u | (uint32_t)vf;
    if (is_bc(vf) || is_astc(vf)) return 0x20000u | (uint32_t)linear_twin(vf);
    int from = 0;
    widened(vf, &from);
    return 0x40000u | (uint32_t)bpb | (from ? 0x100u : 0u);
}

VkComponentSwizzle component(unsigned s) {
    switch (s) {
    case NVN_TEXTURE_SWIZZLE_ZERO: return VK_COMPONENT_SWIZZLE_ZERO;
    case NVN_TEXTURE_SWIZZLE_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    case NVN_TEXTURE_SWIZZLE_R: return VK_COMPONENT_SWIZZLE_R;
    case NVN_TEXTURE_SWIZZLE_G: return VK_COMPONENT_SWIZZLE_G;
    case NVN_TEXTURE_SWIZZLE_B: return VK_COMPONENT_SWIZZLE_B;
    case NVN_TEXTURE_SWIZZLE_A: return VK_COMPONENT_SWIZZLE_A;
    default: return VK_COMPONENT_SWIZZLE_IDENTITY;
    }
}

// ---- the cache ----
struct Key {
    uint64_t gpu;
    uint32_t target, width, height, depth, levels, samples, layout, cls;
    bool operator==(const Key& o) const {
        return gpu == o.gpu && target == o.target && width == o.width && height == o.height && depth == o.depth &&
               levels == o.levels && samples == o.samples && layout == o.layout && cls == o.cls;
    }
};
struct KeyHash {
    size_t operator()(const Key& k) const {
        uint64_t h = mix(k.gpu, k.target);
        h = mix(h, (uint64_t)k.width << 32 | k.height);
        h = mix(h, (uint64_t)k.depth << 32 | k.levels);
        h = mix(h, (uint64_t)k.samples << 40 | (uint64_t)k.layout << 20 | k.cls);
        return (size_t)h;
    }
};
std::unordered_map<Key, std::unique_ptr<Texture>, KeyHash> textures;
std::unordered_multimap<uint64_t, Texture*> by_gpu;
// (relink, RX_VK_WB_LAZY: texture_storage_overlaps) every texture's storage by GPU address, merged, as of the frame
// storage_spans_frame, and the storage of the textures made since
std::vector<std::pair<uint64_t, uint64_t>> storage_spans, storage_recent;
uint64_t storage_spans_frame = ~0ull;
uint64_t frame_no = 1;
uint64_t total_bytes = 0;
// (diagnostic) what became of the textures made ahead: drawn (and how long after), evicted before any draw, made again after that
thread_local bool tl_prefetching = false;
int64_t st_pf_hits, st_pf_evicted, st_pf_remade, st_pf_skipped_fmt, st_pf_lead[4];
std::unordered_set<uint64_t> pf_evicted_gpu;
// (relink, diagnostic, RX_VK_PASS_TRACE=1) the last texture frame in which a wide image the GPU drew was uploaded over
// from the game's memory (texture_touch): the frame log's thread writes the passes around it (vk_replay.cpp)
std::atomic<uint64_t> upload_over_drawn_at{0};
// (relink, 12/11) the images the operation being replayed on this thread is about to write (texture_write_targets): see
// texture_touch
thread_local const Texture* tl_write_targets[9];
thread_local int tl_write_n = 0;

// (RX_VK_LOG_REMADE=1) Textures evicted and made again within 600 frames, and those of them that were then sampled
// empty (storage the GPU rendered, not uploaded): what the eviction's minimum age below is measured by
struct Evicted {
    uint64_t frame;
    bool rendered;
};
std::mutex evicted_mu;
std::unordered_map<uint64_t, Evicted> evicted_at;   // (storage, size and format -> when it went)
std::unordered_map<const Texture*, uint64_t> remade;   // (made again: how many frames after it went)
uint64_t evicted_key(uint64_t gpu, uint32_t w, uint32_t h, uint32_t fmt) {
    return gpu ^ ((uint64_t)w << 48) ^ ((uint64_t)h << 32) ^ ((uint64_t)fmt << 20);
}
bool remade_log_on() {
    static const bool on = getenv("RX_VK_LOG_REMADE") && atoi(getenv("RX_VK_LOG_REMADE")) != 0;
    return on;
}
// (relink) Textures uploaded from the game's memory (never drawn by the GPU) that the budget evicted: storage, size and format.
// Made again, such a texture is uploaded from that memory whatever ranges render targets once took over it (upload's "storage
// the GPU rendered" skip below). Skipped, its new image was never filled: whatever the VRAM held before, random-colour blocks on
// characters, shop shelves, floors, which spread over play time on 4-8 GB cards (the ones that evict) and changed each time a
// menu was opened and closed (issue 993). RX_VK_REMADE_SKIP=1: as before
std::mutex from_memory_mu;
std::unordered_map<uint64_t, uint64_t> evicted_from_memory;   // (evicted_key -> guest size)
std::atomic<uint64_t> st_remade_uploaded{0};
bool remade_skip_old() {
    static const bool on = getenv("RX_VK_REMADE_SKIP") && atoi(getenv("RX_VK_REMADE_SKIP")) != 0;
    return on;
}
// (relink, issue 47) Textures the GPU drew whose texels existed nowhere else when the budget evicted them: storage, size and
// format -> when and why. One made again at that storage and sampled before anything draws it shows whatever its new image holds:
// the terrain tiles' normal maps, streaks over the ground. RX_VK_LOG_REMADE's list looks 600 frames ahead only, and the tiles come
// back thousands of frames later, so this one keeps them until then. Always on: written only for such evictions, bounded
struct Lost {
    uint64_t frame;
    int why;
    uint32_t gen;   // (the memory generation then: the CPU writing that storage since gives the game's own texels again)
};
const char* const kLostWhy[] = {"finalized, not recognised as one to keep", "finalized, past RX_VK_KEEP_FINALIZED_MB",
                                "finalized, over 4 MB", "live, not written back into its memory"};
std::mutex lost_mu;
std::unordered_map<uint64_t, Lost> lost_at;
std::atomic<size_t> lost_n{0};
std::atomic<int64_t> st_lost[4], st_lost_sampled{0}, st_lost_drawn{0};
void lost_note(const Texture& t, uint64_t frame, int why) {
    st_lost[why]++;
    std::lock_guard lk(lost_mu);
    if (lost_at.size() > 20000) lost_at.clear();   // (a bound)
    lost_at[evicted_key(t.gpu, t.width, t.height, t.nvn_format)] = {frame, why, memory_generation()};
    lost_n.store(lost_at.size(), std::memory_order_relaxed);
}

struct Dead {
    uint64_t value;
    VkImage image;
    VmaAllocation allocation;
    std::vector<VkImageView> views;
    std::vector<VkDeviceMemory> memory;   // (a sparse image's)
    VkBuffer buffer = VK_NULL_HANDLE;     // (the BC3 scratch's output buffer: given back with its image)
    VmaAllocation buffer_alloc = nullptr;
    VkImageCreateInfo ci{};   // (relink: sType set: its image may be recycled)
    uint64_t bytes = 0;
};
std::deque<Dead> dead;
// (relink) The images of destroyed textures, kept a few seconds for the next texture made with the same description: the game makes
// and finalizes transient targets every frame (~3.5 a frame outdoors), and making an image and binding its memory was 4% of the replay
// thread. RX_VK_NO_RECYCLE=1: every image made anew, as before
struct Spare {
    VkImageCreateInfo ci;
    VkImage image;
    VmaAllocation allocation;
    uint64_t frame, bytes;
};
std::vector<Spare> spares;
uint64_t spare_bytes = 0;
int64_t st_recycled = 0, st_fresh = 0;
// (RX_VK_SPARE_MB=<MB>: how much of them is kept at most, 192 by default)
const uint64_t kSpareBytes = (uint64_t)(getenv("RX_VK_SPARE_MB") ? std::max(16, atoi(getenv("RX_VK_SPARE_MB"))) : 192) << 20;
// (relink, issues 6 and 7) What the system can still commit, and how far that is under the headroom the textures leave it
// (RX_VK_COMMIT_FREE_MB, 2048 by default; 0: not looked at). Windows backs each VRAM allocation with commit, so a card with
// a lot of VRAM can take the whole PC to its commit limit while the driver still allows more: the limit is RAM plus the
// page file, which Windows grows slowly and refuses meanwhile. Asked every 30 frames. 0: enough left, or not known.
// (Simulated here with RX_VK_COMMIT_FREE_MB=9000, hs2578: no spares, the textures held at 3 GB, the picture whole, 50-54 fps
// for 54-57 on the same route)
uint64_t commit_left_bytes = UINT64_MAX, commit_total_bytes = 0, ram_total_bytes = 0;
#ifdef _WIN32
/// (relink, issue 33) The page files' maximum sizes in MB, where they are sized by hand ("c:\pagefile.sys <min> <max>"): one
/// whose maximum is above its minimum grows up to it as commits need it, so the commit left is what is left now plus the
/// room up to that maximum. 0: none sized so (or not known)
uint64_t pagefile_max_mb = 0;
/// (igpu-fix) Whether a page file is sized by Windows ("System managed size": "c:\pagefile.sys 0 0" or "?:\pagefile.sys" in
/// PagingFiles): Windows grows it as commits need it, so what is left to commit now is not the limit it looks like
bool pagefile_grows() {
    static const bool grows = [] {
        char buf[4096] = {};
        DWORD n = sizeof buf - 2, type = 0;
        HKEY k;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management", 0,
                          KEY_QUERY_VALUE, &k) != ERROR_SUCCESS)
            return false;
        const bool ok = RegQueryValueExA(k, "PagingFiles", nullptr, &type, (LPBYTE)buf, &n) == ERROR_SUCCESS && type == REG_MULTI_SZ;
        RegCloseKey(k);
        if (!ok) return false;
        bool managed = false;
        for (const char* e = buf; *e; e += strlen(e) + 1) {
            unsigned lo = 1, hi = 1;
            const char* sp = strchr(e, ' ');
            const bool sized = sp && sscanf(sp, "%u %u", &lo, &hi) == 2;
            if (e[0] == '?' || (sized && lo == 0 && hi == 0)) managed = true;
            else if (sized) pagefile_max_mb += hi;
        }
        if (managed) pagefile_max_mb = 0;
        return managed;
    }();
    return grows;
}
#endif
// (relink, issue 210) The headroom learnt from the driver's refusals: what was left to commit when it refused device-local
// memory it allows (vk_vma.cpp: under 90 % of its allowance used; here: under 4 GB and a tenth of the limit left to commit,
// twice within a minute) plus 1 GB, at most 8 GB; 0 while none came. A 16 GB RX 9060
// XT on a 16 GB PC with a page file Windows grows: 7.4 GB of VRAM used of 15.4 allowed, 2.2-2.5 GB left to commit, so the
// 512 MB headroom never squeezed, and the driver refused every new block: images in system memory ("shared"), then a crash.
// Not learnt with RX_VK_COMMIT_FREE_MB set
std::atomic<uint64_t> commit_learnt{0};
std::atomic<bool> commit_ask_now{false};
}   // namespace
void vram_refused_under_budget(uint64_t bytes, int pct) {
#ifdef _WIN32
    if (getenv("RX_VK_COMMIT_FREE_MB")) return;
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (!GlobalMemoryStatusEx(&ms)) return;
    uint64_t left = ms.ullAvailPageFile;
    pagefile_grows();
    const uint64_t most = ms.ullTotalPhys + (pagefile_max_mb << 20);
    if (pagefile_max_mb && most > ms.ullTotalPageFile) left += most - ms.ullTotalPageFile;
    const uint64_t limit = std::max<uint64_t>(ms.ullTotalPageFile, most);
    // (only where commit is short indeed: under 4 GB left and under a tenth of the commit limit (issue 210's PC: 2.2-2.5 GB of
    // 40.7), at the second such refusal within a minute. An RX 6600 XT with 42.8 GB left had a lone 64 MB block refused early
    // in the Market: another cause, and the first rule had it keep 8 GB of commit free for nothing)
    const bool short_now = left < (4096ull << 20) && left < limit / 10;
    static std::atomic<int> told_not{0};
    if (!short_now) {
        if (told_not++ < 4)
            logf("vk: the driver refused %llu MB of VRAM with %d%% of what it allows used, %llu MB left to commit of %llu: not for want "
                 "of commit, nothing changed", (unsigned long long)(bytes >> 20), pct, (unsigned long long)(left >> 20),
                 (unsigned long long)(limit >> 20));
        return;
    }
    static std::mutex mu;
    static std::chrono::steady_clock::time_point last{};
    {
        std::lock_guard lk(mu);
        const auto now = std::chrono::steady_clock::now();
        const bool second = last != std::chrono::steady_clock::time_point{} && now - last <= std::chrono::seconds(60);
        last = now;
        if (!second) return;
    }
    const uint64_t want = std::min<uint64_t>(left + (1024ull << 20), 8192ull << 20);
    uint64_t was = commit_learnt.load();
    while (want > was && !commit_learnt.compare_exchange_weak(was, want)) {}
    commit_ask_now = true;
    static std::atomic<int> told{0};
    if (want > was && told++ < 8)
        logf("vk: the driver refused %llu MB of VRAM with %d%% of what it allows used and %llu MB left to commit: the system's memory "
             "(RAM and page file) is short, not VRAM; the textures leave %llu MB of commit from now on (RX_VK_COMMIT_FREE_MB=<MB>: fixed)",
             (unsigned long long)(bytes >> 20), pct, (unsigned long long)(left >> 20), (unsigned long long)(want >> 20));
#else
    (void)bytes, (void)pct;
#endif
}
namespace {
uint64_t commit_short(uint64_t frame) {
#ifdef _WIN32
    // (igpu-fix) 512 MB where Windows grows the page file: with 2048 a ROG Xbox Ally X sat at 1.4 GB left, and its texture budget
    // was cut under what the scene draws, the textures in use let go and made again every few frames
    // (relink, 17/11, issue 33: on every GPU, not only AMD's integrated ones. An RTX 3050 (8 GB) on a 32 GB PC whose page file
    // Windows grows sat at 0.7-1.9 GB left from the first area on (NVIDIA backs every byte of VRAM with commit): with 2048 the
    // textures were held at 3 GB, 50-444 of them let go and made again every 10 s instead of 3, the slowest frame of each 10 s
    // 95-145 ms instead of 30-50, and the commit left no higher, the same textures made again at once. The page file grew from
    // 39 to 41 GB meanwhile, as Windows does. A page file sized by hand counts up to its maximum (pagefile_max_mb))
    static const uint64_t headroom = (uint64_t)(getenv("RX_VK_COMMIT_FREE_MB") ? std::max(0, atoi(getenv("RX_VK_COMMIT_FREE_MB")))
                                                : pagefile_grows() ? 512 : 2048) << 20;
    static uint64_t asked = UINT64_MAX;
    if (asked == UINT64_MAX || frame - asked >= 30 || commit_ask_now.exchange(false)) {
        asked = frame;
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof ms;
        if (GlobalMemoryStatusEx(&ms)) {
            commit_left_bytes = ms.ullAvailPageFile, commit_total_bytes = ms.ullTotalPageFile, ram_total_bytes = ms.ullTotalPhys;
            // (a page file sized by hand grows up to its maximum: the room up to it is left to commit too)
            pagefile_grows();
            const uint64_t most = ms.ullTotalPhys + (pagefile_max_mb << 20);
            if (pagefile_max_mb && most > ms.ullTotalPageFile) commit_left_bytes += most - ms.ullTotalPageFile;
        }
    }
    const uint64_t room = headroom ? std::max(headroom, commit_learnt.load(std::memory_order_relaxed)) : 0;
    return room && commit_left_bytes < room ? room - commit_left_bytes : 0;
#else
    (void)frame;
    return 0;
#endif
}
bool same_image(const VkImageCreateInfo& a, const VkImageCreateInfo& b) {
    return a.flags == b.flags && a.imageType == b.imageType && a.format == b.format && a.extent.width == b.extent.width &&
           a.extent.height == b.extent.height && a.extent.depth == b.extent.depth && a.mipLevels == b.mipLevels &&
           a.arrayLayers == b.arrayLayers && a.samples == b.samples && a.tiling == b.tiling && a.usage == b.usage && !a.pNext && !b.pNext;
}
bool recycle_on() {
    static const bool on = getenv("RX_VK_NO_RECYCLE") == nullptr;
    return on;
}

// ---- the recording's upload command buffer ----
thread_local VkCommandBuffer up_cmd = VK_NULL_HANDLE;   // (each recording thread's: a parallel replay's segments
uint64_t rec_value = 0;                                   // record their own uploads)
thread_local bool up_used = false;
thread_local uint64_t tl_seg = 0;
uint32_t epoch = 0;
int64_t st_uploads, st_astc, st_bytes, st_astc_direct;

VkCommandBuffer upload_cmd() {
    if (!up_used) {
        up_used = true;
        full_barrier(up_cmd);   // (after the work submitted before: it may still read what is replaced)
        checkpoint_note(up_cmd, rec_value, 'S', "its uploads (run before its draws)");
    }
    return up_cmd;
}

// ---- (parallel replay) a new image's first layout change, in queue order ----
// The segments' workers record at once, and the one that makes an image first need not be the first in the queue to use
// it: a later segment's worker made it (its UNDEFINED -> GENERAL change in its own uploads, submitted after the earlier
// segment), the earlier one used it (a copy into it again, the BC3 encoder's dispatch: its uploads, at the start of its
// command buffers), and the queue reached that use with the image UNDEFINED (VUID-vkCmdDraw-None-09600, RX_VK_PARALLEL
// only). The change goes to the init command buffer of the earliest segment still being recorded instead: those before
// it were done before the image was made, so never used it, and each segment's init is submitted before its uploads.
struct SegInit {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    bool used = false, open = false;
};
std::mutex seg_init_mu;
std::vector<SegInit> seg_inits;    // (the submission's segments, in queue order; seg_init_mu)
thread_local int tl_seg_index = -1;   // (the segment this thread records; -1: none)
/// While it lives, upload_cmd() is the earliest open segment's init command buffer (a segment's worker only)
struct InitRedirect {
    std::unique_lock<std::mutex> lk;
    SegInit* to = nullptr;
    VkCommandBuffer saved_cmd = VK_NULL_HANDLE;
    bool saved_used = false;
    explicit InitRedirect(bool want = true) {
        if (!want || tl_seg_index < 0) return;
        lk = std::unique_lock<std::mutex>(seg_init_mu);
        for (int i = 0; i <= tl_seg_index && i < (int)seg_inits.size(); i++)
            if (seg_inits[i].open) { to = &seg_inits[i]; break; }
        if (!to) { lk.unlock(); return; }   // (none open: its own is, while it records)
        saved_cmd = up_cmd, saved_used = up_used;
        up_cmd = to->cmd, up_used = to->used;
    }
    void done() {
        if (to) {
            to->used = up_used;
            up_cmd = saved_cmd, up_used = saved_used;
            to = nullptr;
        }
        if (lk.owns_lock()) lk.unlock();
    }
    ~InitRedirect() { done(); }
    InitRedirect(const InitRedirect&) = delete;
    InitRedirect& operator=(const InitRedirect&) = delete;
};

// ---- staging: host-visible arenas, reused once the submission that filled them completed ----
struct Arena {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    uint8_t* mapped = nullptr;
    uint64_t size = 0, used = 0, value = 0;   // value: the last submission that reads it
    std::chrono::steady_clock::time_point used_at;   // (when it last staged something)
};
std::vector<Arena> arenas;
constexpr uint64_t kArena = 64ull << 20;

struct Staging {
    VkBuffer buffer = VK_NULL_HANDLE;
    uint64_t offset = 0;
    uint8_t* data = nullptr;
};
uint64_t completed_value = 0;
// (GPU writes into guest memory by buffers: GPU address -> (end, the submission that wrote it last))
std::map<uint64_t, std::pair<uint64_t, uint64_t>> gpu_wrote;
std::mutex gpu_wrote_mu;
}  // namespace
bool gpu_wrote_into(Texture& tex);
namespace {
Staging staging(uint64_t n, uint64_t align = 256) {
    for (Arena& a : arenas) {   // the current one first, then any whose readers completed
        if (a.value == rec_value) {
            const uint64_t at = (a.used + align - 1) & ~(align - 1);
            if (at + n <= a.size) {
                a.used = at + n;
                a.used_at = std::chrono::steady_clock::now();
                return {a.buffer, at, a.mapped + at};
            }
        }
    }
    for (Arena& a : arenas) {
        if (a.value != rec_value && a.value <= completed_value && a.size >= n) {
            a.value = rec_value, a.used = n;
            a.used_at = std::chrono::steady_clock::now();
            return {a.buffer, 0, a.mapped};
        }
    }
    Arena a;
    a.size = std::max(kArena, uint64_t((n + 0xFFFFF) & ~0xFFFFFull));
    void* m = nullptr;
    if (!create_buffer(a.size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, a.buffer,
                       a.allocation, &m) || !m)
        return {};
    a.mapped = (uint8_t*)m;
    a.value = rec_value, a.used = n;
    a.used_at = std::chrono::steady_clock::now();
    arenas.push_back(a);
    static int logged;
    if (logged++ < 4 || arenas.size() % 16 == 0)
        logf("vk: staging arenas: %zu (%llu MB in this one)", arenas.size(), (unsigned long long)(a.size >> 20));
    return {a.buffer, 0, a.mapped};
}

// ---- the GPU ASTC decoder (Eden's) ----
struct AstcPush {
    uint32_t block_dims[2], layer_stride, block_size, x_shift, block_height, block_height_mask, native_tiling;
};
VkDescriptorSetLayout astc_set = VK_NULL_HANDLE;
VkPipelineLayout astc_layout = VK_NULL_HANDLE;
VkPipeline astc_pipe = VK_NULL_HANDLE;
/// (igpu-fix) An AMD integrated GPU (a Radeon 890M in a ROG Xbox Ally X, AMD's 26.10 driver): with the ASTC decoder and the
/// unswizzle on the GPU the device was lost a few frames after a save's area loaded, every time, whatever the present mode,
/// the window mode or the texture budget; with both on the CPU (RX_VK_ASTC_CPU=1 RX_VK_GPU_UNSWIZZLE=0) it never was. The
/// default there is the CPU for both. RX_VK_ASTC_CPU=0 / RX_VK_GPU_UNSWIZZLE=1 put them back on the GPU
}  // namespace
/// (igpu-fix) The GPU these defaults were found on: an AMD integrated GPU with AMD's own Windows driver (a Radeon 890M, a ROG
/// Xbox Ally X, driver 26.10). Not RADV (Linux handhelds such as the Steam Deck): nothing was seen there
bool amd_igpu() {
    static const bool yes = [] {
        if (dev.props.vendorID != 0x1002 || dev.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) return false;
        VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &dp;
        vkGetPhysicalDeviceProperties2(dev.physical, &p2);
        return dp.driverID == VK_DRIVER_ID_AMD_PROPRIETARY;
    }();
    return yes;
}
namespace {
/// (igpu-fix) The memory set aside for an AMD integrated GPU alone (the "UMA frame buffer" in the BIOS: 8 GB on a ROG Xbox Ally X,
/// 512 MB to 2 GB on most laptops), as Windows reports it (DXGI's dedicated video memory); 0 when not known
uint64_t igpu_dedicated_bytes() {
#ifdef _WIN32
    static const uint64_t bytes = [] {
        uint64_t best = 0;
        HMODULE m = LoadLibraryA("dxgi.dll");
        using Create = HRESULT(WINAPI*)(REFIID, void**);
        const auto create = m ? (Create)(void*)GetProcAddress(m, "CreateDXGIFactory1") : nullptr;
        IDXGIFactory1* f = nullptr;
        if (!create || FAILED(create(__uuidof(IDXGIFactory1), (void**)&f)) || !f) return best;
        IDXGIAdapter1* a = nullptr;
        for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d{};
            if (SUCCEEDED(a->GetDesc1(&d)) && d.VendorId == dev.props.vendorID && d.DeviceId == dev.props.deviceID)
                best = std::max<uint64_t>(best, (uint64_t)d.DedicatedVideoMemory);
            a->Release();
        }
        f->Release();
        return best;
    }();
    return bytes;
#else
    return 0;
#endif
}
bool astc_on_cpu() {
    static const bool cpu = [] {
        if (const char* e = getenv("RX_VK_ASTC_CPU")) return *e == 0 || atoi(e) != 0;   // (set alone, or to 1: the CPU, as before)
        const bool igpu = amd_igpu();
        if (igpu) logf("vk: an AMD integrated GPU: ASTC textures decoded on the CPU (RX_VK_ASTC_CPU=0: on the GPU)");
        return igpu;
    }();
    return cpu;
}
/// (igpu-fix) The ASTC decode on the CPU (astc_on_cpu), its rows of blocks shared out among threads: on one thread a scene
/// change on a Radeon 890M held the replay for up to 21 s (Hyrule Field's terrain arrays, 1365 x 1365 x 90 at 8 x 8), the
/// stutter as the camera moved. RX_VK_ASTC_THREADS=<n>: that many (1: on the replay thread alone, as before)
/// (igpu-fix) Threads kept for the CPU's texture work (ASTC decode, BC3 encode): a texture of 90 layers and 11 levels is ~1000
/// calls, and with threads made and joined for each the small levels ran on one thread and the making cost as much as the
/// work (the terrain's arrays: 0.5 s of decode and 0.9 s of encode each on a Ryzen Z2 Extreme). parallel_for(n, fn) runs
/// fn(0..n-1) on them and the caller, and returns once all are done; one caller at a time
uint32_t astc_cpu_threads();
class TexturePool {
public:
    explicit TexturePool(uint32_t threads) {
        for (uint32_t i = 0; i + 1 < threads; i++) workers_.emplace_back([this] { run(); });
    }
    uint32_t size() const { return (uint32_t)workers_.size() + 1; }
    void parallel_for(uint32_t n, const std::function<void(uint32_t)>& fn) {
        if (n <= 1 || workers_.empty()) {
            for (uint32_t i = 0; i < n; i++) fn(i);
            return;
        }
        // (each call a batch of its own, held by every thread working on it: a worker still in an earlier batch never takes
        // this one's indices against the earlier one's count)
        const auto b = std::make_shared<Batch>();
        b->fn = &fn, b->n = n, b->left.store(n);
        {
            std::lock_guard lk(mu_);
            batch_ = b;
        }
        cv_.notify_all();
        work(*b);
        std::unique_lock lk(b->mu);
        b->done.wait(lk, [&] { return b->left.load() == 0; });
        std::lock_guard qk(mu_);
        if (batch_ == b) batch_.reset();
    }

private:
    struct Batch {
        const std::function<void(uint32_t)>* fn = nullptr;
        uint32_t n = 0;
        std::atomic<uint32_t> next{0}, left{0};
        std::mutex mu;
        std::condition_variable done;
    };
    static void work(Batch& b) {
        for (uint32_t i; (i = b.next.fetch_add(1)) < b.n;) {
            (*b.fn)(i);
            if (b.left.fetch_sub(1) == 1) {
                std::lock_guard lk(b.mu);
                b.done.notify_all();
            }
        }
    }
    void run() {
#ifdef _WIN32
        // (below normal, as the shader translation's workers (vk_jobs.cpp): at normal priority the texture work took the cores from
        // them during a scene change, and draws waited on shaders for 15-30 s on a ROG Xbox Ally X)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        std::shared_ptr<Batch> seen;
        for (;;) {
            std::shared_ptr<Batch> b;
            {
                std::unique_lock lk(mu_);
                cv_.wait(lk, [&] { return batch_ && batch_ != seen; });
                b = batch_;
            }
            seen = b;
            work(*b);
        }
    }
    std::vector<std::thread> workers_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::shared_ptr<Batch> batch_;
};
TexturePool& texture_pool() {
    static TexturePool* pool = new TexturePool(astc_cpu_threads());   // (never destroyed: its threads live as long as the process)
    return *pool;
}

std::atomic<int64_t> st_astc_cpu_ns{0}, st_astc_cpu_texels{0};   // (igpu-fix: the CPU's ASTC decode, for the slow upload lines)
/// (igpu-fix) ARM's decoder (astcenc 5.7.0): 3-4x suyu's on the same blocks, the same texels within 1 of 255 (its UNORM8
/// rounding, as the spec has it). One context for each block size, for every thread at once: the threads share one image's
/// blocks out among them (astcenc_decompress_image with thread_index). false: not decoded (no context): suyu's instead
bool astc_decode_arm(const uint8_t* blocks, uint64_t block_bytes, uint32_t w, uint32_t h, uint32_t d, uint32_t bw, uint32_t bh,
                     uint8_t* out, uint32_t threads) {
    static const bool off = getenv("RX_VK_ASTC_DECODER") && !strcmp(getenv("RX_VK_ASTC_DECODER"), "suyu");
    if (off) return false;
    struct Ctx { astcenc_context* ctx = nullptr; std::mutex mu; };
    static std::mutex map_mu;
    static std::map<uint32_t, std::unique_ptr<Ctx>> ctxs;
    Ctx* c;
    {
        std::lock_guard lk(map_mu);
        auto& slot = ctxs[bw << 8 | bh];
        if (!slot) {
            slot = std::make_unique<Ctx>();
            astcenc_config cfg{};
            if (astcenc_config_init(ASTCENC_PRF_LDR, bw, bh, 1, ASTCENC_PRE_FASTEST,
                                    ASTCENC_FLG_DECOMPRESS_ONLY | ASTCENC_FLG_USE_DECODE_UNORM8, &cfg) != ASTCENC_SUCCESS ||
                astcenc_context_alloc(&cfg, threads, &slot->ctx, nullptr) != ASTCENC_SUCCESS) {
                slot->ctx = nullptr;
                logf("vk: astcenc: no context for %ux%u blocks: suyu's decoder for them", bw, bh);
            }
        }
        c = slot.get();
    }
    if (!c->ctx) return false;
    std::vector<void*> slices(d);
    for (uint32_t z = 0; z < d; z++) slices[z] = out + (size_t)z * w * h * 4;
    astcenc_image img{w, h, d, ASTCENC_TYPE_U8, slices.data()};
    static const astcenc_swizzle swz{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    std::lock_guard lk(c->mu);   // (a context decodes one image at a time)
    const uint32_t n = (uint64_t)w * h * d >= (16u << 10) ? std::min(threads, texture_pool().size()) : 1u;
    std::atomic<int> failed{0};
    const std::function<void(uint32_t)> part = [&](uint32_t t) {
        const astcenc_error e = astcenc_decompress_image(c->ctx, blocks, block_bytes, &img, &swz, t);
        if (e != ASTCENC_SUCCESS && failed.fetch_add(1) == 0) {
            static std::atomic<int> told{0};
            if (told.fetch_add(1) < 8) logf("vk: astcenc: %ux%ux%u at %ux%u: %s", w, h, d, bw, bh, astcenc_get_error_string(e));
        }
    };
    texture_pool().parallel_for(n, part);
    astcenc_decompress_reset(c->ctx);
    return failed.load() == 0;
}
/// (igpu-fix) Large ASTC textures decoded on the CPU kept as BC3, as the GPU decoder keeps them: a quarter of RGBA8. With them
/// as RGBA8 on a Radeon 890M a scene held 6 GB of textures, the budget's limit, and textures in use were let go and made again
/// (the minimap drawn with another texture for a frame, black patches). RX_VK_ASTC_CPU_BC=0: as RGBA8, as before
bool astc_cpu_bc() {
    static const bool on = [] {
        if (const char* e = getenv("RX_VK_ASTC_CPU_BC")) return atoi(e) != 0;
        return true;
    }();
    return on && astc_on_cpu() && dev.features.textureCompressionBC;
}
std::atomic<int64_t> st_bc3_cpu_ns{0};
/// w x h x d RGBA8 texels as BC3 blocks (rows of blocks, (w+3)/4 to a row), the rows shared out among threads; the
/// blocks past the edge take the edge's texels
void astc_bc3_cpu(const uint8_t* rgba, uint32_t w, uint32_t h, uint32_t d, uint8_t* out, uint32_t threads) {
    const auto t0 = std::chrono::steady_clock::now();
    const uint32_t bx = (w + 3) / 4, by = (h + 3) / 4, rows = by * d;
    (void)threads;
    const uint32_t n = (uint64_t)w * h * d >= (16u << 10) ? std::min(texture_pool().size() * 2, rows) : 1u;
    const std::function<void(uint32_t)> part = [&](uint32_t t) {
        uint8_t blk[64];
        for (uint32_t r = rows * t / n; r < rows * (t + 1) / n; r++) {
            const uint32_t z = r / by, y0 = (r % by) * 4;
            const uint8_t* slice = rgba + (size_t)z * w * h * 4;
            uint8_t* dst = out + (size_t)r * bx * 16;
            for (uint32_t x = 0; x < bx; x++) {
                for (uint32_t j = 0; j < 4; j++) {
                    const uint32_t y = std::min(y0 + j, h - 1);
                    for (uint32_t i = 0; i < 4; i++) {
                        const uint32_t xx = std::min(x * 4 + i, w - 1);
                        std::memcpy(blk + (j * 4 + i) * 4, slice + ((size_t)y * w + xx) * 4, 4);
                    }
                }
                stb_compress_dxt_block(dst + (size_t)x * 16, blk, 1, STB_DXT_NORMAL);
            }
        }
    };
    texture_pool().parallel_for(n, part);
    st_bc3_cpu_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}
uint32_t astc_cpu_threads() {
    static const uint32_t threads = getenv("RX_VK_ASTC_THREADS")
                                        ? (uint32_t)std::clamp(atoi(getenv("RX_VK_ASTC_THREADS")), 1, 32)
                                        : std::clamp(std::thread::hardware_concurrency() / 2, 2u, 8u);   // (half the threads: the
                                        // shader translation's workers and the game's own need the rest)
    return threads;
}
void astc_decode_cpu(const uint8_t* blocks, uint64_t block_bytes, uint32_t w, uint32_t h, uint32_t d, uint32_t bw, uint32_t bh,
                     uint8_t* out) {
    const uint32_t threads = astc_cpu_threads();
    const auto t0 = std::chrono::steady_clock::now();
    struct Count {
        std::chrono::steady_clock::time_point t0;
        uint64_t texels;
        ~Count() {
            st_astc_cpu_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            st_astc_cpu_texels += (int64_t)texels;
        }
    } count{t0, (uint64_t)w * h * d};
    if (astc_decode_arm(blocks, block_bytes, w, h, d, bw, bh, out, threads)) return;
    const uint32_t rows = (h + bh - 1) / bh, cols = (w + bw - 1) / bw;
    const uint64_t row_blocks = (uint64_t)cols * 16;   // (bytes of one row of blocks)
    const uint32_t n = d == 1 && (uint64_t)w * h >= (256u << 10) ? std::min(threads, rows) : 1u;
    if (n <= 1) {
        Tegra::Texture::ASTC::DecompressSerial(std::span<const uint8_t>(blocks, block_bytes), w, h, d, bw, bh,
                                               std::span<uint8_t>(out, (size_t)w * h * d * 4));
        return;
    }
    const auto part = [&](uint32_t t) {
        const uint32_t r0 = rows * t / n, r1 = rows * (t + 1) / n;
        if (r0 >= r1) return;
        const uint32_t y0 = r0 * bh, y1 = std::min(h, r1 * bh);
        Tegra::Texture::ASTC::DecompressSerial(std::span<const uint8_t>(blocks + r0 * row_blocks, (uint64_t)(r1 - r0) * row_blocks),
                                               w, y1 - y0, 1, bw, bh,
                                               std::span<uint8_t>(out + (size_t)y0 * w * 4, (size_t)(y1 - y0) * w * 4));
    };
    std::vector<std::thread> pool;
    pool.reserve(n - 1);
    for (uint32_t t = 1; t < n; t++) pool.emplace_back(part, t);
    part(0);
    for (std::thread& t : pool) t.join();
}
bool astc_ready() {
    static int state = 0;   // 0 untried, 1 ready, -1 unavailable
    if (state) return state > 0;
    state = -1;
    if (!dev.push_descriptor || !vkCmdPushDescriptorSetKHR || astc_on_cpu()) return false;
    const VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    li.bindingCount = 2;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev.device, &li, nullptr, &astc_set) != VK_SUCCESS) return false;
    const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(AstcPush)};
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &astc_set;
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(dev.device, &pi, nullptr, &astc_layout) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof ASTC_DECODER_COMP_SPV;
    mi.pCode = ASTC_DECODER_COMP_SPV;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev.device, &mi, nullptr, &m) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.layout = astc_layout;
    const VkResult r = vkCreateComputePipelines(dev.device, VK_NULL_HANDLE, 1, &ci, nullptr, &astc_pipe);
    vkDestroyShaderModule(dev.device, m, nullptr);
    if (r != VK_SUCCESS) return false;
    state = 1;
    logf("vk: ASTC is decoded on the GPU (Eden's decoder, Switch 2 tiling)");
    return true;
}

VkImageView make_view(Texture* tex, VkImageViewType type, VkFormat f, VkImageAspectFlags aspect, uint32_t level0,
                      uint32_t nlevels, uint32_t layer0, uint32_t nlayers, const VkComponentMapping& cm,
                      VkImageUsageFlags usage) {
    if (!usage || (usage & tex->usage) != usage) return VK_NULL_HANDLE;
    // (block-texel views of a compressed image: one level; several layers where the driver takes them)
    const bool block_view = is_bc(tex->format) && !is_bc(f);
    if (block_view && nlevels != 1) return VK_NULL_HANDLE;
    VkImageViewUsageCreateInfo uci{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    uci.usage = usage & tex->usage;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.pNext = &uci;
    vi.image = tex->image;
    vi.viewType = type;
    vi.format = f;
    vi.components = cm;
    vi.subresourceRange = {aspect, level0, nlevels, layer0, nlayers};
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(dev.device, &vi, nullptr, &v) == VK_SUCCESS) return v;
    if (!block_view || nlayers == 1) return VK_NULL_HANDLE;
    // (Vulkan 1.1 says a block-texel view is of a single layer; some drivers hold to it)
    vi.subresourceRange.layerCount = 1;
    if (vi.viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY) vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    if (vkCreateImageView(dev.device, &vi, nullptr, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    return v;
}

// ---- big ASTC textures kept as BC3 (8 bits a texel, a quarter of RGBA8): decoded into a scratch image a few
// layers at a time, re-encoded by Eden's encoder (host_shaders/bc_encoder.comp: bounding box along the colours'
// covariance, inset; GPL, as the decoder) into a buffer, copied into the image. Decoded RGBA8 took 6 GB of VRAM at
// the title (the terrain's material arrays, 2048 x 2048 x 68, 1.45 GB each): more than the driver allowed, which
// paged VRAM out and evicted textures that were made and uploaded again. RX_VK_ASTC_RGBA8=1: all as RGBA8.
struct BcPush {
    uint32_t blocks_x, blocks_y, width, height, bc3, out_offset;
};
VkDescriptorSetLayout bc_set = VK_NULL_HANDLE;
VkPipelineLayout bc_layout = VK_NULL_HANDLE;
VkPipeline bc_pipe = VK_NULL_HANDLE;
constexpr uint32_t kBcDim = 2048, kBcLayers = 8;   // the scratch: the largest level a BC3 texture may have
/// (relink) The scratch's layers are the run the uploads use, one by default (RX_VK_BC_LAYERS=<n>, 1 to 8: up to n): it was made
/// with 8 whatever the run, 128 MB of image and 32 MB of output kept for the session with 140 of the 160 MB never written (the
/// second scratch another 128 MB)
uint32_t bc_layers() {
    static const uint32_t n = getenv("RX_VK_BC_LAYERS") ? std::clamp<uint32_t>((uint32_t)atoi(getenv("RX_VK_BC_LAYERS")), 1u, kBcLayers) : 1u;
    return n;
}
VkImage bc_scratch = VK_NULL_HANDLE;
VmaAllocation bc_scratch_alloc = nullptr;
VkImageView bc_scratch_view = VK_NULL_HANDLE;
VkBuffer bc_out = VK_NULL_HANDLE;
VmaAllocation bc_out_alloc = nullptr;
bool bc_scratch_fresh = false;   // (its layout still to be set, in the next upload command buffer)
// (relink-amd) a second scratch for textures re-encoded at another size (uneven block levels on AMD): the decoded level
// is blitted into it, filtered, at the image's size, and encoded from there. Made when an upload of such a texture first
// needs it, given back with the first scratch.
VkImage bc_scratch2 = VK_NULL_HANDLE;
VmaAllocation bc_scratch2_alloc = nullptr;
VkImageView bc_scratch2_view = VK_NULL_HANDLE;
bool bc_scratch2_fresh = false;
// (relink, 0.7.9.4) The scratch's memory seen as 1024 x 1024 x 4 layers (the same 16 MB as its 2048 x 2048 x 1, and the encoder's
// buffer holds 4 such layers' blocks): the levels of 1024 and less of a texture array decode and re-encode 4 layers a run, not
// one, with no more VRAM. An array of 90 terrain layers is 90 runs of three full barriers each for each such level otherwise.
// On NVIDIA's driver by default (runs of layers gave AMD's Windows driver dark lines on Hyrule Field's ground, the cause not
// known); RX_VK_BC_SMALL_RUNS=0 off, =1 on any GPU. Not with RX_VK_BC_IDLE_S (the scratch given back) or RX_VK_BC_LAYERS
constexpr uint32_t kBcSmallDim = 1024, kBcSmallLayers = 4;
VkImage bc_small = VK_NULL_HANDLE;
VkImageView bc_small_view = VK_NULL_HANDLE;
bool bc_small_fresh = false;
bool bc_small_wanted() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_BC_SMALL_RUNS");
        const bool v = e ? atoi(e) != 0 : dev.props.vendorID == 0x10DE;
        return v && !getenv("RX_VK_BC_LAYERS") && !(getenv("RX_VK_BC_IDLE_S") && atoi(getenv("RX_VK_BC_IDLE_S")));
    }();
    return on;
}
// (the scratch and its buffer, 160 MB, are made when an upload first needs them and given back after RX_VK_BC_IDLE_S seconds
// (20) without one: a title or a load decodes hundreds of textures through them, steady gameplay few (the "given back" line says
// whether it did).
// 0: kept for good once made. They have memory objects of their own, so that freeing gives the VRAM back: VMA keeps the empty
// block of its image pool for the next images. RX_VK_BC_POOL=1: from the pool as before)
std::mutex bc_mu;
std::chrono::steady_clock::time_point bc_used_at;
uint64_t bc_last_value = 0;   // (the recording that last used them: they go once it is done)
std::atomic<bool> bc_have{false};
uint32_t bc_idle_s() {
    // (relink) 0 by default again, kept once made: given back after 20 s, the garbled/rainbow textures of 4-8 GB cards followed
    // (issue 993): every such log has the "given back" line, an RTX 3050 4 GB player's went away with RX_VK_BC_IDLE_S=0 and not with
    // RX_VK_NO_EVICT=1, and they began with v2.0.3, which brought this give-back. Its cost: 160-288 MB of VRAM held after the first
    // decode. RX_VK_BC_IDLE_S=<seconds>: given back as before
    static const uint32_t v = getenv("RX_VK_BC_IDLE_S") ? (uint32_t)atoi(getenv("RX_VK_BC_IDLE_S")) : 0;
    return v;
}
bool bc_scratch_make() {   // (bc_mu held)
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {kBcDim, kBcDim, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = bc_layers();
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    static const bool pool = getenv("RX_VK_BC_POOL") != nullptr;
    if (!create_image(ii, bc_scratch, bc_scratch_alloc, !pool)) return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = bc_scratch;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, bc_layers()};
    const uint64_t out = (uint64_t)(kBcDim / 4) * (kBcDim / 4) * bc_layers() * 16;
    if (vkCreateImageView(dev.device, &vi, nullptr, &bc_scratch_view) != VK_SUCCESS ||
        !create_device_buffer(out, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, bc_out, bc_out_alloc, !pool)) {
        if (bc_scratch_view) vkDestroyImageView(dev.device, bc_scratch_view, nullptr);
        destroy_image(bc_scratch, bc_scratch_alloc);
        bc_scratch = VK_NULL_HANDLE, bc_scratch_view = VK_NULL_HANDLE;
        return false;
    }
    bc_scratch_fresh = true;
    bc_have = true;
    if (bc_small_wanted()) {   // (0.7.9.4: the same memory as 1024 x 1024 x 4, when it fits there)
        VkImageCreateInfo si = ii;
        si.extent = {kBcSmallDim, kBcSmallDim, 1};
        si.arrayLayers = kBcSmallLayers;
        VkImageViewCreateInfo sv = vi;
        if (create_aliasing_image(bc_scratch_alloc, si, bc_small)) {
            sv.image = bc_small;
            sv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, kBcSmallLayers};
            if (vkCreateImageView(dev.device, &sv, nullptr, &bc_small_view) == VK_SUCCESS) {
                bc_small_fresh = true;
                logf("vk: the BC3 scratch also decodes 4 layers of 1024 x 1024 a run (RX_VK_BC_SMALL_RUNS=0: one layer)");
            } else {
                vkDestroyImage(dev.device, bc_small, nullptr);
                bc_small = VK_NULL_HANDLE;
            }
        } else {
            logf("vk: the BC3 scratch's memory does not take 4 layers of 1024 x 1024: one layer a run");
        }
    }
    return true;
}

bool bc_ready() {
    static int state = 0;
    if (state) return state > 0;
    state = -1;
    if (!astc_ready() || getenv("RX_VK_ASTC_RGBA8") || !dev.features.textureCompressionBC) return false;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(dev.physical, VK_FORMAT_BC3_UNORM_BLOCK, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return false;
    const VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    li.bindingCount = 2;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev.device, &li, nullptr, &bc_set) != VK_SUCCESS) return false;
    const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(BcPush)};
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &bc_set;
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(dev.device, &pi, nullptr, &bc_layout) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof BC_ENCODER_COMP_SPV;
    mi.pCode = BC_ENCODER_COMP_SPV;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev.device, &mi, nullptr, &m) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.layout = bc_layout;
    const VkResult r = vkCreateComputePipelines(dev.device, VK_NULL_HANDLE, 1, &ci, nullptr, &bc_pipe);
    vkDestroyShaderModule(dev.device, m, nullptr);
    if (r != VK_SUCCESS) return false;
    state = 1;
    logf("vk: big ASTC textures are kept as BC3 (re-encoded on the GPU; RX_VK_ASTC_RGBA8=1: as RGBA8)");
    return true;
}

/// (relink-amd) the second scratch (see bc_scratch2; bc_mu held)
bool bc_scratch2_make() {
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {kBcDim, kBcDim, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = bc_layers();
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    static const bool pool = getenv("RX_VK_BC_POOL") != nullptr;
    if (!create_image(ii, bc_scratch2, bc_scratch2_alloc, !pool)) return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = bc_scratch2;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, bc_layers()};
    if (vkCreateImageView(dev.device, &vi, nullptr, &bc_scratch2_view) != VK_SUCCESS) {
        destroy_image(bc_scratch2, bc_scratch2_alloc);
        bc_scratch2 = VK_NULL_HANDLE, bc_scratch2_view = VK_NULL_HANDLE;
        return false;
    }
    bc_scratch2_fresh = true;
    return true;
}

/// (relink-amd) scratch [0, w) x [0, h), layers [0, n), blitted (linear) into scratch2 at ow x oh, then encoded from there
void bc_encode_resized(VkCommandBuffer cmd, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, uint32_t n, Texture& dst,
                       uint32_t level, uint32_t layer);

/// Encodes scratch layers [0, n) (a w x h region at its corner) and copies the blocks into dst's level and layers
void bc_encode_into(VkCommandBuffer cmd, uint32_t w, uint32_t h, uint32_t n, Texture& dst, uint32_t level,
                    uint32_t layer, int dx, int dy, VkImageView from = VK_NULL_HANDLE) {
    full_barrier(cmd);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bc_pipe);
    VkDescriptorImageInfo ii{VK_NULL_HANDLE, from ? from : bc_scratch_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo bi{bc_out, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet wr[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    wr[0].dstBinding = 0, wr[0].descriptorCount = 1, wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    wr[0].pImageInfo = &ii;
    wr[1].dstBinding = 1, wr[1].descriptorCount = 1, wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr[1].pBufferInfo = &bi;
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bc_layout, 0, 2, wr);
    descriptors_disturbed();
    const BcPush pc{(w + 3) / 4, (h + 3) / 4, w, h, 1, 0};
    checkpoint_note(cmd, dst.gpu, 'E', "#%u level %u layers %u+%u, %ux%u at %d,%d%s", dst.id, level, layer, n, w, h, dx, dy, from ? " (from the resized scratch)" : "");
    vkCmdPushConstants(cmd, bc_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cmd, (pc.blocks_x + 7) / 8, (pc.blocks_y + 7) / 8, n);
    full_barrier(cmd);
    const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, n}, {dx, dy, 0}, {w, h, 1}};
    vkCmdCopyBufferToImage(cmd, bc_out, dst.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    full_barrier(cmd);   // (the scratch and the buffer are the next part's)
}

void bc_encode_resized(VkCommandBuffer cmd, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, uint32_t n, Texture& dst,
                       uint32_t level, uint32_t layer) {
    full_barrier(cmd);
    VkImageBlit bl{};
    bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, n};
    bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, n};
    bl.srcOffsets[1] = {(int32_t)w, (int32_t)h, 1};
    bl.dstOffsets[1] = {(int32_t)ow, (int32_t)oh, 1};
    checkpoint_note(cmd, dst.gpu, 'R', "#%u level %u layers %u+%u, %ux%u -> %ux%u", dst.id, level, layer, n, w, h, ow, oh);
    vkCmdBlitImage(cmd, bc_scratch, VK_IMAGE_LAYOUT_GENERAL, bc_scratch2, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    bc_encode_into(cmd, ow, oh, n, dst, level, layer, 0, 0, bc_scratch2_view);
}

/// The scratch for the upload recording now: made if it is not there, and its layout set (false: it could not be made).
/// resized: the second scratch too (relink-amd)
bool bc_scratch_layout(VkCommandBuffer cmd, bool resized = false) {
    {
        std::lock_guard lk(bc_mu);
        if (!bc_have && !bc_scratch_make()) return false;
        if (resized && !bc_scratch2 && !bc_scratch2_make()) return false;
        bc_used_at = std::chrono::steady_clock::now();
        bc_last_value = rec_value;
    }
    // (a segment's worker: a fresh scratch's layout change in queue order, as a new image's)
    InitRedirect redirect((bc_scratch2_fresh && bc_scratch2) || bc_scratch_fresh);
    if (redirect.to) cmd = upload_cmd();
    if (bc_scratch2_fresh && bc_scratch2) {   // (relink-amd: the second scratch, once made)
        bc_scratch2_fresh = false;
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = bc_scratch2;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, bc_layers()};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &di);
    }
    if (bc_small_fresh && bc_small) {   // (0.7.9.4: the small scratch, once made)
        bc_small_fresh = false;
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = bc_small;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, kBcSmallLayers};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &di);
    }
    if (!bc_scratch_fresh) return true;
    bc_scratch_fresh = false;
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = bc_scratch;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, bc_layers()};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
    return true;
}
/// (every present: the scratch unused for RX_VK_BC_IDLE_S seconds goes with the images the GPU is done with)
void bc_scratch_idle() {
    if (!bc_have.load(std::memory_order_relaxed) || !bc_idle_s()) return;
    std::lock_guard lk(bc_mu);
    if (!bc_have || std::chrono::steady_clock::now() - bc_used_at < std::chrono::seconds(bc_idle_s())) return;
    Dead d{bc_last_value, bc_scratch, bc_scratch_alloc, {bc_scratch_view}, {}};
    d.buffer = bc_out, d.buffer_alloc = bc_out_alloc;
    dead.push_back(std::move(d));
    bc_scratch = VK_NULL_HANDLE, bc_scratch_alloc = nullptr, bc_scratch_view = VK_NULL_HANDLE, bc_out = VK_NULL_HANDLE, bc_out_alloc = nullptr;
    bc_have = false, bc_scratch_fresh = false;
    const bool second = bc_scratch2 != VK_NULL_HANDLE;
    if (second) {   // (relink-amd: the second scratch, 128 MB, with it)
        dead.push_back(Dead{bc_last_value, bc_scratch2, bc_scratch2_alloc, {bc_scratch2_view}, {}});
        bc_scratch2 = VK_NULL_HANDLE, bc_scratch2_alloc = nullptr, bc_scratch2_view = VK_NULL_HANDLE, bc_scratch2_fresh = false;
    }
    logf("vk: the BC3 scratch (%u MB%s) unused for %u s: given back", (second ? 36 : 20) * bc_layers(), second ? ", both" : "", bc_idle_s());
}

/// The storage view of one level (every layer) the ASTC decoder writes
VkImageView astc_target_view(Texture* tex, uint32_t level) {
    const uint64_t key = mix(0xA57C, level);
    auto it = tex->views.find(key);
    if (it != tex->views.end()) return it->second;
    const VkImageView v = make_view(tex, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                                    level, 1, 0, tex->layers, {}, VK_IMAGE_USAGE_STORAGE_BIT);
    tex->views[key] = v;
    return v;
}

// ---- uploads ----
struct LevelGeo {
    uint64_t offset;            // from the storage's start
    uint32_t w, h, d;           // texels
    uint32_t tw, th, td;        // blocks
    unsigned tile_h, tile_d;    // block height / depth (log2 GOBs)
    uint64_t swizzled;          // bytes of one layer of it in the storage
};
LevelGeo level_geo(const Texture& tex, uint32_t level) {   // (level: the image's; the storage's is level + skip)
    LevelGeo g{};
    const uint32_t gl = level + tex.skip;
    g.offset = host->tex_level_offset(&tex.d, gl);
    const uint32_t w0 = std::max(1u, tex.d.width);
    const uint32_t h0 = tex.type == VK_IMAGE_TYPE_1D ? 1 : std::max(1u, tex.d.height);
    const uint32_t d0 = tex.type == VK_IMAGE_TYPE_3D ? std::max(1u, tex.d.depth) : 1;
    g.w = std::max(1u, w0 >> gl);
    g.h = std::max(1u, h0 >> gl);
    g.d = std::max(1u, d0 >> gl);
    g.tw = (g.w + tex.block_w - 1) / tex.block_w;
    g.th = (g.h + tex.block_h - 1) / tex.block_h;
    g.td = g.d;
    host->tex_level_tiles(&tex.d, gl, &g.tile_h, &g.tile_d);
    const uint64_t gobs_x = ((uint64_t)g.tw * tex.bpb + 63) / 64;
    const uint64_t rows_y = (g.th + (8ull << g.tile_h) - 1) >> (3 + g.tile_h);
    const uint64_t slices = (g.td + (1ull << g.tile_d) - 1) >> g.tile_d;
    g.swizzled = gobs_x * rows_y * slices * (512ull << (g.tile_h + g.tile_d));
    return g;
}

/// The guest bytes [gpu, gpu + n) in host memory: in place when contiguous, else copied into scratch
const uint8_t* guest_bytes(uint64_t gpu, uint64_t n, std::vector<uint8_t>& scratch) {
    uint64_t avail = 0;
    const uint8_t* p = host->gpu_ptr(gpu, &avail);
    // (below 1 TB the GPU address is the guest's: the storage as it was at the submit being replayed, where the game has
    // rewritten it since (vk_memory.cpp, "texture storage in the capture"))
    if (p && avail >= n) return gpu < (1ull << 40) ? memory_as_submitted(gpu, p, n, scratch) : p;
    if (n >= (32u << 20)) {   // (a big sparse texture's pages, gathered on several threads: the course maps' 349 MB)
        scratch.resize(n);
        const uint32_t nt = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 6u);
        const uint64_t per = ((n + nt - 1) / nt + 0xFFFF) & ~0xFFFFull;
        std::vector<std::thread> pool;
        auto part = [&](uint32_t t) {
            const uint64_t a = (uint64_t)t * per, b = std::min(n, a + per);
            for (uint64_t at = a; at < b; at += 0x10000)
                if (!host->gpu_read(gpu + at, scratch.data() + at, std::min<uint64_t>(0x10000, b - at)))
                    std::memset(scratch.data() + at, 0, std::min<uint64_t>(0x10000, b - at));
        };
        for (uint32_t t = 1; t < nt; t++) pool.emplace_back(part, t);
        part(0);
        for (std::thread& t : pool) t.join();
        return scratch.data();
    }
    scratch.assign(n, 0);
    if (!host->gpu_read(gpu, scratch.data(), n)) {
        for (uint64_t at = 0; at < n; at += 0x10000) host->gpu_read(gpu + at, scratch.data() + at, std::min<uint64_t>(0x10000, n - at));
    }
    return scratch.data();
}

void widen_rows(uint8_t* dst, const uint8_t* src, size_t texels, int from, int to) {
    const int comp = from / 3;
    for (size_t i = 0; i < texels; i++) {
        std::memcpy(dst + i * to, src + i * from, from);
        uint8_t* a = dst + i * to + from;
        if (comp == 1) a[0] = 0xFF;
        else if (comp == 2) a[0] = 0x00, a[1] = 0x3C;   // (half 1.0; UNORM16 would want 0xFFFF: close enough for alpha)
        else { const float one = 1.0f; std::memcpy(a, &one, 4); }
    }
}

/// Byte ranges of a texture's storage, from its start (what the CPU wrote since its last upload)
using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;
bool overlaps(const Ranges* dirty, uint64_t a, uint64_t b) {
    if (!dirty) return true;
    for (const auto& r : *dirty)
        if (r.first < b && a < r.second) return true;
    return false;
}

/// The view of one level the ASTC decoder writes: every layer, or one (layer)
VkImageView astc_level_view(Texture* tex, uint32_t level, uint32_t layer) {
    if (layer == ~0u) return astc_target_view(tex, level);
    const uint64_t key = mix(mix(0xA57D, level), layer);
    auto it = tex->views.find(key);
    if (it != tex->views.end()) return it->second;
    const VkImageView v = make_view(tex, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                                    level, 1, layer, 1, {}, VK_IMAGE_USAGE_STORAGE_BIT);
    tex->views[key] = v;
    return v;
}

/// ASTC decoded on the GPU (Eden's decoder): the layers dirty overlaps (all of them without dirty), each layer's
/// levels from the first one the image keeps (a texture that leaves out its top levels stages only the tail of
/// every layer's chain: Eden's AssembleInto does the same)
bool upload_astc_gpu(Texture& tex, uint64_t total, const Ranges* dirty) {
    if (tex.type != VK_IMAGE_TYPE_2D || tex.samples != VK_SAMPLE_COUNT_1_BIT || !astc_ready()) return false;
    const uint64_t layer_size = tex.layers > 1 ? tex.L.layer_size : std::max<uint64_t>(tex.L.layer_size, total);
    const uint64_t tail0 = level_geo(tex, 0).offset;
    if (!layer_size || tail0 >= layer_size || (tail0 & 15) || (layer_size & 15)) return false;
    const uint64_t tail = layer_size - tail0;
    std::vector<uint32_t> layers;
    for (uint32_t layer = 0; layer < tex.layers; layer++)
        if (overlaps(dirty, (uint64_t)layer * layer_size + tail0, (uint64_t)(layer + 1) * layer_size)) layers.push_back(layer);
    if (layers.empty()) return true;
    const bool all = layers.size() == tex.layers;
    // (relink) The decoder reads the storage where it is, in its imported pool, as the GPU unswizzle does: the copy into
    // staging was most of a scene change's replay time on the way to Saria (548 textures, 190 MB in one frame: 99 ms).
    // Only when every layer's whole chain lies in the storage (the decoder must not read past the pool) and no shadow
    // keeps the storage as it was at its submit. RX_VK_ASTC_STAGE=1: staged as before. A source is (buffer, offset of
    // layer 0's first kept level, stride between layers); `slot` is a layer's index in the source.
    VkBuffer src_buf = VK_NULL_HANDLE;
    uint64_t src_base = 0, src_stride = tail, src_size = 0;
    bool direct = false;
    {
        static const bool stage = getenv("RX_VK_ASTC_STAGE") != nullptr;
        const uint64_t a = std::max<uint64_t>(dev.props.limits.minStorageBufferOffsetAlignment, 4);
        if (!stage && tex.gpu < (1ull << 40) && (uint64_t)tex.layers * layer_size <= total && !memory_has_shadow(tex.gpu, total)) {
            const BufferRef b = gpu_buffer(tex.gpu, total);
            if (b && !((b.offset + tail0) % a)) {
                direct = true;
                src_buf = b.buffer, src_base = b.offset + tail0, src_stride = layer_size, src_size = total - tail0;
            }
        }
    }
    if (!direct) {
        const Staging s = staging(tail * layers.size(), std::max<uint64_t>(256, dev.props.limits.minStorageBufferOffsetAlignment));
        if (!s.buffer) return false;
        std::vector<uint8_t> scratch;
        for (size_t k = 0; k < layers.size(); k++) {
            const uint64_t at = (uint64_t)layers[k] * layer_size + tail0;
            if (at >= total) continue;
            const uint64_t n = std::min(tail, total - at);
            std::memcpy(s.data + k * tail, guest_bytes(tex.gpu + at, n, scratch), n);
        }
        src_buf = s.buffer, src_base = s.offset, src_stride = tail, src_size = tail * layers.size();
    }
    // (the offset of layers[k] in the source)
    auto slot_of = [&](size_t k) -> uint64_t { return direct ? (uint64_t)layers[k] * src_stride : (uint64_t)k * src_stride; };
    st_bytes += (int64_t)(tail * layers.size());
    if (direct) st_astc_direct++;
    if ((st_astc + 1) % 2000 == 0)
        logf("vk: ASTC decodes: %lld, %lld of them read in place in their pool", (long long)(st_astc + 1), (long long)st_astc_direct);
    VkCommandBuffer cmd = upload_cmd();
    // (relink, RX_VK_PASS_TIMING: what a texture's decode costs the GPU; items: its layers, bytes: its ASTC data)
    GprofSpan gp(cmd, tex.bc ? "astc>bc3 a texture decoded and re-encoded" : "astc a texture decoded");
    gp.items = (int)layers.size(), gp.bytes = tail * layers.size();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_pipe);
    const uint64_t align = std::max<uint64_t>(dev.props.limits.minStorageBufferOffsetAlignment, 4);
    if (tex.bc) {   // (decoded into the scratch a run of consecutive layers at a time, re-encoded, copied in)
        if (!bc_scratch_layout(cmd, tex.bc_resized)) return false;
        for (uint32_t level = 0; level < tex.levels; level++) {
            const LevelGeo g = level_geo(tex, level);
            const uint64_t off = g.offset - tail0;
            if (g.offset < tail0 || off >= tail || (off % align)) continue;
            const uint32_t iw = std::max(1u, tex.width >> level), ih = std::max(1u, tex.height >> level);
            // (relink-amd: a resized BC3 image: the level decodes at the game's size, g.w x g.h, and is encoded at iw x ih)
            AstcPush pc{};
            pc.block_dims[0] = (uint32_t)tex.block_w, pc.block_dims[1] = (uint32_t)tex.block_h;
            pc.layer_stride = (uint32_t)src_stride;
            const uint32_t gobs_x = (g.tw * 16 + 63) >> 6;
            pc.x_shift = 9 + g.tile_h + g.tile_d;
            pc.block_size = gobs_x << pc.x_shift;
            pc.block_height = g.tile_h;
            pc.block_height_mask = (1u << g.tile_h) - 1;
            pc.native_tiling = 1;
            for (size_t k0 = 0; k0 < layers.size();) {
                size_t k1 = k0 + 1;
                // (one layer a run: with runs of up to kBcLayers, an array's layers past the run's first came out wrong in the
                // smaller levels, and Hyrule Field's ground, which samples the terrain's material arrays (1365 x 1365 x 90, ASTC
                // 8x8) at those levels from a distance, had its tiles outlined in dark lines (RX 6600: none with one layer a run,
                // nor with the arrays kept as RGBA8). RX_VK_BC_LAYERS=<n>: up to n a run)
                static const uint32_t big_run = bc_layers();
                // (0.7.9.4: a level of 1024 and less goes 4 layers a run through the small scratch, bc_small)
                const bool small = bc_small_view && !tex.bc_resized && g.w <= kBcSmallDim && g.h <= kBcSmallDim;
                const uint32_t run = small ? kBcSmallLayers : big_run;
                while (k1 < layers.size() && k1 - k0 < run && layers[k1] == layers[k1 - 1] + 1) k1++;
                const uint32_t n = (uint32_t)(k1 - k0);
                if (bc_small_view) {   // (0.7.9.4: two images over one memory: the one used now starts from UNDEFINED, as Vulkan asks
                    // of an alias after the other was written; its old contents are not wanted, the run overwrites what it reads)
                    VkImageMemoryBarrier2 ab{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                    ab.srcStageMask = ab.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                    ab.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                    ab.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                    ab.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, ab.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                    ab.srcQueueFamilyIndex = ab.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    ab.image = small ? bc_small : bc_scratch;
                    ab.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, small ? kBcSmallLayers : bc_layers()};
                    VkDependencyInfo adi{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                    adi.imageMemoryBarrierCount = 1, adi.pImageMemoryBarriers = &ab;
                    vkCmdPipelineBarrier2(cmd, &adi);
                }
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_pipe);
                const uint64_t from = slot_of(k0) + off;
                VkDescriptorBufferInfo bi{src_buf, src_base + from, src_size - from};
                VkDescriptorImageInfo ii{VK_NULL_HANDLE, small ? bc_small_view : bc_scratch_view, VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
                w[0].dstBinding = 0, w[0].descriptorCount = 1, w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                w[0].pBufferInfo = &bi;
                w[1].dstBinding = 1, w[1].descriptorCount = 1, w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                w[1].pImageInfo = &ii;
                vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_layout, 0, 2, w);
                vkCmdPushConstants(cmd, astc_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
                checkpoint_note(cmd, tex.gpu, 'A', "#%u %ux%u x%u levels %u NVN %#x blocks %dx%d: level %u (%ux%u) layers %u+%u, %s, as BC3%s",
                                tex.id, tex.width, tex.height, tex.layers, tex.levels, tex.nvn_format, (int)tex.block_w, (int)tex.block_h, level,
                                g.w, g.h, layers[k0], n, direct ? "read in its pool" : "staged", tex.bc_resized ? " resized" : "");
                vkCmdDispatch(cmd, (g.tw + 7) / 8, (g.th + 7) / 8, n);
                if (tex.bc_resized)
                    bc_encode_resized(cmd, g.w, g.h, iw, ih, n, tex, level, layers[k0]);
                else
                    bc_encode_into(cmd, iw, ih, n, tex, level, layers[k0], 0, 0, small ? bc_small_view : VK_NULL_HANDLE);
                k0 = k1;
            }
        }
        checkpoint_note(cmd, tex.gpu, 'Z', "#%u (ASTC as BC3)", tex.id);
        st_astc++;
        return true;
    }
    for (uint32_t level = 0; level < tex.levels; level++) {
        const LevelGeo g = level_geo(tex, level);
        const uint64_t off = g.offset - tail0;
        if (g.offset < tail0 || off >= tail || (off % align)) continue;
        AstcPush pc{};
        pc.block_dims[0] = (uint32_t)tex.block_w, pc.block_dims[1] = (uint32_t)tex.block_h;
        pc.layer_stride = (uint32_t)src_stride;
        const uint32_t gobs_x = (g.tw * 16 + 63) >> 6;
        pc.x_shift = 9 + g.tile_h + g.tile_d;
        pc.block_size = gobs_x << pc.x_shift;
        pc.block_height = g.tile_h;
        pc.block_height_mask = (1u << g.tile_h) - 1;
        pc.native_tiling = 1;
        for (size_t k = 0; k < (all ? 1 : layers.size()); k++) {
            const VkImageView view = astc_level_view(&tex, level, all ? ~0u : layers[k]);
            if (!view) return false;
            const uint64_t from = (all ? 0 : slot_of(k)) + off;
            VkDescriptorBufferInfo bi{src_buf, src_base + from, src_size - from};
            VkDescriptorImageInfo ii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
            w[0].dstBinding = 0, w[0].descriptorCount = 1, w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w[0].pBufferInfo = &bi;
            w[1].dstBinding = 1, w[1].descriptorCount = 1, w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w[1].pImageInfo = &ii;
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, astc_layout, 0, 2, w);
            vkCmdPushConstants(cmd, astc_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
            checkpoint_note(cmd, tex.gpu, 'A', "#%u %ux%u x%u levels %u NVN %#x blocks %dx%d: level %u (%ux%u) layers %u+%u, %s, as RGBA8",
                            tex.id, tex.width, tex.height, tex.layers, tex.levels, tex.nvn_format, (int)tex.block_w, (int)tex.block_h, level,
                            g.w, g.h, all ? 0u : layers[k], all ? tex.layers : 1u, direct ? "read in its pool" : "staged");
            vkCmdDispatch(cmd, (g.tw + 7) / 8, (g.th + 7) / 8, all ? tex.layers : 1);
        }
    }
    checkpoint_note(cmd, tex.gpu, 'Z', "#%u (ASTC as RGBA8)", tex.id);
    st_astc++;
    return true;
}

// ---- big block-linear textures unswizzled on the GPU (Eden's block_linear_unswizzle_2d.comp, GPL, with the Switch
// 2 tiling): the shader reads the storage where it is, in its imported pool, and writes the image. The course maps
// the title loads at each scene change (six of 349 MB) were copied into staging and unswizzled on the CPU: ~200 ms
// of the replay thread. RX_VK_GPU_UNSWIZZLE=0: on the CPU. ----
struct UnswizzlePush {
    uint32_t origin[3], pad0;
    int32_t destination[3];
    uint32_t bytes_per_block_log2, layer_stride, block_size, x_shift, block_height, block_height_mask, native_tiling;
};
VkDescriptorSetLayout unsw_set = VK_NULL_HANDLE;
VkPipelineLayout unsw_layout = VK_NULL_HANDLE;
VkPipeline unsw_pipe = VK_NULL_HANDLE;
bool unswizzle_ready() {
    static int state = 0;
    if (state) return state > 0;
    state = -1;
    if (!dev.push_descriptor || !vkCmdPushDescriptorSetKHR) return false;
    if (getenv("RX_VK_GPU_UNSWIZZLE") ? !atoi(getenv("RX_VK_GPU_UNSWIZZLE")) : amd_igpu()) {   // (igpu-fix: amd_igpu above)
        static bool told;
        if (!told && !getenv("RX_VK_GPU_UNSWIZZLE"))
            told = true, logf("vk: an AMD integrated GPU: big textures unswizzled on the CPU (RX_VK_GPU_UNSWIZZLE=1: on the GPU)");
        return false;
    }
    const VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    li.bindingCount = 2;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev.device, &li, nullptr, &unsw_set) != VK_SUCCESS) return false;
    const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(UnswizzlePush)};
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &unsw_set;
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(dev.device, &pi, nullptr, &unsw_layout) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof BLOCK_LINEAR_UNSWIZZLE_2D_COMP_SPV;
    mi.pCode = BLOCK_LINEAR_UNSWIZZLE_2D_COMP_SPV;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev.device, &mi, nullptr, &m) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.layout = unsw_layout;
    const VkResult r = vkCreateComputePipelines(dev.device, VK_NULL_HANDLE, 1, &ci, nullptr, &unsw_pipe);
    vkDestroyShaderModule(dev.device, m, nullptr);
    if (r != VK_SUCCESS) return false;
    state = 1;
    logf("vk: big block-linear textures are unswizzled on the GPU from their pools (RX_VK_GPU_UNSWIZZLE=0: the CPU)");
    return true;
}

/// The whole texture (every level and layer dirty overlaps) unswizzled on the GPU; false: not a texture for it
bool upload_unswizzle_gpu(Texture& tex, uint64_t total, const Ranges* dirty) {
    if (tex.type != VK_IMAGE_TYPE_2D || tex.astc || tex.bc || !(tex.usage & VK_IMAGE_USAGE_STORAGE_BIT) ||
        is_bc(tex.format) || is_astc(tex.format) || is_depth_format(tex.format) || nvn_tex_is_linear(&tex.d))
        return false;
    if (total < (8u << 20) || tex.block_w != 1 || tex.block_h != 1) return false;
    int widen_from = 0;
    widened(tex.d.format ? vk_format(tex.nvn_format).format : tex.format, &widen_from);
    if (widen_from) return false;
    VkFormat vf;
    switch (tex.bpb) {
    case 1: vf = VK_FORMAT_R8_UINT; break;
    case 2: vf = VK_FORMAT_R16_UINT; break;
    case 4: vf = VK_FORMAT_R32_UINT; break;
    case 8: vf = VK_FORMAT_R32G32_UINT; break;
    case 16: vf = VK_FORMAT_R32G32B32A32_UINT; break;
    default: return false;
    }
    if (!unswizzle_ready()) return false;
    const BufferRef src = gpu_buffer(tex.gpu, total);
    const uint64_t align = std::max<uint64_t>(dev.props.limits.minStorageBufferOffsetAlignment, 16);
    if (!src || (src.offset % align)) return false;
    for (uint32_t level = 0; level < tex.levels; level++) {   // (every level must be possible before any is done)
        const LevelGeo g = level_geo(tex, level);
        if (g.td != 1 || g.tile_d || (g.offset % align) || g.offset >= total) return false;
        // (the shader reads whole GOB-block rows: a level whose last one runs past the storage, which the CPU path
        // reads from a zero-padded copy, would read past the pool and fault the device)
        if (g.offset + (uint64_t)(tex.layers - 1) * tex.L.layer_size + g.swizzled > total) return false;
    }
    VkCommandBuffer cmd = upload_cmd();
    GprofSpan gp(cmd, "unswizzle a texture unswizzled from its pool");   // (relink, RX_VK_PASS_TIMING)
    gp.bytes = total;
    full_barrier(cmd);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, unsw_pipe);
    for (uint32_t level = 0; level < tex.levels; level++) {
        const LevelGeo g = level_geo(tex, level);
        bool any = false;
        for (uint32_t layer = 0; layer < tex.layers && !any; layer++)
            any = overlaps(dirty, g.offset + (uint64_t)layer * tex.L.layer_size,
                           g.offset + (uint64_t)layer * tex.L.layer_size + g.swizzled);
        if (!any) continue;
        const uint64_t key = mix(0x5B1Cu, mix(level, (uint64_t)vf));
        VkImageView view;
        if (auto it = tex.views.find(key); it != tex.views.end()) view = it->second;
        else view = tex.views[key] = make_view(&tex, VK_IMAGE_VIEW_TYPE_2D_ARRAY, vf, VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0,
                                               tex.layers, {}, VK_IMAGE_USAGE_STORAGE_BIT);
        if (!view) return false;
        UnswizzlePush pc{};
        pc.bytes_per_block_log2 = (uint32_t)std::countr_zero((uint32_t)tex.bpb);
        pc.layer_stride = (uint32_t)tex.L.layer_size;
        const uint32_t gobs_x = (uint32_t)(((uint64_t)g.tw * tex.bpb + 63) >> 6);
        pc.x_shift = 9 + g.tile_h;
        pc.block_size = gobs_x << pc.x_shift;
        pc.block_height = g.tile_h;
        pc.block_height_mask = (1u << g.tile_h) - 1;
        pc.native_tiling = 1;
        VkDescriptorBufferInfo bi{src.buffer, src.offset + g.offset, total - g.offset};
        VkDescriptorImageInfo ii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        w[0].dstBinding = 0, w[0].descriptorCount = 1, w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[0].pBufferInfo = &bi;
        w[1].dstBinding = 1, w[1].descriptorCount = 1, w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[1].pImageInfo = &ii;
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, unsw_layout, 0, 2, w);
        vkCmdPushConstants(cmd, unsw_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
        checkpoint_mark(cmd, tex.gpu, 'g');
        vkCmdDispatch(cmd, (g.tw + 31) / 32, (g.th + 31) / 32, tex.layers);
        st_bytes += (int64_t)g.swizzled * tex.layers;
    }
    full_barrier(cmd);
    descriptors_disturbed();
    return true;
}

/// The texture from guest memory into its image: all of it, or (dirty) the layers, levels and block rows the CPU
/// wrote. Block-linear levels are rows of blocks a GOB-block high, each self-contained: a written page re-uploads
/// the block rows it falls in.
uint64_t st_made;          // (textures made)
int64_t st_unswizzle_bytes, st_unswizzle_ns;   // (the CPU's unswizzling)
std::map<uint64_t, std::pair<uint64_t, uint32_t>> gpu_owned;   // GPU address -> (end, memory generation then)
thread_local uint64_t tl_watch_prog;
/// (RX_VK_VERIFY_DIM=WxH: the guest memory of textures that size, hashed when uploaded and every 300 frames: a change
/// the write tracking did not report is logged as a missed write)
std::pair<uint32_t, uint32_t> verify_dim() {
    static const std::pair<uint32_t, uint32_t> d = [] {
        unsigned w = 0, h = 0;
        if (const char* e = getenv("RX_VK_VERIFY_DIM")) sscanf(e, "%ux%u", &w, &h);
        return std::pair<uint32_t, uint32_t>{w, h};
    }();
    return d;
}
std::unordered_map<uint32_t, std::vector<uint8_t>> verify_snap;   // (each verified texture's memory when uploaded)
uint64_t guest_hash(const Texture& tex, bool snapshot = false) {
    std::vector<uint8_t> b(tex.guest_size);
    if (!host->gpu_read(tex.gpu, b.data(), b.size())) return 0;
    uint64_t h = 1469598103934665603ull;
    for (uint8_t c : b) h = (h ^ c) * 1099511628211ull;
    if (snapshot) verify_snap[tex.id] = std::move(b);
    return h;
}
/// (a missed write: which 4 KB pages changed since the upload, and the CPU's next writes to them watched)
void verify_report(const Texture& tex) {
    const auto it = verify_snap.find(tex.id);
    if (it == verify_snap.end()) return;
    std::vector<uint8_t> now(tex.guest_size);
    if (!host->gpu_read(tex.gpu, now.data(), now.size())) return;
    std::string runs;
    int nruns = 0, watched = 0;
    uint64_t changed = 0;
    for (uint64_t off = 0; off < tex.guest_size; off += 4096) {
        const uint64_t n = std::min<uint64_t>(4096, tex.guest_size - off);
        if (!std::memcmp(now.data() + off, it->second.data() + off, n)) continue;
        changed++;
        if (nruns < 12) {
            char b[48];
            snprintf(b, sizeof b, " +%#llx", (unsigned long long)off);
            runs += b, nruns++;
        }
        static int watches;
        if (host->watch_guest_writes && watches < 4 && watched < 2) {
            const uint64_t g = host->gpu_guest(tex.gpu + off);
            if (g) host->watch_guest_writes(g, 4096), watches++, watched++;
        }
    }
    logf("vk: verify: texture %#llx: %llu pages changed since the upload:%s%s", (unsigned long long)tex.gpu,
         (unsigned long long)changed, runs.c_str(), watched ? " (the next CPU writes to two of them watched)" : "");
    {   // (the first changed page as the write tracking has it: ever written, written since the upload, and when)
        for (uint64_t off = 0; off < tex.guest_size; off += 4096) {
            const uint64_t n = std::min<uint64_t>(4096, tex.guest_size - off);
            if (!std::memcmp(now.data() + off, it->second.data() + off, n)) continue;
            const uint64_t g = host->gpu_guest(tex.gpu + off);
            std::vector<std::pair<uint64_t, uint64_t>> ever, since;
            memory_written_runs(g, 4096, 0, ever);
            memory_written_runs(g, 4096, tex.upload_gen, since);
            logf("vk: verify: its page +%#llx (guest %#llx): stamped ever %d, since the upload (gen %u) %d; generation now %u",
                 (unsigned long long)off, (unsigned long long)g, (int)!ever.empty(), tex.upload_gen, (int)!since.empty(),
                 memory_generation());
            break;
        }
    }
    it->second = std::move(now);
}   // (the draw or dispatch the replay is at, for watch_tex)
/// (RX_VK_WATCH_TEX=addr[,addr...]: what happens to the textures over those GPU addresses, 600 lines)
void watch_tex(const Texture* tex, const char* what) {
    static std::vector<uint64_t> addrs = [] {
        std::vector<uint64_t> v;
        if (const char* e = getenv("RX_VK_WATCH_TEX"))
            for (const char* p = e; *p;) {
                char* end;
                const uint64_t a = strtoull(p, &end, 16);
                if (end == p) break;
                v.push_back(a);
                p = *end ? end + 1 : end;
            }
        return v;
    }();
    static const std::pair<uint32_t, uint32_t> dim = [] {
        unsigned w = 0, h = 0;
        if (const char* e = getenv("RX_VK_WATCH_DIM")) sscanf(e, "%ux%u", &w, &h);
        return std::pair<uint32_t, uint32_t>{w, h};
    }();
    static const std::pair<uint64_t, uint64_t> range = [] {   // (RX_VK_WATCH_RANGE=<lo>:<hi>: textures overlapping it)
        unsigned long long a = 0, b = 0;
        if (const char* e = getenv("RX_VK_WATCH_RANGE")) sscanf(e, "%llx:%llx", &a, &b);
        return std::pair<uint64_t, uint64_t>{a, b};
    }();
    if (tex && range.second && tex->gpu < range.second && tex->gpu + std::max<uint64_t>(tex->guest_size, 1) > range.first) {
        static int rlogged;
        if (rlogged++ < 600)
            logf("vk: watch range frame %llu prog %016llx %s #%u %#llx %ux%ux%u x%u levels %u NVN %#x target %d size %llu%s%s",
                 (unsigned long long)frame_no, (unsigned long long)tl_watch_prog, what, tex->id, (unsigned long long)tex->gpu,
                 tex->width, tex->height, tex->depth, tex->layers, tex->levels, tex->nvn_format, tex->d.target,
                 (unsigned long long)tex->guest_size, tex->gpu_written ? " rendered" : "", tex->uploaded ? " uploaded" : "");
    }
    if ((addrs.empty() && !dim.first) || !tex) return;
    {   // (RX_VK_DUMP_ON_WATCH=<frames>: a watched texture made after boot dumps the frames after it, once)
        static const int on_watch = getenv("RX_VK_DUMP_ON_WATCH") ? atoi(getenv("RX_VK_DUMP_ON_WATCH")) : 0;
        static bool requested = false;
        if (on_watch && !requested && frame_no > 1000 && !strcmp(what, "made")) {
            for (const uint64_t a : addrs)
                if (a == tex->gpu) {
                    requested = true;
                    dump_request((int64_t)frame_no + 1, on_watch);
                    logf("vk: watch: texture %#llx made at frame %llu: the next %d frames dumped", (unsigned long long)a,
                         (unsigned long long)frame_no, on_watch);
                }
        }
    }
    static int logged;
    static std::unordered_map<uint32_t, uint64_t> told;   // (a texture's events once a frame)
    const bool by_dim = dim.first && tex->width == dim.first && tex->height == dim.second;
    if (by_dim && !strcmp(what, "written")) {   // ("written" once a frame; the rest each time)
        uint64_t& f = told[tex->id];
        if (f == frame_no || logged >= 20000) return;
        f = frame_no;
    }
    const uint64_t hi = tex->gpu + std::max<uint64_t>(tex->guest_size, 1);
    for (const uint64_t a : by_dim ? std::vector<uint64_t>{tex->gpu} : addrs) {
        if (a < tex->gpu || a >= hi || logged >= (by_dim ? 20000 : 600)) continue;
        logged++;
        logf("vk: watch tex frame %llu prog %016llx %s #%u %#llx %ux%ux%u x%u levels %u NVN %#x layout %#x class %#x target %d "
             "size %llu%s%s", (unsigned long long)frame_no, (unsigned long long)tl_watch_prog, what, tex->id, (unsigned long long)tex->gpu, tex->width,
             tex->height, tex->depth, tex->layers, tex->levels, tex->nvn_format, tex->key_layout, tex->key_cls,
             tex->d.target, (unsigned long long)tex->guest_size, tex->gpu_written ? " rendered" : "",
             tex->uploaded ? " uploaded" : "");
        return;
    }
}
/// Whether [gpu, gpu + n) is storage the GPU's images rendered last (covered by ranges render targets took), and the
/// generation from which the CPU's writes would count (0: not the GPU's)
/// (relink, issue 10) The targets' ranges may overlap one another: what they cover is measured as a union, a byte counted once.
/// Added up range by range, an overlap counted twice could make up for a hole no target ever drew into, and the texture over
/// that hole was taken for the GPU's and never uploaded.
uint32_t gpu_owned_since(uint64_t gpu, uint64_t n) {
    const uint64_t lo = gpu, hi = gpu + n;
    uint64_t covered = 0, done_to = lo;   // (done_to: the bytes below it are counted; the map is in address order)
    uint32_t since = UINT32_MAX;
    auto it = gpu_owned.upper_bound(lo);
    if (it != gpu_owned.begin()) --it;
    for (; it != gpu_owned.end() && it->first < hi; ++it) {
        const uint64_t from = std::max({it->first, lo, done_to}), to = std::min(it->second.first, hi);
        if (it->second.first > lo && it->first < hi) since = std::min(since, it->second.second);
        if (to <= from) continue;
        covered += to - from;
        done_to = to;
    }
    return covered >= n && since != UINT32_MAX ? std::max(since, 1u) : 0;
}
/// (relink, issue 10) Whether the GPU can draw into a texture's format at all. A block-compressed one (BC, ETC, ASTC, and the
/// ASTC textures kept decoded or re-encoded) cannot be a render target, so storage targets used before tells nothing about it:
/// its texels are the game's, in memory. Taken for the GPU's, such a texture was left empty: the Kokiri Emerald drawn as its
/// sparkles alone, enemies without their texture on first sight.
static bool drawable_format(const Texture& t) {
    if (t.astc || t.bc) return false;
    const int f = (int)t.format;
    const bool block = (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) ||
                       (f >= VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK && f <= VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK);
    return !block;
}

/// (relink) A big texture whose whole storage is zero: the image cleared to zero on the GPU, not unswizzled on
/// the CPU. All-zero bits are 0 in every format this path takes (not ASTC or BC, not one widened on the way), so the clear is what
/// the unswizzle would have made. The game's shadow map (12288 x 12288 D16, 288 MB, its storage fresh and zero) took 73 ms of the
/// replay thread at a scene change; the check reads the storage once, on several threads, and stops at the first byte that is not 0.
/// RX_VK_ZERO_UPLOAD=0: off
bool upload_all_zero(Texture& tex, uint64_t total, const Ranges* dirty, bool widened_format) {
    static const bool off = getenv("RX_VK_ZERO_UPLOAD") && atoi(getenv("RX_VK_ZERO_UPLOAD")) == 0;
    if (off || total < (32ull << 20) || tex.astc || tex.bc || tex.sparse || widened_format || !tex.image ||
        tex.type == VK_IMAGE_TYPE_3D || is_bc(tex.format) || is_astc(tex.format))
        return false;
    if (dirty) {   // (only an upload of the whole storage: a part of it says nothing of the rest)
        uint64_t covered = 0;
        for (const auto& r : *dirty) covered += std::min(r.second, total) - std::min(r.first, total);
        if (covered < total) return false;
    }
    // (live memory, as the GPU unswizzle reads it: not a storage the capture kept as it was at its submit, which the CPU path reads)
    if (tex.gpu >= (1ull << 40) || memory_has_shadow(tex.gpu, total)) return false;
    uint64_t avail = 0;
    const uint8_t* p = host->gpu_ptr(tex.gpu, &avail);
    if (!p || avail < total) return false;
    const auto t0 = std::chrono::steady_clock::now();
    std::atomic<bool> found{false};
    const uint32_t nthreads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
    const uint64_t per = ((total / nthreads) + 4095) & ~4095ull;
    auto part = [&](uint32_t t) {
        const uint64_t a = std::min<uint64_t>(total, (uint64_t)t * per), b = std::min<uint64_t>(total, a + per);
        for (uint64_t at = a; at < b && !found.load(std::memory_order_relaxed); at += 65536) {
            const uint64_t end = std::min<uint64_t>(b, at + 65536);
            uint64_t acc = 0;
            uint64_t k = at;
            for (; k + 8 <= end; k += 8) {
                uint64_t w;
                std::memcpy(&w, p + k, 8);
                acc |= w;
            }
            for (; k < end; k++) acc |= p[k];
            if (acc) found.store(true, std::memory_order_relaxed);
        }
    };
    if (nthreads > 1) {
        std::vector<std::thread> th;
        for (uint32_t t = 1; t < nthreads; t++) th.emplace_back(part, t);
        part(0);
        for (auto& x : th) x.join();
    } else {
        part(0);
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    static std::atomic<int> told{0};
    if (found.load()) {
        if (told.fetch_add(1) < 4)
            logf("vk: upload: %ux%u NVN %#x (%llu MB) is not all zero (checked in %.1f ms): unswizzled as before", tex.width,
                 tex.height, tex.nvn_format, (unsigned long long)(total >> 20), ms);
        return false;
    }
    texture_resident_flush(&tex);
    checkpoint_mark(upload_cmd(), tex.gpu, 'u');
    const VkImageSubresourceRange range{tex.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (tex.aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        const VkClearDepthStencilValue z{0.0f, 0};
        vkCmdClearDepthStencilImage(upload_cmd(), tex.image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &range);
    } else {
        const VkClearColorValue z{};
        vkCmdClearColorImage(upload_cmd(), tex.image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &range);
    }
    if (told.fetch_add(1) < 4)
        logf("vk: upload: %ux%u NVN %#x (%llu MB) is all zero: cleared on the GPU (checked in %.1f ms)", tex.width, tex.height,
             tex.nvn_format, (unsigned long long)(total >> 20), ms);
    return true;
}

// ---- (igpu-fix) big ASTC textures decoded and encoded in the background ----
// On a CPU that decodes the ASTC (astc_on_cpu: AMD integrated GPUs), a scene change's big textures held the replay for a
// second or more each (Hyrule Field's terrain arrays, 1365 x 1365 x 90: 0.8 s of decode and BC3 encode), the game's
// picture frozen meanwhile and its HUD drawn from records the game had moved on from (the minimap drawn as a heart for a
// frame). Such a texture's blocks are now read and unswizzled where it is uploaded (guest memory as it is then), its image
// filled with grey, and the decode and the BC3 encode done by a thread of their own; a later recording copies the texels in
// (texture_async_install, as a recording begins). Until then the texture samples as opaque grey, a texture popping
// in rather than the game stopping. A texture let go or uploaded again meanwhile cancels its job.
// RX_VK_ASTC_ASYNC=0: as before, on the replay thread; RX_VK_ASTC_ASYNC_MIN_K=<thousands of texels> (default 1024): the
// smallest texture, in texels over its levels and layers, decoded in the background
}  // namespace (igpu-fix: the background job's types are the namespace's own, as Texture names AsyncTex)
// (relink, 0.7.9.4) The texture decoders' two compute pipelines made at the start, before the game, on a GPU that does not
// sample ASTC, instead of at the first ASTC texture's upload, on the presenting thread in the title's first seconds (a cold
// driver cache builds them there). RX_VK_TEX_PIPES_LATE=1: at the first upload, as before
void texture_pipelines_ahead() {
    if (getenv("RX_VK_TEX_PIPES_LATE")) return;
    VkFormatProperties p{};
    vkGetPhysicalDeviceFormatProperties(dev.physical, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, &p);
    if (p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) return;   // (sampled as they are)
    const auto t0 = std::chrono::steady_clock::now();
    const bool astc = astc_ready(), bc = astc && bc_ready();
    logf("vk: texture decoders made before the game (ASTC %d, BC3 %d) in %.1f ms", (int)astc, (int)bc,
         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}
struct AsyncPart {
    uint32_t level = 0, layer = 0, w = 0, h = 0;
    std::vector<uint8_t> blocks;   // (the ASTC blocks, unswizzled)
    uint64_t out_off = 0, out_bytes = 0;
};
struct AsyncTex {
    Texture* tex = nullptr;
    uint32_t id = 0;
    bool bc = false;
    uint32_t bw = 0, bh = 0;
    std::vector<AsyncPart> parts;
    std::vector<uint8_t> out;
    std::atomic<bool> done{false}, cancelled{false};
    std::chrono::steady_clock::time_point queued;
};
namespace {
bool async_on() {
    static const bool on = !getenv("RX_VK_ASTC_ASYNC") || atoi(getenv("RX_VK_ASTC_ASYNC")) != 0;
    return on;
}
std::mutex async_mu;
std::condition_variable async_cv;
std::deque<std::shared_ptr<AsyncTex>> async_queue;   // (for the loader thread)
std::vector<std::shared_ptr<AsyncTex>> async_pending; // (the replay's: queued or done, not yet copied in)
std::atomic<int64_t> st_async_jobs{0}, st_async_installed{0}, st_async_cancelled{0}, st_async_ns{0}, st_async_wait_ns{0};
void async_loader() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // (as the pool's: TexturePool::run)
#endif
    for (;;) {
        std::shared_ptr<AsyncTex> j;
        {
            std::unique_lock lk(async_mu);
            async_cv.wait(lk, [] { return !async_queue.empty(); });
            j = std::move(async_queue.front());
            async_queue.pop_front();
        }
        if (j->cancelled.load(std::memory_order_acquire)) {
            j->done.store(true, std::memory_order_release);
            continue;
        }
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<uint8_t> rgba;
        for (AsyncPart& p : j->parts) {
            if (j->cancelled.load(std::memory_order_relaxed)) break;
            uint8_t* out = j->out.data() + p.out_off;
            if (j->bc) {
                rgba.resize((size_t)p.w * p.h * 4);
                astc_decode_cpu(p.blocks.data(), p.blocks.size(), p.w, p.h, 1, j->bw, j->bh, rgba.data());
                astc_bc3_cpu(rgba.data(), p.w, p.h, 1, out, astc_cpu_threads());
            } else {
                astc_decode_cpu(p.blocks.data(), p.blocks.size(), p.w, p.h, 1, j->bw, j->bh, out);
            }
            std::vector<uint8_t>().swap(p.blocks);
        }
        st_async_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        st_async_wait_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(t0 - j->queued).count();
        j->done.store(true, std::memory_order_release);
    }
}
VkBuffer async_fill[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};   // ([0] RGBA8 texels, [1] BC3 blocks: an opaque mid grey)
constexpr uint64_t kAsyncZero = 16ull << 20;
std::mutex async_pending_mu;   // (async_pending: the parallel replay's segments upload too)
/// (the replay thread, from upload) true: the texture's decode was handed to the loader; false: decode it here
bool upload_astc_async(Texture& tex, uint64_t total, const Ranges* dirty) {
    if (!async_on() || !tex.astc || !astc_on_cpu() || tex.sparse || tex.type != VK_IMAGE_TYPE_2D || tex.skip ||
        nvn_tex_is_linear(&tex.d) || (tex.bc && !astc_cpu_bc()) || tex.bpb != 16)
        return false;
    static const uint64_t min_texels = (uint64_t)(getenv("RX_VK_ASTC_ASYNC_MIN_K") ? std::max(1, atoi(getenv("RX_VK_ASTC_ASYNC_MIN_K"))) : 1024) << 10;
    uint64_t texels = 0;
    for (uint32_t level = 0; level < tex.levels; level++) {
        const LevelGeo g = level_geo(tex, level);
        texels += (uint64_t)g.w * g.h * tex.layers;
    }
    if (texels < min_texels) return false;
    if (!async_fill[0]) {   // (what the images show till their texels come: an opaque mid grey, less of a hole than black)
        for (int k = 0; k < 2; k++) {
            VmaAllocation a = nullptr;
            void* m = nullptr;
            if (!create_buffer(kAsyncZero, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, async_fill[k], a, &m) || !m) {
                async_fill[0] = async_fill[1] = VK_NULL_HANDLE;
                return false;
            }
            static const uint8_t texel[4] = {0x80, 0x80, 0x80, 0xFF};
            static const uint8_t block[16] = {0xFF, 0xFF, 0, 0, 0, 0, 0, 0,   // (BC3: alpha 255 throughout)
                                              0x10, 0x84, 0x10, 0x84, 0, 0, 0, 0};   // (colour 565 0x8410 throughout)
            uint8_t* b = (uint8_t*)m;
            for (uint64_t at = 0; at < kAsyncZero; at += k ? 16 : 4) std::memcpy(b + at, k ? block : texel, k ? 16 : 4);
        }
        std::thread(async_loader).detach();
        logf("vk: big ASTC textures decoded in the background (RX_VK_ASTC_ASYNC=0: on the replay thread), from %llu K texels",
             (unsigned long long)(min_texels >> 10));
    }
    if (tex.async) tex.async->cancelled.store(true), st_async_cancelled++;
    auto j = std::make_shared<AsyncTex>();
    j->tex = &tex, j->id = tex.id, j->bc = tex.bc, j->bw = (uint32_t)tex.block_w, j->bh = (uint32_t)tex.block_h;
    std::vector<uint8_t> scratch;
    std::vector<VkBufferImageCopy> zeros;
    uint64_t out_total = 0;
    for (uint32_t level = 0; level < tex.levels; level++) {
        const LevelGeo g = level_geo(tex, level);
        if (g.td != 1) return false;
        for (uint32_t layer = 0; layer < tex.layers; layer++) {
            const uint64_t src_off = g.offset + (uint64_t)layer * tex.L.layer_size;
            if (src_off >= total) continue;
            const uint64_t span = std::max<uint64_t>(g.swizzled, 1);
            if (!overlaps(dirty, src_off, src_off + span)) continue;
            AsyncPart p;
            p.level = level, p.layer = layer, p.w = g.w, p.h = g.h;
            p.blocks.resize((size_t)g.tw * g.th * 16);
            const uint8_t* src;
            if (total - src_off >= span) {
                src = guest_bytes(tex.gpu + src_off, span, scratch);
            } else {
                scratch.assign(span, 0);
                host->gpu_read(tex.gpu + src_off, scratch.data(), total - src_off);
                src = scratch.data();
            }
            const auto u0 = std::chrono::steady_clock::now();
            Tegra::Texture::UnswizzleTexture(std::span<uint8_t>(p.blocks.data(), p.blocks.size()), std::span<const uint8_t>(src, span),
                                             16u, g.tw, g.th, 1, g.tile_h, g.tile_d, 1);
            st_unswizzle_bytes += (int64_t)p.blocks.size();
            st_unswizzle_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - u0).count();
            p.out_bytes = tex.bc ? (uint64_t)((g.w + 3) / 4) * ((g.h + 3) / 4) * 16 : (uint64_t)g.w * g.h * 4;
            p.out_off = out_total;
            out_total += (p.out_bytes + 15) & ~15ull;
            if (p.out_bytes <= kAsyncZero) {
                VkBufferImageCopy c{};
                c.bufferOffset = 0;
                c.bufferRowLength = tex.bc ? (g.w + 3) / 4 * 4 : g.w;
                c.bufferImageHeight = tex.bc ? (g.h + 3) / 4 * 4 : g.h;
                c.imageSubresource = {tex.aspect, level, layer, 1};
                c.imageExtent = {g.w, g.h, 1};
                zeros.push_back(c);
            }
            j->parts.push_back(std::move(p));
        }
    }
    if (j->parts.empty()) return false;
    j->out.resize(out_total);
    if (!zeros.empty()) {
        checkpoint_mark(upload_cmd(), tex.gpu, 'u');
        vkCmdCopyBufferToImage(upload_cmd(), async_fill[tex.bc ? 1 : 0], tex.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)zeros.size(),
                               zeros.data());
    }
    j->queued = std::chrono::steady_clock::now();
    tex.async = j;
    {
        std::lock_guard pk(async_pending_mu);
        async_pending.push_back(j);
    }
    {
        std::lock_guard lk(async_mu);
        async_queue.push_back(j);
    }
    async_cv.notify_one();
    st_async_jobs++;
    st_bytes += (int64_t)out_total;
    return true;
}
/// (the replay thread, as a recording begins) the textures whose decode is done copied in, in its uploads
void texture_async_install() {
    std::lock_guard pk(async_pending_mu);
    if (async_pending.empty()) return;
    static const uint64_t per_recording = 256ull << 20;   // (at most this much copied in a recording: the rest waits a recording)
    uint64_t copied = 0;
    for (auto it = async_pending.begin(); it != async_pending.end();) {
        AsyncTex& j = **it;
        if (j.cancelled.load(std::memory_order_acquire)) {
            if (j.done.load(std::memory_order_acquire)) it = async_pending.erase(it);
            else ++it;
            continue;
        }
        if (!j.done.load(std::memory_order_acquire) || copied >= per_recording) {
            ++it;
            continue;
        }
        Texture& tex = *j.tex;
        std::vector<VkBufferImageCopy> copies;
        VkBuffer buffer = VK_NULL_HANDLE;
        bool ok = true;
        for (const AsyncPart& p : j.parts) {
            const Staging st = staging((p.out_bytes + 15) & ~15ull, 16);
            if (!st.buffer) {
                ok = false;
                break;
            }
            if (buffer && st.buffer != buffer && !copies.empty()) {
                vkCmdCopyBufferToImage(upload_cmd(), buffer, tex.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)copies.size(), copies.data());
                copies.clear();
            }
            buffer = st.buffer;
            std::memcpy(st.data, j.out.data() + p.out_off, p.out_bytes);
            VkBufferImageCopy c{};
            c.bufferOffset = st.offset;
            c.bufferRowLength = j.bc ? (p.w + 3) / 4 * 4 : p.w;
            c.bufferImageHeight = j.bc ? (p.h + 3) / 4 * 4 : p.h;
            c.imageSubresource = {tex.aspect, p.level, p.layer, 1};
            c.imageExtent = {p.w, p.h, 1};
            copies.push_back(c);
        }
        if (ok && !copies.empty()) {
            checkpoint_mark(upload_cmd(), tex.gpu, 'u');
            vkCmdCopyBufferToImage(upload_cmd(), buffer, tex.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)copies.size(), copies.data());
        }
        tex.last_value = std::max(tex.last_value, rec_value);
        copied += j.out.size();
        st_async_installed++;
        tex.async.reset();
        it = async_pending.erase(it);
    }
    static uint64_t logged_at;
    if (frame_no >= logged_at + 600 && st_async_jobs.load()) {
        logged_at = frame_no;
        const int64_t n = st_async_installed.load();
        logf("vk: background ASTC: %lld textures queued, %lld copied in, %lld cancelled, %zu pending; %.0f ms of decode each, "
             "%.0f ms waiting in the queue each", (long long)st_async_jobs.load(), (long long)n, (long long)st_async_cancelled.load(),
             async_pending.size(), n ? st_async_ns.load() / 1e6 / n : 0.0, n ? st_async_wait_ns.load() / 1e6 / n : 0.0);
    }
}

bool upload(Texture& tex, const Ranges* dirty) {
    PROF(PROF_UPLOAD);
    if (!tex.gpu || tex.samples != VK_SAMPLE_COUNT_1_BIT) return false;
    const uint64_t total = tex.guest_size;
    if (!total || (total > (1ull << 31) && !tex.sparse)) return false;   // (a sparse image: only what holds texels)
    // (depth-stencil: the depth aspect only; packed D24S8 storage is not copied into it as is: such targets are
    // rendered, not uploaded)
    if (tex.aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return false;
    st_uploads++;
    {   // RX_VK_LOG_UPLOADS=<present>: the uploads from that present on (200 of them; what churns)
        static const int64_t from = getenv("RX_VK_LOG_UPLOADS") ? atoll(getenv("RX_VK_LOG_UPLOADS")) : -1;
        static int logged;
        if (from >= 0 && (int64_t)frame_no >= from && logged < 200) {
            logged++;
            uint64_t part = 0;
            if (dirty)
                for (const auto& r : *dirty) part += r.second - r.first;
            logf("vk: upload #%u %#llx %ux%ux%u x%u levels %u NVN %#x%s: %llu KB of %llu KB (%s), made at present %llu",
                 tex.id, (unsigned long long)tex.gpu, tex.width, tex.height, tex.depth, tex.layers, tex.levels,
                 tex.nvn_format, tex.astc ? " ASTC" : "", (unsigned long long)((dirty ? part : total) >> 10),
                 (unsigned long long)(total >> 10), !tex.uploaded ? "new" : dirty ? "written" : "whole",
                 (unsigned long long)tex.first_seen);
        }
    }
    // (relink) the ocarina's note buttons: the CPU's ASTC decode, where their blocks are at hand to be replaced
    // (ocarina_tex.h), while the prompts' family is not the game's own
    const bool ocarina = ocarina_tex_shape(tex) && ocarina_tex_state() != 0;
    if (tex.astc && !ocarina && upload_astc_gpu(tex, total, dirty)) return true;
    if (tex.bc && !astc_cpu_bc()) return false;   // (no CPU path into BC3 but for the CPU-decoded ASTC, igpu-fix)
    if (tex.async) {   // (igpu-fix: uploaded again before its background decode was copied in: all of it again)
        tex.async->cancelled.store(true), tex.async.reset(), st_async_cancelled++;
        dirty = nullptr;
    }
    if (upload_astc_async(tex, total, dirty)) return true;
    // (the GPU's unswizzle reads guest memory as it is: not where the capture kept the storage as it was at its submit)
    if (!(tex.gpu < (1ull << 40) && memory_has_shadow(tex.gpu, total)) && upload_unswizzle_gpu(tex, total, dirty)) return true;
    const bool linear = nvn_tex_is_linear(&tex.d);
    int widen_from = 0;
    widened(tex.d.format ? vk_format(tex.nvn_format).format : tex.format, &widen_from);
    if (!tex.bc && upload_all_zero(tex, total, dirty, widen_from != 0)) return true;
    const int src_bpb = tex.bpb;
    const int out_bpb = tex.astc ? 4 : widen_from ? (widen_from == 3 ? 4 : widen_from == 6 ? 8 : 16) : src_bpb;
    const uint32_t copy_layers = tex.type == VK_IMAGE_TYPE_3D ? 1 : tex.layers;
    const VkImageAspectFlags aspect = tex.aspect;
    // (relink) the HUD cross's letters: a texture of their shape is uploaded whole (a partial upload too), and one of the
    // game's four goes up as ReLink's mask when prompt_tex.h says so
    const bool keytex = prompt_tex_shape(tex) && !widen_from;
    std::vector<VkBufferImageCopy> copies;
    std::vector<uint8_t> scratch, lin;
    VkBuffer buffer = VK_NULL_HANDLE;
    for (uint32_t level = 0; level < tex.levels; level++) {
        const LevelGeo g = level_geo(tex, level);
        for (uint32_t layer = 0; layer < copy_layers; layer++) {
            const uint64_t src_off = g.offset + (uint64_t)layer * tex.L.layer_size;
            if (src_off >= total) continue;
            const uint32_t stride = linear ? (tex.d.stride ? tex.d.stride : host->tex_linear_stride(&tex.d)) : 0;
            const uint64_t span = linear ? (uint64_t)stride * g.th : std::max<uint64_t>(g.swizzled, 1);
            if (!overlaps(dirty, src_off, src_off + span)) continue;
            // the block rows to upload: all of them, or those a written page falls in (2D block-linear levels)
            const uint32_t rows_per = 8u << g.tile_h;   // (block rows of a GOB block)
            const uint32_t nrows = (g.th + rows_per - 1) / rows_per;
            const uint64_t gobs_x = ((uint64_t)g.tw * src_bpb + 63) / 64;
            const uint64_t row_bytes = gobs_x * (512ull << (g.tile_h + g.tile_d));
            std::vector<std::pair<uint32_t, uint32_t>> runs;   // (first row, rows)
            if (!dirty || linear || tex.astc || widen_from || g.td > 1 || g.tile_d || keytex) {
                runs.push_back({0, nrows});
            } else {
                std::vector<uint8_t> mark(nrows, 0);
                for (const auto& r : *dirty) {
                    const uint64_t lo = std::max(r.first, src_off), hi = std::min(r.second, src_off + span);
                    if (lo >= hi) continue;
                    const uint64_t r0 = (lo - src_off) / row_bytes, r1 = std::min<uint64_t>((hi - 1 - src_off) / row_bytes, nrows - 1);
                    for (uint64_t k = r0; k <= r1; k++) mark[k] = 1;
                }
                for (uint32_t k = 0; k < nrows;) {
                    if (!mark[k]) { k++; continue; }
                    uint32_t e = k;
                    while (e < nrows && mark[e]) e++;
                    runs.push_back({k, e - k});
                    k = e;
                }
            }
            for (const auto& [row0, nrow] : runs) {
                const uint32_t y0 = row0 * rows_per;                       // (blocks)
                const uint32_t th = std::min(g.th - y0, nrow * rows_per);   // (blocks)
                const uint64_t block_bytes = (uint64_t)g.tw * th * g.td * src_bpb;
                const uint32_t px_h = std::min(g.h - y0 * (uint32_t)tex.block_h, th * (uint32_t)tex.block_h);
                const uint64_t out_bytes = tex.bc     ? (uint64_t)((g.w + 3) / 4) * ((px_h + 3) / 4) * g.d * 16
                                           : tex.astc ? (uint64_t)g.w * px_h * g.d * 4 : (uint64_t)g.tw * th * g.td * out_bpb;
                const Staging st = staging((out_bytes + 15) & ~15ull, 16);
                if (!st.buffer) return false;
                if (buffer && st.buffer != buffer && !copies.empty()) {   // (a new arena: copy what the last one holds)
                    texture_resident_flush(&tex);
                    checkpoint_mark(upload_cmd(), tex.gpu, 'u');
                    vkCmdCopyBufferToImage(upload_cmd(), buffer, tex.image, VK_IMAGE_LAYOUT_GENERAL,
                                           (uint32_t)copies.size(), copies.data());
                    copies.clear();
                }
                buffer = st.buffer;
                uint8_t* out = st.data;
                uint8_t* blocks = (tex.astc || widen_from) ? (lin.resize(block_bytes), lin.data()) : out;
                if (linear) {
                    const uint64_t row = (uint64_t)g.tw * src_bpb;
                    const uint8_t* src = guest_bytes(tex.gpu + src_off, (uint64_t)stride * (g.th - 1) + row, scratch);
                    for (uint32_t y = 0; y < g.th; y++) std::memcpy(blocks + y * row, src + (uint64_t)y * stride, row);
                } else {
                    // (suyu's unswizzle reads the whole swizzled span without bounds checks: a span the storage
                    // ends in is read from a zero-padded copy)
                    const uint64_t from = src_off + (uint64_t)row0 * row_bytes;
                    const uint64_t need = runs.size() == 1 && row0 == 0 && nrow == nrows ? span : (uint64_t)nrow * row_bytes;
                    // (a big 2D level: its GOB-block rows unswizzled on several threads, each row on its own. The
                    // course maps the title loads at each scene change, 6 of 349 MB, took ~100 ms each on one. Their
                    // storage is sparse: each thread gathers its own rows, 8 MB at a time, rather than all of it
                    // being copied first (a 349 MB scratch beside the 349 MB staged))
                    const uint32_t nthreads = block_bytes >= (16u << 20) && g.td == 1 && !g.tile_d
                                                  ? std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u) : 1u;
                    uint64_t avail = 0;
                    const uint8_t* direct = host->gpu_ptr(tex.gpu + from, &avail);
                    const bool gather_parts = nthreads > 1 && !(direct && avail >= need) && from < total;
                    const uint8_t* src = nullptr;
                    if (gather_parts) {
                    } else if (from < total && total - from >= need) {
                        src = guest_bytes(tex.gpu + from, need, scratch);
                    } else {
                        scratch.assign(need, 0);
                        if (from < total) host->gpu_read(tex.gpu + from, scratch.data(), total - from);
                        src = scratch.data();
                    }
                    const auto u0 = std::chrono::steady_clock::now();
                    if (nthreads > 1) {
                        const uint64_t out_row = (uint64_t)g.tw * rows_per * src_bpb;   // (bytes per GOB-block row)
                        const uint32_t per = (nrow + nthreads - 1) / nthreads;
                        const uint32_t chunk = (uint32_t)std::max<uint64_t>(1, (8u << 20) / row_bytes);
                        auto part = [&](uint32_t t) {
                            const uint32_t a0 = t * per, b0 = std::min(nrow, a0 + per);
                            std::vector<uint8_t> mine;
                            for (uint32_t a = a0; a < b0; a += chunk) {
                                const uint32_t b = std::min(b0, a + chunk);
                                const uint32_t h = std::min(th - a * rows_per, (b - a) * rows_per);
                                const uint8_t* rows;
                                uint64_t rows_n;
                                if (gather_parts) {   // (its rows, zero past the storage's end)
                                    rows_n = (uint64_t)(b - a) * row_bytes;
                                    mine.assign(rows_n, 0);
                                    const uint64_t at = from + (uint64_t)a * row_bytes;
                                    for (uint64_t o = 0; o < rows_n && at + o < total; o += 0x10000) {
                                        const uint64_t k = std::min<uint64_t>({0x10000, rows_n - o, total - at - o});
                                        host->gpu_read(tex.gpu + at + o, mine.data() + o, k);
                                    }
                                    rows = mine.data();
                                } else {
                                    rows = src + (uint64_t)a * row_bytes, rows_n = need - (uint64_t)a * row_bytes;
                                }
                                Tegra::Texture::UnswizzleTexture(
                                    std::span<uint8_t>(blocks + a * out_row, (uint64_t)g.tw * h * src_bpb),
                                    std::span<const uint8_t>(rows, rows_n), (u32)src_bpb, g.tw, h, 1, g.tile_h, 0, 1);
                            }
                        };
                        std::vector<std::thread> pool;
                        for (uint32_t t = 1; t < nthreads; t++) pool.emplace_back(part, t);
                        part(0);
                        for (std::thread& t : pool) t.join();
                        static const bool check = getenv("RX_VK_UNSWIZZLE_CHECK") != nullptr;   // (against one thread)
                        if (check && src) {
                            std::vector<uint8_t> ref(block_bytes);
                            Tegra::Texture::UnswizzleTexture(std::span<uint8_t>(ref.data(), block_bytes),
                                                             std::span<const uint8_t>(src, need), (u32)src_bpb, g.tw,
                                                             th, g.td, g.tile_h, g.tile_d, 1);
                            const bool same = !std::memcmp(ref.data(), blocks, block_bytes);
                            logf("vk: unswizzle check %#llx level %u rows %u+%u: %s", (unsigned long long)tex.gpu,
                                 level, row0, nrow, same ? "same" : "DIFFERENT");
                        }
                    } else {
                        Tegra::Texture::UnswizzleTexture(std::span<uint8_t>(blocks, block_bytes),
                                                         std::span<const uint8_t>(src, need), (u32)src_bpb, g.tw, th,
                                                         g.td, g.tile_h, g.tile_d, 1);
                    }
                    st_unswizzle_bytes += (int64_t)block_bytes;
                    st_unswizzle_ns +=
                        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - u0).count();
                }
                if (keytex && y0 == 0 && th == g.th && block_bytes == prompt_tex::kBlocks)
                    tex.keytex_wait = prompt_tex_apply(blocks) < 0;
                if (ocarina && y0 == 0 && th == g.th && block_bytes == ocarina_tex::kBlocks)
                    tex.keytex_wait = ocarina_tex_apply(blocks) < 0;
                if (tex.astc && tex.bc) {   // (igpu-fix: decoded, then encoded as BC3 into the staging)
                    static thread_local std::vector<uint8_t> rgba;
                    rgba.resize((size_t)g.w * px_h * g.d * 4);
                    astc_decode_cpu(blocks, block_bytes, g.w, px_h, g.d, (uint32_t)tex.block_w, (uint32_t)tex.block_h, rgba.data());
                    astc_bc3_cpu(rgba.data(), g.w, px_h, g.d, out, astc_cpu_threads());
                    if (rgba.capacity() > (64u << 20)) std::vector<uint8_t>().swap(rgba);
                } else if (tex.astc) {
                    astc_decode_cpu(blocks, block_bytes, g.w, px_h, g.d, (uint32_t)tex.block_w, (uint32_t)tex.block_h, out);
                } else if (widen_from) {
                    widen_rows(out, blocks, (size_t)g.tw * th * g.td, src_bpb, out_bpb);
                }
                st_bytes += (int64_t)out_bytes;
                // (a sparse image: only its blocks this holds texels other than zero get memory; the others read
                // zero unbound, and what the copy writes into them is dropped)
                if (tex.sparse) {
                    const VkExtent3D gr = tex.sparse_req.formatProperties.imageGranularity;
                    const uint32_t bw = (uint32_t)tex.block_w, bh = (uint32_t)tex.block_h;
                    const uint64_t row = (uint64_t)g.tw * out_bpb;   // (bytes of a row of blocks)
                    const uint32_t tbw = std::max(1u, gr.width / bw);   // (blocks across a sparse block)
                    const uint32_t ntx = (g.tw + tbw - 1) / tbw;
                    std::vector<uint8_t> hit;   // (sparse block rows x columns this reaches)
                    const uint32_t ty0 = y0 * bh / gr.height, ty1 = ((y0 + th) * bh - 1) / gr.height;
                    hit.assign((size_t)(ty1 - ty0 + 1) * ntx, 0);
                    if (level < tex.sparse_req.imageMipTailFirstLod) {
                        for (uint32_t br = 0; br < th; br++) {
                            const uint8_t* p = out + br * row;
                            const uint32_t ty = (y0 + br) * bh / gr.height - ty0;
                            for (uint32_t tx = 0; tx < ntx; tx++) {
                                uint8_t& h = hit[(size_t)ty * ntx + tx];
                                if (h) continue;
                                const uint64_t a = (uint64_t)tx * tbw * out_bpb, e = std::min<uint64_t>(row, a + (uint64_t)tbw * out_bpb);
                                uint64_t any = 0;
                                for (uint64_t i = a; i + 8 <= e; i += 8) {
                                    uint64_t v;
                                    std::memcpy(&v, p + i, 8);
                                    any |= v;
                                }
                                h = any != 0;
                            }
                        }
                    } else {
                        uint64_t any = 0;
                        for (uint64_t i = 0; i + 8 <= out_bytes && !any; i += 8) {
                            uint64_t v;
                            std::memcpy(&v, out + i, 8);
                            any |= v;
                        }
                        if (any) hit.assign(hit.size(), 1);
                    }
                    bool some = false;
                    for (uint32_t ty = 0; ty < ty1 - ty0 + 1; ty++)
                        for (uint32_t tx = 0; tx < ntx; tx++)
                            if (hit[(size_t)ty * ntx + tx]) {
                                some = true;
                                texture_resident_queue(&tex, level, layer, tx * gr.width, (ty0 + ty) * gr.height,
                                                       gr.width, gr.height);
                            }
                    if (!some) continue;
                }
                VkBufferImageCopy c{};
                c.bufferOffset = st.offset;
                c.bufferRowLength = tex.bc ? (g.w + 3) / 4 * 4 : tex.astc ? g.w : g.tw * tex.block_w;
                c.bufferImageHeight = tex.bc ? (px_h + 3) / 4 * 4 : tex.astc ? px_h : th * tex.block_h;
                c.imageSubresource = {aspect, level, tex.type == VK_IMAGE_TYPE_3D ? 0 : layer, 1};
                c.imageOffset = {0, (int32_t)(y0 * (uint32_t)tex.block_h), 0};
                c.imageExtent = {g.w, px_h, g.d};
                copies.push_back(c);
            }
        }
    }
    if (!copies.empty()) {
        texture_resident_flush(&tex);
        checkpoint_mark(upload_cmd(), tex.gpu, 'u');
        GprofSpan gp(upload_cmd(), "texcopy a texture's staged copy");   // (relink, RX_VK_PASS_TIMING)
        gp.items = (int)copies.size(), gp.bytes = total;
        vkCmdCopyBufferToImage(upload_cmd(), buffer, tex.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)copies.size(),
                               copies.data());
    }
    return true;
}

/// What the CPU wrote of a texture's storage since gen, as byte ranges from its start. A texture in a virtual
/// (sparse) pool is looked at page by page through its mapping, and is all dirty when its mapping changed.
bool texture_dirty(Texture& tex, uint32_t gen, Ranges& out) {
    out.clear();
    constexpr uint64_t kVirtual = 1ull << 40, kVPage = 1ull << 16;
    if (tex.gpu < kVirtual) {
        memory_written_runs(tex.guest, tex.guest_size, gen, out);
        return !out.empty();
    }
    // (the page walk only when the GPU mappings changed: the terrain's sparse arrays span over 1 GB, 64 KB pages,
    // and were walked every recording; between changes, runs of contiguous guest memory are checked)
    const uint32_t maps_gen = host->maps_generation() + host->vmap_generation();
    if (tex.runs_maps_gen != maps_gen) {
        tex.runs_maps_gen = maps_gen;
        tex.runs.clear();
        uint64_t sig = 0x5157;
        // (the pages whose mapping changed: only those are dirty. The course maps' sparse pools are remapped every
        // ~15 s at the title, a few pages at a time, and each remap re-uploaded all of six 349 MB maps)
        const size_t npages = (size_t)((tex.guest_size + kVPage - 1) / kVPage);
        const bool had_map = tex.page_map.size() == npages;
        if (!had_map) tex.page_map.assign(npages, 0);
        Ranges remapped;
        for (uint64_t off = 0; off < tex.guest_size; off += kVPage) {
            const uint64_t n = std::min(kVPage, tex.guest_size - off);
            const uint64_t g = host->gpu_guest(tex.gpu + off);
            sig = mix(sig, g);
            uint64_t& was = tex.page_map[(size_t)(off / kVPage)];
            if (had_map && was != g) {
                if (!remapped.empty() && remapped.back().second == off) remapped.back().second = off + n;
                else remapped.push_back({off, off + n});
            }
            was = g;
            if (!g) continue;
            Texture::Run& last = tex.runs.empty() ? tex.runs.emplace_back(Texture::Run{off, g, 0}) : tex.runs.back();
            if (last.off + last.n == off && last.guest + last.n == g) last.n += n;
            else tex.runs.push_back({off, g, n});
        }
        std::erase_if(tex.runs, [](const Texture::Run& r) { return r.n == 0; });
        {   // (RX_VK_LOG_REMAP=1: a big texture's pages mapped anew: to which guest memory, and what images are there)
            static const bool log_remap = getenv("RX_VK_LOG_REMAP") != nullptr;
            static int logged;
            if (log_remap && had_map && !remapped.empty() && tex.guest_size >= (32ull << 20) && logged < 120) {
                for (size_t i = 0; i < remapped.size() && i < 4 && logged < 120; i++, logged++) {
                    const uint64_t g = host->gpu_guest(tex.gpu + remapped[i].first);
                    std::string there;
                    for (const auto& kv : textures) {   // (images over that guest memory, by their storage)
                        const Texture* o = kv.second.get();
                        if (o == &tex || !g || o->gpu >= (1ull << 40) || g < o->gpu || g >= o->gpu + o->guest_size) continue;
                        char b[160];
                        snprintf(b, sizeof b, " #%u %#llx %ux%u x%u NVN %#x%s%s;", o->id, (unsigned long long)o->gpu, o->width,
                                 o->height, o->layers, o->nvn_format, o->gpu_written ? " rendered" : "",
                                 o->uploaded ? " uploaded" : "");
                        if (there.size() < 400) there += b;
                    }
                    logf("vk: remap of #%u %#llx %ux%u NVN %#x: +%#llx..+%#llx now at guest %#llx%s%s", tex.id,
                         (unsigned long long)tex.gpu, tex.width, tex.height, tex.nvn_format,
                         (unsigned long long)remapped[i].first, (unsigned long long)remapped[i].second, (unsigned long long)g,
                         g ? "" : " (unmapped)", there.empty() ? " (no image there)" : there.c_str());
                }
            }
        }
        if (sig != tex.map_sig) {   // (pages mapped or unmapped since; gen 0 asks what was ever written)
            tex.map_sig = sig;
            if (gen && !had_map) {
                out.assign(1, {0, tex.guest_size});
                return true;
            }
            if (gen) out = remapped;   // (and below, what the CPU wrote in the pages mapped all along)
        }
    }
    static thread_local Ranges in_run;
    const size_t remaps = out.size();
    for (const Texture::Run& r : tex.runs) {
        in_run.clear();
        memory_written_runs(r.guest, r.n, gen, in_run);
        for (const auto& [lo, hi] : in_run) {
            if (out.size() > remaps && out.back().second == r.off + lo) out.back().second = r.off + hi;
            else out.push_back({r.off + lo, r.off + hi});
        }
    }
    if (remaps && out.size() > remaps) {   // (the two lists in order, overlaps merged)
        std::sort(out.begin(), out.end());
        Ranges merged;
        for (const auto& r : out) {
            if (!merged.empty() && r.first <= merged.back().second) merged.back().second = std::max(merged.back().second, r.second);
            else merged.push_back(r);
        }
        out.swap(merged);
    }
    return !out.empty();
}

// ---- (relink, issue 21, 2026-11-15) compressed images rendered into: a plain image stands in ----
// OoT fills the slices of two 64^3 BC4 noise volumes (53509044401d78d2, while an area loads) by rendering into them as RGBA16UI
// targets, one texel a block. Those were raw views of the compressed image itself as colour attachments: a usage the drivers
// need not support (AMD's refuses it for 2D BC images; 3D ones were made with it on the driver's word for 2D), and on an RTX 4070
// the device was lost in that pass at every new game (issue 21: the NV checkpoints of both stages in its draws, gone with the
// program left out; this RTX 3060 Ti ran it without a loss). Now a plain 2D array image of the view's format, the level's size in
// blocks, a layer per layer or 3D slice, is the attachment: the pass copies the level's layer into it before its draws and back
// after (begin_pass / end_pass, vk_draw.cpp). Both are size-compatible copies between an uncompressed and a compressed format
// (8 or 16 bytes a texel and a block, vkCmdCopyImage), 3D slices against 2D array layers (Vulkan 1.1): what every driver must do.
// The compressed image needs no attachment usage then. Only levels of whole blocks (64 x 64: 16 x 16). RX_VK_RAW_TARGET_VIEWS=1:
// the raw views as before
bool stand_ins_on() {
    static const bool on = !getenv("RX_VK_RAW_TARGET_VIEWS") || atoi(getenv("RX_VK_RAW_TARGET_VIEWS")) == 0;
    return on;
}
std::mutex stand_in_mu;   // (a parallel replay's segments make and use them at once)
/// The stand-in view of level `level`, layer (a 3D image's slice) `layer`, in format f; null where none is made (the raw view of
/// the image itself is tried then)
VkImageView stand_in_view(Texture* tex, VkFormat f, uint32_t level, uint32_t layer) {
    const uint32_t w = std::max(1u, tex->width >> level), h = std::max(1u, tex->height >> level);
    const uint32_t layers = tex->type == VK_IMAGE_TYPE_3D ? std::max(1u, tex->depth >> level) : tex->layers;
    if ((w & 3) || (h & 3) || layer >= layers || tex->sparse || tex->samples != VK_SAMPLE_COUNT_1_BIT ||
        tex->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !(format_props(f).optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
        return VK_NULL_HANDLE;
    std::lock_guard lk(stand_in_mu);
    Texture::StandIn* s = nullptr;
    for (Texture::StandIn& x : tex->stand_ins)
        if (x.level == level && x.format == f) s = &x;
    if (!s) {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = f;
        ci.extent = {w / 4, h / 4, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = layers;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        Texture::StandIn n;
        n.level = level, n.format = f;
        if (!create_image(ci, n.image, n.allocation)) {
            static int told;
            if (told++ < 4) logf("vk: no stand-in image for texture #%u (vk %d as vk %d, level %u)", tex->id, (int)tex->format, (int)f, level);
            return VK_NULL_HANDLE;
        }
        n.views.assign(layers, VK_NULL_HANDLE);
        {   // (into GENERAL, as every image: in queue order, as a new texture's)
            InitRedirect redirect;
            VkCommandBuffer cmd = upload_cmd();
            VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = n.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.imageMemoryBarrierCount = 1;
            di.pImageMemoryBarriers = &b;
            vkCmdPipelineBarrier2(cmd, &di);
            redirect.done();
        }
        tex->stand_ins.push_back(std::move(n));
        s = &tex->stand_ins.back();
        static int told;
        if (told++ < 8)
            logf("vk: texture #%u %ux%ux%u (vk %d) rendered as vk %d, level %u: a %ux%u x%u image stands in for it, copied in and "
                 "out around each pass (RX_VK_RAW_TARGET_VIEWS=1: raw views of it as before)", tex->id, tex->width, tex->height,
                 tex->depth, (int)tex->format, (int)f, level, w / 4, h / 4, layers);
    }
    VkImageView& v = s->views[layer];
    if (!v) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = s->image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = f;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
        if (vkCreateImageView(dev.device, &vi, nullptr, &v) != VK_SUCCESS) v = VK_NULL_HANDLE;
    }
    return v;
}
/// The stand-in a view is of, and its layer (stand_in_mu held)
Texture::StandIn* stand_in_of(Texture* tex, VkImageView view, uint32_t* layer) {
    for (Texture::StandIn& s : tex->stand_ins)
        for (uint32_t i = 0; i < (uint32_t)s.views.size(); i++)
            if (s.views[i] == view) {
                *layer = i;
                return &s;
            }
    return nullptr;
}

uint64_t destroy_gen = 1;   // (bumped when textures go: what was resolved to them goes stale)

void destroy_later(Texture& tex) {
    destroy_gen++;
    if (tex.async) tex.async->cancelled.store(true), tex.async.reset(), st_async_cancelled++;   // (igpu-fix: its decode dropped)
    Dead d{tex.last_value, tex.image, tex.allocation, {}, {}};
    for (auto& kv : tex.views)
        if (kv.second) d.views.push_back(kv.second);
    d.memory = tex.sparse_chunks;
    if (!tex.sparse && tex.image && tex.ci.sType == VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO) d.ci = tex.ci, d.bytes = tex.bytes;
    dead.push_back(std::move(d));
    total_bytes -= std::min(total_bytes, tex.bytes + tex.pad);
    {   // (relink, issue 21: its stand-ins with it, never recycled)
        std::lock_guard lk(stand_in_mu);
        for (Texture::StandIn& s : tex.stand_ins) {
            Dead sd{tex.last_value, s.image, s.allocation, {}, {}};
            for (VkImageView v : s.views)
                if (v) sd.views.push_back(v);
            dead.push_back(std::move(sd));
        }
        tex.stand_ins.clear();
    }
}

void vw_forget(const Texture& t);   // (below: a destroyed texture leaves the list of GPU-written ones)
void forget_gpu(Texture* tex) {
    vw_forget(*tex);
    auto [a, b] = by_gpu.equal_range(tex->gpu);
    for (auto it = a; it != b; ++it)
        if (it->second == tex) {
            by_gpu.erase(it);
            break;
        }
}

// ---- (relink, issues 47, 59, 72) textures the GPU drew, parked in system memory when the budget evicts them ----
// The eviction below lets a texture the GPU drew go without its texels anywhere else when they cannot be written back into the
// game's memory: a depth texture (the write-back is for colour), one finalized past the keep rule's 4 MB, a live one past the
// write-back's 16 MB. Made again at the same storage, it came back empty: the 12288 x 12288 DEPTH16 texture the terrain samples
// (a log of issue 59: "made again 1943 frames after its eviction and sampled before any draw"), dark blocks and streaks over the
// ground in Hyrule Field and Dodongo's Cavern after a while of play. Now such a texture is copied into system memory as it goes
// (one read-back, waited for: ~10 ms for 288 MB) and, when a texture of the same storage, size and format is made again while
// neither the CPU nor a render target has written that storage since, copied back into the new image before anything uses it:
// as the console's memory would have kept it. Bounded by RX_VK_PARK_MB (the smaller of 1024 and an 1/16 of the RAM; 0: off, as
// before), the oldest dropped beyond it, and none parked while the system is short on commit (commit_short)
bool readback_begin();
bool readback_submit_wait();
VkCommandBuffer rb_cmd_for_park();   // (the read-backs' command buffer, below)
bool readback_busy();                // (relink: an earlier read-back timed out and the GPU still runs it, below)
void readback_end_buffer(VkBuffer buf, VmaAllocation alloc);   // (relink: a read-back's staging buffer, kept while the GPU may write it)
struct Parked {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    std::vector<VkBufferImageCopy> regions;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageType type = VK_IMAGE_TYPE_2D;
    VkImageAspectFlags aspect = 0;
    uint32_t width = 0, height = 0, depth = 0, levels = 0, layers = 0;
    uint64_t bytes = 0, frame = 0;
    uint32_t gen = 0;   // (the memory generation as it went: the CPU's writes since, and render targets' ranges since, win)
};
std::mutex parked_mu;
std::unordered_map<uint64_t, Parked> parked;   // (evicted_key -> its texels)
uint64_t parked_bytes = 0;
std::atomic<int64_t> st_parked{0}, st_restored{0}, st_park_dropped{0}, st_park_stale{0};
uint64_t park_cap() {
    static const uint64_t cap = []() -> uint64_t {
        if (const char* e = getenv("RX_VK_PARK_MB")) return (uint64_t)std::max(0, atoi(e)) << 20;
        uint64_t ram = 0;
#ifdef _WIN32
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof ms;
        if (GlobalMemoryStatusEx(&ms)) ram = ms.ullTotalPhys;
#endif
        return ram ? std::min<uint64_t>(1024ull << 20, ram / 16) : (512ull << 20);
    }();
    return cap;
}
// (the bytes of one texel of an uncompressed format the GPU draws into; 0: not parked)
uint32_t park_texel_bytes(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_S8_UINT:
        return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16: case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
        return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
    case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_X8_D24_UNORM_PACK32:
        return 4;
    case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32_SFLOAT:
        return 8;
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT:
        return 16;
    default:
        return 0;
    }
}
// (a render target's range registered over [lo, hi) since gen, other than the texture's own exact range: the storage was drawn
// over, and what the console's memory holds there is that, not the parked texels)
bool park_storage_taken(uint64_t lo, uint64_t hi, uint32_t gen) {
    auto it = gpu_owned.upper_bound(lo);
    if (it != gpu_owned.begin()) --it;
    for (; it != gpu_owned.end() && it->first < hi; ++it)
        if (it->second.first > lo && !(it->first == lo && it->second.first == hi) && it->second.second > gen) return true;
    return false;
}
void park_drop_oldest_locked() {
    auto oldest = parked.begin();
    for (auto it = parked.begin(); it != parked.end(); ++it)
        if (it->second.frame < oldest->second.frame) oldest = it;
    if (oldest == parked.end()) return;
    parked_bytes -= std::min(parked_bytes, oldest->second.bytes);
    reap([b = oldest->second.buf, a = oldest->second.alloc] { destroy_buffer(b, a); });
    parked.erase(oldest);
    st_park_dropped++;
}
/// The texture's image copied into system memory before its eviction; false when it is not one that can be (then it goes as before)
bool park_texture(const Texture& t, uint64_t frame) {
    const uint64_t cap = park_cap();
    if (!cap || !t.image || t.sparse || t.samples != VK_SAMPLE_COUNT_1_BIT || t.astc || t.bc || !t.ci.extent.width) return false;
    if (t.aspect != VK_IMAGE_ASPECT_COLOR_BIT && t.aspect != VK_IMAGE_ASPECT_DEPTH_BIT) return false;   // (no depth-stencil pairs)
    const uint32_t texel = park_texel_bytes(t.ci.format);
    if (!texel || commit_short(frame)) return false;
    const bool is3d = t.ci.imageType == VK_IMAGE_TYPE_3D;
    const uint32_t layers = is3d ? 1 : t.ci.arrayLayers;
    std::vector<VkBufferImageCopy> regions;
    uint64_t total = 0;
    for (uint32_t level = 0; level < t.ci.mipLevels; level++) {
        const uint32_t w = std::max(1u, t.ci.extent.width >> level), h = std::max(1u, t.ci.extent.height >> level),
                       d = is3d ? std::max(1u, t.ci.extent.depth >> level) : 1u;
        VkBufferImageCopy r{};
        r.bufferOffset = total;
        r.imageSubresource = {t.aspect, level, 0, layers};
        r.imageExtent = {w, h, d};
        regions.push_back(r);
        total += ((uint64_t)w * h * d * layers * texel + 15) & ~15ull;
    }
    if (!total || total > cap) return false;
    {
        std::lock_guard lk(parked_mu);
        while (!parked.empty() && parked_bytes + total > cap) park_drop_oldest_locked();
    }
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    if (!create_buffer_cached(total, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, buf, alloc, &map, true))
        return false;
    bool ok = readback_begin();
    if (ok) {
        full_barrier(rb_cmd_for_park());   // (after what the submissions before wrote)
        vkCmdCopyImageToBuffer(rb_cmd_for_park(), t.image, VK_IMAGE_LAYOUT_GENERAL, buf, (uint32_t)regions.size(), regions.data());
        ok = readback_submit_wait();
    }
    if (!ok) {
        readback_end_buffer(buf, alloc);
        return false;
    }
    Parked p;
    p.buf = buf, p.alloc = alloc, p.regions = std::move(regions), p.format = t.ci.format, p.type = t.ci.imageType;
    p.aspect = t.aspect, p.width = t.ci.extent.width, p.height = t.ci.extent.height, p.depth = t.ci.extent.depth;
    p.levels = t.ci.mipLevels, p.layers = layers, p.bytes = total, p.frame = frame, p.gen = memory_generation();
    const uint64_t key = evicted_key(t.gpu, t.width, t.height, t.nvn_format);
    const int64_t n = ++st_parked;
    {
        std::lock_guard lk(parked_mu);
        auto old = parked.find(key);
        if (old != parked.end()) {
            parked_bytes -= std::min(parked_bytes, old->second.bytes);
            reap([b = old->second.buf, a = old->second.alloc] { destroy_buffer(b, a); });
            parked.erase(old);
        }
        parked_bytes += total;
        parked.emplace(key, std::move(p));
    }
    if (n <= 40 || n % 100 == 0)
        logf("vk: texture #%u %#llx %ux%u x%u NVN %#x the GPU drew: evicted, its texels kept in system memory (%llu KB; %llu MB "
             "parked, %lld so far)", t.id, (unsigned long long)t.gpu, t.width, t.height, t.layers, t.nvn_format,
             (unsigned long long)(total >> 10), (unsigned long long)(parked_bytes >> 20), (long long)n);
    return true;
}
/// A texture just made (its image cleared in cmd): the texels parked for its storage, size and format copied into it, when the
/// storage kept them. True when it was filled so
bool park_restore(Texture& x, VkCommandBuffer cmd, uint64_t frame) {
    if (!st_parked.load(std::memory_order_relaxed) || !x.image) return false;
    const uint64_t key = evicted_key(x.gpu, x.width, x.height, x.nvn_format);
    Parked p;
    {
        std::lock_guard lk(parked_mu);
        auto it = parked.find(key);
        if (it == parked.end()) return false;
        p = std::move(it->second);
        parked_bytes -= std::min(parked_bytes, p.bytes);
        parked.erase(it);
    }
    const uint32_t layers = x.ci.imageType == VK_IMAGE_TYPE_3D ? 1 : x.ci.arrayLayers;
    static thread_local Ranges since;
    const bool same = p.format == x.ci.format && p.type == x.ci.imageType && p.aspect == x.aspect && p.width == x.ci.extent.width &&
                      p.height == x.ci.extent.height && p.depth == x.ci.extent.depth && p.levels == x.ci.mipLevels && p.layers == layers;
    const bool cpu_wrote = x.guest && x.gpu < (1ull << 40) && texture_dirty(x, p.gen, since);
    const bool drawn_over = park_storage_taken(x.gpu, x.gpu + std::max<uint64_t>(x.guest_size, 1), p.gen);
    if (!same || cpu_wrote || drawn_over) {
        st_park_stale++;
        reap([b = p.buf, a = p.alloc] { destroy_buffer(b, a); });
        return false;
    }
    vkCmdCopyBufferToImage(cmd, p.buf, x.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)p.regions.size(), p.regions.data());
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (the copy done before anything after it reads or draws the image)
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
    {   // (the buffer goes once the recording that copies from it is done)
        Dead d{rec_value, VK_NULL_HANDLE, nullptr, {}, {}};
        d.buffer = p.buf, d.buffer_alloc = p.alloc;
        dead.push_back(std::move(d));
    }
    // (the image is the content again, as the GPU drew it: not uploaded over from memory, kept by the eviction's rules)
    x.gpu_written = true;
    x.uploaded = true;
    x.upload_gen = memory_generation();
    x.first_written = x.last_written = frame;
    {
        std::lock_guard lk(lost_mu);   // (issue 47's note: not lost)
        if (lost_at.erase(key)) lost_n.store(lost_at.size(), std::memory_order_relaxed);
    }
    const int64_t n = ++st_restored;
    if (n <= 40 || n % 100 == 0)
        logf("vk: texture #%u %#llx %ux%u x%u NVN %#x made again %llu frames after its eviction: its texels copied back from system "
             "memory (%lld so far; %lld parked, %lld dropped for room, %lld stale)", x.id, (unsigned long long)x.gpu, x.width,
             x.height, x.layers, x.nvn_format, (unsigned long long)(frame - p.frame), (long long)n, (long long)st_parked.load(),
             (long long)st_park_dropped.load(), (long long)st_park_stale.load());
    return true;
}

Texture* create(const Key& key, const nvn_tex* t, VkFormat vf, bool astc, int bw, int bh, int bpb) {
    PROF_EXACT();   // (texture_get's slow path: PROF_TEXGET samples the rest)
    auto tex = std::make_unique<Texture>();
    Texture& x = *tex;
    x.gpu = t->gpu, x.d = t->d, x.L = t->L, x.nvn_format = t->d.format;
    x.guest = host->gpu_guest(t->gpu);
    x.guest_size = t->L.size;
    x.astc = astc, x.block_w = bw, x.block_h = bh, x.bpb = bpb;
    int from = 0;
    vf = widened(vf, &from);
    const bool depth = is_depth_format(vf);
    x.format = depth ? vf : astc ? VK_FORMAT_R8G8B8A8_UNORM : linear_twin(vf);
    x.aspect = !depth ? VK_IMAGE_ASPECT_COLOR_BIT
             : vf == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT
             : has_stencil(vf) ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
                               : VK_IMAGE_ASPECT_DEPTH_BIT;
    const nvn_texdesc& d = t->d;
    x.width = std::max(1u, d.width);
    x.height = std::max(1u, d.height);
    switch (d.target) {
    case NVN_TEXTURE_TARGET_1D: x.type = VK_IMAGE_TYPE_1D, x.height = 1; break;
    case NVN_TEXTURE_TARGET_1D_ARRAY: x.type = VK_IMAGE_TYPE_1D, x.layers = std::max(1u, d.height), x.height = 1; break;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: x.layers = std::max(1u, d.depth); break;
    case NVN_TEXTURE_TARGET_CUBEMAP: x.layers = 6; break;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: x.layers = std::max(6u, d.depth); break;
    case NVN_TEXTURE_TARGET_3D: x.type = VK_IMAGE_TYPE_3D, x.depth = std::max(1u, d.depth); break;
    default: break;
    }
    const uint32_t max_dim = std::max({x.width, x.height, x.depth});
    const uint32_t max_levels = 1 + (uint32_t)std::floor(std::log2((double)max_dim));
    x.levels = nvn_tex_is_linear(&d) ? 1 : std::clamp<uint32_t>(d.levels, 1, max_levels);
    {   // huge textures leave out their top levels: wider than RX_VK_TEX_MAX_DIM (default 2048) once they would take
        // 64 MB, and down to RX_VK_TEX_MAX_MB (default 512) whatever their size (MKW's terrain material arrays are
        // 8192 x 8192 x 68 ASTC: 24 GB as RGBA8)
        static const uint32_t max_dim = getenv("RX_VK_TEX_MAX_DIM") ? (uint32_t)atoi(getenv("RX_VK_TEX_MAX_DIM")) : 2048;
        static const uint64_t max_bytes = (uint64_t)(getenv("RX_VK_TEX_MAX_MB") ? atoi(getenv("RX_VK_TEX_MAX_MB")) : 1536) << 20;
        const uint32_t texel = astc ? 4 : std::max(1, bpb / std::max(1, bw * bh));
        auto bytes_at = [&](uint32_t skip) {
            uint64_t px = 0;
            for (uint32_t l = skip; l < x.levels; l++)
                px += (uint64_t)std::max(1u, x.width >> l) * std::max(1u, x.height >> l) * std::max(1u, x.depth >> l);
            return px * x.layers * texel * std::max(1, d.samples);
        };
        // (decoded ASTC only by size: uncompressed maps may be read at exact texel coordinates, and the GPU may
        // render into them, where a level left out is wrong)
        // (a 2D array too big to keep whole, in a format with sparse residency: kept whole, as a sparse image)
        if (!astc && !depth && dev.sparse_images && x.type == VK_IMAGE_TYPE_2D && x.layers > 1 && d.samples <= 1 &&
            bytes_at(0) > max_bytes) {
            VkImageUsageFlags u = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            if (!is_bc(x.format)) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
            uint32_t np = 0;
            vkGetPhysicalDeviceSparseImageFormatProperties(dev.physical, x.format, VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT,
                                                           u, VK_IMAGE_TILING_OPTIMAL, &np, nullptr);
            x.sparse = np > 0;
        }
        // (RX_VK_TEX_SKIP_MB: from how many MB as RGBA8 a decoded ASTC texture wider than max_dim loses its top levels;
        // 64 by default. The Steam Deck's 16 GB are shared with the GPU: lower there, with RX_VK_TEX_MAX_DIM=1024)
        static const uint64_t skip_from = (uint64_t)(getenv("RX_VK_TEX_SKIP_MB") ? atoi(getenv("RX_VK_TEX_SKIP_MB")) : 64) << 20;
        while (!x.sparse && astc && x.skip + 1 < x.levels && bytes_at(x.skip) > skip_from &&
               (std::max(x.width, x.height) >> x.skip) > max_dim)
            x.skip++;
        while (!x.sparse && x.skip + 1 < x.levels && bytes_at(x.skip) > max_bytes) x.skip++;
        if (x.skip) {
            static int logged;
            if (logged++ < 40)
                logf("vk: texture %#llx %ux%ux%u x%u (NVN %#x, %llu MB): its %u top level(s) left out (%llu MB)",
                     (unsigned long long)t->gpu, x.width, x.height, x.depth, x.layers, d.format,
                     (unsigned long long)(bytes_at(0) >> 20), x.skip, (unsigned long long)(bytes_at(x.skip) >> 20));
            x.width = std::max(1u, x.width >> x.skip), x.height = std::max(1u, x.height >> x.skip);
            x.depth = std::max(1u, x.depth >> x.skip);
            x.levels -= x.skip;
        }
    }
    x.samples = d.samples > 1 ? (VkSampleCountFlagBits)d.samples : VK_SAMPLE_COUNT_1_BIT;
    {   // (decoded ASTC as BC3: 2D, at most the scratch's size; from blocks of 6 x 6 texels up (2.25 bits a texel or
        // less: BC3's 8 keep what they have) from 2 MB as RGBA8 (RX_VK_ASTC_BC_MB), the finer ones (UI, characters)
        // only from 64 MB)
        static const uint64_t low = (uint64_t)(getenv("RX_VK_ASTC_BC_MB") ? atoi(getenv("RX_VK_ASTC_BC_MB")) : 2) << 20;
        // (issue 519: on a card the driver gives under 6 GB, the finer ones too. An RTX 3050 Laptop (4 GB, 3.3 allowed)
        // held 1.75 GB of decoded ASTC in Goron City, drawn every frame: 5.6 GB used of 3.3, paged, 4 fps. As BC3, a
        // quarter. Now 8 GB cards too: astc_bc_policy.h. RX_VK_ASTC_BC_ALL=1 or 0 says so on any card)
        static const bool all = [] {
            if (const char* e = getenv("RX_VK_ASTC_BC_ALL")) return e[0] == '1';
            uint64_t used = 0, allowed = 0;
            const bool small = vram_usage(&used, &allowed) && astc_bc_policy::all_by_vram(allowed);
            if (small) logf("vk: %llu MB of VRAM allowed: all large ASTC textures kept as BC3", (unsigned long long)(allowed >> 20));
            return small;
        }();
        const uint64_t min_bytes = (bw * bh >= 36 || all) ? low : 64ull << 20;
        uint64_t px = 0;
        for (uint32_t l = 0; l < x.levels; l++)
            px += (uint64_t)std::max(1u, x.width >> l) * std::max(1u, x.height >> l);
        // (not one with its top levels left out and a single layer: copies into those levels are blitted into its
        // first, which BC3 cannot take; trimmed, it is small)
        // (relink-amd) AMD's drivers sample BC levels wrong when a level's block grid is not level 0's halved: 1365 texels
        // are 342 blocks, but level 2 (341 texels) is 86 blocks, not 342 >> 2 = 85. Ocarina's terrain material arrays
        // (1365 x 1365 x 90) then draw a grid of dark lines along the terrain's seams, worse in the distance (Lichii #448 found
        // it on an RX 6600 XT; an RX 6700 XT here). On AMD such a texture is encoded at the nearest size whose blocks halve
        // evenly down to its 16-texel levels (1365 -> 1536, 683 -> 768; 768 and 1536 stay) and keeps only the levels that
        // halve evenly: the game samples with normalized coordinates, so a resized level covers the same area. Where that
        // would grow it by more than a quarter, or past the scratch, it stays RGBA8. RX_VK_UNEVEN_RGBA8=1: RGBA8 instead of resizing.
        // OFF by default since v2.0.6: in v2.0.5 an RX 6700 XT's GPU time went from 10-13 ms to 70-100 ms a frame in play
        // with it (issue 823, logs of both versions), and AMD players saw rainbow ground (Discord). RX_VK_UNEVEN_BC=0: on
        // (every card); unset or 1: BC3 as in v2.0.4.
        using bc_levels::first_uneven;
        using bc_levels::even_size;
        const bool uneven = first_uneven(x.width, x.height, x.levels) < x.levels;
        static const bool amd_fix = [] {
            if (const char* e = getenv("RX_VK_UNEVEN_BC")) return e[0] == '0';
            return false;
        }();
        static const bool rgba8_instead = getenv("RX_VK_UNEVEN_RGBA8") != nullptr;
        const bool bc_candidate = astc && !(x.skip && x.layers == 1) && x.type == VK_IMAGE_TYPE_2D &&
                                  x.samples == VK_SAMPLE_COUNT_1_BIT && x.width <= kBcDim && x.height <= kBcDim &&
                                  px * x.layers * 4 >= min_bytes;
        if (bc_candidate && uneven && amd_fix) {
            const uint32_t ew = even_size(x.width, x.levels), eh = even_size(x.height, x.levels);
            const uint32_t el = first_uneven(ew, eh, x.levels);
            const bool resize = ew != x.width || eh != x.height;
            static int n_resized, n_trimmed, n_rgba8;
            static uint64_t mb_saved;
            if (!rgba8_instead && ew <= kBcDim && eh <= kBcDim && ew * 4 <= x.width * 5 && eh * 4 <= x.height * 5 &&
                el >= 1 && bc_ready()) {
                uint64_t epx = 0;
                for (uint32_t l = 0; l < el; l++) epx += (uint64_t)std::max(1u, ew >> l) * std::max(1u, eh >> l);
                mb_saved += (px * x.layers * 4 - epx * x.layers) >> 20;
                int& n = resize ? n_resized : n_trimmed;
                n++;
                if (n <= 4 || (n & (n - 1)) == 0)
                    logf("vk: texture %#llx %ux%u x%u, %u levels: uneven BC block levels on AMD, as BC3 at %ux%u, %u levels "
                         "(%d resized, %d with fewer levels, %d as RGBA8; %llu MB less than RGBA8 so far)",
                         (unsigned long long)t->gpu, x.width, x.height, x.layers, x.levels, ew, eh, el, n_resized, n_trimmed,
                         n_rgba8, (unsigned long long)mb_saved);
                x.width = ew, x.height = eh, x.levels = el;
                x.bc = true, x.bc_resized = resize;
                x.format = VK_FORMAT_BC3_UNORM_BLOCK;
            } else {
                n_rgba8++;
                if (n_rgba8 <= 4 || (n_rgba8 & (n_rgba8 - 1)) == 0)
                    logf("vk: texture %#llx %ux%u x%u, %u levels: uneven BC block levels on AMD, kept as RGBA8 (%d so far)",
                         (unsigned long long)t->gpu, x.width, x.height, x.layers, x.levels, n_rgba8);
            }
        } else if (bc_candidate && (bc_ready() || (astc_cpu_bc() && !x.sparse))) {   // (igpu-fix: or encoded on the CPU)
            x.bc = true;
            x.format = VK_FORMAT_BC3_UNORM_BLOCK;
            // (0.7.9.4, RX_VK_ASTC_ALPHA_SCAN=1, diagnostic) how many of the textures kept as BC3 have no ASTC block that can
            // carry alpha (every block's colour endpoint modes among L / RGB ones, or a void-extent block of full alpha): what
            // BC1 (8 bytes a block, BC3's colour half) would save on them
            static const bool scan = getenv("RX_VK_ASTC_ALPHA_SCAN") != nullptr;
            if (scan) {
                static std::mutex smu;
                static uint64_t n_all, n_opaque, mb_all_b, mb_opaque_b, scan_ns;
                const auto s0 = std::chrono::steady_clock::now();
                const uint64_t size = t->L.size;
                std::vector<uint8_t> scratch;
                const uint8_t* b = size ? guest_bytes(t->gpu, size, scratch) : nullptr;
                bool opaque = b != nullptr;
                for (uint64_t o = 0; opaque && o + 16 <= size; o += 16) {
                    uint64_t lo, hi;
                    memcpy(&lo, b + o, 8), memcpy(&hi, b + o + 8, 8);
                    if (!lo && !hi) continue;   // (padding)
                    if ((lo & 0x1FF) == 0x1FC) {   // (void extent: LDR and full alpha only)
                        if ((lo >> 9) & 1 || (hi >> 48) != 0xFFFF) opaque = false;
                        continue;
                    }
                    if ((lo & 0xF) == 0 && ((lo >> 2) & 3) == 0 && ((lo >> 5) & 0xF) == 0) continue;   // (reserved: an error block)
                    const uint32_t parts = (uint32_t)((lo >> 11) & 3) + 1;
                    uint32_t cem;
                    if (parts == 1) cem = (uint32_t)((lo >> 13) & 0xF);
                    else {
                        const uint32_t f = (uint32_t)((lo >> 23) & 0x3F);
                        if (f & 3) { opaque = false; break; }   // (modes differ by partition: not followed, taken as alpha)
                        cem = f >> 2;
                    }
                    if (!(cem == 0 || cem == 1 || cem == 6 || cem == 8 || cem == 9)) opaque = false;
                }
                std::lock_guard lk(smu);
                n_all++, mb_all_b += px * x.layers;
                if (opaque) n_opaque++, mb_opaque_b += px * x.layers;
                scan_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - s0).count();
                if (n_all % 64 == 0)
                    logf("vk: ASTC alpha scan: %llu textures kept as BC3 (%llu MB), %llu of them with no alpha in their blocks (%llu MB: "
                         "%llu MB less as BC1); %.1f ms of scans", (unsigned long long)n_all, (unsigned long long)(mb_all_b >> 20),
                         (unsigned long long)n_opaque, (unsigned long long)(mb_opaque_b >> 20), (unsigned long long)(mb_opaque_b >> 21),
                         scan_ns / 1e6);
            }
        }
    }
    const VkFormatProperties fp = format_props(x.format);
    x.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) x.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImageCreateFlags flags = 0;
    if (depth) {
        x.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    } else if (!is_bc(x.format) && !is_astc(x.format)) {
        // (any format of the class may be a view: attachments and storage where one of them can)
        flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        x.usage |= VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (x.samples == VK_SAMPLE_COUNT_1_BIT) x.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    } else {
        // Raw storage views address one compressed block per texel (8 or 16 bytes).
        flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT |
                 VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        const VkFormat raw = bpb == 8 ? VK_FORMAT_R32G32_UINT : VK_FORMAT_R32G32B32A32_UINT;
        VkImageFormatProperties limits{};
        // (asked without STORAGE: AMD's driver checks that against the compressed format and says no, though it makes
        // the image and its raw views (RX 6600 XT, amdvlk); without them the game's BC encoders wrote nowhere and
        // Link's clothes showed stale blocks. If the image is then refused, it is made again without)
        if ((format_props(raw).optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) &&
            vkGetPhysicalDeviceImageFormatProperties(dev.physical, x.format, x.type, VK_IMAGE_TILING_OPTIMAL,
                x.usage, flags, &limits) == VK_SUCCESS)
            x.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        // (and colour attachment views, raw too. OoT renders the slices of two 64^3 BC4 noise volumes
        // as RGBA16UI targets, one texel a block (53509044401d78d2, while an area loads). Without the usage those views were not
        // made, the volumes stayed zero, and the foliage's dithered LOD crossfade, which reads them, left trees bare at mid
        // distance. 3D images take the usage on the driver's word for the 2D one: the query does not cover
        // 2D_ARRAY_COMPATIBLE's per-slice attachment views)
        // (relink, issue 21: only for the raw views of before, RX_VK_RAW_TARGET_VIEWS=1: a plain image stands in for it as the
        // attachment now, stand_in_view above)
        if (!stand_ins_on() && (format_props(raw).optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            // (asked with the flags a 3D image is made with below; a refused image is made again without the usage)
            const VkImageCreateFlags asked = flags | (x.type != VK_IMAGE_TYPE_3D ? 0u
                : VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT | (dev.view_2d_of_3d ? VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT : 0u));
            const VkResult r = vkGetPhysicalDeviceImageFormatProperties(dev.physical, x.format, x.type, VK_IMAGE_TILING_OPTIMAL,
                x.usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, asked, &limits);
            if (r == VK_SUCCESS || x.type == VK_IMAGE_TYPE_3D) x.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            static int told;
            if (r != VK_SUCCESS && told++ < 4)
                logf("vk: BC image %ux%ux%u (vk %d) as a raw colour attachment: the driver says %d%s", x.width, x.height, x.depth,
                     (int)x.format, (int)r, x.type == VK_IMAGE_TYPE_3D ? " (3D: taken)" : "");
        }
    }
    if (x.type == VK_IMAGE_TYPE_2D && x.layers >= 6 && x.width == x.height && x.samples == VK_SAMPLE_COUNT_1_BIT)
        flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, x.cube = true;
    if (x.type == VK_IMAGE_TYPE_3D) {
        flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
        if (dev.view_2d_of_3d) flags |= VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT;
    }
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = flags;
    ci.imageType = x.type;
    ci.format = x.format;
    ci.extent = {x.width, x.height, x.depth};
    ci.mipLevels = x.levels;
    ci.arrayLayers = x.layers;
    ci.samples = x.samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = x.usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (x.sparse) {
        ci.flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
        bool ok = vkCreateImage(dev.device, &ci, nullptr, &x.image) == VK_SUCCESS;
        if (ok) {
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(dev.device, x.image, &mr);
            uint32_t n = 0;
            vkGetImageSparseMemoryRequirements(dev.device, x.image, &n, nullptr);
            std::vector<VkSparseImageMemoryRequirements> reqs(n);
            vkGetImageSparseMemoryRequirements(dev.device, x.image, &n, reqs.data());
            ok = false;
            for (const auto& r : reqs)
                if (r.formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) x.sparse_req = r, ok = true;
            x.sparse_align = mr.alignment;
            x.sparse_type = UINT32_MAX;
            for (uint32_t i = 0; i < dev.memory.memoryTypeCount && x.sparse_type == UINT32_MAX; i++)
                if ((mr.memoryTypeBits >> i & 1) && (dev.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                    x.sparse_type = i;
            ok = ok && x.sparse_type != UINT32_MAX && x.sparse_align;
            if (!ok) vkDestroyImage(dev.device, x.image, nullptr), x.image = VK_NULL_HANDLE;
        }
        if (!ok) {
            logf("vk: sparse image %ux%u x%u levels %u format %d not made", x.width, x.height, x.layers, x.levels,
                 (int)x.format);
            return nullptr;
        }
        x.tiles.resize((size_t)x.layers * x.levels);
        x.tail_bound.assign(x.layers, 0);
        logf("vk: texture %#llx %ux%u x%u levels %u (NVN %#x): sparse, layers made resident as they are written "
             "(blocks %ux%u, mip tail from level %u, %llu KB%s)",
             (unsigned long long)t->gpu, x.width, x.height, x.layers, x.levels, d.format,
             x.sparse_req.formatProperties.imageGranularity.width, x.sparse_req.formatProperties.imageGranularity.height,
             x.sparse_req.imageMipTailFirstLod, (unsigned long long)(x.sparse_req.imageMipTailSize >> 10),
             x.sparse_req.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT ? ", one for all layers" : " a layer");
    } else if (![&] {
                   if (recycle_on())   // (relink) a spare image of the same description first
                       for (size_t i = spares.size(); i-- > 0;)
                           if (same_image(spares[i].ci, ci)) {
                               x.image = spares[i].image, x.allocation = spares[i].allocation;
                               spare_bytes -= std::min(spare_bytes, spares[i].bytes);
                               spares.erase(spares.begin() + (ptrdiff_t)i);
                               st_recycled++;
                               return true;
                           }
                   st_fresh++;
                   // (relink, RX_VK_ASSET_POOL=1) the game's assets (ASTC and other block-compressed textures) apart from what
                   // is rendered (vk_vma.cpp image_pool_hint): long-lived textures and render targets remade at each
                   // dynamic-resolution step shared 128 MB blocks, which kept ~1.9 GB free and counted (hs195)
                   image_pool_hint = (astc || is_bc(vf) || is_astc(vf)) ? 1 : 0;
                   // (relink-amd: a block-compressed format the device makes no storage image of: made without that use)
                   // (a compressed image refused is made again without its raw attachment usage first, then
                   // without its raw storage usage; its raw views are then not made, as before)
                   const bool made = create_image(ci, x.image, x.allocation) ||
                                     ((ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && is_bc(x.format) &&
                                      (ci.usage &= ~VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, x.usage = ci.usage, create_image(ci, x.image, x.allocation))) ||
                                     ((ci.usage & VK_IMAGE_USAGE_STORAGE_BIT) && (is_bc(x.format) || is_astc(x.format)) &&
                                      (ci.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT, x.usage = ci.usage, create_image(ci, x.image, x.allocation)));
                   image_pool_hint = 0;
                   return made;
               }()) {
        static int logged;
        if (logged++ < 16)
            logf("vk: image %ux%ux%u x%u levels %u format %d (NVN %#x) not made", x.width, x.height, x.depth, x.layers,
                 x.levels, (int)x.format, d.format);
        return nullptr;
    }
    if (!x.sparse) x.ci = ci;   // (relink: its image may be recycled once the texture goes)
    // what it costs: the level chain's texels
    uint64_t px = 0;
    for (uint32_t l = 0; l < x.levels; l++)
        px += (uint64_t)std::max(1u, x.width >> l) * std::max(1u, x.height >> l) * std::max(1u, x.depth >> l);
    const uint32_t texel = x.bc || is_bc(x.format) ? 1 : astc ? 4 : std::max(1, from ? (from == 3 ? 4 : from == 6 ? 8 : 16) : bpb);
    x.bytes = x.sparse ? 0 : px * x.layers * texel * x.samples;   // (a sparse image's: as its layers are bound)
    // (the budget counts what the allocator gave it: the texels' 8% short of that over a scene's 2000 textures, 3228 MB counted for 3504
    // MB held, and a budget of 4035 MB took 4300. RX_VK_COUNT_BY_ESTIMATE=1: the texels)
    static const bool by_estimate = getenv("RX_VK_COUNT_BY_ESTIMATE") != nullptr;
    if (!x.sparse && !by_estimate) x.pad = std::max(x.bytes, allocation_size(x.allocation)) - x.bytes;
    total_bytes += x.bytes + x.pad;
    InitRedirect redirect;   // (a parallel replay's worker: into the earliest open segment's init command buffer)
    // into GENERAL, and cleared (a target the game renders into before writing it all reads zeros, not garbage)
    VkCommandBuffer cmd = upload_cmd();
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = x.image;
    b.subresourceRange = {x.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
    if (depth) {
        const VkClearDepthStencilValue z{0.0f, 0};
        vkCmdClearDepthStencilImage(cmd, x.image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &b.subresourceRange);
    } else if (!is_bc(x.format) && !is_astc(x.format)) {
        const VkClearColorValue z{};
        vkCmdClearColorImage(cmd, x.image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &b.subresourceRange);
    }
    if (!is_bc(x.format) && !is_astc(x.format)) {
        // (the clear finished before anything after it in this command buffer writes the image: the upload of its contents
        // comes right after, a copy into the same image. Two transfer writes with no barrier between them may run in either
        // order; NVIDIA's ran in order, AMD's (a fast clear) landed last, so a texture uploaded in the recording that made it
        // read zeros there. The menus' text is that case: the CPU writes each string's letters into a new R8 texture, which is
        // drawn once into the string's label, so every menu and title text was blank on AMD cards)
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier2(cmd, &di);
    }
    Texture* p = tex.get();
    redirect.done();
    static uint32_t ids;
    p->id = ++ids;
    // (relink: a drawn texture evicted from this storage, its texels parked in system memory: copied back, after the clear above,
    // which a parallel replay's worker recorded into an earlier segment's init. park_restore)
    park_restore(*p, upload_cmd(), frame_no);
    p->first_seen = frame_no;
    st_made++;
    if (storage_spans_frame != ~0ull)   // (texture_storage_overlaps, once it is in use: RX_VK_WB_LAZY)
        storage_recent.push_back({p->gpu, p->gpu + std::max<uint64_t>(p->guest_size, 1)});
    if (tl_prefetching) p->prefetched_frame = frame_no;
    else if (!pf_evicted_gpu.empty() && pf_evicted_gpu.erase(p->gpu)) st_pf_remade++;
    {   // (relink, diagnostic: RX_VK_LOG_PREFETCH=1) a frame that makes many textures: how long before had each been registered
        static const bool on = getenv("RX_VK_LOG_PREFETCH") != nullptr;
        static uint64_t at_frame = ~0ull;
        static int64_t hist[8], mb[8], n;
        static int logged;
        if (on) {
            if (frame_no != at_frame) {
                if (n >= 40 && logged++ < 60)
                    logf("vk: frame %llu made %lld textures; registered before by 0 frames: %lld, 1-4: %lld, 5-30: %lld, 31-120: %lld, "
                         "121-600: %lld, over 600: %lld, never: %lld", (unsigned long long)at_frame, (long long)n,
                         (long long)hist[0], (long long)hist[1], (long long)hist[2], (long long)hist[3], (long long)hist[4], (long long)hist[6],
                         (long long)hist[5]);
                at_frame = frame_no, n = 0;
                std::fill(std::begin(hist), std::end(hist), 0), std::fill(std::begin(mb), std::end(mb), 0);
            }
            const uint64_t r = texture_first_registered(p->gpu);
            const uint64_t d = r == ~0ull || r > frame_no ? ~0ull : frame_no - r;
            const int b = d == ~0ull ? 5 : d == 0 ? 0 : d <= 4 ? 1 : d <= 30 ? 2 : d <= 120 ? 3 : d <= 600 ? 4 : 6;
            hist[b]++, mb[b] += (int64_t)(p->bytes >> 20), n++;
        }
    }
    p->key_layout = key.layout, p->key_cls = key.cls;
    {   // (another image at this storage: what tells them apart; content one renders the other does not see)
        static int told;
        auto [a, e] = by_gpu.equal_range(p->gpu);
        for (auto it = a; it != e && told < 80; ++it) {
            const Texture* o = it->second;
            told++;
            logf("vk: texture #%u at %#llx beside #%u: %ux%ux%u x%u levels %u layout %#x class %#x NVN %#x target %d, "
                 "the other %ux%ux%u x%u levels %u layout %#x class %#x NVN %#x target %d%s",
                 p->id, (unsigned long long)p->gpu, o->id, p->width, p->height, p->depth, p->layers, p->levels,
                 key.layout, key.cls, d.format, d.target, o->width, o->height, o->depth, o->layers, o->levels,
                 o->key_layout, o->key_cls, o->nvn_format, o->d.target, o->gpu_written ? " (rendered)" : "");
        }
    }
    textures.emplace(key, std::move(tex));
    by_gpu.emplace(p->gpu, p);
    watch_tex(p, "made");
    if (remade_log_on()) {   // (one evicted not long ago, made again)
        std::lock_guard lk(evicted_mu);
        auto ev = evicted_at.find(evicted_key(p->gpu, p->width, p->height, p->nvn_format));
        if (ev != evicted_at.end()) {
            const uint64_t ago = frame_no - ev->second.frame;
            if (ago < 600) {
                remade[p] = ago;
                static int told;
                if (told++ < 300)
                    logf("vk: texture #%u %#llx %ux%u NVN %#x made again %llu frames after it was evicted (%s then)", p->id,
                         (unsigned long long)p->gpu, p->width, p->height, p->nvn_format, (unsigned long long)ago,
                         ev->second.rendered ? "rendered" : "not rendered");
            }
            evicted_at.erase(ev);
        }
    }
    static int logged;
    if (logged++ < 40 || textures.size() % 500 == 0 || p->bytes > (64ull << 20))
        logf("vk: texture %#llx %ux%ux%u x%u levels %u NVN %#x -> vk %d%s (%zu textures, %llu MB)",
             (unsigned long long)p->gpu, p->width, p->height, p->depth, p->layers, p->levels, d.format, (int)p->format,
             astc ? " (ASTC decoded)" : "", textures.size(), (unsigned long long)(total_bytes >> 20));
    return p;
}

} // namespace

bool prompt_tex_shape(const Texture& t) {
    return t.format == VK_FORMAT_BC4_UNORM_BLOCK && t.type == VK_IMAGE_TYPE_2D && t.width == prompt_tex::kSize &&
           t.height == prompt_tex::kSize && t.depth == 1 && t.levels == 1 && t.layers == 1 && !t.skip && !t.sparse && !t.astc &&
           !t.bc && t.bpb == 8 && t.block_w == 4 && t.block_h == 4;
}

bool ocarina_tex_shape(const Texture& t) {
    return t.astc && t.type == VK_IMAGE_TYPE_2D && t.width == ocarina_tex::kSize && t.height == ocarina_tex::kSize &&
           t.depth == 1 && t.levels == 1 && t.layers == 1 && !t.skip && !t.sparse && !t.bc && t.block_w == 4 &&
           t.block_h == 4;
}

std::atomic<uint64_t> work_epoch{0};
namespace {
// (each thread's own: the display thread's present records barriers too)
thread_local VkCommandBuffer last_barrier_cmd = VK_NULL_HANDLE;   // (the command buffer this thread's last full barrier went into, and the work count then)
thread_local uint64_t last_barrier_epoch = 0;
std::atomic<int64_t> st_barriers_made{0}, st_barriers_left_out{0};
} // namespace
void barrier_stats(int64_t* made, int64_t* left_out) {
    *made = st_barriers_made.load(std::memory_order_relaxed), *left_out = st_barriers_left_out.load(std::memory_order_relaxed);
}

// (relink) A full barrier right after another one on the same command buffer, no command that does or orders GPU work in between
// (vk_work.h counts them), orders nothing the first did not: left out. The game's own barrier (end of a pass), then the next pass's
// start barrier, then a dispatch's, were two or three in a row. RX_VK_BARRIER_DEDUPE_OFF=1: all recorded, as before.
void full_barrier(VkCommandBuffer cmd, const char* why) {
    static const bool off = getenv("RX_VK_BARRIER_DEDUPE_OFF") != nullptr;
    const bool dedupe = !off && !par_active.load(std::memory_order_relaxed);   // (a parallel replay's threads share command buffers and the count)
    if (dedupe && cmd == last_barrier_cmd && work_epoch.load(std::memory_order_relaxed) == last_barrier_epoch) {
        st_barriers_left_out.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    st_barriers_made.fetch_add(1, std::memory_order_relaxed);
    GprofSpan gp(cmd, why);   // (RX_VK_PASS_TIMING: what a barrier costs the GPU that has nothing left to wait for)
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
    last_barrier_cmd = cmd, last_barrier_epoch = work_epoch.load(std::memory_order_relaxed);
}

// (relink) Scene changes made hundreds of textures in one frame (leaving the house: 562 textures in frame 2702, the way to
// Saria: 329, then 431 at her cutscene): the replay and the GPU's ASTC decodes took that frame to 60-110 ms. Nearly all of them
// had been registered by the game more than 30 frames before their first draw (hs176, RX_VK_LOG_PREFETCH). So each new
// registered texture object is queued (vk_bank.cpp) and, at the start of a recording, once a frame, a few compressed ones
// (ASTC, BC: the game's assets, never its render targets) are made and uploaded now, into this recording's uploads. A texture
// the game writes later is uploaded again at its next use, as any other (the page marks). Not past 88% of the VRAM the driver
// allows. RX_VK_PREFETCH=<textures a frame> (6 tried), unset or 0: off. OFF BY DEFAULT: hs177 made 1542 ahead, yet the bursts
// stayed: the game registers a whole area's textures at its load (the bursts' were registered over 600 frames before, hs178),
// and at the outdoor load VRAM was 6.9 of 7.26 GB (render targets, the pools' mirrors and shadows): 1489 textures were evicted
// at once, the ones made ahead with them; the extra work a frame made the forest worse (1.55 repeats/s against 0.75)
int64_t st_prefetched, st_prefetch_bytes;
void texture_prefetch_some() {
    static const int per_frame = getenv("RX_VK_PREFETCH") ? atoi(getenv("RX_VK_PREFETCH")) : 0;
    if (per_frame <= 0) return;
    static uint64_t done_frame = ~0ull;
    if (frame_no == done_frame || frame_no < 300) return;
    done_frame = frame_no;
    {
        // (RX_VK_PREFETCH_MAX_PCT: the share of what the driver allows past which it waits, default 88)
        static const uint64_t pct = getenv("RX_VK_PREFETCH_MAX_PCT") ? (uint64_t)std::clamp(atoi(getenv("RX_VK_PREFETCH_MAX_PCT")), 50, 97) : 88;
        uint64_t used = 0, allowed = 0, block_free = 0;
        if (vram_usage(&used, &allowed, &block_free) && used > allowed / 100 * pct) return;
    }
    const int64_t made0 = (int64_t)st_made, bytes0 = st_bytes;
    const auto t0 = std::chrono::steady_clock::now();
    nvn_tex t;
    for (int tries = 0; tries < per_frame * 16 && (int64_t)st_made - made0 < per_frame && st_bytes - bytes0 < (8ll << 20); tries++) {
        if (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(3)) break;
        if (!texture_prefetch_pop(&t)) break;
        const VkFormat f = vk_format(t.d.format).format;
        if (!is_astc(f) && !is_bc(f)) { st_pf_skipped_fmt++; continue; }
        if (t.d.target != NVN_TEXTURE_TARGET_2D && t.d.target != NVN_TEXTURE_TARGET_2D_ARRAY && t.d.target != NVN_TEXTURE_TARGET_CUBEMAP)
            continue;
        tl_prefetching = true;
        texture_get(&t, true);
        tl_prefetching = false;
    }
    st_prefetched += (int64_t)st_made - made0, st_prefetch_bytes += st_bytes - bytes0;
    if (frame_no % 600 == 0)
        logf("vk: textures made ahead of their first draw: %lld (%lld MB uploaded); drawn later %lld (after <60 presents %lld, <600 %lld, "
             "<3600 %lld, more %lld), evicted before any draw %lld, made again by a draw after that %lld; skipped for their format %lld",
             (long long)st_prefetched, (long long)(st_prefetch_bytes >> 20), (long long)st_pf_hits, (long long)st_pf_lead[0],
             (long long)st_pf_lead[1], (long long)st_pf_lead[2], (long long)st_pf_lead[3], (long long)st_pf_evicted, (long long)st_pf_remade,
             (long long)st_pf_skipped_fmt);
}
void texture_begin_recording(VkCommandBuffer upload, uint64_t value) {
    last_barrier_cmd = VK_NULL_HANDLE;   // (a new recording: its command buffers start afresh, whatever their handles held)
    up_cmd = upload;
    if (value != rec_value) epoch++;   // (a submission's parts check a texture's memory once: nothing is collected between)
    rec_value = value;
    up_used = false;
    memory_table_begin();
    memory_rb_recording_begun();   // (which readback pages its uploads may refresh: memory_rb_refresh)
    texture_async_install();   // (igpu-fix: the background decodes done, copied in)
}
VkCommandBuffer upload_command_buffer() {
    return upload_cmd();
}
bool texture_uploads_recorded() {
    if (memory_rb_refresh(up_cmd)) up_used = true;   // (PR 430: readback pages from guest memory, last of the uploads)
    memory_table_flush();   // (vk_memory.cpp: the page table's changes, after this recording's mirror copies)
    if (up_used) full_barrier(up_cmd);   // (before the recording that reads them)
    return up_used;
}

int view_nvn_format(const nvn_tex* t, const nvn_view* v) {
    return v && v->set_format ? v->format : t->d.format;
}
unsigned view_level(const nvn_view* v) {
    return v && v->set_levels ? v->base_level : 0;
}
unsigned image_level(const Texture* tex, unsigned level) {
    return level > tex->skip ? std::min(level - tex->skip, tex->levels - 1) : 0;
}
unsigned view_layer(const nvn_view* v) {
    return v && v->set_layers ? v->min_layer : 0;
}

// (relink, issue 47) a texture just made at the storage of a drawn texture evicted with its texels (lost_note). Made to be sampled,
// nothing has drawn it, and the CPU has not written that storage since: what it shows is not what the GPU drew there
static void lost_made(Texture& t, bool for_sampling) {
    if (!lost_n.load(std::memory_order_relaxed)) return;
    Lost l;
    {
        std::lock_guard lk(lost_mu);
        auto it = lost_at.find(evicted_key(t.gpu, t.width, t.height, t.nvn_format));
        if (it == lost_at.end()) return;
        l = it->second;
        lost_at.erase(it);
        lost_n.store(lost_at.size(), std::memory_order_relaxed);
    }
    static thread_local Ranges since;
    if (!for_sampling || (t.guest && t.gpu < (1ull << 40) && texture_dirty(t, l.gen, since))) {
        st_lost_drawn++;   // (drawn into first, or the game wrote new texels there)
        return;
    }
    const int64_t n = ++st_lost_sampled;
    if (n <= 100 || n % 100 == 0)
        logf("vk: texture #%u %#llx %ux%u NVN %#x made again %llu frames after its eviction and sampled before any draw: the "
             "texels the GPU drew are gone (%s; %lld so far)", t.id, (unsigned long long)t.gpu, t.width, t.height, t.nvn_format,
             (unsigned long long)(frame_no - l.frame), kLostWhy[l.why], (long long)n);
}

Texture* texture_get(const nvn_tex* t, bool for_sampling) {
    PROF_HOT(PROF_TEXGET);
    if (!t || !t->gpu || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return nullptr;
    const VkFormatInfo fi = vk_format(t->d.format);
    if (fi.format == VK_FORMAT_UNDEFINED) {
        static int seen[256];
        if (t->d.format >= 0 && t->d.format < 256 && seen[t->d.format]++ < 2)
            logf("vk: NVN format %#x has no Vulkan format: its textures are left out", t->d.format);
        return nullptr;
    }
    int bw = 1, bh = 1;
    const int bpb = nvn_block_size(t->d.format, &bw, &bh);
    if (bpb <= 0) return nullptr;
    Key k{};
    k.gpu = t->gpu;
    k.target = (uint32_t)t->d.target;
    // (a cube map and a 2D array of 6 layers over the same storage are one image; MS targets stay apart)
    if (k.target == NVN_TEXTURE_TARGET_CUBEMAP) k.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    if (k.target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY) k.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    if (k.target == NVN_TEXTURE_TARGET_RECTANGLE) k.target = NVN_TEXTURE_TARGET_2D;
    k.width = t->d.width, k.height = t->d.height;
    k.depth = t->d.target == NVN_TEXTURE_TARGET_CUBEMAP ? 6 : t->d.depth;
    if (k.target == NVN_TEXTURE_TARGET_2D) k.depth = 1;
    k.levels = std::max(1u, t->d.levels);
    k.samples = std::max(1, t->d.samples);
    k.layout = nvn_tex_is_linear(&t->d) ? 0x80000000u | (t->d.stride ? t->d.stride : host->tex_linear_stride(&t->d))
                                        : t->L.tileH | t->L.tileD << 4;
    k.cls = format_class(fi.format, t->d.format, bpb, fi.astc);
    Texture* tex;
    auto it = textures.find(k);
    if (it == textures.end()) {
        tex = create(k, t, fi.format, fi.astc, bw, bh, bpb);
        if (!tex) return nullptr;
        lost_made(*tex, for_sampling);   // (issue 47: at the storage of a drawn texture evicted with its texels)
        static const int64_t log_from = getenv("RX_VK_LOG_MADE") ? atoll(getenv("RX_VK_LOG_MADE")) : -1;
        static int made_logged;
        if (log_from >= 0 && (int64_t)frame_no >= log_from && made_logged++ < 300) {
            auto [a, e] = by_gpu.equal_range(tex->gpu);
            int others = 0;
            for (auto it = a; it != e; ++it) others += it->second != tex;
            logf("vk: made #%u %#llx %ux%ux%u x%u levels %u NVN %#x target %d tileH %u, first %s; %d other images at it",
                 tex->id, (unsigned long long)tex->gpu, t->d.width, t->d.height, t->d.depth, tex->layers, t->d.levels,
                 t->d.format, t->d.target, t->L.tileH, for_sampling ? "sampled" : "rendered", others);
        }
    } else {
        tex = it->second.get();
    }
    return texture_touch(tex, for_sampling);
}

uint64_t texture_destroy_generation() {
    return destroy_gen;
}

uint32_t texture_epoch() {
    return epoch;
}

Texture* texture_touch(Texture* tex, bool for_sampling) {
    if (!tex->drawn && !tl_prefetching) {
        tex->drawn = true;
        if (tex->prefetched_frame) {
            const uint64_t lead = frame_no - tex->prefetched_frame;
            st_pf_hits++, st_pf_lead[lead < 60 ? 0 : lead < 600 ? 1 : lead < 3600 ? 2 : 3]++;
        }
    }
    tex->last_frame = frame_no;
    tex->last_value = rec_value;
    if (!for_sampling) return tex;
    // (relink, 12/11) A finalized image the GPU drew that the operation being replayed is about to write (a draw's own
    // render target bound as one of its textures too, a copy's or a texture clear's destination): left as it is. Below, such an
    // image whose storage was written since it was finalized is uploaded from the game's memory; the marks on a transient
    // target's storage are the GPU's own (the heap it lives in), and the game's memory has none of its texels. OoT's linear
    // depth (1536 x 864 R32F, program f8c237d19f90b5fb) is finalized every frame, made again at the same place, cleared, then
    // drawn with itself among the draw's textures; now and then the game leaves the clear out, the draw's texture was then the
    // first thing to touch the image, and what the memory held went over last frame's depth right before the draw: where the
    // draw did not cover it, the lighting read that, and the whole scene went black for a frame, the HUD alone left (the
    // Market's gate, a second after the camera starts to turn: 2 of 9 recorded passes, hs1771 / hs1787; the uploads themselves
    // 2-3 times in EVERY pass, the serial replay's too; trace: upl_3189_passes.txt, hs1790). On the console that memory still
    // holds the image. RX_VK_UPLOAD_OVER_TARGET=1: uploaded, as before
    if (tl_write_n && tex->gpu_written && tex->released) {
        static const bool as_before = getenv("RX_VK_UPLOAD_OVER_TARGET") != nullptr;
        for (int i = 0; i < tl_write_n && !as_before; i++)
            if (tl_write_targets[i] == tex) {
                static std::atomic<int64_t> n{0};
                const int64_t k = ++n;
                if (k <= 6 || k % 500 == 0)
                    logf("vk: texture #%u %#llx %ux%u NVN %#x the GPU drew, finalized, about to be written again: not uploaded "
                         "over from the game's memory (%lld so far)", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height,
                         tex->nvn_format, (long long)k);
                if (pass_trace_on())
                    trace_line("KEPT (write target) #%u %#llx %ux%u f%#x", tex->id, (unsigned long long)tex->gpu, tex->width,
                               tex->height, tex->nvn_format);
                return tex;
            }
    }
    // contents: from guest memory unless the GPU wrote the image (then it is the content, unless the texture was
    // finalized since and the CPU writes its memory again). What the CPU writes into it after the GPU's write is taken
    // all the same, those ranges alone, the rest staying the GPU's: Eden's texture cache takes a CPU write over the
    // GPU's contents, and MKW's font cache is cleared on the GPU with its glyphs written by the CPU as text appears
    // (the menus were missing every letter added later). Only whole pages of its storage: a write to another variable
    // sharing an edge page once re-uploaded garbage over a drawn LUT (the rainbow sky). Opt-in (RX_VK_CPU_OVER_GPU=1): transient render targets share memory the CPU writes for other things, and took that over their texels, and the menus' letters stayed missing with it.
    if (tex->gpu_written && !tex->released) {
        // (relink) and a texture the GPU only cleared: the game's font cache, whose letters the CPU writes as text appears. Its menu text
        // went missing at random, whenever the clear reached the image first
        static const bool take = getenv("RX_VK_CPU_OVER_GPU") != nullptr;
        if ((!take && !tex->only_cleared) || tex->checked_epoch == epoch) return tex;
        tex->checked_epoch = epoch;
        static thread_local Ranges cpu, inner;
        if (!texture_dirty(*tex, std::max(tex->upload_gen, tex->gpu_gen), cpu)) return tex;
        const uint64_t first = (0x1000 - (tex->gpu & 0xFFF)) & 0xFFF;
        const uint64_t last = ((tex->gpu + tex->guest_size) & ~0xFFFull) - tex->gpu;
        inner.clear();
        uint64_t bytes = 0;
        for (const auto& r : cpu) {
            const uint64_t a = std::max<uint64_t>(r.first, first), b = std::min<uint64_t>(r.second, last);
            if (a < b) inner.push_back({a, b}), bytes += b - a;
        }
        const uint32_t gen = memory_generation();
        if (!inner.empty() && upload(*tex, &inner)) {
            tex->upload_value = rec_value, tex->upload_seg = tl_seg;
            static int logged;
            if (logged++ < 20)
                logf("vk: texture %#llx %ux%u x%u NVN %#x: %llu KB the CPU wrote after the GPU taken", (unsigned long long)tex->gpu,
                     tex->width, tex->height, tex->layers, tex->nvn_format, (unsigned long long)(bytes >> 10));
        }
        tex->upload_gen = gen;
        return tex;
    }
    if (tex->keytex_wait && !tex->gpu_written) {   // (relink: a HUD cross letter or an ocarina note uploaded before its
                                                   // family was known: prompt_tex.h, ocarina_tex.h)
        const int s = ocarina_tex_shape(*tex) ? ocarina_tex_state() : prompt_tex_state();
        if (s >= 0) {
            tex->keytex_wait = false;
            if (s > 0) {   // (uploaded again, whole: replaced now)
                tex->checked_epoch = epoch;
                const uint32_t gen = memory_generation();
                if (upload(*tex, nullptr)) tex->upload_value = rec_value, tex->upload_seg = tl_seg, tex->upload_gen = gen;
                return tex;
            }
        }
    }
    {   // (RX_VK_REUPLOAD_DIM=<w>x<h> (debugging): textures that size uploaded whole again every frame: is what a
        // sampled texture misses in guest memory, unseen by the write tracking, or not there at all?)
        static uint32_t rw = 0, rh = 0;
        static const bool parsed = [] {
            if (const char* e = getenv("RX_VK_REUPLOAD_DIM")) sscanf(e, "%ux%u", &rw, &rh);
            return true;
        }();
        (void)parsed;
        static thread_local uint64_t last;
        if (rw && tex->width == rw && tex->height == rh && tex->uploaded && tex->checked_epoch != epoch &&
            last != frame_no) {
            last = frame_no;
            tex->checked_epoch = epoch;
            upload(*tex, nullptr);
            return tex;
        }
    }
    if (tex->uploaded && tex->upload_value == rec_value && tex->upload_seg > tl_seg) {
        // (a parallel replay: uploaded in this submission by a segment after this one, which reads it first in stream
        // order: uploaded again, the same data, in this segment's uploads)
        upload(*tex, nullptr);
        tex->upload_seg = tl_seg;
        return tex;
    }
    if (tex->uploaded && tex->checked_epoch == epoch) return tex;
    tex->checked_epoch = epoch;
    static thread_local Ranges dirty;
    static const bool no_partial = getenv("RX_VK_NO_PARTIAL") != nullptr;   // (A/B: whole re-uploads)
    // (a buffer the GPU wrote over its storage, done since: all of it again; the tiles of MKW's terrain are filled so
    // and stayed the flat placeholder they were made with)
    const bool gpu_dirty = tex->uploaded && gpu_wrote_into(*tex);
    const bool partial = !no_partial && !gpu_dirty && tex->uploaded && !tex->gpu_written && !tex->released;
    // (a texture the GPU drew and the game finalized: only what the CPU wrote since then. Its memory never got the
    // GPU's texels, and a write before (another variable in the same page) re-uploaded garbage over a drawn LUT:
    // the rainbow sky)
    const uint32_t since = tex->gpu_written && tex->released ? std::max(tex->upload_gen, tex->release_gen) : tex->upload_gen;
    if (tex->gpu_written && tex->released && frame_no > tex->last_written + 60) {
        // (relink: one the game finalized, sampled again well after it was drawn: what the eviction keeps them for)
        static std::unordered_set<uint32_t> told;
        if (told.size() < 200 && told.insert(tex->id).second)
            logf("vk: texture #%u %#llx %ux%u x%u NVN %#x the GPU drew, finalized by the game, sampled again at frame %llu (drawn at "
                 "%llu)", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->layers, tex->nvn_format,
                 (unsigned long long)frame_no, (unsigned long long)tex->last_written);
    }
    if (tex->uploaded && !gpu_dirty && !texture_dirty(*tex, since, dirty)) return tex;
    const uint32_t gen = memory_generation();
    // (storage render targets took last, which the CPU has not written since: nothing to upload, the memory holds
    // nothing the GPU's images did not replace. The game's transient heaps move with the dynamic resolution, and a
    // render target sampled before it is rendered at its new address (the culling reads last frame's shadow map)
    // was unswizzled from that memory: 55 MB for the 3072 x 3072 x 3 shadow map, frame after frame. Not "storage
    // the write watch never saw written": the game fills memory before it makes a pool of it.)
    static const bool upload_all = getenv("RX_VK_UPLOAD_ALL") != nullptr;   // (A/B: such storage uploaded too)
    // (relink, issue 10) only for a format the GPU can draw into (drawable_format above); RX_VK_RT_SKIP_ANY_FORMAT=1: any, as before
    static const bool any_format = getenv("RX_VK_RT_SKIP_ANY_FORMAT") && atoi(getenv("RX_VK_RT_SKIP_ANY_FORMAT")) != 0;
    uint32_t owned = !tex->uploaded && !upload_all ? gpu_owned_since(tex->gpu, tex->guest_size) : 0;
    if (owned && !any_format && !drawable_format(*tex)) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 30) {
            std::string drawn;   // (the textures the GPU wrote that lie in its storage now, if any: issue 47's question)
            texture_describe_written(tex->gpu, tex->guest_size, drawn);
            logf("vk: texture #%u %#llx %ux%u NVN %#x is block-compressed: uploaded from memory although render targets used its "
                 "storage;%s", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->nvn_format,
                 drawn.empty() ? " no texture the GPU wrote lies there now" : drawn.c_str());
        }
        owned = 0;
    }
    if (owned && !remade_skip_old()) {   // (one evicted that came from memory: uploaded from it again. Above)
        std::lock_guard lk(from_memory_mu);
        auto e = evicted_from_memory.find(evicted_key(tex->gpu, tex->width, tex->height, tex->nvn_format));
        if (e != evicted_from_memory.end() && e->second == tex->guest_size) {
            evicted_from_memory.erase(e);
            owned = 0;
            const uint64_t n = ++st_remade_uploaded;
            if (n <= 20 || n % 100 == 0)
                logf("vk: texture #%u %#llx %ux%u NVN %#x evicted, made again over storage render targets took: uploaded from "
                     "the game's memory (%llu so far)", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height,
                     tex->nvn_format, (unsigned long long)n);
        }
    }
    watch_tex(tex, owned ? "sampled, over rendered storage" : "sampled, uploaded");
    // (relink, issue 47, diagnosis) The terrain's normal tiles (260 x 260 RG8, NVN 0xd, a mip chain) are drawn by the GPU. One
    // made from memory instead, its first level all zero there, is a tile the game copied with the CPU from a drawn one, whose
    // texels were only in the image: the striped ground. Counted, the first 40 named
    if (!tex->uploaded && !tex->gpu_written && !owned && tex->nvn_format == 0xd && tex->width == 260 && tex->height == 260 &&
        tex->levels > 1) {
        static thread_local std::vector<uint8_t> probe;
        const uint64_t n = std::min<uint64_t>(tex->guest_size, 260ull * 260 * 2);
        const uint8_t* b = guest_bytes(tex->gpu, n, probe);
        bool zero = b != nullptr;
        for (uint64_t i = 0; zero && i < n; i += 8) {
            uint64_t w = 0;
            std::memcpy(&w, b + i, std::min<uint64_t>(8, n - i));
            zero = w == 0;
        }
        static std::atomic<int64_t> tiles{0}, zeros{0};
        const int64_t t = ++tiles, z = zero ? ++zeros : zeros.load();
        if (zero && z <= 40)
            logf("vk: terrain tile #%u %#llx made from memory that is all zero (frame %llu; %lld such of %lld tiles made from "
                 "memory)", tex->id, (unsigned long long)tex->gpu, (unsigned long long)frame_no, (long long)z, (long long)t);
        if (t % 50 == 0)   // (the count goes on after the 40 named: what a run is compared by)
            logf("vk: terrain tiles made from memory so far: %lld, %lld of them all zero (frame %llu)", (long long)t, (long long)z,
                 (unsigned long long)frame_no);
    }
    if (owned && !texture_dirty(*tex, owned, dirty)) {
        tex->uploaded = true;
        tex->upload_gen = gen;
        watch_tex(tex, "NOT uploaded (over storage the GPU rendered)");
        if (remade_log_on()) {   // (made again after its eviction, and sampled empty)
            std::lock_guard lk(evicted_mu);
            auto r = remade.find(tex);
            if (r != remade.end()) {
                static int told;
                if (told++ < 300)
                    logf("vk: texture #%u %#llx %ux%u NVN %#x, made again %llu frames after its eviction, sampled EMPTY "
                         "(storage the GPU rendered, not uploaded) at frame %llu", tex->id, (unsigned long long)tex->gpu,
                         tex->width, tex->height, tex->nvn_format, (unsigned long long)r->second,
                         (unsigned long long)frame_no);
                remade.erase(r);
            }
        }
        return tex;
    }
    if (partial && getenv("RX_VK_LOG_PARTIAL")) {
        static int logged;
        if (logged++ < 200) {
            char line[512];
            int n = snprintf(line, sizeof line, "vk: partial upload %#llx %ux%ux%u x%u levels %u NVN %#x size %llu flags %#x:",
                             (unsigned long long)tex->gpu, tex->width, tex->height, tex->depth, tex->layers, tex->levels,
                             tex->nvn_format, (unsigned long long)tex->guest_size, tex->d.flags);
            for (size_t i = 0; i < dirty.size() && i < 8 && n < 480; i++)
                n += snprintf(line + n, sizeof line - n, " [%#llx,%#llx)", (unsigned long long)dirty[i].first,
                              (unsigned long long)dirty[i].second);
            logf("%s", line);
        }
    }
    if (!tex->uploaded && tex->gpu >= (1ull << 40) && tex->page_map.empty()) {
        // (a sparse texture's mapping as it is uploaded first: its first check after does not take every page for
        // remapped, which uploaded the course maps twice)
        static thread_local Ranges first;
        texture_dirty(*tex, 0, first);
    }
    // (a sparse image, first or whole: only the storage ever written, not all of its gigabytes)
    const bool sparse_written = tex->sparse && !partial;
    if (sparse_written) texture_dirty(*tex, 0, dirty);
    if (tex->gpu_written) {   // (an image the GPU drew, finalized and sampled again: from guest memory, 400 lines)
        static int logged;
        uint64_t kb = 0;
        for (const auto& r : dirty) kb += (r.second - r.first) >> 10;
        if (logged++ < 400)
            logf("vk: upload over a drawn image: #%u %#llx %ux%ux%u x%u NVN %#x at present %llu (texture frame %llu), %s, "
                 "%llu KB dirty in %zu ranges%s", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->depth,
                 tex->layers, tex->nvn_format, (unsigned long long)(frame_no - 1), (unsigned long long)frame_no,
                 tex->released ? "finalized" : "live", (unsigned long long)kb, dirty.size(), gpu_dirty ? ", a GPU buffer wrote it" : "");
        // (relink, 12/11, diagnostic, RX_VK_PASS_TRACE=1: where in the frame's stream it falls, and the passes around it
        // written to upl_<frame>_passes.txt: vk_replay.cpp)
        if (pass_trace_on()) {
            trace_line("UPLOAD over drawn #%u %#llx %ux%u f%#x %s, %llu KB dirty%s, drawn at frame %llu, uploaded gen %u, "
                       "released gen %u, now gen %u", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->nvn_format,
                       tex->released ? "finalized" : "live", (unsigned long long)kb, gpu_dirty ? " (a GPU buffer wrote it)" : "",
                       (unsigned long long)tex->last_written, tex->upload_gen, tex->release_gen, gen);
            if (tex->width >= 1024 && kb >= 1024) upload_over_drawn_at.store(frame_no, std::memory_order_relaxed);
        }
    }
    const auto up0 = std::chrono::steady_clock::now();
    const int64_t astc_ns0 = st_astc_cpu_ns.load(), unsw_ns0 = st_unswizzle_ns, bc_ns0 = st_bc3_cpu_ns.load();
    const bool up_ok = upload(*tex, partial || sparse_written ? &dirty : nullptr);
    {   // (an upload over 15 ms: what it was, 60 of them)
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - up0).count();
        static int slow_logged;
        if (ms > 15.0 && slow_logged++ < 60) {
            uint64_t part = 0;
            if (partial) for (const auto& r : dirty) part += r.second - r.first;
            logf("vk: slow upload %.1f ms: #%u %#llx %ux%ux%u x%u levels %u NVN %#x%s%s, %llu of %llu KB%s", ms, tex->id,
                 (unsigned long long)tex->gpu, tex->width, tex->height, tex->depth, tex->layers, tex->levels,
                 tex->nvn_format, tex->astc ? " ASTC" : "", tex->bc ? " (BC3)" : "",
                 (unsigned long long)((partial ? part : tex->guest_size) >> 10), (unsigned long long)(tex->guest_size >> 10),
                 tex->uploaded ? " again" : "");
            logf("vk:   of which ASTC decode on the CPU %.1f ms, BC3 encode on the CPU %.1f ms, unswizzle on the CPU %.1f ms",
                 (st_astc_cpu_ns.load() - astc_ns0) / 1e6, (st_bc3_cpu_ns.load() - bc_ns0) / 1e6, (st_unswizzle_ns - unsw_ns0) / 1e6);
        }
    }
    if (up_ok) {
        tex->upload_value = rec_value, tex->upload_seg = tl_seg;
        // (its storage joins the submit-time capture: what the game writes into it after a submit is not taken for it)
        // (any size: the capture copies only the pages the CPU wrote, and the big CPU-streamed textures were read as the
        // game had rewritten them a frame or two later. RX_VK_TEX_CAPTURE_MAX_MB=<n>: only up to that, 8 before)
        static const uint64_t cap_max = getenv("RX_VK_TEX_CAPTURE_MAX_MB") ? (uint64_t)atoi(getenv("RX_VK_TEX_CAPTURE_MAX_MB")) << 20 : (2ull << 30);
        if (tex->gpu < (1ull << 40) && tex->guest_size < cap_max) memory_note_texture_upload(tex->gpu, tex->guest_size);
        if (verify_dim().first && tex->width == verify_dim().first && tex->height == verify_dim().second)
            tex->verify_hash = guest_hash(*tex, true);
        if (tex->uploaded) {
            static int logged;
            static std::unordered_map<uint64_t, int> big;
            if (logged++ < 20 || (tex->guest_size > (4u << 20) && big[tex->gpu]++ < 3)) {
                uint64_t part = 0, nz = 0, readable = 0;
                for (const auto& r : dirty) part += r.second - r.first;
                if (partial) {   // (what the CPU wrote: how much of it is not zero, and in which levels)
                    std::vector<uint8_t> b;
                    char lv[96] = "";
                    int lvn = 0;
                    for (const auto& r : dirty) {
                        b.resize((size_t)(r.second - r.first));
                        if (!host->gpu_read(tex->gpu + r.first, b.data(), b.size())) continue;
                        readable += b.size();
                        for (uint8_t c : b) nz += c != 0;
                        for (uint32_t l = 0; l < tex->levels && lvn < 90; l++) {
                            const uint64_t lo = host->tex_level_offset(&tex->d, l);
                            const uint64_t hi = l + 1 < tex->levels ? host->tex_level_offset(&tex->d, l + 1) : tex->guest_size;
                            if (r.first < hi && r.second > lo) lvn += snprintf(lv + lvn, sizeof lv - lvn, " L%u", l);
                        }
                    }
                    logf("vk:   (its written part: %llu of %llu KB readable, %llu bytes not zero; levels%s)",
                         (unsigned long long)(readable >> 10), (unsigned long long)(part >> 10), (unsigned long long)nz, lv);
                }
                logf("vk: texture %#llx %ux%ux%u x%u levels %u NVN %#x (%llu KB of storage) re-uploaded (its memory was "
                     "written; flags %#x): %s, %llu KB of it%s%s", (unsigned long long)tex->gpu, tex->width, tex->height,
                     tex->depth, tex->layers, tex->levels, tex->nvn_format, (unsigned long long)(tex->guest_size >> 10),
                     tex->d.flags, gpu_dirty ? "a GPU write into its storage" : partial ? "what the CPU wrote" : "whole",
                     (unsigned long long)((partial || sparse_written ? part : tex->guest_size) >> 10),
                     tex->gpu_written ? ", over what the GPU wrote" : "", tex->released ? " (finalized since)" : "");
            }
        }
        tex->uploaded = true;
        tex->upload_gen = gen;
        tex->gpu_written = false;
        tex->released = false;
    } else {
        tex->uploaded = true;   // (not retried every draw; a write to its memory tries again)
        tex->upload_gen = gen;
    }
    return tex;
}

VkImageView texture_view(Texture* tex, const nvn_tex* t, const nvn_view* v, VkImageViewType type, ViewUse use,
                         VkFormat* format_out, VkFormat force_format) {
    if (!tex) return VK_NULL_HANDLE;
    const int nf = view_nvn_format(t, v);
    VkFormat f = vk_format(nf).format;
    int from = 0;
    f = widened(f, &from);
    const bool depth = is_depth_format(tex->format);
    if (depth || f == VK_FORMAT_UNDEFINED) f = tex->format;
    if (tex->astc) f = (nf >= 0x87 && nf <= 0x94) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    if (tex->bc) {
        if (use != ViewUse::Sample) return VK_NULL_HANDLE;
        f = f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    }
    if (use == ViewUse::Storage) f = force_format != VK_FORMAT_UNDEFINED ? force_format : storage_view_format(f);
    if (use == ViewUse::Attachment && is_astc(f)) return VK_NULL_HANDLE;
    const uint32_t vl = view_level(v);
    uint32_t level0 = image_level(tex, vl);
    uint32_t nlevels = v && v->set_levels && v->nlevels ? (vl + v->nlevels > tex->skip ? vl + v->nlevels - tex->skip - level0 : 1)
                                                       : tex->levels - level0;
    nlevels = std::clamp<uint32_t>(nlevels, 1, tex->levels - level0);
    const uint32_t total_layers = tex->type == VK_IMAGE_TYPE_3D ? 1 : tex->layers;
    uint32_t layer0 = std::min(view_layer(v), total_layers - 1);
    uint32_t nlayers = v && v->set_layers && v->nlayers ? v->nlayers : total_layers - layer0;
    nlayers = std::clamp<uint32_t>(nlayers, 1, total_layers - layer0);
    VkImageAspectFlags aspect = tex->aspect;
    if (use != ViewUse::Attachment && aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
        aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (use == ViewUse::Attachment) {
        nlevels = 1, nlayers = 1;
        type = tex->type == VK_IMAGE_TYPE_1D ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D;
        // (a slice of a 3D target: a 2D view of it, 2D_ARRAY_COMPATIBLE, the slice as its layer)
        if (tex->type == VK_IMAGE_TYPE_3D) layer0 = std::min(view_layer(v), std::max(1u, tex->depth >> level0) - 1);
    } else if (use == ViewUse::Storage) {
        nlevels = 1;
        if (tex->type == VK_IMAGE_TYPE_3D) type = VK_IMAGE_VIEW_TYPE_3D, layer0 = 0, nlayers = 1;
        else if (type == VK_IMAGE_VIEW_TYPE_2D && nlayers > 1) nlayers = 1;
        else if (type == VK_IMAGE_VIEW_TYPE_1D && nlayers > 1) nlayers = 1;
    }
    // the shader's type over the image's: what Vulkan allows of them
    switch (type) {
    case VK_IMAGE_VIEW_TYPE_1D: case VK_IMAGE_VIEW_TYPE_1D_ARRAY:
        if (tex->type != VK_IMAGE_TYPE_1D) return VK_NULL_HANDLE;
        if (type == VK_IMAGE_VIEW_TYPE_1D) nlayers = 1;
        break;
    case VK_IMAGE_VIEW_TYPE_2D: case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
        if (tex->type == VK_IMAGE_TYPE_1D) return VK_NULL_HANDLE;
        if (tex->type == VK_IMAGE_TYPE_3D) {
            // (a 2D sample instruction over a 3D texture, as Eden's recompiler keeps the instruction's type: its first
            // slice, one level (VK_EXT_image_2d_view_of_3d). MKW reads a 64 x 64 x 64 texture so, which was sampled
            // as the dummy)
            if (use == ViewUse::Sample && dev.view_2d_of_3d) {
                type = VK_IMAGE_VIEW_TYPE_2D, nlevels = 1, layer0 = 0, nlayers = 1;
                break;
            }
            if (use != ViewUse::Attachment) return VK_NULL_HANDLE;
        }
        if (type == VK_IMAGE_VIEW_TYPE_2D) nlayers = 1;
        break;
    case VK_IMAGE_VIEW_TYPE_3D:
        if (tex->type != VK_IMAGE_TYPE_3D) return VK_NULL_HANDLE;
        layer0 = 0, nlayers = 1;
        break;
    case VK_IMAGE_VIEW_TYPE_CUBE: case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
        if (!tex->cube) return VK_NULL_HANDLE;
        if (type == VK_IMAGE_VIEW_TYPE_CUBE) nlayers = 6;
        else nlayers = std::max(6u, nlayers / 6 * 6);
        if (layer0 + nlayers > tex->layers) return VK_NULL_HANDLE;
        break;
    default: break;
    }
    if (tex->type == VK_IMAGE_TYPE_3D && use == ViewUse::Attachment) type = VK_IMAGE_VIEW_TYPE_2D;
    // (relink, issue 21) a compressed image as a raw colour target: a plain image stands in for it (stand_in_view)
    if (use == ViewUse::Attachment && is_bc(tex->format) && !is_bc(f) && stand_ins_on()) {
        if (format_out) *format_out = f;
        if (const VkImageView sv = stand_in_view(tex, f, level0, layer0)) return sv;
    }
    VkComponentMapping cm{};
    if (use == ViewUse::Sample) {
        const nvn_texdesc& d = t->d;
        unsigned sw[4] = {d.swizzle_r, d.swizzle_g, d.swizzle_b, d.swizzle_a};
        if (v && v->set_swizzle)
            for (int i = 0; i < 4; i++) sw[i] = v->swz[i];
        // (X formats read alpha as one)
        switch (nf) {
        case NVN_FORMAT_RGBX8: case NVN_FORMAT_RGBX8SN: case NVN_FORMAT_RGBX8UI: case NVN_FORMAT_RGBX8I:
        case NVN_FORMAT_RGBX16F: case NVN_FORMAT_RGBX16: case NVN_FORMAT_RGBX16SN: case NVN_FORMAT_RGBX16UI:
        case NVN_FORMAT_RGBX16I: case NVN_FORMAT_RGBX32F: case NVN_FORMAT_RGBX32UI: case NVN_FORMAT_RGBX32I:
        case NVN_FORMAT_RGBX8_SRGB: case NVN_FORMAT_BGRX8: case NVN_FORMAT_BGRX8_SRGB: case NVN_FORMAT_BGR5:
            for (unsigned& s : sw)
                if (s == NVN_TEXTURE_SWIZZLE_A) s = NVN_TEXTURE_SWIZZLE_ONE;
            break;
        default: break;
        }
        static const bool swap_9e5 = getenv("RX_VK_9E5_SWAP") != nullptr;   // (relink, diagnosis: R and B swapped)
        if (swap_9e5 && nf == NVN_FORMAT_RGB9E5F) std::swap(sw[0], sw[2]);
        cm = {component(sw[0]), component(sw[1]), component(sw[2]), component(sw[3])};
        static const bool log_swizzle = getenv("RX_VK_LOG_SWIZZLE") != nullptr;   // (relink: RGB9E5 and R11G11B10 views)
        static int swizzle_logged;
        if (log_swizzle && nf == NVN_FORMAT_RGB9E5F && swizzle_logged++ < 12)
            logf("vk: sampled view of #%u NVN %#x as vk %d: swizzle %u %u %u %u (descriptor %u %u %u %u, view %d)", tex->id,
                 nf, (int)f, sw[0], sw[1], sw[2], sw[3], d.swizzle_r, d.swizzle_g, d.swizzle_b, d.swizzle_a,
                 v && v->set_swizzle ? 1 : 0);
    }
    uint64_t key = mix((uint64_t)use, (uint64_t)type);
    key = mix(key, (uint64_t)f << 32 | aspect);
    key = mix(key, (uint64_t)level0 << 48 | (uint64_t)nlevels << 32 | (uint64_t)layer0 << 16 | nlayers);
    key = mix(key, (uint64_t)cm.r << 24 | (uint64_t)cm.g << 16 | (uint64_t)cm.b << 8 | cm.a);
    if (format_out) *format_out = f;
    auto it = tex->views.find(key);
    if (it != tex->views.end()) return it->second;
    const VkImageUsageFlags usage = use == ViewUse::Sample ? VK_IMAGE_USAGE_SAMPLED_BIT
                                  : use == ViewUse::Storage ? VK_IMAGE_USAGE_STORAGE_BIT
                                  : depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                          : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    const VkImageView view = make_view(tex, type, f, aspect, level0, nlevels, layer0, nlayers, cm, usage);
    if (!view) {
        static int logged;
        if (logged++ < 16)
            logf("vk: view of texture %#llx (vk %d) as vk %d type %d levels %u+%u layers %u+%u not made",
                 (unsigned long long)tex->gpu, (int)tex->format, (int)f, (int)type, level0, nlevels, layer0, nlayers);
    }
    tex->views[key] = view;
    return view;
}

bool texture_is_stand_in(Texture* tex, VkImageView view) {
    if (!tex || !view) return false;
    std::lock_guard lk(stand_in_mu);
    uint32_t layer = 0;
    return stand_in_of(tex, view, &layer) != nullptr;
}

bool texture_stand_in_copy(VkCommandBuffer cmd, Texture* tex, VkImageView view, bool into) {
    if (!tex || !view) return false;
    VkImage si = VK_NULL_HANDLE;
    uint32_t level = 0, layer = 0;
    {
        std::lock_guard lk(stand_in_mu);
        const Texture::StandIn* s = stand_in_of(tex, view, &layer);
        if (!s) return false;
        si = s->image, level = s->level;
    }
    const uint32_t w = std::max(1u, tex->width >> level), h = std::max(1u, tex->height >> level);
    const bool vol = tex->type == VK_IMAGE_TYPE_3D;
    // (the compressed image's level, its layer or slice; the stand-in's layer. Between an uncompressed and a compressed image the
    // extent is the source's texels: the level's texels into the stand-in, its blocks back)
    const VkImageSubresourceLayers bc_sub{VK_IMAGE_ASPECT_COLOR_BIT, level, vol ? 0u : layer, 1};
    const VkImageSubresourceLayers si_sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
    const VkOffset3D bc_at{0, 0, vol ? (int32_t)layer : 0};
    VkImageCopy c{};
    if (into) {
        c.srcSubresource = bc_sub, c.srcOffset = bc_at, c.dstSubresource = si_sub, c.extent = {w, h, 1};
        vkCmdCopyImage(cmd, tex->image, VK_IMAGE_LAYOUT_GENERAL, si, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    } else {
        c.srcSubresource = si_sub, c.dstSubresource = bc_sub, c.dstOffset = bc_at, c.extent = {w / 4, h / 4, 1};
        vkCmdCopyImage(cmd, si, VK_IMAGE_LAYOUT_GENERAL, tex->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return true;
}

bool texture_copy_into_bc(VkCommandBuffer cmd, Texture* src, uint32_t src_level, uint32_t src_layer, int sx, int sy,
                          Texture* dst, uint32_t dst_level, uint32_t dst_layer, int dx, int dy, uint32_t w, uint32_t h,
                          uint32_t layers) {
    if (!src || !dst || !dst->bc || !src->astc || src->bc || !bc_ready() || w > kBcDim || h > kBcDim || (dx & 3) || (dy & 3))
        return false;
    // (relink-amd) into a resized BC3 image only whole levels, resized as their upload is
    const uint32_t ow = std::max(1u, dst->width >> dst_level), oh = std::max(1u, dst->height >> dst_level);
    if (dst->bc_resized) {
        const uint32_t gl = dst_level + dst->skip;
        const uint32_t gw = std::max(1u, dst->d.width >> gl), gh = std::max(1u, dst->d.height >> gl);
        if (dx || dy || w != gw || h != gh) {
            static int logged;
            if (logged++ < 8)
                logf("vk: a copy into part of resized BC3 texture %#llx (level %u, %d,%d %ux%u of %ux%u) left out",
                     (unsigned long long)dst->gpu, dst_level, dx, dy, w, h, gw, gh);
            return false;
        }
    }
    if (!bc_scratch_layout(cmd, dst->bc_resized)) return false;
    for (uint32_t l0 = 0; l0 < layers; l0 += bc_layers()) {   // (a run is the scratch's layers)
        const uint32_t n = std::min(bc_layers(), layers - l0);
        full_barrier(cmd);
        const VkImageCopy cp{{VK_IMAGE_ASPECT_COLOR_BIT, src_level, src_layer + l0, n}, {sx, sy, 0},
                             {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, n}, {0, 0, 0}, {w, h, 1}};
        vkCmdCopyImage(cmd, src->image, VK_IMAGE_LAYOUT_GENERAL, bc_scratch, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        if (dst->bc_resized)
            bc_encode_resized(cmd, w, h, ow, oh, n, *dst, dst_level, dst_layer + l0);
        else
            bc_encode_into(cmd, w, h, n, *dst, dst_level, dst_layer + l0, dx, dy);
    }
    return true;
}

// ---- what the GPU wrote into textures of virtual pools, back into their memory ----
// MK World draws its course maps' tiles (the terrain's height and material maps, 16384 x 16384 R8, 8192 x 8192 R16
// and RG16, sparse in virtual pools) into small 512 x 512 render targets in virtual pools of their own, finalizes
// those, unmaps their pools and maps the physical pages into the course map: on the console the texels are in that
// memory. Here they were only in the small targets' images, the course maps read zeros, and the terrain they shape
// was missing in places (ground drawn nowhere, the sky through it, snow left floating). Before virtual pages are
// unmapped or remapped (nvnMemoryPoolMapVirtual, nvnMemoryPoolFinalize: host/nvn_native.c), the textures the GPU
// wrote there are read back and written into their memory, block linear: the course maps then upload the tiles as
// they are mapped. The same when the CPU is about to read memory the GPU may have written (nvnMemoryPoolInvalidate-
// MappedRange, nvnBufferInvalidateMappedRange): MK World reads back a 1 x 1 RGBA32F texture its GPU computes (the
// scene's luminance), which was never in memory. RX_VK_NO_VMAP_FLUSH=1: off.
namespace {
constexpr uint64_t kFlushMax = 16ull << 20;   // (the small ones: render targets that size and more are not)
std::mutex vw_mu;
std::map<uint64_t, uint64_t> vw;   // (storage start -> end of the GPU-written textures of virtual pools that may be flushed)
bool flushable(const Texture& t) {
    if (!t.guest_size || t.guest_size > kFlushMax || t.astc || t.bc || t.sparse || t.skip ||
        t.samples != VK_SAMPLE_COUNT_1_BIT || t.aspect != VK_IMAGE_ASPECT_COLOR_BIT || t.bpb <= 0 || !t.image ||
        (nvn_tex_is_linear(&t.d) && (t.levels != 1 || t.type == VK_IMAGE_TYPE_3D)))   // (linear: one level, rows)
        return false;
    int from = 0;
    widened(t.d.format ? vk_format(t.nvn_format).format : t.format, &from);
    return !from;   // (the image's texels as the storage's: no 3-byte formats kept as four)
}
void vw_note(Texture& t) {
    static const bool off = getenv("RX_VK_NO_VMAP_FLUSH") != nullptr;
    if (off || t.vw_listed || !flushable(t)) return;
    std::lock_guard lk(vw_mu);
    uint64_t& end = vw[t.gpu];
    end = std::max(end, t.gpu + t.guest_size);
    t.vw_listed = true;
}
void vw_forget(const Texture& t) {   // (the entry goes; other listed textures at that start stay listed)
    if (!t.vw_listed) return;
    std::lock_guard lk(vw_mu);
    vw.erase(t.gpu);
    auto [a, b] = by_gpu.equal_range(t.gpu);
    for (auto it = a; it != b; ++it)
        if (it->second != &t && it->second->vw_listed) {
            uint64_t& end = vw[t.gpu];
            end = std::max(end, t.gpu + it->second->guest_size);
        }
}
// (a command buffer of its own for the read-backs, submitted and waited for at once)
VkCommandPool rb_pool = VK_NULL_HANDLE;
VkCommandBuffer rb_cmd = VK_NULL_HANDLE;
VkFence rb_fence = VK_NULL_HANDLE;
VkCommandBuffer rb_cmd_for_park() { return rb_cmd; }   // (relink: park_texture, above)
// (relink) A read-back whose wait ran out (5 s) is still on the GPU: its command buffer and fence are in use until rb_fence signals,
// so the next read-back must not reset them (rb_pending). A wait that failed any other way is a lost device: no more read-backs
// (rb_lost). RX_VK_RB_KEEP=0: as before, the next read-back reuses them at once
bool rb_pending = false, rb_lost = false;
bool rb_keep_on() {
    static const bool on = !(getenv("RX_VK_RB_KEEP") && atoi(getenv("RX_VK_RB_KEEP")) == 0);
    return on;
}
/// Whether the last read-back is still on the GPU (asked without waiting; a finished one is let go of here)
bool readback_busy() {
    if (!rb_keep_on() || !rb_pending) return false;
    const VkResult r = vkWaitForFences(dev.device, 1, &rb_fence, VK_TRUE, 0);
    if (r == VK_TIMEOUT) return true;
    rb_pending = false, rb_lost = r != VK_SUCCESS;
    return false;
}
/// A read-back's staging buffer is let go of: at once, or, when the read-back timed out and the GPU may still write it, once the
/// GPU is past the next recording
void readback_end_buffer(VkBuffer buf, VmaAllocation alloc) {
    if (rb_keep_on() && rb_pending) {
        Dead d{rec_value + 1, VK_NULL_HANDLE, nullptr, {}, {}};
        d.buffer = buf, d.buffer_alloc = alloc;
        dead.push_back(std::move(d));
        return;
    }
    destroy_buffer(buf, alloc);
}
bool readback_begin() {
    if (rb_keep_on()) {
        if (rb_lost) return false;
        if (readback_busy()) return false;
        if (rb_lost) return false;
    }
    if (!rb_pool) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = dev.queue_family;
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &rb_pool) != VK_SUCCESS) return rb_pool = VK_NULL_HANDLE, false;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = rb_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkAllocateCommandBuffers(dev.device, &ai, &rb_cmd) != VK_SUCCESS ||
            vkCreateFence(dev.device, &fi, nullptr, &rb_fence) != VK_SUCCESS) {
            // (relink) made again next time, not used half made (a null command buffer or fence under a pool that is set)
            if (rb_fence) vkDestroyFence(dev.device, rb_fence, nullptr);
            vkDestroyCommandPool(dev.device, rb_pool, nullptr);
            rb_pool = VK_NULL_HANDLE, rb_cmd = VK_NULL_HANDLE, rb_fence = VK_NULL_HANDLE;
            return false;
        }
    }
    vkResetCommandPool(dev.device, rb_pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return vkBeginCommandBuffer(rb_cmd, &bi) == VK_SUCCESS;
}
bool readback_submit_wait() {
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (the copies' writes, for the host)
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    b.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(rb_cmd, &d);
    if (vkEndCommandBuffer(rb_cmd) != VK_SUCCESS) return false;
    VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cb.commandBuffer = rb_cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cb;
    vkResetFences(dev.device, 1, &rb_fence);
    {
        std::lock_guard qk(dev.present_mu);   // (one queue: submits and presents take turns)
        queue_flush_locked();
        if (vkQueueSubmit2(dev.queue, 1, &si, rb_fence) != VK_SUCCESS) return false;
    }
    const VkResult w = vkWaitForFences(dev.device, 1, &rb_fence, VK_TRUE, 5000000000ull);
    rb_pending = w == VK_TIMEOUT, rb_lost = w != VK_SUCCESS && w != VK_TIMEOUT;
    return w == VK_SUCCESS;
}
/// The image's levels and layers read back, swizzled as the storage lays them out, and written into its memory
bool flush_texture(Texture& t, uint64_t clip_lo, uint64_t clip_hi) {
    struct Part { uint32_t level, layer; uint64_t at, n; LevelGeo g; };
    std::vector<Part> parts;
    uint64_t total = 0;
    const uint32_t layers = t.type == VK_IMAGE_TYPE_3D ? 1 : t.layers;
    for (uint32_t level = 0; level < t.levels; level++) {
        const LevelGeo g = level_geo(t, level);
        for (uint32_t layer = 0; layer < layers; layer++) {
            const uint64_t n = (uint64_t)g.tw * g.th * g.td * (uint64_t)t.bpb;
            parts.push_back({level, layer, total, n, g});
            total += (n + 15) & ~15ull;
        }
    }
    if (!total) return false;
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    // (cached host memory, which the CPU reads: the sequential-write kind is write-combined, or VRAM behind the BAR, and every read
    // of it by the unswizzle below goes over PCIe uncached. RX_VK_FLUSH_UNCACHED=1: as before)
    static const bool uncached = getenv("RX_VK_FLUSH_UNCACHED") != nullptr;
    if (!(uncached ? create_buffer(total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, buf, alloc, &map)
                   : create_buffer_cached(total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, buf, alloc, &map)) || !map)
        return false;
    bool ok = readback_begin();
    if (ok) {
        {   // (igpu-fix, diagnostic) a read-back is a submission of its own between the recordings: marked (RX_VK_CHECKPOINTS)
            checkpoint_note(rb_cmd, t.gpu, 'K', "#%u %ux%u x%u levels %u, %llu KB: VERY FIRST command", t.id, t.width, t.height,
                            t.layers, t.levels, (unsigned long long)(total >> 10));
        }
        full_barrier(rb_cmd);   // (after what the submissions before wrote)
        std::vector<VkBufferImageCopy> c;
        for (const Part& p : parts) {
            VkBufferImageCopy r{};
            r.bufferOffset = p.at;
            r.bufferRowLength = p.g.tw * (uint32_t)t.block_w;
            r.bufferImageHeight = p.g.th * (uint32_t)t.block_h;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, p.level, t.type == VK_IMAGE_TYPE_3D ? 0 : p.layer, 1};
            r.imageExtent = {p.g.w, p.g.h, p.g.d};
            c.push_back(r);
        }
        checkpoint_note(rb_cmd, t.gpu, 'K', "#%u: before the copy into host memory", t.id);
        vkCmdCopyImageToBuffer(rb_cmd, t.image, VK_IMAGE_LAYOUT_GENERAL, buf, (uint32_t)c.size(), c.data());
        checkpoint_note(rb_cmd, t.gpu, 'K', "#%u: END, after the copy", t.id);
        ok = readback_submit_wait();
        if (!ok) logf("vk: READBACK of texture #%u FAILED or timed out (5 s)", t.id);
        // (relink) the copy may still run: its image lives until the GPU is past the next recording, however it ends up
        if (!ok && rb_keep_on() && rb_pending) t.last_value = std::max(t.last_value, rec_value + 1);
        if (ok && !uncached) invalidate_mapped(alloc, total);
    }
    if (ok && total <= 64) {   // (RX_VK_LOG_TINY_FLUSH=1: the values of tiny ones, 400 lines: a 1 x 1 luminance)
        static const bool log_tiny = getenv("RX_VK_LOG_TINY_FLUSH") != nullptr;
        static int logged;
        if (log_tiny && logged++ < 400) {
            const float* f = (const float*)map;
            const uint32_t* u = (const uint32_t*)map;
            logf("vk: tiny write-back #%u %#llx NVN %#x: %g %g %g %g (%08x %08x %08x %08x)", t.id, (unsigned long long)t.gpu,
                 t.nvn_format, f[0], f[1], f[2], f[3], u[0], u[1], u[2], u[3]);
        }
    }
    // (relink) pages the CPU wrote after the GPU last wrote the texture keep the CPU's bytes: on the console the GPU's
    // writes are in memory as it renders, and a later CPU write is what is there. OoT reuses a render target's memory
    // for scene data and then invalidates a range of it: this wrote the whole texture back over that data, and its
    // SceneLowPriority thread read texels as pointers (an access violation at 0xffffffffffffffff)
    std::vector<std::pair<uint64_t, uint64_t>> cpu_runs;   // (offsets from t.gpu)
    if (ok && t.gpu < (1ull << 40)) memory_written_runs(t.gpu, t.guest_size, t.gpu_gen, cpu_runs);
    uint64_t kept_cpu = 0;
    // (and only into the pages being remapped: those are what the texture's content would be lost from. The rest of it stays where
    // the game may have put other things since. The watch above does not catch all of those: OoT's SceneLowPriority crash, walking
    // in Kokiri Forest, was texels landing right beside the remapped pages, on scene data)
    const auto write_back = [&](uint64_t whole_gpu, const uint8_t* whole_src, uint64_t whole_n) {
        const uint64_t from = std::max(whole_gpu, clip_lo), to = std::min(whole_gpu + whole_n, clip_hi);
        if (from >= to) return true;
        const uint64_t gpu = from, n = to - from;
        const uint8_t* src = whole_src + (from - whole_gpu);
        const uint64_t lo = gpu - t.gpu, hi = lo + n;
        bool w = true;
        uint64_t at = lo;
        for (const auto& [a, b] : cpu_runs) {
            if (b <= at) continue;
            if (a >= hi) break;
            if (a > at) w &= host->gpu_write(t.gpu + at, src + (at - lo), a - at) != 0;
            kept_cpu += std::min(b, hi) - std::max(a, at);
            at = std::max(at, b);
            if (at >= hi) break;
        }
        if (at < hi) w &= host->gpu_write(t.gpu + at, src + (at - lo), hi - at) != 0;
        return w;
    };
    const auto log_kept = [&] {
        static int logged;
        if (kept_cpu && logged++ < 20)
            logf("vk: write-back of #%u %#llx: %llu KB the CPU wrote since the GPU kept", t.id, (unsigned long long)t.gpu,
                 (unsigned long long)(kept_cpu >> 10));
    };
    if (ok && nvn_tex_is_linear(&t.d)) {   // (a linear texture: its rows at the stride, one level)
        const uint64_t stride = t.d.stride ? t.d.stride : host->tex_linear_stride(&t.d);
        for (const Part& p : parts) {
            const uint64_t row = (uint64_t)p.g.tw * (uint64_t)t.bpb;
            const uint64_t base = (uint64_t)p.layer * t.L.layer_size;
            for (uint32_t y = 0; y < p.g.th; y++) {
                const uint64_t off = base + (uint64_t)y * stride;
                if (off + row > t.guest_size) break;
                if (!write_back(t.gpu + off, (const uint8_t*)map + p.at + (uint64_t)y * row, row)) ok = false;
            }
        }
        log_kept();
        readback_end_buffer(buf, alloc);
        return ok;
    }
    if (ok) {
        std::vector<uint8_t> sw;
        for (const Part& p : parts) {
            const uint64_t at = t.gpu + p.g.offset + (uint64_t)p.layer * t.L.layer_size;
            if (p.g.offset + (uint64_t)p.layer * t.L.layer_size >= t.guest_size) continue;
            const uint64_t span = std::min<uint64_t>(p.g.swizzled, t.guest_size - p.g.offset - (uint64_t)p.layer * t.L.layer_size);
            sw.assign(std::max<uint64_t>(p.g.swizzled, span), 0);
            host->gpu_read(at, sw.data(), span);   // (what is there: the padding between texels kept)
            Tegra::Texture::SwizzleTexture(std::span<uint8_t>(sw.data(), sw.size()),
                                           std::span<const uint8_t>((const uint8_t*)map + p.at, p.n), (u32)t.bpb, p.g.tw,
                                           p.g.th, p.g.td, p.g.tile_h, p.g.tile_d, 1);
            if (!write_back(at, sw.data(), span)) ok = false;   // (marks the pages written: textures over them upload)
        }
        log_kept();
    }
    readback_end_buffer(buf, alloc);
    return ok;
}
} // namespace

void texture_describe_written(uint64_t lo, uint64_t size, std::string& out) {
    const uint64_t hi = lo + size;
    int n = 0;
    for (auto& kv : textures) {
        const Texture* t = kv.second.get();
        if (t->gpu >= hi || t->gpu + t->guest_size <= lo || !t->gpu_written) continue;
        if (n++ < 6) {
            char b[160];
            snprintf(b, sizeof b, " #%u %#llx %ux%ux%u x%u NVN %#x %llu KB%s%s;", t->id, (unsigned long long)t->gpu, t->width,
                     t->height, t->depth, t->layers, t->nvn_format, (unsigned long long)(t->guest_size >> 10),
                     t->released ? " finalized" : "", flushable(*t) ? "" : " (not flushable)");
            out += b;
        }
    }
    if (n > 6) out += " (" + std::to_string(n) + " in all)";
}

/// (relink, RX_VK_WB_LAZY) A texture's storage lies in [gpu, gpu + size): what a program writes there through a buffer may be
/// uploaded from guest memory again (gpu_wrote_into), so the write-back of that range cannot wait for the frame's end. The
/// storage of every texture alive when the frame began (a texture gone since only makes the answer careful) and of those made since
bool texture_storage_overlaps(uint64_t gpu, uint64_t size) {
    if (!size) return false;
    const uint64_t lo = gpu, hi = gpu + size;
    if (storage_spans_frame != frame_no) {
        storage_spans_frame = frame_no;
        storage_spans.clear();
        storage_recent.clear();
        storage_spans.reserve(textures.size());
        for (const auto& kv : textures) {
            const Texture* t = kv.second.get();
            storage_spans.push_back({t->gpu, t->gpu + std::max<uint64_t>(t->guest_size, 1)});
        }
        std::sort(storage_spans.begin(), storage_spans.end());
        size_t k = 0;
        for (size_t i = 1; i < storage_spans.size(); i++)
            if (storage_spans[i].first <= storage_spans[k].second) storage_spans[k].second = std::max(storage_spans[k].second, storage_spans[i].second);
            else storage_spans[++k] = storage_spans[i];
        if (!storage_spans.empty()) storage_spans.resize(k + 1);
    }
    for (const auto& r : storage_recent)
        if (r.first < hi && lo < r.second) return true;
    auto it = std::upper_bound(storage_spans.begin(), storage_spans.end(), std::make_pair(lo, ~uint64_t(0)));
    if (it != storage_spans.begin() && std::prev(it)->second > lo) return true;
    return it != storage_spans.end() && it->first < hi;
}

bool texture_gpu_written_in(uint64_t lo, uint64_t size) {
    const uint64_t hi = lo + size;
    std::lock_guard lk(vw_mu);
    for (auto it = vw.lower_bound(lo > kFlushMax ? lo - kFlushMax : 0); it != vw.end() && it->first < hi; ++it)
        if (it->second > lo) return true;
    return false;
}

int texture_flush_to_guest(uint64_t lo, uint64_t size) {
    const uint64_t hi = lo + size;
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<Texture*> todo;
    for (auto& kv : textures) {
        Texture* t = kv.second.get();
        if (t->gpu >= hi || t->gpu + t->guest_size <= lo) continue;
        t->vw_listed = false;
        if (t->gpu_written && flushable(*t)) todo.push_back(t);
    }
    {
        std::lock_guard lk(vw_mu);
        for (auto it = vw.lower_bound(lo > kFlushMax ? lo - kFlushMax : 0); it != vw.end() && it->first < hi;)
            it = it->second > lo ? vw.erase(it) : std::next(it);
    }
    int done = 0;
    uint64_t bytes = 0;
    for (Texture* t : todo) {
        if (!flush_texture(*t, lo, hi)) continue;
        done++, bytes += t->guest_size;
        if (t->gpu < lo || t->gpu + t->guest_size > hi) continue;   // (a part of it: the rest is still only in the image)
        // (its memory is its content now: CPU writes to it count again, and an image made over it uploads it)
        t->gpu_written = false;
        t->uploaded = true;
        t->upload_gen = memory_generation();
        watch_tex(t, "written back into its memory");
    }
    static int64_t flushes, all_bytes;
    static double all_ms;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    flushes += done, all_bytes += (int64_t)bytes, all_ms += ms;
    static int logged;
    if (done && (logged++ < 12 || logged % 200 == 0))
        logf("vk: storage %#llx..%#llx about to be remapped or moved: %d texture(s) the GPU wrote there written back into their memory "
             "(%llu KB, %.1f ms; %lld in all, %lld MB, %.0f ms)", (unsigned long long)lo, (unsigned long long)hi, done,
             (unsigned long long)(bytes >> 10), ms, (long long)flushes, (long long)(all_bytes >> 20), all_ms);
    return done;
}

void texture_written(Texture* tex) {
    if (!tex) return;
    if (tex->upload_value == rec_value && tex->upload_seg > tl_seg) {   // (a parallel replay's order broken: see dry_mark_written)
        static int64_t n;
        if (n++ < 40 || n % 500 == 0)
            logf("vk: parallel: #%u %#llx %ux%u x%u NVN %#x written in segment %llu, uploaded by the later segment %llu (%lld so)",
                 tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->layers, tex->nvn_format,
                 (unsigned long long)tl_seg, (unsigned long long)tex->upload_seg, (long long)n);
    }
    vw_note(*tex);
    tex->only_cleared = false;
    if (tex->sparse && !tex->gpu_written) {
        static int logged;
        if (logged++ < 20) logf("vk: sparse texture %#llx written by the GPU (#%u)", (unsigned long long)tex->gpu, tex->id);
    }
    watch_tex(tex, "written");
    if (tex->width >= 1024 && pass_trace_on())   // (relink, diagnostic: the writes of the wide images, in stream order)
        trace_line("written #%u %#llx %ux%u f%#x%s%s", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height,
                   tex->nvn_format, tex->released ? " (was finalized)" : "", tex->gpu_written ? "" : " (first write)");
    if (!tex->gpu_written || tex->released) tex->first_written = frame_no;
    // (relink, issue 69) A texture of a virtual pool the GPU draws before anything uploads it is marked uploaded below without
    // the first upload, which is where its pages' mapping is noted. Its first check after the game finalized it then took all of
    // its storage for remapped (texture_dirty: no map yet) and uploaded the whole image from guest memory, which never held what
    // the GPU drew: the HUD's button labels and the dialog frames turned to noise or went blank after an area change, all at one
    // present (players' logs: 140x140, 76x76, 113x105, 49x41 uploaded whole). Its mapping as it is now, noted at that first
    // drawing; the parallel replay's lock is recursive. RX_VK_NO_DRAWN_MAP=1: as before
    static const bool note_map = getenv("RX_VK_NO_DRAWN_MAP") == nullptr;
    if (note_map && tex->gpu >= (1ull << 40) && tex->page_map.empty() && tex->guest_size) {
        ParLock lk;
        static thread_local Ranges seen;
        texture_dirty(*tex, 0, seen);
    }
    tex->last_written = frame_no;
    tex->gpu_written = true;
    tex->gpu_gen = memory_generation();
    tex->released = false;
    tex->uploaded = true;
}


bool texture_touch_quick(Texture* tex, bool for_sampling) {
    tex->last_frame = frame_no;   // (the same values whichever thread stores them)
    tex->last_value = rec_value;
    if (!for_sampling) return true;
    if (tex->gpu_written && !tex->released && !tex->only_cleared) return true;
    if (tex->upload_value == rec_value && tex->upload_seg > tl_seg) return false;
    return tex->uploaded && tex->checked_epoch == epoch;
}
void texture_gpu_wrote(uint64_t gpu, uint64_t size) {
    if (!gpu || !size) return;
    const uint64_t lo = gpu, hi = gpu + size;
    {   // (RX_VK_WATCH_GPU_WRITE=<lo hex>[:<hi hex>]: the GPU buffer writes reaching that range, by program, 60 lines)
        static uint64_t wlo = 0, whi = 0;
        static const bool parsed = [] {
            if (const char* e = getenv("RX_VK_WATCH_GPU_WRITE")) {
                unsigned long long a = 0, b = 0;
                if (sscanf(e, "%llx:%llx", &a, &b) < 2) b = a + 1;
                wlo = a, whi = b;
            }
            return true;
        }();
        (void)parsed;
        static int logged;
        if (wlo < hi && lo < whi && logged++ < 60)
            logf("vk: watch: GPU buffer write [%#llx, +%#llx) into [%#llx, %#llx), frame %llu, program %016llx",
                 (unsigned long long)lo, (unsigned long long)size, (unsigned long long)wlo, (unsigned long long)whi,
                 (unsigned long long)frame_no, (unsigned long long)tl_watch_prog);
    }
    std::lock_guard lk(gpu_wrote_mu);
    auto it = gpu_wrote.find(lo);
    if (it != gpu_wrote.end() && it->second.first >= hi) {
        it->second.second = rec_value;
        return;
    }
    for (auto e = gpu_wrote.lower_bound(lo); e != gpu_wrote.end() && e->first < hi;)   // (ranges it covers)
        e = e->second.first <= hi ? gpu_wrote.erase(e) : std::next(e);
    gpu_wrote[lo] = {hi, rec_value};
    if (gpu_wrote.size() > 65536) gpu_wrote.erase(gpu_wrote.begin());
}
/// A finished GPU write into the texture's storage it was not uploaded after (and notes it as seen)
bool gpu_wrote_into(Texture& tex) {
    std::lock_guard lk(gpu_wrote_mu);
    if (gpu_wrote.empty()) return false;
    const uint64_t lo = tex.gpu, hi = tex.gpu + std::max<uint64_t>(tex.guest_size, 1);
    uint64_t newest = 0;
    auto it = gpu_wrote.upper_bound(lo);
    if (it != gpu_wrote.begin()) --it;
    for (; it != gpu_wrote.end() && it->first < hi; ++it)
        if (it->second.first > lo && it->second.second <= completed_value && it->second.second > tex.gpu_wrote_seen)
            newest = std::max(newest, it->second.second);
    if (!newest) return false;
    tex.gpu_wrote_seen = newest;
    static int logged;
    if (logged++ < 40)
        logf("vk: texture #%u %#llx %ux%u NVN %#x: the GPU wrote its storage (submission %llu): uploaded again", tex.id,
             (unsigned long long)tex.gpu, tex.width, tex.height, tex.nvn_format, (unsigned long long)newest);
    return true;
}
void texture_watch_prog(uint64_t prog) {
    tl_watch_prog = prog;
}
void texture_set_segment(uint64_t seg) {
    tl_seg = seg;
}
uint64_t texture_segment() {
    return tl_seg;
}
void texture_segments_begin(const VkCommandBuffer* init_cmds, size_t n) {
    std::lock_guard lk(seg_init_mu);
    seg_inits.assign(n, SegInit{});
    for (size_t i = 0; i < n; i++) seg_inits[i].cmd = init_cmds[i], seg_inits[i].open = true;
}
void texture_segment_worker(int index) {
    tl_seg_index = index;
}
int texture_segment_end(int index) {
    std::lock_guard lk(seg_init_mu);
    if (index < 0 || index >= (int)seg_inits.size()) return 0;
    SegInit& s = seg_inits[index];
    s.open = false;   // (no new image's change goes to it from here: it is ended)
    if (s.used) full_barrier(s.cmd);   // (before its uploads and its commands)
    if (vkEndCommandBuffer(s.cmd) != VK_SUCCESS) return s.used ? -1 : 0;
    return s.used ? 1 : 0;
}
bool texture_marked(const Texture* tex) {
    return !tex || (tex->gpu_written && !tex->released && tex->uploaded && tex->owned_frame == frame_no &&
                    tex->first_render_frame);
}

namespace {
std::mutex sparse_mu;
std::vector<VkSparseImageMemoryBind> sparse_binds;   // (what the next flush binds, under sparse_mu)
std::vector<VkSparseMemoryBind> sparse_opaque;
VkDeviceSize sparse_added = 0;

/// One sparse block's memory (or n bytes) from the texture's chunks; false when none can be had
bool sparse_take(Texture* tex, VkDeviceSize n, VkDeviceMemory& mem, VkDeviceSize& off) {
    constexpr VkDeviceSize kChunk = 64ull << 20;
    n = (n + tex->sparse_align - 1) / tex->sparse_align * tex->sparse_align;
    for (size_t i = 0; i < tex->sparse_spare.size(); i++) {   // (relink: what a failed bind left first, so a bind that keeps failing takes no more)
        if (tex->sparse_spare[i].size < n) continue;
        mem = tex->sparse_spare[i].memory, off = tex->sparse_spare[i].offset;
        tex->sparse_spare.erase(tex->sparse_spare.begin() + (std::ptrdiff_t)i);
        return true;
    }
    if (tex->sparse_chunks.empty() || tex->chunk_used + n > kChunk) {
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = std::max(kChunk, n);
        ai.memoryTypeIndex = tex->sparse_type;
        VkDeviceMemory m = VK_NULL_HANDLE;
        if (vkAllocateMemory(dev.device, &ai, nullptr, &m) != VK_SUCCESS) {
            static int logged;
            if (logged++ < 8) logf("vk: sparse texture %#llx: no device memory for its blocks", (unsigned long long)tex->gpu);
            return false;
        }
        tex->sparse_chunks.push_back(m);
        tex->chunk_used = 0;
        tex->bytes += ai.allocationSize;
        sparse_added += ai.allocationSize;
    }
    mem = tex->sparse_chunks.back();
    off = tex->chunk_used;
    tex->chunk_used += n;
    return true;
}

/// (relink) The queued binds that did not happen: their tiles and mip tails are marked unbound again, so the next write to them
/// queues them anew instead of writing into unbacked memory, and their memory goes to the texture's spare list for that retry
/// (sparse_mu held). RX_VK_SPARSE_RETRY=0: as before, the blocks stay marked bound
void sparse_unqueue(Texture* tex) {
    const VkSparseImageMemoryRequirements& r = tex->sparse_req;
    const VkExtent3D g = r.formatProperties.imageGranularity;
    for (const VkSparseImageMemoryBind& b : sparse_binds) {
        const uint32_t level = b.subresource.mipLevel, layer = b.subresource.arrayLayer;
        if (level >= tex->levels || layer >= tex->layers || !g.width || !g.height) continue;
        std::vector<uint8_t>& map = tex->tiles[(size_t)layer * tex->levels + level];
        const uint32_t lw = std::max(1u, tex->width >> level);
        const size_t i = (size_t)(b.offset.y / g.height) * ((lw + g.width - 1) / g.width) + (size_t)(b.offset.x / g.width);
        if (i < map.size()) map[i] = 0;
        tex->sparse_spare.push_back({b.memory, b.memoryOffset, tex->sparse_align});
    }
    const bool single = r.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT;
    const VkDeviceSize align = tex->sparse_align ? tex->sparse_align : 1;
    for (const VkSparseMemoryBind& b : sparse_opaque) {
        const VkDeviceSize layer = single || !r.imageMipTailStride ? 0 : (b.resourceOffset - r.imageMipTailOffset) / r.imageMipTailStride;
        if (layer < tex->tail_bound.size()) tex->tail_bound[(size_t)layer] = 0;
        tex->sparse_spare.push_back({b.memory, b.memoryOffset, (b.size + align - 1) / align * align});
    }
    total_bytes += sparse_added;   // (the chunks made for them stay allocated)
    sparse_added = 0;
    sparse_binds.clear();
    sparse_opaque.clear();
}

bool sparse_flush(Texture* tex) {
    if (sparse_binds.empty() && sparse_opaque.empty()) return true;
    static const bool retry = !(getenv("RX_VK_SPARSE_RETRY") && atoi(getenv("RX_VK_SPARSE_RETRY")) == 0);
    VkSparseImageMemoryBindInfo ib{tex->image, (uint32_t)sparse_binds.size(), sparse_binds.data()};
    VkSparseImageOpaqueMemoryBindInfo ob{tex->image, (uint32_t)sparse_opaque.size(), sparse_opaque.data()};
    VkBindSparseInfo bi{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
    bi.imageBindCount = sparse_binds.empty() ? 0 : 1;
    bi.pImageBinds = &ib;
    bi.imageOpaqueBindCount = sparse_opaque.empty() ? 0 : 1;
    bi.pImageOpaqueBinds = &ob;
    static VkFence fence = VK_NULL_HANDLE;
    if (!fence) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(dev.device, &fi, nullptr, &fence) != VK_SUCCESS) {   // (relink: never a bind waited on through a null fence)
            fence = VK_NULL_HANDLE;
            static int fence_logged;
            if (fence_logged++ < 8) logf("vk: sparse texture %#llx: no fence for its binds, retried at the next write", (unsigned long long)tex->gpu);
            if (retry) {
                sparse_unqueue(tex);
                return false;
            }
        }
    }
    VkResult res;
    {   // (bound before any work that writes the blocks is submitted: waited for here, on the recording thread. And
        // after the work submitted before is done: a sparse bind is not ordered with command buffers by their
        // barriers, and one that landed while a pass sampled the image changed what the pass read part-way through
        // its tiles. Opt-in, RX_VK_SPARSE_IDLE=1: MKW binds hundreds of blocks a race, and the replay's stalls at
        // each made its other races worse)
        static const bool no_idle = getenv("RX_VK_SPARSE_IDLE") == nullptr;
        static int64_t binds;
        std::lock_guard qk(dev.present_mu);
        queue_flush_locked();
        if (!no_idle) vkQueueWaitIdle(dev.queue);
        res = vkQueueBindSparse(dev.queue, 1, &bi, fence);
        if (++binds % 200 == 0) logf("vk: %lld sparse binds", (long long)binds);
    }
    if (res == VK_SUCCESS) {
        vkWaitForFences(dev.device, 1, &fence, VK_TRUE, UINT64_MAX);
        vkResetFences(dev.device, 1, &fence);
    } else {
        static int failed;   // (relink: capped, the write retries)
        if (failed++ < 8) logf("vk: sparse texture %#llx: binding failed (%d)", (unsigned long long)tex->gpu, (int)res);
        if (retry) {
            sparse_unqueue(tex);
            return false;
        }
    }
    static int logged;
    static uint64_t next_mb = 0;
    if (logged < 20 || (tex->bytes >> 20) >= next_mb) {
        logged++;
        next_mb = (tex->bytes >> 20) + 256;
        logf("vk: sparse texture %#llx: %zu blocks bound (%llu MB of device memory)", (unsigned long long)tex->gpu,
             sparse_binds.size() + sparse_opaque.size(), (unsigned long long)(tex->bytes >> 20));
    }
    total_bytes += sparse_added;
    sparse_added = 0;
    sparse_binds.clear();
    sparse_opaque.clear();
    return res == VK_SUCCESS;
}

/// Queues the binds of what a rectangle reaches that is not bound yet (sparse_mu held)
bool sparse_queue(Texture* tex, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    const VkSparseImageMemoryRequirements& r = tex->sparse_req;
    if (level >= tex->levels || layer >= tex->layers) return true;
    if (level >= r.imageMipTailFirstLod) {   // (the mip tail: bound whole)
        const bool single = r.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT;
        uint8_t& bound = tex->tail_bound[single ? 0 : layer];
        if (bound || !r.imageMipTailSize) return true;
        VkDeviceMemory m;
        VkDeviceSize off;
        if (!sparse_take(tex, r.imageMipTailSize, m, off)) return false;
        sparse_opaque.push_back({r.imageMipTailOffset + (single ? 0 : layer * r.imageMipTailStride), r.imageMipTailSize,
                                 m, off, 0});
        bound = 1;
        return true;
    }
    const VkExtent3D g = r.formatProperties.imageGranularity;
    const uint32_t lw = std::max(1u, tex->width >> level), lh = std::max(1u, tex->height >> level);
    if (x >= lw || y >= lh || !w || !h) return true;
    w = std::min(w, lw - x), h = std::min(h, lh - y);
    const uint32_t ntx = (lw + g.width - 1) / g.width, nty = (lh + g.height - 1) / g.height;
    std::vector<uint8_t>& map = tex->tiles[(size_t)layer * tex->levels + level];
    if (map.empty()) map.assign((size_t)ntx * nty, 0);
    bool ok = true;
    for (uint32_t ty = y / g.height; ty <= (y + h - 1) / g.height; ty++)
        for (uint32_t tx = x / g.width; tx <= (x + w - 1) / g.width; tx++) {
            uint8_t& bound = map[(size_t)ty * ntx + tx];
            if (bound) continue;
            VkDeviceMemory m;
            VkDeviceSize off;
            if (!sparse_take(tex, tex->sparse_align, m, off)) {
                ok = false;
                continue;
            }
            VkSparseImageMemoryBind b{};
            b.subresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer};
            b.offset = {(int32_t)(tx * g.width), (int32_t)(ty * g.height), 0};
            b.extent = {std::min(g.width, lw - tx * g.width), std::min(g.height, lh - ty * g.height), 1};
            b.memory = m;
            b.memoryOffset = off;
            sparse_binds.push_back(b);
            bound = 1;
        }
    return ok;
}
} // namespace

/// (the upload's: queued, and bound together before its copies are recorded)
void texture_resident_queue(Texture* tex, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    std::lock_guard lk(sparse_mu);
    sparse_queue(tex, level, layer, x, y, w, h);
}
void texture_resident_flush(Texture* tex) {
    if (!tex || !tex->sparse) return;
    std::lock_guard lk(sparse_mu);
    sparse_flush(tex);
}

bool texture_resident(Texture* tex, uint32_t level, uint32_t first, uint32_t count, uint32_t x, uint32_t y, uint32_t w,
                      uint32_t h) {
    if (!tex || !tex->sparse) return true;
    std::lock_guard lk(sparse_mu);
    bool ok = true;
    for (uint32_t layer = first; layer < std::min(tex->layers, first + std::max(1u, count)); layer++)
        ok &= sparse_queue(tex, level, layer, x, y, w, h);
    return sparse_flush(tex) && ok;
}

bool texture_resident(Texture* tex, uint32_t first, uint32_t count) {
    if (!tex || !tex->sparse) return true;
    std::lock_guard lk(sparse_mu);
    bool ok = true;
    for (uint32_t layer = first; layer < std::min(tex->layers, first + std::max(1u, count)); layer++)
        for (uint32_t level = 0; level < tex->levels; level++)
            ok &= sparse_queue(tex, level, layer, 0, 0, ~0u, ~0u);
    return sparse_flush(tex) && ok;
}

void texture_rendered(Texture* tex) {
    if (!tex) return;
    if (tex->sparse && !tex->first_render_frame) texture_resident(tex, 0, tex->layers);   // (rendered into: all of it)
    if (!tex->first_render_frame) tex->first_render_frame = frame_no;
    // (its storage's range as the GPU's, once a frame: render targets only. Copies and storage writes registered it
    // too, and a texture made later over such storage (MKW's terrain tiles reuse the slots of a pool) was not uploaded
    // and kept the placeholder it was made with)
    if (tex->owned_frame != frame_no) {
        tex->owned_frame = frame_no;
        const uint64_t lo = tex->gpu, hi = tex->gpu + std::max<uint64_t>(tex->guest_size, 1);
        for (auto it = gpu_owned.lower_bound(lo); it != gpu_owned.end() && it->first < hi;)
            it = it->second.first <= hi ? gpu_owned.erase(it) : std::next(it);
        gpu_owned[lo] = {hi, memory_generation()};
        if (gpu_owned.size() > 65536) {   // (bounded; the lowest addresses go)
            gpu_owned.erase(gpu_owned.begin());
            // (relink, issue 47, a diagnosis: a texture made again over storage that left the list is uploaded from the game's
            // memory, which never held what the GPU drew there)
            static int64_t dropped;
            if (dropped++ % 20000 == 0)
                logf("vk: the list of storage render targets took is full (65536 ranges): its lowest addresses leave it (%lld so far)",
                     (long long)dropped);
        }
    }
}
uint64_t texture_frame_no() {
    return frame_no;
}
uint64_t texture_upload_over_drawn_frame() {
    return upload_over_drawn_at.load(std::memory_order_relaxed);
}
void texture_write_targets(Texture* const* color, int n, Texture* depth) {
    int k = 0;
    for (int i = 0; i < n && i < 8; i++)
        if (color[i]) tl_write_targets[k++] = color[i];
    if (depth) tl_write_targets[k++] = depth;
    tl_write_n = k;
}

VkBufferView texel_buffer_view(const nvn_tex* t, const nvn_view* v, bool storage) {
    if (!t || !t->gpu) return VK_NULL_HANDLE;
    const int nf = view_nvn_format(t, v);
    VkFormat f = vk_format(nf).format;
    if (f == VK_FORMAT_UNDEFINED) return VK_NULL_HANDLE;
    {   // (relink) A format the device has no texel buffers of (some 3-component ones): no view, not an invalid one that a validation
        // layer reports and a driver may fault on. RX_VK_TEXEL_FORMAT_CHECK=0: asked of the driver as before
        static const bool check = !(getenv("RX_VK_TEXEL_FORMAT_CHECK") && atoi(getenv("RX_VK_TEXEL_FORMAT_CHECK")) == 0);
        const VkFormatFeatureFlags need = storage ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT;
        if (check && !(format_props(f).bufferFeatures & need)) {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
                logf("vk: a %s texel buffer of format %d: the device has none, left unbound", storage ? "storage" : "uniform", (int)f);
            return VK_NULL_HANDLE;
        }
    }
    int bw = 1, bh = 1;
    const int bpb = nvn_block_size(nf, &bw, &bh);
    if (bpb <= 0) return VK_NULL_HANDLE;
    const uint64_t size = (uint64_t)std::max(1u, t->d.width) * bpb;
    // (a formatted store into it: textures over that memory are uploaded again once the GPU is done)
    if (storage) texture_gpu_wrote(t->gpu, size);
    // (relink, 17/11, Discord: kalm, "crashed crossing the finish line of the first race at Lon Lon Ranch", RTX 4060 Ti) The views
    // were kept by address alone, and returned without asking for the buffer again: the pool under one was then not marked in use
    // (gpu_buffer's last_value) and could be given back while draws still read it, and once its pool was made again larger or
    // given back (NVIDIA: retired_imports_give_back destroys the buffer), the view kept pointing into a destroyed buffer. His crash,
    // symbolized on a build of the same sources and options: the replay's parallel worker, draw, bind_descriptors,
    // vkCmdPushDescriptorSetKHR, and NVIDIA's driver reading address 0x2d6200, 80 log lines after "pool 0x7fc6000000 remade
    // larger". Now the buffer is asked for at every call, and a view made over another buffer, another offset or before a pool
    // left the table is made again; the old one is destroyed once the GPU is past the recording that let it go
    struct Cached {
        VkBufferView view;
        VkBuffer buffer;
        uint64_t offset, gen;
    };
    static std::unordered_map<uint64_t, Cached> views;
    static std::deque<std::pair<VkBufferView, uint64_t>> old_views;
    while (!old_views.empty() && old_views.front().second + 2 <= completed_value) {
        vkDestroyBufferView(dev.device, old_views.front().first, nullptr);
        old_views.pop_front();
    }
    const uint64_t key = mix(mix(t->gpu, (uint64_t)f << 1 | storage), size);
    const uint64_t gen = memory_pools_generation();
    BufferRef b = gpu_buffer(t->gpu, size);   // (every time: the pool marked in use by this recording)
    auto it = views.find(key);
    if (it != views.end()) {
        if (b && it->second.buffer == b.buffer && it->second.offset == b.offset && it->second.gen == gen) return it->second.view;
        if (it->second.view) old_views.push_back({it->second.view, rec_value});
        views.erase(it);
    }
    VkBufferView bv = VK_NULL_HANDLE;
    if (b && b.offset % std::max<uint64_t>(dev.props.limits.minTexelBufferOffsetAlignment, 1) == 0) {
        VkBufferViewCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
        ci.buffer = b.buffer;
        ci.format = f;
        ci.offset = b.offset;
        ci.range = std::min<uint64_t>(size, (uint64_t)dev.props.limits.maxTexelBufferElements * bpb);
        vkCreateBufferView(dev.device, &ci, nullptr, &bv);
    }
    views[key] = {bv, b ? b.buffer : VK_NULL_HANDLE, b ? b.offset : 0, gen};
    return bv;
}

const Texture* presented[4];   // (relink: the last presents' textures, which the defragmentation leaves where they are)
Texture* texture_for_present(const nvn_tex* t) {
    Texture* tex = texture_get(t, false);
    Texture* best = nullptr;   // (one rendered at its storage in another description)
    if (!(tex && tex->gpu_written)) {
        auto [a, b] = by_gpu.equal_range(t ? t->gpu : 0);
        for (auto it = a; it != b; ++it)
            if (it->second->gpu_written && (it->second->aspect & VK_IMAGE_ASPECT_COLOR_BIT) &&
                (!best || it->second->last_frame > best->last_frame))
                best = it->second;
    }
    Texture* r = best ? best : tex;
    presented[frame_no % 4] = r;
    return r;
}

// (relink, RX_VK_DEFRAG=<MB a pass>, default 32, 0: off) The image pool defragmented (vk_vma.cpp says why): at a submission's first
// recording, nothing recorded yet, a pass's images are made again in the free space VMA picked, their contents copied by the
// upload command buffer (after the work before, before this recording's), and the texture's image and views swapped. The old
// image and views go once the GPU passed the next present, and VMA then frees the blocks that emptied. Spare images in the way
// are destroyed. Not the last presents' textures (frame generation's thread may sample them). RX_VK_DEFRAG_FREE_MB: the pool's
// free space it starts at (default 256), RX_VK_DEFRAG_MOVES: moves a pass (default 24), RX_VK_DEFRAG_ALGO: VMA's flags (default
// 0, balanced; 1 fast, 4 full)
struct MovedOld { VkImage image; std::vector<VkImageView> views; };
std::vector<MovedOld> defrag_old, defrag_trash;   // (moved from, waiting for the GPU; then to be destroyed, a few a frame)
std::vector<ImageMove> defrag_moves;
bool defrag_running = false, defrag_pending = false;
uint64_t defrag_wait_value = 0, defrag_needed = 0, defrag_next_frame = 0, defrag_pass_frame = 0;
int64_t defrag_passes = 0, defrag_ignored = 0, defrag_spares = 0, defrag_ns = 0, defrag_start_free = 0, defrag_max_ns = 0;
bool defrag_slow = false;   // (the last defragmentation had a step over 6 ms)
bool defrag_log() {   // (RX_VK_DEFRAG_LOG=1: each pass, its frame and cost)
    static const bool on = getenv("RX_VK_DEFRAG_LOG") != nullptr;
    return on;
}
uint32_t defrag_start_blocks = 0;
int defrag_mb() {   // (ON by default since hs199/hs200: the same route back to back, repeats 1.13/0.22/0.33 a second against
                    // 1.55/0.50/0.43, VRAM 6.1-6.4 GB of 7.21 against 7.46 of 7.26, evicted 10785 against 15189)
    static const int mb = getenv("RX_VK_DEFRAG") ? std::max(0, atoi(getenv("RX_VK_DEFRAG"))) : 32;
    return mb;
}
uint64_t made_last_frame = 0;   // (textures made in the last present's frame: a scene change under way, no pass then)
constexpr uint64_t kDefragBusy = 16;
constexpr int64_t kDefragStallNs = 50000000;
void defrag_finish() {
    uint64_t moved = 0, freed = 0, bb = 0, ab = 0;
    uint32_t moves = 0, blocks_freed = 0, blocks = 0;
    image_defrag_end(&moved, &freed, &moves, &blocks_freed);
    image_pool_stats(&bb, &ab, &blocks);
    static int logged;
    if (logged++ < 200)
        logf("vk: defragmented the image pool: %lld passes, %u images moved (%llu MB), %lld left, %lld spares destroyed, %u blocks freed "
             "(%llu MB); pool %u blocks (%llu MB free in them), was %u (%lld MB free); %.2f ms on the replay thread (%.2f at most at once)",
             (long long)defrag_passes, moves, (unsigned long long)(moved >> 20), (long long)defrag_ignored, (long long)defrag_spares,
             blocks_freed, (unsigned long long)(freed >> 20), blocks, (unsigned long long)((bb - std::min(bb, ab)) >> 20),
             defrag_start_blocks, (long long)(defrag_start_free >> 20), defrag_ns / 1e6, defrag_max_ns / 1e6);
    defrag_running = false;
    // (issue 136) a step of 50 ms or more ended this defragmentation at once (defrag_frame), and the next one waits four times
    // longer each time that happens again, up to hours: whatever the driver is slow at there, it is not paid in a row
    static uint32_t stalls = 0;
    stalls = defrag_max_ns >= kDefragStallNs ? std::min<uint32_t>(stalls + 1, 6) : 0;
    if (stalls) logf("vk: the defragmentation stopped after a step of %.0f ms: the next one in %llu frames at the soonest",
                     defrag_max_ns / 1e6, (unsigned long long)(120ull << (2 * stalls)));
    defrag_next_frame = frame_no + (120ull << (2 * stalls));
    defrag_slow = defrag_max_ns > 6000000;
}
void texture_defrag_step() {
    const int mb = defrag_mb();
    if (mb <= 0 || par_active.load(std::memory_order_relaxed) || defrag_pending || made_last_frame > kDefragBusy) return;
    const auto t0 = std::chrono::steady_clock::now();
    if (!defrag_running) {
        if (frame_no < 600 || frame_no < defrag_next_frame) return;
        defrag_next_frame = frame_no + 30;
        static const uint64_t start_free = (uint64_t)(getenv("RX_VK_DEFRAG_FREE_MB") ? std::max(64, atoi(getenv("RX_VK_DEFRAG_FREE_MB"))) : 256) << 20;
        static const uint32_t moves_cfg = getenv("RX_VK_DEFRAG_MOVES") ? (uint32_t)std::max(1, atoi(getenv("RX_VK_DEFRAG_MOVES"))) : 24;
        // (a pass or its end over 6 ms in the last defragmentation: half as many moves a pass in the next, down to 4; back up after a quick one.
        // In the player's heavy place, under the driver's paging, one step took 44 ms)
        const uint32_t moves_max = std::max<uint32_t>(4, defrag_slow ? moves_cfg / 2 : moves_cfg);
        static const uint32_t algo = getenv("RX_VK_DEFRAG_ALGO") ? (uint32_t)atoi(getenv("RX_VK_DEFRAG_ALGO")) : 0;
        uint64_t bb = 0, ab = 0;
        uint32_t blocks = 0;
        if (!image_pool_stats(&bb, &ab, &blocks) || bb - std::min(bb, ab) < start_free) return;
        if (!image_defrag_begin((uint64_t)mb << 20, moves_max, algo)) return;
        defrag_running = true;
        defrag_passes = defrag_ignored = defrag_spares = defrag_ns = defrag_max_ns = 0;
        defrag_start_free = (int64_t)(bb - ab), defrag_start_blocks = blocks;
    }
    if (frame_no == defrag_pass_frame) return;   // (a pass a present at most)
    if (defrag_max_ns >= kDefragStallNs || !image_defrag_pass(defrag_moves)) {   // (a stalled step: no further pass, issue 136)
        defrag_finish();
        return;
    }
    defrag_pass_frame = frame_no;
    defrag_passes++;
    // (the textures by allocation: what each move is)
    static std::unordered_map<VmaAllocation, Texture*> by_alloc;
    by_alloc.clear();
    for (auto& kv : textures)
        if (kv.second->allocation) by_alloc[kv.second->allocation] = kv.second.get();
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    int copies = 0;
    for (ImageMove& m : defrag_moves) {
        m.op = 1;
        auto it = by_alloc.find(m.src);
        Texture* t = it != by_alloc.end() ? it->second : nullptr;
        if (!t) {   // (a spare image: destroyed instead)
            for (size_t i = 0; i < spares.size(); i++)
                if (spares[i].allocation == m.src) {
                    vkDestroyImage(dev.device, spares[i].image, nullptr);
                    spare_bytes -= std::min(spare_bytes, spares[i].bytes);
                    spares.erase(spares.begin() + (ptrdiff_t)i);
                    m.op = 2, defrag_spares++;
                    break;
                }
            if (m.op == 1) defrag_ignored++;
            continue;
        }
        if (!t->image || t->sparse || t->ci.sType != VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO || t->ci.pNext ||
            std::find(std::begin(presented), std::end(presented), t) != std::end(presented)) {
            defrag_ignored++;
            continue;
        }
        VkImage img = VK_NULL_HANDLE;
        if (vkCreateImage(dev.device, &t->ci, nullptr, &img) != VK_SUCCESS) {
            defrag_ignored++;
            continue;
        }
        if (!image_defrag_bind(m.dst, img)) {
            vkDestroyImage(dev.device, img, nullptr);
            defrag_ignored++;
            continue;
        }
        if (!cmd) {
            cmd = upload_cmd();
            full_barrier(cmd);   // (after whatever this recording's uploads wrote already)
        }
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {t->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &di);
        VkImageCopy regions[48];
        uint32_t n = 0;
        for (VkImageAspectFlags a : {VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT}) {
            if (!(t->aspect & a)) continue;
            for (uint32_t l = 0; l < t->ci.mipLevels && n < 48; l++) {
                VkImageCopy& c = regions[n++];
                c = {};
                c.srcSubresource = c.dstSubresource = {a, l, 0, t->ci.arrayLayers};
                c.extent = {std::max(1u, t->ci.extent.width >> l), std::max(1u, t->ci.extent.height >> l),
                            std::max(1u, t->ci.extent.depth >> l)};
            }
        }
        vkCmdCopyImage(cmd, t->image, VK_IMAGE_LAYOUT_GENERAL, img, VK_IMAGE_LAYOUT_GENERAL, n, regions);
        defrag_needed = std::max(defrag_needed, t->last_value);   // (the old image's last reader)
        MovedOld o{t->image, {}};
        for (auto& kv : t->views)
            if (kv.second) o.views.push_back(kv.second);
        defrag_old.push_back(std::move(o));
        t->image = img;
        t->views.clear();
        watch_tex(t, "moved (defragmentation)");
        m.op = 0, copies++;
    }
    if (copies) {
        full_barrier(cmd);   // (before what this recording uploads into them, and its draws)
        destroy_gen++;       // (views resolved to the old images go stale: vk_draw re-resolves them)
        defrag_pending = true, defrag_wait_value = 0;
        defrag_needed = std::max(defrag_needed, rec_value);   // (and the copies' submission)
    } else {
        image_defrag_end_pass(defrag_moves);   // (nothing the GPU has to finish first)
    }
    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    defrag_ns += ns, defrag_max_ns = std::max(defrag_max_ns, ns);
    static int logged;
    if (defrag_log() && logged++ < 2000)
        logf("vk: defrag pass at frame %llu: %zu moves, %d copied, %.2f ms", (unsigned long long)frame_no, defrag_moves.size(), copies, ns / 1e6);
}
// (texture_frame: once the GPU passed the present after a pass's copies, the old images go and the pass ends)
void defrag_frame(uint64_t completed) {
    for (int i = 0; i < 12 && !defrag_trash.empty(); i++) {   // (a pass moves 24 at most, every 2-3 presents)
        reap([o = std::move(defrag_trash.back())] {   // (relink: on the reaper, vk_vma.cpp)
            for (VkImageView v : o.views) vkDestroyImageView(dev.device, v, nullptr);
            vkDestroyImage(dev.device, o.image, nullptr);
        });
        defrag_trash.pop_back();
    }
    if (!defrag_pending) return;
    if (!defrag_wait_value) {
        defrag_wait_value = std::max(rec_value, defrag_needed);   // (this present's submission, after the pass's, and theirs)
        defrag_needed = 0;
        return;
    }
    if (completed < defrag_wait_value || made_last_frame > kDefragBusy) return;   // (not in a scene change's frames: later)
    const auto t0 = std::chrono::steady_clock::now();
    // (the old images: the GPU is done with them, nothing will use them again; destroyed a few a frame below (19 at once was a 15 ms
    // present, hs201). Their memory may be given to new allocations before: an image bound to memory that is freed or reused may
    // still be destroyed)
    const size_t olds = defrag_old.size();
    for (MovedOld& o : defrag_old) defrag_trash.push_back(std::move(o));
    defrag_old.clear();
    defrag_pending = false;
    const bool more = image_defrag_end_pass(defrag_moves);
    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    defrag_ns += ns, defrag_max_ns = std::max(defrag_max_ns, ns);
    static int logged;
    if (defrag_log() && logged++ < 2000)
        logf("vk: defrag pass ended at frame %llu: %.2f ms (%zu old images to destroy)", (unsigned long long)frame_no, ns / 1e6, olds);
    if (!more || defrag_passes >= 256 || ns >= kDefragStallNs) defrag_finish();
}

void defrag_frame(uint64_t completed);
void texture_frame(uint64_t completed) {
    completed_value = completed;
    frame_no++;
    {
        static uint64_t made_before = 0;
        made_last_frame = st_made - made_before;
        made_before = st_made;
    }
    defrag_frame(completed);
    {   // (staging arenas the GPU is done with, beyond 256 MB of them, and any over 64 MB: freed. A scene change stages
        // hundreds of MB to over a GB (the course maps, the terrain's ASTC arrays), and that host memory was kept)
        // (relink: 64 on a card of 6 GB or less. On one with resizable BAR the arenas are VRAM: VMA puts a host-visible buffer the GPU
        // reads (STORAGE: the ASTC decoder) in DEVICE_LOCAL | HOST_VISIBLE. The RTX 4050 Laptop held 4 idle ones, 256 MB of 5.7 GB, through
        // all of Kokiri gameplay, which stages ~nothing. A scene change makes the ones it needs again. RX_VK_STAGING_KEEP_MB=256: as before)
        static const uint64_t keep = []() -> uint64_t {
            if (const char* e = getenv("RX_VK_STAGING_KEEP_MB")) return (uint64_t)atoi(e) << 20;
            uint64_t used = 0, allowed = 0;
            return (vram_usage(&used, &allowed) && allowed <= (6ull << 30) + (512ull << 20) ? 64ull : 256ull) << 20;
        }();
        uint64_t kept = 0;
        for (auto it = arenas.begin(); it != arenas.end();) {
            const bool idle = it->value <= completed && it->value != rec_value;
            // (and one nothing has staged into for 30 s: Kokiri Forest's gameplay stages next to nothing, and the 64 MB it kept are VRAM
            // behind the BAR. A load makes one again. RX_VK_STAGING_IDLE_S=<n>: that long, 0: kept)
            static const int64_t idle_s = getenv("RX_VK_STAGING_IDLE_S") ? atoll(getenv("RX_VK_STAGING_IDLE_S")) : 30;
            const bool stale = idle_s && std::chrono::steady_clock::now() - it->used_at > std::chrono::seconds(idle_s);
            if (idle && (it->size > kArena || kept + it->size > keep || stale)) {
                destroy_buffer(it->buffer, it->allocation);
                it = arenas.erase(it);
                continue;
            }
            kept += it->size;
            ++it;
        }
        if (frame_no % 600 == 0) {   // (the process's memory now and then: what the host side holds)
            PROCESS_MEMORY_COUNTERS_EX pm{};
            pm.cb = sizeof pm;
            if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm))
                logf("vk: memory: working set %llu MB (peak %llu), private %llu MB, staging %llu MB in %zu arenas",
                     (unsigned long long)(pm.WorkingSetSize >> 20), (unsigned long long)(pm.PeakWorkingSetSize >> 20),
                     (unsigned long long)(pm.PrivateUsage >> 20), (unsigned long long)(kept >> 20), arenas.size());
            // (relink, issues 6 and 7: what the PC has left, beside what the process holds)
            if (const uint64_t s = commit_short(frame_no); commit_left_bytes != UINT64_MAX)
                logf("vk: system memory: %llu MB of RAM, %llu MB left to commit of %llu MB%s", (unsigned long long)(ram_total_bytes >> 20),
                     (unsigned long long)(commit_left_bytes >> 20), (unsigned long long)(commit_total_bytes >> 20),
                     s ? " (short: textures and spare images are let go sooner)" : "");
#if defined(__linux__) && defined(__GLIBC__)
            // (glibc's heap: what its arenas hold free. The shader translation and the loads' decoding leave their garbage spread through
            // the threads' arenas (26 of them, 1.2 GB resident in Kokiri Forest, the heap's growth in a scene change never going back),
            // and a free chunk's pages are the process's till malloc_trim gives them to the system. Asked on a worker, when 192 MB or
            // more are free: RX_VK_MALLOC_TRIM_MB=<n>: that many, 0: never; the "vk: malloc:" line says what the arenas hold)
            // (every 1800 presents: mallinfo2 walks every free chunk of every arena with its lock held)
            static std::atomic<bool> busy{false};
            if (frame_no % 1800 == 0 && !busy.exchange(true))
                jobs_push([] {
                    static const uint64_t trim_mb = getenv("RX_VK_MALLOC_TRIM_MB") ? (uint64_t)atoll(getenv("RX_VK_MALLOC_TRIM_MB")) : 192;
                    const struct mallinfo2 a = mallinfo2();
                    PROCESS_MEMORY_COUNTERS_EX pm0{};
                    pm0.cb = sizeof pm0;
                    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm0, sizeof pm0);
                    logf("vk: malloc: %llu MB in arenas (%llu MB in use, %llu MB free, %llu MB of it at the tops), %llu MB mapped",
                         (unsigned long long)(a.arena >> 20), (unsigned long long)(a.uordblks >> 20), (unsigned long long)(a.fordblks >> 20),
                         (unsigned long long)(a.keepcost >> 20), (unsigned long long)(a.hblkhd >> 20));
                    if (trim_mb && (a.fordblks >> 20) >= trim_mb) {
                        const auto t0 = std::chrono::steady_clock::now();
                        malloc_trim(0);
                        PROCESS_MEMORY_COUNTERS_EX pm1{};
                        pm1.cb = sizeof pm1;
                        K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm1, sizeof pm1);
                        logf("vk: malloc_trim: %llu MB free in the arenas now, the process's private memory %llu -> %llu MB (%.0f ms)",
                             (unsigned long long)(mallinfo2().fordblks >> 20), (unsigned long long)(pm0.PrivateUsage >> 20),
                             (unsigned long long)(pm1.PrivateUsage >> 20),
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                    }
                    busy = false;
                });
#endif
        }
    }
    bc_scratch_idle();
    // (relink) at most RX_VK_DESTROY_PER_FRAME (default 24) dead textures a frame, the rest at the next ones: the sweep every 600
    // frames retired ~300 at once outdoors, and their destruction (kernel calls each) was a 15-30 ms hitch every 10 s
    static const int per_frame_cfg = getenv("RX_VK_DESTROY_PER_FRAME") ? std::max(1, atoi(getenv("RX_VK_DESTROY_PER_FRAME"))) : 24;
    // (relink) VRAM within 5% of what the driver allows, or past it: the dead go without the cap and none is kept as a spare. The
    // village centre's streaming (hs381) retired ~800 textures in 2 s while making 1.5 GB of new ones; freed 24 a frame, VRAM ran to
    // 8077 MB of 7238 allowed, the driver paged it out and frames took 64 ms for 6 s, which freed even fewer a second.
    // RX_VK_TIGHT_FREE=0: the cap always, as before
    static const bool tight_free = !getenv("RX_VK_TIGHT_FREE") || atoi(getenv("RX_VK_TIGHT_FREE")) != 0;
    uint64_t vu = 0, va = 0;
    // (relink, issues 6 and 7) and when the system has little left to commit: Windows backs VRAM with commit (in a player's
    // log the process's private bytes were 31.6 GB with 12.5 GB of a 16 GB card used, 20 GB here with 6 GB of VRAM), and the
    // GPU there stopped finishing its work until Windows reset it
    const bool tight = tight_free && (!dead.empty() || !spares.empty()) &&
                       ((vram_usage(&vu, &va, nullptr) && vu > va / 100 * 95) || commit_short(frame_no) != 0);
    // (relink, issues 6 and 7) the cap counts the images destroyed, not the ones kept as spares, and a spare is kept only while
    // the spares are under kSpareBytes. Counted together, 24 dead textures a frame all became spares and left nothing of the cap
    // for the spares' own trim, so with more than 24 a frame (the game's render targets move every frame when its step is not
    // whole: Game speed at its default below 60 fps) the spares were never trimmed until VRAM reached 95% of what the driver
    // allows: 1,794 spares of 3,010 MB against 192 in that log, with 12.5 GB of the 16 GB card used. And a backlog the cap
    // cannot keep up with goes in about half a second, not never. RX_VK_SPARE_STRICT=0: as before
    static const bool strict = !getenv("RX_VK_SPARE_STRICT") || atoi(getenv("RX_VK_SPARE_STRICT")) != 0;
    int per_frame = tight ? std::max(per_frame_cfg, 1024) : per_frame_cfg;
    if (strict && !tight && dead.size() > (size_t)per_frame * 8) per_frame = std::max(per_frame, (int)(dead.size() / 30));
    // (relink, 0.7.8, RX_VK_SPARES_NEWEST=1) The spares as the newest dead images, and a few of them while VRAM is tight. In the
    // Market with the camera turning (hs3006, 8 GB card) the game makes 3766-8484 images a 600 frames (its per-frame targets at
    // addresses that move in its transient heap) and the render thread spent 7.9 % of its time in vmaCreateImage: VRAM was over
    // 95 % of what the driver allows, so no dead image was kept (0 spares, 3 and 310 recycled), and in the block before, the
    // reserve was full of images kept up to 300 frames earlier (59 spares, 180 of 192 MB), so the ones that had just died, the
    // likeliest to be asked for again, were destroyed instead (15 recycled, 1715 made). With it: a dead image that does not fit
    // under the cap takes the place of the oldest spares; and while VRAM is over 95 % but under what the driver allows (and the
    // system not short of commit), up to RX_VK_TIGHT_SPARE_MB (64) of spares for RX_VK_TIGHT_SPARE_FRAMES (60) frames instead of
    // none. A spare taken for a new texture is VRAM the new one would have taken anyway; the ones nobody takes are at most that.
    static const bool newest = [] {
        const bool on = getenv("RX_VK_SPARES_NEWEST") && atoi(getenv("RX_VK_SPARES_NEWEST")) != 0;
        if (on)
            logf("vk: spare images: the newest dead ones kept, the oldest let go for them, and up to %d MB kept for %d frames while VRAM "
                 "is tight (RX_VK_SPARES_NEWEST=1; RX_VK_TIGHT_SPARE_MB, RX_VK_TIGHT_SPARE_FRAMES)",
                 getenv("RX_VK_TIGHT_SPARE_MB") ? std::max(0, atoi(getenv("RX_VK_TIGHT_SPARE_MB"))) : 64,
                 getenv("RX_VK_TIGHT_SPARE_FRAMES") ? std::max(1, atoi(getenv("RX_VK_TIGHT_SPARE_FRAMES"))) : 60);
        return on;
    }();
    static const uint64_t tight_cap = (uint64_t)(getenv("RX_VK_TIGHT_SPARE_MB") ? std::max(0, atoi(getenv("RX_VK_TIGHT_SPARE_MB"))) : 64) << 20;
    static const uint64_t tight_life = (uint64_t)(getenv("RX_VK_TIGHT_SPARE_FRAMES") ? std::max(1, atoi(getenv("RX_VK_TIGHT_SPARE_FRAMES"))) : 60);
    static int64_t st_newest_kept, st_newest_tight, st_newest_evicted, st_tight_frames;
    // (vu and va were asked above whenever tight is set for VRAM; tight for commit alone keeps the old rule: none kept)
    const bool keep_tight = newest && tight && tight_cap && va && vu <= va && commit_short(frame_no) == 0;
    const uint64_t spare_cap = keep_tight ? tight_cap : kSpareBytes;
    st_tight_frames += keep_tight;
    int destroyed = 0;
    for (auto it = dead.begin(); it != dead.end() && destroyed < per_frame;) {
        if (it->value > completed) {
            ++it;
            continue;
        }
        if (!it->views.empty())   // (relink: on the reaper, before the image's own end: vk_vma.cpp)
            reap([views = std::move(it->views)] { for (VkImageView v : views) vkDestroyImageView(dev.device, v, nullptr); });
        const bool kind_ok = recycle_on() && it->ci.sType == VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO && it->image && it->memory.empty();
        bool spare = !tight && kind_ok && it->bytes <= kSpareBytes / 4 && (!strict || spare_bytes + it->bytes <= kSpareBytes);
        if (newest && !spare && kind_ok && (!tight || keep_tight) && it->bytes <= spare_cap / 4) {
            // (room made by the oldest spares, each one destroyed counted as the dead one would have been)
            while (!spares.empty() && spare_bytes + it->bytes > spare_cap && destroyed < per_frame) {
                destroy_image(spares.front().image, spares.front().allocation);
                spare_bytes -= std::min(spare_bytes, spares.front().bytes);
                spares.erase(spares.begin());
                destroyed++, st_newest_evicted++;
            }
            spare = spare_bytes + it->bytes <= spare_cap;
            if (spare) st_newest_kept++, st_newest_tight += keep_tight;
        }
        if (spare) {
            spares.push_back({it->ci, it->image, it->allocation, frame_no, it->bytes});   // (relink: kept for the next of its kind)
            spare_bytes += it->bytes;
            destroyed += strict ? 0 : 1;
        } else {
            destroy_image(it->image, it->allocation);
            destroyed++;
        }
        if (it->buffer) reap([b = it->buffer, a = it->buffer_alloc] { destroy_buffer(b, a); });
        if (!it->memory.empty()) reap([m = std::move(it->memory)] { for (VkDeviceMemory x : m) vkFreeMemory(dev.device, x, nullptr); });
        it = dead.erase(it);
    }
    // (relink) spare images: none kept over 300 frames, nor past kSpareBytes (the oldest go first)
    if (strict) destroyed = 0;   // (their trim has the cap to itself)
    for (size_t i = 0; i < spares.size();) {
        // (RX_VK_SPARES_NEWEST: while VRAM is tight, the few kept go after tight_life frames or past their cap, not all at once)
        const bool go = newest && (!tight || keep_tight)
                            ? frame_no - spares[i].frame > (keep_tight ? tight_life : 300) || spare_bytes > spare_cap
                            : frame_no - spares[i].frame > 300 || spare_bytes > kSpareBytes || tight;
        if (go && destroyed < per_frame) {
            destroyed++;
            destroy_image(spares[i].image, spares[i].allocation);
            spare_bytes -= std::min(spare_bytes, spares[i].bytes);
            spares.erase(spares.begin() + (ptrdiff_t)i);
        } else {
            i++;
        }
    }
    if (frame_no % 600 == 0 && (st_recycled || st_fresh)) {
        logf("vk: images: %lld recycled, %lld made (%zu spares, %llu MB)", (long long)st_recycled, (long long)st_fresh, spares.size(),
             (unsigned long long)(spare_bytes >> 20));
        if (newest)
            logf("vk: spares (RX_VK_SPARES_NEWEST): %lld kept that the old rule destroyed (%lld of them while VRAM was tight), %lld older "
                 "ones let go for them; VRAM tight with spares kept %lld of these frames", (long long)st_newest_kept,
                 (long long)st_newest_tight, (long long)st_newest_evicted, (long long)st_tight_frames);
        st_newest_kept = st_newest_tight = st_newest_evicted = st_tight_frames = 0;
        st_recycled = st_fresh = 0;
    }
    // A budget: RX_VK_VRAM_MB of textures (default 4096), and less when the driver says the process is near what it
    // may have (other programs use the GPU too). The least recently used go first, down to 7/8 of it; nothing the
    // last 8 presents used, nothing recorded work may still read.
    static uint64_t own = 0;
    if (frame_no % 10) return;
    uint64_t used = 0, allowed = 0, block_free = 0;
    const bool known = vram_usage(&used, &allowed, &block_free);
    if (!own)   // (RX_VK_VRAM_MB, else 70% of what the driver allows the process at the first look)
        own = getenv("RX_VK_VRAM_MB") ? (uint64_t)atoi(getenv("RX_VK_VRAM_MB")) << 20
              : known                ? std::min<uint64_t>(allowed / 10 * 7, 6144ull << 20)   // (relink: at most 6 GB. A 16 GB
                                                                                             // card's 10.8 GB filled up, read as a leak: 105, 106)
                                     : 4096ull << 20;
    {   // (relink) an integrated GPU's "VRAM" is the system's RAM, which the game's own ~10 GB also needs: 70% of what the driver allows
        // was 5.3 GB of textures on a 16 GB laptop with a Radeon 780M, and the PC ran out of memory in Hyrule Field within minutes
        // (Discord, 2026-11-09). At most 2.5 GB there unless RX_VK_VRAM_MB says otherwise
        // (igpu-fix) Not where the GPU has 4 GB or more of memory set aside for it alone (8 GB on a ROG Xbox Ally X): 2.5 GB was
        // far under what a scene there draws (4.5 GB of textures in use with the ASTC decoded on the CPU), and textures still in
        // use were let go and made again every few frames: black patches, wrong textures for a frame, 4 fps, then the device lost
        static bool told;
        const uint64_t dedicated = igpu_dedicated_bytes();
        if (!getenv("RX_VK_VRAM_MB") && dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && dedicated >= (4096ull << 20)) {
            if (!told) told = true, logf("vk: an integrated GPU with %llu MB of its own: textures up to %llu MB (RX_VK_VRAM_MB=<MB>: other)",
                                         (unsigned long long)(dedicated >> 20), (unsigned long long)(own >> 20));
        } else if (!getenv("RX_VK_VRAM_MB") && dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && own > (2560ull << 20)) {
            own = 2560ull << 20;
            if (!told) told = true, logf("vk: an integrated GPU shares the system's RAM: textures at most 2560 MB (RX_VK_VRAM_MB=<MB>: other)");
        }
    }
    const bool preset_budget = opts.vram_mb > 0 && preset_caps_memory();   // (a smaller preset on a bigger card: the card's own)
    uint64_t budget = preset_budget ? ((uint64_t)opts.vram_mb << 20) : own;
    if (preset_budget && known) {
        // Safety clamp: do not exceed 75% of driver-allowed memory on constrained VRAM (prevents VK_ERROR_DEVICE_LOST)
        budget = std::min(budget, (allowed / 4) * 3);
    }
    const uint64_t size_budget = budget;   // (the budget as a size, before the rules below take an excess off it: evict_to)
    // (near what the driver allows, the budget shrinks by the excess. The excess of what the process holds less the
    // free space in VMA's blocks, which new images take before VMA makes a block: measured by the blocks alone, the
    // textures evicted freed space inside them that the driver still counted, so 10 frames later the budget shrank
    // again. A race kept ~3 GB free in the blocks and evicted and made again ~100 textures every 10 frames (1300 at
    // once), mostly the same ones: their uploads and decodes, and images made empty in the frame that drew them.
    // The driver's own count near its limit (97%) still squeezes, whatever the blocks hold free: then it pages VRAM
    // out. RX_VK_BUDGET_BY_BLOCKS=1: as before)
    static const bool by_blocks = getenv("RX_VK_BUDGET_BY_BLOCKS") != nullptr;
    const uint64_t pressure = by_blocks ? used : used - std::min(used, block_free);
    if (known && pressure > allowed / 10 * 9) {
        const uint64_t over = pressure - allowed / 10 * 9;
        budget = std::min(budget, total_bytes > over ? total_bytes - over : 0);
    }
    // (relink) not while the blocks hold much free: evicting then frees space inside them, not what the driver counts, so the
    // squeeze came back 10 frames later. Outdoors in OoT (VRAM 7.18 of 7.26 GB, 1.5 GB of it free in the blocks) the same textures
    // went and were made, decoded and uploaded again every few frames: an upload hitch every 40 frames. New images take the
    // blocks' free space first. RX_VK_SQUEEZE_FREE_MB: the free space under which it squeezes (default 512)
    static const uint64_t squeeze_free = (uint64_t)(getenv("RX_VK_SQUEEZE_FREE_MB") ? atoll(getenv("RX_VK_SQUEEZE_FREE_MB")) : 512) << 20;
    // (past what the driver allows, it squeezes anyway, gently: only textures unused for 64 presents go, below)
    const bool hard_short = known && pressure > allowed / 10 * 9;
    bool squeezed = false;
    // (relink, RX_VK_SQUEEZE_FUTILE=1, experiment) past what the driver allows but with the excess free inside the blocks
    // already, evicting frees space in the blocks again, not what the driver counts: outdoors (hs186: 7.5 of 7.25 GB, 1-1.6 GB
    // free in the blocks) it squeezed every 10 frames, ~17000 textures evicted in 300 s, textures in use made again
    static const bool futile_skip = getenv("RX_VK_SQUEEZE_FUTILE") && atoi(getenv("RX_VK_SQUEEZE_FUTILE")) != 0;
    const bool futile = futile_skip && known && used > allowed / 100 * 97 && block_free >= used - allowed / 100 * 97;
    if (known && !by_blocks && !futile && used > allowed / 100 * 97 && (block_free < squeeze_free || used > allowed)) {
        squeezed = true;
        const uint64_t over = used - allowed / 100 * 97;
        budget = std::min(budget, total_bytes > over ? total_bytes - over : 0);
    }
    // (relink, issues 6 and 7) and by what the system has left to commit (commit_short above): the textures give back what
    // its headroom is short of, but keep 3 GB: a PC whose page file is always short still has a cache to play with
    if (const uint64_t s = commit_short(frame_no)) {
        constexpr uint64_t kFloor = 3072ull << 20;
        budget = std::min(budget, std::max(total_bytes > s ? total_bytes - s : 0, std::min(kFloor, budget)));
    }
    if (frame_no % 600 == 0) {
        vma_log_heaps();
        logf("vk: VRAM: %llu MB used of %llu MB allowed (%llu MB of it free in the blocks); textures %llu MB (budget %llu "
             "MB), %zu textures", (unsigned long long)(used >> 20), (unsigned long long)(allowed >> 20),
             (unsigned long long)(block_free >> 20), (unsigned long long)(total_bytes >> 20),
             (unsigned long long)(budget >> 20), textures.size());
        // (what takes it: decoded ASTC, the GPU's images, the rest; the largest)
        uint64_t astc_b = 0, rt_b = 0, other_b = 0, recent_b = 0, baked_b = 0;
        size_t baked_n = 0;
        std::vector<const Texture*> big, baked;
        size_t bucket_n[4]{}, bucket_rel[4]{};
        uint64_t bucket_b[4]{};
        for (auto& kv : textures) {
            const Texture* t = kv.second.get();
            (t->astc ? astc_b : t->gpu_written ? rt_b : other_b) += t->bytes;
            if (frame_no - t->last_frame < 8) recent_b += t->bytes;
            if (t->gpu_written && t->first_written && t->first_written == t->last_written && t->bytes <= (4ull << 20)) {
                if (!t->released) baked_n++, baked_b += t->bytes;
                const int k = t->bytes <= (64u << 10) ? 0 : t->bytes <= (256u << 10) ? 1 : t->bytes <= (1u << 20) ? 2 : 3;
                bucket_n[k]++, bucket_b[k] += t->bytes, bucket_rel[k] += t->released;
                baked.push_back(t);
            }
            big.push_back(t);
        }
        if (getenv("RX_VK_LOG_BAKED")) {   // (what the textures drawn in one frame are: by size, finalized or not)
            logf("vk: drawn in one frame: <=64 KB %zu (%llu KB, %zu finalized), <=256 KB %zu (%llu KB, %zu), <=1 MB %zu "
                 "(%llu KB, %zu), <=4 MB %zu (%llu KB, %zu)", bucket_n[0], (unsigned long long)(bucket_b[0] >> 10),
                 bucket_rel[0], bucket_n[1], (unsigned long long)(bucket_b[1] >> 10), bucket_rel[1], bucket_n[2],
                 (unsigned long long)(bucket_b[2] >> 10), bucket_rel[2], bucket_n[3], (unsigned long long)(bucket_b[3] >> 10),
                 bucket_rel[3]);
            std::sort(baked.begin(), baked.end(), [](const Texture* a, const Texture* b) { return a->bytes > b->bytes; });
            for (size_t i = 0; i < baked.size() && i < 10; i++) {
                const Texture* t = baked[i];
                logf("vk:   one frame: #%u %#llx %ux%ux%u x%u levels %u NVN %#x %llu KB, written at %llu, made at %llu, last "
                     "used %llu%s%s", t->id, (unsigned long long)t->gpu, t->width, t->height, t->depth, t->layers, t->levels,
                     t->nvn_format, (unsigned long long)(t->bytes >> 10), (unsigned long long)t->first_written,
                     (unsigned long long)t->first_seen, (unsigned long long)t->last_frame, t->released ? " finalized" : "",
                     t->first_render_frame ? " rendered" : " copied or stored");
            }
        }
        std::sort(big.begin(), big.end(), [](const Texture* a, const Texture* b) { return a->bytes > b->bytes; });
        logf("vk: textures: decoded ASTC %llu MB, rendered %llu MB (%zu drawn in one frame, kept: %llu KB), other %llu MB; "
             "used in the last 8 presents %llu MB", (unsigned long long)(astc_b >> 20), (unsigned long long)(rt_b >> 20),
             baked_n, (unsigned long long)(baked_b >> 10), (unsigned long long)(other_b >> 20),
             (unsigned long long)(recent_b >> 20));
        for (size_t i = 0; i < big.size() && i < 8; i++)
            logf("vk:   %llu MB: %#llx %ux%ux%u x%u levels %u NVN %#x%s%s, last used %llu presents ago",
                 (unsigned long long)(big[i]->bytes >> 20), (unsigned long long)big[i]->gpu, big[i]->width, big[i]->height,
                 big[i]->depth, big[i]->layers, big[i]->levels, big[i]->nvn_format, big[i]->astc ? " ASTC" : "",
                 big[i]->gpu_written ? " rendered" : "", (unsigned long long)(frame_no - big[i]->last_frame));
    }
    if (verify_dim().first && frame_no % 300 == 0) {
        int checked = 0, changed = 0, missed = 0;
        for (auto& kv : textures) {
            Texture* t = kv.second.get();
            if (t->width != verify_dim().first || t->height != verify_dim().second || !t->verify_hash || t->gpu_written) continue;
            checked++;
            const uint64_t h = guest_hash(*t);
            if (h == t->verify_hash) continue;
            changed++;
            static thread_local Ranges d;
            if (!texture_dirty(*t, t->upload_gen, d)) {
                missed++;
                static int logged;
                if (logged++ < 40) {
                    logf("vk: MISSED WRITE: texture #%u %#llx %ux%u NVN %#x: its memory changed since its upload, the write "
                         "tracking saw nothing", t->id, (unsigned long long)t->gpu, t->width, t->height, t->nvn_format);
                    verify_report(*t);
                }
            }
        }
        logf("vk: verify %ux%u: %d textures, %d changed since uploaded, %d of them unnoticed", verify_dim().first,
             verify_dim().second, checked, changed, missed);
    }
    static const bool no_evict = getenv("RX_VK_NO_EVICT") != nullptr;   // (an experiment: nothing evicted)
    // (relink) A gentle trim, before the driver's limit: past RX_VK_TRIM_PCT (default 88) of what the driver allows, once a second,
    // textures nothing used for 600 presents (10 s) that guest memory can make again (not what the GPU wrote) go, oldest first,
    // until 3 points under it. Textures grew to the 5 GB budget over a quarter of an hour in the player's Kokiri Forest, VRAM went
    // past what the driver allows (7.7 of 7.3 GB), and the squeeze then evicted textures used 8 presents before: 1000-3000 made
    // again every 5 s, 33-50 fps. Space freed inside the blocks goes back to the driver through the defragmentation. 0: off
    {
        static const int trim_pct = getenv("RX_VK_TRIM_PCT") ? std::clamp(atoi(getenv("RX_VK_TRIM_PCT")), 0, 99) : 88;
        // (relink, 11/11) and past RX_VK_TRIM_HARD_PCT (off by default; 93 was tried), three times a second, those unused
        // for 180 presents (3 s): arriving in an area, the textures of the one left were kept their 10 s while the new ones
        // loaded, VRAM went past what the driver allows (7.5 of 7.27 GB, hs1112) and the squeeze at 97 % then took textures
        // used a second before. MEASURED with 93 (hs1170, 8 areas at 75 %): 27 such trims, the peak the same (7523 MB), as
        // many slow uploads (60 for 57), no area faster: OPT-IN
        static const int trim_hard = getenv("RX_VK_TRIM_HARD_PCT") ? std::clamp(atoi(getenv("RX_VK_TRIM_HARD_PCT")), 0, 99) : 0;
        const bool hard = trim_hard > 0 && known && used > allowed / 100 * (uint64_t)trim_hard;
        if (!no_evict && known && trim_pct > 0 && (hard ? frame_no % 20 == 10 : frame_no % 60 == 30) && used > allowed / 100 * trim_pct) {
            const uint64_t want = used - allowed / 100 * (uint64_t)(trim_pct - 3);
            const uint64_t unused_for = hard ? 180 : 600;
            std::vector<std::pair<uint64_t, Texture*>> old;
            for (auto& kv : textures) {
                Texture* t = kv.second.get();
                if (frame_no - t->last_frame >= unused_for && !t->gpu_written && t->last_value <= completed && !t->sparse) old.push_back({t->last_frame, t});
            }
            std::sort(old.begin(), old.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            uint64_t freed = 0;
            std::vector<Texture*> gone;
            for (auto& [last, tex] : old) {
                if (freed >= want) break;
                watch_tex(tex, "trimmed");
                destroy_later(*tex);
                forget_gpu(tex);
                freed += tex->bytes;
                gone.push_back(tex);
            }
            if (!gone.empty()) {
                std::unordered_set<Texture*> g(gone.begin(), gone.end());
                for (auto it = textures.begin(); it != textures.end();)
                    it = g.count(it->second.get()) ? textures.erase(it) : std::next(it);
                static int logged;
                if (logged++ < 200)
                    logf("vk: trimmed %zu textures unused for %d s (%llu MB): VRAM %llu MB used of %llu MB allowed", gone.size(),
                         hard ? 3 : 10, (unsigned long long)(freed >> 20), (unsigned long long)(used >> 20),
                         (unsigned long long)(allowed >> 20));
            }
        }
    }
    // (relink) under the budget, every 600 presents: the render targets drawn over since (below), unused for 120
    const bool sweep = total_bytes <= budget;
    // (relink-amd) and every 60 presents for the render targets drawn over by one at another start (below): OoT makes a frame's
    // transient targets (768 x 432 RGBA16F, 1536 x 864) in a scratch heap whose offsets shift with what came before them in the
    // frame, so turning the camera made new ones each frame ~1.2 MB from the last, each a new image. Left for the 600-present
    // sweep or the budget, ~200 dead ones (1.2 GB) filled an 8 GB card's VRAM in Hyrule Field, the driver paged it out and the
    // GPU's frame went from 15 to 35 ms. RX_VK_DEAD_TARGETS=0: as before
    static const bool dead_targets = !getenv("RX_VK_DEAD_TARGETS") || atoi(getenv("RX_VK_DEAD_TARGETS")) != 0;
    // (relink, 10/11 22:00) and every 4 presents while images are being made in numbers (32 and more since the last pass): in
    // Hyrule Castle Town's market, while the camera turns, the game's transient heap shifts every frame and ~20 targets a frame
    // are new images (27 384 x 384 depth targets, the screen-sized ones, a square depth target whose size changes by a pixel
    // or two a frame). Their old images, dead at once, waited up to 60 presents for this pass, so none was a spare when the
    // next frame's were made: 11459 images made anew against 660 recycled in 600 presents (hs950), ~1.1 ms a frame of the
    // presenting thread in the driver's memory binding (hs951), VRAM up and down by gigabytes (24 GB of dead targets let go
    // in one visit) and the image pool defragmented in passes of 40-130 ms. MEASURED (hs960-962): the spares stay under 170 MB
    // instead of peaking at 1239 MB (938 images), but the frame rate does not move (market 46.1 and 44.4 fps with it, 46.6
    // without; Kakariko 55.6 / 54.8 against 55.2): OPT-IN, RX_VK_DEAD_SWEEP_FAST=1
    static const bool fast_sweep = getenv("RX_VK_DEAD_SWEEP_FAST") && atoi(getenv("RX_VK_DEAD_SWEEP_FAST")) != 0;
    static uint64_t made_at_pass = 0;
    const bool churn = fast_sweep && dead_targets && st_made - made_at_pass >= 32;
    if (no_evict || (sweep && frame_no % (churn ? 4 : dead_targets ? 60 : 600))) return;
    made_at_pass = st_made;
    std::vector<std::pair<uint64_t, Texture*>> order;
    order.reserve(textures.size());
    for (auto& kv : textures) order.push_back({kv.second->last_frame, kv.second.get()});
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    // (the rendered textures by where their storage starts, for drawn_over_shifted)
    std::vector<const Texture*> by_start;
    if (dead_targets) {
        for (auto& [last, tex] : order)
            if (tex->gpu_written && tex->first_render_frame && tex->guest_size) by_start.push_back(tex);
        std::sort(by_start.begin(), by_start.end(), [](const Texture* a, const Texture* b) { return a->gpu < b->gpu; });
    }
    uint64_t longest = 0;
    for (const Texture* t : by_start) longest = std::max(longest, t->guest_size);
    std::vector<Texture*> gone;
    // (over the budget, what goes has gone unused for RX_VK_EVICT_MIN_UNUSED frames, 60 by default; it was 8. On an
    // 8 GB laptop card the VRAM sits at the driver's limit, the budget shrinks and this runs every 10 frames: with 8,
    // ~300 textures in a few minutes of Kokiri Forest were evicted and made again, all of them within 60 frames (200
    // within 10), uploaded and decoded again each time; and a 260 x 260 one the GPU renders and the game samples every
    // 40 frames came back empty each time (22 times; the lit ground black for a frame, a tiled pattern over the ground).
    // With 60: 2. The textures that are really done with still go, 52 frames later)
    static const uint64_t min_unused =
        getenv("RX_VK_EVICT_MIN_UNUSED") ? (uint64_t)std::max(1, atoi(getenv("RX_VK_EVICT_MIN_UNUSED"))) : 60;
    // (relink) a render target another image has since been drawn over (same storage, another size or format:
    // OoT's dynamic resolution makes a new set at each size in the same pool memory) holds nothing any more: it
    // goes like any other. Kept, they were 3.6 GB of 4.5 GB rendered, VRAM near the driver's limit, and the
    // driver's paging made submissions of seconds (5-9 fps for a minute)
    const auto drawn_over = [&](const Texture* tex) {
        if (!tex->gpu_written) return false;
        auto [a, e] = by_gpu.equal_range(tex->gpu);
        for (auto o = a; o != e; ++o)
            if (o->second != tex && o->second->last_written > tex->last_frame) return true;
        return false;
    };
    // (relink, issue 69) Whether another image was drawn into part of tex's storage after tex's own last drawing: that memory
    // holds the newer image's texels on the console, and writing tex back over it before eviction marks those pages written by
    // the CPU, so a finalized image drawn there since (the HUD's small labels and dialog frames, drawn inside an old full-screen
    // target's memory) is uploaded from bytes that never held it: noise over the d-pad icons, counts and dialog boxes until the
    // pause menu redraws them (players' logs: "upload over a drawn image" for 46x46 to 140x140 textures). Same-frame drawings
    // keep the write-back (which came last is not known). The drawn images by start, made the first time a write-back asks
    std::vector<std::tuple<uint64_t, uint64_t, uint64_t, const Texture*>> drawn_spans;   // (start, end, last drawn, image)
    uint64_t drawn_longest = 0;
    bool drawn_spans_made = false;
    const auto newer_drawing_inside = [&](const Texture* tex) {
        if (!drawn_spans_made) {
            drawn_spans_made = true;
            for (auto& [last, t] : order)
                if (t->gpu_written && t->last_written && t->guest_size) {
                    drawn_spans.emplace_back(t->gpu, t->gpu + t->guest_size, t->last_written, t);
                    drawn_longest = std::max(drawn_longest, t->guest_size);
                }
            std::sort(drawn_spans.begin(), drawn_spans.end());
        }
        const uint64_t lo = tex->gpu, hi = tex->gpu + tex->guest_size;
        auto it = std::lower_bound(drawn_spans.begin(), drawn_spans.end(),
                                   std::make_tuple(lo > drawn_longest ? lo - drawn_longest : 0, uint64_t{0}, uint64_t{0},
                                                   (const Texture*)nullptr));
        for (; it != drawn_spans.end() && std::get<0>(*it) < hi; ++it) {
            const auto& [s, e, when, other] = *it;
            if (other != tex && e > lo && when > tex->last_written) return true;
        }
        return false;
    };
    // (relink-amd) a render target of one level and layer whose storage another render target drew over from another start
    // after its last use (target_overlap.h): the transient targets above. Its texels are gone from that memory on the console too
    const auto drawn_over_shifted = [&](const Texture* tex) {
        if (!dead_targets || !tex->gpu_written || !tex->first_render_frame || !tex->guest_size || tex->levels != 1 ||
            tex->layers != 1 || tex->depth > 1)
            return false;
        const uint64_t lo = tex->gpu, hi = tex->gpu + tex->guest_size;
        auto it = std::lower_bound(by_start.begin(), by_start.end(), lo > longest ? lo - longest : 0,
                                   [](const Texture* t, uint64_t g) { return t->gpu < g; });
        for (; it != by_start.end() && (*it)->gpu < hi; ++it)
            if (*it != tex && target_overlap::shifted_over(lo, hi, tex->last_frame, (*it)->gpu, (*it)->gpu + (*it)->guest_size,
                                                           (*it)->last_written))
                return true;
        return false;
    };
    // (the transient targets: a frame's own, not sampled again, their storage drawn over by another since. 16 frames left
    // ~500 MB of them in Hyrule Castle Town's market at 20 fps (59 768 x 432 RGBA16F, 135 384 x 384, 41 1536 x 864 at a
    // time), VRAM at the driver's limit; the GPU's own use is checked below (last_value). RX_VK_DEAD_MIN_UNUSED=<frames>, 3)
    static const uint64_t dead_min_unused =
        getenv("RX_VK_DEAD_MIN_UNUSED") ? (uint64_t)std::max(1, atoi(getenv("RX_VK_DEAD_MIN_UNUSED"))) : 3;
    // (relink) a small texture the GPU drew in one frame that the game has finalized, with nothing drawn over its storage
    // since: the game may make a texture over that storage again and sample it without drawing it. OoT's terrain does that with its
    // tiles' 260 x 260 RG8 normal maps: drawn when a chunk comes in, finalized when it goes out of range, made again and sampled as
    // they are when it comes back. On the console the texels are still in that memory; here they were only in the image, and one
    // evicted came back empty (made again over storage the GPU rendered, not uploaded): streaks over the ground in square patches
    // after a while of play (issues 107 and 386). Kept, up to RX_VK_KEEP_FINALIZED_MB (512 by default; 0:
    // evicted as before), the least recently used beyond that going as before. (Not written back into the memory instead: the game
    // may have put other things there since, and a write-back over scene data once crashed it)
    static const uint64_t keep_finalized_max =
        (uint64_t)(getenv("RX_VK_KEEP_FINALIZED_MB") ? std::max(0, atoi(getenv("RX_VK_KEEP_FINALIZED_MB"))) : 512) << 20;
    const auto keep_finalized_old = [&](const Texture* tex) {
        if (!keep_finalized_max || !tex->gpu_written || !tex->released || !tex->first_written ||
            tex->first_written != tex->last_written || tex->bytes > (4ull << 20))
            return false;
        const auto g = gpu_owned.find(tex->gpu);   // (its storage's range still the one the GPU drew it in)
        if (g == gpu_owned.end() || g->second.first != tex->gpu + std::max<uint64_t>(tex->guest_size, 1)) return false;
        return !drawn_over(tex) && !drawn_over_shifted(tex);
    };
    // (relink, issue 47) The rule above knew a texture to keep by two signs that fail on their own: drawn in one frame alone (a
    // tile drawn over two frames, or drawn again later before it was finalized, was not), and its storage still listed under its
    // own range as the render targets' (a list of 65536 ranges whose lowest addresses leave it when it is full, which the
    // transient targets of shifting heaps fill in minutes). Either one failing, a finalized texture went at the next eviction
    // without its texels written anywhere (the write-back is for live ones), and made again it was empty: the striped ground in
    // Dodongo's Cavern after 5 to 15 minutes, on a 12 GB card whose budget the system's commit headroom had cut (issue 47; an AMD
    // log of issue 59 shows the budget at 3072 MB on a 16 GB card, its 22 kept tiles gone at once). Now a finalized texture the
    // GPU drew is kept as long as nothing took its storage since: no render target drew over it (same start, shifted, or any
    // other range overlapping it registered after it was finalized) and the CPU did not write it (then it is uploaded from
    // there when sampled again anyway). Same cap, RX_VK_KEEP_FINALIZED_MB, the least recently used going beyond it.
    // RX_VK_KEEP_DRAWN=0: the rule above alone, as before
    static const bool keep_drawn = !getenv("RX_VK_KEEP_DRAWN") || atoi(getenv("RX_VK_KEEP_DRAWN")) != 0;
    const auto storage_taken = [&](const Texture* tex) {
        const uint64_t lo = tex->gpu, hi = tex->gpu + std::max<uint64_t>(tex->guest_size, 1);
        auto it = gpu_owned.upper_bound(lo);
        if (it != gpu_owned.begin()) --it;
        for (; it != gpu_owned.end() && it->first < hi; ++it)
            if (it->second.first > lo && !(it->first == lo && it->second.first == hi) && it->second.second > tex->release_gen)
                return true;
        return false;
    };
    const auto rewritten = [&](Texture* tex) {
        if (!tex->released || !tex->guest || tex->gpu >= (1ull << 40)) return false;   // (a virtual pool's: its page walk is the
        static thread_local Ranges r;                                                    // sampling's to do)
        return texture_dirty(*tex, std::max(tex->upload_gen, tex->release_gen), r);
    };
    const auto keep_finalized = [&](Texture* tex) {
        if (!keep_drawn) return keep_finalized_old(tex);
        if (!keep_finalized_max || !tex->gpu_written || !tex->released || tex->bytes > (4ull << 20)) return false;
        return !drawn_over(tex) && !drawn_over_shifted(tex) && !storage_taken(tex) && !rewritten(tex);
    };
    // (what the old rule would have let go of these: drawn over more than one frame, its storage no longer listed as its own)
    const auto old_misses = [&](const Texture* tex, bool* frames, bool* unlisted) {
        *frames = !tex->first_written || tex->first_written != tex->last_written;
        const auto g = gpu_owned.find(tex->gpu);
        *unlisted = g == gpu_owned.end() || g->second.first != tex->gpu + std::max<uint64_t>(tex->guest_size, 1);
    };
    static std::unordered_set<uint32_t> caught_ids;   // (the textures it kept that the old rule would have evicted)
    uint64_t finalized_kept = 0, newly_kept_b = 0;
    size_t finalized_kept_n = 0, newly_kept_n = 0, newly_frames = 0, newly_unlisted = 0;
    if (keep_finalized_max)
        for (auto& [last, tex] : order)
            if (keep_finalized(tex)) {
                finalized_kept += tex->bytes, finalized_kept_n++;
                if (keep_drawn && !keep_finalized_old(tex)) {
                    bool frames = false, unlisted = false;
                    old_misses(tex, &frames, &unlisted);
                    newly_kept_n++, newly_kept_b += tex->bytes, newly_frames += frames, newly_unlisted += unlisted;
                }
            }
    if (frame_no % 600 == 0) {   // (issue 47: what the eviction keeps and loses of what the GPU drew; only when there is any)
        static int64_t was = -1;
        const int64_t lost = st_lost[0] + st_lost[1] + st_lost[2] + st_lost[3];
        const int64_t now = lost * 7 + st_lost_sampled * 3 + (int64_t)caught_ids.size() * 5 + (int64_t)newly_kept_n;
        if ((lost || newly_kept_n || !caught_ids.empty()) && now != was) {
            was = now;
            logf("vk: drawn textures: kept by RX_VK_KEEP_DRAWN that the old rule lets go: %zu now (%llu KB; drawn over more than one "
                 "frame %zu, storage not listed as its own %zu), %zu kept from an eviction so far; evicted with no other copy of their "
                 "texels: %lld (finalized not recognised %lld, past the cap %lld, over 4 MB %lld; live, not written back %lld), made "
                 "again since and sampled before any draw %lld, drawn first %lld", newly_kept_n,
                 (unsigned long long)(newly_kept_b >> 10), newly_frames, newly_unlisted, caught_ids.size(), (long long)lost,
                 (long long)st_lost[0].load(), (long long)st_lost[1].load(), (long long)st_lost[2].load(),
                 (long long)st_lost[3].load(), (long long)st_lost_sampled.load(), (long long)st_lost_drawn.load());
        }
    }
    if (finalized_kept && frame_no % 600 == 0) {
        std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, std::pair<size_t, uint64_t>> kinds;   // (w, h, layers, NVN format)
        for (auto& [last, tex] : order)
            if (keep_finalized(tex)) {
                auto& k = kinds[{tex->width, tex->height, tex->layers, tex->nvn_format}];
                k.first++, k.second += tex->bytes;
            }
        char line[512];
        int n = 0;
        for (const auto& [k, v] : kinds)
            if (n < 440)
                n += snprintf(line + n, sizeof line - n, " %ux%ux%u NVN %#x: %zu (%llu KB);", std::get<0>(k), std::get<1>(k),
                              std::get<2>(k), std::get<3>(k), v.first, (unsigned long long)(v.second >> 10));
        logf("vk: finalized textures the GPU drew once, kept for being made again: %zu (%llu KB):%s", finalized_kept_n,
             (unsigned long long)(finalized_kept >> 10), n ? line : "");
    }
    const uint64_t need_unused = sweep ? std::max<uint64_t>(120, min_unused) : min_unused;
    const uint64_t need_dead = dead_targets ? std::min(need_unused, dead_min_unused) : need_unused;
    static uint64_t n_dead, b_dead, dead_logged_at;
    // (relink) How far down a pass over the budget goes. A budget that is a size (the
    // card's share, a preset's) asks for its 7/8, as before. The 90% rule's and the driver's limit's are not sizes: each is
    // "what the textures hold, less the excess over a line", crossed again whenever anything grows. Cut to 7/8 of it, a few
    // MB over the line took an eighth of the cache, textures on screen a second before, made again within the camera's
    // turn and over the line again: in Castle Town Market entered after Hyrule Field on this 8 GB card (hs2070, 75 %) the
    // cache went 3.0 -> 2.5 -> 3.0 GB every few seconds, 225 to 760 textures retired a pass. For those two what goes is
    // the excess and 64 MB more, so that not every pass is one. MEASURED HERE (13/11, hs2110, Field then Market at 75 %,
    // two pairs): no gain (Market 53.2 / 53.5 without, 51.7 / 45.9 with it and the mirrors' trim); the textures retired
    // there are the dead transient targets of the sweep, not this rule's, and the Market alone runs the same as after the
    // Field (hs2111). OPT-IN: RX_VK_EVICT_EXCESS=1
    static const bool excess_only = getenv("RX_VK_EVICT_EXCESS") && atoi(getenv("RX_VK_EVICT_EXCESS")) != 0;
    uint64_t evict_to = budget / 8 * 7;
    if (excess_only) {
        constexpr uint64_t kExcessSlack = 64ull << 20;
        evict_to = total_bytes > size_budget ? size_budget / 8 * 7 : UINT64_MAX;
        if (budget < size_budget && total_bytes > budget) evict_to = std::min(evict_to, budget - std::min(budget, kExcessSlack));
    }
    for (auto& [last, tex] : order) {
        if ((!sweep && total_bytes <= evict_to) || frame_no - last < need_dead) break;
        const bool shifted = drawn_over_shifted(tex);
        if (frame_no - last < need_unused && !shifted) continue;   // (younger: only a dead transient target goes)
        if (tex->last_value > completed) continue;
        // (nor what the GPU wrote and the game still has: the image is its only copy, and one made again over that
        // storage started empty or from stale memory: a sky or course texture drawn once, garbage from then on.
        // RX_VK_EVICT_RENDERED=1: as before)
        static const bool evict_rendered = getenv("RX_VK_EVICT_RENDERED") != nullptr;
        // (one unused for 3600 presents (a minute) goes: a course left behind; the game draws it again when it comes
        // back to that course. Without it a course change kept 1.4 GB arrays and VRAM ran over)
        // (600 presents near what the driver allows, at the budget's 97%: past it the driver pages VRAM to system memory.
        // AMD's driver reports the use at most at what it allows, so "over it" never held there: keep_rendered.h.
        // RX_VK_KEEP_RENDERED_OVER=1: only past what it allows, as before)
        static const bool keep_over_only = getenv("RX_VK_KEEP_RENDERED_OVER") != nullptr;
        const uint64_t keep_rendered = keep_rendered::presents(known, used, allowed, keep_over_only);
        const bool overwritten = shifted || drawn_over(tex);   // (above)
        bool past_cap = false;
        if (finalized_kept && keep_finalized(tex)) {   // (above. Oldest first: beyond the cap the least recently used go)
            if (finalized_kept <= keep_finalized_max) {
                if (keep_drawn && !sweep && !keep_finalized_old(tex) && caught_ids.size() < 100000 && caught_ids.insert(tex->id).second) {
                    bool frames = false, unlisted = false;   // (issue 47: one the old rule evicted here)
                    old_misses(tex, &frames, &unlisted);
                    if (caught_ids.size() <= 60)
                        logf("vk: texture #%u %#llx %ux%u x%u NVN %#x the GPU drew, finalized, unused for %llu frames: kept, not evicted "
                             "(the old rule let it go: %s%s%s; %zu so far)", tex->id, (unsigned long long)tex->gpu, tex->width,
                             tex->height, tex->layers, tex->nvn_format, (unsigned long long)(frame_no - last),
                             frames ? "drawn over more than one frame" : "", frames && unlisted ? ", " : "",
                             unlisted ? "its storage not listed as its own" : "", caught_ids.size());
                }
                continue;
            }
            past_cap = true;
            finalized_kept -= tex->bytes;
            static int logged;
            if (logged++ < 100)
                logf("vk: kept finalized textures over %llu MB: #%u %#llx %ux%u NVN %#x goes (unused for %llu frames)",
                     (unsigned long long)(keep_finalized_max >> 20), tex->id, (unsigned long long)tex->gpu, tex->width,
                     tex->height, tex->nvn_format, (unsigned long long)(frame_no - last));
        }
        if (!overwritten && tex->gpu_written && !tex->released && !evict_rendered && frame_no - last < keep_rendered) continue;
        if (sweep && !overwritten) continue;
        // (relink) nor a live texture the GPU drew whose texels cannot be written back into its memory (ASTC kept as BC3, sparse,
        // past the write-back's size, ...): its image is the only copy, and one made again over that storage is not uploaded (the
        // memory counts as the GPU's), so it showed whatever its new memory held: the rainbow/garbled textures that spread over play
        // time on 4-8 GB cards (issue 993)? Up to 256 MB of such textures each stay; bigger ones (a whole area left behind) go as
        // before. OPT-IN (RX_VK_KEEP_UNFLUSHABLE=1) until a tester confirms it helps: a forced-eviction test here could not show it
        // (the texture that came back empty there was one the game had finalized), and keeping them costs VRAM on small cards.
        static const bool evict_unflushable = getenv("RX_VK_KEEP_UNFLUSHABLE") == nullptr;
        if (!overwritten && tex->gpu_written && !tex->released && !evict_unflushable && tex->bytes < (256ull << 20) && !flushable(*tex)) {
            static std::atomic<int> kept_logged{0};
            if (kept_logged.fetch_add(1) < 40)
                logf("vk: texture #%u %#llx %ux%u x%u NVN %#x the GPU drew kept, not evicted: its texels cannot be written back",
                     tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->layers, tex->nvn_format);
            continue;
        }
        // (and a small one never: its texels exist nowhere else, and it is made once and kept by the game. The sky's
        // 256 x 256 lookup table, unused while a menu was up, went and came back from memory as garbage: the rainbow
        // sky. The big ones that may go are a course left behind)
        // (a render target, drawn in the frames it was used in, goes: the dynamic resolution makes a new set of ~20 at
        // each size, and the old ones are not used again)
        const bool drawn_once = tex->last_written + 8 < tex->last_frame;
        if (!overwritten && tex->gpu_written && !tex->released && !evict_rendered && tex->bytes < (64ull << 20) && drawn_once) continue;
        // (nor a small one the GPU wrote in one frame alone: a table the game bakes once and samples now and then. The
        // pause screen's colour grading, 8 x 8 x 8, its slices drawn at boot and sampled next when the game is paused,
        // went after a minute unused, and the one made again over storage only the GPU had written stayed empty: the
        // pause blur black. Not a finalized one: the transient targets the game makes and finalizes every frame are
        // each "written in one frame", and kept so they added up, ~20 MB a minute)
        const bool baked = tex->first_written && tex->first_written == tex->last_written && tex->bytes <= (4ull << 20);
        if (!overwritten && tex->gpu_written && !tex->released && !evict_rendered && baked) continue;
        // (a texture the GPU drew that still holds the game's content goes into the game's memory first: made again later, it is
        // uploaded from there with what the GPU drew. Evicted without it, it came back empty or stale: a terrain chunk dark, a
        // tiled pattern over the Deku Tree's planks and Hyrule Field's path, with a 16 GB card's textures at the 6 GB budget
        // (issue 386). RX_VK_EVICT_NO_FLUSH=1: not written back, as before)
        static const bool no_flush = getenv("RX_VK_EVICT_NO_FLUSH") != nullptr;
        bool written_back = false;
        static std::atomic<int64_t> stale_skipped{0};
        const bool stale = !no_flush && !overwritten && tex->gpu_written && !tex->released && flushable(*tex) &&
                           newer_drawing_inside(tex);
        if (stale && ++stale_skipped % 50 == 1)
            logf("vk: write-back before eviction left out, another image drawn into its storage since: #%u %#llx %ux%u NVN %#x "
                 "(%lld so far)", tex->id, (unsigned long long)tex->gpu, tex->width, tex->height, tex->nvn_format,
                 (long long)stale_skipped.load());
        // (relink) a read-back that timed out is still on the GPU: this texture cannot be copied out yet, and evicted now it would go
        // with no copy and come back empty. It stays, its texels in its image, for a later pass (RX_VK_RB_KEEP=0: as before)
        if (!no_flush && !overwritten && tex->gpu_written && readback_busy() &&
            ((!stale && !tex->released && flushable(*tex)) || !(tex->released && (storage_taken(tex) || rewritten(tex))))) {
            static std::atomic<int> busy_logged{0};
            if (busy_logged.fetch_add(1) < 10)
                logf("vk: texture #%u %#llx kept for a later pass: a read-back is still on the GPU", tex->id, (unsigned long long)tex->gpu);
            continue;
        }
        if (!no_flush && !overwritten && !stale && tex->gpu_written && !tex->released && flushable(*tex) &&
            flush_texture(*tex, tex->gpu, tex->gpu + tex->guest_size)) {
            written_back = true;
            static std::atomic<int64_t> flushed{0};
            if (++flushed % 50 == 1) logf("vk: textures the GPU drew, written back into their memory before eviction: %lld so far", (long long)flushed.load());
        }
        // (issue 47: its texels nowhere else, and nothing took its storage: parked in system memory (park_texture), else noted, to
        // be told if it is made again and sampled)
        if (tex->gpu_written && !overwritten && !written_back &&
            !(tex->released && (storage_taken(tex) || rewritten(tex))) && !park_texture(*tex, frame_no))
            lost_note(*tex, frame_no, !tex->released ? 3 : past_cap ? 1 : tex->bytes > (4ull << 20) ? 2 : 0);
        // (relink) a copy of its image that timed out may still run: the image is let go only once the GPU is past it
        if (rb_pending && rb_keep_on()) tex->last_value = std::max(tex->last_value, rec_value + 1);
        if (shifted) n_dead++, b_dead += tex->bytes;
        watch_tex(tex, "evicted");
        if (!tex->gpu_written && tex->uploaded && !remade_skip_old()) {   // (above: made again, it is uploaded from memory)
            std::lock_guard lk(from_memory_mu);
            if (evicted_from_memory.size() > 50000) evicted_from_memory.clear();   // (a bound)
            evicted_from_memory[evicted_key(tex->gpu, tex->width, tex->height, tex->nvn_format)] = tex->guest_size;
        }
        if (remade_log_on()) {
            std::lock_guard lk(evicted_mu);
            if (evicted_at.size() > 20000) evicted_at.clear();   // (a bound: only the recent ones matter)
            evicted_at[evicted_key(tex->gpu, tex->width, tex->height, tex->nvn_format)] = {frame_no, tex->gpu_written};
            remade.erase(tex);
        }
        if (tex->prefetched_frame && !tex->drawn) st_pf_evicted++, pf_evicted_gpu.insert(tex->gpu);
        destroy_later(*tex);
        forget_gpu(tex);
        gone.push_back(tex);
    }
    for (auto it = textures.begin(); it != textures.end() && !gone.empty();) {
        auto g = std::find(gone.begin(), gone.end(), it->second.get());
        if (g != gone.end()) {
            gone.erase(g);
            it = textures.erase(it);
        } else {
            ++it;
        }
    }
    if (n_dead && frame_no >= dead_logged_at + 600) {   // (the dead transient targets let go so far, every 600 presents)
        dead_logged_at = frame_no;
        logf("vk: render targets drawn over from another start, let go: %llu so far (%llu MB)", (unsigned long long)n_dead,
             (unsigned long long)(b_dead >> 20));
    }
    const size_t n = order.size() - textures.size();
    if (n) logf("vk: %zu textures retired (%zu left, %llu MB)", n, textures.size(), (unsigned long long)(total_bytes >> 20));
}

void texture_log_guest(const Texture* t) {
    if (!t || !t->guest_size) return;
    std::vector<uint8_t> b(65536);
    char lv[512] = "";
    int k = 0;
    uint64_t all_nz = 0, all_unmapped = 0;
    for (uint32_t l = 0; l < std::max(1u, t->d.levels) && l < 16; l++) {
        const uint64_t lo = host->tex_level_offset(&t->d, l);
        const uint64_t hi = l + 1 < std::max(1u, t->d.levels) ? host->tex_level_offset(&t->d, l + 1) : t->guest_size;
        uint64_t nz = 0, unmapped = 0, pages = 0, empty_pages = 0;
        for (uint64_t off = lo; off < hi; off += 65536) {
            const uint64_t n = std::min<uint64_t>(65536, hi - off);
            if (!host->gpu_read(t->gpu + off, b.data(), n)) { unmapped += n; continue; }
            uint64_t page_nz = 0;
            for (uint64_t i = 0; i < n; i++) page_nz += b[i] != 0;
            nz += page_nz, pages++, empty_pages += !page_nz;
        }
        all_nz += nz, all_unmapped += unmapped;
        if (k < 480)
            k += snprintf(lv + k, sizeof lv - k, " L%u: %llu KB, %llu not zero, %llu of %llu mapped pages empty%s;", l,
                          (unsigned long long)((hi - lo) >> 10), (unsigned long long)nz, (unsigned long long)empty_pages,
                          (unsigned long long)pages, unmapped ? " (part unmapped)" : "");
    }
    const uint64_t g0 = host->gpu_guest(t->gpu);
    logf("vk: dump guest memory of #%u %#llx %ux%u NVN %#x (guest %#llx%s): %llu bytes not zero, %llu KB unmapped;%s", t->id,
         (unsigned long long)t->gpu, t->width, t->height, t->nvn_format, (unsigned long long)g0,
         t->gpu >= (1ull << 40) ? ", a virtual pool's" : "", (unsigned long long)all_nz,
         (unsigned long long)(all_unmapped >> 10), lv);
}

void texture_released(const nvn_tex* t) {
    if (!t) return;
    auto [a, b] = by_gpu.equal_range(t->gpu);
    for (auto it = a; it != b; ++it)
        if (it->second->gpu_written && !it->second->released) {
            it->second->released = true, it->second->release_gen = memory_generation();
            watch_tex(it->second, "finalized");
            static int logged;   // (a big one: the course maps' kind)
            if (it->second->bytes >= (32ull << 20) && logged++ < 40)
                logf("vk: texture #%u %#llx %ux%u x%u NVN %#x (%llu MB, rendered or copied into) finalized by the game",
                     it->second->id, (unsigned long long)it->second->gpu, it->second->width, it->second->height,
                     it->second->layers, it->second->nvn_format, (unsigned long long)(it->second->bytes >> 20));
        }
}

uint64_t texture_made() {
    return st_made;
}
void texture_unswizzle_stats(int64_t* bytes, int64_t* ns) {
    *bytes = st_unswizzle_bytes, *ns = st_unswizzle_ns;
}
size_t texture_count() {
    return textures.size();
}
uint64_t texture_bytes() {
    return total_bytes;
}
void texture_stats(int64_t* uploads, int64_t* astc_gpu, int64_t* bytes_uploaded) {
    *uploads = st_uploads, *astc_gpu = st_astc, *bytes_uploaded = st_bytes;
}

/// ReadTexels / WriteTexels: the CPU's copy of a region in guest memory (block linear, the Switch 2 GOB swizzle).
/// A write also stamps the pages, so the image is uploaded again; a texture the GPU wrote is read from guest memory
/// as it is (its newest texels are in the image: not yet read back).
void texture_read_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, uint8_t* data,
                         uint64_t row, uint64_t img, bool write) {
    if (!t || !t->gpu || !r) return;
    {   // (RX_VK_WATCH_RANGE: ReadTexels / WriteTexels of textures overlapping it, 400 lines)
        static const std::pair<uint64_t, uint64_t> range = [] {
            unsigned long long a = 0, b = 0;
            if (const char* e = getenv("RX_VK_WATCH_RANGE")) sscanf(e, "%llx:%llx", &a, &b);
            return std::pair<uint64_t, uint64_t>{a, b};
        }();
        static int logged;
        if (range.second && t->gpu < range.second && t->gpu + std::max<uint64_t>(t->L.size, 1) > range.first && logged++ < 400)
            logf("vk: watch range %s %#llx %ux%u NVN %#x level %u layer %u region (%d,%d %dx%d) mapped %s", write ? "WriteTexels" : "ReadTexels",
                 (unsigned long long)t->gpu, t->d.width, t->d.height, t->d.format, level, layer0, r->xoffset, r->yoffset,
                 r->width, r->height, host->gpu_guest(t->gpu + host->tex_level_offset(&t->d, level)) ? "(level start yes)" : "(level start no)");
    }
    int bw = 1, bh = 1;
    const int bpb = nvn_block_size(t->d.format, &bw, &bh);
    if (bpb <= 0) return;
    const nvn_texdesc& d = t->d;
    const uint32_t lw = (std::max(1u, d.width >> level) + bw - 1) / bw;
    const uint32_t lh = d.target == NVN_TEXTURE_TARGET_1D || d.target == NVN_TEXTURE_TARGET_1D_ARRAY
                            ? 1 : (std::max(1u, d.height >> level) + bh - 1) / bh;
    const bool vol = d.target == NVN_TEXTURE_TARGET_3D;
    const uint64_t base = t->gpu + host->tex_level_offset(&d, level);
    unsigned th = 0, td = 0;
    host->tex_level_tiles(&d, level, &th, &td);
    const uint32_t x0 = (uint32_t)std::max(0, r->xoffset) / bw, y0 = (uint32_t)std::max(0, r->yoffset) / bh;
    const uint32_t w = (uint32_t)(std::max(0, r->width) + bw - 1) / bw, h = (uint32_t)(std::max(0, r->height) + bh - 1) / bh;
    const uint32_t z0 = (uint32_t)std::max(0, r->zoffset), dd = (uint32_t)std::max(1, r->depth);
    const uint64_t pitch = row ? row : (uint64_t)w * bpb, image = img ? img : pitch * h;
    const bool linear = nvn_tex_is_linear(&d);
    const uint32_t stride = linear ? (d.stride ? d.stride : host->tex_linear_stride(&d)) : 0;
    const uint64_t gobs_x = ((uint64_t)lw * bpb + 63) >> 6;
    const uint64_t rows_y = (lh + (8u << th) - 1) >> (3 + th);
    const uint64_t block = 512ull << (th + td);
    for (uint32_t k = 0; k < dd; k++) {
        const uint32_t z = vol ? z0 + k : 0;
        const uint64_t layer_base = base + (vol ? 0 : (uint64_t)(layer0 + z0 + k) * t->L.layer_size);
        for (uint32_t y = 0; y < h && y0 + y < lh; y++) {
            uint8_t* line = data + k * image + y * pitch;
            const uint32_t yy = y0 + y;
            for (uint32_t xb = 0; xb < (uint64_t)w * bpb;) {
                const uint32_t xbyte = x0 * bpb + xb;
                uint64_t off;
                uint32_t run;
                if (linear) {
                    off = (uint64_t)yy * stride + xbyte;
                    run = w * bpb - xb;
                } else {   // (16 bytes of a GOB row are contiguous)
                    const uint64_t gob = ((xbyte & 63) >> 5) << 8 | ((yy & 7) >> 2) << 7 | ((xbyte & 31) >> 4) << 6 |
                                         ((yy >> 1) & 1) << 5 | (yy & 1) << 4 | (xbyte & 15);
                    off = (uint64_t)(z >> td) * gobs_x * rows_y * block + (uint64_t)(yy >> (3 + th)) * gobs_x * block +
                          (uint64_t)(xbyte >> 6) * block + ((uint64_t)(z & ((1u << td) - 1)) << (9 + th)) +
                          ((uint64_t)((yy >> 3) & ((1u << th) - 1)) << 9) + gob;
                    run = std::min<uint32_t>(16 - (xbyte & 15), w * bpb - xb);
                }
                if (write) host->gpu_write(layer_base + off, line + xb, run);
                else host->gpu_read(layer_base + off, line + xb, run);
                xb += run;
            }
        }
    }
    if (write) {
        const uint64_t guest = host->gpu_guest(t->gpu);
        if (guest) memory_stamp(guest, t->L.size);
        auto [a, b] = by_gpu.equal_range(t->gpu);
        for (auto it = a; it != b; ++it) it->second->gpu_written = false, it->second->checked_epoch = 0;
    }
}

} // namespace mkwvk
