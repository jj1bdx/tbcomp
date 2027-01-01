// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// The parameter list, described once for every wrapper. Standard C++ only.
#pragma once

#include "compressor.h"

namespace dsp {

enum class Unit { kDecibels, kRatio, kMilliseconds, kPercent };

struct ParamSpec {
  const char *name;
  Unit unit;
  double min, max, def; // in the unit shown to the user
};

// The index is the parameter ID in every format. After release, only append.
enum ParamId {
  kThreshold,
  kRatio,
  kAttack,
  kRelease,
  kLink,
  kMakeup,
  kHold,
  kParamCount
};

inline constexpr ParamSpec kParamSpecs[kParamCount] = {
    {"Threshold", Unit::kDecibels, -60.0, 0.0, -20.0},
    {"Ratio", Unit::kRatio, 1.0, 20.0, 4.0},
    {"Attack", Unit::kMilliseconds, 0.1, 200.0, 10.0},
    {"Release", Unit::kMilliseconds, 5.0, 2000.0, 200.0},
    {"Stereo Link", Unit::kPercent, 0.0, 100.0, 100.0},
    {"Makeup", Unit::kDecibels, 0.0, 24.0, 0.0},
    {"Hold", Unit::kMilliseconds, 0.0, 1000.0, 0.0},
};

// A value that is not finite becomes the default, because std::clamp() returns
// NaN for NaN.
inline double clamp_param(int id, double v) {
  if (!std::isfinite(v)) {
    return kParamSpecs[id].def;
  }
  return std::clamp(v, kParamSpecs[id].min, kParamSpecs[id].max);
}

// get(id) returns a parameter's value; each wrapper stores values its own way.
template <class Get> CompressorParams make_params(Get get) {
  CompressorParams p;
  p.threshold_db = clamp_param(kThreshold, get(kThreshold));
  p.ratio = clamp_param(kRatio, get(kRatio));
  p.attack_ms = clamp_param(kAttack, get(kAttack));
  p.release_ms = clamp_param(kRelease, get(kRelease));
  p.link = clamp_param(kLink, get(kLink)) / 100.0;
  p.makeup_db = clamp_param(kMakeup, get(kMakeup));
  p.hold_ms = clamp_param(kHold, get(kHold));
  return p;
}

} // namespace dsp
