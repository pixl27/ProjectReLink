# Red Tunic 5.1.0

- Settings now has engraved scrollwork, framed red panels, rounded buttons, and icons for each tab. Tab contents fade in, and focused controls retain their ember highlights. Common graphics and startup options have clearer help.
- Fast startup shows an animated splash when startup preparation is off and fades into the game. Matching shader and pipeline caches are reused.
- Capture-range sharing and a large terrain texture disk cache are available as opt-in Vega experiments. Capture sharing showed mixed results, and the terrain cache trial increased CPU upload recording time. Both remain off by default.
- The local Windows Vega build reused the existing cache stamp, and the installation preserved all 231 cache files. Focused menu, cache, and capture tests passed.

Rebuild into your existing game folder to retain your saves, settings, and compatible shader caches. Downloads contain the Builder and source tools. Bring your own supported game copy.
