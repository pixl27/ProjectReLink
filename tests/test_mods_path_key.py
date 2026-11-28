"""A mod's RomFS file is found by the path the game opens it with, however the game spells the slashes (host/mods.c).

The game's audio thread opens streams as `content:/Voice/Resource//Stream/x.bwav`: a doubled slash inside the path. The
mods' table is keyed by the path lower-cased with `/` for `\\` (lower_slash), so `voice/resource//stream/x.bwav` never
matched the mod's `voice/resource/stream/x.bwav`: no mod could replace a streamed .bwav (voice lines, music), although the
same file in a loose RomFS worked, as Windows ignores the extra slashes
([LongshotLauncher #341](https://git.magicbean.dev/MagicBeanDev/LongshotLauncher/issues/341)).

The check cuts lower_slash out of host/mods.c, compiles it, and checks the key it gives for the game's spellings of one
path: all must be the one key, and a plain path must come out as it did. Host paths are not touched, only the lookup key.

python -I -B tests/test_mods_path_key.py [--cc gcc]
"""
import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # (python -I leaves the check's own folder off the path)
from srccut import block

RUN_ALL_ARGS = ["--cc", "{cxx}"]

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r"""
#include <ctype.h>
#include <stdio.h>
#include <string.h>


@CUT@

static int failed;
static void same(const char *given, const char *want) {
    char key[256];
    snprintf(key, sizeof key, "%s", given);
    lower_slash(key);
    if (strcmp(key, want)) {
        printf("FAIL: %s gave the key %s, not %s\n", given, key, want);
        failed = 1;
    }
}

int main(void) {
    same("Voice/Resource/Stream/X.bwav", "voice/resource/stream/x.bwav");                 /* (as before) */
    same("Voice\\Resource\\Stream\\X.bwav", "voice/resource/stream/x.bwav");              /* (as before) */
    same("Voice/Resource//Stream/USen_EventFlowMsg-_Dm_Kokiri_0030--Dm_Kokiri_0030_Text_018_b.bwav",
         "voice/resource/stream/usen_eventflowmsg-_dm_kokiri_0030--dm_kokiri_0030_text_018_b.bwav");   /* (#341) */
    same("Sound/Resource///Stream\\\\Dm_Kokiri_0000.bwav", "sound/resource/stream/dm_kokiri_0000.bwav");
    same("UI/", "ui/");                                                                    /* (a folder's own slash stays) */
    same("", "");
    if (!failed) printf("PASS: a doubled slash in a path finds the same mod file as a single one\n");
    return failed;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="gcc")
    args = parser.parse_args()
    cut = block((ROOT / "host" / "mods.c").read_text(encoding="utf-8"), "static void lower_slash(char *s) {")
    with tempfile.TemporaryDirectory(prefix="mods-path-key-") as tmp:
        src = Path(tmp) / "path_key.c"
        src.write_text(HARNESS.replace("@CUT@", cut), encoding="utf-8")
        exe = Path(tmp) / "path-key"
        subprocess.run([args.cc, "-x", "c", "-std=c11", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
        if subprocess.run([str(exe)]).returncode:
            raise SystemExit("FAIL: a doubled slash in a RomFS path does not find the mod's file (above)")


if __name__ == "__main__":
    main()
