# android-win32-d3d9-host: notes for agents

The Win32 / Direct3D 9 compatibility host that statically recompiled 32-bit Windows games run on, on Android ARM64.
Lifted code calls Windows through it: kernel32, user32/gdi32, advapi32, ole32/COM, Winsock, DirectInput, XInput,
DirectSound (on OpenAL Soft), Direct3D 9 and D3DX (on Vulkan through DXVK, or OpenGL ES through MojoShader), the PE
loader, SEH, threads and files. See `README.md` for the layout and what a game provides.

## How it is built and tested

Nothing builds here on its own: the game repository's build (`ext/android-port-build/tools/build_android.py`)
compiles `host/*.c` with the lifted code and the game layer, with `runtime/`, `host/` and the game layer's folder on
the include path. `port_game.h` from the game layer is included by `host.h` and is the only way host code learns
about the game.

```powershell
python tools/check_host_generic.py --word <game word> [--dir ../android-port-native-libs/dxvk]   # host/ names no game
python -m unittest tests.test_dinput_overflow tests.test_render_thread_cores
```

- C fixtures in `tests/` `#include` the production source they test and call shims through their descriptors
  (`void_shim_find`, `void_call_guest`); `tests/test_registry.c` is a model. Many link against a game's full build
  (`ext/android-port-build/tools/build_host_test.py`) and run on a device over adb (`PORT_TEST_ANDROID` is the
  serial; they use `/data/local/tmp`).
- `tests/*_windows_oracle.py` run on real Windows and record what the API answers; fixtures assert those answers.
  Oracles are read-only or clean up exactly what they create.
- Generated sources: `host/thunk_gates.inc` (`tools/make_thunk_gates.py`), `host/postfx_shaders.inc`
  (`tools/build_postfx_shaders.py`), `host/postfx_sgsr1.inc` (`tools/build_sgsr1_shader.py`);
regenerate instead of editing.

## Rules specific to the host

- **Windows is the specification.** A shim returns what Windows returns, sets the same last-error and fills the same
  structures; an oracle settles doubtful cases. Do not shape a shim around one game's expectations.
- **Game-specific facts go through the game layer**: paths, registry values, DLL aliases, hidden files, text
  replacements, hooks (`port_game_*`), wraps of lifted functions (`sub_XXXXXXXX`, `__wrap_`). `check_host_generic.py`
  fails on lifted function names, wraps, `port_game.h` string values and the given words in code (comments are
  ignored, but keep game names out of them too).
- **The host lock.** Lifted code runs without the machine lock; thunk gates take it around gated shims (`core.c`).
  Shims on the lock-free list must be thread-safe on their own. Never block while holding the host lock. Lock order
  is Direct3D, then host (`d3d9_dxvk.c`). Wakes must be targeted and cost nothing when nobody waits.
- **Guest CPU state** is per thread, in thread-pointer slot -2 (`runtime/recomp_types.h`); slot -1 is bionic's.
  Changes to `recomp_types.h` change every lifted function: look at the generated ARM code of a hot function before
  and after.
- **Memory order**: lifted plain loads and stores are not x86-ordered. Do not "fix" a game's lock-free code in the
  host; the game layer wraps the specific functions with fences.

## Rules for every change here

- **Name no game and no port.** This repository is shared by every port built on it. Code, comments, tests,
  examples and docs say "the game"; everything about a particular game lives in that game's repository. The only
  exceptions are the existing credits in `README.md` and `THIRD_PARTY_NOTICES.md`. Before committing, search the diff
  for the names of the games you know about.
- **It lives inside game repositories.** Game repositories hold this one as a git submodule at `ext/android-win32-d3d9-host`, and its
  tools find the game repository two folders up or at `PORT_GAME_ROOT`. Test a change from a game repository that
  holds it (the android-port-template, or a real port), and keep game-repository changes out of the same commit: commit
  inside the submodule, then the game commits the new pin separately.
- **Publishing is the maintainer's call.** Commit locally; pushing to the shared repository, tags and releases happen
  only on request.
- Write documentation in plain English prose.

The architecture and pitfalls shared by every port, and agent skills for the whole workflow, are in
[android-port-devkit](https://github.com/Plastiquewind/android-port-devkit).
