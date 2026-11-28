# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay stops counting mesh draws after it logs the first eight."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))   # (python -I leaves the check's own folder off the path)
from srccut import between, block

RUN_ALL_ARGS = ["--cxx", "{cxx}"]

PRELUDE = r'''
#include <cstdint>
#include <cstdio>
struct DrawMesh { int kind, x, y, z; unsigned long long indirect, count_addr; int max, stride; };
int args_logs = 0;
void logf(const char*, ...) { ++args_logs; }
int logged_mesh;   // (the counters, out of their functions)
'''

CHECKS = r'''
int main() {
 for (int i = 0; i < 1000; i++) replay_draw();
 int failures = 0;
 auto eq = [&](long long got, long long want, const char* what) {
  if (got != want) { std::printf("%s: %lld, not %lld\n", what, got, want); ++failures; }
 };
 eq(args_logs, 8, "the replay's mesh draw lines");
 eq(logged_mesh, 8, "the replay's counter after 1000 mesh draws");
 if (!failures) std::printf("mesh log counter checks passed\n");
 return failures ? 1 : 0;
}
'''


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--source-root', type=Path, default=Path(__file__).resolve().parents[1])
    p.add_argument('--cxx', default=os.environ.get('CXX') or 'c++')
    a = p.parse_args()
    root = a.source_root
    replay = (root / 'gpu/vk/vk_replay.cpp').read_text(encoding='utf-8')
    draw = between(block(replay, 'case NOP_DRAW_MESH: {', unique=False), 'static int logged_mesh;', 'DrawArgs da;')
    draw = draw.replace('static int logged_mesh;', '', 1)
    text = PRELUDE + '\nvoid replay_draw() {\n const DrawMesh d{};\n' + draw + '\n}\n' + CHECKS
    with tempfile.TemporaryDirectory(prefix='longshot-mesh-log-counters-') as tmp:
        src = Path(tmp) / 'check.cpp'
        exe = Path(tmp) / ('check.exe' if os.name == 'nt' else 'check')
        src.write_text(text, encoding='utf-8')
        subprocess.run([a.cxx, '-std=c++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
                        str(src), '-o', str(exe)], check=True, timeout=180)
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=20)
        if r.returncode != 0 or r.stdout.strip() != 'mesh log counter checks passed':
            raise SystemExit('FAIL:\n%s%s' % (r.stdout, r.stderr))
    print('mesh log counter checks passed')


if __name__ == '__main__':
    main()
