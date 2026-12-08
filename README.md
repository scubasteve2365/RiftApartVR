# Rift Apart VR: Ratchet & Clank: Rift Apart in VR

True stereo VR for Ratchet & Clank: Rift Apart. By default the mod runs Clank's Space & Frame Warp, Depth Based, which draws one eye each frame and rebuilds the other for speed. Set it to Off in the menu and both eyes are drawn from the same game tick. For more speed, Clank's Space & Frame Warp draws one eye per frame and rebuilds the other. You play in third person with a gamepad, in a solid 3D world that stays level around you; there are no motion controls. DLSS works in both eyes.

**Download:** see [Releases](../../releases).

**Support:** Rift Apart VR is free. If you enjoy it, you can [buy me a coffee](https://buymeacoffee.com/scubasteve2365).

## What you need

- The Steam version of Ratchet & Clank: Rift Apart (game version 3.630.1.0)
- A PC VR headset with a 64-bit OpenXR runtime. Two have been tested:
  - SteamVR, set as your OpenXR runtime (SteamVR settings, OpenXR)
  - Virtual Desktop's VDXR, for headsets like the Meta Quest 3
- A gamepad. Xbox style pads are tested. PS5 DualSense support is added but untested: see [Good to know](#good-to-know)
- For DLSS in both eyes, an NVIDIA RTX card. With another upscaler chosen in the game, the eyes draw at full size

## Install

1. Unzip the release anywhere. Keep `Install Rift Apart VR.bat`, `winhttp.dll`, `openxr_loader.dll` and the `ofxr` folder together.
2. Double click `Install Rift Apart VR.bat` and type 1. It finds the game through Steam. If Microsoft's Visual C++ runtime is missing, it offers to download it from Microsoft; only frame generation's DLSS-G type needs it.
3. Start SteamVR or connect Virtual Desktop, then start the game from Steam. VR starts by itself.
4. Set the game's own graphics settings as in [Game settings](#game-settings). Texture Quality matters most.

To uninstall, run the same bat file and type 2. Your earlier `winhttp.dll`, if another mod had one, is put back. If the bat cannot find the game, run it from a command prompt with the game folder in double quotes after its name.

The mod is not signed, so Windows may warn you about the bat file. It is plain text, so you can read it first. Windows Smart App Control can block unsigned mod DLLs. If it is on and the game stays flat, that is the likely cause.

## Settings

Click and hold both thumbsticks for half a second to open the menu in the headset. The game does not see your gamepad while it is open. Every change is saved straight away and takes effect at once, unless it says next launch. The bottom of the menu explains the setting you are on.

No gamepad at hand? Press **Insert** on the keyboard to open and close the menu (`MenuKey` in `RiftApartVR.ini` picks another key, as a Windows virtual key code). Arrow keys choose and change, Enter selects, Page Up and Page Down (or Q and E) switch section, Esc or Insert closes. While the menu is open the game does not see your key presses.

| Control | In the menu |
|---|---|
| LB / RB or LT / RT | Change section |
| D-pad up / down | Choose a setting |
| D-pad left / right, or A | Change it |
| B, or both thumbsticks | Close |

### General

<img src="docs/images/menu-general.png" alt="The General section of the mod menu" width="70%">

| Setting | What it does |
|---|---|
| Recenter view | Makes the way you face now the front. SteamVR's or Virtual Desktop's own recenter does the same |
| World scale | How big the world feels. Higher makes it a miniature around you. 300% is the default |
| Decoupled pitch | On keeps the world level and only turns you with the camera. Off lets the camera's up and down tilt move the world too. Auto stays level, except on gravity walls where it follows the camera. Auto is the default |
| HUD distance | How far away the HUD panel sits. It grows with distance, so it keeps its size to your eye |
| Skip the launcher window | Goes straight past the game's launcher window. Next launch |

### Performance

<img src="docs/images/menu-performance.png" alt="The Performance section of the mod menu" width="70%">

| Setting | What it does |
|---|---|
| Clank's Space & Frame Warp | Depth Based is the default. Off draws both eyes every frame. Depth Based draws one eye each frame and rebuilds the other from its own last picture, moved with the game's depth and motion, for a big speed-up; moving things such as Ratchet come from the eye drawn that frame, and DLSS is given corrected motion so they do not trail. Needs DLSS |
| Optimize game graphics for frame rate | Press A to set the game's own graphics for VR (the list is under [Game settings](#game-settings)). Most apply right away; ray tracing, the game's frame generation, textures and shadows change when you restart the game, and the row says so |
| Frame generation | Off, 2X or 3X. Adds made-up frames between real ones for smoother motion, using OFXR-BRIDGE in the `ofxr` folder. Costs some latency. Off by default. Turning it on from Off needs a restart of the game, since OFXR can only load at start. Switching between 2X and 3X, and Off, work at once; after Off, a restart frees the small cost of OFXR sitting idle |
| Frame generation type | Optical flow tracks motion in the picture itself, works on any card and is the usual choice. DLSS-G is NVIDIA's frame generation, for RTX 40 and 50 cards; it costs more. Hybrid is optical flow helped by the game's own motion vectors, and takes effect at the next launch. DLSS-G and Hybrid need DLSS chosen in the game |
| Optical flow quality | Fast, Medium or Slow. Slow tracks motion best and costs the most |
| Optical flow detail | 25 to 100%. The resolution motion is tracked at |

Frame generation and Clank's Space & Frame Warp cannot be used together. Whichever one is blocked is greyed out, and the menu says why.

### Options

<img src="docs/images/menu-options.png" alt="The Options section of the mod menu" width="70%">

| Setting | What it does |
|---|---|
| Picture | How the HUD, menus and title screens reach your headset. Auto uses Steady on Virtual Desktop and Panel on everything else; the tooltip shows what was detected and what is in use. Steady draws them into each eye, for runtimes that stretch panels when you turn your head. Panel sends them as separate panels |
| Vendor screen up close | When the game zooms onto a shop screen, it fills your view. Off leaves it in the world |
| Aim dot | A small ring in the world where your shots go: Off, While aiming, or Always |
| Cutscenes on a screen | Zoomed shots puts very zoomed in cutscene shots on a screen and the rest in 3D. All puts every cutscene on a screen. Never keeps them all in 3D |
| Heat Distortion Effect | The wavy heat shimmer the game puts over hot places such as lava. It bends the world as you look around, which is uncomfortable in VR. Off (the default) removes it from your view; On shows it as the game draws it |
| Menu sound | The menu's click: Off, Low, Medium or High |
| Lock focus | For keyboard and mouse. Off by default. Stops other programs and pop-ups from taking Windows focus away from the game, which can leave your keys going to another window and Ratchet running on his own. Alt+Tab and the Windows key still work. `LockFocus=1` in `RiftApartVR.ini` |
| Lock mouse | For keyboard and mouse. Off by default. Holds the mouse pointer at the middle of the game window while you play (in the game's own menus: anywhere in the window except the taskbar), so a click cannot land on the Windows taskbar or another window and take your keys away. The pointer is let go while the mod menu is open and when you Alt+Tab away. `LockMouse=1` in `RiftApartVR.ini` |
| Block Windows key | For keyboard and mouse. Off by default. Stops the Windows key and Ctrl+Esc from opening the Start menu while you play in VR, because the Start menu takes your keys away from the game. If the Start menu still opens, the mod closes it straight away. Alt+Tab still works. `BlockWinKey=1` in `RiftApartVR.ini` |

### Developer

<img src="docs/images/menu-developer.png" alt="The Developer section of the mod menu" width="70%">

| Setting | What it does |
|---|---|
| Snapshot in 2 seconds | Press A, and the mod saves pictures of what it is showing into `vrlab_snaps` in the game folder, for reporting a problem |
| Frame generation pacing | Framework or Director. Director can lower latency with frame generation but has frozen the game on one test PC. Every launch starts on Framework |
| Hand frames to SteamVR from | Render thread (default) or XR thread. A test that can help with frame generation |

## Game settings

The first time the mod runs it sets these for you, and **Optimize game graphics for frame rate** on the mod menu's Performance page sets them again:

- **Off:** ray-traced reflections, shadows and ambient occlusion, the game's own frame generation, ambient occlusion, screen space reflections, depth of field, bloom, vignette, chromatic aberration, lens flares, screen effects and screen shake. Film grain and motion blur at their lowest.
- **Low:** shadows, level of detail, traffic, hair and particle lighting.
- **Medium:** textures. Texture filtering 4x.

You can change them afterwards in the game's menus. Ray tracing and the game's frame generation make one eye flicker in VR, so keep those off.

The rest are yours to set in the game's own Graphics and Display menus. Names can differ slightly in your language.

| Game setting | Set to | Why |
|---|---|---|
| Upscale method | NVIDIA DLSS on RTX cards | DLSS works in both eyes and is the fastest way to a sharp picture. Clank's Space & Frame Warp Depth Based, DLSS-G and Hybrid need it |
| Upscale quality | Performance, or Balanced / Quality if you have headroom | Sets each eye's internal resolution |
| **Texture Quality** | **Medium or High, not Ultra** | Ultra makes the game load textures in and out as you move, which costs the CPU several milliseconds every frame in VR, even with plenty of video memory |
| Texture Filtering | 4x (the mod's choice) or 16x | Very cheap |
| Frame Generation (the game's own) | Off | The game's frame generation works on the flat picture, not the headset. Use the mod's instead |
| Ray-traced reflections, shadows and ambient occlusion | Off | Not supported in VR by this mod |
| Dynamic Resolution | Off | The headset sets resolution |
| NVIDIA Reflex | Off | Not needed; the headset paces the game |
| Screen Shake | Off, for comfort | A camera effect made for a flat screen |
| HDR | Off (the mod turns it off) | With HDR on, splash screens and menus are black in the headset. The mod tells the game HDR is off at start, and the game saves that |
| Shadows | To taste. Low or Medium if you need speed | Each eye is drawn in full, so these cost twice |
| VSync, display mode, window size | Anything | In VR the mod runs the game in a window sized to your monitor (2560x1440 or 1920x1080) with VSync off, and your headset sets the frame rate |

The settings above were used for testing on an RTX 5090 with a Pimax Dream Air at 72 Hz, with a steady 72 in busy areas.

## Performance tips

- **Texture Quality: Medium or High, not Ultra.** On an RTX 5090, Medium took the busiest areas from about 60 to a steady 72. See [Game settings](#game-settings).
- **SteamVR throttling:** in SteamVR settings, Video, Per-Application Video Settings, set this game's Throttling Behavior to Limit at your headset's refresh rate. On Auto, SteamVR can drop the game to half rate and keep it there.
- Render resolution follows your headset runtime's resolution setting (SteamVR's resolution, or Virtual Desktop's quality). If lowering it does not raise the frame rate, your CPU is the limit, not your graphics card.
- For more speed: leave Clank's Space & Frame Warp on Depth Based (the default), or use frame generation with Optical flow.

## Good to know

- Tested in real headsets on two setups: Pimax Dream Air through SteamVR, and Meta Quest 3 through Virtual Desktop's VDXR, with an RTX 5090. Other headsets and graphics cards should work through OpenXR but have not been tried. Reports are welcome.
- The launcher is skipped. Splash screens and menus show on a flat screen in front of you.
- In VR the game runs in a window sized to your monitor (2560x1440, or 1920x1080 on smaller screens; `FlatWindowHeight=1080` in `RiftApartVR.ini` picks one), and your monitor shows the left eye. The game is told VSync is off, so your headset sets the frame rate. Your saved game settings are not changed unless you save settings in the game's own menu while it runs.
- Clank's Space & Frame Warp, Depth Based: animated effects such as smoke, sparks and blinking signs show their previous frame in the rebuilt eye, so they can look slightly out of step between your eyes. `MotionFix=0` in `RiftApartVR.ini` turns off the corrected DLSS motion, for comparison.
- One scripted ride can hang the GPU when its zoomed in cutscene shots are drawn in 3D. Cutscenes on a screen is set to Zoomed shots by default, which avoids it.
- **PS5 DualSense:** support is added but untested. The mod reads the DualSense itself, so clicking both sticks opens the menu. If the DualSense gives you trouble, turn on Steam Input for the game (in Steam: right click the game, Properties, Controller, Enable Steam Input). Steam then shows it to the game as an Xbox controller, which works with the mod, but the game shows Xbox buttons and you lose the DualSense rumble and trigger effects.
- **HDR:** the mod turns the game's HDR off when it starts, because HDR makes splash screens and menus black in the headset. If you turn HDR back on in the game's menu while playing, menus go black again until you restart the game.
- **OpenXR Toolkit:** please turn it off while you play this mod (in its Companion app, or uninstall it). A player whose game dropped back to the desktop as VR started had it installed. Since 1.3.2 the mod switches OpenXR Toolkit off for this game only, but that fix is not fully tested. The mod also writes every OpenXR add-on it finds into its log.
- **Keyboard and mouse: keys stop working, Ratchet keeps running.** Another window took Windows focus (a click on the Windows taskbar where it covers the bottom of the game window, the Start menu after a Windows key press, a pop-up, a notification), so your keys go to that window while the game keeps running in the headset. Since 1.3.3 the mod lets go of any key the game still thinks is held as soon as the game is back in front, so Ratchet stops by himself. To stop it happening, turn on **Lock focus**, **Lock mouse** (since 1.3.4 it keeps the pointer off the taskbar) and, if you have a keypad or macro keys that can send the Windows key, **Block Windows key** on the mod menu's Options page. The log has a `FOCUS` line naming the program that took focus and a `KEYS released` line for keys the mod let go.
- If something goes wrong, the log is `RiftApartVR.log` in the game folder, with earlier ones in `vrlab_logs`. Please attach it to an issue.

## Support

Rift Apart VR is free. If you enjoy it and want to support more VR mods, you can
[buy me a coffee](https://buymeacoffee.com/scubasteve2365). Thank you!

## Building from source

You need Visual Studio's C++ tools with CMake, and the Khronos [OpenXR loader](https://github.com/KhronosGroup/OpenXR-SDK-Source/releases) for Windows.

```
cmake -S . -B ..\build\cmake -A x64 -DOPENXR_DIR=<OpenXR loader folder>
cmake --build ..\build\cmake --config Release
```

`winhttp.dll` and `openxr_loader.dll` land in `..\build`. The `ofxr` folder is built separately from OFXR-BRIDGE's source; see `ofxr\SOURCE.txt` in the release.

## Credits

Built with [MinHook](https://github.com/TsudaKageyu/minhook) (BSD 2-Clause) and the Khronos [OpenXR loader](https://github.com/KhronosGroup/OpenXR-SDK-Source) (Apache-2.0). Frame generation is [OFXR-BRIDGE](https://github.com/tig3rmast3r/OFXR-Bridge) by tig3rmast3r and contributors (GPL-3.0), shipped as a separate program in the `ofxr` folder with its licence, source commit and our small patch. DLSS comes from the game's own files.

Rift Apart VR is MIT licensed, by scubasteve2365. This is a fan mod, not made or approved by Insomniac Games, Nixxes or Sony Interactive Entertainment. It contains no game files.
