"""Emit the complete production fallback epilogues and validate them as Vulkan 1.3 SPIR-V.

python nx2/test_mesh_fallback_spirv.py --headers <SPIRV-Headers/include> --spirv-val <spirv-val>
"""
import argparse
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def block(text: str, marker: str) -> str:
    start = text.index(marker)
    end = text.index("{", start) + 1
    depth = 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="clang++")
    parser.add_argument("--headers", type=Path, required=True)
    parser.add_argument("--spirv-val", default="spirv-val")
    args = parser.parse_args()

    sirit = ROOT / "gpu/vk/sirit"
    sources = sorted((sirit / "src").rglob("*.cpp"))
    include_dirs = [
        ROOT / "gpu/vk/eden",
        ROOT / "gpu/vk/compat",
        ROOT / "gpu/compat",
        ROOT / "gpu/third_party/suyu",
        sirit / "include",
        sirit / "src",
        args.headers,
    ]
    with tempfile.TemporaryDirectory(prefix="mesh-fallback-spirv-") as temporary:
        directory = Path(temporary)
        executable = directory / "fixture.exe"
        cpp = ROOT / "gpu/vk/tests/mesh_fallback_spirv_test.cpp"
        is_msvc = Path(args.cxx).name.lower() in {"cl", "cl.exe"}
        if is_msvc:
            command = [
                args.cxx,
                "/nologo",
                "/std:c++20",
                "/O1",
                "/W0",
                "/EHsc",
                "/Gy",
                *["/I" + str(path) for path in include_dirs],
                str(cpp),
                *map(str, sources),
                "/Fe:" + str(executable),
                "/link",
                "/OPT:REF",
            ]
        else:
            command = [
                args.cxx,
                "-std=c++20",
                "-O1",
                "-ffunction-sections",
                *["-I" + str(path) for path in include_dirs],
                str(cpp),
                *map(str, sources),
                "-Wl,--gc-sections",
                "-o",
                str(executable),
            ]
        subprocess.run(command, check=True, cwd=directory)
        subprocess.run([str(executable), str(directory)], check=True)
        for name in ("task.spv", "mesh.spv", "vertex.spv"):
            subprocess.run(
                [args.spirv_val, "--target-env", "vulkan1.3", str(directory / name)],
                check=True,
            )
            print("PASS:", name, "physical accesses aligned to 4 bytes")


if __name__ == "__main__":
    main()
