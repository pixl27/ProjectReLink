# Red Tunic 5.0.6

- Fixed the Windows Builder failure with optional FSR 4 enabled. The renderer now obtains output and render dimensions from Red Tunic's settings code. [Issue #13](https://github.com/spacefarergames/RedTunic/issues/13)
- Windows pauses speculative pipeline and program loading when physical RAM or commit headroom runs low. On integrated graphics systems with up to 20 GiB of RAM, the pause also considers how much private memory the game has committed.
- Vega texture lookahead pauses under memory pressure by default. The game continues to load required textures and pipelines on demand.
- The shader translator and cache format are unchanged. The Vega profile still skips automatic startup shader preparation.
- Verified the optimized Windows FSR 4 renderer build and focused checks. The effect on long-session freezes and GPU loss still needs a gameplay comparison.
