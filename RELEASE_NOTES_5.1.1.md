# Red Tunic 5.1.1

This maintenance update improves the Windows Builder and adds optional upstream performance experiments. Rebuild into your existing output folder to retain your saves, settings, and compatible shader and pipeline caches.

## Builder fixes

- Cancel works while the build tools are starting, including when the compiler process has already launched.
- Unicode build messages display correctly, and failures report the tool's exit status.
- Rebuild can locate matching tools in portable installations and in ZIP-based updates.
- The bundled Windows C++ toolchain is checked before a long build starts. Missing components are reported with recovery instructions.

## Performance experiments

- Longshot's native cloth solver is available on the supported game build with `HOS_NATIVE_CLOTH=1`. The host checks CPU support and floating-point state before running a native pass. Use `check` to compare while retaining the lifted result. [Longshot PR](https://git.magicbean.dev/MagicBeanDev/Longshot/pulls/2036)
- `RX_VK_BIND_SPAN=1` memoizes eligible reads from dense Vulkan mirrors during the same recording. `RX_VK_CAP_EXCL_GAP=1` reuses exact gaps in the capture exclusion list for diagnostics. [Triforce development notes](https://git.triforceproject.com/triforce/source/src/commit/8cb23131f9117bb6dd358d7cfcbb206eafea0010/docs/development.md)

These experiments are off by default. On the Windows Vega reference PC, the cloth comparison reported zero mismatches across 445,438 calls and the presentation thread reported 65,536 matching dense bindings in Kokiri Forest. Timing varied across repeated runs. The [tested configurations](docs/tested-configurations.md) record the hardware, scene, and results.
