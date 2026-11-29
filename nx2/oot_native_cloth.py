"""Cloth sites from Longshot cda3d8837, restricted to the supported build."""

import a64_lift

BUILD_ID = "e0f3ccfaf50065ae4ea01eb5aeb13b1a45da3348"

# (function, hook offset, jump offset, callback, masked instruction signatures)
SITES = (
    (0x81c7f880, 0x0, None, "hos_site_cloth_bend", ((0, '7100041f 5400000b/ff00001f 90000008/9f00001f fd400080'),)),
    (0x81c7bd00, 0x0, None, "hos_site_cloth_anchor", ((1000, '2f00e407 14000000/fc000000 d65f03c0 00000000 00000000 00000000 bd406c00'),)),
    (0x81cdff40, 0x0, None, "hos_site_cloth_matrices", ((6876, '6cc53bef d65f03c0 d503237f'),)),
    (0x81c86720, 0x19c, 0x258, "hos_site_cloth_links", ((380, 'b9403289 7100053f 5400000b/ff00001f f940168a 12bff00b 9100114a'),)),
    (0x81c86720, 0x258, None, "cloth_links_end", ()),
    (0x81c7d2e0, 0x19c, 0x27c, "hos_site_cloth_bend_links", ((380, 'b9403289 7100053f 5400000b/ff00001f 9000000b/9f00001f'),)),
    (0x81c7d2e0, 0x27c, None, "cloth_bend_links_end", ()),
    (0x81c88940, 0x19c, 0x228, "hos_site_cloth_tethers", ((372, 'b9403289 7100053f 5400000b/ff00001f f940168a 2f00e407'),)),
    (0x81c88940, 0x228, None, "cloth_tethers_end", ()),
    (0x81b38800, 0x13c, 0x214, "hos_site_cloth_boxes", ((316, '90000009/9f00001f f9434129 b9402a8a'),)),
    (0x81b38800, 0x214, None, "cloth_boxes_end", ()),
    (0x81b5a3c0, 0x278, 0x39c, "hos_site_cloth_cull", ((632, '710006df 36000018/fff8001f 5400000b/ff00001f f940228a'),)),
    (0x81b5a3c0, 0x39c, None, "cloth_cull_end", ()),
    (0x81c66a60, 0x468, 0x650, "hos_site_cloth_verlet", ((1128, 'f94007e8 11000f29'),)),
    (0x81c66a60, 0x650, None, "cloth_verlet_end", ()),
    (0x81b8c000, 0x118, 0x58b4, "hos_site_cloth_capsule", ((276, 'ad0387e0 14000000/fc000000'),)),
    (0x81b8c000, 0x58b4, None, "cloth_capsule_records_end", ()),
    (0x81b8c000, 0x58d0, 0x11068, "hos_site_cloth_capsule_tail", ((22716, '72000d29 54000000/ff00001f 1e2e1000 2f00e401 12bff00a'),)),
    (0x81b8c000, 0x11068, None, "cloth_capsule_end", ()),
    (0x81c1a240, 0xe8, 0x560c, "hos_site_cloth_sphere", ((224, '3dc09da0 3d8027e0 14000000/fc000000'),)),
    (0x81c1a240, 0x560c, None, "cloth_sphere_records_end", ()),
    (0x81db9a40, 0x6bf8, 0x7830, "hos_site_cloth_skin", ((27592, 'f9407aa1 14000000/fc000000 d503201f d503201f d503201f d503201f'), (27628, '1100054a 6b09015f 54000000/ff00001f'))),
    (0x81db9a40, 0x7830, None, "cloth_skin_end", ()),
    (0x81ce6500, 0x124, 0x35c, "hos_site_cloth_bones", ((220, 'f9421508 b9400108'), (292, 'b9403a68 34000008/ff00001f b9405aa8 7100051f 5400000b/ff00001f'))),
    (0x81ce6500, 0x35c, None, "cloth_bones_end", ()),
)


def _matches(img, address, signature):
    for index, token in enumerate(signature.split()):
        word, _, mask = token.partition("/")
        mask = int(mask, 16) if mask else 0xffffffff
        if img.word(address + 4 * index) & mask != int(word, 16) & mask:
            return False
    return True


def install(lifter, img, build_id):
    if build_id != BUILD_ID:
        return 0

    for entry, offset, target, callback, checks in SITES:
        body, _ = lifter.funcs.get(entry, ({}, set()))
        if (entry + offset not in body or (target is not None and entry + target not in body)
                or any(not _matches(img, entry + at, sig) for at, sig in checks)):
            print(f"native cloth: unsupported lift at {entry + offset:#x} ({callback}); keeping the original cloth")
            return 0

    for entry, offset, target, callback, _ in SITES:
        lifter.no_local.add(entry)
        declaration = f"extern int {callback}(Ctx *A64_NOESC);"
        call = f"{callback}(c)"
        if not offset:
            lifter.entry_hooks[entry] = f"    {{ {declaration} if ({call}) return; }}"
            continue
        if target is not None:
            lifter.funcs[entry][1].add(entry + target)
            call = f"if ({call}) goto L_{entry + target:08x}"
        # A label forces the kit to flush its pending fast-float region.
        lifter.funcs[entry][1].add(entry + offset)
        lifter.before.setdefault(entry, {})[entry + offset] = f"{{ {declaration} {call}; }}"
    print(f"native cloth: {len(SITES)} checked lift sites installed")
    return len(SITES)


def install_emitter():
    """Splice at emitted labels without altering the vendored lifter."""
    original_emit = a64_lift.Lifter.emit_function
    original_dead_flags = a64_lift.Lifter.dead_flags

    def dead_flags(self, body, pcs, texts):
        # The ordinary control-flow graph cannot see the edges added below.
        if getattr(self, "before", {}).get(self.cur):
            return {}
        return original_dead_flags(self, body, pcs, texts)

    def emit_function(self, entry, texts):
        text, refs = original_emit(self, entry, texts)
        for pc, call in getattr(self, "before", {}).get(entry, {}).items():
            label = f"L_{pc:08x}:;\n"
            if text.count(label) != 1:
                raise RuntimeError(f"native cloth: missing or duplicate lift label at {pc:#x}")
            text = text.replace(label, label + call + "\n", 1)
        return text, refs

    a64_lift.Lifter.dead_flags = dead_flags
    a64_lift.Lifter.emit_function = emit_function
