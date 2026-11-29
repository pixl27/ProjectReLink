// The NVN replay on Vulkan: the game's recorded command buffers (host/nvn_native.c, records in rx_nvn.h) at each
// submit, recorded into a Vulkan command buffer and submitted with the next value of a timeline semaphore (the NVN
// fences); and the window presents.
//
// Each recording has two command buffers: the replay's, and one submitted right before it that texture uploads and
// new images' layout changes go to (vk_texture.cpp), so no pass has to end for them. The stream's memory writes
// happen on the GPU timeline: guest memory is shared with the GPU, so a CPU write at replay time would reach draws
// recorded before it. Uniform updates (UPDATE_UB) are written at the end of their recording, and the draws after
// one bind a copy of the range with it in (ub_overlay), so a pass need not end for them either.
//
// Without a window (HOS_HEADLESS) presents render into an image of their own; RX_VK_SHOTS=<dir> writes every
// RX_VK_SHOT_EVERY-th one (default 300) there as a PNG.
#include <algorithm>
#include <sys/stat.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <thread>
#include <string>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "vk_dlss.h"
#include "status_line.h"
#include "vk_reflex.h"
#include "vk_draw.h"
#include "vk_dump.h"
#include "vk_gprof.h"
#include "vk_framegen.h"
#include "hdr_out.h"   // (relink: the F12 screenshot of an HDR picture)
#include "vk_menu.h"
#include "oot_cheat_items.h"   // (relink: OOT_CHEAT_ITEM_BASE, OOT_CHEAT_AGE_ID: the item wheel's counts and pages)
#include "oot_wheel_state.h"   // (relink: the Item wheel and Cycle items rows' option ids)
#include "oot_teleport_capture.h"   // (relink: HOS_OPT_TELEPORT_PICTURES)
#include "hos_volume.h"   // (relink: HOS_OPT_VOLUME)
#include "vk_jobs.h"
#include "vk_shader.h"
#include "vk_state.h"
#include "vk_texture.h"
#include "vk_xfer.h"
#include "vk_present_rect.h"

#include "vk_internal.h"
#include "vk_work.h"   // (after the others: counts the commands that do GPU work, for full_barrier)

