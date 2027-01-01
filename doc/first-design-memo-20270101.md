# tbcomp: first design memo

Date: 2027-01-01

**This memo was replaced by the
[revised design memo](revised-design-memo-20270101.md).** It is kept as a record
of the first version and is no longer updated.

This memo describes the design of tbcomp and the work done for its first
version, up to commit `3bc9833`. The selectable lookahead was added afterwards,
in commit `aaf69f8`, and the display of the version number in `530ae5c`.

## 1. Overview

tbcomp is a stereo compressor plugin for macOS, in two formats: CLAP and AUv2.
Its gain control is based on the automatic gain control (AGC) algorithm of
Tisserand and Berviller [1]. The name comes from the names of the two authors.

- The algorithm is plain C++ that uses only the standard library. It contains no
  plugin, host, or operating system code.
- The only external code is the two plugin SDKs: the CLAP headers and Apple's
  AudioUnitSDK.
- The AUv2 version shows Apple's generic view with the version number below the
  controls. The CLAP version has no window, and the host shows its controls.

Two sources form the basis of the design:

- **The Tisserand-Berviller paper [1]** gives the gain recursion.
- **airspy-fmradion [2]**, a software radio receiver, uses the same recursion
  for its intermediate-frequency (IF) and audio AGCs. tbcomp also uses three
  features of those AGCs: a lower limit on the gain change per sample, separate
  rates for falling and rising gain, and a hang time before the gain rises.

## 2. Algorithm

### 2.1 From AGC to compressor

With a target level of 1, the recursion in the paper is:

```text
y = g * x
g = g * (1 + d * (1 - y^2)),   d = 1 / (2 * tau * Fs)
```

Here x is the input, y the output, g the gain, tau the time constant, and Fs the
sample rate.

An AGC brings all signals to the same level. A compressor must leave signals
below a threshold unchanged and reduce louder signals by a finite ratio. Two
changes do this:

1. **Threshold:** the loop input is divided by the threshold level, and g is
   limited to at most 1. Below the threshold the gain is 1. Above it, the loop
   brings the level to the threshold.
2. **Ratio:** if the loop reduces the level by r dB, the output is reduced by
   `(1 - 1/ratio) * r` dB.

For a constant level above the threshold, this gives the usual compressor curve:

```text
output level = threshold + (input level - threshold) / ratio
```

With an infinite ratio, equal rates, no lookahead, and matching limits and
makeup gain, the core gives the same output as the audio AGC recursion of
airspy-fmradion, within float rounding. One of the core tests checks this.

### 2.2 Lower limit on the gain change

The factor `1 + d * (1 - y^2)` is a first-order approximation of an exponential.
It becomes zero or negative when the level is far above the target. For this
reason airspy-fmradion limits the factor to at least 0.1 in its audio AGC and at
least 0.5 in its IF AGC.

tbcomp uses 0.5, which is -6 dB per sample. With this limit, the gain does not
fall too far if d is at most 1/6. With a 0.1 ms attack at 48 kHz, d is 0.104. At
sample rates below 30 kHz, d would be higher than 1/6 for such a short attack,
so the core limits it to this value. In a simulation of steps of 1 to 80 dB
above the threshold, a limit of 0.1 gave up to 10 dB of undershoot, and a limit
of 0.5 gave none.

### 2.3 Lookahead and peak hold

The audio is delayed by the lookahead, and the loop receives the largest absolute
sample value of the last 5 ms, or of the lookahead if that is longer. The gain
can therefore fall before a loud sound reaches the output. The plugin reports the
delay to the host as latency.

The user selects a lookahead of 0, 1, 2, 5, or 10 ms. The default is 5 ms, which
was the fixed value in the first version. A longer lookahead reduces the first
sample of a loud sound more. For a jump from -40 to 0 dB, with the threshold at
-20 dB and a 4:1 ratio, the full reduction is 15 dB:

