---
name: architecture
description: Architecture of the tbcomp compressor plugin - source layers, signal flow, threading rules, names in C++ code, and where to make a change. Use before writing or changing any C++ code (core, CLAP or AUv2 wrapper, tests), the parameters, or the build, and when asked how the plugin works.
---

# Architecture of tbcomp

tbcomp is a stereo compressor for macOS, built as a CLAP plugin and an AUv2
plugin. The gain control is the Tisserand-Berviller AGC loop with a threshold, a
ratio, and a limit on the gain change. The reasons for the design and the test
results are in `doc/revised-design-memo-20270101.md`.

## Layers

```text
CLAP host                       AUv2 host
    |                               |
src/clap/compressor_clap.cpp    src/au/compressor_au.cpp, view_au.mm
    |                               |
    +------ src/core/parameters.h --+   parameter table, make_params()
                    |
            src/core/compressor.h       dsp::Compressor: all audio processing
```

- **Core (`src/core/`):** headers only, standard C++ only. Do not include plugin,
  host, or operating system headers here.
- **Wrappers (`src/clap/`, `src/au/`):** they pass audio, parameters, bypass, and
  latency between the host and the core. Do not put audio processing here. The
  two wrappers do not depend on each other.
- **Tests (`tests/`):** `test_core.cpp` tests the core without a host or an SDK.
  `test_clap.cpp`, `test_au.mm`, and `test_view.mm` load the built plugins and act
  as their hosts. They do not use the installed versions.
- **External code:** only the CLAP headers and Apple's AudioUnitSDK, which
  `CMakeLists.txt` downloads at pinned commits.

In CLAP the plugin has no window, and the host shows the controls. In AUv2,
`src/au/view_au.mm` provides a view: Apple's `AUGenericView`, which shows all
parameters without further code, and a line with the version number. It is the
only Objective-C++ file in `src/`. `view_au.h` contains no Objective-C.

## Signal flow in `Compressor::process()`

For each sample:

1. Smooth the ratio slope, link, makeup, and bypass values (10 ms).
2. For each channel, replace a non-finite input with 0, and write it to the
   delay line.
3. For each channel, take the largest absolute value of the last 5 ms, or of the
   lookahead if that is longer (`SlidingMax`), and update the loop gain with it
   (`update_gain()`). The gain from before the update applies to the current
   sample, as in the paper.
4. Link: move the reduction of each channel, in dB, toward the larger one.
5. Ratio: multiply the reduction by `1 - 1/ratio`.
6. Apply the reduction and the makeup gain to the delayed sample. The delay is the
   lookahead: 0, 1, 2, 5, or 10 ms.

The loop brings the level to the threshold, and its gain is at most 1. The ratio
is applied outside the loop.

## Rules to keep

- **Threads:** `prepare()` allocates memory, so never call it on the audio
  thread. `reset()`, `set_params()`, `set_lookahead()`, and `process()` do not
  allocate, lock, or do I/O. Call `reset()`, `set_params()`, and
  `set_lookahead()` on the audio thread between `process()` calls, or while no
  audio is running. An AUv2 host may call `Reset()` on any thread, so the wrapper
  only sets a flag, and `ProcessBufferLists()` calls `reset()`.
- **Latency:** the delay is the lookahead, and its length in samples depends on
  the sample rate. CLAP reports it in samples and AUv2 in seconds.
- **Lookahead:** it is a parameter, but not a field of `CompressorParams`, because
  a change also changes the latency and clears the audio and the gain. The
  wrappers read it with `lookahead_ms()` and pass it to `prepare()` or
  `set_lookahead()`. In CLAP the latency must not change while the plugin is
  active, so a change only requests a restart.
- **Calls to the AUv2 host:** do not call `PropertyChanged()` on the audio thread.
  The audio thread triggers `m_latency_source`, whose handler runs on the main
  thread.
- **Bypass:** the core handles it and keeps the delay. CLAP uses a parameter (ID
  1000). AUv2 uses the host's bypass property, and `ShouldBypassEffect()` returns
  false so that the base class does not skip the delay. `SetProperty()` handles
  the property itself, because the base class would also reset the plugin.
- **Invalid values:** the checks with `std::isfinite()` must stay. They are the
  reason for the rule against `-ffast-math` in `CLAUDE.md`.
- **Parameter IDs:** the index in `kParamSpecs` is the ID in both formats. Only
  append. Saved projects contain the IDs.
- **CLAP parameters outside the table:** Bypass has ID 1000. "Version number" has
  ID 1001. It is read-only, has no place in the value array, and is not saved.
- **Objective-C class names:** all plugins in a process share them, so a new class
  needs a unique name, such as `TokyoJj1bdxTbcompViewFactory`.
- **Identifiers:** saved projects also refer to the CLAP plugin ID and to the
  AUv2 type, subtype, and manufacturer. Do not change them unless the user asks.

## Differences between the wrappers