namespace mkwvk {
void fb_counts_present(int64_t presents, uint64_t value);   // (vk_draw.cpp)
}
namespace mkwvk {
extern std::atomic<bool> movie_networks_slow;   // (vk_draw.cpp: the movie networks left out, issue 109)
int64_t presents_now;   // (the presents so far, for SlowWatch)
void hang_watch_start();   // (EvilOOT, vk_hangdump.cpp: RX_VK_HANG_DUMP)
struct CondNote { int64_t present; uint64_t addr, x, y; int mode; bool on; };   // (the last render conditions, for a dark frame)
CondNote cond_ring[1 << 15];
uint32_t cond_ring_at = 0;
namespace {

// ---- submissions: a timeline semaphore; value n = the n-th submit done ----
VkSemaphore timeline = VK_NULL_HANDLE;
// ---- (relink) recordings by number: a second timeline, signalled at the end of every recording with its number, and the
// recording each submission was finished in. The timeline above is signalled only as far as no older submission is stopped
// at a wait, and every NVN queue's submissions share its numbers: a fence taken on one queue waited for the other queues'
// stopped work too, and a wait for it forced that work past the waits it stopped at (OoT's presentation work run ahead of
// the scene work it waits for: a frame of the fog, haze and sun shafts of the frame before). NVN's fences are per queue: a
// wait for one is a wait for that queue's work, here for the recordings it was finished in. RX_VK_PER_QUEUE_FENCES=0: as
// before ----
VkSemaphore rec_timeline = VK_NULL_HANDLE;
uint64_t rec_seq = 0;                       // (the recordings submitted so far; replay_mu)
// (relink, 0.7.9.3, issue 79) the newest of them handed to the driver, for the stall watch below: set before the call, which
// a driver that hung may never return from
std::atomic<uint64_t> rec_sent_pub{0};
void stall_watch_start();
std::vector<uint64_t> rec_open_values;      // (the submissions finished in the recording being made; replay_mu)
std::mutex rec_map_mu;
std::map<uint64_t, uint64_t> value_rec;     // submission value (or a recording's own) -> the recording that finished it
std::mutex q_map_mu;                         // protects q_last + value_queue (acquired alone or inside sync_order_mu / submit_order_mu)
std::unordered_map<uint64_t, uint64_t> q_last;   // queue -> its last submission's value (q_map_mu)
std::map<uint64_t, uint64_t> value_queue;   // a submission's value -> its queue (q_map_mu)
std::atomic<uint64_t> pushed{0};
std::atomic<uint64_t> q_values{0};   // the fence values handed out (a submit or a present takes one each)
std::mutex replay_mu;   // one replay at a time (the game submits from several threads)
// (RX_VK_BATCH: see queue_flush_locked)
VkSemaphore batch_tl = VK_NULL_HANDLE;
uint64_t batch_next = 0, batch_flushed = 0;
struct { std::vector<VkCommandBufferSubmitInfo> cbs; uint64_t signal = 0; bool any_signal = false; uint64_t rec = 0; } pend;   // (rec: the recordings' timeline value the held ones reach)
int64_t st_flushes, st_batched_cbs;
enum { FR_OTHER, FR_POLL, FR_WAIT, FR_SLOT, FR_PRESENT, FR_CAP, FR_VALUE, FR_COUNT };
int64_t st_reason[FR_COUNT];
int flush_reason = FR_OTHER;
std::chrono::steady_clock::time_point pend_since;
// (relink, RX_VK_LOG_TLWAIT=1, diagnostic) The submits that signal the timeline, the last 64 in order: its value, when it
// went to the queue and from which thread. vk_timeline_wait reads it to say, for the value it waited for, whether its signal
// was in the queue already when the wait began, how long after it came, and how long the GPU then took
struct TlSignal { uint64_t value; int64_t at_us; uint32_t tid; };
TlSignal tl_ring[64];
uint64_t tl_ring_n = 0;
std::mutex tl_mu;
bool tl_log_on() {
    static const bool on = getenv("RX_VK_LOG_TLWAIT") != nullptr;
    return on;
}
int64_t tl_now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void tl_note_signal(uint64_t value) {
    std::lock_guard lk(tl_mu);
    tl_ring[tl_ring_n++ % 64] = {value, tl_now_us(), GetCurrentThreadId()};
}
} // namespace
/// (relink, diagnostics, RX_VK_LOG_TLWAIT with RX_VK_LOG_CAPWAIT) the last signals at or under a value: for each, its value and
/// how many ms ago its submit went to the queue; for take_capture's line about a wait that has just ended
int vk_tl_recent(uint64_t upto, char* out, int size) {
    int k = 0;
    out[0] = 0;
    if (!tl_log_on()) return 0;
    std::lock_guard lk(tl_mu);
    const int64_t now = tl_now_us();
    const uint64_t n = tl_ring_n < 64 ? tl_ring_n : 64;
    for (uint64_t i = n; i-- > 0 && k < size - 40;) {
        const TlSignal& s = tl_ring[(tl_ring_n - 1 - i) % 64];
        if (s.value ? s.value > upto + 7 || s.value + 9 < upto : now - s.at_us > 20000) continue;
        k += snprintf(out + k, size - k, " %llu%s:-%.1f", (unsigned long long)(s.value % 1000), s.tid ? "" : "u",
                      (now - s.at_us) / 1000.0);
    }
    return k;
}
namespace {
// (relink, 13/11, MEASURED at Zora's Fountain, Link standing, 75 %: the game's main thread waits 6.2 ms a frame there for the
// frame before's last submit (take_capture's late pages), which is in the queue 3 ms before the wait begins, 600 times of 600
// (hs1936). It is the GPU's own time: 7.9 ms of wait and 52.8 fps at the native resolution (hs1945). What changed nothing,
// 58.0-58.4 fps each: the present mode, immediate or fifo for mailbox (hs1937 / hs1938); a thread waiting for every value as
// soon as its submit was in the queue, in case the driver put queued work off (hs1939, taken out again); smaller segments and
// chunks, RX_VK_PARALLEL_BATCH=12 / 16 and RX_VK_CHUNK=60 (hs1942-1944).)

struct Recording {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPool upload_pool = VK_NULL_HANDLE;   // (its own: a parallel replay's threads record uploads into it while the
                                                  // replay thread records cmd, and a pool is one thread's at a time)
    VkCommandBuffer cmd = VK_NULL_HANDLE, upload = VK_NULL_HANDLE;
    // (a parallel replay's segment: new images' first layout changes, submitted before its uploads. Its own pool: any
    // segment's worker records into the earliest open segment's, while that segment's worker records cmd and upload)
    VkCommandPool init_pool = VK_NULL_HANDLE;
    VkCommandBuffer init = VK_NULL_HANDLE;
    uint64_t value = 0;   // the timeline value its submit signals (reusable once reached)
    int slot = 0;         // its index: the draw path keeps a descriptor pool and stream per recording
    // (its slot comes round again once its own submit is done: a fence of its own. The timeline is signalled as far
    // as no older submission is unfinished (submit_job), and a slot waiting on its value could wait on the replay)
    VkFence fence = VK_NULL_HANDLE;
    bool submitted = false;
    uint64_t batch = 0;   // (RX_VK_BATCH: the batch it went out in, waited for on batch_tl; 0: its own fence)
};
// (24: the event waits cut a frame's command buffers into pieces, each with recordings of its own, and with 16 the
// replay waited ~1.5 ms a frame for a slot the GPU still had)
constexpr int kRecordings = 48;   // (test: 24 before; with RX_VK_BATCH the ring came round to held submits once a frame)
Recording recordings[kRecordings];
int recording_index = 0;

/// (a recording slot's last submit done: before it is used again)
void recording_wait(Recording& r) {
    if (!r.submitted) return;
    if (r.batch) {
        {
            std::lock_guard lk(dev.present_mu);
            if (batch_flushed < r.batch) flush_reason = FR_SLOT, queue_flush_locked();
        }
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &batch_tl;
        wi.pValues = &r.batch;
        vkWaitSemaphores(dev.device, &wi, UINT64_MAX);
        r.batch = 0;
        r.submitted = false;
        return;
    }
    vkWaitForFences(dev.device, 1, &r.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(dev.device, 1, &r.fence);
    r.submitted = false;
}

uint64_t completed() {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(dev.device, timeline, &v);
    return v;
}
// (relink, 0.7.9.3) A recording is not handed to a device that is lost. Each one after the loss failed with -4, as the
// first had, and went on being sent: on an RX 6800 XT under 0.7.9.2 (a player's log of 19/11) the driver itself then
// crashed inside one of those submits, a few seconds after the card had stopped (amdvlk64.dll, a read at 0x38, under
// run_submit), so the game closed on a crash report over the "graphics card stopped" message. The answer the driver gave
// is given without asking it. RX_VK_TEST_LOSE_AT=<n> (a test): the device is taken for lost at the n-th recording sent
VkResult submit_recording_to_queue(const VkSubmitInfo2* si, VkFence fence) {
    static const int64_t lose_at = getenv("RX_VK_TEST_LOSE_AT") ? atoll(getenv("RX_VK_TEST_LOSE_AT")) : 0;
    static std::atomic<int64_t> sent{0}, refused{0};
    if (lose_at > 0 && ++sent == lose_at) {
        logf("vk: the device is taken for lost at recording %lld (RX_VK_TEST_LOSE_AT)", (long long)lose_at);
        checkpoints_report();
    }
    if (device_was_lost()) {
        const int64_t n = ++refused;
        if (n == 1 || !(n & (n - 1)))
            logf("vk: the device is lost: %lld recordings not sent to it since", (long long)n);
        return VK_ERROR_DEVICE_LOST;
    }
    DriverTurn turn;   // (the reaper waits for it: vk_vma.cpp reap_wait_turn)
    // (0.7.9.4, RX_VK_SUBMIT_STATS=1, diagnostic: how long the driver holds a submit, every 2000 of them)
    static const bool stats = getenv("RX_VK_SUBMIT_STATS") != nullptr;
    if (!stats) return vkQueueSubmit2(dev.queue, 1, si, fence);
    const auto t0 = std::chrono::steady_clock::now();
    const VkResult r = vkQueueSubmit2(dev.queue, 1, si, fence);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    static std::mutex mu;
    static int64_t n, over1, over4;
    static double total, worst;
    std::lock_guard lk(mu);
    n++, total += ms, worst = std::max(worst, ms), over1 += ms > 1.0, over4 += ms > 4.0;
    if (n % 2000 == 0) {
        logf("vk: submits: %lld, %.3f ms on average, %lld over 1 ms, %lld over 4 ms, longest %.2f ms (since the last line)",
             (long long)n, total / 2000, (long long)over1, (long long)over4, worst);
        total = 0, worst = 0, over1 = over4 = 0;
    }
    return r;
}

// ---- (test) RX_VK_BATCH=1: the replay's submits held and sent as one vkQueueSubmit2 ----
// On amdgpu every command submission pays for all imported host memory (userptr) again; the replay made ~6 a frame.
// Held submits go out at the next point that needs the GPU's results or the queue's order: a wait, a readback, a
// present, a sparse bind, another submit (queue_flush_locked under dev.present_mu).
// (relink) on by default with Mesa's RADV, where it was measured (issue 413: a Radeon 8060S on Bazzite, ~10 -> 30-50 fps, the
// replay's queue submit ~70 -> ~6 ms a frame); elsewhere as before. RX_VK_BATCH=0 / 1: off / on on any driver
bool batch_on() {
    static const bool on = [] {
        bool radv = false;
        VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &dp;
        if (dev.physical) vkGetPhysicalDeviceProperties2(dev.physical, &p2), radv = dp.driverID == VK_DRIVER_ID_MESA_RADV;
        const char* e = getenv("RX_VK_BATCH");
        const bool v = e ? atoi(e) != 0 : radv;
        logf("vk: batched submits %s (RX_VK_BATCH%s)", v ? "on" : "off", !e && radv ? ", on with RADV" : "");
        return v;
    }();
    return on && batch_tl != VK_NULL_HANDLE;
}
// (relink) whether a submit was ever held (batched submits, RADV): without one, pend.cbs is always empty and a flush has nothing to
// send, so it does not take dev.present_mu, which the replay's submits and the present's blit hold in turn. The game's threads come
// here at every progress poll, fence wait and timeline wait; they waited behind those for a flush that sent nothing. Set under
// dev.present_mu before the first held submit; RX_VK_FLUSH_LOCK=1: the lock taken every time, as before
std::atomic<bool> batch_seen{false};
static bool flush_nothing() {
    static const bool always = getenv("RX_VK_FLUSH_LOCK") && atoi(getenv("RX_VK_FLUSH_LOCK")) != 0;
    return !always && !batch_seen.load(std::memory_order_acquire);
}
} // namespace
void queue_flush_locked() {   // (dev.present_mu held)
    if (pend.cbs.empty()) return;
    VkSemaphoreSubmitInfo sig[3]{{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO},
                                 {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    uint32_t n = 0;
    if (pend.any_signal) {
        sig[n].semaphore = timeline, sig[n].value = pend.signal, sig[n].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        n++;
    }
    if (pend.rec) {   // (the recordings' timeline too: wait_recorded waits on it, and held submits carried no signal of it)
        sig[n].semaphore = rec_timeline, sig[n].value = pend.rec, sig[n].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        n++;
    }
    sig[n].semaphore = batch_tl, sig[n].value = batch_next, sig[n].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    n++;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = (uint32_t)pend.cbs.size();
    si.pCommandBufferInfos = pend.cbs.data();
    si.signalSemaphoreInfoCount = n;
    si.pSignalSemaphoreInfos = sig;
    PROF(PROF_QSUBMIT);
    if (pend.rec) rec_sent_pub.store(pend.rec, std::memory_order_relaxed), stall_watch_start();
    const VkResult res = submit_recording_to_queue(&si, VK_NULL_HANDLE);
    static int failures;
    if (res != VK_SUCCESS && failures++ < 8) logf("vk: batched submit %llu failed (%d)", (unsigned long long)batch_next, (int)res);
    if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();
    batch_flushed = batch_next;
    st_flushes++, st_batched_cbs += (int64_t)pend.cbs.size();
    st_reason[flush_reason]++;
    flush_reason = FR_OTHER;
    pend.cbs.clear(), pend.any_signal = false, pend.signal = 0, pend.rec = 0;
}
void queue_flush() {
    if (flush_nothing()) return;
    std::lock_guard lk(dev.present_mu);
    queue_flush_locked();
}
void device_wait_idle_locked() {   // (dev.present_mu held)
    queue_flush_locked();
    std::lock_guard pq(dev.present_queue_mu);
    vkDeviceWaitIdle(dev.device);
}
namespace {
void queue_flush_for(int why) {
    if (flush_nothing()) return;
    std::lock_guard lk(dev.present_mu);
    if (pend.cbs.empty()) return;
    flush_reason = why;
    queue_flush_locked();
}
// (RX_VK_BATCH_POLL_US=<us>: a progress poll sends held submits only once the oldest has waited that long; 0: always.
// Default 2000: the game polls many times a frame, and each poll that flushed was a whole command submission, the cost
// batching is there to avoid. RX 7800 XT, RADV, Kokiri: 525 -> 67 poll flushes per 120 presents, 38 -> 42.5 fps; issues
// 413, 528)
void queue_flush_poll() {
    static const int64_t us = getenv("RX_VK_BATCH_POLL_US") ? atoll(getenv("RX_VK_BATCH_POLL_US")) : 2000;
    if (flush_nothing()) return;
    std::lock_guard lk(dev.present_mu);
    if (pend.cbs.empty()) return;
    if (us > 0 && std::chrono::steady_clock::now() - pend_since < std::chrono::microseconds(us)) return;
    flush_reason = FR_POLL;
    queue_flush_locked();
}
} // namespace
namespace {
void wait_value(uint64_t v) {
    queue_flush_for(FR_VALUE);
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    vkWaitSemaphores(dev.device, &wi, UINT64_MAX);
}
} // namespace
uint64_t vk_timeline_completed() { return timeline ? completed() : 0; }
std::atomic<uint32_t> present_tid{0};   // (relink: the game's thread that presents, set by present())
bool vk_on_present_thread() { return present_tid.load(std::memory_order_relaxed) == GetCurrentThreadId(); }
// (relink, diagnostic: RX_VK_LOG_CAPWAIT) the thread that began the recording of a timeline value, for the last 256 values:
// 1 when it is the calling thread, 0 another, -1 not known any more
std::atomic<uint64_t> value_seen[256];
std::atomic<uint32_t> value_tid[256];
// (relink, RX_VK_CAPTURE_WAIT_WHO=3 / 4) the newest timeline value a recording was begun for, and what it was at the last
// present: a value up to that one is work of the frames presented so far
std::atomic<uint64_t> value_begun{0}, value_at_present{0};
uint64_t vk_present_value() { return value_at_present.load(std::memory_order_relaxed); }
int vk_value_is_mine(uint64_t v) {
    if (value_seen[v & 255].load(std::memory_order_relaxed) != v) return -1;
    return value_tid[v & 255].load(std::memory_order_relaxed) == GetCurrentThreadId() ? 1 : 0;
}
/// (relink) As vk_timeline_wait for a caller that holds the pool lock: nothing held back is flushed, `ms` at most; true when
/// the GPU is past v
bool vk_timeline_wait_brief(uint64_t v, uint32_t ms) {
    if (!timeline || completed() >= v) return true;
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    return vkWaitSemaphores(dev.device, &wi, (uint64_t)ms * 1000000ull) == VK_SUCCESS;
}
// (relink, issue 7) a timed-out wait for v after waited_ms: when the GPU finished nothing since the last one, for
// RX_VK_STALL_REPORT_MS (default 2000) in all, it stopped, the device not lost. The report names what it ran (buffer markers),
// once a run
void timeline_stall_note(uint64_t v, int64_t waited_ms) {
    static std::mutex stall_mu;
    static uint64_t stall_value = UINT64_MAX;
    static int64_t stall_since = 0;
    static const int64_t stall_ms = getenv("RX_VK_STALL_REPORT_MS") ? atoll(getenv("RX_VK_STALL_REPORT_MS")) : 2000;
    const uint64_t done = completed();
    const int64_t now = tl_now_us() / 1000;
    bool report = false;
    int64_t for_ms = 0;
    {
        std::lock_guard lk(stall_mu);
        if (done != stall_value) stall_value = done, stall_since = now - waited_ms;
        for_ms = now - stall_since;
        report = stall_ms > 0 && for_ms >= stall_ms;
    }
    if (report) gpu_stall_report(for_ms / 1000.0, done, v);
}
/// (relink, 15/11) vk_timeline_wait for ms at most (the queue flushed first, as there); whether v is done. A wait that gives
/// up counts toward the GPU stall report as vk_timeline_wait's do (the captures' waits use this: vk_memory.cpp take_capture)
bool vk_timeline_wait_for(uint64_t v, uint32_t ms) {
    if (!timeline || completed() >= v) return true;
    queue_flush_for(FR_VALUE);
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    if (vkWaitSemaphores(dev.device, &wi, (uint64_t)ms * 1000000ull) == VK_SUCCESS) return true;
    timeline_stall_note(v, ms);
    return false;
}
/// (at most 250 ms: a submission held back behind the caller's thread goes on without it)
/// (relink, 12/11, MEASURED: the "timed out" waits seen at loads (1 to 4 a run: "a capture's wait for write-back N timed out
/// (done N-4)", then "slow submit: 250 ms: memory sync 250") are of a value whose signal IS in the queue: the GPU is busy for
/// longer than that with the load's texture decodes (ASTC, and ASTC re-encoded as BC3: ~700 ms of GPU time in the 10 s around a
/// scene change, RX_VK_PASS_TIMING's "astc" spans, hs1651). Leaving the wait out when the signal was not queued yet never
/// applied (0 of 6, hs1640 / hs1641): taken out again)
void vk_timeline_wait(uint64_t v) {
    if (!timeline) return;
    const uint64_t done0 = completed();
    if (done0 >= v) return;
    const int64_t t0 = tl_log_on() ? tl_now_us() : 0;
    queue_flush_for(FR_VALUE);
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    if (vkWaitSemaphores(dev.device, &wi, 250000000ull) == VK_TIMEOUT) {
        static std::atomic<int> logged{0};
        if (logged++ < 8) logf("vk: a capture's wait for write-back %llu timed out (done %llu)", (unsigned long long)v, (unsigned long long)completed());
        timeline_stall_note(v, 250);
    }
    if (t0) {   // (RX_VK_LOG_TLWAIT: see tl_ring)
        const int64_t t1 = tl_now_us();
        static std::mutex smu;
        static int64_t n, queued_before, queued_during, unknown, by_presenter, values_behind;
        static double wait_ms, before_ms, during_ms, gpu_ms;
        TlSignal s{0, 0, 0};
        {
            std::lock_guard lk(tl_mu);   // (the oldest signal kept that reaches v)
            const uint64_t have = std::min<uint64_t>(tl_ring_n, 64);
            for (uint64_t k = 0; k < have; k++) {
                const TlSignal& e = tl_ring[(tl_ring_n - have + k) % 64];
                if (e.value >= v) { s = e; break; }
            }
        }
        std::lock_guard lk(smu);
        n++, wait_ms += (t1 - t0) / 1e3, values_behind += (int64_t)(v - done0);
        if (!s.value) unknown++;
        else {
            if (s.at_us <= t0) queued_before++, before_ms += (t0 - s.at_us) / 1e3;
            else queued_during++, during_ms += (s.at_us - t0) / 1e3;
            gpu_ms += (t1 - std::max(s.at_us, t0)) / 1e3;
            by_presenter += s.tid == present_tid.load(std::memory_order_relaxed);
        }
        if (n % 600 == 0) {
            logf("vk: timeline waits (600): %.2f ms each, %.1f values behind; the signal that ends one was in the queue before the "
                 "wait began %lld times (%.2f ms before, on average), came during it %lld times (%.2f ms after its start), "
                 "not known %lld; from the presenting thread %lld times; from the later of the two to the wait's end %.2f ms",
                 wait_ms / 600, values_behind / 600.0, (long long)queued_before, queued_before ? before_ms / queued_before : 0.0,
                 (long long)queued_during, queued_during ? during_ms / queued_during : 0.0, (long long)unknown, (long long)by_presenter,
                 (queued_before + queued_during) ? gpu_ms / (queued_before + queued_during) : 0.0);
            n = queued_before = queued_during = unknown = by_presenter = values_behind = 0;
            wait_ms = before_ms = during_ms = gpu_ms = 0;
        }
    }
}
namespace {

int64_t st_wait_ns;   // (time the replay waited for a recording slot: the GPU behind)

// GPU time: a timestamp at the start and the end of each recording's command buffer, read when its slot comes
// round again (the work done by then)
VkQueryPool ts_pool = VK_NULL_HANDLE;
bool ts_pending[kRecordings];
int64_t st_gpu_ns, st_gpu_max_ns;
std::atomic<int64_t> gpu_ns_total{0};   // (st_gpu_ns for another thread: the detailed FPS counter's GPU time)
void gpu_time_collect(Recording& r) {
    if (!ts_pool || !ts_pending[r.slot]) return;
    ts_pending[r.slot] = false;
    uint64_t t[2] = {0, 0};
    if (vkGetQueryPoolResults(dev.device, ts_pool, 2 * r.slot, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    if (t[1] <= t[0]) return;
    const int64_t ns = (int64_t)((t[1] - t[0]) * (double)dev.props.limits.timestampPeriod);
    st_gpu_ns += ns;
    st_gpu_max_ns = std::max(st_gpu_max_ns, ns);
    gpu_ns_total.fetch_add(ns, std::memory_order_relaxed);
}
}   // namespace (the accessor below is the FPS counter's: vk_menu.cpp)
int64_t replay_gpu_ns_total() { return gpu_ns_total.load(std::memory_order_relaxed); }
namespace {

void gpu_time_begin(Recording& r) {
    if (!ts_pool) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 2 * kRecordings;
        if (vkCreateQueryPool(dev.device, &qi, nullptr, &ts_pool) != VK_SUCCESS) ts_pool = VK_NULL_HANDLE;
        if (!ts_pool) return;
    }
    vkCmdResetQueryPool(r.cmd, ts_pool, 2 * r.slot, 2);
    vkCmdWriteTimestamp2(r.cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, ts_pool, 2 * r.slot);
}
void gpu_time_end(Recording& r) {
    if (!ts_pool) return;
    vkCmdWriteTimestamp2(r.cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, ts_pool, 2 * r.slot + 1);
    ts_pending[r.slot] = true;
}

// Real occlusion counts (on unless RX_VK_OCC_QUERIES=0; from jordanella's draft). Ocarina of Time
// reads its z-prepass samples-passed reports back on the CPU a frame or two later and leaves out of its draw lists the
// objects whose count was 0; with every report reading 4096 nothing was ever left out. Each draw from
// a samples-passed reset to its report gets an occlusion query, numbered in the replay state (NvnState::occ_next), so a
// parallel replay's dry pass and its workers agree on them. The report is still written at replay as before ("visible");
// once its queries have all ended on the GPU, the replay thread writes their sum over it, unless the game has reported into
// that slot again since (its timestamp word moved on). A report whose draws did not all run, or that took more than
// kOccRun, stays "visible": a late or unknown count costs culling, never a missing object.
// (relink) three things the code below asks of its own base, as this one has them: the count of recordings begun so
// far (the reports' lag, for the log), a switch that is set and not "0", and the replay's own write of guest memory by GPU
// address (here the host's write: the report's words are already kept out of the mirrors' write-backs, memory_cpu_owned)
uint64_t rec_part_next = 0;
bool env_on(const char* name) {
    const char* e = getenv(name);
    return e && *e && strcmp(e, "0") != 0;
}
int guest_cpu_write(uint64_t gpu, const void* src, uint64_t n) { return host->gpu_write(gpu, src, n) ? 1 : 0; }
constexpr uint64_t kOccPool = 1 << 16;   // (the queries' ring)
constexpr uint64_t kOccRun = 256;        // (the most draws one report counts)
constexpr uint64_t kOccBuffer = 8192;    // (the most queries one command buffer takes)
VkQueryPool occ_pool = VK_NULL_HANDLE;
struct OccReport {
    uint64_t addr, ts;       // (the report's slot and the timestamp written with it; addr 0: a run with no report, freed)
    uint64_t first, n;       // (its queries)
    uint64_t value, part;    // (the submission they go out in, and the recording count then: the lag, for the log)
    bool color = false;      // (a draw of the run writes colour)
};
std::deque<OccReport> occ_pending;   // (in order: the front's first query is the ring's tail; the replay thread's)
uint64_t occ_value = 0;              // (the submission being recorded: begin_recording)
struct {
    uint64_t real, zero, unknown, stale, lag, calls, polls, ns, sum, small, creal, czero;
} occ_st;

bool occ_queries_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_OCC_QUERIES");
        if (e && atoi(e) == 0) return false;
        if (!e && getenv("RX_VK_OCC_FIXED")) return false;   // (a fixed value asked for: that value, as before)
        if (!dev.host_query_reset) {
            logf("vk: RX_VK_OCC_QUERIES: this device cannot reset queries from the CPU (hostQueryReset): off");
            return false;
        }
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_OCCLUSION;
        qi.queryCount = (uint32_t)kOccPool;
        if (vkCreateQueryPool(dev.device, &qi, nullptr, &occ_pool) != VK_SUCCESS) {
            logf("vk: RX_VK_OCC_QUERIES: the query pool could not be made: off");
            occ_pool = VK_NULL_HANDLE;
            return false;
        }
        vkResetQueryPool(dev.device, occ_pool, 0, (uint32_t)kOccPool);
        logf("vk: occlusion queries on (RX_VK_OCC_QUERIES): the game's samples-passed reports get the GPU's counts%s",
             dev.occlusion_precise ? "" : " (not precise: a count says only none or some)");
        return true;
    }();
    return on;
}
/// The ring's queries [first, first + n) back to unused (each one done on the GPU, or never begun)
void occ_reset(uint64_t first, uint64_t n) {
    while (n) {
        const uint64_t at = first % kOccPool, k = std::min(n, kOccPool - at);
        vkResetQueryPool(dev.device, occ_pool, (uint32_t)at, (uint32_t)k);
        first += k, n -= k;
    }
}
/// Room in the ring for another command buffer's queries
bool occ_room(const NvnState& s) {
    const uint64_t tail = !occ_pending.empty() ? occ_pending.front().first : s.occ_on ? s.occ_first : s.occ_next;
    return occ_queries_on() && s.occ_next - tail + kOccBuffer <= kOccPool;
}
/// The reports whose queries are done, written into the game's slots (the replay thread, as a recording begins). The
/// queries of every waiting report are asked for at once, as one run of the ring (two calls where it wraps), without a wait;
/// the reports from the oldest on whose queries have all ended (or whose submission the GPU has finished: a query never begun
/// is unknown then) are written, and their queries reset with one call. (the first draft asked and reset each report's
/// queries on their own, ~1,500 of each a frame in the Market; waiting for a whole submission instead wrote the counts 3-13
/// recordings late, about two frames, often after the game had read the slot.)
void occ_collect() {
    if (!occ_pool || occ_pending.empty()) return;
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t done = completed();
    // (the waiting reports' queries follow on from each other: each run starts where the last one ended; a gap would end
    // the batch there and the rest wait for the next call)
    const uint64_t first = occ_pending.front().first;
    uint64_t end = first;
    size_t span = 0;
    for (const OccReport& o : occ_pending) {
        if (o.first != end) break;
        end += o.n, span++;
    }
    static std::vector<uint64_t> got;   // (count, availability) for each query of [first, end)
    got.assign(2 * (end - first), 0);
    for (uint64_t i = 0; i < end - first;) {
        const uint64_t at = (first + i) % kOccPool, k = std::min(end - first - i, kOccPool - at);
        vkGetQueryPoolResults(dev.device, occ_pool, (uint32_t)at, (uint32_t)k, k * 16, got.data() + 2 * i, 16,
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);   // (VK_NOT_READY: some not done)
        i += k;
    }
    size_t ready = 0;
    for (size_t r = 0; r < span; r++) {
        const OccReport& o = occ_pending[r];
        bool all = true;
        for (uint64_t i = o.first - first; i < o.first - first + o.n && all; i++) all = got[2 * i + 1] != 0;
        if (!all && !(o.value && done >= o.value)) break;   // (still on the GPU: it and those after it wait)
        ready++;
    }
    occ_st.polls++;
    if (!ready) {
        const OccReport& o = occ_pending.front();
        static int logged;
        if (rec_part_next - o.part > 200 && logged++ < 4)
            logf("vk: occlusion queries: a report has waited %llu recordings (value %llu, done %llu, %zu waiting)",
                 (unsigned long long)(rec_part_next - o.part), (unsigned long long)o.value, (unsigned long long)done,
                 occ_pending.size());
        occ_st.ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        return;
    }
    end = occ_pending[ready - 1].first + occ_pending[ready - 1].n;
    for (size_t r = 0; r < ready; r++) {
        const OccReport& o = occ_pending.front();
        bool all = true;
        uint64_t sum = 0;
        for (uint64_t i = o.first - first; i < o.first - first + o.n; i++) {
            if (!got[2 * i + 1]) all = false;   // (its draw left out before the query began: unknown)
            else sum += got[2 * i];
        }
        if (o.addr && all) {
            uint64_t ts = 0;
            host->gpu_read(o.addr + 8, &ts, 8);
            static const bool dry = env_on("RX_VK_OCC_DRY");   // (a test: the queries made and read, the reports left at 4096)
            if (ts == o.ts) {
                if (!dry) guest_cpu_write(o.addr, &sum, 8);
                (sum ? occ_st.real : occ_st.zero)++;
                occ_st.sum += sum, occ_st.small += sum && sum < 64;
                if (o.color) (sum ? occ_st.creal : occ_st.czero)++;
                occ_st.lag += rec_part_next - o.part;
            } else {
                occ_st.stale++;   // (reported again before this one was done: the newer one stands)
            }
        } else if (o.addr) {
            occ_st.unknown++;
        }
        occ_pending.pop_front();
    }
    occ_reset(first, end - first);
    occ_st.calls++;
    occ_st.ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    static const bool log_on = env_on("RX_VK_OCC_LOG");
    const uint64_t n = occ_st.real + occ_st.zero + occ_st.unknown + occ_st.stale;
    if (log_on && n >= 5000) {
        const uint64_t w = occ_st.real + occ_st.zero;
        logf("vk: occlusion queries: %llu reports written (%llu of them 0, %.1f%%), %llu left visible (a draw did not run), "
             "%llu reported again first; written %.1f recordings after the report; %zu waiting; %llu reads (%llu wrote), %.1f us each; "
             "the others: %.0f samples on average, %llu under 64; runs with colour draws %llu (%llu of them 0)",
             (unsigned long long)w, (unsigned long long)occ_st.zero, w ? 100.0 * occ_st.zero / w : 0.0,
             (unsigned long long)occ_st.unknown, (unsigned long long)occ_st.stale, w ? (double)occ_st.lag / w : 0.0,
             occ_pending.size(), (unsigned long long)occ_st.polls, (unsigned long long)occ_st.calls,
             occ_st.polls ? occ_st.ns / 1e3 / occ_st.polls : 0.0, occ_st.real ? (double)occ_st.sum / occ_st.real : 0.0,
             (unsigned long long)occ_st.small, (unsigned long long)(occ_st.creal + occ_st.czero), (unsigned long long)occ_st.czero);
        occ_st = {};
    }
}

/// RX_VK_OCC_QUERIES=2: the runs with colour draws counted too (occ_take)
bool occ_all() {
    static const bool on = getenv("RX_VK_OCC_QUERIES") && atoi(getenv("RX_VK_OCC_QUERIES")) == 2;
    return on;
}
/// A draw's query while a run counts: numbered in every mode (the stream's numbering), attached only where it is recorded
void occ_take(NvnState& s, DrawArgs& da, bool dry) {
    if (!s.occ_on || !s.render_enabled || s.raster_discard) return;
    // (only runs of depth-only draws are counted: the game's bounding boxes. A run with a draw that writes colour stays
    // "visible": a query's end waits for its draw to finish, and around the scene's real draws that took ~0.9 ms of GPU time a
    // frame in the Market (RTX 3090) for a few more objects left out. RX_VK_OCC_QUERIES=2: every run counted)
    const bool color = s.chmask.mask != 0;
    s.occ_color |= color;
    if (s.occ_next - s.occ_first >= kOccRun || s.occ_next >= s.occ_limit || (color && !occ_all())) {
        s.occ_overflow = true;
        return;
    }
    const uint64_t q = s.occ_next++;
    if (!dry) da.occ_pool = occ_pool, da.occ_query = (uint32_t)(q % kOccPool);
}

/// The next recording slot, begun, for the submission that will signal value
Recording& begin_recording(uint64_t value) {
    occ_collect();
    occ_value = value;
    rec_part_next++;
    Recording& r = recordings[recording_index];
    recording_index = (recording_index + 1) % kRecordings;
    if (r.value) {
        PROF(PROF_SLOTWAIT);
        const auto t0 = std::chrono::steady_clock::now();
        recording_wait(r);
        st_wait_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        gpu_time_collect(r);
        gprof_collect(r.slot);
    }
    vkResetCommandPool(dev.device, r.pool, 0);
    vkResetCommandPool(dev.device, r.upload_pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(r.cmd, &bi);
    vkBeginCommandBuffer(r.upload, &bi);
    checkpoint_note(r.upload, value, 'S', "its uploads, VERY FIRST command (before anything else in it)");
    checkpoint_note(r.cmd, value, 'S', "its draws, VERY FIRST command (before its timestamp reset)");
    gpu_time_begin(r);
    gprof_begin_recording(r.slot, r.cmd, r.upload);
    r.value = value;
    value_seen[value & 255].store(value, std::memory_order_relaxed);   // (vk_value_is_mine)
    value_tid[value & 255].store(GetCurrentThreadId(), std::memory_order_relaxed);
    if (value > value_begun.load(std::memory_order_relaxed)) value_begun.store(value, std::memory_order_relaxed);
    memory_recording_value(value, completed());
    texture_begin_recording(r.upload, value);
    texture_prefetch_some();   // (relink: a few textures made ahead of their first draw, into this recording's uploads)
    checkpoint_note(r.cmd, value, 'S', "its draws and dispatches");
    draw_begin_recording(r.slot, r.cmd, value);
    return r;
}
void host_read_barrier(VkCommandBuffer cmd);   // (below: the recording's writes made visible to the game's reads)
void submit_recording(Recording& r, bool signal_value = true, uint64_t signal_at = 0) {
    const bool uploads = texture_uploads_recorded();
    gprof_submitted(r.slot, uploads);
    gpu_time_end(r);
    if (uploads) checkpoint_note(r.upload, r.value, 'F', "its uploads");
    checkpoint_note(r.cmd, r.value, 'F', "its draws and dispatches");
    vkEndCommandBuffer(r.upload);
    host_read_barrier(r.cmd);
    vkEndCommandBuffer(r.cmd);
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = timeline;
    signal.value = signal_at ? signal_at : r.value;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cb[2]{{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
    uint32_t n = 0;
    if (uploads) cb[n++].commandBuffer = r.upload;
    cb[n++].commandBuffer = r.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = n;
    si.pCommandBufferInfos = cb;
    VkSemaphoreSubmitInfo signals[2] = {signal, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    uint32_t nsig = signal_value ? 1 : 0;
    uint64_t seq = 0;
    if (rec_timeline) {   // (and its number on the recordings' timeline; every caller holds replay_mu: in order)
        seq = ++rec_seq;
        memory_wb_seq_assign(seq);   // (relink, RX_VK_LATE_SEQ: the write-backs this recording holds)
        signals[nsig].semaphore = rec_timeline;
        signals[nsig].value = seq;
        signals[nsig].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        nsig++;
        std::lock_guard mk(rec_map_mu);
        // (relink) A submission recorded in parts (maybe_split, a parallel replay's segments) puts its value on each part, and
        // emplace kept the FIRST part's recording: the game's wait on the fence came back after the first ~120 draws, and it
        // wrote the next frame's uniforms and vertices over memory the later parts still read (with no VRAM mirror, an
        // integrated GPU reading guest memory in place: whole-screen flashes, issue 64). With this on, a value maps to its latest
        // part. It costs some fps (the wait is longer), so by default it is on for integrated GPUs only;
        // RX_VK_FENCE_LAST_PART=1 forces it on, 0 off
        static const bool last_part = [] {
            const char* e = getenv("RX_VK_FENCE_LAST_PART");
            if (e && *e) return atoi(e) != 0;
            return dev.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        }();
        const auto finished_in = [&](uint64_t v) {
            const auto it = value_rec.find(v);
            if (it == value_rec.end()) value_rec.emplace(v, seq);
            else if (last_part && it->second < seq) it->second = seq;
        };
        for (uint64_t v : rec_open_values) finished_in(v);
        if (r.value) finished_in(r.value);
        rec_open_values.clear();
        while (value_rec.size() > 8192) value_rec.erase(value_rec.begin());
    }
    si.signalSemaphoreInfoCount = nsig;
    si.pSignalSemaphoreInfos = nsig ? signals : nullptr;
    std::lock_guard lk(dev.present_mu);   // (one queue: submits and presents take turns)
    if (batch_on()) {
        batch_seen.store(true, std::memory_order_release);
        if (pend.cbs.empty()) batch_next++, pend_since = std::chrono::steady_clock::now();
        for (uint32_t i = 0; i < n; i++) pend.cbs.push_back(cb[i]);
        if (signal_value) pend.signal = std::max(pend.signal, signal.value), pend.any_signal = true;
        if (seq) pend.rec = std::max(pend.rec, seq);
        r.batch = batch_next;
        r.submitted = true;
        // (RX_VK_BATCH_MAX=<command buffers>: held at most this many, default 32)
        static const size_t cap = getenv("RX_VK_BATCH_MAX") ? (size_t)std::max(1, atoi(getenv("RX_VK_BATCH_MAX"))) : 32;
        if (pend.cbs.size() >= cap) flush_reason = FR_CAP, queue_flush_locked();
        return;
    }
    PROF(PROF_QSUBMIT);
    if (seq) rec_sent_pub.store(seq, std::memory_order_relaxed), stall_watch_start();
    const VkResult res = submit_recording_to_queue(&si, r.fence);
    if (tl_log_on()) {   // (every submit, for vk_tl_recent: one that signals nothing has tid 0, shown with a 'u')
        if (signal_value) {
            tl_note_signal(signal.value);
        } else {
            std::lock_guard tk(tl_mu);
            tl_ring[tl_ring_n++ % 64] = {r.value, tl_now_us(), 0};
        }
    }
    r.submitted = res == VK_SUCCESS;
    static int failures;
    if (res != VK_SUCCESS && failures++ < 8) logf("vk: submit %llu failed (%d)", (unsigned long long)r.value, (int)res);
    if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();
}

// ---- NVN state (the draw path's, vk_state.h) ----
NvnState state;
// (each of the game's queues has one of its own, as the console's channels do: their command buffers are replayed in
// turns at their event waits (submit_job), and one's draws went on with what another's had set. A queue seen first
// starts from the state the replay was at, as all of them did before. The queue-less replays (RX_VK_ASYNC=0, the
// bench) keep the one above. RX_VK_QUEUE_STATE=0: one for all of them, as before.)
std::unordered_map<uint64_t, NvnState> qstates;
NvnState* cur_state = &state;
bool queue_state_on() {
    static const bool v = !getenv("RX_VK_QUEUE_STATE") || atoi(getenv("RX_VK_QUEUE_STATE")) != 0;
    return v;
}
/// The state the replay goes on with: its queue's. (The draw path's caches made afresh: they are keyed on the state's
/// counters, which the queues' states share no order of.)
void use_queue_state(uint64_t queue) {
    NvnState* s = &state;
    if (queue && queue_state_on()) {
        auto it = qstates.find(queue);
        if (it == qstates.end()) it = qstates.emplace(queue, *cur_state).first;
        s = &it->second;
    }
    if (s == cur_state) return;
    cur_state = s;
    static uint64_t gen_base = 0;
    gen_base += 1ull << 32;
    s->bind_gen = gen_base, s->rt_serial = gen_base;
    for (int k = 0; k < kNvnStages; k++) s->tex_gen[k] = gen_base, s->ssbo_gen[k] = gen_base;
}

template <class T>
T payload(const uint8_t* a, uint32_t bytes) {
    T v{};
    std::memcpy(&v, a, std::min<size_t>(sizeof v, bytes));
    return v;
}

int64_t st_barriers, st_ub_updates, st_ub_overlays, st_submits;
std::map<int32_t, int64_t> st_barrier_flags;   // (the game's nvnCommandBufferBarrier bits: how many of each combination, the frame log)
std::mutex st_barrier_flags_mu;   // (a parallel replay's threads count their barriers too)
// ---- events in replay order: the values the stream's signals and the CPU's set, for the GPU's waits on them. The
// game's three queues order their work with events (a command buffer waits for another queue's to reach a stage);
// replayed on one queue in the order they were submitted, a waiter submitted before its signaller ran first ----
std::unordered_map<uint64_t, uint32_t> ev_values;
// (relink) The CPU's signals, while a replay holds replay_mu: the main thread stopped for it in nvnEventSignal, ~1.7 ms
// a frame of the critical path. They wait here for the replay's next look at the events (ev_cpu_apply).
std::mutex ev_cpu_mu;
std::vector<std::pair<uint64_t, uint32_t>> ev_cpu_pending;
std::atomic<bool> ev_cpu_any{false};
std::unordered_set<uint64_t> cpu_events;   // (events the CPU has signalled, nvnEventSignal; ev_cpu_mu)
void ev_cpu_apply() {
    if (!ev_cpu_any.load(std::memory_order_acquire)) return;
    std::lock_guard lk(ev_cpu_mu);
    for (const auto& e : ev_cpu_pending) ev_values[e.first] = e.second, cpu_events.insert(e.first);
    ev_cpu_pending.clear();
    ev_cpu_any.store(false, std::memory_order_release);
}
int64_t st_waits_met, st_waits_unmet;
bool event_wait_met(uint32_t have, uint32_t mode, uint32_t want) {
    return mode == 0 ? have == want : (int32_t)(have - want) >= 0;   // (NVN: EQUAL, GEQUAL_WRAP)
}
using EvMap = std::unordered_map<uint64_t, uint32_t>;
uint32_t event_value_in(const EvMap& ev, uint64_t gpu) {   // (one the stream never set: as the CPU has it)
    auto it = ev.find(gpu);
    if (it != ev.end()) return it->second;
    uint32_t v = 0;
    host->gpu_read(gpu, &v, 4);
    return v;
}
thread_local bool suspend_ok = false;               // (a serial replay that stops at a wait not met: submit_job)
thread_local const uint8_t* suspend_at = nullptr;   // (the wait it stopped at)
uint64_t ts_anchor_ns = 0;   // (the last present's time: counter timestamps are scaled from it)

/// A GPU-timeline write of guest memory (the stream's own writes: they reach memory in command order)
void gpu_write(VkCommandBuffer cmd, uint64_t gpu, const void* data, uint64_t n) {
    const uint8_t* d = (const uint8_t*)data;
    {   // (relink) two inline updates of the same bytes with nothing between them may land in either order. One that overlaps
        // the thread's last write on this command buffer gets a barrier first (full_barrier leaves it out when one already
        // stands after that write). RX_VK_UB_ORDER_OFF=1: none, as before
        static const bool off = getenv("RX_VK_UB_ORDER_OFF") != nullptr;
        static thread_local VkCommandBuffer last_cmd = VK_NULL_HANDLE;
        static thread_local uint64_t last_lo = 0, last_hi = 0;
        if (!off && n) {
            if (cmd == last_cmd && gpu < last_hi && gpu + n > last_lo) full_barrier(cmd, "barrier (overlapping inline writes)");
            last_cmd = cmd, last_lo = gpu, last_hi = gpu + n;
        }
    }
    while (n) {   // (vkCmdUpdateBuffer: up to 64 KB, 4-byte aligned)
        const uint64_t k = std::min<uint64_t>(n, 65536);
        BufferRef b = gpu_buffer_bind(gpu, k, true);
        if (!b || (b.offset & 3) || (k & 3)) {   // (unaligned or outside the pools: on the CPU, as before)
            host->gpu_write(gpu, d, k);
        } else {
            vkCmdUpdateBuffer(cmd, b.buffer, b.offset, k, d);
        }
        gpu += k, d += k, n -= k;
    }
}

/// (relink) The game reads what the GPU wrote into its memory (copies to buffers, queries, write-backs) once the timeline reaches a
/// submission. A host wait only makes device writes visible to the device, so each recording ends with a memory dependency into
/// the host's reads, or a GPU whose caches are not flushed by chance could hand the game stale bytes.
/// RX_VK_NO_HOST_READ_BARRIER=1: none, as before
void host_read_barrier(VkCommandBuffer cmd) {
    static const bool off = getenv("RX_VK_NO_HOST_READ_BARRIER") != nullptr;
    if (off) return;
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, b.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.memoryBarrierCount = 1, d.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}

// ---- uniform updates (UPDATE_UB): written at the end of their recording; ub_overlay applies them to copies ----
struct UbUpdate {
    uint64_t value;   // the submission that writes it
    uint64_t dst;
    std::vector<uint8_t> bytes;
};
std::deque<UbUpdate> ub_updates;   // in stream order, oldest first
std::atomic<uint64_t> ub_list_epoch{1};   // (bumped when that deque gains or loses an update)
// (relink) the pages the pending updates touch, counted in 4096 buckets: a read or an overlay of a range no update touches skips
// the scan of the whole list (a few hundred entries, at every handle word and uniform buffer of every draw: ~8% of the draw path)
uint32_t ub_page_n[4096];
void ub_pages(const UbUpdate& u, int d) {
    if (u.bytes.empty()) return;
    for (uint64_t p = u.dst >> 12, e = (u.dst + u.bytes.size() - 1) >> 12; p <= e; p++) ub_page_n[p & 4095] += (uint32_t)d;
}
bool ub_maybe(uint64_t addr, uint64_t n) {
    if (!n) return false;
    const uint64_t e = (addr + n - 1) >> 12;
    if (e - (addr >> 12) >= 4096) return true;
    for (uint64_t p = addr >> 12; p <= e; p++)
        if (ub_page_n[p & 4095]) return true;
    return false;
}
thread_local uint64_t ub_gen = 0;   // (each recording thread's: its draws' overlays change with what it passed)

// ---- parallel replay (RX_VK_PARALLEL=<threads>): MKW hands over nearly a frame's draws in one command buffer with
// its present, and waits for the last frame's GPU work before it submits the next: the replay of that command buffer
// (6-10 ms) was on the frame's critical path. A pass over its ops on the replay thread keeps only the state, and
// what has to happen in stream order (counter reports and the render conditions that read them, uniform updates);
// segments of it are then recorded on several threads from the state there, each into a command buffer of its own,
// submitted in order. ----
enum class Mode { Serial, Dry, Worker };
thread_local Mode rmode = Mode::Serial;
thread_local size_t ub_limit = SIZE_MAX;   // (a worker: the uniform updates before its place in the stream)
thread_local size_t cond_at = 0;           // (a worker: the next render condition's result)
std::vector<uint8_t> par_conds;            // (the render conditions' results, in stream order: the dry pass's)
struct ParPoint {
    const uint8_t* p;
    NvnState s;
    size_t ub, cond;
    int64_t work;
};
std::vector<ParPoint> par_points;   // (every 64 draws and dispatches of the dry pass)
int64_t dry_work = 0;
int64_t serial_work = 0;           // (draws and dispatches replayed on the replay thread alone, ever: replay_handle's measure)
size_t ub_first_of_recording = 0;  // (the current recording's first entry)
uint64_t rec_value_now = 0;

bool deferred_late() {   // (RX_VK_DEFERRED_LATE=1: deferred binds read from the game's arrays at the replay)
    static const bool v = getenv("RX_VK_DEFERRED_LATE") != nullptr;
    return v;
}

void ub_prune(uint64_t done) {
    if (ub_updates.empty() || ub_updates.front().value > done) return;
    while (!ub_updates.empty() && ub_updates.front().value <= done) {
        ub_pages(ub_updates.front(), -1);
        ub_updates.pop_front();
        if (ub_first_of_recording) ub_first_of_recording--;
    }
    ub_list_epoch.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

uint64_t ub_generation() {
    return ub_gen;
}
void ub_thread_off() {
    ub_limit = 0;
}
/// The open gap around [addr, addr+bytes) that no update covers. False when one does. [lo, hi) is that gap.
bool ub_gap(const uint64_t* dst, const uint64_t* end, int n, uint64_t addr, uint64_t bytes, uint64_t* lo, uint64_t* hi) {
    if (!bytes || addr + bytes < addr) return false;
    uint64_t left = 0, right = ~uint64_t{0};
    const uint64_t stop = addr + bytes;
    for (int i = 0; i < n; i++) {
        if (dst[i] < stop && addr < end[i]) return false;
        if (end[i] <= addr && end[i] > left) left = end[i];
        if (dst[i] >= stop && dst[i] < right) right = dst[i];
    }
    *lo = left;
    *hi = right;
    return true;
}
struct UbGapCache {
    uint64_t epoch = 0, lo = 0, hi = 0;
    size_t first = 0, lim = 0;
    bool on = false;
};
thread_local UbGapCache ub_gap_cache;
bool ub_gap_holds(uint64_t addr, uint64_t n, size_t first, size_t lim) {
    return n && ub_gap_cache.on && ub_gap_cache.epoch == ub_list_epoch.load(std::memory_order_relaxed) &&
           ub_gap_cache.first == first && ub_gap_cache.lim == lim && addr >= ub_gap_cache.lo &&
           addr + n >= addr && addr + n <= ub_gap_cache.hi;
}
bool ub_try_gap(size_t first, size_t lim, uint64_t addr, uint64_t n) {
    if (first > lim) return false;
    const uint64_t epoch = ub_list_epoch.load(std::memory_order_relaxed);
    static thread_local std::vector<uint64_t> dst, end;
    dst.clear();
    end.clear();
    dst.reserve(lim - first);
    end.reserve(lim - first);
    for (size_t i = first; i < lim; i++) {
        dst.push_back(ub_updates[i].dst);
        end.push_back(ub_updates[i].dst + ub_updates[i].bytes.size());
    }
    uint64_t lo = 0, hi = 0;
    if (!ub_gap(dst.data(), end.data(), (int)dst.size(), addr, n, &lo, &hi)) return false;
    if (ub_list_epoch.load(std::memory_order_relaxed) != epoch) return false;   // (the list changed: do not keep the gap)
    ub_gap_cache = {epoch, lo, hi, first, lim, true};
    return true;
}
// (a draw reads the same uniform words as the draw before it. The gap is what says later updates missed the word:
// it is kept while that gap covers it and its page is unstamped)
struct UbWord {
    uint64_t addr = 0, rec = 0;
    uint32_t page = 0, v = 0;
    bool on = false;
};
thread_local UbWord ub_words[128];
// (relink) The slot of a cached word: uniform buffers often hold the same handle 512 bytes or a page apart, and the low seven
// word bits alone sent those reads to one slot where they evicted each other; the upper bits are mixed in. The hit test still
// compares the whole address. RX_VK_UB_WORD_HASH=0: the low bits alone, as before
uint32_t ub_word_slot(uint64_t addr) {
    static const bool linear = getenv("RX_VK_UB_WORD_HASH") && atoi(getenv("RX_VK_UB_WORD_HASH")) == 0;
    const uint64_t word = addr >> 2;
    return (uint32_t)((linear ? word : word + (word >> 7) + (word >> 14)) & 127);
}
bool ub_word_hit(uint64_t addr, size_t lim, uint32_t* out) {
    UbWord& w = ub_words[ub_word_slot(addr)];
    if (!w.on || w.addr != addr || w.rec != rec_value_now || w.page != memory_page_stamp(addr)) return false;
    if (!ub_gap_holds(addr, 4, 0, lim)) return false;
    *out = w.v;
    return true;
}
// (a range an update does overlap: the stream copy stays while the gap's update list is unchanged and the copy is
// still in the recording's stream. A range in the gap has no copy)
struct UbCopy {
    const uint8_t* base = nullptr;
    uint64_t addr = 0, n = 0, at = 0, rec = 0, view = 0, epoch = 0;
    size_t lim = 0, first = 0;
    bool on = false;
};
thread_local UbCopy ub_copies[8];
bool ub_copy_hit(uint64_t addr, uint64_t n, const uint8_t* base, size_t first, size_t lim, uint64_t* at) {
    UbCopy& c = ub_copies[((addr >> 4) ^ n) & 7];
    if (!c.on || c.base != base || c.addr != addr || c.n != n || c.first != first || c.lim != lim ||
        c.rec != rec_value_now || c.epoch != ub_list_epoch.load(std::memory_order_relaxed) ||
        c.view != memory_capture_view())
        return false;
    if (!stream_holds(base, c.at, n)) return false;
    *at = c.at;
    return true;
}
void ub_copy_keep(uint64_t addr, uint64_t n, const uint8_t* base, size_t first, size_t lim, uint64_t at,
                  uint64_t view, uint64_t epoch) {
    if (view != memory_capture_view()) return;
    if (epoch != ub_list_epoch.load(std::memory_order_relaxed)) return;
    UbCopy& c = ub_copies[((addr >> 4) ^ n) & 7];
    c = {};
    c.on = true, c.base = base, c.addr = addr, c.n = n, c.at = at, c.first = first, c.lim = lim;
    c.rec = rec_value_now, c.view = view, c.epoch = epoch;
}
uint64_t ub_overlay(uint64_t addr, uint64_t n, uint8_t* base, const std::function<uint64_t(uint64_t)>& alloc) {
    // (a worker: those before its place in the stream; a background thread: none, not even the list's size)
    const size_t lim = ub_limit ? std::min(ub_limit, ub_updates.size()) : 0;
    static const bool cur_only = getenv("RX_VK_UB_CUR_ONLY") != nullptr;   // (A/B: this submission's updates only)
    const size_t first = cur_only ? std::min(ub_first_of_recording, lim) : 0;
    if (ub_gap_holds(addr, n, first, lim)) return UINT64_MAX;
    const uint64_t view = memory_capture_view();
    uint64_t kept = 0;
    if (ub_copy_hit(addr, n, base, first, lim, &kept)) return kept;
    if (ub_try_gap(first, lim, addr, n)) return UINT64_MAX;
    const uint64_t epoch = ub_list_epoch.load(std::memory_order_relaxed);
    bool any = false;
    for (size_t i = first; i < lim; i++) {
        const UbUpdate& u = ub_updates[i];
        if (u.dst < addr + n && addr < u.dst + u.bytes.size()) {
            any = true;
            break;
        }
    }
    if (!any) return UINT64_MAX;
    const uint64_t at = alloc(n);
    if (at == UINT64_MAX) return UINT64_MAX;
    uint8_t* p = base + at;
    if (!memory_read_as_submitted(addr, p, n)) std::memset(p, 0, n);
    for (size_t i = first; i < lim; i++) {
        const UbUpdate& u = ub_updates[i];
        const uint64_t lo = std::max(addr, u.dst), hi = std::min(addr + n, u.dst + u.bytes.size());
        if (lo < hi) std::memcpy(p + (lo - addr), u.bytes.data() + (lo - u.dst), hi - lo);
    }
    st_ub_overlays++;
    ub_copy_keep(addr, n, base, first, lim, at, view, epoch);
    return at;
}

/// Guest memory as the stream's place sees it: as it was at the submission (the capture), with the uniform updates
/// the stream made before this place (a worker: before its segment) over it. For what the replay reads on the CPU for
/// the GPU's sake (handles in uniform and storage buffers): the game's memory now may be its next frames'.
bool ub_read(uint64_t addr, void* dst, uint64_t n) {
    const size_t lim = ub_limit ? std::min(ub_limit, ub_updates.size()) : 0;
    if (n == 4) {
        uint32_t v = 0;
        if (ub_word_hit(addr, lim, &v)) {
            std::memcpy(dst, &v, 4);
            return true;
        }
    }
    const uint32_t page = n == 4 ? memory_page_stamp(addr) : 0;
    if (!memory_read_as_submitted(addr, dst, n)) return false;
    // (most words are not inside an inline update: the scan that finds that is kept for the gap, and the next words
    // in the gap do not walk the list. A word kept from that gap is the capture's own bytes)
    if (ub_gap_holds(addr, n, 0, lim) || ub_try_gap(0, lim, addr, n)) {
        if (n == 4 && page == memory_page_stamp(addr)) {
            UbWord& w = ub_words[ub_word_slot(addr)];
            uint32_t v = 0;
            std::memcpy(&v, dst, 4);
            w = {};
            w.on = true, w.addr = addr, w.v = v, w.rec = rec_value_now, w.page = page;
        }
        return true;
    }
    for (size_t i = 0; i < lim; i++) {
        const UbUpdate& u = ub_updates[i];
        const uint64_t lo = std::max(addr, u.dst), hi = std::min(addr + n, u.dst + u.bytes.size());
        if (lo < hi) std::memcpy((uint8_t*)dst + (lo - addr), u.bytes.data() + (lo - u.dst), hi - lo);
    }
    return true;
}

namespace {

/// The recording's uniform updates into guest memory (after its draws: the ones that came after an update read
/// their overlay copies)
void flush_ub_updates(VkCommandBuffer cmd) {
    if (ub_first_of_recording >= ub_updates.size()) return;
    GprofSpan gp(cmd, "ubupd (the stream's uniform updates -> guest memory, with its barriers)");
    gp.items = (int)(ub_updates.size() - ub_first_of_recording);
    full_barrier(cmd);
    // (relink) The game updates one uniform block many times a recording, and two updates of the same bytes with no barrier
    // between may land in either order (a driver that runs vkCmdUpdateBuffer as a copy): the older bytes could stay for the next
    // frames. Updates that overlap, one by one or through a chain of them, are composed on the CPU in stream order into one write
    // over their union; the others are written as they are. RX_VK_UB_ORDER_OFF=1: each written as it comes, as before.
    static const bool order_off = getenv("RX_VK_UB_ORDER_OFF") != nullptr;
    const size_t first = ub_first_of_recording, last = ub_updates.size();
    std::vector<size_t> by_dst;
    if (!order_off) {
        for (size_t i = first; i < last; i++)
            if (!ub_updates[i].bytes.empty()) by_dst.push_back(i);
        std::stable_sort(by_dst.begin(), by_dst.end(), [](size_t a, size_t b) { return ub_updates[a].dst < ub_updates[b].dst; });
    }
    if (order_off || by_dst.size() < 2) {
        for (size_t i = first; i < last; i++)
            gpu_write(cmd, ub_updates[i].dst, ub_updates[i].bytes.data(), ub_updates[i].bytes.size()), gp.bytes += ub_updates[i].bytes.size();
        full_barrier(cmd);
        return;
    }
    static int64_t composed_groups = 0, composed_updates = 0;
    std::vector<size_t> group;
    std::vector<uint8_t> merged;
    for (size_t k = 0; k < by_dst.size();) {
        group.assign(1, by_dst[k]);
        uint64_t lo = ub_updates[by_dst[k]].dst, hi = lo + ub_updates[by_dst[k]].bytes.size();
        size_t j = k + 1;
        for (; j < by_dst.size() && ub_updates[by_dst[j]].dst < hi; j++) {
            group.push_back(by_dst[j]);
            hi = std::max<uint64_t>(hi, ub_updates[by_dst[j]].dst + ub_updates[by_dst[j]].bytes.size());
        }
        k = j;
        if (group.size() == 1) {
            const UbUpdate& u = ub_updates[group[0]];
            gpu_write(cmd, u.dst, u.bytes.data(), u.bytes.size()), gp.bytes += u.bytes.size();
            continue;
        }
        std::sort(group.begin(), group.end());   // (stream order: the later update's bytes win)
        if (hi - lo > (1ull << 20)) {   // (a union that long: written one by one, gpu_write puts a barrier between overlapping ones)
            for (size_t i : group)
                gpu_write(cmd, ub_updates[i].dst, ub_updates[i].bytes.data(), ub_updates[i].bytes.size()), gp.bytes += ub_updates[i].bytes.size();
            continue;
        }
        merged.assign((size_t)(hi - lo), 0);
        for (size_t i : group)
            std::memcpy(merged.data() + (ub_updates[i].dst - lo), ub_updates[i].bytes.data(), ub_updates[i].bytes.size());
        gpu_write(cmd, lo, merged.data(), merged.size()), gp.bytes += merged.size();
        composed_groups++, composed_updates += (int64_t)group.size();
        if (composed_groups % 20000 == 1)
            logf("vk: uniform updates composed in stream order: %lld groups from %lld updates", (long long)composed_groups,
                 (long long)composed_updates);
    }
    full_barrier(cmd);
}

/// (mesh shading: the stages its resources are bound to, beyond NVN's six)
void log_stage_bind(uint32_t op, int stage) {
    static int logged[64];
    if (stage >= 0 && stage < 64 && logged[stage]++ < 3) logf("vk: record %u binds to stage %d", op, stage);
}

void maybe_split(VkCommandBuffer& cmd);
void split_part(VkCommandBuffer& cmd);   // (a part's end: maybe_split says when, replay() on Intel, right before a plain draw)
bool part_end_wanted = false;
bool part_end_at_pass = false;   // (0.7.9.4: the part ends at the game's next barrier or render target change: maybe_split)

/// The handles already stored, so a rebind of the same ones does not rebuild descriptors
bool handles_unchanged(const uint64_t* have, const uint64_t* next, int n) {
    if (n < 0) return false;
    for (int i = 0; i < n; i++)
        if (have[i] != next[i]) return false;
    return true;
}
/// A uniform or storage binding already stored
bool buf_unchanged(int32_t stage, int32_t index, uint64_t addr, uint64_t size, int32_t nstage, int32_t nindex,
                   uint64_t naddr, uint64_t nsize) {
    return stage == nstage && index == nindex && addr == naddr && size == nsize;
}

void replay(VkCommandBuffer& cmd, NvnState& s, const uint8_t* p, const uint8_t* end = nullptr) {
    const Mode mode = rmode;
    const bool dry = mode == Mode::Dry, worker = mode == Mode::Worker;
    if (!dry) mesh_convert_ahead(cmd, nullptr, 0);   // (0.7.9.4: a stretch converted ahead ends with its command buffer)
    for (;;) {
        if (p == end) return;
        nvn_op_hdr h;
        std::memcpy(&h, p, sizeof h);
        const uint8_t* a = p + 8;
        const uint32_t avail = h.size - 8;
        // (relink) the part's end maybe_split asked for: here, right before a draw with a vertex stage that will be recorded, so
        // the next part does not begin with a mesh draw or a dispatch (see part_ends_before_draw)
        if (!dry && !worker && part_end_wanted && (h.op == NOP_DRAW || h.op == NOP_DRAW_IDX || h.op == NOP_DRAW_INDIRECT) &&
            s.render_enabled && !s.raster_discard)
            split_part(cmd);
        // (0.7.9.4) the part's end maybe_split put off to the game's own pass end: here, where the pass ends anyway
        if (!dry && !worker && part_end_at_pass && (h.op == NOP_BARRIER || h.op == NOP_SET_RT)) split_part(cmd);
        switch (h.op) {
        case NOP_END: return;
        case NOP_BEGIN: case NOP_JUMP: case NOP_CALL: break;
        // ---- memory the stream writes: on the GPU timeline ----
        case NOP_SIGNAL_EVENT: {
            if (!worker) {   // (in stream order: the replay thread's pass)
                const auto e = payload<nvn_p_signal>(a, avail);
                ev_cpu_apply();
                auto it = ev_values.find(e.gpu);
                uint32_t old = it != ev_values.end() ? it->second : 0;
                if (it == ev_values.end()) host->gpu_read(e.gpu, &old, 4);
                ev_values[e.gpu] = e.mode == NVN_EVENT_SIGNAL_MODE_ADD ? old + e.value : e.value;
            }
            if (dry) break;
            const auto e = payload<nvn_p_signal>(a, avail);
            uint32_t v = e.value;
            if (e.mode == NVN_EVENT_SIGNAL_MODE_ADD) {   // (the add on the CPU's view: events are few and in order)
                uint32_t old = 0;
                host->gpu_read(e.gpu, &old, 4);
                v = old + e.value;
            }
            end_pass(cmd);
            GprofSpan gp(cmd, "event signal (barrier, write, barrier)");
            full_barrier(cmd);
            gpu_write(cmd, e.gpu, &v, 4);
            break;
        }
        case NOP_WAIT_EVENT: {   // (a wait for an event another queue's work signals: submit_job orders them)
            if (worker) break;
            const auto w = payload<nvn_p_wait_event>(a, avail);
            ev_cpu_apply();
            const uint32_t have = event_value_in(ev_values, w.gpu);
            if (event_wait_met(have, w.mode, w.value)) {
                st_waits_met++;
            } else if (suspend_ok) {   // (on once that work is replayed; a dry pass: its part up to here)
                suspend_at = p;
                return;
            } else {
                st_waits_unmet++;
                static int logged;
                if (logged++ < 20 || st_waits_unmet % 5000 == 0)
                    logf("vk: a wait not met in replay order: event %#llx wants %s %u, has %u (submit %llu; %lld met, %lld "
                         "not)", (unsigned long long)w.gpu, w.mode == 0 ? "==" : ">=", w.value, have,
                         (unsigned long long)st_submits, (long long)st_waits_met, (long long)st_waits_unmet);
            }
            break;
        }
        case NOP_REPORT_COUNTER: {
            const auto c = payload<nvn_p_counter>(a, avail);
            // the run of occlusion queries this report counts (RX_VK_OCC_QUERIES), closed in every mode: a worker
            // numbers its queries as the dry pass did
            const bool occ_run = (uint32_t)c.type == NVN_COUNTER_TYPE_SAMPLES_PASSED && s.occ_on;
            const uint64_t occ_first = s.occ_first, occ_n = occ_run ? s.occ_next - s.occ_first : 0;
            const bool occ_counted = occ_run && !s.occ_overflow, occ_color = s.occ_color;
            if (occ_run) s.occ_on = false, s.occ_overflow = false;
            if (worker) break;   // (written by the dry pass, in stream order)
            const bool flag_written = (c.type & NVN_COUNTER_WRITTEN) != 0;   // (a clear flag: nvn_native.c wrote it as it was recorded)
            const bool samples = (uint32_t)c.type == NVN_COUNTER_TYPE_SAMPLES_PASSED;
            // (timestamps on the guest tick clock in counter ticks (19.2 MHz, nvnDeviceGetTimestampInNanoseconds
            // converts), the replay's time; occlusion counts grow with every draw, as in the WebGPU renderer)
            // (the GPU's time as the game measures it: from the frame's present on, at RX_VK_TS_SCALE (default 0.1)
            // times the real clock. The reports are written as the replay records them, so the real clock gave the
            // replay's time and its lag, not the GPU's: MKW's dynamic resolution moved every frame (each new size a
            // new set of ~20 render targets, re-registered textures, 20-25 ms of replay a frame) and kept low. The
            // GPU takes 6-7 ms a frame at the resolution it then holds. RX_VK_TS_SCALE=1: the real clock;
            // RX_VK_TS_GLOBAL=1: scaled from the start, not from each present.)
            static const double ts_scale = getenv("RX_VK_TS_SCALE") ? atof(getenv("RX_VK_TS_SCALE")) : 0.1;
            static const bool ts_global = getenv("RX_VK_TS_GLOBAL") != nullptr;
            static uint64_t ts_base = 0;
            uint64_t ns = host->ticks() * 32;
            if (ts_scale != 1.0) {
                const uint64_t base = ts_global ? (ts_base ? ts_base : (ts_base = ns)) : std::min(ns, ts_anchor_ns ? ts_anchor_ns : ns);
                ns = base + (uint64_t)((double)(ns - base) * ts_scale);
            }
            // (relink) Every samples-passed report reads 4096: everything visible. The count of 16 a draw since the reset went
            // up and down from frame to frame, and OoT's sun visibility followed it: for one frame in ~70 the sunlight left the
            // ground and the haze brightened over the whole picture (one-frame flicker, most of it at load-in; 30-52 per 2,700
            // frames in Kokiri, 4-6 with this, RX 7900 GRE). RX_VK_OCC_FIXED=<n>: that value; -1: the per-draw count as before
            static const int64_t occ_fixed = getenv("RX_VK_OCC_FIXED") ? atoll(getenv("RX_VK_OCC_FIXED")) : 4096;
            const uint64_t rec[2] = {samples ? (occ_fixed >= 0 ? (uint64_t)occ_fixed : s.samples_passed) : 0, ns * 12 / 625};
            if (dump_on())
                logf("vk: dump-op %03d REPORT_COUNTER type %d at %#llx: %llu", dump_seq(), (int)c.type,
                     (unsigned long long)c.addr, (unsigned long long)rec[0]);
            // (written now, in stream order, not on the GPU timeline: SetRenderEnableConditional reads these words at
            // replay time, and MKW gates clears with them as TOTK does (the CPU writes 1 to ask for a clear, the report
            // after the clear resets it). A GPU-timeline write left the 1 in place for the stream's later conditions on
            // the same words, depending on how far the GPU was: extra clears of the HDR target, black frames at random;
            // and its late write could undo the game's next request. No pass ends for it either.)
            if (flag_written) host->gpu_write(c.addr + 8, rec + 1, 8);
            else host->gpu_write(c.addr, rec, sizeof rec);
            memory_cpu_owned(host->gpu_guest(c.addr), sizeof rec);   // (vk_memory.cpp: kept out of the mirrors' write-backs)
            // the GPU's count over it once its queries are done (occ_collect); a run that overflowed is only freed
            if (occ_n)
                occ_pending.push_back({occ_counted && !flag_written ? c.addr : 0, rec[1], occ_first, occ_n, occ_value, rec_part_next, occ_color});
            break;
        }
        case NOP_RESET_COUNTER: {
            const auto c = payload<nvn_p_counter>(a, avail);
            if (c.type == NVN_COUNTER_TYPE_SAMPLES_PASSED) {
                s.samples_passed = 0;
                // a run of occlusion queries begins (RX_VK_OCC_QUERIES); one still open had no report: its queries are freed
                if (s.occ_on && s.occ_next > s.occ_first && !worker)
                    occ_pending.push_back({0, 0, s.occ_first, s.occ_next - s.occ_first, occ_value, rec_part_next});
                s.occ_on = s.occ_next < s.occ_limit;
                s.occ_first = s.occ_next;
                s.occ_overflow = false;
                s.occ_color = false;
            }
            break;
        }
        case NOP_COPY_B2B: {
            if (dry) break;
            ParLock lk;
            const auto c = payload<nvn_p_copy_bb>(a, avail);
            BufferRef src = gpu_buffer_bind(c.src, c.size, false), dst = gpu_buffer_bind(c.dst, c.size, true);
            {   // (RX_VK_WATCH_RANGE=<lo>:<hi>: buffer copies into it or out of it, 400 lines)
                static const std::pair<uint64_t, uint64_t> range = [] {
                    unsigned long long lo = 0, hi = 0;
                    if (const char* e = getenv("RX_VK_WATCH_RANGE")) sscanf(e, "%llx:%llx", &lo, &hi);
                    return std::pair<uint64_t, uint64_t>{lo, hi};
                }();
                static int logged;
                const bool hit = range.second && ((c.dst < range.second && c.dst + c.size > range.first) ||
                                                  (c.src < range.second && c.src + c.size > range.first));
                if (hit && logged++ < 400)
                    logf("vk: watch range buffer copy %#llx -> %#llx (%#llx bytes): source %s, destination %s", (unsigned long long)c.src,
                         (unsigned long long)c.dst, (unsigned long long)c.size, src ? "bound" : "NOT bound",
                         dst ? "bound" : "NOT bound (on the CPU)");
            }
            end_pass(cmd);
            GprofSpan gp(cmd, "copy buffer->buffer (with its barriers)");
            gp.bytes = c.size;
            full_barrier(cmd);
            if (src && dst) {
                const VkBufferCopy r{src.offset, dst.offset, c.size};
                vkCmdCopyBuffer(cmd, src.buffer, dst.buffer, 1, &r);
                const uint64_t guest = host->gpu_guest(c.dst);
                if (guest) memory_stamp_gpu(guest, c.size);
            } else {   // (outside the pools: on the CPU)
                bool wrote = false;
                for (uint64_t done = 0; done < c.size;) {
                    uint8_t buf[65536];
                    const uint64_t k = std::min<uint64_t>(sizeof buf, c.size - done);
                    if (!host->gpu_read(c.src + done, buf, k) || !host->gpu_write(c.dst + done, buf, k)) break;
                    done += k, wrote = true;
                }
                if (wrote) ub_gen++;
            }
            full_barrier(cmd);
            break;
        }
        case NOP_CLEAR_BUF: {   // (relink) nvnCommandBufferClearBuffer: on the GPU in order, as a buffer copy
            const auto c0 = payload<nvn_p_clear_buf>(a, avail);
            // (the small ones are the counters the reports and conditions use, which happen here on the CPU in stream order. Left
            // to the GPU, a clear earlier in the stream reached guest memory after a later report and wiped it, as far as the GPU
            // was behind: lights and whole rooms switched off by their conditions for a frame. RX_VK_CLEAR_CPU_MAX=0: on the GPU)
            static const uint64_t cpu_max = getenv("RX_VK_CLEAR_CPU_MAX") ? (uint64_t)atoll(getenv("RX_VK_CLEAR_CPU_MAX")) : 256;
            const bool in_stream = c0.size && c0.size <= cpu_max;
            if (in_stream && !worker) {
                uint32_t words[64];
                for (auto& w : words) w = c0.value;
                if (host->gpu_write(c0.dst, words, c0.size)) ub_gen++;
            }
            if (dry) break;
            ParLock lk;
            const auto c = c0;
            if (!c.size) break;
            BufferRef dst = gpu_buffer_bind(c.dst, c.size, true);
            {   // (EvilOOT: RX_VK_WATCH_RANGE, the clears into it too)
                unsigned long long lo = 0, hi = 0;
                static const char* e = getenv("RX_VK_WATCH_RANGE");
                if (e) sscanf(e, "%llx:%llx", &lo, &hi);
                static int logged;
                if (hi && c.dst < hi && c.dst + c.size > lo && logged++ < 400)
                    logf("vk: watch range buffer clear %#llx (%#llx bytes) to %#x: %s", (unsigned long long)c.dst,
                         (unsigned long long)c.size, (unsigned)c.value, dst ? "on the GPU" : "NOT bound");
            }
            end_pass(cmd);
            GprofSpan gp(cmd, "clear buffer (with its barriers)");
            gp.bytes = c.size;
            full_barrier(cmd);
            if (dst && !(dst.offset & 3) && !(c.size & 3)) {
                vkCmdFillBuffer(cmd, dst.buffer, dst.offset, c.size, c.value);
                const uint64_t guest = host->gpu_guest(c.dst);
                if (guest && !in_stream) memory_stamp_gpu(guest, c.size);
            } else if (!in_stream) {   // (outside the pools or unaligned: on the CPU)
                uint32_t buf[1024];
                for (auto& w : buf) w = c.value;
                bool wrote = false;
                for (uint64_t done = 0; done < c.size;) {
                    const uint64_t k = std::min<uint64_t>(sizeof buf, c.size - done);
                    if (!host->gpu_write(c.dst + done, buf, k)) break;
                    done += k, wrote = true;
                }
                if (wrote) ub_gen++;
            }
            full_barrier(cmd);
            break;
        }
        case NOP_COPY_B2T: if (!dry) { ParLock lk; copy_b2t(cmd, s, payload<nvn_p_copy_bt>(a, avail), true); } break;
        case NOP_COPY_T2B: if (!dry) { ParLock lk; copy_b2t(cmd, s, payload<nvn_p_copy_bt>(a, avail), false); } break;
        case NOP_COPY_T2T: {
            ParLock lk;
            if (dry) dry_mark_copy_target(payload<nvn_p_copy_tt>(a, avail));
            else copy_t2t(cmd, s, payload<nvn_p_copy_tt>(a, avail));
            break;
        }
        case NOP_CLEAR_TEX: if (!dry) { ParLock lk; clear_tex(cmd, s, payload<nvn_p_clear_tex>(a, avail)); } break;
        case NOP_UPDATE_UB: {
            if (worker) {   // (appended by the dry pass: the draws after it read it from here on)
                ub_limit++, ub_gen++;
                break;
            }
            const auto u = payload<nvn_p_update_ub>(a, avail);
            if (dump_on() && u.size && u.size <= avail - sizeof u) {   // (in a dump: each update, its first words)
                float f[12] = {};
                std::memcpy(f, a + sizeof u, std::min<size_t>(sizeof f, u.size));
                logf("vk: dump-op %03d UPDATE_UB %#llx +%#x: %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g", dump_seq(),
                     (unsigned long long)u.dst, (unsigned)u.size, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11]);
            }
            if (u.size && u.size <= avail - sizeof u) {
                UbUpdate up{rec_value_now, u.dst, std::vector<uint8_t>(a + sizeof u, a + sizeof u + u.size)};
                ub_updates.push_back(std::move(up));
                ub_list_epoch.fetch_add(1, std::memory_order_relaxed);
                ub_pages(ub_updates.back(), +1);
                ub_gen++;
                st_ub_updates++;
            }
            break;
        }
        // ---- state ----
        case NOP_SET_RT:
            s.rt = payload<nvn_p_set_rt>(a, avail), s.rt_serial++;
            // (relink) the parallel replay's dry pass makes the render targets now, on the replay thread: a target first met by a later
            // segment was made there, its layout change and clear in that segment's uploads, which the GPU runs after the earlier
            // segments' draws into it: the picture they drew was cleared, a frame darker in places at camera cuts (hs215, 21 blocks at
            // 52.8 s, the house door). Made here, they are in the recording submitted before every segment
            if (dry) {
                for (int i = 0; i < std::min(s.rt.n, 8); i++)
                    if (s.rt.color[i]) texture_get(s.rt.color[i], false);
                if (s.rt.depth) texture_get(s.rt.depth, false);
            }
            break;
        case NOP_VIEWPORTS: {
            const auto v = payload<nvn_p_viewports>(a, avail);
            for (int i = 0; i < v.n && v.first + i < 16; i++) std::memcpy(s.viewport[v.first + i], v.v[i], 16);
            break;
        }
        case NOP_SCISSOR: {
            const auto c = payload<nvn_p_scissor>(a, avail);
            s.scissor[0] = c.x, s.scissor[1] = c.y, s.scissor[2] = c.w, s.scissor[3] = c.h;
            break;
        }
        case NOP_DEPTH_RANGE: {
            const auto d = payload<nvn_p_depth_range>(a, avail);
            s.depth_near = d.n, s.depth_far = d.f;
            break;
        }
        case NOP_BIND_PROGRAM: {
            const auto b = payload<nvn_p_bind_program>(a, avail);
            // (the same program bound again: its descriptors already stand)
            const bool same = b.prog && s.has_prog ? std::memcmp(&s.prog, b.prog, sizeof s.prog) == 0 : !b.prog && !s.has_prog;
            if (!same) s.bind_gen++;
            if (b.prog) s.prog = *b.prog;
            s.has_prog = b.prog != nullptr && b.prog->nstage > 0;
            break;
        }
        case NOP_BIND_STATE: {
            const auto b = payload<nvn_p_bind_state>(a, avail);
            switch (b.kind) {
            case 0: {
                nvn_blend_st st;
                std::memcpy(&st, b.bytes, sizeof st);
                s.blend[st.target & 7] = st;
                break;
            }
            case 1: std::memcpy(&s.color, b.bytes, sizeof s.color); break;
            case 2: std::memcpy(&s.chmask, b.bytes, sizeof s.chmask); break;
            case 3: std::memcpy(&s.ms, b.bytes, sizeof s.ms); break;
            case 4: std::memcpy(&s.poly, b.bytes, sizeof s.poly); break;
            case 5: std::memcpy(&s.ds, b.bytes, sizeof s.ds); break;
            default: break;
            }
            break;
        }
        case NOP_BIND_VATTR: {
            const auto v = payload<nvn_p_bind_vattr>(a, avail);
            std::memset(s.vattr, 0, sizeof s.vattr);
            for (int i = 0; i < v.n && i < 16; i++) s.vattr[i] = v.st[i];
            s.nvattr = std::min(v.n, 16);
            break;
        }
        case NOP_BIND_VSTREAM: {
            const auto v = payload<nvn_p_bind_vstream>(a, avail);
            for (int i = 0; i < v.n && i < 16; i++) s.vstream[i] = v.st[i];
            break;
        }
        case NOP_BIND_VBUF: {
            const auto v = payload<nvn_p_bind_vbuf>(a, avail);
            for (int i = 0; i < v.n && v.first + i < 16; i++) s.vbuf[v.first + i] = v.r[i];
            break;
        }
        case NOP_BIND_BUFS: {
            auto b = payload<nvn_p_bind_bufs>(a, avail);
            // (deferred binds: the ranges as the game's array held them at the submit, which the host copied into
            // the recording then (nvn_native.c resolve_deferred). Read again here, at the replay, the array was
            // often the next frame's already (MKW refills it as soon as the submit returns): the terrain patches
            // took other patches' placements (holes in the far terrain, the minimap's triangles). RX_VK_DEFERRED_LATE=1:
            // read at the replay, as before.)
            {   // (EvilOOT, RX_VK_LOG_DEFERRED=1: compute's deferred binds, as at the submit and as the array holds them now)
                static const bool on = getenv("RX_VK_LOG_DEFERRED") != nullptr;
                static std::atomic<int> told{0};
                if (on && b.src && b.stage == 5 && told < 400) {
                    NVNbufferRange now[16]{};
                    const int n = std::clamp(b.n, 0, 16);
                    host->gpu_read(b.src, now, (uint64_t)n * sizeof(NVNbufferRange));
                    for (int i = 0; i < n && told < 400; i++, told++)
                        logf("vk: deferred %s stage 5 slot %d (array %#llx): submit %#llx+%#llx, now %#llx+%#llx%s", b.ssbo ? "ssbo" : "ubo",
                             b.first + i, (unsigned long long)b.src, (unsigned long long)b.r[i].address, (unsigned long long)b.r[i].size,
                             (unsigned long long)now[i].address, (unsigned long long)now[i].size,
                             now[i].address != b.r[i].address || now[i].size != b.r[i].size ? "  DIFFERS" : "");
                }
            }
            if (b.src && deferred_late()) {
                const int n = std::clamp(b.n, 0, 16);
                std::memset(b.r, 0, sizeof b.r);
                host->gpu_read(b.src, b.r, (uint64_t)n * sizeof(NVNbufferRange));
            }
            for (int i = 0; i < b.n && i < 16; i++) {
                const int index = b.first + i;
                if (b.stage < 0 || b.stage >= kNvnStages || index < 0 || index >= 16) continue;
                {
                    static const bool on = getenv("RX_VK_LOG_MESH_BINDS") != nullptr;
                    static std::atomic<int> told{0};
                    if (on && b.stage >= 6 && b.r[i].size != 0x100 && told++ < 300)
                        logf("vk: bind (many) %s stage %d index %d addr %#llx size %#llx", b.ssbo ? "ssbo" : "ubo", b.stage, index,
                             (unsigned long long)b.r[i].address, (unsigned long long)b.r[i].size);
                }
                nvn_p_bind_buf& u = (b.ssbo ? s.ssbo : s.ubo)[b.stage][index];
                if (!buf_unchanged(u.stage, u.index, u.addr, u.size, b.stage, index, b.r[i].address, b.r[i].size)) {
                    s.bind_gen++;
                    if (b.ssbo) s.ssbo_gen[b.stage] = s.bind_gen;
                }
                u.stage = b.stage, u.index = index, u.addr = b.r[i].address, u.size = b.r[i].size;
            }
            break;
        }
        case NOP_BIND_UBO: case NOP_BIND_SSBO: {
            const auto b = payload<nvn_p_bind_buf>(a, avail);
            if (b.stage >= kNvnStages) log_stage_bind(h.op, b.stage);
            {   // (relink) RX_VK_LOG_MESH_BINDS=1: what the game binds to the task and mesh stages, 80 lines
                static const bool on = getenv("RX_VK_LOG_MESH_BINDS") != nullptr;
                static std::atomic<int> told{0};
                if (on && b.stage >= 6 && b.size != 0x100 && told++ < 300)
                    logf("vk: bind %s stage %d index %d addr %#llx size %#llx", h.op == NOP_BIND_UBO ? "ubo" : "ssbo", b.stage, b.index,
                         (unsigned long long)b.addr, (unsigned long long)b.size);
            }
            if (b.stage >= 0 && b.stage < kNvnStages && b.index >= 0 && b.index < 16) {
                nvn_p_bind_buf& u = (h.op == NOP_BIND_UBO ? s.ubo : s.ssbo)[b.stage][b.index];
                if (!buf_unchanged(u.stage, u.index, u.addr, u.size, b.stage, b.index, b.addr, b.size)) {
                    s.bind_gen++;
                    if (h.op == NOP_BIND_SSBO) s.ssbo_gen[b.stage] = s.bind_gen;
                }
                u = b;
            }
            break;
        }
        case NOP_BIND_TEX: case NOP_BIND_SAMP: case NOP_BIND_IMG: {
            nvn_p_bind_handles b;
            std::memset(&b, 0, sizeof b);
            std::memcpy(&b, a, std::min<size_t>(sizeof b, h.size - 8));
            if (b.src && deferred_late()) {   // (deferred: the handles as of the submit, as the ranges above)
                const int n = std::clamp(b.n, 0, 32);
                std::memset(b.h, 0, sizeof b.h);
                host->gpu_read(b.src, b.h, (uint64_t)n * 8);
            }
            if (b.stage >= kNvnStages) log_stage_bind(h.op, b.stage);
            if (b.stage < 0 || b.stage >= kNvnStages || b.first < 0) break;
            uint64_t* to = h.op == NOP_BIND_TEX ? s.tex[b.stage] : h.op == NOP_BIND_SAMP ? s.samp[b.stage] : s.img[b.stage];
            const int lim = h.op == NOP_BIND_IMG ? 32 : 128;
            int n = 0;
            while (n < b.n && b.first + n < lim) n++;
            if (!handles_unchanged(to + b.first, b.h, n)) {   // (the same handles: the draw keeps its descriptors)
                s.bind_gen++;
                s.tex_gen[b.stage] = s.bind_gen;
            }
            for (int k = 0; k < n; k++) to[b.first + k] = b.h[k];
            break;
        }
        case NOP_STENCIL: {
            const auto st = payload<nvn_p_stencil>(a, avail);
            for (int f = 0; f < 2; f++) {
                if (!(st.face & (1 << f))) continue;
                if (st.which == 0) s.stencil_value_mask[f] = (uint32_t)st.value_mask;
                else if (st.which == 1) s.stencil_mask[f] = (uint32_t)st.mask;
                else s.stencil_ref[f] = (uint32_t)st.ref;
            }
            break;
        }
        case NOP_POLY_OFFSET: {
            const auto o = payload<nvn_p_poly_offset>(a, avail);
            s.poly_offset[0] = o.factor, s.poly_offset[1] = o.units, s.poly_offset[2] = o.clamp;
            break;
        }
        case NOP_BLEND_COLOR: std::memcpy(s.blend_color, payload<nvn_p_blend_color>(a, avail).rgba, 16); break;
        case NOP_PRIMITIVE_RESTART: {
            const auto r = payload<nvn_p_restart>(a, avail);
            s.restart = r.enable != 0, s.restart_index = (uint32_t)r.index;
            break;
        }
        case NOP_DEPTH_CLAMP: s.depth_clamp = payload<nvn_p_flag>(a, avail).value != 0; break;
        case NOP_RASTER_DISCARD: s.raster_discard = payload<nvn_p_flag>(a, avail).value != 0; break;
        case NOP_RENDER_ENABLE:
            s.render_enabled = payload<nvn_p_flag>(a, avail).value != 0;
            if (dump_on()) logf("vk: dump-op %03d RENDER_ENABLE %d", dump_seq(), (int)s.render_enabled);
            break;
        case NOP_RENDER_COND: {   // (read on the CPU for now; VK_EXT_conditional_rendering later)
            if (worker) {   // (as the dry pass found it, with the reports before it written and none after)
                s.render_enabled = cond_at < par_conds.size() ? par_conds[cond_at] != 0 : true;
                cond_at++;
                break;
            }
            const auto r = payload<nvn_p_render_cond>(a, avail);
            uint64_t x = r.x, y = r.y;
            if (!r.snapped) {
                host->gpu_read(r.addr, &x, 8);
                host->gpu_read(r.addr + 16, &y, 8);
            }
            s.render_enabled = r.mode == 0 ? x == y : x != y;
            {   // (RX_VK_COND_ALWAYS=1 (test): every condition holds. The frame log's dark frames dump the last ones)
                static const bool always = getenv("RX_VK_COND_ALWAYS") != nullptr;
                const uint32_t at = cond_ring_at++ % (1 << 15);
                cond_ring[at] = {presents_now, r.addr, x, y, (int)r.mode, s.render_enabled};
                if (always) s.render_enabled = true;
            }
            if (dry) par_conds.push_back(s.render_enabled ? 1 : 0);
            if (dump_on())
                logf("vk: dump-op %03d RENDER_COND mode %d at %#llx: %llu vs %llu: %s", dump_seq(), r.mode,
                     (unsigned long long)r.addr, (unsigned long long)x, (unsigned long long)y,
                     s.render_enabled ? "on" : "off");
            break;
        }
        case NOP_SET_TEX_POOL: case NOP_SET_SAMP_POOL:
            s.bind_gen++;
            for (int k = 0; k < kNvnStages; k++) s.tex_gen[k] = s.bind_gen;
            break;
        case NOP_COPY_STRIDE: s.copy_stride = payload<nvn_p_copy_stride>(a, avail).stride; break;
        case NOP_PUSH_CONST: {   // (relink) compute push constants, kept in the state (vk_bank.cpp serves them from c0)
            const auto u = payload<nvn_p_push_const>(a, avail);
            if (u.size && u.size <= avail - sizeof u && (uint64_t)u.offset + u.size <= sizeof s.cs_push) {
                const uint8_t* src = a + sizeof u;
                const bool same = (uint64_t)u.offset + u.size <= s.cs_push_n && std::memcmp(s.cs_push + u.offset, src, u.size) == 0;
                std::memcpy(s.cs_push + u.offset, src, u.size);
                s.cs_push_n = std::max<uint32_t>(s.cs_push_n, u.offset + u.size);
                if (!same) s.bind_gen++;
            }
            break;
        }
        case NOP_BARRIER:
            if (dry) break;
            {
                const int32_t bits = payload<int32_t>(a, avail);
                std::lock_guard lk(st_barrier_flags_mu);
                st_barrier_flags[bits]++;
            }
            end_pass(cmd);
            full_barrier(cmd, "barrier (the game's nvnCommandBufferBarrier)");
            st_barriers++;
            if (mesh_ahead_on()) {   // (0.7.9.4: the stretch's indirect mesh draws, up to the next op that may write memory)
                thread_local std::vector<MeshDraw> ahead;
                ahead.clear();
                for (const uint8_t* q = p + h.size; !end || q + sizeof(nvn_op_hdr) <= end;) {
                    nvn_op_hdr hq;
                    std::memcpy(&hq, q, sizeof hq);
                    if (hq.size < sizeof hq || (end && q + hq.size > end)) break;
                    bool stop = false;
                    switch (hq.op) {
                    case NOP_DRAW_MESH: {
                        const auto dm = payload<nvn_p_draw_mesh>(q + 8, hq.size - 8);
                        if (dm.indirect && dm.max >= 1 && dm.max <= 4096) ahead.push_back({q, dm.indirect, dm.max, dm.stride});
                        break;
                    }
                    case NOP_SET_RT: case NOP_CLEAR_COLOR: case NOP_CLEAR_DS: case NOP_VIEWPORTS: case NOP_SCISSOR:
                    case NOP_DEPTH_RANGE: case NOP_BIND_PROGRAM: case NOP_BIND_STATE: case NOP_BIND_VATTR: case NOP_BIND_VSTREAM:
                    case NOP_BIND_VBUF: case NOP_BIND_UBO: case NOP_BIND_SSBO: case NOP_BIND_TEX: case NOP_BIND_SAMP:
                    case NOP_STENCIL: case NOP_POLY_OFFSET: case NOP_DRAW: case NOP_DRAW_IDX: case NOP_SET_TEX_POOL:
                    case NOP_SET_SAMP_POOL: case NOP_BLEND_COLOR: case NOP_BIND_IMG: case NOP_DEPTH_CLAMP: case NOP_RENDER_ENABLE:
                    case NOP_RASTER_DISCARD: case NOP_PRIMITIVE_RESTART: case NOP_BIND_BUFS: case NOP_DRAW_INDIRECT:
                    case NOP_PUSH_CONST:
                        break;
                    default: stop = true; break;   // (a barrier, a dispatch, a copy, an update, an event, the stream's end)
                    }
                    if (stop) break;
                    q += hq.size;
                }
                mesh_convert_ahead(cmd, ahead.data(), ahead.size());
            }
            break;
        // ---- work ----
        case NOP_CLEAR_COLOR:
            if (s.render_enabled && !dry) {
                const auto c = payload<nvn_p_clear_color>(a, avail);
                clear_color_target(cmd, s, c.index, c.rgba, (uint32_t)c.mask);
            } else if (s.render_enabled) {   // (relink: the dry pass marks what a clear writes, as it does a draw's targets)
                const auto c = payload<nvn_p_clear_color>(a, avail);
                if ((uint32_t)c.mask & 0xF) dry_mark_cleared(s, c.index);
            }
            break;
        case NOP_CLEAR_DS:
            if (s.render_enabled && !dry) {
                const auto c = payload<nvn_p_clear_ds>(a, avail);
                clear_depth_stencil(cmd, s, c.depth, c.depth_mask != 0, (uint32_t)c.stencil, (uint32_t)c.stencil_mask);
            } else if (s.render_enabled) {
                const auto c = payload<nvn_p_clear_ds>(a, avail);
                if (c.depth_mask != 0 || c.stencil_mask != 0) dry_mark_cleared(s, -1);
            }
            break;
        case NOP_DRAW: {
            const auto d = payload<nvn_p_draw>(a, avail);
            DrawArgs da;
            occ_take(s, da, dry);   // (RX_VK_OCC_QUERIES, numbered in the dry pass too)
            if (s.render_enabled && !s.raster_discard && !dry) {
                da.prim = d.prim, da.first = d.first, da.count = d.count;
                da.base_instance = d.base_instance, da.instances = d.instances;
                draw(cmd, s, da);
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DRAW_IDX: {
            const auto d = payload<nvn_p_draw_idx>(a, avail);
            DrawArgs da;
            occ_take(s, da, dry);   // (RX_VK_OCC_QUERIES, numbered in the dry pass too)
            if (s.render_enabled && !s.raster_discard && !dry) {
                da.prim = d.prim, da.indexed = true, da.itype = d.itype, da.count = d.count;
                da.base_vertex = d.base_vertex, da.base_instance = d.base_instance, da.instances = d.instances;
                da.ibuf = d.ibuf;
                draw(cmd, s, da);
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DRAW_INDIRECT: {
            const auto d = payload<nvn_p_draw_indirect>(a, avail);
            DrawArgs da;
            occ_take(s, da, dry);   // (RX_VK_OCC_QUERIES, numbered in the dry pass too)
            if (s.render_enabled && !s.raster_discard && !dry) {
                da.prim = d.prim, da.indexed = d.indexed != 0, da.itype = d.itype;
                da.indirect = d.indirect, da.count_addr = d.count_addr, da.max = d.max, da.stride = d.stride;
                da.ibuf = d.ibuf;
                draw(cmd, s, da);
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DRAW_MESH: {
            const auto d = payload<nvn_p_draw_mesh>(a, avail);
            static int logged_mesh;
            if (logged_mesh++ < 8)
                logf("vk: mesh draw kind %d: %d %d %d, indirect %#llx count %#llx max %d stride %d", d.kind, d.x, d.y,
                     d.z, (unsigned long long)d.indirect, (unsigned long long)d.count_addr, d.max, d.stride);
            DrawArgs da;
            occ_take(s, da, dry);   // (RX_VK_OCC_QUERIES, numbered in the dry pass too)
            if (s.render_enabled && !s.raster_discard && !dry) {
                mesh_op_set(p);   // (its records may be converted already: mesh_convert_ahead at the barrier before it)
                da.mesh = true;
                // (DrawMeshTasks(first, count): the count of task workgroups, as Eden draws NVN2's mesh draws; a
                // first task other than 0 has no Vulkan counterpart)
                da.groups[0] = d.y, da.groups[1] = 1, da.groups[2] = 1;
                if (d.kind == 0) da.first_task = d.x;   // (relink: the task programs add it, vk_draw.cpp's mesh_args)
                da.indirect = d.indirect, da.count_addr = d.count_addr, da.max = d.max, da.stride = d.stride;
                draw(cmd, s, da);
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DISPATCH: {
            const auto d = payload<nvn_p_dispatch>(a, avail);
            if (s.render_enabled && !dry) dispatch(cmd, s, (uint32_t)d.x, (uint32_t)d.y, (uint32_t)d.z, 0);
            break;
        }
        case NOP_DISPATCH_INDIRECT: {
            const auto d = payload<nvn_p_dispatch_indirect>(a, avail);
            if (s.render_enabled && !dry) dispatch(cmd, s, 1, 1, 1, d.addr);
            break;
        }
        default: break;
        }
        if (h.op == NOP_DRAW || h.op == NOP_DRAW_IDX || h.op == NOP_DRAW_INDIRECT || h.op == NOP_DRAW_MESH ||
            h.op == NOP_DISPATCH || h.op == NOP_DISPATCH_INDIRECT) {
            if (dry) {
                const bool compute = h.op == NOP_DISPATCH || h.op == NOP_DISPATCH_INDIRECT;
                if (s.render_enabled && (compute || !s.raster_discard)) dry_mark_written(s, compute, dry_work == 0);
                if (++dry_work % 64 == 0) par_points.push_back({p + h.size, s, ub_updates.size(), par_conds.size(), dry_work});
            } else if (!worker) {
                serial_work++;
                maybe_split(cmd);
            }
        }
        p += h.size;
    }
}

// ---- chunks: a long submission goes to the GPU in parts (RX_VK_CHUNK=<draws and dispatches a part>, default 120;
// 0: whole), so the GPU starts on its first part while the rest is recorded. The game waits for its fences within
// the frame: with the whole submission recorded before the GPU saw any of it, its wait was the replay's time plus
// the GPU's. Only the last part signals the submission's timeline value; the parts' slots free with it. ----
Recording* rec_cur = nullptr;
uint64_t rec_cur_value = 0;
int rec_parts = 0;
int64_t part_work = 0;
// (a slot is used again once its own submit is done (recording_wait): a submission's parts may outnumber the slots,
// which a wait on the timeline value it signals at its end kept them from. A parallel replay's segments are recorded
// at once, kMaxBatch of them at most: fewer than the slots)
constexpr int kMaxParts = 32;
constexpr int kMaxBatch = 6;   // (three recording threads: more segments only took slots and submits)
/// (relink, 11/11) RX_VK_PARALLEL_BATCH=<n>, 2 to 16: a command buffer's segments at most (default kMaxBatch). With 6, a
/// 2200-draw command buffer is 6 segments of ~370 draws that five threads finish together: the GPU gets the first only when
/// nearly all are recorded, and its work for the frame starts that late (Hyrule Castle at 75 %, hs1140: the game's main thread
/// then waits 3.9 ms a frame for the frame before on the GPU, the presenting thread idle meanwhile). More, smaller segments
/// reach the GPU as the first ones are done
int par_max_batch() {
    static const int n = getenv("RX_VK_PARALLEL_BATCH") ? std::clamp(atoi(getenv("RX_VK_PARALLEL_BATCH")), 2, 16) : kMaxBatch;
    return n;
}

/// (relink) Whether a part ends only right before a plain draw (one with a vertex stage), so no cut leaves a part beginning with a
/// mesh draw or a dispatch. On an Intel Arc B580 a command buffer whose first commands were mesh draws drew every plain draw after
/// them as exploded triangles (white shards over the scene in Kokiri Forest while moving, a few frames in a hundred), whenever the
/// 120th draw or dispatch fell among the depth pre-pass's mesh draws or on the culling dispatch before them. Intel only by default:
/// RX_VK_SPLIT_BEFORE_DRAW=1 turns it on elsewhere, =0 off (a part ends after its 120th draw or dispatch, as before)
bool part_ends_before_draw() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_SPLIT_BEFORE_DRAW");
        return e ? atoi(e) != 0 : dev.props.vendorID == 0x8086;
    }();
    return on;
}

void maybe_split(VkCommandBuffer& cmd) {
    static const int64_t every = getenv("RX_VK_CHUNK") ? atoll(getenv("RX_VK_CHUNK")) : 120;
    if (!rec_cur || every <= 0 || ++part_work < every || rec_parts + 1 >= kMaxParts || dump_on()) return;
    if (part_ends_before_draw()) {   // (at the next plain draw: replay(); the submission's end comes first when none follows)
        part_end_wanted = true;
        return;
    }
    // (relink, 0.7.9.4) A part ended after its 120th draw ended the game's render pass there: the next part began the same pass
    // again (load of every target, a second begin), and a pass cut in two costs the GPU its tiling and the replay a pass's setup.
    // It now ends at the game's next pass end (a barrier or a render target change: replay()), unless the pass goes on for four
    // parts' worth of draws, as the forest's 1200-draw ones do: then here, as before. RX_VK_SPLIT_AT_PASS=0: always here
    static const bool at_pass = !(getenv("RX_VK_SPLIT_AT_PASS") && atoi(getenv("RX_VK_SPLIT_AT_PASS")) == 0);
    if (at_pass && part_work < every * 4) {
        part_end_at_pass = true;
        return;
    }
    split_part(cmd);
}

/// The recording's part ends here and the submission goes on in a new one (maybe_split says when)
void split_part(VkCommandBuffer& cmd) {
    part_end_wanted = false, part_end_at_pass = false;
    // (asked for in another command buffer of the submission: what maybe_split refuses is refused here too)
    if (!rec_cur || rec_parts + 1 >= kMaxParts || dump_on()) return;
    end_pass(cmd);
    // (relink) On a GPU whose buffer pools have no VRAM mirror (the Intel iGPUs) a part's end does not write the stream's uniform
    // updates so far into guest memory, nor start a new window of them: the last part writes them all, as an unsplit submission
    // does (finish_recording). Written at each part's end there, Kokiri Forest showed white blocks and a white flash every 8 frames:
    // later parts' storage, vertex or texture reads of an updated range, and the game's own CPU reads, saw a state an unsplit
    // submission never shows. Seen on Intel without mirrors only, so the default stays as before elsewhere.
    // RX_VK_SPLIT_UBFLUSH=1: written at each part's end as before, =0: by the last part on any GPU
    static const bool part_flush = [] {
        const char* e = getenv("RX_VK_SPLIT_UBFLUSH");
        return e ? atoi(e) != 0 : dev.props.vendorID != 0x8086 || pools_mirrored();
    }();
    if (part_flush) flush_ub_updates(cmd);
    memory_end_submission(cmd);
    full_barrier(cmd, "barrier (recording end)");
    submit_recording(*rec_cur, false);
    if (part_flush) ub_first_of_recording = ub_updates.size();
    Recording& r = begin_recording(rec_cur_value);
    memory_begin_submission();
    full_barrier(r.cmd, "barrier (recording start)");
    rec_cur = &r;
    cmd = r.cmd;
    part_work = 0;
    rec_parts++;
}

// ---- parallel replay: the threads and a command buffer's segments ----
// (RX_VK_PARALLEL=<threads recording a command buffer, the replay thread one of them>; 0, 1: off. Segments recorded out
// of order left one-frame black scenes in play, 48-93 in a walk through Kakariko against none on the replay thread alone:
// a render target first set in a later segment was made (its transition and clear) in that segment's recording, run
// after the earlier segments' draws into it; the dry pass now makes the targets of every NOP_SET_RT, in the recording
// submitted before all segments.)
// (relink) on by default: half the hardware threads less one, 5 at most (5 on a 6-core / 12-thread CPU), off below 8
// threads. Measured on OoT: the Kokiri Forest's wide views of 3000-3550 draws 49-60 fps against 41-55 on the replay
// thread alone (hs242 / hs240); the opening's 134 frame-log events identical to the serial replay's (hs25x), none of the
// one-frame wrong images left on the standard route or the Kokiri walk (hs244, hs246)
int par_threads() {
    static const int n = [] {
        if (const char* e = getenv("RX_VK_PARALLEL")) return std::clamp(atoi(e), 0, 8);
        const int hw = (int)std::thread::hardware_concurrency();
        return hw >= 8 ? std::min(5, hw / 2 - 1) : 0;
    }();
    return n;
}

int par_profile_interval() {
    static const int n = getenv("RX_VK_PAR_PROFILE_INTERVAL")
                             ? std::clamp(atoi(getenv("RX_VK_PAR_PROFILE_INTERVAL")), 1, 240)
                             : 240;
    return n;
}
struct ParPool {
    std::mutex mu;
    std::condition_variable cv, done;
    std::deque<std::function<void()>> jobs;
    int pending = 0;
    bool started = false;
};
ParPool par_pool;
void par_worker_main() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk replay worker");
    // (relink, experiments) RX_VK_PARALLEL_PRIO=<-1 below normal, 0 normal, 1 above normal (default)>: these threads run
    // in bursts beside the game's own frame threads, which are at normal priority; RX_VK_PARALLEL_CPUS=<hex mask>: the
    // logical processors they may use
    static const int prio = getenv("RX_VK_PARALLEL_PRIO") ? atoi(getenv("RX_VK_PARALLEL_PRIO")) : 1;
    SetThreadPriority(GetCurrentThread(), prio > 0 ? THREAD_PRIORITY_ABOVE_NORMAL : prio < 0 ? THREAD_PRIORITY_BELOW_NORMAL
                                                                                           : THREAD_PRIORITY_NORMAL);
    static const uint64_t cpus = getenv("RX_VK_PARALLEL_CPUS") ? strtoull(getenv("RX_VK_PARALLEL_CPUS"), nullptr, 16) : 0;
    if (cpus) SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)cpus);
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock lk(par_pool.mu);
            par_pool.cv.wait(lk, [] { return !par_pool.jobs.empty(); });
            fn = std::move(par_pool.jobs.front());
            par_pool.jobs.pop_front();
        }
        fn();
        std::lock_guard lk(par_pool.mu);
        if (--par_pool.pending == 0) par_pool.done.notify_all();
    }
}

/// A recording slot for a segment a worker records (its command buffer only: uploads go to the shared one)
Recording& begin_segment_recording(uint64_t value) {
    Recording& r = recordings[recording_index];
    recording_index = (recording_index + 1) % kRecordings;
    if (r.value) {
        PROF(PROF_SLOTWAIT);
        recording_wait(r);
        gpu_time_collect(r);
        gprof_collect(r.slot);
    }
    vkResetCommandPool(dev.device, r.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(r.cmd, &bi);
    // (relink, 13/11: the segments were not timed, so the log's "GPU time" left out every command buffer replayed in
    // parallel, most of a scene's draws since the threshold is 700: 3.9 ms a frame said at Zora's Fountain, where the game's
    // main thread waits 6.2 ms a frame for the GPU to finish the frame before and a native resolution costs 5 fps (hs1936,
    // hs1945). Its end is written by the segment's worker, replay_handle)
    gpu_time_begin(r);
    r.value = value;
    return r;
}

struct Segment {
    const uint8_t *p, *end;
    const NvnState* s;
    size_t ub, cond;
};
/// One segment recorded into cmd from the state at its start (any thread: the replay thread's own included)
void record_segment(VkCommandBuffer& cmd, const Segment& g) {
    rmode = Mode::Worker;
    NvnState s = *g.s;
    ub_limit = g.ub, cond_at = g.cond;
    ub_gen++;
    full_barrier(cmd);   // (after what the command buffers before it did)
    replay(cmd, s, g.p, g.end);
    end_pass(cmd);
    full_barrier(cmd);
    rmode = Mode::Serial;
    ub_limit = SIZE_MAX;
}

/// The replay cannot go on: logged, written to stderr (the host's log is queued, and goes with the process) and the
/// process ended, as the host's hos_fatal does (exit code 3). For a parallel replay's init command buffer that could not
/// be ended: images already made and published lost their first layout change, and any later submission may use them
[[noreturn]] void replay_fatal(const char* why) {
    logf("vk: FATAL: %s", why);
    std::fprintf(stderr, "vk: FATAL: %s\n", why);
    std::fflush(stderr);
    std::_Exit(3);
}
std::recursive_mutex par_mu;

// (relink) a command buffer goes to the threads only when the one at its place in the last frame (the n-th replayed
// since the frame began: the game builds its passes in the same order frame to frame) had at least RX_VK_PARALLEL_MIN
// draws and dispatches (default 1500). Below that the dry pass, the threads' locks and the threads themselves (taken
// from the game's ~5 busy cores) cost more than they save: on the standard route the village showed 0.22 and 0.34
// repeated frames a second with every buffer in parallel (hs255) and with buffers of 640 and more (hs257), against
// 0.02-0.06 on the replay thread alone, while the Kokiri Forest's wide views (3000-4400 draws a frame) gained
struct ParHistory {
    uint64_t frame = UINT64_MAX;
    size_t at = 0;
    std::vector<int64_t> work;   // (by place in the frame: the last frame's draws and dispatches there)
    // (relink) the last frame each place recorded OoT's exposure programs in (replay_saw_exposure): such a buffer stays on
    // the replay thread for 600 frames after. In segments its sky light sums came out of a frame before now and then, and the
    // exposure stepped by 7-8% frame to frame (hs356: 2536 steps in 150 s with buffers of 500 draws and more in parallel)
    std::vector<uint64_t> exposure;
};
ParHistory par_hist;

// RX_VK_LOG_CB_REUSE=1: every 300 frames, report how much of the command-record stream is hash-identical to the
// stream at the same place in the preceding frame. This is a diagnostic, not a cache: hashing the complete stream
// deliberately has a cost. A high work ratio would justify caching reusable Vulkan secondary command buffers;
// a low one says parallel replay is the more promising way to amortise recording.
struct CbReuseEntry {
    uint64_t frame = UINT64_MAX;
    uint64_t hash = 0;
    size_t bytes = 0;
};
struct CbReuseHistory {
    uint64_t frame = UINT64_MAX, frames = 0;
    uint64_t buffers = 0, same_buffers = 0, bytes = 0, same_bytes = 0;
    int64_t work = 0, same_work = 0;
    std::vector<CbReuseEntry> entries;
};
CbReuseHistory cb_reuse_hist;
std::mutex cb_reuse_mu;

bool cb_reuse_on() {
    static const bool on = getenv("RX_VK_LOG_CB_REUSE") != nullptr;
    return on;
}

// The records are contiguous and 8-byte aligned (host/nvn_native.c). The cap makes a corrupt diagnostic input
// bounded; replay's normal validation/error path still owns reporting corruption.
bool cb_stream_fingerprint(const uint8_t* p, size_t& bytes, uint64_t& hash) {
    constexpr size_t cap = 256u << 20;
    constexpr size_t max_records = 1u << 24;
    bytes = 0;
    hash = 0x243f6a8885a308d3ull;
    for (size_t record = 0; record < max_records && bytes < cap; record++) {
        nvn_op_hdr h;
        std::memcpy(&h, p, sizeof h);
        if (h.size < sizeof h || (h.size & 7) || h.op >= NOP_COUNT_ || h.size > cap - bytes) return false;
        for (uint32_t at = 0; at < h.size; at += 8) {
            uint64_t word;
            std::memcpy(&word, p + at, sizeof word);
            hash ^= word + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
            hash *= 0x9ddfea08eb382d69ull;
            hash ^= hash >> 47;
        }
        bytes += h.size;
        p += h.size;
        if (h.op == NOP_END) {
            hash ^= bytes;
            return true;
        }
    }
    return false;
}

void cb_reuse_begin_frame(uint64_t frame) {
    if (!cb_reuse_on() || cb_reuse_hist.frame == frame) return;
    if (cb_reuse_hist.frame != UINT64_MAX && ++cb_reuse_hist.frames == 300) {
        const double buffer_pct = cb_reuse_hist.buffers ? 100.0 * cb_reuse_hist.same_buffers / cb_reuse_hist.buffers : 0;
        const double byte_pct = cb_reuse_hist.bytes ? 100.0 * cb_reuse_hist.same_bytes / cb_reuse_hist.bytes : 0;
        const double work_pct = cb_reuse_hist.work ? 100.0 * cb_reuse_hist.same_work / cb_reuse_hist.work : 0;
        logf("vk: command stream reuse (300 frames, hash-identical to the same place in the preceding frame): "
             "%llu/%llu buffers (%.1f%%), %llu/%llu MB (%.1f%%), %lld/%lld draws + dispatches (%.1f%%)",
             (unsigned long long)cb_reuse_hist.same_buffers, (unsigned long long)cb_reuse_hist.buffers, buffer_pct,
             (unsigned long long)(cb_reuse_hist.same_bytes >> 20), (unsigned long long)(cb_reuse_hist.bytes >> 20), byte_pct,
             (long long)cb_reuse_hist.same_work, (long long)cb_reuse_hist.work, work_pct);
        cb_reuse_hist.frames = cb_reuse_hist.buffers = cb_reuse_hist.same_buffers = 0;
        cb_reuse_hist.bytes = cb_reuse_hist.same_bytes = 0;
        cb_reuse_hist.work = cb_reuse_hist.same_work = 0;
    }
    cb_reuse_hist.frame = frame;
}

struct CbReuseScope {
    std::unique_lock<std::mutex> lock;
    size_t place = 0, bytes = 0;
    bool valid = false, same = false;
    CbReuseScope(size_t place_, uint64_t frame, const uint8_t* stream) : place(place_) {
        if (!cb_reuse_on()) return;
        // Deferred main replay can call replay_handle concurrently. Serialising the opt-in probe keeps its history
        // coherent; this diagnostic already hashes the complete stream and is not intended for performance runs.
        lock = std::unique_lock(cb_reuse_mu);
        cb_reuse_begin_frame(frame);
        uint64_t hash;
        if (!cb_stream_fingerprint(stream, bytes, hash)) return;
        if (cb_reuse_hist.entries.size() <= place) cb_reuse_hist.entries.resize(place + 1);
        CbReuseEntry& old = cb_reuse_hist.entries[place];
        same = old.frame != UINT64_MAX && old.frame + 1 == frame && old.bytes == bytes && old.hash == hash;
        old = {frame, hash, bytes};
        valid = true;
    }
    ~CbReuseScope() {
        if (!valid) return;
        const int64_t work = place < par_hist.work.size() ? par_hist.work[place] : 0;
        cb_reuse_hist.buffers++;
        cb_reuse_hist.bytes += bytes;
        cb_reuse_hist.work += work;
        if (same) {
            cb_reuse_hist.same_buffers++;
            cb_reuse_hist.same_bytes += bytes;
            cb_reuse_hist.same_work += work;
        }
    }
};

int64_t par_min_work() {
    // (relink, on the port: 500 made the forest's flyover 60.0 fps instead of 15-36 (hs351 / hs352), but the exposure then
    // stepped by 7-8% from frame to frame, the whole picture flickering: 2536 steps in 150 s (hs356) against 0 with 1500 (hs347,
    // scratchpad py/stepdet.py). 1500 until the parallel replay's smaller buffers keep the exposure right)
    // (relink, 10/11 19:30: 1000. With the compute dispatches' buffers captured and the main thread's wait for the frame before
    // (vk_memory.cpp capture_make) the exposure no longer steps with smaller buffers in segments: the player's camera test 2.2 and
    // 1.8 steps a thousand frames at 1000 against 2.3 and 1.8 at 1500 (hs83), and the Kokiri village centre, whose buffers are of
    // 1000-1500 draws, 51.6 fps against 48.9 (hs861 / hs862). 700 and 500 gave no more there: 52.2 and 52.6, hs873 / hs871)
    // (relink, 12/11 20:00: 700. Some views' buffers are of 700-1000 draws and were replayed whole on the submitting thread:
    // the replay then took 13-17 ms a frame and was what held the frame. Link standing, the player's 75 %, 1000 -> 700:
    // Hyrule Castle's arrival view (2210 draws) replay 13.3 -> 9.1 ms, 53.7 -> 58.1 fps (its steady slices 56-57 -> 60);
    // Zora's Fountain (2080 draws) 16.8 -> 13.6 ms, 55.2 -> 57.9; the Market's street (2350 draws) 13.2-14.5 -> 8.6 ms,
    // 57.0 (7 runs) -> 58.9; Kakariko, the Lost Woods' heavy spot and Lake Hylia the same within the noise (58-60).
    // 500 gave no more than 700 anywhere (hs1720-hs1744). Where the game's own threads hold the frame (the Market's square
    // seen from its corner, 3000-3500 draws) nothing changes)
    static const int64_t v = getenv("RX_VK_PARALLEL_MIN") ? std::max(0, atoi(getenv("RX_VK_PARALLEL_MIN"))) : 700;
    return v;
}

/// A command buffer of the submission from h (its start, or where it stopped at a wait): on the replay thread alone
/// (RX_VK_PARALLEL off, a small one, dumps and profiles), or its dry pass there and its segments on the threads.
/// may_stop: up to a wait not met, which it returns (null: the command buffer done)
const uint8_t* replay_handle(VkCommandBuffer& cmd, const uint8_t* h, bool may_stop = false) {
    const int threads = par_threads();
    NvnState& state = *cur_state;
    suspend_at = nullptr;
    // the occlusion queries this command buffer may take (RX_VK_OCC_QUERIES): set before its dry pass's start
    // state is copied, so the workers number theirs within the same limit
    state.occ_limit = occ_room(state) ? state.occ_next + kOccBuffer : 0;
    const uint64_t frame = texture_frame_no();
    if (frame != par_hist.frame) {
        // (relink, diagnostic, the frame's slack map) RX_VK_REPLAY_DELAY_US=<us>: the replaying thread spins that long at
        // a frame's first command buffer, as if the replay were that much longer: the frame time's slope says whether
        // the replay is on the frame's critical path
        static const int64_t replay_delay_ns = getenv("RX_VK_REPLAY_DELAY_US") ? atoll(getenv("RX_VK_REPLAY_DELAY_US")) * 1000 : 0;
        if (replay_delay_ns > 0) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(replay_delay_ns);
            while (std::chrono::steady_clock::now() < until) __builtin_ia32_pause();
        }
        // (relink, 12/11, diagnostic, RX_VK_LOG_CBS=1: every 600 frames, the frame before's command buffers in stream order,
        // by their draws and dispatches; p: big enough for the threads)
        static const bool log_cbs = getenv("RX_VK_LOG_CBS") != nullptr;
        if (log_cbs && frame % 600 == 0 && par_hist.at) {
            char line[900];
            int n = 0;
            int64_t all = 0, par = 0;
            for (size_t i = 0; i < par_hist.at && i < par_hist.work.size(); i++) {
                const int64_t w = par_hist.work[i];
                all += w;
                if (w >= par_min_work()) par += w;
                if (w >= 20 && n < 860) n += snprintf(line + n, sizeof line - n, " %lld%s", (long long)w, w >= par_min_work() ? "p" : "");
            }
            logf("vk: a frame's command buffers (draws + dispatches each, those of 20 and more; p: in segments): %zu buffers, %lld in "
                 "all, %lld in segments:%s", par_hist.at, (long long)all, (long long)par, line);
        }
        par_hist.frame = frame, par_hist.at = 0;
    }
    const size_t place = par_hist.at++;
    if (par_hist.work.size() <= place) par_hist.work.resize(place + 1, 0), par_hist.exposure.resize(place + 1, 0);
    CbReuseScope cb_reuse_scope(place, frame, h);
    // (opt-in, RX_VK_PARALLEL_EXPOSURE_SERIAL=1: it did not stop the flashes at 500 either, hs361)
    static const bool exposure_serial = getenv("RX_VK_PARALLEL_EXPOSURE_SERIAL") != nullptr;
    const bool exposure = exposure_serial && par_hist.exposure[place] && frame - par_hist.exposure[place] < 600;
    const bool big = par_hist.work[place] >= par_min_work() && !exposure;
    if (threads < 2 || !rec_cur || dump_on() || gprof_on() || probe_serial() || !big) {
        const int64_t w0 = serial_work;
        suspend_ok = may_stop;
        replay_saw_exposure = false;
        replay(cmd, state, h);
        suspend_ok = false;
        par_hist.work[place] = serial_work - w0;
        if (replay_saw_exposure) par_hist.exposure[place] = frame;
        return suspend_at;
    }
    // the dry pass: the state at every 64 draws and dispatches, the render conditions, the uniform updates
    const auto t_dry0 = std::chrono::steady_clock::now();
    const NvnState start = state;
    const size_t ub0 = ub_updates.size();
    par_points.clear(), par_conds.clear(), dry_work = 0;
    rmode = Mode::Dry;
    VkCommandBuffer none = cmd;
    suspend_ok = may_stop;
    replay(none, state, h);
    suspend_ok = false;
    rmode = Mode::Serial;
    const uint8_t* const stop = suspend_at;   // (the segments end there)
    const int64_t total = dry_work;
    par_hist.work[place] = total;
    static double dry_ms, seg_ms, segs_n;
    static int64_t timed;
    // (relink, 12/11: where a command buffer's time in segments goes: what is done here before the threads have anything,
    // how long the first takes to start, what they record, the submits, what follows)
    static double setup_ms, wake_ms, rec_sum_ms, rec_max_ms, last_ms, submit_ms, tail_ms;
    const auto t_pre0 = std::chrono::steady_clock::now();
    const auto ms_since = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };
    dry_ms += std::chrono::duration<double, std::milli>(t_pre0 - t_dry0).count();
    // (segments of ~RX_VK_PARALLEL_SEG draws and dispatches (default 160), taken in order by the threads and submitted
    // as each is done with those before it: the GPU starts on the first while the rest are recorded)
    static const int64_t per = getenv("RX_VK_PARALLEL_SEG") ? std::max(32, atoi(getenv("RX_VK_PARALLEL_SEG"))) : 160;
    const int nseg = (int)std::clamp<int64_t>(total / per, 1, par_max_batch());
    std::vector<Segment> seg;
    seg.push_back({h, nullptr, &start, ub0, 0});
    for (int k = 1; k < nseg; k++) {
        const int64_t want = total * k / nseg;
        const ParPoint* at = nullptr;
        for (const ParPoint& q : par_points)
            if (q.work >= want) { at = &q; break; }
        if (!at || at->p == seg.back().p) continue;
        seg.back().end = at->p;
        seg.push_back({at->p, nullptr, &at->s, at->ub, at->cond});
    }
    seg.back().end = stop;
    if (seg.size() == 1) {   // (one segment: here, as the dry pass left the reports and conditions)
        record_segment(cmd, seg[0]);
        return stop;
    }
    if (!par_pool.started) {
        par_pool.started = true;
        for (int i = 0; i < threads; i++) std::thread(par_worker_main).detach();
        logf("vk: parallel replay: big command buffers recorded on %d threads in segments of ~%lld draws and dispatches",
             threads, (long long)per);
    }
    // what came before, to the GPU now (its uploads included); then each segment into a recording of its own (its
    // command buffer and uploads), recorded in order by the threads and submitted in order as they are done
    Recording& r = *rec_cur;
    end_pass(r.cmd);
    full_barrier(r.cmd);
    memory_sync_mirrors_before_segments();   // (in r's uploads, ahead of every segment)
    submit_recording(r, false);
    static uint64_t seq = 0;   // (the segments' order, across submissions: a recording's uploads precede it)
    const uint64_t base = ++seq;
    seq += seg.size();
    memory_rb_segments_begin(base, seg.size());   // (their order in the queue: memory_rb_refresh)
    struct Job {
        Recording* r;
        Segment g;
        uint64_t order;
        int index = 0;
        std::atomic<bool> done{false};
        bool uploads = false;
        int inits = 0;   // (texture_segment_end's)
        std::chrono::steady_clock::time_point t0, t1;   // (when a thread took it, when it was recorded)
    };
    std::vector<std::unique_ptr<Job>> jobs;
    for (size_t k = 0; k < seg.size(); k++) {
        auto j = std::make_unique<Job>();
        j->r = &begin_segment_recording(rec_cur_value);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkResetCommandPool(dev.device, j->r->upload_pool, 0);
        vkBeginCommandBuffer(j->r->upload, &bi);
        j->g = seg[k];
        j->order = base + k;
        j->index = (int)k;
        jobs.push_back(std::move(j));
    }
    std::vector<VkCommandBuffer> inits;   // (each one's init command buffer, begun)
    {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        for (auto& jp : jobs)
            if (jp->r->init && vkResetCommandPool(dev.device, jp->r->init_pool, 0) == VK_SUCCESS &&
                vkBeginCommandBuffer(jp->r->init, &bi) == VK_SUCCESS)
                inits.push_back(jp->r->init);
            else
                break;
    }
    if (inits.size() != jobs.size()) {
        // (one could not be begun: no worker has started, and the segments are not recorded. The whole command buffer is
        // recorded here as one segment, as a short one is, into what follows (the post-part as below): its new images are
        // made in queue order. The segments' recordings go unsubmitted; their slots come round again as unused ones)
        static int told;
        if (told++ < 8) logf("vk: parallel replay: a segment's init command buffer could not be begun: recorded on the replay thread");
        texture_set_segment(++seq);
        Recording& rest = begin_recording(rec_cur_value);
        full_barrier(rest.cmd);
        rec_cur = &rest;
        cmd = rest.cmd;
        rec_parts++;
        Segment whole = seg[0];
        whole.end = stop;
        record_segment(cmd, whole);
        return stop;
    }
    texture_segments_begin(inits.data(), inits.size());
    const auto t_seg0 = std::chrono::steady_clock::now();
    setup_ms += ms_since(t_pre0, t_seg0);
    const int64_t wait0 = par_lock_wait_ns.load(), locks0 = par_locks.load();
    par_active = true;
    std::condition_variable seg_cv;
    std::mutex seg_mu;
    {
        std::lock_guard lk(par_pool.mu);
        for (auto& jp : jobs) {
            Job* j = jp.get();
            par_pool.jobs.push_back([j, &seg_cv, &seg_mu] {
                j->t0 = std::chrono::steady_clock::now();
                texture_set_segment(j->order);
                texture_segment_worker(j->index);
                texture_begin_recording(j->r->upload, j->r->value);
                draw_begin_recording(j->r->slot, j->r->cmd, j->r->value);
                VkCommandBuffer c = j->r->cmd;
                record_segment(c, j->g);
                j->uploads = texture_uploads_recorded();
                j->inits = texture_segment_end(j->index);   // (after its last new image)
                texture_segment_worker(-1);
                vkEndCommandBuffer(j->r->upload);
                gpu_time_end(*j->r);   // (relink: see begin_segment_recording)
                host_read_barrier(c);
                vkEndCommandBuffer(j->r->cmd);
                j->t1 = std::chrono::steady_clock::now();
                {
                    std::lock_guard l(seg_mu);
                    j->done = true;
                }
                seg_cv.notify_all();
            });
            par_pool.pending++;
        }
    }
    par_pool.cv.notify_all();
    bool init_lost = false;
    for (auto& jp : jobs) {   // (in order, each as soon as it is done)
        Job* j = jp.get();
        {
            std::unique_lock l(seg_mu);
            seg_cv.wait(l, [j] { return j->done.load(); });
        }
        if (j->inits < 0) init_lost = true;   // (its init command buffer could not be ended: the replay stops, below)
        if (init_lost) continue;              // (nothing from it on is submitted)
        VkCommandBufferSubmitInfo cb[3]{{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO},
                                        {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
        uint32_t n = 0;
        if (j->inits > 0) cb[n++].commandBuffer = j->r->init;   // (new images made in it or after it: first in the queue)
        if (j->uploads) cb[n++].commandBuffer = j->r->upload;
        cb[n++].commandBuffer = j->r->cmd;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = n;
        si.pCommandBufferInfos = cb;
        const auto ts0 = std::chrono::steady_clock::now();
        std::lock_guard lk(dev.present_mu);
        queue_flush_locked();
        const VkResult res = submit_recording_to_queue(&si, j->r->fence);
        j->r->submitted = res == VK_SUCCESS;
        static std::atomic<int> failures{0};   // (relink: once lost, every segment failed: thousands of lines, issue 21's log)
        if (res != VK_SUCCESS && failures++ < 8)
            logf("vk: segment submit %llu failed (%d)", (unsigned long long)j->r->value, (int)res);
        if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();
        submit_ms += ms_since(ts0, std::chrono::steady_clock::now());
    }
    {
        std::unique_lock lk(par_pool.mu);
        par_pool.done.wait(lk, [] { return par_pool.pending == 0; });
    }
    if (init_lost)   // (every worker done: none is left with a job)
        replay_fatal("a parallel replay segment's init command buffer could not be ended: new images lost their first layout "
                     "change, and the work after it may use them");
    par_active = false;
    texture_segments_begin(nullptr, 0);
    const auto t_seg1 = std::chrono::steady_clock::now();
    seg_ms += std::chrono::duration<double, std::milli>(t_seg1 - t_seg0).count();
    segs_n += (double)seg.size();
    {
        double first = 1e9, last = 0, sum = 0, longest = 0;
        for (const auto& jp : jobs) {
            first = std::min(first, ms_since(t_seg0, jp->t0)), last = std::max(last, ms_since(t_seg0, jp->t1));
            const double d = ms_since(jp->t0, jp->t1);
            sum += d, longest = std::max(longest, d);
        }
        wake_ms += first, last_ms += last, rec_sum_ms += sum, rec_max_ms += longest;
    }
    static double wait_ms, locks_n;
    wait_ms += (par_lock_wait_ns.load() - wait0) / 1e6, locks_n += (double)(par_locks.load() - locks0);
    // what follows, after them all (the uniform updates are written to guest memory at the submission's end)
    texture_set_segment(++seq);
    Recording& nr = begin_recording(rec_cur_value);
    full_barrier(nr.cmd);
    rec_cur = &nr;
    cmd = nr.cmd;
    rec_parts += (int)seg.size() + 1;
    tail_ms += ms_since(t_seg1, std::chrono::steady_clock::now());
    const int profile_interval = par_profile_interval();
    if (++timed % profile_interval == 0) {
        logf("vk: parallel replay, a command buffer: dry pass %.2f ms, segments %.2f ms (%.1f of them), lock taken %.0f "
             "times, waited for %.2f ms (all threads)", dry_ms / profile_interval, seg_ms / profile_interval,
             segs_n / profile_interval, locks_n / profile_interval, wait_ms / profile_interval);
        logf("vk: parallel replay, a command buffer in detail: %.2f ms here before the threads have it, the first segment taken "
             "after %.2f ms, %.2f ms recorded in all (the longest segment %.2f ms), the last done at %.2f ms, the submits %.2f ms, "
             "%.2f ms here after", setup_ms / profile_interval, wake_ms / profile_interval, rec_sum_ms / profile_interval,
             rec_max_ms / profile_interval, last_ms / profile_interval, submit_ms / profile_interval, tail_ms / profile_interval);
        par_lock_profile_report();
        dry_ms = seg_ms = segs_n = wait_ms = locks_n = 0;
        setup_ms = wake_ms = rec_sum_ms = rec_max_ms = last_ms = submit_ms = tail_ms = 0;
    }
    return stop;
}

// ---- the rx_* functions ----

// ---- a benchmark (RX_VK_BENCH=<present>[,<times>], default 50 times): the frame before that present replayed again and
// again, the game held (its next present waits) and the recordings kept (the replayed value the host frees them by
// is held at the frame's start); the replay's CPU time each time, logged. The same frame every time: what a change to
// the replay costs or saves, without the title scenes' differences. ----
std::vector<std::vector<uint64_t>> frame_submits;   // (this frame's submits' handles)
uint64_t frame_first_value = 0;
std::atomic<uint64_t> replayed_hold{0};             // (0: none)

void bench_replay(const std::vector<uint64_t>& handles) {
    const uint64_t value = pushed.load();   // (reached already: no slot waits on it)
    rec_value_now = value;
    ub_first_of_recording = ub_updates.size();
    Recording& first = begin_recording(value);
    memory_begin_submission();
    full_barrier(first.cmd);
    rec_cur = &first, rec_cur_value = value, rec_parts = 0, part_work = 0, part_end_wanted = false, part_end_at_pass = false;
    VkCommandBuffer cmd = first.cmd;
    for (uint64_t h : handles)
        if (h) replay(cmd, *cur_state, reinterpret_cast<const uint8_t*>(h));
    Recording& r = *rec_cur;
    rec_cur = nullptr;
    end_pass(r.cmd);
    flush_ub_updates(r.cmd);
    memory_end_submission(r.cmd);
    full_barrier(r.cmd);
    submit_recording(r, false);
}

void bench_frame(int64_t presents) {
    static int64_t at = -2;
    static int times = 50;
    if (at == -2) {
        at = -1;
        if (const char* e = getenv("RX_VK_BENCH")) {
            at = atoll(e);
            if (const char* c = strchr(e, ',')) times = std::max(1, atoi(c + 1));
        }
    }
    if (at < 0 || presents + 1 != at || frame_submits.empty()) return;
    replayed_hold = std::max<uint64_t>(1, frame_first_value - 1);
    int64_t draws0 = 0, sk = 0, di = 0, pl = 0;
    draw_stats(&draws0, &sk, &di, &pl);
    std::vector<double> ms;
    int64_t prof0[PROF_COUNT];
    prof_full++;   // (every phase timed, not one draw in eight: the A/B differences are small)
    std::memcpy(prof0, prof_ns, sizeof prof0);
    const size_t ub_before = ub_updates.size();
    queue_flush();
    for (int i = 0; i < times; i++) {
        vkDeviceWaitIdle(dev.device);
        for (size_t k = ub_before; k < ub_updates.size(); k++) ub_pages(ub_updates[k], -1);
        ub_updates.resize(ub_before);   // (the last time's uniform updates are written: as if pruned)
        const auto t0 = std::chrono::steady_clock::now();
        for (const auto& h : frame_submits) bench_replay(h);
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    vkDeviceWaitIdle(dev.device);
    prof_full--;
    int64_t draws1 = 0;
    draw_stats(&draws1, &sk, &di, &pl);
    replayed_hold = 0;
    std::vector<double> sorted = ms;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (double v : ms) sum += v;
    logf("vk: bench: the frame before present %lld (%zu submits, %lld draws) replayed %d times: median %.2f ms, min %.2f, "
         "mean %.2f, max %.2f", (long long)at, frame_submits.size(), (long long)((draws1 - draws0) / times), times,
         sorted[sorted.size() / 2], sorted.front(), sum / times, sorted.back());
    static const char* names[PROF_COUNT] = {"submit", "present", "draw", "descriptors", "texture lookups", "uploads",
                                            "pipelines", "programs", "commands", "dispatch", "memory sync",
                                            "queue submit", "slot wait"};
    char line[600];
    int n = snprintf(line, sizeof line, "vk: bench: a replay's time (ms):");
    for (int i = 2; i < PROF_COUNT; i++)
        n += snprintf(line + n, sizeof line - n, " %s %.2f%s", names[i], (prof_ns[i] - prof0[i]) / (double)times / 1e6,
                      i + 1 < PROF_COUNT ? "," : "");
    logf("%s", line);
}

/// A slow submit (over 15 ms): what took its time, logged (80 of them, RX_VK_SLOW_LOG=<n>). The stalls in it are exact (PROF, PROF_EXACT); the
/// per-draw phases' cheap part is sampled, one draw in eight (PROF_HOT): an estimate, exact with RX_VK_PROF_ALL=1
struct SlowWatch {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    int64_t prof0[PROF_COUNT];
    const char* what;
    explicit SlowWatch(const char* w) : what(w) { std::memcpy(prof0, prof_ns, sizeof prof0); }
    ~SlowWatch() {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        static int logged;
        static const int most = getenv("RX_VK_SLOW_LOG") ? atoi(getenv("RX_VK_SLOW_LOG")) : 80;   // (a diagnosis wants them all)
        if (ms < 15.0 || logged >= most || presents_now < 600) return;   // (after the first load)
        logged++;
        static const char* names[PROF_COUNT] = {"submit", "present", "draw", "descriptors", "texture lookups",
                                                "uploads", "pipelines", "programs", "commands", "dispatch",
                                                "memory sync", "queue submit", "slot wait"};
        char line[600];
        int k = snprintf(line, sizeof line, "vk: slow %s: %.1f ms:", what, ms);
        for (int i = 2; i < PROF_COUNT; i++) {
            const double d = (prof_ns[i] - prof0[i]) / 1e6;
            if (d >= 1.0) k += snprintf(line + k, sizeof line - k, " %s %.1f", names[i], d);
        }
        logf("%s", line);
    }
};

/// The memory work before a submission's recording: the pools mapped, its capture taken, the other writes collected
/// (replay_mu held). In the order of the submits: one behind its queue's stopped one (submit_job) has it done as it comes.
void submit_memory_work(uint64_t value) {
    PROF(PROF_MEMSYNC);
    const auto m0 = std::chrono::steady_clock::now();
    memory_sync();
    // (the capture takes only the mirrored pools' pages, the collection the rest: skipping it whenever a capture was
    // taken, which with the replay thread is at every submit, left every other CPU write uncollected. Textures never
    // saw them: MK World's font cache kept its first glyphs (the menus lost letters), CPU-streamed terrain went stale)
    const auto m1 = std::chrono::steady_clock::now();
    memory_take_capture(value, completed());
    const auto m2 = std::chrono::steady_clock::now();
    memory_collect_written();
    const auto m3 = std::chrono::steady_clock::now();
    {   // (every 600 submits: what the memory work before a submit's recording cost)
        static double a, b, c;
        static int64_t k;
        a += std::chrono::duration<double, std::milli>(m1 - m0).count();
        b += std::chrono::duration<double, std::milli>(m2 - m1).count();
        c += std::chrono::duration<double, std::milli>(m3 - m2).count();
        if (++k % 600 == 0) {
            logf("vk: a submit's memory work (ms): maps %.2f, capture taken %.2f, writes collected %.2f", a / 600, b / 600, c / 600);
            a = b = c = 0;
        }
    }
}

// ---- the game's queues ordered by their events (RX_VK_EVENT_WAITS=0: every submit in the order it came, as before) ----
// MK World's two worker queues pass stages back and forth with events: a command buffer waits (nvnCommandBufferWaitEvent)
// for the other queue's to reach a stage, several times a frame, and the two are submitted one after the other.
// Replayed one after the other on the one Vulkan queue, the first went past waits for work the second had not done
// yet: what that work writes was read before it was written (55% of the waits). Now a submission is replayed as it
// comes as far as its waits allow, and what it recorded goes to the GPU; at a wait not met it stops, and its queue's
// later submits wait behind it (their memory work done in turn). Once another queue's work has signalled the event
// it goes on from there, as on the console, where it would have waited on the GPU. A present, a released texture or
// program, a wait from another thread for the replay, or RX_VK_HOLD_MS (default 3) with one stopped, and the stopped
// ones go on as their waits allow, the oldest past its wait whenever all of them wait. The timeline is signalled as
// far as no older submission is unfinished. (Holding a whole submission until the other queue's came, as this did
// first, had the registrations made meanwhile reach its draws before it: the menus' scenes in rectangles of fog.)
struct LaterSubmit {
    std::vector<uint64_t> handles;
    uint64_t value = 0;
};
struct QueueRun {   // (a queue stopped at a wait)
    bool waiting = false;
    std::vector<uint64_t> handles;   // (the submission it stopped in)
    int cb = 0;                      // (its command buffer, and the wait there)
    const uint8_t* p = nullptr;
    uint64_t value = 0;
    std::deque<LaterSubmit> later;   // (its queue's submits since)
    bool blocked() const { return waiting || !later.empty(); }
    uint64_t oldest() const { return waiting ? value : later.front().value; }
};
std::unordered_map<uint64_t, QueueRun> qruns;
std::atomic<int> blocked_n{0}, drain_waiters{0};    // (queues stopped, for the other threads; those in wait_queue_empty)
std::chrono::steady_clock::time_point blocked_since;
uint64_t done_max = 0, signaled = 0;                // (the newest value recorded whole; the timeline's last signal)
int64_t st_stops, st_resumed, st_forced_waits, st_forced[4], st_resume_captures;   // (made to go by: presents, releases, waits, time)
double st_stopped_max_ms;
bool event_waits_on() {
    static const bool v = !getenv("RX_VK_EVENT_WAITS") || atoi(getenv("RX_VK_EVENT_WAITS")) != 0;
    return v;
}
int hold_ms() {
    // (50: with the replay caught up, the worker queue's submission came up to 16 ms before the one that lets it on;
    // at 3 ms it went past its waits ~80 times a race. The game never waits for it before that submit)
    static const int v = getenv("RX_VK_HOLD_MS") ? std::max(0, atoi(getenv("RX_VK_HOLD_MS"))) : 50;
    return v;
}
const uint8_t* op_next(const uint8_t* p) {
    nvn_op_hdr h;
    std::memcpy(&h, p, sizeof h);
    return p + h.size;
}
nvn_p_wait_event wait_at(const uint8_t* p) {   // (p: a wait op)
    nvn_op_hdr h;
    std::memcpy(&h, p, sizeof h);
    return payload<nvn_p_wait_event>(p + 8, h.size - 8);
}
bool wait_met_at(const uint8_t* p) {
    const nvn_p_wait_event w = wait_at(p);
    ev_cpu_apply();
    return event_wait_met(event_value_in(ev_values, w.gpu), w.mode, w.value);
}
uint64_t oldest_unfinished() {
    uint64_t m = UINT64_MAX;
    for (const auto& [queue, q] : qruns)
        if (q.blocked()) m = std::min(m, q.oldest());
    return m;
}
// ---- (from PR 430, YunaraDebugs) Releases while queues are stopped: kept until the stopped work has gone on, instead of making it
// go at once (drain 1). Made to go early, a queue's work ran before the work it waits for, and about every 13th frame in Kokiri a
// pass read what was not there yet: the ground fog thinner for that frame, the light dimmed. The stopped work runs as before, at
// its wait, a present or hold_ms; the release follows it. RX_VK_RELEASE_DRAIN=1: as before ----
void do_texture_released(const nvn_tex* t);
void do_program_released(const nvn_prog* p);
std::mutex held_mu;   // (its own: sync_order_mu is held while whole submissions replay, and every release waited for them)
std::vector<nvn_tex> held_tex_releases;    // (held_mu)
std::vector<nvn_prog> held_prog_releases;  // (held_mu)
std::atomic<int64_t> st_held_releases{0};
bool hold_releases() {
    static const bool v = !getenv("RX_VK_RELEASE_DRAIN") || atoi(getenv("RX_VK_RELEASE_DRAIN")) == 0;
    return v;
}
void update_blocked() {
    int n = 0;
    for (const auto& [queue, q] : qruns) n += q.blocked();
    if (n && !blocked_n.load()) blocked_since = std::chrono::steady_clock::now();
    blocked_n = n;
    if (!n) {   // (the stopped work has gone on: its releases now)
        std::vector<nvn_tex> ts;
        std::vector<nvn_prog> ps;
        {
            std::lock_guard hl(held_mu);
            ts.swap(held_tex_releases);
            ps.swap(held_prog_releases);
        }
        for (const nvn_tex& t : ts) do_texture_released(&t);
        for (const nvn_prog& p : ps) do_program_released(&p);
    }
}
void log_order_stats() {
    logf("vk: queues ordered by their events: %lld submissions stopped at a wait, %lld went on once it was reached, %lld "
         "waits gone past; made to go by presents %lld, releases %lld, waits for the replay %lld, %d ms %lld (stopped "
         "%.2f ms at most); waits met %lld, not met %lld; captures at a CPU event's wait %lld", (long long)st_stops, (long long)st_resumed,
         (long long)st_forced_waits, (long long)st_forced[0], (long long)st_forced[1], (long long)st_forced[2], hold_ms(),
         (long long)st_forced[3], st_stopped_max_ms, (long long)st_waits_met, (long long)st_waits_unmet,
         (long long)st_resume_captures);
}

// ---- a burst: the pieces replayed one after the other with no memory work between them (a submit's job: its own
// piece and those of the stopped queues it lets on, then theirs again: MK World's two queues pass five or six stages
// back and forth a frame) go into one recording. Each piece had its own, and its memory sync, write-backs and submit:
// ~8 a frame. The burst's recording is tagged with the newest value among them (what is used in it is kept until
// that one is done; the timeline is signalled at its end as far as allowed, as for any). ----
bool burst_open = false;
uint64_t burst_value = 0;
void burst_begin(uint64_t value) {
    burst_open = event_waits_on() && !dump_on();
    burst_value = value;
    for (const auto& [queue, q] : qruns) {
        if (q.waiting) burst_value = std::max(burst_value, q.value);
        if (!q.later.empty()) burst_value = std::max(burst_value, q.later.back().value);
    }
}
void finish_recording(uint64_t value);
void burst_end() {
    if (!burst_open) return;
    burst_open = false;
    std::lock_guard lk(replay_mu);
    if (rec_cur) finish_recording(burst_value);
}

/// The recording being made: ended and submitted, the timeline signalled as far as no older submission is unfinished
void finish_recording(uint64_t value) {
    (void)value;
    Recording& r = *rec_cur;
    rec_cur = nullptr;
    end_pass(r.cmd);
    flush_ub_updates(r.cmd);
    memory_end_submission(r.cmd);
    full_barrier(r.cmd, "barrier (recording end)");
    const uint64_t oldest = oldest_unfinished();
    const uint64_t at = oldest == UINT64_MAX ? done_max : std::min(done_max, oldest - 1);
    const bool signal = at > signaled;
    if (signal) signaled = at;
    submit_recording(r, signal, at);
}

/// A submission's command buffers from command buffer cb (op p; null: its start) on, into recordings of its own,
/// submitted: true when it finished; false when it stopped at a wait not met (may_stop), its place kept in qruns.
/// memory_work: its memory work first (else done as it came)
bool run_submit(const uint64_t* handles, int n, uint64_t value, uint64_t queue, bool memory_work, int cb = 0,
                const uint8_t* p = nullptr, bool may_stop = false) {
    std::lock_guard lk(replay_mu);
    SlowWatch slow("submit");
    PROF(PROF_SUBMIT);
    if (memory_work) {
        if (frame_submits.empty()) frame_first_value = value;
        frame_submits.emplace_back(handles, handles + std::max(n, 0));
        submit_memory_work(value);
    }
    if (burst_open && rec_cur) {   // (the burst's recording goes on: what the piece before did, done first)
        end_pass(rec_cur->cmd);
        full_barrier(rec_cur->cmd, "barrier (a burst's next submit start)");
        ub_gen++;   // direct guest ranges may have been rewritten between the burst's guest submits
        use_queue_state(queue);
    } else {
        const uint64_t tag = burst_open ? std::max(burst_value, value) : value;
        use_queue_state(queue);
        ub_prune(completed());
        rec_value_now = tag;
        ub_first_of_recording = ub_updates.size();
        Recording& first = begin_recording(tag);
        texture_defrag_step();   // (relink, RX_VK_DEFRAG: nothing recorded yet)
        memory_begin_submission();
        full_barrier(first.cmd, "barrier (recording start)");
        rec_cur = &first, rec_cur_value = tag, rec_parts = 0, part_work = 0, part_end_wanted = false, part_end_at_pass = false;
    }
    VkCommandBuffer cmd = rec_cur->cmd;
    const uint8_t* stop = nullptr;
    for (; cb < n; cb++, p = nullptr) {
        if (!handles[cb]) continue;
        stop = replay_handle(cmd, p ? p : reinterpret_cast<const uint8_t*>(handles[cb]), may_stop);
        if (stop) break;
    }
    if (stop) {
        QueueRun& q = qruns[queue];
        q.waiting = true;
        q.handles.assign(handles, handles + n);
        q.cb = cb, q.p = stop, q.value = value;
        if (st_stops++ < 12) {
            const nvn_p_wait_event w = wait_at(stop);
            logf("vk: submission %llu (queue %#llx) stopped at command buffer %d's wait for event %#llx %s %u (has %u)",
                 (unsigned long long)value, (unsigned long long)queue, cb, (unsigned long long)w.gpu,
                 w.mode == 0 ? "==" : ">=", w.value, event_value_in(ev_values, w.gpu));
        }
        if (st_stops % 6000 == 0) log_order_stats();
    } else {
        done_max = std::max(done_max, value);
        rec_open_values.push_back(value);
    }
    if (!burst_open) finish_recording(value);   // (a burst's: at its end)
    if (stop) return false;
    if (pushed.load() < value) pushed = value;
    st_submits++;
    if (!burst_open && dump_pending()) wait_value(value), dump_write();
    return true;
}
void do_submit(const uint64_t* handles, int n) {   // (RX_VK_ASYNC=0: on the submitting thread, in its order)
    run_submit(handles, n, ++q_values, 0, true);
}

/// A stopped queue on (forced: past the wait it stopped at), then its later submits, as far as their waits allow
void resume_queue(uint64_t queue, bool forced) {
    QueueRun& q = qruns[queue];
    for (;;) {
        if (q.waiting) {
            // (relink) a wait for an event the CPU signals, met: the game wrote what this work reads after it submitted it,
            // up to the signal (OoT's presentation queue waits for its frame's data this way, 1 frame in 12 here). The
            // console's GPU reads memory after its wait; the capture taken at the submit had the frame before's: the fog and
            // exposure of the frame before, for a frame. A capture now, for what follows the wait. RX_VK_RESUME_CAPTURE=0: none
            static const bool resume_capture = !getenv("RX_VK_RESUME_CAPTURE") || atoi(getenv("RX_VK_RESUME_CAPTURE")) != 0;
            bool cpu_event = false;
            if (resume_capture && !forced) {
                std::lock_guard ek(ev_cpu_mu);
                cpu_event = cpu_events.count(wait_at(q.p).gpu) != 0;
            }
            if (cpu_event) {
                std::lock_guard lk(replay_mu);
                if (rec_cur) finish_recording(burst_open ? burst_value : q.value);   // (its mirrors synced again after)
                memory_capture_now(q.value, completed());
                st_resume_captures++;
            }
            q.waiting = false;
            std::vector<uint64_t> handles = std::move(q.handles);
            q.handles.clear();
            const uint8_t* from = forced ? op_next(q.p) : q.p;
            (forced ? st_forced_waits : st_resumed)++;
            if (!run_submit(handles.data(), (int)handles.size(), q.value, queue, false, q.cb, from, true)) return;
            continue;
        }
        if (q.later.empty()) return;
        LaterSubmit s = std::move(q.later.front());
        q.later.pop_front();
        if (!run_submit(s.handles.data(), (int)s.handles.size(), s.value, queue, false, 0, nullptr, true)) return;
    }
}
/// The stopped queues whose events are reached go on, until none can
void schedule() {
    for (bool moved = true; moved;) {
        moved = false;
        for (auto& [queue, q] : qruns)
            if (q.waiting && wait_met_at(q.p)) {
                resume_queue(queue, false);
                moved = true;
            }
    }
}
/// Every stopped queue on now (why: an index of st_forced): in turn as their waits allow; when all of them wait, the
/// oldest past its wait
void drain(int why) {
    if (oldest_unfinished() == UINT64_MAX) return;
    st_forced[why]++;
    st_stopped_max_ms = std::max(st_stopped_max_ms,
                                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - blocked_since).count());
    burst_begin(0);
    for (;;) {
        schedule();
        uint64_t best = UINT64_MAX, bq = 0;
        for (const auto& [queue, q] : qruns)
            if (q.blocked() && q.oldest() < best) best = q.oldest(), bq = queue;
        if (best == UINT64_MAX) break;
        resume_queue(bq, qruns[bq].waiting);
    }
    burst_end();
    update_blocked();
}

// ---- (relink) the same on the submitting thread, the default. do_submit replayed each queue's submission as it came and went
// past every wait: 2 of 3 were not met. A lit pass waiting for another queue's work that had not been submitted yet read what
// that work makes before it was made, and for a frame lit surfaces came out black (a race with the game's threads: 3-9% of
// frames with frame generation off, less the less they overlapped). The stopped work goes on from whichever thread's submit or
// signal lets it, or a present, a wait for it, or hold_ms (sync_watch: nothing else may come while the game polls).
// RX_VK_SYNC_WAITS=0: as before ----
bool async_on();
/// RX_VK_PER_QUEUE_FENCES=0: a fence waits for every queue's work up to it, stopped work forced on, as before
bool per_queue_fences_off() {
    static const bool v = getenv("RX_VK_PER_QUEUE_FENCES") && atoi(getenv("RX_VK_PER_QUEUE_FENCES")) == 0;
    return v;
}
std::mutex sync_order_mu;   // (before replay_mu, always; all of the order's state: qruns, burst_*)
bool sync_waits_on() {
    static const bool v = !getenv("RX_VK_SYNC_WAITS") || atoi(getenv("RX_VK_SYNC_WAITS")) != 0;
    return v && event_waits_on() && !async_on() && !dump_on();
}
bool defer_main_replay_on() {
    static const bool v = getenv("RX_VK_DEFER_MAIN_REPLAY") && atoi(getenv("RX_VK_DEFER_MAIN_REPLAY")) != 0;
    return v;
}
void drain_deferred_submits(uint64_t up_to_value = UINT64_MAX);
bool defer_behind();
void sync_drain(int why) {
    if (defer_main_replay_on()) drain_deferred_submits();
    if (!blocked_n.load()) return;
    std::lock_guard lk(sync_order_mu);
    drain(why);
    update_blocked();
}
/// (relink) The stopped queues whose waits are met go on; none is forced past its wait
void sync_settle() {
    if (defer_main_replay_on()) drain_deferred_submits();
    if (!blocked_n.load()) return;
    std::lock_guard lk(sync_order_mu);
    burst_begin(0);
    schedule();
    burst_end();
    update_blocked();
}
void sync_watch() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk order");
    for (;;) {
        Sleep(1);
        if (!blocked_n.load()) continue;
        std::unique_lock lk(sync_order_mu, std::try_to_lock);
        if (!lk) continue;
        burst_begin(0);   // (a signal from the CPU the thread that made it could not act on)
        schedule();
        burst_end();
        update_blocked();
        const double held = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - blocked_since).count();
        if (blocked_n.load() && held > hold_ms()) {
            drain(3);
            update_blocked();
        }
    }
}

/// A submit on the replay thread: replayed as far as its waits allow, or (its queue stopped) after its queue's
void submit_job(std::vector<uint64_t>& handles, uint64_t value, uint64_t queue) {
    const bool may_stop = event_waits_on() && !dump_on();
    if (!may_stop) drain(2);
    auto it = qruns.find(queue);
    if (it != qruns.end() && it->second.blocked()) {   // (its memory work now, in the order of the submits)
        std::lock_guard lk(replay_mu);
        if (frame_submits.empty()) frame_first_value = value;
        frame_submits.emplace_back(handles);
        submit_memory_work(value);
        it->second.later.push_back({std::move(handles), value});
        return;
    }
    if (may_stop) burst_begin(value);   // (its piece and what it lets on: one recording)
    run_submit(handles.data(), (int)handles.size(), value, queue, true, 0, nullptr, may_stop);
    schedule();   // (what it signalled may let the stopped ones on)
    burst_end();
}
uint64_t get_replayed() {
    queue_flush_poll();
    const uint64_t hold = replayed_hold.load();
    return hold ? std::min(hold, completed()) : completed();
}
/// (relink) Waits for the recording submission value f (or the recording of value f) was finished in, on the recordings'
/// timeline: true when that recording is known (the result in *ok), false when it is not (f not finished yet)
} // namespace
uint64_t vk_rec_completed() {
    uint64_t v = 0;
    if (rec_timeline) vkGetSemaphoreCounterValue(dev.device, rec_timeline, &v);
    return v;
}
// (relink, 0.7.9.3, issue 79) The stall watch. A GPU that stops was noticed by whichever thread waited for it with a time
// limit: the game's thread, at each frame's first submit. With fast sync that thread no longer waits there, the waits left
// have no limit (a fence, the swapchain's image), and a hung card gave a frozen picture and a log that says nothing: an RX
// 6800 XT on RADV under 0.7.9.2, where 0.7.8 and RX_VK_FAST_SYNC=0 name the draws that hung. A thread of its own now looks
// twice a second: recordings handed to the driver, none finished for RX_VK_STALL_REPORT_MS (2000) or the device lost, and
// it writes the same report those waits wrote (once a run, as theirs). It asks the driver for a counter and nothing else:
// no lock of ours, so it runs whatever the other threads are stuck in. RX_VK_STALL_WATCH=0: off.
// RX_VK_STALL_WATCH_TEST=<n> (a test): the stall report made at its n-th look, as if nothing had finished since
namespace {
void stall_watch_start() {
    static std::atomic<bool> started{false};
    if (started.load(std::memory_order_relaxed) || started.exchange(true)) return;
    static const bool on = !getenv("RX_VK_STALL_WATCH") || atoi(getenv("RX_VK_STALL_WATCH")) != 0;
    static const int64_t stall_ms = getenv("RX_VK_STALL_REPORT_MS") ? atoll(getenv("RX_VK_STALL_REPORT_MS")) : 2000;
    if (!on || stall_ms <= 0 || !rec_timeline) return;
    logf("vk: stall watch on: a card that stops is reported after %lld ms with work sent and none finished "
         "(RX_VK_STALL_WATCH=0: off)", (long long)stall_ms);
    std::thread([] {
        SetThreadDescription(GetCurrentThread(), L"mkw_vk stall watch");
        static const int test_at = getenv("RX_VK_STALL_WATCH_TEST") ? atoi(getenv("RX_VK_STALL_WATCH_TEST")) : 0;
        uint64_t last_done = UINT64_MAX;
        int64_t since = 0;
        for (int looks = 1;; looks++) {
            Sleep(500);
            // (lost, and seen by a thread that may not have said so: the report is made once whoever asks)
            if (device_was_lost()) return checkpoints_report();
            const uint64_t sent = rec_sent_pub.load(std::memory_order_relaxed);
            uint64_t done = 0;
            const VkResult r = vkGetSemaphoreCounterValue(dev.device, rec_timeline, &done);
            if (test_at > 0 && looks == test_at) {
                logf("vk: the stall watch's report, asked for by RX_VK_STALL_WATCH_TEST (look %d)", looks);
                gpu_stall_report(0.0, done, sent);
                return;
            }
            if (r == VK_ERROR_DEVICE_LOST) {
                logf("vk: the stall watch finds the device lost (recordings sent %llu, finished %llu)", (unsigned long long)sent,
                     (unsigned long long)done);
                checkpoints_report();
                return;
            }
            const int64_t now = tl_now_us() / 1000;
            if (r != VK_SUCCESS || done != last_done || done >= sent) {
                last_done = done, since = now;
                continue;
            }
            if (now - since >= stall_ms) {
                gpu_stall_report((now - since) / 1000.0, done, sent);
                return;   // (once a run)
            }
        }
    }).detach();
}
}  // namespace
bool vk_rec_wait(uint64_t seq, uint32_t ms) {
    if (!rec_timeline || vk_rec_completed() >= seq) return true;
    queue_flush_for(FR_VALUE);
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &rec_timeline;
    wi.pValues = &seq;
    const VkResult r = vkWaitSemaphores(dev.device, &wi, (uint64_t)ms * 1000000ull);
    if (r == VK_SUCCESS) return true;
    // (relink, 0.7.9.3, issue 79) With fast sync this is the wait the game's thread makes, and it said nothing of how it
    // ended: a GPU that hung under 0.7.9.2 (an RX 6800 XT on RADV, two runs) left no "THE GRAPHICS CARD STOPPED" and no report
    // of the work that stopped, where 0.7.8 and RX_VK_FAST_SYNC=0 gave both (vk_timeline_wait's). A lost device is reported
    // from here too, and a wait that gives up counts toward the stall report: nothing finished for RX_VK_STALL_REPORT_MS
    if (r == VK_ERROR_DEVICE_LOST) {
        checkpoints_report();
        return false;
    }
    {
        static std::mutex stall_mu;
        static uint64_t stall_value = UINT64_MAX;
        static int64_t stall_since = 0;
        static const int64_t stall_ms = getenv("RX_VK_STALL_REPORT_MS") ? atoll(getenv("RX_VK_STALL_REPORT_MS")) : 2000;
        const uint64_t done = vk_rec_completed();
        const int64_t now = tl_now_us() / 1000;
        bool report = false;
        int64_t for_ms = 0;
        {
            std::lock_guard lk(stall_mu);
            if (done != stall_value) stall_value = done, stall_since = now - (int64_t)ms;
            for_ms = now - stall_since;
            report = stall_ms > 0 && for_ms >= stall_ms;
        }
        if (report) gpu_stall_report(for_ms / 1000.0, done, seq);
    }
    return false;
}
namespace {
bool wait_recorded(uint64_t f, uint64_t timeout_ns, int* ok) {
    if (!rec_timeline || per_queue_fences_off()) return false;
    uint64_t seq = 0;
    {
        std::lock_guard mk(rec_map_mu);
        auto it = value_rec.find(f);
        if (it == value_rec.end()) return false;
        seq = it->second;
    }
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &rec_timeline;
    wi.pValues = &seq;
    *ok = vkWaitSemaphores(dev.device, &wi, timeout_ns) == VK_SUCCESS;
    return true;
}
uint64_t fence();
/// (relink) A fence of one queue (nvnQueueFenceSync): the value of that queue's last submission
uint64_t fence_q(uint64_t queue) {
    if (async_on() || !sync_waits_on() || per_queue_fences_off() || !queue) return fence();
    std::lock_guard lk(sync_order_mu);
    std::lock_guard qk(q_map_mu);
    auto it = q_last.find(queue);
    return it != q_last.end() ? it->second : fence();
}
int wait(uint64_t f, uint64_t timeout_ns) {
    if (completed() >= f) return 1;
    if (!async_on() && sync_waits_on() && defer_main_replay_on()) drain_deferred_submits(f);
    queue_flush_for(FR_WAIT);
    // (relink) a fence of one queue whose work up to it is recorded whole (none of it stopped): that work, not the other
    // queues' stopped work the timeline above waits for (which a wait for it forced past its waits after RX_VK_WAIT_HOLD_US)
    if (!async_on() && sync_waits_on() && !per_queue_fences_off()) {
        bool mine = false;
        {
            std::lock_guard lk(sync_order_mu);
            uint64_t qid = 0;
            bool have_q = false;
            {
                std::lock_guard qk(q_map_mu);
                auto it = value_queue.find(f);
                if (it != value_queue.end()) qid = it->second, have_q = true;
            }
            if (have_q) {
                auto q = qruns.find(qid);
                mine = q == qruns.end() || !q->second.blocked() || q->second.oldest() > f;
            }
        }
        int ok = 0;
        if (mine && wait_recorded(f, timeout_ns, &ok)) return ok;
    }
    // (a wait that needs stopped work: another queue's submit usually lets that on in a moment. Forced at once, as the main thread
    // waits ~15 times a second, 69000 waits went past in five minutes, and each one that mattered was a black frame.
    // RX_VK_WAIT_HOLD_US: how long the waiter gives it. A wait for older work than the stopped ones needs nothing of them)
    if (timeout_ns && !async_on() && blocked_n.load()) {
        static const int64_t hold_ns = (getenv("RX_VK_WAIT_HOLD_US") ? atoll(getenv("RX_VK_WAIT_HOLD_US")) : 3000) * 1000;
        const auto t0 = std::chrono::steady_clock::now();
        for (;;) {
            queue_flush_for(FR_WAIT);
            if (completed() >= f) return 1;
            bool needs;
            {
                std::lock_guard lk(sync_order_mu);
                needs = oldest_unfinished() <= f;
            }
            if (!needs) break;
            const int64_t waited = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            if ((uint64_t)waited >= timeout_ns) break;   // (sync_watch's, past hold_ms)
            if (waited >= hold_ns) {
                sync_drain(2);
                break;
            }
            std::this_thread::yield();
        }
    }
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &f;
    queue_flush_for(FR_WAIT);
    const VkResult res = vkWaitSemaphores(dev.device, &wi, timeout_ns);
    static int logged;
    if (res != VK_SUCCESS && timeout_ns > 1000000000ull && logged++ < 8)
        logf("vk: wait for fence %llu (done %llu, pushed %llu): %d", (unsigned long long)f,
             (unsigned long long)completed(), (unsigned long long)pushed.load(), (int)res);
    if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();
    return res == VK_SUCCESS;
}
void wait_queue_empty();
bool replay_behind();
void finish() {
    wait_queue_empty();
    wait_value(pushed.load());
}
void wait_writebacks_reading(const void*, uint64_t) {}   // (nothing to write back: the GPU writes guest memory)
/// (host: the CPU is about to read [gpu, gpu + size), nvnMemoryPoolInvalidateMappedRange / nvnBufferInvalidateMappedRange)
/// RX_VK_LOG_INVALIDATE=1: the ranges, 400 lines, and the textures the GPU wrote there (their texels are not in memory)
// ---- live textures' storage, by 4 KB page (as the host made and finalized them, ahead of the replay) ----
// For invalidate: the CPU reads a range back; texels the GPU wrote into a texture there are not in memory until a
// write-back, and a texture the replay has not listed yet (it runs behind) needs it to catch up first. Ranges no live
// texture's storage touches hold buffers only, which the submissions write back themselves: no catch-up for them.
// (Counts per page: storage shared by several textures; two levels, chunks of 1M pages made when first touched.)
constexpr uint64_t kTexPageChunk = 1u << 20;
std::unique_ptr<std::atomic<uint16_t>[]> tex_pages[(1ull << 39 >> 12) / kTexPageChunk];
std::mutex tex_pages_mu;
void tex_pages_add(const nvn_tex* t, int d) {
    if (!t || !t->gpu || t->gpu >= (1ull << 39) || !t->L.size) return;   // (the guest window: virtual pools are not read)
    const uint64_t p0 = t->gpu >> 12, p1 = std::min((t->gpu + t->L.size - 1) >> 12, uint64_t((1ull << 39 >> 12) - 1));
    for (uint64_t p = p0; p <= p1; p++) {
        auto& c = tex_pages[p / kTexPageChunk];
        if (!c) {
            std::lock_guard lk(tex_pages_mu);
            if (!c) {
                auto n = std::make_unique<std::atomic<uint16_t>[]>(kTexPageChunk);
                for (uint64_t i = 0; i < kTexPageChunk; i++) n[i].store(0, std::memory_order_relaxed);
                c = std::move(n);
            }
        }
        std::atomic<uint16_t>& v = c[p % kTexPageChunk];
        if (d > 0) v.fetch_add(1, std::memory_order_relaxed);
        else if (v.load(std::memory_order_relaxed)) v.fetch_sub(1, std::memory_order_relaxed);
    }
}
bool tex_pages_any(uint64_t gpu, uint64_t size) {
    if (gpu >= (1ull << 39)) return true;   // (not tracked: as before)
    const uint64_t p0 = gpu >> 12, p1 = std::min((gpu + size - 1) >> 12, uint64_t((1ull << 39 >> 12) - 1));
    for (uint64_t p = p0; p <= p1; p++) {
        const auto& c = tex_pages[p / kTexPageChunk];
        if (!c) { p = (p / kTexPageChunk + 1) * kTexPageChunk - 1; continue; }
        if (c[p % kTexPageChunk].load(std::memory_order_relaxed)) return true;
    }
    return false;
}
void texture_created_of(const nvn_tex* t) { tex_pages_add(t, +1); }
uint64_t fence();
void invalidate(uint64_t gpu, uint64_t size) {
    static const bool log_inv = getenv("RX_VK_LOG_INVALIDATE") != nullptr;
    static std::atomic<int> logged{0};
    if (log_inv && logged++ < 400) {
        std::string hits;
        {
            std::lock_guard lk(replay_mu);
            texture_describe_written(gpu, size, hits);
        }
        logf("vk: invalidate %#llx +%#llx:%s", (unsigned long long)gpu, (unsigned long long)size,
             hits.empty() ? " no texture the GPU wrote" : hits.c_str());
    }
    {   // (EvilBoyce, diagnostics) RX_VK_LOG_READBACK=<present>: from that present on, 300 invalidates with the fence handed
        // out, the GPU's completed value, whether the replay is behind, and the first words the CPU is about to read
        static const int64_t from = getenv("RX_VK_LOG_READBACK") ? atoll(getenv("RX_VK_LOG_READBACK")) : -1;
        static std::atomic<int> n{0};
        if (from >= 0 && presents_now >= from && n++ < 300) {
            uint32_t w[8]{};
            host->gpu_read(gpu, w, sizeof w);
            logf("vk: readback %lld %#llx +%#llx: fence %llu done %llu behind %d | %08x %08x %08x %08x %08x %08x %08x %08x",
                 (long long)presents_now, (unsigned long long)gpu, (unsigned long long)size, (unsigned long long)fence(),
                 (unsigned long long)completed(), (int)replay_behind(), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
    }
    // (EvilBoyce) GPU results in buffers: the CPU reads them once the submission that writes them back is done. The game
    // reads them when its own pacing says the GPU has finished that frame, which on the console's coherent memory means the
    // values are there; here they reach guest memory only with the write-back at the end of the submission that the replay
    // may not have recorded or the GPU not finished yet. OoT reads its exposure meter (a sum the GPU adds to each frame and
    // the CPU reads and sets to 0) this way: it read 0 one frame, then the old sum came back over the CPU's 0 and the next
    // frame added to it (2x): the exposure stepped 0.2 EV up and down several times a second (the white flashes).
    // RX_VK_NO_READBACK_WAIT=1: as before
    // (relink, 10/11 08:00) That wait is opt-in here (it holds the game's thread until the GPU is done with the frame before:
    // 59.0 -> 47.5 frames a second in the village's centre with the game kept one frame ahead, hs540 / hs541), and without it the
    // exposure moved in steps while the camera turned: the picture's brightness held for two or three frames, then jumped ~8 %
    // (9 to 11 frames in a thousand standing 1.5 levels and more off their neighbours, hs51 base; 1.8 with the game one frame ahead).
    // With the game, the replay and the GPU each a frame apart, the game's read for frame M+1 finds the result of frame M-2: a
    // steady two frames. The steps are the reads that come too early (nothing new since the read before: 142 of 878 with the
    // newest write-back still not done, hs570) followed by the ones that catch up. Putting the last result back for those made
    // it worse (20 a thousand, hs56: a result counted twice). So the read is paced instead (below): when no write-back of the
    // range has been finished since the game's last read of it and one is on its way, the read waits for that one, 10 ms at
    // most. It only holds the game's thread when it runs further ahead than the pipeline is deep, where it would wait later
    // anyway. Ranges of 16 KB at most, once a frame of the game. MEASURED: no effect (7.0 and 10.6 a thousand against 10.2,
    // hs58; its waits 0.02 ms: the write-backs it waited for were done already). The steps were not the meter read late but a
    // block the game rewrites in place and a compute pass reads (vk_draw.cpp compute_now). Left off: RX_VK_READBACK_PACE=1
    {   // (relink, diagnostics) RX_VK_LOG_METER=<present>: from that present on, every read of a small GPU result that is not
        // all zero in its first words (sizes 0x40 to 0x1040), 8000 lines: the game's submissions so far (fence), the GPU's
        // progress, the newest write-back of the range recorded and whether the GPU is past it, the first 8 words
        static const int64_t from = getenv("RX_VK_LOG_METER") ? atoll(getenv("RX_VK_LOG_METER")) : -1;
        static std::atomic<int> n{0};
        if (from >= 0 && presents_now >= from && size >= 0x40 && size <= 0x1040 && n.load() < 8000) {
            uint32_t w[8]{};
            host->gpu_read(gpu, w, sizeof w);
            if (w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7]) {
                n++;
                const uint64_t v = memory_writeback_value(host->gpu_guest(gpu), size, nullptr);
                logf("vk: meter %lld %#llx +%#llx: fence %llu done %llu wb %llu %s | %08x %08x %08x %08x %08x %08x %08x %08x",
                     (long long)presents_now, (unsigned long long)gpu, (unsigned long long)size, (unsigned long long)fence(),
                     (unsigned long long)completed(), (unsigned long long)v, v <= completed() ? "landed" : "pending", w[0], w[1], w[2],
                     w[3], w[4], w[5], w[6], w[7]);
                if (size >= 0x400) {   // (and the words further in, where the GPU's sums are: +0x20.. +0x100, 4 at each 0x20)
                    char line[700];
                    int k = snprintf(line, sizeof line, "vk: meter+ %lld %#llx:", (long long)presents_now, (unsigned long long)gpu);
                    for (uint64_t off = 0x20; off <= 0x100 && k < (int)sizeof line - 48; off += 0x20) {
                        uint32_t x[4]{};
                        host->gpu_read(gpu + off, x, sizeof x);
                        k += snprintf(line + k, sizeof line - k, " %08x %08x %08x %08x", x[0], x[1], x[2], x[3]);
                    }
                    logf("%s", line);
                }
            }
        }
    }
    if (size && size <= 0x4000) memory_note_read_range(host->gpu_guest(gpu), size);   // (relink: for the compute capture, vk_memory.cpp)
    {   // (relink, RX_VK_METER_HOLD=1) OoT's exposure sums read before a new result has landed are the zeros the
        // game wrote after its last read: it is given the last result again
        static const bool hold = fast_sync_part("RX_VK_METER_HOLD");
        if (hold && size == 0x1040 && memory_is_meter(host->gpu_guest(gpu))) {
            static std::mutex mu;
            static std::unordered_map<uint64_t, std::array<uint32_t, 4>> last;
            static std::atomic<int64_t> st_reads{0}, st_given{0};
            std::array<uint32_t, 4> w{};
            host->gpu_read(gpu, w.data(), 16);
            std::lock_guard lk(mu);
            if (w[0] | w[1] | w[2] | w[3]) {
                last[gpu] = w;
            } else if (auto it = last.find(gpu); it != last.end()) {
                host->gpu_write(gpu, it->second.data(), 16);
                st_given++;
            }
            if (++st_reads % 2000 == 0)
                logf("vk: exposure sums: 2000 reads, %lld of them given the last result again (RX_VK_METER_HOLD)", (long long)st_given.exchange(0));
        }
    }
    if (size && size <= 0x4000 && !memory_readback_wait_on()) {
        static const bool pace_off = getenv("RX_VK_READBACK_PACE") == nullptr;
        static const uint64_t pace_ns = (uint64_t)(getenv("RX_VK_READBACK_PACE_MS") ? std::max(0, atoi(getenv("RX_VK_READBACK_PACE_MS"))) : 10) * 1000000ull;
        bool ever = false;
        if (!pace_off && pace_ns && (memory_writeback_value(host->gpu_guest(gpu), size, &ever), ever)) {
            struct Read {
                uint64_t consumed = 0, fence = 0;
            };
            static std::mutex mu;
            static std::unordered_map<uint64_t, Read> reads;
            static std::atomic<int64_t> st_reads{0}, st_new{0}, st_waited{0}, st_late{0}, st_ns{0};
            uint64_t pending = 0;
            uint64_t landed = memory_readback_landed(host->gpu_guest(gpu), size, completed(), &pending);
            const uint64_t now = fence();
            uint64_t consumed, last_fence;
            {
                std::lock_guard lk(mu);
                if (reads.size() > 8192) reads.clear();
                Read& r = reads[gpu];
                consumed = r.consumed, last_fence = r.fence;
                r.fence = now;
            }
            st_reads++;
            // (nothing new since this range's last read, a frame of the game ago or more, and a write-back of it on its way)
            if (landed <= consumed && pending && now >= last_fence + 3) {
                const auto w0 = std::chrono::steady_clock::now();
                int ok = 0;
                if (wait_recorded(pending, pace_ns, &ok) && ok) landed = std::max(landed, pending), st_waited++;
                else st_late++;
                st_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
            }
            if (landed > consumed) {
                st_new++;
                std::lock_guard lk(mu);
                reads[gpu].consumed = landed;
            }
            if (st_reads % 12000 == 0) {
                const int64_t w = st_waited.exchange(0), l = st_late.exchange(0);
                logf("vk: reads of small GPU results: %lld of 12000 found a new one; %lld waited for the one on its way (%.2f ms each), "
                     "%lld gave up after %llu ms",
                     (long long)st_new.exchange(0), (long long)w, w + l ? st_ns.exchange(0) / (double)(w + l) / 1e6 : 0.0, (long long)l,
                     (unsigned long long)(pace_ns / 1000000));
            }
        }
    }
    if (size) {
        static const bool off = !memory_readback_wait_on();   // (relink: opt-in, RX_VK_READBACK_WAIT=1; vk_internal.h)
        bool ever = false;
        if (!off && (memory_writeback_value(host->gpu_guest(gpu), size, &ever), ever)) {
            memory_note_readback(host->gpu_guest(gpu), size);   // (PR 430: the CPU may write it back: memory_rb_refresh)
            static std::atomic<int64_t> calls{0}, waited{0}, ns{0};
            const auto w0 = std::chrono::steady_clock::now();
            bool w = false;
            const uint64_t f0 = fence(), c0 = completed();
            const bool behind0 = replay_behind();
            static const bool no_catchup = getenv("RX_VK_READBACK_NO_CATCHUP") != nullptr;   // (A/B: recorded work only)
            // (relink) not on the submitting thread's replay (the default): there what is handed over is recorded at once, and
            // the work not recorded yet is stopped at an event wait. Catching up forced it past that wait, ahead of the work it
            // waits for (OoT's presentation work before the scene's: the fog of the frame before, for a frame, at 1 in 20 of the
            // exposure readbacks). The write-back is waited for on the recordings' timeline instead, which a stopped queue
            // does not hold back
            const bool unforced = !async_on() && sync_waits_on() && !per_queue_fences_off();
            if (behind0 && !no_catchup && !unforced) wait_queue_empty(), w = true;   // (work handed over may write it back too)
            const auto w1 = std::chrono::steady_clock::now();
            const uint64_t v = memory_writeback_value(host->gpu_guest(gpu), size, nullptr);
            if (v > completed()) {
                int ok = 0;
                if (!(unforced && wait_recorded(v, UINT64_MAX, &ok))) {
                    if (unforced && replay_behind()) wait_queue_empty();   // (not recorded whole: as before)
                    wait_value(v);
                }
                w = true;
            }
            if (w) {
                waited++;
                const int64_t d = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
                ns += d;
                static const bool log_each = getenv("RX_VK_LOG_READBACK_WAITS") != nullptr;
                static std::atomic<int> logged{0};
                if (log_each && presents_now > 4000 && logged++ < 300)
                    logf("vk: readback wait %lld %#llx +%#llx: %.2f ms (catch-up %.2f) value %llu, fence %llu, done %llu, behind %d",
                         (long long)presents_now, (unsigned long long)gpu, (unsigned long long)size, d / 1e6,
                         std::chrono::duration_cast<std::chrono::nanoseconds>(w1 - w0).count() / 1e6, (unsigned long long)v,
                         (unsigned long long)f0, (unsigned long long)c0, (int)behind0);
            }
            if (++calls % 3000 == 0) {
                const int64_t n = waited.exchange(0);
                logf("vk: readbacks of GPU results: %lld of 3000 waited for their write-back, %.2f ms each", (long long)n,
                     n ? ns.exchange(0) / (double)n / 1e6 : 0.0);
            }
        }
    }
    // (textures the GPU wrote there: their texels into memory before the CPU reads it, as vmap_changing does. The game
    // waited for the work that wrote them; the replay is caught up first)
    {   // (RX_VK_READBACK_OFF_FILE=<path> (A/B): while that file exists, not)
        static const char* off_file = getenv("RX_VK_READBACK_OFF_FILE");
        if (off_file && GetFileAttributesA(off_file) != INVALID_FILE_ATTRIBUTES) return;
    }
    // (the replay caught up first only for ranges a texture the GPU wrote may be in: MKW invalidates a few buffer
    // ranges every frame (GPU results it reads back, written back with their submission; one of them a ring of
    // slots at a new address each time), and the catch-up for each held its main thread until the replay had
    // recorded everything queued: ~10% of the main thread's time. A 1 MB region caught up for kProbe times without a
    // texture found holds buffers only from then on; one a texture was ever found in keeps the catch-up.
    // RX_VK_INVALIDATE_WAIT=1: every range, as before)
    // (decided by the live textures' storage, not by what the replay has listed: a region guessed to hold buffers
    // only, after probes that found no texture, left MKW's Grand Prix waiting at its map for a texture's texels)
    static const bool always = getenv("RX_VK_INVALIDATE_WAIT") != nullptr;
    if (!size) return;
    // (relink) and on the submitting thread's replay, the catch-up lets on what may go without forcing anything past its wait
    // (once the exposure readback above no longer did, this one forced OoT's presentation work on, every frame or two)
    const bool unforced = !async_on() && sync_waits_on() && !per_queue_fences_off();
    if (!texture_gpu_written_in(gpu, size)) {
        if (!replay_behind()) return;
        if (!always && !tex_pages_any(gpu, size)) return;   // (no texture's storage there: buffers only)
        unforced ? sync_settle() : wait_queue_empty();
        if (!texture_gpu_written_in(gpu, size)) return;
    }
    {   // (what the catch-ups for a texture cost the game's thread, every 300 calls)
        static std::atomic<int64_t> calls{0}, ns{0};
        const auto w0 = std::chrono::steady_clock::now();
        unforced ? sync_settle() : wait_queue_empty();
        ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
        if (++calls % 300 == 0)
            logf("vk: invalidate %#llx +%#llx: textures there; the catch-ups waited %.2f ms each (300 calls)",
                 (unsigned long long)gpu, (unsigned long long)size, ns.exchange(0) / 300.0 / 1e6);
    }
    std::lock_guard lk(replay_mu);
    texture_flush_to_guest(gpu, size);
}
void do_texture_released(const nvn_tex* t) {
    std::lock_guard lk(replay_mu);
    if (t) {
        mkwvk::texture_released(t->serial);   // (vk_bank.cpp: the registrations of it)
        mkwvk::texture_released(t);           // (vk_texture.cpp: its image may take CPU writes again)
    }
}

// ---- presents ----
struct Frame {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    bool unsubmitted = false;   // (relink: its last submit was refused, so `done` was reset and never signalled: not waited for)
};
Frame frames[3];
uint32_t frame_index = 0;
int64_t presents = 0;

// offscreen (no window): the picture, and the readback of a screenshot
VkImage off_image = VK_NULL_HANDLE;
VmaAllocation off_alloc = nullptr;
// (two readbacks, by the present's parity: a shot is read at a later present, after that one's own copy was submitted,
// and with one buffer the CPU read it while the GPU wrote the next frame over it: torn shots, and flashes counted)
VkBuffer shot_bufs[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
VmaAllocation shot_allocs[2] = {nullptr, nullptr};
void* shot_maps[2] = {nullptr, nullptr};
// (RX_VK_SHOT_W / RX_VK_SHOT_H: another size, e.g. the game's output size for its own pixels)
const uint32_t kShotW = getenv("RX_VK_SHOT_W") ? (uint32_t)atoi(getenv("RX_VK_SHOT_W")) : 1280,
               kShotH = getenv("RX_VK_SHOT_H") ? (uint32_t)atoi(getenv("RX_VK_SHOT_H")) : 720;
VkImage shot_image = VK_NULL_HANDLE;
VkBuffer made_buf = VK_NULL_HANDLE;   // (RX_VK_SHOT_MADE: a made frame's readback)
VmaAllocation made_buf_alloc = nullptr;
void* made_map = nullptr;
VmaAllocation shot_image_alloc = nullptr;

bool offscreen_init() {
    if (off_image) return true;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {dev.swap_extent.width, dev.swap_extent.height, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!create_image(ci, off_image, off_alloc)) return false;
    ci.extent = {kShotW, kShotH, 1};
    if (!create_image(ci, shot_image, shot_image_alloc)) return false;
    for (int i = 0; i < 2; i++)
        if (!create_buffer((uint64_t)kShotW * kShotH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, shot_bufs[i],
                           shot_allocs[i], &shot_maps[i]))
            return false;
    return true;
}

void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}

/// The crop of src (x, y, w, h; w 0: all of it) scaled into a rectangle of dst.
void blit_crop_to_rect(VkCommandBuffer cmd, VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImage dst,
                       VkImageLayout dst_layout, PresentRect rect) {
    int x0 = 0, y0 = 0, x1 = (int)sw, y1 = (int)sh;
    if (crop && crop[2] > 0 && crop[3] > 0) x0 = crop[0], y0 = crop[1], x1 = crop[0] + crop[2], y1 = crop[1] + crop[3];
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[0] = {x0, y0, 0};
    b.srcOffsets[1] = {std::min(x1, (int)sw), std::min(y1, (int)sh), 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstOffsets[0] = {(int)rect.x, (int)rect.y, 0};
    b.dstOffsets[1] = {(int)(rect.x + rect.w), (int)(rect.y + rect.h), 1};
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_GENERAL, dst, dst_layout, 1, &b, VK_FILTER_LINEAR);
}

/// The crop of src scaled to the whole destination (captures keep their existing dimensions).
void blit_crop(VkCommandBuffer cmd, VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImage dst,
               VkImageLayout dst_layout, uint32_t dw, uint32_t dh) {
    blit_crop_to_rect(cmd, src, sw, sh, crop, dst, dst_layout, {0, 0, dw, dh});
}

// ---- PNG (stored deflate blocks: no compression library needed) ----
uint32_t crc_table[256];
uint32_t crc32(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFFu) {
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t k = i;
            for (int j = 0; j < 8; j++) k = k & 1 ? 0xEDB88320u ^ (k >> 1) : k >> 1;
            crc_table[i] = k;
        }
    for (size_t i = 0; i < n; i++) c = crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c;
}
} // namespace

void write_png(const char* path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 3 + 1) * h);
    for (uint32_t y = 0; y < h; y++) {
        raw.push_back(0);
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t* q = rgba + ((size_t)y * w + x) * 4;
            raw.insert(raw.end(), q, q + 3);
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) a = (a + c) % 65521, b = (b + a) % 65521;
    for (size_t at = 0; at < raw.size();) {
        const size_t n = std::min<size_t>(65535, raw.size() - at);
        z.push_back(at + n == raw.size() ? 1 : 0);
        z.push_back((uint8_t)n), z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n), z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + (long)at, raw.begin() + (long)(at + n));
        at += n;
    }
    const uint32_t adler = b << 16 | a;
    for (int i = 3; i >= 0; i--) z.push_back((uint8_t)(adler >> (i * 8)));
    FILE* f = fopen(path, "wb");
    if (!f) return;
    auto be32 = [&](uint32_t v) { uint8_t q[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v}; fwrite(q, 1, 4, f); };
    auto chunk = [&](const char* type, const uint8_t* d, size_t n) {
        be32((uint32_t)n);
        std::vector<uint8_t> td(type, type + 4);
        td.insert(td.end(), d, d + n);
        fwrite(td.data(), 1, td.size(), f);
        be32(crc32(td.data(), td.size()) ^ 0xFFFFFFFFu);
    };
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                        (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0};
    chunk("IHDR", ihdr, 13);
    chunk("IDAT", z.data(), z.size());
    chunk("IEND", nullptr, 0);
    fclose(f);
}

namespace {

int64_t fps_n = 0;
std::chrono::steady_clock::time_point fps_t = std::chrono::steady_clock::now();

/// RX_VK_SLOW_LOG=<ms>: a frame that long after the last: its replay's times, for what the stutters are
void log_slow_frame() {
    static const int limit = getenv("RX_VK_SLOW_LOG") ? atoi(getenv("RX_VK_SLOW_LOG")) : 0;
    if (!limit) return;
    static auto last_t = std::chrono::steady_clock::now();
    static int64_t last[PROF_COUNT];
    static int64_t last_pl, last_tr, last_d, last_up;
    static int logged;
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - last_t).count();
    last_t = now;
    int64_t d = 0, sk = 0, di = 0, pl = 0, tr = 0, fl = 0, up = 0, astc = 0, upb = 0;
    draw_stats(&d, &sk, &di, &pl);
    shader_stats(&tr, &fl);
    texture_stats(&up, &astc, &upb);
    if (ms >= limit && d - last_d >= 500 && logged < 800) {
        logged++;
        const auto dp = [](int i) { return (prof_ns[i] - last[i]) / 1e6; };
        logf("vk: slow frame at present %lld: %.1f ms; submit %.1f, draw %.1f, descriptors %.1f, pipelines %.1f, programs %.1f, "
             "commands %.1f, memory sync %.1f, queue submit %.1f, slot wait %.1f; %lld draws, %lld new pipelines, %lld new programs, "
             "%lld uploads", (long long)presents, ms, dp(PROF_SUBMIT), dp(PROF_DRAW), dp(PROF_DESC), dp(PROF_PIPE), dp(PROF_PROGRAM),
             dp(PROF_CMDS), dp(PROF_MEMSYNC), dp(PROF_QSUBMIT), dp(PROF_SLOTWAIT), (long long)(d - last_d), (long long)(pl - last_pl),
             (long long)(tr - last_tr), (long long)(up - last_up));
    }
    for (int i = 0; i < PROF_COUNT; i++) last[i] = prof_ns[i];
    last_pl = pl, last_tr = tr, last_d = d, last_up = up;
}

uint64_t made_ring[32];
int64_t made_ring_present = 0;
void log_frame_stats() {
    log_slow_frame();
    made_ring[presents % 32] = texture_made();
    made_ring_present = presents;
    if (++fps_n == 120) {
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - fps_t).count();
        int64_t d = 0, sk = 0, di = 0, pl = 0, tr = 0, fl = 0, passes = 0, mesh = 0, up = 0, astc = 0, upb = 0;
        int64_t st_clears = 0, masked = 0;
        clear_stats(&st_clears, &masked);
        double pms = 0;
        draw_stats(&d, &sk, &di, &pl);
        draw_stats2(&passes, &mesh, &pms);
        shader_stats(&tr, &fl);
        texture_stats(&up, &astc, &upb);
        int64_t pskip = 0, pwaits = 0;
        double pwait_ms = 0;
        draw_stats3(&pskip, &pwaits, &pwait_ms);
        static int64_t l_pskip, l_pwaits;
        static double l_pwait_ms;
        static int64_t l_reused;
        logf("vk: a frame: %.0f draws kept their neighbour's descriptors", (draw_desc_reused() - l_reused) / 120.0);
        l_reused = draw_desc_reused();
        logf("vk: a frame: %.1f draws left out (not ready), %.2f waits for shaders or pipelines (%.1f ms); "
             "translation %.0f ms in all, %d jobs queued",
             (pskip - l_pskip) / 120.0, (pwaits - l_pwaits) / 120.0, (pwait_ms - l_pwait_ms) / 120.0,
             shader_translate_ms(), jobs_pending());
        l_pskip = pskip, l_pwaits = pwaits, l_pwait_ms = pwait_ms;
        {
            static const char* names[PROF_COUNT] = {"submit", "present", "draw", "descriptors", "texture lookups",
                                                    "uploads", "pipelines", "programs", "commands", "dispatch",
                                                    "memory sync", "queue submit", "slot wait"};
            static int64_t last[PROF_COUNT];
            char line[600];
            int n = snprintf(line, sizeof line, "vk: a frame's replay time (ms):");
            for (int i = 0; i < PROF_COUNT; i++) {
                n += snprintf(line + n, sizeof line - n, " %s %.2f%s", names[i], (prof_ns[i] - last[i]) / 120.0 / 1e6,
                              i + 1 < PROF_COUNT ? "," : "");
                last[i] = prof_ns[i];
            }
            logf("%s", line);
        }
        int64_t mirrors = 0, sync_b = 0, sync_c = 0, wb_b = 0;
        uint64_t mirror_mb = 0;
        memory_stats(&mirrors, &mirror_mb, &sync_b, &sync_c, &wb_b);
        static int64_t l_sync_b, l_sync_c, l_wb_b;
        logf("vk: a frame: mirrors %lld (%llu MB): %.2f MB synced in %.1f copies, %.2f MB written back",
             (long long)mirrors, (unsigned long long)mirror_mb, (sync_b - l_sync_b) / 120.0 / 1048576.0,
             (sync_c - l_sync_c) / 120.0, (wb_b - l_wb_b) / 120.0 / 1048576.0);
        l_sync_b = sync_b, l_sync_c = sync_c, l_wb_b = wb_b;
        static int64_t l_d, l_sk, l_di, l_pass, l_sub, l_up, l_upb, l_bar, l_ubu, l_ubo, l_wait;
        logf("vk: %lld presents, %.1f fps; a frame: %.0f draws (%.0f skipped), %.0f dispatches, %.0f passes, %.0f "
             "barriers, %.0f submits, %.1f uploads (%.1f MB), %.0f ub updates (%.0f overlays), GPU-bound wait %.1f ms; "
             "%lld pipelines (%.0f ms), %lld programs (%lld failed), %zu textures (%llu MB)",
             (long long)presents, 120.0 / secs, (d - l_d) / 120.0, (sk - l_sk) / 120.0, (di - l_di) / 120.0,
             (passes - l_pass) / 120.0, (st_barriers - l_bar) / 120.0, (st_submits - l_sub) / 120.0,
             (up - l_up) / 120.0, (upb - l_upb) / 120.0 / 1048576.0, (st_ub_updates - l_ubu) / 120.0,
             (st_ub_overlays - l_ubo) / 120.0, (st_wait_ns - l_wait) / 120.0 / 1e6, (long long)pl, pms,
             (long long)tr, (long long)fl, texture_count(), (unsigned long long)(texture_bytes() >> 20));
        draw_skip_report(120.0);
        {   // (relink: the full barriers recorded and the ones left out as the second of two in a row, RX_VK_BARRIER_DEDUPE_OFF=1)
            static int64_t l_made, l_left;
            int64_t made = 0, left = 0;
            barrier_stats(&made, &left);
            logf("vk: a frame: %.1f full barriers recorded, %.1f left out (nothing recorded since the one before)", (made - l_made) / 120.0,
                 (left - l_left) / 120.0);
            l_made = made, l_left = left;
            std::string fl;   // (NVN's barrier bits: ORDER_PRIMITIVES 1, ORDER_FRAGMENTS 2, ORDER_FRAGMENTS_TILED 4, ORDER_INDIRECT_DATA 8, INVALIDATE_TEXTURE 0x10, _SHADER 0x20, _TEXTURE_DESCRIPTOR 0x40, _ZCULL 0x80)
            std::lock_guard lk(st_barrier_flags_mu);
            for (const auto& [bits, n] : st_barrier_flags) {
                char b[48];
                snprintf(b, sizeof b, " %#x: %.1f;", (unsigned)bits, n / 120.0);
                fl += b;
            }
            logf("vk: a frame: the game's barriers by their NVN flags:%s", fl.c_str());
            st_barrier_flags.clear();
        }
        static int64_t l_gpu;
        static uint64_t l_made;
        logf("vk: GPU time %.1f ms a frame (the longest submission %.1f ms); %.1f textures made a frame",
             (st_gpu_ns - l_gpu) / 120.0 / 1e6, st_gpu_max_ns / 1e6, (texture_made() - l_made) / 120.0);
        {   // (issue 109: the movie networks too slow on this card: left out from now on, vk_draw.cpp movie_networks_slow)
            static const bool keep_all = getenv("RX_VK_NETWORK_KEEP") && !strcmp(getenv("RX_VK_NETWORK_KEEP"), "all");
            const double gpu_ms = (st_gpu_ns - l_gpu) / 120.0 / 1e6, draws = (d - l_d) / 120.0;
            if (!keep_all && gpu_ms > 40.0 && draws < 40.0 && !movie_networks_slow.exchange(true))
                logf("vk: %.0f ms of GPU time a frame for %.0f draws (a movie): its upscaler networks are left out from now on "
                     "(a linear upscale; RX_VK_NETWORK_KEEP=all keeps them)", gpu_ms, draws);
        }
        l_made = texture_made();
        {
            static int64_t l_ub, l_un;
            int64_t ub = 0, un = 0;
            texture_unswizzle_stats(&ub, &un);
            logf("vk: a frame: %.2f MB unswizzled on the CPU in %.2f ms", (ub - l_ub) / 120.0 / 1048576.0,
                 (un - l_un) / 120.0 / 1e6);
            l_ub = ub, l_un = un;
        }
        l_gpu = st_gpu_ns, st_gpu_max_ns = 0;
        gprof_report(120);
        l_d = d, l_sk = sk, l_di = di, l_pass = passes, l_sub = st_submits, l_up = up, l_upb = upb, l_bar = st_barriers;
        l_ubu = st_ub_updates, l_ubo = st_ub_overlays, l_wait = st_wait_ns;
        fps_t = now, fps_n = 0;
    }
}

/// (relink) Once a game frame: every 600 a status line (the video memory, DLSS's details while it draws), and every 60
/// a look at the driver's allowance, warned of once when the use passes it (again only after it was back under)
void status_tick() {
    namespace sl = status_line;
    static uint64_t frames = 0;
    // (the slowest frame since the last line, present to present: a stall shows here, to be matched with what the log says
    // around it, such as DLSS's feature made again)
    static int64_t last_ns = 0, slowest_ns = 0;
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (last_ns) slowest_ns = std::max(slowest_ns, now_ns - last_ns);
    last_ns = now_ns;
    if (++frames % sl::kCheckEvery) return;
    uint64_t used = 0, allowed = 0;
    const bool known = vram_usage_now(&used, &allowed);
    static bool told_unknown = false;
    if (!known && !told_unknown) {
        told_unknown = true;
        logf("vk: status: the driver gives no video-memory budget (VK_EXT_memory_budget): only the game's own allocations are known");
    }
    char dlss[320] = "";
    const bool line = frames % sl::kEvery == 0;
    const int mode = line ? dlss_status(dlss, sizeof dlss) : dlss_mode();   // (dlss_status: since the last line, so only for one)
    if (line) {   // (relink, 0.7.9.3: DLSS Frame Generation's, when it was asked for)
        char fg[160];
        dlssg_status(fg, sizeof fg);
        strncat(dlss, fg, sizeof dlss - strlen(dlss) - 1);
    }
    static bool over = false;
    if (known && sl::crossed(over, used, allowed)) {
        char w[200];
        sl::over_text(w, sizeof w, used, allowed, mode);
        logf("%s", w);
    }
    if (!line) return;
    char v[128];
    sl::vram_text(v, sizeof v, used, allowed, known);
    logf("vk: status: %d frames, the slowest %.1f ms; %s%s", sl::kEvery, slowest_ns / 1e6, v, dlss);
    slowest_ns = 0;
}

uint64_t present_value = 0;   // (the present job's value, handed out as it came; 0: the next one)
// (relink) the Travel page's own pictures, vk_menu.cpp: when the game side says Link has stayed at a place, the
// middle 60% of the picture shown, away from the HUD's corners, at 480x270; recorded with one present and read at a later one
// once the GPU has finished it (a present never waits for it), handed to the menu's picture worker
struct TeleportShot {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation image_alloc = nullptr;
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation buf_alloc = nullptr;
    void* map = nullptr;
    bool tried = false;
    int pending = -1;
    uint64_t value = 0;
};
TeleportShot tp_shot;
constexpr uint32_t kTpShotW = 480, kTpShotH = 270;
void teleport_capture(VkCommandBuffer cmd, VkImage src, uint32_t sw, uint32_t sh, const int crop[4], uint64_t value) {
    if (tp_shot.pending >= 0) {   // (the last one's pixels, once the GPU is past its present: never waited for here)
        if (completed() < tp_shot.value) return;
        invalidate_mapped(tp_shot.buf_alloc, (uint64_t)kTpShotW * kTpShotH * 4);
        menu_store_capture(tp_shot.pending, (const uint8_t*)tp_shot.map, kTpShotW, kTpShotH);
        tp_shot.pending = -1;
    }
    if (!src) return;
    const int want = menu_take_capture_request();
    if (want < 0) return;
    if (!tp_shot.image) {
        if (tp_shot.tried) return;
        tp_shot.tried = true;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ci.extent = {kTpShotW, kTpShotH, 1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation image_alloc = nullptr;
        if (!create_image(ci, image, image_alloc)) {
            logf("vk: Travel pictures: no image could be made");
            return;
        }
        if (!create_buffer((uint64_t)kTpShotW * kTpShotH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, tp_shot.buf, tp_shot.buf_alloc,
                           &tp_shot.map)) {
            destroy_image(image, image_alloc);
            logf("vk: Travel pictures: no buffer could be made");
            return;
        }
        tp_shot.image = image, tp_shot.image_alloc = image_alloc;
    }
    int x0 = 0, y0 = 0, w = (int)sw, h = (int)sh;
    if (crop && crop[2] > 0 && crop[3] > 0) x0 = crop[0], y0 = crop[1], w = crop[2], h = crop[3];
    const int middle[4] = {x0 + w / 5, y0 + h / 5, w - 2 * (w / 5), h - 2 * (h / 5)};
    if (middle[2] <= 0 || middle[3] <= 0) return;
    image_barrier(cmd, tp_shot.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    blit_crop(cmd, src, sw, sh, middle, tp_shot.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kTpShotW, kTpShotH);
    image_barrier(cmd, tp_shot.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kTpShotW, kTpShotH, 1}};
    vkCmdCopyImageToBuffer(cmd, tp_shot.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tp_shot.buf, 1, &c);
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (the copy seen by the host's read at the next present)
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1, di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cmd, &di);
    tp_shot.pending = want, tp_shot.value = value;
}

// (relink) F12's screenshot (vk_screenshot.h): the picture this present shows, whole and at its own size (the game's output
// resolution: before the window's scaling, the Insert menu and the FPS counter), copied with the present's recording and
// handed to the menu's writer at a later present, once the GPU is past it (never waited for). Its image and buffer live
// only that long: a 3840x2160 picture is 33 MB of each
struct ScreenShot {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation image_alloc = nullptr;
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation buf_alloc = nullptr;
    void* map = nullptr;
    uint32_t w = 0, h = 0;
    bool pending = false;
    bool hdr = false;   // (relink: the picture's HDR10 words read as they are, made sRGB on the CPU: hdr_out.h)
    uint64_t value = 0;
};
ScreenShot screen_shot;
void screenshot_capture(VkCommandBuffer cmd, VkImage src, uint32_t sw, uint32_t sh, const int crop[4], uint64_t value) {
    ScreenShot& s = screen_shot;
    if (s.pending) {
        if (completed() < s.value) return;
        const size_t bytes = (size_t)s.w * s.h * 4;
        invalidate_mapped(s.buf_alloc, bytes);
        std::vector<uint8_t> px((const uint8_t*)s.map, (const uint8_t*)s.map + bytes);
        if (s.hdr) hdr_out::hdr10_to_rgba8(px.data(), (size_t)s.w * s.h, hdr_paper_white_nits());
        menu_store_screenshot(std::move(px), s.w, s.h);
        destroy_image(s.image, s.image_alloc);
        destroy_buffer(s.buf, s.buf_alloc);
        s = ScreenShot{};
        return;
    }
    if (!src || !sw || !sh || !menu_take_screenshot_request()) return;
    const bool cropped = crop && crop[2] > 0 && crop[3] > 0;
    s.w = cropped ? (uint32_t)crop[2] : sw, s.h = cropped ? (uint32_t)crop[3] : sh;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    s.hdr = hdr_output();   // (relink: the game's window textures hold PQ then: kept 10-bit, not truncated by the blit)
    ci.format = s.hdr ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {s.w, s.h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!create_image(ci, s.image, s.image_alloc)) {
        logf("vk: screenshot: no %ux%u image could be made", s.w, s.h);
        s = ScreenShot{};
        return;
    }
    if (!create_buffer((uint64_t)s.w * s.h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, s.buf, s.buf_alloc, &s.map)) {
        logf("vk: screenshot: no buffer for a %ux%u picture could be made", s.w, s.h);
        destroy_image(s.image, s.image_alloc);
        s = ScreenShot{};
        return;
    }
    image_barrier(cmd, s.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    blit_crop(cmd, src, sw, sh, cropped ? crop : nullptr, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, s.w, s.h);
    image_barrier(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {s.w, s.h, 1}};
    vkCmdCopyImageToBuffer(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.buf, 1, &c);
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (the copy seen by the host's read at a later present)
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1, di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cmd, &di);
    s.pending = true, s.value = value;
}

void do_present(const nvn_tex* t, const int crop[4]) {
    // (relink) NVIDIA Reflex (vk_reflex.cpp): this frame's simulation ended, its submission starts; on the way out (after the
    // present) the driver's sleep until the next frame should begin
    dlss_idle();   // (NVIDIA DLSS: its video memory let go once it has not been used for a while)
    status_tick();   // (the status line, and the video-memory warning)
    reflex_present_begins();
    struct ReflexSleep { ~ReflexSleep() { reflex_sleep(); } } reflex_sleep_after;
    {   // (relink, RX_VK_LONG_FRAMES=<ms>: a frame handed over that long after the last one is logged with its work against the
        // average frame's: what an every-40-frames hitch outdoors is made of. 60 lines)
        static const double long_ms = getenv("RX_VK_LONG_FRAMES") ? atof(getenv("RX_VK_LONG_FRAMES")) : 0.0;
        if (long_ms > 0) {
            static int64_t last_t = 0, last_d = 0, last_x = 0, last_pass = 0, last_sub = 0, last_pipes = 0, n = 0;
            static double avg_d = 0, avg_x = 0, avg_pass = 0, avg_sub = 0;
            static int logged = 0;
            int64_t d = 0, sk = 0, x = 0, pipes = 0, passes = 0, mesh = 0;
            double pms = 0;
            draw_stats(&d, &sk, &x, &pipes);
            draw_stats2(&passes, &mesh, &pms);
            const int64_t now = prof_now(), sub = prof_ns[PROF_SUBMIT];
            // (what else the frame did: textures made, uploads, ASTC decodes and bytes, pool imports on the replay, waits for the
            // background importer, GPU time collected since the last present)
            static int64_t l_made, l_up, l_astc, l_bytes, l_imp, l_imp_ns, l_bgw, l_bgw_ns, l_gpu;
            int64_t up = 0, astc = 0, bytes = 0, imp = 0, imp_ns = 0, bgw = 0, bgw_ns = 0;
            texture_stats(&up, &astc, &bytes);
            memory_import_stats(&imp, &imp_ns, &bgw, &bgw_ns);
            const int64_t made = (int64_t)texture_made();
            if (last_t) {
                const double ms = (now - last_t) / 1e6, fd = (double)(d - last_d), fx = (double)(x - last_x);
                const double fp = (double)(passes - last_pass), fs = (sub - last_sub) / 1e6;
                static const int64_t from = getenv("RX_VK_LONG_FROM") ? atoll(getenv("RX_VK_LONG_FROM")) : 0;   // (presents)
                if (n > 120 && presents >= from && ms >= long_ms && logged < 60) {
                    logged++;
                    logf("vk: long frame %lld: %.1f ms after the last; draws %.0f (average %.0f), dispatches %.0f (%.0f), passes %.0f (%.0f), "
                         "replay %.2f ms (%.2f), new pipelines %lld; textures made %lld, uploads %lld (%.1f MB, %lld ASTC), imports %lld "
                         "(%.1f ms), importer waits %lld (%.1f ms), GPU %.1f ms", (long long)presents, ms, fd, avg_d, fx, avg_x, fp, avg_pass, fs,
                         avg_sub, (long long)(pipes - last_pipes), (long long)(made - l_made), (long long)(up - l_up),
                         (bytes - l_bytes) / 1048576.0, (long long)(astc - l_astc), (long long)(imp - l_imp), (imp_ns - l_imp_ns) / 1e6,
                         (long long)(bgw - l_bgw), (bgw_ns - l_bgw_ns) / 1e6, (st_gpu_ns - l_gpu) / 1e6);
                }
                const double k = n < 60 ? 1.0 / (double)(n + 1) : 1.0 / 60.0;
                avg_d += (fd - avg_d) * k, avg_x += (fx - avg_x) * k, avg_pass += (fp - avg_pass) * k, avg_sub += (fs - avg_sub) * k;
                n++;
            }
            last_t = now, last_d = d, last_x = x, last_pass = passes, last_sub = sub, last_pipes = pipes;
            l_made = made, l_up = up, l_astc = astc, l_bytes = bytes, l_imp = imp, l_imp_ns = imp_ns, l_bgw = bgw, l_bgw_ns = bgw_ns;
            l_gpu = st_gpu_ns;
        }
    }
    {   // (relink, RX_VK_PASS_TRACE_AT=<frames>: the passes of the frames around these frame numbers, for finding what a frame is made of)
        static std::atomic<int64_t> seen{0};
        static const int64_t at = getenv("RX_VK_PASS_TRACE_AT") ? atoll(getenv("RX_VK_PASS_TRACE_AT")) : 0;
        if (at && ++seen % at == 0) pass_traces_log(texture_frame_no() - 1, texture_frame_no());
    }
    static const char* shots = getenv("RX_VK_SHOTS");
    static const int shot_every = getenv("RX_VK_SHOT_EVERY") ? std::max(1, atoi(getenv("RX_VK_SHOT_EVERY"))) : 300;
    VkImage src = VK_NULL_HANDLE;
    VkImageView direct_view = VK_NULL_HANDLE;
    bool must_sample = false;   // (the image found is another description's: read through the picture's own view)
    uint32_t sw = 0, sh = 0;
    bool shot = false, interpolated = false;
    VkImage made_src = VK_NULL_HANDLE;
    {
        std::lock_guard lk(replay_mu);
        bench_frame(presents);
        SlowWatch slow("present");
        frame_submits.clear();
        PROF(PROF_PRESENT);
        const uint64_t value = present_value ? present_value : ++q_values;
        present_value = 0;
        rec_value_now = value;
        ub_first_of_recording = ub_updates.size();
        Recording& r = begin_recording(value);
        memory_begin_submission();
        Texture* tex = t ? texture_for_present(t) : nullptr;
        static int logged_p;
        if (logged_p++ < 4)
            logf("vk: present texture %#llx %ux%u format %#x: %s", (unsigned long long)(t ? t->gpu : 0),
                 t ? t->d.width : 0, t ? t->d.height : 0, t ? t->d.format : 0,
                 tex ? (tex->gpu_written ? "rendered" : "never rendered") : "no image");
        if (tex) src = tex->image, sw = tex->width, sh = tex->height;
        // (relink) the item wheel open: the game's picture covered with its scene before the HUD, dimmed, and the wheel over it
        // (the game's own item row, its hints and the HUD gone from behind the wheel; before frame interpolation and shots read it)
        if (tex) framegen_wheel_backdrop(r.cmd, tex->image, tex->format, sw, sh, crop);
        // (relink, HDR) The game told the display is HDR makes its window textures RGB10A2 at the memory of its RGBA8 ones, and the
        // image found for the picture can be the one made for the RGBA8 description (texture_for_present: one rendered at that
        // storage). A blit reads an image by its own format, so the RGB10A2 picture blitted from an RGBA8 image came out in
        // rainbow colours (Discord, 18-20/11: "HDR is broken", "with HDR on I need the sharpness on or it goes rainbow"; seen
        // here with HOS_HDR=1, the sharpness at 0 and the window scaling filter off). The view has the picture's format: when the
        // image's is another, the picture goes through the scaling pass's sampled copy, as with the sharpness on. Only for the
        // RGB10A2 picture: an RGBA8 / RGBA8_SRGB pair blits right as it is (the bytes copied), and its sRGB view would darken it
        if (tex && t && !dev.offscreen) {
            const VkFormat want = vk_format(t->d.format).format;
            must_sample = want == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && tex->format != want;
            static int logged_mismatch;
            if (must_sample && logged_mismatch++ < 4)
                logf("vk: present texture %#llx: its image is format %d, the picture %d: shown through its view, not blitted",
                     (unsigned long long)t->gpu, (int)tex->format, (int)want);
        }
        if (tex && !dev.offscreen && (opts.upscale || (opts.sharpness && !upscaler_sharpens()) || must_sample)) {
            // Keep the sampled view with the same cached image as the direct present, before advancing its age.
            direct_view = texture_view(tex, t, nullptr, VK_IMAGE_VIEW_TYPE_2D, ViewUse::Sample);
            tex->last_frame = texture_frame_no();
            tex->last_value = std::max(tex->last_value, value);
        }
        // (frame interpolation: made frames and this one shown by the display thread, vk_framegen.cpp. Recorded
        // after the submit that signals the present's value, in a submit of its own: the game waits for that value
        // before it submits its next frame, and the interpolation's GPU work (~1 ms) held it back. The display
        // thread's present follows it on the one queue. RX_VK_SHOT_MADE shots need it in this recording.)
        static const bool fg_inline = getenv("RX_VK_SHOT_MADE") != nullptr;
        const bool fg_after = framegen_on() && tex && !fg_inline;
        interpolated = framegen_on() && tex && fg_inline &&
                       framegen_record(r.cmd, texture_view(tex, t, nullptr, VK_IMAGE_VIEW_TYPE_2D, ViewUse::Sample), sw,
                                       sh, crop);
        texture_frame(completed());
        full_barrier(r.cmd);
        presents++;
        presents_now = presents;
        fb_counts_present(presents, value);
        if (presents == 1) hang_watch_start();
        {   // (EvilBoyce, diagnostics) RX_VK_WATCH_CPU=<present>:<gpu address>[,...] (hex addresses): from that present on, the
            // CPU's writes to those 4 KB pages logged with the writer's stack (host page watch: 12 reports)
            static bool armed = false;
            static const char* e = getenv("RX_VK_WATCH_CPU");
            if (e && !armed && host->watch_guest_writes && presents >= atoll(e)) {
                armed = true;
                for (const char* q = strchr(e, ':'); q && *q;) {
                    char* end;
                    const uint64_t a = strtoull(q + 1, &end, 16);
                    if (end == q + 1) break;
                    if (const uint64_t g = host->gpu_guest(a)) host->watch_guest_writes(g & ~4095ull, 4096);
                    q = *end ? end : nullptr;
                }
            }
        }
        ts_anchor_ns = host->ticks() * 32;
        dump_present(presents);
        if (src && (dev.offscreen || shots) && offscreen_init()) {
            if (dev.offscreen) {
                image_barrier(r.cmd, off_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                blit_crop(r.cmd, src, sw, sh, crop, off_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          dev.swap_extent.width, dev.swap_extent.height);
            }
            // (RX_VK_SHOT_FROM / _TO: every present in that range too)
            static const int64_t shot_from = getenv("RX_VK_SHOT_FROM") ? atoll(getenv("RX_VK_SHOT_FROM")) : -1;
            static const int64_t shot_to = getenv("RX_VK_SHOT_TO") ? atoll(getenv("RX_VK_SHOT_TO")) : -1;
            shot = shots && (presents % shot_every == 0 || (presents >= shot_from && presents <= shot_to));
            // (RX_VK_SHOT_GO=<file>: every present while that file is there too, a test's run of frames)
            static const char* shot_go = getenv("RX_VK_SHOT_GO");
            if (shots && shot_go && !shot) {
                struct stat sb;
                shot = stat(shot_go, &sb) == 0;
            }
            // (RX_VK_SHOT_MADE=1: the frame interpolation made before it too, written beside it as vk_N_made.png)
            static const bool shot_made = getenv("RX_VK_SHOT_MADE") != nullptr;
            uint32_t mw = 0, mh = 0;
            made_src = shot && shot_made && interpolated ? framegen_made_image(&mw, &mh) : VK_NULL_HANDLE;
            if (made_src) {
                static VkImage made_image = VK_NULL_HANDLE;
                static VmaAllocation made_alloc = nullptr;
                if (!made_image) {
                    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                    ci.imageType = VK_IMAGE_TYPE_2D;
                    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
                    ci.extent = {kShotW, kShotH, 1};
                    ci.mipLevels = ci.arrayLayers = 1;
                    ci.samples = VK_SAMPLE_COUNT_1_BIT;
                    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                    create_image(ci, made_image, made_alloc);
                    create_buffer((uint64_t)kShotW * kShotH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, made_buf,
                                  made_buf_alloc, &made_map);
                }
                image_barrier(r.cmd, made_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                blit_crop(r.cmd, made_src, mw, mh, nullptr, made_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kShotW, kShotH);
                image_barrier(r.cmd, made_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kShotW, kShotH, 1}};
                vkCmdCopyImageToBuffer(r.cmd, made_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, made_buf, 1, &c);
            }
            if (shot) {
                image_barrier(r.cmd, shot_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                blit_crop(r.cmd, src, sw, sh, crop, shot_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kShotW, kShotH);
                image_barrier(r.cmd, shot_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kShotW, kShotH, 1}};
                vkCmdCopyImageToBuffer(r.cmd, shot_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot_bufs[presents & 1], 1, &c);
            }
        }
        // (relink, RX_VK_WB_LAZY) this frame's share of the write-backs that were put off: with this recording's own
        // (a thirtieth of the pages, ~3 MB), or RX_VK_WB_LAZY_OWN=1: in a recording of its own after it, below
        teleport_capture(r.cmd, src, sw, sh, crop, value);   // (relink: the Travel page's own pictures)
        screenshot_capture(r.cmd, src, sw, sh, crop, value);   // (relink: F12)
        const bool wb_flush = memory_wb_pending();
        if (wb_flush && !memory_wb_flush_own()) memory_wb_flush_queue();
        memory_end_submission(r.cmd);
        full_barrier(r.cmd);
        submit_recording(r);   // (nothing is stopped at a present: drain)
        if (pushed.load() < value) pushed = value;
        done_max = std::max(done_max, value), signaled = std::max(signaled, value);
        if (wb_flush && memory_wb_flush_own()) {
            // (after the recording that signals the present's value, as the frame interpolation's below: the game waits for
            // that value)
            Recording& w = begin_recording(value + 1);
            memory_begin_submission();
            memory_wb_flush_queue();
            memory_end_submission(w.cmd);
            full_barrier(w.cmd);
            submit_recording(w, false);
        }
        if (fg_after) {
            // (its slot is free again once the next submit's value is reached: that one comes after it)
            Recording& g = begin_recording(value + 1);
            interpolated = framegen_record(g.cmd, texture_view(tex, t, nullptr, VK_IMAGE_VIEW_TYPE_2D, ViewUse::Sample),
                                           sw, sh, crop);
            submit_recording(g, false);
        }
        if (interpolated) framegen_queue(value);
        else menu_note_frame(true);   // (the FPS counter's, as frame generation's thread counts what it shows)
        {   // (RX_VK_WAIT_GPU=<frames>: the replay no further ahead of the GPU than that; =0: each
            // present waits for its own frame's GPU work, against one-frame flashes from the CPU rewriting data a pass has yet to
            // read. Not by default here (relink): measured first, it cost up to 10 fps on Windows)
            // (igpu-fix) =0 by default on AMD integrated GPUs: the GPU reads guest memory where it is, and a Radeon 890M ran far
            // enough behind that the game had rewritten its HUD's records by the time a pass read them: icons flashing in the middle
            // of the screen and the minimap drawn with another texture whenever the camera moved, gone with the wait (48-56 fps)
            static const int ahead = getenv("RX_VK_WAIT_GPU") ? atoi(getenv("RX_VK_WAIT_GPU"))
                                     : amd_igpu()
                                         ? (logf("vk: an AMD integrated GPU: each present waits for its frame's GPU work (RX_VK_WAIT_GPU=-1: not)"), 0)
                                         : -1;
            if (ahead == 0) wait_value(value);
            static uint64_t values[8];
            if (ahead > 0) {
                const uint64_t old = values[presents % ahead];
                values[presents % ahead] = value;
                if (old) wait_value(old);
            }
        }
        if (presents % 300 == 0) pipeline_cache_save(false);
        {   // (RX_VK_DUMP_KEY: F9 dumps the next frame, 8 times at most)
            static const bool dump_key = getenv("RX_VK_DUMP_KEY") != nullptr;
            static bool was_down;
            static int key_left = 8;
            const bool down = dump_key && (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
            if (down && !was_down && key_left > 0) {
                key_left--;
                static const int n = getenv("RX_VK_DUMP_KEY_N") ? std::max(1, atoi(getenv("RX_VK_DUMP_KEY_N"))) : 1;
                logf("vk: F9 at present %lld: the next %d frame(s) are dumped", (long long)presents, n);
                dump_request(presents + 1, n);
            }
            was_down = down;
        }
        {   // (RX_VK_DUMP_FILE=<path>: that file appearing dumps the next frame, and is deleted: a test that steers the
            // game live (HOS_INPUT_LIVE) dumps where it stands)
            // (RX_VK_DUMP_MOD=<m>,<r>[,<n>]: the file arms the next n frames (default 2) whose present is r mod m
            // instead: a glitch that comes back every m frames, dumped in its own frame (the flash detector names it))
            static const char* dump_file = getenv("RX_VK_DUMP_FILE");
            static int mod_m = -1, mod_r = 0, mod_n = 2, mod_left = 0;
            if (mod_m < 0) {
                mod_m = 0;
                if (const char* e = getenv("RX_VK_DUMP_MOD")) sscanf(e, "%d,%d,%d", &mod_m, &mod_r, &mod_n);
            }
            if (dump_file && presents % 10 == 0 && GetFileAttributesA(dump_file) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileA(dump_file);
                if (mod_m > 0) {
                    mod_left = std::max(1, mod_n);
                    logf("vk: dump file at present %lld: the next %d frames at %d mod %d are dumped", (long long)presents,
                         mod_left, mod_r, mod_m);
                } else {
                    logf("vk: dump file at present %lld: the next frame is dumped", (long long)presents);
                    dump_request(presents + 1, 1);
                }
            }
            if (mod_left > 0 && (presents + 2) % mod_m == mod_r) {   // (armed at the present before the frame's own)
                mod_left--;
                dump_request(presents + 1, 1);
            }
        }
        // (a shot is read once the GPU reached its frame, at a later present, and written on a thread of its own:
        // waiting for the GPU and encoding the PNG there took the replay ~570 ms a shot, and frequent shots
        // halved the frame rate test runs measured. RX_VK_SHOT_MADE shots are taken at once, as before.)
        static struct { bool on; uint64_t value; int64_t presents; } pending{};
        auto take = [&](uint64_t at_value, int64_t at_present) {
            wait_value(at_value);
            const uint8_t* const sm = (const uint8_t*)shot_maps[at_present & 1];
            auto px = std::make_shared<std::vector<uint8_t>>(sm, sm + (size_t)kShotW * kShotH * 4);
            // (RX_VK_DUMP_BLACK=<n>: a shot with 12-90% pure black pixels in a lit picture, or a green cast over it,
            // dumps the next frame, n times at most: the glitches some scenes show now and then)
            static int black_left = getenv("RX_VK_DUMP_BLACK") ? atoi(getenv("RX_VK_DUMP_BLACK")) : 0;
            if (black_left > 0) {
                const uint8_t* q0 = px->data();
                uint64_t black = 0, white = 0, sum = 0, ch[3] = {};
                const uint64_t n = (uint64_t)kShotW * kShotH;
                for (uint64_t i = 0; i < n; i++) {
                    const uint8_t* q = q0 + i * 4;
                    black += q[0] < 3 && q[1] < 3 && q[2] < 3;
                    white += q[0] > 235 && q[1] > 235 && q[2] > 235;
                    sum += q[0] + q[1] + q[2];
                    ch[0] += q[0], ch[1] += q[1], ch[2] += q[2];
                }
                // (relink: a picture blown out to white, the HUD on it: written as white_<present>.png, 40 of them)
                static int white_left = 40;
                if (at_present > 600 && white * 100 > n * 40 && white_left > 0) {
                    white_left--;
                    logf("vk: present %lld: %.1f%% white pixels, mean %llu %llu %llu", (long long)at_present, 100.0 * white / n,
                         (unsigned long long)(ch[0] / n), (unsigned long long)(ch[1] / n), (unsigned long long)(ch[2] / n));
                    auto w0 = px;
                    const std::string name = std::string(shots) + "/white_" + std::to_string(at_present) + ".png";
                    std::thread([w0, name] { write_png(name.c_str(), w0->data(), kShotW, kShotH); }).detach();
                }
                const bool green = ch[1] * 10 > ch[0] * 12 && ch[1] * 10 > ch[2] * 14 && ch[1] / n > 120;
                if (at_present > 600 && ((black * 8 > n && black * 100 < n * 97 && sum / (n * 3) > 4) || green)) {
                    black_left--;
                    logf("vk: present %lld: %.1f%% black pixels, mean %llu %llu %llu: the next frame is dumped",
                         (long long)at_present, 100.0 * black / n, (unsigned long long)(ch[0] / n),
                         (unsigned long long)(ch[1] / n), (unsigned long long)(ch[2] / n));
                    dump_request(presents + 1);
                }
            }
            // (RX_VK_FLASH=1, with RX_VK_SHOT_EVERY=1: a frame that differs from both its neighbours in a part of the
            // picture where they agree is a one-frame flash: the three are written as flash_<present>_{a,b,c}.png and
            // the next frame is dumped (a few times). The other shots are written every 300th present only.)
            static const bool flash = getenv("RX_VK_FLASH") && atoi(getenv("RX_VK_FLASH")) != 0;
            if (flash) {
                constexpr uint32_t W = 64, H = 36;
                auto small = std::make_shared<std::vector<uint8_t>>(W * H * 3);
                for (uint32_t y = 0; y < H; y++)
                    for (uint32_t x = 0; x < W; x++)
                        for (int ch = 0; ch < 3; ch++) {
                            uint32_t sum = 0;
                            for (uint32_t yy = 0; yy < kShotH / H; yy += 4)
                                for (uint32_t xx = 0; xx < kShotW / W; xx += 4)
                                    sum += (*px)[((size_t)(y * (kShotH / H) + yy) * kShotW + x * (kShotW / W) + xx) * 4 + ch];
                            (*small)[(y * W + x) * 3 + ch] = (uint8_t)(sum / ((kShotH / H / 4) * (kShotW / W / 4)));
                        }
                static std::shared_ptr<std::vector<uint8_t>> sa, sb, pa, pb;
                static int64_t present_b = -1;
                static int flashes_left = 400, dumps_left = getenv("RX_VK_FLASH_DUMPS") ? atoi(getenv("RX_VK_FLASH_DUMPS")) : 6;
                if (sa && sb && present_b == at_present - 1) {
                    // (RX_VK_FLASH_DIFF, RX_VK_FLASH_CELLS: a subtler flash; logged with how many cells went up, and where)
                    static const int fl_diff = getenv("RX_VK_FLASH_DIFF") ? atoi(getenv("RX_VK_FLASH_DIFF")) : 48;
                    static const int fl_cells = getenv("RX_VK_FLASH_CELLS") ? atoi(getenv("RX_VK_FLASH_CELLS")) : 40;
                    int hits = 0, up = 0, minx = W, maxx = -1, miny = H, maxy = -1, peak = 0;
                    uint64_t tab = 0, tac = 0;   // (camera motion: a and c differ as much as either from b; a flash: a ~ c)
                    for (uint32_t i = 0; i < W * H * 3; i++)
                        tab += std::abs((*sa)[i] - (*sb)[i]), tac += std::abs((*sa)[i] - (*small)[i]);
                    for (uint32_t i = 0; i < W * H; i++) {
                        int dab = 0, dbc = 0, dac = 0;
                        for (int ch = 0; ch < 3; ch++) {
                            dab = std::max(dab, std::abs((*sa)[i * 3 + ch] - (*sb)[i * 3 + ch]));
                            dbc = std::max(dbc, std::abs((*sb)[i * 3 + ch] - (*small)[i * 3 + ch]));
                            dac = std::max(dac, std::abs((*sa)[i * 3 + ch] - (*small)[i * 3 + ch]));
                        }
                        if (dab > fl_diff && dbc > fl_diff && dac < fl_diff / 3) {
                            hits++;
                            up += (*sb)[i * 3 + 1] > (*sa)[i * 3 + 1];
                            peak = std::max(peak, dab);
                            const int cx = (int)(i % W), cy = (int)(i / W);
                            minx = std::min(minx, cx), maxx = std::max(maxx, cx);
                            miny = std::min(miny, cy), maxy = std::max(maxy, cy);
                        }
                    }
                    // (RX_VK_FLASH_REGION=<level>: also while the picture moves, when the cells' test cannot hold: a 16x9 block of
                    // the picture whose mean brightness jumps by the level and comes back the next frame)
                    static const int fl_region = getenv("RX_VK_FLASH_REGION") ? atoi(getenv("RX_VK_FLASH_REGION")) : 0;
                    int region_hits = 0, region_peak = 0, region_at = -1;
                    if (fl_region)
                        for (uint32_t ry = 0; ry < 9; ry++)
                            for (uint32_t rx = 0; rx < 16; rx++) {
                                int m[3] = {0, 0, 0};
                                for (uint32_t y = ry * 4; y < ry * 4 + 4; y++)
                                    for (uint32_t x = rx * 4; x < rx * 4 + 4; x++) {
                                        const size_t o = (y * W + x) * 3 + 1;
                                        m[0] += (*sa)[o], m[1] += (*sb)[o], m[2] += (*small)[o];
                                    }
                                const int ab = (m[1] - m[0]) / 16, cb = (m[1] - m[2]) / 16, ac = std::abs(m[0] - m[2]) / 16;
                                if (((ab > fl_region && cb > fl_region) || (ab < -fl_region && cb < -fl_region)) &&
                                    ac * 2 < std::min(std::abs(ab), std::abs(cb))) {
                                    region_hits++;
                                    if (std::abs(ab) > std::abs(region_peak)) region_peak = ab, region_at = (int)(ry * 16 + rx);
                                }
                            }
                    if (region_hits && flashes_left > 0)
                        logf("vk: region flash at present %lld: %d regions, peak %+d at region %d,%d", (long long)present_b, region_hits,
                             region_peak, region_at % 16, region_at / 16);
                    if (((hits >= fl_cells && tac * 2 < tab) || region_hits) && flashes_left > 0) {
                        flashes_left--;
                        logf("vk: flash at present %lld: %d of %u cells differ from both neighbours, %d brighter, peak %d, "
                             "cells %d,%d-%d,%d (now present %lld, texture frame %llu)", (long long)present_b, hits, W * H, up,
                             peak, minx, miny, maxx, maxy, (long long)presents, (unsigned long long)texture_frame_no());
                        const std::string base = std::string(shots) + "/flash_" + std::to_string(present_b);
                        auto a0 = pa, b0 = pb, c0 = px;
                        std::thread([a0, b0, c0, base] {
                            write_png((base + "_a.png").c_str(), a0->data(), kShotW, kShotH);
                            write_png((base + "_b.png").c_str(), b0->data(), kShotW, kShotH);
                            write_png((base + "_c.png").c_str(), c0->data(), kShotW, kShotH);
                        }).detach();
                        if (dumps_left > 0) dumps_left--, dump_request(presents + 1);
                        static int records_left = 12;   // (RX_VK_FLASH_RECORD: the draws around it)
                        const uint64_t tf = (uint64_t)(present_b + (int64_t)texture_frame_no() - presents);
                        probe_log(tf);
                        if (records_left > 0) records_left--, draw_records_log(tf - 1, tf + 1), pass_traces_log(tf - 1, tf + 1);
                    }
                }
                sa = sb, pa = pb, sb = small, pb = px, present_b = at_present;
                if (at_present % 300) return;
            }
            std::string path = std::string(shots) + "/vk_" + std::to_string(1000000 + at_present).substr(1) + ".png";
            std::thread([px, path, at_present] {
                write_png(path.c_str(), px->data(), kShotW, kShotH);
                logf("vk: present %lld written to %s", (long long)at_present, path.c_str());
            }).detach();
        };
        if (pending.on && (shot || completed() >= pending.value)) take(pending.value, pending.presents), pending.on = false;
        if (shot && made_src && made_map) {
            take(value, presents);
            char path[1024];
            snprintf(path, sizeof path, "%s/vk_%06lld_made.png", shots, (long long)presents);
            write_png(path, (const uint8_t*)made_map, kShotW, kShotH);
        } else if (shot) {
            pending = {true, value, presents};
        }
        log_frame_stats();
    }
    // (relink: presents_shown, host/nn_vi.c's pace for HOS_FPS_CAP: counted once the display took the frame, or at once
    // when nothing waits for a display: no window, or the made frames' own display thread)
    if (dev.offscreen || interpolated) { presents_shown.fetch_add(1, std::memory_order_release); return; }
    present_image(src, sw, sh, crop, direct_view, must_sample);
    presents_shown.fetch_add(1, std::memory_order_release);
}

} // namespace

// (relink) RX_VK_FRAMELOG=<file>: every frame shown, the game's and the made ones, as they go to the screen, 320x180, while
// <file>.go exists (scripts/framelog.py finds the flashes). Taken at the last step and written on a thread of its own, so
// that the game keeps its speed: a shot of every frame at 1280x720 held it at 30 fps, where the flashes may not show.
// A record: u64 time (ns), u32 sequence, u32 kind (0 the game's, 1 made), 320x180 RGBA.
void exposure_log_dump(const char* why);   // (vk_draw.cpp)
void probe_dump_all(const char* why);
bool probe_serial();
namespace {
constexpr uint32_t kLogW = 320, kLogH = 180;
const char* framelog_path() {
    static const char* p = getenv("RX_VK_FRAMELOG");
    return p;
}
struct LogSlot {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    bool used = false;
    int64_t at = 0;
    uint32_t seq = 0, kind = 0;
};
LogSlot log_slots[3];
VkImage log_image = VK_NULL_HANDLE;
VmaAllocation log_image_alloc = nullptr;
std::mutex log_mu;
std::condition_variable log_cv;
std::deque<std::vector<uint8_t>> log_queue;
bool framelog_ready() {
    static int state = 0;
    if (state) return state > 0;
    state = -1;
    if (!framelog_path()) return false;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {kLogW, kLogH, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!create_image(ci, log_image, log_image_alloc)) return false;
    for (LogSlot& l : log_slots)
        if (!create_buffer_cached((uint64_t)kLogW * kLogH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, l.buf, l.alloc, &l.map)) return false;
    std::thread([] {
        SetThreadDescription(GetCurrentThread(), L"mkw_vk frame log");
        FILE* f = fopen(framelog_path(), "wb");
        for (;;) {
            std::vector<uint8_t> rec;
            {
                std::unique_lock lk(log_mu);
                log_cv.wait(lk, [] { return !log_queue.empty(); });
                rec = std::move(log_queue.front());
                log_queue.pop_front();
            }
            if (f) fwrite(rec.data(), 1, rec.size(), f), fflush(f);
        }
    }).detach();
    logf("vk: the frame log writes every frame shown to %s", framelog_path());
    state = 1;
    return true;
}
bool framelog_on() {
    static bool on = false;
    static int64_t next = 0;
    if (!framelog_path()) return false;
    const int64_t now = prof_now();
    if (now >= next) {
        next = now + 250000000;
        const std::string go = std::string(framelog_path()) + ".go";
        on = GetFileAttributesA(go.c_str()) != INVALID_FILE_ATTRIBUTES;
    }
    return on && framelog_ready();
}
void framelog_collect(int slot) {
    LogSlot& l = log_slots[slot];
    if (!l.used) return;
    l.used = false;
    std::vector<uint8_t> rec(16 + (size_t)kLogW * kLogH * 4);
    std::memcpy(rec.data(), &l.at, 8);
    std::memcpy(rec.data() + 8, &l.seq, 4);
    std::memcpy(rec.data() + 12, &l.kind, 4);
    std::memcpy(rec.data() + 16, l.map, (size_t)kLogW * kLogH * 4);
    {   // (a picture blown out to white: what the exposure was)
        const uint8_t* q = rec.data() + 16;
        uint64_t sum = 0;
        const size_t n = (size_t)kLogW * kLogH;
        for (size_t i = 0; i < n; i += 7) sum += q[i * 4 + 1];
        const uint64_t mean = sum / (n / 7 + 1);
        static uint64_t last_mean;
        if (mean > 225 && last_mean < 215 && l.kind == 0) {
            logf("vk: white frame: frame log sequence %u, present %lld, brightness %llu after %llu", l.seq, (long long)presents,
                 (unsigned long long)mean, (unsigned long long)last_mean);
            char line[700];
            int n2 = snprintf(line, sizeof line, "vk: white detail: textures made by present (now %lld):", (long long)made_ring_present);
            for (int k = 30; k >= 0 && n2 < 660; k--) {
                const int64_t at = made_ring_present - k;
                const uint64_t a = made_ring[(at - 1) & 31], b = made_ring[at & 31];
                if (b > a) n2 += snprintf(line + n2, sizeof line - n2, " -%d:%llu", k, (unsigned long long)(b - a));
            }
            logf("%s", line);
            exposure_log_dump("white frame");
            probe_dump_all("white frame");
        }
        if (l.kind == 0 && mean * 2 < last_mean && last_mean > 40) {   // (a picture gone dark for a frame, the HUD on it)
            static int dark_left = 6;
            if (dark_left > 0) {
                dark_left--;
                logf("vk: dark frame: frame log sequence %u, present %lld, brightness %llu after %llu", l.seq, (long long)presents,
                     (unsigned long long)mean, (unsigned long long)last_mean);
                char name[32];
                snprintf(name, sizeof name, "cond_%d.txt", dark_left);
                if (FILE* o = fopen(name, "w")) {
                    for (uint32_t i = 0; i < (1 << 15); i++) {
                        const CondNote& c = cond_ring[(cond_ring_at + i) % (1 << 15)];
                        if (c.addr)
                            fprintf(o, "%lld %#llx %d %llu %llu %d%c", (long long)c.present, (unsigned long long)c.addr, c.mode,
                                    (unsigned long long)c.x, (unsigned long long)c.y, c.on ? 1 : 0, 10);
                    }
                    fclose(o);
                }
                exposure_log_dump("dark frame");
                probe_dump_all("dark frame");
                snprintf(name, sizeof name, "dark_%d_passes.txt", dark_left);   // (RX_VK_PASS_TRACE=1; a file: pass_traces_write)
                pass_traces_write(name, texture_frame_no() - 7, texture_frame_no());
            }
        }
        if (l.kind == 0) last_mean = mean;
        {   // (relink, 12/11, diagnostic, RX_VK_PASS_TRACE=1) the passes around an upload over a wide image the GPU drew
            // (vk_texture.cpp texture_touch): two frames after it, upl_<frame>_passes.txt, eight times a run at most
            static uint64_t dumped_for;
            static int left = 8;
            const uint64_t at = texture_upload_over_drawn_frame();
            if (at && at != dumped_for && left > 0 && texture_frame_no() >= at + 2) {
                dumped_for = at, left--;
                char name[48];
                snprintf(name, sizeof name, "upl_%llu_passes.txt", (unsigned long long)at);
                pass_traces_write(name, at - 3, at + 1);
            }
        }
    }
    static const bool drop = getenv("RX_VK_FRAMELOG_DROP") != nullptr;
    if (drop) return;
    std::lock_guard lk(log_mu);
    if (log_queue.size() < 512) log_queue.push_back(std::move(rec));
    log_cv.notify_one();
}
} // namespace
std::atomic<uint32_t> present_kind{0};   // (vk_framegen.cpp: 1 while a made frame goes out)

// (relink) One thread in here at a time; the queue's own lock (dev.present_mu, the replay's submits take it too) is held only
// for the submit and the present. Held over vkAcquireNextImageKHR and the fence, it stopped the replay's submits for as long as
// the swapchain had no image free, twice a frame with frame interpolation.
std::mutex present_image_mu;

// (relink) The swapchain image waited for on the CPU, not on the replay's queue. AMD's Windows driver returns from
// vkAcquireNextImageKHR at once and leaves the whole wait to the acquire's semaphore; the present's copy waited for it on the
// queue every submission of the game's work goes to, so a window the system stopped presenting (Alt+Tab, OBS in front) held the
// whole replay until the hang watch ended the game. Now the acquire signals a fence, the CPU waits for it (up to 250 ms) before
// the copy is recorded, and the copy's submit waits for nothing. An image not back in time is kept (held): the frame is not shown,
// the game goes on, and each later present looks at the same image again, without waiting and without a second acquire, and
// copies into it once it is free. On by default for AMD on Windows only; RX_VK_PRESENT_FENCE=1: on every driver, =0: off
static bool present_fence_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_PRESENT_FENCE");
        bool v;
#ifdef _WIN32
        v = dev.props.vendorID == 0x1002;
#else
        v = false;
#endif
        if (e) v = atoi(e) != 0;
        logf("vk: the swapchain image is waited for %s (RX_VK_PRESENT_FENCE=%d: %s)", v ? "on the CPU, with a fence" : "on the GPU, with a semaphore",
             v ? 0 : 1, v ? "the semaphore" : "the fence");
        return v;
    }();
    return on;
}
static VkFence acquire_fence = VK_NULL_HANDLE;
static struct { bool held = false; uint32_t index = 0; VkSwapchainKHR swapchain = VK_NULL_HANDLE; } held_image;
/// Whether the acquire's fence is signaled (waiting up to ns); reset for the next acquire when it is
static bool acquire_fence_free(uint64_t ns) {
    if (!acquire_fence) return false;
    if (vkWaitForFences(dev.device, 1, &acquire_fence, VK_TRUE, ns) != VK_SUCCESS) return false;
    vkResetFences(dev.device, 1, &acquire_fence);
    return true;
}
/// A fence that is unsignaled and free for an acquire (made here the first time, and again after a held image's was let go)
static bool acquire_fence_ready() {
    if (acquire_fence) return true;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    return vkCreateFence(dev.device, &fi, nullptr, &acquire_fence) == VK_SUCCESS;
}
/// The held image's swapchain is gone: let it go. Its fence may never be signaled now, so it is left alone (not destroyed: the
/// presentation engine may still signal it) and a new one is made at the next acquire
static void held_image_drop() {
    held_image.held = false;
    if (!acquire_fence_free(0)) acquire_fence = VK_NULL_HANDLE;
}

static bool present_one(VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImageView view, bool first_of_frame,
                        bool must_sample);
void present_image(VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImageView view, bool must_sample) {
    std::lock_guard lk(present_image_mu);
    if (const uint64_t want = dev.swap_resize.exchange(0, std::memory_order_acquire)) {   // (the window was resized: main's resize)
        std::lock_guard qk(dev.present_mu);
        create_swapchain((uint32_t)(want >> 32), (uint32_t)want);
    } else if (reflex_swapchain_stale()) {   // (NVIDIA Reflex turned on or off: its latency mode is the swapchain's)
        std::lock_guard qk(dev.present_mu);
        create_swapchain(dev.swap_extent.width, dev.swap_extent.height);
    }
    if (src) {   // (the Window scaling filter's row: whether the window is the picture's size. Only the game's frames and the
                 // made ones: the start-up screen (no src) is drawn at the window's own size, which made the row read "Not
                 // needed" while the game's output was another size; until the first frame the size is not known: needed)
        const bool cropped = crop && crop[2] > 0 && crop[3] > 0;
        menu_note_present_sizes(cropped ? (uint32_t)crop[2] : sw, cropped ? (uint32_t)crop[3] : sh, dev.swap_extent.width,
                                dev.swap_extent.height);
    }
    menu_tick();
    // (relink) The "30, smooth" frame rate (low_cap_repeats, vk_main.cpp): the game's frame presented that many times on the
    // vsynced swapchain, each present one refresh, so every frame is on screen for the same time (D3D's sync interval 2). The
    // acquires of the repeats wait for the display, which is what paces the replay, and through presents_shown the game
    const int repeats = src && present_kind.load() == 0 ? low_cap_repeats() : 1;
    for (int rep = 0; rep < repeats; rep++)
        if (!present_one(src, sw, sh, crop, view, rep == 0, must_sample)) break;
}
static bool present_one(VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImageView view, bool first_of_frame,
                        bool must_sample) {
    Frame& f = frames[frame_index];
    const int log_slot = frame_index;
    frame_index = (frame_index + 1) % 3;
    if (!f.unsubmitted) vkWaitForFences(dev.device, 1, &f.done, VK_TRUE, UINT64_MAX);
    f.unsubmitted = false;
    framelog_collect(log_slot);
    uint32_t index = 0;
#ifdef _WIN32
    const uint64_t acquire_timeout = UINT64_MAX;
#else
    // (linux: a Wayland compositor gives no image back while the window cannot be seen: its screen asleep, another workspace. A wait
    // without end there held the presentation thread, and with it the game, until the screen came back. 100 ms, then the window is
    // taken as not shown: frames are not waited for and not shown, and the game goes on at its speed, as on Windows, until an image
    // comes back)
    static bool unseen = false;
    const uint64_t acquire_timeout = unseen ? 0 : 100000000ull;
#endif
    const bool fence_mode = present_fence_on();
    if (fence_mode && held_image.held && held_image.swapchain != dev.swapchain) held_image_drop();   // (its swapchain is gone)
    const bool was_held = fence_mode && held_image.held;
    if (fence_mode && !was_held && !acquire_fence_ready()) return false;   // (no fence to acquire with: the frame is not shown)
    VkResult res = VK_SUCCESS;
    const auto acq0 = std::chrono::steady_clock::now();
    if (was_held) index = held_image.index;   // (acquired at an earlier present and not free then: no other acquire meanwhile)
    else if (fence_mode) res = vkAcquireNextImageKHR(dev.device, dev.swapchain, acquire_timeout, VK_NULL_HANDLE, acquire_fence, &index);
    else res = vkAcquireNextImageKHR(dev.device, dev.swapchain, acquire_timeout, f.acquired, VK_NULL_HANDLE, &index);
    {   // (0.7.9.4, RX_VK_SUBMIT_STATS=1, diagnostic: how long the presenting thread waits in the acquire, every 1000 presents)
        static const bool stats = getenv("RX_VK_SUBMIT_STATS") != nullptr;
        if (stats) {
            static int64_t n, over1;
            static double total, worst;
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - acq0).count();
            n++, total += ms, worst = std::max(worst, ms), over1 += ms > 1.0;
            if (n % 1000 == 0) {
                logf("vk: acquires: %lld, %.3f ms on average, %lld over 1 ms, longest %.2f ms (%s; since the last line)", (long long)n,
                     total / 1000, (long long)over1, worst, fence_mode ? "fence" : "semaphore");
                total = 0, worst = 0, over1 = 0;
            }
        }
    }
#ifndef _WIN32
    if (res == VK_TIMEOUT || res == VK_NOT_READY) {
        if (!unseen) logf("vk: the window is not shown (no image back in 100 ms): frames are not shown until it is");
        unseen = true;
        return false;
    }
    if (unseen && (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)) {
        unseen = false;
        logf("vk: the window is shown again");
    }
#endif
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        std::lock_guard qk(dev.present_mu);
        create_swapchain(dev.swap_extent.width, dev.swap_extent.height);
        return false;
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) return false;
    if (fence_mode) {   // (the image free before any work for it goes to the queue; a held one is only looked at)
        if (!acquire_fence_free(was_held ? 0 : 250000000ull)) {
            static int said;
            if (!was_held && said++ < 16)
                logf("vk: the window's image was not given back in 250 ms (window hidden?): frames are not shown until it is (RX_VK_PRESENT_FENCE=0: wait on the GPU)");
            held_image = {true, index, dev.swapchain};
            return false;
        }
        static int said_back;
        if (was_held && said_back++ < 16) logf("vk: the window's image was given back: frames are shown again");
        held_image.held = false;
    }
    vkResetFences(dev.device, 1, &f.done);
    vkResetCommandPool(dev.device, f.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f.cmd, &bi);
    VkImage dst = dev.swap_images[index];
    checkpoint_note(f.cmd, (uint64_t)presents, 'P', "start: swapchain image %u of %ux%u, source image %p %ux%u, view %p", index,
                    dev.swap_extent.width, dev.swap_extent.height, (void*)src, sw, sh, (void*)view);
    full_barrier(f.cmd);   // (after the game's work for the frame: earlier submits on this queue)
    image_barrier(f.cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const bool preserve_stretch = host && host->aspect_ratio && host->aspect_ratio() > 1.0f;
    const PresentRect rect = present_rect(sw, sh, crop, dev.swap_extent.width, dev.swap_extent.height, preserve_stretch);
    const bool has_bars = rect.x || rect.y || rect.w != dev.swap_extent.width || rect.h != dev.swap_extent.height;
    if (has_bars) {
        const VkClearColorValue black{0.0f, 0.0f, 0.0f, 1.0f};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        // The following blit overlaps the clear in the content rectangle.
        image_barrier(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    checkpoint_note(f.cmd, (uint64_t)presents, 'P', "before the picture's blit or scaling (bars %d, rect %d,%d %ux%u)", has_bars ? 1 : 0,
                    (int)rect.x, (int)rect.y, (unsigned)rect.w, (unsigned)rect.h);
    if (const VkImage scaled = src && view ? framegen_scale(f.cmd, view, src, sw, sh, crop, rect.w, rect.h, must_sample) : VK_NULL_HANDLE) {
        blit_crop_to_rect(f.cmd, scaled, rect.w, rect.h, nullptr, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, rect);
    } else if (src) {
        blit_crop_to_rect(f.cmd, src, sw, sh, crop, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, rect);
    } else {
        const VkClearColorValue black{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    }
    checkpoint_note(f.cmd, (uint64_t)presents, 'P', "after the picture's blit, before the frame log's copy (%s)", src && framelog_on() ? "on" : "off");
    if (first_of_frame && src && framelog_on()) {
        static uint32_t seq;
        LogSlot& l = log_slots[log_slot];
        image_barrier(f.cmd, log_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        blit_crop(f.cmd, src, sw, sh, crop, log_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kLogW, kLogH);
        image_barrier(f.cmd, log_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kLogW, kLogH, 1}};
        vkCmdCopyImageToBuffer(f.cmd, log_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, l.buf, 1, &c);
        l.used = true, l.at = prof_now(), l.seq = seq++, l.kind = present_kind.load();
    }
    checkpoint_note(f.cmd, (uint64_t)presents, 'P', "before the menu and overlay");
    menu_record(f.cmd, dst, log_slot, dev.swap_extent.width, dev.swap_extent.height);
    checkpoint_note(f.cmd, (uint64_t)presents, 'P', "after the menu and overlay, before the swapchain image's last barrier");
    image_barrier(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    checkpoint_note(f.cmd, (uint64_t)presents, 'P', "END of the present's command buffer");
    vkEndCommandBuffer(f.cmd);
    // after the image's acquisition. (Not on the timeline: one queue runs submits in order, and a wait for a value
    // another thread had counted but not yet submitted blocked the queue for good)
    VkSemaphoreSubmitInfo waits[1] = {{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    waits[0].semaphore = f.acquired;
    waits[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = dev.swap_rendered[index];
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cb.commandBuffer = f.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = fence_mode ? 0 : 1;   // (fence mode: the image was free before the copy was recorded, no GPU wait)
    si.pWaitSemaphoreInfos = waits;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cb;
    si.signalSemaphoreInfoCount = 1;
    si.pSignalSemaphoreInfos = &signal;
    std::unique_lock qk(dev.present_mu);
    if (!pend.cbs.empty()) flush_reason = FR_PRESENT;
    queue_flush_locked();
    static int64_t presents_counted, st_flushes0, st_cbs0, r0[FR_COUNT];
    if (st_flushes && ++presents_counted % 120 == 0) {
        logf("vk: batched submits: %lld flushes, %.1f command buffers each, over 120 presents; by reason: poll %lld, wait %lld, "
             "slot %lld, present %lld, cap %lld, value %lld, other %lld", (long long)(st_flushes - st_flushes0),
             (double)(st_batched_cbs - st_cbs0) / std::max<int64_t>(1, st_flushes - st_flushes0),
             (long long)(st_reason[FR_POLL] - r0[FR_POLL]), (long long)(st_reason[FR_WAIT] - r0[FR_WAIT]),
             (long long)(st_reason[FR_SLOT] - r0[FR_SLOT]), (long long)(st_reason[FR_PRESENT] - r0[FR_PRESENT]),
             (long long)(st_reason[FR_CAP] - r0[FR_CAP]), (long long)(st_reason[FR_VALUE] - r0[FR_VALUE]),
             (long long)(st_reason[FR_OTHER] - r0[FR_OTHER]));
        st_flushes0 = st_flushes, st_cbs0 = st_batched_cbs;
        std::memcpy(r0, st_reason, sizeof r0);
    }
    reflex_submit_ends();
    DriverTurn turn;   // (through the present below: vk_vma.cpp reap_wait_turn)
    const VkResult blit_res = vkQueueSubmit2(dev.queue, 1, &si, f.done);
    // (relink) The present below waits for the semaphore this submit signals: with the submit refused it waited for a signal that
    // never came, on the presents' own queue, where nothing else notices. This frame is not shown (RX_VK_PRESENT_CHECK=0: as before)
    static const bool check = !(getenv("RX_VK_PRESENT_CHECK") && atoi(getenv("RX_VK_PRESENT_CHECK")) == 0);
    if (check && blit_res != VK_SUCCESS) {
        f.unsubmitted = true;
        static int refused;
        if (refused++ < 8) logf("vk: the present's blit submit failed (VkResult %d): this frame is not shown", (int)blit_res);
        if (blit_res == VK_ERROR_DEVICE_LOST) checkpoints_report();
        return false;
    }
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.pNext = reflex_present_id(nullptr);   // (NVIDIA Reflex: the frame's present id, and its present's markers)
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &dev.swap_rendered[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &dev.swapchain;
    pi.pImageIndices = &index;
    // (relink) vkQueuePresentKHR blocked a quarter of the display thread's time with frame interpolation at 4x (a 14700K and an
    // RTX 5070 Ti), and with the queue's lock held there the game's main thread waited ~9% of its time and the presentation thread
    // ~15% to submit. With a queue of their own (dev.present_queue, a compute family's: vk_main.cpp create_device) the presents go
    // out with the submits' lock let go: the blit above signals swap_rendered on the replay's queue (submitted already, as a binary
    // semaphore's wait needs). (Waiting for the blit's fence before the present, with the lock let go, was worse.)
    if (dev.present_queue && !reflex_use_main_queue()) {
        qk.unlock();
        std::lock_guard pq(dev.present_queue_mu);
        res = vkQueuePresentKHR(dev.present_queue, &pi);
    } else {
        res = vkQueuePresentKHR(dev.queue, &pi);
    }
    reflex_presented();
    if (check && res == VK_ERROR_DEVICE_LOST) checkpoints_report();   // (on the presents' own queue this is where a lost device first shows)
    if (res < 0 && res != VK_ERROR_OUT_OF_DATE_KHR) {   // (a present that failed: said, a few times)
        static int logged;
        if (logged++ < 8) logf("vk: present failed (VkResult %d%s)", (int)res, dev.present_queue ? ", on the presents' own queue" : "");
    }
    {   // (RX_VK_FRAME_LOG=<file>: one CSV line a present: frame, seconds since the first, frame time in ms. Frame
        // pacing on the Steam Deck, where MangoHud's log stays empty under gamescope)
        static FILE* fl = getenv("RX_VK_FRAME_LOG") ? std::fopen(getenv("RX_VK_FRAME_LOG"), "w") : nullptr;
        static std::chrono::steady_clock::time_point first, prev;
        static uint64_t frames;
        if (fl && first_of_frame) {   // (relink: a game frame's first present only: its repeats are the display's, not the game's)
            const auto t = std::chrono::steady_clock::now();
            if (!frames) first = prev = t, std::fputs("frame,time_s,frametime_ms\n", fl);
            std::fprintf(fl, "%llu,%.4f,%.3f\n", (unsigned long long)frames, std::chrono::duration<double>(t - first).count(),
                         std::chrono::duration<double, std::milli>(t - prev).count());
            prev = t;
            if (++frames % 60 == 0) std::fflush(fl);
        }
    }
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
        if (!qk.owns_lock()) qk.lock();
        create_swapchain(dev.swap_extent.width, dev.swap_extent.height);
        return false;
    }
    return res >= 0;
}


namespace {

void set_texture_pool_size(int) {}
void read_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, uint8_t* dst, uint64_t row,
                 uint64_t img) {
    finish();   // (what the submits before it wrote)
    std::lock_guard lk(replay_mu);
    {   // (RX_VK_LOG_READ_TEXELS=1: the CPU reading textures back, 200 lines: are they ones the GPU wrote?)
        static const bool log_reads = getenv("RX_VK_LOG_READ_TEXELS") != nullptr;
        static int logged;
        if (log_reads && t && logged < 200) {
            logged++;
            Texture* tex = texture_get(t, false);
            logf("vk: ReadTexels %#llx %ux%ux%u NVN %#x level %u layer %u region (%d,%d,%d %dx%dx%d) row %llu: %s", (unsigned long long)t->gpu,
                 t->d.width, t->d.height, t->d.depth, t->d.format, level, layer0, r ? r->xoffset : 0, r ? r->yoffset : 0,
                 r ? r->zoffset : 0, r ? r->width : 0, r ? r->height : 0, r ? r->depth : 0, (unsigned long long)row,
                 !tex ? "no image" : tex->gpu_written ? (tex->released ? "rendered, finalized" : "RENDERED (guest memory is stale)")
                                                     : "uploaded");
        }
    }
    texture_read_texels(t, level, layer0, r, dst, row, img, false);
}
/// (host: virtual pages [gpu, gpu + size) are about to be unmapped or remapped) what the GPU wrote into textures there
/// goes into their memory first, as on the console, where it is there all along (vk_texture.cpp, texture_flush_to_guest)
bool replay_behind();
void vmap_changing(uint64_t gpu, uint64_t size) {
    if (!size) return;
    static const bool log_calls = getenv("RX_VK_LOG_VMAP_CHANGING") != nullptr;   // (each call, 300 lines)
    static std::atomic<int> logged{0};
    // (the list of GPU-written textures is complete only once the replay has caught up: MK World unmaps a tile's pool
    // a frame or two after it submitted the drawing, which the replay may not have recorded yet)
    const bool listed = texture_gpu_written_in(gpu, size);
    bool behind = false, listed_after = listed;
    if (!listed) {
        behind = replay_behind();
        if (behind) {
            wait_queue_empty();
            listed_after = texture_gpu_written_in(gpu, size);
        }
    }
    if (log_calls && logged++ < 300)
        logf("vk: vmap changing %#llx..%#llx: listed %d, replay behind %d, listed after %d", (unsigned long long)gpu,
             (unsigned long long)(gpu + size), (int)listed, (int)behind, (int)listed_after);
    if (!listed_after) return;
    wait_queue_empty();   // (the work the game recorded before: submitted)
    std::lock_guard lk(replay_mu);
    const int n = texture_flush_to_guest(gpu, size);
    if (log_calls && logged < 300) logf("vk: vmap changing %#llx: %d written back", (unsigned long long)gpu, n);
}
void write_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, const uint8_t* src,
                  uint64_t row, uint64_t img) {
    finish();   // (after the submits before it read the texture)
    std::lock_guard lk(replay_mu);
    texture_read_texels(t, level, layer0, r, const_cast<uint8_t*>(src), row, img, true);
}
void stats(int64_t* draws, int64_t* skipped, int64_t* pipelines) {
    int64_t v[4] = {0, 0, 0, 0};
    draw_stats(&v[0], &v[1], &v[2], &v[3]);
    if (draws) *draws = v[0];
    if (skipped) *skipped = v[1];
    if (pipelines) *pipelines = v[3];
}
void register_texture_locked(int id, const nvn_tex* t, const nvn_view* v) { register_texture(id, t, v); }
void do_program_released(const nvn_prog* p) {
    std::lock_guard lk(replay_mu);   // (the replay may be translating it)
    program_released(p);
    eager_graphics_released(p);   // (relink, 0.7.9.3: the pipelines made ahead for it that no draw took)
}

// ---- the replay thread (RX_VK_ASYNC=0: none) ----
// The game's submits and presents are queued and replayed by a thread of the back end's own, so the game's thread
// (MKW's Presentation Thread, 70% busy replaying before) goes on with its frame while the last one is recorded. As on
// the console, where the GPU reads the commands and the memory they name after the submit: the host resolves the
// deferred bindings at the submit and keeps the recordings until rx_nvn_replayed() passes them (nvn_native.c), and
// a fence value is handed out at the submit, signalled when the replay's submission completes. At most two presents
// wait: the game is held at that when the replay falls behind. Finalized textures and programs are queued too, in
// order with the work that may still use them.
enum JobKind { JOB_SUBMIT, JOB_PRESENT, JOB_TEXTURE_RELEASED, JOB_PROGRAM_RELEASED, JOB_REGISTER_TEXTURE, JOB_REGISTER_SAMPLER,
               JOB_EVENT_SIGNAL };
struct Job {
    JobKind kind;
    std::vector<uint64_t> handles;
    nvn_tex tex;
    bool has_tex = false;
    int id = 0;                 // (a registration's slot, its view and sampler)
    nvn_view view{};
    bool has_view = false;
    nvn_samp_par samp{};
    uint64_t ev_gpu = 0;        // (a CPU signal: the event and its value)
    uint32_t ev_value = 0;
    uint64_t value = 0;         // (a submit's or present's timeline value: its fence, handed out as it came)
    uint64_t queue = 0;         // (a submit's queue)
    int crop[4] = {0, 0, 0, 0};
    bool has_crop = false;
    nvn_prog prog;
    std::chrono::steady_clock::time_point queued;
};
std::mutex q_mu;
std::condition_variable q_cv, q_space, q_idle;
std::deque<Job> q_jobs;
int q_presents = 0;
bool q_busy = false;
int presents_ahead() {   // (RX_VK_PRESENTS_AHEAD=<n>: how many presents the game may hand over ahead of the replay)
    static const int n = std::clamp(getenv("RX_VK_PRESENTS_AHEAD") ? atoi(getenv("RX_VK_PRESENTS_AHEAD")) : 2, 1, 8);
    return n;
}

bool async_on() {
    // (relink: off by default. OoT rewrites double-buffered data right after a submit with no fence, which lands
    // inside a replay running behind (TotK Recomp's reason to replay on the submitting thread): whole-screen white or
    // black frames, 28 per 1000 gameplay frames, against 1.3 synchronous, at the same frame rate. RX_VK_ASYNC=1: on)
    static const bool on = getenv("RX_VK_ASYNC") && atoi(getenv("RX_VK_ASYNC")) != 0;
    return on;
}

void replay_thread_main() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk replay");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    // (on the core the host keeps free of the game's threads, hos_reserved_cpus: its last physical one)
    if (host->reserved_cpus) {
        if (const uint64_t m = host->reserved_cpus()) {
            SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)m);
            logf("vk: the replay thread runs on logical processors %#llx, kept from the game's threads", (unsigned long long)m);
        }
    }
    for (;;) {
        Job j;
        bool have = false;
        {
            std::unique_lock lk(q_mu);
            if (blocked_n.load())   // (a queue stopped at a wait: the next job, or on without it after a while)
                q_cv.wait_until(lk, blocked_since + std::chrono::milliseconds(hold_ms()),
                                [] { return !q_jobs.empty() || drain_waiters.load() > 0; });
            else
                q_cv.wait(lk, [] { return !q_jobs.empty(); });
            if (!q_jobs.empty()) j = std::move(q_jobs.front()), q_jobs.pop_front(), have = true;
            q_busy = true;
        }
        if (blocked_n.load()) {   // (stopped ones: on now when another thread waits for the replay, or stopped too long)
            if (!have && drain_waiters.load() > 0) drain(2);   // (the jobs before its wait done)
            else if (std::chrono::steady_clock::now() >= blocked_since + std::chrono::milliseconds(hold_ms())) drain(3);
        }
        if (!have) {
            update_blocked();
            std::lock_guard lk(q_mu);
            q_busy = false;
            if (q_jobs.empty() && !blocked_n.load()) q_idle.notify_all();
            continue;
        }
        // (RX_VK_TIMELINE: one frame's jobs every 240 presents: when the game handed each over, how long it waited
        // for the replay thread, how long it took, its draws; the present's time is 0)
        static const bool timeline = getenv("RX_VK_TIMELINE") != nullptr;
        static const bool timeline_late = timeline && atoi(getenv("RX_VK_TIMELINE")) >= 2;
        const auto t_start = std::chrono::steady_clock::now();
        int64_t d0 = 0, x;
        if (timeline) draw_stats(&d0, &x, &x, &x);
        switch (j.kind) {
        case JOB_SUBMIT: submit_job(j.handles, j.value, j.queue); break;
        case JOB_PRESENT:   // (the frame's work whole before it is shown)
            drain(0);
            present_value = j.value;
            do_present(j.has_tex ? &j.tex : nullptr, j.has_crop ? j.crop : nullptr);
            break;
        case JOB_TEXTURE_RELEASED:   // (after the stopped work that may use it)
            drain(1);
            do_texture_released(&j.tex);
            break;
        case JOB_PROGRAM_RELEASED:
            drain(1);
            do_program_released(&j.prog);
            break;
        case JOB_REGISTER_TEXTURE: register_texture_copy(j.id, j.tex, j.has_view ? &j.view : nullptr); break;
        case JOB_REGISTER_SAMPLER: register_sampler_copy(j.id, j.samp); break;
        case JOB_EVENT_SIGNAL:   // (the CPU set an event: the stopped ones may go on)
            ev_values[j.ev_gpu] = j.ev_value;
            burst_begin(0);
            schedule();
            burst_end();
            break;
        }
        update_blocked();
        if (j.kind == JOB_PRESENT && presents % 3600 == 0) log_order_stats();
        if (timeline && (j.kind == JOB_SUBMIT || j.kind == JOB_PRESENT)) {
            struct T { char k; double q, s, e; int64_t d; size_t h; };
            static std::vector<T> frame;
            const auto t_end = std::chrono::steady_clock::now();
            int64_t d1 = 0;
            draw_stats(&d1, &x, &x, &x);
            auto ms = [](auto a) { return std::chrono::duration<double, std::milli>(a.time_since_epoch()).count(); };
            frame.push_back({j.kind == JOB_SUBMIT ? 's' : 'p', ms(j.queued), ms(t_start), ms(t_end), d1 - d0, j.handles.size()});
            if (j.kind == JOB_PRESENT) {
                // (RX_VK_TIMELINE=2: also every frame handed over 20 ms or more after the last one, 200 of them)
                static double last_q = 0;
                static int late_logged = 0;
                const double q_now = frame.back().q;
                const bool late = timeline_late && last_q && q_now - last_q >= 20.0 && late_logged < 200;
                if (late) late_logged++;
                last_q = q_now;
                if (presents % 240 == 0 || late) {
                    const double base = frame.back().q;
                    char line[2048];
                    int n = snprintf(line, sizeof line, "vk: timeline%s (ms from the present's hand-over):",
                                     late ? " of a late frame" : "");
                    for (const T& t : frame)
                        if (n < 1900)
                            n += snprintf(line + n, sizeof line - n, " %c q%+.1f s%+.1f e%+.1f %lldd %zuh;", t.k, t.q - base,
                                          t.s - base, t.e - base, (long long)t.d, t.h);
                    logf("%s", line);
                }
                frame.clear();
            }
        }
        std::lock_guard lk(q_mu);
        if (j.kind == JOB_PRESENT) q_presents--, q_space.notify_all();
        q_busy = false;
        if (q_jobs.empty() && !blocked_n.load()) q_idle.notify_all();
    }
}

void enqueue(Job&& j) {
    j.queued = std::chrono::steady_clock::now();
    std::unique_lock lk(q_mu);
    static bool started;
    if (!started) {
        started = true;
        std::thread(replay_thread_main).detach();
        logf("vk: the replay runs on a thread of its own (RX_VK_ASYNC=0: on the submitting thread)");
    }
    if (j.kind == JOB_PRESENT) {
        q_space.wait(lk, [] { return q_presents < presents_ahead(); });
        q_presents++;
    }
    if (j.kind == JOB_SUBMIT || j.kind == JOB_PRESENT) j.value = ++q_values;
    q_jobs.push_back(std::move(j));
    q_cv.notify_one();
}

void wait_queue_empty() {
    if (!async_on()) {
        if (defer_main_replay_on()) drain_deferred_submits();
        // A catch-up (a queue finish, a CPU read back of what the GPU wrote, a pool remapped) used to force every queue
        // stopped at an event wait past it. The work those waits are for is mostly not submitted yet (the waiting thread is the one
        // that submits it), so the stopped submission went on without it and its lit passes read what that work makes before it
        // was made: the scene black, or grey, or blown out for a frame, every other frame for seconds at a time in Kokiri Forest
        // once the game ran at 60 fps (at 4-8 fps the work had always come first). Measured over 70 s of Kokiri gameplay: 10000-
        // 40000 waits gone past and 250-1100 flashing frames before, ~300 and ~65 now, 60 fps either way. A catch-up now lets on the
        // waits that are met; what stays stopped goes on with its own queue's work, a present, or sync_watch's hold_ms as before.
        // RX_VK_CATCHUP_FORCE=1: forced, as before.
        static const bool force = getenv("RX_VK_CATCHUP_FORCE") != nullptr;
        if (force) return sync_drain(2);
        if (!blocked_n.load()) return;
        std::lock_guard lk(sync_order_mu);
        burst_begin(0);
        schedule();
        burst_end();
        update_blocked();
        return;
    }
    std::unique_lock lk(q_mu);
    drain_waiters++;   // (stopped submissions go on now: replay_thread_main)
    q_cv.notify_all();
    q_idle.wait(lk, [] { return q_jobs.empty() && !q_busy && blocked_n.load() == 0; });
    drain_waiters--;
}
/// (work handed to the replay thread and not yet recorded)
bool replay_behind() {
    if (!async_on()) return (defer_main_replay_on() && defer_behind()) || blocked_n.load() > 0;
    std::lock_guard lk(q_mu);
    return !q_jobs.empty() || q_busy || blocked_n.load() > 0;
}

std::mutex submit_order_mu;   // (captures and submits queued in the same order)
struct DeferredSubmit {
    std::vector<uint64_t> handles;
    uint64_t value = 0, queue = 0, ticket = 0;
};
std::mutex defer_mu;
std::condition_variable defer_cv, defer_done_cv;
std::deque<DeferredSubmit> defer_jobs;
uint64_t defer_next_ticket = 0, defer_served_ticket = 0;
uint64_t defer_served_max_value = 0;

bool defer_behind() {
    std::lock_guard lk(defer_mu);
    return defer_served_ticket < defer_next_ticket;
}
void drain_deferred_submits(uint64_t up_to_value) {
    uint64_t target = 0;
    {
        std::lock_guard lk(defer_mu);
        if (defer_served_ticket >= defer_next_ticket) return;
        if (up_to_value != UINT64_MAX && defer_served_max_value >= up_to_value) return;
        target = defer_next_ticket;
    }
    std::unique_lock lk(defer_mu);
    defer_done_cv.wait(lk, [target] { return defer_served_ticket >= target; });
}
void defer_worker_main() {
    SetThreadDescription(GetCurrentThread(), L"mkw_vk main-sub");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    for (;;) {
        DeferredSubmit j;
        {
            std::unique_lock lk(defer_mu);
            defer_cv.wait(lk, [] { return !defer_jobs.empty() && defer_served_ticket == defer_jobs.front().ticket; });
            j = std::move(defer_jobs.front());
            defer_jobs.pop_front();
        }
        {
            std::lock_guard order(sync_order_mu);
            submit_job(j.handles, j.value, j.queue);
            update_blocked();
        }
        {
            std::lock_guard lk(defer_mu);
            if (j.value > defer_served_max_value) defer_served_max_value = j.value;
            defer_served_ticket++;
        }
        defer_cv.notify_one();
        defer_done_cv.notify_all();
    }
}

void submit_q(const uint64_t* handles, int n, uint64_t queue) {
    if (!async_on()) {
        if (sync_waits_on() && defer_main_replay_on()) {
            static std::once_flag watch, dwork;
            std::call_once(watch, [] { std::thread(sync_watch).detach(); });
            std::call_once(dwork, [] {
                std::thread(defer_worker_main).detach();
                logf("vk: non-presenting thread submits captured synchronously, replayed off Chain A (RX_VK_DEFER_MAIN_REPLAY=1)");
            });
            static const bool capture = !getenv("RX_VK_SYNC_CAPTURE") || atoi(getenv("RX_VK_SYNC_CAPTURE")) != 0;
            std::vector<uint64_t> h(handles, handles + std::max(n, 0));
            const DWORD ptid = present_tid.load(std::memory_order_relaxed);
            const bool is_non_present = ptid != 0 && GetCurrentThreadId() != ptid;
            uint64_t value = 0, ticket = 0;
            {
                std::lock_guard sl(submit_order_mu);
                if (capture) memory_capture_submit();   // synchronous on game caller thread: exact FIFO match with ticket
                value = ++q_values;
                if (queue) {
                    std::lock_guard qk(q_map_mu);
                    q_last[queue] = value;
                    value_queue[value] = queue;
                    while (value_queue.size() > 8192) value_queue.erase(value_queue.begin());
                }
                std::lock_guard dl(defer_mu);
                ticket = defer_next_ticket++;
                if (is_non_present) {
                    defer_jobs.push_back({std::move(h), value, queue, ticket});
                    defer_cv.notify_one();
                    return;
                }
            }
            {
                std::unique_lock dl(defer_mu);
                defer_done_cv.wait(dl, [ticket] { return defer_served_ticket == ticket; });
            }
            {
                std::lock_guard order(sync_order_mu);
                submit_job(h, value, queue);
                update_blocked();
            }
            {
                std::lock_guard dl(defer_mu);
                if (value > defer_served_max_value) defer_served_max_value = value;
                defer_served_ticket++;
            }
            defer_cv.notify_one();
            defer_done_cv.notify_all();
            return;
        }
        std::lock_guard order(sync_order_mu);
        // (the replay here is on the submitting thread, but the game's other threads go on writing their next frames: a pool
        // synced from guest memory later in the frame read those. The capture is taken here too)
        // (EvilOOT) on by default: without it every mirror sync read guest memory as it was at the replay, the game's later
        // frames. OoT's GPU culling alternates two list sets: every other frame its setup read the next frame's records,
        // counted into the other set, and the foliage, grass, characters and particles of that frame were never drawn.
        // With it the syncs take the submits' captures, as the console's GPU sees its memory. RX_VK_SYNC_CAPTURE=0: off.
        static const bool capture = !getenv("RX_VK_SYNC_CAPTURE") || atoi(getenv("RX_VK_SYNC_CAPTURE")) != 0;
        if (capture) memory_capture_submit();
        // (RX_VK_SUBMIT_DELAY_US=<us> (a test): a console's GPU starts later than this replay does. Does what a submission reads
        // arrive just after it, from the game's other threads?)
        static const int delay_us = getenv("RX_VK_SUBMIT_DELAY_US") ? atoi(getenv("RX_VK_SUBMIT_DELAY_US")) : 0;
        if (delay_us) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(delay_us);
            while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
        }
        if (sync_waits_on()) {
            static std::once_flag watch;
            std::call_once(watch, [] { std::thread(sync_watch).detach(); });
            std::vector<uint64_t> h(handles, handles + std::max(n, 0));
            const uint64_t value = ++q_values;
            if (queue) {
                std::lock_guard qk(q_map_mu);
                q_last[queue] = value;
                value_queue[value] = queue;
                while (value_queue.size() > 8192) value_queue.erase(value_queue.begin());
            }
            submit_job(h, value, queue);
            update_blocked();
            return;
        }
        return do_submit(handles, n);
    }
    std::lock_guard lk(submit_order_mu);
    memory_capture_submit();   // (the pages as they are now, on the game's thread: vk_memory.cpp)
    Job j{JOB_SUBMIT};
    j.handles.assign(handles, handles + std::max(n, 0));
    j.queue = queue;
    enqueue(std::move(j));
}
void submit(const uint64_t* handles, int n) {
    submit_q(handles, n, 0);
}
void present(const nvn_tex* t, const int crop[4]) {
    present_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    value_at_present.store(value_begun.load(std::memory_order_relaxed), std::memory_order_relaxed);   // (vk_present_value)
    if (!async_on()) {
        if (defer_main_replay_on()) drain_deferred_submits();
        std::lock_guard order(sync_order_mu);
        if (sync_waits_on()) {
            drain(0);   // (the frame's work whole before it is shown)
            update_blocked();
            present_value = ++q_values;
            return do_present(t, crop);
        }
        return do_present(t, crop);
    }
    Job j{JOB_PRESENT};
    if (t) j.tex = *t, j.has_tex = true;
    if (crop) std::memcpy(j.crop, crop, sizeof j.crop), j.has_crop = true;
    enqueue(std::move(j));
}
void texture_released_of(const nvn_tex* t) {
    if (!t) return;
    tex_pages_add(t, -1);
    if (!async_on()) {
        // (PR 430: after the stopped work that may use it, when it goes on. The lock is held_mu, only while queues are
        // stopped: sync_order_mu, taken on every release, made the thread finalizing textures (OptimizeChangeBank) wait for whole
        // submissions being replayed under it, 45% of its time in Kokiri. A release just after the stopped work went on waits
        // for the next update_blocked: the next submit or present)
        if (hold_releases() && sync_waits_on() && blocked_n.load()) {
            {
                std::lock_guard hl(held_mu);
                held_tex_releases.push_back(*t);
            }
            if (++st_held_releases % 2000 == 1) logf("vk: releases kept for stopped work: %lld", (long long)st_held_releases.load());
            return;
        }
        sync_drain(1);   // (after the stopped work that may use it)
        return do_texture_released(t);
    }
    Job j{JOB_TEXTURE_RELEASED};
    j.tex = *t, j.has_tex = true;
    enqueue(std::move(j));
}
void program_released_locked(const nvn_prog* p) {
    if (!p) return;
    if (!async_on()) {
        if (hold_releases() && sync_waits_on() && blocked_n.load()) {   // (PR 430: as texture releases, on held_mu)
            {
                std::lock_guard hl(held_mu);
                held_prog_releases.push_back(*p);
            }
            st_held_releases++;
            return;
        }
        sync_drain(1);
        return do_program_released(p);
    }
    Job j{JOB_PROGRAM_RELEASED};
    j.prog = *p;
    enqueue(std::move(j));
}
// ---- texture and sampler registrations: in order with the submits ----
// A registration took effect at once, on the game's thread, while the replay recorded submits up to two presents
// older: the game, which registers the slots of its next frames as it builds them (sets of render targets at each
// dynamic-resolution step), had the frame being recorded sample the next ones' textures, of another size: its
// picture went to pieces below or above a line (edges clamped into stripes, the sky's or fog's colour, the shadows
// dark) for a frame, with the size changes (every few frames when the resolution swung). Now they are jobs, applied
// where the game made them among its submits, as finalized textures already were. RX_VK_REGISTER_AT_ONCE=1: as before.
bool register_at_once() {
    static const bool v = getenv("RX_VK_REGISTER_AT_ONCE") != nullptr;
    return v;
}
void register_texture_queued(int id, const nvn_tex* t, const nvn_view* v) {
    if (!async_on() || register_at_once()) return register_texture_locked(id, t, v);
    if (id < 0 || id >= (1 << 20) || !t) return;
    t = (const nvn_tex*)descriptor_ok(t, sizeof(nvn_tex));
    if (!t) return;
    v = (const nvn_view*)descriptor_ok(v, sizeof(nvn_view));
    Job j{JOB_REGISTER_TEXTURE};
    j.id = id, j.tex = *t;
    if (v) j.view = *v, j.has_view = true;
    enqueue(std::move(j));
}
void event_signal_queued(uint64_t gpu, uint32_t value) {
    if (!async_on()) {
        std::lock_guard lk(ev_cpu_mu);
        ev_cpu_pending.emplace_back(gpu, value);
        ev_cpu_any.store(true, std::memory_order_release);
        return;   // (sync_watch or the next submit lets the stopped ones on: not this thread, ~1.7 ms a frame of the critical path)
    }
    Job j{JOB_EVENT_SIGNAL};
    j.ev_gpu = gpu, j.ev_value = value;
    enqueue(std::move(j));
}
void register_sampler_queued(int id, const nvn_samp_par* p) {
    if (!async_on() || register_at_once()) return register_sampler(id, p);
    if (id < 0 || id >= (1 << 12) || !p) return;
    p = (const nvn_samp_par*)descriptor_ok(p, sizeof(nvn_samp_par));
    if (!p) return;
    Job j{JOB_REGISTER_SAMPLER};
    j.id = id, j.samp = *p;
    enqueue(std::move(j));
}
uint64_t fence() { return async_on() || sync_waits_on() ? q_values.load() : pushed.load(); }
uint64_t get_pushed() { return fence(); }

// (a parallel replay's segments) each recording's init command pool and buffer: made with RX_VK_PARALLEL only (par_threads
// is the process's), last in replay_start, which runs once a process. All or none: a failure gives back what was made and
// the start fails, as with the recordings' other pools. Kept as long as the device, like those
void init_pools_destroy() {
    for (Recording& r : recordings) {
        if (r.init_pool) vkDestroyCommandPool(dev.device, r.init_pool, nullptr);   // (its command buffer with it)
        r.init_pool = VK_NULL_HANDLE, r.init = VK_NULL_HANDLE;
    }
}
bool init_pools_make(const VkCommandPoolCreateInfo& pi) {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    for (Recording& r : recordings) {
        VkCommandPool pool = VK_NULL_HANDLE;   // (the outputs are kept only on success)
        VkCommandBuffer cb = VK_NULL_HANDLE;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &pool) != VK_SUCCESS) {
            init_pools_destroy();
            return false;
        }
        r.init_pool = ai.commandPool = pool;
        if (vkAllocateCommandBuffers(dev.device, &ai, &cb) != VK_SUCCESS) {
            init_pools_destroy();
            return false;
        }
        r.init = cb;
    }
    return true;
}

} // namespace

bool replay_start() {
    menu_init();
    if (!memory_init() || !vma_init(instance_proc())) return false;
    VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo tsi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    tsi.pNext = &ti;
    if (vkCreateSemaphore(dev.device, &tsi, nullptr, &timeline) != VK_SUCCESS) return false;
    if (vkCreateSemaphore(dev.device, &tsi, nullptr, &batch_tl) != VK_SUCCESS) batch_tl = VK_NULL_HANDLE;
    if (vkCreateSemaphore(dev.device, &tsi, nullptr, &rec_timeline) != VK_SUCCESS) rec_timeline = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = dev.queue_family;
    pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    int slot = 0;
    for (Recording& r : recordings) {
        r.slot = slot++;
        VkFenceCreateInfo rfi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(dev.device, &rfi, nullptr, &r.fence) != VK_SUCCESS) return false;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &r.pool) != VK_SUCCESS) return false;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &r.upload_pool) != VK_SUCCESS) return false;
        ai.commandPool = r.pool;
        ai.commandBufferCount = 1;
        vkAllocateCommandBuffers(dev.device, &ai, &r.cmd);
        ai.commandPool = r.upload_pool;
        vkAllocateCommandBuffers(dev.device, &ai, &r.upload);
    }
    ai.commandBufferCount = 1;
    for (Frame& f : frames) {
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &f.pool) != VK_SUCCESS) return false;
        ai.commandPool = f.pool;
        vkAllocateCommandBuffers(dev.device, &ai, &f.cmd);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(dev.device, &fi, nullptr, &f.done);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(dev.device, &si, nullptr, &f.acquired);
    }
    if (par_threads() >= 2 && !init_pools_make(pi)) return false;   // (last: nothing after it fails and leaves them made)
    logf("vk: replay ready (%s; push descriptors %s (%u), extended dynamic state 3 %s, custom border colours %s)",
         dev.offscreen ? "offscreen" : "window", dev.push_descriptor ? "yes" : "no", dev.max_push_descriptors,
         dev.eds3_blend ? "yes" : "no", dev.custom_border_color ? "yes" : "no");
    return true;
}

