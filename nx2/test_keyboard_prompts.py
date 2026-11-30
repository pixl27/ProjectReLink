"""(relink) Test of the keyboard's button prompts (nx2/button_glyphs.py's keyboard family, host/prompts.c's Keyboard), run by
hand, without the game: a Python with fontTools and Pillow, and zstandard for the host's part.

    python -I nx2/test_keyboard_prompts.py [--sheet <folder>] [--clang <clang>]

The game's External font is not needed: the script makes a stand-in with fontTools, shaped as the game's is where
button_glyphs.py cares (CFF with a charset of its own and a global subroutine an original glyph calls, the Switch buttons'
code points with their classes' advances, a Windows format 4 cmap and a Macintosh one, unmapped glyphs after the last
mapped one that make room, its tables in the game's order: hmtx before cmap, so the keyboard's font, with more glyphs,
has its cmap elsewhere and its own family_slot and family_cmap records), wrapped as the game's file. From it button_glyphs.make_fonts makes the three fonts, and the
test checks with readers of its own (those of nx2/test_button_glyphs.py, and fontTools for the subroutines):
  - keyboard.otf: as long as the original, checksums, the font record's hash, every code point but the twelve keeps its
    glyph and advance and renders as before (the original's own subroutine still called right), the twelve as ReLink's
    default keys; a key record for every key code of KEYS; each key's outline as fontTools draws it, subroutines and
    all, is the one button_glyphs.key_contours gives, its outlines do not touch or cross, it renders at 64 and 20 px,
    and no two keys look the same at 64 px;
  - xbox.otf and playstation.otf: still made, their slots and labels as before;
  - less room: the most wanted keys made, the rest left out (no key record), ReLink's default keys always among them;
    no room: the pads' fonts made, no keyboard.otf, no key record, one line about it;
  - the host's side (with --clang or a clang found): host/prompts.c built alone (-DPROMPTS_CORE_ONLY) with a small
    program, run for Keyboard with some bindings (a key drawn, none, a key not drawn, Left Shift as Shift, the mouse's
    left button): the file it writes decompresses and unwraps to a font whose twelve code points are those keys' glyphs
    or the Switch's own, with its checksums right; and for Xbox as before; and Keyboard refused with one line when
    prompts.txt has no key record.
A contact sheet of the keys at 64 and 20 px goes into --sheet as prompts_keyboard.png.
"""
import argparse
import contextlib
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import button_glyphs as bg  # noqa: E402
import test_button_glyphs as tb  # noqa: E402 (its readers)

SWITCH_CP = {"A": 0xE040, "B": 0xE041, "X": 0xE042, "Y": 0xE043, "L": 0xE044, "R": 0xE045, "ZL": 0xE046, "ZR": 0xE047,
             "Plus": 0xE04B, "Minus": 0xE04C, "LS": 0xE056, "RS": 0xE057}
# ReLink's default keys, by hand (host/nn_hid.c key_default's first keys)
DEFAULT_KEYS = {"A": 0x45, "B": 0x10, "X": 0x20, "Y": 0x01, "L": 0x51, "R": 0x52, "ZL": 0x5A, "ZR": 0x58, "Plus": 0x09,
                "Minus": 0x4D, "LS": 0x11, "RS": 0x43}
ADVANCE = {0xE040: 640, 0xE041: 640, 0xE042: 640, 0xE043: 640, 0xE044: 720, 0xE045: 720, 0xE046: 720, 0xE047: 720,
           0xE04B: 600, 0xE04C: 600, 0xE056: 700, 0xE057: 700}
failures = []


def check(ok, what):
    if not ok:
        failures.append(what)
        print("FAIL", what)


# --- the stand-in font -------------------------------------------------------------------------------------------------

# the game's External has its tables in this order in the file: hmtx before cmap, so a font with another number of
# glyphs (the keyboard's) has its cmap and slots elsewhere than the pads' fonts
GAME_ORDER = ("head", "hhea", "maxp", "OS/2", "hmtx", "cmap", "CFF ", "name", "post")


