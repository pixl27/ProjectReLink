"""Exercise shared range publication and ownership across generations."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from srccut import block

RUN_ALL_ARGS = ["--cxx", "{cxx}"]
ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    source = (ROOT / "gpu/vk/vk_memory.cpp").read_text(encoding="utf-8")
    fixture = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>
using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;
Ranges cap_ranges{{10, 20}}, tex_cap_ranges{{18, 30}}, pool_cap_ranges{{29, 40}, {60, 70}};
uint64_t cap_ranges_ver = 1;
bool enabled;
bool env_on(const char*) { return enabled; }
'''
    fixture += block(source, "std::vector<std::pair<uint64_t, uint64_t>> ranges_merged(") + "\n"
    fixture += block(source, "struct CaptureRangesSnapshot {") + ";\n"
    fixture += block(source, "bool capture_union_shared() {") + "\n"
    fixture += block(source, "std::shared_ptr<const CaptureRangesSnapshot> capture_snapshot_locked(")
    fixture += r'''
int main(int argc, char**) {
    enabled = argc > 1;
    auto first = capture_snapshot_locked();
    auto second = capture_snapshot_locked();
    assert(capture_union_shared() == enabled);
    assert(first == second);
    assert(first->merged == (Ranges{{10, 40}, {60, 70}}));
    assert(first->textures == (Ranges{{18, 30}}));
    tex_cap_ranges = {{20, 22}};
    ++cap_ranges_ver;
    auto replaced = capture_snapshot_locked();
    assert(replaced != first);
    assert(replaced->merged == (Ranges{{10, 22}, {29, 40}, {60, 70}}));
    assert(first->merged == (Ranges{{10, 40}, {60, 70}}));
    assert(replaced == capture_snapshot_locked());
}
'''
    with tempfile.TemporaryDirectory(prefix="capture-union-") as tmp:
        cpp = Path(tmp) / "check.cpp"
        exe = Path(tmp) / "check.exe"
        cpp.write_text(fixture, encoding="utf-8")
        subprocess.run([args.cxx, "-std=c++20", str(cpp), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
        subprocess.run([str(exe), "shared"], check=True)


if __name__ == "__main__":
    main()