| Lookahead | Reduction, attack 1 ms | Reduction, attack 10 ms |
| --- | --- | --- |
| 0 ms | 0.00 dB | 0.00 dB |
| 1 ms | 13.65 dB | 7.74 dB |
| 2 ms | 14.57 dB | 9.65 dB |
| 5 ms | 14.98 dB | 12.04 dB |
| 10 ms | 15.00 dB | 13.54 dB |

The peak hold is a departure from the paper, where the loop needs no separate
level detector. It was chosen for these reasons:

- It lowers distortion at low frequencies. In a simulation with a 50 Hz sine, a
  10 ms attack, and a 100 ms release, total harmonic distortion fell from 0.318%
  to 0.076%.
- It reacts to single-sample peaks. With a 10 ms attack, a full-scale sample
  20 dB above the threshold is reduced by 12.0 dB at a 4:1 ratio, instead of
  0.55 dB. The full reduction is 15 dB.
- The threshold always refers to the peak level, whatever the time settings are.

The disadvantage is that material with high peaks is compressed more than with a
detector that measures average power.

The peak hold does not get shorter than 5 ms with a shorter lookahead, because
that would increase the distortion at low frequencies. With a 50 Hz sine, no
lookahead, a 10 ms attack, and a 200 ms release, total harmonic distortion is
0.042% with the 5 ms hold and 0.272% without it.

A new lookahead clears the delayed audio and the gain, and takes effect in a
different way in each format:

- **CLAP:** the latency must be constant while the plugin is active, so the
  plugin asks the host for a restart and applies the new value then. The host
  cannot automate the parameter.
- **AUv2:** the plugin cannot ask for a restart. It applies the new value at the
  next audio block, which interrupts the sound for the length of the new
  lookahead, and then tells the host about the new latency on the main thread.

### 2.4 Attack, release, and hold

Attack and Release set tau for falling and rising gain. They are time constants
of the loop, so they differ from those of a compressor that smooths the gain in
dB:

- **Attack:** larger steps are corrected faster. A level far above the threshold
  comes within 1 dB of it in about 1.6 times the attack time.
- **Release:** when the input falls far below the threshold, the loop gain rises
  at 4.34 / tau dB per second. At 200 ms this is about 22 dB/s, or about 16 dB/s
  at the output with a 4:1 ratio.
- **Hold:** the gain stays constant for this time after the level was last at or
  above the target. The gain then does not rise in short gaps.

### 2.5 Stereo link

Each channel has its own gain loop. The link moves the reduction of each channel
toward the larger of the two reductions, in dB. At 100%, both channels get the
same gain, so the stereo image does not move.

### 2.6 Parameter changes and invalid values

- Ratio, stereo link, makeup gain, and bypass are smoothed with a time constant
  of 10 ms, to prevent clicks. The threshold needs no smoothing, because the
  loop follows it at the attack or release rate.
- Bypass keeps the delay, so the timing does not change.
- Input samples that are NaN or infinite are treated as silence. The gain
  returns to 1 if it is ever not finite. Parameter values that are not finite
  are replaced by the default.

These checks are the reason that the project must never be compiled with
`-ffast-math`, which lets the compiler remove them.

## 3. Parameters

| ID | Name | Range | Default |
| --- | --- | --- | --- |
| 0 | Threshold | -60 to 0 dB | -20 dB |
| 1 | Ratio | 1 to 20 : 1 | 4 : 1 |
| 2 | Attack | 0.1 to 200 ms | 10 ms |
| 3 | Release | 5 to 2000 ms | 200 ms |
| 4 | Stereo Link | 0 to 100% | 100% |
| 5 | Makeup | 0 to 24 dB | 0 dB |
| 6 | Hold | 0 to 1000 ms | 0 ms |
| 7 | Lookahead | 0, 1, 2, 5, or 10 ms, stored as an index from 0 to 4 | 5 ms |

The CLAP version also has a Bypass parameter, with ID 1000. The AUv2 version
supports the standard bypass property instead.

The CLAP version also has the read-only parameter "Version number", with ID 1001,
in the group "About". It is not saved in projects. The AUv2 version does not use a
parameter for this, because Apple's generic view does not show the text of a
read-only parameter. Instead, it has a view that contains the generic view and a
line with the version number.

## 4. Implementation

