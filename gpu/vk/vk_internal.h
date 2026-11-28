// The Vulkan back end's shared state (gpu/vk).
#pragma once

#include <functional>
#include <cstdint>
#include <array>
#include <atomic>
#include <mutex>
#include <source_location>
#include <string>
#include <vector>
#include <cstdlib>
#include <algorithm>

#include "vk_loader.h"
#include "vk_api.h"

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define RELINK_RDTSC() ((uint64_t)__rdtsc())
#define RELINK_PAUSE() _mm_pause()
#elif defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#define RELINK_RDTSC() ((uint64_t)__rdtsc())
#define RELINK_PAUSE() _mm_pause()
#endif

typedef struct VmaAllocation_T* VmaAllocation;   // (vk_mem_alloc.h's handle)

namespace mkwvk {

extern std::vector<std::string> gpu_device_names;
extern const MkwVkHost* host;
void logf(const char* fmt, ...);
void queue_flush_locked();   // (vk_replay.cpp, RX_VK_BATCH: held submits out; dev.present_mu held)
void queue_flush();          // (the same, taking dev.present_mu)
// (relink) held submits out, then vkDeviceWaitIdle with the present queue's lock taken too (dev.present_mu held): the device's
// every queue is synchronized by the host around it
void device_wait_idle_locked();

struct Device {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceFeatures features{};
    VkDevice device = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    // extensions in use
    bool mesh_shader = false, external_memory_host = false, external_memory_fd = false, dma_buf_import = false, pipeline_library = false,
         graphics_pipeline_library = false, custom_border_color = false, dynamic_state3 = false,
         depth_clip_control = false, null_descriptor = false, index_uint8 = false, push_descriptor = false,
         conditional_rendering = false, occlusion_precise = false, host_query_reset = false, provoking_vertex = false, vertex_divisor = false, stencil_export = false, memory_budget = false,
         checkpoints = false,   // (RX_VK_CHECKPOINTS: VK_NV_device_diagnostic_checkpoints)
         buffer_marker = false, // (RX_VK_CHECKPOINTS=1 without the NV extension: VK_AMD_buffer_marker, AMD and Intel)
         device_fault = false,  // (VK_EXT_device_fault: what a lost device faulted on)
         sparse_images = false, // (sparse resident 2D images on the queue: the terrain's huge arrays)
         sparse_buffers = false, // (sparse-bound buffers on the queue: a pool imported as several dma-bufs)
         view_2d_of_3d = false, // (VK_EXT_image_2d_view_of_3d: a 3D texture a 2D sample instruction reads)
         coop_matrix = false,   // (VK_KHR_cooperative_matrix with its feature)
         max_reconvergence = false,   // (relink, EDEN_NX2_MAXRECONV=1: VK_KHR_shader_maximal_reconvergence with its feature)
         float_atomic_add = false,    // (relink: VK_EXT_shader_atomic_float, buffer float32 adds)
         native_mma = false;    // (HMMA on it: the cooperative matrix test passed, vk_coopmat.cpp)
    bool eds3_polygon = false, eds3_clamp = false, eds3_blend = false, eds3_a2c = false;
    bool mesh_fallback = false;   // (relink) no VK_EXT_mesh_shader: task and mesh programs as compute shaders (vk_shader.cpp)
    // (relink, RX_VK_MESH_FALLBACK_TASK_ONLY=1) the GPU has mesh shaders, but the programs with a task stage run as compute: mesh-only
    // programs stay native
    bool task_mesh_fallback = false;
    bool uses_mesh_fallback(bool has_task) const { return mesh_fallback || (task_mesh_fallback && has_task); }
    VkPhysicalDeviceVulkan12Features vk12{};
    VkPhysicalDeviceVulkan13Features vk13{};
    VkShaderStageFlags sg32_stages = 0;   // (stages that run at 32 lanes when asked: the size the translated programs assume)
    bool big_warp = false;   // (graphics stages that may run wider than 32 lanes, not held to 32: AMD's. The translation then
                             // keeps each 32-lane group apart: Profile::warp_size_potentially_larger_than_guest)
    bool gather_offset = false;   // (relink: gathers nudged by 1/512 of a texel, AMD's and Intel's drivers: coopmat_init, make_profile)
    uint32_t max_push_descriptors = 0;
    // no window (HOS_HEADLESS): presents go to an image of their own, which RX_VK_SHOTS can write out
    bool offscreen = false;
    // the window
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swap_format = VK_FORMAT_UNDEFINED;
    VkPresentModeKHR swap_mode = VK_PRESENT_MODE_FIFO_KHR;   // (relink: low_cap_repeats holds frames on FIFO only)
    VkExtent2D swap_extent{};
    std::vector<VkImage> swap_images;
    std::vector<VkSemaphore> swap_rendered;   // present waits belong to acquired images, not frame slots
    std::mutex present_mu;   // (the swapchain: presents and resizes)
    std::atomic<uint64_t> swap_resize{0};   // (a new window size, width << 32 | height: the next present makes the swapchain)
    // (relink) a queue of a compute family for vkQueuePresentKHR alone (vk_main.cpp create_device; RX_VK_PRESENT_QUEUE=0 / 1).
    // VK_NULL_HANDLE: presents go on `queue` under present_mu. Its own lock: taken after present_mu, never before it
    VkQueue present_queue = VK_NULL_HANDLE;
    std::mutex present_queue_mu;
    uint32_t present_family = 0;   // (present_queue's family, the swapchain's images shared with it)
};
extern Device dev;

// (relink) storage buffers are bound, and translated, at 16 bytes at least: the translator reads 8- and 16-byte accesses as vectors
// (offset >> 3, >> 4), exact only when the binding starts on 16. AMD and Intel report 4, and an aligned read took the vector before.
// RX_VK_SSBO_ALIGN16=0: the device's own minimum (A/B; the value is in disk_stamp)
inline uint64_t storage_binding_align() {
    static const uint64_t a = [] {
        const char* e = getenv("RX_VK_SSBO_ALIGN16");
        const uint64_t floor_ = (e && atoi(e) == 0) ? 4 : 16;
        return std::max<uint64_t>(dev.props.limits.minStorageBufferOffsetAlignment, floor_);
    }();
    return a;
}

/// A range of guest memory as the GPU sees it: a buffer (an imported pool), the offset in it, and its device address
struct BufferRef {
    VkBuffer buffer = VK_NULL_HANDLE;
    uint64_t offset = 0, size = 0;
    VkDeviceAddress address = 0;
    // The binding aliases CPU-writable guest memory. Unlike a VRAM mirror, its
    // bytes can change after command recording and before the GPU reads them.
    bool direct = false;
    explicit operator bool() const {
        return buffer != VK_NULL_HANDLE;
    }
};
bool memory_init();                                   // vk_memory.cpp
void memory_cpu_owned(uint64_t guest, uint64_t size);   // (relink: words the replay writes on the CPU, left out of write-backs)
void memory_table_begin();                         // (relink: a recording's page table changes held back for its upload commands)
bool memory_table_flush();
uint64_t memory_guest_pages();                        // (relink: the device address of guest memory's page table, 0: none)
void memory_sync();                                   // (at each submit: pools the game made or let go)
BufferRef gpu_buffer(uint64_t gpu, uint64_t size);   // (empty when no pool holds the range)
/// A range as a binding of the replay sees it: the pool's VRAM mirror when it has one (vk_memory.cpp), else the
/// imported pool. written: the GPU may write it (copied back to guest memory at the submission's end).
BufferRef gpu_buffer_bind(uint64_t gpu, uint64_t size, bool written);
/// Changes when a read binding remembered earlier must be looked up again (a pool left, a mirror was made, a new submission)
uint64_t gpu_bind_stamp();
/// Around each submission's recording: mirrors wanted since the last one are made (begin), what the GPU wrote into
/// mirrors goes back to guest memory (end, outside any pass, before the closing barrier)
void memory_begin_submission();
void memory_sync_mirrors_before_segments();   // (relink: vk_memory.cpp)
bool probe_on();                                // (relink: vk_draw.cpp, RX_VK_PROBE)
bool probe_serial();
void probe_dump_all(const char* why);
void probe_log(uint64_t frame);
void memory_end_submission(VkCommandBuffer cmd);
bool pools_mirrored();   // (vk_memory.cpp: the buffer pools have VRAM mirrors, the discrete GPUs by default)
/// (relink, RX_VK_WB_LAZY) pages whose write-back was put off wait for the frame's flush; and that flush queued into the
/// recording being made (between its memory_begin_submission and memory_end_submission)
bool memory_wb_pending();
void memory_wb_flush_queue();
bool memory_wb_flush_own();
/// The game made a memory pool (gpu address, bytes): imported in the background, before it is used
/// RX_VK_CHECKPOINTS: the draws the GPU reached, logged once the device is lost (vk_draw.cpp)
void checkpoints_report();
/// The GPU finished nothing for that long while work waited on it (issue 7): the markers, once a run (vk_draw.cpp)
void gpu_stall_report(double seconds, uint64_t done, uint64_t waited);
/// VK_AMD_buffer_marker's buffer, for RX_VK_CHECKPOINTS on a device without the NV checkpoints (vk_draw.cpp)
void buffer_markers_init();
void coopmat_init();   // vk_coopmat.cpp (once the device is made)
/// A marker of another kind of GPU work (m: mirror sync, b: write-back, u: texture upload, g: GPU unswizzle; key: its
/// pool or texture), RX_VK_CHECKPOINTS
void checkpoint_mark(VkCommandBuffer cmd, uint64_t key, char kind);
/// (igpu-fix) the same with a line of text for the report (A: ASTC decode, E: BC3 encode, R: resize blit, Z: a texture's uploads ended)
void checkpoint_note(VkCommandBuffer cmd, uint64_t key, char kind, const char* fmt, ...);
/// (igpu-fix) an AMD integrated GPU with AMD's own Windows driver: where the CPU decodes the ASTC and each present waits for
/// its frame's GPU work by default (vk_texture.cpp)
bool amd_igpu();

/// Parallel replay (vk_replay.cpp, RX_VK_PARALLEL): while segments of a submission are recorded on several threads,
/// what they share (textures and their uploads, programs, pipelines, samplers, pools and memory stamps) is used under
/// one lock; the per-draw caches are each thread's own
extern std::atomic<bool> par_active;
// (relink) set by dispatch() when it records one of OoT's exposure programs (vk_draw.cpp: the sky light sums): the parallel
// replay keeps such a command buffer on one thread (vk_replay.cpp replay_handle)
extern thread_local bool replay_saw_exposure;
extern std::atomic<int64_t> par_lock_wait_ns, par_locks;   // (contention: the time threads waited for it)
std::recursive_mutex& par_mutex();
int64_t par_now_ns();
bool par_lock_profile_on();
void par_lock_profile_note(const char* file, uint32_t line, int64_t wait_ns);
void par_lock_profile_report();
struct ParLock {
    bool on;
    explicit ParLock(bool want = true, std::source_location at = std::source_location::current())
        : on(want && par_active.load(std::memory_order_relaxed)) {
        if (!on) return;
        par_locks.fetch_add(1, std::memory_order_relaxed);
        if (par_mutex().try_lock()) return;
        const int64_t t0 = par_now_ns();
        par_mutex().lock();
        const int64_t waited = par_now_ns() - t0;
        par_lock_wait_ns.fetch_add(waited, std::memory_order_relaxed);
        if (par_lock_profile_on()) par_lock_profile_note(at.file_name(), at.line(), waited);
    }
    ~ParLock() {
        if (on) par_mutex().unlock();
    }
    ParLock(const ParLock&) = delete;
    ParLock& operator=(const ParLock&) = delete;
};
void memory_pool_created(uint64_t gpu, uint64_t size);
/// Whether guest memory in [lo, hi) is in an imported pool, live or retired (the GPU may read or write it)
int memory_guest_imported(uint64_t lo, uint64_t hi);
/// (relink) The newest write-back of guest [guest, guest + size) the GPU is past (`done`), 0 when none is known (vk_memory.cpp)
uint64_t memory_readback_landed(uint64_t guest, uint64_t size, uint64_t done, uint64_t* pending);
/// (relink, experiment, RX_VK_LATE_SEQ=1) the write-backs this thread has noted since its last submit are in the submit
/// numbered seq on the recordings' timeline (vk_replay.cpp submit_recording)
void memory_wb_seq_assign(uint64_t seq);
uint64_t vk_rec_completed();                 // (vk_replay.cpp: the GPU's progress on the recordings' timeline)
bool vk_rec_wait(uint64_t seq, uint32_t ms);  // (and a wait for one of its numbers; true when the GPU is past it)
/// (relink, RX_VK_METER_ZERO / RX_VK_METER_HOLD) the start of a block OoT's exposure programs write, noted where they bind
/// it; and whether guest is one
void memory_meter_range(uint64_t guest, uint64_t size);
bool memory_is_meter(uint64_t guest);
/// (relink) The game no longer held for the GPU's whole frame at its first submit. RX_VK_FAST_SYNC=1 turns
/// on its four parts together; each has its own variable, which decides when it is set ("0": off):
///   RX_VK_METER_ZERO  the exposure meter's sums cleared on the GPU right before the programs that add to them
///   RX_VK_METER_HOLD  the game's read of those sums given the last result again when no new one has landed
///   RX_VK_LATE_SEQ    a capture's late pages wait for the submit that holds their write-back, not the submission's last
///   RX_VK_CAPTURE_WAIT_WHO (2 with it)  the presenting thread's captures do not wait
/// On by default on every card (the maintainer's choice of 19/11; measured and watched on NVIDIA only: on AMD and Intel
/// cards nobody has looked at it yet). RX_VK_FAST_SYNC=0 turns it off.
inline bool fast_sync_all() {
    static const bool all = getenv("RX_VK_FAST_SYNC") ? atoi(getenv("RX_VK_FAST_SYNC")) != 0 : true;
    return all;
}
inline bool fast_sync_part(const char* name) {
    if (const char* e = getenv(name)) return atoi(e) != 0;
    return fast_sync_all();
}
/// (relink, experiment, RX_VK_LATE_SEQ=1) pages whose GPU-written words are cleared on the GPU before they are added to
/// (the exposure meter's with RX_VK_METER_ZERO, the sky light's sums): a capture's copy of them waits for no write-back
void memory_no_late(uint64_t guest, uint64_t size);
/// (relink) The game freed the address region [lo, hi): what no import holds of it is decommitted (vk_memory.cpp)
void memory_guest_release(uint64_t lo, uint64_t hi);
void memory_stats(int64_t* mirrors, uint64_t* mirror_mb, int64_t* sync_bytes, int64_t* sync_copies, int64_t* wb_bytes);
/// (relink) pools imported on a replay thread (and their ns), waits for the background importer (and their ns)
void memory_import_stats(int64_t* imports, int64_t* import_ns, int64_t* bg_waits, int64_t* bg_wait_ns);
// Page write generations (vk_memory.cpp, after totk-pc-recomp's vk_memory.c): at each submit the guest pages the CPU
// wrote since the last one (the soft write watch) are stamped with a new generation; a texture uploaded at
// generation g is stale when a page of its storage carries a newer one. GPU writes into guest memory that textures
// may be read from (storage buffers, buffer copies) are stamped the same way.
void memory_collect_written();
/// RX_VK_CAPTURE (on with the mirrors; =0 off): at a submit, on the submitting thread, the pages the CPU wrote since the
/// last one, and a copy of them as they are then; the replay stamps them and fills the mirrors from that copy
void memory_capture_submit();
/// The replay of the next submit: its capture (false: none, the pages are collected now as before)
bool memory_take_capture(uint64_t value, uint64_t completed);
bool memory_capture_now(uint64_t value, uint64_t completed);   // (relink: made and taken at once)
/// The submission the replay records next (bindings note it: a pool's mirror is in use until it is done)
void memory_recording_value(uint64_t value, uint64_t completed);
/// RX_VK_TEX_CAPTURE (on with the capture; =0 off): the storage of a texture uploaded from guest memory joins the
/// capture (its pool up to 256 MB, else its 2 MB regions), and what the capture took of it is kept for the uploads
void memory_note_texture_upload(uint64_t guest, uint64_t size);
/// Whether [guest, guest + n) has pages kept as a capture took them
bool memory_has_shadow(uint64_t guest, uint64_t n);
/// A read of guest memory by the replay as the submission being recorded had it: the pages a kept capture holds from
/// there (the game writes several submits ahead of the replay), the rest from guest memory. False when unreadable
bool memory_read_as_submitted(uint64_t gpu, void* dst, uint64_t n);
uint64_t memory_capture_view();          // (bumped when a capture is published or any page is stamped)
uint32_t memory_page_stamp(uint64_t gpu); // (that address's page only)
uint64_t gpu_pool_end(uint64_t gpu);   // (relink) where the memory pool holding that address ends, 0: in none (vk_memory.cpp)
uint64_t gpu_pool_start(uint64_t gpu); // (EvilOOT) and where it begins
bool create_buffer_cached(uint64_t size, VkBufferUsageFlags usage, VkBuffer& buffer, VmaAllocation& allocation,
                          void** mapped, bool dedicated = false);   // (vk_vma.cpp: cached host memory, mapped)
void flush_mapped(VmaAllocation allocation, uint64_t size);
void invalidate_mapped(VmaAllocation allocation, uint64_t size);   // (the CPU is to read what the GPU wrote: a no-op in coherent memory)
void memory_stamp_gpu(uint64_t guest, uint64_t size);   // (a GPU write: memory_stamp, and the pages noted)
void memory_protect_gpu(uint64_t guest, uint64_t size);  // (RX_VK_PROTECT_BARE=1: pages a shader writes through a table pointer)
/// (vk_replay.cpp) guest memory as the stream's place sees it: as submitted, the stream's uniform updates before it over it
bool ub_read(uint64_t addr, void* dst, uint64_t n);
/// [guest, guest + n) as of the submit being replayed: live itself, or scratch holding it with the kept pages over it
const uint8_t* memory_as_submitted(uint64_t guest, const uint8_t* live, uint64_t n, std::vector<uint8_t>& scratch);
void memory_drop_shadow(uint64_t guest, uint64_t size);   // (a write the capture did not take: the copies go)
/// (EvilBoyce) the newest submission value whose write-back reaches into [guest, guest + size) (0: none ever); *ever set
/// when any write-back ever did
uint64_t memory_writeback_value(uint64_t guest, uint64_t size, bool* ever);
/// (relink) the waits on those write-backs, opt-in: RX_VK_READBACK_WAIT=1 (a CPU read of GPU results, invalidate) and
/// RX_VK_CAPTURE_WAIT=1 (a submit's capture of pages a write-back still on the GPU writes). On, each held the game's thread
/// for the GPU: 45 fps above the Kokiri forest against 51 with the capture wait off (hs330 / hs336); the white flashes they
/// were for are the sky sums, zeroed on the GPU at their own dispatches (vk_draw.cpp)
bool memory_readback_wait_on();
bool memory_capture_wait_on();
inline bool memory_readback_waits() { return memory_readback_wait_on() || memory_capture_wait_on(); }
void memory_note_readback(uint64_t guest, uint64_t size);   // (PR 430) a CPU read of GPU results: see memory_rb_refresh
bool memory_rb_refresh(VkCommandBuffer up);
void memory_rb_recording_begun();   // (relink) at a recording's start, on its thread: the submission it joins (memory_rb_refresh)
void memory_rb_segments_begin(uint64_t base, uint64_t n);   // (and a parallel replay's segments: their order, base on)
/// (relink) a range a program may write in the mirror that is not bound as written (not copied back): memory_rb_refresh
void memory_note_gpu_write(uint64_t gpu, uint64_t size);
/// (relink) a small buffer bound by a draw of a 2D pass (one colour target, no depth): what the submit-time capture takes by
/// default (vk_memory.cpp capture_mode 2)
void memory_note_ui_buffer(uint64_t gpu, uint64_t size);
extern thread_local uint64_t ui_note_max;   // (relink: the largest buffer it notes on this thread, 64 KB unless a dispatch narrows it)
extern thread_local bool ui_note_rb_only;   // (relink: only buffers on a page the game reads GPU results in)
void memory_note_read_range(uint64_t guest, uint64_t size);   // (relink: the game is about to read GPU results there)
/// (vk_replay.cpp) The GPU's progress on the recordings' timeline, and a wait for it to reach v
uint64_t vk_timeline_completed();
bool vk_on_present_thread();   // (relink: the calling thread is the game's presenting thread)
int vk_value_is_mine(uint64_t v);   // (relink, diagnostic: the calling thread began that timeline value's recording: 1, 0, -1 unknown)
uint64_t vk_present_value();        // (relink: the newest timeline value begun when the last present came)
void vk_timeline_wait(uint64_t v);
uint32_t memory_generation();
/// (relink) bumped each time a pool leaves the table or its buffer is given back (vk_memory.cpp pools_gen): what was made over a
/// pool's buffer before may be over a destroyed one now (texel_buffer_view)
uint64_t memory_pools_generation();
/// 1: a page of [guest, guest + size) was written after generation gen; 0: none was
bool memory_written_since(uint64_t guest, uint64_t size, uint32_t gen);
void memory_stamp(uint64_t guest, uint64_t size);   // a write the watch does not see (GPU writes, host writes)
/// The page runs of [guest, guest + size) written after gen, as byte ranges from guest (appended to out)
void memory_written_runs(uint64_t guest, uint64_t size, uint32_t gen, std::vector<std::pair<uint64_t, uint64_t>>& out);
uint64_t memory_pages_collected();                  // (statistics)

/// An NVN format as Vulkan stores it (vk_formats.cpp): ASTC is decoded to RGBA8, block_w x block_h
/// Bytes per block and block size of an NVN format (ASTC blocks are 16 bytes)
int nvn_block_size(int format, int* bw, int* bh);

struct VkFormatInfo {
    VkFormat format;
    bool astc;
    int block_w, block_h;
};
VkFormatInfo vk_format(int nvn_format);
bool is_depth_format(VkFormat f);
bool has_stencil(VkFormat f);

// device memory (vk_vma.cpp, Vulkan Memory Allocator)
bool vma_init(PFN_vkGetInstanceProcAddr gipa);
bool create_image(const VkImageCreateInfo& ci, VkImage& image, VmaAllocation& allocation, bool dedicated = false);
void destroy_image(VkImage image, VmaAllocation allocation);
/// (relink) fn on the thread that destroys images, in order (vk_vma.cpp): a driver call the render thread need not wait for
void reap(std::function<void()> fn);
/// (relink, 0.7.9.4) the texture decoders' compute pipelines, made at the start (vk_texture.cpp)
void texture_pipelines_ahead();
/// (relink, 0.7.9.4) an image over the memory of another's allocation (vk_vma.cpp)
bool create_aliasing_image(VmaAllocation over, const VkImageCreateInfo& ci, VkImage& image);
/// (relink, 0.7.9.4) the indirect mesh draws of a stretch between two of the game's barriers, converted at its start (vk_draw.cpp)
struct MeshDraw {
    const void* op;
    uint64_t indirect;
    int32_t max, stride;
};
bool mesh_ahead_on();
void mesh_op_set(const void* op);
void mesh_convert_ahead(VkCommandBuffer cmd, const MeshDraw* draws, size_t count);
/// (relink, 0.7.9.4) A submit or a present under way (vk_vma.cpp): the reaper lets the driver have it first. DriverTurn t; around
/// each vkQueueSubmit2 / vkQueuePresentKHR of the frame's path
extern std::atomic<int> driver_turns;
struct DriverTurn {
    DriverTurn() { driver_turns.fetch_add(1, std::memory_order_relaxed); }
    ~DriverTurn() { driver_turns.fetch_sub(1, std::memory_order_release); }
};
/// What an allocation really takes (VkMemoryRequirements.size: padding, alignment, the driver's metadata), 0 for none
uint64_t allocation_size(VmaAllocation allocation);
/// (dedicated: its own memory object, not a share of a 64 MB block: for the 16 to 32 MB ones that fit two to a block and leave
/// the rest of it free; RX_VK_BLOCK_BUFFERS=1: as before)
extern thread_local int image_pool_hint;   // vk_vma.cpp (relink): 1 = a game asset (RX_VK_ASSET_POOL), 0 = the rest
// (relink) The image pool's defragmentation (vk_vma.cpp, driven by vk_texture.cpp texture_defrag_step): a pass moves some
// allocations; each move's image is made again at dst and its contents copied, or the move ignored, or the allocation destroyed
struct ImageMove {
    VmaAllocation src, dst;
    int op;   // 0 copy (the image made again at dst), 1 ignore, 2 destroy (its image destroyed already)
};
bool image_pool_stats(uint64_t* block_bytes, uint64_t* alloc_bytes, uint32_t* blocks);
bool image_defrag_begin(uint64_t max_bytes, uint32_t max_moves, uint32_t flags);
bool image_defrag_pass(std::vector<ImageMove>& moves);   // false: no more moves (the defragmentation is over)
bool image_defrag_bind(VmaAllocation dst, VkImage image);
bool image_defrag_end_pass(const std::vector<ImageMove>& moves);   // true: more moves possible
void image_defrag_end(uint64_t* bytes_moved, uint64_t* bytes_freed, uint32_t* moves, uint32_t* blocks_freed);
bool create_buffer(uint64_t size, VkBufferUsageFlags usage, bool host_visible, VkBuffer& buffer,
                   VmaAllocation& allocation, void** mapped, bool dedicated = false);
void destroy_buffer(VkBuffer buffer, VmaAllocation allocation);
/// A buffer in VRAM only (within the driver's budget), or false
bool create_device_buffer(uint64_t size, VkBufferUsageFlags usage, VkBuffer& buffer, VmaAllocation& allocation, bool dedicated = false);
/// Device-local memory this process uses and what the driver allows it now (VK_EXT_memory_budget), summed over the
/// device-local heaps; false when unknown
bool vram_usage(uint64_t* used, uint64_t* budget, uint64_t* block_free = nullptr);
/// vram_usage asked of the driver now (VMA asks again for a new frame index), for the status line; false when the driver
/// gives no budget (VK_EXT_memory_budget): used is then the game's own allocations
bool vram_usage_now(uint64_t* used, uint64_t* budget);
int64_t replay_gpu_ns_total();   // (vk_replay.cpp: the recordings' GPU time so far, in ns; the detailed FPS counter)
void vma_log_heaps();
PFN_vkGetInstanceProcAddr instance_proc();   // vk_main.cpp

bool create_swapchain(uint32_t width, uint32_t height);
/// (relink) ReShade (and RenoDX, a ReShade add-on) in the process, or RX_VK_RESHADE=1: the presents on the graphics queue and the
/// swapchain's images drawable, as ReShade's effects and RenoDX's HDR pass need. RX_VK_RESHADE=0: never
bool reshade_compat();
/// (relink) The launcher's "30, smooth" frame rate (HOS_FPS_CAP=<20-59>, host/nn_vi.c): the cap, 0 when off or unlocked
int fps_low_cap();
/// (relink) The refresh rate of the display the game's window is on, in Hz (60 when it cannot be read)
int display_refresh_hz();
/// (relink) Under fps_low_cap on a vsynced (FIFO) swapchain: how many refreshes each game frame is held for (it is presented
/// that many times, vk_replay.cpp present_image); 1 otherwise
int low_cap_repeats();
/// (relink) The game frames the display has taken (host/nn_vi.c paces HOS_FPS_CAP's frames by it: option 12)
extern std::atomic<int> presents_shown;
/// (relink) Under fps_low_cap with frames held on the display: the rate it shows them at, in thousandths of a frame a second
/// (100 Hz, 3 refreshes: 33333); 0 when nothing holds them (no window, no FIFO). host/nn_vi.c paces to it (option 14)
extern std::atomic<int> low_cap_mfps;
bool replay_start();                          // vk_replay.cpp
bool precompile_wanted();                     // vk_draw.cpp
void precompile_run(void (*progress)(size_t done, size_t total));
bool prepare_run(void (*progress)(size_t done, size_t total), bool background);
bool prepare_is_update();
void prepare_background();
void state_list_run();                        // (an update: the state list's pipelines noted before precompile_run)
void predict_run(void (*progress)(size_t done, size_t total));   // (after a prepare_run that prepared: the notes' predictions)
/// (relink) The window was closed while the shaders were prepared: prepare_run and precompile_run take nothing more and return,
/// what is done kept (the program cache, the driver's) and not counted as a start that ended inside them
void prepare_stop();
bool prepare_stopped();
bool device_was_lost();   // (vk_main.cpp: device_lost_notice ran)
void fill_replay_table(MkwVkRenderer& t);     // vk_replay.cpp

} // namespace mkwvk

