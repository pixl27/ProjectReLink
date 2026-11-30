# Red Tunic 5.1.3

This maintenance update addresses texture memory growth during longer play sessions.

- The Vulkan renderer can now free finalized terrain render targets once the game has overwritten most of their backing memory. This also works while the renderer is within its texture budget. The change adapts [Longshotâ€™s terrain retention fix](https://git.magicbean.dev/MagicBeanDev/Longshot/commit/93bc8a7fb8d53463ad5086603b10ea860cccfdb0).
- The regression test simulates 30 laps through terrain that the game revisits and overwrites. Within budget, the renderer retains 120 of 1,800 test tiles, down from 1,800.

In a matched 25-second Hyrule Field walk at 720p on Radeon Vega, average FPS rose **7.7%** (11.30 to 12.17), the 99th-percentile frame time fell **23.6%** (227.5 to 173.7 ms), and frames over 100 ms fell from **57 to 34**. Two warm camera sweeps also improved median frame time, although their slowest frames were longer. These are results from one Windows Vega system. [Walk test record](docs/tested/2026-11-30-terrain-retention-codex-walk02.md)

This update makes no changes to shader sources or the cache format. Rebuild into your existing output folder to keep your saves, settings, and compatible caches.
