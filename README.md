# android-win32-d3d9-host

A Win32 / Direct3D 9 compatibility host for Android ARM64, for PC games statically recompiled from 32-bit x86 to C.
The lifted game code calls Windows through it: kernel32, user32, gdi32, advapi32, ole32/COM, Winsock, DirectInput,
XInput, DirectSound (through OpenAL Soft), Direct3D 9 and D3DX (on OpenGL ES through MojoShader, or on Vulkan
through DXVK), crypt32, setupapi, imm32, the PE loader for the lifted images, structured exception handling, threads
and synchronisation. It names no game: each game supplies what the host has to know in its own repository.

It comes from phys-winner's Heroes V and The Void ports by way of their Unreal Tournament 3 port, and was made
game-independent in the [Batman: Arkham City Android port](https://github.com/Plastiquewind/BatmanArkhamCityRecomp),
which is its first user. GPL-3.0-or-later; see `LICENSE` and `THIRD_PARTY_NOTICES.md`.

## Layout

| Path | What |
| --- | --- |
| `host/` | The host in C, built into the game's native library together with the lifted code |
| `runtime/` | Headers of the lifted code's machine model (`recomp_types.h`): registers, guest memory, x87 window, call protocol |
| `tests/` | Host tests: C fixtures that include production sources, their runners, and Windows oracles that record what real Windows answers |
| `tools/` | Generators of host sources (`make_thunk_gates.py`, `generate_rt_check.py`, `build_postfx_shaders.py`) and `check_host_generic.py` |
| `template/` | A starting `port_game.h` and `game.c` for a new game |
| `reference/` | Vendored sources the host builds with (MojoShader, dlmalloc, FSR 1) and the Heroes V port's notices |
| `dependencies-host.json` | Hashes of the host as it was taken from the Heroes V port |

## Using it in a game repository

Add it as a git submodule at `ext/android-win32-d3d9-host`:

```powershell
git submodule add https://github.com/Plastiquewind/android-win32-d3d9-host.git ext/android-win32-d3d9-host
git submodule update --remote ext/android-win32-d3d9-host   # later: move the pin to the latest main, then commit it
```

Fixes made from a game are committed inside `ext/android-win32-d3d9-host` (switch it to `main` first; a submodule starts on a
detached HEAD) and pushed here before the game commits the new pin.

The game repository builds `host/*.c` with its own lifted code and its game layer, with `runtime/`, `host/` and the
game layer's folder on the include path. The game provides:

- **`port_game.h`** (start from `template/port_game.h`): the guest installation path, executable and arguments,
  default storage folder, log tag and file names, the Java package of its activity (`PORT_JNI`), the Steam app id,
  the guest thread stack size and the Turnip default. `host.h` includes it, so every host file sees it.
- **The definitions it declares** (start from `template/game.c`): extra system DLLs, DLL aliases, registry values,
  text lines to replace, and the hooks `port_game_frame`, `port_game_state` and `port_game_hidden_file`.
- **Generated tables**: `modules.inc` (the lifted images: name, file, base), `pe_tables.inc` (the images linked into
  the library), and `d3d_shipped_pairs` (shader pairs to prelink, may be empty). A 64-bit game gives
  `modules64.inc` instead: a `MODULE64` line per lifted image and a `MODULE64_FILE` line with its path below the
  game folder and the size and CRC-32 of the file that was lifted. The 64-bit loader reads each image from the
  player's installation, checks it against those and moves it to its private base in memory.
- **Native libraries** the host links against: DXVK with the port's bridge (`void_dxvk_*`), vkd3d-shader, OpenAL Soft.

Wraps of the game's own functions (`--wrap=sub_XXXXXXXX`) and replacements of lifted bodies belong to the game layer,
not here.

## Checks

```powershell
python tools/check_host_generic.py            # host/ names no game (comments aside)
python -m unittest tests.test_dinput_overflow tests.test_render_thread_cores
```

`check_host_generic.py` reads the game's `port_game.h` (by default the one of the repository that holds this one as
`ext/android-win32-d3d9-host`; `--game-header` or `PORT_GAME_ROOT` name another) and flags its string values, lifted function
names, wraps and game words in host code.

Most C fixtures in `tests/` link against a game's full build: run them from a game repository (its
`android-port-build's tools/build_host_test.py`), on a device over adb where they say so. Runners that need the game find it the same
way (`PORT_GAME_ROOT`, else two folders up). The `*_windows_oracle.py` scripts run on Windows and record the real
API's answers the host is checked against.