// (relink, issue 23) A C++ exception thrown in the replay goes up into the game's thread, whose C frames have no handler: the
// process died with "exception 0x20474343" (a C++ throw nothing caught, then 0xc00000ff while unwinding) and the log never
// said what was thrown. At the entries the game's threads call most, its type and message are logged first, then it goes on
// up as before (the crash report flushes the log)
template <auto F> struct Guarded;
template <typename R, typename... A, R (*F)(A...)> struct Guarded<F> {
    static R call(A... a) {
        try {
            return F(a...);
        } catch (const std::exception& e) {
            logf("vk: C++ exception in the renderer, not caught: %s", e.what());
            throw;
        } catch (...) {
            logf("vk: C++ exception in the renderer, not caught (not a std::exception)");
            throw;
        }
    }
};

void fill_replay_table(MkwVkRenderer& t) {
    t.stats = stats;
    t.nvn_submit = Guarded<&submit>::call;
    t.nvn_submit_q = Guarded<&submit_q>::call;
    t.nvn_fence_q = fence_q;
    t.nvn_fence = fence;
    t.nvn_pushed = get_pushed;
    t.nvn_replayed = get_replayed;
    t.nvn_wait = Guarded<static_cast<int (*)(uint64_t, uint64_t)>(&wait)>::call;
    t.wait_writebacks_reading = wait_writebacks_reading;
    t.nvn_finish = Guarded<static_cast<void (*)()>(&finish)>::call;
    t.nvn_present = Guarded<&present>::call;
    t.nvn_register_texture = register_texture_queued;
    t.nvn_event_signal = event_signal_queued;
    t.option = [](int id) -> int {   // (3: the fixed path's scale in 1/10000, vk_menu.cpp; DLAA: full scale, vk_dlss.cpp)
        if (id == HOS_OPT_CHEAT_HEARTS) return menu_heart_protection();
        if (id == HOS_OPT_CHEAT_FLIGHT) return menu_player_flight();
        if (id == HOS_OPT_CHEAT_ACTION) return menu_take_cheat_action();
        if (id == HOS_OPT_CHEAT_CAMERA) return menu_free_camera();
        if (id == HOS_OPT_ITEM_WHEEL) return opts.item_wheel != 0;   // (relink: host/oot_wheel.c)
        if (id == HOS_OPT_CYCLE_ITEMS) return opts.cycle_items;
        if (id == OOT_CHEAT_AGE_ID) return menu_link_age();
        if (id >= OOT_CHEAT_ITEM_BASE && id < OOT_CHEAT_ITEM_BASE + 4096) return menu_item_count(id - OOT_CHEAT_ITEM_BASE);
        if (id == HOS_OPT_TELEPORT_PICTURES) return menu_teleport_captures_on();   // (relink: host/hos_main.c oot_capture_tick)
        if (id == HOS_OPT_LOW_CAP_MFPS) return low_cap_repeats() > 1 ? low_cap_mfps.load(std::memory_order_relaxed) : 0;
        if (id == HOS_OPT_FOV) return opts.fov;   // (relink: host/nn_vi.c, nx2/oot_fov.py)
        if (id == HOS_OPT_HDR) return hdr_output() ? 1 : 0;   // (relink: host/nn_vi.c QueryDisplayHdrStatus)
        if (id == HOS_OPT_HDR_PEAK) return hdr_peak_nits();
        if (id == HOS_OPT_HDR_PAPER_WHITE) return hdr_paper_white_nits();
        if (id == HOS_OPT_HDR_TONEMAP) return scene_tonemap_on() ? 1 : 0;   // (relink: host/nn_vi.c hos_scene_rgba16f)
        if (id == HOS_OPT_KEY_FULLSCREEN) return hotkey_vk(opts.key_full);   // (relink: host/display.c)
        if (id == HOS_OPT_VOLUME) return opts.volume;   // (relink: host/nn_audio.c)
        if (id == HOS_OPT_PRESENTS_SHOWN) return presents_shown.load(std::memory_order_acquire) & 0x3fffffff;   // (relink: host/nn_vi.c)
        return id == 0 ? opts.realtime : id == 1 ? menu_is_open() : id == 2 ? resolution_auto() && !dlss_full_scale() : id == 3 ? (dlss_full_scale() ? 10000 : resolution_scale()) : id == 4 ? opts.pad_background : id == 5 ? opts.text_speed : id == 6 ? opts.mouse_native :
               id == 7 ? opts.mouse_sens : id == 8 ? opts.mouse_invert : id == 9 ? opts.rumble : id == HOS_OPT_DEADZONE_L ? opts.deadzone_l : id == HOS_OPT_DEADZONE_R ? opts.deadzone_r : id == 16 ? opts.invert_cam_x : id == 17 ? opts.invert_cam_y : id == HOS_OPT_GYRO ? opts.gyro : id == HOS_OPT_GYRO_SENS_X ? opts.gyro_sens_x : id == HOS_OPT_GYRO_SENS_Y ? opts.gyro_sens_y : id == HOS_OPT_GYRO_INV_X ? opts.gyro_inv_x : id == HOS_OPT_GYRO_INV_Y ? opts.gyro_inv_y :
               id == HOS_OPT_DLSS_JITTER_W || id == HOS_OPT_DLSS_JITTER_H ? (int)dlss_jitter_size(id - HOS_OPT_DLSS_JITTER_W) :
               id == HOS_OPT_DLSS_JITTER_PHASES ? (int)dlss_jitter_size(2) : 0;
    };
    t.option_set = menu_option_set;
    t.nvn_register_sampler = register_sampler_queued;
    t.nvn_set_texture_pool_size = set_texture_pool_size;
    t.nvn_texture_released = texture_released_of;
    t.nvn_program_released = program_released_locked;
    t.nvn_read_texels = read_texels;
    t.nvn_write_texels = write_texels;
    t.nvn_invalidate = invalidate;
    t.nvn_pool_created = memory_pool_created;
    t.guest_imported = memory_guest_imported;
    t.guest_release = memory_guest_release;
    t.nvn_vmap_changing = vmap_changing;
    t.nvn_texture_created = texture_created_of;
}

