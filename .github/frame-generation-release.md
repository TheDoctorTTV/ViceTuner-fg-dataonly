Unofficial fork of [HSgod/ViceTuner](https://github.com/HSgod/ViceTuner) that adds 30 → 60 Frame Generation to retail copies of GTA VI on a base PS5. On those copies it works without changing or decrypting the game's code.

> [!WARNING]
> **Photosensitivity:** parts of the picture can still flicker 30 times a second, mostly the car's shadow and the darkened screen edges at speed. If you are sensitive to flicker, do not use Frame Generation.

> [!WARNING]
> **Known issues with Frame Generation on**
> - **Shadows flicker**, most of all the one under your own car.
> - **The darkened screen edges are doubled.** GTA darkens the edges and corners at speed (vignette), and generated frames move that darkening along with the scene.
> - **The full-screen blur looks wrong.** The blurred, grainy background of the weapon wheel and similar menus is not handled yet. The menus themselves are fine.

**New: the UI stays clean**
Minimap, compass, text, weapon wheel, menus and mod menus are now told apart from the scene exactly, instead of guessed. Letters no longer break up, and the UI no longer smears into the scene around it. This needs 4K output; at other resolutions the UI is still guessed.

**Tested on one console only:** base PS5, firmware 14.42, GTA VI `PPSA01547` 01.003.001, 4K at 60 Hz without HDR. It may crash the game or the console, so save first.

**How to use**
1. Load the ELF, then turn on Frame Generation in the dashboard.
2. Start GTA VI. The very first time, close it and start it once more: the memory it needs is only set aside from the second launch on.
3. If the picture has problems, try MOTION 2x and Smooth 2x, or Classic Method.

**Good to know**
- The game still renders 30 FPS and reacts like 30 FPS. In heavy scenes it can drop below that, with or without generated frames.
- The scene behind see-through menus moves at 30 FPS.
- If the game or console crashes shortly after Frame Generation starts, the next launch goes without its newest parts. Just start GTA again.

Please do not report problems with this version to the original project. How it works: [research notes](https://github.com/TheDoctorTTV/ViceTuner-fg-dataonly/blob/fg-dataonly/FW14-DATA-ONLY-RESEARCH.md).