| File | Content |
| --- | --- |
| `src/core/compressor.h` | The algorithm |
| `src/core/parameters.h` | The parameter table used by both wrappers |
| `src/clap/` | CLAP wrapper and its `Info.plist` template |
| `src/au/` | AUv2 wrapper, its view (`view_au.mm`, Objective-C++), and its `Info.plist` template |
| `tests/test_core.cpp` | Core test, which needs no host or SDK |
| `tests/test_clap.cpp`, `tests/test_au.mm`, `tests/test_view.mm` | Tests that load the built plugins and act as their hosts |
| `CMakeLists.txt` | Build of both plugins and the tests |

- **Language:** C++23 for the whole project, because AudioUnitSDK 1.4.0 requires
  it.
- **SDKs:** CLAP 1.2.6 and AudioUnitSDK 1.4.0. CMake downloads both, each pinned
  to a commit.
- **Architectures:** the plugins were built for arm64 and x86_64. The minimum
  macOS version is set to 11.0.
- **CLAP state:** the saved state has an identifier, a format version, and the
  ID of each value. Parameters can be added later without making old states
  unreadable. Invalid data is rejected without changing any value.
- **Signing:** ad hoc only, for local use.

| Identifier | Value |
| --- | --- |
| CLAP plugin ID | `tokyo.jj1bdx.tbcomp` |
| AUv2 bundle identifier | `tokyo.jj1bdx.tbcomp.au` |
| AUv2 type, subtype, manufacturer | `aufx`, `Tbcp`, `BDXt` |

Saved projects refer to these identifiers, so they must not change.

The vendor part of these identifiers was changed on 2027-01-01, after the
listening test. Section 6.4 lists the checks that were repeated. Projects saved
before the change do not find the renamed plugin.

## 5. Development

The work started from a prototype with a conventional gain computer: it
calculated the level in dB, applied the threshold and ratio, and smoothed the
result with one-pole filters.

| Step | Commit | Work |
| --- | --- | --- |
| 1. Project setup | `0abe17e`, `5a5c04b` | Added the prototype under the new name, with C++23 and pinned SDKs |
| 2 and 3. Core | `9beb137` | Wrote the new tests first, then replaced the gain computer with the AGC loop |
| 4. CLAP wrapper | `6266b1b` | Added bypass, the versioned state format, and the notice to the host after loading a state |
| 5. AUv2 wrapper | `04d60f4` | Removed the compiler warnings and validated the plugin |
| 6. Ableton Live | none | Tested the AUv2 version in Ableton Live 12 |
| 7. Listening | `bac69a9` | Compared the new core with the prototype, and chose the defaults |
| 8. Names and identifiers | `216da9a`, `3bc9833` | Renamed the private members in the code, without a change in the compiled code, and changed the vendor identifiers and the description |
| 9. Lookahead | `aaf69f8`, `36f33f3` | Made the lookahead selectable, and later fixed an error that `auval` found |
| 10. Version number | `530ae5c` | Showed the version number in both formats |

## 6. Results

### 6.1 Automatic tests

| Check | Result |
| --- | --- |
| Core test | All 62 checks pass on arm64, on x86_64 under Rosetta, and with the address and undefined-behavior sanitizers |
| `clap-validator` 0.4.1, CLAP version | 33 passed, 0 failed, 0 warnings, 11 skipped (optional features) |
| `auval` 1.10.0, AUv2 version | Passed, with one warning: the recommended Tail Time property is not supported |
| Processing time of the core | About 30 ns per stereo frame, against 38 ns for the prototype |

The processing time was measured before the default release was changed from 100
to 200 ms. `auval` was run before that change, and again after it with the new
identifiers (section 6.4).

`auval` did not find the plugin when it was started inside `tmux`. It worked in
a normal terminal window.

### 6.2 Ableton Live, AUv2 version

| Check | Result |
| --- | --- |
| Controls | Basic tests passed |
| Bypass with Live's device switch | Passed |
| Automation | Passed, no clicks or crackling |
| Saving and reopening a set | Passed |
| Latency compensation at 44.1, 48, and 96 kHz | Passed |