def reorder(font, order):
    """the sfnt with its tables in the file in that order (the directory as it is), head's checkSumAdjustment again"""
    dirs = {t: (o, ln) for t, _, o, ln in bg.tables(font)}
    out = bytearray(font[:12 + 16 * len(dirs)])
    at = {}
    for tag in list(order) + [t for t in dirs if t not in order]:
        out += b"\0" * (-len(out) % 4)
        at[tag] = len(out)
        o, ln = dirs[tag]
        out += font[o:o + ln]
    out += b"\0" * (-len(out) % 4)
    for i in range(len(dirs)):
        tag = out[12 + 16 * i:16 + 16 * i].decode("latin-1")
        struct.pack_into(">I", out, 12 + 16 * i + 8, at[tag])
    h = at["head"] + 8
    out[h:h + 4] = b"\0\0\0\0"
    struct.pack_into(">I", out, h, (0xB1B0AFBA - bg.checksum(bytes(out))) & 0xFFFFFFFF)
    return bytes(out)


def stand_in(room, table_order=GAME_ORDER):
    """a CFF font shaped as the game's External, with room unmapped glyphs at its end (each ~110 bytes), its tables in
    order, wrapped as the game's file: (the file, the font)"""
    from fontTools.fontBuilder import FontBuilder
    from fontTools.misc.psCharStrings import T2CharString
    from fontTools.ttLib.tables._c_m_a_p import cmap_format_4, cmap_format_6
    cps = list(range(0xE040, 0xE093))
    order = [".notdef", "space", "A"] + [f"u{cp:04X}" for cp in cps] + [f"pad{i}" for i in range(room)]
    cmap = {0x20: "space", 0x41: "A"}
    cmap.update({cp: f"u{cp:04X}" for cp in cps})
    fb = FontBuilder(1000, isTTF=False)
    fb.setupGlyphOrder(order)
    fb.setupCharacterMap(cmap)
    adv = {n: 600 for n in order}
    adv.update({f"u{cp:04X}": a for cp, a in ADVANCE.items()})
    adv["space"] = 250

    def box(w, x0, y0, x1, y1, extra=()):
        return [w, x0, y0, "rmoveto", x1 - x0, "hlineto", y1 - y0, "vlineto", x0 - x1, "hlineto"] + list(extra)
    cs = {".notdef": [500, "endchar"], "space": [250, "endchar"], "A": box(600, 50, 0, 550, 700) + ["endchar"]}
    for i, cp in enumerate(cps):
        n = f"u{cp:04X}"
        if cp == 0xE050:              # (one glyph that calls the font's own global subroutine)
            cs[n] = [adv[n], 100, 100, "rmoveto", -107, "callgsubr", "endchar"]
        else:
            cs[n] = box(adv[n], 40 + i % 7, 30, adv[n] - 40, 560 - i % 5) + \
                [-200 + i % 3, -200, "rmoveto", 120, "hlineto", 140, "vlineto", -120, "hlineto", "endchar"]
    for i in range(room):
        prog = [600]
        for k in range(12):
            prog += [5 + k, 9, "rmoveto", 30 + k, "hlineto", 20 + i % 9, "vlineto", -30 - k, "hlineto"]
        cs[f"pad{i}"] = prog + ["endchar"]
    fb.setupCFF("StandIn", {"FullName": "Stand In"}, {n: T2CharString(program=p) for n, p in cs.items()}, {})
    cff = fb.font["CFF "].cff
    gsubr = T2CharString(program=[300, "hlineto", 300, "vlineto", -300, "hlineto", "return"])
    cff.GlobalSubrs.append(gsubr)
    for n in order:
        cff.topDictIndex[0].CharStrings[n].globalSubrs = cff.GlobalSubrs
    fb.setupHorizontalMetrics({n: (adv[n], 0) for n in order})
    fb.setupHorizontalHeader(ascent=800, descent=-200)
    fb.setupNameTable({"familyName": "Stand In", "styleName": "Regular"})
    fb.setupOS2()
    fb.setupPost(keepGlyphNames=False)
    t4 = cmap_format_4(4)
    t4.platformID, t4.platEncID, t4.language, t4.cmap = 3, 1, 0, dict(cmap)
    t6 = cmap_format_6(6)
    t6.platformID, t6.platEncID, t6.language, t6.cmap = 1, 0, 0, {c: g for c, g in cmap.items() if c < 0x100}
    fb.font["cmap"].tables = [t6, t4]
    f = io.BytesIO()
    fb.save(f)
    font = reorder(f.getvalue(), table_order) if table_order else f.getvalue()
    key = bytes.fromhex("5a3c9e17")
    after = b"\x01\x02\x03"
    wrapped = (bg.BFOTF_MAGIC + bytes(a ^ b for a, b in zip(len(font).to_bytes(4, "big"), key)) +
               bytes(c ^ key[i & 3] for i, c in enumerate(font)) + after)
    return wrapped, font


