# Red Tunic 5.1.2

This maintenance release adapts three fixes from [Rekarina 2.0](https://git.rekarina.dev/rekarina/rekarina/releases/tag/v2.0.0).

- The renderer's camera history now uses the same field-of-view setting as the gameplay projection. This addresses foliage popping when the field of view is adjusted.
- Vulkan replay rejects unsuccessful timeline queries and invalid completion counter values before applying staged writes. A reported device loss follows Red Tunic's existing reporting and shutdown path.
- On memory-constrained systems, `RX_VK_STAGING_REFUSAL_MEMO=1` can avoid repeating a staging allocation that already failed at the same size until replay records or completes more work. Available arenas and spare memory remain eligible. This experiment is off by default.

Rebuild into your existing output folder to retain your saves, settings, and compatible shader pipeline cache. These changes require no shader source or cache-format changes.