// ---- a scoped timer per phase of the replay (logged per frame with the frame statistics) ----
namespace mkwvk {
enum ProfPhase { PROF_SUBMIT, PROF_PRESENT, PROF_DRAW, PROF_DESC, PROF_TEXGET, PROF_UPLOAD, PROF_PIPE, PROF_PROGRAM,
                 PROF_CMDS, PROF_DISPATCH, PROF_MEMSYNC, PROF_QSUBMIT, PROF_SLOTWAIT, PROF_COUNT };
extern int64_t prof_ns[PROF_COUNT];
/// Nanoseconds from a performance-counter reading. An integer number of nanoseconds per tick is a multiply, so a
/// reading past 2^53 does not lose its low bits the way the double divide does.
inline int64_t perf_ticks_to_ns(int64_t ticks, int64_t freq) {
    if (freq > 0 && 1000000000LL % freq == 0)
        return ticks * (1000000000LL / freq);
    if (freq <= 0) return 0;
    return (int64_t)((double)ticks * 1e9 / (double)freq);
}
// A cheap nanosecond clock for the per-phase replay timers. Ten QueryPerformanceCounter reads a draw were ~4% of
// the GPU thread (gpu/render/rx_internal.h). The hot path reads the invariant TSC; the counter calibrates the scale once.
inline int64_t prof_now() {
#if defined(RELINK_RDTSC)
    struct Scale { double ns_per; bool ok; };
    static const Scale scale = [] {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        const uint64_t c0 = RELINK_RDTSC();
        QueryPerformanceCounter(&a);
        volatile int sink = 0;
        for (int i = 0; i < 400000; i++) { RELINK_PAUSE(); sink += 1; }
        const uint64_t c1 = RELINK_RDTSC();
        QueryPerformanceCounter(&b);
        const int64_t dns = perf_ticks_to_ns(b.QuadPart - a.QuadPart, f.QuadPart);
        Scale s;
        s.ok = c1 > c0 && dns > 0 && sink > 0;
        s.ns_per = s.ok ? (double)dns / (double)(c1 - c0) : 0.0;
        return s;
    }();
    if (scale.ok) return (int64_t)((double)RELINK_RDTSC() * scale.ns_per);
#endif
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    static const int64_t freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    return perf_ticks_to_ns(t.QuadPart, freq);
}
// (relink) The per-draw phases (PROF_HOT) run a few thousand times a frame, and each timer is two counter reads: ~25k
// reads a frame were ~2% of the replay thread. One draw in eight is timed, picked at random per thread, and counted eight
// times: the outermost PROF_HOT on the thread picks, and those nested in it follow, so a phase never reads more than the
// one around it. What is slow and rare inside (a program or pipeline made, a texture created or uploaded, a wait) is timed
// by PROF / PROF_EXACT and counted once as it is, sampled draw or not: the PROF_HOT scopes around it weigh only the rest.
// Every scope timed (prof_full): RX_VK_PROF_ALL=1, RX_VK_SLOW_LOG, and while RX_VK_BENCH replays its frame.
inline std::atomic<int> prof_full{getenv("RX_VK_PROF_ALL") || getenv("RX_VK_SLOW_LOG") ? 1 : 0};
struct ProfThread {
    uint32_t rng;    // (xorshift32, seeded at the thread's first pick)
    int open, k;     // (the PROF_HOT scopes open, and the outermost one's weight: 0 not timed)
    int64_t exact;   // (the nanoseconds PROF / PROF_EXACT timed on this thread so far)
};
inline thread_local ProfThread prof_t;
struct ProfScope {
    int phase;   // (-1: PROF_EXACT, no phase of its own)
    int64_t t0, x0;
    explicit ProfScope(int p) : phase(p), t0(prof_now()), x0(prof_t.exact) {}
    ~ProfScope() {
        const int64_t dt = prof_now() - t0;
        if (phase >= 0) prof_ns[phase] += dt;
        prof_t.exact = x0 + dt;   // (what was exact inside is part of dt: not counted twice)
    }
};
/// A thread's first state: splitmix64 of a counter, so the threads' sequences are unrelated; never 0, xorshift's fixed point
inline uint32_t prof_seed() {
    static std::atomic<uint64_t> threads{0};
    uint64_t z = (threads.fetch_add(1, std::memory_order_relaxed) + 1) * 0x9E3779B97F4A7C15ull;
    z = (z ^ z >> 30) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ z >> 27) * 0x94D049BB133111EBull;
    return (uint32_t)((z ^ z >> 31) >> 32) | 1u;
}
inline int prof_pick(ProfThread& t) {   // (the weight: 8 one time in eight, else 0; 1 when every scope is timed)
    if (prof_full.load(std::memory_order_relaxed)) return 1;
    if (!t.rng) t.rng = prof_seed();
    t.rng ^= t.rng << 13, t.rng ^= t.rng >> 17, t.rng ^= t.rng << 5;
    return t.rng >> 29 ? 0 : 8;   // (the top bits: xorshift's low ones are its weakest)
}
struct ProfScopeHot {
    int phase, k;
    int64_t t0, x0;
    explicit ProfScopeHot(int p) : phase(p) {
        ProfThread& t = prof_t;
        if (!t.open++) t.k = prof_pick(t);
        k = t.k, x0 = t.exact, t0 = k ? prof_now() : 0;
    }
    ~ProfScopeHot() {
        ProfThread& t = prof_t;
        const int64_t x = t.exact - x0;   // (timed exactly inside: once, as it is)
        if (k) prof_ns[phase] += (prof_now() - t0 - x) * k + x;
        else if (x) prof_ns[phase] += x;
        t.open--;
    }
};
} // namespace mkwvk
#define PROF(phase) ::mkwvk::ProfScope prof_scope_##phase(::mkwvk::phase)
#define PROF_HOT(phase) ::mkwvk::ProfScopeHot prof_scope_##phase(::mkwvk::phase)   // (the per-draw phases: sampled, above)
#define PROF_EXACT() ::mkwvk::ProfScope prof_scope_exact(-1)   // (a slow, rare path inside them: timed exactly, above)
