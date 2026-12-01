# Battlefield: Bad Company, recompiled for Windows (ReXGlue)

The Xbox 360 title *Battlefield: Bad Company* (title id `454107F9`) recompiled into native Windows
C++ by [ReXGlue](https://github.com/rexglue/rexglue-sdk) and run on D3D12. This folder is the
**project**: the codegen configuration, the CMake build, the hand-written host code the title needs,
and the scripts used to build and to play it in a scripted way.

Based on EU Gold Edition, not tested with other versions. 
SHA256 of default.xex 80171DF24ED3CC602AFD360C955FE9C96BE9EBD9F3B97581498AD18E9B357F4F

Proven state, so you know what you are building: a human player has completed the full single-player
campaign with a build made from this project (on SDK 0.10 and on 0.11). On the current SDK (0.12) the
same project reaches and plays a level (`sp_01_greenacres`) at the title's own 30 fps; the campaign
has not been re-run end-to-end on 0.12. Split-screen, multiplayer and the DLC have not been tested.

---

## 1. What you have to provide

| What | Where you put it | Notes |
|---|---|---|
| **The game files** | `extracted/` next to this README | Your own copy, not distributed (EA / Microsoft copyrighted): `default.xex` (13 MB) plus the content tree (`dist/`, `Output/`) — about 6.8 GB, 358 files. The project reads it read-only and never writes into it. |
| **The ReXGlue SDK, Windows x64, v0.12.0** | `refs/rexglue-sdk/win-amd64/` | Third-party download, not included. It must land so that `refs/rexglue-sdk/win-amd64/lib/cmake/rexglue/rexglueConfig.cmake` exists. `tools/build.ps1` prints the `sdk_root` and `sdk_version` it picked; if your copy lives elsewhere under `refs/` it will find it and say so. The version the project insists on is in `project/bfbc/CMakeLists.txt`: `find_package(rexglue 0.12.0 REQUIRED CONFIG)`. |

The game root is referenced from `project/bfbc/bfbc_manifest.toml` as a path relative to that file
(`game_root = "../../extracted"`, `file_path = "../../extracted/default.xex"`), so the layout above is
the one that works without editing anything.

## 2. Tools needed

On Windows 10/11 x64:

- **Visual Studio 2022** (Community is enough) with the *Desktop development with C++* workload. It
  supplies CMake, Ninja, the Windows SDK and the LLVM/Clang toolchain that the generated code is
  compiled with. What this project was built with is recorded in `VERSIONS.txt`, read from the
  installed files: VS 2022 Community, `clang` / `clang++` 19.1.5 from `VC\Tools\Llvm\x64\bin`,
  MSVC tool directory 14.44.35207, CMake 3.31.6-msvc6 and Ninja from the VS CMake extension. The
  generated C++ is C++23 (`set(CMAKE_CXX_STANDARD 23)`), and `CMakePresets.json` asks for
  `clang` / `clang++`, so those have to be on `PATH` — `tools/vs-env.ps1` puts the copies inside the
  Visual Studio installation there during a build, so you do not install LLVM separately.
- **PowerShell 7** (`pwsh`). The scripts are also written to run under Windows PowerShell 5.1.
- **A gamepad** for playing it: the title talks XInput, so an XInput-compatible pad (Xbox 360/One/Series,
  or anything behind SDL) is the only input device that does anything. Keyboard and mouse do nothing.

You do **not** need a decompiler, Python, or a game-development engine. You do not need the game's
source. Nothing is downloaded at build time except what the SDK's CMake package brings with it.

## 3. Build

From this folder:

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1 -Jobs 8
```

What that does, in order, and what you will see:

1. Puts the Visual Studio toolchain on `PATH` (`tools/vs-env.ps1`) and prints `sdk_root:` and
   `sdk_version:`.
2. Configures with the CMake preset **`win-amd64-release`** (the only configuration this project uses;
   the build directory is `project/bfbc/out/build/win-amd64-release/`).
3. Builds the `bfbc_codegen` step provided by the SDK: `rexglue codegen` reads
   `project/bfbc/bfbc_manifest.toml` plus the two config files it includes
   (`config/bfbc_overrides.toml`, `config/bfbc_stub_sweep.toml`) and writes
   **`project/bfbc/generated/`** — about 370 C++ files, ~190 MB, 21–25 s. That tree is *generated*,
   deliberately not in this folder, and it is why `generated/` appears after your first build.
4. Compiles and links `bfbc.exe` (~44 MB), stages the runtime module DLLs (about 20, including
   `rexgpu-xenos-d3d12.dll`) next to it, builds `xinput1_4.dll` (the input-replay shim, into
   `out/build/win-amd64-release/input_shim/`, on purpose *not* next to the exe), and copies
   `config/bfbc.toml` next to the executable as `bfbc.toml`.
5. Clears the "mark of the web" on downloaded binaries so nothing interrupts the first launch.

Read the printed `configure exit=` and `build exit=` lines rather than the stream: CMake, Ninja and
Clang write progress and warnings to stderr. Full logs go to `project/bfbc/out/logs/`. A clean build
takes minutes (it took 853 s on one machine, 186 s on another with a warm compiler cache); the
codegen step alone is about 25 s. `tools/build.ps1 -ConfigureOnly` re-runs only the configure step.

If you change the SDK version, codegen regenerates the whole `generated/` tree (the manifest records
`sdk_version`), which means a full recompile: that is expected, not a bug.

## 4. Run

```powershell
# the way a player runs it: no arguments at all - double-click it in Explorer, or from a shell:
cmd /c start "" "project\bfbc\out\build\win-amd64-release\bfbc.exe"

# or let the helper start it, watch it for a while and show you the log
. tools\run.ps1 -Seconds 60
```

The runtime reads `<exe_dir>/bfbc.toml` before it opens a window: windowed 1280x720, D3D12 with
readback resolve on, 16x anisotropic filtering, 4x MSAA. Game/user/cache roots are derived from the
executable's location, which is what makes a no-argument launch work — do not put `title.game_root`,
`app.user_root` or `app.cache_root` in that file; they are resolved before the file is read, and the
run fails with `title.game_root was not provided`.

Or drive it from a script, with recorded gamepad input, and a written-out session file:

```powershell
& tools\playtest.ps1 -Script project\bfbc\input_sessions\spam_a.session.txt -Seconds 300 -Tag first_run
```

It refuses to start while the game is already running, prints the arguments it used **and** the cache
root with the number of pipeline descriptions in it, and leaves the log in
`project/bfbc/out/build/win-amd64-release/logs/bfbc_<n>.log`. `-FreshCache` gives that run its own
empty cache under `out/test-cache/` instead of the one the player uses.

## 5. What a first run looks like, so you do not mistake it for a failure

- The window stays black and the log goes quiet for a while. That is the host, not the title.
- With an **empty** shader/pipeline cache the title reaches its first level in about 40 s.
- Once you have played, the runtime keeps what it compiled in `cache/shaders/shareable/`
  (`454107F9.xsh` = host shader binaries, `454107F9.rtv.d3d12.xpso` = pipeline descriptions,
  72 bytes each: `(size - 12) / 72` is how many are stored). **Every later start re-creates those
  pipelines before the title executes a single instruction**, on the GPU command-processor thread —
  so a long silent window at startup is that replay, not a hang and not shader compilation. Two log
  lines separate the two costs, and both are printed at info level:
  `Translated 5417 shaders from the storage in 243 ms` (cheap, 0.2 s) and
  `Created 6801 graphics pipelines (not including reading the descriptions) from the storage in 20703 ms`
  (this is the wall: 20–25 s here, and it has been minutes; the same pass measured 175 s and 184 s on
  0.10 and 0.11). Do not "fix" slow starts by deleting the cache; the replay is what `store_shaders`
  exists for. If it ever becomes unbearable, the surgical step is to move the `.xpso` aside and keep
  the `.xsh`.
- Exit codes when you stop it: `0xFFFFFFFF` is a clean stop, `0x80000003` is the title's own
  deliberate trap, `0xC0000005` is a guest fault that our fault reporter logs first, and
  `0xC0000374` is host heap corruption, which prints nothing.
- Logs: the interesting lines are `info`/`warn`. The log directory accumulates one file per run;
  `tools/log_compare.ps1 project/.../logs/bfbc_1.log,project/.../logs/bfbc_2.log` profiles two runs
  side by side (milestones, error lines, frame pacing) — set `$env:BFBC_FPS = '1'` first if you want
  the frame rows.

## 6. Why the files in `project/bfbc/src/` exist, and the one rule about `generated/`

The recompiler produces the title's own code. This title still needs host-side help, and that is what
`src/` is:

- `bfbc_compat_hooks.cpp` — the call thunks the title imports but the runtime does not implement, plus
  the pad/rumble behaviour the title expects, a pump-interval workaround and a couple of counters.
- `bfbc_fault_report.cpp` — turns an access violation exactly one page past the guest stack into a
  readable log line instead of a crash (the title probes its own stack limit).
- `bfbc_app.h`, `main.cpp`, `bfbc_log.h` — entry point and logging glue.
- `input_shim/xinput_shim.cpp`, `xinput1_4.def` — a stand-in XInput DLL that serves a recorded
  session, so a play session can be replayed as a regression test.

**Never hand-edit anything under `project/bfbc/generated/`** — codegen rewrites it. A fix belongs in
`src/`, in the codegen config (`config/bfbc_overrides.toml` for named functions and entries,
`config/bfbc_stub_sweep.toml` for the 1,022 indirect branch targets the analysis had not registered), or in
`bfbc_manifest.toml`.

That list of stubbed call sites is the one file in this set **without its comments**. In the project each
entry carries, above it, the run in which `Call to invalid or unregistered function at guest address 0x…`
was first reported and what the title was doing at the time — evidence for whoever maintains it, and about
half the file's bytes (56,570 B annotated, 26,075 B without comments). The 1,022 entries themselves are
unchanged, and the two forms are interchangeable: codegen over the annotated file, then over the
comment-free one, reports `0 written, 368 unchanged` — the same generated tree either way. The file is
written by `tools/stub_sweep.ps1`, which is shipped with this set so the annotated version can be
regenerated rather than reconstructed.

## 7. What is deliberately not in this folder

| Path | Size here | Why |
|---|---|---|
| `extracted/` | 6.8 GB, 358 files | copyrighted game content — yours |
| `refs/rexglue-sdk/`, `refs/rexglue-src/` | 4.5 GB | the third-party SDK and its source checkout, downloads |
| `project/bfbc/generated/` | 190 MB, 371 files | produced by `rexglue codegen` from the files in this folder |
| `out/`, `project/bfbc/out/` | 3 GB | build output, the shader/pipeline cache, 300+ game logs, test caches |
| `project/bfbc/backup_*/` | ~200 MB | save points of the working tree, each with its own `RESTORE.md` |
| `project/bfbc/codegen_*.{txt,log}`, `probe_*.toml` | tiny | leftovers of experiments |

A `.gitignore` covering those is included. `FILES.sha256` lists every file in this set with its size
and hash, and `VERSIONS.txt` records the exact toolchain and SDK version the set was made with —
a recompile is version-sensitive, because the codegen config names guest addresses that move with the
analyser.

## 8. Troubleshooting in the order it bites

1. `no refs/rexglue-sdk/win-amd64 and no refs/**/lib/cmake/rexglue/rexglueConfig.cmake` — the SDK is
   not where the script looks (section 1).
2. `find_package` fails on the version — your SDK is not the one `CMakeLists.txt` asks for. Build
   against a matching SDK rather than lowering the project's requirement.
3. `Failed: Failed to load manifest` from the build — run
   `& "<sdk>\bin\rexglue.exe" codegen project\bfbc\bfbc_manifest.toml` to get the real message.
4. `A parameter cannot be found...` or a run that exits at once from `tools/playtest.ps1` — the option
   names are scoped (`--gpu.d3d12.readback_resolve`, `--no-gpu.d3d12.readback_resolve`,
   `--title.game_root <path>`); a name that is not a setting stops startup instead of being ignored.
5. Nothing on screen and no log activity for minutes — read section 5 before suspecting the build.
6. A picture that is far too dark — `readback_resolve` must stay on; it is a compatibility feature for
   titles that copy the resolved back buffer, and this title is one of them.
