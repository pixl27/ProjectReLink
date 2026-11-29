"""Keep FSR's input linear while preserving DLSS and PsychoV35 HDR paths.

Run with: python3 -I -B nx2/test_vk_fsr_linear_color.py
"""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def function(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start : index + 1]
    raise AssertionError(f"unterminated function: {signature}")


def main() -> None:
    dlss = (ROOT / "gpu" / "vk" / "vk_dlss.cpp").read_text(encoding="utf-8")
    upscale = function(dlss, "bool dlss_upscale(")
    make_fsr = function(dlss, "bool make_fsr(")
    assert "const bool fsr_linear = fsr && !hdr_path" in upscale
    assert "(fsr_linear ? 8 : 0)" in upscale
    assert "(hdr_path ? 32 : 0)" in upscale
    assert "out_pass(cmd, s, picture, !native, out_view, ow, oh, fsr_linear, out16)" in upscale
    assert "RX_VK_FSR_SRGB" not in dlss
    assert "RX_VK_FSR_LINEAR" not in dlss
    assert "FSR_PERCEPTUAL" not in make_fsr

    prep = (ROOT / "gpu" / "vk" / "shaders" / "dlss_prep.comp").read_text(encoding="utf-8")
    assert "if ((pc.flags & 8) != 0) c *= c" in prep
    assert "(pc.flags & 32) != 0 ? max(c, vec3(0.0)) : clamp(c, 0.0, 1.0)" in prep

    for name in ("dlss_out.comp", "dlss_out16.comp"):
        output = (ROOT / "gpu" / "vk" / "shaders" / name).read_text(encoding="utf-8")
        assert "pc.linear != 0 ? sqrt(max(c, vec3(0.0)))" in output
        assert "c *= c" in output
    post = (ROOT / "gpu" / "vk" / "shaders" / "dlss_post.comp").read_text(encoding="utf-8")
    assert "imageStore(dst, g, vec4(sqrt(aces(x)), 1.0))" in post

    fsr_source = (ROOT / "gpu" / "vk" / "vk_fsr.cpp").read_text(encoding="utf-8")
    dispatch = function(fsr_source, "uint32_t fsr_dispatch(")
    assert "d.flags = 0" in dispatch
    assert "d.sharpness = fsr_rcas_sharpness()" in dispatch
    assert "d.enableSharpening = d.sharpness > 0.0f" in dispatch
    assert 'getenv("RX_VK_FSR_SHARPNESS")' in fsr_source
    assert "f.perceptual" not in fsr_source
    assert "FSR_PERCEPTUAL" not in fsr_source

    framegen_source = (ROOT / "gpu" / "vk" / "vk_framegen.cpp").read_text(encoding="utf-8")
    framegen_scale = function(framegen_source, "VkImage framegen_scale(")
    assert "const bool rcas = fsr_rcas_active()" in framegen_scale
    assert "(upscaler_sharpens() || rcas) ? 0 : opts.sharpness" in framegen_scale
    rcas_active = function(framegen_source, "bool fsr_rcas_active()")
    assert "fsr_rcas_sharpness() > 0.0f" in rcas_active
    assert "mode == upscaler_rows::FSR || mode == upscaler_rows::FSR_AA" in rcas_active

    # DLSS keeps its perceptual input/output conversion; FSR converts the same LDR
    # input to linear before dispatch and preserves that linear result afterward.
    def prep(sample: float, linearize: bool) -> float:
        return sample * sample if linearize else sample

    def output_pass(sample: float, linear_input: bool) -> float:
        return sample if linear_input else sample * sample

    for sample in (0.0, 0.1, 0.5, 0.9, 1.0):
        expected = sample * sample
        assert output_pass(prep(sample, False), False) == expected
        assert output_pass(prep(sample, True), True) == expected

    print("vk_fsr_linear_color: FSR linear, DLSS and HDR paths preserved")


if __name__ == "__main__":
    main()
