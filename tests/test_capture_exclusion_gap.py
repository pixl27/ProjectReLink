"""Compare the diagnostic gap memo with the ordinary exclusion search."""
import argparse
from pathlib import Path
import subprocess
import tempfile

RUN_ALL_ARGS = ["--cxx", "{cxx}"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    source = (Path(__file__).resolve().parents[1] / "gpu/vk/vk_memory.cpp").read_text(encoding="utf-8")
    helpers = source[source.index("bool ranges_hit("):source.index("/// (2026-11-14) a pool just made")]
    memo = source[source.index("bool cap_excl_diagnostic_hit("):source.index("/// (RX_VK_CAP_ONLY_GPU) a replay read")]
    fixture = r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>
std::mutex cap_excl_mu;
std::vector<std::pair<uint64_t, uint64_t>> cap_excl;
uint64_t cap_excl_generation = 0;
const char* gap_env(const char*) { return "1"; }
#define getenv gap_env
''' + helpers + memo + r'''
int main() {
    for (uint64_t generation = 0; generation < 4; ++generation) {
        cap_excl_generation = generation;
        cap_excl = {{10 + generation, 13 + generation}, {18, 20}, {24, 29}};
        for (uint64_t lo = 0; lo < 35; ++lo)
            for (uint64_t hi = 0; hi < 36; ++hi)
                assert(cap_excl_diagnostic_hit(lo, hi) == cap_excl_hit(lo, hi));
    }
    cap_excl.clear();
    ++cap_excl_generation;
    assert(!cap_excl_diagnostic_hit(0, UINT64_MAX));
    cap_excl.emplace_back(10, 20);
    ++cap_excl_generation;
    assert(cap_excl_diagnostic_hit(12, 13));
}
'''
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        cpp = root / "gap.cpp"
        exe = root / "gap.exe"
        cpp.write_text(fixture, encoding="utf-8")
        subprocess.run([args.cxx, "-std=c++20", str(cpp), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
