# tbcomp

tbcomp is a stereo compressor plugin for macOS, in the CLAP and AUv2 formats.
Its gain control is based on the automatic gain control (AGC) algorithm of
Tisserand and Berviller [1], with a threshold and a ratio added. The name comes
from the names of the two authors.

- Selectable lookahead from 0 to 10 ms, reported to the host as latency
- Peak detection with a hold of 5 ms, or 10 ms with the 10 ms lookahead
- Adjustable stereo link and hold time
- Bypass that keeps the delay, so the timing does not change
- Algorithm in plain C++, with no dependencies other than the standard library

The AUv2 version shows Apple's generic view with the version number below the
controls. The CLAP version has no window of its own, so the host shows its
controls.

## Status

The current version number is 0.3.1. It is set in `CMakeLists.txt`, and both
plugins show it.

The AUv2 version passes `auval` and was tested in Ableton Live 12. The CLAP
version passes `clap-validator`, but it has not been tested in a real host.
Listening tests were done on music only, not on speech or drums.

## Parameters

| Name | Range | Default | Function |
| --- | --- | --- | --- |
| Threshold | -60 to 0 dB | -20 dB | Peak level above which the gain is reduced |
| Ratio | 1 to 20 : 1 | 4 : 1 | Input change in dB for 1 dB of output change above the threshold |
| Attack | 0.1 to 200 ms | 10 ms | Time constant for falling gain |
| Release | 5 to 2000 ms | 200 ms | Time constant for rising gain |
| Stereo Link | 0 to 100% | 100% | 0%: separate gain for each channel; 100%: same gain for both |
| Makeup | 0 to 24 dB | 0 dB | Gain added after the compression |
| Hold | 0 to 1000 ms | 0 ms | Time before the gain may rise after a loud part |
| Lookahead | 0, 1, 2, 5, or 10 ms | 5 ms | How far the gain control is ahead of the sound |

The CLAP version also has a Bypass parameter. The AUv2 version uses the bypass
function of the host.

Both versions show their version number: the AUv2 version in a line below the
controls, and the CLAP version as the read-only parameter "Version number" in the
group "About", if the host shows such parameters.

Attack and Release are time constants of the AGC loop, so they do not act
exactly like the controls of other compressors with the same values. The
[design memo](doc/revised-design-memo-20270101.md) explains the difference.

### Lookahead

The lookahead delays the sound, so that the gain can fall before a loud sound
reaches the output. A longer lookahead reduces the start of a loud sound more,
and a shorter one has less latency. At 0 ms, the start of every loud sound passes
without reduction, which can be heard as a click.

Use Lookahead as a setting, not as a control to change during a performance:

- AUv2: a change interrupts the sound for up to 10 ms. Ableton Live 12 corrects
  its delay compensation while it is playing. Do not automate this parameter.
- CLAP: the plugin asks the host for a restart, and the change takes effect after
  it. The host cannot automate this parameter.

## Build

Requirements:

- macOS 11.0 or later to run the plugin
- Apple's Command Line Tools or Xcode, with C++23 support including
  `std::expected`
- CMake 3.21 or later, and Ninja
- A network connection for the first build, because CMake downloads the two
  plugin SDKs

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"
cmake --build build
ctest --test-dir build --output-on-failure
```

`ctest` tests the algorithm and both plugins. It also runs `clap-validator` if that
is installed. One test opens the AUv2 view, without showing a window, so it needs
a login session with a screen.

The results are `build/tbcomp.clap` and `build/tbcomp.component`. They are
signed ad hoc, for use on the computer that built them.

Do not add `-ffast-math` to the compiler flags. It removes the checks that
protect the gain loop from NaN and infinity.

## Install

AUv2:

```sh
mkdir -p ~/Library/Audio/Plug-Ins/Components
ditto build/tbcomp.component ~/Library/Audio/Plug-Ins/Components/tbcomp.component
```

CLAP:

```sh
mkdir -p ~/Library/Audio/Plug-Ins/CLAP
ditto build/tbcomp.clap ~/Library/Audio/Plug-Ins/CLAP/tbcomp.clap
```

Then scan for plugins again in the host, or restart it.

To check the installed AUv2 version, run this command in a normal terminal
window. It does not find the plugin inside `tmux`.

```sh
auval -v aufx Tbcp BDXt
```

## Source code

| Path | Content |
| --- | --- |
| `src/core/` | The algorithm and the parameter table |
| `src/clap/` | CLAP wrapper |
| `src/au/` | AUv2 wrapper |
| `tests/` | Tests of the algorithm, both wrappers, and the AUv2 view |
| `doc/` | [Design memo](doc/revised-design-memo-20270101.md) with the algorithm, the reasons for the design, and the test results |

## License

tbcomp is released under the [MIT License](LICENSE).

The build downloads these SDKs, which have their own licenses. Include their
license texts if you distribute the built plugins.

- [CLAP](https://github.com/free-audio/clap): MIT License
- [AudioUnitSDK](https://github.com/apple/AudioUnitSDK): Apache License 2.0

## References

1. E. Tisserand and Y. Berviller, "Design and implementation of a new digital
   automatic gain control," *Electronics Letters*, vol. 52, no. 22,
   pp. 1847-1849, 2016. DOI:
   [10.1049/el.2016.1398](https://doi.org/10.1049/el.2016.1398). Open-access
   version: [hal-01397371](https://hal.univ-lorraine.fr/hal-01397371).
2. [airspy-fmradion](https://github.com/jj1bdx/airspy-fmradion), a software
   decoder for FM and AM broadcast radio. Its AGCs use the same algorithm, and
   tbcomp uses several of their features.

## AI Usage

The entire codebase is thoroughly edited and tested with Claude Code, under the author's direction.

## Author

Kenji Rikitake

[End of README.md]
