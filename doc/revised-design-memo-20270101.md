# tbcomp: revised design memo

Date: 2027-01-01

Status: draft

This memo is the design reference for tbcomp. It describes the algorithm, the
code, the tests, and the reasons for the design, as of version 0.3.1 and commit
`81818d8`. It replaces the
[first design memo](first-design-memo-20270101.md), which describes the first
version and was extended several times.

Contents:

1. [Overview](#1-overview)
2. [Algorithm](#2-algorithm)
3. [Parameters](#3-parameters)
4. [Code structure](#4-code-structure)
5. [Core](#5-core)
6. [CLAP wrapper](#6-clap-wrapper)
7. [AUv2 wrapper](#7-auv2-wrapper)
8. [Identifiers, version, and compatibility](#8-identifiers-version-and-compatibility)
9. [Build](#9-build)
10. [Code conventions](#10-code-conventions)
11. [Tests](#11-tests)
12. [Test results](#12-test-results)
13. [Design decisions](#13-design-decisions)
14. [How to make changes](#14-how-to-make-changes)
15. [Known limits and open items](#15-known-limits-and-open-items)
16. [Development history](#16-development-history)

## 1. Overview

tbcomp is a stereo compressor plugin for macOS, in two formats: CLAP and AUv2.
Its gain control is based on the automatic gain control (AGC) algorithm of
Tisserand and Berviller [1]. The name comes from the names of the two authors.

### 1.1 Goals and constraints

- The algorithm is plain C++ that uses only the standard library. It contains no
  plugin, host, or operating system code.
- The only external code is the two plugin SDKs: the CLAP headers and Apple's
  AudioUnitSDK. Frameworks that are part of macOS are also allowed.
- Both formats use the same core and the same parameter table, so they sound the
  same.
- The plugin has one stereo input and one stereo output. It does not support mono
  or a sidechain input.
- The audio thread does not allocate memory, lock, or do I/O. Section 7.3
  describes one exception, which occurs only when the lookahead changes.

### 1.2 Sources

- **The Tisserand-Berviller paper [1]** gives the gain recursion.
- **airspy-fmradion [2]**, a software radio receiver, uses the same recursion for
  its intermediate-frequency (IF) and audio AGCs. tbcomp also uses three features
  of those AGCs: a lower limit on the gain change per sample, separate rates for
  falling and rising gain, and a hang time before the gain rises.

### 1.3 Terms

| Term | Meaning |
| --- | --- |
| Loop, loop gain g | The AGC recursion and its gain, which is above 0 and at most 1 |
| Target | The level that the loop tries to reach, which is the threshold |
| Reduction | How much the gain is below 1, in dB, as a positive number |
| Rate d | The step size of the recursion, calculated from the attack or release time |
| Lookahead | The delay of the audio, which is also the latency of the plugin |
| Peak hold | The largest absolute sample value of the last few milliseconds |
| Undershoot | A level that falls below the target after a sudden loud sound |
| THD | Total harmonic distortion |
| Wrapper | The code that connects the core to one plugin format |

### 1.4 Values in this memo

Unless stated otherwise, the values are for a sample rate of 48 kHz and the
default settings: threshold -20 dB, ratio 4:1, attack 10 ms, release 200 ms, and
lookahead 5 ms. They were measured with the core of version 0.3.1. Section 11.2
lists the values that the core test checks.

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
   limited to at most 1. Below the threshold the gain is exactly 1. Above it, the
   loop brings the level to the threshold.
2. **Ratio:** the loop itself does not know the ratio. If the loop reduces the
   level by r dB, the output is reduced by `(1 - 1/ratio) * r` dB.

For a constant level above the threshold, r is the input level minus the
threshold. This gives the usual compressor curve:

```text
output level = threshold + (input level - threshold) / ratio
```

The gain from before the update applies to the current sample, as in the paper.

### 2.2 Relation to the AGC of airspy-fmradion

The loop is still the loop of the paper. With these settings, the core gives the
same output as the audio AGC recursion of airspy-fmradion, within float rounding:

| Setting | Value |
| --- | --- |
| Threshold | `1 / max_gain` |
| Ratio | Infinite |
| Makeup | `reference * max_gain` |
| Attack and release | Equal, so that both give the rate of the AGC |
| Lookahead | 0 |
| Peak hold | One sample |
| Lower limit on the gain change | The same in both |

`test_matches_agc()` checks this. It is the evidence that the loop was
implemented correctly, so keep it when the core changes.

Two features of AGCs are not used:

- **`exp()` instead of the linear factor:** with `exp()`, a very large input can
  bring the gain to 0, where it stays forever. The linear factor with a lower
  limit cannot do this.
- **Faster release far below the target:** in an AGC this shortens the rise from a
  low initial gain. Here the gain starts at its maximum of 1.

### 2.3 Lower limit on the gain change

The factor `1 + d * (1 - y^2)` is a first-order approximation of an exponential.
It becomes zero or negative when the level is far above the target. For this
reason airspy-fmradion limits the factor to at least 0.1 in its audio AGC and at
least 0.5 in its IF AGC.

tbcomp uses 0.5 (`kMinRatio`), which is -6 dB per sample. The limit prevents
undershoot only if d is small enough. For a limit k:

1. The limit takes effect at `y^2 = 1 + (1 - k) / d`.
2. The level after this step is `k * y`, and it must be at least 1.
3. Together, this gives `d <= k^2 / (1 + k)`, which is 1/6 for k = 0.5.

The core therefore limits the attack rate to 1/6 (`kMaxAttackRate`). This
matters only for attacks near 0.1 ms at sample rates below 30 kHz. At 32 kHz and
higher, d is at most 0.156.

Largest undershoot of the loop after steps of 1 to 80 dB above the threshold:

| Sample rate | Attack | d | Limit 0.1 | Limit 0.5 | Limit 0.5 and d at most 1/6 |
| --- | --- | --- | --- | --- | --- |
| 48 kHz | 0.1 ms | 0.104 | 10.0 dB | 0 dB | 0 dB |
| 48 kHz | 0.2 ms | 0.052 | 7.0 dB | 0 dB | 0 dB |
| 48 kHz | 0.5 ms | 0.021 | 3.5 dB | 0 dB | 0 dB |
| 48 kHz | 1 ms | 0.010 | 0.5 dB | 0 dB | 0 dB |
| 48 kHz | 2 ms | 0.005 | 0 dB | 0 dB | 0 dB |
| 22.05 kHz | 0.1 ms | 0.227 | 13.0 dB | 0.85 dB | 0 dB |
| 16 kHz | 0.1 ms | 0.313 | 14.0 dB | 1.77 dB | 0 dB |
| 8 kHz | 0.1 ms | 0.625 | 16.0 dB | 3.29 dB | 0 dB |

The cost of 0.5 is that a very large step takes a few more samples. A step of
80 dB comes within 20 dB of the target after at most 12 samples, for all attack
times from 0.1 to 10 ms.

### 2.4 Peak hold

The loop does not receive the input sample itself. It receives the largest
absolute sample value of the last 5 ms, or of the lookahead if that is longer.
This is a departure from the paper, where the loop needs no separate level
detector. The reasons are:

| Measurement | Loop on the input sample (paper) | Loop on the held peak |
| --- | --- | --- |
| THD, 50 Hz sine at 0 dB | 0.158% | 0.039% |
| THD, 100 Hz sine at 0 dB | 0.136% | Below 0.0001% |
| Reduction of a single sample at 0 dB (full reduction: 15 dB) | 0.63 dB | 12.04 dB |
| Reduction of a 1 kHz sine at 0 dB, attack 10 ms | 14.56 dB | 15.00 dB |
| Reduction of the same sine, attack 1 ms | 14.90 dB | 15.00 dB |

- Distortion at low frequencies is lower, because the gain does not move within
  each period of the wave.
- Single-sample peaks are reduced.
- The threshold always refers to the peak level. With the loop on the input
  sample, the reduction of a sine depends on the time settings.

The disadvantage is that material with high peaks is compressed more than with a
detector of average power. Gaussian noise with an RMS level of -12 dBFS is
reduced by 14.3 dB, compared with 9.9 dB for the loop on the input sample.

A hold of 5 ms covers half a period of a sine from 100 Hz upward. This is why
there is some distortion at 50 Hz but almost none at 100 Hz. A longer release or
the Hold parameter reduces it further.

The peak hold does not get shorter than 5 ms (`kMinPeakHoldMs`) with a shorter
lookahead, because that would increase the distortion:

| Lookahead | THD at 50 Hz, hold = lookahead | THD at 50 Hz, hold at least 5 ms | THD at 100 Hz, hold = lookahead | THD at 100 Hz, hold at least 5 ms |
| --- | --- | --- | --- | --- |
| 0 ms | 0.272% | 0.042% | 0.136% | Below 0.0001% |
| 1 ms | 0.207% | 0.037% | 0.073% | Below 0.0001% |
| 2 ms | 0.145% | 0.032% | 0.031% | Below 0.0001% |
| 5 ms | 0.039% | 0.039% | Below 0.0001% | Below 0.0001% |
| 10 ms | Below 0.0001% | Below 0.0001% | Below 0.0001% | Below 0.0001% |

The cost is small. After a loud part, the gain starts to rise up to 5 ms later
than it would with a shorter hold.

### 2.5 Lookahead

The audio is delayed by the lookahead, so the gain can fall before a loud sound
reaches the output. The loop reacts one sample late. Without lookahead, the first
sample of a loud sound therefore passes without reduction, which can be heard as
a click.

The user selects 0, 1, 2, 5, or 10 ms. The reduction of the first sample depends
on the lookahead and the attack. For a jump from -40 to 0 dB, the full reduction
is 15 dB:

| Lookahead | Attack 0.1 ms | Attack 1 ms | Attack 2 ms | Attack 5 ms | Attack 10 ms | Attack 30 ms |
| --- | --- | --- | --- | --- | --- | --- |
| 0 ms | 0.00 dB | 0.00 dB | 0.00 dB | 0.00 dB | 0.00 dB | 0.00 dB |
| 1 ms | 15.00 dB | 13.65 dB | 12.21 dB | 9.72 dB | 7.74 dB | 4.77 dB |
| 2 ms | 15.00 dB | 14.57 dB | 13.61 dB | 11.53 dB | 9.65 dB | 6.56 dB |
| 5 ms | 15.00 dB | 14.98 dB | 14.74 dB | 13.55 dB | 12.04 dB | 9.10 dB |
| 10 ms | 15.00 dB | 15.00 dB | 14.98 dB | 14.54 dB | 13.54 dB | 10.99 dB |

The delay in samples is the lookahead multiplied by the sample rate, rounded to
the nearest integer. The plugin reports it to the host as latency:

| Sample rate | 0 ms | 1 ms | 2 ms | 5 ms | 10 ms |
| --- | --- | --- | --- | --- | --- |
| 44.1 kHz | 0 | 44 | 88 | 221 | 441 |
| 48 kHz | 0 | 48 | 96 | 240 | 480 |
| 96 kHz | 0 | 96 | 192 | 480 | 960 |
| 192 kHz | 0 | 192 | 384 | 960 | 1920 |

A new lookahead clears the delayed audio and the gain. The output is silent for
the length of the new lookahead, and the gain starts again from 1. Sections 6.4
and 7.3 describe when this happens in each format.

### 2.6 Attack, release, and hold

Attack and Release set tau for falling and rising gain. They are time constants
of the loop, so they differ from those of a compressor that smooths the gain in
dB. The same values can sound different from another compressor.

**Attack.** With w = (level / threshold)^2, the recursion corresponds to the
differential equation `dw/dt = w * (1 - w) / tau`. For a step to a constant level
with the initial value w0, the solution is:

```text
w(t) = 1 / (1 - (1 - 1/w0) * exp(-t / tau))
```

Larger steps are corrected faster. The time until the level is within 1 dB of the
threshold is 1.3 tau for a step of 6 dB above the threshold, and 1.6 tau for 20
dB and more.

**Release.** When the input falls far below the threshold, the loop gain rises by
4.34 / tau dB per second. At 200 ms this is about 22 dB/s, or about 16 dB/s at
the output with a 4:1 ratio. The rise is linear in dB, so the recovery time
depends on the reduction:

| Level before the gap | Reduction falls to 1/4 after | Reduction falls to 1 dB after |
| --- | --- | --- |
| 10 dB above the threshold | 345 ms | 399 ms |
| 20 dB above the threshold | 691 ms | 860 ms |

**Hold.** The gain stays constant for this time after the level was last at or
above the target. The gain then does not rise in short gaps. The hold also
restarts when the level is up to 0.004 dB below the target (`e < 1e-3`). This is
necessary: when the gain has risen to its settled value, no sample is above the
target, and the hold would otherwise not work in the next gap.

### 2.7 Stereo link

Each channel has its own gain loop. The link moves the reduction of each channel
toward the larger of the two reductions, in dB. At 100%, both channels get the
same gain, so the stereo image does not move. At 0%, the channels are
independent.

The loops do not depend on the link, so the link can change at any time without
leaving a loop in a wrong state.

### 2.8 Parameter changes

- The ratio slope `1 - 1/ratio`, the stereo link, the makeup gain, and bypass are
  smoothed with a time constant of 10 ms, to prevent clicks. Changing the ratio
  from 1 to 20 at 20 dB above the threshold changes the gain by at most 0.05 dB
  per sample. Without smoothing, it would change by 19 dB in one sample.
- When a smoothed value is within 1e-6 of its target, it is set to the target.
  With ratio 1 or in bypass, the output is therefore exactly the delayed input.
- The threshold needs no smoothing, because the loop follows it at the attack or
  release rate.
- Attack, release, and hold apply at once. They change only how the gain moves,
  not the gain itself. A shorter hold also shortens a hold that is in progress.
- Bypass brings the gain to 1, including the makeup gain. The delay stays, so the
  timing does not change. The loops continue to run, so the gain is correct when
  bypass is switched off.

### 2.9 Invalid values

- Input samples that are NaN or infinite are treated as silence. Otherwise they
  would stay in the loop.
- The loop gain returns to 1 if it is ever not finite.
- Parameter values that are not finite are replaced by the default
  (`clamp_param()`), because `std::clamp()` returns NaN for NaN.
- A lookahead that is not finite is replaced by 5 ms (`set_lookahead()`).

These checks use `std::isfinite()`. **Never compile the project with
`-ffast-math`.** It lets the compiler remove the checks without a warning.

### 2.10 Processing of one sample

```text
smooth slope, link, makeup, and active

for each channel:
    x = input, or 0 if the input is not finite
    write x to the delay line
    r = -20 * log10(g)                    reduction before the update
    peak = largest |x| in the peak hold
    y = g * peak / threshold
    e = 1 - y * y
    if hold > 0 and e < 0.001:  hold_count = hold
    if e < 0:                   g = g * max(1 + d_attack * e, 0.5)
    else if hold_count > 0:     hold_count = hold_count - 1
    else:                       g = min(g * (1 + d_release * e), 1)
    if g is not finite:         g = 1

r_max = larger r of the two channels

for each channel:
    linked = r + link * (r_max - r)
    reduction = slope * linked            slope = 1 - 1 / ratio
    gain_db = active * (makeup - reduction)
    output = delayed x * 10^(gain_db / 20)
```

`active` is 1 in normal operation and 0 in bypass. All loop state is `double`.
The audio in the delay line is `float`.

The core takes about 24 ns for each stereo sample pair on a Mac with Apple
silicon. At 48 kHz this is about 0.1% of one CPU core.

## 3. Parameters

### 3.1 Shared parameters

| ID | Name | Range | Default | Unit in `kParamSpecs` |
| --- | --- | --- | --- | --- |
| 0 | Threshold | -60 to 0 dB | -20 dB | `kDecibels` |
| 1 | Ratio | 1 to 20 : 1 | 4 : 1 | `kRatio` |
| 2 | Attack | 0.1 to 200 ms | 10 ms | `kMilliseconds` |
| 3 | Release | 5 to 2000 ms | 200 ms | `kMilliseconds` |
| 4 | Stereo Link | 0 to 100% | 100% | `kPercent` |
| 5 | Makeup | 0 to 24 dB | 0 dB | `kDecibels` |
| 6 | Hold | 0 to 1000 ms | 0 ms | `kMilliseconds` |
| 7 | Lookahead | Index 0 to 4 into 0, 1, 2, 5, and 10 ms | 3, which is 5 ms | `kChoice` |

The ID is the index in `kParamSpecs` and is the same in both formats. Saved
projects contain the IDs, so new parameters can only be added at the end.

Lookahead is stored as an index, so that hosts can show a list and cannot set a
value such as 3.7 ms. Saved projects contain the index, so new lengths can also
only be added at the end of the list. An index with a fraction is truncated, as
CLAP requires for stepped parameters.

### 3.2 Differences between the formats

| Subject | CLAP | AUv2 |
| --- | --- | --- |
| Bypass | Parameter with ID 1000, flag `CLAP_PARAM_IS_BYPASS` | Standard property `kAudioUnitProperty_BypassEffect` |
| Version number | Read-only parameter with ID 1001, in the group "About" | Line below the controls in the view |
| Automation of Lookahead | Not offered | Cannot be forbidden. The flag `kAudioUnitParameterFlag_NonRealTime` tells the host that a change interrupts the sound |

The IDs 1000 and 1001 are far from the shared IDs, so that shared parameters can
be added.

## 4. Code structure

### 4.1 Files

| File | Content |
| --- | --- |
| `src/core/compressor.h` | The algorithm: `dsp::CompressorParams`, `dsp::SlidingMax`, `dsp::Compressor` |
| `src/core/parameters.h` | The parameter table and its functions, used by both wrappers |
| `src/clap/compressor_clap.cpp` | CLAP wrapper |
| `src/clap/Info.plist.in` | Template for the `Info.plist` of the CLAP bundle |
| `src/au/compressor_au.cpp` | AUv2 wrapper |
| `src/au/view_au.h`, `src/au/view_au.mm` | AUv2 view, in Objective-C++. The header contains no Objective-C |
| `src/au/Info.plist.in` | Template for the `Info.plist` of the AUv2 bundle |
| `tests/` | Tests (section 11) |
| `CMakeLists.txt` | Build of both plugins and the tests, and the version number |
| `.clang-format`, `.cmake-format.py`, `.clangd` | Settings for formatting and for editors |
| `CLAUDE.md`, `.claude/skills/` | Instructions for development with Claude Code |

### 4.2 Layers

```text
CLAP host                       AUv2 host
    |                               |
src/clap/compressor_clap.cpp    src/au/compressor_au.cpp, view_au.mm
    |                               |
    +------ src/core/parameters.h --+   parameter table, make_params()
                    |
            src/core/compressor.h       dsp::Compressor: all audio processing
```

- **Core:** headers only, standard C++ only. Do not include plugin, host, or
  operating system headers.
- **Wrappers:** they pass audio, parameters, bypass, and latency between the host
  and the core. Do not put audio processing into them. The two wrappers do not
  depend on each other.

### 4.3 Differences between the wrappers

| Subject | CLAP | AUv2 |
| --- | --- | --- |
| Parameter storage | `std::atomic<double>` array in `Plugin` | AudioUnitSDK, as 32-bit float |
| Changes within a block | `plugin_process()` splits the block at each event | The base class splits the block at scheduled changes |
| `prepare()` is called in | `plugin_activate()` | `Initialize()` |
| `reset()` is called in | `plugin_reset()`, on the audio thread | `ProcessBufferLists()`, after `Reset()` has set a flag |
| A new lookahead applies | In `plugin_activate()`, after a request for a restart | In `ProcessBufferLists()`, at the next block |
| Unit of the latency | Samples | Seconds |
| Saved state | Own format (section 6.3) | AudioUnitSDK |
| Tail | Reported, same as the latency | Not reported (section 7.7) |
| Exported symbol | `clap_entry` | `CompressorAUFactory` |

## 5. Core

### 5.1 `CompressorParams`

Plain values in the units of the user, except `link`, which is 0 to 1. The
lookahead is not part of this structure. The wrappers call `set_params()` for
every block, and a change of the lookahead also changes the latency and clears
the audio.

### 5.2 `SlidingMax`

Returns the largest of the last `window` values, in constant average time per
value. It keeps only values that can still become the maximum, in decreasing
order, in a ring buffer.

- `resize()` allocates memory for the largest window.
- `set_window()` changes the window without allocation and forgets all values.
- `clear()` forgets all values.

A window of one sample returns the input value, which gives the loop of the
paper.

### 5.3 `Compressor`

| Function | Allocates | Thread |
| --- | --- | --- |
| `prepare(sample_rate, lookahead_ms, peak_window)` | Yes | Never the audio thread. Only while no audio is running |
| `set_params(params)` | No | Audio thread between `process()` calls, or any thread while no audio is running |
| `set_lookahead(ms)` | No | Same |
| `reset()` | No | Same |
| `process(in, out, frames)` | No | Audio thread. `in` and `out` may be the same buffers, and `frames` may be 0 |
| `latency_samples()` | No | While no other thread changes the lookahead |
| `reduction_db(channel)` | No | Audio thread. For a future meter |
| `lookahead_samples(sample_rate, ms)` | No | Static function, any thread |

- Call `prepare()` before the first `process()`. Without it, the peak hold has no
  memory. Call it again when the sample rate changes.
- `prepare()` always allocates memory for a lookahead of 10 ms
  (`kMaxLookaheadMs`), so that `set_lookahead()` does not need to allocate.
- `peak_window` is the length of the peak hold in samples. The value 0 means the
  lookahead or 5 ms, whichever is longer, plus one sample. Only the tests use
  other values.
- `prepare()` and `set_lookahead()` also reset the core.
- `reset()` clears the delay line and the peak hold, sets the loop gain to 1, and
  sets the smoothed values to their targets. It keeps the parameters and the
  latency.
- The class does not protect itself against use from two threads. A `reset()` on
  another thread during `process()` can cause a write outside the buffer of
  `SlidingMax`. The wrappers must prevent this.

### 5.4 `parameters.h`

| Item | Purpose |
| --- | --- |
| `Unit` | Unit of a parameter. `kChoice` means that the value is an index into a list |
| `ParamSpec`, `kParamSpecs` | Name, unit, range, and default of each parameter |
| `ParamId` | The IDs, in the order of `kParamSpecs` |
| `kLookaheadChoicesMs` | The five lengths |
| `clamp_param(id, value)` | Limits a value to its range, replaces a value that is not finite by the default, and truncates an index |
| `lookahead_ms(value)` | The length for a value of the Lookahead parameter |
| `make_params(get)` | Builds `CompressorParams` from a function that returns the value of an ID |

Two `static_assert` lines check that the default index gives
`Compressor::kLookaheadMs`, and that the longest choice is
`Compressor::kMaxLookaheadMs`.

## 6. CLAP wrapper

### 6.1 Extensions and ports

The plugin supports the extensions `audio-ports`, `params`, `state`, `latency`,
and `tail`. It has one stereo input and one stereo output, which may share their
buffers. It processes 32-bit audio only.

`plugin_process()` returns `CLAP_PROCESS_TAIL`, so that the host continues until
the delay line is empty.

### 6.2 Parameters and events

- The array `values` holds the shared parameters, followed by Bypass. The values
  are atomic, because the main thread and the audio thread both use them.
- `plugin_process()` splits the block at each event, so that a change applies to
  the exact sample. It also applies the events of an empty block.
- `params_flush()` applies events when the host does not call `process()`.
- "Version number" has no place in the array. It is not saved, and events for it
  are ignored. Its value is always 0, and its text is the version. It is the last
  parameter in the list, so it normally appears below the others.
- Texts have two decimals and a unit, such as `4.00 : 1`. Lookahead has the texts
  `0 ms` to `10 ms`, and accepts a number without the unit. A length that is not
  in the list is rejected.

### 6.3 Saved state

All numbers are little-endian, as on both CPU types of the Mac.

| Part | Field | Type | Value |
| --- | --- | --- | --- |
| Header, 12 bytes | `magic` | 4 characters | `TBCP` |
| | `version` | `uint32_t` | 1 |
| | `count` | `uint32_t` | Number of entries, now 9, at most 1024 |
| Entry, 16 bytes | `id` | `uint32_t` | Parameter ID |
| | `reserved` | `uint32_t` | 0 |
| | `value` | `double` | Value |

- An entry with an unknown ID is ignored, and a missing parameter gets its
  default. States therefore stay readable in both directions when parameters are
  added. Change `version` only if old code cannot read the new layout.
- `state_load()` rejects a wrong identifier, another format version, too many
  entries, missing data, and values that are not finite. It reads the complete
  state before it changes a value, so a rejected state changes nothing.
- After loading, the plugin calls `rescan()` of the host with
  `CLAP_PARAM_RESCAN_VALUES`. The CLAP specification requires this, and
  `clap-validator` fails without it.

### 6.4 Change of the lookahead

CLAP requires a constant latency while the plugin is active:

1. The value changes through an event or a loaded state.
2. If it differs from the lookahead in use, the plugin calls `request_restart()`
   of the host. Any thread may do this. The old delay and the old latency stay in
   use. The atomic flag `restart_requested` prevents repeated requests.
3. The host calls `deactivate()` and `activate()`. `plugin_activate()` passes the
   new value to `prepare()` and calls `changed()` of the host's latency extension
   if the latency in samples is different.

The host decides when to restart. Until then, its control shows the new value
while the old delay is in use. The reported latency is always correct for the
sound. If the plugin is not active, the next `activate()` applies the new value
without a request.

The parameter does not have the flag `CLAP_PARAM_IS_AUTOMATABLE`, because each
change restarts the plugin.

## 7. AUv2 wrapper

### 7.1 Base class

`CompressorAU` derives from `ausdk::AUEffectBase`. The base class handles the
component, the buffers, the parameters, and the saved state. The wrapper supports
only two input and two output channels.

Functions that the SDK calls on the audio thread are declared `noexcept` and
`AUSDK_RTSAFE`, as in the SDK.

`ProcessBufferLists()` clears the flag `kAudioUnitRenderAction_OutputIsSilence`,
because the delay line can still contain sound when the input is already silent.

### 7.2 Bypass and reset

The behavior of the base class is not suitable in two cases:

- **Bypass:** the base class would skip the processing and with it the delay.
  `ShouldBypassEffect()` therefore always returns false, and the core handles
  bypass. When bypass is switched off, the base class would also call `Reset()`,
  which silences the output for the length of the lookahead. `SetProperty()`
  therefore handles this property without the base class.
- **Reset:** the host may call `Reset()` on any thread, also during processing.
  `Reset()` therefore only sets the atomic flag `m_reset_requested`.
  `ProcessBufferLists()` resets the core at the start of the next block.

The bypass state is also stored in the atomic variable `m_bypass`, because the
variable of the base class is not safe to read on the audio thread.

### 7.3 Change of the lookahead

An AUv2 plugin cannot ask the host for a restart. The latency is a property, and
the plugin tells the host when it changes:

1. `ProcessBufferLists()` compares the parameter with `m_lookahead_ms`, the value
   in use. If they differ, it calls `set_lookahead()`. The sound stops for the
   length of the new lookahead.
2. It triggers `m_latency_source`, a `libdispatch` source on the main queue.
3. The handler calls `PropertyChanged()` on the main thread, and the host reads
   the new latency with `GetLatency()`.

`PropertyChanged()` calls code of the host, so it must never run on the audio
thread. Apple does not document `dispatch_source_merge_data()` as safe for
real-time threads. The plugin calls it only when the lookahead changes and the
sound is interrupted anyway.

`GetLatency()` calculates the latency from the parameter, not from the value in
use. The two differ only until the next block.

The handler may run after the host has deleted the plugin. It uses a shared
object, `MainThreadLink`, with a mutex and a pointer that the destructor clears.
The mutex is recursive to prevent a deadlock if a listener of the host deletes
the plugin. That is still not safe, because the loop over the listeners in the
AudioUnitSDK then continues with deleted data.

### 7.4 Saved state

The AudioUnitSDK writes a dictionary. Its entry `data` contains the parameter IDs
and values as big-endian 32-bit numbers. Bypass is not included.

The base class changes only the parameters that are in the state. A state from a
version without Lookahead must give 5 ms, so `RestoreState()` handles this
parameter:

1. It sets Lookahead to NaN, which means "not set yet".
2. The base class loads the state.
3. If the value is still NaN, `RestoreState()` sets the default. If the base
   class rejected the state, it sets the old value.

The audio thread keeps its lookahead while the value is NaN. If the function used
the default as the mark, the audio thread could change to 5 ms and back, and
interrupt the sound twice. For the same reason, `ProcessBufferLists()` must read
the parameter only once per block.

### 7.5 Texts of the Lookahead values

AUv2 needs three functions for a parameter with a list:

| Function | Property |
| --- | --- |
| `GetParameterValueStrings()` | The list of texts |
| `StringFromValue()` | `kAudioUnitProperty_ParameterStringFromValue` |
| `ValueFromString()` | `kAudioUnitProperty_ParameterValueFromString` |

The base class supports only the first one. `auval` fails with error -10879 if
the second one is missing.

### 7.6 View

The plugin provides a view that contains Apple's `AUGenericView` and a line of
text below it, such as `Version number: 0.3.1`.

1. The host asks for the property `kAudioUnitProperty_CocoaUI`.
2. `CopyViewInfo()` returns the location of the bundle and the name of the class
   `TokyoJj1bdxTbcompViewFactory`.
3. The host creates an object of this class and calls
   `uiViewForAudioUnit:withSize:` on the main thread.

- The generic view shows all parameters. New parameters appear without a change
  to the view.
- All plugins in a process share the names of Objective-C classes, so each class
  name must be unique.
- The size of the view is fixed. The generic view may change its size if
  parameters are put into groups or marked as expert parameters. The code does
  not handle that.
- The text can be selected, so that the user can copy the version number. It uses
  the standard label color, which is readable in light and dark mode.

### 7.7 Tail time

The plugin does not support the property Tail Time, which Apple recommends, and
`auval` gives a warning. The only sound after the end of the input is the delayed
audio, and the plugin already reports that delay as latency.

## 8. Identifiers, version, and compatibility

### 8.1 Identifiers

| Identifier | Value |
| --- | --- |
| Plugin name | `tbcomp` |
| Vendor | `jj1bdx.tokyo` |
| Description | `Compressor using Tisserand-Berviller algorithm` |
| CLAP plugin ID and bundle identifier | `tokyo.jj1bdx.tbcomp` |
| AUv2 bundle identifier | `tokyo.jj1bdx.tbcomp.au` |
| AUv2 component name | `jj1bdx.tokyo: tbcomp` |
| AUv2 type, subtype, manufacturer | `aufx`, `Tbcp`, `BDXt` |
| AUv2 factory function | `CompressorAUFactory` |
| AUv2 view class | `TokyoJj1bdxTbcompViewFactory` |

Saved projects refer to the CLAP plugin ID and to the AUv2 type, subtype, and
manufacturer. Do not change them. A host does not find the plugin for projects
that were saved with other values.

### 8.2 Version number

The version is set in the `project()` command of `CMakeLists.txt`. CMake passes
it to these places:

| Place | Form |
| --- | --- |
| `TBCOMP_VERSION` in both wrappers | Text, such as `0.3.1`, for the CLAP descriptor, the CLAP parameter, and the AUv2 view |
| Both `Info.plist` files | `CFBundleVersion` and `CFBundleShortVersionString` |
| `version` in the AUv2 `Info.plist` | Integer: `major * 65536 + minor * 256 + dot`. Version 0.3.1 is 769 |
| `test_clap` and `test_view` | Argument, to compare with the version that the plugin shows |

- Write all three numbers, and keep the second and the third at 255 or less.
- The Status section of `README.md` also contains the version. It must be changed
  by hand.

### 8.3 Compatibility rules

These values are in saved projects and must not change:

- The identifiers in section 8.1
- The ID and the meaning of each parameter
- The order of `kLookaheadChoicesMs`
- The CLAP state format with version 1

A change of a default does not change saved projects that contain the parameter. A
project that was saved before the parameter existed gets the new default.

## 9. Build

### 9.1 Requirements

- macOS, with Apple's Command Line Tools or Xcode. The compiler must support
  C++23, including `std::expected`.
- CMake 3.21 or later, and Ninja.
- A network connection for the first build.

Version 0.3.1 was built with Apple clang 21.0.0, CMake 4.5.2, and Ninja 1.13.2.

### 9.2 Commands

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"
cmake --build build
ctest --test-dir build --output-on-failure -j5
```

The results are `build/tbcomp.clap` and `build/tbcomp.component`.
`-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` is optional. It writes the file from which
`clangd` reads the compiler flags.

### 9.3 Settings

- **Language:** C++23 without compiler extensions, for the whole project.
  AudioUnitSDK 1.4.0 requires C++23.
- **SDKs:** CMake downloads both. Each is pinned to a commit, because a tag can be
  moved.

  | SDK | Version | Commit |
  | --- | --- | --- |
  | [CLAP](https://github.com/free-audio/clap) | 1.2.6 | `69a69252fdd6ac1d06e246d9a04c0a89d9607a17` |
  | [AudioUnitSDK](https://github.com/apple/AudioUnitSDK) | 1.4.0 | `bd98b31feff57a15989fcfab4cd86dc63382b1ac` |

- **Optimization:** the CMake Release default, `-O3 -DNDEBUG`. Never add
  `-ffast-math` (section 2.9).
- **Warnings:** `-Wall -Wextra` for both plugins and all tests. There are no
  warnings in version 0.3.1.
- **Architectures:** arm64 and x86_64. The minimum macOS version is 11.0.
- **Symbols:** hidden by default. Each plugin exports only the symbol in section
  4.3.
- **Package type:** `BNDL` in both `Info.plist` files. The AUv2 version also has
  `sandboxSafe`, because it uses no files, network, or other resources.
- **Signing:** each build signs the bundles ad hoc, for use on the same computer.
  The signature covers `Info.plist`. `LINK_DEPENDS` makes the build link and sign
  again when `CMakeLists.txt` or an `Info.plist.in` file changes. Without this,
  the signature becomes invalid.

### 9.4 Installation

```sh
mkdir -p ~/Library/Audio/Plug-Ins/Components ~/Library/Audio/Plug-Ins/CLAP
ditto build/tbcomp.component ~/Library/Audio/Plug-Ins/Components/tbcomp.component
ditto build/tbcomp.clap ~/Library/Audio/Plug-Ins/CLAP/tbcomp.clap
```

Then scan for plugins again in the host, or restart it. If a host still shows old
information about the AUv2 version, run `killall -9 AudioComponentRegistrar` and
restart the host.

## 10. Code conventions

### 10.1 Format

- C++ and Objective-C++: `.clang-format`, based on the LLVM style, with 80 columns
  and two spaces. It has a separate section for Objective-C.
- `CMakeLists.txt`: `.cmake-format.py`.
- Each source file starts with the copyright line and
  `SPDX-License-Identifier: MIT`.
- Documents use American English.

### 10.2 Names in C++ code

| Kind | Form | Example |
| --- | --- | --- |
| Private data member of a `class` | `m_` + lowercase words | `m_loop_gain` |
| Public data member of a `struct` | Lowercase words | `threshold_db` |
| Local variable, function parameter | Lowercase words | `read_index` |
| Constant, enumerator | `k` + capitalized words | `kMinRatio` |
| Type | Capitalized words | `SlidingMax` |
| Function in the core, the CLAP wrapper, and the tests | Lowercase words | `update_gain()` |
| Method in the AUv2 wrapper | Capitalized words, like the AudioUnitSDK | `UpdateCore()` |

- Do not end a name with `_`.
- Put the unit at the end when there is one: `_db`, `_ms`, `_samples`.
- End a buffer position with `_index`, and a counter with `_count`.
- Use the word `smoothed` for a value that follows a parameter gradually.
- Use the word of the user's control for everything that belongs to it. The
  counter of the Hold parameter is `m_hold_count`.
- Use a one-letter name only for a symbol of the paper, in a short formula, or
  for a parameter or local variable of a short function. `i` and `ch` are the
  loop indices.

The prefix `m_` shows which variables keep their value from one call to the next,
and prevents collisions between a member and a parameter or function of the same
name. airspy-fmradion uses the same prefix.

### 10.3 Commits

The first line of a commit message is `Verb + object` or `Target: action`, such
as `Compressor: add a selectable lookahead`. Details start on the third line. A
release is a commit that sets the version, with a tag of the same name, such as
`0.3.1`.

## 11. Tests

### 11.1 Automatic tests

`ctest` runs all of them in about 5 seconds with `-j5`:

| Test | File | Checks | Content |
| --- | --- | --- | --- |
| `core` | `test_core.cpp` | 124 | The algorithm, without a host or an SDK |
| `clap` | `test_clap.cpp` | 39 | Loads the built CLAP plugin and acts as its host |
| `au` | `test_au.mm` | 31 | Loads the built AUv2 component and acts as its host |
| `view` | `test_view.mm` | 14 | Opens the AUv2 view and uses its controls |
| `clap-validator` | None | 44 tests, 11 of them skipped | Runs only if CMake finds [`clap-validator`](https://github.com/free-audio/clap-validator) |

Other files: `check.h` has the functions for the checks, `au_host.h` loads the
component for the two AUv2 tests, `state-0.1.0.plist` is a saved state from
version 0.1.0, and `tsan.supp` is for the thread sanitizer.

- The tests load the plugins from the build directory. They do not use installed
  versions.
- The view test needs a login session with a screen, but it shows no window.
- The parameter IDs are written out in the tests instead of taken from the
  source, so that a test fails if an ID changes.
- On a Mac with Apple silicon, prefix a test program with `arch -x86_64` to test
  the x86_64 code under Rosetta.

### 11.2 Core test

| Function | Condition |
| --- | --- |
| `test_static_curve` | Levels of -30, -20, -10, and 0 dB give -30, -20, -17.5, and -15 dB, within 0.01 dB |
| `test_exact_delay` | Below the threshold, with ratio 1, and in bypass, the output is exactly the delayed input |
| `test_stereo_link` | Levels at 0, 50, and 100%. After a change from 0 to 100%, both channels have the same gain |
| `test_distortion` | With a release of 100 ms, THD is at most 0.08% at 50 Hz and 0.001% at 100 Hz and 1 kHz |
| `test_matches_agc` | Same output as the AGC of airspy-fmradion, within 1e-6 |
| `test_attack` | Agrees with the formula in section 2.6 within 0.2 dB, from 1 to 50 ms |
| `test_release` | The gain rises by 43.4 dB/s, within 1%, with a release of 100 ms |
| `test_undershoot` | At most 0.01 dB for steps of 1 to 80 dB, attacks of 0.1 to 10 ms, and sample rates of 8 to 192 kHz |
| `test_large_steps` | Silence to 0 dB, and -20 to +80 dB. The gain stays above 0 and at most 1 |
| `test_first_sample` | Reduction of a step and of a single sample for five attack times, within 0.05 dB (section 2.5) |
| `test_selected_lookahead` | For each lookahead: reduction of a step, THD at 50 Hz (at most 0.05%) and 100 Hz (at most 0.001%), and exact delay in bypass |
| `test_latency` | The table in section 2.5, reported and measured |
| `test_lookahead_change` | After `set_lookahead()`, same output as a new start. Invalid lengths are limited |
| `test_lookahead_parameter` | Every value gives one of the five lengths |
| `test_hold` | With a hold of 300 ms, the gain does not rise in gaps of 200 ms, and recovers completely afterwards |
| `test_non_finite_input` | NaN and infinity are processed like silent samples |
| `test_non_finite_parameters` | Invalid values become the default, and the loop recovers from a NaN threshold |
| `test_ratio_change` | At most 0.05 dB per sample |
| `test_block_sizes` | Same output for blocks of 1, 37, 64, and 512 samples, also in place |
| `test_empty_block` | Empty blocks change nothing |
| `test_reset` | After `reset()`, same output as a new start |
| `test_bypass_change` | The delay stays, and there is no gain jump |

### 11.3 Plugin tests

| Subject | CLAP | AUv2 |
| --- | --- | --- |
| Parameters | List, flags, texts, and the version parameter | Flags and texts of Lookahead, and error codes for invalid requests |
| Events | Also in an empty block | None |
| State | Saving and loading, five kinds of invalid states, and states with fewer and with unknown parameters | A state from version 0.1.0, a state from the present version, an invalid state, and loading during processing without interruption |
| Lookahead | One request for a restart. The old delay stays until then | Delay, latency, and one notification on the main thread for each change |
| Bypass | Exact input with the same delay | Same, and no silent samples when it is switched off |
| Reset | None | Clears the delay |
| Deletion | None | While a notification is waiting, and 200 instances, also on another thread |
| Threads | States are loaded and saved while another thread processes audio | States, resets, and bypass changes while another thread processes audio |

The view test checks the property that the host reads, the number of controls,
the version line and its position, that controls and parameters follow each
other, and that 100 views are released.

Each fix from the code review that a test can check (section 16.3) was undone
once in a copy of the source. A test failed each time. Do the same for a new test
of an error: show that it fails without the fix.

### 11.4 Sanitizers

`TBCOMP_SANITIZE` selects a sanitizer for all targets, including the plugins. Use
a separate build directory for each:

```sh
cmake -S . -B build-thread -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DTBCOMP_SANITIZE=thread
cmake --build build-thread
ctest --test-dir build-thread --output-on-failure -j5
```

| Value | Sanitizer |
| --- | --- |
| Empty (default) | None |
| `address` | Address and undefined behavior |
| `thread` | Thread |

- Run the tests with `thread` after every change of a wrapper that concerns
  threads. The normal build does not find races.
- A plugin and the test that loads it must be built with the same compiler.
  Apple's compiler and other versions of clang have different sanitizer
  libraries.
- `tests/tsan.supp` lists one race in AudioUnitSDK 1.4.0
  (`AUBase::NeedsToRender()`), which occurs when the host calls
  `AudioUnitReset()` during processing. Do not add races of this project.
- The sanitizer builds also use `-g`. Without it, the compiler may inline the
  function, and the suppression does not work.
- `clap-validator` cannot load a plugin with a sanitizer, so it does not run in
  these builds.

### 11.5 `auval`

`auval` is Apple's test for Audio Units. It checks the installed component, so
install the new build first:

```sh
auval -v aufx Tbcp BDXt
```

- Run it after every change of the AUv2 wrapper or the parameter table. The tests
  of this project do not replace it.
- Run it in a normal terminal window. Inside `tmux`, it does not find the plugin.
- The exit code is 0 if the plugin passes. The warning about Tail Time is
  expected.

### 11.6 Checks in a host

Do these checks after a change that concerns the host, such as latency,
parameters, state, or the view:

1. The plugin loads, and the view shows the correct version number.
2. All controls work.
3. **Latency:** play the same clip on two tracks. Insert tbcomp with ratio 1 and
   makeup 0 dB on one track, and invert the phase of the other. The sum must be
   silent at 44.1, 48, and 96 kHz.
4. Change the lookahead during playback. The sum in check 3 must become silent
   again for each value.
5. Switch bypass on and off during playback. There must be no gap or click.
6. Automate the parameters. There must be no clicks or crackling.
7. Save and reopen a project. The settings and the latency must be correct.
8. Open a project from the previous version. The settings must be the same.

### 11.7 Listening

Listen after every change of the algorithm or the defaults, with music, speech,
and drums. Compare the versions at the same loudness, because the louder one
often seems better. Listen for clicks at the start of loud sounds, distortion of
low notes, and pumping.

## 12. Test results

### 12.1 Automatic tests

| Check | Version | Result |
| --- | --- | --- |
| `core`, `clap`, `au`, `view` | 0.3.1 | All 208 checks pass on arm64 and x86_64, and with the address, undefined-behavior, and thread sanitizers |
| `clap-validator` 0.4.1 | 0.3.1 | 33 passed, 0 failed, 0 warnings, 11 skipped. The skipped tests are for optional features |
| `auval` 1.10.0 | 0.3.1 | Passed, with the warning about Tail Time |

### 12.2 Ableton Live 12, AUv2 version

| Check | Last tested with | Result |
| --- | --- | --- |
| Live shows the correct version | 0.3.1 | Passed |
| Bypass during playback | The fixes in `243faff` | Passed |
| Change of the lookahead during playback | The fixes in `243faff` | Passed. Live corrects its delay compensation |
| Saving and reopening a set | The fixes in `243faff` | Passed |
| View in light and dark mode, and all controls | `36f33f3` | Passed |
| Set from the previous version | `36f33f3` | Opens with the same settings |
| Automation | Before the change of the identifiers in `3bc9833` | Passed, no clicks or crackling |
| Latency compensation at 44.1, 48, and 96 kHz | Before the selectable lookahead in `aaf69f8` | Passed |

It is not known whether Live's device switch uses the bypass property of the
plugin.

### 12.3 Listening

The core was compared with the prototype (section 16.1) in Ableton Live 12, on one
music file. There were no clicks, no distortion, and no heavy pumping. A small
amount of pumping is expected from compression. The new core was preferred.

Based on this test, the default attack is 10 ms and the default release is 200
ms. The first value for the release was 100 ms.

## 13. Design decisions

| Subject | Decision | Alternatives and reasons |
| --- | --- | --- |
| Gain control | AGC loop of the paper with a threshold and a ratio outside the loop | A conventional gain computer with one-pole smoothing, as in the prototype. At an attack of 10 ms, the prototype reduced the first sample of a jump by only 5.92 dB, compared with 12.04 dB |
| Detector | Held peak | The input sample itself, as in the paper (section 2.4). It is still available for tests with a peak hold of one sample |
| Lower limit on the gain change | 0.5 | 0.1 causes undershoot with short attacks (section 2.3) |
| Length of the peak hold | At least 5 ms | A hold that follows the lookahead has more distortion (section 2.4) |
| Lookahead | Five fixed lengths | A continuous value has no clear advantage, and each change interrupts the sound |
| Change of the lookahead in AUv2 | At the next block | Only in `Initialize()`. The plugin cannot cause the host to call it, so the control could show a value that is not in use |
| Change without interruption | Not implemented | A crossfade between two delays is possible. It is more complex, and the lookahead is a setting, not a control for a performance |
| Version number in AUv2 | View that contains Apple's generic view and a line of text | A read-only parameter. The generic view does not show its text, and the parameter would use an ID |
| Version number in CLAP | Read-only parameter | A window with all controls needs much more code. With a window that has only the version line, a host could show that window instead of the controls |
| Language | C++23 for everything | The core and the CLAP wrapper could use C++20, but one language version is simpler |
| CLAP state | Entries with IDs, and a format version | Raw values without IDs, as in the prototype. Adding a parameter would make old states unreadable, and random data was accepted as a state |

## 14. How to make changes

### 14.1 Algorithm

Change only `compressor.h`, and write the test in `test_core.cpp` first. Keep
`test_matches_agc()`. If the output at the default settings changes, saved
projects sound different, so decide whether that is acceptable. Then listen
(section 11.7).

### 14.2 New parameter

1. Add the ID to `ParamId` before `kParamCount`, and a row at the end of
   `kParamSpecs`.
2. Add a field to `CompressorParams`, set it in `make_params()`, and use it in
   `Compressor`. Smooth it if a change could cause a click.
3. Choose a default that does not change the sound of old projects.
4. Both wrappers show and save the parameter without a change. CLAP gives it the
   default if an old state does not contain it. AUv2 does not: the base class
   keeps the current value, and `RestoreState()` handles only Lookahead. Extend
   `RestoreState()` for the new parameter, with a test that loads
   `state-0.1.0.plist`.
5. Add core tests. Change the number of parameters in `test_clap.cpp` and the
   number of controls in `test_view.mm`.
6. Update `README.md`, this memo, and the `architecture` skill.

### 14.3 New unit, or parameter with a list

- **Unit:** extend `Unit`, `unit_text()` in the CLAP wrapper, and `UnitOf()` in
  the AUv2 wrapper.
- **List:** use `Unit::kChoice`. The text functions of both wrappers know only the
  list of Lookahead, so extend them: `params_value_to_text()` and
  `params_text_to_value()` in CLAP, and the three functions in section 7.5 in
  AUv2.

### 14.4 New lookahead length

Add it at the end of `kLookaheadChoicesMs`. If it is longer than 10 ms, also
change `kMaxLookaheadMs`. The tests contain the lengths and the delays in
samples, so extend them.

### 14.5 Meter for the gain reduction

`reduction_db()` returns the reduction at the output, but it may be read only on
the audio thread. Store the value in an atomic variable of the wrapper, and let the
view read that. In AUv2, `view_au.mm` can show the meter below the generic view,
in the same way as the version number. The CLAP version has no window.

### 14.6 New release

1. Change `VERSION` in `CMakeLists.txt`, and the number in the Status section of
   `README.md`.
2. Build, and run `ctest`. After a change of a wrapper, also run the tests with
   both sanitizers.
3. Install the component, run `auval`, and do the checks in section 11.6 that
   concern the change.
4. Commit, add a tag with the version number, and push both. A normal `git push`
   does not send tags.

The version in this memo only says which version the memo describes. Change it
when the content of the memo is updated.

### 14.7 New version of an SDK

Change the commit in `CMakeLists.txt` and the version in its comment. After an
update of the AudioUnitSDK, check these points, because the wrapper depends on
the behavior of the base class:

- `SetProperty()` for bypass, and `Reset()` (section 7.2)
- `RestoreState()` (section 7.4)
- Whether `tests/tsan.supp` is still necessary

## 15. Known limits and open items

### 15.1 Known limits

- The peak detector compresses material with high peaks more than a detector of
  average power (section 2.4).
- The detector uses sample values. Peaks between samples can be higher.
- At a lookahead of 0 ms, the start of every loud sound passes without reduction.
- A change of the lookahead interrupts the sound.
- A host that calls `AudioUnitReset()` during processing causes a race in the
  AudioUnitSDK. It concerns the time stamp of the last block, not the audio data
  of this project.
- A host that deletes the AUv2 plugin inside a notification about the latency is
  not handled safely (section 7.3).
- `CMakeLists.txt` can build the CLAP version on systems other than macOS, but this
  was never tried.

### 15.2 Not tested

- Listening with speech and drums, and with lookahead values other than 5 ms
- Automation in Live with the present identifiers, and automation of Lookahead
- The CLAP version in a real host, because Ableton Live does not load CLAP
  plugins. This includes the restart after a change of the lookahead, and the
  display of the version number
- The plugins on macOS 11.0, which is the minimum version in the build

### 15.3 Possible extensions

- A meter for the gain reduction, or a window with its own controls
- Sidechain input, soft knee, and detection of average power
- Automatic makeup gain
- A change of the lookahead without interruption
- VST3 and AUv3 formats, and versions for Windows and Linux
- Developer ID signing and notarization, which distribution to other computers
  needs

## 16. Development history

### 16.1 Commits

The work started from a prototype with a conventional gain computer (commit
`5a5c04b`). It calculated the level in dB, applied the threshold and ratio, and
smoothed the result with one-pole filters.

| Commit | Work |
| --- | --- |
| `0abe17e`, `5a5c04b` | Prototype under the new name, with C++23 and pinned SDKs |
| `9beb137` | Gain computer replaced by the AGC loop, with new tests |
| `6266b1b` | CLAP: bypass, versioned state format, and the notice to the host after loading a state |
| `04d60f4` | AUv2: functions for the audio thread declared `noexcept` |
| `bac69a9` | Default release changed from 100 to 200 ms after the listening test |
| `216da9a` | Private members renamed to the prefix `m_`, without a change of the compiled code |
| `3bc9833` | Vendor identifiers and description changed |
| `81b23cf` | Version set only in `CMakeLists.txt` |
| `aaf69f8` | Selectable lookahead |
| `530ae5c` | Version number shown in both formats |
| `36f33f3` | Text for a single Lookahead value, which `auval` requires |
| `243faff` | Problems from the code review fixed |
| `ccf2446` | Tests of both wrappers and the AUv2 view |

Projects that were saved before `3bc9833` do not find the plugin, because its
identifiers were different.

### 16.2 Versions

| Version | Commit | Content |
| --- | --- | --- |
| 0.1.0 | `91869a4` | First numbered version, with a fixed lookahead of 5 ms |
| 0.2.0 | `69c5792` | Selectable lookahead. Fails in `auval`; use a later version |
| 0.3.0 | `d7b3293` | Display of the version number, and the fix for `auval` |
| 0.3.1 | `f7046aa` | Fixes from the code review |

### 16.3 Problems found after the first version

`auval` found one problem. All versions from `aaf69f8` to `530ae5c`, including
0.2.0, did not return the text for a single value of Lookahead. The checks in Live
passed with this error, so a host test does not replace `auval`.

A code review of version 0.3.0 found seven problems, which are fixed in version
0.3.1:

| No. | Problem | Effect | Fix |
| --- | --- | --- | --- |
| 1 | AUv2: the base class resets the plugin when bypass is switched off | Silence for the length of the lookahead | `SetProperty()` handles bypass itself |
| 2 | AUv2: `Reset()` changed the core while the audio thread was using it | Race. A write outside the buffer is possible | The audio thread does the reset |
| 3 | AUv2: `RestoreState()` used the default as the mark for "not set yet" | Interruption while a state is loaded, very unlikely in normal use | NaN as the mark |
| 4 | Core: the rate d was not limited | Undershoot with very short attacks below 30 kHz | `kMaxAttackRate` |
| 5 | AUv2: no check for a null text | Crash | Error code |
| 6 | AUv2: a comment claimed a protection that does not exist | None | Comment corrected |
| 7 | Build: the core test was compiled without warnings | None | `-Wall -Wextra` |

Problems 1 to 3 have the same cause: the wrapper used a function of the base class
without a check of what it does, or on which thread it runs. Check both for every
function of the AudioUnitSDK that the wrapper uses or overrides.

## References

1. E. Tisserand and Y. Berviller, "Design and implementation of a new digital
   automatic gain control," *Electronics Letters*, vol. 52, no. 22,
   pp. 1847-1849, 2016. DOI:
   [10.1049/el.2016.1398](https://doi.org/10.1049/el.2016.1398). Open-access
   version: [hal-01397371](https://hal.univ-lorraine.fr/hal-01397371).
2. airspy-fmradion, a software decoder for FM and AM broadcast radio. Source
   code: <https://github.com/jj1bdx/airspy-fmradion>. The AGCs are in the
   classes `IfSimpleAgc` and `AfSimpleAgc`.