def sidecar(path):
    side = {"slot": {}, "label": {}, "key": {}, "switch": {}, "font": {}, "fslot": {}, "fcmap": {}}
    for line in open(path, encoding="ascii").read().splitlines():
        if not line or line.startswith("#"):
            continue
        w = line.split()
        if w[0] == "slot":
            side["slot"][int(w[1], 16)] = int(w[2])
        elif w[0] == "label":
            side["label"][(w[1], w[2])] = int(w[3])
        elif w[0] == "key":
            side["key"][(w[1], int(w[2]))] = int(w[3])
        elif w[0] == "switch":
            side["switch"][int(w[1], 16)] = int(w[2])
        elif w[0] == "font":
            side["font"][w[1]] = int(w[2], 16)
        elif w[0] == "family_slot":
            side["fslot"][(w[1], int(w[2], 16))] = int(w[3])
        elif w[0] == "family_cmap":
            side["fcmap"][w[1]] = [int(v) for v in w[2:]]
        else:
            side[w[0]] = w[1:]
    return side


def slots(side, fam):
    """the family's slot offsets: its own records, else the shared ones"""
    own = {cp: at for (f, cp), at in side["fslot"].items() if f == fam}
    return own or side["slot"]


def make(wrapped):
    """make_fonts into a new folder: (folder, its stderr lines)"""
    d = tempfile.mkdtemp(prefix="relink_kbprompts_")
    err = io.StringIO()
    with contextlib.redirect_stderr(err):
        bg.make_fonts(wrapped, d)
    return d, err.getvalue().splitlines()


# --- outlines --------------------------------------------------------------------------------------------------------

def drawn(font, gid):
    """a glyph's contours as fontTools draws it (subroutines followed): [[on-curve points]], [[flattened points]]"""
    from fontTools.pens.recordingPen import RecordingPen
    from fontTools.ttLib import TTFont
    tt = TTFont(io.BytesIO(font))
    name = tt.getGlyphOrder()[gid]
    pen = RecordingPen()
    tt.getGlyphSet()[name].draw(pen)
    on, flat = [], []
    for op, args in pen.value:
        if op == "moveTo":
            on.append([args[0]])
            flat.append([args[0]])
        elif op == "lineTo":
            on[-1].append(args[0])
            flat[-1].append(args[0])
        elif op == "curveTo":
            p0, (c1, c2, p3) = flat[-1][-1], args
            for j in range(1, 9):
                t = j / 8
                u = 1 - t
                flat[-1].append(tuple(u ** 3 * p0[k] + 3 * u * u * t * c1[k] + 3 * u * t * t * c2[k] + t ** 3 * p3[k]
                                      for k in (0, 1)))
            on[-1].append(p3)
    for c in on:
        if len(c) > 1 and c[-1] == c[0]:
            c.pop()
    return on, flat


def expected(name, advances):
    """a key's on-curve points as button_glyphs means them (rounded as path_ops rounds them)"""
    contours, _ = bg.key_contours(name, advances)
    out = []
    for c in contours:
        segs = [(s[0], [(round(q[0]), round(q[1])) for q in s[1:]]) for s in c]
        segs = [s for s in segs if len(set(s[1])) > 1]
        if segs and segs[-1][0] == "L" and segs[-1][1][1] == segs[0][1][0]:
            segs.pop()
        if segs:
            pts = [segs[0][1][0]] + [s[1][-1] for s in segs]
            if pts[-1] == pts[0]:
                pts.pop()
            out.append(pts)
    return out


# --- the checks --------------------------------------------------------------------------------------------------------