std::atomic<bool> par_active{false};
std::atomic<int64_t> par_lock_wait_ns{0}, par_locks{0};
namespace {
struct ParLockProfileSite {
    std::atomic<uint64_t> key{0};
    std::atomic<int64_t> wait_ns{0}, waits{0};
    std::atomic<const char*> file{nullptr};
    std::atomic<uint32_t> line{0};
};
constexpr size_t kParLockProfileSites = 128;
ParLockProfileSite par_lock_profile_sites[kParLockProfileSites];
}

bool par_lock_profile_on() {
    static const bool on = getenv("RX_VK_PAR_LOCK_PROFILE") != nullptr;
    return on;
}

void par_lock_profile_note(const char* file, uint32_t line, int64_t wait_ns) {
    uint64_t key = ((uint64_t)(uintptr_t)file >> 3) ^ ((uint64_t)line * 0x9e3779b97f4a7c15ull);
    if (!key) key = 1;
    size_t slot = key % kParLockProfileSites;
    for (size_t probe = 0; probe < kParLockProfileSites; probe++, slot = (slot + 1) % kParLockProfileSites) {
        ParLockProfileSite& s = par_lock_profile_sites[slot];
        uint64_t have = s.key.load(std::memory_order_acquire);
        if (!have) {
            uint64_t empty = 0;
            if (s.key.compare_exchange_strong(empty, key, std::memory_order_acq_rel)) {
                s.file.store(file, std::memory_order_release);
                s.line.store(line, std::memory_order_release);
                have = key;
            } else {
                have = empty;
            }
        }
        if (have != key) continue;
        s.wait_ns.fetch_add(wait_ns, std::memory_order_relaxed);
        s.waits.fetch_add(1, std::memory_order_relaxed);
        return;
    }
}