### 6.3 Listening

The new core and the prototype were compared in Ableton Live on one music file.
There were no clicks, no distortion, and no heavy pumping. A small amount of
pumping is expected from compression. The new core was preferred.

Based on this test, the default attack stays at 10 ms and the default release
changed from 100 to 200 ms. The default hold stays at 0 ms.

### 6.4 Checks with the new identifiers

These checks used the 200 ms default release and the identifiers in section 4.

| Check | Result |
| --- | --- |
| Core test | Passed |
| `clap-validator` 0.4.1, CLAP version | 33 passed, 0 failed, 0 warnings, 11 skipped |
| `auval`, AUv2 version | Passed |
| Ableton Live 12, AUv2 version | Live finds the plugin |

The tests in sections 6.2 and 6.3 were not repeated. The change of identifiers
did not affect the audio processing code.

### 6.5 Checks of the selectable lookahead

| Check | Result |
| --- | --- |
| Core test | All 118 checks pass on arm64, on x86_64 under Rosetta, and with the sanitizers |
| Output at 5 ms compared with the core before the change | Identical |
| `clap-validator` 0.4.1, CLAP version | 33 passed, 0 failed, 0 warnings, 11 skipped |
| Small test hosts, both formats | The measured delay matches the reported latency for all five values |
| `auval`, AUv2 version | Passed in the first run, failed in a later one, and passed after the fix in `36f33f3` |
| Ableton Live 12: list of choices | Live shows the five choices |
| Ableton Live 12: set from before the change | Opens with 5 ms |
| Ableton Live 12: change during playback | Delay compensation is correct for all five values |
| Ableton Live 12: saving and reopening a set | The value is kept, and delay compensation is correct |

`auval` failed because the plugin did not return the text for a single value of
the lookahead (`kAudioUnitProperty_ParameterStringFromValue`). Versions from
`aaf69f8` to `530ae5c`, including the tag `0.2.0`, have this error. The checks in
Live passed with it. An earlier run of `auval` after `aaf69f8` passed. The reason
is not known, but it may have checked an older copy of the plugin.

### 6.6 Checks of the version number

| Check | Result |
| --- | --- |
| AUv2 view in a small test host, arm64 and x86_64 | The line shows the version, the controls and the parameters follow each other, and closed views are released |
| CLAP parameter in a small test host | Correct name, group, and text. The saved state does not contain it |
| Build with another version number | Both plugins show the changed number |
| `clap-validator` 0.4.1, CLAP version | 33 passed, 0 failed, 0 warnings, 11 skipped |
| `auval` 1.10.0, AUv2 version | Passed, with the same warning as in section 6.1 |
| Ableton Live 12: dialog | The line is complete, and readable in light and dark mode |
| Ableton Live 12: controls | All eight controls work |
| Ableton Live 12: set from the previous build | Opens with the same settings |
| Ableton Live 12: change of the lookahead during playback | Delay compensation is correct |

## 7. Open items

Not tested:

- Speech and drums
- The sound with lookahead values other than 5 ms
- Automation of the lookahead in an AUv2 host
- The CLAP version in a real host, because Ableton Live does not load CLAP
  plugins. This includes the display of the version number

Not in the first version:

- A window with a gain reduction meter
- Sidechain input, soft knee, and detection of average power
- Automatic makeup gain
- VST3 and AUv3 formats, and versions for Windows and Linux
- Developer ID signing and notarization

## References

1. E. Tisserand and Y. Berviller, "Design and implementation of a new digital
   automatic gain control," *Electronics Letters*, vol. 52, no. 22,
   pp. 1847-1849, 2016. DOI:
   [10.1049/el.2016.1398](https://doi.org/10.1049/el.2016.1398). Open-access
   version: [hal-01397371](https://hal.univ-lorraine.fr/hal-01397371).
2. airspy-fmradion, a software decoder for FM and AM broadcast radio. Source
   code: <https://github.com/jj1bdx/airspy-fmradion>. The AGCs are in the
   classes `IfSimpleAgc` and `AfSimpleAgc`.
