"""The Environment Flags menu edits only its selected key and ships guidance for every profile flag."""

import argparse
import re
import runpy
import subprocess
import tempfile
from pathlib import Path

RUN_ALL_ARGS = ["--cxx", "{cxx}"]
ROOT = Path(__file__).resolve().parents[1]

SOURCE = r"""
#include "env_flags_menu.h"
#include <cassert>

int main() {
    using namespace env_flags_menu;
    const auto path = std::filesystem::path(u8"profile-\xc3\xa9.txt");
    const std::string other = "\xef\xbb\xbf# profile\r\nRX_OTHER=keep\r\nRX_TEST_EXTRA=untouched\r\n";
    const auto input = other + "RX_TEST=1\r\n  RX_TEST=0 # latest\r\n# keep";
    assert(value(input, "RX_TEST") == "0");
    assert(value(input, "RX_TEST_EXTRA") == "untouched");
    assert(rewrite(input, "RX_TEST", "") == other + "# keep");
    assert(rewrite(input, "RX_TEST", "1") == other + "# keep\r\nRX_TEST=1\r\n");
    assert(rewrite(bom, "RX_TEST", "1") == std::string(bom) + "RX_TEST=1\n");
    std::ofstream(path, std::ios::binary) << input;
    assert(save(path, "RX_TEST", "1", 1));
    std::string saved;
    assert(read(path, saved) && saved == other + "# keep\r\nRX_TEST=1\r\n");
    assert(save(path, "RX_TEST", "", 1));
    saved.clear();
    assert(read(path, saved) && saved == other + "# keep\r\n");
    assert(!save("missing/path.txt", "RX_TEST", "1", 1));
}
"""

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    definitions = (ROOT / "gpu/vk/env_flags_menu.def").read_text(encoding="utf-8")
    keys = re.findall(r'^ENV_FLAG\(\w+, "[^"]+", (\w+), \w+, "[^"]+"\)$', definitions, re.M)
    profile = runpy.run_path(str(ROOT / "nx2/red_tunic_vega.py"))["ENV"]
    assert len(keys) == len(set(keys)) and set(keys) == set(profile)
    assert profile["RX_VK_PRECOMPILE"] == "0"
    with tempfile.TemporaryDirectory(prefix="env-flags-") as folder:
        source = Path(folder) / "test.cpp"
        source.write_text(SOURCE, encoding="utf-8")
        exe = Path(folder) / "test.exe"
        subprocess.run([args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror",
                        "-I", str(ROOT / "gpu/vk"), str(source), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], cwd=folder, check=True)

if __name__ == "__main__":
    main()
