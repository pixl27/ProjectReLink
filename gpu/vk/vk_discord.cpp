// (relink) The Discord status ("Rich Presence"): while Discord runs on this PC, the player's profile says they play Ocarina of
// Time with Project ReLink, where Link is (the area of the Travel page's list he is in: host/hos_main.c oot_area_tick, as
// OOT_TP_AREA_ID) and his age, and for how long. A suggestion on the Discord.
//
// Discord's own local connection, no library: its named pipe \\.\pipe\discord-ipc-0 (to -9), frames of an opcode, a length and
// JSON (0 the handshake with the application's id, 1 a command: SET_ACTIVITY). Nothing goes anywhere when Discord is not
// running: the pipe is looked for every 20 s, by a thread of its own, so a frame never waits on it. The Gameplay tab's
// Discord status row (opts.discord, discord_status in relink_options.ini) turns it off; the status is taken back at once.
//
// The application id is the Discord application "Project ReLink" (its picture: the Rich Presence asset "relink"; made on the
// Discord developer portal, 2026-12-05). An empty kAppId does nothing at all. RX_DISCORD_APP_ID=<id> over it (tests, forks).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>

#include "vk_menu.h"
#include "oot_tp_places.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace mkwvk {
void logf(const char* fmt, ...);

namespace {

constexpr const char* kAppId = "1578706530767732796";   // (the Discord application "Project ReLink")

std::atomic<int> area_now{-2};   // (-2: the game side has not said yet)
std::atomic<int> changes{0};     // (bumped by each change the status shows)

const char* app_id() {
    static const std::string id = [] {
        const char* e = getenv("RX_DISCORD_APP_ID");
        return std::string(e && *e ? e : kAppId);
    }();
    return id.c_str();
}

std::string json_text(const char* s) {
    std::string out;
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') out += '\\';
        if ((unsigned char)*s >= 0x20) out += *s;
    }
    return out;
}

/// The status's lines: the area (and its region when the area is a dungeon's), Link's age
std::string activity_json(long long started) {
    const int a = area_now.load(std::memory_order_relaxed);
    const int age = menu_link_age();
    std::string details = "Exploring Hyrule";
    if (a >= 0 && a < (int)(sizeof oot_tp_areas / sizeof oot_tp_areas[0])) details = oot_tp_areas[a].title;
    const char* state = age == 1 ? "Adult Link" : age == 0 ? "Young Link" : "Ocarina of Time";
    char buf[1024];
    snprintf(buf, sizeof buf,
             "{\"details\":\"%s\",\"state\":\"%s\",\"timestamps\":{\"start\":%lld},"
             "\"assets\":{\"large_image\":\"relink\",\"large_text\":\"Ocarina of Time - Project ReLink\"}}",
             json_text(details.c_str()).c_str(), state, started);
    return buf;
}

#ifdef _WIN32
struct Pipe {
    HANDLE h = INVALID_HANDLE_VALUE;
    bool open() const { return h != INVALID_HANDLE_VALUE; }
    void close() {
        if (open()) CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
    bool connect() {
        for (int i = 0; i < 10 && !open(); i++) {
            wchar_t name[64];
            swprintf(name, 64, L"\\\\.\\pipe\\discord-ipc-%d", i);
            h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        return open();
    }
    bool send(int op, const std::string& json) {
        std::string frame(8 + json.size(), '\0');
        const int len = (int)json.size();
        memcpy(&frame[0], &op, 4);
        memcpy(&frame[4], &len, 4);
        memcpy(&frame[8], json.data(), json.size());
        DWORD wrote = 0;
        if (!WriteFile(h, frame.data(), (DWORD)frame.size(), &wrote, nullptr) || wrote != frame.size()) return false;
        return true;
    }
    /// Discord's answers read and let go (the pipe must not fill); up to wait_ms for the first. False when the pipe broke
    /// or Discord closed it (opcode 2)
    bool drain(int wait_ms, std::string* first = nullptr) {
        for (int waited = 0;; waited += 20) {
            DWORD avail = 0;
            if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) return false;
            if (avail >= 8) {
                int head[2];
                DWORD got = 0;
                if (!ReadFile(h, head, 8, &got, nullptr) || got != 8 || head[1] < 0 || head[1] > (1 << 20)) return false;
                std::string body((size_t)head[1], '\0');
                for (DWORD at = 0; at < (DWORD)head[1]; at += got)
                    if (!ReadFile(h, &body[at], (DWORD)head[1] - at, &got, nullptr) || !got) return false;
                if (first && first->empty()) *first = body;
                if (head[0] == 2) return false;
                wait_ms = 0;
                continue;
            }
            if (waited >= wait_ms) return true;
            Sleep(20);
        }
    }
};

void worker() {
    Pipe pipe;
    const long long started = (long long)time(nullptr);
    long long next_try = 0, next_send = 0;
    int shown = -1;   // (the change last sent; -1 none)
    bool cleared = true;
    for (;; Sleep(1000)) {
        const long long now = (long long)time(nullptr);
        if (!opts.discord) {
            if (pipe.open() && !cleared) {   // (taken back at once)
                char clear[160];
                snprintf(clear, sizeof clear, "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%lu},\"nonce\":\"off%lld\"}", GetCurrentProcessId(), now);
                pipe.send(1, clear);
                pipe.drain(500);
            }
            pipe.close();
            cleared = true, shown = -1;
            continue;
        }
        if (!pipe.open()) {
            if (now < next_try) continue;
            next_try = now + 20;
            if (!pipe.connect()) continue;
            std::string ready;
            const bool sent = pipe.send(0, std::string("{\"v\":1,\"client_id\":\"") + app_id() + "\"}");
            if (!sent || !pipe.drain(3000, &ready) || ready.find("READY") == std::string::npos) {
                logf("discord: no answer to the handshake%s%.200s", ready.empty() ? "" : ": ", ready.c_str());
                pipe.close();
                continue;
            }
            logf("discord: connected; the status is shown");
            shown = -1;
        }
        // (Discord takes 5 changes in 20 s: one every 5 s at most)
        const int want = changes.load(std::memory_order_relaxed) + menu_link_age() * 1000;
        if (want != shown && now >= next_send) {
            char head[96];
            snprintf(head, sizeof head, "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%lu,\"activity\":", GetCurrentProcessId());
            const std::string msg = head + activity_json(started) + "},\"nonce\":\"" + std::to_string(now) + "\"}";
            if (!pipe.send(1, msg)) {
                pipe.close();
                continue;
            }
            shown = want, next_send = now + 5, cleared = false;
            std::string reply;   // (Discord's answer: an error says what it refused)
            if (pipe.drain(2000, &reply) && reply.find("\"ERROR\"") != std::string::npos)
                logf("discord: the status was refused: %.300s", reply.c_str());
        }
        if (!pipe.drain(0)) {
            logf("discord: Discord closed the connection");
            pipe.close();
        }
    }
}
#endif

}  // namespace

void discord_area(int area) {
    if (area_now.exchange(area, std::memory_order_relaxed) != area) changes.fetch_add(1, std::memory_order_relaxed);
}

void discord_tick() {
#ifdef _WIN32
    static bool started = false;
    if (started || !*app_id()) return;
    started = true;
    std::thread(worker).detach();   // (it lives as long as the game)
#endif
}

}  // namespace mkwvk
