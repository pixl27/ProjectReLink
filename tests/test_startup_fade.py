"""The start-up screen's end: a fade to black of about 0.4 s before the game's first frame, none after a screen of under
1.5 s or when the window is not shown. gpu/vk/vk_main.cpp's painter draws the fade itself, so prepare_with_screen must let it
finish (paint_stop only after the wait has run out) before it hides the screen; vk_menu.cpp draws the fade over everything and
puts it back to 0 when the screen goes.

    python -I -B tests/test_startup_fade.py
"""
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def need(text, pattern, what):
    if not re.search(pattern, text, re.S):
        raise SystemExit("FAIL: " + what)


def main():
    main_cpp = (ROOT / "gpu/vk/vk_main.cpp").read_text(encoding="utf-8")
    menu = (ROOT / "gpu/vk/vk_menu.cpp").read_text(encoding="utf-8")
    started = main_cpp[main_cpp.index("bool started_up() {"):main_cpp.index("int start(void* hwnd) {")]
    need(started, r'const auto fast_start = \[\] \{.*?precompile_index_only\(\);.*?if \(!dev.offscreen\).*?'
                  r'view.title = "Fast startup enabled";.*?startup_screen\(&view\);',
         "fast startup must reuse the index and show the windowed splash")
    need(started, r"if \(!precompile_wanted\(\)\) \{\s*fast_start\(\);\s*return true;",
         "explicitly disabling preload must show the splash without entering preparation")
    need(started, r"if \(!prepare_all && igpu_prepares_in_play\(\)\).*?fast_start\(\);",
         "the integrated GPU on-demand path must use the splash too")
    need(menu, r"startup_transient_at.compare_exchange_strong.*?elapsed = .*?v\.fraction = -1;",
         "the indeterminate splash starts on its first visible frame")
    need(menu, r"std::fmod\(elapsed \* 0\.65f, 1\.0f\).*?AddRectFilledMultiColor",
         "the fast startup indicator moves with elapsed time")
    need(menu, r"t_in \* t_in \* \(3\.0f - 2\.0f \* t_in\).*?255 \* \(1\.0f - fade_in\)",
         "the fast startup splash eases in over the warm background")
    need(menu, r"transient_fade_out = t \* t \* \(3\.0f - 2\.0f \* t\).*?"
               r"c\.d->VtxBuffer\[i\]\.col = ui::alpha\(c\.d->VtxBuffer\[i\]\.col, 1\.0f - transient_fade_out\).*?"
               r"if \(elapsed >= 1\.72f\) startup_screen\(nullptr\);",
         "fast startup must reveal the game underneath and clear itself")
    prep = main_cpp[main_cpp.index("void prepare_with_screen() {"):main_cpp.index("bool started_up() {")]
    need(prep, r"if \(shown >= 1\.5 && !paint_stop\.load\(\)\)", "the fade is not skipped after a short screen")
    need(prep, r"/ 0\.4;.*?startup_fade_to\(\(float\)std::min\(f, 1\.0\)\).*?present_image", "the fade does not run 0.4 s and present")
    join = prep[prep.index("worker.join();"):]
    if join.index("paint_stop.store(true)") < join.index("WaitForSingleObject(painted"):
        raise SystemExit("FAIL: the painter is stopped before its fade can run")
    need(join, r"WaitForSingleObject\(painted, (\d+)\)", "no wait for the painter")
    wait = int(re.search(r"WaitForSingleObject\(painted, (\d+)\)", join).group(1))
    if wait < 1000 + 400:
        raise SystemExit("FAIL: the wait for the painter (%d ms) is shorter than a present and the fade" % wait)
    if join.index("WaitForSingleObject(painted") > join.index("startup_screen(nullptr)"):
        raise SystemExit("FAIL: the screen is hidden before the painter ends")
    draw = menu[menu.index("void draw_startup(ui::Ctx& c) {"):menu.index("void startup_fade_to(float f)")]
    tail = draw[draw.rindex("startup_fade.load"):]
    need(tail, r"AddRectFilled\(ImVec2\(0, 0\), ImVec2\(w, h\), ui::rgba\(0, 0, 0,", "the fade is not drawn over the whole screen")
    need(menu, r"startup_on\.store\(false, std::memory_order_release\);\s*startup_fade\.store\(0", "the fade is not reset when the screen goes")
    print("PASS: integrated-GPU startup shows an animated Red Tunic screen, fades smoothly, and clears; prepared startup fades to black")


if __name__ == "__main__":
    main()
