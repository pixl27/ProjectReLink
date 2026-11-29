"""Speculative shader-program creation backs off under Windows memory pressure."""

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from srccut import block

RUN_ALL_ARGS = ["--cxx", "{cxx}"]
ROOT = Path(__file__).resolve().parents[1]
HARNESS = r"""
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#ifndef _WIN32
#define _WIN32
#endif
constexpr uint64_t MiB = 1ull << 20;
struct MEMORYSTATUSEX { unsigned size; uint64_t ullAvailPhys = 0, ullAvailPageFile = 0, ullTotalPhys = 0; };
struct PROCESS_MEMORY_COUNTERS_EX { unsigned cb; uint64_t PrivateUsage; };
using PROCESS_MEMORY_COUNTERS = PROCESS_MEMORY_COUNTERS_EX;
struct Facts { bool shared; bool integrated() const { return shared; } };
static struct { Facts facts; } dev;
static uint64_t process_commit;
int GetCurrentProcess() { return 0; }
bool K32GetProcessMemoryInfo(int, PROCESS_MEMORY_COUNTERS* usage, unsigned) {
    usage->PrivateUsage = process_commit * MiB;
    return true;
}
static int64_t tick;
static uint64_t physical = 4096, commit = 8192;
static bool metric_ok = true;
static unsigned samples, changes;
int64_t now_ns() { return tick; }
bool GlobalMemoryStatusEx(MEMORYSTATUSEX* m) {
    m->ullTotalPhys = 16384 * MiB;
    ++samples;
    m->ullAvailPhys = physical * MiB;
    m->ullAvailPageFile = commit * MiB;
    return metric_ok;
}
void logf(const char*, ...) { ++changes; }

@GUARD@

int main() {
    assert(!speculative_load_paused() && samples == 1);
    physical = 1024;
    assert(!speculative_load_paused() && samples == 1);
    tick += 250000000;
    assert(speculative_load_paused() && changes == 1);
    physical = 2048;
    tick += 250000000;
    assert(speculative_load_paused());
    physical = 4096;
    commit = 3072;
    tick += 250000000;
    assert(speculative_load_paused());
    commit = 8192;
    metric_ok = false;
    tick += 250000000;
    assert(speculative_load_paused());
    metric_ok = true;
    tick += 250000000;
    assert(!speculative_load_paused() && changes == 2);
    commit = 2048;
    tick += 250000000;
    assert(speculative_load_paused() && changes == 3);
    commit = 8192;
    tick += 250000000;
    assert(!speculative_load_paused());
    process_commit = 16500;
    tick += 250000000;
    assert(!speculative_load_paused());
    dev.facts.shared = true;
    tick += 250000000;
    assert(speculative_load_paused());
    process_commit = 15000;
    tick += 250000000;
    assert(speculative_load_paused());
    process_commit = 13000;
    tick += 250000000;
    assert(!speculative_load_paused());
}
"""

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    source = (ROOT / "gpu/vk/vk_programs.cpp").read_text(encoding="utf-8")
    guard = block(source, "bool speculative_load_paused() {")
    assert "if (speculative_load_paused()) return;" in block(source, "void load_at_create(")
    assert source.count("speculative_load_paused()") == 2
    with tempfile.TemporaryDirectory(prefix="program-load-pressure-") as tmp:
        test = Path(tmp) / "check.cpp"
        exe = Path(tmp) / "check.exe"
        test.write_text(HARNESS.replace("@GUARD@", guard), encoding="utf-8")
        subprocess.run([args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror",
                        str(test), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)

if __name__ == "__main__":
    main()