| Subject | CLAP | AUv2 |
| --- | --- | --- |
| Parameter storage | `std::atomic<double>` array in `Plugin` | AudioUnitSDK |
| Changes within a block | `plugin_process()` splits the block at each event | The base class splits the block |
| A new lookahead applies | In `plugin_activate()`, after `request_restart()` | In `ProcessBufferLists()`, at the next block |
| Automation of the lookahead | Not offered | Cannot be forbidden; marked `NonRealTime` |
| Saved state | Own format: header, then ID and value pairs | AudioUnitSDK |
| `prepare()` is called in | `plugin_activate()` | `Initialize()` |
| Version number | Read-only parameter | Line in the view |
| Tail | Reported, same as the latency | Not reported (`auval` gives a warning) |

## Names in C++ code

| Kind | Form | Example |
|---|---|---|
| Private data member of a `class` | `m_` + lowercase words | `m_loop_gain` |
| Public data member of a `struct` | lowercase words | `threshold_db` |
| Local variable, function parameter | lowercase words | `read_index` |
| Constant, enumerator | `k` + capitalized words | `kMinRatio` |
| Type | capitalized words | `SlidingMax` |
| Function in the core, the CLAP wrapper, and the tests | lowercase words | `update_gain()` |
| Method in the AUv2 wrapper | capitalized words, like the AudioUnitSDK | `UpdateCore()` |

- Do not end a name with `_`.
- Put the unit at the end when there is one: `_db`, `_ms`, `_samples`.
- End a buffer position with `_index`, and a counter with `_count`.
- Use the word `smoothed` for a value that follows a parameter gradually.
- Use the word of the user's control for everything that belongs to it: the
  counter of the Hold parameter is `m_hold_count`.
- Use a one-letter name only for a symbol of the paper, in a short formula, or
  for a parameter or local variable of a short function, such as `p` for the
  plugin pointer and `v` for a value. `i` and `ch` are the loop indices.

## Where to make a change

- **Add a parameter:** append to `ParamId` (before `kParamCount`) and to
  `kParamSpecs`, add a field to `CompressorParams`, set it in `make_params()`,
  and use it in `Compressor`. Both wrappers then show it and save it. Add a test
  and update the parameter table in the design memo. Also change the numbers of
  parameters and sliders that `test_clap.cpp` and `test_view.mm` expect.
  In AUv2, also extend `RestoreState()`, which handles only Lookahead: if an old
  state does not contain the new parameter, the base class keeps the current value
  instead of the default. Test this with `tests/state-0.1.0.plist`. CLAP sets the
  default without a change.
- **Add a lookahead choice:** append to `kLookaheadChoicesMs`, because projects
  store the index. If it is longer than 10 ms, also change `kMaxLookaheadMs`.
- **Add a parameter with a list of choices:** use `Unit::kChoice`. The text
  functions of both wrappers know only the list of Lookahead, so extend them. In
  AUv2 these are `GetParameterValueStrings()`, `StringFromValue()`, and
  `ValueFromString()`. `auval` fails without `StringFromValue()`.
- **Put AUv2 parameters into groups, or mark them as expert parameters:** the
  generic view may then change its size. `view_au.mm` uses a fixed size, so check
  that the version line stays visible.
- **Add a unit:** extend `Unit`, `unit_text()` (CLAP), and `UnitOf()` (AUv2).
- **Change the algorithm:** change only `compressor.h`, with a test in
  `tests/test_core.cpp`.
- **Change the version number:** change `VERSION` in the `project()` command of
  `CMakeLists.txt`, and the number in the Status section of `README.md`. The
  design memo also names a version, but only as the one that it describes, so
  change that only when you update the memo. CMake passes the version to both
  wrappers as `TBCOMP_VERSION`, to both `Info.plist.in` files, and to the tests.
  It also calculates the AUv2 `version` integer, which is `0xMMMMmmDD` (65536 is
  1.0.0). It does not change the README.

## Build and check

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"
cmake --build build
ctest --test-dir build --output-on-failure -j5
```

- `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` writes `build/compile_commands.json`, from
  which clangd reads the compiler flags (see `.clangd`).
- `ctest` also runs `clap-validator` if CMake finds it. The view test needs a login
  session with a screen.
- `-DTBCOMP_SANITIZE=address` builds the plugins and the tests with the address
  and undefined-behavior sanitizers, and `-DTBCOMP_SANITIZE=thread` with the thread
  sanitizer. Use a separate build directory for each. After a change of a wrapper
  that concerns threads, run the tests with `thread`, because the normal build
  does not find errors between threads.
- `tests/tsan.supp` lists the known races in the AudioUnitSDK. Do not add races of
  this project to it.
- `auval -v aufx Tbcp BDXt` checks the AUv2 version. The component must be in
  `~/Library/Audio/Plug-Ins/Components/`. Inside `tmux`, `auval` does not find
  the plugin, so ask the user to run it in a normal terminal window. Ask for it
  after every change of the AUv2 wrapper or the parameter table.
- Each build signs the bundles ad hoc. `LINK_DEPENDS` in `CMakeLists.txt` makes
  the build link and sign again when an `Info.plist.in` file changes.
