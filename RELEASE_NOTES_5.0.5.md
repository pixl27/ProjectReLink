# Red Tunic 5.0.5

- Fresh builds on Windows Radeon Vega 1002:15E7 use the audited 720p profile, including GPU ASTC decoding with CPU fallback, BC1 for opaque textures, and the tested texture and detail settings.
- Automatic precompilation is off for this profile. Startup can reach the title sooner. Uncached pipelines can still compile during play, and the Builder retains manual shader preparation.
- The Vulkan renderer returns the optional 64 MiB upload staging spare under critical memory pressure or after an out-of-memory submission. It keeps the usual warm pool under normal load and reclaims only staging buffers the GPU has finished using.
- Existing settings and compatible caches are preserved during rebuilds.
- Two Longshot fixes keep the replay mesh logging counter bounded and allow voice and music mods to match repeated slashes in RomFS paths.
- Settings now has an Environment Flags tab for the shipped profile. It explains each choice and saves overrides for the next launch.
