# Aion-Version-Dll
Fixes and optional mods for the **64-bit** Aion game client (`bin64`), loaded via `version.dll`. For 32-bit (`bin32`), see the last supported version: [v2.0.2](https://github.com/beyond-aion/aion-version-dll/tree/v2.0.2#aion-version-dll) ([release](https://github.com/beyond-aion/aion-version-dll/releases/tag/v2.0.2)).

## Fixes
The DLL automatically applies fixes for the following problems:
<details>
<summary><b>Game crashes</b></summary>

- the game client no longer crashes on systems with 32 or more logical processors
- 5.x clients no longer crash with a XignCode error (disables XignCode)
- the client no longer crashes on Windows 11 24H2 and later
- the client no longer crashes now and then when another player comes into sight
- the client no longer crashes on systems whose video driver reserves a large part of the address space (AMD with DXVK)
</details>

<details>
<summary><b>Connection problems</b></summary>

- connections to unofficial game server IPs are no longer blocked with the message `No game server is available to the authorization server (6)`
</details>

<details>
<summary><b>Camera movement</b></summary>

- the camera no longer stutters or hangs when moving it via the mouse on Windows 10 (since version 1709) and 11
- camera movement is no longer blocked when using screen capture software such as Bandicam
- the camera follows the Windows "Enhance pointer precision" setting, as in the original client
- a turn interrupted by Alt+Tab no longer swings the camera on the way back, under wine too
</details>

<details>
<summary><b>Graphics issues</b></summary>

- no black flickering with the High Quality engine (Nvidia, and AMD with DXVK)
- graphics option sliders are no longer disabled at high resolutions
- no stretched picture or misplaced cursor at resolutions exceeding 2560 pixels wide or 1920 pixels high
- no blurred picture on screens scaled above 100 %
- no straight-edged cut-off light from lamps and fires that moves with the camera when using the High Quality engine
- no walls that go dark and back with a slight turn of the camera, as at the Gelkmaros fortress, when using the High Quality engine
- no straight seams in the sky that water and other shiny surfaces reflect
- no pale straight-edged slabs that come and go on the water of ponds lit from below, as in Cygnea, Kaldor and Enshar
- no shadows that go out for a frame and back while the camera turns, on some rocks and on the character standing on them, as at the bridge over the lava at Geroch Caldera
- the shadows of distant objects show up within seconds of arriving, as that of the bridge over the lava at Geroch Caldera, instead of only once the camera moves
- windows and other animations of the interface move with every frame on Windows instead of in steps 64 times a second
- shaders are compiled once and kept in `Shaders\Cache\vdll`, so after a crash the game no longer compiles them all again, which made the login screen and the first minutes of play stutter
- with DXVK, every client running at once has a shader cache of its own; DXVK gives one only to the first
- the frame rate is no longer capped at 60 (120 in 5.x clients); a `g_maxfps` in `system.cfg` still applies, unless DXVK has a frame rate limit of its own, which then takes over
</details>

<details>
<summary><b>Language</b></summary>

- any language runs with any country code (for example `-lang:rus` with `-cc:1`) instead of stopping with `This program is unavailable in your country` or falling back to the country's default language; the language needs its folder or `.pak` in `L10N`
</details>

<details>
<summary><b>Names</b></summary>

- on a server with a country code above 7, names may be as long as in the regions with long names: characters 2-16 letters (25 with a Fast Track server suffix), legions 3-32; codes 0-7 keep their rules
</details>

<details>
<summary><b>Pet decoration</b></summary>

- 4.8 clients now show the decoration that was chosen when adopting the pet
</details>

<details>
<summary><b>Text files</b></summary>

- XML and HTML files of the game data in UTF-8 no longer show garbled letters
</details>

<details>
<summary><b>PrintScreen</b></summary>

- the `Print Screen` key no longer opens the Snipping Tool over the game's own screenshot, and puts that screenshot on the clipboard
- the clipboard gets its raw pixels, and with `[Screenshot] Clipboard` the saved file as a copied file beside them, so that chats send the JPEG as written; 0 turns the clipboard off
- taking a screenshot no longer freezes the game: the picture is encoded and written in the background
</details>

<details>
<summary><b>Chat</b></summary>

- `[color:…]` tags in 4.6 clients are no longer truncated
- `Chat.log` is written in UTF-8 with milliseconds, without question marks for letters outside the keyboard layout or lines cut at 255 bytes
</details>

## Performance
Loads [DXVK](https://github.com/doitsujin/dxvk) if present, which can improve performance and frame times.

With DXVK loaded, the game disables the Fullscreen option and starts in Window Full Screen if it would otherwise start in Fullscreen.

## Client mods
Optional additions, all off by default; `mods.ini` describes the settings of each:
- **Chat time:** message times in the chat window, as in 5.x clients.
- **Ping overlay:** the round trip time to the game server in the top left corner, below the DXVK frame rate; drag it with the left mouse button.
- **Anti AFK:** no disconnect after 60 minutes without input, nor 26 hours after logging in.
- **Macros:** more macros than the client allows (the game server must support them too).
- **Buffs:** up to 64 buffs and debuffs each, in a configurable layout.
- **Stats:** attack, casting and movement speed in the character window with all their decimals (up to three).
- **Quest targets:** quest icons before the names of the monsters a quest step needs, as in 5.x clients; on 4.6, gatherable objects also glow green as in later clients.
- **Move reports:** the client reports your path to the game server within 0.5 m instead of cutting corners by a meter or two, so range and line of sight checks match what you see, and others see you start running 0.2 m behind instead of up to 1.5 m. Running straight sends no more packets.
- **No slope bounce:** a hard landing on a slope too steep to stand on stops the character instead of bouncing him off it as far as the frame rate decided, which the game server then corrected.
- **Others' position:** shows other characters where the server has them: at their reported position once they lag a quarter of a second behind, at their stop point when they stop, and led by your ping while they run. It changes only what you see.
- **Multi client:** more than two clients at once.
- **Skip agreement:** skips the user agreement on login.
- **Quick destroy:** a yes-or-no question instead of typing a word for the items that ask for one before they are destroyed.
- **Quickbar:** a piece of equipment dropped on the quickbar stays that very one when you carry several of the same kind, also after logging in again.
- **Faster loading (`LoadingMode`):** faster start and exit; 4.x clients also keep the large tables (items, skills, NPCs) as dumps in `Data/Dump` (about 200 MB), as 5.x clients do. `LoadingMode=2` also skips the logo and the picture after quitting.
- **Mimalloc:** [mimalloc](https://github.com/microsoft/mimalloc) in place of the game's memory allocators: faster loading and can improve performance overall, for 600 MB to 1 GB more memory.
- **Fast XML:** reads the game's XML files with [pugixml](https://pugixml.org) instead of the game's expat; loading them on a map change takes a third less time, with the same contents.
- **Animation level of detail:** characters beyond a set distance from yours are animated every second frame, those twice as far every fourth, those off the screen or far from the camera every eighth; your own character and those near it always every frame. Crowds cost noticeably less.
- **UI texture cache** — Set `CacheUI=1` under `[Performance]` to reuse skill, item and pet icons and other UI textures when the game requests them again. This can reduce stutter when switching skill bars, especially with high-resolution icons. The cache keeps up to 1536 entries in memory until the game exits. Caching can increase video memory use. Once the cache is full, the game loads new textures normally.
- **UI scale (5.x):** fixes for the scaling of the interface at high resolutions.
- **Plain system.cfg:** `system.cfg` in plain text, so it can be edited; a client without the mod ignores the settings of such a file.
- **DXVK switch:** `[Graphics] DXVK=0` uses the Direct3D 9 of Windows even with a DXVK `d3d9.dll` next to the client, to compare the two without moving files.

The mods find their places in the client by content rather than by fixed addresses, so they work with different client versions (3.9, 4.6, 4.8, 5.6 and 5.8 have been verified). A fix or mod that finds nothing to change simply stays off, which `version.log` next to `version.dll` shows with `[Logging] Enabled=1`, together with any problems in `mods.ini`. When the client crashes, `version.log` also gets the crash: where it happened, the registers and the calls that led there.

## Checking a client without starting it
`modcheck.exe`, built from the same sources, tells what the fixes and mods find in a client from images of its modules:
1. Start the client once with only `[Logging] Enabled=1` and `[Debug] DumpModules=1` in `mods.ini` (every mod off). `version.dll` writes the images of `aion.bin`, `Game.dll`, `CrySystem.dll`, `CryFont.dll`, `XRenderD3D9.dll`, `CryMovie.dll`, `CrySoundSystem.dll`, `Cry3DEngine.dll`, `CryAnimation.dll` and `CryPhysics.dll` to `dumps\` next to it, as they are once each module unpacked itself and before anything changes them.
2. Run `modcheck <dumps folder>` with the `mods.ini` to check next to `modcheck.exe`. It installs everything as a dry run against the images, without changing anything, and writes `version.log` with the same summary as a start of the client, apart from what waits for its window or device. The exit code is nonzero if an image it needs is missing or could not be mapped.

`tests/modcheck46.txt`, `modcheck48.txt`, `modcheck49.txt`, `modcheck56.txt` and `modcheck58.txt` hold the summaries for 4.6, 4.8, 4.9, 5.6 and 5.8 with every mod on; a change to a search that finds another place shows as a change of its line there.

The other keys of `[Debug]` measure the client and write to `version.log` as well: `Profile` samples the start, `ProfileWorld` the frame in the world, with call stacks, and `FrameStat` writes the frame times; `mods.ini` describes them.

## Building
This project depends on [MS Detours](https://github.com/Microsoft/Detours), [libdeflate](https://github.com/ebiggers/libdeflate), [mimalloc](https://github.com/microsoft/mimalloc) and [pugixml](https://pugixml.org), which [vcpkg](https://vcpkg.io) fetches and builds as static libraries on the first build, as listed in `vcpkg.json`. Visual Studio 2026 includes vcpkg, so the project builds straight away; another vcpkg is used when `VCPKG_ROOT` points to it. The build copies `mods.ini` next to `version.dll`. The triplet in `triplets` builds mimalloc with `MI_USE_RTLGENRANDOM`, as its default seed, `BCryptGenRandom`, hangs the client on Windows 7.

Pushing a version tag (`v*`) builds the project on GitHub and attaches `version-dll.zip` and `version.pdb` to the release of that name.

## Installation
1. Copy `version.dll` to the `bin64` folder within the game root directory.
2. **Optional:** If you want to enable any mods, copy `mods.ini` to the `bin64` folder and edit the file.
3. **Optional:** If you want to use DXVK, copy `d3d9.dll` (x64) from the [latest DXVK release](https://github.com/doitsujin/dxvk/releases) to the same folder and make sure you're using the latest graphics driver. If your graphics card is incompatible because it is too old, you can try the [latest DXVK-Sarek release](https://github.com/pythonlover02/DXVK-Sarek/releases/latest) instead.  
DXVK can be tweaked via an optional config file. See below for recommended settings.

## ⚙️ Recommended DXVK Configuration (optional)
Create a file named `dxvk.conf` in the **game root directory** (NOT `bin64`). The options below are checked against DXVK 3.2.
```ini
# Enable FPS counter (different from the one the game client provides)
# dxvk.hud = fps

# Allow exclusive full-screen mode (set to False if you encounter problems such as a missing cursor)
dxvk.allowFse = True

# Quality
d3d9.samplerAnisotropy = 16

# Compatibility / shader fixes
d3d9.forceSamplerTypeSpecConstants = True

# Create the Vulkan surface on the first frame (helps if the window stays black)
d3d9.deferSurfaceCreation = True

# Turn on only if single frames take 30-40 ms near certain animated models. The client's animation code reads their vertex
# buffers back on the CPU, which on some systems is very slow from the uncached memory DXVK puts them in. It does not make
# frames shorter otherwise, and made them slightly longer in a crowd of 300 monsters
# d3d9.cachedWriteOnlyBuffers = True
```
You can check the DXVK documentation for more info about all possible config values.

## License
Copyright (c) 2024-2026 Beyond Aion and contributors

GPL-3.0 with an additional permission to combine the DLL with the Aion game client and to distribute both together, see [LICENSE](LICENSE) and the permission below. Parts by others keep their own notices, listed in [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt). Releases up to v2.0.2 were published under the MIT License.

> Additional permission under GNU GPL version 3 section 7: if you modify this Program, or any covered work, by linking or combining it with the Aion game client (any version, original or modified), the licensors of this Program grant you additional permission to convey the resulting work. The Corresponding Source for such a combination need not include the source code of the game client, but must include that of this Program and of your changes to it.
