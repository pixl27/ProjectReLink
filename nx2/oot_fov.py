"""Adjust the gameplay lens before its projection and frustum are built (OoT 1.1.1).

The camera update loads its vertical angle at +0x13c, then writes the angle and its
half-angle's sine, cosine and tangent into sead's perspective projection. Changing
only that load lets the game build both rendering and CPU culling from the chosen
angle, without changing the camera's authored angle or accumulating a scale.
Rekarina 2.0 also identified the second load that feeds the renderer's camera
history. Apply the same lens there so both copies use the same angle.
"""

MAIN = 0x80020000
BUILD_ID = "e0f3ccfaf50065ae4ea01eb5aeb13b1a45da3348"
SITE = MAIN + 0x4c52f8
HISTORY_SITE = MAIN + 0x4c53e8
# The angle load, half-angle multiply and projection angle store.
WORDS = (0xbd413e60, 0x1e210808, 0xbd00a280)
HOOK = ("{ extern void hos_oot_fov(Ctx *c, uint64_t camera); hos_oot_fov(c, c->x[19]); }"
        "   /* (nx2/oot_fov.py: gameplay field of view) */")


def install(lifter, img, build_id):
    if build_id != BUILD_ID or any(img.word(SITE + 4 * i) != word for i, word in enumerate(WORDS)):
        print("field of view: unsupported camera code, left out")
        return 0
    lifter.after[SITE] = (lifter.after[SITE] + "\n" if SITE in lifter.after else "") + HOOK
    if img.word(HISTORY_SITE) != WORDS[0]:
        print("field of view: gameplay lens hooked, camera history load did not match")
        return 1
    lifter.after[HISTORY_SITE] = (lifter.after[HISTORY_SITE] + "\n" if HISTORY_SITE in lifter.after else "") + HOOK
    print("field of view: gameplay lens and camera history hooked")
    return 2