void par_lock_profile_report() {
    if (!par_lock_profile_on()) return;
    struct Row { const char* file; uint32_t line; int64_t wait_ns, waits; };
    std::vector<Row> rows;
    for (ParLockProfileSite& s : par_lock_profile_sites) {
        const int64_t wait_ns = s.wait_ns.exchange(0, std::memory_order_relaxed);
        const int64_t waits = s.waits.exchange(0, std::memory_order_relaxed);
        if (wait_ns) rows.push_back({s.file.load(std::memory_order_acquire), s.line.load(std::memory_order_acquire),
                                    wait_ns, waits});
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.wait_ns > b.wait_ns; });
    for (size_t i = 0; i < std::min<size_t>(rows.size(), 12); i++) {
        const Row& r = rows[i];
        const char* base = r.file ? std::strrchr(r.file, '/') : nullptr;
        base = base ? base + 1 : r.file ? r.file : "?";
        logf("vk: parallel lock site %s:%u: %.2f ms waited in %lld contended acquisitions", base, r.line,
             r.wait_ns / 1e6, (long long)r.waits);
    }
}

std::recursive_mutex& par_mutex() {
    return par_mu;
}
int64_t par_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
thread_local bool replay_saw_exposure = false;   // (relink: vk_internal.h)

} // namespace mkwvk