def check_fonts(d, orig, side, keys, sheet):
    from PIL import Image, ImageDraw, ImageFont
    o_maps, o_cs, o_adv = tb.cmaps(orig), tb.cff_glyphs(orig)[0], tb.advances(orig)
    advances = {"face": 640, "shoulder": 720, "trigger": 720, "start": 600, "stick": 700}

    def render(data, cp, size):
        font = ImageFont.truetype(io.BytesIO(data), size)
        im = Image.new("L", (size * 4, size * 2), 0)
        ImageDraw.Draw(im).text((size // 2, size * 3 // 2), chr(cp), font=font, fill=255, anchor="ls")
        return im
    for fam in ("xbox", "playstation", "keyboard"):
        f = open(os.path.join(d, fam + ".otf"), "rb").read()
        check(len(f) == len(orig), f"{fam}: length")
        check(side["font"].get(fam) == bg.fnv1a64(f), f"{fam}: the font record's hash")
        check(tb.checksums_ok(f) is None, f"{fam}: {tb.checksums_ok(f)}")
        maps, cs, adv = tb.cmaps(f), tb.cff_glyphs(f)[0], tb.advances(f)
        check(sorted(maps) == sorted(o_maps), f"{fam}: cmap subtables")
        for key, om in o_maps.items():
            check(sorted(maps[key]) == sorted(om), f"{fam}: cmap {key} code points")
            for cp, g in om.items():
                if cp not in ADVANCE:
                    check(cs[maps[key][cp]] == o_cs[g] and adv[maps[key][cp]] == o_adv[g], f"{fam}: U+{cp:04X} kept")
        for cp in (0x41, 0xE050, 0xE048, 0xE092):
            check(render(f, cp, 64).tobytes() == render(orig, cp, 64).tobytes(), f"{fam}: U+{cp:04X} renders as before")
        d_ = tb.directory(f)
        check(side["fcmap"].get(fam, [int(v) for v in side["cmap"]]) == [d_["cmap"][1], d_["cmap"][2], d_["cmap"][3] + 4],
              f"{fam}: its cmap record")
        moved = [d_["cmap"][1], d_["cmap"][2], d_["cmap"][3] + 4] != [int(v) for v in side["cmap"]]
        check((fam in side["fcmap"]) == moved and (fam == "keyboard" or not moved),
              f"{fam}: its own cmap record only when its cmap moved (the keyboard's alone)")
        for name, cp in SWITCH_CP.items():
            g = maps[(3, 1)][cp]
            at = slots(side, fam)[cp]
            check(struct.unpack(">H", f[at:at + 2])[0] == g, f"{fam}: slot U+{cp:04X}")
            if fam == "keyboard":
                check(g == side["key"].get(("keyboard", DEFAULT_KEYS[name])), f"keyboard: U+{cp:04X} is ReLink's default key")
            else:
                check(g == side["label"][(fam, bg.DEFAULT[name])], f"{fam}: U+{cp:04X} is its default label")
        if fam != "keyboard":
            continue

        # every key code of the keys made has its record; the glyphs are the keys' outlines
        want = {code for codes, _ in keys for code in codes}
        check({c for (fm, c) in side["key"] if fm == "keyboard"} == want, f"keyboard: key records for {len(want)} codes")
        shots = {}
        for codes, name in keys:
            g = side["key"][("keyboard", codes[0])]
            check(all(side["key"][("keyboard", c)] == g for c in codes), f"keyboard: {name}'s codes share its glyph")
            on, flat = drawn(f, g)
            check(on == expected(name, advances), f"keyboard: {name} is drawn as button_glyphs means it")
            for problem in tb.outline_problems(flat):
                check(False, f"keyboard: {name}: {problem}")
            check(adv[g] == bg.key_advance(name, advances), f"keyboard: {name}'s advance")
            p = bytearray(f)
            at = slots(side, "keyboard")[0xE040]
            p[at:at + 2] = struct.pack(">H", g)
            shots[name] = {size: render(bytes(p), 0xE040, size) for size in (64, 20)}
            for size in (64, 20):
                check(shots[name][size].getbbox() is not None, f"keyboard: {name} at {size} px is empty")
        seen = {}
        for _, name in keys:
            k = shots[name][64].tobytes()
            check(k not in seen, f"keyboard: {name} and {seen.get(k)} look the same at 64 px")
            seen[k] = name
        if sheet:
            per = 12
            cw = 64 * 4
            im = Image.new("L", (cw * per, 140 * ((len(keys) + per - 1) // per)), 255)
            for i, (_, name) in enumerate(keys):
                x, y = (i % per) * cw, (i // per) * 140
                im.paste(0, (x, y), shots[name][64])
                im.paste(0, (x, y + 100), shots[name][20])
            os.makedirs(sheet, exist_ok=True)
            path = os.path.join(sheet, "prompts_keyboard.png")
            im.save(path)
            print(f"keyboard: contact sheet {path}")


def check_host(d, clang, orig):
    """host/prompts.c's core, built alone and run on the folder"""
    import zstandard
    work = tempfile.mkdtemp(prefix="relink_kbhost_")
    try:
        src = os.path.join(work, "driver.c")
        with open(src, "w") as fh:
            fh.write('#include <stdio.h>\n#include <stdlib.h>\n#include "prompts.h"\n'
                     "int main(int argc, char **argv) {\n"
                     "    int binding[HOS_SW_N];\n"
                     "    for (int i = 0; i < HOS_SW_N; i++) binding[i] = argc > 4 + i ? (int)strtol(argv[4 + i], 0, 0) : -1;\n"
                     "    char note[700];\n"
                     "    const int ok = prompts_make(argv[1], argv[2], binding, argv[3], note, sizeof note);\n"
                     '    printf("%d %s\\n", ok, note);\n'
                     "    return !ok;\n}\n")
        exe = os.path.join(work, "prompts_test.exe")
        r = subprocess.run([clang, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-DPROMPTS_CORE_ONLY",
                            "-I" + os.path.join(ROOT, "host"), src, os.path.join(ROOT, "host", "prompts.c"), "-o", exe],
                           capture_output=True, text=True)
        check(r.returncode == 0, f"host/prompts.c builds alone: {r.stdout}{r.stderr}")
        if r.returncode:
            return
        side = sidecar(os.path.join(d, "prompts.txt"))

        def run(family, binding, folder=d):
            out = os.path.join(work, family + ".bfotf.zs")
            if os.path.exists(out):
                os.remove(out)
            r = subprocess.run([exe, folder, family, out] + [str(v) for v in binding], capture_output=True, text=True)
            print(f"(host {family}: {r.stdout.strip()})")
            if r.returncode:
                return None, r.stdout
            raw = zstandard.ZstdDecompressor().decompress(open(out, "rb").read())
            return bg.unwrap(raw), r.stdout
        # HOS_SW order: A B X Y LS RS L R ZL ZR Plus Minus Left Up Right Down
        names = ["A", "B", "X", "Y", "LS", "RS", "L", "R", "ZL", "ZR", "Plus", "Minus"]
        binding = [0x51, 0, 0x20, 0x01, 0x11, 0x43, 0x90, 0xA0, 0x5A, 0x58, 0x09, 0x4D, 0x31, 0x32, 0x33, 0x34]
        font, note = run("keyboard", binding)
        check(font is not None, "host: keyboard font made")
        if font is not None:
            check(len(font) == len(orig) and tb.checksums_ok(font) is None, f"host: keyboard checksums {tb.checksums_ok(font)}")
            m = tb.cmaps(font)[(3, 1)]
            for name, code in zip(names, binding):
                want = side["key"].get(("keyboard", code), side["switch"][SWITCH_CP[name]])
                check(m[SWITCH_CP[name]] == want, f"host: keyboard {name} bound to {code:#x}")
            check(m[SWITCH_CP["R"]] == side["key"][("keyboard", 0x10)], "host: Left Shift shows Shift")
            check("A shows Q" in note and "B keeps the Switch's" in note and "L keeps the Switch's" in note and
                  "Y shows the mouse's left button" in note, "host: the note says what each button shows")
        pads = [1, 0, 3, 2, 7, 8, 9, 10, 15, 16, 6, 4, 13, 11, 14, 12]
        font, _ = run("xbox", pads)
        check(font is not None and tb.checksums_ok(font) is None, "host: xbox font made")
        if font is not None:
            check(tb.cmaps(font)[(3, 1)][0xE040] == side["label"][("xbox", "east")], "host: xbox A is the east label")
        # a prompts.txt without key records: Keyboard refused, the pads' fonts not
        bare = os.path.join(work, "bare")
        os.makedirs(bare)
        for name in ("xbox.otf", "keyboard.otf"):
            shutil.copy(os.path.join(d, name), bare)
        with open(os.path.join(d, "prompts.txt")) as src_f, open(os.path.join(bare, "prompts.txt"), "w", newline="\n") as o:
            o.write("".join(ln for ln in src_f if not ln.startswith("key ")))
        font, note = run("keyboard", binding, bare)
        check(font is None and "no keyboard key record" in note, "host: keyboard refused without key records")
        font, _ = run("xbox", pads, bare)
        check(font is not None, "host: xbox still made without key records")
        # no keyboard font made by the build (no font keyboard record): Keyboard refused, saying so
        with open(os.path.join(d, "prompts.txt")) as src_f, open(os.path.join(bare, "prompts.txt"), "w", newline="\n") as o:
            o.write("".join(ln for ln in src_f if not ln.startswith("font keyboard")))
        font, note = run("keyboard", binding, bare)
        check(font is None and "the build could not make it" in note, "host: no keyboard font, said plainly")
        # some of the keyboard's own slot records missing: refused
        with open(os.path.join(d, "prompts.txt")) as src_f, open(os.path.join(bare, "prompts.txt"), "w", newline="\n") as o:
            o.write("".join(ln for ln in src_f if not ln.startswith("family_slot keyboard E057")))
        font, note = run("keyboard", binding, bare)
        check(font is None and ("only some" in note or "no slot" in note), "host: the keyboard's slot records whole or none")
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--sheet", help="folder for the contact sheet")
    ap.add_argument("--clang", help="a clang that builds a program here (else RELINK_MINGW's, else one on PATH)")
    a = ap.parse_args(argv)
    clang = a.clang or next((c for c in (os.path.join(os.environ.get("RELINK_MINGW", ""), "bin", "clang.exe"),
                                         shutil.which("clang")) if c and os.path.isfile(c)), None)

    # plenty of room: every key
    wrapped, orig = stand_in(110)
    d, lines = make(wrapped)
    print("\n".join(f"({ln})" for ln in lines))
    check(sorted(os.listdir(d)) == ["keyboard.otf", "playstation.otf", "prompts.txt", "xbox.otf"], "the four files")
    check(any(f"{len(bg.KEYS)} of {len(bg.KEYS)} keys" in ln for ln in lines), "every key made")
    side = sidecar(os.path.join(d, "prompts.txt"))
    check_fonts(d, orig, side, bg.KEYS, a.sheet)
    if clang:
        check_host(d, clang, orig)
    else:
        print("(no clang: host/prompts.c not checked)")
    shutil.rmtree(d)

    # the tables in fontTools' order (cmap before hmtx): the keyboard's cmap where the pads' is, no records of its own
    wrapped, orig = stand_in(110, table_order=None)
    d, lines = make(wrapped)
    side = sidecar(os.path.join(d, "prompts.txt"))
    check(not side["fslot"] and not side["fcmap"] and "keyboard" in side["font"], "cmap before hmtx: no family records")
    check_fonts(d, orig, side, bg.KEYS, None)
    shutil.rmtree(d)

    # less room: the most wanted keys, the others without a record
    need = max(i for i, (codes, _) in enumerate(bg.KEYS) if set(codes) & set(DEFAULT_KEYS.values())) + 1
    for room in (40, 34, 30, 26, 22, 18):
        wrapped, orig = stand_in(room)
        try:
            d, lines = make(wrapped)
        except bg.Unfit as e:
            print(f"(room {room}: the pads' labels do not fit either: {e})")
            break
        side = sidecar(os.path.join(d, "prompts.txt"))
        made = {c for (fm, c) in side["key"] if fm == "keyboard"}
        if "keyboard" in side["font"]:
            n = next(i for i in range(len(bg.KEYS) + 1) if i == len(bg.KEYS) or bg.KEYS[i][0][0] not in made)
            print(f"(room {room}: {n} of {len(bg.KEYS)} keys)")
            check(n >= need and made == {c for codes, _ in bg.KEYS[:n] for c in codes},
                  f"room {room}: the {n} most wanted keys, ReLink's defaults among them")
            if n < len(bg.KEYS):
                check(any("they show the Switch's" in ln for ln in lines), f"room {room}: the keys left out are named")
                check_fonts(d, orig, side, bg.KEYS[:n], None)
        else:
            print(f"(room {room}: no keyboard: {' / '.join(lines)})")
            check(not made and "keyboard.otf" not in os.listdir(d) and
                  sum("keyboard's keys not made" in ln for ln in lines) == 1, f"room {room}: no keyboard, one line")
        shutil.rmtree(d)

    # the keyboard not made (whatever the reason): the pads' fonts and prompts.txt still, nothing of the keyboard's
    real = bg.build_keyboard

    def refuse(orig, layout):
        raise bg.Unfit("refused by the test")
    bg.build_keyboard = refuse
    try:
        wrapped, orig = stand_in(110)
        d, lines = make(wrapped)
        side = sidecar(os.path.join(d, "prompts.txt"))
        check(sorted(os.listdir(d)) == ["playstation.otf", "prompts.txt", "xbox.otf"] and not side["key"] and
              "keyboard" not in side["font"] and sum("keyboard's keys not made" in ln for ln in lines) == 1,
              "no keyboard: the pads' fonts, no key record, one line")
        shutil.rmtree(d)
    finally:
        bg.build_keyboard = real

    print("test_keyboard_prompts:", "FAILED, %d problems" % len(failures) if failures else "all checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
