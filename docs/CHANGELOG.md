# Changelog

## 0.4.0 (December 2026)

On the Frame:

- The picture no longer doubles when you move your head. Every refresh is shown from where your head is. It needs **Reprojection** in the **VR** tab on **Full**, the default. You may want **Anti-aliasing** on **SMAA** too.
- The game goes back to 60 FPS after a slow moment instead of staying at 30.

VR:

- **Fade Distance**, under **Table Edge**: how far out the world fades to black, 25% to 120%.
- **Surroundings**: **Low Quality** and **Full** can show more of the island, as far as the game can draw at full speed.
- **Table Edge**, **Fade** is round and ends the world evenly on every side.
- No glow and no dark stripes past the drawn world with **Surroundings** on.
- Menus, hearts and text stay sharp when the eye resolution drops.
- The menus scroll a row at a time.

PC VR:

- **In-between Frames** and **SMAA** are on by default. If you used an older version, turn them on in the **VR** tab.
- No more stop with "out of memory for uploads" on PCs with little memory.
- No dark line round Slime Eye's shadow.

Fixes from upstream [LAS Recomp](https://github.com/peiikai/LASRecomp), ported over. They're Peiikai's work.

- BowWow's teeth and eyes and the light in Moriblin Cave no longer go missing.
- A lightning scorch stays on the ground when Link stands on it.
- With the D-pad set to **Items**, the rupee count, the Seashell Sensor and the Ocarina's song are in the right place.
- Randomizer: with **Shopsanity**, the shop sells arrows and bombs again.
- **Import saves** can't mix two saves when it's cut off halfway, and the newest backup is never the one removed.
- **Output** 5.1 plays in 5.1 on Linux, and is no longer too quiet on stereo.
- Questions in the menus open on **Cancel**. **Reset to vanilla** also resets **Remove tilt-shift blur** and **Weather**.
- Crash fixes: deleting the game files on the setup page, a keyboard key after the controller's left face button, and mods with broken text.

## 0.3.0 (December 2026)

Fixes and features from upstream [LAS Recomp](https://github.com/peiikai/LASRecomp) since 0.6, ported over. All of it is Peiikai's work.

- Grass edges on the Frame no longer show black specks.
- Eagle Tower's shadow is whole.
- With **In-between Frames** on, the picture no longer flickers or blurs after you talk to someone.
- More shaders are on the preparation list. The first start after the update prepares shaders again.
- In the menus, the left stick moves one row per push. Holding it waits a moment, then scrolls.
- **General** has a **HUD** row: **Centered** or **At edges**. It only matters with **Aspect ratio** set to **Unlocked**.
- Small fixes to the controls page, the D-pad items and the start screen's **Back**.
- **New Seed** works on the Frame. The app makes seeds itself now. Seeds made by older versions still load.
- Randomizer fixes: door jumps, room shuffle railings and water doors, rooster checks, arrow refills, Richard's villa, and a spoiler log crash.
- **Settings**, **System** has **Export saves** and **Import saves**. In VR, Export writes a zip to the data folder's `exports/`, and Import takes the newest zip there and asks first. The saves it replaces are backed up.
- In the flat window (`--flat`), the game tries 60 FPS again when only the GPU's time held it at 30, and nothing is drawn while the window is minimised.
- PC VR: a crash fix on Linux, and no white dots along edges on AMD RDNA 4 cards.
- Every package has the third-party license notices (`THIRD-PARTY-NOTICES.txt`), the Frame archive too.

## 0.1.1 (November 2026)

- Runs on every SteamOS build the Steam Frame ships (Stable, Beta and Preview). SDL3 and the video libraries are packed with it instead of taken from the system, and it is built for the oldest C library in use.

## 0.1.0 (November 2026)

First pre-release. Link's Awakening as a VR tabletop diorama, running natively on the Steam Frame. Based on peiikai's LAS Recomp.

### Features

- Native Linux Arm64 build in SteamVR. No emulator, Proton or PC.
- The game code is built on the Frame from your own game files.
- The island sits on a table in front of you. Link is about 10 cm tall.
- The table holds still in rooms and follows Link outdoors.
- Set **Height**, **Distance**, **Size** and **Tilt** on the **VR** tab or with the controllers. Hold both stick clicks for 2 seconds to reset everything.
- The Frame controllers work as a Switch Pro Controller, by button position, with rumble.
- Hearts, text and menus show on a floating panel.
- Install with Frametanium, FrameDrop or `install.sh`. It adds **AwakeningFrame** to your library with art.

### Performance

- 120 Hz with the game at 60 FPS. 90 Hz at 30 FPS is the lighter choice.
- Houses and dungeons hold 60 FPS.
- The busy overworld can drop to 30 FPS.
- Dynamic resolution and eye-tracked foveation (High) are on by default.
- The first install builds the game code in about 10 to 15 minutes. The first start also prepares shaders.
- It uses about 3.5 GB of memory.

### Known issues

- Fast head turns can show a double image.
- Fast-moving objects can look doubled, because the game runs at 60 FPS on a 120 Hz display.
- The **Fade** and **Passthrough** table edges can flicker.
- **Surroundings** is experimental and flickers. **Full** runs at about 30 FPS outdoors, and **Low Quality** costs as much as **Full**.
- Some spots show a black cut where the next area isn't drawn, such as the woods north of Mabe Village.
